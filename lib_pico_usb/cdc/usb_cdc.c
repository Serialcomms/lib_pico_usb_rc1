/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * CDC/ACM class driver (USB CDC 1.2 with the PSTN subclass): descriptors,
 * the class requests a serial port needs and the data path between the
 * ring buffers and the bulk endpoints.
 */

#include <string.h>

#include "usb_cdc.h"
#include "usb_class.h"
#include "usb_device.h"
#include "../core/usb_platform.h"

#if !defined(PICO_USB_HOST_TEST)
#include "pico/time.h"
#endif

#define CDC_NOTIFICATION_PACKET_SIZE    16      /* SERIAL_STATE is 10 bytes */
#define CDC_BULK_PACKET_SIZE            64
#define CDC_TX_PACKETS_IN_FLIGHT        USB_CDC_TX_PACKETS_IN_FLIGHT
#define CDC_NOTIFICATION_INTERVAL_MS    16
#define CDC_BOOTSEL_BAUD_RATE           1200

#define CDC_BCD_VERSION                 0x0120

#define IS_POWER_OF_TWO(n)              ((n) != 0 && ((n) & ((n) - 1)) == 0)

_Static_assert(IS_POWER_OF_TWO(PICO_USB_CDC_TX_BUFFER_SIZE), "PICO_USB_CDC_TX_BUFFER_SIZE must be a power of two");
_Static_assert(IS_POWER_OF_TWO(PICO_USB_CDC_RX_BUFFER_SIZE), "PICO_USB_CDC_RX_BUFFER_SIZE must be a power of two");
_Static_assert(PICO_USB_CDC_RX_BUFFER_SIZE >= CDC_BULK_PACKET_SIZE, "PICO_USB_CDC_RX_BUFFER_SIZE must hold a whole packet (64)");

/* Class-specific functional descriptor sizes (CDC 1.2 section 5.2.3) */
#define CDC_HEADER_LENGTH               5
#define CDC_CALL_MANAGEMENT_LENGTH      5
#define CDC_ACM_LENGTH                  4
#define CDC_UNION_LENGTH                5

static const usb_cdc_line_coding_t default_line_coding = {
    .dwDTERate = 115200,
    .bCharFormat = USB_CDC_STOP_BITS_1,
    .bParityType = USB_CDC_PARITY_NONE,
    .bDataBits = 8,
};

/* ------------------------------------------------------------------------- */
/* Descriptors                                                               */
/* ------------------------------------------------------------------------- */

static uint16_t write_functional_header(uint8_t *buf) {
    buf[0] = CDC_HEADER_LENGTH;
    buf[1] = USB_DESCRIPTOR_TYPE_CS_INTERFACE;
    buf[2] = USB_CDC_FUNC_HEADER;
    buf[3] = (uint8_t) CDC_BCD_VERSION;
    buf[4] = (uint8_t) (CDC_BCD_VERSION >> 8);
    return CDC_HEADER_LENGTH;
}

static uint16_t write_functional_call_management(uint8_t *buf, uint8_t data_interface) {
    buf[0] = CDC_CALL_MANAGEMENT_LENGTH;
    buf[1] = USB_DESCRIPTOR_TYPE_CS_INTERFACE;
    buf[2] = USB_CDC_FUNC_CALL_MANAGEMENT;
    buf[3] = 0;                     /* no call management over the data interface */
    buf[4] = data_interface;
    return CDC_CALL_MANAGEMENT_LENGTH;
}

static uint16_t write_functional_acm(uint8_t *buf) {
    buf[0] = CDC_ACM_LENGTH;
    buf[1] = USB_DESCRIPTOR_TYPE_CS_INTERFACE;
    buf[2] = USB_CDC_FUNC_ACM;
    buf[3] = USB_CDC_ACM_CAP_LINE_CODING | USB_CDC_ACM_CAP_SEND_BREAK;
    return CDC_ACM_LENGTH;
}

