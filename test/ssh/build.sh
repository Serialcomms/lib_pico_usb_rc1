#!/bin/sh
#
# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# Build the SSH client harness (harness.c) with the system C compiler.
# Usage: test/ssh/build.sh [path-to-pico-sdk] -> prints the binary's path
#
# The stubs, the async context fake and the cached mbedTLS library are
# test/sshd's (built with lib_pico_usb/ssh/mbedtls_config.h, as on the
# device): see test/sshd/build.sh.

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
SSHD="$HERE/../sshd"
LIB="$HERE/../../lib_pico_usb"
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
IPV4="$HERE/../../lib_pico_ipv4"
MBEDTLS="$SDK/lib/mbedtls"
OUT=${OUT:-${TMPDIR:-/tmp}/lib_pico_usb_ssh_harness}

# The server harness's build makes (or reuses) the mbedTLS library
OUT="${TMPDIR:-/tmp}/lib_pico_usb_sshd_harness" "$SSHD/build.sh" "$SDK" >/dev/null
OBJ=${TMPDIR:-/tmp}/lib_pico_usb_sshd_mbedtls

IPV4_SOURCES=$(ls "$IPV4"/core/*.c "$IPV4"/udp/*.c "$IPV4"/tcp/*.c | grep -v ipv4_context.c)
MBEDTLS_FLAGS="-I$LIB/ssh -I$MBEDTLS/include -DMBEDTLS_CONFIG_FILE=\"mbedtls_config.h\""

# shellcheck disable=SC2086
${CC:-cc} -std=gnu11 -g -O1 -Wall -Wextra -Wno-unused-parameter \
    -fsanitize=address,undefined -fno-omit-frame-pointer ${EXTRA_CFLAGS:-} \
    -DPICO_USB_HOST_TEST=1 -DPICO_IPV4_HOST_TEST=1 -DPICO_IPV4_TCP_CONNECTIONS=1 \
    -I"$SSHD/stubs" -I"$SSHD" -I"$HERE/../host" -I"$HERE/../host/stubs" \
    -I"$LIB/include" -I"$LIB/core" \
    -I"$IPV4/include" -I"$IPV4/core" -I"$IPV4/tcp" \
    -I"$SDK/src/rp2040/hardware_regs/include" -I"$SDK/src/rp2040/hardware_structs/include" \
    $MBEDTLS_FLAGS \
    "$HERE/harness.c" "$LIB/ssh/usb_ncm_ssh.c" \
    $IPV4_SOURCES "$SSHD/async_context_fake.c" \
    "$OBJ/libmbedcrypto.a" -o "$OUT"

echo "$OUT"
