/*
 * Ender-3 S1 Screen (Allwinner F1C100s) - Dual-Mode Photo Frame + Klipper Rotary Screen
 *
 * Modes (persisted across reboots in /mnt/cache/mode.cfg):
 *   1) Photo Frame Mode: fast 480x272 LVGL slideshow (skips oversized images < 1ms)
 *   2) Klipper Screen Mode: native Moonraker client + full single-knob LVGL dashboard
 *
 * Camera-Style Right Semicircular Wheel Menu (long-press >= 800ms from either mode):
 *   - Circle center outside right edge at (480 + 272/2, 272/2) = (616, 136)
 *   - Smoothly rotates entire dial + ticks; active item sits at middle pointer arrow
 *   - Lets you switch between Photo Frame <-> Klipper (remembered on reboot!),
 *     Pause/Resume, USB Copy, Web Upload, E-STOP, and Firmware Restart.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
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

#include "lvgl.h"
#include "image_loader.h"
#include "web_server.h"
#include "klipper_client.h"
#include "klipper_ui.h"

#define SCREEN_W        480
#define SCREEN_H        272
#define WHEEL_CX        (SCREEN_W + SCREEN_H / 2)   /* 616: outside right edge by H/2 = 136px */
#define WHEEL_CY        (SCREEN_H / 2)              /* 136: vertical center */
#define WHEEL_R_OUTER   306
#define WHEEL_R_INNER   162
#define WHEEL_R_TICK    292
#define WHEEL_R_ITEM    222
#define WHEEL_STEP_DEG  25.0f
#define WHEEL_TICK_CNT  24

#define MENU_ITEM_COUNT 5
#define MAX_INPUT_FDS   4
#define WEB_PORT        8080
#define LONG_PRESS_MS   800
#define MODE_CFG_PATH   "/mnt/cache/mode.cfg"

typedef enum {
    MODE_PHOTO = 0,
    MODE_KLIPPER = 1,
} AppMode;

typedef enum {
    APP_MAIN = 0,       /* Running active mode (Photo slideshow or Klipper UI) */
    APP_MENU,           /* Camera semicircular wheel menu open */
    APP_USB_COPY,
    APP_WEB_UPLOAD,
} AppState;

typedef struct {
    int fd;
    uint32_t *backbuf;
    size_t frame_size;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
} FbDev;

typedef struct {
    int fds[MAX_INPUT_FDS];
    int count;
    int invert;
    int btn_down;
    int btn_long_fired;
    uint64_t btn_down_ms;
} InputHub;

enum {
    EV_NONE = 0,
    EV_ROT_CW,
    EV_ROT_CCW,
    EV_CLICK,
    EV_LONG_PRESS,
};

static volatile sig_atomic_t g_running = 1;
static FbDev g_fb;
static uint32_t g_photo_pixels[SCREEN_W * SCREEN_H];
static lv_image_dsc_t g_photo_dsc = {
    .header = {
        .magic = LV_IMAGE_HEADER_MAGIC,
        .cf = LV_COLOR_FORMAT_XRGB8888,
        .flags = 0,
        .w = SCREEN_W,
        .h = SCREEN_H,
        .stride = SCREEN_W * 4,
    },
    .data_size = sizeof(g_photo_pixels),
    .data = (const uint8_t *)g_photo_pixels,
};

/* Photo Frame UI objects */
static lv_obj_t *g_img_photo = NULL;
static lv_obj_t *g_empty_card = NULL;
static lv_obj_t *g_pause_badge = NULL;

/* Radial Wheel Menu objects (always on top of both modes) */
static lv_obj_t *g_wheel_layer = NULL;
static lv_obj_t *g_wheel_outer = NULL;
static lv_obj_t *g_wheel_inner = NULL;
static lv_obj_t *g_wheel_ticks[WHEEL_TICK_CNT];
static lv_obj_t *g_wheel_items[MENU_ITEM_COUNT];
static lv_obj_t *g_wheel_labels[MENU_ITEM_COUNT];
static lv_obj_t *g_wheel_arrow = NULL;

/* Modal overlay (USB Copy / Web Upload) */
static lv_obj_t *g_modal_layer = NULL;
static lv_obj_t *g_modal_title = NULL;
static lv_obj_t *g_modal_main = NULL;
static lv_obj_t *g_modal_sub = NULL;
static lv_obj_t *g_modal_hint = NULL;

/* Wheel animation state */
static int32_t g_wheel_pos_fp = 0;
static int g_menu_sel = 0;
static int32_t g_wheel_slide_x = 200;

/* App state */
static AppMode g_mode = MODE_PHOTO;
static AppState g_state = APP_MAIN;
static char g_photos_dir[256] = "/mnt/photos";
static char **g_files = NULL;
static size_t g_file_count = 0;
static size_t g_photo_idx = 0;
static int g_paused = 0;
static int g_interval_sec = 8;
static uint64_t g_next_slide_ms = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

/* ---------------- Persistent Mode Memory (/mnt/cache/mode.cfg) ---------------- */

