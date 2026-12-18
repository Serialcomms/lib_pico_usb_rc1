/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The HTTP server's logic. See http_server.h for why it is a file of its
 * own and what the division of labour with main.c is.
 *
 * Nothing here calls the IP stack, allocates, blocks or prints.
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "http_server.h"

/* ------------------------------------------------------------------------- */
/* The request                                                               */
/* ------------------------------------------------------------------------- */

void http_request_reset(http_request_t *request) {
    memset(request, 0, sizeof(*request));
}

/* The method word, as a value rather than a string, so that the routing
 * below is a switch and not a series of strcmp()s.
 *
 * HEAD is recognised because hosts and probes send it, and answering it
 * with a page would be wrong in a way that is hard to see: the client
 * stops reading after the headers and the connection then sits with
 * unacknowledged data until a timeout. Cheaper to answer it properly. */
static http_method_t method_from(const char *word, size_t length) {
    if (length == 3 && memcmp(word, "GET", 3) == 0) {
        return HTTP_METHOD_GET;
    }

    if (length == 4 && memcmp(word, "HEAD", 4) == 0) {
        return HTTP_METHOD_HEAD;
    }

    return HTTP_METHOD_OTHER;
}

/* Where a token ends: at a space, or at the end of the line. The HTTP
 * version is not looked at - this server answers 1.0 and 1.1 the same way,
 * and a request line with no version at all is a legal HTTP/0.9 request
 * that may as well be served. */
static size_t token_length(const char *at, size_t available) {
    size_t length = 0;

    while (length < available && at[length] != ' ' && at[length] != '\t') {
        length++;
    }

    return length;
}

static const char *skip_spaces(const char *at, const char *end) {
    while (at < end && (*at == ' ' || *at == '\t')) {
        at++;
    }

    return at;
}

/* The path, with any query string removed.
 *
 * "/?refresh=2" is the same page as "/", and a server that treated them as
 * different paths would answer the second with a 404 - which on a page
 * that auto-refreshes is a fault that appears some seconds after the page
 * loaded and looks like the device having died.
 *
 * A path longer than the buffer sets path_overflow and is answered 414. It
 * is deliberately not truncated into something that might then match "/":
 * a request for a path this server does not have must not be answered with
 * the page just because the interesting part of it fell off the end. */
static void path_from(http_request_t *request, const char *at, size_t length) {
    size_t used = 0;
    size_t i;

    for (i = 0; i < length; i++) {
        if (at[i] == '?' || at[i] == '#') {
            break;
        }

        if (used + 1 >= sizeof(request->path)) {
            request->path_overflow = true;
            break;
        }

        request->path[used++] = at[i];
    }

    request->path[used] = '\0';
}

/* Pull the method and the path out of the line now that all of it is
 * known. Called once, when the first newline arrives. */
static void parse_request_line(http_request_t *request) {
    const char *at = request->line;
    const char *end = request->line + request->line_used;
    size_t length;

    if (request->line_overflow) {
        /* The line did not fit, so the path cannot be trusted and neither
         * can the method: the overflow may have been in either. Recorded
         * as a path overflow, which is the 414 the client should see. */
        request->path_overflow = true;
        return;
    }

    at = skip_spaces(at, end);
    length = token_length(at, (size_t) (end - at));
    request->method = method_from(at, length);

    at = skip_spaces(at + length, end);
    length = token_length(at, (size_t) (end - at));
    path_from(request, at, length);
}

/* One byte of the request line. Characters past the end of the buffer are
 * counted as an overflow and dropped; the scan carries on, because the end
 * of the headers still has to be found before the connection can be
 * answered at all. */
static void feed_request_line(http_request_t *request, char c) {
    if (request->line_used + 1u >= sizeof(request->line)) {
        request->line_overflow = true;
        return;
    }

    request->line[request->line_used++] = c;
    request->line[request->line_used] = '\0';
}

