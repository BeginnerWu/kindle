#include "ime.h"

#include <string.h>

#include "pinyin.h"
#include "text.h"
#include "touch.h"
#include "ui.h"

/*
 * Kindle-style on-screen keyboard.
 *
 * Layout follows the native Kindle search keyboard:
 *   - paper search page above with a rounded search field, clear X and cancel
 *   - suggestion strip attached to the top of the keyboard:
 *       < candidates > [expand]
 *   - flat, borderless key labels on a light keyboard sheet
 *   - row 1: q w e r t y u i o p
 *   - row 2: a s d f g h j k l :
 *   - row 3: shift  z x c v b n m  backspace
 *   - row 4: 123  globe  ，  [空格]  。  return
 *   - 123 switches to numbers/symbols and becomes ABC to return
 */
#define IME_FONT_PX 36
#define IME_SMALL_PX 26
#define IME_CAND_H 78
#define IME_CAND_PAGE 9
#define IME_CAND_MAX 96
#define IME_MAX_LINES 240

/* Light e-ink palette matching Kindle's native keyboard. */
#define IME_PAPER 249
#define IME_PANEL 242
#define IME_CAND_BG 228
#define IME_CELL_BG 208
#define IME_CARD 252
#define IME_EDGE 112
#define IME_TXT 20
#define IME_MUTED 96

enum {
    IMEL_PINYIN = 0,
    IMEL_LATIN
};

enum {
    IMEP_LETTERS = 0,
    IMEP_SYMBOLS
};

enum {
    IMEK_LETTER = 0, /* letter key: pinyin composition or literal Latin */
    IMEK_CHAR,       /* literal digit / symbol */
    IMEK_NUM,        /* 123 / ABC page switch */
    IMEK_LANG,       /* globe: pinyin <-> Latin */
    IMEK_SHIFT,      /* single-shot, then caps lock */
    IMEK_SPACE,
    IMEK_BACK,
    IMEK_COMMA,
    IMEK_PERIOD,
    IMEK_CLEAR,
    IMEK_CANCEL,
    IMEK_OK
};

typedef struct {
    const char *label;
    int units; /* tenths of a key cell; 10 = one cell */
    int code;
} ime_key;

typedef struct {
    const ime_key *keys;
    int count;
    int offset;
} ime_row;

typedef struct {
    const char *p;
    int n;
} cand_ch;

typedef struct {
    lr_screen *scr;
    const lr_theme *th;
    lr_font *f;
    lr_font *fs;
    int own_font;
    int own_fs;
    const char *title;
    lr_stop_fn stopped;
    char *buf;
    size_t cap;
    size_t len;
    char comp[32];
    int lang;
    int page;
    int shift; /* 0 = off, 1 = one-shot, 2 = caps lock */
    int cand_page;
    int paints;
    cand_ch cands[IME_CAND_MAX];
    int ncand;
} ime;

typedef struct {
    int x;
    int y;
    int w;
    int h;
} ime_rect;

typedef struct {
    int cand_y;
    int panel_y;
    int kb_top;
    int row_h;
    int row_gap;
    int kb_x;
    int kb_w;
} ime_geom;

/* ---- simple vector helpers --------------------------------------------- */

static void fill_rrect(lr_canvas *c, int x, int y, int w, int h, int r,
                       unsigned char v)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    if (r > w / 2) {
        r = w / 2;
    }
    if (r > h / 2) {
        r = h / 2;
    }
    if (r <= 0) {
        lr_canvas_fill_rect(c, x, y, w, h, v);
        return;
    }
    lr_canvas_fill_rect(c, x + r, y, w - 2 * r, h, v);
    lr_canvas_fill_rect(c, x, y + r, w, h - 2 * r, v);
    lr_canvas_fill_circle(c, x + r, y + r, r, v);
    lr_canvas_fill_circle(c, x + w - r, y + r, r, v);
    lr_canvas_fill_circle(c, x + r, y + h - r, r, v);
    lr_canvas_fill_circle(c, x + w - r, y + h - r, r, v);
}

static void draw_rrect(lr_canvas *c, int x, int y, int w, int h, int r,
                       int t, unsigned char fill, unsigned char border)
{
    fill_rrect(c, x, y, w, h, r, border);
    if (t > 0 && w > 2 * t && h > 2 * t) {
        int ir = r - t;

        if (ir < 0) {
            ir = 0;
        }
        fill_rrect(c, x + t, y + t, w - 2 * t, h - 2 * t, ir, fill);
    }
}

