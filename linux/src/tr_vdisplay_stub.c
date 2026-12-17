/* RemoteX: extra displays are an Xorg feature; Wayland builds have none. */
#include "tr_vdisplay.h"
#include "tr_grid.h"

#include <stdio.h>

static void set_err(char *err, size_t cap) {
    if (err && cap) snprintf(err, cap, "%s", "Extra displays need the Xorg host.");
}

bool tr_vdisplay_supported(void) { return false; }
bool tr_vdisplay_backend(void) { return false; }
int tr_vdisplay_missing(const char **out, int max) { (void)out; (void)max; return 0; }
int tr_vdisplay_list(tr_vdisplay_t *out, int max) { (void)out; (void)max; return 0; }
bool tr_vdisplay_lookup(const char *id, tr_vdisplay_t *out) { (void)id; (void)out; return false; }
bool tr_vdisplay_is_id(const char *id) { (void)id; return false; }

int tr_vdisplay_create(int width, int height, tr_vdisplay_t *out, char *err, size_t err_cap) {
    (void)width; (void)height; (void)out;
    set_err(err, err_cap);
    return -1;
}

int tr_vdisplay_remove(const char *id, char *err, size_t err_cap) {
    (void)id;
    set_err(err, err_cap);
    return -1;
}

int tr_vdisplay_launch(const char *id, char *const argv[], char *err, size_t err_cap) {
    (void)id; (void)argv;
    set_err(err, err_cap);
    return -1;
}

int tr_vdisplay_run_main(int argc, char **argv) {
    (void)argc; (void)argv;
    fprintf(stderr, "remotex: extra displays need the Xorg host\n");
    return 2;
}

int tr_vdisplay_open_main(int argc, char **argv) {
    return tr_vdisplay_run_main(argc, argv);
}

bool tr_grid_layout_current(tr_grid_layout_t *out) {
    (void)out;
    return false;
}

void tr_clipboard_bridge_start(void) {}
void tr_clipboard_bridge_stop(void) {}
void tr_clipboard_bridge_refresh(void) {}
int tr_clipboard_bridge_share(const char *text, size_t len) {
    (void)text;
    (void)len;
    return 0;
}
