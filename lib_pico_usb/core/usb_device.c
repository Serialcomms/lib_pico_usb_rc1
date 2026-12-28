/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Device core: initialisation, the interrupt handler, bus events and the
 * device state machine (default / addressed / configured).
 */

#include <string.h>

#include "usb_internal.h"

usb_device_t usb_device;

/* ------------------------------------------------------------------------- */
/* Class registration                                                        */
/* ------------------------------------------------------------------------- */

bool usb_class_register(const usb_class_driver_t *driver, void *instance) {
    usb_class_instance_t *slot;

    if (driver == NULL) {
        return false;
    }

    /* The class init functions return nothing, so their callers cannot
     * tell. Remembered for usb_device_init(), which stops on it: a device
     * that enumerates without one of its functions looks like a host fault. */
    if (usb_device.class_count >= PICO_USB_MAX_CLASS_INSTANCES) {
        usb_device.class_refused = true;
        return false;
    }

    slot = &usb_device.classes[usb_device.class_count++];
    slot->driver = driver;
    slot->instance = instance;
    slot->first_interface = 0;

    return true;
}

static void notify_classes_configured(bool configured) {
    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        usb_class_instance_t *instance = &usb_device.classes[i];

        usb_device.current_class = i;
        if (instance->driver->configured != NULL) {
            instance->driver->configured(instance->instance, configured);
        }
    }

    usb_device.current_class = 0xFF;
}

static void notify_classes_suspended(bool suspended) {
    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        usb_class_instance_t *instance = &usb_device.classes[i];

        if (instance->driver->suspended != NULL) {
            instance->driver->suspended(instance->instance, suspended);
        }
    }
}

