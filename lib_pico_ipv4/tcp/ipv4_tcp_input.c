/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * TCP input: a segment has arrived (RFC 9293 section 3.10.7), with the
 * reset and SYN checks of RFC 5961.
 *
 * Only the next segment in sequence is taken. One that arrives ahead of a
 * gap is dropped and acknowledged, and the peer sends it again.
 *
 * The application's callbacks run from here and may close or abort the
 * connection. tcp_release() clears tcp_connection_in_input, and each
 * callback is followed by a check of it.
 */

#include "ipv4_tcp_internal.h"
#include "ipv4_platform.h"

#define TCP_SOURCE_PORT_OFFSET          0
#define TCP_DESTINATION_PORT_OFFSET     2
#define TCP_SEQUENCE_OFFSET             4
#define TCP_ACKNOWLEDGEMENT_OFFSET      8
#define TCP_DATA_OFFSET_OFFSET          12
#define TCP_FLAGS_OFFSET                13
#define TCP_WINDOW_OFFSET               14

#define TCP_OPTION_END                  0
#define TCP_OPTION_NO_OPERATION         1
#define TCP_OPTION_MSS                  2

/* Fast retransmit (RFC 5681 section 3.2) */
#define DUPLICATE_ACK_THRESHOLD         3

#define CWND_LIMIT                      (1u << 20)

/* ICMP destination unreachable, code 4: fragmentation needed and DF set */
#define ICMP_FRAGMENTATION_NEEDED       4

/* For a router that does not say what would have fitted (RFC 1191
 * section 5), and the least this end will come down to */
#define PATH_MTU_UNSTATED               576
#define PATH_MSS_FLOOR                  512

#define QUOTED_SOURCE_PORT_OFFSET       0
#define QUOTED_DESTINATION_PORT_OFFSET  2
#define QUOTED_SEQUENCE_OFFSET          4

static bool has(const tcp_segment_t *segment, uint8_t flag) {
    return (segment->flags & flag) != 0;
}

static bool is_gone(const ipv4_tcp_connection_t *connection) {
    return tcp_connection_in_input != connection;
}

/* ------------------------------------------------------------------------- */
/* Parsing                                                                   */
/* ------------------------------------------------------------------------- */

/* 0 if the options hold none, or are malformed */
static uint16_t find_mss_option(const uint8_t *options, uint16_t len) {
    uint16_t at = 0;

    while (at < len && options[at] != TCP_OPTION_END) {
        uint8_t option_len;

        if (options[at] == TCP_OPTION_NO_OPERATION) {
            at++;
            continue;
        }

        if (at + 1 >= len || options[at + 1] < 2 || at + options[at + 1] > len) {
            return 0;
        }

        option_len = options[at + 1];

        if (options[at] == TCP_OPTION_MSS && option_len == TCP_MSS_OPTION_BYTES) {
            return ipv4_read_u16(options + at + 2);
        }

        at = (uint16_t) (at + option_len);
    }

    return 0;
}

/* False, with the reason counted, for a segment that goes no further */
static bool parse(const ipv4_packet_t *packet, tcp_segment_t *segment) {
    const uint8_t *tcp = packet->payload;
    uint16_t header_len;

    if (packet->payload_len < TCP_HEADER_BYTES) {
        ipv4_stack.counters.rx_malformed++;
        return false;
    }

    header_len = (uint16_t) ((tcp[TCP_DATA_OFFSET_OFFSET] >> 4) * 4);

    if (header_len < TCP_HEADER_BYTES || header_len > packet->payload_len) {
        ipv4_stack.counters.rx_malformed++;
        return false;
    }

    if (ipv4_transport_checksum(packet->source, packet->destination, IPV4_PROTOCOL_TCP, tcp, packet->payload_len)
        != 0) {
        ipv4_stack.counters.rx_bad_checksum++;
        return false;
    }

    *segment = (tcp_segment_t) {
        .source = packet->source,
        .source_port = ipv4_read_u16(tcp + TCP_SOURCE_PORT_OFFSET),
        .destination_port = ipv4_read_u16(tcp + TCP_DESTINATION_PORT_OFFSET),
        .sequence = ipv4_read_u32(tcp + TCP_SEQUENCE_OFFSET),
        .acknowledgement = ipv4_read_u32(tcp + TCP_ACKNOWLEDGEMENT_OFFSET),
        .flags = tcp[TCP_FLAGS_OFFSET],
        .window = ipv4_read_u16(tcp + TCP_WINDOW_OFFSET),
        .mss = find_mss_option(tcp + TCP_HEADER_BYTES, (uint16_t) (header_len - TCP_HEADER_BYTES)),
        .data = tcp + header_len,
        .len = (uint16_t) (packet->payload_len - header_len),
    };

    return true;
}

