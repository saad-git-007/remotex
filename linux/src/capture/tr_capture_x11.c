#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * RemoteX: Xorg screen capture backend.
 *
 * Grabs the selected RandR monitor from the root window with MIT-SHM
 * (XShmGetImage) into one of three slots and hands frames to an encode
 * worker thread, mirroring the mailbox / settle design of the Wayland backend.
 *
 * Change detection: XDamage events gate grabs when the server reports damage
 * reliably. A safety poll (every 250 ms) re-grabs anyway; if it ever finds a
 * change that damage did not report, the capture switches to continuous mode
 * (grab every frame interval, drop identical frames). The cursor is
 * composited from XFixes when the viewer asks for it.
 */

#include "tr_capture.h"
#include "x11/tr_x11.h"
#include "tr_capture_grid.h"
#include "tr_grid.h"
#include "tr_vdisplay.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>

#define TR_X11_SLOTS 3
#define TR_SETTLE_STEPS 6
#define TR_SAFETY_POLL_US 250000LL

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')

static const int k_settle_intervals_ms[TR_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

typedef struct {
    XImage *img;
    XShmSegmentInfo shm;
    bool shm_attached;
    uint8_t *data;     /* pixel data (shm segment or malloc) */
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    size_t size;
    bool valid;        /* holds a complete frame */
} x11_slot_t;

struct tr_capture {
    char display_id[64];
    tr_grid_capture_t *grid;   /* "All displays": everything below is unused */
    int target_fps;
    tr_frame_cb on_frame;
    tr_cursor_cb on_cursor;
    void *userdata;

    pthread_t thread;
    bool started;
    atomic_bool active;
    atomic_bool stop_req;
    atomic_bool settle_req;
    atomic_bool show_cursor;
    atomic_bool cursor_dirty;
    int wake_fd;

    /* X state: capture thread only */
    Display *dpy;
    Window root;
    bool use_shm;
    bool damage_ok;
    bool continuous;
    int damage_ev_base;
    int randr_ev_base;
    Damage damage;
    tr_x11_monitor_t mon;
    x11_slot_t slots[TR_X11_SLOTS];

    /* Mailbox between capture thread and encode worker */
    pthread_t worker_thread;
    bool worker_started;
    pthread_mutex_t mb_mu;
    pthread_cond_t mb_cv;
    bool mb_stop;
    bool mb_has_frame;
    bool mb_has_new;
    bool mb_is_settle;
    int mb_idx;
    int worker_idx;
    int64_t mb_pts_us;
};

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

/* ---------------------------------------------------------------- displays */

/* The desktop's monitors and the running extra displays, as grid sources. */
static int grid_sources(const tr_x11_monitor_t *mons, int n, tr_grid_src_t *out) {
    int count = 0;
    for (int pass = 0; pass < 2; ++pass) {          /* primary first */
        for (int i = 0; i < n && count < TR_GRID_MAX; ++i) {
            if (mons[i].primary != (pass == 0)) continue;
            tr_grid_src_t *g = &out[count++];
            memset(g, 0, sizeof(*g));
            snprintf(g->id, sizeof(g->id), "%s", mons[i].name);
            if (n == 1) snprintf(g->name, sizeof(g->name), "Display 1");
            else snprintf(g->name, sizeof(g->name), "%s", mons[i].name);
            g->width = mons[i].width;
            g->height = mons[i].height;
        }
    }
    tr_vdisplay_t vd[TR_VDISPLAY_MAX];
    int nv = tr_vdisplay_list(vd, TR_VDISPLAY_MAX);
    for (int i = 0; i < nv && count < TR_GRID_MAX; ++i) {
        tr_grid_src_t *g = &out[count++];
        memset(g, 0, sizeof(*g));
        snprintf(g->id, sizeof(g->id), "%s", vd[i].id);
        snprintf(g->name, sizeof(g->name), "%s", vd[i].name);
        g->width = vd[i].width;
        g->height = vd[i].height;
    }
    return count;
}

bool tr_grid_layout_current(tr_grid_layout_t *out) {
    Display *dpy = tr_x11_open();
    if (!dpy) return false;
    tr_x11_monitor_t mons[TR_X11_MAX_MONITORS];
    int n = tr_x11_list_monitors(dpy, mons, TR_X11_MAX_MONITORS);
    XCloseDisplay(dpy);
    tr_grid_src_t src[TR_GRID_MAX];
    return tr_grid_layout_make(src, grid_sources(mons, n, src), out);
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    Display *dpy = tr_x11_open();
    if (!dpy) return -1;
    tr_x11_monitor_t mons[TR_X11_MAX_MONITORS];
    int n = tr_x11_list_monitors(dpy, mons, TR_X11_MAX_MONITORS);
    XCloseDisplay(dpy);

    int count = 0;
    for (int i = 0; i < n && count < max_out; ++i) {
        tr_display_t *d = &out[count++];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "%s", mons[i].name);
        snprintf(d->name, sizeof(d->name), "%s", mons[i].name);
        d->x = mons[i].x;
        d->y = mons[i].y;
        d->width = mons[i].width;
        d->height = mons[i].height;
        d->refresh_hz = mons[i].refresh_hz;
        d->scale = 1.0f;
        d->primary = mons[i].primary;
        d->headless = false;
    }

    /* Extra displays (tr_vdisplay.h): each its own X server. */
    tr_vdisplay_t vd[TR_VDISPLAY_MAX];
    int nv = tr_vdisplay_list(vd, TR_VDISPLAY_MAX);
    for (int i = 0; i < nv && count < max_out; ++i) {
        tr_display_t *d = &out[count++];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "%s", vd[i].id);
        snprintf(d->name, sizeof(d->name), "%s", vd[i].name);
        d->width = vd[i].width;
        d->height = vd[i].height;
        d->refresh_hz = 60;
        d->scale = 1.0f;
        d->headless = true;
    }

    /* "All displays", once there are two or more. */
    tr_grid_src_t src[TR_GRID_MAX];
    tr_grid_layout_t layout;
    if (count < max_out && tr_grid_layout_make(src, grid_sources(mons, n, src), &layout)) {
        tr_display_t *d = &out[count++];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "%s", TR_GRID_ID);
        snprintf(d->name, sizeof(d->name), "%s", TR_GRID_NAME);
        d->width = layout.width;
        d->height = layout.height;
        d->refresh_hz = 60;
        d->scale = 1.0f;
    }
    return count;
}

