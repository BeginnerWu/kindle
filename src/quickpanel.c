/*
 * quickpanel.c — Kindle-style pull-down quick settings + settings pages.
 *
 * Everything is drawn in the app's 8bpp grayscale canvas. The overlay saves
 * the canvas under it, dims the page, draws the light sheet and restores the
 * original canvas when closed, so screens underneath do not need to repaint.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "quickpanel.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "offline.h"
#include "hw.h"
#include "ime.h"
#include "login.h"
#include "net.h"
#include "theme.h"
#include "touch.h"
#include "ui.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define QP_TOP_ZONE 48
/* A pull-down may start anywhere in the app header band, not only inside the
 * 48 px top strip: the gesture is recognised by where the finger went down. */
#define QP_SWIPE_ZONE 140
#define MAIN_PH 928
#define SETTINGS_PH 1190

/* Light e-ink palette: pale sheet, white cards and a clearly darker border
 * so every card and page edge reads on the 16-shade panel. */
#define C_PANEL 232
#define C_CARD 252
#define C_EDGE 112
#define C_TXT 20
#define C_MUTED 84
#define C_ACTIVE 252
#define C_ACTIVE_EDGE 20
#define C_ACTIVE_FG 20
#define C_ACTIVE_MUTED 84
#define C_TRACK_OFF 176
#define C_KNOB 252
#define C_SEP 164
#define C_DIM_DIV 2

enum {
    QP_MAIN = 0,
    QP_WIFI,
    QP_SETTINGS,
    QP_SERVER,
    QP_USER,
    QP_ABOUT
};

enum {
    IC_PLANE = 0,
    IC_WIFI,
    IC_GEAR,
    IC_SYNC,
    IC_SERVER,
    IC_USER,
    IC_INFO,
    IC_SLEEP,
    IC_OFFLINE,
    IC_KINDLE
};

typedef struct {
    unsigned char *buf;
    size_t len;
    size_t cap;
} qp_blob;

typedef struct {
    lr_screen *scr;
    lr_config *cfg;
    char cfg_path[512];
    lr_quick_hooks hooks;
    lr_font *fbig;
    lr_font *fsmall;

    int in_panel;
    int busy; /* set while IME owns the screen */
    int state;
    /* Background snapshot compressed losslessly (row repeat + delta RLE).
     * One copy is enough: panels decode the original and dim it with a SIMD
     * byte shift, so snapshotting does not encode the screen twice. Typical
     * pages pack to tens of KB. */
    qp_blob bg;
    int bg_w;
    int bg_h;
    /* -1: canvas no longer holds the dimmed backdrop (an overlay painted
     * over it); 0: snapshot just taken, not dimmed yet; otherwise the
     * height of the panel currently covering the top of the canvas. */
    int painted_ph;
    /* Panel state and local-update cadence of the last qp_paint(). A repaint
     * within the same state and height only changes the panel area, so it can
     * use a GL16 partial update with a periodic GC16 clear. */
    int painted_state;
    int local_paints;
    char notice[192];

    int wifi_on;
    int wifi_connected;
    char wifi_ssid[96];
    lr_wifi_net nets[LR_WIFI_MAX];
    int nnets;
    int scan_failed;

    int bl_max;
    int bl;

    lr_device_info dev;
    lr_storage_info sto;
} qp_state;

static qp_state g;

/* ---- small drawing helpers ---------------------------------------------- */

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

static void outline_rrect(lr_canvas *c, int x, int y, int w, int h, int r,
                          int t, unsigned char edge, unsigned char inner)
{
    int ir;

    fill_rrect(c, x, y, w, h, r, edge);
    if (t <= 0) {
        return;
    }
    ir = r - t;
    if (ir < 0) {
        ir = 0;
    }
    fill_rrect(c, x + t, y + t, w - 2 * t, h - 2 * t, ir, inner);
}

static void thick_line(lr_canvas *c, int x0, int y0, int x1, int y1,
                       int thickness, unsigned char v)
{
    int dx = x1 - x0;
    int dy = y1 - y0;
    int adx = dx < 0 ? -dx : dx;
    int ady = dy < 0 ? -dy : dy;
    int steps = adx > ady ? adx : ady;
    int rad = thickness / 2;
    int i;

    if (rad < 1) {
        rad = 1;
    }
    if (steps < 1) {
        lr_canvas_fill_circle(c, x0, y0, rad, v);
        return;
    }
    for (i = 0; i <= steps; i++) {
        int x = x0 + dx * i / steps;
        int y = y0 + dy * i / steps;

        lr_canvas_fill_circle(c, x, y, rad, v);
    }
}

static void fill_poly(lr_canvas *c, const int *pxs, const int *pys, int n,
                      unsigned char v)
{
    int ymin = pys[0];
    int ymax = pys[0];
    int y;
    int i;
    double xs[32];

    for (i = 1; i < n; i++) {
        if (pys[i] < ymin) {
            ymin = pys[i];
        }
        if (pys[i] > ymax) {
            ymax = pys[i];
        }
    }
    for (y = ymin; y <= ymax; y++) {
        int m = 0;
        int j;

        for (i = 0; i < n; i++) {
            int j2 = (i + 1) % n;
            int y1 = pys[i];
            int y2 = pys[j2];

            if ((y1 <= y && y2 > y) || (y2 <= y && y1 > y)) {
                double t = ((double)y + 0.5 - (double)y1) /
                           ((double)y2 - (double)y1);
                double x = (double)pxs[i] +
                           t * ((double)pxs[j2] - (double)pxs[i]);

                if (m < 32) {
                    xs[m++] = x;
                }
            }
        }
        for (i = 0; i < m; i++) {
            for (j = i + 1; j < m; j++) {
                if (xs[j] < xs[i]) {
                    double tmp = xs[i];

                    xs[i] = xs[j];
                    xs[j] = tmp;
                }
            }
        }
        for (i = 0; i + 1 < m; i += 2) {
            int x0 = (int)floor(xs[i] + 0.5);
            int x1 = (int)floor(xs[i + 1] + 0.5);

            if (x1 > x0) {
                lr_canvas_fill_rect(c, x0, y, x1 - x0, 1, v);
            }
        }
    }
}

static void draw_arc(lr_canvas *c, int cx, int cy, int r, double a0,
                     double a1, int thickness, unsigned char v)
{
    int steps = (int)(fabs(a1 - a0) * r / 1.5) + 4;
    int rad = thickness / 2;
    int i;

    if (rad < 1) {
        rad = 1;
    }
    for (i = 0; i <= steps; i++) {
        double a = a0 + (a1 - a0) * (double)i / (double)steps;
        int x = cx + (int)floor(cos(a) * (double)r + 0.5);
        int y = cy + (int)floor(sin(a) * (double)r + 0.5);

        lr_canvas_fill_circle(c, x, y, rad, v);
    }
}

/* ---- text helpers -------------------------------------------------------- */

static int base_top(lr_font *f, int top)
{
    return top + lr_font_ascent(f);
}

static int base_mid(lr_font *f, int cy)
{
    return cy + (lr_font_ascent(f) - lr_font_descent(f)) / 2;
}

static void text_left(lr_canvas *c, lr_font *f, int x, int top,
                      const char *s, unsigned char v)
{
    lr_canvas_set_ink(c, v);
    lr_draw_text(c, f, x, base_top(f, top), s);
}

static void text_left_fit(lr_canvas *c, lr_font *f, int x, int top, int maxw,
                          const char *s, unsigned char v)
{
    lr_canvas_set_ink(c, v);
    lr_draw_fit(c, f, x, base_top(f, top), maxw, s);
}

static void text_right_fit(lr_canvas *c, lr_font *f, int right, int top,
                           int maxw, const char *s, unsigned char v)
{
    lr_canvas_set_ink(c, v);
    lr_draw_fit_right(c, f, right, base_top(f, top), maxw, s);
}

static void text_center(lr_canvas *c, lr_font *f, int cx, int cy,
                        const char *s, unsigned char v)
{
    lr_canvas_set_ink(c, v);
    lr_draw_text_center(c, f, cx, base_mid(f, cy), s);
}

static void text_center_fit(lr_canvas *c, lr_font *f, int cx, int cy,
                            int maxw, const char *s, unsigned char v)
{
    lr_canvas_set_ink(c, v);
    lr_draw_fit_center(c, f, cx, base_mid(f, cy), maxw, s);
}

/* ---- icons --------------------------------------------------------------- */

static void icon_plane(lr_canvas *c, int cx, int cy, unsigned char v)
{
    static const int xs[] = {
        0, 5, 5, 36, 36, 5, 5, 15, 15, 0, -15, -15, -5, -5, -36, -36, -5, -5
    };
    static const int ys[] = {
        -36, -29, -8, 12, 20, 8, 24, 33, 39, 32, 39, 33, 24, 8, 20, 12, -8, -29
    };
    int px[18];
    int py[18];
    int i;

    for (i = 0; i < 18; i++) {
        px[i] = cx + xs[i];
        py[i] = cy + ys[i];
    }
    fill_poly(c, px, py, 18, v);
}

