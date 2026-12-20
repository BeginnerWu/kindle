/*
 * hw.c — Kindle front light, Wi-Fi and device/storage queries.
 *
 * The Kindle userland exposes the front light and Wi-Fi enable switch through
 * lipc; wpa_cli handles scanning and joining networks. Every command is
 * best-effort: if a tool is missing we fall back to sysfs/files or report an
 * error instead of hanging the UI.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "hw.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include <linux/input.h>

#define BL_SYSFS "/sys/class/backlight/max77696-bl/brightness"
#define BL_SYSFS_MAX "/sys/class/backlight/max77696-bl/max_brightness"

static void trim_line(char *s)
{
    size_t n;

    if (!s) {
        return;
    }
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        memmove(s, s + 1, strlen(s));
    }
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
}

static int run_cmd(const char *cmd, char *out, size_t cap)
{
    FILE *f;
    size_t used = 0;
    int status;
    int rc;

    if (out && cap) {
        out[0] = '\0';
    }
    f = popen(cmd, "r");
    if (!f) {
        return -1;
    }
    if (out && cap) {
        while (used + 1 < cap && fgets(out + used, (int)(cap - used), f)) {
            used = strlen(out);
        }
        if (used > 0) {
            trim_line(out);
        }
    }
    status = pclose(f);
    if (status == -1) {
        return -1;
    }
    rc = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    return rc == 0 ? 0 : -1;
}

static int read_file_line(const char *path, char *out, size_t cap)
{
    FILE *f;
    size_t n;

    if (!out || cap == 0) {
        return -1;
    }
    out[0] = '\0';
    f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    if (!fgets(out, (int)cap, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    /* device-tree strings may be NUL padded; stop at the first NUL */
    n = 0;
    while (n + 1 < cap && out[n] != '\0') {
        n++;
    }
    for (size_t i = 0; i < n; i++) {
        if (out[i] == '\n' || out[i] == '\r') {
            out[i] = '\0';
            break;
        }
    }
    trim_line(out);
    return out[0] ? 0 : -1;
}

/* ---- front light -------------------------------------------------------- */

static int lipc_get_int(const char *cmd, int *out)
{
    char buf[128];
    char *end = NULL;
    long v;

    if (run_cmd(cmd, buf, sizeof(buf)) != 0 || !buf[0]) {
        return -1;
    }
    errno = 0;
    v = strtol(buf, &end, 10);
    if (errno != 0 || end == buf) {
        return -1;
    }
    *out = (int)v;
    return 0;
}

static int sysfs_backlight_max(void)
{
    char buf[64];
    int v;

    if (read_file_line(BL_SYSFS_MAX, buf, sizeof(buf)) == 0 &&
        sscanf(buf, "%d", &v) == 1 && v > 0) {
        return v;
    }
    return 255;
}

int lr_hw_backlight_max(void)
{
    int v;

    if (lipc_get_int("lipc-get-prop com.lab126.powerd flMaxIntensity "
                     "2>/dev/null", &v) == 0 &&
        v > 0 && v <= 1000) {
        return v;
    }
    return 24;
}

int lr_hw_backlight_get(void)
{
    int v;
    int max = lr_hw_backlight_max();
    char buf[64];

    if (lipc_get_int("lipc-get-prop com.lab126.powerd flIntensity "
                     "2>/dev/null", &v) == 0) {
        if (v < 0) {
            v = 0;
        }
        if (v > max) {
            v = max;
        }
        return v;
    }
    if (read_file_line(BL_SYSFS, buf, sizeof(buf)) == 0 &&
        sscanf(buf, "%d", &v) == 1) {
        int sm = sysfs_backlight_max();

        if (sm > 0) {
            v = (v * max + sm / 2) / sm;
        }
        if (v < 0) {
            v = 0;
        }
        if (v > max) {
            v = max;
        }
        return v;
    }
    return 12;
}

int lr_hw_backlight_set(int level)
{
    int max = lr_hw_backlight_max();
    char cmd[160];

    if (level < 0) {
        level = 0;
    }
    if (level > max) {
        level = max;
    }
    snprintf(cmd, sizeof(cmd),
             "lipc-set-prop com.lab126.powerd flIntensity %d >/dev/null "
             "2>&1", level);
    if (run_cmd(cmd, NULL, 0) == 0) {
        return 0;
    }
    {
        int sm = sysfs_backlight_max();
        FILE *f = fopen(BL_SYSFS, "w");
        int raw = sm > 0 ? (level * sm + max / 2) / max : level;

        if (!f) {
            return -1;
        }
        fprintf(f, "%d\n", raw);
        fclose(f);
        return 0;
    }
}

