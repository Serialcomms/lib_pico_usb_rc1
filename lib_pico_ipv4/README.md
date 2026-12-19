# lib_pico_ipv4

A bespoke IPv4 network stack for the RP2040 and RP2350, written for
[lib_pico_usb](../lib_pico_usb/)'s CDC-NCM
USB Ethernet and for light traffic use, e.g. console, simple web page etc. 

The design, RFC conformance and other documents are listed in
[docs/README.md](docs/README.md).

It runs in a Pico SDK async context. The USB interrupt marks a worker
pending, the worker reads the frames and answers them, and the application's
main loop has nothing to poll:

```c
static usb_ncm_t net;

static const ipv4_config_t ip_config = {           // no address until DHCP
    // fixed address instead: uncomment, and leave out ipv4_dhcp_start()
    // .address = IPV4_ADDRESS(192, 168, 7, 1), .netmask = IPV4_ADDRESS(255, 255, 255, 0),
};
static const ipv4_dhcp_config_t dhcp_config = {
    .hostname = "pico-ipv4",
};

usb_ncm_init(&net, NULL);
ipv4_usb_ncm_init(&net, &ip_config);
ipv4_dhcp_start(&dhcp_config);                      // lease from the host
usb_device_init(&device_config);

for (;;) {
    __wfi();
}
```

## Building

From the repository root:

```sh
cmake -S examples/ncm_webpage -B build -DPICO_BOARD=pico   # or pico2, pimoroni_tiny2350, ...
cmake --build build
```

`examples/ncm_sockets` builds the same way. Options: `-DUSB_IRQ_CORE=1` to
service USB on core 1; `-DDEVICE_HOSTNAME=pico-ipv4`;
`-DNTP_SERVER=pool.ntp.org` for `ncm_webpage`; `-DDEVICE_IP=...` (a
/24) to use a fixed address instead of DHCP (no DNS server, so no time).

### Visual Studio Code

Each example is a project for the Raspberry Pi Pico extension: open the
example's own folder (`examples/ncm_webpage`, not the repository root) and
use the extension's Compile, Run and Debug. It fetches SDK 2.3.1, toolchain
15_2_Rel1 and picotool 2.3.1, the versions named at the top of each
`CMakeLists.txt`.

- Board: the extension's Switch Board, which rewrites the `PICO_BOARD` line.
- Other options: from the integrated terminal, `cmake -B build
  -DDEVICE_HOSTNAME=bench-pico` and compile again. They stay in the build
  directory's cache.

The `.vscode` folders are the same in every example. Their paths assume the
extension's tools under `~/.pico-sdk`: ninja v1.13.2, CMake v4.3.4 and
OpenOCD 0.12.0+dev.

| LED | single | RGB (Tiny 2040, Tiny 2350) |
|---|---|---|
| no link | off | red |
| link up, no address yet (DHCP builds) | off | yellow |
| ready | on | green |
| ping answered, datagram echoed, TCP data | off for 100 ms | blue for 100 ms |

### ncm_webpage

The page of `examples/ncm_http` without its console: one HTML
page at `http://pico-ipv4.local/`, reloading every 5 s, with sections for
the clock, the board, the network and the counters. Address by DHCP, or
fixed with `-DDEVICE_IP`.

Current Windows 10 and 11 resolve `.local` names by mDNS; Linux needs
`avahi-daemon`, or systemd-resolved with mDNS enabled on the interface.

| | `ncm_http` | `ncm_webpage` |
|---|---|---|
| Main loop | polls the console | empty; all work is in the async context |
| Clock | always-on timer set by `pico_ipv4_sntp` | the same, hourly |
| Time zone | C library, if one is set | UTC only |
| mDNS name taken | tries `name-2` ... | the same |
| Console (USB serial, telnet, SSH) | yes | none |

