/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ncm_http: ncm_ntp plus a web server. Takes a DHCP lease from the host, sets
 * the always-on timer from NTP, and serves one self-refreshing page of what
 * the board knows about itself: http://rp2350.local/ (or rp2040.local), or
 * the address on the console.
 *
 * HOST. Set up sharing or bridging first (docs/HOST_SETUP.md). Under ICS or
 * NAT only the host can reach the page; docs/HOST_SERVER_ACCESS.md covers
 * reaching it from elsewhere.
 *
 * IP STACK. lib_pico_ipv4: DHCP, mDNS, DNS, SNTP and TCP. Every page is
 * readings taken at request time. The HTTP logic is in http_server.c, free
 * of the IP stack and the SDK, so the host tests can drive it; http_tcp.c
 * carries it over ipv4_tcp. Split requests, pages larger than the send
 * buffer, vanishing clients and concurrent connections are handled there.
 *
 * CONTEXTS. The stack runs in an async context (a low-priority interrupt on
 * the core that calls ipv4_init(), core 0 here). Every stack callback in
 * this file, the page builder included, runs there. The main loop is thread
 * code: it takes the context's lock to call into the stack or to read what
 * the callbacks write, other than single words. The always-on timer is only
 * touched in the context or under its lock (see clock_read()), and an NTP
 * answer is recorded by its callback and applied by the main loop. Only the
 * USB interrupt can move to core 1 (USB_IRQ_CORE=1).
 *
 * CONSOLE. A USB serial port by default, telnet / raw TCP on port 23
 * (HTTP_CONSOLE=telnet or tcp), or SSH on port 22 (HTTP_CONSOLE=ssh, with
 * SSH_USER and SSH_PASSWORD). With any but the default the device has no
 * serial port.
 *
 * BUILD OPTIONS
 *
 *   -DNTP_SERVER=time.cloudflare.com        NTP server name
 *   -DHTTP_PORT=8080                        listening port
 *   -DHTTP_REFRESH_SECONDS=5                page auto-refresh, 0 = off
 *   -DHTTP_MAX_CONNECTIONS=3                connection slots
 *   -DHTTP_BODY_MAX=3584                    page buffer per slot
 *   -DHTTP_WRITE_CHUNK_MAX=1460             cap on one send, http_tcp.c
 *   -DHTTP_TEMPERATURE=0                    leave out the chip sensor
 *   -DHTTP_MDNS_NAME=rp2350                 mDNS name; empty for none
 *   -DHTTP_CONSOLE=usb|telnet|tcp|ssh       console
 *   -DSSH_USER=pico -DSSH_PASSWORD=...      ssh login
 *   -DUSB_CONNECT_DELAY_MS=0                delay before connecting
 *   -DDEVICE_VERSION=0x0101                 new identity for Windows' cache
 *   -DUSB_IRQ_CORE=1                        USB interrupt on core 1
 *
 * DEVICE_VERSION: Windows caches the Microsoft OS descriptor answer per
 * vendor ID, product ID and device version. A cached failure leaves the
 * adapter at Code 28; a new version is a new device
 * (docs/HOST_WINDOWS.md, "Recovering the machine").
 */

#include <stdio.h>
#include <stdlib.h>         /* setenv(), for the time zone note below */
#include <string.h>
#include <time.h>

#include "pico/stdlib.h"

/* 1: the console is a TCP connection to the device (HTTP_CONSOLE=telnet in
 * CMake), and the device is a plain network adapter with no serial port */
#ifndef HTTP_CONSOLE_TELNET
#define HTTP_CONSOLE_TELNET     0
#endif

/* 1: that connection is raw TCP, for nc, with no telnet negotiation
 * (HTTP_CONSOLE=tcp) */
#ifndef HTTP_CONSOLE_RAW
#define HTTP_CONSOLE_RAW        0
#endif

/* 1: the console is an SSH session (HTTP_CONSOLE=ssh in CMake) */
#ifndef HTTP_CONSOLE_SSH
#define HTTP_CONSOLE_SSH        0
#endif
#include "pico/unique_id.h"
#include "pico/version.h"
#include "pico/aon_timer.h"
#include "pico/async_context.h"
#include "hardware/watchdog.h"
#include "pico/util/datetime.h"

#if HAS_POWMAN_TIMER
#include "hardware/powman.h"
#endif

/* The die temperature on the page and console; 0 leaves out the ADC */
#ifndef HTTP_TEMPERATURE
#define HTTP_TEMPERATURE        1
#endif

#if HTTP_TEMPERATURE
#include "hardware/adc.h"
#endif

#include "usb_device.h"
#include "usb_ncm.h"
#if HTTP_CONSOLE_TELNET
#include "usb_ncm_telnet.h"
#elif HTTP_CONSOLE_SSH
#include "usb_ncm_sshd.h"
#else
#include "usb_cdc.h"
#endif
#include "usb_ms_os.h"

#include "ipv4.h"
#include "ipv4_usb_ncm.h"
#include "ipv4_tcp.h"
#include "ipv4_dhcp.h"
#include "ipv4_dns.h"
#include "ipv4_sntp.h"

#if HTTP_MDNS
#include "ipv4_mdns.h"
#endif

#include "http_server.h"
#include "http_tcp.h"

#include "build_version.h"  /* BUILD_GIT_HASH, generated at build time */

#if USB_IRQ_CORE == 1
#include "usb_multicore.h"
#endif

#if PICO_RP2350
#define CHIP_NAME       "RP2350"
#define AON_TIMER_NAME  "POWMAN"
#else
#define CHIP_NAME       "RP2040"
#define AON_TIMER_NAME  "RTC"
#endif

/* How often the status is examined, and how often it is printed when
 * nothing about it has changed. Two different things: the line is composed
 * every STATUS_INTERVAL_MS and printed only when it differs from the last
 * one, with a heartbeat every STATUS_HEARTBEAT_MS so that a board sitting
 * happily still says so. */
#define STATUS_INTERVAL_MS      5000
#define STATUS_HEARTBEAT_MS     60000
#define MENU_TIMEOUT_MS         10000

#ifndef HTTP_PORT
#define HTTP_PORT               80
#endif

/* The page refreshes itself, because a clock that does not tick is a
 * strange thing to look at and because the counters are the reason anyone
 * is looking. Five seconds matches the console's status interval.
 *
 * A meta refresh rather than JavaScript: there is no route to a CDN from
 * this device's point of view - with ICS the host can reach the board and
 * the board can reach the internet, but the page is loaded from the board
 * and anything it referenced would have to come from the board too - and a
 * page that depends on a script it cannot fetch looks broken in a way that
 * invites debugging the network. Zero turns it off. */
#ifndef HTTP_REFRESH_SECONDS
#define HTTP_REFRESH_SECONDS    5
#endif

/* NTP: the server's name, resolved through the lease's DNS server; how
 * often to ask once answered, and how soon to ask again after a failure */
#ifndef SNTP_SERVER_ADDRESS
#define SNTP_SERVER_ADDRESS     "pool.ntp.org"
#endif

#define NTP_REFRESH_MS          (60u * 60u * 1000u)
#define NTP_RETRY_MS            (60u * 1000u)

/* This example's CMakeLists.txt always passes DEVICE_VERSION in, with the
 * same default, so changing the value below alone has no effect on a CMake
 * build - set it there or on the command line instead. The fallback is here
 * only for building this file outside that CMakeLists. Getting this wrong
 * is not hypothetical: bumping the value here and not the one in CMake
 * produced a build that still reported 0x0100, which only the host's
 * registry revealed. */
#ifndef DEVICE_VERSION
#define DEVICE_VERSION          0x0100
#endif

/* The suffix on the .uf2 this was built as, passed in by CMake. Printed in
 * the banner and on the page so that both say which file is actually on
 * the board, which the git hash alone does not: several .uf2 files can
 * share a commit and only their names tell them apart. */
#ifndef BUILD_UF2_VERSION
#define BUILD_UF2_VERSION       "(no version set)"
#endif

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static usb_ncm_t net;

/* ------------------------------------------------------------------------- */
/* Console: a USB serial port, or a TCP connection                           */
/* ------------------------------------------------------------------------- */

#if HTTP_CONSOLE_TELNET

static bool console_listener_open;
static uint32_t console_sessions_seen;

/* Nothing to register on USB: the console rides on the network interface */
static void console_register(void) {
}

/* After ipv4_tcp_init(), which the listener needs */
static void console_start(void) {
    static const usb_ncm_telnet_config_t telnet_config = {
        .raw = HTTP_CONSOLE_RAW,
    };

    console_listener_open = usb_ncm_telnet_init(&telnet_config);
    usb_ncm_telnet_stdio_init();
}

/* Telnet runs entirely in the stack's context */
static void console_poll(void) {
}

static bool console_ready(void) {
    return usb_ncm_telnet_connected();
}

static int console_read_char(void) {
    return usb_ncm_telnet_read_char();
}

/* True once for each client that connects, so every session opens with
 * the banner rather than only the first */
static bool console_new_session(void) {
    uint32_t sessions = usb_ncm_telnet_get_stats()->connections;

    if (sessions == console_sessions_seen) {
        return false;
    }

    console_sessions_seen = sessions;
    return true;
}

static void console_describe(void) {
    printf("console       %s on port %u%s\n", HTTP_CONSOLE_RAW ? "raw TCP" : "telnet",
           (unsigned) PICO_USB_NCM_TELNET_PORT,
           console_listener_open ? "" : " - listener did NOT open");
}

static void console_print_counters(void) {
    const usb_ncm_telnet_stats_t *stats = usb_ncm_telnet_get_stats();

    printf("telnet sessions       %lu (%lu replaced by a newer one)\n",
           (unsigned long) stats->connections, (unsigned long) stats->replaced);
    printf("telnet bytes          %lu out, %lu in\n",
           (unsigned long) stats->bytes_sent, (unsigned long) stats->bytes_received);
    printf("telnet output lost    %lu while connected %s, %lu from history\n",
           (unsigned long) stats->tx_dropped,
           stats->tx_dropped == 0 ? "ok" : "raise PICO_USB_NCM_TELNET_TX_BUFFER_SIZE",
           (unsigned long) stats->tx_overwritten);
    printf("telnet write retries  %lu\n", (unsigned long) stats->write_errors);
}

