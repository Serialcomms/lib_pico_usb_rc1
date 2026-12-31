/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_config.h
 *  \defgroup pico_ipv4_config pico_ipv4_config
 *  \ingroup pico_ipv4
 *
 * \brief Compile-time configuration
 *
 * Override with target_compile_definitions()
 * on the application target. The defaults suit light use: one peer, or a
 * few on a bridged network.
 */

#ifndef PICO_IPV4_CONFIG_H
#define PICO_IPV4_CONFIG_H

/* Largest IP packet, header included. The frame buffers are this plus the
 * 14-byte Ethernet header. */
#ifndef PICO_IPV4_MTU
#define PICO_IPV4_MTU                   1500
#endif

/* Resolved neighbours. A private USB link has one; a bridged network adds
 * the gateway and whoever else talks to the device. The oldest is replaced
 * when the table is full. */
#ifndef PICO_IPV4_ARP_TABLE_SIZE
#define PICO_IPV4_ARP_TABLE_SIZE        4
#endif

/* An entry not confirmed by traffic from its owner for this long is
 * forgotten */
#ifndef PICO_IPV4_ARP_AGE_SECONDS
#define PICO_IPV4_ARP_AGE_SECONDS       300
#endif

/* Frames handled in one run of the worker before it yields to the other
 * workers of its async context. Bounds the time spent in the context's
 * low-priority interrupt; the rest are taken on the next run. */
#ifndef PICO_IPV4_FRAMES_PER_PASS
#define PICO_IPV4_FRAMES_PER_PASS       8
#endif

/* Upper-layer protocols that can register: ICMP and UDP always do, TCP
 * when linked, IGMP once a multicast group is joined */
#ifndef PICO_IPV4_MAX_PROTOCOLS
#define PICO_IPV4_MAX_PROTOCOLS         4
#endif

/* UDP ports that can be bound at once. The DHCP client and the mDNS
 * responder hold one each; the DNS resolver and the SNTP client take one
 * while a question is outstanding. */
#ifndef PICO_IPV4_UDP_PORTS
#define PICO_IPV4_UDP_PORTS             6
#endif

/* Multicast groups that can be joined at once. The mDNS responder joins
 * one. */
#ifndef PICO_IPV4_MULTICAST_GROUPS
#define PICO_IPV4_MULTICAST_GROUPS      2
#endif

/* The DHCP client's first DISCOVER after link-up waits a random time up to
 * this. RFC 2131 asks for 1000 to 10000. */
#ifndef PICO_IPV4_DHCP_START_DELAY_MS
#define PICO_IPV4_DHCP_START_DELAY_MS   1000
#endif

/* ICMP destination unreachable messages are sent no faster than one in
 * this time, after a burst of PICO_IPV4_ICMP_ERROR_BURST (RFC 1812 section
 * 4.3.2.8): the stack is not to be an echo for forged packets. */
#ifndef PICO_IPV4_ICMP_ERROR_INTERVAL_MS
#define PICO_IPV4_ICMP_ERROR_INTERVAL_MS 200
#endif

#ifndef PICO_IPV4_ICMP_ERROR_BURST
#define PICO_IPV4_ICMP_ERROR_BURST      6
#endif

/* A connection answers this many unacceptable segments a second with an
 * acknowledgement, and no more (RFC 5961 section 7). Counted for each
 * connection by itself: a count shared between them would tell one peer
 * about another's sequence numbers. */
#ifndef PICO_IPV4_TCP_CHALLENGE_LIMIT
#define PICO_IPV4_TCP_CHALLENGE_LIMIT   10
#endif

/* Resets for segments which belong to no connection are sent no faster
 * than one in this time, after a burst of PICO_IPV4_TCP_RESET_BURST: the
 * stack is not to be an echo for forged segments. */
#ifndef PICO_IPV4_TCP_RESET_INTERVAL_MS
#define PICO_IPV4_TCP_RESET_INTERVAL_MS 100
#endif

