/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ncm_webpage: a USB Ethernet adapter that serves one self-refreshing page
 * of what the board knows about itself, at http://<DEVICE_HOSTNAME>.local/
 * or its address. A cut-down examples/ncm_http: no console, and all of
 * it in the IP stack's async context.
 *
 * The address comes by DHCP, or from the build with -DDEVICE_IP=a.b.c.d (a
 * /24). With DHCP the lease's DNS server is asked for NTP_SERVER and
 * that server for the time, which sets the always-on timer. With a fixed
 * address there is no DNS server, so the clock is set only if the timer
 * kept it through a restart.
 *
 * Nothing runs in the main loop. HTTP, the page, the clock and the LED all
 * run in the IP stack's async context, on core 0; the USB interrupt alone
 * can move to core 1 (USB_IRQ_CORE=1), and shares nothing with them but
 * what lib_pico_ipv4's NCM binding already guards.
 *
 * There is no console. See ../common/led.h for the LED.
 *
 * BUILD OPTIONS
 *
 *   -DDEVICE_HOSTNAME=pico-ipv4             DHCP host name and <name>.local
 *   -DDEVICE_IP=192.168.7.1                 fixed address; default is DHCP
 *   -DNTP_SERVER=pool.ntp.org               where the time comes from
 *   -DHTTP_PORT=80                          listening port
 *   -DHTTP_REFRESH_SECONDS=5                page auto-refresh, 0 = off
 *   -DHTTP_MAX_CONNECTIONS=3                connection slots
 *   -DHTTP_BODY_MAX=4096                    page buffer per slot
 *   -DHTTP_TEMPERATURE=0                    leave out the chip sensor
 *   -DUSB_IRQ_CORE=1                        USB interrupt on core 1
 */

#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/sync.h"

#include "usb_device.h"
#include "usb_ncm.h"
#include "ipv4_usb_ncm.h"
#include "ipv4_dhcp.h"
#include "ipv4_tcp.h"
#include "ipv4_dns.h"
#include "ipv4_sntp.h"
#include "ipv4_mdns.h"

#include "board_clock.h"
#include "board_page.h"
#include "http_tcp.h"
#include "led.h"

#if USB_IRQ_CORE == 1
#include "usb_multicore.h"
#endif

#ifndef HTTP_PORT
#define HTTP_PORT                       80
#endif

#define ACTIVITY_FLASH_MS               100

/* A public NTP server is asked rarely. After a failure the wait doubles
 * from the first to the last of these (RFC 4330 section 10) */
#define TIME_FIRST_RETRY_MS             60000u
#define TIME_REFRESH_MS                 3600000u

/* A server that answers RATE is asked half as often each time (RFC 5905
 * section 7.4), down to once in 2^17 s, NTP's longest poll interval */
#define TIME_SLOWEST_REFRESH_MS         131072000u

static usb_ncm_t net;

/* ------------------------------------------------------------------------- */
/* LED. Everything from here to main() runs in the stack's async context,    */
/* so none of it can interrupt the rest.                                     */
/* ------------------------------------------------------------------------- */

static void show_state(void) {
    if (!ipv4_link_up()) {
        led_show(LED_NO_LINK);
    } else {
        led_show(ipv4_address() != 0 ? LED_READY : LED_NO_ADDRESS);
    }
}

static void end_activity_flash(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    show_state();
}

static async_at_time_worker_t activity_flash_worker = { .do_work = end_activity_flash };

/* Activity during the flash extends it */
static void flash_activity(void) {
    led_show(LED_ACTIVITY);
    async_context_remove_at_time_worker(ipv4_context(), &activity_flash_worker);
    async_context_add_at_time_worker_in_ms(ipv4_context(), &activity_flash_worker, ACTIVITY_FLASH_MS);
}

static void on_link_changed(bool up, void *context) {
    (void) up;
    (void) context;

    show_state();
}

