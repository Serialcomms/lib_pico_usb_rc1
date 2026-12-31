/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_ncm.h
 *  \defgroup pico_usb_ncm pico_usb_ncm
 *  \ingroup pico_usb
 *
 * \brief CDC-NCM class driver: a USB Ethernet adapter carrying whole Ethernet frames both ways
 *
 * No TCP/IP here; lib_pico_ipv4 (../lib_pico_ipv4, pico_ipv4_usb_ncm) adds
 * an IPv4 stack on top. examples/ncm_raw answers ARP and ping by hand on
 * this API.
 *
 * \code
 *   static usb_ncm_t net;
 *
 *   usb_ncm_init(&net, NULL);
 *   usb_device_init(&device_config);
 *
 *   while (true) {
 *       uint8_t frame[PICO_USB_NCM_MTU];
 *
 *       if (usb_ncm_frame_available(&net)) {
 *           uint16_t len = usb_ncm_read_frame(&net, frame, sizeof(frame));
 *           ...                                   // handle it, maybe reply
 *           usb_ncm_write_frame(&net, reply, reply_len);
 *       }
 *   }
 * \endcode
 *
 * Frames may instead be taken in the interrupt through frame_received; a
 * frame taken there is not queued for usb_ncm_read_frame(). frames_available
 * is the event-driven form of polling: the interrupt reports that frames are
 * queued, and a worker elsewhere reads them.
 *
 * Functions work from thread code on either core; callbacks run in the USB
 * interrupt and must not block. The queues are single-producer,
 * single-consumer: one writer and one reader at a time, or a lock of the
 * caller's own.
 *
 * Receive never drops: with nowhere to put a frame the host is NAKed.
 * Transmit never blocks: usb_ncm_write_frame() returns false when full.
 */

#ifndef PICO_USB_NCM_H
#define PICO_USB_NCM_H

#include <stdint.h>
#include <stdbool.h>

#include "usb_config.h"
#include "usb_std.h"
#include "usb_endpoint.h"
#include "usb_ring_buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USB_NCM_RX_DESCRIPTOR_LENGTH        4   /*!< Bytes in one parsed datagram descriptor */
#define USB_NCM_RX_DESCRIPTOR_BYTES         (USB_NCM_RX_DESCRIPTOR_LENGTH * PICO_USB_NCM_MAX_DATAGRAMS_OUT)

/*! \brief Storage for the parsed datagram descriptors
 *  \ingroup pico_usb_ncm
 *
 * Four bytes each, rounded up to the power of two a ring buffer needs.
 */
#define USB_NCM_RX_DESCRIPTOR_STORAGE \
    (USB_NCM_RX_DESCRIPTOR_BYTES <= 32   ? 32   : \
     USB_NCM_RX_DESCRIPTOR_BYTES <= 64   ? 64   : \
     USB_NCM_RX_DESCRIPTOR_BYTES <= 128  ? 128  : \
     USB_NCM_RX_DESCRIPTOR_BYTES <= 256  ? 256  : \
     USB_NCM_RX_DESCRIPTOR_BYTES <= 512  ? 512  : 1024)

/*! \brief One NCM network interface
 *  \ingroup pico_usb_ncm
 *
 * Storage is the caller's; initialise with usb_ncm_init(). Private: do not
 * access the members directly.
 */
typedef struct usb_ncm usb_ncm_t;

/*! \brief Callbacks, set with usb_ncm_set_callbacks()
 *  \ingroup pico_usb_ncm
 *
 * All run in the USB interrupt and must not block. Any may be NULL.
 */
