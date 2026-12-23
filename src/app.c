/*
 * app.c — shelf → reader (at the saved page) → table of contents.
 *
 * The Kindle has no keyboard, so the server, user and password live in
 * config.ini; this file never asks for them. Everything is driven by taps:
 * a tap on a row opens it, a horizontal swipe pages a list, a long press goes
 * one level up (or exits from the shelf), and the shelf header's 刷新 button
 * reloads the shelf (and reconnects while offline).
 */

#include "app.h"

#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "cache.h"
#include "download.h"
#include "hw.h"
#include "image.h"
#include "ime.h"
#include "login.h"
#include "offline.h"
#include "pdfview.h"
#include "power.h"
#include "quickpanel.h"
#include "reader.h"
#include "screen.h"
#include "theme.h"
#include "touch.h"

#define APP_COVERS 16

typedef struct {
    int x;
    int y;
    int w;
    int h;
} app_rect;

typedef struct {
    int top;
    int ftop;
    int rows;
    int cols;
    int row_h;
    int cw;
    int ch;
    int cell_w;
    int cell_h;
    int gap;
} shelf_geom;

/* One decoded cover thumbnail. Slots are recycled round-robin; a book whose
 * cover failed keeps loaded = -1 so the shelf does not ask again on every
 * repaint (a missing cover is not worth a network round trip per page). */
typedef struct {
    int book_id;
    lr_image img;
    int loaded; /* 0 free, 1 decoded, -1 failed */
} cover_slot;

typedef struct {
    lr_config *cfg;
    lr_screen scr;
    lr_font *shelf_font; /* smaller face for shelf titles (2-line wrap) */
    int shelf_px;
    lr_font *small_font;       /* secondary text on app pages */
    int small_px;
    lr_font *shelf_small_font; /* author/progress under shelf titles */
    int shelf_small_px;
    lr_net net;
    lr_book *books;
    int nbooks;
    int shelf_page;
    int offline; /* working from the on-disk cache; no server round trip */
    lr_folder *folders;
    int nfolders;
    int folder_sel; /* -1 = all books, otherwise a bookshelf folder id */
    cover_slot covers[APP_COVERS];
    int cover_next;
    char err[320];

    /* P2: shelf management and cover-wall layout. */
    int cover_wall;
    int manage_page;
    unsigned char *shelf_sel; /* one flag per shelf book while managing */
    int shelf_sel_cap;
    int shelf_dirty;          /* 1 = membership/folders changed (reload);
                               * 2 = progress refreshed in place (resort) */
    int skip_login_once;      /* fresh login token from the login screen */

    /* P2: library (personal and public) screen state. */
    int lib_mode; /* 0 = personal, 1 = public */
    lr_repo_folder *repo_folders;
    int nrepo_folders;
    int repo_folder; /* 0 = root */
    lr_public_entry *pub_libs;
    int npub_libs;
    char pub_lib[LR_FOLDER_NAME]; /* "" = public library list */
    char pub_path[LR_REPO_PATH];
    lr_book *lib_books;
    int nlib_books;
    int lib_total;
    lr_public_entry *lib_folders;
    int nlib_folders;
    char lib_search[160];
    int lib_sort; /* index into sort_modes[] */
    int lib_page;
} app;

static int open_book_screen(app *a, lr_book *book);
static int library_screen(app *a);
static int manage_screen(app *a);
static int shelf_folders_screen(app *a);
static int reload_shelf_quiet(app *a);
static int connect_server(app *a, int attempts);
static int app_download_one_ui(app *a, int book_id);
static int app_cache_book_run(app *a, int book_id, const char *title,
                              const char *author, const char *cover,
                              int format_hint, char *msg, size_t cap);
static int app_offline_screen(app *a);
static int app_qp_offline(void *ctx);
static int open_pdf_book(app *a, lr_book *book, lr_toc *toc, lr_progress *prog);

static volatile sig_atomic_t g_quit;
static volatile sig_atomic_t g_restart;

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

static void install_signals(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
}

static long long app_now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
}

/* Rows are laid out between the header and the bottom margin. `bottom_top`
 * may be NULL when the caller only needs the row count. */
static void list_geometry(app *a, int row_h, int *body_top, int *rows,
                          int *bottom_top)
{
    int gap = a->scr.line_h / 3;
    int top;
    int ftop;
    int n;

    top = a->cfg->margin_v + a->scr.line_h + gap;
    ftop = a->scr.fb.h - a->cfg->margin_v;
    if (ftop < top + row_h) {
        ftop = top + row_h;
    }
    n = (ftop - top) / row_h;
    if (n < 1) {
        n = 1;
    }
    *body_top = top;
    *rows = n;
    if (bottom_top) {
        *bottom_top = ftop;
    }
}

/* Shelf sizes live in ui.c so the reader header can match the shelf
 * subtitle exactly. */
static int shelf_px_for(int font_px)
{
    return lr_shelf_px_for(font_px);
}

static int small_px_for(int font_px)
{
    int px = font_px * 3 / 5;

    if (px < 20) {
        px = 20;
    }
    if (px > 36) {
        px = 36;
    }
    return px;
}

static int shelf_small_px_for(int shelf_px)
{
    return lr_shelf_small_px_for(shelf_px);
}

static lr_font *shelf_font_of(const app *a)
{
    return a->shelf_font ? a->shelf_font : a->scr.font;
}

static lr_font *small_font_of(const app *a)
{
    return a->small_font ? a->small_font : a->scr.font;
}

static lr_font *shelf_small_font_of(const app *a)
{
    return a->shelf_small_font ? a->shelf_small_font : shelf_font_of(a);
}

/* The reader can change the face and reading size while a book is open;
 * reopen the shelf's smaller faces so the lists keep matching config.ini. */
static void refresh_shelf_font(app *a)
{
    int px = shelf_px_for(a->cfg->font_size);
    int sm = small_px_for(a->cfg->font_size);
    int ssm = shelf_small_px_for(px);
    lr_font *nf = lr_font_open(a->scr.font_path, px);
    lr_font *nsmall = lr_font_open(a->scr.font_path, sm);
    lr_font *nssmall = lr_font_open(a->scr.font_path, ssm);

    if (nf) {
        lr_font_close(a->shelf_font);
        a->shelf_font = nf;
        a->shelf_px = px;
    } else {
        lr_log("app: shelf font at %d px failed; keeping previous", px);
    }
    if (nsmall) {
        lr_font_close(a->small_font);
        a->small_font = nsmall;
        a->small_px = sm;
    }
    if (nssmall) {
        lr_font_close(a->shelf_small_font);
        a->shelf_small_font = nssmall;
        a->shelf_small_px = ssm;
    }
}

static int shelf_small_line_h(const app *a)
{
    lr_font *f = shelf_small_font_of(a);
    int px = a->shelf_small_font
                 ? a->shelf_small_px
                 : (a->shelf_font ? a->shelf_px : a->scr.font_px);
    int lh = lr_font_ascent(f) + lr_font_descent(f) + px / 3;

    return lh < px ? px : lh;
}

static int shelf_line_h(const app *a)
{
    lr_font *f = shelf_font_of(a);
    int px = a->shelf_font ? a->shelf_px : a->scr.font_px;
    int lh = lr_font_ascent(f) + lr_font_descent(f) + px / 3;

    return lh < px ? px : lh;
}

/* End byte offset of the next wrapped line starting at `start`. Always makes
 * progress by at least one UTF-8 character. */
static size_t shelf_line_end(lr_font *f, int maxw, const char *s, size_t len,
                             size_t start)
{
    size_t i = start;
    int w = 0;

    while (i < len) {
        size_t next = i;
        uint32_t cp;
        int adv;

        if (!lr_utf8_next(s, len, &next, &cp)) {
            break;
        }
        adv = lr_font_advance(f, cp);
        if (i > start && w + adv > maxw) {
            break;
        }
        w += adv;
        i = next;
    }
    return i > start ? i : len;
}

static int shelf_title_lines(lr_font *f, int maxw, const char *s,
                             int max_lines)
{
    size_t len = strlen(s);
    size_t pos = 0;
    int lines = 0;

    while (pos < len && lines < max_lines) {
        pos = shelf_line_end(f, maxw, s, len, pos);
        lines++;
    }
    return lines > 0 ? lines : 1;
}

/* Draws a title wrapped to at most `max_lines`; the final line gets an
 * ellipsis when the text still does not fit. `top` is the top of the first
 * line box. */
static void shelf_draw_title(lr_canvas *c, lr_font *f, int x, int cx,
                             int centered, int top, int step, int maxw,
                             const char *s, int max_lines)
{
    size_t len = strlen(s);
    size_t pos = 0;
    int asc = lr_font_ascent(f);
    int desc = lr_font_descent(f);
    int line = 0;

    while (pos < len && line < max_lines) {
        size_t end = shelf_line_end(f, maxw, s, len, pos);
        int base = top + line * step + (step - asc - desc) / 2 + asc;

        if (line == max_lines - 1 && end < len) {
            if (centered) {
                lr_draw_fit_center(c, f, cx, base, maxw, s + pos);
            } else {
                lr_draw_fit(c, f, x, base, maxw, s + pos);
            }
        } else if (centered) {
            int w = lr_measure(f, s, pos, end);

            lr_draw_run(c, f, cx - w / 2, base, s, pos, end, 0);
        } else {
            lr_draw_run(c, f, x, base, s, pos, end, 0);
        }
        pos = end;
        line++;
    }
}

/* Thumbnails scale with the reading font so a large-face shelf does not look
 * like a list of stamps; 3:4 is close to the 144x200 covers the server makes. */
static void shelf_cover_size(const app *a, int *w, int *h)
{
    int ch = a->scr.line_h * 9 / 4;

    if (ch < 120) {
        ch = 120;
    }
    if (ch > 240) {
        ch = 240;
    }
    *h = ch;
    *w = ch * 3 / 4;
}

static int shelf_row_h(const app *a)
{
    int cw;
    int ch;
    int sh = shelf_line_h(a);
    int slh = shelf_small_line_h(a);
    /* Up to 2 title lines plus smaller author and progress lines. */
    int text_h = 2 * sh + 2 * slh + slh / 2;

    shelf_cover_size(a, &cw, &ch);
    (void)cw;
    return ch + a->scr.line_h / 2 > text_h ? ch + a->scr.line_h / 2
                                           : text_h;
}

/* The folder filter keeps original book indices, so opening a row still picks
 * the right lr_book. folder_sel < 0 shows everything. */
static int book_visible(const app *a, int i)
{
    if (a->folder_sel < 0) {
        return 1;
    }
    return a->books[i].bookshelf_folder_id == a->folder_sel;
}

static int shelf_count(const app *a)
{
    int i;
    int n = 0;

    for (i = 0; i < a->nbooks; i++) {
        if (book_visible(a, i)) {
            n++;
        }
    }
    return n;
}

static int shelf_index_at(const app *a, int k)
{
    int i;
    int n = 0;

    for (i = 0; i < a->nbooks; i++) {
        if (!book_visible(a, i)) {
            continue;
        }
        if (n == k) {
            return i;
        }
        n++;
    }
    return -1;
}

/* Shelf order: most recently read first. A book never read has last_read 0
 * and therefore sorts after every read book. The original index breaks ties so
 * repeated sorts keep an unread/equal group in its existing order, and the
 * selection flags travel with their books. */
typedef struct {
    lr_book book;
    unsigned char sel;
    int ord;
} shelf_sort_item;

static int shelf_sort_cmp(const void *pa, const void *pb)
{
    const shelf_sort_item *a = pa;
    const shelf_sort_item *b = pb;

    if (a->book.last_read > b->book.last_read) {
        return -1;
    }
    if (a->book.last_read < b->book.last_read) {
        return 1;
    }
    if (a->ord < b->ord) {
        return -1;
    }
    if (a->ord > b->ord) {
        return 1;
    }
    return 0;
}

static void sort_shelf(app *a)
{
    shelf_sort_item *items;
    int n;
    int i;

    if (!a || !a->books || a->nbooks <= 1) {
        return;
    }
    n = a->nbooks;
    items = lr_xmalloc((size_t)n * sizeof(*items));
    for (i = 0; i < n; i++) {
        items[i].book = a->books[i];
        items[i].sel = (a->shelf_sel && i < a->shelf_sel_cap)
                           ? a->shelf_sel[i]
                           : 0;
        items[i].ord = i;
    }
    qsort(items, (size_t)n, sizeof(*items), shelf_sort_cmp);
    for (i = 0; i < n; i++) {
        a->books[i] = items[i].book;
        if (a->shelf_sel && i < a->shelf_sel_cap) {
            a->shelf_sel[i] = items[i].sel;
        }
    }
    free(items);
}

static const char *shelf_title(const app *a, char *buf, size_t cap)
{
    int i;

    if (a->folder_sel >= 0) {
        for (i = 0; i < a->nfolders; i++) {
            if (a->folders[i].id == a->folder_sel) {
                snprintf(buf, cap, "书架 · %s", a->folders[i].name);
                return buf;
            }
        }
    }
    snprintf(buf, cap, "%s", a->offline ? "书架（离线）" : "书架");
    return buf;
}

static int next_folder(const app *a, int cur)
{
    int i;

    if (a->nfolders <= 0) {
        return -1;
    }
    for (i = 0; i < a->nfolders; i++) {
        if (a->folders[i].id == cur) {
            return i + 1 < a->nfolders ? a->folders[i + 1].id : -1;
        }
    }
    return a->folders[0].id;
}

static int toc_row_h(const app *a)
{
    return a->scr.line_h + a->scr.line_h / 3;
}

/* Waits for a tap: 1 retry (timeouts retry too: a Kindle often starts the
 * app before Wi-Fi is up). Long press no longer means give up. */
static int wait_retry(app *a, int seconds)
{
    lr_touch_ev ev;
    int got;

    if (!a->scr.touch_open) {
        lr_screen_wait_touch(&a->scr, seconds * 1000);
        return 1;
    }
    got = lr_touch_wait(&a->scr.touch, seconds * 1000, &ev);
    (void)ev;
    (void)got;
    return 1;
}

/* ---- shared widgets (P2) ---------------------------------------------- */

static int app_stopped(void)
{
    return g_quit != 0;
}

static int app_button_w(lr_font *f, const char *label)
{
    return lr_measure(f, label, 0, strlen(label)) + 28;
}

static void app_draw_button(app *a, const app_rect *r, const char *label,
                            int primary)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &a->scr.cv;
    lr_font *f = a->scr.font;
    int asc = lr_font_ascent(f);
    int desc = lr_font_descent(f);
    int base = r->y + (r->h - asc - desc) / 2 + asc;

    lr_canvas_fill_rect(c, r->x, r->y, r->w, r->h, th->panel);
    lr_canvas_hline(c, r->x, r->y, r->w, primary ? 3 : 2, th->muted);
    lr_canvas_hline(c, r->x, r->y + r->h - (primary ? 3 : 2), r->w,
                    primary ? 3 : 2, th->muted);
    lr_canvas_fill_rect(c, r->x, r->y, primary ? 3 : 2, r->h, th->muted);
    lr_canvas_fill_rect(c, r->x + r->w - (primary ? 3 : 2), r->y,
                        primary ? 3 : 2, r->h, th->muted);
    lr_canvas_set_ink(c, th->ink);
    lr_draw_fit_center(c, f, r->x + r->w / 2, base, r->w - 12, label);
}

static int app_rect_has(const app_rect *r, int x, int y)
{
    return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

/* The per-row "more" control: three black dots in place of the old boxed
 * "选项" label. The caller keeps the same hit rectangle, so tapping the dots
 * opens the same menu as before. */
static void app_draw_more_dots(app *a, const app_rect *r)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &a->scr.cv;
    int cx = r->x + r->w / 2;
    int cy = r->y + r->h / 2;
    int radius = a->scr.line_h / 16;
    int pitch;

    if (radius < 2) {
        radius = 2;
    }
    pitch = radius * 4;
    lr_canvas_fill_circle(c, cx - pitch, cy, radius, th->ink);
    lr_canvas_fill_circle(c, cx, cy, radius, th->ink);
    lr_canvas_fill_circle(c, cx + pitch, cy, radius, th->ink);
}

/* Places labels[0] leftmost .. labels[n-1] rightmost, right-aligned. */
static void app_buttons_right(lr_font *f, int right, int y, int h,
                              const char *const *labels, int n,
                              app_rect *out)
{
    int gap = 12;
    int total = 0;
    int i;
    int x;

    for (i = 0; i < n; i++) {
        total += app_button_w(f, labels[i]);
    }
    total += gap * (n - 1 > 0 ? n - 1 : 0);
    x = right - total;
    for (i = 0; i < n; i++) {
        int w = app_button_w(f, labels[i]);

        out[i].x = x;
        out[i].y = y;
        out[i].w = w;
        out[i].h = h;
        x += w + gap;
    }
}

/* Places labels[0..n-1] from left with natural widths. */
static void app_buttons_left(lr_font *f, int left, int y, int h,
                             const char *const *labels, int n,
                             app_rect *out)
{
    int gap = 12;
    int i;
    int x = left;

    for (i = 0; i < n; i++) {
        int w = app_button_w(f, labels[i]);

        out[i].x = x;
        out[i].y = y;
        out[i].w = w;
        out[i].h = h;
        x += w + gap;
    }
}

/* Splits [left, right] into n equal buttons. */
static void app_buttons_row(int left, int right, int y, int h, int n,
                            app_rect *out)
{
    int gap = 12;
    int i;
    int w = (right - left - gap * (n - 1)) / n;

    for (i = 0; i < n; i++) {
        out[i].x = left + i * (w + gap);
        out[i].y = y;
        out[i].w = w;
        out[i].h = h;
    }
}

/* A short full-screen message that goes away on a tap or after a moment. */
static void app_flash(app *a, const char *l1, const char *l2)
{
    lr_screen_message(&a->scr, l1, l2);
    lr_screen_wait_touch(&a->scr, 1800);
}

static int app_refresh_every(const app *a)
{
    return a && a->cfg ? a->cfg->full_refresh_every : 8;
}

static int prompt_text(app *a, const char *title, const char *initial,
                       char *out, size_t cap)
{
    return lr_ime_edit(&a->scr, lr_theme_get(a->cfg->theme), title, initial,
                       out, cap, app_stopped);
}

static void trim_copy(char *dst, size_t cap, const char *src)
{
    const char *s = src ? src : "";
    const char *e;
    size_t n;

    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
        s++;
    }
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' ||
                     e[-1] == '\r')) {
        e--;
    }
    n = (size_t)(e - s);
    if (n >= cap) {
        n = cap ? cap - 1 : 0;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    if (cap) {
        memcpy(dst, s, n);
        dst[n] = '\0';
    }
}

/* A full-screen list of big choices. Tapping one returns its index; a long
 * press returns -1. Swipes up/down page long lists (more folder names than
 * fit on the screen). */
