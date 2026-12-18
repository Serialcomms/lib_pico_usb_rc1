# Glossary

Abbreviations and terms used across this project's documents.

## Networking

| Term | Meaning |
|---|---|
| ACD | Address Conflict Detection: the DHCP client probes an offered address with ARP before using it |
| ACK | TCP acknowledgement |
| ARP | Address Resolution Protocol: finds the MAC address for an IPv4 address |
| DHCP | Dynamic Host Configuration Protocol: hands out IP addresses |
| DNAT | Destination NAT: rewrites the destination address, used for port forwarding |
| DNS | Domain Name System |
| HTTP, HTTPS | Hypertext Transfer Protocol, plain and over TLS |
| ICMP | Internet Control Message Protocol: ping |
| IGMP | Internet Group Management Protocol: joins multicast groups; mDNS needs it |
| IP, IPv4, IPv6 | Internet Protocol, versions 4 and 6 |
| lib_pico_ipv4 | The IPv4 stack used by the network examples and consoles (`lib_pico_ipv4/`) |
| L2 | Layer 2, the Ethernet frame layer; a bridge joins networks here |
| LAN | Local area network |
| MAC | Media Access Control address: the 48-bit Ethernet hardware address |
| mDNS | Multicast DNS: resolves `name.local` without a DNS server (RFC 6762) |
| MSS | Maximum Segment Size: largest TCP payload per segment (1460 bytes here) |
| MTU | Maximum Transmission Unit: largest IP packet per frame (1500 bytes) |
| NAT | Network Address Translation: the host shares its address with the device |
| NTP, SNTP | Network Time Protocol, and its Simple subset used by the examples |
| RFC | Request for Comments: the numbered Internet standards documents |
| RTT | Round-trip time |
| TCP | Transmission Control Protocol |
| TLS | Transport Layer Security: the encryption under HTTPS |
| UDP | User Datagram Protocol |
| VLAN | Virtual LAN |

## USB

| Term | Meaning |
|---|---|
| BOS | Binary device Object Store descriptor |
| BOOTSEL | The Pico's boot ROM mass-storage mode, entered by holding the BOOTSEL button |
| CDC | Communications Device Class |
| CDC-ACM | CDC Abstract Control Model: a USB serial port |
| CDC-ECM | CDC Ethernet Control Model: the older USB Ethernet class; Windows has no in-box driver for it |
| CDC-NCM | CDC Network Control Model: USB Ethernet with several frames per transfer |
| Data toggle | DATA0/DATA1 alternation that lets each side discard a repeated packet; `CLEAR_FEATURE(ENDPOINT_HALT)` resets it |
| DPRAM | The USB controller's dual-port RAM, holding endpoint buffers |
| HID | Human Interface Device class |
| IAD | Interface Association Descriptor: groups interfaces into one function |
| IN, OUT | Transfer direction as seen from the host: IN is device to host |
| NAK | The device's "not now" to an IN or OUT token; the host retries. How flow control works on bulk endpoints |
| NDP | NCM Datagram Pointer: the table locating frames inside an NTB |
| NTB | NCM Transfer Block: one USB transfer carrying one or more Ethernet frames |
| PID, VID | USB product and vendor IDs |
| SIE | Serial Interface Engine: the USB controller's protocol hardware |
| SOF | Start of Frame: the host's packet marking each 1 ms frame |
| STALL, halt | An endpoint refusing every transfer until the host sends `CLEAR_FEATURE(ENDPOINT_HALT)` |
| VBUS | The 5 V USB supply line |
| ZLP | Zero-length packet: ends a bulk transfer whose length is an exact multiple of the packet size |

## Mass storage

