/*
 * RemoteX: the extra displays this host runs (see tr_vdisplay.h).
 *
 * Each one lives in <base>/<slot>/, written by its service
 * (tr_vdisplay_run.c). <base> is $REMOTEX_DISPLAYS_DIR, or
 * $XDG_RUNTIME_DIR/remotex/displays. The service runs as a transient
 * systemd user unit when there is a user manager, so it is not part of
 * RemoteX's own service and keeps running when RemoteX restarts; otherwise
 * it is started detached.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_vdisplay.h"

#include "tr_proc.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define READY_TIMEOUT_MS 20000
#define STOP_TIMEOUT_MS 12000
#define STARTING_STALE_S 60

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg);
}

static int mkdir_private(const char *path) {
    if (mkdir(path, 0700) == 0) return 0;
    if (errno != EEXIST) return -1;
    struct stat st;
    return (lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid()) ? 0 : -1;
}

static bool base_dir(char *out, size_t cap, bool create) {
    const char *over = getenv("REMOTEX_DISPLAYS_DIR");
    if (over && over[0] == '/') {
        if (snprintf(out, cap, "%s", over) >= (int)cap) return false;
        return !create || mkdir_private(out) == 0;
    }
    const char *run = getenv("XDG_RUNTIME_DIR");
    if (!run || run[0] != '/') return false;
    char parent[512];
    if (snprintf(parent, sizeof(parent), "%s/remotex", run) >= (int)sizeof(parent)) return false;
    if (snprintf(out, cap, "%s/displays", parent) >= (int)cap) return false;
    if (!create) return true;
    return mkdir_private(parent) == 0 && mkdir_private(out) == 0;
}

static bool slot_dir(int slot, char *out, size_t cap, bool create) {
    char base[512];
    if (!base_dir(base, sizeof(base), create)) return false;
    return snprintf(out, cap, "%s/%d", base, slot) < (int)cap;
}

static bool read_small(const char *dir, const char *name, char *buf, size_t cap) {
    char path[700];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
    return buf[0] != '\0';
}

/* The display's service: alive, and really ours (not a reused pid). */
static bool service_alive(pid_t pid) {
    if (pid <= 1 || kill(pid, 0) != 0) return false;
    char path[64], cmd[512];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
    close(fd);
    if (n <= 0) return false;
    cmd[n] = '\0';
    for (ssize_t i = 0; i < n; ++i) if (cmd[i] == '\0') cmd[i] = ' ';
    return strstr(cmd, "virtual-display-run") != NULL;
}

/* A short tag of the base folder, so test hosts and this host never share unit names. */
static void unit_name(int slot, char *out, size_t cap) {
    char base[512] = "";
    base_dir(base, sizeof(base), false);
    uint32_t h = 2166136261u;
    for (const char *c = base; *c; ++c) h = (h ^ (uint8_t)*c) * 16777619u;
    snprintf(out, cap, "remotex-display-%08x-%d.service", h, slot);
}

static bool use_systemd(void) {
    const char *mode = getenv("REMOTEX_VDISPLAY_SPAWN");
    if (mode && strcmp(mode, "direct") == 0) return false;
    const char *run = getenv("XDG_RUNTIME_DIR");
    if (!run || run[0] != '/' || !tr_proc_find_in_path("systemd-run")) return false;
    char sock[512];
    snprintf(sock, sizeof(sock), "%s/systemd/private", run);
    return access(sock, F_OK) == 0;
}

/* Empties a folder one level deep: its files and links (never followed). */
static void remove_entries(int dfd) {
    DIR *d = fdopendir(dfd);
    if (!d) {
        close(dfd);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        unlinkat(dirfd(d), e->d_name, 0);
    }
    closedir(d);
}

/* Removes what a display's service leaves (files, and its folder of bus service links), then its folder. */
static void remove_slot_dir(const char *dir) {
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd >= 0) {
        DIR *d = fdopendir(dfd);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                if (unlinkat(dirfd(d), e->d_name, 0) == 0) continue;
                int sub = openat(dirfd(d), e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (sub >= 0) {
                    remove_entries(sub);
                    unlinkat(dirfd(d), e->d_name, AT_REMOVEDIR);
                }
            }
            closedir(d);
        } else {
            close(dfd);
        }
    }
    rmdir(dir);
}

