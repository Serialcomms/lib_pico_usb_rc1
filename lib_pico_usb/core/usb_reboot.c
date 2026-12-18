/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Rebooting without confusing the hub.
 *
 * A chip reset drops the D+ pull-up for only a few milliseconds before the
 * boot ROM or the next firmware raises it again. A hub reports port changes
 * only when the host polls it, which can be hundreds of milliseconds apart,
 * so it can miss the removal altogether: the host keeps the old device at
 * its old address while the new one waits at address 0, and enumeration
 * fails. Holding the device disconnected for PICO_USB_REBOOT_DISCONNECT_MS
 * first makes the reboot look like an unplug.
 *
 * Before that, each class is given the chance to say goodbye the way its
 * host driver understands: a CDC port drops DCD and DSR, an NCM function
 * reports the link down. The host's terminal or network manager then
 * closes the session on a carrier loss instead of finding the device gone
 * from under it.
 *
 * A reboot the host asked for in a control request is carried out after
 * the status stage, which is in the USB interrupt. The goodbyes need the
 * interrupt free to run, so the reboot moves to the lowest-priority
 * interrupt on the same core, which the USB interrupt can preempt; there
 * the goodbyes run, and the mass storage write-back with them. The
 * watchdog is armed first, so the reboot happens even if that interrupt
 * never gets to run or the goodbyes never return.
 */

#include "usb_device.h"
#include "usb_class.h"
#include "usb_internal.h"
#include "usb_platform.h"

#if !defined(PICO_USB_HOST_TEST)
#include "hardware/irq.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#endif

/* Longest a deferred reboot may take before the watchdog reboots into the
 * application regardless: the goodbyes, the disconnect, and a margin for a
 * flash erase or two. Within the RP2040 watchdog's 8.3 s. */
#define REBOOT_FALLBACK_MARGIN_MS   2000u
#define REBOOT_FALLBACK_MAX_MS      8000u

/* ------------------------------------------------------------------------- */
/* Orderly disconnect                                                        */
/* ------------------------------------------------------------------------- */

/* Goodbyes need the host polling and the USB interrupt free to run: thread
 * context, or the deferred reboot's interrupt, which it can preempt */
static bool can_say_goodbye(void) {
    return usb_device.state == USB_DEVICE_STATE_CONFIGURED && !usb_device.suspended
           && (!usb_in_interrupt() || usb_platform_in_deferred());
}

static void classes_detach_begin(void) {
    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        const usb_class_instance_t *entry = &usb_device.classes[i];

        if (entry->driver->detach_begin != NULL) {
            entry->driver->detach_begin(entry->instance);
        }
    }
}

static bool classes_detach_pending(uint32_t elapsed_ms) {
    bool pending = false;

    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        const usb_class_instance_t *entry = &usb_device.classes[i];

        if (entry->driver->detach_pending != NULL && entry->driver->detach_pending(entry->instance, elapsed_ms)) {
            pending = true;
        }
    }

    return pending;
}

/* A bus reset or deconfiguration during the wait leaves nothing pending:
 * each class's configured(false) forgets its notification endpoint */
static void wait_for_goodbyes(void) {
    uint32_t elapsed_ms = 0;

    while (elapsed_ms < PICO_USB_DETACH_TIMEOUT_MS && classes_detach_pending(elapsed_ms)) {
        usb_wait_ms(1);
        elapsed_ms++;
    }
}

void usb_device_orderly_disconnect(void) {
    if (can_say_goodbye()) {
        classes_detach_begin();
        wait_for_goodbyes();
    }

    usb_device_disconnect();
}

/* ------------------------------------------------------------------------- */
/* Reboot                                                                    */
/* ------------------------------------------------------------------------- */

void usb_device_reboot(bool to_bootsel) {
    usb_device_orderly_disconnect();
    usb_wait_ms(PICO_USB_REBOOT_DISCONNECT_MS);
    usb_platform_reboot(to_bootsel);
}

void usb_device_reboot_after_status(bool to_bootsel) {
    usb_device.pending_reboot = to_bootsel ? USB_REBOOT_BOOTSEL : USB_REBOOT_APPLICATION;
}

