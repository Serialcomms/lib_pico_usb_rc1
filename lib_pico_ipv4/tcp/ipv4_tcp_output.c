/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * TCP output: segment format, the decision of what to send next, and the
 * connection's timer.
 *
 * The stack has one transmit frame, so nothing is kept in segment form.
 * Each segment is built from the connection's send buffer when it is sent,
 * and built again if it has to be retransmitted.
 */

#include <string.h>

#include "ipv4_tcp_internal.h"
#include "ipv4_platform.h"

#define TCP_SOURCE_PORT_OFFSET          0
#define TCP_DESTINATION_PORT_OFFSET     2
#define TCP_SEQUENCE_OFFSET             4
#define TCP_ACKNOWLEDGEMENT_OFFSET      8
#define TCP_DATA_OFFSET_OFFSET          12
#define TCP_FLAGS_OFFSET                13
#define TCP_WINDOW_OFFSET               14
#define TCP_CHECKSUM_OFFSET             16
#define TCP_URGENT_OFFSET               18

#define TCP_OPTION_MSS                  2

/* Clock granularity, the G of RFC 6298 */
#define RTO_GRANULARITY_MS              1u

/* ------------------------------------------------------------------------- */
/* Segment format                                                            */
/* ------------------------------------------------------------------------- */

typedef struct {
    ipv4_address_t destination;
    uint16_t source_port;
    uint16_t destination_port;
    uint32_t sequence;
    uint32_t acknowledgement;
    uint8_t flags;
    uint16_t window;
    bool mss_option;                    /* on a SYN: what this end will take */
    uint16_t data_len;                  /* already at segment_data() */
} tcp_outgoing_t;

static uint16_t header_length(bool mss_option) {
    return (uint16_t) (TCP_HEADER_BYTES + (mss_option ? TCP_MSS_OPTION_BYTES : 0));
}

/* Where the data of the next segment is built */
static uint8_t *segment_data(bool mss_option) {
    return ipv4_output_payload() + header_length(mss_option);
}

static void write_mss_option(uint8_t *option) {
    option[0] = TCP_OPTION_MSS;
    option[1] = TCP_MSS_OPTION_BYTES;
    ipv4_write_u16(option + 2, TCP_LOCAL_MSS);
}

static void write_header(uint8_t *tcp, const tcp_outgoing_t *segment) {
    uint16_t header_len = header_length(segment->mss_option);

    ipv4_write_u16(tcp + TCP_SOURCE_PORT_OFFSET, segment->source_port);
    ipv4_write_u16(tcp + TCP_DESTINATION_PORT_OFFSET, segment->destination_port);
    ipv4_write_u32(tcp + TCP_SEQUENCE_OFFSET, segment->sequence);
    ipv4_write_u32(tcp + TCP_ACKNOWLEDGEMENT_OFFSET, segment->acknowledgement);
    tcp[TCP_DATA_OFFSET_OFFSET] = (uint8_t) ((header_len / 4) << 4);
    tcp[TCP_FLAGS_OFFSET] = segment->flags;
    ipv4_write_u16(tcp + TCP_WINDOW_OFFSET, segment->window);
    ipv4_write_u16(tcp + TCP_CHECKSUM_OFFSET, 0);
    ipv4_write_u16(tcp + TCP_URGENT_OFFSET, 0);

    if (segment->mss_option) {
        write_mss_option(tcp + TCP_HEADER_BYTES);
    }
}

/* False if the segment did not leave: link refused it, or the next hop is
 * not yet resolved. TCP treats that as a loss. */
static bool transmit(const tcp_outgoing_t *segment) {
    uint8_t *tcp = ipv4_output_payload();
    uint16_t len = (uint16_t) (header_length(segment->mss_option) + segment->data_len);

    write_header(tcp, segment);
    ipv4_write_u16(tcp + TCP_CHECKSUM_OFFSET,
                   ipv4_transport_checksum(ipv4_stack.address, segment->destination, IPV4_PROTOCOL_TCP, tcp, len));

    if (!ipv4_output_send(segment->destination, IPV4_PROTOCOL_TCP, len)) {
        return false;
    }

    ipv4_stack.counters.tcp_sent++;
    return true;
}

/* An acknowledgement the link had no room for is still owed, and goes when
 * it has. One lost to an unresolved next hop is not: the peer's
 * retransmission asks for it again. */
