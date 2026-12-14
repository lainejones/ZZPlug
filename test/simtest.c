/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/* simtest.c - ZZPlug's USB logic against the simulated bus. */
#include <stdio.h>
#include <string.h>
#include "sim.h"
#include "../src/core.h"
#include "../src/usbdefs.h"
#include "../src/hid.h"
#include "../src/msd.h"
#include "../src/hidrep.h"

static int fails;
#define CHECK(c, m) do { if (c) printf("  ok   %s\n", m); else { printf("  FAIL %s\n", m); fails++; } } while (0)

static struct sim S;
static struct zzp_transport T;
static struct zzp_bus B;

static int find_kind(const char *product)
{
    int i;
    for (i = 0; i < B.ndev; i++)
        if (B.dev[i].used && !strcmp(B.dev[i].product, product)) return i;
    return -1;
}

/* ---- disks formatted elsewhere, for zzp_msd_parts ---- */
static void le32p(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static uint8_t *blank_disk(struct sim_dev *d, uint32_t blocks)
{
    sim_disk(d, blocks, 0, 0);
    memset(d->disk, 0, (size_t)blocks * 512);
    return d->disk;
}

static void sig(uint8_t *s) { s[510] = 0x55; s[511] = 0xaa; }

static void mbr_entry(uint8_t *d, int i, uint8_t type, uint32_t start, uint32_t count)
{
    uint8_t *e = d + 446 + 16 * i;
    e[4] = type;
    le32p(e + 8, start);
    le32p(e + 12, count);
    sig(d);
}

/* a protective MBR, a GPT header in block 1, entries from block 2 (128 of 128 bytes) */
static void make_gpt(uint8_t *d, uint32_t blocks)
{
    uint8_t *h = d + 512;
    mbr_entry(d, 0, 0xee, 1, blocks - 1);
    memcpy(h, "EFI PART", 8);
    le32p(h + 72, 2);
    le32p(h + 80, 128);
    le32p(h + 84, 128);
}

static void gpt_entry(uint8_t *d, int i, uint32_t first, uint32_t last)
{
    static const uint8_t basic_data[16] = { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 };
    uint8_t *e = d + 2 * 512 + 128 * i;
    memcpy(e, basic_data, 16);
    e[16] = (uint8_t)(i + 1);                    /* (a unique GUID, roughly) */
    le32p(e + 32, first);
    le32p(e + 40, last);
}

static void boot_fat(uint8_t *s, int fat32)
{
    s[0] = 0xeb; s[1] = 0x58; s[2] = 0x90;
    memcpy(s + 3, "MSWIN4.1", 8);
    s[11] = 0x00; s[12] = 0x02; s[13] = fat32 ? 8 : 1;
    if (!fat32) { s[19] = 62; s[22] = 1; }          /* 62 sectors, a 16-bit FAT size: FAT12 */
    sig(s);
}

/* Amiga hardblocks: big-endian, SummedLongs 128 (64 for RDSK/PART/FSHD), checksum at +8 */
static void be32p(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t be32g(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void hb(uint8_t *s, const char *id, uint32_t longs, uint32_t next)
{
    uint32_t i, sum = 0;
    memcpy(s, id, 4); be32p(s + 4, longs); be32p(s + 12, 7); be32p(s + 16, next);
    be32p(s + 8, 0);
    for (i = 0; i < longs; i++) sum += be32g(s + 4 * i);
    be32p(s + 8, (uint32_t)-sum);
}
static void rdb_disk(uint8_t *d, uint32_t partlist, uint32_t fslist)
{
    be32p(d + 28, partlist); be32p(d + 32, fslist);
    be32p(d + 64, 64); be32p(d + 68, 1); be32p(d + 72, 1);   /* (cyls, sectors, heads: not used) */
    hb(d, "RDSK", 64, 0xffffffff);
}
static void rdb_part(uint8_t *s, const char *name, uint32_t flags, uint32_t heads, uint32_t secs,
                     uint32_t lo, uint32_t hi, uint32_t dostype, uint32_t next)
{
    s[36] = (uint8_t)strlen(name); memcpy(s + 37, name, strlen(name));
    be32p(s + 20, flags);
    be32p(s + 128, 16); be32p(s + 132, 128); be32p(s + 140, heads); be32p(s + 144, 1); be32p(s + 148, secs);
    be32p(s + 152, 2); be32p(s + 164, lo); be32p(s + 168, hi); be32p(s + 172, 30); be32p(s + 192, dostype);
    hb(s, "PART", 64, next);
}

static void boot_ntfs(uint8_t *s)
{
    s[0] = 0xeb; s[1] = 0x52; s[2] = 0x90;
    memcpy(s + 3, "NTFS    ", 8);
    s[11] = 0x00; s[12] = 0x02; s[13] = 8;
    sig(s);
}

static void boot_exfat(uint8_t *s)
{
    s[0] = 0xeb; s[1] = 0x76; s[2] = 0x90;
    memcpy(s + 3, "EXFAT   ", 8);
    sig(s);
}

int main(void)
{
    int n, h, m, f;

    printf("[hub with a mouse and a flash drive]\n");
    sim_init(&S, SIM_HUB);
    sim_plug(&S, 4, SIM_MOUSE);
    sim_plug(&S, 1, SIM_FLASH);
    sim_transport(&S, &T);
    zzp_bus_init(&B, &T);
    n = zzp_scan(&B);
    CHECK(n == 3, "three devices found");
    h = 0;
    CHECK(B.dev[h].is_hub && B.dev[h].ok && B.dev[h].addr == 1 && B.dev[h].speed == SPEED_HIGH && B.dev[h].hub_ports == 4,
          "the hub: address 1, high speed, 4 ports");
    CHECK(B.dev[h].vid == 0x1a40 && B.dev[h].pid == 0x0101 && !B.dev[h].hub_multi_tt, "the hub's IDs, single TT");
    m = find_kind("USB Optical Mouse");
    f = find_kind("DataTraveler 3.0");
    CHECK(m >= 0 && f >= 0, "both named by their string descriptors");
    if (m >= 0) {
        CHECK(B.dev[m].speed == SPEED_LOW && B.dev[m].tt_hub == 1 && B.dev[m].tt_port == 4 && B.dev[m].parent == 0 && B.dev[m].port == 4,
              "the mouse: low speed, behind hub port 4, split through the hub");
        CHECK(zzp_find_if(&B.dev[m], CLASS_HID, 1, 2) != NULL && B.dev[m].ifs[0].nep == 1 && B.dev[m].ifs[0].ep[0].addr == 0x81 &&
              (B.dev[m].ifs[0].ep[0].attr & 3) == 3, "the mouse: a boot-protocol HID mouse with an interrupt IN endpoint");
        CHECK(!strcmp(B.dev[m].manufacturer, "Logitech") && B.dev[m].vid == 0x046d && B.dev[m].pid == 0xc05a && B.dev[m].ok,
              "the mouse: Logitech 046D:C05A, configured");
    }
    if (f >= 0) {
        CHECK(B.dev[f].speed == SPEED_HIGH && B.dev[f].tt_hub == 0 && B.dev[f].maxpkt0 == 64, "the flash drive: high speed, no split route");
        CHECK(zzp_find_if(&B.dev[f], CLASS_STORAGE, 6, 0x50) != NULL && B.dev[f].ifs[0].nep == 2 && B.dev[f].ifs[0].ep[0].maxpkt == 512,
              "the flash drive: SCSI bulk-only storage, two 512-byte bulk endpoints");
        CHECK(!strcmp(B.dev[f].serial, "E0D55E6C09F01A11"), "the flash drive's serial number");
    }
    CHECK(S.bad_split == 0 && S.bad_speed == 0 && S.bad_setup == 0 && S.bad_maxpkt == 0,
          "every transfer used the right speed, split route, setup and packet size");
    CHECK(B.errors == 0, "no transfer failed");
    printf("  %u transfers, %d ms of waiting\n", (unsigned)B.xfers, S.waited_ms);

    printf("[the same bus scanned again]\n");
    n = zzp_scan(&B);
    CHECK(n == 3 && B.dev[0].addr == 1 && B.errors == 0, "a rescan resets and finds the same three again");

    printf("[nothing plugged in]\n");
    sim_init(&S, SIM_NONE);
    sim_transport(&S, &T);
    zzp_bus_init(&B, &T);
    n = zzp_scan(&B);
    CHECK(n == 0 && B.root[0].status == XS_OFFLINE && strstr(B.root[0].note, "nothing is plugged"), "no devices, and it says so");

    printf("[a mouse straight into the ZZ9000]\n");
    sim_init(&S, SIM_MOUSE);
    sim_transport(&S, &T);
    zzp_bus_init(&B, &T);
    n = zzp_scan(&B);
    CHECK(n == 0 && strstr(B.root[0].note, "behind a USB 2.0 hub") && S.xfers == 0, "not touched, and the note says to use a hub");

    printf("[a flash drive whose first port reset reads as low speed]\n");
    sim_init(&S, SIM_FLASH);
    S.misread_low = 1;
    sim_transport(&S, &T);
    zzp_bus_init(&B, &T);
    n = zzp_scan(&B);
    CHECK(n == 1 && B.dev[0].ok && B.dev[0].speed == SPEED_HIGH && S.resets == 2 && !B.root[0].note[0],
          "reset once more: found at high speed, no low-speed note");

    printf("[a mouse straight into the ZZ9000, reset as often as allowed]\n");
    sim_init(&S, SIM_MOUSE);
    sim_transport(&S, &T);
    zzp_bus_init(&B, &T);
    n = zzp_scan(&B);
    CHECK(n == 0 && S.resets == 4 && S.xfers == 0, "four resets, then it says so; nothing sent to it");

    printf("[a flash drive straight into the ZZ9000]\n");
    sim_init(&S, SIM_FLASH);
    sim_transport(&S, &T);
    zzp_bus_init(&B, &T);
    n = zzp_scan(&B);
    CHECK(n == 1 && B.dev[0].ok && B.dev[0].parent == -1 && zzp_find_if(&B.dev[0], CLASS_STORAGE, -1, -1), "one storage device on the root port");

    printf("[a device that refuses an address]\n");
    sim_init(&S, SIM_HUB);
    m = sim_plug(&S, 2, SIM_MOUSE);
    S.dev[m].refuse_address = 1;
    sim_transport(&S, &T);
    zzp_bus_init(&B, &T);
    n = zzp_scan(&B);
    CHECK(n == 2 && B.dev[0].ok && !B.dev[1].ok && strstr(B.dev[1].note, "refused an address"), "the hub works, the mouse is listed with the reason");

    printf("[a USB stick: bulk-only storage]\n");
    {
        struct zzp_msd ms;
        static uint8_t buf[40 * 512], back[40 * 512];
        struct zzp_part parts[MAXPART];
        int fi, r, k;
        sim_init(&S, SIM_HUB);
        f = sim_plug(&S, 1, SIM_FLASH);
        sim_disk(&S.dev[f], 4096, 1, 0x0c);
        sim_transport(&S, &T);
        zzp_bus_init(&B, &T);
        n = zzp_scan(&B);
        fi = find_kind("DataTraveler 3.0");
        CHECK(n == 2 && fi >= 0 && zzp_msd_find(&B.dev[fi]) == 0, "the stick is found with a bulk-only SCSI interface");
        r = zzp_msd_init(&ms, &B, fi);
        CHECK(r == MSD_OK && ms.blocks == 4096 && ms.blksize == 512 && ms.removable && !strcmp(ms.vendor, "Kingston"),
              "ready after the unit attention: 4096 blocks of 512, removable, Kingston");
        CHECK(ms.ep_in == 0x81 && ms.ep_out == 0x02 && ms.mps_in == 512 && ms.max_lun == 0, "endpoints, and one LUN when GET_MAX_LUN stalls");
        r = zzp_msd_read(&ms, 0, 1, buf);
        CHECK(r == MSD_OK && buf[510] == 0x55 && buf[511] == 0xaa, "block 0 read: an MBR signature");
        k = zzp_parse_parts(buf, ms.blocks, parts);
        CHECK(k == 1 && parts[0].start == 63 && parts[0].count == 4096 - 63 && parts[0].type == 0x0c && !strcmp(zzp_fat_name(0x0c), "FAT32"),
              "one FAT32 partition from block 63 to the end");
        for (k = 0; k < (int)sizeof(buf); k++) buf[k] = (uint8_t)(k * 7 + 3);
        r = zzp_msd_write(&ms, 1000, 40, buf);
        CHECK(r == MSD_OK, "40 blocks written (two commands: 32 + 8)");
        memset(back, 0, sizeof(back));
        r = zzp_msd_read(&ms, 1000, 40, back);
        CHECK(r == MSD_OK && !memcmp(buf, back, sizeof(buf)), "read back identical");
        r = zzp_msd_read(&ms, 4090, 10, back);
        CHECK(r == MSD_RANGE, "a read past the end is refused before it is sent");
        S.dev[f].stall_data_once = 1;
        r = zzp_msd_read(&ms, 0, 1, back);
        CHECK(r == MSD_FAILED && ms.sense_key == 3, "a stalled data stage: halt cleared, status read, sense says medium error");
        r = zzp_msd_read(&ms, 0, 1, back);
        CHECK(r == MSD_OK && back[510] == 0x55, "and the next read works");
        CHECK(S.bad_setup == 0 && S.bad_split == 0 && S.bad_speed == 0, "every wrapper and transfer was well formed");
        /* a stick formatted without a partition table */
        sim_disk(&S.dev[f], 2048, 0, 0);
        zzp_msd_init(&ms, &B, fi);
        zzp_msd_read(&ms, 0, 1, buf);
        k = zzp_parse_parts(buf, ms.blocks, parts);
        CHECK(k == 1 && parts[0].start == 0 && parts[0].count == 2048 && parts[0].type == 0, "no partition table: the whole stick is one FAT volume");

        /* a card reader slow to answer TEST UNIT READY (11B0:6368 on the A4000) */
        sim_disk(&S.dev[f], 4096, 1, 0x0c);
        S.dev[f].attention = 0;
        S.dev[f].tur_no_status = 1;
        S.dev[f].no_status_count = 0;
        r = zzp_msd_init(&ms, &B, fi);
        CHECK(r == MSD_OK && S.dev[f].no_status_count == 1 && S.dev[f].resets == 0 && ms.waits == 1,
              "a status that takes over a second (the firmware's limit for one transfer): waited for, no reset, ready");
        S.dev[f].tur_no_status = 100;
        S.dev[f].no_status_count = 0;
        r = zzp_msd_init(&ms, &B, fi);
        CHECK(r == XS_TIMEOUT && S.dev[f].no_status_count == 10 && !strcmp(ms.step, "TEST UNIT READY") &&
              !strcmp(ms.phase, "reading its status") && ms.lun_reply == XS_STALL,
              "a device that never answers: given up after ten seconds, and it says where");
        S.dev[f].tur_no_status = 0;

        /* a card reader with four slots: the card is found in whichever one it is in */
        sim_disk(&S.dev[f], 4096, 1, 0x0c);
        S.dev[f].luns = 4;
        S.dev[f].card_lun = 2;
        r = zzp_msd_init(&ms, &B, fi);
        CHECK(r == MSD_OK && ms.max_lun == 3 && ms.lun == 2 && ms.blocks == 4096 &&
              ms.lun_res[0] == MSD_NOMEDIA && ms.lun_res[1] == MSD_NOMEDIA && ms.lun_res[2] == MSD_OK,
              "four slots, the card in the third: that one is used");
        r = zzp_msd_read(&ms, 0, 1, buf);
        CHECK(r == MSD_OK && buf[510] == 0x55 && S.dev[f].cbw[13] == 2, "and its blocks are read from that slot");
        S.dev[f].card_lun = 0;
        S.dev[f].attention = 1;
        S.dev[f].tur_no_status = 1;
        S.dev[f].resets = 0;
        r = zzp_msd_init(&ms, &B, fi);
        CHECK(r == MSD_OK && ms.lun == 0 && ms.waits == 1 && S.dev[f].resets == 0,
              "the card in the first slot, the reader slow to start it (11B0:6368): ready without a reset");
        S.dev[f].card_lun = -1;
        r = zzp_msd_init(&ms, &B, fi);
        CHECK(r == MSD_NOMEDIA && ms.lun_res[3] == MSD_NOMEDIA, "no card in any slot: no medium, every slot asked");

        /* the card check ZZPlug runs every 1.5 s on a reader that stays plugged */
        S.dev[f].card_lun = 2;
        r = zzp_msd_init(&ms, &B, fi);
        CHECK(r == MSD_OK && zzp_msd_check(&ms) == MSD_OK, "card check: the card still in its slot");
        S.dev[f].card_lun = -1;
        CHECK(zzp_msd_check(&ms) == MSD_NOMEDIA, "card check: the card pulled out");
        S.dev[f].card_lun = 2;
        S.dev[f].attention = 1;
        CHECK(zzp_msd_check(&ms) == MSD_CHANGED, "card check: a card put back (unit attention) counts as changed");
        CHECK(zzp_msd_check(&ms) == MSD_OK, "card check: and then it is ready");

        /* one slot at a time (a unit per card) */
        r = zzp_msd_init_lun(&ms, &B, fi, 1);
        CHECK(r == MSD_NOMEDIA && ms.max_lun == 3, "slot 2 of 4 asked for alone: no card, and the reader's 4 slots are known");
        r = zzp_msd_init_lun(&ms, &B, fi, 2);
        CHECK(r == MSD_OK && ms.lun == 2 && ms.blocks == 4096, "slot 3 asked for alone: its card");
        r = zzp_msd_init_lun(&ms, &B, fi, 5);
        CHECK(r == MSD_NOMEDIA, "a slot the reader does not have: no medium");
        S.dev[f].luns = 0;
        S.dev[f].card_lun = 0;

        /* what zzp_msd_parts finds on sticks formatted elsewhere */
        {
            char what[64];
            uint8_t *d;
            sim_disk(&S.dev[f], 4096, 1, 0x0c);          /* the MBR stick again, through zzp_msd_parts */
            zzp_msd_init(&ms, &B, fi);
            k = zzp_msd_parts(&ms, parts, what, sizeof(what));
            CHECK(k == 1 && parts[0].start == 63 && parts[0].type == 0x0c, "zzp_msd_parts: the MBR stick, as before");

            d = blank_disk(&S.dev[f], 4096);              /* GPT: NTFS, then FAT32 (as Windows leaves a stick) */
            make_gpt(d, 4096);
            gpt_entry(d, 0, 34, 2047);   boot_ntfs(d + 34 * 512);
            gpt_entry(d, 1, 2048, 4062); boot_fat(d + 2048 * 512, 1);
            zzp_msd_init(&ms, &B, fi);
            k = zzp_msd_parts(&ms, parts, what, sizeof(what));
            CHECK(k == 1 && parts[0].start == 2048 && parts[0].count == 4062 - 2048 + 1 && parts[0].type == 0x0c && strstr(what, "NTFS"),
                  "GPT: the FAT32 volume from block 2048 is found, the NTFS one is named");

            d = blank_disk(&S.dev[f], 4096);              /* GPT, NTFS only */
            make_gpt(d, 4096);
            gpt_entry(d, 0, 2048, 4062); boot_ntfs(d + 2048 * 512);
            zzp_msd_init(&ms, &B, fi);
            k = zzp_msd_parts(&ms, parts, what, sizeof(what));
            CHECK(k == 0 && !strcmp(what, "NTFS"), "GPT with NTFS only: nothing to mount, and it says NTFS");

            d = blank_disk(&S.dev[f], 4096);              /* GPT: NTFS and a tiny FAT12 (Rufus) */
            make_gpt(d, 4096);
            gpt_entry(d, 0, 2048, 4000); boot_ntfs(d + 2048 * 512);
            gpt_entry(d, 1, 4001, 4062); boot_fat(d + 4001 * 512, 0);
            zzp_msd_init(&ms, &B, fi);
            k = zzp_msd_parts(&ms, parts, what, sizeof(what));
            CHECK(k == 1 && parts[0].start == 4001 && parts[0].type == 0x01, "GPT: a small FAT volume is FAT12, and found");

            /* Amiga disks: an RDB in block 1 (like the CF card), two partitions, one marked no-mount,
             * FFS 47.4 stored as an FSHD with two LSEG blocks */
            {
                char kb[40];
                uint8_t code[1024];
                uint32_t fse[12], len;
                d = blank_disk(&S.dev[f], 4096);
                rdb_disk(d + 512, 2, 5);
                rdb_part(d + 2 * 512, "CF0", 0, 4, 8, 2, 63, 0x444f5303, 3);     /* 32 blocks a cylinder: 64..2047 */
                be32p(d + 2 * 512 + 128 + 8 * 4, 0x10000); hb(d + 2 * 512, "PART", 64, 3);   /* Interleave 0x10000, as on Laine's second CF card */
                rdb_part(d + 3 * 512, "HIDE", 2, 4, 8, 64, 100, 0x444f5301, 4);  /* PBFF_NOMOUNT */
                rdb_part(d + 4 * 512, "Work", 0, 4, 8, 64, 127, 0x50465303, 0xffffffff);   /* PFS\3, no filesystem stored */
                be32p(d + 5 * 512 + 32, 0x444f5303); be32p(d + 5 * 512 + 36, 0x002f0004);
                be32p(d + 5 * 512 + 40, 0x180); be32p(d + 5 * 512 + 72, 6); be32p(d + 5 * 512 + 76, 0xffffffff);
                hb(d + 5 * 512, "FSHD", 64, 0xffffffff);
                memset(d + 6 * 512 + 20, 0xa1, 492); hb(d + 6 * 512, "LSEG", 128, 7);
                memset(d + 7 * 512 + 20, 0xb2, 492); hb(d + 7 * 512, "LSEG", 128, 0xffffffff);
                zzp_msd_init(&ms, &B, fi);
                k = zzp_msd_parts(&ms, parts, what, sizeof(what));
                CHECK(k == 2 && parts[0].type == ZZP_PART_AMIGA && !strcmp(parts[0].pname, "CF0") && parts[0].start == 64
                      && parts[0].count == 62 * 32 && parts[0].env[ZZP_DE_DOSTYPE] == 0x444f5303 && parts[0].env[0] == 16 && parts[0].env[ZZP_DE_INTERLEAVE] == 0
                      && !strcmp(parts[1].pname, "Work") && parts[1].start == 64 * 32 && parts[1].count == 64 * 32,
                      "RDB: CF0 and Work are found with their geometry, HIDE (no-mount) is left out");
                CHECK(parts[0].fshd == 5 && parts[0].fs_version == 0x002f0004 && parts[1].fshd == 0xffffffff,
                      "RDB: CF0's DOS\\3 has FFS 47.4 stored with it, Work's PFS\\3 has none");
                CHECK(!strcmp(zzp_part_kind(&parts[0], kb), "Amiga FFS (DOS\\3)") && !strcmp(zzp_part_kind(&parts[1], kb), "PFS (PFS\\3)"),
                      "RDB: the partitions are named by their DosType");
                len = zzp_rdb_loadfs(&ms, parts[0].fshd, code, sizeof(code), fse);
                CHECK(len == 984 && code[0] == 0xa1 && code[491] == 0xa1 && code[492] == 0xb2 && code[983] == 0xb2
                      && fse[0] == 0x444f5303 && fse[1] == 0x002f0004 && fse[2] == 0x180 && fse[10] == 6 && fse[11] == 0xffffffff,
                      "RDB: the filesystem's code comes from its LSEG blocks in order, with its FSHD fields");
                CHECK(zzp_rdb_loadfs(&ms, parts[0].fshd, code, 900, fse) == 0, "RDB: a filesystem larger than the buffer is refused");
                d[7 * 512 + 100] ^= 1;
                CHECK(zzp_rdb_loadfs(&ms, parts[0].fshd, code, sizeof(code), fse) == 0, "RDB: an LSEG with a bad checksum is refused");

                d = blank_disk(&S.dev[f], 4096);          /* an RDB whose partition runs past the end */
                rdb_disk(d, 1, 0xffffffff);
                rdb_part(d + 512, "BIG", 0, 4, 8, 2, 200, 0x444f5303, 0xffffffff);
                zzp_msd_init(&ms, &B, fi);
                k = zzp_msd_parts(&ms, parts, what, sizeof(what));
                CHECK(k == 0 && strstr(what, "past the end"), "RDB: a partition past the end of the disk is not mounted, and said");

                d = blank_disk(&S.dev[f], 4096);          /* a bad RDB checksum: not an RDB */
                rdb_disk(d, 1, 0xffffffff);
                d[40] ^= 1;
                zzp_msd_init(&ms, &B, fi);
                k = zzp_msd_parts(&ms, parts, what, sizeof(what));
                CHECK(k == 0 && !strstr(what, "Amiga"), "RDB: a block with a bad checksum is not taken for an RDB");

                d = blank_disk(&S.dev[f], 4096);          /* an Amiga floppy-style disk, no RDB */
                memcpy(d, "DOS\1", 4);
                zzp_msd_init(&ms, &B, fi);
                k = zzp_msd_parts(&ms, parts, what, sizeof(what));
                CHECK(k == 0 && strstr(what, "Amiga disk without"), "an Amiga disk with no RDB is named");
            }

            d = blank_disk(&S.dev[f], 4096);              /* MBR type 7 holding exFAT */
            mbr_entry(d, 0, 0x07, 2048, 2048); boot_exfat(d + 2048 * 512);
            zzp_msd_init(&ms, &B, fi);
            k = zzp_msd_parts(&ms, parts, what, sizeof(what));
            CHECK(k == 0 && !strcmp(what, "exFAT"), "MBR with exFAT: nothing to mount, and it says exFAT");

            d = blank_disk(&S.dev[f], 4096);              /* NTFS with no partition table */
            boot_ntfs(d);
            zzp_msd_init(&ms, &B, fi);
            k = zzp_msd_parts(&ms, parts, what, sizeof(what));
            CHECK(k == 0 && !strcmp(what, "NTFS"), "NTFS without a partition table is not taken for FAT");

            d = blank_disk(&S.dev[f], 4096);              /* nothing at all */
            zzp_msd_init(&ms, &B, fi);
            k = zzp_msd_parts(&ms, parts, what, sizeof(what));
            CHECK(k == 0 && strstr(what, "no partition table"), "a blank stick says so");
        }
    }

    printf("[mouse reports]\n");
    {
        struct zzp_hid_shared sh = { 0, 0 };
        struct zzp_mouse mo;
        struct zzp_event ev[ZZP_MAXEVENTS];
        uint8_t r1[3] = { 0, 5, (uint8_t)-3 }, r2[3] = { 1, 2, 0 }, r3[3] = { 1, 0, 0 }, r4[3] = { 0, 0, 0 };
        uint8_t r5[4] = { 0, 0, 0, (uint8_t)-1 };
        zzp_mouse_init(&mo, &sh);
        n = zzp_mouse_report(&mo, r1, 3, ev);
        CHECK(n == 1 && ev[0].cls == ZE_RAWMOUSE && ev[0].code == ZC_NOBUTTON && ev[0].dx == 5 && ev[0].dy == -3 &&
              (ev[0].qual & ZQ_RELMOUSE), "movement: one relative event, signed deltas");
        n = zzp_mouse_report(&mo, r2, 3, ev);
        CHECK(n == 1 && ev[0].code == ZC_LBUTTON && ev[0].dx == 2 && (ev[0].qual & ZQ_LBUTTON),
              "left button down carries the movement and the button qualifier");
        n = zzp_mouse_report(&mo, r3, 3, ev);
        CHECK(n == 0, "still held, no movement: nothing");
        n = zzp_mouse_report(&mo, r4, 3, ev);
        CHECK(n == 1 && ev[0].code == (ZC_LBUTTON | ZC_UP) && !(ev[0].qual & ZQ_LBUTTON), "left button up");
        n = zzp_mouse_report(&mo, r5, 4, ev);
        CHECK(n == 2 && ev[0].cls == ZE_RAWKEY && ev[0].code == ZC_WHEEL_DOWN && ev[1].code == (ZC_WHEEL_DOWN | ZC_UP),
              "a wheel click down is a NewMouse wheel-down key press and release");
    }

    printf("[mouse in report protocol: wheel and side buttons]\n");
    {
        /* a usual 5-button wheel mouse: buttons 1-5, 3 bits padding, X, Y, wheel (8 bits, signed) */
        static const uint8_t md[] = {
            0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,
            0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02,
            0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
            0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06,
            0xC0, 0xC0 };
        struct zzp_hid_shared sh = { 0, 0 };
        struct zzp_mouse mo;
        struct zzp_event ev[ZZP_MAXEVENTS];
        uint8_t m1[4] = { 0x08, 5, (uint8_t)-3, 1 }, m2[4] = { 0x00, 0, 0, 0 }, m3[4] = { 0x10, 0, 0, (uint8_t)-2 };
        zzp_mouse_init(&mo, &sh);
        CHECK(zzp_mousemap_parse(&mo.map, md, sizeof(md)) && mo.map.wheel.present && mo.map.nbuttons == 5,
              "the descriptor reads as a mouse with 5 buttons and a wheel");
        CHECK(!zzp_padmap_parse(&mo.map, md, sizeof(md)), "a mouse is not taken for a game pad");
        zzp_mousemap_parse(&mo.map, md, sizeof(md));
        mo.full = 1;
        n = zzp_mouse_report(&mo, m1, 4, ev);
        CHECK(n == 4 && ev[0].cls == ZE_RAWKEY && ev[0].code == ZC_BUTTON4 && ev[1].cls == ZE_RAWMOUSE &&
              ev[1].dx == 5 && ev[1].dy == -3 && ev[2].code == ZC_WHEEL_UP && ev[3].code == (ZC_WHEEL_UP | ZC_UP),
              "button 4 down, the movement, one wheel click up");
        n = zzp_mouse_report(&mo, m2, 4, ev);
        CHECK(n == 1 && ev[0].code == (ZC_BUTTON4 | ZC_UP), "button 4 up");
        n = zzp_mouse_report(&mo, m3, 4, ev);
        CHECK(n == 5 && ev[0].code == ZC_BUTTON5 && ev[1].code == ZC_WHEEL_DOWN && ev[3].code == ZC_WHEEL_DOWN,
              "button 5 down and two wheel clicks down");
        n = zzp_mouse_release(&mo, ev);
        CHECK(n == 1 && ev[0].code == (ZC_BUTTON5 | ZC_UP) && mo.full, "unplugged: button 5 goes up, the mouse stays full");
        {   /* like a Logitech 046D:C05A: the mouse report has no ID, a later collection has Report ID 0x10 */
            static const uint8_t ld[] = {
                0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,
                0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x08, 0x75, 0x01, 0x81, 0x02,
                0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06,
                0xC0, 0xC0,
                0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x10, 0x75, 0x08, 0x95, 0x06, 0x15, 0x00, 0x26, 0xFF, 0x00,
                0x09, 0x01, 0x81, 0x00, 0xC0 };
            uint8_t up[4] = { 0x00, 0x00, 0xC7, 0x00 };     /* straight up: Y -57, no buttons */
            zzp_mouse_init(&mo, &sh);
            CHECK(zzp_mousemap_parse(&mo.map, ld, sizeof(ld)) && mo.map.uses_ids && mo.map.x.report_id == 0,
                  "a mouse report without an ID, in a descriptor that has one elsewhere");
            mo.full = 1;
            n = zzp_mouse_report(&mo, up, 4, ev);
            CHECK(n == 1 && ev[0].cls == ZE_RAWMOUSE && ev[0].code == ZC_NOBUTTON && ev[0].dx == 0 && ev[0].dy == -57,
                  "it is read without an ID byte: straight up, no button");
        }
        {   /* like 1EA7:0066: the descriptor has Report ID 1, the receiver sends boot reports anyway */
            uint8_t br[4] = { 0x00, 0xFE, 0x00, 0x00 }, side[4] = { 0x08, 0, 0, 0 };
            int k;
            zzp_mouse_init(&mo, &sh);
            zzp_mousemap_parse(&mo.map, md, sizeof(md));
            mo.map.uses_ids = 1; mo.map.x.report_id = 1;     /* as if the descriptor said Report ID 1 */
            mo.full = 1;
            for (k = 0; k < 2; k++) CHECK(zzp_mouse_report(&mo, br, 4, ev) == 0, "a boot-looking report: not yet");
            n = zzp_mouse_report(&mo, br, 4, ev);
            CHECK(!mo.full && n == 1 && ev[0].dx == -2, "the third: read as a boot mouse from then on");
            n = zzp_mouse_report(&mo, side, 4, ev);
            CHECK(n == 1 && ev[0].code == ZC_BUTTON4, "a boot report's bit 3 is the fourth button");
        }
    }

    printf("[keyboard reports]\n");
    {
        struct zzp_hid_shared sh = { 0, 0 };
        struct zzp_kbd kb;
        struct zzp_mouse mo;
        struct zzp_event ev[ZZP_MAXEVENTS];
        uint8_t a[8] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };          /* a */
        uint8_t sa[8] = { 0x02, 0, 0x04, 0, 0, 0, 0, 0 };      /* left shift + a */
        uint8_t none[8] = { 0 };
        uint8_t caps[8] = { 0, 0, 0x39, 0, 0, 0, 0, 0 };
        uint8_t kp1[8] = { 0, 0, 0x59, 0, 0, 0, 0, 0 };
        uint8_t roll[8] = { 0, 0, 1, 1, 1, 1, 1, 1 };
        uint8_t click[3] = { 1, 0, 0 };
        zzp_kbd_init(&kb, &sh);
        zzp_mouse_init(&mo, &sh);
        n = zzp_kbd_report(&kb, a, 8, ev);
        CHECK(n == 1 && ev[0].cls == ZE_RAWKEY && ev[0].code == 0x20 && ev[0].qual == 0, "a down = raw key 0x20");
        n = zzp_kbd_report(&kb, sa, 8, ev);
        CHECK(n == 1 && ev[0].code == 0x60 && (ev[0].qual & ZQ_LSHIFT), "shift pressed while a is held: shift down, a not repeated");
        n = zzp_kbd_report(&kb, none, 8, ev);
        CHECK(n == 2 && ev[0].code == (0x60 | ZC_UP) && ev[1].code == (0x20 | ZC_UP) && !(ev[1].qual & ZQ_LSHIFT),
              "both released: shift up, then a up unshifted");
        n = zzp_kbd_report(&kb, sa, 8, ev);
        CHECK(n == 2 && ev[0].code == 0x60 && ev[1].code == 0x20 && (ev[1].qual & ZQ_LSHIFT),
              "shift and a in one report: shift first, a carries the shift qualifier");
        n = zzp_kbd_report(&kb, none, 8, ev);
        n = zzp_kbd_report(&kb, caps, 8, ev);
        CHECK(n == 1 && ev[0].code == 0x62 && (ev[0].qual & ZQ_CAPSLOCK) && zzp_kbd_leds(&kb) == 3, "caps lock press: lock on, LED on (num lock LED always on)");
        n = zzp_kbd_report(&kb, none, 8, ev);
        CHECK(n == 0, "caps lock release: nothing (it is a lock)");
        n = zzp_kbd_report(&kb, caps, 8, ev);
        CHECK(n == 0 && zzp_kbd_leds(&kb) == 3, "a second caps press within 250 ms is a bounce: still on");
        zzp_kbd_report(&kb, none, 8, ev);
        zzp_kbd_tick(&kb, 300, ev);
        n = zzp_kbd_report(&kb, caps, 8, ev);
        CHECK(n == 1 && ev[0].code == (0x62 | ZC_UP) && !(ev[0].qual & ZQ_CAPSLOCK) && zzp_kbd_leds(&kb) == 1, "pressed again later: lock off");
        zzp_kbd_report(&kb, none, 8, ev);
        {
            uint8_t menu[8] = { 0, 0, 0x65, 0, 0, 0, 0, 0 }, menua[8] = { 0, 0, 0x65, 0x04, 0, 0, 0, 0 };
            n = zzp_kbd_report(&kb, menu, 8, ev);
            CHECK(n == 1 && ev[0].code == 0x67 && (ev[0].qual & ZQ_RAMIGA), "the menu key is right Amiga");
            n = zzp_kbd_report(&kb, menua, 8, ev);
            CHECK(n == 1 && ev[0].code == 0x20 && (ev[0].qual & ZQ_RAMIGA), "menu + a: a carries right Amiga (menu shortcut)");
            n = zzp_kbd_report(&kb, none, 8, ev);
            CHECK(n == 2 && !(ev[1].qual & ZQ_RAMIGA) && zzp_kbd_tick(&kb, 1000, ev) == 0, "released: qualifier gone, no repeat");
        }
        n = zzp_kbd_report(&kb, kp1, 8, ev);
        CHECK(n == 1 && ev[0].code == 0x1d && (ev[0].qual & ZQ_NUMPAD), "keypad 1 = 0x1d with the numeric pad qualifier");
        n = zzp_kbd_report(&kb, roll, 8, ev);
        CHECK(n == 0, "a phantom (rollover) report changes nothing");
        n = zzp_kbd_tick(&kb, 400, ev);
        CHECK(n == 0, "no repeat before 500 ms");
        n = zzp_kbd_tick(&kb, 180, ev);
        CHECK(n == 3 && ev[0].code == 0x1d && (ev[0].qual & ZQ_REPEAT), "580 ms held: the first repeat and two more at 40 ms");
        n = zzp_kbd_release(&kb, ev);
        CHECK(n == 1 && ev[0].code == (0x1d | ZC_UP) && zzp_kbd_tick(&kb, 1000, ev) == 0, "release on unplug, repeat stops");
        zzp_kbd_report(&kb, sa, 8, ev);
        n = zzp_mouse_report(&mo, click, 3, ev);
        CHECK(n == 1 && (ev[0].qual & ZQ_LSHIFT) && (ev[0].qual & ZQ_LBUTTON), "shift-click: the click carries the keyboard's shift");
        CHECK(zzp_hid_to_rawkey(0x1d) == 0x31 && zzp_hid_to_rawkey(0x29) == 0x45 && zzp_hid_to_rawkey(0x52) == 0x4c &&
              zzp_hid_to_rawkey(0x64) == 0x30, "z, Esc, cursor up and the international key map to their Amiga codes");
    }

    printf("[game pad report descriptors]\n");
    {
        /* a common cheap pad: 5 axis bytes (X and Y last two), a hat, 12 buttons, padding */
        static const uint8_t d1[] = {
            0x05,0x01, 0x09,0x05, 0xa1,0x01, 0xa1,0x02,
            0x75,0x08, 0x95,0x05, 0x15,0x00, 0x26,0xff,0x00, 0x09,0x32, 0x09,0x35, 0x09,0x33, 0x09,0x30, 0x09,0x31, 0x81,0x02,
            0x75,0x04, 0x95,0x01, 0x25,0x07, 0x46,0x3b,0x01, 0x65,0x14, 0x09,0x39, 0x81,0x42,
            0x65,0x00, 0x75,0x01, 0x95,0x0c, 0x25,0x01, 0x45,0x01, 0x05,0x09, 0x19,0x01, 0x29,0x0c, 0x81,0x02,
            0x06,0x00,0xff, 0x75,0x01, 0x95,0x08, 0x25,0x01, 0x45,0x01, 0x09,0x01, 0x81,0x02,
            0xc0, 0xc0 };
        /* a pad with a report ID and signed axes */
        static const uint8_t d2[] = {
            0x05,0x01, 0x09,0x04, 0xa1,0x01, 0x85,0x03,
            0x05,0x09, 0x19,0x01, 0x29,0x08, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x08, 0x81,0x02,
            0x05,0x01, 0x09,0x30, 0x09,0x31, 0x15,0x81, 0x25,0x7f, 0x75,0x08, 0x95,0x02, 0x81,0x02, 0xc0 };
        struct zzp_padmap pm;
        uint16_t bt;
        uint8_t centre[8] = { 0x80, 0x80, 0x80, 0x80, 0x80, 0x0f, 0x00, 0x00 };
        uint8_t leftup_a[8] = { 0x80, 0x80, 0x80, 0x00, 0x00, 0x1f, 0x00, 0x00 };   /* X 0, Y 0, hat centre, button 1 */
        uint8_t hat_right[8] = { 0x80, 0x80, 0x80, 0x80, 0x80, 0x02, 0x00, 0x00 };  /* hat 2 = east */
        uint8_t start[8] = { 0x80, 0x80, 0x80, 0x80, 0x80, 0x0f, 0x20, 0x00 };      /* button 10: bit 44 + 9 = byte 6 bit 5 */
        uint8_t r2[4] = { 3, 0x02, 0x7f, 0x81 };                                     /* id 3, button 2, X +127, Y -127 */
        uint8_t other[4] = { 1, 0xff, 0x00, 0x00 };
        uint32_t s;

        CHECK(zzp_padmap_parse(&pm, d1, sizeof(d1)) && pm.x.bit == 24 && pm.y.bit == 32 && pm.hat.bit == 40 &&
              pm.hat.size == 4 && pm.nbuttons == 12 && pm.button[0].bit == 44 && !pm.uses_ids,
              "a pad descriptor: X at byte 3, Y at byte 4, a 4-bit hat, 12 buttons after it");
        s = zzp_pad_state(&pm, centre, 8, &bt);
        CHECK(s == 0 && bt == 0, "centred, no buttons: nothing");
        s = zzp_pad_state(&pm, leftup_a, 8, &bt);
        CHECK(s == (PAD_LEFT | PAD_UP | PAD_RED) && bt == 1, "X and Y at 0 with button 1: left, up, red (fire)");
        s = zzp_pad_state(&pm, hat_right, 8, &bt);
        CHECK(s == PAD_RIGHT, "the hat pointing east: right");
        s = zzp_pad_state(&pm, start, 8, &bt);
        CHECK(s == PAD_PLAY && bt == 0x200, "button 10 (start): play");
        CHECK(zzp_padmap_parse(&pm, d2, sizeof(d2)) && pm.uses_ids && pm.x.report_id == 3 && pm.x.lmin == -127 && pm.x.bit == 8,
              "a joystick with report ID 3 and signed axes");
        s = zzp_pad_state(&pm, r2, 4, &bt);
        CHECK(s == (PAD_RIGHT | PAD_UP | PAD_BLUE), "X +127, Y -127, button 2: right, up, blue");
        CHECK(zzp_pad_state(&pm, other, 4, &bt) == 0xffffffffUL, "another report ID is not the pad's");
        {
            uint8_t order[16];
            int n2;
            zzp_padmap_parse(&pm, d1, sizeof(d1));
            n2 = zzp_padmap_order_for(0x081f, 0xe401, order);
            CHECK(n2 == 4 && zzp_padmap_reorder(&pm, order, n2) == 4, "the 081F:E401 pad has a known layout");
            s = zzp_pad_state(&pm, leftup_a, 8, &bt);       /* HID button 1 = the top face button */
            CHECK((s & (PAD_BLUE | PAD_GREEN | PAD_RED)) == PAD_BLUE, "after reordering, its top (blue-cap) button is blue and not fire");
            zzp_padmap_parse(&pm, d1, sizeof(d1));
            n2 = zzp_padmap_order_for(0x0810, 0xe501, order);
            CHECK(n2 == 4 && zzp_padmap_reorder(&pm, order, n2) == 4, "the 0810:E501 NES pad has a known layout");
            s = zzp_pad_state(&pm, leftup_a, 8, &bt);       /* HID button 1 = B, on the left */
            CHECK((s & (PAD_BLUE | PAD_RED)) == PAD_BLUE, "after reordering, its left B button is blue and right A is fire");
            CHECK(zzp_padmap_order_for(0x0079, 0x0006, order) == 0, "the shared 0079:0006 chip keeps the pad's own order");
            {   /* the game pad window's layouts: "-" (PAD_NONE) empties a place; a layout reads back */
                struct zzp_padmap raw;
                uint8_t pos[PAD_MAXBUTTONS], o2[3] = { 2, PAD_NONE, 1 };
                zzp_padmap_parse(&pm, d1, sizeof(d1));
                raw = pm;
                CHECK(zzp_padmap_reorder(&pm, o2, 3) == 3, "a layout with an empty place applies");
                zzp_padmap_layout(&pm, &raw, pos);
                CHECK(pos[0] == 2 && pos[1] == 0 && pos[2] == 1 && pos[3] == 4, "it reads back as 2, none, 1, then as the pad numbers them");
                s = zzp_pad_state(&pm, leftup_a, 8, &bt);   /* HID button 1 held: now green, not red or blue */
                CHECK((s & (PAD_RED | PAD_BLUE | PAD_GREEN)) == PAD_GREEN, "button 1 moved to green; blue has no button");
            }
        }
    }

    printf("%s: %d failures\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
