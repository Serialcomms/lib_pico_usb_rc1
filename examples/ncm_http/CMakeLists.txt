# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 15_2_Rel1)
set(picotoolVersion 2.3.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================

# pico, pico_w, pico2, pico2_w, pimoroni_pico_plus2_rp2350 ...
set(PICO_BOARD pico CACHE STRING "Board type")

# lib_pico_usb replaces TinyUSB: leave it out of the SDK entirely, so a
# stray pico_enable_stdio_usb(... 1) cannot link a second USB stack.
set(SKIP_TINYUSB 1)

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(ncm_http C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

# http_server.c: HTTP logic, no IP stack or SDK, so the host tests can call
# it. http_tcp.c: that logic over lib_pico_ipv4's TCP. main.c: the page, the
# network events and the console.
add_executable(ncm_http
    main.c
    http_server.c
    http_tcp.c
)

pico_set_program_name(ncm_http "ncm_http")
pico_set_program_version(ncm_http "0.1")

# Both must be off: UART stdio would compete for printf, and USB stdio pulls in TinyUSB
pico_enable_stdio_uart(ncm_http 0)
pico_enable_stdio_usb(ncm_http 0)

# The USB stack, and lib_pico_ipv4 with it (../../lib_pico_ipv4)
add_subdirectory(../../lib_pico_usb lib_pico_usb)

if (NOT TARGET pico_ipv4_usb_ncm)
    message(FATAL_ERROR
        "lib_pico_ipv4 is missing: lib_pico_usb looks for it in ../../lib_pico_ipv4, "
        "or wherever PICO_USB_IPV4_PATH points.")
endif()

# The console library is chosen below
target_link_libraries(ncm_http
    pico_stdlib
    pico_async_context_base
    pico_ipv4_usb_ncm
    pico_ipv4_tcp
    pico_ipv4_dhcp
    pico_ipv4_dns
    pico_ipv4_sntp
    pico_aon_timer
)

# Where the console is:
#
#   usb      a USB serial port beside the network interface (the default)
#   telnet   telnet on port 23, keys sent as pressed: telnet rp2350.local
#   tcp      raw TCP on port 23, no negotiation: nc rp2350.local 23
#   ssh      SSH on port 22, password login: ssh pico@rp2350.local
#
#   cmake -DHTTP_CONSOLE=telnet ...
#   cmake -DHTTP_CONSOLE=ssh -DSSH_PASSWORD=... [-DSSH_USER=pico] ...
#
# With telnet, tcp or ssh the device is a plain network adapter, with no
# serial port. ssh needs the SDK's mbedTLS (lib/mbedtls submodule).
set(HTTP_CONSOLE "usb" CACHE STRING "Console: usb, telnet, tcp or ssh")
set(SSH_USER "pico" CACHE STRING "HTTP_CONSOLE=ssh: login name")
set(SSH_PASSWORD "" CACHE STRING "HTTP_CONSOLE=ssh: password; only its SHA-256 is built in")

if (HTTP_CONSOLE STREQUAL "telnet" OR HTTP_CONSOLE STREQUAL "tcp")
    target_link_libraries(ncm_http pico_usb_ncm_telnet)
    target_compile_definitions(ncm_http PRIVATE HTTP_CONSOLE_TELNET=1)
    if (HTTP_CONSOLE STREQUAL "tcp")
        target_compile_definitions(ncm_http PRIVATE HTTP_CONSOLE_RAW=1)
    endif()
elseif (HTTP_CONSOLE STREQUAL "ssh")
    if (NOT TARGET pico_usb_ncm_sshd)
        message(FATAL_ERROR "HTTP_CONSOLE=ssh needs the SDK's mbedTLS: "
                            "git -C $PICO_SDK_PATH submodule update --init lib/mbedtls")
    endif()
    if (SSH_PASSWORD STREQUAL "")
        message(FATAL_ERROR "HTTP_CONSOLE=ssh needs -DSSH_PASSWORD=...; there is no default password")
    endif()

    # The password as SHA-256 bytes, 0xab,0xcd,... for an array initialiser
    string(SHA256 SSH_PASSWORD_HASH "${SSH_PASSWORD}")
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," SSH_PASSWORD_BYTES "${SSH_PASSWORD_HASH}")

    target_link_libraries(ncm_http pico_usb_ncm_sshd)

    # The key exchange's elliptic-curve arithmetic needs more than the
    # default 2 KB of main stack (usb_ncm_sshd.h, STACK). 4 KB is all of
    # SCRATCH_Y on both chips.
    target_compile_definitions(ncm_http PRIVATE
        PICO_STACK_SIZE=0x1000
        HTTP_CONSOLE_SSH=1
        HTTP_CONSOLE_TELNET=0
        HTTP_SSH_USER="${SSH_USER}"
        HTTP_SSH_PASSWORD_SHA256=${SSH_PASSWORD_BYTES}
    )
elseif (HTTP_CONSOLE STREQUAL "usb")
    target_link_libraries(ncm_http pico_usb_cdc)
    target_compile_definitions(ncm_http PRIVATE HTTP_CONSOLE_TELNET=0)
else()
    message(FATAL_ERROR "HTTP_CONSOLE must be usb, telnet, tcp or ssh, not '${HTTP_CONSOLE}'")
endif()

message(STATUS "ncm_http: console ${HTTP_CONSOLE}")

# Core for the USB interrupt (0 or 1). The IP stack's async context, and
# with it the server, stays on the core running main().
set(USB_IRQ_CORE 0 CACHE STRING "Core that services the USB interrupt (0 or 1)")

if (USB_IRQ_CORE EQUAL 1)
    target_link_libraries(ncm_http pico_usb_multicore)
endif()

target_compile_definitions(ncm_http PRIVATE USB_IRQ_CORE=${USB_IRQ_CORE})

# Delay before connecting to the bus, standing in for slow setup
set(USB_CONNECT_DELAY_MS 0 CACHE STRING "Delay before the device connects to the bus, in ms")
target_compile_definitions(ncm_http PRIVATE USB_CONNECT_DELAY_MS=${USB_CONNECT_DELAY_MS})

# Two class instances: console and NCM. NTB blocks of 4096 hold two frames,
# enough for a 3 KB page; the transmit queue matches the IN block, since a
# block holds only what is queued.
target_compile_definitions(ncm_http PRIVATE
    PICO_USB_MAX_CLASS_INSTANCES=2
    PICO_USB_NCM_NTB_IN_SIZE=4096
    PICO_USB_NCM_NTB_OUT_SIZE=4096
    PICO_USB_NCM_TX_QUEUE_SIZE=4096
    PICO_USB_CDC_TX_BUFFER_SIZE=2048
    PICO_USB_CDC_RX_BUFFER_SIZE=256
)

target_include_directories(ncm_http PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# ----------------------------------------------------------------------------
# The HTTP server's own options
# ----------------------------------------------------------------------------


set(HTTP_PORT 80 CACHE STRING "TCP port the page is served on")

# mDNS name, one label, without .local: http://rp2350.local/. The responder
# answers for a single label (RFC 6762's flat namespace), so "www.rp2350"
# cannot work. The default follows the chip.
if (PICO_RP2040)
    set(HTTP_MDNS_DEFAULT "rp2040")
else()
    set(HTTP_MDNS_DEFAULT "rp2350")
endif()
# A second board on the same host becomes rp2350-2.local; main.c renames on
# conflict, which the responder leaves to the application.
set(HTTP_MDNS_NAME "${HTTP_MDNS_DEFAULT}" CACHE STRING "mDNS hostname, one label, without .local; empty to leave mDNS out")

# A dot would fail silently; catch it here
if (NOT HTTP_MDNS_NAME STREQUAL "" AND HTTP_MDNS_NAME MATCHES "\\.")
    message(FATAL_ERROR
        "HTTP_MDNS_NAME must be a single label with no dots: '${HTTP_MDNS_NAME}'. "
        "The responder appends .local itself, so use 'rp2350', not 'rp2350.local' "
        "or 'www.rp2350'.")
endif()

# Page auto-refresh in seconds; 0 off (for browser developer tools)
set(HTTP_REFRESH_SECONDS 5 CACHE STRING "Page auto-refresh interval; 0 to turn it off")

# RAM: HTTP_MAX_CONNECTIONS * (HTTP_BODY_MAX + ~450), just under 12 KB.
# Browsers open two or three connections per page. A page too large is
# truncated, and the counters report the largest page built.
set(HTTP_MAX_CONNECTIONS 3 CACHE STRING "Simultaneous connections; each costs a page buffer")
set(HTTP_BODY_MAX 3584 CACHE STRING "Bytes of page buffer per connection")

# Cap on one send; 0 means 1460. A small value (256) sends every page in
# many pieces, for testing.
set(HTTP_WRITE_CHUNK_MAX 0 CACHE STRING "Cap on one TCP send; 0 means 1460")

# On-chip temperature (the die, not the room); 0 leaves out the ADC
set(HTTP_TEMPERATURE 1 CACHE STRING "Show the on-chip temperature sensor reading")

target_compile_definitions(ncm_http PRIVATE
    HTTP_PORT=${HTTP_PORT}
    HTTP_REFRESH_SECONDS=${HTTP_REFRESH_SECONDS}
    HTTP_MAX_CONNECTIONS=${HTTP_MAX_CONNECTIONS}
    HTTP_BODY_MAX=${HTTP_BODY_MAX}
    HTTP_TEMPERATURE=${HTTP_TEMPERATURE}
)

# An empty name leaves mDNS out of the build
if (HTTP_MDNS_NAME STREQUAL "")
    target_compile_definitions(ncm_http PRIVATE HTTP_MDNS=0)
    message(STATUS "ncm_http: mDNS off, so the address has to come from the console")
else()
    target_compile_definitions(ncm_http PRIVATE
        HTTP_MDNS=1
        HTTP_MDNS_NAME="${HTTP_MDNS_NAME}"
    )
    target_link_libraries(ncm_http pico_ipv4_mdns)
    message(STATUS "ncm_http: mDNS on, http://${HTTP_MDNS_NAME}.local:${HTTP_PORT}/")
endif()

if (NOT HTTP_WRITE_CHUNK_MAX EQUAL 0)
    target_compile_definitions(ncm_http PRIVATE HTTP_WRITE_CHUNK_MAX=${HTTP_WRITE_CHUNK_MAX})
    message(STATUS "ncm_http: TCP sends capped at ${HTTP_WRITE_CHUNK_MAX} bytes")
endif()

if (HTTP_TEMPERATURE)
    target_link_libraries(ncm_http hardware_adc)
endif()

message(STATUS "ncm_http: port ${HTTP_PORT}, ${HTTP_MAX_CONNECTIONS} connections, ${HTTP_BODY_MAX} byte pages, refresh ${HTTP_REFRESH_SECONDS}s")

# NTP server name, resolved through the lease's DNS server. On a corporate
# network use its own server: outbound UDP 123 is often blocked.
set(NTP_SERVER "pool.ntp.org" CACHE STRING "NTP server name")

target_compile_definitions(ncm_http PRIVATE SNTP_SERVER_ADDRESS="${NTP_SERVER}")

message(STATUS "ncm_http: NTP server ${NTP_SERVER}")

# lib_pico_ipv4's tables. TCP: a connection per HTTP slot, the console's,
# and one more, so that a connection beyond the slots or a second console
# client is accepted and then closed rather than left unanswered. Listeners:
# HTTP and the console. UDP: DHCP and mDNS hold one each, DNS and SNTP take
# one while asking.
math(EXPR HTTP_TCP_CONNECTIONS "${HTTP_MAX_CONNECTIONS} + 2")

target_compile_definitions(ncm_http PRIVATE
    PICO_IPV4_TCP_CONNECTIONS=${HTTP_TCP_CONNECTIONS}
    PICO_IPV4_TCP_LISTENERS=2
    PICO_IPV4_UDP_PORTS=6
)

# bcdDevice. Bump it to get past a failure Windows has cached for these IDs
# (docs/HOST_WINDOWS.md, "Recovering the machine").
set(DEVICE_VERSION "0x0100" CACHE STRING "USB bcdDevice; bump to get past a cached Windows failure")

target_compile_definitions(ncm_http PRIVATE DEVICE_VERSION=${DEVICE_VERSION})

message(STATUS "ncm_http: device version ${DEVICE_VERSION}")

# For boards whose header omits it, such as the Pimoroni Tiny 2350:
#   cmake -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(ncm_http PRIVATE
        PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# RGB status LED pins, from the board header on the Tiny 2040 / 2350, or:
#   cmake -DLED_RGB_R_PIN=18 -DLED_RGB_G_PIN=19 -DLED_RGB_B_PIN=20 ...
# LED_RGB_ACTIVE_LOW defaults to 1.
foreach(LED_RGB_OPTION LED_RGB_R_PIN LED_RGB_G_PIN LED_RGB_B_PIN LED_RGB_ACTIVE_LOW)
    if (DEFINED ${LED_RGB_OPTION})
        target_compile_definitions(ncm_http PRIVATE ${LED_RGB_OPTION}=${${LED_RGB_OPTION}})
    endif()
endforeach()

# Git commit for the banner and page, regenerated at every build
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(ncm_http_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(ncm_http ncm_http_version)
target_include_directories(ncm_http PRIVATE ${BUILD_VERSION_DIR})

# Show flash and RAM use at the end of the link
target_link_options(ncm_http PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ncm_http)

# A copy of the .uf2 with a version suffix; ncm_http.uf2 is still written
set(UF2_VERSION "V02" CACHE STRING "Suffix added to a copy of the .uf2")

# ...and shown in the banner and page, since builds can share a commit
target_compile_definitions(ncm_http PRIVATE BUILD_UF2_VERSION="${UF2_VERSION}")

add_custom_command(TARGET ncm_http POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE_DIR:ncm_http>/ncm_http.uf2
            $<TARGET_FILE_DIR:ncm_http>/ncm_http_${UF2_VERSION}.uf2
    COMMENT "Copying ncm_http.uf2 to ncm_http_${UF2_VERSION}.uf2"
)
