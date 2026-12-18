/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ICMP (RFC 792): echo reply and destination unreachable. Nothing else is
 * generated, and received errors are not yet passed up.
 */

#include <string.h>

#include "ipv4_internal.h"
#include "ipv4_platform.h"

#define ICMP_HEADER_BYTES               8

#define ICMP_TYPE_OFFSET                0
#define ICMP_CODE_OFFSET                1
#define ICMP_CHECKSUM_OFFSET            2
#define ICMP_REST_OFFSET                4       /* identifier and sequence, or unused */

#define ICMP_TYPE_ECHO_REPLY            0
#define ICMP_TYPE_UNREACHABLE           3
#define ICMP_TYPE_ECHO_REQUEST          8

/* An error quotes the offending header and this much of what followed
 * (RFC 792): enough for the sender to find the port numbers */
#define ICMP_QUOTED_PAYLOAD_BYTES       8

#define ICMP_CLASS_E_PREFIX             0xF0000000u
#define ICMP_CLASS_E_MASK               0xF0000000u

static void write_checksum(uint8_t *message, uint16_t len) {
    ipv4_write_u16(message + ICMP_CHECKSUM_OFFSET, 0);
    ipv4_write_u16(message + ICMP_CHECKSUM_OFFSET, ipv4_checksum(message, len));
}

static void notify_echo_answered(ipv4_address_t source) {
    if (ipv4_stack.echo_answered != NULL) {
        ipv4_stack.echo_answered(source, ipv4_stack.callback_context);
    }
}

/* The reply is the request with the type changed: same identifier,
 * sequence and data */
static void answer_echo(const ipv4_packet_t *packet) {
    uint8_t *reply = ipv4_output_payload();

    memcpy(reply, packet->payload, packet->payload_len);
    reply[ICMP_TYPE_OFFSET] = ICMP_TYPE_ECHO_REPLY;
    write_checksum(reply, packet->payload_len);

    if (ipv4_output_send(packet->source, IPV4_PROTOCOL_ICMP, packet->payload_len)) {
        ipv4_stack.counters.echo_replies_sent++;
        notify_echo_answered(packet->source);
    }
}

/* Broadcast pings go unanswered, as on most hosts: answering makes the
 * device an amplifier on a bridged network */
static bool may_answer(const ipv4_packet_t *packet) {
    return !packet->broadcast && packet->source != IPV4_ADDRESS_NONE && ipv4_stack.address != IPV4_ADDRESS_NONE;
}

/* ------------------------------------------------------------------------- */
/* Errors received                                                           */
/* ------------------------------------------------------------------------- */

#define ICMP_NEXT_HOP_MTU_OFFSET        6       /* code 4, RFC 1191 */

#define QUOTED_VERSION_LENGTH_OFFSET    0
#define QUOTED_PROTOCOL_OFFSET          9
#define QUOTED_SOURCE_OFFSET            12
#define QUOTED_DESTINATION_OFFSET       16
#define QUOTED_TRANSPORT_MINIMUM_BYTES  8

static const ipv4_icmp_error_listener_t *find_error_listener(uint8_t protocol) {
    const ipv4_icmp_error_listener_t *listener = ipv4_stack.icmp_error_listeners;

    while (listener != NULL && listener->protocol != protocol) {
        listener = listener->next;
    }

    return listener;
}

void ipv4_icmp_add_error_listener(ipv4_icmp_error_listener_t *listener) {
    if (find_error_listener(listener->protocol) != NULL) {
        return;                         /* one for each protocol */
    }

    listener->next = ipv4_stack.icmp_error_listeners;
    ipv4_stack.icmp_error_listeners = listener;
}

/* The header length of the packet an error quotes, or 0 if what is quoted
 * is not a whole IPv4 header from this host with 8 bytes after it */
static uint16_t quoted_header_length(const uint8_t *quoted, uint16_t quoted_len) {
    uint16_t header_len;

    if (quoted_len < IPV4_HEADER_BYTES || (quoted[QUOTED_VERSION_LENGTH_OFFSET] >> 4) != 4) {
        return 0;
    }

    header_len = (uint16_t) ((quoted[QUOTED_VERSION_LENGTH_OFFSET] & 0x0F) * 4);

    if (header_len < IPV4_HEADER_BYTES || quoted_len < header_len + QUOTED_TRANSPORT_MINIMUM_BYTES) {
        return 0;
    }

    return ipv4_read_u32(quoted + QUOTED_SOURCE_OFFSET) == ipv4_stack.address ? header_len : 0;
}

