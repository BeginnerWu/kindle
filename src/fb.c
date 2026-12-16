#include "fb.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <linux/fb.h>

/* ---- MXCFB interface -------------------------------------------------- */

struct mxcfb_rect {
    uint32_t top;
    uint32_t left;
    uint32_t width;
    uint32_t height;
};

struct mxcfb_alt_buffer_data {
    uint32_t phys_addr;
    uint32_t width;
    uint32_t height;
    struct mxcfb_rect alt_update_region;
};

/* PW2/PW3 (i.MX6 EPDC) layout. The Zelda/Rex Kindles put dither_mode and
 * quant_bit before alt_buffer_data; on this hardware those slots are the
 * Lab126 histogram waveform hints, followed by temp and flags. Both layouts
 * are 72 bytes, so the ioctl number matches either way and a wrong field
 * order fails silently instead of returning EINVAL. */
struct mxcfb_update_data {
    struct mxcfb_rect update_region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    uint32_t hist_bw_waveform_mode;
    uint32_t hist_gray_waveform_mode;
    int32_t temp;
    uint32_t flags;
    struct mxcfb_alt_buffer_data alt_buffer_data;
};

struct mxcfb_update_marker_data {
    uint32_t update_marker;
    uint32_t collision_test;
};

#define MXCFB_SEND_UPDATE _IOW('F', 0x2E, struct mxcfb_update_data)
#define MXCFB_WAIT_FOR_UPDATE_COMPLETE \
    _IOWR('F', 0x2F, struct mxcfb_update_marker_data)

#define WAVEFORM_MODE_DU 1
#define WAVEFORM_MODE_GC16 2
#define WAVEFORM_MODE_GC16_FAST 3
#define WAVEFORM_MODE_A2 4
#define WAVEFORM_MODE_GL16 5

/* TEMP_USE_AUTO (PW2/PW3): the driver picks the waveform bin from the
 * panel's ambient temperature instead of assuming 0 °C. */
#define TEMP_USE_AUTO 0x1001

#define UPDATE_MODE_PARTIAL 0
#define UPDATE_MODE_FULL 1

