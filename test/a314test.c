/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * a314test.c - ZZPlug's A314 transport (src/a314usb.c) against the real Pi
 * side of the A314 USB bridge: test/a314bridge/upstream/usbbridge.py and
 * a314d.py, run by python3 with a pretend pyusb holding a mouse and a flash
 * drive. This program plays a314d (and the A314 memory) on a socketpair,
 * which a314d.py takes with -ondemand. The ZZ9000 side is the simulated bus
 * of test/sim.c, on the same zzp_bus: both at once, as on the A4000.
 *
 * Host only (POSIX). Run from the repository root.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include "sim.h"
#include "../src/core.h"
#include "../src/usbdefs.h"
#include "../src/msd.h"
#include "../src/a314usb.h"
#include "../src/report.h"

static int fails;
#define CHECK(c, m) do { if (c) printf("  ok   %s\n", m); else { printf("  FAIL %s\n", m); fails++; } } while (0)

/* ---- a314d, as the Pi's services see it (a314d.py: '=IIB' length, stream, type) ---- */
#define MSG_READ_MEM_REQ  5
#define MSG_READ_MEM_RES  6
#define MSG_WRITE_MEM_REQ 7
#define MSG_WRITE_MEM_RES 8
#define MSG_CONNECT       9
#define MSG_CONNECT_RESPONSE 10
#define MSG_DATA          11
#define MSG_EOS           12
#define MSG_RESET         13

#define MEMBASE 0x2000u
struct pi {
    int fd, ctl;
    pid_t pid;
    uint32_t stream;
    uint8_t mem[65536];
    int memreads, memwrites, allocs, frees;
};
static struct pi P;

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static int readall(int fd, void *p, size_t n)
{
    uint8_t *b = p;
    while (n) {
        ssize_t r = read(fd, b, n);
        if (r <= 0) return -1;
        b += r; n -= (size_t)r;
    }
    return 0;
}

static int frame(uint32_t stream, uint8_t type, const void *payload, uint32_t len)
{
    uint8_t h[9];
    memcpy(h, &len, 4);
    memcpy(h + 4, &stream, 4);
    h[8] = type;
    if (write(P.fd, h, 9) != 9 || (len && write(P.fd, payload, len) != (ssize_t)len)) return -1;
    return 0;
}

/* the next frame from the bridge, serving its memory requests; type, or 0 = none in time, -1 = gone */
static int next_frame(uint8_t *buf, uint32_t *len, int timeout_ms)
{
    uint32_t start = now_ms();
    for (;;) {
        struct pollfd pf = { P.fd, POLLIN, 0 };
        uint8_t h[9];
        uint32_t plen, el = now_ms() - start;
        static uint8_t payload[70000];
        if ((int)el > timeout_ms) return 0;
        if (poll(&pf, 1, timeout_ms - (int)el) <= 0) return 0;
        if (readall(P.fd, h, 9) < 0) return -1;
        memcpy(&plen, h, 4);
        if (plen > sizeof(payload) || readall(P.fd, payload, plen) < 0) return -1;
        if (h[8] == MSG_READ_MEM_REQ) {
            uint32_t a, n;
            memcpy(&a, payload, 4); memcpy(&n, payload + 4, 4);
            P.memreads++;
            frame(0, MSG_READ_MEM_RES, P.mem + (a - MEMBASE), n);
            continue;
        }
        if (h[8] == MSG_WRITE_MEM_REQ) {
            uint32_t a;
            memcpy(&a, payload, 4);
            P.memwrites++;
            memcpy(P.mem + (a - MEMBASE), payload + 4, plen - 4);
            frame(0, MSG_WRITE_MEM_RES, NULL, 0);
            continue;
        }
        memcpy(buf, payload, plen < 4096 ? plen : 4096);
        *len = plen;
        return h[8];
    }
}

