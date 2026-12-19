/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SSH-2 console server on lib_pico_ipv4's TCP. See usb_ncm_sshd.h.
 *
 * One connection, one stage machine. The TCP callbacks run in the IP
 * stack's async context and only copy received bytes into tcp_in and note
 * events; parsing, key exchange and every packet are done in
 * usb_ncm_sshd_poll(), in thread code, without the context's lock, so the
 * elliptic-curve work does not hold up the stack. The poll takes the lock
 * to move bytes from tcp_in to in_buf, to hand out_buf to TCP, and to take
 * up what the callbacks noted. Console output arrives from either core and
 * from interrupts, so the two console rings are under a critical section,
 * as in the telnet console.
 *
 * Footprint. One input and one output buffer, nothing per direction
 * besides: received packets are decrypted where they lie in the input
 * buffer, and packets are built, MACed and encrypted in place in the output
 * buffer. The exchange hash is fed as its parts arrive rather than built
 * in a scratch buffer, so the client's KEXINIT is never stored.
 *
 * Wire layout (RFC 4253 section 6): uint32 packet_length, byte
 * padding_length, payload, padding; after NEWKEYS the whole of that is
 * AES-128-CTR encrypted, followed by HMAC-SHA-256 over the sequence number
 * and the plaintext.
 */

#include "usb_ncm_sshd.h"
#include "usb_ring_buffer.h"
#include "sshd_codec.h"
#include "sshd_internal.h"

#include "ipv4_tcp.h"

#include "pico/async_context.h"
#include "pico/platform.h"
#include "pico/sync.h"
#include "pico/time.h"

#include "mbedtls/aes.h"
#include "mbedtls/ecp.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

#include <string.h>

#if (PICO_USB_NCM_SSHD_TX_BUFFER_SIZE & (PICO_USB_NCM_SSHD_TX_BUFFER_SIZE - 1)) != 0
#error "PICO_USB_NCM_SSHD_TX_BUFFER_SIZE must be a power of two"
#endif
#if (PICO_USB_NCM_SSHD_RX_BUFFER_SIZE & (PICO_USB_NCM_SSHD_RX_BUFFER_SIZE - 1)) != 0
#error "PICO_USB_NCM_SSHD_RX_BUFFER_SIZE must be a power of two"
#endif

/* ------------------------------------------------------------------------- */
/* Constants                                                                 */
/* ------------------------------------------------------------------------- */

#define SERVER_VERSION          "SSH-2.0-PicoUSB_sshd_0.1"

#define KEX_NAME                "curve25519-sha256"
#define KEX_NAME_LIBSSH         "curve25519-sha256@libssh.org"
#define KEX_STRICT_CLIENT       "kex-strict-c-v00@openssh.com"
#define KEX_LIST                KEX_NAME "," KEX_NAME_LIBSSH ",kex-strict-s-v00@openssh.com"
#define HOSTKEY_NAME            "ecdsa-sha2-nistp256"
#define CIPHER_NAME             "aes128-ctr"
#define MAC_NAME                "hmac-sha2-256"
#define COMPRESSION_NAME        "none"

#define MAC_LEN                 32u
#define AES_BLOCK               16u
#define CLEAR_BLOCK             8u
#define PAD_MAX                 (AES_BLOCK + 3u)
#define VERSION_MAX             255u
#define KEXINIT_S_MAX           256u
#define KMPINT_MAX              (4u + 1u + 32u)

#define IN_BUFFER_SIZE          (PICO_USB_NCM_SSHD_MAX_PACKET + 4u + MAC_LEN)
#define OUT_BUFFER_SIZE         2048u

/* Input is not processed while less than this is free for output, so a
 * reply always fits */
#define OUT_RESERVE             640u

/* Channel data per packet, and the largest packet offered to the client */
#define CHANNEL_CHUNK_MAX       1024u
#define CHANNEL_MAX_PACKET      1024u

/* Received, not yet taken into in_buf by the poll: one segment. Also the
 * most window the client is offered. */
#define TCP_IN_SIZE             1460u

/* RFC 4253 / 4252 / 4254 message numbers */
#define MSG_DISCONNECT                  1
#define MSG_IGNORE                      2
#define MSG_UNIMPLEMENTED               3
#define MSG_DEBUG                       4
#define MSG_SERVICE_REQUEST             5
#define MSG_SERVICE_ACCEPT              6
#define MSG_KEXINIT                     20
#define MSG_NEWKEYS                     21
#define MSG_KEX_ECDH_INIT               30
#define MSG_KEX_ECDH_REPLY              31
#define MSG_USERAUTH_REQUEST            50
#define MSG_USERAUTH_FAILURE            51
#define MSG_USERAUTH_SUCCESS            52
#define MSG_GLOBAL_REQUEST              80
#define MSG_REQUEST_FAILURE             82
#define MSG_CHANNEL_OPEN                90
#define MSG_CHANNEL_OPEN_CONFIRMATION   91
#define MSG_CHANNEL_OPEN_FAILURE        92
#define MSG_CHANNEL_WINDOW_ADJUST       93
#define MSG_CHANNEL_DATA                94
#define MSG_CHANNEL_EXTENDED_DATA       95
#define MSG_CHANNEL_EOF                 96
#define MSG_CHANNEL_CLOSE               97
#define MSG_CHANNEL_REQUEST             98
#define MSG_CHANNEL_SUCCESS             99
#define MSG_CHANNEL_FAILURE             100

/* Disconnect reason codes */
#define DISCONNECT_PROTOCOL_ERROR       2
#define DISCONNECT_KEY_EXCHANGE_FAILED  3
#define DISCONNECT_MAC_ERROR            5
#define DISCONNECT_SERVICE_UNAVAILABLE  7
#define DISCONNECT_BY_APPLICATION       11
#define DISCONNECT_NO_MORE_AUTH         14

/* Channel open failure reason codes */
#define OPEN_ADMINISTRATIVELY_PROHIBITED  1
#define OPEN_UNKNOWN_CHANNEL_TYPE         3

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

typedef enum {
    STAGE_IDLE = 0,             /* no client */
    STAGE_VERSION,              /* waiting for the client's identification */
    STAGE_KEXINIT,              /* waiting for its KEXINIT */
    STAGE_KEX_ECDH,             /* waiting for KEX_ECDH_INIT */
    STAGE_NEWKEYS,              /* waiting for its NEWKEYS */
    STAGE_SERVICE,              /* waiting for SERVICE_REQUEST ssh-userauth */
    STAGE_USERAUTH,             /* waiting for a password that works */
    STAGE_CHANNEL,              /* logged in, waiting for a session channel */
    STAGE_SETUP,                /* channel open, waiting for "shell" */
    STAGE_OPEN,                 /* console session running */
} stage_t;

typedef struct {
    mbedtls_aes_context aes;
    uint8_t counter[AES_BLOCK];
    uint8_t stream[AES_BLOCK];
    size_t stream_offset;
    mbedtls_md_context_t mac;
    uint32_t seq;
    bool encrypted;
} direction_t;

typedef struct {
    stage_t stage;
    bool closing;                   /* close once output has gone */
    uint32_t connected_ms;

    direction_t in;
    direction_t out;

    /* key exchange */
    char client_version[VERSION_MAX + 1];
    size_t client_version_len;
    uint8_t kexinit_s[KEXINIT_S_MAX];
    size_t kexinit_s_len;
    bool kex_strict;
    bool skip_next_packet;          /* the client's wrongly guessed KEX packet */
    mbedtls_sha256_context hash;    /* exchange hash, fed as the parts arrive */
    uint8_t exchange_hash[32];
    uint8_t session_id[32];
    uint8_t kmpint[KMPINT_MAX];
    size_t kmpint_len;
    uint32_t kex_started_ms;

    /* authentication */
    uint8_t auth_failures;
    bool auth_reply_pending;        /* a failure waiting out its delay */
    uint32_t auth_reply_at_ms;

    /* channel */
    uint32_t remote_channel;
    uint32_t remote_window;         /* bytes we may still send */
    uint32_t remote_max_packet;
    uint32_t local_window;          /* bytes the client may still send */
    bool close_sent;
    bool logout_waiting;            /* logout asked for: output queued then, then the end */
    uint32_t logout_output_left;    /* bytes of that output still to send */
} connection_t;

