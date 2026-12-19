/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SSH-2 client on lib_pico_ipv4's TCP. See usb_ncm_ssh.h for what is
 * supported and how to use it.
 *
 * Structure: a stage machine. The TCP callbacks run in the IP stack's
 * async context and only buffer received bytes (tcp_in) and note events;
 * all parsing, key exchange and packet building happen in
 * usb_ncm_ssh_poll() in thread code, without the context's lock, so the
 * elliptic-curve work does not hold up the stack. The poll takes the lock
 * only to move bytes between tcp_in and wire_in, to hand wire_out to TCP,
 * and to read what the callbacks noted. Crypto is mbedTLS from the Pico
 * SDK.
 *
 * Wire layout (RFC 4253): every packet is
 *   uint32 packet_length | byte padding_length | payload | random padding
 * and after NEWKEYS, the packet is AES-128-CTR encrypted with the MAC
 * (HMAC-SHA-256 over sequence number and the plaintext packet) appended
 * unencrypted. Both directions keep their own sequence number and cipher
 * stream, and the stream position is kept across packets.
 */

#include "usb_ncm_ssh.h"

#include "ipv4_tcp.h"

#include "pico/async_context.h"
#include "pico/time.h"


#include "mbedtls/aes.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Constants                                                                 */
/* ------------------------------------------------------------------------- */

#define SSH_CLIENT_VERSION      "SSH-2.0-PicoUSB_0.1"

#define SSH_KEX_NAME            "curve25519-sha256"
#define SSH_HOSTKEY_NAME        "ecdsa-sha2-nistp256"
#define SSH_CIPHER_NAME         "aes128-ctr"
#define SSH_MAC_NAME            "hmac-sha2-256"
#define SSH_COMP_NAME           "none"

#define SSH_MAC_LEN             32u
#define SSH_AES_BLOCK           16u
#define SSH_CIPHER_KEY_LEN      16u

/* Largest packet we accept: packet_length, which excludes its own field.
 * The channel's packets are kept below it by what we advertise; the
 * largest others from OpenSSH are a banner, KEXINIT (about 1.1 KB) and
 * the host keys announced after login (about 0.6 KB). */
#define SSH_MAX_PACKET          PICO_USB_NCM_SSH_MAX_PACKET
#define SSH_CHANNEL_MAX_PACKET  (SSH_MAX_PACKET - 64u)  /* what we advertise */
#define SSH_WIRE_IN_SIZE        (SSH_MAX_PACKET + 4u + SSH_MAC_LEN + 64u)

/* Payloads we build: channel data in pieces of SSH_MAX_CHUNK, and the user
 * name, password and command, which must fit with their headers */
#define SSH_MAX_CHUNK           1024u
#define SSH_TX_PAYLOAD_MAX      (SSH_MAX_CHUNK + 64u)

/* Packets queued for TCP: room for two of the largest we build, length,
 * padding and MAC included, and more than TCP's send buffer takes at once */
#define SSH_TX_PACKET_MAX       (4u + 1u + SSH_TX_PAYLOAD_MAX + 2u * SSH_AES_BLOCK + SSH_MAC_LEN)
#define SSH_WIRE_OUT_SIZE       3072u

#define SSH_VERSION_MAX         255u
#define SSH_KMPINT_MAX          40u     /* 4 bytes of length, 0x00, 32 bytes */
#define SSH_DEFAULT_TIMEOUT_MS  30000u
#define SSH_DEFAULT_PORT        22u
#define SSH_RX_SIZE             PICO_USB_NCM_SSH_RX_BUFFER_SIZE
#define SSH_TCP_IN_SIZE         2920u   /* received, not yet taken by the poll: two segments */

/* RFC 4253 message numbers, and the RFC 4254 channel ones */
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
#define MSG_USERAUTH_BANNER             53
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

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

typedef enum {
    STAGE_IDLE,
    STAGE_TCP_CONNECTING,
    STAGE_VERSION,          /* waiting for the server's identification line */
    STAGE_KEXINIT,          /* waiting for the server's KEXINIT */
    STAGE_KEX_REPLY,        /* waiting for KEX_ECDH_REPLY */
    STAGE_NEWKEYS,          /* waiting for the server's NEWKEYS */
    STAGE_SERVICE,          /* waiting for SERVICE_ACCEPT */
    STAGE_USERAUTH,         /* waiting for the password result */
    STAGE_CHANNEL_OPEN,     /* waiting for CHANNEL_OPEN_CONFIRMATION */
    STAGE_CHANNEL_REQUEST,  /* waiting for exec / shell to be accepted */
    STAGE_OPEN,
    STAGE_CLOSED,
    STAGE_FAILED,
} ssh_stage_t;

_Static_assert(SSH_MAX_PACKET >= 1536u, "PICO_USB_NCM_SSH_MAX_PACKET: a server KEXINIT needs about 1.1 KB");
_Static_assert(SSH_WIRE_OUT_SIZE >= 2u * SSH_TX_PACKET_MAX, "wire_out holds two packets");

/* Large buffers kept apart from the small state so that a reset is cheap.
 * Packets are decrypted in place in wire_in and built, MACed and encrypted
 * in place in wire_out. */
static uint8_t wire_in[SSH_WIRE_IN_SIZE];
static uint8_t wire_out[SSH_WIRE_OUT_SIZE];
static uint8_t tx_plain[SSH_TX_PAYLOAD_MAX];  /* payload scratch, built by callers */
static uint8_t kexinit_c[256];
static uint8_t rx_ring[SSH_RX_SIZE];

/* Written by the received callback, in the async context; emptied by the
 * poll under the context's lock */
static uint8_t tcp_in[SSH_TCP_IN_SIZE];

static struct {
    usb_ncm_ssh_config_t cfg;
    ssh_stage_t stage;
    const char *error;
    uint32_t started_ms;

    /* TCP: written by the callbacks in the async context, read by the poll
     * under the context's lock */
    async_context_t *context;
    ipv4_tcp_connection_t *connection;
    uint16_t tcp_in_len;
    bool tcp_connected;         /* the connected callback has run */
    bool remote_closed;         /* FIN from the server, acted on in poll */
    bool tcp_gone;              /* the closed callback has run */
    ipv4_tcp_close_reason_t tcp_gone_reason;

    /* transport */
    size_t wire_in_len;
    size_t wire_out_len;
    char server_version[SSH_VERSION_MAX + 1];
    size_t server_version_len;
    size_t kexinit_c_len;
    mbedtls_sha256_context hash;    /* exchange hash, fed from the server's KEXINIT on */
    bool skip_next_packet;      /* the server's guessed KEX packet, if wrong */
    bool out_encrypted;
    bool in_encrypted;
    uint32_t out_seq;
    uint32_t in_seq;

    /* keys: out = client to server, in = server to client */
    mbedtls_aes_context out_aes;
    mbedtls_aes_context in_aes;
    uint8_t out_mac_key[32];
    uint8_t in_mac_key[32];
    uint8_t out_counter[16];
    uint8_t out_stream[16];
    size_t out_stream_off;
    uint8_t in_counter[16];
    uint8_t in_stream[16];
    size_t in_stream_off;
    uint8_t kmpint[SSH_KMPINT_MAX];
    size_t kmpint_len;
    uint8_t exchange_hash[32];
    uint8_t session_id[32];
    bool have_session_id;

    /* channel */
    mbedtls_ecdh_context ecdh;
    uint8_t q_c[32];            /* our ephemeral public key, as sent */
    uint32_t remote_channel;
    uint32_t remote_window;     /* bytes we may still send */
    uint32_t remote_max_packet;
    uint32_t local_window;      /* bytes the server may still send */
    uint32_t rx_head;
    uint32_t rx_count;
    int exit_status;
} ssh;

static mbedtls_entropy_context entropy;
static mbedtls_ctr_drbg_context drbg;
static bool drbg_ready;

/* ------------------------------------------------------------------------- */
/* Byte buffers (RFC 4251 encodings)                                         */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint8_t *p;
    size_t cap;
    size_t len;
    bool ok;
} wbuf_t;

