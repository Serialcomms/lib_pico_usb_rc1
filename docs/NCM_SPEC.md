# CDC-NCM: what the specification offers, and what this library uses

A reading of the USB-IF Network Control Model specification, set against what
`lib_pico_usb` actually implements. Kept here because the spec is awkward to
obtain (see sourcing below) and because the useful question when reading it
is never "what does NCM do" but "which of this do we implement, which have we
declined, and why".

Sections 1 to 5 are the specification. Section 6 is the audit of this library
against it, and is the part to keep current when the code changes; section 7
audits the February 2026 errata.

---

## 1. Sourcing, and which document this is

The CDC 1.2 bundle and NCM 1.0 are distributed only as ZIP archives behind an
adopters click-through. What is served directly as a PDF is
**`NCM11.pdf`** — *Universal Serial Bus Communications Class Subclass
Specifications for Network Control Model Devices*, Revision 1.1 — and that is
the document this summary was taken from. It contains both the 1.0 baseline
and the 1.1 extensions, so nothing is missing for our purposes.

**`NCM11_20260205.zip` (February 2026) has since been obtained and
reviewed** — §7 below is the result, and it supersedes the caveat that used
to sit here. In short: the February 2026 release is Revision 1.1 Errata 1,
the May 2025 text with eight errata merged in, and nothing in it changes a
line of this library. The archive also carries the revision's own redline
document and an mDNS TCP keep-alive supplemental that the PDF alone does
not mention.

---

## 2. What NCM provides over ECM

* **Aggregation.** NCM packs several Ethernet frames into one *NCM Transfer
  Block* (NTB). ECM carries one frame per transfer.
* **Alignment control.** A function can state the datagram alignment it
  prefers, so the host lays frames out where the device wants them and the
  device need not copy on receive.
* **Speed.** ECM targets full speed and scales poorly; NCM is written for
  high-speed links.

The aggregation is the reason this library uses NCM. One USB transfer per
Ethernet frame is a per-transfer cost the RP2040 cannot afford at any useful
frame rate.

---

## 3. Identity and descriptors

* **Subclass 0Dh.** Protocol **00h** (no encapsulated commands) or **FEh**
  (external command set).
* **Required descriptors:** CDC Header, Union, the ECM Ethernet Networking
  descriptor, and the **NCM Functional Descriptor** (subtype **1Ah**).
* **`bmNetworkCapabilities`**, one bit per optional capability:

  | Bit | Meaning |
  |---|---|
  | D7 | NCM 1.1 extensions |
  | D5 | 8-byte Get/SetNtbInputSize |
  | D4 | Get/SetCrcMode |
  | D3 | Get/SetMaxDatagramSize |
  | D2 | Encapsulated command/response |
  | D1 | Get/SetNetAddress |
  | D0 | SetEthernetPacketFilter |

* **Alternate settings.** The data interface's **alt 0 disables the bulk
  endpoints** and is the initial state; **alt 1 enables them**. Selecting alt
  0 resets the function and restarts NTB sequence numbers at zero.

That last sentence is the one that cost a day of hardware debugging; see
§6.4.

---

## 4. NTB framing (NCM 1.0)

An NTB begins with a transfer header (NTH), then carries one or more datagram
pointer tables (NDPs) and the frames themselves, in any order after the
header. One format is in use at a time, the same for IN and OUT, chosen by
the host.

* **NTH16** — signature `"NCMH"`, 12 bytes, 16-bit sequence number and block
  length, `wNdpIndex` a multiple of 4.
  **NTH32** — signature `"ncmh"`, 16 bytes, 32-bit block length.
* **NDP16** — signature `"NCM0"` or `"NCM1"`; the trailing digit says whether
  each datagram carries an appended CRC-32. Entries are 16-bit index/length
  pairs (8-byte pairs for NDP32), and **every NDP ends with a null entry**.
* **Alignment** is a divisor/remainder pair: each datagram's payload offset
  mod `wNdpIn/OutDivisor` must equal the matching `PayloadRemainder`. Used
  either for cache-line alignment or for fixed-size receive buffers.
* **Sizing.** OUT is bounded by the maximum the device reports; IN is set by
  the host with `SetNtbInputSize`. Per-datagram size is negotiated with
  `SetMaxDatagramSize` against `wMaxSegmentSize`.
