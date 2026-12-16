/*
 * RemoteX: the service behind one extra display (see tr_vdisplay.h).
 *
 *   remotex virtual-display-run --dir DIR --slot N --size WxH
 *
 * Starts a private X server (Xvfb on a free display number; only this user may
 * connect), a private D-Bus session bus and openbox, then waits. In DIR (0700):
 *   display  the X display (":20")         ready    its pid, once usable
 *   bus      the D-Bus socket              error    why it stopped, if it failed
 *   control  where RemoteX asks it to open apps (SOCK_SEQPACKET, this user only)
 * SIGTERM closes the apps, openbox, the bus and the X server, in that order.
 *
 *   remotex virtual-display-open --slot N APP_ID
 *
 * opens an installed app; openbox's menu on the display runs it.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_apps.h"
#include "tr_vdisplay.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_APPS 256
#define CONTROL_MSG_MAX 16384
#define WM_RESTARTS_PER_MIN 5

static char g_dir[512];
static pid_t g_xvfb = -1, g_dbus = -1, g_wm = -1;
static int g_xnum = -1;        /* the X display number, once the server is up */
static pid_t g_xpid = -1;      /* the X server's pid, kept after it has exited */
static pid_t g_apps[MAX_APPS];
static int g_napps;
static int g_slot;
static char g_exe[1024];

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void path_in(char *out, size_t cap, const char *name) {
    snprintf(out, cap, "%s/%s", g_dir, name);
}

static int write_file(const char *name, const void *data, size_t len) {
    char path[600], tmp[620];
    path_in(path, sizeof(path), name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    const char *p = data;
    size_t left = len;
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(fd);
            unlink(tmp);
            return -1;
        }
        p += n;
        left -= (size_t)n;
    }
    close(fd);
    return rename(tmp, path);
}

static int write_text(const char *name, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    return write_file(name, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

static void remove_in(const char *name) {
    char path[600];
    path_in(path, sizeof(path), name);
    unlink(path);
}

/* ------------------------------------------------------------ children */

static void child_reset(void) {
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    for (int s = 1; s < NSIG; ++s) signal(s, SIG_DFL);
}

/* fd 0 from /dev/null, everything above 2 closed except keep (or -1). */
static void child_fds(int keep) {
    int null = open("/dev/null", O_RDONLY);
    if (null >= 0) {
        dup2(null, 0);
        if (null > 2) close(null);
    }
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 4096) max = 4096;
    for (int fd = 3; fd < max; ++fd) {
        if (fd != keep) close(fd);
    }
}

/* A helper process (X server, bus, window manager): stops if this service dies. */
static pid_t spawn_helper(char *const argv[], int keep_fd) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    child_reset();
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    child_fds(keep_fd);
    execvp(argv[0], argv);
    _exit(127);
}

