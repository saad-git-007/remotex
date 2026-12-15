#include "tr_tailscale.h"
#include "tr_json.h"
#include "tr_proc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    TR_TS_CMD_TIMEOUT_MS = 5000,
};

static bool parse_digits(const char *s, size_t n, int *out) {
    int v = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

int64_t tr_parse_rfc3339_utc(const char *s) {
    if (!s || !s[0]) return 0;
    size_t len = strlen(s);
    if (len < 20 || s[4] != '-' || s[7] != '-' ||
        (s[10] != 'T' && s[10] != 't' && s[10] != ' ') ||
        s[13] != ':' || s[16] != ':') {
        return 0;
    }
    int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
    if (!parse_digits(s + 0, 4, &year) || year < 2000 ||
        !parse_digits(s + 5, 2, &mon) || mon < 1 || mon > 12 ||
        !parse_digits(s + 8, 2, &day) || day < 1 || day > 31 ||
        !parse_digits(s + 11, 2, &hour) || hour < 0 || hour > 23 ||
        !parse_digits(s + 14, 2, &min) || min < 0 || min > 59 ||
        !parse_digits(s + 17, 2, &sec) || sec < 0 || sec > 60) {
        return 0;
    }
    size_t idx = 19;
    if (idx < len && s[idx] == '.') {
        ++idx;
        while (idx < len && s[idx] >= '0' && s[idx] <= '9') ++idx;
    }
    int64_t tz_offset = 0;
    if (idx >= len) return 0;
    if (s[idx] == 'Z' || s[idx] == 'z') {
        ++idx;
    } else if (s[idx] == '+' || s[idx] == '-') {
        int sign = (s[idx] == '+') ? 1 : -1;
        int tzh = 0, tzm = 0;
        if (idx + 6 > len || s[idx + 3] != ':' ||
            !parse_digits(s + idx + 1, 2, &tzh) ||
            !parse_digits(s + idx + 4, 2, &tzm)) {
            return 0;
        }
        tz_offset = (int64_t)sign * ((int64_t)tzh * 3600 + (int64_t)tzm * 60);
        idx += 6;
    } else {
        return 0;
    }
    if (idx != len) return 0;
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = year - 1900;
    t.tm_mon = mon - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = min;
    t.tm_sec = sec > 59 ? 59 : sec;
    time_t epoch = timegm(&t);
    if (epoch <= 0) return 0;
    return (int64_t)epoch - tz_offset;
}

static void strip_trailing_dot(char *s) {
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && s[len - 1] == '.') {
        s[--len] = '\0';
    }
}

static int run_cmd_capture(const char *const argv[], char **out_buf, size_t *out_len, size_t max_bytes) {
    int exit_code = -1;
    int rc = tr_proc_capture(argv, TR_TS_CMD_TIMEOUT_MS, max_bytes,
                             true, out_buf, out_len, &exit_code);
    return (rc == 0) ? exit_code : -1;
}

static void extract_ips(const tr_jv_t *ips_arr, char *ipv4, size_t v4_cap, char *ipv6, size_t v6_cap) {
    if (!tr_jv_is_arr(ips_arr)) return;
    size_t n = tr_jv_len(ips_arr);
    for (size_t i = 0; i < n; ++i) {
        const char *ip = tr_jv_str(tr_jv_at(ips_arr, i), NULL);
        if (!ip) continue;
        if (strchr(ip, ':') == NULL) {
            if (ipv4 && !ipv4[0]) snprintf(ipv4, v4_cap, "%s", ip);
        } else {
            if (ipv6 && !ipv6[0]) snprintf(ipv6, v6_cap, "%s", ip);
        }
    }
}

