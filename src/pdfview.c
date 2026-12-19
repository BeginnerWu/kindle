/*
 * pdfview.c — PDF page view, zoom/crop/pan, jump dialog and progress sync.
 *
 * Rendering happens synchronously into the screen canvas (full refresh per
 * page, like text pages). Crop mode finds the content bounding box after a
 * fit-page render and renders once more into that box so the margins vanish
 * without losing sharpness.
 */
#include "pdfview.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "api.h"
#include "cache.h"
#include "ime.h"
#include "pdf.h"
#include "power.h"
#include "quickpanel.h"
#include "theme.h"
#include "touch.h"
#include "ui.h"

#define PV_TOP 72

typedef struct {
    lr_screen *scr;
    lr_config *cfg;
    lr_net *net;
    lr_progress *prog;
    int book_id;
    int offline;
    int (*stopped)(void);
    const lr_theme *th;
    lr_pdf *pdf;
    lr_font *hfont;
    char title[LR_BOOK_TITLE];
    char path[700];
    int npages;
    int page;
    int fit_width; /* 0 fit page, 1 fit width */
    int crop;      /* auto-crop white margins */
    float pan_px;  /* vertical scroll in fit-width mode, pixels */
    float vw;
    float vh;
    unsigned char *tmp; /* scratch canvas for crop detection */
    unsigned char *backup; /* canvas backup while the menu is open */
    int saved_page;
    int saved_ms_set;
    long long saved_ms;
    long long retry_ms;
} pv_state;

static long long pv_now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
}

static unsigned char theme_muted(const pv_state *s)
{
    return s->th->muted;
}

static void pv_fill_rect(lr_canvas *c, int x, int y, int w, int h,
                         unsigned char v)
{
    lr_canvas_fill_rect(c, x, y, w, h, v);
}

static void pv_mode_label(const pv_state *s, char *out, size_t cap)
{
    if (s->crop) {
        snprintf(out, cap, "裁边");
    } else if (s->fit_width) {
        snprintf(out, cap, "适合宽度");
    } else {
        snprintf(out, cap, "适合页面");
    }
}

static void pv_draw_header(pv_state *s)
{
    lr_canvas *c = &s->scr->cv;
    int w = s->scr->fb.w;
    lr_font *hf = s->hfont ? s->hfont : s->scr->font;
    char right[80];
    char mode[40];

    pv_fill_rect(c, 0, 0, w, PV_TOP, s->th->paper);
    lr_canvas_hline(c, 0, PV_TOP - 1, w, 1, theme_muted(s));
    lr_canvas_set_ink(c, s->th->ink);
    lr_draw_fit(c, hf, 24, 46, w - 300, s->title);
    pv_mode_label(s, mode, sizeof(mode));
    snprintf(right, sizeof(right), "%d / %d · %s", s->page + 1, s->npages,
             mode);
    lr_canvas_set_ink(c, s->th->muted);
    lr_draw_fit_right(c, hf, w - 24, 46, 260, right);
}

/* Renders the current page using fit-page/fit-width/crop. Returns 0 on
 * success. The header is drawn afterwards so a tall fit-width page never
 * paints over it. */