static void w_init(wbuf_t *w, uint8_t *p, size_t cap) {
    w->p = p;
    w->cap = cap;
    w->len = 0;
    w->ok = true;
}

static void w_bytes(wbuf_t *w, const void *d, size_t n) {
    if (!w->ok || n > w->cap - w->len) {
        w->ok = false;
        return;
    }
    memcpy(w->p + w->len, d, n);
    w->len += n;
}

static void w_u8(wbuf_t *w, uint8_t v) {
    w_bytes(w, &v, 1);
}

static void w_u32(wbuf_t *w, uint32_t v) {
    uint8_t b[4] = { (uint8_t) (v >> 24), (uint8_t) (v >> 16), (uint8_t) (v >> 8), (uint8_t) v };
    w_bytes(w, b, 4);
}

static void w_str(wbuf_t *w, const void *d, size_t n) {
    w_u32(w, (uint32_t) n);
    w_bytes(w, d, n);
}

static void w_cstr(wbuf_t *w, const char *s) {
    w_str(w, s, strlen(s));
}

/* mpint: big-endian two's complement with no redundant leading zeros, and
 * a zero byte in front when the top bit would otherwise read as a sign */
static void w_mpint(wbuf_t *w, const uint8_t *d, size_t n) {
    while (n > 0 && *d == 0) {
        d++;
        n--;
    }
    if (n == 0) {
        w_u32(w, 0);
        return;
    }
    if (d[0] & 0x80u) {
        w_u32(w, (uint32_t) n + 1);
        w_u8(w, 0);
    } else {
        w_u32(w, (uint32_t) n);
    }
    w_bytes(w, d, n);
}

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t pos;
    bool ok;
} rbuf_t;

static void r_init(rbuf_t *r, const uint8_t *p, size_t len) {
    r->p = p;
    r->len = len;
    r->pos = 0;
    r->ok = true;
}

static uint8_t r_u8(rbuf_t *r) {
    if (!r->ok || r->len - r->pos < 1) {
        r->ok = false;
        return 0;
    }
    return r->p[r->pos++];
}

static uint32_t r_u32(rbuf_t *r) {
    uint32_t v = 0;

    if (!r->ok || r->len - r->pos < 4) {
        r->ok = false;
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        v = (v << 8) | r->p[r->pos++];
    }
    return v;
}

/* A string, as a pointer into the buffer and its length */
static const uint8_t *r_str(rbuf_t *r, size_t *n) {
    uint32_t len = r_u32(r);

    if (!r->ok || len > r->len - r->pos) {
        r->ok = false;
        *n = 0;
        return NULL;
    }
    const uint8_t *d = r->p + r->pos;
    r->pos += len;
    *n = len;
    return d;
}

static void r_skip(rbuf_t *r, size_t n) {
    if (!r->ok || n > r->len - r->pos) {
        r->ok = false;
        return;
    }
    r->pos += n;
}

/* A comma-separated name-list contains name */
static bool list_has(const uint8_t *list, size_t n, const char *name) {
    size_t name_len = strlen(name);
    size_t start = 0;

    for (size_t i = 0; i <= n; i++) {
        if (i == n || list[i] == ',') {
            if (i - start == name_len && memcmp(list + start, name, name_len) == 0) {
                return true;
            }
            start = i + 1;
        }
    }
    return false;
}

/* The first name of a name-list, which is the server's preferred choice */
static bool list_first_is(const uint8_t *list, size_t n, const char *name) {
    size_t name_len = strlen(name);
    size_t end = 0;

    while (end < n && list[end] != ',') {
        end++;
    }
    return end == name_len && memcmp(list, name, name_len) == 0;
}

/* ------------------------------------------------------------------------- */
/* Crypto helpers                                                            */
/* ------------------------------------------------------------------------- */

/* As in the server (sshd_crypto.c): reseeds come from usb_ncm_ssh_poll()
 * after this many requests, so none runs below usb_ncm_ssh_write(); the
 * DRBG's own reseed is only a safety net */
#define RESEED_AFTER_REQUESTS   4096u
#define SAFETY_RESEED_INTERVAL  (16 * (int) RESEED_AFTER_REQUESTS)

static uint32_t drbg_requests;          /* since the last reseed */

static bool ensure_drbg(void) {
    static const char personal[] = "pico_usb_ncm_ssh";

    if (!drbg_ready) {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        drbg_ready = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                                           (const unsigned char *) personal,
                                           sizeof personal - 1) == 0;
        if (drbg_ready) {
            mbedtls_ctr_drbg_set_reseed_interval(&drbg, SAFETY_RESEED_INTERVAL);
        } else {
            mbedtls_ctr_drbg_free(&drbg);
            mbedtls_entropy_free(&entropy);
        }
    }
    return drbg_ready;
}

static void reseed_if_due(void) {
    if (drbg_ready && drbg_requests >= RESEED_AFTER_REQUESTS
        && mbedtls_ctr_drbg_reseed(&drbg, NULL, 0) == 0) {
        drbg_requests = 0;
    }
}

static int rng_adapter(void *p, unsigned char *out, size_t n) {
    drbg_requests++;
    return mbedtls_ctr_drbg_random(p, out, n);
}

static void random_bytes(uint8_t *out, size_t n) {
    drbg_requests++;
    mbedtls_ctr_drbg_random(&drbg, out, n);
}

static void sha256_of(const uint8_t *d, size_t n, uint8_t out[32]) {
    mbedtls_sha256(d, n, out, 0);
}

/* False if mbedTLS could not compute it (mbedtls_md_setup() allocates
 * from the heap); out is then zero, never left as an earlier MAC */
static bool hmac_sha256(const uint8_t key[32], uint32_t seq, const uint8_t *data, size_t n,
                        uint8_t out[32]) {
    mbedtls_md_context_t md;
    uint8_t seq_be[4] = { (uint8_t) (seq >> 24), (uint8_t) (seq >> 16), (uint8_t) (seq >> 8),
                          (uint8_t) seq };
    bool ok;

    memset(out, 0, 32);
    mbedtls_md_init(&md);
    ok = mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) == 0
         && mbedtls_md_hmac_starts(&md, key, 32) == 0
         && mbedtls_md_hmac_update(&md, seq_be, 4) == 0
         && mbedtls_md_hmac_update(&md, data, n) == 0
         && mbedtls_md_hmac_finish(&md, out) == 0;
    mbedtls_md_free(&md);

    if (!ok) {
        memset(out, 0, 32);
    }
    return ok;
}

/* Constant-time comparison, for MACs */
static bool mac_equal(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;

    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t) (a[i] ^ b[i]);
    }
    return diff == 0;
}

/* ------------------------------------------------------------------------- */
/* Failure, and the TCP side                                                 */
/* ------------------------------------------------------------------------- */

static uint32_t now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

static void lock_tcp(void) {
    async_context_acquire_lock_blocking(ssh.context);
}

static void unlock_tcp(void) {
    async_context_release_lock(ssh.context);
}

/* Callbacks for a connection that has been closed or replaced are
 * ignored: it is no longer ssh.connection */
static void close_tcp(bool abort_now) {
    if (ssh.context == NULL) {
        return;
    }

    lock_tcp();
    if (ssh.connection != NULL) {
        ipv4_tcp_connection_t *connection = ssh.connection;

        ssh.connection = NULL;
        if (abort_now) {
            ipv4_tcp_abort(connection);
        } else {
            ipv4_tcp_close(connection);
        }
    }
    ssh.tcp_in_len = 0;
    unlock_tcp();
}

/* Keys, cipher and MAC state, the session id and the plaintext scratch
 * buffers. What the application has still to read in rx_ring stays. */
