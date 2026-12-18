/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Internal: the DNS message format (RFC 1035 section 4), as much as the
 * resolver and the mDNS responder share. Every offset read from a message
 * is checked against its length.
 */

#ifndef PICO_IPV4_DNS_MESSAGE_H
#define PICO_IPV4_DNS_MESSAGE_H

#include <stdbool.h>
#include <stdint.h>

#define DNS_HEADER_BYTES                12
#define DNS_ID_OFFSET                   0
#define DNS_FLAGS_OFFSET                2
#define DNS_QUESTIONS_OFFSET            4
#define DNS_ANSWERS_OFFSET              6
#define DNS_AUTHORITIES_OFFSET          8
#define DNS_ADDITIONALS_OFFSET          10

#define DNS_FLAG_RESPONSE               0x8000
#define DNS_FLAG_OPCODE_MASK            0x7800  /* zero: a standard query */
#define DNS_FLAG_AUTHORITATIVE          0x0400
#define DNS_FLAG_TRUNCATED              0x0200
#define DNS_FLAG_RECURSION_DESIRED      0x0100
#define DNS_FLAG_RCODE_MASK             0x000F

#define DNS_RCODE_NAME_ERROR            3

#define DNS_TYPE_A                      1
#define DNS_TYPE_NSEC                   47
#define DNS_TYPE_ANY                    255

#define DNS_CLASS_IN                    1
#define DNS_CLASS_ANY                   255

#define DNS_QUESTION_FIXED_BYTES        4       /* type, class */
#define DNS_RECORD_FIXED_BYTES          10      /* type, class, TTL, data length */
#define DNS_A_DATA_BYTES                4

#define DNS_MAX_LABEL_BYTES             63

/* A question, or a resource record with its data */
typedef struct {
    uint16_t name_at;
    uint16_t type;
    uint16_t record_class;
    uint32_t ttl;                       /* records only */
    const uint8_t *data;                /* records only */
    uint16_t data_len;
    uint16_t next;                      /* the offset of what follows */
} dns_entry_t;

/* "www.example.com", with or without a final dot, to length-prefixed
 * labels and the root. The length written, or zero if the name is
 * malformed or does not fit. */
uint16_t ipv4_dns_encode_name(const char *name, uint8_t *encoded, uint16_t capacity);

/* The offset after the name at this offset, which may end in a compression
 * pointer. Zero if malformed. */
uint16_t ipv4_dns_skip_name(const uint8_t *message, uint16_t len, uint16_t at);

/* Whether the name at this offset, followed through any compression, is
 * the encoded name. Letters match in either case. */
bool ipv4_dns_name_is(const uint8_t *message, uint16_t len, uint16_t at, const uint8_t *encoded);

/* False if malformed */
bool ipv4_dns_read_question(const uint8_t *message, uint16_t len, uint16_t at, dns_entry_t *question);
bool ipv4_dns_read_record(const uint8_t *message, uint16_t len, uint16_t at, dns_entry_t *record);

#endif /* PICO_IPV4_DNS_MESSAGE_H */
