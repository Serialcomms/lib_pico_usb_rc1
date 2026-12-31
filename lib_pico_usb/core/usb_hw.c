/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Register-level control of the RP2040 / RP2350 USB controller in device
 * mode. Everything that touches usb_hw (the control registers) other than
 * buffer and endpoint control lives here.
 */

#include <string.h>

#include "usb_internal.h"

#if !defined(PICO_USB_HOST_TEST)
#include "hardware/resets.h"
#include "hardware/irq.h"
#include "hardware/clocks.h"
#if PICO_USB_RP2040_E5_FIX && (PICO_RP2040_B0_SUPPORTED || PICO_RP2040_B1_SUPPORTED)
#include "pico/fix/rp2040_usb_device_enumeration.h"
#define USB_HW_HAVE_E5_FIX 1
#endif
#endif

/* See USB_HW_BUFFER_CONTROL_DELAY_CYCLES; set by usb_hw_init() */
uint32_t usb_hw_buffer_control_delay_cycles = USB_HW_BUFFER_CONTROL_DELAY_MIN_CYCLES;

/* RP2350-E12: status signals crossing from clk_usb are missed unless clk_sys
 * is the faster clock */
bool usb_hw_clocks_avoid_e12(uint32_t sys_hz, uint32_t usb_hz) {
    return sys_hz > usb_hz;
}

static void usb_hw_set_buffer_control_delay(void) {
#if !defined(PICO_USB_HOST_TEST)
    uint32_t sys_hz = clock_get_hz(clk_sys);
    uint32_t usb_hz = clock_get_hz(clk_usb);
    uint32_t cycles = USB_HW_BUFFER_CONTROL_DELAY_MIN_CYCLES;

#if defined(PICO_RP2350) && PICO_RP2350
    if (!usb_hw_clocks_avoid_e12(sys_hz, usb_hz)) {
        panic("lib_pico_usb: clk_sys must be faster than clk_usb (RP2350-E12)");
    }
#endif

    if (usb_hz != 0) {
        uint64_t needed = ((uint64_t) USB_HW_BUFFER_CONTROL_USB_CYCLES * sys_hz + usb_hz - 1) / usb_hz;

        if (needed > cycles) {
            cycles = (uint32_t) needed;
        }
    }

    usb_hw_buffer_control_delay_cycles = cycles;
#endif
}

#if !defined(PICO_USB_HOST_TEST)
/* See usb_lock_init() in usb_platform.h */
static spin_lock_t *usb_spin_lock;

void usb_lock_init(void) {
    if (usb_spin_lock == NULL) {
        usb_spin_lock = spin_lock_init((uint) spin_lock_claim_unused(true));
    }
}

uint32_t usb_lock_enter(void) {
    return spin_lock_blocking(usb_spin_lock);
}

void usb_lock_exit(uint32_t state) {
    spin_unlock(usb_spin_lock, state);
}
#endif

#define USB_HW_INTERRUPTS_ENABLED ( \
    USB_INTS_BUFF_STATUS_BITS | \
    USB_INTS_TRANS_COMPLETE_BITS | \
    USB_INTS_BUS_RESET_BITS | \
    USB_INTS_SETUP_REQ_BITS | \
    USB_INTS_DEV_SUSPEND_BITS | \
    USB_INTS_DEV_RESUME_FROM_HOST_BITS | \
    USB_HW_ERROR_INTERRUPTS)

#if PICO_USB_COUNT_ERRORS
#define USB_HW_ERROR_INTERRUPTS ( \
    USB_INTS_ERROR_DATA_SEQ_BITS | \
    USB_INTS_ERROR_CRC_BITS | \
    USB_INTS_ERROR_BIT_STUFF_BITS | \
    USB_INTS_ERROR_RX_TIMEOUT_BITS | \
    USB_INTS_ERROR_RX_OVERFLOW_BITS)
