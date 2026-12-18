// Host-only portrait 272x480 LVGL test backend. Writes one raw XRGB8888 frame for inspection.
#include "lvgl.h"
#include <stdio.h>
#include <stdlib.h>

enum { UI_W = 272, UI_H = 480 };
static uint32_t pixels[UI_W * UI_H];
static int g_flip = 0;

int display_get_flip(void) { return g_flip; }
void display_set_flip(int flip) { g_flip = flip ? 1 : 0; }

static void flush(lv_display_t *d, const lv_area_t *area, uint8_t *data) {
    (void)area;
    const char *path = getenv("MARLIN_TEST_FRAME");
    if (path) {
        FILE *out = fopen(path, "wb");
        if (out) {
            fwrite(data, sizeof pixels, 1, out);
            fclose(out);
        }
    }
    lv_display_flush_ready(d);
}

int display_init(void) {
    lv_init();
    lv_display_t *d = lv_display_create(UI_W, UI_H);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_XRGB8888);
    lv_display_set_buffers(d, pixels, NULL, sizeof pixels, LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(d, flush);
    return 0;
}
