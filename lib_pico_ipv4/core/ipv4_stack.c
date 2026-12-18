/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The stack's place in its async context: one when-pending worker that
 * applies link changes and reads frames, and a one-second at-time worker
 * for whatever ages.
 *
 * The link driver's interrupt never touches stack state. It sets a flag
 * where there is one and marks the worker pending, which is the one async
 * context call that is safe from any interrupt on either core.
 */

#include <string.h>

#include "ipv4_internal.h"
#include "ipv4_platform.h"

#define TICK_MS                         1000

ipv4_stack_t ipv4_stack;

static uint32_t generation;

/* Not in ipv4_stack: it survives ipv4_init() */
static ipv4_reset_hook_t *reset_hooks;

/* ------------------------------------------------------------------------- */
/* Link events: any interrupt, either core                                   */
/* ------------------------------------------------------------------------- */

static void wake_worker(void) {
    if (ipv4_stack.context != NULL) {
        async_context_set_work_pending(ipv4_stack.context, &ipv4_stack.service_worker);
    }
}

void ipv4_link_frames_available(void) {
    wake_worker();
}

void ipv4_link_write_ready(void) {
    ipv4_stack.write_ready_pending = true;
    ipv4_memory_barrier();

    wake_worker();
}

/* Only the driver's interrupt writes the count */
void ipv4_link_transmit_progress(void) {
    ipv4_stack.transmit_progress++;
}

void ipv4_link_state_changed(bool up) {
    ipv4_stack.link_reported = up;
    ipv4_memory_barrier();              /* the state before the flag */
    ipv4_stack.link_pending = true;
    ipv4_memory_barrier();

    wake_worker();
}

/* ------------------------------------------------------------------------- */
/* Worker                                                                    */
/* ------------------------------------------------------------------------- */

static void notify_link_listeners(bool up) {
    for (ipv4_link_listener_t *listener = ipv4_stack.link_listeners; listener != NULL; listener = listener->next) {
        listener->link_changed(up);
    }
}

bool ipv4_stack_is_link_listener(const ipv4_link_listener_t *wanted) {
    for (const ipv4_link_listener_t *listener = ipv4_stack.link_listeners; listener != NULL;
         listener = listener->next) {
        if (listener == wanted) {
            return true;
        }
    }

    return false;
}

void ipv4_stack_add_link_listener(ipv4_link_listener_t *listener) {
    if (ipv4_stack_is_link_listener(listener)) {
        return;
    }

    listener->next = ipv4_stack.link_listeners;
    ipv4_stack.link_listeners = listener;
}

void ipv4_stack_add_address_listener(ipv4_address_listener_t *wanted) {
    for (const ipv4_address_listener_t *listener = ipv4_stack.address_listeners; listener != NULL;
         listener = listener->next) {
        if (listener == wanted) {
            return;
        }
    }

    wanted->next = ipv4_stack.address_listeners;
    ipv4_stack.address_listeners = wanted;
}

static void notify_address_listeners(void) {
    for (ipv4_address_listener_t *listener = ipv4_stack.address_listeners; listener != NULL;
         listener = listener->next) {
        listener->addresses_changed();
    }
}

uint32_t ipv4_stack_generation(void) {
    return generation;
}

/* The link the rest of the stack sees: up at the driver, with a far end
 * that takes what it is sent and answers */
static void apply_link_state(void) {
    bool up = ipv4_stack.driver_link_up && !ipv4_stack.transmit_stalled && !ipv4_stack.far_end_silent;

    if (up == ipv4_stack.link_up) {
        return;
    }

    ipv4_stack.link_up = up;

    /* The far end may be a different machine next time */
    if (!up) {
        ipv4_arp_flush();
    }

    notify_link_listeners(up);

    if (ipv4_stack.link_changed != NULL) {
        ipv4_stack.link_changed(up, ipv4_stack.callback_context);
    }
}

void ipv4_stack_set_transmit_stalled(bool stalled) {
    ipv4_stack.transmit_stalled = stalled;
    apply_link_state();
}

void ipv4_stack_set_far_end_silent(bool silent) {
    ipv4_stack.far_end_silent = silent;
    apply_link_state();
}

/* The flag is cleared before the state is read: a change recorded in
 * between sets it again and is applied on the next run, not lost */
static void apply_link_change(void) {
    bool up;

    ipv4_stack.link_pending = false;
    ipv4_memory_barrier();
    up = ipv4_stack.link_reported;

    if (up != ipv4_stack.driver_link_up) {
        ipv4_stack.driver_link_up = up;
        ipv4_stack.transmit_stalled = false;
        ipv4_stack.far_end_silent = false;
        ipv4_link_watch_restart(up);
    }

    apply_link_state();
}

/* The flag is cleared first: room reported during the call sets it again */
static void tell_write_ready(void) {
    ipv4_stack.write_ready_pending = false;
    ipv4_memory_barrier();

    if (ipv4_stack.write_ready != NULL) {
        ipv4_stack.write_ready();
    }
}