/* ---- Wi-Fi -------------------------------------------------------------- */

int lr_hw_wifi_enabled(void)
{
    char buf[128];
    char *end = NULL;
    long v;

    if (run_cmd("lipc-get-prop com.lab126.wifid enable 2>/dev/null", buf,
                sizeof(buf)) == 0 && buf[0]) {
        errno = 0;
        v = strtol(buf, &end, 10);
        if (errno == 0 && end != buf) {
            return v != 0 ? 1 : 0;
        }
    }
    /* Older firmware may not expose the lipc property; wpa_cli status can
     * at least tell us whether wlan0 is up. */
    if (run_cmd("wpa_cli -i wlan0 status 2>/dev/null", buf, sizeof(buf)) ==
            0 && buf[0]) {
        return 1;
    }
    return -1;
}

int lr_hw_wifi_set_enabled(int on)
{
    char cmd[160];

    snprintf(cmd, sizeof(cmd),
             "lipc-set-prop com.lab126.wifid enable %d >/dev/null 2>&1",
             on ? 1 : 0);
    if (run_cmd(cmd, NULL, 0) == 0) {
        return 0;
    }
    return -1;
}

/* Finds a "key=value" line in wpa_cli status output. The key must match at
 * the start of a line: a plain strstr("ssid=") matches the middle of
 * "bssid=cc:db:..." and shows the access point MAC as the network name. */
static int wpa_status_value(const char *buf, const char *key, char *out,
                            size_t cap)
{
    size_t kl = strlen(key);
    const char *p = buf;

    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t ll = e ? (size_t)(e - p) : strlen(p);

        if (ll >= kl && strncmp(p, key, kl) == 0) {
            size_t n = ll - kl;

            if (n > 0 && p[kl + n - 1] == '\r') {
                n--;
            }
            if (n >= cap) {
                n = cap - 1;
            }
            if (out && cap) {
                memcpy(out, p + kl, n);
                out[n] = '\0';
            }
            return 0;
        }
        if (!e) {
            break;
        }
        p = e + 1;
    }
    return -1;
}

static int wpa_status_ssid(char *ssid, size_t cap)
{
    char buf[2048];
    char name[128];

    if (ssid && cap) {
        ssid[0] = '\0';
    }
    name[0] = '\0';
    if (run_cmd("wpa_cli -i wlan0 status 2>/dev/null", buf, sizeof(buf)) ==
            0 &&
        strstr(buf, "wpa_state=COMPLETED") &&
        wpa_status_value(buf, "ssid=", name, sizeof(name)) == 0 && name[0]) {
        if (ssid && cap) {
            snprintf(ssid, cap, "%s", name);
        }
        return 1;
    }
    return 0;
}

/* lipc-hash-prop prints a hasharray as lines like:
 *   Hash Index: 0
 *     essid="My Network"
 * Extract the essid value from such output. */
static int parse_hash_essid(const char *buf, char *ssid, size_t cap)
{
    const char *line = buf;

    while (line && *line) {
        const char *e = strchr(line, '\n');
        const char *p = line;
        const char *end = e ? e : line + strlen(line);

        while (p < end && isspace((unsigned char)*p)) {
            p++;
        }
        if (end - p >= 5 && strncmp(p, "essid", 5) == 0) {
            const char *q = p + 5;

            while (q < end && (*q == ' ' || *q == '\t')) {
                q++;
            }
            if (q < end && *q == '=') {
                char quote = 0;
                size_t n = 0;

                q++;
                while (q < end && (*q == ' ' || *q == '\t')) {
                    q++;
                }
                if (q < end && (*q == '"' || *q == '\'')) {
                    quote = *q++;
                }
                while (q < end) {
                    if (quote) {
                        if (*q == quote) {
                            break;
                        }
                    } else if (isspace((unsigned char)*q) || *q == ',' ||
                               *q == '}' || *q == ';') {
                        break;
                    }
                    if (ssid && cap && n + 1 < cap) {
                        ssid[n] = *q;
                    }
                    n++;
                    q++;
                }
                if (n > 0 && ssid && cap) {
                    if (n >= cap) {
                        n = cap - 1;
                    }
                    ssid[n] = '\0';
                    return 1;
                }
            }
        }
        if (!e) {
            break;
        }
        line = e + 1;
    }
    if (ssid && cap) {
        ssid[0] = '\0';
    }
    return 0;
}

