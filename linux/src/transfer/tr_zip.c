#include "tr_zip.h"
#include "tr_files.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define ZIP_BUF        65536u
#define ZIP_U32_MAX    0xFFFFFFFFull
#define ZIP_U16_MAX    0xFFFFull
/* Use ZIP64 sizes from just under 4 GiB on: deflate can grow a file by 0.03%. No lower
 * than needed, because some readers (Java's ZipInputStream) expect ZIP64 sizes after the
 * data only when a size really is past 4 GiB. */
#define ZIP_BIG_FILE   0xFFC00000ull
#define ZIP_FLAG_DESCRIPTOR 0x0008u /* sizes and CRC follow the data */
#define ZIP_FLAG_UTF8       0x0800u
#define ZIP_METHOD_STORE    0u
#define ZIP_METHOD_DEFLATE  8u

typedef struct {
    const char *root;
    bool scan_only;
    uint64_t max_items;
    tr_zip_sink_cb sink;
    void *userdata;
    tr_zip_stats_t stats;

    char path[PATH_MAX + 512]; /* name inside the ZIP; folders end in '/' */
    size_t path_len;

    uint8_t *out;              /* waiting to go to the sink */
    size_t out_len;
    uint64_t offset;           /* bytes written so far, including those waiting */
    uint64_t read;             /* bytes of the folder's files read so far */

    uint8_t *in;
    z_stream packer;           /* fast compression */
    z_stream wrapper;          /* level 0, for files that are already compressed */
    bool packer_ready;
    bool wrapper_ready;

    uint8_t *dir;              /* central directory, built as entries are written */
    size_t dir_len;
    size_t dir_cap;
    uint64_t dir_count;
} zip_t;

/* Little-endian field writers. Each returns the position after the field. */
static uint8_t *put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    return p + 2;
}

static uint8_t *put32(uint8_t *p, uint32_t v) {
    return put16(put16(p, v & 0xFFFFu), v >> 16);
}

static uint8_t *put64(uint8_t *p, uint64_t v) {
    return put32(put32(p, (uint32_t)v), (uint32_t)(v >> 32));
}

static uint32_t clamp32(uint64_t v) {
    return v >= ZIP_U32_MAX ? (uint32_t)ZIP_U32_MAX : (uint32_t)v;
}

static bool flush_out(zip_t *z) {
    if (z->out_len == 0) return true;
    bool ok = z->sink(z->out, z->out_len, z->read, z->userdata);
    z->out_len = 0;
    return ok;
}

static bool emit(zip_t *z, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    z->offset += len;
    while (len > 0) {
        size_t n = ZIP_BUF - z->out_len;
        if (n > len) n = len;
        memcpy(z->out + z->out_len, p, n);
        z->out_len += n;
        p += n;
        len -= n;
        if (z->out_len == ZIP_BUF && !flush_out(z)) return false;
    }
    return true;
}

static void dos_time(time_t t, uint32_t *date, uint32_t *clock) {
    struct tm tm;
    *date = (1u << 5) | 1u; /* 1980-01-01, the earliest ZIP date */
    *clock = 0;
    if (!localtime_r(&t, &tm) || tm.tm_year < 80) return;
    if (tm.tm_year > 207) tm.tm_year = 207;
    int sec = tm.tm_sec > 59 ? 59 : tm.tm_sec;
    *date = ((uint32_t)(tm.tm_year - 80) << 9) | ((uint32_t)(tm.tm_mon + 1) << 5) | (uint32_t)tm.tm_mday;
    *clock = ((uint32_t)tm.tm_hour << 11) | ((uint32_t)tm.tm_min << 5) | (uint32_t)(sec / 2);
}

/* The UTC modification time, which the DOS fields can't express. */
static uint8_t *put_time_extra(uint8_t *p, time_t t) {
    if (t < 0 || t > INT32_MAX) return p;
    p = put16(p, 0x5455);
    p = put16(p, 5);
    *p++ = 1;
    return put32(p, (uint32_t)t);
}

static tr_zip_result_t dir_append(zip_t *z, const uint8_t *data, size_t len) {
    if (z->dir_len + len > z->dir_cap) {
        size_t cap = z->dir_cap ? z->dir_cap : 16384;
        while (cap < z->dir_len + len) cap *= 2;
        uint8_t *grown = (uint8_t *)realloc(z->dir, cap);
        if (!grown) return TR_ZIP_ERR_MEMORY;
        z->dir = grown;
        z->dir_cap = cap;
    }
    memcpy(z->dir + z->dir_len, data, len);
    z->dir_len += len;
    return TR_ZIP_OK;
}