* **All functions must support 16-bit NTBs.** 32-bit is optional.

---

## 5. Control requests and notifications

NCM-specific class request codes:

| Code | Request | Code | Request |
|---|---|---|---|
| 80h | GET_NTB_PARAMETERS | 86h | SET_NTB_INPUT_SIZE |
| 81h | GET_NET_ADDRESS | 87h | GET_MAX_DATAGRAM_SIZE |
| 82h | SET_NET_ADDRESS | 88h | SET_MAX_DATAGRAM_SIZE |
| 83h | GET_NTB_FORMAT | 89h | GET_CRC_MODE |
| 84h | SET_NTB_FORMAT | 8Ah | SET_CRC_MODE |
| 85h | GET_NTB_INPUT_SIZE | | |

NCM 1.1 adds GET/SET_EXTENDED_CAPABILITY_MODE **8Bh/8Ch**,
GET_EXTENDED_CAPABILITIES **8Dh**, and GET/SET_EXTENDED_FEATURE **8Eh/8Fh**.

Notifications: NETWORK_CONNECTION **00h**, RESPONSE_AVAILABLE **01h**,
CONNECTION_SPEED_CHANGE **2Ah**, and UNIFIED_MEDIUM_STATE **2Bh** in 1.1.

### NCM 1.1 extensions

1.1 replaces NTB16/NTB32 with the **Extended NTB (NTBX)**, 32-bit only, so
there is a single header type. NTHX is 16 bytes, signature `"ncmx"`. Each
NDPX is a 28-byte header — `"ncxt"` transmit, `"ncxr"` receive — pointing at
exactly one frame and linking to the next, with 16 bytes of meta-info per
datagram.

That meta-info is where the offloads live: transmit request bits for L2 FCS,
L3/L4 checksum insertion, VLAN insertion and Large Send Offload, plus MSS and
L2/L3/L4 lengths; receive status bits for FCS stripping, checksum
verification, VLAN stripping and Large Receive Offload, with separate error
bits and a 32-bit RSS hash.

Feature selectors, negotiated with Get/SetExtendedFeature:

| Selector | Feature |
|---|---|
| 01h | Medium Handling — type, speed, parameters; Ethernet reports EEE, 802.3x pause, 10 Mbps to 400 Gbps. Notification support mandatory |
| 02h | Function Wake — media connect/disconnect, magic packet, pattern filter, any packet, TCP/UDP port, mDNS responder |
| 03h | Presence Offloads — ARP, IPv6 NS, mDNS responder |
| 04h | Transmit Offloads — checksum, segmentation, VLAN insertion |
| 05h | Receive Offloads — checksum verification, coalescing, VLAN stripping, RSS with a 40-byte Toeplitz key, store-bad-packets |

`UnifiedMediumNotification` replaces NetworkConnection and
ConnectionSpeedChange in 1.1 mode.

**One trap worth flagging.** `bcdNcmVersion` stays at **0x0100** even on a
1.1 function, for legacy driver compatibility, so 1.1 support is signalled
**only** by `bmNetworkCapabilities` D7. A device's descriptors read casually
will look like 1.0 whatever it supports.

---

## 6. What this library implements

### 6.1 Declared capabilities

`bmNetworkCapabilities` is **`USB_NCM_CAP_ETHERNET_PACKET_FILTER`** (D0) and
nothing else. Get/SetNetAddress, Get/SetMaxDatagramSize, Get/SetCrcMode and
the 8-byte SetNtbInputSize are all optional and all absent, so a host must
not issue them — and if one does, the request stalls, which is the specified
answer.

`bcdNcmVersion` is 1.0 and D7 is clear: **no 1.1 extensions**, which is
honest rather than a limitation to apologise for. Every offload in §5 assumes
hardware that can checksum, segment or hash in silicon. An RP2040 doing it in
software would be slower than letting the IP stack do the same work, and the
negotiation alone is more code than the whole NTB path.

### 6.2 Requests handled

