#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * RemoteX: Xorg window for the Hub panel (URL, QR code, devices).
 *
 * Replaces tr_panel_wayland.c + tr_panel_events.c in the X11 build. Drawing,
 * layout, state and actions are the shared panel code; this file only owns
 * the X11 window, the event loop and pointer/keyboard translation.
 */

#include "tr_panel_internal.h"
#include "x11/tr_x11.h"

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>

/* Linux evdev keycodes (X11 keycode = evdev + 8) */
#define TR_KEY_ESC       1
#define TR_KEY_1         2
#define TR_KEY_9         10
#define TR_KEY_0         11
#define TR_KEY_BACKSPACE 14
#define TR_KEY_Q         16
#define TR_KEY_R         19
#define TR_KEY_ENTER     28
#define TR_KEY_C         46
#define TR_KEY_F5        63
#define TR_KEY_KP7       71
#define TR_KEY_KP8       72
#define TR_KEY_KP9       73
#define TR_KEY_KP4       75
#define TR_KEY_KP5       76
#define TR_KEY_KP6       77
#define TR_KEY_KP1       79
#define TR_KEY_KP2       80
#define TR_KEY_KP3       81
#define TR_KEY_KP0       82
#define TR_KEY_KPENTER   96

typedef struct {
    Display *dpy;
    Window win;
    Visual *visual;
    int depth;
    Colormap cmap;
    bool own_cmap;
    GC gc;
    Cursor cur_default;
    Cursor cur_hand;
    Atom wm_delete;
    Atom net_moveresize;
    uint8_t *pixels;
    size_t pixels_cap;
} tr_x11_panel_t;

static tr_x11_panel_t g_x;
static volatile sig_atomic_t g_panel_stop = 0;

static void on_panel_signal(int sig) {
    (void)sig;
    g_panel_stop = 1;
}

static bool hit_is_interactive(tr_hit_t h) {
    return h.kind != TR_HIT_NONE && h.kind != TR_HIT_HEADER_DRAG;
}

static bool hit_equal(tr_hit_t a, tr_hit_t b) {
    return a.kind == b.kind && a.peer_index == b.peer_index;
}

static void update_cursor_shape(tr_wl_panel_t *p, bool pointer_hand) {
    if (!g_x.dpy || !g_x.win) return;
    if (p->cursor_is_pointer == pointer_hand) return;
    p->cursor_is_pointer = pointer_hand;
    XDefineCursor(g_x.dpy, g_x.win, pointer_hand ? g_x.cur_hand : g_x.cur_default);
}

/* ----------------------------------------------------------- input events */

static void on_motion(tr_wl_panel_t *p, double x, double y) {
    p->ptr_inside = true;
    p->ptr_x = x;
    p->ptr_y = y;
    tr_hit_t nh = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
    if (!hit_equal(nh, p->hovered)) {
        p->hovered = nh;
        update_cursor_shape(p, hit_is_interactive(nh));
        p->dirty = true;
    }
}

static void on_leave(tr_wl_panel_t *p) {
    p->ptr_inside = false;
    p->hovered = (tr_hit_t){ TR_HIT_NONE, -1 };
    p->pressed = (tr_hit_t){ TR_HIT_NONE, -1 };
    p->dirty = true;
}

