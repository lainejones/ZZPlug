/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifi.h - Realtek RTL8712/8188SU/8191SU/8192SU USB WiFi adapters (the
 * D-Link DWA-131 rev A1, 07D1:3303, among them). Portable C over the core's
 * transport, like msd.c: the host tests run it against a simulated chip.
 * Milestone 1: power the chip up, read its MAC address from the eFuse and
 * start Realtek's firmware (rtl8712u.bin, loaded from a file by the caller).
 * See docs/wifi-design.md. Reference: Linux drivers/staging/rtl8712 (r8712u).
 */
#ifndef ZZP_WIFI_H
#define ZZP_WIFI_H
#include <stdint.h>
#include "core.h"
#include "wpa.h"

/* registers (the chip's own 32-bit addresses; USB reaches the low 16 bits) */
#define R8712_SYSCFG      0x10250000UL
#define R8712_SYS_ISO_CTRL (R8712_SYSCFG + 0x00)
#define R8712_SYS_FUNC_EN (R8712_SYSCFG + 0x02)
#define R8712_PMC_FSM     (R8712_SYSCFG + 0x04)
#define R8712_SYS_CLKR    (R8712_SYSCFG + 0x08)
#define R8712_EE_9346CR   (R8712_SYSCFG + 0x0A)
#define R8712_AFE_MISC    (R8712_SYSCFG + 0x10)
#define R8712_SPS0_CTRL   (R8712_SYSCFG + 0x11)
#define R8712_SPS1_CTRL   (R8712_SYSCFG + 0x18)
#define R8712_LDOA15_CTRL (R8712_SYSCFG + 0x20)
#define R8712_LDOV12D_CTRL (R8712_SYSCFG + 0x21)
#define R8712_AFE_XTAL_CTRL (R8712_SYSCFG + 0x26)
#define R8712_AFE_PLL_CTRL (R8712_SYSCFG + 0x28)
#define R8712_EFUSE_CTRL  (R8712_SYSCFG + 0x30)
#define R8712_EFUSE_TEST  (R8712_SYSCFG + 0x34)
#define R8712_EFUSE_CLK   (R8712_SYSCFG + 0x2F8)
#define R8712_CR          (R8712_SYSCFG + 0x40)
#define R8712_TCR         (R8712_SYSCFG + 0x44)
#define R8712_RCR         (R8712_SYSCFG + 0x48)

/* TCR bits during the firmware upload */
#define TCR_IMEM_CODE_DONE 0x01
#define TCR_IMEM_CHK_RPT   0x02
#define TCR_EMEM_CODE_DONE 0x04
#define TCR_EMEM_CHK_RPT   0x08
#define TCR_DMEM_CODE_DONE 0x10
#define TCR_IMEM_RDY       0x20
#define TCR_FWRDY          0x80

#define EE_9346SEL  0x10        /* boots from an EEPROM (else the eFuse) */
#define EE_AUTOLOAD 0x20        /* its contents were loaded */

#define R8712_TXDESC  32
#define R8712_FWHDR   32        /* the file's header before fw_priv */
#define R8712_FWPRIV  48
#define R8712_FWPIECE 49152     /* the most one TX descriptor carries */

/* firmware commands (H2C) and events (C2H) used so far */
#define H2C_JOINBSS    14
#define H2C_DISCONNECT 15
#define H2C_SETOPMODE  17
#define H2C_SITESURVEY 18
#define H2C_SETAUTH    19
#define H2C_SETKEY     20
#define H2C_SETSTAKEY  21
#define C2H_SURVEY      8
#define C2H_SURVEYDONE  9
#define C2H_JOINBSS    10
#define C2H_DELSTA     12

/* the link (zzp_wifi.link) */
#define LINK_DOWN     0
#define LINK_SCANNING 1         /* looking for the network to join */
#define LINK_JOINING  2         /* JoinBss sent */
#define LINK_KEYS     3         /* associated; the WPA2 handshake runs */
#define LINK_UP       4         /* joined (open), or keys installed */
#define LINK_FAILED   5         /* see link_why */

