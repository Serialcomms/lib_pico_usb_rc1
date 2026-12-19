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

project(ncm_raw C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

add_executable(ncm_raw
    main.c
)

pico_set_program_name(ncm_raw "ncm_raw")
pico_set_program_version(ncm_raw "0.1")

# Both must be off: UART stdio would compete for printf, and USB stdio pulls in TinyUSB
pico_enable_stdio_uart(ncm_raw 0)
pico_enable_stdio_usb(ncm_raw 0)

# The USB stack
add_subdirectory(../../lib_pico_usb lib_pico_usb)

# pico_usb_ncm for the network interface, pico_usb_cdc for the console that
# comes up beside it
target_link_libraries(ncm_raw
    pico_stdlib
    pico_usb_ncm
    pico_usb_cdc
)

# Which core services the USB interrupt: 0 (default) or 1, e.g.
#   cmake -DUSB_IRQ_CORE=1 ...
# Core 1 uses usb_device_init_on_core1(), which needs pico_usb_multicore.
set(USB_IRQ_CORE 0 CACHE STRING "Core that services the USB interrupt (0 or 1)")

if (USB_IRQ_CORE EQUAL 1)
    target_link_libraries(ncm_raw pico_usb_multicore)
endif()

target_compile_definitions(ncm_raw PRIVATE USB_IRQ_CORE=${USB_IRQ_CORE})

# Library configuration, if the defaults need changing.
#
# The NTB sizes are the main lever on network throughput: they set how many
# Ethernet frames fit in one USB transfer. 2048 each way is the minimum the
# NCM specification allows and is what the library defaults to, which is
# plenty for ping and an interactive session. Raise both to 4096 (another
# 4 KB of RAM) if a bulk transfer is slower than wanted.
#
# PICO_USB_MAX_CLASS_INSTANCES must cover the CDC console and the NCM
# function; the default of 4 already does, and it is set here only to show
# where it lives.
target_compile_definitions(ncm_raw PRIVATE
    PICO_USB_MAX_CLASS_INSTANCES=2
    PICO_USB_NCM_NTB_IN_SIZE=2048
    PICO_USB_NCM_NTB_OUT_SIZE=2048
    PICO_USB_CDC_TX_BUFFER_SIZE=2048
    PICO_USB_CDC_RX_BUFFER_SIZE=256
)

target_include_directories(ncm_raw PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# The IPv4 address the device answers for:
#
#   cmake -DDEVICE_IP=10.0.0.1 ...
#
# Split here rather than parsed in C, so a typo is a configure error with a
# useful message instead of a board that silently answers the wrong address.
# Choose a /24 nothing else on the host's network uses: 192.168.1.x and
# 192.168.0.x are the common home networks, so the default avoids both.
set(DEVICE_IP "192.168.7.1" CACHE STRING "IPv4 address the device answers for")

string(REPLACE "." ";" DEVICE_IP_PARTS "${DEVICE_IP}")
list(LENGTH DEVICE_IP_PARTS DEVICE_IP_PART_COUNT)

if (NOT DEVICE_IP_PART_COUNT EQUAL 4)
    message(FATAL_ERROR "DEVICE_IP must be four dotted decimal octets, not '${DEVICE_IP}'")
endif()

set(DEVICE_IP_NAMES A B C D)
set(DEVICE_IP_INDEX 0)

foreach(DEVICE_IP_NAME IN LISTS DEVICE_IP_NAMES)
    list(GET DEVICE_IP_PARTS ${DEVICE_IP_INDEX} DEVICE_IP_OCTET)

    if (NOT DEVICE_IP_OCTET MATCHES "^[0-9]+$" OR DEVICE_IP_OCTET GREATER 255)
        message(FATAL_ERROR "DEVICE_IP octet '${DEVICE_IP_OCTET}' in '${DEVICE_IP}' is not 0-255")
    endif()

    target_compile_definitions(ncm_raw PRIVATE DEVICE_IP_${DEVICE_IP_NAME}=${DEVICE_IP_OCTET})
    math(EXPR DEVICE_IP_INDEX "${DEVICE_IP_INDEX} + 1")
endforeach()

message(STATUS "ncm_raw: device answers for ${DEVICE_IP}")

# For boards whose header omits it, such as the Pimoroni Tiny 2350:
#   cmake -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(ncm_raw PRIVATE
        PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# An RGB LED steps to the next colour on each ping answered, instead of a
# single LED's toggle. The pins come from the board header for the Pimoroni
# Tiny 2040 and Tiny 2350; name them here for any other RGB board:
#
#   cmake -DLED_RGB_R_PIN=18 -DLED_RGB_G_PIN=19 -DLED_RGB_B_PIN=20 ...
#
# LED_RGB_ACTIVE_LOW defaults to 1, which is how both Tiny boards are wired.
foreach(LED_RGB_OPTION LED_RGB_R_PIN LED_RGB_G_PIN LED_RGB_B_PIN LED_RGB_ACTIVE_LOW)
    if (DEFINED ${LED_RGB_OPTION})
        target_compile_definitions(ncm_raw PRIVATE ${LED_RGB_OPTION}=${${LED_RGB_OPTION}})
    endif()
endforeach()

# Put the git commit in the banner. build_version.h is regenerated at every
# build (not just at configure), so the banner always matches the code.
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(ncm_raw_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(ncm_raw ncm_raw_version)
target_include_directories(ncm_raw PRIVATE ${BUILD_VERSION_DIR})

# Show flash and RAM use at the end of the link
target_link_options(ncm_raw PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ncm_raw)

# A copy of the .uf2 carrying a version suffix, so that the newest one is
# identifiable at a glance among downloads. Bump this when making a build
# worth telling apart from the last; the unsuffixed ncm_raw.uf2 is still
# written, so the VS Code extension's run and debug tasks are unaffected.
set(UF2_VERSION "V03" CACHE STRING "Suffix added to a copy of the .uf2")

add_custom_command(TARGET ncm_raw POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE_DIR:ncm_raw>/ncm_raw.uf2
            $<TARGET_FILE_DIR:ncm_raw>/ncm_raw_${UF2_VERSION}.uf2
    COMMENT "Copying ncm_raw.uf2 to ncm_raw_${UF2_VERSION}.uf2"
)