/* Ask the window manager to move the frameless window (EWMH). */
static void begin_window_move(int root_x, int root_y) {
    if (!g_x.dpy || !g_x.win || g_x.net_moveresize == None) return;
    XUngrabPointer(g_x.dpy, CurrentTime);
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = g_x.win;
    ev.xclient.message_type = g_x.net_moveresize;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = root_x;
    ev.xclient.data.l[1] = root_y;
    ev.xclient.data.l[2] = 8; /* _NET_WM_MOVERESIZE_MOVE */
    ev.xclient.data.l[3] = Button1;
    ev.xclient.data.l[4] = 1; /* source: normal application */
    XSendEvent(g_x.dpy, DefaultRootWindow(g_x.dpy), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(g_x.dpy);
}

static void on_button(tr_wl_panel_t *p, bool pressed, int root_x, int root_y) {
    if (pressed) {
        tr_hit_t h = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        if (h.kind == TR_HIT_HEADER_DRAG && p->cfg.fuzz_steps == 0) {
            begin_window_move(root_x, root_y);
            return;
        }
        p->pressed = h;
        p->dirty = true;
    } else {
        tr_hit_t h = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        tr_hit_t was = p->pressed;
        p->pressed = (tr_hit_t){ TR_HIT_NONE, -1 };
        if (hit_equal(h, was) && h.kind != TR_HIT_NONE) {
            tr_panel_handle_click(p, h);
        }
        p->dirty = true;
    }
}

static void on_scroll(tr_wl_panel_t *p, double value) {
    double delta = value * 2.2;
    double max_sc = tr_panel_max_peers_scroll(&p->layout, p->state.peer_count);
    double ns = p->scroll_y + delta;
    if (ns < 0.0) ns = 0.0;
    if (ns > max_sc) ns = max_sc;
    if (fabs(ns - p->scroll_y) > 0.25) {
        p->scroll_y = ns;
        p->hovered = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        p->dirty = true;
    }
}

static int keycode_to_digit(uint32_t key) {
    if (key >= TR_KEY_1 && key <= TR_KEY_9) return (int)(key - TR_KEY_1 + 1);
    if (key == TR_KEY_0 || key == TR_KEY_KP0) return 0;
    if (key >= TR_KEY_KP1 && key <= TR_KEY_KP3) return (int)(key - TR_KEY_KP1 + 1);
    if (key >= TR_KEY_KP4 && key <= TR_KEY_KP6) return (int)(key - TR_KEY_KP4 + 4);
    if (key >= TR_KEY_KP7 && key <= TR_KEY_KP9) return (int)(key - TR_KEY_KP7 + 7);
    return -1;
}

/* key: evdev keycode; mods: X modifier state (ControlMask = 0x4, Mod4Mask = 0x40). */
static void on_key(tr_wl_panel_t *p, uint32_t key, uint32_t mods) {
    p->kbd_mods = mods;
    if (p->state.port_editing) {
        if (key == TR_KEY_ESC) {
            p->state.port_editing = false;
            p->state.port_err = false;
            p->dirty = true;
            return;
        }
        if (key == TR_KEY_ENTER || key == TR_KEY_KPENTER) {
            tr_panel_action_commit_port_edit(p);
            return;
        }
        if (key == TR_KEY_BACKSPACE) {
            size_t len = strlen(p->state.port_buf);
            if (len > 0) {
                p->state.port_buf[len - 1] = '\0';
                p->state.port_err = false;
                p->dirty = true;
            }
            return;
        }
        int digit = keycode_to_digit(key);
        if (digit >= 0) {
            size_t len = strlen(p->state.port_buf);
            if (len < 5) {
                p->state.port_buf[len] = (char)('0' + digit);
                p->state.port_buf[len + 1] = '\0';
                p->state.port_err = false;
                p->dirty = true;
            }
            return;
        }
    }

    bool ctrl_or_super = (mods & (ControlMask | Mod4Mask)) != 0;
    if (key == TR_KEY_ESC) {
        p->running = false;
    } else if (key == TR_KEY_C && ctrl_or_super) {
        if (p->state.share_tab == TR_TAB_DIRECT) {
            tr_panel_action_copy_direct_url(p);
        } else {
            tr_panel_action_copy_url(p);
        }
    } else if (key == TR_KEY_Q && ctrl_or_super) {
        p->running = false;
    } else if (key == TR_KEY_F5 || (key == TR_KEY_R && ctrl_or_super)) {
        tr_panel_refresh_live_state(&p->state, p->cfg.host_port, p->cfg.fuzz_steps > 0);
        tr_panel_start_peer_probe_async(p);
        tr_panel_relayout(p);
        p->last_refresh_ms = tr_panel_monotonic_ms();
        tr_panel_show_toast(p, "Devices refreshed", 1400);
    }
}

static void on_resize(tr_wl_panel_t *p, int width, int height) {
    if (width <= 0 || height <= 0) return;
    int nw = (width < TR_PANEL_MIN_W) ? TR_PANEL_MIN_W : (width > TR_PANEL_MAX_W ? TR_PANEL_MAX_W : width);
    int nh = (height < TR_PANEL_MIN_H) ? TR_PANEL_MIN_H : height;
    if (nw != p->width || nh != p->height) {
        p->width = nw;
        p->height = nh;
        tr_panel_relayout(p);
    }
}

/* --------------------------------------------------------------- fuzzing */

static uint64_t fuzz_next(uint64_t *s) {
    uint64_t x = *s ? *s : 0x9e3779b97f4a7c15ULL;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    return (*s = x) * 0x2545F4914F6CDD1DULL;
}

static void fuzz_click_rect(tr_wl_panel_t *p, tr_rect_t r) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    on_motion(p, r.x + r.w * 0.5, r.y + r.h * 0.5);
    on_button(p, true, 0, 0);
    on_button(p, false, 0, 0);
}