static uint16_t write_functional_union(uint8_t *buf, uint8_t comm_interface, uint8_t data_interface) {
    buf[0] = CDC_UNION_LENGTH;
    buf[1] = USB_DESCRIPTOR_TYPE_CS_INTERFACE;
    buf[2] = USB_CDC_FUNC_UNION;
    buf[3] = comm_interface;
    buf[4] = data_interface;
    return CDC_UNION_LENGTH;
}

#define CDC_DESCRIPTORS_LENGTH ( \
    sizeof(usb_interface_association_descriptor_t) + \
    sizeof(usb_interface_descriptor_t) + \
    CDC_HEADER_LENGTH + CDC_CALL_MANAGEMENT_LENGTH + CDC_ACM_LENGTH + CDC_UNION_LENGTH + \
    sizeof(usb_endpoint_descriptor_t) + \
    sizeof(usb_interface_descriptor_t) + \
    2 * sizeof(usb_endpoint_descriptor_t))

static uint16_t cdc_build_descriptors(void *instance, uint8_t *buf, uint16_t max_len, uint8_t first_interface) {
    usb_cdc_t *cdc = instance;
    uint8_t notification_number;
    uint8_t data_number;
    uint8_t name_index;
    uint16_t offset = 0;

    if (max_len < CDC_DESCRIPTORS_LENGTH) {
        return 0;
    }

    cdc->comm_interface = first_interface;
    cdc->data_interface = (uint8_t) (first_interface + 1);
    notification_number = usb_endpoint_allocate_number();
    data_number = usb_endpoint_allocate_number();

    /* No endpoint numbers left: too many class instances for the controller */
    if (notification_number == 0 || data_number == 0) {
        return 0;
    }

    cdc->notification_address = (uint8_t) (notification_number | USB_ENDPOINT_DIRECTION_IN);
    cdc->in_address = (uint8_t) (data_number | USB_ENDPOINT_DIRECTION_IN);
    cdc->out_address = (uint8_t) (usb_endpoint_number(cdc->in_address) | USB_ENDPOINT_DIRECTION_OUT);

    name_index = usb_descriptor_add_string(cdc->config.name);

    /* The association groups the two interfaces into one function, which
     * Windows needs to load usbser.sys for a composite device */
    offset = (uint16_t) (offset + usb_descriptor_write_interface_association(buf + offset, cdc->comm_interface, 2,
                                                                            USB_CLASS_CDC, USB_CDC_SUBCLASS_ACM,
                                                                            USB_CDC_PROTOCOL_NONE, name_index));

    /* Communication interface: one interrupt IN endpoint for notifications */
    offset = (uint16_t) (offset + usb_descriptor_write_interface(buf + offset, cdc->comm_interface, 0, 1,
                                                                USB_CLASS_CDC, USB_CDC_SUBCLASS_ACM,
                                                                USB_CDC_PROTOCOL_NONE, name_index));
    offset = (uint16_t) (offset + write_functional_header(buf + offset));
    offset = (uint16_t) (offset + write_functional_call_management(buf + offset, cdc->data_interface));
    offset = (uint16_t) (offset + write_functional_acm(buf + offset));
    offset = (uint16_t) (offset + write_functional_union(buf + offset, cdc->comm_interface, cdc->data_interface));
    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, cdc->notification_address,
                                                               USB_TRANSFER_TYPE_INTERRUPT,
                                                               CDC_NOTIFICATION_PACKET_SIZE,
                                                               CDC_NOTIFICATION_INTERVAL_MS));

    /* Data interface: bulk OUT and bulk IN */
    offset = (uint16_t) (offset + usb_descriptor_write_interface(buf + offset, cdc->data_interface, 0, 2,
                                                                USB_CLASS_CDC_DATA, 0, 0, 0));
    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, cdc->out_address,
                                                               USB_TRANSFER_TYPE_BULK, CDC_BULK_PACKET_SIZE, 0));
    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, cdc->in_address,
                                                               USB_TRANSFER_TYPE_BULK, CDC_BULK_PACKET_SIZE, 0));

    return offset;
}

