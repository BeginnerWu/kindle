/*
 * power.c — sleep, wake and the magnetic cover.
 *
 * Suspend itself belongs to powerd. The launcher holds preventScreenSaver=1
 * for as long as the reader owns the screen, which makes powerd ignore a
 * powerButton request; sleep therefore clears the flag right before asking
 * powerd to suspend and restores it after wake-up (and again on shutdown so
 * the launcher's own cleanup sees the expected state).
 *
 * The hall sensor value is treated as polarity-agnostic: the reader can only
 * be launched with the cover open (KUAL is on the screen), so the first
 * hall_detect reading is the "open" baseline and any stable change means the
 * cover was closed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "power.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <linux/input.h>

#include "hw.h"
#include "touch.h"
#include "ui.h"

#define HALL_DEBOUNCE_TICKS 3
/* A wall-clock jump this large inside the sleep loop means the kernel really
 * suspended. Kept well above the loop's own 250 ms slices and the occasional
 * slow lipc-get-prop, so a busy system does not fake a wake-up. */
#define SLEEP_GAP_MS 2500LL
/* If the system was already suspended by powerd while we painted the sleep
 * page (powerd reacted to the same physical power-button press), the paint
 * takes way longer than any real refresh; abort instead of sleeping twice. */
#define SLEEP_ABORT_MS 4000LL

typedef struct {
    lr_screen *scr;
    lr_config *cfg;
    int ready;
    int asleep;
    int in_sleep;
    unsigned char *backup;
    size_t backup_len;

    long long last_active_ms;
    long long last_tick_ms;
    unsigned int wake_count;

    int prev_ss;
    int hall_prev_enable;
    int hall_touched;
    int hall_ok;
    int hall_open;
    int hall_last;
    int hall_count;
    int pkey_fd;
} power_state;

static power_state p;

static long long now_ms(void)
{
    struct timeval tv;

    if (gettimeofday(&tv, NULL) != 0) {
        return 0;
    }
    return (long long)tv.tv_sec * 1000LL + (long long)(tv.tv_usec / 1000);
}

/* Discards queued power-button events, e.g. the release half of the press
 * that put us to sleep, or the press that woke the device. */
static void powerkey_drain(void)
{
    struct input_event ie;

    if (p.pkey_fd < 0) {
        return;
    }
    while (read(p.pkey_fd, &ie, sizeof(ie)) == (ssize_t)sizeof(ie)) {
        /* discard */
    }
}

/* Non-blocking: drains the queue and reports whether KEY_POWER was pressed.
 * Releases and repeats are ignored so only a fresh press counts. */
static int powerkey_pressed(void)
{
    struct input_event ie;
    int hit = 0;

    if (p.pkey_fd < 0) {
        return 0;
    }
    while (read(p.pkey_fd, &ie, sizeof(ie)) == (ssize_t)sizeof(ie)) {
        if (ie.type == EV_KEY && ie.code == KEY_POWER && ie.value == 1) {
            hit = 1;
        }
    }
    return hit;
}

/* Reads hall_detect and debounces the reading across samples. */
static void hall_sample(void)
{
    int v;

    if (!p.hall_ok) {
        return;
    }
    v = lr_hw_hall_detect();
    if (v < 0) {
        p.hall_ok = 0;
        lr_log("power: hall sensor disappeared");
        return;
    }
    if (v == p.hall_last) {
        if (p.hall_count < 1000) {
            p.hall_count++;
        }
    } else {
        p.hall_last = v;
        p.hall_count = 1;
    }
}

static int hall_stable_closed(void)
{
    return p.hall_ok && p.hall_last != p.hall_open &&
           p.hall_count >= HALL_DEBOUNCE_TICKS;
}

static void draw_sleep_screen(lr_screen *s)
{
    lr_canvas *c = &s->cv;
    lr_font *big;
    int w = s->fb.w;
    int h = s->fb.h;
    time_t t = time(NULL);
    struct tm tmv;
    char stamp[64];

    lr_canvas_set_ink(c, 0);
    lr_canvas_clear(c, 242);
    lr_draw_fit_center(c, s->font, w / 2, h * 18 / 100, w - 160, "轻阅读");
    lr_canvas_hline(c, w / 2 - 80, h * 21 / 100, 160, 2, 150);

    big = lr_font_open(s->font_path, 76);
    lr_canvas_set_ink(c, 0);
    lr_draw_fit_center(c, big ? big : s->font, w / 2, h * 46 / 100,
                       w - 160, "已休眠");
    if (big) {
        lr_font_close(big);
    }

    lr_canvas_set_ink(c, 0);
    lr_draw_fit_center(c, s->font, w / 2, h * 57 / 100, w - 160,
                       "按电源键或打开保护套唤醒");

    if (localtime_r(&t, &tmv) &&
        strftime(stamp, sizeof(stamp), "%Y-%m-%d  %H:%M", &tmv) > 0) {
        lr_canvas_set_ink(c, 0);
        lr_draw_fit_center(c, s->font, w / 2, h * 84 / 100, w - 160,
                           stamp);
    }
}