#elif HTTP_CONSOLE_SSH

static bool console_listener_open;
static uint32_t console_sessions_seen;

/* Nothing to register on USB: the console rides on the network interface */
static void console_register(void) {
}

/* After ipv4_tcp_init(), and before usb_device_init(): the first start
 * creates the host key and writes it to flash */
static void console_start(void) {
    static const uint8_t password_sha256[32] = { HTTP_SSH_PASSWORD_SHA256 };
    static const usb_ncm_sshd_config_t sshd_config = {
        .user = HTTP_SSH_USER,
        .password_sha256 = password_sha256,
    };

    console_listener_open = usb_ncm_sshd_init(&sshd_config);
    usb_ncm_sshd_stdio_init();
}

static void console_poll(void) {
    usb_ncm_sshd_poll();
}

static bool console_ready(void) {
    return usb_ncm_sshd_connected();
}

static int console_read_char(void) {
    return usb_ncm_sshd_read_char();
}

/* True once for each login, so every session opens with the banner */
static bool console_new_session(void) {
    uint32_t sessions = usb_ncm_sshd_get_stats()->sessions;

    if (sessions == console_sessions_seen) {
        return false;
    }

    console_sessions_seen = sessions;
    return true;
}

static void console_describe(void) {
    char fingerprint[USB_NCM_SSHD_FINGERPRINT_SIZE];

    usb_ncm_sshd_host_key_fingerprint(fingerprint);
    printf("console       ssh %s@ on port %u%s\n", HTTP_SSH_USER, (unsigned) PICO_USB_NCM_SSHD_PORT,
           console_listener_open ? "" : " - host key or listener FAILED");
    printf("host key      ECDSA %s\n", fingerprint);
}

static void console_print_counters(void) {
    const usb_ncm_sshd_stats_t *stats = usb_ncm_sshd_get_stats();

    printf("ssh connections       %lu (%lu refused while busy)\n",
           (unsigned long) stats->connections, (unsigned long) stats->refused);
    printf("ssh logins            %lu, %lu wrong passwords, %lu protocol errors\n",
           (unsigned long) stats->sessions, (unsigned long) stats->auth_failures,
           (unsigned long) stats->protocol_errors);
    printf("ssh key exchange      %lu ms\n", (unsigned long) stats->handshake_ms);
    printf("ssh bytes             %lu out, %lu in\n",
           (unsigned long) stats->bytes_sent, (unsigned long) stats->bytes_received);
    printf("ssh output lost       %lu while connected, %lu from history\n",
           (unsigned long) stats->tx_dropped, (unsigned long) stats->tx_overwritten);
}

#else

static usb_cdc_t console;

static void console_register(void) {
    static const usb_cdc_config_t cdc_config = {
        .name = "ncm_http console",
    };

    usb_cdc_init(&console, &cdc_config);
    usb_cdc_stdio_init(&console);
}

static void console_start(void) {
}

static void console_poll(void) {
}

static bool console_ready(void) {
    return usb_cdc_connected(&console);
}

static int console_read_char(void) {
    return usb_cdc_read_char(&console);
}

static bool console_new_session(void) {
    return false;
}

static void console_describe(void) {
    printf("console       USB serial port\n");
}

static void console_print_counters(void) {
}

#endif


/* What the device has achieved so far, which is what the LED shows and what
 * the status line says. It only ever moves forwards, except back to
 * STAGE_NO_LINK when the host takes the interface down. */
typedef enum {
    STAGE_NO_LINK = 0,      /* the host has not enabled the interface */
    STAGE_WAITING_LEASE,    /* asking for an address, or checking the one offered */
    STAGE_SERVING,          /* addressed, and the listener is open */
} stage_t;

/* Written by the stack's callbacks, read by the main loop: single words.
 * An event is reported when its count differs from the count last
 * reported, so one arriving while the last is printed is not lost. */
static volatile stage_t stage;
static volatile bool banner_pending;
static volatile bool link_up;
static volatile uint32_t link_events;
static volatile uint32_t lease_events;      /* address gained or lost */
static volatile bool first_request_answered;
static uint32_t link_events_reported;
static uint32_t lease_events_reported;
static bool first_request_reported;
static bool listener_open;

/* Set by the main loop when it has applied an NTP answer, and cleared when
 * the console has said so. The others are written by the main loop with
 * the context's lock held, so the page builder sees them consistent. */
static bool ntp_update_pending;
static int64_t ntp_adjustment_ms;       /* how far the clock moved */
static bool ntp_first_update;
static time_t ntp_last_update_at;       /* wall clock of it, 0 = none yet */

static struct {
    uint32_t frames;
    uint32_t time_updates;
    uint32_t last_frame_ms;         /* 0 = nothing received yet */
    uint32_t last_update_ms;        /* 0 = the clock has not been set here */
    uint32_t link_up_ms;            /* when the host last brought it up */
    uint32_t longest_gap_ms;        /* longest silence that ended in a frame */
} counters;

/* ------------------------------------------------------------------------- */
/* LED                                                                       */
/* ------------------------------------------------------------------------- */

/* The LED reports the stage rather than traffic, because the interesting
 * question on this example is how far it has got and the answer takes the
 * best part of a minute. On a board with an RGB LED the stage is a colour.
 * On a board with one LED it is dark, blinking or solid.
 *
 * The RGB pins are taken from the board header where it names them. For a
 * board it does not recognise, pass them at configure time:
 *
 *   cmake -DLED_RGB_R_PIN=18 -DLED_RGB_G_PIN=19 -DLED_RGB_B_PIN=20 ...
 *
 * Both Pimoroni Tiny boards wire the RGB LED to 3V3 and sink each channel
 * through its pin, so a low level lights it; LED_RGB_ACTIVE_LOW defaults to
 * that and can be overridden the same way. */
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

/* A single LED may be wired either way round. The SDK board headers flag it
 * with PICO_DEFAULT_LED_PIN_INVERTED, but not all of them do: the Tiny 2040
 * header sets it and the Tiny 2350 header does not, although both LEDs are
 * active low. Pass -DPICO_DEFAULT_LED_PIN_INVERTED=1 for a board whose
 * header leaves it out. */
#if defined(PICO_DEFAULT_LED_PIN) && !defined(PICO_DEFAULT_LED_PIN_INVERTED)
#define PICO_DEFAULT_LED_PIN_INVERTED 0
#endif

#define LED_BLINK_MS            250

/* Defined with the clock, below; the LED needs it because steady or
 * blinking is what reports it. */
static bool clock_is_running(void);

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

/* Driven off explicitly: gpio_set_dir() leaves the output register at 0,
 * which on an active-low board is lit, and an LED on at boot reads as a
 * sign of life or of a link when it is neither */
static void led_init(void) {
    led_init_channel(LED_RGB_R_PIN);
    led_init_channel(LED_RGB_G_PIN);
    led_init_channel(LED_RGB_B_PIN);
    led_show(0);
}

/* Two independent things, on one LED: the colour is how far the network has
 * got, and steady against blinking is whether the clock is known. Those
 * really are independent, which a warm reboot demonstrates - the always-on
 * timer comes through it holding a good time while the network starts again
 * from nothing. */
static uint8_t led_stage_colour(stage_t s) {
    switch (s) {
        case STAGE_NO_LINK:        return LED_RED;
        case STAGE_WAITING_LEASE:  return LED_BLUE;
        case STAGE_SERVING:        return LED_GREEN;
        default:                   return 0;
    }
}

