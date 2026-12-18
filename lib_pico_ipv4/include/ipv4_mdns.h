/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Multicast DNS responder (RFC 6762) for one name: "<hostname>.local"
 * answers with this host's address, so the device is found by name on a
 * link with no DNS server.
 *
 *   static const ipv4_mdns_config_t mdns_config = { .hostname = "pico" };
 *
 *   ipv4_mdns_start(&mdns_config);          // then: ping pico.local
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

typedef struct {
    /* One label, without ".local": 1 to 63 octets, no dots. Copied. */
    const char *hostname;

    /* Another host answers to the name. In the stack's async context. */
    void (*conflict)(void *context);
    void *callback_context;
} ipv4_mdns_config_t;

/* False if already started, the hostname is not one label, or no UDP port
 * or multicast group is free. After ipv4_init(). */
bool ipv4_mdns_start(const ipv4_mdns_config_t *config);

/* Withdraws the name, if it had been announced */
void ipv4_mdns_stop(void);

/* The name has been probed for and is being answered for */
bool ipv4_mdns_responding(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_MDNS_H */
