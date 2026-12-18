/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SOCK_STREAM on ipv4_tcp. A connection's context is its socket, or NULL
 * once the socket has been closed and the connection left to finish.
 */

#include "ipv4_sockets_internal.h"

#define BACKLOG_MAX                     (PICO_IPV4_SOCKETS - 1)

static const ipv4_tcp_handlers_t handlers;

/* ------------------------------------------------------------------------- */
/* TCP callbacks, in the async context                                       */
/* ------------------------------------------------------------------------- */

static int error_of(ipv4_tcp_close_reason_t reason) {
    switch (reason) {
        case IPV4_TCP_CLOSED:
            return 0;
        case IPV4_TCP_REFUSED:
            return ECONNREFUSED;
        case IPV4_TCP_RESET:
            return ECONNRESET;
        case IPV4_TCP_TIMED_OUT:
            return ETIMEDOUT;
        default:
            return ENETDOWN;
    }
}

static unsigned connections_awaiting(const socket_t *listener) {
    unsigned count = 0;

    for (unsigned i = 0; i < PICO_IPV4_SOCKETS; i++) {
        const socket_t *socket = socket_at(i);

        if (socket->kind == SOCKET_STREAM && socket->awaiting_accept
            && socket->listener == socket_descriptor(listener)) {
            count++;
        }
    }

    return count;
}

static unsigned sockets_free(void) {
    unsigned count = 0;

    for (unsigned i = 0; i < PICO_IPV4_SOCKETS; i++) {
        if (socket_at(i)->kind == SOCKET_FREE) {
            count++;
        }
    }

    return count;
}

/* Asked for each SYN to a listening socket's port. One that would exceed the
 * backlog, counting the connections still in their handshake, or find no
 * socket to wait in, is left unanswered: the peer sends it again, and by
 * then accept() may have made room. Linux does the same. */
static bool on_accepting(uint8_t handshakes, void *context) {
    const socket_t *listener = context;

    return connections_awaiting(listener) + handshakes < listener->backlog && sockets_free() > handshakes;
}

/* A socket for a connection to a listening port, held until accept(). The
 * reset is for what on_accepting() could not foresee: sockets opened or the
 * backlog lowered while the handshake ran. */
static void hold_for_accept(socket_t *listener, ipv4_tcp_connection_t *connection) {
    socket_t *socket = connections_awaiting(listener) < listener->backlog ? socket_take_free(SOCKET_STREAM) : NULL;

    if (socket == NULL) {
        ipv4_tcp_abort(connection);
        return;
    }

    socket->state = STREAM_CONNECTED;
    socket->connection = connection;
    socket->local_port = listener->local_port;
    socket->peer_address = ipv4_tcp_remote_address(connection);
    socket->peer_port = ipv4_tcp_remote_port(connection);
    socket->awaiting_accept = true;
    socket->listener = (uint8_t) socket_descriptor(listener);

    ipv4_tcp_set_context(connection, socket);
    socket_signal(listener);
}

static bool is_listening_on(const socket_t *socket, uint16_t port) {
    return socket->kind == SOCKET_STREAM && socket->state == STREAM_LISTENING && socket->local_port == port;
}

/* The context is the socket that called connect(), or the listening one.
 * A connection begun before its listening socket closed is not wanted. */
static void on_connected(ipv4_tcp_connection_t *connection, void *context) {
    socket_t *socket = context;

    if (socket != NULL && socket->state == STREAM_CONNECTING && socket->connection == connection) {
        socket->state = STREAM_CONNECTED;
        socket->local_port = ipv4_tcp_local_port(connection);
        socket_signal(socket);
    } else if (socket != NULL && is_listening_on(socket, ipv4_tcp_local_port(connection))) {
        hold_for_accept(socket, connection);
    } else {
        ipv4_tcp_abort(connection);
    }
}

_Static_assert(PICO_IPV4_SOCKET_RECEIVE_BUFFER <= UINT16_MAX, "a TCP window is 16 bits");

/* The peer is offered the room in the socket's buffer and no more. Set
 * from inside the received handler, it is the room once the data taken is
 * in the buffer. */
static void offer_buffer_room(socket_t *socket) {
    ipv4_tcp_set_receive_space(socket->connection, socket_rx_free(socket));
}

/* The window follows the buffer, so everything offered should fit. What
 * does not is refused: the stack closes the window until
 * stream_socket_receive() has made room. */
