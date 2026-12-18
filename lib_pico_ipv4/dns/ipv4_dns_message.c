/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * DNS names, questions and resource records (RFC 1035 sections 3 and 4).
 */

#include <string.h>

#include "ipv4_dns_message.h"
#include "ipv4_internal.h"

#define LABEL_POINTER_BITS              0xC0    /* both set: a compression pointer */
#define LABEL_POINTER_BYTES             2
#define POINTER_OFFSET_MASK             0x3FFF

/* More pointers than any honest name follows; a loop of them ends here */
#define MAX_POINTERS_FOLLOWED           16

/* ------------------------------------------------------------------------- */
/* Encoding                                                                  */
/* ------------------------------------------------------------------------- */

static uint16_t label_length(const char *label) {
    uint16_t len = 0;

    while (label[len] != '\0' && label[len] != '.') {
        len++;
    }

    return len;
}

uint16_t ipv4_dns_encode_name(const char *name, uint8_t *encoded, uint16_t capacity) {
    uint16_t at = 0;

    if (name == NULL || *name == '\0') {
        return 0;
    }

    while (*name != '\0') {
        uint16_t len = label_length(name);

        /* Room for this label, its length octet and the root */
        if (len == 0 || len > DNS_MAX_LABEL_BYTES || at + 1u + len + 1u > capacity) {
            return 0;
        }

        encoded[at] = (uint8_t) len;
        memcpy(encoded + at + 1, name, len);
        at = (uint16_t) (at + 1 + len);
        name += len;

        if (*name == '.') {
            name++;
        }
    }

    encoded[at] = 0;
    return (uint16_t) (at + 1);
}

/* ------------------------------------------------------------------------- */
/* Reading names                                                             */
/* ------------------------------------------------------------------------- */

static bool is_pointer(uint8_t octet) {
    return (octet & LABEL_POINTER_BITS) == LABEL_POINTER_BITS;
}

/* at is widened so that no length of message can make it wrap */
uint16_t ipv4_dns_skip_name(const uint8_t *message, uint16_t len, uint16_t start) {
    uint32_t at = start;

    while (at < len) {
        uint8_t octet = message[at];

        if (is_pointer(octet)) {
            return at + LABEL_POINTER_BYTES <= len ? (uint16_t) (at + LABEL_POINTER_BYTES) : 0;
        }

        if (octet > DNS_MAX_LABEL_BYTES) {
            return 0;
        }

        if (octet == 0) {
            return (uint16_t) (at + 1);
        }

        at += 1u + octet;
    }

    return 0;
}

static uint8_t lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t) (c + ('a' - 'A')) : c;
}

static bool labels_match(const uint8_t *a, const uint8_t *b, uint8_t len) {
    for (uint8_t i = 0; i < len; i++) {
        if (lower(a[i]) != lower(b[i])) {
            return false;
        }
    }

    return true;
}

bool ipv4_dns_name_is(const uint8_t *message, uint16_t len, uint16_t at, const uint8_t *encoded) {
    uint8_t pointers = 0;

    while (at < len) {
        uint8_t octet = message[at];

        if (is_pointer(octet)) {
            if (at + LABEL_POINTER_BYTES > len || ++pointers > MAX_POINTERS_FOLLOWED) {
                return false;
            }

            at = ipv4_read_u16(message + at) & POINTER_OFFSET_MASK;
            continue;
        }

        if (octet != *encoded || octet > DNS_MAX_LABEL_BYTES || at + 1 + octet > len) {
            return false;
        }

        if (octet == 0) {
            return true;
        }

        if (!labels_match(message + at + 1, encoded + 1, octet)) {
            return false;
        }

        at = (uint16_t) (at + 1 + octet);
        encoded += 1 + octet;
    }

    return false;
}

/* ------------------------------------------------------------------------- */
/* Questions and records                                                     */
/* ------------------------------------------------------------------------- */

bool ipv4_dns_read_question(const uint8_t *message, uint16_t len, uint16_t at, dns_entry_t *question) {
    uint16_t fixed = ipv4_dns_skip_name(message, len, at);

    if (fixed == 0 || fixed + DNS_QUESTION_FIXED_BYTES > len) {
        return false;
    }

    question->name_at = at;
    question->type = ipv4_read_u16(message + fixed);
    question->record_class = ipv4_read_u16(message + fixed + 2);
    question->ttl = 0;
    question->data = NULL;
    question->data_len = 0;
    question->next = (uint16_t) (fixed + DNS_QUESTION_FIXED_BYTES);

    return true;
}

bool ipv4_dns_read_record(const uint8_t *message, uint16_t len, uint16_t at, dns_entry_t *record) {
    uint16_t fixed = ipv4_dns_skip_name(message, len, at);
    uint16_t data_len;

    if (fixed == 0 || fixed + DNS_RECORD_FIXED_BYTES > len) {
        return false;
    }

    data_len = ipv4_read_u16(message + fixed + 8);

    if (fixed + DNS_RECORD_FIXED_BYTES + data_len > len) {
        return false;
    }

    record->name_at = at;
    record->type = ipv4_read_u16(message + fixed);
    record->record_class = ipv4_read_u16(message + fixed + 2);
    record->ttl = ipv4_read_u32(message + fixed + 4);
    record->data = message + fixed + DNS_RECORD_FIXED_BYTES;
    record->data_len = data_len;
    record->next = (uint16_t) (fixed + DNS_RECORD_FIXED_BYTES + data_len);

    return true;
}
