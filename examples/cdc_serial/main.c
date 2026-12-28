/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * cdc_serial: a USB serial port using lib_pico_usb instead of TinyUSB.
 *
 * Open the port with any terminal program (115200 or anything else; the
 * baud rate is only reported, not used). Typed characters are echoed from
 * the USB interrupt, a status line is printed every few seconds from the
 * main loop through the SDK's stdio (printf), and a small menu shows what
 * the library is doing. Press Esc to open it, then one key:
 *
 *   s  USB statistics table c  current line coding  l  toggle the LED
 *   d  toggle DCD           r  toggle DSR           b  reboot to BOOTSEL
 *
 * Esc again, any other key, or waiting about ten seconds closes the menu.
 * Outside the menu every key is simply echoed. Keys only count when typed
 * one at a time (a USB packet holding a single byte), so pasted text never
 * opens the menu or picks from it, and arrow or function keys (which send
 * Esc followed by more bytes in one packet) do not open it either.
 *
 * DCD and DSR are sent to the host in SERIAL_STATE notifications whenever
 * the port is open, so a terminal's modem-line indicators follow them.
 * A line break sent by the terminal (CoolTerm: Ctrl-B; Minicom: Ctrl-A F)
 * is reported with how long it lasted.
 *
 * Build with -DUSB_IRQ_CORE=1 to service USB on core 1 while main() stays
 * on core 0; the banner and the statistics table show which core it is.
 *
 * The statistics table starts with how this build was configured (single
 * or double buffered bulk endpoints, E15 workaround, USB core), so results
 * from two builds can be told apart at a glance. Counters that should stay at zero
 * are marked "ok" or "!!".
 *
 * Configure with -DCDC_BOOTSEL_ON_1200_BAUD=1 and opening the
 * port at 1200 baud then closing it also reboots to BOOTSEL (the Arduino /
 * Pico SDK convention), so "picotool load -f" works without the button.
 */

#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pico/version.h"

#include "usb_device.h"
#include "usb_cdc.h"

#include "build_version.h"          /* BUILD_GIT_HASH, generated at build time */

#if USB_IRQ_CORE == 1
#include "usb_multicore.h"
#endif

#if defined(PICO_RP2350)
#define CHIP_NAME "RP2350"
#else
#define CHIP_NAME "RP2040"
#endif

#define STATUS_INTERVAL_MS      5000

#define BUFFERING_NAME(double_buffered)  ((double_buffered) ? "double" : "single")

static usb_cdc_t serial;

static volatile bool banner_pending;
static volatile bool reboot_pending;
static volatile uint32_t bytes_echoed;

/* Modem lines we report to the host while the port is open */
static volatile uint8_t modem_lines = USB_CDC_SERIAL_STATE_DCD | USB_CDC_SERIAL_STATE_DSR;

/* Line break from the host: recorded in the interrupt, printed by main */
#define BREAK_UNTIL_CLEARED     0xFFFF

static volatile uint32_t breaks_received;
static volatile uint32_t break_start_ms;
static volatile bool break_on_pending;
static volatile bool break_off_pending;
static volatile uint32_t break_off_duration_ms;
static volatile bool break_timed_pending;
static volatile uint16_t break_timed_ms;

/* ------------------------------------------------------------------------- */
/* LED                                                                       */
/* ------------------------------------------------------------------------- */

static void led_init(void) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#endif
}

static void led_set(bool on) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_put(PICO_DEFAULT_LED_PIN, on);
#else
    (void) on;
#endif
}

static void led_toggle(void) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_xor_mask(1u << PICO_DEFAULT_LED_PIN);
#endif
}

/* ------------------------------------------------------------------------- */
/* Reports                                                                   */
/* ------------------------------------------------------------------------- */

static void print_banner(void) {
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    printf("\r\n");
    printf("lib_pico_usb cdc_serial example\r\n");
    printf("  chip      %s\r\n", CHIP_NAME);
    printf("  board     %s\r\n", PICO_BOARD);
    printf("  sdk       %s\r\n", PICO_SDK_VERSION_STRING);
    printf("  serial    %s\r\n", board_id);
    printf("  build     %s\r\n", BUILD_GIT_HASH);
    printf("  usb irq   core %u (main on core %u)\r\n", usb_device_get_irq_core(), get_core_num());
    printf("  bulk      %s buffered\r\n", BUFFERING_NAME(PICO_USB_DOUBLE_BUFFER_BULK));
    printf("  press Esc for the menu\r\n\r\n");
}