#define WIFI_RAWMAX   900       /* a survey record: 116 bytes + its elements */

#define WIFI_RXBUF   9216       /* one bulk IN read; a longer transfer takes several */
#define WIFI_MAXBSS  40

/* what a network asks for (bits of zzp_bss.sec) */
#define WSEC_WEP     0x01       /* privacy without WPA/RSN */
#define WSEC_WPA     0x02       /* WPA (the vendor IE) */
#define WSEC_WPA2    0x04       /* RSN */
#define WSEC_PSK     0x08       /* key management: pre-shared key */
#define WSEC_8021X   0x10       /* key management: enterprise */
#define WSEC_SAE     0x20       /* key management: WPA3-Personal */
#define WSEC_CCMP    0x40       /* pairwise cipher CCMP (AES) offered */
#define WSEC_TKIP    0x80       /* pairwise cipher TKIP offered */

struct zzp_bss {
    uint8_t bssid[6];
    char    ssid[33];           /* "" = hidden */
    uint8_t channel;
    uint8_t signal;             /* 0..100, as the firmware reports it */
    uint8_t sec;                /* WSEC_* */
};

/* where milestone 1 got to */
#define WIFI_NONE     0
#define WIFI_MAC      1         /* MAC read; no firmware (file missing or bad) */
#define WIFI_FAILED   2         /* the firmware did not start: see step */
#define WIFI_RUNNING  3

struct zzp_wifi {
    struct zzp_bus *b;
    int dev;                    /* index in the bus */
    uint8_t ep_in, ep_vo, ep_be, ep_h2c;    /* endpoint numbers, with bit 7 for IN */
    uint16_t mps;
    uint8_t cut;                /* chip cut: 1..3 */
    uint8_t ee;                 /* EE_9346CR as read */
    uint8_t efuse[128];         /* the eFuse map (0xff = not written) */
    uint8_t mac[6];
    uint8_t mac_ok;
    int state;                  /* WIFI_* */
    uint16_t fw_version;
    uint16_t tcr;               /* TCR at the last step */
    int err;                    /* XS_* of the last failed transfer */
    const char *step;           /* the step that failed, or the last one done */
    uint32_t regops;            /* register reads and writes done */
    /* firmware commands and events */
    uint8_t h2c_seq, evt_seq;
    uint8_t scanning;           /* a site survey was asked for and has not finished */
    uint8_t scan_done;          /* a survey finished (the list below is its result) */
    int nbss;
    struct zzp_bss bss[WIFI_MAXBSS];
    uint32_t rx_xfers, rx_events, rx_frames, rx_bad, events_lost;
    /* joining */
    int link;                   /* LINK_* */
    const char *link_why;       /* a failure, in plain words */
    char want_ssid[33];
    uint8_t want_pmk[32];
    int want_open;
    uint8_t seed[20];
    uint8_t target[WIFI_RAWMAX];    /* the survey record of the network to join (strongest) */
    uint32_t target_len;
    int target_signal;
    uint8_t target_channel;
    uint8_t bssid[6], channel;
    uint8_t qos;                /* the AP does 802.11n: WMM and HT asked for in the join */
    int join_res;
    uint8_t join_raw[48];       /* the start of the last join answer (for LIST VERBOSE) */
    uint32_t join_raw_len;
    uint8_t join_due;           /* the scan found the network: join on the next zzp_wifi_join_due() */
    uint8_t avoid[4][7];        /* access point + channel that gave no beacon: tried last */
    int navoid;
    /* the last events other than survey results, and the firmware's own messages */
    uint8_t evlog[16];          /* codes, oldest first */
    int nevlog;
    char fwmsg[4][64];          /* its debug text (event 19), newest last */
    int nfwmsg;
    struct zzp_wpa wpa;
    uint32_t tx_frames, eapol_in, eapol_out, joins;
    /* data frames */
    uint8_t keys_in;            /* the pairwise key is in the chip: frames go out encrypted */
    uint64_t tx_pn;             /* the CCMP packet number of the next frame */
    void (*deliver)(void *ctx, const uint8_t *eth, uint32_t len);   /* a received frame, as Ethernet */
    void *deliver_ctx;
    uint8_t rxeth[14 + 2304];   /* the frame being delivered */
    uint8_t crypt[2304 + 16];   /* software CCMP, both ways */
    uint32_t rx_swdec, rx_badmic;
    uint32_t rx_data, rx_dropped, tx_data;
    uint32_t rx_unicast, rx_group;  /* data frames to us / to everyone */
    uint8_t drop_head[24];      /* the last dropped frame: its frame control and the bytes after its header */
    uint32_t drop_len, drop_why;
};

