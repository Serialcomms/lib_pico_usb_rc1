/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <stdio.h>
#include <time.h>

#include "pico/stdlib.h"
#include "pico/aon_timer.h"

#if HAS_POWMAN_TIMER
#include "hardware/powman.h"
#endif

#include "board_clock.h"

#define SECONDS_PER_DAY                 86400u
#define CORRECTION_LIMIT_SECONDS        1000000

static struct {
    uint32_t updates;
    uint32_t last_set_at;
    uint32_t last_set_ms;
    bool was_correction;
    int32_t correction_ms;
} clock_state;

bool board_clock_is_running(void) {
    return aon_timer_is_running();
}

/* aon_timer_start() ticks the POWMAN timer from the crystal, which stops
 * with the switched core. The low-power oscillator is less accurate and is
 * in the always-on domain. */
static void start_timer(const struct timespec *now) {
#if HAS_POWMAN_TIMER
    powman_timer_set_1khz_tick_source_lposc();
    powman_timer_set_ms(timespec_to_ms(now));
    powman_timer_start();
#else
    aon_timer_start(now);
#endif
}

static int32_t clamped_ms_between(const struct timespec *from, const struct timespec *to) {
    int64_t seconds = (int64_t) to->tv_sec - (int64_t) from->tv_sec;

    if (seconds > CORRECTION_LIMIT_SECONDS || seconds < -CORRECTION_LIMIT_SECONDS) {
        return seconds > 0 ? INT32_MAX : INT32_MIN;
    }

    return (int32_t) (seconds * 1000 + (to->tv_nsec - from->tv_nsec) / 1000000);
}

/* The size of a correction is the timer's drift since the one before */
static void correct_timer(const struct timespec *now) {
    struct timespec before;

    aon_timer_get_time(&before);
    aon_timer_set_time(now);

    clock_state.correction_ms = clamped_ms_between(&before, now);
}

void board_clock_set(uint32_t unix_seconds, uint16_t milliseconds) {
    struct timespec now = {
        .tv_sec = (time_t) unix_seconds,
        .tv_nsec = (long) milliseconds * 1000000,
    };

    clock_state.was_correction = board_clock_is_running();

    if (clock_state.was_correction) {
        correct_timer(&now);
    } else {
        start_timer(&now);
    }

    clock_state.updates++;
    clock_state.last_set_at = unix_seconds;
    clock_state.last_set_ms = to_ms_since_boot(get_absolute_time());
}

bool board_clock_read(uint32_t *unix_seconds) {
    struct timespec now;

    if (!board_clock_is_running() || !aon_timer_get_time(&now)) {
        return false;
    }

    *unix_seconds = (uint32_t) now.tv_sec;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Formatting, without the C library's time zone machinery                   */
/* ------------------------------------------------------------------------- */

typedef struct {
    unsigned year;
    unsigned month;                     /* 1 to 12 */
    unsigned day;
} civil_date_t;

/* Days since 1970-01-01 to a date of the Gregorian calendar: the era of
 * 400 years, the year within it counted from 1 March, the day within that */
static civil_date_t date_from_days(uint32_t days) {
    uint32_t shifted = days + 719468u;                  /* from 0000-03-01 */
    uint32_t era = shifted / 146097u;
    uint32_t day_of_era = shifted % 146097u;
    uint32_t year_of_era = (day_of_era - day_of_era / 1460u + day_of_era / 36524u - day_of_era / 146096u) / 365u;
    uint32_t day_of_year = day_of_era - (365u * year_of_era + year_of_era / 4u - year_of_era / 100u);
    uint32_t month_from_march = (5u * day_of_year + 2u) / 153u;
    unsigned month = month_from_march < 10u ? month_from_march + 3u : month_from_march - 9u;

    return (civil_date_t) {
        .year = (unsigned) (era * 400u + year_of_era + (month <= 2u ? 1u : 0u)),
        .month = month,
        .day = (unsigned) (day_of_year - (153u * month_from_march + 2u) / 5u + 1u),
    };
}

/* 1970-01-01 was a Thursday */
static const char *weekday_name(uint32_t days) {
    static const char *const names[] = { "Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed" };

    return names[days % 7u];
}

static const char *month_name(unsigned month) {
    static const char *const names[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };

    return names[month - 1u];
}

void board_clock_format_time_of_day(uint32_t unix_seconds, char *text, size_t size) {
    uint32_t second_of_day = unix_seconds % SECONDS_PER_DAY;

    snprintf(text, size, "%02u:%02u:%02u", (unsigned) (second_of_day / 3600u),
             (unsigned) (second_of_day / 60u % 60u), (unsigned) (second_of_day % 60u));
}

void board_clock_format(uint32_t unix_seconds, char *text, size_t size) {
    uint32_t days = unix_seconds / SECONDS_PER_DAY;
    civil_date_t date = date_from_days(days);
    char time_of_day[12];

    board_clock_format_time_of_day(unix_seconds, time_of_day, sizeof(time_of_day));
    snprintf(text, size, "UTC %s %02u %s %04u %s", weekday_name(days), date.day, month_name(date.month), date.year,
             time_of_day);
}

/* ------------------------------------------------------------------------- */

uint32_t board_clock_updates(void) {
    return clock_state.updates;
}

uint32_t board_clock_last_set_at(void) {
    return clock_state.last_set_at;
}

uint32_t board_clock_last_set_ms(void) {
    return clock_state.last_set_ms;
}

bool board_clock_last_set_was_correction(void) {
    return clock_state.was_correction;
}

int32_t board_clock_last_correction_ms(void) {
    return clock_state.correction_ms;
}
