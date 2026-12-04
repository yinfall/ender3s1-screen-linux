/*
 * Ender-3 S1 Screen (Allwinner F1C100s) - Minimal Framebuffer Photo Frame
 *
 * Features:
 *   - Direct Linux /dev/fb0 rendering (auto-adapts to 16bpp RGB565 & 32bpp XRGB8888)
 *   - Built-in 480x272 color calibration / demo screen (--demo)
 *   - Native 24-bit/32-bit BMP and binary PPM (P6) decoder (zero external libs)
 *   - Aspect-ratio preserving fit-to-screen scaling with centered black letterboxing
 *   - Directory slideshow mode with configurable interval (--interval <sec>)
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
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    int fd;
    uint8_t *mem;
    size_t mem_size;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
} Framebuffer;

typedef struct {
    int width;
    int height;
    uint8_t *rgb; /* width * height * 3 (R, G, B) */
} Image;

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void set_tty_cursor(int visible) {
    int fd = open("/dev/tty0", O_WRONLY);
    if (fd >= 0) {
        const char *seq = visible ? "\033[?25h" : "\033[?25l";
        ssize_t unused = write(fd, seq, strlen(seq));
        (void)unused;
        close(fd);
    }
    int cfd = open("/sys/class/graphics/fbcon/cursor_blink", O_WRONLY);
    if (cfd >= 0) {
        const char *val = visible ? "1\n" : "0\n";
        ssize_t unused = write(cfd, val, strlen(val));
        (void)unused;
        close(cfd);
    }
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
    fb->mem_size = (size_t)fb->finfo.smem_len;
    fb->mem = mmap(NULL, fb->mem_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->mem == MAP_FAILED) {
        perror("mmap framebuffer");
        close(fb->fd);
        return -1;
    }
    fprintf(stderr, "FB: %ux%u, %u bpp, stride=%u, R(%u/%u) G(%u/%u) B(%u/%u)\n",
            fb->vinfo.xres, fb->vinfo.yres, fb->vinfo.bits_per_pixel,
            fb->finfo.line_length,
            fb->vinfo.red.offset, fb->vinfo.red.length,
            fb->vinfo.green.offset, fb->vinfo.green.length,
            fb->vinfo.blue.offset, fb->vinfo.blue.length);
    return 0;
}

static void fb_close(Framebuffer *fb) {
    if (fb->mem && fb->mem != MAP_FAILED) {
        munmap(fb->mem, fb->mem_size);
    }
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
        {255, 255, 255}, /* White */
        {255, 230,   0}, /* Yellow */
        {  0, 220, 220}, /* Cyan */
        {  0, 210,  60}, /* Green */
        {220,   0, 220}, /* Magenta */
        {235,  30,  30}, /* Red */
        { 20,  80, 255}, /* Blue */
        { 18,  18,  22}, /* Dark */
    };

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = 0, g = 0, b = 0;
            if (x < 3 || x >= w - 3 || y < 3 || y >= h - 3) {
                /* Crisp white screen-edge alignment frame */
                r = 255; g = 255; b = 255;
            } else if (y < h * 55 / 100) {
                /* Top: 8 SMPTE-style color bars */
                uint32_t idx = (x * 8) / w;
                if (idx > 7) idx = 7;
                r = bars[idx][0];
                g = bars[idx][1];
                b = bars[idx][2];
            } else if (y < h * 70 / 100) {
                /* Middle band: Pure R / G / B smooth horizontal gradients */
                uint8_t v = (uint8_t)((x * 255) / (w - 1));
                uint32_t band = (y - h * 55 / 100) * 3 / (h * 15 / 100 + 1);
                if (band == 0) r = v;
                else if (band == 1) g = v;
                else b = v;
            } else {
                /* Bottom: Smooth rainbow / sunset photo-frame gradient */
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

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int load_bmp(const char *path, Image *img) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    uint8_t hdr[54];
    if (fread(hdr, 1, 54, fp) != 54 || hdr[0] != 'B' || hdr[1] != 'M') {
        fclose(fp);
        return -1;
    }

    uint32_t data_off = rd_le32(hdr + 10);
    int32_t w = (int32_t)rd_le32(hdr + 18);
    int32_t h = (int32_t)rd_le32(hdr + 22);
    uint16_t bpp = rd_le16(hdr + 28);
    uint32_t comp = rd_le32(hdr + 30);

    int top_down = 0;
    if (h < 0) {
        top_down = 1;
        h = -h;
    }
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || (bpp != 24 && bpp != 32) || comp != 0) {
        fprintf(stderr, "Unsupported BMP (%s): %dx%d %ubpp comp=%u\n", path, w, h, bpp, comp);
        fclose(fp);
        return -1;
    }

    size_t row_bytes = (((size_t)w * (bpp / 8)) + 3) & ~(size_t)3;
    uint8_t *row = malloc(row_bytes);
    uint8_t *rgb = malloc((size_t)w * (size_t)h * 3);
    if (!row || !rgb) {
        free(row);
        free(rgb);
        fclose(fp);
        return -1;
    }

    if (fseek(fp, (long)data_off, SEEK_SET) != 0) {
        free(row);
        free(rgb);
        fclose(fp);
        return -1;
    }

    int bytes_pp = bpp / 8;
    for (int y = 0; y < h; y++) {
        if (fread(row, 1, row_bytes, fp) != row_bytes) {
            free(row);
            free(rgb);
            fclose(fp);
            return -1;
        }
        int dst_y = top_down ? y : (h - 1 - y);
        uint8_t *dst = rgb + (size_t)dst_y * (size_t)w * 3;
        for (int x = 0; x < w; x++) {
            dst[x * 3 + 0] = row[x * bytes_pp + 2]; /* R */
            dst[x * 3 + 1] = row[x * bytes_pp + 1]; /* G */
            dst[x * 3 + 2] = row[x * bytes_pp + 0]; /* B */
        }
    }

    free(row);
    fclose(fp);
    img->width = w;
    img->height = h;
    img->rgb = rgb;
    return 0;
}

