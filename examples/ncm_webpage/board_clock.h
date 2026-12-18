/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The board's wall clock: the always-on timer (RTC on RP2040, POWMAN timer
 * on RP2350), set from SNTP.
 *
 * Every call is made from the IP stack's async context, so none can
 * interrupt another and there is no lock.
 */

#ifndef NCM_WEBPAGE_BOARD_CLOCK_H
#define NCM_WEBPAGE_BOARD_CLOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BOARD_CLOCK_TEXT_BYTES          40

/* Asked of the hardware each time: on RP2350 the timer runs on through a
 * reset that clears RAM, so a flag here would be wrong after one */
bool board_clock_is_running(void);

/* Start the clock, or correct it */
void board_clock_set(uint32_t unix_seconds, uint16_t milliseconds);

/* False if the clock is not running */
bool board_clock_read(uint32_t *unix_seconds);

/* "UTC Wed 16 Dec 2026 14:11:33" */
void board_clock_format(uint32_t unix_seconds, char *text, size_t size);

/* "14:11:33" */
void board_clock_format_time_of_day(uint32_t unix_seconds, char *text, size_t size);

/* What the last board_clock_set() did. Zero and false before the first. */
uint32_t board_clock_updates(void);
uint32_t board_clock_last_set_at(void);         /* unix seconds; 0: not on this run */
uint32_t board_clock_last_set_ms(void);         /* since boot */
bool board_clock_last_set_was_correction(void); /* false: it started the clock */
int32_t board_clock_last_correction_ms(void);

#endif /* NCM_WEBPAGE_BOARD_CLOCK_H */
