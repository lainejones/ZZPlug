# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Laine Jones
"""Runs the real Pi side of the A314 USB bridge (upstream/usbbridge.py and
upstream/a314d.py, unchanged; or bulkpoll/usbbridge.py, the same with the bulk
poll and the device reset for WiFi: ZZP_BRIDGE=upstream picks the first) for ZZPlug's host test, with a pretend pyusb
(fakeusb/) in place of libusb.

    python3 -I run_bridge.py -ondemand FD CTL LOG

FD is the test's end of a socketpair; the test plays a314d on it (and so
the Amiga). CTL is a second socket for test commands, one per line:
"report HEX" (the mouse sends a report), "unplug NAME", "plug NAME" (NAME =
mouse or flash), "state NAME" (answers with what the bridge did to it).
LOG gets the bridge's log.
"""
import logging
import os
import socket
import sys
import threading

here = os.path.dirname(os.path.abspath(__file__))
side = os.environ.get('ZZP_BRIDGE', 'bulkpoll')      # bulkpoll = with the bulk poll; upstream = A314 1.3's
sys.path[0:0] = [os.path.join(here, 'fakeusb')] + ([os.path.join(here, side)] if side != 'upstream' else []) + [os.path.join(here, 'upstream')]

ctl_fd, logpath = int(sys.argv[3]), sys.argv[4]
del sys.argv[3:]                                    # a314d.py looks only for -ondemand FD

_basic = logging.basicConfig
logging.basicConfig = lambda **kw: _basic(filename=logpath, level=logging.DEBUG, format=kw.get('format'))

import usb.core                                      # noqa: E402  (the fake)
import usbbridge                                     # noqa: E402  (the real one)

usbbridge.REPLUG_DELAY_S = 0.2                       # 1 s on the Pi; the test's waits are shorter
usbbridge.SCAN_INTERVAL_S = 0.2
usbbridge.CONFIG_FILE = os.path.join(here, 'no-such-usbbridge.conf')   # defaults: every device, 4 ports
usbbridge.logger.setLevel(logging.DEBUG)

devices = {'mouse': usb.core.Mouse(), 'flash': usb.core.Flash()}
usb.core.PLUGGED[:] = [devices['mouse'], devices['flash']]


def control():
    s = socket.socket(fileno=ctl_fd)
    f = s.makefile('rw')
    for line in f:
        cmd, _, arg = line.strip().partition(' ')
        if cmd == 'report':
            devices['mouse'].reports.put(bytes.fromhex(arg))
        elif cmd == 'bulkin':                        # data waiting on the flash drive's bulk IN, N bytes
            devices['flash'].data_in = bytes(i * 5 & 0xff for i in range(int(arg)))
        elif cmd == 'unplug':
            with usb.core.LOCK:
                usb.core.PLUGGED.remove(devices[arg])
        elif cmd == 'plug':
            with usb.core.LOCK:
                usb.core.PLUGGED.append(devices[arg])
        elif cmd == 'state':
            d = devices[arg]
            f.write('configured=%s claimed=%s kernel=%s requests=%s halts=%s resets=%d\n' % (
                d.configured, sorted(d.claimed), sorted(d.kernel),
                ','.join('%02x/%02x/%x/%x' % r for r in d.requests), ','.join('%02x' % h for h in d.halts_cleared), d.resets))
            f.flush()
            continue
        f.write('ok\n')
        f.flush()


threading.Thread(target=control, daemon=True).start()
usbbridge.main()
