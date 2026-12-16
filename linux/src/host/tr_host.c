#include "tr_host_internal.h"
#include "x11/tr_clipboard_bridge.h"
#include "tr_settings.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/random.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TR_SESSION_CONNECT_TIMEOUT_MS 30000ULL
#define TR_SESSION_REAP_DISCONN_MS    5000ULL
#define TR_IDLE_VDISP_CLEANUP_MS      3000ULL

static const char *detect_device_type(void) {
    DIR *dir = opendir("/sys/class/power_supply");
    if (!dir) return "desktop";
    const char *result = "desktop";
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (strncmp(ent->d_name, "BAT", 3) == 0) {
            result = "laptop";
            break;
        }
        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/type", ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(path)) continue;
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char buf[32] = {0};
        bool is_battery = fgets(buf, sizeof(buf), f) && strncmp(buf, "Battery", 7) == 0;
        fclose(f);
        if (!is_battery) continue;
        n = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/scope", ent->d_name);
        if (n > 0 && (size_t)n < sizeof(path)) {
            FILE *sf = fopen(path, "r");
            if (sf) {
                char scope[32] = {0};
                bool is_device = fgets(scope, sizeof(scope), sf) && strncmp(scope, "Device", 6) == 0;
                fclose(sf);
                if (is_device) continue;
            }
        }
        result = "laptop";
        break;
    }
    closedir(dir);
    return result;
}

uint64_t tr_host_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

void tr_host_generate_random_hex(char *out, size_t nbytes) {
    uint8_t raw[32];
    if (nbytes > sizeof(raw)) nbytes = sizeof(raw);
    /* RemoteX: kernel CSPRNG only (getrandom blocks until it is seeded); never fall
     * back to a predictable generator for access tokens. */
    size_t got = 0;
    while (got < nbytes) {
        ssize_t r = getrandom(raw + got, nbytes - got, 0);
        if (r > 0 && (size_t)r <= nbytes - got) {
            got += (size_t)r;
        } else if (r < 0 && errno != EINTR) {
            fprintf(stderr, "RemoteX: no secure randomness available, refusing to create a token\n");
            abort();
        }
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        out[i * 2]     = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 0xF];
    }
    out[nbytes * 2] = '\0';
}

void tr_host_refresh_idle_inhibit_locked(tr_host_t *host) {
    if (!host) return;
    bool any_connected = false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i] && atomic_load(&host->sessions[i]->connected)) {
            any_connected = true;
            break;
        }
    }
    if (host->input) {
        tr_input_set_idle_inhibit(host->input, any_connected);
    }
    tr_sleep_inhibit_set(&host->sleep_inhibit, any_connected);
}

bool tr_host_detach_session_locked(tr_host_t *host, tr_session_t *s) {
    if (!host || !s) return false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i] == s) {
            host->sessions[i] = NULL;
            atomic_store(&s->tearing_down, true);
            atomic_store(&s->connected, false);
            return true;
        }
    }
    return false;
}

void tr_host_wake_reaper(tr_host_t *host) {
    if (!host) return;
    pthread_mutex_lock(&host->reaper_mu);
    pthread_cond_signal(&host->reaper_cv);
    pthread_mutex_unlock(&host->reaper_mu);
}

bool tr_host_update_idle_state_locked(tr_host_t *host) {
    if (!host) return false;
    bool any_active = (host->pending_offers > 0);
    for (int i = 0; !any_active && i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            any_active = true;
        }
    }
    if (any_active) {
        host->idle_since_ms = 0;
        return false;
    }
    if (host->dynamic_headless && host->headless_name[0] != '\0') {
        uint64_t now = tr_host_now_ms();
        if (host->vdisp_lease_until_ms > now) {
            host->idle_since_ms = 0;
            return true;
        }
        if (host->idle_since_ms == 0) {
            host->idle_since_ms = now;
            return true;
        }
    } else {
        host->idle_since_ms = 0;
        host->vdisp_lease_until_ms = 0;
    }
    return false;
}

