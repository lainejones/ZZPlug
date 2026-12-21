/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifidrv.c - the ZZPlug task's side of the WiFi adapters. The firmware is
 * Realtek's rtl8712u.bin (linux-firmware), which may not be built into
 * ZZPlug: it is read from DEVS:ZZPlug/rtl8712u.bin (or the file named in
 * ENV:ZZPlug.wififw), sent, and freed again. Then it joins the networks
 * saved with ZZWiFi (ENV:ZZPlug.wifi: "psk <64 hex>\t<name>" or
 * "open\t<name>"), the first one that is found, and joins again when the
 * connection drops.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <exec/types.h>
#include <dos/dos.h>
#include <dos/var.h>
#include <dos/datetime.h>
#include <exec/execbase.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "wifi.h"
#include "wifidrv.h"
#include "wifidev.h"

#define WIFI_MAX 2
#define FW_DEFAULT "DEVS:ZZPlug/rtl8712u.bin"

static struct zzp_wifi W[WIFI_MAX];
static int NW;
static char fwpath[128];
static char fwwhy[120];                 /* why there is no firmware, in plain words ("" = it was fine) */
static uint8_t *rxbuf;                  /* one bulk IN read (WIFI_RXBUF), while an adapter runs */
static int scan_ticks[WIFI_MAX];        /* ticks since the scan started */

#define TICKS_SCAN  500                 /* give up on a scan after 10 s (20 ms ticks) */
#define TICKS_STEP  500                 /* the join's answer, and the key exchange: 10 s each */
#define TICKS_HELD  25                  /* joined this long (half a second): send the DHCP request kept meanwhile */
#define TICKS_HOLDS 1500                /* joined for 30 s: the connection holds */
#define TICKS_IDLE  5                   /* joined: look for frames every 100 ms */
#define POLLS_TICK  8                   /* reads per tick at most, while something is waiting */

/* the saved networks (ZZWiFi) */
#define MAXNET 16
struct net { char ssid[33]; int open; uint8_t pmk[32]; };
static struct net nets[MAXNET];
static int nnets;
static int try_net[WIFI_MAX];           /* which saved network is being tried */
static int link_ticks[WIFI_MAX];        /* ticks in the present link state */
static int last_link[WIFI_MAX];
static int drops[WIFI_MAX];             /* times the network dropped us since the connection last held */
static char joined[WIFI_MAX][33];       /* the name of the network joined (or being joined) */

static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* read ENV:ZZPlug.wifi (else ENVARC:) */
static void nets_load(void)
{
    static const char *const at[] = { "ENV:ZZPlug.wifi", "ENVARC:ZZPlug.wifi" };
    char line[160];
    int i, k;
    FILE *f = NULL;
    memset(nets, 0, sizeof(nets));
    nnets = 0;
    for (i = 0; i < 2 && !f; i++) f = fopen(at[i], "r");
    if (!f) return;
    while (nnets < MAXNET && fgets(line, sizeof(line), f)) {
        struct net *n = &nets[nnets];
        char *tab = strchr(line, '\t'), *e;
        int ok = 0;
        if (!tab || line[0] == '#') continue;
        if ((e = strchr(tab, '\n'))) *e = 0;
        if (!strncmp(line, "open", 4)) { n->open = 1; ok = 1; }
        else if (!strncmp(line, "psk ", 4) && tab - line == 4 + 64) {
            ok = 1;
            for (k = 0; k < 32; k++) {
                int a = hexv(line[4 + k * 2]), b = hexv(line[5 + k * 2]);
                if (a < 0 || b < 0) ok = 0;
                n->pmk[k] = (uint8_t)(a * 16 + b);
            }
        }
        strncpy(n->ssid, tab + 1, 32);
        n->ssid[32] = 0;
        if (ok && n->ssid[0]) nnets++; else memset(n, 0, sizeof(*n));
    }
    memset(line, 0, sizeof(line));
    fclose(f);
}

/* ---- for zzwifi.device ---- */

