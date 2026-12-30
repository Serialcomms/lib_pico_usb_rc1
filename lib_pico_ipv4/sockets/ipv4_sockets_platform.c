/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Waiting, on the Pico SDK: a semaphore for each waiter. A release with no
 * one waiting leaves the permit for the next acquire, so an event between
 * a call's check and its wait is not lost.
 *
 * Both cores may wait on one side of one socket, so an event gives a permit
 * for each. A lone waiter then wakes once more than it need, finds nothing
 * and waits again.
 */

#include "pico/sync.h"
#include "hardware/sync.h"

#include "ipv4_sockets_internal.h"

static semaphore_t waiters[SOCKETS_WAITERS];

void sockets_platform_init(void) {
    for (unsigned i = 0; i < SOCKETS_WAITERS; i++) {
        sem_init(&waiters[i], 0, SOCKETS_THREADS);
    }
}

bool sockets_platform_can_wait(void) {
    return __get_current_exception() == 0;
}

unsigned sockets_platform_thread(void) {
    return get_core_num();
}

void sockets_platform_signal(unsigned waiter) {
    for (unsigned thread = 0; thread < SOCKETS_THREADS; thread++) {
        (void) sem_release(&waiters[waiter]);       /* refused once every thread has a permit */
    }
}

bool sockets_platform_wait(unsigned waiter, uint32_t ms) {
    if (ms == SOCKETS_WAIT_FOREVER) {
        sem_acquire_blocking(&waiters[waiter]);
        return true;
    }

    return sem_acquire_timeout_ms(&waiters[waiter], ms);
}
