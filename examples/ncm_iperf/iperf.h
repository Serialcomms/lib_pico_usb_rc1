/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * An iPerf 2 TCP endpoint on lib_pico_ipv4's TCP callbacks. Not iperf3,
 * whose protocol is different.
 *
 *   iperf -c <device>          host to device
 *   iperf -c <device> -r       host to device, then device to host
 *   iperf -c <device> -d       both at once
 *
 * The device always listens. It sends when a client asks with -r or -d,
 * to the port that client names, for the time or byte count of the
 * client's own test, or when iperf_client_start() is called, towards a
 * host running `iperf -s`. One test in each direction at a time: a second
 * client's connection request is ignored until the first has finished.
 *
 * Runs in the stack's async context throughout: call from thread code
 * only with the async context lock held.
 */

#ifndef EXAMPLES_IPERF_H
#define EXAMPLES_IPERF_H

#include <stdbool.h>
#include <stdint.h>

#include "ipv4.h"

#define IPERF_DEFAULT_PORT              5001

typedef enum {
    IPERF_HOST_TO_DEVICE,
    IPERF_DEVICE_TO_HOST,
    IPERF_DIRECTIONS,
} iperf_direction_t;

typedef enum {
    IPERF_NOT_RUN,
    IPERF_RUNNING,
    IPERF_COMPLETE,
    IPERF_BROKEN_OFF,                   /* reset, timed out or link down */
    IPERF_NOT_CONNECTED,                /* device to host: the host did not accept */
} iperf_outcome_t;

typedef struct {
    iperf_outcome_t outcome;
    uint64_t bytes;
    uint32_t duration_ms;
    uint32_t finished;                  /* tests ended in this direction, any outcome */
} iperf_result_t;

typedef struct {
    uint16_t port;

    /* Milliseconds from any fixed point */
    uint32_t (*now_ms)(void);

    /* A test in that direction has started or ended. May be NULL. */
    void (*test_changed)(iperf_direction_t direction, bool running);
} iperf_config_t;

/* After ipv4_tcp_init(). config is not copied. False if the port could not
 * be listened on. */
bool iperf_start(const iperf_config_t *config);

/* The test running in that direction, else the last one finished */
const iperf_result_t *iperf_result(iperf_direction_t direction);

/* A timed test towards a host running `iperf -s` on port. False if a test
 * from device to host is already running, or no TCP connection could be
 * opened (then recorded as IPERF_NOT_CONNECTED). The outcome arrives in
 * iperf_result(IPERF_DEVICE_TO_HOST). */
bool iperf_client_start(ipv4_address_t host, uint16_t port, uint32_t seconds);

/* A test from device to host is running */
bool iperf_client_running(void);

/* Ends the device to host test at once, as IPERF_BROKEN_OFF. False if
 * none was running. */
bool iperf_client_abort(void);

/* 0 for a test too short to time */
uint32_t iperf_kbit_per_second(const iperf_result_t *result);

#endif /* EXAMPLES_IPERF_H */