int tr_tailscale_query(tr_ts_status_t *out, uint16_t https_port) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (https_port == 0) https_port = TR_TS_DEFAULT_HTTPS_PORT;

    const char *argv[] = { "tailscale", "status", "--json", NULL };
    char *raw = NULL;
    size_t raw_len = 0;
    int rc = run_cmd_capture(argv, &raw, &raw_len, 2 * 1024 * 1024);
    if (rc != 0 || !raw || raw_len == 0) {
        snprintf(out->error, sizeof(out->error),
                 rc == 127 ? "tailscale CLI not found" : "tailscale is not running");
        free(raw);
        return -1;
    }

    out->available = true;
    tr_jv_t *root = tr_json_parse(raw, raw_len);
    free(raw);
    if (!tr_jv_is_obj(root)) {
        snprintf(out->error, sizeof(out->error), "Invalid tailscale status JSON");
        tr_json_free(root);
        return -1;
    }

    const char *state = tr_jv_str(tr_jv_get(root, "BackendState"), "");
    snprintf(out->backend_state, sizeof(out->backend_state), "%s", state);
    out->running = (strcmp(state, "Running") == 0);

    const tr_jv_t *self = tr_jv_get(root, "Self");
    if (tr_jv_is_obj(self)) {
        snprintf(out->hostname, sizeof(out->hostname), "%s",
                 tr_jv_str(tr_jv_get(self, "HostName"), ""));
        snprintf(out->dns, sizeof(out->dns), "%s",
                 tr_jv_str(tr_jv_get(self, "DNSName"), ""));
        strip_trailing_dot(out->dns);
        extract_ips(tr_jv_get(self, "TailscaleIPs"),
                    out->ipv4, sizeof(out->ipv4),
                    out->ipv6, sizeof(out->ipv6));
        if (out->dns[0]) {
            if (https_port == 443) {
                snprintf(out->authority, sizeof(out->authority), "%s", out->dns);
            } else {
                snprintf(out->authority, sizeof(out->authority), "%s:%u", out->dns, (unsigned)https_port);
            }
            snprintf(out->url, sizeof(out->url), "https://%s", out->authority);
        }
    }

    /* RemoteX: resolve the owning user's login (Self.UserID -> User[id].LoginName). */
    if (tr_jv_is_obj(self)) {
        const tr_jv_t *uid_v = tr_jv_get(self, "UserID");
        const tr_jv_t *users = tr_jv_get(root, "User");
        if (tr_jv_is_num(uid_v) && tr_jv_is_obj(users)) {
            char uid_key[32];
            snprintf(uid_key, sizeof(uid_key), "%lld", (long long)tr_jv_i64(uid_v, 0));
            const tr_jv_t *u = tr_jv_get(users, uid_key);
            if (tr_jv_is_obj(u)) {
                snprintf(out->owner_login, sizeof(out->owner_login), "%s",
                         tr_jv_str(tr_jv_get(u, "LoginName"), ""));
            }
        }
    }

    const tr_jv_t *peers = tr_jv_get(root, "Peer");
    if (tr_jv_is_obj(peers)) {
        for (size_t i = 0; i < peers->u.obj.count && out->peer_count < TR_TS_MAX_PEERS; ++i) {
            const tr_jv_t *p = peers->u.obj.pairs[i].val;
            if (!tr_jv_is_obj(p)) continue;
            tr_ts_peer_t *dst = &out->peers[out->peer_count];
            memset(dst, 0, sizeof(*dst));
            snprintf(dst->id, sizeof(dst->id), "%s",
                     tr_jv_str(tr_jv_get(p, "ID"), peers->u.obj.pairs[i].key));
            snprintf(dst->hostname, sizeof(dst->hostname), "%s",
                     tr_jv_str(tr_jv_get(p, "HostName"), ""));
            snprintf(dst->dns, sizeof(dst->dns), "%s",
                     tr_jv_str(tr_jv_get(p, "DNSName"), ""));
            strip_trailing_dot(dst->dns);
            snprintf(dst->os, sizeof(dst->os), "%s",
                     tr_jv_str(tr_jv_get(p, "OS"), ""));
            extract_ips(tr_jv_get(p, "TailscaleIPs"),
                        dst->ipv4, sizeof(dst->ipv4),
                        dst->ipv6, sizeof(dst->ipv6));
            snprintf(dst->cur_addr, sizeof(dst->cur_addr), "%s",
                     tr_jv_str(tr_jv_get(p, "CurAddr"), ""));
            snprintf(dst->relay, sizeof(dst->relay), "%s",
                     tr_jv_str(tr_jv_get(p, "Relay"), ""));
            snprintf(dst->last_seen, sizeof(dst->last_seen), "%s",
                     tr_jv_str(tr_jv_get(p, "LastSeen"), ""));
            dst->last_seen_epoch = tr_parse_rfc3339_utc(dst->last_seen);
            dst->online = tr_jv_bool(tr_jv_get(p, "Online"), false);
            out->peer_count++;
        }
    }

    tr_json_free(root);
    if (!out->running) {
        snprintf(out->error, sizeof(out->error), "Tailscale state: %s",
                 out->backend_state[0] ? out->backend_state : "stopped");
        return -1;
    }
    return 0;
}

