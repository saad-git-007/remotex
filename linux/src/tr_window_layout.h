#pragma once

/*
 * RemoteX: window arrangement math, with no display server calls, so it can be
 * unit-tested. Rectangles are in screen pixels.
 *
 * "Visible" is what you see of a window: its title bar and borders included, its
 * invisible shadow left out. Window managers place windows by other rectangles:
 *   - frame:  decorations the window manager draws (_NET_FRAME_EXTENTS). A move
 *             with NorthWest gravity puts the frame's outer corner at x,y, and the
 *             size is the application's own, without the frame.
 *   - shadow: an invisible margin an application draws around itself, as GTK does
 *             with client-side decorations (_GTK_FRAME_EXTENTS). The window is
 *             bigger than what shows.
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int x;
    int y;
    int w;
    int h;
} tr_wrect_t;

typedef struct {
    int left;
    int right;
    int top;
    int bottom;
} tr_wextents_t;

typedef enum {
    TR_ZONE_INVALID = 0,
    TR_ZONE_FULL,          /* maximized */
    TR_ZONE_LEFT,
    TR_ZONE_RIGHT,
    TR_ZONE_TOP,
    TR_ZONE_BOTTOM,
    TR_ZONE_TOP_LEFT,
    TR_ZONE_TOP_RIGHT,
    TR_ZONE_BOTTOM_LEFT,
    TR_ZONE_BOTTOM_RIGHT,
    TR_ZONE_RECT,          /* an explicit rectangle: puts a window back where it was */
} tr_zone_t;

/* "full", "left", ..., "bottom-right", "rect". Unknown names give TR_ZONE_INVALID. */
tr_zone_t tr_zone_parse(const char *name);
/* The name tr_zone_parse() accepts, or NULL for TR_ZONE_INVALID. */
const char *tr_zone_name(tr_zone_t zone);

/*
 * The part of the work area a zone covers. Halves meet at floor(size / 2), so two
 * halves or four quarters always cover the work area exactly, without overlap.
 * TR_ZONE_RECT and TR_ZONE_INVALID give the whole work area.
 */
tr_wrect_t tr_zone_rect(tr_wrect_t work, tr_zone_t zone);

/*
 * The zone a window fills: every edge of `visible` within `tol` pixels of the
 * zone's. A maximized window fills TR_ZONE_FULL. TR_ZONE_INVALID if none.
 */
tr_zone_t tr_zone_detect(tr_wrect_t work, tr_wrect_t visible, bool maximized, int tol);

/* What shows of a window whose own (client) rectangle is `client`. */
tr_wrect_t tr_window_visible_rect(tr_wrect_t client, tr_wextents_t frame, tr_wextents_t shadow);

/*
 * The x, y, width and height to ask the window manager for (NorthWest gravity) so
 * that `visible` is what shows. Width and height are at least 1.
 */
tr_wrect_t tr_window_request_rect(tr_wrect_t visible, tr_wextents_t frame, tr_wextents_t shadow);

/* True when every edge of a and b is within tol pixels. */
bool tr_wrect_near(tr_wrect_t a, tr_wrect_t b, int tol);

/*
 * r moved, at its size, so that at least `margin` pixels of its width and of its
 * height (all of it, if smaller) lie in area, and its top edge isn't above area:
 * the title bar stays reachable.
 */
tr_wrect_t tr_wrect_keep_on(tr_wrect_t r, tr_wrect_t area, int margin);

/* True when inner lies inside outer, allowing tol pixels past each edge. */
bool tr_wrect_inside(tr_wrect_t inner, tr_wrect_t outer, int tol);

/*
 * Copies UTF-8 text into out (cap bytes, NUL included). Invalid or overlong
 * sequences, surrogates and code points past U+10FFFF become U+FFFD; control
 * characters become spaces. Text that doesn't fit is cut at a character
 * boundary. Returns the bytes written, NUL excluded.
 */
size_t tr_utf8_clean(const char *in, size_t len, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
