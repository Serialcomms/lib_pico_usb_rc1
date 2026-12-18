/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Pico SDK stdio driver on top of the network console.
 *
 * Output never waits: usb_ncm_telnet_write() queues it and marks the
 * console's worker pending in the IP stack's async context, which sends
 * it. There is nothing for a flush to do.
 *
 * A blocking read such as getchar() loops on in_chars() until input
 * arrives. The stack runs in its async context, so input arrives while the
 * caller waits, on either core. Not from inside the async context itself
 * (a TCP or timer callback): the input could never be delivered there.
 */

#include "usb_ncm_telnet.h"

#include "pico/stdio.h"
#include "pico/stdio/driver.h"

static bool stdio_bound;

static void telnet_out_chars(const char *buf, int len) {
    if (len > 0) {
        usb_ncm_telnet_write((const uint8_t *) buf, (uint32_t) len);
    }
}

static int telnet_in_chars(char *buf, int len) {
    uint32_t count;

    if (len <= 0) {
        return PICO_ERROR_NO_DATA;
    }

    count = usb_ncm_telnet_read((uint8_t *) buf, (uint32_t) len);

    return count > 0 ? (int) count : PICO_ERROR_NO_DATA;
}

static stdio_driver_t telnet_stdio_driver = {
    .out_chars = telnet_out_chars,
    .in_chars = telnet_in_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = PICO_STDIO_DEFAULT_CRLF,
#endif
};

bool usb_ncm_telnet_stdio_init(void) {
    if (stdio_bound) {
        return false;
    }

    stdio_bound = true;
    stdio_set_driver_enabled(&telnet_stdio_driver, true);
    return true;
}