static AppMode load_saved_mode(void) {
    FILE *fp = fopen(MODE_CFG_PATH, "r");
    if (!fp) return MODE_KLIPPER; /* default to Klipper on first run */
    char buf[32] = "";
    if (fgets(buf, sizeof(buf), fp)) {
        fclose(fp);
        if (strncasecmp(buf, "photo", 5) == 0) return MODE_PHOTO;
        if (strncasecmp(buf, "klipper", 7) == 0) return MODE_KLIPPER;
    } else {
        fclose(fp);
    }
    return MODE_KLIPPER;
}

static void save_mode(AppMode m) {
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp", MODE_CFG_PATH);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp, "%s\n", (m == MODE_KLIPPER) ? "klipper" : "photo");
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    rename(tmp, MODE_CFG_PATH);
    fprintf(stderr, "Saved startup mode -> %s\n", (m == MODE_KLIPPER) ? "klipper" : "photo");
}

/* ---------------- Framebuffer + LVGL Display Driver ---------------- */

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
    fb->frame_size = (size_t)fb->finfo.line_length * (size_t)fb->vinfo.yres;
    fb->backbuf = calloc(1, fb->frame_size);
    if (!fb->backbuf) { close(fb->fd); return -1; }
    fprintf(stderr, "FB: %ux%u %ubpp stride=%u\n",
            fb->vinfo.xres, fb->vinfo.yres, fb->vinfo.bits_per_pixel, fb->finfo.line_length);
    return 0;
}

static void fb_present_all(FbDev *fb) {
    const uint8_t *src = (const uint8_t *)fb->backbuf;
    size_t written = 0;
    while (written < fb->frame_size) {
        ssize_t n = pwrite(fb->fd, src + written, fb->frame_size - written, (off_t)written);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        written += (size_t)n;
    }
}

static void lv_fb_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    int32_t x1 = area->x1 < 0 ? 0 : area->x1;
    int32_t y1 = area->y1 < 0 ? 0 : area->y1;
    int32_t x2 = area->x2 >= SCREEN_W ? (SCREEN_W - 1) : area->x2;
    int32_t y2 = area->y2 >= SCREEN_H ? (SCREEN_H - 1) : area->y2;
    int32_t w = area->x2 - area->x1 + 1;
    int32_t copy_w = x2 - x1 + 1;

    if (copy_w > 0 && y2 >= y1) {
        const uint32_t *src = (const uint32_t *)px_map;
        for (int32_t y = y1; y <= y2; y++) {
            uint32_t *dst = (uint32_t *)((uint8_t *)g_fb.backbuf + (size_t)y * g_fb.finfo.line_length) + x1;
            const uint32_t *srow = src + (size_t)(y - area->y1) * (size_t)w + (size_t)(x1 - area->x1);
            memcpy(dst, srow, (size_t)copy_w * sizeof(uint32_t));
        }
    }

    if (lv_display_flush_is_last(disp)) {
        fb_present_all(&g_fb);
    }
    lv_display_flush_ready(disp);
}

/* ---------------- Rotary Encoder & Push Button Input ---------------- */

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

static int input_poll_event(InputHub *in, int timeout_ms) {
    if (in->btn_down && !in->btn_long_fired && (now_ms() - in->btn_down_ms >= LONG_PRESS_MS)) {
        in->btn_long_fired = 1;
        return EV_LONG_PRESS;
    }
    if (in->count == 0) {
        if (timeout_ms > 0) usleep((useconds_t)timeout_ms * 1000);
        return EV_NONE;
    }

    struct pollfd pfds[MAX_INPUT_FDS];
    for (int i = 0; i < in->count; i++) {
        pfds[i].fd = in->fds[i];
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
    }

    int pr = poll(pfds, (nfds_t)in->count, timeout_ms);
    if (pr <= 0) {
        if (in->btn_down && !in->btn_long_fired && (now_ms() - in->btn_down_ms >= LONG_PRESS_MS)) {
            in->btn_long_fired = 1;
            return EV_LONG_PRESS;
        }
        return EV_NONE;
    }

    int result = EV_NONE;
    for (int i = 0; i < in->count; i++) {
        if (!(pfds[i].revents & POLLIN)) continue;
        struct input_event ev;
        while (read(in->fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_REL && ev.code == REL_X && ev.value != 0) {
                int d = in->invert ? -ev.value : ev.value;
                result = (d > 0) ? EV_ROT_CW : EV_ROT_CCW;
            } else if (ev.type == EV_KEY && ev.code == KEY_ENTER) {
                if (ev.value == 1) {
                    in->btn_down = 1;
                    in->btn_long_fired = 0;
                    in->btn_down_ms = now_ms();
                } else if (ev.value == 0 && in->btn_down) {
                    in->btn_down = 0;
                    if (!in->btn_long_fired) result = EV_CLICK;
                }
            }
        }
    }
    return result;
}

/* ---------------- Photo Directory Scanner ---------------- */

