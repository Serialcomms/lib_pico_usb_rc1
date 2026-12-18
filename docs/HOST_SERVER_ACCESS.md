# Reaching a server on the device

---

[HOST_SETUP.md](HOST_SETUP.md) is about giving the device the host's network, so the
device can reach outwards - a DHCP server to answer it, a DNS server to ask,
an NTP server on the internet. `examples/ncm_http` turns that round: it runs
a web server, and something has to reach **in**. `examples/ncm_iperf` does
the same with an iPerf server on TCP 5001, and everything here
applies to it equally - with one addition of its own at *iPerf, and the one trap worth naming twice*.

Which arrangement you chose decides who can.

### With ICS or NAT: the host, and only the host

This is the arrangement `HOST_SETUP.md`, *NAT or bridge* recommends and `HOST_WINDOWS.md`, *Internet Connection Sharing*, `HOST_LINUX.md`, *NAT* and `HOST_MACOS.md` set up, and it is
enough for `ncm_http` - but only from one machine.

The host gives the device an address on a little private network of its own
(`192.168.137.x` on Windows ICS) and translates for it on the way out.
Translation is one-way by nature: the host knows how to send a reply back
to a connection the device started, and has no way at all to deliver a
connection nobody started. So:

* **From the host itself: it works.** The host has an address on that same
  private network - `192.168.137.1` with Windows ICS - and the device is a
  directly connected neighbour. `http://192.168.137.117/` in the browser,
  or `curl`, and no configuration is needed anywhere. `ncm_http` also
  answers to `http://rp2350.local/`, which saves finding the address;
  confirmed on all three hosts.
* **From anything else - a phone, a laptop, another machine on the same
  wifi: it does not, and it is not meant to.** The device's address is not
  routable off the host, and nothing on the real network has a route to it.
  A browser on a phone saying "cannot connect" here is the NAT doing its
  job. This is worth knowing before spending an evening on it.

**There is no need to turn the firewall off**, and it is worth being clear
about that because it is the first thing people try. The connection is
outbound from the host's point of view, which host firewalls allow by
default. If the browser cannot connect from the host, check in this order:

1. `ping <the device's address>` from the host. If that fails the problem is
   the link or the lease and not the server at all.
2. `curl -v http://<address>/` rather than a browser. A browser may be
   showing a cached failure, or may have decided to try HTTPS first.
3. **Then** the firewall - and specifically its idea of what kind of network
   the new adapter is on. Windows Defender Firewall applies its Public
   profile to a network it has not been told about, and the ICS adapter is
   often classified that way; setting that adapter's network to Private in
   Settings → Network & internet is worth trying, not disabling the
   firewall. See `HOST_WINDOWS.md`, *Two things that look like faults and are not* on how weak the evidence for that step turned out to
   be: on the machine here it is not needed once ICS persists properly.

### If something else has to reach it: forward a port, or bridge

Two ways, in increasing order of how much they affect the host.

**A static route is not one of them, and it is the first idea people have.**
Two things defeat it independently. The route would have to live on the LAN's
**router**, not on the host - every other machine sends off-subnet traffic to
its default gateway, so a route on the host is a route nobody consults. And
even with the router pointing `192.168.137.0/24` at the host, ICS is a NAT
rather than a router: it has no translation for a connection nobody started,
so the packets arrive and die there. Adding routes to a NAT does not turn it
into a router.

**Forward a port on the host.** The device stays behind the NAT and the host
publishes one port of it. On Linux, with the device at `10.42.0.123` (shared
mode; use the address the device reports) and the uplink `wlan0`:

```sh
sudo iptables -t nat -A PREROUTING -i wlan0 -p tcp --dport 8080 \
    -j DNAT --to-destination 10.42.0.123:80
sudo iptables -A FORWARD -p tcp -d 10.42.0.123 --dport 80 -j ACCEPT
```

and the page is then at `http://<the host's own address>:8080/`.

**On Windows, ICS has this built in and it is the better option.** In the
**Sharing** tab, the **Settings** button opens a dialog headed *"Select the
services running on your network that Internet users can access"*. The
**Add** button takes a description, the name or address of the machine
inside, an external port, TCP or UDP, and an internal port - so a mapping
to the device's port 80 is a few fields and no command line. Being part of
the ICS configuration, it goes away with the share rather than outliving
the device.

Two things about that dialog:

* **The pre-filled list may show numbers rather than names** - 1700, 1701
  and so on up to about 1708. Those are string resource IDs in
  `hnetcfg.dll` that have not resolved: 1700 is *FTP Server*, 1701 is
  *Telnet Server*, and the rest are the usual built-in set (SMTP, POP3,
  IMAP, HTTP, HTTPS, Remote Desktop). It is a display fault only - the
  definitions work, and none of them is wanted here anyway. Add your own
  rather than trying to fix the list.
