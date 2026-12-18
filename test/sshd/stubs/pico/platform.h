/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host stand-in for the parts of pico/platform.h the SSH server uses: one
 * core, never in an interrupt.
 */

#ifndef SSHD_HARNESS_PICO_PLATFORM_H
#define SSHD_HARNESS_PICO_PLATFORM_H

static inline unsigned int get_core_num(void) {
    return 0;
}

static inline unsigned int __get_current_exception(void) {
    return 0;
}

#endif
