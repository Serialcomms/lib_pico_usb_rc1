/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Non-control endpoints: DPRAM allocation, buffer arming, double buffering
 * and completion handling.
 *
 * Each endpoint owns one or two 64-byte hardware buffers. The controller
 * uses them strictly alternately (0, 1, 0, 1 ...), and we track which one
 * it will complete next in next_buffer. Each buffer has its own 16-bit
 * control word, written on its own, so one buffer can be re-armed while the
 * other is still being transferred. Interrupts are raised per buffer.
 *
 * Everything here runs in the USB interrupt (directly or through a class
 * callback), so the endpoint structures need no locking, except these,
 * which thread code may call too: usb_endpoint_request_service() and
 * usb_endpoint_out_resume() (any core: they set a flag and force the
 * interrupt), usb_endpoint_write() (the interrupt's core only, with
 * interrupts masked), the read-only usb_endpoint_in_free_buffers(),
 * usb_endpoint_in_is_idle() and usb_endpoint_out_is_held(), and
 * usb_endpoint_memory_barrier().
 */

#include <string.h>

#include "usb_internal.h"

#ifndef EP_CTRL_ENABLE_BITS
#define EP_CTRL_ENABLE_BITS                 (1u << 31)
#define EP_CTRL_DOUBLE_BUFFERED_BITS        (1u << 30)
#define EP_CTRL_INTERRUPT_PER_BUFFER        (1u << 29)
#define EP_CTRL_BUFFER_TYPE_LSB             26
#endif

#define USB_DPRAM_ENDPOINT_DATA_OFFSET      0x180

/* ------------------------------------------------------------------------- */
/* Buffer control                                                            */
/* ------------------------------------------------------------------------- */

/* Hand one buffer to the controller. The control word is written twice:
 * first without AVAILABLE, then with it, with the delay the SIE needs
 * between the two (datasheet 4.1.2.5.1). */
static void buffer_arm(io_rw_16 *control, uint16_t value) {
    *control = value;
    usb_busy_wait_cycles(USB_HW_BUFFER_CONTROL_DELAY_CYCLES);
    *control = value | USB_BUF_AVAILABLE;
}

static inline io_rw_16 *buffer_control_for(usb_endpoint_t *ep, uint8_t buffer) {
    return &ep->buffer_control[buffer];
}

static inline uint8_t *dpram_for(usb_endpoint_t *ep, uint8_t buffer) {
    return ep->dpram + (buffer * USB_HW_BUFFER_SIZE);
}

static inline bool buffer_in_flight(usb_endpoint_t *ep, uint8_t buffer) {
    return (*buffer_control_for(ep, buffer) & USB_BUF_AVAILABLE) != 0;
}

/* The controller clears AVAILABLE when it has finished with a buffer, and
 * leaves FULL saying what it did: clear after sending an IN packet, set
 * after receiving an OUT packet. */
static bool buffer_transfer_done(usb_endpoint_t *ep, uint8_t buffer) {
    bool full = (*buffer_control_for(ep, buffer) & USB_BUF_FULL) != 0;

    return usb_endpoint_is_in(ep->address) ? !full : full;
}

/* A buffer this driver armed which the controller neither holds nor has
 * transferred: the write that set AVAILABLE did not take. Taken as
 * finished, an IN packet would be dropped unsent, and whatever lay in an
 * OUT buffer delivered as a packet from the host. */
static bool buffer_arm_lost(usb_endpoint_t *ep, uint8_t buffer) {
    return ep->armed[buffer] && !ep->pending[buffer]
           && !buffer_in_flight(ep, buffer) && !buffer_transfer_done(ep, buffer);
}

/* The control word still holds the length, data PID and FULL it was armed
 * with, so the buffer goes back as it was. Counted: should stay 0. */
static void buffer_arm_again(usb_endpoint_t *ep, uint8_t buffer) {
    io_rw_16 *control = buffer_control_for(ep, buffer);

    usb_device.stats.buffer_rearms++;
    buffer_arm(control, *control);
}

static bool buffer_finished(usb_endpoint_t *ep, uint8_t buffer) {
    return ep->armed[buffer] && !ep->pending[buffer]
           && !buffer_in_flight(ep, buffer) && buffer_transfer_done(ep, buffer);
}

