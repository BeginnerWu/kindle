/*
 * reader.h — the reading screen.
 *
 * P1.0 draws a local text file so the render path (font, line breaking,
 * pagination, e-ink refresh, touch) can be validated on the device before any
 * network code exists.
 */

#ifndef LR_READER_H
#define LR_READER_H

#include "config.h"

/* Returns 0 when the user left normally, non-zero on a startup failure. */
int lr_reader_run(const lr_config *cfg);

#endif /* LR_READER_H */
