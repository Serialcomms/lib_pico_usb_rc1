/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Control (endpoint 0) replies, for use inside a class driver's
 * control_request() callback. Exactly one of usb_control_send(),
 * usb_control_receive() or usb_control_ack() must be called for a request
 * the driver accepts.
 */

#ifndef PICO_USB_CONTROL_H
#define PICO_USB_CONTROL_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Called when the OUT data stage of a control request has arrived. Return
 * true to complete the request (status stage), false to STALL it. */
typedef bool (*usb_control_receive_callback_t)(void *context, const uint8_t *data, uint16_t len);

/* Reply to an IN request. Up to wLength bytes of data are sent (fewer than
 * requested is fine; the core adds the short / zero-length packet the host
 * needs to see). Data of up to PICO_USB_CONTROL_BUFFER_SIZE bytes is copied,
 * so it may live on the stack; longer data (a large report descriptor) is
 * sent in place and must stay valid until the next request. */
void usb_control_send(const void *data, uint16_t len);

/* Accept an OUT request with a data stage of wLength bytes (at most
 * PICO_USB_CONTROL_BUFFER_SIZE). The callback runs when it has arrived. */
void usb_control_receive(usb_control_receive_callback_t callback, void *context);

/* Accept a request with no data stage.
 *
 * The data stage runs the way the host's SETUP packet said. A reply that
 * does not fit it is turned into a STALL: usb_control_send() for a
 * host-to-device request with a length, usb_control_receive() for a
 * device-to-host one, usb_control_ack() for any request with a length. A
 * handler for a request that changes something should therefore check
 * wLength before it acts, or the change is made and the request refused. */
void usb_control_ack(void);

/* Scratch buffer of PICO_USB_CONTROL_BUFFER_SIZE bytes, free for building a
 * reply inside control_request() */
uint8_t *usb_control_get_buffer(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_CONTROL_H */
