/*
 * pdf.c — self-contained PDF parser and rasteriser (see pdf.h).
 *
 * The parser is deliberately forgiving: classic xref tables, cross-reference
 * streams, object streams and a brute-force object scan as last resort. The
 * renderer is grayscale-only and writes directly into an 8bpp reader canvas.
 */
#include "pdf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "stb_image.h"
#include "stb_truetype.h"

#define PDF_MAX_DEPTH 64

/* ---- arena -------------------------------------------------------------- */

typedef union pdf_blk {
    union pdf_blk *next;
    double align_d;
    void *align_p;
} pdf_blk;

static void *pdf_alloc(lr_pdf *p, size_t n);

/* ---- object model ------------------------------------------------------- */

enum {
    PT_NULL = 0,
    PT_BOOL,
    PT_INT,
    PT_REAL,
    PT_NAME,
    PT_STR,
    PT_ARRAY,
    PT_DICT,
    PT_REF
};

typedef struct pdf_obj pdf_obj;

struct pdf_obj {
    unsigned char type;
    double num; /* bool / int / real */
    char *s;    /* name / string bytes (NUL-terminated for names) */
    size_t slen;
    int refnum;
    int refgen;
    struct pdf_obj **items;
    char **keys; /* dict only */
    int n;
    /* stream (attached to a dict object) */
    int is_stream;
    const unsigned char *raw;
    size_t raw_len;
    unsigned char *dec;
    size_t dec_len;
    int dec_state; /* 0 untried, 1 ok, 2 failed */
    int is_dct;
};

typedef struct {
    long offset;
    int gen;
    int type; /* -1 unset, 0 free, 1 normal, 2 in object stream */
    int objstm;
    int index;
} xref_ent;

typedef struct {
    struct pdf_obj *dict;
    float box[4]; /* visual box lost; kept as pdf box: x0 y0 x1 y1 */
    int rotate;
    struct pdf_obj *resources;
} pdf_page;

struct lr_pdf {
    unsigned char *data;
    size_t len;
    int owns_data; /* 0 borrowed, 1 malloc'd, 2 file mapping */
    pdf_blk *blocks;

    xref_ent *xref;
    int xref_size;
    pdf_obj **cache;
    unsigned char *cache_failed;

    pdf_obj *root;
    pdf_page *pages;
    int npages;

    char fallback_path[512];
    unsigned char *fallback_data;
    size_t fallback_len;
    stbtt_fontinfo fallback;
    int fallback_ok;
    int fallback_tried;

    void *fonts; /* pdf_font list, built by the renderer */
};

static void *pdf_alloc(lr_pdf *p, size_t n)
{
    pdf_blk *b;

    if (!p) {
        return NULL;
    }
    b = lr_xmalloc(sizeof(pdf_blk) + (n ? n : 1));
    b->next = p->blocks;
    p->blocks = b;
    memset((unsigned char *)(b + 1), 0, n ? n : 1);
    return (unsigned char *)(b + 1);
}

static pdf_obj *pdf_new(lr_pdf *p, int type)
{
    pdf_obj *o = pdf_alloc(p, sizeof(*o));

    if (o) {
        o->type = (unsigned char)type;
    }
    return o;
}

static pdf_obj *dict_get(pdf_obj *d, const char *key)
{
    int i;

    if (!d || d->type != PT_DICT || !d->keys) {
        return NULL;
    }
    for (i = 0; i < d->n; i++) {
        if (d->keys[i] && strcmp(d->keys[i], key) == 0) {
            return d->items[i];
        }
    }
    return NULL;
}

/* ---- byte helpers ------------------------------------------------------- */

static int pdf_is_ws(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
           c == '\0';
}

static int pdf_is_delim(int c)
{
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' ||
           c == ']' || c == '{' || c == '}' || c == '/' || c == '%';
}

static int pdf_hex(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* ---- inflate (zlib / DEFLATE) ------------------------------------------- */

typedef struct {
    const unsigned char *src;
    size_t len;
    size_t pos;
    unsigned long bits;
    int nbits;
} bit_reader;

static int br_bits(bit_reader *b, int need, int *out)
{
    while (b->nbits < need) {
        if (b->pos >= b->len) {
            return -1;
        }
        b->bits |= (unsigned long)b->src[b->pos++] << b->nbits;
        b->nbits += 8;
    }
    *out = (int)(b->bits & ((1UL << need) - 1UL));
    b->bits >>= need;
    b->nbits -= need;
    return 0;
}

static void br_align(bit_reader *b)
{
    b->bits = 0;
    b->nbits = 0;
}

typedef struct {
    short count[16];
    short symbol[288];
} huff_table;

static void huff_build(huff_table *h, const unsigned char *len, int n)
{
    int i;
    int offs[16];
    int total = 0;

    memset(h, 0, sizeof(*h));
    for (i = 0; i < n; i++) {
        h->count[len[i]]++;
    }
    h->count[0] = 0;
    for (i = 1; i < 16; i++) {
        offs[i] = total;
        total += h->count[i];
    }
    for (i = 0; i < n; i++) {
        if (len[i]) {
            h->symbol[offs[len[i]]++] = (short)i;
        }
    }
}

static int huff_decode(bit_reader *br, const huff_table *h, int *out)
{
    int code = 0;
    int first = 0;
    int index = 0;
    int len;

    for (len = 1; len <= 15; len++) {
        int bit;

        if (br_bits(br, 1, &bit) != 0) {
            return -1;
        }
        code |= bit;
        if (code - h->count[len] < first) {
            int at = index + (code - first);

            if (at < 0 || at >= 288) {
                return -1;
            }
            *out = h->symbol[at];
            return 0;
        }
        index += h->count[len];
        first = (first + h->count[len]) << 1;
        code <<= 1;
    }
    return -1;
}

static int zbuf_put(unsigned char **buf, size_t *len, size_t *cap,
                    unsigned char c)
{
    if (*len >= *cap) {
        size_t ncap = *cap ? *cap * 2 : 4096;
        unsigned char *nb = lr_xrealloc(*buf, ncap);

        *buf = nb;
        *cap = ncap;
    }
    (*buf)[(*len)++] = c;
    return 0;
}

/* Inflates raw DEFLATE data. Returns 0 on success with a malloc'd buffer. */
static int inflate_raw(const unsigned char *src, size_t len,
                       unsigned char **out, size_t *outlen)
{
    bit_reader br;
    unsigned char *buf = NULL;
    size_t blen = 0;
    size_t bcap = 0;
    int final = 0;

    memset(&br, 0, sizeof(br));
    br.src = src;
    br.len = len;
    while (!final) {
        int type;

        if (br_bits(&br, 1, &final) != 0 || br_bits(&br, 2, &type) != 0) {
            goto fail;
        }
        if (type == 0) {
            unsigned int lo;
            unsigned int hi;
            int l;

            br_align(&br);
            if (br.pos + 4 > br.len) {
                goto fail;
            }
            lo = (unsigned int)br.src[br.pos] |
                 ((unsigned int)br.src[br.pos + 1] << 8);
            hi = (unsigned int)br.src[br.pos + 2] |
                 ((unsigned int)br.src[br.pos + 3] << 8);
            br.pos += 4;
            if ((lo ^ 0xffffU) != hi || br.pos + lo > br.len) {
                goto fail;
            }
            for (l = 0; l < (int)lo; l++) {
                zbuf_put(&buf, &blen, &bcap, br.src[br.pos++]);
            }
        } else if (type == 1 || type == 2) {
            static const unsigned short len_base[29] = {
                3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19, 23, 27,
                31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
            };
            static const unsigned char len_ext[29] = {
                0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
            };
            static const unsigned short dist_base[30] = {
                1,    2,    3,    4,    5,    7,     9,     13,    17,    25,
                33,   49,   65,   97,   129,  193,   257,   385,   513,   769,
                1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577
            };
            static const unsigned char dist_ext[30] = {
                0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
            };
            huff_table lit;
            huff_table dst;

            if (type == 1) {
                unsigned char ll[288];
                unsigned char dl[32];
                int i;

                for (i = 0; i < 144; i++) {
                    ll[i] = 8;
                }
                for (; i < 256; i++) {
                    ll[i] = 9;
                }
                for (; i < 280; i++) {
                    ll[i] = 7;
                }
                for (; i < 288; i++) {
                    ll[i] = 8;
                }
                for (i = 0; i < 32; i++) {
                    dl[i] = 5;
                }
                huff_build(&lit, ll, 288);
                huff_build(&dst, dl, 32);
            } else {
                static const unsigned char order[19] = {
                    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14,
                    1, 15
                };
                unsigned char cl[19];
                unsigned char ll[320];
                unsigned char dl[32];
                huff_table clh;
                int hlit;
                int hdist;
                int hclen;
                int i;

                if (br_bits(&br, 5, &hlit) != 0 || br_bits(&br, 5, &hdist) != 0 ||
                    br_bits(&br, 4, &hclen) != 0) {
                    goto fail;
                }
                hlit += 257;
                hdist += 1;
                hclen += 4;
                if (hlit > 286 || hdist > 30) {
                    goto fail;
                }
                memset(cl, 0, sizeof(cl));
                for (i = 0; i < hclen; i++) {
                    int v;

                    if (br_bits(&br, 3, &v) != 0) {
                        goto fail;
                    }
                    cl[order[i]] = (unsigned char)v;
                }
                huff_build(&clh, cl, 19);
                memset(ll, 0, sizeof(ll));
                i = 0;
                while (i < hlit + hdist) {
                    int sym;

                    if (huff_decode(&br, &clh, &sym) != 0) {
                        goto fail;
                    }
                    if (sym < 16) {
                        ll[i++] = (unsigned char)sym;
                    } else if (sym == 16) {
                        int prev;
                        int rep;

                        if (i == 0 || br_bits(&br, 2, &rep) != 0) {
                            goto fail;
                        }
                        prev = ll[i - 1];
                        for (rep += 3; rep > 0 && i < hlit + hdist; rep--) {
                            ll[i++] = (unsigned char)prev;
                        }
                    } else if (sym == 17) {
                        int rep;

                        if (br_bits(&br, 3, &rep) != 0) {
                            goto fail;
                        }
                        for (rep += 3; rep > 0 && i < hlit + hdist; rep--) {
                            ll[i++] = 0;
                        }
                    } else {
                        int rep;

                        if (br_bits(&br, 7, &rep) != 0) {
                            goto fail;
                        }
                        for (rep += 11; rep > 0 && i < hlit + hdist; rep--) {
                            ll[i++] = 0;
                        }
                    }
                }
                if (i != hlit + hdist) {
                    goto fail;
                }
                memcpy(dl, ll + hlit, (size_t)hdist);
                huff_build(&lit, ll, hlit);
                huff_build(&dst, dl, hdist);
            }

            for (;;) {
                int sym;

                if (huff_decode(&br, &lit, &sym) != 0) {
                    goto fail;
                }
                if (sym < 256) {
                    zbuf_put(&buf, &blen, &bcap, (unsigned char)sym);
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    int di;
                    int extra;
                    int copy;
                    size_t dist;
                    size_t i;

                    if (li < 0 || li >= 29) {
                        goto fail;
                    }
                    copy = len_base[li];
                    if (len_ext[li]) {
                        if (br_bits(&br, len_ext[li], &extra) != 0) {
                            goto fail;
                        }
                        copy += extra;
                    }
                    if (huff_decode(&br, &dst, &di) != 0 || di >= 30) {
                        goto fail;
                    }
                    dist = dist_base[di];
                    if (dist_ext[di]) {
                        if (br_bits(&br, dist_ext[di], &extra) != 0) {
                            goto fail;
                        }
                        dist += (size_t)extra;
                    }
                    if (dist == 0 || dist > blen) {
                        goto fail;
                    }
                    for (i = 0; i < (size_t)copy; i++) {
                        zbuf_put(&buf, &blen, &bcap, buf[blen - dist]);
                    }
                }
            }
        } else {
            goto fail;
        }
    }
    *out = buf;
    *outlen = blen;
    return 0;

fail:
    free(buf);
    return -1;
}

static int inflate_zlib(const unsigned char *src, size_t len,
                        unsigned char **out, size_t *outlen)
{
    if (len < 2 || (src[0] & 0x0f) != 8) {
        return -1;
    }
    if ((((unsigned int)src[0] << 8) | src[1]) % 31 != 0) {
        return -1;
    }
    if (src[1] & 0x20) {
        return -1; /* preset dictionary: not used by PDF */
    }
    return inflate_raw(src + 2, len - 2, out, outlen);
}

/* ---- stream filters ----------------------------------------------------- */

static unsigned char *ascii_hex_decode(const unsigned char *src, size_t len,
                                       size_t *outlen)
{
    unsigned char *out = lr_xmalloc(len / 2 + 2);
    size_t n = 0;
    int hi = -1;
    size_t i;

    for (i = 0; i < len; i++) {
        int c = src[i];

        if (c == '>') {
            break;
        }
        if (pdf_is_ws(c)) {
            continue;
        }
        c = pdf_hex(c);
        if (c < 0) {
            continue;
        }
        if (hi < 0) {
            hi = c;
        } else {
            out[n++] = (unsigned char)((hi << 4) | c);
            hi = -1;
        }
    }
    if (hi >= 0) {
        out[n++] = (unsigned char)(hi << 4);
    }
    *outlen = n;
    return out;
}

static unsigned char *ascii85_decode(const unsigned char *src, size_t len,
                                     size_t *outlen)
{
    unsigned char *out = lr_xmalloc(len + 8);
    size_t n = 0;
    unsigned long tuple = 0;
    int count = 0;
    size_t i;

    for (i = 0; i < len; i++) {
        int c = src[i];

        if (pdf_is_ws(c)) {
            continue;
        }
        if (c == '~') {
            break;
        }
        if (c == 'z' && count == 0) {
            out[n++] = 0;
            out[n++] = 0;
            out[n++] = 0;
            out[n++] = 0;
            continue;
        }
        if (c < '!' || c > 'u') {
            continue;
        }
        tuple = tuple * 85UL + (unsigned long)(c - '!');
        count++;
        if (count == 5) {
            out[n++] = (unsigned char)((tuple >> 24) & 0xff);
            out[n++] = (unsigned char)((tuple >> 16) & 0xff);
            out[n++] = (unsigned char)((tuple >> 8) & 0xff);
            out[n++] = (unsigned char)(tuple & 0xff);
            tuple = 0;
            count = 0;
        }
    }
    if (count > 1) {
        int k;

        for (k = count; k < 5; k++) {
            tuple = tuple * 85UL + 84UL;
        }
        for (k = 0; k < count - 1; k++) {
            out[n++] = (unsigned char)((tuple >> (24 - 8 * k)) & 0xff);
        }
    }
    *outlen = n;
    return out;
}

static unsigned char *runlength_decode(const unsigned char *src, size_t len,
                                       size_t *outlen)
{
    unsigned char *out = lr_xmalloc(len * 2 + 8);
    size_t n = 0;
    size_t i = 0;

    while (i < len) {
        int c = src[i++];

        if (c == 128) {
            break;
        }
        if (c < 128) {
            int k;

            for (k = 0; k <= c && i < len; k++) {
                out[n++] = src[i++];
            }
        } else if (i < len) {
            int k;
            unsigned char v = src[i++];

            for (k = 0; k < 257 - c; k++) {
                out[n++] = v;
            }
        }
    }
    *outlen = n;
    return out;
}

static unsigned char *lzw_decode(const unsigned char *src, size_t len,
                                 int early, size_t *outlen)
{
    short prefix[4096];
    unsigned char suffix[4096];
    unsigned char first[4096];
    unsigned char stack[4096];
    unsigned char *out = lr_xmalloc(len * 4 + 16);
    size_t n = 0;
    unsigned long bitbuf = 0;
    int bitcnt = 0;
    size_t pos = 0;
    int next = 258;
    int width = 9;
    int prev = -1;
    int i;

    for (i = 0; i < 256; i++) {
        prefix[i] = -1;
        suffix[i] = (unsigned char)i;
        first[i] = (unsigned char)i;
    }
    for (;;) {
        int code;

        while (bitcnt < width) {
            if (pos >= len) {
                break;
            }
            bitbuf = (bitbuf << 8) | src[pos++];
            bitcnt += 8;
        }
        if (bitcnt < width) {
            break;
        }
        bitcnt -= width;
        code = (int)((bitbuf >> bitcnt) & ((1UL << width) - 1UL));
        if (code == 256) {
            next = 258;
            width = 9;
            prev = -1;
            continue;
        }
        if (code == 257) {
            break;
        }
        {
            int cur = code;
            int sp = 0;
            int limit = 0;
            unsigned char fc;

            if (code >= next) {
                if (prev < 0) {
                    break;
                }
                stack[sp++] = first[prev];
                cur = prev;
            }
            while (cur >= 258) {
                if (sp >= 4095 || ++limit > 4096) {
                    free(out);
                    return NULL;
                }
                stack[sp++] = suffix[cur];
                cur = prefix[cur];
            }
            if (cur < 0 || cur >= 256) {
                free(out);
                return NULL;
            }
            fc = (unsigned char)cur;
            stack[sp++] = fc;
            while (sp > 0) {
                out[n++] = stack[--sp];
            }
            if (prev >= 0 && next < 4096) {
                prefix[next] = (short)prev;
                suffix[next] = fc;
                first[next] = first[prev];
                next++;
                if (next + (early ? 1 : 0) >= (1 << width) && width < 12) {
                    width++;
                }
            }
            prev = code;
        }
    }
    *outlen = n;
    return out;
}

static unsigned char paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;

    if (pa <= pb && pa <= pc) {
        return (unsigned char)a;
    }
    return (unsigned char)(pb <= pc ? b : c);
}

/* PNG (10..15) and TIFF (2) predictors. Returns a malloc'd result. */
static unsigned char *apply_predictor(const unsigned char *in, size_t len,
                                      int predictor, int columns, int colors,
                                      int bpc, size_t *outlen)
{
    unsigned char *out;
    int bpp;
    int rowbytes;
    size_t rows;
    size_t y;

    if (predictor <= 1 || columns <= 0 || colors <= 0 || bpc <= 0 ||
        bpc > 16) {
        out = lr_xmalloc(len ? len : 1);
        memcpy(out, in, len);
        *outlen = len;
        return out;
    }
    if (predictor == 2) {
        if (bpc != 8) {
            out = lr_xmalloc(len ? len : 1);
            memcpy(out, in, len);
            *outlen = len;
            return out;
        }
        out = lr_xmalloc(len ? len : 1);
        memcpy(out, in, len);
        bpp = colors;
        rowbytes = columns * bpp;
        rows = rowbytes > 0 ? len / (size_t)rowbytes : 0;
        for (y = 0; y < rows; y++) {
            unsigned char *row = out + y * (size_t)rowbytes;
            int x;

            for (x = bpp; x < rowbytes; x++) {
                row[x] = (unsigned char)(row[x] + row[x - bpp]);
            }
        }
        *outlen = len;
        return out;
    }
    bpp = (colors * bpc + 7) / 8;
    if (bpp < 1) {
        bpp = 1;
    }
    rowbytes = (columns * colors * bpc + 7) / 8;
    if (len < (size_t)rowbytes + 1) {
        out = lr_xmalloc(1);
        *outlen = 0;
        return out;
    }
    rows = len / ((size_t)rowbytes + 1);
    out = lr_xmalloc(rows * (size_t)rowbytes + 1);
    {
        const unsigned char *prev = NULL;

        for (y = 0; y < rows; y++) {
            const unsigned char *srcrow = in + y * ((size_t)rowbytes + 1);
            unsigned char filt = srcrow[0];
            unsigned char *dst = out + y * (size_t)rowbytes;
            int x;

            srcrow++;
            for (x = 0; x < rowbytes; x++) {
                int a = x >= bpp ? dst[x - bpp] : 0;
                int b = prev ? prev[x] : 0;
                int c = (prev && x >= bpp) ? prev[x - bpp] : 0;
                int v = srcrow[x];

                if (filt == 1) {
                    v += a;
                } else if (filt == 2) {
                    v += b;
                } else if (filt == 3) {
                    v += (a + b) / 2;
                } else if (filt == 4) {
                    v += paeth(a, b, c);
                }
                dst[x] = (unsigned char)(v & 0xff);
            }
            prev = dst;
        }
    }
    *outlen = rows * (size_t)rowbytes;
    return out;
}

/* ---- object parser ------------------------------------------------------ */

typedef struct {
    lr_pdf *p;
    const unsigned char *d;
    size_t n;
    size_t pos;
    int depth;
} pparse;

