/*
 * theme.h — reading themes reduced to the Kindle's 8bpp grayscale.
 *
 * The App's themes are colours; this panel has 16 shades of grey and no
 * colour. Only three palettes survive the trimming: plain paper, warm paper
 * and night. They are the ones that make sense on e-ink (see theme.c); the
 * other App ids are accepted from old config.ini files and mapped onto the
 * nearest survivor.
 */

#ifndef LR_THEME_H
#define LR_THEME_H

#include "lr.h"

typedef struct {
    const char *id;
    const char *label;
    unsigned char paper; /* page background */
    unsigned char ink;   /* body text */
    unsigned char muted; /* rules and borders */
    unsigned char panel; /* menu / toast background */
    int dark;
} lr_theme;

/* Unknown or empty ids fall back to light, never to something unreadable. */
const lr_theme *lr_theme_get(const char *id);
const lr_theme *lr_theme_next(const char *id);
const lr_theme *lr_theme_prev(const char *id);
int lr_theme_count(void);
const lr_theme *lr_theme_at(int index);

/* Blend paper -> ink by pct (0..100), for secondary text. */
unsigned char lr_theme_shade(const lr_theme *t, int ink_pct);

/* Darker secondary text used for list subtitles (author, progress, folder).
 * Kept separate from muted rules/borders so text gets more contrast without
 * turning every divider black. */
unsigned char lr_theme_subink(const lr_theme *t);

#endif /* LR_THEME_H */
