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

/* ---- the 802.11 PRF ------------------------------------------------------------- */

void zzp_prf(const uint8_t *key, uint32_t klen, const char *label, const uint8_t *data, uint32_t dlen,
             uint8_t *out, uint32_t len)
{
    struct hmac h;
    uint8_t msg[160], d[20];
    uint32_t ll = (uint32_t)strlen(label), n = 0;
    uint8_t i = 0;
    if (ll + 1 + dlen + 1 > sizeof(msg)) return;
    hmac_key(&h, key, klen);
    memcpy(msg, label, ll);
    msg[ll] = 0;
    memcpy(msg + ll + 1, data, dlen);
    while (n < len) {
        uint32_t k = len - n > 20 ? 20 : len - n;
        msg[ll + 1 + dlen] = i++;
        hmac_run(&h, msg, ll + 1 + dlen + 1, d);
        memcpy(out + n, d, k);
        n += k;
    }
    memset(&h, 0, sizeof(h)); memset(msg, 0, sizeof(msg)); memset(d, 0, sizeof(d));
}

/* ---- AES-128 (FIPS 197), tables made at first use ------------------------------- */

/* Encryption runs for every frame sent (some 185 blocks in a full one), so it
 * works on whole columns with a table of SubBytes + MixColumns; a byte-by-byte
 * one took most of the time on a 68030. Decryption (key unwrap) stays small. */
uint8_t zzp_aes_sbox[256];          /* (these two have names for the assembler code) */
#define sbox zzp_aes_sbox
static uint8_t isbox[256];
/* the S-box value s as the column 2s, s, s, 3s, and that turned by 1, 2, 3 bytes */
uint32_t zzp_aes_te[4][256];
#define te zzp_aes_te
static int aes_ready;

static uint8_t xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    while (b) { if (b & 1) p ^= a; a = xt(a); b >>= 1; }
    return p;
}

static void aes_tables(void)
{
    int i;
    uint8_t inv[256];
    /* the multiplicative inverse in GF(2^8), then the affine map */
    inv[0] = 0;
    for (i = 1; i < 256; i++) {
        int j;
        for (j = 1; j < 256; j++) if (gmul((uint8_t)i, (uint8_t)j) == 1) break;
        inv[i] = (uint8_t)j;
    }
    for (i = 0; i < 256; i++) {
        uint8_t x = inv[i], s = x;
        int k;
        for (k = 1; k <= 4; k++) s ^= (uint8_t)((x << k) | (x >> (8 - k)));
        s ^= 0x63;
        sbox[i] = s;
        isbox[s] = (uint8_t)i;
        te[0][i] = ((uint32_t)xt(s) << 24) | ((uint32_t)s << 16) | ((uint32_t)s << 8) | (uint32_t)(xt(s) ^ s);
        for (k = 1; k < 4; k++) te[k][i] = (te[k - 1][i] >> 8) | (te[k - 1][i] << 24);
    }
    aes_ready = 1;
}

void zzp_aes_key(struct zzp_aes *a, const uint8_t key[16])
{
    uint8_t rc = 1;
    int i;
    if (!aes_ready) aes_tables();
    for (i = 0; i < 4; i++)
        a->ek[i] = ((uint32_t)key[i * 4] << 24) | ((uint32_t)key[i * 4 + 1] << 16) | ((uint32_t)key[i * 4 + 2] << 8) | key[i * 4 + 3];
    for (i = 4; i < 44; i++) {
        uint32_t t = a->ek[i - 1];
        if (i % 4 == 0) {
            t = ((uint32_t)sbox[(t >> 16) & 0xff] << 24) | ((uint32_t)sbox[(t >> 8) & 0xff] << 16) |
                ((uint32_t)sbox[t & 0xff] << 8) | sbox[t >> 24];
            t ^= (uint32_t)rc << 24;
            rc = xt(rc);
        }
        a->ek[i] = a->ek[i - 4] ^ t;
    }
    for (i = 0; i < 44; i++) a->dk[i] = a->ek[i];   /* the plain inverse cipher uses the same keys */
}

static void add_key(uint8_t s[16], const uint32_t *k)
{
    int i;
    for (i = 0; i < 4; i++) {
        s[i * 4] ^= (uint8_t)(k[i] >> 24); s[i * 4 + 1] ^= (uint8_t)(k[i] >> 16);
        s[i * 4 + 2] ^= (uint8_t)(k[i] >> 8); s[i * 4 + 3] ^= (uint8_t)k[i];
    }
}

