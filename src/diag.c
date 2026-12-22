/*
 * diag.c — temporary field diagnostics.
 *
 * Writes one plain-text report (default /mnt/us/lightreader/diag.txt) with:
 *   - device/config/cache state
 *   - font selection + a small render smoke test
 *   - raw server responses for bookshelf/progress (read-only, no writes)
 *
 * No tokens or passwords are written. Removed before the final package.
 */

#include "diag.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "cache.h"
#include "font.h"
#include "json.h"
#include "net.h"

#define DIAG_MAX_FILE 131072
#define DIAG_MAX_BODY 65536

static FILE *g_out;

static void out(const char *fmt, ...)
{
    va_list ap;

    if (!g_out) {
        return;
    }
    va_start(ap, fmt);
    vfprintf(g_out, fmt, ap);
    va_end(ap);
    fputc('\n', g_out);
    fflush(g_out);
}

static void dump_file(const char *label, const char *path, size_t max_bytes)
{
    FILE *f;
    long size;
    size_t left;

    f = fopen(path, "rb");
    if (!f) {
        out("[%s] missing: %s", label, path);
        return;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0) {
        fclose(f);
        out("[%s] unreadable: %s", label, path);
        return;
    }
    rewind(f);
    out("[%s] path=%s size=%ld", label, path, size);
    left = (size_t)size < max_bytes ? (size_t)size : max_bytes;
    if (left > 0) {
        char buf[1024];

        while (left > 0) {
            size_t want = left < sizeof(buf) ? left : sizeof(buf);
            size_t got = fread(buf, 1, want, f);

            if (got == 0) {
                break;
            }
            fwrite(buf, 1, got, g_out);
            left -= got;
        }
    }
    if ((size_t)size > max_bytes) {
        out("\n... truncated at %lu bytes ...", (unsigned long)max_bytes);
    }
    fputc('\n', g_out);
    fflush(g_out);
    fclose(f);
}

static void dump_cache_books(void)
{
    char dir[700];
    DIR *d;
    struct dirent *de;

    snprintf(dir, sizeof(dir), "%s/books", lr_data_path("cache"));
    out("[cache-books] dir=%s", dir);
    d = opendir(dir);
    if (!d) {
        out("  (cannot open directory)");
        return;
    }
    while ((de = readdir(d)) != NULL) {
        char ppath[900];
        struct stat st;

        if (de->d_name[0] < '0' || de->d_name[0] > '9') {
            continue;
        }
        snprintf(ppath, sizeof(ppath), "%s/%s/progress.json", dir, de->d_name);
        if (stat(ppath, &st) != 0) {
            out("  book %s: no progress.json", de->d_name);
        } else {
            dump_file("progress.json", ppath, 4096);
        }
    }
    closedir(d);
}

static void diag_font(const lr_config *cfg)
{
    lr_font_entry entries[16];
    char chosen[512];
    int n;
    int i;

    out("=== font ===");
    n = lr_font_cjk_list(entries, 16);
    out("cjk_list count=%d", n);
    for (i = 0; i < n; i++) {
        out("  font[%d] name=%s path=%s", i, entries[i].name, entries[i].path);
    }
    chosen[0] = '\0';
    if (!lr_font_find(cfg->font, 1, chosen, sizeof(chosen))) {
        out("lr_font_find: none found");
        return;
    }
    out("lr_font_find: %s", chosen);
    dump_file("bundled-font-stat", lr_root_path("assets/fonts/wqy-microhei.ttc"),
              0);
    {
        lr_font *f;
        int px = cfg->font_size > 0 ? cfg->font_size : 40;
        static const uint32_t cps[] = {
            'A', 0x4E2D, 0x6587, 0x4E66, 0x67B6, 0x8FDB, 0x5EA6,
            0xFF0C, 0x3002, 0x2026, 0x2014, 0x9F98, 0x3400, 0x20BB7
        };

        f = lr_font_open(chosen, px);
        if (!f) {
            out("lr_font_open failed at %d px", px);
            return;
        }
        out("font opened px=%d ascent=%d descent=%d gap=%d",
            lr_font_px(f), lr_font_ascent(f), lr_font_descent(f),
            lr_font_line_gap(f));
        for (i = 0; i < (int)(sizeof(cps) / sizeof(cps[0])); i++) {
            lr_bitmap bm;
            int has = lr_font_has(f, cps[i]);
            int can = lr_font_can_render(f, cps[i]);
            int adv = lr_font_advance(f, cps[i]);

            memset(&bm, 0, sizeof(bm));
            lr_font_bitmap(f, cps[i], &bm);
            out("  U+%04lX has=%d can=%d adv=%d bm=%dx%d x0=%d y0=%d",
                (unsigned long)cps[i], has, can, adv, bm.w, bm.h, bm.x0,
                bm.y0);
        }
        lr_font_close(f);
    }
}

