/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * DNS stub resolver (RFC 1034 section 5.3.1, RFC 1035): a name to one IPv4
 * address, asked of one recursive server over UDP.
 *
 *   static void on_resolved(ipv4_dns_result_t result, ipv4_address_t address, void *context) { ... }
 *
 *   ipv4_dns_set_server(ipv4_dhcp_lease()->dns_server);
 *   ipv4_dns_resolve("pool.ntp.org", on_resolved, NULL);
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

typedef enum {
    IPV4_DNS_FOUND,
    IPV4_DNS_NO_SUCH_NAME,              /* the name does not exist, or has no IPv4 address */
    IPV4_DNS_FAILED,                    /* the server could not or would not answer */
    IPV4_DNS_TIMED_OUT,
} ipv4_dns_result_t;

/* address is IPV4_ADDRESS_NONE unless result is IPV4_DNS_FOUND. Another
 * name may be asked for from here. A question still outstanding when
 * ipv4_init() is called again is answered IPV4_DNS_FAILED from within it. */
typedef void (*ipv4_dns_callback_t)(ipv4_dns_result_t result, ipv4_address_t address, void *context);

/* The server to ask. Questions already outstanding stay with the server
 * they were sent to. */
void ipv4_dns_set_server(ipv4_address_t server);
ipv4_address_t ipv4_dns_server(void);

/* False, and no callback, if no server is set, the name is malformed or
 * longer than PICO_IPV4_DNS_NAME_BYTES allows, PICO_IPV4_DNS_QUERIES are
 * outstanding, or no UDP port is free. The name is copied. */
bool ipv4_dns_resolve(const char *name, ipv4_dns_callback_t callback, void *context);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_DNS_H */
