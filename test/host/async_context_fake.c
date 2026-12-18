/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * A poll-style async context for the host tests, on simulated time. Work
 * marked pending from the (simulated) interrupt runs at the next poll, as
 * it would at the next low-priority interrupt on hardware; at-time workers
 * run at the first poll at or after their time. Also supplies
 * usb_msc_default_context(), which a test can make fail.
 */

#include <stddef.h>

#include "async_context_fake.h"
#include "usb_host_mock.h"
#include "usb_msc.h"

static async_context_t contexts[2];
static bool default_unavailable;
static uint32_t polls_with_work;

absolute_time_t async_context_fake_now(void) {
    return usb_time_us();
}

static bool listed_when_pending(async_context_t *self, async_when_pending_worker_t *worker) {
    for (async_when_pending_worker_t *w = self->when_pending_list; w != NULL; w = w->next) {
        if (w == worker) {
            return true;
        }
    }
    return false;
}

static bool add_when_pending(async_context_t *self, async_when_pending_worker_t *worker) {
    if (!listed_when_pending(self, worker)) {
        worker->next = self->when_pending_list;
        self->when_pending_list = worker;
    }
    return true;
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
        if (w->next_time <= async_context_fake_now()) {
            remove_at_time(self, w);
            w->do_work(self, w);
            return true;
        }
    }
    return false;
}

static void poll(async_context_t *self) {
    bool worked = false;

    while (run_one_pending(self) || run_one_due(self)) {
        worked = true;
    }

    if (worked) {
        polls_with_work++;
    }
}

static void no_lock(async_context_t *self) {
    (void) self;
}

static const async_context_type_t fake_type = {
    .acquire_lock_blocking = no_lock,
    .release_lock = no_lock,
    .lock_check = no_lock,
    .execute_sync = execute_sync,
    .add_at_time_worker = add_at_time,
    .remove_at_time_worker = remove_at_time,
    .add_when_pending_worker = add_when_pending,
    .remove_when_pending_worker = remove_when_pending,
    .set_work_pending = set_work_pending,
    .poll = poll,
};

void async_context_fake_reset(void) {
    for (unsigned i = 0; i < 2; i++) {
        contexts[i] = (async_context_t) { .type = &fake_type };
    }
    default_unavailable = false;
    polls_with_work = 0;
}

async_context_t *async_context_fake_default(void) {
    return &contexts[0];
}

async_context_t *async_context_fake_other(void) {
    return &contexts[1];
}

void async_context_fake_poll_all(void) {
    async_context_poll(&contexts[0]);
    async_context_poll(&contexts[1]);
}

bool async_context_fake_work_pending(async_context_t *context) {
    for (async_when_pending_worker_t *w = context->when_pending_list; w != NULL; w = w->next) {
        if (w->work_pending) {
            return true;
        }
    }
    return false;
}

bool async_context_fake_timer_armed(async_context_t *context) {
    return context->at_time_list != NULL;
}

void async_context_fake_default_unavailable(bool unavailable) {
    default_unavailable = unavailable;
}

uint32_t async_context_fake_polls_with_work(void) {
    return polls_with_work;
}

async_context_t *usb_msc_default_context(void) {
    return default_unavailable ? NULL : &contexts[0];
}