/* ------------------------------------------------------------------------- */
/* Transmit path (interrupt side)                                            */
/* ------------------------------------------------------------------------- */

/* Bytes stay in the transmit ring until the host has taken the packet they
 * went out in. tx_in_flight[] holds the lengths of the packets handed to
 * the endpoint and not yet sent, oldest first; a halt throws those packets
 * away, and their bytes are then still here to send again. */
static uint32_t tx_bytes_in_flight(const usb_cdc_t *cdc) {
    uint32_t bytes = 0;

    for (uint8_t i = 0; i < cdc->tx_in_flight_count; i++) {
        bytes += cdc->tx_in_flight[i];
    }

    return bytes;
}

static void tx_packet_handed_over(usb_cdc_t *cdc, uint16_t len) {
    cdc->tx_in_flight[cdc->tx_in_flight_count++] = len;
}

static void tx_oldest_packet_sent(usb_cdc_t *cdc) {
    usb_ring_buffer_skip(&cdc->tx, cdc->tx_in_flight[0]);
    cdc->tx_in_flight[0] = cdc->tx_in_flight[1];
    cdc->tx_in_flight_count--;
}

/* USB 2.0 section 5.8.3 (Bulk Transfer Packet Size Constraints): a bulk
 * transfer is complete when a packet shorter than wMaxPacketSize, or a
 * zero-length packet, arrives. When the data runs out on a full-size
 * packet, send an empty one so that the host's read completes now instead
 * of waiting for more data. */
static void tx_send_zero_length_if_needed(usb_cdc_t *cdc) {
    if (cdc->tx_zero_length_needed && usb_endpoint_write(cdc->in_ep, NULL, 0)) {
        cdc->tx_zero_length_needed = false;
        tx_packet_handed_over(cdc, 0);
    }
}

static bool tx_empty_packet_in_flight(const usb_cdc_t *cdc) {
    for (uint8_t i = 0; i < cdc->tx_in_flight_count; i++) {
        if (cdc->tx_in_flight[i] == 0) {
            return true;
        }
    }

    return false;
}

/* Release the bytes of every packet the endpoint no longer has queued */
static void tx_release_sent_packets(usb_cdc_t *cdc) {
    while (cdc->tx_in_flight_count > usb_endpoint_in_packets_queued(cdc->in_ep)) {
        tx_oldest_packet_sent(cdc);
    }
}

/* The next packet's worth of bytes not yet handed to the endpoint */
static uint16_t tx_peek_unsent(const usb_cdc_t *cdc, uint8_t *packet) {
    uint8_t window[CDC_TX_PACKETS_IN_FLIGHT * CDC_BULK_PACKET_SIZE + CDC_BULK_PACKET_SIZE];
    uint32_t in_flight = tx_bytes_in_flight(cdc);
    uint32_t peeked = usb_ring_buffer_peek(&cdc->tx, window, in_flight + CDC_BULK_PACKET_SIZE);

    if (peeked <= in_flight) {
        return 0;
    }

    memcpy(packet, window + in_flight, peeked - in_flight);

    return (uint16_t) (peeked - in_flight);
}

/* Move as much of the transmit ring as there are free hardware buffers */
static void tx_fill_endpoint(usb_cdc_t *cdc) {
    uint8_t packet[CDC_BULK_PACKET_SIZE];

    tx_release_sent_packets(cdc);

    while (usb_endpoint_in_free_buffers(cdc->in_ep) > 0) {
        uint16_t len = tx_peek_unsent(cdc, packet);

        if (len == 0) {
            tx_send_zero_length_if_needed(cdc);
            break;
        }

        if (!usb_endpoint_write(cdc->in_ep, packet, len)) {
            break;
        }

        tx_packet_handed_over(cdc, len);
        cdc->tx_zero_length_needed = (len == CDC_BULK_PACKET_SIZE);
    }
}

/* A halt throws away the packets the endpoint still has queued. Their bytes
 * have not left the ring, so forgetting the packets is enough to send them
 * again once the halt is cleared. */
