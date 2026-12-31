/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_link.h
 *  \defgroup pico_ipv4_link pico_ipv4_link
 *  \ingroup pico_ipv4
 *
 * \brief The link below the stack: something that carries whole Ethernet frames
 *
 * ipv4_usb_ncm.h binds this to lib_pico_usb's CDC-NCM driver; the host
 * tests bind it to a pair of queues.
 *
 * The ipv4_link_x() functions are events from the driver. They are safe
 * from any interrupt on either core: each records the event and marks the
 * stack's worker pending.
 */

#ifndef PICO_IPV4_LINK_H
#define PICO_IPV4_LINK_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IPV4_MAC_ADDRESS_BYTES          6       /*!< Length of an Ethernet (MAC) address */

/*! \brief A link driver's functions, given to ipv4_init()
 *  \ingroup pico_ipv4_link
 *
 * The functions are called in the stack's async context.
 */
typedef struct {
    void *driver;                       /*!< Passed back to every function */

    /*! This station's address: the source of every frame sent */
    uint8_t mac_address[IPV4_MAC_ADDRESS_BYTES];

    /*! Copy the next received frame out and return its length. 0 means no
     * frame is waiting, and only that: the stack stops reading until the
     * next ipv4_link_frames_available(). max_len is always
     * PICO_IPV4_MTU + 14. Called in the stack's async context. */
    uint16_t (*read_frame)(void *driver, uint8_t *buffer, uint16_t max_len);

    /*! Queue a frame; never blocks. False if it could not be taken, and the
     * stack drops it. Called in the stack's async context. */
    bool (*write_frame)(void *driver, const uint8_t *frame, uint16_t len);

    /*! Optional. True while anything write_frame() took has still to leave
     * for the far end. With it the stack watches for a far end that has
     * stopped taking frames: see ipv4_link_transmit_progress(). Called in
     * the stack's async context. */
    bool (*transmit_pending)(void *driver);

    /*! Optional, for a link that filters multicast frames by destination, as
     * a Wi-Fi chip does: pass (true) or stop passing (false) frames sent to
     * mac, the Ethernet address of a group (RFC 1112 section 6.4). Asked
     * when the first joined group needs the address and when the last one
     * that did is left; 32 groups share each address. Never asked for
     * 224.0.0.1 (01:00:5E:00:00:01), which such a link passes from the
     * start: IGMP queries arrive there. Addresses still passed are stopped
     * at the next ipv4_init(). Called in the stack's async context. NULL:
     * the link passes every frame. */
    void (*multicast_filter)(void *driver, const uint8_t *mac, bool pass);
} ipv4_link_t;

/* Events from the driver. Safe from any interrupt on either core: each
 * records the event and marks the stack's worker pending. */

/*! \brief Tell the stack that read_frame() has something to return
 *  \ingroup pico_ipv4_link
 *
 * Safe from any interrupt on either core.
 */
void ipv4_link_frames_available(void);

/*! \brief Tell the stack that write_frame() refused a frame and would now take one
 *  \ingroup pico_ipv4_link
 *
 * TCP sends what it held back; without this event it waits for its
 * retransmission timer. A driver that never refuses need not call it. Safe
 * from any interrupt on either core.
 */
void ipv4_link_write_ready(void);

/*! \brief Tell the stack that the far end took some of what write_frame() queued
 *  \ingroup pico_ipv4_link
 *
 * Frames pending with none taken for PICO_IPV4_LINK_STALL_MS is a far end
 * that is not listening, and the stack treats the link as down until the
 * next progress. Only for a link with transmit_pending(). The same link is
 * also taken as down when the gateway stops answering:
 * PICO_IPV4_LINK_KEEPALIVE_MISSES. Safe from any interrupt on either core.
 */
void ipv4_link_transmit_progress(void);

/*! \brief Tell the stack whether frames can move
 *  \ingroup pico_ipv4_link
 *
 * The link starts down. Safe from any interrupt on either core.
 *
 * \param up true: frames can move. false: they cannot
 */
void ipv4_link_state_changed(bool up);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_LINK_H */
