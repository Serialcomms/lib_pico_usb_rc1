/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Multicast DNS responder for one host name and its address record.
 *
 *   link up, address set ──► PROBING ──3 probes unanswered──► ANNOUNCING
 *                               │                                 │ 2 sent
 *                               └──another host's record──► CONFLICT ◄── RUNNING
 *
 * A probe that loses the tie-break with another host probing for the name
 * at the same time starts again a second later.
 *
 * One at-time worker is the only clock: the next probe, the next
 * announcement, or a multicast answer held back by the one-a-second limit.
 * A running responder with nothing asked of it arms nothing.
 *
 * The messages are small and of few shapes. The host name is always the
 * first name in a message, at the offset just after the header, so every
 * later mention of it is the same two-octet pointer.
 */

#include <string.h>

#include "ipv4_mdns.h"
#include "ipv4_multicast.h"
#include "ipv4_udp.h"

#include "ipv4_internal.h"
#include "ipv4_platform.h"
#include "ipv4_random.h"
#include "ipv4_dns_message.h"

#define MDNS_PORT                       5353
#define MDNS_GROUP                      IPV4_ADDRESS(224, 0, 0, 251)
#define MDNS_IP_TTL                     255     /* RFC 6762 section 11 */

/* The top bit of the class field: in a question, "answer by unicast"; in a
 * record, "this is the whole set: discard what you had" */
#define MDNS_CLASS_TOP_BIT              0x8000
#define MDNS_CLASS_MASK                 0x7FFF

#define MDNS_RESPONSE_FLAGS             (DNS_FLAG_RESPONSE | DNS_FLAG_AUTHORITATIVE)

/* RFC 6762 sections 8.1, 8.3 and 6 */
#define PROBE_COUNT                     3
#define PROBE_INTERVAL_MS               250u
#define ANNOUNCEMENT_COUNT              2
#define ANNOUNCEMENT_INTERVAL_MS        1000u
#define MULTICAST_INTERVAL_MS           1000u

/* An asker that wants a unicast answer gets one only while the record's
 * last multicast is this recent: a quarter of its life (RFC 6762 section
 * 5.4). Otherwise the group is due a reminder. */
#define UNICAST_ALLOWED_MS              (PICO_IPV4_MDNS_TTL_SECONDS * 1000u / 4u)

/* For a querier that is not an mDNS implementation and may keep what it
 * is told for too long (RFC 6762 section 6.7) */
#define LEGACY_TTL_SECONDS              10u

/* Long enough for a neighbour on the link to answer an ARP request */
#define LEGACY_RETRY_MS                 250u

/* "A record only": the name again, then type-bitmap window 0, one octet of
 * bitmap, bit 1 */
#define NSEC_DATA_BYTES                 5
#define NSEC_BITMAP_TYPE_A              0x40

#define NAME_POINTER                    (0xC000 | DNS_HEADER_BYTES)
#define NAME_POINTER_BYTES              2

static const uint8_t local_suffix[] = { 5, 'l', 'o', 'c', 'a', 'l', 0 };

#define MDNS_NAME_BYTES                 (1 + DNS_MAX_LABEL_BYTES + sizeof(local_suffix))

typedef enum {
    MDNS_STOPPED,
    MDNS_WAITING,                       /* for the link, or an address */
    MDNS_PROBING,
    MDNS_ANNOUNCING,
    MDNS_RUNNING,
    MDNS_CONFLICT,
} mdns_state_t;

/* What a query deserves, least first */
typedef enum {
    ANSWER_NONE,
    ANSWER_NO_SUCH_RECORD,              /* the name is ours; the type asked for does not exist */
    ANSWER_ADDRESS,
} mdns_answer_t;

static struct {
    uint32_t generation;                /* of the stack this state belongs to */
    mdns_state_t state;
    void (*conflict)(void *context);
    void *callback_context;

    uint8_t name[MDNS_NAME_BYTES];      /* encoded: the label, then "local" */
    uint16_t name_len;
    ipv4_address_t address;             /* the address the name is claimed for */

    uint8_t sent;                       /* probes, then announcements */
    uint32_t last_multicast_ms;
    mdns_answer_t held_answer;          /* waiting for the multicast interval */

