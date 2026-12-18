/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The network console's TCP side, on lib_pico_ipv4's TCP callbacks. See
 * usb_ncm_telnet.h.
 *
 * Everything that touches TCP runs in the IP stack's async context: the
 * TCP callbacks, and one when-pending worker (the pump) that sends output
 * and gives the peer back window as input is read. Output from printf()
 * can arrive on either core or in an interrupt, so it goes into a ring
 * under a critical section and the writer marks the pump pending. Input
 * goes the other way: the received callback filters into a ring that any
 * core may read, and the reader marks the pump pending so that the window
 * grows again.
 *
 * Unless the config asks for raw TCP, the device negotiates telnet options
 * on connecting (usb_ncm_telnet_options.h), answers the client's requests,
 * and doubles any 0xFF in its output, which telnet reserves for commands.
 * Negotiation bytes go straight to TCP, never through the output ring, so
 * they are not dropped, kept as history or sent after the data.
 *
 * Input is flow controlled rather than dropped. The connection's receive
 * space is the input ring's, so the client is never offered more window
 * than the ring has room for; what the received callback cannot take is
 * left with the client.
 */

#include <string.h>

#include "usb_ncm_telnet.h"
#include "usb_ncm_telnet_filter.h"
#include "usb_ncm_telnet_options.h"
#include "usb_ncm_telnet_ring.h"

#include "ipv4_tcp.h"

#include "pico/async_context.h"
#include "pico/sync.h"
#include "pico/time.h"

#if (PICO_USB_NCM_TELNET_TX_BUFFER_SIZE & (PICO_USB_NCM_TELNET_TX_BUFFER_SIZE - 1)) != 0
#error "PICO_USB_NCM_TELNET_TX_BUFFER_SIZE must be a power of two"
#endif
#if (PICO_USB_NCM_TELNET_RX_BUFFER_SIZE & (PICO_USB_NCM_TELNET_RX_BUFFER_SIZE - 1)) != 0
#error "PICO_USB_NCM_TELNET_RX_BUFFER_SIZE must be a power of two"
#endif
#if PICO_USB_NCM_TELNET_RX_BUFFER_SIZE > 0xFFFF
#error "PICO_USB_NCM_TELNET_RX_BUFFER_SIZE must fit a TCP window (65535)"
#endif

/* Output is copied out of the ring in pieces of this size, so that the
 * critical section is not held across ipv4_tcp_send() */
#define TELNET_STAGING_SIZE     512

/* Negotiation waiting to be sent: the opening offer, or a few replies */
#define TELNET_REPLIES_SIZE     24

/* After the client half-closes: close once there has been nothing to send
 * or read for this long, which gives the application time to answer the
 * last input; and in any case after the longer limit */
#define TELNET_HALF_CLOSE_LINGER_MS     500
#define TELNET_HALF_CLOSE_LIMIT_MS      30000

static struct {
    bool initialised;
    bool lock_ready;                /* critical_section_init() done: once only */
    bool no_replay;
    bool raw;

    critical_section_t lock;        /* the rings, and connected */
    telnet_ring_t tx;
    telnet_ring_t rx;
    volatile bool connected;

    /* The rest belongs to the async context */
    async_context_t *context;
    ipv4_tcp_connection_t *client;
    telnet_filter_t filter;
    telnet_options_t options;
    uint8_t replies[TELNET_REPLIES_SIZE];
    uint8_t replies_length;

    bool half_closed;               /* the client sent FIN: finish output, then close */
    uint32_t half_closed_ms;        /* when the FIN arrived */
    uint32_t half_close_quiet_ms;   /* when there was last something to do */
    bool linger_armed;

    usb_ncm_telnet_stats_t stats;
} telnet;

static uint8_t tx_storage[PICO_USB_NCM_TELNET_TX_BUFFER_SIZE];
static uint8_t rx_storage[PICO_USB_NCM_TELNET_RX_BUFFER_SIZE];
static uint8_t staging[TELNET_STAGING_SIZE];

static void pump(async_context_t *context, async_when_pending_worker_t *worker);
static void linger_expired(async_context_t *context, async_at_time_worker_t *worker);

static async_when_pending_worker_t pump_worker = { .do_work = pump };
static async_at_time_worker_t linger_worker = { .do_work = linger_expired };

static uint32_t now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

static uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

/* From any core or interrupt */
static void request_pump(void) {
    if (telnet.context != NULL) {
        async_context_set_work_pending(telnet.context, &pump_worker);
    }
}

/* ------------------------------------------------------------------------- */
/* Input (async context)                                                     */
/* ------------------------------------------------------------------------- */

/* Room for one more reply. Input stops while there is none, so that no
 * reply is lost; it resumes once the replies have gone. */
