/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ncm_sockets: a USB Ethernet adapter whose services are written as code
 * for any Berkeley sockets host would be, with <sys/socket.h> and blocking
 * calls:
 *
 *   TCP port 7    echo, for two clients at once, from one poll() loop in
 *                 main() on core 0
 *   UDP port 9000 a datagram holding a host name is answered with
 *                 its address as text, by getaddrinfo(), from a loop on
 *                 core 1 (when USB_IRQ_CORE is 0)
 *
 * A waiting call sleeps: nothing spins. Address by DHCP, or fixed with
 * -DDEVICE_IP=a.b.c.d (a /24), and the name <DEVICE_HOSTNAME>.local.
 *
 * The link and address callbacks run in the IP stack's async context: they
 * set the LED, and a new lease also sets the DNS server. The two loops
 * share no data: each has its own sockets.
 */

#include <stdio.h>
#include <string.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "usb_device.h"
#include "usb_ncm.h"
#include "ipv4_usb_ncm.h"
#include "ipv4_dhcp.h"
#include "ipv4_tcp.h"
#include "ipv4_dns.h"
#include "ipv4_mdns.h"

#include "led.h"

#if USB_IRQ_CORE == 1
#include "usb_multicore.h"
#endif

#define ECHO_PORT                       7
#define LOOKUP_PORT                     9000
#define NAME_BYTES                      64
#define CLIENT_SILENCE_SECONDS          30
#define ECHO_CLIENTS                    2
#define ECHO_BYTES                      256

static usb_ncm_t net;

/* ------------------------------------------------------------------------- */
/* Stack callbacks, in the async context: the LED                            */
/* ------------------------------------------------------------------------- */

static void show_state(void) {
    if (!ipv4_link_up()) {
        led_show(LED_NO_LINK);
    } else {
        led_show(ipv4_address() != 0 ? LED_READY : LED_NO_ADDRESS);
    }
}

static void on_link_changed(bool up, void *context) {
    (void) up;
    (void) context;

    show_state();
}

#if !defined(DEVICE_IP_A)

static void on_address_changed(bool bound, void *context) {
    (void) context;

    show_state();

    if (bound) {
        ipv4_dns_set_server(ipv4_dhcp_lease()->dns_server);
    }
}

#endif

/* ------------------------------------------------------------------------- */
/* Sockets code, as it would be written anywhere                             */
/* ------------------------------------------------------------------------- */

/* The backlog is as many as can be served. Clients that connect in the same
 * instant are all in their handshakes before poll() returns for the first;
 * one over the backlog is ignored and has to send its request again, a
 * second later. */
static int listening_socket(uint16_t port) {
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    int listener = socket(AF_INET, SOCK_STREAM, 0);

    if (listener < 0 || bind(listener, (struct sockaddr *) &address, sizeof(address)) < 0
        || listen(listener, ECHO_CLIENTS) < 0) {
        panic("no listening socket for port %u", port);
    }

    return listener;
}

/* One echo client: what it sent last, until all of that has gone back */
typedef struct {
    int fd;                             /* -1: free */
    char data[ECHO_BYTES];
    size_t len;
    size_t sent;
    absolute_time_t last_heard;
} echo_client_t;

static echo_client_t clients[ECHO_CLIENTS];

static echo_client_t *free_client(void) {
    for (unsigned i = 0; i < ECHO_CLIENTS; i++) {
        if (clients[i].fd < 0) {
            return &clients[i];
        }
    }

    return NULL;
}

static void drop_client(echo_client_t *client) {
    close(client->fd);
    client->fd = -1;
}

static void admit_client(int listener) {
    echo_client_t *client = free_client();
    int fd = accept(listener, NULL, NULL);

    if (fd < 0) {
        return;
    }

    client->fd = fd;
    client->len = 0;
    client->sent = 0;
    client->last_heard = get_absolute_time();
}

static bool has_data_to_return(const echo_client_t *client) {
    return client->sent < client->len;
}

/* Nothing more is read from a client until it has taken what it is owed,
 * so one that stops reading holds up only itself */
static void take_data(echo_client_t *client) {
    ssize_t len = recv(client->fd, client->data, sizeof(client->data), MSG_DONTWAIT);

    if (len <= 0) {
        drop_client(client);
        return;
    }

    client->len = (size_t) len;
    client->sent = 0;
    client->last_heard = get_absolute_time();
}

static void return_data(echo_client_t *client) {
    ssize_t len = send(client->fd, client->data + client->sent, client->len - client->sent, MSG_DONTWAIT);

    if (len < 0) {
        drop_client(client);
    } else {
        client->sent += (size_t) len;
    }
}

static void serve_client(echo_client_t *client, short events) {
    if ((events & (POLLERR | POLLNVAL)) != 0) {
        drop_client(client);
    } else if ((events & POLLOUT) != 0) {
        return_data(client);
    } else if ((events & (POLLIN | POLLHUP)) != 0) {
        take_data(client);
    }
}

static int64_t ms_of_silence_left(const echo_client_t *client) {
    int64_t silent_ms = absolute_time_diff_us(client->last_heard, get_absolute_time()) / 1000;

    return CLIENT_SILENCE_SECONDS * 1000ll - silent_ms;
}