    bool conflict_reported;             /* the application knows; later ones are not news */
    bool timer_armed;
    async_at_time_worker_t timer;
    ipv4_link_listener_t link_listener;
    ipv4_address_listener_t address_listener;
} mdns;

/* ipv4_init() is about to replace the stack: the timer must not outlive it */
static void cancel_legacy_retry(void);

static void before_stack_reset(void) {
    async_context_remove_at_time_worker(ipv4_stack.context, &mdns.timer);
    cancel_legacy_retry();
}

static ipv4_reset_hook_t reset_hook = { .before_reset = before_stack_reset };

static void discard_stale_state(void) {
    ipv4_stack_add_reset_hook(&reset_hook);

    if (mdns.generation != ipv4_stack_generation()) {
        memset(&mdns, 0, sizeof(mdns));
        mdns.generation = ipv4_stack_generation();
    }
}

/* ------------------------------------------------------------------------- */
/* Timer                                                                     */
/* ------------------------------------------------------------------------- */

static void cancel_timer(void) {
    if (mdns.timer_armed) {
        async_context_remove_at_time_worker(ipv4_stack.context, &mdns.timer);
        mdns.timer_armed = false;
    }
}

static void arm_timer(uint32_t ms) {
    cancel_timer();
    mdns.timer_armed = async_context_add_at_time_worker_in_ms(ipv4_stack.context, &mdns.timer, ms);
}

/* ------------------------------------------------------------------------- */
/* Building messages                                                         */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint16_t id;
    uint16_t flags;
    uint16_t questions;
    uint16_t answers;
    uint16_t authorities;
    uint16_t additionals;
} mdns_header_t;

static void put_header(uint8_t *message, const mdns_header_t *header) {
    ipv4_write_u16(message + DNS_ID_OFFSET, header->id);
    ipv4_write_u16(message + DNS_FLAGS_OFFSET, header->flags);
    ipv4_write_u16(message + DNS_QUESTIONS_OFFSET, header->questions);
    ipv4_write_u16(message + DNS_ANSWERS_OFFSET, header->answers);
    ipv4_write_u16(message + DNS_AUTHORITIES_OFFSET, header->authorities);
    ipv4_write_u16(message + DNS_ADDITIONALS_OFFSET, header->additionals);
}

/* set_name() is the only writer of name_len and keeps it within the name.
 * The compiler cannot see that from here, and as C23 GCC 13 warns of a
 * memcpy() that might read past it; the length is bounded where it is
 * used, and the bytes copied one at a time. */
static uint16_t name_length(void) {
    return mdns.name_len <= sizeof(mdns.name) ? mdns.name_len : (uint16_t) sizeof(mdns.name);
}

/* Not inlined: put_name() is, in several places, and each would carry its
 * own copy of the loop */
static uint16_t __attribute__((noinline)) copy_name(uint8_t *to) {
    uint16_t len = name_length();

    for (uint16_t i = 0; i < len; i++) {
        to[i] = mdns.name[i];
    }

    return len;
}

/* The host name: in full where it is the message's first, as a pointer to
 * that first one anywhere else. The next free offset. */
static uint16_t put_name(uint8_t *message, uint16_t at) {
    if (at == DNS_HEADER_BYTES) {
        return (uint16_t) (at + copy_name(message + at));
    }

    ipv4_write_u16(message + at, NAME_POINTER);
    return (uint16_t) (at + NAME_POINTER_BYTES);
}

static uint16_t put_question(uint8_t *message, uint16_t at, uint16_t type, uint16_t question_class) {
    at = put_name(message, at);
    ipv4_write_u16(message + at, type);
    ipv4_write_u16(message + at + 2, question_class);

    return (uint16_t) (at + DNS_QUESTION_FIXED_BYTES);
}

/* A record's name and fixed part. The offset its data goes at. */
static uint16_t put_record_start(uint8_t *message, uint16_t at, uint16_t type, uint16_t record_class, uint32_t ttl,
                                 uint16_t data_len) {
    at = put_name(message, at);
    ipv4_write_u16(message + at, type);
    ipv4_write_u16(message + at + 2, record_class);
    ipv4_write_u32(message + at + 4, ttl);
    ipv4_write_u16(message + at + 8, data_len);

    return (uint16_t) (at + DNS_RECORD_FIXED_BYTES);
}

