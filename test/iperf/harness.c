/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The ncm_iperf example's iPerf endpoint on a Linux TAP interface, for
 * run.sh to point the real iperf at. The stack runs on lib_pico_ipv4's
 * host-test async context (test/sshd carries the copy), moved on by the
 * wall clock.
 *
 *   harness <tap name> <seconds to run> [frames the link takes per pass]
 *
 * With the third argument the link refuses frames beyond that many in one
 * pass of the loop and reports room on the next, as a driver with a short
 * transmit queue does.
 *
 * The device is 192.168.78.2/24; run.sh gives the TAP side 192.168.78.1.
 */

#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/if.h>
#include <linux/if_tun.h>
#include <sys/ioctl.h>

#include "ipv4.h"
#include "ipv4_tcp.h"

#include "async_context_fake.h"
#include "iperf.h"

#define DEVICE_ADDRESS                  IPV4_ADDRESS(192, 168, 78, 2)
#define DEVICE_NETMASK                  IPV4_ADDRESS(255, 255, 255, 0)

static int tap = -1;

static struct {
    unsigned frames_per_pass;           /* 0: no limit */
    unsigned taken_this_pass;
    bool refused;
} tx_limit;

/* ---- what the host tests' fakes expect of a test ---- */

uint32_t ipv4_test_random(void) {
    return (uint32_t) random();
}

void seed_recorder_advance_ms(uint32_t ms) {
    (void) ms;
}

/* ---- the link ---- */

static uint16_t read_frame(void *driver, uint8_t *buffer, uint16_t max_len) {
    ssize_t len = read(tap, buffer, max_len);

    (void) driver;
    return len > 0 ? (uint16_t) len : 0;
}

static bool link_is_full(void) {
    return tx_limit.frames_per_pass != 0 && tx_limit.taken_this_pass >= tx_limit.frames_per_pass;
}

static bool write_frame(void *driver, const uint8_t *frame, uint16_t len) {
    (void) driver;

    if (link_is_full()) {
        tx_limit.refused = true;
        return false;
    }

    tx_limit.taken_this_pass++;
    return write(tap, frame, len) == (ssize_t) len;
}

static void link_drains(void) {
    tx_limit.taken_this_pass = 0;

    if (tx_limit.refused) {
        tx_limit.refused = false;
        ipv4_link_write_ready();
    }
}

static const ipv4_link_t tap_link = {
    .mac_address = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x56 },
    .read_frame = read_frame,
    .write_frame = write_frame,
};

static void open_tap(const char *name) {
    struct ifreq request = { .ifr_flags = IFF_TAP | IFF_NO_PI };

    tap = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
    strncpy(request.ifr_name, name, IFNAMSIZ - 1);

    if (tap < 0 || ioctl(tap, TUNSETIFF, &request) < 0) {
        fprintf(stderr, "harness: cannot open TAP %s\n", name);
        exit(1);
    }
}

/* ---- time ---- */

static uint32_t now_ms(void) {
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t) (now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static void run_for(uint32_t seconds) {
    uint32_t start = now_ms();
    uint32_t last = start;
    struct pollfd waiting = { .fd = tap, .events = POLLIN };

    while (now_ms() - start < seconds * 1000u) {
        uint32_t now;

        if (poll(&waiting, 1, 1) > 0) {
            ipv4_link_frames_available();
        }

        link_drains();

        now = now_ms();
        async_context_fake_advance_ms(now - last);
        last = now;
        async_context_fake_run();
    }
}

/* ---- report ---- */

static const char *const outcome_names[] = { "not_run", "running", "complete", "broken_off", "not_connected" };

static void print_result(const char *name, iperf_direction_t direction) {
    const iperf_result_t *result = iperf_result(direction);

    printf("harness: %s %s bytes %llu ms %u kbit/s %u\n", name, outcome_names[result->outcome],
           (unsigned long long) result->bytes, (unsigned) result->duration_ms,
           (unsigned) iperf_kbit_per_second(result));
}

int main(int argc, char **argv) {
    static const ipv4_config_t ip_config = { .address = DEVICE_ADDRESS, .netmask = DEVICE_NETMASK };
    static const iperf_config_t iperf_config = { .port = IPERF_DEFAULT_PORT, .now_ms = now_ms };

    if (argc < 3 || argc > 4) {
        fprintf(stderr, "usage: harness <tap name> <seconds> [frames per pass]\n");
        return 2;
    }

    tx_limit.frames_per_pass = argc == 4 ? (unsigned) atoi(argv[3]) : 0;

    open_tap(argv[1]);
    async_context_fake_reset();

    if (!ipv4_init(&tap_link, &ip_config) || !ipv4_tcp_init() || !iperf_start(&iperf_config)) {
        fprintf(stderr, "harness: stack set-up failed\n");
        return 1;
    }

    ipv4_link_state_changed(true);
    run_for((uint32_t) atoi(argv[2]));

    print_result("host_to_device", IPERF_HOST_TO_DEVICE);
    print_result("device_to_host", IPERF_DEVICE_TO_HOST);
    printf("harness: tcp_retransmitted %lu tx_refused %lu\n", (unsigned long) ipv4_counters()->tcp_retransmitted,
           (unsigned long) ipv4_counters()->tx_refused);
    return 0;
}