/* ------------------------------------------------------------------------- */
/* Answers to segments that are not acceptable                               */
/* ------------------------------------------------------------------------- */

#define CHALLENGE_PERIOD_MS             1000

/* Acknowledge a segment that cannot be used: out of the window, or a reset
 * or SYN not believed. The real peer answers by putting things right. No
 * more than PICO_IPV4_TCP_CHALLENGE_LIMIT a second, or forged segments
 * would each draw a reply (RFC 5961 section 7). */
static void challenge(ipv4_tcp_connection_t *connection) {
    uint32_t now = ipv4_now_ms();

    if (now - connection->challenges_since_ms >= CHALLENGE_PERIOD_MS) {
        connection->challenges_since_ms = now;
        connection->challenges = 0;
    }

    if (connection->challenges >= PICO_IPV4_TCP_CHALLENGE_LIMIT) {
        ipv4_stack.counters.tcp_replies_suppressed++;
        return;
    }

    connection->challenges++;
    connection->ack_pending = true;
}

/* A token bucket for resets to segments of no connection, as the one for
 * ICMP errors */
static struct {
    uint8_t tokens;
    uint32_t refilled_ms;
} reset_budget = { .tokens = PICO_IPV4_TCP_RESET_BURST };

static void refill_reset_budget(void) {
    uint32_t earned = (ipv4_now_ms() - reset_budget.refilled_ms) / PICO_IPV4_TCP_RESET_INTERVAL_MS;

    if (earned == 0) {
        return;
    }

    if (earned >= (uint32_t) (PICO_IPV4_TCP_RESET_BURST - reset_budget.tokens)) {
        reset_budget.tokens = PICO_IPV4_TCP_RESET_BURST;
        reset_budget.refilled_ms = ipv4_now_ms();
    } else {
        reset_budget.tokens = (uint8_t) (reset_budget.tokens + earned);
        reset_budget.refilled_ms += earned * PICO_IPV4_TCP_RESET_INTERVAL_MS;
    }
}

static void refuse(const tcp_segment_t *segment) {
    refill_reset_budget();

    if (reset_budget.tokens == 0) {
        ipv4_stack.counters.tcp_replies_suppressed++;
        return;
    }

    reset_budget.tokens--;
    tcp_send_reset_for(segment);
}

/* ------------------------------------------------------------------------- */
/* No connection                                                             */
/* ------------------------------------------------------------------------- */

/* A SYN for a listening port with no connection free is dropped, not
 * refused: the peer repeats it, by when one may be */
static void no_connection_input(const tcp_segment_t *segment) {
    bool opening = has(segment, TCP_FLAG_SYN) && !has(segment, TCP_FLAG_ACK);

    if (has(segment, TCP_FLAG_RST)) {
        return;
    }

    if (opening && tcp_is_listening(segment->destination_port)) {
        (void) tcp_accept(segment);
        return;
    }

    refuse(segment);
}

/* ------------------------------------------------------------------------- */
/* The peer's window and segment size                                        */
/* ------------------------------------------------------------------------- */

static void take_window(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    connection->snd_wnd = segment->window;
    connection->snd_wl1 = segment->sequence;
    connection->snd_wl2 = segment->acknowledgement;

    if (connection->snd_wnd > connection->max_window) {
        connection->max_window = connection->snd_wnd;
    }
}

/* Only from a segment no older than the last one a window was taken from */
static void update_window(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    bool newer = SEQ_LT(connection->snd_wl1, segment->sequence)
                 || (connection->snd_wl1 == segment->sequence
                     && SEQ_LEQ(connection->snd_wl2, segment->acknowledgement));

    bool was_closed = connection->snd_wnd == 0;

    if (!newer) {
        return;
    }

    take_window(connection, segment);

    if (was_closed && connection->snd_wnd != 0) {
        tcp_window_reopened(connection);
    }
}

