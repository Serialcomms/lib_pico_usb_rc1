/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The async context mass storage uses when the application gives none: a
 * threadsafe-background context, whose workers run in a low-priority
 * interrupt on the core that creates it, with timed workers on the default
 * alarm pool when that is on the same core. This is the arrangement the
 * SDK's own BTstack flash storage runs its flash_safe_execute() calls in
 * on the Pico W.
 *
 * Kept apart from usb_msc.c so the host tests can supply a context of
 * their own.
 */

#include "pico/async_context_threadsafe_background.h"

#include "usb_msc.h"

async_context_t *usb_msc_default_context(void) {
    static async_context_threadsafe_background_t context;
    static bool created;

    if (!created) {
        async_context_threadsafe_background_config_t config = async_context_threadsafe_background_default_config();

        created = async_context_threadsafe_background_init(&context, &config);
    }

    return created ? &context.core : NULL;
}
