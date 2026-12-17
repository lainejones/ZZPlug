# <img src="docs/zzplug-icon-small.png" alt="" width="72" align="right"> ZZPlug

Plug-and-play USB for the Amiga, on the MNT ZZ9000 and the A314: a small USB
stack for AmigaOS 3.1 or newer.
Plug in a mouse, a keyboard, a game pad or a USB stick and it works: there
is nothing to set up first. ZZPlug does the USB host work itself (port
resets, enumeration, hubs, then a driver for each kind of device), and says
in plain words what it found, and what is wrong when something doesn't work.

It works with two kinds of USB hardware, on their own or both at once.
Devices from both show up in one list, each under its own heading.

### On the MNT ZZ9000

Put a USB 2.0 hub on the ZZ9000's USB port and plug your devices into the
hub. Mice, keyboards and game pads need the hub; USB sticks can also go
straight into the ZZ9000's port. ZZPlug talks to the ZZ9000 firmware's USB
proxy directly.

### On an A314 (new in 0.9)

Plug your devices into the A314's Raspberry Pi; no hub is needed. ZZPlug
talks to the Pi's USB bridge (the `usbhw` service of A314 1.3) directly, in
place of Poseidon's `a314usb.device`. A TerribleFire TF4060's Pi has the same
bridge. Tested so far with a mouse and a WiFi adapter on an A1200's clockport
A314, and a card reader and a WiFi adapter on an A4000's TF4060.

## ZZPlugPrefs

![ZZPlugPrefs on an A4000: a hub, a game pad and a mouse, the pad's details on the right](docs/zzplugprefs.png)

*ZZPlugPrefs on an A4000: a hub with a game pad and a mouse behind it; the pad
is selected and its details are on the right.*

<img src="docs/zzplug-icon.png" alt="The ZZPlugPrefs icon, normal and selected" width="312">

*Its icon: a USB plug under a port. Clicked, the plug goes home and a green
light comes on.*

## What it supports

| Device | What you get |
|---|---|
| USB 2.0 hubs | Everything plugged into them, found and lost as you plug and unplug. Low- and full-speed devices behind a high-speed hub work through its transaction translator. |
| Mice | The pointer and buttons through input.device; the wheel (and a tilt wheel) as NewMouse wheel events, side buttons as NewMouse's 4th and 5th button. ZZPlug reads each mouse's own report layout; a mouse that only sends simple boot reports still gets its wheel and side buttons when it puts them there. |
| Keyboards (boot protocol) | Keys, qualifiers and repeat, through input.device. Caps Lock and its light work like the Amiga's; the Num Lock light stays on (the Amiga's keypad always gives numbers). On a keyboard without a right Windows key, the Menu key is the right Amiga key. |
| Game pads and joysticks (HID) | Joystick port 2 for programs that use lowlevel.library (`ReadJoyPort`), as a CD32 pad: directions plus red, blue, green, yellow, reverse, forward and play. |
| USB sticks (mass storage) | Mounted as `USB0:`, `USB1:`, ... through `zzusbdisk.device`. FAT12/16/32 sticks with an MBR or GPT partition table, or none; CrossDOS (comes with AmigaOS) or fat95. The same stick keeps its unit when it comes back. Each slot of a card reader is its own unit, and a card pulled out, put in or swapped is noticed. A stick formatted NTFS or exFAT is listed with what it has, so you know to reformat it as FAT32. Amiga disks (a CF card or stick with an RDB, as HDToolBox makes) mount each partition under its own name (`CF0:`; `CF0_1:` if the name is taken), with the filesystem already in the system (FFS, PFS3, SFS) or else the one stored in the RDB. |
| WiFi adapters (new in 0.9.6) | A D-Link DWA-131 rev A1 (Realtek RTL8188SU/RTL8192SU, 07D1:3303) as `zzwifi.device`, an Ethernet-style SANA-II device for PrismNet, Roadshow and other stacks. **ZZWiFi** (in `SYS:Prefs`) lists the networks and saves the ones to join; ZZPlug joins by itself and again when the connection drops. WPA2-PSK (AES) and open networks; not WPA3-only, Enterprise or WEP. Needs Realtek's firmware, which comes in the package (see Licence). |