uint16_t tcp_send_mss_for(uint16_t peer_mss) {
    if (peer_mss == 0) {
        return TCP_DEFAULT_MSS;
    }

    if (peer_mss < TCP_PEER_MSS_FLOOR) {
        return TCP_PEER_MSS_FLOOR;
    }

    return peer_mss < TCP_LOCAL_MSS ? peer_mss : TCP_LOCAL_MSS;
}

/* ------------------------------------------------------------------------- */
/* SYN-SENT                                                                  */
/* ------------------------------------------------------------------------- */

static bool acknowledges_our_syn(const ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    return SEQ_GT(segment->acknowledgement, connection->iss)
           && SEQ_LEQ(segment->acknowledgement, connection->snd_max);
}

static void complete_active_open(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    connection->snd_una = segment->acknowledgement;
    connection->ack_pending = true;
    tcp_timer_stop(connection);
    tcp_established(connection);
}

/* Both ends opened at once: answer the SYN, and wait for ours to be
 * acknowledged */
static void simultaneous_open(ipv4_tcp_connection_t *connection) {
    connection->state = TCP_SYN_RECEIVED;
    tcp_send_syn(connection);
}

/* Data on the SYN is not taken; the peer sends it again */
static void syn_sent_input(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    bool acknowledged = has(segment, TCP_FLAG_ACK);

    if (acknowledged && !acknowledges_our_syn(connection, segment)) {
        if (!has(segment, TCP_FLAG_RST)) {
            refuse(segment);
        }

        return;
    }

    if (has(segment, TCP_FLAG_RST)) {
        if (acknowledged) {
            tcp_end(connection, IPV4_TCP_REFUSED);
        }

        return;
    }

    if (!has(segment, TCP_FLAG_SYN)) {
        return;
    }

    connection->rcv_nxt = segment->sequence + 1;
    connection->send_mss = tcp_send_mss_for(segment->mss);
    take_window(connection, segment);

    if (acknowledged) {
        complete_active_open(connection, segment);
    } else {
        simultaneous_open(connection);
    }
}

/* ------------------------------------------------------------------------- */
/* Sequence check                                                            */
/* ------------------------------------------------------------------------- */

static bool is_in_window(const ipv4_tcp_connection_t *connection, uint32_t sequence) {
    return SEQ_GEQ(sequence, connection->rcv_nxt)
           && SEQ_LT(sequence, connection->rcv_nxt + tcp_receive_window(connection));
}

static uint32_t sequence_space(const tcp_segment_t *segment) {
    return segment->len + (has(segment, TCP_FLAG_SYN) ? 1u : 0u) + (has(segment, TCP_FLAG_FIN) ? 1u : 0u);
}

/* With the window closed nothing is taken, but the acknowledgement and a
 * reset still count (RFC 9293 section 3.10.7.4). The window closed on
 * data the peer had already sent, so its segments are numbered anywhere in
 * a window it was once given, not only at the expected place. One that
 * carries data is a window probe or a retransmission, and is answered. */
static bool accept_at_closed_window(ipv4_tcp_connection_t *connection, tcp_segment_t *segment) {
    if (SEQ_LT(segment->sequence, connection->rcv_nxt)
        || SEQ_GEQ(segment->sequence, connection->rcv_nxt + tcp_largest_receive_window(connection))) {
        return false;
    }

    if (sequence_space(segment) > 0) {
        connection->ack_pending = true;
        segment->len = 0;
        segment->flags &= (uint8_t) ~TCP_FLAG_FIN;
    }

    return true;
}

static bool is_acceptable(ipv4_tcp_connection_t *connection, tcp_segment_t *segment) {
    uint32_t space = sequence_space(segment);

    if (tcp_receive_window(connection) == 0) {
        return accept_at_closed_window(connection, segment);
    }

    if (space == 0) {
        return is_in_window(connection, segment->sequence);
    }

    return is_in_window(connection, segment->sequence) || is_in_window(connection, segment->sequence + space - 1);
}

/* Leave only what starts at rcv_nxt. Data before it has been taken
 * already; a segment beyond it is ahead of a gap, and is acknowledged so
 * that the peer learns where the gap is. */
