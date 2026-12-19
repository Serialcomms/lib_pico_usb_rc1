#!/bin/sh
#
# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# Compile every library source (lib_pico_usb's and lib_pico_ipv4's), and
# every example source, for both chips with clang's bare-metal ARM targets
# against the Pico SDK headers, with -Wall -Wextra. No linking: this catches
# type, prototype and warning problems when no arm-none-eabi-gcc is to hand.
# An example that reads USB_IRQ_CORE or a fixed address (DEVICE_IP_A ...)
# is compiled a second time with -DUSB_IRQ_CORE=1 and the address given, so
# that both sides of those #ifs are checked.
# Usage: test/syntax_check.sh [path-to-pico-sdk]
#
# The SDK's two CMake-generated headers (pico/config_autogen.h and
# pico/version.h) are stubbed in a scratch directory.
#
# ncm_sockets and lib_pico_ipv4's sockets layer need newlib's own headers
# (errno, fd_set, fcntl) rather than the stand-ins below. They are checked
# against the arm-none-eabi toolchain's newlib when that is installed (or
# NEWLIB_INCLUDE names its include directory) and skipped with a note when
# it is not.
#
# The telnet console, SSH client and server and the network examples need
# lib_pico_ipv4 (../lib_pico_ipv4). They are checked when it is present and
# skipped with a note when it is not, so that the frame layer can still be
# checked on its own.

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
LIB="$HERE/../lib_pico_usb"
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
SCRATCH=$(mktemp -d)

trap 'rm -rf "$SCRATCH"' EXIT

mkdir -p "$SCRATCH/pico" "$SCRATCH/libc/sys"

sdk_version() {
    grep "set(PICO_SDK_VERSION_$1 " "$SDK/pico_sdk_version.cmake" | sed 's/[^0-9]//g'
}

cat > "$SCRATCH/pico/version.h" <<EOF
#define PICO_SDK_VERSION_MAJOR $(sdk_version MAJOR)
#define PICO_SDK_VERSION_MINOR $(sdk_version MINOR)
#define PICO_SDK_VERSION_REVISION $(sdk_version REVISION)
#define PICO_SDK_VERSION_STRING "$(sdk_version MAJOR).$(sdk_version MINOR).$(sdk_version REVISION)"
EOF

# Minimal libc headers: clang's bare-metal target has no newlib here
cat > "$SCRATCH/libc/string.h" <<'EOF'
#pragma once
#include <stddef.h>
void *memset(void *, int, size_t); void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t); int memcmp(const void *, const void *, size_t);
size_t strlen(const char *); int strcmp(const char *, const char *); char *strcpy(char *, const char *);
EOF
cat > "$SCRATCH/libc/stdio.h" <<'EOF'
#pragma once
#include <stddef.h>
#include <stdarg.h>
typedef struct FILE FILE;
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int puts(const char *); int putchar(int); int getchar(void); int vprintf(const char *, va_list);
int snprintf(char *, size_t, const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);
extern FILE *stdout;
int fflush(FILE *); size_t fwrite(const void *, size_t, size_t, FILE *);
EOF
cat > "$SCRATCH/libc/stdlib.h" <<'EOF'
#pragma once
#include <stddef.h>
void *malloc(size_t); void *calloc(size_t, size_t); void free(void *); void abort(void); void exit(int);
EOF
cat > "$SCRATCH/libc/assert.h" <<'EOF'
#pragma once
#define assert(x) ((void) 0)
#define static_assert _Static_assert
EOF
cat > "$SCRATCH/libc/limits.h" <<'EOF'
#pragma once
#include_next <limits.h>
EOF
# The examples include build_version.h, which their CMakeLists.txt
# generates at build time from the git commit
cat > "$SCRATCH/build_version.h" <<'EOF'
#define BUILD_GIT_HASH "syntaxchk"
EOF

# clang's freestanding inttypes.h forwards to a C library that is not here
cat > "$SCRATCH/libc/inttypes.h" <<'EOF'
#pragma once
#include <stdint.h>
#define PRId8 "d"
#define PRIi8 "i"
#define PRIu8 "u"
#define PRIx8 "x"
#define PRIX8 "X"
#define PRId16 "d"
#define PRIi16 "i"
#define PRIu16 "u"
#define PRIx16 "x"
#define PRIX16 "X"
#define PRId32 "ld"
#define PRIi32 "li"
#define PRIu32 "lu"
#define PRIx32 "lx"
#define PRIX32 "lX"
#define PRId64 "lld"
#define PRIi64 "lli"
#define PRIu64 "llu"
#define PRIx64 "llx"
#define PRIX64 "llX"
#define PRIdPTR "d"
#define PRIuPTR "u"
#define PRIxPTR "x"
#define PRIXPTR "X"
#define PRIdMAX "lld"
#define PRIuMAX "llu"
EOF

