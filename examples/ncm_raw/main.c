/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ncm_raw: a USB Ethernet interface using lib_pico_usb, with no TCP/IP
 * stack of any kind.
 *
 * The Pico presents itself as a USB network adapter and this program
 * answers, by hand, the two things needed for "ping" to work: ARP requests
 * asking who owns its address, and ICMP echo requests. Nothing else is
 * answered, because nothing else is needed to prove the path end to end -
 * frames really do cross the USB bus in both directions, the NTB framing is
 * right, and the host's driver is happy. That is the point of the example.
 * A real application puts a stack on top of the same frame API, which is
 * what examples/ncm_ntp and examples/ncm_http do: lib_pico_ipv4, a DHCP
 * client so the host's network configures the device, and a server on top.
 * This example stays as the one to debug the frame layer with, because a
 * failure here is a frame-level failure and nothing else.
 *
 * A CDC serial port comes up alongside, purely so that there is somewhere
 * to watch from during bring-up: a banner, a status line every few seconds,
 * and a note of each ARP and ICMP exchange. Press Esc then "s" for the
 * counters. The port is a second USB function on the same device, which
 * also exercises NCM coexisting with CDC.
 *
 *
 * SETTING THE HOST UP
 *
 * There is no DHCP server here, so the host will not configure itself: the
 * interface appears with no address and must be given one by hand, once,
 * on the same /24 as the device. The device's own address is a build option
 * and defaults to 192.168.7.1:
 *
 *   cmake -DDEVICE_IP=10.0.0.1 ...
 *
 * The addresses below assume the default; the banner prints whatever was
 * built in.
 *
 *   Linux    ip addr add 192.168.7.2/24 dev <interface>
 *            ip link set <interface> up
 *            (the interface is named something like enp0s20f0u3; "ip link"
 *             lists it, and "dmesg" shows cdc_ncm claiming it)
 *
 *   macOS    System Settings, Network, the new interface, Details, TCP/IP,
 *            Configure IPv4: Manually, 192.168.7.2, mask 255.255.255.0
 *            (or: sudo ifconfig <interface> 192.168.7.2 netmask 255.255.255.0)
 *
 *   Windows  ncpa.cpl, the adapter, Properties, IPv4, Properties,
 *            192.168.7.2, mask 255.255.255.0, gateway blank
 *            (the Settings app refuses to save without a gateway, as found
 *             on Windows 10; the classic dialog above does not, which is
 *             why it is the one named here. If you must use Settings, put
 *             the device's own address in the gateway field - it is at
 *             least on the right subnet and points at something that
 *             exists. Never put the address of a real router there.)
 *
 * Then:
 *
 *   ping 192.168.7.1
 *
 * Leave DNS empty, and the gateway too wherever the host allows it. Giving
 * this interface a default route pointed anywhere else would send the
 * machine's ordinary traffic at a device that answers nothing but ping.
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pico/version.h"

#include "usb_device.h"
#include "usb_ncm.h"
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
#define MENU_TIMEOUT_MS         10000

/* The address this device answers for, set at build time:
 *
 *   cmake -DDEVICE_IP=10.0.0.1 ...
 *
 * Pick a /24 that nothing else on the host's network uses, or the host will
 * have two interfaces claiming one subnet and may send the traffic to the
 * wrong one. 192.168.1.x and 192.168.0.x are the usual home networks, so
 * the default stays clear of both. The host's own address goes on the same
 * /24; the banner prints a suggestion. */
#ifndef DEVICE_IP_A
#define DEVICE_IP_A 192
#endif
#ifndef DEVICE_IP_B
#define DEVICE_IP_B 168
#endif
#ifndef DEVICE_IP_C
#define DEVICE_IP_C 7
#endif
#ifndef DEVICE_IP_D
#define DEVICE_IP_D 1
#endif

static const uint8_t device_ip[4] = { DEVICE_IP_A, DEVICE_IP_B, DEVICE_IP_C, DEVICE_IP_D };

/* ------------------------------------------------------------------------- */
/* Ethernet, ARP and IPv4 field offsets                                      */
/* ------------------------------------------------------------------------- */

