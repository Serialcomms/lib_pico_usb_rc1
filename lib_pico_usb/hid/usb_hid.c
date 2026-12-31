/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * HID class driver (Device Class Definition for HID 1.11): descriptors,
 * the six class requests, and input / output reports over the interrupt
 * endpoints.
 */

#include <string.h>

#include "usb_hid.h"
#include "usb_class.h"
#include "usb_device.h"
#include "../core/usb_platform.h"

/* GET_REPORT is built in, and SET_REPORT received into, the control
 * buffer */
_Static_assert(PICO_USB_HID_MAX_REPORT_SIZE <= PICO_USB_CONTROL_BUFFER_SIZE,
               "PICO_USB_HID_MAX_REPORT_SIZE must not exceed PICO_USB_CONTROL_BUFFER_SIZE");

#define HID_BCD_VERSION             0x0111
#define HID_DEFAULT_POLL_MS         10
#define HID_MAX_PACKET_SIZE         64
#define HID_IDLE_UNIT_MS            4

/* A report handed to usb_hid_send_report() waits here until the interrupt
 * handler loads it into the endpoint, which makes the call safe from
 * either core. One slot is enough: the endpoint is single buffered and the
 * host polls once per interval. */
static struct {
    uint8_t data[HID_MAX_PACKET_SIZE];
    uint16_t len;
    volatile bool pending;
} pending_report[PICO_USB_MAX_CLASS_INSTANCES];

static uint8_t instance_index(const usb_hid_t *hid);

/* ------------------------------------------------------------------------- */
/* Descriptors                                                               */
/* ------------------------------------------------------------------------- */

static uint8_t in_packet_size(const usb_hid_t *hid) {
    uint8_t size = hid->config.in_packet_size;
    return (size == 0 || size > HID_MAX_PACKET_SIZE) ? HID_MAX_PACKET_SIZE : size;
}

static uint8_t out_packet_size(const usb_hid_t *hid) {
    uint8_t size = hid->config.out_packet_size;
    return (size == 0 || size > HID_MAX_PACKET_SIZE) ? HID_MAX_PACKET_SIZE : size;
}

static uint8_t poll_interval(const usb_hid_t *hid) {
    return hid->config.poll_interval_ms == 0 ? HID_DEFAULT_POLL_MS : hid->config.poll_interval_ms;
}

static uint8_t interface_subclass(const usb_hid_t *hid) {
    return (hid->config.boot_keyboard || hid->config.boot_mouse) ? USB_HID_SUBCLASS_BOOT : USB_HID_SUBCLASS_NONE;
}

static uint8_t interface_protocol(const usb_hid_t *hid) {
    if (hid->config.boot_keyboard) {
        return USB_HID_PROTOCOL_KEYBOARD;
    }
    if (hid->config.boot_mouse) {
        return USB_HID_PROTOCOL_MOUSE;
    }
    return USB_HID_PROTOCOL_NONE;
}

static void build_hid_descriptor(usb_hid_t *hid) {
    usb_hid_descriptor_t desc = {
        .bLength = sizeof(usb_hid_descriptor_t),
        .bDescriptorType = USB_HID_DESCRIPTOR_TYPE_HID,
        .bcdHID = HID_BCD_VERSION,
        .bCountryCode = 0,
        .bNumDescriptors = 1,
        .bReportDescriptorType = USB_HID_DESCRIPTOR_TYPE_REPORT,
        .wReportDescriptorLength = hid->config.report_descriptor_length,
    };

    memcpy(hid->hid_descriptor, &desc, sizeof(desc));
}

