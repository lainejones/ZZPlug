/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifidev.c - zzwifi.device: SANA-II (Ethernet framing, MTU 1500) over the
 * WiFi adapter. MakeLibrary() with our own six vectors and AddDevice(), as
 * zzusbdisk.device; it lives as long as ZZPlug runs.
 *
 * BeginIO runs in the caller's task: queries are answered there, reads and
 * event requests wait in lists, writes go to ZZPlug's port. ZZPlug's task
 * sends the writes (wifidev_service) and gives each received frame to the
 * first matching read of every opener (wifidev_rx), copying with the
 * opener's own S2_CopyToBuff / S2_CopyFromBuff. Lists are touched under
 * Forbid(); a request being worked on is marked NT_UNKNOWN so AbortIO
 * leaves it alone.
 *
 * While the WiFi is not joined, writes are dropped as on an Ethernet cable
 * that is unplugged (counted as overruns), so a stack can be set up before
 * the network is there.
 */
#include <string.h>
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/devices.h>
#include <exec/errors.h>
#include <exec/io.h>
#include <devices/newstyle.h>
#include <devices/timer.h>
#include <proto/exec.h>
#include <stdio.h>
#include "sana2.h"
#include "transport.h"
#include "wifi.h"
#include "wifidev.h"

#define WIFI_MTU 1500
#define MAXMC 16

struct opener {
    struct MinNode node;
    struct MinList readq;
    APTR copyto, copyfrom;
};

static struct Device *dev;
static struct MsgPort *port;
static struct MinList openers, orphanq, eventq;
static int online, configured, exclusive, promisc;
static volatile int linkup;             /* the WiFi is joined (set by ZZPlug's task) */
static uint8_t mcast[MAXMC][6];
static int mcref[MAXMC];
static struct Sana2DeviceStats stats;
static ULONG tx_dropped, rx_unwanted;
static uint8_t txbuf[14 + WIFI_MTU + 8];

/* The last DHCP request a stack wrote while the WiFi was not joined. At boot the
 * stack asks before the join is through, and by then it may wait a minute
 * before it asks again: this one is sent for it once joined. */
#define HELDMAX 600
static uint8_t held[HELDMAX];
static volatile ULONG heldlen;          /* 0 = none */

/* the last frames each way, for LIST VERBOSE: what they were, in short */
#define NLOG 10
static char flog[NLOG][64];
static int nflog;

static void note(int out, const uint8_t *dst, const uint8_t *src, uint16_t type, const uint8_t *pl, uint32_t len)
{
    char *s;
    if (nflog == NLOG) { memmove(flog[0], flog[1], sizeof(flog[0]) * (NLOG - 1)); nflog--; }
    s = flog[nflog++];
    if (type == 0x0806 && len >= 28)
        sprintf(s, pl[7] == 1 ? "%s ARP who-has %d.%d.%d.%d tell %d.%d.%d.%d" : "%s ARP %d.%d.%d.%d is-at %02X:%02X:%02X:%02X:%02X:%02X",
                out ? "out" : "in ", pl[7] == 1 ? pl[24] : pl[14], pl[7] == 1 ? pl[25] : pl[15], pl[7] == 1 ? pl[26] : pl[16],
                pl[7] == 1 ? pl[27] : pl[17], pl[7] == 1 ? pl[14] : pl[8], pl[7] == 1 ? pl[15] : pl[9], pl[7] == 1 ? pl[16] : pl[10],
                pl[7] == 1 ? pl[17] : pl[11], pl[12], pl[13]);
    else if (type == 0x0800 && len >= 20)
        sprintf(s, "%s IP %d %d.%d.%d.%d > %d.%d.%d.%d, %lu bytes", out ? "out" : "in ", pl[9], pl[12], pl[13], pl[14], pl[15],
                pl[16], pl[17], pl[18], pl[19], (unsigned long)len);
    else
        sprintf(s, "%s type %04X to %02X:%02X:..:%02X from ..:%02X, %lu bytes", out ? "out" : "in ", type, dst[0], dst[1], dst[5],
                src ? src[5] : 0, (unsigned long)len);
}

static void list_init(struct MinList *l)
{
    l->mlh_Head = (struct MinNode *)&l->mlh_Tail;   /* NewList() is in amiga.lib */
    l->mlh_Tail = NULL;
    l->mlh_TailPred = (struct MinNode *)&l->mlh_Head;
}

