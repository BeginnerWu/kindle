/*
 * login.c — full-screen login form with the on-screen keyboard.
 */
#include "login.h"

#include <stdio.h>
#include <string.h>

#include "api.h"
#include "net.h"
#include "theme.h"
#include "touch.h"
#include "ui.h"

typedef struct {
    int x;
    int y;
    int w;
    int h;
    int server_y;
    int user_y;
    int pass_y;
    int login_y;
    int cancel_y;
} login_geom;

static void login_layout(int w, int h, int allow_cancel, login_geom *g)
{
    (void)h;
    g->x = w >= 1000 ? 64 : 24;
    g->w = w - 2 * g->x;
    g->h = 100;
    g->server_y = 352;
    g->user_y = 536;
    g->pass_y = 720;
    g->login_y = 960;
    g->cancel_y = allow_cancel ? 1092 : 0;
}

static void fill_frame(lr_canvas *c, int x, int y, int w, int h,
                       unsigned char fill, unsigned char border)
{
    lr_canvas_fill_rect(c, x, y, w, h, fill);
    lr_canvas_fill_rect(c, x, y, w, 2, border);
    lr_canvas_fill_rect(c, x, y + h - 2, w, 2, border);
    lr_canvas_fill_rect(c, x, y, 2, h, border);
    lr_canvas_fill_rect(c, x + w - 2, y, 2, h, border);
}

static int hit(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && y >= ry && x < rx + rw && y < ry + rh;
}

static int base_top(lr_font *f, int top)
{
    return top + lr_font_ascent(f);
}

static int base_mid(lr_font *f, int cy)
{
    return cy + (lr_font_ascent(f) - lr_font_descent(f)) / 2;
}

static void draw_label(lr_canvas *c, lr_font *f, int x, int top,
                       const char *s, unsigned char v)
{
    lr_canvas_set_ink(c, v);
    lr_draw_text(c, f, x, base_top(f, top), s);
}

static void draw_field(lr_canvas *c, lr_font *f, int x, int y, int w, int h,
                       const char *value, const char *placeholder,
                       int masked, const lr_theme *th)
{
    char stars[160];
    const char *shown = value;

    fill_frame(c, x, y, w, h, th->panel, th->muted);
    if (masked) {
        size_t n = strlen(value);
        size_t i;

        if (n >= sizeof(stars)) {
            n = sizeof(stars) - 1;
        }
        for (i = 0; i < n; i++) {
            stars[i] = '*';
        }
        stars[n] = '\0';
        shown = stars;
    }
    lr_canvas_set_ink(c, value[0] ? th->ink : th->muted);
    lr_draw_fit(c, f, x + 22, base_mid(f, y + h / 2), w - 44,
                value[0] ? shown : placeholder);
}

static void login_paint(lr_screen *scr, lr_config *cfg, lr_font *ftitle,
                        lr_font *fui, const char *heading,
                        const char *server, const char *user,
                        const char *pass, const char *msg, int busy,
                        int allow_cancel)
{
    const lr_theme *th = lr_theme_get(cfg->theme);
    lr_canvas *c = &scr->cv;
    int w = scr->fb.w;
    login_geom g;

    login_layout(w, scr->fb.h, allow_cancel, &g);
    lr_canvas_set_ink(c, th->ink);
    lr_canvas_clear(c, th->paper);

    lr_canvas_set_ink(c, th->ink);
    lr_draw_fit_center(c, ftitle, w / 2, base_mid(ftitle, 140), g.w, heading);
    lr_canvas_set_ink(c, th->muted);
    lr_draw_fit_center(c, fui, w / 2, base_mid(fui, 218), g.w,
                       allow_cancel ? "登录新账号以切换书架与阅读进度"
                                    : "登录账号，同步书架与阅读进度");

    draw_label(c, fui, g.x + 8, 294, "服务器地址", th->muted);
    draw_field(c, fui, g.x, g.server_y, g.w, g.h, server,
               "http://192.168.1.10:8080", 0, th);
    draw_label(c, fui, g.x + 8, 478, "用户名", th->muted);
    draw_field(c, fui, g.x, g.user_y, g.w, g.h, user, "请输入用户名", 0, th);
    draw_label(c, fui, g.x + 8, 662, "密码", th->muted);
    draw_field(c, fui, g.x, g.pass_y, g.w, g.h, pass, "请输入密码", 1, th);

    if (msg && msg[0]) {
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit_center(c, fui, w / 2, base_mid(fui, 890), g.w, msg);
    }

    lr_canvas_fill_rect(c, g.x, g.login_y, g.w, 108, th->ink);
    lr_canvas_set_ink(c, th->paper);
    lr_draw_fit_center(c, fui, w / 2, base_mid(fui, g.login_y + 54), g.w - 40,
                       busy ? "正在登录…" : "登录");

    if (allow_cancel) {
        fill_frame(c, g.x, g.cancel_y, g.w, 84, th->panel, th->muted);
        lr_canvas_set_ink(c, th->ink);
        lr_draw_fit_center(c, fui, w / 2, base_mid(fui, g.cancel_y + 42),
                           g.w - 40, "返回");
    }

    lr_screen_present(scr, 1);
}

static void trim_inplace(char *s)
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

