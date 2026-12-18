// SPDX-License-Identifier: GPL-2.0-or-later
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <asm/termbits.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <signal.h>

enum { READY = 1, HELLO, PING, LIST = 0x41, OPEN, READ, CLOSE, ERROR = 0x7f, CONTROL = 0x81, EVENT = 0xc1, FAULT_MSG = 0xe1 };
enum { HEADER = 14, BLOCK = 512, FLAG = 0x7e, ESC = 0x7d, VS_BAUD = 250000 };
static int ui = -1;
static pid_t ui_pid;
static int port, root, file = -1;
static struct stat original;
static char opened[97];
static uint32_t session, last_seq;
static uint8_t reply[HEADER + BLOCK + 2];
static size_t reply_size;
static DIR *listing;
static uint32_t cursor;
static uint64_t stat_rx_frames, stat_rx_retries, stat_rx_crc_err, stat_session_resets;
static int64_t stat_last_flush;
static int stat_dirty;

static uint32_t get32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t x) {
    for (unsigned i = 0; i < 4; i++) p[i] = x >> (8 * i);
}

static uint16_t checksum(const uint8_t *p, size_t n) {
    uint16_t crc = 0xffff;
    while (n--) {
        crc ^= (uint16_t)*p++ << 8;
        for (int i = 0; i < 8; i++)
            crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
    }
    return crc;
}

static int send_frame(void) {
    uint8_t wire[2 * sizeof reply + 2];
    uint16_t crc = checksum(reply, reply_size);
    reply[reply_size] = crc;
    reply[reply_size + 1] = crc >> 8;
    size_t n = 0;
    wire[n++] = FLAG;
    for (size_t i = 0; i < reply_size + 2; i++) {
        uint8_t c = reply[i];
        if (c == FLAG || c == ESC) {
            wire[n++] = ESC;
            c ^= 0x20;
        }
        wire[n++] = c;
    }
    wire[n++] = FLAG;
    for (size_t pos = 0; pos < n;) {
        ssize_t written = write(port, wire + pos, n - pos);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return -1;
        pos += written;
    }
    return 0;
}

static void release(void) {
    if (file >= 0) close(file);
    file = -1;
    opened[0] = 0;
    if (listing) closedir(listing);
    listing = NULL;
}

static int new_session(void) {
    release();
    last_seq = 0;
    do {
        if (getrandom(&session, sizeof session, 0) != sizeof session) return -1;
    } while (!session);
    memset(reply, 0, HEADER);
    reply[0] = 1;
    reply[1] = READY;
    put32(reply + 2, session);
    reply_size = HEADER;
    return send_frame();
}

static int valid_leaf(const char *name) {
    size_t len = strlen(name);
    return len > 6 && len <= 96 && name[0] != '.' && !strchr(name, '/')
        && !strcasecmp(name + len - 6, ".gcode");
}

static int valid_fw_leaf(const char *name) {
    size_t len = strlen(name);
    return len > 4 && len <= 92 && name[0] != '.' && !strchr(name, '/')
        && !strcasecmp(name + len - 4, ".bin");
}

static int valid_name(const char *name) {
    size_t len = strlen(name);
    if (len > 96) return 0;
    if (!strncmp(name, "usb/", 4)) return valid_leaf(name + 4);
    if (!strncmp(name, "fw/", 3)) return valid_fw_leaf(name + 3);
    return valid_leaf(name);
}

static int unchanged(void) {
    struct stat st;
    return fstat(file, &st) == 0 && st.st_size == original.st_size
        && st.st_ctim.tv_sec == original.st_ctim.tv_sec
        && st.st_ctim.tv_nsec == original.st_ctim.tv_nsec;
}