static void wipe_secrets(void) {
    mbedtls_aes_free(&ssh.out_aes);
    mbedtls_aes_free(&ssh.in_aes);
    mbedtls_aes_init(&ssh.out_aes);
    mbedtls_aes_init(&ssh.in_aes);
    mbedtls_ecdh_free(&ssh.ecdh);
    mbedtls_ecdh_init(&ssh.ecdh);

    mbedtls_platform_zeroize(ssh.out_mac_key, sizeof ssh.out_mac_key);
    mbedtls_platform_zeroize(ssh.in_mac_key, sizeof ssh.in_mac_key);
    mbedtls_platform_zeroize(ssh.out_counter, sizeof ssh.out_counter);
    mbedtls_platform_zeroize(ssh.out_stream, sizeof ssh.out_stream);
    mbedtls_platform_zeroize(ssh.in_counter, sizeof ssh.in_counter);
    mbedtls_platform_zeroize(ssh.in_stream, sizeof ssh.in_stream);
    mbedtls_platform_zeroize(ssh.kmpint, sizeof ssh.kmpint);
    mbedtls_platform_zeroize(ssh.exchange_hash, sizeof ssh.exchange_hash);
    mbedtls_platform_zeroize(ssh.session_id, sizeof ssh.session_id);
    ssh.kmpint_len = 0;
    ssh.have_session_id = false;

    mbedtls_sha256_free(&ssh.hash);
    mbedtls_platform_zeroize(tx_plain, sizeof tx_plain);
    mbedtls_platform_zeroize(wire_in, sizeof wire_in);
}

/* Into STAGE_CLOSED or STAGE_FAILED: nothing more is sent or read */
static void end_session(ssh_stage_t stage, const char *error) {
    ssh.stage = stage;
    ssh.error = error;
    wipe_secrets();
}

static void fail(const char *reason) {
    if (ssh.stage == STAGE_FAILED || ssh.stage == STAGE_CLOSED) {
        return;
    }
    end_session(STAGE_FAILED, reason);
    close_tcp(true);
}

/* Moves received input into wire_in as far as there is room, and gives the
 * server back that much window. What does not fit stays in tcp_in, so the
 * window stays closed and the server holds the rest. Under the lock. */
static void drain_input(void) {
    size_t room = SSH_WIRE_IN_SIZE - ssh.wire_in_len;
    size_t n = ssh.tcp_in_len < room ? ssh.tcp_in_len : room;

    if (n == 0) {
        return;
    }

    memcpy(wire_in + ssh.wire_in_len, tcp_in, n);
    ssh.wire_in_len += n;
    memmove(tcp_in, tcp_in + n, ssh.tcp_in_len - n);
    ssh.tcp_in_len = (uint16_t) (ssh.tcp_in_len - n);

    if (ssh.connection != NULL) {
        ipv4_tcp_set_receive_space(ssh.connection, (uint16_t) (SSH_TCP_IN_SIZE - ssh.tcp_in_len));
    }
}

/* --- TCP callbacks: async context --- */

static uint16_t on_received(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len, void *context) {
    uint16_t room = (uint16_t) (SSH_TCP_IN_SIZE - ssh.tcp_in_len);
    uint16_t n = len < room ? len : room;

    (void) context;

    if (connection != ssh.connection) {
        return len;                     /* being closed: discard */
    }

    memcpy(tcp_in + ssh.tcp_in_len, data, n);
    ssh.tcp_in_len = (uint16_t) (ssh.tcp_in_len + n);
    return n;
}

static void on_connected(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    if (connection == ssh.connection) {
        ssh.tcp_connected = true;
    }
}

static void on_peer_closed(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    if (connection == ssh.connection) {
        ssh.remote_closed = true;       /* acted on in poll, not in this callback */
    }
}

static void on_closed(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context) {
    (void) context;

    if (connection == ssh.connection) {
        ssh.connection = NULL;
        ssh.tcp_gone = true;
        ssh.tcp_gone_reason = reason;
    }
}

static const ipv4_tcp_handlers_t tcp_handlers = {
    .connected = on_connected,
    .received = on_received,
    .peer_closed = on_peer_closed,
    .closed = on_closed,
    .receive_space = SSH_TCP_IN_SIZE,
};

/* --- the same events, taken up by the poll --- */

static const char *close_reason_text(ipv4_tcp_close_reason_t reason) {
    switch (reason) {
    case IPV4_TCP_REFUSED:
        return "TCP connect refused";
    case IPV4_TCP_RESET:
        return "connection reset";
    case IPV4_TCP_TIMED_OUT:
        return "connection timed out";
    case IPV4_TCP_LINK_DOWN:
        return "USB link is down";
    default:
        return "connection lost";
    }
}

static void tcp_gone(ipv4_tcp_close_reason_t reason) {
    if (ssh.stage == STAGE_OPEN) {
        end_session(STAGE_CLOSED, close_reason_text(reason));
    } else {
        fail(close_reason_text(reason));
    }
}

/* The identification line is sent before any packet, unencrypted */
static void tcp_connected(void) {
    size_t n = strlen(SSH_CLIENT_VERSION) + 2;

    if (n <= sizeof wire_out - ssh.wire_out_len) {
        memcpy(wire_out + ssh.wire_out_len, SSH_CLIENT_VERSION "\r\n", n);
        ssh.wire_out_len += n;
    }
    ssh.stage = STAGE_VERSION;
}

typedef struct {
    bool connected;
    bool gone;
    ipv4_tcp_close_reason_t gone_reason;
    bool remote_closed;
} tcp_events_t;

/* Under the lock: input into wire_in, and what the callbacks noted. A FIN
 * counts once the bytes before it have all been taken. */
