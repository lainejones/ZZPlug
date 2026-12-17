/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/* aesbench.c - how long one full WiFi frame's encryption takes on this Amiga.
 * Prints a checksum of the result too, to compare two versions of wpa.c.
 *   m68k-amigaos-gcc -O2 -m68020 -noixemul -Isrc -o out/aesbench tools/aesbench.c src/wpa.c */
#include <stdio.h>
#include <stdint.h>
#include <proto/dos.h>
#include "wpa.h"
#define N 100
static uint8_t in[1600], out[1600], hdr[24], tk[16];
static long now(void) { struct DateStamp d; DateStamp(&d); return d.ds_Minute * 3000L + d.ds_Tick; }
int main(void)
{
    static const int size[] = { 1468, 60 };
    uint32_t sum = 0;
    long t;
    int i, j, k;
    for (i = 0; i < 1600; i++) in[i] = (uint8_t)(i * 7 + (i >> 8));
    for (i = 0; i < 24; i++) hdr[i] = (uint8_t)(i + 1);
    hdr[0] = 0x08; hdr[1] = 0x41;
    t = now(); zzp_ccmp_encrypt(tk, hdr, 24, 1, in, 16, out); t = now() - t;
    printf("first use (tables): %ld ms\n", t * 20);
    for (k = 0; k < 2; k++) {
        t = now();
        for (i = 0; i < N; i++) {
            zzp_ccmp_encrypt(tk, hdr, 24, i + 1, in, size[k], out);
            for (j = 0; j < size[k] + 8; j += 37) sum = sum * 31 + out[j];
        }
        t = now() - t;
        printf("%d bytes: %ld.%ld ms each\n", size[k], t * 20 / N, (t * 200 / N) % 10);
    }
    printf("checksum %08lX\n", (unsigned long)sum);
    return 0;
}
