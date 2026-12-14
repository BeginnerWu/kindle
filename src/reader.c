#include "reader.h"

#include <signal.h>
#include <time.h>
#include <unistd.h>

#include "fb.h"
#include "font.h"
#include "text.h"
#include "touch.h"
#include "ui.h"

typedef struct {
    lr_config *cfg;

    lr_fb fb;
    lr_touch touch;
    lr_font *font;

    unsigned char *canvas;
    lr_canvas cv;

    char *text;
    size_t text_len;
    lr_layout lay;
    char title[128];
    char font_path[512];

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

static void compute_metrics(rstate *st)
{
    int gap = st->line_h / 3;
    int h = st->fb.h;

    st->ascent = lr_font_ascent(st->font);
    st->descent = lr_font_descent(st->font);
    st->width = st->fb.w - 2 * st->cfg->margin_h;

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

/* ---- painting --------------------------------------------------------- */

static void paint_page(rstate *st)
{
    lr_canvas *c = &st->cv;
    lr_font *f = st->font;
    int mh = st->cfg->margin_h;
    int right = st->fb.w - mh;
    int first;
    int last;
    int i;
    char buf[160];

    first = st->lay.pages ? st->lay.pages[st->page] : 0;
    last = (st->page + 1 < st->lay.npages) ? st->lay.pages[st->page + 1]
                                           : st->lay.nlines;

    lr_canvas_clear(c, 255);

    /* Header: title on the left, page counter on the right. */
    lr_draw_text(c, f, mh, st->header_base, st->title);
    snprintf(buf, sizeof(buf), "%d / %d", st->page + 1, st->lay.npages);
    lr_draw_text_right(c, f, right, st->header_base, buf);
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
        int pct = st->lay.npages > 0
                      ? (int)(((long)(st->page + 1) * 100L) / st->lay.npages)
                      : 100;
        int fy = st->footer_base - st->ascent - 6;
        char pctbuf[16];
        const char *hint = "点右翻页·上下滑调字号·长按退出";

        lr_canvas_hline(c, mh, fy, st->width, 1, 170);
        snprintf(pctbuf, sizeof(pctbuf), "%d%%", pct);
        lr_draw_text(c, f, mh, st->footer_base, pctbuf);
        /* The hint is drawn at reading size, so at 60 px and up it no longer
         * fits beside the percentage; drop the font hint then, the log and
         * the docs still describe it. */
        if (lr_measure(f, pctbuf, 0, strlen(pctbuf)) + 28 +
                lr_measure(f, hint, 0, strlen(hint)) > st->width) {
            hint = "点右翻页·长按退出";
        }
        lr_draw_text_right(c, f, right, st->footer_base, hint);
    }
}

static void present(rstate *st, int full)
{
    /* Rewrite the whole canvas, every time. A page turn used to redraw only
     * from the top margin down, so anything the framework had painted above
     * it (its status bar, a store page) was never touched; and a partial
     * update cannot erase pixels the panel got from someone else. One memcpy
     * more, still a single refresh. */
    lr_fb_blit(&st->fb, st->cv.px, 0, 0, st->cv.w, st->cv.h);
    lr_fb_update(&st->fb, 0, 0, st->fb.w, st->fb.h, full);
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

    nf = lr_font_open(st->font_path, px);
    if (!nf) {
        lr_log("reader: no font at %d px", px);
        return;
    }

    if (st->lay.pages && st->page >= 0 && st->page < st->lay.npages) {
        anchor = st->lay.lines[st->lay.pages[st->page]].start;
    }

    old = st->font;
    old_h = st->line_h;
    old_px = st->cfg->font_size;

    st->font = nf;
    st->cfg->font_size = px;
    st->indent = px * 2;
    st->line_h = (int)((float)px * st->cfg->line_height + 0.5f);
    compute_metrics(st);

    if (lr_layout_run(&nl, st->text, st->text_len, reader_advance, st->font,
                      st->width, st->line_h, st->body_h, st->indent) != 0) {
        lr_log("reader: relayout failed at %d px", px);
        st->font = old;
        st->line_h = old_h;
        st->cfg->font_size = old_px;
        st->indent = old_px * 2;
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
}

/* Shown before the reader is ready: a font is missing, or the text file is. */
static void show_message(rstate *st, const char *line1, const char *line2)
{
    int cy = st->fb.h / 2;

    lr_canvas_clear(&st->cv, 255);
    if (line1) {
        lr_draw_text_center(&st->cv, st->font, st->fb.w / 2, cy - 40, line1);
    }
    if (line2) {
        lr_draw_text_center(&st->cv, st->font, st->fb.w / 2, cy + 20, line2);
    }
    lr_fb_blit(&st->fb, st->cv.px, 0, 0, st->cv.w, st->cv.h);
    lr_fb_update(&st->fb, 0, 0, st->fb.w, st->fb.h, 1);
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

int lr_reader_run(lr_config *cfg)
{
    rstate st;
    const char *text_path;
    int rc = 0;

    memset(&st, 0, sizeof(st));
    st.cfg = cfg;

    if (lr_fb_open(&st.fb, "/dev/fb0") != 0) {
        lr_log("reader: no framebuffer, giving up");
        return 1;
    }

    st.canvas = lr_xmalloc((size_t)st.fb.w * (size_t)st.fb.h);
    lr_canvas_init(&st.cv, st.canvas, st.fb.w, st.fb.h);

    /* Font first: without it nothing else can be drawn, not even an error.
     * A face with Latin glyphs but no renderable Chinese is worse than none:
     * it turns the whole book into boxes, so it is never used as a fallback. */
    if (!lr_font_find(cfg->font, 1, st.font_path, sizeof(st.font_path))) {
        lr_log("reader: no font can render 中文; looking for one to show a hint");
        if (!lr_font_find(cfg->font, 0, st.font_path, sizeof(st.font_path))) {
            lr_log("reader: no usable font at all");
            free(st.canvas);
            lr_fb_close(&st.fb);
            return 2;
        }
        st.font = lr_font_open(st.font_path, cfg->font_size);
        if (!st.font) {
            free(st.canvas);
            lr_fb_close(&st.fb);
            return 2;
        }
        st.line_h = (int)((float)cfg->font_size * cfg->line_height + 0.5f);
        compute_metrics(&st);
        show_message(&st, "No Chinese font",
                     "copy a .ttf to lightreader/fonts");
        lr_log("reader: hint shown, font=%s", st.font_path);
        if (lr_touch_open(&st.touch, cfg->touch_device) == 0) {
            lr_touch_ev ev;

            lr_touch_wait(&st.touch, 30000, &ev);
            lr_touch_close(&st.touch);
        } else {
            sleep_ms(15000);
        }
        lr_font_close(st.font);
        free(st.canvas);
        lr_fb_close(&st.fb);
        return 6;
    }
    st.font = lr_font_open(st.font_path, cfg->font_size);
    if (!st.font) {
        free(st.canvas);
        lr_fb_close(&st.fb);
        return 2;
    }
    lr_log("reader: font=%s size=%d", st.font_path, cfg->font_size);

    st.line_h = (int)((float)cfg->font_size * cfg->line_height + 0.5f);
    compute_metrics(&st);

    text_path = resolve_text_path(cfg);
    st.text = lr_read_file(text_path, &st.text_len);
    if (!st.text) {
        lr_log("reader: cannot read %s", text_path);
        show_message(&st, "Cannot read text file", text_path);
        if (lr_touch_open(&st.touch, cfg->touch_device) == 0) {
            lr_touch_ev ev;

            lr_touch_wait(&st.touch, 15000, &ev);
            lr_touch_close(&st.touch);
        } else {
            sleep_ms(15000);
        }
        lr_font_close(st.font);
        free(st.canvas);
        lr_fb_close(&st.fb);
        return 3;
    }
    base_name(text_path, st.title, sizeof(st.title));
    lr_log("reader: text=%s (%lu bytes)", text_path,
           (unsigned long)st.text_len);

    {
        int indent = cfg->font_size * 2;

        st.indent = indent;
        if (lr_layout_run(&st.lay, st.text, st.text_len, reader_advance,
                          st.font, st.width, st.line_h, st.body_h,
                          indent) != 0) {
            lr_log("reader: layout failed");
            lr_layout_free(&st.lay);
            free(st.text);
            lr_font_close(st.font);
            free(st.canvas);
            lr_fb_close(&st.fb);
            return 4;
        }
    }
    lr_log("reader: %d lines, %d pages, %d lines/page", st.lay.nlines,
           st.lay.npages, st.lines_per_page);

    if (lr_touch_open(&st.touch, cfg->touch_device) != 0) {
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
        int got = lr_touch_wait(&st.touch, 500, &ev);
        int next = st.page;

        if (got < 0) {
            break;
        }
        if (!got) {
            continue;
        }

        switch (ev.kind) {
        case LR_GESTURE_TAP:
            if (ev.x > st.fb.w * 3 / 5) {
                next = st.page + 1;
            } else if (ev.x < st.fb.w * 2 / 5) {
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
            lr_log("reader: long press at %d,%d -> exit", ev.x, ev.y);
            g_stop = 1;
            continue;
        default:
            break;
        }

        if (next == st.page) {
            continue;
        }
        if (next < 0) {
            next = 0;
        }
        if (next >= st.lay.npages) {
            next = st.lay.npages - 1;
        }
        if (next == st.page) {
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
    }

out:
    lr_touch_close(&st.touch);
    /* Leave the panel clean: the Kindle UI repaints on top of whatever is
     * there, and a white page makes that transition invisible. */
    lr_canvas_clear(&st.cv, 255);
    lr_fb_blit(&st.fb, st.cv.px, 0, 0, st.cv.w, st.cv.h);
    lr_fb_update(&st.fb, 0, 0, st.fb.w, st.fb.h, 1);

    lr_layout_free(&st.lay);
    free(st.text);
    lr_font_close(st.font);
    free(st.canvas);
    lr_fb_close(&st.fb);
    return rc;
}