/* True if the pass ended with frames possibly still waiting */
static bool receive_frames(void) {
    for (uint8_t taken = 0; taken < PICO_IPV4_FRAMES_PER_PASS; taken++) {
        uint16_t len = ipv4_stack.link.read_frame(ipv4_stack.link.driver, ipv4_stack.rx_frame,
                                                  sizeof(ipv4_stack.rx_frame));

        if (len == 0) {
            return false;
        }

        ipv4_stack.counters.rx_frames++;
        ipv4_ethernet_input(ipv4_stack.rx_frame, len);
    }

    return true;
}

/* A frame that arrives after the last read marks the worker pending again
 * from the driver's interrupt, so stopping at an empty read loses nothing */
static void service_worker(async_context_t *context, async_when_pending_worker_t *worker) {
    if (ipv4_stack.link_pending) {
        apply_link_change();
    }

    if (ipv4_stack.write_ready_pending) {
        tell_write_ready();
    }

    if (receive_frames()) {
        async_context_set_work_pending(context, worker);
    }
}

/* ------------------------------------------------------------------------- */
/* Tick                                                                      */
/* ------------------------------------------------------------------------- */

static void arm_tick(void) {
    ipv4_stack.tick_armed = async_context_add_at_time_worker_in_ms(ipv4_stack.context, &ipv4_stack.tick_worker,
                                                                    TICK_MS);
}

void ipv4_stack_request_tick(void) {
    if (!ipv4_stack.tick_armed) {
        arm_tick();
    }
}

/* At-time workers are one-shot. Not re-armed with nothing left to age, so
 * an idle stack causes no timer interrupts. */
static void tick_worker(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    ipv4_stack.tick_armed = false;

    if (ipv4_arp_tick()) {
        arm_tick();
    }
}

/* ------------------------------------------------------------------------- */
/* Set-up                                                                    */
/* ------------------------------------------------------------------------- */

void ipv4_stack_add_reset_hook(ipv4_reset_hook_t *hook) {
    if (hook->listed) {
        return;
    }

    hook->listed = true;
    hook->next = reset_hooks;
    reset_hooks = hook;
}

static void run_reset_hooks(void) {
    for (ipv4_reset_hook_t *hook = reset_hooks; hook != NULL; hook = hook->next) {
        hook->before_reset();
    }
}

/* A second ipv4_init() replaces the first, which the host tests rely on */
static void detach_from_context(void) {
    if (ipv4_stack.context == NULL) {
        return;
    }

    run_reset_hooks();

    async_context_remove_when_pending_worker(ipv4_stack.context, &ipv4_stack.service_worker);
    async_context_remove_at_time_worker(ipv4_stack.context, &ipv4_stack.tick_worker);
    ipv4_link_watch_restart(false);
}

static void copy_config(const ipv4_config_t *config) {
    ipv4_stack.address = config->address;
    ipv4_stack.netmask = config->netmask;
    ipv4_stack.gateway = config->gateway;
    ipv4_stack.claim_frame = config->claim_frame;
    ipv4_stack.link_changed = config->link_changed;
    ipv4_stack.echo_answered = config->echo_answered;
    ipv4_stack.callback_context = config->callback_context;
}

bool ipv4_init(const ipv4_link_t *link, const ipv4_config_t *config) {
    static const ipv4_config_t no_config;
    async_context_t *context;

    if (config == NULL) {
        config = &no_config;
    }

    context = config->context != NULL ? config->context : ipv4_default_context();

    if (context == NULL || link == NULL || link->read_frame == NULL || link->write_frame == NULL) {
        return false;
    }

    detach_from_context();
    ipv4_multicast_reset();
    memset(&ipv4_stack, 0, sizeof(ipv4_stack));
    generation++;

    ipv4_stack.link = *link;
    copy_config(config);

    ipv4_arp_flush();
    ipv4_ip_reset();
    ipv4_icmp_init();
    ipv4_udp_init();

    ipv4_stack.service_worker.do_work = service_worker;
    ipv4_stack.tick_worker.do_work = tick_worker;

    /* Last: link events are ignored until the context is set */
    ipv4_stack.context = context;

    return async_context_add_when_pending_worker(context, &ipv4_stack.service_worker);
}

/* ------------------------------------------------------------------------- */
/* Thread code                                                               */
/* ------------------------------------------------------------------------- */

void ipv4_stack_apply_addresses(ipv4_address_t address, ipv4_address_t netmask, ipv4_address_t gateway) {
    ipv4_stack.address = address;
    ipv4_stack.netmask = netmask;
    ipv4_stack.gateway = gateway;
    ipv4_arp_flush();
    notify_address_listeners();
}

void ipv4_set_addresses(ipv4_address_t address, ipv4_address_t netmask, ipv4_address_t gateway) {
    async_context_acquire_lock_blocking(ipv4_stack.context);
    ipv4_stack_apply_addresses(address, netmask, gateway);
    async_context_release_lock(ipv4_stack.context);
}

async_context_t *ipv4_context(void) {
    return ipv4_stack.context;
}

ipv4_address_t ipv4_address(void) {
    return ipv4_stack.address;
}

ipv4_address_t ipv4_netmask(void) {
    return ipv4_stack.netmask;
}

ipv4_address_t ipv4_gateway(void) {
    return ipv4_stack.gateway;
}

bool ipv4_link_up(void) {
    return ipv4_stack.link_up;
}

const ipv4_counters_t *ipv4_counters(void) {
    return &ipv4_stack.counters;
}