static void pp_skip(pparse *pp)
{
    while (pp->pos < pp->n) {
        unsigned char c = pp->d[pp->pos];

        if (pdf_is_ws(c)) {
            pp->pos++;
        } else if (c == '%') {
            while (pp->pos < pp->n && pp->d[pp->pos] != '\n' &&
                   pp->d[pp->pos] != '\r') {
                pp->pos++;
            }
        } else {
            break;
        }
    }
}

static int pp_word(pparse *pp, const char *w)
{
    size_t l = strlen(w);

    if (pp->pos + l <= pp->n && memcmp(pp->d + pp->pos, w, l) == 0) {
        if (pp->pos + l == pp->n || pdf_is_ws(pp->d[pp->pos + l]) ||
            pdf_is_delim(pp->d[pp->pos + l])) {
            pp->pos += l;
            return 1;
        }
    }
    return 0;
}

static char *dup_bytes(lr_pdf *p, const unsigned char *s, size_t n)
{
    char *out = pdf_alloc(p, n + 1);

    if (out) {
        memcpy(out, s, n);
        out[n] = '\0';
    }
    return out;
}

static int scan_number(const unsigned char *d, size_t n, size_t *pos,
                       int *isint, double *val)
{
    size_t s = *pos;
    size_t i = s;
    char tmp[80];
    size_t tl = 0;
    int dot = 0;
    int exp = 0;

    if (i < n && (d[i] == '+' || d[i] == '-')) {
        tmp[tl++] = (char)d[i++];
    }
    while (i < n) {
        unsigned char c = d[i];

        if (c >= '0' && c <= '9') {
            if (tl < sizeof(tmp) - 1) {
                tmp[tl++] = (char)c;
            }
            i++;
        } else if (c == '.' && !dot && !exp) {
            dot = 1;
            if (tl < sizeof(tmp) - 1) {
                tmp[tl++] = (char)c;
            }
            i++;
        } else if ((c == 'e' || c == 'E') && !exp) {
            size_t j = i + 1;

            if (j < n && (d[j] == '+' || d[j] == '-')) {
                j++;
            }
            if (j >= n || d[j] < '0' || d[j] > '9') {
                break;
            }
            exp = 1;
            if (tl < sizeof(tmp) - 1) {
                tmp[tl++] = (char)c;
            }
            i++;
            if (i < n && (d[i] == '+' || d[i] == '-')) {
                if (tl < sizeof(tmp) - 1) {
                    tmp[tl++] = (char)d[i];
                }
                i++;
            }
        } else {
            break;
        }
    }
    if (tl == 0 || (tl == 1 && (tmp[0] == '+' || tmp[0] == '-' || tmp[0] == '.'))) {
        return -1;
    }
    if (i < n && !pdf_is_ws(d[i]) && !pdf_is_delim(d[i])) {
        return -1;
    }
    tmp[tl] = '\0';
    *isint = !dot && !exp;
    *val = strtod(tmp, NULL);
    *pos = i;
    return 0;
}

/* Growable byte buffer for string tokens. Previously these tokens were
 * allocated with the remaining file length as capacity, which turned a tiny
 * name such as /Type into a ~100 MB allocation on a large scanned PDF. */
typedef struct {
    unsigned char *p;
    size_t len;
    size_t cap;
} pstrbuf;

static void psb_put(pstrbuf *b, unsigned char c)
{
    if (b->len + 2 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 32;

        while (ncap < b->len + 2) {
            ncap *= 2;
        }
        b->p = lr_xrealloc(b->p, ncap);
        b->cap = ncap;
    }
    b->p[b->len++] = c;
}

static char *psb_finish(lr_pdf *p, pstrbuf *b, size_t *outlen)
{
    char *out = pdf_alloc(p, b->len + 1);

    if (out) {
        if (b->len) {
            memcpy(out, b->p, b->len);
        }
        out[b->len] = '\0';
    }
    if (outlen) {
        *outlen = b->len;
    }
    free(b->p);
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    return out;
}

static char *parse_name_bytes(pparse *pp, size_t *outlen)
{
    pstrbuf b = {NULL, 0, 0};

    pp->pos++; /* '/' */
    while (pp->pos < pp->n) {
        unsigned char c = pp->d[pp->pos];

        if (pdf_is_ws(c) || pdf_is_delim(c)) {
            break;
        }
        if (c == '#' && pp->pos + 2 < pp->n) {
            int h1 = pdf_hex(pp->d[pp->pos + 1]);
            int h2 = pdf_hex(pp->d[pp->pos + 2]);

            if (h1 >= 0 && h2 >= 0) {
                c = (unsigned char)((h1 << 4) | h2);
                pp->pos += 2;
            }
        }
        psb_put(&b, c);
        pp->pos++;
    }
    return psb_finish(pp->p, &b, outlen);
}

static pdf_obj *parse_name(pparse *pp)
{
    pdf_obj *o = pdf_new(pp->p, PT_NAME);
    size_t len = 0;

    if (!o) {
        return NULL;
    }
    o->s = parse_name_bytes(pp, &len);
    o->slen = len;
    return o;
}

static pdf_obj *parse_literal_string(pparse *pp)
{
    pdf_obj *o = pdf_new(pp->p, PT_STR);
    pstrbuf b = {NULL, 0, 0};
    size_t n = 0;
    int depth = 1;
    int line_start = 1;

    if (!o) {
        return NULL;
    }
    pp->pos++; /* '(' */
    while (pp->pos < pp->n && depth > 0) {
        unsigned char c = pp->d[pp->pos++];

        if (c == '\\') {
            unsigned char e;

            if (pp->pos >= pp->n) {
                break;
            }
            e = pp->d[pp->pos++];
            if (e == 'n') {
                psb_put(&b, '\n');
            } else if (e == 'r') {
                psb_put(&b, '\r');
            } else if (e == 't') {
                psb_put(&b, '\t');
            } else if (e == 'b') {
                psb_put(&b, '\b');
            } else if (e == 'f') {
                psb_put(&b, '\f');
            } else if (e == '\r') {
                if (pp->pos < pp->n && pp->d[pp->pos] == '\n') {
                    pp->pos++;
                }
            } else if (e == '\n') {
                /* line continuation */
            } else if (e >= '0' && e <= '7') {
                int v = e - '0';
                int k;

                for (k = 0; k < 2 && pp->pos < pp->n &&
                            pp->d[pp->pos] >= '0' && pp->d[pp->pos] <= '7';
                     k++) {
                    v = v * 8 + (pp->d[pp->pos++] - '0');
                }
                psb_put(&b, (unsigned char)(v & 0xff));
            } else {
                psb_put(&b, e);
            }
            line_start = 0;
        } else if (c == '(') {
            depth++;
            psb_put(&b, '(');
            line_start = 0;
        } else if (c == ')') {
            depth--;
            if (depth > 0) {
                psb_put(&b, ')');
            }
            line_start = 0;
        } else if (c == '\r') {
            if (pp->pos < pp->n && pp->d[pp->pos] == '\n') {
                pp->pos++;
            }
            if (!line_start) {
                psb_put(&b, '\n');
            }
            line_start = 1;
        } else if (c == '\n') {
            if (!line_start) {
                psb_put(&b, '\n');
            }
            line_start = 1;
        } else {
            psb_put(&b, c);
            line_start = 0;
        }
    }
    o->s = psb_finish(pp->p, &b, &n);
    o->slen = n;
    return o;
}

static pdf_obj *parse_hex_string(pparse *pp)
{
    pdf_obj *o = pdf_new(pp->p, PT_STR);
    pstrbuf b = {NULL, 0, 0};
    size_t n = 0;
    int hi = -1;

    if (!o) {
        return NULL;
    }
    pp->pos++; /* '<' */
    while (pp->pos < pp->n) {
        unsigned char c = pp->d[pp->pos++];

        if (c == '>') {
            break;
        }
        if (pdf_is_ws(c)) {
            continue;
        }
        {
            int h = pdf_hex(c);

            if (h < 0) {
                continue;
            }
            if (hi < 0) {
                hi = h;
            } else {
                psb_put(&b, (unsigned char)((hi << 4) | h));
                hi = -1;
            }
        }
    }
    if (hi >= 0) {
        psb_put(&b, (unsigned char)(hi << 4));
    }
    o->s = psb_finish(pp->p, &b, &n);
    o->slen = n;
    return o;
}

static long stream_length_hint(lr_pdf *p, pdf_obj *dict, int allow_resolve,
                               size_t raw_start, size_t n)
{
    pdf_obj *len = dict_get(dict, "Length");
    int guard = 0;

    (void)p;
    while (len && len->type == PT_REF && allow_resolve && guard++ < 16) {
        int num = len->refnum;

        if (num <= 0 || num >= p->xref_size || !p->xref ||
            p->xref[num].type != 1 || !p->cache || !p->cache[num]) {
            break;
        }
        len = p->cache[num];
    }
    if (len && (len->type == PT_INT || len->type == PT_REAL)) {
        long v = (long)len->num;

        if (v >= 0 && raw_start + (size_t)v <= n) {
            return v;
        }
    }
    /* Fallback: scan for "endstream". */
    {
        const char *needle = "endstream";
        size_t i;
        size_t nl = 9;

        if (raw_start + nl <= n) {
            for (i = raw_start; i + nl <= n; i++) {
                if (memcmp(p->data + i, needle, nl) == 0) {
                    size_t end = i;

                    if (end > raw_start && p->data[end - 1] == '\n') {
                        end--;
                    }
                    if (end > raw_start && p->data[end - 1] == '\r') {
                        end--;
                    }
                    return (long)(end - raw_start);
                }
            }
        }
    }
    return -1;
}

static pdf_obj *parse_value_inner(pparse *pp, int allow_stream);

static pdf_obj *parse_dict(pparse *pp, int allow_stream)
{
    pdf_obj *o = pdf_new(pp->p, PT_DICT);
    pdf_obj **items = NULL;
    char **keys = NULL;
    int count = 0;
    int cap = 0;

    if (!o) {
        return NULL;
    }
    pp->pos += 2; /* << */
    for (;;) {
        pdf_obj *k;
        pdf_obj *v;

        pp_skip(pp);
        if (pp->pos + 1 < pp->n && pp->d[pp->pos] == '>' &&
            pp->d[pp->pos + 1] == '>') {
            pp->pos += 2;
            break;
        }
        if (pp->pos >= pp->n || pp->depth > PDF_MAX_DEPTH) {
            free(items);
            free(keys);
            return NULL;
        }
        k = parse_value_inner(pp, 0);
        if (!k || k->type != PT_NAME) {
            free(items);
            free(keys);
            return NULL;
        }
        v = parse_value_inner(pp, 0);
        if (!v) {
            free(items);
            free(keys);
            return NULL;
        }
        if (count >= cap) {
            int ncap = cap ? cap * 2 : 8;

            items = lr_xrealloc(items, (size_t)ncap * sizeof(*items));
            keys = lr_xrealloc(keys, (size_t)ncap * sizeof(*keys));
            cap = ncap;
        }
        items[count] = v;
        keys[count] = k->s;
        count++;
    }
    if (count > 0) {
        o->items = pdf_alloc(pp->p, (size_t)count * sizeof(*items));
        o->keys = pdf_alloc(pp->p, (size_t)count * sizeof(*keys));
        if (!o->items || !o->keys) {
            free(items);
            free(keys);
            return NULL;
        }
        memcpy(o->items, items, (size_t)count * sizeof(*items));
        memcpy(o->keys, keys, (size_t)count * sizeof(*keys));
    }
    o->n = count;
    free(items);
    free(keys);

    if (allow_stream) {
        size_t save = pp->pos;

        pp_skip(pp);
        if (pp->pos + 6 <= pp->n && memcmp(pp->d + pp->pos, "stream", 6) == 0) {
            size_t start;
            long hint;
            size_t raw_start;

            pp->pos += 6;
            if (pp->pos < pp->n && pp->d[pp->pos] == '\r') {
                pp->pos++;
            }
            if (pp->pos < pp->n && pp->d[pp->pos] == '\n') {
                pp->pos++;
            }
            raw_start = pp->pos;
            hint = stream_length_hint(pp->p, o, pp->depth == 0, raw_start,
                                      pp->n);
            if (hint < 0) {
                pp->pos = save;
                return o;
            }
            start = raw_start;
            o->is_stream = 1;
            o->raw = pp->d + start;
            o->raw_len = (size_t)hint;
            pp->pos = start + (size_t)hint;
        } else {
            pp->pos = save;
        }
    }
    return o;
}

static pdf_obj *parse_array(pparse *pp)
{
    pdf_obj *o = pdf_new(pp->p, PT_ARRAY);
    pdf_obj **items = NULL;
    int count = 0;
    int cap = 0;

    if (!o) {
        return NULL;
    }
    pp->pos++; /* '[' */
    for (;;) {
        pdf_obj *v;

        pp_skip(pp);
        if (pp->pos >= pp->n) {
            free(items);
            return NULL;
        }
        if (pp->d[pp->pos] == ']') {
            pp->pos++;
            break;
        }
        if (pp->depth > PDF_MAX_DEPTH) {
            free(items);
            return NULL;
        }
        v = parse_value_inner(pp, 0);
        if (!v) {
            free(items);
            return NULL;
        }
        if (count >= cap) {
            int ncap = cap ? cap * 2 : 8;

            items = lr_xrealloc(items, (size_t)ncap * sizeof(*items));
            cap = ncap;
        }
        items[count++] = v;
    }
    if (count > 0) {
        o->items = pdf_alloc(pp->p, (size_t)count * sizeof(*items));
        if (!o->items) {
            free(items);
            return NULL;
        }
        memcpy(o->items, items, (size_t)count * sizeof(*items));
    }
    o->n = count;
    free(items);
    return o;
}

static pdf_obj *parse_value_inner(pparse *pp, int allow_stream)
{
    pdf_obj *o = NULL;
    unsigned char c;

    pp_skip(pp);
    if (pp->pos >= pp->n) {
        return NULL;
    }
    c = pp->d[pp->pos];

    if (c == '<') {
        if (pp->pos + 1 < pp->n && pp->d[pp->pos + 1] == '<') {
            pp->depth++;
            o = parse_dict(pp, allow_stream);
            pp->depth--;
            return o;
        }
        return parse_hex_string(pp);
    }
    if (c == '[') {
        pp->depth++;
        o = parse_array(pp);
        pp->depth--;
        return o;
    }
    if (c == '(') {
        return parse_literal_string(pp);
    }
    if (c == '/') {
        return parse_name(pp);
    }
    if (c == ']' || c == '>' || c == ')' || c == '}' || c == '{') {
        return NULL;
    }
    if (pp_word(pp, "true")) {
        o = pdf_new(pp->p, PT_BOOL);
        if (o) {
            o->num = 1;
        }
        return o;
    }
    if (pp_word(pp, "false")) {
        o = pdf_new(pp->p, PT_BOOL);
        return o;
    }
    if (pp_word(pp, "null")) {
        return pdf_new(pp->p, PT_NULL);
    }
    {
        size_t save = pp->pos;
        size_t end1;
        int isint = 0;
        double val = 0;

        if (scan_number(pp->d, pp->n, &pp->pos, &isint, &val) == 0) {
            end1 = pp->pos;
            if (isint && val >= 0 && val < 100000000.0) {
                size_t save2;
                int isint2 = 0;
                double gen = 0;

                pp_skip(pp);
                save2 = pp->pos;
                if (scan_number(pp->d, pp->n, &pp->pos, &isint2, &gen) == 0 &&
                    isint2 && gen >= 0 && gen < 65536.0) {
                    pp_skip(pp);
                    if (pp_word(pp, "R")) {
                        o = pdf_new(pp->p, PT_REF);
                        if (o) {
                            o->refnum = (int)val;
                            o->refgen = (int)gen;
                        }
                        return o;
                    }
                }
                pp->pos = save2;
            }
            pp->pos = end1;
            o = pdf_new(pp->p, isint ? PT_INT : PT_REAL);
            if (o) {
                o->num = val;
            }
            return o;
        }
        pp->pos = save;
    }
    return NULL;
}

static pdf_obj *parse_indirect_at(lr_pdf *p, size_t offset, int allow_resolve,
                                  int *out_num, int *out_gen)
{
    pparse pp;
    size_t save;
    int isint = 0;
    double num = 0;
    double gen = 0;
    pdf_obj *o;

    if (offset >= p->len) {
        return NULL;
    }
    pp.p = p;
    pp.d = p->data;
    pp.n = p->len;
    pp.pos = offset;
    pp.depth = 0;
    pp_skip(&pp);
    if (scan_number(pp.d, pp.n, &pp.pos, &isint, &num) != 0 || !isint) {
        return NULL;
    }
    pp_skip(&pp);
    if (scan_number(pp.d, pp.n, &pp.pos, &isint, &gen) != 0 || !isint) {
        return NULL;
    }
    pp_skip(&pp);
    if (!pp_word(&pp, "obj")) {
        return NULL;
    }
    pp.depth = 0;
    save = pp.pos;
    o = parse_value_inner(&pp, 1);
    if (!o && pp.pos == save) {
        return NULL;
    }
    if (out_num) {
        *out_num = (int)num;
    }
    if (out_gen) {
        *out_gen = (int)gen;
    }
    (void)allow_resolve;
    return o;
}

/* ---- stream decoding ---------------------------------------------------- */

static pdf_obj *pdf_resolve(lr_pdf *p, pdf_obj *o);

static int stream_decode(lr_pdf *p, pdf_obj *o, const unsigned char **out,
                         size_t *len, int *is_dct);

/* ---- xref --------------------------------------------------------------- */

static void xref_init(lr_pdf *p, int size)
{
    int i;

    if (size < 16) {
        size = 16;
    }
    p->xref = lr_xmalloc((size_t)size * sizeof(*p->xref));
    p->cache = lr_xmalloc((size_t)size * sizeof(*p->cache));
    p->cache_failed = lr_xmalloc((size_t)size);
    memset(p->cache_failed, 0, (size_t)size);
    memset(p->cache, 0, (size_t)size * sizeof(*p->cache));
    for (i = 0; i < size; i++) {
        p->xref[i].offset = -1;
        p->xref[i].type = -1;
    }
    p->xref_size = size;
}

static int xref_ensure(lr_pdf *p, int num)
{
    int old;
    int nsize;
    int i;

    if (num < p->xref_size) {
        return 0;
    }
    old = p->xref_size;
    nsize = old ? old : 64;
    while (nsize <= num) {
        nsize *= 2;
    }
    p->xref = lr_xrealloc(p->xref, (size_t)nsize * sizeof(*p->xref));
    p->cache = lr_xrealloc(p->cache, (size_t)nsize * sizeof(*p->cache));
    p->cache_failed = lr_xrealloc(p->cache_failed, (size_t)nsize);
    memset(p->cache_failed + old, 0, (size_t)(nsize - old));
    memset(p->cache + old, 0, (size_t)(nsize - old) * sizeof(*p->cache));
    for (i = old; i < nsize; i++) {
        p->xref[i].offset = -1;
        p->xref[i].type = -1;
    }
    p->xref_size = nsize;
    return 0;
}

static void xref_set(lr_pdf *p, int num, int type, long offset, int gen,
                     int objstm, int index)
{
    if (num < 0) {
        return;
    }
    xref_ensure(p, num);
    if (num <= 0 || num >= p->xref_size) {
        return;
    }
    if (p->xref[num].type != -1 &&
        !(p->xref[num].type == 0 && type == 2)) {
        return; /* newer revisions win */
    }
    p->xref[num].type = type;
    p->xref[num].offset = offset;
    p->xref[num].gen = gen;
    p->xref[num].objstm = objstm;
    p->xref[num].index = index;
}

static int kw_at(lr_pdf *p, size_t pos, const char *kw)
{
    size_t l = strlen(kw);

    while (pos < p->len && pdf_is_ws(p->data[pos])) {
        pos++;
    }
    if (pos + l > p->len || memcmp(p->data + pos, kw, l) != 0) {
        return 0;
    }
    if (pos + l == p->len || pdf_is_ws(p->data[pos + l]) ||
        pdf_is_delim(p->data[pos + l])) {
        return 1;
    }
    return 0;
}

static pdf_obj *parse_trailer_like(lr_pdf *p, size_t pos)
{
    pparse pp;

    pp.p = p;
    pp.d = p->data;
    pp.n = p->len;
    pp.pos = pos;
    pp.depth = 0;
    pp_skip(&pp);
    if (pp.pos + 1 < pp.n && pp.d[pp.pos] == '<' && pp.d[pp.pos + 1] == '<') {
        return parse_dict(&pp, 0);
    }
    return NULL;
}

/* Parses a classic xref subsection table starting at `offset` ("xref").
 * Returns the trailer dictionary or NULL. */