void tr_host_reap_stale_sessions(tr_host_t *host) {
    if (!host) return;
    uint64_t now = tr_host_now_ms();
    tr_session_t *dead[TR_MAX_SESSIONS];
    int dead_count = 0;
    bool need_wake = false;

    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (!s || atomic_load(&s->connected)) continue;
        uint64_t disc = atomic_load(&s->disconnected_ms);
        bool expired = false;
        if (disc > 0) {
            expired = (now >= disc && (now - disc) >= TR_SESSION_REAP_DISCONN_MS);
        } else {
            expired = (now >= s->created_ms && (now - s->created_ms) >= TR_SESSION_CONNECT_TIMEOUT_MS);
        }
        if (expired) {
            host->sessions[i] = NULL;
            atomic_store(&s->tearing_down, true);
            atomic_store(&s->connected, false);
            dead[dead_count++] = s;
        }
    }
    if (dead_count > 0) {
        tr_host_refresh_idle_inhibit_locked(host);
        need_wake = tr_host_update_idle_state_locked(host);
    }
    pthread_mutex_unlock(&host->mu);

    for (int i = 0; i < dead_count; ++i) {
        tr_host_teardown_session_resources(dead[i]);
    }
    if (need_wake) {
        tr_host_wake_reaper(host);
    }
}

/*
 * RemoteX: `tailscale serve` runs as our child. If it exits (tailscaled restarted, CLI
 * killed), its mapping is gone: report it and let the reaper start a new one.
 */
static bool serve_child_died(tr_host_t *host) {
    bool died = false;
    pthread_mutex_lock(&host->mu);
    if (host->serve_started && !host->stopping && !tr_tailscale_serve_alive(&host->serve_proc)) {
        uint16_t bound_port = host->http ? tailhttp_port(host->http) : host->cfg.port;
        host->serve_started = false;
        snprintf(host->ts.error, sizeof(host->ts.error), "tailscale serve stopped; restarting it");
        snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
        died = true;
    }
    pthread_mutex_unlock(&host->mu);
    return died;
}

static bool refresh_tailscale_state(tr_host_t *host, bool force_query) {
    if (!host || host->cfg.direct_mode) return false;

    pthread_mutex_lock(&host->mu);
    bool stopping = host->stopping;
    bool serve_started = host->serve_started;
    bool no_serve = host->cfg.no_serve;
    uint16_t bound_port = host->http ? tailhttp_port(host->http) : host->cfg.port;
    uint16_t https_port = host->cfg.https_port;
    bool was_ready = host->ts.running && host->ts.url[0] != '\0' &&
                     (no_serve || serve_started) && host->ts.error[0] == '\0';
    pthread_mutex_unlock(&host->mu);

    if (stopping) return false;
    if (was_ready && !force_query) return false;

    tr_ts_status_t fresh;
    tr_tailscale_query(&fresh, https_port);
    if (fresh.running && fresh.url[0] == '\0' && fresh.error[0] == '\0') {
        snprintf(fresh.error, sizeof(fresh.error), "Tailscale MagicDNS URL unavailable");
    }

    pthread_mutex_lock(&host->mu);
    stopping = host->stopping;
    serve_started = host->serve_started;
    pthread_mutex_unlock(&host->mu);
    if (stopping) return false;

    if (fresh.running && fresh.url[0] != '\0') {
        if (!no_serve && !serve_started) {
            char serr[256] = {0};
            tr_ts_serve_proc_t proc;
            int serve_rc = tr_tailscale_serve_spawn(bound_port, https_port, &proc, serr, sizeof(serr));

            pthread_mutex_lock(&host->mu);
            if (host->stopping) {
                pthread_mutex_unlock(&host->mu);
                if (serve_rc == 0) {
                    tr_tailscale_serve_kill(&proc);
                }
                return false;
            }
            host->ts = fresh;
            if (fresh.hostname[0]) {
                snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
            }
            if (serve_rc == 0) {
                host->serve_proc = proc;
                host->serve_started = true;
                host->serve_owned = true;
                snprintf(host->url, sizeof(host->url), "%s", fresh.url);
                pthread_mutex_unlock(&host->mu);
                if (!was_ready) {
                    char note[384];
                    snprintf(note, sizeof(note), "Listening at %s", fresh.url);
                    tr_omarchy_notify("RemoteX ready", note);
                }
                return false;
            }
            snprintf(host->ts.error, sizeof(host->ts.error), "%s",
                     serr[0] ? serr : "tailscale serve failed");
            host->serve_started = false;
            snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
            pthread_mutex_unlock(&host->mu);
            return true;
        }

        pthread_mutex_lock(&host->mu);
        if (!host->stopping) {
            host->ts = fresh;
            snprintf(host->url, sizeof(host->url), "%s", fresh.url);
            if (fresh.hostname[0]) {
                snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
            }
        }
        pthread_mutex_unlock(&host->mu);
        return false;
    }

    /*
     * RemoteX: our `tailscale serve` child keeps running, and keeps its port, while Tailscale
     * is off, so a new one couldn't start once Tailscale is back on: stop it here. When only
     * the status check failed, the child and its mapping are fine, so leave them alone.
     */
    bool switched_off = fresh.backend_state[0] != '\0' && !fresh.running;
    tr_ts_serve_proc_t old = { .pid = 0, .out_fd = -1 };

    pthread_mutex_lock(&host->mu);
    if (!host->stopping) {
        host->ts = fresh;
        if (switched_off) {
            old = host->serve_proc;
            host->serve_proc = (tr_ts_serve_proc_t){ .pid = 0, .out_fd = -1 };
            host->serve_started = false;
            host->serve_owned = false;
        }
        snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
        if (fresh.hostname[0]) {
            snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
        }
    }
    pthread_mutex_unlock(&host->mu);
    tr_tailscale_serve_kill(&old); /* can take seconds, so not while holding the lock */
    return true;
}

