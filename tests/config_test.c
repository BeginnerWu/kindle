/*
 * config_test.c — the ini reader and the one-value writer used when the font
 * size is changed on the device.
 *
 * The interesting property is that lr_config_save_font_size() rewrites a
 * single line: comments, the [server] credentials and the other reader keys
 * must all survive, and the result must load back as the same size.
 */

#include <stdio.h>
#include <string.h>

#include "config.h"
#include "lr.h"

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

    remove(path);

    if (g_fail) {
        printf("config_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("config_test: ok\n");
    return 0;
}
