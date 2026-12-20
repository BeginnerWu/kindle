/*
 * lightreader — a native reader for the Kindle Paperwhite 3.
 *
 *   lightreader              shelf, toc and reading from the configured server
 *   lightreader --local      read cfg.text_file instead of the server
 *   lightreader --probe      kernel / framebuffer / touch diagnostics
 *   lightreader --fonts      list font candidates the app can use
 *   lightreader --api        log in and exercise the server API
 *   lightreader --selftest   exercise the e-ink refresh modes
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "api.h"
#include "app.h"
#include "config.h"
#include "fb.h"
#include "font.h"
#include "html.h"
#include "lr.h"
#include "probe.h"
#include "reader.h"
#include "text.h"

static void usage(void)
{
    printf("usage: %s [option]\n"
           "  (none)        open the shelf and read from the server\n"
           "  --local       read the text file named in config.ini\n"
           "  --probe       kernel/framebuffer/touch diagnostics\n"
           "  --fonts       list usable font files\n"
           "  --api         log in and exercise the server API\n"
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

/* A headless check of the whole network path: this is what to run over SSH
 * when the screen shows "登录失败" and the log is not at hand. */
static int api_selftest(lr_config *cfg)
{
    lr_net net;
    lr_book *books = NULL;
    int n = 0;
    int i;
    char err[320];

    if (cfg->server[0] == '\0') {
        printf("api: [server] url is empty in config.ini\n");
        return 1;
    }
    if (lr_net_init(&net, cfg->server, "", cfg->connect_timeout,
                    cfg->read_timeout) != 0) {
        printf("api: cannot parse server [%s]\n", cfg->server);
        return 1;
    }
    lr_net_set_tls(&net, cfg->insecure_tls, cfg->tls_ca);
    lr_net_set_proxy(&net, cfg->proxy);
    printf("api: server=%s user=%s pass=%lu bytes\n", net.base,
           cfg->user[0] ? cfg->user : "(unset)",
           (unsigned long)strlen(cfg->pass));

    err[0] = '\0';
    if (lr_api_login(&net, cfg->user, cfg->pass, err, sizeof(err)) != 0) {
        printf("api: login failed: %s\n", err);
        if (strstr(err, "HTTP 400")) {
            printf("api: the server refuses the login body; check the "
                   "[server] username / password in config.ini\n");
        }
        return 1;
    }
    printf("api: login ok\n");

    if (lr_api_bookshelf(&net, &books, &n, err, sizeof(err)) != 0) {
        printf("api: shelf failed: %s\n", err);
        return 1;
    }
    printf("api: shelf has %d book(s)\n", n);
    for (i = 0; i < n && i < 10; i++) {
        printf("  #%d  %.0f%%  %s\n", books[i].id,
               books[i].progress_percent, books[i].title);
    }

    if (n > 0) {
        lr_progress prog;
        lr_toc toc;

        if (lr_api_progress_get(&net, books[0].id, &prog, err,
                                sizeof(err)) == 0) {
            printf("api: progress chapter=%d %.1f%% book=%.1f%%\n",
                   prog.chapter_index, prog.chapter_percent,
                   prog.progress_percent);
        }
        if (lr_api_toc(&net, books[0].id, &toc, err, sizeof(err)) == 0) {
            printf("api: toc %d chapter(s), format=%s, lines=%ld\n", toc.count,
                   toc.format, toc.total_lines);
            if (toc.count > 0) {
                char *html = NULL;
                size_t hlen = 0;
                const lr_toc_item *it = &toc.items[0];
                long end = toc.count > 1 ? toc.items[1].line : toc.total_lines;
                int use_href = strcmp(toc.format, "epub") == 0 &&
                               it->href[0] != '\0';

                if (lr_api_chapter(&net, books[0].id, 0,
                                   use_href ? it->href : "", it->line, end,
                                   &html, &hlen, err, sizeof(err)) == 0) {
                    char *plain = lr_html_to_text(html, hlen, NULL);
                    size_t plen = plain ? strlen(plain) : 0;
                    size_t take = plen > 60 ? 60 : plen;

                    printf("api: chapter 0 is %lu bytes of html, %lu bytes of "
                           "text: %.*s\n",
                           (unsigned long)hlen, (unsigned long)plen,
                           (int)take, plain ? plain : "");
                    free(plain);
                    free(html);
                } else {
                    printf("api: chapter 0 failed: %s\n", err);
                }
            }
            lr_api_toc_free(&toc);
        } else {
            printf("api: toc failed: %s\n", err);
        }
    }

    lr_api_books_free(books);
    return 0;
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
    if (cmd && strcmp(cmd, "--api") == 0) {
        lr_config_load(&cfg, lr_data_path("config.ini"));
        rc = api_selftest(&cfg);
        goto done;
    }
    if (cmd && cmd[0] == '-') {
        if (strcmp(cmd, "--local") == 0) {
            lr_config_load(&cfg, lr_data_path("config.ini"));
            lr_log("config: server=%s user=%s font=%s size=%d",
                   cfg.server[0] ? cfg.server : "(unset)",
                   cfg.user[0] ? cfg.user : "(unset)",
                   cfg.font[0] ? cfg.font : "(auto)", cfg.font_size);
            rc = lr_reader_run(&cfg);
            goto done;
        }
        usage();
        rc = 64;
        goto done;
    }

    lr_config_load(&cfg, lr_data_path("config.ini"));
    lr_log("config: server=%s user=%s font=%s size=%d",
           cfg.server[0] ? cfg.server : "(unset)",
           cfg.user[0] ? cfg.user : "(unset)",
           cfg.font[0] ? cfg.font : "(auto)", cfg.font_size);

    /* With a configured server this is the shelf; without one the local text
     * file still works, which is how P1.0 was validated. */
    if (cfg.server[0] != '\0') {
        rc = lr_app_run(&cfg);
    } else {
        lr_log("no [server] url: falling back to %s", cfg.text_file);
        rc = lr_reader_run(&cfg);
    }

done:
    lr_log("exit %d", rc);
    lr_log_close();
    return rc;
}
