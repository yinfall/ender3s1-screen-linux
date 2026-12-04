/*
 * Lightweight embedded HTTP/1.1 Photo Manager server for Ender-3 S1 Screen
 * Serves web/index.html (embedded in web_html.h) + JSON/upload/delete/show APIs
 */

#include "web_server.h"
#include "web_html.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static pthread_t g_tid;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_running = 0;
static int g_listen_fd = -1;
static char g_photos_dir[256] = "/mnt/photos";
static int g_dirty = 0;
static int g_upload_count = 0;
static char g_show_req[512] = "";

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_sz; i++) {
        if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int h1 = hex_val(src[i + 1]);
            int h2 = hex_val(src[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                dst[j++] = (char)((h1 << 4) | h2);
                i += 2;
                continue;
            }
        } else if (src[i] == '+') {
            dst[j++] = ' ';
            continue;
        }
        dst[j++] = src[i];
    }
    dst[j] = '\0';
}

static int extract_query_param(const char *uri, const char *key, char *out, size_t out_sz) {
    const char *q = strchr(uri, '?');
    if (!q) return -1;
    q++;
    size_t klen = strlen(key);
    while (*q) {
        if (strncmp(q, key, klen) == 0 && q[klen] == '=') {
            const char *val = q + klen + 1;
            const char *amp = strchr(val, '&');
            size_t vlen = amp ? (size_t)(amp - val) : strlen(val);
            char raw[512];
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, val, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, out_sz);
            return 0;
        }
        const char *amp = strchr(q, '&');
        if (!amp) break;
        q = amp + 1;
    }
    return -1;
}

static int is_safe_filename(const char *name) {
    if (!name || !name[0] || name[0] == '.') return 0;
    if (strstr(name, "..") || strchr(name, '/') || strchr(name, '\\')) return 0;
    return 1;
}

static int is_image_ext(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0 ||
           strcasecmp(ext, ".png") == 0 || strcasecmp(ext, ".bmp") == 0 ||
           strcasecmp(ext, ".gif") == 0 || strcasecmp(ext, ".webp") == 0 ||
           strcasecmp(ext, ".tga") == 0 || strcasecmp(ext, ".ppm") == 0;
}

static const char *mime_for(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return "application/octet-stream";
    if (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0) return "image/jpeg";
    if (strcasecmp(ext, ".png") == 0) return "image/png";
    if (strcasecmp(ext, ".gif") == 0) return "image/gif";
    if (strcasecmp(ext, ".bmp") == 0) return "image/bmp";
    if (strcasecmp(ext, ".webp") == 0) return "image/webp";
    return "application/octet-stream";
}

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static void send_simple(int fd, const char *status, const char *ctype, const void *body, size_t len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-cache\r\n"
                        "Connection: close\r\n\r\n",
                        status, ctype, len);
    if (send_all(fd, hdr, (size_t)hlen) == 0 && body && len > 0) {
        send_all(fd, body, len);
    }
}

static void json_append_escaped(char **buf, size_t *len, size_t *cap, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        char esc[8];
        size_t elen = 0;
        if (*p == '"') { esc[0] = '\\'; esc[1] = '"'; elen = 2; }
        else if (*p == '\\') { esc[0] = '\\'; esc[1] = '\\'; elen = 2; }
        else if (*p < 0x20) { elen = (size_t)snprintf(esc, sizeof(esc), "\\u%04x", *p); }
        else { esc[0] = (char)*p; elen = 1; }
        if (*len + elen + 1 > *cap) {
            *cap = (*cap ? *cap * 2 : 4096) + elen;
            *buf = realloc(*buf, *cap);
        }
        memcpy(*buf + *len, esc, elen);
        *len += elen;
        (*buf)[*len] = '\0';
    }
}

static void json_append_str(char **buf, size_t *len, size_t *cap, const char *s) {
    size_t slen = strlen(s);
    if (*len + slen + 1 > *cap) {
        *cap = (*cap ? *cap * 2 : 4096) + slen;
        *buf = realloc(*buf, *cap);
    }
    memcpy(*buf + *len, s, slen);
    *len += slen;
    (*buf)[*len] = '\0';
}

typedef struct {
    char name[256];
    long long size;
    long long mtime;
} FileItem;

static int cmp_item(const void *a, const void *b) {
    return strcmp(((const FileItem *)a)->name, ((const FileItem *)b)->name);
}

