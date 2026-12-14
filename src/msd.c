/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * msd.c - bulk-only transport (USB Mass Storage Class, BBB):
 *   a 31-byte command block wrapper on bulk OUT, the data on bulk IN or OUT,
 *   a 13-byte command status wrapper on bulk IN.
 * A stalled endpoint is cleared and the status read again; a phase error
 * or a garbled status means a reset recovery (class reset, clear both halts).
 */
#include <string.h>
#include "msd.h"
#include "usbdefs.h"

#define CBW_SIG 0x43425355UL
#define CSW_SIG 0x53425355UL
#define REQ_MSD_RESET   0xff
#define REQ_GET_MAX_LUN 0xfe
#define FEATURE_ENDPOINT_HALT 0
#define DATA_TIMEOUT 5000
#define XFER_SLICE 1000       /* what one transfer may wait: the firmware's cap */
#define CBW_TIMEOUT 5000
#define STATUS_TIMEOUT 10000   /* a card reader can take over a second to answer TEST UNIT READY while it starts the card (Linux allows 30 s) */

static void put32le(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint32_t get32be(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

int zzp_msd_find(const struct zzp_dev *d)
{
    int i;
    for (i = 0; i < d->nif; i++) {
        const struct zzp_if *f = &d->ifs[i];
        if (f->cls == CLASS_STORAGE && f->proto == 0x50 && (f->subclass == 6 || f->subclass == 2 || f->subclass == 5))
            return i;
    }
    return -1;
}

static struct zzp_dev *D(struct zzp_msd *m) { return &m->b->dev[m->dev]; }

static int bulk(struct zzp_msd *m, int in, void *buf, uint32_t len, uint32_t *actual, uint16_t timeout)
{
    struct zzp_dev *d = D(m);
    struct zzp_transport *t = zzp_transport_of(m->b, d);
    struct zzp_xfer x;
    uint32_t left = timeout;
    int r;
    memset(&x, 0, sizeof(x));
    x.type = XT_BULK;
    x.addr = d->addr;
    x.ep = (uint8_t)((in ? m->ep_in : m->ep_out) & 0x0f);
    x.dir_in = (uint8_t)(in ? 1 : 0);
    x.speed = d->speed;
    x.maxpkt = in ? m->mps_in : m->mps_out;
    x.tt_hub = d->tt_hub; x.tt_port = d->tt_port; x.tt_multi = d->tt_multi; x.tt_think = d->tt_think;
    x.data = (uint8_t *)buf;
    x.len = len;
    /* The ZZ9000 firmware ends every transfer after a second whatever is asked
     * for (ZZUSB_PROXY_MAX_TIMEOUT_MS). A longer wait is that second again and
     * again while nothing has moved: the device only said "not yet", so no
     * data and no toggle is lost. A card reader starting its card takes this. */
    for (;;) {
        x.timeout_ms = (uint16_t)(left > XFER_SLICE ? XFER_SLICE : left);
        x.actual = 0;
        m->b->xfers++;
        r = t->xfer(t->ctx, &x);
        if (r != XS_TIMEOUT || x.actual || left <= XFER_SLICE) break;
        left -= XFER_SLICE;
        m->waits++;
    }
    if (r != XS_OK) m->b->errors++;
    if (actual) *actual = x.actual;
    return r;
}

/* a halted endpoint: CLEAR_FEATURE(ENDPOINT_HALT), and the transport resets its data toggle */
static void clear_halt(struct zzp_msd *m, int in)
{
    struct zzp_dev *d = D(m);
    struct zzp_transport *t = zzp_transport_of(m->b, d);
    uint8_t ep = in ? m->ep_in : m->ep_out;
    zzp_control(m->b, d, RT_OUT | RT_STANDARD | 0x02, REQ_CLEAR_FEATURE, FEATURE_ENDPOINT_HALT, ep, NULL, 0, NULL);
    if (t->clear_toggle)
        t->clear_toggle(t->ctx, d->addr, (uint8_t)(ep & 0x0f), (uint8_t)(in ? 1 : 0));
}

static void reset_recovery(struct zzp_msd *m)
{
    m->resets++;
    zzp_control(m->b, D(m), RT_OUT | RT_CLASS | RT_INTERFACE, REQ_MSD_RESET, 0, m->iface, NULL, 0, NULL);
    clear_halt(m, 1);
    clear_halt(m, 0);
}

int zzp_msd_scsi(struct zzp_msd *m, const uint8_t *cdb, int cdblen, void *data, uint32_t len, int in, uint32_t *actual)
{
    uint8_t cbw[31], csw[13];
    uint32_t got = 0, tag = ++m->tag, residue;
    int r, tries;

    if (actual) *actual = 0;
    memset(cbw, 0, sizeof(cbw));
    put32le(cbw, CBW_SIG);
    put32le(cbw + 4, tag);
    put32le(cbw + 8, len);
    cbw[12] = (uint8_t)(in ? 0x80 : 0x00);
    cbw[13] = m->lun;
    cbw[14] = (uint8_t)cdblen;
    memcpy(cbw + 15, cdb, (size_t)cdblen);

    m->phase = "sending the command";
    r = bulk(m, 0, cbw, 31, NULL, CBW_TIMEOUT);
    if (r == XS_STALL) { reset_recovery(m); return MSD_PROTOCOL; }
    if (r != XS_OK) return r;

    if (len) {
        m->phase = in ? "reading its data" : "sending its data";
        r = bulk(m, in, data, len, &got, DATA_TIMEOUT);
        if (r == XS_STALL) clear_halt(m, in);   /* the device ends the data early: the status tells why */
        else if (r != XS_OK) { reset_recovery(m); return r; }
    }

    m->phase = "reading its status";
    for (tries = 0; tries < 2; tries++) {
        r = bulk(m, 1, csw, 13, &got, STATUS_TIMEOUT);
        if (r == XS_STALL) { clear_halt(m, 1); continue; }
        break;
    }
    if (r != XS_OK || get32le(csw) != CSW_SIG || get32le(csw + 4) != tag) {
        reset_recovery(m);
        return r != XS_OK ? r : MSD_PROTOCOL;
    }
    residue = get32le(csw + 8);
    if (actual) *actual = residue <= len ? len - residue : 0;
    m->phase = csw[12] == 0 ? "done" : "the device said it failed";
    if (csw[12] == 2) { reset_recovery(m); return MSD_PROTOCOL; }
    return csw[12] == 0 ? MSD_OK : MSD_FAILED;
}

static void request_sense(struct zzp_msd *m)
{
    uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 }, s[18];
    uint32_t got = 0;
    memset(s, 0, sizeof(s));
    if (zzp_msd_scsi(m, cdb, 6, s, 18, 1, &got) == MSD_OK && got >= 14) {
        m->sense_key = (uint8_t)(s[2] & 0x0f);
        m->asc = s[12];
        m->ascq = s[13];
    }
}

/* a command that failed: read why */
static int checked(struct zzp_msd *m, int r)
{
    if (r == MSD_FAILED) request_sense(m);
    return r;
}

static void trimcopy(char *dst, const uint8_t *src, int n)
{
    int i;
    for (i = 0; i < n; i++) dst[i] = (src[i] >= 32 && src[i] < 127) ? (char)src[i] : ' ';
    dst[n] = 0;
    while (n > 0 && dst[n - 1] == ' ') dst[--n] = 0;
}

/* one logical unit: what it is, and whether its medium is there */
static int probe_lun(struct zzp_msd *m, uint8_t lun)
{
    struct zzp_transport *t = zzp_transport_of(m->b, D(m));
    uint8_t buf[36];
    uint32_t got = 0;
    int i, r;

    m->lun = lun;
    m->sense_key = m->asc = m->ascq = 0;
    {   /* INQUIRY */
        uint8_t cdb[6] = { 0x12, 0, 0, 0, 36, 0 };
        m->step = "INQUIRY";
        memset(buf, 0, sizeof(buf));
        r = checked(m, zzp_msd_scsi(m, cdb, 6, buf, 36, 1, &got));
        if (r != MSD_OK) return r;
        if ((buf[0] & 0xe0) == 0x60) return MSD_NOMEDIA;   /* no such unit */
        m->removable = (buf[1] & 0x80) ? 1 : 0;
        trimcopy(m->vendor, buf + 8, 8);
        trimcopy(m->product, buf + 16, 16);
    }
    /* TEST UNIT READY until the medium is there (the first one usually reports a unit attention) */
    for (i = 0; i < 20; i++) {
        uint8_t cdb[6] = { 0x00, 0, 0, 0, 0, 0 };
        m->step = "TEST UNIT READY";
        r = checked(m, zzp_msd_scsi(m, cdb, 6, NULL, 0, 0, NULL));
        if (r == MSD_OK) break;
        if (r == MSD_FAILED && m->sense_key == 2 && m->asc == 0x3a) return MSD_NOMEDIA;   /* medium not present */
        if (r == XS_TIMEOUT) break;             /* no answer in STATUS_TIMEOUT: don't hold ZZPlug for minutes */
        t->delay_ms(t->ctx, 100);
    }
    return r;
}

int zzp_msd_init(struct zzp_msd *m, struct zzp_bus *b, int dev) { return zzp_msd_init_lun(m, b, dev, -1); }

int zzp_msd_init_lun(struct zzp_msd *m, struct zzp_bus *b, int dev, int want)
{
    const struct zzp_dev *d = &b->dev[dev];
    const struct zzp_if *f;
    uint8_t buf[36], lun = 0;
    uint32_t got = 0;
    int i, r = MSD_NOMEDIA, l, nomedia = 0, fi = zzp_msd_find(d);

    memset(m, 0, sizeof(*m));
    m->b = b;
    m->dev = dev;
    m->blksize = 512;
    if (fi < 0) return MSD_PROTOCOL;
    f = &d->ifs[fi];
    m->iface = f->number;
    for (i = 0; i < f->nep; i++) {
        if ((f->ep[i].attr & 3) != 2) continue;
        if (f->ep[i].addr & 0x80) { m->ep_in = f->ep[i].addr; m->mps_in = f->ep[i].maxpkt; }
        else { m->ep_out = f->ep[i].addr; m->mps_out = f->ep[i].maxpkt; }
    }
    if (!m->ep_in || !m->ep_out) return MSD_PROTOCOL;

    /* how many logical units: many sticks stall this, which means one */
    m->step = "GET_MAX_LUN"; m->phase = "";
    m->lun_reply = zzp_control(b, d, RT_IN | RT_CLASS | RT_INTERFACE, REQ_GET_MAX_LUN, 0, m->iface, &lun, 1, &got);
    if (m->lun_reply == XS_OK && got == 1 && lun < 16)
        m->max_lun = lun;

    /* a card reader has one logical unit per slot: take the first with a card in it (or the one asked for) */
    if (want > (int)m->max_lun) return MSD_NOMEDIA;
    for (l = want < 0 ? 0 : want; l <= (want < 0 ? (int)m->max_lun : want); l++) {
        r = probe_lun(m, (uint8_t)l);
        if (l < MSD_LUNS) m->lun_res[l] = r;
        if (r == MSD_OK) break;
        if (r != MSD_NOMEDIA && r != MSD_FAILED) break;    /* the device stopped answering: the other slots won't either */
        if (r == MSD_NOMEDIA) nomedia = 1;
    }
    if (r != MSD_OK) return nomedia ? MSD_NOMEDIA : r;
    {   /* READ CAPACITY(10) */
        m->step = "READ CAPACITY";
        uint8_t cdb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        r = checked(m, zzp_msd_scsi(m, cdb, 10, buf, 8, 1, &got));
        if (r != MSD_OK) return r;
        m->blocks = get32be(buf) + 1;
        m->blksize = get32be(buf + 4);
        if (m->blksize != 512 && m->blksize != 1024 && m->blksize != 2048 && m->blksize != 4096) return MSD_PROTOCOL;
    }
    {   /* MODE SENSE(6) for the write-protect switch; ignored if refused */
        uint8_t cdb[6] = { 0x1a, 0, 0x3f, 0, 4, 0 };
        if (zzp_msd_scsi(m, cdb, 6, buf, 4, 1, &got) == MSD_OK && got >= 4)
            m->write_protected = (buf[2] & 0x80) ? 1 : 0;
    }
    m->step = "ready"; m->phase = "";
    m->ready = 1;
    return MSD_OK;
}

int zzp_msd_check(struct zzp_msd *m)
{
    uint8_t cdb[6] = { 0x00, 0, 0, 0, 0, 0 };
    int r = checked(m, zzp_msd_scsi(m, cdb, 6, NULL, 0, 0, NULL));
    if (r != MSD_FAILED) return r;
    if (m->sense_key == 2 && m->asc == 0x3a) return MSD_NOMEDIA;          /* medium not present */
    if (m->sense_key == 6 && (m->asc == 0x28 || m->asc == 0x29)) return MSD_CHANGED;   /* medium changed, or a reset */
    return r;
}

static int rw(struct zzp_msd *m, uint32_t lba, uint32_t count, void *buf, int write)
{
    uint8_t *p = (uint8_t *)buf;
    uint32_t per = MSD_CHUNK / m->blksize, got = 0;
    int r;
    if (!m->ready) return MSD_NOMEDIA;
    if (lba > m->blocks || count > m->blocks - lba) return MSD_RANGE;
    while (count) {
        uint32_t n = count < per ? count : per;
        uint8_t cdb[10];
        cdb[0] = (uint8_t)(write ? 0x2a : 0x28); cdb[1] = 0;
        cdb[2] = (uint8_t)(lba >> 24); cdb[3] = (uint8_t)(lba >> 16); cdb[4] = (uint8_t)(lba >> 8); cdb[5] = (uint8_t)lba;
        cdb[6] = 0; cdb[7] = (uint8_t)(n >> 8); cdb[8] = (uint8_t)n; cdb[9] = 0;
        r = checked(m, zzp_msd_scsi(m, cdb, 10, p, n * m->blksize, !write, &got));
        if (r != MSD_OK) return r;
        if (got != n * m->blksize) return MSD_PROTOCOL;
        p += n * m->blksize; lba += n; count -= n;
    }
    return MSD_OK;
}

int zzp_msd_read(struct zzp_msd *m, uint32_t lba, uint32_t count, void *buf) { return rw(m, lba, count, buf, 0); }
int zzp_msd_write(struct zzp_msd *m, uint32_t lba, uint32_t count, const void *buf)
{
    if (m->write_protected) return MSD_FAILED;
    return rw(m, lba, count, (void *)buf, 1);
}

int zzp_msd_sync(struct zzp_msd *m)
{
    uint8_t cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    int r = zzp_msd_scsi(m, cdb, 10, NULL, 0, 0, NULL);
    return r == MSD_FAILED ? MSD_OK : r;       /* plenty of sticks have no cache to sync */
}

/* ---- partitions ------------------------------------------------------------ */

static int fat_type(uint8_t t)
{
    return t == 0x01 || t == 0x04 || t == 0x06 || t == 0x0b || t == 0x0c || t == 0x0e;
}

/* a FAT boot sector: a jump, 512..4096 bytes per sector, a power-of-two cluster size */
static int is_fat_boot(const uint8_t *s)
{
    unsigned bps = (unsigned)(s[11] | (s[12] << 8)), spc = s[13];
    if (s[510] != 0x55 || s[511] != 0xaa) return 0;
    if (s[0] != 0xeb && s[0] != 0xe9) return 0;
    if (!memcmp(s + 3, "NTFS    ", 8)) return 0;   /* NTFS's boot sector looks like FAT's */
    if (bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) return 0;
    return spc && !(spc & (spc - 1));
}

/* what a volume's first sector says it is: "FAT", "NTFS", "exFAT" or NULL */
static const char *volume_kind(const uint8_t *s)
{
    if (s[510] != 0x55 || s[511] != 0xaa) return NULL;
    if (!memcmp(s + 3, "NTFS    ", 8)) return "NTFS";
    if (!memcmp(s + 3, "EXFAT   ", 8)) return "exFAT";
    return is_fat_boot(s) ? "FAT" : NULL;
}

/* the MBR type that names a FAT boot sector's kind (for zzp_fat_name) */
static uint8_t fat_kind(const uint8_t *s)
{
    uint32_t total = (uint32_t)(s[19] | (s[20] << 8));
    if (!(s[22] | s[23])) return 0x0c;          /* no 16-bit FAT size: FAT32 */
    if (!total) total = get32le(s + 32);
    return s[13] && total / s[13] < 4085 ? 0x01 : 0x06;   /* FAT12 below 4085 clusters */
}

/* an MBR partition type ZZPlug can't mount, in words */
static const char *mbr_kind(uint8_t t)
{
    switch (t) {
    case 0x07: return "NTFS or exFAT";
    case 0x82: return "Linux swap";
    case 0x83: return "Linux";
    case 0xaf: return "Mac (HFS+)";
    case 0x76: case 0x30: return "Amiga";
    default:   return "a filesystem ZZPlug does not know";
    }
}

static void add_what(char *what, int len, const char *k)
{
    if (!k || strstr(what, k) || (int)(strlen(what) + strlen(k) + 3) >= len) return;
    if (what[0]) strcat(what, ", ");
    strcat(what, k);
}

/* a GPT partition type that is not FAT, NTFS or exFAT (those are told by their boot sector) */
static const char *gpt_kind(const uint8_t *g)
{
    static const uint8_t linux_data[4] = { 0xaf, 0x3d, 0xc6, 0x0f };   /* 0FC63DAF-... */
    static const uint8_t apple_hfs[4]  = { 0x00, 0x53, 0x46, 0x48 };   /* 48465300-... */
    static const uint8_t apple_apfs[4] = { 0xef, 0x57, 0x34, 0x7c };   /* 7C3457EF-... */
    if (!memcmp(g, linux_data, 4)) return "Linux";
    if (!memcmp(g, apple_hfs, 4)) return "Mac (HFS+)";
    if (!memcmp(g, apple_apfs, 4)) return "Mac (APFS)";
    return "a filesystem ZZPlug does not know";
}

/* ---- Amiga disks: the Rigid Disk Block (devices/hardblocks.h) ---------------- */

#define RDB_LOCATION_LIMIT 16   /* the RDB is in one of the first 16 blocks */
#define ID_RDSK 0x5244534bUL
#define ID_PART 0x50415254UL
#define ID_FSHD 0x46534844UL
#define ID_LSEG 0x4c534547UL
#define PBFF_NOMOUNT 2
#define NO_BLOCK 0xffffffffUL

/* a hardblock: its id, a sane SummedLongs, and the longs summing to 0 */
static int rdb_block_ok(const uint8_t *s, uint32_t id, uint32_t blksize)
{
    uint32_t n = get32be(s + 4), i, sum = 0;
    if (get32be(s) != id || n < 5 || n > blksize / 4) return 0;
    for (i = 0; i < n; i++) sum += get32be(s + 4 * i);
    return sum == 0;
}

static int rdb_read(struct zzp_msd *m, uint32_t blk, uint8_t *s, uint32_t id)
{
    return blk < m->blocks && zzp_msd_read(m, blk, 1, s) == MSD_OK && rdb_block_ok(s, id, m->blksize);
}

static int is_dos_family(uint32_t t) { return (t & 0xffffff00UL) == 0x444f5300UL && (t & 0xff) < 8; }

/* the partitions of the RDB, if the disk has one: -1 = no RDB */
static int rdb_parts(struct zzp_msd *m, struct zzp_part *out, char *what, int whatlen)
{
    static uint8_t s[4096];
    uint32_t b, rdb = NO_BLOCK, part, fslist, fs;
    int n = 0, guard, i;

    for (b = 0; b < RDB_LOCATION_LIMIT && b < m->blocks; b++)
        if (zzp_msd_read(m, b, 1, s) == MSD_OK && rdb_block_ok(s, ID_RDSK, m->blksize)) { rdb = b; break; }
    if (rdb == NO_BLOCK) return -1;
    part = get32be(s + 28);
    fslist = get32be(s + 32);
    for (guard = 0; part != NO_BLOCK && guard < 64; guard++) {
        struct zzp_part *p = &out[n];
        uint32_t ts, secbytes, cyl, lo, hi;
        uint64_t start, count;
        int len;
        if (!rdb_read(m, part, s, ID_PART)) { add_what(what, whatlen, "an Amiga partition table ZZPlug could not read"); break; }
        part = get32be(s + 16);
        if (n >= MAXPART) { add_what(what, whatlen, "more Amiga partitions than ZZPlug mounts"); break; }
        if (get32be(s + 20) & PBFF_NOMOUNT) continue;
        memset(p, 0, sizeof(*p));
        len = s[36] > 31 ? 31 : s[36];
        memcpy(p->pname, s + 37, len);
        p->pname[len] = 0;
        ts = get32be(s + 128);
        if (ts < ZZP_DE_HIGHCYL) continue;       /* not even a geometry */
        if (ts > ZZP_ENVLEN - 1) ts = ZZP_ENVLEN - 1;
        for (i = 0; i <= (int)ts; i++) p->env[i] = get32be(s + 128 + 4 * i);
        p->env[0] = ts;
        if (ts < ZZP_DE_DOSTYPE) p->env[ZZP_DE_DOSTYPE] = 0x444f5300UL;   /* "DOS\0", the old default */
        /* Interleave means nothing to a disk on USB, and OS 3.2's FFS finds a
         * partition with de_Interleave 0x10000 (as some RDB tools leave it)
         * "Unreadable" - the same partition reads with 0 */
        p->env[ZZP_DE_INTERLEAVE] = 0;
        secbytes = p->env[ZZP_DE_SIZEBLOCK] * 4;
        cyl = p->env[ZZP_DE_SURFACES] * p->env[ZZP_DE_BLKSPERTRACK];
        lo = p->env[ZZP_DE_LOWCYL]; hi = p->env[ZZP_DE_HIGHCYL];
        if (!secbytes || !cyl || hi < lo) continue;
        start = (uint64_t)lo * cyl * secbytes / m->blksize;
        count = (uint64_t)(hi - lo + 1) * cyl * secbytes / m->blksize;
        if (start >= m->blocks || start + count > m->blocks) { add_what(what, whatlen, "an Amiga partition past the end of the disk"); continue; }
        p->start = (uint32_t)start;
        p->count = (uint32_t)count;
        p->type = ZZP_PART_AMIGA;
        p->fshd = NO_BLOCK;
        n++;
    }
    /* the filesystems stored in the RDB: the newest for each partition's DosType */
    for (guard = 0, fs = fslist; fs != NO_BLOCK && guard < 32; guard++) {
        uint32_t dt, ver;
        if (!rdb_read(m, fs, s, ID_FSHD)) break;
        dt = get32be(s + 32); ver = get32be(s + 36);
        for (i = 0; i < n; i++)
            if (out[i].env[ZZP_DE_DOSTYPE] == dt && ver >= out[i].fs_version) { out[i].fshd = fs; out[i].fs_version = ver; }
        fs = get32be(s + 16);
    }
    if (!n && !what[0]) add_what(what, whatlen, "an Amiga partition table with nothing to mount");
    return n;
}

uint32_t zzp_rdb_loadfs(struct zzp_msd *m, uint32_t fshd, uint8_t *out, uint32_t max, uint32_t fse[12])
{
    static uint8_t s[4096];
    uint32_t len = 0, b, n, i;
    int guard;
    if (m->blksize > sizeof(s) || !rdb_read(m, fshd, s, ID_FSHD)) return 0;
    for (i = 0; i < 12; i++) fse[i] = get32be(s + 32 + 4 * i);
    b = get32be(s + 72);                         /* fhb_SegListBlocks */
    for (guard = 0; b != NO_BLOCK; guard++) {
        if (guard > 4096 || !rdb_read(m, b, s, ID_LSEG)) return 0;
        n = (get32be(s + 4) - 5) * 4;            /* lsb_LoadData: the longs after the header */
        if (len + n > max) return 0;
        memcpy(out + len, s + 20, n);
        len += n;
        b = get32be(s + 16);
    }
    return len;
}

static const char *dostype_str(uint32_t t, char *buf)
{
    int i, k = 0;
    for (i = 0; i < 4; i++) {
        uint8_t c = (uint8_t)(t >> (24 - 8 * i));
        if (c >= 32 && c < 127) buf[k++] = (char)c;
        else { buf[k++] = '\\'; if (c >= 10) buf[k++] = (char)('0' + c / 10 % 10); buf[k++] = (char)('0' + c % 10); }
    }
    buf[k] = 0;
    return buf;
}

const char *zzp_part_kind(const struct zzp_part *p, char *buf)
{
    uint32_t t;
    char d[16];
    const char *fs;
    if (p->type != ZZP_PART_AMIGA) return zzp_fat_name(p->type);
    t = p->env[ZZP_DE_DOSTYPE];
    if (is_dos_family(t)) fs = (t & 1) ? "Amiga FFS" : "Amiga OFS";
    else if ((t & 0xffffff00UL) == 0x50465300UL) fs = "PFS";       /* "PFS\x" */
    else if ((t & 0xffffff00UL) == 0x53465300UL) fs = "SFS";       /* "SFS\x" */
    else fs = "Amiga";
    strcpy(buf, fs);
    strcat(buf, " (");
    strcat(buf, dostype_str(t, d));
    strcat(buf, ")");
    return buf;
}

int zzp_msd_parts(struct zzp_msd *m, struct zzp_part *out, char *what, int whatlen)
{
    static uint8_t s[4096], ent[4096], v[4096];
    const char *k;
    int i, n = 0, gpt = 0;
    uint32_t elba, nent, esz, per, sect = 0xffffffffUL;

    what[0] = 0;
    if (m->blksize > sizeof(s) || m->blksize < 512) { add_what(what, whatlen, "sectors of an unusual size"); return 0; }
    n = rdb_parts(m, out, what, whatlen);
    if (n >= 0) return n;
    n = 0;
    if (zzp_msd_read(m, 0, 1, s) != MSD_OK) { add_what(what, whatlen, "a first block that could not be read"); return 0; }
    if (is_dos_family(get32be(s))) { add_what(what, whatlen, "an Amiga disk without a partition table (RDB)"); return 0; }
    if (s[510] != 0x55 || s[511] != 0xaa) { add_what(what, whatlen, "no partition table (blank, or not a PC format)"); return 0; }
    k = volume_kind(s);
    if (k && strcmp(k, "FAT")) { add_what(what, whatlen, k); return 0; }   /* NTFS or exFAT, no table */
    for (i = 0; i < 4; i++)
        if (s[446 + 16 * i + 4] == 0xee) gpt = 1;
    if (!gpt) {
        n = zzp_parse_parts(s, m->blocks, out);
        if (n) return n;
        for (i = 0; i < 4; i++) {                /* nothing to mount: say what is there */
            const uint8_t *e = s + 446 + 16 * i;
            uint32_t start = get32le(e + 8);
            if (!e[4]) continue;
            if (e[4] == 0x07 && start < m->blocks && zzp_msd_read(m, start, 1, v) == MSD_OK && volume_kind(v))
                add_what(what, whatlen, volume_kind(v));
            else
                add_what(what, whatlen, mbr_kind(e[4]));
        }
        if (!what[0]) add_what(what, whatlen, "an empty partition table");
        return 0;
    }

    /* GPT: the header in block 1, then its partition entries */
    if (zzp_msd_read(m, 1, 1, s) != MSD_OK || memcmp(s, "EFI PART", 8)) {
        add_what(what, whatlen, "a GPT partition table ZZPlug could not read");
        return 0;
    }
    elba = get32le(s + 72);                      /* (the high halves of these 64-bit LBAs: 0 on a stick) */
    nent = get32le(s + 80);
    esz = get32le(s + 84);
    if (get32le(s + 76) || esz < 128 || esz > m->blksize || (esz & (esz - 1)) || nent > 256) {
        add_what(what, whatlen, "a GPT partition table ZZPlug could not read");
        return 0;
    }
    per = m->blksize / esz;
    for (i = 0; i < (int)nent && n < MAXPART; i++) {
        const uint8_t *e;
        uint32_t first, last;
        int z, j;
        if ((uint32_t)i / per != sect) {
            sect = (uint32_t)i / per;
            if (zzp_msd_read(m, elba + sect, 1, ent) != MSD_OK) break;
        }
        e = ent + (i % per) * esz;
        for (j = 0, z = 1; j < 16; j++) if (e[j]) z = 0;
        if (z) continue;                         /* an unused entry */
        first = get32le(e + 32);
        last = get32le(e + 40);
        if (get32le(e + 36) || get32le(e + 44) || last < first || first >= m->blocks) {
            add_what(what, whatlen, "a partition beyond 2 TB");
            continue;
        }
        if (last >= m->blocks) last = m->blocks - 1;
        k = zzp_msd_read(m, first, 1, v) == MSD_OK ? volume_kind(v) : NULL;
        if (k && !strcmp(k, "FAT")) {
            out[n].start = first;
            out[n].count = last - first + 1;
            out[n].type = fat_kind(v);
            n++;
        } else
            add_what(what, whatlen, k ? k : gpt_kind(e));
    }
    if (!n && !what[0]) add_what(what, whatlen, "an empty GPT partition table");
    return n;
}

int zzp_parse_parts(const uint8_t *s, uint32_t disk_blocks, struct zzp_part *out)
{
    int i, n = 0;
    if (s[510] != 0x55 || s[511] != 0xaa) return 0;
    if (is_fat_boot(s)) {                       /* no partition table: the whole disk is one FAT volume */
        out[0].start = 0; out[0].count = disk_blocks; out[0].type = 0;
        return 1;
    }
    for (i = 0; i < 4; i++) {
        const uint8_t *e = s + 446 + 16 * i;
        uint32_t start = get32le(e + 8), count = get32le(e + 12);
        if (!fat_type(e[4]) || !count || start >= disk_blocks) continue;
        if (count > disk_blocks - start) count = disk_blocks - start;
        out[n].start = start; out[n].count = count; out[n].type = e[4];
        n++;
    }
    return n;
}

const char *zzp_fat_name(uint8_t t)
{
    switch (t) {
    case 0: return "FAT (no partition table)";
    case 0x01: return "FAT12";
    case 0x04: case 0x06: case 0x0e: return "FAT16";
    case 0x0b: case 0x0c: return "FAT32";
    default: return "?";
    }
}
