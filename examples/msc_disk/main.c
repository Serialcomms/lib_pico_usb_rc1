/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * msc_disk: a USB disk in the board's own flash, and nothing else.
 *
 * The same disk as msc_flash - the top PICO_USB_MSC_FLASH_SIZE (512 KB) of
 * flash below the reserved sectors (usb_msc_flash.h), formatted FAT12 and
 * labelled RP2040-DISK or RP2350-DISK the first time it is found blank -
 * without its serial
 * console, so the device presents one mass storage interface. It survives
 * reboots and UF2 updates, and msc_flash and msc_disk find the same files.
 *
 * The LED is on while the host has the disk, and goes off for a moment on
 * each transfer.
 *
 * NO MAIN LOOP DUTY. The flash work - loading a sector for a write,
 * writing one back - is done by the mass storage driver's worker in a
 * low-priority interrupt (its default async context), woken from the USB
 * interrupt. The main loop here only drives the LED. Writing back disables
 * interrupts for the erase, tens of milliseconds.
 *
 * BUILD OPTIONS
 *
 *   -DMSC_FLASH_SIZE=524288     disk size in bytes, a multiple of 4096
 *   -DMSC_FLASH_READ_ONLY=ON    write-protected
 */

#include "pico/stdlib.h"
#include "pico/unique_id.h"

#include "usb_device.h"
#include "usb_msc.h"
#include "usb_msc_flash.h"

#define LED_ACTIVITY_MS     50

static usb_msc_t msc;
static usb_msc_flash_t disk;

/* ------------------------------------------------------------------------- */
/* LED: on while the disk is present, off for a moment on each transfer      */
/* ------------------------------------------------------------------------- */

static void led_write(bool on) {
#if defined(PICO_DEFAULT_LED_PIN)
#if defined(PICO_DEFAULT_LED_PIN_INVERTED) && PICO_DEFAULT_LED_PIN_INVERTED
    gpio_put(PICO_DEFAULT_LED_PIN, !on);
#else
    gpio_put(PICO_DEFAULT_LED_PIN, on);
#endif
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

/* Blocks moved since the last call, as one count */
static bool disk_was_busy(void) {
    static uint32_t blocks_seen;
    const usb_msc_stats_t *stats = usb_msc_get_stats(&msc);
    uint32_t blocks = stats->blocks_read + stats->blocks_written;
    bool busy = blocks != blocks_seen;

    blocks_seen = blocks;

    return busy;
}

static void led_update(void) {
    static uint32_t activity_ms;
    uint32_t now = to_ms_since_boot(get_absolute_time());

    if (disk_was_busy()) {
        activity_ms = now;
    }

    led_write(usb_msc_present(&msc) && now - activity_ms >= LED_ACTIVITY_MS);
}

/* ------------------------------------------------------------------------- */
/* Start-up                                                                  */
/* ------------------------------------------------------------------------- */

static void insert_disk(void) {
    usb_msc_medium_t medium;

    usb_msc_flash_medium(&disk, &medium);
    medium.read_only = PICO_USB_MSC_FLASH_READ_ONLY;
    usb_msc_insert(&msc, &medium);
}

/* No disk if it would overlap the program: the host then sees a drive with
 * no medium in it */
static void storage_start(void) {
    static char serial_number[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    static const usb_msc_config_t msc_config = {
        .name = "Pico flash disk",
        .vendor = "RPi",
        .product = "Pico flash disk",
        .revision = "1.0",
        .serial = serial_number,
    };

    pico_get_unique_board_id_string(serial_number, sizeof serial_number);
    if (!usb_msc_init(&msc, &msc_config)) {
        panic("msc_disk: no async context (no free user IRQ?)");
    }

    /* Before usb_device_init(): a blank disk is formatted here */
    if (usb_msc_flash_init(&disk)) {
        insert_disk();
    }
}

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID: not for shipping */
        .product_id = 0x000F,
        .device_version = DEVICE_VERSION,
        .manufacturer = "Serialcomms",
        .product = "Pico flash disk",
        .max_power_ma = 100,
    };

    led_init();
    storage_start();
    usb_device_init(&device_config);

    while (true) {
        led_update();
        sleep_ms(5);
    }
}
