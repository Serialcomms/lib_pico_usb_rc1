#!/bin/sh
#
# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# Build the SSH server harness (harness.c) with the system C compiler.
# Usage: test/sshd/build.sh [path-to-pico-sdk] -> prints the binary's path
#
# Needs lib_pico_ipv4 (../../lib_pico_ipv4) and the SDK's mbedTLS
# submodule. The async context is lib_pico_ipv4's host-test fake, kept
# here (test/iperf uses it too): async_context_fake.c/.h, seed_recorder.h and
# stubs/pico/async_context.h. mbedTLS
# is built with the library's own configuration
# (lib_pico_usb/ssh/mbedtls_config.h), and the stack is lib_pico_ipv4's core
# and TCP on its own host-test async context, so the harness runs what the
# device runs.
# EXTRA_CFLAGS is added to the harness's compile (run.sh shortens the login
# grace time with it).

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
LIB="$HERE/../../lib_pico_usb"
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
IPV4="$HERE/../../lib_pico_ipv4"
MBEDTLS="$SDK/lib/mbedtls"
OUT=${OUT:-${TMPDIR:-/tmp}/lib_pico_usb_sshd_harness}

if [ ! -f "$IPV4/include/ipv4.h" ]; then
    echo "missing $IPV4" >&2
    exit 1
fi

if [ ! -d "$MBEDTLS/include/mbedtls" ]; then
    echo "missing $MBEDTLS: git -C $SDK submodule update --init lib/mbedtls" >&2
    exit 1
fi

# ipv4_context.c is the SDK binding; async_context_fake.c replaces it
IPV4_SOURCES=$(ls "$IPV4"/core/*.c "$IPV4"/udp/*.c "$IPV4"/tcp/*.c | grep -v ipv4_context.c)

OBJ=${TMPDIR:-/tmp}/lib_pico_usb_sshd_mbedtls
mkdir -p "$OBJ"

MBEDTLS_FLAGS="-I$LIB/ssh -I$MBEDTLS/include -DMBEDTLS_CONFIG_FILE=\"mbedtls_config.h\""

# mbedTLS once per configuration: its unused modules compile to nothing
# under this config. The library is kept until the config, the SDK (its
# path, version and mbedTLS commit) or the compiler changes.
mbedtls_key() {
    {
        cat "$LIB/ssh/mbedtls_config.h"
        echo "$SDK"
        cat "$SDK/pico_sdk_version.cmake" 2>/dev/null
        git -C "$MBEDTLS" rev-parse HEAD 2>/dev/null || cat "$MBEDTLS/include/mbedtls/build_info.h"
        ${CC:-cc} --version 2>/dev/null | head -1
    } | sha256sum | cut -d' ' -f1
}
KEY=$(mbedtls_key)

if [ ! -f "$OBJ/libmbedcrypto.a" ] || [ "$(cat "$OBJ/stamp" 2>/dev/null)" != "$KEY" ]; then
    rm -f "$OBJ"/*.o "$OBJ/libmbedcrypto.a" "$OBJ/stamp"
    for src in "$MBEDTLS"/library/*.c; do
        # shellcheck disable=SC2086
        ${CC:-cc} -O2 -c $MBEDTLS_FLAGS -I"$MBEDTLS/library" "$src" -o "$OBJ/$(basename "$src" .c).o"
    done
    ar rcs "$OBJ/libmbedcrypto.a" "$OBJ"/*.o
    echo "$KEY" > "$OBJ/stamp"
fi

# shellcheck disable=SC2086
${CC:-cc} -std=gnu11 -g -O1 -Wall -Wextra -Wno-unused-parameter \
    -fsanitize=address,undefined -fno-omit-frame-pointer $EXTRA_CFLAGS \
    -DPICO_USB_HOST_TEST=1 -DPICO_IPV4_HOST_TEST=1 \
    -I"$HERE/stubs" -I"$HERE" -I"$HERE/../host" -I"$HERE/../host/stubs" \
    -I"$LIB/include" -I"$LIB/core" -I"$LIB/sshd" \
    -I"$IPV4/include" -I"$IPV4/core" -I"$IPV4/tcp" \
    -I"$SDK/src/rp2040/hardware_regs/include" -I"$SDK/src/rp2040/hardware_structs/include" \
    $MBEDTLS_FLAGS \
    "$HERE/harness.c" \
    "$LIB/sshd/usb_ncm_sshd.c" "$LIB/sshd/usb_ncm_sshd_stdio.c" "$LIB/sshd/sshd_codec.c" "$LIB/sshd/sshd_crypto.c" "$LIB/sshd/sshd_hostkey.c" \
    "$LIB/core/usb_ring_buffer.c" \
    $IPV4_SOURCES "$HERE/async_context_fake.c" \
    "$OBJ/libmbedcrypto.a" -Wl,--wrap=mbedtls_entropy_func -o "$OUT"

echo "$OUT"
