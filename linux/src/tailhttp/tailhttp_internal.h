#pragma once

#include "tailhttp.h"

#include <pthread.h>
#include <stdatomic.h>

struct tailhttp_conn {
    int fd;
    char peer_ip[64];
    long peer_uid; /* RemoteX: uid of the local client (SO_PEERCRED or /proc/net/tcp), -1 if unknown */
    bool via_unix; /* RemoteX: accepted on the private Unix socket */
    uint8_t *rx_buf;
    size_t rx_len;
    size_t rx_pos;
    size_t rx_cap;
    int64_t content_length;
    bool chunked;
    bool response_sent;
    bool keep_alive;
    bool body_complete;
    bool send_failed;
    bool is_head;
    tailhttp_progress_cb progress; /* RemoteX: follows the response body, NULL if unused */
    void *progress_data;
    uint64_t body_sent;
    bool http10; /* RemoteX: the client can't read a chunked response */
    tailhttp_server_t *srv;
};

struct tailhttp_server {
    char bind_addr[64];
    uint16_t port;
    int listen_fd;
    int unix_fd;        /* RemoteX: private Unix socket listener, -1 if none */
    char unix_path[108];
    int wake_pipe[2];
    tailhttp_handler_cb on_request;
    tailhttp_is_streaming_cb is_streaming;
    void *userdata;
    pthread_t accept_thread;
    bool started;
    atomic_bool running;
    atomic_int active_conns;
};

#include <netinet/in.h>

/* RemoteX: uid owning the ESTABLISHED client end of a loopback IPv4 connection, else -1. */
long tailhttp_loopback_peer_uid(const struct sockaddr_in *peer, int fd);
