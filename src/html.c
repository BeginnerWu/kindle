#include "html.h"

#include <ctype.h>

typedef struct {
    lr_buf out;
    int pending_space;
    uint32_t prev; /* last codepoint written; 0 right after a newline */
    int images;
} conv;

/* CJK punctuation behaves like a hanzi for spacing: a space between "中" and
 * "，" is never wanted, even when the HTML source has one. */
static int cjk_like(uint32_t cp)
{
    return lr_is_cjk(cp) || (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFF01 && cp <= 0xFF60) ||
           (cp >= 0x2010 && cp <= 0x2027) || cp == 0x00B7 ||
           cp == 0x2022 || cp == 0x203B;
}

static void put_nl(conv *c)
{
    if (c->out.len == 0) {
        return;
    }
    if (c->out.p[c->out.len - 1] != '\n') {
        lr_buf_addc(&c->out, '\n');
    }
    c->prev = 0;
    c->pending_space = 0;
}

static void put_cp(conv *c, uint32_t cp)
{
    char utf8[4];
    size_t k;

    if (cp == '\n') {
        put_nl(c);
        return;
    }
    if (cp == ' ' || cp == '\t') {
        c->pending_space = 1;
        return;
    }
    if (c->pending_space) {
        c->pending_space = 0;
        /* Drop the space only between two CJK-ish glyphs: source newlines
         * inside Chinese text must not become spaces, while "中文 English"
         * keeps its explicit one. */
        if (c->out.len > 0 && c->prev != 0 &&
            !(cjk_like(c->prev) && cjk_like(cp))) {
            lr_buf_addc(&c->out, ' ');
        }
    }
    k = lr_utf8_encode(cp, utf8);
    lr_buf_add(&c->out, utf8, k);
    c->prev = cp;
}

static int tag_is(const char *name, size_t n, const char *want)
{
    size_t i;

    if (strlen(want) != n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (tolower((unsigned char)name[i]) != want[i]) {
            return 0;
        }
    }
    return 1;
}

static int ci_eq(const char *a, const char *b, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return 0;
        }
    }
    return 1;
}

/* Replaces "&amp;" with "&": src attributes of comic servers are full of
 * query strings that the publisher escaped once too often. */
static void unescape_amp(char *s)
{
    char *dst = s;
    const char *p = s;

    while (*p) {
        if (strncmp(p, "&amp;", 5) == 0) {
            *dst++ = '&';
            p += 5;
        } else {
            *dst++ = *p++;
        }
    }
    *dst = '\0';
}

/* Copies the value of name="..." from the tag [start, end) (end is the '>'
 * itself). Unquoted values are accepted, and the scan never runs past the
 * tag, so a missing '>' cannot leak into the next paragraph. */
static int attr_value(const char *tag, size_t start, size_t end,
                      const char *name, char *out, size_t cap)
{
    size_t nlen = strlen(name);
    size_t i = start;
    size_t n = 0;

    if (cap == 0) {
        return -1;
    }
    out[0] = '\0';
    while (i < end) {
        size_t j;

        if (!isalnum((unsigned char)tag[i]) && tag[i] != '_' && tag[i] != '-') {
            i++;
            continue;
        }
        j = i;
        while (j < end && (isalnum((unsigned char)tag[j]) || tag[j] == '_' ||
                           tag[j] == '-' || tag[j] == ':')) {
            j++;
        }
        if (j - i == nlen && ci_eq(tag + i, name, nlen)) {
            size_t k = j;

            while (k < end && isspace((unsigned char)tag[k])) {
                k++;
            }
            if (k >= end || tag[k] != '=') {
                i = j;
                continue;
            }
            k++;
            while (k < end && isspace((unsigned char)tag[k])) {
                k++;
            }
            if (k < end && (tag[k] == '"' || tag[k] == '\'')) {
                char q = tag[k++];

                while (k < end && tag[k] != q && n + 1 < cap) {
                    out[n++] = tag[k++];
                }
            } else {
                while (k < end && !isspace((unsigned char)tag[k]) &&
                       n + 1 < cap) {
                    out[n++] = tag[k++];
                }
            }
            out[n] = '\0';
            return n > 0 ? 0 : -1;
        }
        i = j;
    }
    return -1;
}

static int is_block(const char *name, size_t n)
{
    static const char *const blocks[] = {
        "p",   "div", "br",   "li",   "ul",       "ol",   "tr",
        "h1",  "h2",  "h3",   "h4",   "h5",       "h6",   "table",
        "hr",  "blockquote", "section", "article", "header", "footer",
        "pre", "figure", "dt", "dd", "td", "th", "caption", NULL
    };
    int i;

    for (i = 0; blocks[i]; i++) {
        if (tag_is(name, n, blocks[i])) {
            return 1;
        }
    }
    return 0;
}

