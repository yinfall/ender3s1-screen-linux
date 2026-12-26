// SPDX-License-Identifier: GPL-2.0-or-later
// Portrait 272x480 LVGL v9.2 Single-Knob Marlin Control UI for Ender-3 S1 F1C100s
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "lvgl.h"
#include "han14.h"
#include "web_server.h"

int display_init(void);
int display_get_flip(void);
void display_set_flip(int flip);

enum { UI_W = 272, UI_H = 480 };
enum { IDLE, OPENING, SELECTED, PRINTING, PAUSED, FINISHING, BUSY, FAILED, OFFLINE };

enum {
    ACT_START = 1,
    ACT_PAUSE = 2,
    ACT_RESUME = 3,
    ACT_CANCEL = 4,
    ACT_GCODE = 5,
    ACT_SET_HOTEND = 6,
    ACT_SET_BED = 7,
    ACT_SET_FAN = 8,
    ACT_SET_FEEDRATE = 9,
    ACT_SET_FLOW = 10,
    ACT_BABYSTEP_Z = 11,
    ACT_SET_LEVELING = 12,
    ACT_COOLDOWN = 13,
    ACT_USER_CONFIRM = 14,
    ACT_QUICK_STOP = 15,
    ACT_ESTOP = 16,
    ACT_SD_LIST = 17,
    ACT_START_LOCAL = 18,
    ACT_START_AT = 19,
    ACT_FLASH_MCU = 20
};

enum {
    FLAG2_SD_MOUNTED   = 1 << 0,
    FLAG2_LOCAL_SD_JOB = 1 << 1,
    FLAG2_LINK_PAUSED  = 1 << 2,
    FLAG2_REL_E        = 1 << 3,
    FLAG2_REL_XYZ      = 1 << 4,
    FLAG2_MCU_FLASHING = 1 << 5
};

enum {
    FLAG_HOMED_X     = 1 << 0,
    FLAG_HOMED_Y     = 1 << 1,
    FLAG_HOMED_Z     = 1 << 2,
    FLAG_ABL_ACTIVE  = 1 << 3,
    FLAG_ABL_VALID   = 1 << 4,
    FLAG_WAIT_USER   = 1 << 5,
    FLAG_CAN_EXTRUDE = 1 << 6,
    FLAG_QUEUE_BUSY  = 1 << 7,
    FLAG_HOMED_ALL   = FLAG_HOMED_X | FLAG_HOMED_Y | FLAG_HOMED_Z
};

typedef enum {
    PAGE_DASH = 0,
    PAGE_PRINTING,
    PAGE_MEDIA,
    PAGE_FILES,
    PAGE_TEMP,
    PAGE_MOVE,
    PAGE_LEVEL,
    PAGE_ZOFFSET,
    PAGE_TRAMMING,
    PAGE_FILAMENT,
    PAGE_TUNE,
    PAGE_SYSTEM,
    PAGE_MCU_FW,
    PAGE_USB
} Page;

typedef enum {
    MEDIA_VIRTUAL = 0,
    MEDIA_MCU_SD,
    MEDIA_USB
} PrintMedia;

typedef enum {
    CONFIRM_NONE = 0,
    CONFIRM_START_PRINT,
    CONFIRM_CANCEL_PRINT,
    CONFIRM_FACTORY_RESET,
    CONFIRM_PID_HOTEND,
    CONFIRM_PID_BED,
    CONFIRM_USB_RAW,
    CONFIRM_PLR,
    CONFIRM_FLASH_MCU,
    CONFIRM_ESTOP
} ConfirmKind;

typedef enum {
    PLR_IDLE = 0,
    PLR_HEAT,
    PLR_HOME_XY,
    PLR_SYNC,
    PLR_START
} PlrStep;

typedef enum {
    USB_UNKNOWN = 0,
    USB_OFF,
    USB_SERIAL,
    USB_NET_NCM,
    USB_NET_RNDIS,
    USB_UDISK_BOOT,
    USB_UDISK_RAW,
    USB_HOST
} UsbMode;

enum {
    MAX_FILES = 128,
    MAX_ROWS = 140,
    VISIBLE_ROWS = 7,
    DASH_TILES = 8,
    PRINT_BTNS = 3,
    MAX_USB_DEVS = 8,
    EVENT_PAYLOAD_BYTES = 96
};

typedef struct {
    char name[48];
    char tag[20];
} UsbDevInfo;

#include "file_list.h"

typedef struct {
    uint8_t state;
    uint8_t percent;
    int16_t nozzle_temp;   // 0.1 C
    int16_t nozzle_target; // 1 C
    int16_t bed_temp;      // 0.1 C
    int16_t bed_target;    // 1 C
    int32_t pos_x;         // 0.01 mm
    int32_t pos_y;         // 0.01 mm
    int32_t pos_z;         // 0.01 mm
    int16_t z_offset;      // 0.01 mm
    uint16_t feedrate;     // %
    uint16_t flowrate;     // %
    uint8_t fan_speed;     // 0..255
    uint8_t flags;
    uint32_t elapsed_s;
    uint32_t cmd_sdpos;
    int32_t pos_e;         // 0.01 mm
    uint8_t flags2;
    uint8_t sd_entry_idx;
    uint16_t sd_entry_count;
    uint32_t sd_entry_size;
    uint32_t job_filesize;
    char sd_name[40];
} Telemetry;

typedef struct {
    int valid;
    char file[97];
    uint32_t size;
    uint32_t pos;
    int32_t z_cmm;
    int32_t e_cmm;
    int16_t noz;
    int16_t bed;
    uint8_t fan;
    uint16_t fr;
    uint16_t fl;
    uint8_t abl;
    uint8_t rel_e;
    uint8_t rel_xyz;
} PlrRecord;

typedef struct {
    char left[104];
    char right[24];
    int tag;
    uint8_t editable;
    uint8_t danger;
} ListRow;

// Connection & session state
static int g_channel;
static const char *g_root;
static uint8_t g_session[4];
static char g_opened[97];
static Telemetry g_tel;

// Files across 3 media
static FileEntry g_files[MAX_FILES];
static int g_file_count;
static FileEntry g_mcu_files[MAX_FILES];
static int g_mcu_file_count;
static int g_mcu_scanning;
static char g_local_opened[48];
static FileEntry g_usb_files[MAX_FILES];
static int g_usb_file_count;
static int g_usb_mounted;
static FileEntry g_fw_files[32];
static int g_fw_file_count;
static int g_selected_fw;
static uint32_t g_last_ota_poll = 0;
static PrintMedia g_media = MEDIA_VIRTUAL;
static FileEntry g_selected_file; // A rescan must not change the confirmed filename.

// Screen-side Power-Loss Recovery (PLR)
static char g_plr_path[256];
static PlrRecord g_plr;
static PlrStep g_plr_step = PLR_IDLE;
static uint32_t g_plr_step_ts = 0;
static uint32_t g_plr_last_save_ms = 0;
static uint32_t g_plr_last_pos = 0;
static int32_t g_plr_last_z = INT32_MIN;
static int g_plr_prompted = 0;

// UI navigation state
static Page g_page = PAGE_DASH;
static int g_dash_sel = 0;
static int g_print_sel = 0;
static int g_list_sel = 0;
static int g_list_top = 0;
static int g_editing = 0;
static int g_edit_val = 0;
static int g_jog_step_idx = 1;    // 0: 0.1, 1: 1.0, 2: 10.0 mm
static int g_zstep_idx = 1;       // 0: 0.01, 1: 0.05, 2: 0.10 mm
static ConfirmKind g_confirm = CONFIRM_NONE;
static int g_confirm_sel = 0;

static ListRow g_rows[MAX_ROWS];
static int g_row_count = 0;

// Toast feedback in footer bar
static char g_toast[64];
static uint32_t g_toast_until = 0;

// USB OTG / Gadget & WiFi live state
static UsbMode g_usb_mode = USB_UNKNOWN;
static UsbDevInfo g_usb_devs[MAX_USB_DEVS];
static int g_usb_dev_count = 0;
static uint32_t g_last_usb_poll = 0;
static uint32_t g_usb_busy_until = 0;
static char g_wifi_state[20];
static char g_wifi_ssid[40];
static char g_wifi_ip[24];
static char g_wifi_rssi[16];
static uint8_t g_wifi_bars;
static typeof(((WebSnapshot *)0)->diagnostics) g_diag;
static int g_usb_host_hs = 0; // 0 = 12M (FS default), 1 = 480M (HS)
static int g_usb_dev_hs = 1;  // 1 = 480M (HS default), 0 = 12M (FS)

// Thread-safe bridge between main UI loop and embedded HTTP/OrcaSlicer server
static pthread_mutex_t g_web_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_web_files_dirty = 0;
static volatile int g_web_plr_req = 0; // 1 = resume, 2 = discard

// Persistent LVGL widgets
static lv_obj_t *w_dot, *w_state, *w_grid[9], *w_bars[4], *w_network, *w_no_mesh;
static lv_obj_t *w_noz_val, *w_noz_tgt, *w_noz_bar;
static lv_obj_t *w_bed_val, *w_bed_tgt, *w_bed_bar;
static lv_obj_t *w_coord_lbl, *w_fan_lbl;
static lv_obj_t *w_hint;

// Content layers
static lv_obj_t *w_offline_layer, *w_offline_card, *w_offline_ico, *w_offline_ttl, *w_offline_msg;
static char g_last_fault[104];
static lv_obj_t *w_dash_layer;
static lv_obj_t *w_tiles[DASH_TILES], *w_tile_ico[DASH_TILES], *w_tile_lbl[DASH_TILES], *w_tile_sub[DASH_TILES];
static lv_obj_t *w_wait_banner, *w_wait_lbl;

static lv_obj_t *w_print_layer;
static lv_obj_t *w_print_file, *w_print_arc, *w_print_pct, *w_print_time, *w_print_meta;
static lv_obj_t *w_print_btns[PRINT_BTNS], *w_print_btn_lbls[PRINT_BTNS];

static lv_obj_t *w_list_layer, *w_list_title, *w_list_scroll;
static lv_obj_t *w_row_box[VISIBLE_ROWS], *w_row_l[VISIBLE_ROWS], *w_row_r[VISIBLE_ROWS];

static lv_obj_t *w_confirm_layer, *w_confirm_title, *w_confirm_msg;
static lv_obj_t *w_confirm_btns[2], *w_confirm_lbls[2];

static uint32_t millis(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)t.tv_sec * 1000u + (uint32_t)(t.tv_nsec / 1000000);
}

static uint16_t get16u(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static int16_t get16s(const uint8_t *p) {
    return (int16_t)get16u(p);
}

static uint32_t get32u(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int32_t get32s(const uint8_t *p) {
    return (int32_t)get32u(p);
}

static int is_job_state(uint8_t s) {
    return s == OPENING || s == SELECTED || s == PRINTING || s == PAUSED || s == FINISHING;
}

static void show_toast(const char *msg) {
    snprintf(g_toast, sizeof g_toast, "%s", msg);
    g_toast_until = millis() + 2500u;
}

static void send_action_raw(uint8_t act, const void *pay, size_t len) {
    if (g_tel.state == OFFLINE || len > 100) return;
    uint8_t msg[5 + 100];
    memcpy(msg, g_session, 4);
    msg[4] = act;
    if (len && pay) memcpy(msg + 5, pay, len);
    send(g_channel, msg, 5 + len, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void send_start_at(uint32_t offset, const char *name) {
    size_t n = strlen(name);
    if (!n || n > 96) return;
    uint8_t pay[4 + 96];
    pay[0] = (uint8_t)(offset & 0xFF);
    pay[1] = (uint8_t)((offset >> 8) & 0xFF);
    pay[2] = (uint8_t)((offset >> 16) & 0xFF);
    pay[3] = (uint8_t)((offset >> 24) & 0xFF);
    memcpy(pay + 4, name, n);
    send_action_raw(ACT_START_AT, pay, 4 + n);
}

static void send_action_none(uint8_t act) {
    send_action_raw(act, NULL, 0);
}

static void send_action_u8(uint8_t act, uint8_t val) {
    send_action_raw(act, &val, 1);
}

static void send_action_i16(uint8_t act, int16_t val) {
    uint8_t b[2] = { (uint8_t)(val & 0xFF), (uint8_t)(((uint16_t)val) >> 8) };
    send_action_raw(act, b, 2);
}

static void send_gcode(const char *cmd, const char *toast) {
    size_t n = strlen(cmd);
    if (!n || n > 63) return;
    send_action_raw(ACT_GCODE, cmd, n);
    if (toast) show_toast(toast);
}

static int scan_dir_files(const char *dirpath, FileEntry *out, int max_n) {
    return list_dir_ext(dirpath, ".gcode", 92, out, max_n);
}

static void scan_files(void) {
    g_file_count = scan_dir_files(g_root, g_files, MAX_FILES);
}

static void scan_fw_files(void) {
    g_fw_file_count = 0;
    DIR *dir = opendir("/mnt/cache/FIRMWARE");
    if (!dir) return;
    struct dirent *e;
    while (g_fw_file_count < 32 && (e = readdir(dir))) {
        const char *name = e->d_name;
        size_t n = strlen(name);
        struct stat st;
        if (n <= 4 || n > 90 || *name == '.' || strcasecmp(name + n - 4, ".bin")
            || fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW)
            || !S_ISREG(st.st_mode) || st.st_nlink != 1) continue;
        memcpy(g_fw_files[g_fw_file_count].name, name, n + 1);
        g_fw_files[g_fw_file_count].dos[0] = 0;
        g_fw_files[g_fw_file_count].size = (uint32_t)(st.st_size > UINT32_MAX ? UINT32_MAX : st.st_size);
        g_fw_file_count++;
    }
    closedir(dir);
    qsort(g_fw_files, (size_t)g_fw_file_count, sizeof g_fw_files[0], compare_files);
}

static void trigger_mcu_flash(const char *leaf_name) {
    char vpath[100];
    snprintf(vpath, sizeof vpath, "fw/%.90s", leaf_name);
    send_action_raw(ACT_FLASH_MCU, vpath, strlen(vpath));
    show_toast("MCU OTA: Sending firmware...");
}

static int read_sysfs_line(const char *path, char *out, size_t sz);

static void poll_ota_request(void) {
    if (g_tel.state != IDLE || (g_tel.flags2 & FLAG2_MCU_FLASHING)) return;
    char req[96];
    if (read_sysfs_line("/tmp/ota_mcu.req", req, sizeof req) <= 4) return;
    unlink("/tmp/ota_mcu.req");
    size_t n = strlen(req);
    if (n > 4 && n <= 90 && req[0] != '.' && !strchr(req, '/') && !strcasecmp(req + n - 4, ".bin")) {
        trigger_mcu_flash(req);
    }
}

static void scan_usb_drive(int try_mount) {
    if (try_mount && access("/usr/bin/usbmode", X_OK) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) {
                dup2(nul, 0); dup2(nul, 1); dup2(nul, 2);
                if (nul > 2) close(nul);
            }
            execl("/usr/bin/usbmode", "usbmode", "mount-usb", (char *)NULL);
            _exit(127);
        }
        if (pid > 0) usleep(180000); // brief wait for mount-usb
    }
    FILE *fp = fopen("/proc/mounts", "r");
    g_usb_mounted = 0;
    if (fp) {
        char line[256];
        while (fgets(line, sizeof line, fp)) {
            if (strstr(line, " /mnt/usb ")) { g_usb_mounted = 1; break; }
        }
        fclose(fp);
    }
    g_usb_file_count = g_usb_mounted ? scan_dir_files("/mnt/usb", g_usb_files, MAX_FILES) : 0;
}

static void request_mcu_sd_list(void) {
    g_mcu_file_count = 0;
    g_mcu_scanning = 1;
    send_action_i16(ACT_SD_LIST, 0);
}

static void plr_init_path(void) {
    const char *slash = strrchr(g_root, '/');
    if (slash && slash > g_root) {
        size_t dlen = (size_t)(slash - g_root);
        if (dlen > sizeof(g_plr_path) - 16) dlen = sizeof(g_plr_path) - 16;
        memcpy(g_plr_path, g_root, dlen);
        snprintf(g_plr_path + dlen, sizeof(g_plr_path) - dlen, "/plr.state");
    } else {
        snprintf(g_plr_path, sizeof g_plr_path, "plr.state");
    }
}

static void plr_clear(void) {
    if (g_plr_path[0]) unlink(g_plr_path);
    memset(&g_plr, 0, sizeof g_plr);
    g_plr_step = PLR_IDLE;
    g_plr_last_pos = 0;
    g_plr_last_z = INT32_MIN;
}

static int plr_verify_file(const char *name, uint32_t expected_size) {
    char full[256];
    struct stat st;
    if (!strncmp(name, "usb/", 4))
        snprintf(full, sizeof full, "/mnt/usb/%.96s", name + 4);
    else
        snprintf(full, sizeof full, "%.140s/%.96s", g_root, name);
    return stat(full, &st) == 0 && S_ISREG(st.st_mode) && (uint32_t)st.st_size == expected_size;
}

static void plr_load(void) {
    memset(&g_plr, 0, sizeof g_plr);
    FILE *fp = fopen(g_plr_path, "r");
    if (!fp) return;
    char line[160];
    while (fgets(line, sizeof line, fp)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!strncmp(line, "file=", 5)) snprintf(g_plr.file, sizeof g_plr.file, "%.96s", line + 5);
        else if (!strncmp(line, "size=", 5)) g_plr.size = (uint32_t)strtoul(line + 5, NULL, 10);
        else if (!strncmp(line, "pos=", 4)) g_plr.pos = (uint32_t)strtoul(line + 4, NULL, 10);
        else if (!strncmp(line, "z=", 2)) g_plr.z_cmm = (int32_t)strtol(line + 2, NULL, 10);
        else if (!strncmp(line, "e=", 2)) g_plr.e_cmm = (int32_t)strtol(line + 2, NULL, 10);
        else if (!strncmp(line, "noz=", 4)) g_plr.noz = (int16_t)atoi(line + 4);
        else if (!strncmp(line, "bed=", 4)) g_plr.bed = (int16_t)atoi(line + 4);
        else if (!strncmp(line, "fan=", 4)) g_plr.fan = (uint8_t)atoi(line + 4);
        else if (!strncmp(line, "fr=", 3)) g_plr.fr = (uint16_t)atoi(line + 3);
        else if (!strncmp(line, "fl=", 3)) g_plr.fl = (uint16_t)atoi(line + 3);
        else if (!strncmp(line, "abl=", 4)) g_plr.abl = (uint8_t)atoi(line + 4);
        else if (!strncmp(line, "rel_e=", 6)) g_plr.rel_e = (uint8_t)atoi(line + 6);
        else if (!strncmp(line, "rel_xyz=", 8)) g_plr.rel_xyz = (uint8_t)atoi(line + 8);
    }
    fclose(fp);
    if (g_plr.file[0] && g_plr.size > 0 && g_plr.pos > 0 && g_plr.pos < g_plr.size) {
        if (!strncmp(g_plr.file, "usb/", 4)) scan_usb_drive(1);
        if (plr_verify_file(g_plr.file, g_plr.size)) {
            if (!g_plr.fr) g_plr.fr = 100;
            if (!g_plr.fl) g_plr.fl = 100;
            g_plr.valid = 1;
        }
    }
}

