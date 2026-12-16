/*
 * app.c — shelf → reader (at the saved page) → table of contents.
 *
 * The Kindle has no keyboard, so the server, user and password live in
 * config.ini; this file never asks for them. Everything is driven by taps:
 * a tap on a row opens it, a horizontal swipe pages a list, a long press goes
 * one level up (reader → toc → shelf, and exits from the shelf), a tap on the
 * footer reloads.
 */

#include "app.h"

#include <signal.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "cache.h"
#include "image.h"
#include "reader.h"
#include "screen.h"
#include "theme.h"
#include "touch.h"

#define APP_COVERS 16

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
} app;

static volatile sig_atomic_t g_quit;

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

/* Rows are laid out between the header and the footer. footer_top may be
 * NULL when the caller only needs the row count. */
static void list_geometry(app *a, int row_h, int *body_top, int *rows,
                          int *footer_top)
{
    int gap = a->scr.line_h / 3;
    int top;
    int ftop;
    int n;

    top = a->cfg->margin_v + a->scr.line_h + gap;
    ftop = a->scr.fb.h - a->cfg->margin_v - a->scr.line_h;
    if (ftop < top + row_h) {
        ftop = top + row_h;
    }
    n = (ftop - top) / row_h;
    if (n < 1) {
        n = 1;
    }
    *body_top = top;
    *rows = n;
    if (footer_top) {
        *footer_top = ftop;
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
    int text_h = 3 * a->scr.line_h + a->scr.line_h / 4;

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

/* Waits for a tap: 0 means give up (long press or a signal), 1 retry. A
 * timeout retries too: a Kindle often starts the app before Wi-Fi is up. */
static int wait_retry(app *a, int seconds)
{
    lr_touch_ev ev;
    int got;

    if (!a->scr.touch_open) {
        lr_screen_wait_touch(&a->scr, seconds * 1000);
        return 1;
    }
    got = lr_touch_wait(&a->scr.touch, seconds * 1000, &ev);
    if (got <= 0) {
        return 1;
    }
    return ev.kind == LR_GESTURE_LONG ? 0 : 1;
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

static void paint_shelf(app *a, int page, int rows)
{
    const lr_theme *th = lr_theme_get(a->cfg->theme);
    lr_canvas *c = &a->scr.cv;
    lr_font *f = a->scr.font;
    int mh = a->cfg->margin_h;
    int right = a->scr.fb.w - mh;
    int width = a->scr.fb.w - 2 * mh;
    int ascent = lr_font_ascent(f);
    int descent = lr_font_descent(f);
    int row_h = shelf_row_h(a);
    int cw;
    int ch;
    int top;
    int total = shelf_count(a);
    int pages;
    int footer_base = a->scr.fb.h - a->cfg->margin_v - descent;
    char buf[96];
    char title[96];
    int i;

    shelf_cover_size(a, &cw, &ch);
    list_geometry(a, row_h, &top, &rows, NULL);
    pages = (total + rows - 1) / rows;
    if (pages < 1) {
        pages = 1;
    }

    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);
    lr_draw_fit(c, f, mh, a->cfg->margin_v + ascent, width - 140,
                shelf_title(a, title, sizeof(title)));
    snprintf(buf, sizeof(buf), "%d / %d", page + 1, pages);
    lr_draw_text_right(c, f, right, a->cfg->margin_v + ascent, buf);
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
        base = rtop + (row_h - 3 * a->scr.line_h) / 2 + ascent;

        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit(c, f, tx, base, maxw,
                    b->title[0] ? b->title : "(no title)");
        base += a->scr.line_h;

        lr_canvas_set_ink(c, th->muted);
        lr_draw_fit(c, f, tx, base, maxw, b->author[0] ? b->author : " ");
        base += a->scr.line_h;

        if (b->chapter_title[0]) {
            snprintf(buf, sizeof(buf), "%.0f%% · %s", b->progress_percent,
                     b->chapter_title);
        } else {
            snprintf(buf, sizeof(buf), "%.0f%%", b->progress_percent);
        }
        lr_draw_fit(c, f, tx, base, maxw, buf);
        lr_canvas_set_ink(c, th->ink);

        if (i + 1 < rows && k + 1 < total) {
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, th->muted);
        }
    }

    snprintf(buf, sizeof(buf), "共 %d 本", total);
    lr_draw_text(c, f, mh, footer_base, buf);
    lr_canvas_hline(c, mh, footer_base - ascent - 6, width, 1, th->muted);
    lr_canvas_set_ink(c, th->muted);
    lr_draw_fit_right(c, f, right, footer_base, width / 2 + 120,
                      a->offline
                          ? "点书打开·点此重新联网"
                          : (a->nfolders > 0
                                 ? "点书打开·点标题分类·点此刷新"
                                 : "点书打开·左右翻页·点此刷新"));
    lr_canvas_set_ink(c, th->ink);
}