typedef struct {
    bool folder;
    bool big;          /* ZIP64 sizes in the local header and data descriptor */
    uint32_t mode;
    time_t mtime;
    uint64_t offset;
    uint32_t crc;
    uint64_t packed;
    uint64_t size;
} zip_entry_t;

static bool write_local_header(zip_t *z, const zip_entry_t *e) {
    uint8_t h[80];
    uint8_t extra[40];
    uint8_t *x = extra;
    if (e->big) {
        x = put16(x, 0x0001);
        x = put16(x, 16);
        x = put64(x, 0);
        x = put64(x, 0);
    }
    x = put_time_extra(x, e->mtime);
    uint32_t date, clock;
    dos_time(e->mtime, &date, &clock);

    uint8_t *p = put32(h, 0x04034b50u);
    p = put16(p, e->big ? 45 : 20);
    p = put16(p, ZIP_FLAG_UTF8 | (e->folder ? 0 : ZIP_FLAG_DESCRIPTOR));
    p = put16(p, e->folder ? ZIP_METHOD_STORE : ZIP_METHOD_DEFLATE);
    p = put16(p, clock);
    p = put16(p, date);
    p = put32(p, 0);
    p = put32(p, e->big ? (uint32_t)ZIP_U32_MAX : 0);
    p = put32(p, e->big ? (uint32_t)ZIP_U32_MAX : 0);
    p = put16(p, (uint32_t)z->path_len);
    p = put16(p, (uint32_t)(x - extra));
    return emit(z, h, (size_t)(p - h)) && emit(z, z->path, z->path_len) &&
           emit(z, extra, (size_t)(x - extra));
}

static tr_zip_result_t add_to_directory(zip_t *z, const zip_entry_t *e) {
    uint8_t h[64];
    uint8_t extra[64];
    uint8_t big[32];
    uint8_t *b = big;
    if (e->size >= ZIP_U32_MAX) b = put64(b, e->size);
    if (e->packed >= ZIP_U32_MAX) b = put64(b, e->packed);
    if (e->offset >= ZIP_U32_MAX) b = put64(b, e->offset);
    size_t big_len = (size_t)(b - big);
    uint8_t *x = extra;
    if (big_len > 0) {
        x = put16(x, 0x0001);
        x = put16(x, (uint32_t)big_len);
        memcpy(x, big, big_len);
        x += big_len;
    }
    x = put_time_extra(x, e->mtime);
    uint32_t date, clock;
    dos_time(e->mtime, &date, &clock);

    uint8_t *p = put32(h, 0x02014b50u);
    p = put16(p, (3u << 8) | 45u); /* made on Unix: the high attribute bits are the mode */
    p = put16(p, (e->big || big_len > 0) ? 45 : 20);
    p = put16(p, ZIP_FLAG_UTF8 | (e->folder ? 0 : ZIP_FLAG_DESCRIPTOR));
    p = put16(p, e->folder ? ZIP_METHOD_STORE : ZIP_METHOD_DEFLATE);
    p = put16(p, clock);
    p = put16(p, date);
    p = put32(p, e->crc);
    p = put32(p, clamp32(e->packed));
    p = put32(p, clamp32(e->size));
    p = put16(p, (uint32_t)z->path_len);
    p = put16(p, (uint32_t)(x - extra));
    p = put16(p, 0); /* comment */
    p = put16(p, 0); /* disk */
    p = put16(p, 0); /* internal attributes */
    p = put32(p, (e->mode << 16) | (e->folder ? 0x10u : 0u));
    p = put32(p, clamp32(e->offset));

    tr_zip_result_t rc = dir_append(z, h, (size_t)(p - h));
    if (rc == TR_ZIP_OK) rc = dir_append(z, (const uint8_t *)z->path, z->path_len);
    if (rc == TR_ZIP_OK) rc = dir_append(z, extra, (size_t)(x - extra));
    if (rc == TR_ZIP_OK) z->dir_count++;
    return rc;
}

static tr_zip_result_t write_folder_entry(zip_t *z, const struct stat *st) {
    zip_entry_t e = {
        .folder = true,
        /* Keep the folder writable for its owner, so it can be extracted into. */
        .mode = S_IFDIR | (st->st_mode & 0777u) | 0700u,
        .mtime = st->st_mtime,
        .offset = z->offset,
    };
    if (!write_local_header(z, &e)) return TR_ZIP_ERR_SINK;
    return add_to_directory(z, &e);
}

