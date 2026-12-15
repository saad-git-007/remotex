/*
 * RemoteX file browser: list folders in the user's home folder, and hand out one-time
 * download links for files in it. Uploads go through /api/files/upload: listing a folder
 * allows uploads into it for 15 minutes (the same lease drag-and-drop uses).
 */
#include "tr_host_internal.h"
#include "transfer/tr_files.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool files_begin(tailhttp_conn_t *conn, const tailhttp_req_t *req,
                        char *root, size_t root_cap, char *rel, size_t rel_cap) {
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
    if (!files_begin(conn, req, root, sizeof(root), rel, sizeof(rel))) return;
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

void tr_host_handle_files_fetch(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char root[PATH_MAX], rel[PATH_MAX], abs_path[PATH_MAX], canon_rel[PATH_MAX];
    if (!files_begin(conn, req, root, sizeof(root), rel, sizeof(rel))) return;
    int rc = tr_files_resolve(root, rel, false, abs_path, sizeof(abs_path), canon_rel, sizeof(canon_rel));
    if (rc != 0) {
        send_resolve_error(conn, rc, false);
        return;
    }
    if (access(abs_path, R_OK) != 0) {
        tailhttp_send_error(conn, 403, "That file can't be read.", NULL, false);
        return;
    }
    const char *leaf = strrchr(abs_path, '/');
    leaf = leaf ? leaf + 1 : abs_path;
    char token[64] = {0};
    if (!tr_transfer_register_download(host->transfer, abs_path, leaf, token, sizeof(token))) {
        tailhttp_send_error(conn, 500, "The download couldn't be prepared.", NULL, false);
        return;
    }
    tr_jb_t jb;
    tr_jb_init(&jb, 256);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "token", token);
    tr_jb_kv_str(&jb, "name", leaf);
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, "Cache-Control: no-store\r\n");
    free(json);
}