static void deliver(void *ctx, const uint8_t *eth, uint32_t len)
{
    (void)ctx;
    wifidev_rx(eth, len);
}

int zzw_dev_mac(uint8_t mac[6])
{
    if (!NW || !W[0].mac_ok) return 0;
    memcpy(mac, W[0].mac, 6);
    return 1;
}

int zzw_dev_send(const uint8_t dst[6], uint16_t type, const uint8_t *data, uint32_t len)
{
    if (!NW || W[0].state != WIFI_RUNNING || W[0].link != LINK_UP) return XS_OFFLINE;
    return zzp_wifi_send(&W[0], dst, type, data, len);
}

/* 20 bytes that differ every time: the clock, the beam, the scheduler's counters */
static void seed_make(uint8_t *seed, int k)
{
    struct DateStamp ds;
    volatile UWORD *vhpos = (volatile UWORD *)0xDFF006;
    ULONG v[5];
    int i;
    DateStamp(&ds);
    v[0] = (ULONG)ds.ds_Tick ^ ((ULONG)ds.ds_Minute << 12);
    v[1] = ((ULONG)*vhpos << 16) | *vhpos;
    v[2] = SysBase->IdleCount ^ (SysBase->DispCount << 8);
    v[3] = (ULONG)W[k].regops ^ ((ULONG)W[k].b->xfers << 10) ^ (ULONG)FindTask(NULL);
    v[4] = ((ULONG)*vhpos << 16) ^ (ULONG)ds.ds_Days;
    for (i = 0; i < 5; i++) {
        seed[i * 4] = (uint8_t)(v[i] >> 24); seed[i * 4 + 1] = (uint8_t)(v[i] >> 16);
        seed[i * 4 + 2] = (uint8_t)(v[i] >> 8); seed[i * 4 + 3] = (uint8_t)v[i];
    }
}

/* join the saved network number try_net[k] */
static void join_next(int k)
{
    struct zzp_wifi *w = &W[k];
    uint8_t seed[20];
    struct net *n;
    if (!nnets || w->state != WIFI_RUNNING) return;
    if (try_net[k] >= nnets) try_net[k] = 0;
    n = &nets[try_net[k]];
    seed_make(seed, k);
    strcpy(joined[k], n->ssid);
    zzp_wifi_connect(w, n->ssid, n->open ? NULL : n->pmk, seed);
    link_ticks[k] = 0;
}

static uint8_t *fw_load(uint32_t *len)
{
    FILE *f;
    long n;
    uint8_t *p;
    const char *bad;
    char v[120];
    strcpy(fwpath, FW_DEFAULT);
    if (GetVar((STRPTR)"ZZPlug.wififw", (STRPTR)v, sizeof(v), 0) > 0 && v[0]) strcpy(fwpath, v);
    fwwhy[0] = 0;
    if (!(f = fopen(fwpath, "rb"))) { sprintf(fwwhy, "no firmware: %s is missing", fwpath); return NULL; }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 300000 || !(p = (uint8_t *)malloc((size_t)n))) {
        fclose(f);
        sprintf(fwwhy, "no firmware: %s could not be read", fwpath);
        return NULL;
    }
    if (fread(p, 1, (size_t)n, f) != (size_t)n) {
        fclose(f); free(p);
        sprintf(fwwhy, "no firmware: %s could not be read", fwpath);
        return NULL;
    }
    fclose(f);
    if ((bad = zzp_wifi_fw_check(p, (uint32_t)n))) {
        free(p);
        sprintf(fwwhy, "no firmware: %s is not usable (%s)", fwpath, bad);
        return NULL;
    }
    *len = (uint32_t)n;
    return p;
}

