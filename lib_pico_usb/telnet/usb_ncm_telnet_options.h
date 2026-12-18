/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Telnet option negotiation (RFC 854, 857, 858), as small as a console
 * allows. On connecting the device offers ECHO and SUPPRESS-GO-AHEAD: with
 * both, a client sends each key as it is pressed and stops echoing
 * locally, so the session behaves like a serial terminal. The device does
 * not echo for the application; like a serial port, that is the
 * application's choice.
 *
 * Every other option is refused. A reply is sent only when a request
 * would change an option's state, never to confirm the state it is
 * already in, which is what keeps two sides from answering each other for
 * ever. Kept apart from the TCP code so the host tests can exercise it
 * without the IP stack.
 */

#ifndef USB_NCM_TELNET_OPTIONS_H
#define USB_NCM_TELNET_OPTIONS_H

#include <stdbool.h>
#include <stdint.h>

#define TELNET_OFFER_LENGTH     6
#define TELNET_REPLY_LENGTH     3

typedef struct {
    bool echo;                  /* the device does the echoing (WILL ECHO) */
    bool sga;                   /* the device sends no go-aheads (WILL SGA) */
    bool client_sga;            /* the client sends no go-aheads (DO SGA) */

    /* The opening offer's WILL is waiting for its answer (RFC 1143's
     * WANTYES). The client's DO or DONT is then that answer, and gets none
     * of its own - a refusal must not be answered with WONT. */
    bool echo_offered;
    bool sga_offered;
} telnet_options_t;

/* The opening offer, IAC WILL ECHO IAC WILL SGA, and the state it assumes */
uint32_t telnet_options_offer(telnet_options_t *options, uint8_t offer[TELNET_OFFER_LENGTH]);

/* The reply to IAC <verb> <option>, if one is owed: returns its length,
 * TELNET_REPLY_LENGTH or 0 */
uint32_t telnet_options_answer(telnet_options_t *options, uint8_t verb, uint8_t option,
                               uint8_t reply[TELNET_REPLY_LENGTH]);

#endif