/* RFC 1122 section 3.2.2.1: reported to the transport layer */
static void unreachable_input(const uint8_t *message, uint16_t len) {
    const uint8_t *quoted = message + ICMP_HEADER_BYTES;
    uint16_t quoted_len = (uint16_t) (len - ICMP_HEADER_BYTES);
    uint16_t header_len = quoted_header_length(quoted, quoted_len);
    const ipv4_icmp_error_listener_t *listener;

    if (header_len == 0) {
        return;
    }

    listener = find_error_listener(quoted[QUOTED_PROTOCOL_OFFSET]);

    if (listener != NULL) {
        listener->on_unreachable(message[ICMP_CODE_OFFSET], ipv4_read_u16(message + ICMP_NEXT_HOP_MTU_OFFSET),
                              ipv4_read_u32(quoted + QUOTED_DESTINATION_OFFSET), quoted + header_len,
                              (uint16_t) (quoted_len - header_len));
    }
}

static void icmp_input(const ipv4_packet_t *packet, void *context) {
    (void) context;

    if (packet->payload_len < ICMP_HEADER_BYTES) {
        ipv4_stack.counters.rx_malformed++;
        return;
    }

    if (ipv4_checksum(packet->payload, packet->payload_len) != 0) {
        ipv4_stack.counters.rx_bad_checksum++;
        return;
    }

    if (packet->payload[ICMP_TYPE_OFFSET] == ICMP_TYPE_ECHO_REQUEST && may_answer(packet)) {
        answer_echo(packet);
    } else if (packet->payload[ICMP_TYPE_OFFSET] == ICMP_TYPE_UNREACHABLE) {
        unreachable_input(packet->payload, packet->payload_len);
    }
}

static uint16_t quoted_length(const ipv4_packet_t *packet) {
    uint16_t payload = packet->payload_len < ICMP_QUOTED_PAYLOAD_BYTES ? packet->payload_len
                                                                       : ICMP_QUOTED_PAYLOAD_BYTES;

    return (uint16_t) (packet->header_len + payload);
}

/* 240.0.0.0/4, reserved: not an address of any one host. The other
 * sources an error must not go to (RFC 1122 section 3.2.2) never get this
 * far: broadcast, multicast and loopback are dropped on input. */
static bool source_is_class_e(const ipv4_packet_t *packet) {
    return (packet->source & ICMP_CLASS_E_MASK) == ICMP_CLASS_E_PREFIX;
}

/* A token bucket: PICO_IPV4_ICMP_ERROR_BURST errors at once, then one for
 * each PICO_IPV4_ICMP_ERROR_INTERVAL_MS gone by */
static struct {
    uint8_t tokens;
    uint32_t refilled_ms;
} error_budget;

static void refill_error_budget(void) {
    uint32_t earned = (ipv4_now_ms() - error_budget.refilled_ms) / PICO_IPV4_ICMP_ERROR_INTERVAL_MS;

    if (earned == 0) {
        return;
    }

    if (earned >= (uint32_t) (PICO_IPV4_ICMP_ERROR_BURST - error_budget.tokens)) {
        error_budget.tokens = PICO_IPV4_ICMP_ERROR_BURST;
        error_budget.refilled_ms = ipv4_now_ms();
    } else {
        error_budget.tokens = (uint8_t) (error_budget.tokens + earned);
        error_budget.refilled_ms += earned * PICO_IPV4_ICMP_ERROR_INTERVAL_MS;
    }
}

static bool may_send_error(void) {
    refill_error_budget();

    if (error_budget.tokens == 0) {
        ipv4_stack.counters.unreachables_suppressed++;
        return false;
    }

    error_budget.tokens--;
    return true;
}

void ipv4_icmp_send_unreachable(const ipv4_packet_t *packet, uint8_t code) {
    uint8_t *message = ipv4_output_payload();
    uint16_t quoted = quoted_length(packet);
    uint16_t len = (uint16_t) (ICMP_HEADER_BYTES + quoted);

    if (!may_answer(packet) || source_is_class_e(packet) || !may_send_error()) {
        return;
    }

    message[ICMP_TYPE_OFFSET] = ICMP_TYPE_UNREACHABLE;
    message[ICMP_CODE_OFFSET] = code;
    ipv4_write_u32(message + ICMP_REST_OFFSET, 0);
    memcpy(message + ICMP_HEADER_BYTES, packet->header, quoted);    /* the payload follows the header */
    write_checksum(message, len);

    if (ipv4_output_send(packet->source, IPV4_PROTOCOL_ICMP, len)) {
        ipv4_stack.counters.unreachables_sent++;
    }
}

void ipv4_icmp_init(void) {
    error_budget.tokens = PICO_IPV4_ICMP_ERROR_BURST;
    error_budget.refilled_ms = ipv4_now_ms();
    (void) ipv4_register_protocol(IPV4_PROTOCOL_ICMP, icmp_input, NULL);
}
