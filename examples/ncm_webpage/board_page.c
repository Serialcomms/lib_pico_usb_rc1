/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * One pass into the connection's own buffer, so the page is a snapshot of
 * one instant. Nothing from the request reaches it, so nothing is escaped.
 * No script and nothing fetched from elsewhere: the page must work when the
 * host is the only thing the board can reach.
 */

#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pico/version.h"

#if HTTP_TEMPERATURE
#include "hardware/adc.h"
#endif

#include "usb_device.h"
#include "ipv4.h"
#include "ipv4_dns.h"

#if !defined(DEVICE_IP_A)
#include "ipv4_dhcp.h"
#endif

#include "board_clock.h"
#include "board_page.h"
#include "build_version.h"              /* BUILD_GIT_HASH, written at build time */

#if PICO_RP2350
#define CHIP_NAME                       "RP2350"
#define AON_TIMER_NAME                  "POWMAN"
#else
#define CHIP_NAME                       "RP2040"
#define AON_TIMER_NAME                  "RTC"
#endif

#ifndef HTTP_REFRESH_SECONDS
#define HTTP_REFRESH_SECONDS            5
#endif

#ifndef BUILD_UF2_VERSION
#define BUILD_UF2_VERSION               "(no version set)"
#endif

/* Never pass this, or any text with a % in it, as a format argument:
 * "width:100%;" is a conversion specifier */
#define PAGE_STYLE \
    "body{font-family:sans-serif;margin:1em;max-width:46em;color:#111}" \
    "h1{font-size:1.2em;margin:0 0 .2em}" \
    "h2{font-size:1em;margin:1.2em 0 .3em;border-bottom:1px solid #ccc}" \
    "table{border-collapse:collapse;width:100%;font-size:.9em}" \
    "th{text-align:left;font-weight:normal;color:#555;width:13em;" \
    "padding:.15em .4em .15em 0;vertical-align:top}" \
    "td{padding:.15em 0;font-family:monospace}" \
    "p{font-size:.85em;color:#555}"

static const board_page_sources_t *sources;

/* ------------------------------------------------------------------------- */
/* The chip temperature                                                      */
/* ------------------------------------------------------------------------- */

#if HTTP_TEMPERATURE

/* Tenths of a degree, in integers: T = 27 - (V - 0.706) / 0.001721, with V
 * from a 12-bit reading against a nominal 3.3 V. Uncalibrated, and the die,
 * not the room. */
static int temperature_tenths(void) {
    int32_t millivolts;

    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);
    millivolts = ((int32_t) adc_read() * 3300) / 4096;

    return (int) (270 - ((millivolts - 706) * 10000) / 17210);
}

static void temperature_init(void) {
    adc_init();
    adc_set_temp_sensor_enabled(true);
}

/* The sign written out, so -0.5 does not show as 0.5 */
static void page_temperature(http_response_t *response) {
    int tenths = temperature_tenths();
    unsigned magnitude = tenths < 0 ? 0u - (unsigned) tenths : (unsigned) tenths;

    http_response_appendf(response, "<tr><th>chip die temperature<td>%s%u.%u &deg;C (uncalibrated)",
                          tenths < 0 ? "-" : "", magnitude / 10, magnitude % 10);
}

#else

static void temperature_init(void) {
}

static void page_temperature(http_response_t *response) {
    (void) response;
}

#endif

/* ------------------------------------------------------------------------- */
/* Rows                                                                      */
/* ------------------------------------------------------------------------- */

static void page_row(http_response_t *response, const char *name, const char *value) {
    http_response_appendf(response, "<tr><th>%s<td>%s", name, value);
}

static void page_row_u32(http_response_t *response, const char *name, uint32_t value) {
    http_response_appendf(response, "<tr><th>%s<td>%lu", name, (unsigned long) value);
}

#define DOTTED_ADDRESS_BYTES            16

static const char *dotted(ipv4_address_t address, char *text) {
    snprintf(text, DOTTED_ADDRESS_BYTES, "%u.%u.%u.%u", (unsigned) (address >> 24),
             (unsigned) ((address >> 16) & 0xFF), (unsigned) ((address >> 8) & 0xFF), (unsigned) (address & 0xFF));

    return text;
}

static void page_row_address(http_response_t *response, const char *name, ipv4_address_t address) {
    char text[DOTTED_ADDRESS_BYTES];

    page_row(response, name, address == IPV4_ADDRESS_NONE ? "none" : dotted(address, text));
}

static uint32_t uptime_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

/* ------------------------------------------------------------------------- */
/* Clock                                                                     */
/* ------------------------------------------------------------------------- */

static void page_clock(http_response_t *response) {
    char when[BOARD_CLOCK_TEXT_BYTES];
    uint32_t now;

    if (!board_clock_read(&now)) {
        page_row(response, "clock", "not set");
        return;
    }

    board_clock_format(now, when, sizeof(when));
    page_row(response, "clock", when);
}

/* Where the time came from is a separate claim from whether the clock is
 * running: after a restart it may have come through in the always-on timer */