/* A client that says nothing for a while is dropped, so that its place is
 * not held for ever */
static void drop_silent_clients(void) {
    for (unsigned i = 0; i < ECHO_CLIENTS; i++) {
        if (clients[i].fd >= 0 && ms_of_silence_left(&clients[i]) <= 0) {
            drop_client(&clients[i]);
        }
    }
}

/* How long poll() may sleep: until the first client has been silent too
 * long, or with no clients for as long as nothing happens (-1) */
static int ms_until_a_client_is_silent(void) {
    int64_t soonest = -1;

    for (unsigned i = 0; i < ECHO_CLIENTS; i++) {
        int64_t left = ms_of_silence_left(&clients[i]);

        if (clients[i].fd >= 0 && (soonest < 0 || left < soonest)) {
            soonest = left > 0 ? left : 0;
        }
    }

    return (int) soonest;
}

/* The listening socket is watched only while there is a place for whoever
 * it brings; a free place is an entry that poll() passes over */
static void watch(struct pollfd *watched, int listener) {
    for (unsigned i = 0; i < ECHO_CLIENTS; i++) {
        watched[i].fd = clients[i].fd;
        watched[i].events = has_data_to_return(&clients[i]) ? POLLOUT : POLLIN;
    }

    watched[ECHO_CLIENTS].fd = free_client() != NULL ? listener : -1;
    watched[ECHO_CLIENTS].events = POLLIN;
}

static void serve_ready(const struct pollfd *watched, int listener) {
    for (unsigned i = 0; i < ECHO_CLIENTS; i++) {
        if (watched[i].revents != 0) {
            serve_client(&clients[i], watched[i].revents);
        }
    }

    if (watched[ECHO_CLIENTS].revents != 0) {
        admit_client(listener);
    }
}

/* One thread, several sockets: asleep in poll() until one of them has
 * something, or a client has been silent too long. Never returns, so main()
 * ends here. */
static void __attribute__((noreturn)) tcp_echo(void) {
    struct pollfd watched[ECHO_CLIENTS + 1];
    int listener = listening_socket(ECHO_PORT);

    for (unsigned i = 0; i < ECHO_CLIENTS; i++) {
        clients[i].fd = -1;
    }

    for (;;) {
        watch(watched, listener);

        if (poll(watched, ECHO_CLIENTS + 1, ms_until_a_client_is_silent()) > 0) {
            serve_ready(watched, listener);
        }

        drop_silent_clients();
    }
}

#if USB_IRQ_CORE == 0

static int datagram_socket(uint16_t port) {
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    int s = socket(AF_INET, SOCK_DGRAM, 0);

    if (s < 0 || bind(s, (struct sockaddr *) &address, sizeof(address)) < 0) {
        panic("no datagram socket for port %u", port);
    }

    return s;
}

/* Waits for the resolver: up to seven seconds when nothing answers */
static void describe_address_of(const char *name, char *text, size_t size) {
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM };
    struct addrinfo *found;
    char address[INET_ADDRSTRLEN];
    int error = getaddrinfo(name, NULL, &hints, &found);

    if (error != 0) {
        snprintf(text, size, "%s: getaddrinfo error %d\n", name, error);
        return;
    }

    inet_ntop(AF_INET, &((struct sockaddr_in *) (void *) found->ai_addr)->sin_addr, address, sizeof(address));
    snprintf(text, size, "%s is %s\n", name, address);
    freeaddrinfo(found);
}

/* The name as sent, without the line ending a terminal adds */
static void end_name(char *name, ssize_t len) {
    name[len] = '\0';
    name[strcspn(name, "\r\n")] = '\0';
}

static void udp_lookup(void) {
    int s = datagram_socket(LOOKUP_PORT);

    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        char name[NAME_BYTES];
        char text[NAME_BYTES + 48];
        ssize_t len = recvfrom(s, name, sizeof(name) - 1, 0, (struct sockaddr *) &from, &from_len);

        if (len > 0) {
            end_name(name, len);
            describe_address_of(name, text, sizeof(text));
            sendto(s, text, strlen(text), 0, (struct sockaddr *) &from, from_len);
        }
    }
}

#endif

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

    return ipv4_dhcp_start(&dhcp_config);
}

#endif

static void network_init(void) {
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const ipv4_config_t ip_config = {
        .address = FIXED_ADDRESS,
        .netmask = FIXED_NETMASK,
        .link_changed = on_link_changed,
    };
    static const ipv4_mdns_config_t mdns_config = {
        .hostname = DEVICE_HOSTNAME,
    };

    usb_ncm_init(&net, &ncm_config);

    if (!ipv4_usb_ncm_init(&net, &ip_config)) {
        panic("no async context for the IP stack");
    }

    if (!addressing_start() || !ipv4_tcp_init() || !ipv4_mdns_start(&mdns_config)) {
        panic("network set-up failed");
    }

    ipv4_sockets_init();
}

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,                /* test PID: not for shipping */
        .product_id = 0x0008,
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet",
        .max_power_ma = 250,
    };

    led_init();
    network_init();

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
    multicore_launch_core1(udp_lookup);
#endif

    tcp_echo();
}
