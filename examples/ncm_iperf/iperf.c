/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <string.h>

#include "ipv4.h"
#include "ipv4_tcp.h"

#include "iperf.h"

/* What an iPerf 2 client sends first: six 32-bit fields, big-endian */
#define HEADER_BYTES                    24
#define HEADER_FLAGS                    0
#define HEADER_THREADS                  4
#define HEADER_PORT                     8
#define HEADER_BUFFER_LEN               12
#define HEADER_AMOUNT                   20

/* flags: the client wants a test back, to the port in the header... */
#define FLAG_VERSION1                   0x80000000u
/* ... and at once (-d), not after its own (-r) */
#define FLAG_RUN_NOW                    0x00000001u

/* amount with the top bit set is minus a time in hundredths of a second;
 * otherwise a byte count */
#define AMOUNT_IS_TIME                  0x80000000u
#define MS_PER_AMOUNT_UNIT              10u

#define PAYLOAD_BYTES                   1460

typedef enum {
    REPLY_NONE,
    REPLY_AFTER,
    REPLY_NOW,
} reply_t;

static const iperf_config_t *config;
static iperf_result_t results[IPERF_DIRECTIONS];
static uint32_t started_ms[IPERF_DIRECTIONS];

static struct {
    ipv4_tcp_connection_t *connection;
    uint8_t header[HEADER_BYTES];
    uint8_t header_len;
    bool reply_started;
} inbound;

static struct {
    ipv4_tcp_connection_t *connection;
    uint8_t header[HEADER_BYTES];
    uint8_t header_sent;
    bool closing;
    bool timed;
    uint32_t duration_ms;
    uint64_t bytes_to_send;
} outbound;

static uint8_t payload[PAYLOAD_BYTES];

/* ------------------------------------------------------------------------- */
/* Results                                                                   */
/* ------------------------------------------------------------------------- */

static uint32_t read_u32(const uint8_t *from) {
    return ((uint32_t) from[0] << 24) | ((uint32_t) from[1] << 16) | ((uint32_t) from[2] << 8) | from[3];
}

static void write_u32(uint8_t *to, uint32_t value) {
    to[0] = (uint8_t) (value >> 24);
    to[1] = (uint8_t) (value >> 16);
    to[2] = (uint8_t) (value >> 8);
    to[3] = (uint8_t) value;
}

static void tell_test_changed(iperf_direction_t direction, bool running) {
    if (config->test_changed != NULL) {
        config->test_changed(direction, running);
    }
}

static uint32_t elapsed_ms(iperf_direction_t direction) {
    return config->now_ms() - started_ms[direction];
}

static void result_begin(iperf_direction_t direction) {
    results[direction] = (iperf_result_t) {
        .outcome = IPERF_RUNNING,
        .finished = results[direction].finished,
    };
    started_ms[direction] = config->now_ms();
    tell_test_changed(direction, true);
}

static void result_end(iperf_direction_t direction, iperf_outcome_t outcome) {
    if (results[direction].outcome != IPERF_RUNNING) {
        return;
    }

    results[direction].outcome = outcome;
    results[direction].duration_ms = elapsed_ms(direction);
    results[direction].finished++;
    tell_test_changed(direction, false);
}

static iperf_outcome_t outcome_of(ipv4_tcp_close_reason_t reason) {
    return reason == IPV4_TCP_CLOSED ? IPERF_COMPLETE : IPERF_BROKEN_OFF;
}

const iperf_result_t *iperf_result(iperf_direction_t direction) {
    if (results[direction].outcome == IPERF_RUNNING) {
        results[direction].duration_ms = elapsed_ms(direction);
    }

    return &results[direction];
}

uint32_t iperf_kbit_per_second(const iperf_result_t *result) {
    if (result->duration_ms == 0) {
        return 0;
    }

    return (uint32_t) (result->bytes * 8u / result->duration_ms);
}

/* ------------------------------------------------------------------------- */
/* Device to host                                                            */
/* ------------------------------------------------------------------------- */

