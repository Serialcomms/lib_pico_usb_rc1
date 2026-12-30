# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# lib_pico_ipv4 - IPv4 for the RP2040 / RP2350, run from an SDK async context
#
#   add_subdirectory(path/to/lib_pico_usb)      # first, if the NCM binding is wanted
#   add_subdirectory(path/to/lib_pico_ipv4)
#
#   target_link_libraries(my_app pico_ipv4)             # the stack, on any ipv4_link_t
#   target_link_libraries(my_app pico_ipv4_usb_ncm)     # ... on lib_pico_usb's CDC-NCM
#   target_link_libraries(my_app pico_ipv4_dhcp)        # DHCP client
#   target_link_libraries(my_app pico_ipv4_tcp)         # TCP
#   target_link_libraries(my_app pico_ipv4_dns)         # DNS resolver
#   target_link_libraries(my_app pico_ipv4_sntp)        # SNTP client
#   target_link_libraries(my_app pico_ipv4_mdns)        # mDNS responder
#   target_link_libraries(my_app pico_ipv4_sockets)     # Berkeley sockets, prefixed names
#   target_link_libraries(my_app pico_ipv4_sockets_posix) # ... and the usual names and headers
#
# Configuration macros (include/ipv4_config.h) are set with
# target_compile_definitions() on the application target.

cmake_minimum_required(VERSION 3.13)

if (NOT TARGET pico_ipv4)

    # ---- the stack: Ethernet, ARP, IPv4, ICMP, IGMP, UDP ----
    add_library(pico_ipv4 INTERFACE)

    target_sources(pico_ipv4 INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_stack.c
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_link_watch.c
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_context.c
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_ethernet.c
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_arp.c
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_ip.c
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_icmp.c
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_multicast.c
        ${CMAKE_CURRENT_LIST_DIR}/core/ipv4_checksum.c
        ${CMAKE_CURRENT_LIST_DIR}/udp/ipv4_udp.c
    )

    # core: the stack's internal header, for udp/
    target_include_directories(pico_ipv4 INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/include
        ${CMAKE_CURRENT_LIST_DIR}/core
    )

    # The default context is a threadsafe background one of the stack's own
    # (core/ipv4_context.c): one user IRQ, and a hardware alarm if the
    # default alarm pool is on the other core.
    # pico_rand: IGMP report delays and ephemeral UDP ports.
    target_link_libraries(pico_ipv4 INTERFACE
        pico_async_context_threadsafe_background
        hardware_sync
        pico_rand
    )

    # ---- DHCP client ----
    add_library(pico_ipv4_dhcp INTERFACE)

    target_sources(pico_ipv4_dhcp INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/dhcp/ipv4_dhcp.c
        ${CMAKE_CURRENT_LIST_DIR}/dhcp/ipv4_dhcp_message.c
    )

    # For the stack's internal header
    target_include_directories(pico_ipv4_dhcp INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/core
    )

    # pico_rand: transaction identifiers and retransmission jitter
    target_link_libraries(pico_ipv4_dhcp INTERFACE
        pico_ipv4
        pico_rand
    )

    # ---- TCP ----
    add_library(pico_ipv4_tcp INTERFACE)

    target_sources(pico_ipv4_tcp INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/tcp/ipv4_tcp.c
        ${CMAKE_CURRENT_LIST_DIR}/tcp/ipv4_tcp_input.c
        ${CMAKE_CURRENT_LIST_DIR}/tcp/ipv4_tcp_output.c
    )

    target_include_directories(pico_ipv4_tcp INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/core
    )

    # pico_rand: initial sequence numbers and local ports
    target_link_libraries(pico_ipv4_tcp INTERFACE
        pico_ipv4
        pico_rand
    )

    # ---- DNS messages, shared by the resolver and the mDNS responder ----
    add_library(pico_ipv4_dns_message INTERFACE)

    target_sources(pico_ipv4_dns_message INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/dns/ipv4_dns_message.c
    )

    target_include_directories(pico_ipv4_dns_message INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/core
        ${CMAKE_CURRENT_LIST_DIR}/dns
    )

    target_link_libraries(pico_ipv4_dns_message INTERFACE
        pico_ipv4
    )

    # ---- DNS resolver ----
    add_library(pico_ipv4_dns INTERFACE)

    target_sources(pico_ipv4_dns INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/dns/ipv4_dns.c
    )

    target_link_libraries(pico_ipv4_dns INTERFACE
        pico_ipv4_dns_message
    )

    # ---- SNTP client ----
    add_library(pico_ipv4_sntp INTERFACE)

    target_sources(pico_ipv4_sntp INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/sntp/ipv4_sntp.c
    )

    target_include_directories(pico_ipv4_sntp INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/core
    )

    target_link_libraries(pico_ipv4_sntp INTERFACE
        pico_ipv4
    )

    # ---- mDNS responder ----
    add_library(pico_ipv4_mdns INTERFACE)

    target_sources(pico_ipv4_mdns INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/mdns/ipv4_mdns.c
    )

    target_link_libraries(pico_ipv4_mdns INTERFACE
        pico_ipv4_dns_message
    )

    # ---- Berkeley sockets, for ported code ----
    add_library(pico_ipv4_sockets INTERFACE)

    target_sources(pico_ipv4_sockets INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/sockets/ipv4_sockets.c
        ${CMAKE_CURRENT_LIST_DIR}/sockets/ipv4_sockets_stream.c
        ${CMAKE_CURRENT_LIST_DIR}/sockets/ipv4_sockets_datagram.c
        ${CMAKE_CURRENT_LIST_DIR}/sockets/ipv4_sockets_netdb.c
        ${CMAKE_CURRENT_LIST_DIR}/sockets/ipv4_sockets_poll.c
        ${CMAKE_CURRENT_LIST_DIR}/sockets/ipv4_sockets_platform.c
    )

    target_include_directories(pico_ipv4_sockets INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/sockets
    )

    # pico_sync: the semaphores a waiting call sleeps on
    target_link_libraries(pico_ipv4_sockets INTERFACE
        pico_ipv4_tcp
        pico_ipv4_dns
        pico_sync
    )

    # ... with <sys/socket.h>, <netinet/in.h>, <arpa/inet.h> and <netdb.h>
    add_library(pico_ipv4_sockets_posix INTERFACE)

    target_include_directories(pico_ipv4_sockets_posix INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/posix
    )

    target_link_libraries(pico_ipv4_sockets_posix INTERFACE
        pico_ipv4_sockets
    )

    # ---- the stack on lib_pico_usb's CDC-NCM driver ----
    if (TARGET pico_usb_ncm)

        add_library(pico_ipv4_usb_ncm INTERFACE)

        target_sources(pico_ipv4_usb_ncm INTERFACE
            ${CMAKE_CURRENT_LIST_DIR}/usb_ncm/ipv4_usb_ncm.c
        )

        target_include_directories(pico_ipv4_usb_ncm INTERFACE
            ${CMAKE_CURRENT_LIST_DIR}/core
        )

        target_link_libraries(pico_ipv4_usb_ncm INTERFACE
            pico_ipv4
            pico_usb_ncm
        )

    else()

        message(STATUS
            "lib_pico_ipv4: pico_ipv4_usb_ncm not available - add lib_pico_usb "
            "with add_subdirectory() before this directory.")

    endif()

endif()
