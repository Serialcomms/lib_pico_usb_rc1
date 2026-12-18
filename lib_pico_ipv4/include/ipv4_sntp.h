/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SNTP client (RFC 5905 section 14; RFC 4330): the time, asked of one
 * server, once for each call.
 *
 *   static void on_time(ipv4_sntp_result_t result, const ipv4_sntp_time_t *time, void *context) { ... }
 *
 *   ipv4_sntp_request(server_address, on_time, NULL);
 *
 * One request is sent and the callback made once, from the stack's async
 * context, with the answer or after PICO_IPV4_SNTP_TIMEOUT_MS. There is no
 * clock here and no periodic polling: the application notes the time
 * against its own clock and asks again when it wants to. For a public
 * server that should be rarely, with the wait growing after each failure
 * (RFC 4330 section 10).
 *
 * Requests leave at least PICO_IPV4_SNTP_MIN_INTERVAL_MS (16 s, RFC
 * 5905's least poll interval; RFC 4330 forbids less than 15 s) apart, whichever server they are for: one made
 * sooner is held until then, and its timeout runs from when it is sent.
 *
 * Async context only; thread code takes the context's lock around a call.
 */

#ifndef PICO_IPV4_SNTP_H
#define PICO_IPV4_SNTP_H

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    IPV4_SNTP_OK,
    IPV4_SNTP_UNSYNCHRONISED,           /* the server answered but does not know the time */
    IPV4_SNTP_REFUSED,                  /* kiss code DENY or RSTR: send this server no more */
    IPV4_SNTP_RATE_LIMITED,             /* kiss code RATE: ask this server less often from now on */
    IPV4_SNTP_TIMED_OUT,
} ipv4_sntp_result_t;

/* UTC at the moment of the callback: the server's time moved on by half
 * the round trip, less the time the server took to answer */
typedef struct {
    uint32_t unix_seconds;              /* since 1970-01-01; good from 1968 to 2104 */
    uint16_t milliseconds;
    uint8_t stratum;                    /* 1: a reference clock; up to 15 */
    uint32_t round_trip_ms;
} ipv4_sntp_time_t;

/* time is NULL unless result is IPV4_SNTP_OK */
typedef void (*ipv4_sntp_callback_t)(ipv4_sntp_result_t result, const ipv4_sntp_time_t *time, void *context);

/* False, and no callback, if a request is outstanding or no UDP port is
 * free */
bool ipv4_sntp_request(ipv4_address_t server, ipv4_sntp_callback_t callback, void *context);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_SNTP_H */