typedef struct {
    /*! A frame arrived; it is not queued for usb_ncm_read_frame(). data is
     * valid only during the call. NULL to poll instead. */
    void (*frame_received)(usb_ncm_t *ncm, const uint8_t *data, uint16_t len);

    /*! Frames from one NTB are now queued for usb_ncm_read_frame(); called
     * once per block. For waking a reader without polling, for example with
     * async_context_set_work_pending(). Unused with frame_received set. */
    void (*frames_available)(usb_ncm_t *ncm);

    /*! Room has appeared in the transmit queue after usb_ncm_write_frame()
     * refused a frame */
    void (*tx_space_available)(usb_ncm_t *ncm);

    /*! The host selected data interface alternate setting 1 (true) or 0
     * (false). No frames move while false. */
    void (*data_interface_enabled)(usb_ncm_t *ncm, bool enabled);

    /*! The host changed the packet filter (USB_NCM_PACKET_FILTER_* bits). The
     * driver applies it itself under PICO_USB_NCM_HOST_PACKET_FILTER. */
    void (*packet_filter_changed)(usb_ncm_t *ncm, uint16_t filter);
} usb_ncm_callbacks_t;

/*! \brief What usb_ncm_init() is given
 *  \ingroup pico_usb_ncm
 */
typedef struct {
    const char *name;               /*!< Interface string shown by some hosts; may be NULL */

    /*! Overrides the MAC derived from the board ID. All zero or multicast is
     * ignored. */
    uint8_t mac_address[USB_NCM_MAC_ADDRESS_BYTES];

    /*! NULL: the PICO_USB_NCM_TX_QUEUE_SIZE buffer inside usb_ncm_t. Sizes
     * round down to a power of two. */
    uint8_t *tx_queue_storage;
    uint32_t tx_queue_size;         /*!< Bytes at tx_queue_storage */
} usb_ncm_config_t;

/* Private: do not access the members directly */
struct usb_ncm {
    usb_ncm_config_t config;
    usb_ncm_callbacks_t callbacks;

    /* MAC address, read once in usb_ncm_init() and never again */
    uint8_t mac_address[USB_NCM_MAC_ADDRESS_BYTES];
    char mac_string[USB_NCM_MAC_ADDRESS_CHARS + 1];

    uint8_t comm_interface;
    uint8_t data_interface;
    uint8_t notification_address;
    uint8_t in_address;
    uint8_t out_address;

    /* Set and cleared by the interrupt as the host configures the device
     * and selects alternate settings. Thread code reads each one once. */
    usb_endpoint_t *volatile notification_ep;
    usb_endpoint_t *volatile in_ep;
    usb_endpoint_t *volatile out_ep;

    volatile bool configured;
    volatile bool data_enabled;         /* alternate setting 1 selected */
    uint8_t alternate_setting;
    volatile bool link_up;
    int8_t link_requested;              /* last usb_ncm_set_link_up(): -1 never called, 0, 1 */
    volatile bool detaching;            /* orderly disconnect: link held down */

    /* Everything is forwarded until the host sets a filter */
    uint16_t packet_filter;
    bool packet_filter_set;

    /* Notifications already sent, so the interrupt knows what is owed */
    bool speed_sent;
    bool connection_sent;

    /* Transmit: the application queues frames here, the interrupt packs
     * them into NTBs */
    usb_ring_buffer_t tx_queue;
    uint8_t tx_queue_default_storage[PICO_USB_NCM_TX_QUEUE_SIZE];

