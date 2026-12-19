#include "ime.h"

#include <string.h>

#include "pinyin.h"
#include "text.h"
#include "touch.h"

/*
 * Screen layout (KPW3, 1072x1448):
 *   0..84      title
 *   104..464   text box (six lines of 40 px text)
 *   480..568   candidate bar (9 candidates + arrows)
 *   592..1424  four rows of keys
 */
#define IME_FONT_PX 40
#define IME_LINE_H 52
#define IME_BOX_Y 104
#define IME_BOX_H 360
#define IME_CAND_Y 480
#define IME_CAND_H 88
#define IME_CAND_PAGE 9
#define IME_CAND_MAX 96
#define IME_MAX_LINES 240

enum {
    IMEK_PINYIN = 0, /* letter: goes to the pinyin buffer or straight to text */
    IMEK_CHAR,       /* literal text (symbols, digits, punctuation) */
    IMEK_MODE,       /* 中 / 英 */
    IMEK_CASE,       /* English uppercase / lowercase */
    IMEK_SYM,        /* letters <-> symbols */
    IMEK_SPACE,
    IMEK_BACK,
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
    int offset; /* tenths, to centre rows shorter than ten cells */
} ime_row;

typedef struct {
    const char *p; /* UTF-8 bytes inside a pinyin table string (not NUL) */
    int n;
} cand_ch;