static void plr_save_if_needed(uint32_t now) {
    if (g_tel.state != PRINTING || (g_tel.flags2 & FLAG2_LOCAL_SD_JOB)) return;
    if (!*g_opened || g_tel.cmd_sdpos == 0 || g_tel.job_filesize == 0) return;
    if (g_tel.cmd_sdpos >= g_tel.job_filesize) return;

    int z_changed = (g_tel.pos_z != g_plr_last_z);
    int time_due = (now - g_plr_last_save_ms >= 5000u) && (g_tel.cmd_sdpos != g_plr_last_pos);
    if (!z_changed && !time_due) return;

    char tmp[272];
    snprintf(tmp, sizeof tmp, "%.255s.tmp", g_plr_path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    char body[320];
    int len = snprintf(body, sizeof body,
        "file=%s\nsize=%u\npos=%u\nz=%d\ne=%d\nnoz=%d\nbed=%d\nfan=%u\nfr=%u\nfl=%u\nabl=%u\nrel_e=%u\nrel_xyz=%u\n",
        g_opened, (unsigned)g_tel.job_filesize, (unsigned)g_tel.cmd_sdpos,
        (int)g_tel.pos_z, (int)g_tel.pos_e,
        (int)g_tel.nozzle_target, (int)g_tel.bed_target, (unsigned)g_tel.fan_speed,
        (unsigned)g_tel.feedrate, (unsigned)g_tel.flowrate,
        (unsigned)((g_tel.flags & FLAG_ABL_ACTIVE) ? 1 : 0),
        (unsigned)((g_tel.flags2 & FLAG2_REL_E) ? 1 : 0),
        (unsigned)((g_tel.flags2 & FLAG2_REL_XYZ) ? 1 : 0));
    if (len > 0 && write(fd, body, (size_t)len) == (ssize_t)len) {
        fsync(fd);
        close(fd);
        rename(tmp, g_plr_path);
        g_plr_last_save_ms = now;
        g_plr_last_pos = g_tel.cmd_sdpos;
        g_plr_last_z = g_tel.pos_z;
    } else {
        close(fd);
        unlink(tmp);
    }
}

static void plr_start_recovery(void) {
    if (!g_plr.valid) return;
    g_plr_step = PLR_HEAT;
    g_plr_step_ts = millis();
    if (g_plr.bed > 0) send_action_i16(ACT_SET_BED, g_plr.bed);
    if (g_plr.noz > 0) send_action_i16(ACT_SET_HOTEND, g_plr.noz);
    send_action_i16(ACT_SET_FEEDRATE, (int16_t)g_plr.fr);
    send_action_i16(ACT_SET_FLOW, (int16_t)g_plr.fl);
    show_toast("PLR: Heating bed & nozzle...");
}

static void plr_tick(uint32_t now) {
    if (g_plr_step == PLR_IDLE || g_tel.state == OFFLINE) return;
    if (g_plr_step == PLR_HEAT) {
        int bed_ok = (g_plr.bed <= 0) || (g_tel.bed_temp >= (g_plr.bed - 3) * 10);
        int noz_ok = (g_plr.noz <= 0) || (g_tel.nozzle_temp >= (g_plr.noz - 3) * 10);
        if (bed_ok && noz_ok && now - g_plr_step_ts >= 400u) {
            send_gcode("G90\nG28 X Y", "PLR: Homing X/Y (keeping Z)...");
            g_plr_step = PLR_HOME_XY;
            g_plr_step_ts = now;
        }
    } else if (g_plr_step == PLR_HOME_XY) {
        int xy_homed = (g_tel.flags & (FLAG_HOMED_X | FLAG_HOMED_Y)) == (FLAG_HOMED_X | FLAG_HOMED_Y);
        int idle_q = !(g_tel.flags & FLAG_QUEUE_BUSY);
        if (xy_homed && idle_q && now - g_plr_step_ts >= 800u) {
            char cmd[64];
            snprintf(cmd, sizeof cmd, "G92 Z%.2f E%.2f\n%s\n%s",
                     g_plr.z_cmm / 100.0, g_plr.e_cmm / 100.0,
                     g_plr.rel_e ? "M83" : "M82",
                     g_plr.rel_xyz ? "G91" : "G90");
            send_gcode(cmd, "PLR: Restoring Z/E & fan...");
            send_action_u8(ACT_SET_FAN, g_plr.fan);
            if (g_plr.abl) send_action_u8(ACT_SET_LEVELING, 1);
            g_plr_step = PLR_SYNC;
            g_plr_step_ts = now;
        }
    } else if (g_plr_step == PLR_SYNC) {
        if (!(g_tel.flags & FLAG_QUEUE_BUSY) && now - g_plr_step_ts >= 500u) {
            send_start_at(g_plr.pos, g_plr.file);
            g_plr_step = PLR_START;
            g_plr_step_ts = now;
            show_toast("PLR: Resuming print...");
        }
    } else if (g_plr_step == PLR_START) {
        if (is_job_state(g_tel.state) || now - g_plr_step_ts >= 5000u) {
            g_plr_step = PLR_IDLE;
        }
    }
}

static void fmt_size(uint32_t bytes, char *out, size_t sz) {
    if (bytes >= 1024u * 1024u)
        snprintf(out, sz, "%.1fM", (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024u)
        snprintf(out, sz, "%uK", (unsigned)((bytes + 512u) / 1024u));
    else
        snprintf(out, sz, "%uB", (unsigned)bytes);
}

static void fmt_duration(uint32_t secs, char *out, size_t sz) {
    unsigned h = (unsigned)(secs / 3600u);
    unsigned m = (unsigned)((secs % 3600u) / 60u);
    unsigned s = (unsigned)(secs % 60u);
    if (h > 0) snprintf(out, sz, "%u:%02u:%02u", h, m, s);
    else snprintf(out, sz, "%02u:%02u", m, s);
}

static int clamp_int(int v, int lo, int hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

static int fan_pct(void) {
    return ((int)g_tel.fan_speed * 100 + 127) / 255;
}

static int read_sysfs_line(const char *path, char *out, size_t sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, sz - 1);
    close(fd);
    if (n <= 0) return -1;
    out[n] = 0;
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
        out[--n] = 0;
    return (int)n;
}

static const char *usb_class_tag(const char *devdir, const char *vid, const char *pid) {
    char p[600], cls[16];
    snprintf(p, sizeof p, "%.280s/bDeviceClass", devdir);
    if (read_sysfs_line(p, cls, sizeof cls) > 0 && strcmp(cls, "00") != 0) {
        if (!strcmp(cls, "09")) return "HUB";
        if (!strcmp(cls, "02")) return "CDC";
        if (!strcmp(cls, "e0")) return "WIRELESS";
    }
    DIR *d = opendir(devdir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strchr(e->d_name, ':')) continue;
            snprintf(p, sizeof p, "%.280s/%.255s/bInterfaceClass", devdir, e->d_name);
            if (read_sysfs_line(p, cls, sizeof cls) > 0) {
                closedir(d);
                if (!strcmp(cls, "08")) return "STORAGE";
                if (!strcmp(cls, "03")) return "HID";
                if (!strcmp(cls, "02") || !strcmp(cls, "0a")) return "SERIAL";
                if (!strcmp(cls, "09")) return "HUB";
                if (!strcmp(cls, "0e")) return "VIDEO";
                if (!strcmp(cls, "01")) return "AUDIO";
                if (!strcmp(cls, "ff")) {
                    if (!strcmp(vid, "0bda") && (!strncmp(pid, "817", 3) || !strcmp(pid, "018a") || !strcmp(pid, "818a")))
                        return "WIFI";
                    if (!strcmp(vid, "1a86") || !strcmp(vid, "0403") || !strcmp(vid, "10c4"))
                        return "SERIAL";
                    return "VENDOR";
                }
                break;
            }
        }
        closedir(d);
    }
    (void)pid;
    return "USB";
}

static void scan_usb_host_devices(void) {
    g_usb_dev_count = 0;
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return;
    struct dirent *e;
    while (g_usb_dev_count < MAX_USB_DEVS && (e = readdir(d))) {
        const char *dn = e->d_name;
        if (*dn == '.' || strchr(dn, ':')) continue;
        char dirp[288], path[320], vid[16], pid[16], prod[64], mfg[64];
        snprintf(dirp, sizeof dirp, "/sys/bus/usb/devices/%.255s", dn);
        snprintf(path, sizeof path, "%s/idVendor", dirp);
        if (read_sysfs_line(path, vid, sizeof vid) <= 0) continue;
        if (!strcmp(vid, "1d6b")) continue; // Skip Linux root hub
        snprintf(path, sizeof path, "%s/idProduct", dirp);
        if (read_sysfs_line(path, pid, sizeof pid) <= 0) snprintf(pid, sizeof pid, "0000");

        snprintf(path, sizeof path, "%s/product", dirp);
        if (read_sysfs_line(path, prod, sizeof prod) <= 0 || !*prod) {
            snprintf(path, sizeof path, "%s/manufacturer", dirp);
            if (read_sysfs_line(path, mfg, sizeof mfg) > 0 && *mfg)
                snprintf(prod, sizeof prod, "%s", mfg);
            else
                snprintf(prod, sizeof prod, "%s:%s", vid, pid);
        }
        const char *tag = usb_class_tag(dirp, vid, pid);
        snprintf(g_usb_devs[g_usb_dev_count].name, sizeof g_usb_devs[0].name, "%.47s", prod);
        snprintf(g_usb_devs[g_usb_dev_count].tag, sizeof g_usb_devs[0].tag, "%s", tag);
        g_usb_dev_count++;
    }
    closedir(d);
}

static void poll_wifi_state(void) {
    g_wifi_state[0] = 0;
    g_wifi_ssid[0] = 0;
    g_wifi_ip[0] = 0;
    g_wifi_rssi[0] = 0;
    FILE *fp = fopen("/tmp/wifi.state", "r");
    if (!fp) return;
    char line[128];
    while (fgets(line, sizeof line, fp)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!strncmp(line, "state=", 6)) snprintf(g_wifi_state, sizeof g_wifi_state, "%.19s", line + 6);
        else if (!strncmp(line, "ssid=", 5) && line[5]) snprintf(g_wifi_ssid, sizeof g_wifi_ssid, "%.39s", line + 5);
        else if (!strncmp(line, "saved_ssid=", 11) && !g_wifi_ssid[0]) snprintf(g_wifi_ssid, sizeof g_wifi_ssid, "%.39s", line + 11);
        else if (!strncmp(line, "ip=", 3)) snprintf(g_wifi_ip, sizeof g_wifi_ip, "%.23s", line + 3);
        else if (!strncmp(line, "rssi=", 5)) snprintf(g_wifi_rssi, sizeof g_wifi_rssi, "%.15s", line + 5);
    }
    fclose(fp);
}