static void stop_service(int slot, const char *dir, pid_t pid) {
    char unit[128] = "";
    if (read_small(dir, "unit", unit, sizeof(unit)) && strncmp(unit, "remotex-display-", 16) == 0) {
        const char *argv[] = {"systemctl", "--user", "stop", unit, NULL};
        int code = -1;
        tr_proc_capture(argv, STOP_TIMEOUT_MS, 4096, true, NULL, NULL, &code);
    } else if (service_alive(pid)) {
        kill(pid, SIGTERM);
    }
    int64_t deadline = now_ms() + STOP_TIMEOUT_MS;
    while (service_alive(pid) && now_ms() < deadline) usleep(50 * 1000);
    if (service_alive(pid)) kill(pid, SIGKILL);
    (void)slot;
}

/* Reads a running display. Clears a stopped one's leftovers. */
static bool slot_state(int slot, tr_vdisplay_t *out) {
    char dir[600];
    if (!slot_dir(slot, dir, sizeof(dir), false)) return false;
    struct stat st;
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) return false;
    char buf[64];
    /* Being started or stopped right now: whoever is doing that owns the folder. */
    char stamp[64];
    if ((read_small(dir, "starting", stamp, sizeof(stamp)) || read_small(dir, "stopping", stamp, sizeof(stamp))) &&
        time(NULL) - atoll(stamp) < STARTING_STALE_S)
        return false;
    pid_t pid = read_small(dir, "ready", buf, sizeof(buf)) ? (pid_t)atoi(buf) : -1;
    if (pid <= 0) {
        remove_slot_dir(dir);
        return false;
    }
    char xname[32], size[32];
    if (!service_alive(pid) || !read_small(dir, "display", xname, sizeof(xname)) || xname[0] != ':' ||
        !read_small(dir, "size", size, sizeof(size))) {
        remove_slot_dir(dir);
        return false;
    }
    if (out) {
        memset(out, 0, sizeof(*out));
        snprintf(out->id, sizeof(out->id), "virtual-%d", slot);
        snprintf(out->name, sizeof(out->name), "Display %d", slot);
        snprintf(out->xname, sizeof(out->xname), "%s", xname);
        out->slot = slot;
        if (sscanf(size, "%dx%d", &out->width, &out->height) != 2) {
            out->width = TR_VDISPLAY_DEFAULT_W;
            out->height = TR_VDISPLAY_DEFAULT_H;
        }
    }
    return true;
}

static int parse_slot(const char *id) {
    if (!id || strncmp(id, "virtual-", 8) != 0 || !isdigit((unsigned char)id[8]) || id[9] != '\0') return -1;
    int slot = id[8] - '0';
    return (slot >= TR_VDISPLAY_FIRST_SLOT && slot <= TR_VDISPLAY_LAST_SLOT) ? slot : -1;
}

/* ------------------------------------------------------------------ API */

int tr_vdisplay_missing(const char **out, int max) {
    static const char *const need[] = {"Xvfb", "openbox", "dbus-daemon", NULL};
    int n = 0;
    for (int i = 0; need[i] && n < max; ++i) {
        if (!tr_proc_find_in_path(need[i])) out[n++] = need[i];
    }
    return n;
}

bool tr_vdisplay_supported(void) {
    char base[512];
    const char *missing[1];
    return base_dir(base, sizeof(base), false) && tr_vdisplay_missing(missing, 1) == 0;
}

bool tr_vdisplay_backend(void) {
    return true;
}

bool tr_vdisplay_is_id(const char *id) {
    return parse_slot(id) > 0;
}

int tr_vdisplay_list(tr_vdisplay_t *out, int max) {
    int n = 0;
    pthread_mutex_lock(&g_mu);
    for (int slot = TR_VDISPLAY_FIRST_SLOT; slot <= TR_VDISPLAY_LAST_SLOT && n < max; ++slot) {
        if (slot_state(slot, out ? &out[n] : NULL)) n++;
    }
    pthread_mutex_unlock(&g_mu);
    return n;
}

bool tr_vdisplay_lookup(const char *id, tr_vdisplay_t *out) {
    int slot = parse_slot(id);
    if (slot < 0) return false;
    pthread_mutex_lock(&g_mu);
    bool ok = slot_state(slot, out);
    pthread_mutex_unlock(&g_mu);
    return ok;
}