static pdf_obj *parse_classic_xref(lr_pdf *p, size_t offset, int *prev_out,
                                   int *xrefstm_out, int *encrypted)
{
    pparse pp;
    pdf_obj *trailer;

    pp.p = p;
    pp.d = p->data;
    pp.n = p->len;
    pp.pos = offset + 4;
    pp.depth = 0;
    *prev_out = -1;
    *xrefstm_out = -1;
    for (;;) {
        size_t p1;
        int isint = 0;
        double a = 0;
        double b = 0;
        int start;
        int count;
        int i;

        pp_skip(&pp);
        if (kw_at(p, pp.pos, "trailer")) {
            pp.pos += 7;
            break;
        }
        if (scan_number(pp.d, pp.n, &pp.pos, &isint, &a) != 0 || !isint) {
            return NULL;
        }
        pp_skip(&pp);
        if (scan_number(pp.d, pp.n, &pp.pos, &isint, &b) != 0 || !isint) {
            return NULL;
        }
        start = (int)a;
        count = (int)b;
        if (start < 0 || count < 0 || count > 1000000) {
            return NULL;
        }
        p1 = pp.pos;
        for (i = 0; i < count; i++) {
            int isi = 0;
            double off = 0;
            double gen = 0;
            int typ = -1;

            pp_skip(&pp);
            /* Each entry is normally 20 bytes; parse three tokens per line. */
            if (scan_number(pp.d, pp.n, &pp.pos, &isi, &off) != 0) {
                return NULL;
            }
            pp_skip(&pp);
            if (scan_number(pp.d, pp.n, &pp.pos, &isi, &gen) != 0) {
                return NULL;
            }
            pp_skip(&pp);
            if (pp.pos < pp.n && pp.d[pp.pos] == 'n') {
                typ = 1;
                pp.pos++;
            } else if (pp.pos < pp.n && pp.d[pp.pos] == 'f') {
                typ = 0;
                pp.pos++;
            } else {
                return NULL;
            }
            /* skip rest of the entry line */
            while (pp.pos < pp.n && pp.d[pp.pos] != '\n' &&
                   pp.d[pp.pos] != '\r') {
                pp.pos++;
            }
            if (typ == 1 || typ == 0) {
                xref_set(p, start + i, typ, (long)off, (int)gen, 0, 0);
            }
        }
        if (pp.pos == p1) {
            return NULL;
        }
    }
    trailer = parse_trailer_like(p, pp.pos);
    if (trailer && trailer->type == PT_DICT) {
        pdf_obj *v = dict_get(trailer, "Prev");
        pdf_obj *xs = dict_get(trailer, "XRefStm");
        pdf_obj *enc = dict_get(trailer, "Encrypt");

        if (v && (v->type == PT_INT || v->type == PT_REAL)) {
            *prev_out = (int)v->num;
        }
        if (xs && (xs->type == PT_INT || xs->type == PT_REAL)) {
            *xrefstm_out = (int)xs->num;
        }
        if (enc && enc->type != PT_NULL) {
            *encrypted = 1;
        }
    }
    return trailer;
}

/* Parses an xref stream object at `offset`. Fills trailer_out, prev_out and
 * encrypted; returns 0 on success. */
static int parse_xref_stream(lr_pdf *p, size_t offset, pdf_obj **trailer_out,
                             int *prev_out, int *encrypted)
{
    pdf_obj *o;
    const unsigned char *data;
    size_t dlen;
    int is_dct = 0;
    pdf_obj *wobj;
    int w[3] = {1, 2, 1};
    long size = 0;
    long index[64];
    int nindex = 0;
    pdf_obj *idx;
    size_t pos = 0;
    int i;
    pdf_obj *v;

    *trailer_out = NULL;
    *prev_out = -1;
    o = parse_indirect_at(p, offset, 0, NULL, NULL);
    if (!o || o->type != PT_DICT || !o->is_stream) {
        return -1;
    }
    if (stream_decode(p, o, &data, &dlen, &is_dct) != 0 || is_dct) {
        return -1;
    }
    wobj = dict_get(o, "W");
    if (!wobj || wobj->type != PT_ARRAY || wobj->n < 3) {
        return -1;
    }
    for (i = 0; i < 3; i++) {
        pdf_obj *x = wobj->items[i];

        if (x && (x->type == PT_INT || x->type == PT_REAL)) {
            w[i] = (int)x->num;
        }
        if (w[i] < 0 || w[i] > 8) {
            return -1;
        }
    }
    v = dict_get(o, "Size");
    if (v && (v->type == PT_INT || v->type == PT_REAL)) {
        size = (long)v->num;
    }
    idx = dict_get(o, "Index");
    if (idx && idx->type == PT_ARRAY) {
        for (i = 0; i + 1 < idx->n && nindex < 64; i += 2) {
            pdf_obj *a = idx->items[i];
            pdf_obj *b = idx->items[i + 1];

            if (a && b && (a->type == PT_INT || a->type == PT_REAL) &&
                (b->type == PT_INT || b->type == PT_REAL)) {
                index[nindex++] = (long)a->num;
                index[nindex++] = (long)b->num;
            }
        }
    } else {
        index[nindex++] = 0;
        index[nindex++] = size;
    }
    v = dict_get(o, "Prev");
    if (v && (v->type == PT_INT || v->type == PT_REAL)) {
        *prev_out = (int)v->num;
    }
    {
        pdf_obj *enc = dict_get(o, "Encrypt");

        if (enc && enc->type != PT_NULL) {
            *encrypted = 1;
        }
    }
    for (i = 0; i + 1 < nindex; i += 2) {
        long first = index[i];
        long count = index[i + 1];
        long k;

        for (k = 0; k < count; k++) {
            unsigned long f[3] = {0, 0, 0};
            int j;

            for (j = 0; j < 3; j++) {
                unsigned long val = 0;
                int b;

                for (b = 0; b < w[j]; b++) {
                    if (pos >= dlen) {
                        return -1;
                    }
                    val = (val << 8) | data[pos++];
                }
                f[j] = val;
            }
            {
                int type = w[0] ? (int)f[0] : 1;

                if (type == 0) {
                    xref_set(p, (int)(first + k), 0, 0, 0, 0, 0);
                } else if (type == 1) {
                    xref_set(p, (int)(first + k), 1, (long)f[1], 0, 0, 0);
                } else if (type == 2) {
                    xref_set(p, (int)(first + k), 2, 0, 0, (int)f[1],
                             (int)f[2]);
                }
            }
        }
    }
    *trailer_out = o;
    return 0;
}

static int find_startxref(lr_pdf *p, long *out)
{
    size_t start = p->len > 2048 ? p->len - 2048 : 0;
    size_t i;

    for (i = p->len; i >= start + 9; i--) {
        if (memcmp(p->data + i - 9, "startxref", 9) == 0) {
            pparse pp;
            int isint = 0;
            double v = 0;

            pp.p = p;
            pp.d = p->data;
            pp.n = p->len;
            pp.pos = i;
            pp.depth = 0;
            pp_skip(&pp);
            if (scan_number(pp.d, pp.n, &pp.pos, &isint, &v) == 0 && isint) {
                *out = (long)v;
                return 0;
            }
        }
    }
    return -1;
}

static int load_xref_chain(lr_pdf *p, long offset, int depth)
{
    pdf_obj *trailer = NULL;
    int prev = -1;
    int xstm = -1;
    int encrypted = 0;

    if (offset < 0 || (size_t)offset >= p->len || depth > 64) {
        return -1;
    }
    if (kw_at(p, (size_t)offset, "xref")) {
        trailer = parse_classic_xref(p, (size_t)offset, &prev, &xstm,
                                     &encrypted);
        if (xstm > 0 && (size_t)xstm < p->len) {
            pdf_obj *t2 = NULL;
            int p2 = -1;
            int e2 = 0;

            if (parse_xref_stream(p, (size_t)xstm, &t2, &p2, &e2) == 0 &&
                t2) {
                if (!trailer) {
                    trailer = t2;
                }
            }
            if (e2) {
                encrypted = 1;
            }
        }
    } else {
        if (parse_xref_stream(p, (size_t)offset, &trailer, &prev,
                              &encrypted) != 0) {
            return -1;
        }
    }
    if (encrypted) {
        return -2;
    }
    if (trailer) {
        pdf_obj *root = dict_get(trailer, "Root");

        if (root && !p->root) {
            p->root = root;
        }
        if (!p->root && trailer->type == PT_DICT &&
            dict_get(trailer, "Type") &&
            dict_get(trailer, "Pages")) {
            /* Some xref-stream-only writers put the catalog fields here? */
        }
    }
    if (prev > 0 && (size_t)prev < p->len) {
        int r = load_xref_chain(p, (long)prev, depth + 1);

        if (r == -2) {
            return -2;
        }
    }
    return 0;
}

static void scan_objects(lr_pdf *p)
{
    size_t i;

    /* Find "<int> <int> obj" occurrences and use them for unset entries. */
    for (i = 0; i + 3 < p->len; i++) {
        size_t gend;
        size_t gstart;
        size_t nend;
        size_t nstart;
        double num = 0;
        double gen = 0;
        size_t k;

        if (!(p->data[i] == 'o' && p->data[i + 1] == 'b' &&
              p->data[i + 2] == 'j' &&
              (i + 3 == p->len || pdf_is_ws(p->data[i + 3]) ||
               pdf_is_delim(p->data[i + 3])))) {
            continue;
        }
        gend = i;
        while (gend > 0 && pdf_is_ws(p->data[gend - 1])) {
            gend--;
        }
        gstart = gend;
        while (gstart > 0 && p->data[gstart - 1] >= '0' &&
               p->data[gstart - 1] <= '9') {
            gstart--;
        }
        if (gstart == gend) {
            continue;
        }
        nend = gstart;
        while (nend > 0 && pdf_is_ws(p->data[nend - 1])) {
            nend--;
        }
        nstart = nend;
        while (nstart > 0 && p->data[nstart - 1] >= '0' &&
               p->data[nstart - 1] <= '9') {
            nstart--;
        }
        if (nstart == nend) {
            continue;
        }
        for (k = gstart; k < gend; k++) {
            gen = gen * 10.0 + (double)(p->data[k] - '0');
        }
        for (k = nstart; k < nend; k++) {
            num = num * 10.0 + (double)(p->data[k] - '0');
        }
        if (num >= 1 && num < 100000000.0) {
            xref_set(p, (int)num, 1, (long)nstart, (int)gen, 0, 0);
        }
    }
}

static pdf_obj *pdf_get_obj(lr_pdf *p, int num)
{
    pdf_obj *o;
    xref_ent ent;

    if (num <= 0 || num >= p->xref_size) {
        return NULL;
    }
    if (p->cache[num]) {
        return p->cache[num]->type == PT_NULL && p->cache_failed[num]
                   ? NULL
                   : p->cache[num];
    }
    if (p->cache_failed[num]) {
        return NULL;
    }
    ent = p->xref[num];
    if (ent.type == 1) {
        o = parse_indirect_at(p, (size_t)ent.offset, 1, NULL, NULL);
        if (!o) {
            p->cache_failed[num] = 1;
            return NULL;
        }
        p->cache[num] = o;
        return o;
    }
    if (ent.type == 2) {
        pdf_obj *stm = pdf_get_obj(p, ent.objstm);
        const unsigned char *data;
        size_t dlen;
        int is_dct = 0;
        pparse pp;
        int n = 0;
        int first = 0;
        int i;
        int found = -1;
        double off = 0;

        if (!stm || !stm->is_stream ||
            stream_decode(p, stm, &data, &dlen, &is_dct) != 0 || is_dct) {
            p->cache_failed[num] = 1;
            return NULL;
        }
        pp.p = p;
        pp.d = data;
        pp.n = dlen;
        pp.pos = 0;
        pp.depth = 0;
        {
            pdf_obj *no = dict_get(stm, "N");
            pdf_obj *fo = dict_get(stm, "First");

            if (!no || !fo || no->type != PT_INT || fo->type != PT_INT) {
                p->cache_failed[num] = 1;
                return NULL;
            }
            n = (int)no->num;
            first = (int)fo->num;
        }
        pp_skip(&pp);
        for (i = 0; i < n; i++) {
            int isi = 0;
            double objnum = 0;
            double offset = 0;

            if (scan_number(pp.d, pp.n, &pp.pos, &isi, &objnum) != 0 ||
                !isi) {
                break;
            }
            pp_skip(&pp);
            if (scan_number(pp.d, pp.n, &pp.pos, &isi, &offset) != 0 ||
                !isi) {
                break;
            }
            pp_skip(&pp);
            if ((int)objnum == num) {
                found = i;
                off = offset;
                break;
            }
        }
        if (found < 0 || first < 0 || (size_t)first + (size_t)off >= dlen) {
            p->cache_failed[num] = 1;
            return NULL;
        }
        pp.pos = (size_t)first + (size_t)off;
        pp.depth = 0;
        o = parse_value_inner(&pp, 0);
        if (!o) {
            p->cache_failed[num] = 1;
            return NULL;
        }
        p->cache[num] = o;
        return o;
    }
    p->cache_failed[num] = 1;
    return NULL;
}

static pdf_obj *pdf_resolve(lr_pdf *p, pdf_obj *o)
{
    int guard = 0;

    while (o && o->type == PT_REF && guard++ < 16) {
        o = pdf_get_obj(p, o->refnum);
    }
    return o;
}

static pdf_obj *dict_get_r(lr_pdf *p, pdf_obj *d, const char *key)
{
    return pdf_resolve(p, dict_get(d, key));
}

static double obj_num(lr_pdf *p, pdf_obj *o, double def)
{
    o = pdf_resolve(p, o);
    if (!o) {
        return def;
    }
    if (o->type == PT_INT || o->type == PT_REAL || o->type == PT_BOOL) {
        return o->num;
    }
    return def;
}

/* ---- stream decode ------------------------------------------------------ */

static int stream_decode(lr_pdf *p, pdf_obj *o, const unsigned char **out,
                         size_t *len, int *is_dct)
{
    pdf_obj *filt;
    pdf_obj *parms;
    const unsigned char *cur;
    size_t curlen;
    int owned = 0;
    int dct_flag = 0;
    int nfilt = 0;
    pdf_obj *flist[8];
    pdf_obj *plist[8];
    int i;

    if (!p || !o || !o->is_stream) {
        return -1;
    }
    if (o->dec_state == 1) {
        *out = o->dec;
        *len = o->dec_len;
        if (is_dct) {
            *is_dct = o->is_dct;
        }
        return 0;
    }
    if (o->dec_state == 2) {
        return -1;
    }
    filt = pdf_resolve(p, dict_get(o, "Filter"));
    parms = pdf_resolve(p, dict_get(o, "DecodeParms"));
    if (!parms) {
        parms = pdf_resolve(p, dict_get(o, "DP"));
    }
    if (!filt) {
        /* no filter */
        o->dec = pdf_alloc(p, o->raw_len ? o->raw_len : 1);
        memcpy(o->dec, o->raw, o->raw_len);
        o->dec_len = o->raw_len;
        o->dec_state = 1;
        o->is_dct = 0;
        *out = o->dec;
        *len = o->dec_len;
        if (is_dct) {
            *is_dct = 0;
        }
        return 0;
    }
    if (filt->type == PT_NAME) {
        flist[0] = filt;
        plist[0] = parms;
        nfilt = 1;
    } else if (filt->type == PT_ARRAY) {
        for (i = 0; i < filt->n && nfilt < 8; i++) {
            flist[nfilt] = pdf_resolve(p, filt->items[i]);
            if (parms && parms->type == PT_ARRAY && i < parms->n) {
                plist[nfilt] = pdf_resolve(p, parms->items[i]);
            } else {
                plist[nfilt] = (i == 0) ? parms : NULL;
            }
            nfilt++;
        }
    } else {
        o->dec_state = 2;
        return -1;
    }
    cur = o->raw;
    curlen = o->raw_len;
    owned = 0;

    for (i = 0; i < nfilt; i++) {
        const char *name = flist[i] && flist[i]->type == PT_NAME ? flist[i]->s
                                                                 : "";
        unsigned char *next = NULL;
        size_t nextlen = 0;
        size_t tlen = 0;
        int predictor = 1;
        int columns = 1;
        int colors = 1;
        int bpc = 8;
        int early = 1;
        int rc = 0;

        if (plist[i] && plist[i]->type == PT_DICT) {
            predictor = (int)obj_num(p, dict_get(plist[i], "Predictor"), 1);
            columns = (int)obj_num(p, dict_get(plist[i], "Columns"), 1);
            colors = (int)obj_num(p, dict_get(plist[i], "Colors"), 1);
            bpc = (int)obj_num(p, dict_get(plist[i], "BitsPerComponent"), 8);
            early = (int)obj_num(p, dict_get(plist[i], "EarlyChange"), 1);
        }
        if (strcmp(name, "FlateDecode") == 0 || strcmp(name, "Fl") == 0) {
            unsigned char *tmp = NULL;

            tlen = 0;
            if (inflate_zlib(cur, curlen, &tmp, &tlen) != 0) {
                rc = -1;
            } else {
                next = apply_predictor(tmp, tlen, predictor, columns, colors,
                                       bpc, &nextlen);
                free(tmp);
            }
        } else if (strcmp(name, "LZWDecode") == 0 ||
                   strcmp(name, "LZW") == 0) {
            unsigned char *tmp = lzw_decode(cur, curlen, early, &tlen);

            if (!tmp) {
                rc = -1;
            } else {
                next = apply_predictor(tmp, tlen, predictor, columns, colors,
                                       bpc, &nextlen);
                free(tmp);
            }
        } else if (strcmp(name, "ASCIIHexDecode") == 0 ||
                   strcmp(name, "AHx") == 0) {
            next = ascii_hex_decode(cur, curlen, &nextlen);
        } else if (strcmp(name, "ASCII85Decode") == 0 ||
                   strcmp(name, "A85") == 0) {
            next = ascii85_decode(cur, curlen, &nextlen);
        } else if (strcmp(name, "RunLengthDecode") == 0 ||
                   strcmp(name, "RL") == 0) {
            next = runlength_decode(cur, curlen, &nextlen);
        } else if (strcmp(name, "DCTDecode") == 0 ||
                   strcmp(name, "DCT") == 0) {
            dct_flag = 1;
            break;
        } else {
            rc = -1;
        }
        if (rc != 0) {
            if (owned) {
                free((void *)cur);
            }
            o->dec_state = 2;
            return -1;
        }
        if (owned) {
            free((void *)cur);
        }
        cur = next;
        curlen = nextlen;
        owned = 1;
    }

    o->dec = pdf_alloc(p, curlen ? curlen : 1);
    if (curlen) {
        memcpy(o->dec, cur, curlen);
    }
    o->dec_len = curlen;
    o->dec_state = 1;
    o->is_dct = dct_flag;
    if (owned) {
        free((void *)cur);
    }
    *out = o->dec;
    *len = o->dec_len;
    if (is_dct) {
        *is_dct = dct_flag;
    }
    return 0;
}

/* ---- page tree ---------------------------------------------------------- */

static void page_walk(lr_pdf *p, pdf_obj *node, float *inh_box, int inh_rot,
                      pdf_obj *inh_res, pdf_page **out_pages, int *npages,
                      int *cap, int depth)
{
    pdf_obj *type;
    pdf_obj *kids;
    int i;

    if (!node || node->type != PT_DICT || depth > PDF_MAX_DEPTH) {
        return;
    }
    type = dict_get(node, "Type");
    if (!type) {
        type = NULL;
    }
    {
        pdf_obj *box = dict_get_r(p, node, "CropBox");
        pdf_obj *mb = dict_get_r(p, node, "MediaBox");
        pdf_obj *rot = dict_get_r(p, node, "Rotate");
        pdf_obj *res = dict_get_r(p, node, "Resources");

        if (!box) {
            box = mb;
        }
        if (box && box->type == PT_ARRAY && box->n >= 4) {
            for (i = 0; i < 4; i++) {
                inh_box[i] = (float)obj_num(p, box->items[i], inh_box[i]);
            }
        }
        if (rot) {
            inh_rot = (int)obj_num(p, rot, inh_rot);
        }
        if (res) {
            inh_res = res;
        }
    }
    if (inh_rot < 0) {
        inh_rot = ((inh_rot % 360) + 360) % 360;
    } else {
        inh_rot = inh_rot % 360;
    }
    if (inh_rot % 90 != 0) {
        inh_rot = 0;
    }
    kids = dict_get_r(p, node, "Kids");
    if (kids && kids->type == PT_ARRAY) {
        for (i = 0; i < kids->n; i++) {
            pdf_obj *kid = pdf_resolve(p, kids->items[i]);

            page_walk(p, kid, inh_box, inh_rot, inh_res, out_pages, npages,
                      cap, depth + 1);
        }
        return;
    }
    if (type && type->type == PT_NAME && strcmp(type->s, "Pages") == 0) {
        return;
    }
    /* A leaf page (Type /Page, or anything with no Kids). */
    if (*npages >= *cap) {
        int ncap = *cap ? *cap * 2 : 16;

        *out_pages = lr_xrealloc(*out_pages, (size_t)ncap * sizeof(**out_pages));
        *cap = ncap;
    }
    {
        pdf_page *pg = &(*out_pages)[(*npages)++];

        memset(pg, 0, sizeof(*pg));
        pg->dict = node;
        memcpy(pg->box, inh_box, sizeof(pg->box));
        pg->rotate = inh_rot;
        pg->resources = inh_res;
    }
}