static void skip_element(const char *s, size_t len, size_t *i, const char *name)
{
    /* *i points just after the opening '>'. Move past the matching close tag
     * (the server never nests script inside script). */
    size_t p = *i;
    size_t nlen = strlen(name);

    while (p + 2 + nlen < len) {
        size_t q = p;

        if (s[q] == '<' && s[q + 1] == '/') {
            if (tag_is(s + q + 2, nlen, name)) {
                break;
            }
        }
        p++;
    }
    if (p + 2 + nlen < len) {
        while (p < len && s[p] != '>') {
            p++;
        }
        *i = p < len ? p + 1 : len;
    } else {
        *i = len;
    }
}

/* Like skip_element, but leaves *i untouched when the close tag is missing:
 * a fragment that opens <head> without closing it must not swallow the
 * chapter. */
static int skip_element_opt(const char *s, size_t len, size_t *i,
                            const char *name)
{
    size_t p = *i;
    size_t nlen = strlen(name);

    while (p + 3 + nlen <= len) {
        if (s[p] == '<' && s[p + 1] == '/' &&
            tag_is(s + p + 2, nlen, name)) {
            while (p < len && s[p] != '>') {
                p++;
            }
            *i = p < len ? p + 1 : len;
            return 1;
        }
        p++;
    }
    return 0;
}

static int named_entity(const char *s, size_t n, uint32_t *cp)
{
    static const struct {
        const char *name;
        uint32_t cp;
    } tab[] = {
        {"amp", '&'},     {"lt", '<'},      {"gt", '>'},    {"quot", '"'},
        {"apos", '\''},   {"nbsp", 0x20},   {"mdash", 0x2014},
        {"ndash", 0x2013}, {"hellip", 0x2026}, {"ldquo", 0x201C},
        {"rdquo", 0x201D}, {"lsquo", 0x2018}, {"rsquo", 0x2019},
        {"middot", 0x00B7}, {"copy", 0x00A9}, {"reg", 0x00AE},
        {"deg", 0x00B0},  {"times", 0x00D7}, {"divide", 0x00F7},
        {"bull", 0x2022}, {"ensp", 0x2002},  {"emsp", 0x2003},
        {"thinsp", 0x2009}, {"shy", 0x00AD}, {"laquo", 0x00AB},
        {"raquo", 0x00BB}, {"sect", 0x00A7}, {"para", 0x00B6},
        {NULL, 0}
    };
    int i;

    for (i = 0; tab[i].name; i++) {
        if (strlen(tab[i].name) == n &&
            strncmp(tab[i].name, s, n) == 0) {
            *cp = tab[i].cp;
            return 0;
        }
    }
    return -1;
}

/* Decodes the entity at *i (which points at '&') and advances. Returns -1
 * when it is not a known entity, leaving *i alone. */
static int entity_at(const char *s, size_t len, size_t *i, uint32_t *cp)
{
    size_t end = *i + 1;

    while (end < len && end - *i <= 12 && s[end] != ';') {
        end++;
    }
    if (end >= len || s[end] != ';') {
        return -1;
    }
    if (s[*i + 1] == '#') {
        uint32_t v = 0;
        size_t p = *i + 2;
        int hex = 0;

        if (p < end && (s[p] == 'x' || s[p] == 'X')) {
            hex = 1;
            p++;
        }
        if (p == end) {
            return -1;
        }
        for (; p < end; p++) {
            int d;

            if (hex) {
                if (s[p] >= '0' && s[p] <= '9') {
                    d = s[p] - '0';
                } else if (s[p] >= 'a' && s[p] <= 'f') {
                    d = s[p] - 'a' + 10;
                } else if (s[p] >= 'A' && s[p] <= 'F') {
                    d = s[p] - 'A' + 10;
                } else {
                    return -1;
                }
                v = v * 16 + (uint32_t)d;
            } else {
                if (s[p] < '0' || s[p] > '9') {
                    return -1;
                }
                v = v * 10 + (uint32_t)(s[p] - '0');
            }
            if (v > 0x10FFFF) {
                return -1;
            }
        }
        if (v == 0 || (v >= 0xD800 && v <= 0xDFFF)) {
            v = 0xFFFD;
        }
        *cp = v;
        *i = end + 1;
        return 0;
    }
    if (named_entity(s + *i + 1, end - *i - 1, cp) == 0) {
        *i = end + 1;
        return 0;
    }
    return -1;
}

static int starts_with(const char *s, size_t len, const char *lit)
{
    size_t n = strlen(lit);

    return len >= n && memcmp(s, lit, n) == 0;
}

