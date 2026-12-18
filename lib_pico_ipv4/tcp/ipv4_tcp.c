/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * TCP: the connection table, listening ports, and the application's side
 * of a connection.
 */

#include <string.h>

#include "ipv4_tcp_internal.h"
#include "ipv4_random.h"

/* Windows and send-buffer counts are kept in 16 bits */
_Static_assert(PICO_IPV4_TCP_RECEIVE_WINDOW <= 65535, "PICO_IPV4_TCP_RECEIVE_WINDOW must not exceed 65535");
_Static_assert(PICO_IPV4_TCP_SEND_BUFFER <= 65535, "PICO_IPV4_TCP_SEND_BUFFER must not exceed 65535");

/* RFC 6298 section 2.1 */
#define RTO_INITIAL_MS                  1000u

/* RFC 5681 section 3.1 */
#define SSTHRESH_INITIAL                65535u

/* RFC 6335 section 6: the dynamic ports */
#define EPHEMERAL_PORT_FIRST            49152u
#define EPHEMERAL_PORT_COUNT            16384u
#define EPHEMERAL_PORT_TRIES            8

typedef struct {
    uint16_t port;                      /* 0: free */
    const ipv4_tcp_handlers_t *handlers;
    void *context;
} tcp_listener_t;

static ipv4_tcp_connection_t connections[PICO_IPV4_TCP_CONNECTIONS];
static tcp_listener_t listeners[PICO_IPV4_TCP_LISTENERS];

static ipv4_link_listener_t link_listener;
static ipv4_icmp_error_listener_t icmp_error_listener;

ipv4_tcp_connection_t *tcp_connection_in_input;

/* ------------------------------------------------------------------------- */
/* Connection table                                                          */
/* ------------------------------------------------------------------------- */

ipv4_tcp_connection_t *tcp_find_connection(ipv4_address_t remote_address, uint16_t remote_port, uint16_t local_port) {
    for (uint8_t i = 0; i < PICO_IPV4_TCP_CONNECTIONS; i++) {
        ipv4_tcp_connection_t *connection = &connections[i];

        if (connection->state != TCP_FREE && connection->local_port == local_port
            && connection->remote_port == remote_port && connection->remote_address == remote_address) {
            return connection;
        }
    }

    return NULL;
}

static ipv4_tcp_connection_t *find_in_state(tcp_state_t state) {
    for (uint8_t i = 0; i < PICO_IPV4_TCP_CONNECTIONS; i++) {
        if (connections[i].state == state) {
            return &connections[i];
        }
    }

    return NULL;
}

void tcp_release(ipv4_tcp_connection_t *connection) {
    tcp_timer_stop(connection);
    connection->state = TCP_FREE;

    if (tcp_connection_in_input == connection) {
        tcp_connection_in_input = NULL;
    }
}

/* A SYN answered and not yet confirmed, of which the application has not
 * been told. The one answered most often has waited longest. */
static ipv4_tcp_connection_t *find_oldest_half_open(void) {
    ipv4_tcp_connection_t *oldest = NULL;

    for (uint8_t i = 0; i < PICO_IPV4_TCP_CONNECTIONS; i++) {
        ipv4_tcp_connection_t *connection = &connections[i];
        bool half_open = connection->state == TCP_SYN_RECEIVED && connection->passive;

        if (half_open && (oldest == NULL || connection->retransmits > oldest->retransmits)) {
            oldest = connection;
        }
    }

    return oldest;
}

/* When none is free, a connection lingering in TIME-WAIT gives way; failing
 * that, the oldest half-open one, so that SYNs from nowhere cannot keep
 * the table full */
static ipv4_tcp_connection_t *take_free_connection(void) {
    ipv4_tcp_connection_t *connection = find_in_state(TCP_FREE);

    if (connection != NULL) {
        return connection;
    }

    connection = find_in_state(TCP_TIME_WAIT);

    if (connection == NULL) {
        connection = find_oldest_half_open();
    }

    if (connection != NULL) {
        tcp_release(connection);
    }

    return connection;
}

/* The sequence number is random (RFC 6528 asks for a keyed hash of the
 * addresses and ports plus a clock; a random number hides as much) */