static void notify_classes_sof(uint16_t frame) {
    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        usb_class_instance_t *instance = &usb_device.classes[i];

        if (instance->driver->sof != NULL) {
            instance->driver->sof(instance->instance, frame);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* State changes                                                             */
/* ------------------------------------------------------------------------- */

static void leave_configured_state(void) {
    if (usb_device.state != USB_DEVICE_STATE_CONFIGURED) {
        return;
    }

    usb_device.state = USB_DEVICE_STATE_ADDRESSED;
    usb_endpoint_close_all();
    notify_classes_configured(false);

    if (usb_device.callbacks.configured != NULL) {
        usb_device.callbacks.configured(false);
    }
}

static void enter_configured_state(void) {
    usb_device.state = USB_DEVICE_STATE_CONFIGURED;
    notify_classes_configured(true);

    if (usb_device.callbacks.configured != NULL) {
        usb_device.callbacks.configured(true);
    }
}

/* SET_CONFIGURATION: 0 returns to the addressed state, 1 is our only
 * configuration. Re-selecting 1 restarts every interface. */
bool usb_device_set_configuration(uint8_t value) {
    if (value > 1) {
        return false;
    }

    leave_configured_state();

    if (value == 1) {
        enter_configured_state();
    }

    return true;
}

void usb_device_set_address_now(void) {
    usb_device.address = usb_device.pending_address;
    usb_device.pending_address = 0;
    usb_hw_set_address(usb_device.address);
    usb_device.state = (usb_device.address == 0) ? USB_DEVICE_STATE_DEFAULT : USB_DEVICE_STATE_ADDRESSED;
}

/* The host has gone away (bus reset, or we disconnected): the controller
 * has dropped every endpoint, so forget them and tell the classes */
static void drop_configuration(void) {
    bool was_configured = (usb_device.state == USB_DEVICE_STATE_CONFIGURED);

    usb_device.state = USB_DEVICE_STATE_DEFAULT;
    usb_endpoint_reset_all();

    if (was_configured) {
        notify_classes_configured(false);
        if (usb_device.callbacks.configured != NULL) {
            usb_device.callbacks.configured(false);
        }
    }
}

void usb_device_handle_bus_reset(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_BUS_RESET_BITS;
    usb_device.stats.bus_resets++;

    usb_reboot_bus_reset();

    /* A host may end a suspend with a reset rather than resume signalling
     * (after it sleeps, or on a port reset). Tell the classes and the
     * application the suspend is over, or they stay in it for good: the
     * resume interrupt that would otherwise do so finds nothing to end. */
    if (usb_device.suspended) {
        usb_device.suspended = false;
        notify_classes_suspended(false);

        if (usb_device.callbacks.suspended != NULL) {
            usb_device.callbacks.suspended(false);
        }
    }

    drop_configuration();

    usb_device.address = 0;
    usb_device.pending_address = 0;
    usb_device.remote_wakeup_enabled = false;
    usb_hw_set_address(0);
    usb_control_reset();

    if (usb_device.callbacks.bus_reset != NULL) {
        usb_device.callbacks.bus_reset();
    }

    usb_hw_apply_enumeration_fix();
}

static void handle_suspend(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_SUSPENDED_BITS;

    /* The controller also reports an idle bus between the pull-up going on
     * and the host's first reset. That is not a host suspending a device
     * it was talking to, and no reset or resume is promised to end it. */
    if (usb_device.suspended || usb_device.state == USB_DEVICE_STATE_DETACHED) {
        return;
    }

    usb_device.suspended = true;
    usb_device.suspended_at_us = usb_time_us();
    usb_device.stats.suspends++;
    notify_classes_suspended(true);

    if (usb_device.callbacks.suspended != NULL) {
        usb_device.callbacks.suspended(true);
    }
}

static void end_suspend(void) {
    usb_device.suspended = false;
    usb_device.stats.resumes++;
    notify_classes_suspended(false);

    if (usb_device.callbacks.suspended != NULL) {
        usb_device.callbacks.suspended(false);
    }
}

static void handle_resume(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_RESUME_BITS;

    if (!usb_device.suspended) {
        return;
    }

    end_suspend();
}

/* The SOF interrupt is wanted for the SOF callback and, on the RP2040, for
 * the E15 workaround while a bulk IN endpoint is open */
static void apply_sof_interrupt(void) {
    usb_hw_enable_sof_interrupt(usb_device.sof_callback_enabled || usb_device.bulk_in_open_count > 0);
}

/* usb_device_enable_sof_callback() from either core. Done here, so that
 * INTE and bulk_in_open_count, which the endpoint code changes in this
 * interrupt, are only ever read and written by it. */
static void handle_sof_update_request(void) {
    if (!usb_device.sof_update_requested) {
        return;
    }

    usb_device.sof_update_requested = false;
    apply_sof_interrupt();
}

/* A remote wakeup asked for by usb_device_remote_wakeup(). The suspend is
 * ended here, by the device that ended it, rather than left to a
 * resume-from-host interrupt: whether the controller raises one for
 * resume signalling it started itself is not documented, and without it
 * the classes would stay suspended for good. If one does arrive,
 * handle_resume() finds nothing left to do. */
static void handle_wakeup_request(void) {
    if (!usb_device.wakeup_requested) {
        return;
    }

    usb_device.wakeup_requested = false;

    if (!usb_device.suspended || !usb_device.remote_wakeup_enabled) {
        return;
    }

    usb_hw_signal_resume();
    usb_device.stats.remote_wakeups++;
    end_suspend();
}

/* ------------------------------------------------------------------------- */
/* Disconnect                                                                */
/* ------------------------------------------------------------------------- */

/* Interrupt context, or the interrupt core with interrupts masked */
static void disconnect_now(void) {
    usb_hw_disconnect();
    drop_configuration();
    usb_device.state = USB_DEVICE_STATE_DETACHED;
    usb_device.suspended = false;
    usb_control_reset();
}

/* A disconnect asked for by the other core is carried out here */
static void handle_disconnect_request(void) {
    if (usb_device.disconnect_requested) {
        disconnect_now();
        usb_device.disconnect_requested = false;
    }
}

/* ------------------------------------------------------------------------- */
/* Interrupt handler                                                         */
/* ------------------------------------------------------------------------- */

/* Bit 2n of buf_status is endpoint n IN, bit 2n+1 is endpoint n OUT */
static void handle_buffer_status(void) {
    uint32_t status = usb_hw->buf_status;

    /* Clear first, so a completion that lands while we work is not lost */
    usb_hw_clear->buf_status = status;

    for (uint8_t number = 0; status != 0 && number < USB_HW_ENDPOINT_COUNT; number++) {
        uint32_t in_bit = 1u << (number * 2);
        uint32_t out_bit = in_bit << 1;

        if (status & in_bit) {
            if (number == 0) {
                usb_control_handle_buffer_done(true);
            } else {
                usb_endpoint_handle_buffer_done(number, true);
            }
        }

        if (status & out_bit) {
            if (number == 0) {
                usb_control_handle_buffer_done(false);
            } else {
                usb_endpoint_handle_buffer_done(number, false);
            }
        }

        status &= ~(in_bit | out_bit);
    }
}

#if PICO_USB_COUNT_ERRORS
static void handle_errors(uint32_t ints) {
    uint32_t clear = 0;

    if (ints & USB_INTS_ERROR_DATA_SEQ_BITS) {
        usb_device.stats.data_sequence_errors++;
        clear |= USB_SIE_STATUS_DATA_SEQ_ERROR_BITS;
    }
    if (ints & USB_INTS_ERROR_CRC_BITS) {
        usb_device.stats.crc_errors++;
        clear |= USB_SIE_STATUS_CRC_ERROR_BITS;
    }
    if (ints & USB_INTS_ERROR_BIT_STUFF_BITS) {
        usb_device.stats.bit_stuff_errors++;
        clear |= USB_SIE_STATUS_BIT_STUFF_ERROR_BITS;
    }
    if (ints & USB_INTS_ERROR_RX_TIMEOUT_BITS) {
        usb_device.stats.rx_timeouts++;
        clear |= USB_SIE_STATUS_RX_TIMEOUT_BITS;
    }
    if (ints & USB_INTS_ERROR_RX_OVERFLOW_BITS) {
        usb_device.stats.rx_overflows++;
        clear |= USB_SIE_STATUS_RX_OVERFLOW_BITS;
    }

    usb_hw_clear->sie_status = clear;
}

#define USB_INTS_ERROR_ALL ( \
    USB_INTS_ERROR_DATA_SEQ_BITS | USB_INTS_ERROR_CRC_BITS | USB_INTS_ERROR_BIT_STUFF_BITS | \
    USB_INTS_ERROR_RX_TIMEOUT_BITS | USB_INTS_ERROR_RX_OVERFLOW_BITS)
#endif

static void handle_sof(void) {
    uint16_t frame = (uint16_t) (usb_hw->sof_rd & USB_SOF_RD_BITS);

    usb_device.frame_number = frame;        /* for usb_device_get_frame_number() */

    /* Reading SOF_RD acknowledges the interrupt */
    usb_endpoint_handle_sof();

    if (usb_device.sof_callback_enabled) {
        notify_classes_sof(frame);
        if (usb_device.callbacks.sof != NULL) {
            usb_device.callbacks.sof(frame);
        }
    }
}

/* Everything but BUFF_STATUS: at most once per control transfer, bus event
 * or frame, never once per data packet */
#if PICO_USB_COUNT_ERRORS
#define USB_INTS_RARE_ERRORS USB_INTS_ERROR_ALL
#else
#define USB_INTS_RARE_ERRORS 0
#endif

#define USB_INTS_RARE ( \
    USB_INTS_TRANS_COMPLETE_BITS | USB_INTS_SETUP_REQ_BITS | USB_INTS_BUS_RESET_BITS | \
    USB_INTS_DEV_SUSPEND_BITS | USB_INTS_DEV_RESUME_FROM_HOST_BITS | USB_INTS_DEV_SOF_BITS | \
    USB_INTS_RARE_ERRORS)

