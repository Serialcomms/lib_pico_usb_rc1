/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * TCP (RFC 9293) on the IPv4 stack, for a few connections at a time.
 *
 * A connection is driven by callbacks in the stack's async context. There
 * is no receive buffer: received data is offered to the application as it
 * arrives, and what the application does not take is offered again by the
 * peer. Sent data is copied into the connection's send buffer, which holds
 * it until the peer acknowledges it.
 *
 * Every connection the application is given, by ipv4_tcp_connect() or the
 * connected callback of a listening port, ends with exactly one closed
 * callback, unless the application ends it with ipv4_tcp_abort(). The
 * connection pointer is invalid from then on.
 *
 * Everything here runs in the async context. A callback already does.
 * Thread code takes the context's lock:
 *
 *   async_context_acquire_lock_blocking(ipv4_context());
 *   ipv4_tcp_send(connection, data, len);
 *   async_context_release_lock(ipv4_context());
 *
 * The closed callback runs in the context and can come whenever the lock
 * is not held, so thread code records it and checks the record under the
 * same lock as the call it guards.
 */

#ifndef PICO_IPV4_TCP_H
#define PICO_IPV4_TCP_H

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ipv4_tcp_connection ipv4_tcp_connection_t;

typedef enum {
    IPV4_TCP_CLOSED,                    /* both ends finished, or closed before it connected */
    IPV4_TCP_REFUSED,                   /* the peer answered the connection attempt with a reset */
    IPV4_TCP_RESET,                     /* the peer reset an open connection */
    IPV4_TCP_TIMED_OUT,                 /* the peer stopped answering */
    IPV4_TCP_LINK_DOWN,
} ipv4_tcp_close_reason_t;

/* Any may be NULL */
typedef struct {
    /* The connection is open: data can be sent */
    void (*connected)(ipv4_tcp_connection_t *connection, void *context);

    /* Data from the peer, valid only during the call. Return how many bytes
     * were taken. Fewer than len closes the receive window: nothing more is
     * offered until ipv4_tcp_receive_resume(), and the peer sends the rest
     * again after that, when its retransmission timer next fires. An
     * application with a buffer avoids both with receive_space. With no
     * handler the data is discarded. */
    uint16_t (*received)(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len, void *context);

    /* The peer has acknowledged data: space bytes of the send buffer are
     * free */
    void (*sent)(ipv4_tcp_connection_t *connection, uint16_t space, void *context);

    /* The peer will send no more. Data can still be sent to it;
     * ipv4_tcp_close() when done. */
    void (*peer_closed)(ipv4_tcp_connection_t *connection, void *context);

    /* The connection is gone */
    void (*closed)(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context);

    /* For a listening port: asked as each connection request (SYN) arrives.
     * handshakes is how many earlier requests to the port are still in
     * their handshake, and so have not reached connected yet. False and
     * the request is ignored, not refused: the peer sends it again, a
     * second later and at growing intervals, as it would had the request
     * been lost. context is the listening port's. NULL: every request is
     * taken while a connection is free. */
    bool (*accepting)(uint8_t handshakes, void *context);

    /* How many bytes the application can hold for a connection that begins
     * with these handlers: the size of its receive buffer. The peer is
     * offered that much window, from the first segment, and no more than
     * PICO_IPV4_TCP_RECEIVE_WINDOW. The stack takes off what received
     * takes; ipv4_tcp_set_receive_space() gives it back. 0: the
     * application takes whatever arrives, and the window is always
     * PICO_IPV4_TCP_RECEIVE_WINDOW. */
    uint16_t receive_space;
} ipv4_tcp_handlers_t;

/* Once, after ipv4_init(). False if the protocol table is full. */
bool ipv4_tcp_init(void);

/* Accept connections to port. Each begins with the connected callback.
 * handlers is not copied: it must stay valid. False if the port is taken
 * or zero, or PICO_IPV4_TCP_LISTENERS are in use. */
bool ipv4_tcp_listen(uint16_t port, const ipv4_tcp_handlers_t *handlers, void *context);

/* Stop accepting. Connections already made are not affected. */
void ipv4_tcp_unlisten(uint16_t port);

/* Open a connection from a port the stack picks. The connected callback
 * follows, or closed. NULL if PICO_IPV4_TCP_CONNECTIONS are in use.
 * handlers is not copied. */
ipv4_tcp_connection_t *ipv4_tcp_connect(ipv4_address_t address, uint16_t port, const ipv4_tcp_handlers_t *handlers,
                                        void *context);

/* Queue data for the peer. Returns how many bytes were taken, which is
 * less than len when the send buffer fills; the sent callback reports
 * space. Nothing is taken before connected or after ipv4_tcp_close(). */
uint16_t ipv4_tcp_send(ipv4_tcp_connection_t *connection, const void *data, uint16_t len);

uint16_t ipv4_tcp_send_space(const ipv4_tcp_connection_t *connection);

/* After the received callback took less than it was offered, or from inside
 * that callback: the window then stays open and the peer sends the rest
 * again */
void ipv4_tcp_receive_resume(ipv4_tcp_connection_t *connection);

/* The application can now hold space bytes more from the peer: call it as
 * the receive buffer empties. The peer is told once the window has grown by
 * a segment or by half the buffer, whichever is less, not for every few
 * bytes. A window already offered is not taken back, so a smaller space
 * shows only as that window is used. From inside the received callback,
 * space is what will be free once the bytes the callback returns as taken
 * are in the buffer.
 *
 * The largest space ever given is taken as the size of the buffer. A
 * connection whose handlers have receive_space 0 becomes limited at the
 * first call. With space above 0 a window closed by a short return from
 * received reopens, as for ipv4_tcp_receive_resume(). */
void ipv4_tcp_set_receive_space(ipv4_tcp_connection_t *connection, uint16_t space);

/* Finish sending: what is queued goes out, then the end of data. Data from
 * the peer is still delivered until it closes too. */
void ipv4_tcp_close(ipv4_tcp_connection_t *connection);

/* End the connection now with a reset. Queued data is lost. No callback
 * follows. */
void ipv4_tcp_abort(ipv4_tcp_connection_t *connection);

/* True: small pieces go out at once, not held for the acknowledgement of
 * what went before (the Nagle algorithm off) */
void ipv4_tcp_set_no_delay(ipv4_tcp_connection_t *connection, bool no_delay);

/* The context passed to this connection's callbacks. Initially the
 * listening port's, or the one given to ipv4_tcp_connect(). */
void ipv4_tcp_set_context(ipv4_tcp_connection_t *connection, void *context);

ipv4_address_t ipv4_tcp_remote_address(const ipv4_tcp_connection_t *connection);
uint16_t ipv4_tcp_remote_port(const ipv4_tcp_connection_t *connection);
uint16_t ipv4_tcp_local_port(const ipv4_tcp_connection_t *connection);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_TCP_H */
