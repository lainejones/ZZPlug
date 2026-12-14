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

#define RXQ 16
static uint8_t rxq[RXQ][WIFI_RXBUF];
static uint32_t rxqlen[RXQ];
static int rxq_head, rxq_tail;
static uint8_t evt_seq;
static int h2c_count, h2c_bad, last_h2c_code, polls, polls_bad;
static uint8_t last_survey[48];

static void p32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* a transfer that starts with an event RX descriptor; events are added after it */
static uint8_t *rx_new(int events)
{
    uint8_t *t = rxq[rxq_tail];
    memset(t, 0, WIFI_RXBUF);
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

static const uint8_t RSN_PSK[] = { 48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0 };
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
    n = bss_make(b, M1, "HomeNet", 6, 60, 1, RSN_PSK, sizeof(RSN_PSK));
    n2 = bss_make(b2, M2, "Cafe", 1, 40, 0, DS6, 0);
    rx_event(8, b, n, 1);
    rx_event(8, b2, n2, 0);
    rx_push();
    rx_new(1); n = bss_make(b, M3, "", 11, 30, 1, RSN_MIXED, sizeof(RSN_MIXED)); rx_event(8, b, n, 0); rx_push();
    rx_new(1); n = bss_make(b, M4, "OldRouter", 0, 120, 1, DS6, sizeof(DS6)); rx_event(8, b, n, 0); rx_push();
    rx_new(1); n = bss_make(b, M5, "Corp", 1, 55, 1, RSN_EAP, sizeof(RSN_EAP)); rx_event(8, b, n, 0); rx_push();
    rx_new(1); n = bss_make(b, M6, "Legacy", 3, 20, 1, WPA_TKIP, sizeof(WPA_TKIP)); rx_event(8, b, n, 0); rx_push();
    /* the first one again, stronger; a broken element must not hurt */
    rx_new(1); n = bss_make(b, M1, "HomeNet", 6, 80, 1, RSN_PSK, sizeof(RSN_PSK)); rx_event(8, b, n, 0); rx_push();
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
    return XS_OK;
}

static int rx_out(struct zzp_xfer *x)
{
    polls++;
    if (!(x->flags & XF_POLL) || x->len % 512 || x->len < 9100 || x->ep != 3) polls_bad++;
    if (rxq_head == rxq_tail) { x->actual = 0; return XS_NAK; }
    memcpy(x->data, rxq[rxq_head], rxqlen[rxq_head]);
    x->actual = rxqlen[rxq_head];
    rxq_head = (rxq_head + 1) % RXQ;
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

static struct zzp_transport T = { NULL, "SIM", NULL, 0, 0, sim_xfer, sim_root, sim_root, sim_delay, NULL, NULL, NULL, NULL };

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

int main(void)
{
    struct zzp_bus b;
    struct zzp_wifi w;
    uint32_t fwlen;
    uint8_t *fw = fw_make(&fwlen);
    int st, cut;

    test_wpa();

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
        CHECK(b1 && !strcmp(b1->ssid, "HomeNet") && b1->channel == 6 && b1->signal == 80, "HomeNet wrong");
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
