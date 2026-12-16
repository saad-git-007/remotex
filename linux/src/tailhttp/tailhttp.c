#include "tailhttp_request_internal.h"

#include <sys/stat.h>
#include <sys/un.h>

/*
 * RemoteX: find which local user owns the client end of a loopback TCP
 * connection by matching it in /proc/net/tcp (local = peer address, remote =
 * our listening address). Lets the host tell its own user apart from other
 * local accounts. Only an ESTABLISHED socket counts: once a client closes, its
 * socket is orphaned and later listed as TIME_WAIT with uid 0, which would let
 * any user pass for root. Returns -1 if not found.
 */
long tailhttp_loopback_peer_uid(const struct sockaddr_in *peer, int fd) {
    struct sockaddr_in self;
    socklen_t slen = sizeof(self);
    if (getsockname(fd, (struct sockaddr *)&self, &slen) != 0 || self.sin_family != AF_INET) {
        return -1;
    }
    FILE *f = fopen("/proc/net/tcp", "r");
    if (!f) return -1;
    char want_local[32];
    char want_remote[32];
    snprintf(want_local, sizeof(want_local), "%08X:%04X",
             (unsigned)peer->sin_addr.s_addr, (unsigned)ntohs(peer->sin_port));
    snprintf(want_remote, sizeof(want_remote), "%08X:%04X",
             (unsigned)self.sin_addr.s_addr, (unsigned)ntohs(self.sin_port));
    char line[512];
    long uid = -1;
    if (!fgets(line, sizeof(line), f)) { /* header */
        fclose(f);
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        char local[64], remote[64], st[8];
        unsigned long u = 0;
        int slot = 0;
        /* sl local_address rem_address st tx:rx tr:tm retrnsmt uid ... */
        if (sscanf(line, " %d: %63s %63s %7s %*s %*s %*s %lu", &slot, local, remote, st, &u) == 5 &&
            strcasecmp(local, want_local) == 0 && strcasecmp(remote, want_remote) == 0) {
            if (strcmp(st, "01") == 0) uid = (long)u; /* TCP_ESTABLISHED */
            break;
        }
    }
    fclose(f);
    return uid;
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    bool overflow;
} body_accum_t;

static bool accum_chunk(const uint8_t *data, size_t len, void *userdata) {
    body_accum_t *a = (body_accum_t *)userdata;
    if (a->len + len > TAILHTTP_MAX_BODY_BYTES) {
        a->overflow = true;
        return false;
    }
    if (a->len + len + 1 > a->cap) {
        size_t ncap = a->cap ? a->cap * 2 : 4096;
        while (ncap < a->len + len + 1) ncap *= 2;
        if (ncap > TAILHTTP_MAX_BODY_BYTES + 1) ncap = TAILHTTP_MAX_BODY_BYTES + 1;
        char *nb = (char *)realloc(a->buf, ncap);
        if (!nb) {
            a->overflow = true;
            return false;
        }
        a->buf = nb;
        a->cap = ncap;
    }
    memcpy(a->buf + a->len, data, len);
    a->len += len;
    a->buf[a->len] = '\0';
    return true;
}

static int wait_for_request_bytes(tailhttp_conn_t *conn, int timeout_ms) {
    if (conn->rx_pos < conn->rx_len) return 1;
    ssize_t n = tailhttp_recv_interruptible(conn, conn->rx_buf, conn->rx_cap, timeout_ms);
    if (n > 0) {
        conn->rx_pos = 0;
        conn->rx_len = (size_t)n;
        return 1;
    }
    return 0;
}