static uint16_t put_address_record(uint8_t *message, uint16_t at, uint16_t record_class, uint32_t ttl) {
    at = put_record_start(message, at, DNS_TYPE_A, record_class, ttl, DNS_A_DATA_BYTES);
    ipv4_write_u32(message + at, mdns.address);

    return (uint16_t) (at + DNS_A_DATA_BYTES);
}

/* The record that says the name has no other: what answers a question for
 * an IPv6 address, so the asker need not wait for one (RFC 6762 section
 * 6.1) */
static uint16_t put_nsec_record(uint8_t *message, uint16_t at, uint16_t record_class, uint32_t ttl) {
    at = put_record_start(message, at, DNS_TYPE_NSEC, record_class, ttl, NSEC_DATA_BYTES);
    ipv4_write_u16(message + at, NAME_POINTER);
    message[at + 2] = 0;
    message[at + 3] = 1;
    message[at + 4] = NSEC_BITMAP_TYPE_A;

    return (uint16_t) (at + NSEC_DATA_BYTES);
}

/* "Does anyone have this name?", with the record this host would give it */
static uint16_t build_probe(uint8_t *message) {
    static const mdns_header_t header = { .questions = 1, .authorities = 1 };
    uint16_t at;

    put_header(message, &header);
    at = put_question(message, DNS_HEADER_BYTES, DNS_TYPE_ANY, DNS_CLASS_IN | MDNS_CLASS_TOP_BIT);

    return put_address_record(message, at, DNS_CLASS_IN, PICO_IPV4_MDNS_TTL_SECONDS);
}

/* A querier that asked from a port of its own gets its question back, as a
 * conventional DNS answer has it */
typedef struct {
    mdns_answer_t answer;
    uint32_t ttl;
    uint16_t record_class;
    bool echo_question;
    uint16_t id;
    uint16_t question_type;
    uint16_t question_class;
} mdns_response_t;

/* The answer to a one-shot query, kept for one more attempt. Outside mdns,
 * which is cleared without regard to the worker. */
static struct {
    ipv4_address_t destination;
    uint16_t port;
    mdns_response_t response;
    async_at_time_worker_t timer;
} legacy_answer;

static void cancel_legacy_retry(void) {
    async_context_remove_at_time_worker(ipv4_stack.context, &legacy_answer.timer);
}

