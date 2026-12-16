/*
 * RemoteX file browser: list folders in the user's home folder, and hand out random
 * download links that expire, for files in it and for folders, which are sent as ZIP
 * files made while they download. Uploads go through /api/files/upload: listing a folder
 * allows uploads into it for 15 minutes (the same lease drag-and-drop uses).
 */
#include "tr_host_internal.h"
#include "transfer/tr_files.h"
#include "transfer/tr_zip.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool files_begin(tailhttp_conn_t *conn, const tailhttp_req_t *req,
                        char *root, size_t root_cap, char *rel, size_t rel_cap, bool *zip) {
    if (tr_files_disabled()) {
        tailhttp_send_error(conn, 403, "The file browser is turned off on this computer.", NULL, false);
        return false;
    }
    if (!tr_files_root(getenv("HOME"), root, root_cap)) {
        tailhttp_send_error(conn, 500, "The home folder can't be read.", NULL, false);
        return false;
    }
    tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
    const char *path = tr_jv_str(tr_jv_get(body, "path"), "");
    bool ok = strlen(path) < rel_cap;
    if (ok) snprintf(rel, rel_cap, "%s", path);
    if (zip) *zip = tr_jv_bool(tr_jv_get(body, "zip"), false);
    tr_json_free(body);
    if (!ok) {
        tailhttp_send_error(conn, 400, "That path is too long.", NULL, false);
        return false;
    }
    return true;
}

static void send_resolve_error(tailhttp_conn_t *conn, int status, bool want_dir) {
    const char *msg = "That item can't be opened.";
    if (status == 403) msg = "Only items inside the home folder can be opened.";
    else if (status == 404) msg = want_dir ? "That folder no longer exists." : "That file no longer exists.";
    else if (status == 400) msg = want_dir ? "That isn't a folder." : "Only files can be downloaded.";
    tailhttp_send_error(conn, status == 0 ? 500 : status, msg, NULL, false);
}

void tr_host_handle_files_list(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char root[PATH_MAX], rel[PATH_MAX], abs_path[PATH_MAX], canon_rel[PATH_MAX];
    if (!files_begin(conn, req, root, sizeof(root), rel, sizeof(rel), NULL)) return;
    int rc = tr_files_resolve(root, rel, true, abs_path, sizeof(abs_path), canon_rel, sizeof(canon_rel));
    if (rc != 0) {
        send_resolve_error(conn, rc, true);
        return;
    }

    bool writable = access(abs_path, W_OK) == 0;
    /* Allow uploads into the folder being viewed. */
    if (writable && !tr_transfer_register_probed_folder(host->transfer, abs_path)) writable = false;

    tr_jb_t jb;
    tr_jb_init(&jb, 16384);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "path", canon_rel);
    tr_jb_kv_str(&jb, "absPath", abs_path);
    tr_jb_kv_str(&jb, "home", root);
    tr_jb_kv_bool(&jb, "writable", writable);
    bool truncated = false;
    tr_jb_key(&jb, "entries");
    if (tr_files_list(root, abs_path, &jb, TR_FILES_MAX_ENTRIES, &truncated) < 0) {
        tr_jb_free(&jb);
        tailhttp_send_error(conn, 403, "That folder can't be read.", NULL, false);
        return;
    }
    tr_jb_kv_bool(&jb, "truncated", truncated);
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, "Cache-Control: no-store\r\n");
    free(json);
}

static const char *leaf_of(const char *abs_path) {
    const char *leaf = strrchr(abs_path, '/');
    leaf = leaf ? leaf + 1 : abs_path;
    return leaf[0] ? leaf : "files";
}

/*
 * The name the viewer asked for: the last part of rel. For a link that's the link's own
 * name, which the files panel shows and the transfer row uses, not its target's.
 */
static void requested_leaf(const char *rel, const char *abs_path, char *out, size_t cap) {
    size_t end = strlen(rel);
    while (end > 0 && rel[end - 1] == '/') end--;
    size_t start = end;
    while (start > 0 && rel[start - 1] != '/') start--;
    if (end > start) snprintf(out, cap, "%.*s", (int)(end - start), rel + start);
    else snprintf(out, cap, "%s", leaf_of(abs_path));
}

/* "<folder>.zip", with a long folder name cut between characters to make it fit. */
static void zip_name(const char *leaf, char *out, size_t cap) {
    size_t n = strlen(leaf);
    const size_t max = cap - sizeof(".zip");
    if (n > max) {
        n = max;
        while (n > 0 && ((unsigned char)leaf[n] & 0xC0) == 0x80) n--;
    }
    snprintf(out, cap, "%.*s.zip", (int)n, leaf);
}

static bool scan_folder(tailhttp_conn_t *conn, const char *root, const char *abs_path,
                        tr_zip_stats_t *stats) {
    switch (tr_zip_scan(root, abs_path, TR_ZIP_MAX_ITEMS, stats)) {
    case TR_ZIP_OK:
        return true;
    case TR_ZIP_ERR_OPEN:
        tailhttp_send_error(conn, 403, "That folder can't be read.", NULL, false);
        return false;
    case TR_ZIP_ERR_TOO_MANY: {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "That folder has more than %u items. Download the folders inside it one at a time.",
                 TR_ZIP_MAX_ITEMS);
        tailhttp_send_error(conn, 413, msg, NULL, false);
        return false;
    }
    default:
        tailhttp_send_error(conn, 500, "The download couldn't be prepared.", NULL, false);
        return false;
    }
}

typedef struct {
    tr_transfer_t *transfer;
    tailhttp_conn_t *conn;
    const char *token;
    uint32_t run;
    bool folder;
    uint64_t read;
} download_t;