int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap) {
    (void)width; (void)height; (void)fps; (void)scale;
    if (out_name && out_cap > 0) out_name[0] = '\0';
    fprintf(stderr, "[capture] virtual displays are not supported on Xorg\n");
    return -1;
}

int tr_capture_remove_headless(const char *name) {
    (void)name;
    return -1;
}

/* Wake a blanked screen (DPMS / screensaver) when a viewer connects. */
static void wake_screen(Display *dpy) {
    if (!dpy) return;
    XResetScreenSaver(dpy);
    XFlush(dpy);
}

/* ----------------------------------------------------------------- slots */

static void slot_free(tr_capture_t *cap, x11_slot_t *s) {
    if (s->img) {
        if (s->shm_attached) {
            XShmDetach(cap->dpy, &s->shm);
            XSync(cap->dpy, False);
            s->shm_attached = false;
        }
        if (cap->use_shm) {
            /* XDestroyImage would free() the shm address: detach data first. */
            s->img->data = NULL;
        }
        XDestroyImage(s->img);
        s->img = NULL;
    }
    if (cap->use_shm && s->shm.shmaddr && s->shm.shmaddr != (char *)-1) {
        shmdt(s->shm.shmaddr);
    }
    if (!cap->use_shm) {
        free(s->data);
    }
    memset(s, 0, sizeof(*s));
    s->shm.shmid = -1;
}

static void slots_free_all(tr_capture_t *cap) {
    for (int i = 0; i < TR_X11_SLOTS; ++i) {
        slot_free(cap, &cap->slots[i]);
    }
}

