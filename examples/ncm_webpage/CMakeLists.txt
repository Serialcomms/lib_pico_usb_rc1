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
set(picotoolVersion 2.3.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================

# pico, pico_w, pico2, pico2_w, pimoroni_tiny2350, pimoroni_pico_plus2_rp2350 ...
set(PICO_BOARD pico CACHE STRING "Board type")

# lib_pico_usb replaces TinyUSB
set(SKIP_TINYUSB 1)

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(ncm_webpage C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

add_executable(ncm_webpage
    main.c
    board_clock.c
    board_page.c
    http_server.c
    http_tcp.c
    ../common/led.c
)

target_include_directories(ncm_webpage PRIVATE ../common)

pico_set_program_name(ncm_webpage "ncm_webpage")
pico_set_program_version(ncm_webpage "0.1")

# No console: UART stdio is unused and USB stdio pulls in TinyUSB
pico_enable_stdio_uart(ncm_webpage 0)
pico_enable_stdio_usb(ncm_webpage 0)

# lib_pico_usb first, so that lib_pico_ipv4 finds pico_usb_ncm to bind to
add_subdirectory(../../lib_pico_usb lib_pico_usb)
add_subdirectory(../../lib_pico_ipv4 lib_pico_ipv4)

target_link_libraries(ncm_webpage
    pico_stdlib
    pico_unique_id
    pico_aon_timer
    pico_ipv4_usb_ncm
    pico_ipv4_dhcp
    pico_ipv4_tcp
    pico_ipv4_dns
    pico_ipv4_sntp
    pico_ipv4_mdns
)

# Which core services the USB interrupt: 0 (default) or 1, e.g.
#   cmake -DUSB_IRQ_CORE=1 ...
# The IP stack's async context stays on core 0 either way.
set(USB_IRQ_CORE 0 CACHE STRING "Core that services the USB interrupt (0 or 1)")

if (USB_IRQ_CORE EQUAL 1)
    target_link_libraries(ncm_webpage pico_usb_multicore)
endif()

target_compile_definitions(ncm_webpage PRIVATE USB_IRQ_CORE=${USB_IRQ_CORE})

target_compile_definitions(ncm_webpage PRIVATE
    PICO_USB_MAX_CLASS_INSTANCES=1
)

# HTTP connection slots, each with a page buffer of HTTP_BODY_MAX bytes. A
# browser opens a spare connection or two beside the one it uses. The stack
# is given one connection more, so a caller with no slot is refused at once
# and not left to time out.
set(HTTP_MAX_CONNECTIONS 3 CACHE STRING "HTTP connection slots")
set(HTTP_BODY_MAX 4096 CACHE STRING "Page buffer per slot, bytes")
math(EXPR TCP_CONNECTIONS "${HTTP_MAX_CONNECTIONS} + 1")

target_compile_definitions(ncm_webpage PRIVATE
    HTTP_MAX_CONNECTIONS=${HTTP_MAX_CONNECTIONS}
    HTTP_BODY_MAX=${HTTP_BODY_MAX}
    PICO_IPV4_TCP_CONNECTIONS=${TCP_CONNECTIONS}
    PICO_IPV4_TCP_LISTENERS=1
)

set(HTTP_PORT 80 CACHE STRING "HTTP listening port")
set(HTTP_REFRESH_SECONDS 5 CACHE STRING "Page auto-refresh, seconds; 0 for none")

target_compile_definitions(ncm_webpage PRIVATE
    HTTP_PORT=${HTTP_PORT}
    HTTP_REFRESH_SECONDS=${HTTP_REFRESH_SECONDS}
)

# The chip's temperature sensor, on the page
set(HTTP_TEMPERATURE 1 CACHE STRING "Show the chip die temperature (0 or 1)")

target_compile_definitions(ncm_webpage PRIVATE HTTP_TEMPERATURE=${HTTP_TEMPERATURE})

if (HTTP_TEMPERATURE)
    target_link_libraries(ncm_webpage hardware_adc)
endif()

# The name given to the DHCP server, and answered for as <name>.local by
# mDNS. One label: letters, digits and hyphens.
#
#   cmake -DDEVICE_HOSTNAME=bench-pico ...
set(DEVICE_HOSTNAME "pico-ipv4" CACHE STRING "Hostname: sent to the DHCP server, and <name>.local")

# A bad name panics before USB starts, so the board would look dead; catch
# it here. The responder appends .local itself.
string(LENGTH "${DEVICE_HOSTNAME}" DEVICE_HOSTNAME_LENGTH)
if (DEVICE_HOSTNAME MATCHES "\\." OR DEVICE_HOSTNAME_LENGTH LESS 1 OR DEVICE_HOSTNAME_LENGTH GREATER 63)
    message(FATAL_ERROR
        "DEVICE_HOSTNAME must be a single label of 1 to 63 characters with no dots: '${DEVICE_HOSTNAME}'. "
        "Use 'bench-pico', not 'bench-pico.local'.")
endif()

target_compile_definitions(ncm_webpage PRIVATE DEVICE_HOSTNAME="${DEVICE_HOSTNAME}")

# A fixed address in a /24 instead of DHCP:
#
#   cmake -DDEVICE_IP=192.168.7.1 ...
#
# Split here, not parsed in C, so a typo is a configure error.
set(DEVICE_IP "" CACHE STRING "Fixed IPv4 address; empty for DHCP")

if (NOT DEVICE_IP STREQUAL "")
    string(REPLACE "." ";" DEVICE_IP_PARTS "${DEVICE_IP}")
    list(LENGTH DEVICE_IP_PARTS DEVICE_IP_PART_COUNT)

    if (NOT DEVICE_IP_PART_COUNT EQUAL 4)
        message(FATAL_ERROR "DEVICE_IP must be four dotted decimal octets, not '${DEVICE_IP}'")
    endif()

    set(DEVICE_IP_INDEX 0)

    foreach(DEVICE_IP_NAME IN ITEMS A B C D)
        list(GET DEVICE_IP_PARTS ${DEVICE_IP_INDEX} DEVICE_IP_OCTET)

        if (NOT DEVICE_IP_OCTET MATCHES "^[0-9]+$" OR DEVICE_IP_OCTET GREATER 255)
            message(FATAL_ERROR "DEVICE_IP octet '${DEVICE_IP_OCTET}' in '${DEVICE_IP}' is not 0-255")
        endif()

        target_compile_definitions(ncm_webpage PRIVATE DEVICE_IP_${DEVICE_IP_NAME}=${DEVICE_IP_OCTET})
        math(EXPR DEVICE_IP_INDEX "${DEVICE_IP_INDEX} + 1")
    endforeach()

    message(STATUS "ncm_webpage: fixed address ${DEVICE_IP}")
endif()

# Where the time comes from
#
#   cmake -DNTP_SERVER=time.cloudflare.com ...
set(NTP_SERVER "pool.ntp.org" CACHE STRING "NTP server name")

target_compile_definitions(ncm_webpage PRIVATE NTP_SERVER_NAME="${NTP_SERVER}")

# For a board with an active-low LED whose header does not say so:
#   cmake -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(ncm_webpage PRIVATE
        PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# Git commit for the page, regenerated at every build
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(ncm_webpage_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(ncm_webpage ncm_webpage_version)
target_include_directories(ncm_webpage PRIVATE ${BUILD_VERSION_DIR})

# Shown on the page, since builds can share a commit
set(UF2_VERSION "V01" CACHE STRING "Build label shown on the page")

target_compile_definitions(ncm_webpage PRIVATE BUILD_UF2_VERSION="${UF2_VERSION}")

# Show flash and RAM use at the end of the link
target_link_options(ncm_webpage PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ncm_webpage)
