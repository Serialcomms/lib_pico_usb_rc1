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

project(cdc_serial C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

add_executable(cdc_serial
    main.c
)

pico_set_program_name(cdc_serial "cdc_serial")
pico_set_program_version(cdc_serial "0.1")

# Both must be off: UART stdio would compete for printf, and USB stdio pulls in TinyUSB
pico_enable_stdio_uart(cdc_serial 0)
pico_enable_stdio_usb(cdc_serial 0)

# The USB stack
add_subdirectory(../../lib_pico_usb lib_pico_usb)

target_link_libraries(cdc_serial
    pico_stdlib
    pico_usb_cdc
)

# Which core services the USB interrupt: 0 (default) or 1, e.g.
#   cmake -DUSB_IRQ_CORE=1 ...
# Core 1 uses usb_device_init_on_core1(), which needs pico_usb_multicore.
set(USB_IRQ_CORE 0 CACHE STRING "Core that services the USB interrupt (0 or 1)")

if (USB_IRQ_CORE EQUAL 1)
    target_link_libraries(cdc_serial pico_usb_multicore)
endif()

target_compile_definitions(cdc_serial PRIVATE USB_IRQ_CORE=${USB_IRQ_CORE})

# Milliseconds between setting up USB and connecting to the bus, standing in
# for slow application setup (a flash file system mounting, say). 0, the
# default, connects at once.
#
#   cmake -DUSB_CONNECT_DELAY_MS=2000 ...
set(USB_CONNECT_DELAY_MS 0 CACHE STRING "Delay before the device connects to the bus, in ms")
target_compile_definitions(cdc_serial PRIVATE USB_CONNECT_DELAY_MS=${USB_CONNECT_DELAY_MS})

# Reboot to BOOTSEL when the port is opened at 1200 baud and closed, so that
# "picotool load -f" needs no button:
#
#   cmake -DCDC_BOOTSEL_ON_1200_BAUD=1 ...
set(CDC_BOOTSEL_ON_1200_BAUD 0 CACHE STRING "Reboot to BOOTSEL on a 1200 baud close (0 or 1)")

target_compile_definitions(cdc_serial PRIVATE
    PICO_USB_CDC_RESET_TO_BOOTSEL_ON_1200_BAUD=${CDC_BOOTSEL_ON_1200_BAUD})

# Library configuration, if the defaults need changing
target_compile_definitions(cdc_serial PRIVATE
    PICO_USB_CDC_TX_BUFFER_SIZE=2048
    PICO_USB_CDC_RX_BUFFER_SIZE=1024
)

target_include_directories(cdc_serial PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# Put the git commit in the banner. build_version.h is regenerated at every
# build (not just at configure), so the banner always matches the code.
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(cdc_serial_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(cdc_serial cdc_serial_version)
target_include_directories(cdc_serial PRIVATE ${BUILD_VERSION_DIR})

# Show flash and RAM use at the end of the link
target_link_options(cdc_serial PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(cdc_serial)