/* ---- the link a314usb.c gets (a314link.c on the Amiga) ---- */
static int l_connect(void *ctx, const char *service, int wait_ms)
{
    uint8_t b[4096];
    uint32_t n;
    int t;
    (void)ctx; (void)wait_ms;
    P.stream++;
    frame(P.stream, MSG_CONNECT, service, (uint32_t)strlen(service));
    while ((t = next_frame(b, &n, 3000)) > 0)
        if (t == MSG_CONNECT_RESPONSE) return b[0] == 0 ? 0 : 3;   /* a314.device: else UNKNOWN_SERVICE */
    return 2;                                                        /* A314_CONNECT_RESET */
}

static void l_reset(void *ctx) { (void)ctx; frame(P.stream, MSG_RESET, NULL, 0); }

static int l_write(void *ctx, const uint8_t *m, int len)
{
    (void)ctx;
    return frame(P.stream, MSG_DATA, m, (uint32_t)len);
}

static int l_read(void *ctx, uint8_t *buf, int max, int timeout_ms)
{
    uint8_t b[4096];
    uint32_t n;
    int t;
    (void)ctx;
    for (;;) {
        t = next_frame(b, &n, timeout_ms);
        if (t <= 0) return t;
        if (t == MSG_DATA) { if ((int)n > max) n = (uint32_t)max; memcpy(buf, b, n); return (int)n; }
        if (t == MSG_RESET || t == MSG_EOS) return -1;
    }
}

static uint32_t l_alloc(void *ctx, uint32_t len) { (void)ctx; (void)len; P.allocs++; return MEMBASE; }
static void l_free(void *ctx, uint32_t a, uint32_t len) { (void)ctx; (void)a; (void)len; P.frees++; }
static void l_mwrite(void *ctx, uint32_t a, const void *src, uint32_t len) { (void)ctx; memcpy(P.mem + (a - MEMBASE), src, len); }
static void l_mread(void *ctx, void *dst, uint32_t a, uint32_t len) { (void)ctx; memcpy(dst, P.mem + (a - MEMBASE), len); }
static void l_delay(void *ctx, int ms) { (void)ctx; usleep((useconds_t)ms * 1000); }
static uint32_t l_now(void *ctx) { (void)ctx; return now_ms(); }

static struct zzp_a314_link L = { NULL, l_connect, l_reset, l_write, l_read, l_alloc, l_free, l_mwrite, l_mread, l_delay, l_now };

/* a CONNECT the Pi takes its time over: pending twice, then "unknown service" */
static int slow_calls;
static int slow_connect(void *ctx, const char *service, int wait_ms)
{
    (void)ctx; (void)service; (void)wait_ms;
    return ++slow_calls < 3 ? -1 : 3;
}

/* ---- the bridge process and its test commands ---- */
static int start_bridge(void)
{
    int sv[2], cv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) || socketpair(AF_UNIX, SOCK_STREAM, 0, cv)) return 0;
    P.pid = fork();
    if (P.pid == 0) {
        char fd[16], ctl[16];
        close(sv[0]); close(cv[0]);
        sprintf(fd, "%d", sv[1]);
        sprintf(ctl, "%d", cv[1]);
        execlp("python3", "python3", "-I", "-B", "test/a314bridge/run_bridge.py", "-ondemand", fd, ctl,
               "build/usbbridge.log", (char *)NULL);
        _exit(127);
    }
    close(sv[1]); close(cv[1]);
    P.fd = sv[0];
    P.ctl = cv[0];
    return P.pid > 0;
}

static void ctl(const char *cmd, char *answer, int max)
{
    char tmp[512];
    int n = 0;
    if (write(P.ctl, cmd, strlen(cmd)) < 0 || write(P.ctl, "\n", 1) < 0) return;
    if (!answer) { answer = tmp; max = sizeof(tmp); }
    while (n < max - 1 && read(P.ctl, answer + n, 1) == 1 && answer[n] != '\n') n++;
    answer[n] = 0;
}

/* ---- helpers on the bus ---- */
static struct sim S;
static struct zzp_transport TS, TA;
static struct zzp_bus B;
static struct zzp_a314 A;

