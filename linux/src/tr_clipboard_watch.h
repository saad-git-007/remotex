#pragma once

/*
 * RemoteX: notify when the desktop clipboard changes (Xorg: XFixes selection
 * owner events on CLIPBOARD), so the host can push copies to connected viewers.
 */

typedef struct tr_clipboard_watch tr_clipboard_watch_t;
typedef void (*tr_clipboard_changed_cb)(void *userdata);

/* Starts a watcher thread; `cb` runs on that thread, debounced. NULL if unsupported. */
tr_clipboard_watch_t *tr_clipboard_watch_start(tr_clipboard_changed_cb cb, void *userdata);
void tr_clipboard_watch_stop(tr_clipboard_watch_t *w);