static int pv_render(pv_state *s)
{
    lr_canvas *c = &s->scr->cv;
    int w = s->scr->fb.w;
    int h = s->scr->fb.h;
    int area_y = PV_TOP;
    int area_h = h - PV_TOP;
    float paper = (float)s->th->paper;
    float ink = (float)s->th->ink;
    int rc;

    if (area_h < 40) {
        area_h = h;
        area_y = 0;
    }
    if (s->crop) {
        float s0 = (float)w / s->vw;
        float sy = (float)area_h / s->vh;
        int ox;
        int oy;
        int bx0;
        int by0;
        int bx1;
        int by1;
        int x;
        int y;
        float vx0;
        float vy0;
        float vx1;
        float vy1;
        float sc;
        float ox2;
        float oy2;
        lr_canvas tmpcv;

        if (sy < s0) {
            s0 = sy;
        }
        ox = (int)(((float)w - s->vw * s0) * 0.5f);
        oy = area_y + (int)(((float)area_h - s->vh * s0) * 0.5f);
        lr_canvas_init(&tmpcv, s->tmp, w, h);
        if (lr_pdf_render_page(s->pdf, s->page, &tmpcv, s->th->paper,
                               s->th->ink, s0, (float)ox, (float)oy) != 0) {
            return -1;
        }
        bx0 = w;
        by0 = h;
        bx1 = 0;
        by1 = 0;
        for (y = area_y; y < h; y++) {
            const unsigned char *row = s->tmp + (size_t)y * (size_t)w;

            for (x = 0; x < w; x++) {
                int d = (int)row[x] - (int)paper;

                if (d < 0) {
                    d = -d;
                }
                if (d > 24) {
                    if (x < bx0) {
                        bx0 = x;
                    }
                    if (x > bx1) {
                        bx1 = x;
                    }
                    if (y < by0) {
                        by0 = y;
                    }
                    if (y > by1) {
                        by1 = y;
                    }
                }
            }
        }
        if (bx1 <= bx0 || by1 <= by0) {
            bx0 = ox;
            by0 = oy;
            bx1 = ox + (int)(s->vw * s0);
            by1 = oy + (int)(s->vh * s0);
        }
        bx0 -= 8;
        by0 -= 8;
        bx1 += 8;
        by1 += 8;
        vx0 = ((float)bx0 - (float)ox) / s0;
        vy0 = ((float)by0 - (float)oy) / s0;
        vx1 = ((float)bx1 - (float)ox) / s0;
        vy1 = ((float)by1 - (float)oy) / s0;
        if (vx0 < 0.0f) {
            vx0 = 0.0f;
        }
        if (vy0 < 0.0f) {
            vy0 = 0.0f;
        }
        if (vx1 > s->vw) {
            vx1 = s->vw;
        }
        if (vy1 > s->vh) {
            vy1 = s->vh;
        }
        if (vx1 - vx0 < 1.0f || vy1 - vy0 < 1.0f) {
            vx0 = 0.0f;
            vy0 = 0.0f;
            vx1 = s->vw;
            vy1 = s->vh;
        }
        sc = (float)w / (vx1 - vx0);
        sy = (float)area_h / (vy1 - vy0);
        if (sy < sc) {
            sc = sy;
        }
        ox2 = ((float)w - (vx1 - vx0) * sc) * 0.5f - vx0 * sc;
        oy2 = (float)area_y + ((float)area_h - (vy1 - vy0) * sc) * 0.5f -
              vy0 * sc;
        rc = lr_pdf_render_page(s->pdf, s->page, c, s->th->paper, s->th->ink,
                                sc, ox2, oy2);
        if (rc != 0) {
            return -1;
        }
    } else {
        float sc;
        float ox;
        float oy;
        float sy;

        if (s->fit_width) {
            sc = (float)w / s->vw;
            sy = (float)area_h / s->vh;
            if (sy > sc) {
                /* Whole page fits horizontally; centre it vertically. */
                oy = (float)area_y + ((float)area_h - s->vh * sc) * 0.5f;
                s->pan_px = 0.0f;
            } else {
                float maxpan = s->vh * sc - (float)area_h;

                if (s->pan_px < 0.0f) {
                    s->pan_px = 0.0f;
                }
                if (s->pan_px > maxpan) {
                    s->pan_px = maxpan;
                }
                oy = (float)area_y - s->pan_px;
            }
            ox = 0.0f;
        } else {
            sc = (float)w / s->vw;
            sy = (float)area_h / s->vh;
            if (sy < sc) {
                sc = sy;
            }
            ox = ((float)w - s->vw * sc) * 0.5f;
            oy = (float)area_y + ((float)area_h - s->vh * sc) * 0.5f;
            s->pan_px = 0.0f;
        }
        rc = lr_pdf_render_page(s->pdf, s->page, c, s->th->paper, s->th->ink,
                                sc, ox, oy);
        if (rc != 0) {
            return -1;
        }
    }
    (void)ink;
    pv_draw_header(s);
    lr_screen_present(s->scr, 1);
    return 0;
}

static void pv_clamp_progress(pv_state *s, double pct, int *page)
{
    double f;
    int p;

    if (s->npages <= 1) {
        *page = 0;
        return;
    }
    f = pct / 100.0 * (double)(s->npages - 1);
    p = (int)(f + 0.5);
    if (p < 0) {
        p = 0;
    }
    if (p >= s->npages) {
        p = s->npages - 1;
    }
    *page = p;
}