static int find_on(int root, const char *product)
{
    int i;
    for (i = 0; i < B.ndev; i++)
        if (B.dev[i].used && B.dev[i].root == root && !strcmp(B.dev[i].product, product)) return i;
    return -1;
}

/* the daemon's view of an interrupt IN endpoint (daemon.c ep_xfer) */
static void ep_xfer(int di, uint8_t ep, uint16_t mps, struct zzp_xfer *x, uint8_t *buf, uint32_t len)
{
    memset(x, 0, sizeof(*x));
    x->type = XT_INTERRUPT;
    x->addr = B.dev[di].addr;
    x->ep = ep & 0x0f;
    x->dir_in = 1;
    x->speed = B.dev[di].speed;
    x->maxpkt = mps;
    x->data = buf;
    x->len = len;
}

/* REAP every 20 ms, as the daemon ticks, until something other than NAK comes */
static int reap_until(int di, uint8_t ep, uint16_t mps, uint8_t *buf, uint32_t len, uint32_t *got, int ms)
{
    struct zzp_xfer x;
    uint32_t start = now_ms();
    int r = XS_NAK;
    while ((int)(now_ms() - start) < ms) {
        ep_xfer(di, ep, mps, &x, buf, len);
        r = TA.periodic(TA.ctx, PO_REAP, &x, 10, 1);
        if (r != XS_NAK) { *got = x.actual; return r; }
        usleep(20000);
    }
    return r;
}

static int periodic(int di, int op, uint8_t ep, uint16_t mps)
{
    struct zzp_xfer x;
    ep_xfer(di, ep, mps, &x, NULL, mps);
    return TA.periodic(TA.ctx, op, &x, 10, 1);
}