void zzw_after_scan(struct zzp_bus *b)
{
    uint8_t *fw = NULL;
    uint32_t fwlen = 0;
    int i, loaded = 0;
    NW = 0;
    for (i = 0; i < WIFI_MAX; i++) { scan_ticks[i] = 0; try_net[i] = 0; link_ticks[i] = 0; last_link[i] = LINK_DOWN; drops[i] = 0; joined[i][0] = 0; }
    for (i = 0; i < b->ndev && NW < WIFI_MAX; i++) {
        struct zzp_dev *u = &b->dev[i];
        if (!u->used || !u->ok || zzp_wifi_find(u) < 0) continue;
        if (!loaded) { fw = fw_load(&fwlen); loaded = 1; }
        zzp_wifi_init(&W[NW], b, i, fw, fwlen);
        W[NW].deliver = deliver;
        NW++;
    }
    free(fw);
    wifidev_set_link(0);                        /* (re)starting: not joined */
    if (NW && !rxbuf) rxbuf = (uint8_t *)malloc(WIFI_RXBUF);
    if (NW) {
        nets_load();
        for (i = 0; i < NW; i++) join_next(i);
    }
}

int zzw_count(void) { return NW; }

void zzw_tick(void)
{
    int k, n;
    for (k = 0; k < NW; k++) {
        struct zzp_wifi *w = &W[k];
        int busy;
        if (w->state != WIFI_RUNNING || !rxbuf) continue;
        if (k == 0) wifidev_set_link(w->link == LINK_UP);
        if (w->link != last_link[k]) {
            if (w->link == LINK_DOWN) drops[k]++;
            last_link[k] = w->link;
            link_ticks[k] = 0;
        } else link_ticks[k]++;
        if (w->link == LINK_UP) {
            if (k == 0 && link_ticks[k] == TICKS_HELD) wifidev_send_held();
            if (link_ticks[k] == TICKS_HOLDS) drops[k] = 0;
        }
        busy = w->scanning || w->link == LINK_SCANNING || w->link == LINK_JOINING || w->link == LINK_KEYS;
        if (busy || (w->link == LINK_UP && (wifidev_in_use() || link_ticks[k] % TICKS_IDLE == 0)))
            for (n = 0; n < POLLS_TICK; n++)
                if (zzp_wifi_rx_poll(w, rxbuf) != XS_OK) break;
        if (w->scanning && ++scan_ticks[k] >= TICKS_SCAN) {
            w->scanning = 0;
            w->scan_done = 1;
            w->step = "the scan did not finish in 10 seconds";
            if (w->link == LINK_SCANNING) { w->link = LINK_FAILED; w->link_why = "the scan did not finish"; }
        }
        if (w->join_due && w->link == LINK_SCANNING && link_ticks[k] >= 0) {
            static int due_ticks[WIFI_MAX];
            if (++due_ticks[k] >= 25) { due_ticks[k] = 0; zzp_wifi_join_due(w); }     /* half a second after the scan */
        }
        if (w->link == LINK_JOINING && link_ticks[k] >= TICKS_STEP) { w->link = LINK_FAILED; w->link_why = "no answer to the join"; }
        if (w->link == LINK_KEYS && link_ticks[k] >= TICKS_STEP) {
            w->link = LINK_FAILED;
            w->link_why = w->wpa.bad_mic ? "the key exchange failed: wrong passphrase?" : "the key exchange did not finish: is the passphrase right?";
        }
        /* not found: the next saved network at once; else try again later */
        if (w->link == LINK_FAILED && w->link_why && strstr(w->link_why, "not found") && try_net[k] + 1 < nnets) {
            try_net[k]++;
            join_next(k);
        } else if ((w->link == LINK_FAILED || w->link == LINK_DOWN) && nnets &&
                   (link_ticks[k] >= zzp_wifi_retry_ticks(w->link, drops[k]) || (w->link_why && strstr(w->link_why, "no beacon") && link_ticks[k] >= 100))) {
            try_net[k] = 0;
            join_next(k);
        }
    }
}

static int bss_cmp(const void *a, const void *b)
{
    return (int)((const struct zzp_bss *)b)->signal - (int)((const struct zzp_bss *)a)->signal;
}

/* add to buf without running over it */
static void cat(char *buf, unsigned long len, const char *s)
{
    unsigned long u = strlen(buf);
    while (*s && u + 1 < len) buf[u++] = *s++;
    buf[u] = 0;
}