static void print_line_coding(const usb_cdc_line_coding_t *coding) {
    static const char *parity_names[] = { "N", "O", "E", "M", "S" };
    static const char *stop_names[] = { "1", "1.5", "2" };

    printf("line coding: %lu baud, %u%s%s\r\n", (unsigned long) coding->dwDTERate, coding->bDataBits,
           parity_names[coding->bParityType], stop_names[coding->bCharFormat]);
}

/* ------------------------------------------------------------------------- */
/* Statistics table                                                          */
/*                                                                           */
/*   +------------------------+------------+------+                          */
/*   | label                  |      value | flag |                          */
/*   +------------------------+------------+------+                          */
/*                                                                           */
/* Plain ASCII so that it looks the same in any terminal, and pastes        */
/* cleanly into a message.                                                  */
/* ------------------------------------------------------------------------- */

#define TABLE_RULE      "+------------------------+------------+------+\r\n"

static void table_rule(void) {
    printf(TABLE_RULE);
}

/* A heading across the whole width */
static void table_heading(const char *text) {
    printf("| %-42s |\r\n", text);
}

/* A row with text in the value column and no flag */
static void table_text(const char *label, const char *value) {
    printf("| %-22s | %10s |      |\r\n", label, value);
}

/* A counter shown for information only */
static void table_count(const char *label, uint32_t value) {
    printf("| %-22s | %10lu |      |\r\n", label, (unsigned long) value);
}

/* A counter that should stay at zero: flagged so a problem stands out.
 * Returns true if it is zero. */
static bool table_count_zero(const char *label, uint32_t value) {
    bool ok = (value == 0);

    printf("| %-22s | %10lu |  %-2s  |\r\n", label, (unsigned long) value, ok ? "ok" : "!!");

    return ok;
}

static void table_build_section(void) {
    table_rule();
    table_heading("build");
    table_rule();
    table_text("chip", CHIP_NAME);
    table_text("board", PICO_BOARD);
    table_text("bulk endpoints", BUFFERING_NAME(PICO_USB_DOUBLE_BUFFER_BULK));
    table_text("interrupt endpoints", BUFFERING_NAME(PICO_USB_DOUBLE_BUFFER_INTERRUPT));
    table_text("E15 workaround", PICO_USB_RP2040_E15_FIX ? "on" : "off");
    table_text("USB interrupt core", usb_device_get_irq_core() == 0 ? "core 0" : "core 1");
}

static void table_device_section(void) {
    char address[8];

    snprintf(address, sizeof(address), "%u", usb_device_get_address());

    table_rule();
    table_heading("device");
    table_rule();
    table_text("configured", usb_device_is_configured() ? "yes" : "no");
    table_text("address", address);
    table_count("frame", usb_device_get_frame_number());
}

static const char *on_off(bool on) {
    return on ? "on" : "off";
}

static void table_modem_section(void) {
    table_rule();
    table_heading("modem lines");
    table_rule();
    table_text("DTR (from host)", on_off(usb_cdc_get_dtr(&serial)));
    table_text("RTS (from host)", on_off(usb_cdc_get_rts(&serial)));
    table_text("DCD (to host)", on_off(modem_lines & USB_CDC_SERIAL_STATE_DCD));
    table_text("DSR (to host)", on_off(modem_lines & USB_CDC_SERIAL_STATE_DSR));
}

static void table_events_section(const usb_device_stats_t *stats) {
    table_rule();
    table_heading("events");
    table_rule();
    table_count("bus resets", stats->bus_resets);
    table_count("setup packets", stats->setup_packets);
    table_count("stalls", stats->stalls);
    table_count("suspends", stats->suspends);
    table_count("resumes", stats->resumes);
    table_count("e15 deferrals", stats->e15_deferrals);
    table_count("bytes echoed", bytes_echoed);
    table_count("breaks received", breaks_received);
}

/* Returns true if every counter in the section is zero */
static bool table_errors_section(const usb_device_stats_t *stats) {
    bool ok = true;

    table_rule();
    table_heading("errors (should all be 0)");
    table_rule();
    ok &= table_count_zero("crc", stats->crc_errors);
    ok &= table_count_zero("bit stuff", stats->bit_stuff_errors);
    ok &= table_count_zero("rx timeout", stats->rx_timeouts);
    ok &= table_count_zero("rx overflow", stats->rx_overflows);
    ok &= table_count_zero("data sequence", stats->data_sequence_errors);
    ok &= table_count_zero("in buffer busy", stats->in_buffer_busy);
    ok &= table_count_zero("buffer rearms", stats->buffer_rearms);

    return ok;
}

