#include "reader.h"

#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "cache.h"
#include "html.h"
#include "image.h"
#include "screen.h"
#include "text.h"
#include "theme.h"

typedef enum {
    RM_PAGE = 0,
    RM_MENU,
    RM_SETTINGS,
    RM_BOOKMARKS
} rmode;

typedef struct {
    int x;
    int y;
    int w;
    int h;
} irect;

/* A decoded illustration, keyed by the byte offset of its marker in st->text:
 * offsets survive a relayout, so changing the font size never downloads or
 * decodes the same image twice. Only READER_IMG_KEEP bitmaps stay in RAM; a
 * chapter with 50 plates would otherwise hold 50 full-page greyscales. */
#define READER_IMG_KEEP 6

typedef struct {
    size_t pos;
    char src[LR_IMG_SRC];
    lr_image img;
    int loaded; /* 0 not tried yet, 1 decoded, -1 failed */
    long used;  /* eviction order among decoded bitmaps */
} rimage;

enum {
    STYLE_FONT = 1,
    STYLE_LINE,
    STYLE_MARGIN_H,
    STYLE_MARGIN_V,
    STYLE_LEFT,
    STYLE_JUSTIFY,
    STYLE_THEME_PREV,
    STYLE_THEME_NEXT
};

typedef struct {
    lr_config *cfg;
    lr_screen *scr;

    char *text;
    size_t text_len;
    lr_layout lay;
    char title[LR_TOC_TITLE];

    int width;
    int indent;
    int line_h;
    int ascent;
    int descent;
    int header_base;
    int body_top;
    int body_h;
    int sep_top;
    int footer_base;
    int lines_per_page;

    int page;
    int turns;

    lr_book_session *book;
    lr_progress *prog;
    int chapter;
    int saved_chapter; /* last position accepted by the server / local only */
    int saved_page;
    long long saved_ms;
    long long retry_at_ms; /* server throttle (or failure) backoff */

    rmode mode;
    int go_toc; /* menu "目录" asks the caller to show the TOC */
    char notice[512];
    long long notice_until;
    lr_bookmark *bms;
    int nbms;
    int bm_page;
    int bm_manage;

    rimage *imgs;
    int nimgs;
    int img_wait; /* a page asked for a bitmap that is not loaded yet */
    int img_load; /* the second paint may block on the network */
    long img_tick; /* last-used clock for bitmap eviction */
} rstate;

static void repaint_view(rstate *st, int full);
static int change_style(rstate *st, int key, int delta);
static int open_chapter(rstate *st, int idx, double pct);

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* text.c deliberately knows nothing about fonts; this is the bridge. */
static int reader_advance(void *ctx, uint32_t cp)
{
    return lr_font_advance((lr_font *)ctx, cp);
}

static void sleep_ms(int ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static long long now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
}

static void compute_metrics(rstate *st)
{
    int gap = st->line_h / 3;
    int h = st->scr->fb.h;

    st->ascent = lr_font_ascent(st->scr->font);
    st->descent = lr_font_descent(st->scr->font);
    st->width = st->scr->fb.w - 2 * st->cfg->margin_h;

    st->header_base = st->cfg->margin_v + st->ascent;
    st->body_top = st->cfg->margin_v + st->line_h + gap;
    st->footer_base = h - st->cfg->margin_v - st->descent;
    st->sep_top = st->body_top - gap / 2;

    st->body_h = (st->footer_base - st->ascent - gap) - st->body_top;
    if (st->body_h < st->line_h) {
        st->body_h = st->line_h;
    }
    st->lines_per_page = st->body_h / st->line_h;
    if (st->lines_per_page < 1) {
        st->lines_per_page = 1;
    }
}

/* ---- progress ---------------------------------------------------------- */

/* The App's reader reports cur / (total - 1) as a 0..1 fraction, then its
 * saveProgress sends chapter_percent as that fraction * 100 rounded to one
 * decimal (0..100). The server stores it verbatim (real rows are 77.3, not
 * 0.773) and the App restores with page = round(percent / 100 * (total - 1)).
 * progress_percent is the whole book, also 0..100. */
static double chapter_fraction(const rstate *st)
{
    if (st->lay.npages <= 0) {
        return 0;
    }
    if (st->lay.npages == 1) {
        return 1;
    }
    return (double)st->page / (double)(st->lay.npages - 1);
}

static double chapter_percent_value(const rstate *st)
{
    double pct = chapter_fraction(st) * 100.0;
    long long tenths = (long long)(pct * 10.0 + 0.5);

    return (double)tenths / 10.0;
}

static double global_percent(const rstate *st)
{
    int n;

    if (!st->book || !st->book->toc || st->book->toc->count <= 0) {
        return chapter_percent_value(st);
    }
    n = st->book->toc->count;
    return ((double)st->chapter + chapter_fraction(st)) * 100.0 / (double)n;
}

/* A 401 anywhere (progress put, chapter fetch) means the token expired: log in
 * again with the credentials from config.ini, like the App does. */
static int relogin(rstate *st, char *err, size_t cap)
{
    if (!st->book || !st->book->net) {
        snprintf(err, cap, "no server connection");
        return -1;
    }
    err[0] = '\0';
    return lr_api_login(st->book->net, st->cfg->user, st->cfg->pass, err, cap);
}

/* Debounced on page turns, forced on chapter changes and when leaving.
 * The server throttles normal saves to one per 30 s and still answers HTTP
 * 200 with saved:false, so only an accepted save marks the page as synced.
 * A forced save (sent with "force":true, like the App on exit) goes through
 * even inside that window. */
static void save_progress(rstate *st, int force)
{
    lr_progress p;
    char err[256];
    char lerr[200];
    long long now;
    int rc;
    int retry_after = 0;

    if (!st->book || !st->prog) {
        return;
    }
    if (!force && st->saved_chapter == st->chapter &&
        st->saved_page == st->page) {
        return;
    }
    now = now_ms();
    if (!force && now - st->saved_ms <
                      (long long)st->cfg->progress_debounce * 1000LL) {
        return;
    }

    memset(&p, 0, sizeof(p));
    p.chapter_index = st->chapter;
    if (st->chapter >= 0 && st->chapter < st->book->toc->count) {
        snprintf(p.chapter_title, sizeof(p.chapter_title), "%s",
                 st->book->toc->items[st->chapter].title);
    }
    p.chapter_percent = chapter_percent_value(st);
    p.progress_percent = global_percent(st);
    p.scroll_top = 0;
    p.in_bookshelf = st->prog->in_bookshelf;
    /* Written as pending before any network I/O: if the process dies mid
     * request (or the push is throttled/fails), the next online session still
     * knows this position has not reached the server. Cleared only on saved. */
    p.pending = 1;

    /* The device's own copy is written first and unconditionally: if the
     * server cannot be reached, the next start still lands on this page. */
    lr_cache_progress_put(st->book->id, &p);
    /* Keep the caller's progress current even when the push failed, so the
     * shelf shows where reading really stopped. */
    *st->prog = p;

    if (st->book->offline) {
        st->saved_chapter = st->chapter;
        st->saved_page = st->page;
        st->saved_ms = now;
        lr_log("reader: progress chapter=%d page=%d kept locally (offline)",
               st->chapter, st->page);
        return;
    }

    /* A throttled/failed attempt left the page dirty. Page turns still refresh
     * the local cache, but do not retry the server before it asked us to. */
    if (!force && now < st->retry_at_ms) {
        st->saved_ms = now;
        return;
    }

    err[0] = '\0';
    rc = lr_api_progress_put(st->book->net, st->book->id, &p, force,
                             &retry_after, err, sizeof(err));
    if (rc < 0 && strstr(err, "过期") &&
        relogin(st, lerr, sizeof(lerr)) == 0) {
        err[0] = '\0';
        rc = lr_api_progress_put(st->book->net, st->book->id, &p, force,
                                 &retry_after, err, sizeof(err));
    }
    st->saved_ms = now;
    if (rc == 0) {
        p.pending = 0;
        lr_cache_progress_put(st->book->id, &p);
        *st->prog = p;
        st->saved_chapter = st->chapter;
        st->saved_page = st->page;
        st->retry_at_ms = 0;
        lr_log("reader: progress saved chapter=%d page=%d (%.1f%% of book)",
               p.chapter_index, st->page, p.progress_percent);
    } else if (rc > 0) {
        st->retry_at_ms = now + (long long)retry_after * 1000LL;
        lr_log("reader: progress deferred chapter=%d page=%d (retry in %ds)",
               st->chapter, st->page, retry_after);
    } else {
        /* Do not block every touch on a server that just went away; the
         * forced save on exit tries once more immediately. */
        st->retry_at_ms = now + 10000;
        lr_log("reader: progress save failed: %s", err);
    }
}

/* ---- illustrations ----------------------------------------------------- */

static void free_images(rstate *st)
{
    int i;

    for (i = 0; i < st->nimgs; i++) {
        lr_image_free(&st->imgs[i].img);
    }
    free(st->imgs);
    st->imgs = NULL;
    st->nimgs = 0;
}