/* ---- public open/close/info --------------------------------------------- */

static void pdf_free_data(lr_pdf *p)
{
    pdf_blk *b = p->blocks;

    while (b) {
        pdf_blk *next = b->next;

        free(b);
        b = next;
    }
    p->blocks = NULL;
}

void lr_pdf_close(lr_pdf *p)
{
    if (!p) {
        return;
    }
    pdf_free_data(p);
    free(p->xref);
    free(p->cache);
    free(p->cache_failed);
    free(p->pages);
    free(p->fallback_data);
    if (p->owns_data == 2) {
        munmap((void *)p->data, p->len);
    } else if (p->owns_data == 1) {
        free(p->data);
    }
    free(p);
}

static lr_pdf *pdf_open_common(unsigned char *data, size_t len, int owns,
                               char *err, size_t cap)
{
    lr_pdf *p;
    long start = -1;
    int rc;
    pdf_obj *root;
    pdf_obj *pages;
    float box[4];
    int npages = 0;
    int cap_pages = 0;
    pdf_page *page_arr = NULL;

    if (!data || len < 8 || memcmp(data, "%PDF-", 5) != 0) {
        if (err) {
            snprintf(err, cap, "不是有效的 PDF 文件");
        }
        if (owns == 2) {
            munmap((void *)data, len);
        } else if (owns == 1) {
            free(data);
        }
        return NULL;
    }
    p = lr_xmalloc(sizeof(*p));
    memset(p, 0, sizeof(*p));
    p->data = data;
    p->len = len;
    p->owns_data = owns;
    xref_init(p, 64);

    if (find_startxref(p, &start) == 0) {
        rc = load_xref_chain(p, start, 0);
    } else {
        rc = -1;
    }
    if (rc == -2) {
        snprintf(err, cap, "PDF 已加密，暂不支持");
        lr_pdf_close(p);
        return NULL;
    }
    root = pdf_resolve(p, p->root);
    if (!root || root->type != PT_DICT) {
        /* Recover from a damaged xref: scan for objects and pick the catalog. */
        int num;

        scan_objects(p);
        p->root = NULL;
        for (num = 1; num < p->xref_size && !p->root; num++) {
            pdf_obj *cand;

            if (p->xref[num].type != 1) {
                continue;
            }
            cand = pdf_get_obj(p, num);
            if (cand && cand->type == PT_DICT) {
                pdf_obj *t = dict_get(cand, "Type");

                if (t && t->type == PT_NAME &&
                    strcmp(t->s, "Catalog") == 0) {
                    p->root = cand;
                }
            }
        }
        root = pdf_resolve(p, p->root);
    }
    if (!root || root->type != PT_DICT) {
        snprintf(err, cap, "PDF 结构损坏（找不到目录）");
        lr_pdf_close(p);
        return NULL;
    }
    pages = dict_get_r(p, root, "Pages");
    if (!pages || pages->type != PT_DICT) {
        snprintf(err, cap, "PDF 没有页面树");
        lr_pdf_close(p);
        return NULL;
    }
    box[0] = 0;
    box[1] = 0;
    box[2] = 595;
    box[3] = 842;
    page_walk(p, pages, box, 0, dict_get_r(p, root, "Resources"), &page_arr,
              &npages, &cap_pages, 0);
    p->pages = page_arr;
    p->npages = npages;
    if (npages <= 0) {
        snprintf(err, cap, "PDF 页数为 0");
        lr_pdf_close(p);
        return NULL;
    }
    /* Make sure the page boxes are sane. */
    {
        int i;

        for (i = 0; i < npages; i++) {
            pdf_page *pg = &p->pages[i];

            if (pg->box[2] <= pg->box[0] || pg->box[3] <= pg->box[1]) {
                pg->box[0] = 0;
                pg->box[1] = 0;
                pg->box[2] = 595;
                pg->box[3] = 842;
            }
        }
    }
    lr_log("pdf: opened %d page(s), %lu bytes", npages,
           (unsigned long)len);
    return p;
}

lr_pdf *lr_pdf_open_mem(const unsigned char *data, size_t len, char *err,
                        size_t cap)
{
    unsigned char *copy;

    if (err && cap) {
        err[0] = '\0';
    }
    if (!data || len == 0) {
        snprintf(err, cap, "PDF 为空");
        return NULL;
    }
    copy = lr_xmalloc(len);
    memcpy(copy, data, len);
    return pdf_open_common(copy, len, 1, err, cap);
}

lr_pdf *lr_pdf_open_file(const char *path, char *err, size_t cap)
{
    char *data;
    size_t len = 0;
    int fd;

    if (err && cap) {
        err[0] = '\0';
    }
    /* Map the file instead of reading it into a heap buffer. Scanned PDFs are
     * routinely over 100 MB while only the xref and the current page are
     * touched; a private read-only mapping lets the kernel reclaim the pages
     * and avoids doubling the footprint on a 512 MB device. */
    fd = open(path, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        int have_size = fstat(fd, &st) == 0 && st.st_size > 0;

        if (have_size) {
            size_t mlen = (size_t)st.st_size;
            void *map = mmap(NULL, mlen, PROT_READ, MAP_PRIVATE, fd, 0);

            if (map != MAP_FAILED) {
                close(fd);
#ifdef MADV_RANDOM
                (void)madvise(map, mlen, MADV_RANDOM);
#endif
                return pdf_open_common((unsigned char *)map, mlen, 2,
                                       err, cap);
            }
        }
        close(fd);
    }
    data = lr_read_file(path, &len);
    if (!data || len == 0) {
        snprintf(err, cap, "无法读取 PDF 文件");
        free(data);
        return NULL;
    }
    return pdf_open_common((unsigned char *)data, len, 1, err, cap);
}

int lr_pdf_page_count(const lr_pdf *p)
{
    return p ? p->npages : 0;
}

int lr_pdf_page_info(lr_pdf *p, int index, float *vw, float *vh, int *rotate)
{
    pdf_page *pg;
    float bw;
    float bh;

    if (!p || index < 0 || index >= p->npages) {
        return -1;
    }
    pg = &p->pages[index];
    bw = pg->box[2] - pg->box[0];
    bh = pg->box[3] - pg->box[1];
    if (rotate) {
        *rotate = pg->rotate;
    }
    if (pg->rotate == 90 || pg->rotate == 270) {
        if (vw) {
            *vw = bh;
        }
        if (vh) {
            *vh = bw;
        }
    } else {
        if (vw) {
            *vw = bw;
        }
        if (vh) {
            *vh = bh;
        }
    }
    return 0;
}

void lr_pdf_set_fallback_font(lr_pdf *p, const char *font_path)
{
    if (!p) {
        return;
    }
    if (!font_path) {
        p->fallback_path[0] = '\0';
    } else {
        snprintf(p->fallback_path, sizeof(p->fallback_path), "%s", font_path);
    }
}

/* ---- fonts -------------------------------------------------------------- */

typedef struct {
    int c0;
    int c1;
    double w;
    double *list;
    int nlist;
} pdf_wrange;

typedef struct {
    uint32_t code;
    uint32_t uni;
} pdf_uni;

typedef struct pdf_font {
    pdf_obj *dict;
    int is_type0;
    int has_ttf;
    unsigned char *ttf_data;
    stbtt_fontinfo ttf;
    unsigned char *cid_map;
    size_t cid_map_len;
    double dw;
    pdf_wrange *wr;
    int nwr;
    int first_char;
    pdf_obj *widths;
    pdf_uni *uni;
    int nuni;
    uint32_t simple[256];
    struct pdf_font *next;
} pdf_font;

static uint32_t glyph_name_uni(const char *name, size_t len)
{
    static const struct {
        const char *name;
        uint32_t cp;
    } tab[] = {
        {"space", 0x20},        {"exclam", 0x21},       {"quotedbl", 0x22},
        {"numbersign", 0x23},   {"dollar", 0x24},       {"percent", 0x25},
        {"ampersand", 0x26},    {"quotesingle", 0x27},  {"parenleft", 0x28},
        {"parenright", 0x29},   {"asterisk", 0x2a},     {"plus", 0x2b},
        {"comma", 0x2c},        {"hyphen", 0x2d},       {"period", 0x2e},
        {"slash", 0x2f},        {"zero", 0x30},         {"one", 0x31},
        {"two", 0x32},          {"three", 0x33},        {"four", 0x34},
        {"five", 0x35},         {"six", 0x36},          {"seven", 0x37},
        {"eight", 0x38},        {"nine", 0x39},         {"colon", 0x3a},
        {"semicolon", 0x3b},    {"less", 0x3c},         {"equal", 0x3d},
        {"greater", 0x3e},      {"question", 0x3f},     {"at", 0x40},
        {"bracketleft", 0x5b},  {"backslash", 0x5c},    {"bracketright", 0x5d},
        {"asciicircum", 0x5e},  {"underscore", 0x5f},   {"grave", 0x60},
        {"braceleft", 0x7b},    {"bar", 0x7c},          {"braceright", 0x7d},
        {"asciitilde", 0x7e},   {"quoteleft", 0x2018},  {"quoteright", 0x2019},
        {"quotedblleft", 0x201c}, {"quotedblright", 0x201d},
        {"endash", 0x2013},     {"emdash", 0x2014},     {"bullet", 0x2022},
        {"ellipsis", 0x2026},   {"nbspace", 0xa0},      {"minus", 0x2212},
        {"periodcentered", 0xb7}, {"plusminus", 0xb1},  {"multiply", 0xd7},
        {"divide", 0xf7},       {"degree", 0xb0},       {"copyright", 0xa9},
        {"registered", 0xae},   {"trademark", 0x2122},  {"Euro", 0x20ac},
        {"sterling", 0xa3},     {"yen", 0xa5},          {"cent", 0xa2},
        {"section", 0xa7},      {"paragraph", 0xb6},    {"dagger", 0x2020},
        {"daggerdbl", 0x2021},  {"perthousand", 0x2030}, {"guilsinglleft", 0x2039},
        {"guilsinglright", 0x203a}, {"guillemotleft", 0xab},
        {"guillemotright", 0xbb}, {"fi", 0xfb01},       {"fl", 0xfb02},
        {"ff", 0xfb00},         {"ffi", 0xfb03},        {"ffl", 0xfb04},
        {"germandbls", 0xdf},   {"ae", 0xe6},           {"AE", 0xc6},
        {"oe", 0x153},          {"OE", 0x152},          {"oslash", 0xf8},
        {"Oslash", 0xd8},       {"zcaron", 0x17e},      {"Zcaron", 0x17d},
        {"scaron", 0x161},      {"Scaron", 0x160},      {"ydieresis", 0xff},
        {"Ydieresis", 0x178},   {"circumflex", 0x2c6},  {"tilde", 0x2dc},
        {"fraction", 0x2044},   {"florin", 0x192},      {"quotesinglbase", 0x201a},
        {"quotedblbase", 0x201e}
    };
    size_t i;

    if (len == 1) {
        unsigned char c = (unsigned char)name[0];

        if (c >= 'A' && c <= 'Z') {
            return c;
        }
        if (c >= 'a' && c <= 'z') {
            return c;
        }
    }
    for (i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        if (strlen(tab[i].name) == len && memcmp(tab[i].name, name, len) == 0) {
            return tab[i].cp;
        }
    }
    return 0;
}

static void init_winansi(uint32_t *map)
{
    int i;

    for (i = 0; i < 256; i++) {
        map[i] = 0;
    }
    for (i = 32; i < 127; i++) {
        map[i] = (uint32_t)i;
    }
    for (i = 160; i < 256; i++) {
        map[i] = (uint32_t)i;
    }
    map[128] = 0x20ac;
    map[130] = 0x201a;
    map[131] = 0x192;
    map[132] = 0x201e;
    map[133] = 0x2026;
    map[134] = 0x2020;
    map[135] = 0x2021;
    map[136] = 0x2c6;
    map[137] = 0x2030;
    map[138] = 0x160;
    map[139] = 0x2039;
    map[140] = 0x152;
    map[142] = 0x17d;
    map[145] = 0x2018;
    map[146] = 0x2019;
    map[147] = 0x201c;
    map[148] = 0x201d;
    map[149] = 0x2022;
    map[150] = 0x2013;
    map[151] = 0x2014;
    map[152] = 0x2dc;
    map[153] = 0x2122;
    map[154] = 0x161;
    map[155] = 0x203a;
    map[156] = 0x153;
    map[158] = 0x17e;
    map[159] = 0x178;
}

/* ---- ToUnicode CMap ----------------------------------------------------- */

static int hex_token(const char **pp, const char *end, unsigned long *val,
                     int *bytes)
{
    const char *q = *pp;

    while (q < end && pdf_is_ws((unsigned char)*q)) {
        q++;
    }
    if (q >= end || *q != '<') {
        return -1;
    }
    q++;
    {
        unsigned long v = 0;
        int n = 0;
        int nibbles = 0;

        while (q < end && *q != '>') {
            int h = pdf_hex((unsigned char)*q);

            if (h < 0) {
                if (pdf_is_ws((unsigned char)*q)) {
                    q++;
                    continue;
                }
                return -1;
            }
            v = (v << 4) | (unsigned long)h;
            nibbles++;
            if (nibbles % 2 == 0) {
                n++;
            }
            q++;
        }
        if (q >= end || *q != '>') {
            return -1;
        }
        *val = v;
        *bytes = (nibbles + 1) / 2;
        *pp = q + 1;
        (void)n;
        return 0;
    }
}

static uint32_t hex_utf16(unsigned long v, int bytes)
{
    if (bytes >= 4) {
        unsigned long hi = (v >> 16) & 0xffffUL;
        unsigned long lo = v & 0xffffUL;

        if (hi >= 0xd800UL && hi <= 0xdbffUL && lo >= 0xdc00UL &&
            lo <= 0xdfffUL) {
            return (uint32_t)(0x10000UL + ((hi - 0xd800UL) << 10) +
                              (lo - 0xdc00UL));
        }
    }
    return (uint32_t)v;
}

static void parse_tounicode(lr_pdf *p, pdf_font *f, const unsigned char *data,
                            size_t len)
{
    char *s = pdf_alloc(p, len + 1);
    const char *q = s;
    const char *end = s + len;
    pdf_uni *arr = NULL;
    int n = 0;
    int cap = 0;

    memcpy(s, data, len);
    s[len] = '\0';
    while ((q = memchr(q, 'b', (size_t)(end - q))) != NULL) {
        if ((size_t)(end - q) >= 10 &&
            memcmp(q, "beginbfchar", 11) == 0) {
            q += 11;
            for (;;) {
                unsigned long src = 0;
                unsigned long dst = 0;
                int sb = 0;
                int db = 0;

                while (q < end && pdf_is_ws((unsigned char)*q)) {
                    q++;
                }
                if ((size_t)(end - q) >= 9 &&
                    memcmp(q, "endbfchar", 9) == 0) {
                    q += 9;
                    break;
                }
                if (hex_token(&q, end, &src, &sb) != 0 ||
                    hex_token(&q, end, &dst, &db) != 0) {
                    break;
                }
                if (n >= cap) {
                    int ncap = cap ? cap * 2 : 64;

                    arr = lr_xrealloc(arr, (size_t)ncap * sizeof(*arr));
                    cap = ncap;
                }
                if (n < 65536) {
                    arr[n].code = (uint32_t)src;
                    arr[n].uni = hex_utf16(dst, db);
                    n++;
                }
            }
        } else if ((size_t)(end - q) >= 11 &&
                   memcmp(q, "beginbfrange", 12) == 0) {
            q += 12;
            for (;;) {
                unsigned long lo = 0;
                unsigned long hi = 0;
                int lb = 0;
                int hb = 0;

                while (q < end && pdf_is_ws((unsigned char)*q)) {
                    q++;
                }
                if ((size_t)(end - q) >= 10 &&
                    memcmp(q, "endbfrange", 10) == 0) {
                    q += 10;
                    break;
                }
                if (hex_token(&q, end, &lo, &lb) != 0 ||
                    hex_token(&q, end, &hi, &hb) != 0) {
                    break;
                }
                while (q < end && pdf_is_ws((unsigned char)*q)) {
                    q++;
                }
                if (q >= end) {
                    break;
                }
                if (*q == '<') {
                    unsigned long dst = 0;
                    int db = 0;
                    unsigned long code;

                    if (hex_token(&q, end, &dst, &db) != 0) {
                        break;
                    }
                    for (code = lo; code <= hi && code - lo < 1024; code++) {
                        if (n >= cap) {
                            int ncap = cap ? cap * 2 : 64;

                            arr = lr_xrealloc(arr,
                                              (size_t)ncap * sizeof(*arr));
                            cap = ncap;
                        }
                        arr[n].code = (uint32_t)code;
                        arr[n].uni = hex_utf16(dst + (code - lo), db);
                        n++;
                    }
                } else if (*q == '[') {
                    unsigned long code;

                    q++;
                    for (code = lo; code <= hi; code++) {
                        unsigned long dst = 0;
                        int db = 0;

                        while (q < end && pdf_is_ws((unsigned char)*q)) {
                            q++;
                        }
                        if (q >= end || *q == ']') {
                            if (q < end) {
                                q++;
                            }
                            break;
                        }
                        if (hex_token(&q, end, &dst, &db) != 0) {
                            break;
                        }
                        if (n >= cap) {
                            int ncap = cap ? cap * 2 : 64;

                            arr = lr_xrealloc(arr,
                                              (size_t)ncap * sizeof(*arr));
                            cap = ncap;
                        }
                        arr[n].code = (uint32_t)code;
                        arr[n].uni = hex_utf16(dst, db);
                        n++;
                    }
                } else {
                    break;
                }
            }
        } else {
            q++;
        }
    }
    if (n > 0) {
        f->uni = pdf_alloc(p, (size_t)n * sizeof(*f->uni));
        memcpy(f->uni, arr, (size_t)n * sizeof(*f->uni));
        f->nuni = n;
    }
    free(arr);
}

static uint32_t font_unicode(const pdf_font *f, uint32_t code)
{
    int i;

    for (i = 0; i < f->nuni; i++) {
        if (f->uni[i].code == code) {
            return f->uni[i].uni;
        }
    }
    if (!f->is_type0 && code < 256) {
        return f->simple[code];
    }
    return 0;
}

static void parse_w_array(lr_pdf *p, pdf_font *f, pdf_obj *w)
{
    pdf_wrange *arr = NULL;
    int n = 0;
    int cap = 0;
    int i = 0;

    if (!w || w->type != PT_ARRAY) {
        return;
    }
    while (i < w->n) {
        pdf_obj *a = pdf_resolve(p, w->items[i]);
        double c0 = obj_num(p, a, -1);

        if (c0 < 0 || i + 1 >= w->n) {
            break;
        }
        {
            pdf_obj *b = pdf_resolve(p, w->items[i + 1]);

            if (b && b->type == PT_ARRAY) {
                int k;
                double *list = NULL;
                pdf_wrange *wr;

                if (b->n > 0) {
                    list = pdf_alloc(p, (size_t)b->n * sizeof(double));
                }
                for (k = 0; k < b->n; k++) {
                    list[k] = obj_num(p, b->items[k], f->dw);
                }
                if (n >= cap) {
                    int ncap = cap ? cap * 2 : 16;

                    arr = lr_xrealloc(arr, (size_t)ncap * sizeof(*arr));
                    cap = ncap;
                }
                wr = &arr[n++];
                wr->c0 = (int)c0;
                wr->c1 = (int)c0 + b->n - 1;
                wr->w = f->dw;
                wr->list = list;
                wr->nlist = b->n;
                i += 2;
            } else if (b && i + 2 < w->n) {
                pdf_obj *wo = pdf_resolve(p, w->items[i + 2]);
                double c1 = obj_num(p, b, c0);
                double wv = obj_num(p, wo, f->dw);
                pdf_wrange *wr;

                if (n >= cap) {
                    int ncap = cap ? cap * 2 : 16;

                    arr = lr_xrealloc(arr, (size_t)ncap * sizeof(*arr));
                    cap = ncap;
                }
                wr = &arr[n++];
                wr->c0 = (int)c0;
                wr->c1 = (int)c1;
                wr->w = wv;
                wr->list = NULL;
                wr->nlist = 0;
                i += 3;
            } else {
                break;
            }
        }
    }
    if (n > 0) {
        f->wr = pdf_alloc(p, (size_t)n * sizeof(*f->wr));
        memcpy(f->wr, arr, (size_t)n * sizeof(*f->wr));
        f->nwr = n;
    }
    free(arr);
}