static int is_supported_ext(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0 ||
           strcasecmp(ext, ".png") == 0 || strcasecmp(ext, ".bmp") == 0 ||
           strcasecmp(ext, ".gif") == 0 || strcasecmp(ext, ".tga") == 0 ||
           strcasecmp(ext, ".ppm") == 0;
}

static int cmp_strptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void free_photos(void) {
    for (size_t i = 0; i < g_file_count; i++) free(g_files[i]);
    free(g_files);
    g_files = NULL;
    g_file_count = 0;
}

static void rescan_photos(void) {
    free_photos();
    DIR *dir = opendir(g_photos_dir);
    if (!dir) return;
    size_t cap = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.' || !is_supported_ext(ent->d_name)) continue;
        if (g_file_count == cap) {
            cap = cap ? cap * 2 : 32;
            g_files = realloc(g_files, cap * sizeof(char *));
        }
        size_t len = strlen(g_photos_dir) + strlen(ent->d_name) + 2;
        char *full = malloc(len);
        snprintf(full, len, "%s/%s", g_photos_dir, ent->d_name);
        g_files[g_file_count++] = full;
    }
    closedir(dir);
    if (g_file_count > 1) qsort(g_files, g_file_count, sizeof(char *), cmp_strptr);
    if (g_photo_idx >= g_file_count) g_photo_idx = 0;
}

