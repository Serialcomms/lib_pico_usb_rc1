/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host-side simulation of the USB controller and of a USB host, used to
 * drive the device core through enumeration and data transfer on a PC.
 * See usb_host_mock.h.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <stdarg.h>

#include "usb_host_mock.h"
#include "usb_internal.h"

/* Register block, then set alias at +0x2000 and clear alias at +0x3000 */
uint8_t mock_usb_regs[0x4000];
uint8_t mock_usb_dpram[0x4000];

char sim_last_error[256];

static struct {
    uint32_t time_us;
    bool sof_pending;
    uint16_t frame;
    uint32_t zero_length_packets;
    uint8_t next_buffer_in[16];     /* the SIE's buffer selector per endpoint */
    uint8_t next_buffer_out[16];
    bool expect_data1_in[16];       /* data toggle the host expects next */
    bool expect_data1_out[16];
    uint32_t status_in_acked;       /* control status stages the host has seen */
    sim_reboot_t reboot;
    sim_wait_hook_t wait_hook;
    uint32_t transactions_completed;    /* TRANS_COMPLETE raised */
    void (*deferred)(void);         /* usb_platform_defer(), not yet run */
    bool in_deferred;
} sim;

/* ------------------------------------------------------------------------- */
/* Platform services                                                         */
/* ------------------------------------------------------------------------- */

void usb_memory_barrier(void) {
}

/* sim_reset() clears the per-test counter. This base carries the elapsed
 * time across resets so that the clock only ever moves forwards - a
 * deadline held from an earlier test is never left far in the future -
 * while each test still starts its own counter at zero. */
static uint32_t sim_time_base_us;

uint32_t usb_time_us(void) {
    return sim_time_base_us + sim.time_us;
}

void usb_busy_wait_cycles(uint32_t cycles) {
    (void) cycles;
}

void usb_wait_ms(uint32_t ms) {
    sim.reboot.waited_ms += ms;
    sim.time_us += ms * 1000u;

    if (sim.wait_hook != NULL) {
        sim.wait_hook(sim.reboot.waited_ms);
    }
}

void sim_set_wait_hook(sim_wait_hook_t hook) {
    sim.wait_hook = hook;
}

void usb_platform_reboot(bool to_bootsel) {
    sim_apply_aliases();
    sim.reboot.count++;
    sim.reboot.to_bootsel = to_bootsel;
    sim.reboot.pullup_on = (usb_hw->sie_ctrl & USB_SIE_CTRL_PULLUP_EN_BITS) != 0;
    sim.reboot.status_in_acked = sim.status_in_acked;
    sim.reboot.deferred = sim.in_deferred;
}

void usb_platform_reboot_fallback(uint32_t ms) {
    sim.reboot.fallback_ms = ms;
}

bool usb_platform_defer(void (*fn)(void)) {
    sim.deferred = fn;
    return true;
}

bool usb_platform_in_deferred(void) {
    return sim.in_deferred;
}

/* As the lowest-priority interrupt would, once the USB interrupt returns.
 * The interrupt handler can still run meanwhile, from the waits. */
static void run_deferred(void) {
    void (*fn)(void) = sim.deferred;

    if (fn == NULL || usb_in_interrupt()) {
        return;
    }

    sim.deferred = NULL;
    sim.in_deferred = true;
    fn();
    sim.in_deferred = false;
}

bool sim_pullup_on(void) {
    sim_apply_aliases();
    return (usb_hw->sie_ctrl & USB_SIE_CTRL_PULLUP_EN_BITS) != 0;
}

const sim_reboot_t *sim_reboot(void) {
    return &sim.reboot;
}

uint32_t sim_status_in_acked(void) {
    return sim.status_in_acked;
}

uint32_t usb_critical_enter(void) {
    return 0;
}

static uint8_t sim_core;
static uint32_t sim_events;

uint8_t usb_core_num(void) {
    return sim_core;
}

void usb_signal_event(void) {
    sim_events++;
}

void sim_set_core(uint8_t core) {
    sim_core = core;
}

uint32_t sim_events_signalled(void) {
    return sim_events;
}

void usb_critical_exit(uint32_t state) {
    (void) state;
}

/* One thread in the harness: the lock only has to nest correctly */
static uint32_t sim_lock_depth;

