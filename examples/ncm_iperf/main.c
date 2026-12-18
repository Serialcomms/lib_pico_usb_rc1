/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ncm_iperf: throughput over the USB link. Takes a DHCP lease from the host,
 * listens for an iPerf 2 test on TCP 5001, and runs one towards the host on
 * a keypress. The endpoint is iperf.c, on lib_pico_ipv4's TCP.
 *
 * iPerf 2, NOT iperf3, whose protocol is different. Install "iperf" (apt,
 * brew, or the Windows 2.x zip).
 *
 * CEILING. Full-speed bulk carries at most 19 x 64-byte transactions per 1 ms
 * frame: 9728 kbit/s before any framing.
 *
 * RUNNING IT. The device always listens:
 *
 *   iperf -c <address on the console> -i 1 -t 30      host to device
 *   iperf -c <address> -t 30 -r                       then device to host
 *   iperf -c <address> -t 30 -d                       both at once
 *
 * Or run "iperf -s" on the host, then Esc then "c" here: a test towards the
 * lease's gateway, which under ICS or NAT is the host. Test from the host;
 * another machine needs a port forward (docs/HOST_SERVER_ACCESS.md). The
 * host must be set up first (docs/HOST_SETUP.md).
 *
 * CONTEXTS. The IP stack and iperf.c run in lib_pico_ipv4's async context, a
 * low-priority interrupt on core 0. Their callbacks only set single-word
 * flags here; the main loop copies results under the async context lock and
 * does all printing, which keeps console output off the measured path. Only
 * the USB interrupt can move to core 1 (USB_IRQ_CORE=1).
 *
 * BUILD OPTIONS (see CMakeLists.txt)
 *
 *   -DIPERF_CONSOLE=usb|uart|none           console (usb default)
 *   -DIPERF_TCP_RECEIVE_WINDOW=5840         bytes the host may have in flight
 *   -DIPERF_TCP_SEND_BUFFER=5840            bytes the device may have in flight
 *   -DIPERF_NCM_TX_QUEUE_SIZE=8192          NCM transmit queue
 *   -DIPERF_NCM_NTB_IN_SIZE=8192            NTB size, device to host
 *   -DIPERF_NCM_NTB_OUT_SIZE=4096           NTB size, host to device
 *   -DIPERF_PORT=5001                       listening port
 *   -DIPERF_CLIENT_SECONDS=10               length of a test started here
 *   -DDEVICE_IP=a.b.c.d                     fixed /24 address instead of DHCP
 *   -DDEVICE_GATEWAY=a.b.c.d                with DEVICE_IP: target of 'c'
 *   -DIPERF_TEMPERATURE=0                   leave out the chip sensor
 *   -DDEVICE_VERSION=0x0101                 USB bcdDevice
 *   -DUSB_IRQ_CORE=1                        USB interrupt on core 1
 *
 * RESULTS. Earlier figures in this file were measured on a different IP
 * stack and need re-measuring here. lib_pico_ipv4's README gives, on a Tiny
 * 2350 with a 5840-byte send buffer: 7110 kbit/s host to device, 7910 device
 * to host.
 */

/* Before the includes: each decides whether a header is included */
#ifndef IPERF_TEMPERATURE
#define IPERF_TEMPERATURE       1
#endif

/* The console is not free: the CDC function adds endpoints that the host
 * polls, spending transaction slots the network function needs.
 *
 *   USB   the CDC console
 *   UART  stdio on the board's default UART, off the bus
 *   NONE  nothing prints and nothing is polled: the clean measurement */
#define IPERF_CONSOLE_USB       0
#define IPERF_CONSOLE_UART      1
#define IPERF_CONSOLE_NONE      2

#ifndef IPERF_CONSOLE
#define IPERF_CONSOLE           IPERF_CONSOLE_USB
#endif

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pico/version.h"
#include "hardware/clocks.h"

#if IPERF_TEMPERATURE
#include "hardware/adc.h"
#endif

#include "usb_device.h"
#include "usb_ncm.h"

#if IPERF_CONSOLE == IPERF_CONSOLE_USB
#include "usb_cdc.h"
#endif

#include "ipv4.h"
#include "ipv4_usb_ncm.h"
#include "ipv4_dhcp.h"
#include "ipv4_tcp.h"

#include "iperf.h"
#include "build_version.h"      /* BUILD_GIT_HASH, generated at build time */

#if USB_IRQ_CORE == 1
#include "usb_multicore.h"
#endif

#if PICO_RP2350
#define CHIP_NAME               "RP2350"
#else
#define CHIP_NAME               "RP2040"
#endif

/* The status line is composed every STATUS_INTERVAL_MS and printed when it
 * changes, or every STATUS_HEARTBEAT_MS regardless */
#define STATUS_INTERVAL_MS      5000
#define STATUS_HEARTBEAT_MS     60000
#define MENU_TIMEOUT_MS         10000
#define RESULT_POLL_MS          100

#ifndef IPERF_PORT
#define IPERF_PORT              IPERF_DEFAULT_PORT
#endif

#ifndef IPERF_CLIENT_SECONDS
#define IPERF_CLIENT_SECONDS    10
#endif

/* 19 x 64 bytes per 1 ms frame. Every percentage printed is of this. */
#define USB_FS_BULK_KBITPS      9728u