int zzw_msg(long arg, char *buf, unsigned long len)
{
    char line[160], sec[40], m[20];
    struct zzp_wifi *w = NW ? &W[0] : NULL;
    struct zzp_bss list[WIFI_MAXBSS];
    int k, r;
    if (buf && len) buf[0] = 0;
    if (!w) { if (buf) cat(buf, len, "No WiFi adapter that ZZPlug knows is plugged in.\n"); return -1; }
    if (w->state != WIFI_RUNNING) {
        if (buf) {
            cat(buf, len, "The WiFi adapter is not ready: ");
            cat(buf, len, w->state == WIFI_MAC ? (fwwhy[0] ? fwwhy : "no firmware") : w->step ? w->step : "?");
            cat(buf, len, "\n");
        }
        return -1;
    }
    if (arg >= 0x01000000L || arg < 0) {        /* a test: an ARP probe for this IPv4 address over the WiFi */
        static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
        uint8_t a[28];
        ULONG ip = (ULONG)arg;
        memset(a, 0, sizeof(a));
        a[1] = 1; a[2] = 8; a[4] = 6; a[5] = 4; a[7] = 1;   /* Ethernet, IPv4, request */
        memcpy(a + 8, w->mac, 6);                           /* sender: us, IP 0.0.0.0 (a probe) */
        a[24] = (uint8_t)(ip >> 24); a[25] = (uint8_t)(ip >> 16); a[26] = (uint8_t)(ip >> 8); a[27] = (uint8_t)ip;
        wifidev_note_out(bc, 0x0806, a, 28);
        r = zzw_dev_send(bc, 0x0806, a, 28);
        if (buf) { sprintf(line, "ARP probe sent: %s; the answer shows in ZZPlug LIST VERBOSE\n", zzp_status_name(r)); cat(buf, len, line); }
        return r == XS_OK ? 0 : -1;
    }
    if (arg == 3) {                             /* ZZWiFi saved: read the networks again and join */
        nets_load();
        try_net[0] = 0;
        if (w->link != LINK_DOWN) zzp_wifi_disconnect(w);
        join_next(0);
        return 0;
    }
    if (arg == 2) {
        const struct zzp_dev *u = &w->b->dev[w->dev];
        const char *nm = zzp_wifi_name(u);
        if (!buf) return 0;
        sprintf(line, "adapter\t%s\t%02X:%02X:%02X:%02X:%02X:%02X\t%s%s%.32s\n", nm ? nm : "RTL8712",
                w->mac[0], w->mac[1], w->mac[2], w->mac[3], w->mac[4], w->mac[5], zzp_wifi_link_name(w->link),
                joined[0][0] && w->link != LINK_DOWN ? " " : "", w->link != LINK_DOWN ? joined[0] : "");
        cat(buf, len, line);
        if (w->scanning || !w->scan_done) return w->scanning ? 1 : 0;
        memcpy(list, w->bss, sizeof(list[0]) * (size_t)w->nbss);
        qsort(list, (size_t)w->nbss, sizeof(list[0]), bss_cmp);
        for (k = 0; k < w->nbss; k++) {
            const struct zzp_bss *b = &list[k];
            sprintf(line, "%d\t%d\t%d\t%02X:%02X:%02X:%02X:%02X:%02X\t%s\n", b->signal, b->channel, b->sec,
                    b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3], b->bssid[4], b->bssid[5], b->ssid);
            cat(buf, len, line);
        }
        return 0;
    }
    if (arg == 0) {
        if (w->scanning) return 0;              /* already at it */
        scan_ticks[0] = 0;
        r = zzp_wifi_scan_start(w);
        if (r != XS_OK) {
            if (buf) { sprintf(line, "The scan could not be started (%s).\n", zzp_status_name(r)); cat(buf, len, line); }
            return -1;
        }
        return 0;
    }
    if (w->scanning) return 1;
    if (!buf) return 0;
    sprintf(line, "WiFi: %s%s%.32s%s%s\n", zzp_wifi_link_name(w->link), joined[0][0] && w->link != LINK_DOWN ? " " : "",
            w->link != LINK_DOWN ? joined[0] : "", w->link_why ? ": " : "", w->link_why ? w->link_why : "");
    cat(buf, len, line);
    if (!nnets) cat(buf, len, "No networks saved: choose one in ZZWiFi (SYS:Prefs).\n");
    if (!w->scan_done) { cat(buf, len, "No scan yet: ZZPlug WIFI SCAN\n"); return 0; }
    memcpy(list, w->bss, sizeof(list[0]) * (size_t)w->nbss);
    qsort(list, (size_t)w->nbss, sizeof(list[0]), bss_cmp);
    sprintf(line, "%d network%s found%s\n", w->nbss, w->nbss == 1 ? "" : "s",
            w->step && strstr(w->step, "did not finish") ? " (the scan did not finish)" : "");
    cat(buf, len, line);
    if (w->nbss) cat(buf, len, "  Signal Ch  Security           BSSID              Name\n");
    for (k = 0; k < w->nbss; k++) {
        const struct zzp_bss *b = &list[k];
        zzp_wifi_sec_text(b->sec, sec);
        sprintf(m, "%02X:%02X:%02X:%02X:%02X:%02X", b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3], b->bssid[4], b->bssid[5]);
        sprintf(line, "  %4d%%  %2d  %-18s %s  %s\n", b->signal, b->channel, sec, m, b->ssid[0] ? b->ssid : "(hidden)");
        cat(buf, len, line);
    }
    return 0;
}