static void tx_halted(usb_endpoint_t *ep, void *context, bool halted) {
    (void) ep;
    usb_cdc_t *cdc = context;

    if (!halted) {
        return;
    }

    tx_release_sent_packets(cdc);

    /* An empty packet among those thrown away is still owed */
    if (tx_empty_packet_in_flight(cdc)) {
        cdc->tx_zero_length_needed = true;
    }

    cdc->tx_in_flight_count = 0;
}

static void tx_in_ready(usb_endpoint_t *ep, void *context) {
    (void) ep;
    usb_cdc_t *cdc = context;

    tx_fill_endpoint(cdc);

    if (cdc->callbacks.tx_space_available != NULL) {
        cdc->callbacks.tx_space_available(cdc);
    }
}

/* ------------------------------------------------------------------------- */
/* Receive path (interrupt side)                                             */
/* ------------------------------------------------------------------------- */

/* Accept the packet only if the whole of it fits; otherwise the endpoint
 * layer keeps it and NAKs the host until usb_cdc_read() makes room */
static bool rx_out_packet(usb_endpoint_t *ep, void *context, const uint8_t *data, uint16_t len) {
    (void) ep;
    usb_cdc_t *cdc = context;

    if (len > usb_ring_buffer_free(&cdc->rx)) {
        return false;
    }

    if (len > 0) {
        usb_ring_buffer_write(&cdc->rx, data, len);

        if (cdc->stdio_rx_available != NULL) {
            cdc->stdio_rx_available(cdc);
        }
        if (cdc->callbacks.rx_available != NULL) {
            cdc->callbacks.rx_available(cdc);
        }
    }

    return true;
}

/* ------------------------------------------------------------------------- */
/* Notifications                                                             */
/* ------------------------------------------------------------------------- */

static void notification_send_serial_state(usb_cdc_t *cdc) {
    uint8_t packet[sizeof(usb_cdc_notification_t) + 2];
    usb_cdc_notification_t header = {
        .bmRequestType = USB_REQUEST_DIRECTION_IN | USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_INTERFACE,
        .bNotification = USB_CDC_NOTIFY_SERIAL_STATE,
        .wValue = 0,
        .wIndex = cdc->comm_interface,
        .wLength = 2,
    };
    uint8_t state = cdc->serial_state;

    memcpy(packet, &header, sizeof(header));
    packet[sizeof(header)] = state;
    packet[sizeof(header) + 1] = 0;

    if (usb_endpoint_write(cdc->notification_ep, packet, sizeof(packet))) {
        cdc->serial_state_sent = state;
    }
}

/* Whether to send is decided from the state alone - requested against last
 * sent - with no separate "pending" flag: a flag written by both thread code
 * and the interrupt could be cleared by one just after the other set it,
 * losing a change until the next one */
static void notification_in_ready(usb_endpoint_t *ep, void *context) {
    (void) ep;
    usb_cdc_t *cdc = context;

    if (cdc->serial_state != cdc->serial_state_sent) {
        notification_send_serial_state(cdc);
    }
}

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

static const usb_endpoint_handler_t notification_handler = { .in_ready = notification_in_ready };
static const usb_endpoint_handler_t in_handler = { .in_ready = tx_in_ready, .halted = tx_halted };
static const usb_endpoint_handler_t out_handler = { .out_packet = rx_out_packet };