static bool outbound_is_finished(void) {
    const iperf_result_t *result = &results[IPERF_DEVICE_TO_HOST];

    if (outbound.timed) {
        return elapsed_ms(IPERF_DEVICE_TO_HOST) >= outbound.duration_ms;
    }

    return result->bytes >= outbound.bytes_to_send;
}

static uint16_t outbound_next_len(void) {
    uint64_t left = outbound.bytes_to_send - results[IPERF_DEVICE_TO_HOST].bytes;

    if (outbound.timed || left > PAYLOAD_BYTES) {
        return PAYLOAD_BYTES;
    }

    return (uint16_t) left;
}

/* The header first, in as many pieces as the send buffer makes of it */
static bool outbound_send_header(void) {
    uint8_t left = (uint8_t) (HEADER_BYTES - outbound.header_sent);
    uint16_t taken = ipv4_tcp_send(outbound.connection, outbound.header + outbound.header_sent, left);

    outbound.header_sent = (uint8_t) (outbound.header_sent + taken);
    results[IPERF_DEVICE_TO_HOST].bytes += taken;

    return outbound.header_sent == HEADER_BYTES;
}

/* Fill the send buffer; the sent callback comes back for more */
static void outbound_send_more(void) {
    if (outbound.closing || !outbound_send_header()) {
        return;
    }

    while (!outbound_is_finished()) {
        uint16_t taken = ipv4_tcp_send(outbound.connection, payload, outbound_next_len());

        if (taken == 0) {
            return;
        }

        results[IPERF_DEVICE_TO_HOST].bytes += taken;
    }

    outbound.closing = true;
    ipv4_tcp_close(outbound.connection);
}

static void on_outbound_connected(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    /* The send buffer is refilled as it drains, which leaves a part
     * segment at its end each time. Held back for an acknowledgement
     * (Nagle), it would wait out the host's delayed one: 40 to 200 ms for
     * every buffer. */
    ipv4_tcp_set_no_delay(connection, true);

    /* Timed from here, not from the connection request */
    started_ms[IPERF_DEVICE_TO_HOST] = config->now_ms();
    outbound_send_more();
}

static void on_outbound_sent(ipv4_tcp_connection_t *connection, uint16_t space, void *context) {
    (void) connection;
    (void) space;
    (void) context;

    outbound_send_more();
}

static void on_outbound_closed(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context) {
    bool connected = outbound.header_sent > 0;

    (void) connection;
    (void) context;

    outbound.connection = NULL;
    result_end(IPERF_DEVICE_TO_HOST, connected ? outcome_of(reason) : IPERF_NOT_CONNECTED);
}

static const ipv4_tcp_handlers_t outbound_handlers = {
    .connected = on_outbound_connected,
    .sent = on_outbound_sent,
    .closed = on_outbound_closed,
};

/* The client's header goes back to it with the flags cleared, so that its
 * listener does not ask for a test in return */
static void outbound_set_up(const uint8_t *client_header) {
    uint32_t amount = read_u32(client_header + HEADER_AMOUNT);

    memcpy(outbound.header, client_header, HEADER_BYTES);
    write_u32(outbound.header + HEADER_FLAGS, 0);
    outbound.header_sent = 0;
    outbound.closing = false;
    outbound.timed = (amount & AMOUNT_IS_TIME) != 0;
    outbound.duration_ms = (uint32_t) (0u - amount) * MS_PER_AMOUNT_UNIT;
    outbound.bytes_to_send = amount;
}

static bool outbound_start(ipv4_address_t host, uint16_t port, const uint8_t *client_header) {
    if (outbound.connection != NULL) {
        return false;
    }

    outbound_set_up(client_header);
    result_begin(IPERF_DEVICE_TO_HOST);
    outbound.connection = ipv4_tcp_connect(host, port, &outbound_handlers, NULL);

    if (outbound.connection == NULL) {
        result_end(IPERF_DEVICE_TO_HOST, IPERF_NOT_CONNECTED);
        return false;
    }

    return true;
}