static int marker_src(const char *text, size_t start, size_t end, char *out,
                      size_t cap)
{
    size_t n;

    if (!lr_line_is_image(text, start, end) || cap == 0) {
        return -1;
    }
    n = end - start - 2;
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, text + start + 1, n);
    out[n] = '\0';
    return out[0] ? 0 : -1;
}

static unsigned long src_hash(const char *s)
{
    unsigned long h = 2166136261UL; /* FNV-1a, 32-bit */

    while (*s) {
        h ^= (unsigned char)*s++;
        h = (h * 16777619UL) & 0xffffffffUL;
    }
    return h;
}

/* Server path for a src attribute, mirroring chapterImageUrl() in the App:
 * an absolute API path passes through, a path inside the book goes through
 * /api/books/{id}/image?path=. Other hosts cannot be reached (plain HTTP
 * client, one server) and are skipped. */
static void image_path(const rstate *st, const char *src, char *out, size_t cap)
{
    lr_buf enc;

    out[0] = '\0';
    if (strncmp(src, "http://", 7) == 0 || strncmp(src, "https://", 8) == 0) {
        return;
    }
    if (src[0] == '/') {
        snprintf(out, cap, "%s", src);
        return;
    }
    while (src[0] == '.' && src[1] == '/') {
        src += 2;
    }
    lr_buf_init(&enc);
    lr_url_encode(&enc, src);
    snprintf(out, cap, "/api/books/%d/image?path=%s", st->book->id, enc.p);
    lr_buf_free(&enc);
}

static void load_image(rstate *st, rimage *im)
{
    /* The URL-encoded path can be three times the marker's src. */
    char path[LR_IMG_SRC * 3 + 64];
    char name[48];
    char err[200];
    char *data = NULL;
    size_t len = 0;

    im->loaded = -1;
    image_path(st, im->src, path, sizeof(path));
    if (!path[0]) {
        lr_log("reader: image %s skipped (external URL)", im->src);
        return;
    }
    snprintf(name, sizeof(name), "img_%08lx.bin", src_hash(im->src));

    if (lr_cache_blob_get(st->book->id, name, &data, &len) == 0) {
        if (lr_image_decode((unsigned char *)data, len, st->width,
                            st->body_h, &im->img) == 0) {
            free(data);
            im->loaded = 1;
            return;
        }
        free(data);
        data = NULL;
        lr_log("reader: cached %s did not decode", path);
    }
    if (st->book->offline) {
        lr_log("reader: image %s not cached (offline)", path);
        return;
    }
    err[0] = '\0';
    if (lr_api_fetch_binary(st->book->net, path, &data, &len, err,
                            sizeof(err)) != 0) {
        lr_log("reader: image %s failed: %s", path, err);
        return;
    }
    if (lr_image_decode((unsigned char *)data, len, st->width, st->body_h,
                        &im->img) != 0) {
        lr_log("reader: %s did not decode (%lu bytes)", path,
               (unsigned long)len);
        free(data);
        return;
    }
    lr_cache_blob_put(st->book->id, name, data, len);
    free(data);
    im->loaded = 1;
    lr_log("reader: image %s %dx%d", path, im->img.w, im->img.h);
}

/* Finds the slot for the marker at [start, end), creating it if needed. The
 * bitmap is loaded by image_for_line below, which may go to the network. */
static rimage *find_image(rstate *st, size_t start, size_t end)
{
    char src[LR_IMG_SRC];
    int i;

    if (!st->book || marker_src(st->text, start, end, src, sizeof(src)) != 0) {
        return NULL;
    }
    for (i = 0; i < st->nimgs; i++) {
        if (st->imgs[i].pos == start) {
            return &st->imgs[i];
        }
    }
    st->imgs = lr_xrealloc(st->imgs,
                           (size_t)(st->nimgs + 1) * sizeof(*st->imgs));
    memset(&st->imgs[st->nimgs], 0, sizeof(st->imgs[0]));
    st->imgs[st->nimgs].pos = start;
    snprintf(st->imgs[st->nimgs].src, sizeof(st->imgs[0].src), "%s", src);
    st->nimgs++;
    return &st->imgs[st->nimgs - 1];
}

/* Drops the least recently shown bitmaps once more than READER_IMG_KEEP are
 * decoded. The slot keeps its position and src, and its cached bytes stay on
 * disk, so flipping back decodes again instead of downloading again. */
static void image_trim(rstate *st, const rimage *keep)
{
    int i;
    int loaded = 0;

    for (i = 0; i < st->nimgs; i++) {
        if (st->imgs[i].loaded == 1) {
            loaded++;
        }
    }
    while (loaded > READER_IMG_KEEP) {
        rimage *victim = NULL;

        for (i = 0; i < st->nimgs; i++) {
            rimage *im = &st->imgs[i];

            if (im->loaded != 1 || im == keep) {
                continue;
            }
            if (!victim || im->used < victim->used) {
                victim = im;
            }
        }
        if (!victim) {
            break;
        }
        lr_image_free(&victim->img);
        victim->loaded = 0;
        victim->used = 0;
        loaded--;
    }
}

/* Finds (or loads) the bitmap for the marker at [start, end). */
static rimage *image_for_line(rstate *st, size_t start, size_t end)
{
    rimage *im = find_image(st, start, end);

    if (im && im->loaded == 0) {
        load_image(st, im);
    }
    if (im && im->loaded == 1) {
        im->used = ++st->img_tick;
        image_trim(st, im);
    }
    return im;
}

/* Draws the illustration page. The first paint of a page whose bitmap is not
 * on disk yet shows "正在加载图片" and asks repaint_view() for a second pass,
 * so a slow server never freezes the reader on a blank page. */
static void paint_image(rstate *st, size_t start, size_t end)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    rimage *im = st->img_load ? image_for_line(st, start, end)
                              : find_image(st, start, end);

    if (im && im->loaded == 1) {
        int h = lr_image_fit_height(&im->img, st->width, st->body_h);
        int y = st->body_top + (st->body_h - h) / 2;

        lr_image_draw_fit(c, &im->img, st->cfg->margin_h, y, st->width,
                          st->body_h);
        return;
    }
    lr_canvas_set_ink(c, th->muted);
    if (im && im->loaded == 0) {
        lr_draw_text_center(c, st->scr->font, st->scr->fb.w / 2,
                            st->body_top + st->body_h / 2, "正在加载图片");
        st->img_wait = 1;
    } else {
        lr_draw_text_center(c, st->scr->font, st->scr->fb.w / 2,
                            st->body_top + st->body_h / 2,
                            st->book && st->book->offline ? "图片未缓存"
                                                          : "图片无法显示");
    }
    lr_canvas_set_ink(c, th->ink);
}

/* ---- painting ---------------------------------------------------------- */

/* Draws the text lines [first, last) of the current page, one canvas row per
 * layout line. A marker here is a leftover from a page that holds both text
 * and an illustration; it is skipped rather than drawn as a path. */
static void paint_text_lines(rstate *st, int first, int last, int justify)
{
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int i;

    for (i = first; i < last && i < st->lay.nlines; i++) {
        int idx = i - first;
        int top = st->body_top + idx * st->line_h;
        int baseline = top + (st->line_h - st->ascent - st->descent) / 2 +
                       st->ascent;
        size_t start = st->lay.lines[i].start;
        size_t end = st->lay.lines[i].end;
        int last_of_par = (end >= st->text_len) || (st->text[end] == '\n');
        int new_par;
        int indent;
        int x;

        if (lr_line_is_image(st->text, start, end)) {
            continue;
        }

        /* A line starts a paragraph when it is the first line of the page's
         * text or the previous line ended with a hard newline. The layout
         * reserved room for the indent, so the drawing has to start there. */
        if (i == 0) {
            new_par = 1;
        } else {
            size_t prev_end = st->lay.lines[i - 1].end;

            new_par = prev_end < st->text_len && st->text[prev_end] == '\n';
        }
        indent = new_par ? st->indent : 0;
        x = mh + indent;

        lr_draw_run(c, f, x, baseline, st->text, start, end,
                    (justify && !last_of_par) ? st->width - indent : 0);
    }
}

