/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_tcp.h
 *  \defgroup pico_ipv4_tcp pico_ipv4_tcp
 *  \ingroup pico_ipv4
 *
 * \brief TCP (RFC 9293) on the IPv4 stack, for a few connections at a time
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
 * \code
 *   async_context_acquire_lock_blocking(ipv4_context());
 *   ipv4_tcp_send(connection, data, len);
 *   async_context_release_lock(ipv4_context());
 * \endcode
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

/*! \brief A connection: opaque, owned by the stack
 *  \ingroup pico_ipv4_tcp
 *
 * Valid from ipv4_tcp_connect() or the connected callback until the closed
 * callback or ipv4_tcp_abort().
 */
typedef struct ipv4_tcp_connection ipv4_tcp_connection_t;

/*! \brief Why a connection ended, as given to the closed callback
 *  \ingroup pico_ipv4_tcp
 */
typedef enum {
    IPV4_TCP_CLOSED,                    /*!< Both ends finished, or closed before it connected */
    IPV4_TCP_REFUSED,                   /*!< The peer answered the connection attempt with a reset */
    IPV4_TCP_RESET,                     /*!< The peer reset an open connection */
    IPV4_TCP_TIMED_OUT,                 /*!< The peer stopped answering */
    IPV4_TCP_LINK_DOWN,                 /*!< The link went down */
} ipv4_tcp_close_reason_t;

/*! \brief A connection's callbacks and receive buffer size
 *  \ingroup pico_ipv4_tcp
 *
 * Any callback may be NULL. They run in the async context and are passed
 * the connection's context: see ipv4_tcp_set_context().
 */
typedef struct {
    /*! The connection is open: data can be sent */
    void (*connected)(ipv4_tcp_connection_t *connection, void *context);

    /*! Data from the peer, valid only during the call. Return how many bytes
     * were taken. Fewer than len closes the receive window: nothing more is
     * offered until ipv4_tcp_receive_resume(), and the peer sends the rest
     * again after that, when its retransmission timer next fires. An
     * application with a buffer avoids both with receive_space. With no
     * handler the data is discarded. */
    uint16_t (*received)(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len, void *context);

    /*! The peer has acknowledged data: space bytes of the send buffer are
     * free */
    void (*sent)(ipv4_tcp_connection_t *connection, uint16_t space, void *context);

    /*! The peer will send no more. Data can still be sent to it;
     * ipv4_tcp_close() when done. */
    void (*peer_closed)(ipv4_tcp_connection_t *connection, void *context);

    /*! The connection is gone */
    void (*closed)(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context);

    /*! For a listening port: asked as each connection request (SYN) arrives.
     * handshakes is how many earlier requests to the port are still in
     * their handshake, and so have not reached connected yet. False and
     * the request is ignored, not refused: the peer sends it again, a
     * second later and at growing intervals, as it would had the request
     * been lost. context is the listening port's. NULL: every request is
     * taken while a connection is free. */
    bool (*accepting)(uint8_t handshakes, void *context);

    /*! How many bytes the application can hold for a connection that begins
     * with these handlers: the size of its receive buffer. The peer is
     * offered that much window, from the first segment, and no more than
     * PICO_IPV4_TCP_RECEIVE_WINDOW. The stack takes off what received
     * takes; ipv4_tcp_set_receive_space() gives it back. 0: the
     * application takes whatever arrives, and the window is always
     * PICO_IPV4_TCP_RECEIVE_WINDOW. */
    uint16_t receive_space;
} ipv4_tcp_handlers_t;

/*! \brief Attach TCP to the stack
 *  \ingroup pico_ipv4_tcp
 *
 * Once, after ipv4_init().
 *
 * \return false if the protocol table is full
 */
bool ipv4_tcp_init(void);

/*! \brief Accept connections to a port
 *  \ingroup pico_ipv4_tcp
 *
 * Each connection begins with the connected callback.
 *
 * \param port The local port; not zero
 * \param handlers Callbacks for each connection. Not copied: must stay valid
 * \param context Passed to the callbacks
 * \return false if the port is taken or zero, handlers is NULL, or PICO_IPV4_TCP_LISTENERS are in use
 */
bool ipv4_tcp_listen(uint16_t port, const ipv4_tcp_handlers_t *handlers, void *context);

/*! \brief Stop accepting connections to a port
 *  \ingroup pico_ipv4_tcp
 *
 * Connections already made are not affected.
 *
 * \param port The port given to ipv4_tcp_listen()
 */
void ipv4_tcp_unlisten(uint16_t port);

