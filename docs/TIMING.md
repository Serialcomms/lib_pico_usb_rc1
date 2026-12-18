# Timing

How packets move on the bus within a 1 ms frame, and how the USB
interrupt hands work to the async workers of lib_pico_ipv4 and mass
storage. The design behind each class is in [DESIGN.md](DESIGN.md);
abbreviations are in the [glossary](GLOSSARY.md).

Contents:

1. [One full-speed frame](#1-one-full-speed-frame)
2. [CDC/NCM and the stack worker](#2-cdcncm-and-the-stack-worker)
3. [Mass storage and its worker](#3-mass-storage-and-its-worker)

The three contexts, each on the core that runs it:

| Context | Runs | Does |
|---|---|---|
| USB interrupt (`PICO_USB_IRQ_PRIORITY`) | on each buffer completion, and on SOF while a bulk IN endpoint is open on RP2040 | copies packets in and out of DPRAM, assembles and parses NTBs, packs the transmit queue into NTBs, runs BOT and SCSI |
| Async workers (lowest priority) | when marked pending, and on their timers | the stack: reads frames out of a received NTB, runs ARP/IP/TCP and every callback, queues replies. Mass storage: loads and writes back flash sectors |
| Thread code | otherwise | calls the stack under `async_context_acquire_lock_blocking()` |

lib_pico_ipv4 and mass storage each create their own
`async_context_threadsafe_background` by default, at the same priority, so
neither pre-empts the other. On one core a worker runs when the USB
interrupt returns and is pre-empted by the next one. With `USB_IRQ_CORE=1`
the USB interrupt and the workers run at the same time on different cores
and meet only at the rings and at `async_context_set_work_pending()`.

## 1. One full-speed frame

The host starts a frame every 1 ms with an SOF packet and fills the rest
with transactions. A 64 byte bulk transaction is 77 bytes on the wire,
616 bit times at 12 Mbit/s or 51.3 us, so at most 19 fit after the SOF
(USB 2.0 table 5-9):

```
us        0                         260                      516                      773                 978
          |                         |                        |                        |                   |
bus       S[01  [02  [03  [04  [05  [06  [07  [08  [09  [10  [11  [12  [13  [14  [15  [16  [17  [18  [19  ] S
irq            ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^    ^
RP2040                                                                                   |<----- E15 ------>|

          S   SOF: frame number, 35 bit times (2.9 us)
          [n  bulk transaction n, 51.3 us (5 characters); 19 end at 978 us, leaving 22 us,
              less than one more. Times above: the SOF, the starts of [06, [11 and [16, the end of [19
          ^   BUFF_STATUS: the USB interrupt retires the buffer and refills it
          E15 RP2040 only: an IN buffer armed from 800 us is held until the next SOF
```

One transaction, in bit times:

```
          0         35  42                                          589  596     616
          |  token   |gap|              DATA0 / DATA1                 |gap|   ACK   |
          | IN / OUT |   | SYNC  PID  ...... 64 bytes ......  CRC16  EOP|   |         |
          |   host   |   |   device for IN, host for OUT              |   | host for IN,
                                                                            device for OUT
```

What follows from it:

* **19 is a ceiling.** It assumes an idle bus with nothing else
  scheduled, and ignores bit stuffing. Other devices on the same root port,
  interrupt endpoints (the NCM notification, HID reports) and the host
  controller's own scheduling all take slots. 19 x 64 bytes a
  millisecond is 9728 kbit/s, the ceiling `ncm_iperf` reports against
  ([EXAMPLES.md](EXAMPLES.md)); the NTB headers and the library's work per
  packet take their share of that.
* **Double buffering buys one transaction time.** Each endpoint has two
  64 byte buffers. While the host moves one, the interrupt has about
  51 us to refill or drain the other before the next token finds it
  empty. A late refill costs the slot, not data: the controller NAKs and
  the host retries.
* **A NAK on OUT costs a whole slot.** Full speed has no PING, so the
  host sends all 64 bytes before it learns the device has no buffer. A
  device holding OUT packets (an NCM block still unread, an MSC write
  waiting for flash) therefore uses the bus while it waits; nothing is
  lost.
* **RP2040-E15** costs a streaming bulk IN endpoint the slots after
  800 us that a refill would have used, three or four per frame. Packets
  armed before 800 us still go. `PICO_USB_RP2040_E15_FIX` turns the
  workaround on, and it is on by default for RP2040; RP2350 does not have
  the erratum.

## 2. CDC/NCM and the stack worker

The NTB is the unit the driver works in; the frame boundary matters to it
only for the RP2040-E15 workaround. A 1514 byte Ethernet frame in an NTB is 1544 bytes,
24 full packets and one of 8 bytes, so it spans at least two USB frames.

### Receive

One full-size Ethernet frame from the host, answered by a TCP
ACK:

```
            SOF                              SOF                              SOF
USB frame   |<------------ frame n ------------->|<------------ frame n+1 ----------->|
Host OUT    | p0  p1  p2  ...  p18               | p19 ... p23  p24(8)  NAK NAK ...  |
USB irq     | c   c   c   ...  c                 | c   ... c    c+P+F                 |
Worker      |                                    |                      R..R  ACK     |
USB irq     |                                    |                            r  B W  |
Host IN     |                                    |                                 x |
            c  out_packet(): copy 64 bytes from DPRAM into rx_ntb
            P  short packet ends the transfer: validate NTH16/NDP16, publish
               datagram descriptors
            F  frames_available -> async_context_set_work_pending()
            R  service_worker(): usb_ncm_read_frame(), up to
               PICO_IPV4_FRAMES_PER_PASS a pass; the last read frees rx_ntb
               and resumes the held OUT packet (r)
            ACK  TCP builds the reply; usb_ncm_write_frame() queues it and
               requests service
            B  tx_in_ready(): pack the queue into an NTB
            W  usb_endpoint_write() into the free IN buffer(s)
            x  host reads the 2-packet NTB at its next IN token
```

From F until the last frame is read the host is NAKed, so a slow worker
slows the link and drops nothing. NTBs carrying several frames are read in
several worker passes if they exceed `PICO_IPV4_FRAMES_PER_PASS`; the worker
marks itself pending again rather than hold the core.

### By context

The same sequence, lane by context:

```mermaid
sequenceDiagram
    participant H as Host
    participant U as USB interrupt
    participant W as Stack worker
    H->>U: OUT 64 B packets (2 hardware buffers)
    U->>U: copy each into rx_ntb
    H->>U: short packet ends NTB
    U->>U: validate, publish descriptors
    U->>W: frames_available: set_work_pending
    H-->>U: further OUT NAKed (packet held)
    Note over W: runs when the USB interrupt returns<br/>(or now, on the other core)
    W->>U: usb_ncm_read_frame() x n
    W->>W: Ethernet, ARP, IP, TCP, callbacks
    W->>U: last read: usb_endpoint_out_resume()
    W->>U: usb_ncm_write_frame(): queue + request_service
    U->>U: tx_in_ready: pack queue into NTB
    U->>H: IN 64 B packets, ZLP if length is a multiple of 64
    H->>U: buffer done: tx_in_ready refills
    U->>W: tx_space_available: write_ready (only after a refusal)
```

### Transmit

A 2 KB queue of frames from the worker. Each completion frees an
IN buffer and `tx_in_ready()` refills it, so both hardware buffers stay
armed for the whole NTB; frames queued while the NTB is going out wait in
the ring and go in the next one. On RP2040 with
`PICO_USB_RP2040_E15_FIX` a buffer armed in the last 200 us of a frame is
held and armed at the next SOF:

```
            SOF                              SOF                              SOF
USB frame   |<------------ frame n ------------->|<------------ frame n+1 ----------->|
Worker      | Q Q Q                              |                                    |
USB irq     |  B W W  W  W  ...  W    (h)        |S  W  W  ...  W  W(z)  B W W ...    |
Host IN     |      x  x  x  ...  x               |   x  x  ...  x  x                  |
            Q  usb_ncm_write_frame(): frame into tx_queue, request_service
            B  tx_build_block(): as many queued frames as fit in one NTB
            W  arm a 64 byte IN buffer       x  host reads it (one IN token)
            h  E15: armed in the last 200 us, held     S  SOF releases it
            z  zero-length packet after an NTB that is a multiple of 64 bytes
```


## 3. Mass storage and its worker

BOT and SCSI run in the USB interrupt one 64 byte packet at a time. The
flash medium keeps one 4 KB sector in a RAM cache, so a WRITE(10) inside
the cached sector is a copy per packet and nothing more. Two things need
the worker: a packet for a sector that is not cached, and a write-back the
host waits for (SYNCHRONIZE CACHE, WRITE with FUA, an eject). Both are held
with the endpoint's flow control while the worker runs.

### A write that crosses into another sector

A 4 KB sector is 8 blocks or 64 packets. The first packet for the next
sector finds it uncached:

```
Host OUT    CBW  d   d   d  ...  d  | d  NAK NAK NAK ...  ...  NAK  d   d  ...  d
USB irq     C    w   w   w  ...  w  | B                             r   w  ...  w  S
MSC worker                          |    [ write back old sector ][L]R
Interrupts                          |    [ off, both cores        ]
Host IN                                                                           csw

            C    CBW checked, WRITE(10) starts the data phase
            w    write() copies 64 bytes into the sector cache, marks it dirty
            B    write() for an uncached sector returns USB_MSC_IO_BUSY: the
                 packet is held (the host is NAKed) and the worker marked pending
            [ ]  write back: flash_safe_execute(), then erase the sector if a
                 bit has to go from 0 to 1, and program each changed 256 byte page
            L    load: copy the new sector from XIP flash into the cache
            R    usb_endpoint_out_resume()
            r    the held packet is offered again and taken
            S    last data packet: CSW queued
```

The write-back is the slow part. On the W25Q16JV of a Pico a sector erase
is typically 45 ms and a page program 0.4 ms, so a fully rewritten sector
holds the host for around 50 ms; a sector that only needs bits cleared
skips the erase. `flash_safe_execute()` runs it with interrupts off on its
own core and the other core locked out, so the USB interrupt cannot run on
either core for that time. The controller NAKs on its own once both OUT
buffers are full: the held packet keeps one, and nothing drains the
other. A CDC port in the same device (as in
`examples/msc_flash`) stalls for the same 50 ms. The next sector with
nothing dirty in the cache needs only the load. A write-back that reads
back wrong here is reported on the host's next command, not this WRITE
(a deferred error, [DESIGN.md](DESIGN.md#the-flash-medium)).

### A write-back the host waits for

SYNCHRONIZE CACHE, a WRITE with FUA, and START STOP UNIT with eject all
hold their CSW until the cache is clean:

```
Host        CBW (SYNCHRONIZE CACHE)                                   IN -> csw
USB irq     C  F                                                Q  D  S
MSC worker        [ write back dirty sector, interrupts off  ]  P

            C    command parsed, no data phase
            F    enter_flush(): flush_requested, worker marked pending; the CSW waits
            P    report_flush(): flush_done, usb_endpoint_request_service(IN)
            Q    forced BUFF_STATUS: in_ready() in PHASE_FLUSH
            D    complete_flush(): a write error becomes CHECK CONDITION
            S    CSW sent
```

The host polls its IN endpoint for the CSW and is NAKed until S. With
nothing dirty the worker reports at once.

### Idle write-back

Every pass of the worker re-arms an at-time worker for
`PICO_USB_MSC_IDLE_FLUSH_MS` (200 ms) after the last write while the cache
is dirty. A host that stops writing has its last sector in flash 200 ms
later without asking. It is an alarm rather than an SOF count, so it
fires with the bus suspended too.

### By context

```mermaid
sequenceDiagram
    participant H as Host
    participant U as USB interrupt
    participant W as MSC worker
    H->>U: CBW WRITE(10)
    H->>U: OUT 64 B data packets
    U->>U: write(): copy into sector cache
    H->>U: packet for an uncached sector
    U->>U: write() returns BUSY, packet held
    U->>W: set_work_pending
    H-->>U: OUT NAKed (repeats)
    Note over W: write back old sector<br/>interrupts off on both cores
    W->>W: load new sector from XIP
    W->>U: usb_endpoint_out_resume()
    U->>U: held packet taken
    H->>U: remaining data packets
    U->>H: CSW
    Note over W: 200 ms after the last write:<br/>idle write-back (at-time worker)
```
