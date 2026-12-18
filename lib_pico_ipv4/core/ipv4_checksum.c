/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The Internet checksum, RFC 1071: the one's complement of the one's
 * complement sum of the data as big-endian 16-bit words.
 */

#include "ipv4_internal.h"

uint32_t ipv4_checksum_add(uint32_t sum, const uint8_t *data, uint16_t len) {
    uint16_t i;

    for (i = 0; i + 1 < len; i += 2) {
        sum += ipv4_read_u16(data + i);
    }

    /* A trailing odd byte is the high half of a word padded with zero */
    if (i < len) {
        sum += (uint32_t) data[i] << 8;
    }

    return sum;
}

/* 65535 bytes of 0xFFFF words sum to under 2^32, so the carries can all be
 * folded in at the end */
uint16_t ipv4_checksum_finish(uint32_t sum) {
    while ((sum >> 16) != 0) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }

    return (uint16_t) ~sum;
}

#define PSEUDO_HEADER_BYTES             12

uint16_t ipv4_transport_checksum(ipv4_address_t source, ipv4_address_t destination, uint8_t protocol,
                                 const uint8_t *message, uint16_t len) {
    uint8_t pseudo[PSEUDO_HEADER_BYTES];

    ipv4_write_u32(pseudo, source);
    ipv4_write_u32(pseudo + 4, destination);
    pseudo[8] = 0;
    pseudo[9] = protocol;
    ipv4_write_u16(pseudo + 10, len);

    return ipv4_checksum_finish(ipv4_checksum_add(ipv4_checksum_add(0, pseudo, sizeof(pseudo)), message, len));
}

uint16_t ipv4_checksum(const uint8_t *data, uint16_t len) {
    return ipv4_checksum_finish(ipv4_checksum_add(0, data, len));
}
