/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wpa.c - SHA-1 (FIPS 180), HMAC (RFC 2104) and PBKDF2 (RFC 2898) as WPA2
 * uses them. Small and portable rather than fast: the PMK is worked out
 * once per network and kept.
 */
#include <string.h>
#include "wpa.h"

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

/* one 64-byte block: four plain loops (no test per round) and the message
 * schedule kept in 16 words, which a 68020 does several times faster than the
 * textbook form; PBKDF2 runs this 16,384 times */
#define W(i) (w[(i) & 15] = ROL(w[((i) + 13) & 15] ^ w[((i) + 8) & 15] ^ w[((i) + 2) & 15] ^ w[(i) & 15], 1))
#define STEP(f, k, x) do { t = ROL(a, 5) + (f) + e + (k) + (x); e = d; d = cc; cc = ROL(b, 30); b = a; a = t; } while (0)

static void block(struct zzp_sha1 *c, const uint8_t *p)
{
    uint32_t w[16], a, b, cc, d, e, t;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4];
    for (i = 0; i < 16; i++) STEP(d ^ (b & (cc ^ d)), 0x5A827999UL, w[i]);
    for (; i < 20; i++)      STEP(d ^ (b & (cc ^ d)), 0x5A827999UL, W(i));
    for (; i < 40; i++)      STEP(b ^ cc ^ d, 0x6ED9EBA1UL, W(i));
    for (; i < 60; i++)      STEP((b & cc) | (d & (b | cc)), 0x8F1BBCDCUL, W(i));
    for (; i < 80; i++)      STEP(b ^ cc ^ d, 0xCA62C1D6UL, W(i));
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

/* PBKDF2's inner loop: the HMAC of a 20-byte message is always one padded
 * block, so it is built in place, without the general buffering */
static void block20(const struct zzp_sha1 *start, const uint8_t in[20], uint8_t out[20])
{
    struct zzp_sha1 c = *start;
    uint8_t m[64];
    int i;
    memcpy(m, in, 20);
    m[20] = 0x80;
    memset(m + 21, 0, 64 - 21 - 2);
    m[62] = (uint8_t)((64 + 20) * 8 >> 8);    /* 672 bits: the pad block plus 20 bytes */
    m[63] = (uint8_t)((64 + 20) * 8);
    block(&c, m);
    for (i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(c.h[i] >> 24); out[i * 4 + 1] = (uint8_t)(c.h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c.h[i] >> 8); out[i * 4 + 3] = (uint8_t)c.h[i];
    }
}

void zzp_sha1_init(struct zzp_sha1 *c)
{
    c->h[0] = 0x67452301UL; c->h[1] = 0xEFCDAB89UL; c->h[2] = 0x98BADCFEUL; c->h[3] = 0x10325476UL; c->h[4] = 0xC3D2E1F0UL;
    c->bytes = 0;
    c->n = 0;
}

void zzp_sha1_add(struct zzp_sha1 *c, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    c->bytes += len;
    while (len) {
        uint32_t k = 64 - (uint32_t)c->n;
        if (k > len) k = len;
        memcpy(c->buf + c->n, p, k);
        c->n += (int)k; p += k; len -= k;
        if (c->n == 64) { block(c, c->buf); c->n = 0; }
    }
}

void zzp_sha1_done(struct zzp_sha1 *c, uint8_t out[20])
{
    uint64_t bits = c->bytes * 8;
    uint8_t pad = 0x80, z = 0, l[8];
    int i;
    zzp_sha1_add(c, &pad, 1);
    while (c->n != 56) zzp_sha1_add(c, &z, 1);
    for (i = 0; i < 8; i++) l[i] = (uint8_t)(bits >> (56 - 8 * i));
    zzp_sha1_add(c, l, 8);
    for (i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24); out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8); out[i * 4 + 3] = (uint8_t)c->h[i];
    }
    memset(c, 0, sizeof(*c));
}

/* HMAC with the key's inner and outer pads already run through SHA-1, so
 * PBKDF2's 8192 HMACs cost two blocks each instead of four */
struct hmac { struct zzp_sha1 in, out; };

static void hmac_key(struct hmac *h, const uint8_t *key, uint32_t klen)
{
    uint8_t k[64], pad[64], kh[20];
    int i;
    memset(k, 0, sizeof(k));
    if (klen > 64) {
        struct zzp_sha1 c;
        zzp_sha1_init(&c); zzp_sha1_add(&c, key, klen); zzp_sha1_done(&c, kh);
        memcpy(k, kh, 20);
    } else memcpy(k, key, klen);
    for (i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    zzp_sha1_init(&h->in); zzp_sha1_add(&h->in, pad, 64);
    for (i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    zzp_sha1_init(&h->out); zzp_sha1_add(&h->out, pad, 64);
    memset(k, 0, sizeof(k)); memset(pad, 0, sizeof(pad));
}

static void hmac_run(const struct hmac *h, const uint8_t *msg, uint32_t mlen, uint8_t out[20])
{
    struct zzp_sha1 c = h->in;
    uint8_t ih[20];
    zzp_sha1_add(&c, msg, mlen);
    zzp_sha1_done(&c, ih);
    c = h->out;
    zzp_sha1_add(&c, ih, 20);
    zzp_sha1_done(&c, out);
}

void zzp_hmac_sha1(const uint8_t *key, uint32_t klen, const uint8_t *msg, uint32_t mlen, uint8_t out[20])
{
    struct hmac h;
    hmac_key(&h, key, klen);
    hmac_run(&h, msg, mlen, out);
    memset(&h, 0, sizeof(h));
}

int zzp_wpa_pmk(const char *pass, const uint8_t *ssid, int ssidlen, uint8_t pmk[32])
{
    struct hmac h;
    uint8_t s[36], u[20], t[20];
    int plen = (int)strlen(pass), blk, i, j;
    for (i = 0; i < plen; i++)
        if ((uint8_t)pass[i] < 32 || (uint8_t)pass[i] > 126) return 0;
    if (plen < 8 || plen > 63 || ssidlen < 1 || ssidlen > 32) return 0;
    hmac_key(&h, (const uint8_t *)pass, (uint32_t)plen);
    for (blk = 1; blk <= 2; blk++) {
        memcpy(s, ssid, (size_t)ssidlen);
        s[ssidlen] = 0; s[ssidlen + 1] = 0; s[ssidlen + 2] = 0; s[ssidlen + 3] = (uint8_t)blk;
        hmac_run(&h, s, (uint32_t)ssidlen + 4, u);
        memcpy(t, u, 20);
        for (i = 1; i < 4096; i++) {
            uint8_t ih[20];
            block20(&h.in, u, ih);              /* = hmac_run(&h, u, 20, u), two blocks */
            block20(&h.out, ih, u);
            for (j = 0; j < 20; j++) t[j] ^= u[j];
        }
        memcpy(pmk + (blk - 1) * 20, t, blk == 1 ? 20 : 12);
    }
    memset(&h, 0, sizeof(h)); memset(u, 0, sizeof(u)); memset(t, 0, sizeof(t));
    return 1;
}
