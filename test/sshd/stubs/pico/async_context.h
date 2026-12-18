/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The parts of the Pico SDK's pico/async_context.h that the stack uses,
 * for the host tests: the same structures and the same inline
 * wrappers over the context's type table, with absolute_time_t as
 * microseconds of simulated time. async_context_fake.c supplies the context.
 */

#ifndef _PICO_ASYNC_CONTEXT_H
#define _PICO_ASYNC_CONTEXT_H

#include <stdint.h>
#include <stdbool.h>

typedef uint64_t absolute_time_t;

typedef struct async_context async_context_t;

typedef struct async_work_on_timeout {
    struct async_work_on_timeout *next;
    void (*do_work)(async_context_t *context, struct async_work_on_timeout *timeout);
    absolute_time_t next_time;
    void *user_data;
} async_at_time_worker_t;

typedef struct async_when_pending_worker {
    struct async_when_pending_worker *next;
    void (*do_work)(async_context_t *context, struct async_when_pending_worker *worker);
    bool work_pending;
    void *user_data;
} async_when_pending_worker_t;

typedef struct async_context_type {
    uint16_t type;
    void (*acquire_lock_blocking)(async_context_t *self);
    void (*release_lock)(async_context_t *self);
    void (*lock_check)(async_context_t *self);
    uint32_t (*execute_sync)(async_context_t *context, uint32_t (*func)(void *param), void *param);
    bool (*add_at_time_worker)(async_context_t *self, async_at_time_worker_t *worker);
    bool (*remove_at_time_worker)(async_context_t *self, async_at_time_worker_t *worker);
    bool (*add_when_pending_worker)(async_context_t *self, async_when_pending_worker_t *worker);
    bool (*remove_when_pending_worker)(async_context_t *self, async_when_pending_worker_t *worker);
    void (*set_work_pending)(async_context_t *self, async_when_pending_worker_t *worker);
    void (*poll)(async_context_t *self);
} async_context_type_t;

struct async_context {
    const async_context_type_t *type;
    async_when_pending_worker_t *when_pending_list;
    async_at_time_worker_t *at_time_list;
    absolute_time_t next_time;
    uint16_t flags;
    uint8_t core_num;
};

/* Simulated time */
absolute_time_t async_context_fake_now(void);

static inline uint32_t async_context_execute_sync(async_context_t *context, uint32_t (*func)(void *param),
                                                  void *param) {
    return context->type->execute_sync(context, func, param);
}

static inline bool async_context_add_at_time_worker_in_ms(async_context_t *context, async_at_time_worker_t *worker,
                                                          uint32_t ms) {
    worker->next_time = async_context_fake_now() + (uint64_t) ms * 1000u;
    return context->type->add_at_time_worker(context, worker);
}

static inline bool async_context_remove_at_time_worker(async_context_t *context, async_at_time_worker_t *worker) {
    return context->type->remove_at_time_worker(context, worker);
}

static inline bool async_context_add_when_pending_worker(async_context_t *context,
                                                         async_when_pending_worker_t *worker) {
    return context->type->add_when_pending_worker(context, worker);
}

static inline bool async_context_remove_when_pending_worker(async_context_t *context,
                                                            async_when_pending_worker_t *worker) {
    return context->type->remove_when_pending_worker(context, worker);
}

static inline void async_context_acquire_lock_blocking(async_context_t *context) {
    context->type->acquire_lock_blocking(context);
}

static inline void async_context_release_lock(async_context_t *context) {
    context->type->release_lock(context);
}

static inline void async_context_set_work_pending(async_context_t *context, async_when_pending_worker_t *worker) {
    context->type->set_work_pending(context, worker);
}

static inline void async_context_poll(async_context_t *context) {
    if (context->type->poll) {
        context->type->poll(context);
    }
}

#endif /* _PICO_ASYNC_CONTEXT_H */