static void trim_to_expected(ipv4_tcp_connection_t *connection, tcp_segment_t *segment) {
    uint32_t expected = connection->rcv_nxt;

    if (SEQ_GT(segment->sequence, expected)) {
        if (sequence_space(segment) > 0) {
            ipv4_stack.counters.tcp_out_of_order++;
            connection->ack_pending = true;
        }

        segment->len = 0;
        segment->flags &= (uint8_t) ~TCP_FLAG_FIN;
    } else if (SEQ_LT(segment->sequence, expected)) {
        uint32_t already_taken = expected - segment->sequence;
        uint16_t skip = already_taken < segment->len ? (uint16_t) already_taken : segment->len;

        segment->data += skip;
        segment->len = (uint16_t) (segment->len - skip);
    }
}

/* ------------------------------------------------------------------------- */
/* Reset                                                                     */
/* ------------------------------------------------------------------------- */

/* RFC 5961 section 3: only a reset at exactly the expected sequence number
 * is believed. One elsewhere in the window is answered with an
 * acknowledgement, which a peer that really did reset will answer with a
 * reset that is exact. */
static void reset_input(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    if (segment->sequence != connection->rcv_nxt) {
        challenge(connection);
        return;
    }

    tcp_end(connection, connection->state == TCP_SYN_RECEIVED ? IPV4_TCP_REFUSED : IPV4_TCP_RESET);
}

/* ------------------------------------------------------------------------- */
/* Acknowledgement                                                           */
/* ------------------------------------------------------------------------- */

static void on_fin_acknowledged(ipv4_tcp_connection_t *connection) {
    switch (connection->state) {
        case TCP_FIN_WAIT_1:
            connection->state = TCP_FIN_WAIT_2;
            tcp_timer_start(connection, TCP_TIMER_FIN_WAIT, PICO_IPV4_TCP_FIN_WAIT_MS);
            break;

        case TCP_CLOSING:
            tcp_enter_time_wait(connection);
            break;

        case TCP_LAST_ACK:
            tcp_end(connection, IPV4_TCP_CLOSED);
            break;

        default:
            break;
    }
}

/* RFC 5681 section 3.1: by a segment for each acknowledgement in slow
 * start, by about a segment for each round trip after it */
static void grow_congestion_window(ipv4_tcp_connection_t *connection, uint32_t acknowledged) {
    uint32_t mss = connection->send_mss;
    uint32_t increase;

    if (connection->cwnd < connection->ssthresh) {
        increase = acknowledged < mss ? acknowledged : mss;
    } else {
        increase = mss * mss / connection->cwnd;
    }

    connection->cwnd += increase > 0 ? increase : 1;

    if (connection->cwnd > CWND_LIMIT) {
        connection->cwnd = CWND_LIMIT;
    }
}

/* How many of the acknowledged sequence numbers were data: all, or all but
 * the FIN */
static uint16_t release_acknowledged(ipv4_tcp_connection_t *connection, uint32_t acknowledgement) {
    uint32_t data_end = connection->snd_una + connection->send_len;
    uint32_t count = acknowledgement - connection->snd_una;

    if (connection->fin_queued && SEQ_GT(acknowledgement, data_end)) {
        connection->fin_acknowledged = true;
        count--;
    }

    connection->send_head = (uint16_t) ((connection->send_head + count) % PICO_IPV4_TCP_SEND_BUFFER);
    connection->send_len = (uint16_t) (connection->send_len - count);
    connection->snd_una = acknowledgement;

    if (SEQ_LT(connection->snd_nxt, acknowledgement)) {
        connection->snd_nxt = acknowledgement;
    }

    return (uint16_t) count;
}

static void restart_retransmit_timer(ipv4_tcp_connection_t *connection) {
    if (connection->snd_una == connection->snd_max) {
        tcp_timer_stop(connection);
    } else {
        tcp_timer_start(connection, TCP_TIMER_RETRANSMIT, connection->rto_ms);
    }
}

static bool can_queue_data(const ipv4_tcp_connection_t *connection) {
    return connection->state == TCP_ESTABLISHED || connection->state == TCP_CLOSE_WAIT;
}

