/*
 * lightreader 0.1.0 — P0 bring-up probe
 *
 * This is intentionally small: it proves that the cross-compiled binary runs on
 * the Kindle, that the framebuffer is reachable, and that we can find the touch
 * input device. The reader UI replaces this entry point in P1.
 *
 *   lightreader --version   print version, exit 0
 *   lightreader --probe     probe kernel / framebuffer / input (default)
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <linux/fb.h>
#include <linux/input.h>

#define APP_NAME    "lightreader"
#define APP_VERSION "0.1.0"

static void probe_kernel(void)
{
    struct utsname u;

    if (uname(&u) == 0) {
        printf("kernel: %s %s %s\n", u.sysname, u.release, u.machine);
    } else {
        printf("kernel: unavailable (%s)\n", strerror(errno));
    }
}

static int probe_framebuffer(const char *path)
{
    int fd;
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;

    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        printf("fb: open %s failed: %s\n", path, strerror(errno));
        return -1;
    }

    memset(&fix, 0, sizeof(fix));
    memset(&var, 0, sizeof(var));

    if (ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0) {
        printf("fb: FBIOGET_FSCREENINFO failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    if (ioctl(fd, FBIOGET_VSCREENINFO, &var) != 0) {
        printf("fb: FBIOGET_VSCREENINFO failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    printf("fb: %ux%u, %ubpp, line_length=%u, id=%s\n",
           var.xres, var.yres, var.bits_per_pixel, fix.line_length, fix.id);
    printf("fb: rotate=%u, grayscale=%u, smem_len=%u\n",
           var.rotate, var.grayscale, fix.smem_len);

    close(fd);
    return 0;
}

static int test_bit(const unsigned long *bits, int bit)
{
    return (bits[bit / (int)(8 * sizeof(long))] >> (bit % (int)(8 * sizeof(long)))) & 1UL;
}

static void probe_input(void)
{
    char path[64];
    int found = 0;

    for (int i = 0; i < 8; i++) {
        int fd;
        char name[64] = {0};
        unsigned long ev_bits[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
        unsigned long abs_bits[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
        int has_touch = 0;
        int has_mt = 0;

        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }

        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
            snprintf(name, sizeof(name), "(unnamed)");
        }

        if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0) {
            close(fd);
            continue;
        }

        if (test_bit(ev_bits, EV_ABS)) {
            if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0) {
                has_mt = test_bit(abs_bits, ABS_MT_POSITION_X) &&
                         test_bit(abs_bits, ABS_MT_POSITION_Y);
                has_touch = has_mt ||
                            (test_bit(abs_bits, ABS_X) && test_bit(abs_bits, ABS_Y));
            }
        }

        printf("input: %s name=\"%s\" abs=%d mt=%d\n",
               path, name, has_touch, has_mt);

        if (has_touch) {
            struct input_absinfo ax, ay;
            int code_x = has_mt ? ABS_MT_POSITION_X : ABS_X;
            int code_y = has_mt ? ABS_MT_POSITION_Y : ABS_Y;

            if (ioctl(fd, EVIOCGABS(code_x), &ax) == 0 &&
                ioctl(fd, EVIOCGABS(code_y), &ay) == 0) {
                printf("input: %s x=[%d..%d] y=[%d..%d]\n",
                       path, ax.minimum, ax.maximum, ay.minimum, ay.maximum);
            }
            found++;
        }

        close(fd);
    }

    if (found == 0) {
        printf("input: no touch device found (need root? check /dev/input)\n");
    }
}

int main(int argc, char **argv)
{
    int fb_ok;

    if (argc > 1 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        printf("%s %s\n", APP_NAME, APP_VERSION);
        return 0;
    }

    if (argc > 1 && strcmp(argv[1], "--help") == 0) {
        printf("usage: %s [--probe|--version|--help]\n", APP_NAME);
        return 0;
    }

    printf("%s %s\n", APP_NAME, APP_VERSION);
    probe_kernel();

    fb_ok = probe_framebuffer("/dev/fb0");
    probe_input();

    if (fb_ok != 0) {
        printf("result: framebuffer probe failed\n");
        return 1;
    }

    printf("result: ok\n");
    return 0;
}