static void cdc_configured(void *instance, bool configured) {
    usb_cdc_t *cdc = instance;

    cdc->configured = false;
    cdc->detaching = false;
    cdc->line_state = 0;
    cdc->notification_ep = NULL;
    cdc->in_ep = NULL;
    cdc->out_ep = NULL;
    cdc->serial_state_sent = 0;
    cdc->tx_zero_length_needed = false;
    cdc->tx_in_flight_count = 0;
    cdc->suspended = false;

    /* The automatic modem lines follow DTR, which a new session starts
     * without: do not tell the host DCD and DSR are up from the last one */
    if (!cdc->config.manual_serial_state) {
        cdc->serial_state = 0;
    }

    if (!configured) {
        return;
    }

    /* A fresh session: anything left from before is stale. Clearing the
     * receive ring moves its read index, which belongs to the reader, so
     * this takes the lock the reader holds across a read */
    uint32_t state = usb_lock_enter();
    usb_ring_buffer_clear(&cdc->tx);
    usb_ring_buffer_clear(&cdc->rx);
    usb_lock_exit(state);

    cdc->notification_ep = usb_endpoint_open(cdc->notification_address, USB_TRANSFER_TYPE_INTERRUPT,
                                             CDC_NOTIFICATION_PACKET_SIZE, &notification_handler, cdc);
    cdc->in_ep = usb_endpoint_open(cdc->in_address, USB_TRANSFER_TYPE_BULK, CDC_BULK_PACKET_SIZE, &in_handler, cdc);
    cdc->out_ep = usb_endpoint_open(cdc->out_address, USB_TRANSFER_TYPE_BULK, CDC_BULK_PACKET_SIZE, &out_handler, cdc);

    cdc->configured = (cdc->notification_ep != NULL && cdc->in_ep != NULL && cdc->out_ep != NULL);

    if (cdc->configured && cdc->serial_state != 0) {
        notification_send_serial_state(cdc);
    }
}

/* ------------------------------------------------------------------------- */
/* Class requests                                                            */
/* ------------------------------------------------------------------------- */

static bool line_coding_is_valid(const usb_cdc_line_coding_t *coding) {
    return coding->bCharFormat <= USB_CDC_STOP_BITS_2 && coding->bParityType <= USB_CDC_PARITY_SPACE
           && (coding->bDataBits == 5 || coding->bDataBits == 6 || coding->bDataBits == 7
               || coding->bDataBits == 8 || coding->bDataBits == 16);
}

static bool set_line_coding_received(void *context, const uint8_t *data, uint16_t len) {
    usb_cdc_t *cdc = context;
    usb_cdc_line_coding_t coding;

    if (len < sizeof(coding)) {
        return false;
    }

    memcpy(&coding, data, sizeof(coding));

    if (!line_coding_is_valid(&coding)) {
        return false;
    }

    cdc->line_coding = coding;

    if (cdc->callbacks.line_coding_changed != NULL) {
        cdc->callbacks.line_coding_changed(cdc, &cdc->line_coding);
    }

    return true;
}

/* Unless the application manages the modem lines itself, show the port
 * online (DCD, DSR) exactly while the host has it open (DTR) */
static void report_online_state(usb_cdc_t *cdc) {
    if (!cdc->config.manual_serial_state) {
        usb_cdc_set_serial_state(cdc, usb_cdc_get_dtr(cdc) ? USB_CDC_SERIAL_STATE_DCD | USB_CDC_SERIAL_STATE_DSR : 0);
    }
}

/* The request is all in wValue. Sent with a data length it is refused
 * before anything changes: usb_control_ack() would stall it, but only
 * after the application had been told of a change the host sees fail. */
static bool has_no_data_stage(const usb_setup_packet_t *setup) {
    return setup->wLength == 0;
}

static bool handle_set_control_line_state(usb_cdc_t *cdc, const usb_setup_packet_t *setup) {
    uint8_t previous = cdc->line_state;
    bool dtr_changed;
    bool dtr_dropped;

    if (!has_no_data_stage(setup)) {
        return false;
    }

    cdc->line_state = (uint8_t) (setup->wValue & (USB_CDC_CONTROL_LINE_DTR | USB_CDC_CONTROL_LINE_RTS));
    usb_control_ack();

    dtr_changed = ((previous ^ cdc->line_state) & USB_CDC_CONTROL_LINE_DTR) != 0;
    dtr_dropped = dtr_changed && !(cdc->line_state & USB_CDC_CONTROL_LINE_DTR);

    if (dtr_changed) {
        report_online_state(cdc);
    }

    /* After the automatic report, so an application callback can still
     * send something else */
    if (cdc->line_state != previous && cdc->callbacks.line_state_changed != NULL) {
        cdc->callbacks.line_state_changed(cdc, usb_cdc_get_dtr(cdc), usb_cdc_get_rts(cdc));
    }

    if (dtr_dropped && cdc->config.reset_to_bootsel_on_1200_baud
        && cdc->line_coding.dwDTERate == CDC_BOOTSEL_BAUD_RATE) {
        usb_device_reboot_after_status(true);
    }

    return true;
}

