/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Standard device requests (USB 2.0 section 9.4) and the routing of
 * class / vendor requests to the class driver that owns the addressed
 * interface or endpoint.
 */

#include <string.h>

#include "usb_internal.h"

/* ------------------------------------------------------------------------- */
/* Routing                                                                   */
/* ------------------------------------------------------------------------- */

static usb_class_instance_t *class_for_interface(uint8_t interface) {
    uint8_t owner;

    if (interface >= usb_device.interface_count) {
        return NULL;
    }

    owner = usb_device.interface_owner[interface];

    return (owner == 0xFF) ? NULL : &usb_device.classes[owner];
}

/* An endpoint belongs to the class that opened it */
static usb_class_instance_t *class_for_endpoint(uint8_t address) {
    usb_endpoint_t *ep = usb_endpoint_lookup(address);

    if (ep == NULL || !ep->open || ep->owner_class >= usb_device.class_count) {
        return NULL;
    }

    return &usb_device.classes[ep->owner_class];
}

/* current_class names the class whose callback is running, so that an
 * endpoint it opens is recorded as belonging to it. It matters here as well
 * as around configured(): a class that switches alternate settings opens
 * its endpoints from inside control_request(), and an endpoint with no
 * owner would not be offered class requests addressed to it later. */
static bool offer_to_class(usb_class_instance_t *instance, const usb_setup_packet_t *setup) {
    uint8_t previous = usb_device.current_class;
    bool accepted;

    if (instance == NULL || instance->driver->control_request == NULL) {
        return false;
    }

    usb_device.current_class = (uint8_t) (instance - usb_device.classes);
    accepted = instance->driver->control_request(instance->instance, setup);
    usb_device.current_class = previous;

    return accepted;
}

/* Class and vendor requests. Interface and endpoint recipients go to their
 * owner; device recipients are offered to every class until one accepts. */
bool usb_requests_dispatch_to_class(const usb_setup_packet_t *setup) {
    /* Microsoft OS descriptors arrive as a vendor request addressed to the
     * device and belong to the core rather than to any one class driver,
     * even though a class driver supplies the compatible ID in them */
    if (usb_setup_type(setup) == USB_REQUEST_TYPE_VENDOR && usb_ms_os_handle_vendor_request(setup)) {
        return true;
    }

    switch (usb_setup_recipient(setup)) {
        case USB_REQUEST_RECIPIENT_INTERFACE:
            return offer_to_class(class_for_interface((uint8_t) setup->wIndex), setup);

        case USB_REQUEST_RECIPIENT_ENDPOINT:
            return offer_to_class(class_for_endpoint((uint8_t) setup->wIndex), setup);

        case USB_REQUEST_RECIPIENT_DEVICE:
            for (uint8_t i = 0; i < usb_device.class_count; i++) {
                if (offer_to_class(&usb_device.classes[i], setup)) {
                    return true;
                }
            }
            return false;

        default:
            return false;
    }
}

/* ------------------------------------------------------------------------- */
/* Device requests                                                           */
/* ------------------------------------------------------------------------- */

static bool handle_get_descriptor(const usb_setup_packet_t *setup) {
    uint8_t type = (uint8_t) (setup->wValue >> 8);
    uint8_t index = (uint8_t) setup->wValue;
    const uint8_t *descriptor = NULL;
    uint16_t len = 0;

    switch (type) {
        case USB_DESCRIPTOR_TYPE_DEVICE:
            descriptor = usb_descriptors_get_device(&len);
            break;

        case USB_DESCRIPTOR_TYPE_CONFIGURATION:
            if (index == 0) {
                descriptor = usb_descriptors_get_configuration(&len);
            }
            break;

        /* Index 0xEE is not a string at all: it is where Windows looks for
         * the Microsoft OS descriptor signature */
        case USB_DESCRIPTOR_TYPE_STRING:
            descriptor = (index == USB_MS_OS_STRING_INDEX) ? usb_ms_os_get_string(&len)
                                                           : usb_descriptors_get_string(index, &len);
            break;

        /* A full-speed-only device has no high-speed qualifier, no other
         * speed configuration and (at bcdUSB 2.00) no BOS: STALL them all */
        default:
            break;
    }

    if (descriptor == NULL) {
        return false;
    }

    usb_control_send(descriptor, len);

    return true;
}

static bool handle_device_get_status(void) {
    uint16_t status = 0;

    if (usb_device.config.self_powered) {
        status |= USB_STATUS_DEVICE_SELF_POWERED;
    }

    if (usb_device.remote_wakeup_enabled) {
        status |= USB_STATUS_DEVICE_REMOTE_WAKEUP;
    }

    usb_control_send(&status, sizeof(status));

    return true;
}

static bool handle_device_feature(const usb_setup_packet_t *setup, bool set) {
    if (setup->wValue != USB_FEATURE_DEVICE_REMOTE_WAKEUP || !usb_device.config.remote_wakeup) {
        return false;
    }

    usb_device.remote_wakeup_enabled = set;
    usb_control_ack();

    return true;
}

static bool handle_set_address(const usb_setup_packet_t *setup) {
    uint8_t address = (uint8_t) (setup->wValue & 0x7F);

    if (usb_device.state == USB_DEVICE_STATE_CONFIGURED) {
        return false;
    }

    /* The new address is used only after the status stage completes */
    usb_device.pending_address = address;

    if (address == 0) {
        usb_device_set_address_now();
    }

    usb_control_ack();

    return true;
}

static bool handle_get_configuration(void) {
    uint8_t value = (usb_device.state == USB_DEVICE_STATE_CONFIGURED) ? 1 : 0;

    usb_control_send(&value, sizeof(value));

    return true;
}

