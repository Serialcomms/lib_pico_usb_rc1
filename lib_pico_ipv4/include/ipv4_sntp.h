/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_sntp.h
 *  \defgroup pico_ipv4_sntp pico_ipv4_sntp
 *  \ingroup pico_ipv4
 *
 * \brief SNTP client (RFC 5905 section 14; RFC 4330): the time, asked of one server, once for each call
 *
 * \code
 *   static void on_time(ipv4_sntp_result_t result, const ipv4_sntp_time_t *time, void *context) { ... }
 *
 *   ipv4_sntp_request(server_address, on_time, NULL);
 * \endcode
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

/*! \brief How a request ended
 *  \ingroup pico_ipv4_sntp
 */
typedef enum {
    IPV4_SNTP_OK,                       /*!< The time was given */
    IPV4_SNTP_UNSYNCHRONISED,           /*!< The server answered but does not know the time */
    IPV4_SNTP_REFUSED,                  /*!< Kiss code DENY or RSTR: send this server no more */
    IPV4_SNTP_RATE_LIMITED,             /*!< Kiss code RATE: ask this server less often from now on */
    IPV4_SNTP_TIMED_OUT,                /*!< No answer within PICO_IPV4_SNTP_TIMEOUT_MS */
} ipv4_sntp_result_t;

/*! \brief UTC at the moment of the callback
 *  \ingroup pico_ipv4_sntp
 *
 * The server's time moved on by half the round trip, less the time the
 * server took to answer.
 */
typedef struct {
    uint32_t unix_seconds;              /*!< Since 1970-01-01; good from 1968 to 2104 */
    uint16_t milliseconds;              /*!< Within the second */
    uint8_t stratum;                    /*!< 1: a reference clock; up to 15 */
    uint32_t round_trip_ms;             /*!< From the request being sent to its answer arriving */
} ipv4_sntp_time_t;

/*! \brief Called once in the async context when a request ends
 *  \ingroup pico_ipv4_sntp
 *
 * \param result How the request ended
 * \param time NULL unless result is IPV4_SNTP_OK; valid only during the call
 * \param context As given to ipv4_sntp_request()
 */
typedef void (*ipv4_sntp_callback_t)(ipv4_sntp_result_t result, const ipv4_sntp_time_t *time, void *context);

/*! \brief Ask a server for the time
 *  \ingroup pico_ipv4_sntp
 *
 * \param server The server's address
 * \param callback Called once with the answer or the failure; not NULL
 * \param context Passed to callback
 * \return false, and no callback, if a request is outstanding, no UDP port is free, callback is NULL or server is
 *         IPV4_ADDRESS_NONE
 */
bool ipv4_sntp_request(ipv4_address_t server, ipv4_sntp_callback_t callback, void *context);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_SNTP_H */