static void table_result(bool ok) {
    table_rule();
    printf("| %-22s | %10s |  %-2s  |\r\n", "result", ok ? "all zero" : "CHECK", ok ? "ok" : "!!");
    table_rule();
}

static void print_stats(void) {
    /* Take a copy, so the numbers do not change half way through the table */
    usb_device_stats_t stats = *usb_device_get_stats();

    table_build_section();
    table_device_section();
    table_modem_section();
    table_events_section(&stats);
    table_result(table_errors_section(&stats));
}

static void print_menu(void) {
    printf("+--- menu ---------------------------+\r\n");
    printf("| s  statistics table                |\r\n");
    printf("| c  line coding                     |\r\n");
    printf("| l  toggle LED                      |\r\n");
    printf("| d  toggle DCD                      |\r\n");
    printf("| r  toggle DSR                      |\r\n");
    printf("| b  reboot to BOOTSEL               |\r\n");
    printf("| Esc or any other key closes it     |\r\n");
    printf("+------------------------------------+\r\n");
}

/* ------------------------------------------------------------------------- */
/* Modem lines and line break                                                */
/* ------------------------------------------------------------------------- */

/* While the port is open the host sees modem_lines; once it closes, all
 * lines drop */
static void send_modem_lines(void) {
    usb_cdc_set_serial_state(&serial, usb_cdc_get_dtr(&serial) ? modem_lines : 0);
}

static void toggle_modem_line(uint8_t line, const char *name) {
    modem_lines ^= line;
    send_modem_lines();
    printf("%s %s\r\n", name, on_off(modem_lines & line));
}

static uint32_t now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

/* Called from the interrupt. The host either sends a timed break, or
 * BREAK_UNTIL_CLEARED followed later by 0 (Linux and Windows both do the
 * latter), so time that pair here, where the timestamps are accurate. */
static void record_break(uint16_t duration_ms) {
    if (duration_ms == BREAK_UNTIL_CLEARED) {
        break_start_ms = now_ms();
        breaks_received++;
        break_on_pending = true;
    } else if (duration_ms == 0) {
        break_off_duration_ms = now_ms() - break_start_ms;
        break_off_pending = true;
    } else {
        break_timed_ms = duration_ms;
        breaks_received++;
        break_timed_pending = true;
    }
}

/* Called from the main loop: print whatever the interrupt recorded */
static void report_breaks(void) {
    if (break_on_pending) {
        break_on_pending = false;
        printf("\r\n[break on]\r\n");
    }

    if (break_off_pending) {
        break_off_pending = false;
        printf("[break off after %lu ms]\r\n", (unsigned long) break_off_duration_ms);
    }

    if (break_timed_pending) {
        break_timed_pending = false;
        printf("\r\n[break %u ms]\r\n", break_timed_ms);
    }
}

/* ------------------------------------------------------------------------- */
/* Menu (keys arrive in interrupt context; printing is left to main)         */
/* ------------------------------------------------------------------------- */

#define KEY_ESC             0x1B
#define MENU_TIMEOUT_MS     10000

/* Values of command_pending besides the menu keys themselves */
#define COMMAND_SHOW_MENU   'm'
#define COMMAND_MENU_CLOSED 'x'

static volatile bool menu_open;
static volatile uint32_t menu_opened_ms;
static volatile uint8_t command_pending;

static void open_menu(void) {
    menu_open = true;
    menu_opened_ms = now_ms();
    command_pending = COMMAND_SHOW_MENU;
}

/* The key typed while the menu was open. Rebooting is only flagged here;
 * everything else is carried out, and printed, by the main loop. */
static void choose_from_menu(uint8_t c) {
    menu_open = false;

    switch (c) {
        case 'b':
            reboot_pending = true;
            break;

        case 's':
        case 'c':
        case 'l':
        case 'd':
        case 'r':
            command_pending = c;
            break;

        default:
            command_pending = COMMAND_MENU_CLOSED;
            break;
    }
}

/* Esc opens the menu; with the menu open, the next key (Esc included)
 * picks from it or closes it */
static void run_keystroke(uint8_t c) {
    if (menu_open) {
        choose_from_menu(c);
    } else if (c == KEY_ESC) {
        open_menu();
    }
}

/* Called from the main loop: a menu left open closes by itself */
static void close_menu_if_timed_out(void) {
    if (menu_open && now_ms() - menu_opened_ms >= MENU_TIMEOUT_MS) {
        menu_open = false;
        printf("\r\nmenu closed\r\n");
    }
}

/* ------------------------------------------------------------------------- */
/* USB callbacks (interrupt context)                                         */
/* ------------------------------------------------------------------------- */

