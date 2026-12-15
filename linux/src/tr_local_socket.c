#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_local_socket.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

static bool socket_dir(char *out, size_t cap) {
    const char *run = getenv("XDG_RUNTIME_DIR");
    int n;
    if (run && run[0] == '/') {
        n = snprintf(out, cap, "%s/remotex", run);
    } else {
        const char *state = getenv("XDG_STATE_HOME");
        const char *home = getenv("HOME");
        if (state && state[0] == '/') {
            n = snprintf(out, cap, "%s/remotex/run", state);
        } else if (home && home[0] == '/') {
            n = snprintf(out, cap, "%s/.local/state/remotex/run", home);
        } else {
            return false;
        }
    }
    return n > 0 && (size_t)n < cap;
}

bool tr_local_socket_path(uint16_t port, char *out, size_t cap) {
    char dir[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (!out || cap == 0 || port == 0 || !socket_dir(dir, sizeof(dir))) return false;
    int n = snprintf(out, cap, "%s/http-%u.sock", dir, (unsigned)port);
    return n > 0 && (size_t)n < cap && (size_t)n < sizeof(((struct sockaddr_un *)0)->sun_path);
}

static bool mkdir_private(const char *path) {
    if (mkdir(path, 0700) == 0 || errno == EEXIST) return true;
    if (errno != ENOENT) return false;
    char parent[256];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return false;
    *slash = '\0';
    if (!mkdir_private(parent)) return false;
    return mkdir(path, 0700) == 0 || errno == EEXIST;
}

bool tr_local_socket_prepare_dir(const char *sock_path, char *err, size_t err_cap) {
    char dir[256];
    if (!sock_path || snprintf(dir, sizeof(dir), "%s", sock_path) >= (int)sizeof(dir)) {
        if (err && err_cap) snprintf(err, err_cap, "socket path too long");
        return false;
    }
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) {
        if (err && err_cap) snprintf(err, err_cap, "bad socket path");
        return false;
    }
    *slash = '\0';
    if (!mkdir_private(dir)) {
        if (err && err_cap) snprintf(err, err_cap, "cannot create %s: %s", dir, strerror(errno));
        return false;
    }
    struct stat st;
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
        if (err && err_cap) snprintf(err, err_cap, "%s is not a directory owned by this user", dir);
        return false;
    }
    if ((st.st_mode & 0077) != 0 && chmod(dir, 0700) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "cannot make %s private: %s", dir, strerror(errno));
        return false;
    }
    return true;
}

int tr_local_socket_connect(uint16_t port) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (!tr_local_socket_path(port, addr.sun_path, sizeof(addr.sun_path))) {
        errno = ENOENT;
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != getuid()) {
        close(fd);
        errno = EPERM;
        return -1;
    }
    return fd;
}