static tcp_events_t take_tcp_events(void) {
    tcp_events_t events;

    lock_tcp();
    drain_input();
    events.connected = ssh.tcp_connected;
    events.gone = ssh.tcp_gone;
    events.gone_reason = ssh.tcp_gone_reason;
    events.remote_closed = ssh.remote_closed && ssh.tcp_in_len == 0;
    ssh.tcp_connected = false;
    ssh.tcp_gone = false;
    if (events.remote_closed) {
        ssh.remote_closed = false;
    }
    unlock_tcp();

    return events;
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

/* The MAC over the plaintext packet appended, then the packet encrypted */
static bool encrypt_in_place(uint8_t *packet, size_t total) {
    if (!hmac_sha256(ssh.out_mac_key, ssh.out_seq, packet, total, packet + total)) {
        return false;
    }
    mbedtls_aes_crypt_ctr(&ssh.out_aes, total, &ssh.out_stream_off, ssh.out_counter,
                          ssh.out_stream, packet, packet);
    return true;
}

/* Builds one packet around payload at the end of wire_out, and MACs and
 * encrypts it there once the keys are in. Returns false, with nothing sent
 * or advanced, if the packet does not fit. */
static bool send_payload(const uint8_t *payload, size_t len) {
    size_t block = ssh.out_encrypted ? SSH_AES_BLOCK : 8;
    size_t pad = block - ((5 + len) % block);

    if (pad < 4) {
        pad += block;
    }
    size_t packet_len = 1 + len + pad;
    size_t total = 4 + packet_len;
    size_t mac = ssh.out_encrypted ? SSH_MAC_LEN : 0;

    if (packet_len > SSH_MAX_PACKET || total + mac > SSH_WIRE_OUT_SIZE - ssh.wire_out_len) {
        return false;
    }

    uint8_t *packet = wire_out + ssh.wire_out_len;
    packet[0] = (uint8_t) (packet_len >> 24);
    packet[1] = (uint8_t) (packet_len >> 16);
    packet[2] = (uint8_t) (packet_len >> 8);
    packet[3] = (uint8_t) packet_len;
    packet[4] = (uint8_t) pad;
    memcpy(packet + 5, payload, len);
    random_bytes(packet + 5 + len, pad);

    if (ssh.out_encrypted && !encrypt_in_place(packet, total)) {
        mbedtls_platform_zeroize(packet, total);
        fail("MAC computation failed");
        return false;
    }
    ssh.wire_out_len += total + mac;
    ssh.out_seq++;
    return true;
}

/* What TCP's send buffer does not take stays in wire_out for the next poll */
static void flush_output(void) {
    if (ssh.context == NULL || ssh.wire_out_len == 0) {
        return;
    }

    lock_tcp();
    if (ssh.connection != NULL) {
        uint16_t n = ssh.wire_out_len > 0xFFFF ? 0xFFFF : (uint16_t) ssh.wire_out_len;
        uint16_t taken = ipv4_tcp_send(ssh.connection, wire_out, n);

        memmove(wire_out, wire_out + taken, ssh.wire_out_len - taken);
        ssh.wire_out_len -= taken;
    }
    unlock_tcp();
}

/* ------------------------------------------------------------------------- */
/* Keys                                                                      */
/* ------------------------------------------------------------------------- */

/* RFC 4253 section 7.2: K1 = HASH(K || H || letter || session_id) */
static void derive(uint8_t letter, uint8_t *out, size_t n) {
    mbedtls_sha256_context sha;
    uint8_t block[32];

    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    mbedtls_sha256_update(&sha, ssh.kmpint, ssh.kmpint_len);
    mbedtls_sha256_update(&sha, ssh.exchange_hash, 32);
    mbedtls_sha256_update(&sha, &letter, 1);
    mbedtls_sha256_update(&sha, ssh.session_id, 32);
    mbedtls_sha256_finish(&sha, block);
    mbedtls_sha256_free(&sha);

    memcpy(out, block, n);
    mbedtls_platform_zeroize(block, sizeof block);
}

/* Once the keys are derived, nothing that gave them is needed: K, H
 * itself, and the ephemeral ECDH key. The
 * session id stays, for a later key exchange. */
static void forget_key_exchange(void) {
    mbedtls_platform_zeroize(ssh.kmpint, sizeof ssh.kmpint);
    ssh.kmpint_len = 0;
    mbedtls_platform_zeroize(ssh.exchange_hash, sizeof ssh.exchange_hash);
    mbedtls_ecdh_free(&ssh.ecdh);
    mbedtls_ecdh_init(&ssh.ecdh);
}

static void install_keys(void) {
    uint8_t key[SSH_CIPHER_KEY_LEN];
    uint8_t iv[SSH_AES_BLOCK];

    /* client to server: IV 'A', key 'C', MAC 'E' */
    derive('A', iv, SSH_AES_BLOCK);
    derive('C', key, SSH_CIPHER_KEY_LEN);
    derive('E', ssh.out_mac_key, 32);
    mbedtls_aes_setkey_enc(&ssh.out_aes, key, 128);
    memcpy(ssh.out_counter, iv, SSH_AES_BLOCK);
    memset(ssh.out_stream, 0, SSH_AES_BLOCK);
    ssh.out_stream_off = 0;

    /* server to client: IV 'B', key 'D', MAC 'F' */
    derive('B', iv, SSH_AES_BLOCK);
    derive('D', key, SSH_CIPHER_KEY_LEN);
    derive('F', ssh.in_mac_key, 32);
    mbedtls_aes_setkey_enc(&ssh.in_aes, key, 128);
    memcpy(ssh.in_counter, iv, SSH_AES_BLOCK);
    memset(ssh.in_stream, 0, SSH_AES_BLOCK);
    ssh.in_stream_off = 0;

    mbedtls_platform_zeroize(key, sizeof key);
    mbedtls_platform_zeroize(iv, sizeof iv);
    forget_key_exchange();
}

/* ------------------------------------------------------------------------- */
/* Handshake                                                                 */
/* ------------------------------------------------------------------------- */

static bool send_kexinit(void) {
    wbuf_t w;

    uint8_t cookie[16];

    random_bytes(cookie, sizeof cookie);
    w_init(&w, kexinit_c, sizeof kexinit_c);
    w_u8(&w, MSG_KEXINIT);
    w_bytes(&w, cookie, sizeof cookie);
    w_cstr(&w, SSH_KEX_NAME);
    w_cstr(&w, SSH_HOSTKEY_NAME);
    w_cstr(&w, SSH_CIPHER_NAME);       /* encryption, client to server */
    w_cstr(&w, SSH_CIPHER_NAME);       /* encryption, server to client */
    w_cstr(&w, SSH_MAC_NAME);
    w_cstr(&w, SSH_MAC_NAME);
    w_cstr(&w, SSH_COMP_NAME);
    w_cstr(&w, SSH_COMP_NAME);
    w_str(&w, "", 0);                  /* languages, client to server */
    w_str(&w, "", 0);                  /* languages, server to client */
    w_u8(&w, 0);                       /* no guessed KEX packet follows */
    w_u32(&w, 0);
    if (!w.ok) {
        return false;
    }
    ssh.kexinit_c_len = w.len;
    return send_payload(kexinit_c, w.len);
}

/* One RFC 4251 string into the exchange hash: length, then the bytes */
static void hash_str(const uint8_t *p, size_t n) {
    uint8_t len[4] = { (uint8_t) (n >> 24), (uint8_t) (n >> 16), (uint8_t) (n >> 8), (uint8_t) n };

    mbedtls_sha256_update(&ssh.hash, len, sizeof len);
    mbedtls_sha256_update(&ssh.hash, p, n);
}

/* H starts with both versions and both KEXINITs, all known once the
 * server's KEXINIT is in: hashing them now means neither KEXINIT is kept */
static void start_exchange_hash(const uint8_t *kexinit_s, size_t kexinit_s_len) {
    mbedtls_sha256_init(&ssh.hash);
    mbedtls_sha256_starts(&ssh.hash, 0);
    hash_str((const uint8_t *) SSH_CLIENT_VERSION, strlen(SSH_CLIENT_VERSION));
    hash_str((const uint8_t *) ssh.server_version, ssh.server_version_len);
    hash_str(kexinit_c, ssh.kexinit_c_len);
    hash_str(kexinit_s, kexinit_s_len);
}

/* Parses the server's KEXINIT and checks that it offers our algorithms */
static bool handle_kexinit(const uint8_t *p, size_t n) {
    rbuf_t r;
    size_t len[10];
    const uint8_t *lists[10];

    r_init(&r, p, n);
    r_skip(&r, 1 + 16);                /* message number and cookie */
    for (int i = 0; i < 10; i++) {
        lists[i] = r_str(&r, &len[i]);
    }
    bool guess_follows = r_u8(&r) != 0;
    if (!r.ok) {
        fail("malformed server KEXINIT");
        return false;
    }

    /* 0 kex, 1 host key, 2 cipher c2s, 3 cipher s2c, 4 MAC c2s, 5 MAC s2c,
     * 6 compression c2s, 7 compression s2c */
    if (!list_has(lists[0], len[0], SSH_KEX_NAME) ||
        !list_has(lists[1], len[1], SSH_HOSTKEY_NAME) ||
        !list_has(lists[2], len[2], SSH_CIPHER_NAME) ||
        !list_has(lists[3], len[3], SSH_CIPHER_NAME) ||
        !list_has(lists[4], len[4], SSH_MAC_NAME) ||
        !list_has(lists[5], len[5], SSH_MAC_NAME) ||
        !list_has(lists[6], len[6], SSH_COMP_NAME) ||
        !list_has(lists[7], len[7], SSH_COMP_NAME)) {
        fail("server lacks a required algorithm (curve25519-sha256, ecdsa-sha2-nistp256, "
             "aes128-ctr, hmac-sha2-256)");
        return false;
    }

    /* A guessed KEX packet that matches our choice is the next packet and
     * is used. One that does not match is the next packet and is ignored. */
    if (guess_follows && !(list_first_is(lists[0], len[0], SSH_KEX_NAME) &&
                           list_first_is(lists[1], len[1], SSH_HOSTKEY_NAME))) {
        ssh.skip_next_packet = true;
    }
    start_exchange_hash(p, n);
    return true;
}

/* Failure text that carries the mbedTLS return code, for the console */
static char error_text[48];

static void fail_with_code(const char *what, int code) {
    snprintf(error_text, sizeof error_text, "%s (mbedTLS -0x%04x)", what, (unsigned) -code);
    fail(error_text);
}

static bool send_kex_init(void) {
    int r;

    mbedtls_ecdh_free(&ssh.ecdh);
    mbedtls_ecdh_init(&ssh.ecdh);
    r = mbedtls_ecdh_setup(&ssh.ecdh, MBEDTLS_ECP_DP_CURVE25519);
    if (r != 0) {
        fail_with_code("ECDH setup", r);
        return false;
    }
    /* The library may write a little more than the 32 key bytes (a format
     * byte), so it gets a larger buffer and only the key itself is kept */
    uint8_t out[65];
    size_t qlen = 0;
    r = mbedtls_ecdh_make_public(&ssh.ecdh, &qlen, out, sizeof out, rng_adapter, &drbg);
    if (r != 0 || qlen < 32) {
        fail_with_code("ECDH public key", r);
        return false;
    }
    memcpy(ssh.q_c, out + (qlen - 32), 32);

    wbuf_t w;
    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, MSG_KEX_ECDH_INIT);
    w_str(&w, ssh.q_c, 32);
    return w.ok && send_payload(tx_plain, w.len);
}