static uint16_t hid_build_descriptors(void *instance, uint8_t *buf, uint16_t max_len, uint8_t first_interface) {
    usb_hid_t *hid = instance;
    uint8_t endpoint_count = hid->config.output_endpoint ? 2 : 1;
    uint16_t needed = (uint16_t) (sizeof(usb_interface_descriptor_t) + sizeof(hid->hid_descriptor)
                                  + endpoint_count * sizeof(usb_endpoint_descriptor_t));
    uint16_t offset = 0;
    uint8_t number;

    if (max_len < needed) {
        return 0;
    }

    hid->interface = first_interface;
    number = usb_endpoint_allocate_number();
    hid->in_address = (uint8_t) (number | USB_ENDPOINT_DIRECTION_IN);
    hid->out_address = (uint8_t) (number | USB_ENDPOINT_DIRECTION_OUT);

    build_hid_descriptor(hid);

    offset = (uint16_t) (offset + usb_descriptor_write_interface(buf + offset, hid->interface, 0, endpoint_count,
                                                                USB_CLASS_HID, interface_subclass(hid),
                                                                interface_protocol(hid),
                                                                usb_descriptor_add_string(hid->config.name)));

    memcpy(buf + offset, hid->hid_descriptor, sizeof(hid->hid_descriptor));
    offset = (uint16_t) (offset + sizeof(hid->hid_descriptor));

    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, hid->in_address,
                                                               USB_TRANSFER_TYPE_INTERRUPT, in_packet_size(hid),
                                                               poll_interval(hid)));

    if (hid->config.output_endpoint) {
        offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, hid->out_address,
                                                                   USB_TRANSFER_TYPE_INTERRUPT, out_packet_size(hid),
                                                                   poll_interval(hid)));
    }

    return offset;
}

/* ------------------------------------------------------------------------- */
/* Endpoints                                                                 */
/* ------------------------------------------------------------------------- */

static void in_ready(usb_endpoint_t *ep, void *context) {
    usb_hid_t *hid = context;
    uint8_t index = instance_index(hid);

    if (pending_report[index].pending) {
        /* The flag before the report it guards, for a sender on the other
         * core */
        usb_memory_barrier();
        if (usb_endpoint_write(ep, pending_report[index].data, pending_report[index].len)) {
            pending_report[index].pending = false;
        }
        return;
    }

    if (hid->callbacks.report_sent != NULL) {
        hid->callbacks.report_sent(hid);
    }
}

/* Output report from the host: strip the report id if the descriptor uses them */
static bool out_packet(usb_endpoint_t *ep, void *context, const uint8_t *data, uint16_t len) {
    (void) ep;
    usb_hid_t *hid = context;
    uint8_t report_id = 0;

    if (len == 0 || hid->callbacks.set_report == NULL) {
        return true;
    }

    if (hid->config.use_report_ids) {
        report_id = data[0];
        data++;
        len--;
    }

    hid->callbacks.set_report(hid, report_id, USB_HID_REPORT_TYPE_OUTPUT, data, len);

    return true;
}

static const usb_endpoint_handler_t in_handler = { .in_ready = in_ready };
static const usb_endpoint_handler_t out_handler = { .out_packet = out_packet };

static void hid_configured(void *instance, bool configured) {
    usb_hid_t *hid = instance;

    hid->configured = false;
    hid->in_ep = NULL;
    hid->out_ep = NULL;
    hid->protocol = USB_HID_PROTOCOL_MODE_REPORT;
    hid->idle_rate = 0;
    pending_report[instance_index(hid)].pending = false;

    if (!configured) {
        return;
    }

    hid->in_ep = usb_endpoint_open(hid->in_address, USB_TRANSFER_TYPE_INTERRUPT, in_packet_size(hid), &in_handler, hid);

    if (hid->config.output_endpoint) {
        hid->out_ep = usb_endpoint_open(hid->out_address, USB_TRANSFER_TYPE_INTERRUPT, out_packet_size(hid),
                                        &out_handler, hid);
    }

    hid->configured = (hid->in_ep != NULL) && (!hid->config.output_endpoint || hid->out_ep != NULL);
}

/* ------------------------------------------------------------------------- */
/* Requests                                                                  */
/* ------------------------------------------------------------------------- */

/* GET_DESCRIPTOR with an interface recipient: the HID and report descriptors */
static bool handle_get_descriptor(usb_hid_t *hid, const usb_setup_packet_t *setup) {
    uint8_t type = (uint8_t) (setup->wValue >> 8);

    switch (type) {
        case USB_HID_DESCRIPTOR_TYPE_HID:
            usb_control_send(hid->hid_descriptor, sizeof(hid->hid_descriptor));
            return true;

        case USB_HID_DESCRIPTOR_TYPE_REPORT:
            usb_control_send(hid->config.report_descriptor, hid->config.report_descriptor_length);
            return true;

        default:
            return false;
    }
}

static bool handle_standard_request(usb_hid_t *hid, const usb_setup_packet_t *setup) {
    if (setup->bRequest == USB_REQUEST_GET_DESCRIPTOR) {
        return handle_get_descriptor(hid, setup);
    }

    /* GET_STATUS, GET/SET_INTERFACE: let the core answer */
    return false;
}

