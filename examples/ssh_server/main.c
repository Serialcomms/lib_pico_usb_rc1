/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ssh_server: the device as a USB network adapter with an SSH console and
 * nothing else. The host gives it an address by DHCP and finds it by mDNS:
 *
 *   ssh pico@rp2350.local
 *
 * After login the console shows the board, the network and the SSH session,
 * and takes single keys:
 *
 *   b  board      chip, clocks, memory, firmware, temperature
 *   n  network    addresses, lease, mDNS name, frame counters
 *   s  ssh        host key, algorithms, handshake time, counters
 *   u  usb        device state and controller counters
 *   r  reboot     warm reboot (the session drops)
 *   B  BOOTSEL    reboot into the USB bootloader
 *   q  logout     end the session from the device side
 *   h  help
 *
 * The first boot creates the SSH host key and stores it in flash; compare
 * the fingerprint the client shows on first connection with the one on the
 * board screen ([s]).
 *
 * CONTEXTS. lib_pico_ipv4 runs in its async context, a low-priority
 * interrupt on core 0: DHCP, mDNS, TCP and the network callbacks here. The
 * main loop runs the SSH server's protocol and crypto (usb_ncm_sshd_poll())
 * and the console. The USB interrupt does only USB. What the callbacks
 * record for the console is single words, or is read under the context's
 * lock.
 *
 * BUILD OPTIONS
 *
 *   -DSSH_PASSWORD=...          required; only its SHA-256 is built in
 *   -DSSH_USER=pico             login name
 *   -DMDNS_NAME=rp2350          mDNS name, one label; empty for none
 *   -DUF2_VERSION=V01           suffix of the .uf2 copy, shown on the banner
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pico/version.h"
#include "pico/bootrom.h"
#include "hardware/adc.h"
#include "hardware/clocks.h"
#include "hardware/watchdog.h"

#include "usb_device.h"
#include "usb_ncm.h"
#include "usb_ncm_sshd.h"

#include "ipv4_usb_ncm.h"
#include "ipv4_tcp.h"
#include "ipv4_dhcp.h"

#if SSH_SERVER_MDNS
#include "ipv4_mdns.h"
#endif

#include "build_version.h"  /* BUILD_GIT_HASH, generated at build time */

#if PICO_RP2350
#define CHIP_NAME       "RP2350"
#else
#define CHIP_NAME       "RP2040"
#endif

#if defined(__riscv)
#define CORE_NAME       "Hazard3 (RISC-V)"
#elif PICO_RP2350
#define CORE_NAME       "Cortex-M33"
#else
#define CORE_NAME       "Cortex-M0+"
#endif

#define LED_BLINK_MS            250

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static usb_ncm_t net;

/* An mDNS label, and the suffix a rename adds to it */
#define MDNS_LABEL_MAX          63
#define MDNS_RENAME_SUFFIX_LEN  5       /* "-" and four hex digits */

/* Written by the network callbacks, in the async context */
static struct {
    volatile bool link_up;
    volatile bool addressed;
    uint32_t link_up_ms;
    uint32_t lease_ms;
    uint32_t leases;
    uint32_t sessions_seen;
    uint32_t login_ms;
    bool mdns_on;
    bool mdns_renamed;
    char mdns_name[MDNS_LABEL_MAX + 1];
    char hostname[sizeof "pico-ssh-" + 2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES];
} app;

static uint32_t now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

/* ------------------------------------------------------------------------- */
/* LED: dark without a link, blinking while waiting for an address, steady  */
/* once addressed, with a short dark pulse each second while logged in       */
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
    if (!app.link_up) {
        led_write(false);
    } else if (!app.addressed) {
        led_write(((now / LED_BLINK_MS) & 1) == 0);
    } else if (usb_ncm_sshd_connected()) {
        led_write((now % 1000) >= 100);
    } else {
        led_write(true);
    }
}

/* ------------------------------------------------------------------------- */
/* Small formatting helpers                                                  */
/* ------------------------------------------------------------------------- */

static void print_row(const char *label, const char *value) {
    printf("  %-18s %s\n", label, value);
}

static void print_duration(const char *label, uint32_t ms) {
    uint32_t s = ms / 1000;

    printf("  %-18s %lud %02luh %02lum %02lus\n", label, (unsigned long) (s / 86400),
           (unsigned long) (s / 3600 % 24), (unsigned long) (s / 60 % 60), (unsigned long) (s % 60));
}