static uint8_t signal_bars(const char *text, uint8_t previous) {
    char *end;
    long dbm = strtol(text, &end, 10);
    if (*end || dbm >= 0 || dbm < -120) return 0;
    const int cuts[] = { -75, -67, -55 };
    unsigned level = 1;
    for (unsigned i = 0; i < 3; i++)
        if (dbm >= cuts[i] - (previous > i + 1 ? 2 : 0)) ++level;
    return level;
}

static void read_usb_state(void) {
    poll_wifi_state();
    g_wifi_bars = !strcmp(g_wifi_state, "CONNECTED") ? signal_bars(g_wifi_rssi, g_wifi_bars) : 0;
    g_usb_mode = USB_OFF;
    char buf[64];

    if (read_sysfs_line("/sys/module/musb_hdrc/parameters/host_fullspeed", buf, sizeof buf) > 0) {
        g_usb_host_hs = (buf[0] == 'N' || buf[0] == 'n' || buf[0] == '0') ? 1 : 0;
    }
    if (read_sysfs_line("/sys/module/musb_hdrc/parameters/device_fullspeed", buf, sizeof buf) > 0) {
        g_usb_dev_hs = (buf[0] == 'Y' || buf[0] == 'y' || buf[0] == '1') ? 0 : 1;
    }

    // Check MUSB OTG controller mode first
    DIR *soc = opendir("/sys/devices/platform/soc/1c13000.usb");
    if (soc) {
        struct dirent *e;
        while ((e = readdir(soc))) {
            if (strncmp(e->d_name, "musb-hdrc.", 10) != 0) continue;
            char p[320];
            snprintf(p, sizeof p, "/sys/devices/platform/soc/1c13000.usb/%.255s/mode", e->d_name);
            if (read_sysfs_line(p, buf, sizeof buf) > 0) {
                if (!strncmp(buf, "a_", 2) || strstr(buf, "host")) {
                    g_usb_mode = USB_HOST;
                }
            }
            break;
        }
        closedir(soc);
    }

    if (g_usb_mode == USB_HOST) {
        scan_usb_host_devices();
        return;
    }

    g_usb_dev_count = 0;
    struct stat st;
    // Check composite functions (NCM/RNDIS/Storage) BEFORE standalone acm.usb0!
    if (stat("/sys/kernel/config/usb_gadget/g1/configs/c.1/ncm.usb0", &st) == 0) {
        g_usb_mode = USB_NET_NCM;
    } else if (stat("/sys/kernel/config/usb_gadget/g1/configs/c.1/rndis.usb0", &st) == 0) {
        g_usb_mode = USB_NET_RNDIS;
    } else if (stat("/sys/kernel/config/usb_gadget/g1/configs/c.1/mass_storage.usb0", &st) == 0) {
        if (read_sysfs_line("/sys/kernel/config/usb_gadget/g1/functions/mass_storage.usb0/lun.0/file",
                            buf, sizeof buf) > 0 && !strcmp(buf, "/dev/mmcblk0"))
            g_usb_mode = USB_UDISK_RAW;
        else
            g_usb_mode = USB_UDISK_BOOT;
    } else if (stat("/sys/kernel/config/usb_gadget/g1/configs/c.1/acm.usb0", &st) == 0) {
        g_usb_mode = USB_SERIAL;
    } else if (read_sysfs_line("/tmp/usbmode.cur", buf, sizeof buf) > 0) {
        if (!strcmp(buf, "host")) { g_usb_mode = USB_HOST; scan_usb_host_devices(); }
        else if (!strcmp(buf, "serial")) g_usb_mode = USB_SERIAL;
        else if (!strcmp(buf, "net")) g_usb_mode = USB_NET_NCM;
        else if (!strcmp(buf, "rndis")) g_usb_mode = USB_NET_RNDIS;
        else if (!strcmp(buf, "udisk-raw")) g_usb_mode = USB_UDISK_RAW;
        else if (!strncmp(buf, "udisk", 5)) g_usb_mode = USB_UDISK_BOOT;
        else if (!strcmp(buf, "off")) g_usb_mode = USB_OFF;
    }
}

static void run_usbmode(const char *mode, const char *arg, const char *toast) {
    if (access("/usr/bin/usbmode", X_OK) != 0) {
        show_toast("usbmode script not installed");
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) {
            dup2(nul, 0);
            dup2(nul, 1);
            dup2(nul, 2);
            if (nul > 2) close(nul);
        }
        if (arg) execl("/usr/bin/usbmode", "usbmode", mode, arg, (char *)NULL);
        else execl("/usr/bin/usbmode", "usbmode", mode, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        g_usb_busy_until = millis() + 1800u;
        show_toast(toast);
    } else {
        show_toast("Failed to launch usbmode");
    }
}

static const char *usb_mode_short(char *buf, size_t sz) {
    if (g_usb_busy_until && (int32_t)(g_usb_busy_until - millis()) > 0)
        return "Switching...";
    switch (g_usb_mode) {
    case USB_SERIAL:     return "Serial";
    case USB_NET_NCM:    return "192.168.7.2";
    case USB_NET_RNDIS:  return "RNDIS+Ser";
    case USB_UDISK_BOOT: return "Disk+Ser";
    case USB_UDISK_RAW:  return "SD+Ser";
    case USB_HOST:
        if (g_wifi_ip[0]) return g_wifi_ip;
        if (!strcmp(g_wifi_state, "CONNECTING") || !strcmp(g_wifi_state, "DHCP")) return "WiFi...";
        snprintf(buf, sz, "Host (%d)", g_usb_dev_count);
        return buf;
    case USB_OFF:        return "Off";
    default:             return "USB OTG";
    }
}

// Publish only completed scans to the HTTP thread. Never hold its lock during sysfs I/O.
static char web_usb_mode[24];
static uint8_t web_usb_network, web_wifi_bars;

static void poll_usb_state(void) {
    read_usb_state();
    char buf[48];
    pthread_mutex_lock(&g_web_mtx);
    snprintf(web_usb_mode, sizeof web_usb_mode, "%.23s", usb_mode_short(buf, sizeof buf));
    web_usb_network = g_usb_mode == USB_NET_NCM ? 1 : g_usb_mode == USB_NET_RNDIS ? 2 : 0;
    web_wifi_bars = g_wifi_bars;
    pthread_mutex_unlock(&g_web_mtx);
}

static void add_row(const char *left, const char *right, int tag, uint8_t editable, uint8_t danger) {
    if (g_row_count >= MAX_ROWS) return;
    snprintf(g_rows[g_row_count].left, sizeof g_rows[g_row_count].left, "%s", left);
    snprintf(g_rows[g_row_count].right, sizeof g_rows[g_row_count].right, "%s", right ? right : "");
    trim_utf8(g_rows[g_row_count].left);
    trim_utf8(g_rows[g_row_count].right);
    g_rows[g_row_count].tag = tag;
    g_rows[g_row_count].editable = editable;
    g_rows[g_row_count].danger = danger;
    g_row_count++;
}

static void open_confirm(ConfirmKind kind) {
    g_confirm = kind;
    g_confirm_sel = 0; // Default to Back/Cancel for safety
}

static void enter_page(Page p) {
    g_page = p;
    g_editing = 0;
    g_list_sel = 0;
    g_list_top = 0;
    if (p == PAGE_MEDIA) {
        scan_files();
        scan_usb_drive(0);
    } else if (p == PAGE_FILES) {
        if (g_media == MEDIA_VIRTUAL) scan_files();
        else if (g_media == MEDIA_MCU_SD) request_mcu_sd_list();
        else if (g_media == MEDIA_USB) scan_usb_drive(1);
    } else if (p == PAGE_MCU_FW) {
        scan_fw_files();
    } else if (p == PAGE_USB) {
        poll_usb_state();
    }
}

static void go_back(void) {
    if (g_plr_step != PLR_IDLE) {
        g_plr_step = PLR_IDLE;
        show_toast("PLR resume cancelled");
        return;
    }
    if (g_confirm != CONFIRM_NONE) {
        g_confirm = CONFIRM_NONE;
        return;
    }
    if (g_editing) {
        g_editing = 0;
        return;
    }
    if (g_page == PAGE_FILES) {
        enter_page(PAGE_MEDIA);
    } else if (g_page == PAGE_MCU_FW) {
        enter_page(PAGE_SYSTEM);
    } else if (g_page == PAGE_ZOFFSET || g_page == PAGE_TRAMMING) {
        enter_page(PAGE_LEVEL);
    } else if (g_page == PAGE_TUNE) {
        g_page = is_job_state(g_tel.state) ? PAGE_PRINTING : PAGE_DASH;
    } else if (g_page != PAGE_DASH && g_page != PAGE_PRINTING) {
        g_page = is_job_state(g_tel.state) ? PAGE_PRINTING : PAGE_DASH;
    }
}

static void ui_set_hidden(lv_obj_t *obj, int hide) {
    int cur = lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) ? 1 : 0;
    if (cur == (hide ? 1 : 0)) return;
    if (hide) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

static void ui_set_text(lv_obj_t *lbl, const char *txt) {
    const char *cur = lv_label_get_text(lbl);
    if (!cur || strcmp(cur, txt) != 0) lv_label_set_text(lbl, txt);
}

static void ui_set_bg(lv_obj_t *obj, uint32_t hex) {
    lv_color_t c = lv_color_hex(hex);
    if (!lv_color_eq(lv_obj_get_style_bg_color(obj, 0), c))
        lv_obj_set_style_bg_color(obj, c, 0);
}

static void ui_set_bd(lv_obj_t *obj, uint32_t hex) {
    lv_color_t c = lv_color_hex(hex);
    if (!lv_color_eq(lv_obj_get_style_border_color(obj, 0), c))
        lv_obj_set_style_border_color(obj, c, 0);
}

static void ui_set_tc(lv_obj_t *obj, uint32_t hex) {
    lv_color_t c = lv_color_hex(hex);
    if (!lv_color_eq(lv_obj_get_style_text_color(obj, 0), c))
        lv_obj_set_style_text_color(obj, c, 0);
}

static void ui_set_bar(lv_obj_t *bar, int32_t v) {
    if (lv_bar_get_value(bar) != v) lv_bar_set_value(bar, v, LV_ANIM_OFF);
}

static void ui_set_arc(lv_obj_t *arc, int32_t v) {
    if (lv_arc_get_value(arc) != v) lv_arc_set_value(arc, v);
}

static void ui_set_arc_col(lv_obj_t *arc, uint32_t hex) {
    lv_color_t c = lv_color_hex(hex);
    if (!lv_color_eq(lv_obj_get_style_arc_color(arc, LV_PART_INDICATOR), c))
        lv_obj_set_style_arc_color(arc, c, LV_PART_INDICATOR);
}