static void paint_page(rstate *st)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int right = st->scr->fb.w - mh;
    int justify = strcmp(st->cfg->align, "left") != 0;
    int first;
    int last;
    char buf[160];

    first = st->lay.pages ? st->lay.pages[st->page] : 0;
    last = (st->page + 1 < st->lay.npages) ? st->lay.pages[st->page + 1]
                                           : st->lay.nlines;

    st->img_wait = 0;
    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    /* Header: chapter (or file) name on the left, page counter on the right. */
    snprintf(buf, sizeof(buf), "%d / %d", st->page + 1, st->lay.npages);
    lr_draw_text_right(c, f, right, st->header_base, buf);
    {
        char htitle[sizeof(st->title) + 16];

        if (st->book && st->book->offline) {
            snprintf(htitle, sizeof(htitle), "%s（离线）", st->title);
        } else {
            snprintf(htitle, sizeof(htitle), "%s", st->title);
        }
        lr_draw_fit(c, f, mh, st->header_base,
                    st->width - lr_measure(f, buf, 0, strlen(buf)) - 24,
                    htitle);
    }
    lr_canvas_hline(c, mh, st->sep_top, st->width, 1, th->muted);

    /* Body. An illustration owns its page (text.c paginates it that way), so
     * a page either starts with a marker or holds text; the loop below only
     * has to skip a marker should one ever land mid-page. */
    if (first < last && first < st->lay.nlines &&
        lr_line_is_image(st->text, st->lay.lines[first].start,
                         st->lay.lines[first].end)) {
        paint_image(st, st->lay.lines[first].start,
                    st->lay.lines[first].end);
    } else {
        paint_text_lines(st, first, last, justify);
    }

    /* Footer. */
    {
        int pct = (int)(global_percent(st) + 0.5);
        int cpct = (int)(chapter_percent_value(st) + 0.5);
        int fy = st->footer_base - st->ascent - 6;
        char pctbuf[64];
        int pw;
        const char *hint = st->book ? "点中菜单·点右翻页·长按目录"
                                    : "点中菜单·点右翻页·长按退出";

        lr_canvas_hline(c, mh, fy, st->width, 1, th->muted);
        if (st->book) {
            snprintf(pctbuf, sizeof(pctbuf), "全书 %d%% · 本章 %d%%", pct,
                     cpct);
        } else {
            snprintf(pctbuf, sizeof(pctbuf), "%d%%", pct);
        }
        lr_draw_text(c, f, mh, st->footer_base, pctbuf);
        pw = lr_measure(f, pctbuf, 0, strlen(pctbuf));
        /* The hint is drawn at reading size, so at large sizes it no longer
         * fits beside the percentages; keep the shorter form then. */
        if (pw + 28 + lr_measure(f, hint, 0, strlen(hint)) > st->width) {
            hint = st->book ? "点中菜单·长按目录" : "点右翻页·长按退出";
        }
        if (pw + 28 + lr_measure(f, hint, 0, strlen(hint)) > st->width) {
            hint = st->book ? "长按目录" : "长按退出";
        }
        lr_draw_text_right(c, f, right, st->footer_base, hint);
    }
}

static void present(rstate *st, int full)
{
    lr_screen_present(st->scr, full);
}

/* open_chapter paints its error over the page. Let the reader see it for a
 * moment, then put the current page back so reading continues where it was. */
static void restore_page_after_failure(rstate *st)
{
    sleep_ms(1500);
    repaint_view(st, 1);
}

/* ---- overlays: reader menu, typography, bookmarks --------------------- */

static int rect_has(const irect *r, int x, int y)
{
    return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

static int box_baseline(lr_font *f, const irect *r)
{
    int asc = lr_font_ascent(f);
    int desc = lr_font_descent(f);

    return r->y + (r->h - asc - desc) / 2 + asc;
}

static int button_width(lr_font *f, const char *label)
{
    return lr_measure(f, label, 0, strlen(label)) + 32;
}

static void draw_frame(lr_canvas *c, int x, int y, int w, int h,
                       int thickness, unsigned char v)
{
    lr_canvas_fill_rect(c, x, y, w, thickness, v);
    lr_canvas_fill_rect(c, x, y + h - thickness, w, thickness, v);
    lr_canvas_fill_rect(c, x, y, thickness, h, v);
    lr_canvas_fill_rect(c, x + w - thickness, y, thickness, h, v);
}

static void draw_box_button(rstate *st, const irect *r, const char *label,
                            unsigned char fill, unsigned char border)
{
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;

    lr_canvas_fill_rect(c, r->x, r->y, r->w, r->h, fill);
    draw_frame(c, r->x, r->y, r->w, r->h, 2, border);
    lr_draw_fit_center(c, f, r->x + r->w / 2, box_baseline(f, r),
                       r->w - 16, label);
}

/* The menu has six large buttons: a 2x3 grid in the middle of the page. */
enum { MENU_COUNT = 6, SETTINGS_ROWS = 6 };

static void menu_layout(rstate *st, irect *panel, irect items[MENU_COUNT])
{
    int w = st->scr->fb.w;
    int h = st->scr->fb.h;
    int mx = w / 8;
    int pad = 28;
    int gap = 20;
    int btn_h = st->line_h * 2;
    int cols = 2;
    int rows = 3;
    int panel_w;
    int item_w;
    int panel_h;
    int px;
    int py;
    int i;

    if (mx < 40) {
        mx = 40;
    }
    panel_w = w - 2 * mx;
    item_w = (panel_w - 2 * pad - gap) / cols;
    panel_h = pad + st->line_h + gap + rows * btn_h + (rows - 1) * gap + pad;
    px = (w - panel_w) / 2;
    py = (h - panel_h) / 2;
    panel->x = px;
    panel->y = py;
    panel->w = panel_w;
    panel->h = panel_h;
    for (i = 0; i < MENU_COUNT; i++) {
        int col = i % cols;
        int row = i / cols;

        items[i].x = px + pad + col * (item_w + gap);
        items[i].y = py + pad + st->line_h + gap + row * (btn_h + gap);
        items[i].w = item_w;
        items[i].h = btn_h;
    }
}

static void paint_menu(rstate *st)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    irect panel;
    irect items[MENU_COUNT];
    static const char *const labels[MENU_COUNT] = {
        "目录", "添加书签", "书签列表", "排版设置", "主题", "关闭"
    };
    char theme_label[64];
    int i;

    paint_page(st);
    lr_canvas_set_ink(c, th->ink);
    menu_layout(st, &panel, items);
    /* A dark rim separates the panel from the page underneath. */
    lr_canvas_fill_rect(c, panel.x - 4, panel.y - 4, panel.w + 8,
                        panel.h + 8, th->muted);
    lr_canvas_fill_rect(c, panel.x, panel.y, panel.w, panel.h, th->panel);
    lr_draw_text(c, f, panel.x + 28, panel.y + 28 + lr_font_ascent(f),
                 "阅读菜单");
    for (i = 0; i < MENU_COUNT; i++) {
        const char *label = labels[i];

        if (i == 4) {
            snprintf(theme_label, sizeof(theme_label), "主题：%s",
                     lr_theme_get(st->cfg->theme)->label);
            label = theme_label;
        }
        draw_box_button(st, &items[i], label, th->paper, th->muted);
    }
}

static int settings_line_h(rstate *st)
{
    /* Very large reading sizes would push the six rows off the panel; the
     * controls keep a fixed line box while labels still use the reader font. */
    return st->line_h > 88 ? 88 : st->line_h;
}

static int settings_rows_top(rstate *st)
{
    return st->body_top + 12;
}

static int settings_row_h(rstate *st)
{
    int lh = settings_line_h(st);

    return lh + lh / 4;
}

static void settings_row_rects(rstate *st, int row, irect *minus,
                               irect *val, irect *plus)
{
    int mh = st->cfg->margin_h;
    int width = st->scr->fb.w - 2 * mh;
    int right = st->scr->fb.w - mh;
    int ry = settings_rows_top(st) + row * settings_row_h(st);
    int rh = settings_row_h(st);
    int bh = settings_line_h(st);
    int bw = bh * 5 / 4;
    int label_w = width * 32 / 100;
    int ctrl_x;

    if (bw < 64) {
        bw = 64;
    }
    if (label_w < 130) {
        label_w = 130;
    }
    ctrl_x = mh + label_w;
    if (ctrl_x + 2 * bw + 20 > right) {
        ctrl_x = right - 2 * bw - 20;
    }
    if (ctrl_x < mh) {
        ctrl_x = mh;
    }
    minus->x = ctrl_x;
    minus->y = ry + (rh - bh) / 2;
    minus->w = bw;
    minus->h = bh;
    plus->x = right - bw;
    plus->y = minus->y;
    plus->w = bw;
    plus->h = bh;
    val->x = minus->x + bw + 8;
    val->y = minus->y;
    val->w = plus->x - 8 - val->x;
    if (val->w < 8) {
        val->w = 8;
    }
    val->h = bh;
}

static irect settings_done_rect(rstate *st)
{
    irect r;

    r.x = st->cfg->margin_h;
    r.w = st->scr->fb.w - 2 * st->cfg->margin_h;
    r.h = settings_line_h(st);
    r.y = settings_rows_top(st) + SETTINGS_ROWS * settings_row_h(st) + 10;
    return r;
}

static void settings_value_text(const rstate *st, int row, char *buf,
                                size_t cap)
{
    switch (row) {
    case 0:
        snprintf(buf, cap, "%d px", st->cfg->font_size);
        break;
    case 1:
        snprintf(buf, cap, "%.2f", (double)st->cfg->line_height);
        break;
    case 2:
        snprintf(buf, cap, "%d px", st->cfg->margin_h);
        break;
    case 3:
        snprintf(buf, cap, "%d px", st->cfg->margin_v);
        break;
    case 4:
        snprintf(buf, cap, "%s",
                 strcmp(st->cfg->align, "left") == 0 ? "左齐" : "两端");
        break;
    default:
        snprintf(buf, cap, "%s", lr_theme_get(st->cfg->theme)->label);
        break;
    }
}