/* Payload bytes in a full TCP segment over Ethernet */
#define TCP_SEGMENT_BYTES       1460u

#ifndef DEVICE_VERSION
#define DEVICE_VERSION          0x0100
#endif

#ifndef BUILD_UF2_VERSION
#define BUILD_UF2_VERSION       "(no version set)"
#endif

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static usb_ncm_t net;

#if IPERF_CONSOLE == IPERF_CONSOLE_USB
static usb_cdc_t console;
#endif

typedef enum {
    STAGE_NO_LINK = 0,          /* the host has not enabled the interface */
    STAGE_WAITING_LEASE,        /* asking for an address */
    STAGE_READY,                /* addressed, and listening for a test */
} stage_t;

/* Written in the async context, read by the main loop: single words */
static volatile stage_t stage;
static volatile bool test_running;
static volatile bool link_reported = true;
static volatile bool lease_reported = true;
static volatile uint32_t last_frame_ms;     /* 0 = nothing received yet */
static volatile uint32_t link_up_ms;
static volatile bool banner_pending;        /* from the USB interrupt */

/* Frame and segment counts when each direction's test started and ended.
 * Written in the async context, read under the lock. */
typedef struct {
    uint32_t frames_in;
    uint32_t frames_out;
    uint32_t tcp_sent;
    uint32_t tcp_received;
    uint32_t tcp_retransmitted;
} traffic_t;

static traffic_t traffic_at_start[IPERF_DIRECTIONS];
static traffic_t traffic_at_end[IPERF_DIRECTIONS];
static uint8_t tests_running;               /* async context only */

/* The main loop's own, from the results it has reported */
static struct {
    uint32_t tests_in;
    uint32_t tests_out;
    uint32_t tests_failed;
    uint32_t best_in_kbitps;
    uint32_t best_out_kbitps;
} tally;

/* ------------------------------------------------------------------------- */
/* LED                                                                       */
/* ------------------------------------------------------------------------- */

/*   red steady       no link
 *   blue flashing    asking for an address
 *   green steady     addressed, listening, idle
 *   green flashing   a test is running, in either direction
 *
 * On a board with one LED: dark, blinking or solid. RGB pins come from the
 * board header for the Pimoroni Tiny boards, or from -DLED_RGB_R_PIN etc. */
#if !defined(LED_RGB_R_PIN) && defined(TINY2350_LED_R_PIN)
#define LED_RGB_R_PIN           TINY2350_LED_R_PIN
#define LED_RGB_G_PIN           TINY2350_LED_G_PIN
#define LED_RGB_B_PIN           TINY2350_LED_B_PIN
#endif

#if !defined(LED_RGB_R_PIN) && defined(TINY2040_LED_R_PIN)
#define LED_RGB_R_PIN           TINY2040_LED_R_PIN
#define LED_RGB_G_PIN           TINY2040_LED_G_PIN
#define LED_RGB_B_PIN           TINY2040_LED_B_PIN
#endif

#if defined(LED_RGB_R_PIN) && defined(LED_RGB_G_PIN) && defined(LED_RGB_B_PIN)
#define LED_IS_RGB              1
#ifndef LED_RGB_ACTIVE_LOW
#define LED_RGB_ACTIVE_LOW      1
#endif
#else
#define LED_IS_RGB              0
#endif

/* Not every board header flags an active-low LED (the Tiny 2350's does not):
 * pass -DPICO_DEFAULT_LED_PIN_INVERTED=1 for those */
#if defined(PICO_DEFAULT_LED_PIN) && !defined(PICO_DEFAULT_LED_PIN_INVERTED)
#define PICO_DEFAULT_LED_PIN_INVERTED 0
#endif

#define LED_BLINK_MS            250

static bool led_is_busy(void) {
    return stage == STAGE_WAITING_LEASE || test_running;
}

static bool led_blink_phase(uint32_t now_ms) {
    return ((now_ms / LED_BLINK_MS) & 1) == 0;
}

#if LED_IS_RGB

#define LED_RED                 0x1u
#define LED_GREEN               0x2u
#define LED_BLUE                0x4u

static void led_write_channel(uint pin, bool on) {
    gpio_put(pin, LED_RGB_ACTIVE_LOW ? !on : on);
}

static void led_show(uint8_t colour) {
    led_write_channel(LED_RGB_R_PIN, (colour & LED_RED) != 0);
    led_write_channel(LED_RGB_G_PIN, (colour & LED_GREEN) != 0);
    led_write_channel(LED_RGB_B_PIN, (colour & LED_BLUE) != 0);
}

static void led_init_channel(uint pin) {
    gpio_init(pin);
    gpio_set_dir(pin, GPIO_OUT);
}

/* Driven off explicitly: an active-low LED is lit once its pin is an output */
static void led_init(void) {
    led_init_channel(LED_RGB_R_PIN);
    led_init_channel(LED_RGB_G_PIN);
    led_init_channel(LED_RGB_B_PIN);
    led_show(0);
}

static uint8_t led_stage_colour(stage_t s) {
    switch (s) {
        case STAGE_NO_LINK:        return LED_RED;
        case STAGE_WAITING_LEASE:  return LED_BLUE;
        case STAGE_READY:          return LED_GREEN;
        default:                   return 0;
    }
}

