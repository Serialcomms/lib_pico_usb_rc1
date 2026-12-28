# Testing

Five checks run without a board, from the repository root:

```sh
test/syntax_check.sh ~/pico-sdk     # clang, Cortex-M0+ and Cortex-M33, -Wall -Wextra
test/host/run.sh ~/pico-sdk         # PC build with a simulated controller
sudo test/sshd/run.sh ~/pico-sdk    # the SSH server against real SSH clients
sudo test/ssh/run.sh ~/pico-sdk     # the SSH client against OpenSSH's sshd
sudo test/iperf/run.sh              # ncm_iperf's endpoint against iperf 2
```

`syntax_check.sh` checks lib_pico_ipv4's own sources, the telnet console,
the SSH client and server and the network examples against the headers in
`lib_pico_ipv4/`; the SSH
sources also need the SDK's mbedTLS submodule. `test/sshd` carries a
host-test async context (`async_context_fake.c` and its headers), taken
from lib_pico_ipv4's own test suite; `test/iperf` uses the same files.

The host tests cover the USB layer, the telnet console's helpers and
`ncm_http`'s HTTP logic. The IP stack's own host test suite, which its
conformance documents cite, is not part of this repository; `test/sshd`,
`test/ssh` and `test/iperf` run the stack's core and TCP against real
peers.

The host tests use the default compile-time options, except
`PICO_USB_MSC_RECONNECT_MS=1000`, and build once; test other non-default
configurations separately:

```sh
CC='cc -DPICO_USB_NCM_NTB_IN_SIZE=4096 -DPICO_USB_NCM_NTB_OUT_SIZE=4096' \
    test/host/run.sh ~/pico-sdk
```

On a board, rule out the USB hub first: see [USB_HUBS.md](USB_HUBS.md).

## Syntax check

`syntax_check.sh` compiles every source of both libraries (lib_pico_usb
and lib_pico_ipv4) and every example source for both chips, and fails on
`memcpy()` into USB DPRAM. An example that reads `USB_IRQ_CORE` or a fixed
address (`DEVICE_IP_A` ...) is compiled again with `USB_IRQ_CORE=1` and an
address given, so both sides of those `#if`s are checked. It uses small
stand-ins for the C library, except for `ncm_sockets` and lib_pico_ipv4's
sockets layer, which need newlib's own headers: they are checked against
the arm-none-eabi toolchain's newlib, or the directory `NEWLIB_INCLUDE`
names, and skipped with a note when neither is found. It once caught a `%` in a
CSS string passed as a `printf` format in `ncm_http`, which gcc built
silently.

## Host tests

`test/host/test_main.c` builds the core and class drivers with the system
compiler against a model of the controller's registers and DPRAM, then acts
as the host.

* **Core, CDC, HID:** bus reset; every standard request Windows, macOS and
  Linux send during enumeration; string descriptors and zero-length-packet
  edge cases; STALL of unsupported requests; endpoint halt; HID GET/SET_REPORT
  and IDLE; CDC line coding, control lines, break and SERIAL_STATE; bulk
  transfer through both buffers with data toggle checks; receive flow
  control; zero-length OUT; Microsoft OS descriptors; suspend/resume, a
  bus reset ending a suspend, remote wakeup and its 5 ms rule; CLEAR_FEATURE
  on an endpoint that was not halted; CDC not connected while suspended;
  a CDC receive buffer smaller than a packet; disconnect before init;
  re-enumeration.
* **NCM:** alone and composite with CDC and HID; `GET_NTB_PARAMETERS`;
  alternate settings; NTB transmit of one frame, several aggregated, an
  exact-MTU frame and an exact multiple of 64 bytes; NTB receive of valid
  blocks and about thirty malformed ones; flow control with nothing lost;
  bus reset and suspend/resume during traffic.
* **Packet filter:** nothing filtered until `SET_ETHERNET_PACKET_FILTER`,
  each of the five bits honoured, filter forgotten on reconfiguration.
