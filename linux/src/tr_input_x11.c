#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * RemoteX: Xorg input injection backend (XTEST).
 *
 * Mouse coordinates arrive normalized to the streamed monitor and are mapped
 * onto that RandR monitor's rectangle in root-window space. Keys arrive as DOM
 * KeyboardEvent.code values; Xorg keycodes are Linux evdev codes + 8.
 */

#include "tr_input.h"
#include "tr_grid.h"
#include "tr_input_keycodes.h"
#include "tr_proc.h"
#include "x11/tr_x11.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>

/* Linux evdev keycodes for modifiers */
enum {
    EV_KEY_LEFTCTRL   = 29,
    EV_KEY_LEFTSHIFT  = 42,
    EV_KEY_RIGHTSHIFT = 54,
    EV_KEY_LEFTALT    = 56,
    EV_KEY_RIGHTCTRL  = 97,
    EV_KEY_RIGHTALT   = 100,
    EV_KEY_LEFTMETA   = 125,
    EV_KEY_RIGHTMETA  = 126,
};

#define TR_X11_KEYCODE_OFFSET 8u
/* Browser wheel deltas are pixels; one X wheel click per this many pixels. */
#define TR_WHEEL_PIXELS_PER_CLICK 40.0
#define TR_WHEEL_MAX_CLICKS 20
#define TR_MONITOR_REFRESH_MS 2000
/* Spare keycodes borrowed for characters the current layout cannot type. */
#define TR_SCRATCH_SLOTS 8

struct tr_input {
    pthread_mutex_t lock;
    Display *dpy;
    char xname[64];             /* the X server dpy is on; "" = $DISPLAY */
    bool xtest_ok;

    /* "All displays": one input per tile, and which tile gets what. */
    bool grid;
    tr_grid_layout_t layout;
    struct tr_input *tiles[TR_GRID_MAX];
    int hover;                  /* tile under the pointer */
    int active;                 /* tile that gets keys: the last one clicked */
    int press_tile;             /* tile a held button went down on, or -1 */
    uint32_t grid_buttons;

    char target_name[64];
    tr_x11_monitor_t mon;
    bool mon_valid;
    int64_t mon_checked_ms;

    uint32_t held_buttons;      /* bitmask by DOM button index (0..4) */
    uint64_t pressed_keys[4];   /* evdev keycodes 0..255 */
    uint8_t synth_mods;         /* TR_MOD_* we pressed on the browser's behalf */
    double wheel_acc_x;
    double wheel_acc_y;

    pid_t inhibit_pid;

    bool xkb_ok;
    struct {
        KeyCode kc;
        KeySym ks;       /* NoSymbol = slot free */
        uint64_t used;   /* LRU stamp */
    } scratch[TR_SCRATCH_SLOTS];
    uint64_t scratch_clock;
};

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static bool key_get(const uint64_t bits[4], uint32_t k) {
    return k < 256u && (bits[k >> 6] & (1ULL << (k & 63u))) != 0;
}

static void key_set(uint64_t bits[4], uint32_t k, bool down) {
    if (k >= 256u) return;
    if (down) bits[k >> 6] |= (1ULL << (k & 63u));
    else bits[k >> 6] &= ~(1ULL << (k & 63u));
}

static bool is_modifier(uint32_t k) {
    return k == EV_KEY_LEFTCTRL || k == EV_KEY_RIGHTCTRL || k == EV_KEY_LEFTSHIFT ||
           k == EV_KEY_RIGHTSHIFT || k == EV_KEY_LEFTALT || k == EV_KEY_RIGHTALT ||
           k == EV_KEY_LEFTMETA || k == EV_KEY_RIGHTMETA;
}

static unsigned dom_button_to_x(uint32_t idx) {
    switch (idx) {
    case 0: return 1; /* left */
    case 1: return 2; /* middle */
    case 2: return 3; /* right */
    case 3: return 8; /* back */
    case 4: return 9; /* forward */
    default: return 0;
    }
}

