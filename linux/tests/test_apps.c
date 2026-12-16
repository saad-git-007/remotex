/* RemoteX: tests for the desktop app list (tr_apps.c). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_apps.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks, g_failed;
#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_failed++;                                                          \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

static bool parse(const char *text, tr_app_t *app) {
    return tr_app_parse(text, strlen(text), "t.desktop", "en_CA.UTF-8", TR_APPS_DESKTOP, app);
}

static int split(const char *exec, char **argv, char *buf, size_t cap) {
    return tr_app_exec_argv(exec, buf, cap, argv, TR_APP_ARGV_MAX);
}

static void test_parse(void) {
    tr_app_t a;
    CHECK(parse("[Desktop Entry]\nType=Application\nName=Files\nExec=nautilus --new-window %U\n", &a));
    CHECK(strcmp(a.name, "Files") == 0 && strcmp(a.id, "t.desktop") == 0 && !a.terminal);
    CHECK(strcmp(a.exec, "nautilus --new-window %U") == 0);

    /* The best translated name: en_CA, then en, then Name. */
    CHECK(parse("[Desktop Entry]\nType=Application\nName=Colour\nName[fr]=Couleur\nName[en]=Color\nExec=x\n", &a));
    CHECK(strcmp(a.name, "Color") == 0);
    CHECK(parse("[Desktop Entry]\nType=Application\nName=C\nName[en]=Color\nName[en_CA]=Colour\nExec=x\n", &a));
    CHECK(strcmp(a.name, "Colour") == 0);
    const char *c_locale = "[Desktop Entry]\nType=Application\nName=C\nName[en]=E\nExec=x\n";
    CHECK(tr_app_parse(c_locale, strlen(c_locale), "i", "C", TR_APPS_DESKTOP, &a) && strcmp(a.name, "C") == 0);

    /* Spaces around '=', CRLF, comments, escapes, terminal apps. */
    CHECK(parse("# x\r\n[Desktop Entry]\r\nType = Application\r\nName = Top\\sTool\r\nTerminal=true\r\nExec=htop\r\n", &a));
    CHECK(strcmp(a.name, "Top Tool") == 0 && a.terminal && strcmp(a.exec, "htop") == 0);

    /* Left out: not an app, hidden, no Exec, no name, other desktops. */
    CHECK(!parse("[Desktop Entry]\nType=Link\nName=L\nURL=https://x\n", &a));
    CHECK(!parse("[Desktop Entry]\nType=Application\nName=N\nNoDisplay=true\nExec=x\n", &a));
    CHECK(!parse("[Desktop Entry]\nType=Application\nName=N\nHidden=true\nExec=x\n", &a));
    CHECK(!parse("[Desktop Entry]\nType=Application\nName=N\n", &a));
    CHECK(!parse("[Desktop Entry]\nType=Application\nExec=x\n", &a));
    CHECK(!parse("[Desktop Entry]\nType=Application\nName=N\nOnlyShowIn=GNOME;Unity;\nExec=x\n", &a));
    CHECK(parse("[Desktop Entry]\nType=Application\nName=N\nOnlyShowIn=GNOME;X-RemoteX;\nExec=x\n", &a));
    CHECK(!parse("[Desktop Entry]\nType=Application\nName=N\nNotShowIn=X-RemoteX;\nExec=x\n", &a));
    CHECK(parse("[Desktop Entry]\nType=Application\nName=N\nNotShowIn=KDE;\nExec=x\n", &a));
    CHECK(!parse("[Desktop Entry]\nType=Application\nName=N\nExec=\"unterminated\n", &a));
    CHECK(!parse("Type=Application\nName=N\nExec=x\n", &a));          /* no group */
    CHECK(!parse("[Other]\nType=Application\nName=N\nExec=x\n", &a));

    /* Keys of later groups (actions) don't count. */
    CHECK(parse("[Desktop Entry]\nType=Application\nName=Web\nExec=browser %u\n"
                "[Desktop Action new]\nName=New\nExec=evil\n", &a));
    CHECK(strcmp(a.name, "Web") == 0 && strcmp(a.exec, "browser %u") == 0);

    /* Control characters never reach the viewer. */
    CHECK(parse("[Desktop Entry]\nType=Application\nName=A\\tB\nComment=c\\nd\nExec=x\n", &a));
    CHECK(strcmp(a.name, "A B") == 0 && strcmp(a.comment, "c d") == 0);

    /* A command too long to keep is refused, never cut; a long name is cut between characters. */
    char big[1400];
    char longexec[1200];
    memset(longexec, 'x', sizeof(longexec) - 1);
    longexec[sizeof(longexec) - 1] = '\0';
    snprintf(big, sizeof(big), "[Desktop Entry]\nType=Application\nName=N\nExec=%s\n", longexec);
    CHECK(!parse(big, &a));
    char longname[300] = "";
    for (int i = 0; i < 100; ++i) strcat(longname, "\xc3\xa9");      /* 200 bytes of é */
    snprintf(big, sizeof(big), "[Desktop Entry]\nType=Application\nName=%s\nExec=x\n", longname);
    CHECK(parse(big, &a) && strlen(a.name) == 126 && (unsigned char)a.name[125] == 0xa9);

    /* TryExec is kept for the list to check. */
    CHECK(parse("[Desktop Entry]\nType=Application\nName=N\nTryExec=/opt/n\nExec=n\n", &a));
    CHECK(strcmp(a.tryexec, "/opt/n") == 0);
}

