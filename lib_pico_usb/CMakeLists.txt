# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# lib_pico_usb - native USB device stack for the RP2040 / RP2350
#
# Add to a Pico SDK project with
#
#   add_subdirectory(path/to/lib_pico_usb)
#   target_link_libraries(my_app pico_usb_cdc pico_usb_hid)   # whichever classes are used
#   target_link_libraries(my_app pico_usb_msc_flash)          # a USB disk in onboard flash
#   target_link_libraries(my_app pico_usb_ncm)                # Ethernet frames, no TCP/IP
#   target_link_libraries(my_app pico_ipv4_usb_ncm)           # ... with lib_pico_ipv4 on top
#   target_link_libraries(my_app pico_usb_ncm_telnet)         # ... and a console over TCP
#   target_link_libraries(my_app pico_usb_ncm_ssh)            # ... or an SSH client
#   target_link_libraries(my_app pico_usb_ncm_sshd)           # ... or an SSH console server
#   target_link_libraries(my_app pico_usb_multicore)          # only for usb_device_init_on_core1()
#
# and make sure TinyUSB is not pulled in:
#
#   pico_enable_stdio_usb(my_app 0)
#
# Optionally, put set(SKIP_TINYUSB 1) before include(pico_sdk_import.cmake)
# so that the SDK does not configure TinyUSB at all (see the examples).
#
# Configuration macros (see include/usb_config.h, and lib_pico_ipv4's
# include/ipv4_config.h) are set with target_compile_definitions()
# on the application target.
#
# The IPv4 stack is lib_pico_ipv4, in ../lib_pico_ipv4 beside this folder.
# This file adds it after pico_usb_ncm is defined, so that its NCM binding
# (pico_ipv4_usb_ncm) is built against this copy of the driver. To use a
# copy elsewhere, set PICO_USB_IPV4_PATH to that lib_pico_ipv4 folder (the
# one holding its CMakeLists.txt) before add_subdirectory().

cmake_minimum_required(VERSION 3.13)

if (NOT DEFINED PICO_SDK_VERSION_STRING)
    message(FATAL_ERROR "lib_pico_usb: include pico_sdk_import.cmake before adding this directory")
elseif (PICO_SDK_VERSION_STRING VERSION_LESS "2.3.1")
    message(FATAL_ERROR
        "lib_pico_usb needs Pico SDK 2.3.1 or later; this is ${PICO_SDK_VERSION_STRING} (${PICO_SDK_PATH})")
endif()