/*
 * The blank line that ends the headers, matched across segments.
 *
 * Two states, which is all it takes:
 *
 *   0  somewhere in a line.      LF -> state 1.  Anything else stays here,
 *                                including CR, which is why a bare LF and
 *                                a CRLF both work.
 *   1  a line has just ended.    LF -> done. CR -> stay (the CR of a CRLF
 *                                that is about to end a blank line). Any
 *                                other character starts a new header line,
 *                                so back to state 0.
 *
 * The state lives in the request, not on the stack, which is the whole
 * point: a segment boundary between the CR and the LF of the final CRLF is
 * a real thing that real clients do, and it is the case a parser written
 * against whole segments gets wrong.
 */
static bool feed_terminator(http_request_t *request, char c) {
    if (request->terminator == 0) {
        if (c == '\n') {
            request->terminator = 1;
        }

        return false;
    }

    if (c == '\n') {
        return true;
    }

    if (c != '\r') {
        request->terminator = 0;
    }

    return false;
}

bool http_request_feed(http_request_t *request, const void *data, size_t len) {
    const char *at = (const char *) data;
    size_t i;

    /* Already answerable: anything further is a pipelined second request,
     * and serving two requests down one connection is not something this
     * server does - it answers one and closes. Ignored rather than
     * appended, so the first request cannot be corrupted by the second. */
    if (request->complete) {
        return true;
    }

    for (i = 0; i < len; i++) {
        char c = at[i];

        request->bytes++;

        if (request->bytes > HTTP_REQUEST_MAX_BYTES) {
            /* Marked complete so that the connection is answered - 431 -
             * and closed. Left incomplete it would be read for ever. */
            request->headers_too_big = true;
            request->complete = true;
            return true;
        }

        if (!request->line_done) {
            if (c == '\n') {
                /* Strip the CR of a CRLF, having stored it above */
                if (request->line_used > 0 && request->line[request->line_used - 1] == '\r') {
                    request->line_used--;
                    request->line[request->line_used] = '\0';
                }

                request->line_done = true;
                parse_request_line(request);
            } else {
                feed_request_line(request, c);
            }
        }

        if (feed_terminator(request, c)) {
            request->complete = true;
            return true;
        }
    }

    return request->complete;
}

/* ------------------------------------------------------------------------- */
/* Routing                                                                   */
/* ------------------------------------------------------------------------- */

/* The one page, under the two names a browser may ask for it by */
static bool path_is_the_page(const char *path) {
    return strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0;
}

http_route_t http_route(const http_request_t *request) {
    /* In order of how much is known. A request whose headers overran was
     * never read to the end, so nothing about its path means anything. */
    if (request->headers_too_big) {
        return HTTP_ROUTE_HEADERS_TOO_LARGE;
    }

    if (request->line_overflow || request->path_overflow) {
        return HTTP_ROUTE_URI_TOO_LONG;
    }

    if (request->method != HTTP_METHOD_GET && request->method != HTTP_METHOD_HEAD) {
        return HTTP_ROUTE_NOT_ALLOWED;
    }

    if (!path_is_the_page(request->path)) {
        return HTTP_ROUTE_NOT_FOUND;
    }

    return HTTP_ROUTE_PAGE;
}

const char *http_route_status(http_route_t route) {
    switch (route) {
        case HTTP_ROUTE_PAGE:                 return "200 OK";
        case HTTP_ROUTE_NOT_FOUND:            return "404 Not Found";
        case HTTP_ROUTE_NOT_ALLOWED:          return "405 Method Not Allowed";
        case HTTP_ROUTE_URI_TOO_LONG:         return "414 URI Too Long";
        case HTTP_ROUTE_HEADERS_TOO_LARGE:    return "431 Request Header Fields Too Large";
        default:                              return "500 Internal Server Error";
    }
}

/* ------------------------------------------------------------------------- */
/* The response                                                              */
/* ------------------------------------------------------------------------- */

void http_response_reset(http_response_t *response) {
    memset(response, 0, sizeof(*response));
}

