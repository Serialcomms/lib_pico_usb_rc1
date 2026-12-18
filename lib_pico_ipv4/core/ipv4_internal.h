/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Internal: state and functions shared between the stack's source files.
 * Everything here runs in the async context unless it says otherwise.
 */

#ifndef PICO_IPV4_INTERNAL_H
#define PICO_IPV4_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "ipv4.h"

#define ETHERNET_HEADER_BYTES           14
#define ETHERNET_MAC_GROUP_BIT          0x01    /* first octet: broadcast or multicast */
#define ETHERNET_TYPE_IPV4              0x0800
#define ETHERNET_TYPE_ARP               0x0806

#define IPV4_FRAME_BYTES                (PICO_IPV4_MTU + ETHERNET_HEADER_BYTES)

typedef struct {
    async_context_t *context;
    ipv4_link_t link;

    ipv4_address_t address;
    ipv4_address_t netmask;
    ipv4_address_t gateway;

    bool (*claim_frame)(const uint8_t *frame, uint16_t len, void *context);
    void (*link_changed)(bool up, void *context);
    void (*echo_answered)(ipv4_address_t source, void *context);
    void *callback_context;

    struct ipv4_link_listener *link_listeners;
    struct ipv4_address_listener *address_listeners;
    struct ipv4_icmp_error_listener *icmp_error_listeners;

    async_when_pending_worker_t service_worker;
    async_at_time_worker_t tick_worker;
    bool tick_armed;

    /* Written by the link driver's interrupt, applied by the worker */
    volatile bool link_pending;
    volatile bool link_reported;
    volatile bool write_ready_pending;
    volatile uint32_t transmit_progress;
    bool driver_link_up;                /* as the driver last reported it */
    bool transmit_stalled;              /* the far end is not taking frames */
    bool far_end_silent;                /* the gateway is not answering */
    bool sending_keepalive;             /* goes out though the far end is silent */
    bool link_up;                       /* driver_link_up, not stalled, not silent */

    /* ipv4_link_watch.c */
    async_at_time_worker_t watch_worker;
    uint32_t watch_progress_seen;
    uint32_t watch_stalled_ms;
    uint32_t watch_quiet_ms;
    uint32_t watch_rx_frames_seen;
    ipv4_address_t watch_gateway;       /* outlives the address a down link loses */
    uint8_t watch_unanswered;           /* keepalives to the gateway since a frame arrived */

    /* The last frame offered to an up link was not taken. Cleared by
     * whoever asks, before it sends. */
    bool link_refused;

    /* Told when the link has room again after refusing a frame */
    void (*write_ready)(void);

    /* One frame each way: a single context needs no more */
    uint8_t rx_frame[IPV4_FRAME_BYTES];
    uint8_t tx_frame[IPV4_FRAME_BYTES];

    ipv4_counters_t counters;
} ipv4_stack_t;

extern ipv4_stack_t ipv4_stack;

static inline uint16_t ipv4_read_u16(const uint8_t *p) {
    return (uint16_t) ((p[0] << 8) | p[1]);
}

static inline uint32_t ipv4_read_u32(const uint8_t *p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static inline void ipv4_write_u16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t) (value >> 8);
    p[1] = (uint8_t) value;
}

static inline void ipv4_write_u32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t) (value >> 24);
    p[1] = (uint8_t) (value >> 16);
    p[2] = (uint8_t) (value >> 8);
    p[3] = (uint8_t) value;
}

/* --- ipv4_stack.c --- */

/* The one-second tick runs only while something needs it */
void ipv4_stack_request_tick(void);

/* For the link watch: the far end has stopped, or resumed, taking frames;
 * or answering */
void ipv4_stack_set_transmit_stalled(bool stalled);
void ipv4_stack_set_far_end_silent(bool silent);

/* Start (true) or stop watching, as the driver's link comes up or goes */
void ipv4_link_watch_restart(bool driver_link_up);

/* ipv4_set_addresses() for code already in the async context */
void ipv4_stack_apply_addresses(ipv4_address_t address, ipv4_address_t netmask, ipv4_address_t gateway);

/* Told of each link change, before the application is. For the stack's
 * optional modules. Adding one twice is harmless. The list is emptied by
 * ipv4_init(). */
typedef struct ipv4_link_listener {
    struct ipv4_link_listener *next;
    void (*link_changed)(bool up);
} ipv4_link_listener_t;

void ipv4_stack_add_link_listener(ipv4_link_listener_t *listener);
bool ipv4_stack_is_link_listener(const ipv4_link_listener_t *listener);

/* Told after each change of this host's addresses, by ipv4_set_addresses()
 * or the DHCP client. The same rules. */
typedef struct ipv4_address_listener {
    struct ipv4_address_listener *next;
    void (*addresses_changed)(void);
} ipv4_address_listener_t;

void ipv4_stack_add_address_listener(ipv4_address_listener_t *listener);

/* Called at the start of each ipv4_init(), while the old context is still
 * set, so that a module can take its at-time workers out of it before its
 * state is cleared. The list outlives ipv4_init(); a hook is added once and
 * must be static. */
typedef struct ipv4_reset_hook {
    struct ipv4_reset_hook *next;
    void (*before_reset)(void);
    bool listed;
} ipv4_reset_hook_t;