static void *conn_worker(void *arg) {
    tailhttp_conn_t *conn = (tailhttp_conn_t *)arg;
    tailhttp_server_t *srv = conn->srv;

    sigset_t pipe_mask;
    sigemptyset(&pipe_mask);
    sigaddset(&pipe_mask, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_mask, NULL);

    struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(conn->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(conn->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(conn->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int nodelay = 1;
    setsockopt(conn->fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    int req_count = 0;
    while (atomic_load_explicit(&srv->running, memory_order_relaxed)) {
        if (conn->rx_pos >= conn->rx_len) {
            int idle_ms = (req_count == 0) ? TAILHTTP_INITIAL_IDLE_MS : TAILHTTP_KEEPALIVE_IDLE_MS;
            if (wait_for_request_bytes(conn, idle_ms) <= 0) {
                break;
            }
        }

        conn->content_length = -1;
        conn->chunked = false;
        conn->response_sent = false;
        conn->keep_alive = false;
        conn->body_complete = true;
        conn->send_failed = false;
        conn->is_head = false;
        conn->progress = NULL;
        conn->body_sent = 0;

        tailhttp_req_t req;
        parse_status_t ps = tailhttp_parse_request_head(conn, &req);
        if (ps == PARSE_EOF) {
            break;
        }
        if (ps == PARSE_BAD_REQUEST) {
            conn->keep_alive = false;
            tailhttp_send_error(conn, 400, "Bad request", NULL, false);
            break;
        }
        if (ps == PARSE_HEADER_TOO_LARGE) {
            conn->keep_alive = false;
            tailhttp_send_error(conn, 431, "Request header fields too large", NULL, false);
            break;
        }

        req_count++;
        bool streaming = srv->is_streaming && srv->is_streaming(&req, srv->userdata);
        bool body_ok = true;
        if (!streaming && (req.chunked || req.content_length > 0)) {
            if (!req.chunked && req.content_length > TAILHTTP_MAX_BODY_BYTES) {
                conn->keep_alive = false;
                tailhttp_send_error(conn, 413, "Payload too large", NULL, false);
                body_ok = false;
            } else {
                body_accum_t acc = {0};
                if (tailhttp_stream_body(conn, accum_chunk, &acc) != 0) {
                    free(acc.buf);
                    conn->keep_alive = false;
                    tailhttp_send_error(conn, acc.overflow ? 413 : 400,
                                        acc.overflow ? "Payload too large" : "Invalid request body",
                                        NULL, false);
                    body_ok = false;
                } else {
                    req.body = acc.buf;
                    req.body_len = acc.len;
                }
            }
        }
        if (body_ok && srv->on_request) {
            srv->on_request(conn, &req, srv->userdata);
            if (!conn->response_sent) {
                conn->keep_alive = false;
                tailhttp_send_error(conn, 404, "Not found", NULL, false);
            }
        }
        tailhttp_free_req(&req);

        if (!body_ok || !conn->keep_alive || !conn->body_complete || conn->send_failed) {
            break;
        }
    }

    if (!conn->body_complete && conn->response_sent && !conn->send_failed) {
        shutdown(conn->fd, SHUT_WR);
    }
    close(conn->fd);
    free(conn->rx_buf);
    free(conn);
    atomic_fetch_sub(&srv->active_conns, 1);
    return NULL;
}

static void accept_one(tailhttp_server_t *srv, int lfd, bool is_unix) {
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    int cfd = accept4(lfd, (struct sockaddr *)&ss, &slen, SOCK_CLOEXEC); /* RemoteX: not inherited by children */
    if (cfd < 0) return;

    if (atomic_load(&srv->active_conns) >= TAILHTTP_MAX_CONNS) {
        close(cfd);
        return;
    }

    tailhttp_conn_t *conn = (tailhttp_conn_t *)calloc(1, sizeof(*conn));
    if (!conn) {
        close(cfd);
        return;
    }
    conn->fd = cfd;
    conn->srv = srv;
    conn->rx_cap = 16384;
    conn->rx_buf = (uint8_t *)malloc(conn->rx_cap);
    if (!conn->rx_buf) {
        close(cfd);
        free(conn);
        return;
    }
    conn->peer_uid = -1;
    if (is_unix) {
        /* RemoteX: the kernel says who connected; nothing to parse or race. */
        struct ucred cred;
        socklen_t clen = sizeof(cred);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0) {
            conn->peer_uid = (long)cred.uid;
        }
        conn->via_unix = true;
        snprintf(conn->peer_ip, sizeof(conn->peer_ip), "127.0.0.1");
    } else if (ss.ss_family == AF_INET) {
        struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
        inet_ntop(AF_INET, &s4->sin_addr, conn->peer_ip, sizeof(conn->peer_ip));
        if ((ntohl(s4->sin_addr.s_addr) >> 24) == 127) {
            conn->peer_uid = tailhttp_loopback_peer_uid(s4, cfd);
        }
    } else if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
        inet_ntop(AF_INET6, &s6->sin6_addr, conn->peer_ip, sizeof(conn->peer_ip));
    }

    atomic_fetch_add(&srv->active_conns, 1);
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, conn_worker, conn) != 0) {
        atomic_fetch_sub(&srv->active_conns, 1);
        close(cfd);
        free(conn->rx_buf);
        free(conn);
    }
    pthread_attr_destroy(&attr);
}

static void *accept_loop(void *arg) {
    tailhttp_server_t *srv = (tailhttp_server_t *)arg;
    struct pollfd pfds[3];
    pfds[0].fd = srv->listen_fd;
    pfds[0].events = POLLIN;
    pfds[1].fd = srv->wake_pipe[0];
    pfds[1].events = POLLIN;
    pfds[2].fd = srv->unix_fd; /* poll ignores a negative fd */
    pfds[2].events = POLLIN;
    pfds[2].revents = 0;

    while (atomic_load(&srv->running)) {
        int rc = poll(pfds, 3, 500);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;
        if (pfds[1].revents & POLLIN) {
            char drain[16];
            ssize_t ign = read(srv->wake_pipe[0], drain, sizeof(drain));
            (void)ign;
            if (!atomic_load(&srv->running)) break;
        }
        if (pfds[0].revents & POLLIN) accept_one(srv, srv->listen_fd, false);
        if (srv->unix_fd >= 0 && (pfds[2].revents & POLLIN)) accept_one(srv, srv->unix_fd, true);
    }
    return NULL;
}

