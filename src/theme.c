#include "theme.h"

#include <ctype.h>

/*
 * Grayscale equivalents of the App's ReaderThemes. Paper and ink are the
 * palette's bg/fg converted to luminance; the dark themes get a slightly
 * brighter ink than a strict conversion so they stay readable on e-ink.
 * Order is the tap-through order: light and dark first, then the paper tones.
 */
static const lr_theme THEMES[] = {
    {"light",   "简白",   249,  31, 170, 255, 0},
    {"dark",    "夜间",    18, 190, 100,  32, 1},
    {"warm",    "米黄",   247,  56, 165, 235, 0},
    {"apricot", "浅杏",   236,  54, 158, 220, 0},
    {"sepia",   "羊皮纸", 234,  64, 150, 222, 0},
    {"green",   "护眼绿", 226,  48, 140, 214, 0},
    {"mint",    "青瓷",   232,  47, 145, 218, 0},
    {"blue",    "晴空蓝", 238,  40, 150, 224, 0},
    {"pink",    "樱粉",   239,  46, 155, 224, 0},
    {"gray",    "素灰",   232,  48, 148, 219, 0},
    {"night",   "纯黑",     0, 150,  75,  17, 1},
    {"slate",   "深蓝灰",  36, 205, 110,  24, 1},
    {"coffee",  "深咖啡",  34, 178, 100,  25, 1},
};

static int same_id(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

int lr_theme_count(void)
{
    return (int)(sizeof(THEMES) / sizeof(THEMES[0]));
}

const lr_theme *lr_theme_at(int index)
{
    int n = lr_theme_count();

    if (n <= 0) {
        return NULL;
    }
    index %= n;
    if (index < 0) {
        index += n;
    }
    return &THEMES[index];
}

const lr_theme *lr_theme_get(const char *id)
{
    int i;
    int n = lr_theme_count();

    if (id && id[0]) {
        if (same_id(id, "e_ink") || same_id(id, "paper")) {
            return &THEMES[0];
        }
        for (i = 0; i < n; i++) {
            if (same_id(id, THEMES[i].id)) {
                return &THEMES[i];
            }
        }
    }
    return &THEMES[0];
}

static int theme_index(const char *id)
{
    const lr_theme *t = lr_theme_get(id);
    int i;

    for (i = 0; i < lr_theme_count(); i++) {
        if (&THEMES[i] == t) {
            return i;
        }
    }
    return 0;
}

const lr_theme *lr_theme_next(const char *id)
{
    int n = lr_theme_count();

    return lr_theme_at((theme_index(id) + 1) % n);
}

const lr_theme *lr_theme_prev(const char *id)
{
    int n = lr_theme_count();

    return lr_theme_at((theme_index(id) + n - 1) % n);
}

unsigned char lr_theme_shade(const lr_theme *t, int ink_pct)
{
    int v;

    if (!t) {
        return 0;
    }
    if (ink_pct <= 0) {
        return t->paper;
    }
    if (ink_pct >= 100) {
        return t->ink;
    }
    v = ((int)t->paper * (100 - ink_pct) + (int)t->ink * ink_pct + 50) / 100;
    if (v < 0) {
        v = 0;
    }
    if (v > 255) {
        v = 255;
    }
    return (unsigned char)v;
}
