/*
 * lr.h — shared primitives for lightreader.
 *
 * Everything here is freestanding C11 plus libc; no external libraries. That
 * keeps the cross build to a single compiler invocation, which matters because
 * the build runs in CI and the target is an old armel userland.
 */

#ifndef LR_H
#define LR_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LR_APP_NAME "lightreader"
#define LR_APP_VERSION "0.11.7"
/* Exit status understood by lightreader.sh: relaunch the binary in place. */
#define LR_RESTART_CODE 42

/* ---- allocation / paths ----------------------------------------------- */

void *lr_xmalloc(size_t n);
void *lr_xrealloc(void *p, size_t n);
char *lr_xstrdup(const char *s);

/* ---- e-ink local refresh cadence -------------------------------------- */

/* Advances a local-only repaint counter and returns 1 when this repaint
 * should be promoted to a full GC16 clear instead of a GL16 partial update.
 * every <= 0 disables periodic clears; the counter resets when it fires. */
int lr_refresh_local_full(int *count, int every);

/* Logging is compiled out in the release build: no log files or debug output. */
#define lr_log(...) ((void)0)

/* Both live under /mnt/us: data survives upgrades, root holds the binaries. */
void lr_paths_init(const char *data_dir, const char *root_dir);
const char *lr_data_dir(void);
const char *lr_root_dir(void);
/* dir + "/" + name, into a static rotating buffer (3 slots) */
const char *lr_path(const char *dir, const char *name);
const char *lr_data_path(const char *name);
const char *lr_root_path(const char *name);

/* ---- growable byte buffer --------------------------------------------- */

/* `len` is authoritative and the terminator at p[len] is never part of it, so
 * a buffer that was built with these calls is always safe as a C string. */
typedef struct {
    char *p;
    size_t len;
    size_t cap;
} lr_buf;

void lr_buf_init(lr_buf *b);
void lr_buf_free(lr_buf *b);
void lr_buf_reset(lr_buf *b);
void lr_buf_add(lr_buf *b, const void *data, size_t n);
void lr_buf_addc(lr_buf *b, char c);
void lr_buf_adds(lr_buf *b, const char *s);
void lr_buf_addf(lr_buf *b, const char *fmt, ...);
char *lr_buf_take(lr_buf *b); /* NUL-terminated, caller frees */

/* ---- block illustrations ---------------------------------------------- */

/* html.c passes <img> through as a marker paragraph: MARK src END. The
 * typesetter gives it a line and a page, the reader decodes and draws it. */
#define LR_IMG_MARK '\x01'
#define LR_IMG_END '\x02'
#define LR_IMG_SRC 320

/* ---- UTF-8 ------------------------------------------------------------ */
/* Decodes one codepoint; advances *i. Returns 0 at end of input. Invalid
 * bytes decode to U+FFFD and advance one byte, so layout can never loop. */
int lr_utf8_next(const char *s, size_t len, size_t *i, uint32_t *cp);
size_t lr_utf8_encode(uint32_t cp, char out[4]);

int lr_is_cjk(uint32_t cp);
int lr_is_space(uint32_t cp);
/* Punctuation that must not start a line (，。）」) or must not end one (（「). */
int lr_no_line_start(uint32_t cp);
int lr_no_line_end(uint32_t cp);

/* ---- files ------------------------------------------------------------ */

/* Reads a whole file. Returns NULL when it cannot be opened. */
char *lr_read_file(const char *path, size_t *out_len);
int lr_write_file(const char *path, const void *data, size_t len);
int lr_mkdir_p(const char *path);

#endif /* LR_H */
