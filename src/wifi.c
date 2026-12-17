/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifi.c - Realtek RTL8712-family USB WiFi (RTL8188SU/8191SU/8192SU), the
 * chip in the D-Link DWA-131 rev A1. Milestone 1: power-on, the MAC
 * address from the eFuse, and Realtek's firmware started. Milestone 2:
 * commands to the firmware (H2C), its events (C2H, on the bulk IN endpoint)
 * and a scan for networks. The sequences follow Linux's r8712u
 * (drivers/staging/rtl8712: usb_intf.c, usb_halinit.c, hal_init.c,
 * rtl8712_efuse.c, rtl8712_cmd.c, rtl8712_recv.c), the only documentation
 * there is.
 *
 * The chip's registers are reached with vendor control request 0x05 (IN to
 * read, OUT to write, 1/2/4 bytes little-endian, wValue = the address's low
 * 16 bits). The firmware goes in through the VO queue's bulk OUT endpoint,
 * each piece behind a 32-byte TX descriptor.
 *
 * The eFuse is only ever read here. Nothing in ZZPlug writes it: a write
 * burns fuses for good.
 */
#include <string.h>
#include <stdlib.h>
#include "wifi.h"
#include "usbdefs.h"

#define DEV(w) (&(w)->b->dev[(w)->dev])

/* adapters with this chip (r8712u's list has many more; these are known to
 * have 4 endpoints or were seen) */
static const struct { uint16_t vid, pid; const char *name; } known[] = {
    { 0x07D1, 0x3303, "D-Link DWA-131 rev A1" },
    { 0x07D1, 0x3302, "D-Link DWA-130 rev C" },
    { 0x07D1, 0x3300, "D-Link DWA-130 rev C" },
    { 0x0BDA, 0x8171, "Realtek RTL8188SU" },
    { 0x0BDA, 0x8172, "Realtek RTL8191SU" },
    { 0x0BDA, 0x8173, "Realtek RTL8192SU" },
    { 0x0BDA, 0x8174, "Realtek RTL8192SU" },
    { 0x0BDA, 0x8712, "Realtek RTL8712" },
    { 0x0BDA, 0x8713, "Realtek RTL8712" },
};

