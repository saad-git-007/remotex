#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * RemoteX: arrange windows on Xorg through the window manager (EWMH).
 *
 * Every call opens its own X connection and closes it when done, and calls are
 * serialized, so nothing here shares state with capture or input. Windows are
 * only asked to move: the window manager keeps the last word (minimum sizes,
 * terminals sizing in whole characters), and each move is checked afterwards.
 * Displays, resolutions and the X server's configuration are never touched.
 */

#include "tr_windows.h"
#include "tr_grid.h"
#include "x11/tr_x11.h"

#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

enum {
    A_SUPPORTED,
    A_SUPPORTING_WM_CHECK,
    A_CLIENT_LIST,
    A_CLIENT_LIST_STACKING,
    A_ACTIVE_WINDOW,
    A_CURRENT_DESKTOP,
    A_WM_DESKTOP,
    A_WM_WINDOW_TYPE,
    A_TYPE_NORMAL,
    A_WM_STATE,
    A_STATE_HIDDEN,
    A_STATE_MAX_V,
    A_STATE_MAX_H,
    A_STATE_FULLSCREEN,
    A_STATE_SKIP_TASKBAR,
    A_WM_NAME,
    A_UTF8_STRING,
    A_FRAME_EXTENTS,
    A_GTK_FRAME_EXTENTS,
    A_WORKAREA,
    A_MOVERESIZE_WINDOW,
    A_TIME_PROBE,
    A_COUNT
};

static const char *const k_atom_names[A_COUNT] = {
    "_NET_SUPPORTED",
    "_NET_SUPPORTING_WM_CHECK",
    "_NET_CLIENT_LIST",
    "_NET_CLIENT_LIST_STACKING",
    "_NET_ACTIVE_WINDOW",
    "_NET_CURRENT_DESKTOP",
    "_NET_WM_DESKTOP",
    "_NET_WM_WINDOW_TYPE",
    "_NET_WM_WINDOW_TYPE_NORMAL",
    "_NET_WM_STATE",
    "_NET_WM_STATE_HIDDEN",
    "_NET_WM_STATE_MAXIMIZED_VERT",
    "_NET_WM_STATE_MAXIMIZED_HORZ",
    "_NET_WM_STATE_FULLSCREEN",
    "_NET_WM_STATE_SKIP_TASKBAR",
    "_NET_WM_NAME",
    "UTF8_STRING",
    "_NET_FRAME_EXTENTS",
    "_GTK_FRAME_EXTENTS",
    "_NET_WORKAREA",
    "_NET_MOVERESIZE_WINDOW",
    "_REMOTEX_TIME_PROBE",
};

#define NET_WM_STATE_REMOVE 0
#define NET_WM_STATE_ADD 1
#define SOURCE_PAGER 2         /* EWMH source indication: a pager or taskbar, acting for the user */
#define POLL_MS 25
#define WAIT_MS 1500           /* longest wait for the window manager to act on one request */
#define EXACT_TOL 2

typedef struct {
    Display *dpy;
    Window root;
    Atom a[A_COUNT];
    bool can_moveresize;
} xw_t;

typedef struct {
    bool hidden;
    bool max_v;
    bool max_h;
    bool fullscreen;
    bool skip_taskbar;
} wstate_t;

static pthread_mutex_t g_windows_mu = PTHREAD_MUTEX_INITIALIZER;

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg);
}

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0) {
    }
}

/*
 * Reads a property of 32-bit items. Returns the item count with *out to XFree(),
 * or -1 when the property is absent or of another type (then *out is NULL).
 */
static int prop32(xw_t *x, Window w, Atom prop, Atom type, long max_items, unsigned long **out) {
    Atom actual = None;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;
    *out = NULL;
    if (XGetWindowProperty(x->dpy, w, prop, 0, max_items, False, type, &actual, &format,
                           &n, &after, &data) != Success) {
        return -1;
    }
    if (actual == None || format != 32 || (type != AnyPropertyType && actual != type)) {
        if (data) XFree(data);
        return -1;
    }
    *out = (unsigned long *)data;
    return (int)n;
}

static int prop32_copy(xw_t *x, Window w, Atom prop, Atom type, unsigned long *dst, int max) {
    unsigned long *v = NULL;
    int n = prop32(x, w, prop, type, max, &v);
    if (n < 0) return -1;
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) dst[i] = v[i];
    if (v) XFree(v);
    return n;
}

