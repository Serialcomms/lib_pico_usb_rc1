/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Non-control endpoints - the interface class drivers build on.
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

typedef struct usb_endpoint usb_endpoint_t;

typedef struct {
    /* IN endpoints: a buffer is free, or usb_endpoint_request_service() was
     * called. The owner may queue packets with usb_endpoint_write(). */
    void (*in_ready)(usb_endpoint_t *ep, void *context);

    /* OUT endpoints: a packet has arrived (len may be 0). Return true to
     * release the buffer back to the hardware, or false to keep the packet
     * pending - the host is NAKed until usb_endpoint_out_resume() is called,
     * when the same packet is offered again. A refused packet is also
     * offered a second time at once, after usb_endpoint_out_is_held()
     * becomes true, in case a reader on the other core made room meanwhile:
     * a refusal must leave the owner able to take the same packet again. */
    bool (*out_packet)(usb_endpoint_t *ep, void *context, const uint8_t *data, uint16_t len);

    /* Optional: the host halted (true) or cleared the halt on (false) this
     * endpoint with SET_FEATURE / CLEAR_FEATURE(ENDPOINT_HALT). Halting
     * empties both hardware buffers and clearing it restarts at DATA0, so
     * anything the owner had in flight is gone: an owner sending or
     * receiving a message across several packets drops the part-finished
     * one here. An owner with nothing to unwind - one packet at a time,
     * like HID - can leave this NULL. For an OUT endpoint, leaving it NULL
     * also means the packets already received on a held endpoint (one the
     * owner refused in out_packet()) are kept when the host clears a halt
     * on an endpoint that was not halted, and offered again on
     * usb_endpoint_out_resume(). */
    void (*halted)(usb_endpoint_t *ep, void *context, bool halted);
} usb_endpoint_handler_t;

/* Reserve the next free endpoint number (1..15). Call from a class driver's
 * build_descriptors(); the same number may be used for an IN and an OUT
 * endpoint. */
uint8_t usb_endpoint_allocate_number(void);

/* Open an endpoint; call from a class driver's configured(true). The address
 * includes the direction bit (0x80 = IN). Returns NULL if the DPRAM is
 * exhausted or the endpoint is already open. OUT endpoints start receiving
 * immediately. */
usb_endpoint_t *usb_endpoint_open(uint8_t address, uint8_t transfer_type, uint16_t max_packet_size,
                                  const usb_endpoint_handler_t *handler, void *context);

/* Normally unnecessary: the core closes every endpoint on bus reset and
 * SET_CONFIGURATION(0). */
void usb_endpoint_close(usb_endpoint_t *ep);

uint8_t usb_endpoint_get_address(const usb_endpoint_t *ep);
uint16_t usb_endpoint_get_max_packet_size(const usb_endpoint_t *ep);

/* IN: queue one packet of up to max_packet_size bytes. Returns false if no
 * hardware buffer is free, in which case nothing is queued. Call from the
 * ISR (inside in_ready) or from thread code on the core that runs the USB
 * interrupt; from the other core use usb_endpoint_request_service() and
 * write inside in_ready(). */
bool usb_endpoint_write(usb_endpoint_t *ep, const uint8_t *data, uint16_t len);

/* IN: number of free hardware buffers (0, 1 or 2) */
uint8_t usb_endpoint_in_free_buffers(const usb_endpoint_t *ep);

/* IN: true when nothing is queued or in flight */
bool usb_endpoint_in_is_idle(const usb_endpoint_t *ep);

/* IN: packets written and not yet sent (0, 1 or 2), oldest first. The
 * difference from one in_ready() to the next is the number sent. Inside
 * halted(true) it is the number the halt is about to throw away. */
uint8_t usb_endpoint_in_packets_queued(const usb_endpoint_t *ep);

/* IN: ask the core to call in_ready() from the USB interrupt. Safe from any
 * context or core; this is how thread code hands new data to the ISR. */
void usb_endpoint_request_service(usb_endpoint_t *ep);

/* OUT: offer a pending packet again. Safe from any context or core. */
void usb_endpoint_out_resume(usb_endpoint_t *ep);

/* Order writes before the flag a reader on the other core polls, and
 * reads after it. The ring buffers do this inside themselves, so a class
 * driver that hands data over through one does not need it; one that hands
 * over anything else - a descriptor table the interrupt fills and the
 * application then reads, say - does. */
void usb_endpoint_memory_barrier(void);

/* OUT: true while a packet refused by out_packet() is waiting */
bool usb_endpoint_out_is_held(const usb_endpoint_t *ep);

/* Endpoint halt (STALL) state, also set by the host with SET_FEATURE */
void usb_endpoint_set_halt(usb_endpoint_t *ep, bool halted);
bool usb_endpoint_is_halted(const usb_endpoint_t *ep);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_ENDPOINT_H */