static void led_update(uint32_t now_ms) {
    bool on = !led_is_busy() || led_blink_phase(now_ms);

    led_show(on ? led_stage_colour(stage) : 0);
}

#else /* one LED, or none */

static void led_write(bool on) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_put(PICO_DEFAULT_LED_PIN, PICO_DEFAULT_LED_PIN_INVERTED ? !on : on);
#else
    (void) on;
#endif
}

static void led_init(void) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#endif
    led_write(false);
}

static void led_update(uint32_t now_ms) {
    if (stage == STAGE_NO_LINK) {
        led_write(false);
    } else if (led_is_busy()) {
        led_write(led_blink_phase(now_ms));
    } else {
        led_write(true);
    }
}

#endif /* LED_IS_RGB */

/* ------------------------------------------------------------------------- */
/* Chip temperature                                                          */
/* ------------------------------------------------------------------------- */

#if IPERF_TEMPERATURE

/* Hundredths of a degree from the uncalibrated die sensor:
 * T = 27 - (V - 0.706) / 0.001721. Widened before multiplying: a raw
 * reading near 876 times 3300000 overflows 32 bits. */
static int32_t temperature_centi_c(void) {
    uint16_t raw;
    int32_t microvolts;

    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);
    raw = adc_read();
    microvolts = (int32_t) (((uint64_t) raw * 3300000u) / 4096u);

    return 2700 - ((microvolts - 706000) * 100) / 1721;
}

static void temperature_init(void) {
    adc_init();
    adc_set_temp_sensor_enabled(true);
}

static void format_centi_c(char *out, size_t size, int32_t centi_c) {
    int32_t magnitude = centi_c < 0 ? -centi_c : centi_c;

    snprintf(out, size, "%s%ld.%02ld", centi_c < 0 ? "-" : "",
             (long) (magnitude / 100), (long) (magnitude % 100));
}

#else

static void temperature_init(void) {
}

#endif /* IPERF_TEMPERATURE */

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

/* Every print sits behind console_ready(), so a console nobody reads cannot
 * block the main loop */

#if IPERF_CONSOLE == IPERF_CONSOLE_USB

/* Before usb_ncm_init(): class instances take interface numbers in call
 * order */
static void console_init(void) {
    static const usb_cdc_config_t cdc_config = {
        .name = "ncm_iperf console",
    };

    usb_cdc_init(&console, &cdc_config);
    usb_cdc_stdio_init(&console);
}

static bool console_ready(void) {
    return usb_cdc_connected(&console);
}

static int console_read_char(void) {
    return usb_cdc_read_char(&console);
}

static const char *console_name(void) {
    return "usb cdc (shares the bus with the link)";
}

#elif IPERF_CONSOLE == IPERF_CONSOLE_UART

static void console_init(void) {
    stdio_uart_init();
}

/* A UART cannot tell whether anyone is listening */
static bool console_ready(void) {
    return true;
}

static int console_read_char(void) {
    return getchar_timeout_us(0);
}

static const char *console_name(void) {
    return "uart (off the usb bus)";
}

#else /* IPERF_CONSOLE_NONE */

static void console_init(void) {
}

static bool console_ready(void) {
    return false;
}

static int console_read_char(void) {
    return PICO_ERROR_TIMEOUT;
}

static const char *console_name(void) {
    return "none";
}

#endif /* IPERF_CONSOLE */

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static uint32_t now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

static const char *uptime(char *out, size_t size) {
    uint32_t seconds = now_ms() / 1000;

    snprintf(out, size, "%lu:%02lu:%02lu",
             (unsigned long) (seconds / 3600),
             (unsigned long) ((seconds / 60) % 60),
             (unsigned long) (seconds % 60));

    return out;
}

static void print_when(void) {
    char when[24];

    printf("up %s  ", uptime(when, sizeof(when)));
}

/* -1 if the stamp was never taken */
static int32_t seconds_since(uint32_t stamp_ms) {
    if (stamp_ms == 0) {
        return -1;
    }

    return (int32_t) ((now_ms() - stamp_ms) / 1000);
}

static void format_address(char *out, size_t size, ipv4_address_t address) {
    snprintf(out, size, "%u.%u.%u.%u",
             (unsigned) (address >> 24), (unsigned) (address >> 16 & 0xFF),
             (unsigned) (address >> 8 & 0xFF), (unsigned) (address & 0xFF));
}

static void print_address(ipv4_address_t address) {
    char text[16];

    format_address(text, sizeof(text), address);
    printf("%s", text);
}

/* Rounded to nearest */
static uint32_t percent_of_ceiling(uint32_t kbitps) {
    return (kbitps * 100u + USB_FS_BULK_KBITPS / 2u) / USB_FS_BULK_KBITPS;
}

static uint32_t rounded_ratio(uint64_t numerator, uint32_t denominator) {
    if (denominator == 0) {
        return 0;
    }

    return (uint32_t) ((numerator + denominator / 2u) / denominator);
}

/* ------------------------------------------------------------------------- */
/* Async context: callbacks from the stack and iperf.c                       */
/* ------------------------------------------------------------------------- */

static void traffic_read(traffic_t *traffic) {
    const ipv4_counters_t *counters = ipv4_counters();

    traffic->frames_in = usb_ncm_frames_received(&net);
    traffic->frames_out = usb_ncm_frames_sent(&net);
    traffic->tcp_sent = counters->tcp_sent;
    traffic->tcp_received = counters->tcp_received;
    traffic->tcp_retransmitted = counters->tcp_retransmitted;
}

