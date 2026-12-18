/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * UDP (RFC 768; RFC 1122 section 4.1): a table of bound ports, the
 * pseudo-header checksum both ways, and port unreachable for the rest.
 */

#include <string.h>

#include "ipv4_udp.h"

#include "ipv4_internal.h"
#include "ipv4_random.h"

#define UDP_SOURCE_PORT_OFFSET          0
#define UDP_DESTINATION_PORT_OFFSET     2
#define UDP_LENGTH_OFFSET               4
#define UDP_CHECKSUM_OFFSET             6

#define UDP_CHECKSUM_NONE               0       /* the sender computed none */
#define UDP_CHECKSUM_ZERO_SENT_AS       0xFFFF  /* a computed zero, on the wire */

#define UDP_EPHEMERAL_FIRST              49152u
#define UDP_EPHEMERAL_COUNT             16384u
#define UDP_EPHEMERAL_ATTEMPTS          4       /* the random port, then its neighbours */

typedef struct {
    uint16_t port;                      /* 0: free */
    ipv4_udp_handler_t handler;
    void *context;
} udp_binding_t;

static udp_binding_t bindings[PICO_IPV4_UDP_PORTS];

/* ------------------------------------------------------------------------- */
/* Bound ports                                                               */
/* ------------------------------------------------------------------------- */

/* find_binding(0) is a free entry */
static udp_binding_t *find_binding(uint16_t port) {
    for (uint8_t i = 0; i < PICO_IPV4_UDP_PORTS; i++) {
        if (bindings[i].port == port) {
            return &bindings[i];
        }
    }

    return NULL;
}

bool ipv4_udp_bind(uint16_t port, ipv4_udp_handler_t handler, void *context) {
    udp_binding_t *binding = find_binding(0);

    if (port == 0 || handler == NULL || binding == NULL || find_binding(port) != NULL) {
        return false;
    }

    *binding = (udp_binding_t) { .port = port, .handler = handler, .context = context };
    return true;
}

void ipv4_udp_unbind(uint16_t port) {
    udp_binding_t *binding = port != 0 ? find_binding(port) : NULL;

    if (binding != NULL) {
        binding->port = 0;
    }
}

/* ------------------------------------------------------------------------- */
/* Checksum                                                                  */
/* ------------------------------------------------------------------------- */

static uint16_t udp_checksum(ipv4_address_t source, ipv4_address_t destination, const uint8_t *udp, uint16_t len) {
    return ipv4_transport_checksum(source, destination, IPV4_PROTOCOL_UDP, udp, len);
}

static bool checksum_is_good(const ipv4_packet_t *packet, uint16_t len) {
    if (ipv4_read_u16(packet->payload + UDP_CHECKSUM_OFFSET) == UDP_CHECKSUM_NONE) {
        return true;
    }

    return udp_checksum(packet->source, packet->destination, packet->payload, len) == 0;
}

/* ------------------------------------------------------------------------- */
/* Receiving                                                                 */
/* ------------------------------------------------------------------------- */

/* The UDP length may be less than the IP payload, never more. False, with
 * the reason counted, for a datagram that goes no further. */
static bool validate(const ipv4_packet_t *packet, uint16_t *len) {
    if (packet->payload_len < IPV4_UDP_HEADER_BYTES) {
        ipv4_stack.counters.rx_malformed++;
        return false;
    }

    *len = ipv4_read_u16(packet->payload + UDP_LENGTH_OFFSET);

    if (*len < IPV4_UDP_HEADER_BYTES || *len > packet->payload_len) {
        ipv4_stack.counters.rx_malformed++;
        return false;
    }

    if (!checksum_is_good(packet, *len)) {
        ipv4_stack.counters.rx_bad_checksum++;
        return false;
    }

    return true;
}