Anything else is listed by `ZZPlug LIST` and in ZZPlugPrefs as found, with no
driver for it yet.

## Compared with Poseidon

Measured on an A4000 (TF4060, AmigaOS 3.2) with a powered USB 2.0 hub on the
ZZ9000's port and nothing else plugged in: free memory (`Avail FLUSH`) with
neither running, then with one of them started. ZZPlug 0.9.6 was measured
with ZZ9000 firmware 3.0 and the A314 bridge connected; Poseidon with
firmware 2.9.

| | ZZPlug | Poseidon 4.5 + `zzusbhw.device` 2.1 |
|---|---|---|
| Memory while running | 423 KB (fast RAM); 17 KB more with a WiFi adapter joined | 1,781 KB (fast RAM) |
| Tasks | 1 | 6 |
| Files | `C:ZZPlug` (140 KB); ZZPlugPrefs and ZZWiFi are optional | poseidon.library, the hardware driver, one class file per kind of device, Trident, the stack loader |
| Setting up | None: start it and plug in | Trident: find the hardware, add the classes, save |
| Also drives the A314's Pi | Yes, in the same 423 KB | Needs a second hardware driver |

The Poseidon figure is a real install's saved setup, which loads all 24 of its
classes. With only the hub, HID and mass storage classes it would need less:
those three, the library and the driver come to 343 KB on disk. Each figure includes about
142 KB that any program started with `Run` costs on that A4000: mostly the
128 KB default stack, which each of Poseidon's tasks also gets. Poseidon does
far more: audio, printers, network adapters, serial adapters, cameras, and
many more USB cards. ZZPlug is smaller because it only drives the ZZ9000 and
the A314, and only mice, keyboards, game pads, sticks, hubs and one kind of WiFi adapter.

## Needs

- AmigaOS 3.1 or newer and a 68020 or better.
- lowlevel.library for game pads; CrossDOS (`L:CrossDOSFileSystem`) or fat95
  (`L:fat95`) for USB sticks.

**On the ZZ9000:**

- An MNT ZZ9000 (Zorro II or III) with **firmware 2.8 or newer**, which has
  the USB proxy protocol version 2.
- Mice, keyboards and game pads need a USB 2.0 hub between them and the
  ZZ9000: they are low-speed devices, and the ZZ9000's own port doesn't talk
  to them directly. USB sticks work with or without the hub.
- ZZPlug can't share the port with another USB stack. If one is running on
  the ZZ9000's port, ZZPlug says so and does not start.

**On an A314:**

- The `usbhw` service on the Pi: A314 1.3 or later (`install-pi.sh`), or
  tfpi 1.5 on a TF4060. On a Pi Zero, the device goes in the port marked
  "USB" (through an OTG adapter), not "PWR IN".
- An a314.device with the A314 memory functions in memory: loaded by the
  card, or opened by a314fs (PI0:) and the like, before or after ZZPlug starts
  (ZZPlug looks again every 5 s and never loads it from `DEVS:` by itself),
  or `ZZPlug.a314` set to `on` (see Settings, below).
- Poseidon's `a314usb.device` must not be using the bridge.
- Details, and what has been tested so far:
  [docs/a314-backend.md](docs/a314-backend.md).

## Installing

