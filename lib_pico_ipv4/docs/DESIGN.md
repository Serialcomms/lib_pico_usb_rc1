# Design

## Goals

* IPv4 for one Ethernet-like link, initially lib_pico_usb's CDC-NCM.
* Event-driven: no polling loop in the application.
* Light use. Fixed, small tables; one frame buffer each way; no heap.
* Bottom-up: each layer complete and tested before the next.

## Layers

```
 application                              ipv4_udp_bind(), ipv4_udp_send()
 ---------------------------------------------------------------------
 sockets     sockets/, posix/   Berkeley sockets for thread code; optional (pico_ipv4_sockets)
 mDNS        mdns/              responder; optional (pico_ipv4_mdns)
 SNTP        sntp/              client; optional (pico_ipv4_sntp)
 DNS         dns/               stub resolver; optional (pico_ipv4_dns)
 TCP         tcp/               optional (pico_ipv4_tcp)
 DHCP        dhcp/ipv4_dhcp.c   client; optional (pico_ipv4_dhcp)
 UDP         ipv4_udp.c         bound ports, checksum, port unreachable
 IGMP        ipv4_multicast.c   group table, IGMPv2 host; idle until a join
 ICMP        ipv4_icmp.c        echo reply, destination unreachable
 IPv4        ipv4_ip.c          validate, deliver; header, next hop
 ARP         ipv4_arp.c         table, request, reply, ageing
 Ethernet    ipv4_ethernet.c    claim callback, type dispatch, header
 ---------------------------------------------------------------------
 stack       ipv4_stack.c       async context workers, link state
 link        ipv4_link.h        read_frame / write_frame, optional
                                transmit_pending / multicast_filter, four events
 ---------------------------------------------------------------------
 binding     ipv4_usb_ncm.c     lib_pico_usb CDC-NCM
```

The stack is a singleton: one link, one address.

## Context model

All stack state belongs to one async context. Two workers, and one more
for each timer an optional module keeps:

| Worker | Kind | Woken by | Does |
|---|---|---|---|
| service | when-pending | link events | applies a link change, reads up to `PICO_IPV4_FRAMES_PER_PASS` frames |
| tick | at-time, 1 s | armed when an ARP entry is stored, resolved or pending | ages ARP entries; not re-armed when the table is empty |
| DHCP timer | at-time, one-shot | armed by the client for its next event only | retransmits, renews, rebinds, expires the lease |
| TCP timer, per connection | at-time, one-shot | armed while data is unacknowledged, half-closed, or lingering | retransmits, probes, gives up, frees |
| IGMP report timer, per group | at-time, one-shot | armed by a join, a query, link-up or an address change | sends the group's membership report |
| DNS timer, per question | at-time, one-shot | armed while the question is outstanding | repeats the question, gives up |
| SNTP timer | at-time, one-shot | armed while a request is outstanding | times the request out |
| mDNS timer | at-time, one-shot | armed while probing or announcing, or with an answer held back | next probe, next announcement, held answer |

Link events come from the driver's interrupt:

| Event | In the interrupt | In the worker |
|---|---|---|
| `ipv4_link_frames_available()` | marks service pending | `read_frame()` until it returns 0 |
| `ipv4_link_write_ready()` | sets flag, marks service pending | clears flag, tells TCP |
| `ipv4_link_transmit_progress()` | counts | nothing; the link watch reads the count at its next pass |
| `ipv4_link_state_changed(up)` | stores state, sets flag, marks service pending | clears flag, reads state, applies if changed |

`async_context_set_work_pending()` is the only async context call made
from the interrupt.

The default context (`ipv4_default_context()`) is a threadsafe background
context owned by this library and shared with nothing. Its workers run in
a low-priority interrupt on the core that called `ipv4_init()`. It claims
one user IRQ, plus a hardware alarm when the default alarm pool belongs to
the other core. An application may pass a context of its own in
`ipv4_config_t.context`.

Consequences for code above the stack:

* Protocol, UDP and TCP handlers, `link_changed`, `echo_answered`, the
  DHCP `changed` callback and the DNS, SNTP and mDNS callbacks run in that
  low-priority interrupt: no blocking, no long computation.
* `ipv4_output_*()`, `ipv4_udp_*()`, `ipv4_tcp_*()`, `ipv4_multicast_*()`,
  `ipv4_dns_*()`, `ipv4_sntp_*()`, `ipv4_mdns_*()` and
  `ipv4_icmp_send_unreachable()` are for the context only. From thread code, take the context lock or use
  `async_context_execute_sync()`.
