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

struct mxcfb_update_data {
    struct mxcfb_rect update_region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    int32_t temp;
    uint32_t flags;
    int32_t dither_mode;
    int32_t quant_bit;
    struct mxcfb_alt_buffer_data alt_buffer_data;
};

#define MXCFB_SEND_UPDATE _IOW('F', 0x2E, struct mxcfb_update_data)
/* The real ABI takes a plain marker, not the big struct: FBInk uses the same
 * call to serialize refreshes on mxcfb devices. */
#define MXCFB_WAIT_FOR_UPDATE_COMPLETE _IOW('F', 0x2F, uint32_t)

#define WAVEFORM_MODE_DU 1
#define WAVEFORM_MODE_GC16 2
#define WAVEFORM_MODE_GL16 5
#define WAVEFORM_MODE_A2 4

/* TEMP_USE_AMBIENT: let the driver read the panel temperature instead of
 * pretending it is 0 °C, which makes waveform selection unpredictable. */
#define TEMP_USE_AMBIENT 0x1000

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
    ud.temp = TEMP_USE_AMBIENT;
    ud.flags = 0;
    ud.dither_mode = 0;
    ud.quant_bit = 0;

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
    uint32_t marker = fb->marker;

    if (marker == 0) {
        return -1;
    }
    return ioctl(fb->fd, MXCFB_WAIT_FOR_UPDATE_COMPLETE, &marker) == 0 ? 0 : -1;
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

    /* Always UPDATE_MODE_FULL, even on a page turn. PARTIAL lets the driver
     * skip pixels it believes are unchanged, and the framebuffer may have
     * been written by the Kindle UI since the last update: those pixels then
     * keep the other image (status bar, store page) on screen forever. FULL
     * with the DU waveform still does not flash. */
    if (send_update(fb, x, y, w, h, full ? WAVEFORM_MODE_GC16
                                        : WAVEFORM_MODE_DU,
                    UPDATE_MODE_FULL) != 0) {
        /* Some kernels refuse a full-region update with a fast waveform.
         * Falling back keeps page turns working; the caller blits the whole
         * canvas either way, so the risk is a stale pixel, not a stale page. */
        if (send_update(fb, x, y, w, h, full ? WAVEFORM_MODE_GC16
                                             : WAVEFORM_MODE_DU,
                        UPDATE_MODE_PARTIAL) != 0) {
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
