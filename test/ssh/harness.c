/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The SSH client on a PC, for testing against a real SSH server.
 *
 * lib_pico_ipv4 and the client source are the ones the device builds; what
 * is replaced is underneath them: a Linux TAP interface stands in for the
 * USB NCM link, lib_pico_ipv4's host-test async context (moved on by the
 * wall clock) for the SDK's, and the host's getrandom() for the hardware
 * entropy source. run.sh creates the TAP interface, starts OpenSSH's sshd
 * on the host side and runs this program once per check.
 *
 *   harness TAP_NAME FINGERPRINT_HEX USER PASSWORD OUTPUT_FILE MODE [ARG]
 *
 *   MODE exec CMD      run CMD; its output goes to OUTPUT_FILE
 *   MODE input N CMD   run CMD and write N bytes to its stdin
 *   MODE shell         a shell on a pty: one command, then exit 5
 *
 * Device 192.168.77.2/24, server 192.168.77.1 port 2222. The last line
 * printed is the outcome, which run.sh checks.
 */

#include "usb_ncm_ssh.h"

#include "ipv4.h"
#include "ipv4_tcp.h"

#include "async_context_fake.h"
#include "mbedtls/sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#define DEVICE_ADDRESS  IPV4_ADDRESS(192, 168, 77, 2)
#define DEVICE_NETMASK  IPV4_ADDRESS(255, 255, 255, 0)
#define SERVER_ADDRESS  IPV4_ADDRESS(192, 168, 77, 1)
#define SERVER_PORT     2222
#define RUN_LIMIT_MS    60000u

static int tap_fd = -1;

/* ------------------------------------------------------------------------- */
/* Platform pieces the library expects                                       */
/* ------------------------------------------------------------------------- */

static uint32_t wall_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t) (ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

uint32_t ipv4_test_random(void) {
    return (uint32_t) random();
}

void seed_recorder_advance_ms(uint32_t ms) {
    (void) ms;
}

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void) data;
    ssize_t got = getrandom(output, len, 0);

    *olen = got > 0 ? (size_t) got : 0;
    return got == (ssize_t) len ? 0 : -1;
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
    .mac_address = { 0x02, 0x50, 0x49, 0x43, 0x4F, 0x03 },
    .read_frame = tap_read_frame,
    .write_frame = tap_write_frame,
};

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
        .gateway = SERVER_ADDRESS,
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
/* Test input                                                                */
/* ------------------------------------------------------------------------- */

/* Byte i of the input written in MODE input: printable, lines of 64 */
static uint8_t input_byte(uint32_t i) {
    return (i % 65 == 64) ? '\n' : (uint8_t) ('a' + i % 26);
}

typedef struct {
    uint32_t total;
    uint32_t sent;
    mbedtls_sha256_context sha;
} input_t;

static void input_start(input_t *in, uint32_t total) {
    in->total = total;
    in->sent = 0;
    mbedtls_sha256_init(&in->sha);
    mbedtls_sha256_starts(&in->sha, 0);
}

/* As much as the client takes now; true once all of it is taken */
static bool input_feed(input_t *in) {
    uint8_t chunk[700];

    while (in->sent < in->total) {
        uint32_t n = in->total - in->sent < sizeof chunk ? in->total - in->sent : sizeof chunk;

        for (uint32_t i = 0; i < n; i++) {
            chunk[i] = input_byte(in->sent + i);
        }

        uint32_t taken = usb_ncm_ssh_write(chunk, n);
        mbedtls_sha256_update(&in->sha, chunk, taken);
        in->sent += taken;
        if (taken < n) {
            return false;
        }
    }

    return true;
}

static void input_print_hash(input_t *in) {
    uint8_t digest[32];

    mbedtls_sha256_finish(&in->sha, digest);
    printf("harness: input sha256 ");
    for (int i = 0; i < 32; i++) {
        printf("%02x", digest[i]);
    }
    printf("\n");
}

/* ------------------------------------------------------------------------- */
/* The connection                                                            */
/* ------------------------------------------------------------------------- */

static bool parse_fingerprint(const char *hex, uint8_t out[32]) {
    if (strlen(hex) != 64) {
        return false;
    }

    for (int i = 0; i < 32; i++) {
        unsigned value;

        if (sscanf(hex + 2 * i, "%2x", &value) != 1) {
            return false;
        }
        out[i] = (uint8_t) value;
    }

    return true;
}