static bool slot_alloc(tr_capture_t *cap, x11_slot_t *s, int w, int h) {
    memset(s, 0, sizeof(*s));
    s->shm.shmid = -1;
    int scr = DefaultScreen(cap->dpy);
    Visual *vis = DefaultVisual(cap->dpy, scr);
    int depth = DefaultDepth(cap->dpy, scr);

    if (cap->use_shm) {
        s->img = XShmCreateImage(cap->dpy, vis, (unsigned)depth, ZPixmap, NULL, &s->shm,
                                 (unsigned)w, (unsigned)h);
        if (!s->img) return false;
        size_t size = (size_t)s->img->bytes_per_line * (size_t)s->img->height;
        s->shm.shmid = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
        if (s->shm.shmid < 0) {
            XDestroyImage(s->img);
            s->img = NULL;
            return false;
        }
        s->shm.shmaddr = s->img->data = (char *)shmat(s->shm.shmid, NULL, 0);
        /* Mark for removal now: freed automatically once everyone detaches. */
        shmctl(s->shm.shmid, IPC_RMID, NULL);
        if (s->shm.shmaddr == (char *)-1) {
            s->img->data = NULL;
            XDestroyImage(s->img);
            s->img = NULL;
            return false;
        }
        s->shm.readOnly = False;
        if (!XShmAttach(cap->dpy, &s->shm)) {
            shmdt(s->shm.shmaddr);
            s->img->data = NULL;
            XDestroyImage(s->img);
            s->img = NULL;
            return false;
        }
        XSync(cap->dpy, False);
        s->shm_attached = true;
        s->data = (uint8_t *)s->img->data;
        s->stride = (uint32_t)s->img->bytes_per_line;
        s->size = size;
    } else {
        s->stride = (uint32_t)w * 4U;
        s->size = (size_t)s->stride * (size_t)h;
        s->data = (uint8_t *)malloc(s->size);
        if (!s->data) return false;
    }
    s->width = (uint32_t)w;
    s->height = (uint32_t)h;
    return true;
}

static bool slots_ensure(tr_capture_t *cap) {
    bool ok = true;
    for (int i = 0; i < TR_X11_SLOTS; ++i) {
        x11_slot_t *s = &cap->slots[i];
        if (s->width == (uint32_t)cap->mon.width && s->height == (uint32_t)cap->mon.height &&
            s->data) {
            continue;
        }
        slot_free(cap, s);
        if (!slot_alloc(cap, s, cap->mon.width, cap->mon.height)) {
            ok = false;
        }
    }
    return ok;
}

static bool check_pixel_format(XImage *img) {
    return img && img->bits_per_pixel == 32 &&
           img->red_mask == 0xff0000UL && img->green_mask == 0x00ff00UL &&
           img->blue_mask == 0x0000ffUL && img->byte_order == LSBFirst;
}

/* Grab the monitor rectangle into a slot. Returns false on X failure. */
static bool slot_grab(tr_capture_t *cap, x11_slot_t *s) {
    s->valid = false;
    if (cap->use_shm) {
        if (!XShmGetImage(cap->dpy, cap->root, s->img, cap->mon.x, cap->mon.y, AllPlanes)) {
            return false;
        }
        if (!check_pixel_format(s->img)) return false;
    } else {
        XImage *img = XGetImage(cap->dpy, cap->root, cap->mon.x, cap->mon.y,
                                (unsigned)cap->mon.width, (unsigned)cap->mon.height,
                                AllPlanes, ZPixmap);
        if (!img) return false;
        if (!check_pixel_format(img) || (uint32_t)img->width != s->width ||
            (uint32_t)img->height != s->height) {
            XDestroyImage(img);
            return false;
        }
        for (uint32_t y = 0; y < s->height; ++y) {
            memcpy(s->data + (size_t)y * s->stride,
                   img->data + (size_t)y * (size_t)img->bytes_per_line, s->stride);
        }
        XDestroyImage(img);
    }
    s->valid = true;
    return true;
}