static void paint_settings(rstate *st)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int width = st->scr->fb.w - 2 * mh;
    int right = st->scr->fb.w - mh;
    int asc = st->ascent;
    int desc = st->descent;
    int row_h = settings_row_h(st);
    int row_top = settings_rows_top(st);
    irect hdr;
    irect done;
    unsigned char soft = lr_theme_shade(th, 25);
    unsigned char hint_ink = lr_theme_shade(th, 70);
    static const char *const labels[SETTINGS_ROWS] = {
        "字号", "行距", "左右边距", "上下边距", "对齐", "主题"
    };
    int i;

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    hdr.x = mh;
    hdr.y = st->cfg->margin_v;
    hdr.w = width;
    hdr.h = st->line_h;
    lr_draw_text(c, f, mh, box_baseline(f, &hdr), "排版设置");
    lr_canvas_hline(c, mh, st->sep_top, width, 1, th->muted);

    for (i = 0; i < SETTINGS_ROWS; i++) {
        irect minus;
        irect val;
        irect plus;
        char value[64];
        int base = row_top + i * row_h + (row_h - asc - desc) / 2 + asc;

        settings_row_rects(st, i, &minus, &val, &plus);
        settings_value_text(st, i, value, sizeof(value));
        lr_draw_fit(c, f, mh, base, minus.x - 16 - mh, labels[i]);
        draw_box_button(st, &minus, "-", th->panel, th->muted);
        draw_box_button(st, &plus, "+", th->panel, th->muted);
        lr_draw_fit_center(c, f, val.x + val.w / 2, base, val.w - 8, value);
        if (i + 1 < SETTINGS_ROWS) {
            lr_canvas_hline(c, mh, row_top + (i + 1) * row_h - 1, width, 1,
                            soft);
        }
    }

    done = settings_done_rect(st);
    draw_box_button(st, &done, "完成", th->panel, th->muted);

    lr_canvas_hline(c, mh, st->footer_base - asc - 6, width, 1, th->muted);
    lr_canvas_set_ink(c, hint_ink);
    lr_draw_fit_right(c, f, right, st->footer_base, width,
                      "点 - / + 调整·长按返回");
    lr_canvas_set_ink(c, th->ink);
}

static int bm_row_h(rstate *st)
{
    return st->line_h * 2 + st->line_h / 4;
}

static int bm_top(rstate *st)
{
    return st->body_top;
}

static int bm_rows(rstate *st)
{
    int bottom = st->footer_base - st->ascent - 6;
    int n = (bottom - bm_top(st)) / bm_row_h(st);

    if (n < 1) {
        n = 1;
    }
    return n;
}

static void bm_header_rects(rstate *st, irect *add, irect *manage)
{
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int right = st->scr->fb.w - mh;
    int w_add = button_width(f, "添加");
    int w_manage = button_width(f, st->bm_manage ? "完成" : "管理");
    int y = st->cfg->margin_v;
    int h = st->line_h;

    manage->x = right - w_manage;
    manage->y = y;
    manage->w = w_manage;
    manage->h = h;
    add->x = manage->x - 16 - w_add;
    add->y = y;
    add->w = w_add;
    add->h = h;
}

static void paint_bookmarks(rstate *st)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int width = st->scr->fb.w - 2 * mh;
    int right = st->scr->fb.w - mh;
    int top = bm_top(st);
    int row_h = bm_row_h(st);
    int rows = bm_rows(st);
    int pages = (st->nbms + rows - 1) / rows;
    int page = st->bm_page;
    int asc = st->ascent;
    int desc = st->descent;
    unsigned char soft = lr_theme_shade(th, 25);
    unsigned char shade_ink = lr_theme_shade(th, 68);
    irect add;
    irect manage;
    irect hdr;
    char tbuf[96];
    char fbuf[32];
    int i;

    if (pages < 1) {
        pages = 1;
    }
    if (page >= pages) {
        page = pages - 1;
    }
    if (page < 0) {
        page = 0;
    }
    st->bm_page = page;

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    if (st->book && st->book->offline) {
        snprintf(tbuf, sizeof(tbuf), "书签 %d 条（离线）", st->nbms);
    } else if (st->nbms > 0) {
        snprintf(tbuf, sizeof(tbuf), "书签 %d 条", st->nbms);
    } else {
        snprintf(tbuf, sizeof(tbuf), "%s", "书签");
    }
    bm_header_rects(st, &add, &manage);
    hdr.x = mh;
    hdr.y = st->cfg->margin_v;
    hdr.w = add.x - 16 - mh;
    hdr.h = st->line_h;
    if (hdr.w < 40) {
        hdr.w = 40;
    }
    lr_draw_fit(c, f, mh, box_baseline(f, &hdr), hdr.w, tbuf);
    draw_box_button(st, &add, "添加", th->panel, th->muted);
    draw_box_button(st, &manage, st->bm_manage ? "完成" : "管理", th->panel,
                    th->muted);
    lr_canvas_hline(c, mh, st->sep_top, width, 1, th->muted);

    if (st->nbms <= 0) {
        int cy = (top + st->footer_base - asc - 6) / 2;
        int cy2 = cy + st->line_h + st->line_h / 4;

        lr_draw_fit_center(c, f, st->scr->fb.w / 2, cy, width,
                           "还没有书签");
        lr_canvas_set_ink(c, shade_ink);
        lr_draw_fit_center(c, f, st->scr->fb.w / 2, cy2, width,
                           "点右上角添加当前页");
        lr_canvas_set_ink(c, th->ink);
    }

    for (i = 0; i < rows; i++) {
        int idx = page * rows + i;
        const lr_bookmark *bm;
        int rtop;
        int base1;
        int base2;
        int reserve = 0;
        const char *preview;
        char title[LR_BOOK_CTITLE + 8];
        char pct[24];
        int pctw;
        irect del;

        if (idx >= st->nbms) {
            break;
        }
        bm = &st->bms[idx];
        rtop = top + i * row_h;
        base1 = rtop + (st->line_h - asc - desc) / 2 + asc;
        base2 = base1 + st->line_h;

        if (st->bm_manage) {
            int dw = button_width(f, "删除");

            del.x = right - dw;
            del.y = rtop + (row_h - st->line_h) / 2;
            del.w = dw;
            del.h = st->line_h;
            reserve = dw + 16;
        }
        if (bm->chapter_title[0]) {
            snprintf(title, sizeof(title), "%s", bm->chapter_title);
        } else {
            snprintf(title, sizeof(title), "第 %d 章", bm->chapter_index + 1);
        }
        snprintf(pct, sizeof(pct), "%.0f%%", bm->chapter_percent);
        pctw = lr_measure(f, pct, 0, strlen(pct));
        lr_draw_fit(c, f, mh, base1, width - reserve - pctw - 24, title);
        lr_draw_text_right(c, f, right - reserve, base1, pct);

        preview = bm->text_preview[0] ? bm->text_preview
                                      : (bm->anchor_text[0] ? bm->anchor_text
                                                            : "");
        lr_canvas_set_ink(c, shade_ink);
        if (preview[0]) {
            lr_draw_fit(c, f, mh, base2, width - reserve, preview);
        } else {
            lr_draw_text(c, f, mh, base2, "（无预览）");
        }
        lr_canvas_set_ink(c, th->ink);
        if (st->bm_manage) {
            draw_box_button(st, &del, "删除", th->panel, th->muted);
        }
        if (idx + 1 < st->nbms && i + 1 < rows) {
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, soft);
        }
    }

    lr_canvas_hline(c, mh, st->footer_base - asc - 6, width, 1, th->muted);
    snprintf(fbuf, sizeof(fbuf), "%d / %d", page + 1, pages);
    lr_draw_text(c, f, mh, st->footer_base, fbuf);
    lr_canvas_set_ink(c, shade_ink);
    lr_draw_fit_right(c, f, right, st->footer_base,
                      width - lr_measure(f, fbuf, 0, strlen(fbuf)) - 24,
                      st->bm_manage
                          ? "点行删除·左右翻页·长按返回"
                          : "点书签跳转·左右翻页·长按返回");
    lr_canvas_set_ink(c, th->ink);
}

static void set_notice(rstate *st, const char *msg, int ms)
{
    snprintf(st->notice, sizeof(st->notice), "%s", msg ? msg : "");
    if (st->notice[0] && ms > 0) {
        st->notice_until = now_ms() + ms;
    } else {
        st->notice_until = 0;
    }
}

static void clear_notice(rstate *st)
{
    st->notice[0] = '\0';
    st->notice_until = 0;
}