static uint32_t drain_output(FILE *out) {
    uint8_t buf[512];
    uint32_t total = 0;
    uint32_t n;

    while ((n = usb_ncm_ssh_read(buf, sizeof buf)) > 0) {
        fwrite(buf, 1, n, out);
        total += n;
    }

    return total;
}

static bool finished(void) {
    usb_ncm_ssh_state_t state = usb_ncm_ssh_state();

    return state == USB_NCM_SSH_CLOSED || state == USB_NCM_SSH_FAILED;
}

/* The shell's commands, sent once the channel is open */
static void shell_type(bool *typed) {
    static const char commands[] = "echo SHELL_$((6*7))\nexit 5\n";

    if (!*typed && usb_ncm_ssh_state() == USB_NCM_SSH_OPEN) {
        *typed = usb_ncm_ssh_write((const uint8_t *) commands, sizeof commands - 1) == sizeof commands - 1;
    }
}

static const char *state_name(usb_ncm_ssh_state_t state) {
    static const char *const names[] = {
        "idle", "connecting", "handshake", "authenticating", "opening", "open", "closed", "failed",
    };

    return (unsigned) state < sizeof names / sizeof names[0] ? names[state] : "?";
}

typedef struct {
    const char *mode;
    FILE *out;
    input_t input;
    bool input_done;
    bool typed;
    uint32_t received;
} run_t;

static void run_step(run_t *run) {
    if (strcmp(run->mode, "input") == 0 && !run->input_done
        && usb_ncm_ssh_state() == USB_NCM_SSH_OPEN) {
        run->input_done = input_feed(&run->input);
    }
    if (strcmp(run->mode, "shell") == 0) {
        shell_type(&run->typed);
    }
    run->received += drain_output(run->out);
}

static void run_until_finished(run_t *run) {
    uint32_t give_up = wall_ms() + RUN_LIMIT_MS;

    while (!finished() && (int32_t) (wall_ms() - give_up) < 0) {
        network_poll(2);
        usb_ncm_ssh_poll();
        run_step(run);
    }
    run->received += drain_output(run->out);
}

static void print_outcome(const run_t *run) {
    const char *error = usb_ncm_ssh_error();

    printf("harness: state %s exit %d received %u error %s\n",
           state_name(usb_ncm_ssh_state()), usb_ncm_ssh_exit_status(), run->received,
           error != NULL ? error : "none");
}

static int usage(const char *name) {
    fprintf(stderr, "usage: %s TAP FINGERPRINT_HEX USER PASSWORD OUTPUT_FILE exec CMD | input N CMD | shell\n", name);
    return 2;
}

int main(int argc, char **argv) {
    uint8_t fingerprint[32];
    usb_ncm_ssh_config_t config = { .server_ip = SERVER_ADDRESS, .port = SERVER_PORT };
    run_t run = { 0 };

    if (argc < 7 || !parse_fingerprint(argv[2], fingerprint)) {
        return usage(argv[0]);
    }

    config.user = argv[3];
    config.password = argv[4];
    config.host_key_sha256 = fingerprint;
    run.mode = argv[6];

    if (strcmp(run.mode, "exec") == 0 && argc == 8) {
        config.command = argv[7];
    } else if (strcmp(run.mode, "input") == 0 && argc == 9) {
        input_start(&run.input, (uint32_t) strtoul(argv[7], NULL, 10));
        config.command = argv[8];
    } else if (strcmp(run.mode, "shell") != 0) {
        return usage(argv[0]);
    }

    run.out = fopen(argv[5], "wb");
    tap_fd = tap_open(argv[1]);
    if (run.out == NULL || tap_fd < 0) {
        fprintf(stderr, "harness: cannot open %s or TAP %s: %s\n", argv[5], argv[1], strerror(errno));
        return 1;
    }

    if (!network_start() || !usb_ncm_ssh_connect(&config)) {
        fprintf(stderr, "harness: set-up failed\n");
        return 1;
    }

    run_until_finished(&run);
    fclose(run.out);

    if (strcmp(run.mode, "input") == 0) {
        input_print_hash(&run.input);
    }
    print_outcome(&run);
    return 0;
}
