/* RemoteX: no desktop clipboard change watcher on this backend yet. */
#include "tr_clipboard_watch.h"

#include <stddef.h>

tr_clipboard_watch_t *tr_clipboard_watch_start(tr_clipboard_changed_cb cb, void *userdata) {
    (void)cb;
    (void)userdata;
    return NULL;
}

void tr_clipboard_watch_stop(tr_clipboard_watch_t *w) {
    (void)w;
}
