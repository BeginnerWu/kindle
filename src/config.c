#include "config.h"

#include <ctype.h>

#include "theme.h"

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
     * second device round; the reader's typography panel changes it. */
    c->font_size = 40;
    c->line_height = 1.65f;
    c->margin_h = 56;
    c->margin_v = 52;
    copy_str(c->align, sizeof(c->align), "justify");
    copy_str(c->theme, sizeof(c->theme), "light");
    c->full_refresh_every = 8;

    c->flip_touch = 0;
    c->progress_debounce = 3;

    copy_str(c->touch_device, sizeof(c->touch_device), "/dev/input/event1");
    copy_str(c->text_file, sizeof(c->text_file), "sample.txt");
    /* Five minutes of no input is long enough to be reading a page and short
     * enough that an abandoned device does not stay awake all evening. */
    c->auto_sleep = 300;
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
            } else if (strcmp(key, "tls_ca") == 0) {
                copy_str(c->tls_ca, sizeof(c->tls_ca), val);
            } else if (strcmp(key, "proxy") == 0) {
                copy_str(c->proxy, sizeof(c->proxy), val);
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
            } else if (strcmp(key, "auto_sleep") == 0) {
                c->auto_sleep = atoi(val);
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
    if (c->auto_sleep < 0) {
        c->auto_sleep = 0;
    }
    if (c->auto_sleep > 86400) {
        c->auto_sleep = 86400;
    }
    if (c->text_file[0] == '\0') {
        copy_str(c->text_file, sizeof(c->text_file), "sample.txt");
    }
    /* Keep only ids the reader knows; e_ink and unknown values become light. */
    copy_str(c->theme, sizeof(c->theme), lr_theme_get(c->theme)->id);
    if (strcmp(c->align, "left") != 0) {
        copy_str(c->align, sizeof(c->align), "justify");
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

/* Replaces (or appends under [section_name]) the given `key = value` pairs.
 * Every other line -- comments, other sections, unrelated keys -- is copied
 * byte for byte. Existing duplicate lines for a key collapse to one. */
static int save_section_keys(const char *path, const char *section_name,
                             const char *const *keys,
                             const char *const *vals, int n)
{
    char tmp_path[600];
    char section[64] = "";
    char **items;
    int done[16];
    char *src;
    size_t len = 0;
    size_t pos = 0;
    size_t insert_at = (size_t)-1;
    int i;
    int rc;
    lr_buf out;
    lr_buf missing;

    if (n <= 0 || n > 16) {
        return -1;
    }
    items = lr_xmalloc((size_t)n * sizeof(*items));
    for (i = 0; i < n; i++) {
        lr_buf b;

        lr_buf_init(&b);
        lr_buf_addf(&b, "%s = %s\n", keys[i], vals[i]);
        items[i] = lr_buf_take(&b);
        done[i] = 0;
    }

    src = lr_read_file(path, &len);
    lr_buf_init(&out);

    while (src && pos < len) {
        size_t start = pos;
        size_t end = pos;
        size_t j;

        while (end < len && src[end] != '\n') {
            end++;
        }
        pos = end < len ? end + 1 : end;

        j = start;
        while (j < end && (src[j] == ' ' || src[j] == '\t')) {
            j++;
        }
        if (j < end && src[j] == '[') {
            size_t k = j + 1;
            size_t slen;

            while (k < end && src[k] != ']') {
                k++;
            }
            slen = k - j - 1;
            if (slen >= sizeof(section)) {
                slen = sizeof(section) - 1;
            }
            memcpy(section, src + j + 1, slen);
            section[slen] = '\0';
            for (j = 0; section[j]; j++) {
                section[j] = (char)tolower((unsigned char)section[j]);
            }
            lr_buf_add(&out, src + start, end - start);
            lr_buf_addc(&out, '\n');
            /* Remember where a new key would go, right under the target
             * section. Only used if the section turns out to lack that key. */
            if (strcmp(section, section_name) == 0 &&
                insert_at == (size_t)-1) {
                insert_at = out.len;
            }
            continue;
        }

        if (strcmp(section, section_name) == 0) {
            int matched = 0;

            for (i = 0; i < n; i++) {
                if (!line_key_is(src + start, end - start, keys[i])) {
                    continue;
                }
                matched = 1;
                if (!done[i]) {
                    lr_buf_adds(&out, items[i]);
                    done[i] = 1;
                }
                break;
            }
            if (matched) {
                continue;
            }
        }

        lr_buf_add(&out, src + start, end - start);
        lr_buf_addc(&out, '\n');
    }
    free(src);

    lr_buf_init(&missing);
    for (i = 0; i < n; i++) {
        if (!done[i]) {
            lr_buf_adds(&missing, items[i]);
        }
    }
    if (missing.len > 0) {
        if (insert_at != (size_t)-1) {
            buf_insert(&out, insert_at, missing.p);
        } else {
            lr_buf_addf(&out, "\n[%s]\n", section_name);
            lr_buf_add(&out, missing.p, missing.len);
        }
    }
    lr_buf_free(&missing);
    for (i = 0; i < n; i++) {
        free(items[i]);
    }
    free(items);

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

static int save_reader_keys(const char *path, const char *const *keys,
                            const char *const *vals, int n)
{
    return save_section_keys(path, "reader", keys, vals, n);
}

int lr_config_save_font_size(const char *path, int px)
{
    const char *keys[1];
    const char *vals[1];
    char item[64];

    if (px < 8) {
        px = 8;
    }
    if (px > 96) {
        px = 96;
    }
    snprintf(item, sizeof(item), "%d", px);
    keys[0] = "font_size";
    vals[0] = item;
    return save_reader_keys(path, keys, vals, 1);
}

int lr_config_save_reader(const char *path, const lr_config *c)
{
    const char *keys[7];
    const char *vals[7];
    char v_size[32];
    char v_line[32];
    char v_mh[32];
    char v_mv[32];
    char v_font[sizeof(c->font)];
    int px;
    float lh;
    int mh;
    int mv;
    int fi;

    if (!c) {
        return -1;
    }
    px = c->font_size;
    if (px < 8) {
        px = 8;
    }
    if (px > 96) {
        px = 96;
    }
    lh = c->line_height;
    if (lh < 1.0f) {
        lh = 1.0f;
    }
    if (lh > 4.0f) {
        lh = 4.0f;
    }
    mh = c->margin_h < 0 ? 0 : c->margin_h;
    mv = c->margin_v < 0 ? 0 : c->margin_v;
    if (mh > 500) {
        mh = 500;
    }
    if (mv > 500) {
        mv = 500;
    }
    snprintf(v_size, sizeof(v_size), "%d", px);
    snprintf(v_line, sizeof(v_line), "%.2f", (double)lh);
    snprintf(v_mh, sizeof(v_mh), "%d", mh);
    snprintf(v_mv, sizeof(v_mv), "%d", mv);
    /* A font path with a newline would break the ini layout. */
    for (fi = 0; c->font[fi] && fi + 1 < (int)sizeof(v_font); fi++) {
        char ch = c->font[fi];

        v_font[fi] = (ch == '\n' || ch == '\r') ? ' ' : ch;
    }
    v_font[fi] = '\0';

    keys[0] = "font";
    vals[0] = v_font;
    keys[1] = "font_size";
    vals[1] = v_size;
    keys[2] = "line_height";
    vals[2] = v_line;
    keys[3] = "margin_h";
    vals[3] = v_mh;
    keys[4] = "margin_v";
    vals[4] = v_mv;
    keys[5] = "align";
    vals[5] = (c->align[0] && strcmp(c->align, "left") == 0) ? "left"
                                                             : "justify";
    keys[6] = "theme";
    vals[6] = lr_theme_get(c->theme)->id;
    return save_reader_keys(path, keys, vals, 7);
}

static void ini_value(const char *src, char *dst, size_t cap)
{
    size_t i;

    if (!src) {
        src = "";
    }
    for (i = 0; src[i] && i + 1 < cap; i++) {
        char ch = src[i];

        dst[i] = (ch == '\n' || ch == '\r') ? ' ' : ch;
    }
    dst[i] = '\0';
}

int lr_config_save_server(const char *path, const lr_config *c)
{
    const char *keys[3];
    const char *vals[3];
    char server[sizeof(c->server)];
    char user[sizeof(c->user)];
    char pass[sizeof(c->pass)];

    if (!c) {
        return -1;
    }
    ini_value(c->server, server, sizeof(server));
    ini_value(c->user, user, sizeof(user));
    ini_value(c->pass, pass, sizeof(pass));
    keys[0] = "url";
    vals[0] = server;
    keys[1] = "username";
    vals[1] = user;
    keys[2] = "password";
    vals[2] = pass;
    return save_section_keys(path, "server", keys, vals, 3);
}

int lr_config_save_device(const char *path, const lr_config *c)
{
    const char *keys[3];
    const char *vals[3];
    char touch[sizeof(c->touch_device)];
    char flip[32];
    char sleep_s[32];
    int sec;

    if (!c) {
        return -1;
    }
    ini_value(c->touch_device, touch, sizeof(touch));
    if (!touch[0]) {
        snprintf(touch, sizeof(touch), "%s", "/dev/input/event1");
    }
    snprintf(flip, sizeof(flip), "%d", c->flip_touch ? 1 : 0);
    sec = c->auto_sleep;
    if (sec < 0) {
        sec = 0;
    }
    if (sec > 86400) {
        sec = 86400;
    }
    snprintf(sleep_s, sizeof(sleep_s), "%d", sec);
    keys[0] = "touch_device";
    vals[0] = touch;
    keys[1] = "flip_touch";
    vals[1] = flip;
    keys[2] = "auto_sleep";
    vals[2] = sleep_s;
    return save_section_keys(path, "device", keys, vals, 3);
}