static void print_kib(const char *label, uint32_t used, uint32_t total) {
    printf("  %-18s %lu of %lu KB (%lu%%)\n", label, (unsigned long) (used / 1024),
           (unsigned long) (total / 1024), (unsigned long) (100u * used / total));
}

static void print_heading(const char *title) {
    printf("\n%s\n", title);
}

/* ------------------------------------------------------------------------- */
/* Board                                                                     */
/* ------------------------------------------------------------------------- */

extern char __flash_binary_start;
extern char __flash_binary_end;
extern char __data_start__;
extern char __bss_end__;
extern char __StackLimit;
extern char __StackTop;

static uint8_t chip_revision(void) {
#if PICO_RP2350
    return rp2350_chip_version();
#else
    return rp2040_chip_version();
#endif
}

/* The die, not the room: 27 C at 0.706 V, -1.721 mV per degree */
static float die_temperature_c(void) {
    float volts;

    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);     /* 4, or 8 on RP2350B */
    volts = (float) adc_read() * 3.3f / 4096.0f;
    return 27.0f - (volts - 0.706f) / 0.001721f;
}

static void print_board_memory(void) {
    uint32_t program = (uint32_t) (&__flash_binary_end - &__flash_binary_start);
    uint32_t statics = (uint32_t) (&__bss_end__ - &__data_start__);
    uint32_t stack = (uint32_t) (&__StackTop - &__StackLimit);

    print_kib("flash, program", program, PICO_FLASH_SIZE_BYTES);
    print_kib("RAM, static", statics, SRAM_END - SRAM_BASE);
    printf("  %-18s %lu bytes\n", "main stack", (unsigned long) stack);
}

/* Functions holding text buffers are __noinline: inlined into main(), their
 * buffers would all be counted in main()'s frame at once. */

static __noinline void print_board(void) {
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    char text[64];

    pico_get_unique_board_id_string(board_id, sizeof board_id);

    print_heading("board");
    print_row("board", PICO_BOARD);
    snprintf(text, sizeof text, "%s rev %u, %s, %lu MHz", CHIP_NAME, chip_revision(), CORE_NAME,
             (unsigned long) (clock_get_hz(clk_sys) / 1000000));
    print_row("chip", text);
    print_row("unique id", board_id);
    print_board_memory();
    snprintf(text, sizeof text, "%.1f C (die)", (double) die_temperature_c());
    print_row("temperature", text);
    print_duration("uptime", now_ms());
    print_row("last reset", watchdog_caused_reboot() ? "watchdog or software reboot" : "power on or RUN pin");
    snprintf(text, sizeof text, "%s (%s), SDK %s", UF2_VERSION, BUILD_GIT_HASH, PICO_SDK_VERSION_STRING);
    print_row("firmware", text);
}

/* ------------------------------------------------------------------------- */
/* Network                                                                   */
/* ------------------------------------------------------------------------- */

static __noinline void print_address(const char *label, ipv4_address_t address) {
    char text[16];

    snprintf(text, sizeof text, "%lu.%lu.%lu.%lu", (unsigned long) (address >> 24),
             (unsigned long) ((address >> 16) & 0xFF), (unsigned long) ((address >> 8) & 0xFF),
             (unsigned long) (address & 0xFF));
    print_row(label, text);
}

/* The address the host gave its own end of the link (ECM iMACAddress). The
 * device sends from another, derived from it by lib_pico_ipv4. */
static __noinline void print_mac(void) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char text[24];

    snprintf(text, sizeof text, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4],
             mac[5]);
    print_row("MAC (host end)", text);
}

/* The lease is written in the async context: copied under its lock */
static void print_lease(void) {
    ipv4_dhcp_lease_t lease;

    async_context_acquire_lock_blocking(ipv4_context());
    lease = *ipv4_dhcp_lease();
    async_context_release_lock(ipv4_context());

    print_address("address", lease.address);
    print_address("netmask", lease.netmask);
    print_address("gateway (host)", lease.gateway);
    print_address("DNS", lease.dns_server);
    print_duration("lease held", now_ms() - app.lease_ms);
}

static void print_frames(void) {
    const ipv4_counters_t *counters = ipv4_counters();

    printf("  %-18s %lu in, %lu out, %lu refused on send\n", "frames", (unsigned long) counters->rx_frames,
           (unsigned long) counters->tx_frames, (unsigned long) counters->tx_refused);
}

