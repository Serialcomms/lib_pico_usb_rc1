/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * UDP (RFC 768) on the IPv4 stack. Ports are bound to handlers; there are
 * no sockets and no receive queue: a handler is called with the datagram
 * still in the stack's receive frame.
 *
 * Everything here runs in the stack's async context. A handler already
 * does. Thread code takes the context's lock around a send:
 *
 *   async_context_acquire_lock_blocking(ipv4_context());
 *   memcpy(ipv4_udp_payload(), data, len);
 *   ipv4_udp_send(local_port, destination, remote_port, len);
 *   async_context_release_lock(ipv4_context());
 */

#ifndef PICO_IPV4_UDP_H
#define PICO_IPV4_UDP_H

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IPV4_UDP_HEADER_BYTES           8
#define IPV4_UDP_MAX_PAYLOAD            (IPV4_MAX_PAYLOAD - IPV4_UDP_HEADER_BYTES)

/* A received datagram, checksum verified. Valid only during the handler
 * call. */
typedef struct {
    ipv4_address_t source;
    uint16_t source_port;
    ipv4_address_t destination;
    uint16_t destination_port;
    bool broadcast;                     /* not sent to this host alone */
    const uint8_t *data;
    uint16_t len;
} ipv4_udp_datagram_t;

typedef void (*ipv4_udp_handler_t)(const ipv4_udp_datagram_t *datagram, void *context);

/* Deliver datagrams for port to handler. False if the port is taken, is
 * zero, or PICO_IPV4_UDP_PORTS are bound already. After ipv4_init(). */
bool ipv4_udp_bind(uint16_t port, ipv4_udp_handler_t handler, void *context);

void ipv4_udp_unbind(uint16_t port);

/* Bind a port chosen at random from 49152 to 65535, for a client that
 * unbinds it when its answer is in: an answer is then harder to forge
 * (RFC 5452). The port, or zero if none could be bound. */
uint16_t ipv4_udp_bind_ephemeral(ipv4_udp_handler_t handler, void *context);

/* Where to build the next datagram's data: IPV4_UDP_MAX_PAYLOAD bytes,
 * valid until ipv4_udp_send(). A handler may build its answer here while
 * reading the datagram it was given. */
uint8_t *ipv4_udp_payload(void);

/* Send len bytes of ipv4_udp_payload(). False if dropped, for the reasons
 * ipv4_output_send() gives: the first datagram to a neighbour not yet
 * resolved is lost to an ARP request. */
bool ipv4_udp_send(uint16_t source_port, ipv4_address_t destination, uint16_t destination_port, uint16_t len);

/* The same with a time-to-live other than the default (PICO_IPV4_DEFAULT_TTL;
 * 1 to a multicast group) */
bool ipv4_udp_send_with_ttl(uint16_t source_port, ipv4_address_t destination, uint16_t destination_port,
                            uint16_t len, uint8_t ttl);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_UDP_H */