static void show_empty_hint(int show) {
    if (!g_empty_card) return;
    if (show && g_mode == MODE_PHOTO) lv_obj_remove_flag(g_empty_card, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(g_empty_card, LV_OBJ_FLAG_HIDDEN);
}

static int display_photo_at(size_t start_idx, int dir) {
    if (g_file_count == 0) {
        memset(g_photo_pixels, 0, sizeof(g_photo_pixels));
        lv_obj_invalidate(g_img_photo);
        show_empty_hint(1);
        return -1;
    }
    size_t idx = start_idx % g_file_count;
    for (size_t tried = 0; tried < g_file_count; tried++) {
        if (photo_decode_to_xrgb8888(g_files[idx], g_photo_pixels, SCREEN_W, SCREEN_H) == 0) {
            g_photo_idx = idx;
            show_empty_hint(0);
            lv_obj_invalidate(g_img_photo);
            fprintf(stderr, "Show [%zu/%zu]: %s\n", idx + 1, g_file_count, g_files[idx]);
            return 0;
        }
        if (dir < 0) idx = (idx == 0) ? (g_file_count - 1) : (idx - 1);
        else idx = (idx + 1) % g_file_count;
    }
    memset(g_photo_pixels, 0, sizeof(g_photo_pixels));
    lv_obj_invalidate(g_img_photo);
    show_empty_hint(1);
    return -1;
}

static int display_photo_path(const char *path) {
    if (photo_decode_to_xrgb8888(path, g_photo_pixels, SCREEN_W, SCREEN_H) == 0) {
        show_empty_hint(0);
        lv_obj_invalidate(g_img_photo);
        return 0;
    }
    return -1;
}

/* ---------------- Camera-Style Right Semicircular Wheel Menu ---------------- */

static void update_menu_texts(void) {
    if (g_mode == MODE_PHOTO) {
        lv_label_set_text(g_wheel_labels[0], LV_SYMBOL_CHARGE "  Klipper");
        lv_label_set_text(g_wheel_labels[1], g_paused ? (LV_SYMBOL_PLAY "  Resume") : (LV_SYMBOL_PAUSE "  Pause"));
        lv_label_set_text(g_wheel_labels[2], LV_SYMBOL_DRIVE  "  USB Copy");
        lv_label_set_text(g_wheel_labels[3], LV_SYMBOL_UPLOAD "  Web Upload");
        lv_label_set_text(g_wheel_labels[4], LV_SYMBOL_CLOSE  "  Exit");
    } else {
        lv_label_set_text(g_wheel_labels[0], LV_SYMBOL_IMAGE   "  Photos");
        lv_label_set_text(g_wheel_labels[1], LV_SYMBOL_WARNING "  E-STOP");
        lv_label_set_text(g_wheel_labels[2], LV_SYMBOL_REFRESH "  Restart");
        lv_label_set_text(g_wheel_labels[3], LV_SYMBOL_UPLOAD  "  Web Upload");
        lv_label_set_text(g_wheel_labels[4], LV_SYMBOL_CLOSE   "  Exit");
    }
}

static void wheel_layout_apply(void) {
    float pos = (float)g_wheel_pos_fp / 100.0f;
    int32_t sx = g_wheel_slide_x;

    lv_obj_set_pos(g_wheel_outer, WHEEL_CX + sx - WHEEL_R_OUTER, WHEEL_CY - WHEEL_R_OUTER);
    lv_obj_set_pos(g_wheel_inner, WHEEL_CX + sx - WHEEL_R_INNER, WHEEL_CY - WHEEL_R_INNER);
    lv_obj_set_pos(g_wheel_arrow, SCREEN_W - 22 + sx, WHEEL_CY - 12);

    /* Rotate ticks physically WITH the right-side knob:
     * CW (pos+) increases angle in screen coords (180->205), moving left-side arc UP! */
    float base_tick_deg = pos * WHEEL_STEP_DEG;
    for (int t = 0; t < WHEEL_TICK_CNT; t++) {
        float deg = base_tick_deg + (float)t * (360.0f / (float)WHEEL_TICK_CNT);
        float rad = deg * (3.14159265f / 180.0f);
        int32_t tx = (int32_t)lroundf((float)(WHEEL_CX + sx) + (float)WHEEL_R_TICK * cosf(rad));
        int32_t ty = (int32_t)lroundf((float)WHEEL_CY + (float)WHEEL_R_TICK * sinf(rad));
        if (tx >= 280 && tx <= SCREEN_W + 10 && ty >= -8 && ty <= SCREEN_H + 8) {
            lv_obj_remove_flag(g_wheel_ticks[t], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(g_wheel_ticks[t], tx - 2, ty - 2);
        } else {
            lv_obj_add_flag(g_wheel_ticks[t], LV_OBJ_FLAG_HIDDEN);
        }
    }

    for (int i = 0; i < MENU_ITEM_COUNT; i++) {
        float delta = fmodf((float)i - pos, (float)MENU_ITEM_COUNT);
        if (delta > (float)MENU_ITEM_COUNT * 0.5f) delta -= (float)MENU_ITEM_COUNT;
        if (delta < -(float)MENU_ITEM_COUNT * 0.5f) delta += (float)MENU_ITEM_COUNT;

        float ad = fabsf(delta);
        /* Minus sign: next item (delta=+1) sits below center (155 deg, y>136) and rolls UP on CW! */
        float theta_deg = 180.0f - delta * WHEEL_STEP_DEG;
        float rad = theta_deg * (3.14159265f / 180.0f);

        int32_t item_w = (ad < 0.45f) ? 132 : 118;
        int32_t item_h = (ad < 0.45f) ? 38 : 30;
        int32_t cx_item = (int32_t)lroundf((float)(WHEEL_CX + sx) + (float)WHEEL_R_ITEM * cosf(rad));
        int32_t cy_item = (int32_t)lroundf((float)WHEEL_CY + (float)WHEEL_R_ITEM * sinf(rad));

        lv_obj_set_size(g_wheel_items[i], item_w, item_h);
        lv_obj_set_pos(g_wheel_items[i], cx_item - item_w / 2, cy_item - item_h / 2);

        lv_opa_t opa = (ad < 0.35f) ? LV_OPA_COVER :
                       (ad < 1.15f) ? 175 :
                       (ad < 1.65f) ? 95 : 25;
        lv_obj_set_style_opa(g_wheel_items[i], opa, 0);

        int is_estop = (g_mode == MODE_KLIPPER && i == 1);
        if (ad < 0.45f) {
            lv_obj_set_style_bg_color(g_wheel_items[i], lv_color_hex(is_estop ? 0xDC2626 : 0xF59E0B), 0);
            lv_obj_set_style_bg_opa(g_wheel_items[i], LV_OPA_90, 0);
            lv_obj_set_style_border_color(g_wheel_items[i], lv_color_hex(is_estop ? 0xFCA5A5 : 0xFDE68A), 0);
            lv_obj_set_style_border_width(g_wheel_items[i], 2, 0);
            lv_obj_set_style_text_color(g_wheel_labels[i], lv_color_hex(is_estop ? 0xFFFFFF : 0x0F1117), 0);
            lv_obj_set_style_text_font(g_wheel_labels[i], &lv_font_montserrat_16, 0);
        } else {
            lv_obj_set_style_bg_color(g_wheel_items[i], lv_color_hex(0x1E2638), 0);
            lv_obj_set_style_bg_opa(g_wheel_items[i], LV_OPA_80, 0);
            lv_obj_set_style_border_color(g_wheel_items[i], lv_color_hex(0x3B4863), 0);
            lv_obj_set_style_border_width(g_wheel_items[i], 1, 0);
            lv_obj_set_style_text_color(g_wheel_labels[i], lv_color_hex(is_estop ? 0xFCA5A5 : 0xCBD5E1), 0);
            lv_obj_set_style_text_font(g_wheel_labels[i], &lv_font_montserrat_14, 0);
        }
    }
}

static void anim_wheel_pos_cb(void *var, int32_t val) { (void)var; g_wheel_pos_fp = val; wheel_layout_apply(); }
static void anim_wheel_slide_cb(void *var, int32_t val) { (void)var; g_wheel_slide_x = val; wheel_layout_apply(); }
static void anim_wheel_hide_ready_cb(lv_anim_t *a) {
    (void)a;
    if (g_wheel_slide_x >= 180) lv_obj_add_flag(g_wheel_layer, LV_OBJ_FLAG_HIDDEN);
}

static void wheel_animate_to_step(int dir) {
    int32_t start = g_wheel_pos_fp;
    int32_t target_step = (int32_t)lroundf((float)start / 100.0f) + dir;
    int32_t end = target_step * 100;
    g_menu_sel = ((target_step % MENU_ITEM_COUNT) + MENU_ITEM_COUNT) % MENU_ITEM_COUNT;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_wheel_layer);
    lv_anim_set_values(&a, start, end);
    lv_anim_set_duration(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, anim_wheel_pos_cb);
    lv_anim_start(&a);
}

static void wheel_open(void) {
    g_menu_sel = 0; /* Always default to top mode-switch item for quick toggling! */
    g_wheel_pos_fp = 0;
    update_menu_texts();
    lv_obj_remove_flag(g_wheel_layer, LV_OBJ_FLAG_HIDDEN);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_wheel_outer);
    lv_anim_set_values(&a, g_wheel_slide_x, 0);
    lv_anim_set_duration(&a, 200);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, anim_wheel_slide_cb);
    lv_anim_start(&a);
}