/* Thread code forces BUFF_STATUS to get our attention; the real buffer
 * status bits are read inside handle_buffer_status() */
static void handle_buffers(uint32_t ints) {
    if (ints & USB_INTS_BUFF_STATUS_BITS) {
        usb_hw_clear->intf = USB_INTF_BUFF_STATUS_BITS;
        handle_buffer_status();
    }
}

/* With interrupts held off for a while (a flash erase, say) the reset and
 * the host's first SETUP after it can both be pending; answering the SETUP
 * first would have the reset then wipe the reply, and the host time out
 * during enumeration. Buffer completions from before the reset belong to
 * transfers it ended, so they are discarded. */
static void handle_bus_reset_first(void) {
    usb_device_handle_bus_reset();
    usb_hw_clear->buf_status = usb_hw->buf_status;
}

static void handle_transaction_complete(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_TRANS_COMPLETE_BITS;
    usb_control_handle_transaction_complete();
}

/* Out of line, so the per-packet path stays short. The order matters:
 *
 *   bus reset         first, as above
 *   buffers           completions of the transfer in progress
 *   TRANS_COMPLETE    the status packet that ended it, so a new address is
 *                     in place before the next SETUP (the host allows the
 *                     device 2 ms, USB 2.0 section 9.2.6.3); after a reset
 *                     in the same interrupt it finds nothing pending
 *   SETUP             the next request
 *   the rest          bus state and counters */