static void on_echo_answered(ipv4_address_t source, void *context) {
    (void) source;
    (void) context;

    flash_activity();
}

/* ------------------------------------------------------------------------- */
/* Time: the NTP server's name to its address, then the time from it         */
/* ------------------------------------------------------------------------- */

#if defined(DEVICE_IP_A)
#define NO_TIME_REQUEST                 "none: fixed address, no DNS server"
#else
#define NO_TIME_REQUEST                 "waiting for an address"
#endif

static struct {
    const char *status;
    async_at_time_worker_t worker;
} time_request = { .status = NO_TIME_REQUEST };

static const char *time_request_status(void) {
    return time_request.status;
}

#if !defined(DEVICE_IP_A)

static void ask_again_in(uint32_t ms, const char *status) {
    time_request.status = status;
    async_context_remove_at_time_worker(ipv4_context(), &time_request.worker);
    async_context_add_at_time_worker_in_ms(ipv4_context(), &time_request.worker, ms);
}

static uint32_t time_retry_ms = TIME_FIRST_RETRY_MS;
static uint32_t time_refresh_ms = TIME_REFRESH_MS;

static void ask_again_after_failure(const char *status) {
    ask_again_in(time_retry_ms, status);
    time_retry_ms = MIN(time_retry_ms * 2, TIME_REFRESH_MS);
}

/* Kiss codes DENY and RSTR: no more is sent to that server. The name is resolved
 * again before the next request, which for a pool gives another one */
static void ask_again_after_refusal(void) {
    time_retry_ms = TIME_REFRESH_MS;
    ask_again_in(TIME_REFRESH_MS, "refused by the NTP server; will ask another");
}

static void ask_less_often(void) {
    time_refresh_ms = MIN(time_refresh_ms * 2, TIME_SLOWEST_REFRESH_MS);
    ask_again_in(time_refresh_ms, "asked by the NTP server to slow down");
}

static void on_time(ipv4_sntp_result_t result, const ipv4_sntp_time_t *time, void *context) {
    (void) context;

    if (result == IPV4_SNTP_REFUSED) {
        ask_again_after_refusal();
        return;
    }

    if (result == IPV4_SNTP_RATE_LIMITED) {
        ask_less_often();
        return;
    }

    if (result != IPV4_SNTP_OK) {
        ask_again_after_failure("no answer from the NTP server; will ask again");
        return;
    }

    time_retry_ms = TIME_FIRST_RETRY_MS;

    board_clock_set(time->unix_seconds, time->milliseconds);
    ask_again_in(time_refresh_ms, "answered by " NTP_SERVER_NAME);
}

static void on_ntp_server_resolved(ipv4_dns_result_t result, ipv4_address_t address, void *context) {
    (void) context;

    if (result != IPV4_DNS_FOUND) {
        ask_again_after_failure(NTP_SERVER_NAME " not resolved; will ask again");
    } else if (ipv4_sntp_request(address, on_time, NULL)) {
        time_request.status = "asking " NTP_SERVER_NAME;
    } else {
        ask_again_after_failure("no UDP port free; will ask again");
    }
}

static void ask_for_time(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    (void) worker;

    if (ipv4_dns_resolve(NTP_SERVER_NAME, on_ntp_server_resolved, NULL)) {
        time_request.status = "resolving " NTP_SERVER_NAME;
    } else {
        ask_again_after_failure("no DNS server in the lease; will ask again");
    }
}

static void stop_asking_for_time(void) {
    time_request.status = NO_TIME_REQUEST;
    async_context_remove_at_time_worker(ipv4_context(), &time_request.worker);
}

/* A new lease is a new network: the time is asked for again at once */
static void on_address_changed(bool bound, void *context) {
    (void) context;

    show_state();

    if (bound) {
        ipv4_dns_set_server(ipv4_dhcp_lease()->dns_server);
        ask_again_in(0, "starting");
    } else {
        stop_asking_for_time();
    }
}

