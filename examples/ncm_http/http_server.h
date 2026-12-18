/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The HTTP server's own logic, with no IP stack and no Pico SDK in it.
 *
 *
 * WHY THIS IS A SEPARATE FILE AND NOT PART main.c
 *
 * Everything else in examples/ is one main.c, and this file breaks that on
 * purpose. During development fourteen host tests asserted the same wrong
 * thing the code did, so the suite confirmed a bug instead of finding it. A
 * test is worth something only when it can disagree with the
 * implementation, and it can only disagree with code it can call.
 *
 * test/host/run.sh builds for the PC with a simulated USB controller and no
 * TCP peer anywhere in it, so nothing in that suite can open a connection
 * to this device. What it can do is call the parts of an HTTP server that
 * are decisions rather than plumbing:
 *
 *   - reading a request line that arrives split across segments
 *   - deciding what a path deserves: the page, or 404
 *   - handing out a response in pieces because one ipv4_tcp_send() would not
 *     take all of it, and not losing its place when a write is refused
 *   - releasing a connection's slot when the far end vanishes
 *
 * Those live here, where they are ordinary C functions over ordinary
 * memory. The TCP callbacks in http_tcp.c are then thin enough to read in one
 * sitting, which is the only assurance available for them: there is no
 * TCP peer in the simulator.
 *
 * The division is also the honest one to document. "The HTTP logic is
 * tested, the TCP glue is reasoned about" is a true sentence; "the HTTP
 * server is tested" would not have been.
 *
 *
 * NO IP STACK HERE, DELIBERATELY
 *
 * This file includes no stack header and calls nothing in it, so the tests
 * need no stack to build and the compiler enforces the separation. The
 * response is bytes in a buffer and a position; who sends them is
 * http_tcp.c's business.
 */

#ifndef NCM_HTTP_SERVER_H
#define NCM_HTTP_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Sizes                                                                     */
/* ------------------------------------------------------------------------- */

/*
 * How many connections may be open at once.
 *
 * Not one, which is all a single-session listener such as a telnet prompt
 * needs: a browser opens several sockets for one page - the page itself,
 * then
 * /favicon.ico, and often a speculative third it never uses - so a
 * single-connection server appears to work and then stalls for the time it
 * takes the browser to give up on the others.
 *
 * Each slot costs its own response buffer, because the page is a snapshot
 * of a moment and two connections may be looking at different moments; see
 * http_response_t. Three slots at the sizes below is about 10 KB of RAM,
 * which is the largest single cost of this example and is why it is a
 * build option:
 *
 *   cmake -DHTTP_MAX_CONNECTIONS=2 ...
 */
#ifndef HTTP_MAX_CONNECTIONS
#define HTTP_MAX_CONNECTIONS        3
#endif

/* The page itself. A page that does not fit is truncated rather than
 * corrupted, and Content-Length then describes what was actually built -
 * see http_response_finish(). The counters screen reports the largest page
 * built so far, which is the number to set this from. */
#ifndef HTTP_BODY_MAX
#define HTTP_BODY_MAX               3072
#endif

/* The status line and headers. Fixed and short: this server sends five
 * headers and none of them is long. */
#define HTTP_HEADER_MAX             192

/* The request line - "GET /path HTTP/1.1". Longer than any path this
 * server has, and a request line that overflows it is answered 414 rather
 * than being quietly cut down to something that might match a route. */
#define HTTP_REQUEST_LINE_MAX       128

/* The path taken out of the request line, query string removed */
#define HTTP_PATH_MAX               64

/* A bound on the whole request, headers included. A browser sends five or
 * six hundred bytes; something sending four kilobytes of headers at a
 * device with 264 KB of RAM is not a browser. Answered 431 and closed,
 * rather than read indefinitely. */
#ifndef HTTP_REQUEST_MAX_BYTES
#define HTTP_REQUEST_MAX_BYTES      4096
#endif

/* ------------------------------------------------------------------------- */
/* The request                                                               */
/* ------------------------------------------------------------------------- */

typedef enum {
    HTTP_METHOD_NONE = 0,       /* nothing parsed yet */
    HTTP_METHOD_GET,
    HTTP_METHOD_HEAD,
    HTTP_METHOD_OTHER,          /* POST, PUT, something invented */
} http_method_t;

