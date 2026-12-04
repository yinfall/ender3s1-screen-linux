#ifndef IMAGE_LOADER_H
#define IMAGE_LOADER_H

#include <stdint.h>

/*
 * Fast photo decoder tailored for F1C100s 480x272 screen:
 * - Immediately skips oversized high-resolution / slow progressive images so the UI never stutters.
 * - Renders directly into a 480x272 XRGB8888 pixel buffer (aspect-ratio fit, black letterboxing)
 *   compatible with LVGL LV_COLOR_FORMAT_XRGB8888 without any extra conversion.
 *
 * Returns 0 on success, -1 if skipped/unreadable.
 */
int photo_decode_to_xrgb8888(const char *path, uint32_t *dst_xrgb, uint32_t dst_w, uint32_t dst_h);

#endif /* IMAGE_LOADER_H */