int lr_login_show(lr_screen *scr, lr_config *cfg, const char *config_path,
                  const char *heading, int allow_cancel, char *token_out,
                  size_t token_cap, lr_stop_fn stopped)
{
    const lr_theme *th = lr_theme_get(cfg->theme);
    lr_font *ftitle;
    lr_font *fui;
    char server[sizeof(cfg->server)];
    char user[sizeof(cfg->user)];
    char pass[sizeof(cfg->pass)];
    char msg[320];
    login_geom g;
    int result = 0;

    if (token_out && token_cap) {
        token_out[0] = '\0';
    }
    ftitle = lr_font_open(scr->font_path, 48);
    fui = lr_font_open(scr->font_path, 36);
    if (!ftitle) {
        ftitle = scr->font;
    }
    if (!fui) {
        fui = scr->font;
    }
    snprintf(server, sizeof(server), "%s", cfg->server);
    snprintf(user, sizeof(user), "%s", cfg->user);
    snprintf(pass, sizeof(pass), "%s", cfg->pass);
    msg[0] = '\0';
    login_layout(scr->fb.w, scr->fb.h, allow_cancel, &g);
    login_paint(scr, cfg, ftitle, fui, heading ? heading : "登录",
                server, user, pass, msg, 0, allow_cancel);

    for (;;) {
        lr_touch_ev ev;
        int got;
        int action;

        if (stopped && stopped()) {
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
            if (allow_cancel) {
                result = 0;
                break;
            }
            continue;
        }
        if (ev.kind != LR_GESTURE_TAP) {
            continue;
        }
        if (hit(ev.x, ev.y, g.x, g.server_y, g.w, g.h)) {
            action = lr_ime_edit(scr, th, "服务器地址", server, server,
                                 sizeof(server), stopped);
            if (action == -1) {
                result = -1;
                break;
            }
            if (action == 1) {
                trim_inplace(server);
            }
            msg[0] = '\0';
            login_paint(scr, cfg, ftitle, fui, heading ? heading : "登录",
                        server, user, pass, msg, 0, allow_cancel);
            continue;
        }
        if (hit(ev.x, ev.y, g.x, g.user_y, g.w, g.h)) {
            action = lr_ime_edit(scr, th, "用户名", user, user,
                                 sizeof(user), stopped);
            if (action == -1) {
                result = -1;
                break;
            }
            if (action == 1) {
                trim_inplace(user);
            }
            msg[0] = '\0';
            login_paint(scr, cfg, ftitle, fui, heading ? heading : "登录",
                        server, user, pass, msg, 0, allow_cancel);
            continue;
        }
        if (hit(ev.x, ev.y, g.x, g.pass_y, g.w, g.h)) {
            action = lr_ime_edit(scr, th, "密码", pass, pass, sizeof(pass),
                                 stopped);
            if (action == -1) {
                result = -1;
                break;
            }
            msg[0] = '\0';
            login_paint(scr, cfg, ftitle, fui, heading ? heading : "登录",
                        server, user, pass, msg, 0, allow_cancel);
            continue;
        }
        if (allow_cancel &&
            hit(ev.x, ev.y, g.x, g.cancel_y, g.w, 84)) {
            result = 0;
            break;
        }
        if (!hit(ev.x, ev.y, g.x, g.login_y, g.w, 108)) {
            continue;
        }

        if (!server[0] || !user[0] || !pass[0]) {
            snprintf(msg, sizeof(msg), "%s",
                     !server[0] ? "请填写服务器地址"
                                : (!user[0] ? "请填写用户名" : "请填写密码"));
            login_paint(scr, cfg, ftitle, fui, heading ? heading : "登录",
                        server, user, pass, msg, 0, allow_cancel);
            continue;
        }
        if (strncmp(server, "https://", 8) == 0) {
            snprintf(msg, sizeof(msg), "%s", "当前版本不支持 https://");
            login_paint(scr, cfg, ftitle, fui, heading ? heading : "登录",
                        server, user, pass, msg, 0, allow_cancel);
            continue;
        }
        if (strncmp(server, "http://", 7) != 0) {
            char tmp[sizeof(server)];

            snprintf(tmp, sizeof(tmp), "http://%s", server);
            snprintf(server, sizeof(server), "%s", tmp);
        }
        {
            lr_net net;
            char err[256];

            if (lr_net_init(&net, server, "", cfg->connect_timeout,
                            cfg->read_timeout) != 0) {
                snprintf(msg, sizeof(msg), "%s", "服务器地址无效");
                login_paint(scr, cfg, ftitle, fui,
                            heading ? heading : "登录", server, user, pass,
                            msg, 0, allow_cancel);
                continue;
            }
            login_paint(scr, cfg, ftitle, fui, heading ? heading : "登录",
                        server, user, pass, msg, 1, allow_cancel);
            err[0] = '\0';
            if (lr_api_login(&net, user, pass, err, sizeof(err)) != 0) {
                snprintf(msg, sizeof(msg), "登录失败：%s",
                         err[0] ? err : "无法连接服务器");
                login_paint(scr, cfg, ftitle, fui,
                            heading ? heading : "登录", server, user, pass,
                            msg, 0, allow_cancel);
                continue;
            }
            snprintf(cfg->server, sizeof(cfg->server), "%s", server);
            snprintf(cfg->user, sizeof(cfg->user), "%s", user);
            snprintf(cfg->pass, sizeof(cfg->pass), "%s", pass);
            if (lr_config_save_server(config_path, cfg) != 0) {
                lr_log("login: could not save %s", config_path);
            } else {
                lr_log("login: saved credentials for %s", cfg->user);
            }
            if (token_out && token_cap) {
                snprintf(token_out, token_cap, "%s", net.token);
            }
            lr_log("login: ok user=%s server=%s", cfg->user, cfg->server);
            result = 1;
        }
        break;
    }

    if (ftitle && ftitle != scr->font) {
        lr_font_close(ftitle);
    }
    if (fui && fui != scr->font && fui != ftitle) {
        lr_font_close(fui);
    }
    return result;
}
