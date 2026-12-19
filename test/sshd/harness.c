/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The SSH console server on a PC, for testing against real SSH clients.
 *
 * lib_pico_ipv4 and the server sources are the ones the device builds; what
 * is replaced is underneath them: a Linux TAP interface stands in for the
 * USB NCM link, lib_pico_ipv4's host-test async context (moved on by the
 * wall clock) for the SDK's, a file for the flash sector holding the host
 * key, and the host's getrandom() for the hardware entropy source. run.sh creates the
 * TAP interface and drives OpenSSH (and PuTTY's plink, if installed)
 * against this program.
 *
 *   harness TAP_NAME KEY_FILE [SECONDS]
 *
 * Address 192.168.77.2/24, user "pico", password "secret". The console
 * application prints a greeting on login and echoes each line back in
 * capitals, which is what run.sh checks for.
 */

#include "usb_ncm_sshd.h"
#include "sshd_internal.h"

#include "ipv4.h"
#include "ipv4_tcp.h"

#include "async_context_fake.h"
#include "pico/stdio/driver.h"
#include "mbedtls/entropy.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#define DEVICE_ADDRESS  IPV4_ADDRESS(192, 168, 77, 2)
#define DEVICE_NETMASK  IPV4_ADDRESS(255, 255, 255, 0)
#define DEVICE_GATEWAY  IPV4_ADDRESS(192, 168, 77, 1)

static int tap_fd = -1;
static volatile sig_atomic_t stop_requested;
static const char *key_file;

/* ------------------------------------------------------------------------- */
/* Platform pieces the library expects                                       */
/* ------------------------------------------------------------------------- */

static uint32_t wall_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t) (ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

/* What lib_pico_ipv4's host-test fakes expect of a test */
uint32_t ipv4_test_random(void) {
    return (uint32_t) random();
}

void seed_recorder_advance_ms(uint32_t ms) {
    (void) ms;
}

void usb_memory_barrier(void) {
}

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void) data;
    ssize_t got = getrandom(output, len, 0);

    *olen = got > 0 ? (size_t) got : 0;
    return got == (ssize_t) len ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* Key storage in a file                                                     */
/* ------------------------------------------------------------------------- */

const uint8_t *sshd_storage_read(void) {
    static uint8_t record[SSHD_STORAGE_SIZE];
    FILE *f = fopen(key_file, "rb");

    memset(record, 0xFF, sizeof record);    /* an erased sector */
    if (f != NULL) {
        size_t got = fread(record, 1, sizeof record, f);
        (void) got;
        fclose(f);
    }

    return record;
}

bool sshd_storage_write(const uint8_t record[SSHD_STORAGE_SIZE]) {
    FILE *f = fopen(key_file, "wb");
    bool ok;

    if (f == NULL) {
        return false;
    }

    ok = fwrite(record, 1, SSHD_STORAGE_SIZE, f) == SSHD_STORAGE_SIZE;
    fclose(f);
    printf("harness: host key created\n");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* TAP interface                                                             */
/* ------------------------------------------------------------------------- */

static int tap_open(const char *name) {
    struct ifreq ifr;
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);

    if (fd < 0) {
        return -1;
    }

    memset(&ifr, 0, sizeof ifr);
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);

    if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
        close(fd);
        return -1;
    }

    return fd;
}

static uint16_t tap_read_frame(void *driver, uint8_t *buffer, uint16_t max_len) {
    ssize_t len = read(tap_fd, buffer, max_len);

    (void) driver;
    return len > 0 ? (uint16_t) len : 0;
}

static bool tap_write_frame(void *driver, const uint8_t *frame, uint16_t len) {
    (void) driver;
    return write(tap_fd, frame, len) == (ssize_t) len;
}

static const ipv4_link_t tap_link = {
    .mac_address = { 0x02, 0x50, 0x49, 0x43, 0x4F, 0x02 },
    .read_frame = tap_read_frame,
    .write_frame = tap_write_frame,
};

/* Frames in, then the stack's pending work and timers, with the simulated
 * clock brought up to the wall clock */
static void network_poll(int timeout_ms) {
    static uint32_t last_ms;
    struct pollfd pfd = { .fd = tap_fd, .events = POLLIN };
    uint32_t now = wall_ms();

    if (poll(&pfd, 1, timeout_ms) > 0) {
        ipv4_link_frames_available();
    }

    async_context_fake_advance_ms(now - last_ms);
    last_ms = now;
    async_context_fake_run();
}