static uint16_t on_received(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len, void *context) {
    socket_t *socket = context;
    uint16_t taken;

    /* Data for a socket that has been closed: nobody will read it, and
     * taking it would let the peer hold the connection open (RFC 9293
     * section 3.6.1 has the connection reset) */
    if (socket == NULL) {
        ipv4_tcp_abort(connection);
        return 0;
    }

    if (socket->receive_shut) {
        ipv4_tcp_set_receive_space(connection, socket_rx_free(socket));
        return len;
    }

    taken = len < socket_rx_free(socket) ? len : socket_rx_free(socket);
    socket_rx_write(socket, data, taken);
    socket->receive_stalled = taken < len;
    ipv4_tcp_set_receive_space(connection, socket_rx_free(socket));
    socket_signal(socket);

    return taken;
}

static void on_sent(ipv4_tcp_connection_t *connection, uint16_t space, void *context) {
    (void) connection;
    (void) space;

    if (context != NULL) {
        socket_signal(context);
    }
}

static void on_peer_closed(ipv4_tcp_connection_t *connection, void *context) {
    socket_t *socket = context;

    (void) connection;

    if (socket != NULL) {
        socket->peer_closed = true;
        socket_signal(socket);
    }
}

static void on_closed(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context) {
    socket_t *socket = context;

    (void) connection;

    if (socket != NULL) {
        socket->connection = NULL;
        socket->state = STREAM_ENDED;
        socket->error = error_of(reason);
        socket_signal(socket);
    }
}

static const ipv4_tcp_handlers_t handlers = {
    .connected = on_connected,
    .received = on_received,
    .sent = on_sent,
    .peer_closed = on_peer_closed,
    .closed = on_closed,
    .accepting = on_accepting,
    .receive_space = PICO_IPV4_SOCKET_RECEIVE_BUFFER,
};

/* ------------------------------------------------------------------------- */
/* Closing                                                                   */
/* ------------------------------------------------------------------------- */

/* Unread data means the peer's was not all wanted: reset, as POSIX systems
 * do. Otherwise the connection is left to send what is queued and finish. */
static void let_go_of_connection(socket_t *socket) {
    if (socket->connection == NULL) {
        return;
    }

    if (socket->state == STREAM_CONNECTING || socket->rx_len > 0) {
        ipv4_tcp_abort(socket->connection);
    } else {
        ipv4_tcp_set_context(socket->connection, NULL);

        if (!socket->send_shut) {
            ipv4_tcp_close(socket->connection);
        }
    }

    socket->connection = NULL;
}

static void drop_connections_awaiting(const socket_t *listener) {
    for (unsigned i = 0; i < PICO_IPV4_SOCKETS; i++) {
        socket_t *socket = socket_at(i);

        if (socket->kind == SOCKET_STREAM && socket->awaiting_accept
            && socket->listener == socket_descriptor(listener)) {
            if (socket->connection != NULL) {
                ipv4_tcp_abort(socket->connection);
            }

            socket_free(socket);
        }
    }
}

void stream_socket_close(socket_t *socket) {
    if (socket->state == STREAM_LISTENING) {
        ipv4_tcp_unlisten(socket->local_port);
        drop_connections_awaiting(socket);
    }

    let_go_of_connection(socket);
    socket_free(socket);
}

/* ------------------------------------------------------------------------- */
/* Listening and accepting                                                   */
/* ------------------------------------------------------------------------- */

/* The port is only noted: listen() claims it */
int stream_socket_bind(socket_t *socket, uint16_t port) {
    if (socket->state != STREAM_NEW || port == 0) {
        errno = EINVAL;
        return -1;
    }

    socket->local_port = port;
    return 0;
}

static uint8_t backlog_within_limits(int backlog) {
    if (backlog < 1) {
        return 1;
    }

    return (uint8_t) (backlog > BACKLOG_MAX ? BACKLOG_MAX : backlog);
}

static int start_listening(socket_t *socket, int backlog) {
    if (socket->kind != SOCKET_STREAM) {
        errno = EOPNOTSUPP;
        return -1;
    }

    if (socket->state == STREAM_LISTENING) {
        socket->backlog = backlog_within_limits(backlog);
        return 0;
    }

    if (socket->state != STREAM_NEW || socket->local_port == 0) {
        errno = EINVAL;
        return -1;
    }

    if (!ipv4_tcp_listen(socket->local_port, &handlers, socket)) {
        errno = EADDRINUSE;
        return -1;
    }

    socket->state = STREAM_LISTENING;
    socket->backlog = backlog_within_limits(backlog);
    return 0;
}

int ipv4_socket_listen(int descriptor, int backlog) {
    socket_t *socket;
    int result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL) {
        result = start_listening(socket, backlog);
    }

    sockets_unlock();
    return result;
}

