# SNTP conformance: RFC 4330 and RFC 5905

The SNTP client (`sntp/ipv4_sntp.c`) and the time code of the
`ncm_http` and `ncm_webpage` examples, checked clause by clause.

RFC 5905 (NTPv4, Proposed Standard) obsoletes RFC 4330 (SNTPv4,
Informational). Its section 14 defines an SNTP client as one that "can
operate with any subset of the NTP on-wire protocol" and need not implement
section 9 onward. It does not restate RFC 4330's section 5 reply checks or
section 10 best practices, so both are applied here.

The library sends one request for each `ipv4_sntp_request()` call and keeps
no clock. Rules about when to ask are therefore split: the library enforces
the minimum interval; everything else about polling is the application's,
and the examples are checked as the application.

Status: **yes** conforms, **part** conforms in part, **no** does not,
**n/a** does not apply to a unicast client.

## RFC 4330

| Section | Requirement | Status | Here |
|---|---|---|---|
| 3 | Timestamps are 64-bit, seconds from 1900; seconds wrap in 2036 | yes | Conversion to Unix time subtracts modulo 2^32: correct from 1968 to 2104 |
| 4 | LI, stratum, poll, precision, root delay, root dispersion, reference id, reference and receive timestamps are 0 in a request | yes | The request is zero but for the first octet and the transmit timestamp |
| 4 | VN 4, mode 3 in a request | yes | First octet `0x23` |
| 5 | Request's transmit timestamp SHOULD be the client's time of day | no | A random 64-bit number, never zero. The field's use is as a cookie; a random one cannot be guessed and does not disclose the clock, which may not be set |
| 5 | Reply's source address and port match the request's destination | yes | Otherwise ignored |
| 5 | Reply's originate timestamp matches the request's transmit timestamp | yes | Otherwise ignored |
| 5 | Reply has mode 4, and the version of the request | yes | Otherwise ignored |
| 5 | Reply with LI 3, stratum 0 or over 15, or transmit timestamp 0 is discarded | yes | LI 3, stratum over 15, transmit 0: `IPV4_SNTP_UNSYNCHRONISED`. Stratum 0: by kiss code (RFC 5905 7.4 below) |
| 5 | Root delay and root dispersion MAY be checked, each from 0 to under 1 s | part | RFC 5905's wider root distance test instead: half the delay plus the dispersion under 16 s |
| 5 | Offset and delay by the on-wire formulas from T1 to T4 | part | Time = T3 + (local round trip - (T3 - T2)) / 2: the same quantity without a local clock |
| 5 | Broadcast and manycast clients | n/a | Unicast only; a reply sent to a broadcast address is ignored |
| 8 | Kiss-o'-death: stratum 0 with an ASCII code in the reference id | yes | See RFC 5905 7.4 |
| 10 (1) | MUST NOT use a poll interval under 15 s | yes | Requests leave at least `PICO_IPV4_SNTP_MIN_INTERVAL_MS` (16 s) apart whatever the application asks; a build with less than 15000 fails a static assert |
| 10 (2) | SHOULD back off exponentially on failure | yes | Examples: 1 minute, doubling to 1 hour, reset by an answer |
| 10 (3) | SHOULD allow the server to be configured | part | Build time only: `-DNTP_SERVER`. No run-time settings store |
| 10 (4) | Server from DHCP SHOULD be preferred where offered | no | DHCP option 42 is not requested |
| 10 (5), (6) | SHOULD use a DNS name, resolved again at each poll | yes | Examples resolve the name before every request |
| 10 (7) | Vendors SHOULD NOT default to a server that is not theirs | part | Examples default to `pool.ntp.org`. A product should use its own pool vendor zone |
| 10 (8) | On kiss-o'-death SHOULD stop sending to that server | yes | Examples wait an hour, then resolve the name again |
| 10 | Pattern: first request randomised over 1 to 5 minutes; timeout doubling to at least 15 minutes | part | Timeouts double to 1 hour. The first request goes when the lease is bound: the randomising is for fleets that power up together |

## RFC 5905

