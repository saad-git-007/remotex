/*
 * RemoteX: who-is-connecting checks in tailhttp.
 *
 *  - Requests on the private Unix socket carry the kernel's SO_PEERCRED uid and
 *    via_unix; loopback TCP requests never have via_unix.
 *  - A loopback TCP client that has already closed (orphaned, then TIME_WAIT, which
 *    /proc/net/tcp lists with uid 0) must never be reported as root.
 *  - A live socket left at the Unix path makes a second server refuse to start, and
 *    a stale one is replaced.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tailhttp/tailhttp.h"
#include "tailhttp/tailhttp_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static long g_uid = -2;
static int g_via_unix = -1;
static int g_hits = 0;

static void on_request(tailhttp_conn_t *conn, const tailhttp_req_t *req, void *ud) {
    (void)ud;
    pthread_mutex_lock(&g_mu);
    g_uid = req->peer_uid;
    g_via_unix = req->via_unix ? 1 : 0;
    g_hits++;
    pthread_mutex_unlock(&g_mu);
    tailhttp_send_bytes(conn, 200, "text/plain", "ok", 2, NULL);
}

static void sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void roundtrip(int fd) {
    const char *req = "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    CHECK(send(fd, req, strlen(req), MSG_NOSIGNAL) == (ssize_t)strlen(req));
    char buf[512];
    ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
    CHECK(n > 12);
    buf[n] = '\0';
    CHECK(strncmp(buf, "HTTP/1.1 200", 12) == 0);
    close(fd);
}

static int connect_unix(const char *path) {
    struct sockaddr_un ua;
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    snprintf(ua.sun_path, sizeof(ua.sun_path), "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    if (connect(fd, (struct sockaddr *)&ua, sizeof(ua)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_tcp(uint16_t port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    CHECK(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    return fd;
}

static void test_server_peers(const char *dir) {
    char path[108];
    snprintf(path, sizeof(path), "%s/http.sock", dir);

    tailhttp_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_addr = "127.0.0.1";
    cfg.port = 0;
    cfg.unix_path = path;
    cfg.on_request = on_request;
    tailhttp_server_t *srv = tailhttp_create(&cfg);
    CHECK(srv && tailhttp_start(srv) == 0);

    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISSOCK(st.st_mode));
    CHECK((st.st_mode & 0777) == 0600);

    /* Unix socket: kernel-reported uid, via_unix set. */
    roundtrip(connect_unix(path));
    pthread_mutex_lock(&g_mu);
    CHECK(g_via_unix == 1);
    CHECK(g_uid == (long)getuid());
    pthread_mutex_unlock(&g_mu);

    /* Loopback TCP: our own uid from /proc/net/tcp, never via_unix. */
    roundtrip(connect_tcp(tailhttp_port(srv)));
    pthread_mutex_lock(&g_mu);
    CHECK(g_via_unix == 0);
    CHECK(g_uid == (long)getuid());
    pthread_mutex_unlock(&g_mu);

    /* A second server on the same path must refuse while the first is live. */
    tailhttp_config_t cfg2 = cfg;
    tailhttp_server_t *srv2 = tailhttp_create(&cfg2);
    CHECK(srv2 && tailhttp_start(srv2) != 0);
    tailhttp_destroy(srv2);

    tailhttp_destroy(srv);
    CHECK(lstat(path, &st) != 0 && errno == ENOENT); /* removed on stop */

    /* A stale socket (nobody listening) is replaced. */
    int stale = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un ua;
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    snprintf(ua.sun_path, sizeof(ua.sun_path), "%s", path);
    CHECK(bind(stale, (struct sockaddr *)&ua, sizeof(ua)) == 0);
    close(stale);
    srv = tailhttp_create(&cfg);
    CHECK(srv && tailhttp_start(srv) == 0);
    roundtrip(connect_unix(path));
    tailhttp_destroy(srv);

    /* Anything that is not a socket is never removed. */
    FILE *f = fopen(path, "w");
    CHECK(f);
    fclose(f);
    srv = tailhttp_create(&cfg);
    CHECK(srv && tailhttp_start(srv) != 0);
    tailhttp_destroy(srv);
    CHECK(lstat(path, &st) == 0 && S_ISREG(st.st_mode));
    unlink(path);
}

/* A client that already closed must not be reported as root (TIME_WAIT shows uid 0). */
static void test_closed_client_is_not_root(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(lfd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(lfd, 8) == 0);
    socklen_t alen = sizeof(a);
    CHECK(getsockname(lfd, (struct sockaddr *)&a, &alen) == 0);

    /* Live connection: our uid. */
    int c1 = connect_tcp(ntohs(a.sin_port));
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int s1 = accept(lfd, (struct sockaddr *)&peer, &plen);
    CHECK(s1 >= 0);
    CHECK(tailhttp_loopback_peer_uid(&peer, s1) == (long)getuid());
    close(c1);
    close(s1);

    /* Client sends and closes before the server accepts. */
    int c2 = connect_tcp(ntohs(a.sin_port));
    CHECK(send(c2, "GET / HTTP/1.1\r\n\r\n", 18, MSG_NOSIGNAL) == 18);
    close(c2);
    sleep_ms(250); /* orphaned FIN_WAIT2 becomes a TIME_WAIT entry */
    plen = sizeof(peer);
    int s2 = accept(lfd, (struct sockaddr *)&peer, &plen);
    CHECK(s2 >= 0);
    long uid = tailhttp_loopback_peer_uid(&peer, s2);
    CHECK(uid != 0);
    CHECK(uid == -1);
    close(s2);
    close(lfd);
}

int main(void) {
    char dir[] = "/tmp/rx-peer-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    test_server_peers(dir);
    test_closed_client_is_not_root();
    rmdir(dir);
    printf("test_tailhttp_peer: all passed\n");
    return 0;
}