/* How much body buffer is left, keeping one byte for the terminator so
 * that the body is always a valid C string - which is what lets the page
 * be built with snprintf() and inspected in a debugger. */
static size_t body_room(const http_response_t *response) {
    if (response->body_length + 1u >= sizeof(response->body)) {
        return 0;
    }

    return sizeof(response->body) - response->body_length - 1u;
}

void http_response_append(http_response_t *response, const char *text) {
    size_t length = strlen(text);
    size_t room = body_room(response);

    if (response->body_truncated) {
        return;
    }

    if (length > room) {
        length = room;
        response->body_truncated = true;
    }

    memcpy(response->body + response->body_length, text, length);
    response->body_length = (uint16_t) (response->body_length + length);
    response->body[response->body_length] = '\0';
}

void http_response_appendf(http_response_t *response, const char *format, ...) {
    va_list args;
    size_t room = body_room(response);
    int wanted;

    if (response->body_truncated) {
        return;
    }

    if (room == 0) {
        response->body_truncated = true;
        return;
    }

    /* vsnprintf() writes at most room bytes including the terminator and
     * returns what it would have written, which is how the truncation is
     * detected rather than guessed at. The +1 is the terminator, which
     * body_room() kept back. */
    va_start(args, format);
    wanted = vsnprintf(response->body + response->body_length, room + 1u, format, args);
    va_end(args);

    if (wanted < 0) {
        response->body_truncated = true;
        return;
    }

    if ((size_t) wanted > room) {
        response->body_length = (uint16_t) (response->body_length + room);
        response->body_truncated = true;
    } else {
        response->body_length = (uint16_t) (response->body_length + (size_t) wanted);
    }

    response->body[response->body_length] = '\0';
}

void http_response_finish(http_response_t *response, http_route_t route,
                          const char *content_type, bool head_only) {
    int written;

    /*
     * Connection: close, and HTTP/1.0, which together are a decision and
     * not laziness.
     *
     * Keep-alive would save a handshake on a link whose round trip is a
     * few hundred microseconds, which is worth nothing here, and it would
     * cost a connection slot held open for as long as the browser felt
     * like keeping it. With three slots and a browser that opens three
     * sockets per page, keep-alive is how the server stops answering
     * anybody else. Closing after each response is also what makes the
     * slot accounting simple enough to be right.
     *
     * Cache-Control, because every value on this page is a reading taken
     * at the moment it was built. A cached copy of it is not a stale page,
     * it is a wrong one - and the page refreshes itself, so a browser that
     * cached it would show the same clock for ever.
     *
     * Content-Length rather than a chunked body: the length is known by
     * the time this is called, which is the reason the header is built
     * after the body rather than before it.
     */
    written = snprintf(response->header, sizeof(response->header),
                       "HTTP/1.0 %s\r\n"
                       "Content-Type: %s\r\n"
                       "Content-Length: %u\r\n"
                       "Cache-Control: no-store\r\n"
                       "Connection: close\r\n"
                       "\r\n",
                       http_route_status(route), content_type,
                       (unsigned) response->body_length);

    /* The header is fixed text and five short values, so this cannot
     * overflow in practice; clamped rather than trusted because a silently
     * truncated header would be a broken response and not a short one. */
    if (written < 0) {
        written = 0;
    } else if ((size_t) written >= sizeof(response->header)) {
        written = (int) sizeof(response->header) - 1;
    }

    response->header[written] = '\0';
    response->header_length = (uint16_t) written;
    response->head_only = head_only;
    response->total = (uint32_t) response->header_length
                    + (head_only ? 0u : (uint32_t) response->body_length);
    response->sent = 0;
    response->acked = 0;
}

