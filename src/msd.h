/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * msd.h - USB mass storage, bulk-only transport with SCSI commands: what a
 * USB stick needs to be read and written block by block. Portable C over
 * the core's transport; the host tests run it against a simulated stick.
 */
#ifndef ZZP_MSD_H
#define ZZP_MSD_H
#include <stdint.h>
#include "core.h"

#define MSD_CHUNK 16384         /* one command moves at most this much (the mailbox's staging area) */

#define MSD_LUNS 8              /* units (card slots) remembered for the status */

struct zzp_msd {
    struct zzp_bus *b;
    int dev;                    /* index in the bus */
    uint8_t iface, ep_in, ep_out, lun, max_lun;
    uint16_t mps_in, mps_out;
    uint32_t tag;
    uint32_t blocks;            /* number of blocks */
    uint32_t blksize;
    uint8_t removable, write_protected, ready;
    uint8_t sense_key, asc, ascq;   /* from the last failed command */
    char vendor[9], product[17];
    uint32_t resets;            /* reset recoveries done */
    uint32_t waits;             /* transfers waited on past the firmware's one second */
    const char *step;           /* the setup step or command being done, and its phase: */
    const char *phase;          /* where the last failure was (shown in ZZPlug's status) */
    int lun_reply;              /* GET_MAX_LUN: the transfer status (XS_*) */
    int lun_res[MSD_LUNS];      /* what each unit said when it was tried (MSD_* or XS_*); unit .lun is the one in use */
};

/* errors (besides the transport's XS_*) */
#define MSD_OK        0
#define MSD_FAILED    0x200     /* the device reported the command failed; see sense */
#define MSD_NOMEDIA   0x201
#define MSD_PROTOCOL  0x202     /* a bad status wrapper or phase error */
#define MSD_RANGE     0x203
#define MSD_CHANGED   0x204     /* zzp_msd_check: a unit attention, the medium may be another one */

int  zzp_msd_find(const struct zzp_dev *d);                      /* bulk-only SCSI interface index, -1 none */
int  zzp_msd_init(struct zzp_msd *m, struct zzp_bus *b, int dev);    /* MSD_OK when ready with a capacity */
/* the same for one logical unit (a card reader's slot; -1 = the first with a medium);
 * max_lun is set even when that unit has none */
int  zzp_msd_init_lun(struct zzp_msd *m, struct zzp_bus *b, int dev, int lun);
int  zzp_msd_read(struct zzp_msd *m, uint32_t lba, uint32_t count, void *buf);
int  zzp_msd_write(struct zzp_msd *m, uint32_t lba, uint32_t count, const void *buf);
int  zzp_msd_sync(struct zzp_msd *m);                            /* SYNCHRONIZE CACHE, tolerated if unsupported */
/* one TEST UNIT READY on the unit in use, for a card pulled or swapped:
 * MSD_OK, MSD_NOMEDIA, MSD_CHANGED, or a transfer error (then nothing is known) */
int  zzp_msd_check(struct zzp_msd *m);
int  zzp_msd_scsi(struct zzp_msd *m, const uint8_t *cdb, int cdblen, void *data, uint32_t len, int in, uint32_t *actual);

/* partitions */
#define MAXPART 8
#define ZZP_PART_AMIGA 0xff     /* type of a partition from an Amiga RDB (MBR type 0xff is never FAT) */
#define ZZP_ENVLEN 20           /* DosEnvec longs kept, de_TableSize included (up to DE_BOOTBLOCKS) */
struct zzp_part {
    uint32_t start, count;
    uint8_t type;               /* MBR type, 0 for a disk with no partition table (one FAT volume), or ZZP_PART_AMIGA */
    /* Amiga (RDB) partitions only: */
    char pname[32];             /* the partition's name in the RDB ("DH0") */
    uint32_t env[ZZP_ENVLEN];   /* its DosEnvec as stored, env[0] = de_TableSize; unused longs 0 */
    uint32_t fshd;              /* block of the RDB's filesystem for its DosType, 0xffffffff none */
    uint32_t fs_version;        /* that filesystem's version (0 none) */
};
#define ZZP_DE_SIZEBLOCK 1      /* DosEnvec indexes (dos/filehandler.h) */
#define ZZP_DE_SURFACES 3
#define ZZP_DE_BLKSPERTRACK 5
#define ZZP_DE_RESERVED 6
#define ZZP_DE_INTERLEAVE 8
#define ZZP_DE_LOWCYL 9
#define ZZP_DE_HIGHCYL 10
#define ZZP_DE_DOSTYPE 16
/* an RDB filesystem's code: the hunks from its LSEG blocks into out (up to
 * max bytes), and its FSHD's DosType .. GlobalVec (12 longs, as in a
 * FileSysEntry from fse_DosType). Returns the length, 0 on failure. */
uint32_t zzp_rdb_loadfs(struct zzp_msd *m, uint32_t fshd, uint8_t *out, uint32_t max, uint32_t fse[12]);
/* what a partition is, in words: "FAT32", "Amiga FFS (DOS\3)", ... (buf: 40 bytes) */
const char *zzp_part_kind(const struct zzp_part *p, char *buf);
int  zzp_parse_parts(const uint8_t *sector0, uint32_t disk_blocks, struct zzp_part *out);   /* FAT volumes found (MBR) */
/* every volume ZZPlug can mount: the partitions of an Amiga RDB, else the
 * FAT volumes (MBR, GPT, or none: one FAT volume); when
 * there is none, what says what is there instead ("NTFS", "exFAT", ...) */
int  zzp_msd_parts(struct zzp_msd *m, struct zzp_part *out, char *what, int whatlen);
const char *zzp_fat_name(uint8_t type);

#endif