static void refresh_monitor_locked(struct tr_input *in, bool force) {
    if (!in->dpy) return;
    int64_t t = now_ms();
    if (!force && in->mon_valid && t - in->mon_checked_ms < TR_MONITOR_REFRESH_MS) return;
    in->mon_checked_ms = t;
    tr_x11_monitor_t m;
    if (tr_x11_find_monitor(in->dpy, in->target_name, &m)) {
        in->mon = m;
        in->mon_valid = true;
    }
}

static void fake_key_locked(struct tr_input *in, uint32_t evdev, bool down) {
    if (!in->xtest_ok || evdev == 0 || evdev > 247u) return;
    XTestFakeKeyEvent(in->dpy, evdev + TR_X11_KEYCODE_OFFSET, down ? True : False, CurrentTime);
}

static void release_all_locked(struct tr_input *in);
static void scratch_restore_locked(struct tr_input *in);

/* Connects to the X server that shows display_id (see tr_x11_open_for). */
static void connect_locked(struct tr_input *in, const char *display_id) {
    in->xtest_ok = false;
    in->xkb_ok = false;
    in->mon_valid = false;
    if (!tr_x11_server_for(display_id, in->xname, sizeof(in->xname))) {
        in->xname[0] = '\0';
        fprintf(stderr, "[input] %s isn't running: no input there\n", display_id ? display_id : "?");
        return;
    }
    in->dpy = tr_x11_open_for(display_id);
    if (in->dpy) {
        int ev = 0, err = 0, maj = 0, min = 0;
        in->xtest_ok = XTestQueryExtension(in->dpy, &ev, &err, &maj, &min) ? true : false;
        if (!in->xtest_ok) {
            fprintf(stderr, "[input] XTEST extension missing: remote input disabled\n");
        }
        /* Keep injecting even if another client holds a server grab. */
        if (in->xtest_ok) XTestGrabControl(in->dpy, True);
        int xkb_op = 0, xkb_ev = 0, xkb_err = 0, xkb_maj = XkbMajorVersion, xkb_min = XkbMinorVersion;
        in->xkb_ok = XkbQueryExtension(in->dpy, &xkb_op, &xkb_ev, &xkb_err, &xkb_maj, &xkb_min) ? true : false;
        refresh_monitor_locked(in, true);
    } else {
        fprintf(stderr, "[input] cannot open X display: remote input disabled\n");
    }
}

/* Lets go of everything held on the current server, then closes the connection. */
static void disconnect_locked(struct tr_input *in) {
    if (!in->dpy) return;
    if (!tr_x11_lost(in->dpy)) {
        release_all_locked(in);
        scratch_restore_locked(in);
        if (in->xtest_ok) XTestGrabControl(in->dpy, False);
        XSync(in->dpy, False);
    }
    tr_x11_close(in->dpy);
    in->dpy = NULL;
    in->xtest_ok = false;
    in->xkb_ok = false;
    in->mon_valid = false;
    in->held_buttons = 0;
    memset(in->pressed_keys, 0, sizeof(in->pressed_keys));
    in->synth_mods = 0;
    for (int i = 0; i < TR_SCRATCH_SLOTS; ++i) {
        in->scratch[i].kc = 0;
        in->scratch[i].ks = NoSymbol;
    }
}

static void grid_leave_locked(struct tr_input *in) {
    for (int i = 0; i < TR_GRID_MAX; ++i) {
        if (in->tiles[i]) tr_input_destroy(in->tiles[i]);
        in->tiles[i] = NULL;
    }
    in->grid = false;
    in->grid_buttons = 0;
    in->press_tile = -1;
}

static void grid_enter_locked(struct tr_input *in) {
    grid_leave_locked(in);
    disconnect_locked(in);
    in->grid = true;
    in->hover = 0;
    in->active = 0;
    in->press_tile = -1;
    if (!tr_grid_layout_current(&in->layout)) {
        memset(&in->layout, 0, sizeof(in->layout));
        fprintf(stderr, "[input] fewer than two displays: no input on the grid\n");
        return;
    }
    for (int i = 0; i < in->layout.count; ++i) {
        in->tiles[i] = tr_input_create_for_display(in->layout.tiles[i].id);
    }
}

