#ifndef KLIPPER_CLIENT_H
#define KLIPPER_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#define KLIPPER_MAX_FILES 64
#define KLIPPER_MESH_MAX  7

typedef struct {
    char path[192];       /* Exact UTF-8 filename for Moonraker API */
    char display[64];     /* Clean ASCII-safe display label */
    long long size;
    double modified;
} KlipperFile;

typedef struct {
    int connected;
    char host_ip[32];
    char klippy_state[24];    /* ready / shutdown / error / startup / offline */
    char print_state[24];     /* standby / printing / paused / complete / cancelled / error */
    char filename[192];
    char filename_disp[64];

    float extruder_temp;
    float extruder_target;
    int can_extrude;
    float bed_temp;
    float bed_target;

    float progress;           /* 0.0 .. 1.0 */
    float print_duration;
    float total_duration;

    float pos_x;
    float pos_y;
    float pos_z;
    float z_offset;
    char homed_axes[8];

    float speed_factor;       /* 1.0 = 100% */
    float extrude_factor;     /* 1.0 = 100% */
    float fan_speed;          /* 0.0 .. 1.0 */

    /* Bed mesh heightmap */
    char mesh_profile[32];
    int mesh_rows;
    int mesh_cols;
    float mesh_pts[KLIPPER_MESH_MAX][KLIPPER_MESH_MAX];
    float mesh_min;
    float mesh_max;

    char last_msg[64];
} KlipperState;

int klipper_client_start(void);
void klipper_client_stop(void);

void klipper_get_state(KlipperState *out);
void klipper_request_file_list(void);
size_t klipper_get_files(KlipperFile *out, size_t max_out, int *out_loading);

void klipper_send_gcode(const char *gcode);
void klipper_start_print(const char *filename);
void klipper_pause_print(void);
void klipper_resume_print(void);
void klipper_cancel_print(void);
void klipper_emergency_stop(void);
void klipper_firmware_restart(void);

#endif /* KLIPPER_CLIENT_H */