/* four bytes as a big-endian word; the 68020 and up read any address */
#ifdef __m68k__
typedef uint32_t __attribute__((may_alias, aligned(1))) word_any;
static inline uint32_t get_be(const uint8_t *p) { return *(const word_any *)p; }
static inline void put_be(uint8_t *p, uint32_t v) { *(word_any *)p = v; }
#else
static inline uint32_t get_be(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static inline void put_be(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
#endif

/* one block, as four big-endian words, in place */
#ifdef __m68k__
/* By hand: the round loop fits the 68030's 256-byte instruction cache. d0-d3
 * hold the state, each turned so that the byte wanted next is at the bottom;
 * a2-a5 the four tables; a1, a6, d7, d6 collect the new state. a->ek is first
 * in struct zzp_aes. (gcc's code for the C below took more than twice as long.) */
void enc_words(const struct zzp_aes *a, uint32_t w[4]);
__asm__(
"        .text\n"
"        .even\n"
"_enc_words:\n"
"        movem.l d2-d7/a2-a6,-(sp)\n"
"        move.l  (48,sp),a0\n"
"        move.l  (52,sp),a1\n"
"        movem.l (a1),d0-d3\n"
"        move.l  (a0)+,d4\n"
"        eor.l   d4,d0\n"
"        move.l  (a0)+,d4\n"
"        eor.l   d4,d1\n"
"        move.l  (a0)+,d4\n"
"        eor.l   d4,d2\n"
"        move.l  (a0)+,d4\n"
"        eor.l   d4,d3\n"
"        lea     _zzp_aes_te,a2\n"
"        lea     (1024,a2),a3\n"
"        lea     (1024,a3),a4\n"
"        lea     (1024,a4),a5\n"
"        moveq   #0,d4\n"
"        move.w  #8,-(sp)\n"
"1:\n"
"        rol.l   #8,d0\n"
"        swap    d1\n"
"        ror.l   #8,d2\n"
"        move.l  (a0)+,d6\n"
"        move.b  d0,d4\n"
"        move.l  (a2,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d0\n"
"        move.b  d1,d4\n"
"        move.l  (a3,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d1\n"
"        move.b  d2,d4\n"
"        move.l  (a4,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d2\n"
"        move.b  d3,d4\n"
"        move.l  (a5,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d3\n"
"        move.l  d6,a1\n"
"        move.l  (a0)+,d6\n"
"        move.b  d1,d4\n"
"        move.l  (a2,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d1\n"
"        move.b  d2,d4\n"
"        move.l  (a3,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d2\n"
"        move.b  d3,d4\n"
"        move.l  (a4,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d3\n"
"        move.b  d0,d4\n"
"        move.l  (a5,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d0\n"
"        move.l  d6,a6\n"
"        move.l  (a0)+,d6\n"
"        move.b  d2,d4\n"
"        move.l  (a2,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d2\n"
"        move.b  d3,d4\n"
"        move.l  (a3,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d3\n"
"        move.b  d0,d4\n"
"        move.l  (a4,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d0\n"
"        move.b  d1,d4\n"
"        move.l  (a5,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        ror.l   #8,d1\n"
"        move.l  d6,d7\n"
"        move.l  (a0)+,d6\n"
"        move.b  d3,d4\n"
"        move.l  (a2,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        move.b  d0,d4\n"
"        move.l  (a3,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        move.b  d1,d4\n"
"        move.l  (a4,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        move.b  d2,d4\n"
"        move.l  (a5,d4.l*4),d5\n"
"        eor.l   d5,d6\n"
"        move.l  a1,d0\n"
"        move.l  a6,d1\n"
"        move.l  d7,d2\n"
"        move.l  d6,d3\n"
"        subq.w  #1,(sp)\n"
"        bpl     1b\n"
"        addq.l  #2,sp\n"
"        lea     _zzp_aes_sbox,a2\n"
"        move.l  (52,sp),a1\n"
"        rol.l   #8,d0\n"
"        swap    d1\n"
"        ror.l   #8,d2\n"
"        move.b  d0,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d0\n"
"        lsl.l   #8,d6\n"
"        move.b  d1,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d1\n"
"        lsl.l   #8,d6\n"
"        move.b  d2,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d2\n"
"        lsl.l   #8,d6\n"
"        move.b  d3,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d3\n"
"        move.l  (a0)+,d5\n"
"        eor.l   d5,d6\n"
"        move.l  d6,(a1)+\n"
"        move.b  d1,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d1\n"
"        lsl.l   #8,d6\n"
"        move.b  d2,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d2\n"
"        lsl.l   #8,d6\n"
"        move.b  d3,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d3\n"
"        lsl.l   #8,d6\n"
"        move.b  d0,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d0\n"
"        move.l  (a0)+,d5\n"
"        eor.l   d5,d6\n"
"        move.l  d6,(a1)+\n"
"        move.b  d2,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d2\n"
"        lsl.l   #8,d6\n"
"        move.b  d3,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d3\n"
"        lsl.l   #8,d6\n"
"        move.b  d0,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d0\n"
"        lsl.l   #8,d6\n"
"        move.b  d1,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        ror.l   #8,d1\n"
"        move.l  (a0)+,d5\n"
"        eor.l   d5,d6\n"
"        move.l  d6,(a1)+\n"
"        move.b  d3,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        lsl.l   #8,d6\n"
"        move.b  d0,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        lsl.l   #8,d6\n"
"        move.b  d1,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        lsl.l   #8,d6\n"
"        move.b  d2,d4\n"
"        move.b  (a2,d4.l),d6\n"
"        move.l  (a0)+,d5\n"
"        eor.l   d5,d6\n"
"        move.l  d6,(a1)+\n"
"        movem.l (sp)+,d2-d7/a2-a6\n"
"        rts\n"
);
#else
#define COL(a, b, c, d) (te[0][(a) >> 24] ^ te[1][((b) >> 16) & 0xff] ^ te[2][((c) >> 8) & 0xff] ^ te[3][(d) & 0xff])
#define LAST(a, b, c, d) (((uint32_t)sbox[(a) >> 24] << 24) | ((uint32_t)sbox[((b) >> 16) & 0xff] << 16) | \
                          ((uint32_t)sbox[((c) >> 8) & 0xff] << 8) | sbox[(d) & 0xff])

static void enc_words(const struct zzp_aes *a, uint32_t w[4])
{
    const uint32_t *k = a->ek;
    uint32_t s0 = w[0] ^ k[0], s1 = w[1] ^ k[1], s2 = w[2] ^ k[2], s3 = w[3] ^ k[3], t0, t1, t2, t3;
    int r;
    for (r = 9; r > 0; r--) {
        k += 4;
        t0 = COL(s0, s1, s2, s3) ^ k[0];
        t1 = COL(s1, s2, s3, s0) ^ k[1];
        t2 = COL(s2, s3, s0, s1) ^ k[2];
        t3 = COL(s3, s0, s1, s2) ^ k[3];
        s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    k += 4;
    w[0] = LAST(s0, s1, s2, s3) ^ k[0];
    w[1] = LAST(s1, s2, s3, s0) ^ k[1];
    w[2] = LAST(s2, s3, s0, s1) ^ k[2];
    w[3] = LAST(s3, s0, s1, s2) ^ k[3];
}
#endif

void zzp_aes_enc(const struct zzp_aes *a, const uint8_t in[16], uint8_t out[16])
{
    uint32_t w[4];
    int i;
    for (i = 0; i < 4; i++) w[i] = get_be(in + i * 4);
    enc_words(a, w);
    for (i = 0; i < 4; i++) put_be(out + i * 4, w[i]);
}

void zzp_aes_dec(const struct zzp_aes *a, const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16], t[16];
    int r, i, c;
    memcpy(s, in, 16);
    add_key(s, a->dk + 40);
    for (r = 9; r >= 0; r--) {
        for (i = 0; i < 16; i++) t[(i + 4 * (i % 4)) % 16] = isbox[s[i]];  /* InvShiftRows + InvSubBytes */
        memcpy(s, t, 16);
        add_key(s, a->dk + r * 4);
        if (r > 0)
            for (c = 0; c < 4; c++) {                                       /* InvMixColumns */
                uint8_t *p = s + c * 4, a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
                p[0] = (uint8_t)(gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9));
                p[1] = (uint8_t)(gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13));
                p[2] = (uint8_t)(gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11));
                p[3] = (uint8_t)(gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14));
            }
    }
    memcpy(out, s, 16);
}