static void icon_wifi(lr_canvas *c, int cx, int cy, unsigned char v)
{
    static const int radii[] = {14, 27, 40};
    int ay = cy + 18;
    int i;

    for (i = 0; i < 3; i++) {
        draw_arc(c, cx, ay, radii[i], -135.0 * M_PI / 180.0,
                 -45.0 * M_PI / 180.0, 6, v);
    }
    lr_canvas_fill_circle(c, cx, ay, 6, v);
}

static void icon_gear(lr_canvas *c, int cx, int cy, unsigned char v,
                      unsigned char hole)
{
    int k;

    for (k = 0; k < 8; k++) {
        double a = (double)k * M_PI / 4.0;
        double ca = cos(a);
        double sa = sin(a);
        double nx = -sa;
        double ny = ca;
        static const double rr[4] = {17.0, 31.0, 31.0, 17.0};
        static const double hh[4] = {6.7, 5.2, -5.2, -6.7};
        int px[4];
        int py[4];
        int i;

        for (i = 0; i < 4; i++) {
            px[i] = cx + (int)floor(ca * rr[i] + nx * hh[i] + 0.5);
            py[i] = cy + (int)floor(sa * rr[i] + ny * hh[i] + 0.5);
        }
        fill_poly(c, px, py, 4, v);
    }
    lr_canvas_fill_circle(c, cx, cy, 25, v);
    lr_canvas_fill_circle(c, cx, cy, 10, hole);
}

static void icon_arrow_head(lr_canvas *c, int cx, int cy, int r,
                            double angle, unsigned char v)
{
    double ca = cos(angle);
    double sa = sin(angle);
    double tx = -sa;
    double ty = ca;
    int px[3];
    int py[3];

    px[0] = cx + (int)floor(ca * r + tx * 15 + 0.5);
    py[0] = cy + (int)floor(sa * r + ty * 15 + 0.5);
    px[1] = cx + (int)floor(ca * r - tx * 3 + ca * 11 + 0.5);
    py[1] = cy + (int)floor(sa * r - ty * 3 + sa * 11 + 0.5);
    px[2] = cx + (int)floor(ca * r - tx * 3 - ca * 11 + 0.5);
    py[2] = cy + (int)floor(sa * r - ty * 3 - sa * 11 + 0.5);
    fill_poly(c, px, py, 3, v);
}

static void icon_sync(lr_canvas *c, int cx, int cy, unsigned char v)
{
    int r = 25;

    draw_arc(c, cx, cy, r, 205.0 * M_PI / 180.0, 335.0 * M_PI / 180.0,
             7, v);
    icon_arrow_head(c, cx, cy, r, 335.0 * M_PI / 180.0, v);
    draw_arc(c, cx, cy, r, 25.0 * M_PI / 180.0, 155.0 * M_PI / 180.0,
             7, v);
    icon_arrow_head(c, cx, cy, r, 155.0 * M_PI / 180.0, v);
}

static void icon_chevron(lr_canvas *c, int cx, int cy, unsigned char v,
                         int left)
{
    if (left) {
        thick_line(c, cx + 6, cy - 13, cx - 7, cy, 5, v);
        thick_line(c, cx - 7, cy, cx + 6, cy + 13, 5, v);
    } else {
        thick_line(c, cx - 6, cy - 13, cx + 7, cy, 5, v);
        thick_line(c, cx + 7, cy, cx - 6, cy + 13, 5, v);
    }
}

static void icon_server(lr_canvas *c, int cx, int cy, unsigned char v,
                        unsigned char bg)
{
    int dy;

    for (dy = -27; dy <= 5; dy += 32) {
        outline_rrect(c, cx - 27, cy + dy, 54, 22, 5, 4, v, bg);
        lr_canvas_fill_circle(c, cx - 15, cy + dy + 11, 4, v);
        lr_canvas_fill_rect(c, cx - 4, cy + dy + 9, 20, 4, v);
    }
}

static void icon_user(lr_canvas *c, int cx, int cy, unsigned char v)
{
    lr_canvas_fill_circle(c, cx, cy - 15, 12, v);
    draw_arc(c, cx, cy + 24, 23, 190.0 * M_PI / 180.0,
             350.0 * M_PI / 180.0, 11, v);
}

static void icon_info(lr_canvas *c, int cx, int cy, unsigned char v,
                      unsigned char bg)
{
    lr_canvas_fill_circle(c, cx, cy, 27, v);
    lr_canvas_fill_circle(c, cx, cy, 23, bg);
    lr_canvas_fill_circle(c, cx, cy - 13, 5, v);
    thick_line(c, cx, cy - 3, cx, cy + 15, 5, v);
}

/* Crescent moon: a filled disc with an offset background-coloured disc. */
static void icon_sleep(lr_canvas *c, int cx, int cy, unsigned char v,
                       unsigned char bg)
{
    lr_canvas_fill_circle(c, cx, cy, 25, v);
    lr_canvas_fill_circle(c, cx + 11, cy - 8, 21, bg);
}

/* Archive box with a check mark: a fully cached book. */
static void icon_offline(lr_canvas *c, int cx, int cy, unsigned char v,
                         unsigned char bg)
{
    outline_rrect(c, cx - 24, cy - 25, 48, 17, 4, 4, v, bg);
    outline_rrect(c, cx - 20, cy - 5, 40, 30, 4, 4, v, bg);
    thick_line(c, cx - 9, cy + 9, cx - 2, cy + 16, 5, v);
    thick_line(c, cx - 2, cy + 16, cx + 11, cy + 2, 5, v);
}

/* Door frame with an arrow leaving to the left: return to the Kindle UI. */
static void icon_kindle(lr_canvas *c, int cx, int cy, unsigned char v,
                        unsigned char bg)
{
    outline_rrect(c, cx - 2, cy - 24, 30, 48, 5, 4, v, bg);
    thick_line(c, cx + 4, cy, cx - 25, cy, 6, v);
    thick_line(c, cx - 25, cy, cx - 13, cy - 11, 6, v);
    thick_line(c, cx - 25, cy, cx - 13, cy + 11, 6, v);
}

static void paint_icon(lr_canvas *c, int kind, int cx, int cy,
                       unsigned char fg, unsigned char bg)
{
    switch (kind) {
    case IC_PLANE:
        icon_plane(c, cx, cy, fg);
        break;
    case IC_WIFI:
        icon_wifi(c, cx, cy, fg);
        break;
    case IC_GEAR:
        icon_gear(c, cx, cy, fg, bg);
        break;
    case IC_SYNC:
        icon_sync(c, cx, cy, fg);
        break;
    case IC_SERVER:
        icon_server(c, cx, cy, fg, bg);
        break;
    case IC_USER:
        icon_user(c, cx, cy, fg);
        break;
    case IC_SLEEP:
        icon_sleep(c, cx, cy, fg, bg);
        break;
    case IC_OFFLINE:
        icon_offline(c, cx, cy, fg, bg);
        break;
    case IC_KINDLE:
        icon_kindle(c, cx, cy, fg, bg);
        break;
    case IC_INFO:
    default:
        icon_info(c, cx, cy, fg, bg);
        break;
    }
}

static void paint_toggle(lr_canvas *c, int x, int y, int on)
{
    unsigned char track = on ? C_ACTIVE_EDGE : C_TRACK_OFF;
    unsigned char knob = C_KNOB;
    int kx = x + (on ? 62 : 22);

    fill_rrect(c, x, y, 84, 44, 22, track);
    lr_canvas_fill_circle(c, kx, y + 22, 16, knob);
}

/* ---- panel chrome -------------------------------------------------------- */

static int panel_w(void)
{
    return g.scr->fb.w;
}

static void panel_base(lr_canvas *c, int ph)
{
    int w = panel_w();

    /* Top corners start exactly at y=0 so the top edge stays flush with the
     * screen; only the bottom corners are rounded. lr_canvas_fill_rect now
     * shrinks clipped rectangles, so nothing spills below ph. */
    fill_rrect(c, 0, -28, w, ph + 28, 28, C_PANEL);
}

static void draw_handle(lr_canvas *c)
{
    fill_rrect(c, panel_w() / 2 - 56, 16, 112, 8, 4, C_EDGE);
}

static void draw_back_button(lr_canvas *c, int *hit)
{
    outline_rrect(c, 56, 42, 132, 58, 14, 2, C_EDGE, C_CARD);
    icon_chevron(c, 88, 71, C_TXT, 1);
    text_center(c, g.fsmall, 136, 71, "返回", C_TXT);
    if (hit) {
        hit[0] = 56;
        hit[1] = 42;
        hit[2] = 132;
        hit[3] = 58;
    }
}

static int hit_rect(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && y >= ry && x < rx + rw && y < ry + rh;
}

static void sub_header(lr_canvas *c, const char *title)
{
    int w = panel_w();

    draw_handle(c);
    draw_back_button(c, NULL);
    text_center_fit(c, g.fbig, w / 2, 68, w - 320, title, C_TXT);
}

static void footer_line(lr_canvas *c, int ph, const char *fallback)
{
    const char *s = g.notice[0] ? g.notice : fallback;
    unsigned char v = g.notice[0] ? C_TXT : C_MUTED;

    text_center_fit(c, g.fsmall, panel_w() / 2, ph - 44,
                    panel_w() - 112, s, v);
}

