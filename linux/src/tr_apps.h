#pragma once

/*
 * RemoteX: the installed desktop apps (freedesktop .desktop entries), so the
 * viewer can open one on an extra display. Only entries found in the XDG data
 * directories can be launched, never an arbitrary command.
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_APPS_MAX 400
#define TR_APP_ARGV_MAX 64

typedef struct {
    char id[128];        /* desktop file id, e.g. "org.gnome.Terminal.desktop" */
    char name[128];
    char comment[192];
    char exec[1024];     /* Exec value, key-file escapes already undone */
    char tryexec[256];   /* TryExec value, if any */
    bool terminal;       /* runs in a terminal */
} tr_app_t;

/* The desktop name extra displays use for OnlyShowIn/NotShowIn and $XDG_CURRENT_DESKTOP. */
#define TR_APPS_DESKTOP "X-RemoteX"

/*
 * Parses one desktop entry. `lang` picks a translated Name (e.g. "en_CA.UTF-8");
 * `desktop` is the desktop name checked against OnlyShowIn/NotShowIn. Returns
 * false when the entry isn't an app that can be shown and launched.
 */
bool tr_app_parse(const char *text, size_t len, const char *id, const char *lang,
                  const char *desktop, tr_app_t *out);

/*
 * Splits an Exec value into arguments, following the Desktop Entry spec:
 * quoting, escapes, and field codes (%f %u %i ...) dropped, "%%" kept as "%".
 * Strings are stored in buf. Returns the count, or -1 when it is malformed.
 */
int tr_app_exec_argv(const char *exec, char *buf, size_t cap, char **argv, int max_argv);

/*
 * Lists the apps in $XDG_DATA_HOME and $XDG_DATA_DIRS (earlier directories win
 * for the same id), sorted by name. Entries whose TryExec or program isn't
 * installed are left out. Returns the count.
 */
int tr_apps_list(const char *desktop, tr_app_t *out, int max);

/* Finds one listed app by id. */
bool tr_apps_find(const char *id, const char *desktop, tr_app_t *out);

/*
 * The command that opens `app` on extra display `slot` (2..4): terminal apps
 * through x-terminal-emulator, and browsers with their own profile for that
 * display (under `home`), since a browser that is already running elsewhere
 * would otherwise open its window there. Profile folders are created. A snap
 * app starts through `systemd-run --user --scope` (see tr_app_snap_scope()) when
 * the user's systemd can be reached. Returns argc, or -1.
 */
int tr_app_launch_argv(const tr_app_t *app, int slot, const char *home, char *buf, size_t cap,
                       char **argv, int max_argv);

/*
 * A snap app (a command in /snap/bin) starts only inside a systemd scope named
 * for it, "snap.<snap>.<app>-<uuid>.scope". `snap run` asks for one over the
 * session bus, and an extra display's own bus has no systemd on it, so there
 * snap refuses to start the app. For a program (a name looked up in $PATH, or a
 * path) that is a snap command, writes a new such unit name and returns true.
 */
bool tr_app_snap_scope(const char *program, char *unit, size_t cap);

/* Tests only: where snap commands live (default /snap/bin). */
void tr_apps_set_snap_bin(const char *dir);

/* True when `name` is an executable file, or one found in $PATH. */
bool tr_program_exists(const char *name);

#ifdef __cplusplus
}
#endif
