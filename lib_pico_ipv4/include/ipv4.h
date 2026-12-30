/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * IPv4 for one Ethernet-like link: ARP, IPv4 without fragmentation, and
 * ICMP echo. Transport protocols attach with ipv4_register_protocol().
 *
 * The stack runs in an SDK async context (pico/async_context.h). The link
 * driver's interrupt marks a worker pending; the worker reads the frames
 * and answers them. Nothing is polled:
 *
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

/* Host byte order: 192.168.7.1 is 0xC0A80701 */
typedef uint32_t ipv4_address_t;

#define IPV4_ADDRESS(a, b, c, d) \
    ((ipv4_address_t) (((uint32_t) (a) << 24) | ((uint32_t) (b) << 16) | ((uint32_t) (c) << 8) | (uint32_t) (d)))

#define IPV4_ADDRESS_NONE               ((ipv4_address_t) 0)
#define IPV4_ADDRESS_BROADCAST          ((ipv4_address_t) 0xFFFFFFFFu)

#define IPV4_PROTOCOL_ICMP              1
#define IPV4_PROTOCOL_IGMP              2
#define IPV4_PROTOCOL_TCP               6
#define IPV4_PROTOCOL_UDP               17

#define IPV4_HEADER_BYTES               20      /* as sent: no options */
#define IPV4_MAX_PAYLOAD                (PICO_IPV4_MTU - IPV4_HEADER_BYTES)

/* ICMP destination unreachable codes */
#define IPV4_ICMP_PROTOCOL_UNREACHABLE  2
#define IPV4_ICMP_PORT_UNREACHABLE      3

/* A received packet, validated: version, lengths, header checksum, not a
 * fragment, no source route, addressed to this host, to a broadcast
 * address or to a joined multicast group. Valid only during the handler
 * call. The payload follows the header in memory. */
typedef struct {
    ipv4_address_t source;
    ipv4_address_t destination;
    uint8_t protocol;
    bool broadcast;                     /* not sent to this host alone */
    const uint8_t *header;
    uint16_t header_len;
    const uint8_t *payload;
    uint16_t payload_len;
} ipv4_packet_t;

typedef void (*ipv4_protocol_handler_t)(const ipv4_packet_t *packet, void *context);

typedef struct {
    /* NULL: ipv4_default_context(), created on the calling core */
    async_context_t *context;

    /* All may be zero and set later with ipv4_set_addresses(). With no
     * address the stack answers nothing but accepts any unicast packet the
     * link delivers, which is what a DHCP client needs. */
    ipv4_address_t address;
    ipv4_address_t netmask;
    ipv4_address_t gateway;

    /* Offered every received frame before the stack looks at it; true
     * takes it. For protocols that are not IP. May be NULL. */
    bool (*claim_frame)(const uint8_t *frame, uint16_t len, void *context);

    void (*link_changed)(bool up, void *context);

    /* After an echo request (ping) from source has been answered. Runs in
     * the async context. May be NULL. */
    void (*echo_answered)(ipv4_address_t source, void *context);

    void *callback_context;
} ipv4_config_t;

/* Written in the async context; each is a single word */
typedef struct {
    uint32_t rx_frames;                 /* read from the link */
    uint32_t rx_claimed;                /* taken by claim_frame */
    uint32_t rx_other_station;          /* unicast to another MAC address */
    uint32_t rx_unknown_type;           /* neither IPv4 nor ARP */
    uint32_t rx_malformed;              /* too short, or a header that lies */
    uint32_t rx_bad_checksum;           /* IPv4 header or ICMP */
    uint32_t rx_fragments;              /* dropped: no reassembly */
    uint32_t rx_misaddressed;           /* link-layer broadcast of a unicast IP packet */
    uint32_t rx_source_routed;          /* dropped: carries a source route option */
    uint32_t rx_other_host;             /* IPv4 for another address */
    uint32_t rx_no_protocol;            /* no handler registered */
    uint32_t rx_delivered;              /* handed to a protocol handler */

    uint32_t tx_frames;                 /* accepted by the link */
    uint32_t tx_refused;                /* refused by the link: TCP sends it later, the rest is dropped */
    uint32_t tx_no_route;               /* off-link with no gateway, or no address */

    uint32_t link_stalls;               /* far end stopped taking frames: link taken as down */
    uint32_t link_silences;             /* gateway stopped answering: link taken as down */
    uint32_t link_keepalives_sent;      /* ARP requests sent to a link with nothing arriving */

    uint32_t arp_requests_sent;
    uint32_t arp_requests_suppressed;   /* asked within the last second, or table all pending */
    uint32_t arp_replies_sent;
    uint32_t arp_misses;                /* packets dropped awaiting resolution */
    uint32_t arp_conflicts;             /* another station claimed our address */

    uint32_t echo_replies_sent;
    uint32_t unreachables_sent;
    uint32_t unreachables_suppressed;   /* over the rate limit */

    uint32_t udp_delivered;             /* handed to a bound port's handler */
    uint32_t udp_no_port;               /* no handler bound */
    uint32_t udp_sent;

    uint32_t tcp_received;              /* segments that passed validation */
    uint32_t tcp_sent;                  /* segments of every kind that left */
    uint32_t tcp_retransmitted;
    uint32_t tcp_out_of_order;          /* dropped: not the next in sequence */
    uint32_t tcp_resets_sent;
    uint32_t tcp_replies_suppressed;    /* challenges and resets over their rate limits */
} ipv4_counters_t;

/* Once, before the link reports up. The link structure is copied. False if
 * no context could be had. */
bool ipv4_init(const ipv4_link_t *link, const ipv4_config_t *config);

/* The library's own threadsafe background context, created on first call on
 * the calling core. NULL if it could not be created (no free user IRQ or
 * hardware alarm). */
async_context_t *ipv4_default_context(void);

/* The context the stack runs in, for an upper layer's own workers */
async_context_t *ipv4_context(void);

/* From thread code, after ipv4_init(). Forgets resolved neighbours. */
void ipv4_set_addresses(ipv4_address_t address, ipv4_address_t netmask, ipv4_address_t gateway);

ipv4_address_t ipv4_address(void);
ipv4_address_t ipv4_netmask(void);
ipv4_address_t ipv4_gateway(void);

bool ipv4_link_up(void);

const ipv4_counters_t *ipv4_counters(void);

/* --- for transport protocols; async context only --- */

/* One handler per protocol number. False if the table is full or the
 * protocol is taken. Call after ipv4_init(). */
bool ipv4_register_protocol(uint8_t protocol, ipv4_protocol_handler_t handler, void *context);

/* Where to build the next packet's payload: IPV4_MAX_PAYLOAD bytes, valid
 * until ipv4_output_send(). There is one transmit buffer, so build and send
 * without returning to the context in between. */
uint8_t *ipv4_output_payload(void);

/* Send payload_len bytes of ipv4_output_payload() from this host's address.
 * False if dropped: no route, link refused it, or the next hop is not yet
 * resolved (an ARP request goes out, at most one a second for each
 * address; a retry after the answer succeeds). */
bool ipv4_output_send(ipv4_address_t destination, uint8_t protocol, uint16_t payload_len);

/* Answer a received packet with ICMP destination unreachable. Does nothing
 * for a broadcast or a packet with no source address. */
void ipv4_icmp_send_unreachable(const ipv4_packet_t *packet, uint8_t code);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_H */