* `async_context_execute_sync()` and the lock must not be used with
  interrupts disabled, or from an interrupt of higher priority than the
  context's.

## Races and timing

| Hazard | Handling |
|---|---|
| USB interrupt on core 1, context on core 0 | Frames cross in the NCM driver's own single-producer, single-consumer ring; the context is the only reader. No stack state is shared. |
| Frame arrives after the worker's last (empty) read | The interrupt marks the worker pending again; the context clears `work_pending` before calling the worker, so the mark is not lost. |
| Link changes twice before the worker runs | Flag cleared before the state is read; only the latest state is applied. Down-then-up with no run in between is no change. |
| Burst of frames | Bounded per pass; the worker re-marks itself and yields to other workers. Unread frames stay in the driver, which NAKs the host. |
| Frame buffer reused under a parser | Frames are copied out by `read_frame()`. Parsing in place in the NCM receive block was rejected: SET_INTERFACE resets that block from the interrupt, under a parser running at lower priority or on the other core. |
| Cross-core wake latency | `set_work_pending` from the other core goes through an alarm on the context's core. One per NTB. |
| Transmit progress counted in the interrupt, read by the link watch | One writer; a 32-bit read. The watch reads the count before it asks whether frames are pending, so a packet taken between the two shows as progress on the next pass. |
| NCM transmit state read from the other core | `usb_ncm_transmit_idle()` reads queue, block and endpoint in the order a frame moves. It can read idle for the moment a frame is between queue and block; the watch then counts one second less of stall. |
| `ipv4_set_addresses()` against the worker | Takes the context lock. |
| `ipv4_init()` against link events | Events are ignored until `ipv4_stack.context` is set, last. Call before `usb_device_init()`. |
| Module state against the stack | IGMP, DNS, SNTP and mDNS keep their state in the same context and touch it only from its workers, UDP handlers and listeners. Nothing of theirs is written from an interrupt or read from the other core. |
| A listener that sends | Link and address listeners run inside the worker or handler that caused the change. IGMP sends its report from there; mDNS only arms its timer. Either may overwrite the transmit frame, so a caller of `ipv4_stack_apply_addresses()` builds nothing before it that it sends after. |
| Callback that asks again | DNS and SNTP free their entry and port before calling back, so the callback may start the next request. |
| Socket call against the stack | A call takes the context lock for every read and write of socket state; callbacks run inside it. |
| Event between a call's check and its sleep | Each side of each socket has a binary semaphore. A release with no waiter leaves the permit, so the sleep returns at once. A leftover permit only causes one more try. |
| Reader and writer of one socket on two cores | Separate semaphores for receive and send; every event releases both. |
| Two threads otherwise on one socket | Not supported; documented in `ipv4_sockets.h`. |
| Two threads in `poll()` or `select()` at once | A semaphore for each core, indexed by `get_core_num()`. Each thread evaluates its own descriptors under the lock, so they may overlap. |
| Socket closed under a call waiting on it | Each descriptor counts its closes; the woken call sees the count changed and fails with `EBADF`, even if the descriptor is in use again. |
| Socket call from an async context worker or callback | Cannot sleep, since nothing can run until it returns. Workers run in the context's interrupt, or at thread level inside the outermost release of the lock; so both `__get_current_exception()` and the lock's nesting count are checked, and the call fails with `EAGAIN` where it would have waited. The count is known only for `ipv4_default_context()`. |
| Socket call from any other interrupt handler | Not supported, as for every async context call: the SDK's lock is owned by core, so a handler that interrupts thread code inside the stack would enter it. |
| DHCP stopped or restarted from its `changed` callback | Starts and stops are counted; code that called the callback checks the count and leaves the state alone if it moved. |
| `errno` with sockets on both cores | The C library's, one for the program. A thread that needs the code reads it straight after the call; a call on the other core can overwrite it in between. |
| Connection outliving its socket | `close()` clears the connection's context; the callbacks ignore a connection with none, and the stack finishes it. |
| Module state across `ipv4_init()` | `ipv4_init()` clears the UDP, protocol and listener tables. DHCP, DNS, SNTP, mDNS and TCP each register a reset hook, called first, which takes their at-time workers out of the old context. DNS, SNTP and mDNS then compare `ipv4_stack_generation()` with the value they last saw and discard their state when it differs; DHCP is left stopped; the group table is cleared by `ipv4_init()` itself. |

## Link watch

A USB host says nothing to the device when its network interface is taken
down or loses its address, and the NCM driver's link stays up. Two cases,
both seen from Ubuntu:

