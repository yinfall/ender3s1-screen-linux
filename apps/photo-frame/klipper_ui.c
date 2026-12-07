/*
 * LVGL v9.2 Single-Knob Klipper Control UI for Ender-3 S1 Screen (480x272)
 *
 * Designed specifically for physical rotary encoder navigation:
 *   - Dashboard: Live Nozzle/Bed temps, print progress banner, 5 knob-focused tiles
 *   - Sub-pages: Print (Files / Active Print), Temp, Move/Home, Tune (Z-Offset/Speed/Flow/Fan), System
 *   - Click-to-edit value mode (cyan highlight) + Confirm dialog for Start/Cancel/E-Stop
 */

#include "klipper_ui.h"
#include "klipper_client.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCREEN_W 480
#define SCREEN_H 272
#define DASH_TILES 5
#define MAX_LIST_ROWS 68
#define VISIBLE_ROWS 5

typedef enum {
    KPAGE_DASH = 0,
    KPAGE_PRINT,
    KPAGE_TEMP,
    KPAGE_MOVE,
    KPAGE_TUNE,
    KPAGE_SYSTEM,
    KPAGE_CONFIRM,
} KPage;

typedef enum {
    CONFIRM_NONE = 0,
    CONFIRM_START_PRINT,
    CONFIRM_CANCEL_PRINT,
    CONFIRM_ESTOP,
} ConfirmAction;

typedef struct {
    char left[72];
    char right[32];
    int tag;       /* page-specific action ID */
    int editable;  /* 1 if click enters value-edit mode */
} ListRow;

static lv_obj_t *g_root = NULL;

/* Top bar */
static lv_obj_t *g_status_dot = NULL;
static lv_obj_t *g_status_lbl = NULL;
static lv_obj_t *g_coords_lbl = NULL;

/* Dashboard widgets */
static lv_obj_t *g_dash_layer = NULL;
static lv_obj_t *g_noz_val = NULL;
static lv_obj_t *g_noz_tgt = NULL;
static lv_obj_t *g_noz_bar = NULL;
static lv_obj_t *g_bed_val = NULL;
static lv_obj_t *g_bed_tgt = NULL;
static lv_obj_t *g_bed_bar = NULL;
static lv_obj_t *g_print_title = NULL;
static lv_obj_t *g_print_time = NULL;
static lv_obj_t *g_print_bar = NULL;
static lv_obj_t *g_print_meta = NULL;
static lv_obj_t *g_tiles[DASH_TILES];
static lv_obj_t *g_tile_lbls[DASH_TILES];

/* Generic sub-page list view (5 visible rows, smoothly scrolled by knob) */
static lv_obj_t *g_list_layer = NULL;
static lv_obj_t *g_list_title = NULL;
static lv_obj_t *g_list_hint = NULL;
static lv_obj_t *g_row_objs[VISIBLE_ROWS];
static lv_obj_t *g_row_left[VISIBLE_ROWS];
static lv_obj_t *g_row_right[VISIBLE_ROWS];

/* Confirm overlay */
static lv_obj_t *g_confirm_layer = NULL;
static lv_obj_t *g_confirm_title = NULL;
static lv_obj_t *g_confirm_msg = NULL;
static lv_obj_t *g_confirm_btns[2];

/* Runtime UI state */
static KlipperState g_ks;
static KlipperFile g_files[KLIPPER_MAX_FILES];
static size_t g_file_cnt = 0;
static int g_files_loading = 0;

static KPage g_page = KPAGE_DASH;
static KPage g_confirm_return_page = KPAGE_DASH;
static ConfirmAction g_confirm_act = CONFIRM_NONE;
static char g_confirm_file[192] = "";
static int g_confirm_sel = 0; /* 0 = Cancel, 1 = Confirm */

static int g_dash_sel = 0;
static int g_list_sel = 0;
static int g_list_top = 0;
static int g_editing = 0;
static int g_edit_val = 0;
static float g_jog_step = 10.0f;

static ListRow g_rows[MAX_LIST_ROWS];
static int g_row_cnt = 0;

static int is_printing_or_paused(const KlipperState *ks) {
    return strcmp(ks->print_state, "printing") == 0 ||
           strcmp(ks->print_state, "paused") == 0;
}

static void fmt_duration(float secs, char *out, size_t out_sz) {
    int s = (int)secs;
    if (s < 0) s = 0;
    int h = s / 3600;
    int m = (s % 3600) / 60;
    int rem = s % 60;
    if (h > 0) snprintf(out, out_sz, "%dh%02dm", h, m);
    else snprintf(out, out_sz, "%02d:%02d", m, rem);
}

