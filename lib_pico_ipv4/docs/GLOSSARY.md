# Glossary

Abbreviations and terms used in this project's code and documents.

## Networking

| Term | Meaning |
|---|---|
| A record | The DNS resource record holding a name's IPv4 address |
| All-systems, all-routers | 224.0.0.1 and 224.0.0.2: every multicast host, and every multicast router, on the link |
| Addrinfo | The result of `getaddrinfo()`: a socket address with the socket type to use it with |
| ARP | Address Resolution Protocol: finds the MAC address for an IPv4 address |
| ARP miss | A send to a neighbour not in the ARP table: a request goes out, if none did in the last second, and the packet is dropped |
| ARP pending entry | A table entry recording that a request was sent; it holds off a repeat for 1 to 2 seconds |
| ARP announcement | An ARP request for the sender's own address, telling the link which station now has it |
| ARP probe | An ARP request with a sender address of 0.0.0.0, asking whether an address is taken |
| Backlog | Connections a listening socket may hold that `accept()` has not yet taken, those still in their handshake included. A SYN over it is ignored and the client retries |
| Berkeley sockets | The BSD API for networking: `socket()`, `bind()`, `connect()`, `send()`, `recv()` and the rest. Also "POSIX sockets" |
| Blocking call | One that does not return until it has a result, sleeping meanwhile |
| Broadcast, limited | 255.255.255.255: every host on the link |
| Broadcast, subnet | The address with all host bits set, e.g. 192.168.7.255 in a /24 |
| Checksum, Internet | One's complement of the one's complement sum of 16-bit words; used by IPv4, ICMP, UDP and TCP |
| Datagram | A self-contained packet. NCM uses the word for an Ethernet frame inside an NTB |
| Descriptor | The small integer naming an open socket |
| DF | Don't Fragment: IPv4 header flag. Always set on what this stack sends |
| BOOTP | Bootstrap Protocol: DHCP's predecessor, whose message layout DHCP keeps |
| DHCP | Dynamic Host Configuration Protocol: a server leases the host its address, netmask, gateway and DNS server |
| DHCP DISCOVER, OFFER, REQUEST, ACK, NAK | The messages of an exchange: client asks, server offers, client requests the offer, server confirms or refuses |
| DHCP DECLINE | The client telling the server that the address it was given is in use by another station |
| DHCP lease | The time for which the address is the client's. Infinite is 0xFFFFFFFF seconds |
| DHCP option | A type-length-value item after the fixed part of a message; option 53 is the message type |
| DHCP option overload | Option 52: the server has continued its options in the fixed part's file or sname field |
| DHCP states | SELECTING (waiting for an offer), REQUESTING (waiting for the ACK), CHECKING (probing the address), BOUND, RENEWING (asking the leasing server), REBINDING (asking any server) |
| DHCP T1, T2 | When renewing and rebinding begin: by default half and seven eighths of the lease |
| DHCP transaction (xid) | A random 32-bit number the client puts in its messages and the server echoes |
| DNS | Domain Name System: names to addresses |
| DNS CNAME | An alias record: the name is another name's. A recursive server answers with the alias and the address it leads to |
| DNS identifier | A 16-bit number the asker puts in a query and the server echoes; random here |
| DNS label | One dot-separated part of a name, at most 63 octets, sent with its length in front |
| DNS name compression | A two-octet pointer (top bits 11) to an earlier occurrence of the rest of a name in the same message |
| DNS NXDOMAIN | Response code 3: the name does not exist |
| DNS question, resource record | What a message asks (name, type, class) and what it carries (the same, a TTL and data) |
| DNS recursive server | A server that does the whole lookup for its client; what DHCP hands out |
| DNS stub resolver | A client that asks one recursive server and believes the answer; what this stack has |
| DNS truncation (TC) | The answer did not fit a UDP datagram and should be fetched over TCP. Reported here as a failure |
| DSCP, ECN | The two fields of the IPv4 header's second byte: service class and congestion notification. Sent as zero |
| Echo request, echo reply | ICMP types 8 and 0: ping and its answer |
| EtherType | The 16-bit field of an Ethernet II header naming the payload: 0x0800 IPv4, 0x0806 ARP |
| Ethernet II | The framing used here: destination, source, EtherType, payload. No 802.3 length or LLC |
| Fragment | A piece of an IPv4 packet split to fit a smaller MTU. Dropped on receive, never sent |
| Frame | One Ethernet frame: 14-byte header and payload, no FCS over USB |
| Gateway | The on-link neighbour that packets for off-link destinations are handed to |
| Gratuitous ARP | An unsolicited ARP announcing one's own address. Not sent |
| ICMP | Internet Control Message Protocol: echo and error reports |
| IHL | Internet Header Length: the IPv4 header's length in 32-bit words; over 5 means options |
| IGMP | Internet Group Management Protocol: a host tells the link's routers and switches which multicast groups it wants. Version 2 here |
| IGMP Leave Group | The message sent to all-routers when the last join of a group is undone |
| IGMP membership report | "This host is in this group", sent to the group itself. One member's report serves for all |
| IGMP query, querier | The router's periodic "who is in a group?", general (all groups) or for one group; the router sending it |
| IGMP report suppression | A member that hears another's report for the group cancels its own |
| IGMP snooping | A switch reading IGMP to learn which ports want a group, instead of flooding it |
| IPv4 | Internet Protocol version 4 |
| Loopback | 127.0.0.0/8. Never valid on a wire |
| MAC address | The 48-bit Ethernet station address |
| MAC, locally administered | An address with bit 1 of the first octet set: invented, not from a vendor's range |
| mDNS | Multicast DNS: DNS questions and answers sent to 224.0.0.251 port 5353, so that names ending `.local` resolve with no server |
| mDNS announcement | The unsolicited answers a responder sends when it has just claimed a name |
| mDNS cache-flush bit | Top bit of a record's class: "this is the whole set; drop what you had cached" |
| mDNS conflict | Another host answering for the same name with different data |
| mDNS goodbye | A record sent with TTL 0, withdrawing it |
| mDNS known-answer suppression | A question lists answers the asker already has; a responder with nothing new stays silent |
| mDNS legacy unicast | A query from a port other than 5353: an ordinary resolver. Answered as a DNS server would, by unicast |
| mDNS probe | A question for the name a host is about to claim, carrying the record it proposes; three go unanswered before the claim |
| mDNS QU, QM | A question asking for a unicast answer (top bit of its class set), or a multicast one |
| mDNS responder, querier | The part that answers for names, and the part that asks. Only the first is here |
| MTU | Maximum Transmission Unit: the largest IP packet the link carries, 1500 here. The frame is 14 bytes more |
| Multicast | IPv4 224.0.0.0/4, mapped onto Ethernet addresses 01:00:5E:xx:xx:xx |
| Multicast group | One multicast address and the hosts that have joined it |
| Neighbour | Another station on the same link, reached by its MAC address |
| Netmask | Which bits of an address name the subnet; /24 is 255.255.255.0 |
| Next hop | The neighbour a packet is sent to: the destination if on-link, else the gateway |
| NSEC | A DNSSEC record listing the types a name has. mDNS uses it to say "nothing but these", sparing a wait for an answer that will not come |
| NTP, SNTP | Network Time Protocol, and its simple subset: one request, one answer, no clock discipline |
| NTP era | NTP seconds are 32 bits from 1900 and wrap in February 2036; each wrap begins an era |
| NTP kiss-o'-death | A reply with stratum 0. Its reference id holds a four-letter kiss code: DENY and RSTR tell the client to go away, RATE to slow down |
| NTP stratum | Distance from a reference clock: 1 is attached to one, 2 synchronises to a stratum 1, up to 15 |
| NTP timestamp | 64 bits: seconds since 1900 and a binary fraction of a second |
| NTP timestamps T1 to T4 | Request sent (client), request received and reply sent (server), reply received (client) |
| Network byte order | Most significant byte first, as headers carry numbers; `htons()` and `htonl()` convert |
| Non-blocking | A socket whose calls fail with `EAGAIN` where they would have waited |
| poll | The sockets call that waits until any of a list of sockets is ready, and says which and for what |
| Readiness | What a socket could do now without waiting: readable (data, a connection to accept, or end of data) or writable (room to send, or a connect finished) |
| select | The older form of poll: the sockets are named by bits in an `fd_set`, one set each for reading, writing and exceptions |
| On-link | In this host's subnet, so reachable without the gateway |
| Packet | An IPv4 header and its payload |
| Path MTU | The smallest MTU on the way to a destination. Learned from ICMP "fragmentation needed" |
| Padding | Bytes after the IP packet in a frame, making up Ethernet's 60-byte minimum. Ignored on receive; sent as zeros |
| Payload | What follows a header: for IPv4, the ICMP, UDP or TCP message |
| Port | The 16-bit number naming a UDP or TCP endpoint on a host |
| Pseudo-header | Source, destination, protocol and length, summed into the UDP and TCP checksums but not sent |
| Protocol number | The IPv4 header field naming the payload: 1 ICMP, 2 IGMP, 6 TCP, 17 UDP |
| Port, ephemeral | A port picked at random from 49152 to 65535 for one exchange |
| Router Alert | A 4-octet IPv4 option asking routers to examine a packet not addressed to them. On every IGMP message |
| Runt | A frame shorter than an Ethernet header |
| Socket | One end of a conversation as the sockets API sees it: stream (TCP) or datagram (UDP) |
| Socket address | `struct sockaddr_in`: family, port and address, the last two in network byte order |
| Station | An Ethernet endpoint, identified by MAC address |
| TCP | Transmission Control Protocol: a reliable, ordered byte stream between two ports |
| TCP ACK, duplicate | An acknowledgement that repeats the last one: the peer is receiving segments beyond a gap. Three resend the missing segment (fast retransmit) |
| TCP challenge ACK | The acknowledgement sent in answer to a doubtful reset or SYN (RFC 5961), which a genuine peer answers with an exact reset |
| TCP congestion window (cwnd), ssthresh | The sender's own limit on data in flight, and the size below which it grows fast (slow start) |
| TCP FIN, half-close | "No more data from me". The other direction stays open until it sends its own |
| TCP go-back | On a timeout, sending resumes from the oldest unacknowledged byte |
| TCP ISS | Initial send sequence number, random for each connection |
| TCP MSS | Maximum segment size: the most data one segment carries, 1460 on this link. Each end states its own in its SYN |
| TCP Nagle algorithm | A short segment waits while earlier data is unacknowledged, so small writes are coalesced |
| TCP RST | Reset: the connection is ended at once |
| TCP RTO, SRTT, RTTVAR | Retransmission timeout and the smoothed round-trip time and variance it is computed from (RFC 6298) |
| TCP segment | A TCP header and its data: one IPv4 packet |
| TCP sequence number | The position of a byte in the stream, modulo 2^32. SYN and FIN each take one |
| TCP SYN, SYN-ACK | The opening segments, which exchange initial sequence numbers |
| TCP states | SYN-SENT, SYN-RECEIVED, ESTABLISHED, FIN-WAIT-1, FIN-WAIT-2, CLOSE-WAIT, CLOSING, LAST-ACK, TIME-WAIT (RFC 9293 section 3.3.2) |
| TCP TIME-WAIT | A closed connection lingering to acknowledge a FIN the peer repeats |
| TCP window | How much more the receiver will take; advertised in every segment |
| Receive space | How much a TCP application says it can hold: `receive_space` in the handlers, then `ipv4_tcp_set_receive_space()`. The window offered follows it |
| Silly window | A window too small to be worth a segment. Not offered: the window grows by a segment or half the buffer, or stays |
| Window update | An acknowledgement sent only to tell the peer the window has grown |
| TCP window probe | One byte sent into a closed window to learn when it reopens |
| TTL | Time To Live: hop limit in the IPv4 header. Sent as 64 (1 to a multicast group, 255 by mDNS), not checked on receive. Also the lifetime in seconds of a DNS record |
| UDP | User Datagram Protocol: ports and a checksum on top of IPv4, nothing more |
| Unreachable | ICMP type 3, sent when a packet cannot be delivered: code 2 protocol, code 3 port |

