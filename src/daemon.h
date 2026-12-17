/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
#ifndef ZZP_DAEMON_H
#define ZZP_DAEMON_H
#include "mailbox.h"
#include "a314usb.h"
#include "a314link.h"

#define ZZP_PORTNAME "ZZPlug"
#define ZZP_ENVFILE  "ENV:ZZPlug.devices"

/* run until Ctrl-C or ZZPlug STOP: USB mice and keyboards drive the Amiga,
 * on the ZZ9000 (mb, or NULL) and on the A314 USB bridge. al and a3 are the
 * bridge's storage; have_a3 = the caller opened it already. If not, the
 * daemon looks for a314.device every 5 s and adds the bridge when it
 * appears. Hubs are watched for plugging. Returns a DOS return code. */
unsigned long zzp_stack_used(unsigned long *size);     /* zzplug.c: of our own stack, the most so far */
int zzp_daemon(struct zzp_mailbox *mb, struct zzp_a314link *al, struct zzp_a314 *a3, int have_a3, int quiet);

#endif
