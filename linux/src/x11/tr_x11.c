#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_x11.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>

static pthread_once_t g_x11_once = PTHREAD_ONCE_INIT;

/*
 * Xlib's default error handler exits the process. Capture can hit harmless
 * errors (e.g. BadMatch while a monitor is being resized), so log and go on.
 */
static int on_x_error(Display *dpy, XErrorEvent *ev) {
    char text[128] = {0};
    XGetErrorText(dpy, ev->error_code, text, sizeof(text));
    fprintf(stderr, "[x11] error: %s (request %u.%u)\n", text,
            (unsigned)ev->request_code, (unsigned)ev->minor_code);
    return 0;
}

static void do_init_threads(void) {
    (void)XInitThreads();
    (void)XSetErrorHandler(on_x_error);
}

void tr_x11_init_threads(void) {
    pthread_once(&g_x11_once, do_init_threads);
}

bool tr_x11_display_configured(void) {
    const char *d = getenv("DISPLAY");
    return d && d[0] != '\0';
}

Display *tr_x11_open(void) {
    tr_x11_init_threads();
    if (!tr_x11_display_configured()) {
        return NULL;
    }
    return XOpenDisplay(NULL);
}

static int mode_refresh_hz(const XRRScreenResources *res, RRMode mode_id) {
    if (!res) return 0;
    for (int i = 0; i < res->nmode; ++i) {
        const XRRModeInfo *m = &res->modes[i];
        if (m->id != mode_id) continue;
        if (m->hTotal == 0 || m->vTotal == 0) return 0;
        double v_total = (double)m->vTotal;
        if (m->modeFlags & RR_DoubleScan) v_total *= 2.0;
        if (m->modeFlags & RR_Interlace) v_total /= 2.0;
        double hz = (double)m->dotClock / ((double)m->hTotal * v_total);
        return (int)lround(hz);
    }
    return 0;
}

static int monitor_refresh_hz(Display *dpy, XRRScreenResources *res, const XRRMonitorInfo *mi) {
    if (!res || !mi || mi->noutput <= 0 || !mi->outputs) return 0;
    XRROutputInfo *oi = XRRGetOutputInfo(dpy, res, mi->outputs[0]);
    if (!oi) return 0;
    int hz = 0;
    if (oi->crtc) {
        XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, oi->crtc);
        if (ci) {
            hz = mode_refresh_hz(res, ci->mode);
            XRRFreeCrtcInfo(ci);
        }
    }
    XRRFreeOutputInfo(oi);
    return hz;
}

int tr_x11_list_monitors(Display *dpy, tr_x11_monitor_t *out, int max_out) {
    if (!dpy || !out || max_out <= 0) return 0;

    int count = 0;
    int ev_base = 0, err_base = 0;
    int major = 0, minor = 0;
    Window root = DefaultRootWindow(dpy);

    if (XRRQueryExtension(dpy, &ev_base, &err_base) &&
        XRRQueryVersion(dpy, &major, &minor) &&
        (major > 1 || (major == 1 && minor >= 5))) {
        int n = 0;
        XRRMonitorInfo *mons = XRRGetMonitors(dpy, root, True, &n);
        XRRScreenResources *res = XRRGetScreenResourcesCurrent(dpy, root);
        for (int i = 0; mons && i < n && count < max_out; ++i) {
            if (mons[i].width <= 0 || mons[i].height <= 0) continue;
            tr_x11_monitor_t *m = &out[count];
            memset(m, 0, sizeof(*m));
            char *nm = mons[i].name ? XGetAtomName(dpy, mons[i].name) : NULL;
            snprintf(m->name, sizeof(m->name), "%s", (nm && nm[0]) ? nm : "screen");
            if (nm) XFree(nm);
            m->x = mons[i].x;
            m->y = mons[i].y;
            m->width = mons[i].width;
            m->height = mons[i].height;
            m->primary = mons[i].primary ? true : false;
            m->refresh_hz = monitor_refresh_hz(dpy, res, &mons[i]);
            count++;
        }
        if (res) XRRFreeScreenResources(res);
        if (mons) XRRFreeMonitors(mons);
    }

    if (count == 0) {
        /* No RandR 1.5: expose the whole X screen as one monitor. */
        tr_x11_monitor_t *m = &out[0];
        memset(m, 0, sizeof(*m));
        snprintf(m->name, sizeof(m->name), "%s", "screen");
        m->width = DisplayWidth(dpy, DefaultScreen(dpy));
        m->height = DisplayHeight(dpy, DefaultScreen(dpy));
        m->primary = true;
        count = 1;
    }

    bool any_primary = false;
    for (int i = 0; i < count; ++i) any_primary = any_primary || out[i].primary;
    if (!any_primary) out[0].primary = true;
    for (int i = 0; i < count; ++i) {
        if (out[i].refresh_hz <= 0) out[i].refresh_hz = 60;
    }
    return count;
}

bool tr_x11_find_monitor(Display *dpy, const char *name, tr_x11_monitor_t *out) {
    if (!out) return false;
    tr_x11_monitor_t mons[TR_X11_MAX_MONITORS];
    int n = tr_x11_list_monitors(dpy, mons, TR_X11_MAX_MONITORS);
    if (n <= 0) return false;
    if (name && name[0]) {
        for (int i = 0; i < n; ++i) {
            if (strcmp(mons[i].name, name) == 0) {
                *out = mons[i];
                return true;
            }
        }
    }
    for (int i = 0; i < n; ++i) {
        if (mons[i].primary) {
            *out = mons[i];
            return true;
        }
    }
    *out = mons[0];
    return true;
}
