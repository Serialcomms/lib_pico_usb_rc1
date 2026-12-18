/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Pico SDK stdio driver on top of a CDC port, so printf(), puts(),
 * getchar_timeout_us() and friends work over USB without TinyUSB.
 *
 * Output while the host has the port closed (DTR low) is discarded, as the
 * SDK's own USB stdio does, so a program that prints without a terminal
 * attached does not stall. While the port is open, out_chars() waits up to
 * PICO_USB_CDC_STDIO_WRITE_TIMEOUT_MS for ring buffer space.
 */

#include "usb_cdc.h"

#if !defined(PICO_USB_HOST_TEST)

#include "pico/stdio.h"
#include "pico/stdio/driver.h"
#include "pico/time.h"

static usb_cdc_t *stdio_port;
static void (*chars_available_callback)(void *);
static void *chars_available_param;

/* Set when a write was given up on with some of it already sent, which
 * leaves the console part way through a line. */
static bool stdio_line_broken;

/* A write that times out part way through is the right behaviour - the
 * alternative is a main loop that stalls because nobody is draining the
 * port, and on an example serving a web page a stalled loop is a page that
 * half loads. What it leaves behind is a truncated line with no newline,
 * so the next write continues it: a host that stopped listening mid-line
 * produced a status line welded onto the orphaned timestamp of the one
 * before it, ten hours earlier.
 *
 * The orphan is worth keeping rather than suppressing. It says exactly
 * when the host stopped reading, which nothing else on the device records.
 * So the fix is a newline before the next write rather than refusing to
 * write partial lines at all.
 *
 * Only cleared once the newline has actually gone out. A host that is
 * still not listening cannot take it either, and clearing the flag on a
 * failed write would lose the newline and weld the lines together anyway. */
static void stdio_repair_broken_line(void) {
    static const uint8_t newline = '\n';

    if (!stdio_line_broken) {
        return;
    }

    if (usb_cdc_write(stdio_port, &newline, 1) == 1) {
        stdio_line_broken = false;
    }
}

static void stdio_out_chars(const char *buf, int len) {
    const uint8_t *p = (const uint8_t *) buf;
    absolute_time_t deadline = make_timeout_time_ms(PICO_USB_CDC_STDIO_WRITE_TIMEOUT_MS);
    int sent = 0;

    stdio_repair_broken_line();

    while (len > 0 && usb_cdc_connected(stdio_port)) {
        uint32_t queued = usb_cdc_write(stdio_port, p, (uint32_t) len);

        p += queued;
        len -= (int) queued;
        sent += (int) queued;

        if (len > 0) {
            if (time_reached(deadline)) {
                break;
            }
            tight_loop_contents();
        }
    }

    /* Any exit with something written and something left - the deadline
     * above, or the host closing the port mid-write - is a broken line.
     * Nothing written means the console is wherever it already was, and a
     * flag set by an earlier call still stands. */
    if (len > 0 && sent > 0) {
        stdio_line_broken = true;
    }
}

static void stdio_out_flush(void) {
    usb_cdc_write_flush(stdio_port, PICO_USB_CDC_STDIO_WRITE_TIMEOUT_MS);
}

static int stdio_in_chars(char *buf, int len) {
    uint32_t count = usb_cdc_read(stdio_port, (uint8_t *) buf, (uint32_t) len);

    return count > 0 ? (int) count : PICO_ERROR_NO_DATA;
}

static void cdc_set_chars_available_callback(void (*fn)(void *), void *param) {
    chars_available_callback = fn;
    chars_available_param = param;
}

static void stdio_rx_available(usb_cdc_t *cdc) {
    (void) cdc;
    if (chars_available_callback != NULL) {
        chars_available_callback(chars_available_param);
    }
}

static stdio_driver_t stdio_usb_cdc_driver = {
    .out_chars = stdio_out_chars,
    .out_flush = stdio_out_flush,
    .in_chars = stdio_in_chars,
    .set_chars_available_callback = cdc_set_chars_available_callback,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = PICO_STDIO_DEFAULT_CRLF,
#endif
};

bool usb_cdc_stdio_init(usb_cdc_t *cdc) {
    if (stdio_port != NULL || cdc == NULL) {
        return false;
    }

    stdio_port = cdc;

    /* A hook of its own rather than callbacks.rx_available, so that a
     * later usb_cdc_set_callbacks() by the application cannot unhook it */
    cdc->stdio_rx_available = stdio_rx_available;

    stdio_set_driver_enabled(&stdio_usb_cdc_driver, true);

    return true;
}

#else /* host test build: no SDK stdio */

bool usb_cdc_stdio_init(usb_cdc_t *cdc) {
    (void) cdc;
    return false;
}

#endif