/* Ethernet II header (IEEE 802.3): destination, source, type */
#define ETH_DESTINATION         0
#define ETH_SOURCE              6
#define ETH_TYPE                12
#define ETH_HEADER_LENGTH       14

#define ETH_TYPE_IPV4           0x0800
#define ETH_TYPE_ARP            0x0806

/* ARP over Ethernet (RFC 826), from the end of the Ethernet header */
#define ARP_HARDWARE_TYPE       0
#define ARP_PROTOCOL_TYPE       2
#define ARP_HARDWARE_LENGTH     4
#define ARP_PROTOCOL_LENGTH     5
#define ARP_OPERATION           6
#define ARP_SENDER_HARDWARE     8
#define ARP_SENDER_PROTOCOL     14
#define ARP_TARGET_HARDWARE     18
#define ARP_TARGET_PROTOCOL     24
#define ARP_LENGTH              28

#define ARP_HARDWARE_ETHERNET   1
#define ARP_OPERATION_REQUEST   1
#define ARP_OPERATION_REPLY     2

/* IPv4 header (RFC 791), from the end of the Ethernet header */
#define IP_VERSION_IHL          0
#define IP_TOTAL_LENGTH         2
#define IP_IDENTIFICATION       4
#define IP_FLAGS_FRAGMENT       6
#define IP_TTL                  8
#define IP_PROTOCOL             9
#define IP_CHECKSUM             10
#define IP_SOURCE               12
#define IP_DESTINATION          16
#define IP_HEADER_LENGTH        20

#define IP_VERSION_4_IHL_5      0x45
#define IP_PROTOCOL_ICMP        1
#define IP_DEFAULT_TTL          64
#define IP_FLAG_DONT_FRAGMENT   0x4000

/* ICMP (RFC 792), from the end of the IPv4 header */
#define ICMP_TYPE               0
#define ICMP_CODE               1
#define ICMP_CHECKSUM           2
#define ICMP_HEADER_LENGTH      4

#define ICMP_TYPE_ECHO_REPLY    0
#define ICMP_TYPE_ECHO_REQUEST  8

#define IP_ADDRESS_BYTES        4
#define MAC_ADDRESS_BYTES       6

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static usb_ncm_t net;
static usb_cdc_t console;

static struct {
    uint32_t frames_in;
    uint32_t frames_out;
    uint32_t arp_requests;
    uint32_t arp_replies;
    uint32_t pings;
    uint32_t ignored;
    uint32_t send_failures;
} counters;

static volatile bool banner_pending;
static volatile bool link_pending;
static volatile bool link_state;

/* Remembered for the status line, so a successful ping is visible without
 * a packet capture */
static uint8_t last_peer_ip[IP_ADDRESS_BYTES];
static bool have_peer;

/* ------------------------------------------------------------------------- */
/* Byte access                                                               */
/* ------------------------------------------------------------------------- */

/* Everything on the wire above the USB layer is big-endian ("network byte
 * order"), and the fields are not aligned, so they are read and written a
 * byte at a time */

static uint16_t read_be16(const uint8_t *p) {
    return (uint16_t) (((uint16_t) p[0] << 8) | p[1]);
}

static void write_be16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t) (value >> 8);
    p[1] = (uint8_t) value;
}

/* The 16-bit one's complement checksum of RFC 1071, used by both the IPv4
 * header and ICMP */
static uint16_t checksum(const uint8_t *data, uint16_t len) {
    uint32_t sum = 0;

    while (len > 1) {
        sum += read_be16(data);
        data += 2;
        len = (uint16_t) (len - 2);
    }

    if (len > 0) {
        sum += (uint32_t) data[0] << 8;
    }

    while ((sum >> 16) != 0) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }

    return (uint16_t) ~sum;
}

/* ------------------------------------------------------------------------- */
/* LED                                                                       */
/* ------------------------------------------------------------------------- */