static void deliver(const udp_binding_t *binding, const ipv4_packet_t *packet, uint16_t len) {
    const uint8_t *udp = packet->payload;
    ipv4_udp_datagram_t datagram = {
        .source = packet->source,
        .source_port = ipv4_read_u16(udp + UDP_SOURCE_PORT_OFFSET),
        .destination = packet->destination,
        .destination_port = binding->port,
        .broadcast = packet->broadcast,
        .data = udp + IPV4_UDP_HEADER_BYTES,
        .len = (uint16_t) (len - IPV4_UDP_HEADER_BYTES),
    };

    ipv4_stack.counters.udp_delivered++;
    binding->handler(&datagram, binding->context);
}

static void udp_input(const ipv4_packet_t *packet, void *context) {
    const udp_binding_t *binding;
    uint16_t port;
    uint16_t len;

    (void) context;

    if (!validate(packet, &len)) {
        return;
    }

    port = ipv4_read_u16(packet->payload + UDP_DESTINATION_PORT_OFFSET);
    binding = port != 0 ? find_binding(port) : NULL;

    if (binding == NULL) {
        ipv4_stack.counters.udp_no_port++;
        ipv4_icmp_send_unreachable(packet, IPV4_ICMP_PORT_UNREACHABLE);
        return;
    }

    deliver(binding, packet, len);
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

uint8_t *ipv4_udp_payload(void) {
    return ipv4_output_payload() + IPV4_UDP_HEADER_BYTES;
}

/* Always sent with a checksum (RFC 1122 section 4.1.3.4) */
static void write_checksum(uint8_t *udp, ipv4_address_t destination, uint16_t len) {
    uint16_t checksum;

    ipv4_write_u16(udp + UDP_CHECKSUM_OFFSET, 0);
    checksum = udp_checksum(ipv4_stack.address, destination, udp, len);
    ipv4_write_u16(udp + UDP_CHECKSUM_OFFSET, checksum == 0 ? UDP_CHECKSUM_ZERO_SENT_AS : checksum);
}

bool ipv4_udp_send_with_ttl(uint16_t source_port, ipv4_address_t destination, uint16_t destination_port,
                            uint16_t len, uint8_t ttl) {
    uint8_t *udp = ipv4_output_payload();
    uint16_t udp_len = (uint16_t) (IPV4_UDP_HEADER_BYTES + len);

    if (len > IPV4_UDP_MAX_PAYLOAD) {
        return false;
    }

    ipv4_write_u16(udp + UDP_SOURCE_PORT_OFFSET, source_port);
    ipv4_write_u16(udp + UDP_DESTINATION_PORT_OFFSET, destination_port);
    ipv4_write_u16(udp + UDP_LENGTH_OFFSET, udp_len);
    write_checksum(udp, destination, udp_len);

    if (!ipv4_ip_send(destination, IPV4_PROTOCOL_UDP, udp_len, ttl, false)) {
        return false;
    }

    ipv4_stack.counters.udp_sent++;
    return true;
}

bool ipv4_udp_send(uint16_t source_port, ipv4_address_t destination, uint16_t destination_port, uint16_t len) {
    return ipv4_udp_send_with_ttl(source_port, destination, destination_port, len, 0);
}

/* The dynamic ports (RFC 6335): 49152 to 65535 */
uint16_t ipv4_udp_bind_ephemeral(ipv4_udp_handler_t handler, void *context) {
    for (uint8_t attempt = 0; attempt < UDP_EPHEMERAL_ATTEMPTS; attempt++) {
        uint16_t port = (uint16_t) (UDP_EPHEMERAL_FIRST + ipv4_random() % UDP_EPHEMERAL_COUNT + attempt);

        if (port >= UDP_EPHEMERAL_FIRST && ipv4_udp_bind(port, handler, context)) {
            return port;
        }
    }

    return 0;
}

void ipv4_udp_init(void) {
    memset(bindings, 0, sizeof(bindings));
    (void) ipv4_register_protocol(IPV4_PROTOCOL_UDP, udp_input, NULL);
}
