/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wpa.h - the cryptography WPA2-PSK needs on the host side. Portable C,
 * checked against the published test vectors (test/wifitest.c).
 * SHA-1, HMAC-SHA1, the passphrase -> PMK step (PBKDF2), the 802.11 PRF,
 * AES-128 and AES key wrap (RFC 3394), and the supplicant side of the WPA2
 * 4-way and group key handshakes (EAPOL-Key, key descriptor version 2:
 * HMAC-SHA1 MIC, AES key wrap, CCMP).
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

/* the 802.11 PRF (HMAC-SHA1): out = len bytes */
void zzp_prf(const uint8_t *key, uint32_t klen, const char *label, const uint8_t *data, uint32_t dlen,
             uint8_t *out, uint32_t len);

/* AES-128, one block */
struct zzp_aes { uint32_t ek[44], dk[44]; };
void zzp_aes_key(struct zzp_aes *a, const uint8_t key[16]);
void zzp_aes_enc(const struct zzp_aes *a, const uint8_t in[16], uint8_t out[16]);
void zzp_aes_dec(const struct zzp_aes *a, const uint8_t in[16], uint8_t out[16]);
/* RFC 3394 key wrap: n = plain length, a multiple of 8 (out = n + 8 bytes);
 * unwrap: n = wrapped length (out = n - 8 bytes), 0 = the integrity check failed */
void zzp_aes_wrap(const uint8_t kek[16], const uint8_t *in, uint32_t n, uint8_t *out);
int  zzp_aes_unwrap(const uint8_t kek[16], const uint8_t *in, uint32_t n, uint8_t *out);

/* CCMP (AES-CCM, 8-byte MIC) for one 802.11 data frame: hdr = its MAC header
 * (24-30 bytes, QoS control included), pn = the packet number. Encrypt:
 * out = len bytes of ciphertext + the 8-byte MIC. Decrypt: in = ciphertext +
 * MIC (len counts both), out = len - 8 bytes; 0 = the MIC is wrong. */
void zzp_ccmp_encrypt(const uint8_t tk[16], const uint8_t *hdr, uint32_t hlen, uint64_t pn,
                      const uint8_t *in, uint32_t len, uint8_t *out);
int  zzp_ccmp_decrypt(const uint8_t tk[16], const uint8_t *hdr, uint32_t hlen, uint64_t pn,
                      const uint8_t *in, uint32_t len, uint8_t *out);

/* ---- the supplicant: the WPA2-PSK handshakes ---------------------------- */

#define EAPOL_KEY_LEN 95            /* the EAPOL-Key body before its key data */

/* key information bits */
#define KI_VER_AES    0x0002        /* descriptor version 2: HMAC-SHA1 MIC, AES key wrap */
#define KI_PAIRWISE   0x0008
#define KI_INSTALL    0x0040
#define KI_ACK        0x0080
#define KI_MIC        0x0100
#define KI_SECURE     0x0200
#define KI_ERROR      0x0400
#define KI_REQUEST    0x0800
#define KI_ENCDATA    0x1000

struct zzp_wpa {
    uint8_t pmk[32];
    uint8_t aa[6], spa[6];          /* the AP's address, ours */
    uint8_t rsn_ie[64];             /* the RSN element we sent in the association request */
    int     rsn_len;
    uint8_t anonce[32], snonce[32];
    uint8_t ptk[48];                /* KCK 16, KEK 16, TK 16 */
    int     have_ptk;
    uint8_t replay[8];
    int     have_replay;
    uint8_t gtk[32];
    int     gtk_len, gtk_id;
    uint8_t group_cipher;           /* the suite type: 4 = CCMP, 2 = TKIP */
    /* what came of the last frame */
    int     state;                  /* WPA_* */
    const char *why;                /* a failure, in plain words */
    uint32_t frames, bad_mic, replays;
};

#define WPA_IDLE      0
#define WPA_GOT_M1    1             /* message 2 sent */
#define WPA_DONE      2             /* message 4 sent: install the pairwise key and the group key */
#define WPA_REKEYED   3             /* a new group key: install it */
#define WPA_FAILED    4

void zzp_wpa_start(struct zzp_wpa *s, const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6],
                   const uint8_t *rsn_ie, int rsn_len, const uint8_t seed[20]);
/* one EAPOL frame from the AP (the EAPOL header on): returns the length of
 * the reply written to out (an EAPOL frame), 0 for none. s->state then says
 * what to do: WPA_DONE / WPA_REKEYED = install keys (after sending the reply). */
int  zzp_wpa_rx(struct zzp_wpa *s, const uint8_t *eapol, uint32_t len, uint8_t *out, uint32_t outmax);

#endif