static int choice_menu(app *a, const char *title,
                       const char *const *labels, int n)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_font *f = a->scr.font;
    int mh = a->cfg->margin_h;
    int width = a->scr.fb.w - 2 * mh;
    int asc = lr_font_ascent(f);
    int btn_h = a->scr.line_h + a->scr.line_h / 4;
    int gap = a->scr.line_h / 6;
    int top = a->cfg->margin_v + a->scr.line_h + a->scr.line_h / 3;
    int ftop = a->scr.fb.h - a->cfg->margin_v;
    int per;
    int pages;
    int page = 0;
    int updates = 0;
    int first = 1;

    if (n <= 0) {
        return -1;
    }
    per = (ftop - top) / (btn_h + gap);
    if (per < 1) {
        per = 1;
    }
    pages = (n + per - 1) / per;
    for (;;) {
        lr_canvas *c = &a->scr.cv;
        char pbuf[48];
        int i;

        lr_canvas_set_ink(c, th->ink);
        lr_canvas_clear(c, th->paper);
        snprintf(pbuf, sizeof(pbuf), "%d / %d", page + 1, pages);
        lr_draw_fit(c, f, mh, a->cfg->margin_v + asc,
                    width - lr_measure(f, pbuf, 0, strlen(pbuf)) - 24,
                    title);
        lr_draw_text_right(c, f, a->scr.fb.w - mh,
                           a->cfg->margin_v + asc, pbuf);
        lr_canvas_hline(c, mh, top - gap - 4, width, 1, th->muted);
        for (i = 0; i < per; i++) {
            int idx = page * per + i;
            app_rect r;
            char num[160];

            if (idx >= n) {
                break;
            }
            r.x = mh;
            r.y = top + i * (btn_h + gap);
            r.w = width;
            r.h = btn_h;
            snprintf(num, sizeof(num), "%d. ", idx + 1);
            {
                char label[256];

                snprintf(label, sizeof(label), "%s%s", num, labels[idx]);
                app_draw_button(a, &r, label, 0);
            }
        }
        {
            int full = first ? 1
                             : lr_refresh_local_full(&updates,
                                                     app_refresh_every(a));

            first = 0;
            lr_screen_present(&a->scr, full);
        }

        for (;;) {
            lr_touch_ev ev;
            int got;

            if (g_quit) {
                return -1;
            }
            got = lr_touch_wait(&a->scr.touch, 500, &ev);
            if (got < 0) {
                return -1;
            }
            if (!got) {
                continue;
            }
            if (ev.kind == LR_GESTURE_SWIPE_UP && page + 1 < pages) {
                page++;
                break;
            }
            if (ev.kind == LR_GESTURE_SWIPE_DOWN && page > 0) {
                page--;
                break;
            }
            if (ev.kind == LR_GESTURE_TAP) {
                int row = (ev.y - top) / (btn_h + gap);
                int idx = page * per + row;

                if (ev.y >= top && row >= 0 && row < per && idx >= 0 &&
                    idx < n) {
                    return idx;
                }
            }
        }
    }
}

/* ---- shelf ------------------------------------------------------------ */

/* Recycles every slot: called after a successful shelf load, so covers that
 * failed while offline (and were remembered as failures) get another chance
 * once the network is back. */
static void reset_covers(app *a)
{
    int i;

    for (i = 0; i < APP_COVERS; i++) {
        lr_image_free(&a->covers[i].img);
        a->covers[i].book_id = 0;
        a->covers[i].loaded = 0;
    }
    a->cover_next = 0;
}

/* Returns the cached thumbnail for a book, decoding it on first use. With
 * allow_fetch = 0 it never touches the network: the shelf paints at once and
 * the caller warms the visible covers afterwards, so a slow server delays a
 * few thumbnails instead of the whole screen. */
static lr_image *cover_for(app *a, lr_book *b, int allow_fetch)
{
    int i;
    cover_slot *slot = NULL;
    char path[400];
    char err[200];
    char *data = NULL;
    size_t len = 0;
    int cw;
    int ch;

    for (i = 0; i < APP_COVERS; i++) {
        if (a->covers[i].loaded != 0 && a->covers[i].book_id == b->id) {
            return a->covers[i].loaded == 1 ? &a->covers[i].img : NULL;
        }
    }
    if (!allow_fetch) {
        return NULL;
    }
    for (i = 0; i < APP_COVERS; i++) {
        if (a->covers[i].loaded == 0) {
            slot = &a->covers[i];
            break;
        }
    }
    if (!slot) {
        slot = &a->covers[a->cover_next];
        a->cover_next = (a->cover_next + 1) % APP_COVERS;
        lr_image_free(&slot->img);
    }
    slot->book_id = b->id;
    slot->loaded = -1; /* failed unless the steps below succeed */

    if (lr_cache_blob_get(b->id, "cover.img", &data, &len) != 0) {
        /* No cover path means the per-book fallback, which this server
         * answers with 404; not worth a request. */
        if (a->offline || !b->cover[0]) {
            return NULL;
        }
        data = NULL;
    } else {
        shelf_cover_size(a, &cw, &ch);
        if (lr_image_decode((unsigned char *)data, len, cw, ch, &slot->img) ==
            0) {
            free(data);
            slot->loaded = 1;
            return &slot->img;
        }
        /* A torn cache file is a miss, not a permanent hole: fall through and
         * fetch the cover again, which overwrites the bytes. */
        lr_log("app: cached cover %d did not decode", b->id);
        free(data);
        data = NULL;
        if (a->offline || !b->cover[0]) {
            return NULL;
        }
    }

    lr_api_cover_path(b->id, b->cover, path, sizeof(path));
    err[0] = '\0';
    if (lr_api_fetch_binary(&a->net, path, &data, &len, err, sizeof(err)) !=
        0) {
        lr_log("app: cover %d failed: %s", b->id, err);
        return NULL;
    }
    if (lr_cache_blob_put(b->id, "cover.img", data, len) != 0) {
        lr_log("app: could not cache cover %d", b->id);
    }

    shelf_cover_size(a, &cw, &ch);
    if (lr_image_decode((unsigned char *)data, len, cw, ch, &slot->img) == 0) {
        slot->loaded = 1;
    } else {
        lr_log("app: cover %d did not decode (%lu bytes)", b->id,
               (unsigned long)len);
    }
    free(data);
    return slot->loaded == 1 ? &slot->img : NULL;
}

/* Loads the covers of one shelf page. Returns how many arrived, so the caller
 * knows whether a repaint is worth it. */
static int warm_shelf_covers(app *a, int page, int rows)
{
    int added = 0;
    int i;

    for (i = 0; i < rows; i++) {
        int idx = shelf_index_at(a, page * rows + i);
        int j;
        int known = 0;

        if (idx < 0) {
            break;
        }
        for (j = 0; j < APP_COVERS; j++) {
            if (a->covers[j].loaded != 0 &&
                a->covers[j].book_id == a->books[idx].id) {
                known = 1;
            }
        }
        if (known) {
            continue;
        }
        if (cover_for(a, &a->books[idx], 1)) {
            added++;
        }
    }
    return added;
}

static void shelf_buttons(app *a, app_rect btns[3], app_rect *hdr)
{
    lr_font *f = a->scr.font;
    int mh = a->cfg->margin_h;
    int right = a->scr.fb.w - mh;
    static const char *const labels[3] = {"书库", "管理", "刷新"};

    app_buttons_right(f, right, a->cfg->margin_v, a->scr.line_h, labels, 3,
                      btns);
    hdr->x = mh;
    hdr->y = a->cfg->margin_v;
    hdr->h = a->scr.line_h;
    hdr->w = btns[0].x - 16 - mh;
    if (hdr->w < 40) {
        hdr->w = 40;
    }
}

static void grid_geometry(app *a, int *top, int *ftop, int *rows, int *cw,
                          int *ch, int *cell_w, int *cell_h)
{
    int dummy;
    int gap;
    int cols = 3;
    int width = a->scr.fb.w - 2 * a->cfg->margin_h;

    list_geometry(a, 1, top, &dummy, ftop);
    shelf_cover_size(a, cw, ch);
    gap = a->scr.line_h / 2;
    if (gap < 8) {
        gap = 8;
    }
    *cell_w = (width - (cols - 1) * gap) / cols;
    *cell_h = *ch + a->scr.line_h / 3 + 2 * shelf_line_h(a) +
              shelf_small_line_h(a) + shelf_small_line_h(a) / 3;
    *rows = (*ftop - *top) / *cell_h;
    if (*rows < 1) {
        *rows = 1;
    }
}

static int warm_shelf_covers(app *a, int page, int rows);

static void shelf_measure(app *a, shelf_geom *g)
{
    memset(g, 0, sizeof(*g));
    if (a->cover_wall) {
        grid_geometry(a, &g->top, &g->ftop, &g->rows, &g->cw, &g->ch,
                      &g->cell_w, &g->cell_h);
        g->cols = 3;
        g->gap = a->scr.line_h / 2;
        if (g->gap < 8) {
            g->gap = 8;
        }
    } else {
        g->row_h = shelf_row_h(a);
        list_geometry(a, g->row_h, &g->top, &g->rows, &g->ftop);
        g->cols = 1;
        shelf_cover_size(a, &g->cw, &g->ch);
    }
    if (g->rows < 1) {
        g->rows = 1;
    }
}

static int warm_grid_covers(app *a, int page, int rows)
{
    int cols = 3;
    int added = 0;
    int i;

    for (i = 0; i < rows * cols; i++) {
        int idx = shelf_index_at(a, page * rows * cols + i);
        int j;
        int known = 0;

        if (idx < 0) {
            break;
        }
        for (j = 0; j < APP_COVERS; j++) {
            if (a->covers[j].loaded != 0 &&
                a->covers[j].book_id == a->books[idx].id) {
                known = 1;
            }
        }
        if (known) {
            continue;
        }
        if (cover_for(a, &a->books[idx], 1)) {
            added++;
        }
    }
    return added;
}

static void paint_shelf_grid(app *a, int page)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &a->scr.cv;
    lr_font *f = a->scr.font;
    lr_font *sf = shelf_font_of(a);
    lr_font *ssf = shelf_small_font_of(a);
    int sh = shelf_line_h(a);
    int slh = shelf_small_line_h(a);
    int ssasc = lr_font_ascent(ssf);
    int ssdesc = lr_font_descent(ssf);
    int mh = a->cfg->margin_h;
    int width = a->scr.fb.w - 2 * mh;
    int ascent = lr_font_ascent(f);
    int top;
    int ftop;
    int rows;
    int cw;
    int ch;
    int cell_w;
    int cell_h;
    int cols = 3;
    int gap;
    app_rect btns[3];
    app_rect hdr;
    char buf[96];
    char title[96];
    int i;

    grid_geometry(a, &top, &ftop, &rows, &cw, &ch, &cell_w, &cell_h);
    gap = a->scr.line_h / 2;
    if (gap < 8) {
        gap = 8;
    }

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);
    shelf_buttons(a, btns, &hdr);
    lr_draw_fit(c, f, hdr.x, a->cfg->margin_v + ascent, hdr.w,
                shelf_title(a, title, sizeof(title)));
    app_draw_button(a, &btns[0], "书库", 0);
    app_draw_button(a, &btns[1], "管理", 0);
    app_draw_button(a, &btns[2], "刷新", 0);
    lr_canvas_hline(c, mh, top - (a->scr.line_h / 6) - 1, width, 1, th->muted);

    for (i = 0; i < rows * cols; i++) {
        int idx = shelf_index_at(a, page * rows * cols + i);
        lr_book *b;
        lr_image *img;
        int col = i % cols;
        int row = i / cols;
        int cx = mh + col * (cell_w + gap);
        int cy = top + row * cell_h;
        int ix = cx + (cell_w - cw) / 2;
        int ty;
        int nlines;
        int base;
        const char *t;

        if (idx < 0) {
            break;
        }
        b = &a->books[idx];
        lr_canvas_fill_rect(c, ix, cy, cw, ch, th->panel);
        img = cover_for(a, b, 0);
        if (img) {
            lr_image_draw_fit(c, img, ix, cy, cw, ch);
        }
        lr_canvas_hline(c, ix, cy, cw, 1, th->muted);
        lr_canvas_hline(c, ix, cy + ch - 1, cw, 1, th->muted);
        lr_canvas_fill_rect(c, ix, cy, 1, ch, th->muted);
        lr_canvas_fill_rect(c, ix + cw - 1, cy, 1, ch, th->muted);

        t = b->title[0] ? b->title : "(no title)";
        nlines = shelf_title_lines(sf, cell_w, t, 2);
        ty = cy + ch + ((cell_h - ch) - (nlines * sh + slh)) / 2;
        lr_canvas_set_ink(c, th->ink);
        shelf_draw_title(c, sf, cx, cx + cell_w / 2, 1, ty, sh, cell_w, t,
                         2);
        base = ty + nlines * sh + (slh - ssasc - ssdesc) / 2 + ssasc;
        lr_canvas_set_ink(c, lr_theme_subink(th));
        if (b->author[0]) {
            snprintf(buf, sizeof(buf), "%.0f%% · %s", b->progress_percent,
                     b->author);
        } else {
            snprintf(buf, sizeof(buf), "%.0f%%", b->progress_percent);
        }
        lr_draw_fit_center(c, ssf, cx + cell_w / 2, base, cell_w - 8, buf);
        lr_canvas_set_ink(c, th->ink);
    }
}

static void paint_shelf(app *a, int page, int rows)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &a->scr.cv;
    lr_font *f = a->scr.font;
    lr_font *sf = shelf_font_of(a);
    lr_font *ssf = shelf_small_font_of(a);
    int sh = shelf_line_h(a);
    int slh = shelf_small_line_h(a);
    int ssasc = lr_font_ascent(ssf);
    int ssdesc = lr_font_descent(ssf);
    int mh = a->cfg->margin_h;
    int right = a->scr.fb.w - mh;
    int width = a->scr.fb.w - 2 * mh;
    int ascent = lr_font_ascent(f);
    int row_h = shelf_row_h(a);
    int cw;
    int ch;
    int top;
    int total = shelf_count(a);
    app_rect btns[3];
    app_rect hdr;
    char buf[96];
    char title[96];
    int i;

    if (a->cover_wall) {
        paint_shelf_grid(a, page);
        return;
    }
    shelf_cover_size(a, &cw, &ch);
    list_geometry(a, row_h, &top, &rows, NULL);

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);
    shelf_buttons(a, btns, &hdr);
    lr_draw_fit(c, f, hdr.x, a->cfg->margin_v + ascent, hdr.w,
                shelf_title(a, title, sizeof(title)));
    app_draw_button(a, &btns[0], "书库", 0);
    app_draw_button(a, &btns[1], "管理", 0);
    app_draw_button(a, &btns[2], "刷新", 0);
    lr_canvas_hline(c, mh, top - (a->scr.line_h / 6) - 1, width, 1, th->muted);

    for (i = 0; i < rows; i++) {
        int k = page * rows + i;
        int idx = shelf_index_at(a, k);
        lr_book *b;
        lr_image *img;
        int rtop;
        int ctop;
        int tx;
        int base;
        int maxw;
        int ty;
        int nlines;
        const char *t;

        if (idx < 0) {
            break;
        }
        b = &a->books[idx];
        rtop = top + i * row_h;
        ctop = rtop + (row_h - ch) / 2;

        lr_canvas_fill_rect(c, mh, ctop, cw, ch, th->panel);
        img = cover_for(a, b, 0);
        if (img) {
            lr_image_draw_fit(c, img, mh, ctop, cw, ch);
        }
        /* A thin frame keeps a white cover from bleeding into white paper. */
        lr_canvas_hline(c, mh, ctop, cw, 1, th->muted);
        lr_canvas_hline(c, mh, ctop + ch - 1, cw, 1, th->muted);
        lr_canvas_fill_rect(c, mh, ctop, 1, ch, th->muted);
        lr_canvas_fill_rect(c, mh + cw - 1, ctop, 1, ch, th->muted);

        tx = mh + cw + a->scr.line_h / 2;
        maxw = right - tx;
        if (maxw < a->scr.line_h) {
            maxw = a->scr.line_h;
        }
        t = b->title[0] ? b->title : "(no title)";
        nlines = shelf_title_lines(sf, maxw, t, 2);
        ty = rtop + (row_h - (nlines * sh + 2 * slh)) / 2;

        lr_canvas_set_ink(c, th->ink);
        shelf_draw_title(c, sf, tx, tx + maxw / 2, 0, ty, sh, maxw, t, 2);

        base = ty + nlines * sh + (slh - ssasc - ssdesc) / 2 + ssasc;
        lr_canvas_set_ink(c, lr_theme_subink(th));
        lr_draw_fit(c, ssf, tx, base, maxw, b->author[0] ? b->author : " ");
        base += slh;

        if (b->chapter_title[0]) {
            snprintf(buf, sizeof(buf), "%.0f%% · %s", b->progress_percent,
                     b->chapter_title);
        } else {
            snprintf(buf, sizeof(buf), "%.0f%%", b->progress_percent);
        }
        lr_draw_fit(c, ssf, tx, base, maxw, buf);
        lr_canvas_set_ink(c, th->ink);

        if (i + 1 < rows && k + 1 < total) {
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, th->muted);
        }
    }
}

/* Paint, show, then let the covers arrive in a second, partial update. */
static void shelf_show(app *a, int page, int rows, int full)
{
    paint_shelf(a, page, rows);
    lr_screen_present(&a->scr, full);
    if (a->cover_wall) {
        if (warm_grid_covers(a, page, rows) > 0) {
            paint_shelf(a, page, rows);
            lr_screen_present(&a->scr, 0);
        }
    } else if (warm_shelf_covers(a, page, rows) > 0) {
        paint_shelf(a, page, rows);
        lr_screen_present(&a->scr, 0);
    }
}

