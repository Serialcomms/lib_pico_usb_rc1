/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Internal: the TCP connection record and what the module's three source
 * files share.
 *
 *   ipv4_tcp.c         connection table, listening ports, the public API
 *   ipv4_tcp_input.c   a segment has arrived (RFC 9293 section 3.10.7)
 *   ipv4_tcp_output.c  building segments, what to send next, the timer
 */

#ifndef PICO_IPV4_TCP_INTERNAL_H
#define PICO_IPV4_TCP_INTERNAL_H

#include "ipv4_tcp.h"

#include "ipv4_internal.h"

#define TCP_HEADER_BYTES                20
#define TCP_MSS_OPTION_BYTES            4

#define TCP_FLAG_FIN                    0x01
#define TCP_FLAG_SYN                    0x02
#define TCP_FLAG_RST                    0x04
#define TCP_FLAG_PSH                    0x08
#define TCP_FLAG_ACK                    0x10

/* The largest segment this end takes: what fits the link after the two
 * 20-byte headers */
#define TCP_LOCAL_MSS                   (PICO_IPV4_MTU - IPV4_HEADER_BYTES - TCP_HEADER_BYTES)

/* What a peer takes if its SYN does not say (RFC 9293 section 3.7.1) */
#define TCP_DEFAULT_MSS                 536

/* The smallest segment size a peer is believed to ask for. A SYN naming
 * less would have every few bytes sent in a frame of their own. */
#define TCP_PEER_MSS_FLOOR              64

/* Sequence numbers wrap: compare by signed difference */
#define SEQ_LT(a, b)                    ((int32_t) ((uint32_t) (a) - (uint32_t) (b)) < 0)
#define SEQ_LEQ(a, b)                   ((int32_t) ((uint32_t) (a) - (uint32_t) (b)) <= 0)
#define SEQ_GT(a, b)                    SEQ_LT(b, a)
#define SEQ_GEQ(a, b)                   SEQ_LEQ(b, a)

typedef enum {
    TCP_FREE,
    TCP_SYN_SENT,
    TCP_SYN_RECEIVED,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,                     /* we closed; our FIN not yet acknowledged */
    TCP_FIN_WAIT_2,                     /* our FIN acknowledged; the peer still open */
    TCP_CLOSE_WAIT,                     /* the peer closed; we have not */
    TCP_CLOSING,                        /* both closed; our FIN not yet acknowledged */
    TCP_LAST_ACK,                       /* the peer closed first; our FIN not yet acknowledged */
    TCP_TIME_WAIT,                      /* done; lingering to answer a repeated FIN */
} tcp_state_t;

typedef enum {
    TCP_TIMER_OFF,
    TCP_TIMER_RETRANSMIT,               /* also probes a closed window */
    TCP_TIMER_FIN_WAIT,                 /* half closed, and the peer silent */
    TCP_TIMER_TIME_WAIT,
} tcp_timer_t;

struct ipv4_tcp_connection {
    tcp_state_t state;

    ipv4_address_t remote_address;
    uint16_t remote_port;
    uint16_t local_port;

    const ipv4_tcp_handlers_t *handlers;
    void *context;
    bool known_to_application;          /* owed a closed callback */
    bool passive;                       /* began with a SYN to a listening port */

    /* Send sequence space (RFC 9293 section 3.3.1). While a go-back
     * retransmission is under way snd_nxt is behind snd_max. */
    uint32_t iss;
    uint32_t snd_una;                   /* oldest unacknowledged */
    uint32_t snd_nxt;                   /* next to send */
    uint32_t snd_max;                   /* highest sent, plus one */
    uint32_t snd_wnd;                   /* the peer's window */
    uint32_t snd_wl1;                   /* segment sequence and */
    uint32_t snd_wl2;                   /* acknowledgement of the last window update */
    uint32_t max_window;                /* the largest the peer has offered */
    uint16_t send_mss;

    /* Receive sequence space */
    uint32_t rcv_nxt;
    bool receive_paused;                /* the application took less than offered */
    bool resumed_while_offered;         /* ipv4_tcp_receive_resume() from inside received */
    bool ack_pending;                   /* something arrived that must be acknowledged */
    uint8_t challenges;                 /* unacceptable segments answered in this second */
    uint32_t challenges_since_ms;       /* when that second began */
    bool receive_limited;               /* the application says how much it can hold */
    bool space_set_while_offered;       /* ipv4_tcp_set_receive_space() from inside received */
    uint16_t receive_space;             /* what it can hold now */
    uint16_t receive_limit;             /* the most it has said: its buffer */
    uint16_t window_offered;            /* of the last window sent, what is still open */

    /* Congestion control (RFC 5681) */
    uint32_t cwnd;
    uint32_t ssthresh;
    uint8_t duplicate_acks;

    /* Retransmission timeout (RFC 6298), milliseconds */
    bool rtt_measured;
    bool rtt_timing;                    /* a segment is being timed */
    uint32_t rtt_sequence;              /* its first byte */
    uint32_t rtt_started_ms;
    uint32_t srtt_ms;
    uint32_t rttvar_ms;
    uint32_t rto_ms;
    uint8_t retransmits;
    bool window_seen_closed;            /* closed_window_ms is when */
    uint32_t closed_window_ms;

