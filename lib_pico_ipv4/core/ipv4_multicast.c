/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Multicast group membership and the host side of IGMPv2 (RFC 2236).
 *
 * A group is reported when joined and once more a random time later, and
 * again whenever the link comes up or this host's address changes. A
 * query is answered after a random delay, unless another member's report
 * for the group is heard first. Each group has one at-time worker for
 * whichever of those is due; an idle member arms nothing.
 *
 * Nothing here runs until the first join, which registers the protocol and
 * the listeners, so an application without multicast links only the two
 * functions the stack itself calls.
 */

#include <string.h>

#include "ipv4_multicast.h"

#include "ipv4_internal.h"
#include "ipv4_platform.h"
#include "ipv4_random.h"

#define IGMP_BYTES                      8
#define IGMP_TYPE_OFFSET                0
#define IGMP_MAX_RESPONSE_OFFSET        1       /* tenths of a second */
#define IGMP_CHECKSUM_OFFSET            2
#define IGMP_GROUP_OFFSET               4

#define IGMP_MEMBERSHIP_QUERY           0x11
#define IGMP_V1_MEMBERSHIP_REPORT       0x12
#define IGMP_V2_MEMBERSHIP_REPORT       0x16
#define IGMP_LEAVE_GROUP                0x17

#define IGMP_TTL                        1

#define ALL_SYSTEMS_GROUP               IPV4_ADDRESS(224, 0, 0, 1)
#define ALL_ROUTERS_GROUP               IPV4_ADDRESS(224, 0, 0, 2)
#define MULTICAST_PREFIX                0xE0000000u
#define MULTICAST_MASK                  0xF0000000u

/* RFC 2236 section 8 */
#define UNSOLICITED_REPORT_INTERVAL_MS  10000u
#define V1_QUERY_RESPONSE_MS            10000u  /* a query that names no time */
#define MS_PER_RESPONSE_UNIT            100u

typedef struct {
    ipv4_address_t address;             /* IPV4_ADDRESS_NONE: free */
    uint8_t joins;
    bool report_armed;
    uint32_t report_due_ms;
    async_at_time_worker_t timer;
} multicast_group_t;

static multicast_group_t groups[PICO_IPV4_MULTICAST_GROUPS];
static ipv4_link_listener_t link_listener;
static ipv4_address_listener_t address_listener;

/* ------------------------------------------------------------------------- */
/* The table                                                                 */
/* ------------------------------------------------------------------------- */

/* find_group(IPV4_ADDRESS_NONE) is a free entry */
static multicast_group_t *find_group(ipv4_address_t address) {
    for (uint8_t i = 0; i < PICO_IPV4_MULTICAST_GROUPS; i++) {
        if (groups[i].address == address) {
            return &groups[i];
        }
    }

    return NULL;
}

static bool any_group_joined(void) {
    for (uint8_t i = 0; i < PICO_IPV4_MULTICAST_GROUPS; i++) {
        if (groups[i].address != IPV4_ADDRESS_NONE) {
            return true;
        }
    }

    return false;
}

/* Queries arrive on all-systems, which is why it is taken at all */
bool ipv4_multicast_is_member(ipv4_address_t group) {
    if (group == ALL_SYSTEMS_GROUP) {
        return any_group_joined();
    }

    return group != IPV4_ADDRESS_NONE && find_group(group) != NULL;
}

/* ------------------------------------------------------------------------- */
/* The link's filter                                                         */
/* ------------------------------------------------------------------------- */

static bool groups_share_a_mac(ipv4_address_t one, ipv4_address_t other) {
    uint8_t one_mac[IPV4_MAC_ADDRESS_BYTES];
    uint8_t other_mac[IPV4_MAC_ADDRESS_BYTES];

    ipv4_ip_multicast_mac(one, one_mac);
    ipv4_ip_multicast_mac(other, other_mac);

    return memcmp(one_mac, other_mac, sizeof(one_mac)) == 0;
}

/* Whether a joined group other than this one is received at its address */
static bool mac_is_needed_by_another_group(ipv4_address_t address) {
    for (uint8_t i = 0; i < PICO_IPV4_MULTICAST_GROUPS; i++) {
        ipv4_address_t other = groups[i].address;

        if (other != IPV4_ADDRESS_NONE && other != address && groups_share_a_mac(other, address)) {
            return true;
        }
    }

    return false;
}

static void tell_link_filter(ipv4_address_t address, bool pass) {
    uint8_t mac[IPV4_MAC_ADDRESS_BYTES];

    ipv4_ip_multicast_mac(address, mac);
    ipv4_stack.link.multicast_filter(ipv4_stack.link.driver, mac, pass);
}

