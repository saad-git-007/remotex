/*
 * RemoteX: extra displays on the Xorg host (tr_vdisplay.h) and the apps that
 * can be opened on them.
 *
 *   POST   /api/displays            add a display (the main display's size)
 *   DELETE /api/displays/<id>       stop one; its apps close
 *   GET    /api/apps                apps that can be opened on an extra display
 *   POST   /api/displays/<id>/apps  {"app": "<id>"}: open one there
 *
 * The desktop's own display, its X server and its configuration are never
 * changed: each extra display is a separate X server of its own.
 */
#include "tr_host_internal.h"

#include "tr_apps.h"
#include "tr_vdisplay.h"
#include "x11/tr_clipboard_bridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void send_jb(tailhttp_conn_t *conn, tr_jb_t *jb) {
    size_t len = 0;
    char *json = tr_jb_take(jb, &len);
    if (!json) {
        tailhttp_send_error(conn, 500, "Out of memory", NULL, false);
        return;
    }
    tailhttp_send_json(conn, 200, json, len, NULL);
    free(json);
}

/* The desktop's own monitors, and the primary one's id and size. */
static int desktop_monitors(char *primary_id, size_t cap, int *w, int *h) {
    tr_display_t d[TR_MAX_DISPLAYS];
    int n = tr_capture_list_displays(d, TR_MAX_DISPLAYS);
    int count = 0;
    if (primary_id && cap) primary_id[0] = '\0';
    for (int i = 0; i < n; ++i) {
        if (d[i].headless || tr_grid_is_id(d[i].id)) continue;
        count++;
        if (primary_id && cap && (!primary_id[0] || d[i].primary)) {
            snprintf(primary_id, cap, "%s", d[i].id);
            if (w) *w = d[i].width;
            if (h) *h = d[i].height;
        }
    }
    return count;
}

/* How many extra displays this host may have: four displays in all. */
static int extra_allowed(int monitors) {
    int allowed = TR_GRID_MAX - (monitors > 0 ? monitors : 1);
    if (allowed > TR_VDISPLAY_MAX) allowed = TR_VDISPLAY_MAX;
    return allowed > 0 ? allowed : 0;
}

void tr_host_displays_changed_locked(tr_host_t *host, const char *removed_id) {
    tr_clipboard_bridge_refresh();
    char primary[64];
    desktop_monitors(primary, sizeof(primary), NULL, NULL);
    tr_grid_layout_t now;
    bool has_grid = tr_grid_layout_current(&now);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (!s || atomic_load(&s->tearing_down)) continue;
        const char *to = NULL;
        if (tr_grid_is_id(s->display_id)) {
            if (!has_grid) to = primary;
            else if (!tr_grid_layout_equal(&s->grid_layout, &now)) to = TR_GRID_ID;
        } else if (tr_vdisplay_is_id(s->display_id) &&
                   ((removed_id && strcmp(s->display_id, removed_id) == 0) || !tr_vdisplay_lookup(s->display_id, NULL))) {
            to = primary;
        }
        if (to && to[0]) {
            fprintf(stderr, "[displays] session %s: %s -> %s\n", s->id, s->display_id, to);
            tr_host_switch_display_locked(host, s, to);
            /* The viewer reads the new list and layout (web/session.js). */
            static const char msg[] = "display-configuration-changed";
            if (s->rtc && atomic_load(&s->connected)) tailrtc_send_datachannel(s->rtc, msg, sizeof(msg) - 1);
        }
    }
}

void tr_host_check_displays(tr_host_t *host) {
    if (!tr_vdisplay_backend()) return;
    pthread_mutex_lock(&host->vdisp_mu);   /* not while a display is being added or removed */
    pthread_mutex_lock(&host->mu);
    bool any = false;
    for (int i = 0; i < TR_MAX_SESSIONS && !any; ++i) {
        tr_session_t *s = host->sessions[i];
        any = s && (tr_grid_is_id(s->display_id) || tr_vdisplay_is_id(s->display_id));
    }
    if (any) tr_host_displays_changed_locked(host, NULL);
    pthread_mutex_unlock(&host->mu);
    pthread_mutex_unlock(&host->vdisp_mu);
}

