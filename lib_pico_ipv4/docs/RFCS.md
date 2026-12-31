# RFCs

Status, obsoletion and STD/BCP numbers are from the RFC Editor's index, December 2026. RFC 1122 section numbers and wording are from its text.

## Implemented

| RFC | Title | Status | Used for | Where |
|---|---|---|---|---|
| 768 | User Datagram Protocol | Internet Standard (STD 6) | Header, pseudo-header checksum both ways | `ipv4_udp.c` |
| 791 | Internet Protocol | Internet Standard (STD 5) | Header format, validation, TTL | `ipv4_ip.c` |
| 792 | Internet Control Message Protocol | Internet Standard (STD 5) | Echo reply; destination unreachable and its quoting rule | `ipv4_icmp.c` |
| 826 | An Ethernet Address Resolution Protocol | Internet Standard (STD 37) | Packet format and the merge rule for learning senders | `ipv4_arp.c` |
| 894 | Transmission of IP Datagrams over Ethernet Networks | Internet Standard (STD 41) | Ethernet II framing, EtherType 0x0800, MTU 1500, zero padding to 46 octets of data | `ipv4_ethernet.c` |
| 919, 922 | Broadcasting Internet Datagrams (in the Presence of Subnets) | Internet Standard (STD 5) | Limited and subnet broadcast addresses | `ipv4_ip.c` |
| 950 | Internet Standard Subnetting Procedure | Internet Standard (STD 5) | Netmask, on-link test | `ipv4_ip.c` |
| 1071 | Computing the Internet Checksum | Informational | Checksum algorithm; its worked example is a test vector in the stack's own host test suite, not in this repository | `ipv4_checksum.c` |
| 1112 | Host Extensions for IP Multicasting | Internet Standard (STD 5) | Group address to Ethernet address mapping, TTL 1, joining and leaving groups (level 2) | `ipv4_ip.c`, `ipv4_multicast.c` |
| 2236 | Internet Group Management Protocol, Version 2 | Proposed Standard; updated by RFC 9776 | Host side: reports, query response with random delay, suppression, Leave; deviations are below | `ipv4_multicast.c` |
| 2113 | IP Router Alert Option | Proposed Standard | On every IGMP message sent | `ipv4_ip.c` |
| 1122 | Requirements for Internet Hosts - Communication Layers | Internet Standard (STD 3) | The checklist for the link and IP layers; deviations are below | throughout |
| 951, 1542 | Bootstrap Protocol; Clarifications and Extensions | Draft Standard | The fixed part of a DHCP message; 300-octet minimum | `ipv4_dhcp_message.c` |
| 2131 | Dynamic Host Configuration Protocol | Draft Standard | Client state machine, retransmission, renewal and rebinding; deviations are below | `ipv4_dhcp.c` |
| 2132 | DHCP Options and BOOTP Vendor Extensions | Draft Standard | Options 1, 3, 6, 12, 50 to 55, 57 to 59 | `ipv4_dhcp_message.c` |
| 3021 | Using 31-Bit Prefixes on IPv4 Point-to-Point Links | Proposed Standard | A /31 has two hosts and no broadcast address; likewise a /32 | `ipv4_ip.c` |
| 6864 | Updated Specification of the IPv4 ID Field | Proposed Standard | Identification may be constant when DF is set | `ipv4_ip.c` |
| 9293 | Transmission Control Protocol | Internet Standard (STD 7) | State machine, segment processing, MSS option, zero-window probing, Nagle; deviations are below | `tcp/` |
| 6298 | Computing TCP's Retransmission Timer | Proposed Standard | SRTT, RTTVAR, RTO, Karn's algorithm, backoff | `ipv4_tcp_output.c` |
| 5681 | TCP Congestion Control | Draft Standard | Slow start, congestion avoidance, fast retransmit; initial window; deviations are below | `ipv4_tcp_input.c`, `ipv4_tcp_output.c` |
| 5961 | Improving TCP's Robustness to Blind In-Window Attacks | Proposed Standard | Reset believed only at the exact sequence number; SYN on an open connection challenged; acknowledgement number bounded below (section 5) | `ipv4_tcp_input.c` |
| 1191 | Path MTU Discovery | Draft Standard | DF on everything; "fragmentation needed" lowers a TCP connection's segment size | `ipv4_tcp_input.c` |
| 5927 | ICMP Attacks against TCP | Informational | An ICMP error is believed only if it quotes an outstanding sequence number; other unreachable codes do not end a connection | `ipv4_tcp_input.c` |
| 6056, 6335 | Port Randomization; IANA port procedures | Best Current Practice (BCP 156, BCP 165) | Random local port from 49152 to 65535 | `ipv4_tcp.c`, `ipv4_udp.c` |
| 1034, 1035 | Domain Names: Concepts and Facilities; Implementation and Specification | Internet Standard (STD 13) | Stub resolver (1034 section 5.3.1); message format, name compression, A questions over UDP; deviations are below | `dns/` |
| 4343 | DNS Case Insensitivity Clarification | Proposed Standard | Names compare without regard to ASCII case | `ipv4_dns_message.c` |
| 5452 | Measures for Making DNS More Resilient against Forged Answers | Proposed Standard | Random identifier and source port; answer matched on server address, port, identifier and question | `ipv4_dns.c`, `ipv4_udp.c` |
| 5905 | Network Time Protocol Version 4 | Proposed Standard; obsoletes RFC 4330 | Packet format, timestamp format and eras, SNTP client operation (section 14) | `ipv4_sntp.c` |
| 4330 | Simple Network Time Protocol (SNTP) Version 4 | Informational; obsoleted by RFC 5905 | Read for the client checks of its section 5 and the rules of section 10, which 5905 does not restate | `ipv4_sntp.c` |
| 9109 | NTPv4: Port Randomization | Proposed Standard | A random source port for each request | `ipv4_sntp.c` |
| 6762 | Multicast DNS | Proposed Standard | Responder for one host name: probing with the simultaneous-probe tie-break, announcing, answering, known-answer suppression, legacy unicast, NSEC denial, goodbye; deviations are below | `mdns/` |
| 4034 | Resource Records for the DNS Security Extensions | Proposed Standard | NSEC record data format only, as RFC 6762 section 6.1 uses it | `ipv4_mdns.c` |