/* Host key blob: "ecdsa-sha2-nistp256", "nistp256", and the point */
static bool host_key_trusted(const uint8_t *blob, size_t n) {
    bool pinned = ssh.cfg.host_key_sha256 != NULL;
    bool ok = false;

    if (pinned) {
        uint8_t fp[32];
        sha256_of(blob, n, fp);
        ok = memcmp(fp, ssh.cfg.host_key_sha256, 32) == 0;
    }
    if (!ok && ssh.cfg.verify_host_key != NULL) {
        ok = ssh.cfg.verify_host_key(blob, n, ssh.cfg.arg);
    }
    return ok;
}

static bool verify_host_signature(const uint8_t *k_s, size_t k_s_len, const uint8_t *sig,
                                  size_t sig_len) {
    rbuf_t r;
    size_t n;
    const uint8_t *s;
    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_mpi rr, ss;
    bool ok = false;

    /* host key blob */
    r_init(&r, k_s, k_s_len);
    s = r_str(&r, &n);
    if (!r.ok || n != strlen(SSH_HOSTKEY_NAME) || memcmp(s, SSH_HOSTKEY_NAME, n) != 0) {
        return false;
    }
    s = r_str(&r, &n);
    if (!r.ok || n != 8 || memcmp(s, "nistp256", 8) != 0) {
        return false;
    }
    const uint8_t *point = r_str(&r, &n);
    if (!r.ok || n != 65 || point[0] != 0x04) {
        return false;
    }

    /* signature: string algorithm, string (mpint r, mpint s) */
    rbuf_t sr;
    r_init(&sr, sig, sig_len);
    s = r_str(&sr, &n);
    if (!sr.ok || n != strlen(SSH_HOSTKEY_NAME) || memcmp(s, SSH_HOSTKEY_NAME, n) != 0) {
        return false;
    }
    const uint8_t *inner = r_str(&sr, &n);
    if (!sr.ok) {
        return false;
    }
    rbuf_t ir;
    r_init(&ir, inner, n);
    size_t rn, sn;
    const uint8_t *rd = r_str(&ir, &rn);
    const uint8_t *sd = r_str(&ir, &sn);
    if (!ir.ok) {
        return false;
    }

    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    mbedtls_mpi_init(&rr);
    mbedtls_mpi_init(&ss);

    uint8_t digest[32];
    sha256_of(ssh.exchange_hash, 32, digest);   /* ECDSA signs the hash H */

    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
        mbedtls_ecp_point_read_binary(&grp, &q, point, 65) == 0 &&
        mbedtls_mpi_read_binary(&rr, rd, rn) == 0 &&
        mbedtls_mpi_read_binary(&ss, sd, sn) == 0 &&
        mbedtls_ecdsa_verify(&grp, digest, sizeof digest, &q, &rr, &ss) == 0) {
        ok = true;
    }

    mbedtls_mpi_free(&rr);
    mbedtls_mpi_free(&ss);
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

/* X25519 with the server's Q_S, into K as an mpint in ssh.kmpint. The
 * output is little-endian (RFC 7748) and is read as a big-endian integer
 * for K, used as it comes (RFC 8731; as Go's x/crypto/ssh and OpenSSH do). */
static bool compute_shared_secret(const uint8_t *q_s) {
    uint8_t tls_point[33];
    uint8_t shared[65];   /* the library may write more than the 32 secret bytes */
    size_t shared_len = 0;
    uint8_t zero = 0;
    wbuf_t km;
    int ret;

    /* The library's point reader takes the TLS encoding: a length byte (32)
     * then the key. SSH sends the bare 32 bytes, so the length is put in front. */
    tls_point[0] = 32;
    memcpy(tls_point + 1, q_s, 32);
    ret = mbedtls_ecdh_read_public(&ssh.ecdh, tls_point, sizeof tls_point);
    if (ret != 0) {
        fail_with_code("ECDH read server key", ret);
        return false;
    }
    ret = mbedtls_ecdh_calc_secret(&ssh.ecdh, &shared_len, shared, sizeof shared, rng_adapter, &drbg);
    if (ret != 0 || shared_len != 32) {
        snprintf(error_text, sizeof error_text, "ECDH secret (mbedTLS -0x%04x, len %u)",
                 (unsigned) -ret, (unsigned) shared_len);
        fail(error_text);
        return false;
    }

    for (int i = 0; i < 32; i++) {
        zero |= shared[i];
    }
    w_init(&km, ssh.kmpint, sizeof ssh.kmpint);
    w_mpint(&km, shared, 32);
    ssh.kmpint_len = km.len;
    mbedtls_platform_zeroize(shared, sizeof shared);

    if (zero == 0) {
        fail("key exchange gave a weak secret");
        return false;
    }
    if (!km.ok) {
        fail("internal error (K)");
        return false;
    }
    return true;
}

/* Exchange hash H over everything both sides sent; the first one is also
 * the session id */
static bool compute_exchange_hash(const uint8_t *k_s, size_t k_s_len, const uint8_t *q_s) {
    hash_str(k_s, k_s_len);
    hash_str(ssh.q_c, 32);
    hash_str(q_s, 32);
    mbedtls_sha256_update(&ssh.hash, ssh.kmpint, ssh.kmpint_len);
    mbedtls_sha256_finish(&ssh.hash, ssh.exchange_hash);
    mbedtls_sha256_free(&ssh.hash);
    if (!ssh.have_session_id) {
        memcpy(ssh.session_id, ssh.exchange_hash, 32);
        ssh.have_session_id = true;
    }
    return true;
}

/* Our NEWKEYS goes out in clear; everything after it is encrypted */
static bool send_newkeys(void) {
    wbuf_t w;

    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, MSG_NEWKEYS);
    if (!w.ok || !send_payload(tx_plain, w.len)) {
        fail("output buffer full during handshake");
        return false;
    }
    install_keys();
    ssh.out_encrypted = true;
    return true;
}

/* Server's KEX_ECDH_REPLY: K_S, Q_S, and the signature over H */
static bool handle_kex_reply(const uint8_t *p, size_t n) {
    rbuf_t r;
    size_t k_s_len, q_s_len, sig_len;
    const uint8_t *k_s, *q_s, *sig;

    r_init(&r, p, n);
    r_skip(&r, 1);
    k_s = r_str(&r, &k_s_len);
    q_s = r_str(&r, &q_s_len);
    sig = r_str(&r, &sig_len);
    if (!r.ok || q_s_len != 32) {
        fail("malformed KEX reply");
        return false;
    }

    if (!compute_shared_secret(q_s) || !compute_exchange_hash(k_s, k_s_len, q_s)) {
        return false;
    }

    /* Trust the key, then check that the server signed this exchange */
    if (!host_key_trusted(k_s, k_s_len)) {
        fail("host key not trusted (set host_key_sha256 or verify_host_key)");
        return false;
    }
    if (!verify_host_signature(k_s, k_s_len, sig, sig_len)) {
        fail("host signature did not verify");
        return false;
    }

    return send_newkeys();
}

/* ------------------------------------------------------------------------- */
/* Channel                                                                   */
/* ------------------------------------------------------------------------- */