cat > "$SCRATCH/libc/ctype.h" <<'EOF'
#pragma once
int isdigit(int); int isxdigit(int); int isspace(int); int isprint(int);
int isalpha(int); int isalnum(int); int isupper(int); int islower(int);
int toupper(int); int tolower(int);
EOF

cat > "$SCRATCH/libc/math.h" <<'EOF'
#pragma once
float sinf(float); float cosf(float);
EOF
cat > "$SCRATCH/libc/time.h" <<'EOF'
#pragma once
#include <stddef.h>
typedef long long time_t;
struct tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst; };
struct timespec { time_t tv_sec; long tv_nsec; };
size_t strftime(char *, size_t, const char *, const struct tm *);
EOF
cat > "$SCRATCH/libc/sys/time.h" <<'EOF'
#pragma once
#include <time.h>
struct timeval { time_t tv_sec; long tv_usec; };
EOF
cat > "$SCRATCH/libc/sys/types.h" <<'EOF'
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef int ssize_t;
EOF
cat > "$SCRATCH/libc/sys/cdefs.h" <<'EOF'
#pragma once
#define __CONCAT1(x, y) x##y
#define __CONCAT(x, y) __CONCAT1(x, y)
#define __STRING(x) #x
#define __always_inline inline __attribute__((__always_inline__))
#define __unused __attribute__((__unused__))
#define __noinline __attribute__((__noinline__))
#define __used __attribute__((__used__))
#define __packed __attribute__((__packed__))
#define __aligned(x) __attribute__((__aligned__(x)))
#define __weak __attribute__((weak))
#define __printflike(a, b) __attribute__((format(printf, a, b)))
EOF

# lib_pico_ipv4 sits beside lib_pico_usb
IPV4="$HERE/../lib_pico_ipv4"
IPV4_INCLUDES=""
TELNET_SOURCES=""

if [ -f "$IPV4/include/ipv4.h" ]; then
    IPV4_INCLUDES="-I$IPV4/include"
    TELNET_SOURCES="$LIB/telnet"
else
    echo "note: $IPV4 is missing, so the network sources are skipped."
fi

# The SSH client and server also need mbedTLS, an SDK submodule, built with
# lib_pico_usb/ssh/mbedtls_config.h through the SDK's pico_mbedtls_config.h,
# as lib_pico_usb/CMakeLists.txt sets up pico_usb_ncm_ssh_crypto.
MBEDTLS="$SDK/lib/mbedtls"
SSH_SOURCES=""
SSH_FLAGS=""

if [ -n "$IPV4_INCLUDES" ] && [ -f "$MBEDTLS/include/mbedtls/mbedtls_config.h" ]; then
    SSH_SOURCES="$LIB/ssh $LIB/sshd"
    SSH_FLAGS="-isystem $MBEDTLS/include -I$LIB/ssh -I$LIB/sshd"
    SSH_FLAGS="$SSH_FLAGS -DMBEDTLS_CONFIG_FILE=\"pico_mbedtls_config.h\""
else
    echo "note: lib_pico_ipv4 or $MBEDTLS is missing, so the SSH client and server are skipped."
    echo "      git -C $SDK submodule update --init lib/mbedtls"
fi

# newlib's include directory: the one in arm-none-eabi-gcc's search list
# that has sys/select.h
find_newlib() {
    if [ -n "${NEWLIB_INCLUDE:-}" ]; then
        echo "$NEWLIB_INCLUDE"
        return
    fi
    command -v arm-none-eabi-gcc >/dev/null || return 0
    arm-none-eabi-gcc -xc -E -v /dev/null 2>&1 |
        sed -n '/#include <...>/,/End of search list/p' |
        while read -r dir; do
            if [ -f "$dir/sys/select.h" ]; then
                echo "$dir"
                break
            fi
        done
}

NEWLIB=$(find_newlib)

if [ -n "$IPV4_INCLUDES" ] && [ -z "$NEWLIB" ]; then
    echo "note: newlib's headers were not found, so ncm_sockets and lib_pico_ipv4's sockets are skipped."
    echo "      Install arm-none-eabi-gcc, or set NEWLIB_INCLUDE."
fi

# The scratch headers, then a C library: the stand-ins, or newlib if the
# second argument is "newlib"
common_includes() {
    chip=$1
    printf -- "-I%s " "$SCRATCH"
    if [ "$2" = newlib ]; then
        printf -- "-isystem %s " "$NEWLIB"
    else
        printf -- "-I%s " "$SCRATCH/libc"
    fi
    printf -- "-I%s " "$SDK/src/boards/include" "$LIB/include" "$LIB/core"
    for d in "$SDK"/src/common/*/include "$SDK"/src/rp2_common/*/include "$SDK"/src/rp2_common/pico_fix/*/include "$SDK"/src/$chip/*/include; do
        printf -- "-I%s " "$d"
    done
    printf -- "%s " $IPV4_INCLUDES
}