if (NOT TARGET pico_usb_core)

    # ---- core: controller, endpoints, control transfers, descriptors ----
    add_library(pico_usb_core INTERFACE)

    target_sources(pico_usb_core INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_hw.c
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_endpoint.c
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_control.c
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_requests.c
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_descriptors.c
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_ms_os.c
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_device.c
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_ring_buffer.c
        ${CMAKE_CURRENT_LIST_DIR}/core/usb_reboot.c
    )

    target_include_directories(pico_usb_core INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/include
    )

    target_link_libraries(pico_usb_core INTERFACE
        pico_platform
        pico_unique_id
        hardware_structs
        hardware_irq
        hardware_resets
        hardware_clocks
        hardware_sync
        hardware_timer
        hardware_watchdog
        pico_bootrom
    )

    # Flash writes (the flash disk, the SSH host key) go through
    # flash_safe_execute(), which with pico_multicore linked locks out
    # core 1. Before core 1 is launched there is nothing to lock out; this
    # (the SDK's default) lets the write go ahead then rather than refuse.
    target_compile_definitions(pico_usb_core INTERFACE
        PICO_MULTICORE_LOCKOUT_BEFORE_CORE1_STARTED=1
    )

    # RP2040-E5 enumeration fix for B0 / B1 silicon, supplied by the SDK
    if (PICO_RP2040)
        target_link_libraries(pico_usb_core INTERFACE pico_fix_rp2040_usb_device_enumeration)
    endif()

    # ---- CDC/ACM serial port, with an optional stdio binding ----
    add_library(pico_usb_cdc INTERFACE)

    target_sources(pico_usb_cdc INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/cdc/usb_cdc.c
        ${CMAKE_CURRENT_LIST_DIR}/cdc/usb_cdc_stdio.c
    )

    target_link_libraries(pico_usb_cdc INTERFACE
        pico_usb_core
        pico_stdio
        pico_time
    )

    # ---- optional: run the USB interrupt on core 1 (usb_multicore.h) ----
    add_library(pico_usb_multicore INTERFACE)

    target_sources(pico_usb_multicore INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/multicore/usb_multicore.c
    )

    target_link_libraries(pico_usb_multicore INTERFACE
        pico_usb_core
        pico_multicore
    )

    # ---- HID ----
    add_library(pico_usb_hid INTERFACE)

    target_sources(pico_usb_hid INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/hid/usb_hid.c
    )

    target_link_libraries(pico_usb_hid INTERFACE
        pico_usb_core
    )

    # ---- Mass storage: Bulk-Only Transport, SCSI, any medium ----
    add_library(pico_usb_msc INTERFACE)

    target_sources(pico_usb_msc INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/msc/usb_msc.c
        ${CMAKE_CURRENT_LIST_DIR}/msc/usb_msc_context.c
    )

    # The medium's work runs in an async context: by default one the
    # driver creates, threadsafe-background, needing a free user IRQ
    target_link_libraries(pico_usb_msc INTERFACE
        pico_usb_core
        pico_async_context_threadsafe_background
    )

    # ---- ... with a disk in the board's own flash (usb_msc_flash.h) ----
    #
    # Separate from pico_usb_msc because its sector cache is 4 KB of RAM,
    # which an application with a medium of its own (an SD card, say) has
    # no use for.
    add_library(pico_usb_msc_flash INTERFACE)

    target_sources(pico_usb_msc_flash INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/msc/usb_msc_flash.c
        ${CMAKE_CURRENT_LIST_DIR}/msc/usb_msc_flash_port.c
    )

    target_link_libraries(pico_usb_msc_flash INTERFACE
        pico_usb_msc
        hardware_flash
        pico_flash
        pico_unique_id
    )

    # ---- CDC/NCM USB Ethernet ----
    #
    # A separate target because the NTB buffers are a few kilobytes of fixed
    # main RAM (see PICO_USB_NCM_NTB_IN_SIZE and friends in usb_config.h),
    # which a CDC-only or HID-only application should not pay for.
    add_library(pico_usb_ncm INTERFACE)

    target_sources(pico_usb_ncm INTERFACE
        ${CMAKE_CURRENT_LIST_DIR}/ncm/usb_ncm.c
    )

    target_link_libraries(pico_usb_ncm INTERFACE
        pico_usb_core
    )

    # ---- IPv4 on CDC/NCM: lib_pico_ipv4 ----
    #
    # pico_ipv4, pico_ipv4_usb_ncm, pico_ipv4_tcp, pico_ipv4_dhcp and the rest
    # come from lib_pico_ipv4. An application that wants whole Ethernet
    # frames and nothing else - examples/ncm_raw - links pico_usb_ncm and none
    # of it.
    if (NOT DEFINED PICO_USB_IPV4_PATH)
        set(PICO_USB_IPV4_PATH ${CMAKE_CURRENT_LIST_DIR}/../lib_pico_ipv4)
    endif()

    if (NOT TARGET pico_ipv4 AND EXISTS ${PICO_USB_IPV4_PATH}/CMakeLists.txt)
        add_subdirectory(${PICO_USB_IPV4_PATH} ${CMAKE_CURRENT_BINARY_DIR}/lib_pico_ipv4)
    endif()

    if (TARGET pico_ipv4_tcp)

        # ---- network console: stdio over TCP ----
        #
        #   target_link_libraries(my_app pico_usb_ncm_telnet)
        add_library(pico_usb_ncm_telnet INTERFACE)

        target_sources(pico_usb_ncm_telnet INTERFACE
            ${CMAKE_CURRENT_LIST_DIR}/telnet/usb_ncm_telnet.c
            ${CMAKE_CURRENT_LIST_DIR}/telnet/usb_ncm_telnet_ring.c
            ${CMAKE_CURRENT_LIST_DIR}/telnet/usb_ncm_telnet_filter.c
            ${CMAKE_CURRENT_LIST_DIR}/telnet/usb_ncm_telnet_options.c
            ${CMAKE_CURRENT_LIST_DIR}/telnet/usb_ncm_telnet_stdio.c
        )

        target_link_libraries(pico_usb_ncm_telnet INTERFACE
            pico_ipv4_usb_ncm
            pico_ipv4_tcp
            pico_stdio
            pico_sync
            pico_time
        )

        # ---- SSH-2 client ----
        #
        #   target_link_libraries(my_app pico_usb_ncm_ssh)
        #
        # Crypto is mbedTLS from the Pico SDK (git -C $PICO_SDK_PATH
        # submodule update --init lib/mbedtls). Only its crypto part is
        # linked, plus the SDK's entropy hook; the RNG behind it is
        # pico_rand. With no mbedTLS in the SDK this target is not defined
        # and the message below says so.
        if (TARGET pico_mbedtls)

            # Shared by the client and the server, so an application with
            # both gets one entropy hook and one mbedTLS configuration
            add_library(pico_usb_ncm_ssh_crypto INTERFACE)

            target_sources(pico_usb_ncm_ssh_crypto INTERFACE
                # mbedtls_hardware_poll(), which pico_mbedtls would bring in
                # along with X.509 and TLS
                ${PICO_SDK_PATH}/src/rp2_common/pico_mbedtls/pico_mbedtls.c
            )

            target_link_libraries(pico_usb_ncm_ssh_crypto INTERFACE
                pico_mbedtls_crypto
                pico_mbedtls_headers
                pico_rand
            )

            # ssh/mbedtls_config.h: the SDK's pico_mbedtls_config.h includes
            # "mbedtls_config.h" by name, and this one enables only what the
            # client and server use
            target_include_directories(pico_usb_ncm_ssh_crypto SYSTEM INTERFACE
                ${CMAKE_CURRENT_LIST_DIR}/ssh
            )

            add_library(pico_usb_ncm_ssh INTERFACE)

            target_sources(pico_usb_ncm_ssh INTERFACE
                ${CMAKE_CURRENT_LIST_DIR}/ssh/usb_ncm_ssh.c
            )

            target_link_libraries(pico_usb_ncm_ssh INTERFACE
                pico_ipv4_usb_ncm
                pico_ipv4_tcp
                pico_usb_ncm_ssh_crypto
                pico_time
            )

            # ---- SSH-2 console server ----
            #
            #   target_link_libraries(my_app pico_usb_ncm_sshd)
            #
            # The host key lives in one flash sector (sshd_storage_flash.c),
            # hence hardware_flash and pico_flash.
            add_library(pico_usb_ncm_sshd INTERFACE)

            target_sources(pico_usb_ncm_sshd INTERFACE
                ${CMAKE_CURRENT_LIST_DIR}/sshd/usb_ncm_sshd.c
                ${CMAKE_CURRENT_LIST_DIR}/sshd/usb_ncm_sshd_stdio.c
                ${CMAKE_CURRENT_LIST_DIR}/sshd/sshd_codec.c
                ${CMAKE_CURRENT_LIST_DIR}/sshd/sshd_crypto.c
                ${CMAKE_CURRENT_LIST_DIR}/sshd/sshd_hostkey.c
                ${CMAKE_CURRENT_LIST_DIR}/sshd/sshd_storage_flash.c
            )

            target_link_libraries(pico_usb_ncm_sshd INTERFACE
                pico_ipv4_usb_ncm
                pico_ipv4_tcp
                pico_usb_ncm_ssh_crypto
                pico_stdio
                pico_sync
                pico_time
                hardware_flash
                pico_flash
            )

        else()

            message(STATUS
                "lib_pico_usb: pico_usb_ncm_ssh and pico_usb_ncm_sshd not available - the Pico SDK's mbedTLS "
                "(lib/mbedtls) is not present.")

        endif()

    else()

        message(STATUS
            "lib_pico_usb: lib_pico_ipv4 not found at ${PICO_USB_IPV4_PATH}, so pico_ipv4_usb_ncm, "
            "pico_usb_ncm_telnet, pico_usb_ncm_ssh and pico_usb_ncm_sshd are not available.\n"
            "  (pico_usb_ncm, for whole Ethernet frames with no TCP/IP stack, is unaffected.)")

    endif()

endif()
