# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Laine Jones
"""usb.util as usbbridge.py uses it."""

ENDPOINT_TYPE_CTRL = 0
ENDPOINT_TYPE_ISO = 1
ENDPOINT_TYPE_BULK = 2
ENDPOINT_TYPE_INTR = 3
ENDPOINT_IN = 0x80
ENDPOINT_OUT = 0x00


def endpoint_type(bmAttributes):
    return bmAttributes & 3


def endpoint_direction(address):
    return address & 0x80


def claim_interface(dev, intf):
    dev.claimed.add(intf)


def release_interface(dev, intf):
    dev.claimed.discard(intf)


def dispose_resources(dev):
    pass
