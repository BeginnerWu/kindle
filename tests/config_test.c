/*
 * config_test.c — the ini reader and the one-value writer used when the font
 * size is changed on the device.
 *
 * The interesting property is that lr_config_save_font_size() rewrites a
 * single line: comments, the [server] credentials and the other reader keys
 * must all survive, and the result must load back as the same size.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "lr.h"
#include "theme.h"

static int g_fail;

static void expect(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        g_fail++;
    }
}

static int count_occurrences(const char *hay, const char *needle)
{
    int n = 0;
    const char *p = hay;

    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += strlen(needle);
    }
    return n;
}

int main(void)
{
    const char *path = "lr_config_test.ini";
    const char *tmp = "lr_config_test.ini.tmp";
    lr_config cfg;
    char *text;

    /* ---- 1. replace a value in the right section ---------------------- */
    {
        const char *ini = "; lightreader sample config\n"
                          "[server]\n"
                          "url = http://example.test\n"
                          "username = reader\n"
                          "\n"
                          "[reader]\n"
                          "font = \n"
                          "font_size = 32\n"
                          "line_height = 1.65\n"
                          "\n"
                          "[device]\n"
                          "touch_device = /dev/input/event1\n";

        expect(lr_write_file(path, ini, strlen(ini)) == 0, "seed config.ini");
    }

    expect(lr_config_save_font_size(path, 44) == 0, "save font_size 44");
    text = lr_read_file(path, NULL);
    expect(text != NULL, "read back");
    if (text) {
        expect(strstr(text, "font_size = 44") != NULL, "new value written");
        expect(strstr(text, "font_size = 32") == NULL, "old value gone");
        expect(count_occurrences(text, "font_size") == 1, "one font_size key");
        expect(strstr(text, "; lightreader sample config") != NULL,
               "comment kept");
        expect(strstr(text, "url = http://example.test") != NULL,
               "[server] kept");
        expect(strstr(text, "line_height = 1.65") != NULL,
               "neighbour key kept");
        expect(strstr(text, "touch_device = /dev/input/event1") != NULL,
               "[device] kept");
        free(text);
    }

    expect(lr_config_load(&cfg, path) == 0, "load after save");
    expect(cfg.font_size == 44, "loaded size is 44");
    expect(strcmp(cfg.server, "http://example.test") == 0, "loaded server url");
    expect(cfg.line_height > 1.6f && cfg.line_height < 1.7f,
           "loaded line_height");

    /* Saving the same value twice must not duplicate the key. */
    expect(lr_config_save_font_size(path, 40) == 0, "save font_size 40");
    expect(lr_config_save_font_size(path, 40) == 0, "save 40 again");
    text = lr_read_file(path, NULL);
    if (text) {
        expect(count_occurrences(text, "font_size") == 1,
               "still one font_size key");
        free(text);
    }
    expect(lr_config_load(&cfg, path) == 0, "load after second save");
    expect(cfg.font_size == 40, "loaded size is 40");

    /* ---- 2. a file with no [reader] section --------------------------- */
    {
        const char *ini = "[server]\nurl = http://other.test\n";

        expect(lr_write_file(path, ini, strlen(ini)) == 0, "write bare config");
    }
    expect(lr_config_save_font_size(path, 52) == 0, "save into a bare config");
    expect(lr_config_load(&cfg, path) == 0, "load bare config");
    expect(cfg.font_size == 52, "bare config got the size");
    expect(strcmp(cfg.server, "http://other.test") == 0, "bare config kept url");

    /* ---- 3. the file does not exist at all ---------------------------- */
    remove(path);
    expect(lr_config_save_font_size(path, 36) == 0, "create a missing config");
    expect(lr_config_load(&cfg, path) == 0, "load the created config");
    expect(cfg.font_size == 36, "created config has the size");
    expect(cfg.font_size != 0, "defaults still applied on top");

    /* ---- 4. out of range values are clamped, not written -------------- */
    expect(lr_config_save_font_size(path, 400) == 0, "save 400");
    expect(lr_config_load(&cfg, path) == 0, "load after 400");
    expect(cfg.font_size == 96, "400 clamped to 96");
    expect(lr_config_save_font_size(path, 1) == 0, "save 1");
    expect(lr_config_load(&cfg, path) == 0, "load after 1");
    expect(cfg.font_size == 8, "1 clamped to 8");

    /* ---- 5. no temp file is left behind ------------------------------- */
    expect(lr_read_file(tmp, NULL) == NULL, "no .tmp left behind");

    /* ---- 6. theme ids and typography validation ----------------------- */
    {
        const lr_theme *t = lr_theme_get("e_ink");
        int i;

        expect(t != NULL && strcmp(t->id, "light") == 0, "e_ink is light");
        expect(strcmp(lr_theme_get("sepia")->id, "sepia") == 0,
               "known theme kept");
        expect(strcmp(lr_theme_get("DARK")->id, "dark") == 0,
               "theme id is case-insensitive");
        /* Old App ids are mapped, so existing config.ini files keep a mood. */
        expect(strcmp(lr_theme_get("WARM")->id, "sepia") == 0,
               "warm maps to sepia");
        expect(strcmp(lr_theme_get("apricot")->id, "sepia") == 0,
               "apricot maps to sepia");
        expect(strcmp(lr_theme_get("night")->id, "dark") == 0,
               "night maps to dark");
        expect(strcmp(lr_theme_get("green")->id, "light") == 0,
               "green maps to light");
        expect(lr_theme_get("no-such-theme") == t, "unknown theme is light");
        expect(lr_theme_get(NULL) == t, "NULL theme is light");
        expect(strcmp(lr_theme_get("")->id, "light") == 0, "empty theme");
        expect(lr_theme_count() == 3, "paper, warm paper and night only");
        for (i = 0; i < lr_theme_count(); i++) {
            const lr_theme *cur = lr_theme_at(i);
            const lr_theme *nxt = lr_theme_next(cur->id);
            const lr_theme *prv = lr_theme_prev(cur->id);

            expect(nxt == lr_theme_at(i + 1), "theme next cycles forward");
            expect(prv == lr_theme_at(i - 1), "theme prev cycles backward");
            expect(lr_theme_shade(cur, 0) == cur->paper,
                   "shade 0 is paper");
            expect(lr_theme_shade(cur, 100) == cur->ink, "shade 100 is ink");
            expect(cur->paper != cur->ink, "paper and ink differ");
            if (cur->dark) {
                expect(cur->ink > cur->paper, "dark theme has light ink");
                expect(cur->ink == 255, "dark body ink is pure white");
            } else {
                expect(cur->ink < cur->paper, "light theme has dark ink");
                expect(cur->ink == 0, "paper body ink is pure black");
            }
            {
                unsigned char sub = lr_theme_subink(cur);
                expect((sub > cur->ink && sub < cur->paper) ||
                           (sub < cur->ink && sub > cur->paper),
                       "subink sits one step between ink and paper");
            }
        }
    }
    {
        const char *ini = "; keep me\n"
                          "[reader]\n"
                          "font_size = 30\n"
                          "align = sideways\n"
                          "theme = e_ink\n"
                          "\n"
                          "[server]\n"
                          "url = http://x.test\n";

        expect(lr_write_file(path, ini, strlen(ini)) == 0, "seed normalize");
        expect(lr_config_load(&cfg, path) == 0, "load normalize");
        expect(cfg.font_size == 30, "font size loaded");
        expect(strcmp(cfg.theme, "light") == 0, "e_ink normalized to light");
        expect(strcmp(cfg.align, "justify") == 0,
               "unknown align normalized to justify");

        {
            const char *ini2 = "[reader]\ntheme = nonsense\nalign = left\n";

            expect(lr_write_file(path, ini2, strlen(ini2)) == 0,
                   "seed unknown theme");
        }
        expect(lr_config_load(&cfg, path) == 0, "load unknown theme");
        expect(strcmp(cfg.theme, "light") == 0, "unknown theme is light");
        expect(strcmp(cfg.align, "left") == 0, "left align kept");
    }

    /* ---- 7. save_reader writes all seven keys and keeps the rest ------ */
    {
        const char *ini = "; top comment\n"
                          "[server]\n"
                          "url = http://srv.test\n"
                          "username = u\n"
                          "password = p\n"
                          "\n"
                          "[reader]\n"
                          "font = /tmp/a.ttf\n"
                          "font_size = 20\n"
                          "font_size = 24\n"
                          "align = justify\n"
                          "full_refresh_every = 8\n"
                          "\n"
                          "[device]\n"
                          "touch_device = /dev/input/event2\n";

        expect(lr_write_file(path, ini, strlen(ini)) == 0, "seed reader ini");
        cfg.font_size = 44;
        cfg.line_height = 1.75f;
        cfg.margin_h = 60;
        cfg.margin_v = 48;
        snprintf(cfg.align, sizeof(cfg.align), "%s", "left");
        snprintf(cfg.theme, sizeof(cfg.theme), "%s", "sepia");
        snprintf(cfg.font, sizeof(cfg.font), "%s", "/tmp/b.ttc");
        expect(lr_config_save_reader(path, &cfg) == 0, "save reader settings");
        text = lr_read_file(path, NULL);
        expect(text != NULL, "read saved reader ini");
        if (text) {
            expect(count_occurrences(text, "font_size") == 1,
                   "duplicate font_size collapsed");
            expect(strstr(text, "font_size = 44") != NULL,
                   "font_size overwritten");
            expect(strstr(text, "line_height = 1.75") != NULL,
                   "line_height inserted");
            expect(strstr(text, "margin_h = 60") != NULL, "margin_h inserted");
            expect(strstr(text, "margin_v = 48") != NULL, "margin_v inserted");
            expect(strstr(text, "align = left") != NULL, "align replaced");
            expect(strstr(text, "theme = sepia") != NULL, "theme inserted");
            expect(strstr(text, "font = /tmp/b.ttc") != NULL,
                   "font face replaced");
            expect(strstr(text, "font = /tmp/a.ttf") == NULL,
                   "old font face gone");
            expect(count_occurrences(text, "font = ") == 1, "one font key");
            expect(count_occurrences(text, "theme = sepia") == 1,
                   "one theme key");
            expect(strstr(text, "; top comment") != NULL, "comment kept");
            expect(strstr(text, "url = http://srv.test") != NULL,
                   "server kept");
            expect(strstr(text, "full_refresh_every = 8") != NULL,
                   "other reader key kept");
            expect(strstr(text, "touch_device = /dev/input/event2") != NULL,
                   "device kept");
            /* New keys go inside [reader], not under [device]. */
            expect(strstr(text, "[reader]") != NULL &&
                       strstr(text, "[reader]") < strstr(text, "margin_h = 60") &&
                       strstr(text, "margin_h = 60") < strstr(text, "[device]") &&
                       strstr(text, "theme = sepia") < strstr(text, "[device]"),
                   "missing keys inserted under [reader]");
            free(text);
        }
        expect(lr_config_load(&cfg, path) == 0, "reload saved reader ini");
        expect(cfg.font_size == 44, "reloaded font_size");
        expect(strcmp(cfg.font, "/tmp/b.ttc") == 0, "reloaded font face");
        expect(cfg.line_height > 1.74f && cfg.line_height < 1.76f,
               "reloaded line_height");
        expect(cfg.margin_h == 60 && cfg.margin_v == 48, "reloaded margins");
        expect(strcmp(cfg.align, "left") == 0, "reloaded align");
        expect(strcmp(cfg.theme, "sepia") == 0, "reloaded theme");
        expect(strcmp(cfg.server, "http://srv.test") == 0,
               "reloaded server kept");

        /* Alias and invalid values are written in normalized form. */
        cfg.font_size = 36;
        cfg.line_height = 1.5f;
        cfg.margin_h = 40;
        cfg.margin_v = 40;
        snprintf(cfg.align, sizeof(cfg.align), "%s", "bogus");
        snprintf(cfg.theme, sizeof(cfg.theme), "%s", "e_ink");
        expect(lr_config_save_reader(path, &cfg) == 0, "save normalized");
        text = lr_read_file(path, NULL);
        if (text) {
            expect(strstr(text, "theme = light") != NULL &&
                       strstr(text, "theme = e_ink") == NULL,
                   "saved theme id normalized");
            expect(strstr(text, "align = justify") != NULL,
                   "saved align normalized");
            free(text);
        }
        expect(lr_config_load(&cfg, path) == 0, "reload normalized");
        expect(strcmp(cfg.theme, "light") == 0 &&
                   strcmp(cfg.align, "justify") == 0,
               "normalized values reload");
    }

    /* ---- 8. no [reader] section at all -------------------------------- */
    {
        const char *ini = "[server]\nurl = http://bare.test\n";

        expect(lr_write_file(path, ini, strlen(ini)) == 0, "seed bare reader");
        cfg.font_size = 52;
        cfg.line_height = 1.6f;
        cfg.margin_h = 30;
        cfg.margin_v = 30;
        snprintf(cfg.align, sizeof(cfg.align), "%s", "justify");
        snprintf(cfg.theme, sizeof(cfg.theme), "%s", "dark");
        expect(lr_config_save_reader(path, &cfg) == 0,
               "save into ini without [reader]");
        expect(lr_config_load(&cfg, path) == 0, "reload without [reader]");
        expect(cfg.font_size == 52, "missing section got font_size");
        expect(cfg.margin_h == 30 && cfg.margin_v == 30,
               "missing section got margins");
        expect(strcmp(cfg.theme, "dark") == 0,
               "missing section got theme");
        expect(strcmp(cfg.server, "http://bare.test") == 0,
               "bare ini kept server");
        expect(lr_config_save_reader(path, NULL) != 0,
               "NULL config is rejected");
    }

    expect(lr_read_file(tmp, NULL) == NULL, "no .tmp after reader saves");

    /* ---- 9. device keys: auto_sleep default, validation and saving ---- */
    {
        const char *ini = "; keep device comment\n"
                          "[server]\n"
                          "url = http://d.test\n"
                          "\n"
                          "[device]\n"
                          "touch_device = /dev/input/event3\n"
                          "flip_touch = 1\n"
                          "\n"
                          "[sync]\n"
                          "progress_debounce = 3\n";

        expect(lr_write_file(path, ini, strlen(ini)) == 0, "seed device ini");
        expect(lr_config_load(&cfg, path) == 0, "load device ini");
        expect(cfg.auto_sleep == 300, "default auto_sleep is 300");
        expect(strcmp(cfg.touch_device, "/dev/input/event3") == 0,
               "touch_device loaded");
        expect(cfg.flip_touch == 1, "flip_touch loaded");

        cfg.auto_sleep = 600;
        expect(lr_config_save_device(path, &cfg) == 0, "save device settings");
        text = lr_read_file(path, NULL);
        expect(text != NULL, "read saved device ini");
        if (text) {
            expect(strstr(text, "auto_sleep = 600") != NULL,
                   "auto_sleep written");
            expect(count_occurrences(text, "auto_sleep") == 1,
                   "one auto_sleep key");
            expect(strstr(text, "touch_device = /dev/input/event3") != NULL,
                   "touch_device kept");
            expect(strstr(text, "flip_touch = 1") != NULL, "flip kept");
            expect(strstr(text, "url = http://d.test") != NULL,
                   "server kept by device save");
            expect(strstr(text, "; keep device comment") != NULL,
                   "comment kept by device save");
            expect(strstr(text, "progress_debounce = 3") != NULL,
                   "sync kept by device save");
            free(text);
        }
        expect(lr_config_load(&cfg, path) == 0, "reload device ini");
        expect(cfg.auto_sleep == 600, "auto_sleep reloaded");

        /* Negative values clamp to 0 (disabled) and huge ones to one day. */
        {
            const char *neg = "[device]\nauto_sleep = -5\n";
            const char *big = "[device]\nauto_sleep = 999999\n";

            expect(lr_write_file(path, neg, strlen(neg)) == 0,
                   "seed negative auto_sleep");
            expect(lr_config_load(&cfg, path) == 0,
                   "load negative auto_sleep");
            expect(cfg.auto_sleep == 0, "negative auto_sleep becomes 0");
            expect(lr_write_file(path, big, strlen(big)) == 0,
                   "seed huge auto_sleep");
            expect(lr_config_load(&cfg, path) == 0, "load huge auto_sleep");
            expect(cfg.auto_sleep == 86400,
                   "huge auto_sleep clamps to 86400");
        }

        /* A missing file gets a [device] section with the saved values. */
        remove(path);
        lr_config_defaults(&cfg);
        cfg.auto_sleep = 0;
        expect(lr_config_save_device(path, &cfg) == 0,
               "create device-only config");
        expect(lr_config_load(&cfg, path) == 0, "reload created ini");
        expect(cfg.auto_sleep == 0, "auto_sleep 0 round-trips");
        expect(strcmp(cfg.touch_device, "/dev/input/event1") == 0,
               "default touch_device written");
    }

    expect(lr_read_file(tmp, NULL) == NULL, "no .tmp after device saves");
    remove(path);

    if (g_fail) {
        printf("config_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("config_test: ok\n");
    return 0;
}