* **"Internet users" is dial-up era wording.** It means anything arriving
  from the *shared* side - which in the arrangement in `HOST_WINDOWS.md`, *Internet Connection Sharing* is the host's own
  LAN, not the internet. If the host is directly internet-facing, though,
  it means exactly what it says.

![Advanced Settings, Services tab: entries 1700 to 1708 unresolved, and a Pico Web 8080 entry ticked](WINDOWS_ADVANCED_SETTINGS.png)

**Adding an entry is confirmed working here**, reaching the device's page
from elsewhere on the host's LAN. One thing still unverified: whether the
mapping survives a reboot. It is stored with the ICS configuration, so a
share that loses its settings would be expected to lose its mappings too;
with `EnableRebootPersistConnection` set it ought to persist. Given
everything else in `HOST_WINDOWS.md`, *Making the host survive a reboot*, worth a power cycle rather than an assumption.

With a mapping in place the warning below stops being theoretical: the
page is reachable by everything that can reach the host on that port.

The command-line alternative is `netsh interface portproxy add v4tov4
listenport=8080 connectaddress=192.168.137.117 connectport=80`, which
works but is a machine-wide setting that outlives the Pico -
`netsh interface portproxy reset` removes it.

**macOS cannot do this through its interface at all.** Internet Sharing
loads a PF anchor of its own, `com.apple.internet-sharing/base_v4`, and
Apple's developer support states there is no API to control how it is
loaded. Hand-written `pf` rules work for some people and fight Internet
Sharing for others, in one report needing a reboot to recover. Out of scope
here: if something other than the Mac has to reach the device, use a Windows
or Linux host.

A port forward names the device's address, and the ICS allocator has no
reservation UI. The device's MAC is derived from the board's unique id and
never changes, so in practice the same address comes back every time and the
mapping keeps working. It is not a promise, and a mapping pointing at an
address the device no longer holds fails exactly as if the server were down -
worth checking first when a forward that worked stops.

Either way: **the port is open to whatever can reach the host.** On a home
network that is the household; on a corporate network it is the point `HOST_SETUP.md`, *Managed and corporate networks* is
about. The device's page has no authentication of any kind - it is a status
page, it accepts nothing and changes nothing, but it does publish the
board's unique id, MAC address and network configuration.

**Or bridge the interface** (`HOST_WINDOWS.md`, *Bridging* and `HOST_LINUX.md`, *Bridging*) and the device becomes a peer on the
real network with a lease from the real DHCP server. Then anything on that
network reaches it directly with no forwarding at all, and a router that
registers DHCP hostnames may even let it be reached as
`http://pico-ncm-<board id>/` - the device asks for that name, and whether
it is honoured is the router's business.

That is the arrangement a device serving a page really wants, and it is also
the one that can upset a network that was not expecting a new machine on it.
**Read `HOST_SETUP.md`, *Managed and corporate networks* before bridging a work machine**, and note that
the bridged arrangement has not been tested on a real host.

### Which port

`ncm_http` listens on 80 by default, so a bare address in the browser's bar
works. Nothing on the host end has to be free for that - the device is a
separate machine with its own address, and the host's own port 80 is
untouched. `cmake -DHTTP_PORT=8080` if some host-side arrangement needs
another, in which case the URL carries it.


### iPerf, and the one trap worth naming twice

`ncm_iperf` listens on **TCP 5001**, which is iPerf 2's default. The same
reasoning as above applies to reaching it: with ICS the host can, nothing
else can, and this document's services dialog forwards the port if something else has
to.

Two things specific to it, and the first costs more time than anything else
in this document:

**Install `iperf`, not `iperf3`.** `ncm_iperf` implements the iPerf *2*
wire protocol. iperf3 is a different protocol on a different default port
(5201) and the two do not interoperate at all. An iperf3 client against the
device does not produce a slow test or a clear error - it produces a
connection that goes nowhere, which looks exactly like the host networking
being misconfigured, so the natural response is to come back to this
document and re-check `HOST_WINDOWS.md`, *Internet Connection Sharing* or `HOST_LINUX.md`, *NAT*. It is not that.

```sh
sudo apt install iperf          # Ubuntu / Debian - note: no 3
brew install iperf              # macOS - likewise
```

On Windows, an `iperf-2.x` binary; the iPerf 3 builds will not do.

**Measure from the host, and know what the ceiling is.** Both chips have
full-speed-only USB, which caps payload at 9728 kbit/s (19 bulk
transactions of 64 bytes per 1 ms frame). A figure of 6 to 9 Mbit/s is the link
working properly. A test run from another machine over wifi measures the
wifi and will usually be worse, which is a property of the path and not of
the device.