void tr_panel_fuzz_step(tr_wl_panel_t *p, uint64_t *rng) {
    uint64_t r = fuzz_next(rng);
    switch (r % 10U) {
    case 0:
        on_motion(p, (double)(fuzz_next(rng) % (uint64_t)(p->width > 0 ? p->width : 1)),
                  (double)(fuzz_next(rng) % (uint64_t)(p->height > 0 ? p->height : 1)));
        break;
    case 1:
        /* Press on close, drag away, release: must not close. */
        on_motion(p, p->layout.close_btn.x + p->layout.close_btn.w * 0.5,
                  p->layout.close_btn.y + p->layout.close_btn.h * 0.5);
        on_button(p, true, 0, 0);
        on_motion(p, 0, 0);
        on_button(p, false, 0, 0);
        break;
    case 2: fuzz_click_rect(p, (r & 16U) ? p->layout.tab_direct : p->layout.tab_tailscale); break;
    case 3:
        if (p->state.share_tab != TR_TAB_DIRECT) fuzz_click_rect(p, p->layout.tab_direct);
        fuzz_click_rect(p, p->layout.direct_toggle);
        break;
    case 4: {
        if (p->state.share_tab != TR_TAB_DIRECT) fuzz_click_rect(p, p->layout.tab_direct);
        if (!p->state.direct_enabled) fuzz_click_rect(p, p->layout.direct_toggle);
        if (p->state.direct_enabled) {
            tr_rect_t t[5] = { p->layout.direct_copy, p->layout.direct_qr,
                               p->layout.direct_rotate, p->layout.direct_addr,
                               p->layout.direct_port_pill };
            uint64_t pick = fuzz_next(rng) % 5U;
            fuzz_click_rect(p, t[pick]);
            if (pick == 4U && p->state.port_editing) {
                on_key(p, TR_KEY_BACKSPACE, 0);
                on_key(p, TR_KEY_1 + (uint32_t)(fuzz_next(rng) % 8U), 0);
                on_key(p, (r & 32U) ? TR_KEY_ENTER : TR_KEY_ESC, 0);
            }
        }
        break;
    }
    case 5:
        if (p->state.share_tab != TR_TAB_TAILSCALE) fuzz_click_rect(p, p->layout.tab_tailscale);
        fuzz_click_rect(p, (r & 16U) ? p->layout.copy_btn : p->layout.qr_badge);
        break;
    case 6:
        on_scroll(p, ((r & 16U) ? 1.0 : -1.0) * (double)(12 + (fuzz_next(rng) % 48U)));
        break;
    case 7:
        if (p->state.peer_count > 0) {
            tr_rect_t row = tr_panel_peer_row_rect(&p->layout, (size_t)(fuzz_next(rng) % p->state.peer_count), p->scroll_y);
            if (row.y >= p->layout.peers_card.y && row.y + row.h <= p->layout.peers_card.y + p->layout.peers_card.h) {
                tr_rect_t btn = tr_panel_peer_action_btn_rect(&row);
                fuzz_click_rect(p, (r & 16U) ? tr_panel_peer_name_hit_rect(&row, &btn) : btn);
            }
        }
        break;
    case 8:
        fuzz_click_rect(p, (r & 16U) ? p->layout.footer_version : p->layout.launch_login_hit);
        break;
    default: {
        uint64_t sub = fuzz_next(rng) % 3U;
        if (sub == 0) {
            on_resize(p,
                TR_PANEL_MIN_W + (int)(fuzz_next(rng) % (uint64_t)(TR_PANEL_MAX_W - TR_PANEL_MIN_W + 1)),
                TR_PANEL_MIN_H + (int)(fuzz_next(rng) % (uint64_t)(TR_PANEL_MAX_H - TR_PANEL_MIN_H + 1)));
        } else if (sub == 1) {
            on_key(p, TR_KEY_C, ControlMask);
            p->kbd_mods = 0;
        } else {
            on_key(p, TR_KEY_F5, 0);
        }
        break;
    }
    }
}

