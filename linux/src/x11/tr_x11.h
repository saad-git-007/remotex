#pragma once

/*
 * RemoteX: shared Xorg helpers for the X11 backend (capture, input, panel).
 * Each caller opens its own Display connection and serializes access to it.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <X11/Xlib.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[64];   /* RandR monitor/output name, e.g. "HDMI-1" or "DUMMY0" */
    int x;
    int y;
    int width;
    int height;
    int refresh_hz;
    bool primary;
} tr_x11_monitor_t;

#define TR_X11_MAX_MONITORS 16

/* Call once, before any other Xlib call in the process. Safe to call repeatedly. */
void tr_x11_init_threads(void);

/* True when an X display is configured ($DISPLAY set). */
bool tr_x11_display_configured(void);

/* Open a new connection to $DISPLAY. Returns NULL on failure. */
Display *tr_x11_open(void);

/*
 * Open a connection to the X server that shows this RemoteX display: an extra
 * display's own server for its id ("virtual-2" ...), else $DISPLAY. Returns NULL
 * when that extra display isn't running: never falls back to the desktop.
 */
Display *tr_x11_open_for(const char *display_id);

/* The X server name ("…:20") a display id is on; "" means $DISPLAY. False if that extra display isn't running. */
bool tr_x11_server_for(const char *display_id, char *out, size_t out_cap);

/*
 * True once the server of a connection from tr_x11_open_for has gone away.
 * Only extra displays' connections survive that; losing the desktop's server
 * still ends the process, as it always has.
 */
bool tr_x11_lost(Display *dpy);

/* Close a connection from tr_x11_open or tr_x11_open_for. */
void tr_x11_close(Display *dpy);

/* Enumerate monitors via RandR 1.5 (falls back to the whole screen). Returns count. */
int tr_x11_list_monitors(Display *dpy, tr_x11_monitor_t *out, int max_out);

/*
 * Resolve a monitor by RandR name. NULL / "" / unknown names resolve to the
 * primary monitor (or the first one). Returns false only if no monitor exists.
 */
bool tr_x11_find_monitor(Display *dpy, const char *name, tr_x11_monitor_t *out);

#ifdef __cplusplus
}
#endif
