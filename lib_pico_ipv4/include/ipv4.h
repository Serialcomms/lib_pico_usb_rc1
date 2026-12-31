/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4.h
 *  \defgroup pico_ipv4 pico_ipv4
 *
 * \brief IPv4 for one Ethernet-like link: ARP, IPv4 without fragmentation, and ICMP echo
 *
 * Transport protocols attach with ipv4_register_protocol().
 *
 * The stack runs in an SDK async context (pico/async_context.h). The link
 * driver's interrupt marks a worker pending; the worker reads the frames
 * and answers them. Nothing is polled:
 *
 * \code
 *   static usb_ncm_t net;
 *
 *   static const ipv4_config_t ip_config = {
 *       .address = IPV4_ADDRESS(192, 168, 7, 1),
 *       .netmask = IPV4_ADDRESS(255, 255, 255, 0),
 *   };
 *
 *   usb_ncm_init(&net, NULL);
 *   ipv4_usb_ncm_init(&net, &ip_config);
 *   usb_device_init(&device_config);
 *
 *   for (;;) {
 *       __wfi();
 *   }
 * \endcode
 *
 * Contexts. Callbacks and protocol handlers run in the async context: with
 * the default (threadsafe background) context that is a low-priority
 * interrupt on the core that called ipv4_init(), so they must not block.
 * The ipv4_output_*() functions and ipv4_icmp_send_unreachable() may only
 * be called there. ipv4_set_addresses() is for thread code and takes the
 * context's lock. The remaining functions read single words and are safe
 * anywhere.
 */

#ifndef PICO_IPV4_H
#define PICO_IPV4_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/async_context.h"

#include "ipv4_config.h"
#include "ipv4_link.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief An IPv4 address in host byte order: 192.168.7.1 is 0xC0A80701
 *  \ingroup pico_ipv4
 */
typedef uint32_t ipv4_address_t;

/*! \brief An ipv4_address_t from its four dotted-decimal parts
 *  \ingroup pico_ipv4
 *
 * A constant expression: usable in a static initialiser.
 */
#define IPV4_ADDRESS(a, b, c, d) \
    ((ipv4_address_t) (((uint32_t) (a) << 24) | ((uint32_t) (b) << 16) | ((uint32_t) (c) << 8) | (uint32_t) (d)))

#define IPV4_ADDRESS_NONE               ((ipv4_address_t) 0)            /*!< 0.0.0.0: no address */
#define IPV4_ADDRESS_BROADCAST          ((ipv4_address_t) 0xFFFFFFFFu)  /*!< 255.255.255.255 */

#define IPV4_PROTOCOL_ICMP              1
#define IPV4_PROTOCOL_IGMP              2
#define IPV4_PROTOCOL_TCP               6
#define IPV4_PROTOCOL_UDP               17

#define IPV4_HEADER_BYTES               20      /*!< IPv4 header as sent: no options */
#define IPV4_MAX_PAYLOAD                (PICO_IPV4_MTU - IPV4_HEADER_BYTES)  /*!< Most bytes one packet carries */

#define IPV4_ICMP_PROTOCOL_UNREACHABLE  2       /*!< ICMP destination unreachable code */
#define IPV4_ICMP_PORT_UNREACHABLE      3       /*!< ICMP destination unreachable code */

/*! \brief A received packet, validated
 *  \ingroup pico_ipv4
 *
 * Checked: version, lengths, header checksum, not a fragment, no source
 * route, addressed to this host, to a broadcast address or to a joined
 * multicast group. Valid only during the handler call. The payload follows
 * the header in memory.
 */
typedef struct {
    ipv4_address_t source;
    ipv4_address_t destination;
    uint8_t protocol;                   /*!< IPV4_PROTOCOL_x */
    bool broadcast;                     /*!< Not sent to this host alone */
    const uint8_t *header;
    uint16_t header_len;
    const uint8_t *payload;
    uint16_t payload_len;
} ipv4_packet_t;

/*! \brief Called in the async context with each packet for a registered protocol
 *  \ingroup pico_ipv4
 *
 * \param packet Valid only during the call
 * \param context As given to ipv4_register_protocol()
 */