## Partly implemented

| RFC | Title | Status | Done | Not done |
|---|---|---|---|---|
| 5227 | IPv4 Address Conflict Detection | Proposed Standard | Probes for our address are answered; a sender claiming our address is counted. A newly leased address is probed once and announced once | A fixed address is neither probed nor announced; one probe and one announcement, not three and two; no defence |
| 3493 | Basic Socket Interface Extensions for IPv6 | Informational | `getaddrinfo()` and `freeaddrinfo()` as section 6.1 describes them, for IPv4: one result, numeric service only, `AI_PASSIVE` and `AI_NUMERICHOST` (`sockets/ipv4_sockets_netdb.c`). The sockets API itself is POSIX (IEEE 1003.1), not an RFC | Service names, more than one result, `AI_CANONNAME`, `getnameinfo()`, everything for IPv6 |

## Deviations from RFC 1122

| Section | Requirement | Here | Reason |
|---|---|---|---|
| 2.3.2.2 | SHOULD save at least one (the latest) packet for an unresolved address | Dropped; the sender retries | One transmit buffer; a host that speaks first has already asked |
| 3.3.2 | MUST be able to reassemble incoming datagrams | Fragments dropped | No reassembly buffers; one 1500-byte link, DF on all output |
| 3.3.3 | MAY fragment on output | Never | As above |
| 3.2.2.1 | A received destination unreachable MUST be reported to the transport layer | Reported to TCP; UDP has no listener | DNS and SNTP time out instead of failing at once on a port unreachable |
| 3.2.1.8 | Received options MUST be passed to the transport layer; the transport MUST be able to specify options to send | Options skipped; none sent but IGMP's Router Alert | Nothing here acts on any option |
| 2.3.3 | SHOULD be able to receive RFC 1042 (LLC/SNAP) encapsulation | Not recognised; such frames reach the claim callback | No host sends IP this way on Ethernet, and none over NCM |
| 3.2.1.6, 3.2.1.7 | The transport layer MUST be able to set TOS and TTL | TOS 0. TTL 64, or 1 to a multicast group; UDP can set it (`ipv4_udp_send_with_ttl()`), TCP cannot | No caller needs the rest |
| 3.2.2.6 | A source route in an echo request MUST be reversed and used for the reply | Any packet with a loose or strict source route is dropped and counted (`rx_source_routed`) | RFC 7126 section 4.3 and 4.4: drop by default. Answering by the ordinary route would be the one non-conforming choice |
| 3.2.2.6 | Record Route and Timestamp options in an echo request SHOULD be updated and returned | Reply carries no options | No options are sent |
| 3.2.2.6 | Echo replies MUST be passed to the ICMP user interface | Dropped | No echo client |
| 3.3.6 | MUST recognise the zero-host and classful (directed, all-subnets) broadcast forms on input | Only 255.255.255.255 and the subnet's all-ones address | The others are obsolete (RFC 1812 section 4.2.3.1) and are dropped as addressed to another host |
| 4.1.3.2, 4.1.3.3 | UDP MUST pass received IP options and ICMP errors to the application | Neither | As for 3.2.1.8 and 3.2.2.1; a UDP sender here learns nothing from a port unreachable |
| 4.1.3.4 | An application MAY be able to turn off UDP checksum generation, and to discard datagrams that have none | Always generated; datagrams without one accepted | No caller needs either |