void usb_lock_init(void) {
}

uint32_t usb_lock_enter(void) {
    if (sim_lock_depth != 0) {
        panic("usb_lock_enter: lock is not recursive");
    }
    sim_lock_depth++;
    return 0;
}

void usb_lock_exit(uint32_t state) {
    (void) state;
    sim_lock_depth--;
}

/* A test that expects a panic sets this, and gets the message back through
 * longjmp() in place of the exit */
jmp_buf *sim_panic_catch;
char sim_panic_message[160];

void panic(const char *fmt, ...) {
    va_list args;

    if (sim_panic_catch != NULL) {
        va_start(args, fmt);
        vsnprintf(sim_panic_message, sizeof(sim_panic_message), fmt, args);
        va_end(args);
        longjmp(*sim_panic_catch, 1);
    }

    va_start(args, fmt);
    fprintf(stderr, "panic: ");
    vfprintf(stderr, fmt, args);
    fprintf(stderr, "\n");
    va_end(args);
    exit(2);
}

/* ------------------------------------------------------------------------- */
/* Register aliases and interrupts                                           */
/* ------------------------------------------------------------------------- */

/* Write a register the core may only read */
static uint32_t *reg_write(io_ro_32 *reg) {
    return (uint32_t *) (uintptr_t) reg;
}

static void fail(const char *fmt, ...) {
    va_list args;

    va_start(args, fmt);
    vsnprintf(sim_last_error, sizeof(sim_last_error), fmt, args);
    va_end(args);
}

static bool in_handler;

/* The deferred function runs in an interrupt too, a lower-priority one */
bool usb_in_interrupt(void) {
    return in_handler || sim.in_deferred;
}

void sim_apply_aliases(void) {
    uint32_t *regs = (uint32_t *) mock_usb_regs;
    uint32_t *set = (uint32_t *) (mock_usb_regs + MOCK_ALIAS_SET_OFFSET);
    uint32_t *clear = (uint32_t *) (mock_usb_regs + MOCK_ALIAS_CLR_OFFSET);

    for (size_t i = 0; i < MOCK_REGS_SIZE / 4; i++) {
        regs[i] |= set[i];
        regs[i] &= ~clear[i];
        set[i] = 0;
        clear[i] = 0;
    }

    /* Aborts complete instantly: the core spins on abort_done right after
     * setting abort, before any alias could be applied */
    usb_hw->abort_done = 0xFFFFFFFF;
}

static uint32_t pending_interrupts(void) {
    uint32_t status = usb_hw->sie_status;
    uint32_t intr = 0;

    if (status & USB_SIE_STATUS_TRANS_COMPLETE_BITS) intr |= USB_INTS_TRANS_COMPLETE_BITS;
    if (status & USB_SIE_STATUS_SETUP_REC_BITS)    intr |= USB_INTS_SETUP_REQ_BITS;
    if (status & USB_SIE_STATUS_BUS_RESET_BITS)    intr |= USB_INTS_BUS_RESET_BITS;
    if (status & USB_SIE_STATUS_SUSPENDED_BITS)    intr |= USB_INTS_DEV_SUSPEND_BITS;
    if (status & USB_SIE_STATUS_RESUME_BITS)       intr |= USB_INTS_DEV_RESUME_FROM_HOST_BITS;
    if (status & USB_SIE_STATUS_DATA_SEQ_ERROR_BITS) intr |= USB_INTS_ERROR_DATA_SEQ_BITS;
    if (status & USB_SIE_STATUS_CRC_ERROR_BITS)    intr |= USB_INTS_ERROR_CRC_BITS;
    if (usb_hw->buf_status != 0)                   intr |= USB_INTS_BUFF_STATUS_BITS;
    if (sim.sof_pending)                           intr |= USB_INTS_DEV_SOF_BITS;

    *reg_write(&usb_hw->intr) = intr;
    *reg_write(&usb_hw->ints) = (intr | usb_hw->intf) & usb_hw->inte;

    return usb_hw->ints;
}

void sim_run_interrupts(void) {
    int guard = 0;

    sim_apply_aliases();

    while (pending_interrupts() != 0) {
        in_handler = true;
        usb_device_irq_handler();
        in_handler = false;
        sim_apply_aliases();
        sim.sof_pending = false;

        if (++guard > 100) {
            fail("interrupt storm: ints=0x%08x sie_status=0x%08x buf_status=0x%08x",
                 usb_hw->ints, usb_hw->sie_status, usb_hw->buf_status);
            abort();
        }
    }

    run_deferred();
}