int  zzp_wifi_find(const struct zzp_dev *d);    /* a known RTL8712-family adapter: its interface index, -1 none */
const char *zzp_wifi_name(const struct zzp_dev *d);   /* "D-Link DWA-131 rev A1", or NULL */
/* power the chip up and read its MAC; then, when fw is not NULL, start the
 * firmware. Returns the new state (WIFI_*). */
int  zzp_wifi_init(struct zzp_wifi *w, struct zzp_bus *b, int dev, const uint8_t *fw, uint32_t fwlen);
/* what is wrong with a firmware file, in plain words (NULL = fine) */
const char *zzp_wifi_fw_check(const uint8_t *fw, uint32_t len);

/* after the firmware: send one command (code H2C_*, its parameters as the firmware wants them) */
int  zzp_wifi_h2c(struct zzp_wifi *w, uint8_t code, const void *parm, uint32_t len);
/* start a site survey (active scan of every channel); the results come in as events */
int  zzp_wifi_scan_start(struct zzp_wifi *w);
/* look once whether the chip has sent something (buf: WIFI_RXBUF bytes): XS_OK when a
 * transfer came in and was taken apart, XS_NAK when there was nothing */
int  zzp_wifi_rx_poll(struct zzp_wifi *w, uint8_t *buf);
/* take one received transfer apart (exported for the tests) */
void zzp_wifi_rx(struct zzp_wifi *w, const uint8_t *buf, uint32_t len);
/* join the network ssid: pmk = its WPA2 key, NULL for an open network;
 * seed = 20 bytes of randomness (the SNonce). Scans first when the last scan
 * did not see it. Progress is in w->link. */
int  zzp_wifi_connect(struct zzp_wifi *w, const char *ssid, const uint8_t *pmk, const uint8_t seed[20]);
int  zzp_wifi_disconnect(struct zzp_wifi *w);
/* after a scan for a join: send the join now (call it a little after the scan ends) */
void zzp_wifi_join_due(struct zzp_wifi *w);
/* send one frame: dst, Ethernet type, payload (an IP packet, ARP, EAPOL ...).
 * Made an 802.11 data frame to the AP, encrypted once the keys are in. */
int  zzp_wifi_send(struct zzp_wifi *w, const uint8_t dst[6], uint16_t ethertype, const uint8_t *data, uint32_t len);
const char *zzp_wifi_link_name(int link);
int  zzp_wifi_is_dhcp(uint16_t ethertype, const uint8_t *p, uint32_t len);   /* a DHCP request? */
int  zzp_wifi_retry_ticks(int link, int drops);  /* 20 ms ticks until the next join */
/* "WPA2-PSK", "WPA2/WPA3", "open", ... */
void zzp_wifi_sec_text(uint8_t sec, char *out);

/* register access (exported for the tests) */
int  zzp_wifi_read(struct zzp_wifi *w, uint32_t reg, int size, uint32_t *val);
int  zzp_wifi_write(struct zzp_wifi *w, uint32_t reg, int size, uint32_t val);

#endif