`http_server.c` (request parsing, routing, response buffer, connection
slots) is the original's, unchanged in behaviour. `http_tcp.c` carries it on
`pico_ipv4_tcp` and was covered by the stack's own host test suite, not in this repository. Other options:
`-DHTTP_PORT`, `-DHTTP_REFRESH_SECONDS`, `-DHTTP_MAX_CONNECTIONS`,
`-DHTTP_BODY_MAX`, `-DHTTP_TEMPERATURE=0`.

Tested on a Tiny 2350 with the DHCP build, Ubuntu host, Edge browser: the page is served.

On RP2350 the clock runs from the low-power oscillator so that it survives a
reset; the page's "corrected by" figure after each hourly update is that
oscillator's drift. On RP2040 the RTC does not survive a reset.

### ncm_sockets

Services written as for any sockets host, with the usual headers and
blocking calls. The main loop sleeps in `poll()`, on the listening socket
and its clients together.

```sh
nc pico-ipv4.local 7                              # TCP echo, two clients at once
echo -n example.com | nc -u -w 8 pico-ipv4.local 9000   # "example.com is <its address>"
```

The UDP service runs on core 1 and calls `getaddrinfo()`; it is left out
when `-DUSB_IRQ_CORE=1` gives core 1 to USB. An echo client silent for 30 s
is dropped.

Tested on a Tiny 2350 with the DHCP build, Ubuntu host, by name
(`pico-ipv4.local`):

| Check | Result |
|---|---|
| TCP echo | pass |
| 100 KB echoed and compared | identical |
| Second client connects and is served while the first is idle | pass |
| Two 100 KB echoes at the same time | both identical |
| Three clients started together, places and backlog for two | all three echoed; the third connects when its SYN is sent again |
| Client silent for 30 s | dropped after 30.0 s |
| `getaddrinfo()` from core 1, `example.com` | address returned |

With the one-client version that came before: a dotted address is returned
unchanged without DNS, and an unknown name gives `getaddrinfo error 8`
(`EAI_NONAME`).

## Using the library

```c
static const ipv4_config_t ip_config = { .link_changed = on_link_changed };
static const ipv4_dhcp_config_t dhcp_config = { .hostname = "pico", .changed = on_address_changed };

ipv4_usb_ncm_init(&net, &ip_config);
ipv4_udp_bind(7, on_udp_echo, NULL);
ipv4_dhcp_start(&dhcp_config);
usb_device_init(&device_config);

for (;;) {
    __wfi();
}
```

TCP, a server that answers whatever it is sent:

```c
static uint16_t on_received(ipv4_tcp_connection_t *connection, const uint8_t *data, uint16_t len, void *context) {
    ipv4_tcp_send(connection, "hello\r\n", 7);
    ipv4_tcp_close(connection);
    return len;                         /* all of it taken */
}

static const ipv4_tcp_handlers_t handlers = { .received = on_received };

ipv4_tcp_init();
ipv4_tcp_listen(8080, &handlers, NULL);
```

An application that keeps what it receives in a buffer says how big the
buffer is, and the peer is offered that much and no more:

```c
static const ipv4_tcp_handlers_t handlers = { .received = on_received, .receive_space = sizeof(buffer) };

/* as the application empties the buffer */
ipv4_tcp_set_receive_space(connection, bytes_free);
```

Without `receive_space` the window is always `PICO_IPV4_TCP_RECEIVE_WINDOW`
(5840), which is right for an application that takes everything it is
offered. Sockets set it for themselves.

A name to an address, the time, and a name for the device:

```c
static void on_time(ipv4_sntp_result_t result, const ipv4_sntp_time_t *time, void *context) {
    if (result == IPV4_SNTP_OK) {
        /* time->unix_seconds, time->milliseconds: UTC now */
    }
}

static void on_resolved(ipv4_dns_result_t result, ipv4_address_t address, void *context) {
    if (result == IPV4_DNS_FOUND) {
        ipv4_sntp_request(address, on_time, NULL);
    }
}

static const ipv4_mdns_config_t mdns_config = { .hostname = "pico" };

ipv4_mdns_start(&mdns_config);                              /* pico.local */

/* in the DHCP changed callback, once bound */
ipv4_dns_set_server(ipv4_dhcp_lease()->dns_server);
ipv4_dns_resolve("pool.ntp.org", on_resolved, NULL);
```