static void style_dash_tiles(void) {
    for (int i = 0; i < DASH_TILES; i++) {
        if (i == g_dash_sel) {
            lv_obj_set_style_bg_color(g_tiles[i], lv_color_hex(0xF59E0B), 0);
            lv_obj_set_style_bg_opa(g_tiles[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(g_tiles[i], lv_color_hex(0xFDE68A), 0);
            lv_obj_set_style_border_width(g_tiles[i], 2, 0);
            lv_obj_set_style_text_color(g_tile_lbls[i], lv_color_hex(0x0F1117), 0);
        } else {
            lv_obj_set_style_bg_color(g_tiles[i], lv_color_hex(0x182032), 0);
            lv_obj_set_style_bg_opa(g_tiles[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(g_tiles[i], lv_color_hex(0x2D3A54), 0);
            lv_obj_set_style_border_width(g_tiles[i], 1, 0);
            lv_obj_set_style_text_color(g_tile_lbls[i], lv_color_hex(0xCBD5E1), 0);
        }
    }
}

static void add_row(const char *left, const char *right, int tag, int editable) {
    if (g_row_cnt >= MAX_LIST_ROWS) return;
    snprintf(g_rows[g_row_cnt].left, sizeof(g_rows[g_row_cnt].left), "%s", left);
    snprintf(g_rows[g_row_cnt].right, sizeof(g_rows[g_row_cnt].right), "%s", right ? right : "");
    g_rows[g_row_cnt].tag = tag;
    g_rows[g_row_cnt].editable = editable;
    g_row_cnt++;
}

static void rebuild_list_data(void) {
    g_row_cnt = 0;
    char buf[48];

    if (g_page == KPAGE_PRINT) {
        if (is_printing_or_paused(&g_ks)) {
            lv_label_set_text(g_list_title, LV_SYMBOL_PLAY "  ACTIVE PRINT");
            lv_label_set_text(g_list_hint, "Rotate: Select  |  Click: Run  |  Hold: Back");
            int paused = (strcmp(g_ks.print_state, "paused") == 0);
            add_row(paused ? (LV_SYMBOL_PLAY "  Resume Print") : (LV_SYMBOL_PAUSE "  Pause Print"),
                    paused ? "PAUSED" : "RUNNING", 1, 0);
            add_row(LV_SYMBOL_SETTINGS "  Tune (Z-Off / Speed / Fan)", ">", 2, 0);
            add_row(LV_SYMBOL_CLOSE "  Cancel Print", "CONFIRM", 3, 0);
            add_row(LV_SYMBOL_LEFT "  Back to Dashboard", "", 99, 0);
        } else {
            lv_label_set_text(g_list_title, LV_SYMBOL_FILE "  SELECT G-CODE TO PRINT");
            lv_label_set_text(g_list_hint, "Newest first  |  Click: Print  |  Hold: Back");
            g_file_cnt = klipper_get_files(g_files, KLIPPER_MAX_FILES, &g_files_loading);
            if (g_files_loading && g_file_cnt == 0) {
                add_row("Loading file list from Moonraker...", "", 0, 0);
            } else if (g_file_cnt == 0) {
                add_row("No G-Code files found on host", "", 0, 0);
            } else {
                for (size_t i = 0; i < g_file_cnt && g_row_cnt < MAX_LIST_ROWS - 1; i++) {
                    double mb = (double)g_files[i].size / (1024.0 * 1024.0);
                    snprintf(buf, sizeof(buf), "%.1f MB", mb);
                    add_row(g_files[i].display, buf, 100 + (int)i, 0);
                }
            }
            add_row(LV_SYMBOL_LEFT "  Back to Dashboard", "", 99, 0);
        }
    } else if (g_page == KPAGE_TEMP) {
        lv_label_set_text(g_list_title, LV_SYMBOL_CHARGE "  TEMPERATURE");
        lv_label_set_text(g_list_hint, g_editing ? "EDIT MODE: Turn knob +-5C, Click to set"
                                                 : "Click Nozzle/Bed to edit  |  Hold: Back");
        int n_tgt = (g_editing && g_list_sel == 0) ? g_edit_val : (int)lroundf(g_ks.extruder_target);
        int b_tgt = (g_editing && g_list_sel == 1) ? g_edit_val : (int)lroundf(g_ks.bed_target);
        snprintf(buf, sizeof(buf), "%.0f / %d C", g_ks.extruder_temp, n_tgt);
        add_row("Nozzle Target", buf, 1, 1);
        snprintf(buf, sizeof(buf), "%.0f / %d C", g_ks.bed_temp, b_tgt);
        add_row("Heatbed Target", buf, 2, 1);
        add_row("Preheat PLA", "200 / 60 C", 3, 0);
        add_row("Preheat PETG", "240 / 70 C", 4, 0);
        add_row("Cooldown All", "OFF", 5, 0);
        add_row(LV_SYMBOL_LEFT "  Back to Dashboard", "", 99, 0);
    } else if (g_page == KPAGE_MOVE) {
        lv_label_set_text(g_list_title, LV_SYMBOL_SHUFFLE "  MOVE & HOME");
        lv_label_set_text(g_list_hint, g_editing ? "LIVE JOG: Turn knob to move, Click to stop"
                                                 : "Click axis for live jog  |  Hold: Back");
        add_row(LV_SYMBOL_HOME "  Home All Axes", "G28", 1, 0);
        snprintf(buf, sizeof(buf), "%.1f mm", g_jog_step);
        add_row("Jog Step Size", buf, 2, 0);
        snprintf(buf, sizeof(buf), "X: %.1f", g_ks.pos_x);
        add_row("Move X Axis", buf, 3, 1);
        snprintf(buf, sizeof(buf), "Y: %.1f", g_ks.pos_y);
        add_row("Move Y Axis", buf, 4, 1);
        snprintf(buf, sizeof(buf), "Z: %.2f", g_ks.pos_z);
        add_row("Move Z Axis", buf, 5, 1);
        add_row("Extruder (E)", g_ks.can_extrude ? "READY" : "COLD", 6, 1);
        add_row("Disable Motors", "M84", 7, 0);
        add_row(LV_SYMBOL_LEFT "  Back to Dashboard", "", 99, 0);
    } else if (g_page == KPAGE_TUNE) {
        lv_label_set_text(g_list_title, LV_SYMBOL_SETTINGS "  TUNE & BABYSTEP");
        lv_label_set_text(g_list_hint, g_editing ? "EDIT MODE: Turn knob to adjust, Click done"
                                                 : "Click item to adjust live  |  Hold: Back");
        snprintf(buf, sizeof(buf), "%+.2f mm", g_ks.z_offset);
        add_row("Z-Offset (Babystep)", buf, 1, 1);
        int spd = (g_editing && g_list_sel == 1) ? g_edit_val : (int)lroundf(g_ks.speed_factor * 100.0f);
        snprintf(buf, sizeof(buf), "%d %%", spd);
        add_row("Print Speed", buf, 2, 1);
        int flw = (g_editing && g_list_sel == 2) ? g_edit_val : (int)lroundf(g_ks.extrude_factor * 100.0f);
        snprintf(buf, sizeof(buf), "%d %%", flw);
        add_row("Extrude Flow", buf, 3, 1);
        int fan = (g_editing && g_list_sel == 3) ? g_edit_val : (int)lroundf(g_ks.fan_speed * 100.0f);
        snprintf(buf, sizeof(buf), "%d %%", fan);
        add_row("Part Cooling Fan", buf, 4, 1);
        add_row(LV_SYMBOL_LEFT "  Back to Dashboard", "", 99, 0);
    } else if (g_page == KPAGE_SYSTEM) {
        lv_label_set_text(g_list_title, LV_SYMBOL_POWER "  SYSTEM & MODE");
        lv_label_set_text(g_list_hint, "Rotate: Select  |  Click: Run  |  Hold: Back");
        add_row(LV_SYMBOL_IMAGE "  Switch to Photo Frame", "MODE", 1, 0);
        add_row(LV_SYMBOL_REFRESH "  Firmware Restart", "KLIPPER", 2, 0);
        add_row(LV_SYMBOL_WARNING "  EMERGENCY STOP", "E-STOP", 3, 0);
        add_row(LV_SYMBOL_LEFT "  Back to Dashboard", "", 99, 0);
    }

    if (g_row_cnt == 0) g_list_sel = 0;
    else if (g_list_sel >= g_row_cnt) g_list_sel = g_row_cnt - 1;
    if (g_list_sel < g_list_top) g_list_top = g_list_sel;
    if (g_list_sel >= g_list_top + VISIBLE_ROWS) g_list_top = g_list_sel - VISIBLE_ROWS + 1;
    if (g_list_top < 0) g_list_top = 0;
}

static void render_list_rows(void) {
    rebuild_list_data();
    for (int i = 0; i < VISIBLE_ROWS; i++) {
        int idx = g_list_top + i;
        if (idx >= g_row_cnt) {
            lv_obj_add_flag(g_row_objs[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(g_row_objs[i], LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(g_row_left[i], g_rows[idx].left);
        lv_label_set_text(g_row_right[i], g_rows[idx].right);

        int active = (idx == g_list_sel);
        if (active && g_editing) {
            lv_obj_set_style_bg_color(g_row_objs[i], lv_color_hex(0x0E3A53), 0);
            lv_obj_set_style_border_color(g_row_objs[i], lv_color_hex(0x38BDF8), 0);
            lv_obj_set_style_border_width(g_row_objs[i], 2, 0);
            lv_obj_set_style_text_color(g_row_left[i], lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_text_color(g_row_right[i], lv_color_hex(0x38BDF8), 0);
        } else if (active) {
            lv_obj_set_style_bg_color(g_row_objs[i], lv_color_hex(0x2A2210), 0);
            lv_obj_set_style_border_color(g_row_objs[i], lv_color_hex(0xF59E0B), 0);
            lv_obj_set_style_border_width(g_row_objs[i], 2, 0);
            lv_obj_set_style_text_color(g_row_left[i], lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_text_color(g_row_right[i], lv_color_hex(0xF59E0B), 0);
        } else {
            lv_obj_set_style_bg_color(g_row_objs[i], lv_color_hex(0x141B2B), 0);
            lv_obj_set_style_border_color(g_row_objs[i], lv_color_hex(0x243047), 0);
            lv_obj_set_style_border_width(g_row_objs[i], 1, 0);
            lv_obj_set_style_text_color(g_row_left[i], lv_color_hex(0xCBD5E1), 0);
            lv_obj_set_style_text_color(g_row_right[i], lv_color_hex(0x94A3B8), 0);
        }
    }
}

static void render_confirm_btns(void) {
    for (int i = 0; i < 2; i++) {
        int sel = (i == g_confirm_sel);
        uint32_t bg = (i == 1 && g_confirm_act == CONFIRM_ESTOP) ? 0xDC2626 :
                      (i == 1 ? 0xF59E0B : 0x334155);
        lv_obj_set_style_bg_color(g_confirm_btns[i], lv_color_hex(sel ? bg : 0x1A2234), 0);
        lv_obj_set_style_border_color(g_confirm_btns[i], lv_color_hex(sel ? 0xFFFFFF : 0x334155), 0);
        lv_obj_set_style_border_width(g_confirm_btns[i], sel ? 2 : 1, 0);
        lv_obj_t *lbl = lv_obj_get_child(g_confirm_btns[i], 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(sel && i == 1 && g_confirm_act != CONFIRM_ESTOP ? 0x0F1117 : 0xFFFFFF), 0);
    }
}

static void set_page(KPage p) {
    g_page = p;
    g_editing = 0;
    if (p == KPAGE_DASH) {
        lv_obj_remove_flag(g_dash_layer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_list_layer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_confirm_layer, LV_OBJ_FLAG_HIDDEN);
        style_dash_tiles();
    } else if (p == KPAGE_CONFIRM) {
        lv_obj_remove_flag(g_confirm_layer, LV_OBJ_FLAG_HIDDEN);
        render_confirm_btns();
    } else {
        g_list_sel = 0;
        g_list_top = 0;
        if (p == KPAGE_PRINT && !is_printing_or_paused(&g_ks)) {
            klipper_request_file_list();
        }
        lv_obj_add_flag(g_dash_layer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_confirm_layer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(g_list_layer, LV_OBJ_FLAG_HIDDEN);
        render_list_rows();
    }
}

static void open_confirm(ConfirmAction act, KPage ret_page, const char *title, const char *msg, const char *file) {
    g_confirm_act = act;
    g_confirm_return_page = ret_page;
    g_confirm_sel = 0; /* default to Cancel for safety */
    snprintf(g_confirm_file, sizeof(g_confirm_file), "%s", file ? file : "");
    lv_label_set_text(g_confirm_title, title);
    lv_label_set_text(g_confirm_msg, msg);
    set_page(KPAGE_CONFIRM);
}

/* ---------------- Build LVGL Klipper Screen ---------------- */

static lv_obj_t *make_card(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, lv_color_hex(0x131A29), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(0x25324B), 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_radius(c, 10, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

void klipper_ui_init(lv_obj_t *parent) {
    g_root = lv_obj_create(parent);
    lv_obj_set_size(g_root, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_set_style_bg_color(g_root, lv_color_hex(0x0B0F19), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_root, 0, 0);
    lv_obj_set_style_pad_all(g_root, 0, 0);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);

    /* Top Status Bar */
    lv_obj_t *topbar = lv_obj_create(g_root);
    lv_obj_set_size(topbar, SCREEN_W, 30);
    lv_obj_set_pos(topbar, 0, 0);
    lv_obj_set_style_bg_color(topbar, lv_color_hex(0x101726), 0);
    lv_obj_set_style_bg_opa(topbar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(topbar, 0, 0);
    lv_obj_set_style_radius(topbar, 0, 0);
    lv_obj_set_style_pad_all(topbar, 0, 0);
    lv_obj_remove_flag(topbar, LV_OBJ_FLAG_SCROLLABLE);

    g_status_dot = lv_obj_create(topbar);
    lv_obj_set_size(g_status_dot, 10, 10);
    lv_obj_set_pos(g_status_dot, 12, 10);
    lv_obj_set_style_radius(g_status_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(g_status_dot, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_style_border_width(g_status_dot, 0, 0);

    g_status_lbl = lv_label_create(topbar);
    lv_obj_set_pos(g_status_lbl, 28, 7);
    lv_obj_set_style_text_font(g_status_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_status_lbl, lv_color_hex(0xF8FAFC), 0);
    lv_label_set_text(g_status_lbl, "KLIPPER CONNECTING...");

    g_coords_lbl = lv_label_create(topbar);
    lv_obj_set_pos(g_coords_lbl, 240, 8);
    lv_obj_set_width(g_coords_lbl, 228);
    lv_obj_set_style_text_align(g_coords_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(g_coords_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(g_coords_lbl, lv_color_hex(0x94A3B8), 0);
    lv_label_set_text(g_coords_lbl, "X0 Y0 Z0");

    /* ---------------- Dashboard Layer ---------------- */
    g_dash_layer = lv_obj_create(g_root);
    lv_obj_set_pos(g_dash_layer, 0, 30);
    lv_obj_set_size(g_dash_layer, SCREEN_W, SCREEN_H - 30);
    lv_obj_set_style_bg_opa(g_dash_layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_dash_layer, 0, 0);
    lv_obj_set_style_pad_all(g_dash_layer, 0, 0);
    lv_obj_remove_flag(g_dash_layer, LV_OBJ_FLAG_SCROLLABLE);

    /* Nozzle Card */
    lv_obj_t *c_noz = make_card(g_dash_layer, 10, 8, 225, 78);
    lv_obj_t *l_nt = lv_label_create(c_noz);
    lv_obj_set_pos(l_nt, 12, 8);
    lv_obj_set_style_text_font(l_nt, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(l_nt, lv_color_hex(0x94A3B8), 0);
    lv_label_set_text(l_nt, "NOZZLE");

    g_noz_tgt = lv_label_create(c_noz);
    lv_obj_set_pos(g_noz_tgt, 110, 8);
    lv_obj_set_width(g_noz_tgt, 103);
    lv_obj_set_style_text_align(g_noz_tgt, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(g_noz_tgt, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_noz_tgt, lv_color_hex(0xF59E0B), 0);
    lv_label_set_text(g_noz_tgt, "/ 0 C");

    g_noz_val = lv_label_create(c_noz);
    lv_obj_set_pos(g_noz_val, 12, 27);
    lv_obj_set_style_text_font(g_noz_val, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(g_noz_val, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(g_noz_val, "--.- C");

    g_noz_bar = lv_bar_create(c_noz);
    lv_obj_set_pos(g_noz_bar, 12, 62);
    lv_obj_set_size(g_noz_bar, 201, 7);
    lv_bar_set_range(g_noz_bar, 0, 260);
    lv_obj_set_style_bg_color(g_noz_bar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_color(g_noz_bar, lv_color_hex(0xF97316), LV_PART_INDICATOR);

    /* Heatbed Card */
    lv_obj_t *c_bed = make_card(g_dash_layer, 245, 8, 225, 78);
    lv_obj_t *l_bt = lv_label_create(c_bed);
    lv_obj_set_pos(l_bt, 12, 8);
    lv_obj_set_style_text_font(l_bt, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(l_bt, lv_color_hex(0x94A3B8), 0);
    lv_label_set_text(l_bt, "HEATBED");

    g_bed_tgt = lv_label_create(c_bed);
    lv_obj_set_pos(g_bed_tgt, 110, 8);
    lv_obj_set_width(g_bed_tgt, 103);
    lv_obj_set_style_text_align(g_bed_tgt, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(g_bed_tgt, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_bed_tgt, lv_color_hex(0x38BDF8), 0);
    lv_label_set_text(g_bed_tgt, "/ 0 C");

    g_bed_val = lv_label_create(c_bed);
    lv_obj_set_pos(g_bed_val, 12, 27);
    lv_obj_set_style_text_font(g_bed_val, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(g_bed_val, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(g_bed_val, "--.- C");

    g_bed_bar = lv_bar_create(c_bed);
    lv_obj_set_pos(g_bed_bar, 12, 62);
    lv_obj_set_size(g_bed_bar, 201, 7);
    lv_bar_set_range(g_bed_bar, 0, 110);
    lv_obj_set_style_bg_color(g_bed_bar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_color(g_bed_bar, lv_color_hex(0x38BDF8), LV_PART_INDICATOR);

    /* Print Status Banner */
    lv_obj_t *c_pr = make_card(g_dash_layer, 10, 94, 460, 74);
    g_print_title = lv_label_create(c_pr);
    lv_obj_set_pos(g_print_title, 12, 8);
    lv_obj_set_width(g_print_title, 340);
    lv_label_set_long_mode(g_print_title, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(g_print_title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(g_print_title, lv_color_hex(0xF8FAFC), 0);
    lv_label_set_text(g_print_title, "Waiting for Moonraker...");

    g_print_time = lv_label_create(c_pr);
    lv_obj_set_pos(g_print_time, 356, 10);
    lv_obj_set_width(g_print_time, 92);
    lv_obj_set_style_text_align(g_print_time, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(g_print_time, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_print_time, lv_color_hex(0xF59E0B), 0);
    lv_label_set_text(g_print_time, "0%");

    g_print_bar = lv_bar_create(c_pr);
    lv_obj_set_pos(g_print_bar, 12, 34);
    lv_obj_set_size(g_print_bar, 436, 10);
    lv_bar_set_range(g_print_bar, 0, 100);
    lv_obj_set_style_bg_color(g_print_bar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_color(g_print_bar, lv_color_hex(0x22C55E), LV_PART_INDICATOR);

    g_print_meta = lv_label_create(c_pr);
    lv_obj_set_pos(g_print_meta, 12, 50);
    lv_obj_set_width(g_print_meta, 436);
    lv_obj_set_style_text_font(g_print_meta, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(g_print_meta, lv_color_hex(0x94A3B8), 0);
    lv_label_set_text(g_print_meta, "Hold knob 0.8s for Wheel Menu (Switch Photo / E-Stop)");

    /* Bottom 5 Action Tiles */
    static const char *tile_txt[DASH_TILES] = {
        LV_SYMBOL_PLAY "\nPrint",
        LV_SYMBOL_CHARGE "\nTemp",
        LV_SYMBOL_SHUFFLE "\nMove",
        LV_SYMBOL_SETTINGS "\nTune",
        LV_SYMBOL_POWER "\nSystem",
    };
    for (int i = 0; i < DASH_TILES; i++) {
        g_tiles[i] = lv_obj_create(g_dash_layer);
        lv_obj_set_pos(g_tiles[i], 10 + i * 93, 176);
        lv_obj_set_size(g_tiles[i], 88, 56);
        lv_obj_set_style_radius(g_tiles[i], 10, 0);
        lv_obj_set_style_pad_all(g_tiles[i], 0, 0);
        lv_obj_remove_flag(g_tiles[i], LV_OBJ_FLAG_SCROLLABLE);

        g_tile_lbls[i] = lv_label_create(g_tiles[i]);
        lv_label_set_text(g_tile_lbls[i], tile_txt[i]);
        lv_obj_set_style_text_align(g_tile_lbls[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(g_tile_lbls[i], &lv_font_montserrat_14, 0);
        lv_obj_center(g_tile_lbls[i]);
    }
    style_dash_tiles();

    /* ---------------- Sub-page List Layer ---------------- */
    g_list_layer = lv_obj_create(g_root);
    lv_obj_set_pos(g_list_layer, 0, 30);
    lv_obj_set_size(g_list_layer, SCREEN_W, SCREEN_H - 30);
    lv_obj_set_style_bg_opa(g_list_layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_list_layer, 0, 0);
    lv_obj_set_style_pad_all(g_list_layer, 0, 0);
    lv_obj_remove_flag(g_list_layer, LV_OBJ_FLAG_SCROLLABLE);

    g_list_title = lv_label_create(g_list_layer);
    lv_obj_set_pos(g_list_title, 14, 6);
    lv_obj_set_style_text_font(g_list_title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(g_list_title, lv_color_hex(0xF59E0B), 0);

    g_list_hint = lv_label_create(g_list_layer);
    lv_obj_set_pos(g_list_hint, 14, 222);
    lv_obj_set_width(g_list_hint, 452);
    lv_obj_set_style_text_font(g_list_hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(g_list_hint, lv_color_hex(0x64748B), 0);

    for (int i = 0; i < VISIBLE_ROWS; i++) {
        g_row_objs[i] = lv_obj_create(g_list_layer);
        lv_obj_set_pos(g_row_objs[i], 12, 30 + i * 37);
        lv_obj_set_size(g_row_objs[i], 456, 33);
        lv_obj_set_style_radius(g_row_objs[i], 8, 0);
        lv_obj_set_style_pad_all(g_row_objs[i], 0, 0);
        lv_obj_remove_flag(g_row_objs[i], LV_OBJ_FLAG_SCROLLABLE);

        g_row_left[i] = lv_label_create(g_row_objs[i]);
        lv_obj_set_pos(g_row_left[i], 12, 7);
        lv_obj_set_width(g_row_left[i], 316);
        lv_label_set_long_mode(g_row_left[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(g_row_left[i], &lv_font_montserrat_14, 0);

        g_row_right[i] = lv_label_create(g_row_objs[i]);
        lv_obj_set_pos(g_row_right[i], 332, 7);
        lv_obj_set_width(g_row_right[i], 112);
        lv_obj_set_style_text_align(g_row_right[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_font(g_row_right[i], &lv_font_montserrat_14, 0);
    }
    lv_obj_add_flag(g_list_layer, LV_OBJ_FLAG_HIDDEN);

    /* ---------------- Confirm Modal Layer ---------------- */
    g_confirm_layer = lv_obj_create(g_root);
    lv_obj_set_pos(g_confirm_layer, 0, 0);
    lv_obj_set_size(g_confirm_layer, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(g_confirm_layer, lv_color_hex(0x050810), 0);
    lv_obj_set_style_bg_opa(g_confirm_layer, 200, 0);
    lv_obj_set_style_border_width(g_confirm_layer, 0, 0);
    lv_obj_remove_flag(g_confirm_layer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *cc = lv_obj_create(g_confirm_layer);
    lv_obj_set_size(cc, 380, 166);
    lv_obj_center(cc);
    lv_obj_set_style_bg_color(cc, lv_color_hex(0x141B2B), 0);
    lv_obj_set_style_border_color(cc, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_style_border_width(cc, 2, 0);
    lv_obj_set_style_radius(cc, 14, 0);
    lv_obj_set_style_pad_all(cc, 0, 0);
    lv_obj_remove_flag(cc, LV_OBJ_FLAG_SCROLLABLE);

    g_confirm_title = lv_label_create(cc);
    lv_obj_set_pos(g_confirm_title, 16, 16);
    lv_obj_set_width(g_confirm_title, 344);
    lv_obj_set_style_text_align(g_confirm_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(g_confirm_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(g_confirm_title, lv_color_hex(0xFFFFFF), 0);

    g_confirm_msg = lv_label_create(cc);
    lv_obj_set_pos(g_confirm_msg, 16, 52);
    lv_obj_set_width(g_confirm_msg, 344);
    lv_obj_set_style_text_align(g_confirm_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(g_confirm_msg, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_confirm_msg, lv_color_hex(0xCBD5E1), 0);

    const char *cbtn_txt[2] = {"Cancel", "Confirm"};
    for (int i = 0; i < 2; i++) {
        g_confirm_btns[i] = lv_obj_create(cc);
        lv_obj_set_pos(g_confirm_btns[i], 36 + i * 164, 108);
        lv_obj_set_size(g_confirm_btns[i], 144, 38);
        lv_obj_set_style_radius(g_confirm_btns[i], 10, 0);
        lv_obj_set_style_pad_all(g_confirm_btns[i], 0, 0);
        lv_obj_remove_flag(g_confirm_btns[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *bl = lv_label_create(g_confirm_btns[i]);
        lv_label_set_text(bl, cbtn_txt[i]);
        lv_obj_set_style_text_font(bl, &lv_font_montserrat_16, 0);
        lv_obj_center(bl);
    }
    lv_obj_add_flag(g_confirm_layer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
}

void klipper_ui_show(void) {
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    set_page(KPAGE_DASH);
    klipper_ui_refresh();
}

void klipper_ui_hide(void) {
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
}

void klipper_ui_refresh(void) {
    klipper_get_state(&g_ks);

    /* Top bar status & dot color */
    uint32_t dot_col = 0xEF4444;
    char st_txt[48];
    if (!g_ks.connected) {
        snprintf(st_txt, sizeof(st_txt), "OFFLINE (%s)", g_ks.host_ip[0] ? g_ks.host_ip : "usb0");
        dot_col = 0xEF4444;
    } else if (strcmp(g_ks.klippy_state, "ready") != 0) {
        snprintf(st_txt, sizeof(st_txt), "KLIPPER: %s", g_ks.klippy_state);
        dot_col = 0xEF4444;
    } else if (strcmp(g_ks.print_state, "printing") == 0) {
        snprintf(st_txt, sizeof(st_txt), "PRINTING  %d%%", (int)lroundf(g_ks.progress * 100.0f));
        dot_col = 0x38BDF8;
    } else if (strcmp(g_ks.print_state, "paused") == 0) {
        snprintf(st_txt, sizeof(st_txt), "PAUSED  %d%%", (int)lroundf(g_ks.progress * 100.0f));
        dot_col = 0xF59E0B;
    } else {
        snprintf(st_txt, sizeof(st_txt), "READY  (%s)", g_ks.host_ip);
        dot_col = 0x22C55E;
    }
    lv_obj_set_style_bg_color(g_status_dot, lv_color_hex(dot_col), 0);
    lv_label_set_text(g_status_lbl, st_txt);

    char cbuf[64];
    snprintf(cbuf, sizeof(cbuf), "X%.1f Y%.1f Z%.2f", g_ks.pos_x, g_ks.pos_y, g_ks.pos_z);
    lv_label_set_text(g_coords_lbl, cbuf);

    /* Dashboard telemetry */
    if (g_page == KPAGE_DASH) {
        char tbuf[32];
        snprintf(tbuf, sizeof(tbuf), "%.1f C", g_ks.extruder_temp);
        lv_label_set_text(g_noz_val, tbuf);
        snprintf(tbuf, sizeof(tbuf), "/ %.0f C", g_ks.extruder_target);
        lv_label_set_text(g_noz_tgt, tbuf);
        lv_bar_set_value(g_noz_bar, (int32_t)lroundf(g_ks.extruder_temp), LV_ANIM_OFF);

        snprintf(tbuf, sizeof(tbuf), "%.1f C", g_ks.bed_temp);
        lv_label_set_text(g_bed_val, tbuf);
        snprintf(tbuf, sizeof(tbuf), "/ %.0f C", g_ks.bed_target);
        lv_label_set_text(g_bed_tgt, tbuf);
        lv_bar_set_value(g_bed_bar, (int32_t)lroundf(g_ks.bed_temp), LV_ANIM_OFF);

        int pct = (int)lroundf(g_ks.progress * 100.0f);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        lv_bar_set_value(g_print_bar, pct, LV_ANIM_OFF);

        char dur[16];
        fmt_duration(g_ks.print_duration, dur, sizeof(dur));
        if (is_printing_or_paused(&g_ks)) {
            lv_label_set_text(g_print_title, g_ks.filename_disp[0] ? g_ks.filename_disp : "Printing...");
            snprintf(tbuf, sizeof(tbuf), "%d%%  %s", pct, dur);
            lv_label_set_text(g_print_time, tbuf);
        } else if (g_ks.connected) {
            if (g_ks.filename_disp[0]) {
                char line[80];
                snprintf(line, sizeof(line), "%s: %s",
                         strcmp(g_ks.print_state, "complete") == 0 ? "Done" : "Last",
                         g_ks.filename_disp);
                lv_label_set_text(g_print_title, line);
            } else {
                lv_label_set_text(g_print_title, "Printer Ready");
            }
            lv_label_set_text(g_print_time, g_ks.homed_axes[0] ? g_ks.homed_axes : "Un-homed");
        } else {
            lv_label_set_text(g_print_title, "Connecting to Moonraker :7125...");
            lv_label_set_text(g_print_time, "Offline");
        }

        char meta[96];
        snprintf(meta, sizeof(meta), "Spd %d%%  |  Flw %d%%  |  Fan %d%%  |  Z-Off %+.2f",
                 (int)lroundf(g_ks.speed_factor * 100.0f),
                 (int)lroundf(g_ks.extrude_factor * 100.0f),
                 (int)lroundf(g_ks.fan_speed * 100.0f),
                 g_ks.z_offset);
        lv_label_set_text(g_print_meta, meta);
    } else if (g_page != KPAGE_CONFIRM) {
        render_list_rows();
    }
}

/* ---------------- Rotary Encoder Event Handler ---------------- */

static int handle_list_click(void) {
    if (g_list_sel < 0 || g_list_sel >= g_row_cnt) return KUI_RET_HANDLED;
    int tag = g_rows[g_list_sel].tag;
    char gcode[96];

    if (tag == 99) {
        set_page(KPAGE_DASH);
        return KUI_RET_HANDLED;
    }

    if (g_page == KPAGE_PRINT) {
        if (is_printing_or_paused(&g_ks)) {
            if (tag == 1) {
                if (strcmp(g_ks.print_state, "paused") == 0) klipper_resume_print();
                else klipper_pause_print();
            } else if (tag == 2) {
                set_page(KPAGE_TUNE);
            } else if (tag == 3) {
                open_confirm(CONFIRM_CANCEL_PRINT, KPAGE_PRINT, "Cancel Print?",
                             "Stop active print job now?", NULL);
            }
        } else if (tag >= 100 && (size_t)(tag - 100) < g_file_cnt) {
            KlipperFile *f = &g_files[tag - 100];
            open_confirm(CONFIRM_START_PRINT, KPAGE_PRINT, "Start Print?", f->display, f->path);
        }
    } else if (g_page == KPAGE_TEMP) {
        if (tag == 1) {
            if (!g_editing) { g_editing = 1; g_edit_val = (int)lroundf(g_ks.extruder_target); }
            else {
                g_editing = 0;
                snprintf(gcode, sizeof(gcode), "M104 S%d", g_edit_val);
                klipper_send_gcode(gcode);
            }
        } else if (tag == 2) {
            if (!g_editing) { g_editing = 1; g_edit_val = (int)lroundf(g_ks.bed_target); }
            else {
                g_editing = 0;
                snprintf(gcode, sizeof(gcode), "M140 S%d", g_edit_val);
                klipper_send_gcode(gcode);
            }
        } else if (tag == 3) {
            klipper_send_gcode("M104 S200\nM140 S60");
        } else if (tag == 4) {
            klipper_send_gcode("M104 S240\nM140 S70");
        } else if (tag == 5) {
            klipper_send_gcode("TURN_OFF_HEATERS");
        }
        render_list_rows();
    } else if (g_page == KPAGE_MOVE) {
        if (tag == 1) {
            klipper_send_gcode("G28");
        } else if (tag == 2) {
            if (g_jog_step < 0.5f) g_jog_step = 1.0f;
            else if (g_jog_step < 5.0f) g_jog_step = 10.0f;
            else if (g_jog_step < 25.0f) g_jog_step = 50.0f;
            else g_jog_step = 0.1f;
        } else if (tag >= 3 && tag <= 6) {
            g_editing = !g_editing;
        } else if (tag == 7) {
            klipper_send_gcode("M84");
        }
        render_list_rows();
    } else if (g_page == KPAGE_TUNE) {
        if (tag == 1) {
            g_editing = !g_editing;
        } else if (tag == 2) {
            if (!g_editing) { g_editing = 1; g_edit_val = (int)lroundf(g_ks.speed_factor * 100.0f); }
            else { g_editing = 0; snprintf(gcode, sizeof(gcode), "M220 S%d", g_edit_val); klipper_send_gcode(gcode); }
        } else if (tag == 3) {
            if (!g_editing) { g_editing = 1; g_edit_val = (int)lroundf(g_ks.extrude_factor * 100.0f); }
            else { g_editing = 0; snprintf(gcode, sizeof(gcode), "M221 S%d", g_edit_val); klipper_send_gcode(gcode); }
        } else if (tag == 4) {
            if (!g_editing) { g_editing = 1; g_edit_val = (int)lroundf(g_ks.fan_speed * 100.0f); }
            else {
                g_editing = 0;
                int pwm = (g_edit_val * 255 + 50) / 100;
                snprintf(gcode, sizeof(gcode), "M106 S%d", pwm);
                klipper_send_gcode(gcode);
            }
        }
        render_list_rows();
    } else if (g_page == KPAGE_SYSTEM) {
        if (tag == 1) return KUI_RET_SWITCH_PHOTO;
        if (tag == 2) { klipper_firmware_restart(); set_page(KPAGE_DASH); }
        if (tag == 3) {
            open_confirm(CONFIRM_ESTOP, KPAGE_SYSTEM, "EMERGENCY STOP?",
                         "Immediately halt all heaters & motors!", NULL);
        }
    }
    return KUI_RET_HANDLED;
}

static void handle_edit_rotate(int dir) {
    int tag = g_rows[g_list_sel].tag;
    char gcode[96];

    if (g_page == KPAGE_TEMP) {
        int max_t = (tag == 1) ? 260 : 110;
        g_edit_val += dir * 5;
        if (g_edit_val < 0) g_edit_val = 0;
        if (g_edit_val > max_t) g_edit_val = max_t;
    } else if (g_page == KPAGE_MOVE) {
        float d = (float)dir * g_jog_step;
        if (tag == 3)      snprintf(gcode, sizeof(gcode), "G91\nG1 X%.2f F3000\nG90", d);
        else if (tag == 4) snprintf(gcode, sizeof(gcode), "G91\nG1 Y%.2f F3000\nG90", d);
        else if (tag == 5) snprintf(gcode, sizeof(gcode), "G91\nG1 Z%.2f F600\nG90", d);
        else if (tag == 6 && g_ks.can_extrude) snprintf(gcode, sizeof(gcode), "M83\nG1 E%.2f F300", d);
        else return;
        klipper_send_gcode(gcode);
    } else if (g_page == KPAGE_TUNE) {
        if (tag == 1) {
            snprintf(gcode, sizeof(gcode), "SET_GCODE_OFFSET Z_ADJUST=%+.3f MOVE=1", (float)dir * 0.02f);
            klipper_send_gcode(gcode);
        } else if (tag == 2 || tag == 3) {
            g_edit_val += dir * 5;
            if (g_edit_val < 10) g_edit_val = 10;
            if (g_edit_val > 250) g_edit_val = 250;
        } else if (tag == 4) {
            g_edit_val += dir * 10;
            if (g_edit_val < 0) g_edit_val = 0;
            if (g_edit_val > 100) g_edit_val = 100;
        }
    }
    render_list_rows();
}

int klipper_ui_handle_event(int ev) {
    if (ev == KUI_EV_NONE) return KUI_RET_HANDLED;

    if (g_page == KPAGE_CONFIRM) {
        if (ev == KUI_EV_ROT_CW || ev == KUI_EV_ROT_CCW) {
            g_confirm_sel = 1 - g_confirm_sel;
            render_confirm_btns();
        } else if (ev == KUI_EV_LONG_PRESS) {
            set_page(g_confirm_return_page);
        } else if (ev == KUI_EV_CLICK) {
            if (g_confirm_sel == 1) {
                if (g_confirm_act == CONFIRM_START_PRINT && g_confirm_file[0]) {
                    klipper_start_print(g_confirm_file);
                    set_page(KPAGE_DASH);
                    return KUI_RET_HANDLED;
                } else if (g_confirm_act == CONFIRM_CANCEL_PRINT) {
                    klipper_cancel_print();
                    set_page(KPAGE_DASH);
                    return KUI_RET_HANDLED;
                } else if (g_confirm_act == CONFIRM_ESTOP) {
                    klipper_emergency_stop();
                    set_page(KPAGE_DASH);
                    return KUI_RET_HANDLED;
                }
            }
            set_page(g_confirm_return_page);
        }
        return KUI_RET_HANDLED;
    }

    if (g_page == KPAGE_DASH) {
        if (ev == KUI_EV_ROT_CW) {
            g_dash_sel = (g_dash_sel + 1) % DASH_TILES;
            style_dash_tiles();
        } else if (ev == KUI_EV_ROT_CCW) {
            g_dash_sel = (g_dash_sel == 0) ? (DASH_TILES - 1) : (g_dash_sel - 1);
            style_dash_tiles();
        } else if (ev == KUI_EV_CLICK) {
            if (g_dash_sel == 0) set_page(KPAGE_PRINT);
            else if (g_dash_sel == 1) set_page(KPAGE_TEMP);
            else if (g_dash_sel == 2) set_page(KPAGE_MOVE);
            else if (g_dash_sel == 3) set_page(KPAGE_TUNE);
            else if (g_dash_sel == 4) set_page(KPAGE_SYSTEM);
        } else if (ev == KUI_EV_LONG_PRESS) {
            return KUI_RET_OPEN_WHEEL;
        }
        return KUI_RET_HANDLED;
    }

    /* Sub-page navigation */
    if (ev == KUI_EV_LONG_PRESS) {
        if (g_editing) {
            g_editing = 0;
            render_list_rows();
        } else {
            set_page(KPAGE_DASH);
        }
        return KUI_RET_HANDLED;
    }

    if (g_editing) {
        if (ev == KUI_EV_ROT_CW) handle_edit_rotate(+1);
        else if (ev == KUI_EV_ROT_CCW) handle_edit_rotate(-1);
        else if (ev == KUI_EV_CLICK) return handle_list_click();
        return KUI_RET_HANDLED;
    }

    if (ev == KUI_EV_ROT_CW && g_row_cnt > 0) {
        g_list_sel = (g_list_sel + 1) % g_row_cnt;
        render_list_rows();
    } else if (ev == KUI_EV_ROT_CCW && g_row_cnt > 0) {
        g_list_sel = (g_list_sel == 0) ? (g_row_cnt - 1) : (g_list_sel - 1);
        render_list_rows();
    } else if (ev == KUI_EV_CLICK) {
        return handle_list_click();
    }
    return KUI_RET_HANDLED;
}
