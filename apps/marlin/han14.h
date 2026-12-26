// SPDX-License-Identifier: GPL-2.0-or-later
// han14.dat is an OFL 1.1 bitmap subset. Only expand one glyph at a time.
#pragma once
#include "lvgl.h"

__asm__(".pushsection .rodata\n.balign 2\nhan14_data:\n.incbin \"han14.dat\"\n.popsection");
extern const uint16_t han14_data[];

static bool han_info(const lv_font_t *font, lv_font_glyph_dsc_t *d, uint32_t cp, uint32_t next) {
    (void)font;
    (void)next;
    unsigned lo = 1, hi = han14_data[0] + 1;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (han14_data[mid] < cp) lo = mid + 1;
        else hi = mid;
    }
    if (lo > han14_data[0] || han14_data[lo] != cp) return false;
    d->gid.index = lo;
    d->adv_w = d->box_w = d->box_h = 14;
    d->ofs_x = 0;
    d->ofs_y = -2;
    d->format = LV_FONT_GLYPH_FORMAT_A2;
    d->is_placeholder = 0;
    return true;
}

static const void *han_bitmap(lv_font_glyph_dsc_t *d, lv_draw_buf_t *buf) {
    const uint8_t *src = (const uint8_t *)(han14_data + 1 + han14_data[0]) + (d->gid.index - 1) * 49;
    unsigned stride = lv_draw_buf_width_to_stride(14, LV_COLOR_FORMAT_A8);
    for (unsigned i = 0; i < 196; ++i)
        buf->data[i / 14 * stride + i % 14] = ((src[i / 4] >> (6 - 2 * (i % 4))) & 3) * 85;
    return buf;
}

static const lv_font_t han14 = {
    .line_height = 16, .base_line = 3,
    .get_glyph_dsc = han_info, .get_glyph_bitmap = han_bitmap
};