/* For a group just joined (pass) or just left: the link is told only when
 * no other joined group has the same address, so each address is passed
 * once and stopped once */
static void set_link_filter(ipv4_address_t address, bool pass) {
    if (ipv4_stack.link.multicast_filter == NULL || mac_is_needed_by_another_group(address)) {
        return;
    }

    tell_link_filter(address, pass);
}

/* Each address once, though several groups may share it */
static void stop_passing_every_group(void) {
    for (uint8_t i = 0; i < PICO_IPV4_MULTICAST_GROUPS; i++) {
        ipv4_address_t address = groups[i].address;

        if (address != IPV4_ADDRESS_NONE) {
            groups[i].address = IPV4_ADDRESS_NONE;
            set_link_filter(address, false);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

static bool can_send(void) {
    return ipv4_stack.link_up && ipv4_stack.address != IPV4_ADDRESS_NONE;
}

static void send_igmp(uint8_t type, ipv4_address_t group, ipv4_address_t destination) {
    uint8_t *igmp = ipv4_output_payload();

    igmp[IGMP_TYPE_OFFSET] = type;
    igmp[IGMP_MAX_RESPONSE_OFFSET] = 0;
    ipv4_write_u16(igmp + IGMP_CHECKSUM_OFFSET, 0);
    ipv4_write_u32(igmp + IGMP_GROUP_OFFSET, group);
    ipv4_write_u16(igmp + IGMP_CHECKSUM_OFFSET, ipv4_checksum(igmp, IGMP_BYTES));

    (void) ipv4_ip_send(destination, IPV4_PROTOCOL_IGMP, IGMP_BYTES, IGMP_TTL, true);
}

static void send_report(const multicast_group_t *group) {
    send_igmp(IGMP_V2_MEMBERSHIP_REPORT, group->address, group->address);
}

/* ------------------------------------------------------------------------- */
/* The report timer                                                          */
/* ------------------------------------------------------------------------- */

static void cancel_report(multicast_group_t *group) {
    if (group->report_armed) {
        async_context_remove_at_time_worker(ipv4_stack.context, &group->timer);
        group->report_armed = false;
    }
}

static void arm_report(multicast_group_t *group, uint32_t delay_ms) {
    cancel_report(group);

    group->report_due_ms = ipv4_now_ms() + delay_ms;
    group->report_armed = async_context_add_at_time_worker_in_ms(ipv4_stack.context, &group->timer, delay_ms);
}

static void report_worker(async_context_t *context, async_at_time_worker_t *worker) {
    multicast_group_t *group = worker->user_data;

    (void) context;

    group->report_armed = false;

    if (can_send()) {
        send_report(group);
    }
}

static uint32_t random_up_to(uint32_t limit_ms) {
    return ipv4_random() % (limit_ms + 1);
}

/* The report, and a second in case the first is lost */
static void announce(multicast_group_t *group) {
    if (!can_send()) {
        return;
    }

    send_report(group);
    arm_report(group, random_up_to(UNSOLICITED_REPORT_INTERVAL_MS));
}

static void announce_all(void) {
    for (uint8_t i = 0; i < PICO_IPV4_MULTICAST_GROUPS; i++) {
        if (groups[i].address != IPV4_ADDRESS_NONE) {
            announce(&groups[i]);
        }
    }
}

static void cancel_all(void) {
    for (uint8_t i = 0; i < PICO_IPV4_MULTICAST_GROUPS; i++) {
        cancel_report(&groups[i]);
    }
}

/* ------------------------------------------------------------------------- */
/* Receiving                                                                 */
/* ------------------------------------------------------------------------- */

/* Signed, so that a time already past reads as none remaining */
static bool report_is_due_within(const multicast_group_t *group, uint32_t limit_ms) {
    return group->report_armed && (int32_t) (group->report_due_ms - ipv4_now_ms()) <= (int32_t) limit_ms;
}

/* A report already due sooner than the query asks is left as it is */
static void schedule_response(multicast_group_t *group, uint32_t limit_ms) {
    if (!report_is_due_within(group, limit_ms)) {
        arm_report(group, random_up_to(limit_ms));
    }
}

static uint32_t query_response_limit_ms(const uint8_t *igmp) {
    uint8_t units = igmp[IGMP_MAX_RESPONSE_OFFSET];

    return units != 0 ? units * MS_PER_RESPONSE_UNIT : V1_QUERY_RESPONSE_MS;
}

/* A general query names no group and asks about all of them */
static void on_query(const uint8_t *igmp) {
    ipv4_address_t asked = ipv4_read_u32(igmp + IGMP_GROUP_OFFSET);
    uint32_t limit_ms = query_response_limit_ms(igmp);

    for (uint8_t i = 0; i < PICO_IPV4_MULTICAST_GROUPS; i++) {
        multicast_group_t *group = &groups[i];

        if (group->address != IPV4_ADDRESS_NONE && (asked == IPV4_ADDRESS_NONE || asked == group->address)) {
            schedule_response(group, limit_ms);
        }
    }
}

/* Another member has answered for the group: one report is enough */
static void on_report(const uint8_t *igmp) {
    ipv4_address_t reported = ipv4_read_u32(igmp + IGMP_GROUP_OFFSET);
    multicast_group_t *group = reported != IPV4_ADDRESS_NONE ? find_group(reported) : NULL;

    if (group != NULL) {
        cancel_report(group);
    }
}

static void igmp_input(const ipv4_packet_t *packet, void *context) {
    const uint8_t *igmp = packet->payload;

    (void) context;

    /* Queries and reports are sent to groups (RFC 2236 section 9). One
     * sent to this host alone did not come from a querier or a member. */
    if (!packet->broadcast) {
        ipv4_stack.counters.rx_malformed++;
        return;
    }

    if (packet->payload_len < IGMP_BYTES) {
        ipv4_stack.counters.rx_malformed++;
        return;
    }

    if (ipv4_checksum(igmp, packet->payload_len) != 0) {
        ipv4_stack.counters.rx_bad_checksum++;
        return;
    }

    switch (igmp[IGMP_TYPE_OFFSET]) {
        case IGMP_MEMBERSHIP_QUERY:
            on_query(igmp);
            break;

        case IGMP_V1_MEMBERSHIP_REPORT:
        case IGMP_V2_MEMBERSHIP_REPORT:
            on_report(igmp);
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------------- */
/* Stack events                                                              */
/* ------------------------------------------------------------------------- */

static void on_link_changed(bool up) {
    if (up) {
        announce_all();
    } else {
        cancel_all();
    }
}

static void on_addresses_changed(void) {
    cancel_all();
    announce_all();
}

/* Harmless when repeated: each refuses what it already has */
static void attach_to_stack(void) {
    link_listener.link_changed = on_link_changed;
    address_listener.addresses_changed = on_addresses_changed;

    (void) ipv4_register_protocol(IPV4_PROTOCOL_IGMP, igmp_input, NULL);
    ipv4_stack_add_link_listener(&link_listener);
    ipv4_stack_add_address_listener(&address_listener);
}

void ipv4_multicast_reset(void) {
    if (ipv4_stack.context != NULL) {
        cancel_all();
        stop_passing_every_group();     /* the link is still the old one */
    }

    memset(groups, 0, sizeof(groups));
}

/* ------------------------------------------------------------------------- */
/* Joining and leaving                                                       */
/* ------------------------------------------------------------------------- */

static bool group_can_be_joined(ipv4_address_t group) {
    return (group & MULTICAST_MASK) == MULTICAST_PREFIX && group != ALL_SYSTEMS_GROUP;
}

static bool join_again(multicast_group_t *group) {
    if (group->joins == UINT8_MAX) {
        return false;
    }

    group->joins++;
    return true;
}

bool ipv4_multicast_join(ipv4_address_t address) {
    multicast_group_t *group;

    if (!group_can_be_joined(address)) {
        return false;
    }

    group = find_group(address);

    if (group != NULL) {
        return join_again(group);
    }

    group = find_group(IPV4_ADDRESS_NONE);

    if (group == NULL) {
        return false;
    }

    attach_to_stack();

    group->address = address;
    group->joins = 1;
    group->timer.do_work = report_worker;
    group->timer.user_data = group;

    set_link_filter(address, true);
    announce(group);
    return true;
}

/* A Leave is sent whether or not this host's report was the last for the
 * group, as RFC 2236 section 3 allows */
void ipv4_multicast_leave(ipv4_address_t address) {
    multicast_group_t *group = address != IPV4_ADDRESS_NONE ? find_group(address) : NULL;

    if (group == NULL || --group->joins > 0) {
        return;
    }

    cancel_report(group);
    group->address = IPV4_ADDRESS_NONE;
    set_link_filter(address, false);

    if (can_send()) {
        send_igmp(IGMP_LEAVE_GROUP, address, ALL_ROUTERS_GROUP);
    }
}