static int64_t serve_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void serve_drain(int fd, char *buf, size_t cap, size_t *len) {
    for (;;) {
        char tmp[512];
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n <= 0) return;
        if (!buf || cap == 0) continue;
        for (ssize_t k = 0; k < n; ++k) {
            if (*len + 1 >= cap) { /* keep the newest output */
                memmove(buf, buf + cap / 2, *len - cap / 2);
                *len -= cap / 2;
            }
            buf[(*len)++] = tmp[k];
        }
        buf[*len] = '\0';
    }
}

/* Last non-empty line of the CLI's output, for error messages. */
static void serve_last_line(const char *buf, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    const char *end = buf + strlen(buf);
    while (end > buf && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) end--;
    const char *start = end;
    while (start > buf && start[-1] != '\n') start--;
    snprintf(out, cap, "%.*s", (int)(end - start), start);
}

int tr_tailscale_serve_spawn(uint16_t local_port, uint16_t https_port, tr_ts_serve_proc_t *out,
                             char *err_out, size_t err_cap) {
    if (!out) return -1;
    out->pid = 0;
    out->out_fd = -1;
    if (err_out && err_cap) err_out[0] = '\0';
    if (https_port == 0) https_port = TR_TS_DEFAULT_HTTPS_PORT;

    char https_arg[32];
    char target_arg[64];
    snprintf(https_arg, sizeof(https_arg), "--https=%u", (unsigned)https_port);
    snprintf(target_arg, sizeof(target_arg), "http://127.0.0.1:%u", (unsigned)local_port);

    /* A background mapping left on this port by an older version blocks a foreground one. */
    (void)tr_tailscale_serve_stop(https_port);

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "pipe: %s", strerror(errno));
        return -1;
    }
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        if (err_out && err_cap) snprintf(err_out, err_cap, "fork: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        /* If the host dies, take the mapping down with it. */
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) _exit(127);
        int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        const char *argv[] = { "tailscale", "serve", https_arg, target_arg, NULL };
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(fds[1]);
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);

    char buf[2048];
    size_t len = 0;
    buf[0] = '\0';
    bool ok = false;
    bool exited = false;
    int64_t deadline = serve_now_ms() + 10000;
    while (serve_now_ms() < deadline) {
        struct pollfd pfd = { .fd = fds[0], .events = POLLIN, .revents = 0 };
        (void)poll(&pfd, 1, 100);
        serve_drain(fds[0], buf, sizeof(buf), &len);
        if (strstr(buf, "Press Ctrl+C") || strstr(buf, "Available within")) {
            ok = true;
            break;
        }
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) {
            serve_drain(fds[0], buf, sizeof(buf), &len);
            exited = true;
            break;
        }
    }
    if (!ok) {
        if (!exited) {
            kill(pid, SIGTERM);
            for (int i = 0; i < 100 && waitpid(pid, NULL, WNOHANG) == 0; ++i) {
                struct timespec ts = { 0, 20 * 1000000L };
                nanosleep(&ts, NULL);
            }
            kill(pid, SIGKILL);
            (void)waitpid(pid, NULL, 0);
        }
        close(fds[0]);
        if (err_out && err_cap) {
            char last[200];
            serve_last_line(buf, last, sizeof(last));
            snprintf(err_out, err_cap, "%s", last[0] ? last : "tailscale serve did not start");
        }
        return -1;
    }
    out->pid = pid;
    out->out_fd = fds[0];
    return 0;
}