static inline uint8_t other_buffer(usb_endpoint_t *ep, uint8_t buffer) {
    return (ep->buffer_count == 2) ? (buffer ^ 1) : buffer;
}

static uint8_t armed_count(const usb_endpoint_t *ep) {
    return (uint8_t) (ep->armed[0] + ep->armed[1]);
}

static uint16_t data_pid_bits(usb_endpoint_t *ep) {
    uint16_t bits = ep->next_data1 ? USB_BUF_DATA1 : 0;
    ep->next_data1 = !ep->next_data1;
    return bits;
}

/* The first buffer armed after the endpoint has been idle carries the
 * RESET_SELECTOR bit, so the controller starts from buffer 0 again */
static uint16_t selector_bits(usb_endpoint_t *ep, uint8_t buffer) {
    if (buffer == 0 && ep->select_buffer0) {
        ep->select_buffer0 = false;
        return USB_BUF_RESET_SELECTOR;
    }
    return 0;
}

/* Reset both buffers to empty and make the controller start from buffer 0
 * with DATA0 */
static void buffers_reset(usb_endpoint_t *ep) {
    ep->buffer_control[0] = USB_BUF_RESET_SELECTOR;
    ep->buffer_control[1] = 0;
    ep->armed[0] = false;
    ep->armed[1] = false;
    ep->pending[0] = false;
    ep->pending[1] = false;
    ep->next_buffer = 0;
    ep->next_data1 = false;
    ep->out_held = false;
    ep->out_kept = 0;
    ep->select_buffer0 = true;
}

/* ------------------------------------------------------------------------- */
/* RP2040-E15                                                                */
/* ------------------------------------------------------------------------- */

#if PICO_USB_RP2040_E15_FIX

static volatile uint32_t last_sof_time_us;

/* The last 200 us of a frame: a late IN token followed by the next SOF can
 * corrupt the handshake and hang the device state machine on a Pi 4 hub */
static bool e15_in_critical_period(void) {
    uint32_t since_sof = usb_time_us() - last_sof_time_us;
    return since_sof >= 800 && since_sof <= 998;
}

static bool e15_applies(const usb_endpoint_t *ep) {
    return ep->transfer_type == USB_TRANSFER_TYPE_BULK && usb_endpoint_is_in(ep->address);
}

static void e15_track_bulk_in_open(usb_endpoint_t *ep, bool opening) {
    if (!e15_applies(ep)) {
        return;
    }

    if (opening) {
        if (usb_device.bulk_in_open_count++ == 0) {
            usb_hw_enable_sof_interrupt(true);
        }
    } else {
        if (--usb_device.bulk_in_open_count == 0 && !usb_device.sof_callback_enabled) {
            usb_hw_enable_sof_interrupt(false);
        }
    }
}

#else

static inline bool e15_in_critical_period(void) {
    return false;
}

static inline bool e15_applies(const usb_endpoint_t *ep) {
    (void) ep;
    return false;
}

static inline void e15_track_bulk_in_open(usb_endpoint_t *ep, bool opening) {
    (void) ep;
    (void) opening;
}

#endif

/* ------------------------------------------------------------------------- */
/* Allocation                                                                */
/* ------------------------------------------------------------------------- */

usb_endpoint_t *usb_endpoint_lookup(uint8_t address) {
    uint8_t number = usb_endpoint_number(address);

    if (number == 0) {
        return NULL;
    }

    return usb_endpoint_is_in(address) ? &usb_device.endpoints_in[number] : &usb_device.endpoints_out[number];
}

uint8_t usb_endpoint_allocate_number(void) {
    if (usb_device.next_endpoint_number >= USB_HW_ENDPOINT_COUNT) {
        return 0;
    }

    return usb_device.next_endpoint_number++;
}

static uint16_t dpram_bytes_needed(uint8_t transfer_type, uint16_t max_packet_size, uint8_t buffer_count) {
    uint16_t per_buffer = USB_HW_BUFFER_SIZE;

    /* Isochronous packets may be longer than 64 bytes */
    if (transfer_type == USB_TRANSFER_TYPE_ISOCHRONOUS) {
        per_buffer = (uint16_t) ((max_packet_size + 63) & ~63);
    }

    return (uint16_t) (per_buffer * buffer_count);
}

