# Comparison with lwIP

Static footprint of this stack against lwIP 2.2.1, each carrying the same
board web page over USB CDC-NCM.

## Images compared

| | lwIP image | This stack |
|---|---|---|
| Source | `ncm_http` from the earlier lwIP build of lib_pico_usb | `examples/ncm_webpage` |
| IP stack | lwIP 2.2.1 (pico-sdk 2.3.1 submodule), `NO_SYS=1`, raw API | `pico_ipv4` |
| Services | DHCP client, DNS, SNTP, mDNS, IGMP, HTTP page | same |
| Page server | `http_server.c` | same file |
| HTTP connections | 3 | 3 |
| Console | USB CDC serial, `printf` | none |
| Page buffer | 3584 bytes per connection | 4096 bytes per connection |

Both: pico-sdk 2.3.1, `CMAKE_BUILD_TYPE=Release`, USB on core 0, boards `pico`
(RP2040) and `pico2` (RP2350, Arm). This stack's figures were re-measured in
December 2026, with the link watch included; the lwIP figures are from the
last lwIP build.

The applications differ (console, clock code, page buffer), so the whole-image
figures ([Outside the stack](#outside-the-stack)) overstate the gap. The per-module tables separate the stack from the
rest and are the figures to use.

## Method

[`tools/map_footprint.py`](../tools/map_footprint.py) totals section sizes per
object file from the linker map and groups the objects by module.

- Flash: everything placed at 0x10000000 upward, plus the load image of `.data`.
- RAM: `.data` and `.bss`. Heap and stack reservations are excluded.
- Merged string constants are shared among the objects that contributed them.
- Totals agree with `arm-none-eabi-size` to within 60 bytes on all four images.

From the repository root, after building `examples/ncm_webpage` into `build/`:

```
python3 lib_pico_ipv4/tools/map_footprint.py build/ncm_webpage.elf.map
python3 lib_pico_ipv4/tools/map_footprint.py --files build/ncm_webpage.elf.map
```

## IP stack only

Bytes; RAM is static RAM.

### RP2040

| Module | lwIP flash | lwIP RAM | This stack flash | This stack RAM |
|---|--:|--:|--:|--:|
| TCP | 17,858 | 85 | 9,128 | 12,368 |
| IPv4, ARP, ICMP, IGMP, Ethernet | 10,329 | 151 | 8,880 | 3,650 |
| UDP | 2,613 | 6 | 1,068 | 72 |
| DHCP client | 7,338 | 69 | 4,722 | 160 |
| DNS client | 3,808 | 1,162 | 1,848 | 252 |
| SNTP client | 1,337 | 47 | 1,336 | 76 |
| mDNS responder | 16,532 | 876 | 4,463 | 220 |
| Link watch | none | none | 524 | 0 |
| Buffers, pools, timers, netif | 6,758 | 44,365 | in the rows above | in the rows above |
| NCM binding | 1,284 | 3,182 | 300 | 5 |
| **Stack total** | **67,857** | **49,943** | **32,269** | **16,803** |

### RP2350

| Module | lwIP flash | lwIP RAM | This stack flash | This stack RAM |
|---|--:|--:|--:|--:|
| TCP | 16,122 | 85 | 8,296 | 12,368 |
| IPv4, ARP, ICMP, IGMP, Ethernet | 9,609 | 151 | 8,384 | 3,650 |
| UDP | 2,469 | 6 | 1,048 | 72 |
| DHCP client | 7,462 | 69 | 4,548 | 160 |
| DNS client | 3,564 | 1,162 | 1,676 | 252 |
| SNTP client | 1,381 | 47 | 1,108 | 76 |
| mDNS responder | 15,384 | 876 | 4,187 | 220 |
| Link watch | none | none | 472 | 0 |
| Buffers, pools, timers, netif | 6,414 | 44,365 | in the rows above | in the rows above |
| NCM binding | 1,148 | 3,182 | 280 | 5 |
| **Stack total** | **63,553** | **49,943** | **29,999** | **16,803** |

This stack is 48% of lwIP's flash on RP2040 (47% on RP2350) and 34% of its
static RAM, as configured.

The DNS row for this stack includes `ipv4_dns_message.c`, which mDNS also uses.
lwIP's DHCP row includes `acd.c` (address conflict detection, 872 bytes).

## Where the RAM is

lwIP keeps packet and connection memory in shared pools, so its protocol rows
show almost none:

| lwIP | bytes |
|---|---|
| `memp.c`: `PBUF_POOL` 16 × 1536 and the control block pools | 27,703 |
| `mem.c`: heap, `MEM_SIZE` 16 KB | 16,415 |
| NCM glue: one frame in each direction | 3,182 |
| DNS table | 1,162 |
| mDNS | 876 |
| `stats.c` (`LWIP_STATS=1`) | 224 |

This stack has no pools and no heap; each module owns fixed storage:

| This stack | bytes |
|---|---|
| TCP: 4 connections, each a 2920-byte send buffer and its state | 12,368 |
| Stack: one receive frame, one transmit frame and its state | 3,352 |
| ARP, multicast, IP, ICMP, context | 298 |
| DNS, DHCP, mDNS, UDP, SNTP, NCM binding | 785 |

lwIP's 44 KB is a configuration choice of the lwIP image (`http_lwipopts.h`),
not a floor. A smaller `PBUF_POOL_SIZE` and `MEM_SIZE` would work for this
page; the figure shows what that example ships with, sized for 8 TCP control
blocks and a telnet or SSH console option.

Received TCP data is not buffered by this stack: it is handed to the
application from the receive frame, and what the application refuses is
retransmitted by the peer. The sockets layer adds a 2920-byte receive ring per
socket (`PICO_IPV4_SOCKET_RECEIVE_BUFFER`), which is not in these images.

## Outside the stack

Bytes; RAM is static RAM.

### RP2040

| Module | lwIP flash | lwIP RAM | This stack flash | This stack RAM |
|---|--:|--:|--:|--:|
| Application | 19,354 | 27,386 | 11,273 | 20,185 |
| USB device stack | 19,662 | 3,213 | 16,574 | 3,144 |
| Pico SDK | 20,939 | 2,278 | 23,206 | 2,640 |
| C library and compiler support | 27,642 | 2,228 | 19,641 | 2,228 |
| IP stack (table above) | 67,857 | 49,943 | 32,269 | 16,803 |
| Not assigned to a module | 144 | 48 | 176 | 16 |
| **Whole image** | **155,598** | **85,096** | **103,139** | **45,016** |

### RP2350

| Module | lwIP flash | lwIP RAM | This stack flash | This stack RAM |
|---|--:|--:|--:|--:|
| Application | 18,850 | 27,386 | 11,101 | 20,185 |
| USB device stack | 17,830 | 3,209 | 14,778 | 3,140 |
| Pico SDK | 15,235 | 1,259 | 17,499 | 1,853 |
| C library and compiler support | 27,002 | 3,204 | 2,272 | 980 |
| IP stack (table above) | 63,553 | 49,943 | 29,999 | 16,803 |
| Not assigned to a module | 56 | 16 | 80 | 8 |
| **Whole image** | **142,526** | **85,017** | **75,729** | **42,969** |

- Application: the lwIP image's `main.c` holds the console, its history buffer
  and the lwIP glue (on RP2350, 16,959 bytes of flash and 15,258 of RAM).
  Not a stack difference.
- USB device stack: the lwIP image also links the CDC serial class.
- C library: the lwIP image pulls in `malloc`, `printf` and the time functions
  on both chips. `ncm_webpage` needs none of them on RP2350. On RP2040 the SDK's
  RTC-backed `aon_timer` calls `mktime`, which brings in `tzset`, `sscanf` and
  `malloc`: 17 KB that has nothing to do with the IP stack.

## Source size

Lines of C, comments included, in the files linked into each image.

| | files | lines |
|---|---|---|
| lwIP 2.2.1 (core, IPv4, mDNS, SNTP) | 27 | 29,494 |
| lwIP NCM glue (`usb_ncm_lwip.c`) | 1 | 674 |
| This stack, without sockets | 20 | 7,302 |
| This stack, sockets layer | 6 | 2,118 |

lwIP's files carry IPv6 and other disabled options behind `#if`, so its line
count is larger than what is compiled.

## Structure

| | lwIP image | This stack |
|---|---|---|
| Driving the stack | `usb_ncm_lwip_poll()` in the main loop | async context workers; `main()` may sleep |
| Timers | `sys_check_timeouts()` from the poll | at-time workers |
| Packet memory | pbuf chains from a pool | one receive frame, one transmit frame |
| Dynamic allocation | lwIP heap and pools | none |
| Second core | caller must serialise all lwIP calls | async context lock; any core may call |
| Sockets API | not available with `NO_SYS=1` | `pico_ipv4_sockets`, blocking calls, `poll()` and `select()` from thread level |

## What lwIP does that this stack does not

- IP fragmentation and reassembly (available; disabled in the lwIP image too).
- TCP out-of-order segment queueing, on by default in lwIP. This stack drops
  out-of-order segments and relies on retransmission.
- TCP keepalive.
- mDNS service records (DNS-SD); this stack answers for its host name only.
- DHCP address conflict detection, link-local addressing, IPv6, PPP, SNMP and
  the other lwIP apps.
- More than one network interface.
- `LWIP_STATS` counters; this stack has its own counters, shown on the page.

See [DESIGN.md](DESIGN.md) and [RFCS.md](RFCS.md) for the full list of omissions.

## Not measured

Throughput, latency and stack depth were not compared. Both images serve the
page.
