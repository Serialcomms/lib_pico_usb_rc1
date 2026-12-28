/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Class driver interface. A class driver is a table of callbacks plus an
 * instance pointer; the core assigns it interface numbers, asks it for its
 * part of the configuration descriptor, routes control requests to it and
 * tells it when the device is configured so it can open its endpoints.
 *
 * Several instances of one driver (two CDC ports, say) and several different
 * drivers (CDC plus HID) can be registered at the same time.
 */

#ifndef PICO_USB_CLASS_H
#define PICO_USB_CLASS_H

#include <stdint.h>
#include <stdbool.h>

#include "usb_std.h"
#include "usb_endpoint.h"
#include "usb_control.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;

    /* Interfaces this instance occupies; numbered from first_interface */
    uint8_t interface_count;

    /* Write the interface, class-specific and endpoint descriptors (and an
     * interface association descriptor if more than one interface) into buf.
     * Return the number of bytes written, or 0 if max_len is too small.
     * Use usb_endpoint_allocate_number() for endpoint numbers and
     * usb_descriptor_add_string() for any string indices. */
    uint16_t (*build_descriptors)(void *instance, uint8_t *buf, uint16_t max_len, uint8_t first_interface);

    /* The device entered (true) or left (false) the configured state. Open
     * endpoints on true; on false the core has already closed them. */
    void (*configured)(void *instance, bool configured);

    /* A control request addressed to one of this instance's interfaces or
     * endpoints, or a class / vendor request addressed to the device.
     * Return true if the request was accepted, having queued a reply with
     * usb_control_send(), usb_control_receive() or usb_control_ack(), or
     * false to STALL it. Standard interface requests the driver does not
     * handle (GET_STATUS, GET/SET_INTERFACE) are then handled by the core. */
    bool (*control_request)(void *instance, const usb_setup_packet_t *setup);

    /* Optional */
    void (*suspended)(void *instance, bool suspended);
    void (*sof)(void *instance, uint16_t frame_number);

    /* Optional: Microsoft OS descriptor compatible IDs for this function,
     * at most 8 characters each and truncated beyond that. Windows matches
     * a driver from these when the class codes alone are not enough, which
     * saves the host needing an INF file - an NCM function declares
     * USB_MS_OS_COMPAT_ID_NCM so that Windows 10 loads UsbNcm.sys. Leave
     * NULL for a function Windows already matches, such as CDC/ACM or HID. */
    const char *ms_compatible_id;
    const char *ms_subcompatible_id;

    /* Optional: orderly disconnect (usb_device_orderly_disconnect()).
     * detach_begin() tells the host the function is going away - CDC drops
     * DCD and DSR, NCM reports the link down - and stops the application
     * undoing that. Called configured, not suspended, with the USB
     * interrupt able to run: in thread context, or for a reboot after a
     * status stage in the lowest-priority interrupt, which the USB
     * interrupt preempts. detach_pending() is then polled every
     * millisecond, elapsed_ms counting from detach_begin(), until it returns
     * false for every instance or PICO_USB_DETACH_TIMEOUT_MS passes.
     * Neither is called when the disconnect happens in any other interrupt
     * context. */
    void (*detach_begin)(void *instance);
    bool (*detach_pending)(void *instance, uint32_t elapsed_ms);
} usb_class_driver_t;

/* Register an instance. Must be called before usb_device_init(). Returns
 * false if PICO_USB_MAX_CLASS_INSTANCES is exceeded; usb_device_init() then
 * panics. */
bool usb_class_register(const usb_class_driver_t *driver, void *instance);

/* For use in control_request(): accept the request as usual, then call
 * this to reboot (as usb_device_reboot()) once its status stage has been
 * acknowledged, rather than leaving the host with a request that never
 * completed. The reboot runs in a user IRQ at the lowest priority, claimed
 * then, so the orderly disconnect still happens; the watchdog reboots into
 * the application if it does not finish. */
void usb_device_reboot_after_status(bool to_bootsel);

/* Register a string for use in a descriptor; returns its index (0 if text
 * is NULL). Call from build_descriptors(). If PICO_USB_MAX_STRINGS is
 * exceeded it returns 0 and usb_device_init() panics. */
uint8_t usb_descriptor_add_string(const char *text);

/* Helpers for writing descriptors into a buffer */
uint16_t usb_descriptor_write_interface(uint8_t *buf, uint8_t number, uint8_t alternate, uint8_t num_endpoints,
                                        uint8_t class_code, uint8_t subclass, uint8_t protocol, uint8_t string_index);

uint16_t usb_descriptor_write_endpoint(uint8_t *buf, uint8_t address, uint8_t transfer_type,
                                       uint16_t max_packet_size, uint8_t interval);

uint16_t usb_descriptor_write_interface_association(uint8_t *buf, uint8_t first_interface, uint8_t interface_count,
                                                    uint8_t class_code, uint8_t subclass, uint8_t protocol,
                                                    uint8_t string_index);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_CLASS_H */