static void led_update(uint32_t now_ms) {
    bool on = clock_is_running() || ((now_ms / LED_BLINK_MS) & 1) == 0;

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

/* Dark with no link, blinking while it works, solid once the clock is set */
static void led_update(uint32_t now_ms) {
    if (clock_is_running()) {
        led_write(true);                /* the clock is known: steady */
    } else if (stage == STAGE_NO_LINK) {
        led_write(false);               /* nothing doing: dark */
    } else {
        led_write(((now_ms / LED_BLINK_MS) & 1) == 0);
    }
}

#endif /* LED_IS_RGB */

/* ------------------------------------------------------------------------- */
/* The clock                                                                 */
/* ------------------------------------------------------------------------- */

/* The always-on timer is the RTC on RP2040 and the POWMAN timer on RP2350,
 * and pico_aon_timer is the same API over both. It keeps running through a
 * software reset and through dormant mode, which is what makes it the right
 * place to put a time fetched over the network: the board does not have to
 * ask again after every restart.
 *
 * Two contexts use it: the page builder reads it in the stack's async
 * context, and the main loop reads it for the console and sets it from an
 * NTP answer. Both run on core 0, so the hazard is one preempting the other
 * part way through a multi-register access. The stack's context lock rules
 * that out: the main loop takes it around every access, and while it holds
 * it the async context does not run. The lock is recursive, so the same
 * helpers work inside the context. A mutex would not do here: the context
 * is an interrupt and must not block. */
static void clock_lock(void) {
    async_context_acquire_lock_blocking(ipv4_context());
}

static void clock_unlock(void) {
    async_context_release_lock(ipv4_context());
}

/* Asked of the hardware every time, and never cached in a variable.
 *
 * This looks like a candidate for a static bool set once at start-up, and
 * that is exactly the bug it replaces.
 * The whole point of the always-on timer is that it survives a reset that
 * clears RAM, so a RAM flag saying whether it is running is guaranteed to
 * be wrong in the one case that matters: press the reset button and the
 * timer keeps counting while the flag comes back false, and the board
 * reports "clock not set yet" while holding the correct time.
 *
 * Whether it does survive is the chip's business and not this program's.
 * On RP2350 the POWMAN timer is in the always-on power domain and a
 * processor reset does not touch it. On RP2040 the always-on timer is the
 * RTC, which is not in such a domain, so expect the time to be gone. Both
 * answers come out of this one call, which is the other reason not to
 * second-guess it in software. */
static bool clock_is_running(void) {
    return aon_timer_is_running();
}

/* Starting the clock, which is not aon_timer_start() on RP2350 and wants
 * saying why.
 *
 * aon_timer_start() selects the crystal oscillator as the POWMAN timer's
 * tick source, which is a reasonable default for accuracy and the wrong
 * one for a clock meant to outlive anything. XOSC is not in the always-on
 * power domain: it stops whenever the switched core does, so the timer
 * stops with it. The low-power oscillator is in that domain - nominally
 * 32.768 kHz, less accurate, and still counting when everything else has
 * gone - and is what the always-on timer is for. */
static bool clock_start(const struct timespec *ts) {
#if HAS_POWMAN_TIMER
    powman_timer_set_1khz_tick_source_lposc();
    powman_timer_set_ms(timespec_to_ms(ts));
    powman_timer_start();
    return true;
#else
    return aon_timer_start(ts);
#endif
}

static void clock_print(void);

/* What the always-on timer holds, asked unconditionally and printed
 * whatever it says.
 *
 * Read directly rather than through aon_timer_get_time(), which reports
 * failure when the timer is not running and so cannot distinguish "never
 * set" from "set, and here is what it says". That distinction is the whole
 * question after a reset, and a counter that is holding a plausible time
 * while stopped is itself the useful finding. */
static void clock_report(void) {
#if HAS_POWMAN_TIMER
    struct timespec ts;
    struct tm tm;
    char when[40];
    uint64_t ms;

    clock_lock();
    ms = powman_timer_get_ms();
    clock_unlock();

    printf("aon timer             %s, raw %llu ms\n",
           clock_is_running() ? "running" : "stopped",
           (unsigned long long) ms);

    ts.tv_sec = (time_t) (ms / 1000);
    ts.tv_nsec = (long) (ms % 1000) * 1000000;

    if (pico_localtime_r(&ts.tv_sec, &tm) != NULL &&
        strftime(when, sizeof(when), "%Z %a %d %b %Y %H:%M:%S", &tm) > 0) {
        printf("  reads as            %s%s\n", when,
               ms < 1000000000ULL ? "  (not a real date - never set)" : "");
    }
#else
    /* RP2040: the RTC counts calendar fields rather than milliseconds, and
     * reading it while stopped returns nothing useful. */
    struct timespec ts;

    printf("aon timer (rtc)       %s\n", clock_is_running() ? "running" : "stopped");

    if (clock_is_running() && aon_timer_get_time(&ts)) {
        printf("  reads as            ");
        clock_print();
    }
#endif
}

/* Milliseconds between two times, for reporting how far a correction
 * moved the clock */
static int64_t ms_between(const struct timespec *from, const struct timespec *to) {
    return ((int64_t) to->tv_sec - (int64_t) from->tv_sec) * 1000
         + ((int64_t) to->tv_nsec - (int64_t) from->tv_nsec) / 1000000;
}

/* Start the clock, or correct it, and keep the figures the page and the
 * console report. Main loop, with the context's lock held. */
static void clock_apply(const struct timespec *ts) {
    struct timespec before;

    ntp_first_update = !clock_is_running();

    if (ntp_first_update) {
        if (!clock_start(ts)) {
            return;
        }
        ntp_adjustment_ms = 0;
    } else {
        /* Read before writing: on an hourly refresh the difference is the
         * board's drift over the hour, the only direct measurement of the
         * oscillator this program offers */
        aon_timer_get_time(&before);
        aon_timer_set_time(ts);
        ntp_adjustment_ms = ms_between(&before, ts);
    }

    ntp_update_pending = true;
    ntp_last_update_at = ts->tv_sec;
    counters.time_updates++;
    counters.last_update_ms = to_ms_since_boot(get_absolute_time());
}

/* An NTP answer, brought up to the present. Main loop. */
static void clock_set_from_ntp(uint32_t sec, uint32_t us) {
    struct timespec ts = {
        .tv_sec = (time_t) sec,
        .tv_nsec = (long) us * 1000,
    };

    clock_lock();
    clock_apply(&ts);
    clock_unlock();
}

/* From the main loop or the async context */
static bool clock_read(struct timespec *ts) {
    bool read = false;

    clock_lock();

    if (clock_is_running()) {
        read = aon_timer_get_time(ts);
    }

    clock_unlock();

    return read;
}

/* A timestamp that is always printable.
 *
 * The always-on timer when it is running, and time since boot when it is
 * not - which formats as 1 January 1970 plus however long this board has
 * been awake. That is not a real date and is not meant to look like one;
 * it is a clock that counts up, which is what is wanted beside a stage
 * that may sit still for half a minute. A line with no time on it at all
 * cannot be told from a line that was printed twice.
 *
 * Writes to 'out' and returns it, so it can be used inline in a printf. */
static const char *timestamp(char *out, size_t size) {
    struct timespec ts;
    struct tm tm;

    if (!clock_read(&ts)) {
        uint32_t since_boot_ms = to_ms_since_boot(get_absolute_time());

        ts.tv_sec = (time_t) (since_boot_ms / 1000);
        ts.tv_nsec = (long) (since_boot_ms % 1000) * 1000000;
    }

    if (pico_localtime_r(&ts.tv_sec, &tm) == NULL ||
        strftime(out, size, "%Z %a %d %b %Y %H:%M:%S", &tm) == 0) {
        snprintf(out, size, "(unformattable)");
    }

    return out;
}

static void clock_print(void) {
    struct timespec ts;
    struct tm tm;
    char when[40];

    if (!clock_read(&ts)) {
        printf("clock not set yet\n");
        return;
    }

    /* The fields come out in local time if a time zone has been set, and in
     * UTC otherwise. Setting one is a single call and is left commented out
     * in main() rather than done here, because a board shipped with
     * somebody else's time zone compiled in is a trap. */
    pico_localtime_r(&ts.tv_sec, &tm);

    if (strftime(when, sizeof(when), "%Z %a %d %b %Y %H:%M:%S", &tm) > 0) {
        printf("%s\n", when);
    } else {
        printf("(the time would not format)\n");
    }
}

/* Seconds since a stamp taken from to_ms_since_boot(), or -1 if the thing
 * has not happened. Signed so that "never" is a value rather than a second
 * flag every caller has to carry. */
static int32_t seconds_since(uint32_t stamp_ms) {
    if (stamp_ms == 0) {
        return -1;
    }

    return (int32_t) ((to_ms_since_boot(get_absolute_time()) - stamp_ms) / 1000);
}

/* ------------------------------------------------------------------------- */
/* The chip temperature                                                      */
/* ------------------------------------------------------------------------- */

#if HTTP_TEMPERATURE

/*
 * Tenths of a degree, as an integer, and both halves of that are
 * deliberate.
 *
 * Integer because printing a float pulls the compiler's floating point
 * formatting into the image, which is a few kilobytes of flash for one
 * reading on a page that is otherwise all integers and strings. The
 * datasheet conversion is
 *
 *   T = 27 - (V - 0.706) / 0.001721
 *
 * which in millivolts and tenths of a degree is the expression below, with
 * the division done last so the rounding happens once.
 *
 * And a caveat, because the number looks more authoritative than it is:
 * this sensor is uncalibrated, the datasheets quote several degrees of
 * part-to-part variation, and it reads the die rather than the room - a
 * board that has been running will read some degrees above ambient. It is
 * on the page because it is nearly free and because a board that is
 * getting hot is worth seeing, not as a thermometer.
 *
 * Only the main loop touches the ADC: it samples once a second, and the
 * page builder, in the stack's context, reads the last sample, a single
 * word. Reading the ADC from both would let one interrupt the other between
 * selecting the input and taking the result.
 */
#define TEMPERATURE_SAMPLE_MS   1000

static volatile int temperature_sample;

static int temperature_read_adc(void) {
    uint16_t raw;
    int32_t mv;

    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);
    raw = adc_read();

    /* 12-bit reading against a nominal 3.3 V reference */
    mv = ((int32_t) raw * 3300) / 4096;

    return (int) (270 - ((mv - 706) * 10000) / 17210);
}

static int temperature_tenths(void) {
    return temperature_sample;
}

/* "-0.5", not "0.5": the sign is lost when the whole degrees are zero */
#define TENTHS_TEXT_SIZE        16

static const char *format_tenths(char *text, size_t size, int tenths) {
    unsigned magnitude = tenths < 0 ? 0u - (unsigned) tenths : (unsigned) tenths;

    snprintf(text, size, "%s%u.%u", tenths < 0 ? "-" : "", magnitude / 10, magnitude % 10);
    return text;
}

/* Main loop */
static void temperature_update(uint32_t now_ms) {
    static uint32_t last_sample_ms;

    if (now_ms - last_sample_ms >= TEMPERATURE_SAMPLE_MS) {
        last_sample_ms = now_ms;
        temperature_sample = temperature_read_adc();
    }
}

static void temperature_init(void) {
    adc_init();
    adc_set_temp_sensor_enabled(true);
    temperature_sample = temperature_read_adc();
}

#else

static void temperature_init(void) {
}

static void temperature_update(uint32_t now_ms) {
    (void) now_ms;
}

#endif /* HTTP_TEMPERATURE */

/* ------------------------------------------------------------------------- */
/* The network                                                               */
/* ------------------------------------------------------------------------- */

/* NTP, in the async context: the lease's DNS server is asked for
 * SNTP_SERVER_ADDRESS, and that server for the time. The answer is recorded
 * for the main loop, which sets the clock. lib_pico_ipv4 keeps no SNTP
 * schedule of its own, so this one asks on getting an address, hourly
 * after an answer, and a minute after a failure. A new lease asks at once:
 * it is a new network, and the DNS server may have changed. */
typedef enum {
    NTP_IDLE = 0,           /* no address yet */
    NTP_RESOLVING,
    NTP_ASKING,
    NTP_ANSWERED,
    NTP_FAILED,
} ntp_state_t;

static struct {
    volatile ntp_state_t state;
    const char *volatile failure;   /* why the last attempt failed */
    volatile ipv4_address_t server; /* SNTP_SERVER_ADDRESS, as last resolved */
    volatile uint32_t requests;

    /* The answer, for the main loop: taken under the context's lock */
    volatile bool answer_pending;
    uint32_t answer_unix_seconds;
    uint16_t answer_milliseconds;
    uint64_t answer_at_us;          /* time_us_64() when it was recorded */
} ntp;

static void ntp_timer_fired(async_context_t *context, async_at_time_worker_t *worker);

static async_at_time_worker_t ntp_timer = { .do_work = ntp_timer_fired };

static void ntp_schedule(uint32_t ms) {
    async_context_remove_at_time_worker(ipv4_context(), &ntp_timer);
    async_context_add_at_time_worker_in_ms(ipv4_context(), &ntp_timer, ms);
}