int tr_vdisplay_create(int width, int height, tr_vdisplay_t *out, char *err, size_t err_cap) {
    if (!tr_vdisplay_supported()) {
        set_err(err, err_cap, "Extra displays need Xvfb, openbox and dbus-daemon installed.");
        return -1;
    }
    if (width < 640 || width > 7680 || height < 480 || height > 4320) {
        set_err(err, err_cap, "Invalid display size.");
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    int slot = -1;
    char dir[600];
    for (int s = TR_VDISPLAY_FIRST_SLOT; s <= TR_VDISPLAY_LAST_SLOT && slot < 0; ++s) {
        slot_state(s, NULL);   /* clears a stopped display's folder */
        if (!slot_dir(s, dir, sizeof(dir), true)) {
            pthread_mutex_unlock(&g_mu);
            set_err(err, err_cap, "Could not create the display's folder.");
            return -1;
        }
        if (mkdir(dir, 0700) == 0) slot = s;
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_mu);
        set_err(err, err_cap, "There are already 4 displays.");
        return -1;
    }
    char stamp[32], size[32], slot_s[8];
    snprintf(stamp, sizeof(stamp), "%lld\n", (long long)time(NULL));
    char path[700];
    snprintf(path, sizeof(path), "%s/starting", dir);
    FILE *f = fopen(path, "w");
    if (f) {
        fputs(stamp, f);
        fclose(f);
    }
    /* The slot is reserved by its "starting" file: don't hold up everyone else while it starts. */
    pthread_mutex_unlock(&g_mu);
    snprintf(size, sizeof(size), "%dx%d", width, height);
    snprintf(slot_s, sizeof(slot_s), "%d", slot);

    char exe[1024];
    ssize_t el = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    exe[el > 0 ? el : 0] = '\0';
    char *deleted = strstr(exe, " (deleted)");
    if (deleted) *deleted = '\0';

    int rc = -1;
    if (use_systemd()) {
        char unit[128];
        unit_name(slot, unit, sizeof(unit));
        snprintf(path, sizeof(path), "%s/unit", dir);
        f = fopen(path, "w");
        if (f) {
            fprintf(f, "%s\n", unit);
            fclose(f);
        }
        /* The unit gets this process's environment for what matters to apps. */
        static const char *const pass[] = {"HOME", "PATH", "LANG", "LANGUAGE", "LC_ALL", "USER", "LOGNAME",
                                           "SHELL", "XDG_RUNTIME_DIR", "XDG_DATA_DIRS", "XDG_DATA_HOME",
                                           "XDG_CONFIG_DIRS", "XDG_CONFIG_HOME", "XDG_CACHE_HOME",
                                           "PULSE_SERVER", "PIPEWIRE_RUNTIME_DIR", NULL};
        char envs[16][1100];
        const char *argv[64];
        int a = 0, e = 0;
        char unit_arg[160], desc[96];
        snprintf(unit_arg, sizeof(unit_arg), "--unit=%s", unit);
        snprintf(desc, sizeof(desc), "--description=RemoteX display %d", slot);
        argv[a++] = "systemd-run";
        argv[a++] = "--user";
        argv[a++] = "--quiet";
        argv[a++] = "--collect";
        argv[a++] = unit_arg;
        argv[a++] = desc;
        argv[a++] = "--property=KillMode=control-group";
        argv[a++] = "--property=TimeoutStopSec=10";
        for (int i = 0; pass[i] && e < 16; ++i) {
            const char *v = getenv(pass[i]);
            if (!v) continue;
            if (snprintf(envs[e], sizeof(envs[e]), "--setenv=%s=%s", pass[i], v) >= (int)sizeof(envs[e])) continue;
            argv[a++] = envs[e++];
        }
        argv[a++] = "--";
        argv[a++] = exe;
        argv[a++] = "virtual-display-run";
        argv[a++] = "--dir";
        argv[a++] = dir;
        argv[a++] = "--slot";
        argv[a++] = slot_s;
        argv[a++] = "--size";
        argv[a++] = size;
        argv[a] = NULL;
        char *output = NULL;
        int code = -1;
        if (tr_proc_capture(argv, 15000, 8192, true, &output, NULL, &code) == 0 && code == 0) rc = 0;
        else fprintf(stderr, "[displays] systemd-run failed (%d): %s\n", code, output ? output : "");
        free(output);
    } else {
        const char *argv[] = {exe, "virtual-display-run", "--dir", dir, "--slot", slot_s, "--size", size, NULL};
        rc = tr_proc_spawn_detached(argv, NULL);
    }

    char msg[256] = "The display didn't start.";
    bool ready = false;
    if (rc == 0) {
        int64_t deadline = now_ms() + READY_TIMEOUT_MS;
        char buf[256];
        while (now_ms() < deadline) {
            if (read_small(dir, "error", buf, sizeof(buf))) {
                snprintf(msg, sizeof(msg), "%s", buf);
                break;
            }
            if (read_small(dir, "ready", buf, sizeof(buf)) && service_alive((pid_t)atoi(buf))) {
                ready = true;
                break;
            }
            usleep(50 * 1000);
        }
    }
    if (ready) {
        pthread_mutex_lock(&g_mu);
        snprintf(path, sizeof(path), "%s/starting", dir);
        unlink(path);
        ready = slot_state(slot, out);
        pthread_mutex_unlock(&g_mu);
    }
    if (!ready) {
        char buf[64];
        pid_t pid = read_small(dir, "ready", buf, sizeof(buf)) ? (pid_t)atoi(buf) : -1;
        stop_service(slot, dir, pid);
        remove_slot_dir(dir);
        set_err(err, err_cap, msg);
        return -1;
    }
    fprintf(stderr, "[displays] %s started on %s\n", out ? out->name : "display", out ? out->xname : "?");
    return 0;
}