static bool handle_set_configuration(const usb_setup_packet_t *setup) {
    uint8_t value = (uint8_t) setup->wValue;

    if (usb_device.state == USB_DEVICE_STATE_DEFAULT) {
        return false;
    }

    if (!usb_device_set_configuration(value)) {
        return false;
    }

    usb_control_ack();

    return true;
}

static bool handle_device_request(const usb_setup_packet_t *setup) {
    switch (setup->bRequest) {
        case USB_REQUEST_GET_STATUS:
            return handle_device_get_status();

        case USB_REQUEST_CLEAR_FEATURE:
            return handle_device_feature(setup, false);

        case USB_REQUEST_SET_FEATURE:
            return handle_device_feature(setup, true);

        case USB_REQUEST_SET_ADDRESS:
            return handle_set_address(setup);

        case USB_REQUEST_GET_DESCRIPTOR:
            return handle_get_descriptor(setup);

        case USB_REQUEST_GET_CONFIGURATION:
            return handle_get_configuration();

        case USB_REQUEST_SET_CONFIGURATION:
            return handle_set_configuration(setup);

        /* SET_DESCRIPTOR is optional and not supported */
        default:
            return false;
    }
}

/* ------------------------------------------------------------------------- */
/* Interface requests                                                        */
/* ------------------------------------------------------------------------- */

/* The interface number is the low byte of wIndex and the high byte is
 * reserved (USB 2.0 section 9.3.4). The class drivers compare the whole
 * word, so a request with the high byte set was declined by its class and
 * then answered here as if the interface had only setting 0: SET_INTERFACE
 * was acknowledged with nothing changed. */
static bool names_an_interface(const usb_setup_packet_t *setup) {
    return setup->wIndex <= 0xFF;
}

static bool handle_interface_request(const usb_setup_packet_t *setup) {
    uint8_t interface = (uint8_t) setup->wIndex;
    usb_class_instance_t *owner = class_for_interface(interface);

    if (owner == NULL || !names_an_interface(setup) || usb_device.state != USB_DEVICE_STATE_CONFIGURED) {
        return false;
    }

    /* The class driver sees interface requests first, as HID needs
     * GET_DESCRIPTOR(report) and some classes handle SET_INTERFACE */
    if (offer_to_class(owner, setup)) {
        return true;
    }

    switch (setup->bRequest) {
        case USB_REQUEST_GET_STATUS: {
            uint16_t status = 0;
            usb_control_send(&status, sizeof(status));
            return true;
        }

        case USB_REQUEST_GET_INTERFACE: {
            uint8_t alternate = 0;
            usb_control_send(&alternate, sizeof(alternate));
            return true;
        }

        case USB_REQUEST_SET_INTERFACE:
            /* Only alternate setting 0 exists */
            if (setup->wValue != 0) {
                return false;
            }
            usb_control_ack();
            return true;

        default:
            return false;
    }
}

/* ------------------------------------------------------------------------- */
/* Endpoint requests                                                         */
/* ------------------------------------------------------------------------- */

static bool handle_endpoint_request(const usb_setup_packet_t *setup) {
    uint8_t address = (uint8_t) setup->wIndex;
    usb_endpoint_t *ep = usb_endpoint_lookup(address);
    bool endpoint_zero = usb_endpoint_number(address) == 0;

    if (!endpoint_zero && (ep == NULL || !ep->open)) {
        return false;
    }

    switch (setup->bRequest) {
        case USB_REQUEST_GET_STATUS: {
            uint16_t status = (!endpoint_zero && ep->halted) ? USB_STATUS_ENDPOINT_HALT : 0;
            usb_control_send(&status, sizeof(status));
            return true;
        }

        case USB_REQUEST_CLEAR_FEATURE:
        case USB_REQUEST_SET_FEATURE:
            if (setup->wValue != USB_FEATURE_ENDPOINT_HALT) {
                return false;
            }
            if (!endpoint_zero) {
                if (setup->bRequest == USB_REQUEST_SET_FEATURE) {
                    usb_endpoint_set_halt(ep, true);
                } else {
                    usb_endpoint_handle_clear_halt(ep);
                }
            }
            usb_control_ack();
            return true;

        /* SYNCH_FRAME is for isochronous endpoints only */
        default:
            return false;
    }
}

/* ------------------------------------------------------------------------- */

/* The standard requests that change something have no data stage. One sent
 * with a length, in either direction, is refused here, before a handler
 * has acted on it: a CLEAR_FEATURE that reset an endpoint and was then
 * stalled would leave the host's data toggle a step away from the
 * device's. */
static bool has_no_data_stage(uint8_t request) {
    switch (request) {
        case USB_REQUEST_CLEAR_FEATURE:
        case USB_REQUEST_SET_FEATURE:
        case USB_REQUEST_SET_ADDRESS:
        case USB_REQUEST_SET_CONFIGURATION:
        case USB_REQUEST_SET_INTERFACE:
            return true;

        default:
            return false;
    }
}

/* Nor does any supported standard request carry data from the host
 * (SET_DESCRIPTOR, the only one that does, is not supported) */
static bool is_malformed(const usb_setup_packet_t *setup) {
    if (setup->wLength == 0) {
        return false;
    }

    return has_no_data_stage(setup->bRequest) || !usb_setup_is_in(setup);
}

bool usb_requests_handle_standard(const usb_setup_packet_t *setup) {
    if (is_malformed(setup)) {
        return false;
    }

    switch (usb_setup_recipient(setup)) {
        case USB_REQUEST_RECIPIENT_DEVICE:
            return handle_device_request(setup);

        case USB_REQUEST_RECIPIENT_INTERFACE:
            return handle_interface_request(setup);

        case USB_REQUEST_RECIPIENT_ENDPOINT:
            return handle_endpoint_request(setup);

        default:
            return false;
    }
}