static void cleanup_idle_virtual_display(tr_host_t *host) {
    if (!host) return;
    char vdisp[64] = {0};
    uint64_t now = tr_host_now_ms();

    pthread_mutex_lock(&host->vdisp_mu);
    pthread_mutex_lock(&host->mu);
    bool any_active = (host->pending_offers > 0);
    for (int i = 0; !any_active && i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            any_active = true;
        }
    }
    if (any_active) {
        host->idle_since_ms = 0;
    } else if (host->dynamic_headless && host->headless_name[0] != '\0') {
        if (host->vdisp_lease_until_ms > now) {
            host->idle_since_ms = 0;
        } else if (host->idle_since_ms == 0) {
            host->idle_since_ms = now;
        } else if (now >= host->idle_since_ms &&
                   (now - host->idle_since_ms) >= TR_IDLE_VDISP_CLEANUP_MS) {
            snprintf(vdisp, sizeof(vdisp), "%s", host->headless_name);
            host->headless_name[0] = '\0';
            host->dynamic_headless = false;
            host->idle_since_ms = 0;
            host->vdisp_lease_until_ms = 0;
        }
    } else {
        host->idle_since_ms = 0;
        host->vdisp_lease_until_ms = 0;
    }
    pthread_mutex_unlock(&host->mu);

    if (vdisp[0]) {
        tr_capture_remove_headless(vdisp);
    }
    pthread_mutex_unlock(&host->vdisp_mu);
}

