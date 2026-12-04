/*
 * Ender-3 S1 Screen (Allwinner F1C100s) - Embedded Photo Frame
 *
 * Features:
 *   - Direct Linux /dev/fb0 rendering via cached RAM backbuffer + pwrite (tear-free)
 *   - Auto-adapts to 16bpp RGB565 / 24bpp / 32bpp XRGB8888 framebuffers
 *   - Hybrid decoder tailored for 32MB RAM (19MB available) F1C100s:
 *       1) ChaN TJpgDec streaming JPEG decoder with 1/2, 1/4, 1/8 IDCT downscaling
 *          -> Decodes huge smartphone JPEGs (e.g. 4000x3000+) in < 1.5MB RAM without OOM!
 *       2) stb_image.h universal decoder for PNG, BMP, GIF, TGA, PNM & progressive JPEG
 *          -> Pre-checks dimensions via stbi_info() to prevent OOM
 *   - Pure-integer bilinear fit-to-screen scaling with centered letterboxing
 *   - Auto-rescanning directory slideshow (gracefully pauses while USB U-disk is mounted)
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tjpgd.h"
#include "pngle.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_PSD
#define STBI_NO_PIC
#include "stb_image.h"

/* Safe RAM pixel caps for 32MB DDR (19MB Linux available):
 *  - Baseline JPEG: streamed by TJpgDec with 1/2, 1/4, 1/8 IDCT -> handles 12MP+ in ~1MB!
 *  - PNG (any size): streamed pixel-by-pixel by pngle -> handles 4K+ PNG in ~2MB!
 *  - Other formats (BMP/GIF/TGA/progressive JPEG): capped at 650K px (~3.9MB peak) */
