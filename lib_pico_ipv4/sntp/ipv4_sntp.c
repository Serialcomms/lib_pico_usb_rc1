/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SNTP client. The request carries a random number where its transmit time
 * would be: the server copies that field into its answer, which ties the
 * answer to the request, and it tells the server nothing about this
 * host's clock. The round trip is measured on the local millisecond clock
 * instead.
 */

#include <string.h>

#include "ipv4_sntp.h"
#include "ipv4_udp.h"

#include "ipv4_internal.h"
#include "ipv4_platform.h"
#include "ipv4_random.h"

#define NTP_PORT                        123
#define NTP_BYTES                       48

_Static_assert(PICO_IPV4_SNTP_MIN_INTERVAL_MS >= 15000, "RFC 4330 section 10: no less than 15 seconds");

#define KISS_CODE(a, b, c, d)           (((uint32_t) (a) << 24) | ((uint32_t) (b) << 16) | ((uint32_t) (c) << 8) | (uint32_t) (d))

#define NTP_FLAGS_OFFSET                0       /* leap indicator, version, mode */
#define NTP_STRATUM_OFFSET              1
#define NTP_ROOT_DELAY_OFFSET           4       /* seconds, 16.16 fixed point */
#define NTP_ROOT_DISPERSION_OFFSET      8       /* the same */
#define NTP_REFERENCE_ID_OFFSET         12      /* the kiss code, at stratum 0 */
#define NTP_ORIGINATE_OFFSET            24
#define NTP_RECEIVE_OFFSET              32
#define NTP_TRANSMIT_OFFSET             40

#define NTP_VERSION_4_CLIENT            0x23    /* no warning, version 4, mode 3 */
#define NTP_VERSION_MODE_MASK           0x3F
#define NTP_VERSION_4_SERVER            0x24    /* version 4, mode 4 */
#define NTP_LEAP_SHIFT                  6
#define NTP_LEAP_UNSYNCHRONISED         3
#define NTP_STRATUM_KISS_OF_DEATH       0
#define NTP_STRATUM_MAX                 15

/* RFC 5905 MAXDISP: a server this far from its reference clock, counting
 * half the delay and all the dispersion, is not synchronised */
#define NTP_ROOT_DISTANCE_LIMIT         (16u << 16)

/* RFC 5905 section 7.4 */
#define KISS_DENY                       KISS_CODE('D', 'E', 'N', 'Y')
#define KISS_RSTR                       KISS_CODE('R', 'S', 'T', 'R')
#define KISS_RATE                       KISS_CODE('R', 'A', 'T', 'E')
#define KISS_EXPERIMENTAL               'X'

/* 1900 to 1970. Subtracted modulo 2^32, which also serves for the era that
 * starts in 2036, when the 32-bit seconds wrap (RFC 4330 section 3). */
#define NTP_TO_UNIX_SECONDS             2208988800u

#define MS_PER_SECOND                   1000u

/* A request lost to an ARP miss never left: it is sent again shortly */
#define SNTP_UNSENT_RETRY_MS            250u
#define SNTP_UNSENT_RETRIES             4

typedef struct {
    uint32_t seconds;
    uint32_t fraction;                  /* of a second, in units of 2^-32 */
} ntp_timestamp_t;

static struct {
    uint32_t generation;                /* of the stack this state belongs to */
    bool outstanding;
    bool sent;
    uint8_t unsent;
    ipv4_address_t server;
    uint16_t port;
    ntp_timestamp_t cookie;
    uint32_t sent_ms;
    bool has_asked;                     /* sent_ms is the time of a request, this one or an earlier */
    ipv4_sntp_callback_t callback;
    void *context;
    async_at_time_worker_t timer;
} sntp;

/* ipv4_init() is about to replace the stack: the timer must not outlive it */
static void before_stack_reset(void) {
    async_context_remove_at_time_worker(ipv4_stack.context, &sntp.timer);
}

static ipv4_reset_hook_t reset_hook = { .before_reset = before_stack_reset };

static void discard_stale_state(void) {
    ipv4_stack_add_reset_hook(&reset_hook);

    if (sntp.generation != ipv4_stack_generation()) {
        memset(&sntp, 0, sizeof(sntp));
        sntp.generation = ipv4_stack_generation();
    }
}

/* ------------------------------------------------------------------------- */
/* Timestamps                                                                */
/* ------------------------------------------------------------------------- */

static ntp_timestamp_t read_timestamp(const uint8_t *at) {
    return (ntp_timestamp_t) { .seconds = ipv4_read_u32(at), .fraction = ipv4_read_u32(at + 4) };
}