/* A request that is all in wValue, sent with a data length, is refused
 * before anything changes: usb_control_ack() would stall it, but only
 * after the value was stored and the application told. */
static bool has_no_data_stage(const usb_setup_packet_t *setup) {
    return setup->wLength == 0;
}

/* The host is about to send data, not read it: the reply would be stalled,
 * so the application is not asked for a report nobody will receive */
static bool host_sends_data(const usb_setup_packet_t *setup) {
    return setup->wLength != 0 && !usb_setup_is_in(setup);
}

static bool handle_get_report(usb_hid_t *hid, const usb_setup_packet_t *setup) {
    uint8_t report_type = (uint8_t) (setup->wValue >> 8);
    uint8_t report_id = (uint8_t) setup->wValue;
    uint8_t *buf = usb_control_get_buffer();
    uint16_t max_len = PICO_USB_HID_MAX_REPORT_SIZE;
    uint16_t len;
    uint16_t offset = 0;

    if (hid->callbacks.get_report == NULL || host_sends_data(setup)) {
        return false;
    }

    if (hid->config.use_report_ids) {
        buf[0] = report_id;
        offset = 1;
        max_len--;
    }

    len = hid->callbacks.get_report(hid, report_id, report_type, buf + offset, max_len);

    if (len == 0) {
        return false;
    }

    /* A callback that claims more than it was given room for must not
     * have the reply read past the buffer */
    if (len > max_len) {
        len = max_len;
    }

    usb_control_send(buf, (uint16_t) (len + offset));

    return true;
}

static bool set_report_received(void *context, const uint8_t *data, uint16_t len) {
    usb_hid_t *hid = context;

    /* With report ids the first byte repeats the id from wValue */
    if (hid->config.use_report_ids && len > 0) {
        data++;
        len--;
    }

    if (hid->callbacks.set_report != NULL) {
        hid->callbacks.set_report(hid, hid->set_report_id, hid->set_report_type, data, len);
    }

    return true;
}

static bool handle_set_report(usb_hid_t *hid, const usb_setup_packet_t *setup) {
    if (setup->wLength > PICO_USB_HID_MAX_REPORT_SIZE) {
        return false;
    }

    hid->set_report_type = (uint8_t) (setup->wValue >> 8);
    hid->set_report_id = (uint8_t) setup->wValue;
    usb_control_receive(set_report_received, hid);

    return true;
}

static bool handle_get_idle(usb_hid_t *hid) {
    usb_control_send(&hid->idle_rate, sizeof(hid->idle_rate));
    return true;
}

/* The idle rate is stored for usb_hid_get_idle_ms(); periodic re-sending
 * of unchanged reports is left to the application */
static bool handle_set_idle(usb_hid_t *hid, const usb_setup_packet_t *setup) {
    if (!has_no_data_stage(setup)) {
        return false;
    }

    hid->idle_rate = (uint8_t) (setup->wValue >> 8);
    usb_control_ack();
    return true;
}

static bool handle_get_protocol(usb_hid_t *hid) {
    usb_control_send(&hid->protocol, sizeof(hid->protocol));
    return true;
}

static bool handle_set_protocol(usb_hid_t *hid, const usb_setup_packet_t *setup) {
    if (setup->wValue > USB_HID_PROTOCOL_MODE_REPORT || !has_no_data_stage(setup)) {
        return false;
    }

    hid->protocol = (uint8_t) setup->wValue;
    usb_control_ack();

    if (hid->callbacks.protocol_changed != NULL) {
        hid->callbacks.protocol_changed(hid, hid->protocol);
    }

    return true;
}

static bool handle_class_request(usb_hid_t *hid, const usb_setup_packet_t *setup) {
    bool boot_device = interface_subclass(hid) == USB_HID_SUBCLASS_BOOT;

    switch (setup->bRequest) {
        case USB_HID_REQUEST_GET_REPORT:
            return handle_get_report(hid, setup);

        case USB_HID_REQUEST_SET_REPORT:
            return handle_set_report(hid, setup);

        case USB_HID_REQUEST_GET_IDLE:
            return handle_get_idle(hid);

        case USB_HID_REQUEST_SET_IDLE:
            return handle_set_idle(hid, setup);

        /* Protocol requests are only required of boot devices */
        case USB_HID_REQUEST_GET_PROTOCOL:
            return boot_device && handle_get_protocol(hid);

        case USB_HID_REQUEST_SET_PROTOCOL:
            return boot_device && handle_set_protocol(hid, setup);

        default:
            return false;
    }
}

