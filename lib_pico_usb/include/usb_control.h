/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_control.h
 *  \defgroup pico_usb_control pico_usb_control
 *  \ingroup pico_usb
 *
 * \brief Control (endpoint 0) replies, for use inside a class driver's control_request() callback
 *
 * Exactly one of usb_control_send(), usb_control_receive() or
 * usb_control_ack() must be called for a request the driver accepts.
 *
 * The data stage runs the way the host's SETUP packet said. A reply that
 * does not fit it is turned into a STALL: usb_control_send() for a
 * host-to-device request with a length, usb_control_receive() for a
 * device-to-host one, usb_control_ack() for any request with a length. A
 * handler for a request that changes something should therefore check
 * wLength before it acts, or the change is made and the request refused.
 */

#ifndef PICO_USB_CONTROL_H
#define PICO_USB_CONTROL_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief Called when the OUT data stage of a control request has arrived
 *  \ingroup pico_usb_control
 *
 * \param context The pointer given to usb_control_receive()
 * \param data The data received
 * \param len Its length in bytes
 * \return true to complete the request (status stage), false to STALL it
 */
typedef bool (*usb_control_receive_callback_t)(void *context, const uint8_t *data, uint16_t len);

/*! \brief Reply to an IN request
 *  \ingroup pico_usb_control
 *
 * Up to wLength bytes of data are sent (fewer than requested is fine; the
 * core adds the short / zero-length packet the host needs to see). Data of
 * up to PICO_USB_CONTROL_BUFFER_SIZE bytes is copied, so it may live on
 * the stack; longer data (a large report descriptor) is sent in place and
 * must stay valid until the next request.
 *
 * Turned into a STALL for a host-to-device request with a length.
 *
 * \param data The reply
 * \param len Its length in bytes
 */
void usb_control_send(const void *data, uint16_t len);

/*! \brief Accept an OUT request with a data stage of wLength bytes
 *  \ingroup pico_usb_control
 *
 * wLength may be at most PICO_USB_CONTROL_BUFFER_SIZE. Turned into a
 * STALL for a device-to-host request with a length.
 *
 * \param callback Runs when the data has arrived
 * \param context Passed to the callback
 */
void usb_control_receive(usb_control_receive_callback_t callback, void *context);

/*! \brief Accept a request with no data stage
 *  \ingroup pico_usb_control
 *
 * Turned into a STALL for any request with a length: a handler for a
 * request that changes something should check wLength before it acts, or
 * the change is made and the request refused.
 */
void usb_control_ack(void);

/*! \brief The scratch buffer for building a reply inside control_request()
 *  \ingroup pico_usb_control
 *
 * \return A buffer of PICO_USB_CONTROL_BUFFER_SIZE bytes, free for use inside control_request()
 */
uint8_t *usb_control_get_buffer(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_CONTROL_H */
