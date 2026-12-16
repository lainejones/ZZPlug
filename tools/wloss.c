/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wloss - UDP with numbers in it, to see which packets get lost (tools/wloss.py is the PC's side)
 *
 *   wloss SEND <own address> <PC> <count> <bytes> <ticks between>
 *   wloss RECV <own address> <count> <seconds>
 *
 * Build (WSL): m68k-amigaos-gcc -m68020 -O2 -noixemul -s -o out/wloss tools/wloss.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <exec/types.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <proto/bsdsocket.h>

struct Library *SocketBase;
static UBYTE buf[1500], seen[20000];

int main(int argc, char **argv)
{
    struct sockaddr_in a;
    LONG s, i, n, bad = 0;
    int rc = RETURN_FAIL;
    if (argc < 5 || !(SocketBase = OpenLibrary((CONST_STRPTR)"bsdsocket.library", 4))) { printf("usage or no bsdsocket.library\n"); return RETURN_FAIL; }
    s = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&a, 0, sizeof(a));
    a.sin_len = sizeof(a); a.sin_family = AF_INET;
    a.sin_port = argv[1][0] == 'R' ? 7799 : 0;
    a.sin_addr.s_addr = inet_addr((STRPTR)argv[2]);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) { printf("no socket\n"); goto out; }
    if (argv[1][0] == 'S' && argc >= 7) {
        LONG size = atol(argv[5]), gap = atol(argv[6]);
        struct DateStamp t0, t1;
        n = atol(argv[4]);
        if (size < 8) size = 8;
        if (size > 1472) size = 1472;
        a.sin_port = 7799;
        a.sin_addr.s_addr = inet_addr((STRPTR)argv[3]);
        DateStamp(&t0);
        for (i = 0; i < n; i++) {
            *(LONG *)buf = i;
            *(LONG *)(buf + 4) = n;
            if (sendto(s, buf, size, 0, (struct sockaddr *)&a, sizeof(a)) != size) bad++;
            if (gap) Delay(gap);
        }
        DateStamp(&t1);
        printf("sent %ld, %ld errors, %ld ticks\n", n, bad, (t1.ds_Minute - t0.ds_Minute) * 3000 + t1.ds_Tick - t0.ds_Tick);
        rc = RETURN_OK;
    } else if (argv[1][0] == 'R') {
        LONG secs = atol(argv[4]), got = 0, dup = 0;
        n = atol(argv[3]);
        for (i = 0; i < secs * 50 && got < n; ) {
            LONG r = recv(s, buf, sizeof(buf), MSG_DONTWAIT);
            if (r >= 8) {
                LONG q = *(LONG *)buf;
                if (q >= 0 && q < 20000) { if (seen[q]) dup++; else { seen[q] = 1; got++; } }
                continue;
            }
            Delay(1); i++;
        }
        printf("received %ld of %ld, %ld twice; missing:", got, n, dup);
        for (i = 0, bad = 0; i < n && bad < 40; i++) if (!seen[i]) { printf(" %ld", i); bad++; }
        printf("\n");
        rc = RETURN_OK;
    }
out:
    if (s >= 0) CloseSocket(s);
    CloseLibrary(SocketBase);
    return rc;
}