static void icon_line(lr_canvas *c, int x0, int y0, int x1, int y1,
                      unsigned char v)
{
    int dx = x1 - x0;
    int dy = y1 - y0;
    int adx = dx < 0 ? -dx : dx;
    int ady = dy < 0 ? -dy : dy;
    int steps = adx > ady ? adx : ady;
    int i;

    if (steps < 1) {
        lr_canvas_fill_rect(c, x0 - 1, y0 - 1, 3, 3, v);
        return;
    }
    for (i = 0; i <= steps; i++) {
        int x = x0 + dx * i / steps;
        int y = y0 + dy * i / steps;

        lr_canvas_fill_rect(c, x - 1, y - 1, 3, 3, v);
    }
}

static void draw_search_icon(lr_canvas *c, int cx, int cy, unsigned char v,
                             unsigned char bg)
{
    lr_canvas_fill_circle(c, cx - 2, cy - 2, 13, v);
    lr_canvas_fill_circle(c, cx - 2, cy - 2, 10, bg);
    icon_line(c, cx + 7, cy + 7, cx + 16, cy + 16, v);
}

static void draw_close_icon(lr_canvas *c, int cx, int cy, unsigned char v)
{
    icon_line(c, cx - 12, cy - 12, cx + 12, cy + 12, v);
    icon_line(c, cx + 12, cy - 12, cx - 12, cy + 12, v);
}

static void draw_chevron(lr_canvas *c, int cx, int cy, int left,
                         unsigned char v)
{
    int s = left ? 1 : -1;

    icon_line(c, cx + 6 * s, cy - 14, cx - 6 * s, cy, v);
    icon_line(c, cx - 6 * s, cy, cx + 6 * s, cy + 14, v);
}

static void draw_globe_icon(lr_canvas *c, int cx, int cy, unsigned char v,
                            unsigned char bg)
{
    lr_canvas_fill_circle(c, cx, cy, 17, v);
    lr_canvas_fill_circle(c, cx, cy, 14, bg);
    lr_canvas_fill_rect(c, cx - 14, cy - 1, 29, 2, v);
    lr_canvas_fill_rect(c, cx - 1, cy - 14, 2, 29, v);
    icon_line(c, cx, cy - 14, cx - 8, cy - 6, v);
    icon_line(c, cx, cy - 14, cx + 8, cy - 6, v);
    icon_line(c, cx, cy + 14, cx - 8, cy + 6, v);
    icon_line(c, cx, cy + 14, cx + 8, cy + 6, v);
}

static void draw_shift_icon(lr_canvas *c, int cx, int cy, unsigned char v,
                            int state)
{
    if (state == 0) {
        icon_line(c, cx, cy - 22, cx - 21, cy - 2, v);
        icon_line(c, cx, cy - 22, cx + 21, cy - 2, v);
        icon_line(c, cx - 21, cy - 2, cx - 8, cy - 2, v);
        icon_line(c, cx + 21, cy - 2, cx + 8, cy - 2, v);
        icon_line(c, cx - 8, cy - 2, cx - 8, cy + 18, v);
        icon_line(c, cx + 8, cy - 2, cx + 8, cy + 18, v);
        icon_line(c, cx - 8, cy + 18, cx + 8, cy + 18, v);
    } else {
        int i;

        for (i = 0; i < 20; i++) {
            int half = i + 1;

            if (half > 20) {
                half = 20;
            }
            lr_canvas_fill_rect(c, cx - half, cy - 22 + i, half * 2 + 1, 1,
                                v);
        }
        lr_canvas_fill_rect(c, cx - 8, cy - 4, 17, 23, v);
        if (state == 2) {
            lr_canvas_fill_rect(c, cx - 17, cy + 27, 35, 4, v);
        }
    }
}

static void draw_backspace_icon(lr_canvas *c, int cx, int cy,
                                unsigned char v)
{
    icon_line(c, cx - 27, cy, cx - 11, cy - 18, v);
    icon_line(c, cx - 11, cy - 18, cx + 27, cy - 18, v);
    icon_line(c, cx + 27, cy - 18, cx + 27, cy + 18, v);
    icon_line(c, cx + 27, cy + 18, cx - 11, cy + 18, v);
    icon_line(c, cx - 11, cy + 18, cx - 27, cy, v);
    icon_line(c, cx - 2, cy - 8, cx + 16, cy + 8, v);
    icon_line(c, cx + 16, cy - 8, cx - 2, cy + 8, v);
}

static void draw_return_icon(lr_canvas *c, int cx, int cy, unsigned char v)
{
    icon_line(c, cx + 14, cy - 16, cx + 14, cy + 8, v);
    icon_line(c, cx + 14, cy + 8, cx - 15, cy + 8, v);
    icon_line(c, cx - 15, cy + 8, cx - 5, cy - 2, v);
    icon_line(c, cx - 15, cy + 8, cx - 5, cy + 18, v);
}