# check_example <source> [flags]: one example source, with what the
# example loop in check_chip() has set up ($example_defines, $libc)
check_example() {
    src=$1
    shift
    clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
        -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
        -Wno-unused-parameter \
        -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 "$@" \
        -DPICO_BOARD="\"$board\"" $defines $example_defines \
        $(common_includes "$chip" "$libc") "$src"
}

check_chip() {
    chip=$1
    board=$2
    target=$3
    cpu=$4
    defines=$5

    printf '#include "boards/%s.h"\n#include "cmsis/rename_exceptions.h"\n' "$board" > "$SCRATCH/pico/config_autogen.h"

    echo "== $chip ($board, $cpu)"
    failed=0
    for src in "$LIB"/core/*.c "$LIB"/cdc/*.c "$LIB"/hid/*.c "$LIB"/ncm/*.c "$LIB"/msc/*.c "$LIB"/multicore/*.c \
               ${TELNET_SOURCES:+"$TELNET_SOURCES"/*.c}; do
        [ -f "$src" ] || continue
        if ! clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
                -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wconversion \
                -Wno-unused-parameter -Wno-sign-conversion \
                -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 $defines \
                $(common_includes "$chip") "$src"; then
            failed=1
        fi
    done

    for src in $(for d in $SSH_SOURCES; do echo "$d"/*.c; done); do
        [ -f "$src" ] || continue
        if ! clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
                -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wconversion \
                -Wno-unused-parameter -Wno-sign-conversion \
                -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 $defines $SSH_FLAGS \
                $(common_includes "$chip") "$src"; then
            failed=1
        fi
    done

    # lib_pico_ipv4: every source, with the include directories its
    # CMakeLists.txt gives each part; the sockets layer against newlib
    if [ -n "$IPV4_INCLUDES" ]; then
        for src in "$IPV4"/*/*.c; do
            libc=""
            ipv4_defines="-I$IPV4/core -I$IPV4/dns"
            case "$src" in
                */sockets/*.c)
                    [ -n "$NEWLIB" ] || continue
                    libc=newlib
                    ipv4_defines="$ipv4_defines -I$IPV4/sockets"
                    ;;
            esac
            if ! clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
                    -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wconversion \
                    -Wno-unused-parameter -Wno-sign-conversion \
                    -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 $defines $ipv4_defines \
                    $(common_includes "$chip" "$libc") "$src"; then
                failed=1
            fi
        done
    fi

    # The examples, which are what anyone reads first: -Wconversion is left
    # off for these, since they are written for clarity over strictness.
    #
    # Every .c in an example, not only main.c: examples/ncm_http keeps its
    # HTTP logic in http_server.c so that test/host/run.sh can call it, and a
    # file that only the host build ever compiled would be checked for x86-64
    # and never for either target.
    for src in "$HERE"/../examples/*/*.c; do
        [ -f "$src" ] || continue

        # The network examples cannot be checked without lib_pico_ipv4's
        # headers, and some have to be given the definitions their
        # CMakeLists.txt passes, or they fail on macros that are genuinely
        # absent - which says nothing about the example.
        example_defines=""
        libc=""

        case "$src" in
            */ncm_ntp/*.c)
                [ -n "$IPV4_INCLUDES" ] || continue
                ;;
            */ncm_http/*.c)
                [ -n "$IPV4_INCLUDES" ] || continue
                example_defines="-I$HERE/../examples/ncm_http"
                example_defines="$example_defines -DHTTP_PORT=80 -DHTTP_REFRESH_SECONDS=5"
                example_defines="$example_defines -DHTTP_MAX_CONNECTIONS=3 -DHTTP_BODY_MAX=3584"
                example_defines="$example_defines -DHTTP_TEMPERATURE=1 -DHTTP_MDNS=1 -DHTTP_MDNS_NAME=\"rp2350\""
                ;;
            # ncm_sockets is given newlib, lib_pico_ipv4's POSIX headers
            # and what its CMakeLists.txt passes
            */ncm_sockets/*.c)
                [ -n "$IPV4_INCLUDES" ] && [ -n "$NEWLIB" ] || continue
                libc=newlib
                example_defines="-I$IPV4/posix -I$IPV4/sockets -I$HERE/../examples/common"
                example_defines="$example_defines -DPICO_USB_MAX_CLASS_INSTANCES=1"
                example_defines="$example_defines -DPICO_IPV4_TCP_CONNECTIONS=3 -DDEVICE_HOSTNAME=\"pico-ipv4\""
                ;;
            */ncm_webpage/*.c)
                [ -n "$IPV4_INCLUDES" ] || continue
                example_defines="-I$HERE/../examples/ncm_webpage -I$HERE/../examples/common"
                example_defines="$example_defines -DDEVICE_HOSTNAME=\"pico-ipv4\" -DNTP_SERVER_NAME=\"pool.ntp.org\""
                ;;
            */common/*.c)
                example_defines="-I$HERE/../examples/common"
                ;;
            */ncm_iperf/*.c)
                [ -n "$IPV4_INCLUDES" ] || continue
                example_defines="-I$HERE/../examples/ncm_iperf"
                example_defines="$example_defines -DIPERF_TEMPERATURE=1"
                ;;
            */ssh_client/*.c)
                [ -n "$SSH_SOURCES" ] || continue
                ;;
            # ssh_server is given what its CMakeLists.txt passes
            */ssh_server/*.c)
                [ -n "$SSH_SOURCES" ] || continue
                example_defines="-DSSH_SERVER_MDNS=1 -DMDNS_NAME=\"rp2350\""
                example_defines="$example_defines -DSSH_USER=\"pico\" -DSSH_PASSWORD_SHA256=0x01,0x02"
                example_defines="$example_defines -DUF2_VERSION=\"V01\" -DDEVICE_VERSION=0x0100"
                ;;
            # msc_disk and msc_flash are given what their CMakeLists.txt pass
            */msc_disk/*.c)
                example_defines="-DDEVICE_VERSION=0x0100 -DPICO_USB_MAX_CLASS_INSTANCES=1"
                ;;
            */msc_flash/*.c)
                example_defines="-DUF2_VERSION=\"V01\" -DDEVICE_VERSION=0x0100"
                example_defines="$example_defines -DPICO_USB_MAX_CLASS_INSTANCES=2"
                ;;
        esac
        check_example "$src" -DUSB_IRQ_CORE=0 || failed=1

        # The other side: the USB interrupt on core 1 (with
        # pico_usb_multicore, as CMakeLists.txt links it) and a fixed
        # address, as CMakeLists.txt passes -DDEVICE_IP=192.168.7.2
        # -DDEVICE_GATEWAY=192.168.7.1, together in one compile
        if grep -q "USB_IRQ_CORE\|DEVICE_IP_A" "$src"; then
            check_example "$src" -DUSB_IRQ_CORE=1 -I"$LIB/multicore" \
                -DDEVICE_IP_A=192 -DDEVICE_IP_B=168 -DDEVICE_IP_C=7 -DDEVICE_IP_D=2 \
                -DDEVICE_GATEWAY_A=192 -DDEVICE_GATEWAY_B=168 -DDEVICE_GATEWAY_C=7 -DDEVICE_GATEWAY_D=1 \
                || failed=1
        fi
    done

    # ncm_http again with the SSH console, the other side of its #if
    if [ -n "$SSH_SOURCES" ]; then
        if ! clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
                -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
                -Wno-unused-parameter \
                -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 -DUSB_IRQ_CORE=0 \
                -DPICO_BOARD="\"$board\"" $defines \
                -I"$HERE/../examples/ncm_http" -DHTTP_PORT=80 -DHTTP_REFRESH_SECONDS=5 \
                -DHTTP_MAX_CONNECTIONS=3 -DHTTP_BODY_MAX=3584 -DHTTP_TEMPERATURE=1 \
                -DHTTP_CONSOLE_SSH=1 -DHTTP_SSH_USER=\"pico\" -DHTTP_SSH_PASSWORD_SHA256=0x01,0x02 \
                $(common_includes "$chip") "$HERE/../examples/ncm_http/main.c"; then
            failed=1
        fi
    fi

    return $failed
}

status=0
check_chip rp2040 pico armv6m-none-eabi cortex-m0plus "-DPICO_RP2040=1 -DLIB_PICO_FIX_RP2040_USB_DEVICE_ENUMERATION=1 -DPICO_RP2040_B0_SUPPORTED=1 -DPICO_RP2040_B1_SUPPORTED=1" || status=1
check_chip rp2350 pico2 armv8m.main-none-eabi cortex-m33 "-DPICO_RP2350=1 -DPICO_RP2350A=1" || status=1

# memcpy() / memset() must never touch the USB DPRAM: on RP2350 they can
# make unaligned accesses there, which fault. Use usb_dpram_write() / _read().
echo "== DPRAM access"
if grep -nE "mem(cpy|set|move)\([^;]*(usb_dpram|ep0_buf|dpram_for)" "$LIB"/core/*.c "$LIB"/cdc/*.c "$LIB"/hid/*.c "$LIB"/ncm/*.c "$LIB"/multicore/*.c; then
    echo "memcpy/memset on USB DPRAM found (above): use usb_dpram_write() / usb_dpram_read()"
    status=1
fi

if [ $status -eq 0 ]; then
    echo "syntax check passed"
fi
exit $status