static bool on_progress(uint64_t sent, uint64_t queued, void *userdata) {
    const download_t *d = (const download_t *)userdata;
    return tr_transfer_download_update(d->transfer, d->token, d->run,
                                       d->folder ? d->read : sent, sent, queued);
}

static bool zip_to_response(const void *data, size_t len, uint64_t read, void *userdata) {
    download_t *d = (download_t *)userdata;
    d->read = read;
    return tailhttp_stream_write(d->conn, data, len) == 0;
}

static bool send_folder_zip(download_t *d, const char *abs_path, const char *name,
                            const char *extra_headers) {
    tailhttp_conn_t *conn = d->conn;
    char root[PATH_MAX];
    struct stat st;
    if (!tr_files_root(getenv("HOME"), root, sizeof(root)) ||
        lstat(abs_path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        tailhttp_send_error(conn, 404, "That folder no longer exists.", NULL, false);
        return false;
    }
    /* The folder inside the ZIP is called what the ZIP is: "Current.zip" holds "Current/". */
    char top[256];
    size_t n = strlen(name);
    if (n > 4 && strcmp(name + n - 4, ".zip") == 0) n -= 4;
    snprintf(top, sizeof(top), "%.*s", (int)n, name);
    if (tailhttp_stream_begin(conn, "application/zip", extra_headers) != 0) return false;
    /* Anything that goes wrong from here on resets the connection, so the browser reports
     * a failed download and never keeps half a ZIP file. */
    tr_zip_result_t rc = tr_zip_folder(root, abs_path, top[0] ? top : leaf_of(abs_path), TR_ZIP_MAX_ITEMS,
                                       zip_to_response, d, NULL);
    return tailhttp_stream_end(conn, rc == TR_ZIP_OK) == 0;
}

void tr_host_send_download(tr_host_t *host, tailhttp_conn_t *conn, const char *token,
                           const char *abs_path, const char *name, bool folder,
                           const char *extra_headers) {
    download_t d = {
        .transfer = host->transfer, .conn = conn, .token = token, .folder = folder,
        .run = tr_transfer_download_start(host->transfer, token),
    };
    tailhttp_set_progress(conn, on_progress, &d);
    bool ok = folder
        ? send_folder_zip(&d, abs_path, name, extra_headers)
        : tailhttp_send_file(conn, abs_path, "application/octet-stream", extra_headers) == 0;
    tailhttp_set_progress(conn, NULL, NULL);
    tr_transfer_download_finish(host->transfer, token, d.run, ok);
    if (!ok) tailhttp_send_error(conn, 404, "File is no longer available.", NULL, false); /* if nothing was sent */
}

/* GET /api/files/progress?token=, and POST /api/files/cancel {token}. */
void tr_host_handle_files_progress(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    static const char *const names[] = { "waiting", "running", "done", "failed", "cancelled" };
    char token[128] = {0};
    if (strcmp(req->method, "POST") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        snprintf(token, sizeof(token), "%s", tr_jv_str(tr_jv_get(body, "token"), ""));
        tr_json_free(body);
        tr_transfer_download_cancel(host->transfer, token);
    } else {
        tailhttp_query_param(req, "token", token, sizeof(token));
    }
    tr_download_progress_t p;
    if (!tr_transfer_download_progress(host->transfer, token, &p)) {
        tailhttp_send_error(conn, 404, "That download is no longer known.", NULL, false);
        return;
    }
    tr_jb_t jb;
    tr_jb_init(&jb, 192);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "state", names[p.state]);
    tr_jb_kv_uint(&jb, "total", p.total);
    tr_jb_kv_uint(&jb, "read", p.read);
    tr_jb_kv_uint(&jb, "sent", p.sent);
    tr_jb_kv_uint(&jb, "queued", p.queued);
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, NULL);
    free(json);
}

void tr_host_handle_files_fetch(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char root[PATH_MAX], rel[PATH_MAX], abs_path[PATH_MAX], canon_rel[PATH_MAX];
    bool zip = false;
    if (!files_begin(conn, req, root, sizeof(root), rel, sizeof(rel), &zip)) return;
    int rc = tr_files_resolve(root, rel, zip, abs_path, sizeof(abs_path), canon_rel, sizeof(canon_rel));
    if (rc != 0) {
        send_resolve_error(conn, rc, zip);
        return;
    }
    tr_zip_stats_t stats = {0};
    char leaf[256], name[256];
    requested_leaf(rel, abs_path, leaf, sizeof(leaf));
    if (zip) {
        if (!scan_folder(conn, root, abs_path, &stats)) return;
        zip_name(leaf, name, sizeof(name));
    } else {
        if (access(abs_path, R_OK) != 0) {
            tailhttp_send_error(conn, 403, "That file can't be read.", NULL, false);
            return;
        }
        snprintf(name, sizeof(name), "%s", leaf);
        struct stat st;
        if (stat(abs_path, &st) == 0 && st.st_size > 0) stats.bytes = (uint64_t)st.st_size;
    }
    char token[64] = {0};
    if (!tr_transfer_register_download(host->transfer, abs_path, name, zip, stats.bytes, token, sizeof(token))) {
        tailhttp_send_error(conn, 500, "The download couldn't be prepared.", NULL, false);
        return;
    }
    tr_jb_t jb;
    tr_jb_init(&jb, 256);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "token", token);
    tr_jb_kv_str(&jb, "name", name);
    tr_jb_kv_uint(&jb, "bytes", stats.bytes);
    if (zip) {
        tr_jb_kv_uint(&jb, "files", stats.files);
        tr_jb_kv_uint(&jb, "skipped", stats.skipped);
    }
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, "Cache-Control: no-store\r\n");
    free(json);
}
