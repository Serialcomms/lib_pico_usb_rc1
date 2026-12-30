/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ARP for IPv4 over Ethernet (RFC 826), with a small table and no packet
 * queue: a packet for an unresolved neighbour is dropped by the caller
 * once the request has gone out, and whatever sent it tries again.
 *
 * The table fills from the ARP packets addressed to this host, which
 * bounds it on a busy bridged network, and a host that opens the
 * conversation has always asked first. Entries age by the stack's
 * one-second tick and are kept young by traffic from their owner.
 *
 * A request leaves a pending entry in the same table. While it is there no
 * second request goes out for that address, which is the flood prevention
 * RFC 1122 section 2.3.2.1 requires: at most one request a second for each
 * destination.
 */

#include <string.h>

#include "ipv4_internal.h"

#define ARP_PACKET_BYTES                28

#define ARP_HARDWARE_TYPE_OFFSET        0
#define ARP_PROTOCOL_TYPE_OFFSET        2
#define ARP_HARDWARE_LENGTH_OFFSET      4
#define ARP_PROTOCOL_LENGTH_OFFSET      5
#define ARP_OPERATION_OFFSET            6
#define ARP_SENDER_MAC_OFFSET           8
#define ARP_SENDER_ADDRESS_OFFSET       14
#define ARP_TARGET_MAC_OFFSET           18
#define ARP_TARGET_ADDRESS_OFFSET       24

#define ARP_HARDWARE_ETHERNET           1
#define ARP_PROTOCOL_ADDRESS_BYTES      4
#define ARP_OPERATION_REQUEST           1
#define ARP_OPERATION_REPLY             2

/* Counted in ticks, which are not aligned to the request: two ticks is
 * between one and two seconds, never less than one */
#define ARP_REQUEST_HOLD_TICKS          2

/* A neighbour heard from this recently is in use, and keeps its entry
 * against a sender nobody asked about */
#define ARP_IN_USE_SECONDS              5

typedef enum {
    ENTRY_FREE,
    ENTRY_PENDING,                      /* asked for, not yet answered */
    ENTRY_RESOLVED,
} entry_state_t;

typedef struct {
    entry_state_t state;
    ipv4_address_t address;
    uint8_t mac[IPV4_MAC_ADDRESS_BYTES];
    uint16_t age_seconds;
} arp_entry_t;

static arp_entry_t table[PICO_IPV4_ARP_TABLE_SIZE];

#define PENDING_LIMIT                   (PICO_IPV4_ARP_TABLE_SIZE > 1 ? PICO_IPV4_ARP_TABLE_SIZE / 2 : 1)

/* The target station address of a request, and of an entry not yet answered */
static const uint8_t unknown_mac[IPV4_MAC_ADDRESS_BYTES];

/* ------------------------------------------------------------------------- */
/* Table                                                                     */
/* ------------------------------------------------------------------------- */

/* Pending or resolved */
static arp_entry_t *find_entry(ipv4_address_t address) {
    for (uint8_t i = 0; i < PICO_IPV4_ARP_TABLE_SIZE; i++) {
        if (table[i].state != ENTRY_FREE && table[i].address == address) {
            return &table[i];
        }
    }

    return NULL;
}

static arp_entry_t *find_resolved_entry(ipv4_address_t address) {
    arp_entry_t *entry = find_entry(address);

    return entry != NULL && entry->state == ENTRY_RESOLVED ? entry : NULL;
}

static arp_entry_t *find_free_entry(void) {
    for (uint8_t i = 0; i < PICO_IPV4_ARP_TABLE_SIZE; i++) {
        if (table[i].state == ENTRY_FREE) {
            return &table[i];
        }
    }

    return NULL;
}

static bool is_gateway_entry(const arp_entry_t *entry) {
    return ipv4_stack.gateway != IPV4_ADDRESS_NONE && entry->address == ipv4_stack.gateway;
}

/* The resolved neighbour longest without confirmation; NULL if none. The
 * gateway is not offered: everything beyond the link depends on it. */
