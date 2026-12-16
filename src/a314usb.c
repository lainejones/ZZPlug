/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * a314usb.c - USB through the A314 bridge: the usbhw service on the Pi.
 *
 * Control and bulk transfers go one at a time through a 4 KB buffer of A314
 * memory: OUT data is written there first, the request says where it is,
 * the Pi reads or fills it and answers with a status and a length. A bulk
 * transfer longer than the buffer goes in pieces of whole packets; a short
 * IN piece ends it. Interrupt IN transfers wait on the Pi until the device
 * has data, several at once, and their data comes back in the reply; that
 * is ZZPlug's periodic ARM (send the request), REAP (has the reply come?)
 * and STOP (abort it on the Pi).
 *
 * The Pi has done the real enumeration: what the Amiga sees is the bridge's
 * hub at address 1 (full speed, up to 4 ports, no speeds in its port
 * status) with Linux's devices on its ports. ZZPlug's hub code drives it
 * like any hub: a port reset makes the device on it answer at address 0,
 * SET_ADDRESS gives it the Amiga-side address. Hubs on the Pi stay on the Pi.
 */
#include <string.h>
#include "a314usb.h"
#include "usbdefs.h"

#define CTRL_WAIT_MS 8000           /* the Pi gives libusb 5 s per transfer, then answers */
#define BULK_EXTRA_MS 3000

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t get16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static void why(struct zzp_a314 *a, const char *s)
{
    strncpy(a->why, s, sizeof(a->why) - 1);
    a->why[sizeof(a->why) - 1] = 0;
}

void a3_init(struct zzp_a314 *a, struct zzp_a314_link *l)
{
    memset(a, 0, sizeof(*a));
    a->l = l;
    a->buf = A3_NOMEM;
    a->next_id = 1;
    why(a, "the A314 USB bridge is not connected");
}

static void drop_stream(struct zzp_a314 *a)
{
    if (!a->connected) return;
    a->l->reset(a->l->ctx);
    if (a->buf != A3_NOMEM) a->l->mem_free(a->l->ctx, a->buf, A3_BUFSIZE);
    a->buf = A3_NOMEM;
    a->connected = 0;
    memset(a->slot, 0, sizeof(a->slot));
}

/* the stream died under a transfer: say so, and let the next root check reconnect */
static void lost(struct zzp_a314 *a, const char *s)
{
    drop_stream(a);
    a->lost++;
    a->retry = 0;
    why(a, s);
}

void a3_disconnect(struct zzp_a314 *a)
{
    drop_stream(a);
    why(a, "the A314 USB bridge is not connected");
}

int a3_connect(struct zzp_a314 *a, int wait)
{
    int r;
    if (a->connected) return 1;
    if (a->busy) { why(a, "Poseidon's a314usb.device has the A314 USB bridge"); return 0; }
    r = a->l->connect(a->l->ctx, A3_SERVICE, wait ? 3000 : 0);
    a->connecting = r == -1;
    if (r == -1) { why(a, "waiting for the Pi to answer (A314 USB bridge)"); return 0; }
    a->connects++;
    a->connect_err = r;
    if (r != 0) {
        if (r == 3)     /* A314_CONNECT_UNKNOWN_SERVICE: also what a second client gets */
            why(a, "the Pi has no usbhw service, or another program uses it (A314 1.3 adds it; on a TF4060: tfpi 1.5)");
        else if (r == A3_CONNECT_OLD)
            why(a, "this a314.device is too old for the USB bridge (it has no A314 memory functions)");
        else
            why(a, "the A314 could not open a stream to the Pi");
        return 0;
    }
    a->buf = a->l->mem_alloc(a->l->ctx, A3_BUFSIZE);
    if (a->buf == A3_NOMEM) {
        a->l->reset(a->l->ctx);
        a->connect_err = -1;
        why(a, "no A314 memory for the USB bridge's 4 KB buffer");
        return 0;
    }
    a->connected = 1;
    a->hub_bcd = 0;
    memset(a->slot, 0, sizeof(a->slot));
    a->why[0] = 0;
    if (wait) a->l->delay_ms(a->l->ctx, A3_CONNECT_WAIT_MS);
    return 1;
}

int a3_pending(struct zzp_a314 *a)
{
    int i, n = 0;
    for (i = 0; i < A3_SLOTS; i++)
        if (a->slot[i].used && !a->slot[i].done) n++;
    return n;
}

static int map_status(int st)
{
    switch (st) {
    case A3_ST_OK:    return XS_OK;
    case A3_ST_STALL: return XS_STALL;
    case A3_ST_NAK:   return XS_TIMEOUT;
    default:          return XS_ERROR;
    }
}

/* the reply to a control or bulk request, while one is awaited */
struct reply { uint8_t kind, status; uint16_t actual; uint32_t id; };

