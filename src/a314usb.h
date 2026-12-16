/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * a314usb.h - the A314 USB bridge as a zzp_transport. On the Raspberry Pi of
 * an A314 (or a TF4060's Pi) the "usbhw" service (usbbridge.py in
 * niklasekstrom/a314 1.3 and later, Software/usbhardware) hands the Pi's
 * USB devices to the Amiga:
 * it shows a 4-port hub at address 1 whose ports hold the devices Linux
 * found (hubs on the Pi are not passed on), and passes each transfer to
 * libusb. Its messages are in usb_protocol.h there; all big-endian.
 *
 * This file is portable C: the a314.device stream and the A314 memory are
 * reached through a zzp_a314_link (a314link.c on the Amiga, a pipe to the
 * real usbbridge.py in the host test).
 */
#ifndef ZZP_A314USB_H
#define ZZP_A314USB_H

#include <stdint.h>
#include "transport.h"

#define A3_SERVICE     "usbhw"
#define A3_BUFSIZE     4096         /* A314 memory for control and bulk data, as a314usb.device takes */
#define A3_INT_MAX     192          /* interrupt data rides in the message */
#define A3_MSG_MAX     (16 + A3_INT_MAX)
#define A3_SLOTS       16           /* interrupt IN transfers waiting on the Pi at once */
#define A3_NOMEM       0xffffffffUL
#define A3_CONNECT_WAIT_MS 1300     /* the bridge shows its devices unplugged for 1 s after a connect */
#define A3_CONNECT_OLD 100          /* ours, from the link: a314.device too old (no memory functions) */

/* message kinds (usb_protocol.h) */
#define A3_CONTROL_REQ 5
#define A3_CONTROL_RES 6
#define A3_BULK_REQ    7
#define A3_BULK_RES    8
#define A3_INT_REQ     9
#define A3_INT_RES     10
#define A3_ABORT_REQ   13

#define A3_BULK_POLL   0x01         /* a bulk request's flag: IN, only look whether there is data */
#define A3_BCD_POLL    0x0101       /* the bridge's hub says this bcdDevice (or more) when it knows the flag */

#define A3_ST_OK       0
#define A3_ST_STALL    1
#define A3_ST_NAK      2            /* NAK timeout */
#define A3_ST_ERROR    3

/* what the transport needs from a314.device */
struct zzp_a314_link {
    void *ctx;
    /* 0 = connected, > 0 = a314's A314_CONNECT_* code, -1 = asked, no answer yet: call again
     * (with a dead Pi a314.device can take 20 s to answer, so the daemon never waits on it) */
    int  (*connect)(void *ctx, const char *service, int wait_ms);
    void (*reset)(void *ctx);                               /* close the stream */
    int  (*write)(void *ctx, const uint8_t *msg, int len);  /* 0 = sent; else the stream is gone */
    int  (*read)(void *ctx, uint8_t *buf, int max, int timeout_ms);   /* bytes; 0 = nothing yet; <0 = stream gone */
    uint32_t (*mem_alloc)(void *ctx, uint32_t len);         /* A3_NOMEM = none */
    void (*mem_free)(void *ctx, uint32_t addr, uint32_t len);
    void (*mem_write)(void *ctx, uint32_t addr, const void *src, uint32_t len);
    void (*mem_read)(void *ctx, void *dst, uint32_t addr, uint32_t len);
    void (*delay_ms)(void *ctx, int ms);
    uint32_t (*now_ms)(void *ctx);                          /* a clock, for timeouts */
};

struct a3_slot {                    /* an interrupt IN transfer waiting on the Pi */
    uint8_t  used, done, addr, ep;
    uint32_t id;
    uint16_t len;                   /* asked for */
    uint8_t  status;                /* A3_ST_* once done */
    uint16_t got;
    uint8_t  data[A3_INT_MAX];
};

struct zzp_a314 {
    struct zzp_a314_link *l;
    int      connected;
    uint32_t buf;                   /* A314 memory, A3_BUFSIZE */
    uint32_t next_id;
    int      connect_err;           /* the last A314_CONNECT_* code, -1 = no A314 memory */
    int      busy;                  /* Poseidon's a314usb.device has the bridge (set by the link's opener) */
    int      retry;                 /* root checks until the next connect attempt */
    uint16_t hub_bcd;               /* the bridge hub's bcdDevice, from its device descriptor (0 = not read yet) */
    int      connecting;            /* asked, the answer not in yet */
    struct a3_slot slot[A3_SLOTS];
    uint32_t sent, replies, lost, late, connects;
    char     why[120];
};

void a3_init(struct zzp_a314 *a, struct zzp_a314_link *l);
int  a3_connect(struct zzp_a314 *a, int wait);  /* 1 = connected; wait: give the bridge time to show its devices */
void a3_disconnect(struct zzp_a314 *a);
void a3_transport(struct zzp_a314 *a, struct zzp_transport *t);
int  a3_pending(struct zzp_a314 *a);            /* interrupt transfers waiting on the Pi */

#endif
