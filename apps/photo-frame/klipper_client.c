/*
 * Lightweight Moonraker HTTP/JSON client for Ender-3 S1 Screen (F1C100s)
 *
 * - Auto-discovers Klipper host IP via /proc/net/arp on usb0 (e.g. 192.168.7.10)
 *   with fallback to 192.168.7.10 and 192.168.7.1.
 * - Background worker thread polls /printer/objects/query at 1 Hz so LVGL UI
 *   never blocks even if the host is disconnected.
 * - Asynchronous command queue for G-Code scripts, print control, and E-Stop.
 */

#include "klipper_client.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MOONRAKER_PORT 7125
#define CMD_QUEUE_SIZE 16

typedef struct {
    char method[8];
    char uri[512];
} HttpCmd;

static pthread_t g_tid;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_running = 0;

static KlipperState g_state;
static KlipperFile g_files[KLIPPER_MAX_FILES];
static size_t g_file_count = 0;
static int g_files_loading = 0;
static int g_want_files = 0;

static HttpCmd g_cmd_q[CMD_QUEUE_SIZE];
static int g_cmd_head = 0;
static int g_cmd_tail = 0;

/* ---------------- String & JSON Helpers ---------------- */

static void make_display_name(const char *utf8, char *out, size_t out_sz) {
    /* Strip directory prefix if any */
    const char *base = strrchr(utf8, '/');
    base = base ? (base + 1) : utf8;

    size_t j = 0;
    int skipped_cjk = 0;
    for (const unsigned char *p = (const unsigned char *)base; *p && j + 1 < out_sz; p++) {
        if (*p >= 0x20 && *p <= 0x7E) {
            out[j++] = (char)*p;
            skipped_cjk = 0;
        } else {
            if (!skipped_cjk && j > 0 && out[j - 1] != '_' && out[j - 1] != ' ') {
                out[j++] = '-';
            }
            skipped_cjk = 1;
        }
    }
    while (j > 0 && (out[j - 1] == '-' || out[j - 1] == '_' || out[j - 1] == ' ')) j--;
    out[j] = '\0';
    if (j == 0) {
        snprintf(out, out_sz, "file.gcode");
    }
}

static void url_encode(const char *src, char *dst, size_t dst_sz) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && j + 4 < dst_sz; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            dst[j++] = (char)*p;
        } else {
            dst[j++] = '%';
            dst[j++] = hex[*p >> 4];
            dst[j++] = hex[*p & 0x0F];
        }
    }
    dst[j] = '\0';
}

/* Decode JSON string (including \uXXXX -> UTF-8) starting right after opening quote */
static const char *json_decode_str(const char *p, char *out, size_t out_sz) {
    size_t j = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'u' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
                isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
                char h[5] = {p[1], p[2], p[3], p[4], 0};
                unsigned int cp = (unsigned int)strtoul(h, NULL, 16);
                p += 4;
                if (cp < 0x80) {
                    if (j + 1 < out_sz) out[j++] = (char)cp;
                } else if (cp < 0x800) {
                    if (j + 2 < out_sz) {
                        out[j++] = (char)(0xC0 | (cp >> 6));
                        out[j++] = (char)(0x80 | (cp & 0x3F));
                    }
                } else {
                    if (j + 3 < out_sz) {
                        out[j++] = (char)(0xE0 | (cp >> 12));
                        out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[j++] = (char)(0x80 | (cp & 0x3F));
                    }
                }
            } else if (*p == 'n') { if (j + 1 < out_sz) out[j++] = '\n'; }
            else if (*p == 't') { if (j + 1 < out_sz) out[j++] = '\t'; }
            else { if (j + 1 < out_sz) out[j++] = *p; }
        } else {
            if (j + 1 < out_sz) out[j++] = *p;
        }
        p++;
    }
    out[j] = '\0';
    return (*p == '"') ? (p + 1) : p;
}