static void ntp_failed(const char *why) {
    ntp.state = NTP_FAILED;
    ntp.failure = why;
    ntp_schedule(NTP_RETRY_MS);
}

static void ntp_record_answer(const ipv4_sntp_time_t *time) {
    ntp.answer_unix_seconds = time->unix_seconds;
    ntp.answer_milliseconds = time->milliseconds;
    ntp.answer_at_us = time_us_64();
    ntp.answer_pending = true;
}

static void on_ntp_time(ipv4_sntp_result_t result, const ipv4_sntp_time_t *time, void *context) {
    (void) context;

    switch (result) {
        case IPV4_SNTP_OK:
            ntp_record_answer(time);
            ntp.state = NTP_ANSWERED;
            ntp.failure = NULL;
            ntp_schedule(NTP_REFRESH_MS);
            break;
        case IPV4_SNTP_UNSYNCHRONISED: ntp_failed("the server does not know the time"); break;
        case IPV4_SNTP_RATE_LIMITED:   ntp_failed("the server asked to be asked less often"); break;
        case IPV4_SNTP_TIMED_OUT:      ntp_failed("no answer from the server"); break;
        case IPV4_SNTP_REFUSED:
            /* Kiss of death: this server is not to be asked again */
            ntp.state = NTP_FAILED;
            ntp.failure = "the server refused this client (kiss code DENY or RSTR)";
            break;
    }
}

static void on_ntp_resolved(ipv4_dns_result_t result, ipv4_address_t address, void *context) {
    (void) context;

    if (result != IPV4_DNS_FOUND) {
        ntp_failed(result == IPV4_DNS_NO_SUCH_NAME ? "the name does not resolve" : "DNS did not answer");
        return;
    }

    ntp.server = address;
    ntp.state = NTP_ASKING;
    ntp.requests++;

    if (!ipv4_sntp_request(address, on_ntp_time, NULL)) {
        ntp_failed("SNTP request not sent");
    }
}

static void ntp_timer_fired(async_context_t *context, async_at_time_worker_t *worker) {
    ipv4_address_t dns_server;

    (void) context;
    (void) worker;

    if (!ipv4_dhcp_bound()) {
        ntp.state = NTP_IDLE;
        return;                     /* a new lease starts it again */
    }

    dns_server = ipv4_dhcp_lease()->dns_server;

    if (dns_server == IPV4_ADDRESS_NONE) {
        ntp_failed("the lease names no DNS server");
        return;
    }

    ipv4_dns_set_server(dns_server);
    ntp.state = NTP_RESOLVING;

    if (!ipv4_dns_resolve(SNTP_SERVER_ADDRESS, on_ntp_resolved, NULL)) {
        ntp_failed("DNS query not sent");
    }
}

/* The recorded answer, brought up to the present: the time the main loop
 * took to get to it - an SSH key exchange can hold it for a second or
 * more - is added on. Main loop. */
static bool ntp_take_answer(uint32_t *sec, uint32_t *us) {
    uint64_t at_us;
    uint64_t total_us;

    if (!ntp.answer_pending) {
        return false;
    }

    async_context_acquire_lock_blocking(ipv4_context());
    total_us = (uint64_t) ntp.answer_unix_seconds * 1000000u + (uint64_t) ntp.answer_milliseconds * 1000u;
    at_us = ntp.answer_at_us;
    ntp.answer_pending = false;
    async_context_release_lock(ipv4_context());

    total_us += time_us_64() - at_us;
    *sec = (uint32_t) (total_us / 1000000u);
    *us = (uint32_t) (total_us % 1000000u);
    return true;
}

static void ntp_apply_answer(void) {
    uint32_t sec;
    uint32_t us;

    if (ntp_take_answer(&sec, &us)) {
        clock_set_from_ntp(sec, us);
    }
}

static const char *ntp_state_name(void) {
    switch (ntp.state) {
        case NTP_IDLE:      return "waiting for an address";
        case NTP_RESOLVING: return "resolving the name";
        case NTP_ASKING:    return "asking the server";
        case NTP_ANSWERED:  return "answered";
        case NTP_FAILED:    return "failed";
        default:            return "?";
    }
}

/* ------------------------------------------------------------------------- */
/* The page                                                                  */
/* ------------------------------------------------------------------------- */

/*
 * Built into the connection's own buffer, in one pass, from values read at
 * that moment, in the stack's async context. The whole page is a snapshot:
 * nothing on it is fetched again while it is being sent, so the clock and
 * the counters all describe the same instant. Two browsers looking at once see
 * two snapshots, which is why each connection has its own buffer rather
 * than referring into a shared one - see http_server.h.
 *
 * No escaping anywhere, and that is a statement about the inputs rather
 * than an omission: every value here is a number or a string this program
 * produced, and nothing from the request reaches the page. The 404 page in
 * particular does not echo the path that was asked for, which is the one
 * place a request could have got onto a page.
 *
 * Minimal inline CSS and no external resources of any kind. Nothing is
 * fetched from a CDN, there is no favicon (the browser's request for one
 * gets a 404, which is correct and costs a few bytes), and there is no
 * JavaScript. A page that depended on any of those would look broken on a
 * device behind a NAT, and the breakage would look like a network fault.
 */

#define PAGE_STYLE \
    "body{font-family:sans-serif;margin:1em;max-width:46em;color:#111}" \
    "h1{font-size:1.2em;margin:0 0 .2em}" \
    "h2{font-size:1em;margin:1.2em 0 .3em;border-bottom:1px solid #ccc}" \
    "table{border-collapse:collapse;width:100%;font-size:.9em}" \
    "th{text-align:left;font-weight:normal;color:#555;width:13em;" \
    "padding:.15em .4em .15em 0;vertical-align:top}" \
    "td{padding:.15em 0;font-family:monospace}" \
    "p{font-size:.85em;color:#555}"

/* A dotted netmask as a prefix length. 255.255.255.0 is /24 to anyone who
 * reads these lines, and it fits beside the address instead of taking a
 * row of its own. */
static uint8_t netmask_prefix(ipv4_address_t netmask) {
    uint32_t bits = netmask;
    uint8_t length = 0;

    while (bits & 0x80000000u) {
        length++;
        bits <<= 1;
    }

    return length;
}

/* Defined with mDNS, below */
static const char *mdns_url_name_in_context(void);

/* Dotted decimal. ipv4_address_t is in host order. Returns out. */
static const char *format_address(char *out, size_t size, ipv4_address_t address) {
    snprintf(out, size, "%u.%u.%u.%u",
             (unsigned) (address >> 24), (unsigned) ((address >> 16) & 0xFFu),
             (unsigned) ((address >> 8) & 0xFFu), (unsigned) (address & 0xFFu));
    return out;
}

/* One row of the table. Here rather than written out thirty times so that
 * changing how a row looks is one edit. */
static void page_row(http_response_t *response, const char *name, const char *value) {
    http_response_appendf(response, "<tr><th>%s<td>%s", name, value);
}

static void page_row_u32(http_response_t *response, const char *name, uint32_t value) {
    http_response_appendf(response, "<tr><th>%s<td>%lu", name, (unsigned long) value);
}

/* The clock, as the page's first and most prominent fact */
static void page_clock(http_response_t *response) {
    struct timespec ts;
    struct tm tm;
    char when[48];

    if (!clock_read(&ts)) {
        page_row(response, "clock", "not set - no NTP reply yet");
        return;
    }

    if (pico_localtime_r(&ts.tv_sec, &tm) == NULL ||
        strftime(when, sizeof(when), "%Z %a %d %b %Y %H:%M:%S", &tm) == 0) {
        page_row(response, "clock", "running, but would not format");
        return;
    }

    page_row(response, "clock", when);
}

/*
 * Where the time came from, which is a separate claim from whether the
 * clock is running. A page that said
 * "set from NTP" would go on saying it after a restart in which the time
 * came out of the always-on timer and no server was reached at all.
 *
 * So: a reply on this run is reported with the time of day it arrived and
 * how long ago that was, and a clock that predates this run is named as
 * such.
 */
static void page_clock_source(http_response_t *response) {
    struct tm tm;
    char at[32];

    if (!clock_is_running()) {
        page_row(response, "clock set by", "nothing yet");
        return;
    }

    if (ntp_last_update_at == 0) {
        page_row(response, "clock set by",
                 "a run before this one - it came through a restart in the "
                 "always-on timer, and no server has been reached since");
        return;
    }

    if (pico_localtime_r(&ntp_last_update_at, &tm) == NULL ||
        strftime(at, sizeof(at), "%H:%M:%S", &tm) == 0) {
        snprintf(at, sizeof(at), "(unformattable)");
    }

    http_response_appendf(response,
                          "<tr><th>clock set by<td>NTP at %s, %lds ago",
                          at, (long) seconds_since(counters.last_update_ms));

    if (!ntp_first_update) {
        http_response_appendf(response, " (last adjustment %+lldms)",
                              (long long) ntp_adjustment_ms);
    }
}

static void page_uptime(http_response_t *response) {
    uint32_t seconds = to_ms_since_boot(get_absolute_time()) / 1000u;

    http_response_appendf(response, "<tr><th>uptime<td>%lud %02luh %02lum %02lus",
                          (unsigned long) (seconds / 86400u),
                          (unsigned long) ((seconds / 3600u) % 24u),
                          (unsigned long) ((seconds / 60u) % 60u),
                          (unsigned long) (seconds % 60u));
}

static void page_board(http_response_t *response) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    page_row(response, "board unique id", board_id);
    http_response_appendf(response, "<tr><th>MAC (host side)<td>%02X:%02X:%02X:%02X:%02X:%02X",
                          mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    page_row(response, "chip", CHIP_NAME " (" AON_TIMER_NAME " always-on timer)");
    page_row(response, "board header", PICO_BOARD);
    page_row(response, "build", BUILD_UF2_VERSION " (" BUILD_GIT_HASH "), built "
                                __DATE__ " " __TIME__);
    page_row(response, "Pico SDK", PICO_SDK_VERSION_STRING);
    http_response_appendf(response, "<tr><th>USB interrupt<td>core %u",
                          usb_device_get_irq_core());

#if HTTP_TEMPERATURE
    {
        char temperature[TENTHS_TEXT_SIZE];

        /* Printed with its caveat beside it rather than as a bare figure -
         * see temperature_tenths() */
        http_response_appendf(response,
                              "<tr><th>chip die temperature<td>%s &deg;C "
                              "(uncalibrated)",
                              format_tenths(temperature, sizeof(temperature), temperature_tenths()));
    }
#endif
}

