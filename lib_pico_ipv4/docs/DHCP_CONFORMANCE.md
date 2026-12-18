# DHCP conformance: RFC 2131 and RFC 2132

The DHCP client (`dhcp/ipv4_dhcp.c`, `dhcp/ipv4_dhcp_message.c`)
checked clause by clause against RFC 2131, with the options of RFC 2132, the
BOOTP rules it inherits (RFC 951, RFC 1542), and the ARP use of RFC 5227 that
RFC 2131's address check implies. Client role only: by project rule a USB
device does not hand out addresses.

Status: **yes** conforms, **part** conforms in part, **no** does not,
**n/a** does not apply.

## RFC 2131

| Section | Requirement | Status | Here |
|---|---|---|---|
| 2 | Message format of figure 1; `hops`, `giaddr`, `siaddr`, `yiaddr` zero from a client | yes | - |
| 2 | Magic cookie 99.130.83.99 first in the options | yes | Sent; a reply without it is ignored |
| 2 | Client must accept a message of 576 octets | yes | Option 57 says 576; the receive frame holds a full MTU |
| 2.2, 3.1 (5), 4.4.1 | Client SHOULD check that the address is not in use, e.g. by ARP | yes | One ARP probe (sender 0.0.0.0) on a new address, `PICO_IPV4_DHCP_PROBE_WAIT_MS` (500 ms) for an answer. 0 turns it off |
| 3.1 (5), 4.4.1 | If in use, MUST send DHCPDECLINE; SHOULD wait 10 s before restarting | yes | DECLINE, then DISCOVER after 10 s |
| 4.4.1 | SHOULD broadcast an ARP reply to announce the new address | yes | One ARP request for its own address, the form RFC 5227 section 3 prefers |
| 3.1 (3) | REQUEST in SELECTING is broadcast with the server identifier and the requested address, `ciaddr` 0 | yes | - |
| 3.1 (5) | No answer to a REQUEST: retransmit, then restart | yes | 4 REQUESTs over 60 s, then DISCOVER |
| 3.2, 4.4.2 | INIT-REBOOT: MAY reuse a remembered address | no | Always from DISCOVER; nothing is stored across a link loss or reset |
| 3.3 | Times are unsigned 32-bit seconds; 0xFFFFFFFF is infinity | yes | 64-bit milliseconds inside; an infinite lease arms no timer |
| 3.4, 4.4.3 | DHCPINFORM for a host with a fixed address | no | Not sent. A fixed-address build has no DNS server unless the application sets one |
| 3.5 | Parameter request list | yes | Options 1, 3, 6 |
| 4.1 | Ports 67 and 68 | yes | A reply from any other source port is ignored |
| 4.1 | MUST use the server identifier's address for unicast to the server | yes | Renewal goes to option 54 of the ACK, or of the OFFER if the ACK had none |
| 4.1 | Broadcasts before an address is held have IP source 0 | yes | - |
| 4.1 | Options field read first, then `file`, then `sname`, as option 52 directs | yes | - |
| 4.1 | An option split over several instances is concatenated | part | The first instance is taken, which holds the first entry of a list. No option wanted here is longer |
| 4.1 | MUST use randomised exponential backoff; 4 s doubling to 64 s, each ±1 s | yes | - |
| 4.1 | `xid` chosen to minimise the chance of a clash | yes | Random for each acquisition and each renewal |
| 4.1 | BROADCAST flag SHOULD be clear if unicast can be received before configuration | yes | Clear: the IP layer takes any destination while it has no address |
| 4.2 | Client identifier MAY be sent; if sent, in every message | n/a | Not sent; the server keys on `chaddr` (RFC 4361 not followed) |
| 4.3.1 | OFFER carries `yiaddr`, server identifier, lease time | part | An OFFER without `yiaddr` or option 54 is ignored. The lease time is checked in the ACK |
| 4.4, figure 5 | State machine | yes | INIT, SELECTING, REQUESTING, BOUND, RENEWING, REBINDING, plus CHECKING for the address check. No INIT-REBOOT or REBOOTING |
| 4.4, figure 5 | OFFER, ACK, NAK discarded in BOUND; ACK discarded in SELECTING | yes | - |
| 4.4.1 | SHOULD wait a random 1 to 10 s before the first DISCOVER | part | Random, up to `PICO_IPV4_DHCP_START_DELAY_MS` (1 s) |
| 4.4.1 | A parameter request list sent in DISCOVER MUST be in all later messages | yes | In every DISCOVER and REQUEST. Table 5 forbids it in DECLINE |
| 4.4.1 | OFFER with another `xid` is discarded | yes | Also another `chaddr`, `htype`, `hlen` or `op` |
| 4.4.1 | REQUEST has the `xid` of the OFFER | yes | - |
| 4.4.1 | MAY collect several offers and choose | part | Takes the first usable one |
| 4.4.1, 4.4.5 | Lease runs from when the REQUEST was sent | yes | From the latest REQUEST sent, not the arrival of the ACK |
| 4.4.1, table 5 | `secs`: 0 or seconds since the process started | yes | Seconds since the transaction began: since link-up when acquiring, since T1 when renewing |
| Table 5 | DISCOVER: no server identifier | yes | - |
| Table 5 | REQUEST in SELECTING: requested address and server identifier MUST be present | yes | - |
| Table 5 | REQUEST in RENEWING or REBINDING: `ciaddr` set; requested address and server identifier MUST NOT be present | yes | - |
| Table 5 | DECLINE: requested address and server identifier MUST; `ciaddr` 0; `secs` 0; parameter request list, maximum message size and all others MUST NOT | yes | Message type, option 50, option 54 and nothing else |
| 4.4.4 | DISCOVER, REQUEST (SELECTING, REBINDING) and DECLINE are broadcast | yes | - |
| 4.4.5 | At T1 a unicast REQUEST to the leasing server; at T2 a broadcast | yes | A unicast lost to an ARP miss is repeated after 2 s |
| 4.4.5 | T1 defaults to 0.5 and T2 to 0.875 of the lease; T1 before T2 before expiry | yes | The server's values are used if in that order, else the defaults |
| 4.4.5 | T1 and T2 SHOULD be chosen with random fuzz | no | Exact. One device on a USB link has nothing to synchronise with |
| 4.4.5 | Retransmit at half the time remaining, not under 60 s | yes | - |
| 4.4.5 | On expiry MUST stop network processing at once and start again | yes | Addresses withdrawn, `changed(false)`, DISCOVER |
| 4.4.5, figure 5 | NAK in RENEWING or REBINDING halts the network | yes | As expiry |
| 4.4.6 | DHCPRELEASE when the address is no longer needed | no | `ipv4_dhcp_stop()` sends nothing; the lease runs out. "Correct operation of DHCP does not depend on the transmission of DHCPRELEASE" |
| 7 | Security | n/a | None in the protocol. RFC 3118 authentication is not implemented |

