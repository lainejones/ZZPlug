/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * zzplug.c - the ZZPlug command.
 *
 *   ZZPlug [LIST] [VERBOSE]      what is plugged into the ZZ9000's USB port, and into the
 *                                Pi of an A314 (a TF4060's) through its USB bridge
 *   ZZPlug START [QUIET]         run: USB mice and keyboards work (use Run >NIL:)
 *   ZZPlug STOP                  stop the running ZZPlug
 *   ZZPlug RESET                 one root-port reset, then its diagnostic record (ZZPlug stopped)
 *   ZZPlug DIAG [ALL]            the ZZ9000 firmware's USB diagnostic page (read only)
 *   ZZPlug DUMP [SECS=n] [TO=file]  record a device ZZPlug does not know yet: its
 *                                descriptors and what it sends while you use it, in
 *                                one file to send with a bug report
 *   ZZPlug WIFI [SCAN|JOIN]      the WiFi networks around (SCAN: look again first;
 *                                JOIN: join the saved networks again)
 *   ZZPlug WAIT=n                wait up to n seconds until a starting ZZPlug runs, then
 *                                until its first scan is done (the WiFi adapter started):
 *                                for S:User-Startup, before a stack that uses zzwifi.device
 *
 * While ZZPlug runs it owns the port, so LIST shows what it found instead
 * of scanning again.
 */
#include <stdio.h>
#include <string.h>
#include <exec/types.h>
#include <exec/ports.h>
#include <exec/execbase.h>
#include <dos/dos.h>
#include <dos/datetime.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "core.h"
#include "mailbox.h"
#include "a314usb.h"
#include "a314link.h"
#include "report.h"
#include "daemon.h"
#include "device.h"
#include "diag.h"
#include "zzpmsg.h"

static const char ver[] __attribute__((used)) = "$VER: ZZPlug 0.9.10 (20.12.2026)";

/* libnix gives every stream a 64 KB buffer by default (__BUFSIZE points at
 * the size): 137 KB for the standard streams alone, in a program that
 * stays in memory. 4 KB is plenty for ZZPlug's lines. */
static int zz_bufsize = 4096;
int *__BUFSIZE = &zz_bufsize;

static struct zzp_mailbox MB;
static struct zzp_transport T, TA;
static struct zzp_bus B;
static struct zzp_a314link AL;
static struct zzp_a314 A3;

/* the A314 USB bridge: 1 = a314.device is there (connected or not); 0 = no A314, say nothing */
static int open_a314(void)
{
    if (!al_open(&AL)) return 0;
    a3_init(&A3, &AL.link);
    A3.busy = al_poseidon_has_it();
    return 1;
}

static void close_all(int have_mb, int have_a3)
{
    if (have_a3) { a3_disconnect(&A3); al_close(&AL); }
    if (have_mb) mb_close(&MB);
}

static int running(void)
{
    struct MsgPort *p;
    Forbid();
    p = FindPort((STRPTR)ZZP_PORTNAME);
    if (p) Signal(p->mp_SigTask, 0);            /* (only proves it is there) */
    Permit();
    return p != NULL;
}

static int stop(void)
{
    struct MsgPort *p;
    int i;
    {
        char nm[32];
        if (zzd_mounted(nm, sizeof(nm))) {
            printf("ZZPlug keeps running: %s: is mounted on a USB stick and ZZPlug serves it\n", nm);
            return RETURN_WARN;
        }
    }
    Forbid();
    p = FindPort((STRPTR)ZZP_PORTNAME);
    if (p) Signal(p->mp_SigTask, SIGBREAKF_CTRL_C);
    Permit();
    if (!p) { printf("ZZPlug is not running\n"); return RETURN_WARN; }
    for (i = 0; i < 50 && running(); i++)       /* wait up to 5 s for it to let go */
        Delay(5);
    printf(running() ? "ZZPlug did not stop\n" : "ZZPlug stopped\n");
    return running() ? RETURN_ERROR : RETURN_OK;
}

static int ask_daemon(UWORD cmd, LONG arg, char *buf, ULONG len, ULONG *out, struct MsgPort *reply);

static int show_running(void)
{
    char line[256];
    FILE *f;
    struct MsgPort *reply = CreateMsgPort();
    if (reply) {                                /* the file as it is now, not up to 10 s old */
        ask_daemon(ZZP_MSG_STATUS, 0, NULL, 0, NULL, reply);
        DeleteMsgPort(reply);
    }
    f = fopen(ZZP_ENVFILE, "r");
    if (!f) { printf("ZZPlug is running\n"); return RETURN_OK; }
    while (fgets(line, sizeof(line), f))
        fputs(line, stdout);
    fclose(f);
    return RETURN_OK;
}

/* ---- ZZPlug DUMP ---- */
/* "when": the Amiga's date and time, as DOS writes it (a dead clock shows 1978) */
static void when_text(char *out)
{
    struct DateTime dt;
    char day[16], date[16], time[16];
    memset(&dt, 0, sizeof(dt));
    DateStamp(&dt.dat_Stamp);
    dt.dat_Format = FORMAT_DOS;
    dt.dat_StrDay = (STRPTR)day; dt.dat_StrDate = (STRPTR)date; dt.dat_StrTime = (STRPTR)time;
    day[0] = date[0] = time[0] = 0;
    DateToStr(&dt);
    sprintf(out, "%s %s %s", day, date, time);
}

static int ask_daemon(UWORD cmd, LONG arg, char *buf, ULONG len, ULONG *out, struct MsgPort *reply)
{
    struct zzp_msg m;
    struct MsgPort *p;
    memset(&m, 0, sizeof(m));
    m.m.mn_Node.ln_Type = NT_MESSAGE;
    m.m.mn_ReplyPort = reply;
    m.m.mn_Length = sizeof(m);
    m.cmd = cmd; m.arg = arg; m.buf = buf; m.buflen = len;
    if (buf && len) buf[0] = 0;
    Forbid();
    p = FindPort((STRPTR)ZZP_PORTNAME);
    if (p) PutMsg(p, &m.m);
    Permit();
    if (!p) return -2;
    WaitPort(reply);
    GetMsg(reply);
    if (out) { out[0] = m.out[0]; out[1] = m.out[1]; }
    return m.rc;
}

/* ZZPlug WIFI [SCAN] */
static int wifi(int scan)
{
    struct MsgPort *reply = CreateMsgPort();
    char *buf = AllocMem(8192, MEMF_ANY);
    int r = 0, i, rc = RETURN_OK;
    if (!reply || !buf) { printf("ZZPlug WIFI: out of memory\n"); rc = RETURN_FAIL; goto done; }
    if (!running()) { printf("ZZPlug is not running: start it first (ZZPlugPrefs, or ZZPlug START)\n"); rc = RETURN_WARN; goto done; }
    if (scan == 2) {                            /* JOIN */
        r = ask_daemon(ZZP_MSG_WIFI, 3, buf, 8192, NULL, reply);
        if (r < 0) { fputs(buf, stdout); rc = RETURN_WARN; }
        else printf("Joining the saved networks again: see ZZPlug WIFI in a few seconds.\n");
        goto done;
    }
    if (scan) {
        r = ask_daemon(ZZP_MSG_WIFI, 0, buf, 8192, NULL, reply);
        if (r < 0) { fputs(buf, stdout); rc = RETURN_WARN; goto done; }
        printf("Scanning...");
        fflush(stdout);
        for (i = 0; i < 30; i++) {              /* up to 15 s; ZZPlug itself gives up after 10 */
            Delay(25);
            if (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) { printf(" ***Break\n"); rc = RETURN_WARN; goto done; }
            if ((r = ask_daemon(ZZP_MSG_WIFI, 1, buf, 8192, NULL, reply)) != 1) break;
        }
        printf("\r           \r");
        if (r == 1) { printf("The scan is still running; try ZZPlug WIFI in a moment.\n"); goto done; }
    } else
        r = ask_daemon(ZZP_MSG_WIFI, 1, buf, 8192, NULL, reply);
    if (r == 1) printf("A scan is running; try again in a moment.\n");
    else fputs(buf, stdout);
    if (r < 0) rc = RETURN_WARN;
done:
    if (buf) FreeMem(buf, 8192);
    if (reply) DeleteMsgPort(reply);
    return rc;
}

static int dump(LONG secs, const char *to)
{
    struct MsgPort *reply = CreateMsgPort();
    char *buf = AllocMem(32768, MEMF_ANY);
    char line[256];
    FILE *f, *e;
    ULONG out[2], lines = 0, lost = 0;
    LONG ticks, left, shown = -1;
    int r, rc = RETURN_OK;

    if (!reply || !buf) { printf("ZZPlug DUMP: out of memory\n"); rc = RETURN_FAIL; goto done; }
    if (!running()) {
        printf("ZZPlug is not running: start it first (ZZPlugPrefs, or ZZPlug START), plug the device\n"
               "in, and run ZZPlug DUMP again.\n");
        rc = RETURN_WARN; goto done;
    }
    if (!(f = fopen(to, "w"))) { printf("ZZPlug DUMP: cannot write %s\n", to); rc = RETURN_ERROR; goto done; }
    if (secs < 5) secs = 5;
    if (secs > 600) secs = 600;

    when_text(line);
    fprintf(f, "ZZPlug DUMP - %s, Kickstart %d.%d\nRecorded: %s\n", ver + 6,
            SysBase->LibNode.lib_Version, SysBase->SoftVer, line);
    fprintf(f, "Send this file with a report at https://github.com/lainejones/ZZPlug/issues\n\n");
    ask_daemon(ZZP_MSG_STATUS, 0, NULL, 0, NULL, reply);
    if ((e = fopen(ZZP_ENVFILE, "r"))) {        /* what is plugged in, as LIST VERBOSE shows it */
        while (fgets(line, sizeof(line), e)) fputs(line, f);
        fclose(e);
        fputc('\n', f);
    }
    ask_daemon(ZZP_MSG_DUMP, 0, buf, 32768, NULL, reply);
    fputs(buf, f);
    fprintf(f, "\n== what the devices sent (only reports that changed; seconds since the start)\n");

    printf("ZZPlug DUMP - recording what your USB devices send, for %ld seconds.\n\n"
           "Now use the device, one thing at a time, with a short pause in between:\n"
           "  - press each button once, and hold it a moment\n"
           "  - move each stick, wheel, slider or dial all the way both ways\n"
           "Write down the order you did things in - it helps us match them up.\n"
           "Ctrl-C stops early.\n\n", (long)secs);
    for (ticks = secs * 50; ticks > 0; ticks -= 10) {
        if (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) { printf("\n(stopped early)"); break; }
        Delay(10);
        r = ask_daemon(ZZP_MSG_DUMP, 1, buf, 32768, out, reply);
        if (r == -2) { printf("\nZZPlug stopped"); break; }
        fputs(buf, f);
        lines += out[0];
        lost = out[1];
        if (r == 1) { printf("\nA device was plugged in or out - the recording ended there."); break; }
        left = (ticks + 49) / 50;
        if (left != shown) {
            shown = left;
            printf("\r  %3ld s left, %lu reports recorded ", (long)left, (unsigned long)lines);
            fflush(stdout);
        }
    }
    ask_daemon(ZZP_MSG_DUMP, 1, buf, 32768, out, reply);     /* what came in the last moment */
    fputs(buf, f);
    lines += out[0];
    lost = out[1];
    ask_daemon(ZZP_MSG_DUMP, 2, NULL, 0, NULL, reply);
    fprintf(f, "== end: %lu reports%s\n", (unsigned long)lines, lost ? " (some were lost: too many at once)" : "");
    fclose(f);
    printf("\n\nDone: %lu reports. Saved to %s\n\n"
           "Please send it with a report at\n  https://github.com/lainejones/ZZPlug/issues\n"
           "(New issue, then \"A device that doesn't work\"): what the device is, what\n"
           "happens, when, where, how - and what you pressed or moved in which order.\n",
           (unsigned long)lines, to);
done:
    if (buf) FreeMem(buf, 32768);
    if (reply) DeleteMsgPort(reply);
    return rc;
}

static int zzplug(void)
{
    LONG args[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    struct RDArgs *rda;
    int n, verbose, quiet, start, stopit, have_mb, have_a3;
    const char * volatile keepver = ver;

    (void)keepver;
    rda = ReadArgs((STRPTR)"LIST/S,VERBOSE/S,START/S,STOP/S,QUIET/S,DIAG/S,ALL/S,RESET/S,DUMP/S,SECS/K/N,TO/K,WIFI/S,SCAN/S,JOIN/S,ARP/K,WAIT/K/N", args, NULL);
    if (!rda) { PrintFault(IoErr(), (STRPTR)"ZZPlug"); return RETURN_FAIL; }
    if (args[8]) {
        char to[256];
        LONG secs = args[9] ? *(LONG *)args[9] : 30;
        strncpy(to, args[10] ? (char *)args[10] : "RAM:ZZPlug-dump.txt", sizeof(to) - 1);
        to[sizeof(to) - 1] = 0;
        FreeArgs(rda);
        return dump(secs, to);
    }
    if (args[15]) {                             /* WAIT=n: until ZZPlug runs with its devices */
        LONG n = *(LONG *)args[15] * 10, i;
        FreeArgs(rda);
        for (i = 0; i <= n; i++) {
            int up;
            Forbid();
            up = FindPort((STRPTR)ZZP_PORTNAME) && FindName(&SysBase->DeviceList, (STRPTR)"zzwifi.device");
            Permit();
            if (up) {
                /* ZZPlug answers messages only after its first scan, which also
                 * starts the WiFi adapter: then zzwifi.device knows its address */
                struct MsgPort *rp = CreateMsgPort();
                char b[200];
                if (rp) { ask_daemon(ZZP_MSG_WIFI, 2, b, sizeof(b), NULL, rp); DeleteMsgPort(rp); }
                return RETURN_OK;
            }
            if (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) break;
            Delay(5);
        }
        printf("ZZPlug WAIT: ZZPlug is not running (or has no zzwifi.device)\n");
        return RETURN_WARN;
    }
    if (args[14]) {                             /* WIFI ARP=a.b.c.d: a test of sending over the WiFi */
        unsigned a, b2, c, d;
        struct MsgPort *rp = CreateMsgPort();
        char out[200];
        int r;
        if (sscanf((char *)args[14], "%u.%u.%u.%u", &a, &b2, &c, &d) != 4 || a == 0 || a > 255) { FreeArgs(rda); printf("ARP=a.b.c.d\n"); return RETURN_ERROR; }
        FreeArgs(rda);
        if (!rp) return RETURN_FAIL;
        r = ask_daemon(ZZP_MSG_WIFI, (LONG)((a << 24) | (b2 << 16) | (c << 8) | d), out, sizeof(out), NULL, rp);
        DeleteMsgPort(rp);
        if (r == -2) { printf("ZZPlug is not running\n"); return RETURN_WARN; }
        fputs(out, stdout);
        return r ? RETURN_WARN : RETURN_OK;
    }
    if (args[11] || args[12] || args[13]) {
        int scan = args[12] ? 1 : args[13] ? 2 : 0;
        FreeArgs(rda);
        return wifi(scan);
    }
    verbose = args[1] != 0;
    start = args[2] != 0;
    stopit = args[3] != 0;
    quiet = args[4] != 0;
    FreeArgs(rda);
    if (args[5]) return zzp_diag_print(args[6] != 0);

    if (stopit) return stop();
    if (running()) {
        if (start) { printf("ZZPlug: already running\n"); return RETURN_WARN; }
        return show_running();
    }
    have_mb = mb_open(&MB);
    if (args[7]) {                              /* one port reset, for the firmware's diagnostic record */
        int speed = 0, r;
        if (!have_mb) { printf("ZZPlug: %s\n", MB.why); return RETURN_WARN; }
        mb_transport(&MB, &T);
        r = T.root_reset(T.ctx, &speed);
        printf("RESET_PORT: %s, speed %d\n", zzp_status_name(r), speed);
        mb_close(&MB);
        return zzp_diag_print(0);
    }
    have_a3 = open_a314();
    if (!have_mb && !have_a3) {                 /* (no A314 at all: as before, only the ZZ9000's reason) */
        printf("ZZPlug: %s\n", MB.why);
        return RETURN_WARN;
    }
    if (have_a3) a3_connect(&A3, 1);            /* waits a second: the Pi shows its devices again */
    if (!have_mb && strcmp(MB.why, "no ZZ9000 found"))
        printf("ZZ9000: %s\n", MB.why);         /* e.g. Poseidon has it; the A314 bridge goes on alone */
    if (start) {
        /* ZZPlug runs until STOP: don't hold the drawer it was started from
         * (the installer's package drawer, or its floppy). Work in SYS:
         * meanwhile and go back to the old drawer by name at the end. */
        char olddir[256];
        BPTR sys = Lock((STRPTR)"SYS:", ACCESS_READ), old = 0, back;
        olddir[0] = 0;
        if (sys) {
            old = CurrentDir(sys);
            if (old && !NameFromLock(old, (STRPTR)olddir, sizeof(olddir))) olddir[0] = 0;
            if (old) UnLock(old);
        }
        n = zzp_daemon(have_mb ? &MB : NULL, &AL, &A3, have_a3, quiet);
        close_all(have_mb, have_a3);
        if (sys && olddir[0] && (back = Lock((STRPTR)olddir, ACCESS_READ)) != 0)
            UnLock(CurrentDir(back));           /* (gone, e.g. the floppy: the Shell stays in SYS:) */
        return n;
    }
    zzp_bus_init(&B, NULL);
    if (have_mb) { mb_transport(&MB, &T); zzp_bus_add(&B, &T); }
    if (have_a3) { a3_transport(&A3, &TA); zzp_bus_add(&B, &TA); }
    n = zzp_scan(&B);
    if (have_mb) printf("ZZ9000 USB (Zorro %d, protocol v2, capabilities 0x%03lx)\n", MB.zorro, (unsigned long)MB.caps);
    if (have_a3 && A3.connected) printf("A314 USB bridge (usbhw on the Pi)\n");
    zzp_print_tree(stdout, &B, verbose);
    close_all(have_mb, have_a3);
    return n ? RETURN_OK : RETURN_WARN;
}

/* A stack of our own: the Shell's is 4 KB unless somebody raised it, and a WiFi
 * join alone takes about 5 KB below main(). On the A1200 (2026-12-16) that ran
 * over the end and took the machine's network down; the A4000, with 128 KB for
 * every program, never showed it. The swapped function takes no arguments: gcc
 * may take them off the stack only after the swap back. */
#define STACK_SIZE 24576
#define STACK_MARK 0x5AC35AC3UL

static struct StackSwapStruct sss;
static ULONG *stackmem;
static int result;

/* how much of it was ever used */
unsigned long zzp_stack_used(unsigned long *size)
{
    ULONG i = 0;
    *size = STACK_SIZE;
    while (stackmem && i < STACK_SIZE / 4 && stackmem[i] == STACK_MARK) i++;
    return STACK_SIZE - i * 4;
}

static void __attribute__((noinline)) swapped(void)
{
    StackSwap(&sss);
    result = zzplug();
    StackSwap(&sss);
}

int main(void)
{
    ULONG i;
    if (!(stackmem = (ULONG *)AllocMem(STACK_SIZE, MEMF_PUBLIC))) {
        printf("ZZPlug: not enough memory\n");
        return RETURN_FAIL;
    }
    for (i = 0; i < STACK_SIZE / 4; i++) stackmem[i] = STACK_MARK;
    sss.stk_Lower = stackmem;
    sss.stk_Upper = (ULONG)stackmem + STACK_SIZE;
    sss.stk_Pointer = (APTR)sss.stk_Upper;
    swapped();
    FreeMem(stackmem, STACK_SIZE);
    return result;
}
