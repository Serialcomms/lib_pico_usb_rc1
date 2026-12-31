/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <string.h>

#include "usb_ring_buffer.h"
#include "usb_platform.h"

/* The indices increase without bound and are masked on use, so the buffer
 * can hold capacity bytes (not capacity - 1) and empty / full are
 * distinguished by the difference between the two indices. */

/* Largest power of two not above value (value > 0) */
static uint32_t round_down_to_power_of_two(uint32_t value) {
    uint32_t power = 1;

    while (power <= value / 2) {
        power *= 2;
    }

    return power;
}

/* The masking below needs a power-of-two capacity; any other size is
 * rounded down rather than silently corrupting data. A mask cannot stand
 * for no storage at all: the smallest buffer it describes holds one byte. */
void usb_ring_buffer_init(usb_ring_buffer_t *ring, uint8_t *storage, uint32_t capacity) {
    if (storage == NULL || capacity == 0) {
        panic("lib_pico_usb: a ring buffer needs storage of at least one byte");
    }

    ring->data = storage;
    ring->mask = round_down_to_power_of_two(capacity) - 1;
    ring->write_index = 0;
    ring->read_index = 0;
}

void usb_ring_buffer_clear(usb_ring_buffer_t *ring) {
    ring->read_index = ring->write_index;
}

uint32_t usb_ring_buffer_capacity(const usb_ring_buffer_t *ring) {
    return ring->mask + 1;
}

uint32_t usb_ring_buffer_count(const usb_ring_buffer_t *ring) {
    return ring->write_index - ring->read_index;
}

uint32_t usb_ring_buffer_free(const usb_ring_buffer_t *ring) {
    return usb_ring_buffer_capacity(ring) - usb_ring_buffer_count(ring);
}

/* Copy len bytes into the ring starting at index, wrapping once if needed */
static void copy_in(usb_ring_buffer_t *ring, uint32_t index, const uint8_t *src, uint32_t len) {
    uint32_t offset = index & ring->mask;
    uint32_t first_part = usb_ring_buffer_capacity(ring) - offset;

    if (first_part > len) {
        first_part = len;
    }

    memcpy(ring->data + offset, src, first_part);
    memcpy(ring->data, src + first_part, len - first_part);
}

/* Copy len bytes out of the ring starting at index, wrapping once if needed */
static void copy_out(const usb_ring_buffer_t *ring, uint32_t index, uint8_t *dst, uint32_t len) {
    uint32_t offset = index & ring->mask;
    uint32_t first_part = usb_ring_buffer_capacity(ring) - offset;

    if (first_part > len) {
        first_part = len;
    }

    memcpy(dst, ring->data + offset, first_part);
    memcpy(dst + first_part, ring->data, len - first_part);
}

uint32_t usb_ring_buffer_write(usb_ring_buffer_t *ring, const uint8_t *src, uint32_t len) {
    uint32_t space = usb_ring_buffer_free(ring);

    if (len > space) {
        len = space;
    }

    if (len == 0) {
        return 0;
    }

    copy_in(ring, ring->write_index, src, len);

    /* Data must be visible before the consumer sees the new index */
    usb_memory_barrier();
    ring->write_index += len;

    return len;
}

bool usb_ring_buffer_write_byte(usb_ring_buffer_t *ring, uint8_t byte) {
    return usb_ring_buffer_write(ring, &byte, 1) == 1;
}

uint32_t usb_ring_buffer_read(usb_ring_buffer_t *ring, uint8_t *dst, uint32_t len) {
    len = usb_ring_buffer_peek(ring, dst, len);
    usb_ring_buffer_skip(ring, len);

    return len;
}

bool usb_ring_buffer_read_byte(usb_ring_buffer_t *ring, uint8_t *byte) {
    return usb_ring_buffer_read(ring, byte, 1) == 1;
}

uint32_t usb_ring_buffer_peek(const usb_ring_buffer_t *ring, uint8_t *dst, uint32_t len) {
    uint32_t available = usb_ring_buffer_count(ring);

    if (len > available) {
        len = available;
    }

    if (len == 0) {
        return 0;
    }

    /* The producer's data must be visible before we copy it */
    usb_memory_barrier();
    copy_out(ring, ring->read_index, dst, len);

    return len;
}

void usb_ring_buffer_skip(usb_ring_buffer_t *ring, uint32_t len) {
    uint32_t available = usb_ring_buffer_count(ring);

    if (len > available) {
        len = available;
    }

    /* Finish reading before the producer may overwrite the space */
    usb_memory_barrier();
    ring->read_index += len;
}