static uint8_t *dpram_allocate(uint16_t bytes) {
    uint16_t offset = usb_device.dpram_next_offset;

    if (offset + bytes > USB_DPRAM_SIZE) {
        return NULL;
    }

    usb_device.dpram_next_offset = (uint16_t) (offset + bytes);

    return ((uint8_t *) usb_dpram) + offset;
}

static uint8_t buffer_count_for(uint8_t transfer_type) {
    if (transfer_type == USB_TRANSFER_TYPE_BULK) {
        return PICO_USB_DOUBLE_BUFFER_BULK ? 2 : 1;
    }

    if (transfer_type == USB_TRANSFER_TYPE_INTERRUPT) {
        return PICO_USB_DOUBLE_BUFFER_INTERRUPT ? 2 : 1;
    }

    return 1;
}

static void endpoint_control_write(usb_endpoint_t *ep) {
    uint32_t value = EP_CTRL_ENABLE_BITS | EP_CTRL_INTERRUPT_PER_BUFFER;

    value |= (uint32_t) ep->transfer_type << EP_CTRL_BUFFER_TYPE_LSB;
    value |= (uint32_t) (ep->dpram - (uint8_t *) usb_dpram);

    if (ep->buffer_count == 2) {
        value |= EP_CTRL_DOUBLE_BUFFERED_BITS;
    }

    *ep->endpoint_control = value;
}

/* OUT endpoints keep every free buffer armed so the host is never NAKed
 * while there is room */
static void out_arm(usb_endpoint_t *ep, uint8_t buffer) {
    uint16_t value = (uint16_t) (ep->max_packet_size & USB_BUF_LEN_MASK);

    value |= selector_bits(ep, buffer) | data_pid_bits(ep);

    ep->armed[buffer] = true;
    buffer_arm(buffer_control_for(ep, buffer), value);
}

static void out_arm_all_free(usb_endpoint_t *ep) {
    uint8_t buffer = ep->next_buffer;

    for (uint8_t i = 0; i < ep->buffer_count; i++) {
        if (!ep->armed[buffer]) {
            out_arm(ep, buffer);
        }
        buffer = other_buffer(ep, buffer);
    }
}

/* An endpoint closed and reopened within one configuration - which is what
 * switching alternate settings does - keeps the buffers it had rather than
 * taking more from the allocator, which only ever hands out new space.
 * Without this, a host cycling an interface between its alternate settings
 * (Linux does, on "ip link set up" and "down") would exhaust the DPRAM
 * after a dozen or so cycles. The cached pointer is dropped whenever the
 * allocator is wound back, so it is only ever reused for the same endpoint
 * in the same configuration. */
static uint8_t *dpram_reuse_or_allocate(usb_endpoint_t *ep, uint16_t bytes) {
    if (ep->dpram != NULL && ep->dpram_bytes == bytes) {
        return ep->dpram;
    }

    return dpram_allocate(bytes);
}

usb_endpoint_t *usb_endpoint_open(uint8_t address, uint8_t transfer_type, uint16_t max_packet_size,
                                  const usb_endpoint_handler_t *handler, void *context) {
    usb_endpoint_t *ep = usb_endpoint_lookup(address);
    uint8_t number = usb_endpoint_number(address);
    uint8_t buffer_count;
    uint16_t bytes;
    uint8_t *dpram;

    if (ep == NULL || ep->open || handler == NULL) {
        return NULL;
    }

    buffer_count = buffer_count_for(transfer_type);
    bytes = dpram_bytes_needed(transfer_type, max_packet_size, buffer_count);
    dpram = dpram_reuse_or_allocate(ep, bytes);

    if (dpram == NULL) {
        return NULL;
    }

    memset(ep, 0, sizeof(*ep));
    ep->dpram_bytes = bytes;
    ep->address = address;
    ep->transfer_type = transfer_type;
    ep->max_packet_size = max_packet_size;
    ep->buffer_count = buffer_count;
    ep->dpram = dpram;
    ep->handler = *handler;
    ep->context = context;
    ep->owner_class = usb_device.current_class;

    if (usb_endpoint_is_in(address)) {
        ep->endpoint_control = &usb_dpram->ep_ctrl[number - 1].in;
        ep->buffer_control = (io_rw_16 *) &usb_dpram->ep_buf_ctrl[number].in;
    } else {
        ep->endpoint_control = &usb_dpram->ep_ctrl[number - 1].out;
        ep->buffer_control = (io_rw_16 *) &usb_dpram->ep_buf_ctrl[number].out;
    }

    buffers_reset(ep);
    endpoint_control_write(ep);
    ep->open = true;

    e15_track_bulk_in_open(ep, true);

    if (!usb_endpoint_is_in(address)) {
        out_arm_all_free(ep);
    }

    return ep;
}