static void draw_notice(rstate *st)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    size_t fit;
    int cut;
    int maxw = st->scr->fb.w - 160;
    int tw;
    int box_w;
    int box_h;
    int x;
    int y;
    irect r;

    if (!st->notice[0] || st->notice_until == 0) {
        return;
    }
    if (now_ms() >= st->notice_until) {
        st->notice[0] = '\0';
        st->notice_until = 0;
        return;
    }
    if (maxw < 80) {
        maxw = 80;
    }
    tw = lr_fit_prefix(f, maxw, st->notice, &fit, &cut);
    if (cut) {
        tw += lr_font_advance(f, 0x2026);
    }
    box_w = tw + 48;
    if (box_w > st->scr->fb.w - 32) {
        box_w = st->scr->fb.w - 32;
    }
    box_h = st->line_h + 24;
    x = (st->scr->fb.w - box_w) / 2;
    y = st->scr->fb.h - st->cfg->margin_v - st->line_h - box_h;
    if (y < 20) {
        y = 20;
    }
    lr_canvas_set_ink(c, th->ink);
    lr_canvas_fill_rect(c, x - 4, y - 4, box_w + 8, box_h + 8, th->muted);
    lr_canvas_fill_rect(c, x, y, box_w, box_h, th->panel);
    r.x = x;
    r.y = y;
    r.w = box_w;
    r.h = box_h;
    lr_draw_fit_center(c, f, x + box_w / 2, box_baseline(f, &r), box_w - 24,
                       st->notice);
}

static void repaint_view(rstate *st, int full)
{
    switch (st->mode) {
    case RM_MENU:
        paint_menu(st);
        break;
    case RM_SETTINGS:
        paint_settings(st);
        break;
    case RM_BOOKMARKS:
        paint_bookmarks(st);
        break;
    default:
        paint_page(st);
        break;
    }
    draw_notice(st);
    present(st, full);

    /* An illustration page painted its placeholder: fetch and decode now, then
     * repaint just this page. Only the reading mode draws images. */
    if (st->mode == RM_PAGE && st->img_wait) {
        st->img_wait = 0;
        st->img_load = 1;
        paint_page(st);
        st->img_load = 0;
        draw_notice(st);
        present(st, 0);
    }
}

/* Applies one typography/theme change, keeps the paragraph at the top of the
 * page under the cursor, writes config.ini and repaints. Returns 1 when
 * something changed. Vertical swipes, the menu theme item and the settings
 * +/- buttons all come through here. */
static int change_style(rstate *st, int key, int delta)
{
    lr_config *cfg = st->cfg;
    lr_font *old_font = st->scr->font;
    lr_font *new_font = NULL;
    lr_layout nl;
    size_t anchor = 0;
    int old_px = cfg->font_size;
    float old_lh = cfg->line_height;
    int old_mh = cfg->margin_h;
    int old_mv = cfg->margin_v;
    int old_line_h = st->line_h;
    int old_indent = st->indent;
    int old_px_open = st->scr->font_px;
    int layout_changed = 0;
    int changed = 0;
    size_t i;

    if (st->lay.pages && st->page >= 0 && st->page < st->lay.npages) {
        anchor = st->lay.lines[st->lay.pages[st->page]].start;
    }

    switch (key) {
    case STYLE_FONT: {
        int px = old_px + delta;

        if (px < 24) {
            px = 24;
        }
        if (px > 72) {
            px = 72;
        }
        if (px == old_px) {
            return 0;
        }
        new_font = lr_font_open(st->scr->font_path, px);
        if (!new_font) {
            lr_log("reader: no font at %d px", px);
            return 0;
        }
        st->scr->font = new_font;
        st->scr->font_px = px;
        cfg->font_size = px;
        st->indent = px * 2;
        changed = 1;
        layout_changed = 1;
        break;
    }
    case STYLE_LINE: {
        int cur = (int)(old_lh * 100.0f + 0.5f);
        int centi = cur + delta;

        if (centi < 120) {
            centi = 120;
        }
        if (centi > 240) {
            centi = 240;
        }
        if (centi == cur) {
            return 0;
        }
        cfg->line_height = (float)centi / 100.0f;
        changed = 1;
        layout_changed = 1;
        break;
    }
    case STYLE_MARGIN_H: {
        int mh = old_mh + delta;

        if (mh < 8) {
            mh = 8;
        }
        if (mh > 200) {
            mh = 200;
        }
        if (mh == old_mh) {
            return 0;
        }
        cfg->margin_h = mh;
        changed = 1;
        layout_changed = 1;
        break;
    }
    case STYLE_MARGIN_V: {
        int mv = old_mv + delta;

        if (mv < 8) {
            mv = 8;
        }
        if (mv > 200) {
            mv = 200;
        }
        if (mv == old_mv) {
            return 0;
        }
        cfg->margin_v = mv;
        changed = 1;
        layout_changed = 1;
        break;
    }
    case STYLE_LEFT:
        if (strcmp(cfg->align, "left") == 0) {
            return 0;
        }
        snprintf(cfg->align, sizeof(cfg->align), "%s", "left");
        changed = 1;
        break;
    case STYLE_JUSTIFY:
        if (strcmp(cfg->align, "left") != 0) {
            return 0;
        }
        snprintf(cfg->align, sizeof(cfg->align), "%s", "justify");
        changed = 1;
        break;
    case STYLE_THEME_PREV:
    case STYLE_THEME_NEXT: {
        const lr_theme *nt = key == STYLE_THEME_NEXT
                                 ? lr_theme_next(cfg->theme)
                                 : lr_theme_prev(cfg->theme);

        snprintf(cfg->theme, sizeof(cfg->theme), "%s", nt->id);
        changed = 1;
        break;
    }
    default:
        return 0;
    }

    if (!changed) {
        return 0;
    }

    if (layout_changed) {
        st->line_h = (int)((float)cfg->font_size * cfg->line_height + 0.5f);
        if (st->line_h < 1) {
            st->line_h = 1;
        }
        st->scr->line_h = st->line_h;
        compute_metrics(st);
        if (lr_layout_run(&nl, st->text, st->text_len, reader_advance,
                          st->scr->font, st->width, st->line_h, st->body_h,
                          st->indent) != 0) {
            lr_log("reader: relayout failed (style %d)", key);
            if (new_font) {
                st->scr->font = old_font;
                lr_font_close(new_font);
            }
            st->scr->font_px = old_px_open;
            cfg->font_size = old_px;
            cfg->line_height = old_lh;
            cfg->margin_h = old_mh;
            cfg->margin_v = old_mv;
            st->line_h = old_line_h;
            st->scr->line_h = old_line_h;
            st->indent = old_indent;
            compute_metrics(st);
            return 0;
        }
        lr_layout_free(&st->lay);
        st->lay = nl;
        if (new_font) {
            lr_font_close(old_font);
        }
        st->page = 0;
        for (i = 0; i < (size_t)st->lay.npages; i++) {
            size_t at = st->lay.lines[st->lay.pages[i]].start;

            if (at <= anchor) {
                st->page = (int)i;
            } else {
                break;
            }
        }
        if (st->page >= st->lay.npages) {
            st->page = st->lay.npages - 1;
        }
        if (st->page < 0) {
            st->page = 0;
        }
    }

    lr_log("reader: style font=%d line=%.2f margin=%d/%d align=%s theme=%s",
           cfg->font_size, (double)cfg->line_height, cfg->margin_h,
           cfg->margin_v, cfg->align, cfg->theme);
    if (lr_config_save_reader(lr_data_path("config.ini"), cfg) != 0) {
        lr_log("reader: could not save reader style to config.ini");
    }
    repaint_view(st, 1);
    if (layout_changed) {
        save_progress(st, 0);
    }
    return 1;
}

/* ---- chapter loading (network mode) ------------------------------------ */

static int page_for_percent(int npages, double pct)
{
    int page;

    if (npages <= 0) {
        return 0;
    }
    if (pct < 0) {
        return npages - 1;
    }
    if (pct > 1) {
        pct = 1;
    }
    page = (int)(pct * (double)(npages - 1) + 0.5);
    if (page >= npages) {
        page = npages - 1;
    }
    if (page < 0) {
        page = 0;
    }
    return page;
}

