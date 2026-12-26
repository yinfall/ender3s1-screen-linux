// SPDX-License-Identifier: GPL-2.0-or-later
// Lightweight embedded HTTP/1.1 + Web UI + OrcaSlicer (OctoPrint & Moonraker) server
// Designed for F1C100s (32 MB DDR): fixed 16 KB streaming upload buffer, zero dynamic leaks.
#define _GNU_SOURCE
#include "web_server.h"
#include "web_html.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum {
    W_IDLE = 0, W_OPENING = 1, W_SELECTED = 2, W_PRINTING = 3,
    W_PAUSED = 4, W_FINISHING = 5, W_BUSY = 6, W_FAILED = 7, W_OFFLINE = 8
};

enum {
    W_ACT_START = 1,
    W_ACT_PAUSE = 2,
    W_ACT_RESUME = 3,
    W_ACT_CANCEL = 4,
    W_ACT_GCODE = 5,
    W_ACT_SET_HOTEND = 6,
    W_ACT_SET_BED = 7,
    W_ACT_SET_FAN = 8,
    W_ACT_SET_FEEDRATE = 9,
    W_ACT_SET_FLOW = 10,
    W_ACT_BABYSTEP_Z = 11,
    W_ACT_SET_LEVELING = 12,
    W_ACT_COOLDOWN = 13,
    W_ACT_USER_CONFIRM = 14,
    W_ACT_QUICK_STOP = 15,
    W_ACT_ESTOP = 16,
    W_ACT_SD_LIST = 17,
    W_ACT_START_LOCAL = 18,
    W_ACT_START_AT = 19,
    W_ACT_FLASH_MCU = 20
};

enum {
    WEB_MAX_HDR = 8192,
    WEB_MAX_BODY = 16384,
    WEB_UP_BUF = 16384,
    WEB_MAX_FILES = 128
};

static WebBridge g_bridge;
static int g_listen_fd = -1;
static volatile int g_running = 0;
static pthread_t g_thread;
static int g_thread_started = 0;

// ---- Dynamic string builder (small responses, capped) ----
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int err;
} SBuf;

static void sb_init(SBuf *s, size_t cap) {
    s->buf = (char *)malloc(cap);
    s->len = 0;
    s->cap = s->buf ? cap : 0;
    s->err = s->buf ? 0 : 1;
    if (s->buf) s->buf[0] = 0;
}

static void sb_free(SBuf *s) {
    free(s->buf);
    s->buf = NULL;
    s->len = s->cap = 0;
}

static void sb_reserve(SBuf *s, size_t extra) {
    if (s->err) return;
    if (s->len + extra + 1 <= s->cap) return;
    size_t ncap = s->cap ? s->cap * 2 : 4096;
    while (ncap < s->len + extra + 1) ncap *= 2;
    if (ncap > 262144) { s->err = 1; return; }
    char *nb = (char *)realloc(s->buf, ncap);
    if (!nb) { s->err = 1; return; }
    s->buf = nb;
    s->cap = ncap;
}

static void sb_putc(SBuf *s, char c) {
    sb_reserve(s, 1);
    if (s->err) return;
    s->buf[s->len++] = c;
    s->buf[s->len] = 0;
}

static void sb_puts(SBuf *s, const char *str) {
    size_t n = strlen(str);
    sb_reserve(s, n);
    if (s->err) return;
    memcpy(s->buf + s->len, str, n);
    s->len += n;
    s->buf[s->len] = 0;
}

static void sb_printf(SBuf *s, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) { s->err = 1; return; }
    sb_reserve(s, (size_t)need);
    if (s->err) return;
    va_start(ap, fmt);
    vsnprintf(s->buf + s->len, s->cap - s->len, fmt, ap);
    va_end(ap);
    s->len += (size_t)need;
}

static void sb_jstr(SBuf *s, const char *str) {
    sb_putc(s, '"');
    for (const unsigned char *p = (const unsigned char *)str; p && *p; ++p) {
        switch (*p) {
            case '"':  sb_puts(s, "\\\""); break;
            case '\\': sb_puts(s, "\\\\"); break;
            case '\b': sb_puts(s, "\\b"); break;
            case '\f': sb_puts(s, "\\f"); break;
            case '\n': sb_puts(s, "\\n"); break;
            case '\r': sb_puts(s, "\\r"); break;
            case '\t': sb_puts(s, "\\t"); break;
            default:
                if (*p < 0x20) sb_printf(s, "\\u%04x", (unsigned)*p);
                else sb_putc(s, (char)*p);
                break;
        }
    }
    sb_putc(s, '"');
}

// ---- Low-level socket helpers ----
static int send_all(int fd, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0) {
        ssize_t w = send(fd, p, len, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += (size_t)w;
        len -= (size_t)w;
    }
    return 0;
}

static void send_resp(int fd, int code, const char *status, const char *ctype,
                      const char *extra_hdr, const void *body, size_t blen) {
    char hdr[640];
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Api-Key, Authorization\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n"
        "%s\r\n",
        code, status, ctype, blen, extra_hdr ? extra_hdr : "");
    if (n > 0) send_all(fd, hdr, (size_t)n);
    if (body && blen > 0) send_all(fd, body, blen);
}

static void send_json(int fd, int code, const char *status, const char *json) {
    send_resp(fd, code, status, "application/json; charset=utf-8", NULL, json, strlen(json));
}

static void send_sb(int fd, int code, const char *status, SBuf *s) {
    if (s->err || !s->buf) send_json(fd, 500, "Internal Server Error", "{\"error\":\"oom\"}");
    else send_resp(fd, code, status, "application/json; charset=utf-8", NULL, s->buf, s->len);
}

static void send_204(int fd) {
    send_resp(fd, 204, "No Content", "text/plain", NULL, "", 0);
}

static void send_err(int fd, int code, const char *status, const char *msg) {
    SBuf s;
    sb_init(&s, 256);
    sb_puts(&s, "{\"error\":");
    sb_jstr(&s, msg);
    sb_puts(&s, "}");
    send_sb(fd, code, status, &s);
    sb_free(&s);
}

// ---- URL & JSON helpers ----
static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dsz, int plus_as_space) {
    size_t di = 0;
    for (size_t si = 0; src[si] && di + 1 < dsz; ++si) {
        if (src[si] == '%' && src[si + 1] && src[si + 2]) {
            int hi = hex_val(src[si + 1]);
            int lo = hex_val(src[si + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[di++] = (char)((hi << 4) | lo);
                si += 2;
                continue;
            }
        }
        dst[di++] = (plus_as_space && src[si] == '+') ? ' ' : src[si];
    }
    dst[di] = 0;
}

static int query_param(const char *query, const char *key, char *out, size_t osz) {
    if (!query || !*query) return 0;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && !strncmp(p, key, klen) && p[klen] == '=') {
            char raw[256];
            size_t vlen = seg - klen - 1;
            if (vlen >= sizeof raw) vlen = sizeof raw - 1;
            memcpy(raw, p + klen + 1, vlen);
            raw[vlen] = 0;
            url_decode(raw, out, osz, 1);
            return 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

static const char *json_find_key(const char *json, const char *key) {
    if (!json) return NULL;
    char pat[80];
    snprintf(pat, sizeof pat, "\"%.70s\"", key);
    size_t plen = strlen(pat);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + plen;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
        if (*q == ':') {
            ++q;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
            return q;
        }
        p += plen;
    }
    return NULL;
}

static int json_get_str(const char *json, const char *key, char *out, size_t osz) {
    const char *p = json_find_key(json, key);
    if (!p || *p != '"') return 0;
    ++p;
    size_t di = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            switch (e) {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case '"': c = '"'; break;
                case '\\': c = '\\'; break;
                case '/': c = '/'; break;
                default: c = e; break;
            }
        }
        if (di + 1 < osz) out[di++] = c;
    }
    out[di] = 0;
    return 1;
}

static int json_get_int(const char *json, const char *key, int *out) {
    const char *p = json_find_key(json, key);
    if (!p) return 0;
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        *out = (int)strtol(p, NULL, 10);
        return 1;
    }
    return 0;
}

static int json_get_double(const char *json, const char *key, double *out) {
    const char *p = json_find_key(json, key);
    if (!p) return 0;
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        *out = strtod(p, NULL);
        return 1;
    }
    return 0;
}

static int json_get_bool(const char *json, const char *key, int *out) {
    const char *p = json_find_key(json, key);
    if (!p) return 0;
    if (!strncasecmp(p, "true", 4) || *p == '1') { *out = 1; return 1; }
    if (!strncasecmp(p, "false", 5) || *p == '0') { *out = 0; return 1; }
    if (*p == '"') {
        if (!strncasecmp(p + 1, "true", 4) || p[1] == '1') { *out = 1; return 1; }
        if (!strncasecmp(p + 1, "false", 5) || p[1] == '0') { *out = 0; return 1; }
    }
    return 0;
}

// ---- System & file utilities ----
static int is_job_active(uint8_t s) {
    return s == W_OPENING || s == W_SELECTED || s == W_PRINTING || s == W_PAUSED || s == W_FINISHING;
}

static const char *octo_state_text(uint8_t s) {
    switch (s) {
        case W_IDLE:      return "Operational";
        case W_OPENING:   return "Starting";
        case W_SELECTED:  return "Operational";
        case W_PRINTING:  return "Printing";
        case W_PAUSED:    return "Paused";
        case W_FINISHING: return "Finishing";
        case W_BUSY:      return "Operational";
        case W_FAILED:    return "Error";
        default:          return "Offline";
    }
}

static const char *moon_print_state(uint8_t s) {
    switch (s) {
        case W_OPENING:
        case W_SELECTED:
        case W_PRINTING:
        case W_FINISHING: return "printing";
        case W_PAUSED:    return "paused";
        case W_FAILED:    return "error";
        default:          return "standby";
    }
}

static void get_mem_free_mb(int *free_mb) {
    *free_mb = 0;
    FILE *fp = fopen("/proc/meminfo", "r");
    if (!fp) return;
    char line[128];
    unsigned long avail_kb = 0, free_kb = 0;
    while (fgets(line, sizeof line, fp)) {
        if (!strncmp(line, "MemAvailable:", 13)) sscanf(line + 13, "%lu", &avail_kb);
        else if (!strncmp(line, "MemFree:", 8)) sscanf(line + 8, "%lu", &free_kb);
    }
    fclose(fp);
    unsigned long kb = avail_kb ? avail_kb : free_kb;
    *free_mb = (int)((kb + 512UL) / 1024UL);
}