## Deviations from RFC 2131

Clause by clause, conforming points included: [DHCP_CONFORMANCE.md](DHCP_CONFORMANCE.md).

| Section | Requirement | Here | Reason |
|---|---|---|---|
| 4.4.1 | SHOULD wait a random 1 to 10 s before the first DISCOVER | Random, up to `PICO_IPV4_DHCP_START_DELAY_MS` (1 s) | The wait is to spread out machines powered up together; set the macro to 10000 where that applies |
| 2.2, 4.4.1; 5227 2.1.1, 2.3 | Address check by ARP; RFC 5227 asks three probes and two announcements | One probe with `PICO_IPV4_DHCP_PROBE_WAIT_MS` (500 ms) for an answer, one announcement | The full sequence delays every connection by about 7 s. DECLINE is sent if the probe is answered |
| 3.2, 4.4.2 | A client that remembers its address MAY start in INIT-REBOOT | Always starts from DISCOVER | Nothing is stored across a link loss or a reset |
| 3.4, 4.4.3 | DHCPINFORM for a host with a fixed address | Not sent | A fixed-address build sets its DNS server itself if it wants one |
| 3.1, 4.4.6 | MAY release its lease with DHCPRELEASE | `ipv4_dhcp_stop()` sends nothing | The lease runs out on its own |
| 4.4.5 | T1 and T2 SHOULD have random fuzz | Exact | Nothing to desynchronise from on a USB link |
| 4.4.1 | MAY wait for several offers and choose | Takes the first usable offer | One server is the normal case |
| 4.1; 3396 | Instances of one option are concatenated | The first instance is taken | It holds the first entry of a list, which is all that is kept |
| 2132 9.9 | DECLINE SHOULD carry a message option | None | Nobody reads it |

## Deviations from RFC 9293 and its companions

