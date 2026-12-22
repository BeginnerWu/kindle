/*
 * diag.h — temporary field diagnostics (removed before final packaging).
 */

#ifndef LR_DIAG_H
#define LR_DIAG_H

#include "config.h"

/* Writes cache/server/font diagnostics to out_path. Returns 0 when the report
 * file could be written (individual probes may still report failures inside). */
int lr_diag_run(const lr_config *cfg, const char *out_path);

#endif /* LR_DIAG_H */
