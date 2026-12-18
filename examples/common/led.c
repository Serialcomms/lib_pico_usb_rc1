/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "pico/stdlib.h"

#include "led.h"

#if defined(TINY2350_LED_R_PIN)

/* Common anode: a low output lights the colour */
#define RGB_LED_ACTIVE_LOW              1
#define RGB_LED_RED_PIN                 TINY2350_LED_R_PIN
#define RGB_LED_GREEN_PIN               TINY2350_LED_G_PIN
#define RGB_LED_BLUE_PIN                TINY2350_LED_B_PIN

#elif defined(TINY2040_LED_R_PIN)

/* Common anode, as the Tiny 2350 */
#define RGB_LED_ACTIVE_LOW              1
#define RGB_LED_RED_PIN                 TINY2040_LED_R_PIN
#define RGB_LED_GREEN_PIN               TINY2040_LED_G_PIN
#define RGB_LED_BLUE_PIN                TINY2040_LED_B_PIN

#endif

#if defined(RGB_LED_RED_PIN)

static void colour_pin_init(uint pin) {
    gpio_init(pin);
    gpio_set_dir(pin, GPIO_OUT);

    if (RGB_LED_ACTIVE_LOW) {
        gpio_set_outover(pin, GPIO_OVERRIDE_INVERT);
    }
}

void led_init(void) {
    colour_pin_init(RGB_LED_RED_PIN);
    colour_pin_init(RGB_LED_GREEN_PIN);
    colour_pin_init(RGB_LED_BLUE_PIN);
    led_show(LED_NO_LINK);
}

void led_show(led_state_t state) {
    gpio_put(RGB_LED_RED_PIN, state == LED_NO_LINK || state == LED_NO_ADDRESS);
    gpio_put(RGB_LED_GREEN_PIN, state == LED_READY || state == LED_NO_ADDRESS);
    gpio_put(RGB_LED_BLUE_PIN, state == LED_ACTIVITY);
}

#elif defined(PICO_DEFAULT_LED_PIN)

void led_init(void) {
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#if defined(PICO_DEFAULT_LED_PIN_INVERTED) && PICO_DEFAULT_LED_PIN_INVERTED
    gpio_set_outover(PICO_DEFAULT_LED_PIN, GPIO_OVERRIDE_INVERT);
#endif
}

void led_show(led_state_t state) {
    gpio_put(PICO_DEFAULT_LED_PIN, state == LED_READY);
}

#else

/* No GPIO LED: the Pico W's is behind the wireless chip */
void led_init(void) {
}

void led_show(led_state_t state) {
    (void) state;
}

#endif