static void test_exec(void) {
    char buf[512];
    char *argv[TR_APP_ARGV_MAX];
    CHECK(split("firefox %u", argv, buf, sizeof(buf)) == 1 && strcmp(argv[0], "firefox") == 0 && !argv[1]);
    CHECK(split("  gimp-2.10   %U  ", argv, buf, sizeof(buf)) == 1 && strcmp(argv[0], "gimp-2.10") == 0);
    CHECK(split("app --icon %i %c %k %f %F %d %D %n %N %v %m", argv, buf, sizeof(buf)) == 2);
    CHECK(strcmp(argv[1], "--icon") == 0);
    CHECK(split("env BAMF=/a/b.desktop /snap/bin/firefox %u", argv, buf, sizeof(buf)) == 3);
    CHECK(strcmp(argv[0], "env") == 0 && strcmp(argv[2], "/snap/bin/firefox") == 0);
    CHECK(split("sh -c \"echo \\\"hi there\\\" \\$HOME \\\\ \\`x\\`\"", argv, buf, sizeof(buf)) == 3);
    CHECK(strcmp(argv[2], "echo \"hi there\" $HOME \\ `x`") == 0);
    CHECK(split("printf 100%%", argv, buf, sizeof(buf)) == 2 && strcmp(argv[1], "100%") == 0);
    CHECK(split("a \"\" b", argv, buf, sizeof(buf)) == 3 && argv[1][0] == '\0');
    CHECK(split("a pre\"fix\"post", argv, buf, sizeof(buf)) == 2 && strcmp(argv[1], "prefixpost") == 0);
    CHECK(split("a --url=%u", argv, buf, sizeof(buf)) == 2 && strcmp(argv[1], "--url=") == 0);
    CHECK(split("a \"unterminated", argv, buf, sizeof(buf)) == -1);
    CHECK(split("a %z", argv, buf, sizeof(buf)) == -1);
    CHECK(split("a %", argv, buf, sizeof(buf)) == -1);
    CHECK(split("", argv, buf, sizeof(buf)) == -1);
    CHECK(split("%u %F", argv, buf, sizeof(buf)) == -1);
    CHECK(split("abcdefgh", argv, buf, 8) == -1);       /* doesn't fit */
    char many[TR_APP_ARGV_MAX * 2 + 8];
    memset(many, 0, sizeof(many));
    for (int i = 0; i < TR_APP_ARGV_MAX; ++i) strcat(many, "a ");
    CHECK(split(many, argv, buf, sizeof(buf)) == -1);    /* too many arguments */
}

static char g_tmp[256];

