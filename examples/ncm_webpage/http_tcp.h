/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * http_server.c's connections carried by lib_pico_ipv4's TCP. Everything
 * runs in the stack's async context, from TCP callbacks and one timer.
 */

#ifndef NCM_WEBPAGE_HTTP_TCP_H
#define NCM_WEBPAGE_HTTP_TCP_H

#include <stdbool.h>
#include <stdint.h>

#include "http_server.h"

typedef struct {
    void (*build_page)(http_response_t *response);
    void (*build_error_page)(http_response_t *response, http_route_t route);
    uint32_t (*now_ms)(void);           /* any millisecond count that keeps going */
    void (*on_request)(void);           /* as each request is answered; may be NULL */
} http_tcp_config_t;

/* After ipv4_tcp_init(). config is not copied. False if the port cannot be
 * listened on. */
bool http_tcp_start(uint16_t port, const http_tcp_config_t *config);

#endif /* NCM_WEBPAGE_HTTP_TCP_H */
