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
#include "reader.h"
#include "screen.h"
#include "touch.h"

typedef struct {
    lr_config *cfg;
    lr_screen scr;
    lr_net net;
    lr_book *books;
    int nbooks;
    int shelf_page;
    int offline; /* working from the on-disk cache; no server round trip */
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

static int shelf_row_h(const app *a)
{
    return a->scr.line_h + a->scr.line_h / 2;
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

static void paint_shelf(app *a, int page, int rows)
{
    lr_canvas *c = &a->scr.cv;
    lr_font *f = a->scr.font;
    int mh = a->cfg->margin_h;
    int right = a->scr.fb.w - mh;
    int width = a->scr.fb.w - 2 * mh;
    int ascent = lr_font_ascent(f);
    int descent = lr_font_descent(f);
    int row_h = shelf_row_h(a);
    int top;
    int pages = (a->nbooks + rows - 1) / rows;
    int footer_base = a->scr.fb.h - a->cfg->margin_v - descent;
    char buf[80];
    int i;

    if (pages < 1) {
        pages = 1;
    }
    list_geometry(a, row_h, &top, &rows, NULL);

    lr_canvas_clear(c, 255);
    lr_draw_text(c, f, mh, a->cfg->margin_v + ascent,
                 a->offline ? "书架（离线）" : "书架");
    snprintf(buf, sizeof(buf), "%d / %d", page + 1, pages);
    lr_draw_text_right(c, f, right, a->cfg->margin_v + ascent, buf);
    lr_canvas_hline(c, mh, top - (a->scr.line_h / 6) - 1, width, 1, 170);

    for (i = 0; i < rows; i++) {
        int idx = page * rows + i;
        lr_book *b;
        int rtop;
        int base;
        int mw;
        char meta[32];

        if (idx >= a->nbooks) {
            break;
        }
        b = &a->books[idx];
        rtop = top + i * row_h;
        base = rtop + (row_h - ascent - descent) / 2 + ascent;

        snprintf(meta, sizeof(meta), "%.0f%%", b->progress_percent);
        mw = lr_measure(f, meta, 0, strlen(meta));
        lr_draw_text_right(c, f, right, base, meta);
        lr_draw_fit(c, f, mh, base, width - mw - 24,
                    b->title[0] ? b->title : "(no title)");

        if (idx + 1 < a->nbooks && i + 1 < rows) {
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, 205);
        }
    }

    snprintf(buf, sizeof(buf), "共 %d 本", a->nbooks);
    lr_draw_text(c, f, mh, footer_base, buf);
    lr_canvas_hline(c, mh, footer_base - ascent - 6, width, 1, 170);
    lr_draw_fit_right(c, f, right, footer_base, width / 2 + 80,
                      a->offline ? "点书打开·点此重新联网"
                                 : "点书打开·左右翻页·点此刷新");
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

    list_geometry(a, row_h, &top, &rows, &ftop);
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

    paint_shelf(a, page, rows);
    lr_screen_present(&a->scr, 1);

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
            {
                int row = (ev.y - top) / row_h;
                int idx = page * rows + row;

                if (ev.y >= top && row >= 0 && row < rows && idx >= 0 &&
                    idx < a->nbooks) {
                    a->shelf_page = page;
                    return idx;
                }
            }
            break;
        case LR_GESTURE_SWIPE_LEFT:
            if (page + 1 < pages) {
                page++;
                paint_shelf(a, page, rows);
                lr_screen_present(&a->scr, (++turns % 8) == 0);
            }
            break;
        case LR_GESTURE_SWIPE_RIGHT:
            if (page > 0) {
                page--;
                paint_shelf(a, page, rows);
                lr_screen_present(&a->scr, (++turns % 8) == 0);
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

    lr_canvas_clear(c, 255);
    snprintf(buf, sizeof(buf), "目录  %d / %d", page + 1, pages);
    lr_draw_fit(c, f, mh, a->cfg->margin_v + ascent,
                width - lr_measure(f, buf, 0, strlen(buf)) - 24, bs->title);
    lr_draw_text_right(c, f, right, a->cfg->margin_v + ascent, buf);
    lr_canvas_hline(c, mh, top - (a->scr.line_h / 6) - 1, width, 1, 170);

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
            lr_canvas_hline(c, mh, rtop + row_h - 1, width, 1, 205);
        }
    }

    lr_draw_text(c, f, mh, footer_base, "点章节打开·左右翻页·长按返回");
    lr_canvas_hline(c, mh, footer_base - ascent - 6, width, 1, 170);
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
    lr_api_books_free(a.books);
    lr_screen_close(&a.scr);
    return rc;
}
