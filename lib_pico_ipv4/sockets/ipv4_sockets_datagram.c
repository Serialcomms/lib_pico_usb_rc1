/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SOCK_DGRAM on ipv4_udp. Each datagram waits in the socket's receive ring
 * behind a record of where it came from.
 */

#include <string.h>

#include "ipv4_udp.h"

#include "ipv4_sockets_internal.h"

/* The first datagram to a neighbour is lost to an ARP request; the answer
 * takes a millisecond or two. A blocking send tries again this often,
 * this many times, before it reports the host unreachable. */
#define SEND_RETRY_MS                   20
#define SEND_RETRIES                    25

typedef struct {
    ipv4_address_t source;
    uint16_t source_port;
    uint16_t len;
} datagram_record_t;

_Static_assert(PICO_IPV4_SOCKET_RECEIVE_BUFFER >= sizeof(datagram_record_t) + IPV4_UDP_MAX_PAYLOAD,
               "PICO_IPV4_SOCKET_RECEIVE_BUFFER cannot hold a full datagram");

/* ------------------------------------------------------------------------- */
/* UDP handler, in the async context                                         */
/* ------------------------------------------------------------------------- */

static bool is_from_peer(const socket_t *socket, const ipv4_udp_datagram_t *datagram) {
    return !socket->has_peer
           || (datagram->source == socket->peer_address && datagram->source_port == socket->peer_port);
}

/* A datagram with no room is dropped, as UDP allows */
static void on_datagram(const ipv4_udp_datagram_t *datagram, void *context) {
    socket_t *socket = context;
    datagram_record_t record = {
        .source = datagram->source,
        .source_port = datagram->source_port,
        .len = datagram->len,
    };

    if (socket->receive_shut || !is_from_peer(socket, datagram)
        || socket_rx_free(socket) < sizeof(record) + datagram->len) {
        return;
    }

    socket_rx_write(socket, &record, sizeof(record));
    socket_rx_write(socket, datagram->data, datagram->len);
    socket_signal(socket);
}

/* ------------------------------------------------------------------------- */
/* Ports                                                                     */
/* ------------------------------------------------------------------------- */

void datagram_socket_close(socket_t *socket) {
    if (socket->local_port != 0) {
        ipv4_udp_unbind(socket->local_port);
    }

    socket_free(socket);
}

/* Port zero asks for one of the stack's choosing */
int datagram_socket_bind(socket_t *socket, uint16_t port) {
    if (port == 0) {
        port = ipv4_udp_bind_ephemeral(on_datagram, socket);
    } else if (!ipv4_udp_bind(port, on_datagram, socket)) {
        port = 0;
    }

    if (port == 0) {
        errno = EADDRINUSE;
        return -1;
    }

    socket->local_port = port;
    return 0;
}

static bool has_local_port(socket_t *socket) {
    return socket->local_port != 0 || datagram_socket_bind(socket, 0) == 0;
}

/* Names the peer for send() and takes datagrams from it alone. What is
 * already waiting from others stays. */