static int open_chapter(rstate *st, int idx, double pct)
{
    lr_toc *toc = st->book->toc;
    const lr_toc_item *item;
    const char *href = "";
    long start = 0;
    long end = -1;
    char err[256];
    char *html = NULL;
    char *plain = NULL;
    size_t hlen = 0;
    size_t tlen = 0;
    lr_layout lay;
    int use_href;
    int rc;

    if (idx < 0 || idx >= toc->count) {
        return -1;
    }
    item = &toc->items[idx];
    use_href = strcmp(toc->format, "epub") == 0 && item->href[0] != '\0';
    if (use_href) {
        href = item->href;
    } else {
        start = item->line;
        if (idx + 1 < toc->count) {
            end = toc->items[idx + 1].line;
        } else if (toc->total_lines > 0) {
            end = toc->total_lines;
        }
    }

    err[0] = '\0';
    if (lr_cache_chapter_get(st->book->id, idx, &html, &hlen) == 0) {
        /* Already fetched once: instant, and works with no network at all. */
        lr_log("reader: chapter %d from cache (%lu bytes)", idx,
               (unsigned long)hlen);
        rc = 0;
    } else {
        lr_screen_message(st->scr, "正在加载章节",
                          item->title[0] ? item->title : st->book->title);
        if (st->book->offline) {
            rc = -1;
            snprintf(err, sizeof(err), "离线，本章尚未缓存");
        } else {
            rc = lr_api_chapter(st->book->net, st->book->id, idx, href, start,
                                end, &html, &hlen, err, sizeof(err));
            if (rc != 0 && strstr(err, "过期")) {
                /* Same behaviour as the App: a 401 anywhere means log in
                 * again and replay the request once. */
                char lerr[200];

                if (relogin(st, lerr, sizeof(lerr)) == 0) {
                    err[0] = '\0';
                    rc = lr_api_chapter(st->book->net, st->book->id, idx, href,
                                        start, end, &html, &hlen, err,
                                        sizeof(err));
                } else {
                    snprintf(err, sizeof(err), "%s", lerr);
                }
            }
        }
        if (rc != 0) {
            lr_log("reader: chapter %d failed: %s", idx, err);
            lr_screen_message(st->scr, "章节加载失败", err);
            return -1;
        }
        if (lr_cache_chapter_put(st->book->id, idx, html, hlen) != 0) {
            lr_log("reader: could not cache chapter %d", idx);
        }
    }
    plain = lr_html_to_text(html, hlen, &tlen);
    free(html);
    if (!plain || tlen == 0) {
        lr_log("reader: chapter %d has no text", idx);
        free(plain);
        lr_screen_message(st->scr, "章节内容为空", item->title);
        return -1;
    }
    if (lr_layout_run(&lay, plain, tlen, reader_advance, st->scr->font,
                      st->width, st->line_h, st->body_h, st->indent) != 0) {
        lr_log("reader: layout failed for chapter %d", idx);
        free(plain);
        lr_screen_message(st->scr, "排版失败", item->title);
        return -1;
    }

    free(st->text);
    lr_layout_free(&st->lay);
    free_images(st);
    st->text = plain;
    st->text_len = tlen;
    st->lay = lay;
    st->chapter = idx;
    st->page = page_for_percent(lay.npages, pct);
    snprintf(st->title, sizeof(st->title), "%s",
             item->title[0] ? item->title : st->book->title);

    lr_log("reader: chapter %d \"%s\" %lu bytes, %d lines, %d pages", idx,
           st->title, (unsigned long)tlen, lay.nlines, lay.npages);
    save_progress(st, 1);
    return 0;
}

/* ---- bookmarks --------------------------------------------------------- */

static void replace_bookmarks(rstate *st, lr_bookmark *bms, int count)
{
    lr_api_bookmarks_free(st->bms);
    st->bms = bms;
    st->nbms = count;
}

static int load_cached_bookmarks(rstate *st)
{
    lr_bookmark *bms = NULL;
    int count = 0;

    if (!st->book) {
        return -1;
    }
    if (lr_cache_bookmarks_get(st->book->id, &bms, &count) != 0) {
        return -1;
    }
    replace_bookmarks(st, bms, count);
    return 0;
}

static void cache_bookmarks(rstate *st)
{
    if (!st->book) {
        return;
    }
    if (lr_cache_bookmarks_put(st->book->id, st->bms, st->nbms) != 0) {
        lr_log("reader: could not cache bookmarks for %d", st->book->id);
    }
}

static int refresh_bookmarks(rstate *st, char *err, size_t cap)
{
    lr_bookmark *bms = NULL;
    int count = 0;
    char lerr[200];
    int ok = 0;

    if (!st->book) {
        if (err && cap > 0) {
            snprintf(err, cap, "本地文件没有书签");
        }
        return -1;
    }
    if (st->book->offline) {
        if (load_cached_bookmarks(st) == 0) {
            return 0;
        }
        if (err && cap > 0) {
            snprintf(err, cap, "离线，书签尚未缓存");
        }
        return -1;
    }
    lerr[0] = '\0';
    if (lr_api_bookmarks(st->book->net, st->book->id, &bms, &count, err,
                         cap) == 0) {
        ok = 1;
    } else if (err && strstr(err, "过期") &&
               relogin(st, lerr, sizeof(lerr)) == 0) {
        err[0] = '\0';
        if (lr_api_bookmarks(st->book->net, st->book->id, &bms, &count, err,
                             cap) == 0) {
            ok = 1;
        }
    } else if (err && cap > 0 && lerr[0]) {
        snprintf(err, cap, "重新登录失败：%s", lerr);
    }
    if (!ok) {
        lr_api_bookmarks_free(bms);
        return -1;
    }
    replace_bookmarks(st, bms, count);
    cache_bookmarks(st);
    return 0;
}

static void open_bookmarks_view(rstate *st)
{
    char err[256];
    char msg[384];

    if (!st->book) {
        set_notice(st, "本地文件没有书签", 4000);
        repaint_view(st, 1);
        return;
    }
    err[0] = '\0';
    set_notice(st, "正在加载书签…", 15000);
    repaint_view(st, 1);
    if (refresh_bookmarks(st, err, sizeof(err)) != 0) {
        lr_log("reader: bookmarks load failed: %s", err);
        /* The network failed (or the book was opened offline): fall back to
         * the last list fetched on this device instead of leaving the menu. */
        if (load_cached_bookmarks(st) != 0) {
            snprintf(msg, sizeof(msg), "书签读取失败：%s", err);
            set_notice(st, msg, 6000);
            st->mode = RM_MENU;
            repaint_view(st, 1);
            return;
        }
        st->mode = RM_BOOKMARKS;
        st->bm_page = 0;
        st->bm_manage = 0;
        set_notice(st, "网络失败，显示缓存书签", 4000);
        lr_log("reader: bookmarks for %d from cache (%d), server failed: %s",
               st->book->id, st->nbms, err);
        repaint_view(st, 1);
        return;
    }
    st->mode = RM_BOOKMARKS;
    st->bm_page = 0;
    st->bm_manage = 0;
    if (st->book->offline) {
        set_notice(st, "离线模式：书签只读", 4000);
        lr_log("reader: bookmarks for %d from cache (%d)", st->book->id,
               st->nbms);
    } else {
        clear_notice(st);
        lr_log("reader: bookmarks loaded (%d)", st->nbms);
    }
    repaint_view(st, 1);
}

/* Copy at most max_chars UTF-8 code points, never splitting a sequence. */
static size_t utf8_copy_chars(char *dst, size_t cap, const char *src,
                              int max_chars)
{
    size_t i = 0;
    size_t n = 0;
    size_t slen;
    int count = 0;

    if (!dst || cap == 0) {
        return 0;
    }
    dst[0] = '\0';
    if (!src) {
        return 0;
    }
    slen = strlen(src);
    while (i < slen && count < max_chars) {
        uint32_t cp;
        char enc[4];
        size_t k;

        if (!lr_utf8_next(src, slen, &i, &cp) || cp == 0) {
            break;
        }
        k = lr_utf8_encode(cp, enc);
        if (n + k >= cap) {
            break;
        }
        memcpy(dst + n, enc, k);
        n += k;
        count++;
    }
    dst[n] = '\0';
    return n;
}

/* First max_chars of the page with runs of whitespace folded to one space. */
static void page_preview(const rstate *st, size_t start, int max_chars,
                         char *dst, size_t cap)
{
    size_t i = start;
    size_t n = 0;
    int count = 0;
    int last_space = 1;

    if (!dst || cap == 0) {
        return;
    }
    dst[0] = '\0';
    while (i < st->text_len && count < max_chars) {
        uint32_t cp;
        char enc[4];
        size_t k;

        if (!lr_utf8_next(st->text, st->text_len, &i, &cp) || cp == 0) {
            break;
        }
        if (cp == '\n' || cp == '\r' || cp == '\t' || cp == ' ') {
            if (last_space) {
                continue;
            }
            cp = ' ';
        }
        k = lr_utf8_encode(cp, enc);
        if (n + k >= cap) {
            break;
        }
        memcpy(dst + n, enc, k);
        n += k;
        count++;
        last_space = cp == ' ';
    }
    while (n > 0 && dst[n - 1] == ' ') {
        n--;
    }
    dst[n] = '\0';
}