/* RP2040-E2: the ABORT register only works on B2 silicon and later */
static bool abort_usable(void) {
#if defined(PICO_RP2040) && PICO_RP2040
    return rp2040_chip_version() >= 2;
#else
    return true;
#endif
}

/* Stop any transfer the controller may still be running on this endpoint
 * and set both buffer control words to buffer_state. They are written
 * while ABORT still holds the endpoint, as ep0_abort() does: released
 * first, a buffer still marked AVAILABLE could take one more packet,
 * which would be ACKed to the host and then dropped. */
static uint32_t abort_mask(const usb_endpoint_t *ep) {
    uint8_t number = usb_endpoint_number(ep->address);

    return 1u << (number * 2 + (usb_endpoint_is_in(ep->address) ? 0 : 1));
}

/* From here until transfers_release() the controller transfers nothing on
 * this endpoint, so the buffer control words say what it finished */
static void transfers_stop(usb_endpoint_t *ep) {
    uint32_t mask = abort_mask(ep);

    if (!abort_usable()) {
        return;
    }

    usb_hw_set->abort = mask;
    while ((usb_hw->abort_done & mask) == 0) {
        /* a few bus cycles at most */
    }
}

static void transfers_release(usb_endpoint_t *ep) {
    if (!abort_usable()) {
        return;
    }

    usb_hw_clear->abort_done = abort_mask(ep);
    usb_hw_clear->abort = abort_mask(ep);
}

static void buffers_abort(usb_endpoint_t *ep, uint16_t buffer_state) {
    transfers_stop(ep);

    ep->buffer_control[0] = buffer_state;
    ep->buffer_control[1] = buffer_state;

    transfers_release(ep);
}

void usb_endpoint_close(usb_endpoint_t *ep) {
    if (ep == NULL || !ep->open) {
        return;
    }

    buffers_abort(ep, 0);
    *ep->endpoint_control = 0;
    ep->open = false;

    e15_track_bulk_in_open(ep, false);
}

/* The allocator is about to be wound back, so no endpoint may go on
 * believing it still owns the buffers it was given */
static void dpram_forget_all(void) {
    for (uint8_t number = 1; number < USB_HW_ENDPOINT_COUNT; number++) {
        usb_device.endpoints_in[number].dpram = NULL;
        usb_device.endpoints_in[number].dpram_bytes = 0;
        usb_device.endpoints_out[number].dpram = NULL;
        usb_device.endpoints_out[number].dpram_bytes = 0;
    }

    usb_device.dpram_next_offset = USB_DPRAM_ENDPOINT_DATA_OFFSET;
}

void usb_endpoint_close_all(void) {
    for (uint8_t number = 1; number < USB_HW_ENDPOINT_COUNT; number++) {
        usb_endpoint_close(&usb_device.endpoints_in[number]);
        usb_endpoint_close(&usb_device.endpoints_out[number]);
    }

    dpram_forget_all();
}

/* Bus reset: the controller has dropped everything, so just forget it */
void usb_endpoint_reset_all(void) {
    for (uint8_t number = 1; number < USB_HW_ENDPOINT_COUNT; number++) {
        usb_device.endpoints_in[number].open = false;
        usb_device.endpoints_out[number].open = false;
        usb_dpram->ep_ctrl[number - 1].in = 0;
        usb_dpram->ep_ctrl[number - 1].out = 0;
        usb_dpram->ep_buf_ctrl[number].in = 0;
        usb_dpram->ep_buf_ctrl[number].out = 0;
    }

    dpram_forget_all();

    if (usb_device.bulk_in_open_count != 0) {
        usb_device.bulk_in_open_count = 0;
        if (!usb_device.sof_callback_enabled) {
            usb_hw_enable_sof_interrupt(false);
        }
    }
}