/* Alpha-blend the current cursor (XFixes, premultiplied ARGB) into the slot. */
static void slot_overlay_cursor(tr_capture_t *cap, x11_slot_t *s) {
    XFixesCursorImage *ci = XFixesGetCursorImage(cap->dpy);
    if (!ci) return;
    int ox = ci->x - ci->xhot - cap->mon.x;
    int oy = ci->y - ci->yhot - cap->mon.y;
    for (int cy = 0; cy < ci->height; ++cy) {
        int py = oy + cy;
        if (py < 0 || py >= (int)s->height) continue;
        uint8_t *row = s->data + (size_t)py * s->stride;
        for (int cx = 0; cx < ci->width; ++cx) {
            int px = ox + cx;
            if (px < 0 || px >= (int)s->width) continue;
            uint32_t argb = (uint32_t)ci->pixels[(size_t)cy * (size_t)ci->width + (size_t)cx];
            uint32_t a = argb >> 24;
            if (a == 0) continue;
            uint8_t *d = row + (size_t)px * 4U;
            uint32_t inv = 255U - a;
            d[0] = (uint8_t)((argb & 0xffU) + (d[0] * inv + 127U) / 255U);
            d[1] = (uint8_t)(((argb >> 8) & 0xffU) + (d[1] * inv + 127U) / 255U);
            d[2] = (uint8_t)(((argb >> 16) & 0xffU) + (d[2] * inv + 127U) / 255U);
        }
    }
    XFree(ci);
}

static bool slots_equal(const x11_slot_t *a, const x11_slot_t *b) {
    if (!a->valid || !b->valid || a->width != b->width || a->height != b->height ||
        a->stride != b->stride) {
        return false;
    }
    return memcmp(a->data, b->data, a->size) == 0;
}

/* ------------------------------------------------------------ X lifecycle */

static bool open_x(tr_capture_t *cap) {
    cap->dpy = tr_x11_open_for(cap->display_id);
    if (!cap->dpy) {
        fprintf(stderr, "[capture] cannot open X display for %s (DISPLAY=%s)\n",
                cap->display_id[0] ? cap->display_id : "the desktop",
                getenv("DISPLAY") ? getenv("DISPLAY") : "unset");
        return false;
    }
    cap->root = DefaultRootWindow(cap->dpy);
    if (!tr_x11_find_monitor(cap->dpy, cap->display_id, &cap->mon)) {
        fprintf(stderr, "[capture] no monitors found\n");
        tr_x11_close(cap->dpy);
        cap->dpy = NULL;
        return false;
    }

    int major = 0, minor = 0;
    Bool pixmaps = False;
    cap->use_shm = XShmQueryVersion(cap->dpy, &major, &minor, &pixmaps) ? true : false;

    int err_base = 0;
    cap->damage_ok = XDamageQueryExtension(cap->dpy, &cap->damage_ev_base, &err_base) ? true : false;
    if (cap->damage_ok) {
        cap->damage = XDamageCreate(cap->dpy, cap->root, XDamageReportNonEmpty);
        if (!cap->damage) cap->damage_ok = false;
    }
    cap->continuous = !cap->damage_ok;

    int xf_ev = 0, xf_err = 0;
    if (!XFixesQueryExtension(cap->dpy, &xf_ev, &xf_err)) {
        fprintf(stderr, "[capture] XFixes missing: cursor overlay disabled\n");
    }

    int rr_err = 0;
    if (XRRQueryExtension(cap->dpy, &cap->randr_ev_base, &rr_err)) {
        XRRSelectInput(cap->dpy, cap->root, RRScreenChangeNotifyMask);
    } else {
        cap->randr_ev_base = -1;
    }

    bool probe_ok = slots_ensure(cap) && slot_grab(cap, &cap->slots[0]);
    if (!probe_ok && cap->use_shm) {
        /* MIT-SHM unusable (e.g. remote X server): fall back to XGetImage. */
        fprintf(stderr, "[capture] XShmGetImage probe failed, falling back to XGetImage\n");
        slots_free_all(cap);
        cap->use_shm = false;
        probe_ok = slots_ensure(cap) && slot_grab(cap, &cap->slots[0]);
    }
    if (!probe_ok) {
        fprintf(stderr, "[capture] cannot grab %dx%d (need 24/32-bit TrueColor)\n",
                cap->mon.width, cap->mon.height);
        return false;
    }
    cap->slots[0].valid = false;
    wake_screen(cap->dpy);
    XSync(cap->dpy, False);
    fprintf(stderr, "[capture] x11 %s %dx%d+%d+%d @%dHz shm=%d damage=%d\n",
            cap->mon.name, cap->mon.width, cap->mon.height, cap->mon.x, cap->mon.y,
            cap->mon.refresh_hz, cap->use_shm ? 1 : 0, cap->damage_ok ? 1 : 0);
    return true;
}

