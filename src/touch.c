#include "touch.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/time.h>
#include <unistd.h>

#include <linux/input.h>

#include "power.h"

/* Tunables tuned for a 1072 px wide screen, not for a phone. */
#define TAP_SLOP_PX 24
#define SWIPE_MIN_PX 90
#define LONG_PRESS_MS 700

/* Not clock_gettime: the Kindle userland is glibc 2.12, where that lives in
 * librt, and this binary deliberately depends on libc alone. long long, not
 * long, because armel long is 32 bits and the result is ~1.7e12 ms. */
static long long now_ms(void)
{
    struct timeval tv;

    if (gettimeofday(&tv, NULL) != 0) {
        return 0;
    }
    return (long long)tv.tv_sec * 1000LL + (long long)(tv.tv_usec / 1000);
}

int lr_touch_open(lr_touch *t, const char *path)
{
    memset(t, 0, sizeof(*t));
    t->fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (t->fd < 0) {
        lr_log("touch: cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    lr_log("touch: reading %s", path);
    return 0;
}

void lr_touch_close(lr_touch *t)
{
    if (t->fd >= 0) {
        close(t->fd);
        t->fd = -1;
    }
}

static void begin_press(lr_touch *t)
{
    t->down = 1;
    t->start_x = t->cur_x;
    t->start_y = t->cur_y;
    t->start_ms = now_ms();
    lr_power_activity();
}

static void end_press(lr_touch *t, lr_touch_ev *ev)
{
    int dx;
    int dy;
    int adx;
    int ady;
    long long dur;

    t->down = 0;
    dx = t->cur_x - t->start_x;
    dy = t->cur_y - t->start_y;
    adx = dx < 0 ? -dx : dx;
    ady = dy < 0 ? -dy : dy;
    dur = now_ms() - t->start_ms;

    memset(ev, 0, sizeof(*ev));
    ev->x = t->cur_x;
    ev->y = t->cur_y;
    ev->dx = dx;
    ev->dy = dy;
    ev->duration_ms = (int)dur;

    if (dur >= LONG_PRESS_MS && adx < TAP_SLOP_PX && ady < TAP_SLOP_PX) {
        ev->kind = LR_GESTURE_LONG;
        ev->x = t->start_x;
        ev->y = t->start_y;
    } else if (adx >= SWIPE_MIN_PX && adx > ady) {
        ev->kind = dx < 0 ? LR_GESTURE_SWIPE_LEFT : LR_GESTURE_SWIPE_RIGHT;
    } else if (ady >= SWIPE_MIN_PX && ady > adx) {
        ev->kind = dy < 0 ? LR_GESTURE_SWIPE_UP : LR_GESTURE_SWIPE_DOWN;
    } else if (adx < TAP_SLOP_PX && ady < TAP_SLOP_PX) {
        ev->kind = LR_GESTURE_TAP;
    } else {
        ev->kind = LR_GESTURE_NONE;
    }
}

int lr_touch_wait_raw(lr_touch *t, int timeout_ms, lr_touch_ev *ev)
{
    struct pollfd pfd;
    long long deadline = now_ms() + timeout_ms;

    for (;;) {
        int left = (int)(deadline - now_ms());
        int poll_ms;
        int rc;
        int saw_input = 0;

        if (timeout_ms <= 0 || left <= 0) {
            return 0;
        }
        /* Slice long waits so the power manager can put an idle device to
         * sleep (and notice a closed magnetic cover) without waiting for the
         * caller's full timeout. */
        poll_ms = left > 250 ? 250 : left;

        pfd.fd = t->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        rc = poll(&pfd, 1, poll_ms);
        if (rc == 0) {
            if (t->down) {
                /* A finger resting on the screen still counts as activity. */
                lr_power_activity();
            }
            lr_power_idle_tick();
            continue;
        }
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            lr_log("touch: poll failed: %s", strerror(errno));
            return -1;
        }

        for (;;) {
            struct input_event ie;
            ssize_t got = read(t->fd, &ie, sizeof(ie));

            if (got != (ssize_t)sizeof(ie)) {
                break; /* EAGAIN: drained */
            }
            saw_input = 1;

            if (ie.type == EV_ABS) {
                if (ie.code == ABS_MT_SLOT) {
                    t->slot = ie.value;
                } else if (t->slot == 0) {
                    if (ie.code == ABS_MT_POSITION_X) {
                        t->cur_x = ie.value;
                    } else if (ie.code == ABS_MT_POSITION_Y) {
                        t->cur_y = ie.value;
                    } else if (ie.code == ABS_MT_TRACKING_ID) {
                        if (ie.value >= 0) {
                            /* The contact id arrives before the first
                             * coordinates, so the press is started on the
                             * SYN_REPORT that closes the frame. */
                            t->pending_begin = 1;
                        } else if (t->down) {
                            t->pending_release = 1;
                        }
                    } else if (ie.code == ABS_X) {
                        t->cur_x = ie.value;
                    } else if (ie.code == ABS_Y) {
                        t->cur_y = ie.value;
                    }
                }
            } else if (ie.type == EV_KEY && ie.code == BTN_TOUCH) {
                if (ie.value) {
                    t->pending_begin = 1;
                } else if (t->down) {
                    t->pending_release = 1;
                }
            } else if (ie.type == EV_SYN && ie.code == SYN_REPORT) {
                if (t->pending_begin) {
                    t->pending_begin = 0;
                    begin_press(t);
                }
                if (t->pending_release) {
                    t->pending_release = 0;
                    if (t->down) {
                        end_press(t, ev);
                        lr_power_activity();
                        return 1;
                    }
                }
            }
        }
        if (saw_input) {
            lr_power_activity();
        }
    }
}

void lr_touch_drain(lr_touch *t)
{
    struct input_event ie;

    if (!t || t->fd < 0) {
        return;
    }
    while (read(t->fd, &ie, sizeof(ie)) == (ssize_t)sizeof(ie)) {
        /* discard */
    }
    t->down = 0;
    t->pending_begin = 0;
    t->pending_release = 0;
    t->slot = 0;
}

void lr_touch_set_filter(lr_touch *t, lr_touch_filter_fn fn, void *ctx)
{
    if (!t) {
        return;
    }
    t->filter = fn;
    t->filter_ctx = ctx;
}

int lr_touch_wait(lr_touch *t, int timeout_ms, lr_touch_ev *ev)
{
    long long deadline = now_ms() + timeout_ms;

    for (;;) {
        int left = timeout_ms <= 0 ? timeout_ms
                                   : (int)(deadline - now_ms());
        int got;

        if (timeout_ms > 0 && left <= 0) {
            return 0;
        }
        got = lr_touch_wait_raw(t, left, ev);
        if (got <= 0) {
            return got;
        }
        if (t->filter && t->filter(t->filter_ctx, ev)) {
            continue;
        }
        return 1;
    }
}