static void send_display(tailhttp_conn_t *conn, const char *id) {
    tr_display_t d[TR_MAX_DISPLAYS];
    int n = tr_capture_list_displays(d, TR_MAX_DISPLAYS);
    for (int i = 0; i < n; ++i) {
        if (strcmp(d[i].id, id) != 0) continue;
        tr_jb_t jb;
        tr_jb_init(&jb, 512);
        tr_host_write_display_json(&jb, &d[i]);
        send_jb(conn, &jb);
        return;
    }
    tailhttp_send_json(conn, 200, "{}", 2, NULL);
}

static void create_display(tr_host_t *host, tailhttp_conn_t *conn) {
    if (!tr_vdisplay_supported()) {
        tailhttp_send_error(conn, 501, "Extra displays need Xvfb, openbox and dbus-daemon installed on this computer.",
                            "extra-displays-unavailable", false);
        return;
    }
    pthread_mutex_lock(&host->vdisp_mu);
    char primary[64];
    int w = 0, h = 0;
    int monitors = desktop_monitors(primary, sizeof(primary), &w, &h);
    int allowed = extra_allowed(monitors);
    if (tr_vdisplay_list(NULL, TR_VDISPLAY_MAX) >= allowed) {
        pthread_mutex_unlock(&host->vdisp_mu);
        tailhttp_send_error(conn, 409, "There are already 4 displays.", "too-many-displays", false);
        return;
    }
    /* The main display's size, so every tile of "All displays" is the same. */
    if (w < 1024 || h < 768) {
        w = TR_VDISPLAY_DEFAULT_W;
        h = TR_VDISPLAY_DEFAULT_H;
    }
    if (w > 3840) w = 3840;
    if (h > 2160) h = 2160;
    tr_vdisplay_t vd;
    char err[256] = "";
    int rc = tr_vdisplay_create(w & ~1, h & ~1, &vd, err, sizeof(err));
    if (rc == 0) {
        pthread_mutex_lock(&host->mu);
        tr_host_displays_changed_locked(host, NULL);
        pthread_mutex_unlock(&host->mu);
    }
    pthread_mutex_unlock(&host->vdisp_mu);
    if (rc != 0) {
        tailhttp_send_error(conn, 500, err[0] ? err : "Could not add a display.", "display-failed", false);
        return;
    }
    send_display(conn, vd.id);
}

static void remove_display(tr_host_t *host, tailhttp_conn_t *conn, const char *id) {
    pthread_mutex_lock(&host->vdisp_mu);
    if (!tr_vdisplay_lookup(id, NULL)) {
        pthread_mutex_unlock(&host->vdisp_mu);
        tailhttp_send_error(conn, 404, "That display isn't running.", NULL, false);
        return;
    }
    /* Whoever is watching it goes to the main display first. "All displays"
     * shows its tile grey until it has stopped, then loses the tile. */
    char primary[64];
    desktop_monitors(primary, sizeof(primary), NULL, NULL);
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (s && !atomic_load(&s->tearing_down) && strcmp(s->display_id, id) == 0) {
            tr_host_switch_display_locked(host, s, primary);
        }
    }
    pthread_mutex_unlock(&host->mu);
    char err[256] = "";
    int rc = tr_vdisplay_remove(id, err, sizeof(err));
    pthread_mutex_lock(&host->mu);
    tr_host_displays_changed_locked(host, id);
    pthread_mutex_unlock(&host->mu);
    pthread_mutex_unlock(&host->vdisp_mu);
    if (rc != 0) {
        tailhttp_send_error(conn, 500, err[0] ? err : "Could not stop that display.", NULL, false);
        return;
    }
    tailhttp_send_json(conn, 200, "{}", 2, NULL);
}

