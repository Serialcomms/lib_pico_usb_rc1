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

project(msc_disk C CXX ASM)

pico_sdk_init()

add_executable(msc_disk main.c)

pico_set_program_name(msc_disk "msc_disk")
pico_set_program_version(msc_disk "0.1")

# No console: nothing for stdio to use
pico_enable_stdio_uart(msc_disk 0)
pico_enable_stdio_usb(msc_disk 0)

add_subdirectory(../../lib_pico_usb lib_pico_usb)

target_link_libraries(msc_disk
    pico_stdlib
    pico_unique_id
    pico_usb_msc_flash
)

# ----------------------------------------------------------------------------
# USB and the disk
# ----------------------------------------------------------------------------

# bcdDevice. Bump it to get past a failure Windows has cached for these IDs
# (docs/HOST_WINDOWS.md, "Recovering the machine").
set(DEVICE_VERSION "0x0100" CACHE STRING "USB bcdDevice; bump to get past a cached Windows failure")

# Disk size in bytes, a multiple of 4096 (usb_msc_flash.h). Changing it
# moves the disk: the old one is lost.
set(MSC_FLASH_SIZE "524288" CACHE STRING "Flash disk size in bytes")

option(MSC_FLASH_READ_ONLY "Write-protect the disk" OFF)

if (MSC_FLASH_READ_ONLY)
    set(MSC_FLASH_READ_ONLY_VALUE 1)
else()
    set(MSC_FLASH_READ_ONLY_VALUE 0)
endif()

# One class instance: MSC
target_compile_definitions(msc_disk PRIVATE
    DEVICE_VERSION=${DEVICE_VERSION}
    PICO_USB_MAX_CLASS_INSTANCES=1
    PICO_USB_MSC_FLASH_SIZE=${MSC_FLASH_SIZE}u
    PICO_USB_MSC_FLASH_READ_ONLY=${MSC_FLASH_READ_ONLY_VALUE}
)

# For boards whose header omits it, such as the Pimoroni Tiny 2350:
#   cmake -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(msc_disk PRIVATE PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# Show flash and RAM use at the end of the link
target_link_options(msc_disk PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(msc_disk)
