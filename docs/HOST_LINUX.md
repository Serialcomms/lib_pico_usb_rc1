# Linux as the host

The easiest of the three: one control in the network settings.
[HOST_SETUP.md](HOST_SETUP.md) has the choice between NAT and bridging and
everything that applies to all three hosts. Abbreviations are in the
[glossary](GLOSSARY.md).

Contents:

1. [NAT](#1-nat)
2. [Bridging](#2-bridging)
3. [Mass storage: eject from a remote session](#3-mass-storage-eject-from-a-remote-session)

---

## 1. NAT

The equivalent of ICS, and the easiest of the three hosts to set up.

**Settings → Network**, the wired profile that appeared when the board was
plugged in, then **IPv4 → Shared to other computers**. That is the whole
host setup, and it is confirmed on hardware: `examples/ncm_http` served its
page to a browser on Ubuntu with nothing else changed.

The board arrives as its own connection under **USB Ethernet**, because
`cdc_ncm` has bound to it. The 12 Mb/s is full-speed USB, and is what the
link is.

![Ubuntu Settings, Network panel, with the board listed under USB Ethernet at 12 Mb/s](Ubuntu_network_settings.png)

Open it with the gear icon. The only control that matters is on the **IPv4**
tab:

![The IPv4 tab of the wired connection, with Shared to other computers selected](Ubuntu_network_ipv4.png)

One control, against the registry value, the service startup mode and the
re-seated share that Windows 10 needs for the same result, and none of the
Windows faults have an equivalent here: no sharing service to lose its
settings, no network profile that resets. `HOST_WINDOWS.md` has both, for
the comparison.

The same from the command line, for a headless host or a script:

```sh
nmcli connection add type ethernet ifname enx001122334455 con-name pico \
      ipv4.method shared ipv6.method disabled
nmcli connection up pico
```

Replace `enx...` with the Pico's interface; `ip link` shows it, and it is
the one that appeared when the board was plugged in. `ipv4.method shared` is
the whole thing: NetworkManager puts an address on the interface, runs
`dnsmasq` on it for DHCP and DNS, and sets up the NAT rules. `ipv6.method
disabled` keeps the link IPv4-only, matching what the device accepts - see
`HOST_SETUP.md`, *IPv6*. Check with
`nmcli connection show pico | grep ipv4.method` and
`ip addr show enx001122334455`.

`ipv6.method disabled` is **IPv6 → Disable** on the next tab:

![The IPv6 tab, set to Disable](Ubuntu_network_ipv6.png)

**Details** shows whether it took. The host holds `10.42.0.1`, the address
the device will use as its gateway, and **Remove Connection Profile** at the
bottom is the undo for all of it.

![The Details tab, showing a link speed of 12 Mb/s and the host at 10.42.0.1](Ubuntu_network_details.png)

The other two tabs need nothing changed. **Identity** can rename the
profile (here *Pico RP2350*); leave MAC address and cloned address blank
and MTU automatic. **Security** stays with 802.1x off.

![The Identity tab: profile named Pico RP2350, MAC and cloned address blank, MTU automatic](Ubuntu_network_identity.png)

![The Security tab with 802.1x Security off](Ubuntu_network_security.png)

The interface is named `enx` followed by its MAC, which this library derives
from the board's flash unique id, so the name is stable per board and safe
to put in a script or a udev rule.

Note the subnet: shared mode uses **10.42.0.x** with the host on
`10.42.0.1`, not the `192.168.137.x` Windows ICS picks. The device's address
and the `ncm_http` URL both differ from the Windows instructions in
`HOST_WINDOWS.md`.

By hand, without NetworkManager, the same thing is:

```sh
sudo ip addr add 192.168.137.1/24 dev enx001122334455
sudo ip link set enx001122334455 up
sudo sysctl -w net.ipv4.ip_forward=1
sudo iptables -t nat -A POSTROUTING -s 192.168.137.0/24 -o eth0 -j MASQUERADE
sudo iptables -A FORWARD -i enx001122334455 -o eth0 -j ACCEPT
sudo iptables -A FORWARD -i eth0 -o enx001122334455 \
     -m state --state RELATED,ESTABLISHED -j ACCEPT
```

and then a DHCP server on that interface, for which `dnsmasq` is the least
trouble:

```sh
sudo dnsmasq -d -i enx001122334455 \
     --dhcp-range=192.168.137.10,192.168.137.50,12h \
     --dhcp-option=option:router,192.168.137.1 \
     --dhcp-option=option:dns-server,192.168.137.1
```

The DNS server matters to `ncm_ntp`, which resolves `NTP_SERVER` through
it. None of the `iptables` or `sysctl` settings above survive a reboot.


## 2. Bridging

Read `HOST_SETUP.md`, *Managed and corporate networks* first.

```sh
nmcli connection add type bridge ifname br0 con-name br0 \
      bridge.stp no ipv4.method auto
nmcli connection add type bridge-slave ifname eth0 master br0
nmcli connection add type bridge-slave ifname enx001122334455 master br0
nmcli connection up br0
```

As on Windows, the host's address moves to the bridge. `bridge.stp no` is
deliberate: a host bridge sending spanning-tree frames onto a managed network
is one of the things that gets a port shut, and with two members there is no
loop for STP to protect against anyway.

Removing it:

```sh
nmcli connection down br0
nmcli connection delete br0 bridge-slave-eth0 bridge-slave-enx001122334455
```

The Pico's interface must be up and a member before the device will get an
answer. `bridge link show` lists the members; `ip -br addr` shows where the
addresses ended up.

---

## 3. Mass storage: eject from a remote session

In a remote desktop session, polkit does not count the user as the active
local session. udisks then asks for a password to eject, unmount or power
off the disk. GNOME's "Writing data… should not be unplugged" notice
appears because the unmount runs over about 1.5 s while the prompt is open
(see [USING.md](USING.md), section 14).

To allow these actions without a password for one user (here `pico`), add
`/etc/polkit-1/rules.d/50-udisks-eject.rules`:

```javascript
polkit.addRule(function(action, subject) {
    var allowed = [
        "org.freedesktop.udisks2.eject-media",
        "org.freedesktop.udisks2.eject-media-other-seat",
        "org.freedesktop.udisks2.filesystem-unmount-others",
        "org.freedesktop.udisks2.power-off-drive",
        "org.freedesktop.udisks2.power-off-drive-other-seat"
    ];
    if (subject.user == "pico" && allowed.indexOf(action.id) >= 0) {
        return polkit.Result.YES;
    }
});
```

The rule takes effect at once. Mounting and formatting keep their normal
rules. Releases with polkit 0.105 (`pkaction --version`), such as Ubuntu
22.04 and earlier, read `.pkla` files in
`/etc/polkit-1/localauthority/50-local.d/` instead.

To see the desktop's notices as text, with timestamps:

```sh
dbus-monitor "interface='org.gtk.Notifications'"
```