static void pv_progress_fill(pv_state *s, lr_progress *p)
{
    double pct = 0.0;

    if (s->npages > 1) {
        pct = (double)s->page * 100.0 / (double)(s->npages - 1);
        pct = floor(pct * 10.0 + 0.5) / 10.0;
    }
    memset(p, 0, sizeof(*p));
    p->chapter_index = 0;
    snprintf(p->chapter_title, sizeof(p->chapter_title), "第 %d / %d 页",
             s->page + 1, s->npages);
    p->chapter_percent = pct;
    p->progress_percent = pct;
    p->scroll_top = s->page;
    p->in_bookshelf = s->prog ? s->prog->in_bookshelf : 0;
    p->pending = 1;
}

static void pv_save_progress(pv_state *s, int force)
{
    lr_progress p;
    char err[256];
    long long now;
    int retry_after = 0;
    int rc;

    if (!s->prog) {
        return;
    }
    if (!force && s->saved_ms_set && s->saved_page == s->page) {
        return;
    }
    now = pv_now_ms();
    if (!force && s->saved_ms_set && s->cfg &&
        now - s->saved_ms <
            (long long)s->cfg->progress_debounce * 1000LL) {
        return;
    }
    pv_progress_fill(s, &p);
    lr_cache_progress_put(s->book_id, &p);
    *s->prog = p;
    s->saved_ms = now;
    s->saved_ms_set = 1;

    if (s->offline || !s->net) {
        s->saved_page = s->page;
        return;
    }
    if (!force && now < s->retry_ms) {
        return;
    }
    err[0] = '\0';
    rc = lr_api_progress_put(s->net, s->book_id, &p, force, &retry_after, err,
                             sizeof(err));
    if (rc < 0 && strstr(err, "过期") && s->cfg && s->cfg->user[0]) {
        if (lr_api_login(s->net, s->cfg->user, s->cfg->pass, err,
                         sizeof(err)) == 0) {
            err[0] = '\0';
            rc = lr_api_progress_put(s->net, s->book_id, &p, force,
                                     &retry_after, err, sizeof(err));
        }
    }
    if (rc == 0) {
        p.pending = 0;
        lr_cache_progress_put(s->book_id, &p);
        *s->prog = p;
        s->saved_page = s->page;
        s->retry_ms = 0;
        lr_log("pdfview: progress saved page=%d/%d (%.1f%%)", s->page + 1,
               s->npages, p.chapter_percent);
    } else if (rc > 0) {
        s->retry_ms = now + (long long)retry_after * 1000LL;
        lr_log("pdfview: progress deferred (retry in %ds)", retry_after);
    } else {
        s->retry_ms = now + 10000;
        lr_log("pdfview: progress save failed: %s", err);
    }
}

static void pv_go_page(pv_state *s, int page)
{
    if (page < 0) {
        page = 0;
    }
    if (page >= s->npages) {
        page = s->npages - 1;
    }
    if (page == s->page) {
        return;
    }
    s->page = page;
    s->pan_px = 0.0f;
    {
        float vw = 0.0f;
        float vh = 0.0f;

        if (lr_pdf_page_info(s->pdf, page, &vw, &vh, NULL) == 0 && vw > 0.0f &&
            vh > 0.0f) {
            s->vw = vw;
            s->vh = vh;
        }
    }
    if (pv_render(s) != 0) {
        lr_log("pdfview: render failed on page %d", page + 1);
    }
    pv_save_progress(s, 0);
}

static void pv_draw_button(lr_canvas *c, lr_font *f, int x, int y, int w,
                           int h, const char *label, unsigned char paper,
                           unsigned char ink, unsigned char edge)
{
    pv_fill_rect(c, x, y, w, h, edge);
    pv_fill_rect(c, x + 3, y + 3, w - 6, h - 6, paper);
    lr_canvas_set_ink(c, ink);
    lr_draw_fit_center(c, f, x + w / 2, y + h / 2 + 10, w - 30, label);
}

