/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host stand-in for the parts of pico/time.h the SSH server uses: time is
 * the simulated clock of lib_pico_ipv4's host-test async context, which
 * the harness moves on by the wall clock.
 */

#ifndef SSHD_HARNESS_PICO_TIME_H
#define SSHD_HARNESS_PICO_TIME_H

#include "pico/async_context.h"

static inline absolute_time_t get_absolute_time(void) {
    return async_context_fake_now();
}

static inline uint32_t to_ms_since_boot(absolute_time_t t) {
    return (uint32_t) (t / 1000u);
}

#endif