/* ---- RFC 3394 key wrap ------------------------------------------------------------ */

void zzp_aes_wrap(const uint8_t kek[16], const uint8_t *in, uint32_t n, uint8_t *out)
{
    struct zzp_aes a;
    uint8_t b[16], *r = out + 8;
    uint32_t blocks = n / 8, i, j, t;
    zzp_aes_key(&a, kek);
    memset(out, 0xA6, 8);
    memcpy(r, in, n);
    for (j = 0; j < 6; j++)
        for (i = 0; i < blocks; i++) {
            memcpy(b, out, 8);
            memcpy(b + 8, r + i * 8, 8);
            zzp_aes_enc(&a, b, b);
            t = blocks * j + i + 1;
            memcpy(out, b, 8);
            out[7] ^= (uint8_t)t; out[6] ^= (uint8_t)(t >> 8); out[5] ^= (uint8_t)(t >> 16); out[4] ^= (uint8_t)(t >> 24);
            memcpy(r + i * 8, b + 8, 8);
        }
    memset(&a, 0, sizeof(a));
}

int zzp_aes_unwrap(const uint8_t kek[16], const uint8_t *in, uint32_t n, uint8_t *out)
{
    struct zzp_aes a;
    uint8_t b[16], A[8];
    uint32_t blocks, i, t;
    int j, k, ok = 1;
    if (n < 24 || n % 8) return 0;
    blocks = n / 8 - 1;
    zzp_aes_key(&a, kek);
    memcpy(A, in, 8);
    memcpy(out, in + 8, n - 8);
    for (j = 5; j >= 0; j--)
        for (i = blocks; i >= 1; i--) {
            t = blocks * (uint32_t)j + i;
            memcpy(b, A, 8);
            b[7] ^= (uint8_t)t; b[6] ^= (uint8_t)(t >> 8); b[5] ^= (uint8_t)(t >> 16); b[4] ^= (uint8_t)(t >> 24);
            memcpy(b + 8, out + (i - 1) * 8, 8);
            zzp_aes_dec(&a, b, b);
            memcpy(A, b, 8);
            memcpy(out + (i - 1) * 8, b + 8, 8);
        }
    for (k = 0; k < 8; k++) if (A[k] != 0xA6) ok = 0;
    memset(&a, 0, sizeof(a)); memset(b, 0, sizeof(b));
    if (!ok) memset(out, 0, n - 8);
    return ok;
}


