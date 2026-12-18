/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Separates telnet commands from incoming bytes (RFC 854), one byte at a
 * time, so that a client's option negotiation does not end up in the
 * console's input. IAC IAC is a literal 0xFF; a NUL after CR is the
 * protocol's way of sending a bare CR, and is dropped. A completed option
 * command (IAC WILL / WONT / DO / DONT <option>) is reported, for the
 * negotiation in usb_ncm_telnet_options.h to answer. Kept apart from the
 * TCP code so the host tests can exercise it without the IP stack.
 */

#ifndef USB_NCM_TELNET_FILTER_H
#define USB_NCM_TELNET_FILTER_H

#include <stdint.h>

#define TELNET_IAC              255
#define TELNET_DONT             254
#define TELNET_DO               253
#define TELNET_WONT             252
#define TELNET_WILL             251
#define TELNET_SB               250
#define TELNET_SE               240

#define TELNET_OPTION_ECHO      1
#define TELNET_OPTION_SGA       3       /* suppress go-ahead */

/* telnet_filter_byte() results other than a data byte */
#define TELNET_FILTER_DROPPED   (-1)    /* part of a command */
#define TELNET_FILTER_OPTION    (-2)    /* an option command ended: see verb and option */

typedef enum {
    TELNET_FILTER_DATA = 0,
    TELNET_FILTER_CR,           /* after a CR */
    TELNET_FILTER_IAC,          /* after IAC */
    TELNET_FILTER_VERB,         /* after IAC WILL / WONT / DO / DONT */
    TELNET_FILTER_SB,           /* inside IAC SB ... IAC SE */
    TELNET_FILTER_SB_IAC,       /* IAC inside a subnegotiation */
} telnet_filter_state_t;

typedef struct {
    telnet_filter_state_t state;
    uint8_t verb;               /* valid after TELNET_FILTER_OPTION */
    uint8_t option;
} telnet_filter_t;

/* The byte to keep, TELNET_FILTER_DROPPED or TELNET_FILTER_OPTION */
int telnet_filter_byte(telnet_filter_t *filter, uint8_t byte);

#endif
