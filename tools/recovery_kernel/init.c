/*
 * Minimal init for the temporary Kindle PW3 recovery kernel.
 *
 * Restores the stock /lib/modules tree from the backup on the FAT user
 * partition, then sleeps forever.  The main (stock) kernel is flashed back
 * afterwards over USB/SDP; this init never modifies the kernel partition.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define BACKUP_DIR "/mnt/us/lightreader/backup/modules-stock-3.0.35-lab126"
#define TARGET_DIR "/root/lib/modules/3.0.35-lab126"
#define LOG_DIR    "/mnt/us/lightreader/logs"
#define LOG_FILE   LOG_DIR "/recovery_kernel.txt"
#define MARK_FILE  LOG_DIR "/recovery_kernel_done"

static int log_fd = -1;
static int errors = 0;
static unsigned long files_copied = 0;
static unsigned long long bytes_copied = 0;

static void logmsg(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    if (log_fd >= 0) {
        ssize_t ignored = write(log_fd, buf, (size_t)n);
        (void)ignored;
    }
    int k = open("/dev/kmsg", O_WRONLY);
    if (k >= 0) {
        ssize_t ignored = write(k, buf, (size_t)n);
        (void)ignored;
        close(k);
    }
}

static int write_all(int fd, const unsigned char *buf, size_t len)
{
    while (len) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    if (in < 0) {
        logmsg("recovery: open src failed %s errno=%d\n", src, errno);
        return -1;
    }
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        logmsg("recovery: open dst failed %s errno=%d\n", dst, errno);
        close(in);
        return -1;
    }
    unsigned char buf[65536];
    int ret = 0;
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            logmsg("recovery: read failed %s errno=%d\n", src, errno);
            ret = -1;
            break;
        }
        if (n == 0)
            break;
        if (write_all(out, buf, (size_t)n) < 0) {
            logmsg("recovery: write failed %s errno=%d\n", dst, errno);
            ret = -1;
            break;
        }
        bytes_copied += (unsigned long long)n;
    }
    if (ret == 0 && fsync(out) < 0) {
        logmsg("recovery: fsync failed %s errno=%d\n", dst, errno);
        ret = -1;
    }
    close(out);
    close(in);
    if (ret == 0) {
        files_copied++;
    }
    return ret;
}

static int copy_tree(const char *src, const char *dst)
{
    DIR *d = opendir(src);
    if (!d) {
        logmsg("recovery: opendir failed %s errno=%d\n", src, errno);
        return -1;
    }
    struct dirent *de;
    int ret = 0;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        char sp[1024], dp[1024];
        snprintf(sp, sizeof(sp), "%s/%s", src, de->d_name);
        snprintf(dp, sizeof(dp), "%s/%s", dst, de->d_name);
        struct stat st;
        if (lstat(sp, &st) < 0) {
            logmsg("recovery: lstat failed %s errno=%d\n", sp, errno);
            ret = -1;
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (mkdir(dp, 0755) < 0 && errno != EEXIST) {
                logmsg("recovery: mkdir failed %s errno=%d\n", dp, errno);
                ret = -1;
                continue;
            }
            if (copy_tree(sp, dp) < 0)
                ret = -1;
        } else if (S_ISREG(st.st_mode)) {
            if (copy_file(sp, dp) < 0)
                ret = -1;
        } else if (S_ISLNK(st.st_mode)) {
            char target[1024];
            ssize_t n = readlink(sp, target, sizeof(target) - 1);
            if (n < 0) {
                ret = -1;
                continue;
            }
            target[n] = '\0';
            unlink(dp);
            if (symlink(target, dp) < 0) {
                logmsg("recovery: symlink failed %s errno=%d\n", dp, errno);
                ret = -1;
            }
        }
    }
    closedir(d);
    return ret;
}

static void open_log_on_usb(void)
{
    mkdir("/mnt/us/lightreader", 0755);
    mkdir(LOG_DIR, 0755);
    log_fd = open(LOG_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
}

int main(void)
{
    logmsg("recovery: init started\n");

    mkdir("/mnt/us", 0755);
    mkdir("/root", 0755);

    if (mount("/dev/mmcblk0p4", "/mnt/us", "vfat", 0, NULL) < 0) {
        logmsg("recovery: rw mount p4 failed errno=%d\n", errno);
        if (mount("/dev/mmcblk0p4", "/mnt/us", "vfat", MS_RDONLY, NULL) < 0) {
            logmsg("recovery: ro mount p4 failed errno=%d\n", errno);
        } else {
            logmsg("recovery: mounted p4 read-only\n");
        }
    } else {
        logmsg("recovery: mounted p4 rw\n");
        open_log_on_usb();
    }

    struct stat st;
    if (stat(BACKUP_DIR, &st) < 0 || !S_ISDIR(st.st_mode)) {
        logmsg("recovery: backup directory missing: %s errno=%d\n",
               BACKUP_DIR, errno);
        goto out;
    }

    if (mount("/dev/mmcblk0p1", "/root", "ext3", 0, NULL) < 0) {
        logmsg("recovery: mount p1 failed errno=%d\n", errno);
        goto out;
    }
    logmsg("recovery: mounted p1\n");

    if (stat(TARGET_DIR, &st) < 0 || !S_ISDIR(st.st_mode)) {
        logmsg("recovery: target directory missing: %s errno=%d\n",
               TARGET_DIR, errno);
        errors++;
    }

    if (copy_tree(BACKUP_DIR, TARGET_DIR) < 0)
        errors++;
    sync();
    logmsg("recovery: copy finished files=%lu bytes=%llu errors=%d\n",
           files_copied, bytes_copied, errors);

    if (umount("/root") < 0) {
        logmsg("recovery: umount p1 failed errno=%d\n", errno);
        errors++;
    } else {
        logmsg("recovery: umounted p1\n");
    }
    sync();

out:
    if (errors == 0 && files_copied > 0) {
        int m = open(MARK_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (m >= 0) {
            const char *ok = "OK\n";
            ssize_t ignored = write(m, ok, 3);
            (void)ignored;
            close(m);
        }
        logmsg("recovery: SUCCESS files=%lu\n", files_copied);
    } else {
        logmsg("recovery: FAILED errors=%d files=%lu\n",
               errors, files_copied);
    }
    if (log_fd >= 0) {
        fsync(log_fd);
        close(log_fd);
        log_fd = -1;
    }
    sync();
    umount("/mnt/us");

    /* Keep the recovery kernel alive; the host re-enters SDP with the test
     * point and flashes the stock kernel back. */
    for (;;)
        pause();
    return 0;
}