uint8_t usb_endpoint_get_address(const usb_endpoint_t *ep) {
    return ep->address;
}

uint16_t usb_endpoint_get_max_packet_size(const usb_endpoint_t *ep) {
    return ep->max_packet_size;
}

/* ------------------------------------------------------------------------- */
/* IN                                                                        */
/* ------------------------------------------------------------------------- */

uint8_t usb_endpoint_in_free_buffers(const usb_endpoint_t *ep) {
    if (!ep->open || ep->halted) {
        return 0;
    }

    return (uint8_t) (ep->buffer_count - armed_count(ep));
}

bool usb_endpoint_in_is_idle(const usb_endpoint_t *ep) {
    return armed_count(ep) == 0;
}

uint8_t usb_endpoint_in_packets_queued(const usb_endpoint_t *ep) {
    return armed_count(ep);
}

static void in_arm(usb_endpoint_t *ep, uint8_t buffer, uint16_t len) {
    uint16_t value = (uint16_t) (len & USB_BUF_LEN_MASK) | USB_BUF_FULL;

    value |= selector_bits(ep, buffer) | data_pid_bits(ep);

    ep->armed[buffer] = true;
    buffer_arm(buffer_control_for(ep, buffer), value);
}

static bool in_queue_packet(usb_endpoint_t *ep, const uint8_t *data, uint16_t len) {
    uint8_t buffer;

    if (!ep->open || ep->halted || len > ep->max_packet_size) {
        return false;
    }

    if (armed_count(ep) >= ep->buffer_count) {
        return false;
    }

    /* With nothing in flight, start again from buffer 0 */
    if (armed_count(ep) == 0) {
        ep->next_buffer = 0;
        ep->select_buffer0 = true;
        buffer = 0;
    } else {
        buffer = other_buffer(ep, ep->next_buffer);
    }

    /* Diagnostic: the driver believes this buffer is free. If the controller
     * still has it marked available, refilling it now would send new data
     * with the old length. Counted only, so the cause can be confirmed. */
    if (buffer_in_flight(ep, buffer)) {
        usb_device.stats.in_buffer_busy++;
    }

    usb_dpram_write(dpram_for(ep, buffer), data, len);

    /* A buffer queued behind one that is held back must wait too, so that
     * packets leave in order */
    if (e15_applies(ep) && (e15_in_critical_period() || ep->pending[other_buffer(ep, buffer)])) {
        /* Hold the buffer back until the next SOF */
        ep->pending[buffer] = true;
        ep->pending_len[buffer] = len;
        ep->armed[buffer] = true;
        usb_device.stats.e15_deferrals++;
        return true;
    }

    in_arm(ep, buffer, len);

    return true;
}

/* Interrupts are masked while the endpoint state is updated, so this is
 * safe from thread code on the core that services the USB interrupt as
 * well as from inside in_ready(). Code on the other core must use
 * usb_endpoint_request_service() instead. */
bool usb_endpoint_write(usb_endpoint_t *ep, const uint8_t *data, uint16_t len) {
    uint32_t state = usb_critical_enter();
    bool queued = in_queue_packet(ep, data, len);

    usb_critical_exit(state);

    return queued;
}

/* Called from the SOF interrupt: release IN buffers held back by E15 */
void usb_endpoint_handle_sof(void) {
#if PICO_USB_RP2040_E15_FIX
    last_sof_time_us = usb_time_us();

    for (uint8_t number = 1; number < USB_HW_ENDPOINT_COUNT; number++) {
        usb_endpoint_t *ep = &usb_device.endpoints_in[number];
        uint8_t buffer = ep->next_buffer;

        if (!ep->open) {
            continue;
        }

        /* Release in hardware order so the controller sees them in sequence */
        for (uint8_t i = 0; i < ep->buffer_count; i++) {
            if (ep->pending[buffer]) {
                ep->pending[buffer] = false;
                ep->armed[buffer] = false;        /* in_arm() re-marks it */
                in_arm(ep, buffer, ep->pending_len[buffer]);
            }
            buffer = other_buffer(ep, buffer);
        }
    }
#endif
}

