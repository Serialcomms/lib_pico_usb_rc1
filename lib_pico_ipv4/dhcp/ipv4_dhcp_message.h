/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Internal: building and parsing DHCP messages (RFC 2131 section 2,
 * RFC 2132). No state.
 */

#ifndef PICO_IPV4_DHCP_MESSAGE_H
#define PICO_IPV4_DHCP_MESSAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "ipv4.h"

#define DHCP_SERVER_PORT                67
#define DHCP_CLIENT_PORT                68

/* Option 53 */
#define DHCP_DISCOVER                   1
#define DHCP_OFFER                      2
#define DHCP_REQUEST                    3
#define DHCP_DECLINE                    4
#define DHCP_ACK                        5
#define DHCP_NAK                        6

/* The longest message built: fixed part, cookie, and every option at its
 * longest */
#define DHCP_MESSAGE_MAX_BYTES          340

typedef struct {
    uint8_t type;                       /* DHCP_DISCOVER, DHCP_REQUEST or DHCP_DECLINE */
    uint32_t transaction;
    uint16_t seconds;                   /* since the client began */
    ipv4_address_t client_address;      /* ciaddr: only when renewing */
    ipv4_address_t requested_address;   /* option 50; none: omitted */
    ipv4_address_t server;              /* option 54; none: omitted */
    const char *hostname;               /* option 12; NULL: omitted. Never in a DECLINE. */
} dhcp_request_t;

/* Zero where the server sent no such option */
typedef struct {
    uint8_t type;
    ipv4_address_t address;             /* yiaddr */
    ipv4_address_t server;
    ipv4_address_t netmask;
    ipv4_address_t router;
    ipv4_address_t dns_server;
    uint32_t lease_seconds;
    uint32_t renewal_seconds;           /* T1 */
    uint32_t rebinding_seconds;         /* T2 */
} dhcp_reply_t;

/* Into buffer, of at least DHCP_MESSAGE_MAX_BYTES. Returns the length. */
uint16_t dhcp_message_build(uint8_t *buffer, const uint8_t *mac, const dhcp_request_t *request);

/* False unless data is a well-formed reply to this station's transaction */
bool dhcp_message_parse(const uint8_t *data, uint16_t len, const uint8_t *mac, uint32_t transaction,
                        dhcp_reply_t *reply);

#endif /* PICO_IPV4_DHCP_MESSAGE_H */