static void add_current_bookmark(rstate *st)
{
    lr_bookmark bm;
    char err[256];
    char lerr[200];
    char msg[384];
    int new_id = 0;
    int rc;
    size_t start = 0;

    if (!st->book) {
        set_notice(st, "本地文件没有书签", 4000);
        repaint_view(st, 1);
        return;
    }
    if (st->book->offline) {
        set_notice(st, "离线，无法添加书签", 4000);
        repaint_view(st, 1);
        return;
    }

    memset(&bm, 0, sizeof(bm));
    bm.chapter_index = st->chapter;
    if (st->book->toc && st->chapter >= 0 &&
        st->chapter < st->book->toc->count &&
        st->book->toc->items[st->chapter].title[0]) {
        snprintf(bm.chapter_title, sizeof(bm.chapter_title), "%s",
                 st->book->toc->items[st->chapter].title);
    } else {
        snprintf(bm.chapter_title, sizeof(bm.chapter_title), "%s", st->title);
    }
    bm.scroll_top = 0;
    bm.chapter_percent = chapter_percent_value(st);
    if (st->lay.pages && st->page >= 0 && st->page < st->lay.npages) {
        start = st->lay.lines[st->lay.pages[st->page]].start;
    }
    page_preview(st, start, 100, bm.text_preview, sizeof(bm.text_preview));
    if (!bm.text_preview[0]) {
        utf8_copy_chars(bm.text_preview, sizeof(bm.text_preview),
                        bm.chapter_title, 100);
    }
    utf8_copy_chars(bm.anchor_text, sizeof(bm.anchor_text), bm.text_preview,
                    30);

    err[0] = '\0';
    lerr[0] = '\0';
    rc = lr_api_bookmark_add(st->book->net, st->book->id, &bm, &new_id, err,
                             sizeof(err));
    if (rc != 0 && strstr(err, "过期")) {
        if (relogin(st, lerr, sizeof(lerr)) == 0) {
            err[0] = '\0';
            rc = lr_api_bookmark_add(st->book->net, st->book->id, &bm, &new_id,
                                     err, sizeof(err));
        } else {
            snprintf(err, sizeof(err), "重新登录失败：%s", lerr);
        }
    }
    if (rc != 0) {
        lr_log("reader: bookmark add failed: %s", err);
        snprintf(msg, sizeof(msg), "添加书签失败：%s", err);
        set_notice(st, msg, 6000);
        repaint_view(st, 1);
        return;
    }

    if (new_id > 0 && st->nbms < LR_BM_MAX) {
        lr_bookmark *grown = lr_xrealloc(
            st->bms, (size_t)(st->nbms + 1) * sizeof(*grown));

        st->bms = grown;
        st->bms[st->nbms] = bm;
        st->bms[st->nbms].id = new_id;
        st->nbms++;
        cache_bookmarks(st);
        if (st->mode == RM_BOOKMARKS) {
            st->bm_page = (st->nbms - 1) / bm_rows(st);
        }
        lr_log("reader: bookmark %d added ch=%d page=%d (%.1f%%)", new_id,
               bm.chapter_index, st->page, bm.chapter_percent);
    } else {
        /* Older servers may omit the id (or the list is full): reload it. */
        char rerr[160];

        rerr[0] = '\0';
        if (refresh_bookmarks(st, rerr, sizeof(rerr)) == 0) {
            lr_log("reader: bookmark added; list refreshed (%d)", st->nbms);
        } else {
            lr_log("reader: bookmark added but list refresh failed: %s", rerr);
        }
    }
    set_notice(st, "已添加书签", 3000);
    repaint_view(st, 1);
}

static void delete_bookmark_at(rstate *st, int idx)
{
    char err[256];
    char lerr[200];
    char msg[384];
    int id;
    int rc;

    if (!st->book || idx < 0 || idx >= st->nbms) {
        return;
    }
    if (st->book->offline) {
        set_notice(st, "离线，无法删除书签", 4000);
        repaint_view(st, 1);
        return;
    }
    id = st->bms[idx].id;
    if (id <= 0) {
        set_notice(st, "书签缺少编号，请刷新列表", 4000);
        repaint_view(st, 1);
        return;
    }
    err[0] = '\0';
    lerr[0] = '\0';
    rc = lr_api_bookmark_delete(st->book->net, id, err, sizeof(err));
    if (rc != 0 && strstr(err, "过期")) {
        if (relogin(st, lerr, sizeof(lerr)) == 0) {
            err[0] = '\0';
            rc = lr_api_bookmark_delete(st->book->net, id, err, sizeof(err));
        } else {
            snprintf(err, sizeof(err), "重新登录失败：%s", lerr);
        }
    }
    if (rc != 0) {
        lr_log("reader: bookmark %d delete failed: %s", id, err);
        snprintf(msg, sizeof(msg), "删除书签失败：%s", err);
        set_notice(st, msg, 6000);
        repaint_view(st, 1);
        return;
    }
    if (idx + 1 < st->nbms) {
        memmove(&st->bms[idx], &st->bms[idx + 1],
                (size_t)(st->nbms - idx - 1) * sizeof(*st->bms));
    }
    st->nbms--;
    if (st->nbms == 0) {
        free(st->bms);
        st->bms = NULL;
    }
    cache_bookmarks(st);
    lr_log("reader: bookmark %d deleted", id);
    set_notice(st, "书签已删除", 3000);
    repaint_view(st, 1);
}

static void jump_to_bookmark(rstate *st, int idx)
{
    lr_bookmark *bm;

    if (!st->book || idx < 0 || idx >= st->nbms) {
        return;
    }
    bm = &st->bms[idx];
    if (bm->chapter_index < 0 || !st->book->toc ||
        bm->chapter_index >= st->book->toc->count) {
        set_notice(st, "书签章节无效", 4000);
        repaint_view(st, 1);
        return;
    }
    lr_log("reader: bookmark %d -> chapter %d %.1f%%", bm->id,
           bm->chapter_index, bm->chapter_percent);
    if (open_chapter(st, bm->chapter_index, bm->chapter_percent / 100.0) != 0) {
        sleep_ms(1200);
        set_notice(st, "无法打开书签章节", 5000);
        st->mode = RM_BOOKMARKS;
        repaint_view(st, 1);
        return;
    }
    st->mode = RM_PAGE;
    st->bm_manage = 0;
    clear_notice(st);
    st->turns++;
    repaint_view(st, 1);
}

/* ---- overlay input ----------------------------------------------------- */

static void menu_tap(rstate *st, const lr_touch_ev *ev)
{
    irect panel;
    irect items[MENU_COUNT];
    int i;

    menu_layout(st, &panel, items);
    for (i = 0; i < MENU_COUNT; i++) {
        if (rect_has(&items[i], ev->x, ev->y)) {
            break;
        }
    }
    if (i == MENU_COUNT) {
        if (!rect_has(&panel, ev->x, ev->y)) {
            st->mode = RM_PAGE;
            clear_notice(st);
            repaint_view(st, 1);
        }
        return;
    }
    clear_notice(st);
    switch (i) {
    case 0: /* 目录 */
        if (!st->book) {
            set_notice(st, "本地文件没有目录", 4000);
            repaint_view(st, 1);
        } else {
            lr_log("reader: menu -> toc");
            st->go_toc = 1;
        }
        break;
    case 1: /* 添加书签 */
        add_current_bookmark(st);
        break;
    case 2: /* 书签列表 */
        open_bookmarks_view(st);
        break;
    case 3: /* 排版设置 */
        st->mode = RM_SETTINGS;
        st->bm_manage = 0;
        repaint_view(st, 1);
        break;
    case 4: /* 主题：tap cycles to the next palette */
        change_style(st, STYLE_THEME_NEXT, 0);
        break;
    case 5: /* 关闭 */
    default:
        st->mode = RM_PAGE;
        repaint_view(st, 1);
        break;
    }
}

static void settings_tap(rstate *st, const lr_touch_ev *ev)
{
    irect done = settings_done_rect(st);
    int i;

    if (rect_has(&done, ev->x, ev->y)) {
        st->mode = RM_PAGE;
        clear_notice(st);
        repaint_view(st, 1);
        return;
    }
    for (i = 0; i < SETTINGS_ROWS; i++) {
        irect minus;
        irect val;
        irect plus;
        int dir = 0;

        settings_row_rects(st, i, &minus, &val, &plus);
        if (rect_has(&minus, ev->x, ev->y)) {
            dir = -1;
        } else if (rect_has(&plus, ev->x, ev->y)) {
            dir = 1;
        } else if (rect_has(&val, ev->x, ev->y)) {
            if (i == 4) {
                change_style(st, strcmp(st->cfg->align, "left") == 0
                                     ? STYLE_JUSTIFY
                                     : STYLE_LEFT,
                             0);
                return;
            }
            if (i == 5) {
                change_style(st, STYLE_THEME_NEXT, 0);
                return;
            }
            continue;
        }
        if (dir == 0) {
            continue;
        }
        switch (i) {
        case 0:
            change_style(st, STYLE_FONT, dir * 4);
            break;
        case 1:
            change_style(st, STYLE_LINE, dir * 5);
            break;
        case 2:
            change_style(st, STYLE_MARGIN_H, dir * 4);
            break;
        case 3:
            change_style(st, STYLE_MARGIN_V, dir * 4);
            break;
        case 4:
            change_style(st, dir < 0 ? STYLE_LEFT : STYLE_JUSTIFY, 0);
            break;
        case 5:
            change_style(st, dir < 0 ? STYLE_THEME_PREV : STYLE_THEME_NEXT,
                         0);
            break;
        default:
            break;
        }
        return;
    }
}

static void bookmarks_tap(rstate *st, const lr_touch_ev *ev)
{
    irect add;
    irect manage;
    int top = bm_top(st);
    int row_h = bm_row_h(st);
    int rows = bm_rows(st);
    int row;

    bm_header_rects(st, &add, &manage);
    if (rect_has(&add, ev->x, ev->y)) {
        add_current_bookmark(st);
        return;
    }
    if (rect_has(&manage, ev->x, ev->y)) {
        st->bm_manage = !st->bm_manage;
        clear_notice(st);
        repaint_view(st, 1);
        return;
    }
    if (ev->y < top) {
        return;
    }
    row = (ev->y - top) / row_h;
    if (row < 0 || row >= rows) {
        return;
    }
    {
        int idx = st->bm_page * rows + row;

        if (idx < 0 || idx >= st->nbms) {
            return;
        }
        if (st->bm_manage) {
            delete_bookmark_at(st, idx);
        } else {
            jump_to_bookmark(st, idx);
        }
    }
}

