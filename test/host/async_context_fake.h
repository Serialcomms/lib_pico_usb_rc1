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

/* Both contexts emptied, the default one available */
void async_context_fake_reset(void);

/* The one usb_msc_default_context() hands out, and a second for a test
 * that passes its own */
async_context_t *async_context_fake_default(void);
async_context_t *async_context_fake_other(void);

/* What the low-priority interrupt would do: pending work, then due timers */
void async_context_fake_poll_all(void);

bool async_context_fake_work_pending(async_context_t *context);
bool async_context_fake_timer_armed(async_context_t *context);
void async_context_fake_default_unavailable(bool unavailable);
uint32_t async_context_fake_polls_with_work(void);

#endif /* ASYNC_CONTEXT_FAKE_H */