/* ---- quick settings main panel ------------------------------------------ */

static void paint_tile(lr_canvas *c, int x, int y, int w, int h,
                       const char *title, const char *status, int icon,
                       int active, int toggle, int arrow)
{
    unsigned char bg = active ? C_ACTIVE : C_CARD;
    unsigned char edge = active ? C_ACTIVE_EDGE : C_EDGE;
    unsigned char fg = active ? C_ACTIVE_FG : C_TXT;
    unsigned char sub = active ? C_ACTIVE_MUTED : C_MUTED;
    int ix = x + 56;
    int iy = y + 56;

    fill_rrect(c, x, y, w, h, 20, edge);
    fill_rrect(c, x + 2, y + 2, w - 4, h - 4, 18, bg);
    paint_icon(c, icon, ix, iy, fg, bg);
    if (toggle >= 0) {
        paint_toggle(c, x + w - 40 - 84, y + 34, toggle);
    }
    if (arrow) {
        icon_chevron(c, x + w - 50, iy, sub, 0);
    }
    text_left_fit(c, g.fbig, x + 40, y + 104, w - 80, title, fg);
    text_left_fit(c, g.fsmall, x + 40, y + 162, w - 80, status, sub);
}

static void main_geom(int *m, int *tw, int *th, int *y1, int *y2,
                      int *by)
{
    int w = panel_w();
    int gap = 24;

    *m = 56;
    *th = 214;
    *tw = (w - 2 * (*m) - gap) / 2;
    *y1 = 146;
    *y2 = *y1 + *th + gap;
    *by = *y2 + *th + gap;
}

static void brightness_geom(int *left, int *right, int *cy, int *minus_x,
                            int *plus_x, int *btn_y)
{
    int m;
    int tw;
    int th;
    int y1;
    int y2;
    int by;
    int w;

    main_geom(&m, &tw, &th, &y1, &y2, &by);
    w = panel_w();
    *left = m + 136;
    *right = w - m - 136;
    *cy = by + 128;
    *minus_x = m + 40;
    *plus_x = w - m - 104;
    *btn_y = by + 96;
}

static void paint_brightness(lr_canvas *c, int by)
{
    int m;
    int tw;
    int th;
    int y1;
    int y2;
    int w = panel_w();
    int bh = 196;
    int left;
    int right;
    int cy;
    int minus_x;
    int plus_x;
    int btn_y;
    int kx;
    int frac;
    char buf[48];

    main_geom(&m, &tw, &th, &y1, &y2, &by);
    brightness_geom(&left, &right, &cy, &minus_x, &plus_x, &btn_y);

    outline_rrect(c, m, by, w - 2 * m, bh, 20, 2, C_EDGE, C_CARD);
    text_left(c, g.fbig, m + 40, by + 26, "亮度", C_TXT);
    text_left(c, g.fsmall, m + 136, by + 40, "背光", C_MUTED);
    snprintf(buf, sizeof(buf), "%d / %d", g.bl, g.bl_max);
    text_right_fit(c, g.fsmall, w - m - 40, by + 38, 180, buf, C_MUTED);

    outline_rrect(c, minus_x, btn_y, 64, 64, 14, 3, C_EDGE, C_CARD);
    thick_line(c, minus_x + 20, btn_y + 32, minus_x + 44, btn_y + 32, 5,
               C_TXT);
    outline_rrect(c, plus_x, btn_y, 64, 64, 14, 3, C_EDGE, C_CARD);
    thick_line(c, plus_x + 20, btn_y + 32, plus_x + 44, btn_y + 32, 5,
               C_TXT);
    thick_line(c, plus_x + 32, btn_y + 20, plus_x + 32, btn_y + 44, 5,
               C_TXT);

    fill_rrect(c, left, cy - 5, right - left, 10, 5, C_TRACK_OFF);
    frac = g.bl_max > 0 ? g.bl * 100 / g.bl_max : 0;
    kx = left + (right - left) * frac / 100;
    if (kx > left) {
        fill_rrect(c, left, cy - 5, kx - left, 10, 5, C_TXT);
    }
    lr_canvas_fill_circle(c, kx, cy, 24, C_CARD);
    lr_canvas_fill_circle(c, kx, cy, 20, C_TXT);
    lr_canvas_fill_circle(c, left - 4, cy + 48, 5, C_MUTED);
    lr_canvas_fill_circle(c, right + 4, cy + 48, 8, C_MUTED);
}

static void wifi_status_text(char *buf, size_t cap)
{
    if (!g.wifi_on) {
        snprintf(buf, cap, "%s", "飞行模式已开启");
    } else if (g.wifi_connected && g.wifi_ssid[0]) {
        snprintf(buf, cap, "已连接 · %s", g.wifi_ssid);
    } else {
        snprintf(buf, cap, "%s", "未连接 · 点击选择网络");
    }
}

static void paint_main(lr_canvas *c)
{
    int w = panel_w();
    int m;
    int tw;
    int th;
    int y1;
    int y2;
    int by;
    int ph = MAIN_PH;
    char wbuf[160];

    main_geom(&m, &tw, &th, &y1, &y2, &by);
    panel_base(c, ph);
    draw_handle(c);

    text_left(c, g.fbig, 56, 44, "快速设置", C_TXT);
    outline_rrect(c, w - 56 - 116, 42, 116, 58, 14, 2, C_EDGE, C_CARD);
    text_center(c, g.fsmall, w - 56 - 58, 71, "收起", C_TXT);

    paint_tile(c, m, y1, tw, th, "飞行模式", g.wifi_on ? "已关闭" : "已开启",
               IC_PLANE, 0, g.wifi_on ? 0 : 1, 0);
    wifi_status_text(wbuf, sizeof(wbuf));
    paint_tile(c, m + tw + 24, y1, tw, th, "Wi-Fi", wbuf, IC_WIFI, 0, -1,
               1);
    paint_tile(c, m, y2, tw, th, "设置", "服务器、账号、休眠、缓存等",
               IC_GEAR, 0, -1, 1);
    paint_tile(c, m + tw + 24, y2, tw, th, "同步", "获取最新书架与进度",
               IC_SYNC, 0, -1, 1);

    paint_brightness(c, by);
    footer_line(c, ph, "点面板外或顶部区域收起 · 电源键休眠/唤醒");
}

/* ---- Wi-Fi list ---------------------------------------------------------- */

static void wifi_geom(int *ry, int *rh, int *refresh_y, int *ph)
{
    int w = panel_w();
    int m = 56;

    *ry = 186;
    *rh = 108;
    *refresh_y = *ry + 5 * (*rh + 6) + 18;
    *ph = 940;
    (void)w;
    (void)m;
}

static void paint_wifi_row(lr_canvas *c, int x, int y, int w, int h,
                           const lr_wifi_net *n)
{
    int bx;
    int i;
    unsigned char rowbg = n->current ? C_CARD : C_PANEL;

    if (n->current) {
        outline_rrect(c, x, y, w, h, 16, 2, C_EDGE, C_CARD);
    }
    text_left_fit(c, g.fbig, x + 36, y + 20, w - 220, n->ssid, C_TXT);
    text_left_fit(c, g.fsmall, x + 36, y + 66, w - 220,
                  n->current ? "已连接 · 信号强" : (n->locked ? "加密网络" : "开放网络"),
                  n->current ? C_TXT : C_MUTED);

    bx = x + w - 152;
    for (i = 0; i < 4; i++) {
        int hh = 12 + i * 9;
        unsigned char v = i < n->signal ? C_TXT : C_TRACK_OFF;

        fill_rrect(c, bx + i * 17, y + 68 - hh, 10, hh, 3, v);
    }
    if (n->locked) {
        int lx = x + w - 68;
        int ly = y + 42;

        outline_rrect(c, lx - 10, ly - 2, 20, 17, 4, 3, C_MUTED, rowbg);
        draw_arc(c, lx, ly - 2, 6, 180.0 * M_PI / 180.0,
                 360.0 * M_PI / 180.0, 3, C_MUTED);
    }
    icon_chevron(c, x + w - 28, y + 52, C_MUTED, 0);
}

static void paint_wifi(lr_canvas *c)
{
    int w = panel_w();
    int m = 56;
    int ry;
    int rh;
    int refresh_y;
    int ph;
    int cw = w - 2 * m;
    int i;
    char cur[160];

    wifi_geom(&ry, &rh, &refresh_y, &ph);
    panel_base(c, ph);
    sub_header(c, "Wi-Fi");
    text_left(c, g.fsmall, m + 8, 136, "可用网络", C_MUTED);
    if (g.wifi_connected && g.wifi_ssid[0]) {
        snprintf(cur, sizeof(cur), "当前连接 %s", g.wifi_ssid);
    } else {
        snprintf(cur, sizeof(cur), "%s", "当前未连接");
    }
    text_right_fit(c, g.fsmall, m + cw - 8, 136, cw / 2, cur, C_MUTED);

    if (g.nnets <= 0) {
        text_center_fit(c, g.fsmall, w / 2, ry + 2 * rh, cw - 80,
                        g.scan_failed ? "扫描失败，点刷新列表重试"
                                      : "未发现网络，点刷新列表重试",
                        g.scan_failed ? C_TXT : C_MUTED);
    }
    for (i = 0; i < g.nnets && i < 5; i++) {
        paint_wifi_row(c, m, ry + i * (rh + 6), cw, rh, &g.nets[i]);
    }
    outline_rrect(c, m, refresh_y, cw, 76, 16, 2, C_EDGE, C_CARD);
    text_center(c, g.fsmall, w / 2, refresh_y + 38, "刷新列表", C_TXT);
    footer_line(c, ph, "点网络即可连接 · 返回快速设置");
}