static ipv4_tcp_connection_t *new_connection(ipv4_address_t remote_address, uint16_t remote_port,
                                             uint16_t local_port) {
    ipv4_tcp_connection_t *connection = take_free_connection();

    if (connection == NULL) {
        return NULL;
    }

    memset(connection, 0, sizeof(*connection));
    tcp_timer_init(connection);

    connection->remote_address = remote_address;
    connection->remote_port = remote_port;
    connection->local_port = local_port;
    connection->iss = ipv4_random();
    connection->snd_una = connection->iss;
    connection->snd_nxt = connection->iss + 1;
    connection->snd_max = connection->snd_nxt;
    connection->send_mss = TCP_DEFAULT_MSS;
    connection->rto_ms = RTO_INITIAL_MS;

    return connection;
}

/* Before the first segment: the SYN carries the window */
static void take_receive_space_from_handlers(ipv4_tcp_connection_t *connection) {
    uint16_t space = connection->handlers != NULL ? connection->handlers->receive_space : 0;

    if (space == 0) {
        return;
    }

    connection->receive_limited = true;
    connection->receive_space = space < PICO_IPV4_TCP_RECEIVE_WINDOW ? space : PICO_IPV4_TCP_RECEIVE_WINDOW;
    connection->receive_limit = connection->receive_space;
}

static void begin_handshake(ipv4_tcp_connection_t *connection, tcp_state_t state) {
    take_receive_space_from_handlers(connection);
    connection->state = state;
    tcp_send_syn(connection);
    tcp_timer_start(connection, TCP_TIMER_RETRANSMIT, connection->rto_ms);
}

/* ------------------------------------------------------------------------- */
/* Telling the application                                                   */
/* ------------------------------------------------------------------------- */

void tcp_end(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason) {
    const ipv4_tcp_handlers_t *handlers = connection->handlers;
    bool owed = connection->known_to_application;

    connection->known_to_application = false;
    tcp_release(connection);

    if (owed && handlers != NULL && handlers->closed != NULL) {
        handlers->closed(connection, reason, connection->context);
    }
}

/* The record stays, to acknowledge a FIN the peer repeats, but the
 * application has seen the last of it */
void tcp_enter_time_wait(ipv4_tcp_connection_t *connection) {
    const ipv4_tcp_handlers_t *handlers = connection->handlers;
    bool owed = connection->known_to_application;

    connection->state = TCP_TIME_WAIT;
    connection->known_to_application = false;
    connection->handlers = NULL;
    tcp_timer_start(connection, TCP_TIMER_TIME_WAIT, PICO_IPV4_TCP_TIME_WAIT_MS);

    if (owed && handlers != NULL && handlers->closed != NULL) {
        handlers->closed(connection, IPV4_TCP_CLOSED, connection->context);
    }
}

/* RFC 5681 section 3.1: the initial window, by segment size */
static uint32_t initial_congestion_window(uint16_t mss) {
    if (mss > 2190) {
        return 2u * mss;
    }

    return mss > 1095 ? 3u * mss : 4u * mss;
}

void tcp_established(ipv4_tcp_connection_t *connection) {
    connection->state = TCP_ESTABLISHED;
    connection->cwnd = initial_congestion_window(connection->send_mss);
    connection->ssthresh = SSTHRESH_INITIAL;
    connection->retransmits = 0;
    connection->known_to_application = true;

    if (connection->handlers != NULL && connection->handlers->connected != NULL) {
        connection->handlers->connected(connection, connection->context);
    }
}

void tcp_notify_sent(ipv4_tcp_connection_t *connection) {
    if (connection->handlers != NULL && connection->handlers->sent != NULL) {
        connection->handlers->sent(connection, ipv4_tcp_send_space(connection), connection->context);
    }
}

void tcp_notify_peer_closed(ipv4_tcp_connection_t *connection) {
    if (connection->handlers != NULL && connection->handlers->peer_closed != NULL) {
        connection->handlers->peer_closed(connection, connection->context);
    }
}

/* How much the application took */
uint16_t tcp_offer_data(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len) {
    uint16_t taken;

    if (connection->handlers == NULL || connection->handlers->received == NULL) {
        return len;
    }

    taken = connection->handlers->received(connection, data, len, connection->context);

    return taken < len ? taken : len;
}

/* ------------------------------------------------------------------------- */
/* Listening ports                                                           */
/* ------------------------------------------------------------------------- */

/* find_listener(0) is a free entry */
static tcp_listener_t *find_listener(uint16_t port) {
    for (uint8_t i = 0; i < PICO_IPV4_TCP_LISTENERS; i++) {
        if (listeners[i].port == port) {
            return &listeners[i];
        }
    }

    return NULL;
}