static void *reaper_thread_main(void *arg) {
    tr_host_t *host = (tr_host_t *)arg;
    uint64_t last_ts_check_ms = tr_host_now_ms();
    bool ts_needs_recovery = false;

    pthread_mutex_lock(&host->mu);
    if (!host->cfg.direct_mode) {
        ts_needs_recovery = !host->ts.running || !host->ts.url[0] ||
                            (!host->cfg.no_serve && !host->serve_started) ||
                            host->ts.error[0] != '\0';
    }
    pthread_mutex_unlock(&host->mu);

    pthread_mutex_lock(&host->reaper_mu);
    while (!host->reaper_stop) {
        pthread_mutex_unlock(&host->reaper_mu);
        pthread_mutex_lock(&host->mu);
        bool idle_pending = host->dynamic_headless && host->headless_name[0] != '\0' &&
                            (host->idle_since_ms > 0 || host->vdisp_lease_until_ms > 0);
        pthread_mutex_unlock(&host->mu);
        pthread_mutex_lock(&host->reaper_mu);
        if (host->reaper_stop) break;

        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += idle_pending ? 1 : (ts_needs_recovery ? 4 : 5);
        pthread_cond_timedwait(&host->reaper_cv, &host->reaper_mu, &ts);
        if (host->reaper_stop) break;
        pthread_mutex_unlock(&host->reaper_mu);

        tr_host_reap_stale_sessions(host);
        cleanup_idle_virtual_display(host);
        tr_host_check_displays(host);
        if (serve_child_died(host)) ts_needs_recovery = true;
        uint64_t now = tr_host_now_ms();
        bool periodic_check = (now >= last_ts_check_ms && (now - last_ts_check_ms) >= 30000ULL);
        if (ts_needs_recovery || periodic_check) {
            last_ts_check_ms = now;
            ts_needs_recovery = refresh_tailscale_state(host, periodic_check);
        }

        pthread_mutex_lock(&host->reaper_mu);
    }
    pthread_mutex_unlock(&host->reaper_mu);
    return NULL;
}

tr_host_t *tr_host_create(const tr_host_config_t *cfg) {
    if (!cfg) return NULL;
    tr_host_t *host = (tr_host_t *)calloc(1, sizeof(*host));
    if (!host) return NULL;
    host->serve_proc.out_fd = -1;

    host->cfg = *cfg;
    if (host->cfg.https_port == 0) host->cfg.https_port = TR_TS_DEFAULT_HTTPS_PORT;
    if (host->cfg.port == 0) host->cfg.port = 7442;

    if (cfg->web_dir && cfg->web_dir[0]) {
        snprintf(host->web_dir, sizeof(host->web_dir), "%s", cfg->web_dir);
    } else {
        snprintf(host->web_dir, sizeof(host->web_dir), "web");
    }

    if (gethostname(host->hostname, sizeof(host->hostname) - 1) != 0 || !host->hostname[0]) {
        snprintf(host->hostname, sizeof(host->hostname), "linux-host");
    }
    host->device_type = detect_device_type();

    host->direct_port = TR_DIRECT_DEFAULT_PORT;
    if (!cfg->direct_mode) {
        tr_direct_settings_t ds;
        tr_settings_load_direct(&ds);
        host->direct_want_enabled = ds.enabled;
        if (tr_settings_is_valid_direct_port((int)ds.port, cfg->port)) {
            host->direct_port = ds.port;
        }
        if (ds.token[0]) {
            snprintf(host->direct_token, sizeof(host->direct_token), "%s", ds.token);
        }
    }
    if (cfg->direct_token && cfg->direct_token[0]) {
        snprintf(host->direct_token, sizeof(host->direct_token), "%s", cfg->direct_token);
    } else if (!host->direct_token[0]) {
        tr_host_generate_random_hex(host->direct_token, 16);
    }

    pthread_mutex_init(&host->mu, NULL);
    pthread_mutex_init(&host->direct_ctrl_mu, NULL);
    pthread_mutex_init(&host->vdisp_mu, NULL);
    pthread_mutex_init(&host->reaper_mu, NULL);
    pthread_condattr_t cv_attr;
    pthread_condattr_init(&cv_attr);
    pthread_condattr_setclock(&cv_attr, CLOCK_MONOTONIC);
    pthread_cond_init(&host->reaper_cv, &cv_attr);
    pthread_condattr_destroy(&cv_attr);
    tr_sleep_inhibit_init(&host->sleep_inhibit);
    host->transfer = tr_transfer_create();
    host->input = tr_input_create();
    tr_omarchy_read_theme(&host->omarchy);
    return host;
}

/* RemoteX: tell connected viewers that the desktop clipboard changed, in the same
 * message format the Windows and macOS hosts use. The viewer writes it to the phone
 * clipboard only while the viewer page has focus. */
#define TR_CLIP_INLINE_MAX (64u * 1024u)
#define TR_CLIP_TEXT_MAX   (2u * 1024u * 1024u)

