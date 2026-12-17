/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifitest.c - src/wifi.c against a simulated RTL8712 on the host: the
 * register file, the eFuse (packets with words left out), and a firmware
 * upload checker that reassembles the bulk stream into TX-descriptor pieces
 * and compares every byte with the image. No real firmware is used: the
 * image is made up, with the real file's sizes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/wifi.h"
#include "../src/usbdefs.h"
#include "../src/wpa.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the simulated chip ---- */

struct chip {
    uint8_t reg[65536];
    uint8_t efuse[512];
    int efuse_writes;           /* write commands seen (must stay 0) */
    /* the firmware stream on the VO endpoint */
    uint8_t desc[32]; int dlen;
    uint32_t want, got;
    int last;
    int section;                /* 0 IMEM, 1 EMEM, 2 fw_priv, 3 done */
    uint8_t *mem[3]; uint32_t memlen[3];
    int fwrdy_after;            /* TCR reads after the settings until FWRDY (-1 never) */
    int cpu_on;
    int bad_out;                /* bulk OUT elsewhere than the VO endpoint */
    int bulk_pieces, max_piece, odd_piece;  /* transfers; a piece not ending a descriptor that is not whole packets */
    int delays;
    int fail_ctrl_after;        /* -1 never */
    int ctrl;
};

static struct chip C;

static void tcr_update(void)
{
    uint8_t *t = &C.reg[0x44];
    if (C.cpu_on == 3 && !(*t & TCR_IMEM_RDY)) *t |= TCR_IMEM_RDY;
}

static void reg_write(uint16_t a, uint8_t v)
{
    C.reg[a] = v;
    if (a == 0x33) {                            /* EFUSE_CTRL+3: a command */
        if (v == 0x72) {
            uint16_t ea = (uint16_t)(C.reg[0x31] | ((C.reg[0x32] & 3) << 8));
            C.reg[0x30] = C.efuse[ea];
            C.reg[0x33] = 0x72 | 0x80;
        } else if (v == 0xF2) C.efuse_writes++;
    }
    if (a == 0x08 && (v & 0x04)) C.cpu_on |= 1;     /* SYS_CLKR bit 2 */
    if (a == 0x03 && (v & 0x04)) C.cpu_on |= 2;     /* SYS_FUNC_EN+1 bit 2 */
    tcr_update();
}

static uint8_t reg_read(uint16_t a)
{
    if (a == 0x44 && C.section == 3 && C.fwrdy_after >= 0) {
        if (C.fwrdy_after == 0) C.reg[0x44] |= TCR_FWRDY; else C.fwrdy_after--;
    }
    return C.reg[a];
}

static void piece_done(void)
{
    uint32_t len = (uint32_t)(C.desc[0] | (C.desc[1] << 8));
    (void)len;
    if (!C.last) return;
    if (C.section == 0) C.reg[0x44] |= TCR_IMEM_CODE_DONE | TCR_IMEM_CHK_RPT;
    else if (C.section == 1) C.reg[0x44] |= TCR_EMEM_CODE_DONE | TCR_EMEM_CHK_RPT;
    else if (C.section == 2) C.reg[0x44] |= TCR_DMEM_CODE_DONE;
    C.section++;
}

static void vo_stream(const uint8_t *p, uint32_t n)
{
    while (n) {
        if (C.dlen < 32) {
            C.desc[C.dlen++] = *p++; n--;
            if (C.dlen == 32) {
                uint32_t dw0 = (uint32_t)(C.desc[0] | (C.desc[1] << 8) | (C.desc[2] << 16) | ((uint32_t)C.desc[3] << 24));
                C.want = dw0 & 0xffff;
                C.last = (dw0 >> 28) & 1;
                C.got = 0;
                if (C.section > 2) { C.bad_out++; C.section = 2; }
            }
            continue;
        }
        {
            uint32_t k = C.want - C.got;
            int s = C.section;
            if (k > n) k = n;
            C.mem[s] = realloc(C.mem[s], C.memlen[s] + k);
            memcpy(C.mem[s] + C.memlen[s], p, k);
            C.memlen[s] += k; C.got += k; p += k; n -= k;
            if (C.got == C.want) { piece_done(); C.dlen = 0; }
        }
    }
}

/* ---- the firmware's side once it runs: commands in, events out ---- */

struct ap;
static void sim_ap_join(void);
static uint8_t data_full[1700];         /* the last data transfer, all of it */
static int ap_whole;                    /* transfers of whole packets: the chip stops sending for good */
static int sim_ap_tx(const uint8_t *frame, uint32_t n);
static void sim_key(int code, const uint8_t *p, uint32_t n);
static int join_ok = 1;                     /* what the simulated AP answers a join with */
static int join_answer = 0;                 /* != 0: the firmware's join result instead (-3 = no beacon) */
static uint8_t join_parm[400]; static uint32_t join_len;
static int opmode_set, auth_set;

#define RXQ 16
#define RXTMAX 40000             /* a whole transfer: more than one read takes */
static uint8_t rxq[RXQ][RXTMAX];
static uint32_t rxqlen[RXQ];
static int rxq_head, rxq_tail;
static uint8_t evt_seq;
static int h2c_count, h2c_bad, last_h2c_code, polls, polls_bad;
static uint8_t last_survey[48];

static uint32_t le32t(const uint8_t *p) { return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }
static void p32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* a transfer that starts with an event RX descriptor; events are added after it */
static uint8_t *rx_new(int events)
{
    uint8_t *t = rxq[rxq_tail];
    memset(t, 0, RXTMAX);
    rxqlen[rxq_tail] = 24;
    if (events) p32(t + 4, 0x1ff);
    return t;
}

static void rx_push(void) { rxq_tail = (rxq_tail + 1) % RXQ; }

/* append one event to the transfer being built; more = another follows */
static void rx_event(uint8_t code, const uint8_t *body, uint32_t len, int more)
{
    uint8_t *t = rxq[rxq_tail];
    uint32_t o = rxqlen[rxq_tail];
    p32(t + o, (len & 0xffff) | ((uint32_t)code << 16) | ((uint32_t)(evt_seq & 0x7f) << 24) | (more ? 0x80000000UL : 0));
    evt_seq = (uint8_t)((evt_seq + 1) & 0x7f);
    memcpy(t + o + 8, body, len);
    rxqlen[rxq_tail] = o + 8 + len;
}

/* a wlan_bssid_ex as the firmware sends it */
static uint32_t bss_make(uint8_t *b, const uint8_t *mac, const char *ssid, int ch, int rssi, int privacy, const uint8_t *ies, int ielen)
{
    uint32_t n = 116 + 12 + (uint32_t)ielen;
    memset(b, 0, n);
    p32(b, n);
    memcpy(b + 4, mac, 6);
    p32(b + 12, (uint32_t)strlen(ssid));
    memcpy(b + 16, ssid, strlen(ssid));
    p32(b + 48, (uint32_t)privacy);
    p32(b + 52, (uint32_t)rssi);
    p32(b + 72, (uint32_t)ch);
    p32(b + 92, 1);
    p32(b + 112, 12 + (uint32_t)ielen);
    memcpy(b + 116 + 12, ies, (size_t)ielen);
    return n;
}

static const uint8_t RSN_PSK_HT[] = { 48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0,
                                      45, 26, 0x6E, 0x01, 0x17, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                      3, 1, 11 };   /* overheard on 6, says 11 */
static const uint8_t RSN_MIXED[] = { 48, 24, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 2, 0, 0x00, 0x0F, 0xAC, 2, 0x00, 0x0F, 0xAC, 8, 0x80, 0 };
static const uint8_t RSN_EAP[] = { 48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 1, 0, 0 };
static const uint8_t WPA_TKIP[] = { 221, 22, 0x00, 0x50, 0xF2, 1, 1, 0, 0x00, 0x50, 0xF2, 2, 1, 0, 0x00, 0x50, 0xF2, 2, 1, 0, 0x00, 0x50, 0xF2, 2 };
static const uint8_t DS6[] = { 3, 1, 6 };
static const uint8_t BAD_IE[] = { 48, 200, 1, 0 };     /* says 200 bytes, has 2 */

static const uint8_t M1[6] = { 2, 0, 0, 0, 0, 1 }, M2[6] = { 2, 0, 0, 0, 0, 2 }, M3[6] = { 2, 0, 0, 0, 0, 3 },
                     M4[6] = { 2, 0, 0, 0, 0, 4 }, M5[6] = { 2, 0, 0, 0, 0, 5 }, M6[6] = { 2, 0, 0, 0, 0, 6 },
                     M7[6] = { 2, 0, 0, 0, 0, 7 };

