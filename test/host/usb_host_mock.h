/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host-side test double for the RP2040 / RP2350 USB controller.
 *
 * The core's register accesses land in RAM arrays. The simulated host
 * (sim_* functions) plays the part of the SIE: it reads the buffer control
 * words the core arms, moves packet data through the DPRAM, completes
 * buffers, raises interrupts and calls the core's interrupt handler, in the
 * same order the hardware would.
 *
 * Included by the core through usb_platform.h when PICO_USB_HOST_TEST is
 * defined.
 */

#ifndef USB_HOST_MOCK_H
#define USB_HOST_MOCK_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include <setjmp.h>

#include "hardware/structs/usb.h"
#include "hardware/structs/usb_dpram.h"

/* ---- platform services the core needs (see usb_platform.h) ---- */

void usb_memory_barrier(void);
uint32_t usb_time_us(void);
void usb_busy_wait_cycles(uint32_t cycles);
uint32_t usb_critical_enter(void);
void usb_critical_exit(uint32_t state);
void usb_lock_init(void);
uint32_t usb_lock_enter(void);
void usb_lock_exit(uint32_t state);
uint8_t usb_core_num(void);
void usb_signal_event(void);
void usb_wait_ms(uint32_t ms);
bool usb_in_interrupt(void);                   /* true in the handler and a deferred function */
void usb_platform_reboot(bool to_bootsel);     /* records the call and returns */
void usb_platform_reboot_fallback(uint32_t ms); /* records ms */
bool usb_platform_defer(void (*fn)(void));     /* fn runs as sim_run_interrupts() ends */
bool usb_platform_in_deferred(void);
void panic(const char *fmt, ...);
extern jmp_buf *sim_panic_catch;    /* set by a test that expects a panic */
extern char sim_panic_message[160];

/* ---- simulation control ---- */

/* What usb_platform_reboot() saw when it was called */
typedef struct {
    uint32_t count;
    bool to_bootsel;
    bool pullup_on;                 /* should be false: disconnected first */
    uint32_t status_in_acked;       /* sim_status_in_acked() at the time */
    uint32_t waited_ms;             /* total usb_wait_ms() so far */
    bool deferred;                  /* from a usb_platform_defer() function */
    uint32_t fallback_ms;           /* usb_platform_reboot_fallback(); 0 if never armed */
} sim_reboot_t;

const sim_reboot_t *sim_reboot(void);

/* Called on every usb_wait_ms(), so a test can play the host while thread
 * code waits for it (polling a notification endpoint, say). NULL for none;
 * sim_reset() clears it. */
typedef void (*sim_wait_hook_t)(uint32_t waited_ms);
void sim_set_wait_hook(sim_wait_hook_t hook);
uint32_t sim_status_in_acked(void);
bool sim_pullup_on(void);           /* D+ pull-up enabled: visible to the host */

typedef enum {
    SIM_OK = 0,
    SIM_STALL,          /* the device STALLed the request */
    SIM_NAK,            /* the endpoint had no buffer available */
    SIM_ERROR,          /* protocol error detected by the simulator (see sim_last_error) */
    SIM_NO_DEVICE,      /* the device's pull-up is off: nothing on the port */
} sim_result_t;

extern char sim_last_error[256];

/* Fresh controller, nothing attached */
void sim_reset(void);

/* Apply pending set / clear alias writes to the registers. Called by the
 * simulator after every core entry; tests rarely need it. */
void sim_apply_aliases(void);

/* Raise whatever interrupts are pending and run the core's handler until
 * none are left */
void sim_run_interrupts(void);

/* Bus events */
void sim_bus_reset(void);
void sim_suspend(void);
void sim_resume(void);
void sim_sof(void);
void sim_advance_time_us(uint32_t us);

/* Control transfers on endpoint 0. For IN requests the reply is copied to
 * reply (up to reply_max) and *reply_len set; for OUT requests data / len
 * is the data stage. */
sim_result_t sim_control(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                         const uint8_t *data, uint16_t wLength, uint8_t *reply, uint16_t reply_max,
                         uint16_t *reply_len);

/* SETUP only: no data or status stage follows */
sim_result_t sim_setup_only(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                            uint16_t wLength);

/* Convenience wrappers */
sim_result_t sim_control_read_ended_early(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                                          uint16_t wLength, uint8_t data_packets);
sim_result_t sim_get_descriptor(uint8_t type, uint8_t index, uint16_t wLength, uint8_t *reply, uint16_t reply_max,
                                uint16_t *reply_len);
sim_result_t sim_set_address(uint8_t address);
sim_result_t sim_set_configuration(uint8_t value);

/* Poll an IN endpoint once: if a buffer is armed, take its packet. */
sim_result_t sim_in_poll(uint8_t endpoint_number, uint8_t *packet, uint16_t *len);

/* Send one packet to an OUT endpoint. */
sim_result_t sim_out_send(uint8_t endpoint_number, const uint8_t *packet, uint16_t len);

/* Forget the data toggle and buffer selector the host expects next on one
 * endpoint number, in both directions. A real host does this to its own
 * bookkeeping after SET_INTERFACE, because selecting an alternate setting
 * resets the data toggle of every endpoint in it (USB 2.0 section 9.4.10);
 * the simulator cannot know which endpoints an interface owns, so a test
 * that switches alternate settings says so here. */
void sim_reset_endpoint_toggles(uint8_t endpoint_number);

/* The same for one direction only: after CLEAR_FEATURE(ENDPOINT_HALT) on
 * one endpoint of a pair that shares its number, as mass storage's do */
void sim_reset_endpoint_toggle(uint8_t endpoint_number, bool in);

/* Is the endpoint enabled in its endpoint control register? Lets a test
 * check that an alternate setting with no endpoints really left none open,
 * without provoking a simulated protocol error. */
bool sim_endpoint_is_open(uint8_t endpoint_number, bool in);

/* The core the code under test pretends to run on (default 0) */
void sim_set_core(uint8_t core);

/* Number of usb_signal_event() calls since sim_reset() */
uint32_t sim_events_signalled(void);

/* Called by the core in place of setting INTF: on hardware the interrupt
 * fires at once, so the mock runs the handler at once too */
void sim_interrupt_forced(void);

/* Counters for assertions */
uint32_t sim_zero_length_packets_received(void);
uint32_t sim_transactions_completed(void);  /* LAST_BUFF packets, so TRANS_COMPLETE raised */
uint8_t sim_device_address(void);

#endif /* USB_HOST_MOCK_H */