/* In the async context, where the lease may be read directly */
static void page_lease(http_response_t *response) {
    const ipv4_dhcp_lease_t *lease = ipv4_dhcp_lease();
    char scratch[24];

    if (!ipv4_dhcp_bound()) {
        page_row(response, "address", "none - no lease");
    } else {
        http_response_appendf(response, "<tr><th>address<td>%s/%u",
                              format_address(scratch, sizeof(scratch), lease->address),
                              (unsigned) netmask_prefix(lease->netmask));

        page_row(response, "gateway", lease->gateway == IPV4_ADDRESS_NONE
                                      ? "none in the lease"
                                      : format_address(scratch, sizeof(scratch), lease->gateway));

        page_row(response, "dns", lease->dns_server == IPV4_ADDRESS_NONE
                                  ? "none in the lease"
                                  : format_address(scratch, sizeof(scratch), lease->dns_server));
    }

    if (mdns_url_name_in_context() != NULL) {
        http_response_appendf(response, "<tr><th>mDNS name<td>%s.local",
                              mdns_url_name_in_context());
    }

    page_row(response, "link", ipv4_link_up() ? "up" : "down");
}

static void page_counters(http_response_t *response) {
    const http_stats_t *http = http_stats();
    const ipv4_counters_t *ipv4 = ipv4_counters();

    http_response_appendf(response, "<tr><th>frames in / out<td>%lu / %lu",
                          (unsigned long) usb_ncm_frames_received(&net),
                          (unsigned long) usb_ncm_frames_sent(&net));
    http_response_appendf(response, "<tr><th>ipv4 frames in / out<td>%lu / %lu",
                          (unsigned long) ipv4->rx_frames, (unsigned long) ipv4->tx_frames);
    http_response_appendf(response, "<tr><th>not for the stack<td>%lu other type, "
                                    "%lu other station, %lu malformed",
                          (unsigned long) ipv4->rx_unknown_type,
                          (unsigned long) ipv4->rx_other_station,
                          (unsigned long) ipv4->rx_malformed);
    page_row_u32(response, "transmit refused", ipv4->tx_refused);
    http_response_appendf(response, "<tr><th>tcp segments<td>%lu in, %lu out, "
                                    "%lu retransmitted, %lu resets sent",
                          (unsigned long) ipv4->tcp_received, (unsigned long) ipv4->tcp_sent,
                          (unsigned long) ipv4->tcp_retransmitted,
                          (unsigned long) ipv4->tcp_resets_sent);
    http_response_appendf(response, "<tr><th>udp datagrams<td>%lu in, %lu out, %lu to no port",
                          (unsigned long) ipv4->udp_delivered, (unsigned long) ipv4->udp_sent,
                          (unsigned long) ipv4->udp_no_port);
    http_response_appendf(response, "<tr><th>frames filtered<td>%lu (host filter 0x%02X)",
                          (unsigned long) usb_ncm_frames_filtered(&net),
                          usb_ncm_packet_filter(&net));
    page_row_u32(response, "bus resets", usb_device_get_stats()->bus_resets);

    http_response_appendf(response, "<tr><th>http connections<td>%lu accepted, "
                                    "%lu refused, %u of %u slots busy",
                          (unsigned long) http->accepted,
                          (unsigned long) http->refused,
                          http_conn_in_use(), (unsigned) HTTP_MAX_CONNECTIONS);
    http_response_appendf(response, "<tr><th>http requests<td>%lu, %lu pages, "
                                    "%lu not found, %lu not allowed",
                          (unsigned long) http->requests,
                          (unsigned long) http->pages,
                          (unsigned long) http->not_found,
                          (unsigned long) http->not_allowed);
    http_response_appendf(response, "<tr><th>http page size<td>%u of %u bytes"
                                    ", %lu truncated",
                          (unsigned) http->largest_page, (unsigned) HTTP_BODY_MAX,
                          (unsigned long) http->truncated_pages);
    http_response_appendf(response, "<tr><th>http send buffer full<td>%lu"
                                    " (the rest followed the acknowledgement)",
                          (unsigned long) http->write_retries);
    http_response_appendf(response, "<tr><th>http closed early<td>%lu idle, "
                                    "%lu peer vanished",
                          (unsigned long) http->idle_closed,
                          (unsigned long) http->peer_gone);
}

static void build_page(http_response_t *response) {
    http_response_append(response, "<!DOCTYPE html><html lang=\"en\"><head>"
                                   "<meta charset=\"utf-8\">"
                                   "<meta name=\"viewport\" content=\""
                                   "width=device-width,initial-scale=1\">");

#if HTTP_REFRESH_SECONDS > 0
    http_response_appendf(response, "<meta http-equiv=\"refresh\" content=\"%u\">",
                          (unsigned) HTTP_REFRESH_SECONDS);
#endif

    http_response_append(response, "<title>Pico USB Ethernet</title><style>"
                                   PAGE_STYLE "</style></head><body>");

    http_response_append(response, "<h1>Pico USB Ethernet (ncm_http)</h1>");
    http_response_append(response, "<h2>Clock</h2><table>");
    page_clock(response);
    page_clock_source(response);
    page_uptime(response);
    http_response_append(response, "</table><h2>Board</h2><table>");
    page_board(response);
    http_response_append(response, "</table><h2>Lease</h2><table>");
    page_lease(response);
    http_response_append(response, "</table><h2>Counters</h2><table>");
    page_counters(response);
    http_response_append(response, "</table>");

#if HTTP_REFRESH_SECONDS > 0
    http_response_appendf(response, "<p>This page reloads every %u seconds. ",
                          (unsigned) HTTP_REFRESH_SECONDS);
#else
    http_response_append(response, "<p>");
#endif

    http_response_append(response,
                         "Served by lib_pico_usb over CDC/NCM with lib_pico_ipv4; "
                         "nothing on this page is cached and no part of it is "
                         "fetched from anywhere else.</p></body></html>");
}

/*
 * The short page a 404, a 405 or a 414 gets.
 *
 * Deliberately not an echo of what was asked for. A 404 that repeats the
 * path puts request bytes on a page, which is a habit worth not having even
 * on a device with one route.
 *
 * And built with http_response_append() rather than one
 * http_response_appendf(), which is not a style preference. PAGE_STYLE is
 * CSS and CSS contains "width:100%": through a format string that is a "%;"
 * conversion specifier, which is undefined behaviour and would have put
 * whatever was on the stack into the page. It was written as a single
 * appendf() first and arm-none-eabi-gcc built it without a word;
 * test/syntax_check.sh caught it, because clang's -Wformat looks through the
 * macro. Nothing else would have found it - the host tests do not build this
 * file, and the page it corrupts is the one nobody looks at until something
 * is already wrong.
 *
 * So: never put PAGE_STYLE, or any other text with a % in it, in a format
 * argument.
 */
static void build_error_page(http_response_t *response, http_route_t route) {
    const char *status = http_route_status(route);

    http_response_append(response, "<!DOCTYPE html><html lang=\"en\"><head>"
                                   "<meta charset=\"utf-8\"><title>");
    http_response_append(response, status);
    http_response_append(response, "</title><style>" PAGE_STYLE
                                   "</style></head><body><h1>");
    http_response_append(response, status);
    http_response_append(response, "</h1><p>This device serves one page, at "
                                   "<a href=\"/\">/</a>.</p></body></html>");
}

/* ------------------------------------------------------------------------- */
/* The HTTP server                                                           */
/* ------------------------------------------------------------------------- */

/* http_tcp.c carries http_server.c's connections over ipv4_tcp, in the
 * stack's context; this file supplies the pages. */

static uint32_t http_now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

/* Async context: one word for the main loop, which reports the first */
static void on_http_request(void) {
    first_request_answered = true;
}

static const http_tcp_config_t http_config = {
    .build_page = build_page,
    .build_error_page = build_error_page,
    .now_ms = http_now_ms,
    .on_request = on_http_request,
};

/* Opened once, before an address arrives: a listener takes any address the
 * stack holds, so a new lease needs nothing done here. After
 * ipv4_tcp_init(). */
static bool listener_start(void) {
    bool open;

    async_context_acquire_lock_blocking(ipv4_context());
    open = http_tcp_start(HTTP_PORT, &http_config);
    async_context_release_lock(ipv4_context());

    return open;
}

/* ------------------------------------------------------------------------- */
/* mDNS                                                                      */
/* ------------------------------------------------------------------------- */

/* So the page can be reached at http://rp2350.local/ rather than at an
 * address nobody can guess. See HTTP_MDNS_NAME in CMakeLists.txt for why
 * the name is short and fixed. lib_pico_ipv4 answers for one host name and
 * publishes no service records, so the device does not appear in a
 * Bonjour browser; the name resolves, which is what the URL needs. */

#if HTTP_MDNS

/* How many alternative names to try. Each conflict costs a probe cycle, and
 * a host with nine of these attached has a naming problem that one more
 * digit will not solve. */
#define MDNS_MAX_RENAMES        8

/* The name in use, which is HTTP_MDNS_NAME until a conflict changes it.
 * Room for the configured name, a hyphen, two digits and a terminator.
 * Written in the async context; the main loop copies it under the lock. */
static char mdns_name[sizeof(HTTP_MDNS_NAME) + 4];
static uint8_t mdns_renames;
static volatile bool mdns_off;

static void on_mdns_conflict(void *context);

static void mdns_choose_name(unsigned attempt) {
    if (attempt == 0) {
        snprintf(mdns_name, sizeof(mdns_name), "%s", HTTP_MDNS_NAME);
    } else {
        snprintf(mdns_name, sizeof(mdns_name), "%s-%u", HTTP_MDNS_NAME, attempt + 1);
    }
}

/* The responder copies the name, so mdns_name may change afterwards */
static void mdns_start_with_chosen_name(void) {
    const ipv4_mdns_config_t config = {
        .hostname = mdns_name,
        .conflict = on_mdns_conflict,
    };

    if (!ipv4_mdns_start(&config)) {
        mdns_off = true;
    }
}