/* Retire every sent buffer in hardware order */
static uint8_t in_retire_sent_buffers(usb_endpoint_t *ep) {
    uint8_t retired = 0;

    while (buffer_finished(ep, ep->next_buffer)) {
        ep->armed[ep->next_buffer] = false;
        ep->next_buffer = other_buffer(ep, ep->next_buffer);
        retired++;
    }

    return retired;
}

/* An IN buffer has been sent: retire it, then let the owner refill */
static void in_handle_buffer_done(usb_endpoint_t *ep) {
    uint8_t retired = in_retire_sent_buffers(ep);

    if (buffer_arm_lost(ep, ep->next_buffer)) {
        buffer_arm_again(ep, ep->next_buffer);
    }

    if (retired > 0 && ep->handler.in_ready != NULL) {
        ep->handler.in_ready(ep, ep->context);
    }
}

void usb_endpoint_request_service(usb_endpoint_t *ep) {
    ep->service_requested = true;
    usb_memory_barrier();
    usb_hw_force_interrupt();
}

/* ------------------------------------------------------------------------- */
/* OUT                                                                       */
/* ------------------------------------------------------------------------- */

/* Length of the packet the controller put in a buffer, never more than the
 * buffer holds */
static uint16_t out_packet_length(usb_endpoint_t *ep, uint8_t buffer) {
    uint16_t len = *buffer_control_for(ep, buffer) & USB_BUF_LEN_MASK;

    return (len > USB_HW_BUFFER_SIZE) ? USB_HW_BUFFER_SIZE : len;
}

/* Double buffering assumes the controller fills the two OUT buffers in
 * strict turn, after short and zero-length packets as well. Should it ever
 * not - the buffer expected next still waiting for data while the other
 * has already been filled - the filled one holds the older packet: take
 * it next, rather than stall behind the empty buffer or, once that fills
 * too, deliver the two out of order. Counted, so that it shows if it
 * happens at all. */
static void out_resync_buffers(usb_endpoint_t *ep) {
    uint8_t expected = ep->next_buffer;
    uint8_t other = other_buffer(ep, expected);

    if (other == expected || !ep->armed[expected] || !ep->armed[other]) {
        return;
    }

    if (buffer_in_flight(ep, expected) && buffer_finished(ep, other)) {
        ep->next_buffer = other;
        usb_device.stats.out_buffer_resyncs++;
    }
}

#if defined(PICO_USB_HOST_TEST)
/* Runs between a refusal and out_held being set. The host tests use it to
 * model the reader on the other core making room in that window. */
void (*usb_endpoint_test_refusal_hook)(usb_endpoint_t *ep);

static void after_refusal(usb_endpoint_t *ep) {
    if (usb_endpoint_test_refusal_hook != NULL) {
        usb_endpoint_test_refusal_hook(ep);
    }
}
#else
static inline void after_refusal(usb_endpoint_t *ep) {
    (void) ep;
}
#endif

/* A refused packet is held, and offered once more after out_held is
 * visible. The reader may run on the other core: it makes room, then
 * checks out_held to resume the endpoint. Without the second offer, a
 * reader that made room after the refusal but checked out_held before it
 * was set would leave the endpoint held with nothing to read, and an
 * application that reads only when data is available would never read
 * again. With it, either the second offer finds the room or the reader
 * sees out_held. A refusal must therefore leave the owner able to take the
 * same packet again. */
static bool offer_packet(usb_endpoint_t *ep, const uint8_t *packet, uint16_t len) {
    if (ep->handler.out_packet(ep, ep->context, packet, len)) {
        return true;
    }

    after_refusal(ep);
    ep->out_held = true;
    usb_memory_barrier();

    if (!ep->handler.out_packet(ep, ep->context, packet, len)) {
        return false;
    }

    ep->out_held = false;
    return true;
}

