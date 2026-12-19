#!/bin/sh
#
# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# The SSH client against OpenSSH's sshd. Needs root (a TAP interface, a
# test user, sshd) and openssh-server installed.
#
#   sudo test/ssh/run.sh [path-to-pico-sdk]
#
# The harness (harness.c) runs the library's client source on lib_pico_ipv4
# over a TAP interface at 192.168.77.2. sshd listens on the host side,
# 192.168.77.1 port 2222, with its own configuration, ECDSA, RSA and Ed25519
# host keys (the client trusts the ECDSA one; the server announces all
# three after login) and a banner of about 1.2 KB. The user picossh is
# created for the run and removed afterwards.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
TAP=sshctap0
WORK=$(mktemp -d)
HARNESS="$WORK/harness"
TEST_USER=picossh
PASSWORD=pico-test-pw
USER_CREATED=
SSHD_PID=
PASSED=0
FAILED=0
CLEANED=

# ----------------------------------------------------------------------------

pass() { PASSED=$((PASSED + 1)); echo "  pass  $1"; }
fail() { FAILED=$((FAILED + 1)); echo "  FAIL  $1"; [ -n "${2:-}" ] && sed 's/^/        /' "$2" | tail -15; }

cleanup() {
    [ -n "$CLEANED" ] && return
    CLEANED=1
    [ -n "$SSHD_PID" ] && kill "$SSHD_PID" 2>/dev/null
    [ -n "$USER_CREATED" ] && userdel "$TEST_USER" 2>/dev/null
    ip link del "$TAP" 2>/dev/null
    [ -n "${KEEP:-}" ] && echo "kept $WORK" || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM

tap_up() {
    ip link show "$TAP" >/dev/null 2>&1 || ip tuntap add dev "$TAP" mode tap
    ip addr replace 192.168.77.1/24 dev "$TAP"
    ip link set "$TAP" up
}

user_up() {
    if ! id "$TEST_USER" >/dev/null 2>&1; then
        useradd -M -d "$WORK" -s /bin/sh "$TEST_USER" || exit 1
        USER_CREATED=1
    fi
    echo "$TEST_USER:$PASSWORD" | chpasswd || exit 1
}

# OpenSSH prints SHA256:<base64, unpadded>; the harness takes hex
ecdsa_fingerprint_hex() {
    b64=$(ssh-keygen -lf "$WORK/ecdsa.pub" -E sha256 | awk '{ print $2 }' | sed 's/^SHA256://')
    echo "$b64=" | base64 -d | od -An -tx1 | tr -d ' \n'
}

# A banner of LINES lines of 60 characters
banner() {
    awk -v n="$1" 'BEGIN { for (i = 0; i < n; i++) printf "banner line %02d, padded out to sixty characters.........\n", i }' > "$WORK/banner"
}

sshd_up() {
    ssh-keygen -q -t ecdsa -b 256 -N "" -f "$WORK/ecdsa"
    ssh-keygen -q -t rsa -b 3072 -N "" -f "$WORK/rsa"
    ssh-keygen -q -t ed25519 -N "" -f "$WORK/ed25519"
    banner 20
    cat > "$WORK/sshd_config" <<EOF
Port 2222
ListenAddress 192.168.77.1
HostKey $WORK/ecdsa
HostKey $WORK/rsa
HostKey $WORK/ed25519
PidFile $WORK/sshd.pid
PasswordAuthentication yes
KbdInteractiveAuthentication no
PubkeyAuthentication no
UsePAM no
PermitRootLogin no
AllowUsers $TEST_USER
StrictModes no
Banner $WORK/banner
PrintMotd no
PrintLastLog no
EOF
    chmod 755 "$WORK"
    mkdir -p /run/sshd
    sshd_start
}

sshd_start() {
    rm -f "$WORK/sshd.pid"
    /usr/sbin/sshd -f "$WORK/sshd_config" -E "$WORK/sshd.log" || { cat "$WORK/sshd.log"; exit 1; }
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        [ -s "$WORK/sshd.pid" ] && SSHD_PID=$(cat "$WORK/sshd.pid") && return 0
        sleep 0.3
    done
    echo "sshd did not start:"; cat "$WORK/sshd.log"; exit 1
}

# One connection: client FINGERPRINT PASSWORD MODE [ARG...]. Channel output
# in $WORK/out, the harness's own lines in $WORK/client.log (kept per run
# for the sanitizer check).
RUN=0
client() {
    fp=$1; pw=$2; shift 2
    RUN=$((RUN + 1))
    "$HARNESS" "$TAP" "$fp" "$TEST_USER" "$pw" "$WORK/out" "$@" > "$WORK/client$RUN.log" 2>&1
    cp "$WORK/client$RUN.log" "$WORK/client.log"
}

outcome() {
    tail -1 "$WORK/client.log"
}

# ----------------------------------------------------------------------------

for tool in ssh-keygen useradd chpasswd base64 od; do
    command -v "$tool" >/dev/null || { echo "needs $tool"; exit 1; }
done
[ -x /usr/sbin/sshd ] || { echo "needs openssh-server (/usr/sbin/sshd)"; exit 1; }

echo "== build"
OUT="$HARNESS" EXTRA_CFLAGS="${EXTRA_CFLAGS:-}" "$HERE/build.sh" "$SDK" >/dev/null || exit 1
tap_up
user_up
sshd_up
FP=$(ecdsa_fingerprint_hex)

echo "== exec: output and exit status"
client "$FP" "$PASSWORD" exec 'echo hello; exit 3'
outcome | grep -q "state closed exit 3 " && pass "closed with exit status 3, past a 1.2 KB banner" || fail "exit status" "$WORK/client.log"
[ "$(cat "$WORK/out")" = "hello" ] && pass "output: hello" || fail "output" "$WORK/out"

echo "== exec: 168 KB of output through the 4 KB window"
client "$FP" "$PASSWORD" exec 'seq 1 30000'
seq 1 30000 > "$WORK/expected"
cmp -s "$WORK/out" "$WORK/expected" && pass "seq 1 30000 received intact" || fail "large output ($(wc -c < "$WORK/out") bytes)" "$WORK/client.log"
outcome | grep -q "state closed exit 0 " && pass "closed with exit status 0" || fail "large output exit" "$WORK/client.log"

echo "== exec: 20000 bytes of input"
client "$FP" "$PASSWORD" input 20000 'head -c 20000 | sha256sum'
SENT=$(sed -n 's/^harness: input sha256 //p' "$WORK/client.log")
GOT=$(awk '{ print $1 }' "$WORK/out")
[ -n "$SENT" ] && [ "$SENT" = "$GOT" ] && pass "server's sha256 of the input matches" || fail "input: sent $SENT, server $GOT" "$WORK/client.log"

echo "== shell on a pty"
client "$FP" "$PASSWORD" shell
grep -q "SHELL_42" "$WORK/out" && pass "command output from the shell" || fail "shell output" "$WORK/out"
outcome | grep -q "state closed exit 5 " && pass "shell exit status 5" || fail "shell exit" "$WORK/client.log"

echo "== refusals"
client 0000000000000000000000000000000000000000000000000000000000000000 "$PASSWORD" exec true
outcome | grep -q "state failed .*host key" && pass "unknown host key refused" || fail "host key" "$WORK/client.log"
client "$FP" wrong-password exec true
outcome | grep -q "state failed" && pass "wrong password fails" || fail "wrong password" "$WORK/client.log"

echo "== a 3 KB banner, over PICO_USB_NCM_SSH_MAX_PACKET (2 KB)"
kill "$SSHD_PID"; sleep 0.5
banner 50
sshd_start
client "$FP" "$PASSWORD" exec true
outcome | grep -q "state failed .*packet length" && pass "refused cleanly: bad packet length" || fail "large banner" "$WORK/client.log"

echo "== sanitizers"
if grep -q "ERROR: AddressSanitizer\|runtime error" "$WORK"/client[0-9]*.log; then
    fail "sanitizer report" "$WORK/client.log"
else
    pass "no sanitizer reports"
fi

echo
echo "$PASSED passed, $FAILED failed"
[ "$FAILED" = 0 ]