static int pv_menu(pv_state *s)
{
    lr_screen *scr = s->scr;
    lr_canvas *c = &scr->cv;
    int w = scr->fb.w;
    int h = scr->fb.h;
    int pw = 620;
    int ph = 440;
    int px = (w - pw) / 2;
    int py = (h - ph) / 2;
    int bw = 260;
    int bh = 120;
    int bx0 = px + 40;
    int bx1 = px + pw - 40 - bw;
    int by0 = py + 110;
    int by1 = by0 + bh + 24;
    lr_font *f = s->hfont ? s->hfont : scr->font;
    int result = 0;
    char fit_label[64];
    char crop_label[64];
    int i;

    if (!s->backup) {
        s->backup = lr_xmalloc((size_t)w * (size_t)h);
    }
    memcpy(s->backup, c->px, (size_t)w * (size_t)h);
    pv_fill_rect(c, px, py, pw, ph, theme_muted(s));
    pv_fill_rect(c, px + 4, py + 4, pw - 8, ph - 8, s->th->paper);
    lr_canvas_set_ink(c, s->th->ink);
    lr_draw_fit_center(c, f, w / 2, py + 62, pw - 80, "PDF 菜单");
    snprintf(fit_label, sizeof(fit_label), "缩放：%s",
             s->fit_width ? "适合宽度" : "适合页面");
    snprintf(crop_label, sizeof(crop_label), "裁边：%s",
             s->crop ? "已开启" : "已关闭");
    pv_draw_button(c, f, bx0, by0, bw, bh, fit_label, s->th->paper,
                   s->th->ink, theme_muted(s));
    pv_draw_button(c, f, bx1, by0, bw, bh, crop_label, s->th->paper,
                   s->th->ink, theme_muted(s));
    pv_draw_button(c, f, bx0, by1, bw, bh, "跳页", s->th->paper, s->th->ink,
                   theme_muted(s));
    pv_draw_button(c, f, bx1, by1, bw, bh, "关闭", s->th->paper, s->th->ink,
                   theme_muted(s));
    lr_screen_present(scr, 1);

    for (;;) {
        lr_touch_ev ev;
        int got;

        if (s->stopped && s->stopped()) {
            break;
        }
        got = lr_touch_wait(&scr->touch, 500, &ev);
        if (got < 0) {
            break;
        }
        if (!got) {
            pv_save_progress(s, 0);
            continue;
        }
        if (ev.kind == LR_GESTURE_LONG) {
            break;
        }
        if (ev.kind != LR_GESTURE_TAP) {
            continue;
        }
        if (ev.x >= bx0 && ev.x < bx0 + bw && ev.y >= by0 &&
            ev.y < by0 + bh) {
            s->fit_width = s->fit_width ? 0 : 1;
            s->crop = 0;
            s->pan_px = 0.0f;
            break;
        }
        if (ev.x >= bx1 && ev.x < bx1 + bw && ev.y >= by0 &&
            ev.y < by0 + bh) {
            s->crop = s->crop ? 0 : 1;
            s->pan_px = 0.0f;
            break;
        }
        if (ev.x >= bx0 && ev.x < bx0 + bw && ev.y >= by1 &&
            ev.y < by1 + bh) {
            char init[24];
            char out[24];

            snprintf(init, sizeof(init), "%d", s->page + 1);
            if (lr_ime_edit(scr, s->th, "跳转到页", init, out, sizeof(out),
                            s->stopped) == 1) {
                int v = atoi(out);

                if (v >= 1 && v <= s->npages) {
                    int old = s->page;

                    s->page = v - 1;
                    s->pan_px = 0.0f;
                    if (old != s->page) {
                        result = 1;
                    }
                }
            }
            break;
        }
        if (ev.x >= bx1 && ev.x < bx1 + bw && ev.y >= by1 &&
            ev.y < by1 + bh) {
            result = 2;
            break;
        }
        /* Tap outside closes the menu. */
        if (ev.x < px || ev.x >= px + pw || ev.y < py || ev.y >= py + ph) {
            break;
        }
    }
    memcpy(c->px, s->backup, (size_t)w * (size_t)h);
    lr_screen_present(scr, 1);
    (void)i;
    return result;
}

