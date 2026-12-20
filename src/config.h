/*
 * config.h — a tiny ini reader. The Kindle has no keyboard worth using, so the
 * whole first-run setup lives in /mnt/us/lightreader/config.ini.
 */

#ifndef LR_CONFIG_H
#define LR_CONFIG_H

#include "lr.h"

typedef struct {
    /* [server] — unused until P1.1 */
    char server[256];
    char user[128];
    char pass[128];
    int insecure_tls;
    char tls_ca[256]; /* optional extra PEM CA / self-signed certificate */
    char proxy[256];  /* optional HTTP CONNECT proxy host:port */
    int connect_timeout;
    int read_timeout;

    /* [reader] */
    char font[256];      /* explicit TTF/TTC path; empty = scan fonts/ */
    int font_size;       /* px */
    float line_height;   /* multiplier of font_size */
    int margin_h;
    int margin_v;
    char align[16];
    char theme[32];
    int full_refresh_every;

    /* [device] */
    char touch_device[64];
    int flip_touch;
    int auto_sleep; /* seconds of inactivity before sleeping; 0 = off */

    /* [sync] — unused until P1.1 */
    int progress_debounce;

    /* P1.0 source of text, relative to the data dir unless absolute. */
    char text_file[256];
} lr_config;

void lr_config_defaults(lr_config *c);
/* Missing file is not an error: defaults are kept. Returns 0 always. */
int lr_config_load(lr_config *c, const char *path);
/* Rewrites just the [reader] font_size value, keeping the rest of the file
 * (comments, server settings) intact. Used when the size is changed on the
 * device, so it survives a restart without a USB round trip. */
int lr_config_save_font_size(const char *path, int px);

/* Rewrites the reader's typography keys in [reader] (font_size, line_height,
 * margin_h, margin_v, align, theme) and leaves every other line, comment and
 * section untouched. Missing keys are inserted under [reader]. */
int lr_config_save_reader(const char *path, const lr_config *c);

/* Rewrites url / username / password under [server], keeping every other
 * key, comment and section intact. */
int lr_config_save_server(const char *path, const lr_config *c);

/* Rewrites the touch / device / sleep keys under [device], keeping every
 * other key, comment and section intact. */
int lr_config_save_device(const char *path, const lr_config *c);

#endif /* LR_CONFIG_H */