static void get_disk_space(const char *path, uint64_t *free_b, uint64_t *total_b) {
    *free_b = 0;
    *total_b = 0;
    struct statvfs sv;
    if (path && statvfs(path, &sv) == 0) {
        *free_b = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
        *total_b = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
    }
}

#include "file_list.h"
#include <sys/file.h>
typedef FileEntry WebFile;

// ext4 keeps the sequence on the inode through the atomic upload rename.
// A missing xattr on legacy files falls back to mtime.
static void stamp_upload(const char *dir, const char *tmp, const char *query) {
    int parent = open(dir, O_RDONLY | O_DIRECTORY);
    int fd = open(tmp, O_WRONLY | O_NOFOLLOW);
    if (fd >= 0 && parent >= 0 && !flock(parent, LOCK_EX)) {
        uint64_t next = file_order(parent) + 1;
        if (!fsetxattr(parent, ORDER_KEY, &next, sizeof next, 0))
            fsetxattr(fd, ORDER_KEY, &next, sizeof next, 0);
        flock(parent, LOCK_UN);
        // A browser timestamp is a file-local fallback, never a system clock setter.
        char value[24];
        if (time(NULL) < 1577836800 && query_param(query, "uploaded", value, sizeof value)) {
            char *end;
            long long stamp = strtoll(value, &end, 10);
            if (!*end && stamp >= 1577836800 && stamp <= INT32_MAX) {
                struct timespec times[2] = {{0, UTIME_OMIT}, {(time_t)stamp, 0}};
                futimens(fd, times);
            }
        }
        fsync(fd);
    }
    if (fd >= 0) close(fd);
    if (parent >= 0) close(parent);
}

static int sanitize_filename(const char *raw, const char *req_ext, int max_len, char *out, size_t osz) {
    if (!raw || !*raw) return 0;
    // Strip any path prefix (/ or \)
    const char *base = raw;
    for (const char *p = raw; *p; ++p) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    while (*base == '.' || *base == ' ') ++base;
    if (!*base) return 0;

    char clean[160];
    size_t ci = 0;
    for (const unsigned char *p = (const unsigned char *)base; *p && ci + 1 < sizeof clean; ++p) {
        if (*p < 0x20 || *p == '/' || *p == '\\' || *p == ':' || *p == '*' || *p == '?' || *p == '"' || *p == '<' || *p == '>' || *p == '|')
            clean[ci++] = '_';
        else
            clean[ci++] = (char)*p;
    }
    clean[ci] = 0;
    if (!ci) return 0;

    size_t elen = strlen(req_ext);
    int has_ext = (ci > elen && !strcasecmp(clean + ci - elen, req_ext));
    // Normalize .gco or .g to .gcode when uploading gcode
    if (!has_ext && !strcasecmp(req_ext, ".gcode")) {
        if (ci > 4 && !strcasecmp(clean + ci - 4, ".gco")) {
            clean[ci - 4] = 0;
            ci -= 4;
        } else if (ci > 2 && !strcasecmp(clean + ci - 2, ".g")) {
            clean[ci - 2] = 0;
            ci -= 2;
        }
    }
    size_t stem_len = has_ext ? (ci - elen) : ci;
    if (stem_len == 0) return 0;
    size_t max_stem = (size_t)max_len - elen;
    if (stem_len > max_stem) stem_len = max_stem;
    if (stem_len + elen + 1 > osz) return 0;

    memcpy(out, clean, stem_len);
    out[stem_len] = 0;
    trim_utf8(out);
    if (!*out) return 0;
    memcpy(out + strlen(out), req_ext, elen + 1);
    if (out[0] == '.') out[0] = '_';
    return 1;
}

static void send_gcode_multiline(const char *script) {
    if (!script || !g_bridge.send_gcode) return;
    const char *p = script;
    while (*p) {
        while (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        const char *nl = strpbrk(p, "\r\n");
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) --len;
        if (len > 0) {
            char line[64];
            if (len >= sizeof line) len = sizeof line - 1;
            memcpy(line, p, len);
            line[len] = 0;
            g_bridge.send_gcode(line);
        }
        if (!nl) break;
        p = nl + 1;
    }
}

static void send_action_i16_w(uint8_t act, int16_t val) {
    uint8_t b[2] = { (uint8_t)(val & 0xFF), (uint8_t)(((uint16_t)val) >> 8) };
    if (g_bridge.send_action) g_bridge.send_action(act, b, 2);
}

static void send_action_u8_w(uint8_t act, uint8_t val) {
    if (g_bridge.send_action) g_bridge.send_action(act, &val, 1);
}

typedef struct {
    char iface[20];
    char state[20];
    char ssid[40];
    char saved_ssid[40];
    char ip[24];
    char rssi[16];
} WifiInfo;

static void read_wifi_info(WifiInfo *w) {
    memset(w, 0, sizeof *w);
    snprintf(w->state, sizeof w->state, "NO_DEVICE");
    FILE *fp = fopen("/tmp/wifi.state", "r");
    if (fp) {
        char line[128];
        while (fgets(line, sizeof line, fp)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            if (!strncmp(line, "iface=", 6)) snprintf(w->iface, sizeof w->iface, "%.19s", line + 6);
            else if (!strncmp(line, "state=", 6)) snprintf(w->state, sizeof w->state, "%.19s", line + 6);
            else if (!strncmp(line, "ssid=", 5)) snprintf(w->ssid, sizeof w->ssid, "%.39s", line + 5);
            else if (!strncmp(line, "saved_ssid=", 11)) snprintf(w->saved_ssid, sizeof w->saved_ssid, "%.39s", line + 11);
            else if (!strncmp(line, "ip=", 3)) snprintf(w->ip, sizeof w->ip, "%.23s", line + 3);
            else if (!strncmp(line, "rssi=", 5)) snprintf(w->rssi, sizeof w->rssi, "%.15s", line + 5);
        }
        fclose(fp);
    }
    if (!w->saved_ssid[0]) {
        FILE *cf = fopen("/mnt/cache/wifi.conf", "r");
        if (cf) {
            char line[128];
            while (fgets(line, sizeof line, cf)) {
                char *nl = strpbrk(line, "\r\n");
                if (nl) *nl = 0;
                if (!strncmp(line, "SSID=", 5)) {
                    snprintf(w->saved_ssid, sizeof w->saved_ssid, "%.39s", line + 5);
                    break;
                }
            }
            fclose(cf);
        }
    }
}

static int wpa_ctrl_cmd(const char *iface, const char *cmd, char *out, size_t osz) {
    if (!iface || !*iface || !out || osz < 2) return -1;
    int s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct sockaddr_un loc, rem;
    memset(&loc, 0, sizeof loc);
    loc.sun_family = AF_UNIX;
    snprintf(loc.sun_path, sizeof loc.sun_path, "/tmp/wctrl_%d_%ld.sock", (int)getpid(), (long)time(NULL));
    unlink(loc.sun_path);
    if (bind(s, (struct sockaddr *)&loc, sizeof loc) != 0) {
        close(s);
        return -1;
    }
    memset(&rem, 0, sizeof rem);
    rem.sun_family = AF_UNIX;
    snprintf(rem.sun_path, sizeof rem.sun_path, "/var/run/wpa_supplicant/%.19s", iface);
    int ret = -1;
    if (connect(s, (struct sockaddr *)&rem, sizeof rem) == 0) {
        if (send(s, cmd, strlen(cmd), 0) == (ssize_t)strlen(cmd)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(s, &rfds);
            struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
            if (select(s + 1, &rfds, NULL, NULL, &tv) > 0) {
                ssize_t r = recv(s, out, osz - 1, 0);
                if (r > 0) {
                    out[r] = 0;
                    ret = (int)r;
                }
            }
        }
    }
    close(s);
    unlink(loc.sun_path);
    return ret;
}