static void draw_expand_icon(lr_canvas *c, int cx, int cy, unsigned char v)
{
    static const int dx[4] = {-1, 1, -1, 1};
    static const int dy[4] = {-1, -1, 1, 1};
    int i;

    for (i = 0; i < 4; i++) {
        int x0 = cx + dx[i] * 7;
        int y0 = cy + dy[i] * 7;
        int x1 = cx + dx[i] * 18;
        int y1 = cy + dy[i] * 18;

        icon_line(c, x0, y0, x1, y1, v);
        icon_line(c, x1, y1, x1 - dx[i] * 7, y1, v);
        icon_line(c, x1, y1, x1, y1 - dy[i] * 7, v);
    }
}

/* ---- keyboard layouts -------------------------------------------------- */

static const ime_key k_qwerty[] = {
    {"q", 10, IMEK_LETTER}, {"w", 10, IMEK_LETTER}, {"e", 10, IMEK_LETTER},
    {"r", 10, IMEK_LETTER}, {"t", 10, IMEK_LETTER}, {"y", 10, IMEK_LETTER},
    {"u", 10, IMEK_LETTER}, {"i", 10, IMEK_LETTER}, {"o", 10, IMEK_LETTER},
    {"p", 10, IMEK_LETTER}
};
static const ime_key k_letters2[] = {
    {"a", 10, IMEK_LETTER}, {"s", 10, IMEK_LETTER}, {"d", 10, IMEK_LETTER},
    {"f", 10, IMEK_LETTER}, {"g", 10, IMEK_LETTER}, {"h", 10, IMEK_LETTER},
    {"j", 10, IMEK_LETTER}, {"k", 10, IMEK_LETTER}, {"l", 10, IMEK_LETTER},
    {":", 10, IMEK_CHAR}
};
static const ime_key k_letters3[] = {
    {"", 15, IMEK_SHIFT}, {"z", 10, IMEK_LETTER}, {"x", 10, IMEK_LETTER},
    {"c", 10, IMEK_LETTER}, {"v", 10, IMEK_LETTER}, {"b", 10, IMEK_LETTER},
    {"n", 10, IMEK_LETTER}, {"m", 10, IMEK_LETTER},
    {"", 15, IMEK_BACK}
};
static const ime_key k_digits[] = {
    {"1", 10, IMEK_CHAR}, {"2", 10, IMEK_CHAR}, {"3", 10, IMEK_CHAR},
    {"4", 10, IMEK_CHAR}, {"5", 10, IMEK_CHAR}, {"6", 10, IMEK_CHAR},
    {"7", 10, IMEK_CHAR}, {"8", 10, IMEK_CHAR}, {"9", 10, IMEK_CHAR},
    {"0", 10, IMEK_CHAR}
};
static const ime_key k_sym1[] = {
    {"-", 10, IMEK_CHAR}, {"_", 10, IMEK_CHAR}, {"=", 10, IMEK_CHAR},
    {"+", 10, IMEK_CHAR}, {"/", 10, IMEK_CHAR}, {"\\", 10, IMEK_CHAR},
    {":", 10, IMEK_CHAR}, {";", 10, IMEK_CHAR}, {"@", 10, IMEK_CHAR},
    {"#", 10, IMEK_CHAR}
};
static const ime_key k_sym2[] = {
    {".", 10, IMEK_CHAR}, {",", 10, IMEK_CHAR}, {"?", 10, IMEK_CHAR},
    {"!", 10, IMEK_CHAR}, {"'", 10, IMEK_CHAR}, {"\"", 10, IMEK_CHAR},
    {"(", 10, IMEK_CHAR}, {")", 10, IMEK_CHAR}, {"", 20, IMEK_BACK}
};
static const ime_key k_bottom[] = {
    {"", 14, IMEK_NUM}, {"", 12, IMEK_LANG}, {"", 10, IMEK_COMMA},
    {"空格", 28, IMEK_SPACE}, {"", 10, IMEK_PERIOD}, {"", 26, IMEK_OK}
};

static void ime_rows(const ime *im, ime_row rows[4])
{
    if (im->page == IMEP_SYMBOLS) {
        rows[0].keys = k_digits;
        rows[0].count = (int)(sizeof(k_digits) / sizeof(k_digits[0]));
        rows[0].offset = 0;
        rows[1].keys = k_sym1;
        rows[1].count = (int)(sizeof(k_sym1) / sizeof(k_sym1[0]));
        rows[1].offset = 0;
        rows[2].keys = k_sym2;
        rows[2].count = (int)(sizeof(k_sym2) / sizeof(k_sym2[0]));
        rows[2].offset = 0;
    } else {
        rows[0].keys = k_qwerty;
        rows[0].count = (int)(sizeof(k_qwerty) / sizeof(k_qwerty[0]));
        rows[0].offset = 0;
        rows[1].keys = k_letters2;
        rows[1].count = (int)(sizeof(k_letters2) / sizeof(k_letters2[0]));
        rows[1].offset = 0;
        rows[2].keys = k_letters3;
        rows[2].count = (int)(sizeof(k_letters3) / sizeof(k_letters3[0]));
        rows[2].offset = 0;
    }
    rows[3].keys = k_bottom;
    rows[3].count = (int)(sizeof(k_bottom) / sizeof(k_bottom[0]));
    rows[3].offset = 0;
}

