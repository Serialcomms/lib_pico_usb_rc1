/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ncm_ntp: takes a DHCP lease from the host's shared or bridged network,
 * asks an NTP server the time, and sets the always-on timer. A wired Pico
 * with a Pico W's reach: a lease, a name to resolve, a datagram out and one
 * back.
 *
 * HOST. Set up sharing or bridging first (docs/HOST_SETUP.md); until then
 * discovers go unanswered, which looks like a fault and is not.
 *
 * TIMING. Plug-in to a set clock takes several seconds: interface up, DHCP
 * (with an ARP probe of the offered address), a DNS lookup of NTP_SERVER
 * through the lease's DNS server, one SNTP round trip. The LED and console
 * show the stage reached. The time is asked for again hourly, and a minute
 * after a failure.
 *
 * WINDOWS DISABLE / ENABLE. Disabling the adapter sends the device nothing.
 * Enabling it selects data interface setting 0 then 1, so the console shows
 * link down then up together. The link is re-reported on every selection of
 * setting 1 for that reason.
 *
 * CONTEXTS. lib_pico_ipv4 runs DHCP, DNS and SNTP in its async context, a
 * low-priority interrupt on core 0. Its callbacks here record what happened
 * (single words, or under the context's lock) and the main loop does the
 * rest: it sets the always-on timer from a recorded SNTP answer, and owns
 * the console. Nothing here runs in the USB interrupt.
 *
 * BUILD OPTIONS
 *
 *   -DNTP_SERVER=time.cloudflare.com        NTP server name
 *   -DDEVICE_VERSION=0x0101                 new identity for Windows' cache
 *   -DUSB_IRQ_CORE=1                        USB interrupt on core 1
 *
 * DEVICE_VERSION: Windows caches the Microsoft OS descriptor answer per
 * vendor ID, product ID and device version. A cached failure leaves the
 * adapter at Code 28; a new version is a new device
 * (docs/HOST_WINDOWS.md, "Recovering the machine").
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>         /* setenv(), for the time zone note below */
#include <string.h>
#include <time.h>

#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pico/version.h"
#include "pico/aon_timer.h"
#include "pico/mutex.h"
#include "hardware/watchdog.h"
#include "hardware/clocks.h"
#include "hardware/adc.h"
#include "pico/util/datetime.h"

#if HAS_POWMAN_TIMER
#include "hardware/powman.h"
#endif

#include "usb_device.h"
#include "usb_ncm.h"
#include "usb_cdc.h"
#include "usb_ms_os.h"

#include "ipv4_usb_ncm.h"
#include "ipv4_dhcp.h"
#include "ipv4_dns.h"
#include "ipv4_sntp.h"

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
 * happily still says so.
 *
 * Twelve minutes of a settled link used to be a hundred and fifty
 * identical lines, which is not a log anyone reads to the end. */
#define STATUS_INTERVAL_MS      5000
#define STATUS_HEARTBEAT_MS     60000
#define MENU_TIMEOUT_MS         10000
/* How long the link may be silent before the console says so.
 *
 * There is no notification when a host disables the adapter - it simply
 * stops using the interface - so a device cannot be told and must not
 * pretend it was. What it can do is report that it has heard nothing.
 *
 * Off by default, and that is the conclusion of three attempts at it.
 *
 * Thirty seconds first, from 126 frames counted in the first minute after
 * bring-up. That minute is the noisiest a link ever has - ARP, DHCP, the
 * host's IPv6 router solicitations and the NTP exchange, all at once and
 * then nothing - so the figure described an event and not the state after
 * it. Three minutes next, from the one-a-minute traffic seen once things
 * had settled. Then a longer run showed a Windows ICS adapter sending
 * roughly one frame every five minutes, and three minutes was wrong too.
 *
 * Each guess was a smaller error than the last, which is the shape of a
 * number that should not be guessed at all. A five-minute heartbeat needs
 * a threshold of ten or fifteen minutes to be safe, by which point the
 * warning is too slow to be the prompt diagnostic it was meant to be - and
 * that is only this host, on this arrangement. A bridged link carries far
 * more and would want something quite different.
 *
 * So the measurement stays and the alarm goes. The counters screen reports
 * the longest gap actually seen, which is the number to set this from:
 *
 *   cmake -DQUIET_WARN_MS=900000 ...        (fifteen minutes, say)
 *
 * Zero disables it. A diagnostic that cries wolf on a working link is
 * worse than no diagnostic, because it teaches the reader to discount the
 * line it appears on - and that line carries everything else as well.
 *
 * Reported and never acted on, when it is on at all. A genuinely idle link
 * is not a fault, and a device that took its own silence as grounds to
 * tear down a working interface would be worse than one that said
 * nothing. */
#ifndef QUIET_WARN_MS
#define QUIET_WARN_MS           0
#endif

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
 * the banner so that the console says which file is actually on the board,
 * which the git hash alone does not: several .uf2 files can share a commit
 * and only their names tell them apart. */
/* The NTP server, by name, asked through the lease's DNS server. The
 * example's CMakeLists.txt passes NTP_SERVER in. */
#ifndef NTP_SERVER_NAME
#define NTP_SERVER_NAME         "pool.ntp.org"
#endif

/* When the time is asked for again: hourly once it is set, sooner after a
 * failure */
#define NTP_REFRESH_MS          (60u * 60u * 1000u)
#define NTP_RETRY_MS            (60u * 1000u)

#ifndef BUILD_UF2_VERSION
#define BUILD_UF2_VERSION       "(no version set)"
#endif

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static usb_ncm_t net;
static usb_cdc_t console;

/* What the device has achieved so far, which is what the LED shows and what
 * the status line says. It only ever moves forwards, except back to
 * STAGE_WAITING_LINK when the host takes the interface down. */
typedef enum {
    STAGE_NO_LINK = 0,      /* the host has not enabled the interface */
    STAGE_WAITING_LEASE,    /* asking for an address, or checking the one offered */
    STAGE_WAITING_TIME,     /* addressed; asking for the time */
    STAGE_TIME_SET,         /* the always-on timer is running from NTP */
} stage_t;

/* stage, link_up, link_reported, lease_reported and quiet_reported are
 * written by the network callbacks in the async context as well as by the
 * main loop: single words, each. The main loop moves stage forward only
 * under the stack's lock (stage_mark_time_set). */
static volatile stage_t stage;
static volatile bool banner_pending;
static volatile bool link_up;
static volatile bool link_reported = true;
static volatile bool lease_reported = true;
static volatile bool quiet_reported;

/* Set when a reply has been accepted and the console has not said so yet.
 * The clock is set by the main loop from the recorded SNTP answer, and the
 * reporting is left to it like every other event here.
 *
 * POWMAN only, and declared under the same condition as the code that
 * fills them in. Measuring the tick source against the system timer and
 * trimming it is an RP2350 facility; on RP2040 the RTC has no equivalent,
 * so these had no readers there and five unused-variable warnings in every
 * RP2040 build were the result. Warnings that are always present are
 * warnings nobody reads. */
#if HAS_POWMAN_TIMER
static volatile bool drift_report_pending;
static int32_t drift_report_ppm;
static uint32_t drift_report_window_s;
static int32_t drift_report_centi_c;
static volatile bool trim_report_pending;
#endif
static volatile bool ntp_update_pending;
static int64_t ntp_adjustment_ms;       /* how far the clock moved */
static bool ntp_first_update;
static time_t ntp_last_update_at;       /* wall clock of it, 0 = none yet */
static time_t ntp_previous_update_at;   /* the one before that, for the rate */

static struct {
    uint32_t frames;
    uint32_t time_updates;
    uint32_t time_skipped;
    uint32_t last_frame_ms;         /* 0 = nothing received yet */
    uint32_t last_update_ms;        /* 0 = the clock has not been set here */
    uint32_t link_up_ms;            /* when the host last brought it up */
    uint32_t longest_gap_ms;        /* longest silence that ended in a frame */
} counters;

/* ------------------------------------------------------------------------- */
/* LED                                                                       */
/* ------------------------------------------------------------------------- */

/* The LED reports the stage rather than traffic, because on this example
 * the interesting question is how far it has got and the answer takes the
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

/* Two independent things, on one LED.
 *
 * The colour is how far the network has got. Whether it is steady or
 * blinking is whether the clock is known - and those really are
 * independent, which a warm reboot demonstrates: the always-on timer comes
 * through it holding a good time while the network starts again from
 * nothing. An LED that showed only a single progression would report "no
 * address yet" on such a board and say nothing about the one thing it was
 * built to know. */
static uint8_t led_stage_colour(stage_t s) {
    switch (s) {
        case STAGE_NO_LINK:        return LED_RED;
        case STAGE_WAITING_LEASE:  return LED_BLUE;
        case STAGE_WAITING_TIME:   return LED_GREEN;
        case STAGE_TIME_SET:       return LED_GREEN;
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
 * Only the main loop reads and writes it: an SNTP answer is recorded in the
 * async context and applied here. The mutex is kept anyway, because the
 * moment anything in this program moves to the other core - the USB
 * interrupt already can - an unprotected 64-bit time would be read
 * half-updated once in a while and be wrong by decades when it was. Never
 * from the async context: a mutex is not for interrupts. */
auto_init_mutex(aon_timer_mutex);

/* Asked of the hardware every time, and never cached in a variable.
 *
 * This looks like a candidate for a static bool set once at start-up, and
 * that is exactly the bug it replaces. The whole point of the always-on
 * timer is that it survives a reset that clears RAM, so a RAM flag saying
 * whether it is running is guaranteed to be wrong in the one case that
 * matters: press the reset button and the timer keeps counting while the
 * flag comes back false, and the board reports "clock not set yet" while
 * holding the correct time.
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

#if HAS_POWMAN_TIMER

/* What LPOSC actually runs at, measured once at boot, or 0 if the reading
 * was not believable. */
static uint32_t lposc_hz;

#define LPOSC_NOMINAL_HZ        32768u
/* The SDK's own expected range for this oscillator, which is wider than
 * one might guess: hardware/platform_defs.h has LPOSC_MIN_EXPECTED_HZ
 * 26000 and LPOSC_MAX_EXPECTED_HZ 40000, and powman.c discards an OTP
 * calibration outside it. Matched here rather than invented, so that a
 * reading this code rejects is one the SDK would reject too. */
#define LPOSC_PLAUSIBLE_MIN_HZ  26000u
#define LPOSC_PLAUSIBLE_MAX_HZ  40000u

/* Whether the frequency counter's reading is used to trim the timer.
 *
 * Off, and that is the result of being wrong about it once. The counter
 * reported 28,719 Hz on the board this was developed against - inside the
 * SDK's own expected range of 26,000 to 40,000 Hz, so not obviously
 * nonsense - while the same board's overnight NTP corrections said the
 * timer was running 1,118 ppm FAST. If LPOSC really were 28,719 Hz, an
 * untrimmed timer assuming 32,768 would run 12.4 per cent SLOW: 445
 * seconds an hour lost, not four gained. The two measurements disagree by
 * two orders of magnitude and a sign.
 *
 * One of them is wrong and trimming from the wrong one makes the clock
 * worse by 14 per cent. So the counter's reading is reported and not acted
 * on, and the trim comes from the closed-loop measurement below, which
 * compares the timer against the crystal-derived system timer and so
 * measures the thing that actually matters rather than an input to it.
 *
 *   cmake -DTRIM_FROM_FREQUENCY_COUNTER=1 ...     to put it back
 */
#ifndef TRIM_FROM_FREQUENCY_COUNTER
#define TRIM_FROM_FREQUENCY_COUNTER 0
#endif

/*
 * Which clock the always-on timer counts, and the answer is the crystal.
 *
 * This is a correction to a choice made in V03 and defended for seventeen
 * versions. The SDK's own aon_timer_start() selects XOSC on RP2350:
 *
 *     #elif HAS_POWMAN_TIMER
 *         // todo how best to allow different configurations; this should
 *         // just be the default
 *         powman_timer_set_1khz_tick_source_xosc();
 *
 * V03 overrode that with LPOSC, on the reasoning that LPOSC is in the
 * always-on power domain and so survives states that stop everything else.
 * True, and irrelevant here: this program never goes dormant. What the
 * override actually bought was the oscillator the datasheet describes as
 * varying with voltage and temperature, in place of a crystal specified at
 * 30 ppm - about a hundredfold worse, to keep a capability nothing uses.
 *
 * Every drift measurement, the
 * frequency counter, the closed-loop trim and the thermal logging, all
 * exist to manage a problem introduced by that line. They are worth
 * keeping for anyone who does need LPOSC - a board that sleeps has no
 * choice - and they should not be the default for a board that is awake.
 *
 *   cmake -DCLOCK_TICK_SOURCE_LPOSC=1 ...   for dormant-capable designs
 *
 * What is still untested: whether an XOSC-sourced timer survives a warm
 * reset, which is what Esc-w checks. LPOSC demonstrably does. If
 * XOSC does not, this default is wrong for a different reason and the
 * trade comes back - say so rather than quietly reverting.
 */
#ifndef CLOCK_TICK_SOURCE_LPOSC
#define CLOCK_TICK_SOURCE_LPOSC 0
#endif

/* LPOSC in Hz, measured against the crystal-derived reference clock.
 *
 * Why this is here at all: the always-on timer divides LPOSC down to a
 * millisecond tick, and the plain SDK call to select it assumes the
 * nominal 32.768 kHz. LPOSC is an untrimmed on-chip ring oscillator and is
 * not that. On the board this was written for the error was around 5600
 * ppm - twenty seconds an hour - which an hourly NTP correction hides and
 * a board without a network does not.
 *
 * Not frequency_count_khz(), which rounds to whole kHz: on a 32.768 kHz
 * source that is a 7000 ppm step and useless. The hardware result carries
 * five fractional bits, so reading the register gives 1/32 kHz - 31.25 Hz,
 * about 950 ppm here. Coarse, and still an order of magnitude better than
 * assuming the nominal figure. The running measurement below is what
 * refines it; this is what gets the clock close before there is one. */
/* One dependency worth naming before reading any of this: the result is
 * scaled by whatever clock_get_hz(clk_ref) reports, and that is the SDK's
 * bookkeeping of what clk_ref was configured to be, not a measurement of
 * it. Anything that leaves that bookkeeping disagreeing with the hardware
 * scales this reading by the same ratio, silently.
 *
 * Nothing here reconfigures a clock, so it cannot happen from inside this
 * program - but it is a real class of fault (see pico-sdk issue 3320 on
 * clk_ref's two-bit divider field), and it is one more reason the trim
 * comes from the closed loop rather than from here. The closed loop
 * compares the always-on timer against the system timer, and if clk_ref
 * were misreported the system timer would be wrong by the same ratio in
 * the same direction, which the NTP corrections would then catch. */
static uint32_t measure_lposc_hz(void) {
    fc_hw_t *fc = &clocks_hw->fc0;
    uint32_t result;
    uint32_t hz;

    /* The counter runs even with no source selected, so wait it out */
    while (fc->status & CLOCKS_FC0_STATUS_RUNNING_BITS) {
        tight_loop_contents();
    }

    fc->ref_khz = clock_get_hz(clk_ref) / 1000;
    fc->interval = 15;          /* the longest window the counter offers */
    fc->min_khz = 0;
    fc->max_khz = 0xFFFFFFFFu;
    fc->src = CLOCKS_FC0_SRC_VALUE_LPOSC_CLKSRC;    /* starts it */

    while (!(fc->status & CLOCKS_FC0_STATUS_DONE_BITS)) {
        tight_loop_contents();
    }

    /* The failure flags, which the first version of this did not look at.
     * DIED means the measured clock stopped; FAST and SLOW mean it fell
     * outside min_khz/max_khz, which cannot happen with the bounds set
     * above but is checked rather than assumed. A result read without
     * looking at these is a number of unknown provenance, which is how a
     * reading that disagrees with every other measurement got believed. */
    if (fc->status & (CLOCKS_FC0_STATUS_DIED_BITS | CLOCKS_FC0_STATUS_FAST_BITS
                      | CLOCKS_FC0_STATUS_SLOW_BITS | CLOCKS_FC0_STATUS_FAIL_BITS)) {
        return 0;
    }

    result = fc->result;        /* kHz in bits 29:5, 1/32 kHz in bits 4:0 */
    hz = (uint32_t) (((uint64_t) result * 1000u + 16u) / 32u);

    /* A reading far from nominal means something other than LPOSC was
     * measured, or it is not running. Trimming from that would be worse
     * than not trimming, so it is discarded and said so. */
    if (hz < LPOSC_PLAUSIBLE_MIN_HZ || hz > LPOSC_PLAUSIBLE_MAX_HZ) {
        return 0;
    }

    return hz;
}

/* How far the measured LPOSC is from nominal, in ppm, which is also how
 * fast an untrimmed timer would run */
static int32_t lposc_error_ppm(void) {
    if (lposc_hz == 0) {
        return 0;
    }

    return (int32_t) (((int64_t) lposc_hz - LPOSC_NOMINAL_HZ) * 1000000
                      / LPOSC_NOMINAL_HZ);
}

#endif /* HAS_POWMAN_TIMER */

/* Starting the clock. On RP2350 the POWMAN timer is set up directly
 * rather than through aon_timer_start(), so the tick source can be chosen.
 * The default is the crystal, as aon_timer_start() would pick: accurate,
 * but outside the always-on power domain, so it stops when the switched
 * core does. CLOCK_TICK_SOURCE_LPOSC=1 selects the low-power oscillator
 * instead: less accurate, and still counting when everything else has
 * gone (see CLOCK_TICK_SOURCE_LPOSC above). On RP2040 there is no such
 * choice: the always-on timer is the RTC. */
#if HAS_POWMAN_TIMER
static uint32_t assumed_lposc_hz(void);
#endif

/* What POWMAN believed before this program corrected anything, captured
 * just after the source is selected.
 *
 * This is the line that says where the starting figure came from. The
 * reset default is exactly 32,768 Hz; powman_timer_set_1khz_tick_source_
 * lposc() instead writes powman_timer_get_lposc_calib_freq(), which on a
 * chip with a usable LPOSC calibration in OTP is that calibration and
 * otherwise is zero - and zero leaves the reset default in place. So a
 * figure here that is not 32,768 means this chip was calibrated at the
 * factory and the SDK is already using it, which is worth knowing before
 * replacing it with anything measured on a cold boot.
 *
 * POWMAN only, like the trim reporting above and for the same reason. */
#if HAS_POWMAN_TIMER
static uint32_t clock_assumed_at_start_hz;
#endif

static bool clock_start(const struct timespec *ts) {
#if HAS_POWMAN_TIMER
    /* Trimmed to the measured frequency where there is one. The _with_hz
     * form takes the real figure; the plain form assumes the nominal
     * 32.768 kHz, which is what left the clock twenty seconds an hour
     * fast. */
#if CLOCK_TICK_SOURCE_LPOSC
    if (TRIM_FROM_FREQUENCY_COUNTER && lposc_hz != 0) {
        powman_timer_set_1khz_tick_source_lposc_with_hz(lposc_hz);
    } else {
        powman_timer_set_1khz_tick_source_lposc();
    }
#else
    powman_timer_set_1khz_tick_source_xosc();
#endif

    powman_timer_set_ms(timespec_to_ms(ts));
    powman_timer_start();

    if (clock_assumed_at_start_hz == 0) {
        clock_assumed_at_start_hz = assumed_lposc_hz();
    }

    return true;
#else
    return aon_timer_start(ts);
#endif
}

static void clock_print(void);

/* Functions holding text buffers are __noinline: inlined into main(), their
 * buffers would all be counted in main()'s frame at once. */

/* What the always-on timer holds, asked unconditionally and printed
 * whatever it says.
 *
 * Read directly rather than through aon_timer_get_time(), which reports
 * failure when the timer is not running and so cannot distinguish "never
 * set" from "set, and here is what it says". That distinction is the whole
 * question after a reset, and a counter that is holding a plausible time
 * while stopped is itself the useful finding. */
static __noinline void clock_report(void) {
#if HAS_POWMAN_TIMER
    struct timespec ts;
    struct tm tm;
    char when[40];
    uint64_t ms = powman_timer_get_ms();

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

#define AON_TIMER_WAIT_MS       10

/* Under the stack's lock, so a link or lease loss the async context records
 * meanwhile is not overwritten */
static void stage_mark_time_set(void) {
    async_context_acquire_lock_blocking(ipv4_context());
    if (stage == STAGE_WAITING_TIME) {
        stage = STAGE_TIME_SET;
    }
    async_context_release_lock(ipv4_context());
}

/* From the main loop, with an SNTP answer brought up to the present */
static void clock_set_from_ntp(uint32_t sec, uint32_t us) {
    struct timespec ts;

    ts.tv_sec = (time_t) sec;
    ts.tv_nsec = (long) us * 1000;

    if (!clock_is_running()) {
        /* Nothing else can be reading a timer that is not running yet, so
         * this one case needs no mutex */
        if (clock_start(&ts)) {
            counters.time_updates++;
            counters.last_update_ms = to_ms_since_boot(get_absolute_time());
            stage_mark_time_set();
            ntp_first_update = true;
            ntp_adjustment_ms = 0;
            ntp_update_pending = true;
            ntp_last_update_at = (time_t) sec;
        }
        return;
    }

    if (mutex_enter_timeout_ms(&aon_timer_mutex, AON_TIMER_WAIT_MS)) {
        struct timespec before;

        /* Read before writing, so the console can report how far the clock
         * moved. On an hourly poll that figure is the board's drift over
         * the hour, which is the only direct measurement of the low-power
         * oscillator's accuracy this program can offer. */
        aon_timer_get_time(&before);
        aon_timer_set_time(&ts);
        mutex_exit(&aon_timer_mutex);

        ntp_adjustment_ms = ((int64_t) ts.tv_sec - (int64_t) before.tv_sec) * 1000
                          + ((int64_t) ts.tv_nsec - (int64_t) before.tv_nsec) / 1000000;
        ntp_first_update = false;
        ntp_update_pending = true;
        ntp_previous_update_at = ntp_last_update_at;
        ntp_last_update_at = (time_t) sec;

        counters.time_updates++;
        counters.last_update_ms = to_ms_since_boot(get_absolute_time());
        stage_mark_time_set();
    } else {
        /* An hour until the next poll, and the clock is already close
         * enough; dropping this one is better than blocking the stack */
        counters.time_skipped++;
    }
}

static bool clock_read(struct timespec *ts);

/* The always-on timer measured against the system timer.
 *
 * Three measurements of the same quantity now exist and they check each
 * other, which is the point of having all three:
 *
 *   the frequency counter      immediate, about 950 ppm resolution
 *   this one                   needs seconds, resolution improves with the
 *                              window - about 33 ppm after thirty seconds
 *   the NTP corrections        needs an hour and a network, but measures
 *                              what the application actually suffers
 *
 * This one is free. The system timer is derived from the crystal and is
 * accurate to tens of ppm, the always-on timer is the thing under
 * suspicion, and comparing them costs two reads. It only measures time the
 * chip spent awake, which is all this program is in a position to observe
 * anyway. */
static struct {
    bool open;
    uint64_t reference_us;      /* system timer when the window opened */
    uint64_t clock_ms;          /* always-on timer at the same moment */
} window;

/* Enough window for the +/-1 ms quantisation not to dominate: thirty
 * seconds gives about 33 ppm, which is fine against errors in the
 * thousands and honest about errors in the tens. */
#define DRIFT_MIN_WINDOW_US     30000000ull

static void drift_window_open(void) {
    struct timespec ts;

    if (!clock_is_running() || !clock_read(&ts)) {
        return;
    }

    window.reference_us = time_us_64();
    window.clock_ms = (uint64_t) ts.tv_sec * 1000 + (uint64_t) (ts.tv_nsec / 1000000);
    window.open = true;
}

/* Parts per million by which the always-on timer is running fast, positive
 * for fast. Returns false while the window is too short to mean anything,
 * rather than returning a number that looks like a measurement. */
/* Rounded to nearest, not truncated toward zero.
 *
 * At the single-digit ppm this program measures, truncation costs up to a
 * whole part per million - a fifth of the figure - and always in the same
 * direction, because it shrinks the magnitude. So it makes a clock look
 * slightly better than it is, which is the wrong way for a measurement to
 * be wrong. A 299 ms correction over 37,389 s is 7.997 ppm and was
 * reported as 7. */
static int32_t ppm_rounded(int64_t numerator, int64_t divisor) {
    if (divisor == 0) {
        return 0;
    }

    if (numerator >= 0) {
        return (int32_t) ((numerator + divisor / 2) / divisor);
    }

    return (int32_t) ((numerator - divisor / 2) / divisor);
}

/* Hundredths of a degree as text, with the sign handled.
 *
 * The obvious value/100 and value%100 pair prints -5.-50 below freezing,
 * and reading the sensor once per format argument can straddle a
 * conversion and pair the whole part of one reading with the fraction of
 * another. Neither matters on a warm bench, which is exactly why they
 * would have gone unnoticed in a night of logs. */
static void format_centi_c(char *out, size_t size, int32_t centi_c) {
    int32_t magnitude = centi_c < 0 ? -centi_c : centi_c;

    snprintf(out, size, "%s%ld.%02ld", centi_c < 0 ? "-" : "",
             (long) (magnitude / 100), (long) (magnitude % 100));
}

static bool drift_ppm(int32_t *ppm, uint32_t *window_s) {
    struct timespec ts;
    uint64_t reference_us;
    uint64_t clock_ms;
    int64_t error_us;

    if (!window.open || !clock_read(&ts)) {
        return false;
    }

    reference_us = time_us_64() - window.reference_us;

    if (reference_us < DRIFT_MIN_WINDOW_US) {
        return false;
    }

    clock_ms = (uint64_t) ts.tv_sec * 1000 + (uint64_t) (ts.tv_nsec / 1000000);
    error_us = (int64_t) ((clock_ms - window.clock_ms) * 1000) - (int64_t) reference_us;

    *ppm = ppm_rounded(error_us * 1000000, (int64_t) reference_us);
    *window_s = (uint32_t) (reference_us / 1000000);

    return true;
}

/* An NTP correction expressed as a rate, which is the comparable figure.
 * The correction alone says nothing without the interval it accumulated
 * over - minus twenty seconds is alarming after an hour and unremarkable
 * after a week. */
static bool ntp_drift_ppm(int32_t *ppm) {
    if (ntp_previous_update_at == 0 || ntp_last_update_at <= ntp_previous_update_at) {
        return false;
    }

    /* The clock gained whatever the correction took away, so the sign
     * flips: a negative adjustment means it was running fast. */
    *ppm = ppm_rounded(-ntp_adjustment_ms * 1000,
                       (int64_t) (ntp_last_update_at - ntp_previous_update_at));

    return true;
}

/* The on-chip temperature sensor, in hundredths of a degree C.
 *
 * Here because of what the datasheet says about the oscillator this
 * program is trying to tame: "the LPOSC frequency varies with voltage and
 * temperature, so fine-tuning is only useful in systems with stable
 * voltage and temperature". A bench is not such a system - a room cools
 * ten degrees overnight - so the trim has to be revisited, and a
 * temperature beside each one turns a night's logs into a measurement of
 * how much of the drift is thermal.
 *
 * Uncalibrated and reported as such. The conversion is the datasheet's
 * nominal line and the part-to-part spread on it is several degrees, so
 * the absolute value is indicative and the changes are what mean
 * something. */
static void temperature_init(void) {
    adc_init();
    adc_set_temp_sensor_enabled(true);
}

static int32_t temperature_centi_c(void) {
    uint16_t raw;
    int32_t microvolts;

    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);     /* 4, or 8 on RP2350B */
    raw = adc_read();

    /* 12 bits over 3.3 V */
    microvolts = (int32_t) (((uint64_t) raw * 3300000u) / 4096u);

    /* T = 27 - (V - 0.706) / 0.001721, in hundredths to avoid floating
     * point: 2700 - (uV - 706000) * 100 / 1721 */
    return 2700 - ((microvolts - 706000) * 100) / 1721;
}

#if HAS_POWMAN_TIMER

/* What POWMAN currently believes LPOSC runs at, which is what it divides by
 * to make the millisecond tick. Reset default is 32.768 kHz exactly, held
 * as whole kHz plus a 16-bit fraction. */
static uint32_t assumed_lposc_hz(void) {
    uint32_t whole = powman_hw->lposc_freq_khz_int;
    uint32_t fraction = powman_hw->lposc_freq_khz_frac;

    return whole * 1000u + (fraction * 1000u) / 65536u;
}

/* Trim the timer from the measured error, once, and report it.
 *
 * This is the measurement that matters: the system timer comes from the
 * crystal and is good to tens of ppm, and the comparison observes the
 * millisecond tick itself rather than one of the inputs to it. If the tick
 * is p ppm fast then POWMAN is dividing by a figure p ppm smaller than the
 * truth, so the figure it should be told is its current one scaled by
 * (1 + p/1e6). No datasheet number is trusted anywhere in that.
 *
 * Safe to do while the clock is running and holding the right time:
 * powman_timer_set_1khz_tick_source_lposc_with_hz() pauses the timer, sets
 * the frequency and restarts it without touching the count - the rate
 * changes and the time does not.
 *
 * Repeated, not once, and that is the datasheet's doing: "the LPOSC
 * frequency varies with voltage and temperature, so fine-tuning is only
 * useful in systems with stable voltage and temperature". A trim measured
 * at power-on in a warm room is measured at one temperature and applied at
 * every other one, and a room that cools ten degrees overnight will undo
 * it. The first version of this trimmed once, which would have been enough
 * only in a thermostatic chamber.
 *
 * So: a fresh sixty-second window after each trim, and another trim
 * whenever the measured error exceeds the deadband. The crystal is the
 * reference throughout - 30 ppm tolerance by the datasheet, and its own
 * temperature coefficient is single-digit ppm over a room's range, which
 * is two to three orders of magnitude better than the thing being
 * measured.
 *
 * The deadband is what stops it chasing its own quantisation: at sixty
 * seconds the measurement is good to about 17 ppm, so anything under 50 is
 * noise and gets left alone. Each trim is bounded to the SDK's expected
 * range, because a figure outside it means the measurement is wrong rather
 * than the oscillator exotic. */
static uint32_t clock_trims;            /* how many have been applied */
static bool clock_trim_attempted;
static int32_t clock_trim_ppm;
static uint32_t clock_trim_from_hz;
static uint32_t clock_trim_to_hz;
static int32_t clock_trim_centi_c;

/* The deadband, and the window that sets the noise floor under it.
 *
 * Sixty seconds and 50 ppm were the first attempt, and on the bench they
 * produced trims of +166 then -166 ppm at an unchanged temperature - the
 * loop dithering around its answer rather than tracking anything. The
 * amplitude is harmless in itself, 0.6 seconds an hour, but a trim every
 * minute for ever is noise in the log and a timer pause for nothing.
 *
 * The honest position is that the noise floor is around 170 ppm at sixty
 * seconds and I cannot account for all of it: the 1 ms quantisation of the
 * always-on timer over that window is 17 ppm, ten times smaller. Short-term
 * jitter of a ring oscillator and the read of POWMAN's counter are both
 * candidates and neither is measured.
 *
 * So the window is three minutes, which cuts whatever averages down by
 * about three, and the deadband is 100 ppm - under half a second an hour,
 * and above the floor. Both are figures to revise from the drift line that
 * is now printed every window whether a trim follows or not, which is the
 * measurement rather than another guess at it. */
#define TRIM_MIN_PPM            100
#define TRIM_WINDOW_S           180

static bool clock_apply_trim(int32_t ppm) {
    uint32_t from = assumed_lposc_hz();
    uint32_t to;

    if (ppm > -TRIM_MIN_PPM && ppm < TRIM_MIN_PPM) {
        return false;           /* already closer than the measurement */
    }

    /* Rounded, not truncated. Integer division toward zero made every
     * correction slightly smaller than the one asked for, which leaves a
     * residual of its own on top of whatever the measurement got wrong. */
    {
        int64_t change = (int64_t) from * ppm;

        change = change >= 0 ? (change + 500000) / 1000000
                             : (change - 500000) / 1000000;

        to = (uint32_t) ((int64_t) from + change);
    }

    if (to < LPOSC_PLAUSIBLE_MIN_HZ || to > LPOSC_PLAUSIBLE_MAX_HZ) {
        return false;
    }

    powman_timer_set_1khz_tick_source_lposc_with_hz(to);

    clock_trims++;
    clock_trim_ppm = ppm;
    clock_trim_from_hz = from;
    clock_trim_to_hz = to;
    clock_trim_centi_c = temperature_centi_c();

    return true;
}

#endif /* HAS_POWMAN_TIMER */

/* For application code, which may well be on the other core */
static bool clock_read(struct timespec *ts) {
    bool read = false;

    if (!clock_is_running()) {
        return false;
    }

    if (mutex_enter_timeout_ms(&aon_timer_mutex, AON_TIMER_WAIT_MS)) {
        aon_timer_get_time(ts);
        mutex_exit(&aon_timer_mutex);
        read = true;
    }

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

static __noinline void clock_print(void) {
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
     * somebody else's time zone compiled in is a trap.
     *
     * strftime() rather than asctime(): %Z names whichever zone the
     * conversion actually used, which is the part worth seeing, and it does
     * not depend on the POSIX tzname[] array being visible. */
    pico_localtime_r(&ts.tv_sec, &tm);

    if (strftime(when, sizeof(when), "%Z %a %d %b %Y %H:%M:%S", &tm) > 0) {
        printf("%s\n", when);
    } else {
        printf("(the time would not format)\n");
    }
}

/* ------------------------------------------------------------------------- */
/* The network                                                               */
/* ------------------------------------------------------------------------- */

/* NTP, in the async context: the lease's DNS server is asked for
 * NTP_SERVER_NAME, and that server for the time. The answer is recorded for
 * the main loop, which sets the clock. lib_pico_ipv4 has no SNTP schedule
 * of its own, so this one asks on getting an address, hourly after that,
 * and a minute after a failure. A new lease asks at once: it is a new
 * network, and the DNS server and the name's address may have changed. */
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
    volatile ipv4_address_t server; /* NTP_SERVER_NAME, as last resolved */
    volatile uint32_t requests;

    /* The answer, for the main loop: written under the context's lock */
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
    if (!ipv4_dns_resolve(NTP_SERVER_NAME, on_ntp_resolved, NULL)) {
        ntp_failed("DNS query not sent");
    }
}

/* The recorded answer, brought up to the present: the time it took the
 * main loop to get to it is added on. Main loop. */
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

/* In the async context, from here down to claim_frame() */
static void on_link_changed(bool up, void *context) {
    (void) context;

    link_up = up;
    link_reported = false;

    if (up) {
        stage = STAGE_WAITING_LEASE;

        /* The start of the period in which something should be heard, and
         * the reference for silence until a first frame arrives */
        counters.link_up_ms = to_ms_since_boot(get_absolute_time());
        counters.last_frame_ms = 0;
        quiet_reported = false;
    } else {
        /* The lease goes with the link, and the clock does not: a time
         * already fetched stays good, so the stage only falls back as far
         * as the network. */
        stage = STAGE_NO_LINK;
        lease_reported = true;
    }
}

/* A lease that goes away while the link stays up takes the stage back,
 * so that the light does not stay steady with no address: a host whose
 * DHCP server stopped never drops the link. */
static void on_address_changed(bool bound, void *context) {
    (void) context;

    if (!bound) {
        if (stage == STAGE_WAITING_TIME || stage == STAGE_TIME_SET) {
            stage = STAGE_WAITING_LEASE;
        }
        return;
    }

    lease_reported = false;

    if (stage < STAGE_WAITING_TIME) {
        stage = STAGE_WAITING_TIME;
    }

    /* Only now: resolving the name needs the DNS server the lease carried */
    ntp_schedule(0);
}

static bool claim_frame(const uint8_t *frame, uint16_t len, void *context) {
    (void) frame;
    (void) len;
    (void) context;

    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    counters.frames++;

    /* The longest silence that turned out to be nothing, which is the
     * figure QUIET_WARN_MS has to clear. Measured rather than assumed:
     * the first guess at it was six times too short. */
    if (counters.last_frame_ms != 0) {
        uint32_t gap_ms = now_ms - counters.last_frame_ms;

        if (gap_ms > counters.longest_gap_ms) {
            counters.longest_gap_ms = gap_ms;
        }
    }

    counters.last_frame_ms = now_ms;
    quiet_reported = false;         /* so a later silence is announced again */

    /* Nothing is claimed: everything this example cares about is IPv4 and
     * belongs to the stack. A bridge to an emulated network card would
     * claim frames here. */
    return false;
}

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

/* Seconds since a stamp taken from to_ms_since_boot(), or -1 if the thing
 * has not happened. Signed so that "never" is a value rather than a second
 * flag every caller has to carry. */
static int32_t seconds_since(uint32_t stamp_ms) {
    if (stamp_ms == 0) {
        return -1;
    }

    return (int32_t) ((to_ms_since_boot(get_absolute_time()) - stamp_ms) / 1000);
}

/* Silence is measured from the last frame, or from the moment the host
 * brought the link up if no frame has ever arrived.
 *
 * That second case is the one worth spelling out: a host can enable the
 * interface and then pass nothing at all - an unconfigured ICS, a bridge
 * with a member down - and measuring from the last frame alone would wait
 * for a first frame that never comes and so never report anything. The
 * link coming up is the start of the period in which something should have
 * been heard. */
static uint32_t quiet_since_ms(void) {
    return counters.last_frame_ms != 0 ? counters.last_frame_ms
                                       : counters.link_up_ms;
}

/* Has the link gone silent? Reported, never acted on - see QUIET_WARN_MS.
 *
 * Only asked once the link is up: before that, silence is the expected
 * state and saying so would be noise. */
static bool link_is_quiet(void) {
    int32_t since;

    if (QUIET_WARN_MS == 0) {
        return false;               /* the warning is off; see above */
    }

    since = seconds_since(quiet_since_ms());

    return link_up && since >= (int32_t) (QUIET_WARN_MS / 1000);
}

/* Every line of running commentary starts with a timestamp. The console
 * is read minutes or hours after the thing it describes - a board left
 * plugged in with the adapter disabled prints the same waiting line for as
 * long as that lasts - and an unstamped line cannot be told from the one
 * above it. Kept as one call so a line added later gets a timestamp by
 * default rather than by remembering.
 *
 * One line, one printf.
 *
 * This used to be two calls - the timestamp, then the text - and an
 * overnight log showed why that is wrong. The host stopped reading the
 * console at 23:16 and resumed at 08:32, and the console blocked between
 * the two calls, so a timestamp from one evening ended up on the same line
 * as text from the following morning:
 *
 *   GMT Wed 25 Nov 2026 23:16:24  GMT Thu 26 Nov 2026 08:32:53  Pico IP ...
 *
 * A line assembled from several writes is only atomic if nothing can
 * interrupt it, and a USB console whose reader may go away is exactly
 * something that can. Composing first and writing once costs a 200-byte
 * stack buffer and makes a blocked console lose whole lines rather than
 * splice them, which is the difference between a gap in a log and a lie
 * in one. */
static __noinline void print_line(const char *text) {
    char when[40];

    printf("%s  %s\n", timestamp(when, sizeof(when)), text);
}

static __noinline void print_linef(const char *format, ...) {
    char line[200];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);

    print_line(line);
}

/* How far the network has got, and nothing about the clock.
 *
 * "clock set from NTP" used to be the name of the last stage, and it was a
 * claim the program could not support. It was set once, when SNTP first
 * succeeded, and never reconsidered - so it went on asserting NTP while
 * the link was down and nothing had been refreshed for however long, and
 * it asserted NTP after a warm restart in which the clock had come from
 * the always-on timer and no server had been spoken to at all.
 *
 * The two addressed stages now read the same, because the difference
 * between them is about the clock and is reported as such: whether it is
 * running, and how long ago a server last set it. Those are facts with a
 * timestamp on them, so they go stale visibly instead of silently. */
static const char *stage_name(void) {
    switch (stage) {
        case STAGE_NO_LINK:       return "waiting for the host to bring the interface up";
        case STAGE_WAITING_LEASE: return "asking for an address";
        case STAGE_WAITING_TIME:  return "addressed";
        case STAGE_TIME_SET:      return "addressed";
        default:                  return "?";
    }
}

/* What is actually known about the clock, in a few words.
 *
 * Deliberately says "clock running" and not where the time came from: the
 * always-on timer is what is being read, and NTP's part in it is the
 * separate, ageing claim beside it. A clock set before this restart is
 * named as such rather than being credited to a server this run never
 * reached. */
/* The time of day an NTP reply was last accepted, as HH:MM:SS, or NULL if
 * there has not been one on this run. A wall-clock time rather than an age
 * because an age changes every second, which would defeat the only-print-
 * on-change rule below - and because "Last NTP Update 21:03:13" is the
 * figure to compare against the line's own timestamp. */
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

/* a.b.c.d */
static const char *format_address(char *out, size_t size, ipv4_address_t address) {
    snprintf(out, size, "%lu.%lu.%lu.%lu", (unsigned long) (address >> 24),
             (unsigned long) ((address >> 16) & 0xFF), (unsigned long) ((address >> 8) & 0xFF),
             (unsigned long) (address & 0xFF));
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
 * temperature is a formatted reading, or NULL to leave it out. Composed
 * both ways on purpose: see print_status() for why the reading must not
 * reach the comparison. */
static __noinline void compose_status(char *out, size_t size, const char *temperature) {
    char scratch[48];
    size_t used = 0;

    out[0] = '\0';

    /* The address first and named, because it is what anyone reading this
     * console is looking for. "unknown" rather than a blank or a zero: not
     * having an address yet is a state, not a missing value. */
    append_text(out, size, &used, "Pico IP ");

    if (stage >= STAGE_WAITING_TIME) {
        append_text(out, size, &used, format_address(scratch, sizeof(scratch), ipv4_address()));
    } else {
        append_text(out, size, &used, "unknown");
    }

    if (stage == STAGE_NO_LINK) {
        append_text(out, size, &used, " - waiting for the host to bring the interface up");
    }

    if (stage == STAGE_WAITING_LEASE) {
        append_text(out, size, &used, " - asking for an address");
    }

    /* The clock, and NTP's part in it, as two separate claims - see the
     * note on stage_name() for why the stage no longer says either.
     *
     * The temperature sits between them when the clock is running, and on
     * the end when it is not, so that every line carries one whatever
     * state the device is in. */
    if (clock_is_running()) {
        const char *at = ntp_update_time(scratch, sizeof(scratch));

        append_text(out, size, &used, ", clock running");

        if (temperature != NULL) {
            append_text(out, size, &used, ", board temp ");
            append_text(out, size, &used, temperature);
            append_text(out, size, &used, "C");
        }

        if (at != NULL) {
            append_text(out, size, &used, ", Last NTP Update ");
            append_text(out, size, &used, at);
        } else {
            append_text(out, size, &used, ", set before this restart");
        }
    } else if (temperature != NULL) {
        append_text(out, size, &used, ", board temp ");
        append_text(out, size, &used, temperature);
        append_text(out, size, &used, "C");
    }

    /* Terse: the sentence explaining what silence may mean is printed once
     * when it starts, by report_quiet(). Off by default - see QUIET_WARN_MS. */
    if (link_is_quiet()) {
        snprintf(scratch, sizeof(scratch), ", quiet %lds",
                 (long) seconds_since(quiet_since_ms()));
        append_text(out, size, &used, scratch);
    }
}

static __noinline void print_banner(void) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    printf("\n");
    printf("ncm_ntp - USB Ethernet, Dynamic IP address from the host, "
           "Pico board time set from NTP\n");
    printf("==========================================="
           "===========================================\n");
    printf("build         %s (%s), built %s %s\n",
           BUILD_UF2_VERSION, BUILD_GIT_HASH, __DATE__, __TIME__);
    printf("lib_pico_usb and lib_pico_ipv4, Pico SDK %s, %s, USB on core %u\n",
           PICO_SDK_VERSION_STRING,
           CHIP_NAME, usb_device_get_irq_core());
    printf("board         %s\n", board_id);
    printf("MAC           %02X:%02X:%02X:%02X:%02X:%02X"
           " (from the board's unique id)\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("IP            from DHCP; this build holds no address of its own\n");
    printf("NTP           %s, resolved through the lease's DNS server\n", NTP_SERVER_NAME);
#if HAS_POWMAN_TIMER
    if (lposc_hz == 0) {
        printf("lposc         no usable reading from the frequency counter\n");
    } else {
        printf("lposc         %lu Hz by frequency counter"
               " (%+ld ppm from nominal) - %s\n",
               (unsigned long) lposc_hz, (long) lposc_error_ppm(),
               TRIM_FROM_FREQUENCY_COUNTER ? "trimming from it"
                                           : "reported only, see the note in main.c");
    }

    printf("tick          %s%s\n",
           CLOCK_TICK_SOURCE_LPOSC ? "LPOSC" : "XOSC (the crystal, 30 ppm)",
           CLOCK_TICK_SOURCE_LPOSC
               ? " - trimmed from its own measured error, Esc-s shows it"
               : " - no trim needed or possible; see the note in main.c");
#endif

    printf("aon           %s timer, half the SNTP round trip added on\n", AON_TIMER_NAME);

    /* Printed every time, set or not. A time that survived a restart is
     * the answer to "did this work", and a timer that is stopped and
     * holding something implausible is the answer to "why not".
     *
     * How the board last restarted is printed beside it, because that is
     * what decides the timer's fate: a watchdog reboot is a warm reset and
     * the counter should carry through it, where the RUN pin - the reset
     * button - is a full system reset and clears it. Without knowing which
     * happened, a stopped timer says nothing. */
    printf("last restart  %s\n",
           watchdog_caused_reboot() ? "watchdog or software reboot (warm)"
                                    : "power-on or reset button (cold)");
    clock_report();

    printf("\nThe host has to be sharing or bridging its network with this\n");
    printf("interface, or nothing will answer the address request. See\n");
    printf("docs/HOST_SETUP.md. Expect tens of seconds before a time appears:\n");
    printf("the address is checked for duplicates before it is used.\n");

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
 * the host side which step failed. These lines show what actually arrived.
 *
 * Both counters at zero does not mean the host is uninterested. It asks
 * once per vendor id, product id and device version and caches the answer
 * in the registry under
 * HKLM\SYSTEM\CurrentControlSet\Control\usbflags\<vid><pid><bcdDevice>, in
 * a value named osvc; a cached "no" is never revisited, which is what
 * DEVICE_VERSION exists to get out of. Linux and macOS ignore the
 * mechanism entirely and should read zero throughout. */
static void print_ms_os_counters(void) {
    usb_ms_os_stats_t ms_os;

    usb_ms_os_get_stats(&ms_os);

    printf("ms os desc            %s\n",
           ms_os.available ? "offered" : "NOT OFFERED - no compatible id");
    printf("  0xEE string         %lu requests, %lu stalled\n",
           (unsigned long) ms_os.signature_requests, (unsigned long) ms_os.signature_stalls);
    printf("  compatible id       %lu requests, %u bytes last sent\n",
           (unsigned long) ms_os.compat_id_requests, ms_os.compat_id_bytes_sent);

    if (!ms_os.properties_available) {
        printf("  friendly name       not offered\n");

        return;
    }

    printf("  friendly name       offered on interface %u\n", ms_os.properties_interface);
    printf("  properties          %lu requests, %u bytes last sent\n",
           (unsigned long) ms_os.properties_requests, ms_os.properties_bytes_sent);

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

/* A dotted netmask as a prefix length. 255.255.255.0 is /24 to anyone who
 * reads these lines, and it fits beside the address instead of pushing the
 * rest of the lease onto a line of its own. */
static uint8_t netmask_prefix(ipv4_address_t netmask) {
    uint8_t length = 0;

    while (netmask & 0x80000000u) {
        length++;
        netmask <<= 1;
    }

    return length;
}

/* The lease, copied under the context's lock so that a renewal cannot
 * change it half way through the copy. False with no lease. */
static bool lease_copy(ipv4_dhcp_lease_t *lease) {
    bool bound;

    async_context_acquire_lock_blocking(ipv4_context());
    bound = ipv4_dhcp_bound();
    if (bound) {
        *lease = *ipv4_dhcp_lease();
    }
    async_context_release_lock(ipv4_context());

    return bound;
}

/* The whole lease as one string, with no leading label, so it reads the
 * same after "lease taken: " as it does in a column on the counters
 * screen - and so that it can go out in a single write. */
static __noinline void compose_lease(char *out, size_t size) {
    ipv4_dhcp_lease_t lease;
    char address[16];
    char gateway[16];
    char resolver[24];

    if (!lease_copy(&lease)) {
        snprintf(out, size, "none");
        return;
    }

    format_address(address, sizeof(address), lease.address);
    format_address(gateway, sizeof(gateway), lease.gateway);

    if (lease.dns_server != IPV4_ADDRESS_NONE) {
        format_address(resolver, sizeof(resolver), lease.dns_server);
    } else {
        snprintf(resolver, sizeof(resolver), "none in the lease");
    }

    snprintf(out, size, "%s/%u gateway %s dns %s", address, netmask_prefix(lease.netmask),
             gateway, resolver);
}

/* Which NTP server, where the last attempt got to and, if it failed, why.
 * An addressed device that never gets a time fails the same way whether
 * the lease carried no DNS server, the name did not resolve or the server
 * did not answer, and each has a different fix. */
static __noinline void print_ntp_server(void) {
    char address[16];
    const char *failure = ntp.failure;

    printf("ntp server            %s", NTP_SERVER_NAME);

    if (ntp.server != IPV4_ADDRESS_NONE) {
        printf(", resolved to %s", format_address(address, sizeof(address), ntp.server));
    }

    printf(", %s", ntp_state_name());

    if (ntp.state == NTP_FAILED && failure != NULL) {
        printf(": %s", failure);
    }

    printf("\n");
}

static void print_stack_counters(void) {
    const ipv4_counters_t *stack = ipv4_counters();

    printf("to / from stack       %lu / %lu\n", (unsigned long) stack->rx_frames,
           (unsigned long) stack->tx_frames);
    printf("transmit refused      %lu %s\n", (unsigned long) stack->tx_refused,
           stack->tx_refused == 0 ? "ok" : "!!");
}

static __noinline void print_link_counters(void) {
    char lease[96];

    printf("link                  %s\n", ipv4_link_up() ? "up" : "down");
    printf("frames in / out       %lu / %lu\n",
           (unsigned long) usb_ncm_frames_received(&net),
           (unsigned long) usb_ncm_frames_sent(&net));
    print_stack_counters();
    printf("frames filtered       %lu (host filter 0x%02X)\n",
           (unsigned long) usb_ncm_frames_filtered(&net), usb_ncm_packet_filter(&net));

    compose_lease(lease, sizeof(lease));
    printf("address               %s\n", lease);
}

static void print_silence_counters(void) {
    printf("last frame in         ");

    if (seconds_since(counters.last_frame_ms) < 0) {
        printf("never\n");
    } else {
        printf("%lds ago%s\n", (long) seconds_since(counters.last_frame_ms),
               link_is_quiet() ? "  <-- link has gone silent" : "");
    }

    printf("longest gap           %lus, ", (unsigned long) (counters.longest_gap_ms / 1000));

    if (QUIET_WARN_MS == 0) {
        printf("no silence warning (set QUIET_WARN_MS above that)\n");
    } else {
        printf("warning at %us\n", (unsigned) (QUIET_WARN_MS / 1000));
    }
}

static __noinline void print_ntp_counters(void) {
    char at[48];

    printf("sntp                  %lu requests, %lu updates, %lu skipped\n",
           (unsigned long) ntp.requests, (unsigned long) counters.time_updates,
           (unsigned long) counters.time_skipped);
    print_ntp_server();
    printf("last ntp update       ");

    if (ntp_update_time(at, sizeof(at)) == NULL) {
        printf("never on this run (the clock may predate it)\n");
    } else {
        printf("%s (%lds ago)\n", at,
               (long) seconds_since(counters.last_update_ms));
    }
}

#if HAS_POWMAN_TIMER
static void print_lposc_counters(void) {
    printf("lposc counter         ");

    if (lposc_hz == 0) {
        printf("no usable reading\n");
    } else {
        printf("%lu Hz (%+ld ppm from nominal)%s\n",
               (unsigned long) lposc_hz, (long) lposc_error_ppm(),
               TRIM_FROM_FREQUENCY_COUNTER ? ", trimmed from this"
                                           : ", reported only - not trusted");
    }

    printf("powman assumes        %lu Hz now", (unsigned long) assumed_lposc_hz());

    if (clock_assumed_at_start_hz != 0) {
        printf(", %lu Hz at start (%s)\n",
               (unsigned long) clock_assumed_at_start_hz,
               clock_assumed_at_start_hz == LPOSC_NOMINAL_HZ
                   ? "the reset default - this chip has no OTP calibration"
                   : "not the reset default - an OTP calibration is in use");
    } else {
        printf("\n");
    }
}

static __noinline void print_trim_counters(void) {
    char temperature[16];

    printf("closed-loop trim      ");

    if (clock_trims != 0) {
        format_centi_c(temperature, sizeof(temperature), clock_trim_centi_c);
        printf("%lu applied, last %+ld ppm at %sC -> %lu Hz\n",
               (unsigned long) clock_trims, (long) clock_trim_ppm, temperature,
               (unsigned long) clock_trim_to_hz);
    } else if (clock_trim_attempted) {
        printf("none needed yet - measured error under %u ppm\n", TRIM_MIN_PPM);
    } else {
        printf("waiting for a %us measurement\n", TRIM_WINDOW_S);
    }
}
#endif

static __noinline void print_clock_counters(void) {
    char temperature[16];
    int32_t ppm;
    uint32_t window_s;

    printf("clock                 ");
    clock_print();
    clock_report();

#if HAS_POWMAN_TIMER
    print_lposc_counters();
    print_trim_counters();
#endif

    format_centi_c(temperature, sizeof(temperature), temperature_centi_c());
    printf("chip die temperature  %sC (uncalibrated)\n", temperature);

    printf("clock vs systimer     ");

    if (drift_ppm(&ppm, &window_s)) {
        printf("%+ld ppm %s over %lus\n", (long) ppm,
               ppm >= 0 ? "fast" : "slow", (unsigned long) window_s);
    } else {
        printf("not enough elapsed time yet\n");
    }
}

static __noinline void print_counters(void) {
    char now[40];

    printf("\n");
    printf("stage                 %s\n", stage_name());
    printf("now                   %s\n", timestamp(now, sizeof(now)));
    print_link_counters();
    print_silence_counters();
    print_ntp_counters();
    print_clock_counters();
    print_ms_os_counters();

    printf("bus resets            %lu\n", (unsigned long) usb_device_get_stats()->bus_resets);
    printf("\n");
}

/* Printed when it has changed, and once a minute regardless.
 *
 * The heartbeat matters as much as the change. A line that appeared only
 * on change would leave a settled board silent indefinitely, and silence
 * from a console cannot be told from a board that has stopped - which is
 * the one thing a status line exists to rule out.
 *
 * Twelve minutes of a settled link used to be a hundred and fifty
 * identical lines. A log nobody reads to the end is not a diagnostic. */
static __noinline void print_status(void) {
    static char previous[200];
    static uint32_t last_printed_ms;
    char current[200];
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    bool changed;
    bool heartbeat_due;

    char temperature[16];

    /* Compared without the temperature, deliberately. At hundredths of a
     * degree the reading never repeats, so every line would count as
     * changed and the print-on-change this console is built around would
     * decay into printing every poll - which is the hundred and fifty
     * identical lines described above, with a different number on each.
     * The temperature is something every line carries, not a reason to
     * emit one. */
    compose_status(current, sizeof(current), NULL);

    changed = strcmp(current, previous) != 0;
    heartbeat_due = last_printed_ms == 0 ||
                    now_ms - last_printed_ms >= STATUS_HEARTBEAT_MS;

    if (!changed && !heartbeat_due) {
        return;
    }

    snprintf(previous, sizeof(previous), "%s", current);
    last_printed_ms = now_ms;

    /* Composed again, now with the reading. Safe to reuse current: the
     * comparison copy is already in previous. */
    format_centi_c(temperature, sizeof(temperature), temperature_centi_c());
    compose_status(current, sizeof(current), temperature);

    print_line(current);
}

/* The reply itself, which until now was never announced: the console said
 * it was asking and then the year silently changed from 1970 to the real
 * one. An exchange that succeeds deserves a line as much as one that does
 * not, and on later updates the adjustment is the interesting part. */
/* Temperature goes on this line because this is the line that carries the
 * rate, and a rate without a temperature cannot be acted on: the crystal's
 * frequency follows a cubic curve against temperature, so a few ppm of
 * measured drift may be the part's offset, which is correctable, or the
 * room cooling, which is not. Both ends of the window are reported for the
 * same reason - a single reading at the moment of the reply describes the
 * end of the interval, and an overnight window can span ten degrees.
 *
 * Read here rather than in the SNTP callback, a loop iteration earlier:
 * nothing measurable happens to a board's temperature in that time, and
 * the callback stays free of anything that is only wanted for reporting. */
static __noinline void report_ntp_update(void) {
    static int32_t previous_centi_c;
    static bool previous_known;
    int32_t centi_c = temperature_centi_c();
    char now_c[16];
    char then_c[16];
    int32_t ppm;

    ntp_update_pending = false;
    format_centi_c(now_c, sizeof(now_c), centi_c);

    if (ntp_first_update) {
        print_linef("ntp reply accepted: clock set, first time this run (%sC)",
                    now_c);
    } else if (ntp_drift_ppm(&ppm)) {
        format_centi_c(then_c, sizeof(then_c), previous_centi_c);
        print_linef("ntp reply accepted: clock adjusted by %+lldms "
                    "(%+ld ppm %s over %lus, %s to %sC)",
                    (long long) ntp_adjustment_ms, (long) ppm,
                    ppm >= 0 ? "fast" : "slow",
                    (unsigned long) (ntp_last_update_at - ntp_previous_update_at),
                    previous_known ? then_c : "?", now_c);
    } else {
        print_linef("ntp reply accepted: clock adjusted by %+lldms (%sC)",
                    (long long) ntp_adjustment_ms, now_c);
    }

    previous_centi_c = centi_c;
    previous_known = true;
}

/* Said once when the link falls silent, rather than on every status line.
 * The device is not told that a host has disabled its adapter, so this
 * reports the symptom and leaves the conclusion to whoever is reading. */
static void report_quiet(void) {
    quiet_reported = true;

    print_linef("%s for %lds - the host may have disabled the interface",
                counters.last_frame_ms != 0 ? "nothing received"
                                            : "nothing received since link up",
                (long) seconds_since(quiet_since_ms()));
}

/* Esc then one key, as in the cdc_serial example. Any other key closes it. */
static void handle_console_input(void) {
    static bool menu_open;
    static uint32_t menu_opened_ms;
    int c = usb_cdc_read_char(&console);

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
            print_line("rebooting (warm) - the clock should survive this");
            sleep_ms(50);           /* let the console drain */
            usb_device_reboot(false);   /* disconnects first, so the hub sees it go */
            break;

        default:
            break;
    }
}

static void report_link_change(void) {
    link_reported = true;

    print_linef("link %s%s", link_up ? "up" : "down",
                link_up ? " - asking the host's network for an address" : "");
}

static __noinline void report_lease(void) {
    lease_reported = true;

    char lease[96];

    compose_lease(lease, sizeof(lease));
    print_linef("lease taken: %s", lease);

    print_linef("asking %s for the time", NTP_SERVER_NAME);
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

static void on_device_configured(bool configured) {
    if (configured) {
        banner_pending = true;
    }
}

/* The hostname is what the device calls itself in its DHCP request, and is
 * what a router's client list and its DNS will show. Derived from the
 * board's unique id so that two of these on one network are
 * distinguishable, which a fixed name would not be.
 *
 * After usb_ncm_init() and before usb_device_init(). ipv4_usb_ncm_init()
 * installs the NCM callbacks itself, so usb_ncm_set_callbacks() must not be
 * called after it. The stack's async context runs on this core, core 0.
 * The DHCP client asks when the link comes up and again whenever it comes
 * back. */
static __noinline void network_start(void) {
    static char hostname[sizeof("pico-ncm-") + 2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES];
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    /* No address of its own: the lease decides address, netmask and
     * gateway, and until then the interface has none */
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

    if (!ipv4_usb_ncm_init(&net, &ipv4_config) || !ipv4_dhcp_start(&dhcp_config)) {
        panic("network start failed");
    }
}

/* Class instances register themselves, so the order here is the order of
 * the interfaces in the configuration descriptor */
static void usb_start(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID; see the note below */
        .product_id = 0x0007,
        .device_version = DEVICE_VERSION,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet (NTP)",

        .max_power_ma = 250,
    };
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const usb_cdc_config_t cdc_config = {
        .name = "ncm_ntp console",
    };
    static const usb_device_callbacks_t device_callbacks = {
        .configured = on_device_configured,
    };

    usb_cdc_init(&console, &cdc_config);
    usb_cdc_stdio_init(&console);
    usb_ncm_init(&net, &ncm_config);
    network_start();
    usb_device_set_callbacks(&device_callbacks);

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
#endif
}

#if HAS_POWMAN_TIMER

/* A trim from each window that is long enough to mean something
 * (TRIM_WINDOW_S), then a fresh window so the residual can be seen rather
 * than assumed. Trimming goes on for as long as the program runs.
 *
 * Only against LPOSC. With the crystal as the tick source this compares
 * two clocks derived from the same crystal, so it reads near zero by
 * construction and would measure nothing - which is itself the
 * confirmation that the source changed. NTP remains the only check on the
 * crystal itself, as it has to be: nothing on the chip is better than the
 * thing being measured. */
static void trim_from_drift_window(void) {
    int32_t ppm;
    uint32_t window_s;

    if (!CLOCK_TICK_SOURCE_LPOSC || !window.open
        || !drift_ppm(&ppm, &window_s) || window_s < TRIM_WINDOW_S) {
        return;
    }

    clock_trim_attempted = true;
    drift_report_ppm = ppm;
    drift_report_window_s = window_s;
    drift_report_centi_c = temperature_centi_c();
    drift_report_pending = true;

    if (clock_apply_trim(ppm)) {
        trim_report_pending = true;
    }

    /* A fresh window either way: after a trim to measure the residual, and
     * after a no-op so that a temperature change an hour from now is still
     * noticed. */
    window.open = false;
}

/* Printed before the trim line, because it is the reading the trim was
 * decided from. Every window, trim or not: the windows without a trim are
 * what say where the noise floor is, and a night of them against
 * temperature is the thermal coefficient of this board. */
static __noinline void report_drift(void) {
    char temperature[16];

    drift_report_pending = false;
    format_centi_c(temperature, sizeof(temperature), drift_report_centi_c);
    print_linef("clock drift %+ld ppm over %lus at %sC%s",
                (long) drift_report_ppm,
                (unsigned long) drift_report_window_s,
                temperature,
                (drift_report_ppm > -TRIM_MIN_PPM
                 && drift_report_ppm < TRIM_MIN_PPM)
                    ? " - inside the deadband, left alone" : "");
}

static __noinline void report_trim(void) {
    char temperature[16];

    trim_report_pending = false;
    format_centi_c(temperature, sizeof(temperature), clock_trim_centi_c);
    print_linef("clock trim %lu: %+ld ppm measured, powman told "
                "%lu Hz instead of %lu Hz, chip %sC",
                (unsigned long) clock_trims,
                (long) clock_trim_ppm,
                (unsigned long) clock_trim_to_hz,
                (unsigned long) clock_trim_from_hz,
                temperature);
}

#endif /* HAS_POWMAN_TIMER */

/* Everything the async context has recorded since the last pass */
static void report_events(void) {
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

#if HAS_POWMAN_TIMER
    if (drift_report_pending) {
        report_drift();
    }

    if (trim_report_pending) {
        report_trim();
    }
#endif

    if (ntp_update_pending) {
        report_ntp_update();
    }

    if (link_is_quiet() && !quiet_reported) {
        report_quiet();
    }
}

/* The console is for watching, and nothing on the network path depends on
 * it. Printing only while something is listening is what stops a USB
 * serial port with no reader from stalling the network - see the note at
 * the top of this file.
 *
 * There is no periodic clock line: every line of commentary begins with a
 * timestamp from the same clock, and Esc-t prints it on request. */
static void console_service(uint32_t now_ms) {
    static uint32_t next_status_ms;

    if (!usb_cdc_connected(&console)) {
        return;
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

#if HAS_POWMAN_TIMER
    /* Measured once, before anything else wants the frequency counter, and
     * before the clock can be started from it. Takes a few milliseconds. */
    lposc_hz = measure_lposc_hz();
#endif

    /* OPTIONAL: a POSIX time zone, which makes localtime() and its
     * relatives give local time instead of UTC. Left out deliberately - a
     * board that reports somebody else's time zone is worse than one that
     * reports UTC and says so. For Europe/London:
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

        /* DHCP, DNS and SNTP run by themselves in the stack's async
         * context. The clock is set here, from the answer they leave. */
        ntp_apply_answer();
        led_update(now_ms);

        /* Opened as soon as there is a clock to measure, which may be at
         * boot after a warm restart or an hour later on a host that was
         * slow to share its network */
        if (!window.open) {
            drift_window_open();
        }

#if HAS_POWMAN_TIMER
        trim_from_drift_window();
#endif

        console_service(now_ms);
    }
}

/*
 * The vendor and product id above, 1209:0007, is one of pid.codes' test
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