/* a buffer-management function of the stack: a0 = to, a1 = from, d0 = length; d0 = ok */
static ULONG callcopy(APTR fn, APTR to, APTR from, ULONG len)
{
    register ULONG d0 __asm("d0") = len;
    register APTR a0 __asm("a0") = to;
    register APTR a1 __asm("a1") = from;
    register APTR a2 __asm("a2") = fn;
    __asm volatile ("jsr %%a2@" : "+d" (d0), "+a" (a0), "+a" (a1) : "a" (a2) : "d1", "memory", "cc");
    return d0;
}

/* a tag in a tag list, walked by hand (no utility.library needed) */
static ULONG tag_data(struct TagItem *t, ULONG tag)
{
    while (t) {
        switch (t->ti_Tag) {
        case TAG_DONE: return 0;
        case TAG_IGNORE: t++; break;
        case TAG_MORE: t = (struct TagItem *)t->ti_Data; break;
        case TAG_SKIP: t += t->ti_Data + 1; break;
        default:
            if (t->ti_Tag == tag) return t->ti_Data;
            t++;
        }
    }
    return 0;
}

static void reply(struct IOSana2Req *io)
{
    if (!(io->ios2_Req.io_Flags & IOF_QUICK))
        ReplyMsg(&io->ios2_Req.io_Message);
}

static void fail_req(struct IOSana2Req *io, BYTE err, ULONG werr)
{
    io->ios2_Req.io_Error = err;
    io->ios2_WireError = werr;
}

/* answer every request of a list with err (under Forbid) */
static void flush_list(struct MinList *l, BYTE err, ULONG werr)
{
    struct IOSana2Req *io;
    while ((io = (struct IOSana2Req *)RemHead((struct List *)l)) != NULL) {
        fail_req(io, err, werr);
        ReplyMsg(&io->ios2_Req.io_Message);
    }
}

/* keep a broadcast written while not joined if it is a DHCP request (in the caller's task); 1 = kept */
static int hold(struct opener *o, struct IOSana2Req *io)
{
    static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    ULONG len = io->ios2_DataLength;
    int kept = 0;
    if (io->ios2_PacketType != 0x0800 || len > HELDMAX || (io->ios2_Req.io_Flags & SANA2IOF_RAW)) return 0;
    if (io->ios2_Req.io_Command != S2_BROADCAST && memcmp(io->ios2_DstAddr, bcast, 6)) return 0;
    Forbid();
    heldlen = 0;
    if (callcopy(o->copyfrom, held, io->ios2_Data, len) && zzp_wifi_is_dhcp(0x0800, held, len)) { heldlen = len; kept = 1; }
    Permit();
    return kept;
}

/* S2_ONEVENT requests waiting for one of these events */
static void event(ULONG what)
{
    struct IOSana2Req *io, *next;
    Forbid();
    for (io = (struct IOSana2Req *)eventq.mlh_Head; (next = (struct IOSana2Req *)io->ios2_Req.io_Message.mn_Node.ln_Succ) != NULL; io = next)
        if (io->ios2_WireError & what) {
            Remove((struct Node *)io);
            io->ios2_WireError = what;
            io->ios2_Req.io_Error = 0;
            ReplyMsg(&io->ios2_Req.io_Message);
        }
    Permit();
}

static int mc_find(const UBYTE *a)
{
    int i;
    for (i = 0; i < MAXMC; i++) if (mcref[i] && !memcmp(mcast[i], a, 6)) return i;
    return -1;
}

/* ---- the vectors (in the caller's task) ---------------------------------- */

