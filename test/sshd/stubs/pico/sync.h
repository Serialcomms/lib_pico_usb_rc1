/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host stand-in for pico/sync.h: the harness is single-threaded, so the
 * console lock has nothing to do.
 */

#ifndef SSHD_HARNESS_PICO_SYNC_H
#define SSHD_HARNESS_PICO_SYNC_H

typedef struct {
    int unused;
} critical_section_t;

static inline void critical_section_init(critical_section_t *cs) {
    (void) cs;
}

static inline void critical_section_enter_blocking(critical_section_t *cs) {
    (void) cs;
}

static inline void critical_section_exit(critical_section_t *cs) {
    (void) cs;
}

#endif
