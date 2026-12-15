#pragma once

/*
 * RemoteX: the host's private Unix socket.
 *
 * The panel and CLI talk to the host through this socket instead of a loopback TCP
 * port. It lives in a directory only the host's user can write
 * ($XDG_RUNTIME_DIR/remotex, mode 0700), so no other local account can create it or
 * stand in for the host while it is stopped, and both ends check who is on the other
 * side with SO_PEERCRED. (tailscale serve can't use it: Unix-socket targets need root.)
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Socket path for the host listening on `port`. False if no usable base directory. */
bool tr_local_socket_path(uint16_t port, char *out, size_t cap);

/* Create the socket's directory (0700) and check that this user owns it. */
bool tr_local_socket_prepare_dir(const char *sock_path, char *err, size_t err_cap);

/*
 * Connect to the host on `port` and check that the process at the other end runs as
 * this user. Returns a connected fd (blocking, close-on-exec), or -1 with errno set:
 * ENOENT or ECONNREFUSED when no host is running, EPERM when the socket belongs to
 * another user.
 */
int tr_local_socket_connect(uint16_t port);

#ifdef __cplusplus
}
#endif
