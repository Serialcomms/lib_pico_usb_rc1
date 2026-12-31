/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_dhcp.h
 *  \defgroup pico_ipv4_dhcp pico_ipv4_dhcp
 *  \ingroup pico_ipv4
 *
 * \brief DHCP client (RFC 2131, RFC 2132)
 *
 * Obtains the stack's address, netmask and gateway whenever the link comes
 * up, renews the lease, and withdraws the addresses when the lease is lost
 * or the link goes down. Driven by received datagrams and one at-time
 * worker in the stack's async context: nothing to poll.
 *
 * A newly leased address is probed for with ARP before it is used, which
 * takes PICO_IPV4_DHCP_PROBE_WAIT_MS, and declined if another station has
 * it.
 *
 * Addresses given in ipv4_config_t are replaced; leave them zero.
 */

#ifndef PICO_IPV4_DHCP_H
#define PICO_IPV4_DHCP_H

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief What the server leased, read with ipv4_dhcp_lease()
 *  \ingroup pico_ipv4_dhcp
 */
typedef struct {
    ipv4_address_t address;
    ipv4_address_t netmask;
    ipv4_address_t gateway;             /*!< IPV4_ADDRESS_NONE if the server named none */
    ipv4_address_t dns_server;          /*!< IPV4_ADDRESS_NONE if the server named none */
    ipv4_address_t server;              /*!< The DHCP server */
    uint32_t lease_seconds;             /*!< IPV4_DHCP_LEASE_INFINITE: never expires */
} ipv4_dhcp_lease_t;

#define IPV4_DHCP_LEASE_INFINITE        0xFFFFFFFFu     /*!< lease_seconds of a lease that never expires */

/*! \brief What ipv4_dhcp_start() is given: hostname and callback
 *  \ingroup pico_ipv4_dhcp
 */
typedef struct {
    /*! Sent to the server, which may show it in its lease table or register
     * it in DNS. At most 63 characters are used. May be NULL. Not copied:
     * must stay valid. */
    const char *hostname;

    /*! The stack has gained (true) or lost (false) its address. Runs in the
     * async context. May be NULL. */
    void (*changed)(bool bound, void *context);

    void *callback_context;             /*!< Passed to changed */
} ipv4_dhcp_config_t;

/*! \brief Start the DHCP client
 *  \ingroup pico_ipv4_dhcp
 *
 * After ipv4_init(), from thread code. The first DISCOVER goes out when the
 * link is up. An address given to ipv4_init() or ipv4_set_addresses() is
 * withdrawn. The changed callback may stop or restart the client.
 *
 * \param config Hostname and callback. May be NULL
 * \return false if no UDP port could be bound, or ipv4_init() has not been called
 */
bool ipv4_dhcp_start(const ipv4_dhcp_config_t *config);

/*! \brief Stop the DHCP client
 *  \ingroup pico_ipv4_dhcp
 *
 * Withdraws the addresses. The lease is not released to the server.
 */
void ipv4_dhcp_stop(void);

/*! \brief Whether the client holds a lease
 *  \ingroup pico_ipv4_dhcp
 *
 * \return true while the client is running and the stack has its address from a lease
 */
bool ipv4_dhcp_bound(void);

/*! \brief The current lease
 *  \ingroup pico_ipv4_dhcp
 *
 * Meaningful while bound. Read it in the changed callback, or with the
 * context's lock held.
 *
 * \return The lease; never NULL
 */
const ipv4_dhcp_lease_t *ipv4_dhcp_lease(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_DHCP_H */
