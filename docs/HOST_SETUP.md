# Giving a wired Pico the host's network

The examples here need a host that gives the device an IP address and carries
its traffic onward, by NAT or by bridging.

**Pick your host:**

* **[Windows](HOST_WINDOWS.md)** - Internet Connection Sharing or bridging,
  plus the recovery and persistence work this host alone needs.
* **[Linux](HOST_LINUX.md)** - one control in the network settings, and the
  easiest of the three.
* **[macOS](HOST_MACOS.md)** - Internet Sharing, and reaching the device by
  name.

[Reaching a server on the device](HOST_SERVER_ACCESS.md) is the reverse:
reaching a web or other server on the device from the host network.

What follows applies whatever the host. Abbreviations are in the
[glossary](GLOSSARY.md).

**If the machine is on a company, university or otherwise managed network,
read [Managed and corporate networks](#2-managed-and-corporate-networks)
before doing anything.**

Contents:

1. [NAT or bridge](#1-nat-or-bridge)
2. [Managed and corporate networks](#2-managed-and-corporate-networks)
3. [Wi-Fi as the uplink](#3-wi-fi-as-the-uplink)
4. [IPv6](#4-ipv6)
5. [Checking it worked](#5-checking-it-worked)
6. [When it does not work](#6-when-it-does-not-work)
7. [Undoing all of it](#7-undoing-all-of-it)

---

## 1. NAT or bridge

Two ways to do it. They differ in what the device sees, what the network sees
of the device, and how much either can disturb the other.

| | NAT / Internet Connection Sharing | Bridge |
|---|---|---|
| What the device gets | an address from the **host**, on a little private network of its own | an address from the **real** DHCP server, as a peer of the host |
| Reachable from the network | no, unless the host forwards a port | yes, like any other machine |
| Sees the network's broadcast traffic | no | all of it |
| The network sees | one machine, the host | two machines |
| Risk to the network | close to none | real; see *Managed and corporate networks* |
| Risk to the host's own connection | small | the host's address moves onto the bridge |

**Start with NAT.** Much the safer of the two, and enough for `ncm_ntp` and
`ncm_http`: an IP address, a gateway, DNS and a route out. The device never
sees the network's ARP and broadcast traffic - on a busy office network a
constant trickle the USB link would carry and an RP2040 has no spare cycles
to discard - and nothing on the network learns the device exists, which is
what makes it safe to try at work.

**Use a bridge when the device has to be reachable from the network**, or
needs a lease from the same DHCP server the host used - to appear in the
router's client list, say. It is the one arrangement that can go wrong for
other people.

Both arrangements want the device to be a DHCP client
(`ipv4_dhcp_start()`), which is what `ncm_ntp`, `ncm_http`, `ncm_iperf`,
`ncm_webpage`, `ncm_sockets` and `ssh_server` do, and the only case this
document covers. A static address
(`ipv4_config_t.address`, as `ssh_client` uses) needs the host's adapter set
by hand to the same subnet.

The device never serves DHCP to the host. That mode existed and was removed,
which took away the one arrangement needing no host setup at all - hence this
document. `docs/DESIGN.md`, under "Why a USB device does not serve DHCP", has
the reasoning.


## 2. Managed and corporate networks

A bridge puts a second Ethernet device, with its own MAC address, onto a
network socket that was provisioned for one. Enterprise networks notice. The
mechanisms that notice are all standard, all on by default on managed
switches, and all designed to treat exactly this as an attack:

* **802.1X port authentication.** The port authenticated the host. A second
  MAC appearing behind it is unauthenticated. Depending on configuration the
  new device is ignored, put in a guest VLAN, or the whole port is shut -
  taking the host's own connection with it.
* **Port security / MAC limiting.** A hard limit on how many MAC addresses a
  port may learn, commonly one. Exceeding it disables the port, sometimes
  until an administrator re-enables it by hand.
* **DHCP snooping.** The switch knows which ports may carry DHCP server
  traffic. A device answering DHCP on a port that may not gets the port shut.
  The device never serves DHCP (section 1), so it cannot trip this.
* **Dynamic ARP Inspection.** Unexpected ARP from an unexpected address is
  dropped and logged, and the log has your port number in it.

None of these produce a message on the host saying what happened. They
produce a network that has stopped working, and a ticket.

**The practical advice.** On a managed network, use NAT or Internet
Connection Sharing, which puts nothing new on the wire. Do not bridge. If you
need to bridge, do it at home, or on an isolated switch, or ask the people
who run the network first - and expect that they will say no, reasonably.

A home router is a different matter: it will hand the device a lease and
think no more about it. Apple's own documentation carries a related warning
for Internet Sharing - that sharing a connection out of the same port it
arrives on can disrupt the network, and on a cable modem can affect other
customers of the same ISP
([Apple](https://support.apple.com/kb/PH25327)). The same caution applies to
bridging onto anything you do not control.

**One reassurance.** The failure mode of this whole exercise is almost always
recoverable by unplugging the Pico. The device is doing nothing persistent to
the network. The thing that is persistent, and the reason for `HOST_WINDOWS.md`, *Recovering the machine*, is
what a Windows host may record about the device.


## 3. Wi-Fi as the uplink

**With NAT or Internet Connection Sharing, Wi-Fi as the uplink is fine** and
is often the neatest arrangement: the host is on Wi-Fi, the Pico hangs off
USB on its own little network, and nothing contends. On Windows, share the
Wi-Fi adapter to the Pico's interface. On Linux, `ipv4.method shared` on the
Pico's interface and nothing at all to do to the Wi-Fi. On macOS, share from
Wi-Fi.

**With a bridge, Wi-Fi as a member is a different story.** An infrastructure
Wi-Fi association is between one station and the access point, and frames
from a second MAC address behind that station are not part of the bargain.
Some drivers and some access points tolerate it, many do not, and the Windows
bridging reports (`HOST_WINDOWS.md`, *Bridging*) cluster on precisely this case. A Wi-Fi card
advertising that it can be bridged is reporting a capability of the driver,
not a promise about the access point.

So: if the uplink is Wi-Fi, use NAT. A bridge with a Wi-Fi member is worth
trying only on a network you control and are willing to see misbehave.


## 4. IPv6

The stack is IPv4 only. IPv6 frames are offered to the application's
`claim_frame` and otherwise discarded by lib_pico_ipv4 at the Ethernet type
check, counted in `ipv4_counters()->rx_unknown_type`.

That counter climbs steadily and means nothing is wrong. A modern network
carries a continuous background of router advertisements and neighbour
discovery multicast, all of which arrives over USB to be thrown away. It is
wasted bandwidth on a link that has little to spare.

**This is not only a bridged-link problem.** Measured on Windows 10 with Internet Connection Sharing on
25 November 2026: 48 IPv6 frames discarded out of 126 received, inside the
first minute. Over a third of everything the device read off the wire was
IPv6 it had no use for, on the arrangement that was supposed to shield it
from exactly that. Windows sends its own router advertisements and multicast
down the shared adapter whether or not anything out there is listening.

Note that the first minute is not representative of what follows. Once
things settle, the same adapter sends roughly **one frame every five
minutes** - so most of that IPv6 arrives in the opening burst rather than
as a continuous drip. Both figures are from the same host.

So turning IPv6 off on the host's USB adapter is worth doing on a shared link
too, and not only on a bridge.

Turning IPv6 off **on the host's USB Ethernet adapter only** stops most of it
at the source. This does not affect the host's own IPv6 on its real adapter.

* **Windows:** `ncpa.cpl` → the Pico's interface → Properties → clear
  **Internet Protocol Version 6 (TCP/IPv6)**.
* **Linux:** `nmcli connection modify pico ipv6.method disabled`, which the
  NAT recipe in `HOST_LINUX.md`, *NAT*, already does.
* **macOS:** System Settings → Network → the interface → Details → TCP/IP →
  **Configure IPv6: Off**.

Leaving IPv6 on is not a fault, only a waste. If the counter is climbing and
the device is otherwise working, there is nothing to fix.


## 5. Checking it worked

On the device's CDC console, `Esc` then `s`:

```
stage             addressed
link              up
address           192.168.137.84/24 gateway 192.168.137.1 dns 192.168.137.1
last frame in     12s ago
longest gap       301s, no silence warning (set QUIET_WARN_MS above that)
sntp              2 requests, 1 updates, 0 skipped
last ntp update   14:02:11 (182s ago)
clock             GMT Wed 25 Nov 2026 14:05:13
```

The stages in order, and what a stall at each one means:

| Stage | Meaning if it stops here |
|---|---|
| `Pico IP unknown - waiting for the host to bring the interface up` | the host has not enabled the interface. On Windows, a yellow triangle - see `HOST_WINDOWS.md`, *Recovering the machine*. On Linux, `ip link set ... up`. |
| `Pico IP unknown - asking for an address` | nothing is answering DHCP. The host setup above has not taken effect, or the bridge member is down. Give it 15 seconds before believing it: the address is checked for duplicates before it is used. |
| `Pico IP <address>` with no `Last NTP Update` beside it | DNS or UDP 123 outbound is blocked, or the NTP server is unreachable. See below. |
| `Pico IP <address>, clock running, Last NTP Update HH:MM:SS` | nothing. Done. |

The device has no `169.254` fallback: with no DHCP answer it stays at
*asking for an address* and keeps asking.

From the host, with the device addressed, `ping` its address and `arp -a`
should show its MAC - the one printed in the banner, derived from the board's
unique ID.


## 6. When it does not work

In order, because each step rules out everything below it:

1. **Is the USB interface there at all?** No interface means a USB or driver
   problem, not a network one. The CDC console works independently, so a
   console that talks while the network is absent narrows it to the NCM
   function. On Windows that is almost always `HOST_WINDOWS.md`, *Recovering the machine*.

2. **Is the link up?** The `link` counter and the LED both say. The host
   enables the data interface; until it does, the device can send nothing.

3. **Did a DHCP offer arrive?** `Esc` then `s` - an `address` of `none` with
   the link up for more than 20 seconds means no server answered. Check the
   host setup took effect: on Windows, that the shared-to adapter really is
   `192.168.137.1`; on Linux, that the interface has an address and `dnsmasq`
   or NetworkManager is listening on it; on a bridge, that both members are
   up.

   **On Windows, after any restart, check ICS first - see `HOST_WINDOWS.md`, *Making the host survive a reboot*.** It is not
   persistent by default, and that is the one cause here that is properly
   established:

   * The adapter has **no** `192.168.137.1`: ICS did not survive the reboot.
     Fix it durably per `HOST_WINDOWS.md`, *Making the host survive a reboot* before investigating anything else.
   * The adapter **has** `192.168.137.1` and still no lease: try setting the
     network profile to Private (`HOST_WINDOWS.md`, *Two things that look like faults and are not*), but read what that section now says
     about how weak the evidence for it is. With ICS persisting properly
     this machine does not need it.

   Neither shows in the device's behaviour, which is why they are named here
   rather than left under firewalls in step 4: every check a person would
   reasonably run passes while no lease arrives.

4. **Is there a route out?** The `gateway` line. Then from the host, check
   forwarding is really on (`sysctl net.ipv4.ip_forward` on Linux) and that
   the host's own firewall is not dropping forwarded traffic. On Windows, a
   third-party firewall or VPN client is the usual culprit, and a VPN in
   particular will capture the device's traffic and send it somewhere that
   has no idea what to do with it.

5. **Is DNS answering?** The `dns` line. If the lease carried no DNS server,
   `NTP_SERVER` (`pool.ntp.org` by default) cannot be resolved and SNTP never
   gets a server to ask; the console's `ntp server` line says so. ICS
   and `ipv4.method shared` both provide one.

6. **Is UDP 123 getting out?** Many corporate networks block outbound NTP so
   that machines use the company's own time server. Build with
   `-DNTP_SERVER=<that server>`.

The counter that indicates a genuine device-side fault, rather than a host
configuration problem, is `transmit refused` climbing steadily. Everything
else on that screen is a report about the network.


## 7. Undoing all of it

* **Windows ICS:** `ncpa.cpl` → the shared adapter → Properties → Sharing →
  clear the tick. The shared-to adapter keeps `192.168.137.1` and should be
  set back to **Obtain an IP address automatically**.
* **Windows bridge:** `ncpa.cpl` → right-click **Network Bridge** → Delete.
  Check afterwards that the physical adapter has its configuration back,
  especially if it was static.
* **Linux NAT:** `nmcli connection delete pico`. By hand: the `iptables`
  rules and `net.ipv4.ip_forward` do not survive a reboot, so a reboot is a
  complete undo; `iptables -t nat -D POSTROUTING ...` and
  `sysctl -w net.ipv4.ip_forward=0` are the immediate version.
* **Linux bridge:** the `nmcli connection delete` in `HOST_LINUX.md`, *Bridging*.
* **macOS:** System Settings → General → Sharing → Internet Sharing off.
* **IPv6:** re-tick it on the adapter if it was turned off.
* **Windows registry:** `reg import` of the backup, as in `HOST_WINDOWS.md`,
  *Recovering the machine*.

Unplugging the Pico undoes nothing on the host. The host-side configuration
stays until it is removed, which matters on a laptop that goes to the office
on Monday with a bridge still in place.