| Host action | What the device can see |
|---|---|
| Interface down (`ip link set down`): `usbnet_stop()` cancels its transfers and leaves the data interface on alternate setting 1 | the bulk IN endpoint is no longer read |
| Connection turned off in the settings panel: NetworkManager removes the address and leaves the interface up | frames are read, and nothing comes back |

A link may provide `transmit_pending()` and call
`ipv4_link_transmit_progress()` when the far end takes something. For such
a link `ipv4_link_watch.c` runs once a second while the driver's link is
up, and looks for each case.

Stalled:

| Frames pending | Progress since last pass | Result |
|---|---|---|
| no | - | far end taking |
| yes | yes | far end taking |
| yes | no | stall time counts up |

After `PICO_IPV4_LINK_STALL_MS` (3000) of stall the link is taken as down.
The frames stay in the driver; the first progress after that, which is the
host reading again, brings the link up.

Silent: after `PICO_IPV4_LINK_KEEPALIVE_MS` (5000) with no frame received
the watch sends an ARP request for the gateway, unicast once its address is
known (RFC 1122 2.3.2.1). Any frame received counts as the answer. With
none, the request is repeated a second later, and after
`PICO_IPV4_LINK_KEEPALIVE_MISSES` (3) in a row the link is taken as down:
8 s from the last frame received. The gateway is then asked every 5 s, and
the next frame received, of any kind, brings the link up. DHCP gives up its
address with the link, so the watch keeps the gateway it last saw.

Without a gateway the request is for the stack's own address and no answer
is looked for; it still gives a stall something to show on. Without an
address or a remembered gateway none is sent.

Down from either cause is the same to the rest of the stack as a link
event: ARP is flushed and the link listeners and `link_changed` are told.
The driver's own link going down and up restarts the watch.

The NCM binding reports progress from the driver's count of bulk IN packets
read (`usb_ncm_packets_taken()`), since `tx_space_available` is also called
when a frame is queued.

Cost: one timer a second while the link is up, and one 60-byte frame each
way every 6 s on a link with nothing else arriving.

## Buffers

One receive frame and one transmit frame, each `PICO_IPV4_MTU + 14` bytes,
inside `ipv4_stack`. A handler reads its packet from the first and builds
any reply in the second (`ipv4_output_payload()`), so a reply may quote its
request without a third buffer.

Copies, NCM: receive DPRAM -> NTB -> rx frame; transmit tx frame -> NCM
queue -> NTB -> DPRAM.

An ARP request overwrites the transmit frame. That is the packet-drop on an
ARP miss described below, made explicit.

## Ethernet

Every frame with a whole Ethernet header is offered to `claim_frame` first,
whatever it contains;
non-IP protocols (DECnet, LAT) are taken there. Then: unicast to another
station is dropped (a bridging host forwards it), and the type selects ARP
or IPv4. Sent frames are zero-padded to 60 bytes (RFC 894): the host may
bridge them to a real Ethernet. IPv4 is told whether the frame came to a
group address.

## ARP

* Table of `PICO_IPV4_ARP_TABLE_SIZE` (4). Full: the resolved entry longest
  unconfirmed is replaced, the gateway's excepted.
* Requests in progress hold at most half the table; a request beyond that
  is not sent. Packets from invented sources each draw a reply and so a
  request, and would otherwise push out every real neighbour.
* Ignores a sender whose hardware address is a group address.
* Learns a new sender only from ARP addressed to this host; refreshes a
  known sender from any ARP packet.
* An entry's age restarts on any IPv4 packet from the same address and
  station; the gateway's on any packet from beyond the link that comes from
  its station. Expiry at `PICO_IPV4_ARP_AGE_SECONDS` (300).
* No packet queue. A send to an unresolved neighbour sends the request,
  drops the packet (`arp_misses`) and returns false. A host that speaks
  first has always asked first, so replies do not miss in practice.
* A request leaves a pending entry in the table for two ticks (1 to 2 s).
  While it is there, further requests for that address are not sent
  (`arp_requests_suppressed`): RFC 1122's one a second per destination.
  The reply resolves the entry at once.
* A pending entry is never replaced. A new entry takes a free slot, else
  the oldest resolved one; with every slot pending, a request is not sent
  and a new sender is not learned until one expires.
* Address conflicts are counted, not defended.
* Link down flushes the table.

## IPv4