/* ---- settings home ------------------------------------------------------- */

static void settings_geom(int *top, int *rh)
{
    *top = 152;
    *rh = 136;
}

static const int auto_sleep_choices[5] = {0, 60, 300, 600, 1800};

static void auto_sleep_label(int sec, char *buf, size_t cap)
{
    if (sec <= 0) {
        snprintf(buf, cap, "%s", "已关闭");
    } else if (sec % 60 == 0) {
        snprintf(buf, cap, "%d 分钟", sec / 60);
    } else {
        snprintf(buf, cap, "%d 秒", sec);
    }
}

static int next_auto_sleep(int cur)
{
    int i;

    for (i = 0; i < 5; i++) {
        if (auto_sleep_choices[i] == cur) {
            return auto_sleep_choices[(i + 1) % 5];
        }
    }
    for (i = 0; i < 5; i++) {
        if (auto_sleep_choices[i] > cur) {
            return auto_sleep_choices[i];
        }
    }
    return 0;
}

static void paint_settings(lr_canvas *c)
{
    int w = panel_w();
    int m = 56;
    int cw = w - 2 * m;
    int top;
    int rh;
    int ph = SETTINGS_PH;
    int i;
    char sub[320];
    char slabel[48];
    char dsize[48];
    static const char *const titles[7] = {
        "服务器设置", "用户管理", "自动休眠", "离线缓存", "关于本机",
        "重新启动轻阅读", "返回 Kindle"
    };
    static const int icons[7] = {IC_SERVER, IC_USER, IC_SLEEP, IC_OFFLINE,
                                 IC_INFO, IC_SYNC, IC_KINDLE};

    settings_geom(&top, &rh);
    panel_base(c, ph);
    sub_header(c, "设置");
    fill_rrect(c, m, top, cw, rh * 7, 20, C_CARD);
    outline_rrect(c, m, top, cw, rh * 7, 20, 2, C_EDGE, C_CARD);
    for (i = 0; i < 7; i++) {
        int ry = top + i * rh;

        paint_icon(c, icons[i], m + 66, ry + rh / 2, C_TXT, C_CARD);
        if (i == 0) {
            snprintf(sub, sizeof(sub), "当前：%s",
                     g.cfg->server[0] ? g.cfg->server : "未配置");
        } else if (i == 1) {
            snprintf(sub, sizeof(sub), "当前用户 · %s",
                     g.cfg->user[0] ? g.cfg->user : "未登录");
        } else if (i == 2) {
            auto_sleep_label(g.cfg->auto_sleep, slabel, sizeof(slabel));
            snprintf(sub, sizeof(sub), "当前：%s（点按切换）", slabel);
        } else if (i == 3) {
            unsigned long long sz = lr_offline_total_bytes();

            if (sz == 0) {
                snprintf(sub, sizeof(sub), "%s", "离线缓存与 PDF 下载");
            } else {
                if (sz >= 1024ULL * 1024ULL) {
                    snprintf(dsize, sizeof(dsize), "%.1f MB",
                             (double)sz / (1024.0 * 1024.0));
                } else if (sz >= 1024ULL) {
                    snprintf(dsize, sizeof(dsize), "%llu KB", sz / 1024ULL);
                } else {
                    snprintf(dsize, sizeof(dsize), "%llu B", sz);
                }
                snprintf(sub, sizeof(sub), "离线缓存与 PDF 下载 · 已占 %s",
                         dsize);
            }
        } else if (i == 4) {
            snprintf(sub, sizeof(sub), "%s", "设备信息与存储用量");
        } else if (i == 5) {
            snprintf(sub, sizeof(sub), "%s", "退出并重新启动轻阅读，回到书架");
        } else {
            snprintf(sub, sizeof(sub), "%s", "退出阅读器并恢复 Kindle 系统界面");
        }
        text_left_fit(c, g.fbig, m + 128, ry + 22, cw - 200, titles[i],
                      C_TXT);
        text_left_fit(c, g.fsmall, m + 128, ry + 80, cw - 200, sub,
                      C_MUTED);
        icon_chevron(c, m + cw - 42, ry + rh / 2, C_MUTED, 0);
        if (i < 6) {
            lr_canvas_hline(c, m + 128, ry + rh, cw - 164, 1, C_SEP);
        }
    }
    footer_line(c, ph, "自动休眠点按切换 · 返回键回快速设置");
}

/* ---- server settings ----------------------------------------------------- */

static void server_geom(int *m, int *cw, int *cy, int *ch, int *ph)
{
    *m = 56;
    *cw = panel_w() - 2 * (*m);
    *cy = 172;
    *ch = 144;
    *ph = 480;
}

static void paint_server(lr_canvas *c)
{
    int m;
    int cw;
    int cy;
    int ch;
    int ph;

    server_geom(&m, &cw, &cy, &ch, &ph);
    panel_base(c, ph);
    sub_header(c, "服务器设置");
    text_left(c, g.fsmall, m + 8, 128, "服务器地址", C_MUTED);
    outline_rrect(c, m, cy, cw, ch, 20, 2, C_EDGE, C_CARD);
    text_left(c, g.fsmall, m + 36, cy + 22, "地址", C_MUTED);
    text_left_fit(c, g.fbig, m + 36, cy + 72, cw - 110,
                  g.cfg->server[0] ? g.cfg->server : "(未配置)", C_TXT);
    icon_chevron(c, m + cw - 42, cy + ch / 2, C_MUTED, 0);
    text_left_fit(c, g.fsmall, m + 8, cy + ch + 30, cw - 16,
                  "点地址修改 · 保存后自动重新连接", C_MUTED);
    footer_line(c, ph, "点返回回到设置 · 点面板外收起");
}

/* ---- user management ----------------------------------------------------- */

static void user_geom(int *m, int *cw, int *cy, int *ch, int *by, int *bh,
                      int *ph)
{
    *m = 56;
    *cw = panel_w() - 2 * (*m);
    *cy = 172;
    *ch = 150;
    *by = 356;
    *bh = 88;
    *ph = 600;
}

static void paint_user(lr_canvas *c)
{
    int w = panel_w();
    int m;
    int cw;
    int cy;
    int ch;
    int by;
    int bh;
    int ph;
    char sub[320];

    user_geom(&m, &cw, &cy, &ch, &by, &bh, &ph);
    panel_base(c, ph);
    sub_header(c, "用户管理");
    text_left(c, g.fsmall, m + 8, 128, "当前账号", C_MUTED);
    outline_rrect(c, m, cy, cw, ch, 20, 2, C_EDGE, C_CARD);
    paint_icon(c, IC_USER, m + 66, cy + ch / 2, C_TXT, C_CARD);
    text_left_fit(c, g.fbig, m + 128, cy + 30, cw - 190,
                  g.cfg->user[0] ? g.cfg->user : "未登录", C_TXT);
    if (g.cfg->user[0]) {
        snprintf(sub, sizeof(sub), "已登录 · %s", g.cfg->server);
    } else {
        snprintf(sub, sizeof(sub), "%s", "未登录");
    }
    text_left_fit(c, g.fsmall, m + 128, cy + 88, cw - 190, sub, C_MUTED);

    outline_rrect(c, m, by, cw, bh, 16, 2, C_EDGE, C_CARD);
    text_center(c, g.fbig, w / 2, by + bh / 2, "切换账号", C_TXT);
    text_left_fit(c, g.fsmall, m + 8, by + bh + 28, cw - 16,
                  "切换账号会弹出登录界面并保存新账号", C_MUTED);
    footer_line(c, ph, "点返回回到设置 · 点面板外收起");
}

/* ---- about this device --------------------------------------------------- */

static void fmt_size(unsigned long long bytes, char *out, size_t cap)
{
    const double gb = 1024.0 * 1024.0 * 1024.0;
    const double mb = 1024.0 * 1024.0;

    if (bytes >= (unsigned long long)gb) {
        snprintf(out, cap, "%.1f GB", (double)bytes / gb);
    } else {
        snprintf(out, cap, "%.0f MB", (double)bytes / mb);
    }
}

static void load_about(void)
{
    lr_hw_device_info(&g.dev);
    lr_hw_storage(&g.sto);
}