static void sleep_ms(int ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* ---- framebuffer ------------------------------------------------------ */

int lr_fb_open(lr_fb *fb, const char *path)
{
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;

    memset(fb, 0, sizeof(*fb));
    fb->fd = open(path, O_RDWR | O_CLOEXEC);
    if (fb->fd < 0) {
        lr_log("fb: open %s failed: %s", path, strerror(errno));
        return -1;
    }

    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &fix) != 0 ||
        ioctl(fb->fd, FBIOGET_VSCREENINFO, &var) != 0) {
        lr_log("fb: ioctl FBIOGET_* failed: %s", strerror(errno));
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    fb->w = (int)var.xres;
    fb->h = (int)var.yres;
    fb->bpp = (int)var.bits_per_pixel;
    fb->line_len = (int)fix.line_length;
    fb->mem_len = fix.smem_len;

    if (fb->bpp != 8) {
        lr_log("fb: unsupported bpp %d (expected 8)", fb->bpp);
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    fb->mem = mmap(NULL, fb->mem_len, PROT_READ | PROT_WRITE, MAP_SHARED,
                   fb->fd, 0);
    if (fb->mem == MAP_FAILED) {
        lr_log("fb: mmap failed: %s", strerror(errno));
        fb->mem = NULL;
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    lr_log("fb: %dx%d %dbpp line_length=%d id=%s", fb->w, fb->h, fb->bpp,
           fb->line_len, fix.id);
    return 0;
}

void lr_fb_close(lr_fb *fb)
{
    if (fb->mem) {
        munmap(fb->mem, fb->mem_len);
        fb->mem = NULL;
    }
    if (fb->fd >= 0) {
        close(fb->fd);
        fb->fd = -1;
    }
}

void lr_canvas_fill(unsigned char *canvas, int w, int h, unsigned char v)
{
    memset(canvas, v, (size_t)w * (size_t)h);
}

void lr_fb_blit(lr_fb *fb, const unsigned char *canvas, int x, int y, int w,
                int h)
{
    int row;

    if (!fb->mem) {
        return;
    }
    if (x < 0 || y < 0 || x + w > fb->w || y + h > fb->h) {
        lr_log("fb: blit out of range (%d,%d %dx%d)", x, y, w, h);
        return;
    }

    for (row = 0; row < h; row++) {
        memcpy(fb->mem + (size_t)(y + row) * (size_t)fb->line_len + (size_t)x,
               canvas + (size_t)row * (size_t)w, (size_t)w);
    }
}

static int send_update(lr_fb *fb, int x, int y, int w, int h, uint32_t wave,
                       uint32_t mode)
{
    struct mxcfb_update_data ud;
    int rc;

    memset(&ud, 0, sizeof(ud));
    ud.update_region.top = (uint32_t)y;
    ud.update_region.left = (uint32_t)x;
    ud.update_region.width = (uint32_t)w;
    ud.update_region.height = (uint32_t)h;
    ud.waveform_mode = wave;
    ud.update_mode = mode;
    ud.update_marker = ++fb->marker;
    ud.hist_bw_waveform_mode = WAVEFORM_MODE_DU;
    ud.hist_gray_waveform_mode = WAVEFORM_MODE_GC16_FAST;
    ud.temp = TEMP_USE_AUTO;
    ud.flags = 0;

    rc = ioctl(fb->fd, MXCFB_SEND_UPDATE, &ud);
    if (rc != 0) {
        lr_log("fb: MXCFB_SEND_UPDATE wave=%u mode=%u failed: %s", wave, mode,
               strerror(errno));
        return -1;
    }
    return 0;
}

/* Waits for the panel to finish the last queued update. This is what makes
 * consecutive page turns safe: writing pixels into the framebuffer while a
 * refresh is in flight shows up as torn, half-drawn text. The ioctl is not
 * supported by every frame buffer driver, so failure is not fatal - the
 * caller falls back to a sleep. */
static int wait_update(lr_fb *fb)
{
    struct mxcfb_update_marker_data md;

    if (fb->marker == 0) {
        return -1;
    }
    memset(&md, 0, sizeof(md));
    md.update_marker = fb->marker;
    md.collision_test = 0;
    /* The Kindle kernel returns the remaining wait in jiffies (>= 0) once
     * the update is complete; only a negative return is an error. */
    return ioctl(fb->fd, MXCFB_WAIT_FOR_UPDATE_COMPLETE, &md) >= 0 ? 0 : -1;
}

int lr_fb_update(lr_fb *fb, int x, int y, int w, int h, int full)
{
    if (w <= 0 || h <= 0) {
        return -1;
    }
    if (x < 0) {
        x = 0;
    }
    if (y < 0) {
        y = 0;
    }
    if (x + w > fb->w) {
        w = fb->w - x;
    }
    if (y + h > fb->h) {
        h = fb->h - y;
    }

    /* DU only paints pixels whose new value is pure black or white; anything
     * else is left as-is on the panel. The themes use near-black ink on
     * tinted paper (e.g. 31 on 249), so DU page turns did not change a single
     * pixel even though the reader had already advanced the page and saved
     * progress. Page turns now use the grayscale fast waveform with a partial
     * update (changed pixels only, no full-screen flash); the periodic clear
     * still uses GC16 with UPDATE_MODE_FULL. The caller has already blitted
     * the whole canvas, and lab126_gui is stopped while we own the screen. */
    if (full) {
        if (send_update(fb, x, y, w, h, WAVEFORM_MODE_GC16,
                        UPDATE_MODE_FULL) != 0 &&
            send_update(fb, x, y, w, h, WAVEFORM_MODE_GC16,
                        UPDATE_MODE_PARTIAL) != 0) {
            return -1;
        }
    } else {
        if (send_update(fb, x, y, w, h, WAVEFORM_MODE_GC16_FAST,
                        UPDATE_MODE_PARTIAL) != 0 &&
            send_update(fb, x, y, w, h, WAVEFORM_MODE_GC16,
                        UPDATE_MODE_PARTIAL) != 0 &&
            send_update(fb, x, y, w, h, WAVEFORM_MODE_GC16,
                        UPDATE_MODE_FULL) != 0) {
            return -1;
        }
    }

    /* Prefer blocking on the driver's completion marker; fall back to a fixed
     * delay (timed from the panel specs) when the ioctl is unsupported. */
    if (wait_update(fb) != 0) {
        static int warned;

        if (!warned) {
            lr_log("fb: wait-for-complete unsupported: %s (using delays)",
                   strerror(errno));
            warned = 1;
        }
        sleep_ms(full ? 500 : 200);
    }
    return 0;
}

int lr_fb_selftest(const char *path)
{
    lr_fb fb;
    unsigned char *canvas;
    size_t n;
    int rc = 0;

    if (lr_fb_open(&fb, path) != 0) {
        return 1;
    }

    n = (size_t)fb.w * (size_t)fb.h;
    canvas = lr_xmalloc(n);

    /* 1) plain clear to white */
    lr_canvas_fill(canvas, fb.w, fb.h, 255);
    lr_fb_blit(&fb, canvas, 0, 0, fb.w, fb.h);
    lr_log("fb-selftest: white full GC16 -> %d",
           send_update(&fb, 0, 0, fb.w, fb.h, WAVEFORM_MODE_GC16,
                       UPDATE_MODE_FULL));
    sleep_ms(500);

    /* 2) a black band, partial DU */
    memset(canvas, 0, (size_t)fb.w * 200);
    lr_fb_blit(&fb, canvas, 0, 300, fb.w, 200);
    lr_log("fb-selftest: band partial DU -> %d",
           send_update(&fb, 0, 300, fb.w, 200, WAVEFORM_MODE_DU,
                       UPDATE_MODE_PARTIAL));
    sleep_ms(300);

    /* 3) A2 for comparison */
    lr_log("fb-selftest: band partial A2 -> %d",
           send_update(&fb, 0, 300, fb.w, 200, WAVEFORM_MODE_A2,
                       UPDATE_MODE_PARTIAL));
    sleep_ms(300);

    /* 4) GL16 partial, the "clean but not flashing" choice */
    lr_log("fb-selftest: band partial GL16 -> %d",
           send_update(&fb, 0, 300, fb.w, 200, WAVEFORM_MODE_GL16,
                       UPDATE_MODE_PARTIAL));
    sleep_ms(300);

    /* 5) restore white */
    lr_canvas_fill(canvas, fb.w, fb.h, 255);
    lr_fb_blit(&fb, canvas, 0, 0, fb.w, fb.h);
    lr_log("fb-selftest: white full GC16 -> %d",
           send_update(&fb, 0, 0, fb.w, fb.h, WAVEFORM_MODE_GC16,
                       UPDATE_MODE_FULL));
    sleep_ms(500);

    free(canvas);
    lr_fb_close(&fb);
    return rc;
}
