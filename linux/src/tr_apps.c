/*
 * RemoteX: installed desktop apps (freedesktop Desktop Entry spec 1.5), listed
 * for the viewer and launched on an extra display. See tr_apps.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_apps.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define ENTRY_MAX_BYTES (64 * 1024)
#define SEEN_MAX 2048

/* ------------------------------------------------------------- parsing */

static void copy_trim(char *dst, size_t cap, const char *s, size_t n) {
    while (n > 0 && (*s == ' ' || *s == '\t')) {
        s++;
        n--;
    }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(dst, s, n);
    dst[n] = '\0';
}

/* Undoes the key-file escapes \s \n \t \r \\ in place. */
static void keyfile_unescape(char *s) {
    char *w = s;
    for (const char *r = s; *r; ++r) {
        if (*r == '\\' && r[1]) {
            ++r;
            switch (*r) {
            case 's': *w++ = ' '; break;
            case 'n': *w++ = '\n'; break;
            case 't': *w++ = '\t'; break;
            case 'r': *w++ = '\r'; break;
            case '\\': *w++ = '\\'; break;
            default: *w++ = '\\'; *w++ = *r; break; /* not a key-file escape: Exec handles it */
            }
        } else {
            *w++ = *r;
        }
    }
    *w = '\0';
}

/*
 * Copies src into dst (cap bytes). Text that doesn't fit is cut at a UTF-8
 * character boundary; returns false when that happened.
 */
static bool put(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    bool fits = n < cap;
    if (!fits) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
    return fits;
}

/* True when `name` is one of the ';'-separated items of `list`. */
static bool list_has(const char *list, const char *name) {
    if (!list || !name || !name[0]) return false;
    size_t n = strlen(name);
    const char *p = list;
    while (*p) {
        const char *end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == n && strncmp(p, name, n) == 0) return true;
        if (!end) break;
        p = end + 1;
    }
    return false;
}