static struct {
    bool initialised;
    bool lock_ready;
    uint8_t poll_core;
    usb_ncm_sshd_config_t config;
    critical_section_t lock;
    usb_ring_buffer_t tx;
    usb_ring_buffer_t rx;
    volatile bool session_open;
    volatile bool logout_requested;     /* usb_ncm_sshd_logout(), from anywhere */
    usb_ncm_sshd_stats_t stats;
} server;

static connection_t conn;

/* The TCP side. Written by the callbacks in the async context, and by the
 * poll under the context's lock. */
static struct {
    async_context_t *context;
    ipv4_tcp_connection_t *connection;  /* NULL: none, or closed */
    uint16_t in_len;
    bool accepted;                      /* a new connection for the poll to start */
    bool peer_closed;                   /* the client has finished sending */
    bool gone;                          /* the closed callback has run */
} tcp;

static uint8_t tcp_in[TCP_IN_SIZE];

static uint8_t in_buf[IN_BUFFER_SIZE];
static size_t in_len;
static uint8_t out_buf[OUT_BUFFER_SIZE];
static size_t out_len;

static uint8_t tx_storage[PICO_USB_NCM_SSHD_TX_BUFFER_SIZE];
static uint8_t rx_storage[PICO_USB_NCM_SSHD_RX_BUFFER_SIZE];

static uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

/* ------------------------------------------------------------------------- */
/* Console rings                                                             */
/* ------------------------------------------------------------------------- */

static uint32_t console_rx_free(void) {
    uint32_t free_bytes;

    critical_section_enter_blocking(&server.lock);
    free_bytes = usb_ring_buffer_free(&server.rx);
    critical_section_exit(&server.lock);

    return free_bytes;
}

static void console_rx_put(const uint8_t *data, uint32_t len) {
    critical_section_enter_blocking(&server.lock);
    usb_ring_buffer_write(&server.rx, data, len);
    critical_section_exit(&server.lock);
}

static uint32_t console_tx_peek(uint8_t *dst, uint32_t len) {
    uint32_t count;

    critical_section_enter_blocking(&server.lock);
    count = usb_ring_buffer_peek(&server.tx, dst, len);
    critical_section_exit(&server.lock);

    return count;
}

static uint32_t console_tx_count(void) {
    uint32_t count;

    critical_section_enter_blocking(&server.lock);
    count = usb_ring_buffer_count(&server.tx);
    critical_section_exit(&server.lock);

    return count;
}

/* While the session is open only the poll removes output, so the bytes
 * peeked are still the front of the ring when they are skipped */
static void console_tx_skip(uint32_t len) {
    critical_section_enter_blocking(&server.lock);
    usb_ring_buffer_skip(&server.tx, len);
    critical_section_exit(&server.lock);
}

static void console_session_start(void) {
    critical_section_enter_blocking(&server.lock);
    usb_ring_buffer_clear(&server.rx);
    if (server.config.no_replay) {
        usb_ring_buffer_clear(&server.tx);
    }
    critical_section_exit(&server.lock);

    server.session_open = true;
    server.stats.sessions++;
}

/* ------------------------------------------------------------------------- */
/* Connection teardown                                                       */
/* ------------------------------------------------------------------------- */

/* Zeroed contexts are what mbedtls_aes_init() and mbedtls_md_init() give */
static void direction_free(direction_t *d) {
    mbedtls_aes_free(&d->aes);
    mbedtls_md_free(&d->mac);
}

/* Everything about the connection forgotten, keys included */
static void connection_forget(void) {
    direction_free(&conn.in);
    direction_free(&conn.out);
    mbedtls_sha256_free(&conn.hash);
    mbedtls_platform_zeroize(&conn, sizeof conn);      /* STAGE_IDLE */
    mbedtls_platform_zeroize(in_buf, sizeof in_buf);

    in_len = 0;
    out_len = 0;
    server.session_open = false;
}

static uint32_t now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

static void lock_tcp(void) {
    async_context_acquire_lock_blocking(tcp.context);
}

static void unlock_tcp(void) {
    async_context_release_lock(tcp.context);
}

/* Callbacks for the connection let go here are ignored from now on: it is
 * no longer tcp.connection */
static void close_client(bool abort_now) {
    lock_tcp();
    if (tcp.connection != NULL) {
        if (abort_now) {
            ipv4_tcp_abort(tcp.connection);
        } else {
            ipv4_tcp_close(tcp.connection);     /* queued output still goes */
        }
        tcp.connection = NULL;
    }
    tcp.in_len = 0;
    tcp.peer_closed = false;
    unlock_tcp();

    connection_forget();
}

/* ------------------------------------------------------------------------- */
/* Output packets                                                            */
/* ------------------------------------------------------------------------- */

static size_t out_room(void) {
    return OUT_BUFFER_SIZE - out_len;
}

/* Room for a payload of up to payload_max bytes: its address in out_buf,
 * or NULL. Built there, then finished by packet_end(). */
static uint8_t *packet_begin(size_t payload_max) {
    size_t need = 5 + payload_max + PAD_MAX + MAC_LEN;

    return need <= out_room() ? out_buf + out_len + 5 : NULL;
}

static size_t padding_for(size_t payload_len, size_t block) {
    size_t pad = block - ((5 + payload_len) % block);

    return pad < 4 ? pad + block : pad;
}

static void packet_end(size_t payload_len) {
    direction_t *d = &conn.out;
    uint8_t *packet = out_buf + out_len;
    size_t pad = padding_for(payload_len, d->encrypted ? AES_BLOCK : CLEAR_BLOCK);
    size_t total = 5 + payload_len + pad;

    sshd_put_u32(packet, (uint32_t) (total - 4));
    packet[4] = (uint8_t) pad;
    sshd_random(packet + 5 + payload_len, pad);

    if (d->encrypted) {
        sshd_mac_compute(&d->mac, d->seq, packet, total, packet + total);
        mbedtls_aes_crypt_ctr(&d->aes, total, &d->stream_offset, d->counter, d->stream, packet, packet);
        total += MAC_LEN;
    }

    out_len += total;
    d->seq++;
}

/* A payload built in a small local buffer, for messages not on the data
 * path. False if it does not fit. */
static bool send_payload(const sshd_wbuf_t *w) {
    uint8_t *payload;

    if (!w->ok || (payload = packet_begin(w->len)) == NULL) {
        return false;
    }

    memcpy(payload, w->p, w->len);
    packet_end(w->len);
    return true;
}

/* What TCP's send buffer does not take stays in out_buf for the next poll */
static void flush_output(void) {
    if (out_len == 0) {
        return;
    }

    lock_tcp();
    if (tcp.connection != NULL) {
        uint16_t taken = ipv4_tcp_send(tcp.connection, out_buf, (uint16_t) out_len);

        memmove(out_buf, out_buf + taken, out_len - taken);
        out_len -= taken;
    }
    unlock_tcp();
}

/* Tell the client why, if the transport is up, then close once it has
 * gone. Nothing more is read. */
