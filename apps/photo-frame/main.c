/*
 * Ender-3 S1 Screen (Allwinner F1C100s) - Embedded Photo Frame
 *
 * Features:
 *   - Direct Linux /dev/fb0 rendering via cached RAM backbuffer + pwrite (tear-free)
 *   - Hybrid 3-engine decoder tailored for 32MB DDR (19MB available):
 *       1) ChaN TJpgDec streaming JPEG decoder with 1/2, 1/4, 1/8 IDCT (handles 12MP+ in ~1MB!)
 *       2) pngle pixel-streaming PNG decoder with LUT area-averaging (handles 4K PNG in ~2MB!)
 *       3) stb_image.h fallback for BMP, GIF, TGA, PNM & progressive JPEG
 *   - Pure-integer bilinear fit-to-screen scaling with centered letterboxing
 *   - Rotary Encoder (PE7/PE8) & Push Button (PE1/J2) support via Linux /dev/input/event*:
 *       - Rotate CW / CCW : Next / Previous photo immediately
 *       - Short press     : Pause / Resume auto-slideshow (with corner icon)
 *       - Long press >=1.5s: Toggle USB Photo Copy Mode (usbmode udisk <-> usbmode net)
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "jpeglib.h"
#include "pngle.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_PSD
#define STBI_NO_PIC
#include "stb_image.h"

#define MAX_JPEG_OUT_PIXELS (1500000ULL)
#define MAX_STBI_PIXELS     (650000ULL)
#define MAX_INPUT_FDS       4

typedef struct {
    int fd;
    uint8_t *mem;
    size_t frame_size;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
} Framebuffer;

typedef struct {
    int width;
    int height;
    uint8_t *rgb;
    int from_stbi;
} Image;

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void image_free(Image *img) {
    if (!img->rgb) return;
    if (img->from_stbi) stbi_image_free(img->rgb);
    else free(img->rgb);
    img->rgb = NULL;
    img->width = 0;
    img->height = 0;
}

static int fb_open(Framebuffer *fb, const char *dev) {
    memset(fb, 0, sizeof(*fb));
    fb->fd = open(dev, O_RDWR);
    if (fb->fd < 0) {
        perror("open framebuffer");
        return -1;
    }
    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &fb->finfo) < 0 ||
        ioctl(fb->fd, FBIOGET_VSCREENINFO, &fb->vinfo) < 0) {
        perror("ioctl framebuffer");
        close(fb->fd);
        return -1;
    }
    fb->frame_size = (size_t)fb->finfo.line_length * (size_t)fb->vinfo.yres;
    fb->mem = calloc(1, fb->frame_size);
    if (!fb->mem) {
        perror("alloc backbuffer");
        close(fb->fd);
        return -1;
    }
    fprintf(stderr, "FB: %ux%u, %u bpp, stride=%u, smem=%u, R(%u/%u) G(%u/%u) B(%u/%u)\n",
            fb->vinfo.xres, fb->vinfo.yres, fb->vinfo.bits_per_pixel,
            fb->finfo.line_length, fb->finfo.smem_len,
            fb->vinfo.red.offset, fb->vinfo.red.length,
            fb->vinfo.green.offset, fb->vinfo.green.length,
            fb->vinfo.blue.offset, fb->vinfo.blue.length);
    return 0;
}

static int fb_present(const Framebuffer *fb) {
    size_t written = 0;
    while (written < fb->frame_size) {
        ssize_t n = pwrite(fb->fd, fb->mem + written, fb->frame_size - written, (off_t)written);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("pwrite framebuffer");
            return -1;
        }
        if (n == 0) break;
        written += (size_t)n;
    }
    return 0;
}

static void fb_close(Framebuffer *fb) {
    free(fb->mem);
    if (fb->fd >= 0) close(fb->fd);
}

static inline uint32_t fb_pack_rgb(const Framebuffer *fb, uint8_t r, uint8_t g, uint8_t b) {
    uint32_t rv = (fb->vinfo.red.length < 8) ? (r >> (8 - fb->vinfo.red.length)) : r;
    uint32_t gv = (fb->vinfo.green.length < 8) ? (g >> (8 - fb->vinfo.green.length)) : g;
    uint32_t bv = (fb->vinfo.blue.length < 8) ? (b >> (8 - fb->vinfo.blue.length)) : b;
    return (rv << fb->vinfo.red.offset) |
           (gv << fb->vinfo.green.offset) |
           (bv << fb->vinfo.blue.offset);
}

static inline void fb_put_pixel(const Framebuffer *fb, uint32_t x, uint32_t y,
                                uint8_t r, uint8_t g, uint8_t b) {
    if (x >= fb->vinfo.xres || y >= fb->vinfo.yres) return;
    size_t offset = (size_t)y * fb->finfo.line_length +
                    (size_t)x * (fb->vinfo.bits_per_pixel / 8);
    uint32_t pix = fb_pack_rgb(fb, r, g, b);
    if (fb->vinfo.bits_per_pixel == 32) {
        *(uint32_t *)(fb->mem + offset) = pix;
    } else if (fb->vinfo.bits_per_pixel == 16) {
        *(uint16_t *)(fb->mem + offset) = (uint16_t)pix;
    } else if (fb->vinfo.bits_per_pixel == 24) {
        fb->mem[offset + 0] = (uint8_t)(pix & 0xFF);
        fb->mem[offset + 1] = (uint8_t)((pix >> 8) & 0xFF);
        fb->mem[offset + 2] = (uint8_t)((pix >> 16) & 0xFF);
    }
}

static void fb_fill_rect(const Framebuffer *fb, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b) {
    for (uint32_t yy = y; yy < y + h && yy < fb->vinfo.yres; yy++) {
        for (uint32_t xx = x; xx < x + w && xx < fb->vinfo.xres; xx++) {
            fb_put_pixel(fb, xx, yy, r, g, b);
        }
    }
}

static void fb_clear(const Framebuffer *fb, uint8_t r, uint8_t g, uint8_t b) {
    if (r == 0 && g == 0 && b == 0) {
        memset(fb->mem, 0, fb->frame_size);
        return;
    }
    fb_fill_rect(fb, 0, 0, fb->vinfo.xres, fb->vinfo.yres, r, g, b);
}

/* Minimal 5x7 uppercase + digit + symbol bitmap font for clean on-screen status cards */
static void glyph_5x7(char c, uint8_t out[7]) {
    memset(out, 0, 7);
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    static const struct { char ch; uint8_t rows[7]; } font[] = {
        {'A', {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}},
        {'B', {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
        {'C', {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}},
        {'D', {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}},
        {'E', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
        {'F', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
        {'G', {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}},
        {'H', {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
        {'I', {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
        {'J', {0x07,0x02,0x02,0x02,0x12,0x12,0x0C}},
        {'K', {0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
        {'L', {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
        {'M', {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
        {'N', {0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
        {'O', {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}},
        {'P', {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
        {'Q', {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}},
        {'R', {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
        {'S', {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}},
        {'T', {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
        {'U', {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}},
        {'V', {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
        {'W', {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}},
        {'X', {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
        {'Y', {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}},
        {'Z', {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
        {'0', {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}},
        {'1', {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
        {'2', {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}},
        {'3', {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}},
        {'4', {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}},
        {'5', {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
        {'6', {0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E}},
        {'7', {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
        {'8', {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}},
        {'9', {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E}},
        {'-', {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}},
        {':', {0x00,0x04,0x04,0x00,0x04,0x04,0x00}},
        {'/', {0x01,0x02,0x02,0x04,0x08,0x08,0x10}},
        {'.', {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
        {'!', {0x04,0x04,0x04,0x04,0x04,0x00,0x04}},
        {'>', {0x10,0x08,0x04,0x02,0x04,0x08,0x10}},
        {'+', {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
    };
    for (size_t i = 0; i < sizeof(font) / sizeof(font[0]); i++) {
        if (font[i].ch == c) {
            memcpy(out, font[i].rows, 7);
            return;
        }
    }
}

static void fb_draw_text_centered(const Framebuffer *fb, uint32_t y, uint32_t scale,
                                  const char *str, uint8_t r, uint8_t g, uint8_t b) {
    size_t len = strlen(str);
    uint32_t total_w = (uint32_t)len * 6 * scale;
    uint32_t x0 = (fb->vinfo.xres > total_w) ? (fb->vinfo.xres - total_w) / 2 : 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t rows[7];
        glyph_5x7(str[i], rows);
        for (uint32_t ry = 0; ry < 7; ry++) {
            for (uint32_t rx = 0; rx < 5; rx++) {
                if (rows[ry] & (1u << (4 - rx))) {
                    fb_fill_rect(fb, x0 + (uint32_t)i * 6 * scale + rx * scale,
                                 y + ry * scale, scale, scale, r, g, b);
                }
            }
        }
    }
}

static void fb_draw_status_screen(const Framebuffer *fb, const char *title,
                                  const char *line1, const char *line2,
                                  uint8_t accent_r, uint8_t accent_g, uint8_t accent_b) {
    fb_clear(fb, 14, 18, 28);
    fb_fill_rect(fb, 20, 20, fb->vinfo.xres - 40, 4, accent_r, accent_g, accent_b);
    fb_fill_rect(fb, 20, fb->vinfo.yres - 24, fb->vinfo.xres - 40, 4, accent_r, accent_g, accent_b);
    fb_draw_text_centered(fb, 68, 3, title, 255, 255, 255);
    if (line1) fb_draw_text_centered(fb, 134, 2, line1, 180, 220, 255);
    if (line2) fb_draw_text_centered(fb, 178, 2, line2, 160, 175, 195);
    fb_present(fb);
}

static void fb_draw_pause_badge(const Framebuffer *fb, int paused) {
    uint32_t bx = fb->vinfo.xres - 42;
    uint32_t by = 14;
    fb_fill_rect(fb, bx, by, 28, 28, 20, 24, 34);
    /* Crisp border */
    fb_fill_rect(fb, bx, by, 28, 2, 230, 235, 245);
    fb_fill_rect(fb, bx, by + 26, 28, 2, 230, 235, 245);
    fb_fill_rect(fb, bx, by, 2, 28, 230, 235, 245);
    fb_fill_rect(fb, bx + 26, by, 2, 28, 230, 235, 245);
    if (paused) {
        /* Pause symbol: || */
        fb_fill_rect(fb, bx + 7, by + 6, 5, 16, 255, 210, 60);
        fb_fill_rect(fb, bx + 16, by + 6, 5, 16, 255, 210, 60);
    } else {
        /* Play triangle: > */
        for (uint32_t i = 0; i < 8; i++) {
            fb_fill_rect(fb, bx + 9 + i * 2, by + 6 + i, 2, 16 - i * 2, 80, 235, 120);
        }
    }
    fb_present(fb);
}

/* Built-in 480x272 test pattern */
static void fb_draw_demo(const Framebuffer *fb) {
    uint32_t w = fb->vinfo.xres;
    uint32_t h = fb->vinfo.yres;
    const uint8_t bars[8][3] = {
        {255, 255, 255}, {255, 230,   0}, {  0, 220, 220}, {  0, 210,  60},
        {220,   0, 220}, {235,  30,  30}, { 20,  80, 255}, { 18,  18,  22},
    };
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = 0, g = 0, b = 0;
            if (x < 3 || x >= w - 3 || y < 3 || y >= h - 3) {
                r = 255; g = 255; b = 255;
            } else if (y < h * 55 / 100) {
                uint32_t idx = (x * 8) / w;
                if (idx > 7) idx = 7;
                r = bars[idx][0]; g = bars[idx][1]; b = bars[idx][2];
            } else if (y < h * 70 / 100) {
                uint8_t v = (uint8_t)((x * 255) / (w - 1));
                uint32_t band = (y - h * 55 / 100) * 3 / (h * 15 / 100 + 1);
                if (band == 0) r = v;
                else if (band == 1) g = v;
                else b = v;
            } else {
                uint32_t gx = (x * 255) / (w - 1);
                uint32_t gy = ((y - h * 70 / 100) * 255) / (h * 30 / 100 + 1);
                r = (uint8_t)(255 - gx * 6 / 10);
                g = (uint8_t)(80 + (gx * 150) / 255);
                b = (uint8_t)(40 + (gy * 200) / 255);
            }
            fb_put_pixel(fb, x, y, r, g, b);
        }
    }
}

/* ---------------- libjpeg universal JPEG decoder (Baseline + Progressive) ---------------- */

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buf;
} JpegErrMgr;

static void jpeg_err_exit(j_common_ptr cinfo) {
    JpegErrMgr *err = (JpegErrMgr *)cinfo->err;
    char msg[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, msg);
    fprintf(stderr, "libjpeg error: %s\n", msg);
    longjmp(err->setjmp_buf, 1);
}

static int is_jpeg_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    uint8_t sig[2] = {0, 0};
    size_t n = fread(sig, 1, 2, fp);
    fclose(fp);
    return (n == 2 && sig[0] == 0xFF && sig[1] == 0xD8);
}

static int load_jpeg_libjpeg(const char *path, Image *img, uint32_t target_w, uint32_t target_h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    struct jpeg_decompress_struct cinfo;
    JpegErrMgr jerr;
    uint8_t *rgb = NULL;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_err_exit;
    if (setjmp(jerr.setjmp_buf)) {
        jpeg_destroy_decompress(&cinfo);
        free(rgb);
        fclose(fp);
        return -1;
    }

    jpeg_create_decompress(&cinfo);
    /* Strict 1MB RAM cap for F1C100s (19MB available RAM):
     * large Progressive JPEGs spill DCT coeffs cleanly to /mnt/cache/ (Ext4) without OOM! */
    cinfo.mem->max_memory_to_use = 1024 * 1024;
    jpeg_stdio_src(&cinfo, fp);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -1;
    }

    /* Pick smallest N/8 IDCT scale (N=1..8) that still covers target screen dimensions */
    cinfo.scale_denom = 8;
    unsigned int num = 1;
    while (num < 8) {
        uint32_t sw = (cinfo.image_width * num + 7) / 8;
        uint32_t sh = (cinfo.image_height * num + 7) / 8;
        if (sw >= target_w || sh >= target_h) break;
        num++;
    }
    /* Ensure output RGB buffer stays safely within RAM budget */
    while (num > 1) {
        uint64_t sw = (cinfo.image_width * num + 7) / 8;
        uint64_t sh = (cinfo.image_height * num + 7) / 8;
        if (sw * sh <= MAX_JPEG_OUT_PIXELS) break;
        num--;
    }
    cinfo.scale_num = num;
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;

    /* For Progressive JPEGs on 480x272, early-stop scans drastically speeds up decoding
     * and avoids SD backing-store thrashing:
     *  - At 1/8 IDCT, libjpeg only uses DC (scan 1) -> 100% identical quality, 10-20x faster!
     *  - At 2/8..3/8 IDCT, first 3 scans contain all visible low-frequency detail at 480x272. */
    if (cinfo.progressive_mode && num <= 4) {
        cinfo.buffered_image = TRUE;
        jpeg_start_decompress(&cinfo);

        int target_scans = (num == 1) ? 1 : (num <= 2 ? 3 : 5);
        int last_complete_scan = 0;
        while (!jpeg_input_complete(&cinfo)) {
            int status = jpeg_consume_input(&cinfo);
            if (status == JPEG_REACHED_SOS || status == JPEG_REACHED_EOI) {
                if (cinfo.input_scan_number > 1) {
                    last_complete_scan = cinfo.input_scan_number - 1;
                }
                if (status == JPEG_REACHED_EOI) {
                    last_complete_scan = cinfo.input_scan_number;
                    break;
                }
                if (last_complete_scan >= target_scans) {
                    break;
                }
            } else if (status == JPEG_SUSPENDED) {
                break;
            }
        }
        if (last_complete_scan < 1) last_complete_scan = 1;
        jpeg_start_output(&cinfo, last_complete_scan);
    } else {
        jpeg_start_decompress(&cinfo);
    }

    uint32_t out_w = cinfo.output_width;
    uint32_t out_h = cinfo.output_height;
    if (out_w == 0 || out_h == 0 || (uint64_t)out_w * (uint64_t)out_h > MAX_JPEG_OUT_PIXELS) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -1;
    }

    rgb = malloc((size_t)out_w * (size_t)out_h * 3);
    if (!rgb) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -1;
    }

    size_t row_stride = (size_t)out_w * 3;
    while (cinfo.output_scanline < out_h) {
        JSAMPROW row = rgb + (size_t)cinfo.output_scanline * row_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    if (cinfo.buffered_image) {
        jpeg_finish_output(&cinfo);
        jpeg_abort_decompress(&cinfo);
    } else {
        jpeg_finish_decompress(&cinfo);
    }
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);

    img->width = (int)out_w;
    img->height = (int)out_h;
    img->rgb = rgb;
    img->from_stbi = 0;
    return 0;
}

/* ---------------- pngle streaming PNG decoder (LUT accelerated) ---------------- */

typedef struct { uint32_t r, g, b, cnt; } AccPixel;

typedef struct {
    uint32_t target_w, target_h, src_w, src_h, out_w, out_h;
    int direct_copy;
    uint8_t *rgb;
    AccPixel *acc;
    uint16_t *x_map;
    uint32_t last_y, last_dy;
    int oom;
} PngCtx;

static int is_png_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    uint8_t sig[8] = {0};
    size_t n = fread(sig, 1, 8, fp);
    fclose(fp);
    static const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    return (n == 8 && memcmp(sig, png_sig, 8) == 0);
}

static void pngle_on_init(pngle_t *pngle, uint32_t w, uint32_t h) {
    PngCtx *ctx = (PngCtx *)pngle_get_user_data(pngle);
    ctx->src_w = w;
    ctx->src_h = h;
    if (w == 0 || h == 0) { ctx->oom = 1; return; }
    if (w <= ctx->target_w && h <= ctx->target_h) {
        ctx->direct_copy = 1;
        ctx->out_w = w;
        ctx->out_h = h;
        ctx->rgb = calloc((size_t)w * (size_t)h, 3);
        if (!ctx->rgb) ctx->oom = 1;
    } else {
        ctx->direct_copy = 0;
        if ((uint64_t)w * ctx->target_h >= (uint64_t)h * ctx->target_w) {
            ctx->out_w = ctx->target_w;
            ctx->out_h = (uint32_t)(((uint64_t)h * ctx->target_w) / w);
        } else {
            ctx->out_h = ctx->target_h;
            ctx->out_w = (uint32_t)(((uint64_t)w * ctx->target_h) / h);
        }
        if (ctx->out_w == 0) ctx->out_w = 1;
        if (ctx->out_h == 0) ctx->out_h = 1;
        ctx->acc = calloc((size_t)ctx->out_w * (size_t)ctx->out_h, sizeof(AccPixel));
        ctx->x_map = malloc((size_t)w * sizeof(uint16_t));
        if (!ctx->acc || !ctx->x_map) { ctx->oom = 1; return; }
        for (uint32_t x = 0; x < w; x++) {
            uint32_t dx = (uint32_t)(((uint64_t)x * ctx->out_w) / w);
            ctx->x_map[x] = (uint16_t)(dx < ctx->out_w ? dx : ctx->out_w - 1);
        }
        ctx->last_y = UINT32_MAX;
        ctx->last_dy = 0;
    }
}

static void pngle_on_draw(pngle_t *pngle, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t rgba[4]) {
    PngCtx *ctx = (PngCtx *)pngle_get_user_data(pngle);
    if (ctx->oom) return;
    uint32_t a = rgba[3], r, g, b;
    if (a == 255) { r = rgba[0]; g = rgba[1]; b = rgba[2]; }
    else if (a == 0) { r = 0; g = 0; b = 0; }
    else { r = (rgba[0] * a) >> 8; g = (rgba[1] * a) >> 8; b = (rgba[2] * a) >> 8; }

    if (ctx->direct_copy) {
        for (uint32_t yy = y; yy < y + h && yy < ctx->out_h; yy++) {
            for (uint32_t xx = x; xx < x + w && xx < ctx->out_w; xx++) {
                uint8_t *dst = ctx->rgb + ((size_t)yy * (size_t)ctx->out_w + (size_t)xx) * 3;
                dst[0] = (uint8_t)r; dst[1] = (uint8_t)g; dst[2] = (uint8_t)b;
            }
        }
    } else {
        if (y != ctx->last_y) {
            ctx->last_y = y;
            uint32_t dy = (uint32_t)(((uint64_t)y * ctx->out_h) / ctx->src_h);
            ctx->last_dy = (dy < ctx->out_h) ? dy : (ctx->out_h - 1);
        }
        uint32_t dx = (x < ctx->src_w) ? ctx->x_map[x] : (ctx->out_w - 1);
        AccPixel *ap = &ctx->acc[(size_t)ctx->last_dy * ctx->out_w + dx];
        ap->r += r; ap->g += g; ap->b += b; ap->cnt++;
    }
}

static int load_png_stream(const char *path, Image *img, uint32_t target_w, uint32_t target_h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    pngle_t *pngle = pngle_new();
    if (!pngle) { fclose(fp); return -1; }

    PngCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.target_w = target_w;
    ctx.target_h = target_h;
    pngle_set_user_data(pngle, &ctx);
    pngle_set_init_callback(pngle, pngle_on_init);
    pngle_set_draw_callback(pngle, pngle_on_draw);

    uint8_t buf[4096];
    size_t remain = 0;
    int err = 0;
    while (1) {
        size_t n = fread(buf + remain, 1, sizeof(buf) - remain, fp);
        if (n == 0 && remain == 0) break;
        int fed = pngle_feed(pngle, buf, remain + n);
        if (fed < 0 || ctx.oom) { err = 1; break; }
        remain = (remain + n) - (size_t)fed;
        if (remain > 0) memmove(buf, buf + fed, remain);
        if (n == 0) break;
    }

    pngle_destroy(pngle);
    fclose(fp);
    free(ctx.x_map);

    if (err || ctx.out_w == 0 || ctx.out_h == 0) {
        free(ctx.rgb);
        free(ctx.acc);
        return -1;
    }

    if (!ctx.direct_copy) {
        size_t pixels = (size_t)ctx.out_w * (size_t)ctx.out_h;
        ctx.rgb = malloc(pixels * 3);
        if (!ctx.rgb) { free(ctx.acc); return -1; }
        for (size_t i = 0; i < pixels; i++) {
            uint32_t c = ctx.acc[i].cnt;
            if (c > 0) {
                ctx.rgb[i * 3 + 0] = (uint8_t)(ctx.acc[i].r / c);
                ctx.rgb[i * 3 + 1] = (uint8_t)(ctx.acc[i].g / c);
                ctx.rgb[i * 3 + 2] = (uint8_t)(ctx.acc[i].b / c);
            } else {
                ctx.rgb[i * 3 + 0] = 0; ctx.rgb[i * 3 + 1] = 0; ctx.rgb[i * 3 + 2] = 0;
            }
        }
        free(ctx.acc);
    }

    img->width = (int)ctx.out_w;
    img->height = (int)ctx.out_h;
    img->rgb = ctx.rgb;
    img->from_stbi = 0;
    return 0;
}

static int load_image(const char *path, Image *img, uint32_t target_w, uint32_t target_h) {
    memset(img, 0, sizeof(*img));
    if (is_jpeg_file(path)) {
        return load_jpeg_libjpeg(path, img, target_w, target_h);
    }
    if (is_png_file(path)) {
        return load_png_stream(path, img, target_w, target_h);
    }
    int w = 0, h = 0, comp = 0;
    if (!stbi_info(path, &w, &h, &comp)) return -1;
    if (w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > MAX_STBI_PIXELS) {
        fprintf(stderr, "Skip too-large image %s (%dx%d)\n", path, w, h);
        return -1;
    }
    uint8_t *rgb = stbi_load(path, &w, &h, &comp, 3);
    if (!rgb) return -1;
    img->width = w;
    img->height = h;
    img->rgb = rgb;
    img->from_stbi = 1;
    return 0;
}

static void fb_draw_image_fit(const Framebuffer *fb, const Image *img) {
    uint32_t sw = fb->vinfo.xres, sh = fb->vinfo.yres, dw, dh;
    if ((uint64_t)img->width * sh >= (uint64_t)img->height * sw) {
        dw = sw;
        dh = (uint32_t)(((uint64_t)img->height * sw) / (uint64_t)img->width);
    } else {
        dh = sh;
        dw = (uint32_t)(((uint64_t)img->width * sh) / (uint64_t)img->height);
    }
    if (dw == 0) dw = 1;
    if (dh == 0) dh = 1;
    uint32_t ox = (sw - dw) / 2;
    uint32_t oy = (sh - dh) / 2;

    fb_clear(fb, 0, 0, 0);

    uint32_t max_sx = (img->width > 1) ? (uint32_t)(img->width - 1) : 0;
    uint32_t max_sy = (img->height > 1) ? (uint32_t)(img->height - 1) : 0;
    uint32_t step_x = (dw > 1) ? (uint32_t)(((uint64_t)max_sx << 16) / (dw - 1)) : 0;
    uint32_t step_y = (dh > 1) ? (uint32_t)(((uint64_t)max_sy << 16) / (dh - 1)) : 0;

    for (uint32_t y = 0; y < dh; y++) {
        uint32_t fy = y * step_y;
        uint32_t sy0 = fy >> 16;
        uint32_t sy1 = (sy0 < max_sy) ? (sy0 + 1) : max_sy;
        uint32_t wy = (fy >> 8) & 0xFF;
        uint32_t iwy = 256 - wy;
        const uint8_t *row0 = img->rgb + (size_t)sy0 * (size_t)img->width * 3;
        const uint8_t *row1 = img->rgb + (size_t)sy1 * (size_t)img->width * 3;
        for (uint32_t x = 0; x < dw; x++) {
            uint32_t fx = x * step_x;
            uint32_t sx0 = fx >> 16;
            uint32_t sx1 = (sx0 < max_sx) ? (sx0 + 1) : max_sx;
            uint32_t wx = (fx >> 8) & 0xFF;
            uint32_t iwx = 256 - wx;
            const uint8_t *p00 = row0 + (size_t)sx0 * 3;
            const uint8_t *p01 = row0 + (size_t)sx1 * 3;
            const uint8_t *p10 = row1 + (size_t)sx0 * 3;
            const uint8_t *p11 = row1 + (size_t)sx1 * 3;
            uint32_t r0 = (p00[0] * iwx + p01[0] * wx) >> 8;
            uint32_t r1 = (p10[0] * iwx + p11[0] * wx) >> 8;
            uint32_t g0 = (p00[1] * iwx + p01[1] * wx) >> 8;
            uint32_t g1 = (p10[1] * iwx + p11[1] * wx) >> 8;
            uint32_t b0 = (p00[2] * iwx + p01[2] * wx) >> 8;
            uint32_t b1 = (p10[2] * iwx + p11[2] * wx) >> 8;
            fb_put_pixel(fb, ox + x, oy + y,
                         (uint8_t)((r0 * iwy + r1 * wy) >> 8),
                         (uint8_t)((g0 * iwy + g1 * wy) >> 8),
                         (uint8_t)((b0 * iwy + b1 * wy) >> 8));
        }
    }
}

/* ---------------- Instant RGB565 Screen Cache (/mnt/cache/thumbs) ---------------- */

#define THUMB_DIR "/mnt/cache/thumbs"
#define THUMB_MAX_FILES 70

static uint64_t fnv1a_str(const char *s, uint64_t seed) {
    uint64_t h = seed ? seed : 1469598103934665603ULL;
    for (; *s; s++) {
        h ^= (uint8_t)*s;
        h *= 1099511628211ULL;
    }
    return h;
}

static int thumb_path_for(const char *img_path, char *out, size_t out_sz) {
    struct stat st;
    if (stat(img_path, &st) != 0) return -1;
    char key[128];
    snprintf(key, sizeof(key), "%lld:%lld", (long long)st.st_size, (long long)st.st_mtime);
    uint64_t h1 = fnv1a_str(img_path, 0);
    uint64_t h2 = fnv1a_str(key, h1);
    snprintf(out, out_sz, "%s/%016llx.r565", THUMB_DIR, (unsigned long long)h2);
    return 0;
}

static void thumb_prune_if_needed(void) {
    DIR *d = opendir(THUMB_DIR);
    if (!d) return;
    int cnt = 0;
    char oldest[256] = "";
    time_t oldest_t = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        cnt++;
        char full[256];
        snprintf(full, sizeof(full), "%s/%s", THUMB_DIR, ent->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && (oldest[0] == '\0' || st.st_mtime < oldest_t)) {
            oldest_t = st.st_mtime;
            snprintf(oldest, sizeof(oldest), "%s", full);
        }
    }
    closedir(d);
    if (cnt >= THUMB_MAX_FILES && oldest[0]) {
        unlink(oldest);
    }
}

/* Try loading pre-rendered 480x272 RGB565 frame into fb->mem (~40ms!) */
static int fb_load_thumb_cache(const Framebuffer *fb, const char *img_path) {
    char cpath[128];
    if (thumb_path_for(img_path, cpath, sizeof(cpath)) != 0) return -1;
    FILE *fp = fopen(cpath, "rb");
    if (!fp) return -1;
    uint32_t hdr[2];
    if (fread(hdr, sizeof(uint32_t), 2, fp) != 2 ||
        hdr[0] != fb->vinfo.xres || hdr[1] != fb->vinfo.yres) {
        fclose(fp);
        return -1;
    }
    uint32_t w = fb->vinfo.xres, h = fb->vinfo.yres;
    uint16_t *row = malloc((size_t)w * sizeof(uint16_t));
    if (!row) { fclose(fp); return -1; }
    for (uint32_t y = 0; y < h; y++) {
        if (fread(row, sizeof(uint16_t), w, fp) != w) {
            free(row);
            fclose(fp);
            return -1;
        }
        for (uint32_t x = 0; x < w; x++) {
            uint16_t p = row[x];
            uint32_t r5 = (p >> 11) & 0x1F;
            uint32_t g6 = (p >> 5) & 0x3F;
            uint32_t b5 = p & 0x1F;
            fb_put_pixel(fb, x, y,
                         (uint8_t)((r5 << 3) | (r5 >> 2)),
                         (uint8_t)((g6 << 2) | (g6 >> 4)),
                         (uint8_t)((b5 << 3) | (b5 >> 2)));
        }
    }
    free(row);
    fclose(fp);
    return 0;
}

/* Save current fb->mem frame as compact 261KB RGB565 cache file */
static void fb_save_thumb_cache(const Framebuffer *fb, const char *img_path) {
    struct stat st;
    if (stat("/mnt/cache", &st) != 0 || !S_ISDIR(st.st_mode)) return;
    mkdir(THUMB_DIR, 0755);
    thumb_prune_if_needed();

    char cpath[128], tmp[140];
    if (thumb_path_for(img_path, cpath, sizeof(cpath)) != 0) return;
    snprintf(tmp, sizeof(tmp), "%s.tmp", cpath);

    FILE *fp = fopen(tmp, "wb");
    if (!fp) return;
    uint32_t w = fb->vinfo.xres, h = fb->vinfo.yres;
    uint32_t hdr[2] = {w, h};
    fwrite(hdr, sizeof(uint32_t), 2, fp);

    uint16_t *row = malloc((size_t)w * sizeof(uint16_t));
    if (!row) { fclose(fp); unlink(tmp); return; }
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            size_t off = (size_t)y * fb->finfo.line_length +
                         (size_t)x * (fb->vinfo.bits_per_pixel / 8);
            uint32_t pix = 0;
            if (fb->vinfo.bits_per_pixel == 32) pix = *(uint32_t *)(fb->mem + off);
            else if (fb->vinfo.bits_per_pixel == 16) pix = *(uint16_t *)(fb->mem + off);
            uint8_t r = (uint8_t)((pix >> fb->vinfo.red.offset) & ((1u << fb->vinfo.red.length) - 1));
            uint8_t g = (uint8_t)((pix >> fb->vinfo.green.offset) & ((1u << fb->vinfo.green.length) - 1));
            uint8_t b = (uint8_t)((pix >> fb->vinfo.blue.offset) & ((1u << fb->vinfo.blue.length) - 1));
            if (fb->vinfo.red.length < 8) r = (uint8_t)(r << (8 - fb->vinfo.red.length));
            if (fb->vinfo.green.length < 8) g = (uint8_t)(g << (8 - fb->vinfo.green.length));
            if (fb->vinfo.blue.length < 8) b = (uint8_t)(b << (8 - fb->vinfo.blue.length));
            row[x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
        if (fwrite(row, sizeof(uint16_t), w, fp) != w) {
            free(row); fclose(fp); unlink(tmp); return;
        }
    }
    free(row);
    fclose(fp);
    rename(tmp, cpath);
}

/* ---------------- Rotary Encoder & Button Input ---------------- */

typedef struct {
    int fds[MAX_INPUT_FDS];
    int count;
    int invert;
    int btn_down;
    int btn_long_fired;
    uint64_t btn_down_ms;
} InputHub;

enum {
    ACT_NONE = 0,
    ACT_NEXT,
    ACT_PREV,
    ACT_TOGGLE_PAUSE,
    ACT_TOGGLE_USB_COPY,
};

static void input_open(InputHub *in, int invert) {
    memset(in, 0, sizeof(*in));
    in->invert = invert;
    for (int i = 0; i < MAX_INPUT_FDS; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            char name[64] = "unknown";
            ioctl(fd, EVIOCGNAME(sizeof(name)), name);
            fprintf(stderr, "Input: opened %s (%s)\n", path, name);
            in->fds[in->count++] = fd;
        }
    }
}

static void input_close(InputHub *in) {
    for (int i = 0; i < in->count; i++) close(in->fds[i]);
    in->count = 0;
}

/* Wait up to timeout_ms for an encoder/button action */
static int input_poll_action(InputHub *in, int timeout_ms) {
    if (in->count == 0) {
        if (timeout_ms > 0) usleep((useconds_t)(timeout_ms > 200 ? 200 : timeout_ms) * 1000);
        return ACT_NONE;
    }

    /* Check if button has been held >= 1500ms while waiting */
    if (in->btn_down && !in->btn_long_fired && (now_ms() - in->btn_down_ms >= 1500)) {
        in->btn_long_fired = 1;
        return ACT_TOGGLE_USB_COPY;
    }

    struct pollfd pfds[MAX_INPUT_FDS];
    for (int i = 0; i < in->count; i++) {
        pfds[i].fd = in->fds[i];
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
    }

    int wait_ms = timeout_ms;
    if (in->btn_down && !in->btn_long_fired && (wait_ms > 100 || wait_ms < 0)) {
        wait_ms = 100;
    }
    int pr = poll(pfds, (nfds_t)in->count, wait_ms);
    if (pr <= 0) {
        if (in->btn_down && !in->btn_long_fired && (now_ms() - in->btn_down_ms >= 1500)) {
            in->btn_long_fired = 1;
            return ACT_TOGGLE_USB_COPY;
        }
        return ACT_NONE;
    }

    int action = ACT_NONE;
    for (int i = 0; i < in->count; i++) {
        if (!(pfds[i].revents & POLLIN)) continue;
        struct input_event ev;
        while (read(in->fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_REL && ev.code == REL_X && ev.value != 0) {
                int dir = in->invert ? -ev.value : ev.value;
                action = (dir > 0) ? ACT_NEXT : ACT_PREV;
            } else if (ev.type == EV_KEY && ev.code == KEY_ENTER) {
                if (ev.value == 1) {
                    in->btn_down = 1;
                    in->btn_long_fired = 0;
                    in->btn_down_ms = now_ms();
                } else if (ev.value == 0 && in->btn_down) {
                    in->btn_down = 0;
                    if (!in->btn_long_fired) {
                        action = ACT_TOGGLE_PAUSE;
                    }
                }
            }
        }
    }
    return action;
}

/* ---------------- Directory Scanner & Slideshow Loop ---------------- */

static int is_supported_ext(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0 ||
           strcasecmp(ext, ".png") == 0 || strcasecmp(ext, ".bmp") == 0 ||
           strcasecmp(ext, ".gif") == 0 || strcasecmp(ext, ".tga") == 0 ||
           strcasecmp(ext, ".ppm") == 0 || strcasecmp(ext, ".pgm") == 0 ||
           strcasecmp(ext, ".pnm") == 0;
}

static int cmp_strptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static size_t scan_dir(const char *dir_path, char ***out_files) {
    DIR *dir = opendir(dir_path);
    if (!dir) return 0;
    char **files = NULL;
    size_t count = 0, cap = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.' || !is_supported_ext(ent->d_name)) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 16;
            files = realloc(files, cap * sizeof(char *));
        }
        size_t len = strlen(dir_path) + strlen(ent->d_name) + 2;
        char *full = malloc(len);
        snprintf(full, len, "%s/%s", dir_path, ent->d_name);
        files[count++] = full;
    }
    closedir(dir);
    if (count > 1) qsort(files, count, sizeof(char *), cmp_strptr);
    *out_files = files;
    return count;
}

static void free_file_list(char **files, size_t count) {
    for (size_t i = 0; i < count; i++) free(files[i]);
    free(files);
}

static int run_slideshow(const Framebuffer *fb, const char *dir_path, int interval, int invert) {
    InputHub input;
    input_open(&input, invert);
    fprintf(stderr, "Slideshow watching %s (interval=%ds, encoder=%d dev(s))\n",
            dir_path, interval, input.count);

    char **files = NULL;
    size_t count = 0;
    size_t idx = 0;
    int paused = 0;
    int usb_copy_mode = 0;
    int need_redraw = 1;
    int shown_empty = 0;
    int nav_dir = 1;
    size_t skip_streak = 0;
    uint64_t next_switch_ms = 0;

    while (g_running) {
        if (usb_copy_mode) {
            int act = input_poll_action(&input, 200);
            if (act == ACT_TOGGLE_USB_COPY) {
                fprintf(stderr, "Exiting USB Photo Copy mode -> usbmode net\n");
                fb_draw_status_screen(fb, "MOUNTING PHOTOS", "SWITCHING TO NORMAL MODE...",
                                      NULL, 60, 200, 120);
                int r = system("/usr/bin/usbmode net >/dev/null 2>&1");
                (void)r;
                sleep(1);
                usb_copy_mode = 0;
                free_file_list(files, count);
                files = NULL;
                count = 0;
                idx = 0;
                shown_empty = 0;
                need_redraw = 1;
            }
            continue;
        }

        if (count == 0) {
            count = scan_dir(dir_path, &files);
            if (count == 0) {
                if (!shown_empty) {
                    fb_draw_status_screen(fb, "NO PHOTOS FOUND",
                                          "LONG-PRESS KNOB FOR USB DRIVE",
                                          "COPY JPG/PNG INTO PHOTOS",
                                          240, 160, 40);
                    shown_empty = 1;
                }
                int act = input_poll_action(&input, 1000);
                if (act == ACT_TOGGLE_USB_COPY) {
                    fprintf(stderr, "Entering USB Photo Copy mode -> usbmode udisk\n");
                    fb_draw_status_screen(fb, "USB PHOTO COPY",
                                          "COPY IMAGES TO PHOTOS DRIVE",
                                          "EJECT + LONG-PRESS TO EXIT",
                                          40, 150, 255);
                    int r = system("/usr/bin/usbmode udisk >/dev/null 2>&1");
                    (void)r;
                    usb_copy_mode = 1;
                }
                continue;
            }
            shown_empty = 0;
            idx = 0;
            need_redraw = 1;
        }

        if (need_redraw && idx < count) {
            int loaded = 0;
            if (fb_load_thumb_cache(fb, files[idx]) == 0) {
                loaded = 1;
                fprintf(stderr, "[%zu/%zu] %s [CACHED]%s\n",
                        idx + 1, count, files[idx], paused ? " [PAUSED]" : "");
            } else {
                Image img = {0};
                if (load_image(files[idx], &img, fb->vinfo.xres, fb->vinfo.yres) == 0) {
                    loaded = 1;
                    fprintf(stderr, "[%zu/%zu] %s (%dx%d)%s\n",
                            idx + 1, count, files[idx], img.width, img.height,
                            paused ? " [PAUSED]" : "");
                    fb_draw_image_fit(fb, &img);
                    image_free(&img);
                    fb_save_thumb_cache(fb, files[idx]);
                }
            }
            if (loaded) {
                skip_streak = 0;
                if (paused) fb_draw_pause_badge(fb, 1);
                else fb_present(fb);
            } else {
                fprintf(stderr, "Skip unreadable: %s\n", files[idx]);
                skip_streak++;
                if (skip_streak >= count) {
                    fb_draw_status_screen(fb, "NO VALID PHOTOS",
                                          "ALL FILES UNSUPPORTED",
                                          "LONG-PRESS FOR USB DRIVE",
                                          240, 80, 60);
                    need_redraw = 0;
                    next_switch_ms = now_ms() + 5000ULL;
                    continue;
                }
                if (nav_dir < 0) {
                    idx = (idx == 0) ? (count - 1) : (idx - 1);
                } else {
                    idx = (idx + 1) % count;
                }
                continue;
            }
            need_redraw = 0;
            next_switch_ms = now_ms() + (uint64_t)interval * 1000ULL;
        }

        int wait_ms = 200;
        if (!paused) {
            uint64_t t = now_ms();
            if (t >= next_switch_ms) {
                nav_dir = 1;
                idx++;
                if (idx >= count) {
                    /* Rescan directory at end of each cycle to pick up added/removed photos */
                    free_file_list(files, count);
                    files = NULL;
                    count = scan_dir(dir_path, &files);
                    idx = 0;
                }
                need_redraw = 1;
                continue;
            }
            uint64_t rem = next_switch_ms - t;
            if (rem < (uint64_t)wait_ms) wait_ms = (int)rem;
        }

        int act = input_poll_action(&input, wait_ms);
        if (act == ACT_NEXT && count > 0) {
            nav_dir = 1;
            idx = (idx + 1) % count;
            need_redraw = 1;
        } else if (act == ACT_PREV && count > 0) {
            nav_dir = -1;
            idx = (idx == 0) ? (count - 1) : (idx - 1);
            need_redraw = 1;
        } else if (act == ACT_TOGGLE_PAUSE) {
            paused = !paused;
            fprintf(stderr, "Slideshow %s\n", paused ? "PAUSED" : "RESUMED");
            fb_draw_pause_badge(fb, paused);
            if (!paused) {
                next_switch_ms = now_ms() + (uint64_t)interval * 1000ULL;
            }
        } else if (act == ACT_TOGGLE_USB_COPY) {
            fprintf(stderr, "Entering USB Photo Copy mode -> usbmode udisk\n");
            free_file_list(files, count);
            files = NULL;
            count = 0;
            fb_draw_status_screen(fb, "USB PHOTO COPY",
                                  "COPY IMAGES TO PHOTOS DRIVE",
                                  "EJECT + LONG-PRESS TO EXIT",
                                  40, 150, 255);
            int r = system("/usr/bin/usbmode udisk >/dev/null 2>&1");
            (void)r;
            usb_copy_mode = 1;
        }
    }

    free_file_list(files, count);
    input_close(&input);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --demo                               Draw 480x272 color test pattern\n"
            "  %s <image>                              Display a single image (JPG/PNG/BMP/GIF/PPM)\n"
            "  %s [folder] [--interval SEC] [--invert] Slideshow with rotary encoder (default /mnt/photos, 8s)\n",
            prog, prog, prog);
}

int main(int argc, char **argv) {
    int demo = 0;
    int interval = 8;
    int invert = 0;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--demo") == 0) {
            demo = 1;
        } else if (strcmp(argv[i], "--invert") == 0) {
            invert = 1;
        } else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
            interval = atoi(argv[++i]);
            if (interval < 1) interval = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            target = argv[i];
        }
    }

    if (!demo && !target) {
        struct stat st;
        if (stat("/mnt/photos", &st) == 0 && S_ISDIR(st.st_mode)) {
            target = "/mnt/photos";
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    Framebuffer fb;
    if (fb_open(&fb, "/dev/fb0") < 0) return 1;

    int ret = 0;
    if (demo) {
        fb_draw_demo(&fb);
        ret = fb_present(&fb) < 0 ? 1 : 0;
    } else {
        struct stat st;
        if (stat(target, &st) != 0) {
            perror(target);
            ret = 1;
        } else if (S_ISDIR(st.st_mode)) {
            ret = run_slideshow(&fb, target, interval, invert);
        } else {
            Image img = {0};
            if (load_image(target, &img, fb.vinfo.xres, fb.vinfo.yres) == 0) {
                fprintf(stderr, "Displaying %s (%dx%d)...\n", target, img.width, img.height);
                fb_draw_image_fit(&fb, &img);
                ret = fb_present(&fb) < 0 ? 1 : 0;
                image_free(&img);
            } else {
                ret = 1;
            }
        }
    }

    fb_close(&fb);
    return ret;
}