static int shelf_screen(app *a)
{
    shelf_geom g;
    int pages;
    int page;
    int updates = 0;
    int total;
    int per;

    /* Progress sync (quick panel or a book just returned from) may have
     * changed last_read or removed/added books. Membership changes reload the
     * list; in-place progress refreshes only need a stable re-sort. */
    if (a->shelf_dirty) {
        int how = a->shelf_dirty;

        a->shelf_dirty = 0;
        if (how == 1) {
            reload_shelf_quiet(a);
        }
        a->shelf_page = 0;
    }
    sort_shelf(a);
    page = a->shelf_page;

    shelf_measure(a, &g);
    per = g.rows * g.cols;
    total = shelf_count(a);
    pages = (total + per - 1) / per;
    if (pages < 1) {
        pages = 1;
    }
    if (page >= pages) {
        page = pages - 1;
    }
    if (page < 0) {
        page = 0;
    }

    if (a->nbooks == 0) {
        lr_screen_message(&a->scr, "书架是空的", "点屏幕进入书库·长按退出");
        for (;;) {
            lr_touch_ev ev;
            int got;

            if (g_quit) {
                return -1;
            }
            got = lr_touch_wait(&a->scr.touch, 500, &ev);
            if (got < 0) {
                return -1;
            }
            if (!got) {
                continue;
            }
            if (ev.kind == LR_GESTURE_TAP) {
                library_screen(a);
                if (g_quit) {
                    return -1;
                }
                a->shelf_dirty = 0;
                return -2;
            }
        }
    }

    shelf_show(a, page, g.rows, 1);

    for (;;) {
        lr_touch_ev ev;
        int got;

        if (g_quit) {
            a->shelf_page = page;
            return -1;
        }
        got = lr_touch_wait(&a->scr.touch, 500, &ev);
        if (got < 0) {
            return -1;
        }
        if (!got) {
            continue;
        }

        switch (ev.kind) {
        case LR_GESTURE_TAP:
            if (ev.y < g.top) {
                app_rect btns[3];
                app_rect hdr;
                int act = 0;

                shelf_buttons(a, btns, &hdr);
                if (app_rect_has(&btns[0], ev.x, ev.y)) {
                    act = 1;
                } else if (app_rect_has(&btns[1], ev.x, ev.y)) {
                    act = 2;
                } else if (app_rect_has(&btns[2], ev.x, ev.y)) {
                    act = 3;
                }
                if (act == 3) {
                    /* 刷新 also doubles as the reconnect button offline. */
                    a->shelf_page = page;
                    return -2;
                }
                if (act == 1) {
                    library_screen(a);
                } else if (act == 2) {
                    manage_screen(a);
                } else if (a->nfolders > 0) {
                    /* Header: cycle all → folder 1 → folder 2 → all. */
                    a->folder_sel = next_folder(a, a->folder_sel);
                    page = 0;
                    a->shelf_page = 0;
                } else {
                    /* Tapping the header band opens quick settings, just like
                     * the reading page. Its sync updates a->books in place;
                     * we must fall through to repaint once the panel closes
                     * because the panel restores the old canvas snapshot. */
                    lr_quickpanel_open();
                }
                if (g_quit) {
                    a->shelf_page = page;
                    return -1;
                }
                if (a->shelf_dirty) {
                    int how = a->shelf_dirty;

                    a->shelf_dirty = 0;
                    if (how == 1) {
                        reload_shelf_quiet(a);
                    }
                    page = 0;
                    a->shelf_page = 0;
                    sort_shelf(a);
                }
                shelf_measure(a, &g);
                per = g.rows * g.cols;
                total = shelf_count(a);
                pages = (total + per - 1) / per;
                if (pages < 1) {
                    pages = 1;
                }
                if (page >= pages) {
                    page = pages - 1;
                }
                shelf_show(a, page, g.rows, 1);
                updates = 0;
                break;
            }
            {
                int row = (ev.y - g.top) / (a->cover_wall ? g.cell_h
                                                          : g.row_h);
                int idx = -1;

                if (row >= 0 && row < g.rows) {
                    if (a->cover_wall) {
                        int col = (ev.x - a->cfg->margin_h) / (g.cell_w + g.gap);

                        if (col < 0 || col >= g.cols) {
                            break;
                        }
                        idx = shelf_index_at(a,
                                             page * per + row * g.cols + col);
                    } else {
                        idx = shelf_index_at(a, page * per + row);
                    }
                }
                if (idx >= 0) {
                    a->shelf_page = page;
                    return idx;
                }
            }
            break;
        case LR_GESTURE_SWIPE_LEFT:
            if (page + 1 < pages) {
                page++;
                shelf_show(a, page, g.rows,
                           lr_refresh_local_full(&updates,
                                                 app_refresh_every(a)));
            }
            break;
        case LR_GESTURE_SWIPE_RIGHT:
            if (page > 0) {
                page--;
                shelf_show(a, page, g.rows,
                           lr_refresh_local_full(&updates,
                                                 app_refresh_every(a)));
            }
            break;
        default:
            break;
        }
    }
}

/* ---- shelf management (P2) -------------------------------------------- */

static int shelf_sel_count(const app *a)
{
    int i;
    int n = 0;

    for (i = 0; i < a->nbooks && i < a->shelf_sel_cap; i++) {
        if (a->shelf_sel && a->shelf_sel[i]) {
            n++;
        }
    }
    return n;
}

static int shelf_collect_selected(const app *a, int *ids, int max)
{
    int i;
    int n = 0;

    for (i = 0; i < a->nbooks && i < a->shelf_sel_cap && n < max; i++) {
        if (a->shelf_sel && a->shelf_sel[i]) {
            ids[n++] = a->books[i].id;
        }
    }
    return n;
}

static const char *shelf_folder_name(const app *a, int folder_id, char *buf,
                                     size_t cap)
{
    int i;

    if (folder_id > 0) {
        for (i = 0; i < a->nfolders; i++) {
            if (a->folders[i].id == folder_id) {
                return a->folders[i].name;
            }
        }
    }
    snprintf(buf, cap, "%s", "未分类");
    return buf;
}

static void manage_geometry(app *a, int *top, int *rows, int *ftop)
{
    int gap = a->scr.line_h / 3;
    int row_h = a->scr.line_h * 2 + a->scr.line_h / 4;

    *top = a->cfg->margin_v + 2 * a->scr.line_h + gap * 2;
    *ftop = a->scr.fb.h - a->cfg->margin_v;
    *rows = (*ftop - *top) / row_h;
    if (*rows < 1) {
        *rows = 1;
    }
}

static void manage_toolbar_rects(app *a, const char *const *labels,
                                 app_rect *out)
{
    int mh = a->cfg->margin_h;
    int right = a->scr.fb.w - mh;
    int y = a->cfg->margin_v + a->scr.line_h + a->scr.line_h / 6;

    app_buttons_row(mh, right, y, a->scr.line_h, 4, out);
    (void)labels;
}

static void paint_manage(app *a, int page, int rows, int ftop)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &a->scr.cv;
    lr_font *f = a->scr.font;
    int mh = a->cfg->margin_h;
    int right = a->scr.fb.w - mh;
    int width = a->scr.fb.w - 2 * mh;
    int ascent = lr_font_ascent(f);
    int descent = lr_font_descent(f);
    int row_h = a->scr.line_h * 2 + a->scr.line_h / 4;
    int top;
    int dummy;
    const char *all_label = shelf_sel_count(a) == a->nbooks && a->nbooks > 0
                                ? "全不选"
                                : "全选";
    const char *hlabels[2];
    app_rect hbtns[2];
    app_rect hdr;
    app_rect tb[4];
    const char *tlabels[4] = {"移动", "移出", "文件夹", NULL};
    char buf[96];
    int i;

    manage_geometry(a, &top, &dummy, &ftop);
    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    hlabels[0] = all_label;
    hlabels[1] = "完成";
    app_buttons_right(f, right, a->cfg->margin_v, a->scr.line_h, hlabels, 2,
                      hbtns);
    hdr.x = mh;
    hdr.y = a->cfg->margin_v;
    hdr.h = a->scr.line_h;
    hdr.w = hbtns[0].x - 16 - mh;
    if (hdr.w < 40) {
        hdr.w = 40;
    }
    snprintf(buf, sizeof(buf), "书架管理（已选 %d）", shelf_sel_count(a));
    lr_draw_fit(c, f, mh, a->cfg->margin_v + ascent, hdr.w, buf);
    app_draw_button(a, &hbtns[0], all_label, 0);
    app_draw_button(a, &hbtns[1], "完成", 0);

    tlabels[3] = a->cover_wall ? "列表显示" : "封面墙";
    manage_toolbar_rects(a, tlabels, tb);
    for (i = 0; i < 4; i++) {
        app_draw_button(a, &tb[i], tlabels[i], i == 3 && a->cover_wall);
    }
    lr_canvas_hline(c, mh, top - (a->scr.line_h / 6) - 1, width, 1, th->muted);

    for (i = 0; i < rows; i++) {
        int idx = page * rows + i;
        lr_book *b;
        int rtop;
        int box;
        int base1;
        int base2;
        int tx;
        char fname[LR_FOLDER_NAME + 8];

        if (idx >= a->nbooks) {
            break;
        }
        b = &a->books[idx];
        rtop = top + i * row_h;
        box = a->scr.line_h * 2 / 3;
        lr_canvas_fill_rect(c, mh, rtop + (row_h - box) / 2, box, box,
                            th->panel);
        lr_canvas_hline(c, mh, rtop + (row_h - box) / 2, box, 2, th->muted);
        lr_canvas_hline(c, mh, rtop + (row_h - box) / 2 + box - 2, box, 2,
                        th->muted);
        lr_canvas_fill_rect(c, mh, rtop + (row_h - box) / 2, 2, box, th->muted);
        lr_canvas_fill_rect(c, mh + box - 2, rtop + (row_h - box) / 2, 2, box,
                            th->muted);
        if (a->shelf_sel && idx < a->shelf_sel_cap && a->shelf_sel[idx]) {
            int q = box * 3 / 4;

            lr_canvas_fill_rect(c, mh + (box - q) / 2,
                                rtop + (row_h - q) / 2, q, q, th->ink);
        }
        tx = mh + box + 16;
        base1 = rtop + (a->scr.line_h - ascent - descent) / 2 + ascent;
        base2 = base1 + a->scr.line_h;
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit(c, f, tx, base1, right - tx,
                    b->title[0] ? b->title : "(no title)");
        snprintf(fname, sizeof(fname), "%s · %.0f%%",
                 shelf_folder_name(a, b->bookshelf_folder_id, fname,
                                   sizeof(fname)),
                 b->progress_percent);
        lr_canvas_set_ink(c, lr_theme_subink(th));
        lr_draw_fit(c, f, tx, base2, right - tx, fname);
        lr_canvas_set_ink(c, th->ink);
        if (idx + 1 < a->nbooks && i + 1 < rows) {
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, th->muted);
        }
    }
}

static int api_msg_shelf_move(app *a, const int *ids, int n, int folder_id)
{
    int rc;

    a->err[0] = '\0';
    rc = lr_api_shelf_move(&a->net, ids, n, folder_id, a->err, sizeof(a->err));
    if (rc != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
        a->err[0] = '\0';
        rc = lr_api_shelf_move(&a->net, ids, n, folder_id, a->err,
                               sizeof(a->err));
    }
    return rc;
}

static int api_msg_shelf_remove(app *a, const int *ids, int n)
{
    int rc;

    a->err[0] = '\0';
    rc = lr_api_shelf_remove(&a->net, ids, n, a->err, sizeof(a->err));
    if (rc != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
        a->err[0] = '\0';
        rc = lr_api_shelf_remove(&a->net, ids, n, a->err, sizeof(a->err));
    }
    return rc;
}

static int api_msg_shelf_add(app *a, const int *ids, int n, int folder_id)
{
    int rc;

    a->err[0] = '\0';
    rc = lr_api_shelf_add(&a->net, ids, n, folder_id, a->err, sizeof(a->err));
    if (rc != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
        a->err[0] = '\0';
        rc = lr_api_shelf_add(&a->net, ids, n, folder_id, a->err,
                              sizeof(a->err));
    }
    return rc;
}

static int api_msg_choose_shelf_folder(app *a, const char *first_label)
{
    const char *labels[LR_FOLDER_MAX + 2];
    int n = 0;
    int i;
    int pick;

    labels[n++] = first_label;
    for (i = 0; i < a->nfolders && n < LR_FOLDER_MAX + 1; i++) {
        labels[n++] = a->folders[i].name;
    }
    labels[n++] = "取消";
    pick = choice_menu(a, "选择书架文件夹", labels, n);
    if (pick < 0 || pick >= n - 1) {
        return -2;
    }
    return pick == 0 ? 0 : a->folders[pick - 1].id;
}

static int api_msg_choose_repo_folder(app *a)
{
    const char *labels[LR_FOLDER_MAX + 2];
    int n = 0;
    int i;
    int pick;

    labels[n++] = "根目录（不分类）";
    for (i = 0; i < a->nrepo_folders && n < LR_FOLDER_MAX + 1; i++) {
        labels[n++] = a->repo_folders[i].name;
    }
    labels[n++] = "取消";
    pick = choice_menu(a, "移动到文件夹", labels, n);
    if (pick < 0 || pick >= n - 1) {
        return -2;
    }
    return pick == 0 ? 0 : a->repo_folders[pick - 1].id;
}

static int shelf_folders_refresh(app *a)
{
    lr_folder *folders = NULL;
    int count = 0;
    int rc;
    int i;
    int found = 0;

    a->err[0] = '\0';
    rc = lr_api_shelf_folders(&a->net, &folders, &count, a->err,
                              sizeof(a->err));
    if (rc != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
        a->err[0] = '\0';
        rc = lr_api_shelf_folders(&a->net, &folders, &count, a->err,
                                  sizeof(a->err));
    }
    if (rc != 0) {
        lr_api_folders_free(folders);
        return -1;
    }
    lr_api_folders_free(a->folders);
    a->folders = folders;
    a->nfolders = count;
    if (a->folder_sel >= 0) {
        for (i = 0; i < count; i++) {
            if (folders[i].id == a->folder_sel) {
                found = 1;
            }
        }
        if (!found) {
            a->folder_sel = -1;
        }
    }
    return 0;
}

static void shelf_sel_resize(app *a);

static void manage_tap(app *a, const lr_touch_ev *ev, int page, int rows,
                       int top, int ftop, int *out_page, int *out_local)
{
    int right = a->scr.fb.w - a->cfg->margin_h;
    int row_h = a->scr.line_h * 2 + a->scr.line_h / 4;
    const char *all_label = shelf_sel_count(a) == a->nbooks && a->nbooks > 0
                                ? "全不选"
                                : "全选";
    const char *hlabels[2];
    app_rect hbtns[2];
    app_rect tb[4];
    const char *tlabels[4];
    int i;

    *out_local = 1;
    hlabels[0] = all_label;
    hlabels[1] = "完成";
    app_buttons_right(a->scr.font, right, a->cfg->margin_v, a->scr.line_h,
                      hlabels, 2, hbtns);
    tlabels[0] = "移动";
    tlabels[1] = "移出";
    tlabels[2] = "文件夹";
    tlabels[3] = a->cover_wall ? "列表显示" : "封面墙";
    manage_toolbar_rects(a, tlabels, tb);

    if (app_rect_has(&hbtns[0], ev->x, ev->y)) {
        int all = shelf_sel_count(a) == a->nbooks;
        unsigned char v = all ? 0 : 1;

        for (i = 0; i < a->nbooks; i++) {
            if (i < a->shelf_sel_cap) {
                a->shelf_sel[i] = v;
            }
        }
        return;
    }
    if (app_rect_has(&hbtns[1], ev->x, ev->y)) {
        *out_page = -1;
        return;
    }
    if (ev->y < top) {
        int act = -1;

        for (i = 0; i < 4; i++) {
            if (app_rect_has(&tb[i], ev->x, ev->y)) {
                act = i;
            }
        }
        if (act == 0 || act == 1) {
            int ids[LR_FOLDER_MAX * 8];
            int n = shelf_collect_selected(a, ids, (int)(sizeof(ids) /
                                                         sizeof(ids[0])));

            *out_local = 0;
            if (n == 0) {
                app_flash(a, "请先选择书籍", "点书勾选");
                return;
            }
            if (act == 0) {
                int fid = api_msg_choose_shelf_folder(a, "根目录（不分类）");

                if (fid == -2 || g_quit) {
                    return;
                }
                if (api_msg_shelf_move(a, ids, n, fid) != 0) {
                    lr_log("app: shelf move failed: %s", a->err);
                    app_flash(a, "移动失败", a->err);
                    return;
                }
                lr_log("app: moved %d book(s) to folder %d", n, fid);
                for (i = 0; i < a->nbooks && i < a->shelf_sel_cap; i++) {
                    if (a->shelf_sel[i]) {
                        a->books[i].bookshelf_folder_id = fid;
                    }
                }
                if (reload_shelf_quiet(a) != 0) {
                    lr_log("app: shelf refresh after move failed: %s", a->err);
                }
                shelf_sel_resize(a);
                if (a->shelf_sel && a->shelf_sel_cap > 0) {
                    memset(a->shelf_sel, 0, (size_t)a->shelf_sel_cap);
                }
                app_flash(a, "已移动", NULL);
            } else {
                const char *opts[2] = {"确认移出书架", "取消"};

                if (choice_menu(a, "移出书架", opts, 2) != 0 || g_quit) {
                    return;
                }
                if (api_msg_shelf_remove(a, ids, n) != 0) {
                    lr_log("app: shelf remove failed: %s", a->err);
                    app_flash(a, "移出失败", a->err);
                    return;
                }
                lr_log("app: removed %d book(s) from shelf", n);
                if (reload_shelf_quiet(a) != 0) {
                    lr_log("app: shelf refresh after remove failed: %s",
                           a->err);
                }
                shelf_sel_resize(a);
                if (a->shelf_sel && a->shelf_sel_cap > 0) {
                    memset(a->shelf_sel, 0, (size_t)a->shelf_sel_cap);
                }
                app_flash(a, "已移出书架", NULL);
            }
            return;
        }
        if (act == 2) {
            *out_local = 0;
            shelf_folders_screen(a);
            if (!g_quit) {
                a->shelf_dirty = 1;
            }
            return;
        }
        if (act == 3) {
            *out_local = 0;
            a->cover_wall = !a->cover_wall;
            return;
        }
        *out_local = 0;
        lr_quickpanel_open();
        return;
    }
    if (ev->y >= top && ev->y < ftop) {
        int row = (ev->y - top) / row_h;
        int idx = page * rows + row;

        if (row >= 0 && row < rows && idx >= 0 && idx < a->nbooks &&
            idx < a->shelf_sel_cap) {
            a->shelf_sel[idx] = a->shelf_sel[idx] ? 0 : 1;
        }
    }
}

/* Keeps the selection flags in step with the shelf after the list changes
 * under the management screen (a move or a removal reloads it). */
static void shelf_sel_resize(app *a)
{
    int n = a->nbooks;
    unsigned char *buf;
    int keep;

    if (n < 0) {
        n = 0;
    }
    if (n == a->shelf_sel_cap && a->shelf_sel) {
        return;
    }
    buf = n > 0 ? lr_xmalloc((size_t)n) : NULL;
    if (buf) {
        memset(buf, 0, (size_t)n);
    }
    keep = a->shelf_sel_cap < n ? a->shelf_sel_cap : n;
    if (buf && a->shelf_sel && keep > 0) {
        memcpy(buf, a->shelf_sel, (size_t)keep);
    }
    free(a->shelf_sel);
    a->shelf_sel = buf;
    a->shelf_sel_cap = n;
}

static int manage_screen(app *a)
{
    int page = a->manage_page;
    int updates = 0;
    int first = 1;
    int local = 0;

    if (a->offline) {
        app_flash(a, "离线，无法管理书架", "联网后再试");
        return 0;
    }
    if (a->nbooks <= 0) {
        app_flash(a, "书架是空的", NULL);
        return 0;
    }
    free(a->shelf_sel);
    a->shelf_sel = NULL;
    a->shelf_sel_cap = 0;
    shelf_sel_resize(a);
    if (a->shelf_sel && a->shelf_sel_cap > 0) {
        memset(a->shelf_sel, 0, (size_t)a->shelf_sel_cap);
    }
    page = 0;

    for (;;) {
        int top;
        int rows;
        int ftop;
        int pages;
        lr_touch_ev ev;
        int got;

        if (g_quit) {
            break;
        }
        if (a->nbooks <= 0) {
            break;
        }
        manage_geometry(a, &top, &rows, &ftop);
        pages = (a->nbooks + rows - 1) / rows;
        if (pages < 1) {
            pages = 1;
        }
        if (page >= pages) {
            page = pages - 1;
        }
        if (page < 0) {
            page = 0;
        }
        paint_manage(a, page, rows, ftop);
        if (first) {
            lr_screen_present(&a->scr, 1);
            first = 0;
        } else if (local) {
            lr_screen_present(&a->scr,
                              lr_refresh_local_full(&updates,
                                                    app_refresh_every(a)));
        } else {
            updates = 0;
            lr_screen_present(&a->scr, 1);
        }
        local = 0;

        for (;;) {
            if (g_quit) {
                break;
            }
            got = lr_touch_wait(&a->scr.touch, 500, &ev);
            if (got < 0) {
                g_quit = 1;
                break;
            }
            if (!got) {
                continue;
            }
            if (ev.kind == LR_GESTURE_TAP) {
                int want = page;

                local = 0;
                manage_tap(a, &ev, page, rows, top, ftop, &want, &local);
                if (want < 0) {
                    goto done;
                }
                break;
            }
            if (ev.kind == LR_GESTURE_SWIPE_LEFT && page + 1 < pages) {
                page++;
                local = 1;
                break;
            }
            if (ev.kind == LR_GESTURE_SWIPE_RIGHT && page > 0) {
                page--;
                local = 1;
                break;
            }
        }
    }
done:
    a->manage_page = 0;
    return 0;
}