| Request | Behaviour |
|---|---|
| GET_NTB_PARAMETERS 80h | Answered from the table in §6.3 |
| SET_ETHERNET_PACKET_FILTER 43h | Accepted; the bits are recorded and, with `PICO_USB_NCM_HOST_PACKET_FILTER`, enforced |
| GET/SET_NTB_INPUT_SIZE 85h/86h | Answered; the 4-byte form only |
| GET/SET_NTB_FORMAT 83h/84h | Answered for NTB-16; **SET_NTB_FORMAT(NTB-32) stalls**, which is the specified way to decline it |
| everything else | Stalls, matching what `bmNetworkCapabilities` declares |

### 6.3 NTB parameters we report

| Field | Value |
|---|---|
| `bmNtbFormatsSupported` | 16-bit only |
| `dwNtbInMaxSize` | `PICO_USB_NCM_NTB_IN_SIZE` |
| `dwNtbOutMaxSize` | `PICO_USB_NCM_NTB_OUT_SIZE` |
| `wNdpInDivisor`, `wNdpInAlignment` | 4 (`USB_NCM_ALIGNMENT`) |
| `wNdpOutDivisor`, `wNdpOutAlignment` | 4 |
| `wNdpIn/OutPayloadRemainder` | 0 |
| `wNtbOutMaxDatagrams` | `PICO_USB_NCM_MAX_DATAGRAMS_OUT`, 8 |

Four-byte alignment because that is what the Cortex-M cores want for the
32-bit loads the receive path does, and `wNdpIn/OutPayloadRemainder` of zero
because there is no header this device needs to land at an offset.

The NTB sizes are per-example: 2048 each way in `ncm_ntp`, 4096 in
`ncm_http`, and in `ncm_iperf` 8192 in and 4096 out. They are the main cost
in RAM, and they are widely described as the main lever on throughput.

**That second claim is not yet evidence.** It follows from how NCM works:
a block too small to hold two frames and their headers cannot aggregate at
all, so it degenerates to ECM's one frame per transfer, and `ncm_ntp`'s
2048 against a 1514-byte MTU is in exactly that position. What does not
follow is how much the figure improves above that threshold, or where it
stops improving. `examples/ncm_iperf` exists to find out and takes the
sizes as build options for sweeping:

```
cmake -DIPERF_NCM_NTB_IN_SIZE=2048 -DIPERF_NCM_NTB_OUT_SIZE=2048 ...   # the NCM minimum; cannot aggregate
cmake -DIPERF_NCM_NTB_IN_SIZE=4096 -DIPERF_NCM_NTB_OUT_SIZE=4096 ...   # two frames and headers
cmake -DIPERF_NCM_NTB_IN_SIZE=8192 -DIPERF_NCM_NTB_OUT_SIZE=8192 ...   # four
```

**The figures below were measured before the move to lib_pico_ipv4**, on
the previous TCP stack, and need re-measuring. They are kept for the NCM conclusions,
which do not depend on the TCP stack. lib_pico_ipv4's own measurements on
the same board and host, taken with the stack's simpler iPerf endpoint
during its development (library-default NTBs of 2048, transmit queue 2048,
send buffer 5840), are 7110 kbit/s host to device and 7910 device to host.

**On the transmit path, aggregation turned out to be impossible rather
than unmeasured.** `PICO_USB_NCM_TX_QUEUE_SIZE` defaults to 2048 bytes,
one MTU frame plus its length header is 1,516, and the interrupt packs
whatever is queued into an NTB - so with a single frame ever queued, a
single datagram is all a block can carry, whatever `dwNtbInMaxSize` says.
A device-to-host test refused 6,126 of about 6,134 frames for this reason.
So this device could put up to 8 datagrams (`PICO_USB_NCM_MAX_DATAGRAMS_IN`)
in a 4096 byte IN block while a 2 KB queue prevented it from filling either.
`examples/ncm_iperf` defaults that queue to 8192 and exposes it as `IPERF_NCM_TX_QUEUE_SIZE`.

**Raising it to five frames gained 5.7% outbound** - 7056 to 7456 kbit/s,
73% to 77% of the bus - and took the TCP stack's send-queue stalls from 12,242 to
zero. So the queue was a real limit and the library default of
2048 cannot aggregate at all for MTU-sized traffic. Most of that 5.7%
appears to be the stall rather than the framing: the transaction arithmetic
puts one datagram per block at about 17.1 USB transactions per kB of
payload against 16.4 for two, a 4% saving, and the measurement beat it.