/* ---- CCMP (802.11i: AES-CCM with M = 8, L = 2) -------------------------------------- */

/* the nonce and the authenticated header (AAD) of a frame */
static uint32_t ccmp_setup(const uint8_t *h, uint32_t hl, uint64_t pn, uint8_t nonce[13], uint8_t aad[32])
{
    int qos = (h[0] & 0x80) && ((h[0] >> 2) & 3) == 2, a4 = (h[1] & 3) == 3;
    uint32_t n = 0;
    int i;
    aad[n++] = (uint8_t)(h[0] & 0x8f);                  /* subtype bits 4-6 masked in data frames */
    aad[n++] = (uint8_t)((h[1] & (qos ? 0x47 : 0xc7)) | 0x40);  /* retry, power, more data (and order with QoS) masked */
    memcpy(aad + n, h + 4, 18); n += 18;                /* the three addresses */
    aad[n++] = (uint8_t)(h[22] & 0x0f);                 /* the fragment number only */
    aad[n++] = 0;
    if (a4 && hl >= 30) { memcpy(aad + n, h + 24, 6); n += 6; }
    if (qos) {
        uint32_t qo = a4 ? 30 : 24;
        aad[n++] = (uint8_t)(qo < hl ? h[qo] & 0x0f : 0);   /* the TID only */
        aad[n++] = 0;
    }
    nonce[0] = (uint8_t)(qos ? h[a4 ? 30 : 24] & 0x0f : 0);
    memcpy(nonce + 1, h + 10, 6);                       /* the transmitter */
    for (i = 0; i < 6; i++) nonce[7 + i] = (uint8_t)(pn >> (40 - 8 * i));
    (void)hl;
    return n;
}

