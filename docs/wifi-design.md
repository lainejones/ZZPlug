# WiFi in ZZPlug: design (draft for Laine's OK)

**Status 2026-12-14: milestone 1 done** (Laine agreed to the design the same
day). On the A4000, `ZZPlug LIST` shows the DWA-131's MAC address, chip cut C,
eFuse boot, endpoints in 0x83 / out 0x04, 0x06, 0x0D (as r8712u expects), and
firmware 11EC running, with 0 failed transfers. Code: `src/wifi.c` (portable),
`src/wifidrv.c` (the ZZPlug task's side), `test/wifitest.c` (a simulated chip).
Known: every bus rescan (any plug or unplug) powers the adapter up and sends
the firmware again; how long that holds the mouse has not been measured.

**Lost packets, 2026-12-16: two causes found and fixed** (measured on the A4000
with `tools/wloss.c` + `tools/wloss.py`, numbered UDP packets):
- Frames sent as QoS data: 16-25% never arrived (receiving lost under 1%).
  Sent as plain data they arrive; upload went from 8-26 to 55 KB/s. Why the
  QoS frames get lost is not known: filling in the sequence number, the "no
  aggregation" bit and the 1 Mbit/s rate did not help.
- A frame that made the USB transfer an exact multiple of 512 bytes (the size
  check did not count the MIC) stopped the adapter sending until a reboot; a new join
  did not help. Such frames now get 8 zero bytes after the payload.
- Left: about 1% lost, in runs of 2-4 packets, any size.

**Slow address at boot, 2026-12-16: fixed** (A4000: 60 s after a reboot twice,
107-108 s before; the WiFi joins at about 47 s). A stack's first DHCP requests
go out before the WiFi has joined and were dropped, and by then its next try
can be a minute away.
- zzwifi.device keeps the last DHCP request written while not joined, and sends
  it half a second after the join (`wifidev_send_held`). Works with any stack;
  no new SANA-II event.
- The access point often drops the first join after a boot (why is not known).
  ZZPlug waited 30 s before the next join; now 2 s for the first three drops,
  then 30 s, until a connection has held for 30 s (`zzp_wifi_retry_ticks`).
- PrismNet (after 1.0.19) repeats an unanswered request every 8 s at most.

**DHCP over WiFi at boot, 2026-12-14: works on the A4000 (PrismNet).** User-Startup
starts ZZPlug before the stack and waits (`ZZPlug WAIT=20`: until ZZPlug answers,
i.e. its first scan and the adapter are done, so zzwifi.device knows its MAC).
`ENVARC:PrismNet/interfaces/wifi0`: `DEVICE=zzwifi.device CONFIG=DHCP STALL=10000`.
On an untouched boot: both interfaces up, `wifi0` 192.168.50.141 by DHCP 22 s
after PrismNet started; pings answered. Found on the way:
- PrismNet's START gives the core 10 s; with the second interface the core
  needed about that long and START gave up (then Roadshow took over).
  The A4000's S:PrismNet-Startup now runs the core and waits up to 30 s
  (the original is S:PrismNet-Startup.orig). Why the core is slower with
  zzwifi.device is not known yet.
- Writes while not joined are dropped in the caller's task (no wait for
  ZZPlug's task). Once joined, a write can wait for ZZPlug's other USB work
  (card reader checks): PrismNet's 2 s stall watchdog restarted wifi0 once,
  hence STALL=10000.
- Asus's Roaming Assistant on the router disconnects "weak" stations and
  moves them between mesh nodes; ZZPlug rejoins by itself.

**zzwifi.device (milestone 3), 2026-12-14: works with PrismNet and Roadshow.**
On the A4000 (a fixed address on the home network, next to the wired
ZZ9000Net): PrismNet's `wifi0` answered pings from a PC over the WiFi both
ways (7 of 8, 14-60 ms); Roadshow's `ZZWiFi` interface answered 6 of 6 and
its statistics show the device's frames. What it took:
- **CCMP in software**, both ways where needed. Frames the chip is asked to
  encrypt never reach the network; r8712u itself encrypts in software
  unless received frames prove the chip decrypts. ZZPlug always seals in
  software (wpa.c, checked against the 802.11 Annex M vector) and decrypts
  in software what the chip leaves encrypted (RX descriptor bit 27). The
  router counted our frames as decrypted ("rx decrypt succeeds").
- **The channel in the AP's own DS Parameter Set**, and if a join still finds
  no beacon (firmware result -3), that access point and channel are avoided
  on the next try a few seconds later; the other mesh node then joins.
- Data frames as QoS data to the AP, EAPOL and ARP at 1 Mbit/s (as r8712u).
Open: DHCP over the WiFi; throughput; why the router once dropped the
link after a reboot (ZZPlug rejoined on its own); A-MSDU frames are dropped.

**Joining (milestone 4 before 3), 2026-12-14: works.** With the key saved in
ZZWiFi, ZZPlug joined Laine's WPA2/WPA3 home network on the A4000 by itself
after a reboot: WPA2-PSK, CCMP, association id 28, the 4-way handshake done
by ZZPlug (wpa.c), keys in the chip; still joined minutes later. Two things
mattered: the join is sent half a second after the scan ends (sent at once,
the firmware answers -3), and the join record carries WMM and HT elements
as r8712u's does. The firmware's own debug messages (event 19) are kept for
LIST VERBOSE. Next: zzwifi.device (data frames, CCMP headers on transmit).

**Milestone 2 (scan), 2026-12-14: done.** On the A4000 one scan found 27
networks (channels 1-11, WPA2-PSK, WPA2/WPA3, Enterprise, open, hidden), 0
events lost; ZZWiFi there showed the list, Scan refreshed it, picking a line
filled in the name. `ZZPlug WIFI SCAN` / `ZZPlug WIFI`; H2C commands, C2H events, RX polled
with XF_POLL (ZZUSB_FLAG_BULK_IN_POLL) on ZZPlug's 20 ms tick only while a scan
runs. **ZZWiFi** (`src/wifiprefs.c`, the WiFi window, Laine chose a program of
its own): tested in Copperline (A1200, OS 3.2.3, no ZZPlug): passphrase shown as
stars (typing and Backspace), Save writes `ENV:`/`ENVARC:ZZPlug.wifi` with the
same PMK as Python's PBKDF2, Forget + Save removes the line. Working out a key
takes 16-20 s on a 14 MHz 68020 (busy pointer meanwhile).

## The adapter

`ZZPlug LIST` on the A4000 shows a Realtek "11n Adapter", **07D1:3303**,
on the Belkin hub behind the ZZ9000 port: high speed, 500 mA, one
vendor-specific interface (255/255/255) with 1 bulk IN and 3 bulk OUT
endpoints of 512 bytes. Found 2026-12-14 with 0 failed transfers.

- **What it is.** usb.ids: `07d1:3303 DWA-131 802.11n Wireless N Nano
  Adapter (rev.A1) [Realtek RTL8192SU]`. So: D-Link DWA-131 rev A1, chip
  RTL8192SU, which is the RTL8712/RTL8191SU/RTL8192SU family (2.4 GHz only,
  802.11b/g/n, 2T2R).
- **Linux driver.** `r8712u` in `drivers/staging/rtl8712`, which lists
  `USB_DEVICE(0x07D1, 0x3303)` in `usb_intf.c`. It was in Linux up to **6.12**
  and was **removed in 6.13** (staging clean-up); the v6.6 sources are what
  this design was read from. An out-of-tree mac80211 rewrite exists
  (chunkeey/rtl8192su). We use r8712u as the reference, because it is the
  one that drives this firmware's command interface.
- **Firmware.** `rtlwifi/rtl8712u.bin` from linux-firmware, 122,328 bytes,
  sha256 `6e84ec69…6a9d3d`. Header: signature 0x8712, version 0x11ec,
  IMEM 59,400 bytes, SRAM (EMEM) 62,800 bytes, DMEM 48 bytes, a 48-byte
  `fw_priv` block that the host fills in. WHENCE: "From Vendor's
  rtl8712_8188_8191_8192SU_usb_linux_v7_0.20100831".
- **Firmware licence** (`LICENSES/LICENCE.rtlwifi-firmware.txt`, Realtek
  2010): redistribution in binary form, **unmodified**, is allowed if the
  copyright notice and disclaimer go with it; no reverse engineering. The
  patent grant only covers use with an OSI-licensed operating system, which
  AmigaOS is not (it is a patent grant, not the copyright permission; every
  distro ships the file under the same text). It is not GPL-compatible to
  link into the binary, so:
  - ZZPlug **does not embed it**. It loads it at run time from
    `DEVS:ZZPlug/rtl8712u.bin` (override: `ENV:ZZPlug.wififw`), uploads it,
    and frees the 120 KB again.
  - It is **not committed to the git repo**. A release archive may carry it
    as a separate file with the licence text next to it, or the README tells
    people where to get it. **Laine's call**; until then it sits only on the
    A4000.

## What the host has to do

The RTL8712 firmware is a "thick" firmware: it runs the 802.11 MAC state
machine itself (scanning, authentication, association, beacons, power save,
rate control) and is told what to do by **H2C commands**; it reports back
with **C2H events**. The host does not build management frames. This makes
the chip a good fit for a 68k host.

1. **Register access.** Vendor control request `0x05` on endpoint 0: IN
   (`0xC0`) to read, OUT (`0x40`) to write, wValue = address bits 0-15,
   wIndex = address bits 16-31, 1/2/4 bytes. Registers are 32-bit addresses
   like `0x10250004` (TCR).
2. **Power-on** (`r8712_usb_hal_bus_init`): a fixed sequence of register
   writes with 20 ms waits (clocks, LDO, SPS, ISO, function enables).
3. **MAC address.** Read before the firmware: `EE_9346CR` says EEPROM or
   eFuse and whether autoload worked; on this adapter it will be eFuse.
   Turn on the eFuse 2.5 V (EFUSE_TEST+3 bit 7, 20 ms), read 16 eFuse
   "PG packets" of 8 bytes; the MAC is at offset `0x12`. All-zero or
   all-ones means no MAC (Linux then makes up `00:e0:4c:87:xx:xx`; we
   would say so instead).
4. **Firmware upload** (`rtl8712_dl_fw`): bulk OUT to the VO queue endpoint,
   each piece preceded by a 32-byte TX descriptor: IMEM (in pieces of at
   most 48 KB), wait for TCR `_IMEM_CODE_DONE`/`_IMEM_CHK_RPT`; EMEM the same
   way; turn on the CPU (SYS_CLKR bit 2, SYS_FUNC_EN+1 bit 2), wait for
   `_IMEM_RDY`; send the `fw_priv` block (USB, endpoint count 4, 1T1R or
   2T2R, 20/40 MHz, turbo mode), wait for `_FWRDY` in TCR. The mailbox moves
   at most 16 KB per request, so each 48 KB piece becomes three bulk
   requests of whole 512-byte packets with no short packet between them,
   which is the same on the wire.
5. **Init after firmware** (`rtl8712_hal_init`): a dozen RCR/register
   tweaks (append PHY status, RX aggregation thresholds), then the
   H2C commands that set the MAC address, channel plan and data rates.
   **BB/RF init is done by the firmware** (its BB/RF/AGC tables are inside
   the image); the host does not load PHY tables as it does on later
   Realtek chips.
6. **Scan.** H2C `SiteSurvey` (passive or active, optional SSID); the
   firmware sends one C2H `Survey` event per BSS (a `wlan_bssid_ex`: BSSID,
   SSID, channel, RSSI, privacy flag, the beacon's IEs), then
   `SurveyDone`. The host reads the RSN IE to see WPA2-PSK/CCMP.
7. **Association.** H2C `JoinBss` with the chosen BSS (and our RSN IE
   when WPA2); C2H `JoinBss` event = associated or failed; `StaDel` /
   `Disconnect` events when the AP drops us. Open networks are done here.
8. **WPA2-PSK.** The **host** does the 802.1X/EAPOL part, as
   wpa_supplicant does above r8712u:
   - PMK = PBKDF2-HMAC-SHA1(passphrase, SSID, 4096, 32 bytes). About
     16,000 SHA-1 blocks: estimated well under a second on the A4000's
     68060, several seconds on a 68020/030. Computed once per SSID and kept
     in memory (and optionally stored instead of the passphrase, below).
   - 4-way handshake: EAPOL-Key frames (ethertype 0x888E) through the
     normal data path, PTK = PRF-512 (HMAC-SHA1), MIC = HMAC-SHA1-128 (key
     descriptor version 2), GTK unwrapped with AES key unwrap (RFC 3394),
     group-key handshake on rekey. Needs a small AES-128 (encrypt only).
   - **The chip does CCMP.** r8712u keeps `sw_encrypt`/`sw_decrypt` off: the
     host installs the pairwise key (H2C `SetStaKey`) and group key
     (`SetKey`), and the hardware encrypts on transmit and decrypts on
     receive (`hw_decrypted`). EAPOL frames go out unencrypted until the
     pairwise key is in. So no per-packet AES on the 68k.
9. **Data path.** TX: a 32-byte TX descriptor + an 802.11 data header +
   LLC/SNAP + payload, bulk OUT on the BE queue endpoint; the firmware/MAC
   adds sequence numbers, retries, rates. RX: one bulk IN endpoint carries
   both received frames and C2H events, each with a 24-byte RX descriptor
   (several may be aggregated in one transfer). The host turns 802.11 +
   LLC/SNAP into Ethernet II frames and back.

Endpoints, per r8712u for a 4-endpoint device: VO queue `0x04` (firmware,
TX), BE queue `0x06` (data TX), `0x0D` (H2C commands, management),
`0x83` (RX + C2H). To check against `ZZPlug LIST VERBOSE` in milestone 1.

### Receiving without blocking ZZPlug

ZZPlug does one transfer at a time and busy-waits on the mailbox. A bulk
IN that waits for a frame would hold the whole USB bus. The ZZ9000
firmware already has the answer: **`ZZUSB_FLAG_BULK_IN_POLL` (0x0008)**
on a bulk IN request ends cleanly with NAK when the endpoint only NAKed
(`ehci-hcd.c`: `idle_bulk_poll` -> `USB_ST_NAK_REC`), so a poll loses no
data. `struct zzp_xfer` gets a `flags` byte (XF_POLL) that `mailbox.c`
passes on and `a314usb.c` treats as a short timeout. ZZPlug polls RX
every 10 ms or so while the adapter is up, and straight again while data
keeps coming. The cost of that polling (CPU and USB) is measured in
milestone 3; if it is too high, the next step is asking upstream for bulk
IN in the periodic engine, so the card raises the interrupt instead.

## How it fits ZZPlug

```
 Roadshow / Genesis / AmiTCP
          | SANA-II (Ethernet framing)
 zzwifi.device  (wifidev.c, Amiga: built in memory like zzusbdisk.device)
          | requests queued to ZZPlug's port, served by ZZPlug's task
 wifi.c   (portable: registers, eFuse, firmware, H2C/C2H, scan, join,
           802.11 <-> Ethernet, EAPOL 4-way)  +  wpa.c (SHA-1, HMAC,
           PBKDF2, PRF, AES-128, key unwrap: portable, test vectors)
          | zzp_control() and bulk xfers through struct zzp_transport
 core.c / mailbox.c (ZZ9000)   or a314usb.c (A314, see a314-backend.md)
```

- **One rule kept:** `wifi.c` and `wpa.c` have no Amiga headers, like
  `msd.c`. `test/wifitest.c` (new, its own file) runs them against a
  simulated RTL8712 (register file, eFuse with a MAC, firmware upload
  checks: descriptor sizes, the TCR ready bits, the fw_priv block; later
  canned Survey/Join events and an AP side of the 4-way handshake built
  from the IEEE 802.11i test vectors). `test.ps1` builds and runs it.
- **zzwifi.device**, unit 0, served by the ZZPlug task the same way as
  `zzusbdisk.device`: BeginIO runs in the caller's task and queues
  `CMD_WRITE`/`CMD_READ`/`S2_*` on ZZPlug's port; reads wait in a list per
  packet type until a frame arrives. Supports what the stacks use:
  `S2_DEVICEQUERY`, `S2_GETSTATIONADDRESS`, `S2_CONFIGINTERFACE`,
  `CMD_READ/WRITE`, `S2_BROADCAST`, `S2_MULTICAST` (pass all multicast),
  `S2_ONLINE/OFFLINE`, `S2_ONEVENT` (link up/down), `S2_GETGLOBALSTATS`,
  `S2_TRACKTYPE`, `S2_READORPHAN`. MTU 1500, hardware type Ethernet, so
  every stack sees a normal Ethernet card. Its buffer-copy hooks run in
  ZZPlug's task, which SANA-II allows.
- **Daemon.** A new driver kind next to HID and sticks: on attach it powers
  the adapter up, reads the MAC, loads the firmware, and (once milestone 3
  is in) joins the configured network. `LIST` shows the MAC and state
  ("firmware 0x11ec running, MAC xx:xx:xx:xx:xx:xx, not connected" /
  "connected to <SSID>, channel 6, -52 dBm"). Unplug = link down event,
  pending reads fail with `S2ERR_OUTOFSERVICE`.
- **Files touched outside the new ones:** `transport.h` + `mailbox.c`
  (the poll flag, milestone 3), `daemon.c` (attach and the LIST line:
  `add_drv`, `kind_of`, `dev_status`, not the partition/mount code),
  `zzplug.c` (a `WIFI` command later), `build.ps1`, `test.ps1`. The RDB
  session owns `msd.c`, `msd.h`, `test/simtest.c` and the mount part of
  `daemon.c`; WiFi does not touch them.

## SSID and passphrase

Never in the repo, the vault, a log, a commit message, a test or a
NetHarness command line.

- Stored on the Amiga only, in `ENVARC:ZZPlug/wifi` (one line per network:
  SSID, then either nothing for an open network or the **PMK** as 64 hex
  digits). Storing the PMK instead of the passphrase is what
  wpa_supplicant's `psk=` does: it avoids the PBKDF2 time at every boot and
  the passphrase itself is not on the disk. (The PMK is still enough to join
  that network, so the file is as secret as the passphrase; that is said in
  the README.)
- Set by **Laine at the Amiga**: `ZZPlug WIFI JOIN "<SSID>"` asks for the
  passphrase in the console without echo (raw mode), computes the PMK,
  writes the file, joins. Later the same in ZZPlugPrefs (a password gadget).
  `ZZPlug WIFI FORGET "<SSID>"` removes a line.
- ZZPlug never prints the passphrase or PMK; LIST/DIAG say "WPA2 key set".

### The WiFi window (asked for by Laine, 2026-12-14)

A small, plain GadTools window to choose a network and set its passphrase:

```
+- ZZPlug WiFi ------------------------------------------+
| Adapter: D-Link DWA-131, MAC 1C:BD:B9:..   Not joined  |
| +----------------------------------------------------+ |
| | 78%  6  WPA2-PSK   HomeNet                   saved | |
| | 40%  1  open       Cafe                            | |
| | 30% 11  WPA2/WPA3  (hidden)                        | |
| +----------------------------------------------------+ |
| [ Scan ]                                               |
| Network:    [HomeNet__________________]                |
| Passphrase: [**************___________]  [ ] Show      |
| [ Join ]  [ Forget ]           [ Save ] [ Use ] [Cancel]|
+--------------------------------------------------------+
```

- The list is the last scan (ZZP_MSG_WIFI); picking a line fills in Network;
  "saved" marks networks with a stored key.
- The passphrase field shows stars (a string-gadget edit hook), and is cleared
  from memory after use. It is never sent anywhere but into PBKDF2.
- **Save** writes `ENVARC:ZZPlug/wifi` (and ENV:), **Use** only ENV: (until
  the next reboot), **Forget** removes the network's line, **Load** is
  automatic: the window opens with what is saved. Join asks the running
  ZZPlug to join now.
- It works before WPA2 exists (scan, save, load); Join for a WPA2 network
  waits for milestone 4.

- Host tests use only the published IEEE 802.11i / RFC 6070 test vectors.
  Claude's hardware tests use an open network or one that Laine has set up
  on the A4000 by typing the passphrase there; Claude never asks for it.

## Size and milestones

Rough size: `wifi.c` ~1,500 lines, `wpa.c` ~600, `wifidev.c` ~600,
`test/wifitest.c` ~800. ZZPlug grows by about 25-35 KB of code; the 120 KB
firmware is in memory only while it is being uploaded; RX/TX buffers
~40 KB while the adapter is up.

1. **Firmware up, MAC read** (this design's first step). Power-on
   sequence, eFuse MAC, firmware upload until `_FWRDY`, shown in
   `ZZPlug LIST`. Host test with the simulated chip. *Done when* build and
   tests pass and LIST on the A4000 shows the adapter's MAC.
2. **Scan.** H2C SiteSurvey, C2H parsing, the RX poll path.
   `ZZPlug WIFI SCAN` lists SSID, BSSID, channel, signal and security.
3. **Open network + zzwifi.device.** JoinBss, TX/RX data path, Ethernet
   conversion, SANA-II. Ping from Roadshow over an open SSID (a phone
   hotspot or a guest network). Measure the poll cost.
4. **WPA2-PSK.** wpa.c with test vectors, 4-way + group handshake, keys
   into the chip, `WIFI JOIN` with the hidden passphrase prompt, the
   ENVARC file. Join Laine's home network.
5. **Stacks and polish.** Roadshow, Genesis, AmiTCP on the A4000;
   reconnect after the AP drops us; hot-plug; a WiFi section in
   ZZPlugPrefs; README. Then maybe the A314 bridge on the A1200.

## Questions for Laine

1. Go ahead with milestone 1?
2. Firmware: ship `rtl8712u.bin` in the release archive (with its licence),
   or only tell people where to get it?
3. The A4000 already has wired Ethernet (ZZ9000Net). Is WiFi for the A4000
   itself, or mainly for later use on the A1200 through the A314 bridge?
   It changes nothing in milestones 1-3, but decides how much the A314 path
   matters.
4. Is there an open network (or a phone hotspot) for milestone 3, before
   WPA2 exists?
