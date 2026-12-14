/*
 * app.h — the networked app: shelf, table of contents, reading.
 *
 * The framebuffer, font and touch device are opened once here and handed to
 * each screen; the reader in particular must not open /dev/input/event1 a
 * second time.
 */

#ifndef LR_APP_H
#define LR_APP_H

#include "config.h"

/* 0 when the user left normally; other values are startup failures, same
 * vocabulary as the P1.0 reader (1 no framebuffer, 2 no font, 6 no CJK font,
 * 7 config missing, 8 bad server, 9 login failed). */
int lr_app_run(lr_config *cfg);

#endif /* LR_APP_H */