const char *zzp_wifi_name(const struct zzp_dev *d)
{
    unsigned i;
    for (i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (d->vid == known[i].vid && d->pid == known[i].pid) return known[i].name;
    return NULL;
}

int zzp_wifi_find(const struct zzp_dev *d)
{
    int i;
    if (!zzp_wifi_name(d)) return -1;
    for (i = 0; i < d->nif; i++)
        if (d->ifs[i].cls == CLASS_VENDOR && d->ifs[i].nep >= 2) return i;
    return -1;
}

/* ---- registers ------------------------------------------------------------ */

int zzp_wifi_read(struct zzp_wifi *w, uint32_t reg, int size, uint32_t *val)
{
    uint8_t buf[4] = { 0, 0, 0, 0 };
    uint32_t got = 0;
    int r = zzp_control(w->b, DEV(w), 0xC0, 0x05, (uint16_t)(reg & 0xffff), 0, buf, (uint16_t)size, &got);
    w->regops++;
    if (r == XS_OK && got != (uint32_t)size) r = XS_ERROR;
    if (r != XS_OK) { w->err = r; *val = 0; return r; }
    *val = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
    return XS_OK;
}

int zzp_wifi_write(struct zzp_wifi *w, uint32_t reg, int size, uint32_t val)
{
    uint8_t buf[4];
    int r;
    buf[0] = (uint8_t)val; buf[1] = (uint8_t)(val >> 8); buf[2] = (uint8_t)(val >> 16); buf[3] = (uint8_t)(val >> 24);
    r = zzp_control(w->b, DEV(w), 0x40, 0x05, (uint16_t)(reg & 0xffff), 0, buf, (uint16_t)size, NULL);
    w->regops++;
    if (r != XS_OK) w->err = r;
    return r;
}

/* the 8-bit forms the sequences are written in; a failure is remembered in
 * w->err and checked after each sequence */
static uint8_t rd8(struct zzp_wifi *w, uint32_t reg)
{
    uint32_t v;
    zzp_wifi_read(w, reg, 1, &v);
    return (uint8_t)v;
}

static uint16_t rd16(struct zzp_wifi *w, uint32_t reg)
{
    uint32_t v;
    zzp_wifi_read(w, reg, 2, &v);
    return (uint16_t)v;
}

static void wr8(struct zzp_wifi *w, uint32_t reg, uint8_t v) { zzp_wifi_write(w, reg, 1, v); }

static void wait_ms(struct zzp_wifi *w, int ms)
{
    struct zzp_transport *t = zzp_transport_of(w->b, DEV(w));
    t->delay_ms(t->ctx, ms);
}

/* ---- eFuse and the MAC address ------------------------------------------- */

#define EFUSE_USABLE (512 - 3)

static int efuse_byte(struct zzp_wifi *w, uint16_t addr, uint8_t *out)
{
    int i;
    wr8(w, R8712_EFUSE_CTRL + 1, (uint8_t)addr);
    wr8(w, R8712_EFUSE_CTRL + 2, (uint8_t)(((addr >> 8) & 0x03) | (rd8(w, R8712_EFUSE_CTRL + 2) & 0xFC)));
    wr8(w, R8712_EFUSE_CTRL + 3, 0x72);         /* read */
    for (i = 0; i < 100; i++)
        if (rd8(w, R8712_EFUSE_CTRL + 3) & 0x80) break;
    if (w->err) return 0;
    if (i == 100) { *out = 0xff; return 0; }
    *out = rd8(w, R8712_EFUSE_CTRL);
    return w->err ? 0 : 1;
}

/* Walk the eFuse once and build the 128-byte map: each packet is a header
 * byte (high nibble = which 8-byte block, low nibble = words NOT present)
 * followed by the present words. Same result as r8712u's 16 walks. */
static int efuse_map(struct zzp_wifi *w)
{
    uint16_t a = 0;
    memset(w->efuse, 0xff, sizeof(w->efuse));
    while (a < EFUSE_USABLE) {
        uint8_t h, d;
        int blk, k, n = 0;
        if (!efuse_byte(w, a, &h)) return 0;
        if (h == 0xff) break;                   /* the end of what was written */
        blk = (h >> 4) & 0x0f;
        a++;
        for (k = 0; k < 4; k++) {
            if (h & (1 << k)) continue;
            if (!efuse_byte(w, a + n, &d)) return 0;
            w->efuse[blk * 8 + k * 2] = d;
            if (!efuse_byte(w, a + n + 1, &d)) return 0;
            w->efuse[blk * 8 + k * 2 + 1] = d;
            n += 2;
        }
        a = (uint16_t)(a + n);
    }
    return 1;
}

static int read_mac(struct zzp_wifi *w)
{
    uint8_t v;
    uint32_t pmc;
    int i, zero = 1, ones = 1;
    w->step = "reading EE_9346CR";
    w->ee = rd8(w, R8712_EE_9346CR);
    if (w->err) return 0;
    w->cut = 2;                                 /* r8712u's default */
    if (!(w->ee & EE_AUTOLOAD)) { w->step = "the chip did not load its settings (autoload failed)"; return 0; }
    /* turn the eFuse's 2.5 V on and off once (r8712u: prevents leakage) */
    v = rd8(w, R8712_EFUSE_TEST + 3);
    wr8(w, R8712_EFUSE_TEST + 3, v | 0x80);
    wait_ms(w, 20);
    wr8(w, R8712_EFUSE_TEST + 3, v & 0x7f);
    w->step = "reading the chip version";
    if (zzp_wifi_read(w, R8712_PMC_FSM, 4, &pmc) != XS_OK) return 0;
    v = (uint8_t)((pmc >> 15) & 0x1f);
    w->cut = v == 3 ? 3 : (uint8_t)((v >> 1) + 1);
    if (w->cut < 1 || w->cut > 3) w->cut = 2;
    w->step = "reading the eFuse";
    if (!efuse_map(w)) return 0;
    memcpy(w->mac, &w->efuse[0x12], 6);
    for (i = 0; i < 6; i++) {
        if (w->mac[i]) zero = 0;
        if (w->mac[i] != 0xff) ones = 0;
    }
    w->mac_ok = !zero && !ones;
    if (!w->mac_ok) { w->step = "the eFuse holds no MAC address"; return 0; }
    w->step = "MAC address read";
    return 1;
}

/* ---- power-on (r8712_usb_hal_bus_init) ------------------------------------ */

static int power_on(struct zzp_wifi *w)
{
    uint8_t v;
    int i;
    w->step = "power-on";
    if (w->cut == 1) {
        wr8(w, R8712_SPS0_CTRL + 1, 0x53);
        wr8(w, R8712_SPS0_CTRL, 0x57);
        v = rd8(w, R8712_AFE_MISC);   wr8(w, R8712_AFE_MISC, v | 0x01 | 0x02);
        v = rd8(w, R8712_LDOA15_CTRL); wr8(w, R8712_LDOA15_CTRL, v | 0x01);
        v = rd8(w, R8712_SPS1_CTRL);  wr8(w, R8712_SPS1_CTRL, v | 0x01);
        wait_ms(w, 20);
        v = rd8(w, R8712_SPS1_CTRL);  wr8(w, R8712_SPS1_CTRL, v | 0x02);
        zzp_wifi_write(w, R8712_SPS1_CTRL, 4, 0x00a7b267UL);
        v = rd8(w, R8712_SYS_ISO_CTRL + 1); wr8(w, R8712_SYS_ISO_CTRL + 1, v | 0x08);
        v = rd8(w, R8712_SYS_FUNC_EN + 1);  wr8(w, R8712_SYS_FUNC_EN + 1, v | 0x20);
        v = rd8(w, R8712_SYS_ISO_CTRL + 1); wr8(w, R8712_SYS_ISO_CTRL + 1, v & 0x6F);
        v = rd8(w, R8712_AFE_XTAL_CTRL + 1); wr8(w, R8712_AFE_XTAL_CTRL + 1, v & 0xfb);
        v = rd8(w, R8712_AFE_PLL_CTRL); wr8(w, R8712_AFE_PLL_CTRL, v | 0x11);
        v = rd8(w, R8712_SYS_ISO_CTRL); wr8(w, R8712_SYS_ISO_CTRL, v & 0xEE);
        v = rd8(w, R8712_SYS_CLKR);     wr8(w, R8712_SYS_CLKR, v & ~0x01);
        v = rd8(w, R8712_SYS_CLKR + 1); wr8(w, R8712_SYS_CLKR + 1, v | 0x18);
        wr8(w, R8712_PMC_FSM, 0x02);
        v = rd8(w, R8712_SYS_FUNC_EN + 1); wr8(w, R8712_SYS_FUNC_EN + 1, v | 0x08);
        v = rd8(w, R8712_SYS_FUNC_EN + 1); wr8(w, R8712_SYS_FUNC_EN + 1, v | 0x80);
        v = rd8(w, R8712_SYS_CLKR + 1); wr8(w, R8712_SYS_CLKR + 1, (v | 0x80) & 0xBF);
        wr8(w, R8712_CR, 0xFC);
        wr8(w, R8712_CR + 1, 0x37);
        v = rd8(w, 0x1025FE5C); wr8(w, 0x1025FE5C, v | 0x80);
        v = rd8(w, 0x102500AB); wr8(w, 0x102500AB, v | 0xC0);
        v = rd8(w, R8712_SYS_CLKR); wr8(w, R8712_SYS_CLKR, v & ~0x04);
        return !w->err;
    }
    /* 2nd and 3rd cut */
    wr8(w, R8712_EFUSE_TEST + 3, 0xb0);         /* eFuse leakage prevention */
    wait_ms(w, 20);
    wr8(w, R8712_EFUSE_TEST + 3, 0x30);
    v = rd8(w, R8712_SYS_CLKR + 1);             /* control path back to hardware, */
    if (v & 0x80) wr8(w, R8712_SYS_CLKR + 1, v & 0x3f);
    v = rd8(w, R8712_SYS_FUNC_EN + 1);          /* reset core, CPU and MAC I/O */
    wr8(w, R8712_SYS_FUNC_EN + 1, v & 0x73);
    wait_ms(w, 20);
    wr8(w, R8712_SPS0_CTRL + 1, 0x53);
    wr8(w, R8712_SPS0_CTRL, 0x57);
    v = rd8(w, R8712_AFE_MISC);
    wr8(w, R8712_AFE_MISC, v | 0x01);           /* bandgap */
    wr8(w, R8712_AFE_MISC, v | 0x01 | 0x02 | 0x08);    /* + mbias, I32 */
    v = rd8(w, R8712_LDOA15_CTRL);  wr8(w, R8712_LDOA15_CTRL, v | 0x01);
    v = rd8(w, R8712_LDOV12D_CTRL); wr8(w, R8712_LDOV12D_CTRL, v | 0x01);
    v = rd8(w, R8712_SYS_ISO_CTRL + 1); wr8(w, R8712_SYS_ISO_CTRL + 1, v | 0x08);
    v = rd8(w, R8712_SYS_FUNC_EN + 1);  wr8(w, R8712_SYS_FUNC_EN + 1, v | 0x20);
    v = rd8(w, R8712_SYS_ISO_CTRL + 1); wr8(w, R8712_SYS_ISO_CTRL + 1, v & 0x68);  /* 64 KB IMEM */
    v = rd8(w, R8712_AFE_XTAL_CTRL + 1); wr8(w, R8712_AFE_XTAL_CTRL + 1, v & 0xfb);
    v = rd8(w, R8712_AFE_PLL_CTRL);
    wr8(w, R8712_AFE_PLL_CTRL, v | 0x11);       /* PLL on, then reset it: 500 us each */
    wait_ms(w, 1);
    wr8(w, R8712_AFE_PLL_CTRL, v | 0x51);
    wait_ms(w, 1);
    wr8(w, R8712_AFE_PLL_CTRL, v | 0x11);
    wait_ms(w, 1);
    v = rd8(w, R8712_SYS_ISO_CTRL); wr8(w, R8712_SYS_ISO_CTRL, v & 0xEE);
    wr8(w, R8712_SYS_CLKR, 0x00);               /* 40 MHz */
    v = rd8(w, R8712_SYS_CLKR); wr8(w, R8712_SYS_CLKR, v | 0xa0);
    v = rd8(w, R8712_SYS_CLKR + 1); wr8(w, R8712_SYS_CLKR + 1, v | 0x18);
    wr8(w, R8712_PMC_FSM, 0x02);
    v = rd8(w, R8712_SYS_FUNC_EN + 1); wr8(w, R8712_SYS_FUNC_EN + 1, v | 0x08);
    v = rd8(w, R8712_SYS_FUNC_EN + 1); wr8(w, R8712_SYS_FUNC_EN + 1, v | 0x80);
    v = rd8(w, R8712_SYS_CLKR + 1); wr8(w, R8712_SYS_CLKR + 1, (v | 0x80) & 0xBF);  /* control path to the firmware */
    wr8(w, R8712_CR, 0xFC);
    wr8(w, R8712_CR + 1, 0x37);
    v = rd8(w, 0x1025FE5C); wr8(w, 0x1025FE5C, v | 0x80);    /* RX FIFO fix */
    v = rd8(w, R8712_SYS_CLKR); wr8(w, R8712_SYS_CLKR, v & ~0x04);
    wr8(w, 0x1025FE1C, 0x80);                   /* 8051 ROM code fix */
    for (i = 0; i < 20; i++) {                  /* TX DMA ready for the firmware? */
        v = rd8(w, R8712_TCR);
        if ((v & (TCR_IMEM_CHK_RPT | TCR_EMEM_CHK_RPT)) == (TCR_IMEM_CHK_RPT | TCR_EMEM_CHK_RPT)) break;
        if (w->err) break;
    }
    if (i == 20) {                              /* reset the TX DMA */
        v = rd8(w, R8712_CR);
        wr8(w, R8712_CR, v & ~0x10);
        wr8(w, R8712_CR, v | 0x10);
    }
    return !w->err;
}

/* ---- the firmware --------------------------------------------------------- */

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

const char *zzp_wifi_fw_check(const uint8_t *fw, uint32_t len)
{
    uint32_t dmem, imem, sram, priv;
    uint16_t sig;
    if (!fw || len < R8712_FWHDR + R8712_FWPRIV) return "it is too short";
    sig = (uint16_t)(fw[0] | (fw[1] << 8));
    if (sig != 0x8712 && sig != 0x8192) return "it is not RTL8712 firmware (wrong signature)";
    dmem = le32(fw + 4); imem = le32(fw + 8); sram = le32(fw + 12); priv = le32(fw + 16);
    if (priv != R8712_FWPRIV) return "its settings block has the wrong size";
    if (imem == 0 || sram == 0 || imem > 200000 || sram > 200000) return "its sizes are wrong";
    if ((uint32_t)R8712_FWHDR + priv + imem + sram + dmem != len) return "its length does not match its header (damaged?)";
    return NULL;
}

/* one bulk OUT transfer of len bytes (any length) on endpoint ep, in pieces
 * the transport can carry; every piece but the last is whole packets */
static int bulk_out(struct zzp_wifi *w, uint8_t ep, uint8_t *buf, uint32_t len)
{
    struct zzp_dev *d = DEV(w);
    struct zzp_transport *t = zzp_transport_of(w->b, d);
    uint32_t done = 0;
    while (done < len) {
        struct zzp_xfer x;
        uint32_t n = len - done;
        int r;
        if (n > 16384) n = 16384;
        memset(&x, 0, sizeof(x));
        x.type = XT_BULK;
        x.addr = d->addr;
        x.ep = (uint8_t)(ep & 0x0f);
        x.speed = d->speed;
        x.maxpkt = w->mps;
        x.tt_hub = d->tt_hub; x.tt_port = d->tt_port; x.tt_multi = d->tt_multi; x.tt_think = d->tt_think;
        x.timeout_ms = 1000;
        x.data = buf + done;
        x.len = n;
        w->b->xfers++;
        r = t->xfer(t->ctx, &x);
        if (r == XS_OK && x.actual != n) r = XS_ERROR;
        if (r != XS_OK) { w->b->errors++; w->err = r; return r; }
        done += n;
    }
    return XS_OK;
}

/* send one section (IMEM or EMEM) in pieces of at most 48 KB, each behind
 * a TX descriptor: dword 0 = the piece's length, bit 28 on the last */
static int send_section(struct zzp_wifi *w, uint8_t *buf, const uint8_t *p, uint32_t size)
{
    while (size) {
        uint32_t n = size > R8712_FWPIECE ? R8712_FWPIECE : size;
        uint32_t dw0 = n & 0xffff;
        if (n == size) dw0 |= 1UL << 28;
        memset(buf, 0, R8712_TXDESC);
        buf[0] = (uint8_t)dw0; buf[1] = (uint8_t)(dw0 >> 8); buf[2] = (uint8_t)(dw0 >> 16); buf[3] = (uint8_t)(dw0 >> 24);
        memcpy(buf + R8712_TXDESC, p, n);
        if (bulk_out(w, w->ep_vo, buf, n + R8712_TXDESC) != XS_OK) return 0;
        p += n;
        size -= n;
    }
    return 1;
}

/* wait for TCR to show `bits`, up to `tries` times `ms` */
static int tcr_wait(struct zzp_wifi *w, uint16_t bits, int tries, int ms)
{
    for (;;) {
        w->tcr = rd16(w, R8712_TCR);
        if (w->err) return 0;
        if ((w->tcr & bits) == bits) return 1;
        if (--tries <= 0) return 0;
        wait_ms(w, ms);
    }
}

static int load_fw(struct zzp_wifi *w, const uint8_t *fw, uint32_t len)
{
    uint32_t imem = le32(fw + 8), sram = le32(fw + 12);
    const uint8_t *p = fw + R8712_FWHDR + R8712_FWPRIV;
    uint8_t *buf, v, v2;
    uint32_t max = (imem > sram ? imem : sram);
    int ok = 0;
    (void)len;
    if (max > R8712_FWPIECE) max = R8712_FWPIECE;
    buf = (uint8_t *)malloc(max + R8712_TXDESC);
    if (!buf) { w->step = "not enough memory for the firmware upload"; return 0; }
    w->fw_version = (uint16_t)(fw[2] | (fw[3] << 8));

    w->step = "sending the firmware's IMEM part";
    if (!send_section(w, buf, p, imem)) goto out;
    w->step = "waiting for the IMEM check";
    if (!tcr_wait(w, TCR_IMEM_CODE_DONE, 10, 1) || !(w->tcr & TCR_IMEM_CHK_RPT)) goto out;
    p += imem;

    w->step = "sending the firmware's EMEM part";
    if (!send_section(w, buf, p, sram)) goto out;
    w->step = "waiting for the EMEM check";
    if (!tcr_wait(w, TCR_EMEM_CODE_DONE, 5, 1) || !(w->tcr & TCR_EMEM_CHK_RPT)) goto out;

    w->step = "starting the chip's CPU";
    v = rd8(w, R8712_SYS_CLKR);
    wr8(w, R8712_SYS_CLKR, v | 0x04);
    v2 = rd8(w, R8712_SYS_CLKR);
    if (w->err || v2 != (uint8_t)(v | 0x04)) goto out;
    v = rd8(w, R8712_SYS_FUNC_EN + 1);
    wr8(w, R8712_SYS_FUNC_EN + 1, v | 0x04);
    v2 = rd8(w, R8712_SYS_FUNC_EN + 1);
    if (w->err || v2 != (uint8_t)(v | 0x04)) goto out;

    w->step = "waiting for IMEM ready";
    if (!tcr_wait(w, TCR_IMEM_RDY, 100, 20)) goto out;

    /* the settings block (fw_priv) as r8712u fills it */
    w->step = "sending the firmware settings";
    memset(buf, 0, R8712_TXDESC + R8712_FWPRIV);
    {
        uint32_t dw0 = R8712_FWPRIV | (1UL << 28);
        uint8_t *fp = buf + R8712_TXDESC;
        buf[0] = (uint8_t)dw0; buf[1] = (uint8_t)(dw0 >> 8); buf[2] = (uint8_t)(dw0 >> 16); buf[3] = (uint8_t)(dw0 >> 24);
        fp[2] = 0x12;           /* hci_sel: RTL8712 USB */
        fp[6] = 0x12;           /* rf_config: 1T2R, r8712u's default */
        fp[7] = 4;              /* usb_ep_num */
        fp[14] = 1;             /* turbo_mode */
        fp[18] = 2;             /* vcs_type: auto */
        fp[19] = 1;             /* vcs_mode: RTS/CTS */
        fp[25] = 1;             /* bw_40MHz_en */
    }
    if (bulk_out(w, w->ep_vo, buf, R8712_TXDESC + R8712_FWPRIV) != XS_OK) goto out;
    w->step = "waiting for the settings to be taken";
    if (!tcr_wait(w, TCR_DMEM_CODE_DONE, 100, 20)) goto out;

    w->step = "waiting for the firmware to be ready";
    v = rd8(w, 0x1025000A);
    if (!tcr_wait(w, TCR_FWRDY, (v & 0x10) ? 60 : 30, 100)) goto out;
    w->step = "firmware running";
    ok = 1;
out:
    free(buf);
    return ok;
}

/* ---- after the firmware (the end of rtl8712_hal_init) ---------------------- */

static int post_fw_init(struct zzp_wifi *w)
{
    uint32_t v;
    w->step = "setting up the receiver";
    if (zzp_wifi_read(w, R8712_RCR, 4, &v) != XS_OK) return 0;
    zzp_wifi_write(w, R8712_RCR, 4, v | (1UL << 26));          /* RX TCP checksum offload */
    if (zzp_wifi_read(w, R8712_RCR, 4, &v) != XS_OK) return 0;
    zzp_wifi_write(w, R8712_RCR, 4, v | (1UL << 25));          /* append the PHY status */
    if (zzp_wifi_read(w, 0x10250040UL, 4, &v) != XS_OK) return 0;
    zzp_wifi_write(w, 0x10250040UL, 4, v & 0x00FFFFFFUL);
    wr8(w, 0x102500B5, rd8(w, 0x102500B5) | 0x01);             /* RX aggregation page = 128 bytes */
    wr8(w, 0x102500BD, rd8(w, 0x102500BD) | 0x80);             /* USB RX aggregation on, */
    wr8(w, 0x102500D9, 1);                                     /* with a threshold of 1 (= off) */
    wr8(w, 0x1025FE5B, 0x04);
    wr8(w, 0x1025FE5C, rd8(w, 0x1025FE5C) | 0x80);             /* RX FIFO fix */
    if (w->err) return 0;
    w->step = "firmware running";
    return 1;
}

/* ---- commands to the firmware (r8712_cmd_thread) --------------------------- */

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* TX descriptor (32) + command header (8) + the parameters rounded up to 8,
 * on the H2C endpoint. A transfer of whole packets gets 8 bytes more and
 * the payload offset moves by 8, as r8712u does it. */
int zzp_wifi_h2c(struct zzp_wifi *w, uint8_t code, const void *parm, uint32_t len)
{
    uint8_t buf[R8712_TXDESC + 8 + 256 + 8];
    uint32_t sz = (len + 7) & ~7UL, wr = R8712_TXDESC + 8 + sz, off = R8712_TXDESC;
    if (w->state != WIFI_RUNNING || !w->ep_h2c) return XS_OFFLINE;
    if (sz > 256) return XS_BADPARAM;
    memset(buf, 0, sizeof(buf));
    if (wr % (w->mps ? w->mps : 512) == 0) off += 8;
    put32(buf, ((wr - R8712_TXDESC) & 0xffff) | ((off & 0xff) << 16) | (1UL << 31) | (1UL << 27) | (1UL << 26));   /* OWN FSG LSG */
    put32(buf + 4, (0x13UL << 8) & 0x1f00);                    /* queue: H2C */
    put32(buf + R8712_TXDESC, (sz & 0xffff) | ((uint32_t)code << 16) | ((uint32_t)w->h2c_seq << 24));
    if (len) memcpy(buf + R8712_TXDESC + 8, parm, len);
    if (off != R8712_TXDESC) wr += 8;
    w->step = "sending a command to the firmware";
    if (bulk_out(w, w->ep_h2c, buf, wr) != XS_OK) return w->err;
    w->h2c_seq++;
    return XS_OK;
}

int zzp_wifi_scan_start(struct zzp_wifi *w)
{
    uint8_t p[48];                      /* sitesurvey_parm: passive_mode (1 = active!), bsslimit, ssid len, ssid[33] */
    int r;
    memset(p, 0, sizeof(p));
    put32(p, 1);
    put32(p + 4, 48);
    r = zzp_wifi_h2c(w, H2C_SITESURVEY, p, sizeof(p));
    if (r != XS_OK) return r;
    w->nbss = 0;
    w->scanning = 1;
    w->scan_done = 0;
    w->step = "scanning";
    return XS_OK;
}

/* ---- what the chip sends: frames and events --------------------------------- */

static uint32_t rx_take(struct zzp_wifi *w, const uint8_t *buf, uint32_t len, int more, int *left);

/* One transfer from the chip carries up to 17 frames (some 28 KB) when a lot
 * comes in at once, more than the buffer holds. A read that fills the buffer
 * is therefore not the end: the whole frames are taken out, the started one
 * moves to the front, and reading goes on behind it. (Without that the rest of
 * a burst was lost, and its middle read as descriptors: bad frames, and events
 * that never happened; seen on the A1200, 2026-12-16.) */
int zzp_wifi_rx_poll(struct zzp_wifi *w, uint8_t *buf)
{
    struct zzp_dev *d = DEV(w);
    struct zzp_transport *t = zzp_transport_of(w->b, d);
    struct zzp_xfer x;
    uint32_t have = 0, used, mps = w->mps ? w->mps : 512;
    int r, left = -1, naks = 0, first = 1, ended = 0;
    if (w->state != WIFI_RUNNING) return XS_OFFLINE;
    for (;;) {
        if (WIFI_RXBUF - have < mps) { w->rx_bad++; have = 0; left = 0; }   /* no frame is that long: skip the rest */
        memset(&x, 0, sizeof(x));
        x.type = XT_BULK;
        x.addr = d->addr;
        x.ep = (uint8_t)(w->ep_in & 0x0f);
        x.dir_in = 1;
        x.speed = d->speed;
        x.maxpkt = w->mps;
        x.tt_hub = d->tt_hub; x.tt_port = d->tt_port; x.tt_multi = d->tt_multi; x.tt_think = d->tt_think;
        x.timeout_ms = 2;
        x.flags = XF_POLL;
        x.data = buf + have;
        x.len = (WIFI_RXBUF - have) / mps * mps;
        w->b->xfers++;
        r = t->xfer(t->ctx, &x);
        if (r == XS_NAK || (r == XS_TIMEOUT && !x.actual)) {
            if (first) return XS_NAK;
            if (++naks < 3) continue;           /* the rest is on its way */
            x.actual = 0;
        } else if (r != XS_OK) { w->b->errors++; w->err = r; return r; }
        if (first) {
            if (!x.actual) {                    /* the empty end of a transfer that filled the buffer exactly */
                if (ended) return XS_NAK;
                ended = 1;
                continue;
            }
            w->rx_xfers++;
            first = 0;
        }
        if (x.actual) naks = 0;
        have += x.actual;
        if (x.actual < x.len) { rx_take(w, buf, have, 0, &left); return XS_OK; }
        used = rx_take(w, buf, have, 1, &left);
        have -= used;
        if (!left) {
            if (!have) return XS_OK;            /* every frame is out */
            have = 0;                           /* what follows is of no use: read past it */
        } else if (have && used) memmove(buf, buf + used, have);
    }
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* the pairwise ciphers and key managements of an RSN or WPA element
 * (p points after the version) */
static uint8_t suites(const uint8_t *p, int n, const uint8_t *oui)
{
    uint8_t sec = 0;
    int i, c;
    if (n < 4) return sec;                      /* group cipher */
    p += 4; n -= 4;
    if (n < 2) return sec;
    c = le16(p); p += 2; n -= 2;
    for (i = 0; i < c && n >= 4; i++, p += 4, n -= 4)
        if (!memcmp(p, oui, 3)) {
            if (p[3] == 4) sec |= WSEC_CCMP;
            if (p[3] == 2) sec |= WSEC_TKIP;
        }
    if (n < 2) return sec;
    c = le16(p); p += 2; n -= 2;
    for (i = 0; i < c && n >= 4; i++, p += 4, n -= 4)
        if (!memcmp(p, oui, 3)) {
            if (p[3] == 1 || p[3] == 5) sec |= WSEC_8021X;
            if (p[3] == 2 || p[3] == 6) sec |= WSEC_PSK;
            if (p[3] == 8) sec |= WSEC_SAE;
        }
    return sec;
}

static void survey(struct zzp_wifi *w, const uint8_t *p, uint32_t n)
{
    static const uint8_t rsn_oui[3] = { 0x00, 0x0F, 0xAC }, wpa_oui[4] = { 0x00, 0x50, 0xF2, 0x01 };
    struct zzp_bss b;
    uint32_t sl, ielen, i;
    int32_t rssi;
    int k;
    if (n < 116) { w->rx_bad++; return; }
    memset(&b, 0, sizeof(b));
    memcpy(b.bssid, p + 4, 6);
    sl = le32(p + 12);
    if (sl > 32) sl = 32;
    for (i = 0; i < sl; i++) b.ssid[i] = (char)p[16 + i];
    b.ssid[sl] = 0;
    for (i = 0; i < sl && b.ssid[i] == 0; i++)
        ;
    if (i == sl) b.ssid[0] = 0;                 /* all zero bytes: a hidden network */
    for (i = 0; i < sl; i++)                    /* shown in lists and kept in files: no control characters */
        if ((uint8_t)b.ssid[i] < 32 || (uint8_t)b.ssid[i] == 127) b.ssid[i] = '?';
    rssi = (int32_t)le32(p + 52);
    b.signal = (uint8_t)(rssi < 0 ? 0 : rssi > 100 ? 100 : rssi);
    b.channel = (uint8_t)le32(p + 72);
    ielen = le32(p + 112);
    if (ielen > n - 116) ielen = n - 116;
    /* the IEs: 12 fixed bytes (timestamp, interval, capabilities), then elements */
    if (ielen >= 12) {
        const uint8_t *e = p + 116 + 12;
        uint32_t left = ielen - 12;
        while (left >= 2 && (uint32_t)e[1] + 2 <= left) {
            if (e[0] == 48 && e[1] >= 2) b.sec |= WSEC_WPA2 | suites(e + 4, e[1] - 2, rsn_oui);
            if (e[0] == 221 && e[1] >= 6 && !memcmp(e + 2, wpa_oui, 4))
                b.sec |= WSEC_WPA | suites(e + 8, e[1] - 6, wpa_oui);
            if (e[0] == 3 && e[1] >= 1 && e[2] >= 1 && e[2] <= 14) b.channel = e[2];   /* the AP's own word (the firmware's
                                                 * may be a neighbouring channel it overheard) */
            left -= (uint32_t)e[1] + 2;
            e += e[1] + 2;
        }
    }
    if (le32(p + 48) && !(b.sec & (WSEC_WPA | WSEC_WPA2))) b.sec |= WSEC_WEP;
    if (w->want_ssid[0] && b.ssid[0] && !strcmp(b.ssid, w->want_ssid) && n <= WIFI_RAWMAX) {
        /* the strongest access point of the network, but one that gave no
         * beacon on that channel only when there is nothing else */
        int bad = 0, i, tbad = 0;
        for (i = 0; i < w->navoid; i++) {
            if (!memcmp(w->avoid[i], b.bssid, 6) && w->avoid[i][6] == b.channel) bad = 1;
            if (w->target_len && !memcmp(w->avoid[i], w->target + 4, 6) && w->avoid[i][6] == w->target_channel) tbad = 1;
        }
        if (!w->target_len || (tbad && !bad) || (bad == tbad && b.signal >= w->target_signal)) {
            memcpy(w->target, p, n);
            w->target_len = n;
            w->target_signal = b.signal;
            w->target_channel = b.channel;
        }
    }
    for (k = 0; k < w->nbss; k++)
        if (!memcmp(w->bss[k].bssid, b.bssid, 6)) { w->bss[k] = b; return; }   /* seen again: the newer one */
    if (w->nbss < WIFI_MAXBSS) w->bss[w->nbss++] = b;
}

static void join_now(struct zzp_wifi *w);
static void join_event(struct zzp_wifi *w, const uint8_t *p, uint32_t n);

static void events(struct zzp_wifi *w, const uint8_t *p, uint32_t n)
{
    for (;;) {
        uint32_t h, len;
        uint8_t code, seq;
        if (n < 8) { if (n) w->rx_bad++; return; }
        h = le32(p);
        len = h & 0xffff;
        code = (uint8_t)(h >> 16);
        seq = (uint8_t)((h >> 24) & 0x7f);
        if (len > n - 8) { w->rx_bad++; return; }
        if (seq != w->evt_seq) w->events_lost += (uint32_t)((seq - w->evt_seq) & 0x7f);
        w->evt_seq = (uint8_t)((seq + 1) & 0x7f);
        w->rx_events++;
        if (code == C2H_SURVEY && w->scanning) survey(w, p + 8, len);
        if (code == C2H_SURVEYDONE && w->scanning) {
            w->scanning = 0; w->scan_done = 1; w->step = "firmware running";
            if (w->link == LINK_SCANNING) w->join_due = 1;  /* joined a moment later: the firmware is still busy */
        }
        if (code != C2H_SURVEY) {
            if (w->nevlog == (int)sizeof(w->evlog)) { memmove(w->evlog, w->evlog + 1, sizeof(w->evlog) - 1); w->nevlog--; }
            w->evlog[w->nevlog++] = code;
        }
        if (code == 19 && len) {                /* the firmware's debug text */
            uint32_t i, k = len < 63 ? len : 63;
            if (w->nfwmsg == 4) { memmove(w->fwmsg[0], w->fwmsg[1], sizeof(w->fwmsg[0]) * 3); w->nfwmsg--; }
            for (i = 0; i < k; i++) {
                uint8_t c = p[8 + i];
                if (!c) break;
                w->fwmsg[w->nfwmsg][i] = (char)(c >= 32 && c < 127 ? c : '.');
            }
            w->fwmsg[w->nfwmsg][i] = 0;
            w->nfwmsg++;
        }
        if (code == C2H_JOINBSS) join_event(w, p + 8, len);
        if (code == C2H_DELSTA && len >= 6 && w->link >= LINK_JOINING && w->link != LINK_FAILED && !memcmp(p + 8, w->bssid, 6)) {
            w->link_why = w->link == LINK_KEYS ? "the network dropped us during the key exchange: is the passphrase right?"
                                               : "the network dropped the connection";
            w->link = w->link == LINK_KEYS ? LINK_FAILED : LINK_DOWN;
        }
        if (!(h & 0x80000000UL)) return;
        p += len + 8;
        n -= len + 8;
    }
}

static void rx_frame(struct zzp_wifi *w, const uint8_t *f, uint32_t n, uint32_t dw0);

/* Take the whole frames in buf apart; returns how far that went. more: the
 * transfer goes on behind len. *left: the frames still to come, -1 before the
 * first one, whose descriptor has the count (0 there = not said). */
static uint32_t rx_take(struct zzp_wifi *w, const uint8_t *buf, uint32_t len, int more, int *left)
{
    uint32_t off = 0;
    while (*left && off + 24 <= len) {
        uint32_t dw0 = le32(buf + off), dw1 = le32(buf + off + 4);
        uint32_t plen = dw0 & 0x3fff, info = ((dw0 >> 16) & 0x0f) * 8, step;
        if (*left < 0) {
            *left = (int)((le32(buf + off + 8) >> 16) & 0xff);
            if (!*left) *left = 0x7fff;
        }
        if ((dw1 & 0x1ff) == 0x1ff) {           /* events: the rest of the transfer */
            *left = 0;
            if (off + 24 + info > len) w->rx_bad++;
            else events(w, buf + off + 24 + info, len - off - 24 - info);
            return len;
        }
        if (!plen) { *left = 0; return len; }
        step = (plen + info + 24 + 127) & ~127UL;
        if (more && off + step > len) return off;       /* the rest of it comes with the next read */
        w->rx_frames++;
        if (off + 24 + info + plen > len) { w->rx_bad++; *left = 0; return len; }
        rx_frame(w, buf + off + 24 + info, plen, dw0);
        (*left)--;
        off += step;
    }
    return off < len ? off : len;
}

void zzp_wifi_rx(struct zzp_wifi *w, const uint8_t *buf, uint32_t len)
{
    int left = -1;
    rx_take(w, buf, len, 0, &left);
}

void zzp_wifi_sec_text(uint8_t sec, char *out)
{
    out[0] = 0;
    if (!(sec & (WSEC_WEP | WSEC_WPA | WSEC_WPA2))) { strcpy(out, "open"); return; }
    if (sec & WSEC_WEP) { strcpy(out, "WEP"); return; }
    if ((sec & WSEC_WPA2) && (sec & WSEC_SAE) && (sec & WSEC_PSK)) strcpy(out, "WPA2/WPA3");
    else if ((sec & WSEC_WPA2) && (sec & WSEC_SAE)) strcpy(out, "WPA3");
    else if ((sec & WSEC_WPA2) && (sec & WSEC_WPA)) strcpy(out, "WPA/WPA2");
    else if (sec & WSEC_WPA2) strcpy(out, "WPA2");
    else strcpy(out, "WPA");
    if ((sec & WSEC_8021X) && !(sec & (WSEC_PSK | WSEC_SAE))) strcat(out, "-Enterprise");
    else if ((sec & WSEC_PSK) && !(sec & WSEC_SAE)) strcat(out, "-PSK");
    if ((sec & WSEC_TKIP) && !(sec & WSEC_CCMP)) strcat(out, " (TKIP only)");
}


/* an IPv4 packet that asks a DHCP server for an address (UDP from port 68 to 67)? */
int zzp_wifi_is_dhcp(uint16_t ethertype, const uint8_t *p, uint32_t len)
{
    uint32_t hl;
    if (ethertype != 0x0800 || len < 28 || (p[0] >> 4) != 4) return 0;
    hl = (uint32_t)(p[0] & 15) * 4;
    if (hl < 20 || len < hl + 8 || p[9] != 17 || (p[6] & 0x1f) || p[7]) return 0;
    return p[hl] == 0 && p[hl + 1] == 68 && p[hl + 2] == 0 && p[hl + 3] == 67;
}

/* Ticks (20 ms) to wait before joining again: the network dropped us (drops =
 * how often since the connection last held), or the join failed. The first join
 * after a boot is often dropped at once, and the next one holds. */
int zzp_wifi_retry_ticks(int link, int drops)
{
    return link == LINK_DOWN && drops <= 3 ? 100 : 1500;
}

/* ---- joining ---------------------------------------------------------------------- */

const char *zzp_wifi_link_name(int link)
{
    static const char *const nm[] = { "not joined", "looking for the network", "joining", "joined, exchanging keys",
                                      "joined", "could not join" };
    return link >= 0 && link <= LINK_FAILED ? nm[link] : "?";
}

/* the AP's RSN element in a survey record (NULL = none) */
static const uint8_t *target_rsn(struct zzp_wifi *w)
{
    uint32_t ielen = le32(w->target + 112), left;
    const uint8_t *e;
    if (ielen > w->target_len - 116) ielen = w->target_len - 116;
    if (ielen < 12) return NULL;
    e = w->target + 116 + 12;
    left = ielen - 12;
    while (left >= 2 && (uint32_t)e[1] + 2 <= left) {
        if (e[0] == 48 && e[1] >= 2) return e;
        left -= (uint32_t)e[1] + 2;
        e += e[1] + 2;
    }
    return NULL;
}

/* an element of the target's survey record (NULL = none) */
static const uint8_t *target_ie(struct zzp_wifi *w, uint8_t id)
{
    uint32_t ielen = le32(w->target + 112), left;
    const uint8_t *e;
    if (ielen > w->target_len - 116) ielen = w->target_len - 116;
    if (ielen < 12) return NULL;
    e = w->target + 116 + 12;
    left = ielen - 12;
    while (left >= 2 && (uint32_t)e[1] + 2 <= left) {
        if (e[0] == id) return e;
        left -= (uint32_t)e[1] + 2;
        e += e[1] + 2;
    }
    return NULL;
}

static void fail(struct zzp_wifi *w, const char *why)
{
    w->link = LINK_FAILED;
    w->link_why = why;
}

static void join_now(struct zzp_wifi *w)
{
    uint8_t p[WIFI_RAWMAX], mode[4], auth[4], rsn[22];
    const uint8_t *ap = NULL;
    uint32_t plen;
    int wpa;
    if (!w->target_len) { fail(w, "the network was not found (out of range, or its name is wrong)"); return; }
    memcpy(w->bssid, w->target + 4, 6);
    w->channel = (uint8_t)le32(w->target + 72);
    {   /* the channel the AP names in its DS Parameter Set, not the one it was overheard on */
        const uint8_t *ds = target_ie(w, 3);
        if (ds && ds[1] >= 1 && ds[2] >= 1 && ds[2] <= 14 && ds[2] != w->channel) {
            w->channel = ds[2];
            put32(w->target + 72, ds[2]);
        }
    }
    wpa = !w->want_open;
    if (wpa) {
        uint8_t sec;
        ap = target_rsn(w);
        if (!ap) { fail(w, le32(w->target + 48) ? "the network uses WEP or WPA1, which ZZPlug does not join" : "the network is open: forget its key in ZZWiFi"); return; }
        sec = suites(ap + 4, ap[1] - 2, (const uint8_t *)"\x00\x0F\xAC");
        if (!(sec & WSEC_PSK)) { fail(w, (sec & WSEC_SAE) ? "the network is WPA3-only, which ZZPlug does not join yet" : "the network is WPA2-Enterprise, which ZZPlug does not join"); return; }
        if (!(sec & WSEC_CCMP)) { fail(w, "the network offers only TKIP, which ZZPlug does not use"); return; }
        /* our RSN element: version 1, the AP's group cipher, CCMP, PSK, no capabilities */
        memcpy(rsn, "\x30\x14\x01\x00\x00\x0F\xAC\x04\x01\x00\x00\x0F\xAC\x04\x01\x00\x00\x0F\xAC\x02\x00\x00", 22);
        if (ap[1] >= 6) rsn[7] = ap[7];
    } else if (target_rsn(w) || le32(w->target + 48)) {
        fail(w, "the network needs a passphrase: set it in ZZWiFi"); return;
    }
    /* the survey record with its elements replaced by the fixed 12 bytes and ours */
    memcpy(p, w->target, 116 + 12);
    plen = 116 + 12;
    if (wpa) { memcpy(p + plen, rsn, 22); plen += 22; }
    /* an 802.11n AP: WMM and HT capabilities, as r8712u's restructure_ht_ie
     * adds them (the firmware completes the HT element) */
    w->qos = target_ie(w, 45) != NULL;
    if (w->qos) {
        static const uint8_t wmm[9] = { 221, 7, 0x00, 0x50, 0xF2, 0x02, 0x00, 0x01, 0x00 };
        uint8_t ht[28];
        memcpy(p + plen, wmm, 9); plen += 9;
        memset(ht, 0, sizeof(ht));
        ht[0] = 45; ht[1] = 26;
        ht[2] = 0xE2; ht[3] = 0x18;            /* 20/40, short GI 20 and 40, TX STBC, 7935-byte A-MSDU, DSSS/CCK in 40 */
        ht[4] = 0x03;                          /* A-MPDU factor 3, density 0 */
        memcpy(p + plen, ht, 28); plen += 28;
    }
    wr8(w, 0x102500D9, 1);                      /* r8712_joinbss_reset: no USB RX aggregation */
    put32(p, plen);                             /* Length */
    put32(p + 112, plen - 116);                 /* IELength */
    memset(mode, 0, 4); mode[0] = 1;            /* infrastructure */
    memset(auth, 0, 4); auth[0] = (uint8_t)(wpa ? 2 : 0);   /* 802.1X (PSK) or open */
    if (zzp_wifi_h2c(w, H2C_SETOPMODE, mode, 4) != XS_OK || zzp_wifi_h2c(w, H2C_SETAUTH, auth, 4) != XS_OK ||
        zzp_wifi_h2c(w, H2C_JOINBSS, p, plen) != XS_OK) {
        fail(w, "the join command could not be sent"); return;
    }
    if (wpa) zzp_wpa_start(&w->wpa, w->want_pmk, w->bssid, w->mac, rsn, 22, w->seed);
    w->joins++;
    w->link = LINK_JOINING;
    w->link_why = NULL;
}

/* the firmware's answer: a wlan_network, join_res at 24 (> 0 = the association id) */
static void join_event(struct zzp_wifi *w, const uint8_t *p, uint32_t n)
{
    w->join_raw_len = n < sizeof(w->join_raw) ? n : sizeof(w->join_raw);
    memcpy(w->join_raw, p, w->join_raw_len);
    if (w->link != LINK_JOINING) return;
    if (n < 28) { w->rx_bad++; return; }
    w->join_res = (int)(int32_t)le32(p + 24);
    if (w->join_res > 0) {
        w->link = w->want_open ? LINK_UP : LINK_KEYS;
        return;
    }
    if (w->join_res == -3) {                    /* no beacon there: try another record next time */
        if (w->navoid == 4) { memmove(w->avoid[0], w->avoid[1], sizeof(w->avoid[0]) * 3); w->navoid--; }
        memcpy(w->avoid[w->navoid], w->bssid, 6);
        w->avoid[w->navoid][6] = w->channel;
        w->navoid++;
    }
    fail(w, w->join_res == -1 ? "the network refused us (authentication failed)" :
            w->join_res == -2 ? "the network refused us (association failed)" :
            w->join_res == -3 ? "no beacon from the access point on its channel" :
            w->join_res == -4 ? "the network did not answer (timed out)" : "the join failed");
}

int zzp_wifi_connect(struct zzp_wifi *w, const char *ssid, const uint8_t *pmk, const uint8_t seed[20])
{
    int k;
    if (w->state != WIFI_RUNNING) return XS_OFFLINE;
    if (strlen(ssid) > 32) return XS_BADPARAM;
    strcpy(w->want_ssid, ssid);
    w->want_open = pmk == NULL;
    if (pmk) memcpy(w->want_pmk, pmk, 32);
    memcpy(w->seed, seed, 20);
    w->link_why = NULL;
    /* always a fresh scan first: it finds the network's strongest access point now */
    w->target_len = 0;
    w->target_signal = 0;
    w->join_due = 0;
    w->keys_in = 0;
    w->link = LINK_SCANNING;
    k = zzp_wifi_scan_start(w);
    if (k != XS_OK) fail(w, "the scan could not be started");
    return k;
}

void zzp_wifi_join_due(struct zzp_wifi *w)
{
    if (!w->join_due) return;
    w->join_due = 0;
    if (w->link == LINK_SCANNING) join_now(w);
}

int zzp_wifi_disconnect(struct zzp_wifi *w)
{
    uint8_t z[4] = { 0, 0, 0, 0 };
    int r = XS_OK;
    if (w->link == LINK_JOINING || w->link == LINK_KEYS || w->link == LINK_UP) r = zzp_wifi_h2c(w, H2C_DISCONNECT, z, 4);
    w->link = LINK_DOWN;
    w->link_why = NULL;
    w->keys_in = 0;
    w->want_ssid[0] = 0;
    memset(w->want_pmk, 0, 32);
    memset(&w->wpa, 0, sizeof(w->wpa));
    return r;
}

/* ---- data frames ---------------------------------------------------------------- */

int zzp_wifi_send(struct zzp_wifi *w, const uint8_t dst[6], uint16_t ethertype, const uint8_t *data, uint32_t len)
{
    uint8_t buf[R8712_TXDESC + 24 + 8 + 8 + 1600 + 8 + 8];
    uint32_t hl = 24, iv = w->keys_in ? 8 : 0, mic = iv, sz = hl + iv + 8 + len + mic, off = R8712_TXDESC, pad = 0, wr;
    uint8_t *f;
    if (w->state != WIFI_RUNNING || !w->ep_be) return XS_OFFLINE;
    if (len > 1600) return XS_BADPARAM;
    if (ethertype != 0x888E && w->link != LINK_UP) return XS_OFFLINE;
    memset(buf, 0, R8712_TXDESC);
    /* Never a transfer of whole USB packets: one such frame stopped the chip
     * sending until the firmware was loaded again, and with the payload offset
     * moved by 8, as for commands, the frame was lost (both seen on the A4000).
     * So the payload gets 8 zero bytes after it, as Ethernet pads short frames;
     * IP, ARP and EAPOL carry their own length. */
    if ((sz + R8712_TXDESC) % (w->mps ? w->mps : 512) == 0) { pad = 8; sz += pad; }
    put32(buf, (sz & 0xffff) | ((off & 0xff) << 16) | (1UL << 31) | (1UL << 27) | (1UL << 26));   /* OWN FSG LSG */
    /* the AP's entry (5), queue BE, not QoS: sent as QoS data, about one frame
     * in five never arrived (measured on the A4000 2026-12-16 with
     * tools/wloss.py: 16-25% lost, as plain data 0 of 1,200). Everything goes
     * to the AP (a station sends no broadcast itself), so the BMC bit stays
     * off. Frames are encrypted here (CCMP in software, r8712u's way when it
     * does not trust the chip), so no security type is set for the chip. */
    put32(buf + 4, 5UL | (3UL << 8) | (1UL << 16));
    if (ethertype == 0x888E || ethertype == 0x0806) {   /* EAPOL and ARP at 1 Mbit/s, as r8712u sends them */
        put32(buf + 16, 0x80000000UL);
        put32(buf + 20, 0x001f8000UL);
    }
    f = buf + off;
    memset(f, 0, hl);
    f[0] = 0x08;                                        /* plain data, */
    f[1] = (uint8_t)(0x01 | (w->keys_in ? 0x40 : 0));   /* to the AP, [protected] */
    memcpy(f + 4, w->bssid, 6);
    memcpy(f + 10, w->mac, 6);
    memcpy(f + 16, dst, 6);
    memcpy(f + hl + iv, "\xAA\xAA\x03\x00\x00\x00", 6);  /* LLC/SNAP */
    f[hl + iv + 6] = (uint8_t)(ethertype >> 8); f[hl + iv + 7] = (uint8_t)ethertype;
    memcpy(f + hl + iv + 8, data, len);
    memset(f + hl + iv + 8 + len, 0, pad);
    if (iv) {                                           /* CCMP: header, then the body and the MIC, sealed here */
        uint64_t pn = w->tx_pn++;
        uint8_t *c = f + hl;
        c[0] = (uint8_t)pn; c[1] = (uint8_t)(pn >> 8); c[2] = 0; c[3] = 0x20;   /* ext IV, key 0 */
        c[4] = (uint8_t)(pn >> 16); c[5] = (uint8_t)(pn >> 24); c[6] = (uint8_t)(pn >> 32); c[7] = (uint8_t)(pn >> 40);
        zzp_ccmp_encrypt(w->wpa.ptk + 32, f, hl, pn, f + hl + 8, 8 + len + pad, w->crypt);
        memcpy(f + hl + 8, w->crypt, 8 + len + pad + mic);
    }
    wr = off + sz;
    if (bulk_out(w, w->ep_be, buf, wr) != XS_OK) return w->err;
    w->tx_frames++;
    if (ethertype != 0x888E) w->tx_data++;
    return XS_OK;
}

static void install_keys(struct zzp_wifi *w, int pairwise)
{
    uint8_t sta[24], grp[20];
    if (pairwise) {
        memset(sta, 0, sizeof(sta));
        memcpy(sta, w->bssid, 6);
        sta[6] = 4;                                     /* AES (CCMP) */
        memcpy(sta + 7, w->wpa.ptk + 32, 16);           /* TK */
        zzp_wifi_h2c(w, H2C_SETSTAKEY, sta, 23);
        memset(sta, 0, sizeof(sta));
        w->keys_in = 1;
        w->tx_pn = 1;                                   /* a new key: packet numbers from 1 */
    }
    memset(grp, 0, sizeof(grp));
    grp[0] = (uint8_t)(w->wpa.group_cipher == 2 ? 2 : 4);   /* TKIP or AES */
    grp[1] = (uint8_t)w->wpa.gtk_id;
    grp[2] = 1;                                         /* a group key */
    memcpy(grp + 3, w->wpa.gtk, 16);
    zzp_wifi_h2c(w, H2C_SETKEY, grp, 19);
    memset(grp, 0, sizeof(grp));
}

static void rx_frame(struct zzp_wifi *w, const uint8_t *f, uint32_t n, uint32_t dw0)
{
    uint32_t fc, hl, body, blen;
    const uint8_t *pl;
    uint8_t out[600];
    int r;
    if (n < 24) return;
    fc = (uint32_t)(f[0] | (f[1] << 8));
    if (((fc >> 2) & 3) != 2) return;                   /* not a data frame */
    if ((fc >> 4) & 4) return;                          /* null data: no payload */
    if ((fc & 0x0300) != 0x0200) return;                /* only from the AP (FromDS, not ToDS) */
    hl = 24;
    if (fc & 0x80) {                                    /* QoS data */
        if (f[24] & 0x80) { w->rx_dropped++; w->drop_why = 2; w->drop_len = n; return; }  /* an A-MSDU: not taken apart */
        hl += 2;
    }
    if ((fc & 0x80) && (fc & 0x8000)) hl += 4;          /* + HT control */
    body = hl;
    blen = n > hl ? n - hl : 0;
    if (f[4] & 1) w->rx_group++; else w->rx_unicast++;
    pl = f + body;
    if (fc & 0x4000) {                                  /* protected */
        const uint8_t *c = f + hl;
        if (blen < 16) return;
        if (dw0 & (1UL << 27)) {                        /* the chip left it encrypted: CCMP here */
            uint64_t pn = (uint64_t)c[0] | ((uint64_t)c[1] << 8) | ((uint64_t)c[4] << 16) | ((uint64_t)c[5] << 24) |
                          ((uint64_t)c[6] << 32) | ((uint64_t)c[7] << 40);
            const uint8_t *key = (f[4] & 1) ? w->wpa.gtk : w->wpa.ptk + 32;
            if (!w->keys_in || blen - 8 > sizeof(w->crypt) || ((f[4] & 1) && w->wpa.group_cipher != 4) ||
                !zzp_ccmp_decrypt(key, f, hl, pn, c + 8, blen - 8, w->crypt)) { w->rx_badmic++; return; }
            w->rx_swdec++;
            pl = w->crypt;
            blen -= 16;
        } else {                                        /* the chip decrypted it: its CCMP header and MIC are still there */
            pl = f + body + 8;
            blen -= 16;
        }
    }
    if (blen < 8 || memcmp(pl, "\xAA\xAA\x03\x00\x00\x00", 6)) {
        uint32_t k = n - hl < 22 ? n - hl : 22;
        w->rx_dropped++;
        w->drop_head[0] = f[0]; w->drop_head[1] = f[1];
        memcpy(w->drop_head + 2, f + hl, k);
        w->drop_len = n;
        w->drop_why = 1;
        return;
    }
    if (pl[6] == 0x88 && pl[7] == 0x8E) {   /* EAPOL: the key handshakes */
        if (w->link != LINK_KEYS && w->link != LINK_UP) return;
        w->eapol_in++;
        r = zzp_wpa_rx(&w->wpa, pl + 8, blen - 8, out, sizeof(out));
        if (r > 0 && zzp_wifi_send(w, w->bssid, 0x888E, out, (uint32_t)r) == XS_OK) w->eapol_out++;
        memset(out, 0, sizeof(out));
        if (w->wpa.state == WPA_DONE && w->link == LINK_KEYS) { install_keys(w, 1); w->link = LINK_UP; }
        else if (w->wpa.state == WPA_REKEYED) { install_keys(w, 0); w->wpa.state = WPA_DONE; }
        else if (w->wpa.state == WPA_FAILED) fail(w, w->wpa.why ? w->wpa.why : "the key exchange failed");
        return;
    }
    if (w->link != LINK_UP || !w->deliver) return;
    if (!memcmp(f + 16, w->mac, 6)) return;             /* our own broadcast, back from the AP */
    if (blen - 8 + 14 > sizeof(w->rxeth)) { w->rx_dropped++; return; }
    memcpy(w->rxeth, f + 4, 6);                         /* to: address 1 */
    memcpy(w->rxeth + 6, f + 16, 6);                    /* from: address 3 */
    w->rxeth[12] = pl[6]; w->rxeth[13] = pl[7];
    memcpy(w->rxeth + 14, pl + 8, blen - 8);
    w->rx_data++;
    w->deliver(w->deliver_ctx, w->rxeth, 14 + blen - 8);
}

/* ---- start-up ---------------------------------------------------------------- */

static void find_endpoints(struct zzp_wifi *w, const struct zzp_if *f)
{
    int i, outs = 0;
    uint8_t out[4] = { 0, 0, 0, 0 };
    for (i = 0; i < f->nep; i++) {
        const struct zzp_ep *e = &f->ep[i];
        if ((e->attr & 3) != 2) continue;
        if (e->addr & 0x80) { if (!w->ep_in) w->ep_in = e->addr; }
        else if (outs < 4) out[outs++] = e->addr;
        if (!w->mps) w->mps = e->maxpkt;
    }
    /* r8712u's 4-endpoint layout: VO 0x04, BE 0x06, H2C 0x0D; fall back to
     * the order the device lists them in */
    for (i = 0; i < outs; i++) {
        if ((out[i] & 15) == 0x04) w->ep_vo = out[i];
        if ((out[i] & 15) == 0x06) w->ep_be = out[i];
        if ((out[i] & 15) == 0x0D) w->ep_h2c = out[i];
    }
    if (!w->ep_vo && outs > 0) w->ep_vo = out[0];
    if (!w->ep_be && outs > 1) w->ep_be = out[1];
    if (!w->ep_h2c && outs > 2) w->ep_h2c = out[2];
}

int zzp_wifi_init(struct zzp_wifi *w, struct zzp_bus *b, int dev, const uint8_t *fw, uint32_t fwlen)
{
    int fi;
    memset(w, 0, sizeof(*w));
    w->b = b;
    w->dev = dev;
    w->state = WIFI_NONE;
    fi = zzp_wifi_find(&b->dev[dev]);
    if (fi < 0) { w->step = "not a known RTL8712 adapter"; return w->state; }
    find_endpoints(w, &b->dev[dev].ifs[fi]);
    if (!w->ep_in || !w->ep_vo) { w->step = "its endpoints are not the expected ones"; return w->state; }
    if (!w->mps) w->mps = 512;
    {
        struct zzp_transport *t = zzp_transport_of(b, &b->dev[dev]);
        if (t->can_poll && !t->can_poll(t->ctx)) {
            w->step = "the USB bridge on the A314's Pi (usbbridge.py) is too old for WiFi";
            return w->state;
        }
    }
    if (!read_mac(w)) return w->state;
    w->state = WIFI_MAC;
    if (!fw || zzp_wifi_fw_check(fw, fwlen)) return w->state;
    w->state = WIFI_FAILED;
    if (!power_on(w)) return w->state;
    if (!load_fw(w, fw, fwlen)) return w->state;
    if (!post_fw_init(w)) return w->state;
    w->state = WIFI_RUNNING;
    return w->state;
}