/* Reads one line a child prints on fd within timeout_ms. */
static int read_line(int fd, char *buf, size_t cap, int timeout_ms) {
    size_t len = 0;
    int64_t deadline = now_ms() + timeout_ms;
    while (len + 1 < cap) {
        int64_t left = deadline - now_ms();
        if (left <= 0) return -1;
        struct pollfd pfd = {fd, POLLIN, 0};
        int r = poll(&pfd, 1, (int)left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        ssize_t n = read(fd, buf + len, cap - 1 - len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return len > 0 ? 0 : -1;
        len += (size_t)n;
        buf[len] = '\0';
        if (memchr(buf, '\n', len)) break;
    }
    buf[len] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
    return 0;
}

/* ---------------------------------------------------------------- X */

static unsigned char g_cookie[16];

/* An Xauthority file with our cookie: the X server accepts it, whatever display number. */
static int write_server_auth(void) {
    char host[256] = "localhost";
    gethostname(host, sizeof(host) - 1);
    const char *name = "MIT-MAGIC-COOKIE-1";
    unsigned char rec[600];
    size_t n = 0;
    uint16_t hl = (uint16_t)strlen(host), nl = (uint16_t)strlen(name);
    rec[n++] = 1; rec[n++] = 0;                         /* FamilyLocal (256), big-endian */
    rec[n++] = (unsigned char)(hl >> 8); rec[n++] = (unsigned char)hl;
    memcpy(rec + n, host, hl); n += hl;
    rec[n++] = 0; rec[n++] = 1; rec[n++] = '0';           /* display number "0": not checked */
    rec[n++] = 0; rec[n++] = (unsigned char)nl;
    memcpy(rec + n, name, nl); n += nl;
    rec[n++] = 0; rec[n++] = sizeof(g_cookie);
    memcpy(rec + n, g_cookie, sizeof(g_cookie)); n += sizeof(g_cookie);
    return write_file("xauth", rec, n);
}

/*
 * Lets this user's processes in without the cookie (as GDM does for the main
 * display), sets the background, and checks the server works.
 */
static int prepare_x(const char *xname, char *err, size_t cap) {
    XSetAuthorization((char *)"MIT-MAGIC-COOKIE-1", 18, (char *)g_cookie, sizeof(g_cookie));
    Display *dpy = XOpenDisplay(xname);
    XSetAuthorization(NULL, 0, NULL, 0);
    if (!dpy) {
        snprintf(err, cap, "Could not connect to the new display.");
        return -1;
    }
    struct passwd *pw = getpwuid(getuid());
    if (!pw) {
        XCloseDisplay(dpy);
        snprintf(err, cap, "Could not look up this user.");
        return -1;
    }
    XServerInterpretedAddress si = {
        .typelength = 9, .type = (char *)"localuser",
        .valuelength = (int)strlen(pw->pw_name), .value = pw->pw_name,
    };
    XHostAddress host = {.family = FamilyServerInterpreted, .length = sizeof(si), .address = (char *)&si};
    XAddHost(dpy, &host);
    Window root = DefaultRootWindow(dpy);
    XSetWindowBackground(dpy, root, 0x1e293bUL);   /* slate, 24-bit TrueColor */
    XClearWindow(dpy, root);
    XSync(dpy, False);
    XCloseDisplay(dpy);
    return 0;
}

/* Waits for the window manager to claim the screen (_NET_SUPPORTING_WM_CHECK). */
static bool wait_for_wm(const char *xname, int timeout_ms) {
    Display *dpy = XOpenDisplay(xname);
    if (!dpy) return false;
    Atom check = XInternAtom(dpy, "_NET_SUPPORTING_WM_CHECK", False);
    bool ok = false;
    int64_t deadline = now_ms() + timeout_ms;
    while (!ok && now_ms() < deadline) {
        Atom type;
        int fmt;
        unsigned long n = 0, after = 0;
        unsigned char *data = NULL;
        if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), check, 0, 1, False, XA_WINDOW, &type, &fmt,
                               &n, &after, &data) == Success && data) {
            ok = n == 1;
            XFree(data);
        }
        if (!ok) usleep(50 * 1000);
    }
    XCloseDisplay(dpy);
    return ok;
}

/* ------------------------------------------------------------ openbox */

static void xml_escape(FILE *f, const char *s) {
    for (; *s; ++s) {
        switch (*s) {
        case '&': fputs("&amp;", f); break;
        case '<': fputs("&lt;", f); break;
        case '>': fputs("&gt;", f); break;
        case '"': fputs("&quot;", f); break;
        case '\'': fputs("&apos;", f); break;
        default: fputc(*s, f); break;
        }
    }
}

/* Ids are passed to openbox's command parser: only plain file-name characters. */
static bool safe_id(const char *id) {
    if (!id[0]) return false;
    for (const char *c = id; *c; ++c) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
              *c == '.' || *c == '-' || *c == '_' || *c == '+'))
            return false;
    }
    return true;
}

static bool is_favourite(const tr_app_t *app) {
    static const char *const favs[] = {"gnome-terminal", "x-terminal-emulator", "nautilus", "firefox",
                                       "google-chrome", "google-chrome-stable", "chromium",
                                       "chromium-browser", "gedit", "gnome-text-editor", NULL};
    char buf[1024];
    char *argv[TR_APP_ARGV_MAX];
    int argc = tr_app_exec_argv(app->exec, buf, sizeof(buf), argv, TR_APP_ARGV_MAX);
    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "env") == 0 || strchr(argv[i], '=')) continue;
        const char *base = strrchr(argv[i], '/');
        base = base ? base + 1 : argv[i];
        for (int k = 0; favs[k]; ++k) {
            if (strcmp(base, favs[k]) == 0) return true;
        }
        return false;
    }
    return false;
}

static void menu_item(FILE *f, const tr_app_t *app) {
    if (!safe_id(app->id) || strchr(g_exe, '\'')) return;
    fputs("    <item label=\"", f);
    xml_escape(f, app->name);
    fputs("\"><action name=\"Execute\"><command>'", f);
    xml_escape(f, g_exe);
    fprintf(f, "' virtual-display-open --slot %d ", g_slot);
    xml_escape(f, app->id);
    fputs("</command></action></item>\n", f);
}