static bool hid_control_request(void *instance, const usb_setup_packet_t *setup) {
    usb_hid_t *hid = instance;

    if (usb_setup_recipient(setup) != USB_REQUEST_RECIPIENT_INTERFACE || setup->wIndex != hid->interface) {
        return false;
    }

    switch (usb_setup_type(setup)) {
        case USB_REQUEST_TYPE_STANDARD:
            return handle_standard_request(hid, setup);

        case USB_REQUEST_TYPE_CLASS:
            return handle_class_request(hid, setup);

        default:
            return false;
    }
}

static const usb_class_driver_t hid_class_driver = {
    .name = "HID",
    .interface_count = 1,
    .build_descriptors = hid_build_descriptors,
    .configured = hid_configured,
    .control_request = hid_control_request,
};

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

static usb_hid_t *instances[PICO_USB_MAX_CLASS_INSTANCES];
static uint8_t instance_count;

static uint8_t instance_index(const usb_hid_t *hid) {
    for (uint8_t i = 0; i < instance_count; i++) {
        if (instances[i] == hid) {
            return i;
        }
    }
    return 0;
}

/* Give a (re-)initialised instance a slot in the pending report table */
static bool remember_instance(usb_hid_t *hid) {
    for (uint8_t i = 0; i < instance_count; i++) {
        if (instances[i] == hid) {
            return true;
        }
    }

    if (instance_count >= PICO_USB_MAX_CLASS_INSTANCES) {
        return false;
    }

    instances[instance_count++] = hid;

    return true;
}

void usb_hid_init(usb_hid_t *hid, const usb_hid_config_t *config) {
    memset(hid, 0, sizeof(*hid));
    hid->config = *config;
    hid->protocol = USB_HID_PROTOCOL_MODE_REPORT;
    usb_lock_init();

    /* As the core does for the class table: a device that enumerates
     * without one of its functions looks like a host fault */
    if (!remember_instance(hid)) {
        panic("lib_pico_usb: too many HID instances (see PICO_USB_MAX_CLASS_INSTANCES)");
    }

    pending_report[instance_index(hid)].pending = false;
    usb_class_register(&hid_class_driver, hid);
}

void usb_hid_set_callbacks(usb_hid_t *hid, const usb_hid_callbacks_t *callbacks) {
    if (callbacks != NULL) {
        hid->callbacks = *callbacks;
    } else {
        memset(&hid->callbacks, 0, sizeof(hid->callbacks));
    }
}

static bool endpoint_ready(const usb_hid_t *hid, usb_endpoint_t *ep) {
    return ep != NULL && hid->configured && !pending_report[instance_index(hid)].pending
           && usb_endpoint_in_free_buffers(ep) > 0;
}

bool usb_hid_ready(const usb_hid_t *hid) {
    return endpoint_ready(hid, hid->in_ep);
}

bool usb_hid_send_report(usb_hid_t *hid, uint8_t report_id, const void *report, uint16_t len) {
    usb_endpoint_t *ep = hid->in_ep;        /* read once: the interrupt may clear it */
    uint8_t index = instance_index(hid);
    uint16_t offset = hid->config.use_report_ids ? 1 : 0;

    uint32_t state;

    if (len + offset > in_packet_size(hid)) {
        return false;
    }

    /* Check and claim the slot as one step, so that two senders (thread
     * code on either core, or a callback) cannot both find it free and
     * write over each other's report. Unlocking orders the copy before the
     * flag for the interrupt on the other core. */
    state = usb_lock_enter();

    if (!endpoint_ready(hid, ep)) {
        usb_lock_exit(state);
        return false;
    }

    if (offset != 0) {
        pending_report[index].data[0] = report_id;
    }

    memcpy(pending_report[index].data + offset, report, len);
    pending_report[index].len = (uint16_t) (len + offset);
    usb_memory_barrier();
    pending_report[index].pending = true;

    usb_lock_exit(state);

    /* in_ready() loads it into the endpoint from the interrupt */
    usb_endpoint_request_service(ep);

    return true;
}

uint8_t usb_hid_get_protocol(const usb_hid_t *hid) {
    return hid->protocol;
}

uint16_t usb_hid_get_idle_ms(const usb_hid_t *hid) {
    return (uint16_t) (hid->idle_rate * HID_IDLE_UNIT_MS);
}
