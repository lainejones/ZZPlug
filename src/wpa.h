/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wpa.h - the cryptography WPA2-PSK needs on the host side. Portable C,
 * checked against the published test vectors (test/wifitest.c).
 * So far: SHA-1, HMAC-SHA1, and the passphrase -> PMK step (PBKDF2).
 */
#ifndef ZZP_WPA_H
#define ZZP_WPA_H
#include <stdint.h>

struct zzp_sha1 {
    uint32_t h[5];
    uint64_t bytes;
    uint8_t  buf[64];
    int      n;
};

void zzp_sha1_init(struct zzp_sha1 *c);
void zzp_sha1_add(struct zzp_sha1 *c, const void *data, uint32_t len);
void zzp_sha1_done(struct zzp_sha1 *c, uint8_t out[20]);
void zzp_hmac_sha1(const uint8_t *key, uint32_t klen, const uint8_t *msg, uint32_t mlen, uint8_t out[20]);

/* the WPA2 pairwise master key: PBKDF2-HMAC-SHA1(passphrase, SSID, 4096, 32).
 * The passphrase is 8..63 printable characters: returns 0 (and writes
 * nothing) when it is not. */
int  zzp_wpa_pmk(const char *pass, const uint8_t *ssid, int ssidlen, uint8_t pmk[32]);

#endif