| Where | Requirement | Here | Reason |
|---|---|---|---|
| 9293 3.10.7.4 | Out-of-order segments SHOULD be queued | Dropped and acknowledged; the peer sends them again | No receive buffer |
| 9293 3.8.6.3 | SHOULD delay acknowledgements, at least every second full segment | Every data segment is acknowledged at once, on the reply if the application makes one | No timer needed; the peer is never held up |
| 9293 3.8.6.2.2 | The window SHOULD NOT shrink | It goes to zero when the application takes less than it is offered | That is the application's only brake; what was in flight is sent again |
| 9293 3.8.6.2.1 | Sender silly window avoidance MUST be implemented, with an override timeout | Nagle, and a short segment allowed when it is half the peer's largest window; an idle connection sends whatever the window allows | Never stalls, without a second timer |
| 9293 3.8.5 | MUST support urgent data | The urgent pointer is ignored; such data arrives in line. Never sent | RFC 6093 advises applications against it |
| 9293 3.4.1 | Initial sequence number SHOULD be a clock plus a keyed hash (RFC 6528) | A random number | Hides as much; the clock part guards a reused port pair, which TIME-WAIT covers |
| 9293 3.6.1 | TIME-WAIT lasts 2 MSL, 240 s | `PICO_IPV4_TCP_TIME_WAIT_MS`, 60 s; a lingering connection is reused when none is free | Few connections. RFC 1337's hazards are accepted |
| 9293 3.8.4 | Keep-alives MAY be sent | Not sent; the peer's are answered | |
| 9293 3.10.7.3 | Data on a SYN MAY be queued | Not taken | |
| 9293 3.10.7.2 | A SYN to a listening port is answered with SYN-ACK | Ignored when the listener's `accepting` handler says it has no room (the sockets layer: backlog full, or no socket free) | The client retransmits and connects when there is room; a reset would be reported to it as a refusal. As Linux and BSD do |
| - | - | A connection this end closed is given up after `PICO_IPV4_TCP_FIN_WAIT_MS` (60 s) of silence from a peer that has not closed | Not in the RFC; without it a vanished peer holds a connection for ever |
| 1122 4.2.3.5 | After R1 retransmissions SHOULD ask IP to check the route | Not done | ARP entries age out on their own |
| 1122 4.2.3.9 | Hard ICMP errors (codes 2 to 4) SHOULD abort the connection | Code 4 lowers the segment size; 2 and 3 are ignored | RFC 5927 section 4 |
| 6298 2 | RTT of the SYN exchange may seed the estimator | First data segment does | |
| 5681 3.2 | Fast recovery: inflate the window on further duplicates (and RFC 6582, 3042) | Window set to the new threshold; one segment resent | Send buffer is two segments |
| 5681 4.1 | SHOULD restart from the initial window after an idle period | Not done | Initial window already covers the send buffer |
| 5961 7 | Challenge ACKs rate-limited | No limit | One for one, and only to the address of an open connection |
| 9293 3.8.6.1 | A connection whose peer keeps its window closed but answers probes stays open | Given up after `PICO_IPV4_TCP_PERSIST_LIMIT_MS` (5 min) and the usual retransmissions | RFC 6429: a host may end such a connection to protect itself. 0 keeps it open |
| 1191 6.3 | MAY probe for a larger path MTU later | Segment size only goes down, to no less than 512 | |

Conforming: MSS option sent on every SYN and honoured down to 64, 536
assumed without it (9293 3.7.1); simultaneous open and close; half-close; a
closed window is probed with one byte, backing off, for as long as the peer
answers (3.8.6.1); acknowledgements and resets are acted on while this
end's window is closed (3.10.7.4); unknown options ignored; segments to broadcast or multicast
addresses discarded (3.9.2.3); checksum always sent and checked; RTO
minimum 1 s, doubling to 60 s, one segment timed at a time and never a
retransmitted one (6298); eight retransmissions over 183 s before giving
up, also for a SYN (1122 4.2.3.5).

## Deviations from RFC 2236

| Section | Requirement | Here | Reason |
|---|---|---|---|
| 3 | Report delay chosen from (0, Max Response Time] | From [0, Max Response Time] | A delay of zero is harmless |
| 3, 6 | SHOULD send Leave only if this host sent the group's last report; MAY always send it | Always sent | The section's own allowance for a host that does not keep the flag |
| 4, 6 | After a version 1 query, send version 1 reports for 400 s and no Leave | Version 2 reports always; a version 1 query is answered within 10 s | No version 1 router has been met since the 1990s |
| 9 | Messages without Router Alert MAY be ignored by a host in future | Accepted | Costs nothing |
| - | Reports from 0.0.0.0 before an address is configured | Nothing sent until there is an address; groups are reported when it is set | A report from 0.0.0.0 teaches a snooping switch nothing useful |

## Deviations from RFC 1034, 1035 and 1123 section 6.1

| Section | Requirement | Here | Reason |
|---|---|---|---|
| 1123 6.1.3.2 | MUST support UDP queries; SHOULD support TCP (RFC 7766 makes TCP a MUST) | UDP only; a truncated answer is a failure | An A answer that does not fit 512 octets is not expected from the names a device asks for |
| 1123 6.1.3.1 | MUST cache, honouring TTL | No cache | One or two names an hour; the application keeps the address |
| 1123 6.1.3.3 | SHOULD retransmit across several servers | One server, three sends at 1, 2, 4 s | DHCP's first DNS server only |
| 1123 6.1.3.5 | SHOULD be able to handle multihomed hosts' several addresses | First A record only | One address is what the callers want |
| 1123 6.1.4.3 | Search lists and abbreviation | None; the name is used as given | - |
| 1034 3.6.2 | A CNAME answer is followed by restarting the query | The first A record in the answer section is taken; the chain is not checked | A recursive server returns the whole chain. The answer is believed as far as RFC 5452's checks go, no further |
| 1035 2.3.4 | Names up to 255 octets | `PICO_IPV4_DNS_NAME_BYTES` (64) by default | RAM for each outstanding question |
| 6762 22.1 (RFC 6761) | Names ending in `.local` MUST NOT be sent to a unicast DNS server | Not filtered | The resolver sends what it is asked; there is no mDNS querier to send them to instead |