static void d_open(struct IOSana2Req *io __asm("a1"), ULONG unit __asm("d0"), ULONG flags __asm("d1"), struct Device *d __asm("a6"))
{
    struct opener *o;
    struct TagItem *bm = (struct TagItem *)io->ios2_BufferManagement;
    io->ios2_Req.io_Error = IOERR_OPENFAIL;
    if (unit != 0 || io->ios2_Req.io_Message.mn_Length < sizeof(struct IOSana2Req)) return;
    if (exclusive || ((flags & SANA2OPF_MINE) && d->dd_Library.lib_OpenCnt)) return;
    if (!(o = (struct opener *)AllocVec(sizeof(*o), MEMF_PUBLIC | MEMF_CLEAR))) return;
    list_init(&o->readq);
    o->copyto = (APTR)tag_data(bm, S2_CopyToBuff);
    o->copyfrom = (APTR)tag_data(bm, S2_CopyFromBuff);
    if (!o->copyto || !o->copyfrom) { FreeVec(o); io->ios2_Req.io_Error = IOERR_OPENFAIL; io->ios2_WireError = S2WERR_BUFF_ERROR; return; }
    Forbid();
    AddTail((struct List *)&openers, (struct Node *)o);
    Permit();
    if (flags & SANA2OPF_MINE) exclusive = 1;
    if (flags & SANA2OPF_PROM) promisc = 1;
    io->ios2_BufferManagement = o;
    io->ios2_Req.io_Unit = (struct Unit *)0;
    io->ios2_Req.io_Device = d;
    io->ios2_Req.io_Error = 0;
    io->ios2_Req.io_Message.mn_Node.ln_Type = NT_REPLYMSG;
    d->dd_Library.lib_OpenCnt++;
    d->dd_Library.lib_Flags &= ~LIBF_DELEXP;
}

static BPTR d_close(struct IOSana2Req *io __asm("a1"), struct Device *d __asm("a6"))
{
    struct opener *o = (struct opener *)io->ios2_BufferManagement;
    Forbid();
    if (o) {
        flush_list(&o->readq, IOERR_ABORTED, 0);
        Remove((struct Node *)o);
    }
    Permit();
    if (o) FreeVec(o);
    io->ios2_Req.io_Device = (struct Device *)-1;
    io->ios2_Req.io_Unit = (struct Unit *)-1;
    d->dd_Library.lib_OpenCnt--;
    if (!d->dd_Library.lib_OpenCnt) { exclusive = 0; promisc = 0; }
    return 0;
}

static BPTR d_expunge(struct Device *d __asm("a6"))
{
    d->dd_Library.lib_Flags |= LIBF_DELEXP;     /* ZZPlug removes it itself when it stops */
    return 0;
}

static ULONG d_null(void) { return 0; }

