/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_mdns.h
 *  \defgroup pico_ipv4_mdns pico_ipv4_mdns
 *  \ingroup pico_ipv4
 *
 * \brief Multicast DNS responder (RFC 6762) for one name
 *
 * "<hostname>.local" answers with this host's address, so the device is
 * found by name on a link with no DNS server.
 *
 * \code
 *   static const ipv4_mdns_config_t mdns_config = { .hostname = "pico" };
 *
 *   ipv4_mdns_start(&mdns_config);          // then: ping pico.local
 * \endcode
 *
 * The name is probed for, announced, and defended, each time the link
 * comes up or this host's address changes. If another host has it the
 * responder goes quiet and says so: stop it and start it with another
 * name.
 *
 * It holds UDP port 5353 and a multicast group (224.0.0.251).
 *
 * Async context only; thread code takes the context's lock around a call.
 */

#ifndef PICO_IPV4_MDNS_H
#define PICO_IPV4_MDNS_H

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief What ipv4_mdns_start() is given: name and callback
 *  \ingroup pico_ipv4_mdns
 */
typedef struct {
    /*! One label, without ".local": 1 to 63 octets, no dots. Copied. */
    const char *hostname;

    /*! Another host answers to the name. In the stack's async context. May
     * be NULL. */
    void (*conflict)(void *context);
    void *callback_context;             /*!< Passed to conflict */
} ipv4_mdns_config_t;

/*! \brief Start answering for a name
 *  \ingroup pico_ipv4_mdns
 *
 * After ipv4_init().
 *
 * \param config Name and callback
 * \return false if already started, config is NULL, the hostname is not one label, or no UDP port or multicast
 *         group is free
 */
bool ipv4_mdns_start(const ipv4_mdns_config_t *config);

/*! \brief Stop the responder
 *  \ingroup pico_ipv4_mdns
 *
 * Withdraws the name, if it had been announced.
 */
void ipv4_mdns_stop(void);

/*! \brief Whether the name is being answered for
 *  \ingroup pico_ipv4_mdns
 *
 * \return true once the name has been probed for and is being answered for
 */
bool ipv4_mdns_responding(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_MDNS_H */