/* What an iPerf 2 client sends a server: no flags, so no test back */
static void client_header(uint8_t *header, uint16_t port, uint32_t seconds) {
    memset(header, 0, HEADER_BYTES);
    write_u32(header + HEADER_THREADS, 1);
    write_u32(header + HEADER_PORT, port);
    write_u32(header + HEADER_BUFFER_LEN, PAYLOAD_BYTES);
    write_u32(header + HEADER_AMOUNT, 0u - seconds * (1000u / MS_PER_AMOUNT_UNIT));
}

bool iperf_client_running(void) {
    return outbound.connection != NULL;
}

bool iperf_client_start(ipv4_address_t host, uint16_t port, uint32_t seconds) {
    uint8_t header[HEADER_BYTES];

    client_header(header, port, seconds);

    return outbound_start(host, port, header);
}

/* ipv4_tcp_abort() calls no handler, so the result is ended here */
bool iperf_client_abort(void) {
    if (outbound.connection == NULL) {
        return false;
    }

    ipv4_tcp_abort(outbound.connection);
    outbound.connection = NULL;
    result_end(IPERF_DEVICE_TO_HOST, IPERF_BROKEN_OFF);

    return true;
}

/* ------------------------------------------------------------------------- */
/* Host to device                                                            */
/* ------------------------------------------------------------------------- */

static reply_t reply_asked_for(void) {
    uint32_t flags;

    if (inbound.header_len < HEADER_BYTES) {
        return REPLY_NONE;
    }

    flags = read_u32(inbound.header + HEADER_FLAGS);

    if (!(flags & FLAG_VERSION1)) {
        return REPLY_NONE;
    }

    return (flags & FLAG_RUN_NOW) ? REPLY_NOW : REPLY_AFTER;
}

static void inbound_reply_if(reply_t when) {
    if (!inbound.reply_started && reply_asked_for() == when) {
        inbound.reply_started = true;
        outbound_start(ipv4_tcp_remote_address(inbound.connection),
                       (uint16_t) read_u32(inbound.header + HEADER_PORT), inbound.header);
    }
}

static void inbound_keep_header(const uint8_t *data, uint16_t len) {
    uint16_t room = (uint16_t) (HEADER_BYTES - inbound.header_len);
    uint16_t kept = len < room ? len : room;

    memcpy(inbound.header + inbound.header_len, data, kept);
    inbound.header_len = (uint8_t) (inbound.header_len + kept);
}

static bool on_inbound_accepting(uint8_t handshakes, void *context) {
    (void) context;

    return inbound.connection == NULL && handshakes == 0;
}

static void on_inbound_connected(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    inbound.connection = connection;
    inbound.header_len = 0;
    inbound.reply_started = false;
    result_begin(IPERF_HOST_TO_DEVICE);
}

static uint16_t on_inbound_received(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len,
                                    void *context) {
    (void) connection;
    (void) context;

    results[IPERF_HOST_TO_DEVICE].bytes += len;

    if (inbound.header_len < HEADER_BYTES) {
        inbound_keep_header(data, len);
        inbound_reply_if(REPLY_NOW);
    }

    return len;
}

static void on_inbound_peer_closed(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    result_end(IPERF_HOST_TO_DEVICE, IPERF_COMPLETE);
    inbound_reply_if(REPLY_AFTER);
    ipv4_tcp_close(connection);
}

static void on_inbound_closed(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context) {
    (void) connection;
    (void) context;

    inbound.connection = NULL;
    result_end(IPERF_HOST_TO_DEVICE, outcome_of(reason));
}

static const ipv4_tcp_handlers_t inbound_handlers = {
    .accepting = on_inbound_accepting,
    .connected = on_inbound_connected,
    .received = on_inbound_received,
    .peer_closed = on_inbound_peer_closed,
    .closed = on_inbound_closed,
};

/* ------------------------------------------------------------------------- */

/* The digits iPerf itself sends; nothing reads them */
static void fill_payload(void) {
    for (unsigned i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t) ('0' + i % 10);
    }
}

bool iperf_start(const iperf_config_t *iperf_config) {
    config = iperf_config;
    fill_payload();

    return ipv4_tcp_listen(config->port, &inbound_handlers, NULL);
}