/* The LED carries two things at once: lit at all means the host has enabled
 * the network interface, and it changes on every ping answered, so traffic
 * is visible from across the bench with no console attached.
 *
 * On a board with an RGB LED each ping steps to the next colour. On a board
 * with one LED each ping toggles it, which reads as activity rather than as
 * a state.
 *
 * The RGB pins are taken from the board header where it names them. For a
 * board it does not recognise, pass them at configure time:
 *
 *   cmake -DLED_RGB_R_PIN=18 -DLED_RGB_G_PIN=19 -DLED_RGB_B_PIN=20 ...
 *
 * Both Pimoroni Tiny boards wire the RGB LED to 3V3 and sink each channel
 * through its pin, so a low level lights it; LED_RGB_ACTIVE_LOW defaults to
 * that and can be overridden the same way. */
#if !defined(LED_RGB_R_PIN) && defined(TINY2350_LED_R_PIN)
#define LED_RGB_R_PIN           TINY2350_LED_R_PIN
#define LED_RGB_G_PIN           TINY2350_LED_G_PIN
#define LED_RGB_B_PIN           TINY2350_LED_B_PIN
#endif

#if !defined(LED_RGB_R_PIN) && defined(TINY2040_LED_R_PIN)
#define LED_RGB_R_PIN           TINY2040_LED_R_PIN
#define LED_RGB_G_PIN           TINY2040_LED_G_PIN
#define LED_RGB_B_PIN           TINY2040_LED_B_PIN
#endif

#if defined(LED_RGB_R_PIN) && defined(LED_RGB_G_PIN) && defined(LED_RGB_B_PIN)
#define LED_IS_RGB              1
#ifndef LED_RGB_ACTIVE_LOW
#define LED_RGB_ACTIVE_LOW      1
#endif
#else
#define LED_IS_RGB              0
#endif

/* A single LED may be wired either way round. The SDK board headers flag it
 * with PICO_DEFAULT_LED_PIN_INVERTED, but not all of them do: the Tiny 2040
 * header sets it and the Tiny 2350 header does not, although both LEDs are
 * active low. Pass -DPICO_DEFAULT_LED_PIN_INVERTED=1 for a board whose
 * header leaves it out. */
#if defined(PICO_DEFAULT_LED_PIN) && !defined(PICO_DEFAULT_LED_PIN_INVERTED)
#define PICO_DEFAULT_LED_PIN_INVERTED 0
#endif

#if LED_IS_RGB

#define LED_RED                 0x1u
#define LED_GREEN               0x2u
#define LED_BLUE                0x4u

/* Stepped through on each ping: every combination except off, so that a
 * change is unmistakable and the LED never goes dark while the link is up */
static const uint8_t led_colours[] = {
    LED_BLUE,
    LED_GREEN,
    LED_RED,
    LED_GREEN | LED_BLUE,
    LED_RED | LED_BLUE,
    LED_RED | LED_GREEN,
    LED_RED | LED_GREEN | LED_BLUE,
};

static uint8_t led_colour_index;
static bool led_lit;

static void led_write_channel(uint pin, bool on) {
    gpio_put(pin, LED_RGB_ACTIVE_LOW ? !on : on);
}

static void led_show(uint8_t colour) {
    led_write_channel(LED_RGB_R_PIN, (colour & LED_RED) != 0);
    led_write_channel(LED_RGB_G_PIN, (colour & LED_GREEN) != 0);
    led_write_channel(LED_RGB_B_PIN, (colour & LED_BLUE) != 0);
}

static void led_init_channel(uint pin) {
    gpio_init(pin);
    gpio_set_dir(pin, GPIO_OUT);
}

/* Driven off explicitly: gpio_set_dir() leaves the output register at 0,
 * which on an active-low board is lit, and an LED on at boot reads as a
 * sign of life or of a link when it is neither */
static void led_init(void) {
    led_init_channel(LED_RGB_R_PIN);
    led_init_channel(LED_RGB_G_PIN);
    led_init_channel(LED_RGB_B_PIN);
    led_show(0);
}

static void led_set(bool on) {
    led_lit = on;
    led_show(on ? led_colours[led_colour_index] : 0);
}

/* Called from the USB interrupt, where a few register writes are cheaper
 * than handing the work to the main loop */
static void led_ping(void) {
    led_colour_index = (uint8_t) ((led_colour_index + 1) % count_of(led_colours));

    if (led_lit) {
        led_show(led_colours[led_colour_index]);
    }
}

#else /* one LED, or none */