static void wheel_close(void) {
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_wheel_outer);
    lv_anim_set_values(&a, g_wheel_slide_x, 200);
    lv_anim_set_duration(&a, 160);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_exec_cb(&a, anim_wheel_slide_cb);
    lv_anim_set_completed_cb(&a, anim_wheel_hide_ready_cb);
    lv_anim_start(&a);
}

static void update_pause_badge(void) {
    if (g_mode == MODE_PHOTO && g_paused && g_state == APP_MAIN) {
        lv_obj_remove_flag(g_pause_badge, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g_pause_badge, LV_OBJ_FLAG_HIDDEN);
    }
}

static void modal_show(const char *title, const char *main_txt, const char *sub_txt,
                       const char *hint_txt, uint32_t accent_hex) {
    lv_label_set_text(g_modal_title, title);
    lv_label_set_text(g_modal_main, main_txt);
    lv_label_set_text(g_modal_sub, sub_txt);
    lv_label_set_text(g_modal_hint, hint_txt);
    lv_obj_set_style_border_color(lv_obj_get_child(g_modal_layer, 0), lv_color_hex(accent_hex), 0);
    lv_obj_set_style_text_color(g_modal_main, lv_color_hex(accent_hex), 0);
    lv_obj_remove_flag(g_modal_layer, LV_OBJ_FLAG_HIDDEN);
}

static void modal_hide(void) {
    lv_obj_add_flag(g_modal_layer, LV_OBJ_FLAG_HIDDEN);
}