/* the CBC-MAC of B0, the AAD and the plain text: T (first 8 bytes of x) */
static void ccm_mac(const struct zzp_aes *a, const uint8_t nonce[13], const uint8_t *aad, uint32_t an,
                    const uint8_t *pt, uint32_t len, uint8_t x[16])
{
    uint8_t b[16];
    uint32_t w[4], i, k;
    b[0] = 0x59;                                        /* Adata, M = 8, L = 2 */
    memcpy(b + 1, nonce, 13);
    b[14] = (uint8_t)(len >> 8); b[15] = (uint8_t)len;
    zzp_aes_enc(a, b, x);
    memset(b, 0, 16);                                   /* the AAD, with its length in front */
    b[0] = (uint8_t)(an >> 8); b[1] = (uint8_t)an;
    k = an < 14 ? an : 14;
    memcpy(b + 2, aad, k);
    for (i = 0; i < 16; i++) x[i] ^= b[i];
    zzp_aes_enc(a, x, x);
    for (; k < an; k += 16) {
        uint32_t m = an - k < 16 ? an - k : 16;
        memset(b, 0, 16);
        memcpy(b, aad + k, m);
        for (i = 0; i < 16; i++) x[i] ^= b[i];
        zzp_aes_enc(a, x, x);
    }
    for (i = 0; i < 4; i++) w[i] = get_be(x + i * 4);
    for (k = 0; k + 16 <= len; k += 16) {
        w[0] ^= get_be(pt + k); w[1] ^= get_be(pt + k + 4); w[2] ^= get_be(pt + k + 8); w[3] ^= get_be(pt + k + 12);
        enc_words(a, w);
    }
    for (i = 0; i < 4; i++) put_be(x + i * 4, w[i]);
    if (k < len) {
        for (i = 0; k + i < len; i++) x[i] ^= pt[k + i];
        zzp_aes_enc(a, x, x);
    }
}

/* counter mode: block i of the key stream */
static void ccm_ctr(const struct zzp_aes *a, const uint8_t nonce[13], uint32_t i, uint8_t s[16])
{
    uint8_t b[16];
    b[0] = 0x01;
    memcpy(b + 1, nonce, 13);
    b[14] = (uint8_t)(i >> 8); b[15] = (uint8_t)i;
    zzp_aes_enc(a, b, s);
}

/* the payload, both ways: XOR with the encrypted counter blocks 1, 2, ... */
static void ccm_xor(const struct zzp_aes *a, const uint8_t nonce[13], const uint8_t *in, uint32_t len, uint8_t *out)
{
    uint8_t b[16], s[16];
    uint32_t c[4], w[4], i, k, n = 1;
    b[0] = 0x01;
    memcpy(b + 1, nonce, 13);
    b[14] = b[15] = 0;
    for (i = 0; i < 4; i++) c[i] = get_be(b + i * 4);
    for (k = 0; k + 16 <= len; k += 16, n++) {
        w[0] = c[0]; w[1] = c[1]; w[2] = c[2]; w[3] = c[3] | n;
        enc_words(a, w);
        put_be(out + k, get_be(in + k) ^ w[0]); put_be(out + k + 4, get_be(in + k + 4) ^ w[1]);
        put_be(out + k + 8, get_be(in + k + 8) ^ w[2]); put_be(out + k + 12, get_be(in + k + 12) ^ w[3]);
    }
    if (k < len) {
        ccm_ctr(a, nonce, n, s);
        for (i = 0; k + i < len; i++) out[k + i] = (uint8_t)(in[k + i] ^ s[i]);
    }
}

void zzp_ccmp_encrypt(const uint8_t tk[16], const uint8_t *hdr, uint32_t hlen, uint64_t pn,
                      const uint8_t *in, uint32_t len, uint8_t *out)
{
    struct zzp_aes a;
    uint8_t nonce[13], aad[32], x[16], s[16];
    uint32_t an = ccmp_setup(hdr, hlen, pn, nonce, aad), i;
    zzp_aes_key(&a, tk);
    ccm_mac(&a, nonce, aad, an, in, len, x);
    ccm_xor(&a, nonce, in, len, out);
    ccm_ctr(&a, nonce, 0, s);
    for (i = 0; i < 8; i++) out[len + i] = (uint8_t)(x[i] ^ s[i]);
    memset(&a, 0, sizeof(a));
}

int zzp_ccmp_decrypt(const uint8_t tk[16], const uint8_t *hdr, uint32_t hlen, uint64_t pn,
                     const uint8_t *in, uint32_t len, uint8_t *out)
{
    struct zzp_aes a;
    uint8_t nonce[13], aad[32], x[16], s[16];
    uint32_t an, i, n;
    int ok = 1;
    if (len < 8) return 0;
    n = len - 8;
    an = ccmp_setup(hdr, hlen, pn, nonce, aad);
    zzp_aes_key(&a, tk);
    ccm_xor(&a, nonce, in, n, out);
    ccm_mac(&a, nonce, aad, an, out, n, x);
    ccm_ctr(&a, nonce, 0, s);
    for (i = 0; i < 8; i++) if ((uint8_t)(x[i] ^ s[i]) != in[n + i]) ok = 0;
    memset(&a, 0, sizeof(a));
    if (!ok) memset(out, 0, n);
    return ok;
}

