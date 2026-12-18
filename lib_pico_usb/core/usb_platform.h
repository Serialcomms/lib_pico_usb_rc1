/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Internal: the few platform services the core needs, so that the same core
 * sources compile on the RP2040 / RP2350 and in the host-side test harness
 * (built with -DPICO_USB_HOST_TEST, where test/usb_host_mock.c supplies the
 * register structures and these functions).
 */

#ifndef PICO_USB_PLATFORM_H
#define PICO_USB_PLATFORM_H

#include <stdint.h>
#include <stdbool.h>

#include "usb_config.h"

#if defined(PICO_USB_HOST_TEST)

#include "usb_host_mock.h"

#else /* real hardware */

#include "pico.h"
#include "hardware/structs/usb.h"
#include "hardware/structs/usb_dpram.h"
#include "hardware/regs/usb.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico/platform.h"

static inline void usb_memory_barrier(void) {
    __dmb();
}

static inline uint32_t usb_time_us(void) {
    return time_us_32();
}

static inline void usb_busy_wait_cycles(uint32_t cycles) {
    busy_wait_at_least_cycles(cycles);
}

static inline uint32_t usb_critical_enter(void) {
    return save_and_disable_interrupts();
}

static inline void usb_critical_exit(uint32_t state) {
    restore_interrupts_from_disabled(state);
}

/* Which core is running this code (0 or 1) */
static inline uint8_t usb_core_num(void) {
    return (uint8_t) get_core_num();
}

/* Wake a core sleeping in __wfe(), which a USB interrupt on the other
 * core would not otherwise do */
static inline void usb_signal_event(void) {
    __sev();
}

static inline void usb_wait_ms(uint32_t ms) {
    busy_wait_ms(ms);
}

/* A lock shared by thread code on either core and the USB interrupt, for
 * the few places where a ring buffer has more than one writer. It masks
 * interrupts on this core and takes a hardware spin lock against the
 * other, so hold it only for a short copy. usb_lock_init() claims the spin
 * lock and must run in thread context before the first usb_lock_enter(). */
void usb_lock_init(void);
uint32_t usb_lock_enter(void);
void usb_lock_exit(uint32_t state);

/* True in an interrupt or exception handler, where nothing that needs the
 * USB interrupt to run can be waited for */
static inline bool usb_in_interrupt(void) {
    return __get_current_exception() != 0;
}

/* Reset the chip, into BOOTSEL or the application. Does not return. */
void usb_platform_reboot(bool to_bootsel);

/* Reset into the application ms from now, whatever else happens */
void usb_platform_reboot_fallback(uint32_t ms);

/* From the USB interrupt: run fn once it returns, in the lowest-priority
 * interrupt on this core, which the USB interrupt can preempt. False, and
 * fn not run, if there is no such interrupt to be had. */
bool usb_platform_defer(void (*fn)(void));

/* True inside a function usb_platform_defer() runs */
bool usb_platform_in_deferred(void);

#endif /* PICO_USB_HOST_TEST */

/* Set/clear aliases for the USB control registers (not the DPRAM) */
#define usb_hw_set      ((usb_hw_t *) hw_set_alias_untyped(usb_hw))
#define usb_hw_clear    ((usb_hw_t *) hw_clear_alias_untyped(usb_hw))

#endif /* PICO_USB_PLATFORM_H */