static bool deferred_to_bootsel;

static void deferred_reboot(void) {
    usb_device_reboot(deferred_to_bootsel);
}

static uint32_t reboot_fallback_ms(void) {
    uint32_t ms = PICO_USB_DETACH_TIMEOUT_MS + PICO_USB_REBOOT_DISCONNECT_MS + REBOOT_FALLBACK_MARGIN_MS;

    return ms < REBOOT_FALLBACK_MAX_MS ? ms : REBOOT_FALLBACK_MAX_MS;
}

/* Interrupt context. With no interrupt to defer to, the reboot happens
 * here, without goodbyes. */
static void reboot_if_pending(void) {
    usb_reboot_request_t request = usb_device.pending_reboot;

    if (request == USB_REBOOT_NONE) {
        return;
    }

    usb_device.pending_reboot = USB_REBOOT_NONE;
    deferred_to_bootsel = request == USB_REBOOT_BOOTSEL;

    usb_platform_reboot_fallback(reboot_fallback_ms());
    if (!usb_platform_defer(deferred_reboot)) {
        usb_device_reboot(deferred_to_bootsel);
    }
}

/* Interrupt context. The host has its answer, so the device may go. */
void usb_reboot_status_stage_done(void) {
    reboot_if_pending();
}

/* Interrupt context. The request will never complete now; reboot anyway,
 * since that is what the host asked for. */
void usb_reboot_bus_reset(void) {
    reboot_if_pending();
}

#if !defined(PICO_USB_HOST_TEST)

static void reboot_to_bootsel(void) {
#if defined(PICO_DEFAULT_LED_PIN)
#if defined(PICO_DEFAULT_LED_PIN_INVERTED) && PICO_DEFAULT_LED_PIN_INVERTED
    rom_reset_usb_boot_extra(PICO_DEFAULT_LED_PIN, 0, true);
#else
    rom_reset_usb_boot_extra(PICO_DEFAULT_LED_PIN, 0, false);
#endif
#else
    rom_reset_usb_boot_extra(-1, 0, false);
#endif
}

void usb_platform_reboot(bool to_bootsel) {
    if (to_bootsel) {
        reboot_to_bootsel();
    }

    watchdog_reboot(0, 0, 0);

    for (;;) {
        tight_loop_contents();
    }
}

void usb_platform_reboot_fallback(uint32_t ms) {
    watchdog_reboot(0, 0, ms);
}

/* A user IRQ at the lowest priority, claimed on first use on the core that
 * services the USB interrupt (usb_platform_defer() is called from it) */
static int deferred_irq = -1;
static void (*volatile deferred_fn)(void);

static void deferred_irq_handler(void) {
    void (*fn)(void) = deferred_fn;

    deferred_fn = NULL;
    if (fn != NULL) {
        fn();
    }
}

static bool claim_deferred_irq(void) {
    int irq;

    if (deferred_irq >= 0) {
        return true;
    }

    irq = user_irq_claim_unused(false);
    if (irq < 0) {
        return false;
    }

    irq_set_exclusive_handler((uint) irq, deferred_irq_handler);
    irq_set_priority((uint) irq, PICO_LOWEST_IRQ_PRIORITY);
    irq_set_enabled((uint) irq, true);
    deferred_irq = irq;
    return true;
}

/* Of no use if the USB interrupt cannot preempt it: PICO_USB_IRQ_PRIORITY
 * set to the lowest priority too */
bool usb_platform_defer(void (*fn)(void)) {
    if (!claim_deferred_irq() || irq_get_priority(USBCTRL_IRQ) >= irq_get_priority((uint) deferred_irq)) {
        return false;
    }

    deferred_fn = fn;
    irq_set_pending((uint) deferred_irq);
    return true;
}

bool usb_platform_in_deferred(void) {
    return deferred_irq >= 0 && __get_current_exception() == VTABLE_FIRST_IRQ + (uint) deferred_irq;
}

#endif /* !PICO_USB_HOST_TEST */
