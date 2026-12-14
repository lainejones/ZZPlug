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

int zzp_wifi_rx_poll(struct zzp_wifi *w, uint8_t *buf)
{
    struct zzp_dev *d = DEV(w);
    struct zzp_transport *t = zzp_transport_of(w->b, d);
    struct zzp_xfer x;
    int r;
    if (w->state != WIFI_RUNNING) return XS_OFFLINE;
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
    x.data = buf;
    x.len = WIFI_RXBUF;
    w->b->xfers++;
    r = t->xfer(t->ctx, &x);
    if (r == XS_NAK || (r == XS_TIMEOUT && !x.actual)) return XS_NAK;
    if (r != XS_OK) { w->b->errors++; w->err = r; return r; }
    if (!x.actual) return XS_NAK;
    w->rx_xfers++;
    zzp_wifi_rx(w, buf, x.actual);
    return XS_OK;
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
            if (e[0] == 3 && e[1] >= 1 && !b.channel) b.channel = e[2];
            left -= (uint32_t)e[1] + 2;
            e += e[1] + 2;
        }
    }
    if (le32(p + 48) && !(b.sec & (WSEC_WPA | WSEC_WPA2))) b.sec |= WSEC_WEP;
    for (k = 0; k < w->nbss; k++)
        if (!memcmp(w->bss[k].bssid, b.bssid, 6)) { w->bss[k] = b; return; }   /* seen again: the newer one */
    if (w->nbss < WIFI_MAXBSS) w->bss[w->nbss++] = b;
}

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
        if (code == C2H_SURVEYDONE && w->scanning) { w->scanning = 0; w->scan_done = 1; w->step = "firmware running"; }
        if (!(h & 0x80000000UL)) return;
        p += len + 8;
        n -= len + 8;
    }
}

void zzp_wifi_rx(struct zzp_wifi *w, const uint8_t *buf, uint32_t len)
{
    uint32_t off = 0;
    while (off + 24 <= len) {
        uint32_t dw0 = le32(buf + off), dw1 = le32(buf + off + 4);
        uint32_t plen = dw0 & 0x3fff, info = ((dw0 >> 16) & 0x0f) * 8, step;
        if ((dw1 & 0x1ff) == 0x1ff) {           /* events: the rest of the transfer */
            if (off + 24 + info > len) { w->rx_bad++; return; }
            events(w, buf + off + 24 + info, len - off - 24 - info);
            return;
        }
        if (!plen) return;
        w->rx_frames++;                         /* a received frame: not used yet */
        step = (plen + info + 24 + 127) & ~127UL;
        off += step;
    }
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
