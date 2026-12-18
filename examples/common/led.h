/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The board's status LED: an RGB LED where there is one (Pimoroni Tiny
 * 2350), else the default single LED.
 *
 *                      RGB         single
 *   LED_NO_LINK        red         off
 *   LED_NO_ADDRESS     yellow      off
 *   LED_READY          green       on
 *   LED_ACTIVITY       blue        off
 */

#ifndef EXAMPLES_LED_H
#define EXAMPLES_LED_H

typedef enum {
    LED_NO_LINK,
    LED_NO_ADDRESS,                     /* link up, DHCP not yet bound */
    LED_READY,
    LED_ACTIVITY,
} led_state_t;

void led_init(void);
void led_show(led_state_t state);

#endif