/* The right-click menu: common apps first, then every app. */
static void write_menu(void) {
    char path[600];
    path_in(path, sizeof(path), "menu.xml");
    FILE *f = fopen(path, "w");
    if (!f) return;
    tr_app_t *apps = calloc(TR_APPS_MAX, sizeof(*apps));
    int n = apps ? tr_apps_list(TR_APPS_DESKTOP, apps, TR_APPS_MAX) : 0;
    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          "<openbox_menu xmlns=\"http://openbox.org/3.4/menu\">\n"
          "  <menu id=\"remotex-all\" label=\"All apps\">\n", f);
    for (int i = 0; i < n; ++i) menu_item(f, &apps[i]);
    fprintf(f, "  </menu>\n  <menu id=\"root-menu\" label=\"Display %d\">\n", g_slot);
    for (int i = 0; i < n; ++i) {
        if (is_favourite(&apps[i])) menu_item(f, &apps[i]);
    }
    fputs("    <separator />\n    <menu id=\"remotex-all\" />\n  </menu>\n</openbox_menu>\n", f);
    fclose(f);
    free(apps);
}

/* openbox's own rc.xml with one workspace and our menu, or NULL for its defaults. */
static bool write_openbox_rc(char *out, size_t cap) {
    FILE *in = fopen("/etc/xdg/openbox/rc.xml", "r");
    if (!in) return false;
    char *text = calloc(1, 256 * 1024);
    size_t len = text ? fread(text, 1, 256 * 1024 - 1, in) : 0;
    fclose(in);
    if (!text || len == 0) {
        free(text);
        return false;
    }
    text[len] = '\0';
    char menu[640];
    path_in(menu, sizeof(menu), "menu.xml");
    FILE *f = NULL;
    path_in(out, cap, "openbox.xml");
    f = fopen(out, "w");
    if (!f) {
        free(text);
        return false;
    }
    /* Replace "<number>4</number>" (workspaces) and "<file>menu.xml</file>". */
    const char *p = text;
    bool did_desktops = false, did_menu = false;
    while (*p) {
        if (!did_desktops && strncmp(p, "<number>", 8) == 0) {
            const char *e = strstr(p, "</number>");
            if (e) {
                fputs("<number>1</number>", f);
                p = e + 9;
                did_desktops = true;
                continue;
            }
        }
        if (strncmp(p, "<file>/var/lib/openbox/debian-menu.xml</file>", 45) == 0) {
            p += 45;          /* Debian's generated menu: ours lists the apps */
            continue;
        }
        if (!did_menu && strncmp(p, "<file>menu.xml</file>", 21) == 0) {
            fputs("<file>", f);
            xml_escape(f, menu);
            fputs("</file>", f);
            p += 21;
            did_menu = true;
            continue;
        }
        fputc(*p++, f);
    }
    fclose(f);
    free(text);
    return did_menu;
}

static pid_t start_wm(void) {
    char rc[640];
    bool have_rc = write_openbox_rc(rc, sizeof(rc));
    char *argv[] = {(char *)"openbox", (char *)"--sm-disable", have_rc ? (char *)"--config-file" : NULL,
                    have_rc ? rc : NULL, NULL};
    return spawn_helper(argv, -1);
}

/* ---------------------------------------------------------------- bus */

/*
 * Which services this display's bus may start. The desktop already runs its
 * session daemons on its own bus, with state that a second copy would fight
 * over (keyrings, FUSE mounts in $XDG_RUNTIME_DIR, indexes, accounts), and
 * other remote-access tools are never started here. So only a few essentials
 * may start, plus services that belong to an installed app (a DBusActivatable
 * app opened by another app needs that). Apps manage without the rest.
 */
static bool has_app_entry(const char *name) {
    char dir[1024], path[1200];
    const char *data_home = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (data_home && data_home[0] == '/') snprintf(dir, sizeof(dir), "%s/applications", data_home);
    else if (home) snprintf(dir, sizeof(dir), "%s/.local/share/applications", home);
    else dir[0] = '\0';
    if (dir[0]) {
        snprintf(path, sizeof(path), "%s/%s.desktop", dir, name);
        if (access(path, R_OK) == 0) return true;
    }
    const char *dirs = getenv("XDG_DATA_DIRS");
    if (!dirs || !dirs[0]) dirs = "/usr/local/share:/usr/share";
    for (const char *p = dirs; *p;) {
        size_t n = strcspn(p, ":");
        if (n > 0 && n < 900 && p[0] == '/') {
            snprintf(path, sizeof(path), "%.*s/applications/%s.desktop", (int)n, p, name);
            if (access(path, R_OK) == 0) return true;
        }
        p += n;
        if (*p == ':') p++;
    }
    return false;
}

