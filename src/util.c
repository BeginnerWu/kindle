#include "lr.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ---- allocation ------------------------------------------------------- */

static void lr_oom(size_t n)
{
    fprintf(stderr, "lightreader: out of memory allocating %lu bytes\n",
            (unsigned long)n);
    exit(70);
}

void *lr_xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        lr_oom(n);
    }
    return p;
}

void *lr_xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        lr_oom(n);
    }
    return q;
}

char *lr_xstrdup(const char *s)
{
    size_t n;
    char *p;

    if (!s) {
        return NULL;
    }
    n = strlen(s) + 1;
    p = lr_xmalloc(n);
    memcpy(p, s, n);
    return p;
}

/* ---- logging ---------------------------------------------------------- */

static FILE *g_log;
static const char *g_data_dir = "/mnt/us/lightreader";
static const char *g_root_dir = "/mnt/us/extensions/lightreader";

void lr_log_init(const char *path)
{
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
    if (path && path[0]) {
        g_log = fopen(path, "a");
    }
}

void lr_log(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    time_t now;
    struct tm tm_now;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    now = time(NULL);
    localtime_r(&now, &tm_now);

    /* Either the file or stderr, never both: the KUAL launcher redirects
     * stderr into the very same app.log, so writing twice would duplicate
     * every line and double the flash writes. stderr is still used when the
     * log file could not be opened (e.g. run from a shell on a dev host). */
    if (g_log) {
        fprintf(g_log, "[%02d:%02d:%02d] %s\n", tm_now.tm_hour, tm_now.tm_min,
                tm_now.tm_sec, msg);
        fflush(g_log);
    } else {
        fprintf(stderr, "[%02d:%02d:%02d] %s\n", tm_now.tm_hour, tm_now.tm_min,
                tm_now.tm_sec, msg);
    }
}

void lr_log_close(void)
{
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
}

/* ---- paths ------------------------------------------------------------ */

void lr_paths_init(const char *data_dir, const char *root_dir)
{
    if (data_dir && data_dir[0]) {
        g_data_dir = data_dir;
    }
    if (root_dir && root_dir[0]) {
        g_root_dir = root_dir;
    }
}

const char *lr_data_dir(void)
{
    return g_data_dir;
}

const char *lr_root_dir(void)
{
    return g_root_dir;
}

const char *lr_path(const char *dir, const char *name)
{
    static char slots[3][512];
    static int next;
    char *out = slots[next];

    next = (next + 1) % 3;
    snprintf(out, sizeof(slots[0]), "%s/%s", dir, name);
    return out;
}

const char *lr_data_path(const char *name)
{
    return lr_path(g_data_dir, name);
}

const char *lr_root_path(const char *name)
{
    return lr_path(g_root_dir, name);
}

/* ---- buffer ----------------------------------------------------------- */

void lr_buf_init(lr_buf *b)
{
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
}

void lr_buf_free(lr_buf *b)
{
    free(b->p);
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
}

void lr_buf_reset(lr_buf *b)
{
    b->len = 0;
    if (b->p) {
        b->p[0] = '\0';
    }
}

static void lr_buf_grow(lr_buf *b, size_t need)
{
    size_t cap;

    if (b->len + need <= b->cap) {
        return;
    }
    cap = b->cap ? b->cap : 256;
    while (cap < b->len + need) {
        cap *= 2;
    }
    b->p = lr_xrealloc(b->p, cap);
    b->cap = cap;
}

/* Every buffer stays NUL-terminated, and the NUL is never counted in ->len.
 * This is not decoration: request bodies and URLs are built here and then
 * handed to strlen()/write(). Without the invariant the request is sized from
 * whatever byte follows the buffer, which on the Kindle is usually garbage
 * (a fresh allocation is dirty there, while CI's malloc happens to be zeroed)
 * and the server answers 400. One spare byte per add is cheap insurance. */
void lr_buf_add(lr_buf *b, const void *data, size_t n)
{
    lr_buf_grow(b, n + 1);
    if (n > 0) {
        memcpy(b->p + b->len, data, n);
        b->len += n;
    }
    b->p[b->len] = '\0';
}

void lr_buf_addc(lr_buf *b, char c)
{
    lr_buf_add(b, &c, 1);
}

void lr_buf_adds(lr_buf *b, const char *s)
{
    if (s) {
        lr_buf_add(b, s, strlen(s));
    }
}

void lr_buf_addf(lr_buf *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);

    if (n < 0) {
        return;
    }
    if ((size_t)n < sizeof(tmp)) {
        lr_buf_add(b, tmp, (size_t)n);
        return;
    }
    /* Rare: grow on the heap for the long ones. */
    {
        char *big = lr_xmalloc((size_t)n + 1);
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        lr_buf_add(b, big, (size_t)n);
        free(big);
    }
}

char *lr_buf_take(lr_buf *b)
{
    char *p;

    lr_buf_addc(b, '\0');
    p = b->p;
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    return p;
}

/* ---- UTF-8 ------------------------------------------------------------ */

