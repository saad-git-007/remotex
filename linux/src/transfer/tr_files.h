#pragma once

/*
 * RemoteX file browser: paths the viewer sends are relative to one root folder (the
 * user's home). Every path is resolved with realpath() and must stay inside the root,
 * so "..", absolute paths and symbolic links that lead out of the root are refused.
 */

#include <stdbool.h>
#include <stddef.h>

#include "tr_json.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TR_FILES_MAX_ENTRIES 5000

/* Resolve the canonical root folder (realpath of raw_root). Returns false on failure. */
bool tr_files_root(const char *raw_root, char *out, size_t cap);

/*
 * Resolve rel (relative to root_real, "" for the root itself) to an absolute path.
 * want_dir selects a folder or a regular file. Returns 0 on success, or an HTTP status:
 * 400 for a malformed path or the wrong kind of entry, 403 for a path outside the root,
 * 404 when it doesn't exist. On success abs_out holds the absolute path and rel_out
 * the canonical path relative to the root ("" for the root).
 */
int tr_files_resolve(const char *root_real, const char *rel, bool want_dir,
                     char *abs_out, size_t abs_cap, char *rel_out, size_t rel_cap);

/*
 * Write the entries of abs_dir as a JSON array value (the caller has written the key).
 * Each entry: {"name","dir","size","mtime","hidden"} plus "link":true for a symbolic
 * link. Skipped: ".", "..", names that aren't valid UTF-8 or contain control
 * characters, special files, and links that are broken or lead out of root_real.
 * Returns the number written, or -1 if the folder can't be opened.
 */
int tr_files_list(const char *root_real, const char *abs_dir, tr_jb_t *jb,
                  size_t max_entries, bool *truncated);

/* True if s is valid UTF-8 without control characters. */
bool tr_files_valid_name(const char *s);

/* Is path equal to root or inside it? Both must be canonical. */
bool tr_files_inside_root(const char *root, const char *path);

/* True when the file browser is turned off with REMOTEX_DISABLE_FILE_BROWSER. */
bool tr_files_disabled(void);

#ifdef __cplusplus
}
#endif
