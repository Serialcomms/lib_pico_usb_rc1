/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "ipv4.h"
#include "ipv4_tcp.h"

#include "http_server.h"
#include "http_tcp.h"

/* A connection on which nothing has happened for this long is ended:
 * otherwise a few silent clients would hold every slot */
#ifndef HTTP_IDLE_TIMEOUT_MS
#define HTTP_IDLE_TIMEOUT_MS            10000
#endif

/* And no connection lasts longer than this, however busy it looks */
#ifndef HTTP_CONNECTION_LIMIT_MS
#define HTTP_CONNECTION_LIMIT_MS        60000
#endif

/* The most handed to ipv4_tcp_send() at once. A small value, such as 256,
 * sends every page in many pieces, which exercises the sent-callback path
 * on a bench. */
#ifndef HTTP_WRITE_CHUNK_MAX
#define HTTP_WRITE_CHUNK_MAX            1460
#endif

#define IDLE_CHECK_INTERVAL_MS          1000

static const http_tcp_config_t *config;

static uint32_t now_ms(void) {
    return config->now_ms();
}

/* ------------------------------------------------------------------------- */
/* Idle connections. The timer runs only while a slot is in use.             */
/* ------------------------------------------------------------------------- */

static void check_for_idle_connections(async_context_t *context, async_at_time_worker_t *worker);

static async_at_time_worker_t idle_worker = { .do_work = check_for_idle_connections };
static bool idle_worker_pending;

static void schedule_idle_check(void) {
    if (!idle_worker_pending && http_conn_in_use() > 0) {
        idle_worker_pending = true;
        async_context_add_at_time_worker_in_ms(ipv4_context(), &idle_worker, IDLE_CHECK_INTERVAL_MS);
    }
}

/* No closed callback follows an abort, so the slot is released here */
static void end_idle_connection(http_conn_t *conn) {
    http_stats()->idle_closed++;
    ipv4_tcp_abort(conn->transport);
    http_conn_release(conn);
}

static void check_for_idle_connections(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    for (unsigned i = 0; i < HTTP_MAX_CONNECTIONS; i++) {
        http_conn_t *conn = http_conn_slot(i);

        if (http_conn_is_idle(conn, now_ms(), HTTP_IDLE_TIMEOUT_MS)
            || http_conn_is_older_than(conn, now_ms(), HTTP_CONNECTION_LIMIT_MS)) {
            end_idle_connection(conn);
        }
    }

    idle_worker_pending = false;
    schedule_idle_check();
}

/* ------------------------------------------------------------------------- */
/* Answering                                                                 */
/* ------------------------------------------------------------------------- */

static void note_page_size(const http_response_t *response) {
    http_stats_t *stats = http_stats();

    if (response->body_length > stats->largest_page) {
        stats->largest_page = response->body_length;
    }

    if (response->body_truncated) {
        stats->truncated_pages++;
    }
}

static void answer_request(http_conn_t *conn) {
    http_route_t route = http_route(&conn->request);
    bool head_only = conn->request.method == HTTP_METHOD_HEAD;

    http_stats_count_route(route);
    http_response_reset(&conn->response);

    if (route == HTTP_ROUTE_PAGE) {
        config->build_page(&conn->response);
    } else {
        config->build_error_page(&conn->response, route);
    }

    note_page_size(&conn->response);
    http_response_finish(&conn->response, route, "text/html; charset=utf-8", head_only);
    conn->answered = true;

    if (config->on_request != NULL) {
        config->on_request();
    }
}

static uint16_t chunk_space(ipv4_tcp_connection_t *connection) {
    uint16_t space = ipv4_tcp_send_space(connection);

    return space < HTTP_WRITE_CHUNK_MAX ? space : HTTP_WRITE_CHUNK_MAX;
}

/* Moves as much of the response as the send buffer has room for. False
 * when the buffer filled first. */
static bool queue_response(http_conn_t *conn) {
    ipv4_tcp_connection_t *connection = conn->transport;
    const char *chunk;
    uint16_t len;

    while ((chunk = http_response_chunk(&conn->response, chunk_space(connection), &len)) != NULL) {
        uint16_t taken = ipv4_tcp_send(connection, chunk, len);

        http_response_wrote(&conn->response, taken);
        http_stats()->bytes_sent += taken;
    }

    return http_response_all_written(&conn->response);
}

/* The response is larger than the send buffer, so it goes in pieces: the
 * sent callback brings each next one. ipv4_tcp_close() sends what is
 * queued before the end of data. */
static void pump_response(http_conn_t *conn) {
    if (!conn->answered || conn->close_requested) {
        return;
    }

    if (queue_response(conn)) {
        conn->close_requested = true;
        ipv4_tcp_close(conn->transport);
    } else {
        http_stats()->write_retries++;
    }
}

/* ------------------------------------------------------------------------- */
/* TCP callbacks. The connection's context is its slot.                      */
/* ------------------------------------------------------------------------- */

static void on_connected(ipv4_tcp_connection_t *connection, void *context) {
    http_conn_t *conn = http_conn_acquire(now_ms());

    (void) context;

    if (conn == NULL) {
        ipv4_tcp_abort(connection);
        return;
    }

    conn->transport = connection;
    http_request_reset(&conn->request);
    ipv4_tcp_set_context(connection, conn);
    schedule_idle_check();
}

/* Everything is taken: what follows a complete request is discarded */
static uint16_t on_received(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len, void *context) {
    http_conn_t *conn = context;

    (void) connection;

    /* Not counted as activity: the request has the idle time to arrive
     * whole in, and what follows it is nothing */
    if (!conn->answered && http_request_feed(&conn->request, data, len)) {
        answer_request(conn);
        pump_response(conn);
    }

    return len;
}

static void on_sent(ipv4_tcp_connection_t *connection, uint16_t space, void *context) {
    http_conn_t *conn = context;

    (void) connection;
    (void) space;

    conn->active_ms = now_ms();
    pump_response(conn);
}

/* A peer that closes before its request is complete gets nothing */
static void on_peer_closed(ipv4_tcp_connection_t *connection, void *context) {
    const http_conn_t *conn = context;

    if (!conn->answered) {
        ipv4_tcp_close(connection);
    }
}

static void on_closed(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context) {
    http_conn_t *conn = context;

    (void) connection;

    if (reason != IPV4_TCP_CLOSED || (conn->answered && !http_response_all_written(&conn->response))) {
        http_stats()->peer_gone++;
    }

    http_conn_release(conn);
}

static const ipv4_tcp_handlers_t handlers = {
    .connected = on_connected,
    .received = on_received,
    .sent = on_sent,
    .peer_closed = on_peer_closed,
    .closed = on_closed,
};

bool http_tcp_start(uint16_t port, const http_tcp_config_t *http_config) {
    config = http_config;
    idle_worker_pending = false;
    http_conn_reset_all();

    return ipv4_tcp_listen(port, &handlers, NULL);
}