void sim_interrupt_forced(void) {
    usb_hw->intf |= USB_INTF_BUFF_STATUS_BITS;

    if (!in_handler) {
        sim_run_interrupts();
    }
}

/* ------------------------------------------------------------------------- */
/* Bus events                                                                */
/* ------------------------------------------------------------------------- */

void sim_reset(void) {
    sim_time_base_us += sim.time_us;
    sim_core = 0;
    sim_events = 0;
    memset(mock_usb_regs, 0, sizeof(mock_usb_regs));
    memset(mock_usb_dpram, 0, sizeof(mock_usb_dpram));
    memset(&sim, 0, sizeof(sim));
    sim_last_error[0] = 0;
    usb_hw->abort_done = 0xFFFFFFFF;
}

static void reset_toggles(void) {
    memset(sim.next_buffer_in, 0, sizeof(sim.next_buffer_in));
    memset(sim.next_buffer_out, 0, sizeof(sim.next_buffer_out));
    memset(sim.expect_data1_in, 0, sizeof(sim.expect_data1_in));
    memset(sim.expect_data1_out, 0, sizeof(sim.expect_data1_out));
}

void sim_bus_reset(void) {
    usb_hw->sie_status |= USB_SIE_STATUS_BUS_RESET_BITS;
    reset_toggles();
    sim_run_interrupts();
}

void sim_suspend(void) {
    usb_hw->sie_status |= USB_SIE_STATUS_SUSPENDED_BITS;
    sim_run_interrupts();
}

void sim_resume(void) {
    usb_hw->sie_status |= USB_SIE_STATUS_RESUME_BITS;
    sim_run_interrupts();
}

void sim_sof(void) {
    sim.frame = (uint16_t) ((sim.frame + 1) & USB_SOF_RD_BITS);
    *reg_write(&usb_hw->sof_rd) = sim.frame;
    sim.sof_pending = true;
    sim_run_interrupts();
}

void sim_advance_time_us(uint32_t us) {
    sim.time_us += us;
}

uint8_t sim_device_address(void) {
    return (uint8_t) (usb_hw->dev_addr_ctrl & 0x7F);
}

uint32_t sim_zero_length_packets_received(void) {
    return sim.zero_length_packets;
}

/* ------------------------------------------------------------------------- */
/* Buffers                                                                   */
/* ------------------------------------------------------------------------- */

static io_rw_16 *buffer_control(uint8_t number, bool in, uint8_t buffer) {
    io_rw_32 *word = in ? &usb_dpram->ep_buf_ctrl[number].in : &usb_dpram->ep_buf_ctrl[number].out;
    return ((io_rw_16 *) word) + buffer;
}

static uint32_t endpoint_control(uint8_t number, bool in) {
    return in ? usb_dpram->ep_ctrl[number - 1].in : usb_dpram->ep_ctrl[number - 1].out;
}

static uint8_t *buffer_data(uint8_t number, bool in, uint8_t buffer) {
    uint32_t control;

    if (number == 0) {
        return usb_dpram->ep0_buf_a;
    }

    control = endpoint_control(number, in);

    return mock_usb_dpram + (control & 0xFFFF) + buffer * 64;
}

static bool endpoint_enabled(uint8_t number, bool in) {
    return number == 0 || (endpoint_control(number, in) & (1u << 31)) != 0;
}

static bool endpoint_double_buffered(uint8_t number, bool in) {
    return number != 0 && (endpoint_control(number, in) & (1u << 30)) != 0;
}

/* Which buffer the SIE would use next, honouring RESET_SELECTOR */
static uint8_t select_buffer(uint8_t number, bool in) {
    uint8_t *next = in ? &sim.next_buffer_in[number] : &sim.next_buffer_out[number];
    io_rw_16 *control0 = buffer_control(number, in, 0);

    if (!endpoint_double_buffered(number, in)) {
        *next = 0;
    }

    if ((*control0 & USB_BUF_RESET_SELECTOR) && (*control0 & USB_BUF_AVAILABLE)) {
        *control0 &= (uint16_t) ~USB_BUF_RESET_SELECTOR;
        *next = 0;
    }

    return *next;
}