static void d_beginio(struct IOSana2Req *io __asm("a1"), struct Device *d __asm("a6"))
{
    struct opener *o = (struct opener *)io->ios2_BufferManagement;
    uint8_t mac[6];
    int i;
    (void)d;
    io->ios2_Req.io_Error = 0;
    io->ios2_WireError = 0;
    io->ios2_Req.io_Message.mn_Node.ln_Type = NT_MESSAGE;
    switch (io->ios2_Req.io_Command) {
    case CMD_READ:
        if (!online) { fail_req(io, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE); break; }
        io->ios2_Req.io_Flags &= ~IOF_QUICK;
        Forbid();
        AddTail((struct List *)&o->readq, (struct Node *)io);
        Permit();
        return;
    case S2_READORPHAN:
        if (!online) { fail_req(io, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE); break; }
        io->ios2_Req.io_Flags &= ~IOF_QUICK;
        Forbid();
        AddTail((struct List *)&orphanq, (struct Node *)io);
        Permit();
        return;
    case CMD_WRITE: case S2_BROADCAST: case S2_MULTICAST:
        if (!online) { fail_req(io, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE); break; }
        if (io->ios2_Req.io_Command == S2_MULTICAST && !(io->ios2_DstAddr[0] & 1)) { fail_req(io, S2ERR_BAD_ADDRESS, S2WERR_BAD_MULTICAST); break; }
        if (!linkup) {                          /* not joined: dropped here and now, as on an unplugged
                                                 * cable; a stack starting at boot waits for nothing */
            if (!hold(o, io)) { tx_dropped++; stats.Overruns++; }
            break;
        }
        io->ios2_Req.io_Flags &= ~IOF_QUICK;
        PutMsg(port, &io->ios2_Req.io_Message);
        return;
    case S2_ONEVENT: {
        ULONG want = io->ios2_WireError & (S2EVENT_ONLINE | S2EVENT_OFFLINE | S2EVENT_ERROR | S2EVENT_TX | S2EVENT_RX |
                                          S2EVENT_BUFF | S2EVENT_HARDWARE | S2EVENT_SOFTWARE);
        if (!want) { fail_req(io, S2ERR_NOT_SUPPORTED, S2WERR_BAD_EVENT); break; }
        if ((want & S2EVENT_ONLINE) && online) { io->ios2_WireError = S2EVENT_ONLINE; break; }
        if ((want & S2EVENT_OFFLINE) && !online) { io->ios2_WireError = S2EVENT_OFFLINE; break; }
        io->ios2_WireError = want;
        io->ios2_Req.io_Flags &= ~IOF_QUICK;
        Forbid();
        AddTail((struct List *)&eventq, (struct Node *)io);
        Permit();
        return;
    }
    case S2_ONLINE:
        if (!configured) { fail_req(io, S2ERR_BAD_STATE, S2WERR_NOT_CONFIGURED); break; }
        if (!online) { online = 1; reply(io); event(S2EVENT_ONLINE); return; }
        break;
    case S2_OFFLINE:
        if (online) {
            struct opener *p;
            online = 0;
            Forbid();
            heldlen = 0;
            for (p = (struct opener *)openers.mlh_Head; p->node.mln_Succ; p = (struct opener *)p->node.mln_Succ)
                flush_list(&p->readq, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE);
            flush_list(&orphanq, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE);
            Permit();
            reply(io);
            event(S2EVENT_OFFLINE);
            return;
        }
        break;
    case S2_DEVICEQUERY: {
        struct Sana2DeviceQuery *q = (struct Sana2DeviceQuery *)io->ios2_StatData;
        ULONG n;
        if (!q) { fail_req(io, S2ERR_BAD_ARGUMENT, S2WERR_NULL_POINTER); break; }
        n = q->SizeAvailable < sizeof(*q) ? q->SizeAvailable : sizeof(*q);
        if (n < 30) { fail_req(io, S2ERR_BAD_ARGUMENT, S2WERR_BAD_STATDATA); break; }
        q->SizeSupplied = n;
        q->DevQueryFormat = 0;
        q->DeviceLevel = 0;
        q->AddrFieldSize = 48;
        q->MTU = WIFI_MTU;
        q->BPS = 54000000;
        q->HardwareType = S2WireType_Ethernet;
        if (n >= sizeof(*q)) q->RawMTU = WIFI_MTU + 14;
        break;
    }
    case S2_GETSTATIONADDRESS:
        if (!zzw_dev_mac(mac)) { fail_req(io, S2ERR_OUTOFSERVICE, S2WERR_GENERIC_ERROR); break; }
        memset(io->ios2_SrcAddr, 0, SANA2_MAX_ADDR_BYTES);
        memset(io->ios2_DstAddr, 0, SANA2_MAX_ADDR_BYTES);
        memcpy(io->ios2_SrcAddr, mac, 6);       /* the address in use: always the adapter's own */
        memcpy(io->ios2_DstAddr, mac, 6);       /* the factory address */
        break;
    case S2_CONFIGINTERFACE:
        if (configured) { fail_req(io, S2ERR_BAD_STATE, S2WERR_IS_CONFIGURED); break; }
        if (!zzw_dev_mac(mac)) { fail_req(io, S2ERR_OUTOFSERVICE, S2WERR_GENERIC_ERROR); break; }
        configured = 1;
        if (!online) { online = 1; reply(io); event(S2EVENT_ONLINE); return; }
        break;
    case S2_ADDMULTICASTADDRESS:
        if (!(io->ios2_SrcAddr[0] & 1)) { fail_req(io, S2ERR_BAD_ADDRESS, S2WERR_BAD_MULTICAST); break; }
        Forbid();
        if ((i = mc_find(io->ios2_SrcAddr)) >= 0) mcref[i]++;
        else {
            for (i = 0; i < MAXMC && mcref[i]; i++)
                ;
            if (i < MAXMC) { memcpy(mcast[i], io->ios2_SrcAddr, 6); mcref[i] = 1; }
            else promisc |= 2;                  /* full: take all multicast */
        }
        Permit();
        break;
    case S2_DELMULTICASTADDRESS:
        Forbid();
        if ((i = mc_find(io->ios2_SrcAddr)) >= 0) mcref[i]--;
        Permit();
        break;
    case S2_TRACKTYPE: case S2_UNTRACKTYPE:
        break;                                  /* accepted; only global statistics are kept */
    case S2_GETTYPESTATS:
        if (io->ios2_StatData) memset(io->ios2_StatData, 0, 5 * sizeof(ULONG));
        break;
    case S2_GETSPECIALSTATS:
        if (io->ios2_StatData) {
            struct Sana2SpecialStatHeader *h = (struct Sana2SpecialStatHeader *)io->ios2_StatData;
            h->RecordCountSupplied = 0;
        }
        break;
    case S2_GETGLOBALSTATS:
        if (!io->ios2_StatData) { fail_req(io, S2ERR_BAD_ARGUMENT, S2WERR_NULL_POINTER); break; }
        memcpy(io->ios2_StatData, &stats, sizeof(stats));
        break;
    case CMD_FLUSH: {
        struct opener *p;
        Forbid();
        for (p = (struct opener *)openers.mlh_Head; p->node.mln_Succ; p = (struct opener *)p->node.mln_Succ)
            flush_list(&p->readq, IOERR_ABORTED, 0);
        flush_list(&orphanq, IOERR_ABORTED, 0);
        flush_list(&eventq, IOERR_ABORTED, 0);
        Permit();
        break;
    }
    case NSCMD_DEVICEQUERY: {
        static const UWORD cmds[] = { CMD_READ, CMD_WRITE, CMD_FLUSH, S2_DEVICEQUERY, S2_GETSTATIONADDRESS,
                                      S2_CONFIGINTERFACE, S2_ADDMULTICASTADDRESS, S2_DELMULTICASTADDRESS, S2_MULTICAST,
                                      S2_BROADCAST, S2_TRACKTYPE, S2_UNTRACKTYPE, S2_GETTYPESTATS, S2_GETSPECIALSTATS,
                                      S2_GETGLOBALSTATS, S2_ONEVENT, S2_READORPHAN, S2_ONLINE, S2_OFFLINE, NSCMD_DEVICEQUERY, 0 };
        struct NSDeviceQueryResult *q = (struct NSDeviceQueryResult *)io->ios2_Data;
        struct IOStdReq *std = (struct IOStdReq *)io;
        if (!q || std->io_Length < 16) { io->ios2_Req.io_Error = IOERR_BADLENGTH; break; }
        q->nsdqr_DevQueryFormat = 0;
        q->nsdqr_SizeAvailable = 16;
        q->nsdqr_DeviceType = NSDEVTYPE_SANA2;
        q->nsdqr_DeviceSubType = 0;
        q->nsdqr_SupportedCommands = (UWORD *)cmds;
        std->io_Actual = 16;
        break;
    }
    default:
        io->ios2_Req.io_Error = IOERR_NOCMD;
        break;
    }
    reply(io);
}

