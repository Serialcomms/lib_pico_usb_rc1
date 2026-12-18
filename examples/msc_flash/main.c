/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * msc_flash: a USB disk in the board's own flash, with a serial console.
 *
 * The disk is the top PICO_USB_MSC_FLASH_SIZE (512 KB) of flash below the
 * reserved sectors (usb_msc_flash.h), formatted FAT12 and labelled
 * RP2040-DISK or RP2350-DISK the first time it is found blank. It survives reboots and UF2 updates.
 *
 * The console is a CDC serial port; open it (minicom, PuTTY, screen) and
 * press a key:
 *
 *   d  disk       placement, state, command and flash counters
 *   b  board      chip, flash map, memory, firmware
 *   u  usb        device state and controller counters
 *   s  sync       write back the cache now
 *   e  eject      take the disk away from the host
 *   i  insert     give it back
 *   w  protect    write-protect the disk, or allow writes again
 *   F  format     empty FAT12 file system (asks first; eject happens first)
 *   r  reboot     orderly: the cache is written back before the device goes
 *   B  BOOTSEL    reboot into the USB bootloader
 *   h  help
 *
 * NO MAIN LOOP DUTY. The flash work - loading a sector for a write,
 * writing one back - is done by the mass storage driver's worker in a
 * low-priority interrupt (its default async context), woken from the USB
 * interrupt. The main loop here is only the console. Writing back disables
 * interrupts for the erase, tens of milliseconds.
 *
 * BUILD OPTIONS
 *
 *   -DUF2_VERSION=V01           suffix of the .uf2 copy, shown on the banner
 *   -DMSC_FLASH_SIZE=524288     disk size in bytes, a multiple of 4096
 *   -DMSC_FLASH_READ_ONLY=ON    start write-protected
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pico/version.h"
#include "hardware/clocks.h"

#include "usb_device.h"
#include "usb_cdc.h"
#include "usb_msc.h"
#include "usb_msc_flash.h"

#include "build_version.h"  /* BUILD_GIT_HASH, generated at build time */

#if PICO_RP2350
#define CHIP_NAME       "RP2350"
#else
#define CHIP_NAME       "RP2040"
#endif

#define LED_ACTIVITY_MS     50

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static usb_cdc_t serial;
static usb_msc_t msc;
static usb_msc_flash_t disk;

static struct {
    bool port_open;
    bool host_ejected;              /* last seen, for the console notice */
    bool format_armed;              /* F pressed, waiting for y */
    uint32_t blocks_seen;
    uint32_t activity_ms;
} app;

static uint32_t now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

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

static void led_update(uint32_t now) {
    const usb_msc_stats_t *stats = usb_msc_get_stats(&msc);
    uint32_t blocks = stats->blocks_read + stats->blocks_written;

    if (blocks != app.blocks_seen) {
        app.blocks_seen = blocks;
        app.activity_ms = now;
    }

    led_write(usb_msc_present(&msc) && now - app.activity_ms >= LED_ACTIVITY_MS);
}

/* ------------------------------------------------------------------------- */
/* Small formatting helpers                                                  */
/* ------------------------------------------------------------------------- */

static void print_row(const char *label, const char *value) {
    printf("  %-18s %s\r\n", label, value);
}

static void print_heading(const char *title) {
    printf("\r\n%s\r\n", title);
}

static void print_range(const char *label, uint32_t start, uint32_t end) {
    printf("  %-18s 0x%06lx - 0x%06lx  %4lu KB\r\n", label, (unsigned long) start, (unsigned long) end,
           (unsigned long) ((end - start) / 1024));
}

/* ------------------------------------------------------------------------- */
/* Disk                                                                      */
/* ------------------------------------------------------------------------- */

static const char *disk_state(void) {
    if (usb_msc_present(&msc)) {
        return "present";
    }
    if (usb_msc_ejected_by_host(&msc)) {
        return "ejected by the host";
    }
    return usb_msc_flash_size(&disk) == 0 ? "none: overlaps the program" : "ejected here";
}

static void print_disk_counters(void) {
    const usb_msc_stats_t *s = usb_msc_get_stats(&msc);
    const usb_msc_flash_stats_t *f = usb_msc_flash_get_stats(&disk);

    printf("  %-18s %lu, %lu failed, %lu phase errors, %lu resets\r\n", "commands", (unsigned long) s->commands,
           (unsigned long) s->failed, (unsigned long) s->phase_errors, (unsigned long) s->resets);
    printf("  %-18s %lu read, %lu written\r\n", "blocks", (unsigned long) s->blocks_read,
           (unsigned long) s->blocks_written);
    printf("  %-18s %lu: %lu unchanged, %lu without erase, %lu erased\r\n", "write-backs",
           (unsigned long) f->write_backs, (unsigned long) f->unchanged, (unsigned long) f->program_only,
           (unsigned long) f->erases);
    printf("  %-18s %lu pages programmed, %lu sectors loaded, %lu errors\r\n", "flash",
           (unsigned long) f->pages_programmed, (unsigned long) f->loads, (unsigned long) f->write_errors);
}

