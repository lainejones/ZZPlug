/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * zzpmsg.h - how ZZPlugPrefs talks to the running ZZPlug: a message to the
 * public port "ZZPlug", answered with ReplyMsg. Text answers go into the
 * sender's buffer, one item per line.
 */
#ifndef ZZP_MSG_H
#define ZZP_MSG_H
#include <exec/ports.h>

#define ZZP_MSG_LIST   1    /* buf <- "index<TAB>depth<TAB>name<TAB>what ZZPlug does with it" per device;
                             * a line "-1<TAB>0<TAB>note<TAB>" when the bus has a remark */
#define ZZP_MSG_DETAIL 2    /* arg = device index; buf <- its details, one per line */
#define ZZP_MSG_PAD    3    /* game pad number arg (0, 1): out[0] = HID buttons as the pad numbers them
                             * (bit 0 = button 1), out[1] = what lowlevel.library reads, out[2] = number
                             * of buttons, out[3] = its USB ID (vendor << 16 | product);
                             * buf <- its name, then "port N" (its joystick port), then its layout now
                             * and its built-in layout: 16 numbers each, the HID button in each place
                             * (red, blue, green, yellow, reverse, forward, reverse, forward, play,
                             * play, -, -, play, ...), 0 = none; rc = -1 when there is no such pad */
#define ZZP_MSG_RESCAN 4    /* settings changed: read ENV: again and enumerate everything again */
#define ZZP_MSG_STOP   5    /* end ZZPlug; rc = 1 and the reason in buf when it has to stay */
#define ZZP_MSG_DUMP   6    /* ZZPlug DUMP, for devices ZZPlug does not know yet:
                             * arg 0 = start: buf <- every device's descriptors (device, configuration,
                             *         HID report descriptors) as text, then reports are recorded -
                             *         from the drivers, and from HID interfaces nothing drives;
                             * arg 1 = buf <- the reports recorded since, one line each, only those
                             *         that changed; out[0] = lines, out[1] = lines lost (full);
                             *         rc = 1 when the recording ended (devices plugged or unplugged);
                             * arg 2 = stop recording */
#define ZZP_MSG_WIFI   7    /* WiFi: arg 0 = start a scan (rc -1 and the reason in buf when it cannot);
                             * arg 1 = buf <- the networks the last scan found, as text;
                             *         rc = 1 while the scan is still running;
                             * arg 2 = the same for programs: a first line "adapter<TAB>name<TAB>MAC<TAB>state"
                             *         (state: ready, scanning, ...; rc -1 and no lines when there is no
                             *         adapter), then per network "signal<TAB>channel<TAB>security bits
                             *         (WSEC_*)<TAB>BSSID<TAB>name", strongest first;
                             * arg 3 = the saved networks changed (ZZWiFi): read ENV:ZZPlug.wifi again
                             *         and join */
#define ZZP_MSG_STATUS 8    /* write ENV:ZZPlug.devices now (ZZPlug writes it when something changes and
                             * every 10 s; LIST wants the counters as they are) */

struct zzp_msg {
    struct Message m;
    UWORD cmd;
    WORD  rc;
    LONG  arg;
    ULONG out[4];
    char *buf;
    ULONG buflen;
};

#endif