static LONG d_abortio(struct IOSana2Req *io __asm("a1"), struct Device *d __asm("a6"))
{
    (void)d;
    Forbid();
    if (io->ios2_Req.io_Message.mn_Node.ln_Type == NT_MESSAGE) {    /* waiting in a list or on the port */
        Remove((struct Node *)io);
        io->ios2_Req.io_Error = IOERR_ABORTED;
        io->ios2_WireError = 0;
        ReplyMsg(&io->ios2_Req.io_Message);
    }
    Permit();
    return 0;
}

/* ---- ZZPlug's side ------------------------------------------------------------ */

int wifidev_open(void)
{
    static APTR vectors[] = { (APTR)d_open, (APTR)d_close, (APTR)d_expunge, (APTR)d_null,
                              (APTR)d_beginio, (APTR)d_abortio, (APTR)-1 };
    list_init(&openers); list_init(&orphanq); list_init(&eventq);
    online = configured = exclusive = promisc = 0;
    heldlen = 0;
    memset(mcref, 0, sizeof(mcref));
    memset(&stats, 0, sizeof(stats));
    if (!(port = CreateMsgPort())) return 0;
    Forbid();
    if (FindName(&SysBase->DeviceList, (STRPTR)ZZW_NAME)) { Permit(); return 0; }
    Permit();
    dev = (struct Device *)MakeLibrary(vectors, NULL, NULL, sizeof(struct Device), 0);
    if (!dev) return 0;
    dev->dd_Library.lib_Node.ln_Type = NT_DEVICE;
    dev->dd_Library.lib_Node.ln_Name = (char *)ZZW_NAME;
    dev->dd_Library.lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    dev->dd_Library.lib_Version = 0;
    dev->dd_Library.lib_Revision = 1;
    dev->dd_Library.lib_IdString = (APTR)"zzwifi.device 0.2 (16.12.2026) ZZPlug WiFi";
    AddDevice(dev);
    return 1;
}

