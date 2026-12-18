/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Waiting, on the Pico SDK: a binary semaphore for each waiter. A release
 * with no one waiting leaves the permit for the next acquire, so an event
 * between a call's check and its wait is not lost.
 */

#include "pico/sync.h"
#include "hardware/sync.h"

#include "ipv4_sockets_internal.h"

static semaphore_t waiters[SOCKETS_WAITERS];

void sockets_platform_init(void) {
    for (unsigned i = 0; i < SOCKETS_WAITERS; i++) {
        sem_init(&waiters[i], 0, 1);
    }
}

bool sockets_platform_can_wait(void) {
    return __get_current_exception() == 0;
}

unsigned sockets_platform_thread(void) {
    return get_core_num();
}

void sockets_platform_signal(unsigned waiter) {
    sem_release(&waiters[waiter]);
}

bool sockets_platform_wait(unsigned waiter, uint32_t ms) {
    if (ms == SOCKETS_WAIT_FOREVER) {
        sem_acquire_blocking(&waiters[waiter]);
        return true;
    }

    return sem_acquire_timeout_ms(&waiters[waiter], ms);
}
