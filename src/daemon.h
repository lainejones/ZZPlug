/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
#ifndef ZZP_DAEMON_H
#define ZZP_DAEMON_H
#include "mailbox.h"
#include "a314usb.h"

#define ZZP_PORTNAME "ZZPlug"
#define ZZP_ENVFILE  "ENV:ZZPlug.devices"

/* run until Ctrl-C or ZZPlug STOP: USB mice and keyboards drive the Amiga,
 * on the ZZ9000 (mb, or NULL) and on the A314 USB bridge (a3, or NULL; a3mask
 * = its "a reply came" signal),
 * hubs are watched for plugging. Returns a DOS return code. */
int zzp_daemon(struct zzp_mailbox *mb, struct zzp_a314 *a3, unsigned long a3mask, int quiet);

#endif
