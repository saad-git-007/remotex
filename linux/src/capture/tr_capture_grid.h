#pragma once

/*
 * RemoteX: the "All displays" capture for Xorg. One frame holds every display
 * (see tr_grid.h): each tile is grabbed from its own X server, and only when
 * that display changed.
 */

#include "tr_capture.h"
#include "tr_grid.h"

typedef struct tr_grid_capture tr_grid_capture_t;

tr_grid_capture_t *tr_grid_capture_create(int target_fps, tr_frame_cb on_frame, void *userdata);
/* Fails when fewer than two displays are running. */
int tr_grid_capture_start(tr_grid_capture_t *g);
void tr_grid_capture_stop(tr_grid_capture_t *g);
void tr_grid_capture_set_show_cursor(tr_grid_capture_t *g, bool show);
void tr_grid_capture_request_settle(tr_grid_capture_t *g);
void tr_grid_capture_destroy(tr_grid_capture_t *g);
/* The layout the running capture uses (false before it started). */
bool tr_grid_capture_layout(tr_grid_capture_t *g, tr_grid_layout_t *out);