static void font_load_ttf(lr_pdf *p, pdf_font *f, pdf_obj *descriptor)
{
    pdf_obj *ff = descriptor ? dict_get_r(p, descriptor, "FontFile2") : NULL;
    const unsigned char *data;
    size_t len;
    int is_dct = 0;

    if (!ff || !ff->is_stream) {
        return;
    }
    if (stream_decode(p, ff, &data, &len, &is_dct) != 0 || is_dct || len < 12) {
        return;
    }
    {
        unsigned char *copy = pdf_alloc(p, len);

        memcpy(copy, data, len);
        {
            int off = stbtt_GetFontOffsetForIndexWithSize(copy, len, 0);
            if (off >= 0 && stbtt_InitFontWithSize(&f->ttf, copy, off, len)) {
                f->ttf_data = copy;
                f->has_ttf = 1;
            }
        }
    }
}

static pdf_font *get_font(lr_pdf *p, pdf_obj *dict)
{
    pdf_font *f;
    pdf_obj *sub;
    pdf_obj *desc = NULL;
    pdf_obj *enc;
    pdf_obj *tu;

    if (!dict || dict->type != PT_DICT) {
        return NULL;
    }
    for (f = p->fonts; f; f = f->next) {
        if (f->dict == dict) {
            return f;
        }
    }
    f = pdf_alloc(p, sizeof(*f));
    f->dict = dict;
    f->dw = 1000;
    f->first_char = 0;
    init_winansi(f->simple);
    f->next = p->fonts;
    p->fonts = f;

    sub = dict_get_r(p, dict, "Subtype");
    enc = dict_get_r(p, dict, "Encoding");
    if (sub && sub->type == PT_NAME && strcmp(sub->s, "Type0") == 0) {
        pdf_obj *da = dict_get_r(p, dict, "DescendantFonts");
        pdf_obj *cid = NULL;

        f->is_type0 = 1;
        if (da && da->type == PT_ARRAY && da->n > 0) {
            cid = pdf_resolve(p, da->items[0]);
        }
        if (cid && cid->type == PT_DICT) {
            pdf_obj *cm;

            f->dw = obj_num(p, dict_get(cid, "DW"), 1000);
            desc = dict_get_r(p, cid, "FontDescriptor");
            cm = dict_get_r(p, cid, "CIDToGIDMap");
            if (cm && cm->is_stream) {
                const unsigned char *cd;
                size_t cl;
                int dct = 0;

                if (stream_decode(p, cm, &cd, &cl, &dct) == 0 && !dct) {
                    f->cid_map = pdf_alloc(p, cl ? cl : 1);
                    memcpy(f->cid_map, cd, cl);
                    f->cid_map_len = cl;
                }
            }
            parse_w_array(p, f, dict_get_r(p, cid, "W"));
        }
        font_load_ttf(p, f, desc);
    } else {
        pdf_obj *widths = dict_get_r(p, dict, "Widths");

        desc = dict_get_r(p, dict, "FontDescriptor");
        f->first_char = (int)obj_num(p, dict_get(dict, "FirstChar"), 0);
        if (widths && widths->type == PT_ARRAY) {
            f->widths = widths;
        }
        font_load_ttf(p, f, desc);
        if (enc && enc->type == PT_DICT) {
            pdf_obj *diff = dict_get_r(p, enc, "Differences");

            if (diff && diff->type == PT_ARRAY) {
                int code = 0;
                int i;

                for (i = 0; i < diff->n; i++) {
                    pdf_obj *it = pdf_resolve(p, diff->items[i]);

                    if (!it) {
                        continue;
                    }
                    if (it->type == PT_INT || it->type == PT_REAL) {
                        code = (int)it->num;
                    } else if (it->type == PT_NAME) {
                        uint32_t u = glyph_name_uni(it->s, it->slen);

                        if (code >= 0 && code < 256) {
                            f->simple[code] = u;
                        }
                        code++;
                    }
                }
            }
        }
    }
    tu = dict_get_r(p, dict, "ToUnicode");
    if (tu && tu->is_stream) {
        const unsigned char *td;
        size_t tl;
        int dct = 0;

        if (stream_decode(p, tu, &td, &tl, &dct) == 0 && !dct) {
            parse_tounicode(p, f, td, tl);
        }
    }
    return f;
}

static double font_width(lr_pdf *p, const pdf_font *f, uint32_t code)
{
    int i;

    if (!f) {
        return 500;
    }
    if (f->is_type0) {
        for (i = 0; i < f->nwr; i++) {
            if ((int)code >= f->wr[i].c0 && (int)code <= f->wr[i].c1) {
                if (f->wr[i].list && f->wr[i].nlist > 0) {
                    int k = (int)code - f->wr[i].c0;

                    if (k >= f->wr[i].nlist) {
                        k = f->wr[i].nlist - 1;
                    }
                    return f->wr[i].list[k];
                }
                return f->wr[i].w;
            }
        }
        return f->dw;
    }
    if (f->widths) {
        int idx = (int)code - f->first_char;

        if (idx >= 0 && idx < f->widths->n) {
            return obj_num(p, f->widths->items[idx], 500);
        }
    }
    if (code == 32) {
        return 250;
    }
    return 500;
}

static uint32_t font_gid(const pdf_font *f, uint32_t code, uint32_t *uni_out)
{
    if (!f) {
        return 0;
    }
    if (f->is_type0) {
        if (f->cid_map && (size_t)code * 2 + 1 < f->cid_map_len) {
            unsigned g = ((unsigned)f->cid_map[code * 2] << 8) |
                         f->cid_map[code * 2 + 1];

            if (uni_out) {
                *uni_out = font_unicode(f, code);
            }
            return g;
        }
        if (uni_out) {
            *uni_out = font_unicode(f, code);
        }
        return code; /* Identity-H */
    }
    {
        uint32_t u = font_unicode(f, code);

        if (uni_out) {
            *uni_out = u;
        }
        if (!f->has_ttf || u == 0) {
            return 0;
        }
        return (uint32_t)stbtt_FindGlyphIndex(&f->ttf, (int)u);
    }
}

static int ensure_fallback(lr_pdf *p)
{
    char *data;
    size_t len = 0;

    if (p->fallback_tried) {
        return p->fallback_ok;
    }
    p->fallback_tried = 1;
    if (!p->fallback_path[0]) {
        return 0;
    }
    data = lr_read_file(p->fallback_path, &len);
    if (!data || len < 12) {
        free(data);
        return 0;
    }
    p->fallback_data = (unsigned char *)data;
    p->fallback_len = len;
    {
        int off = stbtt_GetFontOffsetForIndexWithSize(p->fallback_data, len, 0);
        if (off >= 0 && stbtt_InitFontWithSize(&p->fallback, p->fallback_data, off, len)) {
            p->fallback_ok = 1;
        }
    }
    return p->fallback_ok;
}

/* ---- matrices ----------------------------------------------------------- */

typedef struct {
    float a, b, c, d, e, f;
} mat;

static mat mat_apply(mat m1, mat m2)
{
    mat r;

    r.a = m2.a * m1.a + m2.c * m1.b;
    r.b = m2.b * m1.a + m2.d * m1.b;
    r.c = m2.a * m1.c + m2.c * m1.d;
    r.d = m2.b * m1.c + m2.d * m1.d;
    r.e = m2.a * m1.e + m2.c * m1.f + m2.e;
    r.f = m2.b * m1.e + m2.d * m1.f + m2.f;
    return r;
}

static mat mat_from6(const float *v)
{
    mat m;

    m.a = v[0];
    m.b = v[1];
    m.c = v[2];
    m.d = v[3];
    m.e = v[4];
    m.f = v[5];
    return m;
}

static void mat_to6(mat m, float *v)
{
    v[0] = m.a;
    v[1] = m.b;
    v[2] = m.c;
    v[3] = m.d;
    v[4] = m.e;
    v[5] = m.f;
}

static void mat_point(mat m, float x, float y, float *ox, float *oy)
{
    *ox = m.a * x + m.c * y + m.e;
    *oy = m.b * x + m.d * y + m.f;
}

/* ---- renderer state ----------------------------------------------------- */

typedef struct {
    float x0, y0, x1, y1;
} pedge;

typedef struct {
    pedge *e;
    int n;
    int cap;
    float *xs;
    int xcap;
    float cx, cy, sx, sy;
    int has_cur;
    float bbox[4];
    int has_bbox;
} path_ctx;

typedef struct {
    float ctm[6];
    float fill_g;
    float stroke_g;
    float fill_a;
    float stroke_a;
    float lw;
    float tc;
    float tw;
    float th;
    float tl;
    float rise;
    int tr;
    pdf_font *font;
    float font_size;
    float tm[6];
    float tlm[6];
    pdf_obj *resources;
} gstate;

typedef struct {
    lr_pdf *p;
    lr_canvas *cv;
    unsigned char paper;
    unsigned char ink;
    int clip[4]; /* x0, y0, x1, y1 (exclusive) */
    int depth;
    int failed;
} rctx;

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static unsigned char gray_to_screen(const rctx *r, float g)
{
    float v;

    g = clampf(g, 0.0f, 1.0f);
    v = (float)r->ink + ((float)r->paper - (float)r->ink) * g;
    return (unsigned char)clampf(v + 0.5f, 0.0f, 255.0f);
}

/* PDF text is drawn in pure ink: true black on paper/sepia themes and pure
 * white on the dark theme. Very light text (white-on-dark artwork) keeps the
 * paper tone so inverted labels stay visible. Backgrounds and images keep
 * the ordinary gray_to_screen mapping. */
static unsigned char gray_to_text(const rctx *r, float g)
{
    if (r->ink > r->paper) {
        return 255;
    }
    if (g > 0.85f) {
        return r->paper;
    }
    return 0;
}

static void blend_px(rctx *r, int x, int y, unsigned char col, float cov)
{
    unsigned char *p;

    if (x < r->clip[0] || y < r->clip[1] || x >= r->clip[2] ||
        y >= r->clip[3]) {
        return;
    }
    if (cov <= 0.0f) {
        return;
    }
    if (cov > 1.0f) {
        cov = 1.0f;
    }
    p = &r->cv->px[(size_t)y * (size_t)r->cv->w + (size_t)x];
    if (cov >= 0.999f) {
        *p = col;
    } else {
        int v = (int)((float)(*p) + ((float)col - (float)(*p)) * cov + 0.5f);

        *p = (unsigned char)clampi(v, 0, 255);
    }
}

/* ---- path construction / painting --------------------------------------- */

static void path_reset(path_ctx *pa)
{
    pa->n = 0;
    pa->has_cur = 0;
    pa->has_bbox = 0;
}

static void path_bbox_add(path_ctx *pa, float x, float y)
{
    if (!pa->has_bbox) {
        pa->bbox[0] = pa->bbox[2] = x;
        pa->bbox[1] = pa->bbox[3] = y;
        pa->has_bbox = 1;
    } else {
        if (x < pa->bbox[0]) {
            pa->bbox[0] = x;
        }
        if (x > pa->bbox[2]) {
            pa->bbox[2] = x;
        }
        if (y < pa->bbox[1]) {
            pa->bbox[1] = y;
        }
        if (y > pa->bbox[3]) {
            pa->bbox[3] = y;
        }
    }
}

static void path_edge(path_ctx *pa, float x0, float y0, float x1, float y1)
{
    if (pa->n >= pa->cap) {
        int ncap = pa->cap ? pa->cap * 2 : 64;

        pa->e = lr_xrealloc(pa->e, (size_t)ncap * sizeof(*pa->e));
        pa->cap = ncap;
    }
    pa->e[pa->n].x0 = x0;
    pa->e[pa->n].y0 = y0;
    pa->e[pa->n].x1 = x1;
    pa->e[pa->n].y1 = y1;
    pa->n++;
    path_bbox_add(pa, x0, y0);
    path_bbox_add(pa, x1, y1);
}

static void path_devpoint(const gstate *gs, float x, float y, float *dx,
                          float *dy)
{
    mat m = mat_from6(gs->ctm);

    mat_point(m, x, y, dx, dy);
}

static void path_moveto(path_ctx *pa, const gstate *gs, float x, float y)
{
    float dx;
    float dy;

    path_devpoint(gs, x, y, &dx, &dy);
    pa->cx = dx;
    pa->cy = dy;
    pa->sx = dx;
    pa->sy = dy;
    pa->has_cur = 1;
    path_bbox_add(pa, dx, dy);
}

static void path_lineto(path_ctx *pa, const gstate *gs, float x, float y)
{
    float dx;
    float dy;

    path_devpoint(gs, x, y, &dx, &dy);
    if (!pa->has_cur) {
        pa->cx = pa->sx = dx;
        pa->cy = pa->sy = dy;
        pa->has_cur = 1;
        path_bbox_add(pa, dx, dy);
        return;
    }
    path_edge(pa, pa->cx, pa->cy, dx, dy);
    pa->cx = dx;
    pa->cy = dy;
}

static void path_curve_dev(path_ctx *pa, float dx1, float dy1, float dx2,
                           float dy2, float dx3, float dy3)
{
    float len;
    int n;
    int i;
    float px = pa->cx;
    float py = pa->cy;

    len = hypotf(dx3 - px, dy3 - py) + hypotf(dx1 - px, dy1 - py);
    n = (int)(len / 5.0f);
    if (n < 4) {
        n = 4;
    }
    if (n > 24) {
        n = 24;
    }
    for (i = 1; i <= n; i++) {
        float t = (float)i / (float)n;
        float u = 1.0f - t;
        float bx = u * u * u * px + 3 * u * u * t * dx1 +
                   3 * u * t * t * dx2 + t * t * t * dx3;
        float by = u * u * u * py + 3 * u * u * t * dy1 +
                   3 * u * t * t * dy2 + t * t * t * dy3;

        path_edge(pa, pa->cx, pa->cy, bx, by);
        pa->cx = bx;
        pa->cy = by;
    }
}

static void path_curve(path_ctx *pa, const gstate *gs, float x1, float y1,
                       float x2, float y2, float x3, float y3)
{
    float dx1;
    float dy1;
    float dx2;
    float dy2;
    float dx3;
    float dy3;

    path_devpoint(gs, x1, y1, &dx1, &dy1);
    path_devpoint(gs, x2, y2, &dx2, &dy2);
    path_devpoint(gs, x3, y3, &dx3, &dy3);
    path_curve_dev(pa, dx1, dy1, dx2, dy2, dx3, dy3);
}

static void path_rect(path_ctx *pa, const gstate *gs, float x, float y,
                      float w, float h)
{
    float x0;
    float y0;
    float x1;
    float y1;
    float x2;
    float y2;
    float x3;
    float y3;

    path_devpoint(gs, x, y, &x0, &y0);
    path_devpoint(gs, x + w, y, &x1, &y1);
    path_devpoint(gs, x + w, y + h, &x2, &y2);
    path_devpoint(gs, x, y + h, &x3, &y3);
    path_edge(pa, x0, y0, x1, y1);
    path_edge(pa, x1, y1, x2, y2);
    path_edge(pa, x2, y2, x3, y3);
    path_edge(pa, x3, y3, x0, y0);
    pa->cx = x0;
    pa->cy = y0;
    pa->sx = x0;
    pa->sy = y0;
    pa->has_cur = 1;
}

static void path_closepath(path_ctx *pa)
{
    if (pa->has_cur && (pa->cx != pa->sx || pa->cy != pa->sy)) {
        path_edge(pa, pa->cx, pa->cy, pa->sx, pa->sy);
        pa->cx = pa->sx;
        pa->cy = pa->sy;
    }
}

/* Adds one horizontal span's coverage to a row buffer [clipx0, clipx1). */
static void row_add_span(float *row, int clipx0, int clipx1, float xa,
                         float xb, float weight)
{
    int ix0;
    int ix1;
    int x;

    if (xa < (float)clipx0) {
        xa = (float)clipx0;
    }
    if (xb > (float)clipx1) {
        xb = (float)clipx1;
    }
    if (xb <= xa) {
        return;
    }
    ix0 = (int)floorf(xa);
    ix1 = (int)floorf(xb);
    if (ix0 == ix1) {
        row[ix0 - clipx0] += (xb - xa) * weight;
        return;
    }
    row[ix0 - clipx0] += ((float)(ix0 + 1) - xa) * weight;
    for (x = ix0 + 1; x < ix1; x++) {
        if (x < clipx1) {
            row[x - clipx0] += weight;
        }
    }
    if (ix1 < clipx1) {
        row[ix1 - clipx0] += (xb - (float)ix1) * weight;
    }
}

static void path_fill(rctx *r, path_ctx *pa, float gray, float alpha)
{
    int i;
    float ymin = 1e9f;
    float ymax = -1e9f;
    int y0;
    int y1;
    int y;
    int clipw;
    float *row;
    unsigned char col;

    if (!pa->n || alpha <= 0.0f || !pa->has_bbox) {
        return;
    }
    clipw = r->clip[2] - r->clip[0];
    if (clipw <= 0 || r->clip[3] <= r->clip[1]) {
        return;
    }
    col = gray_to_screen(r, gray);
    if (pa->cap > pa->xcap) {
        pa->xs = lr_xrealloc(pa->xs, (size_t)pa->cap * sizeof(float));
        pa->xcap = pa->cap;
    }
    row = lr_xmalloc((size_t)clipw * sizeof(float));
    for (i = 0; i < pa->n; i++) {
        if (pa->e[i].y0 < ymin) {
            ymin = pa->e[i].y0;
        }
        if (pa->e[i].y1 < ymin) {
            ymin = pa->e[i].y1;
        }
        if (pa->e[i].y0 > ymax) {
            ymax = pa->e[i].y0;
        }
        if (pa->e[i].y1 > ymax) {
            ymax = pa->e[i].y1;
        }
    }
    y0 = (int)floorf(ymin);
    y1 = (int)ceilf(ymax);
    if (y0 < r->clip[1]) {
        y0 = r->clip[1];
    }
    if (y1 > r->clip[3] - 1) {
        y1 = r->clip[3] - 1;
    }
    for (y = y0; y <= y1; y++) {
        int sub;
        int x;

        memset(row, 0, (size_t)clipw * sizeof(float));
        for (sub = 0; sub < 4; sub++) {
            float yc = (float)y + ((float)sub + 0.5f) * 0.25f;
            int nx = 0;
            int a;
            int b;

            for (i = 0; i < pa->n; i++) {
                float ax = pa->e[i].x0;
                float ay = pa->e[i].y0;
                float bx = pa->e[i].x1;
                float by = pa->e[i].y1;

                if ((ay <= yc && by > yc) || (by <= yc && ay > yc)) {
                    float x = ax + (yc - ay) * (bx - ax) / (by - ay);

                    pa->xs[nx++] = x;
                }
            }
            if (nx < 2) {
                continue;
            }
            for (a = 1; a < nx; a++) {
                float v = pa->xs[a];

                b = a - 1;
                while (b >= 0 && pa->xs[b] > v) {
                    pa->xs[b + 1] = pa->xs[b];
                    b--;
                }
                pa->xs[b + 1] = v;
            }
            for (a = 0; a + 1 < nx; a += 2) {
                row_add_span(row, r->clip[0], r->clip[2], pa->xs[a],
                             pa->xs[a + 1], 0.25f);
            }
        }
        for (x = 0; x < clipw; x++) {
            if (row[x] > 0.0f) {
                blend_px(r, r->clip[0] + x, y, col, row[x] * alpha);
            }
        }
    }
    free(row);
}