/* Packets kept across a clear-halt lie in buffers 0 and 1, in the order
 * they arrived, with nothing armed. Once the owner has them all, receiving
 * starts again from buffer 0 and DATA0. */
static bool out_deliver_kept_packets(usb_endpoint_t *ep) {
    uint8_t packet[USB_HW_BUFFER_SIZE];

    while (ep->out_kept > 0) {
        uint16_t len = ep->out_kept_len[ep->out_kept_first];

        usb_dpram_read(packet, dpram_for(ep, ep->out_kept_first), len);

        if (!offer_packet(ep, packet, len)) {
            return false;
        }

        ep->out_kept--;
        ep->out_kept_first++;
    }

    if (!ep->halted) {
        out_arm_all_free(ep);
    }

    return true;
}

/* Deliver each received packet to the owner in order, copied out of the
 * DPRAM first so that owners may use memcpy() on it. A packet the owner
 * refuses stays in its buffer, the controller NAKs further packets for
 * that buffer, and delivery resumes from the same packet later. */
static void out_deliver_packets(usb_endpoint_t *ep) {
    uint8_t packet[USB_HW_BUFFER_SIZE];

    if (ep->out_kept > 0 && !out_deliver_kept_packets(ep)) {
        return;
    }

    out_resync_buffers(ep);

    if (buffer_arm_lost(ep, ep->next_buffer)) {
        buffer_arm_again(ep, ep->next_buffer);
    }

    while (buffer_finished(ep, ep->next_buffer)) {
        uint8_t buffer = ep->next_buffer;
        uint16_t len = out_packet_length(ep, buffer);

        usb_dpram_read(packet, dpram_for(ep, buffer), len);

        if (!offer_packet(ep, packet, len)) {
            return;
        }

        ep->armed[buffer] = false;
        ep->next_buffer = other_buffer(ep, buffer);

        if (!ep->halted) {
            out_arm(ep, buffer);
        }
    }
}

static void out_handle_buffer_done(usb_endpoint_t *ep) {
    if (!ep->out_held) {
        out_deliver_packets(ep);
    }
}

bool usb_endpoint_out_is_held(const usb_endpoint_t *ep) {
    return ep->out_held;
}

void usb_endpoint_out_resume(usb_endpoint_t *ep) {
    ep->resume_requested = true;
    usb_memory_barrier();
    usb_hw_force_interrupt();
}

/* usb_memory_barrier() lives in the internal usb_platform.h, where it is an
 * inline wrapper round __dmb(); this hands it to the class drivers, which
 * see only the public headers */
void usb_endpoint_memory_barrier(void) {
    usb_memory_barrier();
}

/* ------------------------------------------------------------------------- */
/* Interrupt entry points                                                    */
/* ------------------------------------------------------------------------- */

void usb_endpoint_handle_buffer_done(uint8_t endpoint_number, bool in) {
    usb_endpoint_t *ep = in ? &usb_device.endpoints_in[endpoint_number] : &usb_device.endpoints_out[endpoint_number];

    if (!ep->open) {
        return;
    }

    if (in) {
        in_handle_buffer_done(ep);
    } else {
        out_handle_buffer_done(ep);
    }
}

/* Work handed over from thread context with usb_endpoint_request_service()
 * or usb_endpoint_out_resume() */