Input checks, in order: version and lengths against the bytes received,
header checksum, source not broadcast/multicast/loopback, destination this
host, a broadcast or a joined multicast group, not a fragment, not a
unicast destination in a broadcast or multicast frame, options well-formed
and without a source route. Each failure has a counter. Other options are
skipped. A packet to a group is delivered marked as broadcast, so nothing
answers it with an ICMP error.

With no address configured, any destination is accepted (the link has
already filtered by station), nothing is answered, and broadcasts can be
sent from 0.0.0.0. This is for the DHCP client.

Output: 20-byte header, DF set, identification 0 (RFC 6864), TTL
`PICO_IPV4_DEFAULT_TTL`, or 1 to a multicast group. `ipv4_ip_send()`
(internal) takes another TTL, and can add the one option ever sent, Router
Alert, by moving the payload up four bytes; IGMP uses both. Next hop is the destination if on-link, else the
gateway. Broadcast and multicast destinations map straight to a station
address.

## ICMP

Echo requests are answered unless sent to a broadcast address. Destination
unreachable is sent for an unregistered protocol, and is available to
transports for port unreachable. A received destination unreachable is
passed to the error listener of the protocol it quotes (TCP has one; UDP
does not).

## UDP

A table of `PICO_IPV4_UDP_PORTS` (6) bound ports, each with a handler. No
sockets and no receive queue: the handler is called with the datagram still
in the receive frame, and may build its answer in the transmit frame
meanwhile. A datagram for an unbound port is answered with port
unreachable. Checksums are always sent and, when present, checked.

A send to a neighbour not yet resolved is dropped for an ARP request, as at
the IP layer; the caller repeats it.

`ipv4_udp_bind_ephemeral()` binds a random port from 49152 to 65535 for a
client that holds it only while its answer is outstanding (DNS, SNTP).
`ipv4_udp_send_with_ttl()` is `ipv4_udp_send()` with the TTL given (mDNS
sends with 255).

## Multicast and IGMP

Sending to a group needs no state. Receiving needs the group joined:
`ipv4_multicast_join()` puts it in a table of `PICO_IPV4_MULTICAST_GROUPS`
(2), after which IP input accepts it. 224.0.0.1 is accepted while any group
is joined, for queries. Joins are counted.

The NCM driver is not told. Whatever the host sends arrives, and the
Ethernet layer accepts any group-addressed frame; IP drops the groups not
joined.

A link that filters multicast frames by destination itself, as the CYW43439
does, is told through the optional `multicast_filter()` of `ipv4_link_t`:
without it a query to 224.0.0.251 never reaches the stack. The address is
the group's Ethernet one (RFC 1112 section 6.4), which keeps the low 23
bits of the group, so 32 groups share each.

| When | Link asked to |
|---|---|
| first join of a group, no other joined group at the same address | pass the address |
| last leave of a group, no other joined group at the same address | stop passing it |
| `ipv4_init()` with groups still joined | stop passing each address, on the link being replaced |
| 224.0.0.1 | never; the link passes 01:00:5E:00:00:01 from the start |

Towards the host, lib_pico_usb applies the host's
SET_ETHERNET_PACKET_FILTER (`PICO_USB_NCM_HOST_PACKET_FILTER`, on by
default): a multicast frame is passed only if the host has asked for
multicast, as a host with an address on the interface does. A host that has
not will see no mDNS announcements or IGMP reports; `usb_ncm_packet_filter()`
shows what it asked for.

IGMPv2, host side (RFC 2236), so that a snooping switch or a multicast
router on a bridged network keeps forwarding the group:

* Join: a report at once and a second after a random time up to 10 s. The
  same on link-up and on an address change.
* Query (general or for the group): a report after a random time up to the
  query's maximum response time, unless one is already due sooner.
* Another member's report for the group cancels the one due.
* Leave: a Leave Group message to 224.0.0.2, always.
* Messages go with TTL 1 and Router Alert. Nothing is sent without an
  address.

Version 2 rather than 3: source filtering is not needed, a version 3
querier accepts version 2 reports, and the host side is a third the size.

None of this runs before the first join: the join registers protocol 2 and
the listeners. A build without multicast links the table lookup only.

## DNS resolver

`ipv4_dns_resolve(name, callback, context)`: one A question to the server
set with `ipv4_dns_set_server()`, usually the DHCP lease's.

* `PICO_IPV4_DNS_QUERIES` (2) entries, each with the encoded name
  (`PICO_IPV4_DNS_NAME_BYTES`, 64), a random identifier and a timer.
* One UDP port for all of them, random, bound while any is outstanding.
* Sent three times: timeouts 1 s, 2 s, 4 s. A send lost to an ARP miss is
  repeated after 250 ms, up to four times, without counting.