/* ------------------------------------------------------------- drawing */

static void draw_and_put(tr_wl_panel_t *p) {
    if (!p->configured || !g_x.dpy || !g_x.win) return;
    int phys_w = p->width * p->scale;
    int phys_h = p->height * p->scale;
    size_t stride = (size_t)phys_w * 4U;
    size_t need = stride * (size_t)phys_h;
    if (need > g_x.pixels_cap) {
        uint8_t *nb = (uint8_t *)realloc(g_x.pixels, need);
        if (!nb) return;
        g_x.pixels = nb;
        g_x.pixels_cap = need;
    }
    memset(g_x.pixels, 0, need);

    cairo_surface_t *surf = p->gfx.image_surface_create_for_data(
        g_x.pixels, TR_CAIRO_FORMAT_ARGB32, phys_w, phys_h, (int)stride);
    if (!surf) return;
    cairo_t *cr = p->gfx.create(surf);
    if (!cr) {
        p->gfx.surface_destroy(surf);
        return;
    }
    tr_panel_render(&p->gfx, cr, p->scale, &p->layout, &p->pal, &p->state,
                    p->scroll_y, p->hovered, p->pressed, tr_panel_monotonic_ms());
    p->gfx.surface_flush(surf);
    p->gfx.destroy(cr);
    p->gfx.surface_destroy(surf);

    if (g_x.depth != 32) {
        /* No alpha visual: flatten transparent corners onto the panel background. */
        for (size_t i = 0; i < need; i += 4) g_x.pixels[i + 3] = 0xff;
    }
    XImage *img = XCreateImage(g_x.dpy, g_x.visual, (unsigned)g_x.depth, ZPixmap, 0,
                               (char *)g_x.pixels, (unsigned)phys_w, (unsigned)phys_h,
                               32, (int)stride);
    if (img) {
        XPutImage(g_x.dpy, g_x.win, g_x.gc, img, 0, 0, 0, 0,
                  (unsigned)phys_w, (unsigned)phys_h);
        img->data = NULL; /* owned by g_x.pixels */
        XDestroyImage(img);
    }
    XFlush(g_x.dpy);
    p->dirty = false;
}

static int detect_scale(Display *dpy) {
    const char *env = getenv("REMOTEX_PANEL_SCALE");
    if (env && env[0]) {
        int s = atoi(env);
        if (s >= 1 && s <= 4) return s;
    }
    char *rms = XResourceManagerString(dpy);
    if (!rms) return 1;
    XrmInitialize();
    XrmDatabase db = XrmGetStringDatabase(rms);
    if (!db) return 1;
    int scale = 1;
    char *type = NULL;
    XrmValue val;
    if (XrmGetResource(db, "Xft.dpi", "Xft.Dpi", &type, &val) && val.addr) {
        double dpi = atof(val.addr);
        if (dpi >= 168.0) scale = 2;
    }
    XrmDestroyDatabase(db);
    return scale;
}