int lr_utf8_next(const char *s, size_t len, size_t *i, uint32_t *cp)
{
    unsigned char c;
    size_t k = *i;

    if (k >= len) {
        return 0;
    }

    c = (unsigned char)s[k];

    if (c < 0x80) {
        *cp = c;
        *i = k + 1;
        return 1;
    }

    if ((c & 0xE0) == 0xC0 && k + 1 < len &&
        ((unsigned char)s[k + 1] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)s[k + 1] & 0x3F);
        *i = k + 2;
        return 1;
    }

    if ((c & 0xF0) == 0xE0 && k + 2 < len &&
        ((unsigned char)s[k + 1] & 0xC0) == 0x80 &&
        ((unsigned char)s[k + 2] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x0F) << 12) |
              ((uint32_t)((unsigned char)s[k + 1] & 0x3F) << 6) |
              ((unsigned char)s[k + 2] & 0x3F);
        *i = k + 3;
        return 1;
    }

    if ((c & 0xF8) == 0xF0 && k + 3 < len &&
        ((unsigned char)s[k + 1] & 0xC0) == 0x80 &&
        ((unsigned char)s[k + 2] & 0xC0) == 0x80 &&
        ((unsigned char)s[k + 3] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x07) << 18) |
              ((uint32_t)((unsigned char)s[k + 1] & 0x3F) << 12) |
              ((uint32_t)((unsigned char)s[k + 2] & 0x3F) << 6) |
              ((unsigned char)s[k + 3] & 0x3F);
        *i = k + 4;
        return 1;
    }

    *cp = 0xFFFD;
    *i = k + 1;
    return 1;
}

size_t lr_utf8_encode(uint32_t cp, char out[4])
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

int lr_is_cjk(uint32_t cp)
{
    return (cp >= 0x2E80 && cp <= 0x9FFF) ||  /* radicals, kana, CJK */
           (cp >= 0xF900 && cp <= 0xFAFF) ||  /* compatibility ideographs */
           (cp >= 0xFE30 && cp <= 0xFE4F) ||  /* compatibility forms */
           (cp >= 0xFF00 && cp <= 0xFFEF) ||  /* fullwidth forms */
           (cp >= 0x20000 && cp <= 0x2FA1F);  /* extension B+ */
}

int lr_is_space(uint32_t cp)
{
    return cp == ' ' || cp == '\t' || cp == 0x00A0 || cp == 0x3000;
}

int lr_no_line_start(uint32_t cp)
{
    switch (cp) {
    case 0x3001: /* 、 */
    case 0x3002: /* 。 */
    case 0xFF0C: /* ， */
    case 0xFF0E: /* ． */
    case 0xFF1A: /* ： */
    case 0xFF1B: /* ； */
    case 0xFF1F: /* ？ */
    case 0xFF01: /* ！ */
    case 0x300D: /* 」 */
    case 0x300F: /* 』 */
    case 0x3011: /* 】 */
    case 0x3009: /* 〉 */
    case 0x300B: /* 》 */
    case 0xFF09: /* ） */
    case 0x3015: /* 〕 */
    case 0xFF3D: /* ］ */
    case 0xFF5D: /* ｝ */
    case 0x2026: /* … */
    case 0x2014: /* — */
    case 0x00B7: /* · */
    case 0x2025:
    case 0x201D: /* ” */
    case 0x2019: /* ’ */
    case ')':
    case ']':
    case '}':
    case ',':
    case '.':
    case ';':
    case ':':
    case '?':
    case '!':
    case '%':
        return 1;
    default:
        return 0;
    }
}

int lr_no_line_end(uint32_t cp)
{
    switch (cp) {
    case 0x300C: /* 「 */
    case 0x300E: /* 『 */
    case 0x3010: /* 【 */
    case 0x3008: /* 〈 */
    case 0x300A: /* 《 */
    case 0xFF08: /* （ */
    case 0x3014: /* 〔 */
    case 0xFF3B: /* ［ */
    case 0xFF5B: /* ｛ */
    case 0x201C: /* “ */
    case 0x2018: /* ‘ */
    case '(':
    case '[':
    case '{':
        return 1;
    default:
        return 0;
    }
}

/* ---- files ------------------------------------------------------------ */

char *lr_read_file(const char *path, size_t *out_len)
{
    FILE *f;
    long size;
    char *data;
    size_t got;

    f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    size = ftell(f);
    if (size < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);

    data = lr_xmalloc((size_t)size + 1);
    got = fread(data, 1, (size_t)size, f);
    fclose(f);

    data[got] = '\0';
    if (out_len) {
        *out_len = got;
    }
    return data;
}

int lr_write_file(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");

    if (!f) {
        return -1;
    }
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

int lr_mkdir_p(const char *path)
{
    char tmp[512];
    size_t i;
    size_t n;

    n = strlen(path);
    if (n == 0 || n >= sizeof(tmp)) {
        return -1;
    }
    memcpy(tmp, path, n + 1);

    for (i = 1; i < n; i++) {
        if (tmp[i] != '/') {
            continue;
        }
        tmp[i] = '\0';
        if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
            return -1;
        }
        tmp[i] = '/';
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}
