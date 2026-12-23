#include "reader.h"

#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "cache.h"
#include "html.h"
#include "hw.h"
#include "image.h"
#include "ime.h"
#include "offline.h"
#include "power.h"
#include "quickpanel.h"
#include "screen.h"
#include "text.h"
#include "theme.h"

typedef enum {
    RM_PAGE = 0,
    RM_MENU,
    RM_SETTINGS,
    RM_BOOKMARKS,
    RM_SELECT,
    RM_NOTES,
    RM_NOTE_EDIT
} rmode;

typedef struct {
    int x;
    int y;
    int w;
    int h;
} irect;

/* Decoration kinds drawn on text lines. The bits can combine when a note
 * nests inside another one. */
enum {
    DECO_HL = 1,
    DECO_UL = 2,
    DECO_WAVY = 4,
    DECO_SEL = 8
};

typedef struct {
    size_t start;
    size_t end;
    int flags;
} rrange;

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
    STYLE_FONT_FACE,
    STYLE_LINE,
    STYLE_MARGIN_H,
    STYLE_MARGIN_V,
    STYLE_LEFT,
    STYLE_JUSTIFY,
    STYLE_THEME_PREV,
    STYLE_THEME_NEXT
};

#define READER_MAX_FONTS 32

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
    int sep_top;      /* reading page header separator */
    int menu_top;     /* sub-view list top (keeps full-size header buttons) */
    int menu_sep_top;
    int body_top;
    int body_h;
    int body_bottom;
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
    /* Last server-known/accepted progress. Comparing a fresh GET against this
     * tells us whether another device moved on while the reader slept, without
     * confusing our own unsaved local page turns with a remote update. */
    lr_progress saved_pos;
    int saved_pos_valid;
    /* Set while open_chapter() is applying a server row from wake sync so it
     * caches the position locally without echoing a POST back to the server. */
    int remote_apply;
    lr_progress remote_prog;

    rmode mode;
    int go_toc; /* menu "目录" asks the caller to show the TOC */
    int go_shelf; /* menu "关闭" returns straight to the shelf */
    char notice[512];
    long long notice_until;
    lr_bookmark *bms;
    int nbms;
    int bm_page;
    int bm_manage;

    /* P2: highlights and notes. notes is the list fetched for the whole book;
     * ranges are its entries resolved to byte ranges of the current chapter,
     * rebuilt whenever the chapter or the list changes. */
    lr_note *notes;
    int nnotes;
    int notes_loaded;
    int note_page;
    int note_manage;
    int note_idx;
    char *flat;
    size_t flat_len;
    uint32_t *flat_map;
    rrange *ranges;
    int nranges;
    size_t sel_anchor; /* selection boundary (byte offset in text) */
    size_t sel_focus;
    int sel_active;

    rimage *imgs;
    int nimgs;
    int img_wait; /* a page asked for a bitmap that is not loaded yet */
    int img_load; /* the second paint may block on the network */
    long img_tick; /* last-used clock for bitmap eviction */

    /* Typography settings use a compact fixed-size face instead of the
     * reading size, so the panel stays usable at 72 px body text. */
    lr_font *ui_font;
    /* Top chapter/progress header matches the shelf subtitle size. */
    lr_font *header_font;
    int fonts_loaded;
    lr_font_entry fonts[READER_MAX_FONTS];
    int nfonts;
    int font_sel;
    /* Local-only repaint cadence (notices, overlay list actions, selection
     * taps). A full repaint resets it so the periodic GC16 clear never
     * interrupts an already clean screen. */
    int local_paints;
} rstate;

static void repaint_view(rstate *st, int full);
static int change_style(rstate *st, int key, int delta);
static int open_chapter(rstate *st, int idx, double pct);
static void ensure_notes(rstate *st);
static void free_flat(rstate *st);
static void free_ranges(rstate *st);
static void resolve_notes(rstate *st);
static void enter_select_mode(rstate *st);
static void open_notes_view(rstate *st);
static void open_note_editor(rstate *st, int idx);
static void delete_note_at(rstate *st, int idx);
static void paint_select(rstate *st);
static void paint_notes(rstate *st);
static void paint_note_editor(rstate *st);

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_restart;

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
    int left = ms;

    /* Sliced so the no-touch path still lets auto-sleep run. */
    while (left > 0) {
        int chunk = left > 250 ? 250 : left;

        ts.tv_sec = chunk / 1000;
        ts.tv_nsec = (long)(chunk % 1000) * 1000000L;
        nanosleep(&ts, NULL);
        lr_power_idle_tick();
        left -= chunk;
    }
}

static long long now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
}

static lr_font *header_font_of(rstate *st)
{
    return st->header_font ? st->header_font : st->scr->font;
}

static void refresh_header_font(rstate *st)
{
    int px = lr_shelf_small_px_for(lr_shelf_px_for(st->cfg->font_size));
    lr_font *nf = lr_font_open(st->scr->font_path, px);

    if (nf) {
        lr_font_close(st->header_font);
        st->header_font = nf;
    } else {
        lr_log("reader: header font at %d px failed; using reading font", px);
    }
}