/* Formats that deflate can't shrink: copy them instead of spending CPU on them. */
static bool already_compressed(const char *name) {
    static const char *const exts[] = {
        "7z", "aac", "apk", "avif", "br", "bz2", "deb", "docx", "epub", "flac", "gif", "gz",
        "heic", "heif", "jar", "jpeg", "jpg", "m4a", "m4v", "mkv", "mov", "mp3", "mp4",
        "odp", "ods", "odt", "ogg", "opus", "png", "pptx", "rar", "rpm", "tbz", "tgz",
        "txz", "webm", "webp", "whl", "woff", "woff2", "xlsx", "xz", "zip", "zst",
    };
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) {
        if (strcasecmp(dot + 1, exts[i]) == 0) return true;
    }
    return false;
}

static z_stream *compressor_for(zip_t *z, const char *name) {
    bool copy = already_compressed(name);
    z_stream *s = copy ? &z->wrapper : &z->packer;
    bool *ready = copy ? &z->wrapper_ready : &z->packer_ready;
    if (*ready) return deflateReset(s) == Z_OK ? s : NULL;
    if (deflateInit2(s, copy ? 0 : 1, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) return NULL;
    *ready = true;
    return s;
}

static tr_zip_result_t write_file_entry(zip_t *z, int fd, const struct stat *st, const char *name) {
    z_stream *s = compressor_for(z, name);
    if (!s) return TR_ZIP_ERR_MEMORY;
    zip_entry_t e = {
        .big = (uint64_t)st->st_size >= ZIP_BIG_FILE,
        .mode = S_IFREG | (st->st_mode & 0777u),
        .mtime = st->st_mtime,
        .offset = z->offset,
        .crc = (uint32_t)crc32(0L, Z_NULL, 0),
    };
    if (!write_local_header(z, &e)) return TR_ZIP_ERR_SINK;

    /* Stop at the size the file had when it was opened: a log that keeps growing would
     * otherwise never end, and could outgrow the size fields chosen above. */
    uint64_t left = (uint64_t)st->st_size;
    bool last = false;
    while (!last) {
        size_t have = 0;
        while (have < ZIP_BUF && left > 0) {
            size_t want = ZIP_BUF - have;
            if (want > left) want = (size_t)left;
            ssize_t n = read(fd, z->in + have, want);
            if (n < 0) {
                if (errno == EINTR) continue;
                return TR_ZIP_ERR_READ;
            }
            if (n == 0) {
                left = 0; /* it was cut short since it was opened */
                break;
            }
            have += (size_t)n;
            left -= (uint64_t)n;
            z->read += (uint64_t)n;
        }
        last = left == 0;
        e.crc = (uint32_t)crc32(e.crc, z->in, (uInt)have);
        e.size += have;

        s->next_in = z->in;
        s->avail_in = (uInt)have;
        do {
            s->next_out = z->out + z->out_len;
            s->avail_out = (uInt)(ZIP_BUF - z->out_len);
            uInt room = s->avail_out;
            if (deflate(s, last ? Z_FINISH : Z_NO_FLUSH) == Z_STREAM_ERROR) return TR_ZIP_ERR_MEMORY;
            size_t made = room - s->avail_out;
            z->out_len += made;
            z->offset += made;
            e.packed += made;
            if (z->out_len == ZIP_BUF && !flush_out(z)) return TR_ZIP_ERR_SINK;
        } while (s->avail_out == 0);
    }

    if (!e.big && (e.packed > ZIP_U32_MAX || e.size > ZIP_U32_MAX)) return TR_ZIP_ERR_READ;

    uint8_t d[24];
    uint8_t *p = put32(d, 0x08074b50u);
    p = put32(p, e.crc);
    p = e.big ? put64(p, e.packed) : put32(p, (uint32_t)e.packed);
    p = e.big ? put64(p, e.size) : put32(p, (uint32_t)e.size);
    if (!emit(z, d, (size_t)(p - d))) return TR_ZIP_ERR_SINK;
    return add_to_directory(z, &e);
}

static bool fd_inside_root(const char *root, int fd) {
    char link[64];
    char target[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n <= 0) return false;
    target[n] = '\0';
    return tr_files_inside_root(root, target);
}

/*
 * Failures of this process, the disk or a network mount (NFS: ESTALE, sshfs: ENOTCONN),
 * rather than an item that just can't be read. They end the ZIP, because skipping would
 * leave out files the user expects without saying so.
 */
static bool is_hard_error(int err) {
    return err == EMFILE || err == ENFILE || err == ENOMEM || err == EIO ||
           err == ESTALE || err == ENOTCONN;
}

/*
 * Open the regular file called name in dfd, or return -1. A link is followed only to a
 * regular file inside the root; the opened file is what's checked, not the path.
 */
static int open_file(const zip_t *z, int dfd, const char *name, bool link, struct stat *st) {
    errno = 0;
    if (link && (fstatat(dfd, name, st, 0) != 0 || !S_ISREG(st->st_mode))) return -1;
    int fd = openat(dfd, name, O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC | (link ? 0 : O_NOFOLLOW));
    if (fd < 0) return -1;
    if (fstat(fd, st) != 0 || !S_ISREG(st->st_mode) || st->st_size < 0 ||
        (link && !fd_inside_root(z->root, fd))) {
        close(fd);
        errno = 0;
        return -1;
    }
    return fd;
}

static bool path_push(zip_t *z, const char *name, bool folder) {
    size_t n = strlen(name);
    if (z->path_len + n + 2 > sizeof(z->path)) return false;
    for (size_t i = 0; i < n; ++i) {
        /* Windows reads a backslash in a ZIP name as a folder separator. */
        z->path[z->path_len++] = name[i] == '\\' ? '_' : name[i];
    }
    if (folder) z->path[z->path_len++] = '/';
    z->path[z->path_len] = '\0';
    return true;
}

static void path_pop(zip_t *z, size_t len) {
    z->path_len = len;
    z->path[len] = '\0';
}

static bool count_item(zip_t *z, uint64_t *counter) {
    if (z->stats.files + z->stats.folders >= z->max_items) return false;
    (*counter)++;
    return true;
}

static tr_zip_result_t add_file(zip_t *z, int dfd, const char *name, bool link) {
    struct stat st;
    int fd = open_file(z, dfd, name, link, &st);
    if (fd < 0) {
        if (is_hard_error(errno)) return TR_ZIP_ERR_READ;
        z->stats.skipped++;
        return TR_ZIP_OK;
    }
    tr_zip_result_t rc = TR_ZIP_OK;
    if (!count_item(z, &z->stats.files)) {
        rc = TR_ZIP_ERR_TOO_MANY;
    } else {
        z->stats.bytes += (uint64_t)st.st_size;
        if (!z->scan_only) rc = write_file_entry(z, fd, &st, name);
    }
    close(fd);
    return rc;
}

static tr_zip_result_t walk(zip_t *z, int dfd, int depth);

static tr_zip_result_t add_folder(zip_t *z, int dfd, const char *name, int depth) {
    errno = 0;
    int sub = depth >= TR_ZIP_MAX_DEPTH
        ? -1
        : openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (sub < 0 && is_hard_error(errno)) return TR_ZIP_ERR_READ;
    struct stat st;
    if (sub < 0 || fstat(sub, &st) != 0) {
        if (sub >= 0) close(sub);
        z->stats.skipped++;
        return TR_ZIP_OK;
    }
    if (!count_item(z, &z->stats.folders)) {
        close(sub);
        return TR_ZIP_ERR_TOO_MANY;
    }
    if (!z->scan_only) {
        tr_zip_result_t rc = write_folder_entry(z, &st);
        if (rc != TR_ZIP_OK) {
            close(sub);
            return rc;
        }
    }
    return walk(z, sub, depth + 1);
}

/* Add everything in dfd, and close it. */
static tr_zip_result_t walk(zip_t *z, int dfd, int depth) {
    DIR *dir = fdopendir(dfd);
    if (!dir) {
        close(dfd);
        return TR_ZIP_ERR_MEMORY;
    }
    tr_zip_result_t rc = TR_ZIP_OK;
    while (rc == TR_ZIP_OK) {
        /* readdir() returns NULL both at the end and on an error; only errno tells them apart. */
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno != 0) rc = TR_ZIP_ERR_READ;
            break;
        }
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (!tr_files_valid_name(name)) {
            z->stats.skipped++;
            continue;
        }
        struct stat st;
        errno = 0;
        if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (is_hard_error(errno)) {
                rc = TR_ZIP_ERR_READ;
                break;
            }
            z->stats.skipped++; /* e.g. removed since it was listed */
            continue;
        }
        bool folder = S_ISDIR(st.st_mode);
        size_t len = z->path_len;
        if ((!folder && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) || !path_push(z, name, folder)) {
            z->stats.skipped++;
            continue;
        }
        rc = folder ? add_folder(z, dfd, name, depth) : add_file(z, dfd, name, S_ISLNK(st.st_mode));
        path_pop(z, len);
    }
    closedir(dir);
    return rc;
}

