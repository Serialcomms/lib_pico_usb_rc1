/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_class.h
 *  \defgroup pico_usb_class pico_usb_class
 *  \ingroup pico_usb
 *
 * \brief Class driver interface
 *
 * A class driver is a table of callbacks plus an instance pointer; the
 * core assigns it interface numbers, asks it for its part of the
 * configuration descriptor, routes control requests to it and tells it
 * when the device is configured so it can open its endpoints.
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

/*! \brief A class driver: its callbacks and what it declares to the host
 *  \ingroup pico_usb_class
 *
 * Every callback is passed the instance pointer given to usb_class_register().
 */
typedef struct {
    const char *name;

    uint8_t interface_count;        /*!< Interfaces this instance occupies; numbered from first_interface */

    /*! \brief Write this instance's part of the configuration descriptor
     *
     * Write the interface, class-specific and endpoint descriptors (and an
     * interface association descriptor if more than one interface) into buf.
     * Use usb_endpoint_allocate_number() for endpoint numbers and
     * usb_descriptor_add_string() for any string indices.
     *
     * \param instance The instance registered
     * \param buf Where to write
     * \param max_len Room in buf, in bytes
     * \param first_interface The number of this instance's first interface
     * \return The number of bytes written, or 0 if max_len is too small
     */
    uint16_t (*build_descriptors)(void *instance, uint8_t *buf, uint16_t max_len, uint8_t first_interface);

    /*! \brief The device entered (true) or left (false) the configured state
     *
     * Open endpoints on true; on false the core has already closed them.
     */
    void (*configured)(void *instance, bool configured);

    /*! \brief Handle a control request
     *
     * A control request addressed to one of this instance's interfaces or
     * endpoints, or a class / vendor request addressed to the device.
     * Standard interface requests the driver does not handle (GET_STATUS,
     * GET/SET_INTERFACE) are handled by the core after it returns false.
     *
     * \param instance The instance registered
     * \param setup The request's SETUP packet
     * \return true if the request was accepted, having queued a reply with usb_control_send(),
     *         usb_control_receive() or usb_control_ack(), or false to STALL it
     */
    bool (*control_request)(void *instance, const usb_setup_packet_t *setup);

    void (*suspended)(void *instance, bool suspended);      /*!< Optional */
    void (*sof)(void *instance, uint16_t frame_number);     /*!< Optional */

    /*! \brief Optional: Microsoft OS descriptor compatible ID for this function
     *
     * At most 8 characters, as is ms_subcompatible_id, and truncated
     * beyond that. Windows matches a driver from these when the class
     * codes alone are not enough, which saves the host needing an INF
     * file - an NCM function declares USB_MS_OS_COMPAT_ID_NCM so that
     * Windows 10 loads UsbNcm.sys. Leave NULL for a function Windows
     * already matches, such as CDC/ACM or HID.
     */
    const char *ms_compatible_id;
    const char *ms_subcompatible_id;    /*!< Optional: the sub-compatible ID; see ms_compatible_id */

    /*! \brief Optional: start an orderly disconnect (usb_device_orderly_disconnect())
     *
     * Tells the host the function is going away - CDC drops DCD and DSR,
     * NCM reports the link down - and stops the application undoing that.
     * Called configured, not suspended, with the USB interrupt able to
     * run: in thread context, or for a reboot after a status stage in the
     * lowest-priority interrupt, which the USB interrupt preempts. Not
     * called when the disconnect happens in any other interrupt context.
     */
    void (*detach_begin)(void *instance);

    /*! \brief Optional: whether the host has yet to collect what detach_begin() sent
     *
     * Polled every millisecond after detach_begin(), until it returns
     * false for every instance or PICO_USB_DETACH_TIMEOUT_MS passes. Not
     * called when the disconnect happens in any interrupt context other
     * than the one detach_begin() allows.
     *
     * \param instance The instance registered
     * \param elapsed_ms Milliseconds since detach_begin()
     * \return true to be polled again, false once this instance is done
     */
    bool (*detach_pending)(void *instance, uint32_t elapsed_ms);
} usb_class_driver_t;

