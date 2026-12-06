# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Laine Jones
"""A stand-in for pyusb, just enough for usbbridge.py: the devices "plugged
into the Pi" are the ones in usb.core.PLUGGED (run_bridge.py fills it)."""
from . import core, util  # noqa: F401