static __noinline void print_network(void) {
    char text[sizeof app.mdns_name + sizeof ".local"];

    print_heading("network");
    print_row("link", app.link_up ? "up (host has enabled the interface)" : "down");
    print_mac();

    if (app.addressed) {
        print_lease();
    } else {
        print_row("address", "none yet (DHCP)");
    }

    print_row("hostname", app.hostname);
    snprintf(text, sizeof text, "%s.local", app.mdns_name);
    print_row("mDNS", app.mdns_on ? text : "off");
    print_frames();
}

/* ------------------------------------------------------------------------- */
/* SSH                                                                       */
/* ------------------------------------------------------------------------- */

static void print_ssh_algorithms(void) {
    print_row("key exchange", "curve25519-sha256");
    print_row("host key", "ecdsa-sha2-nistp256");
    print_row("cipher, MAC", "aes128-ctr, hmac-sha2-256");
}

static __noinline void print_ssh(void) {
    const usb_ncm_sshd_stats_t *stats = usb_ncm_sshd_get_stats();
    char fingerprint[USB_NCM_SSHD_FINGERPRINT_SIZE];
    char text[64];

    usb_ncm_sshd_host_key_fingerprint(fingerprint);

    print_heading("ssh");
    snprintf(text, sizeof text, "%s@ port %u", SSH_USER, (unsigned) PICO_USB_NCM_SSHD_PORT);
    print_row("login", text);
    print_row("host key", fingerprint);
    print_ssh_algorithms();
    printf("  %-18s %lu ms\n", "key exchange took", (unsigned long) stats->handshake_ms);

    if (usb_ncm_sshd_connected()) {
        print_duration("this session", now_ms() - app.login_ms);
    }

    printf("  %-18s %lu connections, %lu refused while busy\n", "connections",
           (unsigned long) stats->connections, (unsigned long) stats->refused);
    printf("  %-18s %lu, %lu wrong passwords\n", "logins", (unsigned long) stats->sessions,
           (unsigned long) stats->auth_failures);
    printf("  %-18s %lu out, %lu in, %lu lost\n", "console bytes", (unsigned long) stats->bytes_sent,
           (unsigned long) stats->bytes_received, (unsigned long) stats->tx_dropped);
    printf("  %-18s %lu\n", "protocol errors", (unsigned long) stats->protocol_errors);
}

/* ------------------------------------------------------------------------- */
/* USB                                                                       */
/* ------------------------------------------------------------------------- */

static __noinline void print_usb(void) {
    const usb_device_stats_t *stats = usb_device_get_stats();
    char text[64];

    print_heading("usb");
    snprintf(text, sizeof text, "%s, address %u", usb_device_is_configured() ? "configured" : "not configured",
             usb_device_get_address());
    print_row("device", text);
    print_row("interrupt core", usb_device_get_irq_core() == 0 ? "0" : "1");
    printf("  %-18s %lu bus resets, %lu suspends, %lu setup packets\n", "controller",
           (unsigned long) stats->bus_resets, (unsigned long) stats->suspends,
           (unsigned long) stats->setup_packets);
    printf("  %-18s %lu\n", "stalls", (unsigned long) stats->stalls);
}

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

static void print_help(void) {
    printf("\n[b] board  [n] network  [s] ssh  [u] usb  [r] reboot  [B] BOOTSEL  [q] logout  [h] help\n");
}

static __noinline void print_banner(void) {
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof board_id);
    printf("\nssh_server %s (%s) on %s %s, board %s\n", UF2_VERSION, BUILD_GIT_HASH, PICO_BOARD, CHIP_NAME,
           board_id);
    print_ssh();
    print_help();
}

/* Run the network for a while, so that what was just printed reaches the
 * client before the device goes */
static void drain_console(uint32_t ms) {
    uint32_t until = now_ms() + ms;

    while ((int32_t) (now_ms() - until) < 0) {
        usb_ncm_sshd_poll();
    }
}

static void reboot_after_goodbye(bool to_bootsel) {
    printf("\n%s - the session will drop\n", to_bootsel ? "rebooting to BOOTSEL" : "rebooting");
    drain_console(200);
    usb_device_reboot(to_bootsel);      /* tells the host the link is going first */
}

static void handle_key(int key) {
    switch (key) {
        case 'b': print_board(); break;
        case 'n': print_network(); break;
        case 's': print_ssh(); break;
        case 'u': print_usb(); break;
        case 'h': case '?': print_help(); break;
        case 'r': reboot_after_goodbye(false); break;
        case 'B': reboot_after_goodbye(true); break;
        case 'q':
            printf("\nlogging out\n");
            usb_ncm_sshd_logout();
            break;
        case '\r': case '\n': break;
        default: print_help(); break;
    }
}

