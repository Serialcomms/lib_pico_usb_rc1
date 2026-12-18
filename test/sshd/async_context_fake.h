/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Control of the host tests' async context (async_context_fake.c).
 */

#ifndef ASYNC_CONTEXT_FAKE_H
#define ASYNC_CONTEXT_FAKE_H

#include <stdbool.h>
#include <stdint.h>

#include "pico/async_context.h"

/* Emptied, time back to zero, available as ipv4_default_context() */
void async_context_fake_reset(void);

async_context_t *async_context_fake(void);

/* What the low-priority interrupt would do: pending work, then due timers,
 * until neither is left */
void async_context_fake_run(void);

/* One worker, pending or due; false if there was none */
bool async_context_fake_run_one(void);

void async_context_fake_advance_ms(uint32_t ms);

/* For long spans (the fuzz targets): how long until the earliest at-time
 * worker is due, UINT32_MAX if none, and a jump to that time */
uint32_t async_context_fake_next_due_ms(void);
void async_context_fake_skip_ms(uint32_t ms);

bool async_context_fake_work_pending(void);
bool async_context_fake_timer_armed(void);
int async_context_fake_lock_depth(void);
uint32_t async_context_fake_locks_taken(void);
void async_context_fake_unavailable(bool unavailable);

#endif /* ASYNC_CONTEXT_FAKE_H */
