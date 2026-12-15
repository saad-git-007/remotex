#include "tr_files.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool tr_files_disabled(void) {
    const char *v = getenv("REMOTEX_DISABLE_FILE_BROWSER");
    return v && v[0] && strcmp(v, "0") != 0;
}

bool tr_files_root(const char *raw_root, char *out, size_t cap) {
    if (!raw_root || raw_root[0] != '/') return false;
    char resolved[PATH_MAX];
    if (!realpath(raw_root, resolved)) return false;
    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    size_t n = strlen(resolved);
    if (n + 1 > cap) return false;
    memcpy(out, resolved, n + 1);
    return true;
}

static bool valid_name_bytes(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7F) return false;
        if (c < 0x80) { p++; continue; }
        int extra;
        uint32_t cp;
        if ((c & 0xE0) == 0xC0) { extra = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { extra = 3; cp = c & 0x07; }
        else return false;
        for (int i = 1; i <= extra; ++i) {
            if ((p[i] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i] & 0x3F);
        }
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
            (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        p += extra + 1;
    }
    return true;
}

/* Is path equal to root or inside it? Both are canonical. */
static bool inside_root(const char *root, const char *path) {
    size_t n = strlen(root);
    if (strncmp(path, root, n) != 0) return false;
    if (path[n] == '\0') return true;
    if (n == 1 && root[0] == '/') return true;
    return path[n] == '/';
}

int tr_files_resolve(const char *root_real, const char *rel, bool want_dir,
                     char *abs_out, size_t abs_cap, char *rel_out, size_t rel_cap) {
    if (!root_real || root_real[0] != '/') return 500;
    if (!rel) rel = "";
    size_t rel_len = strlen(rel);
    if (rel_len >= PATH_MAX || rel[0] == '/' || !valid_name_bytes(rel)) return 400;

    char joined[PATH_MAX];
    size_t len = (size_t)snprintf(joined, sizeof(joined), "%s", root_real);
    if (len >= sizeof(joined)) return 400;
    const char *p = rel;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t seg = (size_t)(p - start);
        if ((seg == 1 && start[0] == '.') || (seg == 2 && start[0] == '.' && start[1] == '.')) {
            return 400;
        }
        if (len + 1 + seg >= sizeof(joined)) return 400;
        joined[len++] = '/';
        memcpy(joined + len, start, seg);
        len += seg;
        joined[len] = '\0';
    }

    char resolved[PATH_MAX];
    if (!realpath(joined, resolved)) {
        return (errno == EACCES) ? 403 : 404;
    }
    if (!inside_root(root_real, resolved)) return 403;

    struct stat st;
    if (stat(resolved, &st) != 0) return 404;
    if (want_dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) return 400;

    size_t res_len = strlen(resolved);
    if (res_len + 1 > abs_cap) return 400;
    memcpy(abs_out, resolved, res_len + 1);

    size_t root_len = strlen(root_real);
    const char *tail = resolved + root_len;
    if (root_len == 1) tail = resolved + 1;
    while (*tail == '/') tail++;
    if (strlen(tail) + 1 > rel_cap) return 400;
    snprintf(rel_out, rel_cap, "%s", tail);
    return 0;
}

int tr_files_list(const char *root_real, const char *abs_dir, tr_jb_t *jb,
                  size_t max_entries, bool *truncated) {
    if (truncated) *truncated = false;
    int dfd = open(abs_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return -1;
    DIR *dir = fdopendir(dfd);
    if (!dir) {
        close(dfd);
        return -1;
    }

    int count = 0;
    tr_jb_arr_begin(jb);
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (!valid_name_bytes(name)) continue;

        struct stat lst;
        if (fstatat(dfd, name, &lst, AT_SYMLINK_NOFOLLOW) != 0) continue;
        bool link = S_ISLNK(lst.st_mode);
        struct stat st = lst;
        if (link) {
            char full[PATH_MAX];
            char target[PATH_MAX];
            if ((size_t)snprintf(full, sizeof(full), "%s/%s", abs_dir, name) >= sizeof(full)) continue;
            if (!realpath(full, target) || !inside_root(root_real, target)) continue;
            if (stat(target, &st) != 0) continue;
        }
        bool is_dir = S_ISDIR(st.st_mode);
        if (!is_dir && !S_ISREG(st.st_mode)) continue;

        if ((size_t)count >= max_entries) {
            if (truncated) *truncated = true;
            break;
        }
        tr_jb_obj_begin(jb);
        tr_jb_kv_str(jb, "name", name);
        tr_jb_kv_bool(jb, "dir", is_dir);
        tr_jb_kv_uint(jb, "size", is_dir ? 0 : (uint64_t)st.st_size);
        tr_jb_kv_int(jb, "mtime", (int64_t)st.st_mtime);
        tr_jb_kv_bool(jb, "hidden", name[0] == '.');
        if (link) tr_jb_kv_bool(jb, "link", true);
        tr_jb_obj_end(jb);
        count++;
    }
    tr_jb_arr_end(jb);
    closedir(dir);
    return count;
}