| Term | Meaning |
|---|---|
| ASC, ASCQ | Additional Sense Code and its Qualifier: the detail under a sense key, such as 3Ah/00h for medium not present |
| BOT | Bulk-Only Transport: mass storage commands, data and status over one bulk pair |
| BYTCHK | VERIFY's byte-check bit: compare data the host sends with the medium (not supported) |
| CBW, CSW | Command Block Wrapper and Command Status Wrapper: BOT's 31 byte command and 13 byte status |
| CDB | Command Descriptor Block: the SCSI command itself, 6 to 16 bytes inside the CBW |
| CHECK CONDITION | SCSI's "command failed"; BOT reports it as CSW status 1 |
| FAT12, FAT16 | The FAT file system with 12-bit or 16-bit cluster numbers; FAT12 is for volumes under 4085 clusters |
| FUA | Force Unit Access: a WRITE bit asking for the data to be on the medium, not in a cache, before the status |
| LBA | Logical block address: a 512 byte block's number on a disk |
| LoEj, Start | START STOP UNIT's load/eject and start bits: LoEj without Start ejects, both load |
| LUN | Logical unit number: one disk behind a mass storage interface |
| MBR | Master Boot Record: a partition table in block 0. The flash disk has none (a "superfloppy"): block 0 is the FAT boot block |
| MSC | Mass Storage Class |
| PC | MODE SENSE's page control: current, changeable, default or saved values |
| Phase error | CSW status 2: host and device disagreed about the data phase; the host follows with a reset |
| Reset recovery | The host's way out of a BOT error: Bulk-Only Mass Storage Reset, then CLEAR_FEATURE on both bulk endpoints |
| Residue | How much of the data the CBW announced was not moved, reported in the CSW |
| RMB | Removable Medium Bit in INQUIRY data |
| SBC, SPC | SCSI Block Commands and SCSI Primary Commands: the standards the disk commands come from |
| SCSI | The command set mass storage carries: INQUIRY, READ(10), WRITE(10) ... |
| Sense data, sense key | Why the last SCSI command failed: key, ASC and ASCQ, read with REQUEST SENSE |
| Thirteen cases | BOT section 6.7's list of every way host and device can disagree about a data phase |
| UASP | USB Attached SCSI Protocol: the faster successor to BOT (not supported) |
| UNIT ATTENTION | Sense key telling the host the medium changed; reported once |
| VPD | Vital Product Data: INQUIRY pages beyond the standard data, such as 80h, the unit serial number |
| WCE | Write Cache Enable: the caching mode page's bit saying the device holds writes back |
| Write protect, WP | MODE SENSE's bit saying the medium is read-only; WRITE then fails with DATA PROTECT |

## Terminal and console

| Term | Meaning |
|---|---|
| CR, LF, NUL | Carriage return (0x0D), line feed (0x0A), null (0x00); telnet sends a bare CR as CR NUL (RFC 854) |
| DTR, DCD, DSR | Serial control lines: Data Terminal Ready (the host has the port open), Data Carrier Detect, Data Set Ready |
| ECHO, SGA | Telnet options: the side that agrees to ECHO does the echoing (RFC 857), so the device offering it stops the client's local echo; Suppress Go-Ahead lets keys go as typed (RFC 858) |
| IAC | Interpret As Command: the 0xFF byte that starts a telnet command |
| `mode character` | Telnet client command (after Ctrl-]) that sends each key as pressed |
| pty | Pseudo-terminal: the terminal an interactive SSH shell runs on at the server |
| UART | Universal asynchronous receiver-transmitter: the chip's serial port |
| WILL, WONT, DO, DONT | Telnet option negotiation verbs (RFC 854, RFC 1143) |

## SSH and cryptography

