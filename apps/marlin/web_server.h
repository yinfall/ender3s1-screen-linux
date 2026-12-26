// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stddef.h>
#include <stdint.h>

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
    int32_t pos_e;         // 0.01 mm
    int16_t z_offset;      // 0.01 mm
    uint16_t feedrate;     // %
    uint16_t flowrate;     // %
    uint8_t fan_speed;     // 0..255
    uint8_t flags;
    uint8_t flags2;
    uint32_t elapsed_s;
    uint32_t cmd_sdpos;
    uint32_t job_filesize;
    char opened[97];
    char local_opened[48];
    int plr_valid;
    char plr_file[97];
    int32_t plr_z_cmm;
    uint32_t plr_pos;
    uint32_t plr_size;
    char usb_mode[24];
    uint8_t usb_network, wifi_bars;
    struct {
        uint32_t max_gap, rx_errors, retries, link_pauses;
        uint8_t valid, reason, extended, failure, sent, length, letter;
        uint16_t code, gap_g28, gap_g29, gap_eeprom;
        uint32_t fault_ms, fault_pos;
    } diagnostics;
} WebSnapshot;

typedef struct {
    const char *gcode_dir;
    void (*get_snapshot)(WebSnapshot *out);
    int  (*get_mcu_files)(char names[][97], char dos[][16], uint32_t *sizes, int max_n, int *scanning);
    void (*send_action)(uint8_t act, const void *pay, size_t len);
    void (*send_gcode)(const char *cmd);
    void (*trigger_plr)(int resume_not_discard);
    void (*notify_files_changed)(void);
} WebBridge;

int web_server_start(const WebBridge *bridge, int port);
void web_server_stop(void);
