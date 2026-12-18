/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The link interface on lib_pico_usb's CDC-NCM driver. The two callbacks
 * run in the USB interrupt, on whichever core services it, and only pass
 * the event on; the frame functions run in the stack's async context.
 */

#include <string.h>

#include "ipv4_usb_ncm.h"

#include "ipv4_platform.h"

/* The two must agree. A larger NCM MTU: usb_ncm_read_frame() discards a
 * frame that does not fit and returns 0, which the stack reads as "nothing
 * waiting". A larger IPv4 MTU: a full-size frame is never accepted for
 * sending, and the stack waits for room that never comes. */
_Static_assert(PICO_IPV4_MTU + 14 == PICO_USB_NCM_MTU,
               "PICO_USB_NCM_MTU must be PICO_IPV4_MTU + 14 (the Ethernet header)");

#define MAC_LOCALLY_ADMINISTERED_BIT    0x02
#define MAC_DEVICE_END_BIT              0x04

static void on_frames_available(usb_ncm_t *ncm) {
    (void) ncm;

    ipv4_link_frames_available();
}

#define LARGEST_FRAME_BYTES             (PICO_IPV4_MTU + 14)

/* Set by the stack's context, cleared by the USB interrupt, which may be
 * on the other core */
static volatile bool write_was_refused;

/* Only the first room for a whole frame after a refusal is news to the
 * stack */
static void tell_room_after_refusal(usb_ncm_t *ncm) {
    if (write_was_refused && usb_ncm_can_write_frame(ncm, LARGEST_FRAME_BYTES)) {
        write_was_refused = false;
        ipv4_link_write_ready();
    }
}

/* The driver calls this for each packet the host reads, and also when a
 * frame is queued, so the count of packets taken says which it was */
static void on_tx_space_available(usb_ncm_t *ncm) {
    static uint32_t packets_taken_seen;
    uint32_t packets_taken = usb_ncm_packets_taken(ncm);

    if (packets_taken != packets_taken_seen) {
        packets_taken_seen = packets_taken;
        ipv4_link_transmit_progress();
    }

    tell_room_after_refusal(ncm);
}

static void on_data_interface_enabled(usb_ncm_t *ncm, bool enabled) {
    (void) ncm;

    ipv4_link_state_changed(enabled);
}

static uint16_t read_frame(void *driver, uint8_t *buffer, uint16_t max_len) {
    return usb_ncm_read_frame(driver, buffer, max_len);
}

/* The interrupt may have made room between the refusal and the flag, and
 * will not report it again if nothing more is queued: so look once more */
static void note_refusal(usb_ncm_t *ncm) {
    write_was_refused = true;
    ipv4_memory_barrier();
    tell_room_after_refusal(ncm);
}

static bool write_frame(void *driver, const uint8_t *frame, uint16_t len) {
    if (usb_ncm_write_frame(driver, frame, len)) {
        return true;
    }

    note_refusal(driver);
    return false;
}

static bool transmit_pending(void *driver) {
    return !usb_ncm_transmit_idle(driver);
}

/* usb_ncm_get_mac_address() is the address the host gives its own end of
 * the link (ECM 1.2 section 5.4). This end needs another, or a host drops
 * the device's broadcasts as its own reflected. One bit is flipped, with
 * the address forced locally administered so the result cannot land in a
 * vendor's range. Deterministic, so the host's ARP cache survives a
 * reboot. */
static void derive_device_mac(const usb_ncm_t *ncm, uint8_t *mac) {
    memcpy(mac, usb_ncm_get_mac_address(ncm), IPV4_MAC_ADDRESS_BYTES);
    mac[0] = (uint8_t) ((mac[0] | MAC_LOCALLY_ADMINISTERED_BIT) ^ MAC_DEVICE_END_BIT);
}

bool ipv4_usb_ncm_init(usb_ncm_t *ncm, const ipv4_config_t *config) {
    static const usb_ncm_callbacks_t callbacks = {
        .frames_available = on_frames_available,
        .tx_space_available = on_tx_space_available,
        .data_interface_enabled = on_data_interface_enabled,
    };
    ipv4_link_t link = {
        .driver = ncm,
        .read_frame = read_frame,
        .write_frame = write_frame,
        .transmit_pending = transmit_pending,
    };

    derive_device_mac(ncm, link.mac_address);

    if (!ipv4_init(&link, config)) {
        return false;
    }

    usb_ncm_set_callbacks(ncm, &callbacks);

    return true;
}