static bool reply_room(void) {
    return telnet.replies_length + TELNET_REPLY_LENGTH <= TELNET_REPLIES_SIZE;
}

static void answer_option(void) {
    if (telnet.raw) {
        return;
    }

    telnet.replies_length += (uint8_t) telnet_options_answer(&telnet.options, telnet.filter.verb,
                                                             telnet.filter.option,
                                                             &telnet.replies[telnet.replies_length]);
}

/* One received byte into the input ring, or into the negotiation. Raw TCP
 * carries arbitrary bytes: 0xFF, CR NUL and the rest reach the application
 * as sent, matching the output side, which raw mode also leaves alone. */
static void take_byte(uint8_t received) {
    int byte = telnet.raw ? received : telnet_filter_byte(&telnet.filter, received);

    if (byte >= 0) {
        uint8_t kept = (uint8_t) byte;

        telnet_ring_write(&telnet.rx, &kept, 1);
        telnet.stats.bytes_received++;
    } else if (byte == TELNET_FILTER_OPTION) {
        answer_option();
    }
}

/* Filter what fits into the input ring. Returns how many bytes were taken:
 * fewer than len when the ring is full or replies are waiting. */
static uint16_t take_input(const uint8_t *data, uint16_t len) {
    uint16_t used = 0;

    critical_section_enter_blocking(&telnet.lock);

    while (used < len && telnet_ring_space(&telnet.rx) > 0 && reply_room()) {
        take_byte(data[used]);
        used++;
    }

    critical_section_exit(&telnet.lock);

    return used;
}

static uint16_t input_space(void) {
    uint32_t space;

    critical_section_enter_blocking(&telnet.lock);
    space = telnet_ring_space(&telnet.rx);
    critical_section_exit(&telnet.lock);

    return (uint16_t) space;
}

/* ------------------------------------------------------------------------- */
/* Output (async context)                                                    */
/* ------------------------------------------------------------------------- */

/* Straight to TCP, ahead of any output. What TCP does not take yet stays
 * at the front for the next pump. */
static void send_replies(void) {
    uint16_t taken;

    if (telnet.replies_length == 0) {
        return;
    }

    taken = ipv4_tcp_send(telnet.client, telnet.replies, telnet.replies_length);
    if (taken < telnet.replies_length) {
        telnet.stats.write_errors++;
    }

    telnet.replies_length = (uint8_t) (telnet.replies_length - taken);
    memmove(telnet.replies, &telnet.replies[taken], telnet.replies_length);
}

static uint32_t peek_output(uint32_t limit) {
    uint32_t count;

    critical_section_enter_blocking(&telnet.lock);
    count = telnet_ring_peek(&telnet.tx, staging, limit);
    critical_section_exit(&telnet.lock);

    return count;
}

/* While connected only the pump removes from the output ring, so the bytes
 * peeked are still the front of it when they are discarded */
static void discard_output(uint32_t count) {
    critical_section_enter_blocking(&telnet.lock);
    telnet_ring_discard(&telnet.tx, count);
    critical_section_exit(&telnet.lock);
}

/* How much of the staged output to send as it is: all of it on raw TCP,
 * otherwise up to the first 0xFF, which telnet sends doubled, or the first
 * CR, which it sends as CR LF or CR NUL (RFC 854) */
static uint32_t plain_length(uint32_t count) {
    if (telnet.raw) {
        return count;
    }

    for (uint32_t i = 0; i < count; i++) {
        if (staging[i] == TELNET_IAC || staging[i] == '\r') {
            return i;
        }
    }

    return count;
}

/* Two bytes that stand for the first `consumed` staged ones. Returns
 * consumed, or 0 if TCP has no room for both. */
static uint32_t write_pair(const uint8_t pair[2], uint32_t consumed) {
    if (ipv4_tcp_send_space(telnet.client) < 2) {
        return 0;
    }

    return ipv4_tcp_send(telnet.client, pair, 2) == 2 ? consumed : 0;
}

/* Sends what it can of the staged output and returns how many of those
 * bytes were taken, 0 if TCP took none */
static uint32_t write_staged(uint32_t count) {
    static const uint8_t escaped_iac[2] = { TELNET_IAC, TELNET_IAC };
    static const uint8_t cr_lf[2] = { '\r', '\n' };
    static const uint8_t cr_nul[2] = { '\r', '\0' };
    uint32_t plain = plain_length(count);

    if (plain > 0) {
        return ipv4_tcp_send(telnet.client, staging, (uint16_t) plain);
    }

    if (staging[0] == TELNET_IAC) {
        return write_pair(escaped_iac, 1);
    }

    /* A CR: as CR LF when a LF follows, otherwise as CR NUL, which a
     * telnet client reads as a bare carriage return. A CR that ends what
     * was staged goes as CR NUL too; should a LF turn out to follow, the
     * client shows CR NUL LF just as it would CR LF. */
    if (count >= 2 && staging[1] == '\n') {
        return write_pair(cr_lf, 2);
    }

    return write_pair(cr_nul, 1);
}

