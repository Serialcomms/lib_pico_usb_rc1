#!/bin/sh
#
# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# The SSH console server against real clients: OpenSSH's ssh, and PuTTY's
# plink if installed. Needs root (a TAP interface), expect and sshpass.
#
#   sudo test/sshd/run.sh [path-to-pico-sdk]
#
# The harness (harness.c) runs the library's server sources on lib_pico_ipv4
# over a TAP interface at 192.168.77.2; the host side is 192.168.77.1.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
TAP=sshtap0
WORK=$(mktemp -d)
KEY="$WORK/hostkey.bin"
KNOWN="$WORK/known_hosts"
HARNESS="$WORK/harness"
RUN=0
LOG=
SSH_OPTS="-o UserKnownHostsFile=$KNOWN -o PubkeyAuthentication=no -o ConnectTimeout=10 -o LogLevel=ERROR"
PASSED=0
FAILED=0
HARNESS_PID=
CLEANED=

# ----------------------------------------------------------------------------

pass() { PASSED=$((PASSED + 1)); echo "  pass  $1"; }
fail() { FAILED=$((FAILED + 1)); echo "  FAIL  $1"; [ -n "${2:-}" ] && sed 's/^/        /' "$2" | tail -15; }

tap_up() {
    ip link show "$TAP" >/dev/null 2>&1 || ip tuntap add dev "$TAP" mode tap
    ip addr replace 192.168.77.1/24 dev "$TAP"
    ip link set "$TAP" up
}

harness_start() {
    RUN=$((RUN + 1))
    LOG="$WORK/harness$RUN.log"
    "$HARNESS" "$TAP" "$KEY" 600 > "$LOG" 2>&1 &
    HARNESS_PID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        grep -q "listening" "$LOG" 2>/dev/null && return 0
        sleep 0.5
    done
    echo "harness did not start:"; cat "$LOG"; exit 1
}

harness_stop() {
    [ -n "$HARNESS_PID" ] && kill -TERM "$HARNESS_PID" 2>/dev/null && wait "$HARNESS_PID" 2>/dev/null
    HARNESS_PID=
}

# The sum of one counter over every run of the harness
stat_sum() {
    sed -n "s/.* $1 \([0-9]*\).*/\1/p" "$WORK"/harness*.log | awk '{ t += $1 } END { print t + 0 }'
}

