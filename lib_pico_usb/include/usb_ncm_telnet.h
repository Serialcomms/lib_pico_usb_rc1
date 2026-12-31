/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_ncm_telnet.h
 *  \defgroup pico_usb_ncm_telnet pico_usb_ncm_telnet
 *  \ingroup pico_usb
 *
 * \brief A console over the network
 *
 * printf() and getchar() through a TCP connection on lib_pico_ipv4, in
 * place of a USB serial port.
 *
 * \code
 *   usb_ncm_init(&net, NULL);
 *   ipv4_usb_ncm_init(&net, &ip_config);
 *   ipv4_tcp_init();
 *   usb_ncm_telnet_init(NULL);                 // listen on port 23
 *   usb_ncm_telnet_stdio_init();               // optional: bind stdio
 *   usb_device_init(&device_config);
 * \endcode
 *
 * Nothing to poll: the console runs in the IP stack's async context.
 *
 * Then, from the host (rp2350.local needs an mDNS responder in the
 * application, as examples/ncm_http has):
 *
 * \code
 *   telnet <device address>
 * \endcode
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

/*! \brief What usb_ncm_telnet_init() is given
 *  \ingroup pico_usb_ncm_telnet
 */
typedef struct {
    uint16_t port;              /*!< 0: PICO_USB_NCM_TELNET_PORT */
    bool no_replay;             /*!< true: discard output from before a client connected */
    bool raw;                   /*!< true: plain TCP, no telnet negotiation */
} usb_ncm_telnet_config_t;

/*! \brief Counters, from usb_ncm_telnet_get_stats()
 *  \ingroup pico_usb_ncm_telnet
 */
typedef struct {
    uint32_t connections;       /*!< Accepted, including those that replaced another */
    uint32_t replaced;          /*!< Clients dropped because a new one connected */
    uint32_t bytes_sent;
    uint32_t bytes_received;    /*!< After telnet commands are removed */
    uint32_t tx_dropped;        /*!< Output lost because a connected client was too slow */
    uint32_t tx_overwritten;    /*!< Output lost from the history with nobody connected */
    uint32_t write_errors;      /*!< Sends TCP took short of; retried, not lost */
} usb_ncm_telnet_stats_t;

/*! \brief Open the listener
 *  \ingroup pico_usb_ncm_telnet
 *
 * After ipv4_init() and ipv4_tcp_init(), from thread code.
 *
 * \param config NULL takes the defaults
 * \return true if listening. false if already initialised, before ipv4_init(), the port is taken or
 *         PICO_IPV4_TCP_LISTENERS are in use
 */
bool usb_ncm_telnet_init(const usb_ncm_telnet_config_t *config);

/*! \brief Whether a client is connected
 *  \ingroup pico_usb_ncm_telnet
 *
 * \return true while a client is connected
 */
bool usb_ncm_telnet_connected(void);

/*! \brief Queue console output; never blocks
 *  \ingroup pico_usb_ncm_telnet
 *
 * \param data Bytes to send
 * \param len Bytes at data
 * \return How much was taken; 0 before usb_ncm_telnet_init()
 */
uint32_t usb_ncm_telnet_write(const uint8_t *data, uint32_t len);

/*! \brief Take console input; never blocks
 *  \ingroup pico_usb_ncm_telnet
 *
 * \param data Where the bytes go
 * \param len Bytes at data
 * \return How much was read, 0 if none
 */
uint32_t usb_ncm_telnet_read(uint8_t *data, uint32_t len);

/*! \brief Take one byte of console input; never blocks
 *  \ingroup pico_usb_ncm_telnet
 *
 * \return The byte, or -1 if none
 */
int usb_ncm_telnet_read_char(void);

/*! \brief The counters
 *  \ingroup pico_usb_ncm_telnet
 *
 * \return The live counters; never NULL
 */
const usb_ncm_telnet_stats_t *usb_ncm_telnet_get_stats(void);

/*! \brief Bind the Pico SDK's stdio (printf, puts, getchar...) to the console
 *  \ingroup pico_usb_ncm_telnet
 *
 * Output never blocks: with nobody connected it goes to the history, and a
 * slow client loses it rather than stalling the caller. A blocking read
 * such as getchar() works from thread code on either core; not from the
 * async context, where the input it waits for is delivered.
 *
 * \return true if bound; false if already bound
 */
bool usb_ncm_telnet_stdio_init(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_NCM_TELNET_H */