Download `ZZPlug-<version>.lha` (or the `.adf` install floppy) from the
[releases](https://github.com/lainejones/ZZPlug/releases), unpack it and
double-click **Install_ZZPlug**. It copies ZZPlug to `C:`, ZZPlugPrefs and ZZWiFi to
`SYS:Prefs` and the WiFi firmware to `DEVS:ZZPlug`, puts the README and the test tools in a ZZPlug drawer, starts
ZZPlug at boot from `S:User-Startup` and starts it now. Run it again to
update or to remove ZZPlug.

By hand instead:

1. Copy `ZZPlug` to `C:` and `ZZPlugPrefs` (with its icon) to `SYS:Prefs`.
2. Add this to `S:User-Startup`:

   ```
   ;BEGIN ZZPlug
   Run >NIL: C:ZZPlug START QUIET
   ;END ZZPlug
   ```

3. Reboot.

## Using it

```
ZZPlug                   what is plugged in (from the running ZZPlug)
ZZPlug LIST VERBOSE      the same with addresses, speeds, interfaces and endpoints
ZZPlug START [QUIET]     run it (from S:User-Startup, with Run >NIL:)
ZZPlug STOP              stop it (refused while a USB disk is mounted)
ZZPlug DIAG [ALL]        the ZZ9000 firmware's USB diagnostic page, read only
ZZPlug DUMP [SECS=n]     record a device ZZPlug does not know yet (see below)
ZZPlug RESET             one root-port reset and its diagnostic record (ZZPlug stopped)
ZZPlug WIFI [SCAN|JOIN]  the WiFi: how it is doing, the networks around, join now
ZZPlug WAIT=n            wait up to n seconds for ZZPlug and its devices (S:User-Startup)
```

**ZZPlugPrefs** shows what is plugged in and what ZZPlug does with each
device, kept current while it is open; click one for its details. It also
starts and stops ZZPlug, chooses the filesystem for FAT sticks and shows the
game pad live. Save keeps the settings, Use keeps them until the next reboot.

Both windows have the usual prefs-editor menus (right mouse button):
**Project** - About, Save (Amiga-S), Use (Amiga-U), Quit (Amiga-Q, the same
as Cancel); **Edit** - Reset to defaults (Amiga-D), Last saved (Amiga-L),
Restore (Amiga-R, the settings as they were when the window opened). The
main window's **ZZPlug** menu starts and stops ZZPlug, opens the game pad
window (Amiga-B) and records a device. On a 640x200 screen the windows use a
tighter layout so they fit.

**Buttons...** opens the game pad window: every pad plugged in, and which of
its buttons plays each Amiga button. Press **Set** on a row, then the pad's
button; **Learn all** goes through the seven in turn, **Built-in** goes back to
ZZPlug's own layout. A light shows each row while its button is held. Each
kind of pad keeps its own layout.

![The game pad window with an N64-style pad: A is fire](docs/gamepad-window.png)

### WiFi and ZZWiFi (new in 0.9.6)

ZZPlug drives one kind of USB WiFi adapter: the **D-Link DWA-131 rev A1**
(Realtek RTL8188SU/RTL8192SU, USB ID 07D1:3303), on the ZZ9000 behind a USB
2.0 hub. It needs Realtek's firmware, `rtl8712u.bin`, which comes in the
package; the installer puts it in `DEVS:ZZPlug`.

**ZZWiFi** (in `SYS:Prefs`) chooses the networks to join:

![ZZWiFi on an A4000: the adapter joined to a saved network, the networks around listed](docs/zzwifi.png)

*ZZWiFi on an A4000: the adapter has joined the saved network; one
neighbour's network name is blanked out here.*

1. Plug the adapter in and open ZZWiFi. The top line names the adapter
   and what it is doing (for example "joined homelan"). The list shows the
   networks around: signal, channel, security and name. Networks you saved
   are marked "saved". **Scan** looks again.
2. Click a network, or type its name under **Network** for a hidden one.
   Then type its password under **Passphrase**.
3. **Save** keeps it for good (`ENV:` and `ENVARC:`), **Use** keeps it until
   the next reboot, **Cancel** changes nothing. **Forget** drops the
   selected network. Up to 16 networks can be saved.

ZZPlug then joins the first saved network it finds, by itself, at boot too,
and joins again when the connection drops. The password itself is not
stored: only the WPA2 key worked out from it, in `ENVARC:ZZPlug.wifi`. That
key still lets anyone join the network, so keep the file to yourself.
Working out the key takes about a second on a 68060 and about 20 seconds on
a 14 MHz 68020.

What works: WPA2-PSK (AES/CCMP) and open networks (open ones are untested
so far). Not supported: WPA3-only, WPA2-Enterprise and WEP networks. A
WPA2/WPA3 network joins with WPA2.

From a Shell:

```
ZZPlug WIFI            how the WiFi is doing, and the last list of networks
ZZPlug WIFI SCAN       look for networks now
ZZPlug WIFI JOIN       try to join a saved network now
```

**The network side:** the adapter is `zzwifi.device`, unit 0, an
Ethernet-style SANA-II device, for PrismNet, Roadshow or another TCP/IP
stack. Until ZZPlug has joined, frames sent to it are dropped, as with an
unplugged cable; only the last DHCP request is kept, and sent once joined. Tested with PrismNet (DHCP at boot) and Roadshow on an
A4000. To have it at boot with DHCP under PrismNet:

1. Start ZZPlug **before** the network stack in `S:User-Startup`, and wait
   for it. The installer puts ZZPlug's lines at the end, so move them up by
   hand:

   ```
   Run >NIL: C:ZZPlug START QUIET
   C:ZZPlug WAIT=20 >NIL:
   ```

   `WAIT` returns once ZZPlug has started the adapter, or after 20 seconds.
2. Make `ENVARC:PrismNet/interfaces/wifi0` with:

   ```
   DEVICE=zzwifi.device UNIT=0
   CONFIG=DHCP
   STALL=10000
   ```

3. Give PrismNet more than `START`'s 10 seconds to come up: with a second
   interface it can need about that long at boot.

The address arrives a few seconds after ZZPlug joins. With a fixed address
instead:

```
PrismNet:  NetCtl IFUP wifi0 DEVICE=zzwifi.device ADDRESS=a.b.c.d NETMASK=...
Roadshow:  AddNetInterface <a file with device=zzwifi.device and the address>
```

### Settings (ENV:, saved to ENVARC: by ZZPlugPrefs)

| Variable | Meaning |
|---|---|
| `ZZPlug.dostype` | The DosType FAT sticks mount with: `0x4D534400` CrossDOS (the default), `0x46415400` fat95. |
| `ZZPlug.padbuttons.VVVV-PPPP` | Which of the pad's buttons does what, for one kind of pad (its USB vendor and product ID, e.g. `ZZPlug.padbuttons.0079-0006`): the pad's button numbers for red, blue, green, yellow, reverse, forward, then the rest (`0` leaves one as it is). Read when a pad is plugged in; ZZPlugPrefs' Learn saves it for the pad that is plugged in. |
| `ZZPlug.padbuttons` | The same for every pad that has no setting of its own. |
| `ZZPlug.a314` | The A314 USB bridge: `on` always tries it, `off` never does. If it isn't set, ZZPlug uses the bridge once a314.device is in memory (it looks again every 5 s, so a314fs opening it after ZZPlug started is fine). ZZPlug never loads a314.device from `DEVS:` on its own. |

## Known limits

- **With ZZ9000 firmware older than 3.0, a hub plugged in when the Amiga is
  switched on is not found until it is unplugged and plugged in again.** A
  warm reboot keeps it. The firmware's USB start-up caused this
  ([zz9000-firmware#194](https://github.com/BlitterStudio/zz9000-firmware/issues/194));
  it is fixed from firmware 3.0.0-rc2 on
  ([#436](https://github.com/BlitterStudio/zz9000-firmware/pull/436), tested
  on an A4000 with a Belkin hub).
- **Tested with USB 2.0 hubs only.** A USB 1.1 hub may not work with mice
  and keyboards behind it. Tested: Belkin F4U020 (Terminus, 1A40:0101) and
  Genesys GL850G (05E3:0608). Mice and keyboards behind a GL850G need
  ZZPlug 0.8.3 or newer: the hub reports the longest TT think time, and the
  firmware's split scheduling then missed every reply.
- **ZZFwUpdate and USB share one buffer on the card.** ZZPlug 0.8.2 and newer
  pause their USB requests while ZZFwUpdate runs; older versions could
  overwrite part of the firmware being uploaded, and the card then fails to
  start. With 0.8 or 0.8.1, run `ZZPlug STOP` before ZZFwUpdate. Poseidon's
  zzusbhw.device uses the same buffer, so quit Poseidon before a firmware
  update as well.
- Games that read the joystick hardware directly don't see a USB pad; programs
  that ask lowlevel.library do (system-friendly games, CD32 titles, emulators).
- Keyboards are driven in boot protocol: their extra keys (media, power) are
  not. The wheel only scrolls in programs that understand NewMouse wheel
  events (most current ones do).
- **WiFi: one adapter so far**, the D-Link DWA-131 rev A1 (RTL8188SU/RTL8192SU).
  Other Realtek chips (RTL8188EU, RTL8192CU, ...) and other makes need drivers
  of their own. WPA2-PSK only (and open networks, untested): not WPA3-only,
  WPA2-Enterprise or WEP. Frames the access point bundles together (A-MSDU)
  are dropped; ordinary traffic doesn't use them. Through an A314 it
  needs a newer USB bridge on the Pi than A314 1.3's: it comes with ZZPlug, in
  the `Pi` drawer (`sh install-bridge.sh` on the Pi). With an older one ZZPlug
  says so and the WiFi stays off. If the A314 drivers load after the network
  stack, the stack has to wait for zzwifi.device (PrismNet 1.0.21 does).

## A device that doesn't work yet

ZZPlug can record what a device it doesn't know sends, so a driver can be
written for it without having one here. Plug the device in, open
ZZPlugPrefs and press **Record a device...** (or run `ZZPlug DUMP` in a
Shell). A window says what to do: press each button, move each stick or
wheel, one at a time, for 30 seconds. The recording is saved as
`RAM:ZZPlug-dump.txt`.

[Open a device report](https://github.com/lainejones/ZZPlug/issues/new?template=device-report.yml):
the form asks for the device, what you pressed in which order, and the file.

The file holds every device's descriptors (device, configuration and HID
report descriptors) and each report that changed while recording, from the
devices ZZPlug drives and from HID devices it doesn't. Recording changes
nothing: a mouse keeps working meanwhile.

```
ZZPlug DUMP [SECS=n] [TO=file]     record for n seconds (default 30) into file
```

## Test tools

- `JoyTest [PORT=n] [SECS=n]` prints what lowlevel.library reads from a
  joystick port as it changes.
- `KeyTest [SECS=n] [TO=file]` opens a window and records every key it gets:
  raw code, up or down, qualifiers and the character.

## Building

The Amiga programs are built with amiga-gcc (bebbo) in WSL; `build.ps1`
builds `out/ZZPlug`, `out/ZZPlugPrefs`, `out/ZZWiFi`, `out/JoyTest` and `out/KeyTest`.
`dist.sh` also needs Realtek's `rtl8712u.bin` and its licence in `firmware/` (not in git; see `firmware/README.txt`).
`dist.sh` stages the release drawer in `dist/` (the committed icons in
`icons/`, the installer and package README from `dist-src/`);
`tools/mkadf.sh` makes the install floppy from it. The `.lha` is made on an
Amiga (`LhA -r a ZZPlug-<version>.lha ZZPlug ZZPlug.info`) so the files keep
their protection bits.
`test.ps1` builds and runs the host tests: the USB core, hubs, the HID and
mass-storage code and the game pad mapping against a simulated bus, on the PC.

## Licence

GPL-3.0-or-later. See [LICENSE](LICENSE).

The release package also holds Realtek's WiFi firmware `rtl8712u.bin`, from the
linux-firmware collection, unchanged and under Realtek's own licence
(`LICENCE.rtlwifi-firmware.txt` next to it). It is not part of ZZPlug and not under the GPL.

## Credits

The USB proxy protocol is the ZZ9000 firmware's, documented in
`docs/usb-proxy-protocol.md` of
[BlitterStudio/zz9000-firmware](https://github.com/BlitterStudio/zz9000-firmware).
The ZZ9000 is by MNT Research.