void ipv4_stack_add_reset_hook(ipv4_reset_hook_t *hook);

/* Changes at each ipv4_init(). A module that keeps state of its own
 * compares it with the value it last saw to know that state is stale. */
uint32_t ipv4_stack_generation(void);

/* --- ipv4_checksum.c --- */

/* The Internet checksum (RFC 1071), in steps so a pseudo-header can be
 * summed ahead of the data. Every piece but the last must be of even
 * length. */
uint32_t ipv4_checksum_add(uint32_t sum, const uint8_t *data, uint16_t len);
uint16_t ipv4_checksum_finish(uint32_t sum);

/* The UDP and TCP checksum: over a pseudo-header (source, destination,
 * zero, protocol, length) and then the message. Zero when the message
 * already holds a correct checksum. */
uint16_t ipv4_transport_checksum(ipv4_address_t source, ipv4_address_t destination, uint8_t protocol,
                                 const uint8_t *message, uint16_t len);

/* Over one piece. Zero when data already contains a correct checksum. */
uint16_t ipv4_checksum(const uint8_t *data, uint16_t len);

/* --- ipv4_ethernet.c --- */

extern const uint8_t ipv4_ethernet_broadcast[IPV4_MAC_ADDRESS_BYTES];

void ipv4_ethernet_input(const uint8_t *frame, uint16_t len);

/* The transmit frame after its Ethernet header: PICO_IPV4_MTU bytes */
uint8_t *ipv4_ethernet_payload(void);

/* Send payload_len bytes of ipv4_ethernet_payload() */
bool ipv4_ethernet_send(const uint8_t *destination, uint16_t type, uint16_t payload_len);

/* --- ipv4_arp.c --- */

void ipv4_arp_input(const uint8_t *packet, uint16_t len);

/* False when the address is not in the table */
bool ipv4_arp_lookup(ipv4_address_t address, uint8_t *mac);

/* Ask who has this address, unless that was asked within the last second.
 * A request sent overwrites the transmit frame. */
void ipv4_arp_request(ipv4_address_t address);

/* A packet arrived from this address and station: restart the entry's age
 * if it is still the same neighbour */
void ipv4_arp_confirm(ipv4_address_t address, const uint8_t *mac);

/* One second has passed. False when the table is empty. */
bool ipv4_arp_tick(void);

void ipv4_arp_flush(void);

/* Ask whether an address is free before taking it (RFC 5227 section 2.1.1):
 * an ARP request from no address, sent while the stack has none. From then
 * until ipv4_arp_probe_end(), any station that claims the address, or
 * probes for it too, is noted. */
void ipv4_arp_probe(ipv4_address_t address);
bool ipv4_arp_probe_found_owner(void);
void ipv4_arp_probe_end(void);

/* Tell the link the stack's address and station (RFC 5227 section 2.3) */
void ipv4_arp_announce(void);

/* For the link watch: a request for this address, sent to its owner alone
 * if known. The sender address is the stack's, which may be none. */
void ipv4_arp_keepalive(ipv4_address_t target);

/* --- ipv4_ip.c --- */

void ipv4_ip_reset(void);

/* The Ethernet address frames for a group are sent to (RFC 1112 section
 * 6.4): the low 23 bits of the group, so 32 groups share each */
void ipv4_ip_multicast_mac(ipv4_address_t group, uint8_t *mac);
/* link_broadcast: the frame was sent to a group address, not to this
 * station alone (RFC 1122 section 2.4) */
void ipv4_ip_input(const uint8_t *source_mac, bool link_broadcast, const uint8_t *packet, uint16_t len);

/* ipv4_output_send() with the rest of what a header can say. ttl 0: the
 * default for the destination. router_alert: with the Router Alert option
 * (RFC 2113), which IGMP messages carry. */
bool ipv4_ip_send(ipv4_address_t destination, uint8_t protocol, uint16_t payload_len, uint8_t ttl,
                  bool router_alert);

/* --- ipv4_multicast.c --- */

/* Forget every group; for ipv4_init(), before the stack's state is cleared */
void ipv4_multicast_reset(void);

/* Whether packets to this group are taken: a joined group, or all-systems
 * while any is joined */
bool ipv4_multicast_is_member(ipv4_address_t group);

/* --- ipv4_icmp.c --- */

void ipv4_icmp_init(void);

/* Told of each destination unreachable received about a packet this host
 * sent with the listener's protocol. transport is as much of that packet's
 * payload as the error quoted, at least 8 bytes. For the stack's optional
 * modules; the list is emptied by ipv4_init(). */
typedef struct ipv4_icmp_error_listener {
    struct ipv4_icmp_error_listener *next;
    uint8_t protocol;
    void (*on_unreachable)(uint8_t code, uint16_t next_hop_mtu, ipv4_address_t destination, const uint8_t *transport,
                        uint16_t transport_len);
} ipv4_icmp_error_listener_t;

void ipv4_icmp_add_error_listener(ipv4_icmp_error_listener_t *listener);

/* --- ipv4_udp.c --- */

void ipv4_udp_init(void);

#endif /* PICO_IPV4_INTERNAL_H */