static int clamp_coord(unsigned long v) {
    /* CARDINAL values are unsigned 32-bit; screen coordinates fit in 16. */
    return v > 65535ul ? 65535 : (int)v;
}

static bool xw_open(xw_t *x, const char *display_id, char *err, size_t err_cap) {
    memset(x, 0, sizeof(*x));
    if (tr_grid_is_id(display_id)) {
        set_err(err, err_cap, "Pick one display to arrange its windows.");
        return false;
    }
    /* An extra display's own X server, or the desktop. */
    x->dpy = tr_x11_open_for(display_id);
    if (!x->dpy) {
        set_err(err, err_cap, tr_x11_display_configured() ? "That display isn't running." : "No X display to arrange windows on.");
        return false;
    }
    x->root = DefaultRootWindow(x->dpy);
    if (!XInternAtoms(x->dpy, (char **)k_atom_names, A_COUNT, False, x->a)) {
        set_err(err, err_cap, "The X server didn't answer.");
        tr_x11_close(x->dpy);
        x->dpy = NULL;
        return false;
    }

    unsigned long check = 0;
    if (prop32_copy(x, x->root, x->a[A_SUPPORTING_WM_CHECK], XA_WINDOW, &check, 1) != 1 || !check) {
        set_err(err, err_cap, "No window manager is running, so windows can't be arranged.");
        tr_x11_close(x->dpy);
        x->dpy = NULL;
        return false;
    }

    unsigned long *sup = NULL;
    int n = prop32(x, x->root, x->a[A_SUPPORTED], XA_ATOM, 4096, &sup);
    bool has_list = false, has_state = false;
    for (int i = 0; i < n; ++i) {
        if (sup[i] == x->a[A_CLIENT_LIST] || sup[i] == x->a[A_CLIENT_LIST_STACKING]) has_list = true;
        if (sup[i] == x->a[A_WM_STATE]) has_state = true;
        if (sup[i] == x->a[A_MOVERESIZE_WINDOW]) x->can_moveresize = true;
    }
    if (sup) XFree(sup);
    if (!has_list || !has_state) {
        set_err(err, err_cap, "This window manager can't have its windows arranged.");
        tr_x11_close(x->dpy);
        x->dpy = NULL;
        return false;
    }
    return true;
}

static void xw_close(xw_t *x) {
    if (x->dpy) tr_x11_close(x->dpy);
    x->dpy = NULL;
}

static void read_state(xw_t *x, Window w, wstate_t *st) {
    memset(st, 0, sizeof(*st));
    unsigned long *v = NULL;
    int n = prop32(x, w, x->a[A_WM_STATE], XA_ATOM, 64, &v);
    for (int i = 0; i < n; ++i) {
        if (v[i] == x->a[A_STATE_HIDDEN]) st->hidden = true;
        else if (v[i] == x->a[A_STATE_MAX_V]) st->max_v = true;
        else if (v[i] == x->a[A_STATE_MAX_H]) st->max_h = true;
        else if (v[i] == x->a[A_STATE_FULLSCREEN]) st->fullscreen = true;
        else if (v[i] == x->a[A_STATE_SKIP_TASKBAR]) st->skip_taskbar = true;
    }
    if (v) XFree(v);
}

static tr_wextents_t read_extents(xw_t *x, Window w, Atom prop) {
    unsigned long v[4] = {0};
    tr_wextents_t e = {0, 0, 0, 0};
    if (prop32_copy(x, w, prop, XA_CARDINAL, v, 4) != 4) return e;
    for (int i = 0; i < 4; ++i) {
        if (v[i] > 1000ul) v[i] = 0;   /* nonsense; ignore rather than fly off screen */
    }
    e.left = (int)v[0];
    e.right = (int)v[1];
    e.top = (int)v[2];
    e.bottom = (int)v[3];
    return e;
}

static bool client_rect(xw_t *x, Window w, tr_wrect_t *out) {
    XWindowAttributes wa;
    if (!XGetWindowAttributes(x->dpy, w, &wa)) return false;
    int rx = 0, ry = 0;
    Window child = None;
    if (!XTranslateCoordinates(x->dpy, w, x->root, 0, 0, &rx, &ry, &child)) return false;
    *out = (tr_wrect_t){rx, ry, wa.width, wa.height};
    return true;
}