static void paint_about(lr_canvas *c)
{
    int w = panel_w();
    int m = 56;
    int cw = w - 2 * m;
    int ph = 990;
    int dy = 172;
    int drh = 82;
    int i;
    int sy_label;
    int sy;
    int sh = 310;
    int bx;
    int bw;
    int by;
    int fw;
    char used_s[64];
    char pct_s[32];
    char total_s[64];
    char free_s[64];
    char cache_s[64];
    char other_s[64];
    char line[192];
    unsigned long long other;
    int pct;
    const char *dev_keys[4] = {
        "设备名称", "设备型号", "固件版本", "序列号"
    };
    const char *dev_vals[4];

    panel_base(c, ph);
    sub_header(c, "关于本机");
    dev_vals[0] = g.dev.name[0] ? g.dev.name : "未知";
    dev_vals[1] = g.dev.model[0] ? g.dev.model : "未知";
    dev_vals[2] = g.dev.firmware[0] ? g.dev.firmware : "未知";
    dev_vals[3] = g.dev.serial[0] ? g.dev.serial : "未知";

    text_left(c, g.fsmall, m + 8, 128, "设备信息", C_MUTED);
    outline_rrect(c, m, dy, cw, drh * 4, 20, 2, C_EDGE, C_CARD);
    for (i = 0; i < 4; i++) {
        int ry = dy + i * drh;

        text_left(c, g.fsmall, m + 36, ry + 24, dev_keys[i], C_MUTED);
        text_right_fit(c, g.fsmall, m + cw - 36, ry + 24, cw - 240,
                       dev_vals[i], C_TXT);
        if (i < 3) {
            lr_canvas_hline(c, m + 36, ry + drh, cw - 72, 1, C_SEP);
        }
    }

    fmt_size(g.sto.used, used_s, sizeof(used_s));
    fmt_size(g.sto.total, total_s, sizeof(total_s));
    fmt_size(g.sto.free_bytes, free_s, sizeof(free_s));
    fmt_size(g.sto.cache, cache_s, sizeof(cache_s));
    other = g.sto.used > g.sto.cache ? g.sto.used - g.sto.cache : 0;
    fmt_size(other, other_s, sizeof(other_s));
    pct = g.sto.total > 0
              ? (int)((g.sto.used * 100ULL + g.sto.total / 2) /
                      g.sto.total)
              : 0;
    snprintf(pct_s, sizeof(pct_s), "%d%%", pct);

    sy_label = dy + drh * 4 + 34;
    sy = sy_label + 44;
    text_left(c, g.fsmall, m + 8, sy_label, "存储用量", C_MUTED);
    outline_rrect(c, m, sy, cw, sh, 20, 2, C_EDGE, C_CARD);

    snprintf(line, sizeof(line), "已用 %s", used_s);
    text_left(c, g.fbig, m + 36, sy + 30, line, C_TXT);
    text_right_fit(c, g.fbig, m + cw - 36, sy + 30, 200, pct_s, C_TXT);
    bx = m + 36;
    bw = cw - 72;
    by = sy + 100;
    fill_rrect(c, bx, by, bw, 18, 9, C_TRACK_OFF);
    if (g.sto.total > 0 && g.sto.used > 0) {
        fw = (int)((unsigned long long)bw * g.sto.used / g.sto.total);
        if (fw < 1) {
            fw = 1;
        }
        if (fw > bw) {
            fw = bw;
        }
        fill_rrect(c, bx, by, fw, 18, 9, C_TXT);
    }
    snprintf(line, sizeof(line), "共 %s · 可用 %s", total_s, free_s);
    text_left_fit(c, g.fsmall, m + 36, sy + 138, cw - 72, line, C_MUTED);
    lr_canvas_hline(c, m + 36, sy + 186, cw - 72, 1, C_SEP);
    text_left_fit(c, g.fsmall, m + 36, sy + 204, cw - 200,
                  "轻阅读缓存", C_MUTED);
    text_right_fit(c, g.fsmall, m + cw - 36, sy + 204, 180, cache_s,
                   C_TXT);
    text_left_fit(c, g.fsmall, m + 36, sy + 264, cw - 200,
                  "其他数据（含系统占用）", C_MUTED);
    text_right_fit(c, g.fsmall, m + cw - 36, sy + 264, 180, other_s,
                   C_TXT);
    footer_line(c, ph, "点返回回到设置 · 点面板外收起");
}

/* ---- paint / refresh state ---------------------------------------------- */

/* ---- background snapshot codec -------------------------------------------
 * Each row is either identical to the previous row (op 0) or a delta against
 * it encoded with PackBits-style runs (op 1). The stream is lossless; decoding
 * restores every byte so the page underneath is exactly what it was. */

static void qp_blob_reserve(qp_blob *b, size_t need)
{
    size_t cap;

    if (need <= b->cap) {
        return;
    }
    cap = b->cap ? b->cap : 4096;
    while (cap < need) {
        cap += cap / 2;
    }
    b->buf = lr_xrealloc(b->buf, cap);
    b->cap = cap;
}

static void qp_encode(const unsigned char *px, int w, int h, qp_blob *dst)
{
    unsigned char *d = lr_xmalloc((size_t)w);
    int y;

    dst->len = 0;
    for (y = 0; y < h; y++) {
        const unsigned char *row = px + (size_t)y * (size_t)w;
        const unsigned char *prev = y > 0 ? row - w : NULL;
        int same = 1;
        int x = 0;

        if (!prev) {
            memcpy(d, row, (size_t)w);
        } else {
#if defined(__SSE2__)
            __m128i acc = _mm_setzero_si128();
            const __m128i zero = _mm_setzero_si128();

            for (; x + 16 <= w; x += 16) {
                __m128i rv = _mm_loadu_si128(
                    (const __m128i *)(const void *)(row + x));
                __m128i pv = _mm_loadu_si128(
                    (const __m128i *)(const void *)(prev + x));
                __m128i dv = _mm_sub_epi8(rv, pv);

                _mm_storeu_si128((__m128i *)(void *)(d + x), dv);
                acc = _mm_or_si128(acc, dv);
            }
            same = _mm_movemask_epi8(_mm_cmpeq_epi8(acc, zero)) == 0xFFFF;
#endif
            for (; x < w; x++) {
                unsigned v = (unsigned)row[x] - (unsigned)prev[x];

                d[x] = (unsigned char)v;
                if (v) {
                    same = 0;
                }
            }
        }
        if (prev && same) {
            qp_blob_reserve(dst, dst->len + 1);
            dst->buf[dst->len++] = 0;
            continue;
        }
        qp_blob_reserve(dst, dst->len + 2 + (size_t)w * 2);
        dst->buf[dst->len++] = 1;
        x = 0;
        while (x < w) {
            unsigned char v = d[x];
            int run = 1;

            while (x + run < w && run < 129 && d[x + run] == v) {
                run++;
            }
            if (run >= 3) {
                dst->buf[dst->len++] = (unsigned char)(0x80 | (run - 2));
                dst->buf[dst->len++] = v;
                x += run;
            } else {
                int start = x;
                int len;

                x++;
                while (x < w && x - start < 128) {
                    if (x + 2 < w && d[x] == d[x + 1] &&
                        d[x] == d[x + 2]) {
                        break;
                    }
                    x++;
                }
                len = x - start;
                dst->buf[dst->len++] = (unsigned char)(len - 1);
                memcpy(dst->buf + dst->len, d + start, (size_t)len);
                dst->len += (size_t)len;
            }
        }
    }
    free(d);
}

static int qp_restore_stream(const qp_blob *b, unsigned char *px, int w,
                             int h, int rows)
{
    const unsigned char *z;
    const unsigned char *end;
    int y;

    if (!b->buf || b->len == 0 || g.bg_w != w || g.bg_h != h || rows <= 0) {
        return -1;
    }
    if (rows > h) {
        rows = h;
    }
    z = b->buf;
    end = z + b->len;
    for (y = 0; y < rows; y++) {
        unsigned char *row = px + (size_t)y * (size_t)w;
        const unsigned char *prev = y > 0 ? row - w : NULL;
        unsigned char op;
        int x = 0;

        if (z >= end) {
            return -1;
        }
        op = *z++;
        if (op == 0) {
            if (prev) {
                memcpy(row, prev, (size_t)w);
            } else {
                memset(row, 0, (size_t)w);
            }
            continue;
        }
        if (op != 1) {
            return -1;
        }
        if (!prev) {
            while (x < w) {
                unsigned char ctrl;
                int len;

                if (z >= end) {
                    return -1;
                }
                ctrl = *z++;
                if (ctrl & 0x80) {
                    len = (ctrl & 0x7f) + 2;
                    if (len > w - x || z >= end) {
                        return -1;
                    }
                    memset(row + x, *z++, (size_t)len);
                } else {
                    len = ctrl + 1;
                    if (len > w - x || z + len > end) {
                        return -1;
                    }
                    memcpy(row + x, z, (size_t)len);
                    z += len;
                }
                x += len;
            }
        } else {
            while (x < w) {
                unsigned char ctrl;
                int len;
                int k;

                if (z >= end) {
                    return -1;
                }
                ctrl = *z++;
                if (ctrl & 0x80) {
                    int delta;

                    len = (ctrl & 0x7f) + 2;
                    if (len > w - x || z >= end) {
                        return -1;
                    }
                    delta = *z++;
                    if (delta == 0) {
                        memcpy(row + x, prev + x, (size_t)len);
                    } else {
                        const unsigned char *delta_px = prev + x;
                        unsigned char *dst = row + x;
                        unsigned char dv = (unsigned char)delta;

                        k = 0;
#if defined(__SSE2__)
                        {
                            __m128i vd = _mm_set1_epi8((char)dv);

                            for (; k + 16 <= len; k += 16) {
                                __m128i pv = _mm_loadu_si128(
                                    (const __m128i *)(const void *)(delta_px + k));
                                __m128i rv = _mm_add_epi8(pv, vd);

                                _mm_storeu_si128(
                                    (__m128i *)(void *)(dst + k), rv);
                            }
                        }
#endif
                        for (; k < len; k++) {
                            dst[k] = (unsigned char)(delta_px[k] + dv);
                        }
                    }
                } else {
                    len = ctrl + 1;
                    if (len > w - x || z + len > end) {
                        return -1;
                    }
                    {
                        const unsigned char *delta_px = prev + x;
                        unsigned char *dst = row + x;

                        k = 0;
#if defined(__SSE2__)
                        for (; k + 16 <= len; k += 16) {
                            __m128i pv = _mm_loadu_si128(
                                (const __m128i *)(const void *)(delta_px + k));
                            __m128i dv = _mm_loadu_si128(
                                (const __m128i *)(const void *)(z + k));
                            __m128i rv = _mm_add_epi8(pv, dv);

                            _mm_storeu_si128(
                                (__m128i *)(void *)(dst + k), rv);
                        }
#endif
                        for (; k < len; k++) {
                            dst[k] = (unsigned char)(delta_px[k] + z[k]);
                        }
                    }
                    z += len;
                }
                x += len;
            }
        }
    }
    return 0;
}