int datagram_socket_connect(socket_t *socket, ipv4_address_t host, uint16_t port) {
    if (!has_local_port(socket)) {
        return -1;
    }

    socket->has_peer = true;
    socket->peer_address = host;
    socket->peer_port = port;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

static bool read_destination(const socket_t *socket, const struct ipv4_sockaddr *to, ipv4_socklen_t to_len,
                             ipv4_address_t *host, uint16_t *port) {
    if (to != NULL) {
        return socket_address_read(to, to_len, host, port);
    }

    if (!socket->has_peer) {
        errno = EDESTADDRREQ;
        return false;
    }

    *host = socket->peer_address;
    *port = socket->peer_port;
    return true;
}

static bool network_is_usable(void) {
    if (!ipv4_link_up()) {
        errno = ENETDOWN;
        return false;
    }

    if (ipv4_address() == IPV4_ADDRESS_NONE) {
        errno = ENETUNREACH;
        return false;
    }

    return true;
}

static bool send_once(const socket_t *socket, const void *data, uint16_t len, ipv4_address_t host, uint16_t port) {
    memcpy(ipv4_udp_payload(), data, len);
    return ipv4_udp_send(socket->local_port, host, port, len);
}

static ssize_t send_with_retries(socket_t *socket, const void *data, uint16_t len, ipv4_address_t host,
                                 uint16_t port, bool may_wait) {
    uint8_t closed_before = socket_times_closed(socket);

    for (unsigned attempt = 0; network_is_usable(); attempt++) {
        if (socket_times_closed(socket) != closed_before) {     /* closed while this waited */
            errno = EBADF;
            return -1;
        }

        if (send_once(socket, data, len, host, port)) {
            return len;
        }

        if (!may_wait) {
            errno = EAGAIN;
            return -1;
        }

        if (attempt == SEND_RETRIES) {
            errno = EHOSTUNREACH;
            return -1;
        }

        (void) socket_wait_ms(socket, SOCKET_WAIT_SEND, SEND_RETRY_MS);
    }

    return -1;
}

ssize_t datagram_socket_send(socket_t *socket, const void *data, size_t len, int flags,
                             const struct ipv4_sockaddr *to, ipv4_socklen_t to_len) {
    ipv4_address_t host;
    uint16_t port;
    bool may_wait = !socket->nonblocking && (flags & IPV4_MSG_DONTWAIT) == 0 && sockets_can_wait();

    if (socket->send_shut) {
        errno = EPIPE;
        return -1;
    }

    if (len > IPV4_UDP_MAX_PAYLOAD) {
        errno = EMSGSIZE;
        return -1;
    }

    if (!read_destination(socket, to, to_len, &host, &port) || !has_local_port(socket)) {
        return -1;
    }

    return send_with_retries(socket, data, (uint16_t) len, host, port, may_wait);
}

/* ------------------------------------------------------------------------- */
/* Receiving                                                                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    void *data;
    size_t len;
    bool peek;
    bool taken;
    datagram_record_t record;
} receive_arguments_t;

/* One datagram for each call: what does not fit data is discarded */
static ssize_t receive_attempt(socket_t *socket, void *arguments) {
    receive_arguments_t *receive = arguments;
    uint16_t copied;

    if (socket->rx_len == 0) {
        return socket->receive_shut ? 0 : SOCKET_WOULD_BLOCK;
    }

    socket_rx_peek(socket, 0, &receive->record, sizeof(receive->record));
    copied = (uint16_t) (receive->len < receive->record.len ? receive->len : receive->record.len);
    socket_rx_peek(socket, sizeof(receive->record), receive->data, copied);

    if (!receive->peek) {
        socket_rx_discard(socket, (uint16_t) (sizeof(receive->record) + receive->record.len));
    }

    receive->taken = true;
    return copied;
}

/* A datagram can always be handed to the stack */
short datagram_socket_events(const socket_t *socket) {
    bool readable = socket->rx_len > 0 || socket->receive_shut;

    return (short) ((readable ? IPV4_POLLIN : 0) | (socket->send_shut ? 0 : IPV4_POLLOUT));
}

ssize_t datagram_socket_receive(socket_t *socket, void *data, size_t len, int flags, struct ipv4_sockaddr *from,
                                ipv4_socklen_t *from_len) {
    receive_arguments_t receive = { .data = data, .len = len, .peek = (flags & IPV4_MSG_PEEK) != 0 };
    ssize_t result = socket_attempt_until_done(socket, SOCKET_WAIT_RECEIVE, socket->receive_timeout_ms,
                                               (flags & IPV4_MSG_DONTWAIT) != 0, receive_attempt, &receive);

    if (receive.taken) {
        socket_address_write(from, from_len, receive.record.source, receive.record.source_port);
    }

    return result;
}