tr_input_t *tr_input_create_for_display(const char *display_id) {
    struct tr_input *in = (struct tr_input *)calloc(1, sizeof(*in));
    if (!in) return NULL;
    if (pthread_mutex_init(&in->lock, NULL) != 0) {
        free(in);
        return NULL;
    }
    in->inhibit_pid = -1;
    in->press_tile = -1;
    if (display_id && display_id[0]) {
        snprintf(in->target_name, sizeof(in->target_name), "%s", display_id);
    }
    if (tr_grid_is_id(display_id)) {
        grid_enter_locked(in);
    } else {
        connect_locked(in, display_id);
    }
    return in;
}

tr_input_t *tr_input_create(void) {
    return tr_input_create_for_display(NULL);
}

void tr_input_set_output(tr_input_t *in, const char *display_id) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    if (display_id && display_id[0]) {
        snprintf(in->target_name, sizeof(in->target_name), "%s", display_id);
    } else {
        in->target_name[0] = '\0';
    }
    if (tr_grid_is_id(in->target_name)) {
        /* Also re-reads the layout after displays come or go. */
        grid_enter_locked(in);
        pthread_mutex_unlock(&in->lock);
        return;
    }
    if (in->grid) grid_leave_locked(in);
    /* Another X server (an extra display), or this one went away: reconnect. */
    char xname[64];
    bool running = tr_x11_server_for(in->target_name, xname, sizeof(xname));
    if (!running) {
        disconnect_locked(in);
        in->xname[0] = '\0';
    } else if (!in->dpy || strcmp(xname, in->xname) != 0 || tr_x11_lost(in->dpy)) {
        disconnect_locked(in);
        connect_locked(in, in->target_name);
    }
    refresh_monitor_locked(in, true);
    pthread_mutex_unlock(&in->lock);
}

/* ---- "All displays" routing --------------------------------------------- */

static struct tr_input *grid_tile(struct tr_input *in, int k) {
    return (k >= 0 && k < in->layout.count) ? in->tiles[k] : NULL;
}

/* Keys go to the tile last clicked; whatever was held on the old one is let go. */
static void grid_set_active_locked(struct tr_input *in, int k) {
    if (k == in->active || k < 0 || k >= in->layout.count) return;
    struct tr_input *old = grid_tile(in, in->active);
    if (old) tr_input_release_all(old);
    in->active = k;
}

static void grid_move_locked(struct tr_input *in, double nx, double ny) {
    double lx = 0.5, ly = 0.5;
    int k;
    if (in->press_tile >= 0) {
        /* A drag stays on the display it started on. */
        k = in->press_tile;
        tr_grid_to_tile(&in->layout, k, nx, ny, &lx, &ly);
    } else {
        k = tr_grid_hit(&in->layout, nx, ny, &lx, &ly);
        if (k < 0) return;
        in->hover = k;
    }
    struct tr_input *t = grid_tile(in, k);
    if (t) tr_input_mouse_move(t, lx, ly);
}

static void stop_inhibit_locked(struct tr_input *in) {
    if (in->inhibit_pid <= 0) return;
    pid_t pid = in->inhibit_pid;
    in->inhibit_pid = -1;
    (void)kill(pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        pid_t r = waitpid(pid, NULL, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) return;
        struct timespec nap = {0, 10 * 1000 * 1000};
        nanosleep(&nap, NULL);
    }
    (void)kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
    }
}

void tr_input_destroy(tr_input_t *in) {
    if (!in) return;
    tr_input_release_all(in);
    pthread_mutex_lock(&in->lock);
    stop_inhibit_locked(in);
    grid_leave_locked(in);
    disconnect_locked(in);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_destroy(&in->lock);
    free(in);
}

