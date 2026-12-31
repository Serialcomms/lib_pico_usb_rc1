/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_ncm_ssh.h
 *  \defgroup pico_usb_ncm_ssh pico_usb_ncm_ssh
 *  \ingroup pico_usb
 *
 * \brief An SSH-2 client on lib_pico_ipv4
 *
 * Run a command on, or open a shell on, an SSH server reachable over the
 * USB Ethernet link.
 *
 * \code
 *   usb_ncm_init(&net, NULL);
 *   ipv4_usb_ncm_init(&net, &ip_config);
 *   ipv4_tcp_init();
 *   usb_device_init(&device_config);
 *
 *   usb_ncm_ssh_config_t ssh = {
 *       .server_ip = IPV4_ADDRESS(192, 168, 7, 1),
 *       .user      = "pi",
 *       .password  = "secret",
 *       .command   = "uname -a",          // NULL for an interactive shell
 *       .host_key_sha256 = pinned_fingerprint,   // or verify_host_key
 *   };
 *   usb_ncm_ssh_connect(&ssh);
 *
 *   while (true) {
 *       usb_ncm_ssh_poll();                // handshake, then the channel
 *       uint8_t buf[128];
 *       uint32_t n = usb_ncm_ssh_read(buf, sizeof buf);
 *       ...
 *   }
 * \endcode
 *
 * WHAT IS SUPPORTED. One connection at a time, to one server, with exactly
 * these algorithms (the client offers no others, and a server that lacks
 * one of them is refused):
 *
 * \verbatim
 *   key exchange  curve25519-sha256
 *   host key      ecdsa-sha2-nistp256   (RSA and Ed25519 host keys are not
 *                                        supported by the mbedTLS build)
 *   cipher        aes128-ctr
 *   MAC           hmac-sha2-256
 *   compression   none
 *   user auth     password
 *   channel       one session channel: exec (a command) or shell (with a
 *                 pseudo-terminal of 80x24)
 * \endverbatim
 *
 * The command, and the user name and password together, must each fit in
 * about 1 KB. Packets from the server may be up to
 * PICO_USB_NCM_SSH_MAX_PACKET (2 KB): raise it for a long login banner.
 *
 * Not supported: public-key and keyboard-interactive authentication, port
 * forwarding, SFTP and SCP, agent forwarding, X11, and rekeying (below). Any
 * server that offers only the algorithms above, and accepts password logins,
 * will work; the one that most often does not is a server with its ECDSA host
 * key disabled, which needs the key type added to the server.
 *
 * HOST KEYS. Every connection must be authenticated against a host key the
 * application trusts. Set host_key_sha256 to the SHA-256 of the server's key
 * blob (the fingerprint), or set verify_host_key to a function that decides.
 * With neither set, the connection is refused: there is no trust on first
 * use. The key is also checked against the server's signature over the
 * exchange hash, so a fingerprint match alone is not taken as proof.
 *
 * STDERR. Output on the channel's stderr (extended data) is delivered
 * through usb_ncm_ssh_read() together with stdout, as a terminal would show it.
 *
 * CONTEXTS. Every function, usb_ncm_ssh_connect() included, is for one
 * thread: the application's main loop, on either core. Not from the IP
 * stack's async context (a TCP or timer callback): the poll takes that
 * context's lock to move bytes to and from TCP, and does the key exchange
 * and the packet crypto without it, so the stack keeps running while the
 * elliptic-curve operations take their time. Nothing blocks, apart from
 * that work.
 *
 * TCP. One connection of PICO_IPV4_TCP_CONNECTIONS. mbedTLS runs on the
 * caller's stack: see usb_ncm_sshd.h, STACK.
 *
 * user, password and command are used in place, not copied: keep them
 * valid until the state is CLOSED or FAILED.
 *
 * Rekeying is not supported. A server that starts a re-exchange ends the
 * connection with an error; OpenSSH does so by default only after gigabytes
 * of data with this cipher.
 */

#ifndef PICO_USB_NCM_SSH_H
#define PICO_USB_NCM_SSH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "usb_config.h"
#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bytes of channel data the server may send ahead of the application
 * reading them. Also the channel's receive window. */
#ifndef PICO_USB_NCM_SSH_RX_BUFFER_SIZE
#define PICO_USB_NCM_SSH_RX_BUFFER_SIZE 4096
#endif

/* Largest packet accepted from the server (its packet_length). The
 * channel's packets are kept below it; the others from OpenSSH are under
 * about 1.2 KB, a long login banner excepted: raise this for a server
 * whose banner is longer. Costs this much RAM, once. */
#ifndef PICO_USB_NCM_SSH_MAX_PACKET
#define PICO_USB_NCM_SSH_MAX_PACKET 2048
#endif