/* Each 8-bit pixel becomes px >> 1, exactly like the old full-screen dim.
 * Shifting 16-bit words puts the high byte's low bit in the low byte's top
 * bit, which the 0x7F mask drops, so every byte shifts independently. */
static void qp_dim_rows(unsigned char *px, int w, int rows)
{
    size_t n = (size_t)w * (size_t)rows;
    unsigned char *p = px;
    size_t i = 0;

#if defined(__SSE2__)
    if (n >= 16) {
        const __m128i mask = _mm_set1_epi16(0x7f7f);

        for (; i + 16 <= n; i += 16) {
            __m128i v = _mm_loadu_si128(
                (const __m128i *)(const void *)(p + i));

            v = _mm_and_si128(_mm_srli_epi16(v, 1), mask);
            _mm_storeu_si128((__m128i *)(void *)(p + i), v);
        }
    }
#endif
    for (; i < n; i++) {
        p[i] >>= 1;
    }
}

static int qp_panel_ph(int state)
{
    switch (state) {
    case QP_MAIN:
        return MAIN_PH;
    case QP_WIFI:
        return 940;
    case QP_SETTINGS:
        return SETTINGS_PH;
    case QP_SERVER:
        return 480;
    case QP_USER:
        return 600;
    case QP_ABOUT:
        return 990;
    default:
        return 0;
    }
}

/* The rounded bottom corners are the only panel pixels that are blended
 * rather than filled opaquely. Keep the dimmed backdrop under those two
 * 28x28 corner blocks for every panel height so a repaint can put them back
 * before blending again; otherwise repeated paints would double-blend the
 * antialiased arc. */
static const int kQpPanelPhs[6] = { MAIN_PH, 940, SETTINGS_PH, 480, 600, 990 };
static unsigned char g_qp_corner[6][2][28 * 28];

static int qp_ph_index(int ph)
{
    int i;

    for (i = 0; i < 6; i++) {
        if (kQpPanelPhs[i] == ph) {
            return i;
        }
    }
    return -1;
}

static void qp_save_corners(const unsigned char *px, int w, int h)
{
    int i;
    int r;

    memset(g_qp_corner, 0, sizeof(g_qp_corner));
    if (w < 56) {
        return;
    }
    for (i = 0; i < 6; i++) {
        int ph = kQpPanelPhs[i];

        if (ph < 28 || ph > h) {
            continue;
        }
        for (r = 0; r < 28; r++) {
            const unsigned char *row = px + (size_t)(ph - 28 + r) * (size_t)w;
            unsigned char *l = g_qp_corner[i][0] + r * 28;
            unsigned char *rr = g_qp_corner[i][1] + r * 28;
            int x;

            for (x = 0; x < 28; x++) {
                l[x] = (unsigned char)(row[x] >> 1);
                rr[x] = (unsigned char)(row[w - 28 + x] >> 1);
            }
        }
    }
}

static void qp_restore_corners(unsigned char *px, int w, int h, int ph)
{
    int i = qp_ph_index(ph);
    int r;

    if (i < 0 || w < 56 || ph < 28 || ph > h) {
        return;
    }
    for (r = 0; r < 28; r++) {
        unsigned char *row = px + (size_t)(ph - 28 + r) * (size_t)w;
        const unsigned char *l = g_qp_corner[i][0] + r * 28;
        const unsigned char *rr = g_qp_corner[i][1] + r * 28;

        memcpy(row, l, 28);
        memcpy(row + w - 28, rr, 28);
    }
}

static void qp_snapshot(const unsigned char *px, int w, int h)
{
    g.bg_w = w;
    g.bg_h = h;
    g.painted_ph = 0;
    qp_save_corners(px, w, h);
    qp_encode(px, w, h, &g.bg);
}

static void qp_paint(void)
{
    lr_screen *scr = g.scr;
    lr_canvas *c = &scr->cv;
    int w = scr->fb.w;
    int h = scr->fb.h;
    int ph = qp_panel_ph(g.state);
    int same;

    if (!g.bg.buf || !g.bg.len || !scr) {
        return;
    }
    same = g.painted_ph > 0 && g.painted_ph == ph &&
           g.painted_state == g.state;
    if (g.painted_ph < 0 || (g.painted_ph > 0 && ph < g.painted_ph)) {
        if (qp_restore_stream(&g.bg, c->px, w, h, h) != 0) {
            return;
        }
        qp_dim_rows(c->px, w, h);
    } else if (g.painted_ph == 0) {
        qp_dim_rows(c->px, w, h);
    }
    qp_restore_corners(c->px, w, h, ph);
    switch (g.state) {
    case QP_MAIN:
        paint_main(c);
        break;
    case QP_WIFI:
        paint_wifi(c);
        break;
    case QP_SETTINGS:
        paint_settings(c);
        break;
    case QP_SERVER:
        paint_server(c);
        break;
    case QP_USER:
        paint_user(c);
        break;
    case QP_ABOUT:
        paint_about(c);
        break;
    default:
        break;
    }
    g.painted_ph = ph;
    g.painted_state = g.state;
    if (same) {
        int every = g.cfg ? g.cfg->full_refresh_every : 8;

        if (!lr_refresh_local_full(&g.local_paints, every)) {
            /* Same page and height: only the panel area changed. Keep the
             * dimmed backdrop above it untouched and update the panel with
             * GL16 partial, with the periodic GC16 clear from the cadence. */
            lr_screen_present_rect(scr, 0, 0, w, ph, 0);
            return;
        }
    } else {
        g.local_paints = 0;
    }
    lr_screen_present(scr, 1);
}

static void refresh_wifi_state(void)
{
    int n = lr_hw_wifi_enabled();

    g.wifi_on = n < 0 ? 1 : n;
    lr_hw_wifi_current(g.wifi_ssid, sizeof(g.wifi_ssid),
                       &g.wifi_connected);
    if (!g.wifi_on) {
        g.wifi_connected = 0;
    }
}

static void refresh_backlight_state(void)
{
    g.bl_max = lr_hw_backlight_max();
    if (g.bl_max <= 0) {
        g.bl_max = 24;
    }
    g.bl = lr_hw_backlight_get();
    if (g.bl < 0) {
        g.bl = 0;
    }
    if (g.bl > g.bl_max) {
        g.bl = g.bl_max;
    }
}

static void load_networks(void)
{
    int n = lr_hw_wifi_scan(g.nets, LR_WIFI_MAX);
    int i;

    if (n < 0) {
        /* Keep any list already on screen; the notice explains the failure. */
        g.scan_failed = 1;
        return;
    }
    if (n > LR_WIFI_MAX) {
        n = LR_WIFI_MAX;
    }
    g.scan_failed = 0;
    g.nnets = n;
    /* Strongest first, so the five visible rows are the best candidates. */
    for (i = 1; i < n; i++) {
        lr_wifi_net t = g.nets[i];
        int j = i - 1;

        while (j >= 0 && g.nets[j].signal < t.signal) {
            g.nets[j + 1] = g.nets[j];
            j--;
        }
        g.nets[j + 1] = t;
    }
}

/* ---- editing through IME ------------------------------------------------- */

static int qp_stopped(void)
{
    return g.hooks.stopped ? g.hooks.stopped() : 0;
}

static int qp_edit_text(const char *title, const char *initial, char *out,
                        size_t cap)
{
    int r;

    g.busy = 1;
    r = lr_ime_edit(g.scr, lr_theme_get(g.cfg->theme), title, initial, out,
                    cap, qp_stopped);
    g.busy = 0;
    g.painted_ph = -1;
    return r;
}

static void trim_str(char *s)
{
    size_t n;
    char *p = s;

    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (p != s) {
        memmove(s, p, strlen(p) + 1);
    }
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
}

