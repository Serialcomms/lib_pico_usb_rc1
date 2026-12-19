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

project(hid_joystick C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

add_executable(hid_joystick
    main.c
)

pico_set_program_name(hid_joystick "hid_joystick")
pico_set_program_version(hid_joystick "0.1")

# Both must be off: UART stdio would compete for printf, and USB stdio pulls in TinyUSB
pico_enable_stdio_uart(hid_joystick 0)
pico_enable_stdio_usb(hid_joystick 0)

# The USB stack
add_subdirectory(../../lib_pico_usb lib_pico_usb)

target_link_libraries(hid_joystick
    pico_stdlib
    pico_usb_hid
)

# Library configuration, if the defaults need changing
target_compile_definitions(hid_joystick PRIVATE
    PICO_USB_MAX_CLASS_INSTANCES=2
)

target_include_directories(hid_joystick PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# Show flash and RAM use at the end of the link
target_link_options(hid_joystick PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(hid_joystick)
