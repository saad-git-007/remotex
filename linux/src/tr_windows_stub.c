/*
 * RemoteX: arranging windows isn't available on this backend; the Xorg host
 * has it (tr_x11_windows.c).
 */

#include "tr_windows.h"

#include <stdio.h>
#include <string.h>

static const char k_unsupported[] = "Arranging windows needs the Xorg host.";

bool tr_windows_available(void) {
    return false;
}

tr_win_status_t tr_windows_list(const char *display_id, tr_window_list_t *out, char *err, size_t err_cap) {
    (void)display_id;
    if (out) memset(out, 0, sizeof(*out));
    if (err && err_cap) snprintf(err, err_cap, "%s", k_unsupported);
    return TR_WIN_UNSUPPORTED;
}

tr_win_status_t tr_windows_place(const char *display_id, const tr_window_place_t *places, int n,
                                 tr_window_result_t *results, char *err, size_t err_cap) {
    (void)display_id;
    (void)places;
    (void)n;
    (void)results;
    if (err && err_cap) snprintf(err, err_cap, "%s", k_unsupported);
    return TR_WIN_UNSUPPORTED;
}