static void close_x(tr_capture_t *cap) {
    if (!cap->dpy) return;
    bool lost = tr_x11_lost(cap->dpy);
    if (lost) {
        /* The server is gone: nothing to detach there, just free our side. */
        for (int i = 0; i < TR_X11_SLOTS; ++i) cap->slots[i].shm_attached = false;
    }
    slots_free_all(cap);
    if (cap->damage && !lost) XDamageDestroy(cap->dpy, cap->damage);
    cap->damage = 0;
    tr_x11_close(cap->dpy);
    cap->dpy = NULL;
}

/* -------------------------------------------------------------- mailbox */

static void emit_slot(tr_capture_t *cap, int idx, bool is_settle, int64_t pts_us) {
    if (!cap->on_frame || idx < 0 || idx >= TR_X11_SLOTS) return;
    x11_slot_t *s = &cap->slots[idx];
    if (!s->valid || !s->data) return;
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width = s->width;
    f.height = s->height;
    f.stride = s->stride;
    f.drm_format = TR_DRM_FORMAT_XRGB8888;
    f.dmabuf_fd = -1;
    f.shm_data = s->data;
    f.shm_size = s->size;
    f.pts_us = pts_us;
    f.is_dmabuf = false;
    f.is_settle = is_settle;
    cap->on_frame(&f, cap->userdata);
}

static void *encode_worker_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;
    pthread_mutex_lock(&cap->mb_mu);
    for (;;) {
        while (!cap->mb_stop && !cap->mb_has_new) {
            pthread_cond_wait(&cap->mb_cv, &cap->mb_mu);
        }
        if (cap->mb_stop) break;
        int idx = cap->mb_idx;
        bool is_settle = cap->mb_is_settle;
        int64_t pts = cap->mb_pts_us;
        cap->mb_has_new = false;
        cap->worker_idx = idx;
        pthread_mutex_unlock(&cap->mb_mu);

        emit_slot(cap, idx, is_settle, pts);

        pthread_mutex_lock(&cap->mb_mu);
        cap->worker_idx = -1;
        pthread_cond_broadcast(&cap->mb_cv);
    }
    cap->worker_idx = -1;
    pthread_mutex_unlock(&cap->mb_mu);
    return NULL;
}

static void stop_encode_worker(tr_capture_t *cap) {
    if (!cap->worker_started) return;
    pthread_mutex_lock(&cap->mb_mu);
    cap->mb_stop = true;
    pthread_cond_broadcast(&cap->mb_cv);
    pthread_mutex_unlock(&cap->mb_mu);
    pthread_join(cap->worker_thread, NULL);
    cap->worker_started = false;
}

/* Wait until no slot is in use by the worker or published (before realloc). */
static void mailbox_reset_and_wait(tr_capture_t *cap) {
    pthread_mutex_lock(&cap->mb_mu);
    cap->mb_has_new = false;
    cap->mb_has_frame = false;
    cap->mb_idx = -1;
    while (cap->worker_idx >= 0 && !cap->mb_stop) {
        pthread_cond_wait(&cap->mb_cv, &cap->mb_mu);
    }
    pthread_mutex_unlock(&cap->mb_mu);
}

/* ------------------------------------------------------------ capture loop */

