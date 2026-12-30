/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * DHCP client state machine (RFC 2131 section 4.4).
 *
 *   link up ──► SELECTING ──offer──► REQUESTING ──ack──► CHECKING ──► BOUND
 *                   ▲                    │                  │           │ T1
 *                   │◄──nak, no answer───┘                  │           ▼
 *                   │◄──address in use: decline─────────────┘        RENEWING
 *                   │◄──nak, lease expired── REBINDING ◄──T2────────────┘
 *                                    ack from either ──► BOUND
 *
 * Everything runs in the stack's async context: the UDP handler, the link
 * listener and one at-time worker. That worker is the only clock. Each
 * state arms it for its next event and nothing runs in between, so a bound
 * client with hours to its renewal causes a timer interrupt an hour.
 */

#include <string.h>

#include "ipv4_dhcp.h"
#include "ipv4_udp.h"

#include "ipv4_internal.h"
#include "ipv4_dhcp_message.h"
#include "ipv4_platform.h"
#include "ipv4_random.h"

/* Retransmission (RFC 2131 section 4.1): 4 s doubling to 64 s, each
 * randomised by up to a second either way */
#define RETRY_FIRST_MS                  4000u

/* After a refusal the next DISCOVER waits this long, doubling with each
 * refusal in a row up to the limit: a server which offers and then refuses
 * is not asked again every second */
#define REFUSED_FIRST_MS                1000u
#define REFUSED_DOUBLINGS_LIMIT         6u
#define RETRY_LAST_MS                   64000u
#define RETRY_JITTER_MS                 1000u

/* REQUESTs for an offer before the offer is given up */
#define REQUEST_ATTEMPTS                4

/* Renewal is retried at half the time remaining, but no more often than
 * this (RFC 2131 section 4.4.5) */
#define RENEWAL_RETRY_MINIMUM_MS        60000u

/* A unicast renewal lost to an ARP miss is repeated once the answer is in */
#define UNSENT_RETRY_MS                 2000u

/* An at-time worker is armed in milliseconds, 32 bits of them. Longer
 * waits are made of pieces. */
#define WAIT_PIECE_MS                   3600000u

/* After declining an address the client "SHOULD wait a minimum of ten
 * seconds before restarting" (RFC 2131 section 3.1) */
#define DECLINE_WAIT_MS                 10000u

#define MS_PER_SECOND                   1000u

typedef enum {
    DHCP_IDLE,                          /* stopped, or the link is down */
    DHCP_SELECTING,
    DHCP_REQUESTING,
    DHCP_CHECKING,                      /* acknowledged; asking whether the address is in use */
    DHCP_BOUND,
    DHCP_RENEWING,
    DHCP_REBINDING,
} dhcp_state_t;

static struct {
    ipv4_dhcp_config_t config;
    bool started;
    dhcp_state_t state;
    bool bound;                         /* the stack has the lease's addresses */

    uint32_t transaction;
    ipv4_address_t offered_address;
    ipv4_address_t offering_server;
    uint8_t requests_sent;
    uint8_t refusals;                   /* NAKs since the last lease */
    uint32_t retry_ms;

    ipv4_dhcp_lease_t lease;
    uint64_t renewal_ms;                /* T1 */
    uint64_t rebinding_ms;              /* T2 */

    /* Since acquisition began; from the acknowledgement on, since the
     * REQUEST it answered was sent, which is when the lease began */
    uint64_t elapsed_ms;

    uint32_t exchange_began_ms;         /* the clock when this transaction started */
    uint32_t request_sent_ms;           /* the clock at the latest REQUEST */

    async_at_time_worker_t timer;
    uint64_t wait_ms;                   /* of the current wait, still to go */
    uint32_t armed_ms;                  /* the piece of it the timer is armed for */

    ipv4_link_listener_t link_listener;
} dhcp;

/* ------------------------------------------------------------------------- */
/* Timer                                                                     */
/* ------------------------------------------------------------------------- */

static void arm_timer(void) {
    dhcp.armed_ms = dhcp.wait_ms > WAIT_PIECE_MS ? WAIT_PIECE_MS : (uint32_t) dhcp.wait_ms;
    async_context_add_at_time_worker_in_ms(ipv4_stack.context, &dhcp.timer, dhcp.armed_ms);
}