static void rx_put(const uint8_t *d, size_t n) {
    size_t first = SSH_RX_SIZE - ssh.rx_head;

    if (first > n) {
        first = n;
    }
    memcpy(rx_ring + ssh.rx_head, d, first);
    memcpy(rx_ring, d + first, n - first);
    ssh.rx_head = (ssh.rx_head + n) % SSH_RX_SIZE;
    ssh.rx_count += (uint32_t) n;
}

static void channel_data(const uint8_t *d, size_t n) {
    /* The server never sends more than the window we gave it */
    if (n > ssh.local_window) {
        fail("server exceeded the channel window");
        return;
    }
    ssh.local_window -= (uint32_t) n;
    rx_put(d, n);
}

static bool send_channel_request_exec_or_shell(void) {
    wbuf_t w;

    if (ssh.cfg.command == NULL) {
        /* pty-req first, so that an interactive shell behaves as one */
        w_init(&w, tx_plain, sizeof tx_plain);
        w_u8(&w, MSG_CHANNEL_REQUEST);
        w_u32(&w, ssh.remote_channel);
        w_cstr(&w, "pty-req");
        w_u8(&w, 0);                   /* no reply wanted */
        w_cstr(&w, "vt100");
        w_u32(&w, 80);
        w_u32(&w, 24);
        w_u32(&w, 0);
        w_u32(&w, 0);
        w_str(&w, "\0", 1);            /* modes: TTY_OP_END only */
        if (!w.ok || !send_payload(tx_plain, w.len)) {
            return false;
        }
    }

    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, MSG_CHANNEL_REQUEST);
    w_u32(&w, ssh.remote_channel);
    if (ssh.cfg.command != NULL) {
        w_cstr(&w, "exec");
        w_u8(&w, 1);
        w_cstr(&w, ssh.cfg.command);
    } else {
        w_cstr(&w, "shell");
        w_u8(&w, 1);
    }
    return w.ok && send_payload(tx_plain, w.len);
}

/* Sends a window adjustment once the application has freed a good part of
 * the buffer, or at once when the server has been given no room at all */
static void maybe_adjust_window(void) {
    if (ssh.stage != STAGE_OPEN) {
        return;
    }
    uint32_t free_space = SSH_RX_SIZE - ssh.rx_count;

    if (free_space <= ssh.local_window) {
        return;
    }
    uint32_t delta = free_space - ssh.local_window;
    if (delta < SSH_RX_SIZE / 2 && ssh.local_window != 0) {
        return;
    }

    wbuf_t w;
    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, MSG_CHANNEL_WINDOW_ADJUST);
    w_u32(&w, ssh.remote_channel);
    w_u32(&w, delta);
    if (w.ok && send_payload(tx_plain, w.len)) {
        ssh.local_window += delta;
    }
}

/* ------------------------------------------------------------------------- */
/* Packet dispatch                                                           */
/* ------------------------------------------------------------------------- */

/* A message of its number and our recipient channel, such as CHANNEL_CLOSE */
static void send_channel_message(uint8_t msg) {
    wbuf_t w;

    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, msg);
    w_u32(&w, ssh.remote_channel);
    if (w.ok) {
        send_payload(tx_plain, w.len);
    }
}

/* CHANNEL_DATA, or EXTENDED_DATA with its data type code: stderr joins
 * stdout, as it would on a terminal */
static void channel_data_message(rbuf_t *r, bool extended) {
    size_t len;
    const uint8_t *d;

    r_u32(r);                          /* recipient channel */
    if (extended) {
        r_u32(r);
    }
    d = r_str(r, &len);
    if (r->ok) {
        channel_data(d, len);
    }
}

static void window_adjust_message(rbuf_t *r) {
    uint32_t add;

    r_u32(r);
    add = r_u32(r);
    if (r->ok) {
        uint32_t room = 0xFFFFFFFFu - ssh.remote_window;
        ssh.remote_window += (add < room) ? add : room;
    }
}

/* Closed before exec or shell was accepted is a failure, at once */
static void channel_close_message(void) {
    if (ssh.stage == STAGE_CHANNEL_REQUEST) {
        fail("server closed the channel");
        return;
    }
    if (ssh.stage != STAGE_OPEN) {
        return;
    }
    send_channel_message(MSG_CHANNEL_CLOSE);
    flush_output();
    end_session(STAGE_CLOSED, NULL);
    close_tcp(false);
}

/* exit-status is kept; every request that wants a reply is refused */
static void channel_request_message(rbuf_t *r) {
    size_t name_len;
    const uint8_t *name;
    uint8_t want_reply;

    r_u32(r);
    name = r_str(r, &name_len);
    want_reply = r_u8(r);
    if (!r->ok) {
        return;
    }
    if (name_len == 11 && memcmp(name, "exit-status", 11) == 0) {
        uint32_t status = r_u32(r);
        if (r->ok) {
            ssh.exit_status = (int) status;
        }
    }
    if (want_reply) {
        send_channel_message(MSG_CHANNEL_FAILURE);
    }
}

static void handle_channel_message(uint8_t msg, const uint8_t *p, size_t n) {
    rbuf_t r;

    r_init(&r, p, n);
    r_skip(&r, 1);

    switch (msg) {
    case MSG_CHANNEL_DATA:
        channel_data_message(&r, false);
        break;
    case MSG_CHANNEL_EXTENDED_DATA:
        channel_data_message(&r, true);
        break;
    case MSG_CHANNEL_WINDOW_ADJUST:
        window_adjust_message(&r);
        break;
    case MSG_CHANNEL_CLOSE:
        channel_close_message();
        break;
    case MSG_CHANNEL_REQUEST:
        channel_request_message(&r);
        break;
    default:
        break;                         /* EOF and the rest: nothing to do */
    }
}

static void global_request_message(const uint8_t *p, size_t n) {
    rbuf_t r;
    size_t name_len;

    r_init(&r, p, n);
    r_skip(&r, 1);
    r_str(&r, &name_len);
    if (r.ok && r_u8(&r) != 0) {
        wbuf_t w;
        w_init(&w, tx_plain, sizeof tx_plain);
        w_u8(&w, MSG_REQUEST_FAILURE);
        if (w.ok) {
            send_payload(tx_plain, w.len);
        }
    }
}

/* Messages that mean the same at any stage. True if msg was one, and has
 * been dealt with. */
static bool handle_any_stage_message(uint8_t msg, const uint8_t *p, size_t n) {
    switch (msg) {
    case MSG_DISCONNECT:
        end_session(ssh.stage == STAGE_OPEN ? STAGE_CLOSED : STAGE_FAILED, "server disconnected");
        close_tcp(false);
        return true;
    case MSG_IGNORE:
    case MSG_UNIMPLEMENTED:
    case MSG_DEBUG:
    case MSG_USERAUTH_BANNER:
        return true;
    case MSG_KEXINIT:
        /* A second KEXINIT is the server starting a re-exchange. It sends
         * nothing else until the client answers, so the channel would stall. */
        if (ssh.stage > STAGE_KEXINIT) {
            fail("server started a key re-exchange (not supported)");
            return true;
        }
        return false;
    case MSG_GLOBAL_REQUEST:
        global_request_message(p, n);
        return true;
    default:
        return false;
    }
}

/* A payload built in tx_plain sent, or the connection failed */
static bool send_or_fail(const wbuf_t *w) {
    if (!w->ok || !send_payload(tx_plain, w->len)) {
        fail("output buffer full");
        return false;
    }
    return true;
}

static void on_kexinit(uint8_t msg, const uint8_t *p, size_t n) {
    if (msg != MSG_KEXINIT) {
        fail("expected KEXINIT");
        return;
    }
    if (!handle_kexinit(p, n)) {
        return;
    }
    if (!send_kex_init()) {
        fail("key exchange setup failed");
        return;
    }
    ssh.stage = STAGE_KEX_REPLY;
}

static void on_kex_reply(uint8_t msg, const uint8_t *p, size_t n) {
    if (msg != MSG_KEX_ECDH_REPLY) {
        fail("expected KEX reply");
        return;
    }
    if (!handle_kex_reply(p, n)) {
        return;
    }
    /* the server's NEWKEYS is the last clear packet it sends */
    ssh.stage = STAGE_NEWKEYS;
}

