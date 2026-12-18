/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "usb_ncm_telnet_options.h"
#include "usb_ncm_telnet_filter.h"

#include <stddef.h>

static uint32_t reply_with(uint8_t verb, uint8_t option, uint8_t reply[TELNET_REPLY_LENGTH]) {
    reply[0] = TELNET_IAC;
    reply[1] = verb;
    reply[2] = option;
    return TELNET_REPLY_LENGTH;
}

uint32_t telnet_options_offer(telnet_options_t *options, uint8_t offer[TELNET_OFFER_LENGTH]) {
    options->echo = true;
    options->sga = true;
    options->client_sga = false;
    options->echo_offered = true;
    options->sga_offered = true;

    reply_with(TELNET_WILL, TELNET_OPTION_ECHO, offer);
    reply_with(TELNET_WILL, TELNET_OPTION_SGA, offer + TELNET_REPLY_LENGTH);
    return TELNET_OFFER_LENGTH;
}

/* Which of the device's own options a code names, or NULL if not one */
static bool *own_option(telnet_options_t *options, uint8_t option) {
    switch (option) {
        case TELNET_OPTION_ECHO:
            return &options->echo;
        case TELNET_OPTION_SGA:
            return &options->sga;
        default:
            return NULL;
    }
}

/* The client asks the device to start (DO) or stop (DONT) an option */
static uint32_t answer_do(telnet_options_t *options, bool enable, uint8_t option,
                          uint8_t reply[TELNET_REPLY_LENGTH]) {
    bool *state = own_option(options, option);
    bool *offered = (option == TELNET_OPTION_ECHO) ? &options->echo_offered : &options->sga_offered;

    if (state == NULL) {
        return enable ? reply_with(TELNET_WONT, option, reply) : 0;
    }

    /* The answer to the device's own offer: accepted or refused, it is
     * settled, and owes no reply (RFC 1143, WANTYES) */
    if (*offered) {
        *offered = false;
        *state = enable;
        return 0;
    }

    if (*state == enable) {
        return 0;                       /* already so: no reply */
    }

    *state = enable;
    return reply_with(enable ? TELNET_WILL : TELNET_WONT, option, reply);
}

/* The client offers to start (WILL) or stops (WONT) an option of its own.
 * Only its suppressing go-aheads is welcome. */
static uint32_t answer_will(telnet_options_t *options, bool enable, uint8_t option,
                            uint8_t reply[TELNET_REPLY_LENGTH]) {
    if (option != TELNET_OPTION_SGA) {
        return enable ? reply_with(TELNET_DONT, option, reply) : 0;
    }

    if (options->client_sga == enable) {
        return 0;
    }

    options->client_sga = enable;
    return reply_with(enable ? TELNET_DO : TELNET_DONT, option, reply);
}

uint32_t telnet_options_answer(telnet_options_t *options, uint8_t verb, uint8_t option,
                               uint8_t reply[TELNET_REPLY_LENGTH]) {
    switch (verb) {
        case TELNET_DO:
            return answer_do(options, true, option, reply);
        case TELNET_DONT:
            return answer_do(options, false, option, reply);
        case TELNET_WILL:
            return answer_will(options, true, option, reply);
        case TELNET_WONT:
            return answer_will(options, false, option, reply);
        default:
            return 0;
    }
}