static bool handle_x_events(tr_capture_t *cap, bool *geometry_changed) {
    bool damaged = false;
    while (XPending(cap->dpy) > 0) {
        XEvent ev;
        XNextEvent(cap->dpy, &ev);
        if (cap->damage_ok && ev.type == cap->damage_ev_base + XDamageNotify) {
            damaged = true;
        } else if (cap->randr_ev_base >= 0 &&
                   ev.type == cap->randr_ev_base + RRScreenChangeNotify) {
            XRRUpdateConfiguration(&ev);
            *geometry_changed = true;
        }
    }
    if (damaged) {
        XDamageSubtract(cap->dpy, cap->damage, None, None);
    }
    return damaged;
}

static void *capture_thread_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;

    if (!open_x(cap)) {
        close_x(cap);
        atomic_store(&cap->active, false);
        return NULL;
    }

    pthread_mutex_lock(&cap->mb_mu);
    cap->mb_stop = false;
    cap->mb_has_frame = false;
    cap->mb_has_new = false;
    cap->mb_is_settle = false;
    cap->mb_idx = -1;
    cap->worker_idx = -1;
    pthread_mutex_unlock(&cap->mb_mu);

    if (pthread_create(&cap->worker_thread, NULL, encode_worker_main, cap) != 0) {
        close_x(cap);
        atomic_store(&cap->active, false);
        return NULL;
    }
    cap->worker_started = true;

    int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    const int64_t frame_interval_us = 1000000LL / (int64_t)fps;
    int64_t next_capture_us = 0;
    int64_t next_safety_us = 0;
    int64_t last_emit_us = 0;
    int settle_remaining = 0;
    bool has_any_frame = false;
    bool pending = true;  /* a grab is wanted */
    int fail_streak = 0;
    const int xfd = ConnectionNumber(cap->dpy);

    while (!atomic_load(&cap->stop_req)) {
        if (tr_x11_lost(cap->dpy)) {
            fprintf(stderr, "[capture] %s went away\n", cap->display_id);
            break;
        }
        bool geometry_changed = false;
        if (handle_x_events(cap, &geometry_changed)) {
            pending = true;
        }
        if (geometry_changed) {
            tr_x11_monitor_t m;
            if (tr_x11_find_monitor(cap->dpy, cap->display_id, &m) &&
                (m.width != cap->mon.width || m.height != cap->mon.height ||
                 m.x != cap->mon.x || m.y != cap->mon.y)) {
                fprintf(stderr, "[capture] monitor changed to %dx%d+%d+%d\n",
                        m.width, m.height, m.x, m.y);
                mailbox_reset_and_wait(cap);
                cap->mon = m;
                if (!slots_ensure(cap)) break;
                has_any_frame = false;
            }
            pending = true;
        }
        if (atomic_exchange(&cap->cursor_dirty, false)) {
            pending = true;
        }
        if (atomic_exchange(&cap->settle_req, false)) {
            settle_remaining = TR_SETTLE_STEPS;
            last_emit_us = mono_us() - (int64_t)k_settle_intervals_ms[0] * 1000LL;
        }

        const bool show_cursor = atomic_load(&cap->show_cursor);
        const bool continuous = cap->continuous || show_cursor;
        int64_t now = mono_us();
        bool safety = (!continuous && now >= next_safety_us);
        bool want = pending || continuous || safety;

        if (want && now >= next_capture_us) {
            int published = -1, busy = -1;
            pthread_mutex_lock(&cap->mb_mu);
            published = cap->mb_idx;
            busy = cap->worker_idx;
            pthread_mutex_unlock(&cap->mb_mu);
            int idx = -1;
            for (int i = 0; i < TR_X11_SLOTS; ++i) {
                if (i != published && i != busy) {
                    idx = i;
                    break;
                }
            }
            if (idx >= 0) {
                x11_slot_t *s = &cap->slots[idx];
                bool was_safety_only = safety && !pending;
                if (slot_grab(cap, s)) {
                    fail_streak = 0;
                    if (show_cursor) slot_overlay_cursor(cap, s);
                    bool same = (published >= 0) && slots_equal(s, &cap->slots[published]);
                    if (!same) {
                        if (was_safety_only && has_any_frame && !cap->continuous) {
                            /* Damage may simply not have been read yet: sync and look. */
                            bool geo = false;
                            XSync(cap->dpy, False);
                            if (!handle_x_events(cap, &geo)) {
                                fprintf(stderr, "[capture] damage events missed a change: "
                                                "switching to continuous capture\n");
                                cap->continuous = true;
                            }
                        }
                        int64_t t = mono_us();
                        pthread_mutex_lock(&cap->mb_mu);
                        cap->mb_idx = idx;
                        cap->mb_pts_us = t;
                        cap->mb_has_frame = true;
                        cap->mb_has_new = true;
                        cap->mb_is_settle = false;
                        pthread_cond_signal(&cap->mb_cv);
                        pthread_mutex_unlock(&cap->mb_mu);
                        has_any_frame = true;
                        last_emit_us = t;
                        settle_remaining = TR_SETTLE_STEPS;
                    }
                    pending = false;
                } else {
                    /* Geometry changed under us or the server refused the grab. */
                    if (++fail_streak >= 50) {
                        fprintf(stderr, "[capture] repeated grab failures, stopping\n");
                        break;
                    }
                    tr_x11_monitor_t m;
                    if (tr_x11_find_monitor(cap->dpy, cap->display_id, &m)) {
                        mailbox_reset_and_wait(cap);
                        cap->mon = m;
                        if (!slots_ensure(cap)) break;
                        has_any_frame = false;
                    }
                }
                next_capture_us = now + frame_interval_us;
                next_safety_us = now + TR_SAFETY_POLL_US;
            }
        }

        /* Settle refinement: re-emit the last frame a few times after motion stops. */
        now = mono_us();
        if (settle_remaining > 0 && has_any_frame) {
            int si = TR_SETTLE_STEPS - settle_remaining;
            if (si < 0) si = 0;
            if (si >= TR_SETTLE_STEPS) si = TR_SETTLE_STEPS - 1;
            if (now >= last_emit_us + (int64_t)k_settle_intervals_ms[si] * 1000LL) {
                pthread_mutex_lock(&cap->mb_mu);
                if (cap->mb_has_frame && !cap->mb_has_new && cap->worker_idx < 0) {
                    cap->mb_is_settle = true;
                    cap->mb_pts_us = now;
                    cap->mb_has_new = true;
                    pthread_cond_signal(&cap->mb_cv);
                }
                pthread_mutex_unlock(&cap->mb_mu);
                settle_remaining--;
                last_emit_us = now;
            }
        }

        /* Sleep until the next thing to do. */
        int64_t wake_at = now + 250000LL;
        if ((pending || continuous) && next_capture_us < wake_at) wake_at = next_capture_us;
        if (!continuous && next_safety_us < wake_at) wake_at = next_safety_us;
        if (settle_remaining > 0 && has_any_frame) {
            int si = TR_SETTLE_STEPS - settle_remaining;
            if (si < 0) si = 0;
            if (si >= TR_SETTLE_STEPS) si = TR_SETTLE_STEPS - 1;
            int64_t due = last_emit_us + (int64_t)k_settle_intervals_ms[si] * 1000LL;
            if (due < wake_at) wake_at = due;
        }
        int timeout_ms = 0;
        if (wake_at > now) {
            int64_t d = (wake_at - now + 999LL) / 1000LL;
            timeout_ms = d > 250 ? 250 : (int)d;
        }
        if (XPending(cap->dpy) > 0) timeout_ms = 0;

        struct pollfd pfds[2];
        pfds[0].fd = xfd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = cap->wake_fd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int prc = poll(pfds, 2, timeout_ms);
        if (prc < 0 && errno != EINTR) break;
        if (prc > 0 && (pfds[0].revents & (POLLERR | POLLHUP))) {
            fprintf(stderr, "[capture] X connection closed\n");
            break;
        }
        if (prc > 0 && (pfds[1].revents & POLLIN)) {
            uint64_t v = 0;
            ssize_t ign = read(cap->wake_fd, &v, sizeof(v));
            (void)ign;
        }
    }

    stop_encode_worker(cap);
    close_x(cap);
    atomic_store(&cap->active, false);
    return NULL;
}

