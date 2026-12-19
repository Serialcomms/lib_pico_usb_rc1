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

project(ncm_sockets C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

add_executable(ncm_sockets
    main.c
    ../common/led.c
)

target_include_directories(ncm_sockets PRIVATE ../common)

pico_set_program_name(ncm_sockets "ncm_sockets")
pico_set_program_version(ncm_sockets "0.1")

# No console: UART stdio is unused and USB stdio pulls in TinyUSB
pico_enable_stdio_uart(ncm_sockets 0)
pico_enable_stdio_usb(ncm_sockets 0)

# lib_pico_usb first, so that lib_pico_ipv4 finds pico_usb_ncm to bind to
add_subdirectory(../../lib_pico_usb lib_pico_usb)
add_subdirectory(../../lib_pico_ipv4 lib_pico_ipv4)

target_link_libraries(ncm_sockets
    pico_stdlib
    pico_ipv4_usb_ncm
    pico_ipv4_dhcp
    pico_ipv4_tcp
    pico_ipv4_mdns
    pico_ipv4_sockets_posix
    pico_multicore
)

# Which core services the USB interrupt: 0 (default) or 1, e.g.
#   cmake -DUSB_IRQ_CORE=1 ...
# The IP stack's async context stays on core 0 either way.
set(USB_IRQ_CORE 0 CACHE STRING "Core that services the USB interrupt (0 or 1)")

if (USB_IRQ_CORE EQUAL 1)
    target_link_libraries(ncm_sockets pico_usb_multicore)
endif()

target_compile_definitions(ncm_sockets PRIVATE USB_IRQ_CORE=${USB_IRQ_CORE})

target_compile_definitions(ncm_sockets PRIVATE
    PICO_USB_MAX_CLASS_INSTANCES=1
)

# Two echo clients, and a connection finishing after its socket closed
target_compile_definitions(ncm_sockets PRIVATE
    PICO_IPV4_TCP_CONNECTIONS=3
)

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

target_compile_definitions(ncm_sockets PRIVATE DEVICE_HOSTNAME="${DEVICE_HOSTNAME}")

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

        target_compile_definitions(ncm_sockets PRIVATE DEVICE_IP_${DEVICE_IP_NAME}=${DEVICE_IP_OCTET})
        math(EXPR DEVICE_IP_INDEX "${DEVICE_IP_INDEX} + 1")
    endforeach()

    message(STATUS "ncm_sockets: fixed address ${DEVICE_IP}")
endif()

# For a board with an active-low LED whose header does not say so:
#   cmake -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(ncm_sockets PRIVATE
        PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# Show flash and RAM use at the end of the link
target_link_options(ncm_sockets PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ncm_sockets)
