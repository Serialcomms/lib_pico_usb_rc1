# Examples

Each example is a Raspberry Pi Pico VS Code extension project: open the
example's own folder (not the repository root), pick the board, build. From
the command line:

```sh
cd examples/cdc_serial
cmake -B build -DPICO_BOARD=pico2   # or pico, pico_w, pimoroni_pico_plus2_rp2350 ...
cmake --build build
```

The link prints flash and RAM use. The network examples need the host
set up first: [HOST_SETUP.md](HOST_SETUP.md).

Contents:

1. [cdc_serial](#1-cdc_serial)
2. [hid_joystick](#2-hid_joystick)
3. [ncm_raw](#3-ncm_raw)
4. [ncm_ntp](#4-ncm_ntp)
5. [ncm_http](#5-ncm_http)
6. [ncm_iperf](#6-ncm_iperf)
7. [ssh_client](#7-ssh_client)
8. [ssh_server](#8-ssh_server)
9. [msc_flash](#9-msc_flash)
10. [ncm_webpage](#10-ncm_webpage)
11. [ncm_sockets](#11-ncm_sockets)
12. [msc_disk](#12-msc_disk)

---

## 1. cdc_serial

A COM port / `ttyACM` / `cu.usbmodem` that echoes input and prints a status
line every five seconds. Press Esc, then `s` statistics, `c` line coding,
`l` LED, `d` / `r` toggle DCD / DSR, or `b` reboot to BOOTSEL. Keys only
act when typed singly, so pasted text never triggers them.
`-DCDC_BOOTSEL_ON_1200_BAUD=1` adds the 1200-baud BOOTSEL reset, so
`picotool load -f` needs no button. `-DUSB_CONNECT_DELAY_MS=N` (also in
`ncm_http`) waits N ms before connecting to the bus, standing in for slow
application setup.

## 2. hid_joystick

A 4-axis, 16-button joystick that drives itself: the stick traces a circle
and the buttons press in turn.

## 3. ncm_raw

A USB Ethernet adapter that answers ARP and ping by hand, with no TCP/IP
stack: `ping 192.168.7.1`. A CDC console shows counters. The host needs a
static address; the header comment has the commands for each OS. This is
the example for debugging the frame layer.

## 4. ncm_ntp

The device takes a DHCP lease from the host's shared or bridged network,
resolves `NTP_SERVER` (default `pool.ntp.org`) through the lease's DNS
server, and sets the always-on timer from the SNTP reply. It asks again
hourly, and a minute after a failure. The clock survives a warm reset, so a
board told the time once still reports it if the network fails later.

## 5. ncm_http

`ncm_ntp` plus a web server on TCP 80. One self-refreshing page shows the
clock and its source, board ID, MAC, chip and versions, the lease, frame
and HTTP counters, stack counters and on-chip temperature. It loads nothing
external (no CDN, script or favicon), since the device behind NAT cannot
reach one.

The page is at `http://rp2350.local/` (or `rp2040.local`) through mDNS, or
at the device's IP address shown on the console. Only the host can reach it
under NAT; [HOST_SERVER_ACCESS.md](HOST_SERVER_ACCESS.md) covers reaching
it from elsewhere.

The HTTP logic is in `http_server.c` with no IP stack in it, so the host
tests can call it; `http_tcp.c` connects it to lib_pico_ipv4's TCP. mDNS
answers for the host name only: lib_pico_ipv4 has no service records, so
the device does not appear in a Bonjour browser.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `HTTP_PORT` | 80 | TCP port |
| `HTTP_REFRESH_SECONDS` | 5 | Page auto-refresh; 0 turns it off |
| `HTTP_MAX_CONNECTIONS` | 3 | Connection slots; a browser opens two or three, each costs a page buffer |
| `HTTP_BODY_MAX` | 3584 | Page buffer per slot; the page is about 2.2 KB |
| `HTTP_WRITE_CHUNK_MAX` | 1460 | Cap on one `ipv4_tcp_send()`; set small to exercise split writes |
| `HTTP_TEMPERATURE` | 1 | Show the on-chip temperature; 0 leaves out the ADC |
| `HTTP_MDNS_NAME` | `rp2040` / `rp2350` | mDNS name, one label without `.local`; empty leaves mDNS out |
| `HTTP_CONSOLE` | `usb` | `telnet`: console on TCP port 23 instead of a USB serial port; `tcp`: the same, raw, for `nc`; `ssh`: SSH on port 22, needs `SSH_PASSWORD` |
| `SSH_USER`, `SSH_PASSWORD` | `pico`, none | `HTTP_CONSOLE=ssh` login; only the password's SHA-256 is built in |
| `NTP_SERVER` | `pool.ntp.org` | NTP server name, resolved through the lease's DNS server |

Example: `cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1`.

## 6. ncm_iperf

An iPerf 2 endpoint on lib_pico_ipv4 TCP: a listener on port 5001, and a
keypress that runs a test towards the lease's gateway (the host, under ICS
or NAT). `iperf -c <device> -r` and `-d` (both directions at once) work.
`IPERF_CONSOLE` selects `usb` (default), `uart` or `none`.

* It speaks **iPerf 2, not iperf3**. Install `iperf`.
* Full-speed USB carries at most 19 × 64-byte bulk transactions per 1 ms
  frame: **9728 kbit/s is the ceiling**, and 6 to 9 Mbit/s is the link
  working properly. The result line gives the percentage of that ceiling.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `IPERF_CONSOLE` | `usb` | `usb`, `uart` or `none` |
| `IPERF_CLIENT_SECONDS` | 10 | Length of a test started from the device |
| `IPERF_TCP_RECEIVE_WINDOW` | library default | `PICO_IPV4_TCP_RECEIVE_WINDOW` |
| `IPERF_TCP_SEND_BUFFER` | 5840 | `PICO_IPV4_TCP_SEND_BUFFER` |
| `IPERF_NCM_TX_QUEUE_SIZE` | 8192 | `PICO_USB_NCM_TX_QUEUE_SIZE` |
| `IPERF_NCM_NTB_IN_SIZE`, `IPERF_NCM_NTB_OUT_SIZE` | 8192, 4096 | NTB sizes |
| `DEVICE_IP`, `DEVICE_GATEWAY` | none (DHCP) | Fixed address; the gateway is the device-started test's target |
| `IPERF_COPY_TO_RAM` | 0 | Run from RAM rather than XIP |

### Results

To be measured on this version. The stack's simpler iPerf endpoint, used
during its development, measured 7110 kbit/s host to device and 7910 device
to host on a Tiny 2350 with a 5840-byte send buffer. The NCM sizes above are the optimum
measured with this library's earlier stack: an 8192-byte TX queue lets
transmit aggregate, NTB IN 8192 helps transmit, and NTB OUT 4096 is the
knee for receive, since Linux puts two datagrams in a 4096 block.

Example: `cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1`.

## 7. ssh_client

Connects to an SSH server on the host and prints the output of
`seq 1 5000; echo END-OF-OUTPUT`, or with `-DSSH_SHELL=ON` opens a shell
and forwards console keys to it. The console is UART1 (GP4 TX, GP5 RX),
so USB carries only the network link. The password is typed on the
console at boot, without echo; it is not in the firmware.

* **Addressing.** Static: the device is 192.168.137.2, the host
  192.168.137.1, set by hand on the host's NCM adapter. No DHCP or ICS.
* **Before building.** Set `SSH_USER` and `ssh_host_key_sha256` in
  `main.c`. The fingerprint is all zeros until then, so the server is
  refused. [USING.md](USING.md#12-ssh-client) has the command that prints
  it.
* **Server.** OpenSSH with an ECDSA host key and password logins, listening
  on 192.168.137.1:22. Under WSL that means a port forward from the
  Windows address to WSL and a firewall rule for it.
* **One connection per boot.** After a close or failure, reset the board.

Tested on RP2040 and RP2350 against OpenSSH: exec, a 5000-line command,
wrong password refused, and an interactive shell. Re-tested on
lib_pico_ipv4 on Ubuntu (Tiny 2350).

## 8. ssh_server

The device as a USB network adapter with an SSH console and nothing else:
DHCP from the host, mDNS for the name, and `pico_usb_ncm_sshd` for the
session ([USING.md](USING.md#13-ssh-console-server)). No HTTP server and no
serial port.

```sh
cd examples/ssh_server
cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 -DSSH_PASSWORD=...
cmake --build build
ssh pico@rp2350.local
```

The host key and the password's SHA-256 can be read from the board's
flash, and the plaintext password stays in `build/CMakeCache.txt`
([USING.md](USING.md#security-what-a-flash-read-reveals)). Fine on a desk;
a production device needs secure boot and OTP.

After login the banner gives the firmware version, the board's unique id
and the SSH session's details; single keys show more:

| Key | Shows or does |
|---|---|
| `b` | Board: chip and revision, core, clock, flash and RAM use, main stack, die temperature, uptime, last reset, firmware and SDK versions |
| `n` | Network: link, device MAC, address, netmask, gateway, DNS, lease age, hostname, mDNS name, frame counters |
| `s` | SSH: login, host key fingerprint, key exchange and its time, cipher and MAC, session length, counters |
| `u` | USB: configured state and address, interrupt core, controller counters |
| `r`, `B` | Reboot, or reboot into BOOTSEL; the host sees the link go down first |
| `q` | Log out from the device side; the client exits with status 0 |
| `h` | Help |

* **First boot.** Creates the host key and stores it in flash. Compare the
  fingerprint the client shows on first connection with `s`.
* **LED.** Dark without a link, blinking while waiting for an address,
  steady once addressed, with a short dark pulse each second while someone
  is logged in.
* **mDNS.** The host name only, no service record. A name already taken
  on the network becomes the name with the last four digits of the board
  id.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `SSH_PASSWORD` | none | Required; only its SHA-256 is built in |
| `SSH_USER` | `pico` | Login name |
| `MDNS_NAME` | `rp2040` / `rp2350` | mDNS name, one label without `.local`; empty leaves mDNS out |
| `UF2_VERSION` | `V01` | Suffix of the `.uf2` copy, also shown on the banner |
| `DEVICE_VERSION` | `0x0100` | USB `bcdDevice`; bump to get past a failure Windows has cached |

Size: 139 KB of flash and 42 KB of RAM on RP2040, 127 KB and 44 KB on
RP2350.

## 9. msc_flash

A USB disk in the board's own flash, with a CDC serial console:
`pico_usb_msc_flash` ([USING.md](USING.md#14-mass-storage)). The first boot
finds the disk blank and formats it FAT12, labelled with the chip
(`RP2040-DISK` or `RP2350-DISK`); after that it keeps its files across
reboots and UF2 updates.

```sh
cd examples/msc_flash
cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1
cmake --build build
```

Opening the serial port shows the disk's state; single keys show more:

| Key | Shows or does |
|---|---|
| `d` | Disk: state, flash range, size, idle write-back time, command, block and flash counters |
| `b` | Board: chip, clock, flash map (program, free, disk, reserved), static RAM, firmware |
| `u` | USB: configured state and address, controller counters |
| `s` | Write back the cache now |
| `e`, `i` | Eject the disk from the host's view, and insert it again |
| `w` | Write-protect the disk, or allow writes again; the host is told |
| `F` | Format: asks for `y`, ejects, writes an empty FAT12, inserts |
| `r`, `B` | Reboot, or reboot into BOOTSEL; the command in progress finishes and the cache is written back first |
| `h` | Help |

* **LED.** On while the disk is present, off for a moment on each
  transfer.
* **Main loop.** Only the console: the flash work runs in the mass storage
  driver's async context, in a low-priority interrupt.
* **Unmount first.** Eject on the host before `e`, `w` or `F`; the device
  cannot tell whether the host has it mounted.
* **Host eject notice.** The console prints a line when the host ejects
  the disk (START STOP UNIT), and again when it is back.
* **Write speed.** Each new 4 KB sector written costs an erase, about
  45 ms: expect tens of KB/s writing, several hundred KB/s reading.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `MSC_FLASH_SIZE` | `524288` | Disk size in bytes, a multiple of 4096; changing it moves the disk |
| `MSC_FLASH_READ_ONLY` | `OFF` | Start with the disk write-protected |
| `UF2_VERSION` | `V01` | Suffix of the `.uf2` copy, also shown on the banner |
| `DEVICE_VERSION` | `0x0100` | USB `bcdDevice`; bump to get past a failure Windows has cached |

Size: 48 KB of flash and 15 KB of RAM on RP2040, 43 KB and 16 KB on
RP2350.

## 10. ncm_webpage

`ncm_http` cut down to the page: one self-refreshing HTML page of the
clock, board, network and counters at `http://pico-ipv4.local/` or the
device's address. There is no console and the main loop is empty: HTTP,
the page, the clock and the LED all run in lib_pico_ipv4's async context
on core 0. `USB_IRQ_CORE=1` moves only the USB interrupt.

The address comes by DHCP, or from `-DDEVICE_IP` (a /24). With DHCP the
lease's DNS server resolves `NTP_SERVER` and SNTP sets the always-on
timer, hourly; after a failure the retry interval doubles from a minute,
and a server answering RATE is asked half as often. With a fixed address
there is no DNS server, so the clock is set only if the timer kept it
through a restart. Times are UTC.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `DEVICE_HOSTNAME` | `pico-ipv4` | DHCP host name and `<name>.local` |
| `DEVICE_IP` | none (DHCP) | Fixed address in a /24 |
| `NTP_SERVER` | `pool.ntp.org` | NTP server name |
| `HTTP_PORT` | 80 | TCP port |
| `HTTP_REFRESH_SECONDS` | 5 | Page auto-refresh; 0 turns it off |
| `HTTP_MAX_CONNECTIONS` | 3 | Connection slots |
| `HTTP_BODY_MAX` | 4096 | Page buffer per slot |
| `HTTP_TEMPERATURE` | 1 | Show the die temperature; 0 leaves out the ADC |
| `USB_IRQ_CORE` | 0 | Core for the USB interrupt |
| `UF2_VERSION` | `V01` | Build label shown on the page |

Size: 76 KB of flash and 45 KB of RAM on RP2350.

## 11. ncm_sockets

Services written as for any Berkeley sockets host, with `<sys/socket.h>`,
`<poll.h>` and blocking calls, on lib_pico_ipv4's POSIX layer
(`pico_ipv4_sockets_posix`). A waiting call sleeps; nothing spins.

* **TCP port 7:** echo for two clients at once, from one `poll()` loop in
  `main()` on core 0. A client silent for 30 s is dropped.
* **UDP port 9000:** a datagram holding a host name is answered with its
  address as text, from `getaddrinfo()`, in a loop on core 1. Left out
  when `-DUSB_IRQ_CORE=1` gives core 1 to USB.

The two loops share no data: each has its own sockets. The stack's
callbacks only set the LED.

```sh
nc pico-ipv4.local 7                                     # TCP echo
echo -n example.com | nc -u -w 8 pico-ipv4.local 9000    # "example.com is ..."
```

Address by DHCP, or fixed with `-DDEVICE_IP` (a /24); `DEVICE_HOSTNAME`
(default `pico-ipv4`) names it in DHCP and mDNS. With a fixed address
there is no DNS server, so name lookups other than dotted addresses fail.

Size: 75 KB of flash and 43 KB of RAM on RP2350.

## 12. msc_disk

`msc_flash` without the console: the same disk in the board's own flash,
and one mass storage interface, nothing else
([USING.md](USING.md#14-mass-storage)). With the same `MSC_FLASH_SIZE` the
two find the same files, so a board can move between them.

```sh
cd examples/msc_disk
cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1
cmake --build build
```

* **LED.** On while the disk is present, off for a moment on each
  transfer.
* **Main loop.** Only the LED: the flash work runs in the mass storage
  driver's async context, in a low-priority interrupt.
* **No eject, format or write-protect at run time.** Those are console
  keys in `msc_flash`. The host can still eject the disk.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `MSC_FLASH_SIZE` | `524288` | Disk size in bytes, a multiple of 4096; changing it moves the disk |
| `MSC_FLASH_READ_ONLY` | `OFF` | Write-protect the disk |
| `DEVICE_VERSION` | `0x0100` | USB `bcdDevice`; bump to get past a failure Windows has cached |

Size: 32 KB of flash and 13 KB of RAM on RP2040, 29 KB and 13 KB on
RP2350.