**The sweep has now run, and this section was half right.** At 8192 both
ways against 4096, with the transmit queue at five frames and the TCP
window at its knee:

| direction | NTB 4096 | NTB 8192 |
|---|---|---|
| transmit (`dwNtbInMaxSize`) | 7456 kbit/s (77%) | **7712 (79%)**, +3.4% |
| receive (`dwNtbOutMaxSize`) | 6544 kbit/s (67%) | 6496 (67%), flat |

So the block size is a real lever on the direction this device controls and
no lever at all on the other. Transmit also went from 3,181 refused frames
to 6, because a block holding five frames rather than two lets the
interrupt empty the queue in one transfer. Receive did not move when this
device doubled what it permits the host to batch, which means either
`cdc_ncm` declined the extra room or aggregation is not what limits that
direction. Inbound has now held at 67-68% across four configurations and
only an undersized TCP window moves it - downwards.

The sentence this section used to carry - that the sizes are "the main
lever on throughput" - should therefore read: the main lever on transmit,
once the transmit queue is large enough to fill a block, and not a lever on
receive at all.

The baseline before that sweep: at 4096 both ways, host to device on an
Ubuntu host, the link carried **6544 kbit/s - 67% of what a full-speed bulk
endpoint can carry** - with every TCP segment full, nothing retransmitted
and nothing dropped. The remaining third is overhead rather than a fault;
the sweep below shows how little of it the block sizes control.

One thing that sweep cannot measure directly is datagrams per NTB, which is
the figure that would settle it outright: the NCM driver counts frames and
rejected blocks but no blocks and no bytes, so `ncm_iperf` infers
aggregation from average bytes per frame and from the response to the block
size. Counting blocks and bytes in `usb_ncm.c` would make it direct.

**That inference has since been made, and it works.** Forcing
`dwNtbOutMaxSize` down to 2048 - one datagram per block - cost 3.5% of
inbound throughput, so the host had been putting two datagrams in a 4096
block. Offering room for five at 8192 gained nothing, so it uses the second
and declines the third. On the transmit side five are used, which is why
8192 is worth having there and not here. The counter would still be worth adding as a capability, but it is no
longer the only route to the answer.

**A divisor note that cost other projects dearly.** Windows tightened its
validation of `wNdpIn/OutDivisor` in KB5124008 and now requires **>= 4**.
TinyUSB hardcoded 1 and devices using it fail with Code 10 on a patched
Windows 11 (`hathach/tinyusb` issue 3913; `raspberrypi/pico-sdk` issue 3305). This library reports 4 and is unaffected —
checked, not assumed. See `docs/DESIGN.md`.

### 6.4 Where the specification bit us

Both of these are in §3 above, in one sentence each, and both cost real
debugging time:

* **"Selecting alt 0 resets the function and restarts sequence numbers at
  zero."** Honoured. What is *not* in that sentence is that a host which
  re-selects alt 1 expects to be told the link state again, having forgotten
  it. Reporting the link only when it changed left a Windows adapter stuck on
  "network cable unplugged" for good.
* **`iMACAddress` in the ECM descriptor** is the address the **host** gives
  its own end of the link, not the device's. Read the other way round it
  makes the device's packet filtering look wrong when it is right. The host
  tests had asserted the misreading for a fortnight before anyone checked.

### 6.5 Deliberately not implemented

NTB-32, CRC mode, SetMaxDatagramSize, SetNetAddress, encapsulated
commands, and the whole of NCM 1.1. None is needed for an Ethernet interface
over full speed on this class of part, and each would be code carrying its own
faults. The 1.1 offloads in particular would be a software reimplementation of
work the IP stack already does, on a slower processor than the host's.

If any of these is ever added, the entry in §6.1 and §6.2 must change in the
same commit, or this file becomes the kind of documentation that is worse than
none.

---

## 7. The February 2026 errata, audited

`NCM11_20260205.zip` is **Revision 1.1 Errata 1**: the May 2025 text with
eight errata merged. The archive holds the merged specification, a redline
against May 2025, the errata document itself, the adopters agreement, and
an mDNS TCP keep-alive supplemental with packet captures.