| Term | Meaning |
|---|---|
| AES, AES-CTR | Advanced Encryption Standard; counter mode makes it a stream cipher (`aes128-ctr`) |
| Bignum | Arbitrary-precision integer arithmetic: most of the work in an elliptic-curve handshake |
| Curve25519, X25519 | An elliptic curve, and key agreement on it (`curve25519-sha256`, RFC 8731) |
| CTR-DRBG | Counter-mode deterministic random bit generator: mbedTLS's, seeded from the hardware entropy source |
| ECDH | Elliptic-curve Diffie-Hellman: key agreement |
| Exchange hash | H in RFC 4253: the hash over both sides' identification, KEXINITs, keys and shared secret, which the host key signs |
| ECDSA | Elliptic Curve Digital Signature Algorithm; `ecdsa-sha2-nistp256` host keys use P-256 |
| Fingerprint | SHA-256 of a host key blob; `ssh-keygen -l` shows it in base64 |
| HMAC | Hash-based message authentication code (`hmac-sha2-256`) |
| Host key | The server's long-term key, which proves its identity on each connection |
| Login grace time | How long a connection may take to log in before the server drops it |
| mbedTLS | The cryptography and TLS library included in the Pico SDK |
| P-256, nistp256 | The NIST elliptic curve secp256r1 |
| Rekeying | A fresh key exchange during a session; not supported by the client or the server |
| SFTP, SCP | File transfer over SSH; not supported by the client or the server |
| SHA-256 | Secure Hash Algorithm with a 256-bit output |
| Strict KEX | OpenSSH extension that resets sequence numbers at each key exchange and allows only key-exchange messages during the first: the counter to the Terrapin attack |
| SSH | Secure Shell, version 2 (RFC 4251 to 4254) |
| Trust on first use | Accepting a host key unchecked on the first connection; the client never does |

## Windows

| Term | Meaning |
|---|---|
| HKLM | `HKEY_LOCAL_MACHINE`, the machine-wide registry hive |
| ICS | Internet Connection Sharing: Windows' built-in NAT and DHCP server |
| INF | Driver installation file |
| NLA | Network Location Awareness: decides whether a network is identified, and its profile |
| WSL | Windows Subsystem for Linux |
| `osvc` | Registry value caching whether a device answered the Microsoft OS descriptor request |
| Code 28 | Device Manager error: no driver installed for the device |

## Pico and RP2040/RP2350

| Term | Meaning |
|---|---|
| Alarm pool | The SDK's timer callbacks on a hardware alarm; the async context's timed workers use it |
| Async context | SDK framework (`pico/async_context.h`) that runs workers for a library: from a poll call, or in a low-priority interrupt (threadsafe background) |
| At-time worker, when-pending worker | An async context's two kinds of work: run at a time, or run once marked pending (from any interrupt or core) |
| BTstack | The Bluetooth stack the SDK ships for the Pico W; its storage uses two flash sectors at the top of flash |
| DMA | Direct Memory Access: hardware that moves data without the CPU |
| E10, E15 etc. | Chip errata numbers, from each datasheet: RP2040-E15, RP2350-E10 |
| Lockout, lockout victim | `flash_safe_execute()` pausing the other core in RAM while flash is written; that core must have called `flash_safe_execute_core_init()` (or `multicore_lockout_victim_init()`) |
| LPOSC | Low-power oscillator |
| NOR flash | The flash type on Pico boards: erase sets a sector to 1s, programming only clears bits |
| OTP | One-time-programmable memory |
| POWMAN | RP2350 power manager |
| PSRAM | Pseudo-static RAM on the QSPI bus, as on the Pimoroni Pico Plus 2 |
| QSPI | Quad SPI: the four-wire bus to the flash chip |
| RISC-V | The RP2350's alternative CPU cores, built for with `-DPICO_PLATFORM=rp2350-riscv` |
| RTC | Real-time clock |
| Sector, page | Flash erase unit (4 KB) and program unit (256 bytes) |
| SD | Secure Digital card |
| SDK | The Raspberry Pi Pico C/C++ SDK |
| Spin lock | Hardware lock shared by both cores; the library holds one, with interrupts masked, around cross-core ring buffer updates |
| UF2 | The drag-and-drop firmware file format used in BOOTSEL mode |
| User IRQ | One of a few spare interrupts with no hardware source, raised by software; the async context claims one |
| W25Q | Winbond's QSPI flash family, as on many Pico boards |
| Write-back | Holding written data in RAM and writing it to flash later |
| XIP | Execute in place: running code directly from flash |
| XOSC | Crystal oscillator |
