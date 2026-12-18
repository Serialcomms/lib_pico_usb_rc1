/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * DHCP message format: the BOOTP fixed part (RFC 951 as amended by
 * RFC 2131), the magic cookie, and options (RFC 2132).
 */

#include <string.h>

#include "ipv4_dhcp_message.h"
#include "ipv4_internal.h"

#define BOOTP_OP_OFFSET                 0
#define BOOTP_HTYPE_OFFSET              1
#define BOOTP_HLEN_OFFSET               2
#define BOOTP_XID_OFFSET                4
#define BOOTP_SECS_OFFSET               8
#define BOOTP_CIADDR_OFFSET             12
#define BOOTP_YIADDR_OFFSET             16
#define BOOTP_CHADDR_OFFSET             28
#define BOOTP_SNAME_OFFSET              44
#define BOOTP_SNAME_BYTES               64
#define BOOTP_FILE_OFFSET               108
#define BOOTP_FILE_BYTES                128
#define BOOTP_COOKIE_OFFSET             236
#define BOOTP_OPTIONS_OFFSET            240

#define BOOTP_OP_REQUEST                1
#define BOOTP_OP_REPLY                  2
#define BOOTP_HTYPE_ETHERNET            1
#define BOOTP_COOKIE                    0x63825363u

/* A BOOTP relay or server may drop anything shorter (RFC 1542 section 2.1) */
#define BOOTP_MINIMUM_BYTES             300

#define OPTION_PAD                      0
#define OPTION_SUBNET_MASK              1
#define OPTION_ROUTER                   3
#define OPTION_DNS_SERVER               6
#define OPTION_HOSTNAME                 12
#define OPTION_REQUESTED_ADDRESS        50
#define OPTION_LEASE_TIME               51
#define OPTION_OVERLOAD                 52
#define OPTION_MESSAGE_TYPE             53
#define OPTION_SERVER_IDENTIFIER        54
#define OPTION_PARAMETER_REQUEST        55
#define OPTION_MAXIMUM_MESSAGE_SIZE     57
#define OPTION_RENEWAL_TIME             58
#define OPTION_REBINDING_TIME           59
#define OPTION_END                      255

#define OVERLOAD_FILE                   0x01
#define OVERLOAD_SNAME                  0x02

#define HOSTNAME_MAX_BYTES              63

/* The largest DHCP message accepted, as an IP datagram: the minimum every
 * host must take (RFC 2131 section 2), and all this client needs */
#define MAXIMUM_MESSAGE_SIZE            576

/* ------------------------------------------------------------------------- */
/* Building                                                                  */
/* ------------------------------------------------------------------------- */

static uint8_t *put_option(uint8_t *at, uint8_t code, const void *value, uint8_t len) {
    at[0] = code;
    at[1] = len;
    memcpy(at + 2, value, len);

    return at + 2 + len;
}

static uint8_t *put_address_option(uint8_t *at, uint8_t code, ipv4_address_t address) {
    uint8_t value[4];

    ipv4_write_u32(value, address);
    return put_option(at, code, value, sizeof(value));
}

static uint8_t *put_hostname_option(uint8_t *at, const char *hostname) {
    size_t len = strlen(hostname);

    if (len > HOSTNAME_MAX_BYTES) {
        len = HOSTNAME_MAX_BYTES;
    }

    return len == 0 ? at : put_option(at, OPTION_HOSTNAME, hostname, (uint8_t) len);
}

static void put_fixed_part(uint8_t *message, const uint8_t *mac, const dhcp_request_t *request) {
    memset(message, 0, BOOTP_OPTIONS_OFFSET);

    message[BOOTP_OP_OFFSET] = BOOTP_OP_REQUEST;
    message[BOOTP_HTYPE_OFFSET] = BOOTP_HTYPE_ETHERNET;
    message[BOOTP_HLEN_OFFSET] = IPV4_MAC_ADDRESS_BYTES;
    ipv4_write_u32(message + BOOTP_XID_OFFSET, request->transaction);
    ipv4_write_u16(message + BOOTP_SECS_OFFSET, request->seconds);
    ipv4_write_u32(message + BOOTP_CIADDR_OFFSET, request->client_address);
    memcpy(message + BOOTP_CHADDR_OFFSET, mac, IPV4_MAC_ADDRESS_BYTES);
    ipv4_write_u32(message + BOOTP_COOKIE_OFFSET, BOOTP_COOKIE);
}

/* What the client can take and wants: not allowed in a DECLINE
 * (RFC 2131 table 5) */
static uint8_t *put_client_options(uint8_t *at, const dhcp_request_t *request) {
    static const uint8_t wanted[] = { OPTION_SUBNET_MASK, OPTION_ROUTER, OPTION_DNS_SERVER };
    static const uint8_t maximum_size[] = { MAXIMUM_MESSAGE_SIZE >> 8, MAXIMUM_MESSAGE_SIZE & 0xFF };

    at = put_option(at, OPTION_MAXIMUM_MESSAGE_SIZE, maximum_size, sizeof(maximum_size));

    if (request->hostname != NULL) {
        at = put_hostname_option(at, request->hostname);
    }

    return put_option(at, OPTION_PARAMETER_REQUEST, wanted, sizeof(wanted));
}