/* Paint, show, then let the covers arrive in a second, partial update. */
static void shelf_show(app *a, int page, int rows, int full)
{
    paint_shelf(a, page, rows);
    lr_screen_present(&a->scr, full);
    if (warm_shelf_covers(a, page, rows) > 0) {
        paint_shelf(a, page, rows);
        lr_screen_present(&a->scr, 0);
    }
}

static int shelf_screen(app *a)
{
    int row_h = shelf_row_h(a);
    int top;
    int rows;
    int ftop;
    int pages;
    int page = a->shelf_page;
    int turns = 0;
    int total;

    list_geometry(a, row_h, &top, &rows, &ftop);
    total = shelf_count(a);
    pages = (total + rows - 1) / rows;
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
        lr_screen_message(&a->scr, "书架是空的", "点屏幕刷新·长按退出");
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
            if (ev.kind == LR_GESTURE_LONG) {
                return -1;
            }
            if (ev.kind == LR_GESTURE_TAP) {
                return -2;
            }
        }
    }

    shelf_show(a, page, rows, 1);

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
            if (ev.y >= ftop) {
                a->shelf_page = page;
                return -2;
            }
            if (ev.y < top) {
                /* Header: cycle all → folder 1 → folder 2 → all. On a server
                 * without shelf folders this quietly does nothing. */
                if (a->nfolders > 0) {
                    a->folder_sel = next_folder(a, a->folder_sel);
                    page = 0;
                    total = shelf_count(a);
                    pages = (total + rows - 1) / rows;
                    if (pages < 1) {
                        pages = 1;
                    }
                    shelf_show(a, page, rows, 1);
                }
                break;
            }
            {
                int row = (ev.y - top) / row_h;
                int idx = -1;

                if (row >= 0 && row < rows) {
                    idx = shelf_index_at(a, page * rows + row);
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
                shelf_show(a, page, rows, (++turns % 8) == 0);
            }
            break;
        case LR_GESTURE_SWIPE_RIGHT:
            if (page > 0) {
                page--;
                shelf_show(a, page, rows, (++turns % 8) == 0);
            }
            break;
        case LR_GESTURE_LONG:
            a->shelf_page = page;
            return -1;
        default:
            break;
        }
    }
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
    int footer_base = a->scr.fb.h - a->cfg->margin_v - descent;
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

    lr_draw_text(c, f, mh, footer_base, "点章节打开·左右翻页·长按返回");
    lr_canvas_hline(c, mh, footer_base - ascent - 6, width, 1, th->muted);
}

/* Returns the chapter the user picked, or -1 to go back to the shelf. */
static int toc_screen(app *a, lr_book_session *bs, int current)
{
    int row_h = toc_row_h(a);
    int top;
    int rows;
    int pages;
    int page;
    int turns = 0;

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
                lr_screen_present(&a->scr, (++turns % 8) == 0);
            }
            break;
        case LR_GESTURE_SWIPE_RIGHT:
            if (page > 0) {
                page--;
                paint_toc(a, bs, current, page, rows);
                lr_screen_present(&a->scr, (++turns % 8) == 0);
            }
            break;
        case LR_GESTURE_LONG:
            return -1;
        default:
            break;
        }
    }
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
    return 0;
}