tailhttp_server_t *tailhttp_create(const tailhttp_config_t *cfg) {
    if (!cfg || !cfg->on_request) return NULL;
    tailhttp_server_t *srv = (tailhttp_server_t *)calloc(1, sizeof(*srv));
    if (!srv) return NULL;
    snprintf(srv->bind_addr, sizeof(srv->bind_addr), "%s",
             (cfg->bind_addr && cfg->bind_addr[0]) ? cfg->bind_addr : "127.0.0.1");
    srv->port = cfg->port;
    srv->listen_fd = -1;
    srv->unix_fd = -1;
    if (cfg->unix_path && cfg->unix_path[0]) {
        if (strlen(cfg->unix_path) >= sizeof(srv->unix_path)) {
            free(srv);
            return NULL;
        }
        snprintf(srv->unix_path, sizeof(srv->unix_path), "%s", cfg->unix_path);
    }
    srv->wake_pipe[0] = -1;
    srv->wake_pipe[1] = -1;
    srv->on_request = cfg->on_request;
    srv->is_streaming = cfg->is_streaming;
    srv->userdata = cfg->userdata;
    atomic_init(&srv->running, false);
    atomic_init(&srv->active_conns, 0);
    return srv;
}

/*
 * RemoteX: listen on the private Unix socket. A leftover socket from a host that
 * died is replaced; a live one (another host on the same port) is an error, and
 * anything that is not a socket is never removed.
 */
static int listen_unix(const char *path) {
    struct sockaddr_un ua;
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(ua.sun_path)) return -1;
    memcpy(ua.sun_path, path, strlen(path));

    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) return -1;
        int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (probe < 0) return -1;
        bool live = connect(probe, (struct sockaddr *)&ua, sizeof(ua)) == 0;
        close(probe);
        if (live) return -1;
        unlink(path);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&ua, sizeof(ua)) != 0) {
        close(fd);
        return -1;
    }
    if (chmod(path, 0600) != 0 || listen(fd, 64) != 0) {
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

int tailhttp_start(tailhttp_server_t *srv) {
    if (!srv || srv->started) return -1;
    if (pipe2(srv->wake_pipe, O_CLOEXEC) != 0) return -1;

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        close(srv->wake_pipe[0]);
        close(srv->wake_pipe[1]);
        srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        return -1;
    }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(srv->port);
    if (inet_pton(AF_INET, srv->bind_addr, &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 64) != 0) {
        close(fd);
        close(srv->wake_pipe[0]);
        close(srv->wake_pipe[1]);
        srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        return -1;
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
        srv->port = ntohs(addr.sin_port);
    }

    srv->listen_fd = fd;
    if (srv->unix_path[0]) {
        srv->unix_fd = listen_unix(srv->unix_path);
        if (srv->unix_fd < 0) {
            close(fd);
            srv->listen_fd = -1;
            close(srv->wake_pipe[0]);
            close(srv->wake_pipe[1]);
            srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
            return -1;
        }
    }
    atomic_store(&srv->running, true);
    if (pthread_create(&srv->accept_thread, NULL, accept_loop, srv) != 0) {
        atomic_store(&srv->running, false);
        close(fd);
        srv->listen_fd = -1;
        if (srv->unix_fd >= 0) {
            close(srv->unix_fd);
            srv->unix_fd = -1;
            unlink(srv->unix_path);
        }
        close(srv->wake_pipe[0]);
        close(srv->wake_pipe[1]);
        srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        return -1;
    }
    srv->started = true;
    return 0;
}

void tailhttp_stop(tailhttp_server_t *srv) {
    if (!srv || !srv->started) return;
    atomic_store(&srv->running, false);
    if (srv->wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t ign = write(srv->wake_pipe[1], &b, 1);
        (void)ign;
    }
    pthread_join(srv->accept_thread, NULL);
    while (atomic_load(&srv->active_conns) > 0) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000L };
        nanosleep(&ts, NULL);
    }
    srv->started = false;
    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    if (srv->unix_fd >= 0) {
        close(srv->unix_fd);
        srv->unix_fd = -1;
        unlink(srv->unix_path);
    }
    if (srv->wake_pipe[0] >= 0) {
        close(srv->wake_pipe[0]);
        srv->wake_pipe[0] = -1;
    }
    if (srv->wake_pipe[1] >= 0) {
        close(srv->wake_pipe[1]);
        srv->wake_pipe[1] = -1;
    }
}

void tailhttp_destroy(tailhttp_server_t *srv) {
    if (!srv) return;
    tailhttp_stop(srv);
    free(srv);
}

uint16_t tailhttp_port(const tailhttp_server_t *srv) {
    return srv ? srv->port : 0;
}