bool ipv4_tcp_listen(uint16_t port, const ipv4_tcp_handlers_t *handlers, void *context) {
    tcp_listener_t *listener = find_listener(0);

    if (port == 0 || handlers == NULL || listener == NULL || find_listener(port) != NULL) {
        return false;
    }

    *listener = (tcp_listener_t) { .port = port, .handlers = handlers, .context = context };
    return true;
}

void ipv4_tcp_unlisten(uint16_t port) {
    tcp_listener_t *listener = port != 0 ? find_listener(port) : NULL;

    if (listener != NULL) {
        listener->port = 0;
    }
}

bool tcp_is_listening(uint16_t port) {
    return port != 0 && find_listener(port) != NULL;
}

/* Connections to a listening port that are still in their handshake */
static uint8_t handshakes_to(uint16_t port) {
    uint8_t count = 0;

    for (uint8_t i = 0; i < PICO_IPV4_TCP_CONNECTIONS; i++) {
        const ipv4_tcp_connection_t *connection = &connections[i];

        if (connection->state == TCP_SYN_RECEIVED && connection->passive && connection->local_port == port) {
            count++;
        }
    }

    return count;
}

/* A listener with no room says so before the SYN is answered. The SYN is
 * then dropped and the peer tries again; answering it and resetting the
 * connection once it had opened would tell the peer it had been refused. */
static bool listener_is_accepting(const tcp_listener_t *listener) {
    return listener->handlers->accepting == NULL
           || listener->handlers->accepting(handshakes_to(listener->port), listener->context);
}

ipv4_tcp_connection_t *tcp_accept(const tcp_segment_t *syn) {
    const tcp_listener_t *listener = tcp_is_listening(syn->destination_port) ? find_listener(syn->destination_port)
                                                                              : NULL;
    ipv4_tcp_connection_t *connection;

    if (listener == NULL || !listener_is_accepting(listener)) {
        return NULL;
    }

    connection = new_connection(syn->source, syn->source_port, syn->destination_port);

    if (connection == NULL) {
        return NULL;
    }

    connection->handlers = listener->handlers;
    connection->context = listener->context;
    connection->passive = true;
    connection->rcv_nxt = syn->sequence + 1;
    connection->snd_wnd = syn->window;
    connection->max_window = syn->window;

    connection->send_mss = tcp_send_mss_for(syn->mss);

    begin_handshake(connection, TCP_SYN_RECEIVED);

    return connection;
}

/* ------------------------------------------------------------------------- */
/* Opening                                                                   */
/* ------------------------------------------------------------------------- */

/* 0 if every try landed on a port already talking to that peer */
static uint16_t pick_local_port(ipv4_address_t remote_address, uint16_t remote_port) {
    for (uint8_t tries = 0; tries < EPHEMERAL_PORT_TRIES; tries++) {
        uint16_t port = (uint16_t) (EPHEMERAL_PORT_FIRST + ipv4_random() % EPHEMERAL_PORT_COUNT);

        if (tcp_find_connection(remote_address, remote_port, port) == NULL) {
            return port;
        }
    }

    return 0;
}