#ifndef PICO_IPV4_TCP_RESET_BURST
#define PICO_IPV4_TCP_RESET_BURST       10
#endif

/* How long the DHCP client waits for an answer to its ARP probe of a newly
 * leased address before using it (RFC 2131 section 4.4.1). If another
 * station answers, the address is declined. 0: no probe. */
#ifndef PICO_IPV4_DHCP_PROBE_WAIT_MS
#define PICO_IPV4_DHCP_PROBE_WAIT_MS    500
#endif

/* TCP connections open at once, in any state. Each costs its send buffer
 * and about 120 bytes. */
#ifndef PICO_IPV4_TCP_CONNECTIONS
#define PICO_IPV4_TCP_CONNECTIONS       2
#endif

/* Ports that can be listening at once */
#ifndef PICO_IPV4_TCP_LISTENERS
#define PICO_IPV4_TCP_LISTENERS         2
#endif

/* Bytes a connection can hold queued or sent and not yet acknowledged.
 * Two full segments by default. */
#ifndef PICO_IPV4_TCP_SEND_BUFFER
#define PICO_IPV4_TCP_SEND_BUFFER       2920
#endif

/* The receive window offered. Nothing is buffered here - data goes to the
 * application as it arrives - so this only bounds what the peer has in
 * flight, which waits in the link driver. At most 65535. */
#ifndef PICO_IPV4_TCP_RECEIVE_WINDOW
#define PICO_IPV4_TCP_RECEIVE_WINDOW    5840
#endif

/* Retransmission timeout bounds (RFC 6298 asks for a 1 s minimum) */
#ifndef PICO_IPV4_TCP_RTO_MIN_MS
#define PICO_IPV4_TCP_RTO_MIN_MS        1000
#endif

#ifndef PICO_IPV4_TCP_RTO_MAX_MS
#define PICO_IPV4_TCP_RTO_MAX_MS        60000
#endif

/* Retransmissions of one segment before the connection is given up: with
 * the defaults, 183 s (RFC 1122 section 4.2.3.5 asks for at least 100 s,
 * and 180 s for a SYN) */
#ifndef PICO_IPV4_TCP_MAX_RETRANSMITS
#define PICO_IPV4_TCP_MAX_RETRANSMITS   8
#endif

/* The same for the SYN-ACK answering a connection attempt, kept low so
 * that attempts abandoned by the peer do not hold connections for long */
#ifndef PICO_IPV4_TCP_MAX_SYN_ACK_RETRANSMITS
#define PICO_IPV4_TCP_MAX_SYN_ACK_RETRANSMITS 4
#endif

/* How long a peer may keep its receive window closed, answering probes,
 * before the probes count towards PICO_IPV4_TCP_MAX_RETRANSMITS and the
 * connection is given up. RFC 9293 section 3.8.6.1 would keep it open for
 * ever; RFC 6429 allows this. 0: for ever. */
#ifndef PICO_IPV4_TCP_PERSIST_LIMIT_MS
#define PICO_IPV4_TCP_PERSIST_LIMIT_MS  300000
#endif

/* A connection this end has closed is given up if the peer, having
 * acknowledged that, then says nothing for this long. Not in RFC 9293;
 * without it a peer that vanishes holds the connection for ever. */
#ifndef PICO_IPV4_TCP_FIN_WAIT_MS
#define PICO_IPV4_TCP_FIN_WAIT_MS       60000
#endif

/* How long a closed connection lingers to answer a repeated FIN. RFC 9293
 * asks for 240 s. A lingering connection is reused if none is free. */
#ifndef PICO_IPV4_TCP_TIME_WAIT_MS
#define PICO_IPV4_TCP_TIME_WAIT_MS      60000
#endif

/* DNS questions that can be outstanding at once */
#ifndef PICO_IPV4_DNS_QUERIES
#define PICO_IPV4_DNS_QUERIES           2
#endif

/* The longest name the resolver takes, as sent: one more than its length
 * written with dots. RFC 1035 allows 255. */
