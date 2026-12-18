/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * A console over the network: printf() and getchar() through a TCP
 * connection on lib_pico_ipv4, in place of a USB serial port.
 *
 *   usb_ncm_init(&net, NULL);
 *   ipv4_usb_ncm_init(&net, &ip_config);
 *   ipv4_tcp_init();
 *   usb_ncm_telnet_init(NULL);                 // listen on port 23
 *   usb_ncm_telnet_stdio_init();               // optional: bind stdio
 *   usb_device_init(&device_config);
 *
 * Nothing to poll: the console runs in the IP stack's async context.
 *
 * Then, from the host: telnet <device address> (rp2350.local needs an mDNS
 * responder in the application, as examples/ncm_http has)
 *
 * TELNET. On connecting the device offers ECHO and SUPPRESS-GO-AHEAD, so a
 * telnet client sends each key as it is pressed and stops echoing it: the
 * session behaves like a serial terminal, Esc included. Other options are
 * refused, and a 0xFF in the output is sent doubled. The device does not
 * echo input itself; as on a serial port, that is the application's
 * choice.
 *
 * RAW TCP (config raw = true), for nc and the like. Bytes go both ways
 * unchanged, apart from incoming telnet commands, which are discarded.
 * Nothing is negotiated, so a telnet client stays in line mode, sends
 * nothing until Enter and echoes locally (Esc shows as ^[).
 *
 * One client at a time. A new connection replaces the old one: a console
 * whose host vanished without closing is otherwise held until TCP gives
 * up on it, and there is no authentication to protect anyway. Replacing
 * needs a free TCP connection while the old one is still open, so allow
 * one more in PICO_IPV4_TCP_CONNECTIONS than the application otherwise
 * uses. Do not expose the port beyond the host.
 *
 * A client that vanishes without closing is let go when TCP gives up on
 * output to it, or when lib_pico_ipv4 takes the link as down (the host
 * stopped reading the device, or stopped answering; PICO_IPV4_LINK_*).
 * Output is then kept as history for whoever connects next.
 *
 * CONTEXTS. usb_ncm_telnet_init() is for thread code, after ipv4_init()
 * and ipv4_tcp_init(); it takes the async context's lock. The write and
 * read functions are safe from either core, from interrupts and from the
 * async context, and never block.
 */

#ifndef PICO_USB_NCM_TELNET_H
#define PICO_USB_NCM_TELNET_H

#include <stdbool.h>
#include <stdint.h>

#include "usb_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t port;              /* 0: PICO_USB_NCM_TELNET_PORT */
    bool no_replay;             /* true: discard output from before a client connected */
    bool raw;                   /* true: plain TCP, no telnet negotiation */
} usb_ncm_telnet_config_t;

typedef struct {
    uint32_t connections;       /* accepted, including those that replaced another */
    uint32_t replaced;          /* clients dropped because a new one connected */
    uint32_t bytes_sent;
    uint32_t bytes_received;    /* after telnet commands are removed */
    uint32_t tx_dropped;        /* output lost because a connected client was too slow */
    uint32_t tx_overwritten;    /* output lost from the history with nobody connected */
    uint32_t write_errors;      /* sends TCP took short of; retried, not lost */
} usb_ncm_telnet_stats_t;

/* Open the listener. After ipv4_init() and ipv4_tcp_init(), from thread
 * code. NULL takes the defaults. Returns false if the port is taken or
 * PICO_IPV4_TCP_LISTENERS are in use. */
bool usb_ncm_telnet_init(const usb_ncm_telnet_config_t *config);

bool usb_ncm_telnet_connected(void);

/* Queue output; returns how much was taken. Never blocks. */
uint32_t usb_ncm_telnet_write(const uint8_t *data, uint32_t len);

/* Take input; returns how much was read, 0 if none. Never blocks. */
uint32_t usb_ncm_telnet_read(uint8_t *data, uint32_t len);

/* One byte of input, or -1 if none */
int usb_ncm_telnet_read_char(void);

const usb_ncm_telnet_stats_t *usb_ncm_telnet_get_stats(void);

/* Bind the Pico SDK's stdio (printf, puts, getchar...) to the console.
 *
 * Output never blocks: with nobody connected it goes to the history, and a
 * slow client loses it rather than stalling the caller. A blocking read
 * such as getchar() works from thread code on either core; not from the
 * async context, where the input it waits for is delivered. */
bool usb_ncm_telnet_stdio_init(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_NCM_TELNET_H */