static void note_not_sent(ipv4_tcp_connection_t *connection, bool bare_acknowledgement) {
    if (!ipv4_stack.link_refused) {
        connection->ack_pending = false;
        return;
    }

    connection->awaiting_link = true;
    connection->ack_pending = connection->ack_pending || bare_acknowledgement;
}

static bool transmit_for(ipv4_tcp_connection_t *connection, uint32_t sequence, uint8_t flags, uint16_t data_len) {
    tcp_outgoing_t segment = {
        .destination = connection->remote_address,
        .source_port = connection->local_port,
        .destination_port = connection->remote_port,
        .sequence = sequence,
        .acknowledgement = (flags & TCP_FLAG_ACK) != 0 ? connection->rcv_nxt : 0,
        .flags = flags,
        .window = tcp_receive_window(connection),
        .mss_option = (flags & TCP_FLAG_SYN) != 0,
        .data_len = data_len,
    };

    ipv4_stack.link_refused = false;
    connection->window_offered = segment.window;

    if (transmit(&segment)) {
        connection->ack_pending = connection->ack_pending && (flags & TCP_FLAG_ACK) == 0;
        return true;
    }

    note_not_sent(connection, flags == TCP_FLAG_ACK && data_len == 0);

    return false;
}

/* ------------------------------------------------------------------------- */
/* Segments without data                                                     */
/* ------------------------------------------------------------------------- */

void tcp_send_syn(ipv4_tcp_connection_t *connection) {
    uint8_t flags = connection->state == TCP_SYN_RECEIVED ? (TCP_FLAG_SYN | TCP_FLAG_ACK) : TCP_FLAG_SYN;

    (void) transmit_for(connection, connection->iss, flags, 0);
}

/* At snd_max, not snd_nxt: during a go-back retransmission snd_nxt is
 * behind what the peer has seen, and the peer would discard the segment as
 * out of its window, acknowledgement and all */
void tcp_send_ack(ipv4_tcp_connection_t *connection) {
    (void) transmit_for(connection, connection->snd_max, TCP_FLAG_ACK, 0);
}

void tcp_send_reset(ipv4_tcp_connection_t *connection) {
    ipv4_stack.counters.tcp_resets_sent++;
    (void) transmit_for(connection, connection->snd_max, TCP_FLAG_RST | TCP_FLAG_ACK, 0);
}

/* RFC 9293 section 3.10.7.1: made to be acceptable to whoever sent the
 * segment, from the segment alone */
void tcp_send_reset_for(const tcp_segment_t *segment) {
    uint32_t occupied = segment->len + ((segment->flags & TCP_FLAG_SYN) != 0 ? 1u : 0u)
                        + ((segment->flags & TCP_FLAG_FIN) != 0 ? 1u : 0u);
    bool acknowledged = (segment->flags & TCP_FLAG_ACK) != 0;
    tcp_outgoing_t reset = {
        .destination = segment->source,
        .source_port = segment->destination_port,
        .destination_port = segment->source_port,
        .sequence = acknowledged ? segment->acknowledgement : 0,
        .acknowledgement = acknowledged ? 0 : segment->sequence + occupied,
        .flags = acknowledged ? TCP_FLAG_RST : (TCP_FLAG_RST | TCP_FLAG_ACK),
    };

    ipv4_stack.counters.tcp_resets_sent++;
    (void) transmit(&reset);
}

/* ------------------------------------------------------------------------- */
/* Segments with data                                                        */
/* ------------------------------------------------------------------------- */