| Section | Requirement | Status | Here |
|---|---|---|---|
| 6 | Timestamp format; eras; a timestamp of zero means unknown | yes | Era by modulo subtraction; a zero transmit timestamp is `IPV4_SNTP_UNSYNCHRONISED`; the request's own is never zero |
| 7.2 | PORT 123, VERSION 4 | yes | Destination port 123. The source port is a fresh random one for each request (RFC 9109) |
| 7.2 | MINPOLL 4: 16 s | yes | `PICO_IPV4_SNTP_MIN_INTERVAL_MS` defaults to 16000 |
| 7.2 | MAXPOLL 17: 36 h | yes | Examples poll hourly; after RATE no slower than 2^17 s |
| 7.3 | 48-octet header, network byte order | yes | - |
| 7.3 | Extension fields and MAC may follow the header | yes | None sent. Anything after the 48th octet of a reply is ignored |
| 7.3 | Stratum 16 is unsynchronised, 17 to 255 reserved | yes | `IPV4_SNTP_UNSYNCHRONISED` |
| 7.3 | Poll field: the sender's poll exponent | part | 0 in the request, as RFC 4330 has it |
| 7.4 | Kiss codes MUST be inspected | yes | - |
| 7.4 (a) | DENY, RSTR: MUST stop sending to that server | yes | `IPV4_SNTP_REFUSED`. Examples send that address no more: an hour's wait, then the name is resolved again |
| 7.4 (b) | RATE: MUST reduce the poll interval at once, and again at each RATE | yes | `IPV4_SNTP_RATE_LIMITED`. Examples double the refresh interval each time, to 2^17 s at most; it is not shortened again before a restart |
| 7.4 (c) | Unrecognised codes beginning with X MUST be ignored | yes | The packet is dropped and the request stays outstanding |
| 7.4 (d) | Other codes have no protocol significance | yes | `IPV4_SNTP_UNSYNCHRONISED`: the server has no time to give |
| 7.4 | Receive and transmit timestamps of a KoD MUST NOT be relied on | yes | No time is given with any result but `IPV4_SNTP_OK` |
| 8 | Bogus packet: origin timestamp does not match the request | yes | Ignored |
| 8 | Duplicate or replayed packet | yes | The port is unbound at the first accepted answer, and each request has a new cookie and port |
| 8 | Offset and delay from T1 to T4 | part | As RFC 4330 5 above. Section 14 allows "only the transmit timestamp of the server packet" |
| 9.2, A.5.1.1 | Reply with LI 3, stratum over 15, or root delay / 2 + root dispersion at or over MAXDISP (16 s) is unsynchronised | yes | `IPV4_SNTP_UNSYNCHRONISED`. Not required of an SNTP client |
| 9.2, A.5.1.1 | Reference timestamp later than transmit timestamp is a bad header | no | Not checked. Not required of an SNTP client |
| 9.2 | Reply with a zero receive timestamp is invalid | no | Accepted; the server's processing time is then taken as nil |
| 9 to 13 | Clock filter, selection, clustering, combining, clock discipline, poll process | n/a | Section 14: not needed by an SNTP client. One server, one sample, no clock here |
| 3, 9 | Symmetric, broadcast and control modes | n/a | Client mode only |
| 14 | An SNTP client has a single server and no dependent clients | yes | No server function |
| 15 | Authentication is optional | no | No symmetric key MAC, no Autokey (RFC 5906), no NTS (RFC 8915, needs TLS) |

## What a caller must do

The library alone does not make an application conform. The application:

* asks at an interval suited to the server, and less often after each
  failure (RFC 4330 10 (2));
* treats `IPV4_SNTP_REFUSED` as the end of that server's use (RFC 5905 7.4
  (a));
* lengthens its interval at each `IPV4_SNTP_RATE_LIMITED` (RFC 5905 7.4
  (b));
* resolves the server's name again before each request (RFC 4330 10 (6)).

`examples/ncm_ntp/main.c`, `examples/ncm_http/main.c` and
`examples/ncm_webpage/main.c` do all four.

## Tests

The stack's own host test suite, `test_sntp_*` (not part of this
repository): request format, each reply check, each kiss code class, the
root distance limit, the held request and the 2036 era.
