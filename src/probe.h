/*
 * probe.h — P0 bring-up diagnostics, kept because they are the fastest way to
 * check a fresh install (or a fresh firmware) without touching the reader.
 */

#ifndef LR_PROBE_H
#define LR_PROBE_H

#include "lr.h"

/* Prints kernel, framebuffer and input details. Returns 0 when usable. */
int lr_probe_run(void);

#endif /* LR_PROBE_H */
