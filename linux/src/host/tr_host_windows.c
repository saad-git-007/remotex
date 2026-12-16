/*
 * RemoteX: /api/windows. Lists the desktop's windows and puts them in quarters,
 * halves or full screen (tr_windows.h). It moves windows only; displays are
 * never changed.
 *
 *   GET  /api/windows[?display=ID]
 *     {"supported":true,"display":"DP-1","workArea":{x,y,width,height},
 *      "windows":[{"id","title","app","x","y","width","height","active",
 *                  "minimized","maximized","fullscreen","zone"}]}   topmost first
 *     {"supported":false,"reason":"..."} when windows can't be arranged here.
 *
 *   POST /api/windows/arrange
 *     {"display":"DP-1","placements":[{"id":N,"zone":"top-left"},
 *                                     {"id":M,"zone":"rect","x":..,"y":..,"width":..,"height":..}]}
 *     1 to 4 placements; the first ends up on top and focused. Answers like GET,
 *     plus "results":[{"id","status","exact","fits","before":{..,"maximized"},"after":{..}}]:
 *     "exact" when it landed on its zone, "fits" when it's at least inside it (a
 *     terminal a few pixels short), and "before" is what undoing needs.
 */

#include "tr_host_internal.h"
#include "tr_windows.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WINDOWS_BODY_MAX 8192
#define RECT_COORD_MAX 16384
#define RECT_SIZE_MIN 50

static void write_rect_fields(tr_jb_t *jb, tr_wrect_t r) {
    tr_jb_kv_int(jb, "x", r.x);
    tr_jb_kv_int(jb, "y", r.y);
    tr_jb_kv_int(jb, "width", r.w);
    tr_jb_kv_int(jb, "height", r.h);
}

static void write_list_fields(tr_jb_t *jb, const tr_window_list_t *list) {
    tr_jb_kv_bool(jb, "supported", true);
    tr_jb_kv_str(jb, "display", list->display);
    tr_jb_kv_obj_begin(jb, "workArea");
    write_rect_fields(jb, list->work);
    tr_jb_obj_end(jb);
    tr_jb_kv_arr_begin(jb, "windows");
    for (int i = 0; i < list->count; ++i) {
        const tr_window_t *w = &list->windows[i];
        tr_jb_obj_begin(jb);
        tr_jb_kv_uint(jb, "id", w->id);
        tr_jb_kv_str(jb, "title", w->title);
        tr_jb_kv_str(jb, "app", w->app);
        write_rect_fields(jb, w->rect);
        tr_jb_kv_bool(jb, "active", w->active);
        tr_jb_kv_bool(jb, "minimized", w->minimized);
        tr_jb_kv_bool(jb, "maximized", w->maximized);
        tr_jb_kv_bool(jb, "fullscreen", w->fullscreen);
        const char *zone = tr_zone_name(w->zone);
        if (zone) tr_jb_kv_str(jb, "zone", zone);
        else tr_jb_kv_null(jb, "zone");
        tr_jb_obj_end(jb);
    }
    tr_jb_arr_end(jb);
}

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

static void send_unsupported(tailhttp_conn_t *conn, const char *reason) {
    tr_jb_t jb;
    tr_jb_init(&jb, 256);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_bool(&jb, "supported", false);
    tr_jb_kv_str(&jb, "reason", reason && reason[0] ? reason : "Windows can't be arranged here.");
    tr_jb_obj_end(&jb);
    send_jb(conn, &jb);
}

static void handle_list(tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char display[64] = {0};
    (void)tailhttp_query_param(req, "display", display, sizeof(display));
    tr_window_list_t *list = calloc(1, sizeof(*list));
    if (!list) {
        tailhttp_send_error(conn, 500, "Out of memory", NULL, false);
        return;
    }
    char err[160] = {0};
    tr_win_status_t rc = tr_windows_list(display, list, err, sizeof(err));
    if (rc != TR_WIN_OK) {
        free(list);
        send_unsupported(conn, err);
        return;
    }
    tr_jb_t jb;
    tr_jb_init(&jb, 4096);
    tr_jb_obj_begin(&jb);
    write_list_fields(&jb, list);
    tr_jb_obj_end(&jb);
    free(list);
    send_jb(conn, &jb);
}

static bool int_in(const tr_jv_t *v, int64_t lo, int64_t hi, int *out) {
    if (!tr_jv_is_int(v)) return false;
    int64_t n = tr_jv_i64(v, 0);
    if (n < lo || n > hi) return false;
    *out = (int)n;
    return true;
}