bool tr_app_parse(const char *text, size_t len, const char *id, const char *lang,
                  const char *desktop, tr_app_t *out) {
    if (!text || !id || !out) return false;
    memset(out, 0, sizeof(*out));
    if (!put(out->id, sizeof(out->id), id)) return false;

    /* "en_CA.UTF-8@euro" -> "en_CA" and "en". */
    char lang_full[32] = {0}, lang_short[16] = {0};
    if (lang && lang[0] && strcmp(lang, "C") != 0 && strcmp(lang, "POSIX") != 0) {
        size_t n = strcspn(lang, ".@");
        if (n < sizeof(lang_full)) {
            memcpy(lang_full, lang, n);
            lang_full[n] = '\0';
            size_t m = strcspn(lang_full, "_");
            if (m < sizeof(lang_short)) {
                memcpy(lang_short, lang_full, m);
                lang_short[m] = '\0';
            }
        }
    }

    char type[64] = {0}, only[512] = {0}, not_in[512] = {0};
    char name[128] = {0}, name_full[128] = {0}, name_short[128] = {0};
    bool no_display = false, hidden = false, in_entry = false, seen_entry = false, too_long = false;

    const char *p = text, *end = text + len;
    char line[2048];
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t n = nl ? (size_t)(nl - p) : (size_t)(end - p);
        const char *next = nl ? nl + 1 : end;
        if (n >= sizeof(line)) {      /* overlong line: skip it */
            p = next;
            continue;
        }
        memcpy(line, p, n);
        line[n] = '\0';
        p = next;
        if (n > 0 && line[n - 1] == '\r') line[--n] = '\0';
        if (line[0] == '#' || line[0] == '\0') continue;
        if (line[0] == '[') {
            if (seen_entry && in_entry) break;    /* the group ended */
            in_entry = strcmp(line, "[Desktop Entry]") == 0;
            seen_entry = seen_entry || in_entry;
            continue;
        }
        if (!in_entry) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        char key[96];
        copy_trim(key, sizeof(key), line, (size_t)(eq - line));
        char value[1536];
        copy_trim(value, sizeof(value), eq + 1, strlen(eq + 1));

        if (strcmp(key, "Type") == 0) put(type, sizeof(type), value);
        else if (strcmp(key, "NoDisplay") == 0) no_display = strcmp(value, "true") == 0;
        else if (strcmp(key, "Hidden") == 0) hidden = strcmp(value, "true") == 0;
        else if (strcmp(key, "Terminal") == 0) out->terminal = strcmp(value, "true") == 0;
        else if (strcmp(key, "OnlyShowIn") == 0) too_long |= !put(only, sizeof(only), value);
        else if (strcmp(key, "NotShowIn") == 0) too_long |= !put(not_in, sizeof(not_in), value);
        else if (strcmp(key, "TryExec") == 0) {
            keyfile_unescape(value);
            too_long |= !put(out->tryexec, sizeof(out->tryexec), value);
        } else if (strcmp(key, "Exec") == 0) {
            keyfile_unescape(value);
            too_long |= !put(out->exec, sizeof(out->exec), value);
        } else if (strcmp(key, "Comment") == 0) {
            keyfile_unescape(value);
            put(out->comment, sizeof(out->comment), value);
        } else if (strncmp(key, "Name", 4) == 0) {
            keyfile_unescape(value);
            if (strcmp(key, "Name") == 0) put(name, sizeof(name), value);
            else if (key[4] == '[' && key[strlen(key) - 1] == ']') {
                char loc[32];
                copy_trim(loc, sizeof(loc), key + 5, strlen(key + 5) - 1);
                if (lang_full[0] && strcmp(loc, lang_full) == 0)
                    put(name_full, sizeof(name_full), value);
                else if (lang_short[0] && strcmp(loc, lang_short) == 0)
                    put(name_short, sizeof(name_short), value);
            }
        }
    }

    if (!seen_entry || too_long || strcmp(type, "Application") != 0 || no_display || hidden) return false;
    if (only[0] && !list_has(only, desktop)) return false;
    if (not_in[0] && list_has(not_in, desktop)) return false;
    const char *best = name_full[0] ? name_full : name_short[0] ? name_short : name;
    if (!best[0] || !out->exec[0]) return false;
    put(out->name, sizeof(out->name), best);
    /* Names and comments are shown to the user: no control characters. */
    for (char *c = out->name; *c; ++c) if ((unsigned char)*c < 0x20) *c = ' ';
    for (char *c = out->comment; *c; ++c) if ((unsigned char)*c < 0x20) *c = ' ';
    char buf[1024];
    char *argv[TR_APP_ARGV_MAX];
    return tr_app_exec_argv(out->exec, buf, sizeof(buf), argv, TR_APP_ARGV_MAX) > 0;
}

/* --------------------------------------------------------------- Exec */

static bool is_field_code(char c) {
    return c && strchr("fFuUdDnNickvm", c) != NULL;
}

int tr_app_exec_argv(const char *exec, char *buf, size_t cap, char **argv, int max_argv) {
    if (!exec || !buf || cap == 0 || !argv || max_argv < 2) return -1;
    size_t w = 0;
    int argc = 0;
    const char *p = exec;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (argc >= max_argv - 1) return -1;
        size_t start = w;
        bool literal = false;   /* the argument has text that isn't a field code */
        while (*p && *p != ' ' && *p != '\t') {
            char c = *p++;
            if (c == '"') {
                literal = true;
                for (;;) {
                    char q = *p++;
                    if (!q) return -1;               /* unterminated quote */
                    if (q == '"') break;
                    if (q == '\\' && *p && strchr("\"`$\\", *p)) q = *p++;
                    else if (q == '%' && *p == '%') p++;
                    if (w + 1 >= cap) return -1;
                    buf[w++] = q;
                }
            } else if (c == '%') {
                char d = *p;
                if (d == '%') {
                    p++;
                    if (w + 1 >= cap) return -1;
                    buf[w++] = '%';
                    literal = true;
                } else if (is_field_code(d)) {
                    p++;                              /* dropped: no files or URLs to pass */
                } else {
                    return -1;
                }
            } else {
                if (w + 1 >= cap) return -1;
                buf[w++] = c;
                literal = true;
            }
        }
        if (!literal) {           /* only field codes: no argument at all */
            w = start;
            continue;
        }
        if (w + 1 >= cap) return -1;
        buf[w++] = '\0';
        argv[argc++] = buf + start;
    }
    argv[argc] = NULL;
    return argc > 0 ? argc : -1;
}