static void disconnect(uint32_t reason, const char *text) {
    uint8_t buf[160];
    sshd_wbuf_t w;

    if (conn.closing || conn.stage == STAGE_IDLE) {
        return;
    }

    if (reason == DISCONNECT_PROTOCOL_ERROR || reason == DISCONNECT_MAC_ERROR
        || reason == DISCONNECT_KEY_EXCHANGE_FAILED) {
        server.stats.protocol_errors++;
    }

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_DISCONNECT);
    sshd_w_u32(&w, reason);
    sshd_w_cstr(&w, text);
    sshd_w_str(&w, "", 0);
    if (!send_payload(&w)) {
        server.stats.disconnects_unsent++;
    }

    conn.closing = true;
    server.session_open = false;
}

static void protocol_error(const char *text) {
    disconnect(DISCONNECT_PROTOCOL_ERROR, text);
}

/* ------------------------------------------------------------------------- */
/* Input packets                                                             */
/* ------------------------------------------------------------------------- */

/* Move received bytes into in_buf while it has room, and give the client
 * back that much window; the rest stays in tcp_in and the window stays
 * closed. Under the lock. */
static void take_pending_input(void) {
    uint16_t n = (uint16_t) min_u32(tcp.in_len, (uint32_t) (IN_BUFFER_SIZE - in_len));

    if (n == 0) {
        return;
    }

    memcpy(in_buf + in_len, tcp_in, n);
    in_len += n;
    memmove(tcp_in, tcp_in + n, tcp.in_len - n);
    tcp.in_len = (uint16_t) (tcp.in_len - n);

    if (tcp.connection != NULL) {
        ipv4_tcp_set_receive_space(tcp.connection, (uint16_t) (TCP_IN_SIZE - tcp.in_len));
    }
}

/* The packet length, decrypted from a copy of the cipher state: the real
 * state moves on only once the whole packet is here */
static uint32_t peek_packet_length(void) {
    direction_t *d = &conn.in;
    uint8_t len_bytes[4];

    if (d->encrypted) {
        uint8_t counter[AES_BLOCK];
        uint8_t stream[AES_BLOCK];
        size_t offset = d->stream_offset;

        memcpy(counter, d->counter, sizeof counter);
        memcpy(stream, d->stream, sizeof stream);
        mbedtls_aes_crypt_ctr(&d->aes, 4, &offset, counter, stream, in_buf, len_bytes);
    } else {
        memcpy(len_bytes, in_buf, 4);
    }

    return sshd_get_u32(len_bytes);
}

static bool packet_length_valid(uint32_t packet_len) {
    size_t block = conn.in.encrypted ? AES_BLOCK : CLEAR_BLOCK;

    return packet_len >= 12 && packet_len <= PICO_USB_NCM_SSHD_MAX_PACKET && ((4 + packet_len) % block) == 0;
}

/* Decrypt in place and check the MAC. False on a bad MAC. */
static bool open_packet(uint32_t packet_len) {
    direction_t *d = &conn.in;
    uint8_t expect[MAC_LEN];

    if (!d->encrypted) {
        return true;
    }

    mbedtls_aes_crypt_ctr(&d->aes, 4 + packet_len, &d->stream_offset, d->counter, d->stream, in_buf, in_buf);
    sshd_mac_compute(&d->mac, d->seq, in_buf, 4 + packet_len, expect);

    return sshd_equal_ct(expect, in_buf + 4 + packet_len, MAC_LEN);
}

/* The freed tail is wiped: in_buf has held the login password */
static void consume_input(size_t total) {
    memmove(in_buf, in_buf + total, in_len - total);
    in_len -= total;
    mbedtls_platform_zeroize(in_buf + in_len, total);
}

static void handle_packet(const uint8_t *payload, size_t len, uint32_t seq);

/* One complete packet out of in_buf, if there is one. False when there is
 * nothing more to do now. */
static bool process_one_packet(void) {
    uint32_t packet_len;
    size_t mac_len = conn.in.encrypted ? MAC_LEN : 0;
    size_t total;
    size_t padding;
    uint32_t seq;

    if (in_len < 4) {
        return false;
    }

    packet_len = peek_packet_length();
    if (!packet_length_valid(packet_len)) {
        protocol_error("bad packet length");
        return false;
    }

    total = 4 + packet_len + mac_len;
    if (in_len < total) {
        return false;
    }

    if (!open_packet(packet_len)) {
        disconnect(DISCONNECT_MAC_ERROR, "MAC check failed");
        return false;
    }

    padding = in_buf[4];
    seq = conn.in.seq++;

    if (padding < 4 || padding + 1 > packet_len) {
        protocol_error("bad padding");
        return false;
    }

    handle_packet(in_buf + 5, packet_len - 1 - padding, seq);
    consume_input(total);
    return true;
}

/* ------------------------------------------------------------------------- */
/* Identification and KEXINIT                                                */
/* ------------------------------------------------------------------------- */

static void exchange_hash_string(const void *data, size_t len) {
    uint8_t len_be[4];

    sshd_put_u32(len_be, (uint32_t) len);
    mbedtls_sha256_update(&conn.hash, len_be, sizeof len_be);
    mbedtls_sha256_update(&conn.hash, data, len);
}

static bool queue_version(void) {
    static const char line[] = SERVER_VERSION "\r\n";

    if (sizeof line - 1 > out_room()) {
        return false;
    }

    memcpy(out_buf + out_len, line, sizeof line - 1);
    out_len += sizeof line - 1;
    return true;
}

static bool queue_kexinit(void) {
    uint8_t cookie[16];
    sshd_wbuf_t w;

    sshd_random(cookie, sizeof cookie);

    sshd_w_init(&w, conn.kexinit_s, sizeof conn.kexinit_s);
    sshd_w_u8(&w, MSG_KEXINIT);
    sshd_w_bytes(&w, cookie, sizeof cookie);
    sshd_w_cstr(&w, KEX_LIST);
    sshd_w_cstr(&w, HOSTKEY_NAME);
    sshd_w_cstr(&w, CIPHER_NAME);
    sshd_w_cstr(&w, CIPHER_NAME);
    sshd_w_cstr(&w, MAC_NAME);
    sshd_w_cstr(&w, MAC_NAME);
    sshd_w_cstr(&w, COMPRESSION_NAME);
    sshd_w_cstr(&w, COMPRESSION_NAME);
    sshd_w_str(&w, "", 0);
    sshd_w_str(&w, "", 0);
    sshd_w_u8(&w, 0);               /* no guessed KEX packet follows */
    sshd_w_u32(&w, 0);

    conn.kexinit_s_len = w.len;
    return send_payload(&w);
}

/* The client's line: SSH-2.0-softwareversion SP comments CR LF */
static void handle_version(void) {
    size_t nl = 0;
    size_t len;

    while (nl < in_len && in_buf[nl] != '\n') {
        nl++;
    }

    if (nl == in_len) {
        if (in_len > VERSION_MAX + 2) {
            close_client(true);
        }
        return;
    }

    len = (nl > 0 && in_buf[nl - 1] == '\r') ? nl - 1 : nl;

    if (len > VERSION_MAX || len < 8 || (memcmp(in_buf, "SSH-2.0-", 8) != 0 && memcmp(in_buf, "SSH-1.99", 8) != 0)) {
        close_client(true);
        return;
    }

    memcpy(conn.client_version, in_buf, len);
    conn.client_version_len = len;
    consume_input(nl + 1);
    conn.stage = STAGE_KEXINIT;
}

static bool client_offers_our_kex(const uint8_t *list, size_t n) {
    return sshd_list_has(list, n, KEX_NAME) || sshd_list_has(list, n, KEX_NAME_LIBSSH);
}

/* RFC 4253 section 7: the client's guess is right only if its first key
 * exchange and host key algorithms are exactly the server's first ones.
 * The client judges it the same way (OpenSSH compares the names), so a
 * client listing curve25519-sha256@libssh.org first sends KEX_ECDH_INIT
 * again even though the algorithm is the same. */
