#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * RemoteX: one clipboard for every display. Each extra display is its own X
 * server with its own clipboard, so text copied on one is copied onto the
 * others (and so reaches viewers through the desktop's clipboard watcher).
 * Only text is shared. Copies this bridge makes itself are recognised by their
 * content and not sent round again.
 */
#include "tr_clipboard_bridge.h"

#include "tr_vdisplay.h"
#include "x11/tr_x11.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>

#define BRIDGE_MAX (1 + TR_VDISPLAY_MAX)
#define BRIDGE_REFRESH_MS 2000
#define BRIDGE_DEBOUNCE_MS 150
#define BRIDGE_MAX_TEXT (1024 * 1024)

typedef struct {
    char id[32];        /* "" = the desktop */
    char xname[64];     /* "" = $DISPLAY */
    Display *dpy;
    int ev_base;
    int64_t due;        /* read its clipboard at this time; -1 = nothing pending */
    bool seen;
} bridge_server_t;

static pthread_t g_thread;
static bool g_started;
static int g_stop[2] = {-1, -1};

/* What was last shared, from any display or from a viewer (tr_clipboard_bridge_share). */
static pthread_mutex_t g_last_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_last_text;
static size_t g_last_len;
static uint64_t g_last_hash;

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t hash_text(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ULL;
    return h ^ n;
}

/* Records text as the last shared; false when it already was. */
static bool last_take(const uint8_t *text, size_t len) {
    uint64_t h = hash_text(text, len);
    pthread_mutex_lock(&g_last_mu);
    bool same = g_last_text && g_last_hash == h && g_last_len == len && memcmp(g_last_text, text, len) == 0;
    if (!same) {
        uint8_t *copy = (uint8_t *)malloc(len ? len : 1);
        if (copy) {
            memcpy(copy, text, len);
            free(g_last_text);
            g_last_text = copy;
            g_last_len = len;
            g_last_hash = h;
        }
    }
    pthread_mutex_unlock(&g_last_mu);
    return !same;
}

static uint8_t *last_copy(size_t *len) {
    pthread_mutex_lock(&g_last_mu);
    uint8_t *copy = NULL;
    if (g_last_text && (copy = (uint8_t *)malloc(g_last_len ? g_last_len : 1)) != NULL) {
        memcpy(copy, g_last_text, g_last_len);
        *len = g_last_len;
    }
    pthread_mutex_unlock(&g_last_mu);
    return copy;
}

static void server_close(bridge_server_t *s) {
    if (s->dpy) tr_x11_close(s->dpy);
    memset(s, 0, sizeof(*s));
}

static bool server_open(bridge_server_t *s, const char *id, const char *xname) {
    memset(s, 0, sizeof(*s));
    snprintf(s->id, sizeof(s->id), "%s", id);
    snprintf(s->xname, sizeof(s->xname), "%s", xname);
    s->dpy = id[0] ? tr_x11_open_for(id) : tr_x11_open();
    int err = 0;
    if (!s->dpy || !XFixesQueryExtension(s->dpy, &s->ev_base, &err)) {
        if (s->dpy) tr_x11_close(s->dpy);
        s->dpy = NULL;
        return false;
    }
    XFixesSelectSelectionInput(s->dpy, DefaultRootWindow(s->dpy), XInternAtom(s->dpy, "CLIPBOARD", False),
                               XFixesSetSelectionOwnerNotifyMask);
    XFlush(s->dpy);
    s->due = -1;
    return true;
}

static void *bridge_main(void *arg) {
    (void)arg;
    bridge_server_t srv[BRIDGE_MAX];
    memset(srv, 0, sizeof(srv));
    int64_t next_refresh = 0;

    for (;;) {
        int64_t now = mono_ms();
        if (now >= next_refresh) {
            next_refresh = now + BRIDGE_REFRESH_MS;
            tr_vdisplay_t vd[TR_VDISPLAY_MAX];
            int nv = tr_vdisplay_list(vd, TR_VDISPLAY_MAX);
            for (int i = 0; i < BRIDGE_MAX; ++i) srv[i].seen = false;
            if (nv > 0) {
                /* The desktop, then each extra display: keep, open or drop connections. */
                const char *ids[BRIDGE_MAX], *xn[BRIDGE_MAX];
                int want = 0;
                ids[want] = "";
                xn[want++] = "";
                for (int i = 0; i < nv && want < BRIDGE_MAX; ++i) {
                    ids[want] = vd[i].id;
                    xn[want++] = vd[i].xname;
                }
                for (int w = 0; w < want; ++w) {
                    int found = -1, free_slot = -1;
                    for (int i = 0; i < BRIDGE_MAX; ++i) {
                        if (srv[i].dpy && strcmp(srv[i].id, ids[w]) == 0 && strcmp(srv[i].xname, xn[w]) == 0)
                            found = i;
                        else if (!srv[i].dpy && free_slot < 0)
                            free_slot = i;
                    }
                    if (found >= 0) {
                        srv[found].seen = true;
                    } else if (free_slot >= 0 && server_open(&srv[free_slot], ids[w], xn[w])) {
                        bridge_server_t *s = &srv[free_slot];
                        fprintf(stderr, "[clipboard] sharing with %s\n", ids[w][0] ? ids[w] : "the desktop");
                        s->seen = true;
                        Atom clip = XInternAtom(s->dpy, "CLIPBOARD", False);
                        size_t last_len = 0;
                        uint8_t *last = NULL;
                        if (XGetSelectionOwner(s->dpy, clip) != None) {
                            s->due = now;     /* copied on before we looked: share it */
                        } else if (ids[w][0] && (last = last_copy(&last_len)) != NULL) {
                            /* A new display starts with what was last copied. */
                            tr_clipboard_write_text_on(xn[w], (const char *)last, last_len);
                        }
                        free(last);
                    }
                }
            }
            for (int i = 0; i < BRIDGE_MAX; ++i) {
                if (srv[i].dpy && (!srv[i].seen || (srv[i].id[0] && tr_x11_lost(srv[i].dpy)))) server_close(&srv[i]);
            }
        }

        struct pollfd pfd[BRIDGE_MAX + 1];
        int map[BRIDGE_MAX + 1];
        int np = 0;
        int timeout = (int)(next_refresh - now);
        for (int i = 0; i < BRIDGE_MAX; ++i) {
            if (!srv[i].dpy) continue;
            if (srv[i].due >= 0) {
                int left = (int)(srv[i].due - now);
                if (left < timeout) timeout = left;
            }
            pfd[np].fd = ConnectionNumber(srv[i].dpy);
            pfd[np].events = POLLIN;
            pfd[np].revents = 0;
            map[np++] = i;
        }
        pfd[np].fd = g_stop[0];
        pfd[np].events = POLLIN;
        pfd[np].revents = 0;
        if (timeout < 0) timeout = 0;
        int rc = poll(pfd, (nfds_t)np + 1, timeout);
        if (rc > 0 && (pfd[np].revents & POLLIN)) {
            /* 'r': displays came or went; anything else: stop. */
            char buf[16];
            ssize_t n = read(g_stop[0], buf, sizeof(buf));
            bool stop = n <= 0;
            for (ssize_t i = 0; i < n; ++i) stop = stop || buf[i] != 'r';
            if (stop) break;
            next_refresh = 0;
        }

        now = mono_ms();
        for (int k = 0; k < np; ++k) {
            bridge_server_t *s = &srv[map[k]];
            /* An extra display that stopped: drop it now, or poll() would keep waking. */
            if (s->id[0] && ((pfd[k].revents & (POLLERR | POLLHUP | POLLNVAL)) || tr_x11_lost(s->dpy))) {
                server_close(s);
                continue;
            }
            while (XPending(s->dpy) > 0) {
                XEvent ev;
                XNextEvent(s->dpy, &ev);
                if (ev.type == s->ev_base + XFixesSelectionNotify) s->due = now + BRIDGE_DEBOUNCE_MS;
            }
            if (s->id[0] && tr_x11_lost(s->dpy)) server_close(s);
        }

        for (int i = 0; i < BRIDGE_MAX; ++i) {
            bridge_server_t *s = &srv[i];
            if (!s->dpy || s->due < 0 || now < s->due) continue;
            s->due = -1;
            uint8_t *text = NULL;
            size_t len = 0;
            if (tr_clipboard_read_text_on(s->xname, &text, &len) != 0 || len == 0 || len > BRIDGE_MAX_TEXT) {
                free(text);   /* not text (an image, files), or nothing */
                continue;
            }
            if (!last_take(text, len)) {
                free(text);   /* our own copy coming back, or the same text again */
                continue;
            }
            int copied = 0;
            for (int j = 0; j < BRIDGE_MAX; ++j) {
                if (j == i || !srv[j].dpy) continue;
                if (srv[j].id[0] && tr_x11_lost(srv[j].dpy)) continue;
                if (tr_clipboard_write_text_on(srv[j].xname, (const char *)text, len) == 0) copied++;
            }
            fprintf(stderr, "[clipboard] text copied on %s shared with %d other display%s\n",
                    s->id[0] ? s->id : "the desktop", copied, copied == 1 ? "" : "s");
            free(text);
        }

        /* Nothing to bridge without extra displays. */
        bool extras = false;
        for (int i = 0; i < BRIDGE_MAX; ++i) extras = extras || (srv[i].dpy && srv[i].id[0]);
        if (!extras) {
            for (int i = 0; i < BRIDGE_MAX; ++i) server_close(&srv[i]);
        }
    }

    for (int i = 0; i < BRIDGE_MAX; ++i) server_close(&srv[i]);
    return NULL;
}

int tr_clipboard_bridge_share(const char *text, size_t len) {
    if (!g_started || !text || len == 0 || len > BRIDGE_MAX_TEXT) return 0;
    tr_vdisplay_t vd[TR_VDISPLAY_MAX];
    int nv = tr_vdisplay_list(vd, TR_VDISPLAY_MAX);
    if (nv <= 0) return 0;
    /* Recorded first, so the bridge doesn't share these copies again when it sees them. */
    last_take((const uint8_t *)text, len);
    int copied = 0;
    for (int i = 0; i < nv; ++i) {
        if (tr_clipboard_write_text_on(vd[i].xname, text, len) == 0) copied++;
    }
    return copied;
}

void tr_clipboard_bridge_start(void) {
    if (g_started || !tr_vdisplay_backend()) return;
    if (pipe2(g_stop, O_CLOEXEC | O_NONBLOCK) != 0) return;
    if (pthread_create(&g_thread, NULL, bridge_main, NULL) != 0) {
        close(g_stop[0]);
        close(g_stop[1]);
        g_stop[0] = g_stop[1] = -1;
        return;
    }
    g_started = true;
}

void tr_clipboard_bridge_refresh(void) {
    if (!g_started) return;
    ssize_t w = write(g_stop[1], "r", 1);
    (void)w;
}

void tr_clipboard_bridge_stop(void) {
    if (!g_started) return;
    ssize_t w = write(g_stop[1], "x", 1);
    (void)w;
    pthread_join(g_thread, NULL);
    close(g_stop[0]);
    close(g_stop[1]);
    g_stop[0] = g_stop[1] = -1;
    g_started = false;
    pthread_mutex_lock(&g_last_mu);
    free(g_last_text);
    g_last_text = NULL;
    g_last_len = 0;
    pthread_mutex_unlock(&g_last_mu);
}
