/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifidrv.c - the ZZPlug task's side of the WiFi adapters. The firmware is
 * Realtek's rtl8712u.bin (linux-firmware), which may not be built into
 * ZZPlug: it is read from DEVS:ZZPlug/rtl8712u.bin (or the file named in
 * ENV:ZZPlug.wififw), sent, and freed again.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <exec/types.h>
#include <dos/dos.h>
#include <dos/var.h>
#include <proto/dos.h>
#include "wifi.h"
#include "wifidrv.h"

#define WIFI_MAX 2
#define FW_DEFAULT "DEVS:ZZPlug/rtl8712u.bin"

static struct zzp_wifi W[WIFI_MAX];
static int NW;
static char fwpath[128];
static char fwwhy[120];                 /* why there is no firmware, in plain words ("" = it was fine) */
static uint8_t *rxbuf;                  /* one bulk IN read (WIFI_RXBUF), while an adapter runs */
static int scan_ticks[WIFI_MAX];        /* ticks since the scan started */

#define TICKS_SCAN  500                 /* give up on a scan after 10 s (20 ms ticks) */
#define POLLS_TICK  8                   /* reads per tick at most, while something is waiting */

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
    for (i = 0; i < WIFI_MAX; i++) scan_ticks[i] = 0;
    for (i = 0; i < b->ndev && NW < WIFI_MAX; i++) {
        struct zzp_dev *u = &b->dev[i];
        if (!u->used || !u->ok || zzp_wifi_find(u) < 0) continue;
        if (!loaded) { fw = fw_load(&fwlen); loaded = 1; }
        zzp_wifi_init(&W[NW], b, i, fw, fwlen);
        NW++;
    }
    free(fw);
    if (NW && !rxbuf) rxbuf = (uint8_t *)malloc(WIFI_RXBUF);
}

void zzw_tick(void)
{
    int k, n;
    for (k = 0; k < NW; k++) {
        struct zzp_wifi *w = &W[k];
        if (w->state != WIFI_RUNNING || !w->scanning || !rxbuf) continue;
        for (n = 0; n < POLLS_TICK && w->scanning; n++)
            if (zzp_wifi_rx_poll(w, rxbuf) != XS_OK) break;
        if (w->scanning && ++scan_ticks[k] >= TICKS_SCAN) {
            w->scanning = 0;
            w->scan_done = 1;
            w->step = "the scan did not finish in 10 seconds";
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
    if (arg == 2) {
        const struct zzp_dev *u = &w->b->dev[w->dev];
        const char *nm = zzp_wifi_name(u);
        if (!buf) return 0;
        sprintf(line, "adapter\t%s\t%02X:%02X:%02X:%02X:%02X:%02X\t%s\n", nm ? nm : "RTL8712",
                w->mac[0], w->mac[1], w->mac[2], w->mac[3], w->mac[4], w->mac[5], w->scanning ? "scanning" : "ready");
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
        case WIFI_RUNNING: sprintf(s + strlen(s), "WiFi, MAC %s, ready (not connected)", m); break;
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