static const char *json_find_key(const char *scope, const char *scope_end, const char *key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t plen = strlen(pat);
    const char *p = scope;
    while (p && p < scope_end) {
        p = strstr(p, pat);
        if (!p || p >= scope_end) return NULL;
        const char *q = p + plen;
        while (q < scope_end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q < scope_end && *q == ':') {
            q++;
            while (q < scope_end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
            return q;
        }
        p += plen;
    }
    return NULL;
}

/* Locate the {...} range of a named sub-object */
static int json_find_obj(const char *json, const char *key, const char **start_out, const char **end_out) {
    const char *end = json + strlen(json);
    const char *v = json_find_key(json, end, key);
    if (!v || *v != '{') return -1;
    int depth = 0;
    const char *p = v;
    int in_str = 0;
    while (*p) {
        if (*p == '"' && (p == v || p[-1] != '\\')) in_str = !in_str;
        else if (!in_str) {
            if (*p == '{') depth++;
            else if (*p == '}') {
                depth--;
                if (depth == 0) {
                    *start_out = v;
                    *end_out = p + 1;
                    return 0;
                }
            }
        }
        p++;
    }
    return -1;
}

static int json_get_float(const char *s, const char *e, const char *key, float *out) {
    const char *v = json_find_key(s, e, key);
    if (!v || (!isdigit((unsigned char)*v) && *v != '-' && *v != '+')) return -1;
    *out = strtof(v, NULL);
    return 0;
}

static int json_get_bool(const char *s, const char *e, const char *key, int *out) {
    const char *v = json_find_key(s, e, key);
    if (!v) return -1;
    if (strncmp(v, "true", 4) == 0) { *out = 1; return 0; }
    if (strncmp(v, "false", 5) == 0) { *out = 0; return 0; }
    return -1;
}

static int json_get_string(const char *s, const char *e, const char *key, char *out, size_t out_sz) {
    const char *v = json_find_key(s, e, key);
    if (!v || *v != '"') return -1;
    json_decode_str(v + 1, out, out_sz);
    return 0;
}

static int json_get_float_array(const char *s, const char *e, const char *key, float *arr, int max_n) {
    const char *v = json_find_key(s, e, key);
    if (!v || *v != '[') return -1;
    v++;
    int n = 0;
    while (v < e && *v && *v != ']' && n < max_n) {
        while (v < e && (*v == ' ' || *v == ',' || *v == '\t')) v++;
        if (*v == ']') break;
        char *next = NULL;
        arr[n++] = strtof(v, &next);
        if (!next || next == v) break;
        v = next;
    }
    return n;
}

static int json_get_matrix(const char *s, const char *e, const char *key,
                           float mat[KLIPPER_MESH_MAX][KLIPPER_MESH_MAX],
                           int *out_rows, int *out_cols) {
    const char *v = json_find_key(s, e, key);
    if (!v || *v != '[') return -1;
    v++;
    int rows = 0, cols = 0;
    while (v < e && *v && *v != ']' && rows < KLIPPER_MESH_MAX) {
        while (v < e && (*v == ' ' || *v == ',' || *v == '\n' || *v == '\r' || *v == '\t')) v++;
        if (*v != '[') break;
        v++;
        int c = 0;
        while (v < e && *v && *v != ']' && c < KLIPPER_MESH_MAX) {
            while (v < e && (*v == ' ' || *v == ',' || *v == '\t')) v++;
            if (*v == ']') break;
            char *next = NULL;
            mat[rows][c++] = strtof(v, &next);
            if (!next || next == v) break;
            v = next;
        }
        while (v < e && *v && *v != ']') v++;
        if (*v == ']') v++;
        if (c > 0) {
            if (cols == 0 || c < cols) cols = c;
            rows++;
        }
    }
    *out_rows = rows;
    *out_cols = cols;
    return (rows > 0 && cols > 0) ? 0 : -1;
}

/* ---------------- Low-Level HTTP Client ---------------- */

static int discover_host_ip(char *out_ip, size_t out_sz) {
    /* 1. Read /proc/net/arp for active usb0 neighbor (e.g. 192.168.7.10) */
    FILE *fp = fopen("/proc/net/arp", "r");
    if (fp) {
        char line[256];
        if (fgets(line, sizeof(line), fp)) { /* header */ }
        while (fgets(line, sizeof(line), fp)) {
            char ip[32], hw[16], flags[16], mac[32], mask[16], dev[32];
            if (sscanf(line, "%31s %15s %15s %31s %15s %31s",
                       ip, hw, flags, mac, mask, dev) == 6) {
                if (strcmp(dev, "usb0") == 0 && strcmp(flags, "0x0") != 0 &&
                    strncmp(ip, "192.168.7.", 10) == 0) {
                    snprintf(out_ip, out_sz, "%s", ip);
                    fclose(fp);
                    return 0;
                }
            }
        }
        fclose(fp);
    }
    /* 2. Fallback to standard DHCP first lease IP */
    snprintf(out_ip, out_sz, "192.168.7.10");
    return 0;
}

static int tcp_connect_timeout(const char *ip, int port, int timeout_ms) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc < 0) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, timeout_ms);
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
            close(fd);
            return -1;
        }
    }

    fcntl(fd, F_SETFL, flags);
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

