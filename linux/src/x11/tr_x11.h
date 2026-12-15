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