static tr_zip_result_t finish(zip_t *z) {
    const uint64_t start = z->offset;
    if (z->dir_len > 0 && !emit(z, z->dir, z->dir_len)) return TR_ZIP_ERR_SINK;
    uint8_t e[98];
    uint8_t *p = e;
    if (z->dir_count >= ZIP_U16_MAX || z->dir_len >= ZIP_U32_MAX || start >= ZIP_U32_MAX) {
        const uint64_t record = z->offset;
        p = put32(p, 0x06064b50u); /* ZIP64 end of central directory */
        p = put64(p, 44);
        p = put16(p, (3u << 8) | 45u);
        p = put16(p, 45);
        p = put32(p, 0);
        p = put32(p, 0);
        p = put64(p, z->dir_count);
        p = put64(p, z->dir_count);
        p = put64(p, z->dir_len);
        p = put64(p, start);
        p = put32(p, 0x07064b50u); /* and where to find it */
        p = put32(p, 0);
        p = put64(p, record);
        p = put32(p, 1);
    }
    const uint32_t count = z->dir_count >= ZIP_U16_MAX ? (uint32_t)ZIP_U16_MAX : (uint32_t)z->dir_count;
    p = put32(p, 0x06054b50u);
    p = put16(p, 0);
    p = put16(p, 0);
    p = put16(p, count);
    p = put16(p, count);
    p = put32(p, clamp32(z->dir_len));
    p = put32(p, clamp32(start));
    p = put16(p, 0);
    if (!emit(z, e, (size_t)(p - e)) || !flush_out(z)) return TR_ZIP_ERR_SINK;
    return TR_ZIP_OK;
}

