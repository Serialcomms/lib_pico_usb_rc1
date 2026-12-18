/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The page: what the board knows about itself, read as the page is built.
 * Called from the stack's async context.
 */

#ifndef NCM_WEBPAGE_BOARD_PAGE_H
#define NCM_WEBPAGE_BOARD_PAGE_H

#include "usb_ncm.h"

#include "http_server.h"

/* What main.c knows and the page shows */
typedef struct {
    const usb_ncm_t *net;
    const char *(*time_status)(void);   /* where the request for the time has got to */
    const char *(*name)(void);          /* the mDNS host name, without .local */
    const char *(*name_status)(void);
} board_page_sources_t;

/* sources is not copied. Also starts the temperature sensor. */
void board_page_init(const board_page_sources_t *sources);

void board_page_build(http_response_t *response);

/* The short page a 404, 405, 414 or 431 gets */
void board_page_build_error(http_response_t *response, http_route_t route);

#endif /* NCM_WEBPAGE_BOARD_PAGE_H */