/* Executes simple HTTP request and returns heap-allocated body (caller frees), or NULL */
static char *http_request(const char *ip, int port, const char *method, const char *uri,
                          int *out_status, size_t max_body) {
    if (out_status) *out_status = 0;
    int fd = tcp_connect_timeout(ip, port, 1200);
    if (fd < 0) return NULL;

    char req[768];
    int rlen = snprintf(req, sizeof(req),
                        "%s %s HTTP/1.1\r\n"
                        "Host: %s:%d\r\n"
                        "Connection: close\r\n"
                        "Content-Length: 0\r\n\r\n",
                        method, uri, ip, port);
    if (send(fd, req, (size_t)rlen, MSG_NOSIGNAL) != rlen) {
        close(fd);
        return NULL;
    }

    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) { close(fd); return NULL; }

    while (len < max_body + 2048) {
        if (len + 2048 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); close(fd); return NULL; }
            buf = nb;
        }
        ssize_t n = recv(fd, buf + len, cap - len - 1, 0);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(fd);
    buf[len] = '\0';

    char *hdr_end = strstr(buf, "\r\n\r\n");
    if (!hdr_end) { free(buf); return NULL; }

    int code = 0;
    sscanf(buf, "HTTP/%*s %d", &code);
    if (out_status) *out_status = code;

    char *body_start = hdr_end + 4;
    size_t body_len = len - (size_t)(body_start - buf);
    memmove(buf, body_start, body_len + 1);
    return buf;
}

/* ---------------- Moonraker Parsers ---------------- */

static void poll_moonraker_once(const char *ip) {
    int code = 0;
    char *body = http_request(
        ip, MOONRAKER_PORT, "GET",
        "/printer/objects/query?heater_bed&extruder&print_stats&display_status&toolhead&fan&gcode_move&bed_mesh",
        &code, 32768);

    if (!body || code != 200) {
        free(body);
        /* Also check /printer/info in case Klipper is shutdown/error (objects/query may fail when shutdown) */
        char *info = http_request(ip, MOONRAKER_PORT, "GET", "/printer/info", &code, 4096);
        pthread_mutex_lock(&g_lock);
        if (info && code == 200) {
            g_state.connected = 1;
            snprintf(g_state.host_ip, sizeof(g_state.host_ip), "%s", ip);
            char st[24] = "error";
            json_get_string(info, info + strlen(info), "state", st, sizeof(st));
            snprintf(g_state.klippy_state, sizeof(g_state.klippy_state), "%s", st);
        } else {
            g_state.connected = 0;
            snprintf(g_state.klippy_state, sizeof(g_state.klippy_state), "offline");
        }
        pthread_mutex_unlock(&g_lock);
        free(info);
        return;
    }

    KlipperState ns;
    pthread_mutex_lock(&g_lock);
    ns = g_state;
    pthread_mutex_unlock(&g_lock);

    ns.connected = 1;
    snprintf(ns.host_ip, sizeof(ns.host_ip), "%s", ip);
    snprintf(ns.klippy_state, sizeof(ns.klippy_state), "ready");

    const char *s, *e;
    if (json_find_obj(body, "extruder", &s, &e) == 0) {
        json_get_float(s, e, "temperature", &ns.extruder_temp);
        json_get_float(s, e, "target", &ns.extruder_target);
        json_get_bool(s, e, "can_extrude", &ns.can_extrude);
    }
    if (json_find_obj(body, "heater_bed", &s, &e) == 0) {
        json_get_float(s, e, "temperature", &ns.bed_temp);
        json_get_float(s, e, "target", &ns.bed_target);
    }
    if (json_find_obj(body, "print_stats", &s, &e) == 0) {
        json_get_string(s, e, "state", ns.print_state, sizeof(ns.print_state));
        if (json_get_string(s, e, "filename", ns.filename, sizeof(ns.filename)) == 0) {
            make_display_name(ns.filename, ns.filename_disp, sizeof(ns.filename_disp));
        }
        json_get_float(s, e, "print_duration", &ns.print_duration);
        json_get_float(s, e, "total_duration", &ns.total_duration);
    }
    if (json_find_obj(body, "display_status", &s, &e) == 0) {
        json_get_float(s, e, "progress", &ns.progress);
    }
    if (json_find_obj(body, "toolhead", &s, &e) == 0) {
        json_get_string(s, e, "homed_axes", ns.homed_axes, sizeof(ns.homed_axes));
    }
    if (json_find_obj(body, "fan", &s, &e) == 0) {
        json_get_float(s, e, "speed", &ns.fan_speed);
    }
    if (json_find_obj(body, "gcode_move", &s, &e) == 0) {
        json_get_float(s, e, "speed_factor", &ns.speed_factor);
        json_get_float(s, e, "extrude_factor", &ns.extrude_factor);
        float gp[4] = {0};
        if (json_get_float_array(s, e, "gcode_position", gp, 4) >= 3) {
            ns.pos_x = gp[0];
            ns.pos_y = gp[1];
            ns.pos_z = gp[2];
        }
        float ho[4] = {0};
        if (json_get_float_array(s, e, "homing_origin", ho, 4) >= 3) {
            ns.z_offset = ho[2];
        }
    }
    if (json_find_obj(body, "bed_mesh", &s, &e) == 0) {
        ns.mesh_profile[0] = '\0';
        json_get_string(s, e, "profile_name", ns.mesh_profile, sizeof(ns.mesh_profile));
        int mr = 0, mc = 0;
        if (json_get_matrix(s, e, "probed_matrix", ns.mesh_pts, &mr, &mc) == 0) {
            ns.mesh_rows = mr;
            ns.mesh_cols = mc;
            float mn = ns.mesh_pts[0][0], mx = ns.mesh_pts[0][0];
            for (int r = 0; r < mr; r++) {
                for (int c = 0; c < mc; c++) {
                    if (ns.mesh_pts[r][c] < mn) mn = ns.mesh_pts[r][c];
                    if (ns.mesh_pts[r][c] > mx) mx = ns.mesh_pts[r][c];
                }
            }
            ns.mesh_min = mn;
            ns.mesh_max = mx;
        } else {
            ns.mesh_rows = 0;
            ns.mesh_cols = 0;
        }
    }

    pthread_mutex_lock(&g_lock);
    g_state = ns;
    pthread_mutex_unlock(&g_lock);
    free(body);
}