/*! \brief Open a connection from a port the stack picks
 *  \ingroup pico_ipv4_tcp
 *
 * The connected callback follows, or closed.
 *
 * \param address The peer's address
 * \param port The peer's port
 * \param handlers Callbacks for the connection. Not copied: must stay valid
 * \param context Passed to the callbacks
 * \return The connection, or NULL if PICO_IPV4_TCP_CONNECTIONS are in use, address or port is zero, or no local
 *         port could be picked
 */
ipv4_tcp_connection_t *ipv4_tcp_connect(ipv4_address_t address, uint16_t port, const ipv4_tcp_handlers_t *handlers,
                                        void *context);

/*! \brief Queue data for the peer
 *  \ingroup pico_ipv4_tcp
 *
 * The data is copied into the send buffer. Nothing is taken before
 * connected or after ipv4_tcp_close().
 *
 * \param connection The connection
 * \param data The bytes to send
 * \param len How many
 * \return How many bytes were taken: less than len when the send buffer fills; the sent callback reports space
 */
uint16_t ipv4_tcp_send(ipv4_tcp_connection_t *connection, const void *data, uint16_t len);

/*! \brief How much ipv4_tcp_send() would take now
 *  \ingroup pico_ipv4_tcp
 *
 * \param connection The connection
 * \return Free bytes in the send buffer; 0 before connected or after ipv4_tcp_close()
 */
uint16_t ipv4_tcp_send_space(const ipv4_tcp_connection_t *connection);

/*! \brief Reopen the receive window after the received callback took less than it was offered
 *  \ingroup pico_ipv4_tcp
 *
 * May also be called from inside that callback: the window then stays open
 * and the peer sends the rest again.
 *
 * \param connection The connection
 */
void ipv4_tcp_receive_resume(ipv4_tcp_connection_t *connection);

/*! \brief Tell the stack how many bytes more the application can now hold from the peer
 *  \ingroup pico_ipv4_tcp
 *
 * Call it as the receive buffer empties. The peer is told once the window
 * has grown by a segment or by half the buffer, whichever is less, not for
 * every few bytes. A window already offered is not taken back, so a smaller
 * space shows only as that window is used. From inside the received
 * callback, space is what will be free once the bytes the callback returns
 * as taken are in the buffer.
 *
 * The largest space ever given is taken as the size of the buffer. A
 * connection whose handlers have receive_space 0 becomes limited at the
 * first call. With space above 0 a window closed by a short return from
 * received reopens, as for ipv4_tcp_receive_resume().
 *
 * \param connection The connection
 * \param space Free bytes in the application's receive buffer
 */
void ipv4_tcp_set_receive_space(ipv4_tcp_connection_t *connection, uint16_t space);

/*! \brief Finish sending
 *  \ingroup pico_ipv4_tcp
 *
 * What is queued goes out, then the end of data. Data from the peer is
 * still delivered until it closes too.
 *
 * \param connection The connection
 */
void ipv4_tcp_close(ipv4_tcp_connection_t *connection);

/*! \brief End the connection now with a reset
 *  \ingroup pico_ipv4_tcp
 *
 * Queued data is lost. No callback follows.
 *
 * \param connection The connection; invalid after the call
 */
void ipv4_tcp_abort(ipv4_tcp_connection_t *connection);

/*! \brief Turn the Nagle algorithm off or on
 *  \ingroup pico_ipv4_tcp
 *
 * \param connection The connection
 * \param no_delay true: small pieces go out at once, not held for the acknowledgement of what went before
 *                 (the Nagle algorithm off)
 */
void ipv4_tcp_set_no_delay(ipv4_tcp_connection_t *connection, bool no_delay);

/*! \brief Set the context passed to this connection's callbacks
 *  \ingroup pico_ipv4_tcp
 *
 * Initially the listening port's, or the one given to ipv4_tcp_connect().
 *
 * \param connection The connection
 * \param context Passed to its callbacks from now on
 */
void ipv4_tcp_set_context(ipv4_tcp_connection_t *connection, void *context);

/*! \brief The peer's address
 *  \ingroup pico_ipv4_tcp
 *
 * \param connection The connection
 * \return The peer's address
 */
ipv4_address_t ipv4_tcp_remote_address(const ipv4_tcp_connection_t *connection);

/*! \brief The peer's port
 *  \ingroup pico_ipv4_tcp
 *
 * \param connection The connection
 * \return The peer's port
 */
uint16_t ipv4_tcp_remote_port(const ipv4_tcp_connection_t *connection);

/*! \brief This end's port
 *  \ingroup pico_ipv4_tcp
 *
 * \param connection The connection
 * \return The listening port, or the port the stack picked in ipv4_tcp_connect()
 */
uint16_t ipv4_tcp_local_port(const ipv4_tcp_connection_t *connection);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_TCP_H */
