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

#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>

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

struct tr_input {
    pthread_mutex_t lock;
    Display *dpy;
    bool xtest_ok;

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

tr_input_t *tr_input_create_for_display(const char *display_id) {
    struct tr_input *in = (struct tr_input *)calloc(1, sizeof(*in));
    if (!in) return NULL;
    if (pthread_mutex_init(&in->lock, NULL) != 0) {
        free(in);
        return NULL;
    }
    in->inhibit_pid = -1;
    if (display_id && display_id[0]) {
        snprintf(in->target_name, sizeof(in->target_name), "%s", display_id);
    }
    in->dpy = tr_x11_open();
    if (in->dpy) {
        int ev = 0, err = 0, maj = 0, min = 0;
        in->xtest_ok = XTestQueryExtension(in->dpy, &ev, &err, &maj, &min) ? true : false;
        if (!in->xtest_ok) {
            fprintf(stderr, "[input] XTEST extension missing: remote input disabled\n");
        }
        /* Keep injecting even if another client holds a server grab. */
        if (in->xtest_ok) XTestGrabControl(in->dpy, True);
        refresh_monitor_locked(in, true);
    } else {
        fprintf(stderr, "[input] cannot open X display: remote input disabled\n");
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
    refresh_monitor_locked(in, true);
    pthread_mutex_unlock(&in->lock);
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
    if (in->dpy) {
        if (in->xtest_ok) XTestGrabControl(in->dpy, False);
        XCloseDisplay(in->dpy);
        in->dpy = NULL;
    }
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
    if (in->dpy && in->xtest_ok) {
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
    if (in->dpy && in->xtest_ok) {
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
    if (in->dpy && in->xtest_ok) {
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
    if (in->dpy && in->xtest_ok) {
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

void tr_input_release_all(tr_input_t *in) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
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
    pthread_mutex_unlock(&in->lock);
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
