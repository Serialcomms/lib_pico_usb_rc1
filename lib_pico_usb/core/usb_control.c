/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Endpoint 0: the control transfer state machine.
 *
 *   SETUP -> [DATA IN packets]  -> STATUS OUT (zero-length from host)
 *            (the host may send the status before it has taken all the data)
 *   SETUP -> [DATA OUT packets] -> STATUS IN  (zero-length to host)
 *   SETUP ->                       STATUS IN
 *
 * The request handlers (standard requests in usb_requests.c, class requests
 * in the class drivers) reply with usb_control_send(), usb_control_receive()
 * or usb_control_ack(); anything else is STALLed. Endpoint 0 is single
 * buffered and both directions share the hardware buffer ep0_buf_a.
 *
 * Some requests take effect only once the host has seen their status stage
 * (SET_ADDRESS, a reboot asked for with usb_device_reboot_after_status()).
 * Their status packet is armed with LAST_BUFF, so the SIE raises
 * TRANS_COMPLETE when it goes, and the follow-up runs from that interrupt.
 * Ordinary status stages carry no check for it.
 */

#include <string.h>

#include "usb_internal.h"

typedef enum {
    STAGE_IDLE = 0,
    STAGE_DATA_IN,
    STAGE_DATA_OUT,
    STAGE_STATUS_IN,
    STAGE_STATUS_OUT,
} control_stage_t;

static struct {
    usb_setup_packet_t setup;
    control_stage_t stage;
    bool next_data1;
    bool reply_queued;              /* a handler accepted the current request */
    bool dispatching;               /* inside a request handler */
    bool status_in_deferred;        /* status IN to arm once the handler returns */
    bool status_out_deferred;       /* likewise the status OUT of a data IN stage */

    const uint8_t *in_data;
    uint16_t in_remaining;
    bool in_zero_length_needed;     /* short reply ending on a packet boundary */

    uint16_t out_expected;
    uint16_t out_received;
    usb_control_receive_callback_t out_callback;
    void *out_context;

    uint8_t buffer[PICO_USB_CONTROL_BUFFER_SIZE];
} control;

/* ------------------------------------------------------------------------- */
/* Endpoint 0 buffers                                                        */
/* ------------------------------------------------------------------------- */

static inline io_rw_16 *ep0_control(bool in) {
    return (io_rw_16 *) (in ? &usb_dpram->ep_buf_ctrl[0].in : &usb_dpram->ep_buf_ctrl[0].out);
}

static void ep0_arm(bool in, uint16_t len, bool data1, bool last) {
    io_rw_16 *reg = ep0_control(in);
    uint16_t value = (uint16_t) (len & USB_BUF_LEN_MASK);

    if (data1) {
        value |= USB_BUF_DATA1;
    }

    if (last) {
        value |= USB_BUF_LAST;
    }

    if (in) {
        value |= USB_BUF_FULL;
    }

    *reg = value;
    usb_busy_wait_cycles(USB_HW_BUFFER_CONTROL_DELAY_CYCLES);
    *reg = value | USB_BUF_AVAILABLE;
}

static uint16_t ep0_received_length(void) {
    return *ep0_control(false) & USB_BUF_LEN_MASK;
}

/* Stop whatever endpoint 0 was doing before a new SETUP. RP2040-E2: the
 * ABORT register is only usable on B2 silicon and later. */
static void ep0_abort(void) {
    uint32_t mask = USB_EP_ABORT_EP0_IN_BITS | USB_EP_ABORT_EP0_OUT_BITS;
    bool abort_available = true;

#if defined(PICO_RP2040) && PICO_RP2040
    abort_available = rp2040_chip_version() >= 2;
#endif

    if (abort_available) {
        usb_hw_set->abort = mask;
        while ((usb_hw->abort_done & mask) != mask) {
            /* a few bus cycles at most */
        }
    }

    *ep0_control(true) = 0;
    *ep0_control(false) = 0;

    /* A buffer the host took between its new SETUP and this abort has set
     * its done bit. It belongs to the abandoned transfer: left set, it
     * would be read as the first buffer of the new one. */
    usb_hw_clear->buf_status = USB_BUFF_STATUS_EP0_IN_BITS | USB_BUFF_STATUS_EP0_OUT_BITS;

    if (abort_available) {
        usb_hw_clear->abort_done = mask;
        usb_hw_clear->abort = mask;
    }
}

static bool take_data_toggle(void) {
    bool data1 = control.next_data1;
    control.next_data1 = !data1;
    return data1;
}

/* ------------------------------------------------------------------------- */
/* Replies                                                                   */
/* ------------------------------------------------------------------------- */

uint8_t *usb_control_get_buffer(void) {
    return control.buffer;
}