/*
 * Parsed as the bytes arrive, because they do not all arrive together.
 *
 * TCP is a byte stream and a request may be split anywhere: between the
 * method and the path, inside the word "Host", or - the case that catches
 * people - between the CR and the LF of the blank line that ends the
 * headers. A parser that only looked at whole segments would answer the
 * first one and then be confused by the second half of the sentence.
 *
 * Only the request line is kept. The headers are counted and scanned for
 * their terminator and otherwise thrown away as they pass, because nothing
 * this server does depends on any of them: there is one page, it is always
 * dynamic, and it is never cached. That keeps the whole structure under
 * 250 bytes however verbose the client is.
 */
typedef struct {
    char          line[HTTP_REQUEST_LINE_MAX];
    uint16_t      line_used;
    bool          line_done;        /* the first line has been seen in full */
    bool          line_overflow;    /* ... and it did not fit */
    bool          headers_too_big;  /* HTTP_REQUEST_MAX_BYTES exceeded */
    bool          complete;         /* the blank line arrived: answer it */
    uint8_t        terminator;      /* how much of the blank line has matched */
    uint32_t      bytes;            /* everything fed in, for the bound above */
    http_method_t method;
    char          path[HTTP_PATH_MAX];
    bool          path_overflow;    /* the path did not fit either */
} http_request_t;

void http_request_reset(http_request_t *request);

/* Feed received bytes. Returns true once the request is complete, which is
 * also http_request_feed()'s only signal that it may be answered: a
 * request that is still arriving must not be. Safe to call again after it
 * has returned true - anything further is a pipelined second request,
 * which this server does not serve, and is ignored rather than mixed into
 * the first. */
bool http_request_feed(http_request_t *request, const void *data, size_t len);

/* ------------------------------------------------------------------------- */
/* Routing                                                                   */
/* ------------------------------------------------------------------------- */

typedef enum {
    HTTP_ROUTE_PAGE = 0,            /* 200: the status page */
    HTTP_ROUTE_NOT_FOUND,           /* 404: /favicon.ico and everything else */
    HTTP_ROUTE_NOT_ALLOWED,         /* 405: POST and friends */
    HTTP_ROUTE_URI_TOO_LONG,        /* 414 */
    HTTP_ROUTE_HEADERS_TOO_LARGE,   /* 431 */
} http_route_t;

/* What this request deserves. Pure: same request, same answer, no state. */
http_route_t http_route(const http_request_t *request);

/* The status line for a route, e.g. "404 Not Found" */
const char *http_route_status(http_route_t route);

/* ------------------------------------------------------------------------- */
/* The response                                                              */
/* ------------------------------------------------------------------------- */

/*
 * Headers and body in two buffers, sent as one byte stream.
 *
 * Two buffers rather than one because Content-Length is not known until the
 * body has been built, and the header has to precede it on the wire. The
 * alternative - reserving a guessed number of bytes at the front of one
 * buffer and writing the header backwards into it - is how an off-by-one
 * gets into a program and stays there. http_response_chunk() hides the
 * seam, and the seam is exactly what the host tests aim at.
 *
 * Three positions, and they are three different things:
 *
 *   sent    handed to ipv4_tcp_send() and accepted by it
 *   acked   the far end has confirmed, via the sent callback
 *   total   header, plus the body unless this was a HEAD
 *
 * sent moves by what ipv4_tcp_send() took, so a full send buffer consumes
 * nothing and the next attempt starts from the same place. With
 * lib_pico_ipv4 the connection is closed once everything is sent:
 * ipv4_tcp_close() delivers what is queued before the end of data, so
 * acked is kept for a transport that needs it and is not used here.
 */
typedef struct {
    char     header[HTTP_HEADER_MAX];
    uint16_t header_length;
    char     body[HTTP_BODY_MAX];
    uint16_t body_length;
    bool     body_truncated;
    bool     head_only;
    uint32_t total;
    uint32_t sent;
    uint32_t acked;
} http_response_t;

void http_response_reset(http_response_t *response);

