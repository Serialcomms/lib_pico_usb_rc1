/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Shared by the sockets sources. Socket state is read and written with the
 * async context's lock held: by a call, which takes it, or by a stack
 * callback, which runs inside it.
 */

#ifndef PICO_IPV4_SOCKETS_INTERNAL_H
#define PICO_IPV4_SOCKETS_INTERNAL_H

#include "ipv4_config.h"
#include "ipv4_sockets.h"
#include "ipv4_tcp.h"

typedef enum {
    SOCKET_FREE,
    SOCKET_STREAM,
    SOCKET_DATAGRAM,
} socket_kind_t;

typedef enum {
    STREAM_NEW,
    STREAM_LISTENING,
    STREAM_CONNECTING,
    STREAM_CONNECTED,
    STREAM_ENDED,                       /* the connection is gone; error says how */
} stream_state_t;

typedef struct {
    uint8_t kind;
    uint8_t state;                      /* stream_state_t */
    bool nonblocking;
    bool peer_closed;                   /* stream: the peer will send no more */
    bool receive_stalled;               /* stream: the stack was refused data; resume when there is room */
    bool receive_shut;
    bool send_shut;
    bool awaiting_accept;
    bool has_peer;                      /* datagram: connect() named one */
    bool no_delay;                      /* stream: TCP_NODELAY */
    uint8_t listener;                   /* awaiting_accept: index of the listening socket */
    uint8_t backlog;                    /* listening: connections it may hold unaccepted */
    int error;                          /* errno of what ended the connection, or last failed in the background */
    uint16_t local_port;                /* host order; 0: not bound */
    uint16_t peer_port;
    ipv4_address_t peer_address;
    uint32_t receive_timeout_ms;        /* 0: no limit */
    uint32_t send_timeout_ms;
    ipv4_tcp_connection_t *connection;
    uint16_t rx_head;                   /* ring: index of the oldest byte */
    uint16_t rx_len;
    uint8_t rx[PICO_IPV4_SOCKET_RECEIVE_BUFFER];
} socket_t;

/* ---- the table (ipv4_sockets.c) ---- */

void sockets_lock(void);
void sockets_unlock(void);

/* NULL, with errno EBADF, unless descriptor names a socket in use */
socket_t *socket_from_descriptor(int descriptor);
int socket_descriptor(const socket_t *socket);
socket_t *socket_at(unsigned index);
socket_t *socket_take_free(socket_kind_t kind);
void socket_free(socket_t *socket);

/* Wake whatever waits on the socket */
void socket_signal(const socket_t *socket);

/* An attempt's answer when it must wait for the stack */
#define SOCKET_WOULD_BLOCK              (-2)

typedef enum {
    SOCKET_WAIT_RECEIVE,
    SOCKET_WAIT_SEND,
} socket_wait_side_t;

/* One try at an operation, lock held: its result, -1 with errno set, or
 * SOCKET_WOULD_BLOCK */
typedef ssize_t (*socket_attempt_t)(socket_t *socket, void *arguments);

uint8_t socket_times_closed(const socket_t *socket);

/* Lock held on entry and exit, released while waiting. Tries until the
 * attempt gives a result. -1 with errno EAGAIN if it would block and the
 * socket is non-blocking, dont_wait is set, the caller cannot wait, or
 * timeout_ms (0: no limit) runs out. */
ssize_t socket_attempt_until_done(socket_t *socket, socket_wait_side_t side, uint32_t timeout_ms, bool dont_wait,
                                  socket_attempt_t attempt, void *arguments);

/* Lock held, once. False in an exception, and where the caller of the
 * socket function held the lock already: an async context worker or
 * callback, which nothing can interrupt to do what is waited for. */
bool sockets_can_wait(void);

/* Lock held. False if the caller cannot wait or ms pass with no event. */
bool socket_wait_ms(const socket_t *socket, socket_wait_side_t side, uint32_t ms);
bool sockets_wait_ms(unsigned waiter, uint32_t ms);

/* ---- the receive ring (ipv4_sockets.c) ---- */

uint16_t socket_rx_free(const socket_t *socket);
void socket_rx_write(socket_t *socket, const void *data, uint16_t len);
/* Copies without removing; to may be NULL */
void socket_rx_peek(const socket_t *socket, uint16_t offset, void *to, uint16_t len);
void socket_rx_discard(socket_t *socket, uint16_t len);

/* ---- addresses (ipv4_sockets.c) ---- */

/* False, with errno set, unless address is a whole AF_INET one */
bool socket_address_read(const struct ipv4_sockaddr *address, ipv4_socklen_t address_len, ipv4_address_t *host,
                         uint16_t *port);
/* address and address_len may be NULL. Truncates to *address_len. */
void socket_address_write(struct ipv4_sockaddr *address, ipv4_socklen_t *address_len, ipv4_address_t host,
                          uint16_t port);

/* ---- by type ---- */

void stream_socket_close(socket_t *socket);
int stream_socket_bind(socket_t *socket, uint16_t port);
int stream_socket_connect(socket_t *socket, ipv4_address_t host, uint16_t port);
ssize_t stream_socket_send(socket_t *socket, const void *data, size_t len, int flags);
ssize_t stream_socket_receive(socket_t *socket, void *data, size_t len, int flags);
int stream_socket_shutdown(socket_t *socket, int how);
void stream_socket_set_no_delay(socket_t *socket, bool no_delay);

/* IPV4_POLL bits for what the socket could do now without waiting */
short stream_socket_events(const socket_t *socket);
short datagram_socket_events(const socket_t *socket);

void datagram_socket_close(socket_t *socket);
int datagram_socket_bind(socket_t *socket, uint16_t port);
int datagram_socket_connect(socket_t *socket, ipv4_address_t host, uint16_t port);
ssize_t datagram_socket_send(socket_t *socket, const void *data, size_t len, int flags,
                             const struct ipv4_sockaddr *to, ipv4_socklen_t to_len);
ssize_t datagram_socket_receive(socket_t *socket, void *data, size_t len, int flags, struct ipv4_sockaddr *from,
                                ipv4_socklen_t *from_len);

/* ---- the platform (ipv4_sockets_platform.c, or the host tests) ---- */

/* A waiter is one side of one socket, the name lookup, or a thread in
 * poll() or select() */
#define SOCKETS_THREADS                 2
#define SOCKETS_LOOKUP_WAITER           (2 * PICO_IPV4_SOCKETS)
#define SOCKETS_POLL_WAITER             (SOCKETS_LOOKUP_WAITER + 1)
#define SOCKETS_WAITERS                 (SOCKETS_POLL_WAITER + SOCKETS_THREADS)
#define SOCKETS_WAIT_FOREVER            0xFFFFFFFFu

void sockets_platform_init(void);
/* False in an exception */
bool sockets_platform_can_wait(void);
/* Which thread is calling, below SOCKETS_THREADS: the core */
unsigned sockets_platform_thread(void);
/* From the async context. A signal with nothing waiting is kept for the
 * next wait. */
void sockets_platform_signal(unsigned waiter);
/* From thread code, the lock not held. False if ms passed unsignalled. */
bool sockets_platform_wait(unsigned waiter, uint32_t ms);

#endif /* PICO_IPV4_SOCKETS_INTERNAL_H */