static int cmp_file_newest(const void *a, const void *b) {
    double da = ((const KlipperFile *)a)->modified;
    double db = ((const KlipperFile *)b)->modified;
    return (db > da) - (db < da);
}

static void fetch_file_list(const char *ip) {
    int code = 0;
    char *body = http_request(ip, MOONRAKER_PORT, "GET", "/server/files/list?root=gcodes", &code, 65536);
    KlipperFile tmp[KLIPPER_MAX_FILES];
    size_t cnt = 0;

    if (body && code == 200) {
        const char *p = strstr(body, "\"result\"");
        if (p) p = strchr(p, '[');
        while (p && *p && cnt < KLIPPER_MAX_FILES) {
            const char *obj = strchr(p, '{');
            if (!obj) break;
            const char *obj_end = strchr(obj, '}');
            if (!obj_end) break;

            char path[192] = "";
            if (json_get_string(obj, obj_end, "path", path, sizeof(path)) == 0 && path[0]) {
                snprintf(tmp[cnt].path, sizeof(tmp[cnt].path), "%s", path);
                make_display_name(path, tmp[cnt].display, sizeof(tmp[cnt].display));
                float sz = 0, mod = 0;
                json_get_float(obj, obj_end, "size", &sz);
                json_get_float(obj, obj_end, "modified", &mod);
                tmp[cnt].size = (long long)sz;
                tmp[cnt].modified = (double)mod;
                cnt++;
            }
            p = obj_end + 1;
        }
        if (cnt > 1) qsort(tmp, cnt, sizeof(KlipperFile), cmp_file_newest);
    }
    free(body);

    pthread_mutex_lock(&g_lock);
    memcpy(g_files, tmp, cnt * sizeof(KlipperFile));
    g_file_count = cnt;
    g_files_loading = 0;
    pthread_mutex_unlock(&g_lock);
}

static void enqueue_cmd(const char *method, const char *uri) {
    pthread_mutex_lock(&g_lock);
    int next = (g_cmd_head + 1) % CMD_QUEUE_SIZE;
    if (next != g_cmd_tail) {
        snprintf(g_cmd_q[g_cmd_head].method, sizeof(g_cmd_q[g_cmd_head].method), "%s", method);
        snprintf(g_cmd_q[g_cmd_head].uri, sizeof(g_cmd_q[g_cmd_head].uri), "%s", uri);
        g_cmd_head = next;
    }
    pthread_mutex_unlock(&g_lock);
}

