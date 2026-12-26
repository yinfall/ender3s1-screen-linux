// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <stdlib.h>

typedef struct {
    char name[97], dos[16];
    uint32_t size, mtime;
    uint64_t order;
} FileEntry;

#define ORDER_KEY "user.marlin.order"

static inline uint64_t file_order(int fd) {
    uint64_t order;
    return fgetxattr(fd, ORDER_KEY, &order, sizeof order) == sizeof order ? order : 0;
}

static int compare_files(const void *a, const void *b) {
    const FileEntry *x = a, *y = b;
    if (x->order != y->order) return x->order > y->order ? -1 : 1;
    if (x->mtime != y->mtime) return x->mtime > y->mtime ? -1 : 1;
    return strcmp(x->name, y->name);
}

// Keep the newest entries even if readdir returns the newest file last.
static int list_dir_ext(const char *path, const char *ext, int max_len, FileEntry *out, int limit) {
    if (limit <= 0) return 0;
    DIR *dir = opendir(path);
    if (!dir) return 0;
    int count = 0;
    const size_t suffix = strlen(ext);
    const int uploads = !strcmp(ext, ".gcode") && strcmp(path, "/mnt/usb");
    struct dirent *e;
    while ((e = readdir(dir))) {
        const char *name = e->d_name;
        size_t n = strlen(name);
        struct stat st;
        if (n <= suffix || n > (size_t)max_len || name[0] == '.' || strcasecmp(name + n - suffix, ext)
            || fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW)
            || !S_ISREG(st.st_mode) || st.st_nlink != 1) continue;
        FileEntry item = { .mtime = st.st_mtime > 0 ? (uint32_t)st.st_mtime : 0,
                           .size = st.st_size > UINT32_MAX ? UINT32_MAX : (uint32_t)st.st_size };
        memcpy(item.name, name, n + 1);
        if (uploads) {
            int fd = openat(dirfd(dir), name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
            if (fd >= 0) {
                item.order = file_order(fd);
                close(fd);
            }
        }
        int pos = count;
        while (pos && compare_files(&item, out + pos - 1) < 0) --pos;
        if (pos == limit) continue;
        if (count < limit) ++count;
        memmove(out + pos + 1, out + pos, (count - pos - 1) * sizeof item);
        out[pos] = item;
    }
    closedir(dir);
    return count;
}

// Drop only an incomplete final UTF-8 sequence from a fixed-size display copy.
static inline void trim_utf8(char *s) {
    size_t n = strlen(s);
    if (!n) return;
    size_t i = n - 1;
    while (i && ((unsigned char)s[i] & 0xC0) == 0x80) --i;
    unsigned char c = s[i];
    size_t bytes = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    if (n - i < bytes) s[i] = 0;
}