#else
#define USB_HW_ERROR_INTERRUPTS 0
#endif

static void usb_hw_reset_controller(void) {
#if !defined(PICO_USB_HOST_TEST)
    reset_block_num(RESET_USBCTRL);
    unreset_block_num_wait_blocking(RESET_USBCTRL);
#endif
}

static void usb_hw_clear_dpram(void) {
    volatile uint32_t *word = (volatile uint32_t *) usb_dpram;
    uint32_t words = sizeof(*usb_dpram) / sizeof(uint32_t);

    for (uint32_t i = 0; i < words; i++) {
        word[i] = 0;
    }
}

static void usb_hw_install_irq_handler(void) {
#if !defined(PICO_USB_HOST_TEST)
    irq_set_exclusive_handler(USBCTRL_IRQ, usb_device_irq_handler);
    irq_set_priority(USBCTRL_IRQ, PICO_USB_IRQ_PRIORITY);
    irq_set_enabled(USBCTRL_IRQ, true);
#endif
}

void usb_hw_init(void) {
    usb_hw_set_buffer_control_delay();
    usb_hw_reset_controller();
    usb_hw_clear_dpram();

    /* Route the controller to the on-chip PHY and let software drive the
     * pull-up (SOFTCON) */
    usb_hw->muxing = USB_USB_MUXING_TO_PHY_BITS | USB_USB_MUXING_SOFTCON_BITS;

    /* No VBUS detect pin on a Pico, so tell the controller VBUS is present */
    usb_hw->pwr = USB_USB_PWR_VBUS_DETECT_BITS | USB_USB_PWR_VBUS_DETECT_OVERRIDE_EN_BITS;

    /* Device mode, controller enabled. A plain write also clears PHY_ISO,
     * which the RP2350 sets at reset and the RP2040 does not have. */
    usb_hw->main_ctrl = USB_MAIN_CTRL_CONTROLLER_EN_BITS;

    /* One interrupt per endpoint 0 buffer; pull-up still off */
    usb_hw->sie_ctrl = USB_SIE_CTRL_EP0_INT_1BUF_BITS;

    usb_hw->inte = USB_HW_INTERRUPTS_ENABLED;

    usb_hw_install_irq_handler();
}

void usb_hw_connect(void) {
    usb_hw_set->sie_ctrl = USB_SIE_CTRL_PULLUP_EN_BITS;
}

void usb_hw_disconnect(void) {
    usb_hw_clear->sie_ctrl = USB_SIE_CTRL_PULLUP_EN_BITS;
}

void usb_hw_set_address(uint8_t address) {
    usb_hw->dev_addr_ctrl = address;
}

void usb_hw_signal_resume(void) {
    usb_hw_set->sie_ctrl = USB_SIE_CTRL_RESUME_BITS;
}

void usb_hw_enable_sof_interrupt(bool enable) {
    if (enable) {
        usb_hw_set->inte = USB_INTS_DEV_SOF_BITS;
    } else {
        usb_hw_clear->inte = USB_INTS_DEV_SOF_BITS;
    }
}

/* Make the USB interrupt fire without a bus event. Used by thread code (on
 * either core) to hand work to the interrupt handler, which clears the
 * forced bit again. */
void usb_hw_force_interrupt(void) {
#if defined(PICO_USB_HOST_TEST)
    sim_interrupt_forced();
#else
    usb_hw_set->intf = USB_INTF_BUFF_STATUS_BITS;
#endif
}

/* RP2040-E5: B0 / B1 silicon can miss the end of bus reset on a busy bus.
 * The Pico SDK's fix forces a J state on the data lines for a moment. */
void usb_hw_apply_enumeration_fix(void) {
#if defined(USB_HW_HAVE_E5_FIX)
    if (usb_hw->sie_ctrl & USB_SIE_CTRL_PULLUP_EN_BITS) {
        rp2040_usb_device_enumeration_fix();
    }
#endif
}