static bool client_guess_right(const uint8_t *kex, size_t kex_n, const uint8_t *hostkey, size_t hostkey_n) {
    return sshd_list_first_is(kex, kex_n, KEX_NAME) && sshd_list_first_is(hostkey, hostkey_n, HOSTKEY_NAME);
}

static bool client_offers_ours(const uint8_t *lists[10], const size_t len[10]) {
    return client_offers_our_kex(lists[0], len[0])
        && sshd_list_has(lists[1], len[1], HOSTKEY_NAME)
        && sshd_list_has(lists[2], len[2], CIPHER_NAME)
        && sshd_list_has(lists[3], len[3], CIPHER_NAME)
        && sshd_list_has(lists[4], len[4], MAC_NAME)
        && sshd_list_has(lists[5], len[5], MAC_NAME)
        && sshd_list_has(lists[6], len[6], COMPRESSION_NAME)
        && sshd_list_has(lists[7], len[7], COMPRESSION_NAME);
}

/* V_C, V_S, I_C, I_S and K_S go into the exchange hash now; Q_C, Q_S and
 * K follow with KEX_ECDH_INIT */
static void exchange_hash_begin(const uint8_t *kexinit_c, size_t kexinit_c_len) {
    mbedtls_sha256_init(&conn.hash);
    mbedtls_sha256_starts(&conn.hash, 0);
    exchange_hash_string(conn.client_version, conn.client_version_len);
    exchange_hash_string(SERVER_VERSION, sizeof SERVER_VERSION - 1);
    exchange_hash_string(kexinit_c, kexinit_c_len);
    exchange_hash_string(conn.kexinit_s, conn.kexinit_s_len);
    exchange_hash_string(sshd_hostkey_blob(), SSHD_HOSTKEY_BLOB_SIZE);
}

static void handle_kexinit(const uint8_t *p, size_t n, uint32_t seq) {
    const uint8_t *lists[10];
    size_t len[10];
    sshd_rbuf_t r;
    bool guess_follows;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1 + 16);
    for (int i = 0; i < 10; i++) {
        lists[i] = sshd_r_str(&r, &len[i]);
    }
    guess_follows = sshd_r_u8(&r) != 0;

    if (!r.ok) {
        protocol_error("malformed KEXINIT");
        return;
    }

    if (!client_offers_ours(lists, len)) {
        disconnect(DISCONNECT_KEY_EXCHANGE_FAILED, "no common algorithm: needs " KEX_NAME ", " HOSTKEY_NAME
                   ", " CIPHER_NAME ", " MAC_NAME);
        return;
    }

    /* Strict KEX also needs the client's KEXINIT to be its first packet */
    conn.kex_strict = sshd_list_has(lists[0], len[0], KEX_STRICT_CLIENT);
    if (conn.kex_strict && seq != 0) {
        protocol_error("strict KEX: KEXINIT must be the first packet");
        return;
    }

    /* A handshake asks the DRBG for a few dozen blocks; it reseeds every
     * 10000, so after this none falls in the key exchange */
    sshd_rng_reseed();

    conn.skip_next_packet = guess_follows && !client_guess_right(lists[0], len[0], lists[1], len[1]);
    conn.kex_started_ms = now_ms();

    exchange_hash_begin(p, n);
    conn.stage = STAGE_KEX_ECDH;
}

/* ------------------------------------------------------------------------- */
/* Key exchange: curve25519-sha256 (RFC 8731)                                */
/* ------------------------------------------------------------------------- */

/* X25519 with an ephemeral key: our public value into q_s, the shared
 * secret into shared, both as RFC 7748 little-endian strings */
static bool x25519(const uint8_t q_c[32], uint8_t q_s[32], uint8_t shared[32]) {
    mbedtls_ecp_group grp;
    mbedtls_mpi e;
    mbedtls_ecp_point our_public, client_public, secret;
    size_t len_s = 0;
    size_t len_k = 0;
    bool ok;

    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&e);
    mbedtls_ecp_point_init(&our_public);
    mbedtls_ecp_point_init(&client_public);
    mbedtls_ecp_point_init(&secret);

    ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) == 0
      && mbedtls_ecp_gen_keypair(&grp, &e, &our_public, sshd_rng, sshd_drbg()) == 0
      && mbedtls_ecp_point_write_binary(&grp, &our_public, MBEDTLS_ECP_PF_UNCOMPRESSED, &len_s, q_s, 32) == 0
      && mbedtls_ecp_point_read_binary(&grp, &client_public, q_c, 32) == 0
      && mbedtls_ecp_mul(&grp, &secret, &e, &client_public, sshd_rng, sshd_drbg()) == 0
      && mbedtls_ecp_point_write_binary(&grp, &secret, MBEDTLS_ECP_PF_UNCOMPRESSED, &len_k, shared, 32) == 0
      && len_s == 32 && len_k == 32;

    mbedtls_ecp_point_free(&secret);
    mbedtls_ecp_point_free(&client_public);
    mbedtls_ecp_point_free(&our_public);
    mbedtls_mpi_free(&e);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

/* An all-zero result means the client sent a low-order point */
static bool secret_usable(const uint8_t shared[32]) {
    uint8_t any = 0;

    for (int i = 0; i < 32; i++) {
        any |= shared[i];
    }

    return any != 0;
}

/* K is the 32 X25519 bytes read as a big-endian integer (RFC 8731 3.1) */
static void store_shared_secret(const uint8_t shared[32]) {
    sshd_wbuf_t w;

    sshd_w_init(&w, conn.kmpint, sizeof conn.kmpint);
    sshd_w_mpint(&w, shared, 32);
    conn.kmpint_len = w.len;
}

static void exchange_hash_finish(const uint8_t q_c[32], const uint8_t q_s[32]) {
    exchange_hash_string(q_c, 32);
    exchange_hash_string(q_s, 32);
    mbedtls_sha256_update(&conn.hash, conn.kmpint, conn.kmpint_len);
    mbedtls_sha256_finish(&conn.hash, conn.exchange_hash);
    mbedtls_sha256_free(&conn.hash);

    memcpy(conn.session_id, conn.exchange_hash, 32);
}

/* Static rather than on the stack: this runs at the bottom of the deepest
 * call path, under the signature's elliptic-curve arithmetic */
static bool send_kex_reply(const uint8_t q_s[32]) {
    static uint8_t sig[SSHD_HOSTKEY_SIG_MAX];
    static uint8_t buf[1 + 4 + SSHD_HOSTKEY_BLOB_SIZE + 4 + 32 + 4 + SSHD_HOSTKEY_SIG_MAX];
    size_t sig_len = sshd_hostkey_sign(conn.exchange_hash, sig);
    sshd_wbuf_t w;

    if (sig_len == 0) {
        return false;
    }

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_KEX_ECDH_REPLY);
    sshd_w_str(&w, sshd_hostkey_blob(), SSHD_HOSTKEY_BLOB_SIZE);
    sshd_w_str(&w, q_s, 32);
    sshd_w_str(&w, sig, sig_len);
    return send_payload(&w);
}

/* RFC 4253 section 7.2: HASH(K || H || letter || session_id). Every key
 * needed here is at most 32 bytes, one hash long. */
static void derive_key(uint8_t letter, uint8_t *out, size_t n) {
    mbedtls_sha256_context sha;
    uint8_t digest[32];

    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    mbedtls_sha256_update(&sha, conn.kmpint, conn.kmpint_len);
    mbedtls_sha256_update(&sha, conn.exchange_hash, 32);
    mbedtls_sha256_update(&sha, &letter, 1);
    mbedtls_sha256_update(&sha, conn.session_id, 32);
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);

    memcpy(out, digest, n);
    memset(digest, 0, sizeof digest);
}

