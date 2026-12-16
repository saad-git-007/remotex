#pragma once

/*
 * RemoteX: list the desktop's windows and put them in quarters, halves or full
 * screen. Only windows are moved: displays, resolutions and the X server's
 * configuration are never changed.
 *
 * Xorg: tr_x11_windows.c, through the window manager (EWMH). Other backends:
 * tr_windows_stub.c, which reports that arranging windows isn't available.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tr_window_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TR_WINDOWS_MAX 32
#define TR_WINDOWS_MAX_PLACE 4
/* A window fills a zone when each edge is this close (terminals size in whole characters). */
#define TR_WINDOWS_ZONE_TOL 32
/* How much of a placed window's width and height must be on the screen. */
#define TR_WINDOWS_ON_SCREEN 64

typedef struct {
    uint32_t id;
    char title[256];
    char app[64];
    tr_wrect_t rect;     /* what shows, in screen pixels */
    bool active;
    bool minimized;
    bool maximized;
    bool fullscreen;
    tr_zone_t zone;      /* the zone it fills in the work area, or TR_ZONE_INVALID */
} tr_window_t;

typedef struct {
    char display[64];    /* the monitor the work area is on */
    tr_wrect_t monitor;
    tr_wrect_t work;     /* the monitor without panels and docks */
    int count;
    tr_window_t windows[TR_WINDOWS_MAX];   /* topmost first */
} tr_window_list_t;

typedef struct {
    uint32_t id;
    tr_zone_t zone;
    tr_wrect_t rect;     /* the visible rectangle for TR_ZONE_RECT */
} tr_window_place_t;

typedef enum {
    TR_WIN_OK = 0,
    TR_WIN_UNSUPPORTED,  /* no X display, or no window manager that can move windows */
    TR_WIN_GONE,         /* the window closed, or isn't one that can be arranged */
    TR_WIN_FAILED,
} tr_win_status_t;

typedef struct {
    uint32_t id;
    tr_win_status_t status;
    tr_wrect_t before;   /* where it was, to undo */
    bool before_maximized;
    tr_wrect_t after;    /* where it ended up */
    bool exact;          /* within a few pixels of where it was asked to go */
    bool fits;           /* inside its zone, if smaller (terminals size in whole characters) */
} tr_window_result_t;

/* True when this build can arrange windows at all (the Xorg host). */
bool tr_windows_available(void);

/*
 * Lists the windows of the current workspace that can be arranged: normal
 * application windows, minimized ones included; not docks, panels, dialogs or
 * windows that skip the taskbar. display_id names the monitor whose work area
 * zones are measured in; NULL, "" or an unknown name means the primary monitor.
 */
tr_win_status_t tr_windows_list(const char *display_id, tr_window_list_t *out,
                                 char *err, size_t err_cap);

/*
 * Moves up to TR_WINDOWS_MAX_PLACE windows, each to its zone on display_id's work
 * area. Each window is shown (unminimized) and raised; places[0] ends up on top
 * and focused. Windows that closed meanwhile are skipped (TR_WIN_GONE). A
 * TR_ZONE_RECT is first pulled onto the screen (tr_wrect_keep_on), so no window
 * can be lost off screen. Fills results[i] for places[i]. Returns TR_WIN_OK when
 * at least one window moved.
 */
tr_win_status_t tr_windows_place(const char *display_id, const tr_window_place_t *places,
                                 int n, tr_window_result_t *results,
                                 char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif
