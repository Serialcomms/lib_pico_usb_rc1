/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Internal: the platform services the stack needs beyond the async
 * context, so the same sources build for the host tests
 * (-DPICO_IPV4_HOST_TEST).
 */

#ifndef PICO_IPV4_PLATFORM_H
#define PICO_IPV4_PLATFORM_H

#if defined(PICO_IPV4_HOST_TEST)

#include "pico/async_context.h"

static inline void ipv4_memory_barrier(void) {
    __sync_synchronize();
}

/* Simulated time */
static inline uint32_t ipv4_now_ms(void) {
    return (uint32_t) (async_context_fake_now() / 1000u);
}

#else

#include "hardware/sync.h"
#include "pico/time.h"

static inline void ipv4_memory_barrier(void) {
    __mem_fence_release();
}

/* Wraps after 49 days: for intervals only */
static inline uint32_t ipv4_now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

#endif

/* For code that holds the stack's lock once itself: true if its caller held
 * it already, as a worker or callback does, or thread code inside its own
 * async_context_acquire_lock_blocking(). Such a caller must not wait for
 * the stack: nothing can run until it returns. Always false for a context
 * that is not ipv4_default_context(). */
bool ipv4_context_lock_is_nested(void);

#endif /* PICO_IPV4_PLATFORM_H */