void usb_control_stall(void) {
    usb_hw_set->ep_stall_arm = USB_EP_STALL_ARM_EP0_IN_BITS | USB_EP_STALL_ARM_EP0_OUT_BITS;
    *ep0_control(true) = USB_BUF_STALL;
    *ep0_control(false) = USB_BUF_STALL;

    control.stage = STAGE_IDLE;
    control.status_in_deferred = false;
    control.status_out_deferred = false;
    control.reply_queued = true;        /* the request has been answered, with a STALL */
    usb_device.stats.stalls++;
}

static void send_next_in_packet(void) {
    uint16_t len = control.in_remaining;

    if (len > USB_HW_EP0_MAX_PACKET) {
        len = USB_HW_EP0_MAX_PACKET;
    }

    if (len > 0) {
        usb_dpram_write(usb_dpram->ep0_buf_a, control.in_data, len);
        control.in_data += len;
        control.in_remaining = (uint16_t) (control.in_remaining - len);
    } else {
        control.in_zero_length_needed = false;
    }

    ep0_arm(true, len, take_data_toggle(), false);
}

/* Something waits on this status stage being seen by the host */
static bool status_has_follow_up(void) {
    return usb_device.pending_address != 0 || usb_device.pending_reboot != USB_REBOOT_NONE;
}

static void arm_status_in(void) {
    ep0_arm(true, 0, true, status_has_follow_up());
}

/* Inside a handler the status IN waits until it returns: the handler may
 * still ask for a follow-up (usb_device_reboot_after_status() after
 * usb_control_ack()), which decides LAST_BUFF, and a buffer cannot be
 * changed once armed. The host is NAKed for those few microseconds. */
static void start_status_in(void) {
    control.stage = STAGE_STATUS_IN;

    if (control.dispatching) {
        control.status_in_deferred = true;
        return;
    }

    arm_status_in();
}

static void arm_status_out(void) {
    ep0_arm(false, 0, true, status_has_follow_up());
}

/* A host may end a control read before it has taken all the data, by
 * sending the status packet (USB 2.0 section 8.5.3). The status OUT is
 * therefore armed for the whole of the data stage. Armed only after the
 * last data packet, an early status would be NAKed until the host gave the
 * request up. Inside a handler it waits, as the status IN does. */
static void start_data_in(void) {
    control.stage = STAGE_DATA_IN;
    send_next_in_packet();

    if (control.dispatching) {
        control.status_out_deferred = true;
        return;
    }

    arm_status_out();
}

/* The data has all gone; the status OUT has been armed since it started */
static void start_status_out(void) {
    control.stage = STAGE_STATUS_OUT;
}

/* The status arrived with data still to send. The data packet left armed
 * must not answer the IN token of a later request. */
static void end_data_in_early(void) {
    ep0_abort();
    control.stage = STAGE_IDLE;
    usb_device.stats.control_reads_ended_early++;
}

static void receive_next_out_packet(void) {
    uint16_t len = (uint16_t) (control.out_expected - control.out_received);

    if (len > USB_HW_EP0_MAX_PACKET) {
        len = USB_HW_EP0_MAX_PACKET;
    }

    ep0_arm(false, len, take_data_toggle(), false);
}

/* The host runs the data stage the way its SETUP packet said, whatever the
 * request was. A handler that answers the other way - data sent where the
 * host is about to send, or the reverse - would arm the wrong endpoint and
 * leave the host's packets unanswered until it gave up, so such a request
 * is refused. With wLength zero there is no data stage and the direction
 * bit means nothing (USB 2.0 section 9.3.1). */
static bool data_stage_is(bool in) {
    return control.setup.wLength == 0 || usb_setup_is_in(&control.setup) == in;
}

void usb_control_send(const void *data, uint16_t len) {
    uint16_t requested = control.setup.wLength;

    if (!data_stage_is(true)) {
        usb_control_stall();
        return;
    }

    control.reply_queued = true;

    if (requested == 0) {
        start_status_in();
        return;
    }

    if (len > requested) {
        len = requested;
    }

    /* memmove: a class may build its reply at an offset inside the buffer
     * from usb_control_get_buffer(), so the two can overlap */
    if (len <= sizeof(control.buffer) && data != control.buffer) {
        memmove(control.buffer, data, len);
        data = control.buffer;
    }

    control.in_data = data;
    control.in_remaining = len;

    /* A reply shorter than requested must end with a short packet, which
     * has to be an empty one if the data fills whole packets exactly */
    control.in_zero_length_needed = (len < requested) && ((len % USB_HW_EP0_MAX_PACKET) == 0);

    start_data_in();
}