const char *http_response_chunk(const http_response_t *response, uint16_t max,
                                uint16_t *length) {
    uint32_t remaining;

    *length = 0;

    if (max == 0 || response->sent >= response->total) {
        return NULL;
    }

    if (response->sent < response->header_length) {
        /* Still in the header. The chunk stops at the seam even when there
         * is room for more: the two buffers are not contiguous, and a
         * length that ran past the end of the header would read whatever
         * the compiler happened to put there. The host tests aim a case at
         * exactly this. */
        remaining = (uint32_t) response->header_length - response->sent;

        if (remaining > max) {
            remaining = max;
        }

        *length = (uint16_t) remaining;

        return response->header + response->sent;
    }

    remaining = response->total - response->sent;

    if (remaining > max) {
        remaining = max;
    }

    *length = (uint16_t) remaining;

    return response->body + (response->sent - response->header_length);
}

void http_response_wrote(http_response_t *response, uint16_t length) {
    response->sent += length;

    if (response->sent > response->total) {
        response->sent = response->total;
    }
}

void http_response_acked(http_response_t *response, uint16_t length) {
    response->acked += length;

    if (response->acked > response->total) {
        response->acked = response->total;
    }
}

bool http_response_all_written(const http_response_t *response) {
    return response->sent >= response->total;
}

bool http_response_all_acked(const http_response_t *response) {
    return response->acked >= response->total;
}

/* ------------------------------------------------------------------------- */
/* Connections                                                               */
/* ------------------------------------------------------------------------- */

static http_conn_t connections[HTTP_MAX_CONNECTIONS];
static http_stats_t stats;

http_conn_t *http_conn_acquire(uint32_t now_ms) {
    unsigned i;

    for (i = 0; i < HTTP_MAX_CONNECTIONS; i++) {
        if (connections[i].in_use) {
            continue;
        }

        memset(&connections[i], 0, sizeof(connections[i]));
        connections[i].in_use = true;
        connections[i].opened_ms = now_ms;
        connections[i].active_ms = now_ms;

        stats.accepted++;

        return &connections[i];
    }

    stats.refused++;

    return NULL;
}

void http_conn_release(http_conn_t *conn) {
    /* NULL and already-free are both allowed: a release that asserted
     * would turn a harmless duplicate into a crash */
    if (conn == NULL || !conn->in_use) {
        return;
    }

    memset(conn, 0, sizeof(*conn));
}

unsigned http_conn_in_use(void) {
    unsigned count = 0;
    unsigned i;

    for (i = 0; i < HTTP_MAX_CONNECTIONS; i++) {
        if (connections[i].in_use) {
            count++;
        }
    }

    return count;
}

http_conn_t *http_conn_slot(unsigned index) {
    if (index >= HTTP_MAX_CONNECTIONS) {
        return NULL;
    }

    return &connections[index];
}

bool http_conn_is_older_than(const http_conn_t *conn, uint32_t now_ms, uint32_t limit_ms) {
    return conn->in_use && limit_ms != 0 && (now_ms - conn->opened_ms) >= limit_ms;
}

bool http_conn_is_idle(const http_conn_t *conn, uint32_t now_ms, uint32_t limit_ms) {
    if (!conn->in_use || limit_ms == 0) {
        return false;
    }

    /* Unsigned subtraction, so the 32-bit millisecond counter wrapping
     * after 49 days is not a special case */
    return (now_ms - conn->active_ms) >= limit_ms;
}

void http_conn_reset_all(void) {
    memset(connections, 0, sizeof(connections));
}

http_stats_t *http_stats(void) {
    return &stats;
}

void http_stats_count_route(http_route_t route) {
    stats.requests++;

    switch (route) {
        case HTTP_ROUTE_PAGE:
            stats.pages++;
            break;

        case HTTP_ROUTE_NOT_FOUND:
            stats.not_found++;
            break;

        case HTTP_ROUTE_NOT_ALLOWED:
            stats.not_allowed++;
            break;

        case HTTP_ROUTE_URI_TOO_LONG:
        case HTTP_ROUTE_HEADERS_TOO_LARGE:
            stats.rejected_too_long++;
            break;

        default:
            break;
    }
}