/* Reads the request into places; returns NULL or the reason it's refused. */
static const char *parse_arrange(const tr_jv_t *body, char *display, size_t display_cap,
                                 tr_window_place_t *places, int *count) {
    if (!tr_jv_is_obj(body)) return "Invalid JSON body";
    const tr_jv_t *jdisp = tr_jv_get(body, "display");
    if (jdisp) {
        if (!tr_jv_is_str(jdisp)) return "Invalid display";
        const char *d = tr_jv_str(jdisp, "");
        if (strlen(d) >= display_cap) return "Invalid display";
        snprintf(display, display_cap, "%s", d);
    }
    const tr_jv_t *jp = tr_jv_get(body, "placements");
    size_t n = tr_jv_is_arr(jp) ? tr_jv_len(jp) : 0;
    if (n < 1 || n > TR_WINDOWS_MAX_PLACE) return "Choose between 1 and 4 windows.";
    for (size_t i = 0; i < n; ++i) {
        const tr_jv_t *p = tr_jv_at(jp, i);
        if (!tr_jv_is_obj(p)) return "Invalid placement";
        int64_t id = tr_jv_is_int(tr_jv_get(p, "id")) ? tr_jv_i64(tr_jv_get(p, "id"), 0) : 0;
        if (id <= 0 || id > 0xFFFFFFFFll) return "Invalid window id";
        const tr_jv_t *jz = tr_jv_get(p, "zone");
        tr_zone_t zone = tr_jv_is_str(jz) ? tr_zone_parse(tr_jv_str(jz, "")) : TR_ZONE_INVALID;
        if (zone == TR_ZONE_INVALID) return "Invalid zone";
        tr_window_place_t *out = &places[i];
        memset(out, 0, sizeof(*out));
        out->id = (uint32_t)id;
        out->zone = zone;
        if (zone == TR_ZONE_RECT) {
            if (!int_in(tr_jv_get(p, "x"), -RECT_COORD_MAX, RECT_COORD_MAX, &out->rect.x) ||
                !int_in(tr_jv_get(p, "y"), -RECT_COORD_MAX, RECT_COORD_MAX, &out->rect.y) ||
                !int_in(tr_jv_get(p, "width"), RECT_SIZE_MIN, RECT_COORD_MAX, &out->rect.w) ||
                !int_in(tr_jv_get(p, "height"), RECT_SIZE_MIN, RECT_COORD_MAX, &out->rect.h)) {
                return "Invalid rectangle";
            }
        }
        for (size_t j = 0; j < i; ++j) {
            if (places[j].id == out->id) return "Each window can only be placed once.";
        }
    }
    *count = (int)n;
    return NULL;
}

static const char *status_name(tr_win_status_t s) {
    switch (s) {
    case TR_WIN_OK: return "ok";
    case TR_WIN_GONE: return "gone";
    case TR_WIN_UNSUPPORTED: return "unsupported";
    case TR_WIN_FAILED:
    default: return "failed";
    }
}

static void handle_arrange(tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    if (req->body_len > WINDOWS_BODY_MAX) {
        tailhttp_send_error(conn, 413, "Request too large", NULL, false);
        return;
    }
    tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
    char display[64] = {0};
    tr_window_place_t places[TR_WINDOWS_MAX_PLACE];
    int count = 0;
    const char *bad = parse_arrange(body, display, sizeof(display), places, &count);
    tr_json_free(body);
    if (bad) {
        tailhttp_send_error(conn, 400, bad, NULL, false);
        return;
    }

    tr_window_result_t results[TR_WINDOWS_MAX_PLACE];
    memset(results, 0, sizeof(results));
    char err[160] = {0};
    tr_win_status_t rc = tr_windows_place(display, places, count, results, err, sizeof(err));
    if (rc == TR_WIN_UNSUPPORTED) {
        tailhttp_send_error(conn, 422, err[0] ? err : "Windows can't be arranged here.", NULL, false);
        return;
    }
    if (rc == TR_WIN_GONE) {
        tailhttp_send_error(conn, 404, err[0] ? err : "That window has closed.", NULL, false);
        return;
    }
    if (rc != TR_WIN_OK) {
        tailhttp_send_error(conn, 500, err[0] ? err : "The window manager didn't move the window.",
                            NULL, false);
        return;
    }

    tr_window_list_t *list = calloc(1, sizeof(*list));
    if (!list) {
        tailhttp_send_error(conn, 500, "Out of memory", NULL, false);
        return;
    }
    char lerr[160] = {0};
    bool listed = tr_windows_list(display, list, lerr, sizeof(lerr)) == TR_WIN_OK;

    tr_jb_t jb;
    tr_jb_init(&jb, 4096);
    tr_jb_obj_begin(&jb);
    if (listed) write_list_fields(&jb, list);
    else tr_jb_kv_bool(&jb, "supported", true);
    tr_jb_kv_arr_begin(&jb, "results");
    for (int i = 0; i < count; ++i) {
        const tr_window_result_t *r = &results[i];
        tr_jb_obj_begin(&jb);
        tr_jb_kv_uint(&jb, "id", places[i].id);
        tr_jb_kv_str(&jb, "status", status_name(r->status));
        if (r->status == TR_WIN_OK) {
            tr_jb_kv_bool(&jb, "exact", r->exact);
            tr_jb_kv_bool(&jb, "fits", r->fits);
            tr_jb_kv_obj_begin(&jb, "before");
            write_rect_fields(&jb, r->before);
            tr_jb_kv_bool(&jb, "maximized", r->before_maximized);
            tr_jb_obj_end(&jb);
            tr_jb_kv_obj_begin(&jb, "after");
            write_rect_fields(&jb, r->after);
            tr_jb_obj_end(&jb);
        }
        tr_jb_obj_end(&jb);
    }
    tr_jb_arr_end(&jb);
    tr_jb_obj_end(&jb);
    free(list);
    send_jb(conn, &jb);
}

void tr_host_handle_windows(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    (void)host;
    if (strcmp(req->path, "/api/windows") == 0 && strcmp(req->method, "GET") == 0) {
        handle_list(conn, req);
        return;
    }
    if (strcmp(req->path, "/api/windows/arrange") == 0 && strcmp(req->method, "POST") == 0) {
        handle_arrange(conn, req);
        return;
    }
    tailhttp_send_error(conn, 405, "Method not allowed", NULL, false);
}
