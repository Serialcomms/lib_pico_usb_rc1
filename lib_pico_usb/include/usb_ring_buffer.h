/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_ring_buffer.h
 *  \defgroup pico_usb_ring_buffer pico_usb_ring_buffer
 *  \ingroup pico_usb
 *
 * \brief Lock-free single-producer / single-consumer byte ring buffer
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

/*! \brief A ring buffer over caller-provided storage
 *  \ingroup pico_usb_ring_buffer
 */
typedef struct {
    uint8_t *data;                      /*!< The storage */
    uint32_t mask;                      /*!< capacity - 1 */
    volatile uint32_t write_index;      /*!< Owned by the producer */
    volatile uint32_t read_index;       /*!< Owned by the consumer */
} usb_ring_buffer_t;

/*! \brief Declare storage and a ring buffer for it with one macro
 *  \ingroup pico_usb_ring_buffer
 *
 * Declares name_storage[size] and the ring buffer name; neither is initialised.
 */
#define USB_RING_BUFFER_STORAGE(name, size) \
    uint8_t name##_storage[size]; \
    usb_ring_buffer_t name

/*! \brief Initialise over caller-provided storage
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * Panics if storage is NULL or capacity is 0.
 *
 * \param storage The storage, of at least capacity bytes
 * \param capacity Its size in bytes; should be a power of two, any other size is rounded down to one
 */
void usb_ring_buffer_init(usb_ring_buffer_t *ring, uint8_t *storage, uint32_t capacity);

/*! \brief Discard all content
 *  \ingroup pico_usb_ring_buffer
 *
 * Call from the consumer side, or with both sides idle.
 *
 * \param ring The ring buffer
 */
void usb_ring_buffer_clear(usb_ring_buffer_t *ring);

/*! \brief The number of bytes the buffer can hold
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \return The capacity in bytes, after any rounding down by usb_ring_buffer_init()
 */
uint32_t usb_ring_buffer_capacity(const usb_ring_buffer_t *ring);

/*! \brief The number of bytes waiting to be read
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \return The bytes written and not yet read
 */
uint32_t usb_ring_buffer_count(const usb_ring_buffer_t *ring);

/*! \brief The room left for writing
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \return The capacity less the count, in bytes
 */
uint32_t usb_ring_buffer_free(const usb_ring_buffer_t *ring);

/*! \brief Whether the buffer holds nothing
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \return true if there is nothing to read
 */
static inline bool usb_ring_buffer_is_empty(const usb_ring_buffer_t *ring) {
    return ring->write_index == ring->read_index;
}

/*! \brief Whether the buffer has no room left
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \return true if nothing more can be written
 */
static inline bool usb_ring_buffer_is_full(const usb_ring_buffer_t *ring) {
    return usb_ring_buffer_free(ring) == 0;
}

/*! \brief Producer side: write bytes
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \param src The bytes to write
 * \param len How many
 * \return The number of bytes actually written: fewer than len, or 0, when the room runs out
 */
uint32_t usb_ring_buffer_write(usb_ring_buffer_t *ring, const uint8_t *src, uint32_t len);

/*! \brief Producer side: write one byte
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \param byte The byte to write
 * \return false if the buffer is full; nothing is then written
 */
bool usb_ring_buffer_write_byte(usb_ring_buffer_t *ring, uint8_t byte);

/*! \brief Consumer side: read bytes
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \param dst Where to put them
 * \param len The most to read
 * \return The number of bytes actually read: fewer than len, or 0, when the buffer holds no more
 */
uint32_t usb_ring_buffer_read(usb_ring_buffer_t *ring, uint8_t *dst, uint32_t len);

/*! \brief Consumer side: read one byte
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \param byte Where to put it
 * \return false if the buffer is empty; *byte is then unchanged
 */
bool usb_ring_buffer_read_byte(usb_ring_buffer_t *ring, uint8_t *byte);

/*! \brief Consumer side: copy without consuming
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \param dst Where to put the bytes
 * \param len The most to copy
 * \return The number of bytes copied: fewer than len, or 0, when the buffer holds no more
 */
uint32_t usb_ring_buffer_peek(const usb_ring_buffer_t *ring, uint8_t *dst, uint32_t len);

/*! \brief Consumer side: drop bytes already inspected with peek
 *  \ingroup pico_usb_ring_buffer
 *
 * \param ring The ring buffer
 * \param len How many to drop; limited to the number the buffer holds
 */
void usb_ring_buffer_skip(usb_ring_buffer_t *ring, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_RING_BUFFER_H */
