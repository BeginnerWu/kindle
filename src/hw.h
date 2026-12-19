/*
 * hw.h — thin wrappers around the Kindle's Wi-Fi, front light and device
 * information. The app only depends on this small surface so the simulator
 * can supply deterministic stand-ins (sim/stubs_hw.c).
 */

#ifndef LR_HW_H
#define LR_HW_H

#include "lr.h"

#define LR_WIFI_MAX 16

typedef struct {
    char ssid[96];
    int signal; /* 1..4 bars */
    int locked; /* 1 when the AP needs a password */
    int current;
} lr_wifi_net;

typedef struct {
    char name[96];
    char model[96];
    char firmware[64];
    char serial[96];
} lr_device_info;

typedef struct {
    unsigned long long total;
    unsigned long long used;
    unsigned long long free_bytes;
    unsigned long long cache;
} lr_storage_info;

/* Wi-Fi / airplane mode (one radio switch on the Kindle). 1 = on, 0 = off,
 * -1 when the state cannot be read. */
int lr_hw_wifi_enabled(void);
int lr_hw_wifi_set_enabled(int on);
void lr_hw_wifi_current(char *ssid, size_t cap, int *connected);
/* Returns the number of networks written (0..max), or -1 on scan failure. */
int lr_hw_wifi_scan(lr_wifi_net *out, int max);
int lr_hw_wifi_connect(const char *ssid, const char *password, int locked,
                       char *err, size_t cap);

/* Front light, 0..lr_hw_backlight_max(). */
int lr_hw_backlight_max(void);
int lr_hw_backlight_get(void);
int lr_hw_backlight_set(int level);

void lr_hw_device_info(lr_device_info *info);
void lr_hw_storage(lr_storage_info *info);

/* ---- power / sleep ------------------------------------------------------ */

/* powerd state: 0 = active, 1 = screenSaver/suspended, -1 = unknown. */
int lr_hw_power_state(void);
/* preventScreenSaver: -1 unknown, otherwise 0/1. While the reader owns the
 * screen the launcher sets it to 1; sleeping clears it so powerd accepts a
 * suspend request and waking restores it. */
int lr_hw_prevent_ss_get(void);
int lr_hw_prevent_ss_set(int on);
/* Asks powerd to suspend (lipc powerButton, then powerd_test -p). Returns 0
 * when a command was accepted; the call may return only after wake-up. */
int lr_hw_power_suspend(void);

/* Hall / magnetic-cover sensor. -1 when the kernel exposes no such sensor. */
int lr_hw_hall_get_enable(void);
int lr_hw_hall_set_enable(int on);
int lr_hw_hall_detect(void);

/* Locates the evdev node carrying KEY_POWER (the physical power button),
 * ignoring `exclude` (the touch device). Returns 0 and copies the path on
 * success, -1 when no such node exists. */
int lr_hw_powerkey_find(const char *exclude, char *out, size_t cap);

#endif /* LR_HW_H */