typedef struct {
    lr_screen *scr;
    const lr_theme *th;
    lr_font *f;
    int own_font;
    const char *title;
    lr_stop_fn stopped;
    char *buf;
    size_t cap;
    size_t len;
    char comp[32];
    int pinyin;
    int upper;
    int sym;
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

/* ---- keyboard layouts -------------------------------------------------- */

static const ime_key k_qwerty[] = {
    {"q", 10, IMEK_PINYIN}, {"w", 10, IMEK_PINYIN}, {"e", 10, IMEK_PINYIN},
    {"r", 10, IMEK_PINYIN}, {"t", 10, IMEK_PINYIN}, {"y", 10, IMEK_PINYIN},
    {"u", 10, IMEK_PINYIN}, {"i", 10, IMEK_PINYIN}, {"o", 10, IMEK_PINYIN},
    {"p", 10, IMEK_PINYIN}
};
static const ime_key k_letters2[] = {
    {"a", 10, IMEK_PINYIN}, {"s", 10, IMEK_PINYIN}, {"d", 10, IMEK_PINYIN},
    {"f", 10, IMEK_PINYIN}, {"g", 10, IMEK_PINYIN}, {"h", 10, IMEK_PINYIN},
    {"j", 10, IMEK_PINYIN}, {"k", 10, IMEK_PINYIN}, {"l", 10, IMEK_PINYIN},
    {"符", 10, IMEK_SYM}
};
static const ime_key k_letters3[] = {
    {"英", 10, IMEK_MODE}, {"z", 10, IMEK_PINYIN}, {"x", 10, IMEK_PINYIN},
    {"c", 10, IMEK_PINYIN}, {"v", 10, IMEK_PINYIN}, {"b", 10, IMEK_PINYIN},
    {"n", 10, IMEK_PINYIN}, {"m", 10, IMEK_PINYIN},
    {"大写", 10, IMEK_CASE}, {"退格", 10, IMEK_BACK}
};
static const ime_key k_digits[] = {
    {"1", 10, IMEK_CHAR}, {"2", 10, IMEK_CHAR}, {"3", 10, IMEK_CHAR},
    {"4", 10, IMEK_CHAR}, {"5", 10, IMEK_CHAR}, {"6", 10, IMEK_CHAR},
    {"7", 10, IMEK_CHAR}, {"8", 10, IMEK_CHAR}, {"9", 10, IMEK_CHAR},
    {"0", 10, IMEK_CHAR}
};
static const ime_key k_punct[] = {
    {"，", 10, IMEK_CHAR}, {"。", 10, IMEK_CHAR}, {"？", 10, IMEK_CHAR},
    {"！", 10, IMEK_CHAR}, {"：", 10, IMEK_CHAR}, {"；", 10, IMEK_CHAR},
    {"“", 10, IMEK_CHAR}, {"”", 10, IMEK_CHAR}, {"（", 10, IMEK_CHAR},
    {"）", 10, IMEK_CHAR}
};
static const ime_key k_symbols3[] = {
    {"abc", 15, IMEK_SYM}, {".", 10, IMEK_CHAR}, {"/", 10, IMEK_CHAR},
    {":", 10, IMEK_CHAR}, {"-", 10, IMEK_CHAR}, {"_", 10, IMEK_CHAR},
    {"@", 10, IMEK_CHAR}, {"#", 10, IMEK_CHAR}, {"退格", 15, IMEK_BACK}
};
static const ime_key k_bottom[] = {
    {"空格", 40, IMEK_SPACE}, {"清空", 20, IMEK_CLEAR},
    {"取消", 20, IMEK_CANCEL}, {"确定", 20, IMEK_OK}
};

static void ime_rows(const ime *im, ime_row rows[4])
{
    if (im->sym) {
        rows[0].keys = k_digits;
        rows[0].count = (int)(sizeof(k_digits) / sizeof(k_digits[0]));
        rows[0].offset = 0;
        rows[1].keys = k_punct;
        rows[1].count = (int)(sizeof(k_punct) / sizeof(k_punct[0]));
        rows[1].offset = 0;
        rows[2].keys = k_symbols3;
        rows[2].count = (int)(sizeof(k_symbols3) / sizeof(k_symbols3[0]));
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

    if (im->pinyin && !im->sym && im->comp[0]) {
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

/* Returns 1 for OK, -1 for cancel, 0 to keep editing. */
static int ime_key_action(ime *im, const ime_key *k)
{
    switch (k->code) {
    case IMEK_PINYIN:
        if (im->pinyin && !im->sym) {
            comp_add(im, (char)k->label[0]);
        } else if (im->upper) {
            char up = k->label[0];

            if (up >= 'a' && up <= 'z') {
                up = (char)(up - 'a' + 'A');
            }
            buf_append(im, &up, 1);
        } else {
            buf_append(im, k->label, strlen(k->label));
        }
        return 0;
    case IMEK_CHAR:
        buf_append(im, k->label, strlen(k->label));
        return 0;
    case IMEK_MODE:
        im->pinyin = !im->pinyin;
        comp_clear(im);
        return 0;
    case IMEK_CASE:
        im->upper = !im->upper;
        return 0;
    case IMEK_SYM:
        im->sym = !im->sym;
        comp_clear(im);
        return 0;
    case IMEK_SPACE:
        if (im->pinyin && !im->sym && im->comp[0]) {
            if (im->ncand > 0) {
                commit_candidate(im, 0);
            } else {
                buf_append(im, im->comp, strlen(im->comp));
                comp_clear(im);
            }
        } else {
            buf_append(im, " ", 1);
        }
        return 0;
    case IMEK_BACK:
        if (im->pinyin && !im->sym && im->comp[0]) {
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
        im->len = 0;
        im->buf[0] = '\0';
        comp_clear(im);
        return 0;
    case IMEK_CANCEL:
        return -1;
    case IMEK_OK:
    default:
        if (im->pinyin && !im->sym && im->comp[0]) {
            if (im->ncand > 0) {
                commit_candidate(im, 0);
            } else {
                buf_append(im, im->comp, strlen(im->comp));
                comp_clear(im);
            }
        }
        return 1;
    }
}

/* ---- geometry ---------------------------------------------------------- */

static int kb_top(const ime *im)
{
    (void)im;
    return IME_CAND_Y + IME_CAND_H + 24;
}

static int key_h(const ime *im)
{
    int avail = im->scr->fb.h - 24 - kb_top(im);
    int kh = (avail - 3 * 8) / 4;

    if (kh < 80) {
        kh = 80;
    }
    return kh;
}

static void key_rect(const ime *im, int row, int col, int units,
                     ime_rect *out)
{
    int W = im->scr->fb.w;
    int m = 20;
    int gap = 8;
    int cell = (W - 2 * m - 9 * gap) / 10;
    int pitch = cell + gap;

    out->x = m + (col * pitch) / 10;
    out->w = (units * pitch) / 10 - gap;
    out->y = kb_top(im) + row * (key_h(im) + gap);
    out->h = key_h(im);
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

/* ---- painting ---------------------------------------------------------- */

static void draw_frame(lr_canvas *c, int x, int y, int w, int h, int t,
                       unsigned char v)
{
    lr_canvas_fill_rect(c, x, y, w, t, v);
    lr_canvas_fill_rect(c, x, y + h - t, w, t, v);
    lr_canvas_fill_rect(c, x, y, t, h, v);
    lr_canvas_fill_rect(c, x + w - t, y, t, h, v);
}

static void paint_title(ime *im)
{
    lr_canvas *c = &im->scr->cv;
    ime_rect r;

    r.x = 20;
    r.y = 20;
    r.w = im->scr->fb.w - 40;
    r.h = 64;
    lr_canvas_set_ink(c, im->th->ink);
    lr_draw_fit(c, im->f, 24, box_base(im->f, &r), r.w - 40,
                im->title ? im->title : "");
}

static void paint_textbox(ime *im)
{
    lr_canvas *c = &im->scr->cv;
    lr_font *f = im->f;
    lr_theme *th;
    int W = im->scr->fb.w;
    char disp[2300];
    size_t dn = 0;
    size_t ls[IME_MAX_LINES];
    size_t le[IME_MAX_LINES];
    int nlines = 0;
    int x = 20;
    int pad = 16;
    int maxw;
    int line_step = IME_LINE_H;
    int max_lines;
    int i;
    int first;
    int base;
    const lr_theme *t = im->th;

    th = (lr_theme *)t;
    (void)th;

    if (im->len < sizeof(disp) - 80) {
        memcpy(disp + dn, im->buf, im->len);
        dn += im->len;
    } else {
        size_t take = sizeof(disp) - 80;

        while (take > 0 && ((unsigned char)im->buf[take] & 0xC0) == 0x80) {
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

    maxw = W - 2 * x - 2 * pad - 8;
    if (maxw < 80) {
        maxw = 80;
    }
    {
        size_t start = 0;
        size_t p = 0;
        int w = 0;

        while (p < dn) {
            size_t next = p;
            uint32_t cp;
            int adv;

            if (!lr_utf8_next(disp, dn, &next, &cp)) {
                break;
            }
            if (cp == '\n') {
                if (nlines < IME_MAX_LINES) {
                    ls[nlines] = start;
                    le[nlines] = p;
                    nlines++;
                }
                start = next;
                p = next;
                w = 0;
                continue;
            }
            adv = lr_font_advance(f, cp);
            if (w + adv > maxw && p > start) {
                if (nlines < IME_MAX_LINES) {
                    ls[nlines] = start;
                    le[nlines] = p;
                    nlines++;
                }
                start = p;
                w = 0;
            }
            w += adv;
            p = next;
        }
        if (nlines < IME_MAX_LINES) {
            ls[nlines] = start;
            le[nlines] = dn;
            nlines++;
        }
    }
    if (nlines == 0) {
        ls[0] = 0;
        le[0] = 0;
        nlines = 1;
    }

    lr_canvas_fill_rect(c, x, IME_BOX_Y, W - 2 * x, IME_BOX_H, im->th->panel);
    draw_frame(c, x, IME_BOX_Y, W - 2 * x, IME_BOX_H, 2, im->th->muted);

    max_lines = (IME_BOX_H - 2 * pad) / line_step;
    if (max_lines < 1) {
        max_lines = 1;
    }
    first = nlines > max_lines ? nlines - max_lines : 0;
    lr_canvas_set_ink(c, im->th->ink);
    for (i = first; i < nlines; i++) {
        int row = i - first;
        ime_rect rr;

        rr.x = x + pad;
        rr.y = IME_BOX_Y + pad + row * line_step;
        rr.w = W - 2 * x - 2 * pad;
        rr.h = line_step;
        base = box_base(f, &rr);
        lr_draw_run(c, f, rr.x, base, disp, ls[i], le[i], 0);
    }
}

static void paint_candidates(ime *im)
{
    lr_canvas *c = &im->scr->cv;
    lr_font *f = im->f;
    int W = im->scr->fb.w;
    int x = 20;
    int y = IME_CAND_Y;
    int h = IME_CAND_H;
    int aw = 64;
    int pages = (im->ncand + IME_CAND_PAGE - 1) / IME_CAND_PAGE;
    ime_rect bar;

    if (pages < 1) {
        pages = 1;
    }
    bar.x = x;
    bar.y = y;
    bar.w = W - 2 * x;
    bar.h = h;
    lr_canvas_fill_rect(c, x, y, bar.w, h, im->th->panel);
    draw_frame(c, x, y, bar.w, h, 2, im->th->muted);

    if (!(im->pinyin && !im->sym && im->comp[0])) {
        lr_canvas_set_ink(c, im->th->muted);
        lr_draw_fit_center(c, f, W / 2, box_base(f, &bar), bar.w - 40,
                           im->pinyin && !im->sym
                               ? "输入拼音，点选候选字"
                               : (im->sym ? "符号"
                                          : (im->upper ? "英文输入（大写）"
                                                       : "英文输入")));
        lr_canvas_set_ink(c, im->th->ink);
        return;
    }
    if (im->ncand == 0) {
        lr_canvas_set_ink(c, im->th->muted);
        lr_draw_fit_center(c, f, W / 2, box_base(f, &bar), bar.w - 40,
                           "无候选，空格输入字母");
        lr_canvas_set_ink(c, im->th->ink);
        return;
    }
    {
        int inner = bar.w - 2 * aw;
        int cw = inner / IME_CAND_PAGE;
        int i;
        int base = box_base(f, &bar);
        int cenv = x + aw;

        lr_canvas_fill_rect(c, x + aw, y + 8, 1, h - 16, im->th->muted);
        lr_canvas_fill_rect(c, x + bar.w - aw, y + 8, 1, h - 16,
                            im->th->muted);

        lr_canvas_set_ink(c, im->cand_page > 0 ? im->th->ink : im->th->muted);
        lr_draw_fit_center(c, f, x + aw / 2, base, aw - 8, "<");
        lr_canvas_set_ink(c, im->cand_page + 1 < pages ? im->th->ink
                                                       : im->th->muted);
        lr_draw_fit_center(c, f, x + bar.w - aw / 2, base, aw - 8, ">");
        lr_canvas_set_ink(c, im->th->ink);

        for (i = 0; i < IME_CAND_PAGE; i++) {
            int idx = im->cand_page * IME_CAND_PAGE + i;
            char tmp[8];
            int cx = cenv + i * cw + cw / 2;

            if (idx >= im->ncand) {
                break;
            }
            if (im->cands[idx].n >= (int)sizeof(tmp)) {
                continue;
            }
            memcpy(tmp, im->cands[idx].p, (size_t)im->cands[idx].n);
            tmp[im->cands[idx].n] = '\0';
            lr_draw_fit_center(c, f, cx, base, cw - 8, tmp);
        }
    }
}

static void paint_keys(ime *im)
{
    lr_canvas *c = &im->scr->cv;
    lr_font *f = im->f;
    ime_row rows[4];
    int r;
    int i;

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
            const char *label = k->label;
            char up[2] = {0, 0};
            ime_rect kr;
            unsigned char border = im->th->muted;

            if (k->code == IMEK_MODE) {
                label = im->pinyin ? "中" : "英";
            } else if (k->code == IMEK_CASE) {
                label = im->upper ? "小写" : "大写";
            } else if (k->code == IMEK_PINYIN && !im->pinyin && im->upper &&
                       k->label[0] >= 'a' && k->label[0] <= 'z') {
                up[0] = (char)(k->label[0] - 'a' + 'A');
                label = up;
            }
            key_rect(im, r, col, k->units, &kr);
            col += k->units;
            lr_canvas_set_ink(c, im->th->ink);
            lr_canvas_fill_rect(c, kr.x, kr.y, kr.w, kr.h, im->th->panel);
            if (k->code == IMEK_OK) {
                border = im->th->ink;
            }
            draw_frame(c, kr.x, kr.y, kr.w, kr.h, k->code == IMEK_OK ? 3 : 2,
                       border);
            lr_draw_fit_center(c, f, kr.x + kr.w / 2, box_base(f, &kr),
                               kr.w - 14, label);
        }
    }
}

static void ime_paint(ime *im, int full)
{
    const lr_theme *th = im->th;
    lr_canvas *c = &im->scr->cv;

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);
    paint_title(im);
    paint_textbox(im);
    paint_candidates(im);
    paint_keys(im);
    im->paints++;
    lr_screen_present(im->scr, full ? 1 : ((im->paints % 12) == 0));
}

/* ---- input ------------------------------------------------------------- */

/* Returns 1 = OK, -1 = cancel, 0 = keep editing. */
static int ime_tap(ime *im, const lr_touch_ev *ev)
{
    int W = im->scr->fb.w;
    int x = 20;
    int aw = 64;

    if (ev->y >= IME_CAND_Y && ev->y < IME_CAND_Y + IME_CAND_H &&
        im->pinyin && !im->sym && im->comp[0] && im->ncand > 0) {
        int pages = (im->ncand + IME_CAND_PAGE - 1) / IME_CAND_PAGE;
        int inner = (W - 2 * x) - 2 * aw;
        int cw = inner / IME_CAND_PAGE;

        if (ev->x >= x && ev->x < x + aw) {
            if (im->cand_page > 0) {
                im->cand_page--;
            }
            return 0;
        }
        if (ev->x >= W - x - aw && ev->x < W - x) {
            if (im->cand_page + 1 < pages) {
                im->cand_page++;
            }
            return 0;
        }
        if (ev->x >= x + aw && ev->x < W - x - aw) {
            int slot = (ev->x - (x + aw)) / cw;
            int idx = im->cand_page * IME_CAND_PAGE + slot;

            if (slot >= 0 && slot < IME_CAND_PAGE && idx < im->ncand) {
                commit_candidate(im, idx);
            }
        }
        return 0;
    }
    {
        ime_row rows[4];
        int r;

        ime_rows(im, rows);
        for (r = 0; r < 4; r++) {
            int col = rows[r].offset;
            int total = 0;
            int i;

            for (i = 0; i < rows[r].count; i++) {
                total += rows[r].keys[i].units;
            }
            if (total < 100) {
                col = (100 - total) / 2;
            }
            for (i = 0; i < rows[r].count; i++) {
                ime_rect kr;

                key_rect(im, r, col, rows[r].keys[i].units, &kr);
                col += rows[r].keys[i].units;
                if (rect_has(&kr, ev->x, ev->y)) {
                    return ime_key_action(im, &rows[r].keys[i]);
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
    im.pinyin = 1;
    im.upper = 0;
    im.sym = 0;
    im.f = lr_font_open(scr->font_path, IME_FONT_PX);
    if (im.f) {
        im.own_font = 1;
    } else {
        im.f = scr->font;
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
            result = 0;
            break;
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
    if (im.own_font) {
        lr_font_close(im.f);
    }
    free(im.buf);
    return result;
}
