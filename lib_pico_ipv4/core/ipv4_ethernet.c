/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Ethernet II framing: the dispatch point for received frames and the
 * header on sent ones.
 */

#include <string.h>

#include "ipv4_internal.h"

#define ETHERNET_DESTINATION_OFFSET     0
#define ETHERNET_SOURCE_OFFSET          6
#define ETHERNET_TYPE_OFFSET            12

/* Header and 46 octets of data: shorter frames are padded (RFC 894) */
#define ETHERNET_MINIMUM_FRAME_BYTES    60

const uint8_t ipv4_ethernet_broadcast[IPV4_MAC_ADDRESS_BYTES] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static bool claimed_by_application(const uint8_t *frame, uint16_t len) {
    return ipv4_stack.claim_frame != NULL && ipv4_stack.claim_frame(frame, len, ipv4_stack.callback_context);
}

/* A host that bridges the link forwards other stations' traffic too */
static bool destination_is_group(const uint8_t *destination) {
    return (destination[0] & ETHERNET_MAC_GROUP_BIT) != 0;
}

static bool destination_is_this_station(const uint8_t *destination) {
    return destination_is_group(destination)
           || memcmp(destination, ipv4_stack.link.mac_address, IPV4_MAC_ADDRESS_BYTES) == 0;
}

/* The application sees every frame with a whole header first, whatever is
 * in it: not everything on an Ethernet link is IP */
void ipv4_ethernet_input(const uint8_t *frame, uint16_t len) {
    const uint8_t *payload = frame + ETHERNET_HEADER_BYTES;
    uint16_t payload_len;

    if (len < ETHERNET_HEADER_BYTES) {
        ipv4_stack.counters.rx_malformed++;
        return;
    }

    if (claimed_by_application(frame, len)) {
        ipv4_stack.counters.rx_claimed++;
        return;
    }

    if (!destination_is_this_station(frame + ETHERNET_DESTINATION_OFFSET)) {
        ipv4_stack.counters.rx_other_station++;
        return;
    }

    payload_len = (uint16_t) (len - ETHERNET_HEADER_BYTES);

    switch (ipv4_read_u16(frame + ETHERNET_TYPE_OFFSET)) {
        case ETHERNET_TYPE_IPV4:
            ipv4_ip_input(frame + ETHERNET_SOURCE_OFFSET, destination_is_group(frame + ETHERNET_DESTINATION_OFFSET),
                          payload, payload_len);
            break;

        case ETHERNET_TYPE_ARP:
            ipv4_arp_input(payload, payload_len);
            break;

        default:
            ipv4_stack.counters.rx_unknown_type++;
            break;
    }
}

uint8_t *ipv4_ethernet_payload(void) {
    return ipv4_stack.tx_frame + ETHERNET_HEADER_BYTES;
}

/* The host may bridge the link to a real Ethernet, where a short frame is
 * not valid. The padding is zero, so nothing of an earlier frame leaks. */
static uint16_t pad_to_minimum(uint8_t *frame, uint16_t frame_len) {
    if (frame_len >= ETHERNET_MINIMUM_FRAME_BYTES) {
        return frame_len;
    }

    memset(frame + frame_len, 0, (size_t) (ETHERNET_MINIMUM_FRAME_BYTES - frame_len));
    return ETHERNET_MINIMUM_FRAME_BYTES;
}

/* The watch's keepalive is how a silent far end is found to be back */
static bool link_carries_this_frame(void) {
    if (ipv4_stack.link_up) {
        return true;
    }

    return ipv4_stack.sending_keepalive && ipv4_stack.driver_link_up && !ipv4_stack.transmit_stalled;
}

bool ipv4_ethernet_send(const uint8_t *destination, uint16_t type, uint16_t payload_len) {
    uint8_t *frame = ipv4_stack.tx_frame;
    uint16_t frame_len = pad_to_minimum(frame, (uint16_t) (ETHERNET_HEADER_BYTES + payload_len));

    memcpy(frame + ETHERNET_DESTINATION_OFFSET, destination, IPV4_MAC_ADDRESS_BYTES);
    memcpy(frame + ETHERNET_SOURCE_OFFSET, ipv4_stack.link.mac_address, IPV4_MAC_ADDRESS_BYTES);
    ipv4_write_u16(frame + ETHERNET_TYPE_OFFSET, type);

    if (!link_carries_this_frame()) {
        ipv4_stack.counters.tx_refused++;
        return false;
    }

    if (!ipv4_stack.link.write_frame(ipv4_stack.link.driver, frame, frame_len)) {
        ipv4_stack.counters.tx_refused++;
        ipv4_stack.link_refused = true;
        return false;
    }

    ipv4_stack.counters.tx_frames++;
    return true;
}
