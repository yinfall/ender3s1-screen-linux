// SPDX-License-Identifier: GPL-2.0-or-later
// Native LVGL smoke test. Run in a temporary directory, never on the target.
#define _GNU_SOURCE
#include <assert.h>
#define main screen_main
#include "main.c"
#undef main
// Simulate a screen with no RTC, without touching the host clock.
#define time(p) ((time_t)0)
#include "web_server.c"
#undef time

static void capture(const char *path) {
    setenv("MARLIN_TEST_FRAME", path, 1);
    render();
    lv_refr_now(NULL);
}

static void check_api(void (*handler)(int), const char *expected) {
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    handler(pair[0]);
    close(pair[0]);
    char data[32768];
    ssize_t len = recv(pair[1], data, sizeof data - 1, MSG_WAITALL);
    assert(len > 0);
    data[len] = 0;
    assert(strstr(data, expected));
    close(pair[1]);
}

int main(void) {
    char dir[] = "./list-XXXXXX";
    g_root = mkdtemp(dir);
    assert(g_root);
    for (int n = 0; n < 132; ++n) {
        char path[160];
        snprintf(path, sizeof path, "%s/%s%03d.gcode", dir, n == 131 ? "实体模型" : "part", n);
        int fd = open(path, O_CREAT | O_WRONLY, 0600);
        assert(fd >= 0);
        close(fd);
        if (n > 129) stamp_upload(dir, path, n == 131 ? "uploaded=1766700000" : "uploaded=1766800000");
    }
    scan_files();
    assert(g_file_count == 128 && !strcmp(g_files[0].name, "实体模型131.gcode"));
    assert(g_files[0].order == 2 && g_files[1].order == 1);
    assert(g_files[0].mtime == 1766700000 && g_files[1].mtime == 1766800000);
    char filename[97];
    assert(sanitize_filename("一二三四五.gcode", ".gcode", 14, filename, sizeof filename));
    assert(!strcmp(filename, "一二.gcode"));
    char tail[] = "测试\xe4\xb8";
    trim_utf8(tail);
    assert(!strcmp(tail, "测试"));
    assert(signal_bars("-55", 0) == 4 && signal_bars("-56", 4) == 4);
    assert(signal_bars("-65", 0) == 3 && signal_bars("-72", 0) == 2);
    assert(signal_bars("-78", 0) == 1 && !signal_bars("", 4));
    assert(!display_init());
    lv_tick_set_cb(millis);
    layout();
    lv_font_glyph_dsc_t glyph = {0};
    assert(lv_font_get_glyph_dsc(lv_obj_get_style_text_font(w_print_file, 0), &glyph, 0x5B9E, 0));
    assert(glyph.resolved_font == &han14);
    g_wifi_bars = 3;
    g_tel.flags = FLAG_ABL_ACTIVE | FLAG_ABL_VALID;
    g_tel.feedrate = g_tel.flowrate = 100;
    g_tel.pos_x = 13550;
    g_tel.pos_y = 9570;
    g_tel.pos_z = 20;
    g_page = PAGE_FILES;
    g_media = MEDIA_VIRTUAL;
    capture("files.raw");
    g_page = PAGE_PRINTING;
    g_tel.state = PRINTING;
    g_tel.percent = 42;
    g_tel.elapsed_s = 9540;
    g_tel.nozzle_temp = 2450;
    g_tel.nozzle_target = 245;
    g_tel.bed_temp = 700;
    g_tel.bed_target = 70;
    strcpy(g_opened, "实体34_PETG_7h35m.gcode");
    capture("print.raw");
    g_usb_mode = USB_NET_NCM;
    capture("usb.raw");
    uint8_t event[96] = { [45]=0xFF, [56]=0xD4, [57]=23, [73]=1 };
    decode_diagnostics(event);
    assert(g_diag.valid && !g_diag.extended);
    event[74]=0xD5; event[75]=3; event[76]=62; event[77]=111;
    event[78]='G'; event[79]=29; event[85]=11; event[86]=49;
    event[93]=0x7A; event[94]=5;
    decode_diagnostics(event);
    assert(g_diag.extended && g_diag.sent == 62 && g_diag.length == 111);
    // SD filenames reuse the diagnostic bytes, even if they contain a marker.
    event[45] = 0;
    event[75] = 0;
    decode_diagnostics(event);
    assert(g_diag.extended && g_diag.failure == 3);
    g_bridge.get_snapshot = web_get_snapshot;
    g_bridge.gcode_dir = g_root;
    web_usb_network = 1;
    check_api(handle_status, "\"usb_network\":1");
    check_api(handle_status, "\"last_pause_reason\":\"link\"");
    check_api(handle_status, "\"max_service_gap_ms\":23");
    check_api(handle_status, "\"last_link_fault\":\"tx_stalled\"");
    check_api(handle_status, "\"fault_command\":\"G29\"");
    check_api(handle_status, "\"fault_file_pos\":12555");
    check_api(handle_status, "\"eeprom_gap_ms\":1402");
    // An older MCU sends only D4. Never expose the previous D5 fault.
    event[45] = 0xFF;
    memset(event + 74, 0, sizeof event - 74);
    decode_diagnostics(event);
    assert(g_diag.valid && !g_diag.extended);
    check_api(handle_files_all, "\"local\":[{\"name\":\"实体模型131.gcode\"");
    puts("PASS local uploads, 128-file limit, UTF-8, Han glyphs, RSSI, status and file APIs");
}