static bool bus_name_allowed(const char *name) {
    static const char *const deny_prefix[] = {
        "org.freedesktop.secrets", "org.gnome.keyring", "org.freedesktop.impl.", "org.freedesktop.portal.",
        "org.gtk.vfs.", "org.a11y.", "org.gnome.OnlineAccounts", "org.gnome.Identity", "org.gnome.evolution.",
        "org.freedesktop.Notifications", "org.gnome.Shell", "org.gnome.SettingsDaemon",
        "org.gnome.SessionManager", "org.gnome.ScreenSaver", "org.gnome.Mutter", "org.freedesktop.Flatpak",
        "org.flatpak.", "org.bluez.", "org.freedesktop.IBus", "org.freedesktop.systemd1", "org.gnome.Extensions",
        "org.gnome.seahorse", "org.freedesktop.FileManager1", "io.snapcraft.SessionAgent",
        /* other remote-access software */
        "com.teamviewer.", "com.realvnc.", "com.anydesk.", "com.rustdesk.", "org.gnome.RemoteDesktop",
        "org.remmina.", "com.nomachine.", "com.parsec.", "com.splashtop.", NULL};
    static const char *const deny_part[] = {"Tracker", "SearchProvider", "Rygel", "RemoteDesktop", "Vnc", "VNC",
                                            NULL};
    static const char *const essential[] = {"ca.desrt.dconf", "org.gnome.Terminal", "org.gnome.evince.Daemon",
                                            "org.gtk.GLib.PACRunner", "io.snapcraft.Launcher",
                                            "io.snapcraft.Settings", NULL};
    for (int i = 0; deny_prefix[i]; ++i) {
        if (strncmp(name, deny_prefix[i], strlen(deny_prefix[i])) == 0) return false;
    }
    for (int i = 0; deny_part[i]; ++i) {
        if (strstr(name, deny_part[i])) return false;
    }
    for (int i = 0; essential[i]; ++i) {
        if (strcmp(name, essential[i]) == 0) return true;
    }
    return has_app_entry(name);
}

static void link_services_from(const char *dir, const char *into) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t len = strlen(e->d_name);
        if (len <= 8 || strcmp(e->d_name + len - 8, ".service") != 0) continue;
        char src[1024], dst[1024], text[4096];
        snprintf(src, sizeof(src), "%s/%s", dir, e->d_name);
        snprintf(dst, sizeof(dst), "%s/%s", into, e->d_name);
        if (access(dst, F_OK) == 0) continue;            /* an earlier directory wins */
        FILE *f = fopen(src, "r");
        if (!f) continue;
        size_t n = fread(text, 1, sizeof(text) - 1, f);
        fclose(f);
        text[n] = '\0';
        char *name = strstr(text, "\nName=");
        if (!name) continue;
        name += 6;
        name[strcspn(name, "\r\n")] = '\0';
        if (bus_name_allowed(name) && symlink(src, dst) != 0) { /* skip it */ }
    }
    closedir(d);
}

/* A session bus config of our own: same policy as a normal session, fewer services. */
static int write_bus_config(char *conf, size_t cap) {
    char svc[640];
    path_in(svc, sizeof(svc), "dbus-services");
    mkdir(svc, 0700);
    char dir[1024];
    const char *data_home = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (data_home && data_home[0] == '/') snprintf(dir, sizeof(dir), "%s/dbus-1/services", data_home);
    else if (home) snprintf(dir, sizeof(dir), "%s/.local/share/dbus-1/services", home);
    else dir[0] = '\0';
    if (dir[0]) link_services_from(dir, svc);
    const char *dirs = getenv("XDG_DATA_DIRS");
    if (!dirs || !dirs[0]) dirs = "/usr/local/share:/usr/share";
    for (const char *p = dirs; *p;) {
        size_t n = strcspn(p, ":");
        if (n > 0 && n < 900 && p[0] == '/') {
            snprintf(dir, sizeof(dir), "%.*s/dbus-1/services", (int)n, p);
            link_services_from(dir, svc);
        }
        p += n;
        if (*p == ':') p++;
    }
    link_services_from("/usr/share/dbus-1/services", svc);

    char bus[640];
    path_in(bus, sizeof(bus), "bus");
    path_in(conf, cap, "bus.conf");
    FILE *f = fopen(conf, "w");
    if (!f) return -1;
    fputs("<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\"\n"
          " \"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n<busconfig>\n"
          "  <type>session</type>\n  <keep_umask/>\n  <listen>unix:path=", f);
    xml_escape(f, bus);
    fputs("</listen>\n  <auth>EXTERNAL</auth>\n  <servicedir>", f);
    xml_escape(f, svc);
    fputs("</servicedir>\n  <policy context=\"default\">\n"
          "    <allow send_destination=\"*\" eavesdrop=\"true\"/>\n    <allow eavesdrop=\"true\"/>\n"
          "    <allow own=\"*\"/>\n  </policy>\n</busconfig>\n", f);
    fclose(f);
    return 0;
}