char *lr_html_to_text(const char *src, size_t len, size_t *out_len)
{
    conv c;
    size_t i = 0;
    int html = 0;

    if (out_len) {
        *out_len = 0;
    }
    if (!src) {
        return NULL;
    }
    if (len == (size_t)-1) {
        len = strlen(src);
    }
    if (starts_with(src, len, "\xEF\xBB\xBF")) {
        src += 3;
        len -= 3;
    }
    while (i < len && isspace((unsigned char)src[i])) {
        i++;
    }
    html = i < len && src[i] == '<';
    i = 0;

    memset(&c, 0, sizeof(c));
    lr_buf_init(&c.out);

    while (i < len) {
        char ch = src[i];

        if (html && ch == '<') {
            size_t start = i;
            size_t p;
            const char *name;
            size_t nlen;
            int closing;

            if (starts_with(src + i, len - i, "<!--")) {
                size_t end = i + 4;

                while (end + 3 <= len &&
                       !(src[end] == '-' && src[end + 1] == '-' &&
                         src[end + 2] == '>')) {
                    end++;
                }
                i = end + 3 <= len ? end + 3 : len;
                continue;
            }
            /* A lone '<' (as in "a < b" or "<3") is text, not a tag. '!' and
             * '?' start doctypes and the xml declaration, which are skipped
             * by the generic tag scan below. */
            if (i + 1 >= len) {
                i++;
                put_cp(&c, '<');
                continue;
            }
            {
                unsigned char nb = (unsigned char)src[i + 1];

                if (!isalpha(nb) && nb != '/' && nb != '!' && nb != '?') {
                    i++;
                    put_cp(&c, '<');
                    continue;
                }
            }
            i++;
            closing = i < len && src[i] == '/';
            if (closing) {
                i++;
            }
            name = src + i;
            nlen = 0;
            while (i + nlen < len &&
                   (isalnum((unsigned char)name[nlen]) ||
                    name[nlen] == ':')) {
                nlen++;
            }
            /* Skip attributes, honouring quotes so a '>' inside one is not
             * mistaken for the end of the tag. lenient keeps unknown '<' as
             * text instead of eating the rest of the paragraph. */
            p = i + nlen;
            while (p < len && src[p] != '>') {
                if (src[p] == '"' || src[p] == '\'') {
                    char q = src[p++];

                    while (p < len && src[p] != q) {
                        p++;
                    }
                }
                p++;
            }
            if (p >= len) {
                /* Not a tag after all: keep the '<'. */
                i = start + 1;
                put_cp(&c, '<');
                continue;
            }
            i = p + 1;

            if (nlen == 0) {
                continue; /* "<>" or "< 3" style debris */
            }

            if (!closing && tag_is(name, nlen, "script")) {
                skip_element(src, len, &i, "script");
                continue;
            }
            if (!closing && tag_is(name, nlen, "style")) {
                skip_element(src, len, &i, "style");
                continue;
            }
            if (!closing && (tag_is(name, nlen, "head") ||
                             tag_is(name, nlen, "title"))) {
                const char *which = tag_is(name, nlen, "head") ? "head" : "title";

                (void)skip_element_opt(src, len, &i, which);
                continue;
            }
            if (!closing && (tag_is(name, nlen, "img") ||
                             tag_is(name, nlen, "image"))) {
                char img_src[LR_IMG_SRC];

                /* Lazy-loading publishers park the real path in data-src. */
                if (attr_value(src, start, i, "src", img_src,
                               sizeof(img_src)) != 0) {
                    (void)attr_value(src, start, i, "data-src", img_src,
                                     sizeof(img_src));
                }
                unescape_amp(img_src);
                c.images++;
                /* data: URIs are a whole image inside the tag; the reader
                 * cannot fetch them and they would blow up the layout, so
                 * they become a plain (invisible) gap. */
                if (img_src[0] && strncmp(img_src, "data:", 5) != 0) {
                    put_nl(&c);
                    lr_buf_addc(&c.out, LR_IMG_MARK);
                    lr_buf_adds(&c.out, img_src);
                    lr_buf_addc(&c.out, LR_IMG_END);
                    put_nl(&c);
                }
                continue;
            }
            if (tag_is(name, nlen, "br") || tag_is(name, nlen, "hr")) {
                put_nl(&c);
                continue;
            }
            if (is_block(name, nlen)) {
                put_nl(&c);
            }
            continue;
        }

        if (html && ch == '&') {
            uint32_t cp = 0;

            if (entity_at(src, len, &i, &cp) == 0) {
                put_cp(&c, cp);
            } else {
                i++;
                put_cp(&c, '&');
            }
            continue;
        }

        if (ch == '\r') {
            i++;
            continue;
        }
        if (ch == '\n') {
            /* In HTML a newline is just a space; in plain text (the server
             * returns that for txt books) it ends a paragraph. */
            if (html) {
                put_cp(&c, ' ');
            } else {
                put_nl(&c);
            }
            i++;
            continue;
        }
        if (ch == '\t' || ch == ' ') {
            put_cp(&c, ' '); /* collapses runs, decided at the next glyph */
            i++;
            continue;
        }

        {
            size_t at = i;
            uint32_t cp = 0;

            if (!lr_utf8_next(src, len, &i, &cp)) {
                break;
            }
            (void)at;
            if (cp == '\t' || cp == '\n' || cp == ' ') {
                put_cp(&c, ' ');
            } else {
                put_cp(&c, cp);
            }
        }
    }

    put_nl(&c);
    while (c.out.len > 0 &&
           (c.out.p[c.out.len - 1] == '\n' || c.out.p[c.out.len - 1] == ' ')) {
        c.out.len--;
    }

    if (c.images) {
        lr_log("html: kept %d image marker(s)", c.images);
    }
    if (c.out.len == 0) {
        lr_buf_free(&c.out);
        return NULL;
    }
    if (out_len) {
        *out_len = c.out.len;
    }
    return lr_buf_take(&c.out);
}