static bool network_start(void) {
    static const ipv4_config_t config = {
        .address = DEVICE_ADDRESS,
        .netmask = DEVICE_NETMASK,
        .gateway = DEVICE_GATEWAY,
    };

    async_context_fake_reset();
    if (!ipv4_init(&tap_link, &config) || !ipv4_tcp_init()) {
        return false;
    }

    ipv4_link_state_changed(true);
    network_poll(0);
    return true;
}

/* ------------------------------------------------------------------------- */
/* Console application                                                       */
/* ------------------------------------------------------------------------- */

static void console_print(const char *text) {
    usb_ncm_sshd_write((const uint8_t *) text, (uint32_t) strlen(text));
}

static void console_greet_new_sessions(void) {
    static uint32_t sessions_seen;
    char fingerprint[USB_NCM_SSHD_FINGERPRINT_SIZE];

    if (usb_ncm_sshd_get_stats()->sessions == sessions_seen) {
        return;
    }

    sessions_seen = usb_ncm_sshd_get_stats()->sessions;
    usb_ncm_sshd_host_key_fingerprint(fingerprint);
    console_print("harness console, host key ");
    console_print(fingerprint);
    console_print("\r\n> ");
}

/* FLOOD: more output than the channel window or any buffer holds, so the
 * client only gets all of it if flow control works. Written as ring space
 * allows, across polls. */
#define FLOOD_LINES     400

static int flood_next = -1;
static uint32_t flood_offset;       /* of the current line, already taken */

/* Line FLOOD_LINES is the closing marker and prompt, sent the same way */
static uint32_t flood_line(int index, char *text, size_t size) {
    if (index == FLOOD_LINES) {
        return (uint32_t) snprintf(text, size, "FLOOD END\r\n> ");
    }

    return (uint32_t) snprintf(text, size, "flood %03d %s\r\n", index,
                               "abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz0123456789");
}

static void console_flood(void) {
    char text[128];

    while (flood_next >= 0 && flood_next <= FLOOD_LINES) {
        uint32_t len = flood_line(flood_next, text, sizeof text);

        flood_offset += usb_ncm_sshd_write((const uint8_t *) text + flood_offset, len - flood_offset);
        if (flood_offset < len) {
            return;     /* ring full: the rest goes on a later pass */
        }
        flood_offset = 0;
        flood_next++;
    }

    flood_next = -1;
}

/* ------------------------------------------------------------------------- */
/* The console through the Pico stdio driver                                 */
/* ------------------------------------------------------------------------- */

#define STDIO_LINES         40
#define STDIO_WAIT_MS       10000u

static stdio_driver_t *stdio_driver;

void stdio_set_driver_enabled(stdio_driver_t *driver, bool enabled) {
    stdio_driver = enabled ? driver : NULL;
}

/* As printf() does: write, then flush */
static void stdio_print(const char *text) {
    stdio_driver->out_chars(text, (int) strlen(text));
    stdio_driver->out_flush();
}

/* A line typed by the client, read through the driver alone, as a
 * getchar() loop deep in an application would */
static bool stdio_read_line(char *line, size_t size) {
    uint32_t give_up = wall_ms() + STDIO_WAIT_MS;
    size_t len = 0;
    char c;

    while ((int32_t) (wall_ms() - give_up) < 0) {
        network_poll(2);
        while (stdio_driver->in_chars(&c, 1) == 1) {
            if (c == '\r' || c == '\n') {
                line[len] = '\0';
                return true;
            }
            if (len < size - 1) {
                line[len++] = (char) toupper((unsigned char) c);
            }
        }
    }

    return false;
}

/* Every DRBG reseed, from sshd_rng_reseed() or the DRBG's own, draws
 * entropy here (build.sh links with --wrap=mbedtls_entropy_func). A
 * reseed outside usb_ncm_sshd_poll() would be one below a packet write. */
static bool counting_reseeds;
static bool in_poll;
static unsigned reseeds;
static unsigned reseeds_outside_poll;

int __real_mbedtls_entropy_func(void *data, unsigned char *output, size_t len);

int __wrap_mbedtls_entropy_func(void *data, unsigned char *output, size_t len) {
    if (counting_reseeds) {
        reseeds++;
        if (!in_poll) {
            reseeds_outside_poll++;
        }
    }
    return __real_mbedtls_entropy_func(data, output, len);
}

static void poll_server(void) {
    in_poll = true;
    usb_ncm_sshd_poll();
    in_poll = false;
}

/* STDIO: output and one line of input through the stdio driver, with no
 * usb_ncm_sshd_poll() until it is done. They only arrive if the driver
 * moves console data itself. */