static int load_ppm(const char *path, Image *img) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    char magic[3] = {0};
    int w = 0, h = 0, maxval = 0;
    if (fscanf(fp, "%2s", magic) != 1 || strcmp(magic, "P6") != 0) {
        fclose(fp);
        return -1;
    }
    int ch;
    while ((ch = fgetc(fp)) != EOF) {
        if (ch == '#') {
            while ((ch = fgetc(fp)) != EOF && ch != '\n') {}
        } else if (ch > ' ') {
            ungetc(ch, fp);
            break;
        }
    }
    if (fscanf(fp, "%d %d %d", &w, &h, &maxval) != 3 || w <= 0 || h <= 0 || maxval != 255) {
        fclose(fp);
        return -1;
    }
    fgetc(fp); /* single whitespace after maxval */

    size_t sz = (size_t)w * (size_t)h * 3;
    uint8_t *rgb = malloc(sz);
    if (!rgb || fread(rgb, 1, sz, fp) != sz) {
        free(rgb);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    img->width = w;
    img->height = h;
    img->rgb = rgb;
    return 0;
}

static int load_image(const char *path, Image *img) {
    const char *ext = strrchr(path, '.');
    if (ext && strcasecmp(ext, ".ppm") == 0) {
        return load_ppm(path, img);
    }
    if (load_bmp(path, img) == 0) return 0;
    return load_ppm(path, img);
}

/* Aspect-ratio-preserving fit with centered black letterboxing */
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
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t sy = (uint32_t)(((uint64_t)y * (uint64_t)img->height) / dh);
        if (sy >= (uint32_t)img->height) sy = (uint32_t)img->height - 1;
        const uint8_t *src_row = img->rgb + (size_t)sy * (size_t)img->width * 3;
        for (uint32_t x = 0; x < dw; x++) {
            uint32_t sx = (uint32_t)(((uint64_t)x * (uint64_t)img->width) / dw);
            if (sx >= (uint32_t)img->width) sx = (uint32_t)img->width - 1;
            const uint8_t *px = src_row + (size_t)sx * 3;
            fb_put_pixel(fb, ox + x, oy + y, px[0], px[1], px[2]);
        }
    }
}

static int is_supported_ext(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return strcasecmp(ext, ".bmp") == 0 || strcasecmp(ext, ".ppm") == 0;
}

static int cmp_strptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int run_slideshow(const Framebuffer *fb, const char *dir_path, int interval) {
    DIR *dir = opendir(dir_path);
    if (!dir) {
        perror("opendir");
        return 1;
    }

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

    if (count == 0) {
        fprintf(stderr, "No .bmp or .ppm images found in %s\n", dir_path);
        free(files);
        return 1;
    }

    qsort(files, count, sizeof(char *), cmp_strptr);
    fprintf(stderr, "Slideshow: %zu image(s) in %s, interval=%ds (Ctrl+C to exit)\n",
            count, dir_path, interval);

    size_t idx = 0;
    while (g_running) {
        Image img = {0};
        if (load_image(files[idx], &img) == 0) {
            fprintf(stderr, "[%zu/%zu] %s (%dx%d)\n", idx + 1, count, files[idx], img.width, img.height);
            fb_draw_image_fit(fb, &img);
            free(img.rgb);
        } else {
            fprintf(stderr, "Failed to load: %s\n", files[idx]);
        }
        idx = (idx + 1) % count;
        for (int s = 0; s < interval && g_running; s++) {
            sleep(1);
        }
    }

    for (size_t i = 0; i < count; i++) free(files[i]);
    free(files);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --demo                       Draw 480x272 color calibration & demo pattern\n"
            "  %s <image.bmp|image.ppm>        Display a single image on /dev/fb0\n"
            "  %s <folder> [--interval SEC]    Slideshow loop over .bmp/.ppm images (default 5s)\n",
            prog, prog, prog);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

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

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    Framebuffer fb;
    if (fb_open(&fb, "/dev/fb0") < 0) return 1;

    set_tty_cursor(0);
    int ret = 0;

    if (demo) {
        fb_draw_demo(&fb);
        fprintf(stderr, "Demo pattern rendered on /dev/fb0.\n");
    } else if (target) {
        struct stat st;
        if (stat(target, &st) != 0) {
            perror(target);
            ret = 1;
        } else if (S_ISDIR(st.st_mode)) {
            ret = run_slideshow(&fb, target, interval);
        } else {
            Image img = {0};
            if (load_image(target, &img) == 0) {
                fprintf(stderr, "Displaying %s (%dx%d)...\n", target, img.width, img.height);
                fb_draw_image_fit(&fb, &img);
                free(img.rgb);
            } else {
                fprintf(stderr, "Failed to decode image: %s\n", target);
                ret = 1;
            }
        }
    } else {
        usage(argv[0]);
        ret = 1;
    }

    if (ret != 0) set_tty_cursor(1);
    fb_close(&fb);
    return ret;
}