static bool timestamps_equal(ntp_timestamp_t a, ntp_timestamp_t b) {
    return a.seconds == b.seconds && a.fraction == b.fraction;
}

static uint32_t fraction_to_ms(uint32_t fraction) {
    return (uint32_t) (((uint64_t) fraction * MS_PER_SECOND) >> 32);
}

/* later - earlier, limited to limit_ms. Zero if they are the other way
 * round. */
static uint32_t ms_between(ntp_timestamp_t earlier, ntp_timestamp_t later, uint32_t limit_ms) {
    uint64_t from = ((uint64_t) earlier.seconds << 32) | earlier.fraction;
    uint64_t to = ((uint64_t) later.seconds << 32) | later.fraction;
    uint64_t difference = to - from;
    uint32_t whole_seconds = (uint32_t) (difference >> 32);
    uint32_t ms;

    if (to < from) {
        return 0;
    }

    if (whole_seconds > limit_ms / MS_PER_SECOND) {
        return limit_ms;
    }

    ms = whole_seconds * MS_PER_SECOND + fraction_to_ms((uint32_t) difference);

    return ms < limit_ms ? ms : limit_ms;
}

/* ------------------------------------------------------------------------- */
/* Asking                                                                    */
/* ------------------------------------------------------------------------- */

static void arm(uint32_t ms) {
    async_context_add_at_time_worker_in_ms(ipv4_stack.context, &sntp.timer, ms);
}

static bool send_request(void) {
    uint8_t *message = ipv4_udp_payload();

    memset(message, 0, NTP_BYTES);
    message[NTP_FLAGS_OFFSET] = NTP_VERSION_4_CLIENT;
    ipv4_write_u32(message + NTP_TRANSMIT_OFFSET, sntp.cookie.seconds);
    ipv4_write_u32(message + NTP_TRANSMIT_OFFSET + 4, sntp.cookie.fraction);

    return ipv4_udp_send(sntp.port, sntp.server, NTP_PORT, NTP_BYTES);
}

static void finish(ipv4_sntp_result_t result, const ipv4_sntp_time_t *time) {
    ipv4_sntp_callback_t callback = sntp.callback;
    void *context = sntp.context;

    async_context_remove_at_time_worker(ipv4_stack.context, &sntp.timer);
    ipv4_udp_unbind(sntp.port);
    sntp.outstanding = false;

    callback(result, time, context);
}

/* How long the next request must still be held back (RFC 4330 section 10
 * rule 1), whichever server it is for */
static uint32_t ms_until_a_request_may_go(void) {
    uint32_t since_last_ms = ipv4_now_ms() - sntp.sent_ms;

    if (!sntp.has_asked || since_last_ms >= PICO_IPV4_SNTP_MIN_INTERVAL_MS) {
        return 0;
    }

    return PICO_IPV4_SNTP_MIN_INTERVAL_MS - since_last_ms;
}

static void ask(void) {
    uint32_t hold_ms = ms_until_a_request_may_go();

    if (hold_ms > 0) {
        arm(hold_ms);
    } else if (send_request()) {
        sntp.sent = true;
        sntp.has_asked = true;
        sntp.sent_ms = ipv4_now_ms();
        arm(PICO_IPV4_SNTP_TIMEOUT_MS);
    } else if (sntp.unsent < SNTP_UNSENT_RETRIES) {
        sntp.unsent++;
        arm(SNTP_UNSENT_RETRY_MS);
    } else {
        finish(IPV4_SNTP_TIMED_OUT, NULL);
    }
}

static void timer_worker(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    if (sntp.sent) {
        finish(IPV4_SNTP_TIMED_OUT, NULL);
    } else {
        ask();
    }
}

/* ------------------------------------------------------------------------- */
/* The answer                                                                */
/* ------------------------------------------------------------------------- */

static bool is_answer_to_request(const ipv4_udp_datagram_t *datagram) {
    const uint8_t *message = datagram->data;

    return sntp.sent && !datagram->broadcast && datagram->source == sntp.server
           && datagram->source_port == NTP_PORT && datagram->len >= NTP_BYTES
           && (message[NTP_FLAGS_OFFSET] & NTP_VERSION_MODE_MASK) == NTP_VERSION_4_SERVER
           && timestamps_equal(read_timestamp(message + NTP_ORIGINATE_OFFSET), sntp.cookie);
}

static bool is_kiss_of_death(const uint8_t *message) {
    return message[NTP_STRATUM_OFFSET] == NTP_STRATUM_KISS_OF_DEATH;
}

