/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * IPv4 (RFC 791) for a host on one link: no forwarding, no fragmentation
 * or reassembly, options accepted and ignored, none sent.
 */

#include <string.h>

#include "ipv4_internal.h"

#define IP_VERSION_LENGTH_OFFSET        0
#define IP_TOTAL_LENGTH_OFFSET          2
#define IP_IDENTIFICATION_OFFSET        4
#define IP_FRAGMENT_OFFSET              6
#define IP_TTL_OFFSET                   8
#define IP_PROTOCOL_OFFSET              9
#define IP_CHECKSUM_OFFSET              10
#define IP_SOURCE_OFFSET                12
#define IP_DESTINATION_OFFSET           16

#define IP_VERSION_4                    4
#define IP_FLAG_DONT_FRAGMENT           0x4000
#define IP_FLAG_MORE_FRAGMENTS          0x2000
#define IP_FRAGMENT_OFFSET_MASK         0x1FFF

#define IP_MULTICAST_PREFIX             0xE0000000u     /* 224.0.0.0/4 */
#define IP_MULTICAST_MASK               0xF0000000u
#define IP_LOOPBACK_PREFIX              0x7F000000u     /* 127.0.0.0/8 */
#define IP_LOOPBACK_MASK                0xFF000000u

#define IP_MULTICAST_DEFAULT_TTL        1               /* RFC 1112: this link only */

#define IP_OPTION_END                   0
#define IP_OPTION_NO_OPERATION          1
#define IP_OPTION_LOOSE_SOURCE_ROUTE    131
#define IP_OPTION_STRICT_SOURCE_ROUTE   137

/* Router Alert (RFC 2113), "examine this packet": the whole option */
#define IP_ROUTER_ALERT_BYTES           4
static const uint8_t router_alert_option[IP_ROUTER_ALERT_BYTES] = { 0x94, 0x04, 0x00, 0x00 };

/* 01:00:5E, then the low 23 bits of the group address (RFC 1112) */
#define MULTICAST_MAC_GROUP_MASK        0x007FFFFFu

typedef struct {
    uint8_t protocol;
    ipv4_protocol_handler_t handler;
    void *context;
} protocol_entry_t;

static protocol_entry_t protocols[PICO_IPV4_MAX_PROTOCOLS];
static uint8_t protocol_count;

/* ------------------------------------------------------------------------- */
/* Addresses                                                                 */
/* ------------------------------------------------------------------------- */

static bool address_is_multicast(ipv4_address_t address) {
    return (address & IP_MULTICAST_MASK) == IP_MULTICAST_PREFIX;
}

static bool address_is_loopback(ipv4_address_t address) {
    return (address & IP_LOOPBACK_MASK) == IP_LOOPBACK_PREFIX;
}

static bool address_is_on_link(ipv4_address_t address) {
    return ((address ^ ipv4_stack.address) & ipv4_stack.netmask) == 0;
}

/* 255.255.255.255, or the all-ones host on this subnet. A /31 has two
 * hosts and no broadcast address (RFC 3021); nor has a /32. */
static bool address_is_broadcast(ipv4_address_t address) {
    ipv4_address_t host_bits = ~ipv4_stack.netmask;

    if (address == IPV4_ADDRESS_BROADCAST) {
        return true;
    }

    return ipv4_stack.address != IPV4_ADDRESS_NONE && host_bits > 1
           && address_is_on_link(address) && (address & host_bits) == host_bits;
}

/* With no address yet, whatever the link delivered to this station is
 * taken: a DHCP server's offer is addressed to the address being offered */
static bool destination_is_this_host(ipv4_address_t destination) {
    return ipv4_stack.address == IPV4_ADDRESS_NONE || destination == ipv4_stack.address;
}

/* A group is taken only while joined (ipv4_multicast.c) */
static bool destination_is_accepted(const ipv4_packet_t *packet) {
    if (address_is_multicast(packet->destination)) {
        return ipv4_multicast_is_member(packet->destination);
    }

    return packet->broadcast || destination_is_this_host(packet->destination);
}

/* This host's own address as the source is a forgery (the LAND attack):
 * answering it would be talking to itself */
static bool source_is_this_host(ipv4_address_t source) {
    return ipv4_stack.address != IPV4_ADDRESS_NONE && source == ipv4_stack.address;
}

