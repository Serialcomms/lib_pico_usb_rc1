/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The async context the stack uses when the application gives none: a
 * threadsafe background context of its own, shared with nothing else. Its
 * workers run in a low-priority interrupt on the core that creates it. It
 * claims one user IRQ, and a hardware alarm if the default alarm pool is on
 * the other core.
 *
 * Apart from ipv4_stack.c so the host tests can supply a context.
 */

#include "pico/async_context_threadsafe_background.h"

#include "ipv4.h"
#include "ipv4_platform.h"

static async_context_threadsafe_background_t context;
static bool created;

async_context_t *ipv4_default_context(void) {
    if (!created) {
        async_context_threadsafe_background_config_t config = async_context_threadsafe_background_default_config();

        created = async_context_threadsafe_background_init(&context, &config);
    }

    return created ? &context.core : NULL;
}

/* The SDK runs pending work at thread level too, inside the outermost
 * release of the lock, with the lock still held: such code is not in an
 * exception, and is told from ordinary thread code only by the count. A
 * context supplied by the application cannot be asked. */
bool ipv4_context_lock_is_nested(void) {
    return created && ipv4_context() == &context.core && context.lock_mutex.enter_count > 1;
}