/* A terminal sends each typed key in a packet of its own, while pasted
 * text arrives many bytes at a time. Only a lone byte counts as a key, so
 * pasting text that happens to contain Esc or menu letters is harmless.
 * Everything is echoed straight back from the interrupt. */
static void on_rx_available(usb_cdc_t *cdc) {
    uint8_t buf[64];
    uint32_t len;

    while ((len = usb_cdc_read(cdc, buf, sizeof(buf))) > 0) {
        if (len == 1) {
            run_keystroke(buf[0]);
        }

        usb_cdc_write(cdc, buf, len);
        bytes_echoed += len;
    }
}

static void on_line_state(usb_cdc_t *cdc, bool dtr, bool rts) {
    (void) cdc;
    (void) rts;
    led_set(dtr);

    /* Port opened: report our modem lines; closed: drop them */
    send_modem_lines();

    if (dtr) {
        banner_pending = true;
    }
}

static void on_line_coding(usb_cdc_t *cdc, const usb_cdc_line_coding_t *coding) {
    (void) cdc;
    (void) coding;
    command_pending = 'c';
}

static void on_break(usb_cdc_t *cdc, uint16_t duration_ms) {
    (void) cdc;
    record_break(duration_ms);
}

/* ------------------------------------------------------------------------- */
/* Main                                                                      */
/* ------------------------------------------------------------------------- */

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

static void usb_init(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,            /* test PID: not for shipping */
        .product_id = 0x0001,
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = "lib_pico_usb serial",
        .max_power_ma = 100,
        .defer_connect = true,              /* see connect_when_ready() */
    };
    static const usb_cdc_callbacks_t cdc_callbacks = {
        .line_state_changed = on_line_state,
        .line_coding_changed = on_line_coding,
        .break_received = on_break,
    };

    /* The menu toggles DCD and DSR, so this program sends the modem lines
     * itself rather than letting the library follow DTR */
    static const usb_cdc_config_t cdc_config = {
        .reset_to_bootsel_on_1200_baud = PICO_USB_CDC_RESET_TO_BOOTSEL_ON_1200_BAUD,
        .manual_serial_state = true,
    };

    usb_cdc_init(&serial, &cdc_config);
    usb_cdc_set_callbacks(&serial, &cdc_callbacks);

    /* printf and friends go over USB; the stdio binding uses the port's
     * rx_available callback itself, so our echo hooks in afterwards */
    usb_cdc_stdio_init(&serial);
    serial.callbacks.rx_available = on_rx_available;

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
#endif
}

static void run_pending_command(void) {
    uint8_t c = command_pending;

    if (c == 0) {
        return;
    }
    command_pending = 0;

    printf("\r\n");

    switch (c) {
        case 's':
            print_stats();
            break;

        case 'c':
            print_line_coding(usb_cdc_get_line_coding(&serial));
            break;

        case 'd':
            toggle_modem_line(USB_CDC_SERIAL_STATE_DCD, "DCD");
            break;

        case 'r':
            toggle_modem_line(USB_CDC_SERIAL_STATE_DSR, "DSR");
            break;

        case 'l':
            led_toggle();
            printf("LED toggled\r\n");
            break;

        case COMMAND_SHOW_MENU:
            print_menu();
            break;

        case COMMAND_MENU_CLOSED:
            printf("menu closed\r\n");
            break;

        default:
            break;
    }
}

int main(void) {
    absolute_time_t next_status = make_timeout_time_ms(STATUS_INTERVAL_MS);
    uint32_t status_count = 0;

    led_init();
    usb_init();
    connect_when_ready();

    for (;;) {
        if (banner_pending) {
            banner_pending = false;
            print_banner();
        }

        report_breaks();
        run_pending_command();
        close_menu_if_timed_out();

        if (reboot_pending) {
            printf("\r\nrebooting to BOOTSEL\r\n");
            usb_cdc_write_flush(&serial, 100);
            usb_device_reboot(true);    /* disconnects first, so the hub sees it go */
        }

        if (time_reached(next_status)) {
            next_status = make_timeout_time_ms(STATUS_INTERVAL_MS);
            if (usb_cdc_connected(&serial)) {
                printf("[%lu] up %lu s, frame %u\r\n", (unsigned long) ++status_count,
                       (unsigned long) (to_ms_since_boot(get_absolute_time()) / 1000), usb_device_get_frame_number());
            }
        }

        /* Everything else happens in the USB interrupt; sleep until it
         * fires or the next status line is due */
        best_effort_wfe_or_timeout(next_status);
    }
}