static __attribute__((noinline)) void handle_rare_events(uint32_t ints) {
    if (ints & USB_INTS_BUS_RESET_BITS) {
        handle_bus_reset_first();
    }

    handle_buffers(ints);

    if (ints & USB_INTS_TRANS_COMPLETE_BITS) {
        handle_transaction_complete();
    }

    if (ints & USB_INTS_SETUP_REQ_BITS) {
        usb_control_handle_setup();
    }

    if (ints & USB_INTS_DEV_SUSPEND_BITS) {
        handle_suspend();
    }

    if (ints & USB_INTS_DEV_RESUME_FROM_HOST_BITS) {
        handle_resume();
    }

    if (ints & USB_INTS_DEV_SOF_BITS) {
        handle_sof();
    }

#if PICO_USB_COUNT_ERRORS
    if (ints & USB_INTS_ERROR_ALL) {
        handle_errors(ints);
    }
#endif
}

void usb_device_irq_handler(void) {
    uint32_t ints = usb_hw->ints;

    /* The per-packet path: one test, then the buffers */
    if (ints & USB_INTS_RARE) {
        handle_rare_events(ints);
    } else {
        handle_buffers(ints);
    }

    handle_disconnect_request();
    handle_wakeup_request();
    handle_sof_update_request();
    usb_endpoint_run_requests();

    /* Code on the other core may be sleeping in __wfe() waiting for what
     * this interrupt has just done (data received, port opened ...) */
    usb_signal_event();
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

/* The USB interrupt is enabled on the core that calls this, and runs there
 * from then on */
void usb_device_init(const usb_device_config_t *config) {
    usb_device.config = *config;
    usb_device.state = USB_DEVICE_STATE_DETACHED;
    usb_device.current_class = 0xFF;
    usb_device.irq_core = usb_core_num();
    memset(&usb_device.stats, 0, sizeof(usb_device.stats));

    if (usb_device.class_refused) {
        panic("lib_pico_usb: too many class instances (see PICO_USB_MAX_CLASS_INSTANCES)");
    }

    if (!usb_descriptors_build()) {
        panic("lib_pico_usb: descriptors do not fit (see PICO_USB_CONFIG_DESCRIPTOR_MAX)");
    }

    if (!usb_descriptors_strings_fitted()) {
        panic("lib_pico_usb: too many strings (see PICO_USB_MAX_STRINGS)");
    }

    usb_hw_init();
    usb_endpoint_reset_all();
    usb_control_reset();
    apply_sof_interrupt();
    usb_device.initialised = true;

    if (!config->defer_connect) {
        usb_hw_connect();
    }
}

void usb_device_set_callbacks(const usb_device_callbacks_t *callbacks) {
    if (callbacks != NULL) {
        usb_device.callbacks = *callbacks;
    } else {
        memset(&usb_device.callbacks, 0, sizeof(usb_device.callbacks));
    }
}

void usb_device_connect(void) {
    usb_hw_connect();
}

/* How long the other core's interrupt is given to carry out a disconnect */
#define USB_DEVICE_DISCONNECT_TIMEOUT_US    100000u

/* Disconnect from the bus. Works from either core: on the core that
 * services the USB interrupt, masking interrupts keeps the handler out;
 * from the other core, the interrupt does the work and this waits for it. */
void usb_device_disconnect(void) {
    uint32_t start;

    /* Before usb_device_init() there is no interrupt to ask, and the
     * controller may still be held in reset: nothing is on the bus */
    if (!usb_device.initialised) {
        return;
    }

    if (usb_core_num() == usb_device.irq_core) {
        uint32_t state = usb_critical_enter();
        disconnect_now();
        usb_critical_exit(state);
        return;
    }

    usb_device.disconnect_requested = true;
    usb_memory_barrier();
    usb_hw_force_interrupt();

    /* The other core's interrupt handler finishes in microseconds. If it
     * never runs - that core has interrupts masked, or is itself waiting on
     * this one - do not hang: take the device off the bus from here, which
     * is the part the host sees, and leave the rest to the bus reset that
     * follows the next connect. */
    start = usb_time_us();
    while (usb_device.disconnect_requested) {
        if (usb_time_us() - start > USB_DEVICE_DISCONNECT_TIMEOUT_US) {
            usb_device.disconnect_requested = false;
            usb_hw_disconnect();
            return;
        }
    }
}

bool usb_device_is_configured(void) {
    return usb_device.state == USB_DEVICE_STATE_CONFIGURED;
}

bool usb_device_is_suspended(void) {
    return usb_device.suspended;
}

uint8_t usb_device_get_address(void) {
    return usb_device.address;
}

/* Reading SOF_RD clears the SOF interrupt. While that interrupt is on,
 * reading it here could take an SOF from handle_sof(), losing an SOF
 * callback and the E15 release of held bulk IN packets for that frame, so
 * the number the interrupt saved is returned instead. */
uint16_t usb_device_get_frame_number(void) {
    if (usb_hw->inte & USB_INTS_DEV_SOF_BITS) {
        return usb_device.frame_number;
    }

    return (uint16_t) (usb_hw->sof_rd & USB_SOF_RD_BITS);
}

bool usb_device_remote_wakeup_enabled(void) {
    return usb_device.remote_wakeup_enabled;
}

/* USB 2.0 section 7.1.7.7: a device may not signal resume until the bus has
 * been idle for at least 5 ms */
#define USB_DEVICE_MIN_SUSPEND_BEFORE_WAKEUP_US    5000u

bool usb_device_remote_wakeup(void) {
    if (!usb_device.suspended || !usb_device.remote_wakeup_enabled) {
        return false;
    }

    if (usb_time_us() - usb_device.suspended_at_us < USB_DEVICE_MIN_SUSPEND_BEFORE_WAKEUP_US) {
        return false;
    }

    /* The interrupt signals it and ends the suspend, so that the class
     * callbacks run where they always do, whichever core asked */
    usb_device.wakeup_requested = true;
    usb_memory_barrier();
    usb_hw_force_interrupt();

    return true;
}

void usb_device_enable_sof_callback(bool enable) {
    usb_device.sof_callback_enabled = enable;

    if (!usb_device.initialised) {
        return;                             /* usb_device_init() applies it */
    }

    usb_device.sof_update_requested = true;
    usb_memory_barrier();
    usb_hw_force_interrupt();
}

uint8_t usb_device_get_irq_core(void) {
    return usb_device.irq_core;
}

const usb_device_stats_t *usb_device_get_stats(void) {
    return &usb_device.stats;
}