/* ---- the supplicant ------------------------------------------------------------------ */

static void put16be(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint32_t get16be(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }

void zzp_wpa_start(struct zzp_wpa *s, const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6],
                   const uint8_t *rsn_ie, int rsn_len, const uint8_t seed[20])
{
    struct zzp_sha1 c;
    uint8_t d[20];
    memset(s, 0, sizeof(*s));
    memcpy(s->pmk, pmk, 32);
    memcpy(s->aa, aa, 6);
    memcpy(s->spa, spa, 6);
    if (rsn_len > (int)sizeof(s->rsn_ie)) rsn_len = (int)sizeof(s->rsn_ie);
    memcpy(s->rsn_ie, rsn_ie, (size_t)rsn_len);
    s->rsn_len = rsn_len;
    s->group_cipher = rsn_len >= 8 ? rsn_ie[7] : 4;
    /* the SNonce: the caller's randomness, stretched (PRF with the PMK, so it
     * differs per network even with a poor seed) */
    zzp_sha1_init(&c); zzp_sha1_add(&c, seed, 20); zzp_sha1_add(&c, spa, 6); zzp_sha1_done(&c, d);
    zzp_prf(pmk, 32, "Init Counter", d, 20, s->snonce, 32);
    memset(d, 0, sizeof(d));
}

static void derive_ptk(struct zzp_wpa *s)
{
    uint8_t data[76];
    int a_first = memcmp(s->aa, s->spa, 6) < 0, n_first = memcmp(s->anonce, s->snonce, 32) < 0;
    memcpy(data, a_first ? s->aa : s->spa, 6);
    memcpy(data + 6, a_first ? s->spa : s->aa, 6);
    memcpy(data + 12, n_first ? s->anonce : s->snonce, 32);
    memcpy(data + 44, n_first ? s->snonce : s->anonce, 32);
    zzp_prf(s->pmk, 32, "Pairwise key expansion", data, 76, s->ptk, 48);
    s->have_ptk = 1;
}

/* the MIC over a whole EAPOL frame whose MIC field (body offset 77) is zero */
static void eapol_mic(const uint8_t kck[16], const uint8_t *frame, uint32_t len, uint8_t mic[16])
{
    uint8_t d[20];
    zzp_hmac_sha1(kck, 16, frame, len, d);
    memcpy(mic, d, 16);
}

static int mic_ok(const uint8_t kck[16], const uint8_t *frame, uint32_t len)
{
    uint8_t copy[600], mic[16];
    if (len > sizeof(copy)) return 0;
    memcpy(copy, frame, len);
    memset(copy + 4 + 77, 0, 16);
    eapol_mic(kck, copy, len, mic);
    return !memcmp(mic, frame + 4 + 77, 16);
}

/* an EAPOL-Key reply: header, descriptor, key data; MIC filled in */
static int reply(struct zzp_wpa *s, uint32_t info, const uint8_t *nonce, const uint8_t *data, uint32_t dlen,
                 uint8_t *out, uint32_t outmax)
{
    uint32_t body = EAPOL_KEY_LEN + dlen;
    if (4 + body > outmax) return 0;
    memset(out, 0, 4 + body);
    out[0] = 2;                                 /* 802.1X-2004 */
    out[1] = 3;                                 /* EAPOL-Key */
    put16be(out + 2, body);
    out[4] = 2;                                 /* descriptor type: RSN */
    put16be(out + 5, info);
    put16be(out + 7, 0);                        /* key length */
    memcpy(out + 9, s->replay, 8);
    if (nonce) memcpy(out + 17, nonce, 32);
    put16be(out + 4 + 93, dlen);
    if (dlen) memcpy(out + 4 + 95, data, dlen);
    eapol_mic(s->ptk, out, 4 + body, out + 4 + 77);
    return (int)(4 + body);
}