static void advance_buffer(uint8_t number, bool in, uint8_t buffer) {
    uint8_t *next = in ? &sim.next_buffer_in[number] : &sim.next_buffer_out[number];

    *next = endpoint_double_buffered(number, in) ? (uint8_t) (buffer ^ 1) : 0;
}

static bool check_toggle(uint8_t number, bool in, uint16_t control) {
    bool *expect = in ? &sim.expect_data1_in[number] : &sim.expect_data1_out[number];
    bool data1 = (control & USB_BUF_DATA1) != 0;

    if (data1 != *expect) {
        fail("endpoint %u %s: expected DATA%d, got DATA%d", number, in ? "IN" : "OUT", *expect ? 1 : 0, data1 ? 1 : 0);
        return false;
    }

    *expect = !data1;

    return true;
}

/* As the SIE: BUFF_STATUS for every buffer, TRANS_COMPLETE as well for a
 * buffer armed with LAST_BUFF */
static void complete_buffer(uint8_t number, bool in, uint16_t value) {
    usb_hw->buf_status |= 1u << (number * 2 + (in ? 0 : 1));

    if (value & USB_BUF_LAST) {
        usb_hw->sie_status |= USB_SIE_STATUS_TRANS_COMPLETE_BITS;
        sim.transactions_completed++;
    }
}

uint32_t sim_transactions_completed(void) {
    return sim.transactions_completed;
}

/* Take one packet from an IN endpoint, as the host does with an IN token */
static sim_result_t in_token(uint8_t number, uint8_t *packet, uint16_t *len) {
    uint8_t buffer;
    io_rw_16 *control;
    uint16_t value;

    if (!endpoint_enabled(number, true)) {
        fail("IN endpoint %u not enabled", number);
        return SIM_ERROR;
    }

    buffer = select_buffer(number, true);
    control = buffer_control(number, true, buffer);
    value = *control;

    if (value & USB_BUF_STALL) {
        return SIM_STALL;
    }

    if (!(value & USB_BUF_AVAILABLE)) {
        return SIM_NAK;
    }

    if (!check_toggle(number, true, value)) {
        return SIM_ERROR;
    }

    *len = value & USB_BUF_LEN_MASK;
    memcpy(packet, buffer_data(number, true, buffer), *len);

    if (*len == 0) {
        sim.zero_length_packets++;
    }

    /* Sent: the SIE clears AVAILABLE and FULL */
    *control = (uint16_t) (value & ~(USB_BUF_AVAILABLE | USB_BUF_FULL));
    advance_buffer(number, true, buffer);
    complete_buffer(number, true, value);

    return SIM_OK;
}

/* Deliver one packet to an OUT endpoint */
static sim_result_t out_token(uint8_t number, const uint8_t *packet, uint16_t len) {
    uint8_t buffer;
    io_rw_16 *control;
    uint16_t value;

    if (!endpoint_enabled(number, false)) {
        fail("OUT endpoint %u not enabled", number);
        return SIM_ERROR;
    }

    buffer = select_buffer(number, false);
    control = buffer_control(number, false, buffer);
    value = *control;

    if (value & USB_BUF_STALL) {
        return SIM_STALL;
    }

    if (!(value & USB_BUF_AVAILABLE)) {
        return SIM_NAK;
    }

    if (!check_toggle(number, false, value)) {
        return SIM_ERROR;
    }

    if (len > (value & USB_BUF_LEN_MASK)) {
        fail("OUT endpoint %u: %u byte packet into %u byte buffer", number, len, value & USB_BUF_LEN_MASK);
        return SIM_ERROR;
    }

    if (len > 0) {
        memcpy(buffer_data(number, false, buffer), packet, len);
    }

    /* Received: LEN becomes the byte count, FULL set, AVAILABLE cleared */
    *control = (uint16_t) ((value & ~(USB_BUF_LEN_MASK | USB_BUF_AVAILABLE)) | len | USB_BUF_FULL);
    advance_buffer(number, false, buffer);
    complete_buffer(number, false, value);

    return SIM_OK;
}