## Deviations from RFC 4330 and RFC 5905

Clause by clause, conforming points included: [SNTP_CONFORMANCE.md](SNTP_CONFORMANCE.md).

| Section | Requirement | Here | Reason |
|---|---|---|---|
| 4330 5; 5905 8 | Offset from T1 to T4 by the on-wire formula | Time = T3 + (local round trip - (T3 - T2)) / 2 | The same quantity without needing the local clock set; T1 is a random number. RFC 5905 section 14 allows any subset of the on-wire protocol |
| 4330 5 | Originate timestamp is the client's transmit time | A random 64-bit number | The field's use in the reply is as a cookie (section 5: "a simple method for verifying that the server reply is in fact a legitimate response"); a random one cannot be guessed and discloses nothing |
| 4330 5 | Reply's root delay and root dispersion MAY be checked (each between 0 and 1 s) | RFC 5905's root distance test instead: delay / 2 + dispersion under 16 s | A far server is still good enough for a wall clock; an unsynchronised one is not |
| 5905 A.5.1.1 | Reference timestamp later than the transmit timestamp is a bad header; a zero receive timestamp is invalid | Neither checked | Peer process tests, not required of an SNTP client |
| 5905 7.3 | Poll field carries the sender's poll exponent | 0 | RFC 4330 section 4; the library does not know the application's interval |
| 4330 10 (3) | SHOULD allow the server to be configured | Any address may be asked; the examples take `-DNTP_SERVER` at build time, default `pool.ntp.org` | No run-time settings store. A product should use its own pool vendor zone |
| 4330 10 (4) | Server from DHCP preferred | Option 42 not requested | The DHCP client asks for mask, router and DNS only |
| 4330 10; 5905 7.4 | Poll interval, backoff, and what follows a kiss code | The library holds requests 16 s apart and reports DENY/RSTR and RATE as two results; the rest is the application's | No polling in the library. The examples do all of it |
| 4330 10 | Pattern: first request randomised over 1 to 5 minutes after start | The examples ask as soon as a lease is bound | The pattern is for fleets that power up together; one USB device does not |
| 5905 9 to 13 | Clock discipline, filtering, selection among servers, symmetric and broadcast modes | None | SNTP client only (section 14) |
| 5905 15; 5906; 8915 | Authentication: symmetric key, Autokey, Network Time Security | None | NTS needs TLS |

## Deviations from RFC 6762

| Section | Requirement | Here | Reason |
|---|---|---|---|
| 9 | On conflict, SHOULD choose a new name and probe again | Stops and calls `conflict`; the application renames. With `PICO_IPV4_MDNS_CONFLICT_RETRY_SECONDS` set, the same name is probed for again at that interval | A name chosen silently is a name nobody knows |
| 9 | On seeing its own record with other data while running, MAY defend once before conceding | Concedes at once | - |
| 5.4 | A probe question may also be answered by multicast | Unicast only, while the last multicast was within a quarter of the TTL | - |
| 6 | In answer to a probe, a multicast need only wait 250 ms since the last | 1 s, as for any multicast | Only arises when the unicast answer could not be sent |
| 7.2 | Known answers may continue in following packets (TC bit): wait 400 to 500 ms before answering | TC ignored; answered from the one packet | One record to suppress |
| 7.4 | Duplicate answer suppression on seeing another responder's identical answer | Not done | The record is unique to this host |
| 6.1 | NSEC SHOULD assert the record types that exist | Done for A; the bitmap never lists NSEC itself | - |
| 6.2 | Additional records: AAAA with A | No IPv6 | - |
| 5 | Querier: continuous queries, cache, passive observation of failures | No querier | Responder only; `ipv4_dns_resolve()` does not handle `.local` |
| 11 | Responses SHOULD be checked for an on-link source | Checked for unicast-addressed packets; a packet to the group is accepted as on-link | A router does not forward 224.0.0.0/24 |
| 15 | Several responders on one host share port 5353 | One responder | - |
| 4 | Reverse (address to name) records | Not answered | - |