static ssize_t accept_attempt(socket_t *listener, void *arguments) {
    (void) arguments;

    if (listener->kind != SOCKET_STREAM) {
        errno = EOPNOTSUPP;
        return -1;
    }

    if (listener->state != STREAM_LISTENING) {
        errno = EINVAL;
        return -1;
    }

    for (unsigned i = 0; i < PICO_IPV4_SOCKETS; i++) {
        socket_t *socket = socket_at(i);

        if (socket->kind == SOCKET_STREAM && socket->awaiting_accept
            && socket->listener == socket_descriptor(listener)) {
            socket->awaiting_accept = false;
            return socket_descriptor(socket);
        }
    }

    return SOCKET_WOULD_BLOCK;
}

int ipv4_socket_accept(int descriptor, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len) {
    socket_t *listener;
    int accepted = -1;

    sockets_lock();
    listener = socket_from_descriptor(descriptor);

    if (listener != NULL) {
        accepted = (int) socket_attempt_until_done(listener, SOCKET_WAIT_RECEIVE, listener->receive_timeout_ms,
                                                   false, accept_attempt, NULL);
    }

    if (accepted >= 0) {
        socket_address_write(address, address_len, socket_at((unsigned) accepted)->peer_address,
                             socket_at((unsigned) accepted)->peer_port);
    }

    sockets_unlock();
    return accepted;
}

/* ------------------------------------------------------------------------- */
/* Connecting                                                                */
/* ------------------------------------------------------------------------- */

static ssize_t connected_attempt(socket_t *socket, void *arguments) {
    (void) arguments;

    if (socket->state == STREAM_CONNECTING) {
        return SOCKET_WOULD_BLOCK;
    }

    if (socket->state == STREAM_CONNECTED) {
        return 0;
    }

    errno = socket->error != 0 ? socket->error : ECONNABORTED;
    socket->error = 0;
    return -1;
}

static bool begin_connecting(socket_t *socket, ipv4_address_t host, uint16_t port) {
    socket->connection = ipv4_tcp_connect(host, port, &handlers, socket);

    if (socket->connection == NULL) {
        errno = ipv4_address() == IPV4_ADDRESS_NONE ? ENETUNREACH : ENOBUFS;
        return false;
    }

    ipv4_tcp_set_no_delay(socket->connection, socket->no_delay);
    socket->state = STREAM_CONNECTING;
    socket->peer_address = host;
    socket->peer_port = port;
    return true;
}

/* A second call on a non-blocking socket reports how the first is going */
int stream_socket_connect(socket_t *socket, ipv4_address_t host, uint16_t port) {
    int result;

    if (socket->state == STREAM_CONNECTED || socket->state == STREAM_LISTENING) {
        errno = socket->state == STREAM_CONNECTED ? EISCONN : EINVAL;
        return -1;
    }

    if (socket->state == STREAM_CONNECTING && socket->nonblocking) {
        errno = EALREADY;
        return -1;
    }

    if (socket->state == STREAM_NEW && !begin_connecting(socket, host, port)) {
        return -1;
    }

    result = (int) socket_attempt_until_done(socket, SOCKET_WAIT_SEND, socket->send_timeout_ms, false,
                                             connected_attempt, NULL);

    if (result < 0 && errno == EAGAIN && socket->state == STREAM_CONNECTING) {
        errno = EINPROGRESS;
    }

    return result;
}

/* ------------------------------------------------------------------------- */
/* For poll() and select()                                                   */
/* ------------------------------------------------------------------------- */

static short connected_events(const socket_t *socket) {
    bool readable = socket->rx_len > 0 || socket->peer_closed || socket->receive_shut;
    bool writable = !socket->send_shut && ipv4_tcp_send_space(socket->connection) > 0;

    return (short) ((readable ? IPV4_POLLIN : 0) | (writable ? IPV4_POLLOUT : 0));
}

/* Data that arrived before the end can still be read. A call on an ended
 * socket does not wait, whichever way it is: so readable and writable. */
static short ended_events(const socket_t *socket) {
    short events = IPV4_POLLIN | IPV4_POLLOUT | IPV4_POLLHUP;

    return (short) (socket->error != 0 ? events | IPV4_POLLERR : events);
}

/* A socket never connected reports as Linux does: nothing to wait for */
short stream_socket_events(const socket_t *socket) {
    switch (socket->state) {
        case STREAM_LISTENING:
            return connections_awaiting(socket) > 0 ? IPV4_POLLIN : 0;

        case STREAM_CONNECTING:
            return 0;

        case STREAM_CONNECTED:
            return connected_events(socket);

        case STREAM_ENDED:
            return ended_events(socket);

        case STREAM_NEW:
        default:
            return IPV4_POLLOUT | IPV4_POLLHUP;
    }
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t sent;
} send_arguments_t;