static void led_set(bool on) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_put(PICO_DEFAULT_LED_PIN, PICO_DEFAULT_LED_PIN_INVERTED ? !on : on);
#else
    (void) on;
#endif
}

static void led_init(void) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
    led_set(false);
#endif
}

static void led_ping(void) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_put(PICO_DEFAULT_LED_PIN, !gpio_get_out_level(PICO_DEFAULT_LED_PIN));
#endif
}

#endif /* LED_IS_RGB */

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

static void write_ethernet_header(uint8_t *frame, const uint8_t *destination, uint16_t type) {
    memcpy(frame + ETH_DESTINATION, destination, MAC_ADDRESS_BYTES);
    memcpy(frame + ETH_SOURCE, usb_ncm_get_mac_address(&net), MAC_ADDRESS_BYTES);
    write_be16(frame + ETH_TYPE, type);
}

static void send_frame(const uint8_t *frame, uint16_t len) {
    if (usb_ncm_write_frame(&net, frame, len)) {
        counters.frames_out++;
        return;
    }

    /* The queue is full, which on a link this slow means the host is not
     * keeping up. Dropping a reply is the right thing for ARP and ICMP:
     * both are retried by whoever asked. */
    counters.send_failures++;
}

/* ------------------------------------------------------------------------- */
/* ARP (RFC 826)                                                             */
/* ------------------------------------------------------------------------- */

static bool arp_is_request_for_us(const uint8_t *arp, uint16_t len) {
    if (len < ARP_LENGTH) {
        return false;
    }

    if (read_be16(arp + ARP_HARDWARE_TYPE) != ARP_HARDWARE_ETHERNET
        || read_be16(arp + ARP_PROTOCOL_TYPE) != ETH_TYPE_IPV4
        || arp[ARP_HARDWARE_LENGTH] != MAC_ADDRESS_BYTES
        || arp[ARP_PROTOCOL_LENGTH] != IP_ADDRESS_BYTES) {
        return false;
    }

    if (read_be16(arp + ARP_OPERATION) != ARP_OPERATION_REQUEST) {
        return false;
    }

    return memcmp(arp + ARP_TARGET_PROTOCOL, device_ip, IP_ADDRESS_BYTES) == 0;
}

/* A reply is the request with the two halves swapped and our own hardware
 * address filled in as the sender */
static void arp_send_reply(const uint8_t *request) {
    uint8_t frame[ETH_HEADER_LENGTH + ARP_LENGTH];
    uint8_t *arp = frame + ETH_HEADER_LENGTH;
    const uint8_t *in = request + ETH_HEADER_LENGTH;

    write_ethernet_header(frame, in + ARP_SENDER_HARDWARE, ETH_TYPE_ARP);

    write_be16(arp + ARP_HARDWARE_TYPE, ARP_HARDWARE_ETHERNET);
    write_be16(arp + ARP_PROTOCOL_TYPE, ETH_TYPE_IPV4);
    arp[ARP_HARDWARE_LENGTH] = MAC_ADDRESS_BYTES;
    arp[ARP_PROTOCOL_LENGTH] = IP_ADDRESS_BYTES;
    write_be16(arp + ARP_OPERATION, ARP_OPERATION_REPLY);

    memcpy(arp + ARP_SENDER_HARDWARE, usb_ncm_get_mac_address(&net), MAC_ADDRESS_BYTES);
    memcpy(arp + ARP_SENDER_PROTOCOL, device_ip, IP_ADDRESS_BYTES);
    memcpy(arp + ARP_TARGET_HARDWARE, in + ARP_SENDER_HARDWARE, MAC_ADDRESS_BYTES);
    memcpy(arp + ARP_TARGET_PROTOCOL, in + ARP_SENDER_PROTOCOL, IP_ADDRESS_BYTES);

    memcpy(last_peer_ip, in + ARP_SENDER_PROTOCOL, IP_ADDRESS_BYTES);
    have_peer = true;

    counters.arp_replies++;
    send_frame(frame, sizeof(frame));
}