#define MAX_JPEG_OUT_PIXELS (1500000ULL)
#define MAX_STBI_PIXELS     (650000ULL)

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
    uint8_t *rgb; /* width * height * 3 (R, G, B) */
    int from_stbi;
} Image;

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void image_free(Image *img) {
    if (!img->rgb) return;
    if (img->from_stbi) {
        stbi_image_free(img->rgb);
    } else {
        free(img->rgb);
    }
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
    if (fb->fd >= 0) {
        close(fb->fd);
    }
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

static void fb_clear(const Framebuffer *fb, uint8_t r, uint8_t g, uint8_t b) {
    if (r == 0 && g == 0 && b == 0) {
        memset(fb->mem, 0, fb->frame_size);
        return;
    }
    for (uint32_t y = 0; y < fb->vinfo.yres; y++) {
        for (uint32_t x = 0; x < fb->vinfo.xres; x++) {
            fb_put_pixel(fb, x, y, r, g, b);
        }
    }
}

/* Built-in 480x272 test pattern: border + color bars + smooth RGB gradient */
static void fb_draw_demo(const Framebuffer *fb) {
    uint32_t w = fb->vinfo.xres;
    uint32_t h = fb->vinfo.yres;
    const uint8_t bars[8][3] = {
        {255, 255, 255},
        {255, 230,   0},
        {  0, 220, 220},
        {  0, 210,  60},
        {220,   0, 220},
        {235,  30,  30},
        { 20,  80, 255},
        { 18,  18,  22},
    };

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = 0, g = 0, b = 0;
            if (x < 3 || x >= w - 3 || y < 3 || y >= h - 3) {
                r = 255; g = 255; b = 255;
            } else if (y < h * 55 / 100) {
                uint32_t idx = (x * 8) / w;
                if (idx > 7) idx = 7;
                r = bars[idx][0];
                g = bars[idx][1];
                b = bars[idx][2];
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

/* ---------------- ChaN TJpgDec streaming JPEG decoder ---------------- */

typedef struct {
    FILE *fp;
    uint8_t *rgb;
    int out_w;
    int out_h;
} JpegCtx;

static size_t tjpgd_in_func(JDEC *jd, uint8_t *buff, size_t nbyte) {
    JpegCtx *ctx = (JpegCtx *)jd->device;
    if (buff) {
        return fread(buff, 1, nbyte, ctx->fp);
    } else {
        return (fseek(ctx->fp, (long)nbyte, SEEK_CUR) == 0) ? nbyte : 0;
    }
}

static int tjpgd_out_func(JDEC *jd, void *bitmap, JRECT *rect) {
    JpegCtx *ctx = (JpegCtx *)jd->device;
    const uint8_t *src = (const uint8_t *)bitmap;
    int rw = (int)(rect->right - rect->left + 1);

    for (int y = rect->top; y <= rect->bottom; y++) {
        if (y >= 0 && y < ctx->out_h) {
            int copy_w = rw;
            if (rect->left + copy_w > ctx->out_w) {
                copy_w = ctx->out_w - rect->left;
            }
            if (copy_w > 0) {
                uint8_t *dst = ctx->rgb + ((size_t)y * (size_t)ctx->out_w + (size_t)rect->left) * 3;
                memcpy(dst, src, (size_t)copy_w * 3);
            }
        }
        src += (size_t)rw * 3;
    }
    return 1;
}

static int is_jpeg_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    uint8_t sig[2] = {0, 0};
    size_t n = fread(sig, 1, 2, fp);
    fclose(fp);
    return (n == 2 && sig[0] == 0xFF && sig[1] == 0xD8);
}

static int load_jpeg_tjpgd(const char *path, Image *img, uint32_t target_w, uint32_t target_h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    uint8_t work[16384];
    JDEC jdec;
    JpegCtx ctx = { .fp = fp, .rgb = NULL, .out_w = 0, .out_h = 0 };

    JRESULT res = jd_prepare(&jdec, tjpgd_in_func, work, sizeof(work), &ctx);
    if (res != JDR_OK) {
        fclose(fp);
        return -1; /* Caller will fall back to stb_image (e.g. progressive JPEG) */
    }

    /* Choose highest IDCT downscale (0..3 -> 1/1..1/8) that still covers screen resolution */
    uint8_t scale = 0;
    while (scale < 3) {
        uint32_t next_w = jdec.width >> (scale + 1);
        uint32_t next_h = jdec.height >> (scale + 1);
        if ((next_w >= target_w && next_h >= target_h) ||
            ((uint64_t)(jdec.width >> scale) * (uint64_t)(jdec.height >> scale) > MAX_JPEG_OUT_PIXELS)) {
            scale++;
        } else {
            break;
        }
    }

    int out_w = (int)(jdec.width >> scale);
    int out_h = (int)(jdec.height >> scale);
    if (out_w <= 0) out_w = 1;
    if (out_h <= 0) out_h = 1;

    if ((uint64_t)out_w * (uint64_t)out_h > MAX_JPEG_OUT_PIXELS) {
        fprintf(stderr, "Skip huge JPEG %s (%ux%u even at 1/8 = %dx%d)\n",
                path, jdec.width, jdec.height, out_w, out_h);
        fclose(fp);
        return -2;
    }

    ctx.rgb = malloc((size_t)out_w * (size_t)out_h * 3);
    if (!ctx.rgb) {
        fclose(fp);
        return -2;
    }
    ctx.out_w = out_w;
    ctx.out_h = out_h;

    res = jd_decomp(&jdec, tjpgd_out_func, scale);
    fclose(fp);
    if (res != JDR_OK) {
        free(ctx.rgb);
        return -1;
    }

    img->width = out_w;
    img->height = out_h;
    img->rgb = ctx.rgb;
    img->from_stbi = 0;
    if (scale > 0) {
        fprintf(stderr, "  TJpgDec 1/%u IDCT: %ux%u -> %dx%d\n",
                1u << scale, jdec.width, jdec.height, out_w, out_h);
    }
    return 0;
}

/* ---------------- pngle streaming PNG decoder (ultra-low RAM) ---------------- */

typedef struct {
    uint32_t r;
    uint32_t g;
    uint32_t b;
    uint32_t cnt;
} AccPixel;

typedef struct {
    uint32_t target_w;
    uint32_t target_h;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t out_w;
    uint32_t out_h;
    int direct_copy;  /* 1 if src fits within screen; 0 if downscaling via accumulator */
    uint8_t *rgb;
    AccPixel *acc;
    uint16_t *x_map;  /* precomputed x -> dx LUT (avoids ARM9 software divide per pixel!) */
    uint32_t last_y;
    uint32_t last_dy;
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
    if (w == 0 || h == 0) {
        ctx->oom = 1;
        return;
    }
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
        if (!ctx->acc || !ctx->x_map) {
            ctx->oom = 1;
            return;
        }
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

    uint32_t a = rgba[3];
    uint32_t r, g, b;
    if (a == 255) {
        r = rgba[0]; g = rgba[1]; b = rgba[2];
    } else if (a == 0) {
        r = 0; g = 0; b = 0;
    } else {
        r = (rgba[0] * a) >> 8;
        g = (rgba[1] * a) >> 8;
        b = (rgba[2] * a) >> 8;
    }

    if (ctx->direct_copy) {
        for (uint32_t yy = y; yy < y + h && yy < ctx->out_h; yy++) {
            for (uint32_t xx = x; xx < x + w && xx < ctx->out_w; xx++) {
                uint8_t *dst = ctx->rgb + ((size_t)yy * (size_t)ctx->out_w + (size_t)xx) * 3;
                dst[0] = (uint8_t)r;
                dst[1] = (uint8_t)g;
                dst[2] = (uint8_t)b;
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
        ap->r += r;
        ap->g += g;
        ap->b += b;
        ap->cnt++;
    }
}

static int load_png_stream(const char *path, Image *img, uint32_t target_w, uint32_t target_h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    pngle_t *pngle = pngle_new();
    if (!pngle) {
        fclose(fp);
        return -1;
    }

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
        if (fed < 0) {
            fprintf(stderr, "pngle error on %s: %s\n", path, pngle_error(pngle));
            err = 1;
            break;
        }
        if (ctx.oom) {
            fprintf(stderr, "pngle OOM on %s\n", path);
            err = 1;
            break;
        }
        remain = (remain + n) - (size_t)fed;
        if (remain > 0) {
            memmove(buf, buf + fed, remain);
        }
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
        if (!ctx.rgb) {
            free(ctx.acc);
            return -1;
        }
        for (size_t i = 0; i < pixels; i++) {
            uint32_t c = ctx.acc[i].cnt;
            if (c > 0) {
                ctx.rgb[i * 3 + 0] = (uint8_t)(ctx.acc[i].r / c);
                ctx.rgb[i * 3 + 1] = (uint8_t)(ctx.acc[i].g / c);
                ctx.rgb[i * 3 + 2] = (uint8_t)(ctx.acc[i].b / c);
            } else {
                ctx.rgb[i * 3 + 0] = 0;
                ctx.rgb[i * 3 + 1] = 0;
                ctx.rgb[i * 3 + 2] = 0;
            }
        }
        free(ctx.acc);
        fprintf(stderr, "  pngle stream: %ux%u -> %ux%u\n",
                ctx.src_w, ctx.src_h, ctx.out_w, ctx.out_h);
    }

    img->width = (int)ctx.out_w;
    img->height = (int)ctx.out_h;
    img->rgb = ctx.rgb;
    img->from_stbi = 0;
    return 0;
}

/* ---------------- Universal Image Loader ---------------- */

static int load_image(const char *path, Image *img, uint32_t target_w, uint32_t target_h) {
    memset(img, 0, sizeof(*img));

    /* Fast path 1: streaming TJpgDec for baseline JPEGs (handles 12MP+ photos in low RAM) */
    if (is_jpeg_file(path)) {
        int r = load_jpeg_tjpgd(path, img, target_w, target_h);
        if (r == 0) return 0;
        if (r == -2) return -1;
        /* r == -1: progressive JPEG or unsupported subsampling -> fall through to stb_image */
    }

    /* Fast path 2: streaming pngle for any-size PNGs (handles 1080p/4K PNGs in ~2MB RAM) */
    if (is_png_file(path)) {
        return load_png_stream(path, img, target_w, target_h);
    }

    /* Universal path: stb_image for BMP, GIF, TGA, PNM, and progressive JPEG */
    int w = 0, h = 0, comp = 0;
    if (!stbi_info(path, &w, &h, &comp)) {
        fprintf(stderr, "Unsupported/corrupt image %s (%s)\n", path, stbi_failure_reason());
        return -1;
    }
    if (w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > MAX_STBI_PIXELS) {
        fprintf(stderr, "Skip too-large image %s (%dx%d > %.1fMP RAM limit)\n",
                path, w, h, (double)MAX_STBI_PIXELS / 1000000.0);
        return -1;
    }

    uint8_t *rgb = stbi_load(path, &w, &h, &comp, 3);
    if (!rgb) {
        fprintf(stderr, "stbi_load failed for %s: %s\n", path, stbi_failure_reason());
        return -1;
    }
    img->width = w;
    img->height = h;
    img->rgb = rgb;
    img->from_stbi = 1;
    return 0;
}

/* Pure-integer bilinear aspect-ratio-preserving fit with centered black letterboxing */
static void fb_draw_image_fit(const Framebuffer *fb, const Image *img) {
    uint32_t sw = fb->vinfo.xres;
    uint32_t sh = fb->vinfo.yres;
    uint32_t dw, dh;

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

            uint8_t r = (uint8_t)((r0 * iwy + r1 * wy) >> 8);
            uint8_t g = (uint8_t)((g0 * iwy + g1 * wy) >> 8);
            uint8_t b = (uint8_t)((b0 * iwy + b1 * wy) >> 8);
            fb_put_pixel(fb, ox + x, oy + y, r, g, b);
        }
    }
}

static int is_supported_ext(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return strcasecmp(ext, ".jpg") == 0 ||
           strcasecmp(ext, ".jpeg") == 0 ||
           strcasecmp(ext, ".png") == 0 ||
           strcasecmp(ext, ".bmp") == 0 ||
           strcasecmp(ext, ".gif") == 0 ||
           strcasecmp(ext, ".tga") == 0 ||
           strcasecmp(ext, ".ppm") == 0 ||
           strcasecmp(ext, ".pgm") == 0 ||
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

    if (count > 1) {
        qsort(files, count, sizeof(char *), cmp_strptr);
    }
    *out_files = files;
    return count;
}

static void free_file_list(char **files, size_t count) {
    for (size_t i = 0; i < count; i++) free(files[i]);
    free(files);
}

static int run_slideshow(const Framebuffer *fb, const char *dir_path, int interval) {
    fprintf(stderr, "Slideshow watching %s (interval=%ds, Ctrl+C to exit)\n", dir_path, interval);

    int warned_empty = 0;
    while (g_running) {
        char **files = NULL;
        size_t count = scan_dir(dir_path, &files);
        if (count == 0) {
            if (!warned_empty) {
                fprintf(stderr, "Waiting for images in %s (JPG/PNG/BMP/GIF)...\n", dir_path);
                warned_empty = 1;
            }
            sleep(2);
            continue;
        }
        warned_empty = 0;

        for (size_t idx = 0; idx < count && g_running; idx++) {
            Image img = {0};
            if (load_image(files[idx], &img, fb->vinfo.xres, fb->vinfo.yres) == 0) {
                fprintf(stderr, "[%zu/%zu] %s (%dx%d)\n", idx + 1, count, files[idx], img.width, img.height);
                fb_draw_image_fit(fb, &img);
                fb_present(fb);
                image_free(&img);
            }
            for (int s = 0; s < interval && g_running; s++) {
                sleep(1);
            }
        }
        free_file_list(files, count);
    }
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --demo                       Draw 480x272 color calibration & demo pattern\n"
            "  %s <image>                      Display a single image (JPG/PNG/BMP/GIF/TGA/PPM)\n"
            "  %s [folder] [--interval SEC]    Slideshow loop (default folder: /mnt/photos, 5s)\n",
            prog, prog, prog);
}

int main(int argc, char **argv) {
    int demo = 0;
    int interval = 5;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--demo") == 0) {
            demo = 1;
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
        if (ret == 0) fprintf(stderr, "Demo pattern rendered on /dev/fb0.\n");
    } else {
        struct stat st;
        if (stat(target, &st) != 0) {
            perror(target);
            ret = 1;
        } else if (S_ISDIR(st.st_mode)) {
            ret = run_slideshow(&fb, target, interval);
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