int lr_pdf_run(lr_screen *scr, lr_config *cfg, lr_net *net, int book_id,
               const char *title, const char *path, int offline,
               lr_progress *prog, int (*stopped)(void))
{
    pv_state s;
    char err[200];
    float vw = 0.0f;
    float vh = 0.0f;
    int rc = 0;

    if (!scr || !path) {
        return -1;
    }
    memset(&s, 0, sizeof(s));
    s.scr = scr;
    s.cfg = cfg;
    s.net = net;
    s.prog = prog;
    s.book_id = book_id;
    s.offline = offline;
    s.stopped = stopped;
    s.th = lr_theme_get(cfg ? cfg->theme : "light");
    snprintf(s.title, sizeof(s.title), "%s",
             (title && title[0]) ? title : "PDF");
    snprintf(s.path, sizeof(s.path), "%s", path);

    lr_log("pdfview: open book=%d path=%s", book_id, path);
    s.pdf = lr_pdf_open_file(path, err, sizeof(err));
    if (!s.pdf) {
        lr_log("pdfview: cannot open: %s", err);
        lr_screen_message(scr, "PDF 打开失败", err);
        lr_screen_wait_touch(scr, 5000);
        return -1;
    }
    s.npages = lr_pdf_page_count(s.pdf);
    if (s.npages <= 0 ||
        lr_pdf_page_info(s.pdf, 0, &vw, &vh, NULL) != 0 || vw <= 0.0f ||
        vh <= 0.0f) {
        lr_pdf_close(s.pdf);
        lr_screen_message(scr, "PDF 没有可用页面", s.title);
        lr_screen_wait_touch(scr, 5000);
        return -1;
    }
    if (scr->font_path[0]) {
        lr_pdf_set_fallback_font(s.pdf, scr->font_path);
        s.hfont = lr_font_open(scr->font_path, 28);
    }
    if (!s.hfont) {
        s.hfont = scr->font;
    }
    s.tmp = lr_xmalloc((size_t)scr->fb.w * (size_t)scr->fb.h);
    s.page = 0;
    if (prog) {
        pv_clamp_progress(&s, prog->chapter_percent, &s.page);
    }
    if (lr_pdf_page_info(s.pdf, s.page, &s.vw, &s.vh, NULL) != 0) {
        s.vw = vw;
        s.vh = vh;
    }
    if (pv_render(&s) != 0) {
        lr_log("pdfview: initial render failed");
        rc = -1;
    }

    while (rc == 0) {
        lr_touch_ev ev;
        int got;
        int area_y = PV_TOP;
        int area_h = scr->fb.h - PV_TOP;

        if (stopped && stopped()) {
            break;
        }
        got = lr_touch_wait(&scr->touch, 500, &ev);
        if (got < 0) {
            break;
        }
        if (!got) {
            pv_save_progress(&s, 0);
            continue;
        }
        if (ev.kind == LR_GESTURE_LONG) {
            break;
        }
        if (ev.kind == LR_GESTURE_TAP) {
            if (ev.y < PV_TOP) {
                lr_quickpanel_open();
                continue;
            }
            if (ev.x < scr->fb.w * 2 / 5) {
                pv_go_page(&s, s.page - 1);
            } else if (ev.x > scr->fb.w * 3 / 5) {
                pv_go_page(&s, s.page + 1);
            } else if (ev.y >= area_y + area_h / 4 &&
                       ev.y <= area_y + area_h * 3 / 4) {
                int mr = pv_menu(&s);

                if (mr == 2) {
                    break;
                }
                if (lr_pdf_page_info(s.pdf, s.page, &s.vw, &s.vh, NULL) !=
                    0) {
                    s.vw = vw;
                    s.vh = vh;
                }
                if (pv_render(&s) != 0) {
                    rc = -1;
                    break;
                }
                pv_save_progress(&s, 0);
            }
        } else if (ev.kind == LR_GESTURE_SWIPE_LEFT) {
            pv_go_page(&s, s.page + 1);
        } else if (ev.kind == LR_GESTURE_SWIPE_RIGHT) {
            pv_go_page(&s, s.page - 1);
        } else if (ev.kind == LR_GESTURE_SWIPE_UP ||
                   ev.kind == LR_GESTURE_SWIPE_DOWN) {
            if (s.fit_width && !s.crop) {
                float before = s.pan_px;

                s.pan_px -= (float)ev.dy;
                if (pv_render(&s) != 0) {
                    rc = -1;
                    break;
                }
                if (before == s.pan_px) {
                    /* nothing moved: page stays as rendered */
                }
            }
        }
    }
    pv_save_progress(&s, 1);
    lr_log("pdfview: close book=%d page=%d/%d", book_id, s.page + 1,
           s.npages);
    if (s.hfont && s.hfont != scr->font) {
        lr_font_close(s.hfont);
    }
    lr_pdf_close(s.pdf);
    free(s.tmp);
    free(s.backup);
    return rc;
}
