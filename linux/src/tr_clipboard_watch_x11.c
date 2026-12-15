#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* RemoteX: CLIPBOARD owner-change watcher for Xorg (XFixes). */

#include "tr_clipboard_watch.h"
#include "x11/tr_x11.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>

/* Apps often re-own the selection several times per copy; report once. */
#define TR_CLIP_DEBOUNCE_MS 120

struct tr_clipboard_watch {
    Display *dpy;
    int xfixes_event_base;
    int stop_pipe[2];
    pthread_t thread;
    tr_clipboard_changed_cb cb;
    void *userdata;
};

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void *watch_main(void *arg) {
    struct tr_clipboard_watch *w = (struct tr_clipboard_watch *)arg;
    int xfd = ConnectionNumber(w->dpy);
    int64_t due = -1;
    for (;;) {
        int timeout = -1;
        if (due >= 0) {
            int64_t left = due - mono_ms();
            timeout = left > 0 ? (int)left : 0;
        }
        struct pollfd pfd[2] = {
            { .fd = xfd, .events = POLLIN },
            { .fd = w->stop_pipe[0], .events = POLLIN },
        };
        int pr = XPending(w->dpy) > 0 ? 1 : poll(pfd, 2, timeout);
        if (pfd[1].revents & POLLIN) break;
        if (pr > 0) {
            while (XPending(w->dpy) > 0) {
                XEvent ev;
                XNextEvent(w->dpy, &ev);
                if (ev.type == w->xfixes_event_base + XFixesSelectionNotify) {
                    due = mono_ms() + TR_CLIP_DEBOUNCE_MS;
                }
            }
        }
        if (due >= 0 && mono_ms() >= due) {
            due = -1;
            w->cb(w->userdata);
        }
    }
    return NULL;
}

tr_clipboard_watch_t *tr_clipboard_watch_start(tr_clipboard_changed_cb cb, void *userdata) {
    if (!cb) return NULL;
    struct tr_clipboard_watch *w = (struct tr_clipboard_watch *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->cb = cb;
    w->userdata = userdata;
    w->stop_pipe[0] = w->stop_pipe[1] = -1;
    w->dpy = tr_x11_open();
    int err_base = 0;
    if (!w->dpy || !XFixesQueryExtension(w->dpy, &w->xfixes_event_base, &err_base) ||
        pipe2(w->stop_pipe, O_CLOEXEC) != 0) {
        fprintf(stderr, "[clipboard] change watcher unavailable (no X display or XFixes)\n");
        if (w->dpy) XCloseDisplay(w->dpy);
        free(w);
        return NULL;
    }
    Atom clipboard = XInternAtom(w->dpy, "CLIPBOARD", False);
    XFixesSelectSelectionInput(w->dpy, DefaultRootWindow(w->dpy), clipboard,
                               XFixesSetSelectionOwnerNotifyMask);
    XFlush(w->dpy);
    if (pthread_create(&w->thread, NULL, watch_main, w) != 0) {
        close(w->stop_pipe[0]);
        close(w->stop_pipe[1]);
        XCloseDisplay(w->dpy);
        free(w);
        return NULL;
    }
    return w;
}

void tr_clipboard_watch_stop(tr_clipboard_watch_t *w) {
    if (!w) return;
    ssize_t wr = write(w->stop_pipe[1], "x", 1);
    (void)wr;
    pthread_join(w->thread, NULL);
    close(w->stop_pipe[0]);
    close(w->stop_pipe[1]);
    XCloseDisplay(w->dpy);
    free(w);
}