static void handle_arp(const uint8_t *frame, uint16_t len) {
    if (!arp_is_request_for_us(frame + ETH_HEADER_LENGTH, (uint16_t) (len - ETH_HEADER_LENGTH))) {
        counters.ignored++;
        return;
    }

    counters.arp_requests++;
    arp_send_reply(frame);
}

/* ------------------------------------------------------------------------- */
/* ICMP echo (RFC 792)                                                       */
/* ------------------------------------------------------------------------- */

/* The reply carries the request's payload back unchanged, which is how the
 * host matches it to what it sent, so it is built by copying the request
 * and changing what has to change */
static void icmp_send_echo_reply(const uint8_t *request, uint16_t ip_total_length, uint8_t ip_header_length) {
    /* Static: a full frame is too much for the interrupt's stack. Only the
     * USB interrupt gets here, and it does not nest. usb_ncm_write_frame()
     * copies the frame, so it is free again on return. */
    static uint8_t frame[PICO_USB_NCM_MTU];
    uint16_t frame_len = (uint16_t) (ETH_HEADER_LENGTH + ip_total_length);
    uint8_t *ip = frame + ETH_HEADER_LENGTH;
    uint8_t *icmp = ip + ip_header_length;
    uint16_t icmp_len = (uint16_t) (ip_total_length - ip_header_length);

    if (frame_len > sizeof(frame)) {
        counters.ignored++;
        return;
    }

    memcpy(frame, request, frame_len);

    write_ethernet_header(frame, request + ETH_SOURCE, ETH_TYPE_IPV4);

    /* Swap the addresses round and rebuild the header, rather than trust
     * the request's time to live or checksum */
    memcpy(ip + IP_SOURCE, request + ETH_HEADER_LENGTH + IP_DESTINATION, IP_ADDRESS_BYTES);
    memcpy(ip + IP_DESTINATION, request + ETH_HEADER_LENGTH + IP_SOURCE, IP_ADDRESS_BYTES);
    ip[IP_TTL] = IP_DEFAULT_TTL;
    write_be16(ip + IP_CHECKSUM, 0);
    write_be16(ip + IP_CHECKSUM, checksum(ip, ip_header_length));

    /* Echo reply is echo request with the type changed; the checksum
     * covers the whole of ICMP, header and payload together */
    icmp[ICMP_TYPE] = ICMP_TYPE_ECHO_REPLY;
    write_be16(icmp + ICMP_CHECKSUM, 0);
    write_be16(icmp + ICMP_CHECKSUM, checksum(icmp, icmp_len));

    memcpy(last_peer_ip, request + ETH_HEADER_LENGTH + IP_SOURCE, IP_ADDRESS_BYTES);
    have_peer = true;

    counters.pings++;
    led_ping();
    send_frame(frame, frame_len);
}

static void handle_ipv4(const uint8_t *frame, uint16_t len) {
    const uint8_t *ip = frame + ETH_HEADER_LENGTH;
    uint16_t available = (uint16_t) (len - ETH_HEADER_LENGTH);
    uint8_t header_length;
    uint16_t total_length;

    if (available < IP_HEADER_LENGTH) {
        counters.ignored++;
        return;
    }

    /* IPv4 only, and only whole datagrams: a fragment cannot be answered
     * without reassembly, which is a stack's job */
    if ((ip[IP_VERSION_IHL] >> 4) != 4 || (read_be16(ip + IP_FLAGS_FRAGMENT) & 0x3FFF) != 0) {
        counters.ignored++;
        return;
    }

    header_length = (uint8_t) ((ip[IP_VERSION_IHL] & 0x0F) * 4);
    total_length = read_be16(ip + IP_TOTAL_LENGTH);

    if (header_length < IP_HEADER_LENGTH || total_length < header_length || total_length > available) {
        counters.ignored++;
        return;
    }

    if (ip[IP_PROTOCOL] != IP_PROTOCOL_ICMP
        || memcmp(ip + IP_DESTINATION, device_ip, IP_ADDRESS_BYTES) != 0) {
        counters.ignored++;
        return;
    }

    if (total_length - header_length < ICMP_HEADER_LENGTH
        || ip[header_length + ICMP_TYPE] != ICMP_TYPE_ECHO_REQUEST) {
        counters.ignored++;
        return;
    }

    icmp_send_echo_reply(frame, total_length, header_length);
}