static void *worker_thread(void *arg) {
    (void)arg;
    char ip[32] = "192.168.7.10";
    int ticks = 0;

    while (g_running) {
        discover_host_ip(ip, sizeof(ip));

        /* 1. Drain any pending outgoing commands immediately */
        while (g_running) {
            HttpCmd cmd;
            int has = 0;
            pthread_mutex_lock(&g_lock);
            if (g_cmd_tail != g_cmd_head) {
                cmd = g_cmd_q[g_cmd_tail];
                g_cmd_tail = (g_cmd_tail + 1) % CMD_QUEUE_SIZE;
                has = 1;
            }
            pthread_mutex_unlock(&g_lock);
            if (!has) break;

            int code = 0;
            char *resp = http_request(ip, MOONRAKER_PORT, cmd.method, cmd.uri, &code, 2048);
            free(resp);
            fprintf(stderr, "Klipper %s %s -> HTTP %d\n", cmd.method, cmd.uri, code);
            ticks = 10; /* force immediate telemetry refresh after command */
        }

        /* 2. Fetch G-Code file list if requested */
        int need_files = 0;
        pthread_mutex_lock(&g_lock);
        if (g_want_files) {
            need_files = 1;
            g_want_files = 0;
        }
        pthread_mutex_unlock(&g_lock);
        if (need_files) {
            fetch_file_list(ip);
        }

        /* 3. Poll live printer status every ~1.0s */
        if (ticks >= 10) {
            ticks = 0;
            poll_moonraker_once(ip);
        } else {
            ticks++;
            usleep(100000);
        }
    }
    return NULL;
}

int klipper_client_start(void) {
    if (g_running) return 0;
    pthread_mutex_lock(&g_lock);
    memset(&g_state, 0, sizeof(g_state));
    snprintf(g_state.klippy_state, sizeof(g_state.klippy_state), "connecting");
    snprintf(g_state.print_state, sizeof(g_state.print_state), "standby");
    g_state.speed_factor = 1.0f;
    g_state.extrude_factor = 1.0f;
    g_cmd_head = g_cmd_tail = 0;
    pthread_mutex_unlock(&g_lock);

    g_running = 1;
    if (pthread_create(&g_tid, NULL, worker_thread, NULL) != 0) {
        g_running = 0;
        return -1;
    }
    return 0;
}

void klipper_client_stop(void) {
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_tid, NULL);
}

void klipper_get_state(KlipperState *out) {
    pthread_mutex_lock(&g_lock);
    *out = g_state;
    pthread_mutex_unlock(&g_lock);
}

void klipper_request_file_list(void) {
    pthread_mutex_lock(&g_lock);
    g_files_loading = 1;
    g_want_files = 1;
    pthread_mutex_unlock(&g_lock);
}

size_t klipper_get_files(KlipperFile *out, size_t max_out, int *out_loading) {
    pthread_mutex_lock(&g_lock);
    if (out_loading) *out_loading = g_files_loading;
    size_t n = g_file_count < max_out ? g_file_count : max_out;
    if (out && n > 0) memcpy(out, g_files, n * sizeof(KlipperFile));
    pthread_mutex_unlock(&g_lock);
    return n;
}

void klipper_send_gcode(const char *gcode) {
    char enc[440];
    char uri[512];
    url_encode(gcode, enc, sizeof(enc));
    snprintf(uri, sizeof(uri), "/printer/gcode/script?script=%s", enc);
    enqueue_cmd("POST", uri);
}

void klipper_start_print(const char *filename) {
    char enc[440];
    char uri[512];
    url_encode(filename, enc, sizeof(enc));
    snprintf(uri, sizeof(uri), "/printer/print/start?filename=%s", enc);
    enqueue_cmd("POST", uri);
}

void klipper_pause_print(void)      { enqueue_cmd("POST", "/printer/print/pause"); }
void klipper_resume_print(void)     { enqueue_cmd("POST", "/printer/print/resume"); }
void klipper_cancel_print(void)     { enqueue_cmd("POST", "/printer/print/cancel"); }
void klipper_emergency_stop(void)   { enqueue_cmd("POST", "/printer/emergency_stop"); }
void klipper_firmware_restart(void) { enqueue_cmd("POST", "/printer/firmware_restart"); }
