/*
 * ime.h — modal on-screen keyboard with pinyin candidates.
 *
 * The Kindle has no usable on-screen keyboard of its own for third-party apps,
 * so this overlay owns the whole screen while editing: a text box, a
 * candidate bar and a four-row keyboard (pinyin letters, English, symbols).
 * It blocks on the touch device until 确定 / 取消 / a long press.
 */

#ifndef LR_IME_H
#define LR_IME_H

#include "lr.h"
#include "screen.h"
#include "theme.h"

/* Returns 1 when the user confirmed the text (copied into out), 0 when the
 * edit was cancelled, -1 when stopped() asked the app to quit (may be NULL). */
typedef int (*lr_stop_fn)(void);

int lr_ime_edit(lr_screen *scr, const lr_theme *th, const char *title,
                const char *initial, char *out, size_t cap, lr_stop_fn stopped);

#endif /* LR_IME_H */
