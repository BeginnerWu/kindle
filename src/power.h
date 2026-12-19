/*
 * power.h — automatic, manual and magnetic-cover sleep with wake-up.
 *
 * One global power manager serves whichever screen is active. While awake it
 * is driven by lr_power_idle_tick(), which the touch wait path calls on its
 * poll timeouts (and lr_screen_wait_touch calls on the no-touch fallback).
 * A sleep saves the current canvas, paints a sleep page, clears powerd's
 * preventScreenSaver flag, triggers suspend, and waits for a wake signal
 * (touch, power button resume, or the cover opening). The canvas is then
 * restored and the panel fully refreshed.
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

/* Call periodically (every touch poll slice): fires magnetic-cover sleep or
 * the configured idle timeout when due. Cheap and re-entrancy safe. */
void lr_power_idle_tick(void);

/* Sleep right away (quick settings button). No-op (-1) without a screen. */
int lr_power_sleep_manual(void);

int lr_power_is_asleep(void);

#endif /* LR_POWER_H */
