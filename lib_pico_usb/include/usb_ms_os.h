/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * What the host has asked of the Microsoft OS descriptors.
 *
 * Diagnostic only. Windows binds a driver to a function from a compatible
 * ID it fetches in two steps - the string descriptor at index 0xEE, then a
 * vendor request naming the ID - and when it declines to load a driver
 * there is otherwise no way to tell from the device which of those steps
 * did not happen. A host descriptor dumper shows the first but does not
 * make the second, so the two counters below are the only way to see it.
 *
 * The same applies to the extended properties descriptor, which offers
 * Windows a FriendlyName for the function: nothing on the device can see
 * whether the host used the name, so whether it was asked for at all is
 * the only part we can observe, and the counters below are where.
 *
 * Worth knowing while reading them: Windows makes the 0xEE request once per
 * vendor id, product id and device version, and caches the answer in
 * HKLM\SYSTEM\CurrentControlSet\Control\usbflags\<vid><pid><bcdDevice> as a
 * value named osvc. A device that stalled it once may never be asked again,
 * so both counters reading zero on Windows says the cache answered for us,
 * not that the host is uninterested.
 */

#ifndef PICO_USB_MS_OS_H
#define PICO_USB_MS_OS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* GET_DESCRIPTOR for string index 0xEE: the host looking for the
     * MSFT100 signature and the vendor request code to use next */
    uint32_t signature_requests;
    uint32_t signature_stalls;

    /* The vendor request that returns the extended compatible ID */
    uint32_t compat_id_requests;
    uint32_t compat_id_bytes_sent;

    /* The vendor request that returns the extended properties, which carry
     * the FriendlyName offered to Windows. These two are the only way to
     * tell a host that ignored the name from one that never asked for it:
     * a name that does not appear in Device Manager with requests counted
     * here is Windows declining to use it, and with zero requests is
     * Windows not having looked - which on a machine that has seen this
     * vendor id, product id and device version before means the osvc cache
     * answered, not that the host is uninterested. */
    uint32_t properties_requests;
    uint32_t properties_bytes_sent;
    uint8_t last_properties_interface;  /* wValue of the last one answered */

    /* The interface the name is attached to, and whether one was given */
    bool properties_available;
    uint8_t properties_interface;

    /* Vendor requests that were not MS OS descriptor requests this module
     * could answer, with the last one's fields. Every vendor request is
     * offered here first, whatever its code or recipient (interface ones
     * included), before any class driver sees it; a host using a different
     * code or index shows up here rather than as silence. */
    uint32_t vendor_requests_declined;
    uint8_t last_declined_request;
    uint16_t last_declined_index;
    uint16_t last_declined_length;

    /* False when no class driver declared a compatible ID, in which case
     * the whole mechanism is inert by design */
    bool available;
} usb_ms_os_stats_t;

/* A snapshot; safe to call from thread context on either core */
void usb_ms_os_get_stats(usb_ms_os_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_MS_OS_H */