/* ---------------------------------------------------------- environment */

static void display_env(const char *xname) {
    static const char *const drop[] = {
        "XAUTHORITY", "WAYLAND_DISPLAY", "SESSION_MANAGER", "GNOME_SETUP_DISPLAY",
        "DESKTOP_AUTOSTART_ID", "GNOME_DESKTOP_SESSION_ID", "XDG_SESSION_DESKTOP",
        "DESKTOP_SESSION", "GDMSESSION", "GTK_MODULES", "GIO_LAUNCHED_DESKTOP_FILE",
        "GIO_LAUNCHED_DESKTOP_FILE_PID", "DBUS_SESSION_BUS_ADDRESS", "XDG_ACTIVATION_TOKEN",
        "DESKTOP_STARTUP_ID", "QT_ACCESSIBILITY", "INVOCATION_ID", "MANAGERPID", NULL};
    for (int i = 0; drop[i]; ++i) unsetenv(drop[i]);
    setenv("DISPLAY", xname, 1);
    setenv("XDG_CURRENT_DESKTOP", TR_APPS_DESKTOP, 1);
    setenv("XDG_SESSION_TYPE", "x11", 1);
    setenv("NO_AT_BRIDGE", "1", 1);
    setenv("GTK_A11Y", "none", 1);
    /*
     * GSettings: this display writes its own dconf database (its name ends up in
     * a D-Bus object path, so letters, digits and "_" only), and reads the
     * desktop's (read-only) underneath. Two dconf services must never write
     * the same file.
     */
    char profile[640];
    path_in(profile, sizeof(profile), "dconf-profile");
    write_text("dconf-profile", "user-db:remotex_display_%d\nuser-db:user\n", g_slot);
    setenv("DCONF_PROFILE", profile, 1);
}

/* ------------------------------------------------------------- control */

static void apps_reap(pid_t pid) {
    for (int i = 0; i < g_napps; ++i) {
        if (g_apps[i] == pid) {
            g_apps[i] = g_apps[--g_napps];
            return;
        }
    }
}

static pid_t launch(char *const argv[], char *err, size_t cap) {
    if (g_napps >= MAX_APPS) {
        snprintf(err, cap, "Too many apps are open on this display.");
        return -1;
    }
    int ep[2];
    if (pipe2(ep, O_CLOEXEC) != 0) {
        snprintf(err, cap, "Could not start the app.");
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        child_reset();
        setsid();
        child_fds(ep[1]);
        const char *home = getenv("HOME");
        if (home && chdir(home) != 0) { /* stay where we are */ }
        execvp(argv[0], argv);
        int e = errno;
        if (write(ep[1], &e, sizeof(e)) < 0) { /* nothing more to do */ }
        _exit(127);
    }
    close(ep[1]);
    if (pid < 0) {
        close(ep[0]);
        snprintf(err, cap, "Could not start the app.");
        return -1;
    }
    int e = 0;
    ssize_t n;
    do {
        n = read(ep[0], &e, sizeof(e));
    } while (n < 0 && errno == EINTR);
    close(ep[0]);
    if (n == (ssize_t)sizeof(e)) {
        waitpid(pid, NULL, 0);
        snprintf(err, cap, "Could not start %s: %s.", argv[0], strerror(e));
        return -1;
    }
    g_apps[g_napps++] = pid;
    return pid;
}

/* One request: "launch\0arg0\0arg1\0...". Reply: "ok PID" or "error MESSAGE". */
static void handle_control(int lfd) {
    int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (c < 0) return;
    struct ucred cred;
    socklen_t cl = sizeof(cred);
    char reply[300];
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &cl) != 0 || cred.uid != getuid()) {
        close(c);
        return;
    }
    struct pollfd pfd = {c, POLLIN, 0};
    char *msg = malloc(CONTROL_MSG_MAX + 1);
    ssize_t n = (msg && poll(&pfd, 1, 2000) == 1) ? recv(c, msg, CONTROL_MSG_MAX, 0) : -1;
    if (n <= 7 || memcmp(msg, "launch", 7) != 0 || msg[n - 1] != '\0') {
        snprintf(reply, sizeof(reply), "error Bad request.");
    } else {
        char *argv[TR_APP_ARGV_MAX + 1];
        int argc = 0;
        for (char *p = msg + 7; p < msg + n && argc < TR_APP_ARGV_MAX; p += strlen(p) + 1) argv[argc++] = p;
        argv[argc] = NULL;
        char err[256] = "";
        pid_t pid = argc > 0 && argv[0][0] ? launch(argv, err, sizeof(err)) : -1;
        if (pid > 0) snprintf(reply, sizeof(reply), "ok %d", (int)pid);
        else snprintf(reply, sizeof(reply), "error %s", err[0] ? err : "Bad request.");
    }
    free(msg);
    send(c, reply, strlen(reply), MSG_NOSIGNAL);
    close(c);
}