ipv4_tcp_connection_t *ipv4_tcp_connect(ipv4_address_t address, uint16_t port, const ipv4_tcp_handlers_t *handlers,
                                        void *context) {
    uint16_t local_port = pick_local_port(address, port);
    ipv4_tcp_connection_t *connection;

    if (local_port == 0 || port == 0 || address == IPV4_ADDRESS_NONE) {
        return NULL;
    }

    connection = new_connection(address, port, local_port);

    if (connection == NULL) {
        return NULL;
    }

    connection->handlers = handlers;
    connection->context = context;
    connection->known_to_application = true;
    begin_handshake(connection, TCP_SYN_SENT);

    return connection;
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

static bool can_queue_data(const ipv4_tcp_connection_t *connection) {
    return connection->state == TCP_ESTABLISHED || connection->state == TCP_CLOSE_WAIT;
}

uint16_t ipv4_tcp_send_space(const ipv4_tcp_connection_t *connection) {
    return can_queue_data(connection) ? (uint16_t) (PICO_IPV4_TCP_SEND_BUFFER - connection->send_len) : 0;
}

static void append_to_queue(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len) {
    uint16_t tail = (uint16_t) ((connection->send_head + connection->send_len) % PICO_IPV4_TCP_SEND_BUFFER);
    uint16_t first = (uint16_t) (PICO_IPV4_TCP_SEND_BUFFER - tail);

    if (first > len) {
        first = len;
    }

    memcpy(connection->send_buffer + tail, data, first);
    memcpy(connection->send_buffer, data + first, (size_t) (len - first));
    connection->send_len = (uint16_t) (connection->send_len + len);
}

/* Output for the connection whose segment is being processed waits for the
 * processing to finish, so that data queued by a callback and the
 * acknowledgement of what it was given leave in one segment */
static void output_unless_in_input(ipv4_tcp_connection_t *connection) {
    if (connection != tcp_connection_in_input) {
        tcp_output(connection);
    }
}

uint16_t ipv4_tcp_send(ipv4_tcp_connection_t *connection, const void *data, uint16_t len) {
    uint16_t space = ipv4_tcp_send_space(connection);

    if (len > space) {
        len = space;
    }

    if (len == 0) {
        return 0;
    }

    append_to_queue(connection, data, len);
    output_unless_in_input(connection);

    return len;
}

void ipv4_tcp_set_no_delay(ipv4_tcp_connection_t *connection, bool no_delay) {
    connection->no_delay = no_delay;

    if (no_delay) {
        output_unless_in_input(connection);
    }
}

/* ------------------------------------------------------------------------- */
/* Receiving                                                                 */
/* ------------------------------------------------------------------------- */

/* Receiver's silly window avoidance (RFC 9293 section 3.8.6.2.2): the
 * window grows by at least this much or not at all */
static uint16_t window_step(const ipv4_tcp_connection_t *connection) {
    uint16_t half_buffer = (uint16_t) (connection->receive_limit / 2);

    return half_buffer < TCP_LOCAL_MSS ? half_buffer : TCP_LOCAL_MSS;
}

/* The right edge never moves back: what was offered and is still open
 * stays offered, whatever the space is now */
static uint16_t limited_window(const ipv4_tcp_connection_t *connection) {
    uint32_t smallest_growth = (uint32_t) connection->window_offered + window_step(connection);

    if (connection->receive_space < smallest_growth) {
        return connection->window_offered;
    }

    return connection->receive_space;
}

uint16_t tcp_receive_window(const ipv4_tcp_connection_t *connection) {
    if (connection->receive_paused) {
        return 0;
    }

    return connection->receive_limited ? limited_window(connection) : PICO_IPV4_TCP_RECEIVE_WINDOW;
}

uint16_t tcp_largest_receive_window(const ipv4_tcp_connection_t *connection) {
    if (!connection->receive_limited) {
        return PICO_IPV4_TCP_RECEIVE_WINDOW;
    }

    return connection->receive_limit > 0 ? connection->receive_limit : 1;
}

void tcp_note_sequence_received(ipv4_tcp_connection_t *connection, uint16_t len) {
    connection->window_offered = (uint16_t) (connection->window_offered > len ? connection->window_offered - len : 0);
}

/* A space set from inside the callback already allows for what it took */
void tcp_note_data_taken(ipv4_tcp_connection_t *connection, uint16_t taken) {
    tcp_note_sequence_received(connection, taken);

    if (connection->receive_limited && !connection->space_set_while_offered) {
        connection->receive_space = (uint16_t) (connection->receive_space > taken ? connection->receive_space - taken
                                                                                 : 0);
    }
}

static void store_receive_space(ipv4_tcp_connection_t *connection, uint16_t space) {
    connection->receive_limited = true;
    connection->receive_space = space < PICO_IPV4_TCP_RECEIVE_WINDOW ? space : PICO_IPV4_TCP_RECEIVE_WINDOW;
    connection->space_set_while_offered = connection == tcp_connection_in_input;

    if (connection->receive_space > connection->receive_limit) {
        connection->receive_limit = connection->receive_space;
    }
}

static void announce_window(ipv4_tcp_connection_t *connection) {
    if (!tcp_can_receive_data(connection->state)) {
        return;
    }

    if (connection == tcp_connection_in_input) {
        connection->ack_pending = true;
    } else {
        tcp_send_ack(connection);
    }
}

void ipv4_tcp_set_receive_space(ipv4_tcp_connection_t *connection, uint16_t space) {
    uint16_t window_before = tcp_receive_window(connection);

    store_receive_space(connection, space);

    if (connection->receive_paused && space > 0) {
        ipv4_tcp_receive_resume(connection);
        return;
    }

    if (tcp_receive_window(connection) > window_before) {
        announce_window(connection);
    }
}

/* The acknowledgement carries the reopened window. Called from inside the
 * received handler, the pause that its short return is about to cause is
 * the one meant. */
void ipv4_tcp_receive_resume(ipv4_tcp_connection_t *connection) {
    if (!connection->receive_paused) {
        connection->resumed_while_offered = connection == tcp_connection_in_input;
        return;
    }

    connection->receive_paused = false;

    if (connection == tcp_connection_in_input) {
        connection->ack_pending = true;
    } else {
        tcp_send_ack(connection);
    }
}

/* ------------------------------------------------------------------------- */
/* Closing                                                                   */
/* ------------------------------------------------------------------------- */

static void queue_fin(ipv4_tcp_connection_t *connection, tcp_state_t state) {
    connection->state = state;
    connection->fin_queued = true;
    output_unless_in_input(connection);
}

void ipv4_tcp_close(ipv4_tcp_connection_t *connection) {
    switch (connection->state) {
        case TCP_SYN_SENT:
            tcp_end(connection, IPV4_TCP_CLOSED);
            break;

        case TCP_SYN_RECEIVED:          /* the application's only after a simultaneous open */
            tcp_send_reset(connection);
            tcp_end(connection, IPV4_TCP_CLOSED);
            break;

        case TCP_ESTABLISHED:
            queue_fin(connection, TCP_FIN_WAIT_1);
            break;

        case TCP_CLOSE_WAIT:
            queue_fin(connection, TCP_LAST_ACK);
            break;

        default:                        /* closed already */
            break;
    }
}

static bool is_synchronized(tcp_state_t state) {
    return state != TCP_FREE && state != TCP_SYN_SENT && state != TCP_TIME_WAIT;
}

void ipv4_tcp_abort(ipv4_tcp_connection_t *connection) {
    if (!connection->known_to_application) {
        return;
    }

    if (is_synchronized(connection->state)) {
        tcp_send_reset(connection);
    }

    connection->known_to_application = false;
    tcp_release(connection);
}

void ipv4_tcp_set_context(ipv4_tcp_connection_t *connection, void *context) {
    connection->context = context;
}

ipv4_address_t ipv4_tcp_remote_address(const ipv4_tcp_connection_t *connection) {
    return connection->remote_address;
}

uint16_t ipv4_tcp_remote_port(const ipv4_tcp_connection_t *connection) {
    return connection->remote_port;
}

uint16_t ipv4_tcp_local_port(const ipv4_tcp_connection_t *connection) {
    return connection->local_port;
}

/* ------------------------------------------------------------------------- */
/* Set-up                                                                    */
/* ------------------------------------------------------------------------- */

/* Nothing can be sent or heard, for how long is unknown, and the far end
 * may be another machine when the link returns */
static void on_link_changed(bool up) {
    if (up) {
        return;
    }

    for (uint8_t i = 0; i < PICO_IPV4_TCP_CONNECTIONS; i++) {
        if (connections[i].state != TCP_FREE) {
            tcp_end(&connections[i], IPV4_TCP_LINK_DOWN);
        }
    }
}

static void on_link_write_ready(void) {
    for (uint8_t i = 0; i < PICO_IPV4_TCP_CONNECTIONS; i++) {
        if (connections[i].state != TCP_FREE && connections[i].awaiting_link) {
            tcp_link_has_room(&connections[i]);
        }
    }
}

/* ipv4_init() is about to replace the stack: no timer may outlive it */
static void before_stack_reset(void) {
    for (uint8_t i = 0; i < PICO_IPV4_TCP_CONNECTIONS; i++) {
        async_context_remove_at_time_worker(ipv4_stack.context, &connections[i].timer);
    }
}

static ipv4_reset_hook_t reset_hook = { .before_reset = before_stack_reset };

/* Called again, on the same stack or after another ipv4_init(), it starts
 * afresh: connections are forgotten without a word to their peers */
bool ipv4_tcp_init(void) {
    if (ipv4_stack.context != NULL) {
        before_stack_reset();
    }

    ipv4_stack_add_reset_hook(&reset_hook);
    memset(connections, 0, sizeof(connections));
    memset(listeners, 0, sizeof(listeners));
    tcp_connection_in_input = NULL;

    if (!ipv4_register_protocol(IPV4_PROTOCOL_TCP, tcp_input, NULL)) {
        return false;
    }

    link_listener.link_changed = on_link_changed;
    ipv4_stack_add_link_listener(&link_listener);
    ipv4_stack.write_ready = on_link_write_ready;

    icmp_error_listener.protocol = IPV4_PROTOCOL_TCP;
    icmp_error_listener.on_unreachable = tcp_unreachable;
    ipv4_icmp_add_error_listener(&icmp_error_listener);

    return true;
}
