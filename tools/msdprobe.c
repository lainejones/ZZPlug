/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * msdprobe.c - what a USB storage device on the ZZ9000's port answers, unit by
 * unit: INQUIRY, REQUEST SENSE, READ CAPACITY and TEST UNIT READY for every
 * LUN, each with its result and how long it took. For a stick or card reader
 * ZZPlug cannot start. Run it with ZZPlug stopped: msdprobe [ORDER]
 * (ORDER = letters I S C T, default "ISCT"; "T" alone = TEST UNIT READY first).
 */
#include <stdio.h>
#include <string.h>
#include <exec/types.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "../src/core.h"
#include "../src/mailbox.h"
#include "../src/msd.h"

static struct zzp_mailbox MB;
static struct zzp_transport T;
static struct zzp_bus B;

static ULONG now_ms(void)
{
    struct DateStamp d;
    DateStamp(&d);
    return (ULONG)d.ds_Minute * 60000UL + (ULONG)d.ds_Tick * 20UL;
}

static const char *res(int r)
{
    switch (r) {
    case MSD_OK: return "ok";
    case MSD_FAILED: return "FAILED (check condition)";
    case MSD_NOMEDIA: return "no medium";
    case MSD_PROTOCOL: return "PROTOCOL error";
    }
    return zzp_status_name(r);
}

static void one(struct zzp_msd *m, char what)
{
    uint8_t buf[36];
    uint32_t got = 0;
    ULONG t0 = now_ms();
    int r, i;
    memset(buf, 0, sizeof(buf));
    switch (what) {
    case 'I': { uint8_t cdb[6] = { 0x12, 0, 0, 0, 36, 0 };
        r = zzp_msd_scsi(m, cdb, 6, buf, 36, 1, &got);
        printf("  LUN %d INQUIRY: %s, %lu bytes, %lu ms", m->lun, res(r), (unsigned long)got, (unsigned long)(now_ms() - t0));
        if (r == MSD_OK) { printf(": type %02x rmb %02x \"", buf[0], buf[1]); for (i = 8; i < 32; i++) putchar(buf[i] >= 32 && buf[i] < 127 ? buf[i] : '.'); putchar('"'); }
        break; }
    case 'S': { uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
        r = zzp_msd_scsi(m, cdb, 6, buf, 18, 1, &got);
        printf("  LUN %d REQUEST SENSE: %s, %lu bytes, %lu ms", m->lun, res(r), (unsigned long)got, (unsigned long)(now_ms() - t0));
        if (r == MSD_OK) printf(": key %x asc %02x ascq %02x", buf[2] & 15, buf[12], buf[13]);
        break; }
    case 'C': { uint8_t cdb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        r = zzp_msd_scsi(m, cdb, 10, buf, 8, 1, &got);
        printf("  LUN %d READ CAPACITY: %s, %lu bytes, %lu ms", m->lun, res(r), (unsigned long)got, (unsigned long)(now_ms() - t0));
        if (r == MSD_OK) printf(": last block %02x%02x%02x%02x, size %02x%02x%02x%02x", buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
        break; }
    default: { uint8_t cdb[6] = { 0x00, 0, 0, 0, 0, 0 };
        r = zzp_msd_scsi(m, cdb, 6, NULL, 0, 0, NULL);
        printf("  LUN %d TEST UNIT READY: %s, %lu ms", m->lun, res(r), (unsigned long)(now_ms() - t0));
        break; }
    }
    printf(" [%s]\n", m->phase ? m->phase : "");
    fflush(stdout);
}

int main(int argc, char **argv)
{
    const char *order = argc > 1 ? argv[1] : "ISCT";
    struct zzp_msd m;
    const struct zzp_dev *d = NULL;
    const struct zzp_if *f;
    uint8_t lun = 0;
    uint32_t got = 0;
    int i, n, fi = -1, r, l, only = argc > 2 ? argv[2][0] - '0' : -1;
    const char *o;

    if (!mb_open(&MB)) { printf("msdprobe: %s\n", MB.why); return 10; }
    mb_transport(&MB, &T);
    zzp_bus_init(&B, &T);
    n = zzp_scan(&B);
    for (i = 0; i < B.ndev; i++)
        if (B.dev[i].used && B.dev[i].ok && zzp_msd_find(&B.dev[i]) >= 0) { d = &B.dev[i]; fi = zzp_msd_find(d); break; }
    printf("%d devices; ", n);
    if (!d) { printf("no storage device\n"); mb_close(&MB); return 5; }
    printf("storage device %04x:%04x at address %d\n", d->vid, d->pid, d->addr);
    memset(&m, 0, sizeof(m));
    m.b = &B; m.dev = i; m.blksize = 512;
    f = &d->ifs[fi];
    m.iface = f->number;
    for (i = 0; i < f->nep; i++) {
        if ((f->ep[i].attr & 3) != 2) continue;
        if (f->ep[i].addr & 0x80) { m.ep_in = f->ep[i].addr; m.mps_in = f->ep[i].maxpkt; }
        else { m.ep_out = f->ep[i].addr; m.mps_out = f->ep[i].maxpkt; }
    }
    printf("interface %d, bulk in %02x (%d), bulk out %02x (%d)\n", m.iface, m.ep_in, m.mps_in, m.ep_out, m.mps_out);
    r = zzp_control(&B, d, 0x80 | 0x20 | 0x01, 0xfe, 0, m.iface, &lun, 1, &got);
    printf("GET_MAX_LUN: %s, %d\n", zzp_status_name(r), (r == 0 && got == 1) ? lun : -1);
    if (r != 0 || got != 1) lun = 0;
    for (o = order; *o; o++) {
        if (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) break;
        if (*o == 'D') { Delay(25); printf("  (waited 500 ms)\n"); continue; }
        if (only >= 0) { m.lun = (uint8_t)only; one(&m, *o); continue; }
        for (l = 0; l <= lun; l++) { m.lun = (uint8_t)l; one(&m, *o); }
    }
    printf("resets done: %lu, extra seconds waited: %lu\n", (unsigned long)m.resets, (unsigned long)m.waits);
    mb_close(&MB);
    return 0;
}