static int wifid_state_ssid(char *ssid, size_t cap)
{
    char buf[2048];

    if (ssid && cap) {
        ssid[0] = '\0';
    }
    if (run_cmd("lipc-get-prop com.lab126.wifid cmState 2>/dev/null", buf,
                sizeof(buf)) != 0 || strcmp(buf, "CONNECTED") != 0) {
        return 0;
    }
    buf[0] = '\0';
    if (run_cmd("lipc-hash-prop -n com.lab126.wifid currentEssid "
                "</dev/null 2>/dev/null",
                buf, sizeof(buf)) == 0 &&
        parse_hash_essid(buf, ssid, cap)) {
        return 1;
    }
    buf[0] = '\0';
    if (run_cmd("lipc-get-prop com.lab126.wifid currentEssid 2>/dev/null",
                buf, sizeof(buf)) == 0 &&
        parse_hash_essid(buf, ssid, cap)) {
        return 1;
    }
    return 0;
}

static int lipc_wifi_ssid(char *ssid, size_t cap)
{
    char buf[2048];

    if (ssid && cap) {
        ssid[0] = '\0';
    }
    if (run_cmd("lipc-get-prop com.lab126.wifid ssid 2>/dev/null", buf,
                sizeof(buf)) == 0 && buf[0]) {
        if (ssid && cap) {
            snprintf(ssid, cap, "%s", buf);
        }
        return 1;
    }
    return 0;
}

void lr_hw_wifi_current(char *ssid, size_t cap, int *connected)
{
    if (ssid && cap) {
        ssid[0] = '\0';
    }
    if (connected) {
        *connected = 0;
    }
    if (wpa_status_ssid(ssid, cap)) {
        if (connected) {
            *connected = 1;
        }
        return;
    }
    if (wifid_state_ssid(ssid, cap)) {
        if (connected) {
            *connected = 1;
        }
        return;
    }
    if (lipc_wifi_ssid(ssid, cap)) {
        if (connected) {
            *connected = 1;
        }
    }
}

static int signal_bars(int dbm)
{
    if (dbm >= -55) {
        return 4;
    }
    if (dbm >= -67) {
        return 3;
    }
    if (dbm >= -78) {
        return 2;
    }
    return 1;
}