int wifidev_in_use(void)
{
    return dev && dev->dd_Library.lib_OpenCnt > 0;
}

void wifidev_close(void)
{
    struct IOSana2Req *io;
    if (port) {                                 /* writes still on the port */
        while ((io = (struct IOSana2Req *)GetMsg(port)) != NULL) {
            fail_req(io, IOERR_ABORTED, 0);
            ReplyMsg(&io->ios2_Req.io_Message);
        }
    }
    if (dev) {
        Forbid();
        Remove(&dev->dd_Library.lib_Node);
        Permit();
        FreeMem((UBYTE *)dev - dev->dd_Library.lib_NegSize, dev->dd_Library.lib_NegSize + dev->dd_Library.lib_PosSize);
        dev = NULL;
    }
    if (port) { DeleteMsgPort(port); port = NULL; }
}

ULONG wifidev_sigmask(void)
{
    return port ? (1UL << port->mp_SigBit) : 0;
}

void wifidev_service(void)
{
    struct IOSana2Req *io;
    if (!port) return;
    for (;;) {
        struct opener *o;
        const uint8_t *dst;
        uint16_t type;
        ULONG len;
        int r;
        Forbid();
        io = (struct IOSana2Req *)GetMsg(port);
        if (io) io->ios2_Req.io_Message.mn_Node.ln_Type = NT_UNKNOWN;    /* being worked on: AbortIO leaves it */
        Permit();
        if (!io) break;
        o = (struct opener *)io->ios2_BufferManagement;
        len = io->ios2_DataLength;
        if (io->ios2_Req.io_Flags & SANA2IOF_RAW) {
            if (len < 14 || len > 14 + WIFI_MTU) { fail_req(io, S2ERR_MTU_EXCEEDED, S2WERR_GENERIC_ERROR); goto done; }
            if (!callcopy(o->copyfrom, txbuf, io->ios2_Data, len)) { fail_req(io, S2ERR_NO_RESOURCES, S2WERR_BUFF_ERROR); goto done; }
            dst = txbuf;
            type = (uint16_t)((txbuf[12] << 8) | txbuf[13]);
            note(1, dst, NULL, type, txbuf + 14, len - 14);
            r = zzw_dev_send(dst, type, txbuf + 14, len - 14);
        } else {
            static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
            if (len > WIFI_MTU) { fail_req(io, S2ERR_MTU_EXCEEDED, S2WERR_GENERIC_ERROR); goto done; }
            if (!callcopy(o->copyfrom, txbuf, io->ios2_Data, len)) { fail_req(io, S2ERR_NO_RESOURCES, S2WERR_BUFF_ERROR); goto done; }
            dst = io->ios2_Req.io_Command == S2_BROADCAST ? bcast : io->ios2_DstAddr;
            type = (uint16_t)io->ios2_PacketType;
            note(1, dst, NULL, type, txbuf, len);
            r = zzw_dev_send(dst, type, txbuf, len);
        }
        if (r == XS_OK) {
            stats.PacketsSent++;
            if (heldlen && !(io->ios2_Req.io_Flags & SANA2IOF_RAW) && zzp_wifi_is_dhcp(type, txbuf, len)) heldlen = 0;   /* asked again itself */
        }
        else if (r == XS_OFFLINE) { tx_dropped++; stats.Overruns++; }   /* not joined: as on an unplugged cable */
        else { fail_req(io, S2ERR_TX_FAILURE, S2WERR_GENERIC_ERROR); event(S2EVENT_TX | S2EVENT_ERROR); }
    done:
        ReplyMsg(&io->ios2_Req.io_Message);
    }
}

#define MAXTAKE 8

