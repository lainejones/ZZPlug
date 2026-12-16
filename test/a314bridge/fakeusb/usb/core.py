# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Laine Jones
"""usb.core as usbbridge.py uses it, with two pretend devices: a boot
mouse whose reports the test sends in, and a flash drive (bulk-only SCSI
over a RAM disk)."""
import array
import errno as _errno
import queue
import struct
import threading
import time


class USBError(IOError):
    def __init__(self, strerror, error_code=None, errno=None):
        IOError.__init__(self, errno, strerror)
        self.backend_error_code = error_code
        self.errno = errno


class USBTimeoutError(USBError):
    def __init__(self, strerror='timed out', error_code=None, errno=_errno.ETIMEDOUT):
        USBError.__init__(self, strerror, error_code, errno)


PLUGGED = []            # the devices find() sees
LOCK = threading.Lock()


def find(find_all=False, **kw):
    with LOCK:
        devs = list(PLUGGED)
    return devs if find_all else (devs[0] if devs else None)


def _stall():
    return USBError('Pipe error', errno=_errno.EPIPE)


def _str_desc(s):
    e = s.encode('utf-16-le')
    return bytes([len(e) + 2, 3]) + e


class Endpoint:
    def __init__(self, addr, attr, mps, interval):
        self.bEndpointAddress, self.bmAttributes, self.wMaxPacketSize, self.bInterval = addr, attr, mps, interval


class Interface:
    def __init__(self, num, cls, sub, proto, eps):
        self.bInterfaceNumber, self.bInterfaceClass = num, cls
        self.bInterfaceSubClass, self.bInterfaceProtocol = sub, proto
        self.bAlternateSetting = 0
        self.eps = eps

    def __iter__(self):
        return iter(self.eps)


class Configuration:
    def __init__(self, value, intfs):
        self.bConfigurationValue = value
        self.intfs = intfs

    def __iter__(self):
        return iter(self.intfs)


class FakeDevice:
    """The parts of a pyusb Device usbbridge.py touches."""
    bDeviceClass = 0

    def __init__(self, dev_desc, cfg_desc, strings, cfg):
        self.dev_desc, self.cfg_desc, self.strings, self.cfg = dev_desc, cfg_desc, strings, cfg
        self.idVendor = dev_desc[8] | (dev_desc[9] << 8)
        self.idProduct = dev_desc[10] | (dev_desc[11] << 8)
        self.claimed = set()
        self.kernel = {i.bInterfaceNumber for i in cfg}      # every interface starts with a kernel driver
        self.configured = 0
        self.resets = 0
        self.requests = []                                   # (bmRT, bReq, wValue, wIndex) of class requests
        self.halts_cleared = []

    def __iter__(self):
        return iter([self.cfg])

    def is_kernel_driver_active(self, i):
        return i in self.kernel

    def detach_kernel_driver(self, i):
        self.kernel.discard(i)

    def attach_kernel_driver(self, i):
        self.kernel.add(i)

    def reset(self):
        self.resets += 1
        self.configured = 0

    def set_configuration(self, v=None):
        self.configured = v

    def get_active_configuration(self):
        return self.cfg

    def clear_halt(self, ep):
        self.halts_cleared.append(ep)

    def class_in(self, bmRT, bReq, wValue, wIndex, wLength):
        raise _stall()

    def ctrl_transfer(self, bmRT, bReq, wValue=0, wIndex=0, data_or_wLength=None, timeout=None):
        if bmRT & 0x80:
            wLength = data_or_wLength or 0
            if bmRT == 0x80 and bReq == 6:                   # GET_DESCRIPTOR
                t, i = wValue >> 8, wValue & 0xff
                if t == 1: d = self.dev_desc
                elif t == 2: d = self.cfg_desc
                elif t == 3: d = b'\x04\x03\x09\x04' if i == 0 else _str_desc(self.strings[i]) if i in self.strings else None
                else: d = None
                if d is None: raise _stall()
            elif bmRT == 0x80 and bReq == 0:
                d = b'\x00\x00'
            else:
                d = self.class_in(bmRT, bReq, wValue, wIndex, wLength)
            return array.array('B', bytes(d)[:wLength])
        self.requests.append((bmRT, bReq, wValue, wIndex))
        data = data_or_wLength or b''
        return len(data)


class Mouse(FakeDevice):
    REPORT_DESC = bytes([0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01,
                         0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01,
                         0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f,
                         0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0, 0xc0])

    def __init__(self):
        dev = bytes([18, 1, 0x00, 0x02, 0, 0, 0, 8, 0x6d, 0x04, 0x5a, 0xc0, 0x00, 0x63, 1, 2, 0, 1])
        cfg = bytes([9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
                     9, 4, 0, 0, 1, 3, 1, 2, 0,
                     9, 0x21, 0x11, 0x01, 0, 1, 0x22, len(self.REPORT_DESC), 0,
                     7, 5, 0x81, 3, 4, 0, 10])
        FakeDevice.__init__(self, dev, cfg, {1: 'Logitech', 2: 'USB Optical Mouse'},
                            Configuration(1, [Interface(0, 3, 1, 2, [Endpoint(0x81, 3, 4, 10)])]))
        self.reports = queue.Queue()

    def class_in(self, bmRT, bReq, wValue, wIndex, wLength):
        if bmRT == 0x81 and bReq == 6 and wValue == 0x2200:
            return self.REPORT_DESC
        raise _stall()

    def read(self, ep, size, timeout=None):
        if ep != 0x81: raise _stall()
        try:
            return array.array('B', self.reports.get(timeout=(timeout or 1000) / 1000.0)[:size])
        except queue.Empty:
            raise USBTimeoutError()

    def write(self, ep, data, timeout=None):
        raise _stall()