/*! \brief Where the connection has got to, from usb_ncm_ssh_state()
 *  \ingroup pico_usb_ncm_ssh
 */
typedef enum {
    USB_NCM_SSH_IDLE = 0,       /*!< No connection; usb_ncm_ssh_connect() may be called */
    USB_NCM_SSH_CONNECTING,     /*!< TCP connect and version exchange */
    USB_NCM_SSH_HANDSHAKE,      /*!< Key exchange: the host key is checked here */
    USB_NCM_SSH_AUTHENTICATING, /*!< Password authentication */
    USB_NCM_SSH_OPENING,        /*!< Channel open and exec / shell request */
    USB_NCM_SSH_OPEN,           /*!< The channel is up: read and write */
    USB_NCM_SSH_CLOSED,         /*!< Ended normally (remote close or disconnect) */
    USB_NCM_SSH_FAILED,         /*!< Ended with an error; see usb_ncm_ssh_error() */
} usb_ncm_ssh_state_t;

/*! \brief What usb_ncm_ssh_connect() is given: server, login and host key trust
 *  \ingroup pico_usb_ncm_ssh
 *
 * user, password and command are used in place, not copied: keep them valid
 * until the state is CLOSED or FAILED.
 */
typedef struct {
    ipv4_address_t server_ip;   /*!< The server, e.g. IPV4_ADDRESS(192, 168, 7, 1) */
    uint16_t port;              /*!< 0: 22 */
    const char *user;           /*!< Required */
    const char *password;       /*!< Required; password authentication only */
    const char *command;        /*!< NULL: interactive shell; else run this command */

    /*! Host key trust: this, verify_host_key, or both. The connection is
     * accepted when the SHA-256 of the server's host key blob matches
     * host_key_sha256, or when verify_host_key returns true for that blob.
     * 32 bytes, or NULL. */
    const uint8_t *host_key_sha256;
    /*! See host_key_sha256. Called with the server's host key blob and arg;
     * true trusts it. May be NULL. */
    bool (*verify_host_key)(const uint8_t *key_blob, size_t key_len, void *arg);
    void *arg;                  /*!< Passed to verify_host_key */

    uint32_t handshake_timeout_ms;  /*!< 0: 30000 */
} usb_ncm_ssh_config_t;

/*! \brief Start a connection
 *  \ingroup pico_usb_ncm_ssh
 *
 * The result is seen through usb_ncm_ssh_state().
 *
 * \param config Server, login and host key trust. The strings it points to are used in place
 * \return true if started. false if a connection is already in progress, the configuration is unusable (no
 *         user, no password, no way to trust the host), or before ipv4_init()
 */
bool usb_ncm_ssh_connect(const usb_ncm_ssh_config_t *config);

/*! \brief Drive the handshake and the channel, and send what is queued
 *  \ingroup pico_usb_ncm_ssh
 *
 * Main loop.
 */
void usb_ncm_ssh_poll(void);

/*! \brief Where the connection has got to
 *  \ingroup pico_usb_ncm_ssh
 *
 * \return The current state
 */
usb_ncm_ssh_state_t usb_ncm_ssh_state(void);

/*! \brief Why the connection failed or closed
 *  \ingroup pico_usb_ncm_ssh
 *
 * \return Human-readable reason, or NULL
 */
const char *usb_ncm_ssh_error(void);

/*! \brief Write application data to the channel's stdin
 *  \ingroup pico_usb_ncm_ssh
 *
 * Main loop; does not block.
 *
 * \param data Bytes to send
 * \param len Bytes at data
 * \return Number of bytes taken, which is less than len when the server's window or the transmit buffer is
 *         full; 0 unless the state is OPEN
 */
uint32_t usb_ncm_ssh_write(const uint8_t *data, uint32_t len);

/*! \brief Read channel output (stdout and stderr)
 *  \ingroup pico_usb_ncm_ssh
 *
 * Main loop; does not block.
 *
 * \param data Where the bytes go
 * \param len Bytes at data
 * \return Number of bytes copied; 0 if none are waiting
 */
uint32_t usb_ncm_ssh_read(uint8_t *data, uint32_t len);

/*! \brief Exit status of the command
 *  \ingroup pico_usb_ncm_ssh
 *
 * \return The status, once the server has sent it; -1 before that or for a shell that has not exited
 */
int usb_ncm_ssh_exit_status(void);

/*! \brief Send a close to the server and drop the TCP connection
 *  \ingroup pico_usb_ncm_ssh
 *
 * Safe in any state.
 */
void usb_ncm_ssh_disconnect(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_NCM_SSH_H */