// Return the payload size, or a storage error. Only one file can be active.
static int serve(uint8_t op, uint32_t offset, const uint8_t *body, size_t len) {
    uint8_t *out = reply + HEADER;
    if (op == EVENT && (len == 4 || len == 36 || (len >= 56 && len <= 96))) {
        // A datagram contains session (4B), event payload zero-padded to 96B, and opened filename (97B).
        // Read actions before posting new input so stale clicks never cross sessions.
        if (file >= 0 && !unchanged()) return -1;
        if (ui < 0) return 0;
        uint8_t action[106];
        ssize_t n = recv(ui, action, sizeof action - 1, MSG_DONTWAIT);
        uint8_t status[4 + 96 + sizeof opened];
        memset(status, 0, sizeof status);
        put32(status, session);
        memcpy(status + 4, body, len);
        memcpy(status + 4 + 96, opened, sizeof opened);
        send(ui, status, sizeof status, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 5 || n > 105 || get32(action) != session) return 0;
        uint8_t act = action[4];
        size_t pay = (size_t)(n - 5);
        if (act == 1 || act == 20) {
            action[n] = 0;
            if (file >= 0 || !valid_name((const char*)action + 5)) return 0;
            if (act == 20 && strncmp((const char*)action + 5, "fw/", 3)) return 0;
        }
        else if (act == 19) {
            action[n] = 0;
            if (file >= 0 || pay < 5 || pay > 100 || memchr(action + 9, 0, pay - 4)
                || !valid_name((const char*)action + 9)) return 0;
        }
        else if (act == 5 || act == 18) {
            if (pay < 1 || pay > 63 || memchr(action + 5, 0, pay)) return 0;
        }
        else if (act == 2 || act == 3 || act == 4 || act == 13 || act == 14 || act == 15 || act == 16) {
            if (pay != 0) return 0;
        }
        else if (act == 6 || act == 7 || act == 9 || act == 10 || act == 11 || act == 17) {
            if (pay != 2) return 0;
        }
        else if (act == 8 || act == 12) {
            if (pay != 1) return 0;
        }
        else return 0;
        reply[1] = CONTROL;
        memcpy(out, action + 4, n - 4);
        return n - 4;
    }
    if (op != OPEN && len) return -1;
    switch (op) {
    case HELLO: {
        static const char identity[] = "F1C100s\0\x01" "Local";
        memcpy(out, identity, sizeof identity);
        return sizeof identity;
    }
    case PING:
        return file < 0 || unchanged() ? 0 : -1;
    case LIST:
        if (file >= 0) return -1;
        if (!offset) {
            release();
            int fd = openat(root, ".", O_RDONLY | O_DIRECTORY);
            if (fd < 0) return -1;
            listing = fdopendir(fd);
            if (!listing) { close(fd); return -1; }
            cursor = 0;
        }
        if (!listing || offset != cursor) return -1;
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(listing);
            if (!entry) return errno ? -1 : 0;
            struct stat st;
            if (!valid_name(entry->d_name)
                || fstatat(root, entry->d_name, &st, AT_SYMLINK_NOFOLLOW)
                || !S_ISREG(st.st_mode) || st.st_nlink != 1) continue;
            cursor++;
            size_t n = strlen(entry->d_name);
            memcpy(out, entry->d_name, n);
            return n;
        }
    case OPEN: {
        char name[97];
        if (file >= 0 || !len || len >= sizeof name || memchr(body, 0, len)) return -1;
        memcpy(name, body, len);
        name[len] = 0;
        if (!valid_name(name)) return -1;
        release();
        if (!strncmp(name, "usb/", 4)) {
            int udir = open("/mnt/usb", O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
            if (udir < 0) return -1;
            file = openat(udir, name + 4, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
            close(udir);
        } else if (!strncmp(name, "fw/", 3)) {
            int fdir = open("/mnt/cache/FIRMWARE", O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
            if (fdir < 0) return -1;
            file = openat(fdir, name + 3, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
            close(fdir);
        } else {
            file = openat(root, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        }
        if (file < 0 || fstat(file, &original) || !S_ISREG(original.st_mode) || original.st_nlink != 1
            || original.st_size > UINT32_MAX || flock(file, LOCK_SH | LOCK_NB)) return -1;
        memcpy(opened, name, len + 1);
        put32(out, original.st_size);
        return 4;
    }
    case READ: {
        if (file < 0 || offset >= original.st_size || !unchanged()) return -1;
        size_t n = original.st_size - offset;
        if (n > BLOCK) n = BLOCK;
        if (pread(file, out, n, offset) != (ssize_t)n || !unchanged()) return -1;
        return n;
    }
    case CLOSE:
        release();
        return 0;
    default:
        return -1;
    }
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t deadline;

static void write_stats(int64_t now, int force) {
    if (!force && (!stat_dirty || now - stat_last_flush < 5000)) return;
    int fd = open("/tmp/vs_stats.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    char buf[192];
    int n = snprintf(buf, sizeof buf,
        "baud=%d\nrx_frames=%llu\nrx_retries=%llu\nrx_crc_err=%llu\nsession_resets=%llu\n",
        (int)VS_BAUD,
        (unsigned long long)stat_rx_frames,
        (unsigned long long)stat_rx_retries,
        (unsigned long long)stat_rx_crc_err,
        (unsigned long long)stat_session_resets);
    if (n > 0 && write(fd, buf, (size_t)n) == (ssize_t)n) {
        close(fd);
        rename("/tmp/vs_stats.tmp", "/tmp/vs_stats");
    } else {
        close(fd);
        unlink("/tmp/vs_stats.tmp");
    }
    stat_last_flush = now;
    stat_dirty = 0;
}

static void record_mcu_fault(const uint8_t *body, size_t len) {
    static char last_saved[97];
    static int64_t last_saved_ms;
    char msg[97];
    size_t n = len < 96 ? len : 96;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = body[i];
        msg[i] = (c >= 0x20 && c < 0x7f) ? (char)c : ' ';
    }
    while (n > 0 && msg[n - 1] == ' ') n--;
    msg[n] = 0;
    if (!msg[0]) strcpy(msg, "Printer Halted");

    int64_t now = now_ms();
    // Deduplicate back-to-back duplicate fault frames sent by virtualNotifyKill()
    if (!strcmp(msg, last_saved) && now - last_saved_ms < 2000) return;
    strcpy(last_saved, msg);
    last_saved_ms = now;

    int lfd = open("/tmp/marlin_fault.last.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lfd >= 0) {
        if (write(lfd, msg, strlen(msg)) == (ssize_t)strlen(msg)) {
            close(lfd);
            rename("/tmp/marlin_fault.last.tmp", "/tmp/marlin_fault.last");
        } else {
            close(lfd);
            unlink("/tmp/marlin_fault.last.tmp");
        }
    }

    // Persist fault history on /mnt/cache if available (rotate at 32 KiB)
    struct stat st;
    if (stat("/mnt/cache", &st) == 0 && S_ISDIR(st.st_mode)) {
        if (stat("/mnt/cache/marlin_fault.log", &st) == 0 && st.st_size > 32768) {
            rename("/mnt/cache/marlin_fault.log", "/mnt/cache/marlin_fault.log.old");
        }
        int pfd = open("/mnt/cache/marlin_fault.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (pfd >= 0) {
            char line[160];
            int ln = snprintf(line, sizeof line, "[up=%llds] %s\n", (long long)(now / 1000), msg);
            if (ln > 0 && write(pfd, line, (size_t)ln) == (ssize_t)ln) {
                fsync(pfd);
            }
            close(pfd);
        }
    }
}

static int request(const uint8_t *p, size_t n) {
    if (!n) return 0;
    if (n < HEADER + 2 || p[0] != 1
        || checksum(p, n - 2) != (p[n - 2] | p[n - 1] << 8)) {
        stat_rx_crc_err++;
        stat_dirty = 1;
        write_stats(now_ms(), 1);
        return 0;
    }
    if (p[1] == FAULT_MSG) {
        record_mcu_fault(p + HEADER, n - HEADER - 2);
        return 0;
    }
    if (get32(p + 2) != session) return 0;
    uint32_t seq = get32(p + 6);
    if (!seq || seq < last_seq || (!last_seq && p[1] != HELLO)) return 0;
    int64_t now = now_ms();
    deadline = now + 3000;
    if (seq == last_seq) {
        stat_rx_retries++;
        stat_dirty = 1;
        write_stats(now, 1);
        return send_frame();
    }
    stat_rx_frames++;
    stat_dirty = 1;
    last_seq = seq;
    memcpy(reply, p, HEADER);
    int size = serve(p[1], get32(p + 10), p + HEADER, n - HEADER - 2);
    if (size < 0) {
        release();
        reply[1] = ERROR;
        size = 0;
    }
    reply_size = HEADER + size;
    return send_frame();
}

static int run(void) {
    uint8_t buf[128], frame[HEADER + 96 + 2];
    size_t n = 0;
    int escaped = 0, discard = 1;
    struct pollfd fd = { .fd = port, .events = POLLIN };
    write_stats(now_ms(), 1);
    for (;;) {
        if (ui_pid && waitpid(ui_pid, NULL, WNOHANG) == ui_pid) return -1;
        int64_t now = now_ms();
        write_stats(now, 0);
        if (now >= deadline) {
            if (last_seq) {
                stat_session_resets++;
                stat_dirty = 1;
                write_stats(now, 1);
            }
            if ((last_seq || !session ? new_session() : send_frame()) < 0) return -1;
            deadline = now + 500;
        }
        int ready = poll(&fd, 1, 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
        if (!ready) continue;
        ssize_t count = read(port, buf, sizeof buf);
        if (count <= 0) return -1;
        for (ssize_t i = 0; i < count; i++) {
            uint8_t c = buf[i];
            if (c == FLAG) {
                if (!discard && !escaped && request(frame, n) < 0) return -1;
                n = 0;
                escaped = discard = 0;
            }
            else if (!discard) {
                if (n == sizeof frame) {
                    discard = 1;
                    stat_rx_crc_err++;
                    stat_dirty = 1;
                }
                else if (!escaped && c == ESC) escaped = 1;
                else {
                    frame[n++] = escaped ? c ^ 0x20 : c;
                    escaped = 0;
                }
            }
        }
    }
}

static int configure_uart(int fd, unsigned baud) {
    struct termios2 cfg;
    if (ioctl(fd, TCGETS2, &cfg) < 0) return -1;
    cfg.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    cfg.c_oflag &= ~OPOST;
    cfg.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    cfg.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS | CBAUD);
    cfg.c_cflag |= CS8 | CLOCAL | CREAD | BOTHER;
    cfg.c_cc[VMIN] = 1;
    cfg.c_cc[VTIME] = 0;
    cfg.c_ispeed = baud;
    cfg.c_ospeed = baud;
    return ioctl(fd, TCSETS2, &cfg);
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 4) {
        fprintf(stderr, "usage: %s TTY [GCODE_DIRECTORY [UI]]\n", argv[0]);
        return 2;
    }
    root = open(argc >= 3 ? argv[2] : "/mnt/cache/GCODE", O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
    if (root < 0) { perror("GCODE directory"); return 1; }
    port = open(argv[1], O_RDWR | O_NOCTTY);
    if (port < 0 || configure_uart(port, VS_BAUD) < 0) {
        perror("250000 8N1");
        return 1;
    }
    if (argc == 4) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair)) return 1;
        pid_t parent = getpid(), child = fork();
        if (child < 0) return 1;
        if (!child) {
            if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent) _exit(1);
            close(port);
            close(root);
            close(pair[0]);
            char fd[16];
            snprintf(fd, sizeof fd, "%d", pair[1]);
            execl(argv[3], argv[3], fd, argv[2], NULL);
            _exit(127);
        }
        close(pair[1]);
        ui = pair[0];
        ui_pid = child;
    }
    run();
    release();
    return 1;
}