static void wake_capture_thread(tr_capture_t *cap) {
    if (cap && cap->wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ign = write(cap->wake_fd, &one, sizeof(one));
        (void)ign;
    }
}

/* ------------------------------------------------------------ public API */

tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, tr_cursor_cb on_cursor,
                                void *userdata) {
    if (!on_frame) return NULL;
    tr_capture_t *cap = (tr_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) return NULL;
    for (int i = 0; i < TR_X11_SLOTS; ++i) cap->slots[i].shm.shmid = -1;
    cap->mb_idx = -1;
    cap->worker_idx = -1;
    pthread_mutex_init(&cap->mb_mu, NULL);
    pthread_cond_init(&cap->mb_cv, NULL);
    cap->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (cap->wake_fd < 0) {
        pthread_cond_destroy(&cap->mb_cv);
        pthread_mutex_destroy(&cap->mb_mu);
        free(cap);
        return NULL;
    }
    if (display_id && display_id[0]) {
        snprintf(cap->display_id, sizeof(cap->display_id), "%s", display_id);
    }
    if (tr_grid_is_id(cap->display_id)) {
        cap->grid = tr_grid_capture_create(target_fps, on_frame, userdata);
        if (!cap->grid) {
            close(cap->wake_fd);
            pthread_cond_destroy(&cap->mb_cv);
            pthread_mutex_destroy(&cap->mb_mu);
            free(cap);
            return NULL;
        }
    }
    cap->target_fps = target_fps > 0 ? target_fps : 60;
    cap->on_frame = on_frame;
    cap->on_cursor = on_cursor;
    cap->userdata = userdata;
    atomic_init(&cap->active, false);
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->settle_req, false);
    atomic_init(&cap->show_cursor, false);
    atomic_init(&cap->cursor_dirty, false);
    return cap;
}

