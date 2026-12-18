/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * A poll-style async context for the host tests, on simulated time. Work
 * marked pending from the (simulated) interrupt runs when the test runs the
 * context, as it would at the next low-priority interrupt on hardware;
 * at-time workers run once their time has come. Also supplies
 * ipv4_default_context(), which a test can make fail.
 */

#include <stddef.h>

#include "async_context_fake.h"
#include "seed_recorder.h"
#include "ipv4.h"

static async_context_t context;
static uint64_t now_us;
static bool unavailable;
static int lock_depth;
static uint32_t locks_taken;

absolute_time_t async_context_fake_now(void) {
    return now_us;
}

static bool remove_when_pending(async_context_t *self, async_when_pending_worker_t *worker) {
    for (async_when_pending_worker_t **p = &self->when_pending_list; *p != NULL; p = &(*p)->next) {
        if (*p == worker) {
            *p = worker->next;
            return true;
        }
    }
    return false;
}

static bool add_when_pending(async_context_t *self, async_when_pending_worker_t *worker) {
    remove_when_pending(self, worker);
    worker->next = self->when_pending_list;
    self->when_pending_list = worker;
    return true;
}

static bool remove_at_time(async_context_t *self, async_at_time_worker_t *worker) {
    for (async_at_time_worker_t **p = &self->at_time_list; *p != NULL; p = &(*p)->next) {
        if (*p == worker) {
            *p = worker->next;
            return true;
        }
    }
    return false;
}

static bool add_at_time(async_context_t *self, async_at_time_worker_t *worker) {
    remove_at_time(self, worker);
    worker->next = self->at_time_list;
    self->at_time_list = worker;
    return true;
}

static void set_work_pending(async_context_t *self, async_when_pending_worker_t *worker) {
    (void) self;
    worker->work_pending = true;
}

static uint32_t execute_sync(async_context_t *self, uint32_t (*func)(void *param), void *param) {
    (void) self;
    return func(param);
}

static void acquire_lock(async_context_t *self) {
    (void) self;
    lock_depth++;
    locks_taken++;
}

static void release_lock(async_context_t *self) {
    (void) self;
    lock_depth--;
}

static void lock_check(async_context_t *self) {
    (void) self;
}

static bool run_one_pending(async_context_t *self) {
    for (async_when_pending_worker_t *w = self->when_pending_list; w != NULL; w = w->next) {
        if (w->work_pending) {
            w->work_pending = false;
            w->do_work(self, w);
            return true;
        }
    }
    return false;
}

/* At-time workers are one-shot: removed before they run */
static bool run_one_due(async_context_t *self) {
    for (async_at_time_worker_t *w = self->at_time_list; w != NULL; w = w->next) {
        if (w->next_time <= now_us) {
            remove_at_time(self, w);
            w->do_work(self, w);
            return true;
        }
    }
    return false;
}

static const async_context_type_t fake_type = {
    .acquire_lock_blocking = acquire_lock,
    .release_lock = release_lock,
    .lock_check = lock_check,
    .execute_sync = execute_sync,
    .add_at_time_worker = add_at_time,
    .remove_at_time_worker = remove_at_time,
    .add_when_pending_worker = add_when_pending,
    .remove_when_pending_worker = remove_when_pending,
    .set_work_pending = set_work_pending,
};

void async_context_fake_reset(void) {
    context = (async_context_t) { .type = &fake_type };
    now_us = 0;
    unavailable = false;
    lock_depth = 0;
    locks_taken = 0;
}

async_context_t *async_context_fake(void) {
    return &context;
}

bool async_context_fake_run_one(void) {
    return run_one_pending(&context) || run_one_due(&context);
}

void async_context_fake_run(void) {
    while (async_context_fake_run_one()) {
    }
}

/* A second at a time, so a worker that re-arms itself runs as often as it
 * would on hardware */
void async_context_fake_advance_ms(uint32_t ms) {
    seed_recorder_advance_ms(ms);

    while (ms > 0) {
        uint32_t step = ms > 1000 ? 1000 : ms;

        now_us += (uint64_t) step * 1000u;
        ms -= step;
        async_context_fake_run();
    }
}

/* How long until the earliest at-time worker is due; UINT32_MAX if none */
uint32_t async_context_fake_next_due_ms(void) {
    uint64_t earliest = UINT64_MAX;

    for (async_at_time_worker_t *w = context.at_time_list; w != NULL; w = w->next) {
        if (w->next_time < earliest) {
            earliest = w->next_time;
        }
    }

    if (earliest == UINT64_MAX) {
        return UINT32_MAX;
    }
    if (earliest <= now_us) {
        return 0;
    }

    return (uint32_t) ((earliest - now_us + 999u) / 1000u);
}

/* Straight to a time, running nothing on the way: for a caller that has
 * asked async_context_fake_next_due_ms() and knows nothing is due before */
void async_context_fake_skip_ms(uint32_t ms) {
    now_us += (uint64_t) ms * 1000u;
    async_context_fake_run();
}

bool async_context_fake_work_pending(void) {
    for (async_when_pending_worker_t *w = context.when_pending_list; w != NULL; w = w->next) {
        if (w->work_pending) {
            return true;
        }
    }
    return false;
}

bool async_context_fake_timer_armed(void) {
    return context.at_time_list != NULL;
}

bool ipv4_context_lock_is_nested(void) {
    return lock_depth > 1;
}

int async_context_fake_lock_depth(void) {
    return lock_depth;
}

uint32_t async_context_fake_locks_taken(void) {
    return locks_taken;
}

void async_context_fake_unavailable(bool is_unavailable) {
    unavailable = is_unavailable;
}

async_context_t *ipv4_default_context(void) {
    return unavailable ? NULL : &context;
}