#endif

/* ------------------------------------------------------------------------- */
/* Name. If another host has it, the next of name-2, name-3 ... is tried.    */
/* ------------------------------------------------------------------------- */

#define NAME_MAX_RENAMES                8

static struct {
    char name[sizeof(DEVICE_HOSTNAME) + 4];
    unsigned renames;
    bool given_up;
} mdns_name;

static void on_name_conflict(void *context);

static void choose_name(void) {
    if (mdns_name.renames == 0) {
        snprintf(mdns_name.name, sizeof(mdns_name.name), "%s", DEVICE_HOSTNAME);
    } else {
        snprintf(mdns_name.name, sizeof(mdns_name.name), "%s-%u", DEVICE_HOSTNAME, mdns_name.renames + 1);
    }
}

static bool start_answering_to_name(void) {
    const ipv4_mdns_config_t config = {
        .hostname = mdns_name.name,
        .conflict = on_name_conflict,
    };

    choose_name();
    return ipv4_mdns_start(&config);
}

/* Another host answers to the name, and the responder has gone quiet.
 * Restarting from here is safe: the responder touches nothing of its own
 * after this returns. Async context. */
static void on_name_conflict(void *context) {
    (void) context;

    ipv4_mdns_stop();

    if (++mdns_name.renames > NAME_MAX_RENAMES || !start_answering_to_name()) {
        mdns_name.given_up = true;
    }
}

static const char *current_name(void) {
    return mdns_name.name;
}

static const char *name_status(void) {
    if (mdns_name.given_up) {
        return "not answering: every name tried was taken";
    }

    return ipv4_mdns_responding() ? "answering" : "not yet announced";
}

/* ------------------------------------------------------------------------- */
/* Start-up                                                                  */
/* ------------------------------------------------------------------------- */

#if defined(DEVICE_IP_A)

#define FIXED_ADDRESS                   IPV4_ADDRESS(DEVICE_IP_A, DEVICE_IP_B, DEVICE_IP_C, DEVICE_IP_D)
#define FIXED_NETMASK                   IPV4_ADDRESS(255, 255, 255, 0)

static bool addressing_start(void) {
    return true;
}

#else

#define FIXED_ADDRESS                   0
#define FIXED_NETMASK                   0

static bool addressing_start(void) {
    static const ipv4_dhcp_config_t dhcp_config = {
        .hostname = DEVICE_HOSTNAME,
        .changed = on_address_changed,
    };

    time_request.worker.do_work = ask_for_time;

    return ipv4_dhcp_start(&dhcp_config);
}

#endif

static uint32_t uptime_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

static const http_tcp_config_t http_config = {
    .build_page = board_page_build,
    .build_error_page = board_page_build_error,
    .now_ms = uptime_ms,
    .on_request = flash_activity,
};

static void network_init(void) {
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const ipv4_config_t ip_config = {
        .address = FIXED_ADDRESS,
        .netmask = FIXED_NETMASK,
        .link_changed = on_link_changed,
        .echo_answered = on_echo_answered,
    };

    usb_ncm_init(&net, &ncm_config);

    if (!ipv4_usb_ncm_init(&net, &ip_config)) {
        panic("no async context for the IP stack");
    }

    if (!addressing_start()) {
        panic("no UDP port free");
    }

    if (!ipv4_tcp_init() || !http_tcp_start(HTTP_PORT, &http_config)) {
        panic("TCP set-up failed");
    }

    if (!start_answering_to_name()) {
        panic("mDNS set-up failed");
    }
}

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID: not for shipping */
        .product_id = 0x0009,
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet",
        .max_power_ma = 250,
    };
    static const board_page_sources_t page_sources = {
        .net = &net,
        .time_status = time_request_status,
        .name = current_name,
        .name_status = name_status,
    };

    led_init();
    board_page_init(&page_sources);
    network_init();

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
#endif

    for (;;) {
        __wfi();
    }
}