* An answer is taken only from the server's address and port 53, with the
  identifier of an outstanding question and that question echoed.
* Result: the first A record in the answer section. A CNAME chain is not
  walked: a recursive server returns the chain with the address at its end.
* NXDOMAIN, or no A record: no such name. Other response codes, a truncated
  answer, a malformed record: failed.
* No cache, no search list, no TCP, no EDNS, no second server.

## SNTP client

`ipv4_sntp_request(server, callback, context)`: one request, one callback.

* The request's transmit timestamp is a random 64-bit number. The server
  echoes it as the originate timestamp, which is how the answer is matched;
  the device's clock is not disclosed and need not be set.
* Checks on the answer: server address and port 123, version 4, mode 4, the echo,
  leap indicator not 3, stratum 1 to 15, transmit time not zero, root
  delay / 2 + root dispersion under 16 s.
* Stratum 0 is a kiss-o'-death, read by its code (RFC 5905 section 7.4):
  DENY and RSTR are a refusal, RATE is reported as such, a code beginning
  with X is ignored, any other means the server has no time to give.
* Time given: the server's transmit time plus half of (local round trip
  less the server's own receive-to-transmit time), in Unix seconds and
  milliseconds. The round trip is measured on the millisecond clock.
* NTP seconds wrap in February 2036. The conversion subtracts modulo 2^32,
  correct from 1968 to 2104.
* No repeat: `PICO_IPV4_SNTP_TIMEOUT_MS` (3 s) and the callback reports a
  timeout. A request lost to an ARP miss never left and is sent again after
  250 ms. Polling is the application's, at whatever interval it chooses.
* Requests leave at least `PICO_IPV4_SNTP_MIN_INTERVAL_MS` (16 s, RFC 5905
  MINPOLL; RFC 4330 section 10 forbids less than 15 s) apart. One made sooner is held on the same timer and sent
  when the interval is up.
* The examples ask hourly, resolving the name each time. After a failure
  the wait doubles from 1 minute to 1 hour; after a refusal it is an hour
  at once; after RATE the hourly interval doubles, to 2^17 s at most.
* Clause by clause: [SNTP_CONFORMANCE.md](SNTP_CONFORMANCE.md).
* A fresh random port for each request (RFC 9109).

## mDNS responder

`ipv4_mdns_start()` claims `<hostname>.local` and answers for it with one A
record. It joins 224.0.0.251 and binds port 5353.

```
 link up, address set ──► PROBING ──► ANNOUNCING ──► RUNNING
                             │             │            │
                             └── another host's record ─┴──► CONFLICT
```

* Probing: after a random 0 to 250 ms, three queries 250 ms apart, type
  ANY, unicast answer requested, with the proposed record in the authority
  section.
* Another host probing for the name at the same time (RFC 6762 section
  8.2): its authority records for the name are compared with ours, class,
  then type, then data. If ours sort earlier, or equal its first while it
  has more, probing starts again 1 s later; then the winner's answer to the
  new probes is a conflict. An identical set is ignored.
* Announcing: the record twice, 1 s apart, cache-flush set, TTL
  `PICO_IPV4_MDNS_TTL_SECONDS` (120).
* Running: a question for the name, type A or ANY, is answered with the A
  record and, as an additional, an NSEC record saying A is the only type.
  Any other type is answered with the NSEC record alone, so a host asking
  for AAAA does not wait out a timeout.
* Answers go to the group, at most one a second; one that comes sooner is
  held on the timer. A question with the unicast-response bit, or sent to
  the device alone, is answered by unicast while the last multicast was
  within a quarter of the TTL. A unicast answer lost to an ARP miss goes to
  the group.
* A question from a port other than 5353 (an ordinary resolver, as Windows
  and `dig` use) is answered by unicast with the identifier and question
  echoed, TTL 10, no cache-flush. If the asker is not yet a known neighbour
  the answer is sent once more after 250 ms; one answer waits at a time.
* A question listing the record as a known answer with at least half its
  TTL left is not answered.
* A response carrying an A record for the name with another address is a
  conflict: the responder stops, calls `conflict`, and stays silent until
  stopped and started again. It does not pick a new name itself.
* Link or address change: back to probing, unless stopped by a conflict.
  Stop: the record with TTL 0.
* Sent with IP TTL 255. Unicast packets from off the subnet are ignored.

Messages are built so that the host name is always the first name, at
offset 12; every other mention is the pointer `C0 0C`.

