# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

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

# pico, pico_w, pico2, pico2_w, pimoroni_tiny2350, pimoroni_pico_plus2_rp2350 ...
set(PICO_BOARD pico CACHE STRING "Board type")

# lib_pico_usb replaces TinyUSB
set(SKIP_TINYUSB 1)

include(pico_sdk_import.cmake)

project(ssh_server C CXX ASM)

pico_sdk_init()

add_executable(ssh_server main.c)

pico_set_program_name(ssh_server "ssh_server")
pico_set_program_version(ssh_server "0.1")

# The console is the SSH session; neither UART nor USB stdio
pico_enable_stdio_uart(ssh_server 0)
pico_enable_stdio_usb(ssh_server 0)

add_subdirectory(../../lib_pico_usb lib_pico_usb)

if (NOT TARGET pico_usb_ncm_sshd)
    message(FATAL_ERROR "ssh_server needs the SDK's mbedTLS: git -C ${PICO_SDK_PATH} submodule update --init lib/mbedtls")
endif()

target_link_libraries(ssh_server
    pico_stdlib
    pico_unique_id
    hardware_adc
    pico_ipv4_usb_ncm
    pico_ipv4_tcp
    pico_ipv4_dhcp
    pico_usb_ncm_sshd
)

# ----------------------------------------------------------------------------
# Login
# ----------------------------------------------------------------------------

set(SSH_USER "pico" CACHE STRING "Login name")
set(SSH_PASSWORD "" CACHE STRING "Password; only its SHA-256 is built in")

if (SSH_PASSWORD STREQUAL "")
    message(FATAL_ERROR "ssh_server needs -DSSH_PASSWORD=...; there is no default password")
endif()

# The password as SHA-256 bytes, 0xab,0xcd,... for an array initialiser
string(SHA256 SSH_PASSWORD_HASH "${SSH_PASSWORD}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," SSH_PASSWORD_BYTES "${SSH_PASSWORD_HASH}")

target_compile_definitions(ssh_server PRIVATE
    SSH_USER="${SSH_USER}"
    SSH_PASSWORD_SHA256=${SSH_PASSWORD_BYTES}
)

# ----------------------------------------------------------------------------
# Network
# ----------------------------------------------------------------------------

# mDNS name, one label, without .local. The default follows the chip.
if (PICO_RP2040)
    set(MDNS_DEFAULT "rp2040")
else()
    set(MDNS_DEFAULT "rp2350")
endif()
set(MDNS_NAME "${MDNS_DEFAULT}" CACHE STRING "mDNS hostname, one label, without .local; empty to leave mDNS out")

if (MDNS_NAME MATCHES "\\.")
    message(FATAL_ERROR "MDNS_NAME must be a single label with no dots: '${MDNS_NAME}'")
endif()

if (MDNS_NAME STREQUAL "")
    target_compile_definitions(ssh_server PRIVATE SSH_SERVER_MDNS=0)
else()
    target_compile_definitions(ssh_server PRIVATE SSH_SERVER_MDNS=1 MDNS_NAME="${MDNS_NAME}")
    target_link_libraries(ssh_server pico_ipv4_mdns)
endif()

# One TCP connection, the session: about 3 KB less than two. A second
# client's SYN is dropped while it lasts, so that client waits and gets in
# once the session ends (usb_ncm_sshd.h, SESSIONS AND TCP).
target_compile_definitions(ssh_server PRIVATE
    PICO_IPV4_TCP_CONNECTIONS=1
)

target_include_directories(ssh_server PRIVATE ${CMAKE_CURRENT_LIST_DIR})

# ----------------------------------------------------------------------------
# USB and memory
# ----------------------------------------------------------------------------

# bcdDevice. Bump it to get past a failure Windows has cached for these IDs
# (docs/HOST_WINDOWS.md, "Recovering the machine").
set(DEVICE_VERSION "0x0100" CACHE STRING "USB bcdDevice; bump to get past a cached Windows failure")

# One class instance (NCM). The SSH key exchange needs more than the
# default 2 KB of main stack (usb_ncm_sshd.h, STACK); 4 KB is all of
# SCRATCH_Y on both chips.
target_compile_definitions(ssh_server PRIVATE
    DEVICE_VERSION=${DEVICE_VERSION}
    PICO_USB_MAX_CLASS_INSTANCES=1
    PICO_STACK_SIZE=0x1000
)

# For boards whose header omits it, such as the Pimoroni Tiny 2350:
#   cmake -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(ssh_server PRIVATE PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# ----------------------------------------------------------------------------
# Version
# ----------------------------------------------------------------------------

# Git commit for the banner, regenerated at every build
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(ssh_server_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(ssh_server ssh_server_version)
target_include_directories(ssh_server PRIVATE ${BUILD_VERSION_DIR})

# Show flash and RAM use at the end of the link
target_link_options(ssh_server PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ssh_server)

# A copy of the .uf2 with a version suffix, also shown on the banner
set(UF2_VERSION "V01" CACHE STRING "Suffix added to a copy of the .uf2")
target_compile_definitions(ssh_server PRIVATE UF2_VERSION="${UF2_VERSION}")

add_custom_command(TARGET ssh_server POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE_DIR:ssh_server>/ssh_server.uf2
            $<TARGET_FILE_DIR:ssh_server>/ssh_server_${UF2_VERSION}.uf2
    COMMENT "Copying ssh_server.uf2 to ssh_server_${UF2_VERSION}.uf2"
)