A multicast group of the application's own: `ipv4_multicast_join(group)`,
then bind the UDP port as usual; datagrams arrive marked `broadcast`.

Handlers and callbacks run in the stack's async context. Thread code takes
the context lock around `ipv4_udp_send()` and the `ipv4_tcp_*()`,
`ipv4_multicast_*()`, `ipv4_dns_*()`, `ipv4_sntp_*()` and `ipv4_mdns_*()`
calls; see the headers.

Ported sockets code, from `main()` or the other core, never from a
callback:

```c
#include <sys/socket.h>                 /* link pico_ipv4_sockets_posix */
#include <netinet/in.h>

ipv4_tcp_init();
ipv4_sockets_init();

struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(8080) };
int listener = socket(AF_INET, SOCK_STREAM, 0);

bind(listener, (struct sockaddr *) &address, sizeof(address));
listen(listener, 1);

for (;;) {
    int client = accept(listener, NULL, NULL);      /* sleeps until one connects */

    send(client, "hello\r\n", 7, 0);
    close(client);
}
```

A connection request beyond the `listen()` backlog is ignored, not reset, as
on Linux: the client retries after a second and connects once `accept()`
has made room.

Without the POSIX headers the same calls are `ipv4_socket()`,
`ipv4_socket_bind()` and so on (`ipv4_sockets.h`). One thread
waits on several sockets with `poll()` or `select()`. Each socket costs `PICO_IPV4_SOCKET_RECEIVE_BUFFER` (2920) bytes.

## Other links

The stack sits on `ipv4_link_t` (`ipv4_link.h`): two functions
that move whole Ethernet frames, and events the driver raises.
`ipv4_usb_ncm.c` is the binding to lib_pico_usb's CDC-NCM driver. Two
members are optional:

| Member | For a link that |
|---|---|
| `transmit_pending()` | can tell whether the far end is taking frames (next section) |
| `multicast_filter()` | drops multicast frames it has not been told to pass, as a Wi-Fi chip does. The stack names each group's Ethernet address as groups are joined and left, so that mDNS and other group traffic arrives |

## Host interface taken down

A host that disables its end of the link sends the device nothing. The
stack takes the link as down in two cases, and as up when the case ends:

| Case | Sign | Time to down |
|---|---|---|
| Host interface down | frames wait 3 s with none read | 3 s with traffic, up to 8 s idle |
| Host address removed (Ubuntu's settings panel) | three ARP requests to the gateway, a second apart, with nothing received | 8 s from the last frame received |

With nothing arriving, the gateway is sent an ARP request every 6 s.
`PICO_IPV4_LINK_STALL_MS`, `PICO_IPV4_LINK_KEEPALIVE_MS` and
`PICO_IPV4_LINK_KEEPALIVE_MISSES` set the times; the second case needs a
gateway address. [DESIGN.md](docs/DESIGN.md#link-watch), *Link watch*.

## C standard

The library builds as C11 and as C23.

## Size

RP2040, SDK 2.3.1, Release, USB on core 0:

| Image | Flash | RAM |
|---|---|---|
| `ncm_webpage` (3 HTTP slots of 4 KB, always-on timer, ADC) | 101 KB | 46 KB |
| `ncm_sockets` (4 sockets, 3 connections, mDNS, DNS) | 82 KB | 42 KB |

The link watch is 524 bytes of that flash. These are the linker's totals,
which include the stack and heap reservations; [LWIP_COMPARISON.md](docs/LWIP_COMPARISON.md)
breaks the same `ncm_webpage` image down by module without them.

3.0 KB of the RAM is the stack's two frame buffers; each TCP connection is
a further 3.0 KB.

## Licence

BSD-3-Clause, see [LICENSE](LICENSE).