/* RFC 5905 section 7.4: codes beginning with X are for experiments and
 * "MUST be ignored if not recognized" */
static bool is_experimental_kiss(const uint8_t *message) {
    return is_kiss_of_death(message) && message[NTP_REFERENCE_ID_OFFSET] == KISS_EXPERIMENTAL;
}

/* DENY and RSTR end the use of the server and RATE slows it. The other
 * codes carry no instruction: the server has no time to give. */
static ipv4_sntp_result_t judge_kiss(const uint8_t *message) {
    switch (ipv4_read_u32(message + NTP_REFERENCE_ID_OFFSET)) {
        case KISS_DENY:
        case KISS_RSTR:
            return IPV4_SNTP_REFUSED;

        case KISS_RATE:
            return IPV4_SNTP_RATE_LIMITED;

        default:
            return IPV4_SNTP_UNSYNCHRONISED;
    }
}

static bool root_is_too_far(const uint8_t *message) {
    uint32_t delay = ipv4_read_u32(message + NTP_ROOT_DELAY_OFFSET);
    uint32_t dispersion = ipv4_read_u32(message + NTP_ROOT_DISPERSION_OFFSET);

    return dispersion >= NTP_ROOT_DISTANCE_LIMIT || delay / 2 + dispersion >= NTP_ROOT_DISTANCE_LIMIT;
}

/* RFC 4330 section 5 and RFC 5905 appendix A.5.1.1: the checks a client
 * makes before believing a reply */
static ipv4_sntp_result_t judge(const uint8_t *message) {
    ntp_timestamp_t transmit = read_timestamp(message + NTP_TRANSMIT_OFFSET);

    if (is_kiss_of_death(message)) {
        return judge_kiss(message);
    }

    if ((message[NTP_FLAGS_OFFSET] >> NTP_LEAP_SHIFT) == NTP_LEAP_UNSYNCHRONISED
        || message[NTP_STRATUM_OFFSET] > NTP_STRATUM_MAX || root_is_too_far(message)
        || (transmit.seconds == 0 && transmit.fraction == 0)) {
        return IPV4_SNTP_UNSYNCHRONISED;
    }

    return IPV4_SNTP_OK;
}

static ipv4_sntp_time_t time_now(const uint8_t *message) {
    ntp_timestamp_t receive = read_timestamp(message + NTP_RECEIVE_OFFSET);
    ntp_timestamp_t transmit = read_timestamp(message + NTP_TRANSMIT_OFFSET);
    uint32_t round_trip_ms = ipv4_now_ms() - sntp.sent_ms;
    uint32_t in_flight_ms = round_trip_ms - ms_between(receive, transmit, round_trip_ms);
    uint32_t ms = fraction_to_ms(transmit.fraction) + in_flight_ms / 2;

    return (ipv4_sntp_time_t) {
        .unix_seconds = transmit.seconds - NTP_TO_UNIX_SECONDS + ms / MS_PER_SECOND,
        .milliseconds = (uint16_t) (ms % MS_PER_SECOND),
        .stratum = message[NTP_STRATUM_OFFSET],
        .round_trip_ms = round_trip_ms,
    };
}

static void on_datagram(const ipv4_udp_datagram_t *datagram, void *context) {
    ipv4_sntp_result_t result;
    ipv4_sntp_time_t time;

    (void) context;

    if (!is_answer_to_request(datagram) || is_experimental_kiss(datagram->data)) {
        return;
    }

    result = judge(datagram->data);

    if (result != IPV4_SNTP_OK) {
        finish(result, NULL);
        return;
    }

    time = time_now(datagram->data);
    finish(IPV4_SNTP_OK, &time);
}

/* ------------------------------------------------------------------------- */
/* API                                                                       */
/* ------------------------------------------------------------------------- */

bool ipv4_sntp_request(ipv4_address_t server, ipv4_sntp_callback_t callback, void *context) {
    discard_stale_state();

    if (sntp.outstanding || callback == NULL || server == IPV4_ADDRESS_NONE) {
        return false;
    }

    sntp.port = ipv4_udp_bind_ephemeral(on_datagram, NULL);

    if (sntp.port == 0) {
        return false;
    }

    sntp.outstanding = true;
    sntp.sent = false;
    sntp.unsent = 0;
    sntp.server = server;
    sntp.cookie = (ntp_timestamp_t) { .seconds = ipv4_random(), .fraction = ipv4_random() | 1u };
    sntp.callback = callback;
    sntp.context = context;
    sntp.timer.do_work = timer_worker;

    ask();
    return true;
}