class Flash(FakeDevice):
    """Bulk-only transport, SCSI, 512-byte blocks."""

    def __init__(self, blocks=2048):
        dev = bytes([18, 1, 0x10, 0x02, 0, 0, 0, 64, 0x51, 0x09, 0x66, 0x16, 0x00, 0x01, 1, 2, 3, 1])
        cfg = bytes([9, 2, 32, 0, 1, 1, 0, 0x80, 50,
                     9, 4, 0, 0, 2, 8, 6, 0x50, 0,
                     7, 5, 0x81, 2, 0x00, 0x02, 0,
                     7, 5, 0x02, 2, 0x00, 0x02, 0])
        FakeDevice.__init__(self, dev, cfg, {1: 'Kingston', 2: 'DataTraveler 3.0', 3: 'E0D55E6C09F01A11'},
                            Configuration(1, [Interface(0, 8, 6, 0x50, [Endpoint(0x81, 2, 512, 0),
                                                                        Endpoint(0x02, 2, 512, 0)])]))
        self.blocks = blocks
        self.disk = bytearray(blocks * 512)
        for b in range(blocks):                              # every block says which it is
            self.disk[b * 512:b * 512 + 4] = struct.pack('>I', b)
        self.data_in = b''          # IN data still to send
        self.out_left = 0           # OUT data still to come
        self.out_buf = bytearray()
        self.out_lba = 0
        self.csw = None             # the status to send after the data
        self.sense = (0, 0, 0)
        self.bulk_in_reads = 0
        self.bulk_out_writes = 0

    def class_in(self, bmRT, bReq, wValue, wIndex, wLength):
        if bmRT == 0xa1 and bReq == 0xfe:                    # GET_MAX_LUN
            return b'\x00'
        raise _stall()

    def _status(self, tag, residue, status):
        self.csw = struct.pack('<4sIIB', b'USBS', tag, residue, status)

    def _scsi(self, tag, length, cb):
        op = cb[0]
        good = 0
        if op == 0x00:                                       # TEST UNIT READY
            self.data_in = b''
        elif op == 0x03:                                     # REQUEST SENSE
            s = bytearray(18); s[0] = 0x70; s[2] = self.sense[0]; s[7] = 10; s[12] = self.sense[1]; s[13] = self.sense[2]
            self.data_in = bytes(s); self.sense = (0, 0, 0)
        elif op == 0x12:                                     # INQUIRY
            self.data_in = bytes([0, 0x80, 4, 2, 31, 0, 0, 0]) + b'Kingston' + b'DataTraveler 3.0' + b'PMAP'
        elif op == 0x25:                                     # READ CAPACITY(10)
            self.data_in = struct.pack('>II', self.blocks - 1, 512)
        elif op == 0x1a:                                     # MODE SENSE(6)
            self.data_in = bytes([3, 0, 0, 0])
        elif op == 0x28:                                     # READ(10)
            lba, n = struct.unpack('>I', cb[2:6])[0], struct.unpack('>H', cb[7:9])[0]
            self.data_in = bytes(self.disk[lba * 512:(lba + n) * 512])
        elif op == 0x2a:                                     # WRITE(10)
            self.out_lba = struct.unpack('>I', cb[2:6])[0]
            self.out_left = length
            self.out_buf = bytearray()
            self.tag = tag
            return
        elif op == 0x35:                                     # SYNCHRONIZE CACHE
            self.data_in = b''
        else:
            self.data_in = b''; good = 1; self.sense = (5, 0x20, 0)
        self._status(tag, max(0, length - len(self.data_in)), good)

    def write(self, ep, data, timeout=None):
        if ep != 0x02: raise _stall()
        data = bytes(data)
        self.bulk_out_writes += 1
        if self.out_left:
            self.out_buf += data
            self.out_left -= len(data)
            if self.out_left <= 0:
                self.disk[self.out_lba * 512:self.out_lba * 512 + len(self.out_buf)] = self.out_buf
                self.out_left = 0
                self._status(self.tag, 0, 0)
            return len(data)
        if len(data) != 31 or data[:4] != b'USBC':
            raise _stall()
        tag, length, flags, lun, cblen = struct.unpack('<IIBBB', data[4:15])
        self._scsi(tag, length, data[15:15 + cblen])
        return len(data)

    def read(self, ep, size, timeout=None):
        if ep != 0x81: raise _stall()
        self.bulk_in_reads += 1
        if self.data_in:
            chunk, self.data_in = self.data_in[:size], self.data_in[size:]
            return array.array('B', chunk)
        if self.csw is not None:
            c, self.csw = self.csw, None
            return array.array('B', c)
        time.sleep((timeout or 1000) / 1000.0)               # only NAKs: the read waits its timeout out
        raise USBTimeoutError()
