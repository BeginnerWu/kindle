#include "reader.h"

#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "cache.h"
#include "html.h"
#include "screen.h"
#include "text.h"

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
} rstate;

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

/* ---- painting ---------------------------------------------------------- */

static void paint_page(rstate *st)
{
    lr_canvas *c = &st->scr->cv;
    lr_font *f = st->scr->font;
    int mh = st->cfg->margin_h;
    int right = st->scr->fb.w - mh;
    int first;
    int last;
    int i;
    char buf[160];

    first = st->lay.pages ? st->lay.pages[st->page] : 0;
    last = (st->page + 1 < st->lay.npages) ? st->lay.pages[st->page + 1]
                                           : st->lay.nlines;

    lr_canvas_clear(c, 255);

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
    lr_canvas_hline(c, mh, st->sep_top, st->width, 1, 170);

    /* Body. */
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
                    last_of_par ? 0 : st->width - indent);
    }

    /* Footer. */
    {
        int pct = (int)(global_percent(st) + 0.5);
        int fy = st->footer_base - st->ascent - 6;
        char pctbuf[16];
        const char *hint = st->book ? "点右翻页·上滑调字号·长按目录"
                                    : "点右翻页·上下滑调字号·长按退出";

        lr_canvas_hline(c, mh, fy, st->width, 1, 170);
        snprintf(pctbuf, sizeof(pctbuf), "%d%%", pct);
        lr_draw_text(c, f, mh, st->footer_base, pctbuf);
        /* The hint is drawn at reading size, so at 60 px and up it no longer
         * fits beside the percentage; drop the font hint then, the log and
         * the docs still describe it. */
        if (lr_measure(f, pctbuf, 0, strlen(pctbuf)) + 28 +
                lr_measure(f, hint, 0, strlen(hint)) > st->width) {
            hint = st->book ? "点右翻页·长按目录" : "点右翻页·长按退出";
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
    paint_page(st);
    present(st, 1);
}

/* Vertical swipes resize the text in place. The layout is rebuilt from the
 * top-of-page byte offset so the reader stays on the same paragraph, and the
 * new size is written back to config.ini so it survives a restart. */
static void set_font_size(rstate *st, int px)
{
    lr_font *nf;
    lr_font *old;
    int old_h;
    int old_px;
    lr_layout nl;
    size_t anchor = 0;
    int i;

    if (px < 24) {
        px = 24;
    }
    if (px > 72) {
        px = 72;
    }
    if (px == st->cfg->font_size) {
        return;
    }

    nf = lr_font_open(st->scr->font_path, px);
    if (!nf) {
        lr_log("reader: no font at %d px", px);
        return;
    }

    if (st->lay.pages && st->page >= 0 && st->page < st->lay.npages) {
        anchor = st->lay.lines[st->lay.pages[st->page]].start;
    }

    old = st->scr->font;
    old_h = st->line_h;
    old_px = st->cfg->font_size;

    st->scr->font = nf;
    st->scr->font_px = px;
    st->cfg->font_size = px;
    st->indent = px * 2;
    st->line_h = (int)((float)px * st->cfg->line_height + 0.5f);
    st->scr->line_h = st->line_h;
    compute_metrics(st);

    if (lr_layout_run(&nl, st->text, st->text_len, reader_advance,
                      st->scr->font, st->width, st->line_h, st->body_h,
                      st->indent) != 0) {
        lr_log("reader: relayout failed at %d px", px);
        st->scr->font = old;
        st->scr->font_px = old_px;
        st->scr->line_h = old_h;
        st->cfg->font_size = old_px;
        st->indent = old_px * 2;
        st->line_h = old_h;
        compute_metrics(st);
        lr_font_close(nf);
        return;
    }

    lr_layout_free(&st->lay);
    st->lay = nl;
    lr_font_close(old);

    /* Stay on the page that contains the paragraph we were reading. */
    st->page = 0;
    for (i = 0; i < st->lay.npages; i++) {
        size_t at = st->lay.lines[st->lay.pages[i]].start;

        if (at <= anchor) {
            st->page = i;
        } else {
            break;
        }
    }

    lr_log("reader: font size %d px, %d lines, %d pages, %d lines/page", px,
           st->lay.nlines, st->lay.npages, st->lines_per_page);

    if (lr_config_save_font_size(lr_data_path("config.ini"), px) != 0) {
        lr_log("reader: could not save font_size to config.ini");
    }

    paint_page(st);
    present(st, 1);
    save_progress(st, 0);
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
        paint_page(&st);
        present(&st, 1);
        sleep_ms(8000);
        rc = 5;
        goto out;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);

    paint_page(&st);
    present(&st, 1);

    while (!g_stop) {
        lr_touch_ev ev;
        int got = lr_touch_wait(&scr->touch, 500, &ev);
        int next = st.page;

        if (got < 0) {
            break;
        }
        if (!got) {
            /* A throttled or failed push is retried once the server's window
             * has passed, even if the reader has not turned another page. */
            if (book &&
                (st.saved_chapter != st.chapter || st.saved_page != st.page) &&
                now_ms() >= st.retry_at_ms) {
                save_progress(&st, 0);
            }
            continue;
        }

        switch (ev.kind) {
        case LR_GESTURE_TAP:
            if (ev.x > scr->fb.w * 3 / 5) {
                next = st.page + 1;
            } else if (ev.x < scr->fb.w * 2 / 5) {
                next = st.page - 1;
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
            set_font_size(&st, st.cfg->font_size + 4);
            continue;
        case LR_GESTURE_SWIPE_DOWN:
            set_font_size(&st, st.cfg->font_size - 4);
            continue;
        case LR_GESTURE_LONG:
            lr_log("reader: long press at %d,%d -> %s", ev.x, ev.y,
                   book ? "toc" : "exit");
            goto out;
        default:
            break;
        }

        if (next == st.page) {
            continue;
        }
        if (next >= st.lay.npages) {
            if (book && st.chapter + 1 < book->toc->count) {
                if (open_chapter(&st, st.chapter + 1, 0) == 0) {
                    paint_page(&st);
                    present(&st, 1);
                } else {
                    restore_page_after_failure(&st);
                }
            }
            continue;
        }
        if (next < 0) {
            if (book && st.chapter > 0) {
                if (open_chapter(&st, st.chapter - 1, -1) == 0) {
                    paint_page(&st);
                    present(&st, 1);
                } else {
                    restore_page_after_failure(&st);
                }
            }
            continue;
        }

        st.page = next;
        st.turns++;
        paint_page(&st);

        {
            int every = st.cfg->full_refresh_every;
            int full = every > 0 && (st.turns % every) == 0;

            present(&st, full);
        }
        save_progress(&st, 0);
    }

out:
    if (book) {
        save_progress(&st, 1);
    }
    /* Leave the panel clean: the Kindle UI repaints on top of whatever is
     * there, and a white page makes that transition invisible. */
    lr_canvas_clear(&scr->cv, 255);
    lr_screen_present(scr, 1);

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