static void stroke_edge(rctx *r, float x0, float y0, float x1, float y1,
                        float halfw, unsigned char col, float alpha)
{
    float minx;
    float maxx;
    float miny;
    float maxy;
    float dx = x1 - x0;
    float dy = y1 - y0;
    float len2 = dx * dx + dy * dy;
    int ix0;
    int ix1;
    int iy0;
    int iy1;
    int y;
    int x;

    if (alpha <= 0.0f) {
        return;
    }
    if (halfw < 0.35f) {
        halfw = 0.35f;
    }
    minx = (x0 < x1 ? x0 : x1) - halfw - 1.0f;
    maxx = (x0 > x1 ? x0 : x1) + halfw + 1.0f;
    miny = (y0 < y1 ? y0 : y1) - halfw - 1.0f;
    maxy = (y0 > y1 ? y0 : y1) + halfw + 1.0f;
    ix0 = clampi((int)floorf(minx), r->clip[0], r->clip[2] - 1);
    ix1 = clampi((int)ceilf(maxx), r->clip[0], r->clip[2] - 1);
    iy0 = clampi((int)floorf(miny), r->clip[1], r->clip[3] - 1);
    iy1 = clampi((int)ceilf(maxy), r->clip[1], r->clip[3] - 1);
    for (y = iy0; y <= iy1; y++) {
        for (x = ix0; x <= ix1; x++) {
            float px = (float)x + 0.5f;
            float py = (float)y + 0.5f;
            float t = 0.0f;
            float ex;
            float ey;
            float d;
            float cov;

            if (len2 > 0.0001f) {
                t = ((px - x0) * dx + (py - y0) * dy) / len2;
                t = clampf(t, 0.0f, 1.0f);
            }
            ex = px - (x0 + t * dx);
            ey = py - (y0 + t * dy);
            d = sqrtf(ex * ex + ey * ey);
            cov = halfw + 0.5f - d;
            if (cov > 1.0f) {
                cov = 1.0f;
            }
            if (cov > 0.0f) {
                blend_px(r, x, y, col, cov * alpha);
            }
        }
    }
}

static void path_stroke(rctx *r, path_ctx *pa, const gstate *gs, float gray,
                        float alpha)
{
    mat m = mat_from6(gs->ctm);
    float dev_scale = sqrtf(fabsf(m.a * m.d - m.b * m.c));
    float halfw = gs->lw * dev_scale * 0.5f;
    unsigned char col = gray_to_screen(r, gray);
    int i;

    for (i = 0; i < pa->n; i++) {
        stroke_edge(r, pa->e[i].x0, pa->e[i].y0, pa->e[i].x1, pa->e[i].y1,
                    halfw, col, alpha);
    }
}

/* ---- images ------------------------------------------------------------- */

typedef struct {
    int w;
    int h;
    int is_mask;
    unsigned char *gray;  /* w*h, 0=black, 255=white */
    unsigned char *alpha; /* optional w*h */
} dec_image;

static void dec_image_free(dec_image *im)
{
    free(im->gray);
    free(im->alpha);
    memset(im, 0, sizeof(*im));
}

/* Returns component count for a colour space object; fills indexed palette
 * info when the space is Indexed. */
static int cs_components(rctx *r, pdf_obj *cs, const unsigned char **pal,
                         int *pal_n, int *base_comp)
{
    pdf_obj *o = pdf_resolve(r->p, cs);

    if (pal) {
        *pal = NULL;
    }
    if (pal_n) {
        *pal_n = 0;
    }
    if (base_comp) {
        *base_comp = 1;
    }
    if (!o) {
        return 1;
    }
    if (o->type == PT_NAME) {
        if (strcmp(o->s, "DeviceRGB") == 0 || strcmp(o->s, "RGB") == 0) {
            return 3;
        }
        if (strcmp(o->s, "DeviceCMYK") == 0 || strcmp(o->s, "CMYK") == 0) {
            return 4;
        }
        if (strcmp(o->s, "DeviceGray") == 0 || strcmp(o->s, "G") == 0) {
            return 1;
        }
        return 1;
    }
    if (o->type == PT_ARRAY && o->n > 0) {
        pdf_obj *fam = pdf_resolve(r->p, o->items[0]);

        if (fam && fam->type == PT_NAME) {
            if (strcmp(fam->s, "Indexed") == 0 ||
                strcmp(fam->s, "I") == 0) {
                int bc = 1;
                const unsigned char *lookup = NULL;
                int hival = 0;

                if (o->n >= 2) {
                    bc = cs_components(r, o->items[1], NULL, NULL, NULL);
                }
                hival = (int)obj_num(r->p, o->n >= 3 ? o->items[2] : NULL,
                                     0);
                if (o->n >= 4) {
                    pdf_obj *lk = pdf_resolve(r->p, o->items[3]);

                    if (lk && lk->type == PT_STR) {
                        lookup = (const unsigned char *)lk->s;
                        hival = 0; /* pointer only; length unknown here */
                    } else if (lk && lk->is_stream) {
                        const unsigned char *ld;
                        size_t ll;
                        int dct = 0;

                        if (stream_decode(r->p, lk, &ld, &ll, &dct) == 0 &&
                            !dct) {
                            lookup = ld;
                            hival = (int)ll;
                        }
                    }
                }
                if (pal) {
                    *pal = lookup;
                }
                if (pal_n) {
                    /* Number of palette bytes; for strings we rely on the
                     * stream path or heuristics in decode below. */
                    *pal_n = hival;
                }
                if (base_comp) {
                    *base_comp = bc;
                }
                return 1; /* one index component */
            }
            if (strcmp(fam->s, "ICCBased") == 0 && o->n >= 2) {
                pdf_obj *st = pdf_resolve(r->p, o->items[1]);

                if (st && st->is_stream) {
                    int n = (int)obj_num(r->p, dict_get(st, "N"), 3);

                    return (n == 1 || n == 3 || n == 4) ? n : 3;
                }
            }
            if (strcmp(fam->s, "CalRGB") == 0) {
                return 3;
            }
            if (strcmp(fam->s, "CalGray") == 0) {
                return 1;
            }
            if (strcmp(fam->s, "Lab") == 0) {
                return 3;
            }
        }
    }
    return 1;
}

static unsigned char gray_from_comps(const float *c, int comps)
{
    float g;

    if (comps == 1) {
        g = c[0];
    } else if (comps == 3) {
        g = 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
    } else if (comps == 4) {
        float k = clampf(c[3], 0.0f, 1.0f);

        g = 1.0f - clampf(0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2] + k, 0.0f,
                          1.0f);
    } else {
        g = c[0];
    }
    return (unsigned char)clampf(g * 255.0f + 0.5f, 0.0f, 255.0f);
}

static int decode_image_obj(rctx *r, pdf_obj *stm, dec_image *out)
{
    const unsigned char *data;
    size_t len;
    int is_dct = 0;
    int w;
    int h;
    int bpc;
    int is_mask;
    pdf_obj *cs;
    pdf_obj *dec;
    pdf_obj *smask;
    const unsigned char *pal = NULL;
    int pal_n = 0;
    int base_comp = 1;
    int comps;
    int indexed = 0;
    int have_pal = 0;
    int i;

    memset(out, 0, sizeof(*out));
    if (!stm || !stm->is_stream) {
        return -1;
    }
    if (stream_decode(r->p, stm, &data, &len, &is_dct) != 0) {
        lr_log("pdf: image stream decode failed");
        return -1;
    }
    w = (int)obj_num(r->p, dict_get(stm, "Width"), 0);
    if (w <= 0) {
        w = (int)obj_num(r->p, dict_get(stm, "W"), 0);
    }
    h = (int)obj_num(r->p, dict_get(stm, "Height"), 0);
    if (h <= 0) {
        h = (int)obj_num(r->p, dict_get(stm, "H"), 0);
    }
    if (w <= 0 || h <= 0 || w > 10000 || h > 10000 ||
        (long long)w * h > 32000000LL) {
        return -1;
    }
    is_mask = (int)obj_num(r->p, dict_get(stm, "ImageMask"), 0) != 0;
    bpc = (int)obj_num(r->p, dict_get(stm, "BitsPerComponent"), 8);
    cs = dict_get_r(r->p, stm, "ColorSpace");
    if (!cs) {
        cs = dict_get_r(r->p, stm, "CS");
    }
    dec = dict_get_r(r->p, stm, "Decode");
    smask = dict_get_r(r->p, stm, "SMask");

    out->w = w;
    out->h = h;
    out->is_mask = is_mask;

    if (is_dct) {
        int iw = 0;
        int ih = 0;
        int n = 0;
        unsigned char *px = stbi_load_from_memory(data, (int)len, &iw, &ih, &n,
                                                  1);

        if (!px || iw <= 0 || ih <= 0) {
            lr_log("pdf: JPEG decode failed (%dx%d): %s", w, h,
                   stbi_failure_reason() ? stbi_failure_reason() : "unknown");
            free(px);
            return -1;
        }
        out->w = iw;
        out->h = ih;
        out->gray = lr_xmalloc((size_t)iw * (size_t)ih);
        memcpy(out->gray, px, (size_t)iw * (size_t)ih);
        free(px);
        if (dec && dec->type == PT_ARRAY && dec->n >= 2) {
            double d0 = obj_num(r->p, dec->items[0], 0);
            double d1 = obj_num(r->p, dec->items[1], 1);

            if (d0 > d1) {
                size_t k;

                for (k = 0; k < (size_t)iw * (size_t)ih; k++) {
                    out->gray[k] = (unsigned char)(255 - out->gray[k]);
                }
            }
        }
        return 0;
    }

    if (is_mask) {
        bpc = 1;
        comps = 1;
    } else {
        /* Detect Indexed directly to obtain the palette string length. */
        pdf_obj *cso = cs;
        comps = 1;

        while (cso && cso->type == PT_REF) {
            cso = pdf_resolve(r->p, cso);
        }
        if (cso && cso->type == PT_ARRAY && cso->n > 0) {
            pdf_obj *fam = pdf_resolve(r->p, cso->items[0]);

            if (fam && fam->type == PT_NAME &&
                strcmp(fam->s, "Indexed") == 0) {
                pdf_obj *cm = cso->items[3];

                indexed = 1;
                comps = 1;
                if (cso->n >= 2) {
                    base_comp = cs_components(r, cso->items[1], NULL, NULL,
                                              NULL);
                }
                if (cm && cm->type == PT_STR) {
                    pal = (const unsigned char *)cm->s;
                    pal_n = (int)cm->slen;
                    have_pal = 1;
                } else if (cm) {
                    pdf_obj *lk = pdf_resolve(r->p, cm);

                    if (lk && lk->is_stream) {
                        const unsigned char *ld;
                        size_t ll;
                        int dct = 0;

                        if (stream_decode(r->p, lk, &ld, &ll, &dct) == 0 &&
                            !dct) {
                            pal = ld;
                            pal_n = (int)ll;
                            have_pal = 1;
                        }
                    }
                }
            }
        }
        if (!indexed) {
            comps = cs_components(r, cs, NULL, NULL, NULL);
        }
    }
    if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8) {
        return -1;
    }
    {
        int maxval = (1 << bpc) - 1;
        size_t rowbytes = ((size_t)w * (size_t)comps * (size_t)bpc + 7) / 8;
        int x;
        int y;
        float decode_lo[4] = {0, 0, 0, 0};
        float decode_hi[4] = {1, 1, 1, 1};
        int ncomp_decode = comps;

        if (is_mask) {
            ncomp_decode = 1;
        }
        if (indexed) {
            ncomp_decode = 1;
        }
        if (dec && dec->type == PT_ARRAY) {
            for (i = 0; i < ncomp_decode && i * 2 + 1 < dec->n; i++) {
                decode_lo[i] = (float)obj_num(r->p, dec->items[i * 2], 0);
                decode_hi[i] = (float)obj_num(r->p, dec->items[i * 2 + 1], 1);
            }
        }
        if (len < rowbytes * (size_t)h) {
            return -1;
        }
        out->gray = lr_xmalloc((size_t)w * (size_t)h);
        if (is_mask) {
            out->alpha = lr_xmalloc((size_t)w * (size_t)h);
        }
        for (y = 0; y < h; y++) {
            const unsigned char *row = data + (size_t)y * rowbytes;
            int bitpos = 0;

            for (x = 0; x < w; x++) {
                float samples[4] = {0, 0, 0, 0};

                for (i = 0; i < comps; i++) {
                    int raw = 0;

                    if (bpc == 8) {
                        raw = row[(size_t)x * (size_t)comps + (size_t)i];
                    } else {
                        int bp = bitpos;

                        bitpos += bpc;
                        raw = (row[bp / 8] >> (8 - bpc - (bp % 8))) & maxval;
                    }
                    samples[i] = (float)raw / (float)maxval;
                }
                if (is_mask) {
                    float v = samples[0];

                    v = decode_lo[0] + v * (decode_hi[0] - decode_lo[0]);
                    out->gray[(size_t)y * (size_t)w + (size_t)x] = 255;
                    out->alpha[(size_t)y * (size_t)w + (size_t)x] =
                        (unsigned char)clampf(v * 255.0f + 0.5f, 0.0f, 255.0f);
                } else if (indexed) {
                    int idx = (int)(samples[0] * (float)maxval + 0.5f);
                    float tc[4] = {0, 0, 0, 0};
                    int k;

                    idx = clampi(idx, 0, 255);
                    if (have_pal && pal && (idx + 1) * base_comp <= pal_n) {
                        for (k = 0; k < base_comp && k < 4; k++) {
                            tc[k] = (float)pal[idx * base_comp + k] / 255.0f;
                        }
                    }
                    out->gray[(size_t)y * (size_t)w + (size_t)x] =
                        gray_from_comps(tc, base_comp);
                } else {
                    float c[4] = {0, 0, 0, 0};
                    int k;

                    for (k = 0; k < comps && k < 4; k++) {
                        float lo = (k < ncomp_decode) ? decode_lo[k] : 0.0f;
                        float hi = (k < ncomp_decode) ? decode_hi[k] : 1.0f;

                        c[k] = lo + samples[k] * (hi - lo);
                    }
                    out->gray[(size_t)y * (size_t)w + (size_t)x] =
                        gray_from_comps(c, comps);
                }
            }
        }
    }
    if (smask && smask->is_stream) {
        dec_image m;

        memset(&m, 0, sizeof(m));
        if (decode_image_obj(r, smask, &m) == 0 && m.gray) {
            out->alpha = lr_xmalloc((size_t)w * (size_t)h);
            for (i = 0; i < w * h; i++) {
                int mx = i % w;
                int my = i / w;
                int sx = mx * m.w / w;
                int sy = my * m.h / h;

                if (sx >= m.w) {
                    sx = m.w - 1;
                }
                if (sy >= m.h) {
                    sy = m.h - 1;
                }
                out->alpha[i] = m.gray[(size_t)sy * (size_t)m.w + (size_t)sx];
            }
        }
        dec_image_free(&m);
    }
    return 0;
}

static void draw_image(rctx *r, gstate *gs, pdf_obj *stm)
{
    dec_image im;
    mat ctm;
    mat inv;
    float det;
    float cx[4];
    float cy[4];
    float minx;
    float maxx;
    float miny;
    float maxy;
    int x0;
    int x1;
    int y0;
    int y1;
    int px;
    int py;
    unsigned char fillcol = gray_to_screen(r, gs->fill_g);

    if (decode_image_obj(r, stm, &im) != 0) {
        return;
    }
    ctm = mat_from6(gs->ctm);
    det = ctm.a * ctm.d - ctm.b * ctm.c;
    if (fabsf(det) < 1e-9f) {
        dec_image_free(&im);
        return;
    }
    mat_point(ctm, 0, 0, &cx[0], &cy[0]);
    mat_point(ctm, 1, 0, &cx[1], &cy[1]);
    mat_point(ctm, 1, 1, &cx[2], &cy[2]);
    mat_point(ctm, 0, 1, &cx[3], &cy[3]);
    minx = cx[0];
    maxx = cx[0];
    miny = cy[0];
    maxy = cy[0];
    {
        int i;

        for (i = 1; i < 4; i++) {
            if (cx[i] < minx) {
                minx = cx[i];
            }
            if (cx[i] > maxx) {
                maxx = cx[i];
            }
            if (cy[i] < miny) {
                miny = cy[i];
            }
            if (cy[i] > maxy) {
                maxy = cy[i];
            }
        }
    }
    x0 = clampi((int)floorf(minx), r->clip[0], r->clip[2]);
    x1 = clampi((int)ceilf(maxx), r->clip[0], r->clip[2]);
    y0 = clampi((int)floorf(miny), r->clip[1], r->clip[3]);
    y1 = clampi((int)ceilf(maxy), r->clip[1], r->clip[3]);
    inv.a = ctm.d / det;
    inv.b = -ctm.b / det;
    inv.c = -ctm.c / det;
    inv.d = ctm.a / det;
    inv.e = (ctm.c * ctm.f - ctm.d * ctm.e) / det;
    inv.f = (ctm.b * ctm.e - ctm.a * ctm.f) / det;

    for (py = y0; py < y1; py++) {
        for (px = x0; px < x1; px++) {
            float u = inv.a * ((float)px + 0.5f) + inv.c * ((float)py + 0.5f) +
                      inv.e;
            float v = inv.b * ((float)px + 0.5f) + inv.d * ((float)py + 0.5f) +
                      inv.f;
            int sx;
            int sy;
            unsigned char g;
            unsigned char a = 255;

            if (u < 0.0f || u >= 1.0f || v < 0.0f || v >= 1.0f) {
                continue;
            }
            sx = (int)(u * (float)im.w);
            sy = (int)((1.0f - v) * (float)im.h);
            sx = clampi(sx, 0, im.w - 1);
            sy = clampi(sy, 0, im.h - 1);
            g = im.gray[(size_t)sy * (size_t)im.w + (size_t)sx];
            if (im.alpha) {
                int ax = (int)(u * (float)im.w);
                int ay = (int)((1.0f - v) * (float)im.h);

                ax = clampi(ax, 0, im.w - 1);
                ay = clampi(ay, 0, im.h - 1);
                a = im.alpha[(size_t)ay * (size_t)im.w + (size_t)ax];
            }
            if (im.is_mask) {
                if (a > 0) {
                    blend_px(r, px, py, fillcol,
                             (float)a / 255.0f * gs->fill_a);
                }
            } else {
                unsigned char col = gray_to_screen(r, (float)g / 255.0f);

                blend_px(r, px, py, col, (float)a / 255.0f * gs->fill_a);
            }
        }
    }
    dec_image_free(&im);
}

/* ---- content tokenizer -------------------------------------------------- */

typedef union tp_blk {
    union tp_blk *next;
    double d;
} tp_blk;

typedef struct {
    tp_blk *blocks;
} tpool;

static void *tp_alloc(tpool *tp, size_t n)
{
    tp_blk *b = lr_xmalloc(sizeof(tp_blk) + (n ? n : 1));

    b->next = tp->blocks;
    tp->blocks = b;
    memset((unsigned char *)(b + 1), 0, n ? n : 1);
    return (unsigned char *)(b + 1);
}

static void tp_free(tpool *tp)
{
    tp_blk *b = tp->blocks;

    while (b) {
        tp_blk *next = b->next;

        free(b);
        b = next;
    }
    tp->blocks = NULL;
}

typedef struct ctoken ctoken;

enum { CT_NUM = 1, CT_NAME, CT_STR, CT_ARR, CT_KW };

struct ctoken {
    int type;
    float num;
    char *s;
    size_t slen;
    ctoken *arr;
    int n;
    char kw[24];
};

typedef struct {
    const unsigned char *d;
    size_t n;
    size_t pos;
    lr_pdf *p;
    tpool *tp;
} clex;

static void clex_skip(clex *lx)
{
    while (lx->pos < lx->n) {
        unsigned char c = lx->d[lx->pos];

        if (pdf_is_ws(c)) {
            lx->pos++;
        } else if (c == '%') {
            while (lx->pos < lx->n && lx->d[lx->pos] != '\n' &&
                   lx->d[lx->pos] != '\r') {
                lx->pos++;
            }
        } else {
            break;
        }
    }
}

static int clex_token(clex *lx, ctoken *t, int depth);

static int clex_array(clex *lx, ctoken *t, int depth)
{
    ctoken *items = NULL;
    int n = 0;
    int cap = 0;

    lx->pos++; /* '[' */
    for (;;) {
        ctoken sub;

        clex_skip(lx);
        if (lx->pos >= lx->n) {
            free(items);
            return -1;
        }
        if (lx->d[lx->pos] == ']') {
            lx->pos++;
            break;
        }
        memset(&sub, 0, sizeof(sub));
        if (clex_token(lx, &sub, depth + 1) != 1) {
            free(items);
            return -1;
        }
        if (n >= cap) {
            int ncap = cap ? cap * 2 : 8;

            items = lr_xrealloc(items, (size_t)ncap * sizeof(*items));
            cap = ncap;
        }
        items[n++] = sub;
    }
    t->type = CT_ARR;
    t->n = n;
    if (n > 0) {
        t->arr = tp_alloc(lx->tp, (size_t)n * sizeof(ctoken));
        memcpy(t->arr, items, (size_t)n * sizeof(ctoken));
    }
    free(items);
    return 1;
}

