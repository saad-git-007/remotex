#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* RemoteX: "All displays" capture for Xorg (see tr_capture_grid.h). */

#include "tr_capture_grid.h"

#include "x11/tr_x11.h"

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

#define GRID_BUFS 3
#define GRID_SETTLE_STEPS 6
#define GRID_SAFETY_US 1000000LL   /* re-read every tile this often, in case damage was missed */
#define GRID_BACKGROUND 0x00111827u
#define GRID_LOST 0x00374151u

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')

static const int k_settle_ms[GRID_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

typedef struct {
    int x, y;            /* where the cursor image was drawn, on the display */
    unsigned long serial;
    bool visible;
} grid_cursor_t;

typedef struct {
    Display *dpy;
    Window root;
    tr_x11_monitor_t mon;   /* the area of its server this tile shows */
    int w, h;               /* what is grabbed: the tile, cut to the monitor */
    bool use_shm;
    XImage *img;
    XShmSegmentInfo shm;
    bool shm_attached;
    uint8_t *data;
    uint32_t stride;
    bool damage_ok;
    int damage_ev;
    Damage damage;
    bool fixes_ok;
    bool dirty;
    bool lost;
    uint64_t gen;           /* bumps whenever the picture changes */
    uint64_t sum;           /* checksum of the picture, when sum_ok */
    bool sum_ok;
    grid_cursor_t cursor;   /* the cursor as it is now */
    XFixesCursorImage *cursor_img;
} grid_src_t;

typedef struct {
    uint8_t *data;
    uint32_t stride;
    size_t size;
    uint64_t gen[TR_GRID_MAX];       /* the picture each tile holds; 0 = none */
    grid_cursor_t cursor[TR_GRID_MAX];
    bool valid;
} grid_buf_t;

struct tr_grid_capture {
    int fps;
    tr_frame_cb on_frame;
    void *userdata;

    pthread_t thread;
    bool started;
    atomic_bool stop_req;
    atomic_bool settle_req;
    atomic_bool show_cursor;
    atomic_bool cursor_dirty;
    int wake_fd;

    pthread_mutex_t layout_mu;
    tr_grid_layout_t layout;
    bool has_layout;

    /* capture thread only */
    grid_src_t src[TR_GRID_MAX];
    grid_buf_t bufs[GRID_BUFS];

    pthread_t worker;
    bool worker_started;
    pthread_mutex_t mb_mu;
    pthread_cond_t mb_cv;
    bool mb_stop;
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

/* ---------------------------------------------------------------- sources */

static void src_free_image(grid_src_t *s) {
    if (s->img) {
        if (s->shm_attached && s->dpy && !tr_x11_lost(s->dpy)) {
            XShmDetach(s->dpy, &s->shm);
            XSync(s->dpy, False);
        }
        s->shm_attached = false;
        if (s->use_shm) s->img->data = NULL;
        XDestroyImage(s->img);
        s->img = NULL;
    }
    if (s->use_shm && s->shm.shmaddr && s->shm.shmaddr != (char *)-1) shmdt(s->shm.shmaddr);
    if (!s->use_shm) free(s->data);
    s->shm.shmaddr = NULL;
    s->data = NULL;
}

static void src_close(grid_src_t *s) {
    src_free_image(s);
    if (s->cursor_img) {
        XFree(s->cursor_img);
        s->cursor_img = NULL;
    }
    if (s->dpy) {
        if (s->damage && !tr_x11_lost(s->dpy)) XDamageDestroy(s->dpy, s->damage);
        tr_x11_close(s->dpy);
    }
    s->dpy = NULL;
    s->damage = 0;
}

static bool pixel_format_ok(const XImage *img) {
    return img && img->bits_per_pixel == 32 && img->red_mask == 0xff0000UL && img->green_mask == 0x00ff00UL &&
           img->blue_mask == 0x0000ffUL && img->byte_order == LSBFirst;
}

static bool src_alloc_image(grid_src_t *s) {
    int scr = DefaultScreen(s->dpy);
    if (s->use_shm) {
        s->img = XShmCreateImage(s->dpy, DefaultVisual(s->dpy, scr), (unsigned)DefaultDepth(s->dpy, scr), ZPixmap,
                                 NULL, &s->shm, (unsigned)s->w, (unsigned)s->h);
        if (!s->img) return false;
        size_t size = (size_t)s->img->bytes_per_line * (size_t)s->img->height;
        s->shm.shmid = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
        if (s->shm.shmid < 0) return false;
        s->shm.shmaddr = s->img->data = (char *)shmat(s->shm.shmid, NULL, 0);
        shmctl(s->shm.shmid, IPC_RMID, NULL);
        if (s->shm.shmaddr == (char *)-1) {
            s->img->data = NULL;
            return false;
        }
        s->shm.readOnly = False;
        if (!XShmAttach(s->dpy, &s->shm)) return false;
        XSync(s->dpy, False);
        s->shm_attached = true;
        s->data = (uint8_t *)s->img->data;
        s->stride = (uint32_t)s->img->bytes_per_line;
    } else {
        s->stride = (uint32_t)s->w * 4u;
        s->data = (uint8_t *)malloc((size_t)s->stride * (size_t)s->h);
        if (!s->data) return false;
    }
    return true;
}

static bool src_grab(grid_src_t *s) {
    if (s->use_shm) {
        if (!XShmGetImage(s->dpy, s->root, s->img, s->mon.x, s->mon.y, AllPlanes)) return false;
        return pixel_format_ok(s->img);
    }
    XImage *img = XGetImage(s->dpy, s->root, s->mon.x, s->mon.y, (unsigned)s->w, (unsigned)s->h, AllPlanes,
                            ZPixmap);
    if (!img) return false;
    bool ok = pixel_format_ok(img) && img->width == s->w && img->height == s->h;
    for (int y = 0; ok && y < s->h; ++y) {
        memcpy(s->data + (size_t)y * s->stride, img->data + (size_t)y * (size_t)img->bytes_per_line,
               (size_t)s->w * 4u);
    }
    XDestroyImage(img);
    return ok;
}

static bool src_open(grid_src_t *s, const tr_grid_tile_t *t) {
    memset(s, 0, sizeof(*s));
    s->shm.shmid = -1;
    s->dpy = tr_x11_open_for(t->id);
    if (!s->dpy) return false;
    s->root = DefaultRootWindow(s->dpy);
    if (!tr_x11_find_monitor(s->dpy, t->id, &s->mon)) return false;
    s->w = s->mon.width < t->width ? s->mon.width : t->width;
    s->h = s->mon.height < t->height ? s->mon.height : t->height;
    if (s->w <= 0 || s->h <= 0) return false;
    int maj = 0, min = 0;
    Bool pixmaps = False;
    s->use_shm = XShmQueryVersion(s->dpy, &maj, &min, &pixmaps) ? true : false;
    if (!src_alloc_image(s) || !src_grab(s)) {
        /* MIT-SHM unusable: read the slow way. */
        src_free_image(s);
        s->use_shm = false;
        if (!src_alloc_image(s) || !src_grab(s)) return false;
    }
    int err = 0;
    s->damage_ok = XDamageQueryExtension(s->dpy, &s->damage_ev, &err) ? true : false;
    if (s->damage_ok) {
        s->damage = XDamageCreate(s->dpy, s->root, XDamageReportNonEmpty);
        s->damage_ok = s->damage != 0;
    }
    int fx = 0, fe = 0;
    s->fixes_ok = XFixesQueryExtension(s->dpy, &fx, &fe) ? true : false;
    XResetScreenSaver(s->dpy);
    XSync(s->dpy, False);
    s->gen = 1;
    return true;
}

static void src_mark_lost(grid_src_t *s, const char *id) {
    if (s->lost) return;
    fprintf(stderr, "[grid] %s went away\n", id);
    s->lost = true;
    s->gen++;
}

/* Reads a source's events. Returns true when its picture changed. */
static bool src_events(grid_src_t *s) {
    if (!s->dpy || s->lost) return false;
    bool damaged = false;
    while (!tr_x11_lost(s->dpy) && XPending(s->dpy) > 0) {
        XEvent ev;
        XNextEvent(s->dpy, &ev);
        if (s->damage_ok && ev.type == s->damage_ev + XDamageNotify) damaged = true;
    }
    if (damaged && !tr_x11_lost(s->dpy)) XDamageSubtract(s->dpy, s->damage, None, None);
    return damaged;
}

/* The cursor of one display, if it moved or changed shape. */
static bool src_cursor(grid_src_t *s) {
    if (!s->dpy || s->lost || !s->fixes_ok) return false;
    XFixesCursorImage *ci = XFixesGetCursorImage(s->dpy);
    if (!ci) return false;
    grid_cursor_t c = {ci->x - ci->xhot - s->mon.x, ci->y - ci->yhot - s->mon.y, ci->cursor_serial, true};
    bool changed = !s->cursor.visible || c.x != s->cursor.x || c.y != s->cursor.y || c.serial != s->cursor.serial;
    if (s->cursor_img) XFree(s->cursor_img);
    s->cursor_img = ci;
    s->cursor = c;
    return changed;
}

/* A quick checksum of a tile, to tell a real change from a re-read of the same picture. */
static uint64_t src_checksum(const grid_src_t *s) {
    uint64_t h = 1469598103934665603ULL;
    size_t words = (size_t)s->w * 4u / 8u;
    for (int y = 0; y < s->h; ++y) {
        const uint64_t *row = (const uint64_t *)(const void *)(s->data + (size_t)y * s->stride);
        for (size_t i = 0; i < words; ++i) h = (h ^ row[i]) * 1099511628211ULL;
    }
    return h;
}

/* ---------------------------------------------------------------- composing */

static void fill_rect(grid_buf_t *b, int x, int y, int w, int h, uint32_t px) {
    for (int r = 0; r < h; ++r) {
        uint32_t *row = (uint32_t *)(b->data + (size_t)(y + r) * b->stride) + x;
        for (int c = 0; c < w; ++c) row[c] = px;
    }
}

static void draw_cursor(grid_buf_t *b, const tr_grid_tile_t *t, const grid_src_t *s) {
    const XFixesCursorImage *ci = s->cursor_img;
    if (!ci) return;
    for (int cy = 0; cy < ci->height; ++cy) {
        int py = s->cursor.y + cy;
        if (py < 0 || py >= s->h) continue;
        uint8_t *row = b->data + (size_t)(t->y + py) * b->stride;
        for (int cx = 0; cx < ci->width; ++cx) {
            int px = s->cursor.x + cx;
            if (px < 0 || px >= s->w) continue;
            uint32_t argb = (uint32_t)ci->pixels[(size_t)cy * (size_t)ci->width + (size_t)cx];
            uint32_t a = argb >> 24;
            if (a == 0) continue;
            uint8_t *d = row + (size_t)(t->x + px) * 4u;
            uint32_t inv = 255u - a;
            d[0] = (uint8_t)((argb & 0xffu) + (d[0] * inv + 127u) / 255u);
            d[1] = (uint8_t)(((argb >> 8) & 0xffu) + (d[1] * inv + 127u) / 255u);
            d[2] = (uint8_t)(((argb >> 16) & 0xffu) + (d[2] * inv + 127u) / 255u);
        }
    }
}

static bool cursor_same(const grid_cursor_t *a, const grid_cursor_t *b) {
    return a->visible == b->visible && (!a->visible || (a->x == b->x && a->y == b->y && a->serial == b->serial));
}

/* Brings one buffer up to date, copying only the tiles that differ. */
static void compose(tr_grid_capture_t *g, grid_buf_t *b, bool show_cursor) {
    const tr_grid_layout_t *l = &g->layout;
    for (int i = 0; i < l->count; ++i) {
        const tr_grid_tile_t *t = &l->tiles[i];
        grid_src_t *s = &g->src[i];
        grid_cursor_t want = s->cursor;
        if (!show_cursor || s->lost) want.visible = false;
        if (b->gen[i] == s->gen && cursor_same(&b->cursor[i], &want)) continue;
        if (b->gen[i] == 0) {
            /* First use of this buffer: paint the cell's margins once. */
            fill_rect(b, t->cell_x, t->cell_y, t->cell_w, t->cell_h, GRID_BACKGROUND);
        }
        if (s->lost || !s->data) {
            fill_rect(b, t->x, t->y, t->width, t->height, GRID_LOST);
        } else {
            for (int y = 0; y < s->h; ++y) {
                memcpy(b->data + (size_t)(t->y + y) * b->stride + (size_t)t->x * 4u,
                       s->data + (size_t)y * s->stride, (size_t)s->w * 4u);
            }
            if (want.visible) draw_cursor(b, t, s);
        }
        b->gen[i] = s->gen;
        b->cursor[i] = want;
    }
    /* A three-display grid leaves its last cell empty. */
    if (l->count == 3 && !b->valid) fill_rect(b, l->width / 2, l->height / 2, l->width / 2, l->height / 2, GRID_BACKGROUND);
    b->valid = true;
}

/* ---------------------------------------------------------------- mailbox */

static void *worker_main(void *arg) {
    tr_grid_capture_t *g = (tr_grid_capture_t *)arg;
    pthread_mutex_lock(&g->mb_mu);
    for (;;) {
        while (!g->mb_stop && !g->mb_has_new) pthread_cond_wait(&g->mb_cv, &g->mb_mu);
        if (g->mb_stop) break;
        int idx = g->mb_idx;
        bool settle = g->mb_is_settle;
        int64_t pts = g->mb_pts_us;
        g->mb_has_new = false;
        g->worker_idx = idx;
        pthread_mutex_unlock(&g->mb_mu);

        grid_buf_t *b = &g->bufs[idx];
        tr_frame_t f;
        memset(&f, 0, sizeof(f));
        f.width = (uint32_t)g->layout.width;
        f.height = (uint32_t)g->layout.height;
        f.stride = b->stride;
        f.drm_format = TR_DRM_FORMAT_XRGB8888;
        f.dmabuf_fd = -1;
        f.shm_data = b->data;
        f.shm_size = b->size;
        f.pts_us = pts;
        f.is_settle = settle;
        g->on_frame(&f, g->userdata);

        pthread_mutex_lock(&g->mb_mu);
        g->worker_idx = -1;
        pthread_cond_broadcast(&g->mb_cv);
    }
    g->worker_idx = -1;
    pthread_mutex_unlock(&g->mb_mu);
    return NULL;
}

static void publish(tr_grid_capture_t *g, int idx, bool settle, int64_t pts) {
    pthread_mutex_lock(&g->mb_mu);
    g->mb_idx = idx;
    g->mb_pts_us = pts;
    g->mb_is_settle = settle;
    g->mb_has_new = true;
    pthread_cond_signal(&g->mb_cv);
    pthread_mutex_unlock(&g->mb_mu);
}

/* ---------------------------------------------------------------- thread */

static void close_all(tr_grid_capture_t *g) {
    for (int i = 0; i < TR_GRID_MAX; ++i) src_close(&g->src[i]);
    for (int i = 0; i < GRID_BUFS; ++i) {
        free(g->bufs[i].data);
        memset(&g->bufs[i], 0, sizeof(g->bufs[i]));
    }
}

static bool open_all(tr_grid_capture_t *g) {
    const tr_grid_layout_t *l = &g->layout;
    int opened = 0;
    for (int i = 0; i < l->count; ++i) {
        if (src_open(&g->src[i], &l->tiles[i])) {
            opened++;
        } else {
            src_close(&g->src[i]);
            fprintf(stderr, "[grid] cannot show %s\n", l->tiles[i].id);
            g->src[i].lost = true;
            g->src[i].gen = 1;
        }
    }
    if (opened == 0) return false;
    for (int i = 0; i < GRID_BUFS; ++i) {
        grid_buf_t *b = &g->bufs[i];
        b->stride = (uint32_t)l->width * 4u;
        b->size = (size_t)b->stride * (size_t)l->height;
        b->data = (uint8_t *)malloc(b->size);
        if (!b->data) return false;
    }
    fprintf(stderr, "[grid] %d displays, %dx%d\n", l->count, l->width, l->height);
    return true;
}

static void *capture_main(void *arg) {
    tr_grid_capture_t *g = (tr_grid_capture_t *)arg;
    if (!open_all(g)) {
        close_all(g);
        return NULL;
    }
    pthread_mutex_lock(&g->mb_mu);
    g->mb_stop = false;
    g->mb_has_new = false;
    g->mb_idx = -1;
    g->worker_idx = -1;
    pthread_mutex_unlock(&g->mb_mu);
    if (pthread_create(&g->worker, NULL, worker_main, g) != 0) {
        close_all(g);
        return NULL;
    }
    g->worker_started = true;

    const int64_t interval = 1000000LL / (g->fps > 0 ? g->fps : 30);
    const int n = g->layout.count;
    int64_t next_grab = 0, next_safety = mono_us() + GRID_SAFETY_US, last_emit = 0;
    bool pending = true, have_frame = false;
    int settle_left = 0;

    while (!atomic_load(&g->stop_req)) {
        for (int i = 0; i < n; ++i) {
            grid_src_t *s = &g->src[i];
            if (src_events(s)) {
                s->dirty = true;
                pending = true;
            }
            if (s->dpy && !s->lost && tr_x11_lost(s->dpy)) {
                src_mark_lost(s, g->layout.tiles[i].id);
                pending = true;
            }
        }
        if (atomic_exchange(&g->cursor_dirty, false)) pending = true;
        if (atomic_exchange(&g->settle_req, false)) {
            settle_left = GRID_SETTLE_STEPS;
            last_emit = mono_us() - (int64_t)k_settle_ms[0] * 1000LL;
        }
        const bool show_cursor = atomic_load(&g->show_cursor);
        int64_t now = mono_us();
        bool safety = now >= next_safety;

        if ((pending || show_cursor || safety) && now >= next_grab) {
            bool changed = false;
            for (int i = 0; i < n; ++i) {
                grid_src_t *s = &g->src[i];
                if (s->lost || !s->dpy) continue;
                if (s->dirty || safety || !s->damage_ok) {
                    bool damaged = s->dirty;
                    s->dirty = false;
                    if (src_grab(s)) {
                        if (damaged) {
                            s->gen++;
                            s->sum_ok = false;   /* checked on the next re-read */
                            changed = true;
                        } else {
                            /* A re-read: only a real change counts. */
                            uint64_t sum = src_checksum(s);
                            if (!s->sum_ok || sum != s->sum) {
                                if (s->sum_ok) {
                                    s->gen++;
                                    changed = true;
                                }
                                s->sum = sum;
                                s->sum_ok = true;
                            }
                        }
                    } else if (tr_x11_lost(s->dpy)) {
                        src_mark_lost(s, g->layout.tiles[i].id);
                        changed = true;
                    }
                }
                if (show_cursor && src_cursor(s)) changed = true;
            }
            if (safety) next_safety = now + GRID_SAFETY_US;
            if (changed || pending || !have_frame) {
                int published, busy, idx = -1;
                pthread_mutex_lock(&g->mb_mu);
                published = g->mb_idx;
                busy = g->worker_idx;
                pthread_mutex_unlock(&g->mb_mu);
                for (int i = 0; i < GRID_BUFS && idx < 0; ++i) {
                    if (i != published && i != busy) idx = i;
                }
                if (idx >= 0) {
                    compose(g, &g->bufs[idx], show_cursor);
                    int64_t t = mono_us();
                    publish(g, idx, false, t);
                    have_frame = true;
                    last_emit = t;
                    settle_left = GRID_SETTLE_STEPS;
                    pending = false;
                }
            }
            next_grab = now + interval;
        }

        /* Settle: re-send the last frame a few times once things stop moving. */
        now = mono_us();
        if (settle_left > 0 && have_frame) {
            int si = GRID_SETTLE_STEPS - settle_left;
            if (now >= last_emit + (int64_t)k_settle_ms[si] * 1000LL) {
                pthread_mutex_lock(&g->mb_mu);
                if (!g->mb_has_new && g->worker_idx < 0 && g->mb_idx >= 0) {
                    g->mb_is_settle = true;
                    g->mb_pts_us = now;
                    g->mb_has_new = true;
                    pthread_cond_signal(&g->mb_cv);
                }
                pthread_mutex_unlock(&g->mb_mu);
                settle_left--;
                last_emit = now;
            }
        }

        int64_t wake = now + 250000LL;
        if ((pending || show_cursor) && next_grab < wake) wake = next_grab;
        if (next_safety < wake) wake = next_safety;
        if (settle_left > 0 && have_frame) {
            int64_t due = last_emit + (int64_t)k_settle_ms[GRID_SETTLE_STEPS - settle_left] * 1000LL;
            if (due < wake) wake = due;
        }
        int timeout = wake > now ? (int)((wake - now + 999) / 1000) : 0;
        if (timeout > 250) timeout = 250;

        struct pollfd pfd[TR_GRID_MAX + 1];
        int map[TR_GRID_MAX + 1];
        int np = 0;
        for (int i = 0; i < n; ++i) {
            grid_src_t *s = &g->src[i];
            if (!s->dpy || s->lost) continue;
            if (XPending(s->dpy) > 0) timeout = 0;
            pfd[np].fd = ConnectionNumber(s->dpy);
            pfd[np].events = POLLIN;
            pfd[np].revents = 0;
            map[np++] = i;
        }
        pfd[np].fd = g->wake_fd;
        pfd[np].events = POLLIN;
        pfd[np].revents = 0;
        int rc = poll(pfd, (nfds_t)np + 1, timeout);
        if (rc < 0 && errno != EINTR) break;
        for (int k = 0; rc > 0 && k < np; ++k) {
            if (pfd[k].revents & (POLLERR | POLLHUP)) {
                src_mark_lost(&g->src[map[k]], g->layout.tiles[map[k]].id);
                pending = true;
            }
        }
        if (rc > 0 && (pfd[np].revents & POLLIN)) {
            uint64_t v;
            ssize_t ign = read(g->wake_fd, &v, sizeof(v));
            (void)ign;
        }
        bool any = false;
        for (int i = 0; i < n; ++i) any = any || !g->src[i].lost;
        if (!any) {
            fprintf(stderr, "[grid] no displays left\n");
            break;
        }
    }

    if (g->worker_started) {
        pthread_mutex_lock(&g->mb_mu);
        g->mb_stop = true;
        pthread_cond_broadcast(&g->mb_cv);
        pthread_mutex_unlock(&g->mb_mu);
        pthread_join(g->worker, NULL);
        g->worker_started = false;
    }
    close_all(g);
    return NULL;
}

/* ---------------------------------------------------------------- API */

tr_grid_capture_t *tr_grid_capture_create(int target_fps, tr_frame_cb on_frame, void *userdata) {
    if (!on_frame) return NULL;
    tr_grid_capture_t *g = (tr_grid_capture_t *)calloc(1, sizeof(*g));
    if (!g) return NULL;
    g->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g->wake_fd < 0) {
        free(g);
        return NULL;
    }
    g->fps = target_fps > 0 ? target_fps : 30;
    g->on_frame = on_frame;
    g->userdata = userdata;
    g->mb_idx = -1;
    g->worker_idx = -1;
    pthread_mutex_init(&g->mb_mu, NULL);
    pthread_cond_init(&g->mb_cv, NULL);
    pthread_mutex_init(&g->layout_mu, NULL);
    atomic_init(&g->stop_req, false);
    atomic_init(&g->settle_req, false);
    atomic_init(&g->show_cursor, false);
    atomic_init(&g->cursor_dirty, false);
    return g;
}

int tr_grid_capture_start(tr_grid_capture_t *g) {
    if (!g || g->started) return -1;
    tr_grid_layout_t l;
    if (!tr_grid_layout_current(&l)) {
        fprintf(stderr, "[grid] needs at least two displays\n");
        return -1;
    }
    pthread_mutex_lock(&g->layout_mu);
    g->layout = l;
    g->has_layout = true;
    pthread_mutex_unlock(&g->layout_mu);
    atomic_store(&g->stop_req, false);
    if (pthread_create(&g->thread, NULL, capture_main, g) != 0) return -1;
    g->started = true;
    return 0;
}

static void wake(tr_grid_capture_t *g) {
    uint64_t one = 1;
    ssize_t ign = write(g->wake_fd, &one, sizeof(one));
    (void)ign;
}

void tr_grid_capture_stop(tr_grid_capture_t *g) {
    if (!g || !g->started) return;
    atomic_store(&g->stop_req, true);
    wake(g);
    pthread_join(g->thread, NULL);
    g->started = false;
}

void tr_grid_capture_set_show_cursor(tr_grid_capture_t *g, bool show) {
    if (!g) return;
    if (atomic_exchange(&g->show_cursor, show) != show) {
        atomic_store(&g->cursor_dirty, true);
        wake(g);
    }
}

void tr_grid_capture_request_settle(tr_grid_capture_t *g) {
    if (!g) return;
    atomic_store(&g->settle_req, true);
    wake(g);
}

bool tr_grid_capture_layout(tr_grid_capture_t *g, tr_grid_layout_t *out) {
    if (!g || !out) return false;
    pthread_mutex_lock(&g->layout_mu);
    bool ok = g->has_layout;
    if (ok) *out = g->layout;
    pthread_mutex_unlock(&g->layout_mu);
    return ok;
}

void tr_grid_capture_destroy(tr_grid_capture_t *g) {
    if (!g) return;
    tr_grid_capture_stop(g);
    close(g->wake_fd);
    pthread_cond_destroy(&g->mb_cv);
    pthread_mutex_destroy(&g->mb_mu);
    pthread_mutex_destroy(&g->layout_mu);
    free(g);
}