/*
 * Paints the sleep page, suspends and blocks until a wake signal arrives.
 * Any of these ends the sleep:
 *  - the physical power button (KEY_POWER) is pressed again (soft sleep);
 *  - the touch driver reports a gesture (soft sleep where suspend failed);
 *  - powerd state changes to non-active and later back to active;
 *  - the cover returns to its open baseline;
 *  - the process was frozen by a real kernel suspend: wall time jumps ahead
 *    between loop iterations (or during the suspend command itself).
 */
static void power_sleep_now(const char *why)
{
    lr_screen *s = p.scr;
    long long t0;
    long long last;
    long long prep_t0;
    int seen_off = 0;
    int state_wait = 0;
    int hall_was_closed;

    if (!p.ready || !s || !p.backup || p.asleep) {
        return;
    }
    p.asleep = 1;
    p.in_sleep = 1;
    hall_was_closed = p.hall_ok && p.hall_last != p.hall_open;
    p.hall_count = 0;
    powerkey_drain();

    lr_log("power: sleep (%s) auto=%d", why,
           p.cfg ? p.cfg->auto_sleep : 0);

    prep_t0 = now_ms();
    memcpy(p.backup, s->canvas, p.backup_len);
    draw_sleep_screen(s);
    lr_screen_present(s, 1);

    if (now_ms() - prep_t0 >= SLEEP_ABORT_MS) {
        /* An external suspend (powerd acting on the power button itself)
         * happened during preparation; the press already slept and woke the
         * device, so just put the previous screen back. */
        memcpy(s->canvas, p.backup, p.backup_len);
        lr_screen_present(s, 1);
        if (s->touch_open) {
            lr_touch_drain(&s->touch);
        }
        powerkey_drain();
        p.asleep = 0;
        p.in_sleep = 0;
        p.last_active_ms = now_ms();
        p.last_tick_ms = p.last_active_ms;
        p.hall_count = 0;
        p.wake_count++;
        lr_log("power: sleep aborted (external suspend during prep)");
        return;
    }

    if (p.prev_ss >= 0) {
        lr_hw_prevent_ss_set(0);
    }
    if (p.hall_ok) {
        lr_hw_hall_set_enable(1);
    }

    t0 = now_ms();
    lr_hw_power_suspend();
    last = t0;

    for (;;) {
        long long now = now_ms();

        /* A long wall-clock gap means the process was suspended. */
        if (now - last >= SLEEP_GAP_MS) {
            break;
        }
        last = now;

        if (state_wait <= 0) {
            int st = lr_hw_power_state();

            if (st > 0) {
                seen_off = 1;
                state_wait = 2;
            } else if (st == 0 && seen_off) {
                break;
            } else {
                state_wait = 4;
            }
        }
        state_wait--;

        if (hall_was_closed) {
            hall_sample();
            if (p.hall_ok && p.hall_last == p.hall_open &&
                p.hall_count >= HALL_DEBOUNCE_TICKS) {
                break;
            }
        }

        /* Soft sleep (suspend did not take): a fresh power-button press
         * wakes too. The wake cleanup drains the queue afterwards. */
        if (powerkey_pressed()) {
            break;
        }

        if (s->touch_open) {
            lr_touch_ev ev;
            int got = lr_touch_wait_raw(&s->touch, 250, &ev);

            if (got != 0) {
                break;
            }
        } else {
            usleep(250000);
        }
    }

    if (p.prev_ss >= 0) {
        lr_hw_prevent_ss_set(p.prev_ss);
    }
    memcpy(s->canvas, p.backup, p.backup_len);
    lr_screen_present(s, 1);
    if (s->touch_open) {
        lr_touch_drain(&s->touch);
    }
    powerkey_drain();

    p.asleep = 0;
    p.in_sleep = 0;
    p.last_active_ms = now_ms();
    p.last_tick_ms = p.last_active_ms;
    p.hall_count = 0;
    if (p.hall_ok) {
        int v = lr_hw_hall_detect();

        if (v < 0) {
            p.hall_ok = 0;
        } else {
            p.hall_last = v;
        }
    }
    p.wake_count++;
    lr_log("power: awake after %lld ms", (long long)(now_ms() - t0));
}