static void answer_survey(void)
{
    uint8_t b[1000], b2[1000];
    uint32_t n, n2;
    uint8_t *t;
    /* a data frame first (not an event): skipped */
    t = rx_new(0);
    p32(t, 60);                                 /* pkt_len 60, no drvinfo */
    rxqlen[rxq_tail] = 24 + 60;
    rx_push();
    /* two networks in one transfer */
    rx_new(1);
    n = bss_make(b, M1, "HomeNet", 6, 60, 1, RSN_PSK_HT, sizeof(RSN_PSK_HT));
    n2 = bss_make(b2, M2, "Cafe", 1, 40, 0, DS6, 0);
    rx_event(8, b, n, 1);
    rx_event(8, b2, n2, 0);
    rx_push();
    rx_new(1); n = bss_make(b, M3, "", 11, 30, 1, RSN_MIXED, sizeof(RSN_MIXED)); rx_event(8, b, n, 0); rx_push();
    rx_new(1); n = bss_make(b, M4, "OldRouter", 0, 120, 1, DS6, sizeof(DS6)); rx_event(8, b, n, 0); rx_push();
    rx_new(1); n = bss_make(b, M5, "Corp", 1, 55, 1, RSN_EAP, sizeof(RSN_EAP)); rx_event(8, b, n, 0); rx_push();
    rx_new(1); n = bss_make(b, M6, "Legacy", 3, 20, 1, WPA_TKIP, sizeof(WPA_TKIP)); rx_event(8, b, n, 0); rx_push();
    /* the first one again, stronger; a broken element must not hurt */
    rx_new(1); n = bss_make(b, M1, "HomeNet", 6, 80, 1, RSN_PSK_HT, sizeof(RSN_PSK_HT)); rx_event(8, b, n, 0); rx_push();
    rx_new(1); n = bss_make(b, M7, "Broken", 2, 10, 1, BAD_IE, sizeof(BAD_IE)); rx_event(8, b, n, 0); rx_push();
    /* an event that says it is longer than the transfer */
    t = rx_new(1);
    p32(t + 24, 5000 | (8UL << 16) | ((uint32_t)evt_seq << 24));
    evt_seq = (uint8_t)((evt_seq + 1) & 0x7f);
    rxqlen[rxq_tail] = 24 + 8 + 100;
    rx_push();
    /* done: the count */
    { uint8_t c[8] = { 7, 0, 0, 0, 0, 0, 0, 0 }; rx_new(1); rx_event(9, c, 8, 0); rx_push(); }
}

