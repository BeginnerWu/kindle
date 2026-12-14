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

    /* Tuned on a 1072 px wide KPW3: 40 px (one em, see font.c) leaves 24
     * characters a line. 32 px was still reported as too small after the
     * second device round; vertical swipes in the reader change it on the
     * spot. */
    c->font_size = 40;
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

/* ---- writing ----------------------------------------------------------- */

/* True when the line is `key = value` (case-insensitive key, leading blanks
 * allowed). Only the reader needs one value rewritten, so this is not a
 * general ini writer. */
static int line_key_is(const char *s, size_t n, const char *key)
{
    size_t i = 0;
    size_t k = 0;

    while (i < n && (s[i] == ' ' || s[i] == '\t')) {
        i++;
    }
    while (i + k < n && key[k]) {
        if (tolower((unsigned char)s[i + k]) != key[k]) {
            return 0;
        }
        k++;
    }
    if (key[k]) {
        return 0;
    }
    i += k;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) {
        i++;
    }
    return i < n && s[i] == '=';
}

/* Inserts `s` at byte offset `at` of the buffer. */
static void buf_insert(lr_buf *b, size_t at, const char *s)
{
    size_t n = strlen(s);
    size_t old = b->len;

    if (at > old) {
        at = old;
    }
    lr_buf_adds(b, s); /* grows, appends at the end */
    memmove(b->p + at + n, b->p + at, old - at);
    memcpy(b->p + at, s, n);
}

int lr_config_save_font_size(const char *path, int px)
{
    char tmp_path[600];
    char item[64];
    char section[64] = "";
    char *src;
    size_t len = 0;
    size_t pos = 0;
    int done = 0;
    size_t insert_at = (size_t)-1;
    int rc;
    lr_buf out;

    if (px < 8) {
        px = 8;
    }
    if (px > 96) {
        px = 96;
    }
    snprintf(item, sizeof(item), "font_size = %d\n", px);

    src = lr_read_file(path, &len);
    lr_buf_init(&out);

    while (src && pos < len) {
        size_t start = pos;
        size_t end = pos;
        size_t i;

        while (end < len && src[end] != '\n') {
            end++;
        }
        pos = end < len ? end + 1 : end;

        i = start;
        while (i < end && (src[i] == ' ' || src[i] == '\t')) {
            i++;
        }
        if (i < end && src[i] == '[') {
            size_t j = i + 1;
            size_t n;

            while (j < end && src[j] != ']') {
                j++;
            }
            n = j - i - 1;
            if (n >= sizeof(section)) {
                n = sizeof(section) - 1;
            }
            memcpy(section, src + i + 1, n);
            section[n] = '\0';
            for (i = 0; section[i]; i++) {
                section[i] = (char)tolower((unsigned char)section[i]);
            }
            lr_buf_add(&out, src + start, end - start);
            lr_buf_addc(&out, '\n');
            /* Remember where a new key would go, right under [reader]. It is
             * only used if the section turns out to have no font_size line. */
            if (strcmp(section, "reader") == 0 && !done &&
                insert_at == (size_t)-1) {
                insert_at = out.len;
            }
            continue;
        }

        if (strcmp(section, "reader") == 0 &&
            line_key_is(src + start, end - start, "font_size")) {
            lr_buf_adds(&out, item);
            done = 1;
            continue;
        }

        lr_buf_add(&out, src + start, end - start);
        lr_buf_addc(&out, '\n');
    }

    if (!done) {
        if (insert_at != (size_t)-1) {
            buf_insert(&out, insert_at, item);
        } else {
            lr_buf_adds(&out, "\n[reader]\n");
            lr_buf_adds(&out, item);
        }
    }
    free(src);

    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    rc = lr_write_file(tmp_path, out.p, out.len);
    if (rc == 0) {
        if (rename(tmp_path, path) != 0) {
            /* vfat on some kernels refuses to rename over an existing file. */
            remove(path);
            if (rename(tmp_path, path) != 0) {
                rc = lr_write_file(path, out.p, out.len);
                remove(tmp_path);
            }
        }
    } else {
        /* No space for a second copy: write in place instead. */
        rc = lr_write_file(path, out.p, out.len);
        remove(tmp_path);
    }

    lr_buf_free(&out);
    return rc;
}