static bool source_is_plausible(ipv4_address_t source) {
    return !address_is_broadcast(source) && !address_is_multicast(source) && !address_is_loopback(source)
           && !source_is_this_host(source);
}

/* ------------------------------------------------------------------------- */
/* Protocols                                                                 */
/* ------------------------------------------------------------------------- */

static const protocol_entry_t *find_protocol(uint8_t protocol) {
    for (uint8_t i = 0; i < protocol_count; i++) {
        if (protocols[i].protocol == protocol) {
            return &protocols[i];
        }
    }

    return NULL;
}

bool ipv4_register_protocol(uint8_t protocol, ipv4_protocol_handler_t handler, void *context) {
    if (handler == NULL || protocol_count >= PICO_IPV4_MAX_PROTOCOLS || find_protocol(protocol) != NULL) {
        return false;
    }

    protocols[protocol_count] = (protocol_entry_t) { .protocol = protocol, .handler = handler, .context = context };
    protocol_count++;

    return true;
}

void ipv4_ip_reset(void) {
    protocol_count = 0;
}

/* ------------------------------------------------------------------------- */
/* Receiving                                                                 */
/* ------------------------------------------------------------------------- */

/* Every length is the sender's claim until checked against what arrived.
 * Fills in the header and payload fields of the packet. */
static bool parse_lengths(const uint8_t *data, uint16_t len, ipv4_packet_t *packet) {
    uint16_t header_len;
    uint16_t total_len;

    if (len < IPV4_HEADER_BYTES || (data[IP_VERSION_LENGTH_OFFSET] >> 4) != IP_VERSION_4) {
        return false;
    }

    header_len = (uint16_t) ((data[IP_VERSION_LENGTH_OFFSET] & 0x0F) * 4);
    total_len = ipv4_read_u16(data + IP_TOTAL_LENGTH_OFFSET);

    /* A frame may be longer than the packet (Ethernet padding), never
     * shorter */
    if (header_len < IPV4_HEADER_BYTES || total_len < header_len || total_len > len) {
        return false;
    }

    packet->header = data;
    packet->header_len = header_len;
    packet->payload = data + header_len;
    packet->payload_len = (uint16_t) (total_len - header_len);

    return true;
}

typedef enum {
    OPTIONS_ACCEPTABLE,
    OPTIONS_MALFORMED,
    OPTIONS_SOURCE_ROUTED,
} options_verdict_t;

/* Options are not acted on, but two things about them matter. A length
 * that runs past the header is a malformed packet. And a source route asks
 * for the reply to retrace it (RFC 1122 section 3.2.2.6), which is not
 * done: such packets are dropped, as RFC 7126 recommends, rather than
 * answered by the ordinary route. */
static options_verdict_t examine_options(const uint8_t *header, uint16_t header_len) {
    uint16_t at = IPV4_HEADER_BYTES;

    while (at < header_len && header[at] != IP_OPTION_END) {
        uint8_t type = header[at];
        uint8_t option_len;

        if (type == IP_OPTION_NO_OPERATION) {
            at++;
            continue;
        }

        if (at + 1 >= header_len) {
            return OPTIONS_MALFORMED;
        }

        option_len = header[at + 1];

        if (option_len < 2 || at + option_len > header_len) {
            return OPTIONS_MALFORMED;
        }

        if (type == IP_OPTION_LOOSE_SOURCE_ROUTE || type == IP_OPTION_STRICT_SOURCE_ROUTE) {
            return OPTIONS_SOURCE_ROUTED;
        }

        at = (uint16_t) (at + option_len);
    }

    return OPTIONS_ACCEPTABLE;
}

/* False, with the reason counted */
static bool options_pass(const ipv4_packet_t *packet) {
    switch (examine_options(packet->header, packet->header_len)) {
        case OPTIONS_MALFORMED:
            ipv4_stack.counters.rx_malformed++;
            return false;

        case OPTIONS_SOURCE_ROUTED:
            ipv4_stack.counters.rx_source_routed++;
            return false;

        case OPTIONS_ACCEPTABLE:
        default:
            return true;
    }
}

static bool is_fragment(const uint8_t *header) {
    uint16_t fragment = ipv4_read_u16(header + IP_FRAGMENT_OFFSET);

    return (fragment & (IP_FLAG_MORE_FRAGMENTS | IP_FRAGMENT_OFFSET_MASK)) != 0;
}