/* ---- text source ------------------------------------------------------ */

static const char *resolve_text_path(const lr_config *cfg)
{
    static char path[512];

    if (cfg->text_file[0] == '/') {
        snprintf(path, sizeof(path), "%s", cfg->text_file);
    } else {
        snprintf(path, sizeof(path), "%s", lr_data_path(cfg->text_file));
    }
    return path;
}

static void base_name(const char *path, char *out, size_t cap)
{
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    const char *dot;
    size_t n;

    dot = strrchr(name, '.');
    n = dot ? (size_t)(dot - name) : strlen(name);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, name, n);
    out[n] = '\0';
}

/* ---- entry ------------------------------------------------------------ */

static void show_cjk_hint(rstate *st)
{
    lr_screen_message(st->scr, "No Chinese font",
                      "copy a .ttf to lightreader/fonts");
    lr_screen_wait_touch(st->scr, 30000);
}

static int reader_main(lr_config *cfg, lr_screen *scr, lr_book_session *book,
                       lr_progress *prog)
{
    rstate st;
    int rc = 0;
    int chapter = 0;
    double restore_pct = 0;

    memset(&st, 0, sizeof(st));
    st.cfg = cfg;
    st.scr = scr;
    st.line_h = scr->line_h;
    st.indent = scr->font_px * 2;
    st.saved_chapter = -1;
    st.saved_page = -1;

    if (scr->no_cjk) {
        show_cjk_hint(&st);
        return 6;
    }
    compute_metrics(&st);

    if (book) {
        st.book = book;
        st.prog = prog;
        if (!book->toc || book->toc->count <= 0) {
            lr_screen_message(scr, "目录为空", book->title);
            lr_screen_wait_touch(scr, 8000);
            return 3;
        }
        if (prog) {
            chapter = prog->chapter_index;
            restore_pct = prog->chapter_percent / 100.0;
            if (restore_pct < 0) {
                restore_pct = 0;
            }
            if (restore_pct > 1) {
                restore_pct = 1;
            }
        }
        if (chapter < 0) {
            chapter = 0;
        }
        if (chapter >= book->toc->count) {
            chapter = book->toc->count - 1;
        }
        if (open_chapter(&st, chapter, restore_pct) != 0) {
            lr_screen_wait_touch(scr, 8000);
            return 3;
        }
    } else {
        const char *text_path = resolve_text_path(cfg);

        st.text = lr_read_file(text_path, &st.text_len);
        if (!st.text) {
            lr_log("reader: cannot read %s", text_path);
            lr_screen_message(scr, "Cannot read text file", text_path);
            lr_screen_wait_touch(scr, 15000);
            return 3;
        }
        base_name(text_path, st.title, sizeof(st.title));
        lr_log("reader: text=%s (%lu bytes)", text_path,
               (unsigned long)st.text_len);
        if (lr_layout_run(&st.lay, st.text, st.text_len, reader_advance,
                          scr->font, st.width, st.line_h, st.body_h,
                          st.indent) != 0) {
            lr_log("reader: layout failed");
            lr_layout_free(&st.lay);
            free(st.text);
            return 4;
        }
        lr_log("reader: %d lines, %d pages, %d lines/page", st.lay.nlines,
               st.lay.npages, st.lines_per_page);
    }

    if (!scr->touch_open) {
        /* Still show the first page, but the user cannot turn it. */
        lr_log("reader: touch unavailable; showing one page");
        repaint_view(&st, 1);
        sleep_ms(8000);
        rc = 5;
        goto out;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);

    repaint_view(&st, 1);

    while (!g_stop) {
        lr_touch_ev ev;
        int got = lr_touch_wait(&scr->touch, 500, &ev);
        int next = st.page;

        if (got < 0) {
            break;
        }
        if (!got) {
            /* Clear an expired toast even without a touch, then keep the
             * overlay background clean. */
            if (st.notice[0] && st.notice_until != 0 &&
                now_ms() >= st.notice_until) {
                clear_notice(&st);
                repaint_view(&st, 0);
            }
            /* A throttled or failed push is retried once the server's window
             * has passed, even if the reader has not turned another page. */
            if (book &&
                (st.saved_chapter != st.chapter || st.saved_page != st.page) &&
                now_ms() >= st.retry_at_ms) {
                save_progress(&st, 0);
            }
            continue;
        }

        /* A long press in an overlay closes it; on the page itself it is the
         * way up the hierarchy (toc, then shelf, then exit). */
        if (ev.kind == LR_GESTURE_LONG) {
            if (st.mode == RM_PAGE) {
                lr_log("reader: long press at %d,%d -> %s", ev.x, ev.y,
                       book ? "toc" : "exit");
                goto out;
            }
            st.mode = RM_PAGE;
            st.bm_manage = 0;
            clear_notice(&st);
            repaint_view(&st, 1);
            continue;
        }

        if (st.mode == RM_MENU) {
            if (ev.kind == LR_GESTURE_TAP) {
                menu_tap(&st, &ev);
                if (st.go_toc) {
                    lr_log("reader: long press equivalent: menu -> toc");
                    goto out;
                }
            }
            continue;
        }
        if (st.mode == RM_SETTINGS) {
            if (ev.kind == LR_GESTURE_TAP) {
                settings_tap(&st, &ev);
            }
            continue;
        }
        if (st.mode == RM_BOOKMARKS) {
            if (ev.kind == LR_GESTURE_TAP) {
                bookmarks_tap(&st, &ev);
            } else if (ev.kind == LR_GESTURE_SWIPE_LEFT ||
                       ev.kind == LR_GESTURE_SWIPE_RIGHT) {
                int rows = bm_rows(&st);
                int pages = (st.nbms + rows - 1) / rows;
                int want = st.bm_page;

                if (pages < 1) {
                    pages = 1;
                }
                if (ev.kind == LR_GESTURE_SWIPE_LEFT) {
                    if (want + 1 < pages) {
                        want++;
                    }
                } else if (want > 0) {
                    want--;
                }
                if (want != st.bm_page) {
                    st.bm_page = want;
                    clear_notice(&st);
                    repaint_view(&st, 1);
                }
            }
            continue;
        }

        /* RM_PAGE: taps turn pages, the middle fifth opens the menu, and
         * vertical swipes adjust the font size like the phone App. */
        switch (ev.kind) {
        case LR_GESTURE_TAP:
            if (ev.x > scr->fb.w * 3 / 5) {
                next = st.page + 1;
            } else if (ev.x < scr->fb.w * 2 / 5) {
                next = st.page - 1;
            } else {
                st.mode = RM_MENU;
                clear_notice(&st);
                repaint_view(&st, 1);
                continue;
            }
            break;
        case LR_GESTURE_SWIPE_LEFT:
            next = st.page + 1;
            break;
        case LR_GESTURE_SWIPE_RIGHT:
            next = st.page - 1;
            break;
        case LR_GESTURE_SWIPE_UP:
            /* Same vocabulary as a phone: up = bigger. */
            change_style(&st, STYLE_FONT, 4);
            continue;
        case LR_GESTURE_SWIPE_DOWN:
            change_style(&st, STYLE_FONT, -4);
            continue;
        default:
            break;
        }

        if (next == st.page) {
            continue;
        }
        if (next >= st.lay.npages) {
            if (book && st.chapter + 1 < book->toc->count) {
                if (open_chapter(&st, st.chapter + 1, 0) == 0) {
                    repaint_view(&st, 1);
                } else {
                    restore_page_after_failure(&st);
                }
            }
            continue;
        }
        if (next < 0) {
            if (book && st.chapter > 0) {
                if (open_chapter(&st, st.chapter - 1, -1) == 0) {
                    repaint_view(&st, 1);
                } else {
                    restore_page_after_failure(&st);
                }
            }
            continue;
        }

        st.page = next;
        st.turns++;
        clear_notice(&st);
        {
            int every = st.cfg->full_refresh_every;
            int full = every > 0 && (st.turns % every) == 0;

            repaint_view(&st, full);
        }
        save_progress(&st, 0);
    }

out:
    if (book) {
        save_progress(&st, 1);
    }
    /* Leave the panel clean: the Kindle UI repaints on top of whatever is
     * there, and a white page makes that transition invisible. */
    lr_canvas_set_ink(&scr->cv, 0);
    lr_canvas_clear(&scr->cv, 255);
    lr_screen_present(scr, 1);

    lr_api_bookmarks_free(st.bms);
    st.bms = NULL;
    free_images(&st);
    lr_layout_free(&st.lay);
    free(st.text);
    return rc;
}

int lr_reader_run(lr_config *cfg)
{
    lr_screen scr;
    int rc;

    rc = lr_screen_open(&scr, cfg);
    if (rc != 0) {
        return rc;
    }
    rc = reader_main(cfg, &scr, NULL, NULL);
    lr_screen_close(&scr);
    return rc;
}

int lr_reader_run_book(lr_config *cfg, lr_screen *scr,
                       lr_book_session *book, lr_progress *prog)
{
    return reader_main(cfg, scr, book, prog);
}

int lr_reader_stopped(void)
{
    return g_stop != 0;
}