void lr_power_init(lr_screen *scr, lr_config *cfg)
{
    if (p.ready) {
        lr_power_shutdown();
    }
    memset(&p, 0, sizeof(p));
    p.scr = scr;
    p.cfg = cfg;
    p.pkey_fd = -1;
    if (!scr || !scr->canvas) {
        return;
    }
    p.backup_len = (size_t)scr->fb.w * (size_t)scr->fb.h;
    p.backup = lr_xmalloc(p.backup_len);

    {
        char pkpath[64];
        const char *exclude =
            (cfg && cfg->touch_device[0]) ? cfg->touch_device : NULL;

        if (lr_hw_powerkey_find(exclude, pkpath, sizeof(pkpath)) == 0) {
            p.pkey_fd = open(pkpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (p.pkey_fd < 0) {
                lr_log("power: cannot open power key %s: %s", pkpath,
                       strerror(errno));
            } else {
                powerkey_drain();
            }
        } else {
            lr_log("power: no KEY_POWER input device found");
        }
    }

    p.prev_ss = lr_hw_prevent_ss_get();
    if (p.prev_ss < 0) {
        p.prev_ss = 1;
    }
    p.hall_prev_enable = lr_hw_hall_get_enable();
    p.hall_open = lr_hw_hall_detect();
    p.hall_last = p.hall_open;
    p.hall_ok = p.hall_open >= 0;
    if (p.hall_ok && p.hall_prev_enable != 1) {
        if (lr_hw_hall_set_enable(1) == 0) {
            p.hall_touched = 1;
            /* Enabling the sensor can latch the current GPIO level and
             * change hall_detect; re-read the open baseline after it settles
             * so that update is not mistaken for a cover close. */
            usleep(150000);
            {
                int v = lr_hw_hall_detect();

                if (v >= 0) {
                    p.hall_open = v;
                    p.hall_last = v;
                }
            }
        }
    }
    p.last_active_ms = now_ms();
    p.last_tick_ms = p.last_active_ms;
    p.ready = 1;
    lr_log("power: init auto_sleep=%d ss=%d hall=%d(enable=%d open=%d) pkey=%d",
           cfg ? cfg->auto_sleep : 0, p.prev_ss, p.hall_ok,
           p.hall_prev_enable, p.hall_open, p.pkey_fd >= 0);
}

void lr_power_shutdown(void)
{
    if (!p.ready) {
        return;
    }
    p.ready = 0;
    if (p.prev_ss >= 0) {
        lr_hw_prevent_ss_set(p.prev_ss);
    }
    if (p.hall_touched && p.hall_prev_enable >= 0) {
        lr_hw_hall_set_enable(p.hall_prev_enable);
    }
    if (p.pkey_fd >= 0) {
        close(p.pkey_fd);
        p.pkey_fd = -1;
    }
    free(p.backup);
    p.backup = NULL;
    p.scr = NULL;
    p.asleep = 0;
    p.in_sleep = 0;
}

void lr_power_activity(void)
{
    if (p.ready) {
        p.last_active_ms = now_ms();
    }
}

void lr_power_idle_tick(void)
{
    long long now;

    if (!p.ready || p.in_sleep || p.asleep || !p.scr) {
        return;
    }
    now = now_ms();
    if (p.last_tick_ms != 0 && now - p.last_tick_ms > 3000) {
        /* The whole system stopped for a while (not our own sleep, which
         * restores the timers): count it as a fresh start after resume and
         * drop the power-button press that woke it so it cannot immediately
         * put the device back to sleep. */
        p.last_active_ms = now;
        p.last_tick_ms = now;
        p.hall_count = 0;
        p.wake_count++;
        powerkey_drain();
        return;
    }
    p.last_tick_ms = now;

    /* Kindle power button = manual sleep request while awake; the same
     * button wakes the device from inside the sleep loop. */
    if (powerkey_pressed()) {
        power_sleep_now("power key");
        return;
    }

    if (p.hall_ok) {
        hall_sample();
        if (hall_stable_closed()) {
            lr_log("power: cover closed (hall=%d open=%d)", p.hall_last,
                   p.hall_open);
            power_sleep_now("magnetic cover");
            return;
        }
    }

    if (p.cfg && p.cfg->auto_sleep > 0 &&
        now - p.last_active_ms >= (long long)p.cfg->auto_sleep * 1000LL) {
        power_sleep_now("auto idle");
    }
}

int lr_power_is_asleep(void)
{
    return p.asleep;
}

unsigned int lr_power_wake_count(void)
{
    return p.wake_count;
}