/* one message from the Pi: an interrupt reply goes to its slot (1), a
 * control or bulk reply to *rp (2); 0 = none in time; -1 = the stream is gone */
static int pump(struct zzp_a314 *a, int timeout_ms, struct reply *rp)
{
    uint8_t m[A3_MSG_MAX + 16];
    int n = a->l->read(a->l->ctx, m, sizeof(m), timeout_ms), i;
    uint32_t id, actual;
    if (n == 0) return 0;
    if (n < 0) { lost(a, "the A314 stream to the Pi closed"); return -1; }
    if (n < 8) return 1;                       /* (a314usb.device ignores these too) */
    a->replies++;
    actual = get16(m + 2);
    id = get32(m + 4);
    if (m[0] != A3_INT_RES) {
        if (rp) { rp->kind = m[0]; rp->status = m[1]; rp->actual = (uint16_t)actual; rp->id = id; }
        return 2;
    }
    for (i = 0; i < A3_SLOTS; i++) {
        struct a3_slot *s = &a->slot[i];
        if (!s->used || s->done || s->id != id) continue;
        if (actual > s->len) actual = s->len;
        if (s->ep & 0x80) {                     /* IN: the data follows the header */
            if (actual > (uint32_t)(n - 8)) actual = (uint32_t)(n - 8);
            memcpy(s->data, m + 8, actual);
        }
        s->got = (uint16_t)actual;
        s->status = m[1];
        s->done = 1;
        return 1;
    }
    a->late++;                                  /* aborted already */
    return 1;
}

static int a3_send(struct zzp_a314 *a, const uint8_t *m, int len)
{
    a->sent++;
    if (a->l->write(a->l->ctx, m, len) != 0) { lost(a, "the A314 stream to the Pi closed"); return 0; }
    return 1;
}

/* wait for the reply of kind to request id */
static int await(struct zzp_a314 *a, uint8_t kind, uint32_t id, uint32_t wait_ms, struct reply *rp)
{
    uint32_t start = a->l->now_ms(a->l->ctx), el;
    for (;;) {
        int r;
        el = a->l->now_ms(a->l->ctx) - start;
        if (el >= wait_ms) {
            /* the Pi always answers; one that does not has lost the stream */
            lost(a, "the Pi's usbhw service stopped answering");
            return XS_TIMEOUT;
        }
        r = pump(a, (int)(wait_ms - el), rp);
        if (r < 0) return XS_OFFLINE;
        if (r == 2) {
            if (rp->kind == kind && rp->id == id) return XS_OK;
            a->late++;                          /* an answer to something given up on */
        }
    }
}

static int control(struct zzp_a314 *a, struct zzp_xfer *x)
{
    uint8_t m[18];
    struct reply rp;
    int in = (x->setup[0] & 0x80) != 0, r;
    uint32_t value = (uint32_t)(x->setup[2] | (x->setup[3] << 8));
    uint32_t index = (uint32_t)(x->setup[4] | (x->setup[5] << 8));
    uint32_t wlen = (uint32_t)(x->setup[6] | (x->setup[7] << 8));
    uint32_t id, n;

    if (in && wlen > A3_BUFSIZE) wlen = A3_BUFSIZE;     /* the Pi writes IN data into the buffer: never more */
    if (!in && wlen > A3_BUFSIZE) return XS_BADPARAM;
    if (!in && wlen) {
        if (!x->data || x->len < wlen) return XS_BADPARAM;
        a->l->mem_write(a->l->ctx, a->buf, x->data, wlen);
    }
    id = a->next_id++;
    m[0] = A3_CONTROL_REQ;
    m[1] = x->addr;
    m[2] = x->setup[0];
    m[3] = x->setup[1];
    put16(m + 4, value);                        /* the setup fields big-endian, as the Pi unpacks them */
    put16(m + 6, index);
    put16(m + 8, wlen);
    put32(m + 10, a->buf);
    put32(m + 14, id);
    if (!a3_send(a, m, sizeof(m))) return XS_OFFLINE;
    r = await(a, A3_CONTROL_RES, id, CTRL_WAIT_MS, &rp);
    if (r != XS_OK) return r;
    r = map_status(rp.status);
    if (r != XS_OK) return r;
    n = rp.actual;
    if (in) {
        if (n > wlen) n = wlen;
        if (n > x->len) n = x->len;
        if (n && x->data) a->l->mem_read(a->l->ctx, x->data, a->buf, n);
        if (x->addr == 1 && x->setup[0] == 0x80 && x->setup[1] == 6 && value == 0x0100 && n >= 14 && x->data)
            a->hub_bcd = (uint16_t)(x->data[12] | (x->data[13] << 8));  /* which bridge is this? */
    } else if (n > wlen)
        n = wlen;
    x->actual = n;
    return XS_OK;
}

static int bulk(struct zzp_a314 *a, struct zzp_xfer *x)
{
    uint8_t m[16];
    struct reply rp;
    uint32_t piece, off = 0, n, got, id, wait;
    uint8_t ep = (uint8_t)((x->ep & 0x0f) | (x->dir_in ? 0x80 : 0));
    int r, poll = x->dir_in && (x->flags & XF_POLL);

    /* an older bridge waits 5 s for data, and everything else waits with it */
    if (poll && a->hub_bcd < A3_BCD_POLL) return XS_UNSUPPORTED;

    /* whole packets that fit the buffer, so only the last piece is short */
    piece = A3_BUFSIZE;
    if (x->maxpkt && x->maxpkt <= A3_BUFSIZE) piece = (A3_BUFSIZE / x->maxpkt) * x->maxpkt;
    wait = (x->timeout_ms > 5000 ? x->timeout_ms : 5000) + BULK_EXTRA_MS;
    x->actual = 0;
    do {
        n = x->len - off;
        if (n > piece) n = piece;
        if (!x->dir_in && n) a->l->mem_write(a->l->ctx, a->buf, x->data + off, n);
        id = a->next_id++;
        m[0] = A3_BULK_REQ;
        m[1] = x->addr;
        m[2] = ep;
        m[3] = poll ? A3_BULK_POLL : 0;
        put16(m + 4, x->maxpkt);
        put16(m + 6, n);
        put32(m + 8, a->buf);
        put32(m + 12, id);
        if (!a3_send(a, m, sizeof(m))) return XS_OFFLINE;
        r = await(a, A3_BULK_RES, id, wait, &rp);
        if (r != XS_OK) return r;
        r = map_status(rp.status);
        if (poll && rp.status == A3_ST_NAK) return off ? XS_OK : XS_NAK;    /* the data ended with the last piece */
        if (r != XS_OK) { x->actual = off; return r; }
        got = rp.actual;
        if (got > n) got = n;
        if (x->dir_in && got) a->l->mem_read(a->l->ctx, x->data + off, a->buf, got);
        off += got;
        x->actual = off;
        if (got < n) break;                     /* a short packet ends the transfer */
    } while (off < x->len);
    return XS_OK;
}

static struct a3_slot *find_slot(struct zzp_a314 *a, uint8_t addr, uint8_t ep)
{
    int i;
    for (i = 0; i < A3_SLOTS; i++)
        if (a->slot[i].used && a->slot[i].addr == addr && a->slot[i].ep == ep) return &a->slot[i];
    return NULL;
}

/* start an interrupt transfer on the Pi; OUT data rides in the request */
static struct a3_slot *int_start(struct zzp_a314 *a, struct zzp_xfer *x, uint8_t ep, int *rc)
{
    uint8_t m[A3_MSG_MAX];
    struct a3_slot *s = NULL;
    uint32_t len = x->len > A3_INT_MAX ? A3_INT_MAX : x->len;
    int i, mlen = 16;
    if (!(ep & 0x80) && x->len > A3_INT_MAX) { *rc = XS_BADPARAM; return NULL; }
    for (i = 0; i < A3_SLOTS && !s; i++)
        if (!a->slot[i].used) s = &a->slot[i];
    if (!s) { *rc = XS_ERROR; return NULL; }
    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->addr = x->addr;
    s->ep = ep;
    s->len = (uint16_t)len;
    s->id = a->next_id++;
    m[0] = A3_INT_REQ;
    m[1] = x->addr;
    m[2] = ep;
    m[3] = 0;
    put16(m + 4, x->maxpkt);
    put16(m + 6, len);
    put32(m + 8, a->buf);
    put32(m + 12, s->id);
    if (!(ep & 0x80) && len) { memcpy(m + 16, x->data, len); mlen += (int)len; }
    if (!a3_send(a, m, mlen)) { *rc = XS_OFFLINE; return NULL; }
    *rc = XS_OK;
    return s;
}

static void int_abort(struct zzp_a314 *a, struct a3_slot *s)
{
    uint8_t m[8];
    if (!s->done && a->connected) {
        m[0] = A3_ABORT_REQ; m[1] = m[2] = m[3] = 0;
        put32(m + 4, s->id);
        a3_send(a, m, sizeof(m));
    }
    memset(s, 0, sizeof(*s));
}

/* a finished interrupt transfer's result into x */
static int int_take(struct a3_slot *s, struct zzp_xfer *x)
{
    int r = map_status(s->status);
    uint32_t n = s->got;
    if (r == XS_OK && (s->ep & 0x80)) {
        if (n > x->len) n = x->len;
        if (n && x->data) memcpy(x->data, s->data, n);
    }
    x->actual = r == XS_OK ? n : 0;
    memset(s, 0, sizeof(*s));
    return r;
}

/* a one-off interrupt transfer (ZZPlug's drivers poll with periodic instead) */
static int interrupt(struct zzp_a314 *a, struct zzp_xfer *x)
{
    uint8_t ep = (uint8_t)((x->ep & 0x0f) | (x->dir_in ? 0x80 : 0));
    uint32_t start, wait = x->timeout_ms ? x->timeout_ms : 1000;
    struct a3_slot *s;
    int rc;
    if (find_slot(a, x->addr, ep)) return XS_BADPARAM;     /* armed already: that one gets the data */
    s = int_start(a, x, ep, &rc);
    if (!s) return rc;
    if (!x->dir_in && wait < CTRL_WAIT_MS) wait = CTRL_WAIT_MS;
    start = a->l->now_ms(a->l->ctx);
    while (!s->done) {
        uint32_t el = a->l->now_ms(a->l->ctx) - start;
        if (el >= wait) {
            if (x->dir_in) { int_abort(a, s); x->actual = 0; return XS_NAK; }   /* nothing came: as a NAK */
            lost(a, "the Pi's usbhw service stopped answering");
            return XS_TIMEOUT;
        }
        if (pump(a, (int)(wait - el), NULL) < 0) return XS_OFFLINE;
    }
    return int_take(s, x);
}

/* ---- the zzp_transport ---- */

static int a3_xfer(void *ctx, struct zzp_xfer *x)
{
    struct zzp_a314 *a = (struct zzp_a314 *)ctx;
    x->actual = 0;
    if (!a->connected) return XS_OFFLINE;
    switch (x->type) {
    case XT_CONTROL:   return control(a, x);
    case XT_BULK:      return bulk(a, x);
    case XT_INTERRUPT: return interrupt(a, x);
    }
    return XS_UNSUPPORTED;
}

static int a3_periodic(void *ctx, int op, struct zzp_xfer *x, uint16_t interval, uint16_t generation)
{
    struct zzp_a314 *a = (struct zzp_a314 *)ctx;
    uint8_t ep = (uint8_t)((x->ep & 0x0f) | (x->dir_in ? 0x80 : 0));
    struct a3_slot *s;
    int rc;
    (void)interval; (void)generation;           /* the Pi reads the endpoint as fast as it sends */
    if (!a->connected) return op == PO_STOP ? XS_OK : XS_STALE;    /* the stream went: rescan */
    s = find_slot(a, x->addr, ep);
    switch (op) {
    case PO_ARM:
        if (s) return XS_OK;                    /* still waiting on the Pi, or a reply not reaped yet */
        return int_start(a, x, ep, &rc) ? XS_OK : rc;
    case PO_REAP:
        while (pump(a, 0, NULL) > 0) ;          /* take what has come */
        if (!a->connected) return XS_STALE;
        if (!s || !s->done) return XS_NAK;
        return int_take(s, x);
    case PO_STOP:
        if (s) int_abort(a, s);
        return XS_OK;
    }
    return XS_BADPARAM;
}

static int a3_root_check(void *ctx, int *speed)
{
    struct zzp_a314 *a = (struct zzp_a314 *)ctx;
    *speed = SPEED_FULL;                        /* the bridge's hub says USB 1.1 */
    if (a->connected) return XS_OK;
    if (!a->connecting && a->retry > 0) { a->retry--; return XS_NOBOARD; }
    /* ZZPlug checks the roots every 0.5 s: try every 5 s, but look at an
     * answer still coming every time */
    a->retry = 10;
    return a3_connect(a, 0) ? XS_OK : XS_NOBOARD;
}

static int a3_root_reset(void *ctx, int *speed)
{
    struct zzp_a314 *a = (struct zzp_a314 *)ctx;
    *speed = SPEED_FULL;
    return a->connected ? XS_OK : XS_NOBOARD;   /* nothing to reset: the Pi owns the real ports */
}

static void a3_delay(void *ctx, int ms)
{
    struct zzp_a314 *a = (struct zzp_a314 *)ctx;
    a->l->delay_ms(a->l->ctx, ms);
}

static int a3_can_poll(void *ctx) { return ((struct zzp_a314 *)ctx)->hub_bcd >= A3_BCD_POLL; }

static const char *a3_why(void *ctx)
{
    struct zzp_a314 *a = (struct zzp_a314 *)ctx;
    return a->why[0] ? a->why : NULL;
}

void a3_transport(struct zzp_a314 *a, struct zzp_transport *t)
{
    memset(t, 0, sizeof(*t));
    t->ctx = a;
    t->name = "A314";
    t->label = "A314 USB bridge (the Pi's USB ports)";
    t->root_addr = 1;
    t->remote = 1;
    t->xfer = a3_xfer;
    t->root_check = a3_root_check;
    t->root_reset = a3_root_reset;
    t->delay_ms = a3_delay;
    t->periodic = a3_periodic;
    t->can_poll = a3_can_poll;
    t->why = a3_why;
}