static void write_file(const char *rel, const char *text, mode_t mode) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", g_tmp, rel);
    for (char *s = path + strlen(g_tmp) + 1; *s; ++s) {
        if (*s == '/') {
            *s = '\0';
            mkdir(path, 0700);
            *s = '/';
        }
    }
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
    chmod(path, mode);
}

#define ENTRY(name, exec) "[Desktop Entry]\nType=Application\nName=" name "\nExec=" exec "\n"

static void test_list(void) {
    snprintf(g_tmp, sizeof(g_tmp), "/tmp/remotex-test-apps-XXXXXX");
    if (!mkdtemp(g_tmp)) {
        CHECK(false);
        return;
    }
    write_file("bin/zed", "#!/bin/sh\n", 0755);
    write_file("bin/alpha", "#!/bin/sh\n", 0755);
    write_file("bin/notexec", "#!/bin/sh\n", 0644);
    write_file("bin/firefox", "#!/bin/sh\n", 0755);
    write_file("bin/google-chrome", "#!/bin/sh\n", 0755);

    write_file("home/applications/shadow.desktop", ENTRY("Shadowed in home", "alpha") "Hidden=true\n", 0644);
    write_file("home/applications/mine.desktop", ENTRY("Mine", "zed --new"), 0644);
    write_file("sys/applications/shadow.desktop", ENTRY("Shadow", "alpha"), 0644);
    write_file("sys/applications/mine.desktop", ENTRY("Mine from system", "alpha"), 0644);
    write_file("sys/applications/alpha.desktop", ENTRY("alpha app", "alpha %U"), 0644);
    write_file("sys/applications/kde/sub.desktop", ENTRY("Beta in a folder", "alpha"), 0644);
    write_file("sys/applications/missing.desktop", ENTRY("Missing program", "not-installed-anywhere"), 0644);
    write_file("sys/applications/noexec.desktop", ENTRY("Not executable", "notexec"), 0644);
    write_file("sys/applications/tryexec.desktop", ENTRY("TryExec missing", "alpha") "TryExec=gone\n", 0644);
    write_file("sys/applications/gnome.desktop", ENTRY("GNOME only", "alpha") "OnlyShowIn=GNOME;\n", 0644);
    write_file("sys/applications/readme.txt", ENTRY("Not a desktop file", "alpha"), 0644);
    write_file("sys/applications/Zulu.desktop", ENTRY("zulu", "env A=1 zed"), 0644);
    write_file("other/applications/later.desktop", ENTRY("Later dir", "zed"), 0644);

    char saved_path[2048];
    snprintf(saved_path, sizeof(saved_path), "%s", getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
    char path[600], home[300], dirs[600];
    snprintf(path, sizeof(path), "%s/bin", g_tmp);
    snprintf(home, sizeof(home), "%s/home", g_tmp);
    snprintf(dirs, sizeof(dirs), "%s/sys:%s/other/", g_tmp, g_tmp);
    setenv("PATH", path, 1);
    setenv("XDG_DATA_HOME", home, 1);
    setenv("XDG_DATA_DIRS", dirs, 1);

    tr_app_t *apps = calloc(TR_APPS_MAX, sizeof(*apps));
    int n = tr_apps_list(TR_APPS_DESKTOP, apps, TR_APPS_MAX);
    const char *want[] = {"alpha app", "Beta in a folder", "Later dir", "Mine", "zulu"};
    CHECK(n == 5);
    for (int i = 0; i < n && i < 5; ++i) {
        if (strcmp(apps[i].name, want[i]) != 0) fprintf(stderr, "  got %d: %s\n", i, apps[i].name);
        CHECK(strcmp(apps[i].name, want[i]) == 0);
    }
    CHECK(n >= 2 && strcmp(apps[1].id, "kde-sub.desktop") == 0);
    CHECK(tr_apps_list(TR_APPS_DESKTOP, apps, 2) == 2);

    tr_app_t one;
    CHECK(tr_apps_find("mine.desktop", TR_APPS_DESKTOP, &one) && strcmp(one.name, "Mine") == 0);
    CHECK(!tr_apps_find("shadow.desktop", TR_APPS_DESKTOP, &one));
    CHECK(!tr_apps_find("missing.desktop", TR_APPS_DESKTOP, &one));
    CHECK(!tr_apps_find("../etc/passwd", TR_APPS_DESKTOP, &one));
    CHECK(!tr_apps_find("", TR_APPS_DESKTOP, &one));
    CHECK(tr_program_exists("alpha") && !tr_program_exists("notexec") && !tr_program_exists("gone"));

    /* Browsers get a profile of their own per display; other apps run as listed. */
    char buf[2048];
    char *argv[TR_APP_ARGV_MAX];
    tr_app_t ff;
    CHECK(parse(ENTRY("Firefox", "firefox %u"), &ff));
    int argc = tr_app_launch_argv(&ff, 3, home, buf, sizeof(buf), argv, TR_APP_ARGV_MAX);
    CHECK(argc == 3 && strcmp(argv[0], "firefox") == 0 && strcmp(argv[1], "--profile") == 0);
    char expect[700];
    struct stat st;
    if (access("/snap/bin/firefox", X_OK) == 0)
        snprintf(expect, sizeof(expect), "%s/snap/firefox/common/remotex/display-3", home);
    else
        snprintf(expect, sizeof(expect), "%s/.local/share/remotex/displays/3/firefox", home);
    CHECK(argc == 3 && strcmp(argv[2], expect) == 0);
    CHECK(stat(expect, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 077) == 0);

    tr_app_t gc;
    CHECK(parse(ENTRY("Chrome", "env X=1 /usr/bin/google-chrome --new-window %U"), &gc));
    argc = tr_app_launch_argv(&gc, 2, home, buf, sizeof(buf), argv, TR_APP_ARGV_MAX);
    snprintf(expect, sizeof(expect), "--user-data-dir=%s/.local/share/remotex/displays/2/google-chrome", home);
    CHECK(argc == 6 && strcmp(argv[2], "/usr/bin/google-chrome") == 0 && strcmp(argv[3], expect) == 0 &&
          strcmp(argv[4], "--password-store=basic") == 0 && strcmp(argv[5], "--new-window") == 0 && !argv[6]);

    tr_app_t plain;
    CHECK(parse(ENTRY("Plain", "zed --new %F"), &plain));
    argc = tr_app_launch_argv(&plain, 4, home, buf, sizeof(buf), argv, TR_APP_ARGV_MAX);
    CHECK(argc == 2 && strcmp(argv[0], "zed") == 0 && strcmp(argv[1], "--new") == 0);
    CHECK(tr_app_launch_argv(&plain, 0, home, buf, sizeof(buf), argv, TR_APP_ARGV_MAX) == -1);
    CHECK(tr_app_launch_argv(&plain, 100, home, buf, sizeof(buf), argv, TR_APP_ARGV_MAX) == -1);

    /* A terminal app runs in a terminal; none installed means it can't run. */
    tr_app_t term;
    CHECK(parse(ENTRY("Top", "htop") "Terminal=true\n", &term));
    CHECK(tr_app_launch_argv(&term, 2, home, buf, sizeof(buf), argv, TR_APP_ARGV_MAX) == -1);
    write_file("bin/x-terminal-emulator", "#!/bin/sh\n", 0755);
    argc = tr_app_launch_argv(&term, 2, home, buf, sizeof(buf), argv, TR_APP_ARGV_MAX);
    CHECK(argc == 3 && strcmp(argv[0], "x-terminal-emulator") == 0 && strcmp(argv[1], "-e") == 0 &&
          strcmp(argv[2], "htop") == 0);
    free(apps);

    setenv("PATH", saved_path, 1);
    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_tmp);
    if (system(cmd) != 0) fprintf(stderr, "could not remove %s\n", g_tmp);
}

int main(void) {
    test_parse();
    test_exec();
    test_list();
    if (g_failed) {
        fprintf(stderr, "test_apps: %d of %d checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("test_apps: %d checks passed\n", g_checks);
    return 0;
}
