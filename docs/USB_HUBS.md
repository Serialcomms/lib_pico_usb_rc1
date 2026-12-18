# USB hubs

A faulty or marginal hub can look exactly like a device fault. The same
hub may work with a keyboard or mouse, which proves little: those
enumerate once and then carry a few bytes of interrupt traffic. A Pico
under development re-enumerates many times a session (reboots, reconnects,
reflashes) and runs bulk traffic, which exercises the hub far harder.

Check the hub before debugging the device.

## Why the hub matters

The RP2040 and RP2350 are full-speed (12 Mbit/s) devices. Behind a
high-speed (480 Mbit/s) hub, every full-speed transfer goes through the
hub's transaction translator (TT) as split transactions.

| Hub type | `bDeviceProtocol` | Behaviour |
|---|---|---|
| Single TT | 1 | One translator shared by all ports |
| Multi TT | 2 | One translator per port |

With a single TT, a device that stalls, reboots or disconnects mid-transfer
can hold up the translator, and other full-speed devices on the hub are
held up too. A multi-TT hub isolates the ports from each other.

## Symptoms

Typical `dmesg` output when the hub is at fault:

```
usb 2-1.1.3: device descriptor read/64, error -110
usb 2-1.1.3: device not accepting address 12, error -71
usb 2-1-port3: unable to enumerate USB device
```

On the device side:

- After a reboot, the device never becomes configured, or becomes
  configured and then drops back to suspended.
- After a reboot, `/dev/ttyACMn`, the network interface or the disk
  doesn't come back.
- It works once or twice, then fails on a later reboot.
- Replugging gives a different result each time.

-110 is a timeout (`ETIMEDOUT`) and -71 is a protocol error (`EPROTO`).
Both mean the host saw no valid response through the hub. A device that
never got control would not enumerate on a root port either.

## Diagnosis

1. Find where the device is in the tree. In a port path such as `2-1.1.3`,
   each dot is one hub level.

   ```sh
   lsusb -t
   ```

2. Check the hub's TT type:

   ```sh
   lsusb -v -d VID:PID 2>/dev/null | grep -E "bDeviceProtocol|bInterfaceProtocol"
   ```

   A multi-TT hub shows `bDeviceProtocol 2 TT per port`, plus an alternate
   interface setting with `bInterfaceProtocol 2`.

3. Watch the kernel log during the test:

   ```sh
   sudo dmesg -w
   ```

4. Move the device to a root port (a path with no dots after the bus, or
   the computer's own ports) and repeat the test. If the failures stop,
   the hub is at fault.

5. Stress test: reboot the device from its console about a dozen times
   (for example the `r` key in `msc_flash`), and replug
   it a few times. A suitable hub shows a clean enumeration every time.

## Hubs tested

| VID:PID | Hub | TT | Result |
|---|---|---|---|
| `1a40:0101` | Terminus Technology (FE1.1s) | Single | Unsuitable: -110 enumeration timeouts after repeated reboots. The same board on a root port enumerates every time. |
| `214b:7260` | Huasheng Electronics USB2.0 HUB | Single | Not yet stress tested |

Linux has quirks for some Terminus hubs, and a single VID:PID covers both
the single-TT FE1.1s and the multi-TT FE1.1. Go by `bDeviceProtocol`, not
by the ID.

## Not a hub fault

Some behaviour that looks like a hub or device failure is the host acting
on purpose:

- **Eject from the file manager sidebar.** The host unmounts the disk and
  `dmesg` shows `detected capacity change from N to 0`. USB stays
  connected and the CDC console keeps working. In `msc_flash` the disk
  comes back with `i`.
- **Power off (udisks).** The host sends SYNCHRONIZE CACHE and then
  START STOP UNIT, and writes to the device's sysfs `remove`. The kernel
  then disables the hub port and leaves it disabled until it sees a
  connect status change. Every function on the device disappears,
  including the console, until it disconnects and reconnects. See
  [USING.md](USING.md), section 14.
- **"Writing data… should not be unplugged" on eject.** Linux clears the
  FAT dirty bit on unmount, so one block is always written; see
  [USING.md](USING.md), section 14.
- **Raspberry Pi 4 / 400 bulk IN lock-up.** This is RP2040 erratum E15,
  handled by `PICO_USB_RP2040_E15_FIX`.

## Choosing a hub

- **Multi TT.** Controllers that support it include:
  - Genesys GL854G
  - Microchip USB2517
  - WCH CH334/CH335 (some variants run in MTT mode)

  Many USB 3 hubs are multi-TT on their USB 2 side; the TI TUSB8042A is
  one example.
- **Self-powered.** A hub with its own supply keeps one board's inrush or
  short circuit from pulling down 5 V on the other ports.
- **Per-port power switching** (optional). A hub that supports it can
  power-cycle a board from the host with `uhubctl`.

Run the `lsusb -v` check on any new hub before using it.