/* A new login opens with the banner */
static void console_poll(void) {
    uint32_t sessions = usb_ncm_sshd_get_stats()->sessions;
    int key;

    if (sessions != app.sessions_seen) {
        app.sessions_seen = sessions;
        app.login_ms = now_ms();
        print_banner();
    }

    while ((key = usb_ncm_sshd_read_char()) >= 0) {
        handle_key(key);
    }
}

/* ------------------------------------------------------------------------- */
/* mDNS                                                                      */
/* ------------------------------------------------------------------------- */

#if SSH_SERVER_MDNS

static void on_mdns_conflict(void *context);

static void mdns_start_with(const char *name) {
    ipv4_mdns_config_t config = {
        .hostname = name,
        .conflict = on_mdns_conflict,
    };

    app.mdns_on = ipv4_mdns_start(&config);
}

/* Another device has the name: take one with the board id's last four
 * digits in it, once. The name is shortened if need be so the suffix still
 * fits in one label. In the async context. */
static __noinline void on_mdns_conflict(void *context) {
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    (void) context;

    if (app.mdns_renamed) {
        return;
    }

    app.mdns_renamed = true;
    pico_get_unique_board_id_string(board_id, sizeof board_id);
    snprintf(app.mdns_name, sizeof app.mdns_name, "%.*s-%s", MDNS_LABEL_MAX - MDNS_RENAME_SUFFIX_LEN, MDNS_NAME,
             board_id + strlen(board_id) - 4);

    ipv4_mdns_stop();
    mdns_start_with(app.mdns_name);
}

/* Probed for and announced by lib_pico_ipv4 each time the link comes up or
 * the address changes */
static void mdns_begin(void) {
    snprintf(app.mdns_name, sizeof app.mdns_name, "%s", MDNS_NAME);

    async_context_acquire_lock_blocking(ipv4_context());
    mdns_start_with(app.mdns_name);
    async_context_release_lock(ipv4_context());
}

#else

static void mdns_begin(void) {
}

#endif /* SSH_SERVER_MDNS */

/* ------------------------------------------------------------------------- */
/* Network events, in the async context                                      */
/* ------------------------------------------------------------------------- */

static void on_link_changed(bool up, void *context) {
    (void) context;

    app.link_up = up;
    if (up) {
        app.link_up_ms = now_ms();
    }
}

static void on_address_changed(bool bound, void *context) {
    (void) context;

    app.addressed = bound;
    if (bound) {
        app.lease_ms = now_ms();
        app.leases++;
    }
}

/* ------------------------------------------------------------------------- */
/* Start-up                                                                  */
/* ------------------------------------------------------------------------- */

static __noinline void network_start(void) {
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const ipv4_config_t ip_config = {
        .link_changed = on_link_changed,
    };
    static const ipv4_dhcp_config_t dhcp_config = {
        .hostname = app.hostname,
        .changed = on_address_changed,
    };
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof board_id);
    snprintf(app.hostname, sizeof app.hostname, "pico-ssh-%s", board_id);

    usb_ncm_init(&net, &ncm_config);
    if (!ipv4_usb_ncm_init(&net, &ip_config) || !ipv4_tcp_init() || !ipv4_dhcp_start(&dhcp_config)) {
        panic("ssh_server: IP stack failed to start");
    }
}

/* After the IP stack, before usb_device_init(): the first start creates
 * the host key and writes it to flash */
static void ssh_start(void) {
    static const uint8_t password_sha256[32] = { SSH_PASSWORD_SHA256 };
    static const usb_ncm_sshd_config_t sshd_config = {
        .user = SSH_USER,
        .password_sha256 = password_sha256,
    };

    if (!usb_ncm_sshd_init(&sshd_config)) {
        panic("ssh_server: host key or listener failed");
    }

    usb_ncm_sshd_stdio_init();
}

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID: not for shipping */
        .product_id = 0x000B,
        .device_version = DEVICE_VERSION,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet (SSH)",
        .max_power_ma = 250,
    };

    led_init();
    adc_init();
    adc_set_temp_sensor_enabled(true);

    network_start();
    ssh_start();
    mdns_begin();
    usb_device_init(&device_config);

    while (true) {
        usb_ncm_sshd_poll();
        console_poll();
        led_update(now_ms());
    }
}
