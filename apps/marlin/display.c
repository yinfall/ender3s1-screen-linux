// Portrait 272x480 framebuffer backend for Ender-3 S1 F1C100s (physical 480x272 /dev/fb0).
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "lvgl.h"

enum { FB_W = 480, FB_H = 272, UI_W = 272, UI_H = 480 };

typedef struct {
    int fd;
    uint32_t *backbuf;
    size_t frame_size;
    uint32_t stride_px;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
} FbDev;

static FbDev g_fb;
static int g_flip = 0;
static int32_t g_dirty_y1 = FB_H;
static int32_t g_dirty_y2 = -1;

int display_get_flip(void) { return g_flip; }

void display_set_flip(int flip) {
    g_flip = flip ? 1 : 0;
    lv_obj_t *scr = lv_screen_active();
    if (scr) lv_obj_invalidate(scr);
}

static int fb_init(FbDev *fb, const char *dev) {
    memset(fb, 0, sizeof(*fb));
    fb->fd = open(dev, O_RDWR);
    if (fb->fd < 0) { perror("open /dev/fb0"); return -1; }
    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &fb->finfo) < 0 ||
        ioctl(fb->fd, FBIOGET_VSCREENINFO, &fb->vinfo) < 0) {
        perror("ioctl /dev/fb0");
        close(fb->fd);
        return -1;
    }
    if (fb->vinfo.xres != FB_W || fb->vinfo.yres != FB_H ||
        fb->vinfo.bits_per_pixel != 32 || fb->finfo.line_length < FB_W * 4) {
        close(fb->fd);
        return -1;
    }
    fb->stride_px = fb->finfo.line_length / 4;
    fb->frame_size = (size_t)fb->finfo.line_length * (size_t)fb->vinfo.yres;
    fb->backbuf = calloc(1, fb->frame_size);
    if (!fb->backbuf) { close(fb->fd); return -1; }
    fprintf(stderr, "FB: %ux%u %ubpp stride=%u -> Portrait %dx%d\n",
            fb->vinfo.xres, fb->vinfo.yres, fb->vinfo.bits_per_pixel,
            fb->finfo.line_length, UI_W, UI_H);
    return 0;
}

static void fb_present_rows(FbDev *fb, int32_t y1, int32_t y2) {
    if (y1 < 0) y1 = 0;
    if (y2 >= FB_H) y2 = FB_H - 1;
    if (y2 < y1) return;
    size_t off = (size_t)y1 * (size_t)fb->finfo.line_length;
    size_t len = (size_t)(y2 - y1 + 1) * (size_t)fb->finfo.line_length;
    if (off + len > fb->frame_size) len = fb->frame_size - off;
    const uint8_t *src = (const uint8_t *)fb->backbuf + off;
    size_t written = 0;
    while (written < len) {
        ssize_t n = pwrite(fb->fd, src + written, len - written, (off_t)(off + written));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        written += (size_t)n;
    }
}

// Physical panel is 480x272 landscape with knob on the right (fb_x = 479).
// Mounted vertically (knob at bottom): portrait (px, py) maps to fb_x = py, fb_y = 271 - px.
// Flipped 180 deg (knob at top): portrait (px, py) maps to fb_x = 479 - py, fb_y = px.
static void lv_fb_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    int32_t x1 = area->x1 < 0 ? 0 : area->x1;
    int32_t y1 = area->y1 < 0 ? 0 : area->y1;
    int32_t x2 = area->x2 >= UI_W ? (UI_W - 1) : area->x2;
    int32_t y2 = area->y2 >= UI_H ? (UI_H - 1) : area->y2;
    int32_t w = area->x2 - area->x1 + 1;
    uint32_t stride = g_fb.stride_px;

    if (x2 >= x1 && y2 >= y1) {
        const uint32_t *src = (const uint32_t *)px_map;
        int32_t fb_y1, fb_y2;
        if (!g_flip) {
            fb_y1 = (FB_H - 1) - x2;
            fb_y2 = (FB_H - 1) - x1;
            for (int32_t py = y1; py <= y2; ++py) {
                const uint32_t *srow = src + (size_t)(py - area->y1) * (size_t)w + (size_t)(x1 - area->x1);
                for (int32_t px = x1; px <= x2; ++px) {
                    int32_t fb_x = py;
                    int32_t fb_y = (FB_H - 1) - px;
                    g_fb.backbuf[(size_t)fb_y * stride + (size_t)fb_x] = *srow++;
                }
            }
        } else {
            fb_y1 = x1;
            fb_y2 = x2;
            for (int32_t py = y1; py <= y2; ++py) {
                const uint32_t *srow = src + (size_t)(py - area->y1) * (size_t)w + (size_t)(x1 - area->x1);
                for (int32_t px = x1; px <= x2; ++px) {
                    int32_t fb_x = (FB_W - 1) - py;
                    int32_t fb_y = px;
                    g_fb.backbuf[(size_t)fb_y * stride + (size_t)fb_x] = *srow++;
                }
            }
        }
        if (fb_y1 < g_dirty_y1) g_dirty_y1 = fb_y1;
        if (fb_y2 > g_dirty_y2) g_dirty_y2 = fb_y2;
    }

    if (lv_display_flush_is_last(disp)) {
        if (g_dirty_y2 >= g_dirty_y1) {
            fb_present_rows(&g_fb, g_dirty_y1, g_dirty_y2);
            g_dirty_y1 = FB_H;
            g_dirty_y2 = -1;
        }
    }
    lv_display_flush_ready(disp);
}

int display_init(void) {
    if (fb_init(&g_fb, "/dev/fb0") < 0) return -1;
    lv_init();
    lv_display_t *disp = lv_display_create(UI_W, UI_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    static uint8_t lv_buf[UI_W * 48 * 4]; // 52 KB partial draw buffer
    lv_display_set_buffers(disp, lv_buf, NULL, sizeof(lv_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, lv_fb_flush_cb);
    return 0;
}
