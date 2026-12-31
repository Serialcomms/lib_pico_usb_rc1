/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_dns.h
 *  \defgroup pico_ipv4_dns pico_ipv4_dns
 *  \ingroup pico_ipv4
 *
 * \brief DNS stub resolver (RFC 1034 section 5.3.1, RFC 1035)
 *
 * A name to one IPv4 address, asked of one recursive server over UDP.
 *
 * \code
 *   static void on_resolved(ipv4_dns_result_t result, ipv4_address_t address, void *context) { ... }
 *
 *   ipv4_dns_set_server(ipv4_dhcp_lease()->dns_server);
 *   ipv4_dns_resolve("pool.ntp.org", on_resolved, NULL);
 * \endcode
 *
 * A question is sent up to three times, 1 s, 2 s and 4 s apart, and the
 * callback made once, from the stack's async context. Nothing is cached:
 * the application keeps the address for as long as it sees fit.
 *
 * Async context only; thread code takes the context's lock around a call.
 */

#ifndef PICO_IPV4_DNS_H
#define PICO_IPV4_DNS_H

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief How a question ended
 *  \ingroup pico_ipv4_dns
 */
typedef enum {
    IPV4_DNS_FOUND,                     /*!< The name has the address given */
    IPV4_DNS_NO_SUCH_NAME,              /*!< The name does not exist, or has no IPv4 address */
    IPV4_DNS_FAILED,                    /*!< The server could not or would not answer */
    IPV4_DNS_TIMED_OUT,                 /*!< No answer to any of the sends */
} ipv4_dns_result_t;

/*! \brief Called once, in the async context, with the answer to ipv4_dns_resolve()
 *  \ingroup pico_ipv4_dns
 *
 * Another name may be asked for from here. A question still outstanding
 * when ipv4_init() is called again is answered IPV4_DNS_FAILED from within
 * it.
 *
 * \param result How the question ended
 * \param address The name's address; IPV4_ADDRESS_NONE unless result is IPV4_DNS_FOUND
 * \param context As given to ipv4_dns_resolve()
 */
typedef void (*ipv4_dns_callback_t)(ipv4_dns_result_t result, ipv4_address_t address, void *context);

/*! \brief Set the server to ask
 *  \ingroup pico_ipv4_dns
 *
 * Questions already outstanding stay with the server they were sent to.
 *
 * \param server The recursive server's address, or IPV4_ADDRESS_NONE for none
 */
void ipv4_dns_set_server(ipv4_address_t server);

/*! \brief The server being asked
 *  \ingroup pico_ipv4_dns
 *
 * \return The address last given to ipv4_dns_set_server(), or IPV4_ADDRESS_NONE if none is set
 */
ipv4_address_t ipv4_dns_server(void);

/*! \brief Ask for a name's IPv4 address
 *  \ingroup pico_ipv4_dns
 *
 * \param name The name, as a string; it is copied
 * \param callback Called once with the answer; not NULL
 * \param context Passed to callback
 * \return false, and no callback, if no server is set, the name is malformed or longer than
 *         PICO_IPV4_DNS_NAME_BYTES allows, callback is NULL, PICO_IPV4_DNS_QUERIES are outstanding, or no UDP
 *         port is free
 */
bool ipv4_dns_resolve(const char *name, ipv4_dns_callback_t callback, void *context);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_DNS_H */