/* ------------------------------------------------------------ listing */

/* Where `name` runs from: itself when it has a slash, else the first match in $PATH. */
static bool find_program(const char *name, char *out, size_t cap) {
    if (!name || !name[0]) return false;
    struct stat st;
    if (strchr(name, '/')) {
        if (stat(name, &st) != 0 || !S_ISREG(st.st_mode) || access(name, X_OK) != 0) return false;
        return snprintf(out, cap, "%s", name) < (int)cap;
    }
    const char *path = getenv("PATH");
    if (!path || !path[0]) path = "/usr/local/bin:/usr/bin:/bin";
    const char *p = path;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t n = colon ? (size_t)(colon - p) : strlen(p);
        if (n > 0 && n < 512) {
            char full[1024];
            snprintf(full, sizeof(full), "%.*s/%s", (int)n, p, name);
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && access(full, X_OK) == 0)
                return snprintf(out, cap, "%s", full) < (int)cap;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

bool tr_program_exists(const char *name) {
    char full[1024];
    return find_program(name, full, sizeof(full));
}

/* The program an Exec runs, past an "env VAR=value ..." prefix. */
static int program_index(char **argv, int argc) {
    int i = 0;
    if (argc > 0 && (strcmp(argv[0], "env") == 0 || strcmp(argv[0], "/usr/bin/env") == 0)) {
        i = 1;
        while (i < argc && (argv[i][0] == '-' || (strchr(argv[i], '=') && argv[i][0] != '/'))) i++;
    }
    return i < argc ? i : -1;
}

static bool launchable(const tr_app_t *app) {
    if (app->tryexec[0] && !tr_program_exists(app->tryexec)) return false;
    char buf[1024];
    char *argv[TR_APP_ARGV_MAX];
    int argc = tr_app_exec_argv(app->exec, buf, sizeof(buf), argv, TR_APP_ARGV_MAX);
    int prog = argc > 0 ? program_index(argv, argc) : -1;
    return prog >= 0 && tr_program_exists(argv[prog]);
}

typedef struct {
    tr_app_t *out;
    int max;
    int count;
    const char *desktop;
    const char *lang;
    const char *want;          /* tr_apps_find: stop at this id */
    bool found;
    char (*seen)[128];
    int seen_count;
} walk_t;

static bool seen_add(walk_t *wk, const char *id) {
    for (int i = 0; i < wk->seen_count; ++i) {
        if (strcmp(wk->seen[i], id) == 0) return false;
    }
    if (wk->seen_count < SEEN_MAX) snprintf(wk->seen[wk->seen_count++], 128, "%s", id);
    return true;
}

static void consider(walk_t *wk, const char *path, const char *id) {
    if (wk->want && strcmp(wk->want, id) != 0) return;
    if (!seen_add(wk, id)) return;   /* an earlier directory has this id (maybe hiding it) */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && errno == ELOOP) fd = open(path, O_RDONLY | O_CLOEXEC);   /* a symlinked entry */
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > ENTRY_MAX_BYTES) {
        close(fd);
        return;
    }
    char *text = malloc((size_t)st.st_size + 1);
    if (!text) {
        close(fd);
        return;
    }
    ssize_t n = read(fd, text, (size_t)st.st_size);
    close(fd);
    if (n <= 0) {
        free(text);
        return;
    }
    text[n] = '\0';
    tr_app_t app;
    if (tr_app_parse(text, (size_t)n, id, wk->lang, wk->desktop, &app) && launchable(&app) &&
        wk->count < wk->max) {
        wk->out[wk->count++] = app;
        if (wk->want) wk->found = true;
    }
    free(text);
}

