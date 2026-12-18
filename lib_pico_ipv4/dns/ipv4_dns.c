/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * DNS stub resolver. Each outstanding question has an entry and an at-time
 * worker for its repeats; all share one UDP port, bound at a random number
 * while any is outstanding. With the random identifier that is what an
 * off-path forger has to guess (RFC 5452).
 */

#include <string.h>

#include "ipv4_dns.h"
#include "ipv4_udp.h"

#include "ipv4_internal.h"
#include "ipv4_dns_message.h"
#include "ipv4_random.h"

#define DNS_SERVER_PORT                 53

#define DNS_SENDS                       3
#define DNS_FIRST_TIMEOUT_MS            1000u   /* doubled for each repeat */

/* The first question to a server not yet in the ARP table goes no further
 * than the stack. It is sent again shortly, without counting. */
#define DNS_UNSENT_RETRY_MS             250u
#define DNS_UNSENT_RETRIES              4

typedef struct {
    bool outstanding;
    uint16_t id;
    ipv4_address_t server;
    uint8_t sends;
    uint8_t unsent;
    uint8_t name[PICO_IPV4_DNS_NAME_BYTES];
    uint16_t name_len;
    ipv4_dns_callback_t callback;
    void *context;
    async_at_time_worker_t timer;
} dns_query_t;

static struct {
    uint32_t generation;                /* of the stack this state belongs to */
    ipv4_address_t server;
    uint16_t port;                      /* 0: not bound */
    bool resetting;                     /* no new question while the old are failed */
    dns_query_t queries[PICO_IPV4_DNS_QUERIES];
} dns;

static void finish(dns_query_t *query, ipv4_dns_result_t result, ipv4_address_t address);

/* ipv4_init() is about to replace the stack: no timer may outlive it, and
 * every outstanding question is answered as failed, so nobody waits for
 * an answer that cannot come. Under the context's lock, where the
 * callbacks always run. */
static void before_stack_reset(void) {
    async_context_acquire_lock_blocking(ipv4_stack.context);
    dns.resetting = true;

    for (uint8_t i = 0; i < PICO_IPV4_DNS_QUERIES; i++) {
        dns_query_t *query = &dns.queries[i];

        if (query->outstanding) {
            finish(query, IPV4_DNS_FAILED, IPV4_ADDRESS_NONE);
        } else {
            async_context_remove_at_time_worker(ipv4_stack.context, &query->timer);
        }
    }

    dns.resetting = false;
    async_context_release_lock(ipv4_stack.context);
}

static ipv4_reset_hook_t reset_hook = { .before_reset = before_stack_reset };

/* State left from before the last ipv4_init() refers to ports that are
 * gone */
static void discard_stale_state(void) {
    ipv4_stack_add_reset_hook(&reset_hook);

    if (dns.generation != ipv4_stack_generation()) {
        memset(&dns, 0, sizeof(dns));
        dns.generation = ipv4_stack_generation();
    }
}

/* ------------------------------------------------------------------------- */
/* The table                                                                 */
/* ------------------------------------------------------------------------- */

static dns_query_t *find_free_query(void) {
    for (uint8_t i = 0; i < PICO_IPV4_DNS_QUERIES; i++) {
        if (!dns.queries[i].outstanding) {
            return &dns.queries[i];
        }
    }

    return NULL;
}

static dns_query_t *find_query(uint16_t id) {
    for (uint8_t i = 0; i < PICO_IPV4_DNS_QUERIES; i++) {
        if (dns.queries[i].outstanding && dns.queries[i].id == id) {
            return &dns.queries[i];
        }
    }

    return NULL;
}

static uint16_t unused_id(void) {
    uint16_t id = (uint16_t) ipv4_random();

    while (find_query(id) != NULL) {
        id++;
    }

    return id;
}

/* ------------------------------------------------------------------------- */
/* Asking                                                                    */
/* ------------------------------------------------------------------------- */

