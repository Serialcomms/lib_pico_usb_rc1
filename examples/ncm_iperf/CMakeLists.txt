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

# pico, pico_w, pico2, pico2_w, pimoroni_tiny2350, pimoroni_pico_plus2_rp2350 ...
set(PICO_BOARD pico CACHE STRING "Board type")

# lib_pico_usb replaces TinyUSB: leave it out of the SDK entirely, so a
# stray pico_enable_stdio_usb(... 1) cannot link a second USB stack.
set(SKIP_TINYUSB 1)

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(ncm_iperf C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

add_executable(ncm_iperf
    main.c
    iperf.c
)

pico_set_program_name(ncm_iperf "ncm_iperf")
pico_set_program_version(ncm_iperf "0.1")

# Console: usb (CDC, the default), uart, or none. The CDC endpoints are
# polled by the host and spend transaction slots the network wants. none
# has no menu, so only host-driven tests run.
set(IPERF_CONSOLE "usb" CACHE STRING "Console transport: usb, uart or none")
set_property(CACHE IPERF_CONSOLE PROPERTY STRINGS usb uart none)

if (IPERF_CONSOLE STREQUAL "usb")
    set(IPERF_CONSOLE_VALUE 0)
elseif (IPERF_CONSOLE STREQUAL "uart")
    set(IPERF_CONSOLE_VALUE 1)
elseif (IPERF_CONSOLE STREQUAL "none")
    set(IPERF_CONSOLE_VALUE 2)
else()
    message(FATAL_ERROR "IPERF_CONSOLE must be usb, uart or none, not '${IPERF_CONSOLE}'")
endif()

message(STATUS "ncm_iperf: console ${IPERF_CONSOLE}")

target_compile_definitions(ncm_iperf PRIVATE IPERF_CONSOLE=${IPERF_CONSOLE_VALUE})

# USB stdio would pull in TinyUSB; UART stdio only for the uart console
pico_enable_stdio_usb(ncm_iperf 0)

if (IPERF_CONSOLE STREQUAL "uart")
    pico_enable_stdio_uart(ncm_iperf 1)
else()
    pico_enable_stdio_uart(ncm_iperf 0)
endif()

# The USB stack, which also brings in lib_pico_ipv4
add_subdirectory(../../lib_pico_usb lib_pico_usb)

# Only the iPerf endpoint: anything else on the link would be measured too
target_link_libraries(ncm_iperf
    hardware_adc
    pico_stdlib
    pico_ipv4_usb_ncm
    pico_ipv4_tcp
    pico_ipv4_dhcp
)

# The CDC driver only where the console is on the bus. A larger transmit
# buffer, so a full console screen does not block the main loop.
if (IPERF_CONSOLE STREQUAL "usb")
    target_link_libraries(ncm_iperf pico_usb_cdc)
    target_compile_definitions(ncm_iperf PRIVATE
        PICO_USB_MAX_CLASS_INSTANCES=2
        PICO_USB_CDC_TX_BUFFER_SIZE=4096
        PICO_USB_CDC_RX_BUFFER_SIZE=256
    )
else()
    target_compile_definitions(ncm_iperf PRIVATE PICO_USB_MAX_CLASS_INSTANCES=1)
endif()

# One test in each direction at once
target_compile_definitions(ncm_iperf PRIVATE PICO_IPV4_TCP_CONNECTIONS=2)

# Main stack: 4 KB, all of SCRATCH_Y, which nothing else uses here. The
# deepest printf path and the USB and IP stack interrupts nesting on top of
# it need more than the default 2 KB (-fstack-usage, worst case).
target_compile_definitions(ncm_iperf PRIVATE PICO_STACK_SIZE=0x1000)

# Run from RAM instead of XIP flash
#   cmake -DIPERF_COPY_TO_RAM=1 ...
set(IPERF_COPY_TO_RAM 0 CACHE STRING "Run from RAM rather than XIP from flash")

if (IPERF_COPY_TO_RAM)
    pico_set_binary_type(ncm_iperf copy_to_ram)
    message(STATUS "ncm_iperf: binary type copy_to_ram (code runs from RAM)")
endif()

# System clock: the SDK's own -DPICO_USE_FASTEST_SUPPORTED_CLOCK=1 (200 MHz
# on the RP2040, certified since SDK 2.1.1; no change on the RP2350). It
# must be that variable, which reaches runtime_init_clocks.c; a define here
# would not.

# Core for the USB interrupt (0 or 1). The IP stack's async context stays
# on core 0, the core that runs main(), either way.
set(USB_IRQ_CORE 0 CACHE STRING "Core that services the USB interrupt (0 or 1)")

if (USB_IRQ_CORE EQUAL 1)
    target_link_libraries(ncm_iperf pico_usb_multicore)
endif()

target_compile_definitions(ncm_iperf PRIVATE USB_IRQ_CORE=${USB_IRQ_CORE})

# ----------------------------------------------------------------------------
# The settings that decide the rate
# ----------------------------------------------------------------------------
#
#   IPERF_TCP_RECEIVE_WINDOW   bytes the host may have in flight to the device
#   IPERF_TCP_SEND_BUFFER      bytes the device may have in flight; RAM per connection
#   IPERF_NCM_TX_QUEUE_SIZE    frames waiting for the bus, power of two; 2048 holds one
#   IPERF_NCM_NTB_IN_SIZE      NTB size, device to host
#   IPERF_NCM_NTB_OUT_SIZE     NTB size, host to device
#
# An empty value leaves the library default. The send buffer defaults to
# four segments, where the stack's development measurements found the rate
# from device to host levels off. The NTB defaults below hold several frames
# per IN block; hosts put two in a 4096-byte OUT block (docs/NCM_SPEC.md).
#
#   cmake -DIPERF_TCP_SEND_BUFFER=11680 ...
set(IPERF_TCP_RECEIVE_WINDOW "" CACHE STRING "PICO_IPV4_TCP_RECEIVE_WINDOW for this build")
set(IPERF_TCP_SEND_BUFFER "5840" CACHE STRING "PICO_IPV4_TCP_SEND_BUFFER for this build")
set(IPERF_NCM_TX_QUEUE_SIZE "8192" CACHE STRING "PICO_USB_NCM_TX_QUEUE_SIZE for this build")
set(IPERF_NCM_NTB_IN_SIZE "8192" CACHE STRING "PICO_USB_NCM_NTB_IN_SIZE for this build")
set(IPERF_NCM_NTB_OUT_SIZE "4096" CACHE STRING "PICO_USB_NCM_NTB_OUT_SIZE for this build")

function(iperf_setting option definition)
    if (NOT "${${option}}" STREQUAL "")
        target_compile_definitions(ncm_iperf PRIVATE ${definition}=${${option}})
        message(STATUS "ncm_iperf: ${definition}=${${option}}")
    endif()
endfunction()

iperf_setting(IPERF_TCP_RECEIVE_WINDOW PICO_IPV4_TCP_RECEIVE_WINDOW)
iperf_setting(IPERF_TCP_SEND_BUFFER PICO_IPV4_TCP_SEND_BUFFER)
iperf_setting(IPERF_NCM_TX_QUEUE_SIZE PICO_USB_NCM_TX_QUEUE_SIZE)
iperf_setting(IPERF_NCM_NTB_IN_SIZE PICO_USB_NCM_NTB_IN_SIZE)
iperf_setting(IPERF_NCM_NTB_OUT_SIZE PICO_USB_NCM_NTB_OUT_SIZE)

# RP2040-E15 workaround, on by default on the RP2040
#   cmake -DPICO_USB_RP2040_E15_FIX=0 ...
if (DEFINED PICO_USB_RP2040_E15_FIX)
    target_compile_definitions(ncm_iperf PRIVATE PICO_USB_RP2040_E15_FIX=${PICO_USB_RP2040_E15_FIX})
    message(STATUS "ncm_iperf: RP2040-E15 workaround ${PICO_USB_RP2040_E15_FIX}")
endif()

# Listening port, 5001 by default (iPerf 2's), and the length of a test
# started from the console
#   cmake -DIPERF_PORT=5002 -DIPERF_CLIENT_SECONDS=30 ...
foreach(IPERF_OPTION IPERF_PORT IPERF_CLIENT_SECONDS)
    if (DEFINED ${IPERF_OPTION})
        target_compile_definitions(ncm_iperf PRIVATE ${IPERF_OPTION}=${${IPERF_OPTION}})
        message(STATUS "ncm_iperf: ${IPERF_OPTION}=${${IPERF_OPTION}}")
    endif()
endforeach()

# A dotted quad, split into NAME_A .. NAME_D definitions. Split here, not
# parsed in C, so a typo is a configure error.
function(iperf_address name value)
    string(REPLACE "." ";" parts "${value}")
    list(LENGTH parts count)

    if (NOT count EQUAL 4)
        message(FATAL_ERROR "${name} must be four dotted decimal octets, not '${value}'")
    endif()

    set(index 0)

    foreach(letter IN ITEMS A B C D)
        list(GET parts ${index} octet)

        if (NOT octet MATCHES "^[0-9]+$" OR octet GREATER 255)
            message(FATAL_ERROR "${name} octet '${octet}' in '${value}' is not 0-255")
        endif()

        target_compile_definitions(ncm_iperf PRIVATE ${name}_${letter}=${octet})
        math(EXPR index "${index} + 1")
    endforeach()
endfunction()

# A fixed address in a /24 instead of DHCP. DEVICE_GATEWAY, the host's
# address on the link, is where a test started from the console goes.
#
#   cmake -DDEVICE_IP=192.168.7.2 -DDEVICE_GATEWAY=192.168.7.1 ...
set(DEVICE_IP "" CACHE STRING "Fixed IPv4 address; empty for DHCP")
set(DEVICE_GATEWAY "" CACHE STRING "With DEVICE_IP: gateway, the target of a console test")

if (NOT DEVICE_IP STREQUAL "")
    iperf_address(DEVICE_IP "${DEVICE_IP}")
    message(STATUS "ncm_iperf: fixed address ${DEVICE_IP}")

    if (NOT DEVICE_GATEWAY STREQUAL "")
        iperf_address(DEVICE_GATEWAY "${DEVICE_GATEWAY}")
        message(STATUS "ncm_iperf: gateway ${DEVICE_GATEWAY}")
    endif()
endif()

# On-chip temperature; always passed, since main.c needs it before its
# includes
set(IPERF_TEMPERATURE 1 CACHE STRING "Show the on-chip temperature sensor reading")

target_compile_definitions(ncm_iperf PRIVATE IPERF_TEMPERATURE=${IPERF_TEMPERATURE})

target_include_directories(ncm_iperf PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# bcdDevice. Bump it to get past a failure Windows has cached for these IDs
# (docs/HOST_WINDOWS.md, "Recovering the machine"). main.c carries the same
# default; keep them equal.
set(DEVICE_VERSION "0x0100" CACHE STRING "USB bcdDevice; bump to get past a cached Windows failure")

target_compile_definitions(ncm_iperf PRIVATE DEVICE_VERSION=${DEVICE_VERSION})

message(STATUS "ncm_iperf: device version ${DEVICE_VERSION}")

# For boards whose header omits it, such as the Pimoroni Tiny 2350:
#   cmake -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(ncm_iperf PRIVATE
        PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# An RGB LED shows the stage reached as a colour. The pins come from the
# board header for the Pimoroni Tiny 2040 and Tiny 2350; name them here for
# any other RGB board:
#
#   cmake -DLED_RGB_R_PIN=18 -DLED_RGB_G_PIN=19 -DLED_RGB_B_PIN=20 ...
#
# LED_RGB_ACTIVE_LOW defaults to 1, which is how both Tiny boards are wired.
foreach(LED_RGB_OPTION LED_RGB_R_PIN LED_RGB_G_PIN LED_RGB_B_PIN LED_RGB_ACTIVE_LOW)
    if (DEFINED ${LED_RGB_OPTION})
        target_compile_definitions(ncm_iperf PRIVATE ${LED_RGB_OPTION}=${${LED_RGB_OPTION}})
    endif()
endforeach()

# Put the git commit in the banner. build_version.h is regenerated at every
# build (not just at configure), so the banner always matches the code.
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(ncm_iperf_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(ncm_iperf ncm_iperf_version)
target_include_directories(ncm_iperf PRIVATE ${BUILD_VERSION_DIR})

# Show flash and RAM use at the end of the link
target_link_options(ncm_iperf PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ncm_iperf)

# A copy of the .uf2 carrying a version suffix, so a sweep's builds are told
# apart in a downloads folder. The unsuffixed ncm_iperf.uf2 is still written.
set(UF2_VERSION "V01" CACHE STRING "Suffix added to a copy of the .uf2")

# ... and told to the firmware, so the banner names the file on the board
target_compile_definitions(ncm_iperf PRIVATE BUILD_UF2_VERSION="${UF2_VERSION}")

add_custom_command(TARGET ncm_iperf POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE_DIR:ncm_iperf>/ncm_iperf.uf2
            $<TARGET_FILE_DIR:ncm_iperf>/ncm_iperf_${UF2_VERSION}.uf2
    COMMENT "Copying ncm_iperf.uf2 to ncm_iperf_${UF2_VERSION}.uf2"
)
