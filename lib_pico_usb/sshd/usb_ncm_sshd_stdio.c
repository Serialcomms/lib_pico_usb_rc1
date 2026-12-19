/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Pico SDK stdio driver on top of the SSH console. Output never waits.
 * A flush, and a read that finds nothing, move console data themselves
 * (sshd_poll_console()), but only on the poll's core, outside interrupts
 * (so never from the IP stack's async context), and not from inside a
 * poll already: otherwise the input a read waits for could never arrive.
 * Accepting a connection, its key exchange and login are left to
 * usb_ncm_sshd_poll(), which the application calls from its own loop.
 */

#include "usb_ncm_sshd.h"
#include "sshd_internal.h"

#include "pico/stdio.h"
#include "pico/stdio/driver.h"

static bool stdio_bound;
static bool polling;

static void poll_network_if_safe(void) {
    if (polling || !sshd_on_poll_context()) {
        return;
    }

    polling = true;
    sshd_poll_console();
    polling = false;
}

static void sshd_out_chars(const char *buf, int len) {
    if (len > 0) {
        usb_ncm_sshd_write((const uint8_t *) buf, (uint32_t) len);
    }
}

/* Sends what is buffered, from the poll's own thread only; from anywhere
 * else the next poll sends it */
static void sshd_out_flush(void) {
    if (sshd_on_poll_context()) {
        sshd_poll_console();
    }
}

static int sshd_in_chars(char *buf, int len) {
    uint32_t count;

    if (len <= 0) {
        return PICO_ERROR_NO_DATA;
    }

    count = usb_ncm_sshd_read((uint8_t *) buf, (uint32_t) len);
    if (count == 0) {
        poll_network_if_safe();
        count = usb_ncm_sshd_read((uint8_t *) buf, (uint32_t) len);
    }

    return count > 0 ? (int) count : PICO_ERROR_NO_DATA;
}

static stdio_driver_t sshd_stdio_driver = {
    .out_chars = sshd_out_chars,
    .out_flush = sshd_out_flush,
    .in_chars = sshd_in_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = PICO_STDIO_DEFAULT_CRLF,
#endif
};

bool usb_ncm_sshd_stdio_init(void) {
    if (stdio_bound) {
        return false;
    }

    stdio_bound = true;
    stdio_set_driver_enabled(&sshd_stdio_driver, true);
    return true;
}
