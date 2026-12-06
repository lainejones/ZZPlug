/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/* a314link.h - a314.device as the A314 USB bridge's link (AmigaOS only). */
#ifndef ZZP_A314LINK_H
#define ZZP_A314LINK_H
#include <exec/types.h>
#include <exec/ports.h>
#include <devices/timer.h>
#include "a314usb.h"

struct zzp_a314link {
    struct Library *base;           /* a314.device, for its memory functions */
    struct MsgPort *rport, *wport, *tport;
    struct IORequest *rior, *wior;  /* struct A314_IORequest */
    struct timerequest *treq;
    int dev_open, timer_open, reading;
    int connecting;                 /* a CONNECT is out */
    int broken;                     /* a314.device kept a request: leave it alone */
    int old;                        /* a314.device without the A314 memory functions */
    char service[16];
    ULONG socket;
    UBYTE rbuf[A3_MSG_MAX + 16];
    struct zzp_a314_link link;
};

/* 1 = a314.device is there and the link is ready; 0 = no A314 (say nothing) */
int  al_open(struct zzp_a314link *L);
void al_close(struct zzp_a314link *L);
ULONG al_sigmask(struct zzp_a314link *L);  /* a reply from the Pi has come */
int  al_poseidon_has_it(void);             /* a314usb.device is open */

#endif
