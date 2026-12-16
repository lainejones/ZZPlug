/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifidev.h - zzwifi.device, the SANA-II network device of the WiFi
 * adapter, built in memory by the running ZZPlug like zzusbdisk.device.
 * Callers' BeginIO queues reads and puts writes on ZZPlug's port; ZZPlug's
 * task sends the writes and hands received frames to the waiting reads.
 */
#ifndef ZZP_WIFIDEV_H
#define ZZP_WIFIDEV_H
#include <exec/types.h>
#include <stdint.h>

#define ZZW_NAME "zzwifi.device"

int   wifidev_open(void);               /* create the device and its port: 1 ok */
void  wifidev_close(void);              /* only when nobody has it open */
int   wifidev_in_use(void);             /* a network stack has it open */
ULONG wifidev_sigmask(void);
void  wifidev_service(void);            /* send the queued writes */
void  wifidev_rx(const uint8_t *eth, uint32_t len);    /* a frame from the air, as Ethernet */
void  wifidev_status(char *line);       /* one line for LIST VERBOSE */
void  wifidev_set_link(int up);         /* joined or not: while not, writes are dropped at once */
void  wifidev_send_held(void);          /* joined: the DHCP request a stack wrote too early */
int   wifidev_log(int i, char *line);   /* the i-th of the last frames, 0 = none */
void  wifidev_note_out(const uint8_t *dst, uint16_t type, const uint8_t *pl, uint32_t len);   /* log a frame we sent */

/* from wifidrv.c: the adapter the device sends through */
int   zzw_dev_mac(uint8_t mac[6]);      /* 1 = an adapter is there, its address */
int   zzw_dev_send(const uint8_t dst[6], uint16_t type, const uint8_t *data, uint32_t len);   /* XS_* */

#endif