static bool visible_rect(xw_t *x, Window w, tr_wrect_t *out) {
    tr_wrect_t c;
    if (!client_rect(x, w, &c)) return false;
    *out = tr_window_visible_rect(c, read_extents(x, w, x->a[A_FRAME_EXTENTS]),
                                  read_extents(x, w, x->a[A_GTK_FRAME_EXTENTS]));
    return true;
}

static bool arrangeable(xw_t *x, Window w, unsigned long desktop, wstate_t *st) {
    unsigned long *types = NULL;
    int n = prop32(x, w, x->a[A_WM_WINDOW_TYPE], XA_ATOM, 16, &types);
    if (n > 0) {
        bool normal = types[0] == x->a[A_TYPE_NORMAL];
        XFree(types);
        if (!normal) return false;
    } else if (types) {
        XFree(types);
    }
    Window parent = None;
    if (XGetTransientForHint(x->dpy, w, &parent)) return false;   /* dialogs follow their window */

    read_state(x, w, st);
    if (st->skip_taskbar) return false;

    unsigned long d = 0;
    if (prop32_copy(x, w, x->a[A_WM_DESKTOP], XA_CARDINAL, &d, 1) == 1 &&
        d != 0xFFFFFFFFul && d != desktop) {
        return false;
    }
    return true;
}

static void read_title(xw_t *x, Window w, char *out, size_t cap) {
    out[0] = '\0';
    Atom actual = None;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(x->dpy, w, x->a[A_WM_NAME], 0, 256, False, x->a[A_UTF8_STRING],
                           &actual, &format, &n, &after, &data) == Success &&
        actual == x->a[A_UTF8_STRING] && format == 8 && data) {
        tr_utf8_clean((const char *)data, n, out, cap);
        XFree(data);
        return;
    }
    if (data) XFree(data);

    XTextProperty tp;
    memset(&tp, 0, sizeof(tp));
    if (XGetWMName(x->dpy, w, &tp) && tp.value) {
        char **list = NULL;
        int count = 0;
        if (Xutf8TextPropertyToTextList(x->dpy, &tp, &list, &count) >= Success && list && count > 0 && list[0]) {
            tr_utf8_clean(list[0], strlen(list[0]), out, cap);
        }
        if (list) XFreeStringList(list);
        XFree(tp.value);
    }
}

static void read_app(xw_t *x, Window w, char *out, size_t cap) {
    out[0] = '\0';
    XClassHint ch = {NULL, NULL};
    if (!XGetClassHint(x->dpy, w, &ch)) return;
    const char *name = (ch.res_class && ch.res_class[0]) ? ch.res_class : ch.res_name;
    if (name) tr_utf8_clean(name, strlen(name), out, cap);
    if (ch.res_name) XFree(ch.res_name);
    if (ch.res_class) XFree(ch.res_class);
}

