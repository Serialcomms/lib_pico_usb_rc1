/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_udp.h
 *  \defgroup pico_ipv4_udp pico_ipv4_udp
 *  \ingroup pico_ipv4
 *
 * \brief UDP (RFC 768) on the IPv4 stack
 *
 * Ports are bound to handlers; there are no sockets and no receive queue: a
 * handler is called with the datagram still in the stack's receive frame.
 *
 * Everything here runs in the stack's async context. A handler already
 * does. Thread code takes the context's lock around a send:
 *
 * \code
 *   async_context_acquire_lock_blocking(ipv4_context());
 *   memcpy(ipv4_udp_payload(), data, len);
 *   ipv4_udp_send(local_port, destination, remote_port, len);
 *   async_context_release_lock(ipv4_context());
 * \endcode
 */

#ifndef PICO_IPV4_UDP_H
#define PICO_IPV4_UDP_H

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IPV4_UDP_HEADER_BYTES           8       /*!< UDP header */
#define IPV4_UDP_MAX_PAYLOAD            (IPV4_MAX_PAYLOAD - IPV4_UDP_HEADER_BYTES)  /*!< Most data in a datagram */

/*! \brief A received datagram, checksum verified
 *  \ingroup pico_ipv4_udp
 *
 * Valid only during the handler call.
 */
typedef struct {
    ipv4_address_t source;
    uint16_t source_port;
    ipv4_address_t destination;
    uint16_t destination_port;
    bool broadcast;                     /*!< Not sent to this host alone */
    const uint8_t *data;
    uint16_t len;                       /*!< Bytes of data */
} ipv4_udp_datagram_t;

/*! \brief Called in the async context with each datagram for a bound port
 *  \ingroup pico_ipv4_udp
 *
 * \param datagram Valid only during the call
 * \param context As given to ipv4_udp_bind() or ipv4_udp_bind_ephemeral()
 */
typedef void (*ipv4_udp_handler_t)(const ipv4_udp_datagram_t *datagram, void *context);

/*! \brief Deliver datagrams for a port to a handler
 *  \ingroup pico_ipv4_udp
 *
 * After ipv4_init().
 *
 * \param port The local port; not zero
 * \param handler Called in the async context with each datagram; not NULL
 * \param context Passed to handler
 * \return false if the port is taken, is zero, handler is NULL, or PICO_IPV4_UDP_PORTS are bound already
 */
bool ipv4_udp_bind(uint16_t port, ipv4_udp_handler_t handler, void *context);

/*! \brief Stop delivering datagrams for a port
 *  \ingroup pico_ipv4_udp
 *
 * Does nothing if the port is not bound.
 *
 * \param port The port given to, or returned by, a bind
 */
void ipv4_udp_unbind(uint16_t port);

/*! \brief Bind a port chosen at random from 49152 to 65535
 *  \ingroup pico_ipv4_udp
 *
 * For a client that unbinds it when its answer is in: an answer is then
 * harder to forge (RFC 5452).
 *
 * \param handler Called in the async context with each datagram; not NULL
 * \param context Passed to handler
 * \return The port, or zero if none could be bound
 */
uint16_t ipv4_udp_bind_ephemeral(ipv4_udp_handler_t handler, void *context);

/*! \brief Where to build the next datagram's data
 *  \ingroup pico_ipv4_udp
 *
 * A handler may build its answer here while reading the datagram it was
 * given.
 *
 * \return IPV4_UDP_MAX_PAYLOAD bytes, valid until ipv4_udp_send()
 */
uint8_t *ipv4_udp_payload(void);

/*! \brief Send the data built in ipv4_udp_payload()
 *  \ingroup pico_ipv4_udp
 *
 * The first datagram to a neighbour not yet resolved is lost to an ARP
 * request.
 *
 * \param source_port The local port the datagram is sent from
 * \param destination Where to send it
 * \param destination_port The port there
 * \param len Bytes of ipv4_udp_payload() to send, at most IPV4_UDP_MAX_PAYLOAD
 * \return false if dropped: len is too great, or for the reasons ipv4_output_send() gives
 */
bool ipv4_udp_send(uint16_t source_port, ipv4_address_t destination, uint16_t destination_port, uint16_t len);

/*! \brief Send the data built in ipv4_udp_payload() with a time-to-live other than the default
 *  \ingroup pico_ipv4_udp
 *
 * As ipv4_udp_send(), which uses the default: PICO_IPV4_DEFAULT_TTL; 1 to a
 * multicast group.
 *
 * \param source_port The local port the datagram is sent from
 * \param destination Where to send it
 * \param destination_port The port there
 * \param len Bytes of ipv4_udp_payload() to send, at most IPV4_UDP_MAX_PAYLOAD
 * \param ttl The time-to-live; 0 for the default
 * \return false if dropped: len is too great, or for the reasons ipv4_output_send() gives
 */
bool ipv4_udp_send_with_ttl(uint16_t source_port, ipv4_address_t destination, uint16_t destination_port,
                            uint16_t len, uint8_t ttl);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_UDP_H */