typedef void (*ipv4_protocol_handler_t)(const ipv4_packet_t *packet, void *context);

/*! \brief What ipv4_init() is given: context, addresses and callbacks
 *  \ingroup pico_ipv4
 *
 * The callbacks run in the async context and are passed callback_context.
 */
typedef struct {
    /*! NULL: ipv4_default_context(), created on the calling core */
    async_context_t *context;

    /*! All three may be zero and set later with ipv4_set_addresses(). With
     * no address the stack answers nothing but accepts any unicast packet
     * the link delivers, which is what a DHCP client needs. */
    ipv4_address_t address;
    ipv4_address_t netmask;             /*!< See address */
    ipv4_address_t gateway;             /*!< See address */

    /*! Offered every received frame before the stack looks at it; true
     * takes it. For protocols that are not IP. May be NULL. */
    bool (*claim_frame)(const uint8_t *frame, uint16_t len, void *context);

    /*! The link came up or went down. May be NULL. */
    void (*link_changed)(bool up, void *context);

    /*! After an echo request (ping) from source has been answered. May be
     * NULL. */
    void (*echo_answered)(ipv4_address_t source, void *context);

    void *callback_context;             /*!< Passed to each callback */
} ipv4_config_t;

/*! \brief Counters since ipv4_init(), read with ipv4_counters()
 *  \ingroup pico_ipv4
 *
 * Written in the async context; each is a single word.
 */
typedef struct {
    uint32_t rx_frames;                 /*!< Read from the link */
    uint32_t rx_claimed;                /*!< Taken by claim_frame */
    uint32_t rx_other_station;          /*!< Unicast to another MAC address */
    uint32_t rx_unknown_type;           /*!< Neither IPv4 nor ARP */
    uint32_t rx_malformed;              /*!< Too short, or a header that lies */
    uint32_t rx_bad_checksum;           /*!< IPv4 header or ICMP */
    uint32_t rx_fragments;              /*!< Dropped: no reassembly */
    uint32_t rx_misaddressed;           /*!< Link-layer broadcast of a unicast IP packet */
    uint32_t rx_source_routed;          /*!< Dropped: carries a source route option */
    uint32_t rx_other_host;             /*!< IPv4 for another address */
    uint32_t rx_no_protocol;            /*!< No handler registered */
    uint32_t rx_delivered;              /*!< Handed to a protocol handler */

    uint32_t tx_frames;                 /*!< Accepted by the link */
    uint32_t tx_refused;                /*!< Refused by the link: TCP sends it later, the rest is dropped */
    uint32_t tx_no_route;               /*!< Off-link with no gateway, or no address */

    uint32_t link_stalls;               /*!< Far end stopped taking frames: link taken as down */
    uint32_t link_silences;             /*!< Gateway stopped answering: link taken as down */
    uint32_t link_keepalives_sent;      /*!< ARP requests sent to a link with nothing arriving */

    uint32_t arp_requests_sent;
    uint32_t arp_requests_suppressed;   /*!< Asked within the last second, or table all pending */
    uint32_t arp_replies_sent;
    uint32_t arp_misses;                /*!< Packets dropped awaiting resolution */
    uint32_t arp_conflicts;             /*!< Another station claimed our address */

    uint32_t echo_replies_sent;
    uint32_t unreachables_sent;
    uint32_t unreachables_suppressed;   /*!< Over the rate limit */

    uint32_t udp_delivered;             /*!< Handed to a bound port's handler */
    uint32_t udp_no_port;               /*!< No handler bound */
    uint32_t udp_sent;

    uint32_t tcp_received;              /*!< Segments that passed validation */
    uint32_t tcp_sent;                  /*!< Segments of every kind that left */
    uint32_t tcp_retransmitted;
    uint32_t tcp_out_of_order;          /*!< Dropped: not the next in sequence */
    uint32_t tcp_resets_sent;
    uint32_t tcp_replies_suppressed;    /*!< Challenges and resets over their rate limits */
} ipv4_counters_t;

/*! \brief Start the stack on a link
 *  \ingroup pico_ipv4
 *
 * Call once, before the link reports up.
 *
 * \param link The link driver's functions; the structure is copied
 * \param config Context, addresses and callbacks
 * \return false if no async context could be had
 */