/* Positions written to cache/progress.json while offline, throttled or after a
 * failed push carry pending=1. Once we have a token and the shelf list again,
 * push them with force:true so the server (and the other clients) catch up. */
static void sync_pending_progress(app *a)
{
    int i;

    for (i = 0; i < a->nbooks; i++) {
        lr_book *b = &a->books[i];
        lr_progress p;
        char err[256];
        int retry = 0;

        if (lr_cache_progress_get(b->id, &p) != 0 || !p.pending) {
            continue;
        }
        err[0] = '\0';
        if (lr_api_progress_put(&a->net, b->id, &p, 1, &retry, err,
                                sizeof(err)) != 0) {
            lr_log("app: pending progress for %d not pushed: %s", b->id, err);
            continue;
        }
        p.pending = 0;
        lr_cache_progress_put(b->id, &p);
        b->chapter_index = p.chapter_index;
        b->progress_percent = p.progress_percent;
        snprintf(b->chapter_title, sizeof(b->chapter_title), "%s",
                 p.chapter_title);
        lr_log("app: pushed pending progress for %d (ch %d, %.1f%%)", b->id,
               p.chapter_index, p.progress_percent);
    }
}

/* Retries up to `attempts` times (each failure waits 10 s for Wi-Fi, or the
 * user long-presses to stop waiting). A fresh Kindle often starts the app
 * before Wi-Fi is up, so the first start without a cache gets 10 tries; once
 * a cached shelf exists one try is enough and the app goes offline instead. */