/* letters: IV, key, MAC key. Client to server A C E, server to client B D F. */
static bool install_keys(direction_t *d, uint8_t iv_letter) {
    uint8_t key[16];
    uint8_t mac_key[32];
    bool ok;

    derive_key(iv_letter, d->counter, AES_BLOCK);
    derive_key((uint8_t) (iv_letter + 2), key, sizeof key);
    derive_key((uint8_t) (iv_letter + 4), mac_key, sizeof mac_key);

    ok = mbedtls_aes_setkey_enc(&d->aes, key, 128) == 0 && sshd_mac_key(&d->mac, mac_key);
    memset(d->stream, 0, sizeof d->stream);
    d->stream_offset = 0;
    d->encrypted = ok;

    memset(key, 0, sizeof key);
    memset(mac_key, 0, sizeof mac_key);
    return ok;
}

static bool send_newkeys(void) {
    uint8_t buf[1] = { MSG_NEWKEYS };
    sshd_wbuf_t w = { buf, sizeof buf, sizeof buf, true };

    if (!send_payload(&w)) {
        return false;
    }

    /* Strict KEX restarts the sequence numbers with the new keys */
    if (conn.kex_strict) {
        conn.out.seq = 0;
    }

    return install_keys(&conn.out, 'B');
}

static void handle_kex_ecdh_init(const uint8_t *p, size_t n) {
    uint8_t q_s[32];
    uint8_t shared[32];
    const uint8_t *q_c;
    size_t q_c_len;
    sshd_rbuf_t r;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1);
    q_c = sshd_r_str(&r, &q_c_len);

    if (!r.ok || q_c_len != 32) {
        protocol_error("malformed KEX_ECDH_INIT");
        return;
    }

    if (!x25519(q_c, q_s, shared) || !secret_usable(shared)) {
        memset(shared, 0, sizeof shared);
        disconnect(DISCONNECT_KEY_EXCHANGE_FAILED, "key exchange failed");
        return;
    }

    store_shared_secret(shared);
    memset(shared, 0, sizeof shared);
    exchange_hash_finish(q_c, q_s);

    if (!send_kex_reply(q_s) || !send_newkeys()) {
        disconnect(DISCONNECT_KEY_EXCHANGE_FAILED, "key exchange failed");
        return;
    }

    conn.stage = STAGE_NEWKEYS;
}

static void handle_newkeys(void) {
    if (!install_keys(&conn.in, 'A')) {
        disconnect(DISCONNECT_KEY_EXCHANGE_FAILED, "key setup failed");
        return;
    }

    /* The packet just read had its number; the next one is 0 */
    if (conn.kex_strict) {
        conn.in.seq = 0;
    }

    memset(conn.kmpint, 0, sizeof conn.kmpint);
    server.stats.handshake_ms = now_ms() - conn.kex_started_ms;
    conn.stage = STAGE_SERVICE;
}

/* ------------------------------------------------------------------------- */
/* Service and user authentication (RFC 4252)                                */
/* ------------------------------------------------------------------------- */

static void handle_service_request(const uint8_t *p, size_t n) {
    const uint8_t *name;
    size_t name_len;
    sshd_rbuf_t r;
    uint8_t buf[32];
    sshd_wbuf_t w;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1);
    name = sshd_r_str(&r, &name_len);

    if (!r.ok || !sshd_str_is(name, name_len, "ssh-userauth")) {
        disconnect(DISCONNECT_SERVICE_UNAVAILABLE, "only ssh-userauth");
        return;
    }

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_SERVICE_ACCEPT);
    sshd_w_cstr(&w, "ssh-userauth");
    (void) send_payload(&w);

    conn.stage = STAGE_USERAUTH;
}

static void send_auth_failure(void) {
    uint8_t buf[32];
    sshd_wbuf_t w;

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_USERAUTH_FAILURE);
    sshd_w_cstr(&w, "password");
    sshd_w_u8(&w, 0);               /* not a partial success */
    (void) send_payload(&w);
}

static void send_auth_success(void) {
    uint8_t buf[1] = { MSG_USERAUTH_SUCCESS };
    sshd_wbuf_t w = { buf, sizeof buf, sizeof buf, true };

    (void) send_payload(&w);
}

/* Both compared in full, whichever is wrong, so the time taken says nothing
 * about which */
static bool credentials_match(const uint8_t *user, size_t user_len, const uint8_t *password, size_t password_len) {
    uint8_t digest[32];
    bool user_ok = sshd_str_is(user, user_len, server.config.user);
    bool password_ok;

    sshd_sha256(password, password_len, digest);
    password_ok = sshd_equal_ct(digest, server.config.password_sha256, sizeof digest);
    memset(digest, 0, sizeof digest);

    return user_ok & password_ok;
}

/* The failure is answered after PICO_USB_NCM_SSHD_AUTH_DELAY_MS, and
 * nothing more is read until then (see auth_delay_poll()) */
static void password_rejected(void) {
    server.stats.auth_failures++;
    conn.auth_failures++;
    conn.auth_reply_pending = true;
    conn.auth_reply_at_ms = now_ms() + PICO_USB_NCM_SSHD_AUTH_DELAY_MS;
}

static void auth_delay_poll(void) {
    if (!conn.auth_reply_pending || (int32_t) (now_ms() - conn.auth_reply_at_ms) < 0) {
        return;
    }

    conn.auth_reply_pending = false;

    if (conn.auth_failures >= PICO_USB_NCM_SSHD_MAX_AUTH_TRIES) {
        disconnect(DISCONNECT_NO_MORE_AUTH, "too many authentication failures");
    } else {
        send_auth_failure();
    }
}

static void handle_password(sshd_rbuf_t *r, const uint8_t *user, size_t user_len) {
    bool changing = sshd_r_u8(r) != 0;
    size_t password_len;
    const uint8_t *password = sshd_r_str(r, &password_len);

    if (!r->ok) {
        protocol_error("malformed USERAUTH_REQUEST");
        return;
    }

    if (changing || !credentials_match(user, user_len, password, password_len)) {
        password_rejected();
        return;
    }

    send_auth_success();
    conn.stage = STAGE_CHANNEL;
}

static void handle_userauth_request(const uint8_t *p, size_t n) {
    const uint8_t *user, *service, *method;
    size_t user_len, service_len, method_len;
    sshd_rbuf_t r;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1);
    user = sshd_r_str(&r, &user_len);
    service = sshd_r_str(&r, &service_len);
    method = sshd_r_str(&r, &method_len);

    if (!r.ok || !sshd_str_is(service, service_len, "ssh-connection")) {
        protocol_error("malformed USERAUTH_REQUEST");
        return;
    }

    /* "none" and public keys are asked about first by most clients: the
     * answer lists password, and they are not counted as attempts */
    if (!sshd_str_is(method, method_len, "password")) {
        send_auth_failure();
        return;
    }

    handle_password(&r, user, user_len);
}

/* ------------------------------------------------------------------------- */
/* Connection protocol (RFC 4254)                                            */
/* ------------------------------------------------------------------------- */

static void send_open_failure(uint32_t sender, uint32_t reason) {
    uint8_t buf[32];
    sshd_wbuf_t w;

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_CHANNEL_OPEN_FAILURE);
    sshd_w_u32(&w, sender);
    sshd_w_u32(&w, reason);
    sshd_w_str(&w, "", 0);
    sshd_w_str(&w, "", 0);
    (void) send_payload(&w);
}

static void send_open_confirmation(void) {
    uint8_t buf[17];
    sshd_wbuf_t w;

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_CHANNEL_OPEN_CONFIRMATION);
    sshd_w_u32(&w, conn.remote_channel);
    sshd_w_u32(&w, 0);              /* our channel number */
    sshd_w_u32(&w, conn.local_window);
    sshd_w_u32(&w, CHANNEL_MAX_PACKET);
    (void) send_payload(&w);
}