static int clex_token(clex *lx, ctoken *t, int depth)
{
    unsigned char c;

    memset(t, 0, sizeof(*t));
    clex_skip(lx);
    if (lx->pos >= lx->n) {
        return 0;
    }
    c = lx->d[lx->pos];
    if (c == '[') {
        if (depth > 6) {
            return -1;
        }
        return clex_array(lx, t, depth);
    }
    if (c == ']') {
        lx->pos++;
        t->type = CT_KW;
        snprintf(t->kw, sizeof(t->kw), "]");
        return 1;
    }
    if (c == '(') {
        char *out = tp_alloc(lx->tp, lx->n - lx->pos + 1);
        size_t n = 0;
        int d = 1;

        lx->pos++;
        while (lx->pos < lx->n && d > 0) {
            unsigned char ch = lx->d[lx->pos++];

            if (ch == '\\') {
                unsigned char e;

                if (lx->pos >= lx->n) {
                    break;
                }
                e = lx->d[lx->pos++];
                if (e == 'n') {
                    out[n++] = '\n';
                } else if (e == 'r') {
                    out[n++] = '\r';
                } else if (e == 't') {
                    out[n++] = '\t';
                } else if (e == 'b') {
                    out[n++] = '\b';
                } else if (e == 'f') {
                    out[n++] = '\f';
                } else if (e == '\r') {
                    if (lx->pos < lx->n && lx->d[lx->pos] == '\n') {
                        lx->pos++;
                    }
                } else if (e == '\n') {
                    /* continuation */
                } else if (e >= '0' && e <= '7') {
                    int v = e - '0';
                    int k;

                    for (k = 0; k < 2 && lx->pos < lx->n &&
                                lx->d[lx->pos] >= '0' &&
                                lx->d[lx->pos] <= '7';
                         k++) {
                        v = v * 8 + (lx->d[lx->pos++] - '0');
                    }
                    out[n++] = (char)(v & 0xff);
                } else {
                    out[n++] = (char)e;
                }
            } else if (ch == '(') {
                d++;
                out[n++] = '(';
            } else if (ch == ')') {
                d--;
                if (d > 0) {
                    out[n++] = ')';
                }
            } else if (ch == '\r') {
                if (lx->pos < lx->n && lx->d[lx->pos] == '\n') {
                    lx->pos++;
                }
                out[n++] = '\n';
            } else {
                out[n++] = (char)ch;
            }
        }
        t->type = CT_STR;
        t->s = out;
        t->slen = n;
        return 1;
    }
    if (c == '<') {
        if (lx->pos + 1 < lx->n && lx->d[lx->pos + 1] == '<') {
            pparse pp;
            pdf_obj *dict;

            pp.p = lx->p;
            pp.d = lx->d;
            pp.n = lx->n;
            pp.pos = lx->pos;
            pp.depth = 0;
            dict = parse_dict(&pp, 0);
            if (!dict) {
                return -1;
            }
            lx->pos = pp.pos;
            t->type = CT_NAME;
            t->s = "";
            t->slen = 0;
            return 1;
        }
        {
            char *out = tp_alloc(lx->tp, (lx->n - lx->pos) / 2 + 2);
            size_t n = 0;
            int hi = -1;

            lx->pos++;
            while (lx->pos < lx->n) {
                unsigned char ch = lx->d[lx->pos++];

                if (ch == '>') {
                    break;
                }
                if (pdf_is_ws(ch)) {
                    continue;
                }
                {
                    int h = pdf_hex(ch);

                    if (h < 0) {
                        continue;
                    }
                    if (hi < 0) {
                        hi = h;
                    } else {
                        out[n++] = (char)((hi << 4) | h);
                        hi = -1;
                    }
                }
            }
            if (hi >= 0) {
                out[n++] = (char)(hi << 4);
            }
            t->type = CT_STR;
            t->s = out;
            t->slen = n;
            return 1;
        }
    }
    if (c == '/') {
        char *out = tp_alloc(lx->tp, lx->n - lx->pos + 1);
        size_t n = 0;

        lx->pos++;
        while (lx->pos < lx->n) {
            unsigned char ch = lx->d[lx->pos];

            if (pdf_is_ws(ch) || pdf_is_delim(ch)) {
                break;
            }
            if (ch == '#' && lx->pos + 2 < lx->n) {
                int h1 = pdf_hex(lx->d[lx->pos + 1]);
                int h2 = pdf_hex(lx->d[lx->pos + 2]);

                if (h1 >= 0 && h2 >= 0) {
                    ch = (unsigned char)((h1 << 4) | h2);
                    lx->pos += 2;
                }
            }
            out[n++] = (char)ch;
            lx->pos++;
        }
        out[n] = '\0';
        t->type = CT_NAME;
        t->s = out;
        t->slen = n;
        return 1;
    }
    if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.') {
        int isint = 0;
        double v = 0;

        if (scan_number(lx->d, lx->n, &lx->pos, &isint, &v) == 0) {
            t->type = CT_NUM;
            t->num = (float)v;
            return 1;
        }
        if (c == '-' || c == '+') {
            lx->pos++;
            t->type = CT_KW;
            t->kw[0] = (char)c;
            t->kw[1] = '\0';
            return 1;
        }
    }
    {
        size_t k = 0;

        while (lx->pos < lx->n && !pdf_is_ws(lx->d[lx->pos]) &&
               !pdf_is_delim(lx->d[lx->pos])) {
            if (k + 1 < sizeof(t->kw)) {
                t->kw[k] = (char)lx->d[lx->pos];
            }
            k++;
            lx->pos++;
        }
        if (k == 0) {
            lx->pos++;
            return -1;
        }
        t->kw[k < sizeof(t->kw) ? k : sizeof(t->kw) - 1] = '\0';
        t->type = CT_KW;
        return 1;
    }
}

/* ---- resource lookup / text --------------------------------------------- */

static pdf_obj *resource_get(rctx *r, gstate *gs, const char *category,
                             const char *name)
{
    pdf_obj *res = gs->resources;
    pdf_obj *cat;
    char buf[100];

    if (!res || res->type != PT_DICT || !name || strlen(name) >= sizeof(buf)) {
        return NULL;
    }
    snprintf(buf, sizeof(buf), "%s", name);
    cat = dict_get_r(r->p, res, category);
    if (!cat || cat->type != PT_DICT) {
        return NULL;
    }
    return pdf_resolve(r->p, dict_get(cat, buf));
}

static void apply_extgstate(rctx *r, gstate *gs, const char *name)
{
    pdf_obj *d = resource_get(r, gs, "ExtGState", name);

    if (!d || d->type != PT_DICT) {
        return;
    }
    if (dict_get(d, "ca")) {
        gs->fill_a = (float)obj_num(r->p, dict_get(d, "ca"), gs->fill_a);
    }
    if (dict_get(d, "CA")) {
        gs->stroke_a = (float)obj_num(r->p, dict_get(d, "CA"), gs->stroke_a);
    }
    if (dict_get(d, "LW")) {
        gs->lw = (float)obj_num(r->p, dict_get(d, "LW"), gs->lw);
    }
    gs->fill_a = clampf(gs->fill_a, 0.0f, 1.0f);
    gs->stroke_a = clampf(gs->stroke_a, 0.0f, 1.0f);
}

static void blit_glyph(rctx *r, gstate *gs, const stbtt_fontinfo *fi, int gid,
                       float devx, float devy, float emx, float emy)
{
    int x0;
    int y0;
    int x1;
    int y1;
    int w;
    int h;
    unsigned char *bm;
    float sx;
    float sy;
    int py;
    int px;
    unsigned char col;

    if (!fi || gid <= 0 || gid >= fi->numGlyphs || emx <= 0.2f ||
        emy <= 0.2f || emx > 900.0f || emy > 900.0f) {
        return;
    }
    sx = stbtt_ScaleForMappingEmToPixels(fi, emx);
    sy = stbtt_ScaleForMappingEmToPixels(fi, emy);
    stbtt_GetGlyphBitmapBoxSubpixel(fi, gid, sx, sy, 0.0f, 0.0f, &x0, &y0,
                                    &x1, &y1);
    w = x1 - x0;
    h = y1 - y0;
    if (w <= 0 || h <= 0 || w > 1200 || h > 1200 ||
        (long long)w * h > 1200000LL) {
        return;
    }
    bm = lr_xmalloc((size_t)w * (size_t)h);
    stbtt_MakeGlyphBitmapSubpixel(fi, bm, w, h, w, sx, sy, 0.0f, 0.0f, gid);
    col = gray_to_text(r, gs->fill_g);
    {
        int ox = (int)floorf(devx) + x0;
        int oy = (int)floorf(devy) + y0;

        for (py = 0; py < h; py++) {
            int yy = oy + py;

            if (yy < r->clip[1] || yy >= r->clip[3]) {
                continue;
            }
            for (px = 0; px < w; px++) {
                unsigned char cov = bm[(size_t)py * (size_t)w + (size_t)px];

                if (cov) {
                    float cf = (float)cov / 255.0f;

                    /* Slightly fatten anti-aliased edges so thin embedded
                     * strokes stay black instead of washing out to grey. */
                    cf = sqrtf(cf);
                    x1 = ox + px;
                    blend_px(r, x1, yy, col, cf * gs->fill_a);
                }
            }
        }
    }
    free(bm);
}

static void show_text(rctx *r, gstate *gs, const char *bytes, size_t len)
{
    pdf_font *f = gs->font;
    size_t i = 0;

    if (!f || gs->font_size <= 0.0f) {
        return;
    }
    while (i < len) {
        uint32_t code = 0;
        uint32_t uni = 0;
        uint32_t gid = 0;
        int step = 1;
        float w1000;
        float tx;

        if (f->is_type0) {
            if (i + 1 >= len) {
                break;
            }
            code = ((uint32_t)(unsigned char)bytes[i] << 8) |
                   (uint32_t)(unsigned char)bytes[i + 1];
            step = 2;
        } else {
            code = (uint32_t)(unsigned char)bytes[i];
            step = 1;
        }
        w1000 = (float)font_width(r->p, f, code);
        tx = (w1000 / 1000.0f * gs->font_size + gs->tc +
              ((!f->is_type0 && code == 32) ? gs->tw : 0.0f)) * gs->th;
        if (gs->tr != 3 && gs->tr != 7) {
            mat tm = mat_from6(gs->tm);
            mat ctm = mat_from6(gs->ctm);
            mat T = mat_apply(tm, ctm);
            float emx = gs->font_size * gs->th * hypotf(T.a, T.b);
            float emy = gs->font_size * hypotf(T.c, T.d);
            float devx = T.e + T.c * gs->rise;
            float devy = T.f + T.d * gs->rise;
            int drew = 0;

            if (f->has_ttf) {
                gid = font_gid(f, code, &uni);
                if (gid > 0 && (int)gid < f->ttf.numGlyphs) {
                    blit_glyph(r, gs, &f->ttf, (int)gid, devx, devy, emx, emy);
                    drew = 1;
                }
            } else {
                uni = font_unicode(f, code);
            }
            if (!drew) {
                if (f->is_type0 || f->has_ttf) {
                    uni = font_unicode(f, code);
                }
                if (uni && ensure_fallback(r->p)) {
                    int fg = stbtt_FindGlyphIndex(&r->p->fallback, (int)uni);

                    if (fg > 0) {
                        blit_glyph(r, gs, &r->p->fallback, fg, devx, devy, emx,
                                   emy);
                    }
                }
            }
        }
        gs->tm[4] += tx * gs->tm[0];
        gs->tm[5] += tx * gs->tm[1];
        i += (size_t)step;
    }
}

static void move_text_line(gstate *gs, float tx, float ty)
{
    mat t = {1, 0, 0, 1, tx, ty};
    mat m = mat_apply(t, mat_from6(gs->tlm));

    mat_to6(m, gs->tlm);
    memcpy(gs->tm, gs->tlm, sizeof(gs->tm));
}

/* ---- inline images ------------------------------------------------------ */

static pdf_obj *ctoken_to_obj(lr_pdf *p, const ctoken *t)
{
    pdf_obj *o;

    if (t->type == CT_NUM) {
        o = pdf_new(p, (t->num == (float)(int)t->num) ? PT_INT : PT_REAL);
        if (o) {
            o->num = t->num;
        }
        return o;
    }
    if (t->type == CT_NAME) {
        o = pdf_new(p, PT_NAME);
        if (o) {
            o->s = dup_bytes(p, t->s ? (const unsigned char *)t->s : (const unsigned char *)"",
                             t->s ? t->slen : 0);
            o->slen = t->s ? t->slen : 0;
        }
        return o;
    }
    if (t->type == CT_STR) {
        o = pdf_new(p, PT_STR);
        if (o) {
            o->s = dup_bytes(p, (const unsigned char *)t->s, t->slen);
            o->slen = t->slen;
        }
        return o;
    }
    if (t->type == CT_ARR) {
        int i;

        o = pdf_new(p, PT_ARRAY);
        if (!o) {
            return NULL;
        }
        if (t->n > 0) {
            o->items = pdf_alloc(p, (size_t)t->n * sizeof(*o->items));
            for (i = 0; i < t->n; i++) {
                o->items[i] = ctoken_to_obj(p, &t->arr[i]);
            }
            o->n = t->n;
        }
        return o;
    }
    if (t->type == CT_KW) {
        if (strcmp(t->kw, "true") == 0) {
            o = pdf_new(p, PT_BOOL);
            if (o) {
                o->num = 1;
            }
            return o;
        }
        if (strcmp(t->kw, "false") == 0 || strcmp(t->kw, "null") == 0) {
            return pdf_new(p, strcmp(t->kw, "false") == 0 ? PT_BOOL : PT_NULL);
        }
    }
    return pdf_new(p, PT_NULL);
}

static void inline_image(rctx *r, gstate *gs, clex *lx)
{
    char *keys[24];
    pdf_obj *vals[24];
    int nk = 0;
    pdf_obj *stm = NULL;
    pdf_obj *filt;
    size_t data_start;
    size_t data_len = 0;
    size_t p;
    int has_len = 0;
    long explicit_len = 0;
    int kind = 0; /* 0 unknown/plain, 1 DCT, 2 hex, 3 a85 */
    int i;

    for (;;) {
        ctoken kt;
        ctoken vt;
        int rc;

        memset(&kt, 0, sizeof(kt));
        rc = clex_token(lx, &kt, 0);
        if (rc != 1) {
            return;
        }
        if (kt.type == CT_KW && strcmp(kt.kw, "ID") == 0) {
            break;
        }
        if (kt.type != CT_NAME || nk >= 24) {
            return;
        }
        memset(&vt, 0, sizeof(vt));
        if (clex_token(lx, &vt, 0) != 1) {
            return;
        }
        keys[nk] = kt.s;
        vals[nk] = ctoken_to_obj(r->p, &vt);
        nk++;
    }
    /* One whitespace byte (or CRLF) after ID starts the binary data. */
    if (lx->pos + 1 < lx->n && lx->d[lx->pos] == '\r' &&
        lx->d[lx->pos + 1] == '\n') {
        lx->pos += 2;
    } else if (lx->pos < lx->n && pdf_is_ws(lx->d[lx->pos])) {
        lx->pos++;
    }
    data_start = lx->pos;
    stm = pdf_new(r->p, PT_DICT);
    if (!stm) {
        return;
    }
    if (nk > 0) {
        stm->keys = pdf_alloc(r->p, (size_t)nk * sizeof(*stm->keys));
        stm->items = pdf_alloc(r->p, (size_t)nk * sizeof(*stm->items));
        for (i = 0; i < nk; i++) {
            stm->keys[i] = dup_bytes(r->p, (const unsigned char *)keys[i],
                                     strlen(keys[i]));
            stm->items[i] = vals[i];
        }
        stm->n = nk;
    }
    if (dict_get(stm, "L") || dict_get(stm, "Length")) {
        explicit_len = (long)obj_num(r->p, dict_get(stm, "L")
                                              ? dict_get(stm, "L")
                                              : dict_get(stm, "Length"),
                                     0);
        if (explicit_len > 0) {
            has_len = 1;
        }
    }
    filt = pdf_resolve(r->p, dict_get(stm, "F"));
    if (!filt) {
        filt = pdf_resolve(r->p, dict_get(stm, "Filter"));
    }
    if (filt && filt->type == PT_NAME) {
        if (strcmp(filt->s, "DCTDecode") == 0 || strcmp(filt->s, "DCT") == 0) {
            kind = 1;
        } else if (strcmp(filt->s, "ASCIIHexDecode") == 0 ||
                   strcmp(filt->s, "AHx") == 0) {
            kind = 2;
        } else if (strcmp(filt->s, "ASCII85Decode") == 0 ||
                   strcmp(filt->s, "A85") == 0) {
            kind = 3;
        }
    } else if (filt && filt->type == PT_ARRAY) {
        for (i = 0; i < filt->n; i++) {
            pdf_obj *f = pdf_resolve(r->p, filt->items[i]);

            if (f && f->type == PT_NAME) {
                if (strcmp(f->s, "DCTDecode") == 0 ||
                    strcmp(f->s, "DCT") == 0) {
                    kind = 1;
                } else if (strcmp(f->s, "ASCIIHexDecode") == 0 ||
                           strcmp(f->s, "AHx") == 0) {
                    kind = kind ? kind : 2;
                } else if (strcmp(f->s, "ASCII85Decode") == 0 ||
                           strcmp(f->s, "A85") == 0) {
                    kind = kind ? kind : 3;
                }
            }
        }
    }
    if (has_len && data_start + (size_t)explicit_len <= lx->n) {
        data_len = (size_t)explicit_len;
    } else if (kind == 1) {
        for (p = data_start; p + 1 < lx->n; p++) {
            if (lx->d[p] == 0xff && lx->d[p + 1] == 0xd9) {
                data_len = p + 2 - data_start;
                break;
            }
        }
        if (data_len == 0) {
            data_len = lx->n - data_start;
        }
    } else if (kind == 2) {
        for (p = data_start; p < lx->n; p++) {
            if (lx->d[p] == '>') {
                data_len = p + 1 - data_start;
                break;
            }
        }
    } else if (kind == 3) {
        for (p = data_start; p + 1 < lx->n; p++) {
            if (lx->d[p] == '~' && lx->d[p + 1] == '>') {
                data_len = p + 2 - data_start;
                break;
            }
        }
    } else {
        /* Look for whitespace + EI + whitespace/EOL. */
        for (p = data_start + 1; p + 2 < lx->n; p++) {
            if (pdf_is_ws(lx->d[p - 1]) && lx->d[p] == 'E' &&
                lx->d[p + 1] == 'I' &&
                (p + 2 >= lx->n || pdf_is_ws(lx->d[p + 2]))) {
                data_len = p - 1 - data_start;
                break;
            }
        }
    }
    stm->is_stream = 1;
    stm->raw = lx->d + data_start;
    stm->raw_len = data_len;
    draw_image(r, gs, stm);

    /* Advance past the data and the EI marker. */
    lx->pos = data_start + data_len;
    while (lx->pos < lx->n && pdf_is_ws(lx->d[lx->pos])) {
        lx->pos++;
    }
    if (lx->pos + 1 < lx->n && lx->d[lx->pos] == 'E' &&
        lx->d[lx->pos + 1] == 'I') {
        lx->pos += 2;
    }
}

/* ---- content stream runner ---------------------------------------------- */

static float tok_num(const ctoken *t, float def)
{
    return t && t->type == CT_NUM ? t->num : def;
}

static void copy_tok_name(const ctoken *t, char *out, size_t cap)
{
    size_t n;

    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!t || t->type != CT_NAME || !t->s) {
        return;
    }
    n = t->slen;
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, t->s, n);
    out[n] = '\0';
}

static void content_gray_rgb(float *g, const ctoken *ops, int n)
{
    if (n < 3) {
        return;
    }
    *g = 0.299f * tok_num(&ops[n - 3], 0) + 0.587f * tok_num(&ops[n - 2], 0) +
         0.114f * tok_num(&ops[n - 1], 0);
}

static void content_gray_cmyk(float *g, const ctoken *ops, int n)
{
    float c;
    float m;
    float y;
    float k;

    if (n < 4) {
        return;
    }
    c = clampf(tok_num(&ops[n - 4], 0), 0.0f, 1.0f);
    m = clampf(tok_num(&ops[n - 3], 0), 0.0f, 1.0f);
    y = clampf(tok_num(&ops[n - 2], 0), 0.0f, 1.0f);
    k = clampf(tok_num(&ops[n - 1], 0), 0.0f, 1.0f);
    *g = 1.0f - clampf(0.3f * c + 0.59f * m + 0.11f * y + k, 0.0f, 1.0f);
}