static void dump_cached_shelf(void)
{
    lr_book *books = NULL;
    int count = 0;

    out("=== cache shelf/progress summary ===");
    dump_file("shelf.json", lr_data_path("cache/shelf.json"), DIAG_MAX_FILE);
    if (lr_cache_shelf_get(&books, &count) == 0) {
        int i;

        out("parsed shelf books=%d", count);
        for (i = 0; i < count; i++) {
            out("  book[%d] id=%d chapter=%d progress=%.2f mtime=%ld folder=%d",
                i, books[i].id, books[i].chapter_index,
                books[i].progress_percent, books[i].mtime,
                books[i].bookshelf_folder_id);
        }
        free(books);
    } else {
        out("lr_cache_shelf_get failed");
    }
    dump_cache_books();
}

static void raw_get(lr_net *net, const char *label, const char *path,
                    size_t max_body)
{
    lr_http r;
    char err[320];

    err[0] = '\0';
    out("--- GET %s (%s) ---", path, label);
    if (lr_http_do(net, "GET", path, NULL, NULL, &r, err, sizeof(err)) != 0) {
        out("transport error: %s", err);
        return;
    }
    out("HTTP %d len=%lu", r.status, (unsigned long)r.len);
    if (r.body && r.len > 0) {
        size_t show = r.len < max_body ? r.len : max_body;

        fwrite(r.body, 1, show, g_out);
        if (show < r.len) {
            fprintf(g_out, "\n... truncated (%lu of %lu bytes) ...",
                    (unsigned long)show, (unsigned long)r.len);
        }
        fputc('\n', g_out);
        fflush(g_out);
    } else {
        out("(empty body)");
    }
    lr_http_free(&r);
}