`dns/ipv4_dns_message.c` holds what the resolver and the responder share:
name encoding, case-insensitive comparison through compression pointers
(bounded at 16), and bounds-checked reading of questions and records.

## DHCP client

Optional: `pico_ipv4_dhcp`, started with `ipv4_dhcp_start()`. It binds UDP
port 68, listens for link changes, and owns one at-time worker.

```
 link up ──► SELECTING ──offer──► REQUESTING ──ack──► CHECKING ──► BOUND
                 ▲                    │                  │           │ T1
                 │◄──nak, no answer───┘                  │           ▼
                 │◄──address in use: decline─────────────┘        RENEWING
                 │◄──nak, lease expired── REBINDING ◄──T2────────────┘
```

* Link up: DISCOVER after a random delay up to
  `PICO_IPV4_DHCP_START_DELAY_MS`, repeated at 4, 8 ... 64 s, each a random
  second either way.
* First usable offer is requested; four REQUESTs unanswered and discovery
  starts again.
* ACK of a new address: one ARP probe for it, sent from 0.0.0.0, and
  `PICO_IPV4_DHCP_PROBE_WAIT_MS` (500 ms; 0: no probe) for an answer. If a
  station claims the address, or probes for it too, the address is declined
  and discovery starts again after 10 s.
* Otherwise the stack's address, netmask and gateway are set, the address
  is announced with one ARP request for itself, and `changed(true)` is
  called. A renewal is not probed; one that changes nothing is not reported
  and does not flush the ARP table.
* The lease runs from when the latest REQUEST was sent, on the millisecond
  clock, not from the ACK's arrival.
* Renewal is unicast to the leasing server from T1, broadcast from T2, each
  retried at half the time remaining, not under a minute. A unicast lost to
  an ARP miss is repeated after 2 s.
* NAK, lease expiry or link down: the addresses are withdrawn and
  `changed(false)` called. Nothing is remembered across a link loss.

The timer is armed for the next event only, in pieces of at most an hour
(an at-time worker takes 32 bits of milliseconds). A bound client with a
day's lease causes a timer interrupt an hour and no other work.

Replies are accepted by unicast before the stack has an address (the IP
layer takes any destination while unaddressed), so the broadcast flag is
not set.

Random numbers (transaction identifier, jitter) come from `pico_rand`. Its
first call seeds the generator, which on RP2040 includes hashing RAM and
sampling the ring oscillator, some milliseconds; that call is made in the
async context when the link first comes up.

`ipv4_dhcp_start()` and `ipv4_dhcp_stop()` take the context lock.
`ipv4_dhcp_lease()` is read in the `changed` callback or under the lock.

Clause by clause: [DHCP_CONFORMANCE.md](DHCP_CONFORMANCE.md).

## TCP

Optional: `pico_ipv4_tcp`, after `ipv4_tcp_init()`. A table of
`PICO_IPV4_TCP_CONNECTIONS` (2) connections and `PICO_IPV4_TCP_LISTENERS`
(2) listening ports.

| File | |
|---|---|
| `ipv4_tcp.c` | connection table, listening ports, the application's calls |
| `ipv4_tcp_input.c` | segment arrives: RFC 9293 section 3.10.7 in order |
| `ipv4_tcp_output.c` | segment format, what to send next, the timer, RTO |

Receiving. No buffer. In-sequence data is offered to the `received`
callback from the receive frame and acknowledged at once. What the callback
does not take is not acknowledged, and the window is advertised as zero
until `ipv4_tcp_receive_resume()`. A segment ahead of a gap is dropped and
acknowledged. The advertised window (`PICO_IPV4_TCP_RECEIVE_WINDOW`, 5840)
bounds only what the peer has in flight, which waits in the link driver:
the NCM driver NAKs the host while frames are unread.

That suits an application that takes everything. One with a buffer of its
own loses by it: the window says 5840 whatever room the buffer has, so the
peer sends data that is then refused, and after the resume it sends it
again only when its retransmission timer fires, which has been backing off
meanwhile. Against Linux, a 4096-byte buffer emptied at 900 bytes/s waited
4.4 s and 11.0 s for the resend (a slow-reader test in the stack's own host test suite, not in this repository,
shows the same effect).

So an application may say how much it can hold. `receive_space` in the
handlers is the size of its buffer, and is the window from the SYN or
SYN-ACK on. The stack takes off what `received` takes;
`ipv4_tcp_set_receive_space()` gives it back as the buffer empties.