/* Another host answers to the name, and the responder has gone quiet:
 * renaming is the application's job. Without it a second board on one
 * host answers to nothing. Async context. */
static void on_mdns_conflict(void *context) {
    (void) context;

    ipv4_mdns_stop();

    if (++mdns_renames > MDNS_MAX_RENAMES) {
        mdns_off = true;
        return;
    }

    mdns_choose_name(mdns_renames);
    mdns_start_with_chosen_name();
}

/* After ipv4_init(). The address does not have to be known yet: the
 * responder probes and announces each time the address changes. Thread
 * code, so under the lock. */
static void mdns_begin(void) {
    async_context_acquire_lock_blocking(ipv4_context());
    mdns_choose_name(0);
    mdns_start_with_chosen_name();
    async_context_release_lock(ipv4_context());
}

/* The name in use, or NULL with mDNS off. From the async context. */
static const char *mdns_url_name_in_context(void) {
    return mdns_off ? NULL : mdns_name;
}

/* A copy, for the main loop. Returns out, or NULL with mDNS off. */
static const char *mdns_url_name(char *out, size_t size) {
    bool on;

    async_context_acquire_lock_blocking(ipv4_context());
    on = !mdns_off;
    snprintf(out, size, "%s", mdns_name);
    async_context_release_lock(ipv4_context());

    return on ? out : NULL;
}

#else

static void mdns_begin(void) {
}

static const char *mdns_url_name_in_context(void) {
    return NULL;
}

static const char *mdns_url_name(char *out, size_t size) {
    (void) out;
    (void) size;
    return NULL;
}

#endif /* HTTP_MDNS */

/* ------------------------------------------------------------------------- */
/* Network events, in the async context                                      */
/* ------------------------------------------------------------------------- */

static void on_link_changed(bool up, void *context) {
    (void) context;

    link_up = up;

    if (up) {
        stage = STAGE_WAITING_LEASE;
        counters.link_up_ms = to_ms_since_boot(get_absolute_time());
        counters.last_frame_ms = 0;
    } else {
        /* The lease goes with the link, and the stack closes every TCP
         * connection itself (IPV4_TCP_LINK_DOWN); the clock does not go,
         * so a time already fetched stays good and the stage only falls
         * back as far as the network. */
        stage = STAGE_NO_LINK;
    }

    link_events++;
}

/* The lease arriving, or going while the link stays up. A host whose DHCP
 * server stopped never drops the link, so without the second the stage
 * would stay SERVING, and the light steady green, with no address.
 * Connections over the lost address are left to http_tcp.c's idle timer. */
static void on_address_changed(bool bound, void *context) {
    (void) context;

    if (bound) {
        stage = STAGE_SERVING;

        /* Only now: resolving the NTP server needs the lease's DNS server */
        ntp_schedule(0);
    } else if (stage == STAGE_SERVING) {
        stage = STAGE_WAITING_LEASE;
    }

    lease_events++;
}

static bool claim_frame(const uint8_t *frame, uint16_t len, void *context) {
    (void) frame;
    (void) len;
    (void) context;

    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    counters.frames++;

    /* The longest silence that turned out to be nothing: reported, with no
     * threshold set from it, after three wrong guesses at one. */
    if (counters.last_frame_ms != 0) {
        uint32_t gap_ms = now_ms - counters.last_frame_ms;

        if (gap_ms > counters.longest_gap_ms) {
            counters.longest_gap_ms = gap_ms;
        }
    }

    counters.last_frame_ms = now_ms;

    /* Nothing is claimed: everything this example cares about is IPv4 and
     * belongs to the stack. */
    return false;
}

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

static void print_when(void) {
    char when[40];

    printf("%s  ", timestamp(when, sizeof(when)));
}

static void print_ip(ipv4_address_t address) {
    char text[16];

    printf("%s", format_address(text, sizeof(text), address));
}

static const char *stage_name(void) {
    switch (stage) {
        case STAGE_NO_LINK:       return "waiting for the host to bring the interface up";
        case STAGE_WAITING_LEASE: return "asking for an address";
        case STAGE_SERVING:       return "addressed";
        default:                  return "?";
    }
}

/* The time of day an NTP reply was last accepted, as HH:MM:SS, or NULL if
 * there has not been one on this run. A wall-clock time rather than an age
 * because an age changes every second, which would defeat the only-print-
 * on-change rule below. */
static const char *ntp_update_time(char *out, size_t size) {
    struct tm tm;

    if (ntp_last_update_at == 0) {
        return NULL;
    }

    if (pico_localtime_r(&ntp_last_update_at, &tm) == NULL ||
        strftime(out, size, "%H:%M:%S", &tm) == 0) {
        return NULL;
    }

    return out;
}

/* Appends to a buffer, keeping the offset and never running off the end */
static void append_text(char *out, size_t size, size_t *used, const char *text) {
    while (*text != '\0' && *used + 1 < size) {
        out[(*used)++] = *text++;
    }

    out[*used] = '\0';
}

/* The status line, composed rather than printed, so that it can be
 * compared with the one before it and printed only when it has changed.
 *
 * What is deliberately NOT on it: the request and connection counts. A
 * browser left on the page reloads every five seconds, so a line carrying
 * the request count would differ every time it was composed and the
 * only-on-change rule would print a line every five seconds for as long as
 * the page was open. The counters screen has them, and the URL - which is
 * what someone reading this console actually wants - is here. */
/* ", board temp 31.3C", or nothing when there is no reading to show */
static void append_temperature(char *out, size_t size, size_t *used,
                               const char *temperature) {
    if (temperature == NULL) {
        return;
    }

    append_text(out, size, used, ", board temp ");
    append_text(out, size, used, temperature);
    append_text(out, size, used, "C");
}

/* temperature is a formatted reading, or NULL to leave it out. Composed
 * both ways on purpose: see print_status() for why the reading must not
 * reach the comparison. */
static void compose_status(char *out, size_t size, const char *temperature) {
    char scratch[64];
    size_t used = 0;

    out[0] = '\0';

    append_text(out, size, &used, "Pico IP ");

    if (stage == STAGE_SERVING) {
        const char *address = format_address(scratch, sizeof(scratch), ipv4_address());

        append_text(out, size, &used, address);
        append_text(out, size, &used, " - browse to http://");
        append_text(out, size, &used, address);

        if (HTTP_PORT != 80) {
            snprintf(scratch, sizeof(scratch), ":%u", (unsigned) HTTP_PORT);
            append_text(out, size, &used, scratch);
        }

        append_text(out, size, &used, "/");
    } else {
        append_text(out, size, &used, "unknown");
    }

    if (stage == STAGE_NO_LINK) {
        append_text(out, size, &used, " - waiting for the host to bring the interface up");
    }

    if (stage == STAGE_WAITING_LEASE) {
        append_text(out, size, &used, " - asking for an address");
    }

    /* The clock, and NTP's part in it, as two separate claims */
    if (clock_is_running()) {
        const char *at = ntp_update_time(scratch, sizeof(scratch));

        if (at != NULL) {
            append_text(out, size, &used, ", clock running");
            append_temperature(out, size, &used, temperature);
            append_text(out, size, &used, ", Last NTP Update ");
            append_text(out, size, &used, at);
        } else {
            append_text(out, size, &used, ", clock running");
            append_temperature(out, size, &used, temperature);
            append_text(out, size, &used, ", set before this restart");
        }
    } else {
        append_temperature(out, size, &used, temperature);
    }
}

static void print_banner(void) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    printf("\n");
    printf("ncm_http - USB Ethernet, Dynamic IP address from the host, "
           "Pico status page over HTTP\n");
    printf("=========================================="
           "===========================================\n");
    printf("build         %s (%s), built %s %s\n",
           BUILD_UF2_VERSION, BUILD_GIT_HASH, __DATE__, __TIME__);
    printf("lib_pico_usb, lib_pico_ipv4, Pico SDK %s, %s, USB on core %u\n",
           PICO_SDK_VERSION_STRING, CHIP_NAME, usb_device_get_irq_core());
    printf("board         %s\n", board_id);
    printf("MAC           %02X:%02X:%02X:%02X:%02X:%02X"
           " (from the board's unique id)\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("IP            from DHCP; this build holds no address of its own\n");
    printf("HTTP          listening on port %u, %u connection slots,"
           " %u byte page buffer each\n",
           (unsigned) HTTP_PORT, (unsigned) HTTP_MAX_CONNECTIONS,
           (unsigned) HTTP_BODY_MAX);
    printf("NTP           %s, through the lease's DNS server; hourly\n",
           SNTP_SERVER_ADDRESS);
    printf("aon           %s timer\n", AON_TIMER_NAME);
    console_describe();

    printf("last restart  %s\n",
           watchdog_caused_reboot() ? "watchdog or software reboot (warm)"
                                    : "power-on or reset button (cold)");
    clock_report();

    printf("\nThe host has to be sharing or bridging its network with this\n");
    printf("interface, or nothing will answer the address request. See\n");
    printf("docs/HOST_SETUP.md. Expect tens of seconds before an address\n");
    printf("appears: it is checked for duplicates before it is used.\n");
    printf("\nThen browse to the address this console prints, FROM THE HOST.\n");
    printf("With ICS or NAT nothing else on the network can reach it.\n");

#if LED_IS_RGB
    printf("\nLED status, from cold:\n");
    printf("     red flashing     no network link\n");
    printf("     blue flashing    link up, waiting for a DHCP address\n");
    printf("     green flashing   addressed, waiting for first NTP\n");
    printf("     green steady     NTP synchronised\n");
    printf("\n     Colour is the network stage, flashing or steady is the clock: any\n");
    printf("     colour goes steady once the clock is set, so red or blue steady\n");
    printf("     means the link or the address was lost after NTP had succeeded.\n");
#elif defined(PICO_DEFAULT_LED_PIN)
    printf("\nLED           flashing until the clock is set from NTP, then"
           " steady. Dark with\n");
    printf("              no link - a single LED cannot show the network\n");
    printf("              stage; the counters screen does.\n");
#endif

    printf("\nEsc then s for counters, t for the time.\n\n");
}

/* Windows loads a driver for the NCM function from a compatible ID it
 * fetches in two steps, and when it declines there is no way to tell from
 * the host side which step failed. These lines show what actually arrived. */