/* ---- bookshelf folder manager (P2) ------------------------------------ */

static int shelf_folders_screen(app *a)
{
    int row_h;
    int page = 0;
    int top;
    int rows;
    int ftop;
    int changed = 0;
    int updates = 0;
    int first = 1;
    int local = 0;

    if (a->offline) {
        app_flash(a, "离线，无法管理文件夹", NULL);
        return 0;
    }
    row_h = a->scr.line_h * 2 + a->scr.line_h / 4;
    top = a->cfg->margin_v + a->scr.line_h + a->scr.line_h / 3;
    ftop = a->scr.fb.h - a->cfg->margin_v;
    rows = (ftop - top) / row_h;
    if (rows < 1) {
        rows = 1;
    }

    for (;;) {
        const lr_theme *th = lr_theme_get(a->cfg->theme);
        lr_canvas *c = &a->scr.cv;
        lr_font *f = a->scr.font;
        int mh = a->cfg->margin_h;
        int right = a->scr.fb.w - mh;
        int width = a->scr.fb.w - 2 * mh;
        int ascent = lr_font_ascent(f);
        int descent = lr_font_descent(f);
        int pages = (a->nfolders + rows - 1) / rows;
        const char *hlabels[2] = {"新建", "返回"};
        app_rect hbtns[2];
        app_rect hdr;
        char buf[96];
        int i;
        lr_touch_ev ev;
        int got;

        if (g_quit) {
            break;
        }
        if (pages < 1) {
            pages = 1;
        }
        if (page >= pages) {
            page = pages - 1;
        }
        if (page < 0) {
            page = 0;
        }
        lr_canvas_set_ink(c, th->ink);
        lr_canvas_clear(c, th->paper);
        app_buttons_right(f, right, a->cfg->margin_v, a->scr.line_h, hlabels,
                          2, hbtns);
        hdr.x = mh;
        hdr.y = a->cfg->margin_v;
        hdr.h = a->scr.line_h;
        hdr.w = hbtns[0].x - 16 - mh;
        if (hdr.w < 40) {
            hdr.w = 40;
        }
        lr_draw_fit(c, f, mh, a->cfg->margin_v + ascent, hdr.w,
                    "书架文件夹");
        app_draw_button(a, &hbtns[0], "新建", 0);
        app_draw_button(a, &hbtns[1], "返回", 0);
        lr_canvas_hline(c, mh, top - (a->scr.line_h / 6) - 1, width, 1,
                        th->muted);
        for (i = 0; i < rows; i++) {
            int idx = page * rows + i;
            int rtop;
            int base1;
            int base2;
            app_rect opt;

            if (idx >= a->nfolders) {
                break;
            }
            rtop = top + i * row_h;
            base1 = rtop + (a->scr.line_h - ascent - descent) / 2 + ascent;
            base2 = base1 + a->scr.line_h;
            opt.x = right - app_button_w(f, "选项");
            opt.y = rtop + (row_h - a->scr.line_h) / 2;
            opt.w = app_button_w(f, "选项");
            opt.h = a->scr.line_h;
            lr_canvas_set_ink(c, th->ink);
            lr_draw_fit(c, f, mh, base1, opt.x - 16 - mh,
                        a->folders[idx].name[0] ? a->folders[idx].name
                                                : "(未命名)");
            lr_canvas_set_ink(c, lr_theme_subink(th));
            if (a->folders[idx].count > 0) {
                snprintf(buf, sizeof(buf), "文件夹 · %d 本",
                         a->folders[idx].count);
            } else {
                snprintf(buf, sizeof(buf), "%s", "文件夹");
            }
            lr_draw_fit(c, f, mh, base2, opt.x - 16 - mh, buf);
            lr_canvas_set_ink(c, th->ink);
            app_draw_more_dots(a, &opt);
            if (i + 1 < rows && idx + 1 < a->nfolders) {
                lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, th->muted);
            }
        }
        if (first) {
            lr_screen_present(&a->scr, 1);
            first = 0;
        } else if (local) {
            lr_screen_present(&a->scr,
                              lr_refresh_local_full(&updates,
                                                    app_refresh_every(a)));
        } else {
            updates = 0;
            lr_screen_present(&a->scr, 1);
        }
        local = 0;

        got = lr_touch_wait(&a->scr.touch, 500, &ev);
        if (got < 0) {
            g_quit = 1;
            break;
        }
        if (!got) {
            continue;
        }
        if (ev.kind == LR_GESTURE_SWIPE_LEFT) {
            local = 1;
            if (page + 1 < pages) {
                page++;
            }
            continue;
        }
        if (ev.kind == LR_GESTURE_SWIPE_RIGHT) {
            local = 1;
            if (page > 0) {
                page--;
            }
            continue;
        }
        if (ev.kind != LR_GESTURE_TAP) {
            continue;
        }
        local = 1;
        if (ev.y < top) {
            if (app_rect_has(&hbtns[1], ev.x, ev.y)) {
                break;
            }
            if (app_rect_has(&hbtns[0], ev.x, ev.y)) {
                char name[LR_FOLDER_NAME];
                int r;

                local = 0;
                if (prompt_text(a, "新建书架文件夹", "", name, sizeof(name)) !=
                        1 ||
                    g_quit) {
                    if (g_quit) {
                        break;
                    }
                    continue;
                }
                trim_copy(name, sizeof(name), name);
                if (!name[0]) {
                    app_flash(a, "名称不能为空", NULL);
                    continue;
                }
                a->err[0] = '\0';
                r = lr_api_shelf_folder_create(&a->net, name, a->err,
                                               sizeof(a->err));
                if (r != 0 && strstr(a->err, "过期") &&
                    connect_server(a, 3) == 0) {
                    a->err[0] = '\0';
                    r = lr_api_shelf_folder_create(&a->net, name, a->err,
                                                   sizeof(a->err));
                }
                if (r != 0) {
                    lr_log("app: shelf folder create failed: %s", a->err);
                    app_flash(a, "新建失败", a->err);
                    continue;
                }
                changed = 1;
                if (shelf_folders_refresh(a) != 0) {
                    lr_log("app: shelf folders refresh failed: %s", a->err);
                    app_flash(a, "文件夹刷新失败", a->err);
                } else {
                    app_flash(a, "已新建文件夹", NULL);
                }
            } else {
                local = 0;
                lr_quickpanel_open();
            }
            continue;
        }
        if (ev.y >= ftop) {
            continue;
        }
        {
            int row = (ev.y - top) / row_h;
            int idx = page * rows + row;

            if (row < 0 || row >= rows || idx < 0 || idx >= a->nfolders) {
                continue;
            }
            local = 0;
            {
                const char *opts[3] = {"重命名", "删除", "取消"};
                int pick = choice_menu(a, a->folders[idx].name, opts, 3);
                int fid = a->folders[idx].id;
                char oldname[LR_FOLDER_NAME];

                snprintf(oldname, sizeof(oldname), "%s",
                         a->folders[idx].name);
                if (pick < 0 || g_quit) {
                    if (g_quit) {
                        break;
                    }
                    continue;
                }
                if (pick == 0) {
                    char name[LR_FOLDER_NAME];
                    int r;

                    if (prompt_text(a, "重命名文件夹", oldname, name,
                                    sizeof(name)) != 1 ||
                        g_quit) {
                        if (g_quit) {
                            break;
                        }
                        continue;
                    }
                    trim_copy(name, sizeof(name), name);
                    if (!name[0]) {
                        app_flash(a, "名称不能为空", NULL);
                        continue;
                    }
                    a->err[0] = '\0';
                    r = lr_api_shelf_folder_rename(&a->net, fid, name, a->err,
                                                   sizeof(a->err));
                    if (r != 0 && strstr(a->err, "过期") &&
                        connect_server(a, 3) == 0) {
                        a->err[0] = '\0';
                        r = lr_api_shelf_folder_rename(&a->net, fid, name,
                                                       a->err,
                                                       sizeof(a->err));
                    }
                    if (r != 0) {
                        app_flash(a, "重命名失败", a->err);
                        continue;
                    }
                    changed = 1;
                    if (shelf_folders_refresh(a) != 0) {
                        app_flash(a, "文件夹刷新失败", a->err);
                    }
                } else if (pick == 1) {
                    const char *cf[2] = {"确认删除文件夹", "取消"};
                    int r;

                    if (choice_menu(a, oldname, cf, 2) != 0 || g_quit) {
                        if (g_quit) {
                            break;
                        }
                        continue;
                    }
                    a->err[0] = '\0';
                    r = lr_api_shelf_folder_delete(&a->net, fid, a->err,
                                                   sizeof(a->err));
                    if (r != 0 && strstr(a->err, "过期") &&
                        connect_server(a, 3) == 0) {
                        a->err[0] = '\0';
                        r = lr_api_shelf_folder_delete(&a->net, fid, a->err,
                                                       sizeof(a->err));
                    }
                    if (r != 0) {
                        app_flash(a, "删除失败", a->err);
                        continue;
                    }
                    changed = 1;
                    if (shelf_folders_refresh(a) != 0) {
                        app_flash(a, "文件夹刷新失败", a->err);
                    }
                }
            }
        }
    }
    return changed;
}

/* ---- library: personal + public (P2) ----------------------------------- */

static const char *const lib_sort_modes[5] = {
    "read_desc", "name_asc", "name_desc", "time_desc", "time_asc"
};

static int lib_ensure_online(app *a)
{
    if (!a->offline) {
        return 0;
    }
    if (connect_server(a, 1) == 0) {
        a->offline = 0;
        lr_log("app: back online");
        return 0;
    }
    return -1;
}

static void lib_clear_books(app *a)
{
    lr_api_books_free(a->lib_books);
    a->lib_books = NULL;
    a->nlib_books = 0;
    a->lib_total = 0;
}

static void lib_clear_folders(app *a)
{
    lr_api_public_free(a->lib_folders);
    a->lib_folders = NULL;
    a->nlib_folders = 0;
}

static int repo_load_folders(app *a)
{
    lr_repo_folder *fs = NULL;
    int n = 0;
    int rc;
    int attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        a->err[0] = '\0';
        rc = lr_api_repo_folders(&a->net, lib_sort_modes[a->lib_sort], &fs,
                                 &n, a->err, sizeof(a->err));
        if (rc != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
            continue;
        }
        break;
    }
    if (rc != 0) {
        lr_api_repo_folders_free(fs);
        return -1;
    }
    lr_api_repo_folders_free(a->repo_folders);
    a->repo_folders = fs;
    a->nrepo_folders = n;
    return 0;
}

static int repo_load(app *a, int reset)
{
    lr_book *books = NULL;
    int count = 0;
    int total = 0;
    int rc = -1;
    int attempt;
    int offset = reset ? 0 : a->nlib_books;

    for (attempt = 0; attempt < 2; attempt++) {
        a->err[0] = '\0';
        rc = lr_api_repo_books(&a->net, a->repo_folder,
                               a->lib_search[0] ? a->lib_search : NULL,
                               lib_sort_modes[a->lib_sort], 100, offset,
                               &books, &count, &total, a->err,
                               sizeof(a->err));
        if (rc != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
            continue;
        }
        break;
    }
    if (rc != 0) {
        lr_api_books_free(books);
        return -1;
    }
    if (reset) {
        lr_api_books_free(a->lib_books);
        a->lib_books = books;
        a->nlib_books = count;
    } else {
        if (count > 0) {
            a->lib_books = lr_xrealloc(
                a->lib_books,
                (size_t)(a->nlib_books + count) * sizeof(*a->lib_books));
            memcpy(a->lib_books + a->nlib_books, books,
                   (size_t)count * sizeof(*books));
            a->nlib_books += count;
        }
        free(books);
    }
    a->lib_total = total > a->nlib_books ? total : a->nlib_books;
    return 0;
}

static int pub_load_libs(app *a)
{
    lr_public_entry *es = NULL;
    int n = 0;
    int rc = -1;
    int attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        a->err[0] = '\0';
        rc = lr_api_public_libraries(&a->net, lib_sort_modes[a->lib_sort],
                                     &es, &n, a->err, sizeof(a->err));
        if (rc != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
            continue;
        }
        break;
    }
    if (rc != 0) {
        lr_api_public_free(es);
        return -1;
    }
    lr_api_public_free(a->pub_libs);
    a->pub_libs = es;
    a->npub_libs = n;
    return 0;
}

static int pub_load(app *a, int reset)
{
    lr_public_entry *folders = NULL;
    int nf = 0;
    lr_book *books = NULL;
    int count = 0;
    int total = 0;
    int rc = -1;
    int attempt;
    int offset = reset ? 0 : a->nlib_books;

    for (attempt = 0; attempt < 2; attempt++) {
        a->err[0] = '\0';
        rc = lr_api_public_list(
            &a->net, a->pub_lib, a->pub_path,
            a->lib_search[0] ? a->lib_search : NULL,
            lib_sort_modes[a->lib_sort], 100, offset,
            reset ? &folders : NULL, reset ? &nf : NULL, &books, &count,
            &total, a->err, sizeof(a->err));
        if (rc != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
            continue;
        }
        break;
    }
    if (rc != 0) {
        lr_api_books_free(books);
        lr_api_public_free(folders);
        return -1;
    }
    if (reset) {
        lr_api_books_free(a->lib_books);
        a->lib_books = books;
        a->nlib_books = count;
        lr_api_public_free(a->lib_folders);
        a->lib_folders = folders;
        a->nlib_folders = nf;
    } else {
        if (count > 0) {
            a->lib_books = lr_xrealloc(
                a->lib_books,
                (size_t)(a->nlib_books + count) * sizeof(*a->lib_books));
            memcpy(a->lib_books + a->nlib_books, books,
                   (size_t)count * sizeof(*books));
            a->nlib_books += count;
        }
        free(books);
        lr_api_public_free(folders);
    }
    a->lib_total = total > a->nlib_books ? total : a->nlib_books;
    return 0;
}

/* Reloads whatever the library is currently showing. reset=1 replaces the
 * listing (first page / folder switch / sort / search), reset=0 appends the
 * next page of books. */
static int lib_load(app *a, int reset)
{
    if (a->lib_mode == 0) {
        if (repo_load(a, reset) != 0) {
            return -1;
        }
        if (reset && a->repo_folder == 0 && !a->lib_search[0]) {
            if (repo_load_folders(a) != 0) {
                return -1;
            }
        }
        return 0;
    }
    if (!a->pub_lib[0]) {
        lib_clear_books(a);
        lib_clear_folders(a);
        return reset ? pub_load_libs(a) : 0;
    }
    return pub_load(a, reset);
}

static int lib_folder_count(const app *a)
{
    if (a->lib_mode == 0) {
        return (a->repo_folder == 0 && !a->lib_search[0]) ? a->nrepo_folders
                                                          : 0;
    }
    if (!a->pub_lib[0]) {
        return a->npub_libs;
    }
    return a->nlib_folders;
}

static void lib_folder_info(const app *a, int k, const char **name,
                            const char **second)
{
    static char sbuf[128];

    if (a->lib_mode == 0) {
        const lr_repo_folder *rf = &a->repo_folders[k];

        *name = rf->name;
        *second = "文件夹";
        return;
    }
    if (!a->pub_lib[0]) {
        const lr_public_entry *e = &a->pub_libs[k];

        *name = e->name;
        snprintf(sbuf, sizeof(sbuf), "书库 · %d 本", e->count);
        *second = sbuf;
        return;
    }
    {
        const lr_public_entry *e = &a->lib_folders[k];

        *name = e->name;
        if (e->mount_missing) {
            snprintf(sbuf, sizeof(sbuf), "文件夹 · 挂载缺失");
        } else {
            snprintf(sbuf, sizeof(sbuf), "文件夹 · %d 本", e->count);
        }
        *second = sbuf;
    }
}

static void lib_geometry(app *a, int *top, int *rows, int *ftop, int *row_h,
                         int *tb_y)
{
    int gap = a->scr.line_h / 3;

    if (tb_y) {
        *tb_y = a->cfg->margin_v + a->scr.line_h + gap / 2;
    }
    *top = a->cfg->margin_v + 2 * a->scr.line_h + gap + gap / 2;
    *ftop = a->scr.fb.h - a->cfg->margin_v;
    *row_h = a->scr.line_h * 2 + a->scr.line_h / 4;
    *rows = (*ftop - *top) / (*row_h);
    if (*rows < 1) {
        *rows = 1;
    }
}

static const char *lib_title(const app *a, char *buf, size_t cap)
{
    if (a->lib_mode == 0) {
        if (a->repo_folder > 0) {
            int i;
            const char *name = NULL;

            for (i = 0; i < a->nrepo_folders; i++) {
                if (a->repo_folders[i].id == a->repo_folder) {
                    name = a->repo_folders[i].name;
                    break;
                }
            }
            snprintf(buf, cap, "个人书库 · %s", name ? name : "文件夹");
        } else {
            snprintf(buf, cap, "%s", "个人书库");
        }
        return buf;
    }
    if (!a->pub_lib[0]) {
        snprintf(buf, cap, "%s", "公共书库");
    } else if (a->pub_path[0]) {
        snprintf(buf, cap, "公共书库 · %s/%s", a->pub_lib, a->pub_path);
    } else {
        snprintf(buf, cap, "公共书库 · %s", a->pub_lib);
    }
    return buf;
}

static int lib_toolbar(app *a, app_rect *btns, int *acts)
{
    const char *labels[4];
    lr_font *f = a->scr.font;
    int mh = a->cfg->margin_h;
    int y;
    int n = 0;
    int rows;
    int ftop;
    int row_h;
    int top;

    lib_geometry(a, &top, &rows, &ftop, &row_h, &y);
    if (a->lib_mode == 0) {
        labels[n] = "搜索";
        acts[n++] = 1;
        labels[n] = "新建";
        acts[n++] = 2;
        if (a->repo_folder > 0) {
            labels[n] = "上级";
            acts[n++] = 3;
        }
        labels[n] = "刷新";
        acts[n++] = 4;
    } else {
        if (a->pub_lib[0]) {
            labels[n] = "搜索";
            acts[n++] = 1;
            labels[n] = "上级";
            acts[n++] = 3;
        }
        labels[n] = "刷新";
        acts[n++] = 4;
    }
    app_buttons_left(f, mh, y, a->scr.line_h, labels, n, btns);
    return n;
}

static app_rect lib_opt_rect(app *a, int rtop, int row_h)
{
    lr_font *f = a->scr.font;
    int right = a->scr.fb.w - a->cfg->margin_h;
    int w = app_button_w(f, "选项");
    int h = a->scr.line_h;
    app_rect r;

    r.x = right - w;
    r.y = rtop + (row_h - h) / 2;
    r.w = w;
    r.h = h;
    return r;
}