static void print_disk(void) {
    uint32_t offset = usb_msc_flash_offset(&disk);
    uint32_t size = usb_msc_flash_size(&disk);

    print_heading("disk");
    print_row("state", disk_state());
    print_row("write protect", usb_msc_read_only(&msc) ? "on: the host can only read" : "off");
    if (size != 0) {
        print_range("flash", offset, offset + size);
        printf("  %-18s %lu blocks of %u bytes, FAT12 label %s%s\r\n", "size",
               (unsigned long) (size / USB_MSC_BLOCK_SIZE), USB_MSC_BLOCK_SIZE, PICO_USB_MSC_FLASH_LABEL,
               usb_msc_flash_was_formatted(&disk) ? " (formatted this boot)" : "");
    }
    printf("  %-18s %u ms idle\r\n", "write-back after", PICO_USB_MSC_IDLE_FLUSH_MS);
    print_disk_counters();
}

/* ------------------------------------------------------------------------- */
/* Board                                                                     */
/* ------------------------------------------------------------------------- */

extern char __flash_binary_start;
extern char __flash_binary_end;
extern char __data_start__;
extern char __bss_end__;

static void print_flash_map(void) {
    uint32_t program_end = (uint32_t) (&__flash_binary_end - &__flash_binary_start);
    uint32_t disk_start = usb_msc_flash_offset(&disk);
    uint32_t disk_end = disk_start + usb_msc_flash_size(&disk);

    print_range("program", 0, program_end);
    if (usb_msc_flash_size(&disk) != 0) {
        print_range("free", program_end, disk_start);
        print_range("disk", disk_start, disk_end);
        print_range("reserved", disk_end, PICO_FLASH_SIZE_BYTES);
    }
}

static void print_board(void) {
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    char text[64];

    pico_get_unique_board_id_string(board_id, sizeof board_id);

    print_heading("board");
    print_row("board", PICO_BOARD);
    snprintf(text, sizeof text, "%s, %lu MHz, %lu KB flash", CHIP_NAME,
             (unsigned long) (clock_get_hz(clk_sys) / 1000000), (unsigned long) (PICO_FLASH_SIZE_BYTES / 1024));
    print_row("chip", text);
    print_row("unique id", board_id);
    print_flash_map();
    printf("  %-18s %lu bytes\r\n", "RAM, static", (unsigned long) (&__bss_end__ - &__data_start__));
    snprintf(text, sizeof text, "%s (%s), SDK %s", UF2_VERSION, BUILD_GIT_HASH, PICO_SDK_VERSION_STRING);
    print_row("firmware", text);
}

/* ------------------------------------------------------------------------- */
/* USB                                                                       */
/* ------------------------------------------------------------------------- */

static void print_usb(void) {
    const usb_device_stats_t *stats = usb_device_get_stats();

    print_heading("usb");
    printf("  %-18s %s, address %u\r\n", "device", usb_device_is_configured() ? "configured" : "not configured",
           usb_device_get_address());
    printf("  %-18s %lu bus resets, %lu suspends, %lu setup packets, %lu stalls\r\n", "controller",
           (unsigned long) stats->bus_resets, (unsigned long) stats->suspends,
           (unsigned long) stats->setup_packets, (unsigned long) stats->stalls);
}

/* ------------------------------------------------------------------------- */
/* Disk actions                                                              */
/* ------------------------------------------------------------------------- */

/* read_only: the build's PICO_USB_MSC_FLASH_READ_ONLY at start-up, the
 * setting it had when ejected afterwards */
static void insert_disk(bool read_only) {
    usb_msc_medium_t medium;

    usb_msc_flash_medium(&disk, &medium);
    medium.read_only = read_only;
    usb_msc_insert(&msc, &medium);
    app.host_ejected = false;
}

static void sync_disk(void) {
    printf("\r\nwrite-back: %s\r\n", usb_msc_sync(&msc) ? "done" : "FAILED");
}

static void eject_disk(void) {
    printf("\r\nejecting: %s\r\n", usb_msc_eject(&msc) ? "written back, the host sees no disk"
                                                       : "write-back FAILED, the host sees no disk");
}