static void on_new_acknowledgement(ipv4_tcp_connection_t *connection, uint32_t acknowledgement) {
    uint32_t acknowledged = acknowledgement - connection->snd_una;
    uint16_t data_released;

    if (connection->rtt_timing && SEQ_GT(acknowledgement, connection->rtt_sequence)) {
        tcp_round_trip_sample(connection);
    }

    data_released = release_acknowledged(connection, acknowledgement);
    connection->retransmits = 0;
    connection->duplicate_acks = 0;
    grow_congestion_window(connection, acknowledged);
    restart_retransmit_timer(connection);

    if (data_released > 0 && can_queue_data(connection)) {
        tcp_notify_sent(connection);
    }

    if (!is_gone(connection) && connection->fin_acknowledged) {
        on_fin_acknowledged(connection);
    }
}

/* RFC 5681 section 2: an acknowledgement that says nothing new while data
 * is outstanding. The peer is receiving segments beyond a gap. */
static bool is_duplicate_acknowledgement(const ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    return segment->bare && segment->acknowledgement == connection->snd_una
           && connection->snd_una != connection->snd_max && segment->window == connection->snd_wnd;
}

/* The third retransmits the missing segment without waiting for the timer.
 * The window is set straight to the new threshold; it is not inflated
 * during recovery as RFC 5681 section 3.2 allows. */
static void on_duplicate_acknowledgement(ipv4_tcp_connection_t *connection) {
    if (connection->duplicate_acks < UINT8_MAX) {
        connection->duplicate_acks++;
    }

    if (connection->duplicate_acks != DUPLICATE_ACK_THRESHOLD) {
        return;
    }

    tcp_reduce_threshold(connection);
    connection->cwnd = connection->ssthresh;
    tcp_retransmit_oldest(connection);
}

/* SYN-RECEIVED: this must acknowledge our SYN. False if it does not. */
static bool complete_passive_open(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    if (SEQ_LEQ(segment->acknowledgement, connection->snd_una)
        || SEQ_GT(segment->acknowledgement, connection->snd_max)) {
        refuse(segment);
        return false;
    }

    connection->snd_una = segment->acknowledgement;
    tcp_timer_stop(connection);
    take_window(connection, segment);
    tcp_established(connection);

    return !is_gone(connection);
}

/* False if the segment goes no further, or the connection has ended */
static bool acknowledgement_input(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    if (connection->state == TCP_SYN_RECEIVED) {
        return complete_passive_open(connection, segment);
    }

    /* Of something not yet sent, or of something older than the peer
     * could still be acknowledging (RFC 5961 section 5): challenged, and
     * nothing in the segment is used */
    if (SEQ_GT(segment->acknowledgement, connection->snd_max)
        || SEQ_LT(segment->acknowledgement, connection->snd_una - connection->max_window)) {
        challenge(connection);
        return false;
    }

    if (SEQ_GT(segment->acknowledgement, connection->snd_una)) {
        on_new_acknowledgement(connection, segment->acknowledgement);
    } else if (is_duplicate_acknowledgement(connection, segment)) {
        on_duplicate_acknowledgement(connection);
    }

    if (is_gone(connection)) {
        return false;
    }

    update_window(connection, segment);
    return true;
}

/* ------------------------------------------------------------------------- */
/* Data and FIN                                                              */
/* ------------------------------------------------------------------------- */

/* An application that says how much it can hold is offered no more than
 * the window allows. The rest is a peer ignoring the window, or probing a
 * small one; it is acknowledged, and sent again when there is room. */
static void trim_to_window(ipv4_tcp_connection_t *connection, tcp_segment_t *segment) {
    uint16_t window = tcp_receive_window(connection);

    if (!connection->receive_limited || connection->receive_paused || segment->len <= window) {
        return;
    }

    segment->len = window;
    segment->flags &= (uint8_t) ~TCP_FLAG_FIN;
    connection->ack_pending = true;
}

/* What the application leaves is not acknowledged, and the window closes
 * until it asks for more */