void tr_input_mouse_move(tr_input_t *in, double nx, double ny) {
    if (!in) return;
    if (!isfinite(nx)) nx = 0.0;
    if (!isfinite(ny)) ny = 0.0;
    if (nx < 0.0) nx = 0.0;
    if (nx > 1.0) nx = 1.0;
    if (ny < 0.0) ny = 0.0;
    if (ny > 1.0) ny = 1.0;

    pthread_mutex_lock(&in->lock);
    if (in->grid) {
        grid_move_locked(in, nx, ny);
    } else if (in->dpy && in->xtest_ok) {
        refresh_monitor_locked(in, false);
        if (in->mon_valid) {
            int x = in->mon.x + (int)lround(nx * (double)(in->mon.width - 1));
            int y = in->mon.y + (int)lround(ny * (double)(in->mon.height - 1));
            XTestFakeMotionEvent(in->dpy, -1, x, y, CurrentTime);
            XFlush(in->dpy);
        }
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) {
    if (!in || button_index > 4u) return;
    unsigned btn = dom_button_to_x(button_index);
    if (btn == 0) return;
    pthread_mutex_lock(&in->lock);
    if (in->grid) {
        uint32_t bit = 1u << button_index;
        if (down) {
            if (in->press_tile < 0) {
                in->press_tile = in->hover;
                grid_set_active_locked(in, in->hover);
            }
            in->grid_buttons |= bit;
            struct tr_input *t = grid_tile(in, in->press_tile);
            if (t) tr_input_mouse_button(t, button_index, true);
        } else {
            struct tr_input *t = grid_tile(in, in->press_tile >= 0 ? in->press_tile : in->hover);
            if (t) tr_input_mouse_button(t, button_index, false);
            in->grid_buttons &= ~bit;
            if (!in->grid_buttons) in->press_tile = -1;
        }
    } else if (in->dpy && in->xtest_ok) {
        uint32_t bit = 1u << button_index;
        if (down) in->held_buttons |= bit;
        else in->held_buttons &= ~bit;
        XTestFakeButtonEvent(in->dpy, btn, down ? True : False, CurrentTime);
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

static void wheel_clicks_locked(struct tr_input *in, double *acc, double delta,
                                unsigned btn_neg, unsigned btn_pos) {
    *acc += delta;
    int clicks = (int)(*acc / TR_WHEEL_PIXELS_PER_CLICK);
    if (clicks == 0) return;
    *acc -= (double)clicks * TR_WHEEL_PIXELS_PER_CLICK;
    unsigned btn = clicks > 0 ? btn_pos : btn_neg;
    int n = clicks > 0 ? clicks : -clicks;
    if (n > TR_WHEEL_MAX_CLICKS) n = TR_WHEEL_MAX_CLICKS;
    for (int i = 0; i < n; ++i) {
        XTestFakeButtonEvent(in->dpy, btn, True, CurrentTime);
        XTestFakeButtonEvent(in->dpy, btn, False, CurrentTime);
    }
}

void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (!in) return;
    if (!isfinite(dx)) dx = 0.0;
    if (!isfinite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) return;
    if (dx < -10000.0) dx = -10000.0;
    if (dx > 10000.0) dx = 10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy > 10000.0) dy = 10000.0;

    pthread_mutex_lock(&in->lock);
    if (in->grid) {
        struct tr_input *t = grid_tile(in, in->press_tile >= 0 ? in->press_tile : in->hover);
        if (t) tr_input_mouse_wheel(t, dx, dy);
    } else if (in->dpy && in->xtest_ok) {
        /* X buttons: 4 = up, 5 = down, 6 = left, 7 = right. DOM: +dy scrolls down. */
        if (dy != 0.0) wheel_clicks_locked(in, &in->wheel_acc_y, dy, 4, 5);
        if (dx != 0.0) wheel_clicks_locked(in, &in->wheel_acc_x, dx, 6, 7);
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

/* Modifier the browser says is held, mapped to the left-hand evdev key. */
static const struct {
    uint8_t mod;
    uint32_t left;
    uint32_t right;
} k_mods[] = {
    {TR_MOD_SHIFT, EV_KEY_LEFTSHIFT, EV_KEY_RIGHTSHIFT},
    {TR_MOD_CTRL, EV_KEY_LEFTCTRL, EV_KEY_RIGHTCTRL},
    {TR_MOD_ALT, EV_KEY_LEFTALT, EV_KEY_RIGHTALT},
    {TR_MOD_META, EV_KEY_LEFTMETA, EV_KEY_RIGHTMETA},
};

static void release_synth_mods_locked(struct tr_input *in) {
    for (size_t i = 0; i < sizeof(k_mods) / sizeof(k_mods[0]); ++i) {
        if (in->synth_mods & k_mods[i].mod) {
            fake_key_locked(in, k_mods[i].left, false);
        }
    }
    in->synth_mods = 0;
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    if (!in || !dom_code) return;
    uint32_t k = tr_input_dom_code_to_evdev(dom_code);
    if (k == 0) return;

    pthread_mutex_lock(&in->lock);
    if (in->grid) {
        struct tr_input *t = grid_tile(in, in->active);
        if (t) tr_input_key(t, dom_code, down, mods);
    } else if (in->dpy && in->xtest_ok) {
        if (is_modifier(k)) {
            fake_key_locked(in, k, down);
            key_set(in->pressed_keys, k, down);
        } else if (down) {
            /*
             * Touch keyboards send modifier state as hints without separate
             * modifier key events: press any hinted modifier not already held.
             */
            for (size_t i = 0; i < sizeof(k_mods) / sizeof(k_mods[0]); ++i) {
                bool held = key_get(in->pressed_keys, k_mods[i].left) ||
                            key_get(in->pressed_keys, k_mods[i].right) ||
                            (in->synth_mods & k_mods[i].mod);
                if ((mods & k_mods[i].mod) && !held) {
                    fake_key_locked(in, k_mods[i].left, true);
                    in->synth_mods |= k_mods[i].mod;
                }
            }
            fake_key_locked(in, k, true);
            key_set(in->pressed_keys, k, true);
        } else {
            fake_key_locked(in, k, false);
            key_set(in->pressed_keys, k, false);
            release_synth_mods_locked(in);
        }
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

/* ---- Text typing (RemoteX) ---------------------------------------------- */

typedef struct {
    KeySym *map;
    int per;          /* keysyms per keycode */
    int min_kc;
    int max_kc;
    int col0;         /* first core-map column of the active XKB group */
    bool caps;
    KeyCode shift_kc;
} kbmap_t;

static KeySym codepoint_to_keysym(uint32_t cp) {
    switch (cp) {
    case '\n':
    case '\r': return XK_Return;
    case '\t': return XK_Tab;
    case '\b': return XK_BackSpace;
    default: break;
    }
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0) || cp == 0xFFFD) return NoSymbol;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return NoSymbol;
    if (cp < 0x100) return (KeySym)cp;        /* Latin-1 keysyms equal code points */
    return (KeySym)(0x01000000UL | cp);        /* Unicode keysym */
}

static KeySym map_at(const kbmap_t *m, int kc, int col) {
    if (kc < m->min_kc || kc > m->max_kc || col < 0 || col >= m->per) return NoSymbol;
    return m->map[(size_t)(kc - m->min_kc) * (size_t)m->per + (size_t)col];
}

static bool kbmap_load(struct tr_input *in, kbmap_t *m) {
    memset(m, 0, sizeof(*m));
    XDisplayKeycodes(in->dpy, &m->min_kc, &m->max_kc);
    if (m->max_kc < m->min_kc) return false;
    m->map = XGetKeyboardMapping(in->dpy, (KeyCode)m->min_kc, m->max_kc - m->min_kc + 1, &m->per);
    if (!m->map || m->per <= 0) return false;
    int group = 0;
    if (in->xkb_ok) {
        XkbStateRec st;
        if (XkbGetState(in->dpy, XkbUseCoreKbd, &st) == Success) {
            group = st.group;
            m->caps = (st.locked_mods & LockMask) != 0;
        }
    }
    /* Core map columns: G1L1 G1L2 G2L1 G2L2 ...; groups 3+ fall back to group 1. */
    m->col0 = (group == 1 && m->per >= 4) ? 2 : 0;
    m->shift_kc = XKeysymToKeycode(in->dpy, XK_Shift_L);
    return true;
}

/* Find a keycode that types `ks` in the active group; sets *shift for level 2. */
static KeyCode kbmap_find(const kbmap_t *m, KeySym ks, bool *shift) {
    for (int lvl = 0; lvl < 2; ++lvl) {
        for (int kc = m->min_kc; kc <= m->max_kc; ++kc) {
            KeySym got = map_at(m, kc, m->col0 + lvl);
            if (got == NoSymbol && lvl == 1) {
                /* An empty level 2 means "upper case of level 1" for letters. */
                KeySym lower = NoSymbol, upper = NoSymbol;
                KeySym base = map_at(m, kc, m->col0);
                if (base != NoSymbol) XConvertCase(base, &lower, &upper);
                if (upper != lower && upper == ks) got = ks;
            }
            if (got == ks) {
                *shift = (lvl == 1);
                return (KeyCode)kc;
            }
        }
    }
    return 0;
}

static bool kbmap_keycode_empty(const kbmap_t *m, int kc) {
    for (int c = 0; c < m->per; ++c) {
        if (map_at(m, kc, c) != NoSymbol) return false;
    }
    return true;
}

/* Drop cached slots that someone else remapped since we last looked. */
static void scratch_validate_locked(struct tr_input *in, const kbmap_t *m) {
    for (int i = 0; i < TR_SCRATCH_SLOTS; ++i) {
        if (in->scratch[i].ks == NoSymbol) continue;
        if (map_at(m, in->scratch[i].kc, 0) != in->scratch[i].ks) {
            in->scratch[i].ks = NoSymbol;
            in->scratch[i].kc = 0;
        }
    }
}

/*
 * Borrow a spare keycode for `ks`. Slots stay mapped between calls (no remap
 * churn while typing); the least recently used one is reused when all are
 * taken. Remapping a slot that was pressed in this same call waits briefly so
 * clients have consumed the previous key before its meaning changes.
 */
static KeyCode scratch_get_locked(struct tr_input *in, kbmap_t *m, KeySym ks, uint64_t call_start) {
    int pick = -1;
    for (int i = 0; i < TR_SCRATCH_SLOTS; ++i) {
        if (in->scratch[i].ks == ks && in->scratch[i].kc) {
            in->scratch[i].used = ++in->scratch_clock;
            return in->scratch[i].kc;
        }
    }
    for (int i = 0; i < TR_SCRATCH_SLOTS && pick < 0; ++i) {
        if (in->scratch[i].kc) continue;
        /* Free slot: claim an unused keycode, highest first (least likely to be real keys). */
        for (int kc = m->max_kc; kc >= m->min_kc; --kc) {
            bool taken = false;
            for (int j = 0; j < TR_SCRATCH_SLOTS; ++j) {
                if (in->scratch[j].kc == kc) taken = true;
            }
            if (!taken && kbmap_keycode_empty(m, kc)) {
                in->scratch[i].kc = (KeyCode)kc;
                pick = i;
                break;
            }
        }
        if (pick < 0) break; /* no empty keycodes left */
    }
    if (pick < 0) {
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < TR_SCRATCH_SLOTS; ++i) {
            if (in->scratch[i].kc && in->scratch[i].used < oldest) {
                oldest = in->scratch[i].used;
                pick = i;
            }
        }
        if (pick < 0) return 0;
        if (in->scratch[pick].used > call_start) {
            XSync(in->dpy, False);
            usleep(40000);
        }
    }
    KeyCode kc = in->scratch[pick].kc;
    KeySym syms[2] = { ks, ks };
    XChangeKeyboardMapping(in->dpy, kc, 2, syms, 1);
    XSync(in->dpy, False);
    /* Keep the local copy in step so later lookups in this call see it. */
    for (int c = 0; c < m->per; ++c) {
        m->map[(size_t)(kc - m->min_kc) * (size_t)m->per + (size_t)c] = (c < 2) ? ks : NoSymbol;
    }
    in->scratch[pick].ks = ks;
    in->scratch[pick].used = ++in->scratch_clock;
    return kc;
}

static void scratch_restore_locked(struct tr_input *in) {
    if (!in->dpy || !in->xtest_ok) return;
    kbmap_t m;
    if (!kbmap_load(in, &m)) {
        if (m.map) XFree(m.map);
        return;
    }
    bool changed = false;
    for (int i = 0; i < TR_SCRATCH_SLOTS; ++i) {
        if (in->scratch[i].kc && in->scratch[i].ks != NoSymbol &&
            map_at(&m, in->scratch[i].kc, 0) == in->scratch[i].ks) {
            KeySym none = NoSymbol;
            XChangeKeyboardMapping(in->dpy, in->scratch[i].kc, 1, &none, 1);
            changed = true;
        }
        in->scratch[i].kc = 0;
        in->scratch[i].ks = NoSymbol;
    }
    XFree(m.map);
    if (changed) XSync(in->dpy, False);
}

void tr_input_type_text(tr_input_t *in, const char *utf8) {
    if (!in || !utf8 || !utf8[0]) return;
    pthread_mutex_lock(&in->lock);
    if (in->grid) {
        struct tr_input *t = grid_tile(in, in->active);
        if (t) tr_input_type_text(t, utf8);
        pthread_mutex_unlock(&in->lock);
        return;
    }
    if (!in->dpy || !in->xtest_ok) {
        pthread_mutex_unlock(&in->lock);
        return;
    }
    kbmap_t m;
    if (!kbmap_load(in, &m)) {
        if (m.map) XFree(m.map);
        pthread_mutex_unlock(&in->lock);
        return;
    }
    scratch_validate_locked(in, &m);

    /* Lift every modifier the viewer holds so typed text is never a shortcut. */
    uint32_t lifted[8];
    size_t lifted_n = 0;
    release_synth_mods_locked(in);
    for (size_t i = 0; i < sizeof(k_mods) / sizeof(k_mods[0]); ++i) {
        uint32_t side[2] = { k_mods[i].left, k_mods[i].right };
        for (int j = 0; j < 2; ++j) {
            if (key_get(in->pressed_keys, side[j])) {
                fake_key_locked(in, side[j], false);
                lifted[lifted_n++] = side[j];
            }
        }
    }

    /* Caps Lock would also upper-case characters typed through a scratch keycode
     * (e.g. é -> É), so switch it off while typing and restore it after, like
     * xdotool --clearmodifiers. Without XKB, flip Shift per letter instead. */
    bool caps_cleared = false;
    if (m.caps && in->xkb_ok && XkbLockModifiers(in->dpy, XkbUseCoreKbd, LockMask, 0)) {
        XSync(in->dpy, False);
        caps_cleared = true;
        m.caps = false;
    }

    uint64_t call_start = in->scratch_clock;
    size_t typed = 0;
    const char *p = utf8;
    for (;;) {
        uint32_t cp = 0;
        size_t n = tr_utf8_next(p, &cp);
        if (n == 0) break;
        p += n;
        if (cp == '\r' && *p == '\n') continue; /* CRLF -> one Return */
        KeySym ks = codepoint_to_keysym(cp);
        if (ks == NoSymbol) continue;

        bool shift = false;
        KeyCode kc = kbmap_find(&m, ks, &shift);
        if (kc) {
            KeySym lower = NoSymbol, upper = NoSymbol;
            XConvertCase(ks, &lower, &upper);
            if (m.caps && lower != upper) shift = !shift; /* Caps Lock flips letter case */
        } else {
            kc = scratch_get_locked(in, &m, ks, call_start);
            shift = false;
            if (!kc) continue; /* no spare keycode: skip the character */
        }
        if (shift && m.shift_kc) XTestFakeKeyEvent(in->dpy, m.shift_kc, True, CurrentTime);
        XTestFakeKeyEvent(in->dpy, kc, True, CurrentTime);
        XTestFakeKeyEvent(in->dpy, kc, False, CurrentTime);
        if (shift && m.shift_kc) XTestFakeKeyEvent(in->dpy, m.shift_kc, False, CurrentTime);
        if ((++typed & 63u) == 0) XSync(in->dpy, False); /* pace long pastes */
    }

    if (caps_cleared) {
        XSync(in->dpy, False);
        XkbLockModifiers(in->dpy, XkbUseCoreKbd, LockMask, LockMask);
    }
    for (size_t i = 0; i < lifted_n; ++i) fake_key_locked(in, lifted[i], true);
    XSync(in->dpy, False);
    XFree(m.map);
    pthread_mutex_unlock(&in->lock);
}

void tr_input_release_all(tr_input_t *in) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    release_all_locked(in);
    pthread_mutex_unlock(&in->lock);
}

static void release_all_locked(struct tr_input *in) {
    if (in->grid) {
        for (int i = 0; i < in->layout.count; ++i) {
            if (in->tiles[i]) tr_input_release_all(in->tiles[i]);
        }
        in->grid_buttons = 0;
        in->press_tile = -1;
        return;
    }
    if (in->dpy && in->xtest_ok) {
        for (uint32_t idx = 0; idx <= 4u; ++idx) {
            if (in->held_buttons & (1u << idx)) {
                XTestFakeButtonEvent(in->dpy, dom_button_to_x(idx), False, CurrentTime);
            }
        }
        in->held_buttons = 0;
        for (uint32_t k = 0; k < 256u; ++k) {
            if (key_get(in->pressed_keys, k)) {
                fake_key_locked(in, k, false);
                key_set(in->pressed_keys, k, false);
            }
        }
        release_synth_mods_locked(in);
        in->wheel_acc_x = 0.0;
        in->wheel_acc_y = 0.0;
        XFlush(in->dpy);
    }
}

/* Keep GNOME (or any session manager) from blanking/locking while a viewer is connected. */
void tr_input_set_idle_inhibit(tr_input_t *in, bool active) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    if (!active) {
        stop_inhibit_locked(in);
    } else {
        if (in->inhibit_pid > 0 && waitpid(in->inhibit_pid, NULL, WNOHANG) == in->inhibit_pid) {
            in->inhibit_pid = -1;
        }
        if (in->inhibit_pid <= 0 && tr_proc_find_in_path("gnome-session-inhibit")) {
            pid_t parent = getpid();
            pid_t pid = fork();
            if (pid == 0) {
                (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
                if (getppid() != parent) _exit(0);
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) {
                    (void)dup2(dn, STDIN_FILENO);
                    (void)dup2(dn, STDOUT_FILENO);
                    (void)dup2(dn, STDERR_FILENO);
                    if (dn > 2) close(dn);
                }
                tr_proc_close_fds_from(3);
                char *argv[] = {"gnome-session-inhibit", "--inhibit", "idle",
                                "--app-id", "remotex",
                                "--reason", "Active RemoteX remote desktop session",
                                "--inhibit-only", NULL};
                execvp(argv[0], argv);
                _exit(127);
            }
            if (pid > 0) in->inhibit_pid = pid;
        }
        if (in->dpy) {
            XResetScreenSaver(in->dpy);
            XFlush(in->dpy);
        }
    }
    pthread_mutex_unlock(&in->lock);
}
