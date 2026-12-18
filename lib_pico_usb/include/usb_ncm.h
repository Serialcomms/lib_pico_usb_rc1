/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * CDC-NCM class driver: a USB Ethernet adapter carrying whole Ethernet
 * frames both ways. No TCP/IP here; lib_pico_ipv4 (../lib_pico_ipv4,
 * pico_ipv4_usb_ncm) adds an IPv4 stack on top. examples/ncm_raw answers
 * ARP and ping by hand on this API.
 *
 *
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

/* Parsed datagram descriptors, four bytes each, rounded up to the power of
 * two a ring buffer needs */
#define USB_NCM_RX_DESCRIPTOR_LENGTH        4
#define USB_NCM_RX_DESCRIPTOR_BYTES         (USB_NCM_RX_DESCRIPTOR_LENGTH * PICO_USB_NCM_MAX_DATAGRAMS_OUT)
#define USB_NCM_RX_DESCRIPTOR_STORAGE \
    (USB_NCM_RX_DESCRIPTOR_BYTES <= 32   ? 32   : \
     USB_NCM_RX_DESCRIPTOR_BYTES <= 64   ? 64   : \
     USB_NCM_RX_DESCRIPTOR_BYTES <= 128  ? 128  : \
     USB_NCM_RX_DESCRIPTOR_BYTES <= 256  ? 256  : \
     USB_NCM_RX_DESCRIPTOR_BYTES <= 512  ? 512  : 1024)

typedef struct usb_ncm usb_ncm_t;

typedef struct {
    /* A frame arrived; it is not queued for usb_ncm_read_frame(). data is
     * valid only during the call. NULL to poll instead. */
    void (*frame_received)(usb_ncm_t *ncm, const uint8_t *data, uint16_t len);

    /* Frames from one NTB are now queued for usb_ncm_read_frame(); called
     * once per block. For waking a reader without polling, for example with
     * async_context_set_work_pending(). Unused with frame_received set. */
    void (*frames_available)(usb_ncm_t *ncm);

    /* Room has appeared in the transmit queue after usb_ncm_write_frame()
     * refused a frame */
    void (*tx_space_available)(usb_ncm_t *ncm);

    /* The host selected data interface alternate setting 1 (true) or 0
     * (false). No frames move while false. */
    void (*data_interface_enabled)(usb_ncm_t *ncm, bool enabled);

    /* The host changed the packet filter (USB_NCM_PACKET_FILTER_* bits). The
     * driver applies it itself under PICO_USB_NCM_HOST_PACKET_FILTER. */
    void (*packet_filter_changed)(usb_ncm_t *ncm, uint16_t filter);
} usb_ncm_callbacks_t;

typedef struct {
    const char *name;               /* interface string shown by some hosts; may be NULL */

    /* Overrides the MAC derived from the board ID. All zero or multicast is
     * ignored. */
    uint8_t mac_address[USB_NCM_MAC_ADDRESS_BYTES];

    /* NULL: the PICO_USB_NCM_TX_QUEUE_SIZE buffer inside usb_ncm_t. Sizes
     * round down to a power of two. */
    uint8_t *tx_queue_storage;
    uint32_t tx_queue_size;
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

/* Before usb_device_init(). config may be NULL. */
void usb_ncm_init(usb_ncm_t *ncm, const usb_ncm_config_t *config);

void usb_ncm_set_callbacks(usb_ncm_t *ncm, const usb_ncm_callbacks_t *callbacks);

/* The MAC the host was given: unless supplied, the board's unique ID,
 * locally administered and unicast. Hosts keep settings per MAC, so boards
 * must not share one. */
const uint8_t *usb_ncm_get_mac_address(const usb_ncm_t *ncm);

/* Configured, data interface enabled and link up: frames move only then */
bool usb_ncm_link_up(const usb_ncm_t *ncm);

/* The host sees a cable plugged in or pulled out. Unneeded with
 * PICO_USB_NCM_LINK_UP_ON_CONFIGURE, the default. Once called, the state
 * set here is also the one each later configuration starts with, in place
 * of PICO_USB_NCM_LINK_UP_ON_CONFIGURE; it may be called before the host
 * has configured the device. usb_device_orderly_disconnect() and
 * usb_device_reboot() report the link down first, and hold it there until
 * the disconnect, without changing the state asked for here. */
void usb_ncm_set_link_up(usb_ncm_t *ncm, bool up);

/* Data interface enabled, whatever the link state */
bool usb_ncm_data_enabled(const usb_ncm_t *ncm);

/* --- receive --- */

/* True when usb_ncm_read_frame() would return a frame */
bool usb_ncm_frame_available(const usb_ncm_t *ncm);

/* Length of the frame copied out, 0 if none. A frame longer than max_len
 * is discarded, not truncated; PICO_USB_NCM_MTU bytes always suffice. */
uint16_t usb_ncm_read_frame(usb_ncm_t *ncm, uint8_t *buf, uint16_t max_len);

/* Length of the next received frame without consuming it, or 0 when none
 * is waiting */
uint16_t usb_ncm_peek_frame_length(const usb_ncm_t *ncm);

/* --- transmit --- */

/* Queue a frame; never blocks. False, nothing queued, if the link is down,
 * the length is 0 or over PICO_USB_NCM_MTU, or the queue is full: retry or
 * drop. A frame the host's packet filter excludes returns true and is
 * counted in usb_ncm_frames_filtered(), since there is nothing to retry. */
bool usb_ncm_write_frame(usb_ncm_t *ncm, const uint8_t *frame, uint16_t len);

/* Bytes of transmit queue free. A frame of len bytes needs len + 2. */
uint32_t usb_ncm_write_available(const usb_ncm_t *ncm);

/* True when usb_ncm_write_frame() would accept a frame of len bytes */
bool usb_ncm_can_write_frame(const usb_ncm_t *ncm, uint16_t len);

/* Whether the host is reading. A host that has taken its network interface
 * down stops polling the bulk IN endpoint and says nothing: all the device
 * sees is frames queued and none leaving.
 *
 * usb_ncm_transmit_idle() is true with no frame queued, no block part sent
 * and nothing in the endpoint. usb_ncm_packets_taken() counts the bulk IN
 * packets the host has read; it also moves when a halt or a new data
 * session empties the endpoint. Not idle and the count unchanged over a
 * second or more is a host that is not reading.
 *
 * Both may be called from thread context on either core. On the core the
 * USB interrupt does not run on, idle can read true for the moment a frame
 * is between the queue and its block. */
bool usb_ncm_transmit_idle(const usb_ncm_t *ncm);
uint32_t usb_ncm_packets_taken(const usb_ncm_t *ncm);

/* --- counters --- */

uint32_t usb_ncm_frames_received(const usb_ncm_t *ncm);
uint32_t usb_ncm_frames_sent(const usb_ncm_t *ncm);

/* Frames dropped by the host's packet filter */
uint32_t usb_ncm_frames_filtered(const usb_ncm_t *ncm);

/* USB_NCM_PACKET_FILTER_* bits last set; 0 if none, and nothing filtered */
uint16_t usb_ncm_packet_filter(const usb_ncm_t *ncm);

/* Whether the current filter forwards this destination address */
bool usb_ncm_destination_passes_filter(const usb_ncm_t *ncm, const uint8_t *destination);

/* Malformed NTBs from the host; should stay 0 */
uint32_t usb_ncm_blocks_rejected(const usb_ncm_t *ncm);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_NCM_H */