static void on_newkeys(uint8_t msg) {
    wbuf_t w;

    if (msg != MSG_NEWKEYS) {
        fail("expected NEWKEYS");
        return;
    }
    ssh.in_encrypted = true;
    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, MSG_SERVICE_REQUEST);
    w_cstr(&w, "ssh-userauth");
    if (send_or_fail(&w)) {
        ssh.stage = STAGE_SERVICE;
    }
}

static void on_service_accept(uint8_t msg) {
    wbuf_t w;
    bool sent;

    if (msg != MSG_SERVICE_ACCEPT) {
        fail("ssh-userauth service refused");
        return;
    }
    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, MSG_USERAUTH_REQUEST);
    w_cstr(&w, ssh.cfg.user);
    w_cstr(&w, "ssh-connection");
    w_cstr(&w, "password");
    w_u8(&w, 0);
    w_cstr(&w, ssh.cfg.password);
    sent = w.ok && send_payload(tx_plain, w.len);
    /* The password stays only in the encrypted packet in wire_out */
    mbedtls_platform_zeroize(tx_plain, w.len);
    if (!sent) {
        fail("output buffer full");
        return;
    }
    ssh.stage = STAGE_USERAUTH;
}

static void on_userauth_reply(uint8_t msg) {
    wbuf_t w;

    if (msg == MSG_USERAUTH_FAILURE) {
        fail("password authentication refused");
        return;
    }
    if (msg != MSG_USERAUTH_SUCCESS) {
        fail("unexpected reply to authentication");
        return;
    }
    ssh.local_window = SSH_RX_SIZE;
    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, MSG_CHANNEL_OPEN);
    w_cstr(&w, "session");
    w_u32(&w, 0);                      /* our channel number */
    w_u32(&w, ssh.local_window);
    w_u32(&w, SSH_CHANNEL_MAX_PACKET);
    if (send_or_fail(&w)) {
        ssh.stage = STAGE_CHANNEL_OPEN;
    }
}

static void on_channel_open_reply(uint8_t msg, const uint8_t *p, size_t n) {
    rbuf_t r;

    if (msg == MSG_CHANNEL_OPEN_FAILURE) {
        fail("server refused the session channel");
        return;
    }
    if (msg != MSG_CHANNEL_OPEN_CONFIRMATION) {
        fail("unexpected reply to channel open");
        return;
    }
    r_init(&r, p, n);
    r_skip(&r, 1);
    r_u32(&r);                         /* our channel number, 0 */
    ssh.remote_channel = r_u32(&r);
    ssh.remote_window = r_u32(&r);
    ssh.remote_max_packet = r_u32(&r);
    if (!r.ok) {
        fail("malformed channel confirmation");
        return;
    }
    if (!send_channel_request_exec_or_shell()) {
        fail("output buffer full");
        return;
    }
    ssh.stage = STAGE_CHANNEL_REQUEST;
}

static void on_channel_request_reply(uint8_t msg, const uint8_t *p, size_t n) {
    if (msg == MSG_CHANNEL_SUCCESS) {
        ssh.stage = STAGE_OPEN;
    } else if (msg == MSG_CHANNEL_FAILURE) {
        fail(ssh.cfg.command != NULL ? "command refused by server" : "shell refused by server");
    } else {
        handle_channel_message(msg, p, n);
    }
}

static void handle_packet(const uint8_t *p, size_t n) {
    uint8_t msg;

    if (n == 0) {
        fail("empty packet");
        return;
    }
    if (ssh.skip_next_packet) {
        ssh.skip_next_packet = false;
        return;
    }

    msg = p[0];
    if (handle_any_stage_message(msg, p, n)) {
        return;
    }

    switch (ssh.stage) {
    case STAGE_KEXINIT:         on_kexinit(msg, p, n); break;
    case STAGE_KEX_REPLY:       on_kex_reply(msg, p, n); break;
    case STAGE_NEWKEYS:         on_newkeys(msg); break;
    case STAGE_SERVICE:         on_service_accept(msg); break;
    case STAGE_USERAUTH:        on_userauth_reply(msg); break;
    case STAGE_CHANNEL_OPEN:    on_channel_open_reply(msg, p, n); break;
    case STAGE_CHANNEL_REQUEST: on_channel_request_reply(msg, p, n); break;
    case STAGE_OPEN:            handle_channel_message(msg, p, n); break;
    default:                    break;
    }
}

/* "SSH-1.99-" is a server that also speaks SSH-2.0 (RFC 4253 section 5.1) */
static bool speaks_ssh2(const uint8_t *line, size_t len) {
    return (len >= 8 && memcmp(line, "SSH-2.0-", 8) == 0) || (len >= 9 && memcmp(line, "SSH-1.99-", 9) == 0);
}

/* Reads the server's identification line, which may follow banner lines */
static void handle_version(void) {
    for (;;) {
        size_t nl = 0;

        while (nl < ssh.wire_in_len && wire_in[nl] != '\n') {
            nl++;
        }
        if (nl == ssh.wire_in_len) {
            if (ssh.wire_in_len > SSH_VERSION_MAX + 2) {
                fail("server identification too long");
            }
            return;
        }

        size_t len = nl;
        if (len > 0 && wire_in[len - 1] == '\r') {
            len--;
        }
        bool is_version = len >= 4 && memcmp(wire_in, "SSH-", 4) == 0;

        if (is_version) {
            if (len > SSH_VERSION_MAX || !speaks_ssh2(wire_in, len)) {
                fail("server does not speak SSH-2.0");
                return;
            }
            memcpy(ssh.server_version, wire_in, len);
            ssh.server_version[len] = '\0';
            ssh.server_version_len = len;
        }

        memmove(wire_in, wire_in + nl + 1, ssh.wire_in_len - (nl + 1));
        ssh.wire_in_len -= nl + 1;

        if (is_version) {
            if (!send_kexinit()) {
                fail("output buffer full");
                return;
            }
            ssh.stage = STAGE_KEXINIT;
            return;
        }
    }
}

/* The packet at the start of wire_in decrypted where it lies, and its MAC
 * checked. False, with the connection failed, if the MAC does not match. */
static bool decrypt_in_place(uint32_t packet_len) {
    uint8_t expect[32];

    mbedtls_aes_crypt_ctr(&ssh.in_aes, 4 + packet_len, &ssh.in_stream_off, ssh.in_counter,
                          ssh.in_stream, wire_in, wire_in);
    if (!hmac_sha256(ssh.in_mac_key, ssh.in_seq, wire_in, 4 + packet_len, expect)) {
        fail("MAC computation failed");
        return false;
    }
    if (!mac_equal(expect, wire_in + 4 + packet_len, SSH_MAC_LEN)) {
        fail("MAC check failed");
        return false;
    }
    return true;
}