static bool create_window(tr_wl_panel_t *p) {
    Display *dpy = g_x.dpy;
    int scr = DefaultScreen(dpy);
    Window root = RootWindow(dpy, scr);

    XVisualInfo vi;
    if (XMatchVisualInfo(dpy, scr, 32, TrueColor, &vi)) {
        g_x.visual = vi.visual;
        g_x.depth = 32;
        g_x.cmap = XCreateColormap(dpy, root, vi.visual, AllocNone);
        g_x.own_cmap = true;
    } else {
        g_x.visual = DefaultVisual(dpy, scr);
        g_x.depth = DefaultDepth(dpy, scr);
        g_x.cmap = DefaultColormap(dpy, scr);
        g_x.own_cmap = false;
    }

    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.colormap = g_x.cmap;
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                       ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                       LeaveWindowMask;
    int pw = p->width * p->scale;
    int ph = p->height * p->scale;
    int x = (DisplayWidth(dpy, scr) - pw) / 2;
    int y = (DisplayHeight(dpy, scr) - ph) / 2;
    g_x.win = XCreateWindow(dpy, root, x > 0 ? x : 0, y > 0 ? y : 0,
                            (unsigned)pw, (unsigned)ph, 0, g_x.depth, InputOutput,
                            g_x.visual, CWColormap | CWBackPixel | CWBorderPixel | CWEventMask,
                            &attrs);
    if (!g_x.win) return false;

    XStoreName(dpy, g_x.win, "RemoteX");
    Atom net_wm_name = XInternAtom(dpy, "_NET_WM_NAME", False);
    Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    XChangeProperty(dpy, g_x.win, net_wm_name, utf8, 8, PropModeReplace,
                    (const unsigned char *)"RemoteX", 7);

    XClassHint *ch = XAllocClassHint();
    if (ch) {
        ch->res_name = (char *)"remotex";
        ch->res_class = (char *)"RemoteX";
        XSetClassHint(dpy, g_x.win, ch);
        XFree(ch);
    }

    XSizeHints *sh = XAllocSizeHints();
    if (sh) {
        sh->flags = PMinSize | PMaxSize | PPosition;
        sh->min_width = TR_PANEL_MIN_W * p->scale;
        sh->min_height = TR_PANEL_MIN_H * p->scale;
        sh->max_width = TR_PANEL_MAX_W * p->scale;
        sh->max_height = TR_PANEL_MAX_H * p->scale;
        XSetWMNormalHints(dpy, g_x.win, sh);
        XFree(sh);
    }

    /* Frameless: the panel draws its own header with a close button. */
    Atom motif = XInternAtom(dpy, "_MOTIF_WM_HINTS", False);
    long hints[5] = { 2 /* MWM_HINTS_DECORATIONS */, 0, 0, 0, 0 };
    XChangeProperty(dpy, g_x.win, motif, motif, 32, PropModeReplace,
                    (const unsigned char *)hints, 5);

    g_x.wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, g_x.win, &g_x.wm_delete, 1);
    g_x.net_moveresize = XInternAtom(dpy, "_NET_WM_MOVERESIZE", False);

    g_x.gc = XCreateGC(dpy, g_x.win, 0, NULL);
    g_x.cur_default = XCreateFontCursor(dpy, XC_left_ptr);
    g_x.cur_hand = XCreateFontCursor(dpy, XC_hand2);
    XDefineCursor(dpy, g_x.win, g_x.cur_default);

    XMapWindow(dpy, g_x.win);
    XFlush(dpy);
    return true;
}

static void destroy_window(void) {
    if (!g_x.dpy) return;
    if (g_x.cur_hand) XFreeCursor(g_x.dpy, g_x.cur_hand);
    if (g_x.cur_default) XFreeCursor(g_x.dpy, g_x.cur_default);
    if (g_x.gc) XFreeGC(g_x.dpy, g_x.gc);
    if (g_x.win) XDestroyWindow(g_x.dpy, g_x.win);
    if (g_x.own_cmap) XFreeColormap(g_x.dpy, g_x.cmap);
    XCloseDisplay(g_x.dpy);
    free(g_x.pixels);
    memset(&g_x, 0, sizeof(g_x));
}

static void dispatch_x_events(tr_wl_panel_t *p) {
    while (XPending(g_x.dpy) > 0) {
        XEvent ev;
        XNextEvent(g_x.dpy, &ev);
        switch (ev.type) {
        case MapNotify:
            p->configured = true;
            p->dirty = true;
            break;
        case Expose:
            if (ev.xexpose.count == 0) p->dirty = true;
            break;
        case ConfigureNotify:
            on_resize(p, ev.xconfigure.width / p->scale, ev.xconfigure.height / p->scale);
            break;
        case MotionNotify:
            on_motion(p, (double)ev.xmotion.x / p->scale, (double)ev.xmotion.y / p->scale);
            break;
        case LeaveNotify:
            on_leave(p);
            break;
        case ButtonPress:
        case ButtonRelease: {
            bool pressed = (ev.type == ButtonPress);
            on_motion(p, (double)ev.xbutton.x / p->scale, (double)ev.xbutton.y / p->scale);
            if (ev.xbutton.button == Button1) {
                on_button(p, pressed, ev.xbutton.x_root, ev.xbutton.y_root);
            } else if (pressed && ev.xbutton.button == Button4) {
                on_scroll(p, -15.0);
            } else if (pressed && ev.xbutton.button == Button5) {
                on_scroll(p, 15.0);
            }
            break;
        }
        case KeyPress:
            if (ev.xkey.keycode >= 8) {
                on_key(p, ev.xkey.keycode - 8, ev.xkey.state);
            }
            break;
        case ClientMessage:
            if ((Atom)ev.xclient.data.l[0] == g_x.wm_delete) p->running = false;
            break;
        default:
            break;
        }
    }
}