static bool clip_mime_is_text(const char *mime) {
    return strcmp(mime, "UTF8_STRING") == 0 || strcmp(mime, "STRING") == 0 ||
           strcmp(mime, "TEXT") == 0 || strncmp(mime, "text/plain", 10) == 0;
}

static void on_desktop_clipboard_changed(void *userdata) {
    tr_host_t *host = (tr_host_t *)userdata;
    bool any = false;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS && !any; ++i) {
        tr_session_t *s = host->sessions[i];
        any = s && s->rtc && atomic_load(&s->connected);
    }
    pthread_mutex_unlock(&host->mu);
    if (!any) return; /* nobody to tell: never read the clipboard */

    char mime[128] = {0};
    uint8_t *data = NULL;
    size_t len = 0;
    if (tr_clipboard_read(mime, sizeof(mime), &data, &len) != 0 || !data || len == 0) {
        free(data);
        return;
    }
    tr_jb_t jb;
    tr_jb_init(&jb, len + 64);
    tr_jb_obj_begin(&jb);
    if (!clip_mime_is_text(mime)) {
        tr_jb_kv_str(&jb, "type", "clipboard-rich");
    } else if (len <= TR_CLIP_INLINE_MAX && memchr(data, '\0', len) == NULL) {
        tr_jb_kv_str(&jb, "type", "clipboard-text");
        tr_jb_key(&jb, "text");
        tr_jb_strn(&jb, (const char *)data, len);
    } else if (len <= TR_CLIP_TEXT_MAX) {
        tr_jb_kv_str(&jb, "type", "clipboard-text");
        tr_jb_key(&jb, "fetch");
        tr_jb_bool(&jb, true);
    } else {
        tr_jb_free(&jb);
        free(data);
        return;
    }
    tr_jb_obj_end(&jb);
    free(data);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    if (!json) return;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (s && s->rtc && atomic_load(&s->connected)) tailrtc_send_datachannel(s->rtc, json, jlen);
    }
    pthread_mutex_unlock(&host->mu);
    free(json);
}

int tr_host_start(tr_host_t *host) {
    if (!host) return -1;

    pthread_mutex_lock(&host->mu);
    host->stopping = false;
    pthread_mutex_unlock(&host->mu);

    if (host->cfg.headless) {
        tr_display_t d[4];
        if (tr_capture_list_displays(d, 4) <= 0) {
            tr_capture_ensure_headless(1920, 1080, 60, 1.0f,
                                       host->headless_name, sizeof(host->headless_name));
        }
    }

    tr_tailscale_query(&host->ts, host->cfg.https_port);
    if (host->ts.hostname[0]) {
        snprintf(host->hostname, sizeof(host->hostname), "%s", host->ts.hostname);
    }

    if (tr_host_start_http(host) != 0) return -1;

    uint16_t bound_port = tailhttp_port(host->http);
    if (host->cfg.direct_mode) {
        char ips[4][64];
        size_t n = tr_tailscale_local_ipv4s(ips, 4);
        snprintf(host->url, sizeof(host->url), "http://%s:%u/?token=%s",
                 n > 0 ? ips[0] : "127.0.0.1", (unsigned)bound_port, host->direct_token);
    } else if (host->ts.running && host->ts.url[0] && !host->cfg.no_serve) {
        char serr[256] = {0};
        if (tr_tailscale_serve_spawn(bound_port, host->cfg.https_port, &host->serve_proc,
                                     serr, sizeof(serr)) == 0) {
            host->serve_started = true;
            host->serve_owned = true;
            snprintf(host->url, sizeof(host->url), "%s", host->ts.url);
        } else {
            snprintf(host->ts.error, sizeof(host->ts.error), "%s", serr);
            snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
        }
    } else if (host->ts.running && host->ts.url[0]) {
        snprintf(host->url, sizeof(host->url), "%s", host->ts.url);
    } else {
        if (host->ts.running && !host->ts.url[0] && !host->ts.error[0]) {
            snprintf(host->ts.error, sizeof(host->ts.error), "Tailscale MagicDNS URL unavailable");
        }
        snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
    }

    if (!host->cfg.direct_mode && host->direct_want_enabled) {
        uint16_t dp = host->direct_port ? host->direct_port : TR_DIRECT_DEFAULT_PORT;
        tailhttp_server_t *srv = tr_host_start_direct_listener(host, dp);
        pthread_mutex_lock(&host->mu);
        if (srv) {
            host->direct_http = srv;
            host->direct_port = tailhttp_port(srv);
            host->direct_error[0] = '\0';
        } else {
            snprintf(host->direct_error, sizeof(host->direct_error),
                     "Failed to bind Direct Network port %u.", (unsigned)dp);
        }
        pthread_mutex_unlock(&host->mu);
    }

    host->reaper_stop = false;
    if (pthread_create(&host->reaper_thread, NULL, reaper_thread_main, host) == 0) {
        host->reaper_started = true;
    }
    if (!host->clip_watch) host->clip_watch = tr_clipboard_watch_start(on_desktop_clipboard_changed, host);
    tr_clipboard_bridge_start();

    char note[384];
    snprintf(note, sizeof(note), "Listening at %s", host->url);
    tr_omarchy_notify("RemoteX ready", note);
    return 0;
}

