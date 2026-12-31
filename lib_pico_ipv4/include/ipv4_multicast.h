/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_multicast.h
 *  \defgroup pico_ipv4_multicast pico_ipv4_multicast
 *  \ingroup pico_ipv4
 *
 * \brief Multicast group membership (RFC 1112 level 2) with IGMPv2 (RFC 2236)
 *
 * Sending to a group needs none of this: ipv4_output_send() and
 * ipv4_udp_send() take a group address as they take any other. Receiving
 * needs the group joined: the stack then accepts packets addressed to it,
 * delivering them marked as broadcast, and reports the membership to the
 * link's multicast routers and snooping switches.
 *
 * Async context only; thread code takes the context's lock around a call.
 */

#ifndef PICO_IPV4_MULTICAST_H
#define PICO_IPV4_MULTICAST_H

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief Join a multicast group, to receive packets addressed to it
 *  \ingroup pico_ipv4_multicast
 *
 * Joins are counted: a group joined twice is left by the second
 * ipv4_multicast_leave(). Call after ipv4_init(), which forgets every group.
 *
 * \param group The group's address
 * \return false if group is not a multicast address, is 224.0.0.1 (every host is a member), or
 *         PICO_IPV4_MULTICAST_GROUPS are joined already
 */
bool ipv4_multicast_join(ipv4_address_t group);

/*! \brief Undo one ipv4_multicast_join() of a group
 *  \ingroup pico_ipv4_multicast
 *
 * The group is left, and an IGMP Leave sent, when its last join is undone. A group that is not joined is ignored.
 *
 * \param group The group's address
 */
void ipv4_multicast_leave(ipv4_address_t group);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_MULTICAST_H */