int tr_capture_start(tr_capture_t *cap) {
    if (!cap || cap->started) return -1;
    if (cap->grid) {
        if (tr_grid_capture_start(cap->grid) != 0) return -1;
        atomic_store(&cap->active, true);
        cap->started = true;
        return 0;
    }
    atomic_store(&cap->stop_req, false);
    atomic_store(&cap->active, true);
    if (pthread_create(&cap->thread, NULL, capture_thread_main, cap) != 0) {
        atomic_store(&cap->active, false);
        return -1;
    }
    cap->started = true;
    return 0;
}

void tr_capture_stop(tr_capture_t *cap) {
    if (!cap || !cap->started) return;
    if (cap->grid) {
        tr_grid_capture_stop(cap->grid);
        atomic_store(&cap->active, false);
        cap->started = false;
        return;
    }
    atomic_store(&cap->stop_req, true);
    atomic_store(&cap->active, false);
    wake_capture_thread(cap);
    pthread_join(cap->thread, NULL);
    cap->started = false;
}

void tr_capture_set_show_cursor(tr_capture_t *cap, bool show) {
    if (!cap) return;
    if (cap->grid) {
        tr_grid_capture_set_show_cursor(cap->grid, show);
        return;
    }
    if (atomic_exchange(&cap->show_cursor, show) != show) {
        atomic_store(&cap->cursor_dirty, true);
        wake_capture_thread(cap);
    }
}

void tr_capture_disable_dmabuf(tr_capture_t *cap) {
    (void)cap; /* X11 capture is always CPU (shm) */
}

void tr_capture_request_settle(tr_capture_t *cap) {
    if (!cap) return;
    if (cap->grid) {
        tr_grid_capture_request_settle(cap->grid);
        return;
    }
    atomic_store(&cap->settle_req, true);
    wake_capture_thread(cap);
}

void tr_capture_destroy(tr_capture_t *cap) {
    if (!cap) return;
    tr_capture_stop(cap);
    if (cap->grid) {
        tr_grid_capture_destroy(cap->grid);
        cap->grid = NULL;
    }
    if (cap->wake_fd >= 0) {
        close(cap->wake_fd);
        cap->wake_fd = -1;
    }
    pthread_cond_destroy(&cap->mb_cv);
    pthread_mutex_destroy(&cap->mb_mu);
    free(cap);
}