/* ------------------------------------------------------------------------- */
/* Frame dispatch                                                            */
/* ------------------------------------------------------------------------- */

/* Runs in the USB interrupt, so it does no printing and no waiting. The
 * replies go back through usb_ncm_write_frame(), which only queues. */
static void handle_frame(const uint8_t *frame, uint16_t len) {
    counters.frames_in++;

    if (len < ETH_HEADER_LENGTH) {
        counters.ignored++;
        return;
    }

    switch (read_be16(frame + ETH_TYPE)) {
        case ETH_TYPE_ARP:
            handle_arp(frame, len);
            break;

        case ETH_TYPE_IPV4:
            handle_ipv4(frame, len);
            break;

        /* IPv6 neighbour discovery, LLDP, whatever else the host puts on a
         * new interface: counted and left alone */
        default:
            counters.ignored++;
            break;
    }
}

static void on_ncm_frame(usb_ncm_t *ncm, const uint8_t *data, uint16_t len) {
    (void) ncm;

    handle_frame(data, len);
}

static void on_ncm_data_enabled(usb_ncm_t *ncm, bool enabled) {
    (void) ncm;

    link_state = enabled;
    link_pending = true;
    led_set(enabled);
}

static void on_device_configured(bool configured) {
    if (configured) {
        banner_pending = true;
    }
}

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