## This stack

| Term | Meaning |
|---|---|
| Address listener | An internal hook by which a module (IGMP, mDNS) hears that this host's addresses changed |
| Binding | The code joining the stack to a link driver; `ipv4_usb_ncm.c` is the one for CDC-NCM. Also a UDP port's attachment to its handler |
| Claim callback | `claim_frame`: the application is offered every received frame first and may take it |
| Counters | `ipv4_counters_t`: one count per reason a frame was dropped or sent |
| Generation | A counter that changes at each `ipv4_init()`; DNS, SNTP and mDNS compare it to know their own state is stale |
| Held answer | An mDNS multicast answer waiting out the one-a-second limit |
| Link | Whatever carries Ethernet frames below the stack; described by `ipv4_link_t` |
| Link multicast filter | The optional `multicast_filter()` of a link that drops multicast frames it has not been told to pass; asked as groups are joined and left |
| Link listener | An internal hook by which a module (DHCP, TCP, IGMP, mDNS) hears of link changes |
| Listening port | A TCP port with handlers registered by `ipv4_tcp_listen()`; a SYN to it begins a connection |
| Link event | `ipv4_link_frames_available()`, `ipv4_link_write_ready()`, `ipv4_link_transmit_progress()` or `ipv4_link_state_changed()`, raised from the driver's interrupt |
| Link watch | The once-a-second check that the far end is still taking frames and still answering |
| Keepalive | The ARP request the link watch sends when nothing has arrived for `PICO_IPV4_LINK_KEEPALIVE_MS`: something for a stall to show on, and for the gateway to answer |
| Silent | `PICO_IPV4_LINK_KEEPALIVE_MISSES` keepalives to the gateway in a row with no frame received; the stack treats the link as down |
| Stall | Frames pending at the link with none taken for `PICO_IPV4_LINK_STALL_MS`; the stack treats the link as down |
| Pass | One run of the service worker: at most `PICO_IPV4_FRAMES_PER_PASS` frames |
| Protocol handler | A function registered with `ipv4_register_protocol()` to receive one protocol number's packets |
| Receive frame, transmit frame | The stack's two buffers. A reply is built in the second while the request is read from the first |
| Send buffer | A TCP connection's queue of data not yet acknowledged; segments are built from it each time they are sent |
| Service worker | The stack's when-pending worker: applies link changes and reads frames |
| Singleton | One stack per program: one link, one address |
| Stage | A step of the bottom-up build: 1 IP, 2 UDP and DHCP, 3 TCP, 4 DNS, SNTP, mDNS |
| Unsent retry | A DNS question or SNTP request that never left, for an ARP miss, is sent again after 250 ms without counting as a try |
| Tick | The stack's one-second at-time worker, armed only while an ARP entry exists |
| Wait piece | The DHCP timer is armed for at most an hour at a time; a longer wait is several pieces |