static void handle_list_photos(int fd) {
    struct statvfs sv;
    unsigned long long free_bytes = 0;
    if (statvfs(g_photos_dir, &sv) == 0) {
        free_bytes = (unsigned long long)sv.f_bavail * (unsigned long long)sv.f_frsize;
    }

    DIR *dir = opendir(g_photos_dir);
    FileItem *items = NULL;
    size_t count = 0, cap = 0;
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] == '.' || !is_image_ext(ent->d_name)) continue;
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", g_photos_dir, ent->d_name);
            struct stat st;
            if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (count == cap) {
                cap = cap ? cap * 2 : 32;
                items = realloc(items, cap * sizeof(FileItem));
            }
            snprintf(items[count].name, sizeof(items[count].name), "%s", ent->d_name);
            items[count].size = (long long)st.st_size;
            items[count].mtime = (long long)st.st_mtime;
            count++;
        }
        closedir(dir);
    }
    if (count > 1) qsort(items, count, sizeof(FileItem), cmp_item);

    char *json = NULL;
    size_t jlen = 0, jcap = 0;
    char head[128];
    snprintf(head, sizeof(head), "{\"free_bytes\":%llu,\"files\":[", free_bytes);
    json_append_str(&json, &jlen, &jcap, head);

    for (size_t i = 0; i < count; i++) {
        if (i > 0) json_append_str(&json, &jlen, &jcap, ",");
        json_append_str(&json, &jlen, &jcap, "{\"name\":\"");
        json_append_escaped(&json, &jlen, &jcap, items[i].name);
        char tail[96];
        snprintf(tail, sizeof(tail), "\",\"size\":%lld,\"mtime\":%lld}", items[i].size, items[i].mtime);
        json_append_str(&json, &jlen, &jcap, tail);
    }
    json_append_str(&json, &jlen, &jcap, "]}");

    send_simple(fd, "200 OK", "application/json; charset=utf-8", json, jlen);
    free(json);
    free(items);
}

static void handle_get_file(int fd, const char *uri) {
    char name[256];
    if (extract_query_param(uri, "name", name, sizeof(name)) != 0 || !is_safe_filename(name)) {
        send_simple(fd, "400 Bad Request", "text/plain", "bad name", 8);
        return;
    }
    char full[512];
    snprintf(full, sizeof(full), "%s/%s", g_photos_dir, name);
    struct stat st;
    int ffd = open(full, O_RDONLY);
    if (ffd < 0 || fstat(ffd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (ffd >= 0) close(ffd);
        send_simple(fd, "404 Not Found", "text/plain", "not found", 9);
        return;
    }

    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %lld\r\n"
                        "Cache-Control: max-age=60\r\n"
                        "Connection: close\r\n\r\n",
                        mime_for(name), (long long)st.st_size);
    if (send_all(fd, hdr, (size_t)hlen) == 0) {
        uint8_t buf[16384];
        ssize_t n;
        while ((n = read(ffd, buf, sizeof(buf))) > 0) {
            if (send_all(fd, buf, (size_t)n) != 0) break;
        }
    }
    close(ffd);
}

static void handle_upload(int fd, const char *uri, size_t content_len,
                          const uint8_t *initial_body, size_t initial_len) {
    char name[256];
    if (extract_query_param(uri, "name", name, sizeof(name)) != 0 || !is_safe_filename(name)) {
        send_simple(fd, "400 Bad Request", "application/json", "{\"error\":\"invalid name\"}", 24);
        return;
    }
    if (content_len == 0 || content_len > 8 * 1024 * 1024) {
        send_simple(fd, "413 Payload Too Large", "application/json", "{\"error\":\"bad size\"}", 20);
        return;
    }

    char full[512], tmp[528];
    snprintf(full, sizeof(full), "%s/%s", g_photos_dir, name);
    snprintf(tmp, sizeof(tmp), "%s/.up_%s.tmp", g_photos_dir, name);

    FILE *fp = fopen(tmp, "wb");
    if (!fp) {
        send_simple(fd, "500 Internal Server Error", "application/json", "{\"error\":\"open failed\"}", 23);
        return;
    }

    size_t received = 0;
    if (initial_len > 0) {
        size_t take = initial_len > content_len ? content_len : initial_len;
        if (fwrite(initial_body, 1, take, fp) != take) {
            fclose(fp); unlink(tmp);
            send_simple(fd, "500 Internal Server Error", "application/json", "{\"error\":\"write fail\"}", 22);
            return;
        }
        received += take;
    }

    uint8_t buf[16384];
    while (received < content_len) {
        size_t want = content_len - received;
        if (want > sizeof(buf)) want = sizeof(buf);
        ssize_t n = recv(fd, buf, want, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            fclose(fp); unlink(tmp);
            return;
        }
        if (fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
            fclose(fp); unlink(tmp);
            send_simple(fd, "500 Internal Server Error", "application/json", "{\"error\":\"disk full\"}", 21);
            return;
        }
        received += (size_t)n;
    }
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);

    if (rename(tmp, full) != 0) {
        unlink(tmp);
        send_simple(fd, "500 Internal Server Error", "application/json", "{\"error\":\"rename fail\"}", 23);
        return;
    }

    pthread_mutex_lock(&g_lock);
    g_dirty = 1;
    g_upload_count++;
    pthread_mutex_unlock(&g_lock);

    send_simple(fd, "200 OK", "application/json", "{\"ok\":true}", 11);
}

static void handle_delete(int fd, const char *uri) {
    char name[256];
    if (extract_query_param(uri, "name", name, sizeof(name)) != 0 || !is_safe_filename(name)) {
        send_simple(fd, "400 Bad Request", "application/json", "{\"error\":\"bad name\"}", 20);
        return;
    }
    char full[512];
    snprintf(full, sizeof(full), "%s/%s", g_photos_dir, name);
    if (unlink(full) != 0) {
        send_simple(fd, "404 Not Found", "application/json", "{\"error\":\"not found\"}", 21);
        return;
    }
    pthread_mutex_lock(&g_lock);
    g_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    send_simple(fd, "200 OK", "application/json", "{\"ok\":true}", 11);
}

