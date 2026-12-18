/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "usb_ncm_telnet_filter.h"

#define ASCII_CR        13
#define ASCII_NUL       0

static int after_iac(telnet_filter_t *filter, uint8_t byte) {
    if (byte == TELNET_IAC) {
        filter->state = TELNET_FILTER_DATA;
        return TELNET_IAC;              /* escaped 0xFF */
    }

    if (byte >= TELNET_WILL && byte <= TELNET_DONT) {
        filter->state = TELNET_FILTER_VERB;
        filter->verb = byte;
    } else if (byte == TELNET_SB) {
        filter->state = TELNET_FILTER_SB;
    } else {
        filter->state = TELNET_FILTER_DATA;     /* a two-byte command */
    }

    return TELNET_FILTER_DROPPED;
}

static int in_data(telnet_filter_t *filter, uint8_t byte) {
    if (byte == TELNET_IAC) {
        filter->state = TELNET_FILTER_IAC;
        return TELNET_FILTER_DROPPED;
    }

    filter->state = (byte == ASCII_CR) ? TELNET_FILTER_CR : TELNET_FILTER_DATA;
    return byte;
}

int telnet_filter_byte(telnet_filter_t *filter, uint8_t byte) {
    switch (filter->state) {
        case TELNET_FILTER_CR:
            if (byte == ASCII_NUL) {
                filter->state = TELNET_FILTER_DATA;
                return TELNET_FILTER_DROPPED;
            }
            return in_data(filter, byte);

        case TELNET_FILTER_IAC:
            return after_iac(filter, byte);

        case TELNET_FILTER_VERB:
            filter->state = TELNET_FILTER_DATA;
            filter->option = byte;
            return TELNET_FILTER_OPTION;

        case TELNET_FILTER_SB:
            if (byte == TELNET_IAC) {
                filter->state = TELNET_FILTER_SB_IAC;
            }
            return TELNET_FILTER_DROPPED;

        case TELNET_FILTER_SB_IAC:
            filter->state = (byte == TELNET_SE) ? TELNET_FILTER_DATA : TELNET_FILTER_SB;
            return TELNET_FILTER_DROPPED;

        case TELNET_FILTER_DATA:
        default:
            return in_data(filter, byte);
    }
}
