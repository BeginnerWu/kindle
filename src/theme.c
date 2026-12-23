#include "theme.h"

#include <ctype.h>

/*
 * A deliberately small palette for an e-ink panel: power is spent on
 * refreshes, not on the colour under the pixels, and a white paper background
 * needs no frontlight in daylight. So the tap-through list keeps one plain
 * paper, one warm paper and one night palette - enough for day, glare and
 * dark rooms without the eleven near-identical tints the App carries.
 * Removed App ids still load, mapped to the nearest surviving palette.
 */
static const lr_theme THEMES[] = {
    {"light",   "简白",   249,   0, 170, 255, 0},
    {"sepia",   "羊皮纸", 234,   0, 150, 222, 0},
    {"dark",    "夜间",    18, 255, 100,  32, 1},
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
        /* The 0.5.0 palette was trimmed to three entries. Keep older configs
         * readable instead of silently dropping them to plain white. */
        if (same_id(id, "warm") || same_id(id, "apricot")) {
            return &THEMES[1];
        }
        if (same_id(id, "night") || same_id(id, "slate") ||
            same_id(id, "coffee")) {
            return &THEMES[2];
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

unsigned char lr_theme_subink(const lr_theme *t)
{
    /* One e-ink step lighter than body text: about #111111 on the paper
     * themes (body #000) and #eeeeee on the night theme (body #fff). */
    return lr_theme_shade(t, 93);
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
