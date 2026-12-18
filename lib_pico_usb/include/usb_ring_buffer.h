/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Lock-free single-producer / single-consumer byte ring buffer.
 *
 * One side writes, the other side reads, and they may be on different cores
 * or one of them may be an interrupt handler. No locks are taken; the
 * producer only ever modifies the write index and the consumer only ever
 * modifies the read index. Capacity must be a power of two.
 */

#ifndef PICO_USB_RING_BUFFER_H
#define PICO_USB_RING_BUFFER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *data;
    uint32_t mask;                      /* capacity - 1 */
    volatile uint32_t write_index;      /* owned by the producer */
    volatile uint32_t read_index;       /* owned by the consumer */
} usb_ring_buffer_t;

/* Declare storage and a ring buffer for it with one macro */
#define USB_RING_BUFFER_STORAGE(name, size) \
    uint8_t name##_storage[size]; \
    usb_ring_buffer_t name

/* Initialise over caller-provided storage. capacity should be a power of
 * two; any other size is rounded down to one. */
void usb_ring_buffer_init(usb_ring_buffer_t *ring, uint8_t *storage, uint32_t capacity);

/* Discard all content (call from the consumer side, or with both sides idle) */
void usb_ring_buffer_clear(usb_ring_buffer_t *ring);

uint32_t usb_ring_buffer_capacity(const usb_ring_buffer_t *ring);
uint32_t usb_ring_buffer_count(const usb_ring_buffer_t *ring);
uint32_t usb_ring_buffer_free(const usb_ring_buffer_t *ring);

static inline bool usb_ring_buffer_is_empty(const usb_ring_buffer_t *ring) {
    return ring->write_index == ring->read_index;
}

static inline bool usb_ring_buffer_is_full(const usb_ring_buffer_t *ring) {
    return usb_ring_buffer_free(ring) == 0;
}

/* Producer side. Returns the number of bytes actually written. */
uint32_t usb_ring_buffer_write(usb_ring_buffer_t *ring, const uint8_t *src, uint32_t len);
bool usb_ring_buffer_write_byte(usb_ring_buffer_t *ring, uint8_t byte);

/* Consumer side. Returns the number of bytes actually read. */
uint32_t usb_ring_buffer_read(usb_ring_buffer_t *ring, uint8_t *dst, uint32_t len);
bool usb_ring_buffer_read_byte(usb_ring_buffer_t *ring, uint8_t *byte);

/* Consumer side: copy without consuming */
uint32_t usb_ring_buffer_peek(const usb_ring_buffer_t *ring, uint8_t *dst, uint32_t len);

/* Consumer side: drop bytes already inspected with peek */
void usb_ring_buffer_skip(usb_ring_buffer_t *ring, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_RING_BUFFER_H */