static void print_address(const uint8_t *ip) {
    printf("%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

static void print_banner(void) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    printf("\n");
    printf("ncm_raw - USB Ethernet with no TCP/IP stack\n");
    printf("lib_pico_usb %s, Pico SDK %s, %s, USB on core %u\n",
           BUILD_GIT_HASH, PICO_SDK_VERSION_STRING, CHIP_NAME, usb_device_get_irq_core());
    printf("board %s\n", board_id);
    printf("MAC  %02X:%02X:%02X:%02X:%02X:%02X (from the board's unique id)\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("IP   ");
    print_address(device_ip);
    printf("/24\n");
#if LED_IS_RGB
    printf("LED  lit while the host has the interface up, next colour on each ping\n");
#elif defined(PICO_DEFAULT_LED_PIN)
    printf("LED  lit while the host has the interface up, toggles on each ping\n");
#endif
    printf("\nGive the host interface an address on the same /24, for example\n");
    printf("  ip addr add %u.%u.%u.2/24 dev <interface>   (Linux)\n",
           device_ip[0], device_ip[1], device_ip[2]);
    printf("then ping ");
    print_address(device_ip);
    printf("\n\nEsc then s for counters.\n\n");
}

static void print_counters(void) {
    printf("\n");
    printf("link              %s\n", usb_ncm_link_up(&net) ? "up" : "down");
    printf("frames in / out   %lu / %lu\n",
           (unsigned long) counters.frames_in, (unsigned long) counters.frames_out);
    printf("arp requests      %lu answered %lu\n",
           (unsigned long) counters.arp_requests, (unsigned long) counters.arp_replies);
    printf("pings answered    %lu\n", (unsigned long) counters.pings);
    printf("frames ignored    %lu\n", (unsigned long) counters.ignored);
    printf("send failures     %lu %s\n",
           (unsigned long) counters.send_failures, counters.send_failures == 0 ? "ok" : "!!");
    printf("blocks rejected   %lu %s\n",
           (unsigned long) usb_ncm_blocks_rejected(&net),
           usb_ncm_blocks_rejected(&net) == 0 ? "ok" : "!!");
    printf("ntb in / out      %u / %u bytes\n", PICO_USB_NCM_NTB_IN_SIZE, PICO_USB_NCM_NTB_OUT_SIZE);

    if (have_peer) {
        printf("last peer         ");
        print_address(last_peer_ip);
        printf("\n");
    }

    printf("bus resets        %lu\n", (unsigned long) usb_device_get_stats()->bus_resets);
    printf("in buffer busy    %lu %s\n",
           (unsigned long) usb_device_get_stats()->in_buffer_busy,
           usb_device_get_stats()->in_buffer_busy == 0 ? "ok" : "!!");
    printf("buffer rearms     %lu %s\n",
           (unsigned long) usb_device_get_stats()->buffer_rearms,
           usb_device_get_stats()->buffer_rearms == 0 ? "ok" : "!!");
    printf("\n");
}

static void print_status(void) {
    printf("link %s, in %lu, out %lu, pings %lu",
           usb_ncm_link_up(&net) ? "up  " : "down",
           (unsigned long) counters.frames_in,
           (unsigned long) counters.frames_out,
           (unsigned long) counters.pings);

    if (have_peer) {
        printf(", peer ");
        print_address(last_peer_ip);
    }

    printf("\n");
}

/* Esc then one key, as in the cdc_serial example. Any other key closes it. */
static void handle_console_input(void) {
    static bool menu_open;
    static uint32_t menu_opened_ms;
    int c = usb_cdc_read_char(&console);

    if (c < 0) {
        if (menu_open && to_ms_since_boot(get_absolute_time()) - menu_opened_ms > MENU_TIMEOUT_MS) {
            menu_open = false;
        }
        return;
    }

    if (!menu_open) {
        if (c == 0x1B) {
            menu_open = true;
            menu_opened_ms = to_ms_since_boot(get_absolute_time());
            printf("\n[s] counters  [b] banner\n");
        }
        return;
    }

    menu_open = false;

    switch (c) {
        case 's':
            print_counters();
            break;

        case 'b':
            print_banner();
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

static void report_link_change(void) {
    bool up = link_state;

    link_pending = false;

    printf("link %s%s\n", up ? "up" : "down",
           up ? " - the host has brought the interface up" : "");

    if (up) {
        printf("waiting for ARP for ");
        print_address(device_ip);
        printf("\n");
    }
}

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID; see the note below */
        .product_id = 0x0004,
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet",
        .max_power_ma = 250,
    };
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const usb_ncm_callbacks_t ncm_callbacks = {
        .frame_received = on_ncm_frame,
        .data_interface_enabled = on_ncm_data_enabled,
    };
    static const usb_cdc_config_t cdc_config = {
        .name = "ncm_raw console",
    };
    static const usb_device_callbacks_t device_callbacks = {
        .configured = on_device_configured,
    };

    uint32_t next_status_ms = 0;

    led_init();

    /* Class instances register themselves, so the order here is the order
     * of the interfaces in the configuration descriptor */
    usb_cdc_init(&console, &cdc_config);
    usb_cdc_stdio_init(&console);
    usb_ncm_init(&net, &ncm_config);
    usb_ncm_set_callbacks(&net, &ncm_callbacks);
    usb_device_set_callbacks(&device_callbacks);

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
#endif

    while (true) {
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());

        if (banner_pending && usb_cdc_connected(&console)) {
            banner_pending = false;
            print_banner();
        }

        if (link_pending && usb_cdc_connected(&console)) {
            report_link_change();
        }

        handle_console_input();

        if (usb_cdc_connected(&console) && (int32_t) (now_ms - next_status_ms) >= 0) {
            next_status_ms = now_ms + STATUS_INTERVAL_MS;
            print_status();
        }

        /* Everything else happens in the USB interrupt: received frames go
         * to on_ncm_frame() and the replies are queued from there. An
         * application that would rather not work from the interrupt leaves
         * frame_received NULL and polls usb_ncm_frame_available() and
         * usb_ncm_read_frame() here instead. */
        tight_loop_contents();
    }
}

/*
 * The vendor and product id above, 1209:0004, is one of pid.codes' test
 * PIDs (https://pid.codes/1209/0001/). Anyone may use it for testing, but it
 * is not unique: do not use it on a device that is redistributed, sold or
 * manufactured. Get a PID of your own for that. Each example has its own
 * test PID, so that a host which has seen one does not apply its cached
 * answers to another; docs/HOST_WINDOWS.md lists them.
 *
 * It matters more here than elsewhere. Windows caches the result of the
 * Microsoft OS descriptor request against the vendor and product id, so a
 * pair that has been plugged into a machine before may never be asked
 * again - which means a clean test of whether UsbNcm.sys binds needs a
 * product id that machine has not seen (docs/HOST_WINDOWS.md, "Recovering
 * the machine").
 */
