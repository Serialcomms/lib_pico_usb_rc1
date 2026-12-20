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
#
# Either chip works. The difference that shows here is the always-on timer:
# the RP2350's POWMAN timer counts milliseconds, where the RP2040's RTC
# counts whole seconds.
set(PICO_BOARD pico CACHE STRING "Board type")

# lib_pico_usb replaces TinyUSB: leave it out of the SDK entirely, so a
# stray pico_enable_stdio_usb(... 1) cannot link a second USB stack.
set(SKIP_TINYUSB 1)

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(ncm_ntp C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

add_executable(ncm_ntp
    main.c
)

pico_set_program_name(ncm_ntp "ncm_ntp")
pico_set_program_version(ncm_ntp "0.1")

# Both must be off: UART stdio would compete for printf, and USB stdio pulls in TinyUSB
pico_enable_stdio_uart(ncm_ntp 0)
pico_enable_stdio_usb(ncm_ntp 0)

# The USB stack
add_subdirectory(../../lib_pico_usb lib_pico_usb)

# pico_ipv4_usb_ncm is lib_pico_ipv4 on the NCM function (it brings
# pico_usb_ncm with it), with its DHCP client, DNS resolver and SNTP client
# on top; pico_usb_cdc is the console beside them. pico_aon_timer is the
# SDK's wrapper over the RTC and the POWMAN timer.
target_link_libraries(ncm_ntp
    hardware_adc
    pico_stdlib
    pico_ipv4_usb_ncm
    pico_ipv4_dhcp
    pico_ipv4_dns
    pico_ipv4_sntp
    pico_usb_cdc
    pico_aon_timer
)

# Which core services the USB interrupt: 0 (default) or 1, e.g.
#   cmake -DUSB_IRQ_CORE=1 ...
#
# Note that this moves the *interrupt*, not the IP stack: lib_pico_ipv4's
# async context runs on the core that started it, core 0, here.
set(USB_IRQ_CORE 0 CACHE STRING "Core that services the USB interrupt (0 or 1)")

if (USB_IRQ_CORE EQUAL 1)
    target_link_libraries(ncm_ntp pico_usb_multicore)
endif()

target_compile_definitions(ncm_ntp PRIVATE USB_IRQ_CORE=${USB_IRQ_CORE})

# Main stack: 4 KB, all of SCRATCH_Y, which nothing else uses here. The
# deepest printf path and the USB and IP stack interrupts nesting on top of
# it need more than the default 2 KB (-fstack-usage, worst case).
target_compile_definitions(ncm_ntp PRIVATE PICO_STACK_SIZE=0x1000)

# PICO_USB_MAX_CLASS_INSTANCES must cover the CDC console and the NCM
# function. The NTB sizes are the lever on throughput; 2048 each way is the
# minimum the NCM specification allows and is ample for a few datagrams an
# hour.
target_compile_definitions(ncm_ntp PRIVATE
    PICO_USB_MAX_CLASS_INSTANCES=2
    PICO_USB_NCM_NTB_IN_SIZE=2048
    PICO_USB_NCM_NTB_OUT_SIZE=2048
    PICO_USB_CDC_TX_BUFFER_SIZE=2048
    PICO_USB_CDC_RX_BUFFER_SIZE=256
)

target_include_directories(ncm_ntp PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# The NTP server, by name, resolved through the DNS server from the lease.
#
#   cmake -DNTP_SERVER=time.cloudflare.com ...
#
# pool.ntp.org by default. If this board is on a corporate network, use
# whatever that network's own NTP server is: outbound UDP 123 to the
# internet is often blocked, and the pool's usage policy asks that vendors
# not point large numbers of devices at it.
set(NTP_SERVER "pool.ntp.org" CACHE STRING "NTP server name")

target_compile_definitions(ncm_ntp PRIVATE NTP_SERVER_NAME="${NTP_SERVER}")

message(STATUS "ncm_ntp: NTP server ${NTP_SERVER}")

# bcdDevice. Bump it to get past a failure Windows has cached for these IDs
# (docs/HOST_WINDOWS.md, "Recovering the machine").
set(DEVICE_VERSION "0x0100" CACHE STRING "USB bcdDevice; bump to get past a cached Windows failure")

target_compile_definitions(ncm_ntp PRIVATE DEVICE_VERSION=${DEVICE_VERSION})

message(STATUS "ncm_ntp: device version ${DEVICE_VERSION}")

# For boards whose header omits it, such as the Pimoroni Tiny 2350:
#   cmake -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 ...
if (DEFINED PICO_DEFAULT_LED_PIN_INVERTED)
    target_compile_definitions(ncm_ntp PRIVATE
        PICO_DEFAULT_LED_PIN_INVERTED=${PICO_DEFAULT_LED_PIN_INVERTED})
endif()

# Options the source documents and this file has to pass through, or they
# do nothing at all: a -D on the cmake line sets a CMake variable, which
# reaches the compiler only if something forwards it. These were documented
# in main.c for several versions while silently having no effect.
#
#   cmake -DCLOCK_TICK_SOURCE_LPOSC=1 ...     count LPOSC, not the crystal
#   cmake -DQUIET_WARN_MS=900000 ...          warn after 15 minutes of silence
#   cmake -DTRIM_FROM_FREQUENCY_COUNTER=1 ... trim from the counter reading
foreach(FORWARDED_OPTION CLOCK_TICK_SOURCE_LPOSC QUIET_WARN_MS TRIM_FROM_FREQUENCY_COUNTER)
    if (DEFINED ${FORWARDED_OPTION})
        target_compile_definitions(ncm_ntp PRIVATE ${FORWARDED_OPTION}=${${FORWARDED_OPTION}})
        message(STATUS "ncm_ntp: ${FORWARDED_OPTION}=${${FORWARDED_OPTION}}")
    endif()
endforeach()

# An RGB LED shows the stage reached as a colour. The pins come from the
# board header for the Pimoroni Tiny 2040 and Tiny 2350; name them here for
# any other RGB board:
#
#   cmake -DLED_RGB_R_PIN=18 -DLED_RGB_G_PIN=19 -DLED_RGB_B_PIN=20 ...
#
# LED_RGB_ACTIVE_LOW defaults to 1, which is how both Tiny boards are wired.
foreach(LED_RGB_OPTION LED_RGB_R_PIN LED_RGB_G_PIN LED_RGB_B_PIN LED_RGB_ACTIVE_LOW)
    if (DEFINED ${LED_RGB_OPTION})
        target_compile_definitions(ncm_ntp PRIVATE ${LED_RGB_OPTION}=${${LED_RGB_OPTION}})
    endif()
endforeach()

# Put the git commit in the banner. build_version.h is regenerated at every
# build (not just at configure), so the banner always matches the code.
set(BUILD_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(BUILD_VERSION_HEADER ${BUILD_VERSION_DIR}/build_version.h)

add_custom_target(ncm_ntp_version
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BUILD_VERSION_DIR}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}
            -DOUTPUT_FILE=${BUILD_VERSION_HEADER} -P ${CMAKE_CURRENT_LIST_DIR}/git_version.cmake
    BYPRODUCTS ${BUILD_VERSION_HEADER}
    COMMENT "Recording git commit in build_version.h"
)
add_dependencies(ncm_ntp ncm_ntp_version)
target_include_directories(ncm_ntp PRIVATE ${BUILD_VERSION_DIR})

# Show flash and RAM use at the end of the link
target_link_options(ncm_ntp PRIVATE "-Wl,--print-memory-usage")

pico_add_extra_outputs(ncm_ntp)

# A copy of the .uf2 carrying a version suffix, so that the newest one is
# identifiable at a glance among downloads. Bump this when making a build
# worth telling apart from the last; the unsuffixed ncm_ntp.uf2 is still
# written, so the VS Code extension's run and debug tasks are unaffected.
set(UF2_VERSION "V22" CACHE STRING "Suffix added to a copy of the .uf2")

# ... and told to the firmware, so the banner names the file on the board.
# A git hash alone does not: several .uf2 files can share a commit.
target_compile_definitions(ncm_ntp PRIVATE BUILD_UF2_VERSION="${UF2_VERSION}")

add_custom_command(TARGET ncm_ntp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE_DIR:ncm_ntp>/ncm_ntp.uf2
            $<TARGET_FILE_DIR:ncm_ntp>/ncm_ntp_${UF2_VERSION}.uf2
    COMMENT "Copying ncm_ntp.uf2 to ncm_ntp_${UF2_VERSION}.uf2"
)