static bool send_question(const dns_query_t *query) {
    uint8_t *message = ipv4_udp_payload();
    uint8_t *question = message + DNS_HEADER_BYTES;

    memset(message, 0, DNS_HEADER_BYTES);
    ipv4_write_u16(message + DNS_ID_OFFSET, query->id);
    ipv4_write_u16(message + DNS_FLAGS_OFFSET, DNS_FLAG_RECURSION_DESIRED);
    ipv4_write_u16(message + DNS_QUESTIONS_OFFSET, 1);

    memcpy(question, query->name, query->name_len);
    ipv4_write_u16(question + query->name_len, DNS_TYPE_A);
    ipv4_write_u16(question + query->name_len + 2, DNS_CLASS_IN);

    return ipv4_udp_send(dns.port, query->server, DNS_SERVER_PORT,
                         (uint16_t) (DNS_HEADER_BYTES + query->name_len + DNS_QUESTION_FIXED_BYTES));
}

static void arm(dns_query_t *query, uint32_t ms) {
    async_context_add_at_time_worker_in_ms(ipv4_stack.context, &query->timer, ms);
}

static void ask(dns_query_t *query) {
    if (!send_question(query) && query->unsent < DNS_UNSENT_RETRIES) {
        query->unsent++;
        arm(query, DNS_UNSENT_RETRY_MS);
        return;
    }

    arm(query, DNS_FIRST_TIMEOUT_MS << query->sends);
    query->sends++;
}

/* ------------------------------------------------------------------------- */
/* Finishing                                                                 */
/* ------------------------------------------------------------------------- */

static bool any_outstanding(void) {
    for (uint8_t i = 0; i < PICO_IPV4_DNS_QUERIES; i++) {
        if (dns.queries[i].outstanding) {
            return true;
        }
    }

    return false;
}

static void close_port_if_idle(void) {
    if (dns.port != 0 && !any_outstanding()) {
        ipv4_udp_unbind(dns.port);
        dns.port = 0;
    }
}

/* The entry is free before the callback, which may ask for another name */
static void finish(dns_query_t *query, ipv4_dns_result_t result, ipv4_address_t address) {
    ipv4_dns_callback_t callback = query->callback;
    void *context = query->context;

    async_context_remove_at_time_worker(ipv4_stack.context, &query->timer);
    query->outstanding = false;
    close_port_if_idle();

    callback(result, address, context);
}

static void timer_worker(async_context_t *context, async_at_time_worker_t *worker) {
    dns_query_t *query = worker->user_data;

    (void) context;

    if (query->sends >= DNS_SENDS) {
        finish(query, IPV4_DNS_TIMED_OUT, IPV4_ADDRESS_NONE);
    } else {
        ask(query);
    }
}

/* ------------------------------------------------------------------------- */
/* The answer                                                                */
/* ------------------------------------------------------------------------- */

static bool is_response_to_one_query(const uint8_t *message, uint16_t len) {
    uint16_t flags;

    if (len < DNS_HEADER_BYTES) {
        return false;
    }

    flags = ipv4_read_u16(message + DNS_FLAGS_OFFSET);

    return (flags & DNS_FLAG_RESPONSE) != 0 && (flags & DNS_FLAG_OPCODE_MASK) == 0
           && ipv4_read_u16(message + DNS_QUESTIONS_OFFSET) == 1;
}

/* The question must come back as it was asked (RFC 5452 section 9.1) */
static bool echoes_question(const uint8_t *message, uint16_t len, const dns_query_t *query, dns_entry_t *question) {
    return ipv4_dns_read_question(message, len, DNS_HEADER_BYTES, question)
           && question->type == DNS_TYPE_A && question->record_class == DNS_CLASS_IN
           && ipv4_dns_name_is(message, len, DNS_HEADER_BYTES, query->name);
}