static void page_clock_source(http_response_t *response) {
    char at[12];

    if (!board_clock_is_running()) {
        page_row(response, "clock set by", "nothing yet");
        return;
    }

    if (board_clock_last_set_at() == 0) {
        page_row(response, "clock set by", "a run before this one, kept by the always-on timer");
        return;
    }

    board_clock_format_time_of_day(board_clock_last_set_at(), at, sizeof(at));
    http_response_appendf(response, "<tr><th>clock set by<td>NTP at %s, %lu s ago", at,
                          (unsigned long) ((uptime_ms() - board_clock_last_set_ms()) / 1000u));

    if (board_clock_last_set_was_correction()) {
        http_response_appendf(response, " (corrected by %+ld ms)", (long) board_clock_last_correction_ms());
    }
}

static void page_uptime(http_response_t *response) {
    uint32_t seconds = uptime_ms() / 1000u;

    http_response_appendf(response, "<tr><th>uptime<td>%lud %02luh %02lum %02lus", (unsigned long) (seconds / 86400u),
                          (unsigned long) ((seconds / 3600u) % 24u), (unsigned long) ((seconds / 60u) % 60u),
                          (unsigned long) (seconds % 60u));
}

static void page_clock_section(http_response_t *response) {
    http_response_append(response, "<h2>Clock</h2><table>");
    page_clock(response);
    page_clock_source(response);
    page_row(response, "time request", sources->time_status());
    page_uptime(response);
    http_response_append(response, "</table>");
}

/* ------------------------------------------------------------------------- */
/* Board                                                                     */
/* ------------------------------------------------------------------------- */