static int open_top(const char *root, const char *abs_dir, struct stat *st) {
    int fd = open(abs_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    if (fstat(fd, st) != 0 || !fd_inside_root(root, fd)) {
        close(fd);
        return -1;
    }
    return fd;
}

tr_zip_result_t tr_zip_scan(const char *root_real, const char *abs_dir,
                            uint64_t max_items, tr_zip_stats_t *stats) {
    struct stat st;
    int fd = open_top(root_real, abs_dir, &st);
    if (fd < 0) return TR_ZIP_ERR_OPEN;
    zip_t *z = (zip_t *)calloc(1, sizeof(*z));
    if (!z) {
        close(fd);
        return TR_ZIP_ERR_MEMORY;
    }
    z->root = root_real;
    z->scan_only = true;
    z->max_items = max_items;
    tr_zip_result_t rc = walk(z, fd, 0);
    if (stats) *stats = z->stats;
    free(z);
    return rc;
}

tr_zip_result_t tr_zip_folder(const char *root_real, const char *abs_dir, const char *top_name,
                              uint64_t max_items, tr_zip_sink_cb sink, void *userdata,
                              tr_zip_stats_t *stats) {
    struct stat st;
    int fd = open_top(root_real, abs_dir, &st);
    if (fd < 0) return TR_ZIP_ERR_OPEN;
    zip_t *z = (zip_t *)calloc(1, sizeof(*z));
    if (z) {
        z->out = (uint8_t *)malloc(ZIP_BUF);
        z->in = (uint8_t *)malloc(ZIP_BUF);
    }
    tr_zip_result_t rc = TR_ZIP_ERR_MEMORY;
    if (!z || !z->out || !z->in) {
        close(fd);
    } else {
        z->root = root_real;
        z->max_items = max_items;
        z->sink = sink;
        z->userdata = userdata;
        rc = path_push(z, top_name, true) ? write_folder_entry(z, &st) : TR_ZIP_ERR_OPEN;
        if (rc == TR_ZIP_OK) rc = walk(z, fd, 0);
        else close(fd);
        if (rc == TR_ZIP_OK) rc = finish(z);
        if (stats) *stats = z->stats;
    }
    if (z) {
        if (z->packer_ready) deflateEnd(&z->packer);
        if (z->wrapper_ready) deflateEnd(&z->wrapper);
        free(z->out);
        free(z->in);
        free(z->dir);
        free(z);
    }
    return rc;
}
