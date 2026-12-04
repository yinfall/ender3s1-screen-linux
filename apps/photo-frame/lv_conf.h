/*
 * Minimal LVGL v9.2 configuration tailored for Ender-3 S1 Screen
 * SoC: Allwinner F1C100s (ARM926EJ-S @ 408MHz, 32MB DDR / 19MB available)
 * Display: 480x272 32bpp XRGB8888 (/dev/fb0)
 */

#if 1 /* Enable content */

#ifndef LV_CONF_H
#define LV_CONF_H

#include <stdint.h>

/* Color depth: 32-bit XRGB8888 matches simplefb /dev/fb0 directly (zero conversion!) */
#define LV_COLOR_DEPTH 32

/* Use standard glibc malloc/free (clean, low overhead on Linux) */
#define LV_USE_STDLIB_MALLOC    LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING    LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF   LV_STDLIB_CLIB

#define LV_DEF_REFR_PERIOD      33      /* ~30 FPS smooth animation */
#define LV_DPI_DEF              130

/* Software renderer only (ARM9 CPU) */
#define LV_USE_DRAW_SW 1
#define LV_DRAW_SW_SUPPORT_RGB565       0
#define LV_DRAW_SW_SUPPORT_RGB565A8     0
#define LV_DRAW_SW_SUPPORT_RGB888       1
#define LV_DRAW_SW_SUPPORT_XRGB8888     1
#define LV_DRAW_SW_SUPPORT_ARGB8888     1
#define LV_DRAW_SW_SUPPORT_L8           0
#define LV_DRAW_SW_SUPPORT_AL88         0
#define LV_DRAW_SW_SUPPORT_A8           1
#define LV_DRAW_SW_SUPPORT_I1           0
#define LV_DRAW_SW_COMPLEX              1
#define LV_DRAW_SW_SHADOW_CACHE_SIZE    0
#define LV_DRAW_SW_CIRCLE_CACHE_SIZE    4
#define LV_DRAW_SW_ASM                  LV_DRAW_SW_ASM_NONE

/* Logging */
#define LV_USE_LOG 0

/* Asserts */
#define LV_USE_ASSERT_NULL          1
#define LV_USE_ASSERT_MALLOC        1
#define LV_USE_ASSERT_STYLE         0
#define LV_USE_ASSERT_MEM_INTEGRITY 0
#define LV_USE_ASSERT_OBJ           0

/* Fonts */
#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_DEFAULT &lv_font_montserrat_16

/* Widgets (only enable what photo-frame needs to keep binary tiny & fast) */
#define LV_USE_ARC          1
#define LV_USE_BAR          1
#define LV_USE_BUTTON       1
#define LV_USE_CANVAS       0
#define LV_USE_CHECKBOX     0
#define LV_USE_DROPDOWN     0
#define LV_USE_IMAGE        1
#define LV_USE_LABEL        1
#define LV_USE_LINE         1
#define LV_USE_ROLLER       0
#define LV_USE_SCALE        0
#define LV_USE_SLIDER       0
#define LV_USE_SWITCH       0
#define LV_USE_TABLE        0
#define LV_USE_TEXTAREA     0

/* Extra widgets off to save RAM & flash */
#define LV_USE_ANIMIMG      0
#define LV_USE_CALENDAR     0
#define LV_USE_CHART        0
#define LV_USE_KEYBOARD     0
#define LV_USE_LED          0
#define LV_USE_LIST         0
#define LV_USE_MENU         0
#define LV_USE_MSGBOX       0
#define LV_USE_SPAN         0
#define LV_USE_SPINBOX      0
#define LV_USE_SPINNER      0
#define LV_USE_TABVIEW      0
#define LV_USE_TILEVIEW     0
#define LV_USE_WIN          0

/* Themes */
#define LV_USE_THEME_DEFAULT 1
#define LV_THEME_DEFAULT_DARK 1
#define LV_USE_THEME_SIMPLE 0
#define LV_USE_THEME_MONO 0

/* Layouts */
#define LV_USE_FLEX 1
#define LV_USE_GRID 0

/* Disable unused built-in libs/drivers/demos */
#define LV_USE_FS_STDIO 0
#define LV_USE_FS_POSIX 0
#define LV_USE_LODEPNG  0
#define LV_USE_LIBPNG   0
#define LV_USE_BMP      0
#define LV_USE_TJPGD    0
#define LV_USE_LIBJPEG_TURBO 0
#define LV_USE_GIF      0
#define LV_USE_SNAPSHOT 0
#define LV_USE_MONKEY   0
#define LV_USE_PROFILER 0
#define LV_USE_SYSMON   0
#define LV_USE_LINUX_FBDEV 0
#define LV_USE_EVDEV    0
#define LV_BUILD_EXAMPLES 0
#define LV_USE_DEMO_WIDGETS 0

#endif /* LV_CONF_H */
#endif /* Enable content */
