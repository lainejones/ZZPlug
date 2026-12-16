# The A314 USB bridge backend

ZZPlug can drive USB devices that are plugged into the Raspberry Pi of an
A314, or of a TerribleFire TF4060. It talks to the Pi's `usbhw` service, the
USB bridge in the A314 project: upstream since **A314 1.3** (5 Dec 2026,
[niklasekstrom/a314](https://github.com/niklasekstrom/a314) commit `7480e0e`,
`Software/usbhardware`), first on erique's `tf4060` branch. This is the same
service Poseidon's `a314usb.device` uses, so Poseidon is not needed. The
ZZ9000's port and the bridge run at the same time, on one bus.

**Status (2026-12-06): built, and host-tested against the real Pi-side code
(the same as A314 1.3's). The ZZ9000 path is unchanged on the A4000.
On the A1200's clockport A314 (A314 1.3 `usbhw`) a Logitech mouse plugged
into the Pi is found through the bridge and moves the pointer. Wheel,
keyboards, pads and sticks have not been tried on hardware (button reports
arrive; their effect on screen was not seen).** On Laine's A4000, the TF firmware 0.8.0 a314.device gives a yellow
guru as it opens, so the hardware test waits for new TF firmware. See
[What is tested](#what-is-tested) and
[First hardware attempt](#first-hardware-attempt-2026-11-25-evening-blocked).

## a314usb.device and ZZPlug (checked 2026-12-06)

- `a314usb.device` is a **Poseidon hardware driver** (a `usbhardware.device`
  for Poseidon 4.5): it shows Poseidon a root hub whose ports hold the Pi's
  USB devices, and Poseidon's class drivers do the rest. It does not hand
  whole devices to the Amiga in any way of its own.
- Under it is the Pi's `usbhw` service (`usbbridge.py`), a transfer engine
  for libusb with its own small protocol (`usb_protocol.h`). ZZPlug speaks
  that protocol itself (`a314usb.c`), so it takes the place of
  `a314usb.device` + Poseidon: a new root of ZZPlug's bus, not a bridge on
  top of Poseidon.
- A314 1.3's `usbbridge.py`, `usb_protocol.py` and `a314d.py` are
  **byte-identical** to the tf4060-branch copies in `test/a314bridge/upstream`
  that `test/a314test.c` runs, so the host tests cover 1.3's Pi side as it is.
  The a314.device memory functions (LVO -48 AllocMemA314 .. -66 ReadMemA314)
  are the same too. a314d and a314.device did not change between 1.2.3 and 1.3
  (only the version string), so a Pi on 1.2.3 needs just the `usbhw` service
  added: `usbbridge.py` + `usb_protocol.py` in `/opt/a314`, `pyusb` in the
  venv, the udev rule, the Logitech blacklist and the `usbhw` line in
  `a314d.conf` (a314d reads it only at start, so a314d restarts).

## How it works

```
 ZZPlug core (core.c: enumeration, hubs)     drivers (daemon.c, msd.c)
        |                       |
   root 0: ZZ9000           root 1: A314
   mailbox.c                a314usb.c  (the bridge protocol, portable C)
   (USB proxy v2)           a314link.c (a314.device: stream + A314 memory)
                                 |
                       a314d on the Pi -> usbbridge.py -> libusb
```

- **Roots.** A `zzp_bus` holds up to two roots, one for each transport. Each
  root has its own USB addresses, so address 1 on the ZZ9000 and address 1 on
  the bridge are different devices. Device numbers are unique across the bus.
  Drivers (mouse, keyboard, pads, hubs, sticks) find the right transport
  through `zzp_transport_of()`.
- **The bridge looks like a hub.** Linux on the Pi has already enumerated
  everything. The bridge shows the Amiga a 4-port full-speed hub at address 1,
  with Linux's devices on its ports. Hubs on the Pi are not passed on. So
  ZZPlug's ordinary hub code drives it. The root is not reset or given an
  address (`root_addr = 1`). A port reset makes the device on that port answer
  at address 0, and `SET_ADDRESS` gives it its Amiga-side address. The bridge's
  status endpoint reports plugging, which makes ZZPlug rescan, as with any hub.
- **Speeds.** The bridge's port status has no speed bits, and the Pi talks to
  the device at its real speed. ZZPlug shows these devices as "on the Pi"
  instead of a speed. No split transactions are involved.
- **Transfers.** Control and bulk data go through a 4 KB buffer of A314 memory.
  A bulk transfer longer than 4 KB goes in pieces of whole packets, and a
  short IN piece ends it. One ZZPlug stick read of 16 KB is four round trips.
  Interrupt IN transfers wait on the Pi until the device sends something, and
  their data comes back in the reply. That maps onto ZZPlug's periodic calls:
  ARM sends the request, REAP looks for the reply, STOP aborts it on the Pi.
- **Wake-up.** A reply from the Pi signals the daemon (the read port's signal
  is in its `Wait`). The 20 ms tick is the fallback, as on the ZZ9000.

- **WiFi needs a newer bridge.** The bridge handles one request at a time, and
  a bulk read with nothing to read waits 5 s in A314 1.3, with everything else
  behind it. Our changed bridge (branch `usb-bulk-poll` of the A314 fork, copied
  to `test/a314bridge/bulkpoll`) has two additions: a poll flag that answers
  NAK after a few ms, and a real device reset at a port reset. Without the
  reset, the adapter refuses its firmware after an Amiga reboot
  (`waiting for the IMEM check`), because the Pi keeps it powered and it
  still runs the old one. ZZPlug reads the hub's `bcdDevice`: below 1.01 the
  WiFi stops with "the USB bridge on the A314's Pi (usbbridge.py) is too old
  for WiFi"; everything else works as before.

## When it is used

- ZZPlug uses a314.device only once it is **in memory**: put there by the
  card's ROM, or opened by a314disk, a314fs and the like. If it is not there
  at START, the daemon looks again every 5 s and adds the bridge when it
  appears (0.9.2; at boot the PI0: mount can return before a314fs has opened
  it). It never loads it
  from `DEVS:` by itself, because that would run a314.device's hardware probe at
  every ZZPlug start, on machines that never asked for it. `ENV:ZZPlug.a314`
  set to `on` makes it try anyway; `off` turns the bridge off.
- No a314.device, or `off`: ZZPlug says nothing about the A314, and behaves
  exactly as before.
- a314.device is there but the bridge can't be reached: plain `ZZPlug LIST`
  says nothing about it. `LIST VERBOSE` and ZZPlugPrefs show the reason under
  the A314 heading. The reasons are:
  - "the Pi has no usbhw service, or another program uses it": a314d answers
    an unknown service and a second client the same way.
  - "Poseidon's a314usb.device has the A314 USB bridge": `a314usb.device` is open.
  - "this a314.device is too old for the USB bridge": the device has no
    memory functions. Its library vector table is shorter than LVO -66, and
    calling one would crash.
  - "waiting for the Pi to answer": the connect is still out.
- The daemon checks every 5 s. A Pi that comes up later is found and scanned
  without restarting ZZPlug.
- A connect is sent once and then only checked. With the Pi off, a314.device
  can take 20 s to answer (older ones maybe never), and the daemon never blocks
  on it. A write that doesn't come back within 2 s, or a reply missing for
  8 s, drops the stream. The devices on the bridge go away until the next
  connect.
- On `ZZPlug STOP` the stream is reset. The Pi gives the devices back to their
  Linux drivers and frees the A314 buffer.

## What is tested

| What | How | Result |
|---|---|---|
| The ZZ9000 path after the change (core, hubs, split routes, sticks, HID) | `test.ps1`: `test/simtest.c`, the simulated bus as before | passes, unchanged |
| The A314 transport against the **real** Pi side | `test.ps1`: `test/a314test.c` runs upstream `usbbridge.py` and `a314d.py` unchanged (copied to `test/a314bridge/upstream`, CC0, commit `da43d8f`) under python3. A fake pyusb (`test/a314bridge/fakeusb`) holds a boot mouse and a bulk-only flash drive. The test plays a314d and the A314 memory on a socketpair, using a314d.py's `-ondemand` mode. | passes (8 runs in a row) |
| ...both roots on one bus | the simulated ZZ9000 (hub, mouse, stick) and the bridge (hub, mouse, stick): six devices, separate addresses, the ZZ9000's side untouched | passes |
| ...enumeration through the bridge's hub | names, IDs, serial, interfaces; on the "Pi" the mouse is configured and taken from its Linux driver | passes |
| ...interrupt reports | ARM, NAK while nothing has come, a report with its bytes, STOP aborts on the Pi, a report sent while stopped is kept for the next ARM | passes |
| ...mass storage through the 4 KB buffer | `zzp_msd_init`, 16 KB reads and writes (four pieces each), read back identical, the last block | passes |
| ...plugging on the Pi | unplug: the hub's status endpoint reports the port, a rescan drops it; plug: reported, found again, data still there | passes |
| ...looking for bulk data (WiFi) | with the changed bridge: a quick NAK, then 1000, 8192 and 9100 waiting bytes read whole; a port reset resets the device. With A314 1.3's own bridge (`ZZP_BRIDGE=upstream`): refused at once | passes |
| WiFi on the A4000 (2026-12-16) | DWA-131 on pi4k's USB port: 150 of 150 pings, 1 MB each way identical (76 KB/s in, 58 KB/s out), four reboots in a row with the firmware started again | works; PrismNet does not pick the adapter up at boot yet, because the A314 drivers load after it |
| ...the bridge going away | disconnect: the mouse goes back to Linux and the buffer is freed; reconnect at the next root check; a killed bridge gives `XS_STALE` (the daemon rescans) and the root says why | passes |
| ...a connect the Pi doesn't answer | never waited on, checked again at the next root check, then the reason; no new try for 5 s | passes |
| The Amiga binary | `build.ps1`, amiga-gcc, no warnings | builds |
| Start-up with neither board | Copperline A1200, KS 3.2.3: `ZZPlug LIST`, `LIST VERBOSE` with `ZZPlug.a314=on`, and `START` (no a314.device there) | "no ZZ9000 found", no crash |

## Not tested yet

- **On hardware only a mouse has gone through the bridge** (A1200, see
  below): enumeration, control transfers through A314 memory and interrupt
  reads work. Bulk transfers (sticks), unplugging on the Pi, the timeouts and
  a Pi that dies mid-run have not run on hardware.
- **Mouse movement with this build on the ZZ9000.** On the A4000 the scan
  and the drivers matched 0.8.3 (hub and PixArt mouse, 0 errors), but nobody
  moved the mouse during that run.
- Wake-up timing (mouse feel) over the bridge, and the speed of sticks through
  the 4 KB buffer. Expect it to be much slower than the ZZ9000.
- Keyboards and game pads on the bridge. They use the same paths as the mouse
  (interrupt IN plus control requests) but have not been tried.
- What the Pi does with low-speed devices, or with a hub between the Pi and a
  device. Linux handles both; the bridge never shows the hub.
- Poseidon coexistence: only the `a314usb.device`-is-open check is in place.
- A Pi that dies in the middle of a transfer with an old a314.device: the
  link gives up after its timeouts and leaves a314.device alone. Expect a
  frozen daemon for up to 8 s.

## On the A1200's clockport A314 (2026-12-06)

- Branch `feature/a314usb`. The A1200 (68030, OS 3.2.3) has a clockport A314;
  its Pi (`a314cp`, Pi Zero 2 W) runs a314 1.2.3, **no `usbhw` service yet**,
  and nothing is plugged into its USB port. Its a314.device says
  "1.0 (25 Aug 2018)" (upstream's version string; the code is current) and is
  in memory, because the harness and PrismNet use it.
- `RAM:ZZPlug-a3 LIST VERBOSE` (no ZZ9000 in this machine): ZZPlug opened
  a314.device, found the memory functions, sent the CONNECT to `usbhw`, got
  it refused and said "the Pi has no usbhw service, or another program uses
  it". rc 5, no crash, the harness and the other A314 streams carried on.
  **This is the first time `a314link.c` ran on real hardware.**
- Then `usbhw` was added on the Pi (A314 1.3's `usbbridge.py` +
  `usb_protocol.py`, pyusb 1.3.1, udev rule, Logitech blacklist, the line in
  `a314d.conf`) and a Logitech M90 mouse (046D:C05A, low speed) went into the
  Pi Zero's "USB" socket through an OTG adapter (the "PWR IN" socket is power
  only: nothing shows up there).
- `LIST VERBOSE`: the bridge's 4-port hub, the mouse on port 1 "on the Pi",
  30 transfers, 0 failed.
- `START`: the mouse is driven in report protocol. Moved by hand: 244 reports,
  0 errors, 279 requests to the Pi, 0 late, 0 streams lost; the pointer went
  from 639,431 to 36,500 (read with NetHarness POINTER), the way it was moved.
- One control request the mouse stalls after the bridge sets it up ("Pipe
  error" in `/tmp/usbbridge.log`; most likely SET_IDLE). ZZPlug carries on.
  The bridge puts HID interfaces in boot protocol as it claims them; ZZPlug
  then sets report protocol, and the C05A follows it.
- Clicks (left, right, left, mouse held still) came through as 14 more
  reports, the last with no button down. Whether input.device got the right
  button codes was not seen: no monitor was attached.
- `ZZPlug STOP`: stopped at once; the bridge logged "Client disconnected" and
  gave the mouse back to Linux's usbhid.
- Not tried: the wheel, mouse feel, a keyboard, a stick, unplugging on the
  Pi, a Pi that goes away mid-run.

## On the TF4060 in the A4000 (2026-11-25)

- The A4000 has `DEVS:a314.device` **1.0 (25 Aug 2018)**, 10,224 bytes. It is
  not in memory (nothing has opened it since boot), so this ZZPlug leaves the
  A314 alone there. The current tf4060-branch a314.device is "1.1 (11 Nov
  2026) Terriblefire / TF4060". The TF variant supports AbortIO, notices a
  dead Pi within about 5 s, and gives up on an unanswered connect after about
  20 s.
- **Does usbhw need new TF4060 firmware?** Not as far as the code shows.
  `usbbridge.py` uses only a314d's ordinary messages (CONNECT, DATA, RESET,
  READ_MEM and WRITE_MEM), the same ones a314fs and a314disk use. The Amiga
  side uses the stream commands and the A314 memory functions. On the TF4060
  the A314 memory is the FPGA's SRAM at the card's config base + 0x400, about
  15 KB, and the interrupt register is at + 0x3F4. Neither is new for USB. So
  what is needed is the Pi side (tfpi 1.5: `usbbridge.py`, a314d) and an
  a314.device built for the TF4060. Whether TF firmware 0.8.0 noearlyas has
  everything that a314.device 1.1 expects is **not verified**.
- pi4k (Pi Zero 2 W) was updated to tfpi 1.5 on 2026-11-25. `usbhw` is in
  its a314d.conf, and the udev rule and the Logitech blacklist are in place.
  Nothing is plugged into its USB yet. Its one micro-USB port needs an OTG
  adapter or a hub. Whether tfpi 1.5 also brings an Amiga-side a314.device
  for the TF4060 hasn't been checked; the A4000 still has the 2018 one in
  `DEVS:`.

### First hardware attempt (2026-11-25, evening): blocked

- **Amiga side.** TF firmware 0.8.0 noearlyas has a `TF4060:` volume with
  `a314/Devs/a314.device` (the TF build, 7,992 bytes). Opening it on the A4000
  gives a **yellow guru**, reproduced twice. The first time (20:05) was
  `Version` without `FILE`. The second (about 20:11) was the deliberate test,
  with Laine's OK: stop 0.8.3, `SetEnv ZZPlug.a314 on`, load that a314.device.
  - Each time a smart-plug power cycle brought the machine back. The plug
    powers pi4k too, which is why pi4k restarted; nothing shows that the crash
    itself cuts the Pi's power.
  - The second time a314d logged no Amiga traffic before the crash, so the
    crash happens on the Amiga while the TF a314.device starts up, before any
    stream exists.
  - **ZZPlug's A314 code has therefore never run on hardware.**
  - **Blocked** until there is TF4060 firmware with A314 USB support that
    boots on this NTSC A4000 (0.8.5 boot-loops it). Don't retry with 0.8.0, and
    don't set `ZZPlug.a314=on` on the A4000.
  - The `DEVS:a314.device` of 2018 is not a TF build; ZZPlug leaves it alone.
- **Pi side.** The receiver, and then the Belkin hub, failed on pi4k's port
  with `error -71`: every descriptor read failed and Linux enumerated nothing.
  It looks like power or contact trouble. A PixArt mouse (093A:2510) plugged
  straight in **does** enumerate, so the Pi side is ready.
- **The ZZ9000 path with this build** was tested on the A4000 before all this:
  `LIST VERBOSE` and the daemon gave the same output and counts as 0.8.3. 0.8.3
  was put back afterwards.

## Trying it on hardware

1. On the Pi: A314 1.3 or later (`install-pi.sh`), or on a TF4060 tfpi 1.5.
   Check that `usbhw` is in `/etc/opt/a314/a314d.conf` and that
   `/etc/opt/a314/usbbridge.conf` lets the device through (`*` by default).
   The udev rule is made from that file's filters when `install-pi.sh` runs.
2. On the Amiga: a314.device in memory (on a TF4060 the card's build), or
   `SetEnv ZZPlug.a314 on`, and Poseidon's `a314usb.device` not open.
3. `ZZPlug LIST VERBOSE`. You should see "A314 USB bridge (usbhw on the Pi)",
   then the bridge's heading with its 4 ports and the Pi's devices on them.
   The bridge shows its devices as unplugged for 1 s after a connect, and LIST
   waits for that.
4. `ZZPlug START`, then move the Pi's mouse. `ZZPlug` (while running) shows
   the A314 counters: requests, replies, late replies, transfers waiting on
   the Pi, streams lost.
5. `/tmp/usbbridge.log` on the Pi shows the bridge's side.