static void rebuild_rows(void) {
    g_row_count = 0;
    char buf[32];
    static const char *jog_labels[] = { "0.1 mm", "1.0 mm", "10 mm" };
    static const char *zstep_labels[] = { "0.01 mm", "0.05 mm", "0.10 mm" };

    switch (g_page) {
    case PAGE_MEDIA: {
        ui_set_text(w_list_title, LV_SYMBOL_SD_CARD "  SELECT STORAGE");
        if (g_plr.valid) {
            snprintf(buf, sizeof buf, "Z%.1f", g_plr.z_cmm / 100.0);
            add_row(LV_SYMBOL_PLAY "  Resume Last Print", buf, 10, 0, 0);
        }
        snprintf(buf, sizeof buf, "%d file%s", g_file_count, g_file_count == 1 ? "" : "s");
        add_row(LV_SYMBOL_DRIVE "  Screen Storage", buf, 1, 0, 0);
        add_row(LV_SYMBOL_SD_CARD "  MCU TF Card", (g_tel.flags2 & FLAG2_SD_MOUNTED) ? "READY" : "CHECK", 2, 0, 0);
        if (g_usb_mounted)
            snprintf(buf, sizeof buf, "%d file%s", g_usb_file_count, g_usb_file_count == 1 ? "" : "s");
        else
            snprintf(buf, sizeof buf, g_usb_mode == USB_HOST ? "MOUNT" : "HOST");
        add_row(LV_SYMBOL_USB "  USB Drive (Host)", buf, 3, 0, 0);
        if (g_plr.valid)
            add_row(LV_SYMBOL_TRASH "  Discard Saved PLR", "", 11, 0, 1);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_FILES: {
        char title[48];
        if (g_media == MEDIA_VIRTUAL) {
            snprintf(title, sizeof title, LV_SYMBOL_DRIVE "  SCREEN (%d)", g_file_count);
            ui_set_text(w_list_title, title);
            for (int i = 0; i < g_file_count; ++i) {
                fmt_size(g_files[i].size, buf, sizeof buf);
                add_row(g_files[i].name, buf, 100 + i, 0, 0);
            }
        } else if (g_media == MEDIA_MCU_SD) {
            if (g_mcu_scanning)
                snprintf(title, sizeof title, LV_SYMBOL_SD_CARD "  MCU TF (SCAN...)");
            else
                snprintf(title, sizeof title, LV_SYMBOL_SD_CARD "  MCU TF (%d)", g_mcu_file_count);
            ui_set_text(w_list_title, title);
            if (!g_mcu_scanning && g_mcu_file_count == 0) {
                add_row((g_tel.flags2 & FLAG2_SD_MOUNTED) ? "  (No .gcode on TF)" : "  (No TF card inserted)", "", 1, 0, 0);
            } else {
                for (int i = 0; i < g_mcu_file_count; ++i) {
                    add_row(g_mcu_files[i].name, "TF", 100 + i, 0, 0);
                }
            }
        } else {
            snprintf(title, sizeof title, LV_SYMBOL_USB "  USB DRIVE (%d)", g_usb_file_count);
            ui_set_text(w_list_title, title);
            if (!g_usb_mounted) {
                add_row("  (No USB drive mounted)", "MOUNT", 1, 0, 0);
            } else if (g_usb_file_count == 0) {
                add_row("  (No .gcode on USB)", "", 1, 0, 0);
            } else {
                for (int i = 0; i < g_usb_file_count; ++i) {
                    fmt_size(g_usb_files[i].size, buf, sizeof buf);
                    add_row(g_usb_files[i].name, buf, 100 + i, 0, 0);
                }
            }
        }
        add_row(LV_SYMBOL_REFRESH "  Refresh Files", "", 1, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back to Storage", "", 99, 0, 0);
        break;
    }
    case PAGE_TEMP: {
        ui_set_text(w_list_title, LV_SYMBOL_CHARGE "  TEMPERATURE");
        int nt = (g_editing && g_list_sel == 0) ? g_edit_val : g_tel.nozzle_target;
        int bt = (g_editing && g_list_sel == 1) ? g_edit_val : g_tel.bed_target;
        int fn = (g_editing && g_list_sel == 2) ? g_edit_val : fan_pct();
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 0 ? "< %d C >" : "%d C", nt);
        add_row("Nozzle Target", buf, 1, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 1 ? "< %d C >" : "%d C", bt);
        add_row("Bed Target", buf, 2, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 2 ? "< %d%% >" : "%d%%", fn);
        add_row("Part Fan", buf, 3, 1, 0);
        add_row("Preheat PLA", "200/60", 4, 0, 0);
        add_row("Preheat PETG", "230/70", 5, 0, 0);
        add_row("Preheat TPU", "220/60", 6, 0, 0);
        add_row("Cooldown All", "OFF", 7, 0, 1);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_MOVE: {
        ui_set_text(w_list_title, LV_SYMBOL_SHUFFLE "  MOVE & HOME");
        add_row(LV_SYMBOL_HOME "  Home All", "G28", 1, 0, 0);
        add_row("Home X / Y", "G28 XY", 2, 0, 0);
        add_row("Home Z", "G28 Z", 3, 0, 0);
        add_row("Jog Step", jog_labels[g_jog_step_idx], 4, 0, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 4 ? "< %.1f >" : "%.1f", g_tel.pos_x / 100.0);
        add_row("Move X Axis", buf, 5, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 5 ? "< %.1f >" : "%.1f", g_tel.pos_y / 100.0);
        add_row("Move Y Axis", buf, 6, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 6 ? "< %.2f >" : "%.2f", g_tel.pos_z / 100.0);
        add_row("Move Z Axis", buf, 7, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 7 ? "< JOG >" :
                 (g_tel.flags & FLAG_CAN_EXTRUDE) ? "HOT" : "COLD");
        add_row("Extruder (E)", buf, 8, 1, 0);
        add_row("Disable Motors", "M84", 9, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_LEVEL: {
        ui_set_text(w_list_title, LV_SYMBOL_LIST "  BED LEVELING");
        add_row("Auto Level (CR-Touch)", "G29", 1, 0, 0);
        const char *mstate = !(g_tel.flags & FLAG_ABL_VALID) ? "NONE" :
                             (g_tel.flags & FLAG_ABL_ACTIVE) ? "ON" : "OFF";
        add_row("Bed Mesh Comp", mstate, 2, 0, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 2 ? "< %+.2f >" : "%+.2f", g_tel.z_offset / 100.0);
        add_row("Live Z-Offset", buf, 3, 1, 0);
        add_row("Z-Offset Wizard", ">", 4, 0, 0);
        add_row("4-Corner Tramming", ">", 5, 0, 0);
        add_row("Save EEPROM", "M500", 6, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_ZOFFSET: {
        ui_set_text(w_list_title, LV_SYMBOL_DOWN "  Z-OFFSET WIZARD");
        add_row("1. Home & Center Z0", "G28", 1, 0, 0);
        add_row("2. Step Size", zstep_labels[g_zstep_idx], 2, 0, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 2 ? "< %+.2f >" : "%+.2f", g_tel.z_offset / 100.0);
        add_row("3. Adjust Nozzle Z", buf, 3, 1, 0);
        add_row("4. Raise Z +10mm", "+10", 4, 0, 0);
        add_row("5. Save to EEPROM", "M500", 5, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_TRAMMING: {
        ui_set_text(w_list_title, LV_SYMBOL_EDIT "  CORNER TRAMMING");
        add_row(LV_SYMBOL_HOME "  Home All First", "G28", 1, 0, 0);
        add_row("Front-Left", "30,30", 2, 0, 0);
        add_row("Front-Right", "205,30", 3, 0, 0);
        add_row("Back-Right", "205,205", 4, 0, 0);
        add_row("Back-Left", "30,205", 5, 0, 0);
        add_row("Bed Center", "117,117", 6, 0, 0);
        add_row("Raise Z +10mm", "+10", 7, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_FILAMENT: {
        ui_set_text(w_list_title, LV_SYMBOL_DOWNLOAD "  FILAMENT");
        add_row("Preheat PLA", "200 C", 1, 0, 0);
        add_row("Preheat PETG", "230 C", 2, 0, 0);
        add_row("Load Filament", (g_tel.flags & FLAG_CAN_EXTRUDE) ? "+50mm" : "COLD", 3, 0, 0);
        add_row("Unload Filament", (g_tel.flags & FLAG_CAN_EXTRUDE) ? "-50mm" : "COLD", 4, 0, 0);
        add_row("Extrude +10mm", (g_tel.flags & FLAG_CAN_EXTRUDE) ? "+10mm" : "COLD", 5, 0, 0);
        add_row("Retract -10mm", (g_tel.flags & FLAG_CAN_EXTRUDE) ? "-10mm" : "COLD", 6, 0, 0);
        add_row("Change Filament", "M600", 7, 0, 0);
        add_row("Nozzle Cooldown", "0 C", 8, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_TUNE: {
        ui_set_text(w_list_title, LV_SYMBOL_SETTINGS "  TUNE PRINT");
        int nt = (g_editing && g_list_sel == 0) ? g_edit_val : g_tel.nozzle_target;
        int bt = (g_editing && g_list_sel == 1) ? g_edit_val : g_tel.bed_target;
        int fn = (g_editing && g_list_sel == 2) ? g_edit_val : fan_pct();
        int sp = (g_editing && g_list_sel == 3) ? g_edit_val : (int)g_tel.feedrate;
        int fl = (g_editing && g_list_sel == 4) ? g_edit_val : (int)g_tel.flowrate;
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 0 ? "< %d C >" : "%d C", nt);
        add_row("Nozzle Temp", buf, 1, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 1 ? "< %d C >" : "%d C", bt);
        add_row("Bed Temp", buf, 2, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 2 ? "< %d%% >" : "%d%%", fn);
        add_row("Fan Speed", buf, 3, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 3 ? "< %d%% >" : "%d%%", sp);
        add_row("Print Speed", buf, 4, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 4 ? "< %d%% >" : "%d%%", fl);
        add_row("Flow Rate", buf, 5, 1, 0);
        snprintf(buf, sizeof buf, g_editing && g_list_sel == 5 ? "< %+.2f >" : "%+.2f", g_tel.z_offset / 100.0);
        add_row("Babystep Z", buf, 6, 1, 0);
        add_row("Save Z-Offset", "M500", 7, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back to Print", "", 99, 0, 0);
        break;
    }
    case PAGE_SYSTEM: {
        ui_set_text(w_list_title, LV_SYMBOL_POWER "  SYSTEM");
        add_row("Save EEPROM", "M500", 1, 0, 0);
        add_row("Load EEPROM", "M501", 2, 0, 0);
        add_row("Factory Reset", "M502", 3, 0, 1);
        add_row("PID Nozzle 200C", "M303", 4, 0, 0);
        add_row("PID Bed 60C", "M303", 5, 0, 0);
        add_row("Rotate Screen 180", display_get_flip() ? "FLIP" : "NORM", 6, 0, 0);
        add_row("Flash MCU Firmware", "OTA", 8, 0, 0);
        add_row("Quick Stop", "M410", 7, 0, 1);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_MCU_FW: {
        char title[48];
        snprintf(title, sizeof title, LV_SYMBOL_UPLOAD "  MCU FIRMWARE (%d)", g_fw_file_count);
        ui_set_text(w_list_title, title);
        if (g_fw_file_count == 0) {
            add_row("  (Put .bin in FIRMWARE)", "", 1, 0, 0);
        } else {
            for (int i = 0; i < g_fw_file_count; ++i) {
                fmt_size(g_fw_files[i].size, buf, sizeof buf);
                add_row(g_fw_files[i].name, buf, 100 + i, 0, 0);
            }
        }
        add_row(LV_SYMBOL_REFRESH "  Refresh .bin List", "", 1, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    case PAGE_USB: {
        ui_set_text(w_list_title, LV_SYMBOL_USB "  USB MODE");
        add_row("Net + Serial (NCM)", g_usb_mode == USB_NET_NCM ? "192.168.7.2" : "NET+COM", 1, 0, 0);
        add_row("Storage + Serial (BOOT)", g_usb_mode == USB_UDISK_BOOT ? "ACTIVE" : "FAT32", 4, 0, 0);
        add_row("Storage + Serial (SD)", g_usb_mode == USB_UDISK_RAW ? "ACTIVE" : "RAW", 5, 0, 1);
        add_row("Serial Only", g_usb_mode == USB_SERIAL ? "ACTIVE" : "ttyGS0", 3, 0, 0);
        if (g_usb_mode == USB_HOST)
            snprintf(buf, sizeof buf, "ON (%d)", g_usb_dev_count);
        else
            snprintf(buf, sizeof buf, "OTG");
        add_row("USB Host (WiFi / USB)", buf, 6, 0, 0);
        if (g_usb_mode == USB_HOST) {
            if (g_wifi_state[0] && strcmp(g_wifi_state, "NO_DEVICE") != 0) {
                char wlbl[48];
                if (g_wifi_ip[0]) {
                    snprintf(wlbl, sizeof wlbl, LV_SYMBOL_WIFI "  %.32s", g_wifi_ssid[0] ? g_wifi_ssid : "WiFi");
                    add_row(wlbl, g_wifi_ip, 8, 0, 0);
                } else {
                    snprintf(wlbl, sizeof wlbl, LV_SYMBOL_WIFI "  %.32s", g_wifi_ssid[0] ? g_wifi_ssid : "(No SSID)");
                    add_row(wlbl, g_wifi_state, 8, 0, 0);
                }
            }
            if (g_usb_dev_count == 0) {
                add_row("  (No USB device found)", "RESCAN", 7, 0, 0);
            } else {
                for (int i = 0; i < g_usb_dev_count; ++i) {
                    char devline[64];
                    snprintf(devline, sizeof devline, "  %.47s", g_usb_devs[i].name);
                    add_row(devline, g_usb_devs[i].tag, 7, 0, 0);
                }
                add_row(LV_SYMBOL_REFRESH "  Rescan / Reconnect", "", 8, 0, 0);
            }
        }
        add_row("Host Speed", g_usb_host_hs ? "480M (HS)" : "12M (FS)", 9, 0, 0);
        add_row("Device Speed", g_usb_dev_hs ? "480M (HS)" : "12M (FS)", 10, 0, 0);
        add_row(LV_SYMBOL_LEFT "  Back", "", 99, 0, 0);
        break;
    }
    default:
        break;
    }

    if (g_row_count == 0) {
        g_list_sel = g_list_top = 0;
    } else {
        if (g_list_sel >= g_row_count) g_list_sel = g_row_count - 1;
        if (g_list_sel < 0) g_list_sel = 0;
        if (g_list_sel < g_list_top) g_list_top = g_list_sel;
        if (g_list_sel >= g_list_top + VISIBLE_ROWS) g_list_top = g_list_sel - VISIBLE_ROWS + 1;
        if (g_list_top < 0) g_list_top = 0;
    }
}

static void handle_edit_turn(int delta) {
    if (!delta || g_list_sel < 0 || g_list_sel >= g_row_count) return;
    int tag = g_rows[g_list_sel].tag;
    static const double jog_steps[] = { 0.1, 1.0, 10.0 };
    static const int z_steps_cmm[] = { 1, 5, 10 }; // in 0.01 mm

    if (g_page == PAGE_TEMP || g_page == PAGE_TUNE) {
        if (tag == 1) {
            g_edit_val = clamp_int(g_edit_val + delta * 5, 0, 260);
            send_action_i16(ACT_SET_HOTEND, (int16_t)g_edit_val);
        } else if (tag == 2) {
            g_edit_val = clamp_int(g_edit_val + delta * 5, 0, 110);
            send_action_i16(ACT_SET_BED, (int16_t)g_edit_val);
        } else if (tag == 3) {
            g_edit_val = clamp_int(g_edit_val + delta * 5, 0, 100);
            send_action_u8(ACT_SET_FAN, (uint8_t)((g_edit_val * 255 + 50) / 100));
        } else if (g_page == PAGE_TUNE && tag == 4) {
            g_edit_val = clamp_int(g_edit_val + delta * 5, 10, 500);
            send_action_i16(ACT_SET_FEEDRATE, (int16_t)g_edit_val);
        } else if (g_page == PAGE_TUNE && tag == 5) {
            g_edit_val = clamp_int(g_edit_val + delta * 5, 50, 200);
            send_action_i16(ACT_SET_FLOW, (int16_t)g_edit_val);
        } else if (g_page == PAGE_TUNE && tag == 6) {
            int16_t cmm = (int16_t)clamp_int(delta * 2, -50, 50); // 0.02 mm per detent
            send_action_i16(ACT_BABYSTEP_Z, cmm);
        }
    } else if (g_page == PAGE_MOVE) {
        double dist = delta * jog_steps[g_jog_step_idx];
        char cmd[48];
        if (tag == 5) {
            snprintf(cmd, sizeof cmd, "G91\nG0 X%.1f F3000\nG90", dist);
            send_gcode(cmd, NULL);
        } else if (tag == 6) {
            snprintf(cmd, sizeof cmd, "G91\nG0 Y%.1f F3000\nG90", dist);
            send_gcode(cmd, NULL);
        } else if (tag == 7) {
            snprintf(cmd, sizeof cmd, "G91\nG0 Z%.2f F600\nG90", dist);
            send_gcode(cmd, NULL);
        } else if (tag == 8) {
            if (!(g_tel.flags & FLAG_CAN_EXTRUDE)) {
                show_toast("Nozzle too cold to extrude");
                return;
            }
            snprintf(cmd, sizeof cmd, "G91\nG1 E%.1f F240\nG90", dist);
            send_gcode(cmd, NULL);
        }
    } else if (g_page == PAGE_LEVEL && tag == 3) {
        int16_t cmm = (int16_t)clamp_int(delta * 5, -50, 50);
        send_action_i16(ACT_BABYSTEP_Z, cmm);
    } else if (g_page == PAGE_ZOFFSET && tag == 3) {
        int16_t cmm = (int16_t)clamp_int(delta * z_steps_cmm[g_zstep_idx], -50, 50);
        send_action_i16(ACT_BABYSTEP_Z, cmm);
    }
}

static void execute_confirm(void) {
    ConfirmKind k = g_confirm;
    g_confirm = CONFIRM_NONE;
    if (k == CONFIRM_START_PRINT) {
        if (g_media == MEDIA_VIRTUAL) {
            const char *name = g_selected_file.name;
            send_action_raw(ACT_START, name, strlen(name));
            show_toast("Starting print...");
        } else if (g_media == MEDIA_MCU_SD) {
            const char *dos = g_selected_file.dos[0] ? g_selected_file.dos : g_selected_file.name;
            send_action_raw(ACT_START_LOCAL, dos, strlen(dos));
            show_toast("Starting MCU TF print...");
        } else if (g_media == MEDIA_USB) {
            char vname[104];
            snprintf(vname, sizeof vname, "usb/%.92s", g_selected_file.name);
            send_action_raw(ACT_START, vname, strlen(vname));
            show_toast("Starting USB print...");
        }
    } else if (k == CONFIRM_CANCEL_PRINT) {
        plr_clear();
        send_action_none(ACT_CANCEL);
        show_toast("Canceling print...");
    } else if (k == CONFIRM_PLR) {
        plr_start_recovery();
    } else if (k == CONFIRM_FACTORY_RESET) {
        send_gcode("M502\nM500", "Factory defaults restored");
    } else if (k == CONFIRM_PID_HOTEND) {
        send_gcode("M303 E0 S200 C5 U1", "PID Hotend 200C started");
    } else if (k == CONFIRM_PID_BED) {
        send_gcode("M303 E-1 S60 C5 U1", "PID Bed 60C started");
    } else if (k == CONFIRM_USB_RAW) {
        run_usbmode("udisk", "raw", "USB -> Full SD Storage");
    } else if (k == CONFIRM_FLASH_MCU) {
        if (g_selected_fw >= 0 && g_selected_fw < g_fw_file_count)
            trigger_mcu_flash(g_fw_files[g_selected_fw].name);
    } else if (k == CONFIRM_ESTOP) {
        send_action_none(ACT_ESTOP);
        show_toast("EMERGENCY STOP SENT");
    }
}

static void handle_list_click(void) {
    if (g_list_sel < 0 || g_list_sel >= g_row_count) return;
    const ListRow *row = &g_rows[g_list_sel];
    int tag = row->tag;

    if (tag == 99) {
        go_back();
        return;
    }

    if (row->editable) {
        if (g_editing) {
            g_editing = 0;
            return;
        }
        if (g_page == PAGE_MOVE && tag == 8 && !(g_tel.flags & FLAG_CAN_EXTRUDE)) {
            show_toast("Heat nozzle >= 170C first");
            return;
        }
        g_editing = 1;
        if (g_page == PAGE_TEMP || g_page == PAGE_TUNE) {
            if (tag == 1) g_edit_val = g_tel.nozzle_target;
            else if (tag == 2) g_edit_val = g_tel.bed_target;
            else if (tag == 3) g_edit_val = fan_pct();
            else if (tag == 4) g_edit_val = (int)g_tel.feedrate;
            else if (tag == 5) g_edit_val = (int)g_tel.flowrate;
        }
        return;
    }

    if (g_page == PAGE_MEDIA) {
        if (tag == 1) {
            g_media = MEDIA_VIRTUAL;
            enter_page(PAGE_FILES);
        } else if (tag == 2) {
            g_media = MEDIA_MCU_SD;
            enter_page(PAGE_FILES);
        } else if (tag == 3) {
            g_media = MEDIA_USB;
            enter_page(PAGE_FILES);
        } else if (tag == 10 && g_plr.valid) {
            open_confirm(CONFIRM_PLR);
        } else if (tag == 11) {
            plr_clear();
            show_toast("Saved PLR cleared");
        }
    } else if (g_page == PAGE_FILES) {
        if (tag == 1) {
            if (g_media == MEDIA_VIRTUAL) scan_files();
            else if (g_media == MEDIA_MCU_SD) request_mcu_sd_list();
            else scan_usb_drive(1);
            show_toast("File list refreshed");
        } else if (tag >= 100) {
            int idx = tag - 100;
            int cnt = g_media == MEDIA_VIRTUAL ? g_file_count :
                      g_media == MEDIA_MCU_SD  ? g_mcu_file_count : g_usb_file_count;
            if (idx >= 0 && idx < cnt) {
                if (g_media == MEDIA_MCU_SD && g_mcu_scanning) { show_toast("Scanning TF card"); return; }
                g_selected_file = g_media == MEDIA_VIRTUAL ? g_files[idx] :
                                  g_media == MEDIA_MCU_SD ? g_mcu_files[idx] : g_usb_files[idx];
                open_confirm(CONFIRM_START_PRINT);
            }
        }
    } else if (g_page == PAGE_TEMP) {
        if (tag == 4) send_gcode("M104 S200\nM140 S60", "Preheat PLA (200/60)");
        else if (tag == 5) send_gcode("M104 S230\nM140 S70", "Preheat PETG (230/70)");
        else if (tag == 6) send_gcode("M104 S220\nM140 S60", "Preheat TPU (220/60)");
        else if (tag == 7) { send_action_none(ACT_COOLDOWN); show_toast("Cooldown started"); }
    } else if (g_page == PAGE_MOVE) {
        if (tag == 1) send_gcode("G28", "Homing all axes...");
        else if (tag == 2) send_gcode("G28 X Y", "Homing X/Y...");
        else if (tag == 3) send_gcode("G28 Z", "Homing Z...");
        else if (tag == 4) g_jog_step_idx = (g_jog_step_idx + 1) % 3;
        else if (tag == 9) send_gcode("M84", "Steppers disabled");
    } else if (g_page == PAGE_LEVEL) {
        if (tag == 1) {
            if ((g_tel.flags & FLAG_HOMED_ALL) == FLAG_HOMED_ALL)
                send_gcode("G29", "Auto bed leveling (G29)...");
            else
                send_gcode("G28\nG29", "Home + Auto level...");
        } else if (tag == 2) {
            if (!(g_tel.flags & FLAG_ABL_VALID)) {
                show_toast("Run G29 to build mesh first");
            } else {
                uint8_t next = (g_tel.flags & FLAG_ABL_ACTIVE) ? 0 : 1;
                send_action_u8(ACT_SET_LEVELING, next);
                show_toast(next ? "Bed mesh enabled" : "Bed mesh disabled");
            }
        } else if (tag == 4) enter_page(PAGE_ZOFFSET);
        else if (tag == 5) enter_page(PAGE_TRAMMING);
        else if (tag == 6) send_gcode("M500", "Saved settings (M500)");
    } else if (g_page == PAGE_ZOFFSET) {
        if (tag == 1) send_gcode("G28\nG0 X117.5 Y117.5 F4800\nG0 Z0 F600", "Homing to center Z0...");
        else if (tag == 2) g_zstep_idx = (g_zstep_idx + 1) % 3;
        else if (tag == 4) send_gcode("G91\nG0 Z10 F600\nG90", "Raised Z +10mm");
        else if (tag == 5) send_gcode("M500", "Z-Offset saved (M500)");
    } else if (g_page == PAGE_TRAMMING) {
        if (tag == 1) {
            send_gcode("G28", "Homing all axes...");
        } else if (tag >= 2 && tag <= 6) {
            if ((g_tel.flags & FLAG_HOMED_ALL) != FLAG_HOMED_ALL) {
                show_toast("Home All (G28) first!");
            } else {
                static const char *cmds[] = {
                    "G90\nG0 Z10 F600\nG0 X30 Y30 F4800\nG0 Z0 F600",
                    "G90\nG0 Z10 F600\nG0 X205 Y30 F4800\nG0 Z0 F600",
                    "G90\nG0 Z10 F600\nG0 X205 Y205 F4800\nG0 Z0 F600",
                    "G90\nG0 Z10 F600\nG0 X30 Y205 F4800\nG0 Z0 F600",
                    "G90\nG0 Z10 F600\nG0 X117 Y117 F4800\nG0 Z0 F600"
                };
                send_gcode(cmds[tag - 2], "Moving to tram point...");
            }
        } else if (tag == 7) {
            send_gcode("G91\nG0 Z10 F600\nG90", "Raised Z +10mm");
        }
    } else if (g_page == PAGE_FILAMENT) {
        if (tag == 1) { send_action_i16(ACT_SET_HOTEND, 200); show_toast("Nozzle -> 200C"); }
        else if (tag == 2) { send_action_i16(ACT_SET_HOTEND, 230); show_toast("Nozzle -> 230C"); }
        else if (tag == 7) send_gcode("M600", "Filament change (M600)");
        else if (tag == 8) { send_action_i16(ACT_SET_HOTEND, 0); show_toast("Nozzle heater off"); }
        else if (!(g_tel.flags & FLAG_CAN_EXTRUDE)) {
            show_toast("Heat nozzle >= 170C first");
        } else if (tag == 3) send_gcode("G91\nG1 E50 F200\nG90", "Loading +50mm...");
        else if (tag == 4) send_gcode("G91\nG1 E-50 F300\nG90", "Unloading -50mm...");
        else if (tag == 5) send_gcode("G91\nG1 E10 F180\nG90", "Extrude +10mm");
        else if (tag == 6) send_gcode("G91\nG1 E-10 F240\nG90", "Retract -10mm");
    } else if (g_page == PAGE_TUNE) {
        if (tag == 7) send_gcode("M500", "Z-Offset saved (M500)");
    } else if (g_page == PAGE_SYSTEM) {
        if (tag == 1) send_gcode("M500", "Saved to EEPROM");
        else if (tag == 2) send_gcode("M501", "Loaded from EEPROM");
        else if (tag == 3) open_confirm(CONFIRM_FACTORY_RESET);
        else if (tag == 4) open_confirm(CONFIRM_PID_HOTEND);
        else if (tag == 5) open_confirm(CONFIRM_PID_BED);
        else if (tag == 6) {
            display_set_flip(!display_get_flip());
            show_toast(display_get_flip() ? "Screen rotated 180" : "Screen normal portrait");
        } else if (tag == 7) {
            send_action_none(ACT_QUICK_STOP);
            show_toast("Quick stop sent");
        } else if (tag == 8) {
            enter_page(PAGE_MCU_FW);
        }
    } else if (g_page == PAGE_MCU_FW) {
        if (tag == 1) {
            scan_fw_files();
            show_toast("Firmware list refreshed");
        } else if (tag >= 100 && tag - 100 < g_fw_file_count) {
            g_selected_fw = tag - 100;
            open_confirm(CONFIRM_FLASH_MCU);
        }
    } else if (g_page == PAGE_USB) {
        if (tag == 1) run_usbmode("net", NULL, "USB -> Net + Serial");
        else if (tag == 3) run_usbmode("serial", NULL, "USB -> Serial Only");
        else if (tag == 4) run_usbmode("udisk", "boot", "USB -> Storage + Serial");
        else if (tag == 5) {
            if (is_job_state(g_tel.state)) show_toast("Cannot export SD while printing");
            else open_confirm(CONFIRM_USB_RAW);
        } else if (tag == 6) run_usbmode("host", NULL, "USB -> Host (OTG)");
        else if (tag == 7) {
            poll_usb_state();
            show_toast(g_usb_dev_count ? "USB devices updated" : "No USB device detected");
        } else if (tag == 8) {
            int rfd = open("/tmp/wifi.reload", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (rfd >= 0) close(rfd);
            poll_usb_state();
            show_toast("WiFi reconnect triggered");
        } else if (tag == 9) {
            int next_hs = !g_usb_host_hs;
            g_usb_host_hs = next_hs;
            run_usbmode("host-speed", next_hs ? "480m" : "12m",
                        next_hs ? "Host Speed -> 480M (HS)" : "Host Speed -> 12M (FS)");
        } else if (tag == 10) {
            int next_hs = !g_usb_dev_hs;
            g_usb_dev_hs = next_hs;
            run_usbmode("dev-speed", next_hs ? "480m" : "12m",
                        next_hs ? "Device Speed -> 480M (HS)" : "Device Speed -> 12M (FS)");
        }
    }
}

static void handle_input(int delta, uint8_t buttons) {
    if (g_tel.state == OFFLINE) return;

    int clicked = (buttons & 0x01) != 0;
    int long_press = (buttons & 0x02) != 0;

    if (long_press) {
        go_back();
        return;
    }

    if (g_confirm != CONFIRM_NONE) {
        if (delta) g_confirm_sel = (g_confirm_sel + delta + 128 * 2) % 2;
        if (clicked) {
            if (g_confirm_sel == 1) execute_confirm();
            else g_confirm = CONFIRM_NONE;
        }
        return;
    }

    if (g_page == PAGE_DASH) {
        if ((g_tel.flags & FLAG_WAIT_USER) && clicked) {
            send_action_none(ACT_USER_CONFIRM);
            show_toast("Confirmed continue");
            return;
        }
        if (delta) g_dash_sel = (g_dash_sel + delta + 128 * DASH_TILES) % DASH_TILES;
        if (clicked) {
            if (g_dash_sel == 7) {
                open_confirm(CONFIRM_ESTOP);
            } else {
                static const Page map[DASH_TILES - 1] = {
                    PAGE_MEDIA, PAGE_TEMP, PAGE_MOVE, PAGE_LEVEL, PAGE_FILAMENT, PAGE_SYSTEM, PAGE_USB
                };
                enter_page(map[g_dash_sel]);
            }
        }
        return;
    }

    if (g_page == PAGE_PRINTING) {
        if (delta) g_print_sel = (g_print_sel + delta + 128 * PRINT_BTNS) % PRINT_BTNS;
        if (clicked) {
            if (g_print_sel == 0) {
                if (g_tel.flags & FLAG_WAIT_USER) {
                    send_action_none(ACT_USER_CONFIRM);
                    show_toast("Confirmed continue");
                } else if (g_tel.state == PRINTING) {
                    send_action_none(ACT_PAUSE);
                    show_toast("Pausing print...");
                } else if (g_tel.state == PAUSED || g_tel.state == SELECTED) {
                    send_action_none(ACT_RESUME);
                    show_toast(g_tel.state == SELECTED ? "Starting print..." : "Resuming print...");
                }
            } else if (g_print_sel == 1) {
                enter_page(PAGE_TUNE);
            } else if (g_print_sel == 2) {
                if (g_tel.state == PRINTING || g_tel.state == PAUSED || g_tel.state == SELECTED)
                    open_confirm(CONFIRM_CANCEL_PRINT);
            }
        }
        return;
    }

    // List pages
    rebuild_rows();
    if (g_editing) {
        if (delta) handle_edit_turn(delta);
        if (clicked) g_editing = 0;
        return;
    }
    if (delta && g_row_count > 0) {
        g_list_sel = (g_list_sel + delta + 128 * g_row_count) % g_row_count;
    }
    if (clicked) {
        handle_list_click();
    }
}

static lv_obj_t *make_box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg, int radius) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *make_lbl(lv_obj_t *parent, int x, int y, int w, const lv_font_t *font, uint32_t color) {
    lv_obj_t *o = lv_label_create(parent);
    lv_obj_set_pos(o, x, y);
    if (w > 0) lv_obj_set_width(o, w);
    lv_label_set_long_mode(o, LV_LABEL_LONG_DOT);
    static lv_font_t dynamic14;
    if (font == &lv_font_montserrat_14) {
        if (!dynamic14.fallback) {
            dynamic14 = *font;
            dynamic14.fallback = &han14;
        }
        font = &dynamic14;
    }
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
    return o;
}

static void layout(void) {
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0B111A), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // 1. Top Status Bar (y=0..34)
    lv_obj_t *top = make_box(scr, 0, 0, UI_W, 34, 0x101927, 0);
    lv_obj_set_style_border_color(top, lv_color_hex(0x1E2D44), 0);
    lv_obj_set_style_border_width(top, 1, 0);
    lv_obj_set_style_border_side(top, LV_BORDER_SIDE_BOTTOM, 0);

    w_dot = make_box(top, 10, 12, 10, 10, 0x64748B, 5);
    w_state = make_lbl(top, 26, 8, 138, &lv_font_montserrat_14, 0xF8FAFC);

    for (int i = 0; i < 9; ++i)
        w_grid[i] = make_box(top, 201 + (i % 3) * 6, 9 + (i / 3) * 6, 5, 5, 0x475569, 1);
    w_no_mesh = make_lbl(top, 218, 14, 12, &lv_font_montserrat_12, 0x94A3B8);
    lv_label_set_text(w_no_mesh, LV_SYMBOL_CLOSE);
    for (int i = 0; i < 4; ++i)
        w_bars[i] = make_box(top, 239 + 6 * i, 21 - 4 * i, 4, 5 + 4 * i, 0x475569, 1);
    w_network = make_lbl(top, 238, 8, 30, &lv_font_montserrat_16, 0x56DFBB);

    // 2. Live Thermal Cards (y=38..90)
    lv_obj_t *c_noz = make_box(scr, 8, 38, 124, 52, 0x141E2E, 8);
    lv_obj_set_style_border_color(c_noz, lv_color_hex(0x23334B), 0);
    lv_obj_set_style_border_width(c_noz, 1, 0);
    lv_label_set_text(make_lbl(c_noz, 8, 4, 60, &lv_font_montserrat_12, 0x94A3B8), "NOZZLE");
    w_noz_tgt = make_lbl(c_noz, 64, 4, 52, &lv_font_montserrat_12, 0xF97316);
    lv_obj_set_style_text_align(w_noz_tgt, LV_TEXT_ALIGN_RIGHT, 0);
    w_noz_val = make_lbl(c_noz, 8, 19, 108, &lv_font_montserrat_20, 0xF8FAFC);
    w_noz_bar = lv_bar_create(c_noz);
    lv_obj_set_pos(w_noz_bar, 8, 43);
    lv_obj_set_size(w_noz_bar, 108, 4);
    lv_bar_set_range(w_noz_bar, 0, 260);
    lv_obj_set_style_bg_color(w_noz_bar, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_color(w_noz_bar, lv_color_hex(0xF97316), LV_PART_INDICATOR);

    lv_obj_t *c_bed = make_box(scr, 140, 38, 124, 52, 0x141E2E, 8);
    lv_obj_set_style_border_color(c_bed, lv_color_hex(0x23334B), 0);
    lv_obj_set_style_border_width(c_bed, 1, 0);
    lv_label_set_text(make_lbl(c_bed, 8, 4, 54, &lv_font_montserrat_12, 0x94A3B8), "BED");
    w_bed_tgt = make_lbl(c_bed, 62, 4, 54, &lv_font_montserrat_12, 0x38BDF8);
    lv_obj_set_style_text_align(w_bed_tgt, LV_TEXT_ALIGN_RIGHT, 0);
    w_bed_val = make_lbl(c_bed, 8, 19, 108, &lv_font_montserrat_20, 0xF8FAFC);
    w_bed_bar = lv_bar_create(c_bed);
    lv_obj_set_pos(w_bed_bar, 8, 43);
    lv_obj_set_size(w_bed_bar, 108, 4);
    lv_bar_set_range(w_bed_bar, 0, 110);
    lv_obj_set_style_bg_color(w_bed_bar, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_color(w_bed_bar, lv_color_hex(0x38BDF8), LV_PART_INDICATOR);

    // 3. Coordinates & Fan strip (y=94..116)
    lv_obj_t *cbar = make_box(scr, 8, 94, 256, 22, 0x111A28, 6);
    w_coord_lbl = make_lbl(cbar, 8, 4, 186, &lv_font_montserrat_12, 0xCBD5E1);
    w_fan_lbl = make_lbl(cbar, 194, 4, 54, &lv_font_montserrat_12, 0x34D399);
    lv_obj_set_style_text_align(w_fan_lbl, LV_TEXT_ALIGN_RIGHT, 0);

    // 4a. Offline Layer (y=119..453)
    w_offline_layer = make_box(scr, 0, 119, UI_W, 334, 0x0B111A, 0);
    w_offline_card = make_box(w_offline_layer, 16, 68, 240, 180, 0x141E2E, 10);
    lv_obj_set_style_border_color(w_offline_card, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(w_offline_card, 2, 0);
    w_offline_ico = make_lbl(w_offline_card, 0, 18, 240, &lv_font_montserrat_24, 0x56DFBB);
    lv_obj_set_style_text_align(w_offline_ico, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(w_offline_ico, LV_SYMBOL_USB);
    w_offline_ttl = make_lbl(w_offline_card, 12, 54, 216, &lv_font_montserrat_16, 0xF8FAFC);
    lv_obj_set_style_text_align(w_offline_ttl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(w_offline_ttl, "MARLIN SCREEN");
    w_offline_msg = make_lbl(w_offline_card, 12, 84, 216, &lv_font_montserrat_14, 0x94A3B8);
    lv_obj_set_style_text_align(w_offline_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(w_offline_msg, LV_LABEL_LONG_WRAP);
    lv_label_set_text(w_offline_msg, "Waiting for Marlin link\non UART2 (250000 8N1)");

    // 4b. Dashboard Layer (y=119..453, 8 tiles in 2x4 grid)
    w_dash_layer = make_box(scr, 0, 119, UI_W, 334, 0x0B111A, 0);
    static const char *tile_icons[DASH_TILES] = {
        LV_SYMBOL_SD_CARD, LV_SYMBOL_CHARGE,   LV_SYMBOL_SHUFFLE, LV_SYMBOL_LIST,
        LV_SYMBOL_DOWNLOAD, LV_SYMBOL_SETTINGS, LV_SYMBOL_USB,     LV_SYMBOL_WARNING
    };
    static const char *tile_names[DASH_TILES] = {
        "PRINT", "TEMP", "MOVE", "LEVEL", "FILAMENT", "SYSTEM", "USB", "E-STOP"
    };
    for (int i = 0; i < DASH_TILES; ++i) {
        int col = i % 2;
        int row = i / 2;
        int x = 8 + col * 132;
        int y = 6 + row * 82;
        w_tiles[i] = make_box(w_dash_layer, x, y, 124, 76, 0x141E2E, 9);
        lv_obj_set_style_border_width(w_tiles[i], 2, 0);
        w_tile_ico[i] = make_lbl(w_tiles[i], 0, 8, 124, &lv_font_montserrat_20, 0x56DFBB);
        lv_obj_set_style_text_align(w_tile_ico[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(w_tile_ico[i], tile_icons[i]);
        w_tile_lbl[i] = make_lbl(w_tiles[i], 4, 34, 116, &lv_font_montserrat_14, 0xF8FAFC);
        lv_obj_set_style_text_align(w_tile_lbl[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(w_tile_lbl[i], tile_names[i]);
        w_tile_sub[i] = make_lbl(w_tiles[i], 4, 54, 116, &lv_font_montserrat_12, 0x94A3B8);
        lv_obj_set_style_text_align(w_tile_sub[i], LV_TEXT_ALIGN_CENTER, 0);
    }
    w_wait_banner = make_box(w_dash_layer, 8, 2, 256, 28, 0xD97706, 6);
    w_wait_lbl = make_lbl(w_wait_banner, 8, 6, 240, &lv_font_montserrat_14, 0x0B111A);
    lv_obj_set_style_text_align(w_wait_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(w_wait_lbl, "Printer waiting - Click to continue");
    lv_obj_add_flag(w_wait_banner, LV_OBJ_FLAG_HIDDEN);

    // 4c. Active Print Layer (y=119..453)
    w_print_layer = make_box(scr, 0, 119, UI_W, 334, 0x0B111A, 0);
    lv_obj_t *fn_box = make_box(w_print_layer, 8, 6, 256, 30, 0x141E2E, 6);
    w_print_file = make_lbl(fn_box, 8, 7, 240, &lv_font_montserrat_14, 0xF8FAFC);
    lv_label_set_long_mode(w_print_file, LV_LABEL_LONG_SCROLL_CIRCULAR);

    w_print_arc = lv_arc_create(w_print_layer);
    lv_obj_set_pos(w_print_arc, 68, 46);
    lv_obj_set_size(w_print_arc, 136, 136);
    lv_arc_set_rotation(w_print_arc, 270);
    lv_arc_set_bg_angles(w_print_arc, 0, 360);
    lv_arc_set_range(w_print_arc, 0, 100);
    lv_obj_remove_style(w_print_arc, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(w_print_arc, 12, LV_PART_MAIN);
    lv_obj_set_style_arc_width(w_print_arc, 12, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(w_print_arc, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_arc_color(w_print_arc, lv_color_hex(0x14B8A6), LV_PART_INDICATOR);

    w_print_pct = make_lbl(w_print_layer, 68, 90, 136, &lv_font_montserrat_24, 0xF8FAFC);
    lv_obj_set_style_text_align(w_print_pct, LV_TEXT_ALIGN_CENTER, 0);
    w_print_time = make_lbl(w_print_layer, 68, 122, 136, &lv_font_montserrat_14, 0x94A3B8);
    lv_obj_set_style_text_align(w_print_time, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *meta_box = make_box(w_print_layer, 8, 192, 256, 28, 0x111A28, 6);
    w_print_meta = make_lbl(meta_box, 6, 7, 244, &lv_font_montserrat_12, 0xCBD5E1);
    lv_obj_set_style_text_align(w_print_meta, LV_TEXT_ALIGN_CENTER, 0);

    int bx[PRINT_BTNS] = { 8, 140, 8 };
    int by[PRINT_BTNS] = { 230, 230, 280 };
    int bw[PRINT_BTNS] = { 124, 124, 256 };
    for (int i = 0; i < PRINT_BTNS; ++i) {
        w_print_btns[i] = make_box(w_print_layer, bx[i], by[i], bw[i], 42, 0x141E2E, 8);
        lv_obj_set_style_border_width(w_print_btns[i], 2, 0);
        w_print_btn_lbls[i] = make_lbl(w_print_btns[i], 4, 12, bw[i] - 8, &lv_font_montserrat_16, 0xF8FAFC);
        lv_obj_set_style_text_align(w_print_btn_lbls[i], LV_TEXT_ALIGN_CENTER, 0);
    }

    // 4d. Scrollable Sub-Page List Layer (y=119..453)
    w_list_layer = make_box(scr, 0, 119, UI_W, 334, 0x0B111A, 0);
    w_list_title = make_lbl(w_list_layer, 10, 5, 212, &lv_font_montserrat_14, 0x56DFBB);
    w_list_scroll = make_lbl(w_list_layer, 222, 6, 42, &lv_font_montserrat_12, 0x64748B);
    lv_obj_set_style_text_align(w_list_scroll, LV_TEXT_ALIGN_RIGHT, 0);

    for (int i = 0; i < VISIBLE_ROWS; ++i) {
        int ry = 28 + i * 43;
        w_row_box[i] = make_box(w_list_layer, 8, ry, 256, 39, 0x141E2E, 7);
        lv_obj_set_style_border_width(w_row_box[i], 1, 0);
        w_row_l[i] = make_lbl(w_row_box[i], 10, 11, 164, &lv_font_montserrat_14, 0xF8FAFC);
        w_row_r[i] = make_lbl(w_row_box[i], 170, 11, 76, &lv_font_montserrat_14, 0x94A3B8);
        lv_obj_set_style_text_align(w_row_r[i], LV_TEXT_ALIGN_RIGHT, 0);
    }

    // 4e. Confirm Modal Overlay (y=119..453)
    w_confirm_layer = make_box(scr, 0, 119, UI_W, 334, 0x060A10, 0);
    lv_obj_set_style_bg_opa(w_confirm_layer, LV_OPA_90, 0);
    lv_obj_t *dlg = make_box(w_confirm_layer, 14, 48, 244, 232, 0x141E2E, 12);
    lv_obj_set_style_border_color(dlg, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    w_confirm_title = make_lbl(dlg, 12, 16, 220, &lv_font_montserrat_20, 0xF8FAFC);
    lv_obj_set_style_text_align(w_confirm_title, LV_TEXT_ALIGN_CENTER, 0);
    w_confirm_msg = make_lbl(dlg, 14, 52, 216, &lv_font_montserrat_14, 0xCBD5E1);
    lv_obj_set_style_text_align(w_confirm_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(w_confirm_msg, LV_LABEL_LONG_WRAP);

    for (int i = 0; i < 2; ++i) {
        w_confirm_btns[i] = make_box(dlg, 18, 120 + i * 50, 208, 42, 0x1E293B, 8);
        lv_obj_set_style_border_width(w_confirm_btns[i], 2, 0);
        w_confirm_lbls[i] = make_lbl(w_confirm_btns[i], 6, 12, 196, &lv_font_montserrat_16, 0xF8FAFC);
        lv_obj_set_style_text_align(w_confirm_lbls[i], LV_TEXT_ALIGN_CENTER, 0);
    }

    // 5. Bottom Hint / Toast Bar (y=454..480)
    lv_obj_t *foot = make_box(scr, 0, 454, UI_W, 26, 0x0E1623, 0);
    lv_obj_set_style_border_color(foot, lv_color_hex(0x1E2D44), 0);
    lv_obj_set_style_border_width(foot, 1, 0);
    lv_obj_set_style_border_side(foot, LV_BORDER_SIDE_TOP, 0);
    w_hint = make_lbl(foot, 8, 6, 256, &lv_font_montserrat_12, 0x94A3B8);
    lv_obj_set_style_text_align(w_hint, LV_TEXT_ALIGN_CENTER, 0);
}

static void render_header_and_telemetry(void) {
    static const char *state_names[] = {
        "READY", "OPENING", "SELECTED", "PRINTING", "PAUSED",
        "FINISHING", "BUSY", "ERROR", "OFFLINE"
    };
    static const uint32_t dot_colors[] = {
        0x22C55E, 0xF59E0B, 0x38BDF8, 0x14B8A6, 0xEAB308,
        0x34D399, 0xF59E0B, 0xEF4444, 0x64748B
    };
    uint8_t s = g_tel.state <= OFFLINE ? g_tel.state : OFFLINE;
    if (s != OFFLINE && (g_tel.flags2 & FLAG2_MCU_FLASHING)) {
        char stbuf[32];
        ui_set_bg(w_dot, 0x38BDF8);
        snprintf(stbuf, sizeof stbuf, "OTA %u%%", (unsigned)g_tel.percent);
        ui_set_text(w_state, stbuf);
    } else {
        ui_set_bg(w_dot, dot_colors[s]);
        ui_set_text(w_state, state_names[s]);
    }

    int online = (s != OFFLINE);
    int abl_on = online && ((g_tel.flags & FLAG_ABL_ACTIVE) != 0);
    int abl_ok = online && ((g_tel.flags & FLAG_ABL_VALID) != 0);

    for (int i = 0; i < 9; ++i)
        ui_set_bg(w_grid[i], abl_ok ? (abl_on ? 0x34D399 : 0x94A3B8) : 0x475569);
    ui_set_hidden(w_no_mesh, abl_ok || !online);
    int usb = g_usb_mode == USB_NET_NCM || g_usb_mode == USB_NET_RNDIS;
    int bars = !usb && g_wifi_bars;
    for (int i = 0; i < 4; ++i) {
        ui_set_hidden(w_bars[i], !bars);
        ui_set_bg(w_bars[i], i < g_wifi_bars ? 0x56DFBB : 0x475569);
    }
    ui_set_hidden(w_network, bars);
    ui_set_text(w_network, usb ? LV_SYMBOL_USB : LV_SYMBOL_WIFI);
    ui_set_tc(w_network, usb || g_wifi_ip[0] ? 0x56DFBB :
              (!strcmp(g_wifi_state, "CONNECTING") || !strcmp(g_wifi_state, "DHCP")) ? 0xFBBF24 : 0x475569);

    char buf[48];
    if (!online) {
        ui_set_text(w_noz_val, "--.- C");
        ui_set_text(w_noz_tgt, "/ --");
        ui_set_bar(w_noz_bar, 0);
        ui_set_text(w_bed_val, "--.- C");
        ui_set_text(w_bed_tgt, "/ --");
        ui_set_bar(w_bed_bar, 0);
        ui_set_text(w_coord_lbl, "X --   Y --   Z --");
        ui_set_text(w_fan_lbl, "F --");
    } else {
        snprintf(buf, sizeof buf, "%.1f C", g_tel.nozzle_temp / 10.0);
        ui_set_text(w_noz_val, buf);
        snprintf(buf, sizeof buf, "/ %d", (int)g_tel.nozzle_target);
        ui_set_text(w_noz_tgt, buf);
        ui_set_bar(w_noz_bar, clamp_int(g_tel.nozzle_temp / 10, 0, 260));

        snprintf(buf, sizeof buf, "%.1f C", g_tel.bed_temp / 10.0);
        ui_set_text(w_bed_val, buf);
        snprintf(buf, sizeof buf, "/ %d", (int)g_tel.bed_target);
        ui_set_text(w_bed_tgt, buf);
        ui_set_bar(w_bed_bar, clamp_int(g_tel.bed_temp / 10, 0, 110));

        snprintf(buf, sizeof buf, "X%.1f  Y%.1f  Z%.2f",
                 g_tel.pos_x / 100.0, g_tel.pos_y / 100.0, g_tel.pos_z / 100.0);
        ui_set_text(w_coord_lbl, buf);
        snprintf(buf, sizeof buf, "F%d%%", fan_pct());
        ui_set_text(w_fan_lbl, buf);
    }
}

static void render(void) {
    render_header_and_telemetry();

    int online = (g_tel.state != OFFLINE);
    int show_offline = !online;
    int show_dash    = online && (g_page == PAGE_DASH);
    int show_print   = online && (g_page == PAGE_PRINTING);
    int show_list    = online && !show_dash && !show_print;
    int show_confirm = online && (g_confirm != CONFIRM_NONE);

    ui_set_hidden(w_offline_layer, !show_offline);
    ui_set_hidden(w_dash_layer,    !show_dash);
    ui_set_hidden(w_print_layer,   !show_print);
    ui_set_hidden(w_list_layer,    !show_list);
    ui_set_hidden(w_confirm_layer, !show_confirm);

    if (show_offline) {
        char fbuf[104];
        if (read_sysfs_line("/tmp/marlin_fault.last", fbuf, sizeof fbuf) > 0 && fbuf[0]) {
            snprintf(g_last_fault, sizeof g_last_fault, "%s", fbuf);
        }
        if (g_last_fault[0]) {
            char msg[160];
            snprintf(msg, sizeof msg, "%.96s\n\nPower cycle printer", g_last_fault);
            ui_set_bd(w_offline_card, 0xEF4444);
            ui_set_text(w_offline_ico, LV_SYMBOL_WARNING);
            ui_set_tc(w_offline_ico, 0xEF4444);
            ui_set_text(w_offline_ttl, "PRINTER HALTED");
            ui_set_tc(w_offline_ttl, 0xFCA5A5);
            ui_set_text(w_offline_msg, msg);
            ui_set_tc(w_offline_msg, 0xFEE2E2);
            ui_set_text(w_hint, "MCU HALTED  |  Logged to marlin_fault.log");
        } else {
            ui_set_bd(w_offline_card, 0x334155);
            ui_set_text(w_offline_ico, LV_SYMBOL_USB);
            ui_set_tc(w_offline_ico, 0x56DFBB);
            ui_set_text(w_offline_ttl, "MARLIN SCREEN");
            ui_set_tc(w_offline_ttl, 0xF8FAFC);
            ui_set_text(w_offline_msg, "Waiting for Marlin link\non UART2 (250000 8N1)");
            ui_set_tc(w_offline_msg, 0x94A3B8);
            ui_set_text(w_hint, "UART2 250000 8N1  |  Waiting for printer");
        }
        return;
    }

    if (show_dash) {
        char sub[24];
        if (g_plr.valid)
            snprintf(sub, sizeof sub, "PLR Ready!");
        else
            snprintf(sub, sizeof sub, "%d file%s", g_file_count, g_file_count == 1 ? "" : "s");
        ui_set_text(w_tile_sub[0], sub);
        if (g_tel.nozzle_target > 0 || g_tel.bed_target > 0)
            snprintf(sub, sizeof sub, "%d / %d C", (int)g_tel.nozzle_target, (int)g_tel.bed_target);
        else
            snprintf(sub, sizeof sub, "Preheat / Fan");
        ui_set_text(w_tile_sub[1], sub);
        ui_set_text(w_tile_sub[2], (g_tel.flags & FLAG_HOMED_ALL) == FLAG_HOMED_ALL ? "Homed" : "Home / Jog");
        snprintf(sub, sizeof sub, "Z %+.2f", g_tel.z_offset / 100.0);
        ui_set_text(w_tile_sub[3], sub);
        ui_set_text(w_tile_sub[4], (g_tel.flags & FLAG_CAN_EXTRUDE) ? "Ready" : "Load / Chg");
        ui_set_text(w_tile_sub[5], "EEPROM / PID");
        ui_set_text(w_tile_sub[6], usb_mode_short(sub, sizeof sub));
        ui_set_text(w_tile_sub[7], "Kill Printer");

        for (int i = 0; i < DASH_TILES; ++i) {
            int sel = (i == g_dash_sel);
            int is_estop = (i == 7);
            uint32_t bg = is_estop ? (sel ? 0xDC2626 : 0x5C1419) : (sel ? 0x115E59 : 0x141E2E);
            uint32_t bd = is_estop ? (sel ? 0xFECACA : 0xB91C1C) : (sel ? 0x2DD4BF : 0x23334B);
            uint32_t ic = is_estop ? (sel ? 0xFFFFFF : 0xFCA5A5) : (sel ? 0xFFFFFF : 0x56DFBB);
            uint32_t lc = is_estop ? (sel ? 0xFFFFFF : 0xFEE2E2) : 0xF8FAFC;
            uint32_t sc = is_estop ? (sel ? 0xFEE2E2 : 0xFCA5A5) : (sel ? 0xCCFBF1 : 0x94A3B8);
            ui_set_bg(w_tiles[i], bg);
            ui_set_bd(w_tiles[i], bd);
            ui_set_tc(w_tile_ico[i], ic);
            ui_set_tc(w_tile_lbl[i], lc);
            ui_set_tc(w_tile_sub[i], sc);
        }
        ui_set_hidden(w_wait_banner, !(g_tel.flags & FLAG_WAIT_USER));
    } else if (show_print) {
        char fn_disp[120];
        if (g_tel.flags2 & FLAG2_LOCAL_SD_JOB)
            snprintf(fn_disp, sizeof fn_disp, "[MCU TF] %.47s", *g_local_opened ? g_local_opened : "SD Job");
        else if (!strncmp(g_opened, "usb/", 4))
            snprintf(fn_disp, sizeof fn_disp, "[USB] %.92s", g_opened + 4);
        else
            snprintf(fn_disp, sizeof fn_disp, "%.96s", *g_opened ? g_opened : "Virtual Storage Job");
        ui_set_text(w_print_file, fn_disp);
        ui_set_arc(w_print_arc, g_tel.percent);
        ui_set_arc_col(w_print_arc, g_tel.state == PAUSED ? 0xEAB308 : 0x14B8A6);

        char buf[64];
        snprintf(buf, sizeof buf, "%u%%", (unsigned)g_tel.percent);
        ui_set_text(w_print_pct, buf);
        fmt_duration(g_tel.elapsed_s, buf, sizeof buf);
        ui_set_text(w_print_time, buf);

        if (g_tel.flags2 & FLAG2_LINK_PAUSED)
            snprintf(buf, sizeof buf, "Link paused - reconnecting...");
        else if (g_tel.flags & FLAG_WAIT_USER)
            snprintf(buf, sizeof buf, "Waiting user - Click Continue");
        else
            snprintf(buf, sizeof buf, "Spd %u%%  |  Flw %u%%  |  Z %+.2f",
                     (unsigned)g_tel.feedrate, (unsigned)g_tel.flowrate, g_tel.z_offset / 100.0);
        ui_set_text(w_print_meta, buf);

        const char *b0 = (g_tel.flags2 & FLAG2_LINK_PAUSED) ? LV_SYMBOL_REFRESH " Sync..." :
                         (g_tel.flags & FLAG_WAIT_USER) ? LV_SYMBOL_OK " Continue" :
                         g_tel.state == PRINTING ? LV_SYMBOL_PAUSE " Pause" :
                         g_tel.state == SELECTED ? LV_SYMBOL_PLAY " Start" :
                         g_tel.state == PAUSED   ? LV_SYMBOL_PLAY " Resume" : "...";
        ui_set_text(w_print_btn_lbls[0], b0);
        ui_set_text(w_print_btn_lbls[1], LV_SYMBOL_SETTINGS " Tune");
        ui_set_text(w_print_btn_lbls[2], LV_SYMBOL_CLOSE " Cancel Print");

        for (int i = 0; i < PRINT_BTNS; ++i) {
            int sel = (i == g_print_sel);
            uint32_t bg = sel ? (i == 2 ? 0xB91C1C : 0x115E59) : (i == 2 ? 0x26151B : 0x141E2E);
            uint32_t bd = sel ? (i == 2 ? 0xFCA5A5 : 0x2DD4BF) : (i == 2 ? 0x5C2229 : 0x23334B);
            ui_set_bg(w_print_btns[i], bg);
            ui_set_bd(w_print_btns[i], bd);
        }
    } else {
        rebuild_rows();
        char sc[32];
        if (g_row_count > 0) snprintf(sc, sizeof sc, "%d/%d", g_list_sel + 1, g_row_count);
        else sc[0] = 0;
        ui_set_text(w_list_scroll, sc);

        for (int i = 0; i < VISIBLE_ROWS; ++i) {
            int idx = g_list_top + i;
            if (idx < g_row_count) {
                const ListRow *r = &g_rows[idx];
                int sel = (idx == g_list_sel);
                int ed = sel && g_editing;
                ui_set_hidden(w_row_box[i], 0);
                ui_set_text(w_row_l[i], r->left);
                ui_set_text(w_row_r[i], r->right);
                lv_label_long_mode_t lm = sel ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_DOT;
                if (lv_label_get_long_mode(w_row_l[i]) != lm)
                    lv_label_set_long_mode(w_row_l[i], lm);

                uint32_t bg = ed ? 0xB45309 : sel ? (r->danger ? 0x991B1B : 0x115E59) : 0x141E2E;
                uint32_t bd = ed ? 0xFCD34D : sel ? (r->danger ? 0xFCA5A5 : 0x2DD4BF) : 0x1E2D44;
                uint32_t lc = sel ? 0xFFFFFF : (r->danger ? 0xFCA5A5 : 0xE2E8F0);
                uint32_t rc = ed ? 0xFEF08A : sel ? 0xCCFBF1 : (r->editable ? 0x38BDF8 : 0x94A3B8);

                ui_set_bg(w_row_box[i], bg);
                ui_set_bd(w_row_box[i], bd);
                ui_set_tc(w_row_l[i], lc);
                ui_set_tc(w_row_r[i], rc);
            } else {
                ui_set_hidden(w_row_box[i], 1);
            }
        }
    }

    // Confirm overlay on top of active layer
    if (show_confirm) {
        int danger = (g_confirm != CONFIRM_START_PRINT && g_confirm != CONFIRM_PLR);
        if (g_confirm == CONFIRM_START_PRINT) {
            ui_set_text(w_confirm_title, "Start Print?");
            ui_set_text(w_confirm_msg, g_selected_file.name);
            ui_set_text(w_confirm_lbls[0], "Back");
            ui_set_text(w_confirm_lbls[1], "Start Print");
        } else if (g_confirm == CONFIRM_PLR) {
            char pmsg[144];
            unsigned pct = g_plr.size ? (unsigned)((uint64_t)g_plr.pos * 100u / g_plr.size) : 0u;
            ui_set_text(w_confirm_title, "Resume Print?");
            snprintf(pmsg, sizeof pmsg, "%.96s\nZ=%.2f mm  (%u%%)",
                     g_plr.file, g_plr.z_cmm / 100.0, pct);
            ui_set_text(w_confirm_msg, pmsg);
            ui_set_text(w_confirm_lbls[0], "Later");
            ui_set_text(w_confirm_lbls[1], "Resume Print");
        } else if (g_confirm == CONFIRM_CANCEL_PRINT) {
            ui_set_text(w_confirm_title, "Cancel Print?");
            ui_set_text(w_confirm_msg, "Stop the active print job immediately?");
            ui_set_text(w_confirm_lbls[0], "Keep Printing");
            ui_set_text(w_confirm_lbls[1], "Cancel Print");
        } else if (g_confirm == CONFIRM_FACTORY_RESET) {
            ui_set_text(w_confirm_title, "Factory Reset?");
            ui_set_text(w_confirm_msg, "Reset EEPROM to defaults (M502 + M500)?");
            ui_set_text(w_confirm_lbls[0], "Back");
            ui_set_text(w_confirm_lbls[1], "Reset EEPROM");
        } else if (g_confirm == CONFIRM_PID_HOTEND) {
            ui_set_text(w_confirm_title, "PID Nozzle?");
            ui_set_text(w_confirm_msg, "Run 5-cycle PID autotune at 200C?");
            ui_set_text(w_confirm_lbls[0], "Back");
            ui_set_text(w_confirm_lbls[1], "Start PID");
        } else if (g_confirm == CONFIRM_PID_BED) {
            ui_set_text(w_confirm_title, "PID Bed?");
            ui_set_text(w_confirm_msg, "Run 5-cycle PID autotune at 60C?");
            ui_set_text(w_confirm_lbls[0], "Back");
            ui_set_text(w_confirm_lbls[1], "Start PID");
        } else if (g_confirm == CONFIRM_USB_RAW) {
            ui_set_text(w_confirm_title, "Export Full SD?");
            ui_set_text(w_confirm_msg, "Expose whole SD card over USB? Unmounts GCODE cache until switched back.");
            ui_set_text(w_confirm_lbls[0], "Back");
            ui_set_text(w_confirm_lbls[1], "Export SD");
        } else if (g_confirm == CONFIRM_FLASH_MCU) {
            char fmsg[144];
            ui_set_text(w_confirm_title, "Flash MCU?");
            snprintf(fmsg, sizeof fmsg, "Stage %.90s to MCU TF card & reboot?",
                     g_selected_fw < g_fw_file_count ? g_fw_files[g_selected_fw].name : "");
            ui_set_text(w_confirm_msg, fmsg);
            ui_set_text(w_confirm_lbls[0], "Back");
            ui_set_text(w_confirm_lbls[1], "Flash MCU");
        } else if (g_confirm == CONFIRM_ESTOP) {
            ui_set_text(w_confirm_title, "EMERGENCY STOP");
            ui_set_text(w_confirm_msg, "Halt printer immediately (requires reboot)?");
            ui_set_text(w_confirm_lbls[0], "Cancel");
            ui_set_text(w_confirm_lbls[1], "KILL PRINTER");
        }
        for (int i = 0; i < 2; ++i) {
            int sel = (i == g_confirm_sel);
            uint32_t bg = sel ? (i == 1 && danger ? 0xDC2626 : 0x0F766E) : 0x1E293B;
            uint32_t bd = sel ? (i == 1 && danger ? 0xFCA5A5 : 0x5EEAD4) : 0x334155;
            ui_set_bg(w_confirm_btns[i], bg);
            ui_set_bd(w_confirm_btns[i], bd);
        }
    }

    // Footer hint or active toast
    uint32_t now = millis();
    if (g_toast_until && (int32_t)(g_toast_until - now) > 0) {
        ui_set_tc(w_hint, 0x5EEAD4);
        ui_set_text(w_hint, g_toast);
    } else {
        g_toast_until = 0;
        ui_set_tc(w_hint, 0x94A3B8);
        if (g_confirm != CONFIRM_NONE)
            ui_set_text(w_hint, "Turn: Choose  |  Click: Confirm");
        else if (g_editing)
            ui_set_text(w_hint, "EDIT: Turn to adjust  |  Click: Done");
        else if (g_page == PAGE_DASH)
            ui_set_text(w_hint, "Turn: Select  |  Click: Open");
        else
            ui_set_text(w_hint, "Turn: Browse  |  Click: Run  |  Hold: Back");
    }
}

static void web_get_snapshot(WebSnapshot *out) {
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_web_mtx);
    out->state         = g_tel.state;
    out->percent       = g_tel.percent;
    out->nozzle_temp   = g_tel.nozzle_temp;
    out->nozzle_target = g_tel.nozzle_target;
    out->bed_temp      = g_tel.bed_temp;
    out->bed_target    = g_tel.bed_target;
    out->pos_x         = g_tel.pos_x;
    out->pos_y         = g_tel.pos_y;
    out->pos_z         = g_tel.pos_z;
    out->pos_e         = g_tel.pos_e;
    out->z_offset      = g_tel.z_offset;
    out->feedrate      = g_tel.feedrate;
    out->flowrate      = g_tel.flowrate;
    out->fan_speed     = g_tel.fan_speed;
    out->flags         = g_tel.flags;
    out->flags2        = g_tel.flags2;
    out->elapsed_s     = g_tel.elapsed_s;
    out->cmd_sdpos     = g_tel.cmd_sdpos;
    out->job_filesize  = g_tel.job_filesize;
    memcpy(out->opened, g_opened, sizeof out->opened);
    out->opened[sizeof out->opened - 1] = 0;
    memcpy(out->local_opened, g_local_opened, sizeof out->local_opened);
    out->local_opened[sizeof out->local_opened - 1] = 0;
    out->plr_valid = g_plr.valid;
    memcpy(out->plr_file, g_plr.file, sizeof out->plr_file);
    out->plr_file[sizeof out->plr_file - 1] = 0;
    out->plr_z_cmm = g_plr.z_cmm;
    out->plr_pos   = g_plr.pos;
    out->plr_size  = g_plr.size;
    out->usb_network = web_usb_network;
    out->wifi_bars = web_wifi_bars;
    out->diagnostics = g_diag;
    memcpy(out->usb_mode, web_usb_mode, sizeof web_usb_mode);
    pthread_mutex_unlock(&g_web_mtx);
}

static int web_get_mcu_files(char names[][97], char dos[][16], uint32_t *sizes, int max_n, int *scanning) {
    pthread_mutex_lock(&g_web_mtx);
    int n = g_mcu_file_count < max_n ? g_mcu_file_count : max_n;
    for (int i = 0; i < n; ++i) {
        memcpy(names[i], g_mcu_files[i].name, 97);
        memcpy(dos[i], g_mcu_files[i].dos, 16);
        if (sizes) sizes[i] = g_mcu_files[i].size;
    }
    if (scanning) *scanning = g_mcu_scanning;
    pthread_mutex_unlock(&g_web_mtx);
    return n;
}

static void web_send_action(uint8_t act, const void *pay, size_t len) {
    if (len > 100) return;
    uint8_t msg[5 + 100];
    pthread_mutex_lock(&g_web_mtx);
    if (g_tel.state == OFFLINE) {
        pthread_mutex_unlock(&g_web_mtx);
        return;
    }
    memcpy(msg, g_session, 4);
    pthread_mutex_unlock(&g_web_mtx);
    msg[4] = act;
    if (len && pay) memcpy(msg + 5, pay, len);
    send(g_channel, msg, 5 + len, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void web_send_gcode(const char *cmd) {
    if (!cmd) return;
    size_t n = strlen(cmd);
    if (!n || n > 63) return;
    web_send_action(ACT_GCODE, cmd, n);
}

static void web_trigger_plr(int resume_not_discard) {
    g_web_plr_req = resume_not_discard ? 1 : 2;
}

static void web_notify_files_changed(void) {
    g_web_files_dirty = 1;
}

// EVENT is padded to 96 bytes by the server. SD entries use these bytes for names.
static void decode_diagnostics(const uint8_t *t) {
    if (t[45] != 0xFF || t[56] != 0xD4) return;
    g_diag.valid = 1;
    g_diag.max_gap = get32u(t + 57);
    g_diag.rx_errors = get32u(t + 61);
    g_diag.retries = get32u(t + 65);
    g_diag.link_pauses = get32u(t + 69);
    g_diag.reason = t[73];
    g_diag.extended = t[74] == 0xD5;
    if (!g_diag.extended) return;
    g_diag.failure = t[75];
    g_diag.sent = t[76];
    g_diag.length = t[77];
    g_diag.letter = t[78];
    g_diag.code = get16u(t + 79);
    g_diag.fault_ms = get32u(t + 81);
    g_diag.fault_pos = get32u(t + 85);
    g_diag.gap_g28 = get16u(t + 89);
    g_diag.gap_g29 = get16u(t + 91);
    g_diag.gap_eeprom = get16u(t + 93);
}

int main(int argc, char **argv) {
    if (argc != 3 || display_init()) return 1;
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    g_channel = atoi(argv[1]);
    g_root = argv[2];
    g_tel.state = OFFLINE;
    g_tel.feedrate = 100;
    g_tel.flowrate = 100;

    lv_tick_set_cb(millis);
    layout();
    plr_init_path();
    scan_files();
    plr_load();
    poll_usb_state();
    render();

    int web_port = 80;
    const char *env_port = getenv("MARLIN_WEB_PORT");
    if (env_port) web_port = atoi(env_port);
    if (web_port > 0) {
        WebBridge wb = {
            .gcode_dir = g_root,
            .get_snapshot = web_get_snapshot,
            .get_mcu_files = web_get_mcu_files,
            .send_action = web_send_action,
            .send_gcode = web_send_gcode,
            .trigger_plr = web_trigger_plr,
            .notify_files_changed = web_notify_files_changed
        };
        web_server_start(&wb, web_port);
    }

    uint32_t last_rx = millis();
    uint32_t last_draw = 0;

    for (;;) {
        uint8_t msg[4 + EVENT_PAYLOAD_BYTES + sizeof g_opened];
        int urgent_dirty = 0;
        int tel_dirty = 0;

        // Drain all queued packets immediately so fast knob rotation never lags behind
        for (int burst = 0; burst < 16; ++burst) {
            ssize_t got = recv(g_channel, msg, sizeof msg, MSG_DONTWAIT);
            if (got != (ssize_t)sizeof msg || msg[4] >= OFFLINE) break;

            last_rx = millis();
            const uint8_t *t = msg + 4;
            int sess_changed = memcmp(g_session, msg, 4) != 0;
            int state_changed = (t[0] != g_tel.state) || sess_changed;

            pthread_mutex_lock(&g_web_mtx);
            if (sess_changed) {
                memset(&g_diag, 0, sizeof g_diag);
                memcpy(g_session, msg, 4);
                g_confirm = CONFIRM_NONE;
                g_editing = 0;
                g_last_fault[0] = 0;
                unlink("/tmp/marlin_fault.last");
            }
            memcpy(g_opened, msg + 4 + EVENT_PAYLOAD_BYTES, sizeof g_opened);
            g_opened[sizeof g_opened - 1] = 0;

            uint8_t prev_state = g_tel.state;
            uint8_t prev_pct = g_tel.percent;
            int8_t delta = (int8_t)t[2];
            uint8_t buttons = t[3];

            g_tel.state          = t[0];
            g_tel.percent        = t[1];
            g_tel.nozzle_temp    = get16s(t + 4);
            g_tel.nozzle_target  = get16s(t + 6);
            g_tel.bed_temp       = get16s(t + 8);
            g_tel.bed_target     = get16s(t + 10);
            g_tel.pos_x          = get32s(t + 12);
            g_tel.pos_y          = get32s(t + 16);
            g_tel.pos_z          = get32s(t + 20);
            g_tel.z_offset       = get16s(t + 24);
            g_tel.feedrate       = get16u(t + 26);
            g_tel.flowrate       = get16u(t + 28);
            g_tel.fan_speed      = t[30];
            g_tel.flags          = t[31];
            g_tel.elapsed_s      = get32u(t + 32);
            g_tel.cmd_sdpos      = get32u(t + 36);
            g_tel.pos_e          = get32s(t + 40);
            g_tel.flags2         = t[44];
            g_tel.sd_entry_idx   = t[45];
            g_tel.sd_entry_count = get16u(t + 46);
            g_tel.sd_entry_size  = get32u(t + 48);
            g_tel.job_filesize   = get32u(t + 52);
            decode_diagnostics(t);
            memcpy(g_tel.sd_name, t + 56, 39);
            g_tel.sd_name[39] = 0;
            trim_utf8(g_tel.sd_name);

            // Process streamed MCU SD entries or active local SD filename
            if (g_tel.sd_entry_idx < MAX_FILES && g_tel.sd_name[0]) {
                int idx = (int)g_tel.sd_entry_idx;
                if (idx == 0) { g_mcu_file_count = 0; g_mcu_scanning = 1; }
                const char *tab = strchr(g_tel.sd_name, '\t');
                if (tab) {
                    size_t dn = (size_t)(tab - g_tel.sd_name);
                    if (dn >= sizeof g_mcu_files[idx].dos) dn = sizeof g_mcu_files[idx].dos - 1;
                    memcpy(g_mcu_files[idx].dos, g_tel.sd_name, dn);
                    g_mcu_files[idx].dos[dn] = 0;
                    snprintf(g_mcu_files[idx].name, sizeof g_mcu_files[idx].name, "%.38s", tab + 1);
                } else {
                    snprintf(g_mcu_files[idx].dos, sizeof g_mcu_files[idx].dos, "%.15s", g_tel.sd_name);
                    snprintf(g_mcu_files[idx].name, sizeof g_mcu_files[idx].name, "%.39s", g_tel.sd_name);
                }
                g_mcu_files[idx].size = g_tel.sd_entry_size;
                g_mcu_files[idx].mtime = get32u(t + 52); // packed FAT date/time during a directory scan
                g_tel.job_filesize = 0;
                if (idx + 1 > g_mcu_file_count) g_mcu_file_count = idx + 1;
                urgent_dirty = 1;
            } else if (g_tel.sd_entry_idx == 0xFE) {
                if (!g_tel.sd_entry_count) g_mcu_file_count = 0;
                qsort(g_mcu_files, g_mcu_file_count, sizeof g_mcu_files[0], compare_files);
                g_mcu_scanning = 0;
                urgent_dirty = 1;
            } else if (g_tel.sd_entry_idx == 0xFD && g_tel.sd_name[0]) {
                snprintf(g_local_opened, sizeof g_local_opened, "%.39s", g_tel.sd_name);
            }
            pthread_mutex_unlock(&g_web_mtx);

            if (g_tel.state == FINISHING || (prev_state == PRINTING && g_tel.state == IDLE && prev_pct >= 99)) {
                plr_clear();
            }

            if (state_changed) {
                urgent_dirty = 1;
                if (is_job_state(g_tel.state)) {
                    g_plr_step = PLR_IDLE;
                    if (!is_job_state(prev_state) || g_page != PAGE_TUNE) {
                        g_page = PAGE_PRINTING;
                        g_print_sel = 0;
                        g_confirm = CONFIRM_NONE;
                        g_editing = 0;
                    }
                } else {
                    if (is_job_state(prev_state) || prev_state == OFFLINE || sess_changed) {
                        g_page = PAGE_DASH;
                        g_dash_sel = 0;
                        g_confirm = CONFIRM_NONE;
                        g_editing = 0;
                        scan_files();
                        plr_load();
                        if (g_tel.state == IDLE && g_plr.valid && !g_plr_prompted) {
                            g_plr_prompted = 1;
                            open_confirm(CONFIRM_PLR);
                        }
                    }
                }
            }

            if (!state_changed && (delta || buttons)) {
                handle_input(delta, buttons);
                urgent_dirty = 1;
            }
            tel_dirty = 1;
        }

        uint32_t now = millis();
        if (g_tel.state != OFFLINE && now - last_rx > 1500u) {
            pthread_mutex_lock(&g_web_mtx);
            g_tel.state = OFFLINE;
            pthread_mutex_unlock(&g_web_mtx);
            g_confirm = CONFIRM_NONE;
            g_editing = 0;
            g_plr_step = PLR_IDLE;
            urgent_dirty = 1;
        }
        if (g_web_files_dirty && g_confirm == CONFIRM_NONE) {
            g_web_files_dirty = 0;
            scan_files();
            scan_fw_files();
            urgent_dirty = 1;
        }
        if (g_web_plr_req) {
            int req = g_web_plr_req;
            g_web_plr_req = 0;
            if (req == 1) plr_start_recovery();
            else if (req == 2) { plr_clear(); show_toast("PLR record cleared"); }
            urgent_dirty = 1;
        }
        plr_save_if_needed(now);
        plr_tick(now);
        if (g_toast_until && (int32_t)(g_toast_until - now) <= 0) {
            urgent_dirty = 1;
        }
        if (now - g_last_usb_poll >= (g_page == PAGE_USB ? 2000u : 5000u)) {
            poll_usb_state();
            g_last_usb_poll = now;
            if (g_page == PAGE_USB || g_page == PAGE_DASH) tel_dirty = 1;
        }
        if (now - g_last_ota_poll >= 500u) {
            poll_ota_request();
            g_last_ota_poll = now;
        }
        if (urgent_dirty || (tel_dirty && now - last_draw >= 250u) || now - last_draw >= 1000u) {
            render();
            last_draw = now;
        }
        uint32_t wait_ms = lv_timer_handler();
        if (wait_ms > 40u) wait_ms = 40u;
        if (wait_ms < 10u) wait_ms = 10u;
        struct pollfd pfd = { .fd = g_channel, .events = POLLIN, .revents = 0 };
        poll(&pfd, 1, (int)wait_ms);
    }
}