#ifndef PICO_IPV4_DNS_NAME_BYTES
#define PICO_IPV4_DNS_NAME_BYTES        64
#endif

/* The least time between one SNTP request and the next: RFC 5905 MINPOLL,
 * 16 s. RFC 4330 section 10: "A client MUST NOT under any conditions use a
 * poll interval less than 15 seconds", which is the least this may be set
 * to. A request asked for sooner is held until it may go. */
#ifndef PICO_IPV4_SNTP_MIN_INTERVAL_MS
#define PICO_IPV4_SNTP_MIN_INTERVAL_MS  16000
#endif

/* How long the SNTP client waits for its answer */
#ifndef PICO_IPV4_SNTP_TIMEOUT_MS
#define PICO_IPV4_SNTP_TIMEOUT_MS       3000
#endif

/* The time-to-live of the mDNS responder's address record, in seconds
 * (RFC 6762 section 10 recommends 120 for a host name) */
/* After a conflict, probe for the same name again this often, in case the
 * other host has gone. The conflict callback is made for the first conflict
 * only. 0: the name is left alone until the application starts the
 * responder again. */
#ifndef PICO_IPV4_MDNS_CONFLICT_RETRY_SECONDS
#define PICO_IPV4_MDNS_CONFLICT_RETRY_SECONDS 0
#endif

#ifndef PICO_IPV4_MDNS_TTL_SECONDS
#define PICO_IPV4_MDNS_TTL_SECONDS      120
#endif

/* Sockets open at once, of either type, counting connections not yet
 * accepted. Each costs its receive buffer and about 40 bytes; a stream
 * socket also uses one of PICO_IPV4_TCP_CONNECTIONS and a datagram socket
 * one of PICO_IPV4_UDP_PORTS. */
#ifndef PICO_IPV4_SOCKETS
#define PICO_IPV4_SOCKETS               4
#endif

/* What a socket holds for recv(). A stream socket that fills it closes the
 * TCP window and the peer sends the overflow again; a datagram socket
 * drops what does not fit (each datagram takes 8 bytes more than its
 * data). */
#ifndef PICO_IPV4_SOCKET_RECEIVE_BUFFER
#define PICO_IPV4_SOCKET_RECEIVE_BUFFER 2920
#endif

/* Results of getaddrinfo() not yet given back with freeaddrinfo() */
#ifndef PICO_IPV4_SOCKET_ADDRINFOS
#define PICO_IPV4_SOCKET_ADDRINFOS      2
#endif

/* A link that reports transmit progress is taken as down once frames have
 * waited this long with none taken by the far end, and as up again when
 * one is. A USB host that takes its network interface down gives no other
 * sign. Checked once a second, so the real figure is up to a second less.
 * 0 leaves the link's state to its driver alone. */
#ifndef PICO_IPV4_LINK_STALL_MS
#define PICO_IPV4_LINK_STALL_MS         3000
#endif

/* After this long with nothing received, a watched link is sent an ARP
 * request: for the gateway if the stack has one, and for its own address
 * if not. It gives a stall something to show on, and a gateway something
 * to answer. Needs an address. 0 sends none: a stall is then noticed at
 * the next frame the application or a timer sends, and silence not at
 * all. */
#ifndef PICO_IPV4_LINK_KEEPALIVE_MS
#define PICO_IPV4_LINK_KEEPALIVE_MS     5000
#endif

/* A host can remove its address from the interface and go on reading it.
 * A keepalive to the gateway that brings no frame of any kind back is sent
 * again a second later; after this many in a row the link is taken as
 * down. It comes up at the next frame received. 0 does not look for an
 * answer. */
#ifndef PICO_IPV4_LINK_KEEPALIVE_MISSES
#define PICO_IPV4_LINK_KEEPALIVE_MISSES 3
#endif

#ifndef PICO_IPV4_DEFAULT_TTL
#define PICO_IPV4_DEFAULT_TTL           64
#endif

#endif /* PICO_IPV4_CONFIG_H */