static arp_entry_t *find_oldest_neighbour(void) {
    arp_entry_t *oldest = NULL;

    for (uint8_t i = 0; i < PICO_IPV4_ARP_TABLE_SIZE; i++) {
        if (table[i].state != ENTRY_RESOLVED || is_gateway_entry(&table[i])) {
            continue;
        }

        if (oldest == NULL || table[i].age_seconds > oldest->age_seconds) {
            oldest = &table[i];
        }
    }

    return oldest;
}

static uint8_t pending_count(void) {
    uint8_t count = 0;

    for (uint8_t i = 0; i < PICO_IPV4_ARP_TABLE_SIZE; i++) {
        if (table[i].state == ENTRY_PENDING) {
            count++;
        }
    }

    return count;
}

/* Where a new entry may go: a free one, or the oldest resolved neighbour.
 * A pending entry is never given up, or the request it stands for could be
 * repeated early. NULL when there is nowhere. */
static arp_entry_t *entry_to_replace(void) {
    arp_entry_t *entry = find_free_entry();

    return entry != NULL ? entry : find_oldest_neighbour();
}

/* Where a sender this host did not ask about may go: a free entry, or that
 * of a neighbour gone quiet. Traffic keeps an entry young, so a station in
 * conversation is not pushed out by ARP packets from invented senders, and
 * with it every segment until the next request is answered. The sender
 * left out is asked for if it is ever sent to. */
static arp_entry_t *entry_for_unasked_sender(void) {
    arp_entry_t *entry = find_free_entry();

    if (entry == NULL) {
        entry = find_oldest_neighbour();

        if (entry != NULL && entry->age_seconds < ARP_IN_USE_SECONDS) {
            entry = NULL;
        }
    }

    return entry;
}

/* Requests may hold half the table. Any packet that draws a reply to an
 * unknown address causes one, so without the limit a few packets from
 * invented sources would push every real neighbour out. */
static arp_entry_t *entry_for_request(void) {
    return pending_count() < PENDING_LIMIT ? entry_to_replace() : NULL;
}

static void store_entry(arp_entry_t *entry, entry_state_t state, ipv4_address_t address, const uint8_t *mac) {
    entry->state = state;
    entry->address = address;
    entry->age_seconds = 0;
    memcpy(entry->mac, mac, IPV4_MAC_ADDRESS_BYTES);

    ipv4_stack_request_tick();
}

bool ipv4_arp_lookup(ipv4_address_t address, uint8_t *mac) {
    const arp_entry_t *entry = find_resolved_entry(address);

    if (entry == NULL) {
        return false;
    }

    memcpy(mac, entry->mac, IPV4_MAC_ADDRESS_BYTES);
    return true;
}

void ipv4_arp_confirm(ipv4_address_t address, const uint8_t *mac) {
    arp_entry_t *entry = find_resolved_entry(address);

    if (entry != NULL && memcmp(entry->mac, mac, IPV4_MAC_ADDRESS_BYTES) == 0) {
        entry->age_seconds = 0;
    }
}

static uint16_t entry_lifetime(const arp_entry_t *entry) {
    return entry->state == ENTRY_PENDING ? ARP_REQUEST_HOLD_TICKS : PICO_IPV4_ARP_AGE_SECONDS;
}

bool ipv4_arp_tick(void) {
    bool any_left = false;

    for (uint8_t i = 0; i < PICO_IPV4_ARP_TABLE_SIZE; i++) {
        if (table[i].state == ENTRY_FREE) {
            continue;
        }

        if (++table[i].age_seconds >= entry_lifetime(&table[i])) {
            table[i].state = ENTRY_FREE;
        } else {
            any_left = true;
        }
    }

    return any_left;
}

void ipv4_arp_flush(void) {
    memset(table, 0, sizeof(table));
}

/* ------------------------------------------------------------------------- */
/* Address probe                                                             */
/* ------------------------------------------------------------------------- */

static struct {
    ipv4_address_t address;             /* none: no probe in progress */
    bool owner_found;
} probe;

/* Another station holds the probed address if it sends from it, and wants
 * it if it probes for it too */
static void note_probe_conflict(ipv4_address_t sender_address, ipv4_address_t target_address) {
    bool claimed = sender_address == probe.address;
    bool also_probed = sender_address == IPV4_ADDRESS_NONE && target_address == probe.address;

    if (probe.address != IPV4_ADDRESS_NONE && (claimed || also_probed)) {
        probe.owner_found = true;
    }
}