## RFC 2132

| Section | Option | Status | Here |
|---|---|---|---|
| 3.1, 3.2 | 0 pad, 255 end | yes | Read. Sent: end, then padding to 300 octets |
| 3.3 | 1 subnet mask | yes | Requested and read. If absent, the mask of the address's class |
| 3.5 | 3 router: a list in order of preference | yes | Requested; the first is the gateway |
| 3.8 | 6 domain name server: a list in order of preference | part | Requested; the first only is kept |
| 3.14 | 12 host name | yes | Sent if configured, to 63 characters |
| 9.1 | 50 requested IP address | yes | REQUEST in SELECTING, and DECLINE |
| 9.2 | 51 lease time | yes | Read. An ACK without one is ignored. Not sent |
| 9.3 | 52 option overload | yes | Read |
| 9.6 | 53 message type | yes | DISCOVER, REQUEST, DECLINE sent; OFFER, ACK, NAK read |
| 9.7 | 54 server identifier | yes | - |
| 9.8 | 55 parameter request list | yes | 1, 3, 6 |
| 9.10 | 57 maximum message size, at least 576 | yes | 576 |
| 9.11, 9.12 | 58 T1, 59 T2 | yes | Read |
| 9.9 | 56 message | no | Not read from a NAK, not sent in a DECLINE (SHOULD) |
| 9.13, 9.14 | 60 vendor class, 61 client identifier | no | Not sent |
| 8.3 | 42 NTP servers | no | Not requested |
| All | Option that runs past its field | yes | The whole message is ignored |
| All | Unknown options | yes | Skipped |

## RFC 951 and RFC 1542

| Section | Requirement | Status | Here |
|---|---|---|---|
| 1542 2.1 | BOOTP message of at least 300 octets | yes | Padded |
| 1542 3.1.1 | Unused flag bits zero | yes | - |
| 951 3 | `op`, `htype` 1, `hlen` 6, `chaddr` | yes | - |

## RFC 5227, as far as DHCP uses it

| Section | Requirement | Status | Here |
|---|---|---|---|
| 2.1.1 | Probe: ARP request, sender address 0, target the address wanted | yes | - |
| 2.1.1 | Three probes, 1 to 2 s apart, after a random 0 to 1 s; 2 s wait after the last | part | One probe, 500 ms wait. The full sequence would hold up every connection by about 7 s for a conflict a point-to-point USB link cannot have unless bridged |
| 2.1.1 | Conflict if any ARP packet has the address as sender, or another station probes for it | yes | Both |
| 2.3 | Two announcements 2 s apart | part | One |
| 2.4 | Defend the address in use, or give it up | no | A later claimant is counted in `arp_conflicts` |

A fixed address (`ipv4_init()`, `ipv4_set_addresses()`) is neither probed
nor announced.

## Tests

The stack's own host test suite, `test_dhcp_*` (not part of this
repository): every state transition, each message's fields and options
against table 5, the address check and DECLINE, lease timing, renewal and
rebinding, malformed replies. On hardware, `examples/ncm_ntp` takes a
lease from Ubuntu shared mode (Tiny 2350).
