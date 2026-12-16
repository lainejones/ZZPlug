/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * transport.h - what the USB logic needs from the hardware: one transfer at
 * a time, a root-port reset and check, and a delay. The ZZ9000 mailbox
 * (mailbox.c), the A314 USB bridge to a Raspberry Pi (a314usb.c) and the host
 * test's simulated bus (test/sim.c) all provide it. A bus can have several:
 * each is one root (core.h), with its own devices and addresses.
 */
#ifndef ZZP_TRANSPORT_H
#define ZZP_TRANSPORT_H

#include <stdint.h>

#define XT_CONTROL   0
#define XT_BULK      1
#define XT_INTERRUPT 2

/* results (the proxy's own status values) */
#define XS_OK          0x00
#define XS_ERROR       0xff
#define XS_TIMEOUT     0xfe
#define XS_STALL       0xfd
#define XS_NAK         0xfc
#define XS_OFFLINE     0xf7
#define XS_BADPARAM    0xf6
#define XS_UNSUPPORTED 0xf5
#define XS_STALE       0xf4
#define XS_HOSTERROR   0xf2
#define XS_NOBOARD     0x100    /* ours: no ZZ9000 (no A314 bridge), or another driver has it */

struct zzp_xfer {
    uint8_t  type;              /* XT_* */
    uint8_t  addr, ep;          /* device address 0..127, endpoint 0..15 */
    uint8_t  dir_in;            /* 1 = IN */
    uint8_t  speed;             /* SPEED_* */
    uint16_t maxpkt;
    uint8_t  tt_hub, tt_port;   /* split transaction: the nearest high-speed hub, 0 = none */
    uint8_t  tt_multi, tt_think;
    uint16_t timeout_ms;
    uint8_t  flags;             /* XF_* */
    uint8_t  setup[8];          /* control: the setup packet exactly as on the wire */
    uint8_t *data;
    uint32_t len;               /* requested */
    uint32_t actual;            /* transferred */
};

/* xfer flags */
#define XF_POLL 0x01            /* bulk IN: only look whether data is waiting; when the device
                                 * only NAKs it ends with XS_NAK (or XS_TIMEOUT) and nothing
                                 * is lost (the ZZ9000's ZZUSB_FLAG_BULK_IN_POLL) */

/* persistent interrupt endpoints (the firmware polls them on schedule) */
#define PO_ARM  1               /* start, or re-arm after a reap */
#define PO_REAP 2               /* collect a completion: XS_OK with data, XS_NAK = nothing yet */
#define PO_STOP 3

struct zzp_transport {
    void *ctx;
    const char *name;           /* short: "ZZ9000", "A314" (NULL = "USB") */
    const char *label;          /* a heading: "ZZ9000 USB port" (NULL = name) */
    uint8_t root_addr;          /* 0: the device on the root port is reset and given an address;
                                 * else the root is a hub that already answers at this address
                                 * (the A314 bridge's virtual hub on the Pi, address 1) */
    uint8_t remote;             /* the devices are on another computer's USB (the A314's Pi):
                                 * it picked their speeds, and there are no split routes */
    int  (*xfer)(void *ctx, struct zzp_xfer *x);               /* XS_* */
    int  (*root_check)(void *ctx, int *speed);                 /* XS_OK (connected, speed set) or XS_OFFLINE */
    int  (*root_reset)(void *ctx, int *speed);                 /* reset; then as root_check */
    void (*delay_ms)(void *ctx, int ms);
    /* optional (NULL in the host simulation) */
    int  (*periodic)(void *ctx, int op, struct zzp_xfer *x, uint16_t interval, uint16_t generation);
    int  (*requery)(void *ctx);                                /* renegotiate after the firmware moved its epoch */
    void (*clear_toggle)(void *ctx, uint8_t addr, uint8_t ep, uint8_t in);   /* after CLEAR_FEATURE(HALT) */
    int  (*can_poll)(void *ctx);                               /* does XF_POLL work? (NULL = yes) */
    const char *(*why)(void *ctx);                             /* XS_NOBOARD in plain words (or NULL) */
};

#endif
