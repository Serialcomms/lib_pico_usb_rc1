/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SSH client example. The device takes a static address on the USB Ethernet
 * link (192.168.137.2, host 192.168.137.1), connects to an SSH server on the
 * host, runs one command (or a shell) and prints the output on a UART
 * console. USB carries only the network link.
 *
 * Before building, set the things marked CHANGE below: the server's
 * address, user, and the SHA-256 fingerprint of its host key. The password is
 * not stored in the firmware: it is typed on the console at boot.
 * Until the fingerprint is right the device refuses the server, on purpose.
 *
 * Getting the fingerprint: it is the SHA-256 of the server's host key blob,
 * the value ssh-keygen -l prints in base64 after "SHA256:". As hex, on the
 * server:
 *
 *   cut -d' ' -f2 /etc/ssh/ssh_host_ecdsa_key.pub | base64 -d | sha256sum
 *
 * Or pin with verify_host_key instead.
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "usb_device.h"
#include "usb_ncm.h"
#include "usb_ncm_ssh.h"
#include "ipv4_usb_ncm.h"
#include "ipv4_tcp.h"

/* CHANGE: the server, on the link the host gives the device */
#define SSH_SERVER_IP           IPV4_ADDRESS(192, 168, 137, 1)  /* the host's end of the link */
#define SSH_SERVER_PORT         22

/* CHANGE: the login. Password authentication only. The password is read from
 * the console at runtime (see read_password_step), never compiled in. */
#define SSH_USER                "pi"
#define SSH_PASSWORD_MAX        63

/* CHANGE: what to run. Build with -DSSH_SHELL=1 for an interactive shell
 * instead; console keystrokes are then forwarded to it. */
#ifdef SSH_SHELL
#define SSH_COMMAND             NULL
#else
#define SSH_COMMAND             "seq 1 5000; echo END-OF-OUTPUT"
#endif

/* CHANGE: SHA-256 of the server's host key blob (see the note above).
 * All zeros matches no key, so the server is refused until this is set. */
static const uint8_t ssh_host_key_sha256[32] = { 0 };

static usb_ncm_t net;

static volatile bool link_ready;
static bool ssh_started;
static bool ssh_reported;

/* Static address: the link being up is the signal to start SSH. Runs in the
 * IP stack's async context; the main loop reads the flag. */
static void on_link_changed(bool up, void *context) {
    (void) context;
    link_ready = up;
}

static void on_device_configured(bool configured) {
    (void) configured;
}

/* Typed on the console. Nothing is echoed, so the password never appears on
 * screen; press Enter to finish. Non-blocking: called from the main loop. */
static char ssh_password[SSH_PASSWORD_MAX + 1];
static size_t ssh_password_len;
static bool password_prompted;
static volatile bool password_ready;

static void read_password_step(void) {
    if (password_ready) {
        return;
    }
    if (!password_prompted) {
        password_prompted = true;
        printf("ssh password for %s (typed, not shown): ", SSH_USER);
        fflush(stdout);
    }

    int c;
    while ((c = getchar_timeout_us(0)) != PICO_ERROR_TIMEOUT) {
        if (c == '\r' || c == '\n') {
            ssh_password[ssh_password_len] = '\0';
            printf("\n");
            fflush(stdout);
            password_ready = true;
            return;
        }
        if (c == '\b' || c == 0x7f) {
            if (ssh_password_len > 0) {
                ssh_password_len--;
            }
        } else if (c >= 0x20 && ssh_password_len < SSH_PASSWORD_MAX) {
            ssh_password[ssh_password_len++] = (char) c;
        }
    }
}

static void start_ssh(void) {
    static const usb_ncm_ssh_config_t config = {
        .server_ip = SSH_SERVER_IP,
        .port = SSH_SERVER_PORT,
        .user = SSH_USER,
        .password = ssh_password,
        .command = SSH_COMMAND,
        .host_key_sha256 = ssh_host_key_sha256,
    };

    ssh_started = usb_ncm_ssh_connect(&config);
    printf("ssh: connect to %lu.%lu.%lu.%lu%s\n",
           (unsigned long) (config.server_ip >> 24), (unsigned long) ((config.server_ip >> 16) & 0xFF),
           (unsigned long) ((config.server_ip >> 8) & 0xFF), (unsigned long) (config.server_ip & 0xFF),
           ssh_started ? "" : " (not started: check the configuration)");
}

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x1209,            /* test PID: not for shipping */
        .product_id = 0x000A,           /* its own: Windows caches per id */
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = "Pico SSH client",
        .max_power_ma = 250,
    };
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const usb_device_callbacks_t device_callbacks = {
        .configured = on_device_configured,
    };
    /* Static address: the host gives its end of the link 192.168.137.1 (set
     * on the host's NCM adapter), the device is .2. No DHCP or ICS needed. */
    static const ipv4_config_t ip_config = {
        .address = IPV4_ADDRESS(192, 168, 137, 2),
        .netmask = IPV4_ADDRESS(255, 255, 255, 0),
        .gateway = IPV4_ADDRESS(192, 168, 137, 1),
        .link_changed = on_link_changed,
    };
    uint8_t buf[128];

    stdio_init_all();               /* console on UART1 */
    printf("ssh_client: booted, console on UART1\n");
    usb_ncm_init(&net, &ncm_config);
    if (!ipv4_usb_ncm_init(&net, &ip_config) || !ipv4_tcp_init()) {
        panic("ssh_client: IP stack failed to start");
    }
    usb_device_set_callbacks(&device_callbacks);
    usb_device_init(&device_config);

    while (true) {
        usb_ncm_ssh_poll();
        read_password_step();

        if (link_ready && password_ready && !ssh_started) {
            link_ready = false;
            start_ssh();
        }

        uint32_t n;
        while ((n = usb_ncm_ssh_read(buf, sizeof buf)) > 0) {
            fwrite(buf, 1, n, stdout);
        }
        fflush(stdout);

#ifdef SSH_SHELL
        /* Console keystrokes to the remote shell. usb_ncm_ssh_write returns
         * 0 while the channel is not open, so keys typed too early are dropped. */
        if (ssh_started && usb_ncm_ssh_state() == USB_NCM_SSH_OPEN) {
            int c;
            while ((c = getchar_timeout_us(0)) != PICO_ERROR_TIMEOUT) {
                uint8_t ch = (uint8_t) c;
                usb_ncm_ssh_write(&ch, 1);
            }
        }
#endif

        if (ssh_started && !ssh_reported) {
            usb_ncm_ssh_state_t state = usb_ncm_ssh_state();
            if (state == USB_NCM_SSH_CLOSED || state == USB_NCM_SSH_FAILED) {
                ssh_reported = true;
                printf("\nssh: %s (%s), exit status %d\n",
                       state == USB_NCM_SSH_FAILED ? "failed" : "closed",
                       usb_ncm_ssh_error() ? usb_ncm_ssh_error() : "no error",
                       usb_ncm_ssh_exit_status());
            }
        }
    }
}