* **Telnet console:** the input ring, the IAC filter and option
  negotiation (RFC 1143, including a DONT refusing the device's offer).
* **Mass storage:** enumeration and GET_MAX_LUN; INQUIRY (with the
  allocation length and the serial number page), READ CAPACITY, READ
  FORMAT CAPACITIES, MODE SENSE(6) and (10); READ and WRITE round trips;
  the thirteen cases of BOT 6.7, each through to its CSW and residue; an
  invalid CBW held halted through CLEAR_FEATURE until the class reset;
  unknown command, LBA out of range, wrong LUN, read error part-way
  through, write protect; a medium that holds packets busy; UNIT
  ATTENTION on insertion, once; host and application eject, PREVENT
  ALLOW; write protect switched at run time, reported once per change.
* **Mass storage, orderly disconnect** (the host played during the wait):
  a WRITE in progress finishes and lands in flash before the reboot; new
  commands are refused NOT READY; a host that stops mid-command delays it
  to the timeout, with an earlier write already in flash at the first
  millisecond; the disk works after reconnecting.
* **Mass storage, after a host power-off** (START STOP UNIT, then a
  suspend that does not end): the pull-up drops after the wait, the disk
  is put back, the pull-up returns after the gap and the device
  enumerates; nothing happens for a suspend with no stop before it, one
  too long after the stop, or one the host resumes from.
* **Async context** (a poll-style context on simulated time,
  `async_context_fake.c`, behind a stub of the SDK header): the USB
  interrupt marks the worker pending; idle write-back on the timer, also
  with the bus suspended, and after a write to a sector already written
  back; a context passed in is used and the default left alone; init fails
  without one.
* **Flash disk** (on RAM with NOR rules, `msc_flash_fake.c`): FAT12 format
  of a blank disk and not of a used one; refusal of a disk over the
  program; write-back skipped when unchanged, programmed without erase,
  erased otherwise; reads served from the cache; switching sectors; idle
  write-back; FUA; a program failure and a refused lockout reported by
  SYNCHRONIZE CACHE, the refused lockout keeping the data for the next
  try; write-back before an orderly reboot; format after
  eject; no erase or program outside the lockout.
* **ncm_http's `http_server.c`:** requests split at every byte; bare LF and
  CRLF; query strings; 404, `HEAD` and 405; over-long paths rejected rather
  than truncated; a client that never finishes its headers; responses
  handed out in pieces across the header/body seam; refused writes; page
  truncation; finite connection slots returned when a client vanishes.

Not covered, since the simulator has no TCP peer: `ncm_http`'s TCP side
and the telnet TCP side (`usb_ncm_telnet.c`). Both are tested on hardware
instead, on lib_pico_ipv4 on Ubuntu (Tiny 2350). The SSH server and client
have their own tests, below. Also not covered: the RP2040-E15 workaround (the
harness builds without `PICO_RP2040`) and the double-buffered OUT resync
(the simulated controller always fills buffers in turn). On hardware,
`out_buffer_resyncs` and `buffer_rearms` in `usb_device_get_stats()` should
stay 0.

Everything runs clean under AddressSanitizer and UBSan, which is the real
check behind the malformed-block and truncation cases.

The mass storage and flash disk tests were checked the same way: thirty-eight
faults, from a halt that discards queued data to a sector switch that
drops the cache, each caught (one by AddressSanitizer rather than a
check). The FAT12 layout was also checked outside the suite: images
formatted at 64 KB, 512 KB, 1, 4 and 8 MB pass `fsck.fat -n`, and mtools
copies a file onto each.

Every HTTP server test has been seen to fail: faults were introduced into
`http_server.c` one at a time and the suite run against each. That found
three tests that passed against broken code and one that crashed the suite.
A test never seen to fail is not evidence.

## SSH server against real clients

`test/sshd/run.sh` builds the server's sources, lib_pico_ipv4's core and
TCP, and mbedTLS (with the library's own `mbedtls_config.h`) for the PC,
and runs them on a Linux TAP interface (192.168.77.2) in place of the USB
link (the TAP interface is removed at the end, and on Ctrl-C). The
host-test async context in `test/sshd`, moved on by the wall clock,
stands in for the SDK's, and a file for the key's flash sector. OpenSSH's `ssh`, and PuTTY's
`plink` when installed, then log in for real. Needs root (the TAP
interface), `expect` and `sshpass`.

It checks: the host key created on first start and the same key loaded
after a restart, with `StrictHostKeyChecking=yes`; the fingerprint the
client records against the server's own; password login and echo; 400
lines of output through the 4 KB ring and the client's window; 3000 bytes
of input through the 256-byte window; output and a line of input through
the stdio binding alone, with no `usb_ncm_sshd_poll()` while they move;
the `@libssh.org` key exchange name
and strict KEX; three wrong passwords disconnecting, each delayed (at
least 1.3 s, timed in milliseconds, for three 0.5 s delays); a
second connection refused while one is open; a silent client dropped at
the login grace time; a logout from the device side ending with exit
status 0; no protocol errors; random generator reseeds made every 16
requests, all from `usb_ncm_sshd_poll()` and none from a write or the
stdio binding (counted through `--wrap=mbedtls_entropy_func`);
AddressSanitizer and UBSan clean.
The run uses shorter limits than the defaults (5 s grace, 0.5 s per
failure, a reseed every 16 rather than 4096 requests). All 24 checks pass against OpenSSH. `build.sh` keeps the
mbedTLS library it builds in `$TMPDIR` and builds it again when
`mbedtls_config.h`, the SDK or the compiler changes.

Not covered there: the flash storage (`sshd_storage_flash.c`), the
console lock between cores, and the time the elliptic-curve
operations take on the chips.

## SSH client against OpenSSH's sshd

`test/ssh/run.sh` builds the client's source with the same pieces as
`test/sshd` (its stubs, async context and mbedTLS library) and runs it on
a TAP interface (192.168.77.2) against OpenSSH's `sshd` on the host side
(192.168.77.1, port 2222), started with its own configuration: password
login only, ECDSA, RSA and Ed25519 host keys (the client trusts the ECDSA
one; the server announces all three after login) and a banner of about
1.2 KB. A user `picossh` is created for the run and removed at the end.
Needs root and `openssh-server`.

It checks: a command's output and exit status; 168 KB of output
(`seq 1 30000`) received intact through the 4 KB window; 20000 bytes of
input, compared by the server's `sha256sum`; a shell on a pty, its output
and exit status; an unknown host key and a wrong password refused; a 3 KB
banner, over `PICO_USB_NCM_SSH_MAX_PACKET`, refused cleanly; AddressSanitizer
and UBSan clean. All 11 checks pass against OpenSSH 9.6.

## iPerf endpoint against iperf 2

`test/iperf/run.sh` builds `examples/ncm_iperf/iperf.c` with lib_pico_ipv4's
core and TCP for the PC and runs it on a TAP interface (192.168.78.2),
on the same async context as `test/sshd`. The real `iperf` (version 2)
then runs tests against it. Needs root, iproute2, `iperf` and `nc`.

It checks: a test host to device, with nothing sent back unasked; `-r`
and `-d`, the device's test back to the host in turn and at the same
time; `-n 300K -r`, the same byte count sent back; a test back to a host
that is not listening, reported as not connected; and a link that takes
one frame per pass with an eight-segment send buffer, where frames are
refused and none is retransmitted, in one direction and in both.
AddressSanitizer and UBSan clean. All 18 checks pass.

The rates it prints are the PC's, not a board's. Not covered: the client
mode (`iperf_client_start()`), the console and the USB link.
