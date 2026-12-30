#!/bin/sh
#
# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# The ncm_iperf example's iPerf endpoint against the real iperf (version 2).
# Needs root (a TAP interface), iproute2 and iperf.
#
#   sudo test/iperf/run.sh
#
# harness.c runs the endpoint on the IP stack over a TAP interface at
# 192.168.78.2; the host side is 192.168.78.1. The rates printed are the
# development machine's, not a board's.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="$HERE/../.."
LIB="$ROOT/lib_pico_ipv4"
FAKES="$ROOT/test/sshd"
TAP=iperftap0
DEVICE=192.168.78.2
WORK=$(mktemp -d)
HARNESS="$WORK/harness"
PASSED=0
FAILED=0
HARNESS_PID=
CLEANED=

pass() { PASSED=$((PASSED + 1)); echo "  pass  $1"; }
fail() { FAILED=$((FAILED + 1)); echo "  FAIL  $1"; [ -n "${2:-}" ] && sed 's/^/        /' "$2" | tail -15; }

# Once, whichever of the traps gets here first. dash runs no EXIT trap when
# a signal ends the script, hence INT and TERM, which then exit non-zero.
cleanup() {
    [ -n "$CLEANED" ] && return
    CLEANED=1
    if [ -n "$HARNESS_PID" ]; then
        kill "$HARNESS_PID" 2>/dev/null
        wait "$HARNESS_PID" 2>/dev/null
    fi
    ip link del "$TAP" 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM

build() {
    SOURCES=$(ls "$LIB"/core/*.c "$LIB"/udp/*.c "$LIB"/tcp/*.c | grep -v ipv4_context.c)

    # shellcheck disable=SC2086  # the source list must split
    ${CC:-cc} -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
        -DPICO_IPV4_HOST_TEST=1 "$@" \
        -I"$LIB/include" -I"$LIB/core" -I"$LIB/tcp" -I"$FAKES" -I"$FAKES/stubs" -I"$ROOT/examples/ncm_iperf" \
        $SOURCES "$FAKES/async_context_fake.c" "$ROOT/examples/ncm_iperf/iperf.c" "$HERE/harness.c" -o "$HARNESS"
}

# start <seconds> [frames the link takes per pass]: a fresh device for each
# test, so each reports its own
start() {
    ip tuntap add dev "$TAP" mode tap 2>/dev/null
    ip addr replace 192.168.78.1/24 dev "$TAP"
    ip link set "$TAP" up
    "$HARNESS" "$TAP" "$@" > "$WORK/harness.log" 2>&1 &
    HARNESS_PID=$!
    sleep 1
}

finish() {
    wait "$HARNESS_PID"
    HARNESS_PID=
    sed 's/^/  /' "$WORK/harness.log"
}

# reported <direction>: complete, with bytes counted
reported() {
    grep -q "harness: $1 complete bytes [1-9]" "$WORK/harness.log"
}

clean() {
    ! grep -q "ERROR\|runtime error" "$WORK/harness.log"
}

check() {
    name=$1; shift
    if "$@"; then pass "$name"; else fail "$name" "$WORK/harness.log"; fi
}

echo "== build"
build || exit 1

echo "== host to device: iperf -c -t 3"
start 6
timeout 20 iperf -c "$DEVICE" -t 3 > "$WORK/iperf.log" 2>&1
finish
check "host to device complete" reported host_to_device
check "nothing sent back unasked" grep -q "device_to_host not_run" "$WORK/harness.log"
check "iperf reports a rate" grep -q "bits/sec" "$WORK/iperf.log"

echo "== then device to host: iperf -c -t 3 -r"
start 10
timeout 20 iperf -c "$DEVICE" -t 3 -r > "$WORK/iperf.log" 2>&1
finish
check "host to device complete" reported host_to_device
check "device to host complete" reported device_to_host
check "iperf reports both" [ "$(grep -c 'bits/sec' "$WORK/iperf.log")" -ge 2 ]

echo "== both at once: iperf -c -t 3 -d"
start 8
timeout 20 iperf -c "$DEVICE" -t 3 -d > "$WORK/iperf.log" 2>&1
finish
check "host to device complete" reported host_to_device
check "device to host complete" reported device_to_host

echo "== a byte count: iperf -c -n 300K -r"
start 6
timeout 20 iperf -c "$DEVICE" -n 300K -r > "$WORK/iperf.log" 2>&1
finish
check "device sends the same count back" grep -q "device_to_host complete bytes 307200 " "$WORK/harness.log"

echo "== nobody listening for the test back"
start 6
printf '\200\000\000\000\000\000\000\001\000\000\023\211\000\000\000\000\000\000\000\000\377\377\377\234' \
    | timeout 3 nc -q 1 "$DEVICE" 5001 > /dev/null 2>&1
finish
check "device to host not connected" grep -q "device_to_host not_connected" "$WORK/harness.log"
check "no sanitizer reports" clean

echo "== a link with room for one frame, a send buffer of eight segments"
build -DPICO_IPV4_TCP_SEND_BUFFER=11680 || exit 1
start 10 1
timeout 20 iperf -c "$DEVICE" -t 3 -r > "$WORK/iperf.log" 2>&1
finish
check "device to host complete" reported device_to_host
check "the link refused frames" grep -q "tx_refused [1-9]" "$WORK/harness.log"
check "none of them sent again" grep -q "tcp_retransmitted 0 " "$WORK/harness.log"

echo "== the same link, both directions at once"
start 8 1
timeout 20 iperf -c "$DEVICE" -t 3 -d > "$WORK/iperf.log" 2>&1
finish
check "host to device complete" reported host_to_device
check "device to host complete" reported device_to_host
check "nothing sent again" grep -q "tcp_retransmitted 0 " "$WORK/harness.log"
check "no sanitizer reports" clean

echo
echo "$PASSED passed, $FAILED failed"
[ "$FAILED" -eq 0 ]