static void print_ms_os_counters(void) {
    usb_ms_os_stats_t ms_os;

    usb_ms_os_get_stats(&ms_os);

    printf("ms os desc            %s\n",
           ms_os.available ? "offered" : "NOT OFFERED - no compatible id");
    printf("  0xEE string         %lu requests, %lu stalled\n",
           (unsigned long) ms_os.signature_requests, (unsigned long) ms_os.signature_stalls);
    printf("  compatible id       %lu requests, %u bytes last sent\n",
           (unsigned long) ms_os.compat_id_requests, (unsigned) ms_os.compat_id_bytes_sent);

    if (!ms_os.properties_available) {
        printf("  friendly name       not offered\n");

        return;
    }

    printf("  friendly name       offered on interface %u\n", ms_os.properties_interface);
    printf("  properties          %lu requests, %u bytes last sent\n",
           (unsigned long) ms_os.properties_requests, (unsigned) ms_os.properties_bytes_sent);

    /* Zero requests here is the answer to "why has the name not changed":
     * Windows did not ask, which on a machine that has seen this vendor id,
     * product id and device version before means its osvc cache answered
     * for us. Bump DEVICE_VERSION and try again. A non-zero count with the
     * old name still showing means Windows asked, got the name, and chose
     * not to use it - which is a different problem and not one the device
     * can do anything about. */
    if (ms_os.properties_requests == 0) {
        printf("                      host has not asked - cached osvc? see DEVICE_VERSION\n");
    }
}

/* The whole lease on one line, with no leading label, so it reads the same
 * after "lease taken: " as it does in a column on the counters screen.
 * Copied under the lock: the DHCP client rewrites it in the async
 * context. */
static void print_lease(void) {
    ipv4_dhcp_lease_t lease;
    bool bound;

    async_context_acquire_lock_blocking(ipv4_context());
    bound = ipv4_dhcp_bound();
    lease = *ipv4_dhcp_lease();
    async_context_release_lock(ipv4_context());

    if (!bound) {
        printf("none\n");
        return;
    }

    print_ip(lease.address);
    printf("/%u gateway ", netmask_prefix(lease.netmask));

    if (lease.gateway != IPV4_ADDRESS_NONE) {
        print_ip(lease.gateway);
    } else {
        printf("none");
    }

    printf(" dns ");

    if (lease.dns_server != IPV4_ADDRESS_NONE) {
        print_ip(lease.dns_server);
    } else {
        printf("none in the lease");
    }

    printf("\n");
}

/* The HTTP server's own figures, which are the new part of this screen.
 *
 * Each line is here because it answers a question the page itself cannot:
 * a page that will not load is the case where the console is the only
 * instrument, and "three slots busy and two refused" or "forty write
 * retries" is the difference between a tuning problem and a fault. */
static void print_http_counters(void) {
    const http_stats_t *http = http_stats();

    printf("http port             %u, %u slots, %u busy now\n",
           (unsigned) HTTP_PORT, (unsigned) HTTP_MAX_CONNECTIONS, http_conn_in_use());
    printf("http listener         %s\n", listener_open ? "open" : "NOT OPEN - no free listener");
    printf("http connections      %lu accepted, %lu refused %s\n",
           (unsigned long) http->accepted, (unsigned long) http->refused,
           http->refused == 0 ? "ok" : "<-- raise HTTP_MAX_CONNECTIONS");
    printf("http requests         %lu, %lu pages, %lu not found, %lu not allowed, %lu rejected\n",
           (unsigned long) http->requests, (unsigned long) http->pages,
           (unsigned long) http->not_found, (unsigned long) http->not_allowed,
           (unsigned long) http->rejected_too_long);
    printf("http bytes out        %lu\n", (unsigned long) http->bytes_sent);
    printf("http page size        %u of %u bytes, %lu truncated %s\n",
           (unsigned) http->largest_page, (unsigned) HTTP_BODY_MAX,
           (unsigned long) http->truncated_pages,
           http->truncated_pages == 0 ? "ok" : "<-- raise HTTP_BODY_MAX");
    printf("http send buffer full %lu (the rest followed the acknowledgement)\n",
           (unsigned long) http->write_retries);
    printf("http closed early     %lu idle, %lu peer vanished\n",
           (unsigned long) http->idle_closed, (unsigned long) http->peer_gone);
}

/* Where NTP stands: the name, what it last resolved to, and why the last
 * attempt failed if it did. Read word by word from the async context's
 * record. */
static void print_ntp_server(void) {
    ipv4_address_t server = ntp.server;
    const char *failure = ntp.failure;

    printf("ntp server            %s", SNTP_SERVER_ADDRESS);

    if (server != IPV4_ADDRESS_NONE) {
        printf(", last resolved to ");
        print_ip(server);
    }

    printf("\n");
    printf("ntp state             %s, %lu requests\n", ntp_state_name(),
           (unsigned long) ntp.requests);

    if (ntp.state == NTP_FAILED && failure != NULL) {
        printf("ntp last failure      %s\n", failure);
    }
}

/* The stack's own figures. Each is a single word written in the async
 * context. */
static void print_ipv4_counters(void) {
    const ipv4_counters_t *ipv4 = ipv4_counters();

    printf("ipv4 frames in / out  %lu / %lu\n",
           (unsigned long) ipv4->rx_frames, (unsigned long) ipv4->tx_frames);
    printf("not for the stack     %lu other type, %lu other station, %lu malformed\n",
           (unsigned long) ipv4->rx_unknown_type, (unsigned long) ipv4->rx_other_station,
           (unsigned long) ipv4->rx_malformed);
    printf("transmit refused      %lu %s\n", (unsigned long) ipv4->tx_refused,
           ipv4->tx_refused == 0 ? "ok" : "(TCP sends it later; the rest is dropped)");
    printf("link taken as down    %lu stalls, %lu silences\n",
           (unsigned long) ipv4->link_stalls, (unsigned long) ipv4->link_silences);
    printf("arp                   %lu requests, %lu replies, %lu misses, %lu conflicts\n",
           (unsigned long) ipv4->arp_requests_sent, (unsigned long) ipv4->arp_replies_sent,
           (unsigned long) ipv4->arp_misses, (unsigned long) ipv4->arp_conflicts);
    printf("tcp segments          %lu in, %lu out, %lu retransmitted, %lu resets sent\n",
           (unsigned long) ipv4->tcp_received, (unsigned long) ipv4->tcp_sent,
           (unsigned long) ipv4->tcp_retransmitted, (unsigned long) ipv4->tcp_resets_sent);
    printf("udp datagrams         %lu in, %lu out, %lu to no port\n",
           (unsigned long) ipv4->udp_delivered, (unsigned long) ipv4->udp_sent,
           (unsigned long) ipv4->udp_no_port);
}

static void print_counters(void) {
    char scratch[40];

    printf("\n");
    printf("stage                 %s\n", stage_name());
    printf("now                   %s\n", timestamp(scratch, sizeof(scratch)));
    printf("link                  %s\n", ipv4_link_up() ? "up" : "down");
    printf("frames in / out       %lu / %lu\n",
           (unsigned long) usb_ncm_frames_received(&net),
           (unsigned long) usb_ncm_frames_sent(&net));
    printf("frames filtered       %lu (host filter 0x%02X)\n",
           (unsigned long) usb_ncm_frames_filtered(&net), usb_ncm_packet_filter(&net));
    print_ipv4_counters();
    printf("address               ");
    print_lease();
    printf("last frame in         ");

    if (seconds_since(counters.last_frame_ms) < 0) {
        printf("never\n");
    } else {
        printf("%lds ago\n", (long) seconds_since(counters.last_frame_ms));
    }

    printf("longest gap           %lus\n", (unsigned long) (counters.longest_gap_ms / 1000));
    printf("clock updates         %lu\n", (unsigned long) counters.time_updates);
    print_ntp_server();
    printf("last ntp update       ");

    {
        char at[48];

        if (ntp_update_time(at, sizeof(at)) == NULL) {
            printf("never on this run (the clock may predate it)\n");
        } else {
            printf("%s (%lds ago)\n", at,
                   (long) seconds_since(counters.last_update_ms));
        }
    }

    printf("clock                 ");
    clock_print();
    clock_report();

#if HTTP_TEMPERATURE
    {
        char temperature[TENTHS_TEXT_SIZE];

        printf("chip die temperature  %sC (uncalibrated)\n",
               format_tenths(temperature, sizeof(temperature), temperature_tenths()));
    }
#endif

    print_http_counters();
    console_print_counters();
    print_ms_os_counters();

    printf("bus resets            %lu\n", (unsigned long) usb_device_get_stats()->bus_resets);
    printf("\n");
}

/* Printed when it has changed, and once a minute regardless.
 *
 * The heartbeat matters as much as the change: a line that appeared only on
 * change would leave a settled board silent indefinitely, and silence from
 * a console cannot be told from a board that has stopped - which is the one
 * thing a status line exists to rule out. */
static void print_status(void) {
    static char previous[220];
    static uint32_t last_printed_ms;
    char current[220];
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    bool changed;
    bool heartbeat_due;

    /* Compared without the temperature, deliberately: the reading never
     * repeats, so every line would count as changed and print-on-change
     * would decay into printing every poll. The temperature is something
     * every line carries, not a reason to emit one. */
    compose_status(current, sizeof(current), NULL);

    changed = strcmp(current, previous) != 0;
    heartbeat_due = last_printed_ms == 0 ||
                    now_ms - last_printed_ms >= STATUS_HEARTBEAT_MS;

    if (!changed && !heartbeat_due) {
        return;
    }

    snprintf(previous, sizeof(previous), "%s", current);
    last_printed_ms = now_ms;

#if HTTP_TEMPERATURE
    {
        /* Composed again, now with the reading. Safe to reuse current:
         * the comparison copy is already in previous. */
        char temperature[TENTHS_TEXT_SIZE];

        format_tenths(temperature, sizeof(temperature), temperature_tenths());
        compose_status(current, sizeof(current), temperature);
    }
#endif

    print_when();
    printf("%s\n", current);
}

/* The temperature goes on this line because the crystal's frequency
 * follows a cubic curve against it, so an adjustment without one cannot be
 * told apart from the room cooling. This example does not work out a rate -
 * examples/ncm_ntp is the one that characterises the clock - but a night of
 * these lines is still a usable record of correction against temperature. */