    async_at_time_worker_t timer;
    tcp_timer_t timer_kind;

    /* Queued data, oldest at send_head: the byte with sequence number
     * snd_una. The first snd_nxt - snd_una bytes have been sent. */
    uint8_t send_buffer[PICO_IPV4_TCP_SEND_BUFFER];
    uint16_t send_head;
    uint16_t send_len;
    bool fin_queued;                    /* the application closed: FIN follows the data */
    bool fin_acknowledged;
    bool no_delay;
    bool awaiting_link;                 /* the link refused a segment: tcp_link_has_room() sends it */
    bool timer_is_for_link;             /* the timer was started for that wait, with nothing in flight */
};

/* A received segment, checksum verified */
typedef struct {
    ipv4_address_t source;
    uint16_t source_port;
    uint16_t destination_port;
    uint32_t sequence;
    uint32_t acknowledgement;
    uint8_t flags;
    uint16_t window;
    uint16_t mss;                       /* from a SYN's option; 0 if absent */
    const uint8_t *data;
    uint16_t len;
    bool bare;                          /* arrived with no data and no FIN */
} tcp_segment_t;

/* --- ipv4_tcp.c --- */

/* The segment being processed belongs to this connection, whose output is
 * left until the processing is done; NULL otherwise */
extern ipv4_tcp_connection_t *tcp_connection_in_input;

ipv4_tcp_connection_t *tcp_find_connection(ipv4_address_t remote_address, uint16_t remote_port, uint16_t local_port);

bool tcp_is_listening(uint16_t port);

/* The connection a SYN to a listening port begins; NULL if the port is not
 * listening or no connection is free */
ipv4_tcp_connection_t *tcp_accept(const tcp_segment_t *syn);

/* Free the record; nothing is sent and nobody told */
void tcp_release(ipv4_tcp_connection_t *connection);

/* Free the record and tell the application, if it knows of the connection */
void tcp_end(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason);

/* Both ends have closed: tell the application now and linger */
void tcp_enter_time_wait(ipv4_tcp_connection_t *connection);

void tcp_established(ipv4_tcp_connection_t *connection);
void tcp_notify_sent(ipv4_tcp_connection_t *connection);
void tcp_notify_peer_closed(ipv4_tcp_connection_t *connection);
uint16_t tcp_offer_data(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len);

/* The window the next segment carries */
uint16_t tcp_receive_window(const ipv4_tcp_connection_t *connection);

/* The largest window this connection has ever offered, and at least 1 */
uint16_t tcp_largest_receive_window(const ipv4_tcp_connection_t *connection);

/* rcv_nxt has moved on by this much: data, or a FIN */
void tcp_note_sequence_received(ipv4_tcp_connection_t *connection, uint16_t len);

/* The application took this much of what it was offered */
void tcp_note_data_taken(ipv4_tcp_connection_t *connection, uint16_t taken);

static inline bool tcp_can_receive_data(tcp_state_t state) {
    return state == TCP_ESTABLISHED || state == TCP_FIN_WAIT_1 || state == TCP_FIN_WAIT_2;
}

/* --- ipv4_tcp_input.c --- */

void tcp_input(const ipv4_packet_t *packet, void *context);
void tcp_unreachable(uint8_t code, uint16_t next_hop_mtu, ipv4_address_t destination, const uint8_t *transport,
                     uint16_t transport_len);

/* --- ipv4_tcp_output.c --- */

/* Send whatever the windows and the queue allow */
void tcp_output(ipv4_tcp_connection_t *connection);

/* SYN, or SYN and ACK, by state */
void tcp_send_syn(ipv4_tcp_connection_t *connection);

void tcp_send_ack(ipv4_tcp_connection_t *connection);
void tcp_send_reset(ipv4_tcp_connection_t *connection);

/* The segment size to send with, from the MSS option of the peer's SYN;
 * zero if it had none */
uint16_t tcp_send_mss_for(uint16_t peer_mss);

/* The reset that answers a segment for which there is no connection */
void tcp_send_reset_for(const tcp_segment_t *segment);

/* Send the oldest unacknowledged segment again, out of turn */
void tcp_retransmit_oldest(ipv4_tcp_connection_t *connection);

/* The link takes frames again: send what a refusal held back */
void tcp_link_has_room(ipv4_tcp_connection_t *connection);

/* The peer's window was closed and is not: the probe byte, if it was not
 * taken, goes again now with the data behind it, not when the backed-off
 * timer next fires */
void tcp_window_reopened(ipv4_tcp_connection_t *connection);

/* Halve the congestion threshold on a loss (RFC 5681 equation 4) */
void tcp_reduce_threshold(ipv4_tcp_connection_t *connection);

void tcp_timer_start(ipv4_tcp_connection_t *connection, tcp_timer_t kind, uint32_t ms);
void tcp_timer_stop(ipv4_tcp_connection_t *connection);

/* An acknowledgement of new data came for a segment being timed */
void tcp_round_trip_sample(ipv4_tcp_connection_t *connection);

void tcp_timer_init(ipv4_tcp_connection_t *connection);

#endif /* PICO_IPV4_TCP_INTERNAL_H */