static void run_apply_account(void)
{
    char msg[160];

    msg[0] = '\0';
    snprintf(g.notice, sizeof(g.notice), "%s", "正在重新连接…");
    qp_paint();
    if (g.hooks.apply_account) {
        g.hooks.apply_account(g.hooks.ctx, msg, sizeof(msg));
    } else {
        snprintf(msg, sizeof(msg), "%s", "已保存");
    }
    snprintf(g.notice, sizeof(g.notice), "%s",
             msg[0] ? msg : "已保存");
}

static void save_server_or_user(void)
{
    if (lr_config_save_server(g.cfg_path, g.cfg) != 0) {
        snprintf(g.notice, sizeof(g.notice), "%s", "配置保存失败");
        return;
    }
    run_apply_account();
}

/* ---- tap handling -------------------------------------------------------- */

static void qp_close(void);

/* Every tap handler returns 1 when the panel must be repainted and 0 for a
 * no-op tap (blank area, label without an action, or a value already at its
 * limit). qp_run() only refreshes the e-ink panel for the former. */
static int main_tap(int x, int y)
{
    int w = panel_w();
    int m;
    int tw;
    int th;
    int y1;
    int y2;
    int by;
    int left;
    int right;
    int cy;
    int minus_x;
    int plus_x;
    int btn_y;
    int ph = MAIN_PH;

    main_geom(&m, &tw, &th, &y1, &y2, &by);
    if (y >= ph) {
        qp_close();
        return 0;
    }
    if (hit_rect(x, y, w - 56 - 116, 42, 116, 58)) {
        qp_close();
        return 0;
    }
    /* Flight mode is controlled only by its toggle switch; tapping the icon,
     * title or status area has no action and must not refresh the panel. */
    if (hit_rect(x, y, m + tw - 40 - 84, y1 + 34, 84, 44)) {
        int turn_off = g.wifi_on;

        lr_hw_wifi_set_enabled(turn_off ? 0 : 1);
        refresh_wifi_state();
        return 1;
    }
    if (hit_rect(x, y, m + tw + 24, y1, tw, th)) {
        if (!g.wifi_on) {
            snprintf(g.notice, sizeof(g.notice), "%s",
                     "飞行模式已开启，先关闭飞行模式");
            return 1;
        }
        /* Always open the Wi-Fi page; a failed scan is shown inside it
         * instead of keeping the user on the main panel. */
        g.state = QP_WIFI;
        refresh_wifi_state();
        load_networks();
        if (g.scan_failed) {
            snprintf(g.notice, sizeof(g.notice), "%s", "扫描 Wi-Fi 失败");
        }
        return 1;
    }
    if (hit_rect(x, y, m, y2, tw, th)) {
        g.state = QP_SETTINGS;
        return 1;
    }
    if (hit_rect(x, y, m + tw + 24, y2, tw, th)) {
        char msg[160];

        msg[0] = '\0';
        if (g.hooks.sync) {
            g.hooks.sync(g.hooks.ctx, msg, sizeof(msg));
        } else {
            snprintf(msg, sizeof(msg), "%s", "同步不可用");
        }
        snprintf(g.notice, sizeof(g.notice), "%s",
                 msg[0] ? msg : "同步完成");
        return 1;
    }
    brightness_geom(&left, &right, &cy, &minus_x, &plus_x, &btn_y);
    if (hit_rect(x, y, minus_x, btn_y, 64, 64)) {
        if (g.bl > 0) {
            g.bl--;
            lr_hw_backlight_set(g.bl);
            return 1;
        }
        return 0;
    }
    if (hit_rect(x, y, plus_x, btn_y, 64, 64)) {
        if (g.bl < g.bl_max) {
            g.bl++;
            lr_hw_backlight_set(g.bl);
            return 1;
        }
        return 0;
    }
    if (y >= btn_y - 8 && y <= btn_y + 72 && x >= left - 32 &&
        x <= right + 32) {
        int vx = x;
        int old = g.bl;

        if (vx < left) {
            vx = left;
        }
        if (vx > right) {
            vx = right;
        }
        if (g.bl_max > 0) {
            g.bl = (vx - left) * g.bl_max / (right - left);
            if (g.bl < 0) {
                g.bl = 0;
            }
            if (g.bl > g.bl_max) {
                g.bl = g.bl_max;
            }
            if (g.bl != old) {
                lr_hw_backlight_set(g.bl);
                return 1;
            }
        }
    }
    return 0;
}

static void wifi_connect_to(const lr_wifi_net *n)
{
    char pass[128];
    char err[160];
    int locked = n->locked;
    int i;

    if (n->current && g.wifi_connected) {
        snprintf(g.notice, sizeof(g.notice), "已连接 · %s", n->ssid);
        return;
    }
    pass[0] = '\0';
    if (locked) {
        if (qp_edit_text("Wi-Fi 密码", "", pass, sizeof(pass)) != 1) {
            g.notice[0] = '\0';
            return;
        }
    }
    err[0] = '\0';
    snprintf(g.notice, sizeof(g.notice), "%s", "正在连接…");
    qp_paint();
    if (lr_hw_wifi_connect(n->ssid, pass, locked, err, sizeof(err)) == 0) {
        refresh_wifi_state();
        for (i = 0; i < g.nnets; i++) {
            g.nets[i].current =
                g.wifi_connected && strcmp(g.nets[i].ssid, g.wifi_ssid) == 0;
        }
        snprintf(g.notice, sizeof(g.notice), "已连接 · %s",
                 g.wifi_ssid[0] ? g.wifi_ssid : n->ssid);
    } else {
        refresh_wifi_state();
        for (i = 0; i < g.nnets; i++) {
            g.nets[i].current =
                g.wifi_connected && strcmp(g.nets[i].ssid, g.wifi_ssid) == 0;
        }
        snprintf(g.notice, sizeof(g.notice), "连接失败：%s",
                 err[0] ? err : "未知错误");
    }
}

static int wifi_tap(int x, int y)
{
    int w = panel_w();
    int m = 56;
    int cw = w - 2 * m;
    int ry;
    int rh;
    int refresh_y;
    int ph;

    wifi_geom(&ry, &rh, &refresh_y, &ph);
    if (y >= ph) {
        qp_close();
        return 0;
    }
    if (hit_rect(x, y, 56, 42, 132, 58)) {
        g.state = QP_MAIN;
        refresh_wifi_state();
        return 1;
    }
    if (hit_rect(x, y, m, refresh_y, cw, 76)) {
        load_networks();
        refresh_wifi_state();
        snprintf(g.notice, sizeof(g.notice), "%s",
                 g.scan_failed ? "扫描 Wi-Fi 失败" : "网络列表已刷新");
        return 1;
    }
    if (y >= ry && y < ry + 5 * (rh + 6)) {
        int row = (y - ry) / (rh + 6);
        int off = (y - ry) % (rh + 6);

        if (row >= 0 && row < g.nnets && row < 5 && off < rh) {
            wifi_connect_to(&g.nets[row]);
            return 1;
        }
    }
    return 0;
}

static int settings_tap(int x, int y)
{
    int w = panel_w();
    int m = 56;
    int cw = w - 2 * m;
    int top;
    int rh;
    int ph = SETTINGS_PH;
    int row;

    settings_geom(&top, &rh);
    if (y >= ph) {
        qp_close();
        return 0;
    }
    if (hit_rect(x, y, 56, 42, 132, 58)) {
        g.state = QP_MAIN;
        refresh_wifi_state();
        return 1;
    }
    if (y >= top && y < top + rh * 7 && x >= m && x < m + cw) {
        row = (y - top) / rh;
        if (row == 0) {
            g.state = QP_SERVER;
        } else if (row == 1) {
            g.state = QP_USER;
        } else if (row == 2) {
            int old = g.cfg->auto_sleep;
            int next = next_auto_sleep(old);
            char label[48];

            g.cfg->auto_sleep = next;
            if (lr_config_save_device(g.cfg_path, g.cfg) != 0) {
                g.cfg->auto_sleep = old;
                snprintf(g.notice, sizeof(g.notice), "%s", "自动休眠保存失败");
            } else {
                auto_sleep_label(next, label, sizeof(label));
                snprintf(g.notice, sizeof(g.notice), "自动休眠：%s", label);
                lr_log("power: auto_sleep=%d saved", next);
            }
        } else if (row == 3) {
            if (g.hooks.open_offline) {
                g.notice[0] = '\0';
                g.hooks.open_offline(g.hooks.ctx);
                g.painted_ph = -1;
            } else {
                snprintf(g.notice, sizeof(g.notice), "%s", "离线缓存不可用");
            }
        } else if (row == 4) {
            load_about();
            g.state = QP_ABOUT;
        } else if (row == 5) {
            if (g.hooks.restart) {
                g.hooks.restart(g.hooks.ctx);
                qp_close();
                return 0;
            }
            snprintf(g.notice, sizeof(g.notice), "%s", "重新启动不可用");
        } else if (row == 6) {
            if (g.hooks.exit_kindle) {
                g.hooks.exit_kindle(g.hooks.ctx);
                qp_close();
                return 0;
            }
            snprintf(g.notice, sizeof(g.notice), "%s", "返回 Kindle 不可用");
        }
        return 1;
    }
    return 0;
}