/* A unicast packet in a broadcast frame is some other host's mistake, and
 * answering it is how broadcast storms start (RFC 1122 sections 3.2.2 and
 * 3.3.6). With no address there is no telling, and nothing is answered. */
static bool is_misaddressed(const ipv4_packet_t *packet) {
    return ipv4_stack.address != IPV4_ADDRESS_NONE && !packet->broadcast;
}

/* False, with the reason counted, for a packet that goes no further */
static bool validate(const uint8_t *data, uint16_t len, bool link_broadcast, ipv4_packet_t *packet) {
    if (!parse_lengths(data, len, packet)) {
        ipv4_stack.counters.rx_malformed++;
        return false;
    }

    if (ipv4_checksum(data, packet->header_len) != 0) {
        ipv4_stack.counters.rx_bad_checksum++;
        return false;
    }

    packet->source = ipv4_read_u32(data + IP_SOURCE_OFFSET);
    packet->destination = ipv4_read_u32(data + IP_DESTINATION_OFFSET);
    packet->protocol = data[IP_PROTOCOL_OFFSET];
    packet->broadcast = address_is_broadcast(packet->destination) || address_is_multicast(packet->destination);

    if (!source_is_plausible(packet->source)) {
        ipv4_stack.counters.rx_malformed++;
        return false;
    }

    if (link_broadcast && is_misaddressed(packet)) {
        ipv4_stack.counters.rx_misaddressed++;
        return false;
    }

    if (!destination_is_accepted(packet)) {
        ipv4_stack.counters.rx_other_host++;
        return false;
    }

    if (!options_pass(packet)) {
        return false;
    }

    if (is_fragment(data)) {
        ipv4_stack.counters.rx_fragments++;
        return false;
    }

    return true;
}

/* A packet from beyond the link came through the gateway, and shows the
 * gateway's station address still good */
static void confirm_neighbour(ipv4_address_t source, const uint8_t *source_mac) {
    bool routed = ipv4_stack.gateway != IPV4_ADDRESS_NONE && !address_is_on_link(source);

    ipv4_arp_confirm(routed ? ipv4_stack.gateway : source, source_mac);
}

