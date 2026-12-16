/*
 * RemoteX: command-line harness for the folder ZIP writer, driven by
 * tests/linux/test_zip.py, which builds the folders and reads the results.
 *
 *   test_zip scan  ROOT DIR MAX_ITEMS
 *   test_zip write ROOT DIR MAX_ITEMS TOP_NAME OUT_FILE [STOP_AFTER_BYTES]
 *
 * Prints "result=N files=N folders=N bytes=N skipped=N read=N".
 */
#include "transfer/tr_files.h"
#include "transfer/tr_zip.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    FILE *out;
    uint64_t written;
    uint64_t stop_after;
    uint64_t read;
} sink_t;

static bool sink(const void *data, size_t len, uint64_t read, void *userdata) {
    sink_t *s = (sink_t *)userdata;
    if (read < s->read) return false; /* progress never goes back */
    s->read = read;
    s->written += len;
    if (s->stop_after && s->written > s->stop_after) return false;
    return fwrite(data, 1, len, s->out) == len;
}

int main(int argc, char **argv) {
    char root[PATH_MAX];
    if (argc < 5 || !tr_files_root(argv[2], root, sizeof(root))) {
        fprintf(stderr, "usage: test_zip scan|write ROOT DIR MAX_ITEMS [TOP_NAME OUT_FILE [STOP_AFTER]]\n");
        return 2;
    }
    const uint64_t max_items = strtoull(argv[4], NULL, 10);
    tr_zip_stats_t st = {0};
    tr_zip_result_t rc;
    uint64_t read = 0;
    if (strcmp(argv[1], "scan") == 0) {
        rc = tr_zip_scan(root, argv[3], max_items, &st);
    } else if (strcmp(argv[1], "write") == 0 && argc >= 7) {
        sink_t s = { .out = fopen(argv[6], "wb"), .stop_after = argc > 7 ? strtoull(argv[7], NULL, 10) : 0 };
        if (!s.out) {
            perror(argv[6]);
            return 2;
        }
        rc = tr_zip_folder(root, argv[3], argv[5], max_items, sink, &s, &st);
        fclose(s.out);
        read = s.read;
    } else {
        return 2;
    }
    printf("result=%d files=%" PRIu64 " folders=%" PRIu64 " bytes=%" PRIu64 " skipped=%" PRIu64
           " read=%" PRIu64 "\n",
           (int)rc, st.files, st.folders, st.bytes, st.skipped, read);
    return 0;
}
