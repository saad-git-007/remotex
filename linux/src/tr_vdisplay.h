#pragma once

/*
 * RemoteX: extra displays on Xorg hosts. The main display (the desktop's own
 * X server, its driver and settings) is never changed. Each extra display is
 * a private X server of its own (Xvfb) with its own window manager and D-Bus
 * session bus, run by `remotex virtual-display-run` as a separate service, so
 * its windows outlive RemoteX restarts. Only this user can connect to it.
 *
 * Displays are numbered as the user sees them: the main one is 1, extra ones
 * are slots 2..TR_VDISPLAY_LAST_SLOT, with ids "virtual-2" and so on.
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_VDISPLAY_FIRST_SLOT 2
#define TR_VDISPLAY_LAST_SLOT 4
#define TR_VDISPLAY_MAX (TR_VDISPLAY_LAST_SLOT - TR_VDISPLAY_FIRST_SLOT + 1)
/* X display numbers extra displays may use; lower ones are left to the desktop. */
#define TR_VDISPLAY_X_FIRST 20
#define TR_VDISPLAY_X_LAST 99
#define TR_VDISPLAY_DEFAULT_W 1920
#define TR_VDISPLAY_DEFAULT_H 1080

typedef struct {
    char id[32];        /* "virtual-2" */
    char name[32];      /* "Display 2" */
    char xname[32];     /* the X display, e.g. ":20" */
    int slot;           /* 2..4 */
    int width;
    int height;
} tr_vdisplay_t;

/* True when extra displays can be made here (Xorg build, Xvfb, openbox and dbus-daemon installed). */
bool tr_vdisplay_supported(void);

/* The programs extra displays need that aren't installed here, by name. Returns how many (at most max). */
int tr_vdisplay_missing(const char **out, int max);

/* True on the Xorg host, where extra displays are this module's (even if Xvfb is missing). */
bool tr_vdisplay_backend(void);

/* The running extra displays, by slot. Leftovers of stopped ones are cleared. Returns count. */
int tr_vdisplay_list(tr_vdisplay_t *out, int max);

/* Looks up a running extra display by id ("virtual-2"). */
bool tr_vdisplay_lookup(const char *id, tr_vdisplay_t *out);

/* True when id names an extra display slot, running or not. */
bool tr_vdisplay_is_id(const char *id);

/*
 * Starts an extra display in the lowest free slot and waits until it is ready.
 * Returns 0, or -1 with a message for the user in err (none free, failed to start).
 */
int tr_vdisplay_create(int width, int height, tr_vdisplay_t *out, char *err, size_t err_cap);

/* Stops an extra display; its windows close. Returns 0, or -1 when there is no such display. */
int tr_vdisplay_remove(const char *id, char *err, size_t err_cap);

/*
 * Runs argv (no shell) on an extra display, inside that display's service.
 * Returns the process id, or -1 with a message in err.
 */
int tr_vdisplay_launch(const char *id, char *const argv[], char *err, size_t err_cap);

/* `remotex virtual-display-run ...`: the service that runs one extra display. */
int tr_vdisplay_run_main(int argc, char **argv);

/* `remotex virtual-display-open --slot N APP_ID`: opens an app (run from the display's own menu). */
int tr_vdisplay_open_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif
