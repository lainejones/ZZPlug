/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * a314link.c - the A314 USB bridge's link over a314.device: one stream to
 * the Pi's "usbhw" service, a read always pending for its replies, and the
 * a314.device functions for A314 memory. On a TF4060 a314.device is the
 * one the card provides; nothing here knows which A314 it is.
 *
 * The a314.device interface (devices/a314.h, proto_a314.h) is from
 * niklasekstrom/a314 (CC0); the definitions are repeated here for amiga-gcc.
 */
#include <string.h>
#include <exec/types.h>
#include <exec/io.h>
#include <exec/execbase.h>
#include <exec/libraries.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "a314link.h"

#define A314_NAME       "a314.device"
#define A314_CONNECT    (CMD_NONSTD + 0)
#define A314_READ       (CMD_NONSTD + 1)
#define A314_WRITE      (CMD_NONSTD + 2)
#define A314_RESET      (CMD_NONSTD + 4)
#define A314_READ_OK    0
#define A314_WRITE_OK   0
#define INVALID_A314_ADDRESS ((ULONG)-1)

struct A314_IORequest {
    struct IORequest a314_Request;
    ULONG  a314_Socket;
    STRPTR a314_Buffer;
    WORD   a314_Length;
};

/* a314.device's memory functions (LVOs -48 .. -66) */
static ULONG AllocMemA314(struct Library *base, ULONG len)
{
    register ULONG d0 __asm("d0") = len;
    register struct Library *a6 __asm("a6") = base;
    __asm volatile ("jsr -48(a6)" : "+r"(d0) : "r"(a6) : "d1", "a0", "a1", "cc", "memory");
    return d0;
}

static void FreeMemA314(struct Library *base, ULONG addr, ULONG len)
{
    register ULONG d0 __asm("d0") = addr;
    register ULONG d1 __asm("d1") = len;
    register struct Library *a6 __asm("a6") = base;
    __asm volatile ("jsr -54(a6)" : "+r"(d0), "+r"(d1) : "r"(a6) : "a0", "a1", "cc", "memory");
}

static void WriteMemA314(struct Library *base, ULONG addr, const void *src, ULONG len)
{
    register ULONG d0 __asm("d0") = addr;
    register const void *a0 __asm("a0") = src;
    register ULONG d1 __asm("d1") = len;
    register struct Library *a6 __asm("a6") = base;
    __asm volatile ("jsr -60(a6)" : "+r"(d0), "+r"(a0), "+r"(d1) : "r"(a6) : "a1", "cc", "memory");
}

static void ReadMemA314(struct Library *base, void *dst, ULONG addr, ULONG len)
{
    register void *a0 __asm("a0") = dst;
    register ULONG d0 __asm("d0") = addr;
    register ULONG d1 __asm("d1") = len;
    register struct Library *a6 __asm("a6") = base;
    __asm volatile ("jsr -66(a6)" : "+r"(a0), "+r"(d0), "+r"(d1) : "r"(a6) : "a1", "cc", "memory");
}

#define RIOR(L) ((struct A314_IORequest *)(L)->rior)
#define WIOR(L) ((struct A314_IORequest *)(L)->wior)

static void post_read(struct zzp_a314link *L)
{
    struct A314_IORequest *r = RIOR(L);
    r->a314_Request.io_Command = A314_READ;
    r->a314_Socket = L->socket;
    r->a314_Buffer = (STRPTR)L->rbuf;
    r->a314_Length = sizeof(L->rbuf);
    SendIO(&r->a314_Request);
    L->reading = 1;
}

/* wait up to ms for a request; 1 = done (and taken), 0 = still out */
static int wait_io(struct zzp_a314link *L, struct IORequest *io, int ms)
{
    ULONG mask, tmask;
    if (CheckIO(io)) { WaitIO(io); return 1; }
    if (ms <= 0) return 0;
    if (!L->timer_open) {                       /* (no timer: poll in 20 ms steps) */
        while (!CheckIO(io) && ms > 0) { Delay(1); ms -= 20; }
        if (!CheckIO(io)) return 0;
        WaitIO(io);
        return 1;
    }
    mask = 1UL << io->io_Message.mn_ReplyPort->mp_SigBit;
    tmask = 1UL << L->tport->mp_SigBit;
    L->treq->tr_node.io_Command = TR_ADDREQUEST;
    L->treq->tr_time.tv_secs = (ULONG)ms / 1000;
    L->treq->tr_time.tv_micro = ((ULONG)ms % 1000) * 1000UL;
    SetSignal(0, tmask);
    SendIO((struct IORequest *)L->treq);
    while (!CheckIO(io) && !CheckIO((struct IORequest *)L->treq))
        Wait(mask | tmask);
    if (!CheckIO((struct IORequest *)L->treq)) AbortIO((struct IORequest *)L->treq);
    WaitIO((struct IORequest *)L->treq);
    if (!CheckIO(io)) return 0;
    WaitIO(io);
    return 1;
}

/* A CONNECT is sent once and then only looked at: with the Pi off,
 * a314.device answers it after about 20 s (older ones maybe never) */
static int l_connect(void *ctx, const char *service, int wait_ms)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    struct A314_IORequest *r = RIOR(L);
    if (L->old) return A3_CONNECT_OLD;          /* no A314 memory functions: the bridge cannot work */
    if (L->broken) return 2;                    /* a request never came back: leave a314.device alone */
    if (L->reading) return 0;
    if (!L->connecting) {
        strncpy(L->service, service, sizeof(L->service) - 1);
        r->a314_Request.io_Command = A314_CONNECT;
        r->a314_Socket = L->socket;
        r->a314_Buffer = (STRPTR)L->service;
        r->a314_Length = (WORD)strlen(L->service);
        SendIO(&r->a314_Request);
        L->connecting = 1;
    }
    if (!wait_io(L, L->rior, wait_ms)) return -1;
    L->connecting = 0;
    if (r->a314_Request.io_Error != 0) return r->a314_Request.io_Error;
    post_read(L);
    return 0;
}

static void l_reset(void *ctx)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    struct A314_IORequest *w = WIOR(L);
    if (L->broken) return;
    w->a314_Request.io_Command = A314_RESET;
    w->a314_Socket = L->socket;
    if (L->reading) {                           /* as a314usb.device: abort the read, then reset */
        AbortIO(L->rior);
        if (!wait_io(L, L->rior, 1000)) {       /* an a314.device that cannot abort: the reset ends it */
            SendIO(&w->a314_Request);
            if (!wait_io(L, L->wior, 2000) || !wait_io(L, L->rior, 2000)) { L->broken = 1; return; }
            L->reading = 0;
            return;
        }
        L->reading = 0;
    }
    SendIO(&w->a314_Request);
    if (!wait_io(L, L->wior, 2000)) L->broken = 1;
}

/* a write normally takes no time; one that does not come back means the Pi
 * is gone and this a314.device does not notice: give up on the link */
static int l_write(void *ctx, const uint8_t *msg, int len)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    struct A314_IORequest *w = WIOR(L);
    if (L->broken) return -1;
    w->a314_Request.io_Command = A314_WRITE;
    w->a314_Socket = L->socket;
    w->a314_Buffer = (STRPTR)msg;
    w->a314_Length = (WORD)len;
    SendIO(&w->a314_Request);
    if (!wait_io(L, L->wior, 2000)) {
        AbortIO(L->wior);
        if (!wait_io(L, L->wior, 500)) { L->broken = 1; return -1; }
        return -1;
    }
    return w->a314_Request.io_Error == A314_WRITE_OK ? 0 : -1;
}

/* the read that completed: its bytes, and a new one pending */
static int take_read(struct zzp_a314link *L, uint8_t *buf, int max)
{
    struct A314_IORequest *r = RIOR(L);
    int n;
    WaitIO(L->rior);
    L->reading = 0;
    if (r->a314_Request.io_Error != A314_READ_OK) return -1;
    n = r->a314_Length;
    if (n > max) n = max;
    if (n < 0) n = 0;
    memcpy(buf, L->rbuf, (size_t)n);
    post_read(L);
    return n ? n : 1;                           /* (an empty packet still counts as one) */
}

static int l_read(void *ctx, uint8_t *buf, int max, int timeout_ms)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    ULONG rmask, tmask;
    int n;
    if (!L->reading) return -1;
    if (CheckIO(L->rior)) return take_read(L, buf, max);
    if (timeout_ms <= 0 || !L->timer_open) return 0;
    rmask = 1UL << L->rport->mp_SigBit;
    tmask = 1UL << L->tport->mp_SigBit;
    L->treq->tr_node.io_Command = TR_ADDREQUEST;
    L->treq->tr_time.tv_secs = (ULONG)timeout_ms / 1000;
    L->treq->tr_time.tv_micro = ((ULONG)timeout_ms % 1000) * 1000UL;
    SetSignal(0, tmask);
    SendIO((struct IORequest *)L->treq);
    for (;;) {
        if (CheckIO(L->rior)) {
            AbortIO((struct IORequest *)L->treq);
            WaitIO((struct IORequest *)L->treq);
            n = take_read(L, buf, max);
            return n;
        }
        if (CheckIO((struct IORequest *)L->treq)) {
            WaitIO((struct IORequest *)L->treq);
            return 0;
        }
        Wait(rmask | tmask);
    }
}

static uint32_t l_mem_alloc(void *ctx, uint32_t len)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    ULONG a = AllocMemA314(L->base, len);
    return a == INVALID_A314_ADDRESS ? A3_NOMEM : a;
}

static void l_mem_free(void *ctx, uint32_t addr, uint32_t len)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    FreeMemA314(L->base, addr, len);
}

static void l_mem_write(void *ctx, uint32_t addr, const void *src, uint32_t len)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    WriteMemA314(L->base, addr, src, len);
}

static void l_mem_read(void *ctx, void *dst, uint32_t addr, uint32_t len)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    ReadMemA314(L->base, dst, addr, len);
}

