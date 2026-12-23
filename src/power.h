/*
 * power.h — automatic, manual and magnetic-cover sleep with wake-up.
 *
 * One global power manager serves whichever screen is active. While awake it
 * is driven by lr_power_idle_tick(), which the touch wait path calls on its
 * poll timeouts (and lr_screen_wait_touch calls on the no-touch fallback).
 * A sleep saves the current canvas, paints a sleep page, clears powerd's
 * preventScreenSaver flag, triggers suspend, and waits for a wake signal
 * (the physical power button, touch when suspend did not take, or the cover
 * opening). The canvas is then restored and the panel fully refreshed.
 * While awake the power button's evdev KEY_POWER event doubles as the manual
 * sleep request, so no on-screen sleep button is needed.
 */

#ifndef LR_POWER_H
#define LR_POWER_H

#include "config.h"
#include "screen.h"

/* Register the screen/config for the current run. Enables the hall sensor
 * when the kernel exposes one and remembers the launcher's
 * preventScreenSaver state so wake-up can put it back. */
void lr_power_init(lr_screen *scr, lr_config *cfg);
void lr_power_shutdown(void);

/* Any real user input resets the auto-sleep timer. */
void lr_power_activity(void);

/* Call periodically (every touch poll slice): handles the physical power
 * button (manual sleep/wake), magnetic-cover sleep and the configured idle
 * timeout. Cheap and re-entrancy safe. */
void lr_power_idle_tick(void);

int lr_power_is_asleep(void);

/* Monotonic counter bumped after each real wake (our sleep loop, an aborted
 * prep after an external suspend, or a wall-clock resume detected by the idle
 * tick). Screens compare snapshots to notice that they should refresh from the
 * server after the device wakes. */
unsigned int lr_power_wake_count(void);

#endif /* LR_POWER_H */