| Rule | How |
|---|---|
| Window offered | the smaller of the space and `PICO_IPV4_TCP_RECEIVE_WINDOW` |
| Right edge never moves back (RFC 9293 3.8.6.2.2) | `window_offered` is what remains open of the last window sent; less space than that is not advertised until the peer has used the difference |
| No silly windows (same section) | the window grows by at least the smaller of a segment and half the buffer, or not at all. The buffer is the largest space the application has given |
| Window update | `ipv4_tcp_set_receive_space()` sends an acknowledgement when, and only when, that rule lets the window grow |
| Data past the window | cut to the window before it is offered, and acknowledged. A zero-window probe is answered and not offered |
| Space set from inside `received` | taken as the room after the bytes being returned; the stack does not take them off again |
| Short return from `received` | still closes the window to 0, as without a limit. A space above 0 reopens it |
| No limit set | window always `PICO_IPV4_TCP_RECEIVE_WINDOW`, as before |

Segments at a closed window are accepted for their acknowledgement and
reset anywhere in the largest window the connection has offered, since the
peer numbered them against a window it was once given.

Sending. `ipv4_tcp_send()` copies into the connection's ring
(`PICO_IPV4_TCP_SEND_BUFFER`, 2920), which holds data until it is
acknowledged. Nothing is kept in segment form: the stack has one transmit
frame, so each segment is built from the ring when sent and built again if
resent. `snd_una` is the ring's oldest byte; `snd_nxt` runs ahead of it;
`snd_max` records how far, for when a timeout sets `snd_nxt` back.

Output for a connection is deferred while one of its segments is being
processed, so data queued from a callback leaves in one segment with the
acknowledgement of what the callback was given.

One timer per connection, armed only when needed:

| Use | Armed | On expiry |
|---|---|---|
| retransmit | while anything is unacknowledged, SYN and FIN included | go back to `snd_una`, one segment, RTO doubled; after 8, `closed(TIMED_OUT)` |
| the same, window closed | one probe byte outstanding | repeated; the count restarts whenever the peer answers |
| FIN-WAIT-2 | our FIN acknowledged, peer still open | `closed(TIMED_OUT)` after 60 s of silence |
| TIME-WAIT | both closed | record freed |

A segment that does not leave for want of its next hop's address is
treated as sent and lost, and the timer recovers it.

A segment the link has no room for is not lost. It stays unsent, with
whatever is queued behind it, until the driver calls
`ipv4_link_write_ready()`; the same goes for a bare acknowledgement and
for a SYN. `ipv4_usb_ncm.c` makes that call from the NCM driver's
`tx_space_available`, once per refusal and only when a whole frame fits.
The NCM transmit queue defaults to 2048 bytes, one full frame, so any send
buffer above two segments meets this on every burst: before the event
existed, a 5840-byte send buffer ran at 467 kbit/s with 121
retransmissions in 30 s, each waiting out the one-second timer. With a
driver that never calls it, the retransmission timer still recovers the
segment.

Callbacks may close or abort their connection. `tcp_release()` clears the
"in input" marker and the input code checks it after each callback.

Every connection the application is given ends with one `closed` call,
except after `ipv4_tcp_abort()`. `closed` is called on entering TIME-WAIT,
so the application is not kept waiting for the linger. Link down ends
every connection with `IPV4_TCP_LINK_DOWN`.

Thread code calls the API with the context lock held, and must hold it
from learning that a connection is still open to using it: `closed` runs
in the context and can come at any other time.

Everything is sent with DF, so ICMP "fragmentation needed" is acted on: the
connection's segment size drops to fit and the outstanding data is resent.
ICMP delivers received destination-unreachable messages to a listener per
protocol for this.

RAM: about 120 bytes and the send buffer for each connection.

## Sockets

`pico_ipv4_sockets` is a layer over the callback APIs for code written for
Berkeley sockets. It adds what those APIs leave out by design: a receive
buffer for each socket and calls that wait.