static void report_ntp_update(void) {
    ntp_update_pending = false;

    print_when();

#if HTTP_TEMPERATURE
    {
        char temperature[TENTHS_TEXT_SIZE];

        format_tenths(temperature, sizeof(temperature), temperature_tenths());

        if (ntp_first_update) {
            printf("ntp reply accepted: clock set, first time this run"
                   " (%sC)\n", temperature);
        } else {
            printf("ntp reply accepted: clock adjusted by %+lldms (%sC)\n",
                   (long long) ntp_adjustment_ms, temperature);
        }
    }
#else
    if (ntp_first_update) {
        printf("ntp reply accepted: clock set, first time this run\n");
    } else {
        printf("ntp reply accepted: clock adjusted by %+lldms\n",
               (long long) ntp_adjustment_ms);
    }
#endif
}

/* Said once, the first time a browser actually asks for the page.
 *
 * Once rather than per request, for the reason compose_status() gives: a
 * page that reloads every five seconds would otherwise fill the log. But
 * the first one is worth a line, because "the host can reach the server" is
 * a different claim from "the device has an address", and until a request
 * arrives nothing on this console has demonstrated it. */
static void report_first_request(void) {
    print_when();
    printf("first http request served - the host can reach this device\n");
}

static void report_link_change(void) {
    print_when();
    printf("link %s%s\n", link_up ? "up" : "down",
           link_up ? " - asking the host's network for an address" : "");
}

static void print_url_port(void) {
    if (HTTP_PORT != 80) {
        printf(":%u", (unsigned) HTTP_PORT);
    }
}

static void report_lease_taken(void) {
    char scratch[24];
    const char *name = mdns_url_name(scratch, sizeof(scratch));
    char address[16];

    print_when();
    printf("lease taken: ");
    print_lease();
    print_when();
    printf("serving http on http://%s", format_address(address, sizeof(address), ipv4_address()));
    print_url_port();
    printf("/ - browse to it from the host\n");

    /* The name is the line worth reading, because it is the one that does
     * not change with the lease and does not have to be read off a console
     * at all. Printed second so that the address is still there when the
     * name is the thing that is not working. */
    if (name != NULL) {
        print_when();
        printf("or by name on http://%s.local", name);
        print_url_port();
        printf("/ - no address needed\n");
    }
}

/* Whatever the lease is now: one event may stand for several */
static void report_lease(void) {
    if (stage == STAGE_SERVING) {
        report_lease_taken();
    } else if (link_up) {
        print_when();
        printf("lease lost - asking for an address again\n");
    }
}

/* Esc then one key, as in the cdc_serial example. Any other key closes it. */
static void handle_console_input(void) {
    static bool menu_open;
    static uint32_t menu_opened_ms;
    int c = console_read_char();

    if (c < 0) {
        if (menu_open && to_ms_since_boot(get_absolute_time()) - menu_opened_ms > MENU_TIMEOUT_MS) {
            menu_open = false;
        }
        return;
    }

    if (!menu_open) {
        if (c == 0x1B) {
            menu_open = true;
            menu_opened_ms = to_ms_since_boot(get_absolute_time());
            printf("\n[s] counters  [t] time  [b] banner  [w] warm reboot\n");
        }
        return;
    }

    menu_open = false;

    switch (c) {
        case 's':
            print_counters();
            break;

        case 't':
            clock_print();
            break;

        case 'b':
            print_banner();
            break;

        /* A warm reset, which is the one restart the always-on timer is
         * expected to survive. The reset button pulls the RUN pin low and
         * that is a full system reset; this is the other kind, and having
         * it on a keypress is the only convenient way to tell the two
         * apart on a board with no debug probe attached. */
        case 'w':
            print_when();
            printf("rebooting (warm) - the clock should survive this\n");
            sleep_ms(50);           /* let the console drain */
            usb_device_reboot(false);   /* disconnects first, so the hub sees it go */
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

static void on_device_configured(bool configured) {
    if (configured) {
        banner_pending = true;
    }
}

#ifndef USB_CONNECT_DELAY_MS
#define USB_CONNECT_DELAY_MS 0
#endif

/* The device is initialised with defer_connect, so the host sees nothing
 * until this runs. USB_CONNECT_DELAY_MS stands in for slow application
 * setup, such as mounting a flash file system, that should finish before
 * the host is told the device exists. 0 connects straight away. */
static void connect_when_ready(void) {
    if (USB_CONNECT_DELAY_MS > 0) {
        sleep_ms(USB_CONNECT_DELAY_MS);
    }

    usb_device_connect();
}

/* After usb_ncm_init() and before usb_device_init(). This takes the NCM
 * callbacks, and creates the stack's async context on this core, so every
 * stack callback in this file runs on core 0 whichever core takes the USB
 * interrupt.
 *
 * The hostname is what the device calls itself in its DHCP request, and is
 * what a router's client list and its DNS will show. Derived from the
 * board's unique id so that two of these on one network are
 * distinguishable, which a fixed name would not be.
 *
 * Worth more on this example than on ncm_ntp: a host whose DHCP server
 * registers names will let the page be reached as http://pico-ncm-<id>/
 * rather than by remembering an address. Whether it does is the host's
 * business, not the device's. */
static void network_start(void) {
    static char hostname[sizeof("pico-ncm-") + 2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES];
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    /* No address, netmask or gateway: the lease decides them */
    static const ipv4_config_t ipv4_config = {
        .claim_frame = claim_frame,
        .link_changed = on_link_changed,
    };
    static ipv4_dhcp_config_t dhcp_config = {
        .changed = on_address_changed,
    };

    pico_get_unique_board_id_string(board_id, sizeof(board_id));
    snprintf(hostname, sizeof(hostname), "pico-ncm-%s", board_id);
    dhcp_config.hostname = hostname;

    if (!ipv4_usb_ncm_init(&net, &ipv4_config) || !ipv4_tcp_init()) {
        panic("ncm_http: IP stack failed to start");
    }
    console_start();

    /* Opened once, now, rather than when an address arrives: a failure to
     * open is then visible on the banner rather than forty seconds later */
    listener_open = listener_start();

    if (!ipv4_dhcp_start(&dhcp_config)) {
        panic("ncm_http: DHCP failed to start");
    }
    mdns_begin();
}

/* Class instances register themselves, so the order here is the order of
 * the interfaces in the configuration descriptor */
static void usb_start(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID; see the note below */
        .product_id = 0x0005,
        .device_version = DEVICE_VERSION,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet (HTTP)",

        .max_power_ma = 250,
        .defer_connect = true,              /* see connect_when_ready() */
    };
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const usb_device_callbacks_t device_callbacks = {
        .configured = on_device_configured,
    };

    console_register();
    usb_ncm_init(&net, &ncm_config);
    network_start();
    usb_device_set_callbacks(&device_callbacks);

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
#endif

    connect_when_ready();
}

static void report_banner(void) {
    banner_pending = false;
    print_banner();

    if (!listener_open) {
        print_when();
        printf("http listener did NOT open - port %u may be in use, "
               "or PICO_IPV4_TCP_LISTENERS is too small\n", (unsigned) HTTP_PORT);
    }
}

/* Everything the async context has recorded since the last pass */
static void report_events(void) {
    if (banner_pending) {
        report_banner();
    }

    if (link_events_reported != link_events) {
        link_events_reported = link_events;
        report_link_change();
    }

    if (lease_events_reported != lease_events) {
        lease_events_reported = lease_events;
        report_lease();
    }

    if (ntp_update_pending) {
        report_ntp_update();
    }

    if (first_request_answered && !first_request_reported) {
        first_request_reported = true;
        report_first_request();
    }
}

/* The console is for watching, and nothing on the network path depends on
 * it. Printing only while something is listening is what stops a USB
 * serial port with no reader from stalling the network - and on this
 * example a stalled main loop is a page that half loads. */
static void console_service(uint32_t now_ms) {
    static uint32_t next_status_ms;

    if (!console_ready()) {
        return;
    }

    if (console_new_session()) {
        banner_pending = true;
        next_status_ms = now_ms;    /* and where things stand, at once */
    }

    report_events();
    handle_console_input();

    if ((int32_t) (now_ms - next_status_ms) >= 0) {
        next_status_ms = now_ms + STATUS_INTERVAL_MS;
        print_status();
    }
}

int main(void) {
    led_init();
    temperature_init();

    /* OPTIONAL: a POSIX time zone, which makes localtime() and its
     * relatives give local time instead of UTC - on the page as well as on
     * the console. Before ipv4_usb_ncm_init(), so that it is set before
     * the page builder can run. Left out deliberately: a board that
     * reports somebody else's time zone is worse than one that reports UTC
     * and says so. For Europe/London:
     *
     *   setenv("TZ", "GMT0BST,M3.5.0/1,M10.5.0/2", 1);
     *
     * The format is described at
     * https://ftp.gnu.org/old-gnu/Manuals/glibc-2.2.3/html_node/libc_431.html
     * and there is a table of them at
     * https://github.com/nayarsystems/posix_tz_db/blob/master/zones.csv */

    usb_start();

    while (true) {
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());

        /* The stack needs nothing from here: frames, timers and TCP all
         * run in its async context. What is left is what has to be thread
         * code - the SSH console's cryptography, and setting the clock
         * from an NTP answer. */
        console_poll();
        ntp_apply_answer();
        temperature_update(now_ms);
        led_update(now_ms);
        console_service(now_ms);
    }
}

/*
 * The vendor and product id above, 1209:0005, is one of pid.codes' test
 * PIDs (https://pid.codes/1209/0001/). Anyone may use it for testing, but it
 * is not unique: do not use it on a device that is redistributed, sold or
 * manufactured. Get a PID of your own for that. Each example has its own
 * test PID, so that a host which has seen one does not apply its cached
 * answers to another; docs/HOST_WINDOWS.md lists them.
 *
 * Never use the BOOTSEL device's own ids (2E8A:0003 for the RP2040,
 * 2E8A:000F for the RP2350): Windows then fails with code 28 for exactly
 * the caching reason described at print_ms_os_counters() above.
 * docs/HOST_WINDOWS.md has the recovery.
 */
