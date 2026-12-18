/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Watches for a far end that is no longer there. A USB host says nothing
 * when its network interface is taken down or loses its address: the
 * driver's link stays up. Once a second while it is, the watch looks for
 * two signs.
 *
 * Stalled: frames wait at the driver and the host reads none. The host has
 * stopped polling the endpoint.
 *
 * Silent: the host reads, and keepalives to the gateway bring nothing
 * back. The host has removed its address.
 *
 * Either takes the stack's link down until the sign reverses.
 *
 * Only for a link that provides transmit_pending(). Runs in the stack's
 * async context.
 */

#include "ipv4_internal.h"

#define WATCH_PERIOD_MS                 1000

static bool watch_is_wanted(void) {
    return PICO_IPV4_LINK_STALL_MS > 0 && ipv4_stack.link.transmit_pending != NULL;
}

static void arm_watch(void) {
    async_context_add_at_time_worker_in_ms(ipv4_stack.context, &ipv4_stack.watch_worker, WATCH_PERIOD_MS);
}

/* ------------------------------------------------------------------------- */
/* Whether what is sent is taken                                             */
/* ------------------------------------------------------------------------- */

static void note_far_end_taking(void) {
    ipv4_stack.watch_stalled_ms = 0;

    if (ipv4_stack.transmit_stalled) {
        ipv4_stack_set_transmit_stalled(false);
    }
}

static void note_no_progress(void) {
    if (ipv4_stack.transmit_stalled) {
        return;
    }

    ipv4_stack.watch_stalled_ms += WATCH_PERIOD_MS;

    if (ipv4_stack.watch_stalled_ms >= PICO_IPV4_LINK_STALL_MS) {
        ipv4_stack.counters.link_stalls++;
        ipv4_stack_set_transmit_stalled(true);
    }
}

/* ------------------------------------------------------------------------- */
/* Keepalive, and whether it is answered                                     */
/* ------------------------------------------------------------------------- */

static bool has_address(void) {
    return ipv4_stack.address != IPV4_ADDRESS_NONE;
}

static bool expects_an_answer(void) {
    return PICO_IPV4_LINK_KEEPALIVE_MISSES > 0 && ipv4_stack.watch_gateway != IPV4_ADDRESS_NONE;
}

/* A link taken as down loses a DHCP address, and the gateway with it; the
 * one last known is still the one to ask */
static void note_gateway(void) {
    if (has_address()) {
        ipv4_stack.watch_gateway = ipv4_stack.gateway;
    }
}

static ipv4_address_t keepalive_target(void) {
    if (ipv4_stack.watch_gateway != IPV4_ADDRESS_NONE) {
        return ipv4_stack.watch_gateway;
    }

    return ipv4_stack.address;
}

static void send_keepalive(void) {
    if (keepalive_target() == IPV4_ADDRESS_NONE) {
        return;
    }

    ipv4_stack.sending_keepalive = true;
    ipv4_arp_keepalive(keepalive_target());
    ipv4_stack.sending_keepalive = false;

    if (expects_an_answer() && ipv4_stack.watch_unanswered < UINT8_MAX) {
        ipv4_stack.watch_unanswered++;
    }
}

/* One unanswered is asked again a second later, so three lost in a row
 * take three seconds; a far end already known silent is asked at the
 * ordinary rate */
static uint32_t keepalive_interval_ms(void) {
    if (ipv4_stack.watch_unanswered > 0 && !ipv4_stack.far_end_silent) {
        return WATCH_PERIOD_MS;
    }

    return PICO_IPV4_LINK_KEEPALIVE_MS;
}

static bool answers_have_stopped(void) {
    return expects_an_answer() && !ipv4_stack.far_end_silent
           && ipv4_stack.watch_unanswered >= PICO_IPV4_LINK_KEEPALIVE_MISSES;
}

/* Any frame at all: the far end is there */
static void note_frame_received(void) {
    ipv4_stack.watch_quiet_ms = 0;
    ipv4_stack.watch_unanswered = 0;

    if (ipv4_stack.far_end_silent) {
        ipv4_stack_set_far_end_silent(false);
    }
}

static void note_nothing_received(void) {
    if (PICO_IPV4_LINK_KEEPALIVE_MS == 0) {
        return;
    }

    ipv4_stack.watch_quiet_ms += WATCH_PERIOD_MS;

    if (ipv4_stack.watch_quiet_ms < keepalive_interval_ms() || ipv4_stack.transmit_stalled) {
        return;
    }

    ipv4_stack.watch_quiet_ms = 0;

    if (answers_have_stopped()) {
        ipv4_stack.counters.link_silences++;
        ipv4_stack_set_far_end_silent(true);
    }

    send_keepalive();
}

static void watch_answers(void) {
    uint32_t rx_frames = ipv4_stack.counters.rx_frames;
    bool heard = rx_frames != ipv4_stack.watch_rx_frames_seen;

    ipv4_stack.watch_rx_frames_seen = rx_frames;
    note_gateway();

    if (heard) {
        note_frame_received();
    } else {
        note_nothing_received();
    }
}

/* ------------------------------------------------------------------------- */
/* The pass                                                                  */
/* ------------------------------------------------------------------------- */

/* The count is read before the pending state: a packet taken in between
 * shows as progress on the next pass at the latest */
static void watch_transmit(void) {
    uint32_t progress = ipv4_stack.transmit_progress;
    bool moved = progress != ipv4_stack.watch_progress_seen;
    bool pending = ipv4_stack.link.transmit_pending(ipv4_stack.link.driver);

    ipv4_stack.watch_progress_seen = progress;

    if (moved || !pending) {
        note_far_end_taking();
    } else {
        note_no_progress();
    }
}

static void watch_worker(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    watch_transmit();
    watch_answers();
    arm_watch();
}

void ipv4_link_watch_restart(bool driver_link_up) {
    async_context_remove_at_time_worker(ipv4_stack.context, &ipv4_stack.watch_worker);

    if (!driver_link_up || !watch_is_wanted()) {
        return;
    }

    ipv4_stack.watch_worker.do_work = watch_worker;
    ipv4_stack.watch_progress_seen = ipv4_stack.transmit_progress;
    ipv4_stack.watch_stalled_ms = 0;
    ipv4_stack.watch_quiet_ms = 0;
    ipv4_stack.watch_rx_frames_seen = ipv4_stack.counters.rx_frames;
    ipv4_stack.watch_gateway = IPV4_ADDRESS_NONE;
    ipv4_stack.watch_unanswered = 0;
    arm_watch();
}