/* Build the body. Both are bounded and both stop at the end of the buffer
 * rather than writing past it; the first one to hit the end sets
 * body_truncated and every later call does nothing. A truncated page is
 * still a valid response, because the header is written afterwards from
 * body_length. */
void http_response_append(http_response_t *response, const char *text);
void http_response_appendf(http_response_t *response, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

/* Write the status line and headers for the body built so far, and work
 * out what has to be sent. head_only sends the header and no body, which
 * is what HEAD means and is the one case where Content-Length describes
 * bytes that are deliberately not sent. */
void http_response_finish(http_response_t *response, http_route_t route,
                          const char *content_type, bool head_only);

/* The next piece to write, at most 'max' bytes, never crossing the seam
 * between header and body. NULL when there is nothing left. The bytes are
 * not consumed: http_response_wrote() does that, and only after the write
 * was accepted. */
const char *http_response_chunk(const http_response_t *response, uint16_t max,
                                uint16_t *length);

void http_response_wrote(http_response_t *response, uint16_t length);
void http_response_acked(http_response_t *response, uint16_t length);

bool http_response_all_written(const http_response_t *response);
bool http_response_all_acked(const http_response_t *response);

/* ------------------------------------------------------------------------- */
/* Connections                                                               */
/* ------------------------------------------------------------------------- */

/*
 * A fixed table of slots, taken and released rather than allocated: there
 * is no malloc anywhere in this library and an HTTP server is no reason to
 * introduce one. A slot holds the request being read and the response being
 * written, so taking one is also the admission control - when they are all
 * busy there is nowhere to put a fourth request, and http_tcp.c refuses
 * the connection rather than accepting one it cannot answer.
 */
typedef struct {
    bool            in_use;
    http_request_t  request;
    http_response_t response;
    bool            answered;           /* the response has been built */
    bool            close_requested;    /* ipv4_tcp_close() has been called */
    uint32_t        opened_ms;
    uint32_t        active_ms;          /* last time anything happened */
    void           *transport;          /* the ipv4_tcp_connection_t *, opaque here */
} http_conn_t;

/* A free slot, or NULL when they are all busy. Zeroed, timestamped and
 * marked in use. */
http_conn_t *http_conn_acquire(uint32_t now_ms);

/* Give the slot back. Safe on a slot that is already free, which matters:
 * a transport can report an error for a connection that has already been
 * closed, and a release that insisted on being called once would turn that
 * into a corrupted table. */
void http_conn_release(http_conn_t *conn);

unsigned http_conn_in_use(void);
http_conn_t *http_conn_slot(unsigned index);

/* Has this connection been idle longer than it is allowed to be? A client
 * that opens a socket and sends nothing would otherwise hold a slot for
 * ever, and three of those would take the server out of service without
 * anything looking wrong. */
bool http_conn_is_idle(const http_conn_t *conn, uint32_t now_ms, uint32_t limit_ms);

/* Has it been open longer than any honest exchange takes? */
bool http_conn_is_older_than(const http_conn_t *conn, uint32_t now_ms, uint32_t limit_ms);

/* Everything forgotten. For the tests, and for a link that has gone: a
 * connection cannot survive the interface being taken down. */
void http_conn_reset_all(void);

/* ------------------------------------------------------------------------- */
/* Counters                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint32_t accepted;
    uint32_t refused;           /* no slot free */
    uint32_t requests;          /* complete requests answered */
    uint32_t pages;             /* ... of which 200s */
    uint32_t not_found;
    uint32_t not_allowed;
    uint32_t rejected_too_long; /* 414 and 431 together */
    uint32_t idle_closed;
    uint32_t peer_gone;         /* the far end vanished before we finished */
    uint32_t write_retries;     /* the send buffer was full */
    uint32_t bytes_sent;
    uint16_t largest_page;      /* largest body built, against HTTP_BODY_MAX */
    uint32_t truncated_pages;
} http_stats_t;

http_stats_t *http_stats(void);

/* Count a request against the route it was given. Here rather than in
 * main.c so that the counters cannot drift away from the routing: one
 * function decides the answer, one function counts it. */
void http_stats_count_route(http_route_t route);

#ifdef __cplusplus
}
#endif

#endif /* NCM_HTTP_SERVER_H */
