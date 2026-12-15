/* RemoteX: the file browser keeps every path inside the root folder. */
#include "transfer/tr_files.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(2); }
    fputs(text, f);
    fclose(f);
}

static int resolve(const char *root, const char *rel, bool want_dir, char *rel_out) {
    char abs_path[PATH_MAX];
    char canon[PATH_MAX];
    int rc = tr_files_resolve(root, rel, want_dir, abs_path, sizeof(abs_path), canon, sizeof(canon));
    if (rel_out) snprintf(rel_out, PATH_MAX, "%s", rc == 0 ? canon : "");
    return rc;
}

int main(void) {
    char base[] = "/tmp/remotex-files-test-XXXXXX";
    if (!mkdtemp(base)) { perror("mkdtemp"); return 2; }
    char home[256], outside[256], p[PATH_MAX], q[PATH_MAX];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(outside, sizeof(outside), "%s/outside", base);
    mkdir(home, 0700);
    mkdir(outside, 0700);
    snprintf(p, sizeof(p), "%s/Documents", home); mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/Documents/report.txt", home); write_file(p, "hello");
    snprintf(p, sizeof(p), "%s/.secret", home); write_file(p, "x");
    snprintf(p, sizeof(p), "%s/secret.txt", outside); write_file(p, "outside");
    snprintf(p, sizeof(p), "%s/escape", home); CHECK(symlink(outside, p) == 0);
    snprintf(p, sizeof(p), "%s/escape.txt", home);
    snprintf(q, sizeof(q), "%s/secret.txt", outside); CHECK(symlink(q, p) == 0);
    snprintf(p, sizeof(p), "%s/docs", home); CHECK(symlink("Documents", p) == 0);
    snprintf(p, sizeof(p), "%s/broken", home); CHECK(symlink("nowhere", p) == 0);
    snprintf(p, sizeof(p), "%s/fifo", home); CHECK(mkfifo(p, 0600) == 0);

    char root[PATH_MAX];
    CHECK(tr_files_root(home, root, sizeof(root)));
    CHECK(!tr_files_root("relative/path", p, sizeof(p)));

    char rel[PATH_MAX];
    /* Allowed */
    CHECK(resolve(root, "", true, rel) == 0 && strcmp(rel, "") == 0);
    CHECK(resolve(root, "Documents", true, rel) == 0 && strcmp(rel, "Documents") == 0);
    CHECK(resolve(root, "Documents/", true, rel) == 0 && strcmp(rel, "Documents") == 0);
    CHECK(resolve(root, "Documents/report.txt", false, rel) == 0 &&
          strcmp(rel, "Documents/report.txt") == 0);
    CHECK(resolve(root, "docs/report.txt", false, rel) == 0 &&
          strcmp(rel, "Documents/report.txt") == 0);               /* link inside home */
    CHECK(resolve(root, ".secret", false, rel) == 0);

    /* Refused */
    CHECK(resolve(root, "..", true, NULL) == 400);
    CHECK(resolve(root, "Documents/../..", true, NULL) == 400);
    CHECK(resolve(root, "./Documents", true, NULL) == 400);
    CHECK(resolve(root, "/etc", true, NULL) == 400);
    CHECK(resolve(root, "/etc/passwd", false, NULL) == 400);
    CHECK(resolve(root, "escape", true, NULL) == 403);             /* link out of home */
    CHECK(resolve(root, "escape/secret.txt", false, NULL) == 403);
    CHECK(resolve(root, "escape.txt", false, NULL) == 403);
    CHECK(resolve(root, "missing", true, NULL) == 404);
    CHECK(resolve(root, "broken", false, NULL) == 404);
    CHECK(resolve(root, "Documents", false, NULL) == 400);         /* folder, not a file */
    CHECK(resolve(root, "Documents/report.txt", true, NULL) == 400);
    CHECK(resolve(root, "fifo", false, NULL) == 400);              /* not a regular file */
    CHECK(resolve(root, "bad\nname", false, NULL) == 400);
    CHECK(resolve(root, "bad\xff", false, NULL) == 400);

    /* Listing: links out of home, broken links and special files are left out. */
    tr_jb_t jb;
    tr_jb_init(&jb, 1024);
    bool truncated = true;
    int n = tr_files_list(root, root, &jb, 100, &truncated);
    size_t len = 0;
    char *json = tr_jb_take(&jb, &len);
    CHECK(n == 3);
    CHECK(!truncated);
    CHECK(json && strstr(json, "\"name\":\"Documents\",\"dir\":true"));
    CHECK(json && strstr(json, "\"name\":\".secret\",\"dir\":false,\"size\":1"));
    CHECK(json && strstr(json, "\"hidden\":true"));
    CHECK(json && strstr(json, "\"name\":\"docs\",\"dir\":true") && strstr(json, "\"link\":true"));
    CHECK(json && !strstr(json, "escape"));
    CHECK(json && !strstr(json, "broken"));
    CHECK(json && !strstr(json, "fifo"));
    free(json);

    tr_jb_init(&jb, 1024);
    n = tr_files_list(root, root, &jb, 2, &truncated);
    free(tr_jb_take(&jb, &len));
    CHECK(n == 2 && truncated);

    tr_jb_init(&jb, 64);
    snprintf(p, sizeof(p), "%s/missing", home);
    CHECK(tr_files_list(root, p, &jb, 10, &truncated) == -1);
    tr_jb_free(&jb);

    setenv("REMOTEX_DISABLE_FILE_BROWSER", "1", 1);
    CHECK(tr_files_disabled());
    setenv("REMOTEX_DISABLE_FILE_BROWSER", "0", 1);
    CHECK(!tr_files_disabled());

    char cmd[PATH_MAX + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", base);
    if (system(cmd) != 0) fprintf(stderr, "cleanup failed\n");

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("test_files: all checks passed\n");
    return 0;
}