/* ---- pinyin candidates ------------------------------------------------- */

static int syllable_at_least(const char *s)
{
    int lo = 0;
    int hi = lr_pinyin_count();

    while (lo < hi) {
        int mid = (lo + hi) / 2;
        const char *sy = lr_pinyin_syllable(mid);

        if (strcmp(sy, s) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static int add_cands(cand_ch *out, int n, int max, const char *s)
{
    while (*s && n < max) {
        int step = 1;
        unsigned char b = (unsigned char)*s;
        int k;
        int dup = 0;

        if ((b & 0xE0) == 0xC0) {
            step = 2;
        } else if ((b & 0xF0) == 0xE0) {
            step = 3;
        } else if ((b & 0xF8) == 0xF0) {
            step = 4;
        }
        for (k = 0; k < n; k++) {
            if (out[k].n == step && memcmp(out[k].p, s, (size_t)step) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            out[n].p = s;
            out[n].n = step;
            n++;
        }
        s += step;
    }
    return n;
}

static int collect_candidates(const char *comp, cand_ch *out, int max)
{
    size_t clen = strlen(comp);
    int lo = syllable_at_least(comp);
    int n = 0;
    int i;
    const char *sy;

    if (lo >= lr_pinyin_count()) {
        return 0;
    }
    sy = lr_pinyin_syllable(lo);
    if (strcmp(sy, comp) == 0) {
        return add_cands(out, 0, max, lr_pinyin_chars(lo));
    }
    for (i = lo; i < lr_pinyin_count() && n < max; i++) {
        sy = lr_pinyin_syllable(i);
        if (strncmp(sy, comp, clen) != 0) {
            break;
        }
        n = add_cands(out, n, max, lr_pinyin_chars(i));
    }
    return n;
}

static void refresh_cands(ime *im)
{
    int pages;

    if (im->lang == IMEL_PINYIN && im->page == IMEP_LETTERS &&
        im->comp[0]) {
        im->ncand = collect_candidates(im->comp, im->cands, IME_CAND_MAX);
    } else {
        im->ncand = 0;
    }
    pages = (im->ncand + IME_CAND_PAGE - 1) / IME_CAND_PAGE;
    if (pages < 1) {
        pages = 1;
    }
    if (im->cand_page >= pages) {
        im->cand_page = pages - 1;
    }
    if (im->cand_page < 0) {
        im->cand_page = 0;
    }
}

/* ---- editing ----------------------------------------------------------- */

static void buf_append(ime *im, const char *s, size_t n)
{
    if (!s || n == 0) {
        return;
    }
    if (im->len + n + 1 > im->cap) {
        return;
    }
    memcpy(im->buf + im->len, s, n);
    im->len += n;
    im->buf[im->len] = '\0';
}

static void buf_pop(ime *im)
{
    size_t i;

    if (im->len == 0) {
        return;
    }
    i = im->len - 1;
    while (i > 0 && ((unsigned char)im->buf[i] & 0xC0) == 0x80) {
        i--;
    }
    im->len = i;
    im->buf[i] = '\0';
}

static void comp_add(ime *im, char ch)
{
    size_t n = strlen(im->comp);

    if (n + 1 < sizeof(im->comp)) {
        im->comp[n] = ch;
        im->comp[n + 1] = '\0';
        im->cand_page = 0;
        refresh_cands(im);
    }
}

static void comp_clear(ime *im)
{
    im->comp[0] = '\0';
    im->cand_page = 0;
    refresh_cands(im);
}

static void commit_candidate(ime *im, int idx)
{
    if (idx < 0 || idx >= im->ncand) {
        return;
    }
    buf_append(im, im->cands[idx].p, (size_t)im->cands[idx].n);
    comp_clear(im);
}

static void commit_composition(ime *im)
{
    if (!im->comp[0]) {
        return;
    }
    if (im->lang == IMEL_PINYIN && im->page == IMEP_LETTERS &&
        im->ncand > 0) {
        commit_candidate(im, 0);
    } else {
        buf_append(im, im->comp, strlen(im->comp));
        comp_clear(im);
    }
}

static void clear_text(ime *im)
{
    im->len = 0;
    im->buf[0] = '\0';
    comp_clear(im);
}

/* Returns 1 for OK, -1 for cancel, 0 to keep editing. */
static int ime_key_action(ime *im, const ime_key *k)
{
    switch (k->code) {
    case IMEK_LETTER:
        if (im->lang == IMEL_PINYIN && im->page == IMEP_LETTERS) {
            comp_add(im, (char)k->label[0]);
        } else if (im->lang == IMEL_LATIN) {
            char ch = (char)k->label[0];

            if (im->shift) {
                if (ch >= 'a' && ch <= 'z') {
                    ch = (char)(ch - 'a' + 'A');
                }
                if (im->shift == 1) {
                    im->shift = 0;
                }
            }
            buf_append(im, &ch, 1);
        }
        return 0;
    case IMEK_CHAR:
        commit_composition(im);
        buf_append(im, k->label, strlen(k->label));
        return 0;
    case IMEK_COMMA:
        commit_composition(im);
        buf_append(im, im->lang == IMEL_PINYIN ? "，" : ",",
                   im->lang == IMEL_PINYIN ? strlen("，") : 1);
        return 0;
    case IMEK_PERIOD:
        commit_composition(im);
        buf_append(im, im->lang == IMEL_PINYIN ? "。" : ".",
                   im->lang == IMEL_PINYIN ? strlen("。") : 1);
        return 0;
    case IMEK_NUM:
        if (im->page == IMEP_LETTERS) {
            commit_composition(im);
            im->page = IMEP_SYMBOLS;
        } else {
            im->page = IMEP_LETTERS;
        }
        refresh_cands(im);
        return 0;
    case IMEK_LANG:
        commit_composition(im);
        im->lang = im->lang == IMEL_PINYIN ? IMEL_LATIN : IMEL_PINYIN;
        im->shift = 0;
        im->cand_page = 0;
        refresh_cands(im);
        return 0;
    case IMEK_SHIFT:
        if (im->lang == IMEL_PINYIN) {
            commit_composition(im);
            im->lang = IMEL_LATIN;
            im->shift = 1;
        } else {
            im->shift = (im->shift + 1) % 3;
        }
        return 0;
    case IMEK_SPACE:
        if (im->lang == IMEL_PINYIN && im->page == IMEP_LETTERS &&
            im->comp[0]) {
            commit_composition(im);
        } else {
            buf_append(im, " ", 1);
        }
        return 0;
    case IMEK_BACK:
        if (im->lang == IMEL_PINYIN && im->page == IMEP_LETTERS &&
            im->comp[0]) {
            size_t n = strlen(im->comp);

            if (n > 0) {
                im->comp[n - 1] = '\0';
            }
            im->cand_page = 0;
            refresh_cands(im);
        } else {
            buf_pop(im);
        }
        return 0;
    case IMEK_CLEAR:
        clear_text(im);
        return 0;
    case IMEK_CANCEL:
        return -1;
    case IMEK_OK:
    default:
        commit_composition(im);
        return 1;
    }
}

/* ---- geometry ---------------------------------------------------------- */

static void ime_layout(const ime *im, ime_geom *g)
{
    int W = im->scr->fb.w;
    int H = im->scr->fb.h;
    int kh = H * 70 / 1000;
    int rowgap = 6;
    int kb_h;

    if (kh < 80) {
        kh = 80;
    }
    if (kh > 108) {
        kh = 108;
    }
    kb_h = 4 * kh + 3 * rowgap;
    g->row_h = kh;
    g->row_gap = rowgap;
    g->kb_top = H - 16 - kb_h;
    g->panel_y = g->kb_top - 14;
    g->cand_y = g->panel_y - IME_CAND_H;
    g->kb_x = 20;
    g->kb_w = W - 40;
}

static void key_rect(const ime *im, const ime_geom *g, int row, int col,
                     int units, ime_rect *out)
{
    int gap = 8;
    int cell = (g->kb_w - 9 * gap) / 10;
    int pitch = cell + gap;

    (void)im;
    out->x = g->kb_x + (col * pitch) / 10;
    out->w = (units * pitch) / 10 - gap;
    out->y = g->kb_top + row * (g->row_h + g->row_gap);
    out->h = g->row_h;
}

static int rect_has(const ime_rect *r, int x, int y)
{
    return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

static int box_base(lr_font *f, const ime_rect *r)
{
    int asc = lr_font_ascent(f);
    int desc = lr_font_descent(f);

    return r->y + (r->h - asc - desc) / 2 + asc;
}

static void cancel_rect(ime_rect *r)
{
    r->x = 16;
    r->y = 8;
    r->w = 132;
    r->h = 62;
}

static void pill_rect(int W, ime_rect *r)
{
    r->x = 56;
    r->y = 88;
    r->w = W - 168;
    r->h = 74;
}

static void close_rect(int W, ime_rect *r)
{
    r->x = W - 112;
    r->y = 94;
    r->w = 76;
    r->h = 62;
}

/* ---- painting ---------------------------------------------------------- */

static void paint_title(ime *im)
{
    lr_canvas *c = &im->scr->cv;
    ime_rect cr;

    cancel_rect(&cr);
    lr_canvas_set_ink(c, IME_MUTED);
    lr_draw_fit_center(c, im->fs, cr.x + cr.w / 2, box_base(im->fs, &cr),
                       cr.w - 10, "取消");
}

static void paint_input(ime *im)
{
    lr_canvas *c = &im->scr->cv;
    lr_font *f = im->f;
    int W = im->scr->fb.w;
    ime_rect pr;
    ime_rect xr;
    char disp[2300];
    size_t dn = 0;
    int tx;
    int maxw;
    int base;
    int has_text = im->len > 0 || im->comp[0];
    int i;

    pill_rect(W, &pr);
    close_rect(W, &xr);
    draw_rrect(c, pr.x, pr.y, pr.w, pr.h, pr.h / 2, 2, IME_CARD, IME_EDGE);
    draw_search_icon(c, pr.x + 38, pr.y + pr.h / 2, IME_MUTED, IME_CARD);

    tx = pr.x + 74;
    maxw = pr.x + pr.w - tx - 18;
    base = box_base(f, &pr);
    if (!has_text) {
        lr_canvas_set_ink(c, IME_MUTED);
        lr_draw_fit(c, f, tx, base, maxw, im->title ? im->title : "");
    } else {
        if (im->len < sizeof(disp) - 80) {
            memcpy(disp + dn, im->buf, im->len);
            dn += im->len;
        } else {
            size_t take = sizeof(disp) - 80;

            while (take > 0 &&
                   ((unsigned char)im->buf[take] & 0xC0) == 0x80) {
                take--;
            }
            memcpy(disp + dn, im->buf, take);
            dn += take;
        }
        if (im->comp[0]) {
            size_t n = strlen(im->comp);

            memcpy(disp + dn, im->comp, n);
            dn += n;
        }
        disp[dn++] = '|';
        for (i = 0; i < (int)dn; i++) {
            if (disp[i] == '\n' || disp[i] == '\r' || disp[i] == '\t') {
                disp[i] = ' ';
            }
        }
        {
            int total = lr_measure(f, disp, 0, dn);
            size_t start = 0;

            while (total > maxw && start < dn) {
                size_t next = start;
                uint32_t cp;

                if (!lr_utf8_next(disp, dn, &next, &cp)) {
                    break;
                }
                total -= lr_font_advance(f, cp);
                start = next;
            }
            lr_canvas_set_ink(c, IME_TXT);
            lr_draw_run(c, f, tx, base, disp, start, dn, 0);
        }
    }
    draw_close_icon(c, xr.x + xr.w / 2, xr.y + xr.h / 2,
                    has_text ? IME_TXT : IME_MUTED);
}

static void paint_candidates(ime *im, const ime_geom *g)
{
    lr_canvas *c = &im->scr->cv;
    lr_font *f = im->f;
    int W = im->scr->fb.w;
    int y = g->cand_y;
    int h = IME_CAND_H;
    int aw = 64;
    int ew = 72;
    int pages = (im->ncand + IME_CAND_PAGE - 1) / IME_CAND_PAGE;
    ime_rect bar;

    if (pages < 1) {
        pages = 1;
    }
    lr_canvas_fill_rect(c, 0, y, W, h, IME_CAND_BG);
    lr_canvas_fill_rect(c, 0, y, aw, h, IME_CELL_BG);
    lr_canvas_fill_rect(c, W - aw - ew, y, aw + ew, h, IME_CELL_BG);
    lr_canvas_fill_rect(c, 0, y, W, 2, IME_EDGE);
    lr_canvas_fill_rect(c, aw, y, 2, h, IME_EDGE);
    lr_canvas_fill_rect(c, W - aw - ew, y, 2, h, IME_EDGE);
    lr_canvas_fill_rect(c, W - ew, y, 2, h, IME_EDGE);

    draw_chevron(c, aw / 2, y + h / 2, 1,
                 im->cand_page > 0 ? IME_TXT : IME_MUTED);
    draw_chevron(c, W - ew - aw / 2, y + h / 2, 0,
                 im->cand_page + 1 < pages ? IME_TXT : IME_MUTED);
    draw_expand_icon(c, W - ew / 2, y + h / 2, IME_TXT);

    bar.x = aw;
    bar.y = y;
    bar.w = W - 2 * aw - ew;
    bar.h = h;
    if (im->ncand <= 0) {
        return;
    }
    {
        int cw = bar.w / IME_CAND_PAGE;
        int i;
        int base = box_base(f, &bar);

        lr_canvas_set_ink(c, IME_TXT);
        for (i = 0; i < IME_CAND_PAGE; i++) {
            int idx = im->cand_page * IME_CAND_PAGE + i;
            char tmp[8];

            if (idx >= im->ncand) {
                break;
            }
            if (im->cands[idx].n >= (int)sizeof(tmp)) {
                continue;
            }
            memcpy(tmp, im->cands[idx].p, (size_t)im->cands[idx].n);
            tmp[im->cands[idx].n] = '\0';
            lr_draw_fit_center(c, f, bar.x + i * cw + cw / 2, base, cw - 8,
                               tmp);
        }
    }
}

static void paint_keys(ime *im, const ime_geom *g)
{
    lr_canvas *c = &im->scr->cv;
    lr_font *f = im->f;
    int W = im->scr->fb.w;
    int H = im->scr->fb.h;
    ime_row rows[4];
    int r;
    int i;

    lr_canvas_fill_rect(c, 0, g->panel_y, W, H - g->panel_y, IME_PANEL);
    lr_canvas_fill_rect(c, 0, g->panel_y, W, 2, IME_EDGE);

    ime_rows(im, rows);
    for (r = 0; r < 4; r++) {
        int col = rows[r].offset;
        int total = 0;

        for (i = 0; i < rows[r].count; i++) {
            total += rows[r].keys[i].units;
        }
        if (total < 100) {
            col = (100 - total) / 2;
        }
        for (i = 0; i < rows[r].count; i++) {
            const ime_key *k = &rows[r].keys[i];
            ime_rect kr;
            const char *label = k->label;
            char up[2] = {0, 0};
            int cx;
            int cy;

            key_rect(im, g, r, col, k->units, &kr);
            col += k->units;
            cx = kr.x + kr.w / 2;
            cy = kr.y + kr.h / 2;
            lr_canvas_set_ink(c, IME_TXT);
            switch (k->code) {
            case IMEK_NUM:
                lr_draw_fit_center(c, f, cx, box_base(f, &kr), kr.w - 12,
                                   im->page == IMEP_SYMBOLS ? "ABC" : "123");
                break;
            case IMEK_LANG:
                draw_globe_icon(c, cx, cy, IME_TXT, IME_PANEL);
                break;
            case IMEK_COMMA:
                lr_draw_fit_center(c, f, cx, box_base(f, &kr), kr.w - 12,
                                   im->lang == IMEL_PINYIN ? "，" : ",");
                break;
            case IMEK_PERIOD:
                lr_draw_fit_center(c, f, cx, box_base(f, &kr), kr.w - 12,
                                   im->lang == IMEL_PINYIN ? "。" : ".");
                break;
            case IMEK_SPACE:
                draw_rrect(c, kr.x + 7, kr.y + 18, kr.w - 14, kr.h - 36, 10,
                           2, IME_CARD, IME_EDGE);
                lr_canvas_set_ink(c, IME_MUTED);
                lr_draw_fit_center(c, im->fs, cx,
                                   box_base(im->fs, &kr), kr.w - 32, "空格");
                break;
            case IMEK_SHIFT:
                draw_shift_icon(c, cx, cy, IME_TXT,
                                im->lang == IMEL_LATIN ? im->shift : 0);
                break;
            case IMEK_BACK:
                draw_backspace_icon(c, cx, cy, IME_TXT);
                break;
            case IMEK_OK:
                draw_return_icon(c, cx, cy, IME_TXT);
                break;
            default:
                if (k->code == IMEK_LETTER && im->lang == IMEL_LATIN &&
                    im->shift != 0) {
                    up[0] = (char)(k->label[0] - 'a' + 'A');
                    label = up;
                }
                lr_draw_fit_center(c, f, cx, box_base(f, &kr), kr.w - 12,
                                   label);
                break;
            }
        }
    }
}

static void ime_paint(ime *im, int full)
{
    lr_canvas *c = &im->scr->cv;
    ime_geom g;

    ime_layout(im, &g);
    lr_canvas_set_ink(c, IME_TXT);
    lr_canvas_clear(c, IME_PAPER);
    paint_title(im);
    paint_input(im);
    paint_candidates(im, &g);
    paint_keys(im, &g);
    im->paints++;
    lr_screen_present(im->scr, full ? 1 : ((im->paints % 12) == 0));
}

/* ---- input ------------------------------------------------------------- */

/* Returns 1 = OK, -1 = cancel, 0 = keep editing. */
static int ime_tap(ime *im, const lr_touch_ev *ev)
{
    int W = im->scr->fb.w;
    ime_geom g;
    ime_rect r;

    ime_layout(im, &g);

    cancel_rect(&r);
    if (rect_has(&r, ev->x, ev->y)) {
        return -1;
    }
    close_rect(W, &r);
    if (rect_has(&r, ev->x, ev->y)) {
        clear_text(im);
        return 0;
    }
    if (ev->y >= g.cand_y && ev->y < g.cand_y + IME_CAND_H) {
        int aw = 64;
        int ew = 72;
        int cw = (W - 2 * aw - ew) / IME_CAND_PAGE;
        int pages = (im->ncand + IME_CAND_PAGE - 1) / IME_CAND_PAGE;

        if (pages < 1) {
            pages = 1;
        }
        if (ev->x >= 0 && ev->x < aw) {
            if (im->cand_page > 0) {
                im->cand_page--;
            }
            return 0;
        }
        if (ev->x >= W - ew - aw && ev->x < W - ew) {
            if (im->cand_page + 1 < pages) {
                im->cand_page++;
            }
            return 0;
        }
        if (ev->x >= W - ew) {
            return 0; /* expand button: reserved like the native strip */
        }
        if (im->ncand > 0 && ev->x >= aw && ev->x < W - ew - aw) {
            int slot = (ev->x - aw) / cw;
            int idx = im->cand_page * IME_CAND_PAGE + slot;

            if (slot >= 0 && slot < IME_CAND_PAGE && idx < im->ncand) {
                commit_candidate(im, idx);
            }
        }
        return 0;
    }
    {
        ime_row rows[4];
        int rrow;

        ime_rows(im, rows);
        for (rrow = 0; rrow < 4; rrow++) {
            int col = rows[rrow].offset;
            int total = 0;
            int i;

            for (i = 0; i < rows[rrow].count; i++) {
                total += rows[rrow].keys[i].units;
            }
            if (total < 100) {
                col = (100 - total) / 2;
            }
            for (i = 0; i < rows[rrow].count; i++) {
                ime_rect kr;

                key_rect(im, &g, rrow, col, rows[rrow].keys[i].units, &kr);
                col += rows[rrow].keys[i].units;
                if (rect_has(&kr, ev->x, ev->y)) {
                    return ime_key_action(im, &rows[rrow].keys[i]);
                }
            }
        }
    }
    return 0;
}

int lr_ime_edit(lr_screen *scr, const lr_theme *th, const char *title,
                const char *initial, char *out, size_t cap, lr_stop_fn stopped)
{
    ime im;
    int result = 0;

    if (!scr || cap == 0 || !out) {
        return 0;
    }
    memset(&im, 0, sizeof(im));
    im.scr = scr;
    im.th = th;
    im.title = title;
    im.stopped = stopped;
    im.cap = cap;
    if (im.cap > 2048) {
        im.cap = 2048;
    }
    if (im.cap < 2) {
        im.cap = 2;
    }
    im.buf = lr_xmalloc(im.cap);
    im.buf[0] = '\0';
    if (initial && initial[0]) {
        size_t n = strlen(initial);

        if (n >= im.cap) {
            n = im.cap - 1;
            while (n > 0 && ((unsigned char)initial[n] & 0xC0) == 0x80) {
                n--;
            }
        }
        memcpy(im.buf, initial, n);
        im.buf[n] = '\0';
        im.len = n;
    }
    im.lang = IMEL_PINYIN;
    im.page = IMEP_LETTERS;
    im.shift = 0;
    im.f = lr_font_open(scr->font_path, IME_FONT_PX);
    if (im.f) {
        im.own_font = 1;
    } else {
        im.f = scr->font;
    }
    im.fs = lr_font_open(scr->font_path, IME_SMALL_PX);
    if (im.fs) {
        im.own_fs = 1;
    } else {
        im.fs = im.f;
    }
    refresh_cands(&im);

    ime_paint(&im, 1);
    for (;;) {
        lr_touch_ev ev;
        int got;
        int action;

        if (im.stopped && im.stopped()) {
            result = -1;
            break;
        }
        got = lr_touch_wait(&scr->touch, 500, &ev);
        if (got < 0) {
            result = -1;
            break;
        }
        if (!got) {
            continue;
        }
        if (ev.kind == LR_GESTURE_LONG) {
            continue;
        }
        if (ev.kind != LR_GESTURE_TAP) {
            continue;
        }
        action = ime_tap(&im, &ev);
        if (action == 1) {
            result = 1;
            break;
        }
        if (action == -1) {
            result = 0;
            break;
        }
        ime_paint(&im, 0);
    }

    if (result == 1) {
        snprintf(out, cap, "%s", im.buf);
    }
    if (im.own_fs) {
        lr_font_close(im.fs);
    }
    if (im.own_font) {
        lr_font_close(im.f);
    }
    free(im.buf);
    return result;
}