void usb_endpoint_run_requests(void) {
    for (uint8_t number = 1; number < USB_HW_ENDPOINT_COUNT; number++) {
        usb_endpoint_t *in = &usb_device.endpoints_in[number];
        usb_endpoint_t *out = &usb_device.endpoints_out[number];

        if (in->open && in->service_requested) {
            in->service_requested = false;
            if (in->handler.in_ready != NULL) {
                in->handler.in_ready(in, in->context);
            }
        }

        if (out->open && out->resume_requested) {
            out->resume_requested = false;
            if (out->out_held) {
                out->out_held = false;
                out_deliver_packets(out);
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Halt                                                                      */
/* ------------------------------------------------------------------------- */

void usb_endpoint_set_halt(usb_endpoint_t *ep, bool halted) {
    if (ep == NULL || !ep->open || ep->halted == halted) {
        return;
    }

    ep->halted = halted;

    /* The controller is stopped and the packets it did send are retired
     * before the owner is told, so that usb_endpoint_in_packets_queued()
     * counts exactly the packets the halt is about to throw away */
    if (halted) {
        transfers_stop(ep);

        if (usb_endpoint_is_in(ep->address)) {
            in_retire_sent_buffers(ep);
        }
    }

    /* Before the buffers are emptied, so the owner can unwind whatever it
     * had in flight while the endpoint state still says why */
    if (ep->handler.halted != NULL) {
        ep->handler.halted(ep, ep->context, halted);
    }

    if (halted) {
        buffers_abort(ep, USB_BUF_STALL);
        ep->armed[0] = false;
        ep->armed[1] = false;
        ep->pending[0] = false;
        ep->pending[1] = false;
        return;
    }

    /* Leaving halt: data toggle restarts at DATA0 */
    buffers_reset(ep);

    if (usb_endpoint_is_in(ep->address)) {
        if (ep->handler.in_ready != NULL) {
            ep->handler.in_ready(ep, ep->context);
        }
    } else {
        out_arm_all_free(ep);
    }
}

/* The host was sent an ACK for every packet lying in the buffers of a held
 * endpoint, so to the host they are delivered. A clear-halt on an endpoint
 * that is not halted only puts the data toggle back; if the owner takes
 * one packet at a time (no halted() handler: nothing part-finished to
 * throw away), the packets must not go with it. After a real halt they do
 * go: whoever halted the endpoint was abandoning what it had. */
static bool out_received_packets_outlive_clear_halt(const usb_endpoint_t *ep) {
    return !usb_endpoint_is_in(ep->address) && !ep->halted && ep->out_held && ep->handler.halted == NULL;
}

/* Restart the endpoint at buffer 0 and DATA0, with the packets it had
 * received moved to the front in arrival order and nothing armed. The host
 * is NAKed until the owner resumes the endpoint and has taken them. */
static void out_restart_keeping_received_packets(usb_endpoint_t *ep) {
    uint8_t packets[2][USB_HW_BUFFER_SIZE];
    uint16_t lens[2];
    uint8_t count = 0;
    uint8_t buffer = ep->next_buffer;

    /* Kept already, and nothing has been armed since: the toggle is still
     * at DATA0 */
    if (ep->out_kept > 0) {
        return;
    }

    /* A packet arriving now is either finished and kept, or not ACKed */
    transfers_stop(ep);

    while (count < ep->buffer_count && buffer_finished(ep, buffer)) {
        lens[count] = out_packet_length(ep, buffer);
        usb_dpram_read(packets[count], dpram_for(ep, buffer), lens[count]);
        count++;
        buffer = other_buffer(ep, buffer);
    }

    buffers_abort(ep, 0);
    buffers_reset(ep);

    for (uint8_t i = 0; i < count; i++) {
        usb_dpram_write(dpram_for(ep, i), packets[i], lens[i]);
        ep->out_kept_len[i] = lens[i];
    }

    ep->out_kept = count;
    ep->out_kept_first = 0;
    ep->out_held = true;
}

/* CLEAR_FEATURE(ENDPOINT_HALT) from the host. USB 2.0 section 9.4.5: the
 * data toggle goes back to DATA0 whether or not the endpoint was halted,
 * because the host resets its own (libusb_clear_halt, WinUsb_ResetPipe, the
 * Linux error recovery). A device left on DATA1 would see its next packet
 * dropped as a duplicate in one direction or the other. For an endpoint
 * that was not halted this runs the whole halt-and-clear, so the owner
 * unwinds whatever it had in flight exactly as for a real halt. */
void usb_endpoint_handle_clear_halt(usb_endpoint_t *ep) {
    if (ep == NULL || !ep->open) {
        return;
    }

    if (out_received_packets_outlive_clear_halt(ep)) {
        out_restart_keeping_received_packets(ep);
        return;
    }

    if (!ep->halted) {
        usb_endpoint_set_halt(ep, true);
    }

    usb_endpoint_set_halt(ep, false);
}

bool usb_endpoint_is_halted(const usb_endpoint_t *ep) {
    return ep->halted;
}