static void diag_network(const lr_config *cfg)
{
    lr_net net;
    char err[320];
    int ids[128];
    int nids = 0;
    int i;

    out("=== network ===");
    if (cfg->server[0] == '\0' || cfg->user[0] == '\0' ||
        cfg->pass[0] == '\0') {
        out("config incomplete; network probes skipped");
        return;
    }
    if (lr_net_init(&net, cfg->server, "", cfg->connect_timeout,
                    cfg->read_timeout) != 0) {
        out("lr_net_init failed for server=%s", cfg->server);
        return;
    }
    lr_net_set_tls(&net, cfg->insecure_tls, cfg->tls_ca);
    err[0] = '\0';
    out("login user=%s ...", cfg->user);
    if (lr_api_login(&net, cfg->user, cfg->pass, err, sizeof(err)) != 0) {
        out("login failed: %s", err);
        return;
    }
    out("login ok (token hidden)");

    {
        lr_http r;

        err[0] = '\0';
        out("--- GET /api/books?in_bookshelf=1&limit=1000 ---");
        if (lr_http_do(&net, "GET", "/api/books?in_bookshelf=1&limit=1000",
                       NULL, NULL, &r, err, sizeof(err)) == 0) {
            lr_json *v;

            out("HTTP %d len=%lu", r.status, (unsigned long)r.len);
            if (r.body && r.len > 0) {
                size_t show = r.len < DIAG_MAX_FILE ? r.len : DIAG_MAX_FILE;

                fwrite(r.body, 1, show, g_out);
                if (show < r.len) {
                    fprintf(g_out, "\n... truncated (%lu of %lu bytes) ...",
                            (unsigned long)show, (unsigned long)r.len);
                }
                fputc('\n', g_out);
                fflush(g_out);
                v = lr_json_parse(r.body, r.len);
                if (v && lr_json_typeof(v) == LR_JSON_ARRAY) {
                    size_t n = lr_json_count(v);
                    size_t k;

                    out("parsed bookshelf array count=%lu",
                        (unsigned long)n);
                    for (k = 0; k < n && nids < 128; k++) {
                        const lr_json *e = lr_json_at(v, k);
                        int id = (int)lr_json_obj_int(e, "id", 0);

                        if (id <= 0) {
                            continue;
                        }
                        ids[nids++] = id;
                        out("  id=%d title=%s ch=%ld pct=%.2f mtime=%ld "
                            "has_last_read=%d last_read=%ld "
                            "has_updated_at=%d updated_at=%ld",
                            id, lr_json_obj_string(e, "title", ""),
                            lr_json_obj_int(e, "chapter_index", 0),
                            lr_json_obj_number(e, "progress_percent", 0),
                            lr_json_obj_int(e, "mtime", 0),
                            lr_json_get(e, "last_read") != NULL,
                            lr_json_obj_int(e, "last_read", -1),
                            lr_json_get(e, "updated_at") != NULL,
                            lr_json_obj_int(e, "updated_at", -1));
                    }
                } else {
                    out("parsed bookshelf: not a JSON array");
                }
                lr_json_free(v);
            }
            lr_http_free(&r);
        } else {
            out("transport error: %s", err);
        }
    }

    if (nids == 0) {
        lr_book *books = NULL;
        int count = 0;

        if (lr_cache_shelf_get(&books, &count) == 0) {
            for (i = 0; i < count && nids < 128; i++) {
                if (books[i].id > 0) {
                    ids[nids++] = books[i].id;
                }
            }
            free(books);
            out("using %d cached shelf ids for progress probes", nids);
        }
    }

    raw_get(&net, "shelf folders", "/api/books/bookshelf/folders", 8192);

    for (i = 0; i < nids; i++) {
        char path[96];
        lr_progress p;
        int rc;

        snprintf(path, sizeof(path), "/api/books/%d/progress", ids[i]);
        raw_get(&net, "raw progress", path, 8192);
        memset(&p, 0, sizeof(p));
        err[0] = '\0';
        rc = lr_api_progress_get(&net, ids[i], &p, err, sizeof(err));
        out("lr_api_progress_get(%d) rc=%d err=%s ch=%d title=%s "
            "ch_pct=%.2f pct=%.2f scroll=%ld in_shelf=%d",
            ids[i], rc, err, p.chapter_index, p.chapter_title,
            p.chapter_percent, p.progress_percent, p.scroll_top,
            p.in_bookshelf);
    }
}

int lr_diag_run(const lr_config *cfg, const char *out_path)
{
    char path[700];
    char chosen_path[512];
    const char *p = out_path && out_path[0] ? out_path : lr_data_path("diag.txt");

    snprintf(path, sizeof(path), "%s", p);
    g_out = fopen(path, "wb");
    if (!g_out) {
        return 2;
    }

    out("=== lightreader field diagnostics ===");
    out("built %s %s", __DATE__, __TIME__);
    out("time=%ld", (long)time(NULL));
    out("LR_DATA=%s LR_ROOT=%s", lr_data_dir(), lr_root_dir());
    out("config: server=%s user=%s pass_len=%lu", cfg->server, cfg->user,
        (unsigned long)strlen(cfg->pass));
    out("config: connect_timeout=%d read_timeout=%d insecure_tls=%d tls_ca=%s",
        cfg->connect_timeout, cfg->read_timeout, cfg->insecure_tls,
        cfg->tls_ca);
    out("config: font=%s font_size=%d touch_device=%s",
        cfg->font, cfg->font_size, cfg->touch_device);

    out("=== env ===");
    dump_file("osrelease", "/proc/sys/kernel/osrelease", 256);
    dump_file("if_inet6", "/proc/net/if_inet6", 4096);
    dump_file("ipv6_route", "/proc/net/ipv6_route", 4096);
    dump_file("route", "/proc/net/route", 4096);
    dump_file("config.ini-size-only", lr_data_path("config.ini"), 0);

    snprintf(chosen_path, sizeof(chosen_path), "%s",
             lr_data_path("config.ini"));
    out("(config path above; credentials intentionally not dumped)");

    diag_font(cfg);
    dump_cached_shelf();
    diag_network(cfg);

    out("=== done ===");
    fclose(g_out);
    g_out = NULL;
    return 0;
}