static void paint_library(app *a, int page, int rows, int top, int ftop,
                          int row_h)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &a->scr.cv;
    lr_font *f = a->scr.font;
    int mh = a->cfg->margin_h;
    int right = a->scr.fb.w - mh;
    int width = a->scr.fb.w - 2 * mh;
    int ascent = lr_font_ascent(f);
    int descent = lr_font_descent(f);
    int nf = lib_folder_count(a);
    int nentries = nf + a->nlib_books;
    int pages = (nentries + rows - 1) / rows;
    int tb_y;
    int dummy1;
    int dummy2;
    int dummy3;
    const char *hlabels[4] = {"个人", "公共", "排序", "返回"};
    app_rect hbtns[4];
    app_rect hdr;
    app_rect tbtns[4];
    int acts[4];
    int nt = lib_toolbar(a, tbtns, acts);
    char title[320];
    int i;

    lib_geometry(a, &dummy1, &dummy2, &dummy3, &dummy3, &tb_y);
    if (pages < 1) {
        pages = 1;
    }
    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    app_buttons_right(f, right, a->cfg->margin_v, a->scr.line_h, hlabels, 4,
                      hbtns);
    hdr.x = mh;
    hdr.y = a->cfg->margin_v;
    hdr.h = a->scr.line_h;
    hdr.w = hbtns[0].x - 16 - mh;
    if (hdr.w < 40) {
        hdr.w = 40;
    }
    lr_draw_fit(c, f, mh, a->cfg->margin_v + ascent, hdr.w,
                lib_title(a, title, sizeof(title)));
    app_draw_button(a, &hbtns[0], "个人", a->lib_mode == 0);
    app_draw_button(a, &hbtns[1], "公共", a->lib_mode == 1);
    app_draw_button(a, &hbtns[2], "排序", 0);
    app_draw_button(a, &hbtns[3], "返回", 0);
    for (i = 0; i < nt; i++) {
        app_draw_button(a, &tbtns[i], acts[i] == 1 ? "搜索"
                                        : acts[i] == 2 ? "新建"
                                        : acts[i] == 3 ? "上级"
                                                       : "刷新",
                        0);
    }
    lr_canvas_hline(c, mh, top - (a->scr.line_h / 6) - 1, width, 1, th->muted);

    for (i = 0; i < rows; i++) {
        int k = page * rows + i;
        int rtop;
        int base1;
        int base2;
        app_rect opt;
        char meta[LR_BOOK_CTITLE + 64];

        if (k >= nentries) {
            break;
        }
        rtop = top + i * row_h;
        base1 = rtop + (a->scr.line_h - ascent - descent) / 2 + ascent;
        base2 = base1 + a->scr.line_h;
        opt = lib_opt_rect(a, rtop, row_h);
        lr_canvas_set_ink(c, th->ink);
        if (k < nf) {
            const char *name = "";
            const char *second = "";

            lib_folder_info(a, k, &name, &second);
            lr_draw_fit(c, f, mh, base1, opt.x - 16 - mh,
                        name[0] ? name : "(未命名)");
            lr_canvas_set_ink(c, lr_theme_subink(th));
            lr_draw_fit(c, f, mh, base2, opt.x - 16 - mh, second);
        } else {
            lr_book *b = &a->lib_books[k - nf];

            lr_draw_fit(c, f, mh, base1, opt.x - 16 - mh,
                        b->title[0] ? b->title : "(no title)");
            lr_canvas_set_ink(c, lr_theme_subink(th));
            if (b->chapter_title[0]) {
                snprintf(meta, sizeof(meta), "%.0f%% · %s",
                         b->progress_percent, b->chapter_title);
            } else if (b->author[0]) {
                snprintf(meta, sizeof(meta), "%.0f%% · %s",
                         b->progress_percent, b->author);
            } else {
                snprintf(meta, sizeof(meta), "%.0f%%", b->progress_percent);
            }
            lr_draw_fit(c, f, mh, base2, opt.x - 16 - mh, meta);
        }
        lr_canvas_set_ink(c, th->ink);
        app_draw_more_dots(a, &opt);
        if (i + 1 < rows && k + 1 < nentries) {
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, th->muted);
        }
    }
}

static int lib_open_book(app *a, lr_book *b)
{
    if (open_book_screen(a, b) != 0) {
        g_quit = 1;
        return -1;
    }
    a->shelf_dirty = 1;
    return 0;
}

static void lib_enter_folder(app *a, int k, int *page)
{
    if (a->lib_mode == 0) {
        if (k >= 0 && k < a->nrepo_folders) {
            a->repo_folder = a->repo_folders[k].id;
        }
    } else if (!a->pub_lib[0]) {
        if (k >= 0 && k < a->npub_libs) {
            snprintf(a->pub_lib, sizeof(a->pub_lib), "%s",
                     a->pub_libs[k].name);
            a->pub_path[0] = '\0';
        }
    } else if (k >= 0 && k < a->nlib_folders) {
        snprintf(a->pub_path, sizeof(a->pub_path), "%s",
                 a->lib_folders[k].path);
    }
    a->lib_search[0] = '\0';
    *page = 0;
    lib_clear_books(a);
    lib_clear_folders(a);
    if (lib_load(a, 1) != 0) {
        lr_log("app: library load failed: %s", a->err);
        app_flash(a, "书库读取失败", a->err);
    }
}

static void lib_up(app *a, int *page)
{
    if (a->lib_mode == 0) {
        if (a->repo_folder == 0) {
            return;
        }
        a->repo_folder = 0;
        a->lib_search[0] = '\0';
    } else {
        if (!a->pub_lib[0]) {
            return;
        }
        if (a->pub_path[0]) {
            char *slash = strrchr(a->pub_path, '/');

            if (slash) {
                *slash = '\0';
            } else {
                a->pub_path[0] = '\0';
            }
        } else {
            a->pub_lib[0] = '\0';
        }
        a->lib_search[0] = '\0';
    }
    *page = 0;
    lib_clear_books(a);
    lib_clear_folders(a);
    if (lib_load(a, 1) != 0) {
        lr_log("app: library load failed: %s", a->err);
        app_flash(a, "书库读取失败", a->err);
    }
}

static void lib_row_folder_actions(app *a, int k, int *page)
{
    int personal = a->lib_mode == 0;
    const char *labels[4];
    const char *name = "";
    const char *second = "";
    int n = 0;
    int pick;
    int fid = 0;

    lib_folder_info(a, k, &name, &second);
    if (personal) {
        fid = a->repo_folders[k].id;
        labels[n++] = "进入";
        labels[n++] = "重命名";
        labels[n++] = "删除";
        labels[n++] = "取消";
    } else {
        labels[n++] = "进入";
        labels[n++] = "取消";
    }
    pick = choice_menu(a, name, labels, n);
    if (pick < 0 || g_quit) {
        return;
    }
    if (pick == 0) {
        lib_enter_folder(a, k, page);
        return;
    }
    if (!personal) {
        return;
    }
    if (pick == 1) {
        char old[LR_FOLDER_NAME];
        char buf[LR_FOLDER_NAME];
        int r;

        snprintf(old, sizeof(old), "%s", name);
        if (prompt_text(a, "重命名文件夹", old, buf, sizeof(buf)) != 1 ||
            g_quit) {
            return;
        }
        trim_copy(buf, sizeof(buf), buf);
        if (!buf[0]) {
            app_flash(a, "名称不能为空", NULL);
            return;
        }
        a->err[0] = '\0';
        r = lr_api_repo_folder_rename(&a->net, fid, buf, a->err,
                                      sizeof(a->err));
        if (r != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
            a->err[0] = '\0';
            r = lr_api_repo_folder_rename(&a->net, fid, buf, a->err,
                                          sizeof(a->err));
        }
        if (r != 0) {
            app_flash(a, "重命名失败", a->err);
            return;
        }
        if (repo_load_folders(a) != 0) {
            app_flash(a, "文件夹刷新失败", a->err);
        }
        return;
    }
    if (pick == 2) {
        const char *opts[2] = {"确认删除文件夹", "取消"};
        int r;

        if (choice_menu(a, name, opts, 2) != 0 || g_quit) {
            return;
        }
        a->err[0] = '\0';
        r = lr_api_repo_folder_delete(&a->net, fid, a->err, sizeof(a->err));
        if (r != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
            a->err[0] = '\0';
            r = lr_api_repo_folder_delete(&a->net, fid, a->err,
                                          sizeof(a->err));
        }
        if (r != 0) {
            app_flash(a, "删除失败", a->err);
            return;
        }
        if (repo_load_folders(a) != 0) {
            app_flash(a, "文件夹刷新失败", a->err);
            return;
        }
        app_flash(a, "已删除文件夹", NULL);
        return;
    }
}

static void lib_row_book_actions(app *a, int idx, int *page)
{
    lr_book *b;
    lr_offline_item st;
    const char *labels[9];
    int acts[9];
    int n = 0;
    int pick;
    int code;

    if (idx < 0 || idx >= a->nlib_books) {
        return;
    }
    b = &a->lib_books[idx];
    lr_offline_get(b, b->id, &st);
    labels[n] = "阅读";
    acts[n++] = 1;
    if (a->lib_mode == 0) {
        labels[n] = "移动";
        acts[n++] = 2;
    }
    labels[n] = b->in_bookshelf ? "移出书架" : "加入书架";
    acts[n++] = b->in_bookshelf ? 4 : 3;
    if (st.state == LR_OFF_CACHE_COMPLETE) {
        labels[n] = st.start_chapter > 0 ? "已缓存当前章起" : "已缓存全本";
    } else if (st.state == LR_OFF_CACHE_PDF_DONE) {
        labels[n] = "已缓存全本";
    } else if (st.state == LR_OFF_CACHE_PARTIAL ||
               st.state == LR_OFF_CACHE_PDF_PARTIAL) {
        labels[n] = "继续缓存";
    } else {
        labels[n] = "缓存当前章起";
    }
    acts[n++] = 6;
    if (st.has_cache) {
        labels[n] = "删除缓存";
        acts[n++] = 7;
    }
    if (a->lib_mode == 0) {
        labels[n] = "删除";
        acts[n++] = 5;
    }
    labels[n] = "取消";
    acts[n++] = 0;
    pick = choice_menu(a, b->title[0] ? b->title : "书籍", labels, n);
    if (pick < 0 || g_quit) {
        return;
    }
    code = acts[pick];
    if (code == 0) {
        return;
    }
    if (code == 1) {
        lr_log("app: library open book %d \"%s\"", b->id, b->title);
        if (lib_open_book(a, b) != 0) {
            g_quit = 1;
        }
        return;
    }
    if (code == 2) {
        int fid = api_msg_choose_repo_folder(a);
        int id = b->id;
        int r;

        if (fid == -2 || g_quit) {
            return;
        }
        a->err[0] = '\0';
        r = lr_api_repo_move(&a->net, &id, 1, fid, a->err, sizeof(a->err));
        if (r != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
            a->err[0] = '\0';
            r = lr_api_repo_move(&a->net, &id, 1, fid, a->err,
                                 sizeof(a->err));
        }
        if (r != 0) {
            app_flash(a, "移动失败", a->err);
            return;
        }
        *page = 0;
        if (lib_load(a, 1) != 0) {
            app_flash(a, "书库刷新失败", a->err);
            return;
        }
        app_flash(a, "已移动", NULL);
        return;
    }
    if (code == 3 || code == 4) {
        int id = b->id;

        if (code == 4) {
            const char *opts[2] = {"确认移出书架", "取消"};

            if (choice_menu(a, "移出书架", opts, 2) != 0 || g_quit) {
                return;
            }
            if (api_msg_shelf_remove(a, &id, 1) != 0) {
                app_flash(a, "移出失败", a->err);
                return;
            }
            b->in_bookshelf = 0;
            b->bookshelf_folder_id = 0;
            a->shelf_dirty = 1;
            app_flash(a, "已移出书架", NULL);
            return;
        } else {
            int fid = api_msg_choose_shelf_folder(a, "书架根目录");

            if (fid == -2 || g_quit) {
                return;
            }
            if (api_msg_shelf_add(a, &id, 1, fid) != 0) {
                app_flash(a, "加入书架失败", a->err);
                return;
            }
            b->in_bookshelf = 1;
            b->bookshelf_folder_id = fid;
            a->shelf_dirty = 1;
            app_flash(a, "已加入书架", NULL);
            return;
        }
    }
    if (code == 6) {
        char msg[240];
        int brc;

        if (st.state == LR_OFF_CACHE_COMPLETE ||
            st.state == LR_OFF_CACHE_PDF_DONE) {
            app_flash(a, st.state == LR_OFF_CACHE_COMPLETE &&
                             st.start_chapter > 0
                             ? "已缓存当前章起"
                             : "已缓存全本",
                      "可在书架打开");
            return;
        }
        brc = app_cache_book_run(a, b->id, b->title, b->author, b->cover,
                                 st.format, msg, sizeof(msg));
        if (g_quit) {
            return;
        }
        if (brc == 0 || brc == 1) {
            app_flash(a, msg[0] ? msg : "操作完成", NULL);
        }
        return;
    }
    if (code == 7) {
        const char *opts[2] = {"确认删除缓存", "取消"};

        if (choice_menu(a, b->title[0] ? b->title : "删除离线缓存", opts,
                        2) != 0 ||
            g_quit) {
            return;
        }
        lr_cache_book_remove_content(b->id);
        app_flash(a, "已删除缓存", NULL);
        return;
    }
    if (code == 5) {
        const char *opts[2] = {"确认删除书籍", "取消"};
        int id = b->id;
        int r;

        if (choice_menu(a, b->title, opts, 2) != 0 || g_quit) {
            return;
        }
        a->err[0] = '\0';
        r = lr_api_repo_delete(&a->net, &id, 1, a->err, sizeof(a->err));
        if (r != 0 && strstr(a->err, "过期") && connect_server(a, 3) == 0) {
            a->err[0] = '\0';
            r = lr_api_repo_delete(&a->net, &id, 1, a->err,
                                   sizeof(a->err));
        }
        if (r != 0) {
            app_flash(a, "删除失败", a->err);
            return;
        }
        a->shelf_dirty = 1;
        *page = 0;
        if (lib_load(a, 1) != 0) {
            app_flash(a, "书库刷新失败", a->err);
            return;
        }
        app_flash(a, "已删除", NULL);
    }
}

static int library_screen(app *a)
{
    int page;
    int updates = 0;
    int next_partial = 0;
    int dirty = 1;
    int top = 0;
    int rows = 1;
    int ftop = 0;
    int row_h = 1;
    int nf = 0;
    int nentries = 0;
    int pages = 1;

    if (lib_ensure_online(a) != 0) {
        app_flash(a, "离线，书库不可用", "点书架刷新重新联网");
        return 0;
    }
    lr_screen_message(&a->scr, "正在加载书库",
                      a->lib_mode == 0 ? "个人书库" : "公共书库");
    lib_clear_books(a);
    lib_clear_folders(a);
    if (lib_load(a, 1) != 0) {
        lr_log("app: library load failed: %s", a->err);
        lr_screen_message(&a->scr, "书库读取失败", a->err);
        lr_screen_wait_touch(&a->scr, 5000);
        return 0;
    }
    page = 0;
    a->lib_page = 0;

    for (;;) {
        lr_touch_ev ev;
        int got;

        if (g_quit) {
            return -1;
        }
        if (dirty) {
            lib_geometry(a, &top, &rows, &ftop, &row_h, NULL);
            nf = lib_folder_count(a);
            nentries = nf + a->nlib_books;
            pages = (nentries + rows - 1) / rows;
            if (pages < 1) {
                pages = 1;
            }
            if (page >= pages) {
                page = pages - 1;
            }
            if (page < 0) {
                page = 0;
            }
            paint_library(a, page, rows, top, ftop, row_h);
            if (next_partial) {
                next_partial = lr_refresh_local_full(&updates,
                                                     app_refresh_every(a));
            } else {
                updates = 0;
            }
            lr_screen_present(&a->scr, next_partial);
            dirty = 0;
            next_partial = 0;
        }

        got = lr_touch_wait(&a->scr.touch, 500, &ev);
        if (got < 0) {
            g_quit = 1;
            return -1;
        }
        if (!got) {
            continue;
        }
        if (ev.kind == LR_GESTURE_SWIPE_LEFT) {
            dirty = 1;
            next_partial = 1;
            if (page + 1 < pages) {
                page++;
            } else if (a->lib_mode == 1 && a->pub_lib[0] &&
                       a->nlib_books < a->lib_total) {
                next_partial = 0;
                if (lib_load(a, 0) != 0) {
                    app_flash(a, "加载更多失败", a->err);
                }
            }
            continue;
        }
        if (ev.kind == LR_GESTURE_SWIPE_RIGHT) {
            dirty = 1;
            next_partial = 1;
            if (page > 0) {
                page--;
            }
            continue;
        }
        if (ev.kind != LR_GESTURE_TAP) {
            continue;
        }
        dirty = 1;
        next_partial = 1;

        if (ev.y < ftop) {
            int mh = a->cfg->margin_h;
            int right = a->scr.fb.w - mh;
            int tb_y;
            lr_font *f = a->scr.font;
            const char *hlabels[4] = {"个人", "公共", "排序", "返回"};
            app_rect hbtns[4];
            app_rect tbtns[4];
            int acts[4];
            int nt;
            int i;
            int hit = -1;

            lib_geometry(a, &top, &rows, &ftop, &row_h, &tb_y);
            app_buttons_right(f, right, a->cfg->margin_v, a->scr.line_h,
                              hlabels, 4, hbtns);
            nt = lib_toolbar(a, tbtns, acts);
            if (ev.y < a->cfg->margin_v + a->scr.line_h) {
                if (app_rect_has(&hbtns[0], ev.x, ev.y)) {
                    hit = 100;
                } else if (app_rect_has(&hbtns[1], ev.x, ev.y)) {
                    hit = 101;
                } else if (app_rect_has(&hbtns[2], ev.x, ev.y)) {
                    hit = 102;
                } else if (app_rect_has(&hbtns[3], ev.x, ev.y)) {
                    a->lib_page = page;
                    return 0;
                }
                if (hit == 100 && a->lib_mode != 0) {
                    next_partial = 0;
                    a->lib_mode = 0;
                    page = 0;
                    lib_clear_books(a);
                    lib_clear_folders(a);
                    if (lib_load(a, 1) != 0) {
                        app_flash(a, "书库读取失败", a->err);
                    }
                } else if (hit == 101) {
                    next_partial = 0;
                    a->lib_mode = 1;
                    a->pub_lib[0] = '\0';
                    a->pub_path[0] = '\0';
                    a->lib_search[0] = '\0';
                    page = 0;
                    lib_clear_books(a);
                    lib_clear_folders(a);
                    if (lib_load(a, 1) != 0) {
                        app_flash(a, "书库读取失败", a->err);
                    }
                } else if (hit == 102) {
                    next_partial = 0;
                    a->lib_sort = (a->lib_sort + 1) % 5;
                    page = 0;
                    if (lib_load(a, 1) != 0) {
                        app_flash(a, "书库读取失败", a->err);
                    }
                } else if (hit < 0) {
                    next_partial = 0;
                    lr_quickpanel_open();
                }
                continue;
            }
            if (ev.y < top) {
                int act = 0;

                for (i = 0; i < nt; i++) {
                    if (app_rect_has(&tbtns[i], ev.x, ev.y)) {
                        act = acts[i];
                    }
                }
                if (act == 1) {
                    char buf[160];
                    next_partial = 0;

                    if (prompt_text(a, "搜索书库", a->lib_search, buf,
                                    sizeof(buf)) != 1 ||
                        g_quit) {
                        if (g_quit) {
                            return -1;
                        }
                        continue;
                    }
                    trim_copy(a->lib_search, sizeof(a->lib_search), buf);
                    page = 0;
                    lib_clear_books(a);
                    lib_clear_folders(a);
                    if (lib_load(a, 1) != 0) {
                        app_flash(a, "搜索失败", a->err);
                    }
                } else if (act == 2) {
                    char name[LR_FOLDER_NAME];
                    next_partial = 0;
                    int r;

                    if (prompt_text(a, "新建文件夹", "", name,
                                    sizeof(name)) != 1 ||
                        g_quit) {
                        if (g_quit) {
                            return -1;
                        }
                        continue;
                    }
                    trim_copy(name, sizeof(name), name);
                    if (!name[0]) {
                        app_flash(a, "名称不能为空", NULL);
                        continue;
                    }
                    a->err[0] = '\0';
                    r = lr_api_repo_folder_create(&a->net, name, a->err,
                                                  sizeof(a->err));
                    if (r != 0 && strstr(a->err, "过期") &&
                        connect_server(a, 3) == 0) {
                        a->err[0] = '\0';
                        r = lr_api_repo_folder_create(&a->net, name, a->err,
                                                      sizeof(a->err));
                    }
                    if (r != 0) {
                        app_flash(a, "新建失败", a->err);
                        continue;
                    }
                    if (repo_load_folders(a) != 0) {
                        app_flash(a, "文件夹刷新失败", a->err);
                    } else {
                        app_flash(a, "已新建文件夹", NULL);
                    }
                } else if (act == 3) {
                    if ((a->lib_mode == 0 && a->repo_folder != 0) ||
                        (a->lib_mode != 0 && a->pub_lib[0] != '\0')) {
                        next_partial = 0;
                    }
                    lib_up(a, &page);
                } else if (act == 4) {
                    next_partial = 0;
                    if (lib_load(a, 1) != 0) {
                        app_flash(a, "书库读取失败", a->err);
                    }
                } else {
                    next_partial = 0;
                    lr_quickpanel_open();
                }
                continue;
            }
        }
        {
            int row = (ev.y - top) / row_h;
            int k = page * rows + row;

            if (row < 0 || row >= rows || k < 0 || k >= nentries) {
                continue;
            }
            {
                int rtop = top + row * row_h;
                app_rect opt = lib_opt_rect(a, rtop, row_h);

                if (app_rect_has(&opt, ev.x, ev.y)) {
                    next_partial = 0;
                    if (k < nf) {
                        lib_row_folder_actions(a, k, &page);
                    } else {
                        lib_row_book_actions(a, k - nf, &page);
                    }
                } else if (k < nf) {
                    next_partial = 0;
                    lib_enter_folder(a, k, &page);
                } else {
                    lr_book *b = &a->lib_books[k - nf];
                    next_partial = 0;

                    lr_log("app: library open book %d \"%s\"", b->id,
                           b->title);
                    if (lib_open_book(a, b) != 0) {
                        return -1;
                    }
                }
            }
        }
    }
    return 0;
}