static void handle_wifi_get(int fd) {
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    WifiInfo w;
    read_wifi_info(&w);
    SBuf s;
    sb_init(&s, 512);
    sb_puts(&s, "{\"state\":"); sb_jstr(&s, w.state);
    sb_puts(&s, ",\"iface\":"); sb_jstr(&s, w.iface);
    sb_puts(&s, ",\"ssid\":"); sb_jstr(&s, w.ssid);
    sb_puts(&s, ",\"saved_ssid\":"); sb_jstr(&s, w.saved_ssid);
    sb_puts(&s, ",\"ip\":"); sb_jstr(&s, w.ip);
    sb_puts(&s, ",\"rssi\":"); sb_jstr(&s, w.rssi);
    sb_puts(&s, ",\"usb_mode\":"); sb_jstr(&s, st.usb_mode);
    sb_puts(&s, "}");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_wifi_scan(int fd) {
    WifiInfo w;
    read_wifi_info(&w);
    if (!w.iface[0]) {
        send_json(fd, 200, "OK", "{\"networks\":[],\"msg\":\"未检测到无线网卡（请切到 USB Host 模式并插上 RTL8188CUS）\"}");
        return;
    }
    char resp[4096];
    if (wpa_ctrl_cmd(w.iface, "SCAN", resp, sizeof resp) > 0) {
        usleep(1200000);
    }
    int rlen = wpa_ctrl_cmd(w.iface, "SCAN_RESULTS", resp, sizeof resp);
    if (rlen <= 0) {
        send_json(fd, 200, "OK", "{\"networks\":[],\"msg\":\"wpa_supplicant 未就绪\"}");
        return;
    }
    SBuf s;
    sb_init(&s, 2048);
    sb_puts(&s, "{\"networks\":[");
    char seen[24][40];
    int nseen = 0;
    char *savep = NULL;
    char *line = strtok_r(resp, "\n", &savep);
    int first_line = 1;
    while (line && nseen < 24) {
        if (first_line) { first_line = 0; line = strtok_r(NULL, "\n", &savep); continue; }
        // Format: bssid \t freq \t signal \t flags \t ssid
        char *t1 = strchr(line, '\t');
        char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
        char *t4 = t3 ? strchr(t3 + 1, '\t') : NULL;
        if (t4) {
            *t3 = 0;
            *t4 = 0;
            const char *rssi = t2 + 1;
            const char *flags = t3 + 1;
            const char *ssid = t4 + 1;
            if (*ssid && strlen(ssid) < 40) {
                int dup = 0;
                for (int i = 0; i < nseen; ++i) {
                    if (!strcmp(seen[i], ssid)) { dup = 1; break; }
                }
                if (!dup) {
                    snprintf(seen[nseen], sizeof seen[nseen], "%.39s", ssid);
                    if (nseen) sb_putc(&s, ',');
                    int sec = (strstr(flags, "WPA") || strstr(flags, "WEP")) ? 1 : 0;
                    sb_puts(&s, "{\"ssid\":"); sb_jstr(&s, ssid);
                    sb_printf(&s, ",\"rssi\":%d,\"secure\":%s}", atoi(rssi), sec ? "true" : "false");
                    nseen++;
                }
            }
        }
        line = strtok_r(NULL, "\n", &savep);
    }
    sb_puts(&s, "]}");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_wifi_post(int fd, const char *body) {
    char act[24] = {0};
    if (json_get_str(body, "action", act, sizeof act) && !strcmp(act, "reconnect")) {
        int rfd = open("/tmp/wifi.reload", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (rfd >= 0) close(rfd);
        send_json(fd, 200, "OK", "{\"ok\":true,\"msg\":\"正在重新连接 WiFi...\"}");
        return;
    }

    char ssid[64] = {0}, psk[96] = {0};
    if (!json_get_str(body, "ssid", ssid, sizeof ssid) || !ssid[0]) {
        send_err(fd, 400, "Bad Request", "SSID 不能为空");
        return;
    }
    json_get_str(body, "psk", psk, sizeof psk);
    if (strpbrk(ssid, "\r\n") || strpbrk(psk, "\r\n")) {
        send_err(fd, 400, "Bad Request", "SSID 或密码包含非法换行符");
        return;
    }
    int sw_host = 0;
    json_get_bool(body, "switch_host", &sw_host);

    // Save to /mnt/cache/wifi.conf (atomic rename)
    const char *tmp_cfg = "/mnt/cache/wifi.conf.tmp";
    const char *dst_cfg = "/mnt/cache/wifi.conf";
    int cfd = open(tmp_cfg, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (cfd < 0) {
        // Fallback for non-target host test environments without /mnt/cache
        char alt_tmp[256], alt_dst[256];
        snprintf(alt_tmp, sizeof alt_tmp, "%.140s/wifi.conf.tmp", g_bridge.gcode_dir);
        snprintf(alt_dst, sizeof alt_dst, "%.140s/wifi.conf", g_bridge.gcode_dir);
        cfd = open(alt_tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (cfd < 0) {
            send_err(fd, 500, "Internal Server Error", "无法写入 wifi.conf");
            return;
        }
        char buf[192];
        int n = snprintf(buf, sizeof buf, "SSID=%s\nPSK=%s\n", ssid, psk);
        if (n > 0) (void)!write(cfd, buf, (size_t)n);
        fsync(cfd);
        close(cfd);
        rename(alt_tmp, alt_dst);
    } else {
        char buf[192];
        int n = snprintf(buf, sizeof buf, "SSID=%s\nPSK=%s\n", ssid, psk);
        if (n > 0) (void)!write(cfd, buf, (size_t)n);
        fsync(cfd);
        close(cfd);
        rename(tmp_cfg, dst_cfg);
    }
    int rfd = open("/tmp/wifi.reload", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (rfd >= 0) close(rfd);

    if (sw_host && access("/usr/bin/usbmode", X_OK) == 0) {
        send_json(fd, 200, "OK", "{\"ok\":true,\"msg\":\"WiFi 已保存，1秒后切换至 USB Host 模式，请插上无线网卡\"}");
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) {
                dup2(nul, 0); dup2(nul, 1); dup2(nul, 2);
                if (nul > 2) close(nul);
            }
            sleep(1);
            execl("/usr/bin/usbmode", "usbmode", "host", (char *)NULL);
            _exit(127);
        }
        return;
    }
    send_json(fd, 200, "OK", "{\"ok\":true,\"msg\":\"WiFi 配置已保存\"}");
}

// ---- Endpoint Handlers ----
static void handle_status(int fd) {
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    int mem_mb = 0;
    uint64_t dfree = 0, dtotal = 0;
    get_mem_free_mb(&mem_mb);
    get_disk_space(g_bridge.gcode_dir, &dfree, &dtotal);
    unsigned plr_pct = (st.plr_valid && st.plr_size) ? (unsigned)((uint64_t)st.plr_pos * 100u / st.plr_size) : 0u;

    SBuf s;
    sb_init(&s, 1024);
    sb_printf(&s,
        "{\"state\":%u,\"percent\":%u,"
        "\"nozzle\":%.1f,\"nozzle_target\":%d,"
        "\"bed\":%.1f,\"bed_target\":%d,"
        "\"x\":%.2f,\"y\":%.2f,\"z\":%.2f,\"e\":%.2f,"
        "\"z_offset\":%.2f,\"feedrate\":%u,\"flowrate\":%u,\"fan\":%u,"
        "\"flags\":%u,\"flags2\":%u,\"elapsed_s\":%u,"
        "\"cmd_sdpos\":%u,\"job_filesize\":%u,"
        "\"mem_free_mb\":%d,\"disk_free_mb\":%llu,\"disk_total_mb\":%llu,",
        (unsigned)st.state, (unsigned)st.percent,
        st.nozzle_temp / 10.0, (int)st.nozzle_target,
        st.bed_temp / 10.0, (int)st.bed_target,
        st.pos_x / 100.0, st.pos_y / 100.0, st.pos_z / 100.0, st.pos_e / 100.0,
        st.z_offset / 100.0, (unsigned)st.feedrate, (unsigned)st.flowrate, (unsigned)st.fan_speed,
        (unsigned)st.flags, (unsigned)st.flags2, (unsigned)st.elapsed_s,
        (unsigned)st.cmd_sdpos, (unsigned)st.job_filesize,
        mem_mb,
        (unsigned long long)(dfree / (1024ULL * 1024ULL)),
        (unsigned long long)(dtotal / (1024ULL * 1024ULL)));
    sb_puts(&s, "\"opened\":"); sb_jstr(&s, st.opened);
    sb_puts(&s, ",\"local_opened\":"); sb_jstr(&s, st.local_opened);
    sb_puts(&s, ",\"usb_mode\":"); sb_jstr(&s, st.usb_mode);
    WifiInfo wi;
    read_wifi_info(&wi);
    sb_printf(&s, ",\"wifi_bars\":%u,\"usb_network\":%u,\"wifi_rssi\":", st.wifi_bars, st.usb_network);
    sb_jstr(&s, wi.rssi);
    sb_puts(&s, ",\"wifi_state\":"); sb_jstr(&s, wi.state);
    sb_puts(&s, ",\"wifi_ip\":"); sb_jstr(&s, wi.ip);
    sb_puts(&s, ",\"wifi_ssid\":"); sb_jstr(&s, wi.ssid[0] ? wi.ssid : wi.saved_ssid);
    sb_puts(&s, ",\"plr\":{\"valid\":");
    sb_puts(&s, st.plr_valid ? "true" : "false");
    sb_puts(&s, ",\"file\":"); sb_jstr(&s, st.plr_file);
    sb_printf(&s, ",\"z\":%.2f,\"pos\":%u,\"size\":%u,\"percent\":%u}",
              st.plr_z_cmm / 100.0, (unsigned)st.plr_pos, (unsigned)st.plr_size, plr_pct);
    char fault_msg[104] = {0};
    {
        FILE *ff = fopen("/tmp/marlin_fault.last", "r");
        if (ff) {
            if (fgets(fault_msg, sizeof fault_msg, ff)) {
                char *nl = strpbrk(fault_msg, "\r\n");
                if (nl) *nl = 0;
            }
            fclose(ff);
        }
    }
    unsigned u_baud = 250000;
    unsigned long long u_frames = 0, u_retries = 0, u_crc = 0, u_resets = 0;
    {
        FILE *sf = fopen("/tmp/vs_stats", "r");
        if (sf) {
            char line[96];
            while (fgets(line, sizeof line, sf)) {
                if (!strncmp(line, "baud=", 5)) u_baud = (unsigned)strtoul(line + 5, NULL, 10);
                else if (!strncmp(line, "rx_frames=", 10)) u_frames = strtoull(line + 10, NULL, 10);
                else if (!strncmp(line, "rx_retries=", 11)) u_retries = strtoull(line + 11, NULL, 10);
                else if (!strncmp(line, "rx_crc_err=", 11)) u_crc = strtoull(line + 11, NULL, 10);
                else if (!strncmp(line, "session_resets=", 15)) u_resets = strtoull(line + 15, NULL, 10);
            }
            fclose(sf);
        }
    }
    sb_puts(&s, ",\"fault\":"); sb_jstr(&s, fault_msg);
    sb_printf(&s, ",\"uart\":{\"baud\":%u,\"rx_frames\":%llu,\"rx_retries\":%llu,\"rx_crc_err\":%llu,\"session_resets\":%llu",
              u_baud, u_frames, u_retries, u_crc, u_resets);
    if (st.diagnostics.valid) {
        static const char *const reasons[] = {"none", "link", "control", "filament_change", "runout", "park"};
        unsigned r = st.diagnostics.reason;
        sb_printf(&s, ",\"max_service_gap_ms\":%u,\"mcu_rx_crc_err\":%u,\"mcu_tx_retries\":%u,"
                      "\"link_pause_count\":%u,\"last_pause_reason\":\"%s\"",
                  st.diagnostics.max_gap, st.diagnostics.rx_errors, st.diagnostics.retries,
                  st.diagnostics.link_pauses, r < sizeof reasons / sizeof *reasons ? reasons[r] : "unknown");
        if (st.diagnostics.extended) {
            static const char *const failures[] = {"none", "session_changed", "rejected", "tx_stalled", "no_response"};
            const typeof(st.diagnostics) *d = &st.diagnostics;
            unsigned f = d->failure;
            char cmd[8] = "";
            if (d->letter >= 'A' && d->letter <= 'Z')
                snprintf(cmd, sizeof cmd, "%c%u", d->letter, d->code);
            sb_printf(&s, ",\"last_link_fault\":\"%s\",\"fault_command\":\"%s\",\"fault_uptime_ms\":%u,"
                          "\"fault_file_pos\":%u,\"fault_tx_sent\":%u,\"fault_tx_length\":%u,"
                          "\"g28_gap_ms\":%u,\"g29_gap_ms\":%u,\"eeprom_gap_ms\":%u",
                      f < sizeof failures / sizeof *failures ? failures[f] : "unknown", cmd,
                      d->fault_ms, d->fault_pos, d->sent, d->length, d->gap_g28, d->gap_g29, d->gap_eeprom);
        }
    }
    sb_puts(&s, "}}");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_files_all(int fd) {
    WebFile *local_f = (WebFile *)calloc(WEB_MAX_FILES, sizeof(WebFile));
    WebFile *usb_f = (WebFile *)calloc(WEB_MAX_FILES, sizeof(WebFile));
    WebFile *fw_f = (WebFile *)calloc(32, sizeof(WebFile));
    char (*mcu_names)[97] = (char (*)[97])calloc(WEB_MAX_FILES, 97);
    char (*mcu_dos)[16] = (char (*)[16])calloc(WEB_MAX_FILES, 16);
    uint32_t *mcu_sizes = (uint32_t *)calloc(WEB_MAX_FILES, sizeof(uint32_t));
    if (!local_f || !usb_f || !fw_f || !mcu_names || !mcu_dos || !mcu_sizes) {
        free(local_f); free(usb_f); free(fw_f); free(mcu_names); free(mcu_dos); free(mcu_sizes);
        send_err(fd, 500, "Internal Server Error", "oom");
        return;
    }

    int nl = list_dir_ext(g_bridge.gcode_dir, ".gcode", 92, local_f, WEB_MAX_FILES);
    int nu = list_dir_ext("/mnt/usb", ".gcode", 92, usb_f, WEB_MAX_FILES);
    int nf = list_dir_ext("/mnt/cache/FIRMWARE", ".bin", 90, fw_f, 32);
    int mcu_scan = 0;
    int nm = g_bridge.get_mcu_files ? g_bridge.get_mcu_files(mcu_names, mcu_dos, mcu_sizes, WEB_MAX_FILES, &mcu_scan) : 0;

    SBuf s;
    sb_init(&s, 4096);
    sb_puts(&s, "{\"local\":[");
    for (int i = 0; i < nl; ++i) {
        if (i) sb_putc(&s, ',');
        sb_puts(&s, "{\"name\":"); sb_jstr(&s, local_f[i].name);
        sb_printf(&s, ",\"size\":%u,\"mtime\":%u}", (unsigned)local_f[i].size, (unsigned)local_f[i].mtime);
    }
    sb_printf(&s, "],\"mcu_scanning\":%s,\"mcu\":[", mcu_scan ? "true" : "false");
    for (int i = 0; i < nm; ++i) {
        if (i) sb_putc(&s, ',');
        sb_puts(&s, "{\"name\":"); sb_jstr(&s, mcu_names[i]);
        sb_puts(&s, ",\"dos\":"); sb_jstr(&s, mcu_dos[i]);
        sb_printf(&s, ",\"size\":%u}", (unsigned)mcu_sizes[i]);
    }
    sb_puts(&s, "],\"usb\":[");
    for (int i = 0; i < nu; ++i) {
        if (i) sb_putc(&s, ',');
        sb_puts(&s, "{\"name\":"); sb_jstr(&s, usb_f[i].name);
        sb_printf(&s, ",\"size\":%u,\"mtime\":%u}", (unsigned)usb_f[i].size, (unsigned)usb_f[i].mtime);
    }
    sb_puts(&s, "],\"firmware\":[");
    for (int i = 0; i < nf; ++i) {
        if (i) sb_putc(&s, ',');
        sb_puts(&s, "{\"name\":"); sb_jstr(&s, fw_f[i].name);
        sb_printf(&s, ",\"size\":%u}", (unsigned)fw_f[i].size);
    }
    sb_puts(&s, "]}");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);

    free(local_f); free(usb_f); free(fw_f); free(mcu_names); free(mcu_dos); free(mcu_sizes);
}

static void handle_download(int fd, const char *query) {
    char raw[128], safe[97];
    if (!query_param(query, "name", raw, sizeof raw) || !sanitize_filename(raw, ".gcode", 92, safe, sizeof safe)) {
        send_err(fd, 400, "Bad Request", "invalid filename");
        return;
    }
    char path[256];
    snprintf(path, sizeof path, "%.140s/%.96s", g_bridge.gcode_dir, safe);
    struct stat st;
    int f = open(path, O_RDONLY);
    if (f < 0 || fstat(f, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (f >= 0) close(f);
        send_err(fd, 404, "Not Found", "file not found");
        return;
    }
    char hdr[512];
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Disposition: attachment; filename=\"%s\"\r\n"
        "Content-Length: %llu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n",
        safe, (unsigned long long)st.st_size);
    if (n > 0 && send_all(fd, hdr, (size_t)n) == 0) {
        uint8_t buf[8192];
        ssize_t r;
        while ((r = read(f, buf, sizeof buf)) > 0) {
            if (send_all(fd, buf, (size_t)r) != 0) break;
        }
    }
    close(f);
}

static void handle_control(int fd, const char *body) {
    char act[32] = {0};
    if (!json_get_str(body, "action", act, sizeof act)) {
        send_err(fd, 400, "Bad Request", "missing action");
        return;
    }
    if (!strcmp(act, "pause")) {
        g_bridge.send_action(W_ACT_PAUSE, NULL, 0);
    } else if (!strcmp(act, "resume")) {
        WebSnapshot st;
        g_bridge.get_snapshot(&st);
        g_bridge.send_action((st.flags & 0x20) ? W_ACT_USER_CONFIRM : W_ACT_RESUME, NULL, 0);
    } else if (!strcmp(act, "cancel")) {
        g_bridge.send_action(W_ACT_CANCEL, NULL, 0);
    } else if (!strcmp(act, "confirm")) {
        g_bridge.send_action(W_ACT_USER_CONFIRM, NULL, 0);
    } else if (!strcmp(act, "cooldown")) {
        g_bridge.send_action(W_ACT_COOLDOWN, NULL, 0);
    } else if (!strcmp(act, "quickstop")) {
        g_bridge.send_action(W_ACT_QUICK_STOP, NULL, 0);
    } else if (!strcmp(act, "estop")) {
        g_bridge.send_action(W_ACT_ESTOP, NULL, 0);
    } else if (!strcmp(act, "sd_list")) {
        send_action_i16_w(W_ACT_SD_LIST, 0);
    } else if (!strcmp(act, "hotend")) {
        int v = 0;
        if (json_get_int(body, "value", &v)) {
            if (v < 0) v = 0;
            if (v > 275) v = 275;
            send_action_i16_w(W_ACT_SET_HOTEND, (int16_t)v);
        }
    } else if (!strcmp(act, "bed")) {
        int v = 0;
        if (json_get_int(body, "value", &v)) {
            if (v < 0) v = 0;
            if (v > 120) v = 120;
            send_action_i16_w(W_ACT_SET_BED, (int16_t)v);
        }
    } else if (!strcmp(act, "fan")) {
        int v = 0;
        if (json_get_int(body, "value", &v)) {
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            send_action_u8_w(W_ACT_SET_FAN, (uint8_t)v);
        }
    } else if (!strcmp(act, "feedrate")) {
        int v = 100;
        if (json_get_int(body, "value", &v)) {
            if (v < 10) v = 10;
            if (v > 300) v = 300;
            send_action_i16_w(W_ACT_SET_FEEDRATE, (int16_t)v);
        }
    } else if (!strcmp(act, "flow")) {
        int v = 100;
        if (json_get_int(body, "value", &v)) {
            if (v < 50) v = 50;
            if (v > 200) v = 200;
            send_action_i16_w(W_ACT_SET_FLOW, (int16_t)v);
        }
    } else if (!strcmp(act, "babystep")) {
        int d = 0;
        if (json_get_int(body, "delta", &d)) {
            if (d < -50) d = -50;
            if (d > 50) d = 50;
            send_action_i16_w(W_ACT_BABYSTEP_Z, (int16_t)d);
        }
    } else if (!strcmp(act, "leveling")) {
        int en = 0;
        if (json_get_int(body, "enable", &en) || json_get_bool(body, "enable", &en)) {
            send_action_u8_w(W_ACT_SET_LEVELING, en ? 1 : 0);
        }
    } else if (!strcmp(act, "gcode")) {
        char cmd[256] = {0};
        if (json_get_str(body, "cmd", cmd, sizeof cmd)) send_gcode_multiline(cmd);
    } else if (!strcmp(act, "start")) {
        char fn[128] = {0}, safe[97];
        if (!json_get_str(body, "file", fn, sizeof fn) || !sanitize_filename(fn, ".gcode", 92, safe, sizeof safe)) {
            send_err(fd, 400, "Bad Request", "invalid file");
            return;
        }
        g_bridge.send_action(W_ACT_START, safe, strlen(safe));
    } else if (!strcmp(act, "start_local")) {
        char fn[64] = {0};
        if (!json_get_str(body, "file", fn, sizeof fn) || !fn[0] || strchr(fn, '/')) {
            send_err(fd, 400, "Bad Request", "invalid local file");
            return;
        }
        g_bridge.send_action(W_ACT_START_LOCAL, fn, strlen(fn));
    } else if (!strcmp(act, "start_usb")) {
        char fn[128] = {0}, safe[97];
        if (!json_get_str(body, "file", fn, sizeof fn) || !sanitize_filename(fn, ".gcode", 92, safe, sizeof safe)) {
            send_err(fd, 400, "Bad Request", "invalid usb file");
            return;
        }
        char vpath[104];
        snprintf(vpath, sizeof vpath, "usb/%.92s", safe);
        g_bridge.send_action(W_ACT_START, vpath, strlen(vpath));
    } else if (!strcmp(act, "flash_mcu")) {
        char fn[128] = {0}, safe[95];
        if (!json_get_str(body, "file", fn, sizeof fn) || !sanitize_filename(fn, ".bin", 90, safe, sizeof safe)) {
            send_err(fd, 400, "Bad Request", "invalid firmware file");
            return;
        }
        char vpath[100];
        snprintf(vpath, sizeof vpath, "fw/%.90s", safe);
        g_bridge.send_action(W_ACT_FLASH_MCU, vpath, strlen(vpath));
    } else if (!strcmp(act, "plr_resume")) {
        if (g_bridge.trigger_plr) g_bridge.trigger_plr(1);
    } else if (!strcmp(act, "plr_discard")) {
        if (g_bridge.trigger_plr) g_bridge.trigger_plr(0);
    } else {
        send_err(fd, 400, "Bad Request", "unknown action");
        return;
    }
    send_json(fd, 200, "OK", "{\"ok\":true,\"msg\":\"指令已发送\"}");
}

// ---- OctoPrint API (OrcaSlicer OctoPrint host type) ----
static void handle_octo_version(int fd) {
    send_json(fd, 200, "OK",
        "{\"api\":\"0.1\",\"server\":\"1.9.3\",\"text\":\"OctoPrint 1.9.3 (Ender-3 S1 Marlin Screen)\"}");
}

static void handle_octo_connection(int fd) {
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    SBuf s;
    sb_init(&s, 512);
    sb_puts(&s, "{\"current\":{\"state\":");
    sb_jstr(&s, octo_state_text(st.state));
    sb_puts(&s, ",\"port\":\"/dev/ttyS0\",\"baudrate\":500000,\"printerProfile\":\"_default\"},"
                "\"options\":{\"ports\":[\"/dev/ttyS0\"],\"baudrates\":[500000],"
                "\"printerProfiles\":[{\"id\":\"_default\",\"name\":\"Ender-3 S1\"}]}}");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_octo_printer(int fd) {
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    int op = (st.state != W_OFFLINE && st.state != W_FAILED);
    int pr = (st.state == W_OPENING || st.state == W_PRINTING || st.state == W_FINISHING);
    int pa = (st.state == W_PAUSED);
    int rd = (st.state == W_IDLE || st.state == W_SELECTED);
    int er = (st.state == W_FAILED);
    int cl = (st.state == W_OFFLINE || st.state == W_FAILED);

    SBuf s;
    sb_init(&s, 640);
    sb_printf(&s,
        "{\"temperature\":{"
        "\"tool0\":{\"actual\":%.1f,\"target\":%d.0,\"offset\":0},"
        "\"bed\":{\"actual\":%.1f,\"target\":%d.0,\"offset\":0}"
        "},\"state\":{\"text\":",
        st.nozzle_temp / 10.0, (int)st.nozzle_target,
        st.bed_temp / 10.0, (int)st.bed_target);
    sb_jstr(&s, octo_state_text(st.state));
    sb_printf(&s,
        ",\"flags\":{\"operational\":%s,\"paused\":%s,\"printing\":%s,"
        "\"cancelling\":false,\"pausing\":false,\"sdReady\":true,"
        "\"error\":%s,\"ready\":%s,\"closedOrError\":%s}}}",
        op ? "true" : "false", pa ? "true" : "false", pr ? "true" : "false",
        er ? "true" : "false", rd ? "true" : "false", cl ? "true" : "false");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_octo_job_get(int fd) {
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    int active = is_job_active(st.state);
    const char *fname = active ? ((st.flags2 & 2) ? st.local_opened : st.opened) : "";

    SBuf s;
    sb_init(&s, 512);
    sb_puts(&s, "{\"job\":{\"file\":{\"name\":");
    if (active && *fname) sb_jstr(&s, fname);
    else sb_puts(&s, "null");
    sb_printf(&s, ",\"origin\":\"local\",\"size\":%u},\"estimatedPrintTime\":null},"
                  "\"progress\":{\"completion\":%u.0,\"filepos\":%u,\"printTime\":%u,\"printTimeLeft\":null},\"state\":",
              active ? (unsigned)st.job_filesize : 0u,
              active ? (unsigned)st.percent : 0u,
              active ? (unsigned)st.cmd_sdpos : 0u,
              active ? (unsigned)st.elapsed_s : 0u);
    sb_jstr(&s, octo_state_text(st.state));
    sb_puts(&s, "}");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_octo_job_post(int fd, const char *body) {
    char cmd[32] = {0}, sub[32] = {0};
    json_get_str(body, "command", cmd, sizeof cmd);
    json_get_str(body, "action", sub, sizeof sub);
    if (!strcmp(cmd, "cancel")) {
        g_bridge.send_action(W_ACT_CANCEL, NULL, 0);
    } else if (!strcmp(cmd, "start")) {
        g_bridge.send_action(W_ACT_RESUME, NULL, 0);
    } else if (!strcmp(cmd, "pause")) {
        if (!strcmp(sub, "resume")) {
            WebSnapshot st;
            g_bridge.get_snapshot(&st);
            g_bridge.send_action((st.flags & 0x20) ? W_ACT_USER_CONFIRM : W_ACT_RESUME, NULL, 0);
        } else if (!strcmp(sub, "toggle")) {
            WebSnapshot st;
            g_bridge.get_snapshot(&st);
            g_bridge.send_action((st.flags & 0x20) ? W_ACT_USER_CONFIRM : (st.state == W_PAUSED ? W_ACT_RESUME : W_ACT_PAUSE), NULL, 0);
        } else {
            g_bridge.send_action(W_ACT_PAUSE, NULL, 0);
        }
    }
    send_204(fd);
}

static void handle_octo_files_get(int fd) {
    WebFile *files = (WebFile *)calloc(WEB_MAX_FILES, sizeof(WebFile));
    if (!files) { send_err(fd, 500, "Internal Server Error", "oom"); return; }
    int n = list_dir_ext(g_bridge.gcode_dir, ".gcode", 92, files, WEB_MAX_FILES);
    uint64_t dfree = 0, dtotal = 0;
    get_disk_space(g_bridge.gcode_dir, &dfree, &dtotal);

    SBuf s;
    sb_init(&s, 4096);
    sb_puts(&s, "{\"files\":[");
    for (int i = 0; i < n; ++i) {
        if (i) sb_putc(&s, ',');
        sb_puts(&s, "{\"name\":"); sb_jstr(&s, files[i].name);
        sb_puts(&s, ",\"path\":"); sb_jstr(&s, files[i].name);
        sb_printf(&s, ",\"type\":\"machinecode\",\"typePath\":[\"machinecode\",\"gcode\"],"
                      "\"origin\":\"local\",\"size\":%u,\"date\":%u}",
                  (unsigned)files[i].size, (unsigned)files[i].mtime);
    }
    sb_printf(&s, "],\"free\":%llu,\"total\":%llu}",
              (unsigned long long)dfree, (unsigned long long)dtotal);
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
    free(files);
}

static void handle_octo_file_select(int fd, const char *raw_name, const char *body) {
    char dec[128], safe[97];
    url_decode(raw_name, dec, sizeof dec, 0);
    if (!sanitize_filename(dec, ".gcode", 92, safe, sizeof safe)) {
        send_err(fd, 400, "Bad Request", "invalid filename");
        return;
    }
    char cmd[32] = {0};
    int want_print = 0;
    json_get_str(body, "command", cmd, sizeof cmd);
    json_get_bool(body, "print", &want_print);
    if (!strcmp(cmd, "select") && want_print) {
        g_bridge.send_action(W_ACT_START, safe, strlen(safe));
    }
    send_204(fd);
}

static void handle_file_delete(int fd, const char *raw_name, int moonraker_fmt) {
    char dec[128], safe[97];
    url_decode(raw_name, dec, sizeof dec, 0);
    if (!sanitize_filename(dec, ".gcode", 92, safe, sizeof safe)) {
        send_err(fd, 400, "Bad Request", "invalid filename");
        return;
    }
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    if (is_job_active(st.state) && !strcmp(st.opened, safe)) {
        send_err(fd, 409, "Conflict", "cannot delete active print file");
        return;
    }
    char full[256];
    snprintf(full, sizeof full, "%.140s/%.96s", g_bridge.gcode_dir, safe);
    if (unlink(full) != 0) {
        send_err(fd, 404, "Not Found", "file not found");
        return;
    }
    if (g_bridge.notify_files_changed) g_bridge.notify_files_changed();
    if (moonraker_fmt) {
        SBuf s;
        sb_init(&s, 256);
        sb_puts(&s, "{\"result\":{\"item\":{\"path\":");
        sb_jstr(&s, safe);
        sb_puts(&s, ",\"root\":\"gcodes\"},\"action\":\"delete_file\"}}");
        send_sb(fd, 200, "OK", &s);
        sb_free(&s);
    } else {
        send_204(fd);
    }
}

static void handle_octo_command(int fd, const char *body) {
    char single[128] = {0};
    if (json_get_str(body, "command", single, sizeof single)) {
        send_gcode_multiline(single);
    } else {
        const char *arr = json_find_key(body, "commands");
        if (arr && *arr == '[') {
            const char *p = arr + 1;
            while (*p && *p != ']') {
                while (*p && *p != '"' && *p != ']') ++p;
                if (*p != '"') break;
                ++p;
                char cmd[64];
                size_t ci = 0;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) ++p;
                    if (ci + 1 < sizeof cmd) cmd[ci++] = *p;
                    ++p;
                }
                cmd[ci] = 0;
                if (*p == '"') ++p;
                if (ci > 0) send_gcode_multiline(cmd);
            }
        }
    }
    send_204(fd);
}

static void handle_octo_tool(int fd, const char *body) {
    int t = 0;
    if (json_get_int(body, "tool0", &t)) {
        if (t < 0) t = 0;
        if (t > 275) t = 275;
        send_action_i16_w(W_ACT_SET_HOTEND, (int16_t)t);
    }
    send_204(fd);
}

static void handle_octo_bed(int fd, const char *body) {
    int t = 0;
    if (json_get_int(body, "target", &t)) {
        if (t < 0) t = 0;
        if (t > 120) t = 120;
        send_action_i16_w(W_ACT_SET_BED, (int16_t)t);
    }
    send_204(fd);
}

static void handle_octo_printhead(int fd, const char *body) {
    char cmd[32] = {0};
    if (!json_get_str(body, "command", cmd, sizeof cmd)) { send_204(fd); return; }
    if (!strcmp(cmd, "home")) {
        send_gcode_multiline("G28");
    } else if (!strcmp(cmd, "jog")) {
        double x = 0, y = 0, z = 0;
        int hx = json_get_double(body, "x", &x);
        int hy = json_get_double(body, "y", &y);
        int hz = json_get_double(body, "z", &z);
        if (hx || hy || hz) {
            char line[64] = "G0";
            char tmp[24];
            if (hx) { snprintf(tmp, sizeof tmp, " X%.2f", x); strncat(line, tmp, sizeof(line) - strlen(line) - 1); }
            if (hy) { snprintf(tmp, sizeof tmp, " Y%.2f", y); strncat(line, tmp, sizeof(line) - strlen(line) - 1); }
            if (hz) { snprintf(tmp, sizeof tmp, " Z%.2f", z); strncat(line, tmp, sizeof(line) - strlen(line) - 1); }
            strncat(line, hz ? " F600" : " F3000", sizeof(line) - strlen(line) - 1);
            send_gcode_multiline("G91");
            send_gcode_multiline(line);
            send_gcode_multiline("G90");
        }
    }
    send_204(fd);
}

// ---- Moonraker / Klipper API (OrcaSlicer Octo/Klipper host type) ----
static void handle_moon_server_info(int fd) {
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    int ok = (st.state != W_OFFLINE && st.state != W_FAILED);
    SBuf s;
    sb_init(&s, 384);
    sb_printf(&s,
        "{\"result\":{\"klippy_connected\":%s,\"klippy_state\":\"%s\","
        "\"components\":[\"file_manager\",\"machine\",\"history\"],"
        "\"failed_components\":[],\"registered_directories\":[\"gcodes\"],"
        "\"warnings\":[],\"websocket_count\":0,"
        "\"api_version\":[1,4,0],\"api_version_string\":\"1.4.0\","
        "\"moonraker_version\":\"v0.8.0-marlin-screen\"}}",
        ok ? "true" : "false", ok ? "ready" : "shutdown");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_moon_printer_info(int fd) {
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    int ok = (st.state != W_OFFLINE && st.state != W_FAILED);
    SBuf s;
    sb_init(&s, 320);
    sb_printf(&s,
        "{\"result\":{\"state\":\"%s\",\"state_message\":\"%s\","
        "\"hostname\":\"ender3s1-screen\",\"software_version\":\"Marlin-VS\"}}",
        ok ? "ready" : "shutdown", ok ? "Printer is ready" : "Printer offline");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_moon_files_list(int fd) {
    WebFile *files = (WebFile *)calloc(WEB_MAX_FILES, sizeof(WebFile));
    if (!files) { send_err(fd, 500, "Internal Server Error", "oom"); return; }
    int n = list_dir_ext(g_bridge.gcode_dir, ".gcode", 92, files, WEB_MAX_FILES);

    SBuf s;
    sb_init(&s, 4096);
    sb_puts(&s, "{\"result\":[");
    for (int i = 0; i < n; ++i) {
        if (i) sb_putc(&s, ',');
        sb_puts(&s, "{\"path\":"); sb_jstr(&s, files[i].name);
        sb_printf(&s, ",\"modified\":%u.0,\"size\":%u,\"permissions\":\"rw\"}",
                  (unsigned)files[i].mtime, (unsigned)files[i].size);
    }
    sb_puts(&s, "]}");
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
    free(files);
}

static void handle_moon_files_meta(int fd, const char *query) {
    char raw[128], safe[97];
    if (!query_param(query, "filename", raw, sizeof raw) || !sanitize_filename(raw, ".gcode", 92, safe, sizeof safe)) {
        send_err(fd, 400, "Bad Request", "invalid filename");
        return;
    }
    char full[256];
    struct stat st;
    snprintf(full, sizeof full, "%.140s/%.96s", g_bridge.gcode_dir, safe);
    if (stat(full, &st) != 0) {
        send_err(fd, 404, "Not Found", "file not found");
        return;
    }
    SBuf s;
    sb_init(&s, 256);
    sb_puts(&s, "{\"result\":{\"filename\":");
    sb_jstr(&s, safe);
    sb_printf(&s, ",\"size\":%llu,\"modified\":%lu.0}}",
              (unsigned long long)st.st_size, (unsigned long)st.st_mtime);
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

static void handle_moon_objects_query(int fd) {
    WebSnapshot st;
    g_bridge.get_snapshot(&st);
    int active = is_job_active(st.state);
    const char *fname = active ? ((st.flags2 & 2) ? st.local_opened : st.opened) : "";

    SBuf s;
    sb_init(&s, 1024);
    sb_printf(&s,
        "{\"result\":{\"eventtime\":0.0,\"status\":{"
        "\"extruder\":{\"temperature\":%.1f,\"target\":%d.0,\"power\":0.0},"
        "\"heater_bed\":{\"temperature\":%.1f,\"target\":%d.0,\"power\":0.0},"
        "\"fan\":{\"speed\":%.2f},"
        "\"gcode_move\":{\"speed_factor\":%.2f,\"extrude_factor\":%.2f,\"homing_origin\":[0,0,%.2f,0]},"
        "\"toolhead\":{\"position\":[%.2f,%.2f,%.2f,%.2f],\"homed_axes\":\"%s%s%s\"},"
        "\"virtual_sdcard\":{\"progress\":%.3f,\"is_active\":%s,\"file_position\":%u},"
        "\"display_status\":{\"progress\":%.3f,\"message\":\"\"},"
        "\"print_stats\":{\"filename\":",
        st.nozzle_temp / 10.0, (int)st.nozzle_target,
        st.bed_temp / 10.0, (int)st.bed_target,
        st.fan_speed / 255.0,
        st.feedrate / 100.0, st.flowrate / 100.0, st.z_offset / 100.0,
        st.pos_x / 100.0, st.pos_y / 100.0, st.pos_z / 100.0, st.pos_e / 100.0,
        (st.flags & 1) ? "x" : "", (st.flags & 2) ? "y" : "", (st.flags & 4) ? "z" : "",
        active ? (st.percent / 100.0) : 0.0, active ? "true" : "false", (unsigned)st.cmd_sdpos,
        active ? (st.percent / 100.0) : 0.0);
    sb_jstr(&s, fname);
    sb_printf(&s, ",\"total_duration\":%u.0,\"print_duration\":%u.0,\"state\":\"%s\"}}}}",
              (unsigned)st.elapsed_s, (unsigned)st.elapsed_s, moon_print_state(st.state));
    send_sb(fd, 200, "OK", &s);
    sb_free(&s);
}

// ---- Streaming multipart/form-data upload (16 KB fixed RAM buffer) ----
static uint8_t *memfind(uint8_t *hay, size_t hlen, const uint8_t *ndl, size_t nlen) {
    if (!nlen || nlen > hlen) return NULL;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        if (hay[i] == ndl[0] && memcmp(hay + i, ndl, nlen) == 0) return hay + i;
    }
    return NULL;
}

static int extract_boundary(const char *ctype, char *out, size_t osz) {
    const char *p = strcasestr(ctype, "boundary=");
    if (!p) return 0;
    p += 9;
    if (*p == '"') {
        ++p;
        const char *e = strchr(p, '"');
        if (!e) return 0;
        size_t n = (size_t)(e - p);
        if (!n || n + 1 > osz) return 0;
        memcpy(out, p, n);
        out[n] = 0;
        return 1;
    }
    size_t n = 0;
    while (p[n] && p[n] != ';' && p[n] != ' ' && p[n] != '\r' && p[n] != '\n') ++n;
    if (!n || n + 1 > osz) return 0;
    memcpy(out, p, n);
    out[n] = 0;
    return 1;
}

static int extract_quoted_attr(const char *hdr, const char *attr, char *out, size_t osz) {
    char pat[48];
    snprintf(pat, sizeof pat, "%s=\"", attr);
    const char *p = strcasestr(hdr, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t di = 0;
    while (*p && *p != '"' && *p != '\r' && *p != '\n') {
        if (di + 1 < osz) out[di++] = *p;
        ++p;
    }
    out[di] = 0;
    return di > 0;
}

static int validate_stm32f401_fw(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 16384 || st.st_size > 262144) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    uint8_t vec[8];
    ssize_t r = read(fd, vec, 8);
    close(fd);
    if (r != 8) return 0;
    uint32_t sp = (uint32_t)vec[0] | ((uint32_t)vec[1] << 8) | ((uint32_t)vec[2] << 16) | ((uint32_t)vec[3] << 24);
    uint32_t pc = (uint32_t)vec[4] | ((uint32_t)vec[5] << 8) | ((uint32_t)vec[6] << 16) | ((uint32_t)vec[7] << 24);
    if ((sp & 3u) != 0 || sp < 0x20000400u || sp > 0x20040000u) return 0;
    if ((pc & 1u) != 1u || pc < 0x08000000u || pc > 0x08080000u) return 0;
    return 1;
}

typedef enum {
    UP_OCTOPRINT = 0,
    UP_MOONRAKER = 1,
    UP_FIRMWARE  = 2
} UploadKind;

static void handle_multipart_upload(int fd, const char *ctype, const char *query,
                                    uint64_t content_len, const uint8_t *initial, size_t init_len,
                                    UploadKind kind) {
    char bstr[128];
    if (!extract_boundary(ctype, bstr, sizeof bstr)) {
        send_err(fd, 400, "Bad Request", "missing multipart boundary");
        return;
    }
    char delim[134], crlf_delim[136];
    snprintf(delim, sizeof delim, "--%s", bstr);
    snprintf(crlf_delim, sizeof crlf_delim, "\r\n--%s", bstr);
    size_t dlen = strlen(delim);
    size_t cdlen = strlen(crlf_delim);

    const char *dest_dir = (kind == UP_FIRMWARE) ? "/mnt/cache/FIRMWARE" : g_bridge.gcode_dir;
    const char *req_ext  = (kind == UP_FIRMWARE) ? ".bin" : ".gcode";
    int max_flen = (kind == UP_FIRMWARE) ? 90 : 92;
    if (kind == UP_FIRMWARE) mkdir("/mnt/cache/FIRMWARE", 0755);

    int want_print = 0;
    char qtmp[16];
    if (query_param(query, "print", qtmp, sizeof qtmp)) {
        if (!strcasecmp(qtmp, "true") || !strcmp(qtmp, "1")) want_print = 1;
    }

    uint8_t *buf = (uint8_t *)malloc(WEB_UP_BUF);
    if (!buf) { send_err(fd, 500, "Internal Server Error", "oom"); return; }

    size_t blen = 0;
    uint64_t remaining = content_len;
    if (init_len > 0) {
        size_t copy = init_len > WEB_UP_BUF ? WEB_UP_BUF : init_len;
        memcpy(buf, initial, copy);
        blen = copy;
        if (remaining >= copy) remaining -= copy;
        else remaining = 0;
    }

    enum { MP_PREAMBLE, MP_PART_HDR, MP_FILE_DATA, MP_FIELD_DATA, MP_DONE } state = MP_PREAMBLE;
    int out_fd = -1;
    char tmp_path[272] = {0};
    char final_path[256] = {0};
    char safe_name[97] = {0};
    char field_name[48] = {0};
    char field_val[64] = {0};
    size_t field_vlen = 0;
    uint64_t file_written = 0;
    int file_saved = 0;
    int conflict = 0;
    int io_err = 0;

    for (;;) {
        // Refill buffer if space available and bytes remain
        if (remaining > 0 && blen < WEB_UP_BUF - 1) {
            size_t want = WEB_UP_BUF - 1 - blen;
            if ((uint64_t)want > remaining) want = (size_t)remaining;
            ssize_t r = recv(fd, buf + blen, want, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { remaining = 0; }
            else { blen += (size_t)r; remaining -= (uint64_t)r; }
        }

        int progress = 1;
        while (progress && state != MP_DONE) {
            progress = 0;
            if (state == MP_PREAMBLE) {
                uint8_t *m = memfind(buf, blen, (const uint8_t *)delim, dlen);
                if (m) {
                    size_t off = (size_t)(m - buf) + dlen;
                    if (off + 2 <= blen) {
                        if (buf[off] == '-' && buf[off + 1] == '-') {
                            state = MP_DONE;
                        } else if (buf[off] == '\r' && buf[off + 1] == '\n') {
                            off += 2;
                            memmove(buf, buf + off, blen - off);
                            blen -= off;
                            state = MP_PART_HDR;
                            progress = 1;
                        }
                    }
                } else if (blen > dlen + 4) {
                    size_t keep = dlen + 4;
                    memmove(buf, buf + blen - keep, keep);
                    blen = keep;
                }
            } else if (state == MP_PART_HDR) {
                uint8_t *he = memfind(buf, blen, (const uint8_t *)"\r\n\r\n", 4);
                if (he) {
                    size_t hlen = (size_t)(he - buf);
                    char phdr[1024];
                    size_t cp = hlen < sizeof(phdr) - 1 ? hlen : sizeof(phdr) - 1;
                    memcpy(phdr, buf, cp);
                    phdr[cp] = 0;

                    size_t consume = hlen + 4;
                    memmove(buf, buf + consume, blen - consume);
                    blen -= consume;

                    field_name[0] = 0;
                    field_val[0] = 0;
                    field_vlen = 0;
                    char raw_fn[160] = {0};
                    extract_quoted_attr(phdr, "name", field_name, sizeof field_name);
                    int has_fn = extract_quoted_attr(phdr, "filename", raw_fn, sizeof raw_fn);

                    if (has_fn && !file_saved) {
                        if (sanitize_filename(raw_fn, req_ext, max_flen, safe_name, sizeof safe_name)) {
                            WebSnapshot st;
                            g_bridge.get_snapshot(&st);
                            if (kind != UP_FIRMWARE && is_job_active(st.state) && !strcmp(st.opened, safe_name)) {
                                conflict = 1;
                            } else {
                                snprintf(final_path, sizeof final_path, "%.140s/%.96s", dest_dir, safe_name);
                                snprintf(tmp_path, sizeof tmp_path, "%.140s/.%.96s.tmp", dest_dir, safe_name);
                                out_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                                if (out_fd < 0) io_err = 1;
                                file_written = 0;
                            }
                        } else {
                            io_err = 1;
                        }
                        state = MP_FILE_DATA;
                    } else {
                        state = MP_FIELD_DATA;
                    }
                    progress = 1;
                } else if (blen >= WEB_UP_BUF - 1) {
                    io_err = 1;
                    state = MP_DONE;
                }
            } else if (state == MP_FILE_DATA || state == MP_FIELD_DATA) {
                uint8_t *m = memfind(buf, blen, (const uint8_t *)crlf_delim, cdlen);
                if (m) {
                    size_t chunk = (size_t)(m - buf);
                    if (state == MP_FILE_DATA) {
                        if (out_fd >= 0 && chunk > 0) {
                            if (write(out_fd, buf, chunk) != (ssize_t)chunk) io_err = 1;
                            else file_written += chunk;
                        }
                        if (out_fd >= 0) {
                            fsync(out_fd);
                            close(out_fd);
                            out_fd = -1;
                            if (!io_err && file_written > 0) file_saved = 1;
                        }
                    } else {
                        size_t room = sizeof(field_val) - 1 - field_vlen;
                        size_t cp = chunk < room ? chunk : room;
                        if (cp > 0) {
                            memcpy(field_val + field_vlen, buf, cp);
                            field_vlen += cp;
                            field_val[field_vlen] = 0;
                        }
                        if (!strcasecmp(field_name, "print")) {
                            if (!strcasecmp(field_val, "true") || !strcmp(field_val, "1")) want_print = 1;
                        }
                    }
                    size_t after = chunk + cdlen;
                    if (after + 2 <= blen) {
                        if (buf[after] == '-' && buf[after + 1] == '-') {
                            state = MP_DONE;
                        } else if (buf[after] == '\r' && buf[after + 1] == '\n') {
                            after += 2;
                            memmove(buf, buf + after, blen - after);
                            blen -= after;
                            state = MP_PART_HDR;
                            progress = 1;
                        } else {
                            // Need more bytes to see "--" or "\r\n"
                            memmove(buf, buf + chunk, blen - chunk);
                            blen -= chunk;
                        }
                    } else {
                        // Keep from boundary start until we get the trailing 2 bytes
                        if (chunk > 0) {
                            memmove(buf, buf + chunk, blen - chunk);
                            blen -= chunk;
                        }
                    }
                } else {
                    size_t keep = cdlen + 2;
                    if (blen > keep) {
                        size_t flush = blen - keep;
                        if (state == MP_FILE_DATA) {
                            if (out_fd >= 0) {
                                if (write(out_fd, buf, flush) != (ssize_t)flush) io_err = 1;
                                else file_written += flush;
                            }
                        } else {
                            size_t room = sizeof(field_val) - 1 - field_vlen;
                            size_t cp = flush < room ? flush : room;
                            if (cp > 0) {
                                memcpy(field_val + field_vlen, buf, cp);
                                field_vlen += cp;
                                field_val[field_vlen] = 0;
                            }
                        }
                        memmove(buf, buf + flush, keep);
                        blen = keep;
                    }
                }
            }
        }

        if (state == MP_DONE || remaining == 0) break;
    }

    if (out_fd >= 0) {
        close(out_fd);
        out_fd = -1;
    }
    free(buf);

    if (conflict) {
        if (tmp_path[0]) unlink(tmp_path);
        send_err(fd, 409, "Conflict", "file is currently printing");
        return;
    }
    if (!file_saved || io_err || !safe_name[0]) {
        if (tmp_path[0]) unlink(tmp_path);
        send_err(fd, 400, "Bad Request", "upload failed or invalid file");
        return;
    }
    if (kind == UP_FIRMWARE && !validate_stm32f401_fw(tmp_path)) {
        unlink(tmp_path);
        send_err(fd, 400, "Bad Request", "invalid STM32F401 firmware binary");
        return;
    }
    if (kind != UP_FIRMWARE) stamp_upload(dest_dir, tmp_path, query);
    if (rename(tmp_path, final_path) != 0) {
        unlink(tmp_path);
        send_err(fd, 500, "Internal Server Error", "failed to save file");
        return;
    }
    if (g_bridge.notify_files_changed) g_bridge.notify_files_changed();

    if (kind != UP_FIRMWARE && want_print) {
        WebSnapshot st;
        g_bridge.get_snapshot(&st);
        if (st.state == W_IDLE) {
            g_bridge.send_action(W_ACT_START, safe_name, strlen(safe_name));
        }
    }

    SBuf s;
    sb_init(&s, 512);
    if (kind == UP_MOONRAKER) {
        sb_puts(&s, "{\"item\":{\"path\":");
        sb_jstr(&s, safe_name);
        sb_printf(&s, ",\"root\":\"gcodes\",\"size\":%llu},\"action\":\"create_file\"}",
                  (unsigned long long)file_written);
        send_sb(fd, 201, "Created", &s);
    } else if (kind == UP_FIRMWARE) {
        sb_puts(&s, "{\"ok\":true,\"name\":");
        sb_jstr(&s, safe_name);
        sb_printf(&s, ",\"size\":%llu}", (unsigned long long)file_written);
        send_sb(fd, 201, "Created", &s);
    } else {
        sb_puts(&s, "{\"files\":{\"local\":{\"name\":");
        sb_jstr(&s, safe_name);
        sb_puts(&s, ",\"origin\":\"local\",\"path\":");
        sb_jstr(&s, safe_name);
        sb_printf(&s, ",\"size\":%llu}},\"done\":true}", (unsigned long long)file_written);
        send_sb(fd, 201, "Created", &s);
    }
    sb_free(&s);
}

// ---- HTTP Request Parser & Router ----
static void parse_header_val(const char *hdrs, const char *name, char *out, size_t osz) {
    out[0] = 0;
    size_t nlen = strlen(name);
    const char *p = hdrs;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > nlen + 1 && !strncasecmp(p, name, nlen) && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (v < p + llen && (*v == ' ' || *v == '\t')) ++v;
            size_t vlen = (size_t)((p + llen) - v);
            if (vlen >= osz) vlen = osz - 1;
            memcpy(out, v, vlen);
            out[vlen] = 0;
            return;
        }
        if (!eol) break;
        p = eol + 2;
    }
}

static void handle_client(int fd) {
    struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    uint8_t hbuf[WEB_MAX_HDR];
    size_t hlen = 0;
    uint8_t *hdr_end = NULL;
    while (hlen < sizeof(hbuf) - 1) {
        ssize_t r = recv(fd, hbuf + hlen, sizeof(hbuf) - 1 - hlen, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return;
        hlen += (size_t)r;
        hbuf[hlen] = 0;
        hdr_end = memfind(hbuf, hlen, (const uint8_t *)"\r\n\r\n", 4);
        if (hdr_end) break;
    }
    if (!hdr_end) {
        send_err(fd, 431, "Request Header Fields Too Large", "headers too large");
        return;
    }

    size_t hdr_bytes = (size_t)(hdr_end - hbuf);
    hbuf[hdr_bytes] = 0;
    const uint8_t *init_body = hdr_end + 4;
    size_t init_len = hlen - (hdr_bytes + 4);

    // Parse request line: METHOD TARGET HTTP/1.x
    char method[12] = {0}, target[384] = {0};
    if (sscanf((const char *)hbuf, "%11s %383s", method, target) != 2) {
        send_err(fd, 400, "Bad Request", "malformed request line");
        return;
    }

    char path[256] = {0}, query[256] = {0};
    char *qmark = strchr(target, '?');
    if (qmark) {
        size_t plen = (size_t)(qmark - target);
        if (plen >= sizeof path) plen = sizeof path - 1;
        memcpy(path, target, plen);
        path[plen] = 0;
        snprintf(query, sizeof query, "%.255s", qmark + 1);
    } else {
        snprintf(path, sizeof path, "%.255s", target);
    }

    if (!strcmp(method, "OPTIONS")) {
        send_204(fd);
        return;
    }

    char clen_s[32], ctype[256], expect[64];
    parse_header_val((const char *)hbuf, "Content-Length", clen_s, sizeof clen_s);
    parse_header_val((const char *)hbuf, "Content-Type", ctype, sizeof ctype);
    parse_header_val((const char *)hbuf, "Expect", expect, sizeof expect);
    uint64_t content_len = clen_s[0] ? strtoull(clen_s, NULL, 10) : 0;

    // OrcaSlicer (libcurl) sends Expect: 100-continue before streaming large G-code POSTs
    if (expect[0] && strcasestr(expect, "100-continue")) {
        static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
        send_all(fd, cont, sizeof(cont) - 1);
    }

    // Streaming multipart upload routes (must run BEFORE small-body reader)
    if (!strcmp(method, "POST") && strcasestr(ctype, "multipart/form-data")) {
        if (!strcmp(path, "/api/files/local")) {
            handle_multipart_upload(fd, ctype, query, content_len, init_body, init_len, UP_OCTOPRINT);
            return;
        }
        if (!strcmp(path, "/server/files/upload")) {
            handle_multipart_upload(fd, ctype, query, content_len, init_body, init_len, UP_MOONRAKER);
            return;
        }
        if (!strcmp(path, "/api/firmware/upload")) {
            handle_multipart_upload(fd, ctype, query, content_len, init_body, init_len, UP_FIRMWARE);
            return;
        }
    }

    // Read small request body (for JSON POST endpoints)
    char body[WEB_MAX_BODY + 1];
    size_t blen = 0;
    if (content_len > 0) {
        if (content_len > WEB_MAX_BODY) {
            send_err(fd, 413, "Payload Too Large", "body too large");
            return;
        }
        size_t cp = init_len > (size_t)content_len ? (size_t)content_len : init_len;
        if (cp > 0) { memcpy(body, init_body, cp); blen = cp; }
        while (blen < (size_t)content_len) {
            ssize_t r = recv(fd, body + blen, (size_t)content_len - blen, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            blen += (size_t)r;
        }
    }
    body[blen] = 0;

    // ---- Routing ----
    if (!strcmp(method, "GET")) {
        if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
            send_resp(fd, 200, "OK", "text/html; charset=utf-8",
                      "Content-Encoding: gzip\r\n", WEB_INDEX_HTML_GZ, WEB_INDEX_HTML_GZ_LEN);
        } else if (!strcmp(path, "/api/status")) {
            handle_status(fd);
        } else if (!strcmp(path, "/api/wifi")) {
            handle_wifi_get(fd);
        } else if (!strcmp(path, "/api/wifi/scan")) {
            handle_wifi_scan(fd);
        } else if (!strcmp(path, "/api/files/all")) {
            handle_files_all(fd);
        } else if (!strcmp(path, "/api/files/download")) {
            handle_download(fd, query);
        } else if (!strcmp(path, "/api/version")) {
            handle_octo_version(fd);
        } else if (!strcmp(path, "/api/connection")) {
            handle_octo_connection(fd);
        } else if (!strcmp(path, "/api/printer")) {
            handle_octo_printer(fd);
        } else if (!strcmp(path, "/api/job")) {
            handle_octo_job_get(fd);
        } else if (!strcmp(path, "/api/files") || !strcmp(path, "/api/files/local")) {
            handle_octo_files_get(fd);
        } else if (!strcmp(path, "/server/info")) {
            handle_moon_server_info(fd);
        } else if (!strcmp(path, "/printer/info")) {
            handle_moon_printer_info(fd);
        } else if (!strcmp(path, "/machine/system_info")) {
            send_json(fd, 200, "OK",
                "{\"result\":{\"system_info\":{\"cpu_info\":{\"cpu_count\":1,\"processor\":\"ARM926EJ-S\"},"
                "\"distribution\":{\"name\":\"Creality-Linux\"}}}}");
        } else if (!strcmp(path, "/server/files/list")) {
            handle_moon_files_list(fd);
        } else if (!strcmp(path, "/server/files/metadata")) {
            handle_moon_files_meta(fd, query);
        } else if (!strcmp(path, "/printer/objects/query")) {
            handle_moon_objects_query(fd);
        } else if (!strcmp(path, "/printer/objects/list")) {
            send_json(fd, 200, "OK",
                "{\"result\":{\"objects\":[\"extruder\",\"heater_bed\",\"fan\",\"gcode_move\",\"toolhead\",\"virtual_sdcard\",\"display_status\",\"print_stats\"]}}");
        } else {
            send_err(fd, 404, "Not Found", "not found");
        }
        return;
    }

    if (!strcmp(method, "POST")) {
        if (!strcmp(path, "/api/control")) {
            handle_control(fd, body);
        } else if (!strcmp(path, "/api/wifi")) {
            handle_wifi_post(fd, body);
        } else if (!strcmp(path, "/api/job")) {
            handle_octo_job_post(fd, body);
        } else if (!strcmp(path, "/api/printer/command")) {
            handle_octo_command(fd, body);
        } else if (!strcmp(path, "/api/printer/tool")) {
            handle_octo_tool(fd, body);
        } else if (!strcmp(path, "/api/printer/bed")) {
            handle_octo_bed(fd, body);
        } else if (!strcmp(path, "/api/printer/printhead")) {
            handle_octo_printhead(fd, body);
        } else if (!strncmp(path, "/api/files/local/", 17)) {
            handle_octo_file_select(fd, path + 17, body);
        } else if (!strcmp(path, "/printer/print/start")) {
            char fn[128] = {0}, safe[97];
            if (!query_param(query, "filename", fn, sizeof fn)) json_get_str(body, "filename", fn, sizeof fn);
            if (!sanitize_filename(fn, ".gcode", 92, safe, sizeof safe)) {
                send_err(fd, 400, "Bad Request", "invalid filename");
            } else {
                g_bridge.send_action(W_ACT_START, safe, strlen(safe));
                send_json(fd, 200, "OK", "{\"result\":\"ok\"}");
            }
        } else if (!strcmp(path, "/printer/print/pause")) {
            g_bridge.send_action(W_ACT_PAUSE, NULL, 0);
            send_json(fd, 200, "OK", "{\"result\":\"ok\"}");
        } else if (!strcmp(path, "/printer/print/resume")) {
            WebSnapshot st;
            g_bridge.get_snapshot(&st);
            g_bridge.send_action((st.flags & 0x20) ? W_ACT_USER_CONFIRM : W_ACT_RESUME, NULL, 0);
            send_json(fd, 200, "OK", "{\"result\":\"ok\"}");
        } else if (!strcmp(path, "/printer/print/cancel")) {
            g_bridge.send_action(W_ACT_CANCEL, NULL, 0);
            send_json(fd, 200, "OK", "{\"result\":\"ok\"}");
        } else if (!strcmp(path, "/printer/emergency_stop")) {
            g_bridge.send_action(W_ACT_ESTOP, NULL, 0);
            send_json(fd, 200, "OK", "{\"result\":\"ok\"}");
        } else if (!strcmp(path, "/printer/gcode/script")) {
            char script[256] = {0};
            if (!query_param(query, "script", script, sizeof script)) json_get_str(body, "script", script, sizeof script);
            if (script[0]) send_gcode_multiline(script);
            send_json(fd, 200, "OK", "{\"result\":\"ok\"}");
        } else {
            send_err(fd, 404, "Not Found", "not found");
        }
        return;
    }

    if (!strcmp(method, "DELETE")) {
        if (!strncmp(path, "/api/files/local/", 17)) {
            handle_file_delete(fd, path + 17, 0);
        } else if (!strncmp(path, "/server/files/gcodes/", 21)) {
            handle_file_delete(fd, path + 21, 1);
        } else {
            send_err(fd, 404, "Not Found", "not found");
        }
        return;
    }

    send_err(fd, 405, "Method Not Allowed", "method not allowed");
}

static void *server_loop(void *arg) {
    (void)arg;
    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(g_listen_fd, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
        int sel = select(g_listen_fd + 1, &rfds, NULL, NULL, &tv);
        if (sel <= 0) continue;
        int cfd = accept(g_listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        handle_client(cfd);
        close(cfd);
    }
    return NULL;
}

int web_server_start(const WebBridge *bridge, int port) {
    if (!bridge || port <= 0) return -1;
    signal(SIGPIPE, SIG_IGN);
    g_bridge = *bridge;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }

    g_listen_fd = fd;
    g_running = 1;
    if (pthread_create(&g_thread, NULL, server_loop, NULL) != 0) {
        g_running = 0;
        close(g_listen_fd);
        g_listen_fd = -1;
        return -1;
    }
    g_thread_started = 1;
    return 0;
}

void web_server_stop(void) {
    g_running = 0;
    if (g_thread_started) {
        pthread_join(g_thread, NULL);
        g_thread_started = 0;
    }
    if (g_listen_fd >= 0) {
        close(g_listen_fd);
        g_listen_fd = -1;
    }
}