    uint8_t tx_ntb[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t tx_ntb_len;                /* assembled block length, 0 when idle */
    uint16_t tx_ntb_sent;               /* bytes handed to the endpoint */
    uint16_t tx_sequence;               /* wSequence of the next block */
    bool tx_zero_length_needed;         /* block was an exact multiple of 64 */
    uint8_t tx_buffers_free;            /* endpoint buffers free after the last fill */
    volatile uint32_t tx_packets_taken; /* bulk IN packets the host has read */

    /* Receive: one NTB at a time, parsed in place */
    uint8_t rx_ntb[PICO_USB_NCM_NTB_OUT_SIZE];
    uint16_t rx_ntb_len;                /* bytes of the current block received */
    uint16_t rx_block_length;           /* wBlockLength once the header has arrived */
    bool rx_discarding;                 /* dropping the rest of an unusable transfer */

    /* Unread datagrams in rx_ntb as (offset, length); a ring buffer so the
     * hand-over to the other core is safe */
    usb_ring_buffer_t rx_descriptors;
    uint8_t rx_descriptor_storage[USB_NCM_RX_DESCRIPTOR_STORAGE];

    /* dwNtbInMaxSize as the host last set it with SET_NTB_INPUT_SIZE,
     * which may be smaller than PICO_USB_NCM_NTB_IN_SIZE */
    uint16_t ntb_in_size;

    /* Counters, for the application to report. Written by the interrupt. */
    uint32_t frames_received;
    uint32_t frames_sent;
    uint32_t blocks_received;
    uint32_t blocks_sent;
    uint32_t rx_blocks_rejected;        /* malformed NTBs the host sent */
    uint32_t rx_frames_refused;         /* times the host was NAKed for space */
    uint32_t tx_frames_refused;         /* usb_ncm_write_frame() returned false */
    uint32_t tx_frames_dropped;         /* queued frames the interrupt could not send */
    uint32_t tx_frames_filtered;        /* frames the host's packet filter excluded */
};
/*! \brief Initialise an NCM interface and register it with the device
 *  \ingroup pico_usb_ncm
 *
 * Call before usb_device_init().
 *
 * \param ncm Interface state; the caller's storage, zeroed here
 * \param config Copied. May be NULL for the defaults
 */
void usb_ncm_init(usb_ncm_t *ncm, const usb_ncm_config_t *config);

/*! \brief Set the callbacks
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \param callbacks Copied. NULL clears them all
 */
void usb_ncm_set_callbacks(usb_ncm_t *ncm, const usb_ncm_callbacks_t *callbacks);

/*! \brief The MAC address the host was given
 *  \ingroup pico_usb_ncm
 *
 * Unless supplied, the board's unique ID, locally administered and unicast.
 * Hosts keep settings per MAC, so boards must not share one.
 *
 * \param ncm The interface
 * \return USB_NCM_MAC_ADDRESS_BYTES bytes, inside ncm
 */
const uint8_t *usb_ncm_get_mac_address(const usb_ncm_t *ncm);

/*! \brief Whether frames can move
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return true when configured, data interface enabled and link up: frames move only then
 */
bool usb_ncm_link_up(const usb_ncm_t *ncm);

/*! \brief Report the link up or down: the host sees a cable plugged in or pulled out
 *  \ingroup pico_usb_ncm
 *
 * Unneeded with PICO_USB_NCM_LINK_UP_ON_CONFIGURE, the default. Once called,
 * the state set here is also the one each later configuration starts with,
 * in place of PICO_USB_NCM_LINK_UP_ON_CONFIGURE; it may be called before the
 * host has configured the device. usb_device_orderly_disconnect() and
 * usb_device_reboot() report the link down first, and hold it there until
 * the disconnect, without changing the state asked for here.
 *
 * \param ncm The interface
 * \param up true: link up. false: link down
 */
void usb_ncm_set_link_up(usb_ncm_t *ncm, bool up);

/*! \brief Whether the data interface is enabled, whatever the link state
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return true when configured and the host has selected data interface alternate setting 1
 */
bool usb_ncm_data_enabled(const usb_ncm_t *ncm);

/* --- receive --- */

/*! \brief Whether a received frame is waiting
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return true when usb_ncm_read_frame() would return a frame
 */
bool usb_ncm_frame_available(const usb_ncm_t *ncm);

/*! \brief Copy out the next received frame and consume it
 *  \ingroup pico_usb_ncm
 *
 * A frame longer than max_len is discarded, not truncated;
 * PICO_USB_NCM_MTU bytes always suffice.
 *
 * \param ncm The interface
 * \param buf Where the frame goes
 * \param max_len Bytes at buf
 * \return Length of the frame copied out, 0 if none was waiting or it was discarded as too long
 */
uint16_t usb_ncm_read_frame(usb_ncm_t *ncm, uint8_t *buf, uint16_t max_len);

/*! \brief Length of the next received frame without consuming it
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return Length in bytes, or 0 when none is waiting
 */
uint16_t usb_ncm_peek_frame_length(const usb_ncm_t *ncm);

/* --- transmit --- */

/*! \brief Queue a frame for the host; never blocks
 *  \ingroup pico_usb_ncm
 *
 * A frame the host's packet filter excludes returns true and is counted in
 * usb_ncm_frames_filtered(), since there is nothing to retry.
 *
 * \param ncm The interface
 * \param frame A whole Ethernet frame; copied
 * \param len Bytes at frame: 1 to PICO_USB_NCM_MTU
 * \return true if queued or filtered. false, nothing queued, if the link is down, the length is 0 or over
 *         PICO_USB_NCM_MTU, or the queue is full: retry or drop
 */
bool usb_ncm_write_frame(usb_ncm_t *ncm, const uint8_t *frame, uint16_t len);

/*! \brief Bytes of transmit queue free
 *  \ingroup pico_usb_ncm
 *
 * A frame of len bytes needs len + 2.
 *
 * \param ncm The interface
 * \return Free bytes; 0 while the link is down
 */
uint32_t usb_ncm_write_available(const usb_ncm_t *ncm);

/*! \brief Whether a frame of a given length would be accepted
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \param len Frame length in bytes
 * \return true when usb_ncm_write_frame() would accept a frame of len bytes
 */
bool usb_ncm_can_write_frame(const usb_ncm_t *ncm, uint16_t len);

/*! \brief Whether nothing is waiting to be sent
 *  \ingroup pico_usb_ncm
 *
 * With usb_ncm_packets_taken(), tells whether the host is reading. A host
 * that has taken its network interface down stops polling the bulk IN
 * endpoint and says nothing: all the device sees is frames queued and none
 * leaving. Not idle and the usb_ncm_packets_taken() count unchanged over a
 * second or more is a host that is not reading.
 *
 * May be called from thread context on either core. On the core the USB
 * interrupt does not run on, idle can read true for the moment a frame is
 * between the queue and its block.
 *
 * \param ncm The interface
 * \return true with no frame queued, no block part sent and nothing in the endpoint
 */
bool usb_ncm_transmit_idle(const usb_ncm_t *ncm);

/*! \brief Count of bulk IN packets the host has read
 *  \ingroup pico_usb_ncm
 *
 * Also moves when a halt or a new data session empties the endpoint. See
 * usb_ncm_transmit_idle(). May be called from thread context on either core.
 *
 * \param ncm The interface
 * \return The count
 */
uint32_t usb_ncm_packets_taken(const usb_ncm_t *ncm);

/* --- counters --- */

/*! \brief Count of frames received from the host
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return The count
 */
uint32_t usb_ncm_frames_received(const usb_ncm_t *ncm);

/*! \brief Count of frames sent to the host
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return The count
 */
uint32_t usb_ncm_frames_sent(const usb_ncm_t *ncm);

/*! \brief Count of frames dropped by the host's packet filter
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return The count
 */
uint32_t usb_ncm_frames_filtered(const usb_ncm_t *ncm);

/*! \brief The host's packet filter
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return USB_NCM_PACKET_FILTER_* bits last set; 0 if none, and nothing filtered
 */
uint16_t usb_ncm_packet_filter(const usb_ncm_t *ncm);

/*! \brief Whether the current filter forwards a destination address
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \param destination Destination MAC address, USB_NCM_MAC_ADDRESS_BYTES bytes
 * \return true if a frame to this address would be forwarded to the host
 */
bool usb_ncm_destination_passes_filter(const usb_ncm_t *ncm, const uint8_t *destination);

/*! \brief Count of malformed NTBs from the host; should stay 0
 *  \ingroup pico_usb_ncm
 *
 * \param ncm The interface
 * \return The count
 */
uint32_t usb_ncm_blocks_rejected(const usb_ncm_t *ncm);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_NCM_H */