/* ---- table of contents ------------------------------------------------ */

static void paint_toc(app *a, lr_book_session *bs, int current, int page,
                      int rows)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &a->scr.cv;
    lr_font *f = a->scr.font;
    int mh = a->cfg->margin_h;
    int right = a->scr.fb.w - mh;
    int width = a->scr.fb.w - 2 * mh;
    int ascent = lr_font_ascent(f);
    int descent = lr_font_descent(f);
    int row_h = toc_row_h(a);
    int top;
    int pages = (bs->toc->count + rows - 1) / rows;
    char buf[80];
    int i;

    if (pages < 1) {
        pages = 1;
    }
    list_geometry(a, row_h, &top, &rows, NULL);

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);
    snprintf(buf, sizeof(buf), "目录  %d / %d", page + 1, pages);
    lr_draw_fit(c, f, mh, a->cfg->margin_v + ascent,
                width - lr_measure(f, buf, 0, strlen(buf)) - 24, bs->title);
    lr_draw_text_right(c, f, right, a->cfg->margin_v + ascent, buf);
    lr_canvas_hline(c, mh, top - (a->scr.line_h / 6) - 1, width, 1, th->muted);

    for (i = 0; i < rows; i++) {
        int idx = page * rows + i;
        int rtop;
        int base;
        int pw;
        char prefix[8];

        if (idx >= bs->toc->count) {
            break;
        }
        rtop = top + i * row_h;
        base = rtop + (row_h - ascent - descent) / 2 + ascent;
        snprintf(prefix, sizeof(prefix), "%s", idx == current ? "> " : "  ");
        pw = lr_measure(f, prefix, 0, strlen(prefix));
        lr_draw_text(c, f, mh, base, prefix);
        lr_draw_fit(c, f, mh + pw, base, width - pw,
                    bs->toc->items[idx].title[0]
                        ? bs->toc->items[idx].title
                        : "(untitled)");
        if (idx + 1 < bs->toc->count && i + 1 < rows) {
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, th->muted);
        }
    }
}

/* Returns the chapter the user picked, or -1 to go back to the shelf. */
static int toc_screen(app *a, lr_book_session *bs, int current)
{
    int row_h = toc_row_h(a);
    int top;
    int rows;
    int pages;
    int page;
    int updates = 0;

    list_geometry(a, row_h, &top, &rows, NULL);
    pages = (bs->toc->count + rows - 1) / rows;
    if (pages < 1) {
        pages = 1;
    }
    page = current >= 0 ? current / rows : 0;
    if (page >= pages) {
        page = pages - 1;
    }
    if (page < 0) {
        page = 0;
    }

    paint_toc(a, bs, current, page, rows);
    lr_screen_present(&a->scr, 1);

    for (;;) {
        lr_touch_ev ev;
        int got;

        if (g_quit) {
            return -1;
        }
        got = lr_touch_wait(&a->scr.touch, 500, &ev);
        if (got < 0) {
            return -1;
        }
        if (!got) {
            continue;
        }

        switch (ev.kind) {
        case LR_GESTURE_TAP:
            if (ev.y < top) {
                return -1; /* header = back */
            }
            {
                int row = (ev.y - top) / row_h;
                int idx = page * rows + row;

                if (ev.y >= top && row >= 0 && row < rows && idx >= 0 &&
                    idx < bs->toc->count) {
                    return idx;
                }
            }
            break;
        case LR_GESTURE_SWIPE_LEFT:
            if (page + 1 < pages) {
                page++;
                paint_toc(a, bs, current, page, rows);
                lr_screen_present(&a->scr,
                                  lr_refresh_local_full(&updates,
                                                        app_refresh_every(a)));
            }
            break;
        case LR_GESTURE_SWIPE_RIGHT:
            if (page > 0) {
                page--;
                paint_toc(a, bs, current, page, rows);
                lr_screen_present(&a->scr,
                                  lr_refresh_local_full(&updates,
                                                        app_refresh_every(a)));
            }
            break;
        default:
            break;
        }
    }
}

/* ---- reading one book ------------------------------------------------- */

/* Shared by the shelf and the library screens: fetch progress and the table
 * of contents (falling back to the cache, or to the cache when offline), then
 * alternate the reader and the table of contents until the user backs out.
 * Returns 0 when the caller should show its list again, -1 when the process
 * is quitting. */
/* ---- P3: PDF downloads and download manager ----------------------------- */