int tr_vdisplay_remove(const char *id, char *err, size_t err_cap) {
    int slot = parse_slot(id);
    char dir[600];
    if (slot < 0 || !slot_dir(slot, dir, sizeof(dir), false)) {
        set_err(err, err_cap, "No such display.");
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    struct stat st;
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        pthread_mutex_unlock(&g_mu);
        set_err(err, err_cap, "No such display.");
        return -1;
    }
    char buf[64], path[700];
    if (read_small(dir, "starting", buf, sizeof(buf)) || read_small(dir, "stopping", buf, sizeof(buf))) {
        pthread_mutex_unlock(&g_mu);
        set_err(err, err_cap, "That display is starting or stopping.");
        return -1;
    }
    pid_t pid = read_small(dir, "ready", buf, sizeof(buf)) ? (pid_t)atoi(buf) : -1;
    snprintf(path, sizeof(path), "%s/stopping", dir);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%lld\n", (long long)time(NULL));
        fclose(f);
    }
    pthread_mutex_unlock(&g_mu);
    stop_service(slot, dir, pid);
    pthread_mutex_lock(&g_mu);
    remove_slot_dir(dir);
    pthread_mutex_unlock(&g_mu);
    fprintf(stderr, "[displays] Display %d stopped\n", slot);
    return 0;
}

int tr_vdisplay_launch(const char *id, char *const argv[], char *err, size_t err_cap) {
    tr_vdisplay_t d;
    char dir[600];
    if (!tr_vdisplay_lookup(id, &d) || !slot_dir(d.slot, dir, sizeof(dir), false)) {
        set_err(err, err_cap, "That display isn't running.");
        return -1;
    }
    char msg[8192];
    size_t len = 0;
    memcpy(msg, "launch", 7);
    len = 7;
    for (int i = 0; argv && argv[i]; ++i) {
        size_t n = strlen(argv[i]) + 1;
        if (len + n > sizeof(msg)) {
            set_err(err, err_cap, "That command is too long.");
            return -1;
        }
        memcpy(msg + len, argv[i], n);
        len += n;
    }
    if (len == 7) {
        set_err(err, err_cap, "Nothing to open.");
        return -1;
    }
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/control", dir) >= (int)sizeof(addr.sun_path)) {
        set_err(err, err_cap, "That display isn't running.");
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        send(fd, msg, len, MSG_NOSIGNAL) != (ssize_t)len) {
        if (fd >= 0) close(fd);
        set_err(err, err_cap, "That display isn't answering.");
        return -1;
    }
    struct pollfd pfd = {fd, POLLIN, 0};
    char reply[300];
    ssize_t n = poll(&pfd, 1, 10000) == 1 ? recv(fd, reply, sizeof(reply) - 1, 0) : -1;
    close(fd);
    if (n <= 0) {
        set_err(err, err_cap, "That display isn't answering.");
        return -1;
    }
    reply[n] = '\0';
    if (strncmp(reply, "ok ", 3) == 0) return atoi(reply + 3);
    set_err(err, err_cap, strncmp(reply, "error ", 6) == 0 ? reply + 6 : "Could not open the app.");
    return -1;
}
