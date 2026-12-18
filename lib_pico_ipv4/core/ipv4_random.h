/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Internal: random numbers for DHCP transaction identifiers and jitter, TCP
 * initial sequence numbers and ports. The host tests (-DPICO_IPV4_HOST_TEST) supply their own.
 */

#ifndef PICO_IPV4_RANDOM_H
#define PICO_IPV4_RANDOM_H

#include <stdint.h>

#if defined(PICO_IPV4_HOST_TEST)

uint32_t ipv4_test_random(void);

static inline uint32_t ipv4_random(void) {
    return ipv4_test_random();
}

#else

#include "pico/rand.h"

static inline uint32_t ipv4_random(void) {
    return get_rand_32();
}

#endif

#endif /* PICO_IPV4_RANDOM_H */