void ipv4_ip_input(const uint8_t *source_mac, bool link_broadcast, const uint8_t *data, uint16_t len) {
    const protocol_entry_t *entry;
    ipv4_packet_t packet;

    if (!validate(data, len, link_broadcast, &packet)) {
        return;
    }

    confirm_neighbour(packet.source, source_mac);

    entry = find_protocol(packet.protocol);

    if (entry == NULL) {
        ipv4_stack.counters.rx_no_protocol++;
        ipv4_icmp_send_unreachable(&packet, IPV4_ICMP_PROTOCOL_UNREACHABLE);
        return;
    }

    ipv4_stack.counters.rx_delivered++;
    entry->handler(&packet, entry->context);
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

void ipv4_ip_multicast_mac(ipv4_address_t group, uint8_t *mac) {
    uint32_t low = group & MULTICAST_MAC_GROUP_MASK;

    mac[0] = 0x01;
    mac[1] = 0x00;
    mac[2] = 0x5E;
    mac[3] = (uint8_t) (low >> 16);
    mac[4] = (uint8_t) (low >> 8);
    mac[5] = (uint8_t) low;
}

/* The neighbour a packet for destination is handed to: the destination
 * itself on this subnet, otherwise the gateway. False with no way there. */
static bool next_hop(ipv4_address_t destination, ipv4_address_t *hop) {
    if (ipv4_stack.address == IPV4_ADDRESS_NONE) {
        return false;
    }

    if (address_is_on_link(destination)) {
        *hop = destination;
        return true;
    }

    *hop = ipv4_stack.gateway;
    return ipv4_stack.gateway != IPV4_ADDRESS_NONE;
}

typedef enum {
    RESOLVED,
    NO_ROUTE,
    AWAITING_ARP,
} resolution_t;

static resolution_t resolve_destination_mac(ipv4_address_t destination, uint8_t *mac) {
    ipv4_address_t hop;

    if (address_is_broadcast(destination)) {
        memcpy(mac, ipv4_ethernet_broadcast, IPV4_MAC_ADDRESS_BYTES);
        return RESOLVED;
    }

    if (address_is_multicast(destination)) {
        ipv4_ip_multicast_mac(destination, mac);
        return RESOLVED;
    }

    if (!next_hop(destination, &hop)) {
        return NO_ROUTE;
    }

    if (!ipv4_arp_lookup(hop, mac)) {
        /* The request is built in the transmit frame, over the packet: the
         * packet is lost and its sender repeats it */
        ipv4_arp_request(hop);
        return AWAITING_ARP;
    }

    return RESOLVED;
}

/* Don't-fragment is always set, so the identification field is never used
 * for reassembly and may be constant (RFC 6864) */
static void write_header(uint8_t *header, uint16_t header_len, ipv4_address_t destination, uint8_t protocol,
                         uint8_t ttl, uint16_t total_len) {
    header[IP_VERSION_LENGTH_OFFSET] = (uint8_t) ((IP_VERSION_4 << 4) | (header_len / 4));
    header[1] = 0;                                  /* DSCP, ECN */
    ipv4_write_u16(header + IP_TOTAL_LENGTH_OFFSET, total_len);
    ipv4_write_u16(header + IP_IDENTIFICATION_OFFSET, 0);
    ipv4_write_u16(header + IP_FRAGMENT_OFFSET, IP_FLAG_DONT_FRAGMENT);
    header[IP_TTL_OFFSET] = ttl;
    header[IP_PROTOCOL_OFFSET] = protocol;
    ipv4_write_u16(header + IP_CHECKSUM_OFFSET, 0);
    ipv4_write_u32(header + IP_SOURCE_OFFSET, ipv4_stack.address);
    ipv4_write_u32(header + IP_DESTINATION_OFFSET, destination);

    ipv4_write_u16(header + IP_CHECKSUM_OFFSET, ipv4_checksum(header, header_len));
}

uint8_t *ipv4_output_payload(void) {
    return ipv4_ethernet_payload() + IPV4_HEADER_BYTES;
}

static uint8_t default_ttl(ipv4_address_t destination) {
    return address_is_multicast(destination) ? IP_MULTICAST_DEFAULT_TTL : PICO_IPV4_DEFAULT_TTL;
}

/* The payload was built for a header without options: move it up to make
 * room for the one option ever sent */
static void insert_router_alert(uint8_t *header, uint16_t payload_len) {
    memmove(header + IPV4_HEADER_BYTES + IP_ROUTER_ALERT_BYTES, header + IPV4_HEADER_BYTES, payload_len);
    memcpy(header + IPV4_HEADER_BYTES, router_alert_option, IP_ROUTER_ALERT_BYTES);
}

/* False, with the reason counted, when there is no station to send to */
static bool resolve_or_count(ipv4_address_t destination, uint8_t *mac) {
    switch (resolve_destination_mac(destination, mac)) {
        case NO_ROUTE:
            ipv4_stack.counters.tx_no_route++;
            return false;

        case AWAITING_ARP:
            ipv4_stack.counters.arp_misses++;
            return false;

        case RESOLVED:
        default:
            return true;
    }
}

bool ipv4_ip_send(ipv4_address_t destination, uint8_t protocol, uint16_t payload_len, uint8_t ttl,
                  bool router_alert) {
    uint8_t mac[IPV4_MAC_ADDRESS_BYTES];
    uint8_t *header = ipv4_ethernet_payload();
    uint16_t header_len = (uint16_t) (IPV4_HEADER_BYTES + (router_alert ? IP_ROUTER_ALERT_BYTES : 0));
    uint16_t total_len = (uint16_t) (header_len + payload_len);

    if (payload_len > PICO_IPV4_MTU - header_len || !resolve_or_count(destination, mac)) {
        return false;
    }

    if (router_alert) {
        insert_router_alert(header, payload_len);
    }

    write_header(header, header_len, destination, protocol, ttl != 0 ? ttl : default_ttl(destination), total_len);

    return ipv4_ethernet_send(mac, ETHERNET_TYPE_IPV4, total_len);
}

bool ipv4_output_send(ipv4_address_t destination, uint8_t protocol, uint16_t payload_len) {
    return ipv4_ip_send(destination, protocol, payload_len, 0, false);
}