/* Parses as many complete packets as wire_in holds */
static void process_input(void) {
    if (ssh.stage == STAGE_VERSION) {
        handle_version();
    }
    if (ssh.stage == STAGE_IDLE || ssh.stage == STAGE_VERSION || ssh.stage == STAGE_TCP_CONNECTING) {
        return;
    }

    for (;;) {
        if (ssh.stage == STAGE_FAILED || ssh.stage == STAGE_CLOSED) {
            return;
        }
        if (ssh.wire_in_len < 4) {
            return;
        }

        /* The length is needed before the packet is complete, so decrypt it
         * from a copy of the cipher state; the real state moves on only once
         * the whole packet is here */
        uint8_t len_bytes[4];
        if (ssh.in_encrypted) {
            uint8_t counter[16], stream[16];
            size_t off = ssh.in_stream_off;
            memcpy(counter, ssh.in_counter, 16);
            memcpy(stream, ssh.in_stream, 16);
            mbedtls_aes_crypt_ctr(&ssh.in_aes, 4, &off, counter, stream, wire_in, len_bytes);
        } else {
            memcpy(len_bytes, wire_in, 4);
        }
        uint32_t packet_len = ((uint32_t) len_bytes[0] << 24) | ((uint32_t) len_bytes[1] << 16) |
                              ((uint32_t) len_bytes[2] << 8) | len_bytes[3];
        if (packet_len < 2 || packet_len > SSH_MAX_PACKET) {
            fail("bad packet length from server");
            return;
        }

        size_t mac = ssh.in_encrypted ? SSH_MAC_LEN : 0;
        size_t total = 4 + packet_len + mac;
        if (ssh.wire_in_len < total) {
            return;                    /* wait for the rest */
        }

        if (ssh.in_encrypted && !decrypt_in_place(packet_len)) {
            return;
        }
        ssh.in_seq++;

        size_t padding = wire_in[4];
        if (padding < 4 || padding + 1u > packet_len) {
            fail("bad padding in packet from server");
            return;
        }
        handle_packet(wire_in + 5, packet_len - 1 - padding);

        /* Only now: the payload was read where it lies */
        memmove(wire_in, wire_in + total, ssh.wire_in_len - total);
        ssh.wire_in_len -= total;
    }
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

/* Everything back to its initial state for a new connection. Under the
 * lock, as the callbacks of a connection being closed may still run. */
static void reset_state(const usb_ncm_ssh_config_t *config) {
    async_context_t *context = ipv4_context();

    mbedtls_ecdh_free(&ssh.ecdh);      /* frees the previous connection's bignums */
    mbedtls_aes_free(&ssh.out_aes);
    mbedtls_aes_free(&ssh.in_aes);

    async_context_acquire_lock_blocking(context);
    memset(&ssh, 0, sizeof ssh);
    ssh.context = context;
    async_context_release_lock(context);

    ssh.cfg = *config;
    if (ssh.cfg.port == 0) {
        ssh.cfg.port = SSH_DEFAULT_PORT;
    }
    if (ssh.cfg.handshake_timeout_ms == 0) {
        ssh.cfg.handshake_timeout_ms = SSH_DEFAULT_TIMEOUT_MS;
    }
    ssh.exit_status = -1;
    mbedtls_aes_init(&ssh.out_aes);
    mbedtls_aes_init(&ssh.in_aes);
    mbedtls_ecdh_init(&ssh.ecdh);
}

bool usb_ncm_ssh_connect(const usb_ncm_ssh_config_t *config) {
    if (config == NULL || config->user == NULL || config->password == NULL) {
        return false;
    }
    /* Fail closed: a host key the application has not chosen to trust is
     * not accepted, and there is no trust on first use */
    if (config->host_key_sha256 == NULL && config->verify_host_key == NULL) {
        return false;
    }
    if (ssh.stage != STAGE_IDLE && ssh.stage != STAGE_CLOSED && ssh.stage != STAGE_FAILED) {
        return false;
    }
    if (ipv4_context() == NULL || !ensure_drbg()) {
        return false;
    }

    close_tcp(true);
    reset_state(config);

    lock_tcp();
    ssh.started_ms = now_ms();
    ssh.stage = STAGE_TCP_CONNECTING;
    ssh.connection = ipv4_tcp_connect(ssh.cfg.server_ip, ssh.cfg.port, &tcp_handlers, NULL);
    unlock_tcp();

    if (ssh.connection == NULL) {
        fail("out of TCP connections");
    }
    return true;
}

/* A FIN before the channel is up is a failure; after, a normal end */
static void server_closed(void) {
    if (ssh.stage == STAGE_OPEN) {
        end_session(STAGE_CLOSED, "server closed the connection");
    } else {
        fail("server closed the connection during setup");
    }
}

static bool finished(void) {
    return ssh.stage == STAGE_IDLE || ssh.stage == STAGE_CLOSED || ssh.stage == STAGE_FAILED;
}

void usb_ncm_ssh_poll(void) {
    tcp_events_t events;

    if (finished()) {
        return;
    }
    reseed_if_due();
    if (ssh.stage != STAGE_OPEN && (now_ms() - ssh.started_ms) > ssh.cfg.handshake_timeout_ms) {
        fail("timed out");
        return;
    }

    events = take_tcp_events();
    if (events.connected && ssh.stage == STAGE_TCP_CONNECTING) {
        tcp_connected();
    }

    process_input();
    if (finished()) {
        return;
    }

    if (events.gone) {
        tcp_gone(events.gone_reason);
        return;
    }
    if (events.remote_closed) {
        server_closed();
        close_tcp(false);
        return;
    }

    maybe_adjust_window();
    flush_output();
}

usb_ncm_ssh_state_t usb_ncm_ssh_state(void) {
    switch (ssh.stage) {
    case STAGE_TCP_CONNECTING:
    case STAGE_VERSION:
        return USB_NCM_SSH_CONNECTING;
    case STAGE_KEXINIT:
    case STAGE_KEX_REPLY:
    case STAGE_NEWKEYS:
        return USB_NCM_SSH_HANDSHAKE;
    case STAGE_SERVICE:
    case STAGE_USERAUTH:
        return USB_NCM_SSH_AUTHENTICATING;
    case STAGE_CHANNEL_OPEN:
    case STAGE_CHANNEL_REQUEST:
        return USB_NCM_SSH_OPENING;
    case STAGE_OPEN:
        return USB_NCM_SSH_OPEN;
    case STAGE_CLOSED:
        return USB_NCM_SSH_CLOSED;
    case STAGE_FAILED:
        return USB_NCM_SSH_FAILED;
    default:
        return USB_NCM_SSH_IDLE;
    }
}

const char *usb_ncm_ssh_error(void) {
    return ssh.error;
}

uint32_t usb_ncm_ssh_write(const uint8_t *data, uint32_t len) {
    if (ssh.stage != STAGE_OPEN || len == 0) {
        return 0;
    }

    uint32_t chunk = len;
    if (chunk > ssh.remote_window) {
        chunk = ssh.remote_window;
    }
    if (chunk > ssh.remote_max_packet) {
        chunk = ssh.remote_max_packet;
    }
    if (chunk > SSH_MAX_CHUNK) {
        chunk = SSH_MAX_CHUNK;
    }
    /* Room for the packet's own overhead: length, padding, type, channel,
     * string length, MAC, and the largest padding */
    size_t room = SSH_WIRE_OUT_SIZE - ssh.wire_out_len;
    if (room <= 80) {
        return 0;
    }
    if (chunk > room - 80) {
        chunk = (uint32_t) (room - 80);
    }
    if (chunk == 0) {
        return 0;
    }

    wbuf_t w;
    w_init(&w, tx_plain, sizeof tx_plain);
    w_u8(&w, MSG_CHANNEL_DATA);
    w_u32(&w, ssh.remote_channel);
    w_str(&w, data, chunk);
    if (!w.ok || !send_payload(tx_plain, w.len)) {
        return 0;
    }
    ssh.remote_window -= chunk;
    return chunk;
}

uint32_t usb_ncm_ssh_read(uint8_t *data, uint32_t len) {
    uint32_t n = ssh.rx_count < len ? ssh.rx_count : len;
    uint32_t tail = (ssh.rx_head + SSH_RX_SIZE - ssh.rx_count) % SSH_RX_SIZE;
    uint32_t first = SSH_RX_SIZE - tail;

    if (first > n) {
        first = n;
    }
    memcpy(data, rx_ring + tail, first);
    memcpy(data + first, rx_ring, n - first);
    ssh.rx_count -= n;
    return n;
}

int usb_ncm_ssh_exit_status(void) {
    return ssh.exit_status;
}

void usb_ncm_ssh_disconnect(void) {
    if (ssh.connection != NULL && ssh.stage != STAGE_IDLE) {
        wbuf_t w;
        w_init(&w, tx_plain, sizeof tx_plain);
        w_u8(&w, MSG_DISCONNECT);
        w_u32(&w, 11);                 /* SSH_DISCONNECT_BY_APPLICATION */
        w_cstr(&w, "");
        w_cstr(&w, "");
        if (w.ok && send_payload(tx_plain, w.len)) {
            flush_output();
        }
    }
    close_tcp(false);
    if (ssh.stage != STAGE_IDLE && ssh.stage != STAGE_FAILED) {
        end_session(STAGE_CLOSED, ssh.error);
    }
}