static int scan_has(const lr_wifi_net *out, int n, const char *ssid)
{
    int i;

    for (i = 0; i < n; i++) {
        if (strcmp(out[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return -1;
}

int lr_hw_wifi_scan(lr_wifi_net *out, int max)
{
    char cur_ssid[96];
    int cur_connected = 0;
    int attempt;
    int n = 0;
    int saw_header = 0;

    if (!out || max <= 0) {
        return -1;
    }
    lr_hw_wifi_current(cur_ssid, sizeof(cur_ssid), &cur_connected);
    /* Ask both wpa_supplicant and (as a fallback) wifid to start a scan; the
     * results are not ready immediately, so poll for a few seconds. */
    run_cmd("wpa_cli -i wlan0 scan >/dev/null 2>&1", NULL, 0);
    run_cmd("lipc-set-prop com.lab126.wifid scan 1 >/dev/null 2>&1", NULL, 0);
    for (attempt = 0; attempt < 8; attempt++) {
        FILE *f;
        char line[512];
        int status;
        int rc;

        usleep(attempt == 0 ? 400000 : 250000);
        n = 0;
        saw_header = 0;
        f = popen("wpa_cli -i wlan0 scan_results 2>/dev/null", "r");
        if (!f) {
            continue;
        }
        while (fgets(line, sizeof(line), f)) {
            char *p1;
            char *p2;
            char *p3;
            char *p4;
            char *name;
            int dbm;
            int bars;
            int locked;
            int idx;
            size_t len;

            if (strncmp(line, "bssid", 5) == 0 &&
                strstr(line, "signal")) {
                saw_header = 1;
                continue;
            }
            if (strncmp(line, "Selected interface", 18) == 0) {
                continue;
            }
            p1 = strchr(line, '\t');
            if (!p1) {
                continue;
            }
            p2 = strchr(p1 + 1, '\t');
            if (!p2) {
                continue;
            }
            p3 = strchr(p2 + 1, '\t');
            if (!p3) {
                continue;
            }
            p4 = strchr(p3 + 1, '\t');
            if (!p4) {
                continue;
            }
            *p1 = *p2 = *p3 = *p4 = '\0';
            name = p4 + 1;
            trim_line(name);
            len = strlen(name);
            if (len == 0) {
                continue;
            }
            dbm = atoi(p2 + 1);
            bars = signal_bars(dbm);
            locked = (strstr(p3 + 1, "WPA") || strstr(p3 + 1, "RSN") ||
                      strstr(p3 + 1, "WEP") || strstr(p3 + 1, "SAE"))
                         ? 1
                         : 0;
            idx = scan_has(out, n, name);
            if (idx >= 0) {
                if (bars > out[idx].signal) {
                    out[idx].signal = bars;
                }
                if (locked) {
                    out[idx].locked = 1;
                }
                if (cur_connected && strcmp(name, cur_ssid) == 0) {
                    out[idx].current = 1;
                }
                continue;
            }
            if (n >= max) {
                continue;
            }
            memset(&out[n], 0, sizeof(out[n]));
            snprintf(out[n].ssid, sizeof(out[n].ssid), "%s", name);
            out[n].signal = bars;
            out[n].locked = locked;
            out[n].current =
                cur_connected && strcmp(name, cur_ssid) == 0;
            n++;
        }
        status = pclose(f);
        rc = status != -1 && WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        if (n > 0 || (saw_header && rc == 0)) {
            return n;
        }
    }
    return saw_header ? 0 : -1;
}

/* Shell-quote one argument. */
static void sh_quote(const char *in, char *out, size_t cap)
{
    size_t k = 0;

    if (cap < 3) {
        if (cap) {
            out[0] = '\0';
        }
        return;
    }
    out[k++] = '\'';
    while (*in && k + 5 < cap) {
        if (*in == '\'') {
            memcpy(out + k, "'\\''", 4);
            k += 4;
        } else {
            out[k++] = *in;
        }
        in++;
    }
    out[k++] = '\'';
    out[k] = '\0';
}

/* wpa_cli reports protocol failures ("FAIL") on stdout but still exits 0,
 * so check the reply text instead of just the process status. */
static int wpa_reply_ok(const char *buf)
{
    const char *p = buf;

    while (p && *p) {
        const char *s;
        const char *e;

        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        s = p;
        while (*p && !isspace((unsigned char)*p)) {
            p++;
        }
        e = p;
        if (e - s == 2 && s[0] == 'O' && s[1] == 'K') {
            return 1;
        }
    }
    return 0;
}

static int run_wpa_ok(const char *cmd)
{
    char buf[512];

    if (run_cmd(cmd, buf, sizeof(buf)) != 0) {
        return -1;
    }
    return wpa_reply_ok(buf) ? 0 : -1;
}

static int parse_wpa_network_id(const char *buf)
{
    const char *p = buf;

    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        size_t i;

        while (n > 0 && isspace((unsigned char)p[n - 1])) {
            n--;
        }
        i = 0;
        while (i < n && isspace((unsigned char)p[i])) {
            i++;
        }
        if (i < n) {
            size_t j;
            int digits = 1;

            for (j = i; j < n; j++) {
                if (!isdigit((unsigned char)p[j])) {
                    digits = 0;
                    break;
                }
            }
            if (digits) {
                return atoi(p + i);
            }
        }
        if (!e) {
            break;
        }
        p = e + 1;
    }
    return -1;
}

static void hash_escape(const char *in, char *out, size_t cap)
{
    size_t k = 0;

    if (!cap) {
        return;
    }
    for (; *in && k + 3 < cap; in++) {
        if (*in == '\\' || *in == '"') {
            out[k++] = '\\';
        }
        out[k++] = *in;
    }
    out[k] = '\0';
}

static int wpa_psk_hex(const char *ssid, const char *password, char *out,
                       size_t cap)
{
    char a[512];
    char b[768];
    char cmd[1600];
    char buf[2048];
    const char *p;

    if (!out || cap < 2) {
        return -1;
    }
    out[0] = '\0';
    sh_quote(ssid, a, sizeof(a));
    sh_quote(password ? password : "", b, sizeof(b));
    snprintf(cmd, sizeof(cmd), "wpa_passphrase %s %s 2>/dev/null", a, b);
    if (run_cmd(cmd, buf, sizeof(buf)) != 0) {
        return -1;
    }
    p = buf;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);

        if (len >= 68 && strncmp(p, "psk=", 4) == 0) {
            const char *h = p + 4;
            size_t i;

            for (i = 0; i < 64; i++) {
                if (!isxdigit((unsigned char)h[i])) {
                    break;
                }
            }
            if (i == 64) {
                size_t n = cap > 64 ? 64 : cap - 1;

                memcpy(out, h, n);
                out[n] = '\0';
                return 0;
            }
        }
        if (!e) {
            break;
        }
        p = e + 1;
    }
    return -1;
}

static int wifid_available(void)
{
    char buf[64];

    return run_cmd("lipc-get-prop com.lab126.wifid cmState 2>/dev/null", buf,
                   sizeof(buf)) == 0;
}

static int wifid_create_profile(const char *ssid, const char *password,
                                const char *hex_psk, int locked, int legacy)
{
    char es[384];
    char ep[512];
    char ph[128];
    char hash[1200];
    char quoted[2400];
    char cmd[2600];

    hash_escape(ssid, es, sizeof(es));
    if (!locked) {
        if (legacy) {
            snprintf(hash, sizeof(hash),
                     "{essid=\"%s\", smethod=\"open\", secured=\"no\"}", es);
        } else {
            snprintf(hash, sizeof(hash), "{essid=\"%s\", secured=\"no\"}",
                     es);
        }
    } else if (legacy) {
        if (!hex_psk || !hex_psk[0]) {
            return -1;
        }
        hash_escape(hex_psk, ph, sizeof(ph));
        snprintf(hash, sizeof(hash),
                 "{essid=\"%s\", smethod=\"wpa2\", secured=\"yes\", "
                 "psk=\"%s\"}",
                 es, ph);
    } else {
        hash_escape(password ? password : "", ep, sizeof(ep));
        snprintf(hash, sizeof(hash),
                 "{essid=\"%s\", secured=\"yes\", psk=\"%s\"}", es, ep);
    }
    sh_quote(hash, quoted, sizeof(quoted));
    snprintf(cmd, sizeof(cmd),
             "printf '%%s\\n' %s | lipc-hash-prop com.lab126.wifid "
             "createProfile >/dev/null 2>&1",
             quoted);
    return run_cmd(cmd, NULL, 0);
}

static void wifid_trigger_connect(const char *ssid)
{
    char arg[256];
    char quoted[1024];
    char cmd[1400];

    sh_quote(ssid, quoted, sizeof(quoted));
    snprintf(cmd, sizeof(cmd),
             "lipc-set-prop com.lab126.wifid cmConnect %s >/dev/null 2>&1",
             quoted);
    run_cmd(cmd, NULL, 0);
    snprintf(arg, sizeof(arg), "wifi:%s", ssid);
    sh_quote(arg, quoted, sizeof(quoted));
    snprintf(cmd, sizeof(cmd),
             "lipc-set-prop com.lab126.cmd ensureConnection %s "
             ">/dev/null 2>&1",
             quoted);
    run_cmd(cmd, NULL, 0);
}

static int wait_for_ssid(const char *ssid, int attempts)
{
    int i;
    char cur[128];

    for (i = 0; i < attempts; i++) {
        usleep(i == 0 ? 200000 : 250000);
        cur[0] = '\0';
        if (wpa_status_ssid(cur, sizeof(cur)) && strcmp(cur, ssid) == 0) {
            return 1;
        }
        cur[0] = '\0';
        if (wifid_state_ssid(cur, sizeof(cur)) && strcmp(cur, ssid) == 0) {
            return 1;
        }
        if ((i & 3) == 3) {
            cur[0] = '\0';
            if (lipc_wifi_ssid(cur, sizeof(cur)) && strcmp(cur, ssid) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

static int wifid_try_connect(const char *ssid, const char *password,
                             int locked, int legacy, const char *hex_psk)
{
    if (wifid_create_profile(ssid, password, hex_psk, locked, legacy) != 0) {
        return -2;
    }
    usleep(100000);
    wifid_trigger_connect(ssid);
    return wait_for_ssid(ssid, 20) ? 0 : -1;
}

int lr_hw_wifi_connect(const char *ssid, const char *password, int locked,
                       char *err, size_t cap)
{
    char idbuf[256];
    char arg[512];
    char inner[256];
    char quoted[1024];
    char cmd[1400];
    char cur[128];
    char hex_psk[65];
    int id;
    int rc;
    int attempt;

    if (!ssid || !ssid[0]) {
        snprintf(err, cap, "网络名称为空");
        return -1;
    }
    if (strchr(ssid, '\n') || strchr(ssid, '"')) {
        snprintf(err, cap, "网络名称包含不支持的字符");
        return -1;
    }
    if (locked && (!password || !password[0])) {
        snprintf(err, cap, "需要密码");
        return -1;
    }
    if (password && (strchr(password, '\n') || strchr(password, '"'))) {
        snprintf(err, cap, "密码包含不支持的字符");
        return -1;
    }
    lr_hw_wifi_set_enabled(1);
    run_cmd("lipc-set-prop com.lab126.cmd wirelessEnable 1 >/dev/null 2>&1",
            NULL, 0);

    /* Prefer Kindle's native wifid profile/connection path. Direct wpa_cli
     * changes are not picked up reliably by wifid (and are overwritten when
     * the stock Wi-Fi service manages the connection). */
    if (wifid_available()) {
        int modern = wifid_try_connect(ssid, password, locked, 0, NULL);
        int legacy = -2;

        if (modern == 0) {
            return 0;
        }
        hex_psk[0] = '\0';
        if (!locked) {
            legacy = wifid_try_connect(ssid, NULL, 0, 1, NULL);
        } else if (wpa_psk_hex(ssid, password, hex_psk, sizeof(hex_psk)) ==
                   0) {
            legacy = wifid_try_connect(ssid, password, locked, 1, hex_psk);
        }
        if (legacy == 0) {
            return 0;
        }
        if (modern == -1 || legacy == -1) {
            snprintf(err, cap, "连接超时，请检查密码或信号");
            return -1;
        }
    }

    if (run_cmd("wpa_cli -i wlan0 add_network 2>/dev/null", idbuf,
                sizeof(idbuf)) != 0) {
        snprintf(err, cap, "无法添加网络配置");
        return -1;
    }
    id = parse_wpa_network_id(idbuf);
    if (id < 0) {
        snprintf(err, cap, "无法添加网络配置");
        return -1;
    }
    /* SSID / PSK must reach wpa_cli wrapped in double quotes. */
    snprintf(inner, sizeof(inner), "\"%s\"", ssid);
    sh_quote(inner, quoted, sizeof(quoted));
    snprintf(cmd, sizeof(cmd),
             "wpa_cli -i wlan0 set_network %d ssid %s >/dev/null 2>&1", id,
             quoted);
    rc = run_wpa_ok(cmd);
    arg[0] = '\0';
    if (rc == 0 && !locked) {
        snprintf(cmd, sizeof(cmd),
                 "wpa_cli -i wlan0 set_network %d key_mgmt NONE "
                 ">/dev/null 2>&1", id);
        rc = run_wpa_ok(cmd);
    } else if (rc == 0 && locked) {
        snprintf(inner, sizeof(inner), "\"%s\"", password ? password : "");
        sh_quote(inner, arg, sizeof(arg));
        snprintf(cmd, sizeof(cmd),
                 "wpa_cli -i wlan0 set_network %d psk %s >/dev/null 2>&1",
                 id, arg);
        rc = run_wpa_ok(cmd);
    }
    if (rc == 0) {
        snprintf(cmd, sizeof(cmd),
                 "wpa_cli -i wlan0 select_network %d >/dev/null 2>&1", id);
        rc = run_wpa_ok(cmd);
    }
    if (rc == 0) {
        snprintf(cmd, sizeof(cmd),
                 "wpa_cli -i wlan0 enable_network %d >/dev/null 2>&1", id);
        run_cmd(cmd, NULL, 0);
        run_cmd("wpa_cli -i wlan0 save_config >/dev/null 2>&1", NULL, 0);
        run_cmd("wpa_cli -i wlan0 reassociate >/dev/null 2>&1", NULL, 0);
    }
    if (rc != 0) {
        snprintf(err, cap, "连接失败");
        return -1;
    }
    /* select_network only starts the association; wait until the link has
     * actually completed before reporting success or refreshing the UI. */
    for (attempt = 0; attempt < 24; attempt++) {
        usleep(attempt == 0 ? 150000 : 250000);
        cur[0] = '\0';
        if (wpa_status_ssid(cur, sizeof(cur)) && strcmp(cur, ssid) == 0) {
            return 0;
        }
        if (attempt == 4) {
            run_cmd("wpa_cli -i wlan0 reassociate >/dev/null 2>&1", NULL, 0);
        }
        if ((attempt & 3) == 3) {
            cur[0] = '\0';
            if (lipc_wifi_ssid(cur, sizeof(cur)) && strcmp(cur, ssid) == 0) {
                return 0;
            }
        }
    }
    snprintf(err, cap, "连接超时，请检查密码或信号");
    return -1;
}

/* ---- device information / storage --------------------------------------- */

static void mask_serial(const char *raw, char *out, size_t cap)
{
    size_t n = strlen(raw);
    char compact[64];
    size_t k = 0;
    size_t i;

    for (i = 0; i < n && k + 1 < sizeof(compact); i++) {
        if (raw[i] != ' ' && raw[i] != '\t') {
            compact[k++] = raw[i];
        }
    }
    compact[k] = '\0';
    if (k < 12 || k < 8) {
        snprintf(out, cap, "%s", raw);
        return;
    }
    snprintf(out, cap, "%.4s %.4s **** %.4s", compact, compact + 4,
             compact + k - 4);
}

void lr_hw_device_info(lr_device_info *info)
{
    char buf[256];

    if (!info) {
        return;
    }
    memset(info, 0, sizeof(*info));
    snprintf(info->name, sizeof(info->name), "%s", "我的 Kindle");
    if (run_cmd("lipc-get-prop com.lab126.system deviceName 2>/dev/null",
                buf, sizeof(buf)) == 0 && buf[0]) {
        snprintf(info->name, sizeof(info->name), "%s", buf);
    }
    if (read_file_line("/proc/device-tree/model", buf, sizeof(buf)) == 0 ||
        read_file_line("/sys/firmware/devicetree/base/model", buf,
                       sizeof(buf)) == 0) {
        snprintf(info->model, sizeof(info->model), "%s", buf);
    } else if (run_cmd("lipc-get-prop com.lab126.system model 2>/dev/null",
                       buf, sizeof(buf)) == 0 && buf[0]) {
        snprintf(info->model, sizeof(info->model), "%s", buf);
    } else {
        snprintf(info->model, sizeof(info->model), "%s",
                 "Kindle");
    }
    if (read_file_line("/etc/version.txt", buf, sizeof(buf)) == 0) {
        snprintf(info->firmware, sizeof(info->firmware), "%s", buf);
    } else if (run_cmd("lipc-get-prop com.lab126.system version "
                       "2>/dev/null", buf, sizeof(buf)) == 0 && buf[0]) {
        snprintf(info->firmware, sizeof(info->firmware), "%s", buf);
    } else {
        snprintf(info->firmware, sizeof(info->firmware), "%s", "未知");
    }
    if (read_file_line("/proc/usid", buf, sizeof(buf)) == 0) {
        mask_serial(buf, info->serial, sizeof(info->serial));
    } else if (run_cmd("lipc-get-prop com.lab126.system serialNumber "
                       "2>/dev/null", buf, sizeof(buf)) == 0 && buf[0]) {
        mask_serial(buf, info->serial, sizeof(info->serial));
    } else {
        snprintf(info->serial, sizeof(info->serial), "%s", "未知");
    }
}

static unsigned long long dir_size(const char *path, int depth)
{
    DIR *d;
    struct dirent *e;
    unsigned long long total = 0;

    if (depth > 8) {
        return 0;
    }
    d = opendir(path);
    if (!d) {
        return 0;
    }
    while ((e = readdir(d)) != NULL) {
        char child[768];
        struct stat st;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (lstat(child, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            total += dir_size(child, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            total += (unsigned long long)st.st_size;
        }
    }
    closedir(d);
    return total;
}

void lr_hw_storage(lr_storage_info *info)
{
    struct statvfs vfs;
    const char *base = lr_data_dir();
    char cache[512];
    unsigned long long total = 0;
    unsigned long long freeb = 0;

    if (!info) {
        return;
    }
    memset(info, 0, sizeof(*info));
    if (!base || !base[0]) {
        base = "/mnt/us";
    }
    if (statvfs(base, &vfs) == 0 && vfs.f_frsize > 0) {
        total = (unsigned long long)vfs.f_blocks *
                (unsigned long long)vfs.f_frsize;
        freeb = (unsigned long long)vfs.f_bavail *
                (unsigned long long)vfs.f_frsize;
    }
    snprintf(cache, sizeof(cache), "%s", lr_data_path("cache"));
    info->total = total;
    info->free_bytes = freeb;
    info->used = total > freeb ? total - freeb : 0;
    info->cache = dir_size(cache, 0);
}

/* ---- power / sleep ------------------------------------------------------ */

int lr_hw_power_state(void)
{
    char buf[128];

    if (run_cmd("lipc-get-prop com.lab126.powerd state 2>/dev/null", buf,
                sizeof(buf)) != 0 ||
        !buf[0]) {
        return -1;
    }
    if (strstr(buf, "active") || strstr(buf, "Active")) {
        return 0;
    }
    if (strstr(buf, "creen") || strstr(buf, "uspend") ||
        strstr(buf, "leep") || strstr(buf, "Saver")) {
        return 1;
    }
    return -1;
}

int lr_hw_prevent_ss_get(void)
{
    int v;

    if (lipc_get_int("lipc-get-prop com.lab126.powerd preventScreenSaver "
                     "2>/dev/null", &v) != 0) {
        return -1;
    }
    return v != 0 ? 1 : 0;
}

int lr_hw_prevent_ss_set(int on)
{
    char cmd[160];

    snprintf(cmd, sizeof(cmd),
             "lipc-set-prop com.lab126.powerd preventScreenSaver %d "
             ">/dev/null 2>&1",
             on ? 1 : 0);
    return run_cmd(cmd, NULL, 0);
}

int lr_hw_power_suspend(void)
{
    if (run_cmd("lipc-set-prop com.lab126.powerd powerButton 1 "
                ">/dev/null 2>&1",
                NULL, 0) == 0) {
        return 0;
    }
    if (run_cmd("lipc-set-prop -i com.lab126.powerd powerButton 1 "
                ">/dev/null 2>&1",
                NULL, 0) == 0) {
        return 0;
    }
    if (run_cmd("powerd_test -p >/dev/null 2>&1", NULL, 0) == 0) {
        return 0;
    }
    return -1;
}

static const char *hall_dir(void)
{
    static const char *const dirs[] = {
        "/sys/devices/system/wario_hall/wario_hall0",
        "/sys/bus/platform/devices/eink_hall",
        "/sys/bus/platform/drivers/hall_sensor/rex_hall",
        "/sys/devices/platform/eink_hall",
        NULL
    };
    char path[256];
    int i;

    for (i = 0; dirs[i]; i++) {
        if (access(dirs[i], F_OK) == 0) {
            return dirs[i];
        }
        snprintf(path, sizeof(path), "%s/hall_detect", dirs[i]);
        if (access(path, F_OK) == 0) {
            return dirs[i];
        }
    }
    return NULL;
}

int lr_hw_hall_get_enable(void)
{
    const char *dir = hall_dir();
    char path[256];
    char buf[64];
    int v;

    if (!dir) {
        return -1;
    }
    snprintf(path, sizeof(path), "%s/hall_enable", dir);
    if (read_file_line(path, buf, sizeof(buf)) != 0 ||
        sscanf(buf, "%d", &v) != 1) {
        return -1;
    }
    return v != 0 ? 1 : 0;
}

int lr_hw_hall_set_enable(int on)
{
    const char *dir = hall_dir();
    char path[256];
    FILE *f;

    if (!dir) {
        return -1;
    }
    snprintf(path, sizeof(path), "%s/hall_enable", dir);
    f = fopen(path, "w");
    if (!f) {
        return -1;
    }
    fprintf(f, "%d\n", on ? 1 : 0);
    fclose(f);
    return 0;
}

int lr_hw_hall_detect(void)
{
    const char *dir = hall_dir();
    char path[256];
    char buf[64];
    int v;

    if (!dir) {
        return -1;
    }
    snprintf(path, sizeof(path), "%s/hall_detect", dir);
    if (read_file_line(path, buf, sizeof(buf)) != 0 ||
        sscanf(buf, "%d", &v) != 1) {
        return -1;
    }
    return v;
}

static int hw_bit_set(const unsigned long *bits, int nr)
{
    int per = (int)(8 * sizeof(long));

    return (int)((bits[nr / per] >> (nr % per)) & 1UL);
}

int lr_hw_powerkey_find(const char *exclude, char *out, size_t cap)
{
    int i;

    for (i = 0; i < 32; i++) {
        char path[64];
        char name[64] = {0};
        unsigned long ev_bits[(EV_MAX + 8 * sizeof(long)) /
                              (8 * sizeof(long))] = {0};
        unsigned long key_bits[(KEY_MAX + 8 * sizeof(long)) /
                               (8 * sizeof(long))] = {0};
        int fd;

        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        if (exclude && strcmp(exclude, path) == 0) {
            continue;
        }
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 ||
            !hw_bit_set(ev_bits, EV_KEY) ||
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0 ||
            !hw_bit_set(key_bits, KEY_POWER)) {
            close(fd);
            continue;
        }
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
            name[0] = '\0';
        }
        close(fd);
        if (out && cap > 0) {
            snprintf(out, cap, "%s", path);
        }
        lr_log("hw: power key at %s name=\"%s\"", path, name);
        return 0;
    }
    return -1;
}