static void insert_disk_again(void) {
    if (usb_msc_flash_size(&disk) == 0) {
        printf("\r\nno disk: it overlaps the program\r\n");
        return;
    }
    insert_disk(usb_msc_read_only(&msc));
    printf("\r\ninserted: the host is told the medium changed\r\n");
}

/* The host re-reads the write-protect bit when told the medium changed;
 * a file system it has mounted for writing should be unmounted first */
static void toggle_write_protect(void) {
    bool protect = !usb_msc_read_only(&msc);
    bool written = usb_msc_set_read_only(&msc, protect);

    printf("\r\nwrite protect %s%s\r\n", protect ? "on" : "off", written ? "" : " (write-back FAILED)");
}

static void arm_format(void) {
    app.format_armed = true;
    printf("\r\nformat: unmount the disk on the host first. Everything on it goes. Press y to go on.\r\n");
}

static void format_disk(void) {
    app.format_armed = false;
    usb_msc_eject(&msc);
    printf("\r\nformatting: %s\r\n", usb_msc_flash_format(&disk) ? "done" : "FAILED");
    insert_disk(usb_msc_read_only(&msc));
}

/* Configured, the orderly disconnect finishes the command in progress and
 * writes the cache back. The sync first covers a device with no host. */
static void reboot(bool to_bootsel) {
    printf("\r\n%s\r\n", to_bootsel ? "rebooting to BOOTSEL" : "rebooting");
    usb_cdc_write_flush(&serial, 100);
    usb_msc_sync(&msc);
    usb_device_reboot(to_bootsel);
}

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

static void print_help(void) {
    printf("\r\n[d] disk  [b] board  [u] usb  [s] sync  [e] eject  [i] insert  [w] write protect  "
           "[F] format  [r] reboot  [B] BOOTSEL  [h] help\r\n");
}

static void print_banner(void) {
    printf("\r\nmsc_flash %s (%s) on %s %s\r\n", UF2_VERSION, BUILD_GIT_HASH, PICO_BOARD, CHIP_NAME);
    print_disk();
    print_help();
}

static void handle_key(int key) {
    if (app.format_armed) {
        if (key == 'y') {
            format_disk();
        } else {
            app.format_armed = false;
            printf("\r\nformat cancelled\r\n");
        }
        return;
    }

    switch (key) {
        case 'd': print_disk(); break;
        case 'b': print_board(); break;
        case 'u': print_usb(); break;
        case 's': sync_disk(); break;
        case 'e': eject_disk(); break;
        case 'i': insert_disk_again(); break;
        case 'w': toggle_write_protect(); break;
        case 'F': arm_format(); break;
        case 'r': reboot(false); break;
        case 'B': reboot(true); break;
        case '\r': case '\n': break;
        default: print_help(); break;
    }
}

/* Says when the host ejects the disk or gets it back. A local insert
 * clears host_ejected itself, so it is not reported twice. */
static void report_host_eject(void) {
    bool ejected = usb_msc_ejected_by_host(&msc);

    if (ejected == app.host_ejected) {
        return;
    }
    app.host_ejected = ejected;

    if (ejected) {
        printf("\r\nthe host ejected the disk: 'i' puts it back\r\n");
    } else if (usb_msc_present(&msc)) {
        printf("\r\nthe disk is back with the host\r\n");
    }
}

/* Opening the port shows the banner */
static void console_poll(void) {
    bool open = usb_cdc_connected(&serial);
    int key;

    if (open && !app.port_open) {
        print_banner();
    }
    app.port_open = open;

    while ((key = usb_cdc_read_char(&serial)) >= 0) {
        handle_key(key);
    }
    report_host_eject();
}

/* ------------------------------------------------------------------------- */
/* Start-up                                                                  */
/* ------------------------------------------------------------------------- */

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
        panic("msc_flash: no async context (no free user IRQ?)");
    }

    /* Before usb_device_init(): a blank disk is formatted here */
    if (usb_msc_flash_init(&disk)) {
        insert_disk(PICO_USB_MSC_FLASH_READ_ONLY);
    }
}

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID: not for shipping */
        .product_id = 0x0003,
        .device_version = DEVICE_VERSION,
        .manufacturer = "Serialcomms",
        .product = "Pico flash disk",
        .max_power_ma = 100,
    };

    led_init();

    usb_cdc_init(&serial, NULL);
    usb_cdc_stdio_init(&serial);
    storage_start();
    usb_device_init(&device_config);

    while (true) {
        console_poll();
        led_update(now_ms());
    }
}