static bool handle_send_break(usb_cdc_t *cdc, const usb_setup_packet_t *setup) {
    if (!has_no_data_stage(setup)) {
        return false;
    }

    usb_control_ack();

    if (cdc->callbacks.break_received != NULL) {
        cdc->callbacks.break_received(cdc, setup->wValue);
    }

    return true;
}

static bool cdc_control_request(void *instance, const usb_setup_packet_t *setup) {
    usb_cdc_t *cdc = instance;

    if (usb_setup_type(setup) != USB_REQUEST_TYPE_CLASS
        || usb_setup_recipient(setup) != USB_REQUEST_RECIPIENT_INTERFACE
        || setup->wIndex != cdc->comm_interface) {
        return false;
    }

    switch (setup->bRequest) {
        case USB_CDC_REQUEST_SET_LINE_CODING:
            if (setup->wLength < sizeof(usb_cdc_line_coding_t)) {
                return false;
            }
            usb_control_receive(set_line_coding_received, cdc);
            return true;

        case USB_CDC_REQUEST_GET_LINE_CODING:
            usb_control_send(&cdc->line_coding, sizeof(cdc->line_coding));
            return true;

        case USB_CDC_REQUEST_SET_CONTROL_LINE_STATE:
            return handle_set_control_line_state(cdc, setup);

        case USB_CDC_REQUEST_SEND_BREAK:
            return handle_send_break(cdc, setup);

        default:
            return false;
    }
}

/* A suspended host reads nothing, so the port counts as closed until it
 * resumes: writers stop waiting on a ring that cannot drain */
static void cdc_suspended(void *instance, bool suspended) {
    usb_cdc_t *cdc = instance;

    cdc->suspended = suspended;
}

/* ------------------------------------------------------------------------- */
/* Orderly disconnect                                                        */
/* ------------------------------------------------------------------------- */

/* Drop DCD and DSR, as a modem losing carrier would, whatever DTR or the
 * application say. A terminal on the host sees the line hang up. */
static void cdc_detach_begin(void *instance) {
    usb_cdc_t *cdc = instance;

    cdc->detaching = true;
    usb_endpoint_memory_barrier();
    usb_cdc_set_serial_state(cdc, 0);
}

/* Until the host has taken a SERIAL_STATE with both signals off: sent (the
 * same state-against-last-sent test as notification_in_ready()) and
 * collected (the endpoint idle again). With DTR off the port is closed, and
 * the host is not reading notifications (the 1200 baud reboot). */
static bool cdc_detach_pending(void *instance, uint32_t elapsed_ms) {
    (void) elapsed_ms;
    usb_cdc_t *cdc = instance;
    usb_endpoint_t *ep = cdc->notification_ep;  /* read once: the interrupt may clear it */

    if (ep == NULL || !cdc->configured || !usb_cdc_get_dtr(cdc)) {
        return false;
    }

    return cdc->serial_state_sent != 0 || cdc->serial_state != cdc->serial_state_sent
        || !usb_endpoint_in_is_idle(ep);
}

static const usb_class_driver_t cdc_class_driver = {
    .name = "CDC/ACM",
    .interface_count = 2,
    .build_descriptors = cdc_build_descriptors,
    .configured = cdc_configured,
    .control_request = cdc_control_request,
    .suspended = cdc_suspended,
    .detach_begin = cdc_detach_begin,
    .detach_pending = cdc_detach_pending,
};

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