static void on_test_changed(iperf_direction_t direction, bool running) {
    traffic_read(running ? &traffic_at_start[direction] : &traffic_at_end[direction]);

    if (running) {
        tests_running++;
    } else {
        tests_running--;
    }

    test_running = tests_running > 0;
}

static void on_link_changed(bool up, void *context) {
    (void) context;

    if (up) {
        link_up_ms = now_ms();
        last_frame_ms = 0;
        stage = ipv4_address() != 0 ? STAGE_READY : STAGE_WAITING_LEASE;
    } else {
        stage = STAGE_NO_LINK;
    }

    link_reported = false;
}

static void on_address_changed(bool bound, void *context) {
    (void) context;

    if (bound) {
        stage = STAGE_READY;
    } else {
        stage = ipv4_link_up() ? STAGE_WAITING_LEASE : STAGE_NO_LINK;
    }

    lease_reported = false;
}

/* Timestamps only: this is on the receive path being measured */
static bool claim_frame(const uint8_t *frame, uint16_t len, void *context) {
    (void) frame;
    (void) len;
    (void) context;

    last_frame_ms = now_ms();

    return false;
}

/* ------------------------------------------------------------------------- */
/* Results, copied under the lock and printed from the main loop             */
/* ------------------------------------------------------------------------- */

typedef struct {
    iperf_result_t results[IPERF_DIRECTIONS];
    traffic_t start[IPERF_DIRECTIONS];
    traffic_t end[IPERF_DIRECTIONS];
} snapshot_t;

static void snapshot_take(snapshot_t *snapshot) {
    async_context_acquire_lock_blocking(ipv4_context());
    for (int d = 0; d < IPERF_DIRECTIONS; d++) {
        snapshot->results[d] = *iperf_result((iperf_direction_t) d);
        snapshot->start[d] = traffic_at_start[d];
        snapshot->end[d] = traffic_at_end[d];
    }

    async_context_release_lock(ipv4_context());
}

static const char *direction_name(iperf_direction_t direction) {
    return direction == IPERF_HOST_TO_DEVICE ? "host to device" : "device to host";
}

static const char *outcome_name(iperf_outcome_t outcome) {
    switch (outcome) {
        case IPERF_COMPLETE:       return "complete";
        case IPERF_BROKEN_OFF:     return "broken off (reset, timed out, link down or aborted)";
        case IPERF_NOT_CONNECTED:  return "not connected - is `iperf -s` running on the host?";
        case IPERF_RUNNING:        return "running";
        default:                   return "not run";
    }
}

static void tally_result(iperf_direction_t direction, const iperf_result_t *result) {
    uint32_t kbitps = iperf_kbit_per_second(result);
    bool inbound = direction == IPERF_HOST_TO_DEVICE;
    uint32_t *best = inbound ? &tally.best_in_kbitps : &tally.best_out_kbitps;

    if (result->outcome != IPERF_COMPLETE) {
        tally.tests_failed++;
        return;
    }

    if (inbound) {
        tally.tests_in++;
    } else {
        tally.tests_out++;
    }

    if (kbitps > *best) {
        *best = kbitps;
    }
}

static void print_rate_line(iperf_direction_t direction, const iperf_result_t *result) {
    uint32_t kbitps = iperf_kbit_per_second(result);

    print_when();
    printf("test %s: %lu kbit/s (%lu%% of the %u kbit/s bus ceiling)\n",
           direction_name(direction), (unsigned long) kbitps,
           (unsigned long) percent_of_ceiling(kbitps), (unsigned) USB_FS_BULK_KBITPS);
}

/* Frames in the payload's direction carry it; frames the other way are
 * mostly ACKs. Counted from the test's start to its end, so the two tests
 * of a -d run share their counts. */
static void print_frame_lines(iperf_direction_t direction, const iperf_result_t *result,
                              const traffic_t *start, const traffic_t *end) {
    uint32_t in = end->frames_in - start->frames_in;
    uint32_t out = end->frames_out - start->frames_out;
    bool inbound = direction == IPERF_HOST_TO_DEVICE;
    uint32_t carrying = inbound ? in : out;
    uint32_t acking = inbound ? out : in;

    print_when();
    printf("              %llu bytes in %lums, %lu frames at %lu bytes each\n",
           (unsigned long long) result->bytes, (unsigned long) result->duration_ms,
           (unsigned long) carrying, (unsigned long) rounded_ratio(result->bytes, carrying));

    print_when();
    printf("              %lu frames back", (unsigned long) acking);

    if (acking > 0) {
        printf(", 1 per %lu.%lu data frames\n", (unsigned long) (carrying / acking),
               (unsigned long) ((carrying * 10u / acking) % 10u));
    } else {
        printf("\n");
    }
}

static void print_segment_line(const iperf_result_t *result, const traffic_t *start, const traffic_t *end) {
    uint32_t sent = end->tcp_sent - start->tcp_sent;
    uint32_t received = end->tcp_received - start->tcp_received;
    uint32_t resent = end->tcp_retransmitted - start->tcp_retransmitted;
    uint64_t minimum = (result->bytes + TCP_SEGMENT_BYTES - 1u) / TCP_SEGMENT_BYTES;

    print_when();
    printf("              tcp segments %lu out, %lu in, %lu retransmitted; "
           "%llu data segments minimum\n",
           (unsigned long) sent, (unsigned long) received, (unsigned long) resent,
           (unsigned long long) minimum);
}