static void walk_dir(walk_t *wk, const char *dir, const char *prefix, int depth) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && wk->count < wk->max && !wk->found) {
        if (e->d_name[0] == '.') continue;
        char path[1024], id[128];
        if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) continue;
        if (snprintf(id, sizeof(id), "%s%s", prefix, e->d_name) >= (int)sizeof(id)) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 2) {
                char sub[128];
                if (snprintf(sub, sizeof(sub), "%s-", id) < (int)sizeof(sub)) walk_dir(wk, path, sub, depth + 1);
            }
            continue;
        }
        size_t len = strlen(e->d_name);
        if (len > 8 && strcmp(e->d_name + len - 8, ".desktop") == 0) consider(wk, path, id);
    }
    closedir(d);
}

static void walk_all(walk_t *wk) {
    char dir[1024];
    const char *home_data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (home_data && home_data[0] == '/') snprintf(dir, sizeof(dir), "%s/applications", home_data);
    else if (home && home[0] == '/') snprintf(dir, sizeof(dir), "%s/.local/share/applications", home);
    else dir[0] = '\0';
    if (dir[0]) walk_dir(wk, dir, "", 0);

    const char *dirs = getenv("XDG_DATA_DIRS");
    if (!dirs || !dirs[0]) dirs = "/usr/local/share:/usr/share";
    const char *p = dirs;
    while (*p && !wk->found) {
        const char *colon = strchr(p, ':');
        size_t n = colon ? (size_t)(colon - p) : strlen(p);
        while (n > 1 && p[n - 1] == '/') n--;
        if (n > 0 && n < 900 && p[0] == '/') {
            snprintf(dir, sizeof(dir), "%.*s/applications", (int)n, p);
            walk_dir(wk, dir, "", 0);
        }
        if (!colon) break;
        p = colon + 1;
    }
}

static int by_name(const void *a, const void *b) {
    const tr_app_t *x = a, *y = b;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->id, y->id);
}

int tr_apps_list(const char *desktop, tr_app_t *out, int max) {
    if (!out || max <= 0) return 0;
    walk_t wk = {.out = out, .max = max, .desktop = desktop, .lang = getenv("LANG")};
    wk.seen = calloc(SEEN_MAX, sizeof(*wk.seen));
    if (!wk.seen) return 0;
    walk_all(&wk);
    free(wk.seen);
    qsort(out, (size_t)wk.count, sizeof(*out), by_name);
    return wk.count;
}

bool tr_apps_find(const char *id, const char *desktop, tr_app_t *out) {
    if (!id || !id[0] || !out) return false;
    walk_t wk = {.out = out, .max = 1, .desktop = desktop, .lang = getenv("LANG"), .want = id};
    wk.seen = calloc(SEEN_MAX, sizeof(*wk.seen));
    if (!wk.seen) return false;
    walk_all(&wk);
    free(wk.seen);
    return wk.found;
}

/* ------------------------------------------------------------ snap apps */

static const char *g_snap_bin = "/snap/bin";

void tr_apps_set_snap_bin(const char *dir) { g_snap_bin = dir && dir[0] == '/' ? dir : "/snap/bin"; }

static bool snap_part_ok(const char *s, size_t n, bool snap_name) {
    if (n == 0 || n > 64 || s[0] == '-') return false;
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
                  (snap_name ? c == '_' : (c >= 'A' && c <= 'Z'));
        if (!ok) return false;
    }
    return true;
}

static bool new_uuid(char out[37]) {
    int fd = open("/proc/sys/kernel/random/uuid", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, out, 36);
        close(fd);
        if (n == 36) {
            out[36] = '\0';
            return true;
        }
    }
    unsigned char b[16];
    if (getrandom(b, sizeof(b), 0) != (ssize_t)sizeof(b)) return false;
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2],
             b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return true;
}

