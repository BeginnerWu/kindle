/*
 * lightreader — a native reader for the Kindle Paperwhite 3.
 *
 *   lightreader              open the reader (KUAL entry point)
 *   lightreader --probe      kernel / framebuffer / touch diagnostics
 *   lightreader --fonts      list font candidates the app can use
 *   lightreader --selftest   exercise the e-ink refresh modes
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "fb.h"
#include "font.h"
#include "lr.h"
#include "probe.h"
#include "reader.h"
#include "text.h"

static void usage(void)
{
    printf("usage: %s [option]\n"
           "  (none)        open the reader\n"
           "  --probe       kernel/framebuffer/touch diagnostics\n"
           "  --fonts       list usable font files\n"
           "  --dryrun      lay out a built-in sample without a font\n"
           "  --selftest    e-ink waveform self test\n"
           "  --version     print version\n"
           "  --help        this text\n",
           LR_APP_NAME);
}

/* Monospace stand-in for a font, so the line breaker can be exercised on any
 * machine (including CI) with no font file at all. */
static int mono_advance(void *ctx, uint32_t cp)
{
    int em = *(int *)ctx;

    return lr_is_cjk(cp) ? em : (em + 1) / 2;
}

static int dryrun(void)
{
    static const char text[] =
        "轻阅读排版自检。第一段：中文字符之间可以断行，标点不能出现在行首，"
        "例如“引号”、（括号）和句号。\n\n"
        "Second paragraph mixes latin words with CJK characters so the "
        "breaker has to fall back to spaces and hyphens, e.g. a well-known "
        "compound-word hyphen break.\n\n"
        "第三段用来确认分页：重复的句子。重复的句子。重复的句子。重复的句子。"
        "重复的句子。重复的句子。重复的句子。重复的句子。重复的句子。重复的句子。"
        "重复的句子。重复的句子。重复的句子。重复的句子。重复的句子。\n";
    lr_layout lay;
    int em = 20;
    int i;
    int rc = 0;

    if (lr_layout_run(&lay, text, sizeof(text) - 1, mono_advance, &em, 1000, 40,
                      800, 40) != 0) {
        printf("dryrun: layout rejected its arguments\n");
        return 1;
    }

    printf("dryrun: lines=%d pages=%d\n", lay.nlines, lay.npages);

    if (lay.npages < 1) {
        printf("dryrun: FAIL no pages\n");
        rc = 1;
    }
    if (lay.pages[0] != 0) {
        printf("dryrun: FAIL first page does not start at line 0\n");
        rc = 1;
    }
    for (i = 0; i < lay.nlines; i++) {
        if (lay.lines[i].start > lay.lines[i].end) {
            printf("dryrun: FAIL line %d has inverted range\n", i);
            rc = 1;
        }
        if (i > 0 && lay.lines[i].start < lay.lines[i - 1].start) {
            printf("dryrun: FAIL line %d goes backwards\n", i);
            rc = 1;
        }
    }
    for (i = 1; i < lay.npages; i++) {
        if (lay.pages[i] <= lay.pages[i - 1] || lay.pages[i] >= lay.nlines) {
            printf("dryrun: FAIL page %d boundary is %d\n", i, lay.pages[i]);
            rc = 1;
        }
    }

    /* A line must never begin with closing punctuation: that is the whole
     * point of lr_no_line_start. */
    for (i = 1; i < lay.nlines; i++) {
        size_t at = lay.lines[i].start;
        size_t j = at;
        uint32_t cp;

        if (at >= sizeof(text) - 1) {
            break;
        }
        if (!lr_utf8_next(text, sizeof(text) - 1, &j, &cp)) {
            break;
        }
        if (lr_no_line_start(cp)) {
            printf("dryrun: FAIL line %d starts with U+%04X\n", i,
                   (unsigned)cp);
            rc = 1;
        }
    }

    lr_layout_free(&lay);
    printf("dryrun: %s\n", rc == 0 ? "ok" : "failed");
    return rc;
}

static void init_env(void)
{
    const char *data = getenv("LR_DATA");
    const char *root = getenv("LR_ROOT");

    lr_paths_init(data, root);
    lr_mkdir_p(lr_data_dir());
    lr_mkdir_p(lr_data_path("logs"));
    lr_mkdir_p(lr_data_path("cache"));
    lr_mkdir_p(lr_data_path("tmp"));
    lr_log_init(lr_data_path("logs/app.log"));
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : NULL;
    lr_config cfg;
    int rc;

    if (cmd && (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-V") == 0)) {
        printf("%s %s\n", LR_APP_NAME, LR_APP_VERSION);
        return 0;
    }
    if (cmd && (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0)) {
        usage();
        return 0;
    }

    init_env();
    lr_log("=== %s %s ===", LR_APP_NAME, LR_APP_VERSION);

    if (cmd && strcmp(cmd, "--probe") == 0) {
        printf("%s %s\n", LR_APP_NAME, LR_APP_VERSION);
        rc = lr_probe_run();
        goto done;
    }
    if (cmd && strcmp(cmd, "--fonts") == 0) {
        lr_font_list();
        rc = 0;
        goto done;
    }
    if (cmd && strcmp(cmd, "--dryrun") == 0) {
        rc = dryrun();
        goto done;
    }
    if (cmd && strcmp(cmd, "--selftest") == 0) {
        rc = lr_fb_selftest("/dev/fb0");
        goto done;
    }
    if (cmd && cmd[0] == '-') {
        usage();
        rc = 64;
        goto done;
    }

    lr_config_load(&cfg, lr_data_path("config.ini"));
    lr_log("config: server=%s user=%s font=%s size=%d",
           cfg.server[0] ? cfg.server : "(unset)",
           cfg.user[0] ? cfg.user : "(unset)",
           cfg.font[0] ? cfg.font : "(auto)", cfg.font_size);

    rc = lr_reader_run(&cfg);

done:
    lr_log("exit %d", rc);
    lr_log_close();
    return rc;
}