static void handle_channel_open(const uint8_t *p, size_t n) {
    const uint8_t *type;
    size_t type_len;
    uint32_t sender, window, max_packet;
    sshd_rbuf_t r;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1);
    type = sshd_r_str(&r, &type_len);
    sender = sshd_r_u32(&r);
    window = sshd_r_u32(&r);
    max_packet = sshd_r_u32(&r);

    if (!r.ok) {
        protocol_error("malformed CHANNEL_OPEN");
        return;
    }

    if (!sshd_str_is(type, type_len, "session")) {
        send_open_failure(sender, OPEN_UNKNOWN_CHANNEL_TYPE);
        return;
    }

    if (conn.stage != STAGE_CHANNEL) {
        send_open_failure(sender, OPEN_ADMINISTRATIVELY_PROHIBITED);    /* one session only */
        return;
    }

    conn.remote_channel = sender;
    conn.remote_window = window;
    conn.remote_max_packet = max_packet;
    conn.local_window = PICO_USB_NCM_SSHD_RX_BUFFER_SIZE;
    send_open_confirmation();
    conn.stage = STAGE_SETUP;
}

static void send_channel_reply(bool success) {
    uint8_t buf[5];
    sshd_wbuf_t w;

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, success ? MSG_CHANNEL_SUCCESS : MSG_CHANNEL_FAILURE);
    sshd_w_u32(&w, conn.remote_channel);
    (void) send_payload(&w);
}

/* pty-req is accepted and its terminal ignored: bytes pass unchanged.
 * shell starts the console. Anything else is refused. */
static bool accept_channel_request(const uint8_t *type, size_t type_len) {
    if (sshd_str_is(type, type_len, "pty-req")) {
        return conn.stage == STAGE_SETUP;
    }

    if (sshd_str_is(type, type_len, "shell") && conn.stage == STAGE_SETUP) {
        conn.stage = STAGE_OPEN;
        console_session_start();
        return true;
    }

    return false;
}

static void handle_channel_request(const uint8_t *p, size_t n) {
    const uint8_t *type;
    size_t type_len;
    bool want_reply;
    bool accepted;
    sshd_rbuf_t r;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1 + 4);         /* recipient: there is only one channel */
    type = sshd_r_str(&r, &type_len);
    want_reply = sshd_r_u8(&r) != 0;

    if (!r.ok) {
        protocol_error("malformed CHANNEL_REQUEST");
        return;
    }

    accepted = accept_channel_request(type, type_len);
    if (want_reply) {
        send_channel_reply(accepted);
    }
}

static void handle_channel_data(const uint8_t *p, size_t n) {
    const uint8_t *data;
    size_t data_len;
    sshd_rbuf_t r;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1 + 4);
    data = sshd_r_str(&r, &data_len);

    if (!r.ok || data_len > conn.local_window) {
        protocol_error("channel data beyond the window");
        return;
    }

    conn.local_window -= (uint32_t) data_len;

    /* Before the shell starts there is nobody to give it to */
    if (conn.stage == STAGE_OPEN) {
        console_rx_put(data, (uint32_t) data_len);
        server.stats.bytes_received += (uint32_t) data_len;
    }
}

static void handle_window_adjust(const uint8_t *p, size_t n) {
    uint32_t add;
    sshd_rbuf_t r;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1 + 4);
    add = sshd_r_u32(&r);

    if (!r.ok) {
        protocol_error("malformed WINDOW_ADJUST");
        return;
    }

    conn.remote_window = (add > UINT32_MAX - conn.remote_window) ? UINT32_MAX : conn.remote_window + add;
}

/* The client is done: close the channel, then the connection once the
 * reply has gone */
static void handle_channel_close(void) {
    uint8_t buf[5];
    sshd_wbuf_t w;

    if (!conn.close_sent) {
        sshd_w_init(&w, buf, sizeof buf);
        sshd_w_u8(&w, MSG_CHANNEL_CLOSE);
        sshd_w_u32(&w, conn.remote_channel);
        (void) send_payload(&w);
        conn.close_sent = true;
    }

    conn.closing = true;
    server.session_open = false;
}

static void handle_global_request(const uint8_t *p, size_t n) {
    uint8_t reply[1] = { MSG_REQUEST_FAILURE };
    sshd_wbuf_t w = { reply, sizeof reply, sizeof reply, true };
    size_t name_len;
    sshd_rbuf_t r;

    sshd_r_init(&r, p, n);
    sshd_r_skip(&r, 1);
    sshd_r_str(&r, &name_len);

    if (r.ok && sshd_r_u8(&r) != 0) {
        (void) send_payload(&w);
    }
}

static void send_unimplemented(uint32_t seq) {
    uint8_t buf[5];
    sshd_wbuf_t w;

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_UNIMPLEMENTED);
    sshd_w_u32(&w, seq);
    (void) send_payload(&w);
}

/* ------------------------------------------------------------------------- */
/* Dispatch                                                                  */
/* ------------------------------------------------------------------------- */

static bool in_initial_kex(void) {
    return conn.stage >= STAGE_KEXINIT && conn.stage <= STAGE_NEWKEYS;
}

static bool is_kex_message(uint8_t msg) {
    return msg == MSG_KEXINIT || msg == MSG_NEWKEYS || msg == MSG_KEX_ECDH_INIT;
}

/* Strict KEX (OpenSSH PROTOCOL, "kex-strict"): during the first exchange
 * only its own messages are allowed. Without it, the harmless ones may be
 * interleaved. */
static bool allowed_during_kex(uint8_t msg) {
    if (msg == MSG_DISCONNECT || is_kex_message(msg)) {
        return true;
    }

    return !conn.kex_strict && (msg == MSG_IGNORE || msg == MSG_DEBUG || msg == MSG_UNIMPLEMENTED);
}

static void handle_transport_message(uint8_t msg, const uint8_t *p, size_t n, uint32_t seq) {
    switch (msg) {
    case MSG_KEXINIT:
        if (conn.stage == STAGE_KEXINIT) {
            handle_kexinit(p, n, seq);
        } else if (conn.stage > STAGE_NEWKEYS) {
            disconnect(DISCONNECT_KEY_EXCHANGE_FAILED, "key re-exchange not supported");
        } else {
            protocol_error("unexpected KEXINIT");
        }
        break;

    case MSG_KEX_ECDH_INIT:
        if (conn.stage == STAGE_KEX_ECDH) {
            handle_kex_ecdh_init(p, n);
        } else {
            protocol_error("unexpected KEX_ECDH_INIT");
        }
        break;

    case MSG_NEWKEYS:
        if (conn.stage == STAGE_NEWKEYS) {
            handle_newkeys();
        } else {
            protocol_error("unexpected NEWKEYS");
        }
        break;

    default:
        send_unimplemented(seq);            /* RFC 4253 section 11.4 */
        break;
    }
}

static void handle_auth_message(uint8_t msg, const uint8_t *p, size_t n) {
    if (msg == MSG_SERVICE_REQUEST && conn.stage == STAGE_SERVICE) {
        handle_service_request(p, n);
    } else if (msg == MSG_USERAUTH_REQUEST && conn.stage == STAGE_USERAUTH) {
        handle_userauth_request(p, n);
    } else if (msg == MSG_USERAUTH_REQUEST && conn.stage >= STAGE_CHANNEL) {
        /* already logged in: RFC 4252 section 5.1 says ignore it */
    } else {
        protocol_error("unexpected authentication message");
    }
}

/* RFC 4252 section 6: nothing of the connection protocol before login */
static void handle_connection_message(uint8_t msg, const uint8_t *p, size_t n) {
    if (conn.stage < STAGE_CHANNEL) {
        protocol_error("connection message before login");
        return;
    }

    switch (msg) {
    case MSG_GLOBAL_REQUEST:        handle_global_request(p, n); break;
    case MSG_CHANNEL_OPEN:          handle_channel_open(p, n); break;
    case MSG_CHANNEL_REQUEST:       handle_channel_request(p, n); break;
    case MSG_CHANNEL_DATA:          handle_channel_data(p, n); break;
    case MSG_CHANNEL_WINDOW_ADJUST: handle_window_adjust(p, n); break;
    case MSG_CHANNEL_CLOSE:         handle_channel_close(); break;
    default:                        break;      /* EOF, extended data: nothing to do */
    }
}