/* The query this datagram answers, with where its answers start */
static dns_query_t *query_answered(const ipv4_udp_datagram_t *datagram, uint16_t *answers_at) {
    const uint8_t *message = datagram->data;
    dns_query_t *query;
    dns_entry_t question;

    if (datagram->broadcast || datagram->source_port != DNS_SERVER_PORT
        || !is_response_to_one_query(message, datagram->len)) {
        return NULL;
    }

    query = find_query(ipv4_read_u16(message + DNS_ID_OFFSET));

    if (query == NULL || datagram->source != query->server
        || !echoes_question(message, datagram->len, query, &question)) {
        return NULL;
    }

    *answers_at = question.next;
    return query;
}

static bool is_address_record(const dns_entry_t *record) {
    return record->type == DNS_TYPE_A && record->record_class == DNS_CLASS_IN
           && record->data_len == DNS_A_DATA_BYTES;
}

/* The first address among the answers. An alias (CNAME) is answered by a
 * recursive server with the chain and the address it leads to; the chain
 * is not checked. */
static ipv4_dns_result_t find_address(const uint8_t *message, uint16_t len, uint16_t at, ipv4_address_t *address) {
    uint16_t answers = ipv4_read_u16(message + DNS_ANSWERS_OFFSET);

    for (uint16_t i = 0; i < answers; i++) {
        dns_entry_t record;

        if (!ipv4_dns_read_record(message, len, at, &record)) {
            return IPV4_DNS_FAILED;
        }

        if (is_address_record(&record)) {
            *address = ipv4_read_u32(record.data);
            return IPV4_DNS_FOUND;
        }

        at = record.next;
    }

    return IPV4_DNS_NO_SUCH_NAME;
}

/* A truncated answer would be asked for again over TCP, which is not done */
static ipv4_dns_result_t read_response(const uint8_t *message, uint16_t len, uint16_t answers_at,
                                       ipv4_address_t *address) {
    uint16_t flags = ipv4_read_u16(message + DNS_FLAGS_OFFSET);
    uint8_t rcode = flags & DNS_FLAG_RCODE_MASK;

    if (rcode == DNS_RCODE_NAME_ERROR) {
        return IPV4_DNS_NO_SUCH_NAME;
    }

    if (rcode != 0 || (flags & DNS_FLAG_TRUNCATED) != 0) {
        return IPV4_DNS_FAILED;
    }

    return find_address(message, len, answers_at, address);
}

static void on_datagram(const ipv4_udp_datagram_t *datagram, void *context) {
    ipv4_address_t address = IPV4_ADDRESS_NONE;
    uint16_t answers_at = 0;
    dns_query_t *query = query_answered(datagram, &answers_at);
    ipv4_dns_result_t result;

    (void) context;

    if (query == NULL) {
        return;
    }

    result = read_response(datagram->data, datagram->len, answers_at, &address);
    finish(query, result, address);
}

/* ------------------------------------------------------------------------- */
/* API                                                                       */
/* ------------------------------------------------------------------------- */

void ipv4_dns_set_server(ipv4_address_t server) {
    discard_stale_state();
    dns.server = server;
}

ipv4_address_t ipv4_dns_server(void) {
    discard_stale_state();
    return dns.server;
}

static bool open_port(void) {
    if (dns.port == 0) {
        dns.port = ipv4_udp_bind_ephemeral(on_datagram, NULL);
    }

    return dns.port != 0;
}

bool ipv4_dns_resolve(const char *name, ipv4_dns_callback_t callback, void *context) {
    dns_query_t *query;
    uint16_t name_len;

    discard_stale_state();
    query = find_free_query();

    if (query == NULL || callback == NULL || dns.server == IPV4_ADDRESS_NONE || dns.resetting) {
        return false;
    }

    name_len = ipv4_dns_encode_name(name, query->name, sizeof(query->name));

    if (name_len == 0 || !open_port()) {
        return false;
    }

    query->id = unused_id();
    query->outstanding = true;
    query->server = dns.server;
    query->name_len = name_len;
    query->sends = 0;
    query->unsent = 0;
    query->callback = callback;
    query->context = context;
    query->timer.do_work = timer_worker;
    query->timer.user_data = query;

    ask(query);
    return true;
}
