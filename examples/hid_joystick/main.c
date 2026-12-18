/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * hid_joystick: a USB HID joystick using lib_pico_usb instead of TinyUSB.
 *
 * The device appears as a 4-axis, 16-button joystick. With nothing wired
 * up it demonstrates itself: the X/Y axes trace a circle, Z and Rz sweep
 * up and down, and one button after another is pressed. A 10 ms repeating
 * timer builds each report and hands it to the stack; the host collects it
 * at the next poll. The main loop only blinks the LED.
 *
 * Try it with:
 *   Windows  "Set up USB game controllers" (joy.cpl)
 *   Linux    jstest-gtk, or evtest
 *   macOS    any gamepad tester
 */

#include <string.h>

#include "pico/stdlib.h"
#include "hardware/sync.h"

#include "usb_device.h"
#include "usb_hid.h"

#define REPORT_INTERVAL_MS      10

/* ------------------------------------------------------------------------- */
/* Report                                                                    */
/* ------------------------------------------------------------------------- */

typedef struct __attribute__((packed)) {
    int8_t x;
    int8_t y;
    int8_t z;
    int8_t rz;
    uint16_t buttons;
} joystick_report_t;

static const uint8_t joystick_report_descriptor[] = {
    0x05, 0x01,                     /* Usage Page (Generic Desktop) */
    0x09, 0x04,                     /* Usage (Joystick) */
    0xA1, 0x01,                     /* Collection (Application) */
    0x09, 0x01,                     /*   Usage (Pointer) */
    0xA1, 0x00,                     /*   Collection (Physical) */
    0x09, 0x30,                     /*     Usage (X) */
    0x09, 0x31,                     /*     Usage (Y) */
    0x09, 0x32,                     /*     Usage (Z) */
    0x09, 0x35,                     /*     Usage (Rz) */
    0x15, 0x81,                     /*     Logical Minimum (-127) */
    0x25, 0x7F,                     /*     Logical Maximum (127) */
    0x75, 0x08,                     /*     Report Size (8) */
    0x95, 0x04,                     /*     Report Count (4) */
    0x81, 0x02,                     /*     Input (Data, Variable, Absolute) */
    0xC0,                           /*   End Collection */
    0x05, 0x09,                     /*   Usage Page (Button) */
    0x19, 0x01,                     /*   Usage Minimum (Button 1) */
    0x29, 0x10,                     /*   Usage Maximum (Button 16) */
    0x15, 0x00,                     /*   Logical Minimum (0) */
    0x25, 0x01,                     /*   Logical Maximum (1) */
    0x75, 0x01,                     /*   Report Size (1) */
    0x95, 0x10,                     /*   Report Count (16) */
    0x81, 0x02,                     /*   Input (Data, Variable, Absolute) */
    0xC0,                           /* End Collection */
};

static usb_hid_t joystick;
static joystick_report_t current_report;

/* ------------------------------------------------------------------------- */
/* Demo motion                                                               */
/* ------------------------------------------------------------------------- */

/* Quarter sine wave, 0..90 degrees in 32 steps, scaled to 127 */
static const int8_t quarter_sine[33] = {
    0, 6, 12, 19, 25, 31, 37, 43, 49, 54, 60, 65, 71, 76, 81, 85, 90,
    94, 98, 102, 106, 109, 112, 115, 117, 120, 122, 123, 125, 126, 127, 127, 127,
};

/* sin() over a 128 step circle, no floating point needed */
static int8_t sine_128(uint8_t step) {
    uint8_t quadrant = (uint8_t) ((step >> 5) & 3);
    uint8_t index = (uint8_t) (step & 31);
    int8_t value;

    if (quadrant & 1) {
        index = (uint8_t) (32 - index);
    }

    value = quarter_sine[index];

    return (quadrant & 2) ? (int8_t) -value : value;
}

static void build_next_report(joystick_report_t *report) {
    static uint8_t step;
    static uint8_t sweep;
    static uint8_t button;
    static uint8_t button_hold;

    step++;

    /* X/Y: a circle, one revolution every 128 reports (1.28 s) */
    report->x = sine_128((uint8_t) (step + 32));     /* cosine */
    report->y = sine_128(step);

    /* Z: slow triangle wave; Rz: the opposite */
    if ((step & 3) == 0) {
        sweep++;
    }
    report->z = (int8_t) ((sweep & 0x80) ? (127 - (sweep & 0x7F)) : (sweep & 0x7F));
    report->rz = (int8_t) -report->z;

    /* Buttons: press each one for 0.5 s in turn */
    if (++button_hold >= 50) {
        button_hold = 0;
        button = (uint8_t) ((button + 1) & 15);
    }
    report->buttons = (uint16_t) (1u << button);
}

/* ------------------------------------------------------------------------- */
/* USB callbacks (interrupt context)                                         */
/* ------------------------------------------------------------------------- */

/* Some hosts ask for the current state with GET_REPORT before polling */
static uint16_t on_get_report(usb_hid_t *hid, uint8_t report_id, uint8_t report_type, uint8_t *buf, uint16_t max_len) {
    (void) hid;
    (void) report_id;
    if (report_type != USB_HID_REPORT_TYPE_INPUT || max_len < sizeof(current_report)) {
        return 0;
    }

    memcpy(buf, &current_report, sizeof(current_report));

    return sizeof(current_report);
}

static void on_configured(bool configured) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_put(PICO_DEFAULT_LED_PIN, configured);
#endif
}

/* ------------------------------------------------------------------------- */
/* Timer                                                                     */
/* ------------------------------------------------------------------------- */

/* Runs in the timer interrupt every 10 ms. If the host has not collected
 * the previous report yet (it polls every 10 ms too, so this is rare) the
 * new one is skipped rather than queued. */
static bool report_timer_callback(repeating_timer_t *timer) {
    (void) timer;
    if (!usb_hid_ready(&joystick)) {
        return true;
    }

    build_next_report(&current_report);
    usb_hid_send_report(&joystick, 0, &current_report, sizeof(current_report));

    return true;
}

/* ------------------------------------------------------------------------- */
/* Main                                                                      */
/* ------------------------------------------------------------------------- */

static void usb_init(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,            /* test PID: not for shipping */
        .product_id = 0x0002,
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = "lib_pico_usb joystick",
        .max_power_ma = 100,
    };
    static const usb_device_callbacks_t device_callbacks = {
        .configured = on_configured,
    };
    static const usb_hid_config_t hid_config = {
        .report_descriptor = joystick_report_descriptor,
        .report_descriptor_length = sizeof(joystick_report_descriptor),
        .name = "Joystick",
        .poll_interval_ms = REPORT_INTERVAL_MS,
        .in_packet_size = sizeof(joystick_report_t),
    };
    static const usb_hid_callbacks_t hid_callbacks = {
        .get_report = on_get_report,
    };

    usb_hid_init(&joystick, &hid_config);
    usb_hid_set_callbacks(&joystick, &hid_callbacks);

    usb_device_set_callbacks(&device_callbacks);
    usb_device_init(&device_config);
}

int main(void) {
    repeating_timer_t report_timer;

#if defined(PICO_DEFAULT_LED_PIN)
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#endif

    usb_init();

    add_repeating_timer_ms(-REPORT_INTERVAL_MS, report_timer_callback, NULL, &report_timer);

    for (;;) {
        /* Reports come from the timer interrupt, USB from the USB interrupt */
        __wfi();
    }
}