static int server_tap(int x, int y)
{
    int m;
    int cw;
    int cy;
    int ch;
    int ph;
    char url[sizeof(g.cfg->server)];
    lr_net tmp;

    server_geom(&m, &cw, &cy, &ch, &ph);
    if (y >= ph) {
        qp_close();
        return 0;
    }
    if (hit_rect(x, y, 56, 42, 132, 58)) {
        g.state = QP_SETTINGS;
        return 1;
    }
    if (!hit_rect(x, y, m, cy, cw, ch)) {
        return 0;
    }
    snprintf(url, sizeof(url), "%s", g.cfg->server);
    if (qp_edit_text("服务器地址", url, url, sizeof(url)) != 1) {
        /* The IME painted over the panel; repaint even when cancelled. */
        return 1;
    }
    trim_str(url);
    if (!url[0]) {
        snprintf(g.notice, sizeof(g.notice), "%s", "服务器地址不能为空");
        return 1;
    }
    if (lr_net_init(&tmp, url, "", g.cfg->connect_timeout,
                    g.cfg->read_timeout) != 0) {
        snprintf(g.notice, sizeof(g.notice), "%s", "服务器地址无效");
        return 1;
    }
    lr_net_set_tls(&tmp, g.cfg->insecure_tls, g.cfg->tls_ca);
    snprintf(g.cfg->server, sizeof(g.cfg->server), "%s", url);
    save_server_or_user();
    return 1;
}

static int user_tap(int x, int y)
{
    int m;
    int cw;
    int cy;
    int ch;
    int by;
    int bh;
    int ph;

    user_geom(&m, &cw, &cy, &ch, &by, &bh, &ph);
    if (y >= ph) {
        qp_close();
        return 0;
    }
    if (hit_rect(x, y, 56, 42, 132, 58)) {
        g.state = QP_SETTINGS;
        return 1;
    }
    if (!hit_rect(x, y, m, by, cw, bh)) {
        return 0;
    }
    {
        lr_config tmp = *g.cfg;
        char msg[160];
        int r;

        tmp.user[0] = '\0';
        tmp.pass[0] = '\0';
        g.busy = 1;
        r = lr_login_show(g.scr, &tmp, g.cfg_path, "切换账号", 1, NULL, 0,
                          qp_stopped);
        g.busy = 0;
        g.painted_ph = -1;
        if (r == -1) {
            g.in_panel = 0;
            return 0;
        }
        if (r == 0) {
            snprintf(g.notice, sizeof(g.notice), "%s", "已取消切换账号");
            return 1;
        }
        *g.cfg = tmp;
        msg[0] = '\0';
        snprintf(g.notice, sizeof(g.notice), "%s", "正在重新连接…");
        qp_paint();
        if (g.hooks.apply_account) {
            g.hooks.apply_account(g.hooks.ctx, msg, sizeof(msg));
        }
        if (msg[0] && strstr(msg, "失败")) {
            snprintf(g.notice, sizeof(g.notice), "%s", msg);
        } else {
            snprintf(g.notice, sizeof(g.notice), "已切换账号 · %s",
                     g.cfg->user);
        }
    }
    return 1;
}

static int about_tap(int x, int y)
{
    int ph = 990;

    if (y >= ph) {
        qp_close();
        return 0;
    }
    if (hit_rect(x, y, 56, 42, 132, 58)) {
        g.state = QP_SETTINGS;
        return 1;
    }
    return 0;
}

static int qp_tap(int x, int y)
{
    char saved[sizeof(g.notice)];
    int changed = 0;

    if (y < QP_TOP_ZONE) {
        qp_close();
        return 0;
    }
    snprintf(saved, sizeof(saved), "%s", g.notice);
    g.notice[0] = '\0';
    switch (g.state) {
    case QP_MAIN:
        changed = main_tap(x, y);
        break;
    case QP_WIFI:
        changed = wifi_tap(x, y);
        break;
    case QP_SETTINGS:
        changed = settings_tap(x, y);
        break;
    case QP_SERVER:
        changed = server_tap(x, y);
        break;
    case QP_USER:
        changed = user_tap(x, y);
        break;
    case QP_ABOUT:
        changed = about_tap(x, y);
        break;
    default:
        break;
    }
    if (!changed) {
        snprintf(g.notice, sizeof(g.notice), "%s", saved);
    }
    return changed;
}

static int qp_drag(const lr_touch_ev *ev)
{
    int left;
    int right;
    int cy;
    int minus_x;
    int plus_x;
    int btn_y;

    if (g.state != QP_MAIN) {
        return 0;
    }
    brightness_geom(&left, &right, &cy, &minus_x, &plus_x, &btn_y);
    if (ev->y < btn_y - 16 || ev->y > btn_y + 80) {
        return 0;
    }
    {
        int x0 = ev->x - ev->dx;
        int x1 = ev->x;
        int old = g.bl;

        if (x0 > x1) {
            int t = x0;

            x0 = x1;
            x1 = t;
        }
        if (x1 < left - 30 || x0 > right + 30) {
            return 0;
        }
        if (x1 < left) {
            x1 = left;
        }
        if (x1 > right) {
            x1 = right;
        }
        if (g.bl_max > 0) {
            g.bl = (x1 - left) * g.bl_max / (right - left);
            if (g.bl < 0) {
                g.bl = 0;
            }
            if (g.bl > g.bl_max) {
                g.bl = g.bl_max;
            }
            if (g.bl == old) {
                return 0;
            }
            lr_hw_backlight_set(g.bl);
        }
    }
    g.notice[0] = '\0';
    return 1;
}

/* ---- open / close / init ------------------------------------------------- */

static void qp_close(void)
{
    g.in_panel = 0;
}

static void qp_run(void)
{
    lr_screen *scr = g.scr;

    if (!scr || !scr->touch_open || g.in_panel) {
        return;
    }
    qp_snapshot(scr->cv.px, scr->fb.w, scr->fb.h);
    g.in_panel = 1;
    qp_paint();
    while (g.in_panel) {
        lr_touch_ev pev;
        int got;

        if (qp_stopped()) {
            g.in_panel = 0;
            break;
        }
        got = lr_touch_wait_raw(&scr->touch, 500, &pev);
        if (got < 0) {
            g.in_panel = 0;
            break;
        }
        if (!got) {
            continue;
        }
        if (pev.kind == LR_GESTURE_LONG) {
            /* Long press no longer acts as back/close. */
            continue;
        }
        if (pev.kind == LR_GESTURE_TAP) {
            if (qp_tap(pev.x, pev.y) && g.in_panel) {
                qp_paint();
            }
        } else if (pev.kind == LR_GESTURE_SWIPE_LEFT ||
                   pev.kind == LR_GESTURE_SWIPE_RIGHT) {
            if (qp_drag(&pev) && g.in_panel) {
                qp_paint();
            }
        }
    }
    qp_restore_stream(&g.bg, scr->cv.px, scr->fb.w, scr->fb.h, scr->fb.h);
    lr_screen_present(scr, 1);
}

static void qp_begin(void)
{
    g.state = QP_MAIN;
    g.notice[0] = '\0';
    g.nnets = 0;
    g.scan_failed = 0;
    refresh_wifi_state();
    refresh_backlight_state();
}

static int qp_filter(void *ctx, lr_touch_ev *ev)
{
    int start_y;

    (void)ctx;
    if (g.busy || !g.scr || g.in_panel) {
        return 0;
    }
    start_y = ev->y - ev->dy;
    if ((ev->kind == LR_GESTURE_TAP && ev->y >= 0 &&
         ev->y < QP_TOP_ZONE) ||
        (ev->kind == LR_GESTURE_SWIPE_DOWN && start_y >= 0 &&
         start_y < QP_SWIPE_ZONE)) {
        qp_begin();
        qp_run();
        return 1;
    }
    return 0;
}

/* Open the panel from a screen's own header tap. The reading page calls
 * this for its whole header band, so the panel stays reachable even when a
 * tap lands a little below the global 48 px strip. */
void lr_quickpanel_open(void)
{
    if (g.busy || !g.scr || !g.scr->touch_open || g.in_panel) {
        return;
    }
    qp_begin();
    qp_run();
}

void lr_quickpanel_init(lr_screen *scr, lr_config *cfg,
                        const char *config_path,
                        const lr_quick_hooks *hooks)
{
    memset(&g, 0, sizeof(g));
    g.scr = scr;
    g.cfg = cfg;
    snprintf(g.cfg_path, sizeof(g.cfg_path), "%s",
             config_path ? config_path : "");
    if (hooks) {
        g.hooks = *hooks;
    }
    if (scr && scr->font_path[0]) {
        g.fbig = lr_font_open(scr->font_path, 40);
        g.fsmall = lr_font_open(scr->font_path, 26);
    }
    if (!g.fbig) {
        g.fbig = scr ? scr->font : NULL;
    }
    if (!g.fsmall) {
        g.fsmall = scr ? scr->font : NULL;
    }
    if (scr && scr->touch_open) {
        lr_touch_set_filter(&scr->touch, qp_filter, scr);
    }
}