static uint8_t *put_options(uint8_t *at, const dhcp_request_t *request) {
    at = put_option(at, OPTION_MESSAGE_TYPE, &request->type, 1);

    if (request->requested_address != IPV4_ADDRESS_NONE) {
        at = put_address_option(at, OPTION_REQUESTED_ADDRESS, request->requested_address);
    }

    if (request->server != IPV4_ADDRESS_NONE) {
        at = put_address_option(at, OPTION_SERVER_IDENTIFIER, request->server);
    }

    if (request->type != DHCP_DECLINE) {
        at = put_client_options(at, request);
    }

    *at++ = OPTION_END;

    return at;
}

static uint16_t pad_to_minimum(uint8_t *message, uint16_t len) {
    if (len >= BOOTP_MINIMUM_BYTES) {
        return len;
    }

    memset(message + len, OPTION_PAD, (size_t) (BOOTP_MINIMUM_BYTES - len));
    return BOOTP_MINIMUM_BYTES;
}

uint16_t dhcp_message_build(uint8_t *buffer, const uint8_t *mac, const dhcp_request_t *request) {
    uint8_t *end;

    put_fixed_part(buffer, mac, request);
    end = put_options(buffer + BOOTP_OPTIONS_OFFSET, request);

    return pad_to_minimum(buffer, (uint16_t) (end - buffer));
}

/* ------------------------------------------------------------------------- */
/* Parsing                                                                   */
/* ------------------------------------------------------------------------- */

static bool is_reply_to(const uint8_t *message, uint16_t len, const uint8_t *mac, uint32_t transaction) {
    return len >= BOOTP_OPTIONS_OFFSET
           && message[BOOTP_OP_OFFSET] == BOOTP_OP_REPLY
           && message[BOOTP_HTYPE_OFFSET] == BOOTP_HTYPE_ETHERNET
           && message[BOOTP_HLEN_OFFSET] == IPV4_MAC_ADDRESS_BYTES
           && ipv4_read_u32(message + BOOTP_XID_OFFSET) == transaction
           && memcmp(message + BOOTP_CHADDR_OFFSET, mac, IPV4_MAC_ADDRESS_BYTES) == 0
           && ipv4_read_u32(message + BOOTP_COOKIE_OFFSET) == BOOTP_COOKIE;
}

static void take_first(uint32_t *field, const uint8_t *value) {
    if (*field == 0) {
        *field = ipv4_read_u32(value);
    }
}

/* Router and DNS options are lists: the first entry is taken. An option
 * given more than once is one value in pieces (RFC 3396), of which the
 * first piece holds the first entry. */
static void take_option(uint8_t code, const uint8_t *value, uint8_t len, dhcp_reply_t *reply, uint8_t *overload) {
    if (len >= 1 && code == OPTION_MESSAGE_TYPE) {
        reply->type = value[0];
    } else if (len >= 1 && code == OPTION_OVERLOAD) {
        *overload = value[0];
    }

    if (len < 4) {
        return;
    }

    switch (code) {
        case OPTION_SUBNET_MASK:       take_first(&reply->netmask, value);         break;
        case OPTION_ROUTER:            take_first(&reply->router, value);          break;
        case OPTION_DNS_SERVER:        take_first(&reply->dns_server, value);      break;
        case OPTION_SERVER_IDENTIFIER: take_first(&reply->server, value);          break;
        case OPTION_LEASE_TIME:        take_first(&reply->lease_seconds, value);   break;
        case OPTION_RENEWAL_TIME:      take_first(&reply->renewal_seconds, value); break;
        case OPTION_REBINDING_TIME:    take_first(&reply->rebinding_seconds, value);break;
        default:                                                              break;
    }
}

/* False if an option runs past the end of its field */
static bool parse_options(const uint8_t *field, uint16_t field_len, dhcp_reply_t *reply, uint8_t *overload) {
    uint16_t at = 0;

    while (at < field_len && field[at] != OPTION_END) {
        uint8_t option_len;

        if (field[at] == OPTION_PAD) {
            at++;
            continue;
        }

        if (at + 2 > field_len) {
            return false;
        }

        option_len = field[at + 1];

        if (at + 2 + option_len > field_len) {
            return false;
        }

        take_option(field[at], field + at + 2, option_len, reply, overload);
        at = (uint16_t) (at + 2 + option_len);
    }

    return true;
}

/* A server short of room continues its options in the file and sname
 * fields, and says so with the overload option (RFC 2131 section 4.1) */
static bool parse_overloaded_fields(const uint8_t *message, uint8_t overload, dhcp_reply_t *reply) {
    uint8_t ignored = 0;

    if ((overload & OVERLOAD_FILE) != 0
        && !parse_options(message + BOOTP_FILE_OFFSET, BOOTP_FILE_BYTES, reply, &ignored)) {
        return false;
    }

    if ((overload & OVERLOAD_SNAME) != 0
        && !parse_options(message + BOOTP_SNAME_OFFSET, BOOTP_SNAME_BYTES, reply, &ignored)) {
        return false;
    }

    return true;
}

bool dhcp_message_parse(const uint8_t *data, uint16_t len, const uint8_t *mac, uint32_t transaction,
                        dhcp_reply_t *reply) {
    uint8_t overload = 0;

    if (!is_reply_to(data, len, mac, transaction)) {
        return false;
    }

    memset(reply, 0, sizeof(*reply));
    reply->address = ipv4_read_u32(data + BOOTP_YIADDR_OFFSET);

    return parse_options(data + BOOTP_OPTIONS_OFFSET, (uint16_t) (len - BOOTP_OPTIONS_OFFSET), reply, &overload)
           && parse_overloaded_fields(data, overload, reply)
           && reply->type != 0;
}
