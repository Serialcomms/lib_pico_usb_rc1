/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "usb_ncm_telnet_ring.h"

#include <string.h>

void telnet_ring_init(telnet_ring_t *ring, uint8_t *data, uint32_t size) {
    ring->data = data;
    ring->size = size;
    telnet_ring_clear(ring);
}

void telnet_ring_clear(telnet_ring_t *ring) {
    ring->head = 0;
    ring->tail = 0;
}

uint32_t telnet_ring_count(const telnet_ring_t *ring) {
    return ring->head - ring->tail;
}

uint32_t telnet_ring_space(const telnet_ring_t *ring) {
    return ring->size - telnet_ring_count(ring);
}

static uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

/* Copy in at the head, which must have room; wraps once at most */
static void copy_in(telnet_ring_t *ring, const uint8_t *data, uint32_t len) {
    uint32_t offset = ring->head & (ring->size - 1);
    uint32_t first = min_u32(len, ring->size - offset);

    memcpy(&ring->data[offset], data, first);
    memcpy(ring->data, data + first, len - first);
    ring->head += len;
}

uint32_t telnet_ring_write(telnet_ring_t *ring, const uint8_t *data, uint32_t len) {
    uint32_t taken = min_u32(len, telnet_ring_space(ring));

    copy_in(ring, data, taken);
    return taken;
}

uint32_t telnet_ring_write_overwrite(telnet_ring_t *ring, const uint8_t *data, uint32_t len) {
    uint32_t discarded = 0;

    if (len > ring->size) {
        discarded = len - ring->size;
        data += discarded;
        len = ring->size;
    }

    if (len > telnet_ring_space(ring)) {
        uint32_t make_room = len - telnet_ring_space(ring);

        telnet_ring_discard(ring, make_room);
        discarded += make_room;
    }

    copy_in(ring, data, len);
    return discarded;
}

uint32_t telnet_ring_peek(const telnet_ring_t *ring, uint8_t *data, uint32_t len) {
    uint32_t count = min_u32(len, telnet_ring_count(ring));
    uint32_t offset = ring->tail & (ring->size - 1);
    uint32_t first = min_u32(count, ring->size - offset);

    memcpy(data, &ring->data[offset], first);
    memcpy(data + first, ring->data, count - first);
    return count;
}

void telnet_ring_discard(telnet_ring_t *ring, uint32_t len) {
    ring->tail += min_u32(len, telnet_ring_count(ring));
}

uint32_t telnet_ring_read(telnet_ring_t *ring, uint8_t *data, uint32_t len) {
    uint32_t count = telnet_ring_peek(ring, data, len);

    telnet_ring_discard(ring, count);
    return count;
}