static void mac_text(const struct zzp_wifi *w, char *s)
{
    sprintf(s, "%02X:%02X:%02X:%02X:%02X:%02X", w->mac[0], w->mac[1], w->mac[2], w->mac[3], w->mac[4], w->mac[5]);
}

int zzw_status(int dev, char *s)
{
    char m[20];
    int k;
    for (k = 0; k < NW; k++) {
        const struct zzp_wifi *w = &W[k];
        if (w->dev != dev) continue;
        if (s[0]) strcat(s, ", ");
        if (w->mac_ok) mac_text(w, m);
        switch (w->state) {
        case WIFI_RUNNING: sprintf(s + strlen(s), "WiFi, %s%s%.32s", zzp_wifi_link_name(w->link), w->link == LINK_UP || w->link == LINK_KEYS || w->link == LINK_JOINING ? " " : "", w->link == LINK_UP || w->link == LINK_KEYS || w->link == LINK_JOINING ? joined[k] : ""); break;
        case WIFI_MAC:     sprintf(s + strlen(s), "WiFi, MAC %s, no firmware", m); break;
        case WIFI_FAILED:  sprintf(s + strlen(s), "WiFi, MAC %s, the firmware did not start", m); break;
        default:           strcat(s, "WiFi, could not be read"); break;
        }
        return 1;
    }
    return 0;
}

