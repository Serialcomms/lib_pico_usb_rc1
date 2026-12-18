# macOS as the host

Internet Sharing, and reaching the device by name - which on this host is the
only route to it that avoids a terminal.
[HOST_SETUP.md](HOST_SETUP.md) has the choice between NAT and bridging and
everything that applies to all three hosts. Abbreviations are in the
[glossary](GLOSSARY.md).

macOS offers NAT only. There is no bridging, and no way to forward a port
through its interface.

---

## 1. Internet Sharing

* **macOS 12 and earlier:** System Preferences → **Sharing**, and select
  **Internet Sharing** in the list without ticking it yet.
* **macOS 13 and later:** System Settings → General → **Sharing**, and click
  the **i** button beside Internet Sharing
  ([Apple](https://support.apple.com/guide/mac-help/mchlp1540/mac)).

Then:

1. **Share your connection from:** the uplink - Wi-Fi, or the Mac's
   Ethernet.
2. **To computers using** (*To devices using* on macOS 13 and later): tick
   the Pico's interface. It is listed by the firmware's product string, here
   *Pico USB Ethernet (HTTP)*.

   ![Sharing, Internet Sharing selected but off: sharing from Ethernet to Pico USB Ethernet (HTTP)](MAC_SHARING_1.png)

3. Tick **Internet Sharing** and confirm. The settings grey out while
   sharing is on; turn it off to change them.

   ![Sharing with Internet Sharing on, its settings greyed out](MAC_SHARING_2.png)

macOS hands out `192.168.2.x` and NATs out through the chosen uplink.

Apple's warning about the internet connection and the local network sharing
one port applies here
([Apple](https://support.apple.com/kb/PH25327?locale=en_US)): share *from*
Wi-Fi *to* the Pico, or *from* Ethernet *to* the Pico, and not from and to
the same interface.

A Mac that is managed by a device-management service may have Sharing
settings locked out entirely.

**Confirmed working**, November 2026, with `ncm_http`. Three things cost
time getting there:

* **The Mac takes `192.168.2.1`.** Devices start at `.2`. Browse to `.1` and
  you reach the Mac, which has nothing on port 80, and the failure looks
  like the device.
* **Type `http://`.** Given a bare address Safari may treat it as a search
  term and try `www.192.168.2.1`. The scheme stops that, and stops Safari
  trying HTTPS, which the device does not speak.
* **`bridge100` is NAT, despite the name.** macOS bridges its own shared-to
  interfaces and then translates out of them. A device holding
  `192.168.2.x` from the Mac's own DHCP server is behind NAT; a bridged one
  would hold an address from the upstream router.

### Reaching the device by name

`examples/ncm_http` runs an mDNS responder, so the page is at
**`http://rp2350.local/`** and there is no address to find. Bonjour is
native; nothing is needed on the Mac.

This matters more here than elsewhere. Windows has the ICS dialog and Linux
has a lease file, but on macOS the name is the only route to the device that
avoids a terminal. A second board becomes `rp2350-2.local`. Build with
`-DHTTP_MDNS_NAME=` to leave it out.

The name is link-local and does not cross the NAT, so it works from the Mac
and not from the Mac's LAN. `HOST_SERVER_ACCESS.md` covers that, and the answer there is another
host.

### If something goes wrong around sleep

Worth knowing before it wastes an evening, because the mechanism is not
obvious and is specific to this host. Apple's `mDNSResponder` can push TCP
keep-alive settings down into a network function through mDNS resource
records, so that the function holds connections open and wakes the Mac only
when one breaks. It is documented in a supplemental to the NCM
specification rather than in the specification itself, which is why it is
easy to miss - see `NCM_SPEC.md` §7.4, which has the details and notes that
the February 2026 errata archive carries packet captures of it.

This device declares no offload capability of any kind, so it should never
be asked to do any of it, and nothing here needs implementing. The responder
in *Reaching the device by name* above is unrelated: it answers for a host
name only, with no service record. It accepts no offload and the two
mechanisms share nothing but the acronym. But if a
sleeping Mac and this device interact strangely - connections that should
have dropped and did not, or a Mac that will not wake when they do - that
is the area to read up on first, and the answer is more likely to be that
the host expected an offload than that the frame layer is at fault.
