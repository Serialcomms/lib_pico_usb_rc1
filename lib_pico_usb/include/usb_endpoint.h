/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_endpoint.h
 *  \defgroup pico_usb_endpoint pico_usb_endpoint
 *  \ingroup pico_usb
 *
 * \brief Non-control endpoints - the interface class drivers build on
 *
 * The core works at packet level. An IN endpoint owner queues one packet at
 * a time with usb_endpoint_write() and is told, through in_ready(), when a
 * hardware buffer is free again. An OUT endpoint owner receives each packet
 * through out_packet(), copied from the hardware buffer to the stack first,
 * and may hold it (the packet stays in the hardware buffer and the host is
 * NAKed) when it has nowhere to put the data.
 *
 * Bulk endpoints use both hardware buffers, so an IN owner can keep two
 * packets in flight and an OUT endpoint can receive the next packet while
 * the previous one is being consumed.
 */

#ifndef PICO_USB_ENDPOINT_H
#define PICO_USB_ENDPOINT_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief An endpoint, from usb_endpoint_open(); opaque
 *  \ingroup pico_usb_endpoint
 */
typedef struct usb_endpoint usb_endpoint_t;

/*! \brief An endpoint owner's callbacks, for usb_endpoint_open()
 *  \ingroup pico_usb_endpoint
 *
 * Each is passed the endpoint and the context given to usb_endpoint_open().
 */
typedef struct {
    /*! \brief IN endpoints: a buffer is free, or usb_endpoint_request_service() was called
     *
     * The owner may queue packets with usb_endpoint_write().
     */
    void (*in_ready)(usb_endpoint_t *ep, void *context);

    /*! \brief OUT endpoints: a packet has arrived
     *
     * A packet kept pending NAKs the host until usb_endpoint_out_resume()
     * is called, when the same packet is offered again. A refused packet
     * is also offered a second time at once, after
     * usb_endpoint_out_is_held() becomes true, in case a reader on the
     * other core made room meanwhile: a refusal must leave the owner able
     * to take the same packet again.
     *
     * \param ep The endpoint
     * \param context The owner's context
     * \param data The packet
     * \param len Its length in bytes; may be 0
     * \return true to release the buffer back to the hardware, or false to keep the packet pending
     */
    bool (*out_packet)(usb_endpoint_t *ep, void *context, const uint8_t *data, uint16_t len);

    /*! \brief Optional: the host halted (true) or cleared the halt on (false) this endpoint
     *
     * With SET_FEATURE / CLEAR_FEATURE(ENDPOINT_HALT). Halting empties
     * both hardware buffers and clearing it restarts at DATA0, so
     * anything the owner had in flight is gone: an owner sending or
     * receiving a message across several packets drops the part-finished
     * one here. An owner with nothing to unwind - one packet at a time,
     * like HID - can leave this NULL. For an OUT endpoint, leaving it NULL
     * also means the packets already received on a held endpoint (one the
     * owner refused in out_packet()) are kept when the host clears a halt
     * on an endpoint that was not halted, and offered again on
     * usb_endpoint_out_resume().
     */
    void (*halted)(usb_endpoint_t *ep, void *context, bool halted);
} usb_endpoint_handler_t;

/*! \brief Reserve the next free endpoint number
 *  \ingroup pico_usb_endpoint
 *
 * Call from a class driver's build_descriptors(); the same number may be
 * used for an IN and an OUT endpoint.
 *
 * \return The number (1..15), or 0 if none is left
 */
uint8_t usb_endpoint_allocate_number(void);

/*! \brief Open an endpoint
 *  \ingroup pico_usb_endpoint
 *
 * Call from a class driver's configured(true). OUT endpoints start
 * receiving immediately.
 *
 * \param address The endpoint address, including the direction bit (0x80 = IN)
 * \param transfer_type One of USB_TRANSFER_TYPE_*
 * \param max_packet_size The largest packet, in bytes
 * \param handler The owner's callbacks; the structure is copied
 * \param context Passed to each callback
 * \return The endpoint, or NULL if the DPRAM is exhausted, the endpoint is already open, the address is
 *         endpoint 0's or handler is NULL
 */
usb_endpoint_t *usb_endpoint_open(uint8_t address, uint8_t transfer_type, uint16_t max_packet_size,
                                  const usb_endpoint_handler_t *handler, void *context);

