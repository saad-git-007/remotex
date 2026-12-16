#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tr_transfer tr_transfer_t;

typedef struct {
    int fd;                     /* >= 0 for file upload, -1 for directory creation */
    char temp_path[1024];       /* Hidden sibling temp file path while uploading */
    char target_dir[1024];      /* Parent directory for final destination */
    char requested_leaf[256];   /* Sanitized requested leaf filename */
    char tid_clean[64];         /* Sanitized clipboard transfer ID, if any */
    char full_path[1024];       /* Absolute path on disk */
    char leaf_name[256];        /* Final sanitized filename */
    char rel_path[512];         /* Relative path for clipboard/response */
    char lease_key[1024];       /* Non-empty when holding a probedFolders lease */
} tr_upload_handle_t;

tr_transfer_t *tr_transfer_create(void);
void tr_transfer_destroy(tr_transfer_t *t);

/* Phase 2 dynamic drag-drop folder allowlist (15-min sliding lease) */
bool tr_transfer_register_probed_folder(tr_transfer_t *t, const char *raw_path);
void tr_transfer_release_folder_lease(tr_transfer_t *t, const char *lease_key);

/* Create an upload file (or directory when is_dir == true).
 * Returns 0 on success, -1 on failure (sets *http_status and err_out).
 * Caller MUST close out->fd (if >= 0) and call tr_transfer_release_folder_lease(t, out->lease_key). */
int tr_transfer_begin_upload(tr_transfer_t *t,
                             const char *raw_filename,
                             const char *destination,
                             const char *raw_rel_path,
                             const char *transfer_id,
                             const char *raw_dest_path,
                             bool is_dir,
                             tr_upload_handle_t *out,
                             int *http_status,
                             char *err_out,
                             size_t err_cap);

/* Abort an in-progress upload: closes fd, unlinks partial file, releases folder lease. */
void tr_transfer_abort_upload(tr_transfer_t *t, tr_upload_handle_t *h);

/* Finish a successful upload: closes fd, atomically publishes temp file to a unique
 * final path, and releases folder lease (refreshing 15-min TTL).
 * Returns 0 on success, -1 on failure (unlinking temp file on error). */
int tr_transfer_finish_upload(tr_transfer_t *t, tr_upload_handle_t *h);

/* Download token registry. RemoteX: folder registers a folder, which is sent as a ZIP file. */
bool tr_transfer_register_download(tr_transfer_t *t, const char *filepath,
                                   const char *display_name, bool folder, uint64_t total,
                                   char *token_out, size_t token_cap);
bool tr_transfer_lookup_download(tr_transfer_t *t, const char *token,
                                 char *path_out, size_t path_cap,
                                 char *name_out, size_t name_cap, bool *folder_out);

/*
 * RemoteX: how far a download has got. The host records it while sending, and the viewer
 * asks for it, because a page can't see the progress of a download the browser makes.
 */
typedef enum {
    TR_DOWNLOAD_WAITING = 0, /* the browser hasn't asked for it yet */
    TR_DOWNLOAD_RUNNING,
    TR_DOWNLOAD_DONE,
    TR_DOWNLOAD_FAILED,
    TR_DOWNLOAD_CANCELLED,
} tr_download_state_t;

typedef struct {
    tr_download_state_t state;
    uint64_t total;  /* bytes of the file, or of all the files in the folder */
    uint64_t read;   /* how many of those have been read */
    uint64_t sent;   /* bytes of the response given to the network */
    uint64_t queued; /* of those, not acknowledged yet */
} tr_download_progress_t;

/* Start counting. Returns an id for the calls below, so a repeated request for the same
 * link can't disturb the newer one's progress. 0 if the token is unknown. */
uint32_t tr_transfer_download_start(tr_transfer_t *t, const char *token);
/* Returns false when the download was cancelled and must stop. */
bool tr_transfer_download_update(tr_transfer_t *t, const char *token, uint32_t run,
                                 uint64_t read, uint64_t sent, uint64_t queued);
void tr_transfer_download_finish(tr_transfer_t *t, const char *token, uint32_t run, bool ok);
bool tr_transfer_download_progress(tr_transfer_t *t, const char *token, tr_download_progress_t *out);
/* Stop a download and make its link useless. */
bool tr_transfer_download_cancel(tr_transfer_t *t, const char *token);

/* Clipboard bridge (calls tr_clipboard_read / tr_clipboard_write from tr_input.h) */
char *tr_transfer_clipboard_get_text(tr_transfer_t *t);
int tr_transfer_clipboard_set_text(tr_transfer_t *t, const char *text, size_t len);
int tr_transfer_clipboard_set_html(tr_transfer_t *t, const char *html, size_t html_len,
                                   const char *fallback_text, size_t text_len);
int tr_transfer_clipboard_set_files(tr_transfer_t *t, const char *const *rel_paths, size_t count,
                                    char *err_out, size_t err_cap);

/* Build an RFC 2483 text/uri-list for staged clipboard/drop files. Caller frees *uris_out. */
int tr_transfer_build_uri_list(tr_transfer_t *t, const char *const *rel_paths, size_t count,
                               char **uris_out, size_t *len_out,
                               char *err_out, size_t err_cap);

/* Move staged clipboard/drop files into ~/Downloads as a lossless fallback. Returns count moved. */
int tr_transfer_move_staged_to_downloads(tr_transfer_t *t, const char *const *rel_paths, size_t count);

#ifdef __cplusplus
}
#endif