void zzw_write(FILE *f)
{
    char m[20];
    int k;
    for (k = 0; k < NW; k++) {
        const struct zzp_wifi *w = &W[k];
        const struct zzp_dev *u = &w->b->dev[w->dev];
        const char *name = zzp_wifi_name(u);
        fprintf(f, "  WiFi %d: %s on address %d", k, name ? name : "RTL8712", u->addr);
        if (w->mac_ok) { mac_text(w, m); fprintf(f, ", MAC %s", m); }
        fprintf(f, "\n    RTL8712 cut %c, %s, endpoints in %02X, out %02X/%02X/%02X; %lu register operations\n",
                'A' + w->cut - 1, (w->ee & EE_9346SEL) ? "EEPROM" : "eFuse", w->ep_in, w->ep_vo, w->ep_be, w->ep_h2c,
                (unsigned long)w->regops);
        switch (w->state) {
        case WIFI_RUNNING:
            fprintf(f, "    firmware %04X running (from %s)%s\n", w->fw_version, fwpath, w->scanning ? ", scanning" : "");
            fprintf(f, "    %s%s%.32s%s%s; %u joins, EAPOL %lu in / %lu out, %lu frames sent\n", zzp_wifi_link_name(w->link),
                    w->link != LINK_DOWN && joined[k][0] ? " " : "", w->link != LINK_DOWN ? joined[k] : "",
                    w->link_why ? ": " : "", w->link_why ? w->link_why : "", (unsigned)w->joins,
                    (unsigned long)w->eapol_in, (unsigned long)w->eapol_out, (unsigned long)w->tx_frames);
            if (w->link == LINK_UP || w->link == LINK_KEYS)
                fprintf(f, "    access point %02X:%02X:%02X:%02X:%02X:%02X, channel %d, association %d%s\n",
                        w->bssid[0], w->bssid[1], w->bssid[2], w->bssid[3], w->bssid[4], w->bssid[5], w->channel, w->join_res,
                        w->want_open ? ", open" : ", WPA2-PSK (CCMP)");
            if (w->nevlog) {
                int i;
                fprintf(f, "    last events:");
                for (i = 0; i < w->nevlog; i++) fprintf(f, " %d", w->evlog[i]);
                fputc('\n', f);
            }
            { int i; for (i = 0; i < w->nfwmsg; i++) fprintf(f, "    firmware says: %s\n", w->fwmsg[i]); }
            if (w->join_raw_len) {
                uint32_t i;
                fprintf(f, "    last join answer (%lu bytes, result %d):", (unsigned long)w->join_raw_len, w->join_res);
                for (i = 0; i < w->join_raw_len && i < 40; i++) fprintf(f, " %02X", w->join_raw[i]);
                fputc('\n', f);
            }
            if (w->link == LINK_UP || w->rx_data || w->tx_data) {
                char dl[200];
                fprintf(f, "    data: %lu frames in (%lu to us, %lu to all), %lu out, %lu dropped; CCMP packet number %lu\n", (unsigned long)w->rx_data,
                        (unsigned long)w->rx_unicast, (unsigned long)w->rx_group,
                        (unsigned long)w->tx_data, (unsigned long)w->rx_dropped, (unsigned long)w->tx_pn);
                if (w->rx_dropped) {
                    int i;
                    fprintf(f, "    last dropped (%s, %lu bytes): fc %02X%02X, after the header:", w->drop_why == 2 ? "A-MSDU" : "no LLC/SNAP",
                            (unsigned long)w->drop_len, w->drop_head[1], w->drop_head[0]);
                    for (i = 2; i < 24; i++) fprintf(f, " %02X", w->drop_head[i]);
                    fputc('\n', f);
                }
                wifidev_status(dl);
                fprintf(f, "    %s\n", dl);
                { int i; for (i = 0; wifidev_log(i, dl); i++) fprintf(f, "      %s\n", dl); }
            }
            if (w->rx_xfers || w->h2c_seq)
                fprintf(f, "    %u commands sent; %lu reads in, %lu events (%lu lost), %lu frames, %lu bad; last scan: %d networks\n",
                        (unsigned)w->h2c_seq, (unsigned long)w->rx_xfers, (unsigned long)w->rx_events, (unsigned long)w->events_lost,
                        (unsigned long)w->rx_frames, (unsigned long)w->rx_bad, w->nbss);
            break;
        case WIFI_MAC:
            fprintf(f, "    %s\n", fwwhy[0] ? fwwhy : "no firmware");
            break;
        case WIFI_FAILED:
            fprintf(f, "    the firmware did not start: stopped at %s (TCR %04X%s%s)\n", w->step ? w->step : "?", w->tcr,
                    w->err ? ", " : "", w->err ? zzp_status_name(w->err) : "");
            break;
        default:
            fprintf(f, "    could not be read: %s%s%s\n", w->step ? w->step : "?", w->err ? ", " : "", w->err ? zzp_status_name(w->err) : "");
        }
    }
}