static void handle_packet(const uint8_t *payload, size_t len, uint32_t seq) {
    uint8_t msg;

    if (len == 0) {
        protocol_error("empty packet");
        return;
    }

    if (conn.skip_next_packet) {
        conn.skip_next_packet = false;
        return;
    }

    msg = payload[0];

    if (in_initial_kex() && !allowed_during_kex(msg)) {
        protocol_error("unexpected message during key exchange");
        return;
    }

    if (msg == MSG_DISCONNECT) {
        conn.closing = true;
        server.session_open = false;
    } else if (msg == MSG_IGNORE || msg == MSG_DEBUG || msg == MSG_UNIMPLEMENTED) {
        /* nothing to do */
    } else if (msg >= MSG_KEXINIT && msg <= 49) {
        handle_transport_message(msg, payload, len, seq);
    } else if (msg == MSG_SERVICE_REQUEST || (msg >= MSG_USERAUTH_REQUEST && msg <= 79)) {
        handle_auth_message(msg, payload, len);
    } else if (msg >= MSG_GLOBAL_REQUEST && msg <= 127) {
        handle_connection_message(msg, payload, len);
    } else {
        send_unimplemented(seq);
    }
}

/* ------------------------------------------------------------------------- */
/* Console output and flow control                                           */
/* ------------------------------------------------------------------------- */

static uint32_t output_chunk_limit(void) {
    uint32_t limit = min_u32(conn.remote_window, min_u32(conn.remote_max_packet, CHANNEL_CHUNK_MAX));
    size_t overhead = 9 + 5 + PAD_MAX + MAC_LEN;

    if (conn.logout_waiting) {
        limit = min_u32(limit, conn.logout_output_left);   /* nothing written after the logout */
    }

    return out_room() > overhead ? min_u32(limit, (uint32_t) (out_room() - overhead)) : 0;
}

/* One CHANNEL_DATA, peeked from the ring straight into the packet */
static bool send_console_chunk(void) {
    uint32_t limit = output_chunk_limit();
    uint8_t *payload;
    uint32_t count;

    if (limit == 0 || (payload = packet_begin(9 + limit)) == NULL) {
        return false;
    }

    count = console_tx_peek(payload + 9, limit);
    if (count == 0) {
        return false;
    }

    payload[0] = MSG_CHANNEL_DATA;
    sshd_put_u32(payload + 1, conn.remote_channel);
    sshd_put_u32(payload + 5, count);
    packet_end(9 + count);

    console_tx_skip(count);
    if (conn.logout_waiting) {
        conn.logout_output_left -= count;
    }
    conn.remote_window -= count;
    server.stats.bytes_sent += count;
    return true;
}

static void send_console_output(void) {
    while (send_console_chunk()) {
    }
}

/* ------------------------------------------------------------------------- */
/* Logout                                                                    */
/* ------------------------------------------------------------------------- */

/* The three packets of send_session_end(), each with a payload of at most
 * SESSION_END_PAYLOAD_MAX bytes */
#define SESSION_END_PAYLOAD_MAX 32u
#define SESSION_END_ROOM        (3u * (5u + SESSION_END_PAYLOAD_MAX + PAD_MAX + MAC_LEN))

/* exit-status 0, then EOF and CLOSE (RFC 4254 sections 5.3 and 6.10): the
 * client ends as it would after a shell's exit, with status 0. The caller
 * makes sure SESSION_END_ROOM is free, so none of the three is dropped. */
static void send_session_end(void) {
    uint8_t buf[SESSION_END_PAYLOAD_MAX];
    sshd_wbuf_t w;

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_CHANNEL_REQUEST);
    sshd_w_u32(&w, conn.remote_channel);
    sshd_w_cstr(&w, "exit-status");
    sshd_w_u8(&w, 0);               /* no reply wanted */
    sshd_w_u32(&w, 0);
    (void) send_payload(&w);

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_CHANNEL_EOF);
    sshd_w_u32(&w, conn.remote_channel);
    (void) send_payload(&w);

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_CHANNEL_CLOSE);
    sshd_w_u32(&w, conn.remote_channel);
    (void) send_payload(&w);
    conn.close_sent = true;
}

/* The output queued when the logout was asked for goes first, however
 * many polls the client's window and TCP take to carry it, then the end
 * once the output buffer has room for all of it. Sent any earlier, the
 * end's packets could be dropped for lack of room and the client would see
 * the connection close without an exit status. Output written after the
 * logout is not sent. */
static void logout_poll(void) {
    if (!server.logout_requested) {
        return;
    }

    if (conn.stage != STAGE_OPEN || conn.closing) {
        server.logout_requested = false;
        return;
    }

    if (!conn.logout_waiting) {
        conn.logout_waiting = true;
        conn.logout_output_left = console_tx_count();
    }
    if (conn.logout_output_left > 0 || out_room() < SESSION_END_ROOM) {
        return;
    }

    server.logout_requested = false;
    send_session_end();
    conn.closing = true;
    server.session_open = false;
}

/* Reopen the window once the application has read half the ring */
static void adjust_local_window(void) {
    uint32_t free_bytes = console_rx_free();
    uint32_t grant = free_bytes > conn.local_window ? free_bytes - conn.local_window : 0;
    uint8_t buf[9];
    sshd_wbuf_t w;

    if (grant < PICO_USB_NCM_SSHD_RX_BUFFER_SIZE / 2) {
        return;
    }

    sshd_w_init(&w, buf, sizeof buf);
    sshd_w_u8(&w, MSG_CHANNEL_WINDOW_ADJUST);
    sshd_w_u32(&w, conn.remote_channel);
    sshd_w_u32(&w, grant);

    if (send_payload(&w)) {
        conn.local_window += grant;
    }
}

/* ------------------------------------------------------------------------- */
/* TCP                                                                       */
/* ------------------------------------------------------------------------- */

/* --- callbacks: async context --- */

static uint16_t on_received(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len, void *context) {
    uint16_t n = (uint16_t) min_u32(len, TCP_IN_SIZE - tcp.in_len);

    (void) context;

    if (connection != tcp.connection) {
        return len;                 /* being closed: discard */
    }

    memcpy(tcp_in + tcp.in_len, data, n);
    tcp.in_len = (uint16_t) (tcp.in_len + n);
    return n;
}

static void on_peer_closed(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    if (connection == tcp.connection) {
        tcp.peer_closed = true;
    }
}

static void on_closed(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context) {
    (void) reason;
    (void) context;

    if (connection == tcp.connection) {
        tcp.connection = NULL;
        tcp.gone = true;
    }
}

/* A connection is busy until the poll has let it go. An existing one is
 * kept and the new one refused with a reset: replacing it would let anyone
 * who can reach the port end a logged-in session. */
static bool connection_busy(void) {
    return tcp.connection != NULL || tcp.accepted || conn.stage != STAGE_IDLE;
}

static void on_connected(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    if (connection_busy()) {
        server.stats.refused++;
        ipv4_tcp_abort(connection);
        return;
    }

    server.stats.connections++;
    ipv4_tcp_set_no_delay(connection, true);    /* a keystroke's echo should not wait */

    tcp.connection = connection;
    tcp.in_len = 0;
    tcp.peer_closed = false;
    tcp.accepted = true;
}

static const ipv4_tcp_handlers_t tcp_handlers = {
    .connected = on_connected,
    .received = on_received,
    .peer_closed = on_peer_closed,
    .closed = on_closed,
    .receive_space = TCP_IN_SIZE,
};