static void page_board_section(http_response_t *response) {
    const uint8_t *mac = usb_ncm_get_mac_address(sources->net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    http_response_append(response, "<h2>Board</h2><table>");
    page_row(response, "board unique id", board_id);
    http_response_appendf(response, "<tr><th>MAC (host side)<td>%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
                          mac[2], mac[3], mac[4], mac[5]);
    page_row(response, "chip", CHIP_NAME " (" AON_TIMER_NAME " always-on timer)");
    page_row(response, "board header", PICO_BOARD);
    page_row(response, "build", BUILD_UF2_VERSION " (" BUILD_GIT_HASH "), built " __DATE__ " " __TIME__);
    page_row(response, "Pico SDK", PICO_SDK_VERSION_STRING);
    http_response_appendf(response, "<tr><th>USB interrupt<td>core %u", usb_device_get_irq_core());
    page_temperature(response);
    http_response_append(response, "</table>");
}

/* ------------------------------------------------------------------------- */
/* Network                                                                   */
/* ------------------------------------------------------------------------- */

static unsigned netmask_prefix(ipv4_address_t netmask) {
    unsigned length = 0;

    while ((netmask & 0x80000000u) != 0) {
        length++;
        netmask <<= 1;
    }

    return length;
}

#if defined(DEVICE_IP_A)

static void page_address_source(http_response_t *response) {
    page_row(response, "address from", "the build (fixed)");
}

#else

static void page_lease_time(http_response_t *response, uint32_t seconds) {
    if (seconds == IPV4_DHCP_LEASE_INFINITE) {
        http_response_append(response, ", no expiry");
    } else {
        http_response_appendf(response, ", lease %lu s", (unsigned long) seconds);
    }
}

static void page_address_source(http_response_t *response) {
    const ipv4_dhcp_lease_t *lease = ipv4_dhcp_lease();
    char server[DOTTED_ADDRESS_BYTES];

    if (!ipv4_dhcp_bound()) {
        page_row(response, "address from", "DHCP, no lease yet");
        return;
    }

    http_response_appendf(response, "<tr><th>address from<td>DHCP server %s", dotted(lease->server, server));
    page_lease_time(response, lease->lease_seconds);
}

#endif

static void page_address(http_response_t *response) {
    char address[DOTTED_ADDRESS_BYTES];

    http_response_appendf(response, "<tr><th>address<td>%s/%u", dotted(ipv4_address(), address),
                          netmask_prefix(ipv4_netmask()));
}

static void page_network_section(http_response_t *response) {
    http_response_append(response, "<h2>Network</h2><table>");
    page_address(response);
    page_address_source(response);
    page_row_address(response, "gateway", ipv4_gateway());
    page_row_address(response, "dns", ipv4_dns_server());
    http_response_appendf(response, "<tr><th>name<td>%s.local (%s)", sources->name(), sources->name_status());
    page_row(response, "link", ipv4_link_up() ? "up" : "down");
    http_response_append(response, "</table>");
}

/* ------------------------------------------------------------------------- */
/* Counters                                                                  */
/* ------------------------------------------------------------------------- */

static void page_usb_counters(http_response_t *response) {
    const usb_ncm_t *net = sources->net;

    http_response_appendf(response, "<tr><th>USB frames in / out<td>%lu / %lu",
                          (unsigned long) usb_ncm_frames_received(net), (unsigned long) usb_ncm_frames_sent(net));
    http_response_appendf(response, "<tr><th>frames filtered<td>%lu (host filter 0x%02X)",
                          (unsigned long) usb_ncm_frames_filtered(net), usb_ncm_packet_filter(net));
    page_row_u32(response, "bus resets", usb_device_get_stats()->bus_resets);
}

static void page_stack_counters(http_response_t *response) {
    const ipv4_counters_t *counters = ipv4_counters();

    http_response_appendf(response, "<tr><th>stack frames in / out<td>%lu / %lu, %lu refused by the link",
                          (unsigned long) counters->rx_frames, (unsigned long) counters->tx_frames,
                          (unsigned long) counters->tx_refused);
    http_response_appendf(response, "<tr><th>not for this host<td>%lu other station, %lu other address, %lu not IPv4",
                          (unsigned long) counters->rx_other_station, (unsigned long) counters->rx_other_host,
                          (unsigned long) counters->rx_unknown_type);
    http_response_appendf(response, "<tr><th>dropped<td>%lu malformed, %lu bad checksum, %lu fragments",
                          (unsigned long) counters->rx_malformed, (unsigned long) counters->rx_bad_checksum,
                          (unsigned long) counters->rx_fragments);
    http_response_appendf(response, "<tr><th>ARP<td>%lu requests, %lu replies, %lu packets awaiting an answer",
                          (unsigned long) counters->arp_requests_sent, (unsigned long) counters->arp_replies_sent,
                          (unsigned long) counters->arp_misses);
    page_row_u32(response, "pings answered", counters->echo_replies_sent);
    http_response_appendf(response, "<tr><th>UDP in / out<td>%lu / %lu, %lu to no port",
                          (unsigned long) counters->udp_delivered, (unsigned long) counters->udp_sent,
                          (unsigned long) counters->udp_no_port);
    http_response_appendf(response, "<tr><th>TCP segments in / out<td>%lu / %lu, %lu sent again, %lu resets",
                          (unsigned long) counters->tcp_received, (unsigned long) counters->tcp_sent,
                          (unsigned long) counters->tcp_retransmitted, (unsigned long) counters->tcp_resets_sent);
}

static void page_http_counters(http_response_t *response) {
    const http_stats_t *http = http_stats();

    http_response_appendf(response, "<tr><th>http connections<td>%lu accepted, %lu refused, %u of %u slots busy",
                          (unsigned long) http->accepted, (unsigned long) http->refused, http_conn_in_use(),
                          (unsigned) HTTP_MAX_CONNECTIONS);
    http_response_appendf(response, "<tr><th>http requests<td>%lu, %lu pages, %lu not found, %lu not allowed",
                          (unsigned long) http->requests, (unsigned long) http->pages,
                          (unsigned long) http->not_found, (unsigned long) http->not_allowed);
    http_response_appendf(response, "<tr><th>http page size<td>%u of %u bytes, %lu truncated",
                          (unsigned) http->largest_page, (unsigned) HTTP_BODY_MAX,
                          (unsigned long) http->truncated_pages);
    page_row_u32(response, "http waits for buffer", http->write_retries);
    http_response_appendf(response, "<tr><th>http closed early<td>%lu idle, %lu peer vanished",
                          (unsigned long) http->idle_closed, (unsigned long) http->peer_gone);
}

static void page_counters_section(http_response_t *response) {
    http_response_append(response, "<h2>Counters</h2><table>");
    page_usb_counters(response);
    page_stack_counters(response);
    page_row_u32(response, "clock updates", board_clock_updates());
    page_http_counters(response);
    http_response_append(response, "</table>");
}

/* ------------------------------------------------------------------------- */
/* The pages                                                                 */
/* ------------------------------------------------------------------------- */

static void page_head(http_response_t *response) {
    http_response_append(response, "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
                                   "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">");

#if HTTP_REFRESH_SECONDS > 0
    http_response_appendf(response, "<meta http-equiv=\"refresh\" content=\"%u\">", (unsigned) HTTP_REFRESH_SECONDS);
#endif

    http_response_append(response, "<title>Pico USB Ethernet</title><style>" PAGE_STYLE "</style></head><body>"
                                   "<h1>Pico USB Ethernet (ncm_webpage)</h1>");
}

static void page_foot(http_response_t *response) {
#if HTTP_REFRESH_SECONDS > 0
    http_response_appendf(response, "<p>This page reloads every %u seconds. ", (unsigned) HTTP_REFRESH_SECONDS);
#else
    http_response_append(response, "<p>");
#endif

    http_response_append(response, "Served by lib_pico_ipv4 over CDC-NCM (lib_pico_usb).</p></body></html>");
}

void board_page_build(http_response_t *response) {
    page_head(response);
    page_clock_section(response);
    page_board_section(response);
    page_network_section(response);
    page_counters_section(response);
    page_foot(response);
}

/* Does not echo what was asked for */
void board_page_build_error(http_response_t *response, http_route_t route) {
    const char *status = http_route_status(route);

    http_response_append(response, "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>");
    http_response_append(response, status);
    http_response_append(response, "</title><style>" PAGE_STYLE "</style></head><body><h1>");
    http_response_append(response, status);
    http_response_append(response, "</h1><p>This device serves one page, at <a href=\"/\">/</a>.</p></body></html>");
}

void board_page_init(const board_page_sources_t *page_sources) {
    sources = page_sources;
    temperature_init();
}