static void init_ring_buffers(usb_cdc_t *cdc) {
    uint8_t *tx_storage = cdc->config.tx_storage;
    uint32_t tx_size = cdc->config.tx_size;
    uint8_t *rx_storage = cdc->config.rx_storage;
    uint32_t rx_size = cdc->config.rx_size;

    if (tx_storage == NULL) {
        tx_storage = cdc->tx_default_storage;
        tx_size = sizeof(cdc->tx_default_storage);
    }

    if (rx_storage == NULL) {
        rx_storage = cdc->rx_default_storage;
        rx_size = sizeof(cdc->rx_default_storage);
    }

    usb_ring_buffer_init(&cdc->tx, tx_storage, tx_size);
    usb_ring_buffer_init(&cdc->rx, rx_storage, rx_size);

    /* A received packet is taken only if the whole of it fits, so a ring
     * smaller than one packet would NAK the host for ever: use the
     * built-in buffer instead */
    if (usb_ring_buffer_capacity(&cdc->rx) < CDC_BULK_PACKET_SIZE || rx_size == 0) {
        usb_ring_buffer_init(&cdc->rx, cdc->rx_default_storage, sizeof(cdc->rx_default_storage));
    }
}

void usb_cdc_init(usb_cdc_t *cdc, const usb_cdc_config_t *config) {
    memset(cdc, 0, sizeof(*cdc));

    if (config != NULL) {
        cdc->config = *config;
    } else {
        cdc->config.reset_to_bootsel_on_1200_baud = PICO_USB_CDC_RESET_TO_BOOTSEL_ON_1200_BAUD;
        cdc->config.manual_serial_state = PICO_USB_CDC_MANUAL_SERIAL_STATE;
    }

    cdc->line_coding = default_line_coding;
    init_ring_buffers(cdc);
    usb_lock_init();

    usb_class_register(&cdc_class_driver, cdc);
}

void usb_cdc_set_callbacks(usb_cdc_t *cdc, const usb_cdc_callbacks_t *callbacks) {
    if (callbacks != NULL) {
        cdc->callbacks = *callbacks;
    } else {
        memset(&cdc->callbacks, 0, sizeof(cdc->callbacks));
    }
}

bool usb_cdc_connected(const usb_cdc_t *cdc) {
    return cdc->configured && !cdc->suspended && usb_cdc_get_dtr(cdc);
}

bool usb_cdc_get_dtr(const usb_cdc_t *cdc) {
    return (cdc->line_state & USB_CDC_CONTROL_LINE_DTR) != 0;
}

bool usb_cdc_get_rts(const usb_cdc_t *cdc) {
    return (cdc->line_state & USB_CDC_CONTROL_LINE_RTS) != 0;
}

const usb_cdc_line_coding_t *usb_cdc_get_line_coding(const usb_cdc_t *cdc) {
    return &cdc->line_coding;
}

/* --- receive --- */

uint32_t usb_cdc_available(const usb_cdc_t *cdc) {
    return usb_ring_buffer_count(&cdc->rx);
}

/* After a read, let the endpoint offer a packet it was holding back for
 * lack of space. This runs after every read, including one that found the
 * ring empty: with the application on the other core, the interrupt can
 * mark a packet held just after the previous read looked, and only a later
 * read is left to release it. */
static void rx_resume_if_held(usb_cdc_t *cdc) {
    usb_endpoint_t *ep = cdc->out_ep;       /* read once: the interrupt may clear it */

    /* The room just made must be visible before out_held is read: the
     * interrupt's second offer relies on the same order from its side */
    usb_endpoint_memory_barrier();

    if (ep != NULL && usb_endpoint_out_is_held(ep)
        && usb_ring_buffer_free(&cdc->rx) >= CDC_BULK_PACKET_SIZE) {
        usb_endpoint_out_resume(ep);
    }
}

/* Reads hold the lock so that the interrupt's clear on reconfiguration
 * cannot land between a look at the ring and the move of its read index */
uint32_t usb_cdc_read(usb_cdc_t *cdc, uint8_t *buf, uint32_t len) {
    uint32_t state = usb_lock_enter();
    uint32_t count = usb_ring_buffer_read(&cdc->rx, buf, len);

    usb_lock_exit(state);

    rx_resume_if_held(cdc);

    return count;
}

