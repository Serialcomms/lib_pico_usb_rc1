/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * usb_device_init_on_core1(): give core 1 the job of servicing USB.
 */

#include "pico/multicore.h"
#include "hardware/sync.h"

#include "usb_multicore.h"

static const usb_device_config_t *core1_config;
static volatile bool core1_ready;

/* Core 1: initialise the device, so that the USB interrupt is enabled
 * here, then sleep until each interrupt.
 *
 * Core 1 sleeps and services the interrupt from flash, so a flash write on
 * core 0 (the flash disk, the SSH host key, the application's own) must
 * lock it out first: flash_safe_execute() refuses to without this. */
static void core1_usb_service(void) {
    multicore_lockout_victim_init();
    usb_device_init(core1_config);

    __dmb();                            /* the device state before the flag */
    core1_ready = true;
    __sev();                            /* wake core 0, waiting below */

    for (;;) {
        __wfi();
    }
}

void usb_device_init_on_core1(const usb_device_config_t *config) {
    core1_config = config;
    core1_ready = false;

    multicore_launch_core1(core1_usb_service);

    while (!core1_ready) {
        __wfe();
    }
    __dmb();                            /* ... and read after it */
}