static uint16_t build_response(uint8_t *message, const mdns_response_t *response) {
    bool with_nsec = response->ttl != 0;
    mdns_header_t header = {
        .id = response->id,
        .flags = MDNS_RESPONSE_FLAGS,
        .questions = response->echo_question ? 1 : 0,
        .answers = 1,
        .additionals = (response->answer == ANSWER_ADDRESS && with_nsec) ? 1 : 0,
    };
    uint16_t at = DNS_HEADER_BYTES;

    put_header(message, &header);

    if (response->echo_question) {
        at = put_question(message, at, response->question_type, response->question_class);
    }

    if (response->answer == ANSWER_ADDRESS) {
        at = put_address_record(message, at, response->record_class, response->ttl);
    }

    if (with_nsec) {
        at = put_nsec_record(message, at, response->record_class, response->ttl);
    }

    return at;
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

static bool send_to(ipv4_address_t destination, uint16_t port, uint16_t len) {
    return ipv4_udp_send_with_ttl(MDNS_PORT, destination, port, len, MDNS_IP_TTL);
}

static void send_probe(void) {
    (void) send_to(MDNS_GROUP, MDNS_PORT, build_probe(ipv4_udp_payload()));
}

/* To the group, as the owner of the whole record set. ttl 0 withdraws the
 * record. */
static void send_multicast(mdns_answer_t answer, uint32_t ttl) {
    mdns_response_t response = {
        .answer = answer,
        .ttl = ttl,
        .record_class = DNS_CLASS_IN | MDNS_CLASS_TOP_BIT,
    };

    (void) send_to(MDNS_GROUP, MDNS_PORT, build_response(ipv4_udp_payload(), &response));
    mdns.last_multicast_ms = ipv4_now_ms();
}

/* No more than one multicast of the record a second (RFC 6762 section 6):
 * an answer that comes too soon after the last waits for the timer */
static void answer_by_multicast(mdns_answer_t answer) {
    uint32_t since_last_ms = ipv4_now_ms() - mdns.last_multicast_ms;

    if (since_last_ms >= MULTICAST_INTERVAL_MS) {
        send_multicast(answer, PICO_IPV4_MDNS_TTL_SECONDS);
        return;
    }

    if (answer > mdns.held_answer) {
        mdns.held_answer = answer;
    }

    if (!mdns.timer_armed) {
        arm_timer(MULTICAST_INTERVAL_MS - since_last_ms);
    }
}

static void send_held_answer(void) {
    mdns_answer_t answer = mdns.held_answer;

    mdns.held_answer = ANSWER_NONE;

    if (answer != ANSWER_NONE) {
        send_multicast(answer, PICO_IPV4_MDNS_TTL_SECONDS);
    }
}

/* ------------------------------------------------------------------------- */
/* Probing and announcing                                                    */
/* ------------------------------------------------------------------------- */

static void announce(void) {
    send_multicast(ANSWER_ADDRESS, PICO_IPV4_MDNS_TTL_SECONDS);
    mdns.sent++;

    if (mdns.sent < ANNOUNCEMENT_COUNT) {
        arm_timer(ANNOUNCEMENT_INTERVAL_MS);
    } else {
        mdns.state = MDNS_RUNNING;
    }
}

static void start_announcing(void) {
    mdns.state = MDNS_ANNOUNCING;
    mdns.conflict_reported = false;
    mdns.sent = 0;
    announce();
}

/* The name is this host's once the last probe has gone a full interval
 * unanswered */
static void probe(void) {
    if (mdns.sent == PROBE_COUNT) {
        start_announcing();
        return;
    }

    send_probe();
    mdns.sent++;
    arm_timer(PROBE_INTERVAL_MS);
}

static void restart(void);

static void timer_worker(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    mdns.timer_armed = false;

    switch (mdns.state) {
        case MDNS_PROBING:
            probe();
            break;

        case MDNS_ANNOUNCING:
            announce();
            break;

        case MDNS_RUNNING:
            send_held_answer();
            break;

        case MDNS_CONFLICT:
            restart();
            break;

        default:
            break;
    }
}

/* From the start: at start-up, and whenever the link or the address
 * changes, since either may have put this host among different
 * neighbours. The first probe waits a random time so that devices powered
 * together do not probe together. */
static void restart(void) {
    cancel_timer();
    mdns.held_answer = ANSWER_NONE;
    mdns.sent = 0;
    mdns.address = ipv4_stack.address;

    if (!ipv4_stack.link_up || mdns.address == IPV4_ADDRESS_NONE) {
        mdns.state = MDNS_WAITING;
        return;
    }

    mdns.state = MDNS_PROBING;
    arm_timer(ipv4_random() % (PROBE_INTERVAL_MS + 1));
}

/* After a conflict the name is not claimed again until the application
 * has stopped the responder and started it, with another name or the same,
 * or PICO_IPV4_MDNS_CONFLICT_RETRY_SECONDS have passed */
static bool restarts_by_itself(void) {
    return mdns.state != MDNS_STOPPED && mdns.state != MDNS_CONFLICT;
}

static void on_link_changed(bool up) {
    (void) up;

    if (restarts_by_itself()) {
        restart();
    }
}

static void on_addresses_changed(void) {
    if (restarts_by_itself()) {
        restart();
    }
}

/* ------------------------------------------------------------------------- */
/* Queries                                                                   */
/* ------------------------------------------------------------------------- */

static bool name_is_ours(const uint8_t *message, uint16_t len, const dns_entry_t *entry) {
    return ipv4_dns_name_is(message, len, entry->name_at, mdns.name);
}

static bool class_is_internet(uint16_t entry_class) {
    uint16_t plain = entry_class & MDNS_CLASS_MASK;

    return plain == DNS_CLASS_IN || plain == DNS_CLASS_ANY;
}

static mdns_answer_t answer_for(const uint8_t *message, uint16_t len, const dns_entry_t *question) {
    if (!class_is_internet(question->record_class) || !name_is_ours(message, len, question)) {
        return ANSWER_NONE;
    }

    if (question->type == DNS_TYPE_A || question->type == DNS_TYPE_ANY) {
        return ANSWER_ADDRESS;
    }

    return ANSWER_NO_SUCH_RECORD;
}

/* What the questions of a query come to: the best answer any deserves, the
 * question that deserves it, and whether any asked for unicast */
typedef struct {
    mdns_answer_t answer;
    dns_entry_t question;
    bool unicast_wanted;
    uint16_t answers_at;
} mdns_query_t;

/* False if the message is malformed */
static bool read_questions(const uint8_t *message, uint16_t len, mdns_query_t *query) {
    uint16_t questions = ipv4_read_u16(message + DNS_QUESTIONS_OFFSET);
    uint16_t at = DNS_HEADER_BYTES;

    query->answer = ANSWER_NONE;
    query->unicast_wanted = false;

    for (uint16_t i = 0; i < questions; i++) {
        dns_entry_t question;
        mdns_answer_t answer;

        if (!ipv4_dns_read_question(message, len, at, &question)) {
            return false;
        }

        answer = answer_for(message, len, &question);

        if (answer > query->answer) {
            query->answer = answer;
            query->question = question;
        }

        if (answer != ANSWER_NONE && (question.record_class & MDNS_CLASS_TOP_BIT) != 0) {
            query->unicast_wanted = true;
        }

        at = question.next;
    }

    query->answers_at = at;
    return true;
}

static bool is_our_address_record(const uint8_t *message, uint16_t len, const dns_entry_t *record) {
    return record->type == DNS_TYPE_A && class_is_internet(record->record_class)
           && record->data_len == DNS_A_DATA_BYTES && name_is_ours(message, len, record);
}

/* The asker already has the record, with at least half its life left, and
 * says so to spare the answer (RFC 6762 section 7.1) */
static bool asker_knows_answer(const uint8_t *message, uint16_t len, uint16_t at) {
    uint16_t answers = ipv4_read_u16(message + DNS_ANSWERS_OFFSET);

    for (uint16_t i = 0; i < answers; i++) {
        dns_entry_t record;

        if (!ipv4_dns_read_record(message, len, at, &record)) {
            return false;
        }

        if (is_our_address_record(message, len, &record) && ipv4_read_u32(record.data) == mdns.address
            && record.ttl >= PICO_IPV4_MDNS_TTL_SECONDS / 2) {
            return true;
        }

        at = record.next;
    }

    return false;
}

static bool send_unicast(const ipv4_udp_datagram_t *datagram, const mdns_response_t *response) {
    return send_to(datagram->source, datagram->source_port, build_response(ipv4_udp_payload(), response));
}

static bool send_legacy_answer(void) {
    return send_to(legacy_answer.destination, legacy_answer.port,
                   build_response(ipv4_udp_payload(), &legacy_answer.response));
}

static void legacy_retry_worker(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    if (mdns.state == MDNS_RUNNING) {
        (void) send_legacy_answer();
    }
}

/* Not from port 5353: a one-shot query from an ordinary resolver, answered
 * as a DNS server would answer it. Its question came to the group, so the
 * asker may not be a known neighbour: the answer that is lost to that is
 * sent once more, after the neighbour has had time to reply. One answer
 * waits at a time; a later asker takes the place of an earlier one. */
static bool sender_is_on_subnet(const ipv4_udp_datagram_t *datagram) {
    return ((datagram->source ^ ipv4_stack.address) & ipv4_stack.netmask) == 0;
}

/* An asker beyond this subnet gets nothing by unicast: the answer would
 * leave through the gateway, to wherever a forged source pointed */
static void answer_legacy_query(const ipv4_udp_datagram_t *datagram, const mdns_query_t *query) {
    if (!sender_is_on_subnet(datagram)) {
        return;
    }

    cancel_legacy_retry();

    legacy_answer.destination = datagram->source;
    legacy_answer.port = datagram->source_port;
    legacy_answer.response = (mdns_response_t) {
        .answer = query->answer,
        .ttl = PICO_IPV4_MDNS_TTL_SECONDS < LEGACY_TTL_SECONDS ? PICO_IPV4_MDNS_TTL_SECONDS : LEGACY_TTL_SECONDS,
        .record_class = DNS_CLASS_IN,
        .echo_question = true,
        .id = ipv4_read_u16(datagram->data + DNS_ID_OFFSET),
        .question_type = query->question.type,
        .question_class = query->question.record_class,
    };

    if (!send_legacy_answer()) {
        legacy_answer.timer.do_work = legacy_retry_worker;
        async_context_add_at_time_worker_in_ms(ipv4_stack.context, &legacy_answer.timer, LEGACY_RETRY_MS);
    }
}

static bool multicast_is_recent(void) {
    return ipv4_now_ms() - mdns.last_multicast_ms < UNICAST_ALLOWED_MS;
}

/* A question sent to this host alone is answered as one that asks for a
 * unicast answer (RFC 6762 section 5.5). A unicast answer lost to an ARP
 * miss goes to the group instead. */
static void answer_query(const ipv4_udp_datagram_t *datagram, const mdns_query_t *query) {
    mdns_response_t response = {
        .answer = query->answer,
        .ttl = PICO_IPV4_MDNS_TTL_SECONDS,
        .record_class = DNS_CLASS_IN | MDNS_CLASS_TOP_BIT,
    };
    bool unicast_wanted = query->unicast_wanted || !datagram->broadcast;

    if (unicast_wanted && sender_is_on_subnet(datagram) && multicast_is_recent()
        && send_unicast(datagram, &response)) {
        return;
    }

    answer_by_multicast(query->answer);
}

/* While announcing, the next announcement is the answer */
static void on_query(const ipv4_udp_datagram_t *datagram) {
    const uint8_t *message = datagram->data;
    mdns_query_t query;

    if (!read_questions(message, datagram->len, &query) || query.answer == ANSWER_NONE) {
        return;
    }

    if (datagram->source_port != MDNS_PORT) {
        answer_legacy_query(datagram, &query);
        return;
    }

    if (mdns.state != MDNS_RUNNING
        || (query.answer == ANSWER_ADDRESS && asker_knows_answer(message, datagram->len, query.answers_at))) {
        return;
    }

    answer_query(datagram, &query);
}

/* ------------------------------------------------------------------------- */
/* Responses: is another host using the name?                                */
/* ------------------------------------------------------------------------- */

static bool skip_questions(const uint8_t *message, uint16_t len, uint16_t *at) {
    uint16_t questions = ipv4_read_u16(message + DNS_QUESTIONS_OFFSET);

    for (uint16_t i = 0; i < questions; i++) {
        dns_entry_t question;

        if (!ipv4_dns_read_question(message, len, *at, &question)) {
            return false;
        }

        *at = question.next;
    }

    return true;
}

/* An address record for this host's name with some other address, in any
 * section */
static bool response_conflicts(const uint8_t *message, uint16_t len) {
    uint32_t records = (uint32_t) ipv4_read_u16(message + DNS_ANSWERS_OFFSET)
                       + ipv4_read_u16(message + DNS_AUTHORITIES_OFFSET)
                       + ipv4_read_u16(message + DNS_ADDITIONALS_OFFSET);
    uint16_t at = DNS_HEADER_BYTES;

    if (!skip_questions(message, len, &at)) {
        return false;
    }

    for (uint32_t i = 0; i < records; i++) {
        dns_entry_t record;

        if (!ipv4_dns_read_record(message, len, at, &record)) {
            return false;
        }

        if (is_our_address_record(message, len, &record) && ipv4_read_u32(record.data) != mdns.address) {
            return true;
        }

        at = record.next;
    }

    return false;
}

/* ------------------------------------------------------------------------- */
/* Simultaneous probes (RFC 6762 section 8.2)                                */
/* ------------------------------------------------------------------------- */

static bool skip_records(const uint8_t *message, uint16_t len, uint16_t count, uint16_t *at) {
    for (uint16_t i = 0; i < count; i++) {
        dns_entry_t record;

        if (!ipv4_dns_read_record(message, len, *at, &record)) {
            return false;
        }

        *at = record.next;
    }

    return true;
}

static int compare_u16(uint16_t a, uint16_t b) {
    return (a > b) - (a < b);
}

/* The sign of our proposed address record against one of theirs, in the
 * order of section 8.2: class without its top bit, then type, then the
 * data octet by octet, a shorter data that is the start of the longer
 * being the earlier. The data of an A record holds no name to expand. */
static int compare_ours_with(const dns_entry_t *record) {
    uint8_t ours[DNS_A_DATA_BYTES];
    uint16_t common = record->data_len < sizeof(ours) ? record->data_len : (uint16_t) sizeof(ours);
    int order = compare_u16(DNS_CLASS_IN, record->record_class & MDNS_CLASS_MASK);

    if (order == 0) {
        order = compare_u16(DNS_TYPE_A, record->type);
    }

    if (order != 0) {
        return order;
    }

    ipv4_write_u32(ours, mdns.address);
    order = memcmp(ours, record->data, common);

    return order != 0 ? (order > 0) - (order < 0) : compare_u16(sizeof(ours), record->data_len);
}

/* The other prober's records for the name, from the authority section,
 * which follows the answers at at: how many, and how ours compares with
 * the earliest of them, which is the greatest of the comparisons with
 * each. False if the message is malformed. */
static bool compare_with_rival(const uint8_t *message, uint16_t len, uint16_t at, uint16_t *count, int *order) {
    uint16_t authorities = ipv4_read_u16(message + DNS_AUTHORITIES_OFFSET);

    *count = 0;
    *order = -1;

    if (!skip_records(message, len, ipv4_read_u16(message + DNS_ANSWERS_OFFSET), &at)) {
        return false;
    }

    for (uint16_t i = 0; i < authorities; i++) {
        dns_entry_t record;
        int this_order;

        if (!ipv4_dns_read_record(message, len, at, &record)) {
            return false;
        }

        if (name_is_ours(message, len, &record)) {
            this_order = compare_ours_with(&record);
            *order = (*count == 0 || this_order > *order) ? this_order : *order;
            (*count)++;
        }

        at = record.next;
    }

    return true;
}

/* Ours is the earlier set: our one record sorts before their first, or
 * equals it while they have more. An identical set is our own probe. */
static bool lost_tie_break(const uint8_t *message, uint16_t len, uint16_t answers_at) {
    uint16_t count;
    int order;

    if (!compare_with_rival(message, len, answers_at, &count, &order) || count == 0) {
        return false;
    }

    return order < 0 || (order == 0 && count > 1);
}

/* The loser waits a second and probes again from the first (section
 * 8.2), by when the winner's probes are done and its answers to ours
 * decide */
#define PROBE_DEFER_MS                  1000u

static void defer_probing(void) {
    mdns.sent = 0;
    arm_timer(PROBE_DEFER_MS);
}

/* A probe from another host for the name while this one probes for it */
static void on_probe_query(const ipv4_udp_datagram_t *datagram) {
    mdns_query_t query;

    if (datagram->source_port != MDNS_PORT || !read_questions(datagram->data, datagram->len, &query)
        || query.answer == ANSWER_NONE) {
        return;
    }

    if (lost_tie_break(datagram->data, datagram->len, query.answers_at)) {
        defer_probing();
    }
}

/* What arrives before the first probe has gone is an answer to someone
 * else, perhaps to this host before it restarted (RFC 6762 section 8.1) */
static bool is_waiting_to_probe(void) {
    return mdns.state == MDNS_PROBING && mdns.sent == 0;
}

/* A response sent to this host alone answers a probe, which asks for
 * unicast answers. At any other time nothing was asked, and it is ignored
 * (RFC 6762 section 6). */
static bool response_was_invited(const ipv4_udp_datagram_t *datagram) {
    return datagram->broadcast || mdns.state == MDNS_PROBING;
}

/* The application is told once. A probe made again later that finds the
 * other host still there tells it nothing new. */
static void enter_conflict(void) {
    bool is_news = !mdns.conflict_reported;

    cancel_timer();
    mdns.state = MDNS_CONFLICT;
    mdns.conflict_reported = true;

    if (PICO_IPV4_MDNS_CONFLICT_RETRY_SECONDS > 0) {
        arm_timer(PICO_IPV4_MDNS_CONFLICT_RETRY_SECONDS * 1000u);
    }

    if (is_news && mdns.conflict != NULL) {
        mdns.conflict(mdns.callback_context);
    }
}

static void on_response(const ipv4_udp_datagram_t *datagram) {
    if (datagram->source_port != MDNS_PORT || is_waiting_to_probe() || !response_was_invited(datagram)
        || !response_conflicts(datagram->data, datagram->len)) {
        return;
    }

    enter_conflict();
}

/* ------------------------------------------------------------------------- */
/* Receiving                                                                 */
/* ------------------------------------------------------------------------- */

/* A packet to the mDNS group cannot have crossed a router. One sent to
 * this host alone must show a source on this subnet (RFC 6762 section 11).
 * One sent to a broadcast address or to another group is not mDNS. */
static bool source_is_on_link(const ipv4_udp_datagram_t *datagram) {
    if (datagram->broadcast) {
        return datagram->destination == MDNS_GROUP;
    }

    return sender_is_on_subnet(datagram);
}

static bool is_active(void) {
    return mdns.state == MDNS_PROBING || mdns.state == MDNS_ANNOUNCING || mdns.state == MDNS_RUNNING;
}

static void on_datagram(const ipv4_udp_datagram_t *datagram, void *context) {
    uint16_t flags;

    (void) context;

    if (!is_active() || datagram->len < DNS_HEADER_BYTES || !source_is_on_link(datagram)) {
        return;
    }

    flags = ipv4_read_u16(datagram->data + DNS_FLAGS_OFFSET);

    /* RFC 6762 sections 18.3 and 18.11 */
    if ((flags & (DNS_FLAG_OPCODE_MASK | DNS_FLAG_RCODE_MASK)) != 0) {
        return;
    }

    if ((flags & DNS_FLAG_RESPONSE) != 0) {
        on_response(datagram);
    } else if (mdns.state == MDNS_PROBING) {
        on_probe_query(datagram);
    } else {
        on_query(datagram);
    }
}

/* ------------------------------------------------------------------------- */
/* API                                                                       */
/* ------------------------------------------------------------------------- */

/* The label, then "local" in place of the root that ends it */
static bool set_name(const char *hostname) {
    uint16_t label_len = ipv4_dns_encode_name(hostname, mdns.name, 1 + DNS_MAX_LABEL_BYTES + 1);

    /* More than one label would be a name with dots in it */
    if (label_len == 0 || mdns.name[0] + 2 != label_len) {
        return false;
    }

    memcpy(mdns.name + label_len - 1, local_suffix, sizeof(local_suffix));
    mdns.name_len = (uint16_t) (label_len - 1 + sizeof(local_suffix));

    return true;
}

static bool take_group_and_port(void) {
    if (!ipv4_multicast_join(MDNS_GROUP)) {
        return false;
    }

    if (!ipv4_udp_bind(MDNS_PORT, on_datagram, NULL)) {
        ipv4_multicast_leave(MDNS_GROUP);
        return false;
    }

    return true;
}

bool ipv4_mdns_start(const ipv4_mdns_config_t *config) {
    discard_stale_state();

    if (mdns.state != MDNS_STOPPED || config == NULL || !set_name(config->hostname) || !take_group_and_port()) {
        return false;
    }

    mdns.conflict = config->conflict;
    mdns.callback_context = config->callback_context;
    mdns.conflict_reported = false;
    mdns.timer.do_work = timer_worker;
    mdns.link_listener.link_changed = on_link_changed;
    mdns.address_listener.addresses_changed = on_addresses_changed;

    ipv4_stack_add_link_listener(&mdns.link_listener);
    ipv4_stack_add_address_listener(&mdns.address_listener);

    restart();
    return true;
}

bool ipv4_mdns_responding(void) {
    discard_stale_state();
    return mdns.state == MDNS_ANNOUNCING || mdns.state == MDNS_RUNNING;
}

void ipv4_mdns_stop(void) {
    discard_stale_state();

    if (mdns.state == MDNS_STOPPED) {
        return;
    }

    if (ipv4_mdns_responding()) {
        send_multicast(ANSWER_ADDRESS, 0);
    }

    cancel_timer();
    cancel_legacy_retry();
    ipv4_udp_unbind(MDNS_PORT);
    ipv4_multicast_leave(MDNS_GROUP);
    mdns.state = MDNS_STOPPED;
}
