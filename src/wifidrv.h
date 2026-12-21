/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifidrv.h - the ZZPlug task's side of the WiFi adapters (wifi.c): after
 * each scan, find them, read their MAC and start their firmware from
 * DEVS:ZZPlug/rtl8712u.bin; say what happened in LIST.
 */
#ifndef ZZP_WIFIDRV_H
#define ZZP_WIFIDRV_H
#include <stdio.h>
#include "core.h"

void zzw_after_scan(struct zzp_bus *b);
void zzw_write(FILE *f);                    /* LIST VERBOSE's lines */
int  zzw_status(int dev, char *s);          /* appends to the device's few words: 1 = a WiFi adapter */
int  zzw_count(void);                       /* WiFi adapters here */
void zzw_tick(void);                        /* every tick: read what the adapters sent while they have something to say */
int  zzw_msg(long arg, char *buf, unsigned long len);   /* ZZP_MSG_WIFI: the reply's rc */
#endif