static int connect_server(app *a, int attempts)
{
    int attempt;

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

    if (a.scr.no_cjk) {
        lr_screen_message(&a.scr, "No Chinese font",
                          "copy a .ttf to lightreader/fonts");
        lr_screen_wait_touch(&a.scr, 30000);
        rc = 6;
        goto done;
    }

    if (!a.scr.touch_open) {
        lr_screen_message(&a.scr, "无法打开触摸屏", cfg->touch_device);
        lr_screen_wait_touch(&a.scr, 15000);
        rc = 5;
        goto done;
    }

    if (cfg->server[0] == '\0' || cfg->user[0] == '\0' ||
        cfg->pass[0] == '\0') {
        /* The server answers 400 ("请输入用户名和密码") when either field is
         * blank, which looks like a protocol problem but is a config one. */
        lr_log("app: config incomplete: url=%d user=%d pass=%d (%s)",
               cfg->server[0] != '\0', cfg->user[0] != '\0',
               cfg->pass[0] != '\0', lr_data_path("config.ini"));
        lr_screen_message(&a.scr, "请先填写 config.ini",
                          "需要 url / username / password");
        lr_screen_wait_touch(&a.scr, 30000);
        rc = 7;
        goto done;
    }

    if (lr_net_init(&a.net, cfg->server, "", cfg->connect_timeout,
                    cfg->read_timeout) != 0) {
        lr_screen_message(&a.scr, "服务器地址无效", cfg->server);
        lr_screen_wait_touch(&a.scr, 30000);
        rc = 8;
        goto done;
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
                /* The footer is also the "reconnect" button while offline:
                 * one quick login attempt, and on failure go straight back to
                 * the cached shelf instead of a long retry loop. */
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

        {
            lr_book *book = &a.books[sel];
            lr_progress prog;
            lr_toc toc;
            lr_book_session session;
            int chapter;

            memset(&prog, 0, sizeof(prog));
            {
                lr_progress local;
                int have_local =
                    lr_cache_progress_get(book->id, &local) == 0;

                if (a.offline) {
                    if (have_local) {
                        prog = local;
                        lr_log("app: progress for %d from cache (ch %d)",
                               book->id, prog.chapter_index);
                    }
                } else if (have_local && local.pending) {
                    /* Offline work wins over an older server row; try once
                     * more to push it before reading. */
                    a.err[0] = '\0';
                    if (lr_api_progress_put(&a.net, book->id, &local, 1, NULL,
                                            a.err, sizeof(a.err)) == 0) {
                        local.pending = 0;
                        lr_cache_progress_put(book->id, &local);
                        lr_log("app: pending progress for %d pushed (ch %d)",
                               book->id, local.chapter_index);
                    } else {
                        lr_log("app: progress for %d stays local: %s", book->id,
                               a.err);
                    }
                    prog = local;
                } else if (lr_api_progress_get(&a.net, book->id, &prog, a.err,
                                               sizeof(a.err)) == 0) {
                    lr_cache_progress_put(book->id, &prog);
                } else {
                    lr_log("app: progress for %d: %s", book->id, a.err);
                    /* A 401 here has one fix: log in again, ask once more. */
                    if (strstr(a.err, "过期") && connect_server(&a, 3) == 0 &&
                        lr_api_progress_get(&a.net, book->id, &prog, a.err,
                                            sizeof(a.err)) == 0) {
                        lr_cache_progress_put(book->id, &prog);
                    } else if (have_local) {
                        prog = local;
                    } else {
                        memset(&prog, 0, sizeof(prog));
                    }
                }
            }

            if (a.offline) {
                if (lr_cache_toc_get(book->id, &toc) != 0) {
                    lr_log("app: offline and no cached toc for %d", book->id);
                    lr_screen_message(&a.scr, "目录尚未缓存", book->title);
                    wait_retry(&a, 5);
                    continue;
                }
                lr_log("app: toc for %d from cache (%d chapters)", book->id,
                       toc.count);
            } else {
                lr_screen_message(&a.scr, "正在加载目录", book->title);
                if (lr_api_toc(&a.net, book->id, &toc, a.err, sizeof(a.err)) !=
                    0) {
                    lr_log("app: toc for %d: %s", book->id, a.err);
                    if (strstr(a.err, "过期") && connect_server(&a, 3) == 0) {
                        continue;
                    }
                    if (lr_cache_toc_get(book->id, &toc) == 0) {
                        lr_log("app: toc for %d from cache after error "
                               "(%d chapters)", book->id, toc.count);
                    } else {
                        lr_screen_message(&a.scr, "目录加载失败", a.err);
                        wait_retry(&a, 10);
                        continue;
                    }
                } else {
                    lr_cache_toc_put(book->id, &toc);
                }
            }
            if (toc.count <= 0) {
                lr_screen_message(&a.scr, "目录为空", book->title);
                wait_retry(&a, 5);
                lr_api_toc_free(&toc);
                continue;
            }

            memset(&session, 0, sizeof(session));
            session.net = &a.net;
            session.id = book->id;
            session.offline = a.offline;
            snprintf(session.title, sizeof(session.title), "%s",
                     book->title);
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

                install_signals();
                if (g_quit) {
                    break;
                }
                /* Open straight at the saved chapter and percentage, like the
                 * App does; the TOC is one long press away. */
                lr_reader_run_book(cfg, &a.scr, &session, &prog);
                chapter = prog.chapter_index;
                install_signals();
                if (g_quit || lr_reader_stopped()) {
                    break;
                }
                picked = toc_screen(&a, &session, chapter);
                if (picked < 0) {
                    break;
                }
                prog.chapter_index = picked;
                prog.chapter_percent = 0;
                chapter = picked;
            }

            if (g_quit || lr_reader_stopped()) {
                lr_api_toc_free(&toc);
                break;
            }

            book->progress_percent = prog.progress_percent;
            book->chapter_index = prog.chapter_index;
            snprintf(book->chapter_title, sizeof(book->chapter_title), "%s",
                     prog.chapter_title);
            lr_api_toc_free(&toc);
        }
    }

done:
    if (a.scr.canvas) {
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
    lr_screen_close(&a.scr);
    return rc;
}