static int control_listen(void) {
    char path[600];
    path_in(path, sizeof(path), "control");
    unlink(path);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path)) return -1;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    mode_t old = umask(077);
    int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(old);
    if (rc != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------ X display numbers */

/* True when something accepts connections on this unix socket. */
static bool socket_alive(const char *path) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return true;
    bool alive = connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 || errno != ECONNREFUSED;
    close(fd);
    return alive;
}

static pid_t lock_owner(const char *lock) {
    char buf[32];
    int fd = open(lock, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return (pid_t)atoi(buf);
}

/*
 * Whether display :number may be taken. A number is free when nothing is there,
 * or when what is there is provably dead: a lock whose process is gone, a socket
 * that refuses connections. A socket with no lock counts as in use (the desktop's
 * own server may run without a lock file).
 */
static bool x_number_in_use(int number) {
    char lock[64], sock[64];
    snprintf(lock, sizeof(lock), "/tmp/.X%d-lock", number);
    snprintf(sock, sizeof(sock), "/tmp/.X11-unix/X%d", number);
    bool has_lock = access(lock, F_OK) == 0;
    bool has_sock = access(sock, F_OK) == 0;
    if (!has_lock && !has_sock) return false;
    if (has_lock) {
        pid_t owner = lock_owner(lock);
        if (owner <= 0 || kill(owner, 0) == 0 || errno == EPERM) return true;
    }
    return has_sock && socket_alive(sock);
}

/* An X server killed outright leaves its lock and socket behind: remove ours, only ours. */
static void cleanup_x_files(void) {
    if (g_xnum < 0 || g_xvfb > 0 || g_xpid <= 0) return;
    char lock[64], sock[64];
    snprintf(lock, sizeof(lock), "/tmp/.X%d-lock", g_xnum);
    snprintf(sock, sizeof(sock), "/tmp/.X11-unix/X%d", g_xnum);
    pid_t owner = lock_owner(lock);
    if (owner == g_xpid) unlink(lock);
    if (owner == -1 || owner == g_xpid) {
        struct stat st;
        if (lstat(sock, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == getuid() && !socket_alive(sock)) {
            unlink(sock);
        }
    }
}

/* ------------------------------------------------------------ shutdown */

/* Collects exited children; only pids still tracked are ever signalled. */
static void reap(pid_t pid) {
    if (pid == g_xvfb) g_xvfb = -1;
    else if (pid == g_dbus) g_dbus = -1;
    else if (pid == g_wm) g_wm = -1;
    else apps_reap(pid);
}

static void reap_all(void) {
    pid_t pid;
    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) reap(pid);
}

static void signal_all(int sig) {
    for (int i = 0; i < g_napps; ++i) {
        kill(-g_apps[i], sig);       /* the app's process group (it called setsid) */
    }
    if (g_wm > 0) kill(g_wm, sig);
    if (g_dbus > 0) kill(g_dbus, sig);
}

static void wait_for(bool (*done)(void), int ms) {
    int64_t deadline = now_ms() + ms;
    for (;;) {
        reap_all();
        if (done() || now_ms() >= deadline) return;
        usleep(20 * 1000);
    }
}

static bool helpers_gone(void) { return g_napps == 0 && g_wm < 0 && g_dbus < 0; }
static bool all_gone(void) { return helpers_gone() && g_xvfb < 0; }

static void stop_all(void) {
    remove_in("ready");
    remove_in("control");
    signal_all(SIGTERM);
    wait_for(helpers_gone, 1500);
    reap_all();
    signal_all(SIGKILL);
    reap_all();
    if (g_xvfb > 0) kill(g_xvfb, SIGTERM);
    wait_for(all_gone, 2000);
    if (g_xvfb > 0) kill(g_xvfb, SIGKILL);
    while (waitpid(-1, NULL, 0) > 0) {}
    g_xvfb = -1;
    cleanup_x_files();
}

static int fail(const char *msg) {
    fprintf(stderr, "[display %d] %s\n", g_slot, msg);
    write_text("error", "%s\n", msg);
    stop_all();
    return 1;
}

/* ------------------------------------------------------------------ main */

int tr_vdisplay_run_main(int argc, char **argv) {
    int w = TR_VDISPLAY_DEFAULT_W, h = TR_VDISPLAY_DEFAULT_H;
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) snprintf(g_dir, sizeof(g_dir), "%s", argv[++i]);
        else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) g_slot = atoi(argv[++i]);
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &w, &h) != 2) w = 0;
        }
    }
    struct stat st;
    if (!g_dir[0] || g_dir[0] != '/' || stat(g_dir, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != getuid() || (st.st_mode & 077) != 0 || g_slot < TR_VDISPLAY_FIRST_SLOT ||
        g_slot > TR_VDISPLAY_LAST_SLOT || w < 640 || w > 7680 || h < 480 || h > 4320) {
        fprintf(stderr, "usage: remotex virtual-display-run --dir DIR --slot %d..%d --size WxH\n"
                        "(DIR must be a 0700 folder of this user)\n",
                TR_VDISPLAY_FIRST_SLOT, TR_VDISPLAY_LAST_SLOT);
        return 2;
    }
    umask(077);
    ssize_t el = readlink("/proc/self/exe", g_exe, sizeof(g_exe) - 1);
    g_exe[el > 0 ? el : 0] = '\0';
    char *deleted = strstr(g_exe, " (deleted)");
    if (deleted) *deleted = '\0';
    remove_in("error");
    remove_in("ready");

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);
    int sfd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (sfd < 0) return fail("Could not set up signals.");

    /* 1. The X server, on a free display number from :20 up (low ones are the desktop's). */
    if (getrandom(g_cookie, sizeof(g_cookie), 0) != (ssize_t)sizeof(g_cookie)) return fail("No random numbers.");
    if (write_server_auth() != 0) return fail("Could not write the display's key.");
    char xname[32] = "";
    char line[256];
    int tries = 0;
    for (int number = TR_VDISPLAY_X_FIRST; number <= TR_VDISPLAY_X_LAST && tries < 8 && !xname[0]; ++number) {
        char lock[64], sock[64];
        snprintf(lock, sizeof(lock), "/tmp/.X%d-lock", number);
        snprintf(sock, sizeof(sock), "/tmp/.X11-unix/X%d", number);
        (void)lock;
        (void)sock;
        if (x_number_in_use(number)) continue;
        tries++;
        int dp[2];
        if (pipe2(dp, O_CLOEXEC) != 0) return fail("Could not start the display.");
        char disp[16], fdarg[16], screen[32], auth[640];
        snprintf(disp, sizeof(disp), ":%d", number);
        snprintf(fdarg, sizeof(fdarg), "%d", dp[1]);
        snprintf(screen, sizeof(screen), "%dx%dx24", w, h);
        path_in(auth, sizeof(auth), "xauth");
        fcntl(dp[1], F_SETFD, 0);
        /* -displayfd: the server writes its number there once it accepts connections. */
        char *xargv[] = {(char *)"Xvfb", disp, (char *)"-displayfd", fdarg, (char *)"-screen", (char *)"0",
                         screen, (char *)"-auth", auth, (char *)"-nolisten", (char *)"tcp",
                         (char *)"-noreset", (char *)"-dpi", (char *)"96", (char *)"+extension",
                         (char *)"RANDR", NULL};
        g_xvfb = spawn_helper(xargv, dp[1]);
        close(dp[1]);
        bool up = g_xvfb > 0 && read_line(dp[0], line, sizeof(line), 15000) == 0 && atoi(line) == number;
        close(dp[0]);
        if (up) {
            snprintf(xname, sizeof(xname), ":%d", number);
            g_xnum = number;
            g_xpid = g_xvfb;
        } else if (g_xvfb > 0) {
            /* Taken meanwhile, or it failed: stop it and try the next number. */
            kill(g_xvfb, SIGTERM);
            waitpid(g_xvfb, NULL, 0);
            g_xvfb = -1;
        }
    }
    if (!xname[0]) return fail("The display's X server didn't start.");
    char err[256];
    if (prepare_x(xname, err, sizeof(err)) != 0) return fail(err);
    write_text("display", "%s\n", xname);
    write_text("size", "%dx%d\n", w, h);

    /* 2. Its own session bus, so apps opened here open here. */
    display_env(xname);
    int bp[2];
    if (pipe2(bp, O_CLOEXEC) != 0) return fail("Could not start the display's bus.");
    char busaddr[700], conf[700], confarg[720], pfd[32];
    path_in(busaddr, sizeof(busaddr), "bus");
    unlink(busaddr);
    if (write_bus_config(conf, sizeof(conf)) != 0) return fail("Could not set up the display's bus.");
    snprintf(confarg, sizeof(confarg), "--config-file=%s", conf);
    snprintf(pfd, sizeof(pfd), "--print-address=%d", bp[1]);
    fcntl(bp[1], F_SETFD, 0);
    char *bargv[] = {(char *)"dbus-daemon", confarg, (char *)"--nofork", (char *)"--nopidfile",
                     (char *)"--nosyslog", pfd, NULL};
    g_dbus = spawn_helper(bargv, bp[1]);
    close(bp[1]);
    if (g_dbus < 0 || read_line(bp[0], line, sizeof(line), 10000) != 0 || strncmp(line, "unix:", 5) != 0) {
        close(bp[0]);
        return fail("The display's bus didn't start.");
    }
    close(bp[0]);
    setenv("DBUS_SESSION_BUS_ADDRESS", line, 1);

    /* 3. The window manager, with a menu of apps on right-click. */
    write_menu();
    g_wm = start_wm();
    if (g_wm < 0 || !wait_for_wm(xname, 10000)) return fail("The display's window manager didn't start.");

    /* 4. Ready: take requests. */
    int lfd = control_listen();
    if (lfd < 0) return fail("Could not open the display's control socket.");
    write_text("ready", "%d\n", (int)getpid());
    fprintf(stderr, "[display %d] ready on %s, %dx%d\n", g_slot, xname, w, h);

    int64_t wm_restarts[WM_RESTARTS_PER_MIN] = {0};
    int code = 0;
    for (;;) {
        struct pollfd fds[2] = {{sfd, POLLIN, 0}, {lfd, POLLIN, 0}};
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[1].revents & POLLIN) handle_control(lfd);
        if (!(fds[0].revents & POLLIN)) continue;
        struct signalfd_siginfo si;
        if (read(sfd, &si, sizeof(si)) != (ssize_t)sizeof(si)) continue;
        if (si.ssi_signo != SIGCHLD) {
            fprintf(stderr, "[display %d] stopping\n", g_slot);
            break;
        }
        bool fatal = false;
        pid_t pid;
        int status;
        while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
            (void)status;
            if (pid == g_xvfb) {
                g_xvfb = -1;
                write_text("error", "The display's X server stopped.\n");
                fatal = true;
            } else if (pid == g_dbus) {
                g_dbus = -1;
                write_text("error", "The display's bus stopped.\n");
                fatal = true;
            } else if (pid == g_wm) {
                g_wm = -1;
                int64_t t = now_ms();
                int recent = 0;
                for (int i = 0; i < WM_RESTARTS_PER_MIN; ++i) recent += wm_restarts[i] > t - 60000;
                if (recent >= WM_RESTARTS_PER_MIN) {
                    write_text("error", "The display's window manager keeps stopping.\n");
                    fatal = true;
                } else {
                    memmove(wm_restarts + 1, wm_restarts, sizeof(wm_restarts) - sizeof(wm_restarts[0]));
                    wm_restarts[0] = t;
                    g_wm = start_wm();
                }
            } else {
                apps_reap(pid);
            }
        }
        if (fatal) {
            code = 1;
            break;
        }
    }
    close(lfd);
    stop_all();
    close(sfd);
    return code;
}

int tr_vdisplay_open_main(int argc, char **argv) {
    int slot = 0;
    const char *id = NULL;
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) slot = atoi(argv[++i]);
        else id = argv[i];
    }
    tr_app_t app;
    if (!id || slot < TR_VDISPLAY_FIRST_SLOT || slot > TR_VDISPLAY_LAST_SLOT ||
        !tr_apps_find(id, TR_APPS_DESKTOP, &app)) {
        fprintf(stderr, "remotex: no app %s to open\n", id ? id : "(none)");
        return 2;
    }
    char buf[4096];
    char *largv[TR_APP_ARGV_MAX];
    if (tr_app_launch_argv(&app, slot, getenv("HOME"), buf, sizeof(buf), largv, TR_APP_ARGV_MAX) <= 0) {
        fprintf(stderr, "remotex: can't open %s\n", id);
        return 1;
    }
    execvp(largv[0], largv);
    fprintf(stderr, "remotex: can't open %s: %s\n", id, strerror(errno));
    return 1;
}