/*! \brief Close an endpoint
 *  \ingroup pico_usb_endpoint
 *
 * Normally unnecessary: the core closes every endpoint on bus reset and
 * SET_CONFIGURATION(0).
 *
 * \param ep The endpoint; NULL or one already closed is ignored
 */
void usb_endpoint_close(usb_endpoint_t *ep);

/*! \brief An endpoint's address
 *  \ingroup pico_usb_endpoint
 *
 * \param ep The endpoint
 * \return The address it was opened with, including the direction bit (0x80 = IN)
 */
uint8_t usb_endpoint_get_address(const usb_endpoint_t *ep);

/*! \brief An endpoint's maximum packet size
 *  \ingroup pico_usb_endpoint
 *
 * \param ep The endpoint
 * \return The maximum packet size it was opened with, in bytes
 */
uint16_t usb_endpoint_get_max_packet_size(const usb_endpoint_t *ep);

/*! \brief IN: queue one packet
 *  \ingroup pico_usb_endpoint
 *
 * Call from the ISR (inside in_ready) or from thread code on the core
 * that runs the USB interrupt; from the other core use
 * usb_endpoint_request_service() and write inside in_ready().
 *
 * \param ep The endpoint
 * \param data The packet
 * \param len Its length, up to max_packet_size bytes
 * \return false if no hardware buffer is free, the endpoint is closed or halted, or len is over
 *         max_packet_size; nothing is then queued
 */
bool usb_endpoint_write(usb_endpoint_t *ep, const uint8_t *data, uint16_t len);

/*! \brief IN: number of free hardware buffers
 *  \ingroup pico_usb_endpoint
 *
 * \param ep The endpoint
 * \return 0, 1 or 2; 0 while the endpoint is closed or halted
 */
uint8_t usb_endpoint_in_free_buffers(const usb_endpoint_t *ep);

/*! \brief IN: whether the endpoint is idle
 *  \ingroup pico_usb_endpoint
 *
 * \param ep The endpoint
 * \return true when nothing is queued or in flight
 */
bool usb_endpoint_in_is_idle(const usb_endpoint_t *ep);

/*! \brief IN: packets written and not yet sent
 *  \ingroup pico_usb_endpoint
 *
 * The difference from one in_ready() to the next is the number sent.
 * Inside halted(true) it is the number the halt is about to throw away.
 *
 * \param ep The endpoint
 * \return 0, 1 or 2, oldest first
 */
uint8_t usb_endpoint_in_packets_queued(const usb_endpoint_t *ep);

/*! \brief IN: ask the core to call in_ready() from the USB interrupt
 *  \ingroup pico_usb_endpoint
 *
 * Safe from any context or core; this is how thread code hands new data
 * to the ISR.
 *
 * \param ep The endpoint
 */
void usb_endpoint_request_service(usb_endpoint_t *ep);

/*! \brief OUT: offer a pending packet again
 *  \ingroup pico_usb_endpoint
 *
 * Safe from any context or core.
 *
 * \param ep The endpoint
 */
void usb_endpoint_out_resume(usb_endpoint_t *ep);

/*! \brief A memory barrier, for handing data between the cores
 *  \ingroup pico_usb_endpoint
 *
 * Order writes before the flag a reader on the other core polls, and
 * reads after it. The ring buffers do this inside themselves, so a class
 * driver that hands data over through one does not need it; one that hands
 * over anything else - a descriptor table the interrupt fills and the
 * application then reads, say - does.
 */
void usb_endpoint_memory_barrier(void);

/*! \brief OUT: whether a refused packet is waiting
 *  \ingroup pico_usb_endpoint
 *
 * \param ep The endpoint
 * \return true while a packet refused by out_packet() is waiting
 */
bool usb_endpoint_out_is_held(const usb_endpoint_t *ep);

/*! \brief Set or clear an endpoint's halt (STALL) state
 *  \ingroup pico_usb_endpoint
 *
 * The state is also set by the host with SET_FEATURE.
 *
 * \param ep The endpoint; NULL or a closed one is ignored
 * \param halted true to halt, false to clear the halt
 */
void usb_endpoint_set_halt(usb_endpoint_t *ep, bool halted);

/*! \brief Whether an endpoint is halted
 *  \ingroup pico_usb_endpoint
 *
 * \param ep The endpoint
 * \return true while it is halted, by usb_endpoint_set_halt() or by the host
 */
bool usb_endpoint_is_halted(const usb_endpoint_t *ep);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_ENDPOINT_H */