bool tr_app_snap_scope(const char *program, char *unit, size_t cap) {
    char path[1024];
    if (!unit || cap == 0 || !find_program(program, path, sizeof(path))) return false;
    size_t bin = strlen(g_snap_bin);
    if (strncmp(path, g_snap_bin, bin) != 0 || path[bin] != '/' || strchr(path + bin + 1, '/')) return false;
    /* /snap/bin/<command> links to /usr/bin/snap; an alias links to another command there. */
    char cmd[256], link[1024];
    if (snprintf(cmd, sizeof(cmd), "%s", path + bin + 1) >= (int)sizeof(cmd)) return false;
    for (int hop = 0;; ++hop) {
        char entry[1400];
        snprintf(entry, sizeof(entry), "%s/%s", g_snap_bin, cmd);
        ssize_t n = readlink(entry, link, sizeof(link) - 1);
        if (n <= 0) return false;
        link[n] = '\0';
        const char *base = strrchr(link, '/');
        if (base && strcmp(base + 1, "snap") == 0) break;
        if (hop > 0 || base || snprintf(cmd, sizeof(cmd), "%s", link) >= (int)sizeof(cmd)) return false;
    }
    /* "<snap>" is app <snap> of snap <snap> and "<snap>.<app>" app <app>; a parallel
     * install "<snap>_<key>" keeps its key in the snap's part only. */
    const char *dot = strchr(cmd, '.');
    size_t snap_len = dot ? (size_t)(dot - cmd) : strlen(cmd);
    const char *app = dot ? dot + 1 : cmd;
    size_t app_len = dot ? strlen(app) : strcspn(cmd, "_");
    char id[37];
    if (!snap_part_ok(cmd, snap_len, true) || !snap_part_ok(app, app_len, false) || !new_uuid(id)) return false;
    int n = snprintf(unit, cap, "snap.%.*s.%.*s-%s.scope", (int)snap_len, cmd, (int)app_len, app, id);
    return n > 0 && (size_t)n < cap;
}

/* systemd-run reaches the user's systemd through its private socket, whatever
 * session bus the display gives its apps. */
static bool user_systemd_reachable(void) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || rt[0] != '/' || !tr_program_exists("systemd-run")) return false;
    char sock[700];
    struct stat st;
    snprintf(sock, sizeof(sock), "%s/systemd/private", rt);
    return stat(sock, &st) == 0 && S_ISSOCK(st.st_mode);
}

/* ------------------------------------------------------------ launching */

static const char *base_name(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool name_in(const char *name, const char *const *list) {
    for (int i = 0; list[i]; ++i) {
        if (strcmp(name, list[i]) == 0) return true;
    }
    return false;
}

static int mkdirs(const char *path) {
    char tmp[1024];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) return -1;
    for (char *s = tmp + 1; *s; ++s) {
        if (*s != '/') continue;
        *s = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
        *s = '/';
    }
    return (mkdir(tmp, 0700) == 0 || errno == EEXIST) ? 0 : -1;
}