static void dl_fmt_size(long bytes, char *out, size_t cap)
{
    if (bytes < 0) {
        snprintf(out, cap, "%s", "?");
    } else if (bytes >= 1024L * 1024L) {
        snprintf(out, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024L) {
        snprintf(out, cap, "%.0f KB", (double)bytes / 1024.0);
    } else {
        snprintf(out, cap, "%ld B", bytes);
    }
}

static int dl_percent(const lr_dl_item *it)
{
    long long pct;

    if (it->total <= 0) {
        return -1;
    }
    pct = (long long)it->got * 100LL / (long long)it->total;
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    return (int)pct;
}

static void dl_paint_progress(app *a, const lr_dl_item *it, int full)
{
    lr_screen *scr = &a->scr;
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &scr->cv;
    lr_font *f = scr->font;
    int w = scr->fb.w;
    int h = scr->fb.h;
    int bx = 80;
    int bw = w - 160;
    int by = h * 44 / 100;
    int bh = 34;
    int pct = dl_percent(it);
    int shown = pct >= 0 ? (pct / 5) * 5 : -1;
    char line[160];
    char s2[48];

    lr_canvas_set_ink(c, th->paper);
    lr_canvas_clear(c, th->paper);
    lr_canvas_set_ink(c, th->ink);
    lr_draw_fit_center(c, f, w / 2, h * 18 / 100, w - 120, "正在下载 PDF");
    lr_canvas_set_ink(c, lr_theme_subink(th));
    lr_draw_fit_center(c, f, w / 2, h * 18 / 100 + 72, w - 120, it->title);
    lr_canvas_set_ink(c, th->muted);
    lr_canvas_fill_rect(c, bx, by, bw, bh, th->muted);
    lr_canvas_fill_rect(c, bx + 3, by + 3, bw - 6, bh - 6, th->paper);
    if (shown > 0) {
        lr_canvas_fill_rect(c, bx + 3, by + 3, (bw - 6) * shown / 100, bh - 6,
                            th->ink);
    }
    if (shown >= 0) {
        snprintf(line, sizeof(line), "%d%%", shown);
    } else {
        snprintf(line, sizeof(line), "%s", "下载中");
    }
    lr_canvas_set_ink(c, th->ink);
    lr_draw_fit_center(c, f, w / 2, by - 24, w - 160, line);
    if (it->total > 0) {
        dl_fmt_size(it->total, s2, sizeof(s2));
        snprintf(line, sizeof(line), "总大小 %s", s2);
    } else {
        snprintf(line, sizeof(line), "%s", "总大小 获取中");
    }
    lr_canvas_set_ink(c, lr_theme_subink(th));
    lr_draw_fit_center(c, f, w / 2, by + bh + 56, w - 120, line);
    if (full) {
        lr_screen_present(scr, 1);
    } else {
        int asc = lr_font_ascent(f);
        int desc = lr_font_descent(f);
        int ry = by - 24 - asc - 6;
        int rh = by + bh + 56 + desc + 6 - ry;

        lr_screen_present_rect(scr, bx - 32, ry, bw + 64, rh, 0);
    }
}

typedef struct {
    app *a;
    lr_dl_item item;
    int last_step;
    int last_known;
} dl_ui_ctx;

static int dl_progress_cb(void *vctx, const lr_dl_item *item)
{
    dl_ui_ctx *u = vctx;
    int pct;
    int step;
    int known;

    if (item) {
        u->item.got = item->got;
        if (item->total > 0) {
            u->item.total = item->total;
        }
    }
    pct = dl_percent(&u->item);
    if (pct < 0) {
        known = 0;
        step = 0;
    } else {
        known = 1;
        step = pct / 5;
        if (step > 20) {
            step = 20;
        }
    }
    /* Advance in 5% steps but only partially refresh the progress region:
     * a full GC16 flash on every step makes the download page flicker. */
    if (step != u->last_step || known != u->last_known) {
        dl_paint_progress(u->a, &u->item, 0);
        u->last_step = step;
        u->last_known = known;
    }
    return app_stopped() ? 1 : 0;
}

static int dl_stopped_cb(void *ctx)
{
    (void)ctx;
    return app_stopped();
}

static int app_download_one_ui(app *a, int book_id)
{
    lr_dl_item it;
    dl_ui_ctx u;
    char err[200];
    int rc;
    int tries = 0;

    if (lr_dl_get(book_id, &it) != 0) {
        return -1;
    }
    if (it.state == LR_DL_DONE) {
        return 0;
    }
    memset(&u, 0, sizeof(u));
    u.a = a;
    u.item = it;
    u.last_step = -1;
    u.last_known = -1;
    dl_paint_progress(a, &it, 1);
    for (;;) {
        err[0] = '\0';
        rc = lr_dl_fetch_one(&a->net, book_id, dl_progress_cb, &u,
                             dl_stopped_cb, a, err, sizeof(err));
        if (rc == 0) {
            lr_log("app: pdf downloaded book=%d bytes=%ld", book_id, u.item.got);
            return 0;
        }
        if (rc == 1) {
            lr_log("app: pdf download cancelled book=%d", book_id);
            return 1;
        }
        if (tries == 0 && (strstr(err, "HTTP 401") || strstr(err, "过期")) &&
            connect_server(a, 3) == 0) {
            tries++;
            dl_paint_progress(a, &u.item, 0);
            continue;
        }
        lr_log("app: pdf download failed book=%d: %s", book_id, err);
        lr_screen_message(&a->scr, "PDF 下载失败", err);
        lr_screen_wait_touch(&a->scr, 3000);
        return -1;
    }
}

static int is_pdf_format(const char *fmt)
{
    if (!fmt) {
        return 0;
    }
    while (*fmt == ' ' || *fmt == '\t') {
        fmt++;
    }
    return (fmt[0] == 'p' || fmt[0] == 'P') &&
           (fmt[1] == 'd' || fmt[1] == 'D') &&
           (fmt[2] == 'f' || fmt[2] == 'F') &&
           (fmt[3] == '\0' || fmt[3] == ' ' || fmt[3] == '\t' ||
            fmt[3] == '\r' || fmt[3] == '\n');
}

/* ---- merged offline cache: text range progress + dispatcher ----------- */

typedef struct {
    app *a;
    lr_offline_progress pr;
    int last_step;
    int last_known;
    int last_failed;
    int started;
} off_ui_ctx;

static void off_paint_progress(app *a, const lr_offline_progress *p, int full)
{
    lr_screen *scr = &a->scr;
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &scr->cv;
    lr_font *f = scr->font;
    int w = scr->fb.w;
    int h = scr->fb.h;
    int bx = 80;
    int bw = w - 160;
    int by = h * 44 / 100;
    int bh = 34;
    int pct = 0;
    char line[200];

    if (p->chapters_total > 0) {
        pct = p->chapters_done * 100 / p->chapters_total;
        if (pct < 0) {
            pct = 0;
        }
        if (pct > 100) {
            pct = 100;
        }
        pct = (pct / 5) * 5;
    }
    lr_canvas_set_ink(c, th->paper);
    lr_canvas_clear(c, th->paper);
    lr_canvas_set_ink(c, th->ink);
    lr_draw_fit_center(c, f, w / 2, h * 18 / 100, w - 120,
                       p->item.start_chapter > 0 ? "正在缓存当前章起"
                                                 : "正在缓存全本");
    lr_canvas_set_ink(c, lr_theme_subink(th));
    lr_draw_fit_center(c, f, w / 2, h * 18 / 100 + 72, w - 120,
                       p->item.title[0] ? p->item.title : "书籍");
    lr_canvas_set_ink(c, th->muted);
    lr_canvas_fill_rect(c, bx, by, bw, bh, th->muted);
    lr_canvas_fill_rect(c, bx + 3, by + 3, bw - 6, bh - 6, th->paper);
    if (pct > 0) {
        lr_canvas_fill_rect(c, bx + 3, by + 3, (bw - 6) * pct / 100, bh - 6,
                            th->ink);
    }
    snprintf(line, sizeof(line), "%d%%", pct);
    lr_canvas_set_ink(c, th->ink);
    lr_draw_fit_center(c, f, w / 2, by - 24, w - 160, line);
    snprintf(line, sizeof(line), "第 %d / %d 章 · 图片 %d · 失败 %d",
             p->chapters_done, p->chapters_total, p->images_done,
             p->images_failed);
    lr_canvas_set_ink(c, lr_theme_subink(th));
    lr_draw_fit_center(c, f, w / 2, by + bh + 56, w - 120, line);
    if (p->stage[0]) {
        lr_draw_fit_center(c, f, w / 2, by + bh + 126, w - 120, p->stage);
    }
    if (full) {
        lr_screen_present(scr, 1);
    } else {
        int asc = lr_font_ascent(f);
        int desc = lr_font_descent(f);
        int ry = by - 24 - asc - 6;
        int rh = by + bh + 126 + desc + 6 - ry;

        lr_screen_present_rect(scr, bx - 32, ry, bw + 64, rh, 0);
    }
}

static int off_progress_cb(void *vctx, const lr_offline_progress *p)
{
    off_ui_ctx *u = vctx;
    int pct = 0;
    int step = 0;
    int known = 0;

    lr_power_activity();
    lr_power_idle_tick();
    u->pr = *p;
    if (p->chapters_total > 0) {
        pct = p->chapters_done * 100 / p->chapters_total;
        if (pct < 0) {
            pct = 0;
        }
        if (pct > 100) {
            pct = 100;
        }
        known = 1;
        step = pct / 5;
    }
    /* Same 5% partial-refresh cadence as the PDF download page. */
    if (!u->started || step != u->last_step || known != u->last_known ||
        p->images_failed != u->last_failed) {
        off_paint_progress(u->a, p, 0);
        u->started = 1;
        u->last_step = step;
        u->last_known = known;
        u->last_failed = p->images_failed;
    }
    return app_stopped() ? 1 : 0;
}

static int app_pdf_run_ui(app *a, int book_id, const char *title,
                          const char *author, char *msg, size_t cap)
{
    int rc;

    lr_dl_queue_add(book_id, title, author);
    rc = app_download_one_ui(a, book_id);
    if (rc == 0) {
        if (msg && cap) {
            snprintf(msg, cap, "%s", "下载完成");
        }
        return 0;
    }
    if (rc == 1) {
        if (msg && cap) {
            snprintf(msg, cap, "%s", "已暂停，可再次点按续传");
        }
        return 1;
    }
    if (msg && cap) {
        snprintf(msg, cap, "%s", "下载失败，可再次点按重试");
    }
    return -1;
}

static int app_cache_book_run(app *a, int book_id, const char *title,
                              const char *author, const char *cover,
                              int format_hint, char *msg, size_t cap)
{
    off_ui_ctx u;
    char err[240];
    int rc;
    int tries = 0;
    int is_pdf;

    if (msg && cap) {
        msg[0] = '\0';
    }
    if (a->offline) {
        if (connect_server(a, 1) == 0) {
            a->offline = 0;
        }
    }
    if (a->offline || !a->net.token[0]) {
        if (msg && cap) {
            snprintf(msg, cap, "%s", "离线，无法缓存");
        }
        return -1;
    }
    is_pdf = (format_hint == LR_OFF_FMT_PDF);
    if (!is_pdf) {
        lr_dl_item dl;

        if (lr_dl_get(book_id, &dl) == 0) {
            is_pdf = 1;
        }
    }
    if (is_pdf) {
        return app_pdf_run_ui(a, book_id, title, author, msg, cap);
    }
    memset(&u, 0, sizeof(u));
    u.a = a;
    u.pr.item.book_id = book_id;
    snprintf(u.pr.item.title, sizeof(u.pr.item.title), "%s",
             title && title[0] ? title : "书籍");
    snprintf(u.pr.stage, sizeof(u.pr.stage), "%s", "准备缓存");
    off_paint_progress(a, &u.pr, 1);
    for (;;) {
        err[0] = '\0';
        u.last_step = -1;
        u.last_known = -1;
        u.last_failed = 0;
        u.started = 0;
        rc = lr_offline_cache_book(&a->net, book_id, title, author, cover,
                                   off_progress_cb, &u, app_stopped, err,
                                   sizeof(err));
        if (rc == LR_OFFLINE_IS_PDF) {
            return app_pdf_run_ui(a, book_id, title, author, msg, cap);
        }
        if (rc == LR_OFFLINE_OK) {
            if (msg && cap) {
                snprintf(msg, cap, "%s", "缓存完成");
            }
            return 0;
        }
        if (rc == LR_OFFLINE_PARTIAL) {
            if (msg && cap) {
                snprintf(msg, cap, "部分完成：%s",
                         err[0] ? err : "部分图片失败，可再点继续");
            }
            return 1;
        }
        if (rc == LR_OFFLINE_CANCELLED) {
            if (msg && cap) {
                snprintf(msg, cap, "%s",
                         err[0] ? err : "已中断，可再次点按继续");
            }
            return 1;
        }
        if (tries == 0 && strstr(err, "过期") && connect_server(a, 3) == 0) {
            tries++;
            off_paint_progress(a, &u.pr, 0);
            continue;
        }
        lr_log("app: offline cache book %d failed: %s", book_id, err);
        lr_screen_message(&a->scr, "缓存失败", err[0] ? err : "未知错误");
        lr_screen_wait_touch(&a->scr, 3000);
        if (msg && cap) {
            snprintf(msg, cap, "缓存失败：%s", err[0] ? err : "未知错误");
        }
        return -1;
    }
}

static int open_pdf_book(app *a, lr_book *book, lr_toc *toc, lr_progress *prog)
{
    char path[700];
    int rrc;

    (void)toc;
    if (lr_dl_pdf_path(book->id, path, sizeof(path)) != 0) {
        return 0;
    }
    if (!lr_dl_has_pdf(book->id, NULL)) {
        if (a->offline) {
            lr_screen_message(&a->scr, "PDF 尚未下载", book->title);
            wait_retry(a, 5);
            return g_quit ? -1 : 0;
        }
        lr_log("app: pdf book %d \"%s\" not downloaded yet", book->id,
               book->title);
        lr_dl_queue_add(book->id, book->title, book->author);
        rrc = app_download_one_ui(a, book->id);
        if (rrc != 0) {
            return g_quit ? -1 : 0;
        }
        if (!lr_dl_has_pdf(book->id, NULL)) {
            lr_screen_message(&a->scr, "PDF 下载未完成", book->title);
            wait_retry(a, 3);
            return g_quit ? -1 : 0;
        }
    }
    install_signals();
    if (g_quit) {
        return -1;
    }
    lr_log("app: open pdf book %d \"%s\"", book->id, book->title);
    rrc = lr_pdf_run(&a->scr, a->cfg, a->offline ? NULL : &a->net, book->id,
                     book->title, path, a->offline, prog, app_stopped);
    install_signals();
    if (g_quit || app_stopped()) {
        if (prog->last_read > 0) {
            book->progress_percent = prog->progress_percent;
            book->chapter_index = 0;
            if (prog->chapter_title[0]) {
                snprintf(book->chapter_title, sizeof(book->chapter_title),
                         "%s", prog->chapter_title);
            }
            book->last_read = prog->last_read;
            a->shelf_page = 0;
            lr_cache_shelf_put(a->books, a->nbooks);
        }
        return -1;
    }
    if (rrc != 0) {
        lr_log("app: pdf view for %d ended with %d", book->id, rrc);
    }
    book->progress_percent = prog->progress_percent;
    book->chapter_index = 0;
    if (prog->chapter_title[0]) {
        snprintf(book->chapter_title, sizeof(book->chapter_title), "%s",
                 prog->chapter_title);
    }
    book->last_read = prog->last_read > 0 ? prog->last_read : app_now_ms();
    a->shelf_page = 0;
    lr_cache_shelf_put(a->books, a->nbooks);
    refresh_shelf_font(a);
    return 0;
}

#define OFF_ROW_H 150

static void off_status_line(const lr_offline_item *it, char *line, size_t cap)
{
    char s1[48];
    char s2[48];
    int pct;

    if (it->state == LR_OFF_CACHE_COMPLETE) {
        dl_fmt_size((long)it->bytes, s1, sizeof(s1));
        if (it->start_chapter > 0) {
            snprintf(line, cap, "已缓存第 %d 章起 · %s", it->start_chapter + 1,
                     s1);
        } else {
            snprintf(line, cap, "已缓存全本 · %s", s1);
        }
        return;
    }
    if (it->state == LR_OFF_CACHE_PDF_DONE) {
        dl_fmt_size((long)it->bytes, s1, sizeof(s1));
        snprintf(line, cap, "PDF 已下载 · %s", s1);
        return;
    }
    if (it->state == LR_OFF_CACHE_PDF_PARTIAL) {
        if (it->total > 0 && it->got > 0) {
            pct = (int)((long long)it->got * 100LL / (long long)it->total);
            if (pct > 99 && it->got < it->total) {
                pct = 99;
            }
            if (pct < 0) {
                pct = 0;
            }
            dl_fmt_size(it->got, s1, sizeof(s1));
            dl_fmt_size(it->total, s2, sizeof(s2));
            snprintf(line, cap, "PDF 已暂停 %d%% · %s / %s", pct, s1, s2);
        } else if (it->got > 0) {
            dl_fmt_size(it->got, s1, sizeof(s1));
            snprintf(line, cap, "PDF 部分下载 · %s", s1);
        } else if (it->pdf_state == LR_DL_FAILED) {
            snprintf(line, cap, "%s", "PDF 下载失败 · 点按重试");
        } else if (it->pdf_state == LR_DL_QUEUED) {
            snprintf(line, cap, "%s", "PDF 等待下载 · 点按开始");
        } else {
            snprintf(line, cap, "%s", "PDF 未下载 · 点按下载");
        }
        return;
    }
    if (it->state == LR_OFF_CACHE_PARTIAL) {
        dl_fmt_size((long)it->bytes, s1, sizeof(s1));
        if (it->format == LR_OFF_FMT_PDF) {
            snprintf(line, cap, "%s", "PDF 未下载 · 点按下载");
        } else if (it->chapters_total > 0) {
            if (it->chapters_done >= it->chapters_total &&
                it->images_failed == 0) {
                if (it->start_chapter > 0) {
                    snprintf(line, cap, "已缓存第 %d 章起 · 点按继续缓存前面",
                             it->start_chapter + 1);
                } else {
                    snprintf(line, cap, "%s", "已缓存全本 · 点按完成");
                }
            } else {
                snprintf(line, cap, "部分缓存 %d/%d 章 · %s",
                         it->chapters_done, it->chapters_total, s1);
            }
        } else {
            snprintf(line, cap, "部分缓存 · %s", s1);
        }
        return;
    }
    if (it->format == LR_OFF_FMT_PDF) {
        snprintf(line, cap, "%s", "PDF 未下载 · 点按下载");
    } else if (it->has_cache) {
        snprintf(line, cap, "%s", "未缓存 · 点按继续");
    } else {
        snprintf(line, cap, "%s", "未缓存 · 点按缓存");
    }
}

static void off_paint_manager(app *a, const lr_offline_item *items, int n,
                              int page, int rows_per, int confirm_id,
                              const char *notice, int full)
{
    lr_screen *scr = &a->scr;
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &scr->cv;
    lr_font *f = scr->font;
    lr_font *sf = small_font_of(a);
    lr_font *bf = shelf_font_of(a);
    int w = scr->fb.w;
    int h = scr->fb.h;
    int asc = lr_font_ascent(f);
    int desc = lr_font_descent(f);
    int basc = lr_font_ascent(bf);
    int bdesc = lr_font_descent(bf);
    int sasc = lr_font_ascent(sf);
    int sdesc = lr_font_descent(sf);
    int header_base = 24 + (64 - asc - desc) / 2 + asc;
    int header_small_base = 24 + (64 - sasc - sdesc) / 2 + sasc;
    int i;
    char line[260];
    char s1[48];

    lr_canvas_set_ink(c, th->paper);
    lr_canvas_clear(c, th->paper);
    lr_canvas_fill_rect(c, 32, 24, 140, 64, th->muted);
    lr_canvas_fill_rect(c, 35, 27, 134, 58, th->paper);
    lr_canvas_set_ink(c, th->ink);
    lr_draw_fit_center(c, f, 102, header_base, 120, "返回");
    lr_canvas_set_ink(c, th->ink);
    lr_draw_fit(c, f, 200, header_base, w - 500, "离线缓存");
    {
        int done = 0;

        for (i = 0; i < n; i++) {
            if (items[i].state == LR_OFF_CACHE_COMPLETE ||
                items[i].state == LR_OFF_CACHE_PDF_DONE) {
                done++;
            }
        }
        dl_fmt_size((long)lr_offline_total_bytes(), s1, sizeof(s1));
        snprintf(line, sizeof(line), "已缓存 %d 本 · 共占 %s", done, s1);
        lr_canvas_set_ink(c, lr_theme_subink(th));
        lr_draw_fit_right(c, sf, w - 32, header_small_base, 520, line);
    }
    lr_canvas_hline(c, 0, 104, w, 2, th->muted);

    if (n <= 0) {
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit_center(c, f, w / 2, h / 2 - 30, w - 160,
                           "暂无可缓存的书籍");
        lr_canvas_set_ink(c, lr_theme_subink(th));
        lr_draw_fit_center(c, f, w / 2, h / 2 + 40, w - 160,
                           "联网刷新书架后，点条目缓存当前章起");
    }
    for (i = 0; i < rows_per; i++) {
        int idx = page * rows_per + i;
        const lr_offline_item *it;
        int ry;
        int bx;
        int by;
        const char *label;

        if (idx >= n) {
            break;
        }
        it = &items[idx];
        ry = 124 + i * OFF_ROW_H;
        lr_canvas_fill_rect(c, 32, ry, w - 64, OFF_ROW_H - 16, th->muted);
        lr_canvas_fill_rect(c, 35, ry + 3, w - 70, OFF_ROW_H - 22, th->paper);
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit(c, f, 56, ry + 58, w - 56 - 250 - 40, it->title);
        off_status_line(it, line, sizeof(line));
        lr_canvas_set_ink(c, lr_theme_subink(th));
        lr_draw_fit(c, sf, 56, ry + 104, w - 56 - 250 - 40, line);
        bx = w - 32 - 200;
        by = ry + 37;
        lr_canvas_fill_rect(c, bx, by, 200, 60, th->muted);
        lr_canvas_fill_rect(c, bx + 3, by + 3, 194, 54, th->paper);
        if (it->has_cache) {
            label = (confirm_id == it->book_id) ? "确认删除" : "删除";
        } else {
            label = "缓存";
        }
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit_center(c, bf, bx + 100,
                           by + (60 - basc - bdesc) / 2 + basc, 180, label);
    }
    if (notice && notice[0]) {
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit_center(c, sf, w / 2, h - 44, w - 80, notice);
    } else {
        lr_canvas_set_ink(c, lr_theme_subink(th));
        lr_draw_fit_center(c, sf, w / 2, h - 44, w - 80,
                           "点条目缓存/继续 · 点两次删除 · 左右滑翻页 · 长按返回");
    }
    lr_screen_present(scr, full);
}

static int app_offline_screen(app *a)
{
    int page = 0;
    int confirm_id = -1;
    char notice[240] = "";
    int updates = 0;
    int first = 1;
    int local = 0;

    for (;;) {
        lr_offline_item *items = NULL;
        int n;
        int rows_per = (a->scr.fb.h - 190) / OFF_ROW_H;
        int maxpage;

        if (g_quit || app_stopped()) {
            return 0;
        }
        if (rows_per < 1) {
            rows_per = 1;
        }
        n = lr_offline_list(a->books, a->nbooks, &items);
        maxpage = n > 0 ? (n - 1) / rows_per : 0;
        if (page > maxpage) {
            page = maxpage;
        }
        if (page < 0) {
            page = 0;
        }
        if (first) {
            off_paint_manager(a, items, n, page, rows_per, confirm_id, notice,
                              1);
            first = 0;
        } else {
            int full = 0;

            if (local) {
                full = lr_refresh_local_full(&updates, app_refresh_every(a));
            } else {
                updates = 0;
                full = 1;
            }
            off_paint_manager(a, items, n, page, rows_per, confirm_id, notice,
                              full);
        }
        local = 0;

        /* Wait inside this loop until something actually changes. A 500 ms
         * timeout must not repaint the manager page: full-screen e-ink
         * refreshes every half second looked like a flickering screen. */
        for (;;) {
            lr_touch_ev ev;
            int got;
            int changed = 0;

            if (g_quit || app_stopped()) {
                free(items);
                return 0;
            }
            got = lr_touch_wait(&a->scr.touch, 500, &ev);
            if (got < 0) {
                free(items);
                return 0;
            }
            if (!got) {
                continue;
            }
            if (ev.kind == LR_GESTURE_SWIPE_LEFT) {
                local = 1;
                if (page < maxpage) {
                    page++;
                    changed = 1;
                }
                if (confirm_id != -1 || notice[0]) {
                    confirm_id = -1;
                    notice[0] = '\0';
                    changed = 1;
                }
            } else if (ev.kind == LR_GESTURE_SWIPE_RIGHT) {
                local = 1;
                if (page > 0) {
                    page--;
                    changed = 1;
                }
                if (confirm_id != -1 || notice[0]) {
                    confirm_id = -1;
                    notice[0] = '\0';
                    changed = 1;
                }
            } else if (ev.kind == LR_GESTURE_TAP) {
                int idx = -1;
                int row = -1;
                int start = 0;

                if (ev.y < 100 && ev.x < 220) {
                    free(items);
                    return 0;
                }
                if (ev.y >= 124) {
                    row = (ev.y - 124) / OFF_ROW_H;
                    if (row >= 0 && row < rows_per) {
                        idx = page * rows_per + row;
                        if (idx >= n) {
                            idx = -1;
                        }
                    }
                }
                if (idx >= 0) {
                    lr_offline_item *it = &items[idx];
                    int ry = 124 + row * OFF_ROW_H;
                    int bx = a->scr.fb.w - 32 - 200;
                    int by = ry + 37;

                    if (ev.x >= bx && ev.x < bx + 200 && ev.y >= by &&
                        ev.y < by + 60) {
                        if (it->has_cache) {
                            local = 1;
                            if (confirm_id == it->book_id) {
                                lr_cache_book_remove_content(it->book_id);
                                confirm_id = -1;
                                snprintf(notice, sizeof(notice), "%s",
                                         "已删除缓存");
                            } else {
                                confirm_id = it->book_id;
                                notice[0] = '\0';
                            }
                            changed = 1;
                        } else {
                            start = 1;
                        }
                    } else if (ev.y >= ry &&
                               ev.y < ry + OFF_ROW_H - 16) {
                        start = 1;
                    } else if (confirm_id != -1) {
                        local = 1;
                        confirm_id = -1;
                        changed = 1;
                    }
                    if (start) {
                        int id = it->book_id;
                        int fmt = it->format;

                        local = 1;
                        confirm_id = -1;
                        notice[0] = '\0';
                        if (it->state == LR_OFF_CACHE_COMPLETE ||
                            it->state == LR_OFF_CACHE_PDF_DONE) {
                            snprintf(notice, sizeof(notice), "%s",
                                     it->state == LR_OFF_CACHE_COMPLETE &&
                                             it->start_chapter > 0
                                         ? "已缓存当前章起，可在书架打开"
                                         : "已缓存全本，可在书架打开");
                        } else {
                            char title[LR_BOOK_TITLE];
                            char author[LR_BOOK_AUTHOR];
                            char cover[256];
                            char msg[240];
                            int brc;

                            snprintf(title, sizeof(title), "%s", it->title);
                            snprintf(author, sizeof(author), "%s",
                                     it->author);
                            snprintf(cover, sizeof(cover), "%s", it->cover);
                            free(items);
                            items = NULL;
                            local = 0;
                            msg[0] = '\0';
                            brc = app_cache_book_run(a, id, title, author,
                                                     cover, fmt, msg,
                                                     sizeof(msg));
                            if (msg[0]) {
                                snprintf(notice, sizeof(notice), "%s", msg);
                            } else if (brc == 0) {
                                snprintf(notice, sizeof(notice), "%s",
                                         "缓存完成");
                            }
                            if (app_stopped()) {
                                return 0;
                            }
                        }
                        changed = 1;
                    }
                } else if (confirm_id != -1) {
                    local = 1;
                    confirm_id = -1;
                    changed = 1;
                }
            }
            if (changed) {
                break;
            }
            local = 0;
        }
        free(items);
    }
}

static int app_qp_offline(void *ctx)
{
    app *a = ctx;

    if (a) {
        app_offline_screen(a);
    }
    return 0;
}

/* Settings -> 返回 Kindle: quit the app cleanly so lightreader.sh restarts
 * the system UI and exits 0 (no log screen). */
static void app_qp_exit_kindle(void *ctx)
{
    (void)ctx;
    lr_log("app: exit to Kindle requested");
    g_quit = 1;
    lr_reader_request_stop();
}

/* Settings -> 重新启动轻阅读: leave cleanly with LR_RESTART_CODE so the
 * launcher restarts the binary immediately while keeping the GUI stopped. */
static void app_qp_restart(void *ctx)
{
    (void)ctx;
    lr_log("app: restart requested");
    g_restart = 1;
    g_quit = 1;
    lr_reader_request_stop();
}

static int open_book_screen(app *a, lr_book *book)
{
    lr_progress prog;
    lr_toc toc;
    lr_book_session session;
    int chapter;

    memset(&prog, 0, sizeof(prog));
    {
        lr_progress local;
        int have_local = lr_cache_progress_get(book->id, &local) == 0;

        if (a->offline) {
            if (have_local) {
                prog = local;
                lr_log("app: progress for %d from cache (ch %d)", book->id,
                       prog.chapter_index);
            }
        } else if (have_local && local.pending) {
            /* Offline work wins over an older server row; try once more to
             * push it before reading. */
            a->err[0] = '\0';
            if (lr_api_progress_put(&a->net, book->id, &local, 1, NULL,
                                    a->err, sizeof(a->err)) == 0) {
                local.pending = 0;
                local.last_read = app_now_ms();
                lr_cache_progress_put(book->id, &local);
                book->chapter_index = local.chapter_index;
                book->progress_percent = local.progress_percent;
                snprintf(book->chapter_title, sizeof(book->chapter_title),
                         "%s", local.chapter_title);
                book->last_read = local.last_read;
                lr_cache_shelf_put(a->books, a->nbooks);
                lr_log("app: pending progress for %d pushed (ch %d)",
                       book->id, local.chapter_index);
            } else {
                lr_log("app: progress for %d stays local: %s", book->id,
                       a->err);
            }
            prog = local;
        } else if (lr_api_progress_get(&a->net, book->id, &prog, a->err,
                                       sizeof(a->err)) == 0) {
            lr_cache_progress_put(book->id, &prog);
        } else {
            lr_log("app: progress for %d: %s", book->id, a->err);
            /* A 401 here has one fix: log in again, ask once more. */
            if (strstr(a->err, "过期") && connect_server(a, 3) == 0 &&
                lr_api_progress_get(&a->net, book->id, &prog, a->err,
                                    sizeof(a->err)) == 0) {
                lr_cache_progress_put(book->id, &prog);
            } else if (have_local) {
                prog = local;
            } else {
                memset(&prog, 0, sizeof(prog));
            }
        }
    }

    if (a->offline) {
        if (lr_cache_toc_get(book->id, &toc) != 0) {
            lr_log("app: offline and no cached toc for %d", book->id);
            lr_screen_message(&a->scr, "目录尚未缓存", book->title);
            wait_retry(a, 5);
            return g_quit ? -1 : 0;
        }
        lr_log("app: toc for %d from cache (%d chapters)", book->id,
               toc.count);
    } else {
        for (;;) {
            lr_screen_message(&a->scr, "正在加载目录", book->title);
            a->err[0] = '\0';
            if (lr_api_toc(&a->net, book->id, &toc, a->err,
                           sizeof(a->err)) == 0) {
                lr_cache_toc_put(book->id, &toc);
                break;
            }
            lr_log("app: toc for %d: %s", book->id, a->err);
            if (strstr(a->err, "过期") && connect_server(a, 3) == 0) {
                continue;
            }
            if (lr_cache_toc_get(book->id, &toc) == 0) {
                lr_log("app: toc for %d from cache after error "
                       "(%d chapters)", book->id, toc.count);
                break;
            }
            lr_screen_message(&a->scr, "目录加载失败", a->err);
            wait_retry(a, 10);
            return g_quit ? -1 : 0;
        }
    }
    if (is_pdf_format(toc.format)) {
        int prc = open_pdf_book(a, book, &toc, &prog);

        lr_api_toc_free(&toc);
        return prc;
    }
    if (toc.count <= 0) {
        lr_screen_message(&a->scr, "目录为空", book->title);
        wait_retry(a, 5);
        lr_api_toc_free(&toc);
        return g_quit ? -1 : 0;
    }

    memset(&session, 0, sizeof(session));
    session.net = &a->net;
    session.id = book->id;
    session.offline = a->offline;
    snprintf(session.title, sizeof(session.title), "%s", book->title);
    session.toc = &toc;

    chapter = prog.chapter_index;
    if (chapter < 0) {
        chapter = 0;
    }
    if (chapter >= toc.count) {
        chapter = toc.count > 0 ? toc.count - 1 : 0;
    }

    for (;;) {
        int picked;
        int rrc;

        install_signals();
        if (g_quit) {
            break;
        }
        /* Open straight at the saved chapter and percentage, like the App
         * does. The TOC is reached from the reader menu; the menu's back
         * icon returns here directly. */
        rrc = lr_reader_run_book(a->cfg, &a->scr, &session, &prog);
        chapter = prog.chapter_index;
        install_signals();
        if (g_quit || lr_reader_stopped()) {
            break;
        }
        if (rrc != LR_READER_TO_TOC) {
            break;
        }
        picked = toc_screen(a, &session, chapter);
        if (picked < 0) {
            break;
        }
        prog.chapter_index = picked;
        prog.chapter_percent = 0;
        chapter = picked;
    }

    if (g_quit || lr_reader_stopped()) {
        if (prog.last_read > 0) {
            book->progress_percent = prog.progress_percent;
            book->chapter_index = prog.chapter_index;
            snprintf(book->chapter_title, sizeof(book->chapter_title), "%s",
                     prog.chapter_title);
            book->last_read = prog.last_read;
            a->shelf_page = 0;
            lr_cache_shelf_put(a->books, a->nbooks);
        }
        lr_api_toc_free(&toc);
        return -1;
    }

    refresh_shelf_font(a);
    book->progress_percent = prog.progress_percent;
    book->chapter_index = prog.chapter_index;
    snprintf(book->chapter_title, sizeof(book->chapter_title), "%s",
             prog.chapter_title);
    book->last_read = prog.last_read > 0 ? prog.last_read : app_now_ms();
    a->shelf_page = 0;
    lr_cache_shelf_put(a->books, a->nbooks);
    lr_log("app: book %d last_read=%lld", book->id, (long long)book->last_read);
    lr_api_toc_free(&toc);
    return 0;
}

/* ---- startup ---------------------------------------------------------- */

/* Shelf folders are a filter, not a requirement: a server that answers 404
 * (or an offline start) simply leaves the shelf unfiltered. */
static void load_folders(app *a)
{
    lr_folder *folders = NULL;
    int count = 0;

    lr_api_folders_free(a->folders);
    a->folders = NULL;
    a->nfolders = 0;
    a->folder_sel = -1;
    if (a->offline) {
        return;
    }
    if (lr_api_shelf_folders(&a->net, &folders, &count, a->err,
                             sizeof(a->err)) != 0) {
        lr_log("app: shelf folders: %s", a->err);
        return;
    }
    a->folders = folders;
    a->nfolders = count;
    lr_log("app: shelf has %d folder(s)", count);
}

static int load_shelf(app *a)
{
    lr_screen_message(&a->scr, "正在加载书架", a->cfg->server);
    a->err[0] = '\0';
    if (lr_api_bookshelf(&a->net, &a->books, &a->nbooks, a->err,
                         sizeof(a->err)) != 0) {
        lr_log("app: shelf failed: %s", a->err);
        return -1;
    }
    a->shelf_page = 0;
    lr_log("app: shelf has %d books", a->nbooks);
    reset_covers(a);
    load_folders(a);
    sort_shelf(a);
    return 0;
}

/* Re-reads the shelf after the management screens changed it, without the
 * loading screen. The selected folder filter survives when it still exists. */
static int reload_shelf_quiet(app *a)
{
    lr_book *books = NULL;
    int n = 0;
    int want = a->folder_sel;

    if (a->offline) {
        return -1;
    }
    a->err[0] = '\0';
    if (lr_api_bookshelf(&a->net, &books, &n, a->err, sizeof(a->err)) != 0) {
        if (!(strstr(a->err, "过期") && connect_server(a, 3) == 0)) {
            return -1;
        }
        a->err[0] = '\0';
        if (lr_api_bookshelf(&a->net, &books, &n, a->err, sizeof(a->err)) !=
            0) {
            return -1;
        }
    }
    lr_api_books_free(a->books);
    a->books = books;
    a->nbooks = n;
    lr_cache_shelf_put(a->books, a->nbooks);
    reset_covers(a);
    load_folders(a);
    if (want >= 0) {
        int i;
        int found = 0;

        for (i = 0; i < a->nfolders; i++) {
            if (a->folders[i].id == want) {
                found = 1;
            }
        }
        if (found) {
            a->folder_sel = want;
        }
    }
    sort_shelf(a);
    lr_log("app: shelf reloaded (%d books)", a->nbooks);
    return 0;
}

/* Bring every shelf row's reading position up to date in both directions:
 *  - a local pending=1 cache entry is forced to the server (offline/early
 *    reads win over an older server row), then cleared and re-cached;
 *  - every other book fetches GET /api/books/{id}/progress, so a position
 *    saved on another device updates the shelf row, last_read (shelf order)
 *    and the local cache even before the book is opened.
 * The shelf array is updated in place and never reallocated/sorted here: the
 * quick panel can be opened from inside the reader, where open_book_screen
 * still holds a pointer to one of its entries. Sorting waits for a safe
 * screen boundary (shelf_screen). */
static void sync_pending_progress(app *a)
{
    int i;
    int updated = 0;

    if (!a || !a->books || a->nbooks <= 0) {
        return;
    }
    for (i = 0; i < a->nbooks; i++) {
        lr_book *b = &a->books[i];
        lr_progress p;
        char err[256];
        int have_local = lr_cache_progress_get(b->id, &p) == 0;
        int retry = 0;

        if (have_local && p.pending) {
            err[0] = '\0';
            if (lr_api_progress_put(&a->net, b->id, &p, 1, &retry, err,
                                    sizeof(err)) == 0) {
                p.pending = 0;
                p.last_read = app_now_ms();
                lr_cache_progress_put(b->id, &p);
                b->chapter_index = p.chapter_index;
                b->progress_percent = p.progress_percent;
                snprintf(b->chapter_title, sizeof(b->chapter_title), "%s",
                         p.chapter_title);
                b->last_read = p.last_read;
                updated = 1;
                lr_log("app: pushed pending progress for %d (ch %d, %.1f%%)",
                       b->id, p.chapter_index, p.progress_percent);
            } else {
                /* Keep the local position visible/ordered even if the push
                 * failed; the pending flag remains for a later retry. */
                b->chapter_index = p.chapter_index;
                b->progress_percent = p.progress_percent;
                snprintf(b->chapter_title, sizeof(b->chapter_title), "%s",
                         p.chapter_title);
                if (p.last_read > 0) {
                    b->last_read = p.last_read;
                }
                updated = 1;
                lr_log("app: pending progress for %d not pushed: %s", b->id,
                       err);
            }
            continue;
        }

        /* No local pending write: the server is authoritative. */
        {
            lr_progress sp;
            int has_row;

            memset(&sp, 0, sizeof(sp));
            err[0] = '\0';
            if (lr_api_progress_get(&a->net, b->id, &sp, err,
                                    sizeof(err)) != 0) {
                lr_log("app: progress for %d: %s", b->id, err);
                continue;
            }
            has_row = sp.last_read > 0 || sp.chapter_index > 0 ||
                      sp.chapter_title[0] || sp.chapter_percent > 0 ||
                      sp.progress_percent > 0 || sp.in_bookshelf;
            sp.pending = 0;
            if (has_row) {
                lr_cache_progress_put(b->id, &sp);
                b->chapter_index = sp.chapter_index;
                b->progress_percent = sp.progress_percent;
                snprintf(b->chapter_title, sizeof(b->chapter_title), "%s",
                         sp.chapter_title);
                if (sp.last_read > 0) {
                    b->last_read = sp.last_read;
                }
                b->in_bookshelf = sp.in_bookshelf;
                updated = 1;
            } else if (have_local) {
                /* Server says there is no progress row (404); clear stale
                 * cached data, but keep whatever the shelf list reported. */
                lr_cache_progress_put(b->id, &sp);
            }
        }
    }
    if (updated) {
        lr_cache_shelf_put(a->books, a->nbooks);
    }
}

/* Retries up to `attempts` times (each failure waits 10 s for Wi-Fi, or the
 * user long-presses to stop waiting). A fresh Kindle often starts the app
 * before Wi-Fi is up, so the first start without a cache gets 10 tries; once
 * a cached shelf exists one try is enough and the app goes offline instead. */
static int connect_server(app *a, int attempts)
{
    int attempt;

    if (a->skip_login_once && a->net.token[0]) {
        a->skip_login_once = 0;
        return 0;
    }
    for (attempt = 1; attempt <= attempts; attempt++) {
        lr_screen_message(&a->scr, "正在登录", a->cfg->user);
        a->err[0] = '\0';
        if (lr_api_login(&a->net, a->cfg->user, a->cfg->pass,
                         a->err, sizeof(a->err)) == 0) {
            return 0;
        }
        lr_log("app: login attempt %d/%d failed: %s", attempt, attempts,
               a->err);
        if (strstr(a->err, "HTTP 400")) {
            lr_screen_message(&a->scr, "登录失败：检查 config.ini", a->err);
        } else {
            lr_screen_message(&a->scr, "登录失败", a->err);
        }
        if (attempt >= attempts) {
            break;
        }
        if (!wait_retry(a, 10) || g_quit) {
            return -1;
        }
    }
    return -1;
}

/* ---- entry ------------------------------------------------------------ */

static int app_qp_sync(void *ctx, char *msg, size_t cap)
{
    app *a = ctx;

    if (lr_hw_wifi_enabled() == 0) {
        snprintf(msg, cap, "%s", "飞行模式已开启");
        return -1;
    }
    a->err[0] = '\0';
    if (lr_api_login(&a->net, a->cfg->user, a->cfg->pass, a->err,
                     sizeof(a->err)) != 0) {
        snprintf(msg, cap, "同步失败：%s",
                 a->err[0] ? a->err : "无法连接服务器");
        return -1;
    }
    a->offline = 0;
    sync_pending_progress(a);
    if (a->shelf_dirty != 1) {
        a->shelf_dirty = 2;
    }
    snprintf(msg, cap, "%s", "同步完成");
    return 0;
}

static int app_qp_apply_account(void *ctx, char *msg, size_t cap)
{
    app *a = ctx;

    if (lr_net_init(&a->net, a->cfg->server, "", a->cfg->connect_timeout,
                    a->cfg->read_timeout) != 0) {
        snprintf(msg, cap, "%s", "服务器地址无效");
        return -1;
    }
    lr_net_set_tls(&a->net, a->cfg->insecure_tls, a->cfg->tls_ca);
    a->err[0] = '\0';
    if (lr_api_login(&a->net, a->cfg->user, a->cfg->pass, a->err,
                     sizeof(a->err)) != 0) {
        snprintf(msg, cap, "登录失败：%s",
                 a->err[0] ? a->err : "无法连接服务器");
        return -1;
    }
    a->offline = 0;
    a->shelf_dirty = 1;
    snprintf(msg, cap, "%s", "已保存并重新登录");
    return 0;
}

int lr_app_run(lr_config *cfg)
{
    app a;
    int rc = 0;
    int shelf_loaded = 0;

    memset(&a, 0, sizeof(a));
    a.cfg = cfg;
    a.folder_sel = -1; /* all books, never a folder with id 0 */

    rc = lr_screen_open(&a.scr, cfg);
    if (rc != 0) {
        return rc;
    }
    install_signals();
    lr_power_init(&a.scr, cfg);

    if (a.scr.no_cjk) {
        lr_screen_message(&a.scr, "No Chinese font",
                          "copy a .ttf to lightreader/fonts");
        lr_screen_wait_touch(&a.scr, 30000);
        rc = 6;
        goto done;
    }

    a.shelf_px = shelf_px_for(cfg->font_size);
    a.shelf_font = lr_font_open(a.scr.font_path, a.shelf_px);
    if (!a.shelf_font) {
        lr_log("app: shelf font at %d px failed; using reading font",
               a.shelf_px);
        a.shelf_px = cfg->font_size;
    }
    a.small_px = small_px_for(cfg->font_size);
    a.small_font = lr_font_open(a.scr.font_path, a.small_px);
    a.shelf_small_px = shelf_small_px_for(a.shelf_px);
    a.shelf_small_font = lr_font_open(a.scr.font_path, a.shelf_small_px);

    if (!a.scr.touch_open) {
        lr_screen_message(&a.scr, "无法打开触摸屏", cfg->touch_device);
        lr_screen_wait_touch(&a.scr, 15000);
        rc = 5;
        goto done;
    }

    {
        char token[256];
        int logged = 0;

        token[0] = '\0';
        if (cfg->server[0] == '\0' || cfg->user[0] == '\0' ||
            cfg->pass[0] == '\0') {
            int lr;

            lr_log("app: config incomplete; showing login screen (%s)",
                   lr_data_path("config.ini"));
            lr = lr_login_show(&a.scr, cfg, lr_data_path("config.ini"),
                               "登录", 0, token, sizeof(token), app_stopped);
            if (lr != 1) {
                rc = lr < 0 ? 0 : 7;
                goto done;
            }
            logged = 1;
        }

        if (lr_net_init(&a.net, cfg->server, logged ? token : "",
                        cfg->connect_timeout, cfg->read_timeout) != 0) {
            int lr;

            lr_log("app: invalid saved server; showing login screen");
            lr = lr_login_show(&a.scr, cfg, lr_data_path("config.ini"),
                               "登录", 0, token, sizeof(token), app_stopped);
            if (lr != 1) {
                rc = lr < 0 ? 0 : 8;
                goto done;
            }
            logged = 1;
            if (lr_net_init(&a.net, cfg->server, token,
                            cfg->connect_timeout, cfg->read_timeout) != 0) {
                lr_screen_message(&a.scr, "服务器地址无效", cfg->server);
                lr_screen_wait_touch(&a.scr, 30000);
                rc = 8;
                goto done;
            }
        }
        lr_net_set_tls(&a.net, cfg->insecure_tls, cfg->tls_ca);
        if (logged && a.net.token[0]) {
            a.skip_login_once = 1;
        }
    }

    {
        lr_quick_hooks qh;

        memset(&qh, 0, sizeof(qh));
        qh.ctx = &a;
        qh.sync = app_qp_sync;
        qh.apply_account = app_qp_apply_account;
        qh.stopped = app_stopped;
        qh.open_offline = app_qp_offline;
        qh.exit_kindle = app_qp_exit_kindle;
        qh.restart = app_qp_restart;
        lr_quickpanel_init(&a.scr, cfg, lr_data_path("config.ini"), &qh);
    }

    {
        lr_book *cached = NULL;
        int ncached = 0;
        int have_cache = lr_cache_shelf_get(&cached, &ncached) == 0;

        if (connect_server(&a, have_cache ? 1 : 10) != 0) {
            if (have_cache) {
                a.books = cached;
                a.nbooks = ncached;
                a.offline = 1;
                shelf_loaded = 1;
                lr_log("app: offline; shelf from cache (%d books)", ncached);
            } else {
                rc = 9;
                goto done;
            }
        } else {
            free(cached);
        }
    }

    for (;;) {
        int sel;

        install_signals();
        if (g_quit) {
            break;
        }
        if (!shelf_loaded) {
            if (load_shelf(&a) != 0) {
                /* An expired token is the one failure a fresh login fixes. */
                if (strstr(a.err, "过期") && connect_server(&a, 3) == 0) {
                    continue;
                }
                if (lr_cache_shelf_get(&a.books, &a.nbooks) == 0) {
                    a.offline = 1;
                    a.folder_sel = -1;
                    a.nfolders = 0;
                    shelf_loaded = 1;
                    lr_log("app: offline; shelf from cache (%d books)",
                           a.nbooks);
                    continue;
                }
                lr_screen_message(&a.scr, "书架读取失败", a.err);
                if (!wait_retry(&a, 10)) {
                    break;
                }
                continue;
            }
            lr_cache_shelf_put(a.books, a.nbooks);
            a.offline = 0;
            shelf_loaded = 1;
            sync_pending_progress(&a);
        }

        sel = shelf_screen(&a);
        if (g_quit) {
            break;
        }
        if (sel == -1) {
            break;
        }
        if (sel == -2) {
            lr_api_books_free(a.books);
            a.books = NULL;
            a.nbooks = 0;
            shelf_loaded = 0;
            if (a.offline) {
                /* The 刷新 button is also the "reconnect" button while
                 * offline: one quick login attempt, and on failure go
                 * straight back to the cached shelf instead of a long retry
                 * loop. */
                a.offline = 0;
                if (connect_server(&a, 1) == 0) {
                    lr_log("app: back online");
                } else {
                    lr_log("app: reconnect failed, staying offline");
                    if (lr_cache_shelf_get(&a.books, &a.nbooks) == 0) {
                        a.offline = 1;
                        a.folder_sel = -1;
                        a.nfolders = 0;
                        shelf_loaded = 1;
                    }
                }
            }
            continue;
        }
        if (sel < 0 || sel >= a.nbooks) {
            continue;
        }

        if (open_book_screen(&a, &a.books[sel]) != 0) {
            break;
        }
    }

done:
    if (a.scr.canvas && !g_restart) {
        lr_canvas_clear(&a.scr.cv, 255);
        lr_screen_present(&a.scr, 1);
    }
    {
        int i;

        for (i = 0; i < APP_COVERS; i++) {
            lr_image_free(&a.covers[i].img);
        }
    }
    lr_api_folders_free(a.folders);
    lr_api_books_free(a.books);
    lr_api_books_free(a.lib_books);
    lr_api_repo_folders_free(a.repo_folders);
    lr_api_public_free(a.pub_libs);
    lr_api_public_free(a.lib_folders);
    free(a.shelf_sel);
    if (a.shelf_font) {
        lr_font_close(a.shelf_font);
        a.shelf_font = NULL;
    }
    if (a.small_font) {
        lr_font_close(a.small_font);
        a.small_font = NULL;
    }
    if (a.shelf_small_font) {
        lr_font_close(a.shelf_small_font);
        a.shelf_small_font = NULL;
    }
    lr_power_shutdown();
    lr_screen_close(&a.scr);
    if (g_restart) {
        return LR_RESTART_CODE;
    }
    return rc;
}