static bool intersect(tr_wrect_t a, tr_wrect_t b, tr_wrect_t *out) {
    int x0 = a.x > b.x ? a.x : b.x;
    int y0 = a.y > b.y ? a.y : b.y;
    int x1 = (a.x + a.w) < (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    int y1 = (a.y + a.h) < (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    if (x1 <= x0 || y1 <= y0) return false;
    *out = (tr_wrect_t){x0, y0, x1 - x0, y1 - y0};
    return true;
}

/* The monitor's part of the work area: per monitor from mutter, else EWMH's. */
static tr_wrect_t work_area(xw_t *x, unsigned long desktop, tr_wrect_t mon) {
    char name[48];
    snprintf(name, sizeof(name), "_GTK_WORKAREAS_D%lu", desktop);
    Atom per_monitor = XInternAtom(x->dpy, name, True);
    if (per_monitor != None) {
        unsigned long *v = NULL;
        int n = prop32(x, x->root, per_monitor, XA_CARDINAL, 4 * TR_X11_MAX_MONITORS, &v);
        tr_wrect_t best = {0, 0, 0, 0};
        for (int i = 0; i + 3 < n; i += 4) {
            tr_wrect_t r = {clamp_coord(v[i]), clamp_coord(v[i + 1]), clamp_coord(v[i + 2]),
                            clamp_coord(v[i + 3])};
            tr_wrect_t in;
            if (intersect(r, mon, &in) && (long)in.w * in.h > (long)best.w * best.h) best = in;
        }
        if (v) XFree(v);
        if (best.w > 0) return best;
    }

    unsigned long *v = NULL;
    int n = prop32(x, x->root, x->a[A_WORKAREA], XA_CARDINAL, 4 * 64, &v);
    tr_wrect_t out = mon;
    if (n >= 4) {
        unsigned long i = (desktop < (unsigned long)(n / 4)) ? desktop * 4 : 0;
        tr_wrect_t r = {clamp_coord(v[i]), clamp_coord(v[i + 1]), clamp_coord(v[i + 2]),
                        clamp_coord(v[i + 3])};
        tr_wrect_t in;
        if (intersect(r, mon, &in)) out = in;
    }
    if (v) XFree(v);
    return out;
}

static tr_win_status_t list_windows(xw_t *x, const char *display_id, tr_window_list_t *out,
                                    char *err, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    tr_x11_monitor_t mon;
    if (!tr_x11_find_monitor(x->dpy, display_id, &mon)) {
        set_err(err, err_cap, "No monitor to arrange windows on.");
        return TR_WIN_UNSUPPORTED;
    }
    snprintf(out->display, sizeof(out->display), "%s", mon.name);
    out->monitor = (tr_wrect_t){mon.x, mon.y, mon.width, mon.height};

    unsigned long desktop = 0;
    (void)prop32_copy(x, x->root, x->a[A_CURRENT_DESKTOP], XA_CARDINAL, &desktop, 1);
    out->work = work_area(x, desktop, out->monitor);

    unsigned long active = 0;
    (void)prop32_copy(x, x->root, x->a[A_ACTIVE_WINDOW], XA_WINDOW, &active, 1);

    unsigned long *list = NULL;
    int n = prop32(x, x->root, x->a[A_CLIENT_LIST_STACKING], XA_WINDOW, 4096, &list);
    if (n < 0) n = prop32(x, x->root, x->a[A_CLIENT_LIST], XA_WINDOW, 4096, &list);

    /* Stacking order is bottom to top: walk it from the top. */
    for (int i = n - 1; i >= 0 && out->count < TR_WINDOWS_MAX; --i) {
        Window w = (Window)list[i];
        if (w == None || w > 0xFFFFFFFFul) continue;
        wstate_t st;
        if (!arrangeable(x, w, desktop, &st)) continue;
        tr_window_t *win = &out->windows[out->count];
        memset(win, 0, sizeof(*win));
        if (!visible_rect(x, w, &win->rect)) continue;
        win->id = (uint32_t)w;
        read_title(x, w, win->title, sizeof(win->title));
        read_app(x, w, win->app, sizeof(win->app));
        win->active = (unsigned long)w == active;
        win->minimized = st.hidden;
        win->maximized = st.max_v && st.max_h;
        win->fullscreen = st.fullscreen;
        win->zone = TR_ZONE_INVALID;
        int cx = win->rect.x + win->rect.w / 2;
        int cy = win->rect.y + win->rect.h / 2;
        bool on_monitor = cx >= mon.x && cx < mon.x + mon.width && cy >= mon.y && cy < mon.y + mon.height;
        if (!win->minimized && !win->fullscreen && on_monitor) {
            win->zone = tr_zone_detect(out->work, win->rect, win->maximized, TR_WINDOWS_ZONE_TOL);
        }
        out->count++;
    }
    if (list) XFree(list);
    return TR_WIN_OK;
}

/* A timestamp from the X server, for requests the window manager orders by time. */
static Time server_time(xw_t *x) {
    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.event_mask = PropertyChangeMask;
    Window w = XCreateWindow(x->dpy, x->root, -10, -10, 1, 1, 0, 0, InputOnly, CopyFromParent,
                             CWEventMask, &attrs);
    if (!w) return CurrentTime;
    XChangeProperty(x->dpy, w, x->a[A_TIME_PROBE], XA_STRING, 8, PropModeAppend,
                    (const unsigned char *)"", 0);
    XFlush(x->dpy);
    Time t = CurrentTime;
    for (int waited = 0; waited < 500; waited += 10) {
        XEvent ev;
        if (XCheckTypedWindowEvent(x->dpy, w, PropertyNotify, &ev)) {
            t = ev.xproperty.time;
            break;
        }
        struct pollfd pfd = {ConnectionNumber(x->dpy), POLLIN, 0};
        (void)poll(&pfd, 1, 10);
    }
    XDestroyWindow(x->dpy, w);
    XFlush(x->dpy);
    return t;
}

static void send_wm_message(xw_t *x, Window w, Atom type, long l0, long l1, long l2, long l3, long l4) {
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = w;
    ev.xclient.message_type = type;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = l0;
    ev.xclient.data.l[1] = l1;
    ev.xclient.data.l[2] = l2;
    ev.xclient.data.l[3] = l3;
    ev.xclient.data.l[4] = l4;
    XSendEvent(x->dpy, x->root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(x->dpy);
}

static void request_move(xw_t *x, Window w, tr_wrect_t r) {
    if (x->can_moveresize) {
        /* NorthWest gravity, x/y/width/height all set, from a pager. */
        long flags = 1L | (1L << 8) | (1L << 9) | (1L << 10) | (1L << 11) | ((long)SOURCE_PAGER << 12);
        send_wm_message(x, w, x->a[A_MOVERESIZE_WINDOW], flags, r.x, r.y, r.w, r.h);
    } else {
        XMoveResizeWindow(x->dpy, w, r.x, r.y, (unsigned)r.w, (unsigned)r.h);
        XFlush(x->dpy);
    }
}

typedef bool (*state_pred_t)(const wstate_t *st);
static bool not_hidden(const wstate_t *st) { return !st->hidden; }
static bool not_fullscreen(const wstate_t *st) { return !st->fullscreen; }
static bool maximized(const wstate_t *st) { return st->max_v && st->max_h; }
static bool not_maximized(const wstate_t *st) { return !st->max_v && !st->max_h; }

/* Waits until the window's state satisfies pred. False if it didn't in time or the window went away. */
static bool wait_state(xw_t *x, Window w, state_pred_t pred) {
    for (int waited = 0; waited <= WAIT_MS; waited += POLL_MS) {
        XSync(x->dpy, False);
        wstate_t st;
        tr_wrect_t r;
        if (!client_rect(x, w, &r)) return false;
        read_state(x, w, &st);
        if (pred(&st)) return true;
        sleep_ms(POLL_MS);
    }
    return false;
}

/*
 * Waits until the window has moved away from `from` (or already shows `target`),
 * then until it stops changing. Leaves where it ended up in *out.
 */
static bool wait_settled(xw_t *x, Window w, tr_wrect_t from, tr_wrect_t target, tr_wrect_t *out) {
    tr_wrect_t cur = from;
    int waited = 0;
    for (; waited <= WAIT_MS; waited += POLL_MS) {
        XSync(x->dpy, False);
        if (!visible_rect(x, w, &cur)) return false;
        if (memcmp(&cur, &from, sizeof(cur)) != 0 || tr_wrect_near(cur, target, EXACT_TOL)) break;
        sleep_ms(POLL_MS);
    }
    tr_wrect_t last = cur;
    int same = 0;
    for (; waited <= 2 * WAIT_MS && same < 4; waited += POLL_MS) {
        sleep_ms(POLL_MS);
        XSync(x->dpy, False);
        if (!visible_rect(x, w, &cur)) return false;
        if (memcmp(&cur, &last, sizeof(cur)) == 0) same++;
        else same = 0;
        last = cur;
    }
    *out = cur;
    return true;
}

/* Terminals and some editors resize in whole character cells (WM_NORMAL_HINTS). */
typedef struct {
    bool has_inc;
    int base_w;
    int base_h;
    int inc_w;
    int inc_h;
} size_steps_t;

static size_steps_t read_size_steps(xw_t *x, Window w) {
    size_steps_t s = {false, 0, 0, 1, 1};
    XSizeHints *h = XAllocSizeHints();
    long supplied = 0;
    if (h && XGetWMNormalHints(x->dpy, w, h, &supplied) && (h->flags & PResizeInc) &&
        h->width_inc >= 1 && h->height_inc >= 1 && h->width_inc < 1000 && h->height_inc < 1000 &&
        (h->width_inc > 1 || h->height_inc > 1)) {
        s.has_inc = true;
        s.inc_w = h->width_inc;
        s.inc_h = h->height_inc;
        if (h->flags & PBaseSize) {
            s.base_w = h->base_width;
            s.base_h = h->base_height;
        } else if (h->flags & PMinSize) {
            s.base_w = h->min_width;
            s.base_h = h->min_height;
        }
    }
    if (h) XFree(h);
    return s;
}

/* Rounds a requested size down to whole steps, so the window never spills out of its zone. */
static void round_to_steps(tr_wrect_t *req, const size_steps_t *s) {
    if (!s->has_inc) return;
    if (req->w > s->base_w) req->w = s->base_w + ((req->w - s->base_w) / s->inc_w) * s->inc_w;
    if (req->h > s->base_h) req->h = s->base_h + ((req->h - s->base_h) / s->inc_h) * s->inc_h;
    if (req->w < 1) req->w = 1;
    if (req->h < 1) req->h = 1;
}

static long rect_error(tr_wrect_t a, tr_wrect_t b) {
    return labs((long)a.x - b.x) + labs((long)a.y - b.y) + labs((long)a.w - b.w) + labs((long)a.h - b.h);
}

static tr_win_status_t place_one(xw_t *x, const tr_window_list_t *list, const tr_window_place_t *p,
                                 tr_window_result_t *res) {
    memset(res, 0, sizeof(*res));
    res->id = p->id;
    const tr_window_t *entry = NULL;
    for (int i = 0; i < list->count; ++i) {
        if (list->windows[i].id == p->id) {
            entry = &list->windows[i];
            break;
        }
    }
    if (!entry) {
        res->status = TR_WIN_GONE;
        return res->status;
    }
    Window w = (Window)p->id;
    res->before = entry->rect;
    res->before_maximized = entry->maximized;
    res->after = entry->rect;

    /* Show it (unminimize) and bring it to the front. */
    send_wm_message(x, w, x->a[A_ACTIVE_WINDOW], SOURCE_PAGER, (long)server_time(x), 0, 0, 0);
    wstate_t st;
    read_state(x, w, &st);
    if (entry->minimized && !wait_state(x, w, not_hidden)) {
        res->status = TR_WIN_FAILED;
        return res->status;
    }
    read_state(x, w, &st);
    if (st.fullscreen) {
        send_wm_message(x, w, x->a[A_WM_STATE], NET_WM_STATE_REMOVE, (long)x->a[A_STATE_FULLSCREEN], 0,
                        SOURCE_PAGER, 0);
        if (!wait_state(x, w, not_fullscreen)) {
            res->status = TR_WIN_FAILED;
            return res->status;
        }
    }

    tr_wrect_t cur = entry->rect;
    if (!visible_rect(x, w, &cur)) {
        res->status = TR_WIN_GONE;
        return res->status;
    }

    if (p->zone == TR_ZONE_FULL) {
        read_state(x, w, &st);
        if (!maximized(&st)) {
            send_wm_message(x, w, x->a[A_WM_STATE], NET_WM_STATE_ADD, (long)x->a[A_STATE_MAX_V],
                            (long)x->a[A_STATE_MAX_H], SOURCE_PAGER, 0);
            if (!wait_state(x, w, maximized)) {
                res->status = TR_WIN_FAILED;
                return res->status;
            }
        }
        (void)wait_settled(x, w, cur, list->work, &cur);
        res->after = cur;
        res->exact = true;
        res->fits = true;
        res->status = TR_WIN_OK;
        return res->status;
    }

    tr_wrect_t target = p->zone == TR_ZONE_RECT ? p->rect : tr_zone_rect(list->work, p->zone);

    read_state(x, w, &st);
    if (st.max_v || st.max_h) {
        send_wm_message(x, w, x->a[A_WM_STATE], NET_WM_STATE_REMOVE, (long)x->a[A_STATE_MAX_V],
                        (long)x->a[A_STATE_MAX_H], SOURCE_PAGER, 0);
        if (!wait_state(x, w, not_maximized)) {
            res->status = TR_WIN_FAILED;
            return res->status;
        }
        tr_wrect_t before_unmax = cur;
        (void)wait_settled(x, w, before_unmax, before_unmax, &cur);
    }

    /*
     * Ask for the target, look where the window really went, and correct by the
     * difference: decorations can change size as a window leaves the maximized
     * state, and window managers read move requests slightly differently. Stop
     * when it fits or stops getting closer (minimum sizes, character cells).
     */
    const size_steps_t steps = read_size_steps(x, w);
    tr_wrect_t req = tr_window_request_rect(target, read_extents(x, w, x->a[A_FRAME_EXTENTS]),
                                            read_extents(x, w, x->a[A_GTK_FRAME_EXTENTS]));
    round_to_steps(&req, &steps);
    long last_error = -1;
    for (int attempt = 0; attempt < 4; ++attempt) {
        tr_wrect_t from = cur;
        request_move(x, w, req);
        if (!wait_settled(x, w, from, target, &cur)) {
            res->status = TR_WIN_GONE;
            return res->status;
        }
        long e = rect_error(cur, target);
        if (tr_wrect_near(cur, target, EXACT_TOL)) break;
        if (last_error >= 0 && e >= last_error) break;
        last_error = e;
        req.x += target.x - cur.x;
        req.y += target.y - cur.y;
        req.w += target.w - cur.w;
        req.h += target.h - cur.h;
        if (req.w < 1) req.w = 1;
        if (req.h < 1) req.h = 1;
        round_to_steps(&req, &steps);
    }
    res->after = cur;
    res->exact = tr_wrect_near(cur, target, EXACT_TOL);
    res->fits = tr_wrect_inside(cur, target, EXACT_TOL);
    res->status = TR_WIN_OK;
    return res->status;
}

bool tr_windows_available(void) {
    return true;
}

tr_win_status_t tr_windows_list(const char *display_id, tr_window_list_t *out, char *err, size_t err_cap) {
    if (!out) return TR_WIN_FAILED;
    pthread_mutex_lock(&g_windows_mu);
    xw_t x;
    tr_win_status_t rc = TR_WIN_UNSUPPORTED;
    if (xw_open(&x, display_id, err, err_cap)) {
        rc = list_windows(&x, display_id, out, err, err_cap);
        xw_close(&x);
    }
    pthread_mutex_unlock(&g_windows_mu);
    return rc;
}

tr_win_status_t tr_windows_place(const char *display_id, const tr_window_place_t *places, int n,
                                 tr_window_result_t *results, char *err, size_t err_cap) {
    if (!places || !results || n <= 0 || n > TR_WINDOWS_MAX_PLACE) {
        set_err(err, err_cap, "Choose between 1 and 4 windows.");
        return TR_WIN_FAILED;
    }
    tr_window_list_t *list = calloc(1, sizeof(*list));
    if (!list) {
        set_err(err, err_cap, "Out of memory.");
        return TR_WIN_FAILED;
    }
    pthread_mutex_lock(&g_windows_mu);
    xw_t x;
    tr_win_status_t rc = TR_WIN_UNSUPPORTED;
    if (xw_open(&x, display_id, err, err_cap)) {
        rc = list_windows(&x, display_id, list, err, err_cap);
        /* No window goes where it can't be seen or reached. */
        const tr_wrect_t screen = {0, 0, DisplayWidth(x.dpy, DefaultScreen(x.dpy)),
                                   DisplayHeight(x.dpy, DefaultScreen(x.dpy))};
        tr_window_place_t safe[TR_WINDOWS_MAX_PLACE];
        for (int i = 0; i < n; ++i) {
            safe[i] = places[i];
            if (safe[i].zone == TR_ZONE_RECT)
                safe[i].rect = tr_wrect_keep_on(safe[i].rect, screen, TR_WINDOWS_ON_SCREEN);
        }
        if (rc == TR_WIN_OK) {
            int moved = 0, gone = 0;
            /* Last first, so places[0] is raised last: on top and focused. */
            for (int i = n - 1; i >= 0; --i) {
                tr_win_status_t one = place_one(&x, list, &safe[i], &results[i]);
                if (one == TR_WIN_OK) moved++;
                else if (one == TR_WIN_GONE) gone++;
            }
            if (moved > 0) {
                rc = TR_WIN_OK;
            } else if (gone == n) {
                rc = TR_WIN_GONE;
                set_err(err, err_cap, n == 1 ? "That window has closed." : "Those windows have closed.");
            } else {
                rc = TR_WIN_FAILED;
                set_err(err, err_cap, "The window manager didn't move the window.");
            }
        }
        xw_close(&x);
    }
    pthread_mutex_unlock(&g_windows_mu);
    free(list);
    return rc;
}