static uint32_t minimum(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

/* len bytes of the queue, starting offset bytes after its oldest */
static void copy_queued(const ipv4_tcp_connection_t *connection, uint16_t offset, uint8_t *to, uint16_t len) {
    uint16_t start = (uint16_t) ((connection->send_head + offset) % PICO_IPV4_TCP_SEND_BUFFER);
    uint16_t first = (uint16_t) minimum(len, (uint32_t) PICO_IPV4_TCP_SEND_BUFFER - start);

    memcpy(to, connection->send_buffer + start, first);
    memcpy(to + first, connection->send_buffer, (size_t) (len - first));
}

/* What is to go next, worked out from the queue and the two windows */
typedef struct {
    uint32_t unsent;                    /* queued data not yet sent */
    uint32_t in_flight;                 /* sent and not acknowledged */
    uint16_t len;                       /* data in this segment */
    bool fin;                           /* this segment ends the data */
} tcp_plan_t;

/* A closed window is probed with one byte (RFC 9293 section 3.8.6.1). The
 * retransmission timer then repeats it for as long as the peer answers. */
static uint16_t plan_length(const ipv4_tcp_connection_t *connection, const tcp_plan_t *plan) {
    uint32_t window = minimum(connection->snd_wnd, connection->cwnd);
    uint32_t usable = window > plan->in_flight ? window - plan->in_flight : 0;
    uint32_t len = minimum(minimum(plan->unsent, usable), connection->send_mss);

    if (len == 0 && plan->unsent > 0 && connection->snd_wnd == 0 && plan->in_flight == 0) {
        len = 1;
    }

    return (uint16_t) len;
}

/* False when everything queued, and the FIN if there is one, has been sent */
static bool make_plan(const ipv4_tcp_connection_t *connection, tcp_plan_t *plan) {
    uint32_t data_end = connection->snd_una + connection->send_len;

    if (connection->fin_acknowledged || SEQ_GT(connection->snd_nxt, data_end)) {
        return false;
    }

    plan->unsent = data_end - connection->snd_nxt;
    plan->in_flight = connection->snd_nxt - connection->snd_una;
    plan->len = plan_length(connection, plan);
    plan->fin = connection->fin_queued && plan->len == plan->unsent;

    return plan->len > 0 || plan->fin;
}

static bool is_retransmission(const ipv4_tcp_connection_t *connection) {
    return SEQ_LT(connection->snd_nxt, connection->snd_max);
}

/* The Nagle algorithm (RFC 9293 section 3.7.4): a short segment waits for
 * the acknowledgement of what is in flight, unless it is a retransmission,
 * carries the FIN, or fills half the largest window the peer has offered
 * (the sender's side of silly window avoidance, section 3.8.6.2.1) */
static bool is_worth_sending(const ipv4_tcp_connection_t *connection, const tcp_plan_t *plan) {
    if (plan->fin || plan->len == connection->send_mss || plan->in_flight == 0 || is_retransmission(connection)) {
        return true;
    }

    if (connection->no_delay && plan->len == plan->unsent) {
        return true;
    }

    return connection->max_window != 0 && plan->len >= connection->max_window / 2;
}

/* One segment is timed at a time, and never a retransmitted one (Karn's
 * algorithm, RFC 6298 section 3) */
static void start_timing(ipv4_tcp_connection_t *connection) {
    connection->rtt_timing = true;
    connection->rtt_sequence = connection->snd_nxt;
    connection->rtt_started_ms = ipv4_now_ms();
}

static void advance_past(ipv4_tcp_connection_t *connection, const tcp_plan_t *plan) {
    connection->snd_nxt += plan->len + (plan->fin ? 1u : 0u);

    if (SEQ_GT(connection->snd_nxt, connection->snd_max)) {
        connection->snd_max = connection->snd_nxt;
    }

    if (connection->timer_kind == TCP_TIMER_OFF) {
        tcp_timer_start(connection, TCP_TIMER_RETRANSMIT, connection->rto_ms);
    }
}

static uint8_t data_flags(const tcp_plan_t *plan) {
    uint8_t flags = TCP_FLAG_ACK;

    if (plan->len > 0 && plan->len == plan->unsent) {
        flags |= TCP_FLAG_PSH;          /* the last of what is queued */
    }

    return plan->fin ? (uint8_t) (flags | TCP_FLAG_FIN) : flags;
}

/* A segment the link had no room for stays unsent, for tcp_link_has_room().
 * The timer runs meanwhile, for a driver that does not report room. */
static void hold_for_link(ipv4_tcp_connection_t *connection) {
    if (connection->timer_kind == TCP_TIMER_OFF) {
        tcp_timer_start(connection, TCP_TIMER_RETRANSMIT, connection->rto_ms);
        connection->timer_is_for_link = true;
    }
}

/* False when there is nothing more to send now. A segment that did not
 * leave for want of its next hop's address counts as sent and lost: the
 * timer recovers it. */
static bool send_next_segment(ipv4_tcp_connection_t *connection) {
    tcp_plan_t plan;
    bool repeated = is_retransmission(connection);
    bool sent;

    if (!make_plan(connection, &plan) || !is_worth_sending(connection, &plan)) {
        return false;
    }

    copy_queued(connection, (uint16_t) plan.in_flight, segment_data(false), plan.len);
    sent = transmit_for(connection, connection->snd_nxt, data_flags(&plan), plan.len);

    if (!sent && ipv4_stack.link_refused) {
        hold_for_link(connection);
        return false;
    }

    if (repeated) {
        ipv4_stack.counters.tcp_retransmitted++;
    } else if (sent && !connection->rtt_timing) {
        start_timing(connection);
    }

    advance_past(connection, &plan);

    return sent;
}

static bool can_send_data(tcp_state_t state) {
    return state == TCP_ESTABLISHED || state == TCP_CLOSE_WAIT || state == TCP_FIN_WAIT_1 || state == TCP_CLOSING
           || state == TCP_LAST_ACK;
}

void tcp_output(ipv4_tcp_connection_t *connection) {
    if (!can_send_data(connection->state)) {
        return;
    }

    while (send_next_segment(connection)) {
    }
}

static bool is_opening(const ipv4_tcp_connection_t *connection) {
    return connection->state == TCP_SYN_SENT || connection->state == TCP_SYN_RECEIVED;
}

static bool nothing_in_flight(const ipv4_tcp_connection_t *connection) {
    return connection->snd_una == connection->snd_max;
}

/* The timer hold_for_link() started measured the wait for room, not for
 * an acknowledgement: it starts again with the first segment sent */
void tcp_link_has_room(ipv4_tcp_connection_t *connection) {
    bool timer_is_for_link = connection->timer_is_for_link;

    connection->awaiting_link = false;
    connection->timer_is_for_link = false;

    /* The timer that would repeat the SYN is left as it is */
    if (is_opening(connection)) {
        tcp_send_syn(connection);
        return;
    }

    if (timer_is_for_link && nothing_in_flight(connection) && connection->timer_kind == TCP_TIMER_RETRANSMIT) {
        tcp_timer_stop(connection);
    }

    tcp_output(connection);

    if (connection->ack_pending) {
        tcp_send_ack(connection);
    }
}

void tcp_retransmit_oldest(ipv4_tcp_connection_t *connection) {
    uint32_t resume_at = connection->snd_nxt;

    connection->rtt_timing = false;
    connection->snd_nxt = connection->snd_una;
    (void) send_next_segment(connection);

    if (SEQ_GT(resume_at, connection->snd_nxt)) {
        connection->snd_nxt = resume_at;
    }
}

/* ------------------------------------------------------------------------- */
/* Round-trip time (RFC 6298 section 2)                                      */
/* ------------------------------------------------------------------------- */

static uint32_t clamp_timeout(uint32_t ms) {
    if (ms < PICO_IPV4_TCP_RTO_MIN_MS) {
        return PICO_IPV4_TCP_RTO_MIN_MS;
    }

    return ms > PICO_IPV4_TCP_RTO_MAX_MS ? PICO_IPV4_TCP_RTO_MAX_MS : ms;
}

static void smooth(ipv4_tcp_connection_t *connection, uint32_t sample_ms) {
    uint32_t srtt = connection->srtt_ms;
    uint32_t difference = srtt > sample_ms ? srtt - sample_ms : sample_ms - srtt;

    connection->rttvar_ms = (3 * connection->rttvar_ms + difference) / 4;
    connection->srtt_ms = (7 * srtt + sample_ms) / 8;
}

/* The timeout from the measurements, without any backing off */
static uint32_t measured_timeout(const ipv4_tcp_connection_t *connection) {
    uint32_t variance_term = 4 * connection->rttvar_ms;

    if (!connection->rtt_measured) {
        return PICO_IPV4_TCP_RTO_MIN_MS;
    }

    return clamp_timeout(connection->srtt_ms
                         + (variance_term > RTO_GRANULARITY_MS ? variance_term : RTO_GRANULARITY_MS));
}

void tcp_round_trip_sample(ipv4_tcp_connection_t *connection) {
    uint32_t sample_ms = ipv4_now_ms() - connection->rtt_started_ms;

    if (connection->rtt_measured) {
        smooth(connection, sample_ms);
    } else {
        connection->srtt_ms = sample_ms;
        connection->rttvar_ms = sample_ms / 2;
        connection->rtt_measured = true;
    }

    connection->rto_ms = measured_timeout(connection);
    connection->rtt_timing = false;
}

/* ------------------------------------------------------------------------- */
/* Timer                                                                     */
/* ------------------------------------------------------------------------- */

void tcp_timer_stop(ipv4_tcp_connection_t *connection) {
    if (connection->timer_kind != TCP_TIMER_OFF) {
        async_context_remove_at_time_worker(ipv4_stack.context, &connection->timer);
        connection->timer_kind = TCP_TIMER_OFF;
    }
}

void tcp_timer_start(ipv4_tcp_connection_t *connection, tcp_timer_t kind, uint32_t ms) {
    tcp_timer_stop(connection);
    connection->timer_kind = kind;
    async_context_add_at_time_worker_in_ms(ipv4_stack.context, &connection->timer, ms);
}

void tcp_window_reopened(ipv4_tcp_connection_t *connection) {
    if (connection->snd_una == connection->snd_max) {
        return;
    }

    tcp_timer_stop(connection);
    connection->rto_ms = measured_timeout(connection);
    connection->retransmits = 0;
    connection->rtt_timing = false;
    connection->snd_nxt = connection->snd_una;
}

void tcp_reduce_threshold(ipv4_tcp_connection_t *connection) {
    uint32_t half_flight = (connection->snd_max - connection->snd_una) / 2;
    uint32_t floor = 2u * connection->send_mss;

    connection->ssthresh = half_flight > floor ? half_flight : floor;
}

static uint8_t retransmit_limit(const ipv4_tcp_connection_t *connection) {
    return connection->state == TCP_SYN_RECEIVED ? PICO_IPV4_TCP_MAX_SYN_ACK_RETRANSMITS
                                                 : PICO_IPV4_TCP_MAX_RETRANSMITS;
}

/* RFC 5681 section 3.1: back to one segment, and from the oldest
 * unacknowledged byte */
static void go_back(ipv4_tcp_connection_t *connection) {
    /* A probe of a closed window that went unanswered is not a segment
     * lost to congestion: the window the peer reopens is used in full */
    if (connection->snd_wnd != 0) {
        tcp_reduce_threshold(connection);
        connection->cwnd = connection->send_mss;
    }

    connection->duplicate_acks = 0;
    connection->snd_nxt = connection->snd_una;

    tcp_output(connection);
}

/* RFC 6298 section 5: retransmit the oldest segment, double the timeout,
 * start the timer again */
static void on_retransmit_timeout(ipv4_tcp_connection_t *connection) {
    if (connection->retransmits >= retransmit_limit(connection)) {
        tcp_end(connection, IPV4_TCP_TIMED_OUT);
        return;
    }

    connection->retransmits++;
    connection->rto_ms = clamp_timeout(connection->rto_ms * 2);
    connection->rtt_timing = false;

    if (is_opening(connection)) {
        ipv4_stack.counters.tcp_retransmitted++;
        tcp_send_syn(connection);
    } else {
        go_back(connection);
    }

    if (connection->timer_kind == TCP_TIMER_OFF) {
        tcp_timer_start(connection, TCP_TIMER_RETRANSMIT, connection->rto_ms);
    }
}

/* At-time workers are one-shot and already out of the context's list */
static void timer_worker(async_context_t *context, async_at_time_worker_t *worker) {
    ipv4_tcp_connection_t *connection = worker->user_data;
    tcp_timer_t kind = connection->timer_kind;

    (void) context;

    connection->timer_kind = TCP_TIMER_OFF;

    if (kind == TCP_TIMER_RETRANSMIT) {
        on_retransmit_timeout(connection);
    } else if (kind == TCP_TIMER_FIN_WAIT) {
        tcp_end(connection, IPV4_TCP_TIMED_OUT);
    } else if (kind == TCP_TIMER_TIME_WAIT) {
        tcp_release(connection);
    }
}

void tcp_timer_init(ipv4_tcp_connection_t *connection) {
    connection->timer.do_work = timer_worker;
    connection->timer.user_data = connection;
    connection->timer_kind = TCP_TIMER_OFF;
}