void sim_reset_endpoint_toggles(uint8_t endpoint_number) {
    sim.next_buffer_in[endpoint_number] = 0;
    sim.next_buffer_out[endpoint_number] = 0;
    sim.expect_data1_in[endpoint_number] = false;
    sim.expect_data1_out[endpoint_number] = false;
}

void sim_reset_endpoint_toggle(uint8_t endpoint_number, bool in) {
    if (in) {
        sim.next_buffer_in[endpoint_number] = 0;
        sim.expect_data1_in[endpoint_number] = false;
    } else {
        sim.next_buffer_out[endpoint_number] = 0;
        sim.expect_data1_out[endpoint_number] = false;
    }
}

bool sim_endpoint_is_open(uint8_t endpoint_number, bool in) {
    return endpoint_number != 0 && endpoint_enabled(endpoint_number, in);
}

sim_result_t sim_in_poll(uint8_t endpoint_number, uint8_t *packet, uint16_t *len) {
    sim_result_t result;

    sim_run_interrupts();
    result = in_token(endpoint_number, packet, len);
    sim_run_interrupts();

    return result;
}

sim_result_t sim_out_send(uint8_t endpoint_number, const uint8_t *packet, uint16_t len) {
    sim_result_t result;

    sim_run_interrupts();
    result = out_token(endpoint_number, packet, len);
    sim_run_interrupts();

    return result;
}

/* ------------------------------------------------------------------------- */
/* Control transfers                                                         */
/* ------------------------------------------------------------------------- */

static bool ep0_stalled(void) {
    uint32_t armed = usb_hw->ep_stall_arm;
    bool in = (armed & USB_EP_STALL_ARM_EP0_IN_BITS) && (*buffer_control(0, true, 0) & USB_BUF_STALL);
    bool out = (armed & USB_EP_STALL_ARM_EP0_OUT_BITS) && (*buffer_control(0, false, 0) & USB_BUF_STALL);

    return in || out;
}

static void send_setup(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength) {
    volatile uint8_t *setup = usb_dpram->setup_packet;

    setup[0] = bmRequestType;
    setup[1] = bRequest;
    setup[2] = (uint8_t) wValue;
    setup[3] = (uint8_t) (wValue >> 8);
    setup[4] = (uint8_t) wIndex;
    setup[5] = (uint8_t) (wIndex >> 8);
    setup[6] = (uint8_t) wLength;
    setup[7] = (uint8_t) (wLength >> 8);

    /* A SETUP clears a pending EP0 stall and resets both data toggles */
    usb_hw->ep_stall_arm &= ~(USB_EP_STALL_ARM_EP0_IN_BITS | USB_EP_STALL_ARM_EP0_OUT_BITS);
    sim.expect_data1_in[0] = true;
    sim.expect_data1_out[0] = true;

    usb_hw->sie_status |= USB_SIE_STATUS_SETUP_REC_BITS;
    sim_run_interrupts();
}

static sim_result_t data_in_stage(uint16_t wLength, uint8_t *reply, uint16_t reply_max, uint16_t *reply_len) {
    uint8_t packet[64];
    uint16_t total = 0;

    for (;;) {
        uint16_t len;
        sim_result_t result;

        if (ep0_stalled()) {
            return SIM_STALL;
        }

        result = in_token(0, packet, &len);

        if (result == SIM_NAK) {
            fail("control IN: no data buffer armed after %u bytes", total);
            return SIM_ERROR;
        }
        if (result != SIM_OK) {
            return result;
        }

        if (total + len > reply_max) {
            fail("control IN: reply longer than %u bytes", reply_max);
            return SIM_ERROR;
        }

        memcpy(reply + total, packet, len);
        total = (uint16_t) (total + len);
        sim_run_interrupts();

        if (len < 64 || total >= wLength) {
            break;
        }
    }

    *reply_len = total;

    return SIM_OK;
}

static sim_result_t status_out_stage(void) {
    sim_result_t result;

    if (ep0_stalled()) {
        return SIM_STALL;
    }

    result = out_token(0, NULL, 0);

    if (result == SIM_NAK) {
        fail("control: status OUT buffer not armed");
        return SIM_ERROR;
    }

    sim_run_interrupts();

    return result;
}