## Conforming notes for RFC 1122

Checked and conforming: ARP requests are limited to one a second for each
destination (2.3.2.1); bad header checksums are silently discarded
(3.2.1.2); a received TTL below 2 is not a reason to discard (3.2.1.7);
echo requests are answered with their data entire, and those sent to a
broadcast address are discarded, which is permitted (3.2.2.6); a unicast
datagram that arrived in a link-layer broadcast or multicast frame is
discarded and counted as `rx_misaddressed` (2.4, 3.3.6); no ICMP error is
sent in answer to an ICMP error, a broadcast, a fragment, or a source that
is zero, loopback, broadcast, multicast or class E (3.2.2).

Beyond the RFCs: an ARP packet whose sender hardware address is a group
address is discarded, and an option whose length runs past the header makes
the packet malformed.

UDP (4.1): port unreachable for an unbound port (4.1.3.1); a nonzero
checksum is verified and a bad one silently discarded (4.1.3.4); the
handler is given the destination address and whether it was a broadcast
(4.1.3.5); the UDP length field, not the IP length, bounds the data, so the
surplus area that RFC 9868 puts options in is ignored.

## Considered and not implemented

| RFC | Title | Status | Why not |
|---|---|---|---|
| 815 | IP Datagram Reassembly Algorithms | Unknown (1982) | No reassembly |
| 8900 | IP Fragmentation Considered Fragile | Best Current Practice (BCP 230) | Not implemented as such; it is the argument for doing without fragmentation |
| 903 | A Reverse Address Resolution Protocol | Internet Standard (STD 38); superseded in practice by DHCP | Address comes from configuration, later DHCP |
| 1027 | Using ARP to Implement Transparent Subnet Gateways (proxy ARP) | Unknown (1987) | Host only; answers for its own address alone |
| 1042 | Transmission of IP Datagrams over IEEE 802 Networks | Internet Standard (STD 43) | LLC/SNAP framing; no host sends IP this way on Ethernet. Such frames reach the claim callback |
| 1256 | ICMP Router Discovery Messages | Proposed Standard | Gateway comes from configuration, later DHCP |
| 1349 | Type of Service in the Internet Protocol Suite | Proposed Standard, obsoleted by RFC 2474 | Obsolete |
| 2474, 3168 | Differentiated Services field; Explicit Congestion Notification | Proposed Standard | Both fields sent as zero and ignored on receive. ECN to be reconsidered with TCP |
| 1141 | Incremental Updating of the Internet Checksum | Informational, updated by RFC 1624 | Its method is corrected by 1624 |
| 1624 | Computation of the Internet Checksum via Incremental Update | Informational | Checksums are recomputed whole; the echo reply would be the only user |
| 1812 | Requirements for IP Version 4 Routers | Proposed Standard | Not a router: no forwarding, redirects or time exceeded |
| 3927 | Dynamic Configuration of IPv4 Link-Local Addresses | Proposed Standard | A 169.254 address on a shared network reaches nothing and looks like success |
| 4884 | Extended ICMP to Support Multi-Part Messages | Proposed Standard | Only the original 8-byte quote is sent |
| 6633 | Deprecation of ICMP Source Quench Messages | Proposed Standard | Followed: source quench is neither sent nor acted on |
| 6918 | Formally Deprecating Some ICMPv4 Message Types | Proposed Standard | Followed: information, address mask and the other deprecated types are ignored |
| 792 (parts) | Timestamp, redirect, time exceeded, parameter problem | - | Not generated. Timestamp is optional; the rest are for routers or need state not kept |
| 7126 | Recommendations on Filtering of IPv4 Packets Containing IPv4 Options | Best Current Practice (BCP 186) | Written for routers. Its advice on source routes is followed (above); other options are skipped, never acted on |
| 6890 | Special-Purpose IP Address Registries (obsoletes RFC 5735) | Best Current Practice (BCP 153) | Only loopback, multicast and broadcast sources are rejected; the wider list is a router's or firewall's job |
| 2018, 2883 | TCP Selective Acknowledgment | Proposed Standard | Nothing out of order is kept, so there is nothing to report |
| 7323 | TCP Extensions for High Performance (window scaling, timestamps) | Proposed Standard | Windows are far under 64 KB; RTT is timed without timestamps |
| 3168 | ECN | Proposed Standard | Not negotiated |
| 6928, 3390 | Increasing TCP's Initial Window | Experimental; Proposed Standard | RFC 5681's value is used and already exceeds the send buffer |
| 6582, 3042 | NewReno; Limited Transmit | Proposed Standard | See the deviations table |
| 1337 | TIME-WAIT Assassination Hazards in TCP | Informational | Read; the shortened TIME-WAIT accepts them |
| 9868 | Transport Options for UDP | Proposed Standard; updates 768 | Options are not sent; a received datagram's are ignored, which is what a legacy receiver does |
| 3396 | Encoding Long Options in DHCP | Proposed Standard | No option wanted here exceeds 255 octets; split options are read as separate ones |
| 2131 (server role) | Dynamic Host Configuration Protocol | Draft Standard | Project rule: a USB device does not hand out addresses. The host, or the network it shares, is the only DHCP server |
| 4361 | Node-specific Client Identifiers for DHCPv4 | Proposed Standard | No client identifier option is sent; the server keys on the MAC address |
| 3442 | The Classless Static Route Option for DHCPv4 | Proposed Standard | One gateway, from the router option |
| 4436 | Detecting Network Attachment in IPv4 | Proposed Standard | Link-up always runs the full exchange |
| 7844 | Anonymity Profiles for DHCP Clients | Proposed Standard | Not followed: the hostname, if configured, is sent |
| 2131 (parts) | DHCPINFORM, DHCPRELEASE, INIT-REBOOT | - | See the deviations table |
| 9776 | Internet Group Management Protocol, Version 3 (obsoletes RFC 3376) | Internet Standard (STD 100) | Version 2 is implemented instead. Version 3 adds source filtering, which nothing here needs; its queriers fall back to version 2 for a group with a version 2 member |
| 4541 | Considerations for IGMP and MLD Snooping Switches | Informational | Read: it is why reports are sent at all on a link with no multicast router. It forwards 224.0.0.0/24, mDNS's group included, regardless |
| 2365 | Administratively Scoped IP Multicast | Best Current Practice (BCP 23) | Any group may be joined; scoping is a router's job |
| 6763 | DNS-Based Service Discovery | Proposed Standard | The responder answers for a host name only: no PTR, SRV or TXT records, so the device is not listed by service browsers |
| 4795 | Link-Local Multicast Name Resolution (LLMNR) | Informational | Windows' older alternative to mDNS; Windows 10 and later resolve `.local` by mDNS |
| 7766 | DNS Transport over TCP - Implementation Requirements | Proposed Standard | No TCP fallback; see the deviations table |
| 6891 | Extension Mechanisms for DNS (EDNS(0)) | Internet Standard (STD 75) | No OPT record sent; answers are limited to 512 octets, which an A answer fits |
| 2181 | Clarifications to the DNS Specification | Proposed Standard | Nothing in it bears on a one-question stub resolver beyond what is done |
| 7858, 8484 | DNS over TLS; DNS over HTTPS | Proposed Standard | Need TLS |
| 4033 to 4035 | DNS Security Extensions | Proposed Standard | No validation; the recursive server is trusted. (4034's NSEC format is borrowed by mDNS, above) |
| 8633 | Network Time Protocol Best Current Practices | Best Current Practice (BCP 223) | Written for NTP proper. Followed where it applies: pool name resolved for each request, no fixed server address, random source port |
| 8915 | Network Time Security for NTP | Proposed Standard | Needs TLS |
| 8200 and IPv6 generally | Internet Protocol, Version 6 | Internet Standard (STD 86) | Out of scope; IPv6 frames are counted as unknown type |

## Used by the tests and examples only

| RFC | Title | Status | Used for |
|---|---|---|---|
| 862 | Echo Protocol | Internet Standard (STD 20) | `examples/ncm_sockets` echoes on port 7 |
| 9110 | HTTP Semantics | Internet Standard (STD 97) | `examples/ncm_webpage` and `examples/ncm_http` serve one page; not conforming servers |
| 6761 | Special-Use Domain Names | Proposed Standard | `example.com` and friends in the stack's DNS tests and the `ncm_sockets` lookup service |
| 3692 | Assigning Experimental and Testing Numbers Considered Useful | Best Current Practice (BCP 82) | Protocol number 253 as the unregistered protocol |