/* Until the output ring is empty or TCP's send buffer is full. The sent
 * callback runs the pump again as the client acknowledges. */
static void send_output(void) {
    while (telnet.client != NULL && telnet.replies_length == 0) {
        uint32_t room = min_u32(ipv4_tcp_send_space(telnet.client), TELNET_STAGING_SIZE);
        uint32_t count = room > 0 ? peek_output(room) : 0;
        uint32_t sent;

        if (count == 0) {
            break;
        }

        sent = write_staged(count);
        if (sent == 0) {
            telnet.stats.write_errors++;
            break;
        }

        discard_output(sent);
        telnet.stats.bytes_sent += sent;
    }
}

/* ------------------------------------------------------------------------- */
/* The client (async context)                                                */
/* ------------------------------------------------------------------------- */

static void set_connected(bool connected) {
    critical_section_enter_blocking(&telnet.lock);
    telnet.connected = connected;
    critical_section_exit(&telnet.lock);
}

static void forget_client(void) {
    telnet.client = NULL;
    telnet.half_closed = false;
    set_connected(false);
}

/* What has been queued goes out, then the end of data. The closed callback
 * that follows is for a connection that is no longer the client. */
static void close_client(void) {
    ipv4_tcp_connection_t *connection = telnet.client;

    forget_client();
    ipv4_tcp_close(connection);
}

static bool console_drained(void) {
    bool drained;

    critical_section_enter_blocking(&telnet.lock);
    drained = telnet_ring_count(&telnet.tx) == 0 && telnet_ring_count(&telnet.rx) == 0;
    critical_section_exit(&telnet.lock);

    return drained && telnet.replies_length == 0;
}

static void arm_linger(void) {
    if (!telnet.linger_armed) {
        telnet.linger_armed = true;
        async_context_add_at_time_worker_in_ms(telnet.context, &linger_worker, TELNET_HALF_CLOSE_LINGER_MS);
    }
}

/* After the client's FIN (see on_peer_closed): close once input and output
 * have both drained and stayed so for TELNET_HALF_CLOSE_LINGER_MS, or after
 * TELNET_HALF_CLOSE_LIMIT_MS whatever is left */
static void finish_half_close(void) {
    uint32_t now;

    if (telnet.client == NULL || !telnet.half_closed) {
        return;
    }

    now = now_ms();
    if (!console_drained()) {
        telnet.half_close_quiet_ms = now;
    }

    if (now - telnet.half_close_quiet_ms < TELNET_HALF_CLOSE_LINGER_MS
        && now - telnet.half_closed_ms < TELNET_HALF_CLOSE_LIMIT_MS) {
        arm_linger();
        return;
    }

    close_client();
}

static void linger_expired(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    telnet.linger_armed = false;
    finish_half_close();
}

static void pump(async_context_t *context, async_when_pending_worker_t *worker) {
    (void) context;
    (void) worker;

    if (telnet.client == NULL) {
        return;
    }

    send_replies();
    send_output();

    /* Window back for what the application has read, and for input held
     * back by replies that have now gone */
    if (telnet.client != NULL) {
        ipv4_tcp_set_receive_space(telnet.client, input_space());
    }

    finish_half_close();
}

static uint16_t on_received(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len, void *context) {
    uint16_t taken;

    (void) context;

    if (connection != telnet.client) {
        return len;                 /* being closed: discard */
    }

    taken = take_input(data, len);
    send_replies();

    return taken;
}

static void on_sent(ipv4_tcp_connection_t *connection, uint16_t space, void *context) {
    (void) space;
    (void) context;

    if (connection == telnet.client) {
        pump(telnet.context, &pump_worker);
    }
}

/* The client has finished sending (FIN), which is not the same as having
 * gone: `nc -N` and scripted clients send a command and then half-close,
 * and still want the reply. Input already received is still delivered and
 * output still sent; finish_half_close() closes once both have drained. */
static void on_peer_closed(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    if (connection != telnet.client || telnet.half_closed) {
        return;
    }

    telnet.half_closed = true;
    telnet.half_closed_ms = now_ms();
    telnet.half_close_quiet_ms = telnet.half_closed_ms;
    finish_half_close();
}

static void on_closed(ipv4_tcp_connection_t *connection, ipv4_tcp_close_reason_t reason, void *context) {
    (void) reason;
    (void) context;

    if (connection == telnet.client) {
        forget_client();
    }
}