static void cancel_wait(void) {
    async_context_remove_at_time_worker(ipv4_stack.context, &dhcp.timer);
    dhcp.wait_ms = 0;
}

/* on_timeout() runs when the wait is over */
static void wait_for(uint64_t ms) {
    cancel_wait();
    dhcp.wait_ms = ms;
    arm_timer();
}

static uint32_t jittered(uint32_t ms) {
    return ms - RETRY_JITTER_MS + ipv4_random() % (2 * RETRY_JITTER_MS + 1);
}

/* The current retransmission interval, randomised; the next is doubled */
static uint32_t next_retry_ms(void) {
    uint32_t ms = jittered(dhcp.retry_ms);

    if (dhcp.retry_ms < RETRY_LAST_MS) {
        dhcp.retry_ms *= 2;
    }

    return ms;
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

static void begin_transaction(void) {
    dhcp.transaction = ipv4_random();
    dhcp.exchange_began_ms = ipv4_now_ms();
}

/* The secs field: how long this transaction has been going */
static uint16_t seconds_in_transaction(void) {
    uint32_t seconds = (ipv4_now_ms() - dhcp.exchange_began_ms) / MS_PER_SECOND;

    return seconds > UINT16_MAX ? UINT16_MAX : (uint16_t) seconds;
}

static bool send_message(dhcp_request_t *request, ipv4_address_t destination) {
    uint16_t len;

    request->transaction = dhcp.transaction;
    len = dhcp_message_build(ipv4_udp_payload(), ipv4_stack.link.mac_address, request);

    return ipv4_udp_send(DHCP_CLIENT_PORT, destination, DHCP_SERVER_PORT, len);
}

static bool send_client_message(dhcp_request_t *request, ipv4_address_t destination) {
    request->seconds = seconds_in_transaction();
    request->hostname = dhcp.config.hostname;

    return send_message(request, destination);
}

/* The lease runs from when the REQUEST that is acknowledged was sent
 * (RFC 2131 section 4.4.1), taken to be the latest */
static bool send_request(dhcp_request_t *request, ipv4_address_t destination) {
    dhcp.request_sent_ms = ipv4_now_ms();
    return send_client_message(request, destination);
}

static void send_discover(void) {
    dhcp_request_t request = { .type = DHCP_DISCOVER };

    (void) send_client_message(&request, IPV4_ADDRESS_BROADCAST);
}

/* Broadcast, so that the servers not chosen see it and withdraw their
 * offers */
static void send_selecting_request(void) {
    dhcp_request_t request = {
        .type = DHCP_REQUEST,
        .requested_address = dhcp.offered_address,
        .server = dhcp.offering_server,
    };

    (void) send_request(&request, IPV4_ADDRESS_BROADCAST);
}

/* Broadcast, with the address and the server and nothing else: secs is 0
 * and the client's own options are left out (RFC 2131 table 5) */
static void send_decline(void) {
    dhcp_request_t request = {
        .type = DHCP_DECLINE,
        .requested_address = dhcp.lease.address,
        .server = dhcp.lease.server,
    };

    (void) send_message(&request, IPV4_ADDRESS_BROADCAST);
}

/* To the leasing server when renewing, to anyone when rebinding. The
 * address is in ciaddr, and neither option 50 nor 54 is sent
 * (RFC 2131 table 5). */
static bool send_renewal_request(ipv4_address_t destination) {
    dhcp_request_t request = {
        .type = DHCP_REQUEST,
        .client_address = dhcp.lease.address,
    };

    return send_request(&request, destination);
}

/* ------------------------------------------------------------------------- */
/* Lease                                                                     */
/* ------------------------------------------------------------------------- */

/* Counts starts and stops. The application's callback may stop or restart
 * the client, and whoever called it must then leave the state alone. */
static uint32_t runs;

/* False if the callback stopped or restarted the client */
static bool notify(bool bound) {
    uint32_t run = runs;

    if (dhcp.config.changed != NULL) {
        dhcp.config.changed(bound, dhcp.config.callback_context);
    }

    return run == runs;
}

/* False if the callback stopped or restarted the client */
static bool lose_lease(void) {
    if (!dhcp.bound) {
        return true;
    }

    dhcp.bound = false;
    ipv4_stack_apply_addresses(IPV4_ADDRESS_NONE, IPV4_ADDRESS_NONE, IPV4_ADDRESS_NONE);
    return notify(false);
}

/* The mask of the address's class, for a server that sends none */
static ipv4_address_t classful_netmask(ipv4_address_t address) {
    if ((address & 0x80000000u) == 0) {
        return 0xFF000000u;
    }

    return (address & 0x40000000u) == 0 ? 0xFFFF0000u : 0xFFFFFF00u;
}

/* An address a host can have: not in 0/8 or 127/8, not multicast or
 * above */
static bool is_host_address(ipv4_address_t address) {
    uint8_t first = (uint8_t) (address >> 24);

    return first != 0 && first != 127 && first < 224;
}

/* Ones, then zeros, with room for a host: /1 to /30 */
static bool is_usable_netmask(ipv4_address_t netmask) {
    ipv4_address_t host_bits = ~netmask;

    return (host_bits & (host_bits + 1)) == 0 && host_bits > 1 && netmask != 0;
}

static ipv4_address_t netmask_of(const dhcp_reply_t *reply) {
    return reply->netmask != 0 ? reply->netmask : classful_netmask(reply->address);
}

/* Not the subnet's own address or its broadcast address */
static bool is_host_of_subnet(ipv4_address_t address, ipv4_address_t netmask) {
    ipv4_address_t host = address & ~netmask;

    return host != 0 && host != ~netmask;
}

/* What the server gives must make a configuration that can work: a lease
 * that could not is ignored, as no answer at all */
static bool lease_is_usable(const dhcp_reply_t *reply) {
    ipv4_address_t netmask = netmask_of(reply);

    return is_host_address(reply->address) && is_usable_netmask(netmask)
           && is_host_of_subnet(reply->address, netmask);
}

/* T1 and T2 as the server gave them if they are in order, else half and
 * seven eighths of the lease (RFC 2131 section 4.4.5) */
static void set_renewal_times(const dhcp_reply_t *reply) {
    uint64_t lease_ms = (uint64_t) reply->lease_seconds * MS_PER_SECOND;
    bool in_order = reply->renewal_seconds != 0 && reply->renewal_seconds < reply->rebinding_seconds
                    && reply->rebinding_seconds < reply->lease_seconds;

    if (in_order) {
        dhcp.renewal_ms = (uint64_t) reply->renewal_seconds * MS_PER_SECOND;
        dhcp.rebinding_ms = (uint64_t) reply->rebinding_seconds * MS_PER_SECOND;
    } else {
        dhcp.renewal_ms = lease_ms / 2;
        dhcp.rebinding_ms = lease_ms * 7 / 8;
    }
}

/* An acknowledgement need not name its server */
static ipv4_address_t leasing_server(const dhcp_reply_t *reply) {
    if (is_host_address(reply->server)) {
        return reply->server;
    }

    return dhcp.state == DHCP_REQUESTING ? dhcp.offering_server : dhcp.lease.server;
}

/* A router that is not a neighbour, or is this host, routes nothing */
static ipv4_address_t usable_router(const dhcp_reply_t *reply) {
    ipv4_address_t netmask = netmask_of(reply);
    bool is_neighbour = ((reply->router ^ reply->address) & netmask) == 0
                        && is_host_of_subnet(reply->router, netmask) && reply->router != reply->address;

    return is_neighbour ? reply->router : IPV4_ADDRESS_NONE;
}

static void record_lease(const dhcp_reply_t *reply) {
    dhcp.lease = (ipv4_dhcp_lease_t) {
        .address = reply->address,
        .netmask = netmask_of(reply),
        .gateway = usable_router(reply),
        .dns_server = reply->dns_server,
        .server = leasing_server(reply),
        .lease_seconds = reply->lease_seconds,
    };

    set_renewal_times(reply);
}

static bool stack_has_lease_addresses(void) {
    return dhcp.bound && ipv4_stack.address == dhcp.lease.address && ipv4_stack.netmask == dhcp.lease.netmask
           && ipv4_stack.gateway == dhcp.lease.gateway;
}

/* A renewal that changes nothing is not reported, and leaves the stack's
 * resolved neighbours alone. False if the callback stopped or restarted
 * the client. */
static bool apply_lease(void) {
    if (stack_has_lease_addresses()) {
        return true;
    }

    ipv4_stack_apply_addresses(dhcp.lease.address, dhcp.lease.netmask, dhcp.lease.gateway);
    ipv4_arp_announce();
    dhcp.bound = true;
    return notify(true);
}

/* ------------------------------------------------------------------------- */
/* State changes                                                             */
/* ------------------------------------------------------------------------- */

/* The first DISCOVER follows a short random wait: RFC 2131 section 4.4.1
 * asks for one to ten seconds, to spread out machines powered up together,
 * which a USB device is not */
static void begin_discovery_in(uint32_t ms) {
    ipv4_arp_probe_end();
    dhcp.state = DHCP_SELECTING;
    dhcp.retry_ms = RETRY_FIRST_MS;
    dhcp.elapsed_ms = 0;
    begin_transaction();

    wait_for(ms);
}

static void begin_discovery(void) {
    begin_discovery_in(ipv4_random() % (PICO_IPV4_DHCP_START_DELAY_MS + 1u));
}

static void begin_discovery_after_refusal(void) {
    uint32_t doublings = dhcp.refusals < REFUSED_DOUBLINGS_LIMIT ? dhcp.refusals : REFUSED_DOUBLINGS_LIMIT;
    uint32_t base_ms = REFUSED_FIRST_MS << doublings;

    if (dhcp.refusals < UINT8_MAX) {
        dhcp.refusals++;
    }

    begin_discovery_in(base_ms + ipv4_random() % (REFUSED_FIRST_MS + 1u));
}

static void discover_again(void) {
    send_discover();
    wait_for(next_retry_ms());
}

/* An offer not confirmed after REQUEST_ATTEMPTS is forgotten */
static void request_again(void) {
    if (dhcp.requests_sent >= REQUEST_ATTEMPTS) {
        begin_discovery();
        return;
    }

    send_selecting_request();
    dhcp.requests_sent++;
    wait_for(next_retry_ms());
}

static void accept_offer(const dhcp_reply_t *offer) {
    dhcp.state = DHCP_REQUESTING;
    dhcp.offered_address = offer->address;
    dhcp.offering_server = offer->server;
    dhcp.requests_sent = 0;
    dhcp.retry_ms = RETRY_FIRST_MS;

    request_again();
}

/* Half of what remains, at least a minute, and never past the deadline */
static uint64_t renewal_retry_ms(uint64_t remaining_ms, bool sent) {
    uint64_t ms = remaining_ms / 2;

    if (ms < RENEWAL_RETRY_MINIMUM_MS) {
        ms = RENEWAL_RETRY_MINIMUM_MS;
    }

    if (!sent) {
        ms = UNSENT_RETRY_MS;
    }

    return ms < remaining_ms ? ms : remaining_ms;
}

static void renew(void) {
    bool sent;

    if (dhcp.state == DHCP_BOUND) {
        begin_transaction();
    }

    dhcp.state = DHCP_RENEWING;
    sent = send_renewal_request(dhcp.lease.server);
    wait_for(renewal_retry_ms(dhcp.rebinding_ms - dhcp.elapsed_ms, sent));
}

static void rebind(uint64_t lease_ms) {
    dhcp.state = DHCP_REBINDING;
    (void) send_renewal_request(IPV4_ADDRESS_BROADCAST);
    wait_for(renewal_retry_ms(lease_ms - dhcp.elapsed_ms, true));
}

/* Where the lease stands, and what is due */
static void continue_lease(void) {
    uint64_t lease_ms = (uint64_t) dhcp.lease.lease_seconds * MS_PER_SECOND;

    if (dhcp.elapsed_ms >= lease_ms) {
        if (lose_lease()) {
            begin_discovery();
        }
    } else if (dhcp.elapsed_ms >= dhcp.rebinding_ms) {
        rebind(lease_ms);
    } else if (dhcp.elapsed_ms >= dhcp.renewal_ms) {
        renew();
    } else {
        wait_for(dhcp.renewal_ms - dhcp.elapsed_ms);
    }
}

static void enter_bound(void) {
    dhcp.state = DHCP_BOUND;

    if (!apply_lease()) {
        return;
    }

    if (dhcp.lease.lease_seconds != IPV4_DHCP_LEASE_INFINITE) {
        continue_lease();
    }
}

/* RFC 2131 section 4.4.1: "The client SHOULD perform a check on the
 * suggested address to ensure that the address is not already in use" */
static void check_address(void) {
    dhcp.state = DHCP_CHECKING;
    ipv4_arp_probe(dhcp.lease.address);
    wait_for(PICO_IPV4_DHCP_PROBE_WAIT_MS);
}

/* "If the network address appears to be in use, the client MUST send a
 * DHCPDECLINE message to the server" */
static void finish_address_check(void) {
    bool in_use = ipv4_arp_probe_found_owner();

    ipv4_arp_probe_end();

    if (in_use) {
        send_decline();
        begin_discovery_in(DECLINE_WAIT_MS);
    } else {
        enter_bound();
    }
}

/* An address not held before is checked before it is used. A renewal's is
 * in use already, by this station. */
static void take_acknowledgement(const dhcp_reply_t *ack) {
    bool is_new_address = dhcp.state == DHCP_REQUESTING;

    dhcp.refusals = 0;
    record_lease(ack);
    cancel_wait();
    dhcp.elapsed_ms = ipv4_now_ms() - dhcp.request_sent_ms;

    if (is_new_address && PICO_IPV4_DHCP_PROBE_WAIT_MS > 0) {
        check_address();
    } else {
        enter_bound();
    }
}

static void on_timeout(void) {
    switch (dhcp.state) {
        case DHCP_SELECTING:
            discover_again();
            break;

        case DHCP_REQUESTING:
            request_again();
            break;

        case DHCP_CHECKING:
            finish_address_check();
            break;

        case DHCP_BOUND:
        case DHCP_RENEWING:
        case DHCP_REBINDING:
            continue_lease();
            break;

        case DHCP_IDLE:
        default:
            break;
    }
}

static void timer_worker(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    dhcp.elapsed_ms += dhcp.armed_ms;
    dhcp.wait_ms -= dhcp.armed_ms;

    if (dhcp.wait_ms > 0) {
        arm_timer();
    } else {
        on_timeout();
    }
}

/* ------------------------------------------------------------------------- */
/* Replies                                                                   */
/* ------------------------------------------------------------------------- */

static bool awaiting_acknowledgement(void) {
    return dhcp.state == DHCP_REQUESTING || dhcp.state == DHCP_RENEWING || dhcp.state == DHCP_REBINDING;
}

static bool offer_is_usable(const dhcp_reply_t *reply) {
    return lease_is_usable(reply) && is_host_address(reply->server);
}

/* While requesting, only the chosen server's word counts */
static bool is_from_awaited_server(const dhcp_reply_t *reply) {
    return dhcp.state != DHCP_REQUESTING || reply->server == IPV4_ADDRESS_NONE
           || reply->server == dhcp.offering_server;
}

/* The address asked for: a server does not acknowledge another */
static ipv4_address_t awaited_address(void) {
    return dhcp.state == DHCP_REQUESTING ? dhcp.offered_address : dhcp.lease.address;
}

static bool acknowledgement_is_usable(const dhcp_reply_t *reply) {
    return lease_is_usable(reply) && reply->lease_seconds != 0 && reply->address == awaited_address();
}

static void on_reply(const dhcp_reply_t *reply) {
    if (dhcp.state == DHCP_SELECTING && reply->type == DHCP_OFFER && offer_is_usable(reply)) {
        accept_offer(reply);
        return;
    }

    if (!awaiting_acknowledgement() || !is_from_awaited_server(reply)) {
        return;
    }

    if (reply->type == DHCP_ACK && acknowledgement_is_usable(reply)) {
        take_acknowledgement(reply);
    } else if (reply->type == DHCP_NAK) {
        if (lose_lease()) {
            begin_discovery_after_refusal();
        }
    }
}

static void on_datagram(const ipv4_udp_datagram_t *datagram, void *context) {
    dhcp_reply_t reply;

    (void) context;

    if (datagram->source_port != DHCP_SERVER_PORT) {
        return;
    }

    if (dhcp_message_parse(datagram->data, datagram->len, ipv4_stack.link.mac_address, dhcp.transaction, &reply)) {
        on_reply(&reply);
    }
}

/* ------------------------------------------------------------------------- */
/* Link                                                                      */
/* ------------------------------------------------------------------------- */

static void halt(void) {
    cancel_wait();
    ipv4_arp_probe_end();
    dhcp.state = DHCP_IDLE;
    (void) lose_lease();
}

/* The lease is not kept across a link loss: the far end may be another
 * network when the link returns */
static void on_link_changed(bool up) {
    if (!dhcp.started) {                /* stopped */
        return;
    }

    if (up) {
        begin_discovery();
    } else {
        halt();
    }
}

/* ------------------------------------------------------------------------- */
/* Thread code                                                               */
/* ------------------------------------------------------------------------- */

/* False after an ipv4_init() since the client was started: its port, its
 * listener and the addresses it set went with the old stack */
static bool is_running(void) {
    return dhcp.started && ipv4_stack_is_link_listener(&dhcp.link_listener);
}

static void stop_locked(void) {
    uint32_t run;

    if (!is_running()) {
        return;
    }

    run = ++runs;
    halt();

    if (run != runs) {                  /* restarted by the callback */
        return;
    }

    ipv4_udp_unbind(DHCP_CLIENT_PORT);
    dhcp.started = false;
}

/* ipv4_init() is about to replace the stack: the port, the listener and
 * the addresses go with it, and the timer must not outlive it */
static void before_stack_reset(void) {
    cancel_wait();
    ipv4_arp_probe_end();
    dhcp.started = false;
    runs++;
}

static ipv4_reset_hook_t reset_hook = { .before_reset = before_stack_reset };

/* An address set by hand gives way to the client. With it in place, a
 * server's offer, addressed to the address offered, would be dropped as
 * another host's. */
static void withdraw_configured_address(void) {
    if (ipv4_stack.address != IPV4_ADDRESS_NONE) {
        ipv4_stack_apply_addresses(IPV4_ADDRESS_NONE, IPV4_ADDRESS_NONE, IPV4_ADDRESS_NONE);
    }
}

static bool start_locked(const ipv4_dhcp_config_t *config) {
    static const ipv4_dhcp_config_t no_config;
    ipv4_link_listener_t *listed_after;

    /* The listener stays in the stack's list across a stop and a restart,
     * so its link is kept through the clearing */
    stop_locked();
    listed_after = ipv4_stack_is_link_listener(&dhcp.link_listener) ? dhcp.link_listener.next : NULL;
    memset(&dhcp, 0, sizeof(dhcp));
    runs++;
    dhcp.link_listener.next = listed_after;
    dhcp.config = config != NULL ? *config : no_config;
    dhcp.timer.do_work = timer_worker;
    dhcp.link_listener.link_changed = on_link_changed;

    if (!ipv4_udp_bind(DHCP_CLIENT_PORT, on_datagram, NULL)) {
        return false;
    }

    ipv4_stack_add_link_listener(&dhcp.link_listener);
    ipv4_stack_add_reset_hook(&reset_hook);
    dhcp.started = true;
    withdraw_configured_address();

    if (ipv4_stack.link_up) {
        begin_discovery();
    }

    return true;
}

bool ipv4_dhcp_start(const ipv4_dhcp_config_t *config) {
    bool started;

    if (ipv4_stack.context == NULL) {
        return false;
    }

    async_context_acquire_lock_blocking(ipv4_stack.context);
    started = start_locked(config);
    async_context_release_lock(ipv4_stack.context);

    return started;
}

/* The link listener stays in the stack's list, and does nothing */
void ipv4_dhcp_stop(void) {
    if (ipv4_stack.context == NULL) {
        return;
    }

    async_context_acquire_lock_blocking(ipv4_stack.context);
    stop_locked();
    async_context_release_lock(ipv4_stack.context);
}

bool ipv4_dhcp_bound(void) {
    return is_running() && dhcp.bound;
}

const ipv4_dhcp_lease_t *ipv4_dhcp_lease(void) {
    return &dhcp.lease;
}
