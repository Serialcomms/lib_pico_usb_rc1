# Windows as the host

Setting up a Windows host, and recovering one that has gone wrong.
[HOST_SETUP.md](HOST_SETUP.md) covers the choice between NAT and bridging,
and what applies to all hosts. Abbreviations are in the
[glossary](GLOSSARY.md).

Contents:

1. [Internet Connection Sharing](#1-internet-connection-sharing)
2. [Bridging](#2-bridging)
3. [Two things that look like faults and are not](#3-two-things-that-look-like-faults-and-are-not)
4. [Making the host survive a reboot](#4-making-the-host-survive-a-reboot)
5. [Recovering the machine](#5-recovering-the-machine)
6. [The device's name in Device Manager, and why there is no INF file](#6-the-devices-name-in-device-manager-and-why-there-is-no-inf-file)

---

## 1. Internet Connection Sharing

ICS gives the device an address on `192.168.137.0/24` and NATs its traffic
through the shared connection. This is the recommended arrangement.

1. Plug in the Pico. Press `Win+R`, run `ncpa.cpl`, and find the new
   `Ethernet N` connection with *UsbNcm Host Device* underneath. A yellow
   triangle means the driver has not loaded: go to *Recovering the machine*.

2. Right-click the connection that **has** the internet - Ethernet or
   Wi-Fi, not the Pico - and choose **Properties**, then **Sharing**.

3. Tick **Allow other network users to connect through this computer's
   Internet connection**. In **Home networking connection**, choose the
   Pico's interface. Click OK.

   ![The Sharing tab, with the Home networking connection list open and Ethernet 2 selected](WINDOWS_SELECT_CONNECTION.png)

   Windows warns that it will set the Pico's adapter to `192.168.137.1`;
   that becomes the device's gateway. The internet connection now shows
   *Shared*, and *Unidentified network* on the Pico's connection is normal
   (section 3).

   ![Network Connections after sharing: Main Ethernet shows Internet, Shared; Ethernet 2 shows Unidentified network, UsbNcm Host Device](WINDOWS_NETWORK_UNIDENTIFIED.png)

4. **ICS persistence.** Without this, ICS loses its settings when the
   machine or the service restarts
   ([Microsoft: ICS doesn't work after computer or service restarts](https://learn.microsoft.com/en-us/troubleshoot/windows-client/networking/ics-not-work-after-computer-or-service-restart)).
   Set:

   ```
   HKEY_LOCAL_MACHINE\Software\Microsoft\Windows\CurrentVersion\SharedAccess
       EnableRebootPersistConnection   DWORD   1
   ```

   Set the **Internet Connection Sharing (ICS)** service (`SharedAccess`)
   to **Automatic** in `services.msc`, then turn sharing off and on once.
   Confirmed here: the device then leases on a cold boot with nothing done
   by hand.

   The same article also notes: *"Generally, if there is no traffic on ICS
   for 4 minutes, the service shuts down and does not restart
   automatically."* Not reproduced here: `ncm_ntp` has run for hours with
   only hourly SNTP and ARP. If long idle gaps start failing, suspect this
   first.

The device should now lease a `192.168.137.x` address, and the console
shows a time within half a minute.

**Notes.**

* Some managed builds disable the `SharedAccess` service by policy. If the
  Sharing tab is missing or the tick does not stick, that is why.
* ICS can forget itself after a Windows update or a change of shared
  adapter. Re-tick it.
* Only one connection can be shared at a time.
* In the Sharing tab, *select a private network connection* means the
  inside of the share. It has nothing to do with the firewall's Public or
  Private network category; setting one does not set the other.

### Forwarding a port to the device

Only the host can reach the device behind ICS. To publish a port, the
Sharing tab's **Settings** button opens **Advanced Settings**, and **Add**
opens **Service Settings**: a description, the device's address, the
external port, TCP or UDP, and the internal port. The mapping goes away
with the share.

![Advanced Settings, Services tab, with a Pico Web 8080 entry ticked](WINDOWS_ADVANCED_SETTINGS.png)

![Service Settings for Pico Web 8080: device 192.168.137.64, external port 8080 TCP, internal port 80](WINDOWS_SERVICE_SETTINGS.png)

ICS has no address reservation. In practice the device keeps the same
address, because its MAC comes from the board's unique ID. If it does
move, update the mapping.

`HOST_SERVER_ACCESS.md` has the dialog's quirks, and the warning that a
published page has no authentication.


## 2. Bridging

Read `HOST_SETUP.md`, *Managed and corporate networks* first.

A bridge puts the Pico and the host's Ethernet on one Layer 2 segment, so
the device gets its address from the real DHCP server.

### Enabling bridging

1. `Win+R`, `ncpa.cpl`.
2. Ctrl-select the host's Ethernet and the Pico's interface.
3. Right-click either and choose **Bridge Connections**.

Windows creates a **Network Bridge** adapter and moves the host's IP
configuration to it; the host briefly drops its connection. A static host
address now belongs on the bridge adapter. Windows 11 still does this
through `ncpa.cpl`; Settings has no bridging UI
([Windows Report](https://windowsreport.com/create-network-bridge/)).

Bridging on Windows has broken and been fixed across builds, mostly with
Wi-Fi members and Thunderbolt adapters
([Microsoft Q&A](https://learn.microsoft.com/en-us/answers/questions/1336215/\(windows-11\)-network-bridge-not-showing),
[Microsoft Tech Community](https://techcommunity.microsoft.com/discussions/windowsinsiderprogram/network-bridge-not-working-on-build-22000-100/2581404)).
A bridge that does not appear is usually there in `ncpa.cpl` but disabled.
A UI freeze while creating it is the known Thunderbolt fault; do not retry.

To remove it, right-click **Network Bridge** and choose **Delete**.


## 3. Two things that look like faults and are not

### "Unidentified network" on the host's USB adapter

Windows cannot identify a network with no default gateway, and the ICS
adapter has none - it *is* the gateway. So it always shows as
unidentified. The label is cosmetic.

The consequence can matter: an unidentified network gets the **Public**
firewall profile. At the host, the device's DHCP discovers are unsolicited
inbound UDP to port 67, which Public would drop. Enabling ICS normally adds
firewall rules that allow them. Those rules are ignored where Group Policy
sets *Apply local firewall rules* to **No** for Public, typically on
managed machines; then the device never leases while everything on the
host looks correct.

On this machine, a lease once arrived only after switching the adapter to
Private. Since ICS persistence was fixed, it leases on Public, so that
earlier result was probably a half-configured ICS. Fix persistence first;
try Private only if there is still no lease:

```powershell
Set-NetConnectionProfile -InterfaceAlias "Ethernet 2" -NetworkCategory Private
```

or Settings -> Network & internet -> the connection -> Network profile type.
Then replug. The firewall's dropped-packet log is the only way to confirm
it mattered; a blocked discover appears as:

```
DROP UDP 0.0.0.0 255.255.255.255 68 67 ... RECEIVE
```

Uninstalling the adapter in Device Manager resets the profile to Public.

### A lease that takes far longer on one build than another

Each example has its own USB product ID (section 5 lists them), so
Windows treats it as a new device, which keeps cached driver verdicts
apart. The first plug of a new example creates a new adapter instance,
and ICS takes a while to bind its DHCP server to it.

lib_pico_ipv4's DHCP client retransmits at 4 s doubling to 64 s (RFC 2131
section 4.1), so early discovers are lost and the device can be well into
backoff when ICS is ready: up to a minute before the next discover.

If a lease is still slow, turn ICS off and on with the device plugged in.
Do this after switching to a new example for the first time.

Disabling IPv6 on the host adapter is worth doing (`HOST_SETUP.md`,
*IPv6*), but does not speed up the lease.

Not yet ruled out: a firewall profile that settles late would also drop
early discovers. If a slow lease recurs, check the dropped-packet log
before blaming ICS binding time.


## 4. Making the host survive a reboot

The usual symptom: a working setup is dead after a restart, the device has
link and no address. The cause and fix are ICS persistence, section 1
step 4. Apply that first.

`ipconfig` tells the cases apart. If the Pico's adapter does not show
`192.168.137.1`, ICS has lost its settings. If it does and there is still
no lease, see the firewall profile in section 3.

### The device waits for the host

On a cold boot the device is powered 10 to 20 s before Windows enumerates
it. The device has no enumeration timeout, starts DHCP only on link-up, and
does not arm the watchdog, so the wait costs nothing. A device showing
*waiting for the host to bring the interface up* is behaving correctly.
Once it reads *asking for an address* the host has enumerated it and
enabled the interface, and a fault is further along (`HOST_SETUP.md`,
*When it does not work* step 3).

### If you need the Private profile, it does not survive either

Only relevant if section 3's profile change is needed on your machine.
Setting it in Settings lasts until restart or adapter reinstall, because an
unidentified network has no signature to store it against.

To make it permanent: `secpol.msc` (or `gpedit.msc`) -> **Computer
Configuration -> Windows Settings -> Security Settings -> Network List
Manager Policies -> Unidentified Networks**, **Location type: Private**.

This applies to **every** unidentified network the machine sees, not just
the Pico. Acceptable on a personal development machine; not on a laptop
that meets other networks, or a managed machine. `secpol.msc` is absent on
Windows Home.


## 5. Recovering the machine

**Symptom.** Device Manager shows a yellow triangle on the USB Ethernet
function: *"The drivers for this device are not installed. (Code 28)"*.
The CDC console works, Linux binds the board fine, and reflashing,
replugging and rebooting change nothing.

**Cause.** Windows asks for the Microsoft OS descriptor **once** per vendor
ID, product ID and device version, and caches the result. One failed first
enumeration is permanent for that combination.

The usual way to get there is flashing from the same machine: if the
BOOTSEL mass-storage identity collides with the firmware's, Windows has
already decided these IDs are not a network adapter. This is why no
example uses the BOOTSEL IDs, `2E8A:0003` (RP2040) and `2E8A:000F`
(RP2350).

### Try these in order

**1. Bump the device version.** No registry, no admin rights. A new
version is a new device to Windows:

```sh
cmake -B build -DDEVICE_VERSION=0x0101 ...
```

`ncm_ntp`, `ncm_http`, `ncm_iperf`, `ssh_server`, `msc_flash` and
`msc_disk` have this as a CMake option.

**2. Remove the device record.** Administrator prompt, board plugged in:

```
pnputil /enum-devices /connected /class Net
pnputil /remove-device "<instance ID from the listing>"
```

Replug. This does not clear the cached verdict, so it often does not help
alone, but do it before step 3.

**3. Delete the cached value.** Export first:

```
reg export HKLM\SYSTEM\CurrentControlSet\Control\usbflags\120900070100 ^
            %USERPROFILE%\Desktop\usbflags-backup.reg

reg query  HKLM\SYSTEM\CurrentControlSet\Control\usbflags\120900070100
reg delete HKLM\SYSTEM\CurrentControlSet\Control\usbflags\120900070100 /f
```

The key is vendor ID + product ID + device version in hex, no separators
(`1209` `0007` `0100` above is `ncm_ntp`). The examples use pid.codes test
PIDs under vendor ID `1209`, which are for testing only and must not ship
on a redistributed device:

| Example | Product ID | Example | Product ID |
|---|---|---|---|
| `cdc_serial` | `0001` | `ncm_ntp` | `0007` |
| `hid_joystick` | `0002` | `ncm_sockets` | `0008` |
| `msc_flash` | `0003` | `ncm_webpage` | `0009` |
| `ncm_raw` | `0004` | `ssh_client` | `000A` |
| `ncm_http` | `0005` | `ssh_server` | `000B` |
| `ncm_iperf` | `0006` | `msc_disk` | `000F` |

All use device version `0100` by default. Inside, `osvc` = `01` plus a
request code means the device answered; `00 00` means it did not and will
not be asked again.

Then uninstall the device in Device Manager and replug.
`reg import %USERPROFILE%\Desktop\usbflags-backup.reg` restores it.

### Ghost entries

To show non-present devices, from an Administrator prompt:

```
set DEVMGR_SHOW_NONPRESENT_DEVICES=1
devmgmt.msc
```

then **View -> Show hidden devices**. `pnputil /enum-devices /disconnected`
lists them; `pnputil /remove-device` removes one.

Every example on a board presents the same MAC, and Windows keeps IP
settings per MAC. A static address set by hand for `ncm_raw` can block DHCP
in a later build; removing the ghost adapter fixes that. It does **not**
clear `osvc`, so a Code 28 survives it - go back to the steps above.

### What not to do

* Do not delete anything under `Enum\USB`.
* Do not delete the whole `usbflags` subtree; other devices need their
  quirk flags.
* Do not use a registry cleaner.
* Do not blame the firmware for a Code 28 until the cache is ruled out. A
  host descriptor dumper will read the `0xEE` string even while Windows,
  holding `00 00`, never asks for it.

If the machine is not yours to change, flash the board on another machine.
It then arrives without the BOOTSEL collision.


## 6. The device's name in Device Manager, and why there is no INF file

Windows lists the device as **UsbNcm Host Device**, the description from
the in-box `usbncm.inf`. That is the good outcome: Microsoft's own NCM
driver is bound and no third-party driver is involved.

### The short answer: rename the connection

In Network Connections, rename `Ethernet 2` (or whatever it came up as) to
something like `Pico RP2350`. No certificate, policy or INF, and it
survives a reboot. Uninstalling the adapter loses it.

![Network Connections with the device's connection renamed to Pico RP2350](WINDOWS_NETWORK_RENAMED.png)

Device Manager still shows *UsbNcm Host Device*. The rest of this section
explains why the other routes fail.

### The INF file that would work, and why this project does not ship one

An INF matching `USB\VID_xxxx&PID_xxxx&MI_00` as a hardware ID would
outrank the in-box INF (which matches compatible IDs only) and could reuse
Microsoft's binaries. It is not shipped because:

1. **Unsigned, it does not install** on 64-bit Windows, even with no binary
   of its own.
2. **Authenticode is not enough.** Windows ranks by signature before ID
   match, so beating an in-box driver needs attestation signing, which needs
   an EV certificate.
3. **The IDs are shared test PIDs** (pid.codes, vendor ID `0x1209`).
   Signing a driver package for IDs that anyone may use is not appropriate.

The workarounds - a self-signed root certificate on every machine, or
disabling driver signature enforcement - are far worse than a generic name.

### What the device can actually do

`iProduct` appears as *Bus reported device description* on the Details
tab. It does not change the name under Network adapters. Each example sets
its own (`"Pico USB Ethernet (HTTP)"`, `"(NTP)"`, ...), which shows which
firmware is on a board.

### The result: it does not work, and the reason is structural

The Microsoft OS extended properties descriptor (wIndex `0x0005`) can offer
a `FriendlyName`. Measured on Windows 10, Windows accepts it and writes it
- to the wrong key. The measurement predates the test PIDs, so the key
shows `ncm_http`'s old ID, `2E8A:0012`; it is now `1209:0005`.

```
[...\Enum\USB\VID_2E8A&PID_0012&MI_02\7&a514a58&3&0002]
"FriendlyName"="UsbNcm Host Device"                <- the one that displays

[...\7&a514a58&3&0002\Device Parameters]
"ExtPropDescSemaphore"=dword:00000001
"FriendlyName"="Pico USB Network Device"           <- the one we can reach
```

Extended properties go to `Device Parameters`, where drivers read settings.
Plug and Play shows `FriendlyName` from the instance key one level up,
filled by the in-box INF. Firmware cannot reach it, so no example sets
`ms_friendly_name`. Only an INF with `AddReg` in `DDInstall.HW` can.

### `ExtPropDescSemaphore`: a second cache, and not the one in *Recovering the machine*

Windows marks extended properties as processed per device instance with
`ExtPropDescSemaphore`, separately from `osvc`. Bumping `DEVICE_VERSION`
does not force a re-read. Uninstall the device in Device Manager and
replug; that discards the instance key and the semaphore.