int tr_app_launch_argv(const tr_app_t *app, int slot, const char *home, char *buf, size_t cap,
                       char **argv, int max_argv) {
    if (!app || !buf || !argv || max_argv < 8 || slot < 1 || slot > 99) return -1;
    char *exec_argv[TR_APP_ARGV_MAX];
    size_t half = cap / 2;
    int argc = tr_app_exec_argv(app->exec, buf, half, exec_argv, TR_APP_ARGV_MAX);
    int prog = argc > 0 ? program_index(exec_argv, argc) : -1;
    if (prog < 0) return -1;
    char *extra = buf + half;          /* room for added arguments */
    size_t extra_cap = cap - half, used = 0;
    const char *added[4] = {0};
    int nadded = 0;

    static const char *const firefoxes[] = {"firefox", "firefox-esr", "firefox-bin", NULL};
    static const char *const chromes[] = {"google-chrome", "google-chrome-stable", "google-chrome-beta",
                                          "google-chrome-unstable", "chromium", "chromium-browser",
                                          "microsoft-edge", "microsoft-edge-stable", "brave-browser",
                                          "brave-browser-stable", "vivaldi", "vivaldi-stable", NULL};
    const char *prog_name = base_name(exec_argv[prog]);
    bool firefox = name_in(prog_name, firefoxes);
    bool chrome = name_in(prog_name, chromes);
    if ((firefox || chrome) && home && home[0] == '/') {
        /* Snap browsers can only write under ~/snap/<name>/common. */
        const char *snap = NULL;
        char snap_cmd[600];
        snprintf(snap_cmd, sizeof(snap_cmd), "%s/firefox", g_snap_bin);
        if (firefox && access(snap_cmd, X_OK) == 0) snap = "firefox";
        snprintf(snap_cmd, sizeof(snap_cmd), "%s/chromium", g_snap_bin);
        if (chrome && strncmp(prog_name, "chromium", 8) == 0 && access(snap_cmd, X_OK) == 0) snap = "chromium";
        char dir[768];
        if (snap) snprintf(dir, sizeof(dir), "%s/snap/%s/common/remotex/display-%d", home, snap, slot);
        else snprintf(dir, sizeof(dir), "%s/.local/share/remotex/displays/%d/%s", home, slot, prog_name);
        if (mkdirs(dir) != 0) return -1;
        int n;
        if (firefox) {
            n = snprintf(extra + used, extra_cap - used, "--profile");
            if (n < 0 || (size_t)n + 1 > extra_cap - used) return -1;
            added[nadded++] = extra + used;
            used += (size_t)n + 1;
            n = snprintf(extra + used, extra_cap - used, "%s", dir);
        } else {
            n = snprintf(extra + used, extra_cap - used, "--user-data-dir=%s", dir);
            if (n < 0 || (size_t)n + 1 > extra_cap - used) return -1;
            added[nadded++] = extra + used;
            used += (size_t)n + 1;
            /* No GNOME keyring on an extra display: don't wait for one. */
            n = snprintf(extra + used, extra_cap - used, "--password-store=basic");
        }
        if (n < 0 || (size_t)n + 1 > extra_cap - used) return -1;
        added[nadded++] = extra + used;
        used += (size_t)n + 1;
    }

    int out = 0;
    if (app->terminal) {
        if (tr_program_exists("x-terminal-emulator")) {
            argv[out++] = (char *)"x-terminal-emulator";
            argv[out++] = (char *)"-e";
        } else if (tr_program_exists("gnome-terminal")) {
            argv[out++] = (char *)"gnome-terminal";
            argv[out++] = (char *)"--";
        } else if (tr_program_exists("xterm")) {
            argv[out++] = (char *)"xterm";
            argv[out++] = (char *)"-e";
        } else {
            return -1;
        }
    }
    /* A snap gets its scope made first (systemd-run then runs it in place, same pid). */
    static const char *const scope_run[] = {"systemd-run", "--user", "--scope", "--quiet", "--collect"};
    char unit[300];
    if (!app->terminal && user_systemd_reachable() && tr_app_snap_scope(exec_argv[prog], unit, sizeof(unit))) {
        int n = snprintf(extra + used, extra_cap - used, "--unit=%s", unit);
        if (n < 0 || (size_t)n + 1 > extra_cap - used) return -1;
        for (size_t k = 0; k < sizeof(scope_run) / sizeof(*scope_run); ++k) argv[out++] = (char *)scope_run[k];
        argv[out++] = extra + used;
        used += (size_t)n + 1;
        argv[out++] = (char *)"--";
    }
    for (int i = 0; i < argc; ++i) {
        if (out + nadded + 1 >= max_argv) return -1;
        argv[out++] = exec_argv[i];
        if (i == prog) {
            for (int k = 0; k < nadded; ++k) argv[out++] = (char *)added[k];
        }
    }
    argv[out] = NULL;
    return out;
}