static void content_set_color(rctx *r, gstate *gs, const ctoken *ops, int n,
                              int stroke)
{
    float g = stroke ? gs->stroke_g : gs->fill_g;
    int i;
    int nums = 0;

    for (i = 0; i < n; i++) {
        if (ops[i].type == CT_NUM) {
            nums++;
        }
    }
    if (n > 0 && ops[n - 1].type == CT_NAME && ops[n - 1].slen > 0 &&
        ops[n - 1].s[0] != '\0') {
        return; /* pattern name: keep previous colour */
    }
    (void)r;
    if (nums >= 4) {
        int first = n - 4;

        content_gray_cmyk(&g, ops + first, 4);
    } else if (nums == 3) {
        content_gray_rgb(&g, ops, n);
    } else if (nums >= 1) {
        g = tok_num(&ops[n - 1], 0);
    }
    if (stroke) {
        gs->stroke_g = clampf(g, 0.0f, 1.0f);
    } else {
        gs->fill_g = clampf(g, 0.0f, 1.0f);
    }
}

static void run_content(rctx *r, gstate *gs, const unsigned char *data,
                        size_t len, int depth);

static void draw_form(rctx *r, gstate *gs, pdf_obj *xobj, int depth)
{
    const unsigned char *data;
    size_t len;
    int is_dct = 0;
    gstate sub;
    int save_clip[4];
    pdf_obj *mat_obj;
    pdf_obj *bbox;
    int i;

    if (stream_decode(r->p, xobj, &data, &len, &is_dct) != 0 || is_dct ||
        depth > 12) {
        return;
    }
    sub = *gs;
    mat_obj = dict_get_r(r->p, xobj, "Matrix");
    if (mat_obj && mat_obj->type == PT_ARRAY && mat_obj->n >= 6) {
        mat M;
        float v[6];

        for (i = 0; i < 6; i++) {
            v[i] = (float)obj_num(r->p, mat_obj->items[i], i == 0 || i == 3 ? 1 : 0);
        }
        M = mat_from6(v);
        mat_to6(mat_apply(M, mat_from6(gs->ctm)), sub.ctm);
    }
    bbox = dict_get_r(r->p, xobj, "BBox");
    memcpy(save_clip, r->clip, sizeof(save_clip));
    if (bbox && bbox->type == PT_ARRAY && bbox->n >= 4) {
        float bx0 = (float)obj_num(r->p, bbox->items[0], 0);
        float by0 = (float)obj_num(r->p, bbox->items[1], 0);
        float bx1 = (float)obj_num(r->p, bbox->items[2], 1);
        float by1 = (float)obj_num(r->p, bbox->items[3], 1);
        mat m = mat_from6(sub.ctm);
        float xs[4];
        float ys[4];
        float minx;
        float maxx;
        float miny;
        float maxy;
        int x0;
        int y0;
        int x1;
        int y1;

        mat_point(m, bx0, by0, &xs[0], &ys[0]);
        mat_point(m, bx1, by0, &xs[1], &ys[1]);
        mat_point(m, bx1, by1, &xs[2], &ys[2]);
        mat_point(m, bx0, by1, &xs[3], &ys[3]);
        minx = maxx = xs[0];
        miny = maxy = ys[0];
        for (i = 1; i < 4; i++) {
            if (xs[i] < minx) {
                minx = xs[i];
            }
            if (xs[i] > maxx) {
                maxx = xs[i];
            }
            if (ys[i] < miny) {
                miny = ys[i];
            }
            if (ys[i] > maxy) {
                maxy = ys[i];
            }
        }
        x0 = (int)floorf(minx);
        y0 = (int)floorf(miny);
        x1 = (int)ceilf(maxx) + 1;
        y1 = (int)ceilf(maxy) + 1;
        if (x0 > r->clip[0]) {
            r->clip[0] = x0;
        }
        if (y0 > r->clip[1]) {
            r->clip[1] = y0;
        }
        if (x1 < r->clip[2]) {
            r->clip[2] = x1;
        }
        if (y1 < r->clip[3]) {
            r->clip[3] = y1;
        }
    }
    {
        pdf_obj *res = dict_get_r(r->p, xobj, "Resources");

        if (res && res->type == PT_DICT) {
            sub.resources = res;
        }
    }
    run_content(r, &sub, data, len, depth + 1);
    memcpy(r->clip, save_clip, sizeof(save_clip));
}

static void apply_pending_clip(rctx *r, path_ctx *pa)
{
    if (pa->has_bbox) {
        int x0 = (int)floorf(pa->bbox[0]);
        int y0 = (int)floorf(pa->bbox[1]);
        int x1 = (int)ceilf(pa->bbox[2]) + 1;
        int y1 = (int)ceilf(pa->bbox[3]) + 1;

        if (x0 > r->clip[0]) {
            r->clip[0] = x0;
        }
        if (y0 > r->clip[1]) {
            r->clip[1] = y0;
        }
        if (x1 < r->clip[2]) {
            r->clip[2] = x1;
        }
        if (y1 < r->clip[3]) {
            r->clip[3] = y1;
        }
    }
}

static void run_content(rctx *r, gstate *gs, const unsigned char *data,
                        size_t len, int depth)
{
    clex lx;
    tpool tp;
    gstate stack[64];
    int sp = 0;
    ctoken ops[32];
    int nops = 0;
    path_ctx pa;
    int want_clip = 0;
    int i;

    if (!data || len == 0 || depth > 16 || r->depth > 12) {
        return;
    }
    memset(&tp, 0, sizeof(tp));
    memset(&pa, 0, sizeof(pa));
    lx.d = data;
    lx.n = len;
    lx.pos = 0;
    lx.p = r->p;
    lx.tp = &tp;
    r->depth++;
    for (;;) {
        ctoken t;
        int rc = clex_token(&lx, &t, 0);

        if (rc == 0) {
            break;
        }
        if (rc < 0) {
            break;
        }
        if (t.type != CT_KW) {
            if (nops < 32) {
                ops[nops++] = t;
            } else {
                nops = 0;
            }
            continue;
        }
        if (strcmp(t.kw, "BI") == 0) {
            inline_image(r, gs, &lx);
            nops = 0;
            continue;
        }
        if (strcmp(t.kw, "q") == 0) {
            if (sp < 64) {
                stack[sp++] = *gs;
            }
        } else if (strcmp(t.kw, "Q") == 0) {
            if (sp > 0) {
                *gs = stack[--sp];
            }
        } else if (strcmp(t.kw, "cm") == 0 && nops >= 6) {
            mat M;
            float v[6];

            for (i = 0; i < 6; i++) {
                v[i] = tok_num(&ops[nops - 6 + i], i == 0 || i == 3 ? 1 : 0);
            }
            M = mat_from6(v);
            mat_to6(mat_apply(M, mat_from6(gs->ctm)), gs->ctm);
        } else if (strcmp(t.kw, "w") == 0 && nops >= 1) {
            gs->lw = tok_num(&ops[nops - 1], 1.0f);
            if (gs->lw < 0.01f) {
                gs->lw = 0.01f;
            }
        } else if (strcmp(t.kw, "gs") == 0 && nops >= 1) {
            char name[80];

            copy_tok_name(&ops[nops - 1], name, sizeof(name));
            apply_extgstate(r, gs, name);
        } else if (strcmp(t.kw, "g") == 0 && nops >= 1) {
            gs->fill_g = clampf(tok_num(&ops[nops - 1], 0), 0.0f, 1.0f);
        } else if (strcmp(t.kw, "G") == 0 && nops >= 1) {
            gs->stroke_g = clampf(tok_num(&ops[nops - 1], 0), 0.0f, 1.0f);
        } else if (strcmp(t.kw, "rg") == 0) {
            content_gray_rgb(&gs->fill_g, ops, nops);
            gs->fill_g = clampf(gs->fill_g, 0.0f, 1.0f);
        } else if (strcmp(t.kw, "RG") == 0) {
            content_gray_rgb(&gs->stroke_g, ops, nops);
            gs->stroke_g = clampf(gs->stroke_g, 0.0f, 1.0f);
        } else if (strcmp(t.kw, "k") == 0) {
            content_gray_cmyk(&gs->fill_g, ops, nops);
        } else if (strcmp(t.kw, "K") == 0) {
            content_gray_cmyk(&gs->stroke_g, ops, nops);
        } else if (strcmp(t.kw, "sc") == 0 || strcmp(t.kw, "scn") == 0) {
            content_set_color(r, gs, ops, nops, 0);
        } else if (strcmp(t.kw, "SC") == 0 || strcmp(t.kw, "SCN") == 0) {
            content_set_color(r, gs, ops, nops, 1);
        } else if (strcmp(t.kw, "m") == 0 && nops >= 2) {
            path_moveto(&pa, gs, tok_num(&ops[nops - 2], 0),
                        tok_num(&ops[nops - 1], 0));
        } else if (strcmp(t.kw, "l") == 0 && nops >= 2) {
            path_lineto(&pa, gs, tok_num(&ops[nops - 2], 0),
                        tok_num(&ops[nops - 1], 0));
        } else if (strcmp(t.kw, "c") == 0 && nops >= 6) {
            path_curve(&pa, gs, tok_num(&ops[nops - 6], 0),
                       tok_num(&ops[nops - 5], 0), tok_num(&ops[nops - 4], 0),
                       tok_num(&ops[nops - 3], 0), tok_num(&ops[nops - 2], 0),
                       tok_num(&ops[nops - 1], 0));
        } else if ((strcmp(t.kw, "v") == 0 || strcmp(t.kw, "y") == 0) &&
                   nops >= 4) {
            float ax;
            float ay;
            float bx;
            float by;

            path_devpoint(gs, tok_num(&ops[nops - 4], 0),
                          tok_num(&ops[nops - 3], 0), &ax, &ay);
            path_devpoint(gs, tok_num(&ops[nops - 2], 0),
                          tok_num(&ops[nops - 1], 0), &bx, &by);
            if (strcmp(t.kw, "v") == 0) {
                path_curve_dev(&pa, pa.cx, pa.cy, ax, ay, bx, by);
            } else {
                path_curve_dev(&pa, ax, ay, bx, by, bx, by);
            }
        } else if (strcmp(t.kw, "h") == 0) {
            path_closepath(&pa);
        } else if (strcmp(t.kw, "re") == 0 && nops >= 4) {
            path_rect(&pa, gs, tok_num(&ops[nops - 4], 0),
                      tok_num(&ops[nops - 3], 0), tok_num(&ops[nops - 2], 0),
                      tok_num(&ops[nops - 1], 0));
        } else if (strcmp(t.kw, "W") == 0 || strcmp(t.kw, "W*") == 0) {
            want_clip = 1;
        } else if (strcmp(t.kw, "f") == 0 || strcmp(t.kw, "F") == 0 ||
                   strcmp(t.kw, "f*") == 0) {
            path_fill(r, &pa, gs->fill_g, gs->fill_a);
            if (want_clip) {
                apply_pending_clip(r, &pa);
            }
            path_reset(&pa);
            want_clip = 0;
        } else if (strcmp(t.kw, "S") == 0 || strcmp(t.kw, "s") == 0) {
            if (strcmp(t.kw, "s") == 0) {
                path_closepath(&pa);
            }
            path_stroke(r, &pa, gs, gs->stroke_g, gs->stroke_a);
            if (want_clip) {
                apply_pending_clip(r, &pa);
            }
            path_reset(&pa);
            want_clip = 0;
        } else if (strcmp(t.kw, "B") == 0 || strcmp(t.kw, "B*") == 0 ||
                   strcmp(t.kw, "b") == 0 || strcmp(t.kw, "b*") == 0) {
            if (t.kw[0] == 'b') {
                path_closepath(&pa);
            }
            path_fill(r, &pa, gs->fill_g, gs->fill_a);
            path_stroke(r, &pa, gs, gs->stroke_g, gs->stroke_a);
            if (want_clip) {
                apply_pending_clip(r, &pa);
            }
            path_reset(&pa);
            want_clip = 0;
        } else if (strcmp(t.kw, "n") == 0) {
            if (want_clip) {
                apply_pending_clip(r, &pa);
            }
            path_reset(&pa);
            want_clip = 0;
        } else if (strcmp(t.kw, "BT") == 0) {
            float id[6] = {1, 0, 0, 1, 0, 0};

            memcpy(gs->tm, id, sizeof(id));
            memcpy(gs->tlm, id, sizeof(id));
        } else if (strcmp(t.kw, "Tf") == 0 && nops >= 2) {
            char name[80];
            float size = tok_num(&ops[nops - 1], 0);

            copy_tok_name(&ops[nops - 2], name, sizeof(name));
            gs->font = get_font(r->p, resource_get(r, gs, "Font", name));
            gs->font_size = size;
        } else if (strcmp(t.kw, "Tm") == 0 && nops >= 6) {
            for (i = 0; i < 6; i++) {
                float v = tok_num(&ops[nops - 6 + i], 0);

                gs->tm[i] = v;
                gs->tlm[i] = v;
            }
        } else if ((strcmp(t.kw, "Td") == 0 || strcmp(t.kw, "TD") == 0) &&
                   nops >= 2) {
            float tx = tok_num(&ops[nops - 2], 0);
            float ty = tok_num(&ops[nops - 1], 0);

            move_text_line(gs, tx, ty);
            if (strcmp(t.kw, "TD") == 0) {
                gs->tl = -ty;
            }
        } else if (strcmp(t.kw, "T*") == 0) {
            move_text_line(gs, 0, -gs->tl);
        } else if (strcmp(t.kw, "TL") == 0 && nops >= 1) {
            gs->tl = tok_num(&ops[nops - 1], 0);
        } else if (strcmp(t.kw, "Tc") == 0 && nops >= 1) {
            gs->tc = tok_num(&ops[nops - 1], 0);
        } else if (strcmp(t.kw, "Tw") == 0 && nops >= 1) {
            gs->tw = tok_num(&ops[nops - 1], 0);
        } else if (strcmp(t.kw, "Tz") == 0 && nops >= 1) {
            gs->th = tok_num(&ops[nops - 1], 100) / 100.0f;
            if (gs->th < 0.01f) {
                gs->th = 0.01f;
            }
        } else if (strcmp(t.kw, "Ts") == 0 && nops >= 1) {
            gs->rise = tok_num(&ops[nops - 1], 0);
        } else if (strcmp(t.kw, "Tr") == 0 && nops >= 1) {
            gs->tr = (int)tok_num(&ops[nops - 1], 0);
        } else if (strcmp(t.kw, "Tj") == 0 && nops >= 1) {
            if (ops[nops - 1].type == CT_STR) {
                show_text(r, gs, ops[nops - 1].s, ops[nops - 1].slen);
            }
        } else if (strcmp(t.kw, "'") == 0 && nops >= 1) {
            move_text_line(gs, 0, -gs->tl);
            if (ops[nops - 1].type == CT_STR) {
                show_text(r, gs, ops[nops - 1].s, ops[nops - 1].slen);
            }
        } else if (strcmp(t.kw, "\"") == 0 && nops >= 3) {
            gs->tw = tok_num(&ops[nops - 3], gs->tw);
            gs->tc = tok_num(&ops[nops - 2], gs->tc);
            move_text_line(gs, 0, -gs->tl);
            if (ops[nops - 1].type == CT_STR) {
                show_text(r, gs, ops[nops - 1].s, ops[nops - 1].slen);
            }
        } else if (strcmp(t.kw, "TJ") == 0 && nops >= 1) {
            ctoken *arr = &ops[nops - 1];

            if (arr->type == CT_ARR) {
                int k;

                for (k = 0; k < arr->n; k++) {
                    if (arr->arr[k].type == CT_STR) {
                        show_text(r, gs, arr->arr[k].s, arr->arr[k].slen);
                    } else if (arr->arr[k].type == CT_NUM) {
                        float tx = -arr->arr[k].num / 1000.0f *
                                   gs->font_size * gs->th;

                        gs->tm[4] += tx * gs->tm[0];
                        gs->tm[5] += tx * gs->tm[1];
                    }
                }
            }
        } else if (strcmp(t.kw, "Do") == 0 && nops >= 1) {
            char name[80];

            copy_tok_name(&ops[nops - 1], name, sizeof(name));
            {
                pdf_obj *xo = resource_get(r, gs, "XObject", name);

                if (xo && xo->is_stream) {
                    pdf_obj *st = dict_get_r(r->p, xo, "Subtype");

                    if (st && st->type == PT_NAME &&
                        strcmp(st->s, "Image") == 0) {
                        draw_image(r, gs, xo);
                    } else if (st && st->type == PT_NAME &&
                               strcmp(st->s, "Form") == 0) {
                        draw_form(r, gs, xo, depth);
                    }
                }
            }
        }
        nops = 0;
    }
    free(pa.e);
    free(pa.xs);
    tp_free(&tp);
    r->depth--;
}

/* ---- renderer entry ----------------------------------------------------- */

int lr_pdf_render_page(lr_pdf *p, int index, lr_canvas *c,
                       unsigned char paper, unsigned char ink, float scale,
                       float ox, float oy)
{
    pdf_page *pg;
    rctx r;
    gstate gs;
    int rot = 0;
    float bx0;
    float by0;
    float bx1;
    float by1;
    pdf_obj *contents;
    unsigned char *joined = NULL;
    size_t jlen = 0;

    if (!p || !c || !c->px || index < 0 || index >= p->npages || scale <= 0.0f) {
        return -1;
    }
    pg = &p->pages[index];
    c->paper = paper;
    c->ink = ink;
    lr_canvas_set_ink(c, ink);
    lr_canvas_clear(c, paper);
    memset(&r, 0, sizeof(r));
    r.p = p;
    r.cv = c;
    r.paper = paper;
    r.ink = ink;
    r.clip[0] = 0;
    r.clip[1] = 0;
    r.clip[2] = c->w;
    r.clip[3] = c->h;

    bx0 = pg->box[0];
    by0 = pg->box[1];
    bx1 = pg->box[2];
    by1 = pg->box[3];
    rot = pg->rotate;

    memset(&gs, 0, sizeof(gs));
    gs.fill_g = 0.0f;
    gs.stroke_g = 0.0f;
    gs.fill_a = 1.0f;
    gs.stroke_a = 1.0f;
    gs.lw = 1.0f;
    gs.th = 1.0f;
    gs.tm[0] = gs.tlm[0] = 1.0f;
    gs.tm[3] = gs.tlm[3] = 1.0f;
    gs.resources = pg->resources;

    if (rot == 90) {
        gs.ctm[0] = 0.0f;
        gs.ctm[1] = scale;
        gs.ctm[2] = scale;
        gs.ctm[3] = 0.0f;
        gs.ctm[4] = ox - by0 * scale;
        gs.ctm[5] = oy - bx0 * scale;
    } else if (rot == 180) {
        gs.ctm[0] = -scale;
        gs.ctm[1] = 0.0f;
        gs.ctm[2] = 0.0f;
        gs.ctm[3] = scale;
        gs.ctm[4] = ox + bx1 * scale;
        gs.ctm[5] = oy - by0 * scale;
    } else if (rot == 270) {
        gs.ctm[0] = 0.0f;
        gs.ctm[1] = -scale;
        gs.ctm[2] = -scale;
        gs.ctm[3] = 0.0f;
        gs.ctm[4] = ox + by1 * scale;
        gs.ctm[5] = oy + bx1 * scale;
    } else {
        gs.ctm[0] = scale;
        gs.ctm[1] = 0.0f;
        gs.ctm[2] = 0.0f;
        gs.ctm[3] = -scale;
        gs.ctm[4] = ox - bx0 * scale;
        gs.ctm[5] = oy + by1 * scale;
    }

    contents = dict_get_r(p, pg->dict, "Contents");
    if (contents && contents->is_stream) {
        const unsigned char *data;
        size_t len;
        int is_dct = 0;

        if (stream_decode(p, contents, &data, &len, &is_dct) == 0 && !is_dct) {
            run_content(&r, &gs, data, len, 0);
        }
    } else if (contents && contents->type == PT_ARRAY) {
        lr_buf b;
        int i;

        lr_buf_init(&b);
        for (i = 0; i < contents->n; i++) {
            pdf_obj *st = pdf_resolve(p, contents->items[i]);
            const unsigned char *data;
            size_t len;
            int is_dct = 0;

            if (st && st->is_stream &&
                stream_decode(p, st, &data, &len, &is_dct) == 0 && !is_dct) {
                lr_buf_add(&b, data, len);
                lr_buf_addc(&b, '\n');
            }
        }
        jlen = b.len;
        joined = (unsigned char *)lr_buf_take(&b);
        if (joined) {
            run_content(&r, &gs, joined, jlen, 0);
            free(joined);
            joined = NULL;
        }
    }
    if (r.failed) {
        return -1;
    }
    return 0;
}
