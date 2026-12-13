#include "config.h"

#include <ctype.h>

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t n;

    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (*src == ' ' || *src == '\t') {
        src++;
    }
    n = strlen(src);
    while (n > 0 && (src[n - 1] == ' ' || src[n - 1] == '\t' ||
                     src[n - 1] == '\r' || src[n - 1] == '\n')) {
        n--;
    }
    /* strip one layer of quotes */
    if (n >= 2 && ((src[0] == '"' && src[n - 1] == '"') ||
                   (src[0] == '\'' && src[n - 1] == '\''))) {
        src++;
        n -= 2;
    }
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void lr_config_defaults(lr_config *c)
{
    memset(c, 0, sizeof(*c));

    c->insecure_tls = 0;
    c->connect_timeout = 10;
    c->read_timeout = 30;

    /* Tuned on a 1072 px wide KPW3: 32 px is about 7.7 pt, and the 56 px
     * margins leave 30 characters per line - the first device round showed
     * 22 px / 20 px margins gave 46 cramped characters. */
    c->font_size = 32;
    c->line_height = 1.65f;
    c->margin_h = 56;
    c->margin_v = 52;
    copy_str(c->align, sizeof(c->align), "justify");
    copy_str(c->theme, sizeof(c->theme), "e_ink");
    c->full_refresh_every = 8;

    c->flip_touch = 0;
    c->progress_debounce = 3;

    copy_str(c->touch_device, sizeof(c->touch_device), "/dev/input/event1");
    copy_str(c->text_file, sizeof(c->text_file), "sample.txt");
}

int lr_config_load(lr_config *c, const char *path)
{
    char line[512];
    char section[64] = "";
    FILE *f;

    lr_config_defaults(c);

    f = fopen(path, "r");
    if (!f) {
        return 0;
    }

    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        char *eq;
        char key[64];
        char val[256];
        size_t n;
        int i;

        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0' || *p == '\n' || *p == '\r' || *p == '#' || *p == ';') {
            continue;
        }

        if (*p == '[') {
            char *close = strchr(p, ']');
            if (close) {
                n = (size_t)(close - p - 1);
                if (n >= sizeof(section)) {
                    n = sizeof(section) - 1;
                }
                memcpy(section, p + 1, n);
                section[n] = '\0';
                for (i = 0; section[i]; i++) {
                    section[i] = (char)tolower((unsigned char)section[i]);
                }
            }
            continue;
        }

        eq = strchr(p, '=');
        if (!eq) {
            continue;
        }

        n = (size_t)(eq - p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) {
            n--;
        }
        if (n >= sizeof(key)) {
            n = sizeof(key) - 1;
        }
        memcpy(key, p, n);
        key[n] = '\0';
        for (i = 0; (size_t)i < n; i++) {
            key[i] = (char)tolower((unsigned char)key[i]);
        }

        copy_str(val, sizeof(val), eq + 1);

        if (strcmp(section, "server") == 0) {
            if (strcmp(key, "url") == 0) {
                copy_str(c->server, sizeof(c->server), val);
            } else if (strcmp(key, "username") == 0) {
                copy_str(c->user, sizeof(c->user), val);
            } else if (strcmp(key, "password") == 0) {
                copy_str(c->pass, sizeof(c->pass), val);
            } else if (strcmp(key, "insecure_tls") == 0) {
                c->insecure_tls = atoi(val);
            } else if (strcmp(key, "connect_timeout") == 0) {
                c->connect_timeout = atoi(val);
            } else if (strcmp(key, "read_timeout") == 0) {
                c->read_timeout = atoi(val);
            }
        } else if (strcmp(section, "reader") == 0) {
            if (strcmp(key, "font") == 0) {
                copy_str(c->font, sizeof(c->font), val);
            } else if (strcmp(key, "font_size") == 0) {
                c->font_size = atoi(val);
            } else if (strcmp(key, "line_height") == 0) {
                c->line_height = (float)atof(val);
            } else if (strcmp(key, "margin_h") == 0) {
                c->margin_h = atoi(val);
            } else if (strcmp(key, "margin_v") == 0) {
                c->margin_v = atoi(val);
            } else if (strcmp(key, "align") == 0) {
                copy_str(c->align, sizeof(c->align), val);
            } else if (strcmp(key, "theme") == 0) {
                copy_str(c->theme, sizeof(c->theme), val);
            } else if (strcmp(key, "full_refresh_every") == 0) {
                c->full_refresh_every = atoi(val);
            } else if (strcmp(key, "text_file") == 0) {
                copy_str(c->text_file, sizeof(c->text_file), val);
            }
        } else if (strcmp(section, "device") == 0) {
            if (strcmp(key, "touch_device") == 0) {
                copy_str(c->touch_device, sizeof(c->touch_device), val);
            } else if (strcmp(key, "flip_touch") == 0) {
                c->flip_touch = atoi(val);
            }
        } else if (strcmp(section, "sync") == 0) {
            if (strcmp(key, "progress_debounce") == 0) {
                c->progress_debounce = atoi(val);
            }
        }
    }

    fclose(f);

    if (c->font_size < 8) {
        c->font_size = 8;
    }
    if (c->font_size > 96) {
        c->font_size = 96;
    }
    if (c->line_height < 1.0f) {
        c->line_height = 1.0f;
    }
    if (c->line_height > 4.0f) {
        c->line_height = 4.0f;
    }
    if (c->margin_h < 0) {
        c->margin_h = 0;
    }
    if (c->margin_v < 0) {
        c->margin_v = 0;
    }
    if (c->touch_device[0] == '\0') {
        copy_str(c->touch_device, sizeof(c->touch_device), "/dev/input/event1");
    }
    if (c->text_file[0] == '\0') {
        copy_str(c->text_file, sizeof(c->text_file), "sample.txt");
    }

    return 0;
}