static void ui_build(void) {
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 1. Photo Frame Layer */
    g_img_photo = lv_image_create(scr);
    lv_image_set_src(g_img_photo, &g_photo_dsc);
    lv_obj_set_pos(g_img_photo, 0, 0);

    g_empty_card = lv_obj_create(scr);
    lv_obj_set_size(g_empty_card, 360, 140);
    lv_obj_center(g_empty_card);
    lv_obj_set_style_bg_color(g_empty_card, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(g_empty_card, LV_OPA_90, 0);
    lv_obj_set_style_border_color(g_empty_card, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_style_border_width(g_empty_card, 2, 0);
    lv_obj_set_style_radius(g_empty_card, 14, 0);
    lv_obj_set_flex_flow(g_empty_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_empty_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(g_empty_card, 10, 0);

    lv_obj_t *el1 = lv_label_create(g_empty_card);
    lv_label_set_text(el1, LV_SYMBOL_IMAGE "  No Fast Photos Ready");
    lv_obj_set_style_text_font(el1, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(el1, lv_color_hex(0xFFFFFF), 0);

    lv_obj_t *el2 = lv_label_create(g_empty_card);
    lv_label_set_text(el2, "Long-press knob -> Web Upload\nto compress & upload photos on PC");
    lv_obj_set_style_text_align(el2, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(el2, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(el2, lv_color_hex(0x94A3B8), 0);
    lv_obj_add_flag(g_empty_card, LV_OBJ_FLAG_HIDDEN);

    g_pause_badge = lv_obj_create(scr);
    lv_obj_set_size(g_pause_badge, 36, 36);
    lv_obj_set_pos(g_pause_badge, 14, 14);
    lv_obj_set_style_bg_color(g_pause_badge, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(g_pause_badge, LV_OPA_80, 0);
    lv_obj_set_style_border_color(g_pause_badge, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_style_border_width(g_pause_badge, 2, 0);
    lv_obj_set_style_radius(g_pause_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_remove_flag(g_pause_badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *pl = lv_label_create(g_pause_badge);
    lv_label_set_text(pl, LV_SYMBOL_PAUSE);
    lv_obj_set_style_text_color(pl, lv_color_hex(0xF59E0B), 0);
    lv_obj_center(pl);
    lv_obj_add_flag(g_pause_badge, LV_OBJ_FLAG_HIDDEN);

    /* 2. Klipper Screen UI Layer */
    klipper_ui_init(scr);

    /* 3. Camera-Style Right Semicircular Wheel Menu (on top of both modes!) */
    g_wheel_layer = lv_obj_create(scr);
    lv_obj_set_size(g_wheel_layer, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(g_wheel_layer, 0, 0);
    lv_obj_set_style_bg_opa(g_wheel_layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_wheel_layer, 0, 0);
    lv_obj_set_style_pad_all(g_wheel_layer, 0, 0);
    lv_obj_remove_flag(g_wheel_layer, LV_OBJ_FLAG_SCROLLABLE);

    g_wheel_outer = lv_obj_create(g_wheel_layer);
    lv_obj_set_size(g_wheel_outer, WHEEL_R_OUTER * 2, WHEEL_R_OUTER * 2);
    lv_obj_set_style_radius(g_wheel_outer, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(g_wheel_outer, lv_color_hex(0x0B0F19), 0);
    lv_obj_set_style_bg_opa(g_wheel_outer, 230, 0);
    lv_obj_set_style_border_color(g_wheel_outer, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_style_border_opa(g_wheel_outer, LV_OPA_70, 0);
    lv_obj_set_style_border_width(g_wheel_outer, 2, 0);
    lv_obj_remove_flag(g_wheel_outer, LV_OBJ_FLAG_SCROLLABLE);

    g_wheel_inner = lv_obj_create(g_wheel_layer);
    lv_obj_set_size(g_wheel_inner, WHEEL_R_INNER * 2, WHEEL_R_INNER * 2);
    lv_obj_set_style_radius(g_wheel_inner, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(g_wheel_inner, lv_color_hex(0x161E2E), 0);
    lv_obj_set_style_bg_opa(g_wheel_inner, LV_OPA_90, 0);
    lv_obj_set_style_border_color(g_wheel_inner, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(g_wheel_inner, 1, 0);
    lv_obj_remove_flag(g_wheel_inner, LV_OBJ_FLAG_SCROLLABLE);

    for (int t = 0; t < WHEEL_TICK_CNT; t++) {
        g_wheel_ticks[t] = lv_obj_create(g_wheel_layer);
        lv_obj_set_size(g_wheel_ticks[t], 4, 4);
        lv_obj_set_style_radius(g_wheel_ticks[t], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(g_wheel_ticks[t], lv_color_hex(0x64748B), 0);
        lv_obj_set_style_bg_opa(g_wheel_ticks[t], LV_OPA_80, 0);
        lv_obj_set_style_border_width(g_wheel_ticks[t], 0, 0);
        lv_obj_set_style_pad_all(g_wheel_ticks[t], 0, 0);
    }

    for (int i = 0; i < MENU_ITEM_COUNT; i++) {
        g_wheel_items[i] = lv_obj_create(g_wheel_layer);
        lv_obj_set_style_radius(g_wheel_items[i], 19, 0);
        lv_obj_set_style_pad_all(g_wheel_items[i], 0, 0);
        lv_obj_remove_flag(g_wheel_items[i], LV_OBJ_FLAG_SCROLLABLE);

        g_wheel_labels[i] = lv_label_create(g_wheel_items[i]);
        lv_obj_center(g_wheel_labels[i]);
    }

    g_wheel_arrow = lv_label_create(g_wheel_layer);
    lv_label_set_text(g_wheel_arrow, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(g_wheel_arrow, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(g_wheel_arrow, lv_color_hex(0xF59E0B), 0);

    update_menu_texts();
    wheel_layout_apply();
    lv_obj_add_flag(g_wheel_layer, LV_OBJ_FLAG_HIDDEN);

    /* 4. Modal Overlay Layer (USB Copy / Web Upload) */
    g_modal_layer = lv_obj_create(scr);
    lv_obj_set_size(g_modal_layer, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(g_modal_layer, 0, 0);
    lv_obj_set_style_bg_color(g_modal_layer, lv_color_hex(0x060911), 0);
    lv_obj_set_style_bg_opa(g_modal_layer, 195, 0);
    lv_obj_set_style_border_width(g_modal_layer, 0, 0);
    lv_obj_remove_flag(g_modal_layer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(g_modal_layer);
    lv_obj_set_size(card, 404, 186);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x131926), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(card, 10, 0);
    lv_obj_set_style_pad_hor(card, 16, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    g_modal_title = lv_label_create(card);
    lv_obj_set_style_text_font(g_modal_title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(g_modal_title, lv_color_hex(0xE2E8F0), 0);

    g_modal_main = lv_label_create(card);
    lv_obj_set_style_text_font(g_modal_main, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(g_modal_main, lv_color_hex(0x38BDF8), 0);

    g_modal_sub = lv_label_create(card);
    lv_obj_set_style_text_font(g_modal_sub, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_modal_sub, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_style_text_align(g_modal_sub, LV_TEXT_ALIGN_CENTER, 0);

    g_modal_hint = lv_label_create(card);
    lv_obj_set_style_text_font(g_modal_hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(g_modal_hint, lv_color_hex(0xF59E0B), 0);

    lv_obj_add_flag(g_modal_layer, LV_OBJ_FLAG_HIDDEN);
}

/* ---------------- Mode & Overlay Transitions ---------------- */

static void switch_app_mode(AppMode new_mode, int persist) {
    g_mode = new_mode;
    g_state = APP_MAIN;
    if (persist) save_mode(new_mode);

    if (new_mode == MODE_KLIPPER) {
        show_empty_hint(0);
        update_pause_badge();
        klipper_client_start();
        klipper_ui_show();
        fprintf(stderr, "Mode -> KLIPPER SCREEN\n");
    } else {
        klipper_ui_hide();
        klipper_client_stop();
        rescan_photos();
        display_photo_at(g_photo_idx, 1);
        update_pause_badge();
        g_next_slide_ms = now_ms() + (uint64_t)g_interval_sec * 1000ULL;
        fprintf(stderr, "Mode -> PHOTO FRAME\n");
    }
}

static void enter_usb_copy_mode(void) {
    g_state = APP_USB_COPY;
    wheel_close();
    update_pause_badge();
    modal_show(LV_SYMBOL_DRIVE "  USB PHOTO COPY",
               "PHOTOS USB Drive",
               "Plug into PC & copy JPG/PNG files",
               "Eject on PC, then click knob to exit",
               0x38BDF8);
    lv_timer_handler();
    int r = system("/usr/bin/usbmode udisk >/dev/null 2>&1");
    (void)r;
}

static void exit_usb_copy_mode(void) {
    modal_show(LV_SYMBOL_REFRESH "  REMOUNTING...",
               "Restoring Network",
               "Mounting /mnt/photos ...",
               "Please wait",
               0x22C55E);
    lv_timer_handler();
    int r = system("/usr/bin/usbmode net >/dev/null 2>&1");
    (void)r;
    sleep(1);
    modal_hide();
    g_state = APP_MAIN;
    if (g_mode == MODE_PHOTO) {
        rescan_photos();
        display_photo_at(0, 1);
        update_pause_badge();
        g_next_slide_ms = now_ms() + (uint64_t)g_interval_sec * 1000ULL;
    }
}

static void update_web_modal_status(void) {
    char sub[128];
    snprintf(sub, sizeof(sub), "Photos: %zu   |   Uploaded: %d\nPC browser auto-compresses to 480x272",
             g_file_count, web_server_get_upload_count());
    lv_label_set_text(g_modal_sub, sub);
}

static void enter_web_upload_mode(void) {
    g_state = APP_WEB_UPLOAD;
    wheel_close();
    update_pause_badge();
    rescan_photos();
    web_server_start(g_photos_dir, WEB_PORT);
    modal_show(LV_SYMBOL_UPLOAD "  WEB PHOTO MANAGER",
               "http://192.168.7.2:8080",
               "Open in PC browser to manage & upload",
               "Click knob to close & return",
               0xF59E0B);
    update_web_modal_status();
}

static void exit_web_upload_mode(void) {
    web_server_stop();
    modal_hide();
    g_state = APP_MAIN;
    if (g_mode == MODE_PHOTO) {
        rescan_photos();
        display_photo_at(g_photo_idx, 1);
        update_pause_badge();
        g_next_slide_ms = now_ms() + (uint64_t)g_interval_sec * 1000ULL;
    }
}

static void execute_menu_selection(void) {
    if (g_mode == MODE_PHOTO) {
        switch (g_menu_sel) {
            case 0: /* Switch to Klipper */
                wheel_close();
                switch_app_mode(MODE_KLIPPER, 1);
                break;
            case 1: /* Pause / Resume */
                g_paused = !g_paused;
                g_state = APP_MAIN;
                wheel_close();
                update_pause_badge();
                if (!g_paused) g_next_slide_ms = now_ms() + (uint64_t)g_interval_sec * 1000ULL;
                break;
            case 2: /* USB Copy */
                enter_usb_copy_mode();
                break;
            case 3: /* Web Upload */
                enter_web_upload_mode();
                break;
            default:
                g_state = APP_MAIN;
                wheel_close();
                update_pause_badge();
                break;
        }
    } else {
        /* Klipper mode wheel menu */
        switch (g_menu_sel) {
            case 0: /* Switch to Photo Frame */
                wheel_close();
                switch_app_mode(MODE_PHOTO, 1);
                break;
            case 1: /* E-STOP */
                klipper_emergency_stop();
                g_state = APP_MAIN;
                wheel_close();
                break;
            case 2: /* Firmware Restart */
                klipper_firmware_restart();
                g_state = APP_MAIN;
                wheel_close();
                break;
            case 3: /* Web Upload */
                enter_web_upload_mode();
                break;
            default:
                g_state = APP_MAIN;
                wheel_close();
                break;
        }
    }
}

/* ---------------- Main Entry ---------------- */

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s [folder] [--interval SEC] [--invert] [--mode photo|klipper]\n"
            "  %s <single_image>\n", prog, prog);
}

int main(int argc, char **argv) {
    int invert = 0;
    int forced_mode = -1;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--invert") == 0) {
            invert = 1;
        } else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
            g_interval_sec = atoi(argv[++i]);
            if (g_interval_sec < 1) g_interval_sec = 1;
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcasecmp(m, "klipper") == 0) forced_mode = MODE_KLIPPER;
            else if (strcasecmp(m, "photo") == 0) forced_mode = MODE_PHOTO;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            target = argv[i];
        }
    }

    if (target) {
        struct stat st;
        if (stat(target, &st) == 0 && S_ISREG(st.st_mode)) {
            if (fb_init(&g_fb, "/dev/fb0") < 0) return 1;
            int r = photo_decode_to_xrgb8888(target, g_fb.backbuf, SCREEN_W, SCREEN_H);
            if (r == 0) fb_present_all(&g_fb);
            free(g_fb.backbuf);
            close(g_fb.fd);
            return (r == 0) ? 0 : 1;
        }
        snprintf(g_photos_dir, sizeof(g_photos_dir), "%s", target);
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    if (fb_init(&g_fb, "/dev/fb0") < 0) return 1;

    lv_init();
    lv_display_t *disp = lv_display_create(SCREEN_W, SCREEN_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    static uint8_t lv_buf[SCREEN_W * 34 * 4]; /* 65 KB partial draw buffer */
    lv_display_set_buffers(disp, lv_buf, NULL, sizeof(lv_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, lv_fb_flush_cb);

    ui_build();

    InputHub input;
    input_open(&input, invert);

    AppMode start_mode = (forced_mode >= 0) ? (AppMode)forced_mode : load_saved_mode();
    switch_app_mode(start_mode, 0);

    uint64_t last_tick = now_ms();
    uint64_t last_klipper_ui = 0;

    while (g_running) {
        int ev = input_poll_event(&input, 16);

        uint64_t t = now_ms();
        uint32_t dt = (uint32_t)(t - last_tick);
        if (dt > 0) {
            lv_tick_inc(dt);
            last_tick = t;
        }

        if (g_state == APP_MAIN) {
            if (g_mode == MODE_PHOTO) {
                if (ev == EV_ROT_CW && g_file_count > 0) {
                    display_photo_at((g_photo_idx + 1) % g_file_count, 1);
                    g_next_slide_ms = t + (uint64_t)g_interval_sec * 1000ULL;
                } else if (ev == EV_ROT_CCW && g_file_count > 0) {
                    size_t prev = (g_photo_idx == 0) ? (g_file_count - 1) : (g_photo_idx - 1);
                    display_photo_at(prev, -1);
                    g_next_slide_ms = t + (uint64_t)g_interval_sec * 1000ULL;
                } else if (ev == EV_CLICK) {
                    g_paused = !g_paused;
                    update_pause_badge();
                    if (!g_paused) g_next_slide_ms = t + (uint64_t)g_interval_sec * 1000ULL;
                } else if (ev == EV_LONG_PRESS) {
                    g_state = APP_MENU;
                    update_pause_badge();
                    wheel_open();
                } else if (!g_paused && g_file_count > 0 && t >= g_next_slide_ms) {
                    if (g_photo_idx + 1 >= g_file_count) {
                        rescan_photos();
                        display_photo_at(0, 1);
                    } else {
                        display_photo_at(g_photo_idx + 1, 1);
                    }
                    g_next_slide_ms = now_ms() + (uint64_t)g_interval_sec * 1000ULL;
                }
            } else {
                /* MODE_KLIPPER */
                int kr = klipper_ui_handle_event(ev);
                if (kr == KUI_RET_OPEN_WHEEL) {
                    g_state = APP_MENU;
                    wheel_open();
                } else if (kr == KUI_RET_SWITCH_PHOTO) {
                    switch_app_mode(MODE_PHOTO, 1);
                }
                if (g_mode == MODE_KLIPPER && (t - last_klipper_ui >= 500)) {
                    klipper_ui_refresh();
                    last_klipper_ui = t;
                }
            }
        } else if (g_state == APP_MENU) {
            if (ev == EV_ROT_CW) {
                wheel_animate_to_step(+1);
            } else if (ev == EV_ROT_CCW) {
                wheel_animate_to_step(-1);
            } else if (ev == EV_CLICK) {
                execute_menu_selection();
            } else if (ev == EV_LONG_PRESS) {
                g_state = APP_MAIN;
                wheel_close();
                update_pause_badge();
            }
        } else if (g_state == APP_USB_COPY) {
            if (ev == EV_CLICK || ev == EV_LONG_PRESS) {
                exit_usb_copy_mode();
            }
        } else if (g_state == APP_WEB_UPLOAD) {
            if (ev == EV_CLICK || ev == EV_LONG_PRESS) {
                exit_web_upload_mode();
            } else {
                if (web_server_take_dirty()) {
                    rescan_photos();
                    update_web_modal_status();
                }
                char show_path[512];
                if (web_server_take_show_request(show_path, sizeof(show_path))) {
                    display_photo_path(show_path);
                }
            }
        }

        lv_timer_handler();
    }

    klipper_client_stop();
    web_server_stop();
    input_close(&input);
    free_photos();
    free(g_fb.backbuf);
    close(g_fb.fd);
    return 0;
}