**Nothing in it requires a change to this library.** The rest of this
section is why, and what to watch if that ever stops being true.

### 7.1 How completeness was established

Not by trusting the revision history. The redline document contains both
the old and the new text; the merged specification contains only the new.
Extracting both to text and diffing them yields an exact map of every
changed region, which can then be checked against the sections this library
implements. The redline also carries its own comparison summary - 730
changes and 17 table insertions - and the insertions account for most of the
count, because each one renumbers every table after it in section 8.

The result: **every substantive change falls in section 4.4 (NDPX
meta-info) or section 8 (the 1.1 extended features)**, with two exceptions
in Table 7-1 and section 9.4, both covered below. Sections 3, 5 and 6 -
identity, descriptors, class codes and NTB-16 framing - are untouched, as
are the bodies of the 1.0 requests in 7.2 and the notification sequencing
rules in 9.1 and 9.2. That is the whole of this library's surface.

### 7.2 The two issues that touch this library

**Issue H, section 9.4 - the Interface Association Descriptor.** The IAD was
optional in NCM 1.0 and is now mandatory for a 1.1 function, and the stated
reason is worth more than the mandate: hosts expect it in practice and do
not work properly without it. This library already emits one, covering both
interfaces of the function with the CDC/NCM function class, with the
matching 0xEF/0x02/0x01 triple in the device descriptor. So nothing to do -
but the errata turns "we do this anyway" into a reason, and anyone tempted
to drop it to save eight bytes now has an answer.

**Issue C, Table 7-1 - requests reclassified as "1.0 only".**
`GET_NTB_FORMAT` and `SET_NTB_FORMAT` join CRC mode and the Ethernet
power-management pattern filter as valid in NCM 1.0 mode but not in 1.1
extended mode. This library implements the NTB format pair and declares
`bcdNcmVersion` 1.0 (`USB_CDC_NCM_BCD_VERSION`), so they remain correct -
*because* of that declaration, which is now load-bearing in a way it was
not before. A future move to 1.1 extended mode would have to drop them
rather than carry them over.

Also checked: every request Table 7-1 marks **Required** is implemented -
`GET_NTB_PARAMETERS`, `GET_NTB_INPUT_SIZE` and `SET_NTB_INPUT_SIZE` - and
none of them changed status.

### 7.3 Supporting evidence rather than change

**Issue F** demotes `UnifiedMediumNotification` from required to optional
for 1.1 functions, and says plainly that a function shall use the NCM 1.0
notifications when it is not enabled. Those are the two this library sends,
`NETWORK_CONNECTION` and `CONNECTION_SPEED_CHANGE`, so the 1.0 mechanism is
not a legacy path being tolerated - it remains the specified behaviour.

### 7.4 Not applicable, and why

Issues A, B, D, E and G are all NCM 1.1 extended-capability material: ARP
and NS presence-offload capability structures, NDPX receive and transmit
meta-info, layer-4 segmentation terminology, transmit offload dependencies
on L2 CRC, and medium-handling query types. This library declares no 1.1
extensions, so none of it is reachable - see §6.5 for why that is a
decision and not an omission.

The **mDNS TCP keep-alive supplemental** is the same story with a twist
worth recording. It documents how a host passes TCP keep-alive
configuration down to a network function inside mDNS resource records, as a
text payload carrying timeout, retry interval, count, the peer addresses and
a MAC, so that the function can maintain the connection and wake the host
only when it breaks. That is the 1.1 mDNS presence offload, and it is far
outside anything an RP2040 should attempt - it needs TCP state and mDNS
parsing in firmware, which is the argument in §6.5 in its strongest form.

The twist: the terminology and the `mDNSResponder` framing make it clear
this is driven by Apple's stack. A device that declares no offload
capability is never asked, so there is nothing to implement - but if macOS
ever behaves oddly around sleep with this device attached, this is the
mechanism to read up on first, and the supplemental's packet captures are
in the archive.

## Sources

The specification summary in sections 1 to 5 is a reading of
[NCM11.pdf](https://www.usb.org/sites/default/files/NCM11.pdf) from the
[USB-IF document library](https://www.usb.org/documents?search=NCM).