bool ipv4_init(const ipv4_link_t *link, const ipv4_config_t *config);

/*! \brief The library's own threadsafe background context
 *  \ingroup pico_ipv4
 *
 * Created on the first call, on the calling core.
 *
 * \return The context, or NULL if it could not be created (no free user IRQ or hardware alarm)
 */
async_context_t *ipv4_default_context(void);

/*! \brief The context the stack runs in
 *  \ingroup pico_ipv4
 *
 * For an upper layer's own workers, and for thread code to take its lock.
 *
 * \return The context given to, or created by, ipv4_init()
 */
async_context_t *ipv4_context(void);

/*! \brief Change this host's address, netmask and gateway
 *  \ingroup pico_ipv4
 *
 * From thread code, after ipv4_init(): takes the context's lock. Forgets
 * resolved neighbours.
 *
 * \param address This host's address, or IPV4_ADDRESS_NONE
 * \param netmask The subnet's mask
 * \param gateway The router for other subnets, or IPV4_ADDRESS_NONE
 */
void ipv4_set_addresses(ipv4_address_t address, ipv4_address_t netmask, ipv4_address_t gateway);

/*! \brief This host's address
 *  \ingroup pico_ipv4
 *
 * \return The address, or IPV4_ADDRESS_NONE while there is none
 */
ipv4_address_t ipv4_address(void);

/*! \brief The subnet mask in use
 *  \ingroup pico_ipv4
 *
 * \return The netmask
 */
ipv4_address_t ipv4_netmask(void);

/*! \brief The gateway in use
 *  \ingroup pico_ipv4
 *
 * \return The gateway, or IPV4_ADDRESS_NONE while there is none
 */
ipv4_address_t ipv4_gateway(void);

/*! \brief Whether the link is up
 *  \ingroup pico_ipv4
 *
 * \return true while the link driver reports up and the stack has not taken it as down
 */
bool ipv4_link_up(void);

/*! \brief The stack's counters
 *  \ingroup pico_ipv4
 *
 * \return Counters since ipv4_init(); safe to read anywhere
 */
const ipv4_counters_t *ipv4_counters(void);

/* --- for transport protocols; async context only --- */

/*! \brief Attach a transport protocol
 *  \ingroup pico_ipv4
 *
 * One handler per protocol number. Call after ipv4_init().
 *
 * \param protocol IP protocol number, IPV4_PROTOCOL_x
 * \param handler Called in the async context with each packet
 * \param context Passed to handler
 * \return false if the table is full or the protocol is taken
 */
bool ipv4_register_protocol(uint8_t protocol, ipv4_protocol_handler_t handler, void *context);

/*! \brief Where to build the next packet's payload
 *  \ingroup pico_ipv4
 *
 * Async context only. There is one transmit buffer, so build and send
 * without returning to the context in between.
 *
 * \return IPV4_MAX_PAYLOAD bytes, valid until ipv4_output_send()
 */
uint8_t *ipv4_output_payload(void);

/*! \brief Send the payload built in ipv4_output_payload() from this host's address
 *  \ingroup pico_ipv4
 *
 * Async context only. While the next hop is not yet resolved an ARP request
 * goes out, at most one a second for each address; a retry after the answer
 * succeeds.
 *
 * \param destination Where to send it
 * \param protocol IP protocol number, IPV4_PROTOCOL_x
 * \param payload_len Bytes of payload, at most IPV4_MAX_PAYLOAD
 * \return false if dropped: no route, the link refused it, or the next hop is not yet resolved
 */
bool ipv4_output_send(ipv4_address_t destination, uint8_t protocol, uint16_t payload_len);

/*! \brief Answer a received packet with ICMP destination unreachable
 *  \ingroup pico_ipv4
 *
 * Async context only. Does nothing for a broadcast or a packet with no
 * source address.
 *
 * \param packet The packet being refused
 * \param code IPV4_ICMP_PROTOCOL_UNREACHABLE or IPV4_ICMP_PORT_UNREACHABLE
 */
void ipv4_icmp_send_unreachable(const ipv4_packet_t *packet, uint8_t code);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_H */