static void l_delay(void *ctx, int ms)
{
    struct zzp_a314link *L = (struct zzp_a314link *)ctx;
    if (ms <= 0) return;
    if (!L->timer_open) { Delay((ms + 19) / 20); return; }
    L->treq->tr_node.io_Command = TR_ADDREQUEST;
    L->treq->tr_time.tv_secs = (ULONG)ms / 1000;
    L->treq->tr_time.tv_micro = ((ULONG)ms % 1000) * 1000UL;
    DoIO((struct IORequest *)L->treq);
}

/* milliseconds, from the DOS clock (20 ms steps are fine for timeouts of seconds) */
static uint32_t l_now(void *ctx)
{
    struct DateStamp ds;
    (void)ctx;
    DateStamp(&ds);
    return ((uint32_t)ds.ds_Days * 1440UL + (uint32_t)ds.ds_Minute) * 60000UL + (uint32_t)ds.ds_Tick * 20UL;
}

int al_poseidon_has_it(void)
{
    struct Node *n;
    int open = 0;
    Forbid();
    n = FindName(&SysBase->DeviceList, (STRPTR)"a314usb.device");
    if (n && ((struct Library *)n)->lib_OpenCnt > 0) open = 1;
    Permit();
    return open;
}

/* Use a314.device only when it is in memory already (the card's ROM put it
 * there, or a314disk/a314fs opened it), unless ENV:ZZPlug.a314 says "on"
 * ("off": never). Loading it from DEVS: would run its hardware probe at
 * every ZZPlug start, on machines that never asked for that. */
static int a314_wanted(void)
{
    char v[8];
    struct Node *n;
    if (GetVar((STRPTR)"ZZPlug.a314", (STRPTR)v, sizeof(v), 0) > 0) {
        if ((v[0] | 0x20) == 'o' && (v[1] | 0x20) == 'n') return 1;
        if ((v[0] | 0x20) == 'o' && (v[1] | 0x20) == 'f') return 0;
    }
    Forbid();
    n = FindName(&SysBase->DeviceList, (STRPTR)A314_NAME);
    Permit();
    return n != NULL;
}

int al_open(struct zzp_a314link *L)
{
    memset(L, 0, sizeof(*L));
    if (!a314_wanted()) return 0;
    if (!(L->rport = CreateMsgPort()) || !(L->wport = CreateMsgPort()) || !(L->tport = CreateMsgPort()))
        goto fail;
    if (!(L->rior = CreateIORequest(L->rport, sizeof(struct A314_IORequest))) ||
        !(L->wior = CreateIORequest(L->wport, sizeof(struct A314_IORequest))) ||
        !(L->treq = (struct timerequest *)CreateIORequest(L->tport, sizeof(struct timerequest))))
        goto fail;
    if (OpenDevice((STRPTR)A314_NAME, 0, L->rior, 0) != 0) goto fail;   /* no A314: stay quiet */
    L->dev_open = 1;
    L->wior->io_Device = L->rior->io_Device;
    L->wior->io_Unit = L->rior->io_Unit;
    L->base = (struct Library *)L->rior->io_Device;
    /* the memory functions end at LVO -66; an early a314.device (1.0 of
     * 2018 is on the A4000) may not have them, and calling one would crash */
    L->old = L->base->lib_NegSize < 66;
    if (OpenDevice((STRPTR)TIMERNAME, UNIT_MICROHZ, (struct IORequest *)L->treq, 0) == 0)
        L->timer_open = 1;
    L->socket = (ULONG)FindTask(NULL) ^ 0x5a5055UL;     /* any number unique to this opener */

    L->link.ctx = L;
    L->link.connect = l_connect;
    L->link.reset = l_reset;
    L->link.write = l_write;
    L->link.read = l_read;
    L->link.mem_alloc = l_mem_alloc;
    L->link.mem_free = l_mem_free;
    L->link.mem_write = l_mem_write;
    L->link.mem_read = l_mem_read;
    L->link.delay_ms = l_delay;
    L->link.now_ms = l_now;
    return 1;
fail:
    al_close(L);
    return 0;
}

void al_close(struct zzp_a314link *L)
{
    if (L->dev_open) {
        if (L->reading || L->connecting) {
            AbortIO(L->rior);
            if (!wait_io(L, L->rior, 3000)) L->broken = 1;
            L->reading = L->connecting = 0;
        }
        if (L->broken) {
            /* a request a314.device still holds: freeing it would let the
             * device write into freed memory. Leave it all (a few hundred
             * bytes) rather than risk that. */
            memset(L, 0, sizeof(*L));
            return;
        }
        CloseDevice(L->rior);
    }
    if (L->timer_open) CloseDevice((struct IORequest *)L->treq);
    if (L->treq) DeleteIORequest((struct IORequest *)L->treq);
    if (L->wior) DeleteIORequest(L->wior);
    if (L->rior) DeleteIORequest(L->rior);
    if (L->tport) DeleteMsgPort(L->tport);
    if (L->wport) DeleteMsgPort(L->wport);
    if (L->rport) DeleteMsgPort(L->rport);
    memset(L, 0, sizeof(*L));
}

ULONG al_sigmask(struct zzp_a314link *L)
{
    return L->rport ? 1UL << L->rport->mp_SigBit : 0;
}