int main(void)
{
    static uint8_t blk[16384], back[16384];
    char st[512];
    int n, hub, mouse, flash, i, ok, r;
    uint32_t got;
    uint8_t rep[8];
    struct zzp_msd msd;

    signal(SIGPIPE, SIG_IGN);              /* the bridge is killed on purpose at the end */
    printf("[the real usbbridge.py, a mouse and a flash drive on the Pi]\n");
    if (!start_bridge()) { printf("  FAIL could not start python3\n"); return 1; }
    a3_init(&A, &L);
    CHECK(a3_connect(&A, 0) && A.connected && P.allocs == 1, "connected to usbhw, 4 KB of A314 memory taken");
    usleep(500000);                             /* the bridge shows its devices unplugged for a moment (0.2 s here) */

    printf("[the ZZ9000 (simulated) and the A314 bridge on one bus]\n");
    sim_init(&S, SIM_HUB);
    sim_plug(&S, 4, SIM_MOUSE);
    sim_plug(&S, 1, SIM_FLASH);
    sim_transport(&S, &TS);
    a3_transport(&A, &TA);
    zzp_bus_init(&B, &TS);
    CHECK(zzp_bus_add(&B, &TA) == 1 && B.nroot == 2, "two roots");
    n = zzp_scan(&B);
    CHECK(n == 6, "six devices: three on each");
    hub = -1;
    for (i = 0; i < B.ndev; i++) if (B.dev[i].used && B.dev[i].root == 1 && B.dev[i].parent < 0) hub = i;
    CHECK(hub >= 0 && B.dev[hub].ok && B.dev[hub].is_hub && B.dev[hub].addr == 1 && B.dev[hub].hub_ports == 4 &&
          !strcmp(B.dev[hub].product, "A314 Virtual Hub"), "the bridge's hub: address 1, 4 ports, its name");
    mouse = find_on(1, "USB Optical Mouse");
    flash = find_on(1, "DataTraveler 3.0");
    CHECK(mouse >= 0 && flash >= 0 && B.dev[mouse].ok && B.dev[flash].ok, "the Pi's mouse and flash drive, read and configured");
    if (mouse < 0 || flash < 0) goto out;
    CHECK(B.dev[mouse].parent == hub && B.dev[flash].parent == hub && B.dev[mouse].vid == 0x046d &&
          B.dev[flash].vid == 0x0951 && !strcmp(B.dev[flash].serial, "E0D55E6C09F01A11"),
          "both behind the bridge's hub, with their IDs and serial");
    CHECK(B.dev[mouse].addr >= 2 && B.dev[flash].addr >= 2 && B.dev[mouse].addr != B.dev[flash].addr &&
          !B.dev[mouse].tt_hub && !B.dev[flash].tt_hub, "own addresses from 2 on, no split routes");
    CHECK(zzp_find_if(&B.dev[mouse], CLASS_HID, 1, 2) && zzp_find_if(&B.dev[flash], CLASS_STORAGE, 6, 0x50),
          "a boot mouse and bulk-only storage");
    CHECK(find_on(0, "USB Optical Mouse") >= 0 && find_on(0, "DataTraveler 3.0") >= 0 &&
          S.bad_split == 0 && S.bad_speed == 0 && S.bad_setup == 0, "the ZZ9000's three, untouched by the bridge");
    ctl("state mouse", st, sizeof(st));
    CHECK(strstr(st, "configured=1") && strstr(st, "claimed=[0]") && strstr(st, "kernel=[]"),
          "on the Pi: the mouse configured, claimed from its Linux driver");
    if (getenv("ZZP_BRIDGE") && !strcmp(getenv("ZZP_BRIDGE"), "upstream"))
        CHECK(strstr(st, "resets=0") != NULL, "A314 1.3's bridge does not reset the device");
    else
        CHECK(strstr(st, "resets=") && !strstr(st, "resets=0"), "a port reset resets the device itself, before it is configured");
    printf("  %u transfers; Pi read A314 memory %d times, wrote it %d times\n", (unsigned)B.xfers, P.memreads, P.memwrites);
    {
        FILE *f = fopen("build/a314-list.txt", "w");
        if (f) { zzp_print_tree(f, &B, 0); fclose(f); }
        zzp_print_tree(stdout, &B, 0);
    }

    printf("[the mouse's reports]\n");
    CHECK(periodic(mouse, PO_ARM, 0x81, 4) == XS_OK && a3_pending(&A) == 1, "armed: one transfer waits on the Pi");
    r = reap_until(mouse, 0x81, 4, rep, 4, &got, 100);
    CHECK(r == XS_NAK, "nothing yet: NAK");
    ctl("report 01fb0500", NULL, 0);
    r = reap_until(mouse, 0x81, 4, rep, 4, &got, 3000);
    CHECK(r == XS_OK && got == 4 && rep[0] == 1 && rep[1] == 0xfb && rep[2] == 5, "a report comes back with its bytes");
    CHECK(periodic(mouse, PO_ARM, 0x81, 4) == XS_OK, "armed again");
    CHECK(periodic(mouse, PO_STOP, 0x81, 4) == XS_OK && a3_pending(&A) == 0, "stopped: aborted on the Pi");
    /* (a report that reaches the Pi before the abort goes to the aborted
     * transfer and is dropped, as on any USB host; let the abort land first) */
    usleep(300000);
    ctl("report 02000000", NULL, 0);
    usleep(300000);
    CHECK(periodic(mouse, PO_ARM, 0x81, 4) == XS_OK, "armed after the abort");
    r = reap_until(mouse, 0x81, 4, rep, 4, &got, 3000);
    CHECK(r == XS_OK && rep[0] == 2, "the report sent while stopped is not lost");
    periodic(mouse, PO_STOP, 0x81, 4);

    printf("[the flash drive through the 4 KB buffer]\n");
    r = zzp_msd_init(&msd, &B, flash);
    CHECK(r == MSD_OK && msd.blocks == 2048 && msd.blksize == 512 && !strcmp(msd.product, "DataTraveler 3.0"),
          "ready: 2048 blocks of 512 bytes");
    r = zzp_msd_read(&msd, 0, 32, blk);
    for (i = 0, ok = 1; i < 32; i++)
        if (blk[i * 512 + 3] != i || blk[i * 512 + 2] != 0) ok = 0;
    CHECK(r == MSD_OK && ok, "16 KB read in one command, four bridge pieces, every block right");
    for (i = 0; i < 16384; i++) blk[i] = (uint8_t)(i * 7 + 3);
    r = zzp_msd_write(&msd, 100, 32, blk);
    memset(back, 0, sizeof(back));
    if (r == MSD_OK) r = zzp_msd_read(&msd, 100, 32, back);
    CHECK(r == MSD_OK && !memcmp(blk, back, sizeof(blk)), "16 KB written and read back the same");
    r = zzp_msd_read(&msd, 2047, 1, back);
    CHECK(r == MSD_OK && back[2] == 0x07 && back[3] == 0xff, "the last block");

    printf("[looking for bulk data without waiting (WiFi)]\n");
    {
        struct zzp_xfer x;
        static uint8_t big[9216];
        uint32_t t0, ms;
        int old = getenv("ZZP_BRIDGE") && !strcmp(getenv("ZZP_BRIDGE"), "upstream"), k;
        memset(&x, 0, sizeof(x));
        x.type = XT_BULK; x.addr = B.dev[flash].addr; x.ep = 1; x.dir_in = 1; x.maxpkt = 512;
        x.timeout_ms = 2; x.flags = XF_POLL; x.data = big; x.len = sizeof(big);
        t0 = now_ms();
        r = TA.xfer(TA.ctx, &x);
        ms = now_ms() - t0;
        if (old) CHECK(r == XS_UNSUPPORTED && ms < 100 && !TA.can_poll(TA.ctx), "A314 1.3's bridge: refused at once, not 5 s of waiting");
        else {
            CHECK(r == XS_NAK && ms < 200 && TA.can_poll(TA.ctx), "nothing there: NAK, and quickly");
            printf("  %lu ms\n", (unsigned long)ms);
            for (k = 0; k < 3; k++) {
                static const uint32_t len[3] = { 1000, 8192, 9100 };    /* short, whole pieces, r8712u's most */
                char c[32], what[80];
                sprintf(c, "bulkin %lu", (unsigned long)len[k]);
                ctl(c, NULL, 0);
                memset(big, 0, sizeof(big));
                r = TA.xfer(TA.ctx, &x);
                for (i = 0, ok = 1; i < (int)len[k]; i++) if (big[i] != (uint8_t)(i * 5)) ok = 0;
                sprintf(what, "%lu bytes waiting: all of them", (unsigned long)len[k]);
                CHECK(r == XS_OK && x.actual == len[k] && ok, what);
            }
        }
    }

    printf("[unplugging and plugging on the Pi]\n");
    CHECK(periodic(hub, PO_ARM, 0x81, 1) == XS_OK, "the bridge hub's status endpoint armed");
    ctl("unplug flash", NULL, 0);
    r = reap_until(hub, 0x81, 1, rep, 1, &got, 3000);
    CHECK(r == XS_OK && got == 1 && (rep[0] & (1 << B.dev[flash].port)), "the hub reports the flash drive's port changed");
    n = zzp_scan(&B);
    CHECK(n == 5 && find_on(1, "DataTraveler 3.0") < 0 && find_on(1, "USB Optical Mouse") >= 0, "a rescan: it is gone, the mouse stays");
    hub = -1;
    for (i = 0; i < B.ndev; i++) if (B.dev[i].used && B.dev[i].root == 1 && B.dev[i].parent < 0) hub = i;
    CHECK(hub >= 0 && periodic(hub, PO_ARM, 0x81, 1) == XS_OK, "armed again");
    ctl("plug flash", NULL, 0);
    r = reap_until(hub, 0x81, 1, rep, 1, &got, 3000);
    CHECK(r == XS_OK && got == 1, "plugged back in: the hub says so");
    periodic(hub, PO_STOP, 0x81, 1);
    n = zzp_scan(&B);
    flash = find_on(1, "DataTraveler 3.0");
    CHECK(n == 6 && flash >= 0 && B.dev[flash].ok, "a rescan finds it again");
    if (flash >= 0) {
        r = zzp_msd_init(&msd, &B, flash);
        if (r == MSD_OK) r = zzp_msd_read(&msd, 100, 32, back);
        CHECK(r == MSD_OK && !memcmp(blk, back, sizeof(blk)), "and it still has what was written");
    }

    printf("[the A314 side going away]\n");
    mouse = find_on(1, "USB Optical Mouse");
    if (mouse >= 0) periodic(mouse, PO_ARM, 0x81, 4);
    a3_disconnect(&A);
    for (i = 0; i < 40; i++) {                  /* the Pi stops its interrupt readers first: up to 0.5 s */
        usleep(100000);
        ctl("state mouse", st, sizeof(st));
        if (strstr(st, "kernel=[0]")) break;
    }
    CHECK(strstr(st, "kernel=[0]") && strstr(st, "claimed=[]") && P.frees == 1,
          "a disconnect gives the mouse back to Linux and frees the A314 memory");
    if (!strstr(st, "kernel=[0]")) printf("  (bridge: %s)\n", st);
    {
        int speed = 0;
        r = TA.root_check(TA.ctx, &speed);
        CHECK(r == XS_OK && A.connected, "the next root check connects again");
        usleep(500000);
        n = zzp_scan(&B);
        CHECK(n == 6, "and finds all six");
    }
    mouse = find_on(1, "USB Optical Mouse");
    if (mouse >= 0) periodic(mouse, PO_ARM, 0x81, 4);
    kill(P.pid, SIGKILL);
    waitpid(P.pid, NULL, 0);
    P.pid = 0;
    if (mouse >= 0) {
        r = reap_until(mouse, 0x81, 4, rep, 4, &got, 500);
        CHECK(r == XS_STALE && !A.connected, "the bridge dies: the next reap says stale (the daemon rescans)");
    }
    {
        int speed = 0;
        r = TA.root_check(TA.ctx, &speed);
        CHECK(r == XS_NOBOARD && A.why[0], "the root is gone, with a reason");
        n = zzp_scan(&B);
        CHECK(n == 3 && B.root[1].status == XS_NOBOARD && B.root[1].note[0] && find_on(0, "DataTraveler 3.0") >= 0,
              "a rescan keeps the ZZ9000's three and notes why the A314's are gone");
        printf("  note: %s\n", B.root[1].note);
    }

    printf("[a Pi that does not answer the connect]\n");
    {
        static struct zzp_a314_link slow;
        static struct zzp_a314 S2;
        struct zzp_transport t2;
        int speed = 0, k, r1, r2, r3;
        slow = L;
        slow.connect = slow_connect;
        a3_init(&S2, &slow);
        a3_transport(&S2, &t2);
        r1 = t2.root_check(t2.ctx, &speed);
        r2 = t2.root_check(t2.ctx, &speed);
        CHECK(r1 == XS_NOBOARD && r2 == XS_NOBOARD && strstr(S2.why, "waiting") && slow_calls == 2,
              "not answered yet: no root, never waited on, and looked at again on the next check");
        r3 = t2.root_check(t2.ctx, &speed);
        CHECK(r3 == XS_NOBOARD && strstr(S2.why, "no usbhw service") && slow_calls == 3,
              "then the answer: no usbhw service, said plainly");
        for (k = 0; k < 10; k++) t2.root_check(t2.ctx, &speed);
        CHECK(slow_calls == 3, "and no new try for the next ten checks (5 s)");
    }

out:
    if (P.pid > 0) { kill(P.pid, SIGKILL); waitpid(P.pid, NULL, 0); }
    printf(fails ? "FAIL: %d failures\n" : "PASS: 0 failures\n", fails);
    return fails ? 1 : 0;
}