void wifidev_rx(const uint8_t *eth, uint32_t len)
{
    struct IOSana2Req *take[MAXTAKE], *io;
    struct opener *o;
    uint16_t type;
    int bc, mc, n = 0, i;
    if (!dev || !online || len < 14) return;
    type = (uint16_t)((eth[12] << 8) | eth[13]);
    bc = (eth[0] & eth[1] & eth[2] & eth[3] & eth[4] & eth[5]) == 0xff;
    mc = !bc && (eth[0] & 1);
    if (mc && !promisc && mc_find(eth) < 0) return;
    if (type != 0x86DD) note(0, eth, eth + 6, type, eth + 14, len - 14);   /* (IPv6 chatter left out) */
    stats.PacketsReceived++;
    Forbid();
    for (o = (struct opener *)openers.mlh_Head; o->node.mln_Succ && n < MAXTAKE; o = (struct opener *)o->node.mln_Succ)
        for (io = (struct IOSana2Req *)o->readq.mlh_Head; io->ios2_Req.io_Message.mn_Node.ln_Succ;
             io = (struct IOSana2Req *)io->ios2_Req.io_Message.mn_Node.ln_Succ)
            if (io->ios2_PacketType == type) {
                Remove((struct Node *)io);
                io->ios2_Req.io_Message.mn_Node.ln_Type = NT_UNKNOWN;
                take[n++] = io;
                break;
            }
    if (!n) {
        stats.UnknownTypesReceived++;
        if ((io = (struct IOSana2Req *)RemHead((struct List *)&orphanq)) != NULL) {
            io->ios2_Req.io_Message.mn_Node.ln_Type = NT_UNKNOWN;
            take[n++] = io;
        }
    }
    Permit();
    if (!n) { rx_unwanted++; return; }
    for (i = 0; i < n; i++) {
        int raw;
        io = take[i];
        o = (struct opener *)io->ios2_BufferManagement;
        raw = io->ios2_Req.io_Flags & SANA2IOF_RAW;
        memset(io->ios2_SrcAddr, 0, SANA2_MAX_ADDR_BYTES);
        memset(io->ios2_DstAddr, 0, SANA2_MAX_ADDR_BYTES);
        memcpy(io->ios2_DstAddr, eth, 6);
        memcpy(io->ios2_SrcAddr, eth + 6, 6);
        io->ios2_PacketType = type;
        io->ios2_DataLength = raw ? len : len - 14;
        io->ios2_Req.io_Flags &= ~(SANA2IOF_BCAST | SANA2IOF_MCAST);
        if (bc) io->ios2_Req.io_Flags |= SANA2IOF_BCAST;
        else if (mc) io->ios2_Req.io_Flags |= SANA2IOF_MCAST;
        io->ios2_Req.io_Error = 0;
        io->ios2_WireError = 0;
        if (!callcopy(o->copyto, io->ios2_Data, (APTR)(raw ? eth : eth + 14), io->ios2_DataLength)) {
            fail_req(io, S2ERR_NO_RESOURCES, S2WERR_BUFF_ERROR);
            stats.Overruns++;
        }
        ReplyMsg(&io->ios2_Req.io_Message);
    }
}

void wifidev_note_out(const uint8_t *dst, uint16_t type, const uint8_t *pl, uint32_t len)
{
    note(1, dst, NULL, type, pl, len);
}

void wifidev_set_link(int up)
{
    linkup = up;
}

void wifidev_send_held(void)
{
    static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    ULONG len;
    Forbid();
    if ((len = heldlen) != 0) memcpy(txbuf, held, len);
    heldlen = 0;
    Permit();
    if (!len || !online) return;
    note(1, bcast, NULL, 0x0800, txbuf, len);
    if (zzw_dev_send(bcast, 0x0800, txbuf, len) == XS_OK) stats.PacketsSent++;
    else { tx_dropped++; stats.Overruns++; }
}

int wifidev_log(int i, char *line)
{
    if (i < 0 || i >= nflog) return 0;
    strcpy(line, flog[i]);
    return 1;
}

void wifidev_status(char *line)
{
    struct opener *o;
    int n = 0;
    Forbid();
    for (o = (struct opener *)openers.mlh_Head; o->node.mln_Succ; o = (struct opener *)o->node.mln_Succ) n++;
    Permit();
    sprintf(line, "%s: %d opener%s, %s; %lu frames received, %lu sent, %lu dropped while not joined, %lu nobody wanted",
            ZZW_NAME, n, n == 1 ? "" : "s", online ? "online" : configured ? "offline" : "not configured",
            (unsigned long)stats.PacketsReceived, (unsigned long)stats.PacketsSent, (unsigned long)tx_dropped,
            (unsigned long)rx_unwanted);
}