static void data_input(ipv4_tcp_connection_t *connection, tcp_segment_t *segment) {
    uint16_t taken;

    if (!tcp_can_receive_data(connection->state)) {
        return;
    }

    trim_to_window(connection, segment);

    if (segment->len == 0) {
        return;
    }

    connection->resumed_while_offered = false;
    connection->space_set_while_offered = false;
    taken = connection->receive_paused ? 0 : tcp_offer_data(connection, segment->data, segment->len);

    if (is_gone(connection)) {
        return;
    }

    connection->rcv_nxt += taken;
    connection->ack_pending = true;
    tcp_note_data_taken(connection, taken);

    if (taken < segment->len) {
        connection->receive_paused = !connection->resumed_while_offered;
        segment->flags &= (uint8_t) ~TCP_FLAG_FIN;          /* not reached */
    }
}

static void fin_input(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    if (!has(segment, TCP_FLAG_FIN) || !tcp_can_receive_data(connection->state)) {
        return;
    }

    connection->rcv_nxt++;
    connection->ack_pending = true;
    tcp_note_sequence_received(connection, 1);

    switch (connection->state) {
        case TCP_ESTABLISHED:
            connection->state = TCP_CLOSE_WAIT;
            tcp_notify_peer_closed(connection);
            break;

        case TCP_FIN_WAIT_1:
            connection->state = TCP_CLOSING;
            break;

        case TCP_FIN_WAIT_2:
        default:
            tcp_enter_time_wait(connection);
            break;
    }
}

/* ------------------------------------------------------------------------- */
/* A segment for a connection                                                */
/* ------------------------------------------------------------------------- */

static bool window_has_been_closed_too_long(ipv4_tcp_connection_t *connection) {
    if (!connection->window_seen_closed) {
        connection->window_seen_closed = true;
        connection->closed_window_ms = ipv4_now_ms();
    }

    return PICO_IPV4_TCP_PERSIST_LIMIT_MS != 0
           && ipv4_now_ms() - connection->closed_window_ms >= PICO_IPV4_TCP_PERSIST_LIMIT_MS;
}

/* The peer is there: a closed window is probed while that is so, up to
 * PICO_IPV4_TCP_PERSIST_LIMIT_MS. After that the probes count as
 * retransmissions and the connection ends when they run out (RFC 6429). */
static void note_peer_alive(ipv4_tcp_connection_t *connection) {
    if (connection->snd_wnd != 0) {
        connection->window_seen_closed = false;
    } else if (!window_has_been_closed_too_long(connection)) {
        connection->retransmits = 0;
    }
}

/* A half-closed connection is kept while the peer sends data, not for
 * acknowledgements alone */
static void note_data_after_our_close(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    if (connection->state == TCP_FIN_WAIT_2 && segment->len > 0) {
        tcp_timer_start(connection, TCP_TIMER_FIN_WAIT, PICO_IPV4_TCP_FIN_WAIT_MS);
    }
}

/* The peer's FIN again: the acknowledgement of it was lost, and so may the
 * next be. The wait starts over (RFC 9293 section 3.10.7.4). Only the FIN
 * itself does this, not any segment with the flag set. */
static void note_fin_repeated(ipv4_tcp_connection_t *connection, const tcp_segment_t *segment) {
    if (connection->state == TCP_TIME_WAIT && has(segment, TCP_FLAG_FIN)
        && segment->sequence + sequence_space(segment) == connection->rcv_nxt) {
        tcp_timer_start(connection, TCP_TIMER_TIME_WAIT, PICO_IPV4_TCP_TIME_WAIT_MS);
    }
}

static void synchronized_input(ipv4_tcp_connection_t *connection, tcp_segment_t *segment) {
    segment->bare = sequence_space(segment) == 0;

    if (!is_acceptable(connection, segment)) {
        if (!has(segment, TCP_FLAG_RST)) {
            note_fin_repeated(connection, segment);
            challenge(connection);
        }

        return;
    }

    if (has(segment, TCP_FLAG_RST)) {
        reset_input(connection, segment);
        return;
    }

    /* RFC 5961 section 4: a SYN on an open connection is challenged */
    if (has(segment, TCP_FLAG_SYN)) {
        challenge(connection);
        return;
    }

    if (!has(segment, TCP_FLAG_ACK)) {
        return;
    }

    trim_to_expected(connection, segment);

    if (!acknowledgement_input(connection, segment)) {
        return;
    }

    note_peer_alive(connection);
    note_data_after_our_close(connection, segment);

    data_input(connection, segment);

    if (!is_gone(connection)) {
        fin_input(connection, segment);
    }
}