/* --- the same events, taken up by the poll --- */

/* The identification line and our KEXINIT go first, unprompted */
static bool connection_start(void) {
    connection_forget();
    conn.stage = STAGE_VERSION;
    conn.connected_ms = now_ms();

    return queue_version() && queue_kexinit();
}

typedef struct {
    bool gone;
    bool accepted;
    bool peer_closed;
} tcp_events_t;

/* Under the lock: input into in_buf, and what the callbacks noted. The
 * client's end of data counts once the bytes before it have all been
 * taken. An accepted connection that has closed again by now is not
 * started. */
/* Received bytes only: a connection's arrival, close or loss is left to
 * take_tcp_events() in usb_ncm_sshd_poll() */
static void take_tcp_input(void) {
    lock_tcp();
    take_pending_input();
    unlock_tcp();
}

static tcp_events_t take_tcp_events(void) {
    tcp_events_t events;

    lock_tcp();
    take_pending_input();
    events.gone = tcp.gone;
    events.accepted = tcp.accepted && tcp.connection != NULL;
    events.peer_closed = tcp.peer_closed && tcp.in_len == 0;
    tcp.gone = false;
    tcp.accepted = false;
    if (events.peer_closed) {
        tcp.peer_closed = false;
    }
    unlock_tcp();

    return events;
}

static void start_accepted(void) {
    if (!connection_start()) {
        close_client(true);
        return;
    }

    flush_output();
}

static void client_finished(void) {
    conn.closing = true;
    server.session_open = false;
}

static bool open_listener(uint16_t port) {
    bool listening;

    lock_tcp();
    listening = ipv4_tcp_listen(port, &tcp_handlers, NULL);
    unlock_tcp();

    return listening;
}

/* ------------------------------------------------------------------------- */
/* Poll                                                                      */
/* ------------------------------------------------------------------------- */

static void process_input(void) {
    if (conn.stage == STAGE_VERSION) {
        handle_version();
    }

    while (conn.stage > STAGE_VERSION && !conn.closing && !conn.auth_reply_pending
           && out_room() >= OUT_RESERVE && process_one_packet()) {
    }
}

static void enforce_login_grace(void) {
    if (conn.stage != STAGE_IDLE && conn.stage < STAGE_CHANNEL && !conn.closing
        && now_ms() - conn.connected_ms > PICO_USB_NCM_SSHD_LOGIN_GRACE_MS) {
        disconnect(DISCONNECT_BY_APPLICATION, "login timeout");
    }
}

static void finish_closing(void) {
    if (conn.closing && out_len == 0) {
        close_client(false);
    }
}

static void connection_poll(void) {
    auth_delay_poll();
    process_input();
    enforce_login_grace();

    if (conn.stage == STAGE_OPEN && !conn.closing) {
        adjust_local_window();
        send_console_output();
        logout_poll();
    }

    flush_output();
    finish_closing();
}

/* A connection gone at the TCP level (reset, timed out, link down) is
 * forgotten before a new one is started */
static void take_events(void) {
    tcp_events_t events = take_tcp_events();

    if (events.gone) {
        connection_forget();
    }
    if (events.accepted) {
        start_accepted();
    }
    if (events.peer_closed && conn.stage != STAGE_IDLE) {
        client_finished();
    }
}

/* Neither poll is re-entered from a stdio read inside a callback it causes */
static bool poll_running;

void usb_ncm_sshd_poll(void) {
    if (!server.initialised || poll_running) {
        return;
    }

    poll_running = true;
    sshd_rng_reseed_if_due();
    take_events();
    if (conn.stage != STAGE_IDLE) {
        connection_poll();
    }
    poll_running = false;
}

/* For stdio: moves console data in an open session and nothing else. A new
 * connection, its key exchange and login wait for usb_ncm_sshd_poll(), so
 * a printf() deep in the application never carries the elliptic-curve
 * arithmetic on its stack. */
void sshd_poll_console(void) {
    if (!server.initialised || poll_running || conn.stage != STAGE_OPEN || conn.closing) {
        return;
    }

    poll_running = true;
    take_tcp_input();
    process_input();
    if (conn.stage == STAGE_OPEN && !conn.closing) {
        adjust_local_window();
        send_console_output();
    }
    flush_output();
    poll_running = false;
}

/* ------------------------------------------------------------------------- */
/* Public                                                                    */
/* ------------------------------------------------------------------------- */

static bool config_valid(const usb_ncm_sshd_config_t *config) {
    return config != NULL && config->user != NULL && config->password_sha256 != NULL;
}

bool usb_ncm_sshd_init(const usb_ncm_sshd_config_t *config) {
    if (server.initialised || !config_valid(config) || ipv4_context() == NULL) {
        return false;
    }

    server.config = *config;

    /* Once only: each critical_section_init() claims a hardware spin lock */
    if (!server.lock_ready) {
        critical_section_init(&server.lock);
        server.lock_ready = true;
    }

    usb_ring_buffer_init(&server.tx, tx_storage, sizeof tx_storage);
    usb_ring_buffer_init(&server.rx, rx_storage, sizeof rx_storage);
    server.poll_core = (uint8_t) get_core_num();
    tcp.context = ipv4_context();

    if (!sshd_hostkey_init()) {
        return false;
    }

    server.initialised = open_listener(config->port != 0 ? config->port : PICO_USB_NCM_SSHD_PORT);
    return server.initialised;
}

bool usb_ncm_sshd_connected(void) {
    return server.session_open;
}

void usb_ncm_sshd_logout(void) {
    server.logout_requested = true;
}

/* Before a session the ring keeps the newest output, for replay after
 * login; during one, what does not fit is dropped and counted */
uint32_t usb_ncm_sshd_write(const uint8_t *data, uint32_t len) {
    uint32_t taken = len;

    if (!server.initialised || len == 0) {
        return 0;
    }

    critical_section_enter_blocking(&server.lock);

    if (server.session_open) {
        taken = usb_ring_buffer_write(&server.tx, data, len);
        server.stats.tx_dropped += len - taken;
    } else {
        uint32_t capacity = usb_ring_buffer_capacity(&server.tx);
        uint32_t keep = min_u32(len, capacity);
        uint32_t free_bytes = usb_ring_buffer_free(&server.tx);

        if (keep > free_bytes) {
            usb_ring_buffer_skip(&server.tx, keep - free_bytes);
            server.stats.tx_overwritten += keep - free_bytes;
        }
        server.stats.tx_overwritten += len - keep;
        usb_ring_buffer_write(&server.tx, data + (len - keep), keep);
    }

    critical_section_exit(&server.lock);
    return taken;
}

uint32_t usb_ncm_sshd_read(uint8_t *data, uint32_t len) {
    uint32_t count;

    if (!server.initialised) {
        return 0;
    }

    critical_section_enter_blocking(&server.lock);
    count = usb_ring_buffer_read(&server.rx, data, len);
    critical_section_exit(&server.lock);

    return count;
}

int usb_ncm_sshd_read_char(void) {
    uint8_t c;

    return usb_ncm_sshd_read(&c, 1) == 1 ? c : -1;
}

const usb_ncm_sshd_stats_t *usb_ncm_sshd_get_stats(void) {
    return &server.stats;
}

void usb_ncm_sshd_host_key_fingerprint(char *buf) {
    uint8_t digest[32];

    buf[0] = '\0';
    if (!server.initialised) {
        return;
    }

    sshd_sha256(sshd_hostkey_blob(), SSHD_HOSTKEY_BLOB_SIZE, digest);
    memcpy(buf, "SHA256:", 7);
    sshd_base64_unpadded(digest, sizeof digest, buf + 7);
}

bool sshd_on_poll_context(void) {
    return server.initialised && get_core_num() == server.poll_core && __get_current_exception() == 0;
}
