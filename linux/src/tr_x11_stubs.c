/*
 * RemoteX: Xorg build stubs for Hyprland/Wayland-only features.
 *
 * - Drop-target probing asks Hyprland which window is under the cursor; on
 *   Xorg every drop target is the default one, so dropped files are saved
 *   to ~/Downloads.
 * - Native Wayland drag-and-drop is unavailable.
 */

#include "tr_input.h"
#include "tr_wayland_dnd.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

int tr_drop_target_probe(double norm_x, double norm_y, const char *display_id,
                         tr_drop_target_t *out) {
    (void)norm_x; (void)norm_y; (void)display_id;
    if (!out) return -1;
    /* No window probing on Xorg: files dropped on the screen go to ~/Downloads
     * (predictable, and never pastes into whatever window is under the cursor). */
    memset(out, 0, sizeof(*out));
    out->kind = TR_DROP_KIND_DEFAULT;
    snprintf(out->label, sizeof(out->label), "%s", "Downloads");
    return 0;
}

int tr_drop_target_resolve_tracked_window(const char *window_id,
                                          int rel_x, int rel_y,
                                          int orig_w, int orig_h,
                                          double *out_nx, double *out_ny,
                                          char *out_display, size_t out_display_cap) {
    (void)window_id; (void)rel_x; (void)rel_y; (void)orig_w; (void)orig_h;
    (void)out_nx; (void)out_ny; (void)out_display; (void)out_display_cap;
    return -1;
}

tr_wl_dnd_result_t tr_wayland_dnd_drop(double norm_x, double norm_y,
                                       const char *display_id,
                                       const char *uri_list, size_t uri_len) {
    (void)norm_x; (void)norm_y; (void)display_id; (void)uri_list; (void)uri_len;
    return TR_WL_DND_UNAVAILABLE;
}