# Once, whichever of the traps gets here first. dash runs no EXIT trap when
# a signal ends the script, hence INT and TERM, which then exit non-zero.
cleanup() {
    [ -n "$CLEANED" ] && return
    CLEANED=1
    harness_stop
    ip link del "$TAP" 2>/dev/null
    [ -n "${KEEP:-}" ] && echo "kept $WORK" || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM

# An interactive session: log in, type each argument followed by Enter,
# wait for the echo, then leave. Output in $WORK/session.out.
session() {
    expect -f - "$@" > "$WORK/session.out" 2>&1 <<EOF
set timeout 20
set opts [split "$SSH_OPTS -o StrictHostKeyChecking=\$env(STRICT) -tt"]
spawn ssh {*}\$opts pico@192.168.77.2
expect {
    "assword:" { send "secret\r" }
    timeout { exit 2 }
}
expect {
    "> " {}
    timeout { exit 3 }
}
foreach line \$argv {
    send "\$line\r"
    if {\$line eq "FLOOD"} {
        expect {
            "FLOOD END" {}
            timeout { exit 4 }
        }
    } else {
        expect {
            "ECHO:" {}
            timeout { exit 4 }
        }
    }
    expect {
        "> " {}
        timeout { exit 5 }
    }
}
send "~."
expect eof
EOF
}

# ----------------------------------------------------------------------------

for tool in expect sshpass ssh bash; do
    command -v "$tool" >/dev/null || { echo "needs $tool"; exit 1; }
done

echo "== build"
# Shorter limits than the defaults (30 s grace, 1 s per failure), still in
# the same proportion: three failures fit well inside the grace time
OUT="$HARNESS" EXTRA_CFLAGS="-DPICO_USB_NCM_SSHD_LOGIN_GRACE_MS=5000 -DPICO_USB_NCM_SSHD_AUTH_DELAY_MS=500 -DSSHD_RESEED_AFTER_REQUESTS=16" \
    "$HERE/build.sh" "$SDK" >/dev/null || exit 1
tap_up

echo "== first start: host key created, login, echo"
harness_start
grep -q "host key created" "$LOG" && pass "host key created on first start" || fail "host key creation" "$LOG"
FINGERPRINT=$(sed -n 's/.*listening, host key \(SHA256:[^ ]*\).*/\1/p' "$LOG")
# An empty one would match anything below
[ -n "$FINGERPRINT" ] || fail "no host key fingerprint in the harness log" "$LOG"

STRICT=accept-new session "hello pico"
if grep -q "ECHO: HELLO PICO" "$WORK/session.out"; then pass "password login and echo"; else fail "login and echo" "$WORK/session.out"; fi
[ -n "$FINGERPRINT" ] && grep -qF "$FINGERPRINT" "$WORK/session.out" && pass "console shows the fingerprint the server reports" || fail "fingerprint on console" "$WORK/session.out"

KEYGEN_FP=$(ssh-keygen -l -f "$KNOWN" 2>/dev/null | awk '{print $2}')
[ -n "$KEYGEN_FP" ] && [ "$KEYGEN_FP" = "$FINGERPRINT" ] && pass "known_hosts entry matches $FINGERPRINT" || fail "known_hosts fingerprint '$KEYGEN_FP', server '$FINGERPRINT'"

echo "== flow control"
STRICT=yes session FLOOD
LINES=$(grep -c "^flood [0-9][0-9][0-9] " "$WORK/session.out")
[ "$LINES" = 400 ] && pass "400 lines of output through a 4 KB ring and the client's window" || fail "flood: $LINES of 400 lines" "$WORK/session.out"

STRICT=yes session STDIO "typed via stdio"
LINES=$(grep -c "^stdio [0-9][0-9] through" "$WORK/session.out")
[ "$LINES" = 40 ] && pass "40 lines through the stdio driver alone" || fail "stdio output: $LINES of 40 lines" "$WORK/session.out"
grep -q "ECHO: STDIO IN TYPED VIA STDIO" "$WORK/session.out" && pass "input read through the stdio driver alone" || fail "stdio input" "$WORK/session.out"

LONG=$(head -c 3000 /dev/zero | tr '\0' x)
STRICT=yes session "$LONG"
grep -q "ECHO: XXXX" "$WORK/session.out" && pass "3000 bytes of input through a 256-byte window" || fail "long input" "$WORK/session.out"

echo "== logout from the device side"
printf 'LOGOUT\r' | timeout 10 sshpass -p secret ssh $SSH_OPTS -o StrictHostKeyChecking=yes -tt pico@192.168.77.2 \
    > "$WORK/logout.out" 2>&1
LOGOUT_STATUS=$?
grep -q "bye" "$WORK/logout.out" && [ "$LOGOUT_STATUS" = 0 ] \
    && pass "usb_ncm_sshd_logout(): output delivered, ssh exits with status 0" \
    || fail "logout (ssh exit $LOGOUT_STATUS)" "$WORK/logout.out"

printf 'BIGLOGOUT\r' | timeout 10 sshpass -p secret ssh $SSH_OPTS -o StrictHostKeyChecking=yes -tt pico@192.168.77.2 \
    > "$WORK/biglogout.out" 2>&1
LOGOUT_STATUS=$?
LINES=$(grep -c "^big logout output line" "$WORK/biglogout.out")
[ "$LINES" = 30 ] && grep -q "bye" "$WORK/biglogout.out" && [ "$LOGOUT_STATUS" = 0 ] \
    && pass "logout behind 3 KB of output: all of it delivered, ssh exits with status 0" \
    || fail "logout behind output ($LINES of 30 lines, ssh exit $LOGOUT_STATUS)" "$WORK/biglogout.out"

echo "== key exchange name and strict KEX"
sshpass -p secret ssh $SSH_OPTS -o StrictHostKeyChecking=yes -o KexAlgorithms=curve25519-sha256@libssh.org \
    -vvv -tt pico@192.168.77.2 < /dev/null > "$WORK/libssh.out" 2>&1 &
sleep 4; kill $! 2>/dev/null
grep -q "kex: algorithm: curve25519-sha256@libssh.org" "$WORK/libssh.out" && grep -q "Authenticated to" "$WORK/libssh.out" \
    && pass "curve25519-sha256@libssh.org" || fail "libssh kex name" "$WORK/libssh.out"
grep -q "strict KEX" "$WORK/libssh.out" && pass "strict KEX agreed" || fail "strict KEX" "$WORK/libssh.out"

echo "== wrong passwords"
START=$(date +%s%N)
expect -f - > "$WORK/wrong.out" 2>&1 <<EOF
set timeout 20
set opts [split "$SSH_OPTS -o StrictHostKeyChecking=yes -o NumberOfPasswordPrompts=5"]
spawn ssh {*}\$opts pico@192.168.77.2
for {set i 0} {\$i < 5} {incr i} {
    expect {
        "assword:" { send "wrong\r" }
        eof { exit 0 }
        timeout { exit 2 }
    }
}
expect eof
EOF
ELAPSED_MS=$(( ($(date +%s%N) - START) / 1000000 ))
grep -qi "too many authentication failures" "$WORK/wrong.out" && pass "disconnected after 3 wrong passwords" \
    || fail "too many failures" "$WORK/wrong.out"
# Each of the three failures, the last included, is answered only after
# PICO_USB_NCM_SSHD_AUTH_DELAY_MS (500 in this build): 1500 ms at least,
# less a margin for the clock. Without the delays it takes a few hundred.
[ "$ELAPSED_MS" -ge 1300 ] && pass "each failure delayed (${ELAPSED_MS} ms for 3 at 500 ms)" \
    || fail "failure delay only ${ELAPSED_MS} ms for 3 at 500 ms"

echo "== one connection at a time"
expect -f - > "$WORK/hold.out" 2>&1 <<EOF &
set timeout 20
set opts [split "$SSH_OPTS -o StrictHostKeyChecking=yes -tt"]
spawn ssh {*}\$opts pico@192.168.77.2
expect {
    "assword:" { send "secret\r" }
}
expect {
    "> " {}
}
sleep 6
send "~."
expect eof
EOF
HOLD=$!
sleep 3
sshpass -p secret ssh $SSH_OPTS -o StrictHostKeyChecking=yes -tt pico@192.168.77.2 < /dev/null > "$WORK/second.out" 2>&1
SECOND=$?
[ "$SECOND" -ne 0 ] && pass "second connection refused while one is open (ssh exit $SECOND)" || fail "second connection accepted" "$WORK/second.out"
wait $HOLD

echo "== login grace (5 s in this build)"
START=$(date +%s)
timeout 10 bash -c 'exec 3<>/dev/tcp/192.168.77.2/22; cat <&3' > "$WORK/grace.out" 2>&1
ELAPSED=$(( $(date +%s) - START ))
[ "$ELAPSED" -ge 5 ] && [ "$ELAPSED" -lt 9 ] && pass "silent client dropped after ${ELAPSED}s" || fail "login grace ${ELAPSED}s" "$WORK/grace.out"

if command -v plink >/dev/null; then
    echo "== PuTTY plink"
    printf 'from plink\r' | timeout 10 plink -ssh -batch -t -pw secret -hostkey "$FINGERPRINT" pico@192.168.77.2 \
        > "$WORK/plink.out" 2>&1
    grep -q "ECHO: FROM PLINK" "$WORK/plink.out" && pass "plink login and echo" || fail "plink" "$WORK/plink.out"
fi

harness_stop
echo "== restart: same host key"
harness_start
grep -q "host key created" "$LOG" && fail "key recreated on restart" "$LOG" || pass "key loaded, not recreated"
STRICT=yes session "again"
grep -q "ECHO: AGAIN" "$WORK/session.out" && pass "StrictHostKeyChecking=yes after restart" || fail "after restart" "$WORK/session.out"
harness_stop

echo "== harness counters"
grep -h "harness: connections" "$WORK"/harness*.log | sed 's/^/  /'
[ "$(stat_sum auth_failures)" = 3 ] && pass "3 wrong passwords counted" || fail "auth_failures $(stat_sum auth_failures)"
[ "$(stat_sum refused)" = 1 ] && pass "1 refused connection counted" || fail "refused $(stat_sum refused)"
[ "$(stat_sum protocol_errors)" = 0 ] && pass "no protocol errors" || fail "protocol errors $(stat_sum protocol_errors)"
# Reseeds every 16 DRBG requests here; handshakes alone give one per connection at most
[ "$(stat_sum reseeds)" -gt "$(stat_sum connections)" ] \
    && pass "periodic reseeds ($(stat_sum reseeds) for $(stat_sum connections) connections)" \
    || fail "reseeds $(stat_sum reseeds) for $(stat_sum connections) connections"
[ "$(stat_sum reseeds_outside_poll)" = 0 ] && pass "no reseed outside the poll, stdio included" \
    || fail "reseeds_outside_poll $(stat_sum reseeds_outside_poll)"
if grep -q "ERROR: AddressSanitizer\|runtime error" "$WORK"/harness*.log; then
    fail "sanitizer report" "$WORK/harness1.log"
else
    pass "no sanitizer reports"
fi

echo
echo "$PASSED passed, $FAILED failed"
[ "$FAILED" = 0 ]