static void report_result(iperf_direction_t direction, const snapshot_t *snapshot) {
    const iperf_result_t *result = &snapshot->results[direction];

    tally_result(direction, result);

    if (!console_ready()) {
        return;
    }

    if (result->outcome != IPERF_COMPLETE) {
        print_when();
        printf("test %s %s, after %llu bytes in %lums\n", direction_name(direction),
               outcome_name(result->outcome), (unsigned long long) result->bytes,
               (unsigned long) result->duration_ms);
        return;
    }

    print_rate_line(direction, result);
    print_frame_lines(direction, result, &snapshot->start[direction], &snapshot->end[direction]);
    print_segment_line(result, &snapshot->start[direction], &snapshot->end[direction]);
}

/* Called every RESULT_POLL_MS. A test that ended since the last call has a
 * larger finished count. */
static void poll_results(void) {
    static uint32_t reported[IPERF_DIRECTIONS];
    snapshot_t snapshot;

    snapshot_take(&snapshot);

    for (int d = 0; d < IPERF_DIRECTIONS; d++) {
        /* A new test that began before this poll saw the last one end:
         * reported when it finishes */
        if (snapshot.results[d].outcome == IPERF_RUNNING) {
            continue;
        }

        if (snapshot.results[d].finished != reported[d]) {
            reported[d] = snapshot.results[d].finished;
            report_result((iperf_direction_t) d, &snapshot);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Tests started here                                                        */
/* ------------------------------------------------------------------------- */

/* Device to host, towards the gateway: under ICS or NAT, the host */
static void client_start(void) {
    ipv4_address_t host;
    bool running = false;
    bool started = false;

    async_context_acquire_lock_blocking(ipv4_context());
    host = ipv4_gateway();

    if (stage == STAGE_READY && host != 0) {
        running = iperf_client_running();
        started = !running && iperf_client_start(host, IPERF_PORT, IPERF_CLIENT_SECONDS);
    }

    async_context_release_lock(ipv4_context());

    print_when();

    if (stage != STAGE_READY || host == 0) {
        printf("no address or gateway yet - nothing to test against\n");
    } else if (running) {
        printf("a test towards the host is already running - ESC then 'a' aborts it\n");
    } else if (!started) {
        printf("could not start a test towards the host - no TCP connection free\n");
    } else {
        printf("device to host test started towards ");
        print_address(host);
        printf(":%u for %us - needs `iperf -s` on the host\n",
               (unsigned) IPERF_PORT, (unsigned) IPERF_CLIENT_SECONDS);
    }
}

static void client_abort(void) {
    bool aborted;

    async_context_acquire_lock_blocking(ipv4_context());
    aborted = iperf_client_abort();
    async_context_release_lock(ipv4_context());

    print_when();
    printf(aborted ? "aborting the test towards the host\n" : "no test towards the host is running\n");
}

/* ------------------------------------------------------------------------- */
/* Console screens                                                           */
/* ------------------------------------------------------------------------- */

static const char *stage_name(void) {
    switch (stage) {
        case STAGE_NO_LINK:       return "waiting for the host to bring the interface up";
        case STAGE_WAITING_LEASE: return "asking for an address";
        case STAGE_READY:         return "addressed, listening for a test";
        default:                  return "?";
    }
}

static void append_text(char *out, size_t size, size_t *used, const char *text) {
    while (*text != '\0' && *used + 1 < size) {
        out[(*used)++] = *text++;
    }

    out[*used] = '\0';
}

static void append_address_part(char *out, size_t size, size_t *used) {
    char scratch[48];

    if (stage != STAGE_READY) {
        append_text(out, size, used, "Pico IP unknown");
        return;
    }

    append_text(out, size, used, "Pico IP ");
    format_address(scratch, sizeof(scratch), ipv4_address());
    append_text(out, size, used, scratch);
    snprintf(scratch, sizeof(scratch), ", listening on %u", (unsigned) IPERF_PORT);
    append_text(out, size, used, scratch);
}

static void append_best_part(char *out, size_t size, size_t *used) {
    char scratch[64];

    if (tally.tests_in == 0 && tally.tests_out == 0) {
        append_text(out, size, used, ", no test run yet");
        return;
    }

    snprintf(scratch, sizeof(scratch), ", best %lu / %lu kbit/s in / out",
             (unsigned long) tally.best_in_kbitps, (unsigned long) tally.best_out_kbitps);
    append_text(out, size, used, scratch);
}

/* Nothing that moves during a test, or print-on-change would print every
 * interval while traffic flows */
static void compose_status(char *out, size_t size, const char *temperature) {
    size_t used = 0;

    out[0] = '\0';
    append_address_part(out, size, &used);

    if (stage == STAGE_NO_LINK) {
        append_text(out, size, &used, " - waiting for the host to bring the interface up");
    } else if (stage == STAGE_WAITING_LEASE) {
        append_text(out, size, &used, " - asking for an address");
    }

    if (test_running) {
        append_text(out, size, &used, ", test running");
    }

    if (temperature != NULL) {
        append_text(out, size, &used, ", board temp ");
        append_text(out, size, &used, temperature);
        append_text(out, size, &used, "C");
    }

    if (stage == STAGE_READY && !test_running) {
        append_best_part(out, size, &used);
    }
}

static void print_banner_settings(void) {
    printf("bus ceiling   %u kbit/s payload (full-speed bulk, 19 x 64 bytes per 1ms frame)\n",
           (unsigned) USB_FS_BULK_KBITPS);
    printf("tcp           receive window %u bytes, send buffer %u bytes\n",
           (unsigned) PICO_IPV4_TCP_RECEIVE_WINDOW, (unsigned) PICO_IPV4_TCP_SEND_BUFFER);
    printf("ntb sizes     %u in, %u out, up to %u datagrams per block\n",
           (unsigned) PICO_USB_NCM_NTB_IN_SIZE, (unsigned) PICO_USB_NCM_NTB_OUT_SIZE,
           (unsigned) PICO_USB_NCM_MAX_DATAGRAMS_OUT);
}

static void print_banner_usage(void) {
    printf("to measure    host to device:  iperf -c <the address above> -i 1 -t 30\n");
    printf("              then back:       iperf -c <address> -t 30 -r\n");
    printf("              both at once:    iperf -c <address> -t 30 -d\n");
    printf("              device to host:  iperf -s on the host, then ESC then 'c' here (%us)\n",
           (unsigned) IPERF_CLIENT_SECONDS);
    printf("\n");
    printf("LED status    Red Steady     - no network\n");
    printf("              Blue Flashing  - waiting for an address\n");
    printf("              Green Steady   - addressed and listening\n");
    printf("              Green Flashing - running a test\n");
    printf("\n");
    printf("ESC           for the menu\n");
}

static void print_banner(void) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    printf("\n");
    printf("ncm_iperf - USB Ethernet, throughput measured with iPerf 2\n");
    printf("==========================================================\n");
    printf("build         %s (%s), built %s %s\n", BUILD_UF2_VERSION, BUILD_GIT_HASH, __DATE__, __TIME__);
    printf("lib_pico_usb + lib_pico_ipv4, Pico SDK %s, %s at %lu MHz, USB on core %u\n",
           PICO_SDK_VERSION_STRING, CHIP_NAME, (unsigned long) (clock_get_hz(clk_sys) / 1000000u),
           usb_device_get_irq_core());
    printf("board         %s\n", board_id);
    printf("MAC           %02X:%02X:%02X:%02X:%02X:%02X (from the board's unique id)\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
#if defined(DEVICE_IP_A)
    printf("IP            fixed, %u.%u.%u.%u/24\n", DEVICE_IP_A, DEVICE_IP_B, DEVICE_IP_C, DEVICE_IP_D);
#else
    printf("IP            from DHCP\n");
#endif
    printf("protocol      iPerf 2 on port %u - iperf3 will NOT work\n", (unsigned) IPERF_PORT);
    print_banner_settings();
    printf("\n");
    print_banner_usage();
    printf("\n");
}

static void print_lease(void) {
    ipv4_address_t address;
    ipv4_address_t gateway;

    async_context_acquire_lock_blocking(ipv4_context());
    address = ipv4_address();
    gateway = ipv4_gateway();
    async_context_release_lock(ipv4_context());

    if (address == 0) {
        printf("none yet\n");
        return;
    }

    print_address(address);
    printf(" via ");
    print_address(gateway);
    printf("\n");
}

static void print_iperf_counters(void) {
    printf("iperf port            %u (iPerf 2 protocol, not iperf3)\n", (unsigned) IPERF_PORT);
    printf("iperf tests           %lu in, %lu out, %lu not complete\n",
           (unsigned long) tally.tests_in, (unsigned long) tally.tests_out,
           (unsigned long) tally.tests_failed);
    printf("iperf best in         %lu kbit/s (%lu%% of the bus ceiling)\n",
           (unsigned long) tally.best_in_kbitps,
           (unsigned long) percent_of_ceiling(tally.best_in_kbitps));
    printf("iperf best out        %lu kbit/s (%lu%% of the bus ceiling)\n",
           (unsigned long) tally.best_out_kbitps,
           (unsigned long) percent_of_ceiling(tally.best_out_kbitps));
    printf("iperf running         %s\n", test_running ? "yes" : "no");
}

/* The settings that decide the figure, so a console log names its build */
static void print_tuning(void) {
    printf("tcp receive window    %u bytes\n", (unsigned) PICO_IPV4_TCP_RECEIVE_WINDOW);
    printf("tcp send buffer       %u bytes\n", (unsigned) PICO_IPV4_TCP_SEND_BUFFER);
    printf("ntb in / out          %u / %u bytes, %u datagrams max\n",
           (unsigned) PICO_USB_NCM_NTB_IN_SIZE, (unsigned) PICO_USB_NCM_NTB_OUT_SIZE,
           (unsigned) PICO_USB_NCM_MAX_DATAGRAMS_OUT);
    printf("ncm tx queue          %u bytes, holds %u frames of %u\n",
           (unsigned) PICO_USB_NCM_TX_QUEUE_SIZE,
           (unsigned) (PICO_USB_NCM_TX_QUEUE_SIZE / (PICO_USB_NCM_MTU + 2)),
           (unsigned) PICO_USB_NCM_MTU);
    printf("console               %s\n", console_name());
}

static void print_link_counters(void) {
    char scratch[24];

    printf("\n");
    printf("stage                 %s\n", stage_name());
    printf("uptime                %s\n", uptime(scratch, sizeof(scratch)));
    printf("link                  %s", ipv4_link_up() ? "up" : "down");

    if (ipv4_link_up() && seconds_since(link_up_ms) >= 0) {
        printf(" for %lds\n", (long) seconds_since(link_up_ms));
    } else {
        printf("\n");
    }

    printf("address               ");
    print_lease();
    printf("frames in / out       %lu / %lu\n",
           (unsigned long) usb_ncm_frames_received(&net), (unsigned long) usb_ncm_frames_sent(&net));
    printf("frames filtered       %lu (host filter 0x%02X)\n",
           (unsigned long) usb_ncm_frames_filtered(&net), usb_ncm_packet_filter(&net));
    printf("blocks rejected       %lu %s\n", (unsigned long) usb_ncm_blocks_rejected(&net),
           usb_ncm_blocks_rejected(&net) == 0 ? "ok" : "<-- host sent a malformed NTB");
    printf("last frame in         ");

    if (seconds_since(last_frame_ms) < 0) {
        printf("never\n");
    } else {
        printf("%lds ago\n", (long) seconds_since(last_frame_ms));
    }
}

/* Copied under the lock, so the figures are from one moment */
static void print_stack_counters(void) {
    ipv4_counters_t counters;

    async_context_acquire_lock_blocking(ipv4_context());
    counters = *ipv4_counters();
    async_context_release_lock(ipv4_context());

    printf("transmit refused      %lu (link queue full; TCP sends again)\n",
           (unsigned long) counters.tx_refused);
    printf("link stalls           %lu\n", (unsigned long) counters.link_stalls);
    printf("arp misses            %lu\n", (unsigned long) counters.arp_misses);
    printf("tcp segments          %lu out, %lu in\n",
           (unsigned long) counters.tcp_sent, (unsigned long) counters.tcp_received);
    printf("tcp retransmitted     %lu\n", (unsigned long) counters.tcp_retransmitted);
    printf("tcp out of order      %lu (dropped)\n", (unsigned long) counters.tcp_out_of_order);
    printf("tcp resets sent       %lu\n", (unsigned long) counters.tcp_resets_sent);
}

static void print_device_counters(void) {
#if IPERF_TEMPERATURE
    char scratch[16];

    format_centi_c(scratch, sizeof(scratch), temperature_centi_c());
    printf("chip die temperature  %sC (uncalibrated)\n", scratch);
#endif

    printf("bus resets            %lu\n", (unsigned long) usb_device_get_stats()->bus_resets);
#if PICO_USB_RP2040_E15_FIX
    printf("e15 deferrals         %lu\n", (unsigned long) usb_device_get_stats()->e15_deferrals);
#else
    printf("e15 deferrals         workaround off\n");
#endif
}

static void print_counters(void) {
    print_link_counters();
    print_stack_counters();
    print_iperf_counters();
    print_tuning();
    print_device_counters();
    printf("\n");
}

/* Printed when changed, and once a minute regardless, so an idle board is
 * not silent */
static void print_status(void) {
    static char previous[220];
    static uint32_t last_printed_ms;
    char current[220];
    uint32_t now = now_ms();

    /* Compared without the temperature, which never repeats */
    compose_status(current, sizeof(current), NULL);

    if (strcmp(current, previous) == 0 && last_printed_ms != 0
        && now - last_printed_ms < STATUS_HEARTBEAT_MS) {
        return;
    }

    snprintf(previous, sizeof(previous), "%s", current);
    last_printed_ms = now;

#if IPERF_TEMPERATURE
    {
        char temperature[16];

        format_centi_c(temperature, sizeof(temperature), temperature_centi_c());
        compose_status(current, sizeof(current), temperature);
    }
#endif

    print_when();
    printf("%s\n", current);
}

static void report_link_change(void) {
    link_reported = true;

    print_when();

    if (ipv4_link_up()) {
        printf("host brought the interface up\n");
    } else {
        printf("host took the interface down - any test in flight was broken off\n");
    }
}

static void report_lease(void) {
    lease_reported = true;

    print_when();

    if (stage != STAGE_READY) {
        printf("lease lost - asking again\n");
        return;
    }

    printf("address ");
    print_lease();
    print_when();
    printf("listening on %u - `iperf -c ", (unsigned) IPERF_PORT);
    print_address(ipv4_address());
    printf(" -i 1 -t 30` from the host\n");
}

/* ------------------------------------------------------------------------- */
/* Menu                                                                      */
/* ------------------------------------------------------------------------- */

static void print_both_ways_hint(void) {
    print_when();
    printf("both directions at once: `iperf -c ");
    print_address(ipv4_address());
    printf(" -t 30 -d` on the host\n");
}

static void warm_reboot(void) {
    print_when();
    printf("rebooting (warm)\n");
    sleep_ms(50);                   /* let the console drain */
    usb_device_reboot(false);       /* disconnects first, so the hub sees it go */
}

static void menu_select(int c) {
    switch (c) {
        case 's': print_counters(); break;
        case 'b': print_banner(); break;
        case 'c': client_start(); break;
        case 'd': print_both_ways_hint(); break;
        case 'a': client_abort(); break;
        case 'w': warm_reboot(); break;
        default: break;
    }
}

static void handle_console_input(void) {
    static bool menu_open;
    static uint32_t menu_opened_ms;
    int c = console_read_char();

    if (c < 0) {
        if (menu_open && now_ms() - menu_opened_ms > MENU_TIMEOUT_MS) {
            menu_open = false;
        }
        return;
    }

    if (menu_open) {
        menu_open = false;
        menu_select(c);
    } else if (c == 0x1B) {
        menu_open = true;
        menu_opened_ms = now_ms();
        printf("\n[s] counters  [b] banner  [c] test to host  [d] both ways  "
               "[a] abort  [w] warm reboot\n");
    }
}

/* ------------------------------------------------------------------------- */
/* Start-up                                                                  */
/* ------------------------------------------------------------------------- */

#if defined(DEVICE_IP_A)

#define FIXED_ADDRESS           IPV4_ADDRESS(DEVICE_IP_A, DEVICE_IP_B, DEVICE_IP_C, DEVICE_IP_D)
#define FIXED_NETMASK           IPV4_ADDRESS(255, 255, 255, 0)

#if defined(DEVICE_GATEWAY_A)
#define FIXED_GATEWAY           IPV4_ADDRESS(DEVICE_GATEWAY_A, DEVICE_GATEWAY_B, DEVICE_GATEWAY_C, DEVICE_GATEWAY_D)
#else
#define FIXED_GATEWAY           0
#endif

static bool addressing_start(void) {
    (void) on_address_changed;
    return true;
}

#else

#define FIXED_ADDRESS           0
#define FIXED_NETMASK           0
#define FIXED_GATEWAY           0

/* Named after the board's unique id, so that two boards are told apart in
 * the host's lease table */
static bool addressing_start(void) {
    static char hostname[sizeof("pico-ncm-") + 2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES];
    static ipv4_dhcp_config_t dhcp_config = {
        .hostname = hostname,
        .changed = on_address_changed,
    };
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));
    snprintf(hostname, sizeof(hostname), "pico-ncm-%s", board_id);

    return ipv4_dhcp_start(&dhcp_config);
}

#endif

static void network_init(void) {
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const ipv4_config_t ip_config = {
        .address = FIXED_ADDRESS,
        .netmask = FIXED_NETMASK,
        .gateway = FIXED_GATEWAY,
        .claim_frame = claim_frame,
        .link_changed = on_link_changed,
    };
    static const iperf_config_t iperf_config = {
        .port = IPERF_PORT,
        .now_ms = now_ms,
        .test_changed = on_test_changed,
    };

    /* After the console, which must take the first interface numbers */
    usb_ncm_init(&net, &ncm_config);

    if (!ipv4_usb_ncm_init(&net, &ip_config)) {
        panic("no async context for the IP stack");
    }

    if (!ipv4_tcp_init() || !iperf_start(&iperf_config)) {
        panic("iperf listener on port %u failed", (unsigned) IPERF_PORT);
    }

    if (!addressing_start()) {
        panic("DHCP client failed to start");
    }
}

static void on_device_configured(bool configured) {
    if (configured) {
        banner_pending = true;
    }
}

static void usb_start(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID; see the note below */
        .product_id = 0x0006,
        .device_version = DEVICE_VERSION,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet (iPerf)",
        .max_power_ma = 250,
    };
    static const usb_device_callbacks_t device_callbacks = {
        .configured = on_device_configured,
    };

    usb_device_set_callbacks(&device_callbacks);

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
#endif
}

