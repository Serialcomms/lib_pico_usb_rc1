#!/bin/sh
#
# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# Build and run the host-side tests with the system C compiler.
# Usage: test/host/run.sh [path-to-pico-sdk]   (only the register headers are used)
#
# This suite covers the USB layer, the telnet console's helpers and
# examples/ncm_http's HTTP logic. The IP stack's own host test suite is not
# in this repository; test/sshd and test/iperf run its core and TCP.

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
LIB="$HERE/../../lib_pico_usb"
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
OUT=${TMPDIR:-/tmp}/lib_pico_usb_host_test

# One file from an example is built in with the library, which wants
# explaining. examples/ncm_http/http_server.c is that example's HTTP logic -
# request parsing, routing, and handing a response out in pieces - written
# with no IP stack and no SDK in it precisely so that these tests can call
# it. The TCP callbacks that drive it are in that example's http_tcp.c and
# are not built here; there is no TCP peer in this harness to drive them
# with. See
# the header comment in examples/ncm_http/http_server.h.
EXAMPLE_SOURCES="$HERE/../../examples/ncm_http/http_server.c"
EXAMPLE_INCLUDES="-I$HERE/../../examples/ncm_http"

# shellcheck disable=SC2086  # the source globs and flag lists must split
${CC:-cc} -std=gnu11 -g -O0 -Wall -Wextra -Wno-unused-parameter \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -DPICO_USB_HOST_TEST=1 -DPICO_USB_MSC_RECONNECT_MS=1000 \
    -I"$LIB/include" -I"$LIB/core" -I"$LIB/msc" -I"$LIB/telnet" -I"$HERE" -I"$HERE/stubs" \
    $EXAMPLE_INCLUDES \
    -I"$SDK/src/rp2040/hardware_regs/include" -I"$SDK/src/rp2040/hardware_structs/include" \
    "$LIB"/core/*.c "$LIB"/cdc/*.c "$LIB"/hid/*.c "$LIB"/ncm/*.c "$LIB"/msc/usb_msc.c "$LIB"/msc/usb_msc_flash.c \
    "$LIB"/telnet/usb_ncm_telnet_ring.c "$LIB"/telnet/usb_ncm_telnet_filter.c \
    "$LIB"/telnet/usb_ncm_telnet_options.c \
    $EXAMPLE_SOURCES "$HERE"/*.c -o "$OUT"

"$OUT"