int tr_panel_run(const tr_panel_config_t *cfg) {
    tr_wl_panel_t p;
    memset(&p, 0, sizeof(p));
    if (cfg) p.cfg = *cfg;
    p.width = TR_PANEL_DEFAULT_W;
    p.height = TR_PANEL_DEFAULT_H;
    p.scale = 1;
    p.running = true;
    p.inotify_fd = -1;
    p.wake_evfd = -1;
    p.wd_current = -1;
    p.wd_theme = -1;

    if (!tr_panel_gfx_load(&p.gfx)) {
        fprintf(stderr, "RemoteX panel requires libcairo.so.2 (install cairo + pango).\n");
        return 1;
    }

    memset(&g_x, 0, sizeof(g_x));
    g_x.dpy = tr_x11_open();
    if (!g_x.dpy) {
        fprintf(stderr, "Could not connect to the X display (is DISPLAY set?).\n");
        tr_panel_gfx_unload(&p.gfx);
        return 1;
    }
    p.scale = detect_scale(g_x.dpy);
    tr_panel_draw_set_device_scale((double)p.scale);

    tr_panel_build_palette(&p.theme, &p.pal);
    p.state.has_ai_cli = tr_omarchy_detect_ai_cli(p.state.ai_cli_name, sizeof(p.state.ai_cli_name));
    if (p.cfg.fuzz_steps == 0 && tr_settings_load_share_tab_is_direct()) {
        p.state.share_tab = TR_TAB_DIRECT;
    }
    p.wake_evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (pthread_mutex_init(&p.wake_mu, NULL) == 0) {
        p.wake_mu_init = true;
    }
    const char *no_probe_env = getenv("REMOTEX_PANEL_NO_PEER_PROBE");
    bool enable_peer_probe = (p.cfg.fuzz_steps == 0) && (!no_probe_env || no_probe_env[0] == '\0');
    if (enable_peer_probe) {
        (void)tr_panel_curl_load(&p.curl);
        if (pthread_mutex_init(&p.probe_mu, NULL) == 0) {
            p.probe_mu_init = true;
        }
        atomic_init(&p.probe_stop, false);
        p.state.peers_scanning = true;
        p.next_probe_ms = tr_panel_monotonic_ms();
    }
    tr_panel_refresh_live_state(&p.state, p.cfg.host_port, p.cfg.fuzz_steps > 0);
    tr_panel_compute_layout(p.width, p.height, &p.state, &p.layout);
    p.last_refresh_ms = tr_panel_monotonic_ms();

    if (!create_window(&p)) {
        fprintf(stderr, "Could not create the RemoteX window.\n");
        destroy_window();
        tr_panel_gfx_unload(&p.gfx);
        return 1;
    }

    g_panel_stop = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_panel_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int xfd = ConnectionNumber(g_x.dpy);
    uint64_t fuzz_rng = p.cfg.fuzz_seed ? p.cfg.fuzz_seed : 0x5441494C52454D31ULL;
    int fuzz_done = 0;
    int fuzz_frames = 0;
    const char *trace_env = getenv("REMOTEX_PANEL_TRACE_MAPPED");
    bool trace_mapped = (trace_env && trace_env[0] != '\0');

    while (p.running && !g_panel_stop) {
        if (p.cfg.fuzz_steps > 0 && p.configured && !p.dirty) {
            if (fuzz_done >= p.cfg.fuzz_steps) {
                XSync(g_x.dpy, False);
                printf("[panel-fuzz] PASS seed=%llu steps=%d frames=%d\n",
                       (unsigned long long)p.cfg.fuzz_seed, fuzz_done, fuzz_frames);
                fflush(stdout);
                p.running = false;
                break;
            }
            tr_panel_fuzz_step(&p, &fuzz_rng);
            fuzz_done++;
        }

        int64_t now = tr_panel_monotonic_ms();

        bool any_active_timer = false;
        if (p.state.copied_until_ms > 0) {
            if (now >= p.state.copied_until_ms) {
                p.state.copied_until_ms = 0;
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        if (p.state.direct_copied_until_ms > 0) {
            if (now >= p.state.direct_copied_until_ms) {
                p.state.direct_copied_until_ms = 0;
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        if (p.state.toast_until_ms > 0) {
            if (now >= p.state.toast_until_ms) {
                p.state.toast_until_ms = 0;
                p.state.toast_text[0] = '\0';
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        for (size_t i = 0; i < p.state.peer_count; ++i) {
            tr_panel_peer_t *peer = &p.state.peers[i];
            if (peer->connecting_until_ms > 0) {
                if (now >= peer->connecting_until_ms) {
                    peer->connecting_until_ms = 0;
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->waking_until_ms > 0) {
                if (now >= peer->waking_until_ms) {
                    peer->waking_until_ms = 0;
                    snprintf(peer->wake_feedback, sizeof(peer->wake_feedback), "%s",
                             peer->pending_wake_feedback[0] ? peer->pending_wake_feedback : "Wake signal sent");
                    peer->wake_feedback_is_err = peer->pending_wake_is_err;
                    peer->wake_feedback_until_ms = now + 4000;
                    p.dirty = true;
                    any_active_timer = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->copied_until_ms > 0) {
                if (now >= peer->copied_until_ms) {
                    peer->copied_until_ms = 0;
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->wake_feedback_until_ms > 0) {
                if (now >= peer->wake_feedback_until_ms) {
                    peer->wake_feedback_until_ms = 0;
                    peer->wake_feedback[0] = '\0';
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
        }

        bool any_clip_pending = false;
        tr_panel_poll_pending_clips(&p, now, &any_clip_pending);
        tr_panel_poll_wake_result(&p, now);

        tr_panel_poll_peer_probe_result(&p);
        if (p.cfg.fuzz_steps == 0 && p.configured && !p.probe_thread_active &&
            p.next_probe_ms > 0 && now >= p.next_probe_ms) {
            tr_panel_start_peer_probe_async(&p);
        }

        if (now - p.last_refresh_ms >= 4000) {
            tr_panel_refresh_live_state(&p.state, p.cfg.host_port, p.cfg.fuzz_steps > 0);
            tr_panel_compute_layout(p.width, p.height, &p.state, &p.layout);
            p.last_refresh_ms = now;
            p.dirty = true;
        }

        if (p.dirty && p.configured) {
            draw_and_put(&p);
            if (!p.dirty) {
                fuzz_frames++;
                if (trace_mapped) {
                    XSync(g_x.dpy, False);
                    printf("[panel] mapped\n");
                    fflush(stdout);
                    trace_mapped = false;
                }
            }
        }

        dispatch_x_events(&p);
        if (!p.running) break;
        if (p.dirty && p.configured) continue;

        int timeout_ms = (p.cfg.fuzz_steps > 0 && p.configured) ? 5
                       : (any_clip_pending ? 20
                       : (any_active_timer || p.probe_thread_active || p.wake_thread_active ? 80 : 500));

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        int wake_idx = -1;
        pfds[0].fd = xfd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (p.wake_evfd >= 0) {
            wake_idx = (int)nfds;
            pfds[nfds].fd = p.wake_evfd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP))) break;
        if (wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN)) {
            uint64_t val = 0;
            ssize_t rr = read(p.wake_evfd, &val, sizeof(val));
            (void)rr;
        }
    }

    tr_panel_cleanup_pending_clips(&p);
    tr_panel_cleanup_wake(&p);
    if (p.probe_thread_active) {
        atomic_store(&p.probe_stop, true);
        pthread_join(p.probe_thread, NULL);
        p.probe_thread_active = false;
    }
    if (p.probe_mu_init) {
        pthread_mutex_destroy(&p.probe_mu);
        p.probe_mu_init = false;
    }
    tr_panel_curl_unload(&p.curl);
    destroy_window();
    tr_panel_gfx_unload(&p.gfx);
    return 0;
}