bool ipv4_arp_probe_found_owner(void) {
    return probe.owner_found;
}

void ipv4_arp_probe_end(void) {
    probe.address = IPV4_ADDRESS_NONE;
    probe.owner_found = false;
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

static bool send_packet(uint16_t operation, const uint8_t *destination, const uint8_t *target_mac,
                        ipv4_address_t target_address) {
    uint8_t *packet = ipv4_ethernet_payload();

    ipv4_write_u16(packet + ARP_HARDWARE_TYPE_OFFSET, ARP_HARDWARE_ETHERNET);
    ipv4_write_u16(packet + ARP_PROTOCOL_TYPE_OFFSET, ETHERNET_TYPE_IPV4);
    packet[ARP_HARDWARE_LENGTH_OFFSET] = IPV4_MAC_ADDRESS_BYTES;
    packet[ARP_PROTOCOL_LENGTH_OFFSET] = ARP_PROTOCOL_ADDRESS_BYTES;
    ipv4_write_u16(packet + ARP_OPERATION_OFFSET, operation);

    memcpy(packet + ARP_SENDER_MAC_OFFSET, ipv4_stack.link.mac_address, IPV4_MAC_ADDRESS_BYTES);
    ipv4_write_u32(packet + ARP_SENDER_ADDRESS_OFFSET, ipv4_stack.address);
    memcpy(packet + ARP_TARGET_MAC_OFFSET, target_mac, IPV4_MAC_ADDRESS_BYTES);
    ipv4_write_u32(packet + ARP_TARGET_ADDRESS_OFFSET, target_address);

    return ipv4_ethernet_send(destination, ETHERNET_TYPE_ARP, ARP_PACKET_BYTES);
}

/* True if a request for this address may go out now, with the pending
 * entry that holds off the next one in place */
static bool begin_request(ipv4_address_t address) {
    arp_entry_t *entry;

    if (find_entry(address) != NULL) {
        return false;                   /* asked within the hold time */
    }

    entry = entry_for_request();

    if (entry == NULL) {
        return false;                   /* nowhere to record it: not sent */
    }

    store_entry(entry, ENTRY_PENDING, address, unknown_mac);
    return true;
}

void ipv4_arp_request(ipv4_address_t address) {
    if (!begin_request(address)) {
        ipv4_stack.counters.arp_requests_suppressed++;
        return;
    }

    if (send_packet(ARP_OPERATION_REQUEST, ipv4_ethernet_broadcast, unknown_mac, address)) {
        ipv4_stack.counters.arp_requests_sent++;
    }
}

/* The sender address is the stack's, which is none while probing */
void ipv4_arp_probe(ipv4_address_t address) {
    probe.address = address;
    probe.owner_found = false;

    if (send_packet(ARP_OPERATION_REQUEST, ipv4_ethernet_broadcast, unknown_mac, address)) {
        ipv4_stack.counters.arp_requests_sent++;
    }
}

void ipv4_arp_announce(void) {
    if (send_packet(ARP_OPERATION_REQUEST, ipv4_ethernet_broadcast, unknown_mac, ipv4_stack.address)) {
        ipv4_stack.counters.arp_requests_sent++;
    }
}

/* Sent to the owner's own address when known (RFC 1122 2.3.2.1's unicast
 * poll), so no other station is disturbed */
void ipv4_arp_keepalive(ipv4_address_t target) {
    uint8_t known_mac[IPV4_MAC_ADDRESS_BYTES];
    const uint8_t *destination = ipv4_ethernet_broadcast;

    if (ipv4_arp_lookup(target, known_mac)) {
        destination = known_mac;
    }

    if (send_packet(ARP_OPERATION_REQUEST, destination, unknown_mac, target)) {
        ipv4_stack.counters.link_keepalives_sent++;
    }
}

static void send_reply(const uint8_t *asker_mac, ipv4_address_t asker_address) {
    if (send_packet(ARP_OPERATION_REPLY, asker_mac, asker_mac, asker_address)) {
        ipv4_stack.counters.arp_replies_sent++;
    }
}

/* ------------------------------------------------------------------------- */
/* Receiving                                                                 */
/* ------------------------------------------------------------------------- */

static bool packet_is_ipv4_over_ethernet(const uint8_t *packet, uint16_t len) {
    return len >= ARP_PACKET_BYTES
           && ipv4_read_u16(packet + ARP_HARDWARE_TYPE_OFFSET) == ARP_HARDWARE_ETHERNET
           && ipv4_read_u16(packet + ARP_PROTOCOL_TYPE_OFFSET) == ETHERNET_TYPE_IPV4
           && packet[ARP_HARDWARE_LENGTH_OFFSET] == IPV4_MAC_ADDRESS_BYTES
           && packet[ARP_PROTOCOL_LENGTH_OFFSET] == ARP_PROTOCOL_ADDRESS_BYTES;
}

static bool sender_is_this_station(const uint8_t *sender_mac) {
    return memcmp(sender_mac, ipv4_stack.link.mac_address, IPV4_MAC_ADDRESS_BYTES) == 0;
}

/* An address a station on this link can have: in the subnet, and not its
 * broadcast address. Nothing is ever sent to any other by way of ARP. */
static bool is_neighbour_address(ipv4_address_t address) {
    ipv4_address_t host_bits = ~ipv4_stack.netmask;
    bool on_link = ((address ^ ipv4_stack.address) & ipv4_stack.netmask) == 0;
    bool is_broadcast = host_bits > 1 && (address & host_bits) == host_bits;

    return on_link && !is_broadcast;
}

/* RFC 826's merge: refresh a known sender from any packet, learn a new one
 * only from a packet addressed to this host. A sender address of zero is an
 * address probe (RFC 5227) and names nobody. The answer to a request finds
 * its pending entry here and resolves it. With every entry pending or in
 * use, a new sender is not learned; nor is one whose address is not of this
 * link, which would only push a real neighbour out of the table. */
static void learn_sender(ipv4_address_t sender_address, const uint8_t *sender_mac, bool for_this_host) {
    arp_entry_t *entry;

    if (sender_address == IPV4_ADDRESS_NONE) {
        return;
    }

    entry = find_entry(sender_address);

    if (entry == NULL && for_this_host && is_neighbour_address(sender_address)) {
        entry = entry_for_unasked_sender();
    }

    if (entry != NULL) {
        store_entry(entry, ENTRY_RESOLVED, sender_address, sender_mac);
    }
}

void ipv4_arp_input(const uint8_t *packet, uint16_t len) {
    const uint8_t *sender_mac = packet + ARP_SENDER_MAC_OFFSET;
    ipv4_address_t sender_address;
    bool for_this_host;

    if (!packet_is_ipv4_over_ethernet(packet, len)) {
        ipv4_stack.counters.rx_malformed++;
        return;
    }

    if (sender_is_this_station(sender_mac)) {
        return;                         /* our own broadcast, reflected */
    }

    /* A station address is never a group address. Learning one would turn
     * every packet for that neighbour into a broadcast. */
    if ((sender_mac[0] & ETHERNET_MAC_GROUP_BIT) != 0) {
        ipv4_stack.counters.rx_malformed++;
        return;
    }

    sender_address = ipv4_read_u32(packet + ARP_SENDER_ADDRESS_OFFSET);
    note_probe_conflict(sender_address, ipv4_read_u32(packet + ARP_TARGET_ADDRESS_OFFSET));

    /* Counted, not defended: the address is configured and the other
     * station is the one to fix */
    if (ipv4_stack.address != IPV4_ADDRESS_NONE && sender_address == ipv4_stack.address) {
        ipv4_stack.counters.arp_conflicts++;
        return;
    }

    for_this_host = ipv4_stack.address != IPV4_ADDRESS_NONE
                    && ipv4_read_u32(packet + ARP_TARGET_ADDRESS_OFFSET) == ipv4_stack.address;

    learn_sender(sender_address, sender_mac, for_this_host);

    if (for_this_host && ipv4_read_u16(packet + ARP_OPERATION_OFFSET) == ARP_OPERATION_REQUEST) {
        send_reply(sender_mac, sender_address);
    }
}