int usb_cdc_read_char(usb_cdc_t *cdc) {
    uint8_t c;
    uint32_t state = usb_lock_enter();
    bool got_one = usb_ring_buffer_read_byte(&cdc->rx, &c);

    usb_lock_exit(state);

    rx_resume_if_held(cdc);

    return got_one ? c : -1;
}

int usb_cdc_peek_char(const usb_cdc_t *cdc) {
    uint8_t c;
    uint32_t state = usb_lock_enter();
    bool got_one = usb_ring_buffer_peek(&cdc->rx, &c, 1) == 1;

    usb_lock_exit(state);

    return got_one ? c : -1;
}

void usb_cdc_read_flush(usb_cdc_t *cdc) {
    uint32_t state = usb_lock_enter();

    usb_ring_buffer_clear(&cdc->rx);
    usb_lock_exit(state);
    rx_resume_if_held(cdc);
}

/* --- transmit --- */

uint32_t usb_cdc_write_available(const usb_cdc_t *cdc) {
    return cdc->configured ? usb_ring_buffer_free(&cdc->tx) : 0;
}

uint32_t usb_cdc_write(usb_cdc_t *cdc, const uint8_t *buf, uint32_t len) {
    usb_endpoint_t *ep = cdc->in_ep;        /* read once: the interrupt may clear it */
    uint32_t queued;

    if (ep == NULL || !cdc->configured) {
        return 0;
    }

    /* The transmit ring has one consumer, the interrupt, but may have
     * several producers: thread code on either core, and callbacks running
     * in the interrupt (an echo, say). The lock makes each write whole. */
    uint32_t state = usb_lock_enter();
    queued = usb_ring_buffer_write(&cdc->tx, buf, len);
    usb_lock_exit(state);

    if (queued > 0) {
        /* The interrupt handler moves it to the endpoint; this works from
         * either core */
        usb_endpoint_request_service(ep);
    }

    return queued;
}

bool usb_cdc_write_char(usb_cdc_t *cdc, uint8_t c) {
    return usb_cdc_write(cdc, &c, 1) == 1;
}

uint32_t usb_cdc_write_string(usb_cdc_t *cdc, const char *s) {
    return usb_cdc_write(cdc, (const uint8_t *) s, (uint32_t) strlen(s));
}

static bool tx_is_idle(const usb_cdc_t *cdc) {
    usb_endpoint_t *ep = cdc->in_ep;        /* read once: the interrupt may clear it */

    return ep == NULL || (usb_ring_buffer_is_empty(&cdc->tx) && usb_endpoint_in_is_idle(ep));
}

bool usb_cdc_write_flush(usb_cdc_t *cdc, uint32_t timeout_ms) {
#if defined(PICO_USB_HOST_TEST)
    return cdc->configured && tx_is_idle(cdc);
#else
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);

    while (usb_cdc_connected(cdc) && !tx_is_idle(cdc)) {
        if (time_reached(deadline)) {
            return false;
        }
        tight_loop_contents();
    }

    return usb_cdc_connected(cdc);
#endif
}

/* --- modem signals --- */

/* During an orderly disconnect only "all off" is accepted. The second look
 * at detaching catches cdc_detach_begin() on the other core landing between
 * the first look and the store. */
static void serial_state_store(usb_cdc_t *cdc, uint8_t state) {
    cdc->serial_state = cdc->detaching ? 0 : state;
    usb_endpoint_memory_barrier();

    if (cdc->detaching) {
        cdc->serial_state = 0;
    }
}

void usb_cdc_set_serial_state(usb_cdc_t *cdc, uint8_t state) {
    usb_endpoint_t *ep = cdc->notification_ep;  /* read once: the interrupt may clear it */

    serial_state_store(cdc, state);
    state = cdc->serial_state;

    if (ep == NULL || !cdc->configured || state == cdc->serial_state_sent) {
        return;
    }

    /* notification_in_ready() sends it from the interrupt */
    usb_endpoint_request_service(ep);
}