static void console_stdio(void) {
    char text[64];

    for (int i = 0; i < STDIO_LINES; i++) {
        snprintf(text, sizeof text, "stdio %02d through out_chars and out_flush\r\n", i);
        stdio_print(text);
    }
    stdio_print("ECHO: stdio output done\r\n> ");

    if (!stdio_read_line(text, sizeof text)) {
        stdio_print("\r\nstdio read timed out\r\n> ");
        return;
    }

    stdio_print("\r\nECHO: STDIO IN ");
    stdio_print(text);
    stdio_print("\r\n> ");
}

/* Echo each key; at CR, send the line back in capitals */
static void console_echo(void) {
    static char line[128];
    static size_t line_len;
    int c;

    while ((c = usb_ncm_sshd_read_char()) >= 0) {
        if (c == '\r' || c == '\n') {
            line[line_len] = '\0';
            if (strcmp(line, "LOGOUT") == 0) {
                console_print("\r\nbye\r\n");
                usb_ncm_sshd_logout();
                line_len = 0;
                continue;
            }
            /* Logout with more output queued than the 2 KB output buffer
             * holds: the session end must wait for room, not be dropped */
            if (strcmp(line, "BIGLOGOUT") == 0) {
                console_print("\r\n");
                for (int i = 0; i < 30; i++) {
                    console_print("big logout output line, 100 bytes long, padded out to that length..........\r\n");
                }
                console_print("bye\r\n");
                usb_ncm_sshd_logout();
                line_len = 0;
                continue;
            }
            if (strcmp(line, "STDIO") == 0) {
                console_print("\r\n");
                line_len = 0;
                console_stdio();
                continue;
            }
            if (strcmp(line, "FLOOD") == 0) {
                console_print("\r\n");
                flood_next = 0;
                line_len = 0;
                continue;
            }
            console_print("\r\nECHO: ");
            for (size_t i = 0; i < line_len; i++) {
                line[i] = (char) toupper((unsigned char) line[i]);
            }
            console_print(line);
            console_print("\r\n> ");
            line_len = 0;
        } else if (line_len < sizeof line - 1) {
            uint8_t byte = (uint8_t) c;

            line[line_len++] = (char) c;
            usb_ncm_sshd_write(&byte, 1);
        }
    }
}

/* ------------------------------------------------------------------------- */

static void print_stats(void) {
    const usb_ncm_sshd_stats_t *s = usb_ncm_sshd_get_stats();

    printf("harness: connections %u refused %u sessions %u auth_failures %u protocol_errors %u "
           "handshake_ms %u sent %u received %u tx_dropped %u\n",
           s->connections, s->refused, s->sessions, s->auth_failures, s->protocol_errors, s->handshake_ms,
           s->bytes_sent, s->bytes_received, s->tx_dropped);
    printf("harness: reseeds %u reseeds_outside_poll %u\n", reseeds, reseeds_outside_poll);
}

static void on_sigterm(int sig) {
    (void) sig;
    stop_requested = 1;
}

int main(int argc, char **argv) {
    static uint8_t password_sha256[32];
    static const char password[] = "secret";
    char fingerprint[USB_NCM_SSHD_FINGERPRINT_SIZE];
    usb_ncm_sshd_config_t config = { .user = "pico", .password_sha256 = password_sha256 };
    int seconds = argc > 3 ? atoi(argv[3]) : 60;
    uint32_t end;

    if (argc < 3) {
        fprintf(stderr, "usage: %s TAP_NAME KEY_FILE [SECONDS]\n", argv[0]);
        return 2;
    }

    key_file = argv[2];
    tap_fd = tap_open(argv[1]);
    if (tap_fd < 0) {
        fprintf(stderr, "harness: cannot open TAP %s: %s\n", argv[1], strerror(errno));
        return 1;
    }

    if (!network_start()) {
        fprintf(stderr, "harness: stack set-up failed\n");
        return 1;
    }

    sshd_sha256((const uint8_t *) password, sizeof password - 1, password_sha256);

    if (!usb_ncm_sshd_init(&config) || !usb_ncm_sshd_stdio_init() || stdio_driver == NULL) {
        fprintf(stderr, "harness: usb_ncm_sshd_init failed\n");
        return 1;
    }

    counting_reseeds = true;            /* the first seed is not a reseed */
    usb_ncm_sshd_host_key_fingerprint(fingerprint);
    printf("harness: listening, host key %s\n", fingerprint);
    fflush(stdout);

    signal(SIGTERM, on_sigterm);
    end = wall_ms() + (uint32_t) seconds * 1000u;
    while ((int32_t) (wall_ms() - end) < 0 && !stop_requested) {
        network_poll(2);
        poll_server();
        console_greet_new_sessions();
        console_echo();
        console_flood();
    }

    print_stats();
    fflush(stdout);
    return 0;
}