static bool can_send(const socket_t *socket) {
    if (socket->state == STREAM_CONNECTED && !socket->send_shut) {
        return true;
    }

    if (socket->state == STREAM_ENDED && socket->error != 0) {
        errno = socket->error;
    } else {
        errno = socket->state == STREAM_ENDED || socket->send_shut ? EPIPE : ENOTCONN;
    }

    return false;
}

static ssize_t send_attempt(socket_t *socket, void *arguments) {
    send_arguments_t *send = arguments;

    if (!can_send(socket)) {
        return -1;
    }

    while (send->sent < send->len) {
        size_t left = send->len - send->sent;
        uint16_t taken = ipv4_tcp_send(socket->connection, send->data + send->sent,
                                       (uint16_t) (left > UINT16_MAX ? UINT16_MAX : left));

        if (taken == 0) {
            return SOCKET_WOULD_BLOCK;
        }

        send->sent += taken;
    }

    return (ssize_t) send->sent;
}

/* All of it, unless the call cannot wait or the connection fails: then what
 * was queued, if anything was */
ssize_t stream_socket_send(socket_t *socket, const void *data, size_t len, int flags) {
    send_arguments_t send = { .data = data, .len = len };
    ssize_t result = socket_attempt_until_done(socket, SOCKET_WAIT_SEND, socket->send_timeout_ms,
                                               (flags & IPV4_MSG_DONTWAIT) != 0, send_attempt, &send);

    return result < 0 && send.sent > 0 ? (ssize_t) send.sent : result;
}

/* ------------------------------------------------------------------------- */
/* Receiving                                                                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    void *data;
    size_t len;
    bool peek;
} receive_arguments_t;

static void reopen_window(socket_t *socket) {
    if (socket->connection != NULL) {
        socket->receive_stalled = false;
        offer_buffer_room(socket);
    }
}

static ssize_t take_received(socket_t *socket, const receive_arguments_t *receive) {
    uint16_t len = (uint16_t) (receive->len < socket->rx_len ? receive->len : socket->rx_len);

    socket_rx_peek(socket, 0, receive->data, len);

    if (!receive->peek) {
        socket_rx_discard(socket, len);
        reopen_window(socket);
    }

    return len;
}

/* What has arrived is given before the end of the connection is reported */
static ssize_t receive_attempt(socket_t *socket, void *arguments) {
    const receive_arguments_t *receive = arguments;

    if (socket->state == STREAM_NEW || socket->state == STREAM_LISTENING || socket->state == STREAM_CONNECTING) {
        errno = ENOTCONN;
        return -1;
    }

    if (socket->rx_len > 0) {
        return take_received(socket, receive);
    }

    if (socket->state == STREAM_ENDED && socket->error != 0) {
        errno = socket->error;
        socket->error = 0;
        return -1;
    }

    if (socket->state == STREAM_ENDED || socket->peer_closed || socket->receive_shut || receive->len == 0) {
        return 0;
    }

    return SOCKET_WOULD_BLOCK;
}

ssize_t stream_socket_receive(socket_t *socket, void *data, size_t len, int flags) {
    receive_arguments_t receive = { .data = data, .len = len, .peek = (flags & IPV4_MSG_PEEK) != 0 };

    return socket_attempt_until_done(socket, SOCKET_WAIT_RECEIVE, socket->receive_timeout_ms,
                                     (flags & IPV4_MSG_DONTWAIT) != 0, receive_attempt, &receive);
}

/* ------------------------------------------------------------------------- */

int stream_socket_shutdown(socket_t *socket, int how) {
    if (socket->state != STREAM_CONNECTED && socket->state != STREAM_ENDED) {
        errno = ENOTCONN;
        return -1;
    }

    if (how != IPV4_SHUT_WR) {
        socket->receive_shut = true;
        socket_rx_discard(socket, socket->rx_len);
        reopen_window(socket);
    }

    if (how != IPV4_SHUT_RD && !socket->send_shut) {
        socket->send_shut = true;

        if (socket->connection != NULL) {
            ipv4_tcp_close(socket->connection);
        }
    }

    socket_signal(socket);
    return 0;
}

void stream_socket_set_no_delay(socket_t *socket, bool no_delay) {
    socket->no_delay = no_delay;

    if (socket->connection != NULL) {
        ipv4_tcp_set_no_delay(socket->connection, no_delay);
    }
}