void tr_host_stop(tr_host_t *host) {
    if (!host) return;
    pthread_mutex_lock(&host->mu);
    host->stopping = true;
    pthread_mutex_unlock(&host->mu);
    tr_clipboard_bridge_stop();
    tr_clipboard_watch_stop(host->clip_watch);
    host->clip_watch = NULL;
    if (host->reaper_started) {
        pthread_mutex_lock(&host->reaper_mu);
        host->reaper_stop = true;
        pthread_cond_broadcast(&host->reaper_cv);
        pthread_mutex_unlock(&host->reaper_mu);
        pthread_join(host->reaper_thread, NULL);
        host->reaper_started = false;
    }
    /* RemoteX: take the tailscale serve mapping down while we still hold the port. */
    if (host->serve_owned || host->serve_started) {
        tr_tailscale_serve_kill(&host->serve_proc);
        host->serve_started = false;
        host->serve_owned = false;
    }
    /* Stop main control server before direct_http */
    if (host->http) {
        tailhttp_stop(host->http);
        tailhttp_destroy(host->http);
        host->http = NULL;
    }
    if (host->direct_http) {
        tailhttp_stop(host->direct_http);
        tailhttp_destroy(host->direct_http);
        host->direct_http = NULL;
        host->direct_port = 0;
    }
    tr_session_t *to_close[TR_MAX_SESSIONS];
    int close_count = 0;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            tr_session_t *s = host->sessions[i];
            tr_host_detach_session_locked(host, s);
            to_close[close_count++] = s;
        }
    }
    tr_host_refresh_idle_inhibit_locked(host);
    pthread_mutex_unlock(&host->mu);

    for (int i = 0; i < close_count; ++i) {
        tr_host_teardown_session_resources(to_close[i]);
    }

    if (host->headless_name[0]) {
        tr_capture_remove_headless(host->headless_name);
        host->headless_name[0] = '\0';
    }
}

void tr_host_destroy(tr_host_t *host) {
    if (!host) return;
    tr_host_stop(host);
    if (host->input) tr_input_destroy(host->input);
    if (host->transfer) tr_transfer_destroy(host->transfer);
    pthread_cond_destroy(&host->reaper_cv);
    pthread_mutex_destroy(&host->reaper_mu);
    pthread_mutex_destroy(&host->vdisp_mu);
    pthread_mutex_destroy(&host->direct_ctrl_mu);
    pthread_mutex_destroy(&host->mu);
    free(host);
}

uint16_t tr_host_http_port(const tr_host_t *host) {
    return (host && host->http) ? tailhttp_port(host->http) : 0;
}

const char *tr_host_url(const tr_host_t *host) {
    return host ? host->url : "";
}

const char *tr_host_direct_token(const tr_host_t *host) {
    return host ? host->direct_token : "";
}