| | |
|---|---|
| Descriptor | Index into a table of `PICO_IPV4_SOCKETS` |
| Waiting | The caller releases the context lock and sleeps on the socket's semaphore; the stack's callbacks release it. `sockets/ipv4_sockets_platform.c` is the only SDK-specific part; the stack's own host test suite, not in this repository, replaced it with a script of network events |
| Stream receive | The TCP `received` callback copies into the socket's ring, and the room in the ring is the connection's receive space: the peer is offered `PICO_IPV4_SOCKET_RECEIVE_BUFFER` and no more, and `recv()` sends the window update. Data from a peer that ignores the window is refused and sent again |
| Stream send | Copied into the connection's send buffer; a blocking `send()` returns when all of it is queued |
| Accepting | A connection to a listening port takes a socket as its handshake completes and waits there for `accept()`. A SYN that would exceed the backlog, counting connections still in their handshake, or that finds no socket free, is ignored, as Linux ignores it: the client sends it again after 1 s, 2 s, 4 s ..., and is taken once `accept()` has made room. It is not reset, which a client reports as a refusal. The TCP layer asks through the `accepting` handler before it answers a SYN |
| Close | Queued data is sent and the connection finishes without the socket. With unread data it is reset |
| Datagram receive | Each datagram is stored whole behind an 8-byte record of its sender; one that does not fit is dropped |
| Datagram send | The stack drops the first datagram to an unresolved neighbour. A blocking `sendto()` tries again every 20 ms for 500 ms, then fails with `EHOSTUNREACH`; non-blocking fails with `EAGAIN` |
| Names | `getaddrinfo()` and `gethostbyname()` parse dotted decimal or wait for `ipv4_dns`; one lookup at a time, results from a pool of `PICO_IPV4_SOCKET_ADDRINFOS` |
| `poll()` | Each thread (core) has a semaphore of its own, and every socket event releases both. The woken thread looks at its sockets again; a wake for another thread's socket costs one more look. Readable: data, a connection to accept, or the end of the data. Writable: room in the send buffer, or a `connect()` finished either way. `POLLERR`, `POLLHUP` and `POLLNVAL` are reported unasked; a socket closed during the wait reports `POLLNVAL` |
| `select()` | Built on `poll()`, with the C library's own `fd_set` and macros. A failed connection is readable and writable; nothing is ever exceptional; the timeout is not modified |
| POSIX names | `posix/` holds `<sys/socket.h>`, `<netinet/in.h>`, `<netinet/tcp.h>`, `<arpa/inet.h>`, `<netdb.h>` and `<poll.h>`, which map the usual names to the prefixed ones by macro (`pico_ipv4_sockets_posix`) |

Not provided: `pselect()`, `ppoll()` and `epoll`; `SO_KEEPALIVE`, `SO_LINGER`, buffer size
options; multicast membership options; raw sockets; `MSG_WAITALL`,
`MSG_OOB`; a local port chosen with `bind()` before a stream `connect()`.

## Hostile input

What the stack does about forged and malicious traffic: lengths are checked
against the bytes received at every layer; there is no reassembly; ICMP
errors are rate-limited; a full TCP table gives up its oldest half-open
connection; a closed window and a half-closed connection are each held for
a bounded time; mDNS reads multicast only from its own group; a DHCP lease
that could not work is ignored.

## Not included

Fragmentation and reassembly, forwarding, IP options on output other than
IGMP's Router Alert, IGMPv3, ICMP redirect and time exceeded, ARP queueing,
probing and announcing a fixed address, defence of an address, DHCP
INIT-REBOOT, RELEASE and INFORM, TCP out-of-order queueing, SACK, window scaling,
timestamps, urgent data, keep-alive, delayed acknowledgement, DNS caching
and DNS over TCP, an NTP clock discipline, mDNS queries, service discovery
(DNS-SD), IPv6.

## lib_pico_usb

lib_pico_usb is part of the same repository, in
[`../../lib_pico_usb/`](../../lib_pico_usb/), and is maintained with this
stack rather than copied from elsewhere. `pico_ipv4_usb_ncm`
(`usb_ncm/ipv4_usb_ncm.c`) binds the stack to its CDC-NCM driver; how the
two meet is described from the USB side in
[docs/DESIGN.md](../../docs/DESIGN.md#cdcncm-with-lib_pico_ipv4). The
device end's MAC address is derived from the host end's (locally
administered, one bit flipped), as the earlier lwIP binding did, so a host's
ARP cache carries over.

## Tests

The stack was developed against a host test suite of its own, not part of
this repository: the stack built with the system compiler against a fake
async context on simulated time and a fake link, with ASan and UBSan, once
as C11 and once as C23. The test played the host and used its own checksum
routine and its own DNS message writer. Socket calls that wait were tested
without threads: the platform's wait ran the next step of a script (the
peer's next segment, an ARP reply, a DNS answer), then simulated time, and
returned when the socket was signalled or the time was up.

In this repository, `test/sshd` and `test/iperf` run the stack's core and
TCP on that fake async context, moved on by the wall clock, over a Linux
TAP interface against OpenSSH and iperf 2
([TESTING.md](../../docs/TESTING.md)).