void usb_control_receive(usb_control_receive_callback_t callback, void *context) {
    if (!data_stage_is(false)) {
        usb_control_stall();
        return;
    }

    control.reply_queued = true;
    control.out_expected = control.setup.wLength;
    control.out_received = 0;
    control.out_callback = callback;
    control.out_context = context;

    if (control.out_expected > sizeof(control.buffer)) {
        usb_control_stall();
        return;
    }

    if (control.out_expected == 0) {
        if (callback(context, control.buffer, 0)) {
            start_status_in();
        } else {
            usb_control_stall();
        }
        return;
    }

    control.stage = STAGE_DATA_OUT;
    receive_next_out_packet();
}

/* For a request with no data stage: one that announces data is refused */
void usb_control_ack(void) {
    if (control.setup.wLength != 0) {
        usb_control_stall();
        return;
    }

    control.reply_queued = true;
    start_status_in();
}

/* ------------------------------------------------------------------------- */
/* SETUP                                                                     */
/* ------------------------------------------------------------------------- */

static void read_setup_packet(void) {
    const volatile uint8_t *src = usb_dpram->setup_packet;
    uint8_t *dst = (uint8_t *) &control.setup;

    for (size_t i = 0; i < sizeof(control.setup); i++) {
        dst[i] = src[i];
    }
}

static void dispatch_request(void) {
    const usb_setup_packet_t *setup = &control.setup;
    bool accepted;

    control.reply_queued = false;
    control.status_in_deferred = false;
    control.status_out_deferred = false;
    control.dispatching = true;

    if (usb_setup_type(setup) == USB_REQUEST_TYPE_STANDARD) {
        accepted = usb_requests_handle_standard(setup);
    } else {
        accepted = usb_requests_dispatch_to_class(setup);
    }

    control.dispatching = false;

    if (!accepted || !control.reply_queued) {
        usb_control_stall();
        return;
    }

    if (control.status_in_deferred) {
        control.status_in_deferred = false;
        arm_status_in();
    }

    if (control.status_out_deferred) {
        control.status_out_deferred = false;
        arm_status_out();
    }
}

void usb_control_handle_setup(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_SETUP_REC_BITS;

    if (control.stage != STAGE_IDLE) {
        ep0_abort();
    }

    read_setup_packet();
    usb_device.stats.setup_packets++;

    /* A SET_ADDRESS whose status stage never completed does not take
     * effect (USB 2.0 section 9.4.6). A pending reboot stands: the host
     * asked for it. */
    usb_device.pending_address = 0;

    /* The first data packet after SETUP is DATA1 */
    control.next_data1 = true;
    control.stage = STAGE_IDLE;

    dispatch_request();
}

/* ------------------------------------------------------------------------- */
/* Buffer completions                                                        */
/* ------------------------------------------------------------------------- */

static void handle_data_in_done(void) {
    if (control.in_remaining > 0 || control.in_zero_length_needed) {
        send_next_in_packet();
    } else {
        start_status_out();
    }
}

/* The packet length the controller reports, limited to what the request
 * still has to come, so a misbehaving host cannot overrun control.buffer */
static uint16_t data_out_packet_length(void) {
    uint16_t len = ep0_received_length();
    uint16_t remaining = (uint16_t) (control.out_expected - control.out_received);

    return (len > remaining) ? remaining : len;
}

static void handle_data_out_done(void) {
    uint16_t len = data_out_packet_length();
    bool complete;

    usb_dpram_read(control.buffer + control.out_received, usb_dpram->ep0_buf_a, len);
    control.out_received = (uint16_t) (control.out_received + len);

    complete = (control.out_received >= control.out_expected) || (len < USB_HW_EP0_MAX_PACKET);

    if (!complete) {
        receive_next_out_packet();
        return;
    }

    if (control.out_callback(control.out_context, control.buffer, control.out_received)) {
        start_status_in();
    } else {
        usb_control_stall();
    }
}

void usb_control_handle_buffer_done(bool in) {
    switch (control.stage) {
        case STAGE_DATA_IN:
            if (in) {
                handle_data_in_done();
            } else {
                end_data_in_early();
            }
            break;

        case STAGE_DATA_OUT:
            if (!in) {
                handle_data_out_done();
            }
            break;

        case STAGE_STATUS_IN:
            if (in) {
                control.stage = STAGE_IDLE;
            }
            break;

        case STAGE_STATUS_OUT:
            if (!in) {
                control.stage = STAGE_IDLE;
            }
            break;

        case STAGE_IDLE:
        default:
            break;
    }
}

/* TRANS_COMPLETE: a status packet armed with LAST_BUFF has gone, so the
 * host has its answer. Only such packets raise it. */
void usb_control_handle_transaction_complete(void) {
    if (usb_device.pending_address != 0) {
        usb_device_set_address_now();
    }

    usb_reboot_status_stage_done();
}

void usb_control_reset(void) {
    memset(&control, 0, sizeof(control));
    *ep0_control(true) = 0;
    *ep0_control(false) = 0;
}