static sim_result_t data_out_stage(const uint8_t *data, uint16_t wLength) {
    uint16_t sent = 0;

    while (sent < wLength) {
        uint16_t chunk = (uint16_t) (wLength - sent);
        sim_result_t result;

        if (chunk > 64) {
            chunk = 64;
        }

        if (ep0_stalled()) {
            return SIM_STALL;
        }

        result = out_token(0, data + sent, chunk);

        if (result == SIM_NAK) {
            fail("control OUT: no buffer armed after %u bytes", sent);
            return SIM_ERROR;
        }
        if (result != SIM_OK) {
            return result;
        }

        sent = (uint16_t) (sent + chunk);
        sim_run_interrupts();
    }

    return SIM_OK;
}

static sim_result_t status_in_stage(void) {
    uint8_t packet[64];
    uint16_t len;
    sim_result_t result;

    if (ep0_stalled()) {
        return SIM_STALL;
    }

    result = in_token(0, packet, &len);

    if (result == SIM_NAK) {
        fail("control: status IN buffer not armed");
        return SIM_ERROR;
    }
    if (result == SIM_OK && len != 0) {
        fail("control: status IN packet has %u bytes", len);
        return SIM_ERROR;
    }

    if (result == SIM_OK) {
        sim.status_in_acked++;
    }

    sim_run_interrupts();

    return result;
}

sim_result_t sim_control(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                         const uint8_t *data, uint16_t wLength, uint8_t *reply, uint16_t reply_max,
                         uint16_t *reply_len) {
    bool in = (bmRequestType & 0x80) != 0;
    sim_result_t result;

    if (reply_len != NULL) {
        *reply_len = 0;
    }

    /* A host cannot see a device that has not raised its pull-up */
    if (!sim_pullup_on()) {
        return SIM_NO_DEVICE;
    }

    send_setup(bmRequestType, bRequest, wValue, wIndex, wLength);

    if (ep0_stalled()) {
        return SIM_STALL;
    }

    if (in && wLength > 0) {
        result = data_in_stage(wLength, reply, reply_max, reply_len);
        if (result != SIM_OK) {
            return result;
        }
        return status_out_stage();
    }

    if (!in && wLength > 0) {
        result = data_out_stage(data, wLength);
        if (result != SIM_OK) {
            return result;
        }
    }

    return status_in_stage();
}

/* A control read the host ends early: it takes data_packets packets of the
 * data stage and then sends the status */
sim_result_t sim_control_read_ended_early(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                                          uint16_t wLength, uint8_t data_packets) {
    uint8_t packet[64];
    uint16_t len;

    if (!sim_pullup_on()) {
        return SIM_NO_DEVICE;
    }

    send_setup(bmRequestType, bRequest, wValue, wIndex, wLength);

    for (uint8_t i = 0; i < data_packets; i++) {
        sim_result_t result = in_token(0, packet, &len);

        if (result != SIM_OK) {
            return result;
        }

        sim_run_interrupts();
    }

    return status_out_stage();
}

/* SETUP alone, with no data or status stage: a host that abandons the
 * request, or a test that wants to look before the status stage */
sim_result_t sim_setup_only(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                            uint16_t wLength) {
    if (!sim_pullup_on()) {
        return SIM_NO_DEVICE;
    }

    send_setup(bmRequestType, bRequest, wValue, wIndex, wLength);

    return ep0_stalled() ? SIM_STALL : SIM_OK;
}

sim_result_t sim_get_descriptor(uint8_t type, uint8_t index, uint16_t wLength, uint8_t *reply, uint16_t reply_max,
                                uint16_t *reply_len) {
    return sim_control(0x80, USB_REQUEST_GET_DESCRIPTOR, (uint16_t) ((type << 8) | index), 0, NULL, wLength,
                       reply, reply_max, reply_len);
}

sim_result_t sim_set_address(uint8_t address) {
    return sim_control(0x00, USB_REQUEST_SET_ADDRESS, address, 0, NULL, 0, NULL, 0, NULL);
}

sim_result_t sim_set_configuration(uint8_t value) {
    sim_result_t result = sim_control(0x00, USB_REQUEST_SET_CONFIGURATION, value, 0, NULL, 0, NULL, 0, NULL);

    if (result == SIM_OK) {
        /* Every data endpoint starts again from DATA0 and buffer 0 */
        reset_toggles();
        sim.expect_data1_in[0] = true;
        sim.expect_data1_out[0] = true;
    }

    return result;
}