## Pico SDK

| Term | Meaning |
|---|---|
| Alarm pool | The SDK's set of software timers on one hardware alarm, serviced on one core |
| Async context | `pico/async_context.h`: a place where registered workers run one at a time, so their state needs no locking |
| At-time worker | A worker run once at a given time; re-armed by hand to repeat |
| Context lock | The async context's recursive lock; thread code holds it to touch the workers' state |
| `execute_sync` | `async_context_execute_sync()`: run a function in the context and wait for it |
| Hardware alarm | One of the timer's four compare channels |
| Low-priority IRQ | The interrupt a threadsafe background context runs its workers in |
| `set_work_pending` | `async_context_set_work_pending()`: mark a when-pending worker to run. Safe from any interrupt on either core |
| Threadsafe background context | The async context type that runs workers in a low-priority interrupt, with no polling |
| Thread code | Code not in an interrupt: `main()` and what it calls |
| User IRQ | One of the interrupt numbers the SDK leaves free for software use |
| When-pending worker | A worker run whenever it has been marked pending |

## USB and lib_pico_usb

| Term | Meaning |
|---|---|
| CDC-NCM | Network Control Model: the USB class that carries Ethernet frames in NTBs |
| Data interface | The NCM interface with the bulk endpoints. Frames move only while the host has it enabled (alternate setting 1) |
| Device | The USB sense: the board. In IP terms the board and the PC are both hosts |
| DPRAM | The USB controller's dual-port RAM holding the endpoint buffers |
| `frames_available` | NCM driver callback, called in the interrupt once per parsed NTB with frames queued to read |
| Host | The USB sense: the PC the board is plugged into |
| NAK | The device's "not now" to the host. The NCM driver NAKs while received frames are unread, so none are lost |
| NTB | NCM Transfer Block: one USB transfer holding a header, a pointer table and one or more frames |
| SET_INTERFACE | The request by which the host enables or disables the data interface |
| SPSC ring | Single-producer, single-consumer ring buffer: safe between an interrupt and a reader on another core without a lock |
| `USB_IRQ_CORE` | Example build option: which core services the USB interrupt |

## Testing

Terms from the stack's own host test suite, which is not in this repository;
`async_context_fake.c` is also kept in `test/sshd`.

| Term | Meaning |
|---|---|
| ASan, UBSan | Compiler sanitizers for memory errors and undefined behaviour; on in the host tests |
| Fake context | `async_context_fake.c`: an async context on simulated time, run by the test |
| Fake link | `link_fake.c`: queues standing in for the wire |
| Host test | A test built with the system compiler and run on the development machine |
| Reference checksum | The tests' own checksum routine, written apart from the stack's |