/* Whatever the segment called for goes out now, the acknowledgement riding
 * on data if there is any */
static void finish_input(ipv4_tcp_connection_t *connection) {
    tcp_output(connection);

    if (connection->ack_pending) {
        tcp_send_ack(connection);
    }
}

static void connection_input(ipv4_tcp_connection_t *connection, tcp_segment_t *segment) {
    tcp_connection_in_input = connection;

    if (connection->state == TCP_SYN_SENT) {
        syn_sent_input(connection, segment);
    } else {
        synchronized_input(connection, segment);
    }

    if (!is_gone(connection)) {
        finish_input(connection);
    }

    tcp_connection_in_input = NULL;
}

/* Segments to a broadcast or multicast address are discarded (RFC 9293
 * section 3.9.2.3) */
/* With no address the IP layer takes whatever the link delivers, for
 * DHCP's sake. TCP has no use for that: a connection needs an address of
 * its own to be made to. */
static bool is_to_this_host(const ipv4_packet_t *packet) {
    return ipv4_stack.address != IPV4_ADDRESS_NONE && packet->destination == ipv4_stack.address;
}

void tcp_input(const ipv4_packet_t *packet, void *context) {
    ipv4_tcp_connection_t *connection;
    tcp_segment_t segment;

    (void) context;

    if (packet->broadcast || !is_to_this_host(packet) || !parse(packet, &segment)) {
        return;
    }

    /* Nothing can be sent back to no address or to port 0 */
    if (segment.source == IPV4_ADDRESS_NONE || segment.source_port == 0) {
        return;
    }

    ipv4_stack.counters.tcp_received++;
    connection = tcp_find_connection(segment.source, segment.source_port, segment.destination_port);

    if (connection == NULL) {
        no_connection_input(&segment);
    } else {
        connection_input(connection, &segment);
    }
}

/* ------------------------------------------------------------------------- */
/* Path MTU (RFC 1191)                                                       */
/* ------------------------------------------------------------------------- */

static uint16_t mss_for_path(uint16_t next_hop_mtu) {
    uint16_t mtu = next_hop_mtu != 0 ? next_hop_mtu : PATH_MTU_UNSTATED;
    uint16_t headers = IPV4_HEADER_BYTES + TCP_HEADER_BYTES;

    return mtu > headers + PATH_MSS_FLOOR ? (uint16_t) (mtu - headers) : PATH_MSS_FLOOR;
}

static bool has_data_in_flight(const ipv4_tcp_connection_t *connection) {
    return connection->state >= TCP_ESTABLISHED && connection->state != TCP_TIME_WAIT
           && connection->snd_una != connection->snd_max;
}

/* Everything is sent with don't-fragment set, so a router that cannot pass
 * a segment says so, and the segments are made smaller. Believed only if
 * it quotes a sequence number that is outstanding (RFC 5927 section 4).
 * The other codes are not acted on (RFC 5927 section 4.2: treated as
 * soft errors); the retransmission limit ends a connection that cannot
 * get through. */
void tcp_unreachable(uint8_t code, uint16_t next_hop_mtu, ipv4_address_t destination, const uint8_t *transport,
                     uint16_t transport_len) {
    uint32_t sequence = ipv4_read_u32(transport + QUOTED_SEQUENCE_OFFSET);
    ipv4_tcp_connection_t *connection;
    uint16_t mss;

    (void) transport_len;

    if (code != ICMP_FRAGMENTATION_NEEDED) {
        return;
    }

    connection = tcp_find_connection(destination, ipv4_read_u16(transport + QUOTED_DESTINATION_PORT_OFFSET),
                                     ipv4_read_u16(transport + QUOTED_SOURCE_PORT_OFFSET));

    if (connection == NULL || !has_data_in_flight(connection) || SEQ_LT(sequence, connection->snd_una)
        || SEQ_GEQ(sequence, connection->snd_max)) {
        return;
    }

    mss = mss_for_path(next_hop_mtu);

    if (mss >= connection->send_mss) {
        return;
    }

    connection->send_mss = mss;
    connection->rtt_timing = false;
    connection->snd_nxt = connection->snd_una;
    tcp_output(connection);
}
