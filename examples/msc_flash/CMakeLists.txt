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

project(msc_flash C CXX ASM)

pico_sdk_init()

add_executable(msc_flash main.c)

pico_set_program_name(msc_flash "msc_flash")
pico_set_program_version(msc_flash "0.1")

# The console is the CDC port, through lib_pico_usb's stdio binding
pico_enable_stdio_uart(msc_flash 0)
pico_enable_stdio_usb(msc_flash 0)

add_subdirectory(../../lib_pico_usb lib_pico_usb)

target_link_libraries(msc_flash
    pico_stdlib
    pico_unique_id
    pico_usb_cdc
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

# Start write-protected; the console's w key changes it at run time
option(MSC_FLASH_READ_ONLY "Start with the disk write-protected" OFF)

if (MSC_FLASH_READ_ONLY)
    set(MSC_FLASH_READ_ONLY_VALUE 1)
else()
    set(MSC_FLASH_READ_ONLY_VALUE 0)
endif()

# Two class instances: CDC and MSC
target_compile_definitions(msc_flash PRIVATE
    DEVICE_VERSION=${DEVICE_VERSION}
    PICO_USB_MAX_CLASS_INSTANCES=2
    PICO_USB_MSC_FLASH_SIZE=${MSC_FLASH_SIZE}u
    PICO_USB_MSC_FLASH_READ_ONLY=${MSC_FLASH_READ_ONLY_VALUE}
)

# Main stack: 4 KB, all of SCRATCH_Y, which nothing else uses here. The
# deepest printf path, with the USB interrupt and the flash worker nesting
# on top of it, leaves too little margin in the default 2 KB
# (-fstack-usage, worst case).
target_compile_definitions(msc_flash PRIVATE PICO_STACK_SIZE=0x1000)

# For boards whose header omits it, such as the Pimoroni Tiny 2350:
#   cmake -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(msc_flash PRIVATE PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# ----------------------------------------------------------------------------
# Version
# ----------------------------------------------------------------------------

# Git commit for the banner, regenerated at every build
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(msc_flash_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(msc_flash msc_flash_version)
target_include_directories(msc_flash PRIVATE ${BUILD_VERSION_DIR})

# Show flash and RAM use at the end of the link
target_link_options(msc_flash PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(msc_flash)

# A copy of the .uf2 with a version suffix, also shown on the banner
set(UF2_VERSION "V01" CACHE STRING "Suffix added to a copy of the .uf2")
target_compile_definitions(msc_flash PRIVATE UF2_VERSION="${UF2_VERSION}")

add_custom_command(TARGET msc_flash POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE_DIR:msc_flash>/msc_flash.uf2
            $<TARGET_FILE_DIR:msc_flash>/msc_flash_${UF2_VERSION}.uf2
    COMMENT "Copying msc_flash.uf2 to msc_flash_${UF2_VERSION}.uf2"
)