/* ------------------------------------------------------------------------- */
/* Main loop                                                                 */
/* ------------------------------------------------------------------------- */

static void console_service(uint32_t now, uint32_t *next_status_ms) {
    if (banner_pending) {
        banner_pending = false;
        print_banner();
    }

    if (!link_reported) {
        report_link_change();
    }

    if (!lease_reported) {
        report_lease();
    }

    handle_console_input();

    if ((int32_t) (now - *next_status_ms) >= 0) {
        *next_status_ms = now + STATUS_INTERVAL_MS;
        print_status();
    }
}

int main(void) {
    uint32_t next_status_ms = 0;
    uint32_t next_result_ms = 0;

    led_init();
    temperature_init();
    console_init();
    network_init();
    usb_start();

    /* The network runs in the async context; this loop only watches */
    while (true) {
        uint32_t now = now_ms();

        led_update(now);

        if ((int32_t) (now - next_result_ms) >= 0) {
            next_result_ms = now + RESULT_POLL_MS;
            poll_results();
        }

        if (console_ready()) {
            console_service(now, &next_status_ms);
        }

        sleep_ms(1);
    }
}

/*
 * The vendor and product id above, 1209:0006, is one of pid.codes' test
 * PIDs (https://pid.codes/1209/0001/). Anyone may use it for testing, but it
 * is not unique: do not use it on a device that is redistributed, sold or
 * manufactured. Get a PID of your own for that. Each example has its own
 * test PID, so that a host which has seen one does not apply its cached
 * answers to another; docs/HOST_WINDOWS.md lists them.
 * docs/HOST_WINDOWS.md also has the recovery for a host that has cached a
 * failure.
 */