/* Queued here and sent by the pump, before any output */
static void offer_options(void) {
    telnet.replies_length = 0;

    if (!telnet.raw) {
        telnet.replies_length = (uint8_t) telnet_options_offer(&telnet.options, telnet.replies);
    }
}

static void reset_for_new_client(void) {
    telnet.filter = (telnet_filter_t) { 0 };
    telnet.half_closed = false;
    offer_options();

    critical_section_enter_blocking(&telnet.lock);
    telnet_ring_clear(&telnet.rx);
    if (telnet.no_replay) {
        telnet_ring_clear(&telnet.tx);
    }
    critical_section_exit(&telnet.lock);
}

/* One client at a time: a new one replaces the old, whose host may have
 * vanished without closing */
static void replace_client(void) {
    if (telnet.client != NULL) {
        ipv4_tcp_connection_t *old = telnet.client;

        forget_client();
        ipv4_tcp_abort(old);        /* no callback follows */
        telnet.stats.replaced++;
    }
}

static void on_connected(ipv4_tcp_connection_t *connection, void *context) {
    (void) context;

    replace_client();
    reset_for_new_client();

    telnet.client = connection;
    telnet.stats.connections++;
    set_connected(true);

    ipv4_tcp_set_no_delay(connection, true);    /* a keystroke's echo should not wait */

    pump(telnet.context, &pump_worker);
}

static const ipv4_tcp_handlers_t handlers = {
    .connected = on_connected,
    .received = on_received,
    .sent = on_sent,
    .peer_closed = on_peer_closed,
    .closed = on_closed,
    .receive_space = PICO_USB_NCM_TELNET_RX_BUFFER_SIZE,
};

/* ------------------------------------------------------------------------- */
/* Public                                                                    */
/* ------------------------------------------------------------------------- */

static void apply_config(const usb_ncm_telnet_config_t *config, uint16_t *port) {
    *port = PICO_USB_NCM_TELNET_PORT;

    if (config != NULL) {
        telnet.no_replay = config->no_replay;
        telnet.raw = config->raw;
        if (config->port != 0) {
            *port = config->port;
        }
    }
}

static bool open_listener(uint16_t port) {
    bool listening;

    async_context_acquire_lock_blocking(telnet.context);
    listening = ipv4_tcp_listen(port, &handlers, NULL);
    if (listening) {
        async_context_add_when_pending_worker(telnet.context, &pump_worker);
    }
    async_context_release_lock(telnet.context);

    return listening;
}

bool usb_ncm_telnet_init(const usb_ncm_telnet_config_t *config) {
    uint16_t port;

    if (telnet.initialised || ipv4_context() == NULL) {
        return false;
    }

    apply_config(config, &port);

    /* Once only: each critical_section_init() claims a hardware spin lock,
     * and a failed init below may be retried */
    if (!telnet.lock_ready) {
        critical_section_init(&telnet.lock);
        telnet.lock_ready = true;
    }

    telnet_ring_init(&telnet.tx, tx_storage, sizeof(tx_storage));
    telnet_ring_init(&telnet.rx, rx_storage, sizeof(rx_storage));
    telnet.context = ipv4_context();

    /* Initialised only once listening: a failure (port taken, no listener
     * free) can then be retried rather than refused for good */
    telnet.initialised = open_listener(port);
    if (!telnet.initialised) {
        telnet.context = NULL;
    }

    return telnet.initialised;
}

bool usb_ncm_telnet_connected(void) {
    return telnet.connected;
}

uint32_t usb_ncm_telnet_write(const uint8_t *data, uint32_t len) {
    uint32_t taken = len;
    bool connected;

    if (!telnet.initialised || len == 0) {
        return 0;
    }

    critical_section_enter_blocking(&telnet.lock);

    connected = telnet.connected;
    if (connected) {
        taken = telnet_ring_write(&telnet.tx, data, len);
        telnet.stats.tx_dropped += len - taken;
    } else {
        telnet.stats.tx_overwritten += telnet_ring_write_overwrite(&telnet.tx, data, len);
    }

    critical_section_exit(&telnet.lock);

    if (connected) {
        request_pump();
    }

    return taken;
}

uint32_t usb_ncm_telnet_read(uint8_t *data, uint32_t len) {
    uint32_t count;

    if (!telnet.initialised) {
        return 0;
    }

    critical_section_enter_blocking(&telnet.lock);
    count = telnet_ring_read(&telnet.rx, data, len);
    critical_section_exit(&telnet.lock);

    if (count > 0) {
        request_pump();             /* window back to the client */
    }

    return count;
}

int usb_ncm_telnet_read_char(void) {
    uint8_t c;

    return usb_ncm_telnet_read(&c, 1) == 1 ? c : -1;
}

const usb_ncm_telnet_stats_t *usb_ncm_telnet_get_stats(void) {
    return &telnet.stats;
}