/*! \brief Register a class driver instance
 *  \ingroup pico_usb_class
 *
 * Must be called before usb_device_init().
 *
 * \param driver The driver's table; must stay valid
 * \param instance Passed to each of the driver's callbacks
 * \return false if driver is NULL or PICO_USB_MAX_CLASS_INSTANCES is exceeded; when it is exceeded,
 *         usb_device_init() then panics
 */
bool usb_class_register(const usb_class_driver_t *driver, void *instance);

/*! \brief Reboot once the current control request's status stage has been acknowledged
 *  \ingroup pico_usb_class
 *
 * For use in control_request(): accept the request as usual, then call
 * this to reboot (as usb_device_reboot()), rather than leaving the host
 * with a request that never completed. The reboot runs in a user IRQ at
 * the lowest priority, claimed then, so the orderly disconnect still
 * happens; the watchdog reboots into the application if it does not
 * finish.
 *
 * \param to_bootsel true to reboot into BOOTSEL, false into the application
 */
void usb_device_reboot_after_status(bool to_bootsel);

/*! \brief Register a string for use in a descriptor
 *  \ingroup pico_usb_class
 *
 * Call from build_descriptors().
 *
 * \param text The string; not copied, so it must stay valid. May be NULL
 * \return The string's index, or 0 if text is NULL. If PICO_USB_MAX_STRINGS is exceeded it returns 0 and
 *         usb_device_init() panics
 */
uint8_t usb_descriptor_add_string(const char *text);

/* Helpers for writing descriptors into a buffer */

/*! \brief Write an interface descriptor into a buffer
 *  \ingroup pico_usb_class
 *
 * \param buf Where to write; the caller ensures there is room
 * \param number bInterfaceNumber
 * \param alternate bAlternateSetting
 * \param num_endpoints bNumEndpoints
 * \param class_code bInterfaceClass
 * \param subclass bInterfaceSubClass
 * \param protocol bInterfaceProtocol
 * \param string_index iInterface: from usb_descriptor_add_string(), or 0 for none
 * \return The number of bytes written
 */
uint16_t usb_descriptor_write_interface(uint8_t *buf, uint8_t number, uint8_t alternate, uint8_t num_endpoints,
                                        uint8_t class_code, uint8_t subclass, uint8_t protocol, uint8_t string_index);

/*! \brief Write an endpoint descriptor into a buffer
 *  \ingroup pico_usb_class
 *
 * \param buf Where to write; the caller ensures there is room
 * \param address bEndpointAddress, including the direction bit (0x80 = IN)
 * \param transfer_type bmAttributes: one of USB_TRANSFER_TYPE_*
 * \param max_packet_size wMaxPacketSize
 * \param interval bInterval
 * \return The number of bytes written
 */
uint16_t usb_descriptor_write_endpoint(uint8_t *buf, uint8_t address, uint8_t transfer_type,
                                       uint16_t max_packet_size, uint8_t interval);

/*! \brief Write an interface association descriptor into a buffer
 *  \ingroup pico_usb_class
 *
 * \param buf Where to write; the caller ensures there is room
 * \param first_interface bFirstInterface
 * \param interface_count bInterfaceCount
 * \param class_code bFunctionClass
 * \param subclass bFunctionSubClass
 * \param protocol bFunctionProtocol
 * \param string_index iFunction: from usb_descriptor_add_string(), or 0 for none
 * \return The number of bytes written
 */
uint16_t usb_descriptor_write_interface_association(uint8_t *buf, uint8_t first_interface, uint8_t interface_count,
                                                    uint8_t class_code, uint8_t subclass, uint8_t protocol,
                                                    uint8_t string_index);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_CLASS_H */