bool tr_host_handle_extra_displays(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    if (!tr_vdisplay_backend()) return false;
    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/displays") == 0) {
        create_display(host, conn);
        return true;
    }
    const char *rest = strncmp(req->path, "/api/displays/", 14) == 0 ? req->path + 14 : NULL;
    if (!rest) return false;
    char id[64];
    size_t len = strcspn(rest, "/");
    if (len == 0 || len >= sizeof(id)) return false;
    memcpy(id, rest, len);
    id[len] = '\0';
    const char *sub = rest + len;
    if (strcmp(req->method, "DELETE") == 0 && !sub[0]) {
        if (!tr_vdisplay_is_id(id)) {
            tailhttp_send_error(conn, 422, "Only extra displays can be removed.", NULL, false);
            return true;
        }
        remove_display(host, conn, id);
        return true;
    }
    if (strcmp(sub, "/apps") == 0) {
        tr_host_handle_apps(host, conn, req);
        return true;
    }
    if (strcmp(sub, "/mode") == 0 && (tr_vdisplay_is_id(id) || tr_grid_is_id(id))) {
        /* Extra displays keep the main display's size (so the grid lines up). */
        tailhttp_send_error(conn, 422, "This display's size can't be changed.", NULL, false);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ apps */

static void list_apps(tailhttp_conn_t *conn) {
    tr_app_t *apps = calloc(TR_APPS_MAX, sizeof(*apps));
    if (!apps) {
        tailhttp_send_error(conn, 500, "Out of memory", NULL, false);
        return;
    }
    int n = tr_apps_list(TR_APPS_DESKTOP, apps, TR_APPS_MAX);
    tr_jb_t jb;
    tr_jb_init(&jb, 16384);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_bool(&jb, "supported", tr_vdisplay_supported());
    tr_jb_kv_arr_begin(&jb, "apps");
    for (int i = 0; i < n; ++i) {
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "id", apps[i].id);
        tr_jb_kv_str(&jb, "name", apps[i].name);
        if (apps[i].comment[0]) tr_jb_kv_str(&jb, "comment", apps[i].comment);
        tr_jb_obj_end(&jb);
    }
    tr_jb_arr_end(&jb);
    tr_jb_obj_end(&jb);
    free(apps);
    send_jb(conn, &jb);
}

static void open_app(tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    const char *rest = req->path + 14;
    char id[64];
    size_t len = strcspn(rest, "/");
    if (len == 0 || len >= sizeof(id)) {
        tailhttp_send_error(conn, 404, "Not found", NULL, false);
        return;
    }
    memcpy(id, rest, len);
    id[len] = '\0';
    tr_vdisplay_t vd;
    if (!tr_vdisplay_is_id(id) || !tr_vdisplay_lookup(id, &vd)) {
        tailhttp_send_error(conn, 422, "Apps can be opened here on extra displays only.", NULL, false);
        return;
    }
    tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
    const char *app_id = tr_jv_str(tr_jv_get(body, "app"), "");
    tr_app_t app;
    if (!app_id[0] || strlen(app_id) >= sizeof(app.id) || !tr_apps_find(app_id, TR_APPS_DESKTOP, &app)) {
        tr_json_free(body);
        tailhttp_send_error(conn, 404, "That app isn't installed.", NULL, false);
        return;
    }
    tr_json_free(body);
    char buf[4096];
    char *argv[TR_APP_ARGV_MAX];
    const char *home = getenv("HOME");
    int argc = tr_app_launch_argv(&app, vd.slot, home ? home : "", buf, sizeof(buf), argv, TR_APP_ARGV_MAX);
    if (argc <= 0) {
        tailhttp_send_error(conn, 422, "That app can't be opened.", NULL, false);
        return;
    }
    char err[256] = "";
    int pid = tr_vdisplay_launch(id, argv, err, sizeof(err));
    if (pid <= 0) {
        tailhttp_send_error(conn, 500, err[0] ? err : "Could not open the app.", NULL, false);
        return;
    }
    fprintf(stderr, "[displays] opened %s on %s\n", app.id, vd.name);
    tr_jb_t jb;
    tr_jb_init(&jb, 128);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_bool(&jb, "opened", true);
    tr_jb_kv_str(&jb, "app", app.name);
    tr_jb_obj_end(&jb);
    send_jb(conn, &jb);
}

void tr_host_handle_apps(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    (void)host;
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/apps") == 0) {
        list_apps(conn);
        return;
    }
    if (strcmp(req->method, "POST") == 0 && strncmp(req->path, "/api/displays/", 14) == 0) {
        open_app(conn, req);
        return;
    }
    tailhttp_send_error(conn, 404, "Not found", NULL, false);
}