static void handle_show(int fd, const char *uri) {
    char name[256];
    if (extract_query_param(uri, "name", name, sizeof(name)) != 0 || !is_safe_filename(name)) {
        send_simple(fd, "400 Bad Request", "application/json", "{\"error\":\"bad name\"}", 20);
        return;
    }
    pthread_mutex_lock(&g_lock);
    snprintf(g_show_req, sizeof(g_show_req), "%s/%s", g_photos_dir, name);
    pthread_mutex_unlock(&g_lock);
    send_simple(fd, "200 OK", "application/json", "{\"ok\":true}", 11);
}

static void handle_client(int cfd) {
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    uint8_t buf[8192];
    size_t used = 0;
    char *hdr_end = NULL;
    while (used < sizeof(buf) - 1) {
        ssize_t n = recv(cfd, buf + used, sizeof(buf) - 1 - used, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(cfd);
            return;
        }
        used += (size_t)n;
        buf[used] = '\0';
        hdr_end = strstr((char *)buf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) {
        close(cfd);
        return;
    }

    size_t hdr_len = (size_t)(hdr_end - (char *)buf) + 4;
    size_t body_in_buf = used - hdr_len;

    char method[16] = {0}, uri[1024] = {0};
    if (sscanf((char *)buf, "%15s %1023s", method, uri) != 2) {
        close(cfd);
        return;
    }

    size_t content_len = 0;
    const char *cl = strcasestr((char *)buf, "\r\nContent-Length:");
    if (cl && cl < hdr_end) {
        content_len = (size_t)strtoull(cl + 17, NULL, 10);
    }

    if (strcmp(method, "GET") == 0 && (strcmp(uri, "/") == 0 || strncmp(uri, "/index.html", 11) == 0)) {
        send_simple(cfd, "200 OK", "text/html; charset=utf-8", web_index_html, web_index_html_len);
    } else if (strcmp(method, "GET") == 0 && strncmp(uri, "/api/photos", 11) == 0) {
        handle_list_photos(cfd);
    } else if (strcmp(method, "GET") == 0 && strncmp(uri, "/api/file", 9) == 0) {
        handle_get_file(cfd, uri);
    } else if (strcmp(method, "POST") == 0 && strncmp(uri, "/api/upload", 11) == 0) {
        handle_upload(cfd, uri, content_len, buf + hdr_len, body_in_buf);
    } else if (strcmp(method, "DELETE") == 0 && strncmp(uri, "/api/file", 9) == 0) {
        handle_delete(cfd, uri);
    } else if (strcmp(method, "POST") == 0 && strncmp(uri, "/api/show", 9) == 0) {
        handle_show(cfd, uri);
    } else {
        send_simple(cfd, "404 Not Found", "text/plain", "404 Not Found", 13);
    }
    close(cfd);
}

static void *server_thread(void *arg) {
    (void)arg;
    while (g_running) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof(cli);
        int cfd = accept(g_listen_fd, (struct sockaddr *)&cli, &clen);
        if (cfd < 0) {
            if (!g_running) break;
            if (errno == EINTR) continue;
            usleep(50000);
            continue;
        }
        handle_client(cfd);
    }
    return NULL;
}

int web_server_start(const char *photos_dir, int port) {
    if (g_running) return 0;
    snprintf(g_photos_dir, sizeof(g_photos_dir), "%s", photos_dir);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }

    pthread_mutex_lock(&g_lock);
    g_listen_fd = fd;
    g_running = 1;
    g_upload_count = 0;
    g_show_req[0] = '\0';
    pthread_mutex_unlock(&g_lock);

    if (pthread_create(&g_tid, NULL, server_thread, NULL) != 0) {
        g_running = 0;
        close(fd);
        g_listen_fd = -1;
        return -1;
    }
    fprintf(stderr, "Web Upload server listening on http://192.168.7.2:%d\n", port);
    return 0;
}

void web_server_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_listen_fd >= 0) {
        shutdown(g_listen_fd, SHUT_RDWR);
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    pthread_join(g_tid, NULL);
    fprintf(stderr, "Web Upload server stopped.\n");
}

int web_server_is_running(void) {
    return g_running;
}

int web_server_take_dirty(void) {
    pthread_mutex_lock(&g_lock);
    int d = g_dirty;
    g_dirty = 0;
    pthread_mutex_unlock(&g_lock);
    return d;
}

int web_server_take_show_request(char *out_path, size_t out_sz) {
    pthread_mutex_lock(&g_lock);
    int has = (g_show_req[0] != '\0');
    if (has) {
        snprintf(out_path, out_sz, "%s", g_show_req);
        g_show_req[0] = '\0';
    }
    pthread_mutex_unlock(&g_lock);
    return has;
}

int web_server_get_upload_count(void) {
    pthread_mutex_lock(&g_lock);
    int c = g_upload_count;
    pthread_mutex_unlock(&g_lock);
    return c;
}
