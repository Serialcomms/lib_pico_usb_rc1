/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Byte ring for the network console. No locking of its own: the caller
 * holds a lock across every call, because output arrives from either core
 * and from interrupts. Kept apart from the TCP code so the host tests can
 * exercise it without the IP stack.
 */

#ifndef USB_NCM_TELNET_RING_H
#define USB_NCM_TELNET_RING_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t *data;
    uint32_t size;              /* a power of two */
    uint32_t head;              /* free-running write count */
    uint32_t tail;              /* free-running read count */
} telnet_ring_t;

void telnet_ring_init(telnet_ring_t *ring, uint8_t *data, uint32_t size);
void telnet_ring_clear(telnet_ring_t *ring);
uint32_t telnet_ring_count(const telnet_ring_t *ring);
uint32_t telnet_ring_space(const telnet_ring_t *ring);

/* Append what fits; returns how much was taken */
uint32_t telnet_ring_write(telnet_ring_t *ring, const uint8_t *data, uint32_t len);

/* Append all of it, discarding the oldest bytes to make room; returns how
 * many were discarded. Of data longer than the ring, only the end is kept. */
uint32_t telnet_ring_write_overwrite(telnet_ring_t *ring, const uint8_t *data, uint32_t len);

/* Copy up to len bytes from the front without removing them */
uint32_t telnet_ring_peek(const telnet_ring_t *ring, uint8_t *data, uint32_t len);

void telnet_ring_discard(telnet_ring_t *ring, uint32_t len);

/* telnet_ring_peek() then telnet_ring_discard() */
uint32_t telnet_ring_read(telnet_ring_t *ring, uint8_t *data, uint32_t len);

#endif