static void compute_metrics(rstate *st)
{
    int gap = st->line_h / 3;
    int h = st->scr->fb.h;
    lr_font *hf = header_font_of(st);
    int ha = lr_font_ascent(hf);
    int hd = lr_font_descent(hf);
    int hpad = gap / 4;
    int bottom_margin;

    st->ascent = lr_font_ascent(st->scr->font);
    st->descent = lr_font_descent(st->scr->font);
    st->width = st->scr->fb.w - 2 * st->cfg->margin_h;

    /* The reading header only needs the compact header face's height plus a
     * small padding, not a full body line. Sub-views (bookmarks/notes) keep
     * their full-size header area and list top. */
    if (hpad < 4) {
        hpad = 4;
    }
    if (hpad > 14) {
        hpad = 14;
    }
    st->menu_top = st->cfg->margin_v + st->line_h + gap;
    st->menu_sep_top = st->menu_top - gap / 2;

    st->header_base = st->cfg->margin_v + ha;
    st->sep_top = st->header_base + hd + hpad;
    st->body_top = st->sep_top + gap / 2;

    /* Reclaim some of the bottom margin as well; the body still ends well
     * above the screen edge. */
    bottom_margin = st->cfg->margin_v / 2;
    if (bottom_margin < 8) {
        bottom_margin = 8;
    }
    if (bottom_margin > st->cfg->margin_v) {
        bottom_margin = st->cfg->margin_v;
    }
    st->body_bottom = h - bottom_margin;

    st->body_h = st->body_bottom - st->body_top;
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
    p.last_read = now;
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
        st->saved_pos = p;
        st->saved_pos_valid = 1;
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

/* open_chapter() just laid out a chapter selected by wake sync. Publish the
 * server row to the caller and disk cache as already-synced; do not POST it
 * back, which would change the server's last_read for a position we merely
 * adopted from another device. */
static void apply_remote_progress(rstate *st)
{
    lr_progress p = st->remote_prog;

    if (!st->book || !st->prog) {
        return;
    }
    p.pending = 0;
    if (!p.chapter_title[0] && st->chapter >= 0 &&
        st->chapter < st->book->toc->count) {
        snprintf(p.chapter_title, sizeof(p.chapter_title), "%s",
                 st->book->toc->items[st->chapter].title);
    }
    *st->prog = p;
    lr_cache_progress_put(st->book->id, &p);
    st->saved_pos = p;
    st->saved_pos_valid = 1;
    st->saved_chapter = st->chapter;
    st->saved_page = st->page;
    st->saved_ms = now_ms();
    st->retry_at_ms = 0;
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

static void load_image(rstate *st, rimage *im)
{
    /* The URL-encoded path can be three times the marker's src. */
    char path[LR_IMG_SRC * 3 + 64];
    char name[48];
    char err[200];
    char *data = NULL;
    size_t len = 0;

    im->loaded = -1;
    lr_image_server_path(st->book->id, im->src, path, sizeof(path));
    if (!path[0]) {
        lr_log("reader: image %s skipped (external URL)", im->src);
        return;
    }
    lr_image_cache_name(im->src, name, sizeof(name));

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

/* ---- notes and highlight ranges --------------------------------------- */

static int reader_ws(uint32_t cp)
{
    return lr_is_space(cp) || cp == '\n' || cp == '\r' || cp == '\f' ||
           cp == '\v';
}

static void free_flat(rstate *st)
{
    free(st->flat);
    free(st->flat_map);
    st->flat = NULL;
    st->flat_map = NULL;
    st->flat_len = 0;
}

/* Flat chapter text: every non-whitespace code point in order, with each
 * flat byte mapped back to its byte offset in st->text. This mirrors the
 * App's HTML side (flat = full.replace(/\s+/g, "")), the coordinate system a
 * note's text_content and range_start are stored in. */
static void build_flat(rstate *st)
{
    size_t i = 0;
    size_t n = 0;

    free_flat(st);
    if (!st->text || st->text_len == 0) {
        return;
    }
    st->flat = lr_xmalloc(st->text_len + 1);
    st->flat_map = lr_xmalloc((st->text_len + 1) * sizeof(uint32_t));
    while (i < st->text_len) {
        size_t at = i;
        uint32_t cp;

        if (!lr_utf8_next(st->text, st->text_len, &i, &cp)) {
            break;
        }
        if (reader_ws(cp)) {
            continue;
        }
        while (at < i) {
            st->flat[n] = st->text[at];
            st->flat_map[n] = (uint32_t)at;
            n++;
            at++;
        }
    }
    st->flat[n] = '\0';
    st->flat_len = n;
}

static void free_ranges(rstate *st)
{
    free(st->ranges);
    st->ranges = NULL;
    st->nranges = 0;
}

/* Byte length of the UTF-8 sequence starting at s[at] (clamped to len). */
static size_t utf8_len_at(const char *s, size_t len, size_t at)
{
    unsigned char c = (unsigned char)s[at];
    size_t n = 1;

    if ((c & 0xE0) == 0xC0) {
        n = 2;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
    }
    if (at + n > len) {
        n = len - at;
    }
    return n ? n : 1;
}

/* Copy src[0..slen) with whitespace code points removed. */
static size_t strip_ws_utf8(const char *src, size_t slen, char *dst,
                            size_t cap)
{
    size_t i = 0;
    size_t n = 0;

    if (cap == 0) {
        return 0;
    }
    while (i < slen) {
        size_t at = i;
        uint32_t cp;

        if (!lr_utf8_next(src, slen, &i, &cp)) {
            break;
        }
        if (reader_ws(cp)) {
            continue;
        }
        if (n + (i - at) >= cap) {
            break;
        }
        memcpy(dst + n, src + at, i - at);
        n += i - at;
    }
    dst[n] = '\0';
    return n;
}

/* Non-overlapping occurrence occ (0-based) of needle in flat, like the App's
 * repeated flat.indexOf(txt, p0) with p0 = k + txt.length. */
static int flat_find_occ(const char *flat, size_t flat_len,
                         const char *needle, size_t nlen, int occ,
                         size_t *out)
{
    size_t pos = 0;
    int seen = 0;

    if (nlen == 0 || occ < 0 || nlen > flat_len) {
        return -1;
    }
    while (pos + nlen <= flat_len) {
        if (memcmp(flat + pos, needle, nlen) == 0) {
            if (seen == occ) {
                *out = pos;
                return 0;
            }
            seen++;
            pos += nlen;
        } else {
            pos++;
        }
    }
    return -1;
}

static void resolve_notes(rstate *st)
{
    int i;

    free_ranges(st);
    if (!st->flat || st->flat_len == 0 || st->nnotes <= 0) {
        return;
    }
    st->ranges = lr_xmalloc((size_t)st->nnotes * sizeof(*st->ranges));
    for (i = 0; i < st->nnotes; i++) {
        const lr_note *nt = &st->notes[i];
        char needle[LR_NOTE_TEXT];
        size_t nlen;
        size_t k;
        size_t off;
        size_t end;
        int flags;

        if (nt->chapter_index != st->chapter) {
            continue;
        }
        if (strcmp(nt->style, "underline") == 0) {
            flags = DECO_UL;
        } else if (strcmp(nt->style, "wavy") == 0) {
            flags = DECO_WAVY;
        } else {
            flags = DECO_HL;
        }
        nlen = strip_ws_utf8(nt->text_content, strlen(nt->text_content),
                             needle, sizeof(needle));
        if (nlen == 0) {
            continue;
        }
        if (flat_find_occ(st->flat, st->flat_len, needle, nlen,
                          nt->range_start < 0 ? 0 : nt->range_start,
                          &k) != 0) {
            lr_log("reader: note %d not found in chapter %d (occ %d)",
                   nt->id, nt->chapter_index, nt->range_start);
            continue;
        }
        off = st->flat_map[k];
        end = st->flat_map[k + nlen - 1];
        end += utf8_len_at(st->text, st->text_len, end);
        if (off >= st->text_len || end > st->text_len || end <= off) {
            continue;
        }
        st->ranges[st->nranges].start = off;
        st->ranges[st->nranges].end = end;
        st->ranges[st->nranges].flags = flags;
        st->nranges++;
    }
}

/* ---- painting ---------------------------------------------------------- */

/* Slack distribution of lr_draw_run(), repeated here so decoration boxes
 * land on the exact glyphs of a justified line. */
static void line_slack(lr_font *f, const char *s, size_t start, size_t end,
                       int target_w, int *extra_out, int *bonus_out,
                       int *spaces_out, int *bonus_left_out)
{
    size_t i = start;
    int n = 0;
    int spaces = 0;
    int natural = 0;
    int extra = 0;
    int bonus = 0;
    int bonus_left = 0;
    int cap = lr_font_px(f) / 2;

    if (cap < 1) {
        cap = 1;
    }
    while (i < end) {
        uint32_t cp;

        if (!lr_utf8_next(s, end, &i, &cp)) {
            break;
        }
        if (cp == '\t') {
            cp = ' ';
        }
        natural += lr_font_advance(f, cp);
        if (cp == ' ') {
            spaces++;
        }
        n++;
    }
    if (target_w > 0 && n > 1 && natural < target_w) {
        extra = target_w - natural;
        if (spaces > 0) {
            bonus = extra / spaces;
            if (bonus > cap) {
                bonus = cap;
            }
        } else {
            bonus = extra / (n - 1);
            if (bonus > cap) {
                bonus = cap;
            }
            bonus_left = extra - bonus * (n - 1);
        }
    }
    *extra_out = extra;
    *bonus_out = bonus;
    *spaces_out = spaces;
    *bonus_left_out = bonus_left;
}

static int deco_flags_at(const rstate *st, size_t cs, size_t ce)
{
    int flags = 0;
    int i;

    for (i = 0; i < st->nranges; i++) {
        if (st->ranges[i].start < ce && st->ranges[i].end > cs) {
            flags |= st->ranges[i].flags;
        }
    }
    if (st->mode == RM_SELECT && st->sel_active) {
        size_t lo = st->sel_anchor < st->sel_focus ? st->sel_anchor
                                                    : st->sel_focus;
        size_t hi = st->sel_anchor < st->sel_focus ? st->sel_focus
                                                    : st->sel_anchor;

        if (lo < ce && hi > cs) {
            flags |= DECO_SEL;
        }
    }
    return flags;
}

/* Draws the text lines [first, last) of the current page, one canvas row per
 * layout line. A marker here is a leftover from a page that holds both text
 * and an illustration; it is skipped rather than drawn as a path. Highlight
 * bands are filled before the glyphs; underlines and wavy (dotted) lines are
 * drawn after them, all from the same per-character pens as lr_draw_run. */
typedef struct {
    int x0;
    int x1;
    int flags;
} line_cell;

static void paint_text_lines(rstate *st, int first, int last, int justify)
{
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    unsigned char hl_v = lr_theme_shade(th, 14);
    unsigned char sel_v = lr_theme_shade(th, 28);
    int mh = st->cfg->margin_h;
    int ul_th = lr_font_px(f) / 24;
    int i;

    if (ul_th < 2) {
        ul_th = 2;
    }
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
        int target_w;
        int extra;
        int bonus;
        int spaces;
        int bonus_left;
        int pen;
        int draw_any = 0;
        line_cell cells[256];
        int ncells = 0;
        int decorate = st->nranges > 0 ||
                       (st->mode == RM_SELECT && st->sel_active);
        size_t p;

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
        target_w = (justify && !last_of_par) ? st->width - indent : 0;

        if (decorate) {
            line_slack(f, st->text, start, end, target_w, &extra, &bonus,
                       &spaces, &bonus_left);
            pen = x;
            p = start;
            while (p < end && ncells < 256) {
                size_t next = p;
                uint32_t cp;
                int adv;
                int flags;

                if (!lr_utf8_next(st->text, end, &next, &cp)) {
                    break;
                }
                if (cp == '\t') {
                    cp = ' ';
                }
                adv = lr_font_advance(f, cp);
                if (extra > 0) {
                    if (spaces > 0) {
                        if (cp == ' ') {
                            adv += bonus;
                        }
                    } else {
                        adv += bonus;
                        if (bonus_left > 0) {
                            adv += 1;
                            bonus_left--;
                        }
                    }
                }
                flags = deco_flags_at(st, p, next);
                cells[ncells].x0 = pen;
                cells[ncells].x1 = pen + adv;
                cells[ncells].flags = flags;
                ncells++;
                if (flags) {
                    draw_any = 1;
                }
                pen += adv;
                p = next;
            }
            if (draw_any) {
                int cy = baseline - st->ascent - 2;
                int ch = st->ascent + st->descent + 4;
                int k = 0;

                if (cy < top) {
                    cy = top;
                }
                if (cy + ch > top + st->line_h) {
                    ch = top + st->line_h - cy;
                }
                while (k < ncells) {
                    int fl = cells[k].flags;
                    int kind = (fl & DECO_SEL) ? 2
                                               : ((fl & DECO_HL) ? 1 : 0);
                    int k2 = k + 1;

                    if (kind != 0) {
                        while (k2 < ncells) {
                            int f2 = cells[k2].flags;
                            int kd = (f2 & DECO_SEL)
                                         ? 2
                                         : ((f2 & DECO_HL) ? 1 : 0);

                            if (kd != kind) {
                                break;
                            }
                            k2++;
                        }
                        lr_canvas_fill_rect(c, cells[k].x0, cy,
                                            cells[k2 - 1].x1 - cells[k].x0,
                                            ch, kind == 2 ? sel_v : hl_v);
                    }
                    k = k2;
                }
            }
        }

        lr_draw_run(c, f, x, baseline, st->text, start, end, target_w);

        if (draw_any) {
            int uy = baseline + st->descent / 2 + 2;
            int k = 0;

            while (k < ncells) {
                int fl = cells[k].flags & (DECO_UL | DECO_WAVY);
                int k2 = k + 1;

                if (fl) {
                    while (k2 < ncells &&
                           (cells[k2].flags & (DECO_UL | DECO_WAVY)) == fl) {
                        k2++;
                    }
                    if (fl & DECO_UL) {
                        lr_canvas_fill_rect(c, cells[k].x0, uy,
                                            cells[k2 - 1].x1 - cells[k].x0,
                                            ul_th, th->ink);
                    } else {
                        int dash = lr_font_px(f) / 8;
                        int xx;

                        if (dash < 4) {
                            dash = 4;
                        }
                        for (xx = cells[k].x0; xx < cells[k2 - 1].x1;
                             xx += dash * 2) {
                            int w = dash;

                            if (xx + w > cells[k2 - 1].x1) {
                                w = cells[k2 - 1].x1 - xx;
                            }
                            lr_canvas_fill_rect(c, xx, uy, w, ul_th, th->ink);
                        }
                    }
                }
                k = k2;
            }
        }
    }
}

static void paint_page(rstate *st)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    int mh = st->cfg->margin_h;
    int right = st->scr->fb.w - mh;
    int justify = strcmp(st->cfg->align, "left") != 0;
    int first;
    int last;

    first = st->lay.pages ? st->lay.pages[st->page] : 0;
    last = (st->page + 1 < st->lay.npages) ? st->lay.pages[st->page + 1]
                                           : st->lay.nlines;

    st->img_wait = 0;
    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    /* Header: title on the left; page counter and overall percentage on the
     * right (chapter percentage is omitted because the page counter already
     * shows progress within the chapter). */
    {
        int pct = (int)(global_percent(st) + 0.5);
        char full[128];
        char compact[96];
        char plain[64];
        const char *info;
        int max_info;
        int info_w;
        int title_w;
        char htitle[sizeof(st->title) + 16];
        lr_font *hf = header_font_of(st);

        if (st->book) {
            snprintf(full, sizeof(full), "%d/%d · 全书 %d%%",
                     st->page + 1, st->lay.npages, pct);
            snprintf(compact, sizeof(compact), "%s", full);
            snprintf(plain, sizeof(plain), "%d/%d · %d%%",
                     st->page + 1, st->lay.npages, pct);
        } else {
            snprintf(full, sizeof(full), "%d/%d · %d%%", st->page + 1,
                     st->lay.npages, pct);
            snprintf(compact, sizeof(compact), "%s", full);
            snprintf(plain, sizeof(plain), "%s", full);
        }
        max_info = st->width * 66 / 100;
        info = plain;
        if (lr_measure(hf, full, 0, strlen(full)) <= max_info) {
            info = full;
        } else if (lr_measure(hf, compact, 0, strlen(compact)) <= max_info) {
            info = compact;
        }
        info_w = lr_measure(hf, info, 0, strlen(info));
        lr_draw_text_right(c, hf, right, st->header_base, info);

        if (st->book && st->book->offline) {
            snprintf(htitle, sizeof(htitle), "%s（离线）", st->title);
        } else {
            snprintf(htitle, sizeof(htitle), "%s", st->title);
        }
        title_w = st->width - info_w - 20;
        if (title_w > 0) {
            lr_draw_fit(c, hf, mh, st->header_base, title_w, htitle);
        }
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
}

static void present(rstate *st, int full)
{
    if (full) {
        st->local_paints = 0;
    }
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

static void draw_box_label(lr_canvas *c, lr_font *f, const irect *r,
                           const char *label, unsigned char fill,
                           unsigned char border)
{
    lr_canvas_fill_rect(c, r->x, r->y, r->w, r->h, fill);
    draw_frame(c, r->x, r->y, r->w, r->h, 2, border);
    lr_draw_fit_center(c, f, r->x + r->w / 2, box_baseline(f, r),
                       r->w - 16, label);
}

static void draw_box_button(rstate *st, const irect *r, const char *label,
                            unsigned char fill, unsigned char border)
{
    draw_box_label(&st->scr->cv, st->scr->font, r, label, fill, border);
}

/* A left-pointing arrow drawn from rectangles: no dependency on the font
 * having U+2190, and crisp at any size. */
static void draw_back_arrow(lr_canvas *c, const irect *r, unsigned char ink)
{
    int size = r->w < r->h ? r->w : r->h;
    int len = size * 46 / 100;
    int head = size * 28 / 100;
    int th = size * 9 / 100;
    int cx = r->x + r->w / 2;
    int cy = r->y + r->h / 2;
    int tipx;
    int i;

    if (th < 3) {
        th = 3;
    }
    if (len < 12) {
        len = 12;
    }
    tipx = cx - len / 2;
    lr_canvas_fill_rect(c, tipx, cy - th / 2, len, th, ink);
    for (i = 0; i < head; i++) {
        int x = tipx + i;

        lr_canvas_fill_rect(c, x, cy - i - th / 2, th, th, ink);
        lr_canvas_fill_rect(c, x, cy + i - th / 2 + 1, th, th, ink);
    }
}

/* The menu has eight large buttons: a 2x4 grid in the middle of the page.
 * The button height shrinks on very large type so the panel always fits.
 * The 关闭 button returns straight to the shelf. */
enum { MENU_COUNT = 8 };

static void menu_layout(rstate *st, irect *panel, irect items[MENU_COUNT],
                        irect *head)
{
    int w = st->scr->fb.w;
    int h = st->scr->fb.h;
    int mx = w / 8;
    int pad = 28;
    int gap = 20;
    int head_h = st->line_h < 76 ? 76 : st->line_h;
    int btn_h = st->line_h * 2;
    int cols = 2;
    int rows = 4;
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
    panel_h = pad + head_h + gap + rows * btn_h + (rows - 1) * gap + pad;
    if (panel_h > h - 80) {
        int avail = h - 80 - 2 * pad - head_h - gap - (rows - 1) * gap;

        btn_h = avail / rows;
        if (btn_h < 40) {
            btn_h = 40;
        }
        panel_h = pad + head_h + gap + rows * btn_h + (rows - 1) * gap + pad;
    }
    px = (w - panel_w) / 2;
    py = (h - panel_h) / 2;
    if (py < 20) {
        py = 20;
    }
    panel->x = px;
    panel->y = py;
    panel->w = panel_w;
    panel->h = panel_h;
    if (head) {
        head->x = px + pad;
        head->y = py + pad;
        head->w = panel_w - 2 * pad;
        head->h = head_h;
    }
    for (i = 0; i < MENU_COUNT; i++) {
        int col = i % cols;
        int row = i / cols;

        items[i].x = px + pad + col * (item_w + gap);
        items[i].y = py + pad + head_h + gap + row * (btn_h + gap);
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
    irect head;
    static const char *const labels[MENU_COUNT] = {
        "目录", "添加书签", "书签列表", "笔记列表",
        "文本选择", "排版设置", "主题", "关闭"
    };
    char theme_label[64];
    int i;

    paint_page(st);
    lr_canvas_set_ink(c, th->ink);
    menu_layout(st, &panel, items, &head);
    /* A dark rim separates the panel from the page underneath. */
    lr_canvas_fill_rect(c, panel.x - 4, panel.y - 4, panel.w + 8,
                        panel.h + 8, th->muted);
    lr_canvas_fill_rect(c, panel.x, panel.y, panel.w, panel.h, th->panel);
    lr_draw_text(c, f, head.x, box_baseline(f, &head), "阅读菜单");
    for (i = 0; i < MENU_COUNT; i++) {
        const char *label = labels[i];

        if (i == 6) {
            snprintf(theme_label, sizeof(theme_label), "主题：%s",
                     lr_theme_get(st->cfg->theme)->label);
            label = theme_label;
        }
        draw_box_button(st, &items[i], label, th->paper, th->muted);
    }
}

/* ---- typography settings ---------------------------------------------- */

/* A fixed compact face keeps all seven rows readable even when the reading
 * font is 72 px; it is reopened with the same file when the face changes. */
#define SETTINGS_UI_PX 36

enum { SETTINGS_ROWS = 7 };
enum {
    SET_ROW_FONT = 0,
    SET_ROW_SIZE,
    SET_ROW_LINE,
    SET_ROW_MARGIN_H,
    SET_ROW_MARGIN_V,
    SET_ROW_ALIGN,
    SET_ROW_THEME
};

typedef struct {
    irect back;
    irect done;
    irect minus[SETTINGS_ROWS];
    irect val[SETTINGS_ROWS];
    irect plus[SETTINGS_ROWS];
    int row_top;
    int row_h;
    int label_x;
} settings_ui;

static lr_font *ui_font_of(rstate *st)
{
    return st->ui_font ? st->ui_font : st->scr->font;
}

static void ensure_ui_font(rstate *st)
{
    if (st->ui_font) {
        return;
    }
    st->ui_font = lr_font_open(st->scr->font_path, SETTINGS_UI_PX);
    if (!st->ui_font) {
        lr_log("reader: ui font at %d px failed; using reading font",
               SETTINGS_UI_PX);
    }
}

static void font_stem_name(const char *path, char *out, size_t cap)
{
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t n = (dot && dot != base) ? (size_t)(dot - base) : strlen(base);

    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)base[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(out, base, n);
    out[n] = '\0';
}

static void ensure_font_choices(rstate *st)
{
    int i;
    int found = -1;

    if (st->fonts_loaded) {
        return;
    }
    st->fonts_loaded = 1;
    st->nfonts = lr_font_cjk_list(st->fonts, READER_MAX_FONTS);
    for (i = 0; i < st->nfonts; i++) {
        if (strcmp(st->fonts[i].path, st->scr->font_path) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        if (st->nfonts < READER_MAX_FONTS) {
            found = st->nfonts++;
        } else {
            found = READER_MAX_FONTS - 1;
        }
        snprintf(st->fonts[found].path, sizeof(st->fonts[found].path), "%s",
                 st->scr->font_path);
        font_stem_name(st->scr->font_path, st->fonts[found].name,
                       sizeof(st->fonts[found].name));
    }
    st->font_sel = found;
    lr_log("reader: %d selectable font(s), current=%s", st->nfonts,
           st->fonts[found].name);
}

static void settings_layout(rstate *st, settings_ui *u)
{
    int w = st->scr->fb.w;
    int h = st->scr->fb.h;
    int edge = 64;
    int label_w = 200;
    int bw = 92;
    int bh = 84;
    int gap = 12;
    int lx = edge;
    int mx = lx + label_w + 16;
    int px = w - edge - bw;
    int vx = mx + bw + gap;
    int vw = px - gap - vx;
    int i;

    memset(u, 0, sizeof(*u));
    u->back.x = edge;
    u->back.y = 36;
    u->back.w = 84;
    u->back.h = 84;
    u->row_top = 168;
    u->label_x = lx;
    {
        int avail = h - u->row_top - 340;
        int rh = avail / SETTINGS_ROWS;

        if (rh > 140) {
            rh = 140;
        }
        if (rh < 100) {
            rh = 100;
        }
        u->row_h = rh;
    }
    for (i = 0; i < SETTINGS_ROWS; i++) {
        int ry = u->row_top + i * u->row_h;
        int by = ry + (u->row_h - bh) / 2;

        u->minus[i].x = mx;
        u->minus[i].y = by;
        u->minus[i].w = bw;
        u->minus[i].h = bh;
        u->plus[i].x = px;
        u->plus[i].y = by;
        u->plus[i].w = bw;
        u->plus[i].h = bh;
        u->val[i].x = vx;
        u->val[i].y = by;
        u->val[i].w = vw < 8 ? 8 : vw;
        u->val[i].h = bh;
    }
    u->done.x = edge;
    u->done.w = w - 2 * edge;
    u->done.h = 104;
    u->done.y = h - 60 - u->done.h;
}

static void settings_value_text(rstate *st, int row, char *buf, size_t cap)
{
    switch (row) {
    case SET_ROW_FONT:
        ensure_font_choices(st);
        if (st->nfonts > 0 && st->font_sel >= 0 &&
            st->font_sel < st->nfonts) {
            snprintf(buf, cap, "%s", st->fonts[st->font_sel].name);
        } else {
            snprintf(buf, cap, "%s", "默认字体");
        }
        break;
    case SET_ROW_SIZE:
        snprintf(buf, cap, "%d px", st->cfg->font_size);
        break;
    case SET_ROW_LINE:
        snprintf(buf, cap, "%.2f", (double)st->cfg->line_height);
        break;
    case SET_ROW_MARGIN_H:
        snprintf(buf, cap, "%d px", st->cfg->margin_h);
        break;
    case SET_ROW_MARGIN_V:
        snprintf(buf, cap, "%d px", st->cfg->margin_v);
        break;
    case SET_ROW_ALIGN:
        snprintf(buf, cap, "%s",
                 strcmp(st->cfg->align, "left") == 0 ? "左对齐" : "两端对齐");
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
    lr_font *uf;
    settings_ui u;
    int w = st->scr->fb.w;
    int edge = 64;
    int width = w - 2 * edge;
    unsigned char sep_v = lr_theme_shade(th, 18);
    unsigned char box_border = lr_theme_shade(th, 55);
    static const char *const labels[SETTINGS_ROWS] = {
        "字体", "字号", "行距", "左右边距", "上下边距", "对齐", "主题"
    };
    int i;

    ensure_ui_font(st);
    ensure_font_choices(st);
    uf = ui_font_of(st);
    settings_layout(st, &u);

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    lr_canvas_fill_rect(c, u.back.x, u.back.y, u.back.w, u.back.h,
                        th->panel);
    draw_frame(c, u.back.x, u.back.y, u.back.w, u.back.h, 2, th->muted);
    draw_back_arrow(c, &u.back, th->ink);
    lr_canvas_set_ink(c, th->ink);
    lr_draw_text(c, uf, u.back.x + u.back.w + 22, box_baseline(uf, &u.back),
                 "排版设置");
    lr_canvas_hline(c, edge, u.back.y + u.back.h + 22, width, 1, th->muted);

    for (i = 0; i < SETTINGS_ROWS; i++) {
        int ry = u.row_top + i * u.row_h;
        int lbase = ry + (u.row_h - lr_font_ascent(uf) -
                          lr_font_descent(uf)) /
                             2 +
                    lr_font_ascent(uf);
        char value[96];
        int cycle = (i == SET_ROW_FONT || i == SET_ROW_ALIGN ||
                     i == SET_ROW_THEME);
        const char *minus_sym = cycle ? "<" : "-";
        const char *plus_sym = cycle ? ">" : "+";

        settings_value_text(st, i, value, sizeof(value));
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit(c, uf, u.label_x, lbase, 200, labels[i]);
        draw_box_label(c, uf, &u.minus[i], minus_sym, th->panel,
                       th->muted);
        draw_box_label(c, uf, &u.plus[i], plus_sym, th->panel, th->muted);
        lr_canvas_fill_rect(c, u.val[i].x, u.val[i].y, u.val[i].w,
                            u.val[i].h, th->panel);
        draw_frame(c, u.val[i].x, u.val[i].y, u.val[i].w, u.val[i].h, 2,
                   box_border);
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit_center(c, uf, u.val[i].x + u.val[i].w / 2,
                           box_baseline(uf, &u.val[i]), u.val[i].w - 24,
                           value);
        if (i + 1 < SETTINGS_ROWS) {
            lr_canvas_hline(c, u.label_x, ry + u.row_h - 1, width, 1,
                            sep_v);
        }
    }

    lr_canvas_set_ink(c, th->ink);
    draw_box_label(c, uf, &u.done, "完成", th->panel, th->muted);
}

static int bm_row_h(rstate *st)
{
    return st->line_h * 2 + st->line_h / 4;
}

static int bm_top(rstate *st)
{
    return st->menu_top;
}

static int bm_rows(rstate *st)
{
    int n = (st->body_bottom - bm_top(st)) / bm_row_h(st);

    if (n < 1) {
        n = 1;
    }
    return n;
}

static void bm_header_rects(rstate *st, irect *add, irect *manage,
                            irect *back)
{
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int right = st->scr->fb.w - mh;
    int w_add = button_width(f, "添加");
    int w_manage = button_width(f, st->bm_manage ? "完成" : "管理");
    int w_back = button_width(f, "返回");
    int y = st->cfg->margin_v;
    int h = st->line_h;

    back->x = right - w_back;
    back->y = y;
    back->w = w_back;
    back->h = h;
    manage->x = back->x - 16 - w_manage;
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
    irect back;
    irect hdr;
    char tbuf[96];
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
    bm_header_rects(st, &add, &manage, &back);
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
    draw_box_button(st, &back, "返回", th->panel, th->muted);
    lr_canvas_hline(c, mh, st->menu_sep_top, width, 1, th->muted);

    if (st->nbms <= 0) {
        int cy = (top + st->body_bottom) / 2;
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
    case RM_SELECT:
        paint_select(st);
        break;
    case RM_NOTES:
        paint_notes(st);
        break;
    case RM_NOTE_EDIT:
        paint_note_editor(st);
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

/* Repaint for a local-only change (notice, overlay list update, selection
 * tap): GL16 partial update, promoted to a full GC16 clear once every
 * full_refresh_every partials. Mode switches, chapter changes, opening or
 * leaving an overlay and style/layout changes still call repaint_view(1). */
static void repaint_local(rstate *st)
{
    int every = st->cfg ? st->cfg->full_refresh_every : 8;

    if (lr_refresh_local_full(&st->local_paints, every)) {
        repaint_view(st, 1);
    } else {
        repaint_view(st, 0);
    }
}

/* Applies one typography/theme change, keeps the paragraph at the top of the
 * page under the cursor, writes config.ini and repaints. Returns 1 when
 * something changed. The menu theme item and the settings screen buttons all
 * come through here. */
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
    char old_cfg_font[sizeof(cfg->font)];
    char old_font_path[sizeof(st->scr->font_path)];
    int old_font_sel = st->font_sel;
    int face_changed = 0;
    int layout_changed = 0;
    int changed = 0;
    size_t i;

    snprintf(old_cfg_font, sizeof(old_cfg_font), "%s", cfg->font);
    snprintf(old_font_path, sizeof(old_font_path), "%s",
             st->scr->font_path);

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
    case STYLE_FONT_FACE: {
        int target;

        ensure_font_choices(st);
        if (st->nfonts <= 1) {
            return 0;
        }
        target = st->font_sel + delta;
        target %= st->nfonts;
        if (target < 0) {
            target += st->nfonts;
        }
        if (target == st->font_sel) {
            return 0;
        }
        if (strcmp(st->fonts[target].path, st->scr->font_path) == 0) {
            st->font_sel = target;
            return 0;
        }
        new_font = lr_font_open(st->fonts[target].path, cfg->font_size);
        if (!new_font) {
            lr_log("reader: cannot open font %s", st->fonts[target].path);
            return 0;
        }
        st->scr->font = new_font;
        snprintf(cfg->font, sizeof(cfg->font), "%s", st->fonts[target].path);
        snprintf(st->scr->font_path, sizeof(st->scr->font_path), "%s",
                 st->fonts[target].path);
        st->font_sel = target;
        face_changed = 1;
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
        refresh_header_font(st);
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
            snprintf(cfg->font, sizeof(cfg->font), "%s", old_cfg_font);
            snprintf(st->scr->font_path, sizeof(st->scr->font_path), "%s",
                     old_font_path);
            st->font_sel = old_font_sel;
            cfg->font_size = old_px;
            cfg->line_height = old_lh;
            cfg->margin_h = old_mh;
            cfg->margin_v = old_mv;
            st->line_h = old_line_h;
            st->scr->line_h = old_line_h;
            st->indent = old_indent;
            refresh_header_font(st);
            compute_metrics(st);
            return 0;
        }
        lr_layout_free(&st->lay);
        st->lay = nl;
        if (new_font) {
            lr_font_close(old_font);
        }
        if (face_changed && st->ui_font) {
            lr_font *uf = lr_font_open(st->scr->font_path, SETTINGS_UI_PX);

            if (uf) {
                lr_font_close(st->ui_font);
                st->ui_font = uf;
            }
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

    lr_log("reader: style font=%d face=%s line=%.2f margin=%d/%d align=%s "
           "theme=%s",
           cfg->font_size, st->scr->font_path, (double)cfg->line_height,
           cfg->margin_h, cfg->margin_v, cfg->align, cfg->theme);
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
    st->sel_active = 0;
    st->sel_anchor = 0;
    st->sel_focus = 0;
    free_ranges(st);
    build_flat(st);
    ensure_notes(st);
    resolve_notes(st);

    lr_log("reader: chapter %d \"%s\" %lu bytes, %d lines, %d pages", idx,
           st->title, (unsigned long)tlen, lay.nlines, lay.npages);
    if (st->remote_apply) {
        apply_remote_progress(st);
    } else {
        save_progress(st, 1);
    }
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
        repaint_local(st);
        return;
    }
    if (st->book->offline) {
        set_notice(st, "离线，无法添加书签", 4000);
        repaint_local(st);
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
        repaint_local(st);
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
    repaint_local(st);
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
        repaint_local(st);
        return;
    }
    id = st->bms[idx].id;
    if (id <= 0) {
        set_notice(st, "书签缺少编号，请刷新列表", 4000);
        repaint_local(st);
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
        repaint_local(st);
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
    repaint_local(st);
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
        repaint_local(st);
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

/* ---- notes / highlights (P2) ------------------------------------------ */

static const char *note_style_label(const char *style)
{
    if (strcmp(style, "underline") == 0) {
        return "下划线";
    }
    if (strcmp(style, "wavy") == 0) {
        return "波浪线";
    }
    return "高亮";
}

static int reader_stopped(void)
{
    return g_stop != 0;
}

static void replace_notes(rstate *st, lr_note *notes, int count)
{
    lr_api_notes_free(st->notes);
    st->notes = notes;
    st->nnotes = count;
    if (st->note_idx >= st->nnotes) {
        st->note_idx = -1;
    }
    resolve_notes(st);
}

static int load_cached_notes(rstate *st)
{
    lr_note *notes = NULL;
    int count = 0;

    if (!st->book) {
        return -1;
    }
    if (lr_cache_notes_get(st->book->id, &notes, &count) != 0) {
        return -1;
    }
    replace_notes(st, notes, count);
    return 0;
}

static void cache_notes(rstate *st)
{
    if (!st->book) {
        return;
    }
    if (lr_cache_notes_put(st->book->id, st->notes, st->nnotes) != 0) {
        lr_log("reader: could not cache notes for %d", st->book->id);
    }
}

/* GET /api/notes/{bookId} with the usual one-shot re-login on 401. */
static int notes_api_fetch(rstate *st, lr_note **out, int *count, char *err,
                           size_t cap)
{
    char lerr[200];
    int rc;

    rc = lr_api_notes(st->book->net, st->book->id, out, count, err, cap);
    if (rc != 0 && err && strstr(err, "过期")) {
        lerr[0] = '\0';
        if (relogin(st, lerr, sizeof(lerr)) == 0) {
            if (err && cap > 0) {
                err[0] = '\0';
            }
            rc = lr_api_notes(st->book->net, st->book->id, out, count, err,
                              cap);
        } else if (err && cap > 0) {
            snprintf(err, cap, "重新登录失败：%s", lerr);
        }
    }
    return rc;
}

static int refresh_notes(rstate *st, char *err, size_t cap)
{
    lr_note *notes = NULL;
    int count = 0;

    if (!st->book) {
        if (err && cap > 0) {
            snprintf(err, cap, "本地文件没有笔记");
        }
        return -1;
    }
    if (st->book->offline) {
        if (load_cached_notes(st) == 0) {
            return 0;
        }
        if (err && cap > 0) {
            snprintf(err, cap, "离线，笔记尚未缓存");
        }
        return -1;
    }
    if (notes_api_fetch(st, &notes, &count, err, cap) != 0) {
        lr_api_notes_free(notes);
        return -1;
    }
    replace_notes(st, notes, count);
    cache_notes(st);
    return 0;
}

/* Load the book's notes once when the first chapter opens so highlights are
 * already drawn. A failure falls back to the cached list (or to no list) and
 * never interrupts reading. */
static void ensure_notes(rstate *st)
{
    lr_note *notes = NULL;
    int count = 0;
    char err[200];

    if (st->notes_loaded || !st->book) {
        return;
    }
    st->notes_loaded = 1;
    if (st->book->offline) {
        if (load_cached_notes(st) == 0) {
            lr_log("reader: notes for %d from cache (%d)", st->book->id,
                   st->nnotes);
        }
        return;
    }
    err[0] = '\0';
    if (notes_api_fetch(st, &notes, &count, err, sizeof(err)) == 0) {
        replace_notes(st, notes, count);
        cache_notes(st);
        lr_log("reader: notes loaded (%d)", st->nnotes);
    } else {
        lr_log("reader: notes load failed: %s", err);
        if (load_cached_notes(st) == 0) {
            lr_log("reader: notes for %d from cache (%d)", st->book->id,
                   st->nnotes);
        }
    }
}

/* ---- text selection ---------------------------------------------------- */

/* Collect the selection [lo, hi) with whitespace removed, capped to cap-1
 * bytes without splitting a UTF-8 sequence. */
static size_t selection_text(const rstate *st, size_t lo, size_t hi, char *out,
                             size_t cap)
{
    size_t i;
    size_t n = 0;
    size_t limit = hi < st->text_len ? hi : st->text_len;

    if (cap == 0) {
        return 0;
    }
    out[0] = '\0';
    i = lo < limit ? lo : limit;
    while (i < limit) {
        size_t at = i;
        uint32_t cp;

        if (!lr_utf8_next(st->text, limit, &i, &cp)) {
            break;
        }
        if (reader_ws(cp)) {
            continue;
        }
        if (n + (i - at) >= cap) {
            break;
        }
        memcpy(out + n, st->text + at, i - at);
        n += i - at;
    }
    out[n] = '\0';
    return n;
}

static void selection_bounds(const rstate *st, size_t *lo, size_t *hi)
{
    if (st->sel_anchor <= st->sel_focus) {
        *lo = st->sel_anchor;
        *hi = st->sel_focus;
    } else {
        *lo = st->sel_focus;
        *hi = st->sel_anchor;
    }
}

/* range_start of a selection: how many times the same whitespace-free text
 * already occurs in the whitespace-free chapter text before the selection.
 * Same non-overlapping count as the App's repeated indexOf in selOcc. */
static int selection_occ(const rstate *st, size_t lo, const char *txt)
{
    size_t nlen = strlen(txt);
    size_t flat_lo = 0;
    size_t pos = 0;
    int occ = 0;

    if (nlen == 0 || !st->flat) {
        return 0;
    }
    while (flat_lo < st->flat_len && st->flat_map[flat_lo] < lo) {
        flat_lo++;
    }
    while (pos + nlen <= flat_lo) {
        if (memcmp(st->flat + pos, txt, nlen) == 0) {
            occ++;
            pos += nlen;
        } else {
            pos++;
        }
    }
    return occ;
}

/* Character under (x, y) on the current page: its byte range [cs, ce) in
 * st->text. Returns -1 when the point is not over a text line. */
static int page_char_at(rstate *st, int x, int y, size_t *cs, size_t *ce)
{
    lr_font *f = st->scr->font;
    int justify = strcmp(st->cfg->align, "left") != 0;
    int first;
    int last;
    int li;
    int line_i;
    size_t start;
    size_t end;
    int last_of_par;
    int new_par;
    int indent;
    int x0;
    int target_w;
    int extra;
    int bonus;
    int spaces;
    int bonus_left;
    int pen;
    size_t p;
    size_t best_s = 0;
    size_t best_e = 0;
    int best_d = 0;
    int have = 0;

    if (!st->lay.pages || st->page < 0 || st->page >= st->lay.npages) {
        return -1;
    }
    if (y < st->body_top) {
        return -1;
    }
    first = st->lay.pages[st->page];
    last = (st->page + 1 < st->lay.npages) ? st->lay.pages[st->page + 1]
                                            : st->lay.nlines;
    li = (y - st->body_top) / st->line_h;
    line_i = first + li;
    if (line_i < first || line_i >= last || line_i >= st->lay.nlines) {
        return -1;
    }
    start = st->lay.lines[line_i].start;
    end = st->lay.lines[line_i].end;
    if (end <= start ||
        lr_line_is_image(st->text, start, end)) {
        return -1;
    }
    if (line_i == 0) {
        new_par = 1;
    } else {
        size_t prev_end = st->lay.lines[line_i - 1].end;

        new_par = prev_end < st->text_len && st->text[prev_end] == '\n';
    }
    indent = new_par ? st->indent : 0;
    x0 = st->cfg->margin_h + indent;
    last_of_par = (end >= st->text_len) || (st->text[end] == '\n');
    target_w = (justify && !last_of_par) ? st->width - indent : 0;
    line_slack(f, st->text, start, end, target_w, &extra, &bonus, &spaces,
               &bonus_left);
    pen = x0;
    p = start;
    while (p < end) {
        size_t next = p;
        uint32_t cp;
        int adv;
        int center;
        int d;

        if (!lr_utf8_next(st->text, end, &next, &cp)) {
            break;
        }
        if (cp == '\t') {
            cp = ' ';
        }
        adv = lr_font_advance(f, cp);
        if (extra > 0) {
            if (spaces > 0) {
                if (cp == ' ') {
                    adv += bonus;
                }
            } else {
                adv += bonus;
                if (bonus_left > 0) {
                    adv += 1;
                    bonus_left--;
                }
            }
        }
        center = pen + adv / 2;
        d = x > center ? x - center : center - x;
        if (!have || d < best_d) {
            have = 1;
            best_d = d;
            best_s = p;
            best_e = next;
        }
        pen += adv;
        p = next;
    }
    if (!have) {
        return -1;
    }
    *cs = best_s;
    *ce = best_e;
    return 0;
}

/* ---- note create / delete / update ------------------------------------- */

static void create_note_from_selection(rstate *st, const char *style)
{
    char txt[LR_NOTE_TEXT];
    char note_content[LR_NOTE_CONTENT];
    char err[256];
    char lerr[200];
    char msg[384];
    size_t lo;
    size_t hi;
    size_t nlen;
    lr_note nt;
    lr_note saved;
    int rc;

    if (!st->book) {
        set_notice(st, "本地文件不支持笔记", 4000);
        repaint_local(st);
        return;
    }
    if (!st->sel_active) {
        set_notice(st, "请先点选文字", 3000);
        repaint_local(st);
        return;
    }
    selection_bounds(st, &lo, &hi);
    nlen = selection_text(st, lo, hi, txt, sizeof(txt));
    if (nlen == 0) {
        set_notice(st, "请先点选文字", 3000);
        repaint_local(st);
        return;
    }
    if (st->book->offline) {
        set_notice(st, "离线，无法保存笔记", 4000);
        repaint_local(st);
        return;
    }

    note_content[0] = '\0';
    if (!style) {
        int r = lr_ime_edit(st->scr, lr_theme_get(st->cfg->theme), "写笔记",
                            "", note_content, sizeof(note_content),
                            reader_stopped);

        if (r != 1) {
            if (r == -1 && g_stop) {
                return;
            }
            repaint_view(st, 1);
            return;
        }
        style = "highlight";
    }

    memset(&nt, 0, sizeof(nt));
    nt.book_id = st->book->id;
    nt.chapter_index = st->chapter;
    snprintf(nt.text_content, sizeof(nt.text_content), "%s", txt);
    nt.range_start = selection_occ(st, lo, txt);
    snprintf(nt.note_content, sizeof(nt.note_content), "%s", note_content);
    snprintf(nt.style, sizeof(nt.style), "%s", style);
    snprintf(nt.color, sizeof(nt.color), "%s",
             strcmp(style, "highlight") == 0 ? "yellow" : "blue");

    err[0] = '\0';
    lerr[0] = '\0';
    rc = lr_api_note_add(st->book->net, &nt, &saved, err, sizeof(err));
    if (rc != 0 && strstr(err, "过期")) {
        if (relogin(st, lerr, sizeof(lerr)) == 0) {
            err[0] = '\0';
            rc = lr_api_note_add(st->book->net, &nt, &saved, err,
                                 sizeof(err));
        } else {
            snprintf(err, sizeof(err), "重新登录失败：%s", lerr);
        }
    }
    if (rc != 0) {
        lr_log("reader: note add failed: %s", err);
        snprintf(msg, sizeof(msg), "笔记保存失败：%s", err);
        set_notice(st, msg, 6000);
        repaint_local(st);
        return;
    }

    if (saved.id > 0 && st->nnotes < LR_NOTE_MAX) {
        lr_note *grown = lr_xrealloc(
            st->notes, (size_t)(st->nnotes + 1) * sizeof(*grown));

        st->notes = grown;
        st->notes[st->nnotes] = saved;
        st->nnotes++;
        cache_notes(st);
        lr_log("reader: note %d added ch=%d occ=%d style=%s (%lu bytes)",
               saved.id, nt.chapter_index, nt.range_start, nt.style,
               (unsigned long)nlen);
    } else {
        char rerr[160];

        rerr[0] = '\0';
        if (refresh_notes(st, rerr, sizeof(rerr)) == 0) {
            lr_log("reader: note added; list refreshed (%d)", st->nnotes);
        } else {
            lr_log("reader: note added but list refresh failed: %s", rerr);
        }
    }
    resolve_notes(st);
    st->sel_active = 0;
    st->mode = RM_PAGE;
    set_notice(st, note_content[0] ? "笔记已保存" : "已添加划线", 3000);
    repaint_view(st, 1);
}

static void delete_note_at(rstate *st, int idx)
{
    char err[256];
    char lerr[200];
    char msg[384];
    int id;
    int rc;

    if (!st->book || idx < 0 || idx >= st->nnotes) {
        return;
    }
    if (st->book->offline) {
        set_notice(st, "离线，无法删除笔记", 4000);
        repaint_local(st);
        return;
    }
    id = st->notes[idx].id;
    if (id <= 0) {
        set_notice(st, "笔记缺少编号，请刷新列表", 4000);
        repaint_local(st);
        return;
    }
    err[0] = '\0';
    lerr[0] = '\0';
    rc = lr_api_note_delete(st->book->net, id, err, sizeof(err));
    if (rc != 0 && strstr(err, "过期")) {
        if (relogin(st, lerr, sizeof(lerr)) == 0) {
            err[0] = '\0';
            rc = lr_api_note_delete(st->book->net, id, err, sizeof(err));
        } else {
            snprintf(err, sizeof(err), "重新登录失败：%s", lerr);
        }
    }
    if (rc != 0) {
        lr_log("reader: note %d delete failed: %s", id, err);
        snprintf(msg, sizeof(msg), "删除笔记失败：%s", err);
        set_notice(st, msg, 6000);
        repaint_local(st);
        return;
    }
    if (idx + 1 < st->nnotes) {
        memmove(&st->notes[idx], &st->notes[idx + 1],
                (size_t)(st->nnotes - idx - 1) * sizeof(*st->notes));
    }
    st->nnotes--;
    if (st->nnotes == 0) {
        free(st->notes);
        st->notes = NULL;
    }
    cache_notes(st);
    resolve_notes(st);
    lr_log("reader: note %d deleted", id);
    set_notice(st, "笔记已删除", 3000);
    if (st->mode == RM_NOTE_EDIT) {
        st->note_idx = -1;
        st->note_manage = 0;
        st->mode = RM_NOTES;
        repaint_view(st, 1);
    } else {
        repaint_local(st);
    }
}

/* PUT /api/notes/{id} with one re-login retry. */
static int note_update_call(rstate *st, int id, const char *style,
                            const char *content, char *err, size_t cap)
{
    char lerr[200];
    int rc;

    rc = lr_api_note_update(st->book->net, id, style, content, err, cap);
    if (rc != 0 && err && strstr(err, "过期")) {
        lerr[0] = '\0';
        if (relogin(st, lerr, sizeof(lerr)) == 0) {
            if (err && cap > 0) {
                err[0] = '\0';
            }
            rc = lr_api_note_update(st->book->net, id, style, content, err,
                                    cap);
        } else if (err && cap > 0) {
            snprintf(err, cap, "重新登录失败：%s", lerr);
        }
    }
    return rc;
}

/* ---- text selection mode ----------------------------------------------- */

#define SEL_BTN_COUNT 5

static void select_bar_rects(rstate *st, irect *bar, irect *hint,
                             irect btns[SEL_BTN_COUNT])
{
    int mh = st->cfg->margin_h;
    int width = st->scr->fb.w - 2 * mh;
    int lh = st->line_h;
    int gap = 8;
    int pad = 12;
    int hint_gap = 10;
    int bw3;
    int bw2;
    int i;

    bar->x = mh;
    bar->w = width;
    /* Hint line + two button rows (3 + 2). One row of five buttons does not
     * fit three-character labels like 下划线 / 波浪线 / 写笔记 at large type. */
    bar->h = pad + lh + hint_gap + 2 * lh + gap + pad;
    bar->y = st->scr->fb.h - st->cfg->margin_v - bar->h;
    if (bar->y < st->body_top + lh) {
        bar->y = st->body_top + lh;
    }
    hint->x = bar->x + 12;
    hint->y = bar->y + pad;
    hint->w = bar->w - 24;
    hint->h = lh;
    bw3 = (bar->w - 24 - 2 * gap) / 3;
    bw2 = (bar->w - 24 - gap) / 2;
    for (i = 0; i < 3; i++) {
        btns[i].x = bar->x + 12 + i * (bw3 + gap);
        btns[i].y = hint->y + lh + hint_gap;
        btns[i].w = bw3;
        btns[i].h = lh;
    }
    for (i = 3; i < SEL_BTN_COUNT; i++) {
        btns[i].x = bar->x + 12 + (i - 3) * (bw2 + gap);
        btns[i].y = btns[0].y + lh + gap;
        btns[i].w = bw2;
        btns[i].h = lh;
    }
}

static void paint_select(rstate *st)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    irect bar;
    irect hint;
    irect btns[SEL_BTN_COUNT];
    static const char *const labels[SEL_BTN_COUNT] = {
        "高亮", "下划线", "波浪线", "写笔记", "取消"
    };
    char text[160];
    size_t lo;
    size_t hi;
    int i;

    paint_page(st);
    lr_canvas_set_ink(c, th->ink);
    select_bar_rects(st, &bar, &hint, btns);
    lr_canvas_fill_rect(c, bar.x - 3, bar.y - 3, bar.w + 6, bar.h + 6,
                        th->muted);
    lr_canvas_fill_rect(c, bar.x, bar.y, bar.w, bar.h, th->panel);
    selection_bounds(st, &lo, &hi);
    if (st->sel_active && hi > lo && st->text) {
        char txt[80];

        selection_text(st, lo, hi, txt, sizeof(txt));
        snprintf(text, sizeof(text), "已选：%s", txt);
    } else {
        snprintf(text, sizeof(text), "%s", "点选文字：先点起点，再点终点");
    }
    lr_draw_fit(c, f, hint.x, box_baseline(f, &hint), hint.w, text);
    for (i = 0; i < SEL_BTN_COUNT; i++) {
        draw_box_button(st, &btns[i], labels[i], th->paper, th->muted);
    }
}

static void enter_select_mode(rstate *st)
{
    rmode back = st->mode == RM_NOTES ? RM_NOTES : RM_MENU;

    if (!st->book) {
        set_notice(st, "本地文件不支持笔记", 4000);
        st->mode = back;
        repaint_local(st);
        return;
    }
    if (st->book->offline) {
        set_notice(st, "离线，无法添加笔记", 4000);
        st->mode = back;
        repaint_local(st);
        return;
    }
    st->sel_anchor = 0;
    st->sel_focus = 0;
    st->sel_active = 0;
    st->mode = RM_SELECT;
    clear_notice(st);
    lr_log("reader: select mode ch=%d page=%d", st->chapter, st->page);
    repaint_view(st, 1);
}

static void select_tap(rstate *st, const lr_touch_ev *ev)
{
    irect bar;
    irect hint;
    irect btns[SEL_BTN_COUNT];
    size_t cs = 0;
    size_t ce = 0;
    int i;

    select_bar_rects(st, &bar, &hint, btns);
    for (i = 0; i < SEL_BTN_COUNT; i++) {
        if (rect_has(&btns[i], ev->x, ev->y)) {
            switch (i) {
            case 0:
                create_note_from_selection(st, "highlight");
                return;
            case 1:
                create_note_from_selection(st, "underline");
                return;
            case 2:
                create_note_from_selection(st, "wavy");
                return;
            case 3:
                create_note_from_selection(st, NULL);
                return;
            default:
                st->sel_active = 0;
                st->mode = RM_PAGE;
                clear_notice(st);
                repaint_view(st, 1);
                return;
            }
        }
    }
    if (rect_has(&bar, ev->x, ev->y)) {
        return;
    }
    if (page_char_at(st, ev->x, ev->y, &cs, &ce) != 0) {
        return;
    }
    if (!st->sel_active) {
        /* Anchor is the right edge of the first char, focus the left edge,
         * so extending left or right always keeps the first char. */
        st->sel_anchor = ce;
        st->sel_focus = cs;
        st->sel_active = 1;
    } else {
        size_t lo;
        size_t hi;

        selection_bounds(st, &lo, &hi);
        if (cs >= hi) {
            st->sel_anchor = ce;
        } else if (ce <= lo) {
            st->sel_focus = cs;
        } else {
            /* Tapped inside the selection: start over on that character. */
            st->sel_anchor = ce;
            st->sel_focus = cs;
        }
    }
    repaint_local(st);
}

/* ---- notes list and editor --------------------------------------------- */

static void notes_header_rects(rstate *st, irect *pick, irect *manage,
                               irect *back)
{
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int right = st->scr->fb.w - mh;
    int w_pick = button_width(f, "选文字");
    int w_manage = button_width(f, st->note_manage ? "完成" : "管理");
    int w_back = button_width(f, "返回");
    int y = st->cfg->margin_v;
    int h = st->line_h;

    back->x = right - w_back;
    back->y = y;
    back->w = w_back;
    back->h = h;
    manage->x = back->x - 16 - w_manage;
    manage->y = y;
    manage->w = w_manage;
    manage->h = h;
    pick->x = manage->x - 16 - w_pick;
    pick->y = y;
    pick->w = w_pick;
    pick->h = h;
}

static void paint_notes(rstate *st)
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
    int pages = (st->nnotes + rows - 1) / rows;
    int page = st->note_page;
    int asc = st->ascent;
    int desc = st->descent;
    unsigned char soft = lr_theme_shade(th, 25);
    unsigned char shade_ink = lr_theme_shade(th, 68);
    irect pick;
    irect manage;
    irect back;
    irect hdr;
    char tbuf[96];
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
    st->note_page = page;

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    if (st->book && st->book->offline) {
        snprintf(tbuf, sizeof(tbuf), "笔记 %d 条（离线）", st->nnotes);
    } else if (st->nnotes > 0) {
        snprintf(tbuf, sizeof(tbuf), "笔记 %d 条", st->nnotes);
    } else {
        snprintf(tbuf, sizeof(tbuf), "%s", "笔记");
    }
    notes_header_rects(st, &pick, &manage, &back);
    hdr.x = mh;
    hdr.y = st->cfg->margin_v;
    hdr.w = pick.x - 16 - mh;
    hdr.h = st->line_h;
    if (hdr.w < 40) {
        hdr.w = 40;
    }
    lr_draw_fit(c, f, mh, box_baseline(f, &hdr), hdr.w, tbuf);
    draw_box_button(st, &pick, "选文字", th->panel, th->muted);
    draw_box_button(st, &manage, st->note_manage ? "完成" : "管理", th->panel,
                    th->muted);
    draw_box_button(st, &back, "返回", th->panel, th->muted);
    lr_canvas_hline(c, mh, st->menu_sep_top, width, 1, th->muted);

    if (st->nnotes <= 0) {
        int cy = (top + st->body_bottom) / 2;
        int cy2 = cy + st->line_h + st->line_h / 4;

        lr_draw_fit_center(c, f, st->scr->fb.w / 2, cy, width,
                           "还没有笔记或划线");
        lr_canvas_set_ink(c, shade_ink);
        lr_draw_fit_center(c, f, st->scr->fb.w / 2, cy2, width,
                           "阅读时点中间 → 文本选择");
        lr_canvas_set_ink(c, th->ink);
    }

    for (i = 0; i < rows; i++) {
        int idx = page * rows + i;
        const lr_note *nt;
        int rtop;
        int base1;
        int base2;
        int reserve = 0;
        char label[LR_NOTE_CONTENT + 32];
        irect del;

        if (idx >= st->nnotes) {
            break;
        }
        nt = &st->notes[idx];
        rtop = top + i * row_h;
        base1 = rtop + (st->line_h - asc - desc) / 2 + asc;
        base2 = base1 + st->line_h;

        if (st->note_manage) {
            int dw = button_width(f, "删除");

            del.x = right - dw;
            del.y = rtop + (row_h - st->line_h) / 2;
            del.w = dw;
            del.h = st->line_h;
            reserve = dw + 16;
        }
        lr_draw_fit(c, f, mh, base1, width - reserve, nt->text_content);
        if (nt->note_content[0]) {
            snprintf(label, sizeof(label), "%s", nt->note_content);
        } else {
            snprintf(label, sizeof(label), "（%s）",
                     note_style_label(nt->style));
        }
        lr_canvas_set_ink(c, shade_ink);
        lr_draw_fit(c, f, mh, base2, width - reserve, label);
        lr_canvas_set_ink(c, th->ink);
        if (st->note_manage) {
            draw_box_button(st, &del, "删除", th->panel, th->muted);
        }
        if (idx + 1 < st->nnotes && i + 1 < rows) {
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, soft);
        }
    }
}

static void open_note_editor(rstate *st, int idx)
{
    if (idx < 0 || idx >= st->nnotes) {
        return;
    }
    st->note_idx = idx;
    st->mode = RM_NOTE_EDIT;
    clear_notice(st);
    lr_log("reader: note edit open %d (id %d)", idx, st->notes[idx].id);
    repaint_view(st, 1);
}

static void notes_tap(rstate *st, const lr_touch_ev *ev)
{
    irect pick;
    irect manage;
    irect back;
    int top = bm_top(st);
    int row_h = bm_row_h(st);
    int rows = bm_rows(st);
    int row;

    notes_header_rects(st, &pick, &manage, &back);
    if (rect_has(&back, ev->x, ev->y)) {
        st->note_manage = 0;
        st->note_idx = -1;
        clear_notice(st);
        st->mode = RM_PAGE;
        repaint_view(st, 1);
        return;
    }
    if (rect_has(&pick, ev->x, ev->y)) {
        enter_select_mode(st);
        return;
    }
    if (rect_has(&manage, ev->x, ev->y)) {
        st->note_manage = !st->note_manage;
        clear_notice(st);
        repaint_local(st);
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
        int idx = st->note_page * rows + row;

        if (idx < 0 || idx >= st->nnotes) {
            return;
        }
        if (st->note_manage) {
            delete_note_at(st, idx);
        } else {
            open_note_editor(st, idx);
        }
    }
}

static void open_notes_view(rstate *st)
{
    char err[256];
    char msg[384];

    if (!st->book) {
        set_notice(st, "本地文件没有笔记", 4000);
        st->mode = RM_MENU;
        repaint_view(st, 1);
        return;
    }
    err[0] = '\0';
    set_notice(st, "正在加载笔记…", 15000);
    repaint_view(st, 1);
    if (refresh_notes(st, err, sizeof(err)) != 0) {
        lr_log("reader: notes load failed: %s", err);
        if (load_cached_notes(st) != 0) {
            snprintf(msg, sizeof(msg), "笔记读取失败：%s", err);
            set_notice(st, msg, 6000);
            st->mode = RM_MENU;
            repaint_view(st, 1);
            return;
        }
        st->mode = RM_NOTES;
        st->note_page = 0;
        st->note_manage = 0;
        set_notice(st, "网络失败，显示缓存笔记", 4000);
        lr_log("reader: notes for %d from cache (%d), server failed: %s",
               st->book->id, st->nnotes, err);
        repaint_view(st, 1);
        return;
    }
    st->mode = RM_NOTES;
    st->note_page = 0;
    st->note_manage = 0;
    if (st->book->offline) {
        set_notice(st, "离线模式：笔记只读", 4000);
        lr_log("reader: notes for %d from cache (%d)", st->book->id,
               st->nnotes);
    } else {
        clear_notice(st);
        lr_log("reader: notes loaded (%d)", st->nnotes);
    }
    repaint_view(st, 1);
}

#define NOTE_EDIT_BTNS 4

static void note_edit_btn_rects(rstate *st, irect btns[NOTE_EDIT_BTNS])
{
    int mh = st->cfg->margin_h;
    int width = st->scr->fb.w - 2 * mh;
    int gap = 10;
    int bw = (width - gap * (NOTE_EDIT_BTNS - 1)) / NOTE_EDIT_BTNS;
    int y = st->scr->fb.h - st->cfg->margin_v - st->line_h;
    int i;

    for (i = 0; i < NOTE_EDIT_BTNS; i++) {
        btns[i].x = mh + i * (bw + gap);
        btns[i].y = y;
        btns[i].w = bw;
        btns[i].h = st->line_h;
    }
}

/* Draw up to max_lines wrapped UTF-8 lines with the top line's baseline at
 * y_base. Returns how many lines were used (0 when text is empty). */
static int draw_wrapped(lr_canvas *c, lr_font *f, int x, int y_base, int maxw,
                        int line_h, const char *text, int max_lines,
                        unsigned char ink)
{
    size_t len = text ? strlen(text) : 0;
    size_t i = 0;
    int line = 0;
    int pen = x;
    int line_has = 0;
    int any = 0;
    int cut = 0;

    if (max_lines < 1) {
        return 0;
    }
    lr_canvas_set_ink(c, ink);
    while (i < len && line < max_lines) {
        uint32_t cp;
        int w;

        if (!lr_utf8_next(text, len, &i, &cp)) {
            break;
        }
        if (cp == '\r') {
            continue;
        }
        if (cp == '\t') {
            cp = ' ';
        }
        if (cp == '\n') {
            if (line + 1 >= max_lines) {
                size_t q = i;

                while (q < len && (text[q] == ' ' || text[q] == '\n' ||
                                   text[q] == '\r' || text[q] == '\t')) {
                    q++;
                }
                if (q < len) {
                    cut = 1;
                }
                break;
            }
            line++;
            pen = x;
            line_has = 0;
            y_base += line_h;
            continue;
        }
        w = lr_font_advance(f, cp);
        if (line_has && pen + w > x + maxw) {
            if (line + 1 >= max_lines) {
                cut = 1;
                break;
            }
            line++;
            pen = x;
            line_has = 0;
            y_base += line_h;
        }
        lr_draw_glyph(c, f, pen, y_base, cp);
        pen += w;
        line_has = 1;
        any = 1;
    }
    if (cut) {
        lr_draw_glyph(c, f, pen, y_base, 0x2026);
        any = 1;
    }
    return any ? line + 1 : 0;
}

static void paint_note_editor(rstate *st)
{
    const lr_theme *th = lr_theme_get(st->cfg->theme);
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int width = st->scr->fb.w - 2 * mh;
    int right = st->scr->fb.w - mh;
    int asc = st->ascent;
    int desc = st->descent;
    int lh = st->line_h;
    unsigned char soft_ink = lr_theme_shade(th, 60);
    irect btns[NOTE_EDIT_BTNS];
    const lr_note *nt = NULL;
    char stylebuf[64];
    int base;
    int used;
    int max_lines;
    int btntop;

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);
    if (st->note_idx >= 0 && st->note_idx < st->nnotes) {
        nt = &st->notes[st->note_idx];
    }

    base = st->cfg->margin_v + asc;
    lr_draw_text(c, f, mh, base, "笔记");
    if (nt) {
        snprintf(stylebuf, sizeof(stylebuf), "样式：%s",
                 note_style_label(nt->style));
        lr_draw_text_right(c, f, right, base, stylebuf);
    }
    lr_canvas_hline(c, mh, st->menu_sep_top, width, 1, th->muted);

    note_edit_btn_rects(st, btns);
    btntop = btns[0].y;

    base += lh;
    lr_canvas_set_ink(c, soft_ink);
    lr_draw_text(c, f, mh, base, "原文");
    lr_canvas_set_ink(c, th->ink);
    base += lh;
    used = 0;
    if (nt) {
        used = draw_wrapped(c, f, mh, base, width, lh, nt->text_content, 4,
                            th->ink);
    }
    if (used < 1) {
        used = 1;
    }
    base += used * lh;
    lr_canvas_set_ink(c, soft_ink);
    lr_draw_text(c, f, mh, base, "笔记");
    lr_canvas_set_ink(c, th->ink);
    base += lh;
    if (nt && nt->note_content[0]) {
        max_lines = (btntop - 14 - desc - base) / lh + 1;
        if (max_lines < 1) {
            max_lines = 1;
        }
        if (max_lines > 6) {
            max_lines = 6;
        }
        draw_wrapped(c, f, mh, base, width, lh, nt->note_content, max_lines,
                     th->ink);
    } else {
        lr_canvas_set_ink(c, soft_ink);
        lr_draw_fit(c, f, mh, base, width, "（无笔记内容）");
        lr_canvas_set_ink(c, th->ink);
    }

    lr_canvas_hline(c, mh, btntop - 10, width, 1, th->muted);
    draw_box_button(st, &btns[0], "改样式", th->panel, th->muted);
    draw_box_button(st, &btns[1], "编辑笔记", th->panel, th->muted);
    draw_box_button(st, &btns[2], "删除", th->panel, th->muted);
    draw_box_button(st, &btns[3], "返回", th->panel, th->muted);
}

static const char *next_note_style(const char *style)
{
    if (strcmp(style, "highlight") == 0) {
        return "underline";
    }
    if (strcmp(style, "underline") == 0) {
        return "wavy";
    }
    return "highlight";
}

static void note_editor_tap(rstate *st, const lr_touch_ev *ev)
{
    irect btns[NOTE_EDIT_BTNS];
    char err[256];
    char msg[384];
    int i;

    note_edit_btn_rects(st, btns);
    for (i = 0; i < NOTE_EDIT_BTNS; i++) {
        if (rect_has(&btns[i], ev->x, ev->y)) {
            break;
        }
    }
    if (i == NOTE_EDIT_BTNS) {
        return;
    }
    if (st->note_idx < 0 || st->note_idx >= st->nnotes) {
        st->mode = RM_NOTES;
        repaint_view(st, 1);
        return;
    }
    if (i == 3) { /* 返回 */
        st->mode = RM_NOTES;
        st->note_idx = -1;
        clear_notice(st);
        repaint_view(st, 1);
        return;
    }
    if (st->book && st->book->offline) {
        set_notice(st, "离线，笔记只读", 4000);
        repaint_local(st);
        return;
    }
    if (!st->book) {
        return;
    }
    if (i == 0) { /* 改样式 */
        lr_note *nt = &st->notes[st->note_idx];
        const char *ns = next_note_style(nt->style);

        err[0] = '\0';
        if (note_update_call(st, nt->id, ns, NULL, err, sizeof(err)) != 0) {
            lr_log("reader: note %d style failed: %s", nt->id, err);
            snprintf(msg, sizeof(msg), "修改样式失败：%s", err);
            set_notice(st, msg, 6000);
            repaint_local(st);
            return;
        }
        snprintf(nt->style, sizeof(nt->style), "%s", ns);
        cache_notes(st);
        resolve_notes(st);
        lr_log("reader: note %d style=%s", nt->id, nt->style);
        snprintf(msg, sizeof(msg), "样式已改为：%s", note_style_label(ns));
        set_notice(st, msg, 3000);
        repaint_local(st);
        return;
    }
    if (i == 1) { /* 编辑笔记 */
        lr_note *nt = &st->notes[st->note_idx];
        char buf[LR_NOTE_CONTENT];
        int r;

        buf[0] = '\0';
        r = lr_ime_edit(st->scr, lr_theme_get(st->cfg->theme), "笔记",
                        nt->note_content, buf, sizeof(buf), reader_stopped);
        if (r != 1) {
            if (r == -1 && g_stop) {
                return;
            }
            repaint_view(st, 1);
            return;
        }
        err[0] = '\0';
        if (note_update_call(st, nt->id, NULL, buf, err, sizeof(err)) != 0) {
            lr_log("reader: note %d update failed: %s", nt->id, err);
            snprintf(msg, sizeof(msg), "笔记保存失败：%s", err);
            set_notice(st, msg, 6000);
            repaint_view(st, 1);
            return;
        }
        snprintf(nt->note_content, sizeof(nt->note_content), "%s", buf);
        cache_notes(st);
        lr_log("reader: note %d content updated", nt->id);
        set_notice(st, "笔记已保存", 3000);
        repaint_view(st, 1);
        return;
    }
    /* 删除 */
    delete_note_at(st, st->note_idx);
}

/* ---- overlay input ----------------------------------------------------- */

static void menu_tap(rstate *st, const lr_touch_ev *ev)
{
    irect panel;
    irect items[MENU_COUNT];
    int i;

    menu_layout(st, &panel, items, NULL);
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
            repaint_local(st);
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
    case 3: /* 笔记列表 */
        st->note_idx = -1;
        open_notes_view(st);
        break;
    case 4: /* 文本选择 */
        enter_select_mode(st);
        break;
    case 5: /* 排版设置 */
        st->mode = RM_SETTINGS;
        st->bm_manage = 0;
        repaint_view(st, 1);
        break;
    case 6: /* 主题：tap cycles to the next palette */
        change_style(st, STYLE_THEME_NEXT, 0);
        break;
    case 7: /* 关闭：回到书架 */
    default:
        lr_log("reader: menu close -> shelf");
        st->go_shelf = 1;
        break;
    }
}

static void settings_tap(rstate *st, const lr_touch_ev *ev)
{
    settings_ui u;
    int i;

    settings_layout(st, &u);
    if (rect_has(&u.back, ev->x, ev->y) ||
        rect_has(&u.done, ev->x, ev->y)) {
        st->mode = RM_PAGE;
        clear_notice(st);
        repaint_view(st, 1);
        return;
    }
    for (i = 0; i < SETTINGS_ROWS; i++) {
        int dir = 0;

        if (rect_has(&u.minus[i], ev->x, ev->y)) {
            dir = -1;
        } else if (rect_has(&u.plus[i], ev->x, ev->y)) {
            dir = 1;
        } else if (rect_has(&u.val[i], ev->x, ev->y)) {
            switch (i) {
            case SET_ROW_FONT:
                change_style(st, STYLE_FONT_FACE, 1);
                return;
            case SET_ROW_ALIGN:
                change_style(st, strcmp(st->cfg->align, "left") == 0
                                     ? STYLE_JUSTIFY
                                     : STYLE_LEFT,
                             0);
                return;
            case SET_ROW_THEME:
                change_style(st, STYLE_THEME_NEXT, 0);
                return;
            default:
                continue;
            }
        }
        if (dir == 0) {
            continue;
        }
        switch (i) {
        case SET_ROW_FONT:
            change_style(st, STYLE_FONT_FACE, dir);
            break;
        case SET_ROW_SIZE:
            change_style(st, STYLE_FONT, dir * 4);
            break;
        case SET_ROW_LINE:
            change_style(st, STYLE_LINE, dir * 5);
            break;
        case SET_ROW_MARGIN_H:
            change_style(st, STYLE_MARGIN_H, dir * 4);
            break;
        case SET_ROW_MARGIN_V:
            change_style(st, STYLE_MARGIN_V, dir * 4);
            break;
        case SET_ROW_ALIGN:
            change_style(st, dir < 0 ? STYLE_LEFT : STYLE_JUSTIFY, 0);
            break;
        case SET_ROW_THEME:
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
    irect back;
    int top = bm_top(st);
    int row_h = bm_row_h(st);
    int rows = bm_rows(st);
    int row;

    bm_header_rects(st, &add, &manage, &back);
    if (rect_has(&back, ev->x, ev->y)) {
        st->bm_manage = 0;
        clear_notice(st);
        st->mode = RM_PAGE;
        repaint_view(st, 1);
        return;
    }
    if (rect_has(&add, ev->x, ev->y)) {
        add_current_bookmark(st);
        return;
    }
    if (rect_has(&manage, ev->x, ev->y)) {
        st->bm_manage = !st->bm_manage;
        clear_notice(st);
        repaint_local(st);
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

static int progress_same_pos(const lr_progress *a, const lr_progress *b)
{
    double d = a->chapter_percent - b->chapter_percent;

    if (a->chapter_index != b->chapter_index) {
        return 0;
    }
    if (d < 0) {
        d = -d;
    }
    return d <= 0.11;
}

/* Called once after a real wake while the reading page is active. Fetch the
 * server row and adopt it when another device moved on:
 *  - a row equal to the locally cached position means both sides agree (or
 *    our own pending push reached the server before its response was lost):
 *    clear pending instead of jumping, and push newer live page turns.
 *  - with a known baseline, a server row equal to the baseline means nobody
 *    else wrote; local unsynced page turns are pushed instead of overwritten.
 *    A different row that is newer than local pending changes is another
 *    device's position and wins; a row no newer than local pending is our
 *    own earlier write whose response was lost, so the local page is pushed.
 *  - without a baseline (local pending from an earlier failed push), only a
 *    timestamp comparison can order the two rows; a clear server-side row is
 *    adopted unless the local pending timestamp is newer.
 * On failure or when there is nothing to adopt the old page stays intact. */
static int wake_sync_book(rstate *st)
{
    lr_book_session *book = st->book;
    lr_progress sp;
    char err[256];
    char lerr[256];
    int rc;
    int idx;
    int has_row;
    int page_dirty;
    int local_dirty;

    if (!book || !st->prog || book->offline || !book->net || !book->toc ||
        book->toc->count <= 0) {
        return 0;
    }
    if (lr_hw_wifi_enabled() == 0) {
        lr_log("reader: wake sync skipped (Wi-Fi off)");
        return 0;
    }
    page_dirty = st->saved_chapter != st->chapter ||
                 st->saved_page != st->page;
    local_dirty = st->prog->pending || page_dirty;

    memset(&sp, 0, sizeof(sp));
    err[0] = '\0';
    rc = lr_api_progress_get(book->net, book->id, &sp, err, sizeof(err));
    if (rc != 0 && strstr(err, "过期")) {
        if (relogin(st, lerr, sizeof(lerr)) == 0) {
            err[0] = '\0';
            rc = lr_api_progress_get(book->net, book->id, &sp, err,
                                     sizeof(err));
        } else {
            snprintf(err, sizeof(err), "%s", lerr);
        }
    }
    if (rc != 0) {
        lr_log("reader: wake sync progress failed: %s", err);
        return 0;
    }
    has_row = sp.last_read > 0 || sp.chapter_index > 0 ||
              sp.chapter_title[0] || sp.chapter_percent > 0 ||
              sp.progress_percent > 0 || sp.in_bookshelf;
    if (!has_row) {
        if (local_dirty) {
            save_progress(st, 1);
        } else {
            lr_log("reader: wake sync found no server progress; keeping local");
        }
        return 0;
    }
    sp.pending = 0;
    idx = sp.chapter_index;
    if (idx < 0) {
        idx = 0;
    }
    if (idx >= book->toc->count) {
        idx = book->toc->count - 1;
    }
    sp.chapter_index = idx;
    if (!sp.chapter_title[0] && book->toc->items[idx].title[0]) {
        snprintf(sp.chapter_title, sizeof(sp.chapter_title), "%s",
                 book->toc->items[idx].title);
    }

    /* Server already holds the position cached locally: either an earlier
     * push reached it after the response was lost, or both devices are at
     * the same spot. Never jump; clear pending and adopt the server's
     * timestamp, but still publish live page turns not yet in the cache. */
    if (progress_same_pos(&sp, st->prog)) {
        lr_progress p = *st->prog;

        if (page_dirty) {
            save_progress(st, 1);
            return 0;
        }
        p.pending = 0;
        if (sp.last_read > 0) {
            p.last_read = sp.last_read;
        }
        *st->prog = p;
        st->saved_pos = p;
        st->saved_pos_valid = 1;
        st->saved_chapter = st->chapter;
        st->saved_page = st->page;
        lr_cache_progress_put(book->id, &p);
        return 0;
    }

    if (st->saved_pos_valid) {
        if (progress_same_pos(&sp, &st->saved_pos)) {
            /* Server still matches the basis we last knew about: do not let
             * it replace newer local page turns; publish them right away. */
            if (sp.last_read > 0) {
                st->saved_pos.last_read = sp.last_read;
            }
            if (local_dirty) {
                save_progress(st, 1);
            }
            return 0;
        }
        if (local_dirty && sp.last_read > 0 &&
            st->prog->last_read > 0 &&
            sp.last_read <= st->prog->last_read) {
            /* The server row is no newer than our unsynced local changes (an
             * earlier pending push reached the server before its response was
             * lost). Keep the local page and force-push it. */
            save_progress(st, 1);
            return 0;
        }
        /* Different from the baseline and newer: another device wrote while
         * we slept, so the server row wins below. */
    } else {
        /* No accepted baseline and the row differs from the cached position:
         * only timestamps can order the two pending rows. A clear server row
         * is adopted unless the local pending write is newer. */
        if (sp.last_read <= 0 ||
            (st->prog->last_read > 0 &&
             sp.last_read <= st->prog->last_read)) {
            save_progress(st, 1);
            return 0;
        }
        /* A newer server row exists: it wins below. */
    }

    /* Lay out the server chapter/page, cache it locally under pending=0
     * (without echoing a POST) and refresh the panel. */
    st->remote_prog = sp;
    st->remote_apply = 1;
    rc = open_chapter(st, idx, sp.chapter_percent / 100.0);
    st->remote_apply = 0;
    if (rc != 0) {
        lr_log("reader: wake sync could not open chapter %d", idx);
        set_notice(st, "同步进度失败，请稍后重试", 2500);
        repaint_view(st, 1);
        return 0;
    }
    lr_log("reader: wake sync applied chapter=%d page=%d (%.1f%% of book)",
           sp.chapter_index, st->page, sp.progress_percent);
    set_notice(st, "已同步其他设备的阅读进度", 3000);
    repaint_view(st, 1);
    return 1;
}

static int reader_main(lr_config *cfg, lr_screen *scr, lr_book_session *book,
                       lr_progress *prog)
{
    rstate st;
    int rc = 0;
    int chapter = 0;
    double restore_pct = 0;
    unsigned int wake_seen;
    int wake_pending = 0;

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
            st.saved_pos = *prog;
            st.saved_pos_valid = !prog->pending;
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

    refresh_header_font(&st);
    compute_metrics(&st);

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
    /* Absorb any wall-clock gap from opening the book (network timeout etc.)
     * before taking the wake baseline; open_book_screen just synced progress. */
    lr_power_idle_tick();
    wake_seen = lr_power_wake_count();

    while (!g_stop) {
        lr_touch_ev ev;
        int got;
        int next;

        if (book && lr_power_wake_count() != wake_seen) {
            wake_seen = lr_power_wake_count();
            wake_pending = 1;
        }
        if (wake_pending && st.mode == RM_PAGE) {
            wake_pending = 0;
            wake_sync_book(&st);
        }
        got = lr_touch_wait(&scr->touch, 500, &ev);
        if (got < 0) {
            break;
        }
        if (book && lr_power_wake_count() != wake_seen) {
            wake_seen = lr_power_wake_count();
            wake_pending = 1;
        }
        if (wake_pending && st.mode == RM_PAGE) {
            wake_pending = 0;
            wake_sync_book(&st);
            if (!got) {
                continue;
            }
        }
        next = st.page;
        if (!got) {
            /* Clear an expired toast even without a touch, then keep the
             * overlay background clean. */
            if (st.notice[0] && st.notice_until != 0 &&
                now_ms() >= st.notice_until) {
                clear_notice(&st);
                repaint_local(&st);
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

        /* Long press no longer closes overlays: use the on-screen 返回/关闭
         * buttons instead. */
        if (ev.kind == LR_GESTURE_LONG) {
            continue;
        }

        if (st.mode == RM_MENU) {
            if (ev.kind == LR_GESTURE_TAP) {
                menu_tap(&st, &ev);
                if (st.go_toc) {
                    lr_log("reader: menu -> toc");
                    rc = LR_READER_TO_TOC;
                    goto out;
                }
                if (st.go_shelf) {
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
                    repaint_local(&st);
                }
            }
            continue;
        }
        if (st.mode == RM_SELECT) {
            if (ev.kind == LR_GESTURE_TAP) {
                select_tap(&st, &ev);
            }
            continue;
        }
        if (st.mode == RM_NOTES) {
            if (ev.kind == LR_GESTURE_TAP) {
                notes_tap(&st, &ev);
            } else if (ev.kind == LR_GESTURE_SWIPE_LEFT ||
                       ev.kind == LR_GESTURE_SWIPE_RIGHT) {
                int rows = bm_rows(&st);
                int pages = (st.nnotes + rows - 1) / rows;
                int want = st.note_page;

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
                if (want != st.note_page) {
                    st.note_page = want;
                    clear_notice(&st);
                    repaint_local(&st);
                }
            }
            continue;
        }
        if (st.mode == RM_NOTE_EDIT) {
            if (ev.kind == LR_GESTURE_TAP) {
                note_editor_tap(&st, &ev);
            }
            continue;
        }

        /* RM_PAGE: only a tap inside the central region of the screen opens
         * the reading menu; the header band opens quick settings, the left
         * and right thirds turn pages, and taps in the middle column above
         * or below the central region do nothing. Font size lives only in
         * the typography panel now. */
        switch (ev.kind) {
        case LR_GESTURE_TAP:
        {
            int cx0 = scr->fb.w * 2 / 5;
            int cx1 = scr->fb.w * 3 / 5;
            int cy0 = scr->fb.h / 4;
            int cy1 = scr->fb.h * 3 / 4;

            if (ev.y < st.body_top) {
                lr_quickpanel_open();
                continue;
            }
            if (ev.x >= cx0 && ev.x <= cx1 && ev.y >= cy0 &&
                ev.y <= cy1) {
                st.mode = RM_MENU;
                clear_notice(&st);
                repaint_view(&st, 1);
                continue;
            }
            if (ev.x > scr->fb.w * 3 / 5) {
                next = st.page + 1;
            } else if (ev.x < scr->fb.w * 2 / 5) {
                next = st.page - 1;
            }
            break;
        }
        case LR_GESTURE_SWIPE_LEFT:
            next = st.page + 1;
            break;
        case LR_GESTURE_SWIPE_RIGHT:
            next = st.page - 1;
            break;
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
            /* Like the stock Kindle reader with Page Refresh off: every page
             * turn is a partial update, with a GC16 full clear periodically
             * (full_refresh_every; stock uses about 5-6 pages). */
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
     * there, and a white page makes that transition invisible. Skip it when
     * restarting in place so the next process can paint over the page. */
    if (!g_restart) {
        lr_canvas_set_ink(&scr->cv, 0);
        lr_canvas_clear(&scr->cv, 255);
        lr_screen_present(scr, 1);
    }

    lr_api_bookmarks_free(st.bms);
    st.bms = NULL;
    lr_api_notes_free(st.notes);
    st.notes = NULL;
    free_ranges(&st);
    free_flat(&st);
    free_images(&st);
    lr_font_close(st.ui_font);
    st.ui_font = NULL;
    lr_font_close(st.header_font);
    st.header_font = NULL;
    lr_layout_free(&st.lay);
    free(st.text);
    return rc;
}

static void reader_exit_kindle(void *ctx)
{
    (void)ctx;
    g_stop = 1;
}

static void reader_restart(void *ctx)
{
    (void)ctx;
    g_restart = 1;
    g_stop = 1;
}

int lr_reader_run(lr_config *cfg)
{
    lr_screen scr;
    int rc;

    rc = lr_screen_open(&scr, cfg);
    if (rc != 0) {
        return rc;
    }
    lr_power_init(&scr, cfg);
    {
        lr_quick_hooks qh;

        memset(&qh, 0, sizeof(qh));
        qh.stopped = lr_reader_stopped;
        qh.exit_kindle = reader_exit_kindle;
        qh.restart = reader_restart;
        lr_quickpanel_init(&scr, cfg, lr_data_path("config.ini"), &qh);
    }
    rc = reader_main(cfg, &scr, NULL, NULL);
    if (g_restart) {
        rc = LR_RESTART_CODE;
    }
    lr_power_shutdown();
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

void lr_reader_request_stop(void)
{
    g_stop = 1;
}