bool tr_tailscale_serve_alive(tr_ts_serve_proc_t *p) {
    if (!p || p->pid <= 0) return false;
    /* Keep reading its output so the CLI never blocks on a full pipe. */
    if (p->out_fd >= 0) serve_drain(p->out_fd, NULL, 0, NULL);
    if (waitpid(p->pid, NULL, WNOHANG) == p->pid) {
        p->pid = 0;
        if (p->out_fd >= 0) close(p->out_fd);
        p->out_fd = -1;
        return false;
    }
    return true;
}

void tr_tailscale_serve_kill(tr_ts_serve_proc_t *p) {
    if (!p) return;
    if (p->pid > 0) {
        /* SIGTERM lets the CLI remove its mapping; tailscaled drops it on SIGKILL too. */
        kill(p->pid, SIGTERM);
        bool gone = false;
        for (int i = 0; i < 150; ++i) {
            if (waitpid(p->pid, NULL, WNOHANG) == p->pid) {
                gone = true;
                break;
            }
            struct timespec ts = { 0, 20 * 1000000L };
            nanosleep(&ts, NULL);
        }
        if (!gone) {
            kill(p->pid, SIGKILL);
            (void)waitpid(p->pid, NULL, 0);
        }
    }
    p->pid = 0;
    if (p->out_fd >= 0) close(p->out_fd);
    p->out_fd = -1;
}

int tr_tailscale_serve_stop(uint16_t https_port) {
    if (https_port == 0) https_port = TR_TS_DEFAULT_HTTPS_PORT;
    char https_arg[32];
    snprintf(https_arg, sizeof(https_arg), "--https=%u", (unsigned)https_port);
    const char *argv[] = { "tailscale", "serve", https_arg, "off", NULL };
    int rc = run_cmd_capture(argv, NULL, NULL, 4096);
    return rc == 0 ? 0 : -1;
}

bool tr_tailscale_peer_network_path(const tr_ts_status_t *st, const char *peer_ip,
                                    char *out, size_t out_cap) {
    if (!st || !peer_ip || !peer_ip[0] || !out || out_cap == 0) return false;
    for (size_t i = 0; i < st->peer_count; ++i) {
        const tr_ts_peer_t *p = &st->peers[i];
        if ((p->ipv4[0] && strcmp(p->ipv4, peer_ip) == 0) ||
            (p->ipv6[0] && strcmp(p->ipv6, peer_ip) == 0)) {
            if (p->cur_addr[0]) {
                snprintf(out, out_cap, "direct");
                return true;
            }
            if (p->relay[0]) {
                snprintf(out, out_cap, "relay:%s", p->relay);
                return true;
            }
            return false;
        }
    }
    return false;
}

size_t tr_tailscale_local_ipv4s(char out[][64], size_t max_out) {
    if (!out || max_out == 0) return 0;
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) return 0;

    size_t count = 0;
    for (struct ifaddrs *ifa = ifaddr; ifa && count < max_out; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        char ip[64];
        if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) continue;
        bool dup = false;
        for (size_t j = 0; j < count; ++j) {
            if (strcmp(out[j], ip) == 0) { dup = true; break; }
        }
        if (!dup) {
            snprintf(out[count++], 64, "%s", ip);
        }
    }
    freeifaddrs(ifaddr);
    return count;
}
