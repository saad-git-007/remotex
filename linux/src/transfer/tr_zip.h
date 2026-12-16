#pragma once

/*
 * RemoteX folder download: writes a folder as a ZIP file to a callback while reading it,
 * so nothing is written to disk and memory use stays small. Files are compressed with
 * deflate; names are UTF-8; ZIP64 records are used when a size, offset or count needs
 * them.
 *
 * Left out, and counted as skipped: links to folders, broken links and links that lead
 * out of the root, special files, files and folders that can't be read, names that aren't
 * valid UTF-8 or contain control characters, and folders nested deeper than
 * TR_ZIP_MAX_DEPTH. Hidden files are included.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_ZIP_MAX_ITEMS 200000u
#define TR_ZIP_MAX_DEPTH 128

typedef struct {
    uint64_t files;
    uint64_t folders;    /* not counting the top folder */
    uint64_t bytes;      /* uncompressed size of the files */
    uint64_t skipped;
} tr_zip_stats_t;

typedef enum {
    TR_ZIP_OK = 0,
    TR_ZIP_ERR_OPEN,     /* the folder can't be opened, or isn't inside the root */
    TR_ZIP_ERR_TOO_MANY, /* more than max_items files and folders */
    TR_ZIP_ERR_READ,     /* the disk failed, or this process ran out of file descriptors */
    TR_ZIP_ERR_SINK,     /* the callback returned false */
    TR_ZIP_ERR_MEMORY,
} tr_zip_result_t;

/* Receives the ZIP file in order; read is how many bytes of the folder's files have been
 * read so far. Return false to stop. */
typedef bool (*tr_zip_sink_cb)(const void *data, size_t len, uint64_t read, void *userdata);

/* Count what tr_zip_folder would write, without reading the files' contents. */
tr_zip_result_t tr_zip_scan(const char *root_real, const char *abs_dir,
                            uint64_t max_items, tr_zip_stats_t *stats);

/*
 * Write abs_dir (a canonical path inside root_real) as a ZIP file. Everything in it is
 * placed under one folder called top_name. After a result other than TR_ZIP_OK the
 * output is incomplete and must not be passed off as a finished file.
 */
tr_zip_result_t tr_zip_folder(const char *root_real, const char *abs_dir, const char *top_name,
                              uint64_t max_items, tr_zip_sink_cb sink, void *userdata,
                              tr_zip_stats_t *stats);

#ifdef __cplusplus
}
#endif