static int h2c_in(const uint8_t *p, uint32_t n)
{
    uint32_t dw0, dw1, hdr, len, off;
    if (n < 40) { h2c_bad++; return XS_STALL; }
    dw0 = (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
    dw1 = (uint32_t)(p[4] | (p[5] << 8) | (p[6] << 16) | ((uint32_t)p[7] << 24));
    off = (dw0 >> 16) & 0xff;
    if (!(dw0 & 0x80000000UL) || !(dw0 & (1UL << 27)) || !(dw0 & (1UL << 26)) || ((dw1 >> 8) & 0x1f) != 0x13 || off != 32) h2c_bad++;
    if ((dw0 & 0xffff) + 32 != n) h2c_bad++;
    hdr = (uint32_t)(p[32] | (p[33] << 8) | (p[34] << 16) | ((uint32_t)p[35] << 24));
    len = hdr & 0xffff;
    if (len % 8 || len + 40 != n || ((hdr >> 24) & 0xff) != (uint32_t)h2c_count) h2c_bad++;
    last_h2c_code = (int)((hdr >> 16) & 0xff);
    h2c_count++;
    if (last_h2c_code == 18) { memcpy(last_survey, p + 40, 48); answer_survey(); }
    if (last_h2c_code == 17) opmode_set = p[40];
    if (last_h2c_code == 19) auth_set = p[40] | 0x100;
    if (last_h2c_code == 14 && len <= sizeof(join_parm)) { memcpy(join_parm, p + 40, len); join_len = len; sim_ap_join(); }
    if (last_h2c_code == 20 || last_h2c_code == 21) sim_key(last_h2c_code, p + 40, len);
    return XS_OK;
}

static int rx_out(struct zzp_xfer *x)
{
    polls++;
    if (!(x->flags & XF_POLL) || x->len % 512 || x->len < 512 || x->ep != 3) polls_bad++;
    if (rxq_head == rxq_tail) { x->actual = 0; return XS_NAK; }
    {   /* a read takes as much as it asked for; the transfer ends with a short (or empty) one */
        static uint32_t done;
        static int slow;
        uint32_t n = rxqlen[rxq_head] - done;
        if (done && (slow = !slow)) { x->actual = 0; return XS_NAK; }   /* the next packets a moment late */
        if (n > x->len) n = x->len;
        memcpy(x->data, rxq[rxq_head] + done, n);
        x->actual = n;
        done += n;
        if (n < x->len) { done = 0; rxq_head = (rxq_head + 1) % RXQ; }
    }
    return XS_OK;
}

static int sim_xfer(void *ctx, struct zzp_xfer *x)
{
    (void)ctx;
    if (x->type == XT_CONTROL) {
        uint16_t a = (uint16_t)(x->setup[2] | (x->setup[3] << 8));
        uint16_t len = (uint16_t)(x->setup[6] | (x->setup[7] << 8));
        uint32_t i;
        if (C.fail_ctrl_after >= 0 && C.ctrl++ >= C.fail_ctrl_after) return XS_STALL;
        if (x->setup[1] != 0x05 || (x->setup[0] != 0xC0 && x->setup[0] != 0x40) || len < 1 || len > 4) return XS_STALL;
        for (i = 0; i < len; i++) {
            if (x->setup[0] == 0xC0) x->data[i] = reg_read((uint16_t)(a + i));
            else reg_write((uint16_t)(a + i), x->data[i]);
        }
        x->actual = len;
        return XS_OK;
    }
    if (x->type == XT_BULK && x->dir_in) return rx_out(x);
    if (x->type == XT_BULK && !x->dir_in && x->ep == 0x06) {
        x->actual = x->len;
        return sim_ap_tx(x->data, x->len);
    }
    if (x->type == XT_BULK && !x->dir_in && x->ep == 0x0d) {
        if (C.section != 3) { C.bad_out++; return XS_STALL; }
        x->actual = x->len;
        return h2c_in(x->data, x->len);
    }
    if (x->type == XT_BULK && !x->dir_in) {
        if (x->ep != 4) { C.bad_out++; return XS_STALL; }
        C.bulk_pieces++;
        if ((int)x->len > C.max_piece) C.max_piece = (int)x->len;
        vo_stream(x->data, x->len);
        if (C.dlen != 0 && x->len % 512) C.odd_piece++;   /* a short packet in the middle of a descriptor's piece */
        x->actual = x->len;
        return XS_OK;
    }
    return XS_STALL;
}

static int sim_root(void *ctx, int *speed) { (void)ctx; *speed = SPEED_HIGH; return XS_OK; }
static void sim_delay(void *ctx, int ms) { (void)ctx; (void)ms; C.delays++; }

static struct zzp_transport T = { NULL, "SIM", NULL, 0, 0, sim_xfer, sim_root, sim_root, sim_delay, NULL, NULL, NULL, NULL, NULL };

/* ---- setup ---- */

static const uint8_t MAC[6] = { 0x00, 0x1b, 0x11, 0x5a, 0x6b, 0x7c };

static void chip_reset(int cut)
{
    int i;
    for (i = 0; i < 3; i++) free(C.mem[i]);
    memset(&C, 0, sizeof(C));
    C.fail_ctrl_after = -1;
    C.fwrdy_after = 3;
    C.reg[0x0A] = EE_AUTOLOAD;                  /* eFuse, loaded */
    C.reg[0x44] = TCR_IMEM_CHK_RPT | TCR_EMEM_CHK_RPT;
    C.reg[0x05] = (uint8_t)(((cut == 3 ? 3 : (cut - 1) * 2) & 1) << 7);   /* PMC_FSM bits 15..19 */
    C.reg[0x06] = (uint8_t)((cut == 3 ? 3 : (cut - 1) * 2) >> 1);
    memset(C.efuse, 0xff, sizeof(C.efuse));
    /* packets as a real chip has them: block 0 complete, block 2 with
     * words 1-3 (the MAC is at 0x12..0x17 = block 2 words 1..3), block 6
     * with word 2 only */
    i = 0;
    C.efuse[i++] = 0x00;                        /* block 0, all 4 words */
    { int k; for (k = 0; k < 8; k++) C.efuse[i++] = (uint8_t)(0x29 + k); }
    C.efuse[i++] = 0x21;                        /* block 2, word 0 missing */
    memcpy(C.efuse + i, MAC, 6); i += 6;
    C.efuse[i++] = 0x6B;                        /* block 6, only word 2 */
    C.efuse[i++] = 0x52; C.efuse[i++] = 0x99;
}

static void bus_make(struct zzp_bus *b)
{
    struct zzp_dev *d;
    zzp_bus_init(b, &T);
    d = &b->dev[0];
    memset(d, 0, sizeof(*d));
    d->used = 1; d->ok = 1; d->root = 0; d->addr = 3; d->speed = SPEED_HIGH; d->maxpkt0 = 64;
    d->parent = -1;
    d->vid = 0x07D1; d->pid = 0x3303;
    d->nif = 1;
    d->ifs[0].cls = CLASS_VENDOR; d->ifs[0].subclass = 0xff; d->ifs[0].proto = 0xff;
    d->ifs[0].nep = 4;
    d->ifs[0].ep[0].addr = 0x83; d->ifs[0].ep[0].attr = 2; d->ifs[0].ep[0].maxpkt = 512;
    d->ifs[0].ep[1].addr = 0x04; d->ifs[0].ep[1].attr = 2; d->ifs[0].ep[1].maxpkt = 512;
    d->ifs[0].ep[2].addr = 0x06; d->ifs[0].ep[2].attr = 2; d->ifs[0].ep[2].maxpkt = 512;
    d->ifs[0].ep[3].addr = 0x0D; d->ifs[0].ep[3].attr = 2; d->ifs[0].ep[3].maxpkt = 512;
    b->ndev = 1;
}

/* a made-up image with the real rtl8712u.bin's sizes */
#define IMEM 59400
#define SRAM 62800
#define DMEM 48
static uint8_t *fw_make(uint32_t *len)
{
    uint32_t n = R8712_FWHDR + R8712_FWPRIV + IMEM + SRAM + DMEM, i;
    uint8_t *f = malloc(n);
    for (i = 0; i < n; i++) f[i] = (uint8_t)(i * 7 + (i >> 9));
    memset(f, 0, R8712_FWHDR + R8712_FWPRIV);
    f[0] = 0x12; f[1] = 0x87; f[2] = 0xec; f[3] = 0x11;
    f[4] = DMEM; f[8] = IMEM & 0xff; f[9] = (IMEM >> 8) & 0xff; f[10] = IMEM >> 16;
    f[12] = SRAM & 0xff; f[13] = (SRAM >> 8) & 0xff; f[14] = SRAM >> 16;
    f[16] = R8712_FWPRIV;
    *len = n;
    return f;
}

static int hex_is(const uint8_t *b, int n, const char *hex)
{
    char t[3];
    int i;
    for (i = 0; i < n; i++) {
        sprintf(t, "%02x", b[i]);
        if (memcmp(t, hex + i * 2, 2)) return 0;
    }
    return 1;
}

/* SHA-1, HMAC and the WPA2 passphrase -> PMK step: FIPS 180 and RFC 2202
 * examples, IEEE 802.11i-2004 H.4 test vectors, and one at the limits
 * (63 characters, a 32-byte SSID: value from Python's hashlib) */
static void test_wpa(void)
{
    struct zzp_sha1 c;
    uint8_t d[20], pmk[32];
    static uint8_t a[1000];
    const char *fox = "The quick brown fox jumps over the lazy dog";
    int i;
    zzp_sha1_init(&c); zzp_sha1_add(&c, "abc", 3); zzp_sha1_done(&c, d);
    CHECK(hex_is(d, 20, "a9993e364706816aba3e25717850c26c9cd0d89d"), "SHA-1 of abc");
    memset(a, 'a', sizeof(a));
    zzp_sha1_init(&c);
    for (i = 0; i < 1000; i++) { zzp_sha1_add(&c, a, (uint32_t)(1 + i % 97)); zzp_sha1_add(&c, a, (uint32_t)(999 - i % 97)); }   /* uneven pieces */
    zzp_sha1_done(&c, d);
    CHECK(hex_is(d, 20, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"), "SHA-1 of a million a");
    zzp_hmac_sha1((const uint8_t *)"key", 3, (const uint8_t *)fox, (uint32_t)strlen(fox), d);
    CHECK(hex_is(d, 20, "de7c9b85b8b78aa6bc8a7a36f70a90701c9db4d9"), "HMAC-SHA1");
    CHECK(zzp_wpa_pmk("password", (const uint8_t *)"IEEE", 4, pmk)
          && hex_is(pmk, 32, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"), "PMK password/IEEE");
    CHECK(zzp_wpa_pmk("ThisIsAPassword", (const uint8_t *)"ThisIsASSID", 11, pmk)
          && hex_is(pmk, 32, "0dc0d6eb90555ed6419756b9a15ec3e3209b63df707dd508d14581f8982721af"), "PMK ThisIsAPassword");
    CHECK(zzp_wpa_pmk("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", (const uint8_t *)"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ", 32, pmk)
          && hex_is(pmk, 32, "2d43d0dabfdd635377172efa1fc4b4b87dbfc4219193909ded9a7cfb89a3097b"), "PMK at the limits");
    CHECK(!zzp_wpa_pmk("short", (const uint8_t *)"IEEE", 4, pmk), "a 5-character passphrase was taken");
    CHECK(!zzp_wpa_pmk("bad\tpassword", (const uint8_t *)"IEEE", 4, pmk), "a tab in the passphrase was taken");
    CHECK(!zzp_wpa_pmk("password", (const uint8_t *)"", 0, pmk), "an empty SSID was taken");
}

/* a WPA2 authenticator, enough to drive the supplicant: messages 1 and 3 and
 * a group rekey; it checks every MIC the supplicant sends */
static const uint8_t RSN_OURS[22] = { 48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0 };
struct ap { uint8_t pmk[32], aa[6], spa[6], anonce[32], ptk[48], replay[8], gtk[16]; };

static void ap_ptk(struct ap *a, const uint8_t *snonce)
{
    uint8_t d[76];
    int af = memcmp(a->aa, a->spa, 6) < 0, nf = memcmp(a->anonce, snonce, 32) < 0;
    memcpy(d, af ? a->aa : a->spa, 6); memcpy(d + 6, af ? a->spa : a->aa, 6);
    memcpy(d + 12, nf ? a->anonce : snonce, 32); memcpy(d + 44, nf ? snonce : a->anonce, 32);
    zzp_prf(a->pmk, 32, "Pairwise key expansion", d, 76, a->ptk, 48);
}

static int ap_msg(struct ap *a, uint8_t *out, uint32_t info, const uint8_t *nonce, const uint8_t *kd, uint32_t kdlen, int mic)
{
    uint32_t body = 95 + kdlen;
    uint8_t d[20];
    int i;
    memset(out, 0, 4 + body);
    out[0] = 2; out[1] = 3; out[2] = (uint8_t)(body >> 8); out[3] = (uint8_t)body;
    out[4] = 2; out[5] = (uint8_t)(info >> 8); out[6] = (uint8_t)info; out[8] = 16;
    for (i = 7; i >= 0; i--) if (++a->replay[i]) break;
    memcpy(out + 9, a->replay, 8);
    if (nonce) memcpy(out + 17, nonce, 32);
    out[4 + 93] = (uint8_t)(kdlen >> 8); out[4 + 94] = (uint8_t)kdlen;
    memcpy(out + 4 + 95, kd, kdlen);
    if (mic) { zzp_hmac_sha1(a->ptk, 16, out, 4 + body, d); memcpy(out + 4 + 77, d, 16); }
    return (int)(4 + body);
}

static int sup_mic_ok(const struct ap *a, const uint8_t *f, int n)
{
    uint8_t c[600], d[20];
    memcpy(c, f, (size_t)n);
    memset(c + 4 + 77, 0, 16);
    zzp_hmac_sha1(a->ptk, 16, c, (uint32_t)n, d);
    return !memcmp(d, f + 4 + 77, 16);
}

/* GTK KDE + padding, wrapped with the KEK */
static int ap_gtk_data(struct ap *a, uint8_t *out, int id)
{
    uint8_t plain[32];
    memset(plain, 0, sizeof(plain));
    plain[0] = 0xdd; plain[1] = 22; plain[2] = 0x00; plain[3] = 0x0F; plain[4] = 0xAC; plain[5] = 1;
    plain[6] = (uint8_t)id; memcpy(plain + 8, a->gtk, 16);
    plain[24] = 0xdd;                           /* padding to a multiple of 8 */
    zzp_aes_wrap(a->ptk + 16, plain, 32, out);
    return 40;
}


/* ---- the simulated AP behind the chip: join, then the 4-way handshake ---- */

static struct ap SA;
static uint8_t sim_pmk[32];
static int ap_done, ap_bad, sta_key_ok, grp_key_ok, join_bad, m1_sent;
static const uint8_t SIM_BSSID[6] = { 2, 0, 0, 0, 0, 1 };

static uint8_t data_tx[4][200];
static uint32_t data_len[4];
static int data_n;
static uint8_t got_eth[1600];
static uint32_t got_len;
static int got_n;

static void collect(void *ctx, const uint8_t *eth, uint32_t len)
{
    (void)ctx;
    memcpy(got_eth, eth, len < sizeof(got_eth) ? len : sizeof(got_eth));
    got_len = len;
    got_n++;
}

/* a data frame from the AP: QoS, maybe protected (then with a CCMP header and an 8-byte MIC left on) */
static void sim_data_to_sta(const uint8_t *da, const uint8_t *sa, uint16_t type, const uint8_t *pl, int n, int prot)
{
    uint8_t *t = rx_new(0);
    uint8_t *f = t + 24;
    uint32_t len = 26 + (prot ? 8 : 0) + 8 + (uint32_t)n + (prot ? 8 : 0), o = 26;
    p32(t, len);
    memset(f, 0, 26);
    f[0] = 0x88; f[1] = (uint8_t)(0x02 | (prot ? 0x40 : 0));
    memcpy(f + 4, da, 6); memcpy(f + 10, SA.aa, 6); memcpy(f + 16, sa, 6);
    if (prot) { memcpy(f + o, "\x07\x00\x00\x20\x00\x00\x00\x00", 8); o += 8; }
    memcpy(f + o, "\xAA\xAA\x03\x00\x00\x00", 6); f[o + 6] = (uint8_t)(type >> 8); f[o + 7] = (uint8_t)type; o += 8;
    memcpy(f + o, pl, (size_t)n); o += (uint32_t)n;
    if (prot == 2) {                            /* left encrypted by the chip: really sealed, SWDEC set */
        uint8_t tmp[1600];
        const uint8_t *key = (da[0] & 1) ? SA.gtk : SA.ptk + 32;
        if (da[0] & 1) f[29] = 0x60;            /* group key 1 */
        zzp_ccmp_encrypt(key, f, 26, 7, f + 34, 8 + (uint32_t)n, tmp);
        memcpy(f + 34, tmp, 8 + (size_t)n + 8);
        p32(t, len | (1UL << 27));
    } else if (prot) memset(f + o, 0xEE, 8);    /* the MIC the chip leaves behind */
    rxqlen[rxq_tail] = 24 + len;
    rx_push();
}

static void sim_eapol_to_sta(const uint8_t *e, int n)
{
    uint8_t *t = rx_new(0);
    uint8_t *f = t + 24;
    uint32_t len = 24 + 8 + (uint32_t)n;
    p32(t, len);
    f[0] = 0x08; f[1] = 0x02;                   /* data, from the AP */
    memcpy(f + 4, MAC, 6); memcpy(f + 10, SA.aa, 6); memcpy(f + 16, SA.aa, 6);
    memcpy(f + 24, "\xAA\xAA\x03\x00\x00\x00\x88\x8E", 8);
    memcpy(f + 32, e, (size_t)n);
    rxqlen[rxq_tail] = 24 + len;
    rx_push();
}

static void sim_m1(void)
{
    uint8_t f[200];
    int n = ap_msg(&SA, f, KI_VER_AES | KI_PAIRWISE | KI_ACK, SA.anonce, NULL, 0, 0);
    sim_eapol_to_sta(f, n);
    m1_sent++;
}

static void sim_ap_join(void)
{
    uint8_t ev[200];
    uint32_t len = le32t(join_parm), ie = le32t(join_parm + 112);
    int wpa = ie > 12;
    if (len != 116 + ie || join_len != ((len + 7) & ~7u)) join_bad++;
    if (memcmp(join_parm + 4, SIM_BSSID, 6) && join_parm[9] != 2) { /* the open test joins Cafe (bssid ..:02) */ }
    if (wpa && (ie != 12 + 22 + 9 + 28 || memcmp(join_parm + 116 + 12, RSN_OURS, 22) ||
                join_parm[116 + 34] != 221 || join_parm[116 + 43] != 45 || join_parm[116 + 45] != 0xE2)) join_bad++;
    if (opmode_set != 1 || auth_set != ((wpa ? 2 : 0) | 0x100)) join_bad++;
    memset(ev, 0, sizeof(ev));
    p32(ev + 24, (uint32_t)(join_answer ? join_answer : join_ok ? 1 : -2));
    if (join_answer) { memcpy(ev + 28, join_parm, 116); rx_new(1); rx_event(10, ev, 28 + 116, 0); rx_push(); return; }
    memcpy(ev + 28, join_parm, 116);
    rx_new(1); rx_event(10, ev, 28 + 116, 0); rx_push();
    if (!join_ok || !wpa) return;
    memset(&SA, 0, sizeof(SA));
    memcpy(SA.pmk, sim_pmk, 32);
    memcpy(SA.aa, join_parm + 4, 6);
    memcpy(SA.spa, MAC, 6);
    for (len = 0; len < 32; len++) SA.anonce[len] = (uint8_t)(len * 3);
    for (len = 0; len < 16; len++) SA.gtk[len] = (uint8_t)(0xC0 + len);
    sim_m1();
}

static int sim_ap_tx(const uint8_t *p, uint32_t n)
{
    uint32_t dw0, dw1, sz, off, info;
    const uint8_t *f, *e;
    uint8_t m3[300], kd[64];
    int k;
    if (n < 32 + 24 + 8 + 4) { ap_bad++; return XS_OK; }
    dw0 = le32t(p); dw1 = le32t(p + 4);
    sz = dw0 & 0xffff; off = (dw0 >> 16) & 0xff;
    f = p + off;
    if (n % 512 == 0) ap_whole++;
    if ((f[1] & 0x40) && sz + off == n && memcmp(f + 32, "\xAA\xAA\x03\x00\x00\x00\x88\x8E", 8)) {   /* an encrypted data frame */
        memcpy(data_full, p, n < sizeof(data_full) ? n : sizeof(data_full));
        if (data_n < 4) { memcpy(data_tx[data_n], p, n < 200 ? n : 200); data_len[data_n] = n; data_n++; }
        return XS_OK;
    }
    if (off != 32 || sz + 32 != n || (dw1 & 0x1f) != 5 || ((dw1 >> 8) & 0x1f) != 3 || !(dw1 & (1UL << 16)) || le32t(p + 16) != 0x80000000UL) ap_bad++;
    if (f[0] != 0x08 || (f[1] & ~0x40) != 0x01 || memcmp(f + 4, SA.aa, 6) || memcmp(f + 10, MAC, 6) ||
        memcmp(f + 24, "\xAA\xAA\x03\x00\x00\x00\x88\x8E", 8)) { ap_bad++; return XS_OK; }
    e = f + 32;
    info = (uint32_t)((e[5] << 8) | e[6]);
    if ((info & KI_PAIRWISE) && !(info & KI_SECURE)) {          /* message 2 */
        ap_ptk(&SA, e + 17);
        if (!sup_mic_ok(&SA, e, (int)(sz - 32))) {                /* wrong passphrase: M1 again, then give up */
            if (m1_sent < 2) sim_m1();
            else { uint8_t d[8]; memset(d, 0, 8); memcpy(d, SA.aa, 6); rx_new(1); rx_event(12, d, 8, 0); rx_push(); }
            return XS_OK;
        }
        k = ap_gtk_data(&SA, kd, 1);
        k = ap_msg(&SA, m3, KI_VER_AES | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCDATA, SA.anonce, kd, (uint32_t)k, 1);
        sim_eapol_to_sta(m3, k);
    } else if (info & KI_PAIRWISE) {                             /* message 4 */
        if (sup_mic_ok(&SA, e, (int)(sz - 32))) ap_done = 1; else ap_bad++;
    }
    return XS_OK;
}

static void sim_key(int code, const uint8_t *p, uint32_t n)
{
    if (code == 21 && n >= 23 && !memcmp(p, SA.aa, 6) && p[6] == 4 && !memcmp(p + 7, SA.ptk + 32, 16)) sta_key_ok = 1;
    if (code == 20 && n >= 19 && p[0] == 4 && p[1] == 1 && p[2] == 1 && !memcmp(p + 3, SA.gtk, 16)) grp_key_ok = 1;
}

static int run_link(struct zzp_wifi *w, uint8_t *buf)
{
    int n;
    for (n = 0; n < 60; n++) {
        int r = zzp_wifi_rx_poll(w, buf);
        if (w->join_due) { zzp_wifi_join_due(w); continue; }
        if (r != XS_OK && w->link != LINK_SCANNING) break;
    }
    return w->link;
}

static void test_join(struct zzp_wifi *w)
{
    uint8_t *buf = malloc(WIFI_RXBUF), seed[20];
    int st;
    memset(seed, 9, 20);
    zzp_wpa_pmk("correct horse", (const uint8_t *)"HomeNet", 7, sim_pmk);

    /* WPA2-PSK: scan, join, the 4-way handshake, keys into the chip */
    rxq_head = rxq_tail = 0;
    CHECK(zzp_wifi_connect(w, "HomeNet", sim_pmk, seed) == XS_OK && w->link == LINK_SCANNING, "connect did not scan");
    st = run_link(w, buf);
    CHECK(st == LINK_UP, "WPA2 join: link %s (%s)", zzp_wifi_link_name(st), w->link_why ? w->link_why : "");
    CHECK(join_bad == 0, "the join command was malformed (%d)", join_bad);
    CHECK(!memcmp(w->bssid, SIM_BSSID, 6) && w->channel == 11 && le32t(join_parm + 72) == 11, "joined the wrong access point or channel (%d)", w->channel);
    CHECK(ap_done && ap_bad == 0, "the AP did not finish (done %d, bad %d)", ap_done, ap_bad);
    CHECK(w->eapol_in == 2 && w->eapol_out == 2, "EAPOL in %u out %u", (unsigned)w->eapol_in, (unsigned)w->eapol_out);
    CHECK(sta_key_ok && grp_key_ok, "keys into the chip: pairwise %d group %d", sta_key_ok, grp_key_ok);

    /* data: in, as Ethernet; out, encrypted */
    {
        static const uint8_t ip[20] = { 0x45, 0, 0, 20, 0, 1, 0, 0, 64, 1, 0, 0, 192, 168, 50, 1, 192, 168, 50, 36 };
        static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }, router[6] = { 4, 0x42, 0x1A, 0x60, 0x40, 0xA0 };
        static const uint8_t arp[28] = { 0, 1, 8, 0, 6, 4, 0, 1 };
        uint8_t big[1500];
        int i;
        w->deliver = collect;
        got_n = 0;
        sim_data_to_sta(MAC, router, 0x0800, ip, 20, 1);
        run_link(w, buf);
        CHECK(got_n == 1 && got_len == 14 + 20 && !memcmp(got_eth, MAC, 6) && !memcmp(got_eth + 6, router, 6) &&
              got_eth[12] == 8 && got_eth[13] == 0 && !memcmp(got_eth + 14, ip, 20), "an encrypted IP frame in: n %d len %u", got_n, (unsigned)got_len);
        sim_data_to_sta(bc, router, 0x0806, arp, 28, 0);
        sim_data_to_sta(bc, MAC, 0x0806, arp, 28, 0);         /* our own broadcast, back from the AP */
        run_link(w, buf);
        CHECK(got_n == 2 && got_len == 14 + 28 && got_eth[13] == 6, "broadcast ARP in, own echo dropped: n %d", got_n);
        sim_data_to_sta(MAC, router, 0x0800, ip, 20, 2);           /* left encrypted: CCMP in software */
        sim_data_to_sta(bc, router, 0x0806, arp, 28, 2);           /* the same with the group key */
        run_link(w, buf);
        CHECK(got_n == 4 && got_len == 14 + 28 && w->rx_swdec == 2 && w->rx_badmic == 0, "software-decrypted frames: n %d, swdec %u, bad %u",
              got_n, (unsigned)w->rx_swdec, (unsigned)w->rx_badmic);
        /* bursts: many frames in one transfer, longer than the read buffer (the A1200, 2026-12-16) */
        {
            static const uint16_t size[] = { 1500, 1480, 60, 360, 1372, 900 };
            uint32_t bad0 = w->rx_bad, lost0 = w->events_lost, ev0 = w->rx_events;
            int c, z, want = got_n;
            for (i = 0; i < 1500; i++) big[i] = (uint8_t)(i * 5);
            for (z = 0; z < 6; z++)
                for (c = 1; c <= 17; c++) {
                    uint8_t *t = rx_new(0), *p = t;
                    for (i = 0; i < c; i++) {
                        uint32_t len = 24 + 8 + 8 + size[z] + 8;
                        memset(p, 0, 24 + 32 + 24);
                        p32(p, len | (4UL << 16));              /* with 32 bytes of PHY status */
                        if (!i) p32(p + 8, (uint32_t)c << 16);
                        p[24 + 32] = 0x08; p[24 + 32 + 1] = 0x42;
                        memcpy(p + 60, MAC, 6); memcpy(p + 66, SA.aa, 6); memcpy(p + 72, router, 6);
                        memcpy(p + 80, "\x07\x00\x00\x20\x00\x00\x00\x00\xAA\xAA\x03\x00\x00\x00\x08\x00", 16);
                        big[0] = (uint8_t)i;
                        memcpy(p + 96, big, size[z]);
                        rxqlen[rxq_tail] = (uint32_t)(p - t) + 56 + len;
                        if (i + 1 < c || (c & 1)) rxqlen[rxq_tail] = (uint32_t)(p - t) + ((56 + len + 127) & ~127UL);
                        p += (56 + len + 127) & ~127UL;
                    }
                    rx_push();
                    sim_data_to_sta(MAC, router, 0x0800, ip, 20, 1);    /* and the next transfer is whole */
                    run_link(w, buf);
                    run_link(w, buf);                   /* (the first stops at 'nothing yet') */
                    want += c + 1;
                    CHECK(got_n == want && got_len == 34 && !memcmp(got_eth + 14, ip, 20), "a burst of %d frames of %d: %d missing", c, size[z], want - got_n);
                    want = got_n;
                }
            CHECK(w->rx_bad == bad0 && w->events_lost == lost0 && w->rx_events == ev0, "bursts: %u bad, %u events lost, %u made up",
                  (unsigned)(w->rx_bad - bad0), (unsigned)(w->events_lost - lost0), (unsigned)(w->rx_events - ev0));
        }
        data_n = 0;
        for (i = 0; i < 1500; i++) big[i] = (uint8_t)i;
        CHECK(zzp_wifi_send(w, router, 0x0800, ip, 20) == XS_OK && zzp_wifi_send(w, bc, 0x0806, arp, 28) == XS_OK, "send");
        CHECK(zzp_wifi_send(w, router, 0x0800, big, 1500) == XS_OK, "a full-size frame");
        CHECK(data_n == 3, "%d data frames went out", data_n);
        if (data_n == 3) {
            const uint8_t *d0 = data_tx[0], *f0 = d0 + 32, *f1 = data_tx[1] + 32;
            uint32_t dw1 = le32t(d0 + 4);
            CHECK(f0[0] == 0x08 && f0[1] == 0x41 && !memcmp(f0 + 4, SA.aa, 6) && !memcmp(f0 + 10, MAC, 6) && !memcmp(f0 + 16, router, 6),
                  "data header wrong (QoS data gets lost: it must be plain data, %02X)", f0[0]);
            CHECK((dw1 >> 16) & 1, "descriptor: the not-QoS bit is missing");
            CHECK(((dw1 >> 22) & 3) == 0 && !(le32t(d0 + 8) & 0x80) && (dw1 & 0x1f) == 5, "descriptor: chip AES %lu, BMC, mac id", (unsigned long)((dw1 >> 22) & 3));
            CHECK(f0[24] == 1 && f0[25] == 0 && f0[26] == 0 && f0[27] == 0x20 && f1[24] == 2 && !memcmp(f1 + 16, bc, 6),
                  "CCMP packet numbers %d %d, ext IV %02X", f0[24], f1[24], f0[27]);
            {   /* sealed in software: the AP's own key opens it */
                uint8_t plain[40];
                int ok = zzp_ccmp_decrypt(SA.ptk + 32, f0, 24, 1, f0 + 32, 8 + 20 + 8, plain);
                CHECK(ok && !memcmp(plain, "\xAA\xAA\x03\x00\x00\x00\x08\x00", 8) && !memcmp(plain + 8, ip, 20) &&
                      data_len[0] == 32 + 24 + 8 + 8 + 20 + 8, "payload, MIC or length wrong (%u, mic %d)", (unsigned)data_len[0], ok);
            }
            CHECK(data_len[2] == 32 + 24 + 8 + 8 + 1500 + 8, "full-size length %u", (unsigned)data_len[2]);
        }
        {   /* every length: never a transfer of whole 512-byte packets */
            int n, bad = 0;
            ap_whole = 0;
            for (n = 1; n <= 1500; n++) {
                data_n = 0;
                if (zzp_wifi_send(w, router, 0x0800, big, (uint32_t)n) != XS_OK || data_n != 1) bad++;
                else if (((le32t(data_tx[0]) >> 16) & 0xff) != 32) bad++;       /* (moved by 8, the frame is lost) */
                else if (data_len[0] != (uint32_t)(80 + n) && data_len[0] != (uint32_t)(88 + n)) bad++;
            }
            CHECK(!bad && !ap_whole, "1500 lengths: %d not sent right, %d of whole packets", bad, ap_whole);
        }
        {   /* a padded frame opens with the AP's key: the payload, then zeros */
            uint8_t plain[460];
            const uint8_t *f0 = data_full + 32;
            uint64_t pn;
            data_n = 0;
            zzp_wifi_send(w, router, 0x0800, big, 432);
            pn = (uint64_t)f0[24] | ((uint64_t)f0[25] << 8) | ((uint64_t)f0[28] << 16);
            CHECK(data_len[0] == 520 && zzp_ccmp_decrypt(SA.ptk + 32, f0, 24, pn, f0 + 32, 8 + 432 + 8 + 8, plain) &&
                  !memcmp(plain + 8, big, 432) && !memcmp(plain + 8 + 432, "\0\0\0\0\0\0\0", 8), "the padded frame: %u bytes", (unsigned)data_len[0]);
        }
        CHECK(zzp_wifi_send(w, router, 0x0800, big, 1601) == XS_BADPARAM, "an oversized frame was taken");
        w->deliver = NULL;
    }

    /* the wrong passphrase: the AP sends message 1 again, then drops us */
    rxq_head = rxq_tail = 0; ap_done = 0; m1_sent = 0;
    {
        uint8_t bad[32];
        zzp_wpa_pmk("wrong horse", (const uint8_t *)"HomeNet", 7, bad);
        zzp_wpa_pmk("correct horse", (const uint8_t *)"HomeNet", 7, sim_pmk);
        zzp_wifi_connect(w, "HomeNet", bad, seed);
    }
    st = run_link(w, buf);
    CHECK(st == LINK_FAILED && w->link_why && strstr(w->link_why, "passphrase"), "wrong passphrase: %s (%s)", zzp_wifi_link_name(st), w->link_why ? w->link_why : "");
    CHECK(!ap_done && m1_sent == 2, "wrong passphrase: done %d, M1 sent %d", ap_done, m1_sent);

    /* an open network: no keys */
    rxq_head = rxq_tail = 0; sta_key_ok = grp_key_ok = 0;
    zzp_wifi_connect(w, "Cafe", NULL, seed);
    st = run_link(w, buf);
    CHECK(st == LINK_UP && !sta_key_ok && join_bad == 0, "open join: %s (%s)", zzp_wifi_link_name(st), w->link_why ? w->link_why : "");

    /* no beacon on that channel: noted, and the next try still joins (nothing else to pick) */
    rxq_head = rxq_tail = 0; join_answer = -3;
    zzp_wifi_connect(w, "HomeNet", sim_pmk, seed);
    st = run_link(w, buf);
    CHECK(st == LINK_FAILED && strstr(w->link_why, "no beacon") && w->navoid == 1 && w->avoid[0][6] == 11,
          "no beacon: %s (%d noted)", w->link_why ? w->link_why : "", w->navoid);
    join_answer = 0; rxq_head = rxq_tail = 0; ap_done = 0; m1_sent = 0;
    zzp_wifi_connect(w, "HomeNet", sim_pmk, seed);
    st = run_link(w, buf);
    CHECK(st == LINK_UP && ap_done, "after no beacon: %s (%s)", zzp_wifi_link_name(st), w->link_why ? w->link_why : "");

    /* refused, not there, WPA2 asked of an open network, WEP */
    rxq_head = rxq_tail = 0; join_ok = 0;
    zzp_wifi_connect(w, "HomeNet", sim_pmk, seed);
    st = run_link(w, buf);
    CHECK(st == LINK_FAILED && strstr(w->link_why, "association"), "refused: %s", w->link_why ? w->link_why : "");
    join_ok = 1;
    rxq_head = rxq_tail = 0;
    zzp_wifi_connect(w, "Nowhere", sim_pmk, seed);
    st = run_link(w, buf);
    CHECK(st == LINK_FAILED && strstr(w->link_why, "not found"), "not found: %s", w->link_why ? w->link_why : "");
    rxq_head = rxq_tail = 0;
    zzp_wifi_connect(w, "Cafe", sim_pmk, seed);
    st = run_link(w, buf);
    CHECK(st == LINK_FAILED && strstr(w->link_why, "open"), "open asked for WPA2: %s", w->link_why ? w->link_why : "");
    rxq_head = rxq_tail = 0;
    zzp_wifi_connect(w, "OldRouter", sim_pmk, seed);
    st = run_link(w, buf);
    CHECK(st == LINK_FAILED && strstr(w->link_why, "WEP"), "WEP: %s", w->link_why ? w->link_why : "");
    zzp_wifi_disconnect(w);
    CHECK(w->link == LINK_DOWN && !w->want_ssid[0], "disconnect");
    rxq_head = rxq_tail = 0;
    free(buf);
}

/* the DHCP request kept while not joined, and how soon a dropped connection is tried again */
static void test_boot(void)
{
    uint8_t p[300];
    memset(p, 0, sizeof(p));
    p[0] = 0x45; p[9] = 17; p[21] = 68; p[23] = 67;
    CHECK(zzp_wifi_is_dhcp(0x0800, p, 300), "a DHCP request was not seen");
    CHECK(!zzp_wifi_is_dhcp(0x0806, p, 300), "ARP taken for DHCP");
    CHECK(!zzp_wifi_is_dhcp(0x0800, p, 27), "a short packet taken for DHCP");
    p[7] = 1; CHECK(!zzp_wifi_is_dhcp(0x0800, p, 300), "a later fragment taken for DHCP"); p[7] = 0;
    p[9] = 6; CHECK(!zzp_wifi_is_dhcp(0x0800, p, 300), "TCP taken for DHCP"); p[9] = 17;
    p[21] = 67; p[23] = 68; CHECK(!zzp_wifi_is_dhcp(0x0800, p, 300), "a DHCP answer taken for a request");
    p[21] = 0; p[23] = 0; p[0] = 0x46; p[25] = 68; p[27] = 67;
    CHECK(zzp_wifi_is_dhcp(0x0800, p, 300), "a DHCP request behind IP options was not seen");
    p[0] = 0x4f; CHECK(!zzp_wifi_is_dhcp(0x0800, p, 40), "a header longer than the packet was read");
    CHECK(zzp_wifi_retry_ticks(LINK_DOWN, 1) == 100 && zzp_wifi_retry_ticks(LINK_DOWN, 3) == 100, "the first drops wait too long");
    CHECK(zzp_wifi_retry_ticks(LINK_DOWN, 4) == 1500, "a network that keeps dropping us is tried all the time");
    CHECK(zzp_wifi_retry_ticks(LINK_FAILED, 1) == 1500, "a failed join is tried again at once");
}

static void test_handshake(void)
{
    struct zzp_aes ae;
    struct zzp_wpa s;
    struct ap a;
    uint8_t blk[16], wrapped[24], back[16], f[600], r[600], kd[64], seed[20], prf[64];
    int n, m, i;
    static const uint8_t k16[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
    static const uint8_t pt[16] = { 0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff };
    uint8_t key20[20];

    /* FIPS 197 C.1, RFC 3394 4.1, IEEE 802.11i H.3 (PRF test 1) */
    zzp_aes_key(&ae, k16);
    zzp_aes_enc(&ae, pt, blk);
    CHECK(hex_is(blk, 16, "69c4e0d86a7b0430d8cdb78070b4c55a"), "AES-128 encrypt");
    zzp_aes_dec(&ae, blk, back);
    CHECK(!memcmp(back, pt, 16), "AES-128 decrypt");
    zzp_aes_wrap(k16, pt, 16, wrapped);
    CHECK(hex_is(wrapped, 24, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5"), "AES key wrap");
    CHECK(zzp_aes_unwrap(k16, wrapped, 24, back) && !memcmp(back, pt, 16), "AES key unwrap");
    wrapped[3] ^= 1;
    CHECK(!zzp_aes_unwrap(k16, wrapped, 24, back), "a damaged wrap was taken");
    memset(key20, 0x0b, 20);
    zzp_prf(key20, 20, "prefix", (const uint8_t *)"Hi There", 8, prf, 64);
    CHECK(hex_is(prf, 64, "bcd4c650b30b9684951829e0d75f9d54b862175ed9f00606e17d8da35402ffee75df78c3d31e0f889f012120c0862beb67753e7439ae242edb8373698356cf5a"), "PRF-512");

    /* CCMP: the IEEE 802.11 Annex M test vector */
    {
        static const uint8_t tk[16] = { 0xc9,0x7c,0x1f,0x67,0xce,0x37,0x11,0x85,0x51,0x4a,0x8a,0x19,0xf2,0xbd,0xd5,0x2f };
        static const uint8_t hdr[24] = { 0x08,0x48,0xc3,0x2c,0x0f,0xd2,0xe1,0x28,0xa5,0x7c,0x50,0x30,0xf1,0x84,0x44,0x08,
                                         0xab,0xae,0xa5,0xb8,0xfc,0xba,0x80,0x33 };
        static const uint8_t pt[20] = { 0xf8,0xba,0x1a,0x55,0xd0,0x2f,0x85,0xae,0x96,0x7b,0xb6,0x2f,0xb6,0xcd,0xa8,0xeb,0x7e,0x78,0xa0,0x50 };
        uint8_t ct[28], back[20];
        zzp_ccmp_encrypt(tk, hdr, 24, 0xB5039776E70CULL, pt, 20, ct);
        CHECK(hex_is(ct, 28, "f3d0a2fe9a3dbf2342a643e43246e80c3c04d0197845ce0b16f97623"), "CCMP encrypt (802.11 Annex M)");
        CHECK(zzp_ccmp_decrypt(tk, hdr, 24, 0xB5039776E70CULL, ct, 28, back) && !memcmp(back, pt, 20), "CCMP decrypt");
        ct[3] ^= 1;
        CHECK(!zzp_ccmp_decrypt(tk, hdr, 24, 0xB5039776E70CULL, ct, 28, back), "a damaged CCMP frame passed");
    }

    /* the 4-way handshake, nonces fixed so the PTK can be checked against Python's */
    memset(&a, 0, sizeof(a));
    zzp_wpa_pmk("password", (const uint8_t *)"IEEE", 4, a.pmk);
    memcpy(a.aa, "\x02\x00\x00\x00\x00\x01", 6);
    memcpy(a.spa, "\x1c\xbd\xb9\x00\x00\x01", 6);
    for (i = 0; i < 32; i++) a.anonce[i] = (uint8_t)i;
    for (i = 0; i < 16; i++) a.gtk[i] = (uint8_t)(0xA0 + i);
    memset(seed, 7, 20);
    zzp_wpa_start(&s, a.pmk, a.aa, a.spa, RSN_OURS, sizeof(RSN_OURS), seed);
    for (i = 0; i < 32; i++) s.snonce[i] = (uint8_t)(100 + i);
    n = ap_msg(&a, f, KI_VER_AES | KI_PAIRWISE | KI_ACK, a.anonce, NULL, 0, 0);
    m = zzp_wpa_rx(&s, f, (uint32_t)n, r, sizeof(r));
    CHECK(m > 0 && s.state == WPA_GOT_M1, "no message 2 (state %d, %s)", s.state, s.why ? s.why : "");
    CHECK(hex_is(s.ptk, 48, "4a4e422777a80aa0b1457a19de3d936f0d08db9182e86940528635d3147e8c8d219b3bc55913de8ff03d73eb1bc94166"), "PTK differs from Python's");
    ap_ptk(&a, r + 17);
    CHECK(m > 0 && sup_mic_ok(&a, r, m), "message 2's MIC is wrong");
    CHECK(m == 4 + 95 + 22 && !memcmp(r + 4 + 95, RSN_OURS, 22) && r[4 + 94] == 22, "message 2 does not carry our RSN element");
    CHECK(((r[5] << 8) | r[6]) == (KI_VER_AES | KI_PAIRWISE | KI_MIC), "message 2 key info %04X", (r[5] << 8) | r[6]);
    n = ap_gtk_data(&a, kd, 1);
    n = ap_msg(&a, f, KI_VER_AES | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCDATA, a.anonce, kd, (uint32_t)n, 1);
    m = zzp_wpa_rx(&s, f, (uint32_t)n, r, sizeof(r));
    CHECK(m == 4 + 95 && s.state == WPA_DONE, "no message 4 (state %d, %s)", s.state, s.why ? s.why : "");
    CHECK(m > 0 && sup_mic_ok(&a, r, m) && ((r[5] << 8) | r[6]) == (KI_VER_AES | KI_PAIRWISE | KI_MIC | KI_SECURE), "message 4 wrong");
    CHECK(s.gtk_len == 16 && s.gtk_id == 1 && !memcmp(s.gtk, a.gtk, 16), "the group key was not found");
    /* the same message 3 again (a replay) is ignored */
    s.state = WPA_DONE;
    CHECK(zzp_wpa_rx(&s, f, (uint32_t)n, r, sizeof(r)) == 0 && s.replays == 1, "a replay was answered");
    /* a group rekey */
    for (i = 0; i < 16; i++) a.gtk[i] = (uint8_t)(0xB0 + i);
    n = ap_gtk_data(&a, kd, 2);
    n = ap_msg(&a, f, KI_VER_AES | KI_ACK | KI_MIC | KI_SECURE | KI_ENCDATA, NULL, kd, (uint32_t)n, 1);
    m = zzp_wpa_rx(&s, f, (uint32_t)n, r, sizeof(r));
    CHECK(m == 4 + 95 && s.state == WPA_REKEYED && s.gtk_id == 2 && !memcmp(s.gtk, a.gtk, 16), "group rekey (state %d)", s.state);
    CHECK(m > 0 && sup_mic_ok(&a, r, m) && ((r[5] << 8) | r[6]) == (KI_VER_AES | KI_MIC | KI_SECURE), "group message 2 wrong");

    /* the wrong passphrase: message 3's MIC does not match, nothing is installed */
    memset(&a.replay, 0, 8);
    zzp_wpa_pmk("wrongpassword", (const uint8_t *)"IEEE", 4, prf);
    zzp_wpa_start(&s, prf, a.aa, a.spa, RSN_OURS, sizeof(RSN_OURS), seed);
    n = ap_msg(&a, f, KI_VER_AES | KI_PAIRWISE | KI_ACK, a.anonce, NULL, 0, 0);
    m = zzp_wpa_rx(&s, f, (uint32_t)n, r, sizeof(r));
    ap_ptk(&a, r + 17);
    CHECK(m > 0 && !sup_mic_ok(&a, r, m), "a wrong passphrase gave a right MIC");
    n = ap_gtk_data(&a, kd, 1);
    n = ap_msg(&a, f, KI_VER_AES | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCDATA, a.anonce, kd, (uint32_t)n, 1);
    m = zzp_wpa_rx(&s, f, (uint32_t)n, r, sizeof(r));
    CHECK(m == 0 && s.state == WPA_GOT_M1 && s.bad_mic == 1 && s.why && strstr(s.why, "passphrase"), "wrong passphrase: %d %d", m, s.state);
}

int main(void)
{
    struct zzp_bus b;
    struct zzp_wifi w;
    uint32_t fwlen;
    uint8_t *fw = fw_make(&fwlen);
    int st, cut;

    test_wpa();
    test_handshake();

    /* the whole of milestone 1, each chip cut */
    for (cut = 1; cut <= 3; cut++) {
        chip_reset(cut);
        bus_make(&b);
        st = zzp_wifi_init(&w, &b, 0, fw, fwlen);
        CHECK(st == WIFI_RUNNING, "cut %d: state %d, step '%s', err %d, TCR %04X", cut, st, w.step, w.err, w.tcr);
        CHECK(w.cut == cut, "cut %d read as %d", cut, w.cut);
        CHECK(w.mac_ok && !memcmp(w.mac, MAC, 6), "MAC %02X:%02X:%02X:%02X:%02X:%02X", w.mac[0], w.mac[1], w.mac[2], w.mac[3], w.mac[4], w.mac[5]);
        CHECK(w.efuse[0] == 0x29 && w.efuse[7] == 0x30 && w.efuse[0x10] == 0xff && w.efuse[0x34] == 0x52 && w.efuse[0x35] == 0x99
              && w.efuse[0x30] == 0xff, "eFuse map wrong");
        CHECK(w.fw_version == 0x11ec, "version %04X", w.fw_version);
        CHECK(C.memlen[0] == IMEM && !memcmp(C.mem[0], fw + R8712_FWHDR + R8712_FWPRIV, IMEM), "IMEM arrived wrong (%u)", C.memlen[0]);
        CHECK(C.memlen[1] == SRAM && !memcmp(C.mem[1], fw + R8712_FWHDR + R8712_FWPRIV + IMEM, SRAM), "EMEM arrived wrong (%u)", C.memlen[1]);
        CHECK(C.memlen[2] == R8712_FWPRIV && C.mem[2][2] == 0x12 && C.mem[2][6] == 0x12 && C.mem[2][7] == 4
              && C.mem[2][14] == 1 && C.mem[2][25] == 1 && C.mem[2][0] == 0, "fw_priv wrong");
        CHECK(C.efuse_writes == 0, "the eFuse was written %d times", C.efuse_writes);
        CHECK(C.bad_out == 0, "%d bulk transfers went wrong", C.bad_out);
        CHECK(C.max_piece <= 16384, "a bulk piece of %d bytes", C.max_piece);
        CHECK(C.odd_piece == 0, "%d short packets in the middle of a piece", C.odd_piece);
        CHECK(C.reg[0x40] == 0xFC && C.reg[0x41] == 0x37, "power-on did not run (CR %02X %02X)", C.reg[0x40], C.reg[0x41]);
        if (cut == 2) printf("wifitest: %u register operations, %d bulk transfers, %d waits for a running chip\n",
                             (unsigned)w.regops, C.bulk_pieces, C.delays);
    }

    /* milestone 2: a scan (the chip is running from the last loop) */
    {
        uint8_t *buf = malloc(WIFI_RXBUF);
        char sec[40];
        int k, r, n = 0;
        const struct zzp_bss *b1 = NULL, *b2 = NULL, *b3 = NULL, *b4 = NULL, *b5 = NULL, *b6 = NULL;
        CHECK(zzp_wifi_rx_poll(&w, buf) == XS_NAK, "a poll with nothing waiting did not say so");
        CHECK(zzp_wifi_scan_start(&w) == XS_OK && w.scanning, "the scan did not start (%d)", w.err);
        CHECK(h2c_bad == 0 && last_h2c_code == 18, "the survey command was malformed (%d bad, code %d)", h2c_bad, last_h2c_code);
        CHECK(last_survey[0] == 1 && last_survey[4] == 48 && last_survey[8] == 0, "survey parameters wrong");
        while ((r = zzp_wifi_rx_poll(&w, buf)) == XS_OK && n < 50) n++;
        CHECK(r == XS_NAK, "polling ended with %d", r);
        CHECK(polls_bad == 0, "%d polls were not XF_POLL bulk IN of whole packets", polls_bad);
        CHECK(!w.scanning && w.scan_done, "the scan did not finish");
        CHECK(w.rx_frames == 1, "%u frames (1 expected)", (unsigned)w.rx_frames);
        CHECK(w.rx_bad == 1, "%u bad (1 expected: the long event)", (unsigned)w.rx_bad);
        CHECK(w.events_lost == 1, "%u events lost (1 expected: the long one)", (unsigned)w.events_lost);
        CHECK(w.nbss == 7, "%d networks (7 expected)", w.nbss);
        for (k = 0; k < w.nbss; k++) {
            const struct zzp_bss *b = &w.bss[k];
            if (b->bssid[5] == 1) b1 = b;
            if (b->bssid[5] == 2) b2 = b;
            if (b->bssid[5] == 3) b3 = b;
            if (b->bssid[5] == 4) b4 = b;
            if (b->bssid[5] == 5) b5 = b;
            if (b->bssid[5] == 6) b6 = b;
        }
        CHECK(b1 && !strcmp(b1->ssid, "HomeNet") && b1->channel == 11 && b1->signal == 80, "HomeNet wrong (channel %d)", b1 ? b1->channel : -1);
        if (b1) { zzp_wifi_sec_text(b1->sec, sec); CHECK(!strcmp(sec, "WPA2-PSK") && (b1->sec & WSEC_CCMP), "HomeNet: %s", sec); }
        if (b2) { zzp_wifi_sec_text(b2->sec, sec); CHECK(!strcmp(sec, "open") && b2->channel == 1, "Cafe: %s ch %d", sec, b2->channel); }
        if (b3) { zzp_wifi_sec_text(b3->sec, sec); CHECK(!strcmp(sec, "WPA2/WPA3") && b3->ssid[0] == 0, "hidden: %s '%s'", sec, b3->ssid); }
        if (b4) { zzp_wifi_sec_text(b4->sec, sec); CHECK(!strcmp(sec, "WEP") && b4->channel == 6 && b4->signal == 100, "OldRouter: %s ch %d sig %d", sec, b4->channel, b4->signal); }
        if (b5) { zzp_wifi_sec_text(b5->sec, sec); CHECK(!strcmp(sec, "WPA2-Enterprise"), "Corp: %s", sec); }
        if (b6) { zzp_wifi_sec_text(b6->sec, sec); CHECK(!strcmp(sec, "WPA-PSK (TKIP only)"), "Legacy: %s", sec); }
        CHECK(b1 && b2 && b3 && b4 && b5 && b6, "a network is missing");
        /* garbage must not crash or add networks */
        {
            int before = w.nbss;
            uint32_t i;
            w.scanning = 1;
            for (i = 0; i < WIFI_RXBUF; i++) buf[i] = (uint8_t)(i * 31 + 7);
            for (i = 0; i < 300; i += 7) zzp_wifi_rx(&w, buf, i);
            p32(buf + 4, 0x1ff);
            zzp_wifi_rx(&w, buf, WIFI_RXBUF);
            zzp_wifi_rx(&w, buf, 30);
            CHECK(w.nbss <= WIFI_MAXBSS && w.nbss >= before, "garbage changed the list badly");
            w.scanning = 0;
        }
        /* a second command gets the next sequence number */
        CHECK(zzp_wifi_scan_start(&w) == XS_OK && h2c_bad == 0 && h2c_count == 2, "second command: %d bad", h2c_bad);
        free(buf);
        rxq_head = rxq_tail = 0;
    }
    test_join(&w);
    test_boot();

    /* no firmware file: the MAC still shows */
    chip_reset(2);
    bus_make(&b);
    st = zzp_wifi_init(&w, &b, 0, NULL, 0);
    CHECK(st == WIFI_MAC && w.mac_ok && C.bulk_pieces == 0, "without firmware: state %d", st);

    /* a damaged firmware file is not sent */
    CHECK(zzp_wifi_fw_check(fw, fwlen) == NULL, "the good image was refused: %s", zzp_wifi_fw_check(fw, fwlen));
    CHECK(zzp_wifi_fw_check(fw, fwlen - 1) != NULL, "a short image was taken");
    fw[0] ^= 1;
    CHECK(zzp_wifi_fw_check(fw, fwlen) != NULL, "a wrong signature was taken");
    chip_reset(2);
    bus_make(&b);
    st = zzp_wifi_init(&w, &b, 0, fw, fwlen);
    CHECK(st == WIFI_MAC && C.bulk_pieces == 0, "a bad image was sent: state %d", st);
    fw[0] ^= 1;

    /* the firmware never says ready */
    chip_reset(2);
    C.fwrdy_after = -1;
    bus_make(&b);
    st = zzp_wifi_init(&w, &b, 0, fw, fwlen);
    CHECK(st == WIFI_FAILED && w.step && strstr(w.step, "ready"), "never ready: state %d, step '%s'", st, w.step);

    /* autoload failed: no MAC, nothing sent */
    chip_reset(2);
    C.reg[0x0A] = 0;
    bus_make(&b);
    st = zzp_wifi_init(&w, &b, 0, fw, fwlen);
    CHECK(st == WIFI_NONE && !w.mac_ok && C.bulk_pieces == 0, "autoload failed: state %d", st);

    /* the device stops answering part-way */
    chip_reset(2);
    C.fail_ctrl_after = 50;
    bus_make(&b);
    st = zzp_wifi_init(&w, &b, 0, fw, fwlen);
    CHECK(st == WIFI_NONE && w.err == XS_STALL, "stalls: state %d, err %d", st, w.err);

    /* an empty eFuse */
    chip_reset(2);
    memset(C.efuse, 0xff, sizeof(C.efuse));
    bus_make(&b);
    st = zzp_wifi_init(&w, &b, 0, fw, fwlen);
    CHECK(st == WIFI_NONE && !w.mac_ok && strstr(w.step, "no MAC"), "empty eFuse: state %d, step '%s'", st, w.step);

    /* other devices are left alone */
    bus_make(&b);
    b.dev[0].pid = 0x3304;
    CHECK(zzp_wifi_find(&b.dev[0]) < 0, "an unknown device was taken");

    free(fw);
    if (fails) { printf("wifitest: %d FAILED\n", fails); return 1; }
    printf("wifitest: all passed\n");
    return 0;
}