/* the GTK KDE in decrypted key data: dd len 00-0F-AC 01 [id] [0] GTK */
static int find_gtk(struct zzp_wpa *s, const uint8_t *p, uint32_t n)
{
    while (n >= 2) {
        uint32_t l = p[1];
        if (p[0] == 0xdd && l == 0 && n >= 2) break;        /* padding */
        if (l + 2 > n) break;
        if (p[0] == 0xdd && l >= 6 + 5 && p[2] == 0x00 && p[3] == 0x0F && p[4] == 0xAC && p[5] == 1) {
            uint32_t gl = l - 6;
            if (gl > sizeof(s->gtk)) return 0;
            s->gtk_id = p[6] & 3;
            memcpy(s->gtk, p + 8, gl);
            s->gtk_len = (int)gl;
            return 1;
        }
        p += l + 2; n -= l + 2;
    }
    return 0;
}

int zzp_wpa_rx(struct zzp_wpa *s, const uint8_t *e, uint32_t len, uint8_t *out, uint32_t outmax)
{
    uint32_t body, info, dlen;
    const uint8_t *k;
    uint8_t plain[256];
    s->frames++;
    if (len < 4 || e[1] != 3) return 0;                 /* not an EAPOL-Key frame */
    body = get16be(e + 2);
    if (body < EAPOL_KEY_LEN || 4 + body > len) { s->why = "a short EAPOL-Key frame"; return 0; }
    k = e + 4;
    if (k[0] != 2) { s->why = "not an RSN key descriptor"; return 0; }
    info = get16be(k + 1);
    dlen = get16be(k + 93);
    if (95 + dlen > body) { s->why = "the key data runs past the frame"; return 0; }
    if ((info & 7) != 2) { s->why = "the AP uses a key descriptor version other than 2"; s->state = WPA_FAILED; return 0; }
    if (!(info & KI_ACK)) return 0;                     /* not from an authenticator */
    if (s->have_replay && memcmp(k + 5, s->replay, 8) <= 0) { s->replays++; return 0; }

    if ((info & KI_PAIRWISE) && !(info & KI_MIC)) {     /* message 1 */
        uint8_t m2[600];
        int n;
        memcpy(s->anonce, k + 13, 32);
        derive_ptk(s);
        memcpy(s->replay, k + 5, 8);
        s->have_replay = 1;
        n = reply(s, KI_VER_AES | KI_PAIRWISE | KI_MIC, s->snonce, s->rsn_ie, (uint32_t)s->rsn_len, m2, sizeof(m2));
        if (n <= 0 || (uint32_t)n > outmax) return 0;
        memcpy(out, m2, (size_t)n);
        s->state = WPA_GOT_M1;
        return n;
    }
    if (!s->have_ptk) return 0;
    if (!(info & KI_MIC) || !mic_ok(s->ptk, e, 4 + body)) { s->bad_mic++; s->why = "a key message with a wrong MIC (wrong passphrase?)"; return 0; }
    memcpy(s->replay, k + 5, 8);
    s->have_replay = 1;

    if (info & KI_PAIRWISE) {                           /* message 3 */
        if (memcmp(k + 13, s->anonce, 32)) { s->why = "message 3 has another ANonce"; return 0; }
        if (!(info & KI_ENCDATA) || dlen < 24 || dlen > sizeof(plain) + 8 ||
            !zzp_aes_unwrap(s->ptk + 16, k + 95, dlen, plain)) {
            s->why = "message 3's key data could not be unwrapped"; s->state = WPA_FAILED; return 0;
        }
        if (!find_gtk(s, plain, dlen - 8)) { s->why = "message 3 has no group key"; s->state = WPA_FAILED; memset(plain, 0, sizeof(plain)); return 0; }
        memset(plain, 0, sizeof(plain));
        s->state = WPA_DONE;
        return reply(s, KI_VER_AES | KI_PAIRWISE | KI_MIC | KI_SECURE, NULL, NULL, 0, out, outmax);
    }
    /* group key message 1 */
    if (!(info & KI_ENCDATA) || dlen < 24 || dlen > sizeof(plain) + 8 || !zzp_aes_unwrap(s->ptk + 16, k + 95, dlen, plain)) {
        s->why = "a group key message that could not be unwrapped"; return 0;
    }
    if (!find_gtk(s, plain, dlen - 8)) { s->why = "a group key message without a key"; memset(plain, 0, sizeof(plain)); return 0; }
    memset(plain, 0, sizeof(plain));
    s->state = WPA_REKEYED;
    return reply(s, KI_VER_AES | KI_MIC | KI_SECURE, NULL, NULL, 0, out, outmax);
}
