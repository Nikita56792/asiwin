/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_tpm_bitlocker.c — Wave 12 Phase 2 EL2 BitLocker + Windows Hello
 * fTPM 2.0 Command Engine, ChaCha20-Poly1305 AEAD, NIST P-256 ECC/ECDSA/ECDH,
 * HKDF Separate Hierarchy Seeds (EPS/SPS/PPS), ATPM v2 Vault Serialization,
 * and HVC 0xC6000038 BETA/PROD Lockdown.
 *
 * Freestanding C11: zero heap, zero floating-point, zero libc string calls.
 */

#include "hv_win_tpm_bitlocker.h"

/* ============================================================================
 * Freestanding Memory & Byte-Order Helpers
 * ============================================================================ */

static void tpm_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

static void tpm_memset(void *dst, uint8_t val, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++)
        d[i] = val;
}

static inline uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t rd_be64(const uint8_t *p)
{
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static inline void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline void wr_be64(uint8_t *p, uint64_t v)
{
    wr_be32(p, (uint32_t)(v >> 32));
    wr_be32(p + 4, (uint32_t)v);
}

static inline uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static inline void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void wr_le64(uint8_t *p, uint64_t v)
{
    wr_le32(p, (uint32_t)v);
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t rotl32(uint32_t x, unsigned int n)
{
    return (x << n) | (x >> (32u - n));
}

/* ============================================================================
 * ChaCha20-Poly1305 AEAD (RFC 8439)
 * ============================================================================ */

static void chacha20_qr(uint32_t st[16], unsigned int a, unsigned int b, unsigned int c,
                        unsigned int d)
{
    st[a] += st[b];
    st[d] = rotl32(st[d] ^ st[a], 16u);
    st[c] += st[d];
    st[b] = rotl32(st[b] ^ st[c], 12u);
    st[a] += st[b];
    st[d] = rotl32(st[d] ^ st[a], 8u);
    st[c] += st[d];
    st[b] = rotl32(st[b] ^ st[c], 7u);
}

static void chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                           uint8_t out[64])
{
    uint32_t init[16];
    uint32_t work[16];

    init[0] = 0x61707865u; /* "expa" */
    init[1] = 0x3320646eu; /* "nd 3" */
    init[2] = 0x79622d32u; /* "2-by" */
    init[3] = 0x6b206574u; /* "te k" */
    for (unsigned int i = 0; i < 8u; i++)
        init[4u + i] = rd_le32(key + i * 4u);
    init[12] = counter;
    init[13] = rd_le32(nonce + 0u);
    init[14] = rd_le32(nonce + 4u);
    init[15] = rd_le32(nonce + 8u);

    for (unsigned int i = 0; i < 16u; i++)
        work[i] = init[i];

    for (unsigned int r = 0; r < 10u; r++) {
        chacha20_qr(work, 0, 4, 8, 12);
        chacha20_qr(work, 1, 5, 9, 13);
        chacha20_qr(work, 2, 6, 10, 14);
        chacha20_qr(work, 3, 7, 11, 15);
        chacha20_qr(work, 0, 5, 10, 15);
        chacha20_qr(work, 1, 6, 11, 12);
        chacha20_qr(work, 2, 7, 8, 13);
        chacha20_qr(work, 3, 4, 9, 14);
    }

    for (unsigned int i = 0; i < 16u; i++)
        wr_le32(out + i * 4u, work[i] + init[i]);

    hv_crypto_memzero(init, sizeof(init));
    hv_crypto_memzero(work, sizeof(work));
}

static void chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                         const uint8_t *in, uint8_t *out, size_t len)
{
    uint8_t block[64];
    size_t off = 0u;
    while (off < len) {
        chacha20_block(key, counter++, nonce, block);
        size_t take = len - off;
        if (take > 64u)
            take = 64u;
        for (size_t i = 0; i < take; i++)
            out[off + i] = (uint8_t)(in[off + i] ^ block[i]);
        off += take;
    }
    hv_crypto_memzero(block, sizeof(block));
}

typedef struct {
    uint32_t r[5];
    uint32_t h[5];
    uint32_t pad[4];
    uint8_t buf[16];
    size_t buflen;
} poly1305_ctx_t;

static void poly1305_init(poly1305_ctx_t *st, const uint8_t key[32])
{
    st->r[0] = (rd_le32(key + 0u)) & 0x3ffffffu;
    st->r[1] = (rd_le32(key + 3u) >> 2) & 0x3ffff03u;
    st->r[2] = (rd_le32(key + 6u) >> 4) & 0x3ffc0ffu;
    st->r[3] = (rd_le32(key + 9u) >> 6) & 0x3f03fffu;
    st->r[4] = (rd_le32(key + 12u) >> 8) & 0x00fffffu;

    st->h[0] = 0u;
    st->h[1] = 0u;
    st->h[2] = 0u;
    st->h[3] = 0u;
    st->h[4] = 0u;

    st->pad[0] = rd_le32(key + 16u);
    st->pad[1] = rd_le32(key + 20u);
    st->pad[2] = rd_le32(key + 24u);
    st->pad[3] = rd_le32(key + 28u);
    st->buflen = 0u;
}

static void poly1305_blocks(poly1305_ctx_t *st, const uint8_t *m, size_t bytes, bool is_final)
{
    const uint32_t hibit = is_final ? 0u : (1u << 24);
    uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;
    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];

    while (bytes >= 16u) {
        h0 += (rd_le32(m + 0u)) & 0x3ffffffu;
        h1 += (rd_le32(m + 3u) >> 2) & 0x3ffffffu;
        h2 += (rd_le32(m + 6u) >> 4) & 0x3ffffffu;
        h3 += (rd_le32(m + 9u) >> 6) & 0x3ffffffu;
        h4 += (rd_le32(m + 12u) >> 8) | hibit;

        uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 +
                      (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
        uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 +
                      (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
        uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 +
                      (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
        uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 +
                      (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
        uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 +
                      (uint64_t)h3 * r1 + (uint64_t)h4 * r0;

        uint32_t c;
        c = (uint32_t)(d0 >> 26);
        h0 = (uint32_t)d0 & 0x3ffffffu;
        d1 += c;
        c = (uint32_t)(d1 >> 26);
        h1 = (uint32_t)d1 & 0x3ffffffu;
        d2 += c;
        c = (uint32_t)(d2 >> 26);
        h2 = (uint32_t)d2 & 0x3ffffffu;
        d3 += c;
        c = (uint32_t)(d3 >> 26);
        h3 = (uint32_t)d3 & 0x3ffffffu;
        d4 += c;
        c = (uint32_t)(d4 >> 26);
        h4 = (uint32_t)d4 & 0x3ffffffu;
        h0 += c * 5u;
        c = h0 >> 26;
        h0 &= 0x3ffffffu;
        h1 += c;

        m += 16u;
        bytes -= 16u;
    }

    st->h[0] = h0;
    st->h[1] = h1;
    st->h[2] = h2;
    st->h[3] = h3;
    st->h[4] = h4;
}

static void poly1305_update(poly1305_ctx_t *st, const uint8_t *m, size_t bytes)
{
    if (!m || bytes == 0u)
        return;

    if (st->buflen > 0u) {
        size_t want = 16u - st->buflen;
        if (want > bytes)
            want = bytes;
        tpm_memcpy(st->buf + st->buflen, m, want);
        st->buflen += want;
        m += want;
        bytes -= want;
        if (st->buflen == 16u) {
            poly1305_blocks(st, st->buf, 16u, false);
            st->buflen = 0u;
        }
    }

    if (bytes >= 16u) {
        size_t full = bytes & ~(size_t)15u;
        poly1305_blocks(st, m, full, false);
        m += full;
        bytes -= full;
    }

    if (bytes > 0u) {
        tpm_memcpy(st->buf, m, bytes);
        st->buflen = bytes;
    }
}

static void poly1305_final(poly1305_ctx_t *st, uint8_t mac[16])
{
    if (st->buflen > 0u) {
        size_t i = st->buflen;
        st->buf[i++] = 1u;
        while (i < 16u)
            st->buf[i++] = 0u;
        poly1305_blocks(st, st->buf, 16u, true);
    }

    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint32_t c;
    c = h1 >> 26;
    h1 &= 0x3ffffffu;
    h2 += c;
    c = h2 >> 26;
    h2 &= 0x3ffffffu;
    h3 += c;
    c = h3 >> 26;
    h3 &= 0x3ffffffu;
    h4 += c;
    c = h4 >> 26;
    h4 &= 0x3ffffffu;
    h0 += c * 5u;
    c = h0 >> 26;
    h0 &= 0x3ffffffu;
    h1 += c;

    uint32_t g0 = h0 + 5u;
    c = g0 >> 26;
    g0 &= 0x3ffffffu;
    uint32_t g1 = h1 + c;
    c = g1 >> 26;
    g1 &= 0x3ffffffu;
    uint32_t g2 = h2 + c;
    c = g2 >> 26;
    g2 &= 0x3ffffffu;
    uint32_t g3 = h3 + c;
    c = g3 >> 26;
    g3 &= 0x3ffffffu;
    uint32_t g4 = h4 + c - (1u << 26);

    uint32_t mask = (g4 >> 31) - 1u;
    g0 &= mask;
    g1 &= mask;
    g2 &= mask;
    g3 &= mask;
    g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    h0 = (h0) | (h1 << 26);
    h1 = (h1 >> 6) | (h2 << 20);
    h2 = (h2 >> 12) | (h3 << 14);
    h3 = (h3 >> 18) | (h4 << 8);

    uint64_t f;
    f = (uint64_t)h0 + st->pad[0];
    h0 = (uint32_t)f;
    f = (uint64_t)h1 + st->pad[1] + (f >> 32);
    h1 = (uint32_t)f;
    f = (uint64_t)h2 + st->pad[2] + (f >> 32);
    h2 = (uint32_t)f;
    f = (uint64_t)h3 + st->pad[3] + (f >> 32);
    h3 = (uint32_t)f;

    wr_le32(mac + 0u, h0);
    wr_le32(mac + 4u, h1);
    wr_le32(mac + 8u, h2);
    wr_le32(mac + 12u, h3);

    hv_crypto_memzero(st, sizeof(*st));
}

static void poly1305_aead_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                              size_t aad_len, const uint8_t *ct, size_t ct_len, uint8_t tag[16])
{
    static const uint8_t zeros[16] = { 0 };
    uint8_t otk_block[64];
    uint8_t lens[16];
    poly1305_ctx_t pctx;

    chacha20_block(key, 0u, nonce, otk_block);
    poly1305_init(&pctx, otk_block);

    if (aad && aad_len > 0u) {
        poly1305_update(&pctx, aad, aad_len);
        size_t pad = (16u - (aad_len & 15u)) & 15u;
        if (pad > 0u)
            poly1305_update(&pctx, zeros, pad);
    }

    if (ct && ct_len > 0u) {
        poly1305_update(&pctx, ct, ct_len);
        size_t pad = (16u - (ct_len & 15u)) & 15u;
        if (pad > 0u)
            poly1305_update(&pctx, zeros, pad);
    }

    wr_le64(lens, (uint64_t)aad_len);
    wr_le64(lens + 8u, (uint64_t)ct_len);
    poly1305_update(&pctx, lens, 16u);
    poly1305_final(&pctx, tag);

    hv_crypto_memzero(otk_block, sizeof(otk_block));
}

void hv_chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12],
                                  const uint8_t *aad, size_t aad_len, const uint8_t *pt,
                                  size_t pt_len, uint8_t *ct, uint8_t tag[16])
{
    if (pt_len > 0u && pt && ct)
        chacha20_xor(key, 1u, nonce, pt, ct, pt_len);
    poly1305_aead_tag(key, nonce, aad, aad_len, ct, pt_len, tag);
}

bool hv_chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12],
                                  const uint8_t *aad, size_t aad_len, const uint8_t *ct,
                                  size_t ct_len, const uint8_t tag[16], uint8_t *pt)
{
    uint8_t expected[16];
    poly1305_aead_tag(key, nonce, aad, aad_len, ct, ct_len, expected);
    if (!hv_crypto_ct_eq(expected, tag, 16u)) {
        if (pt && ct_len > 0u)
            hv_crypto_memzero(pt, ct_len);
        hv_crypto_memzero(expected, sizeof(expected));
        return false;
    }
    hv_crypto_memzero(expected, sizeof(expected));
    if (ct_len > 0u && ct && pt)
        chacha20_xor(key, 1u, nonce, ct, pt, ct_len);
    return true;
}

/* ============================================================================
 * NIST P-256 (secp256r1) — CIOS Montgomery Arithmetic & Complete RCB Formula
 * ============================================================================ */

static const uint32_t P256_P[8] = {
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu
};
static const uint32_t P256_P_RR[8] = {
    0x00000003u, 0x00000000u, 0xffffffffu, 0xfffffffbu,
    0xfffffffeu, 0xffffffffu, 0xfffffffdu, 0x00000004u
};
static const uint32_t P256_P_ONE_M[8] = {
    0x00000001u, 0x00000000u, 0x00000000u, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xfffffffeu, 0x00000000u
};
static const uint32_t P256_P_MINUS_2[8] = {
    0xfffffffdu, 0xffffffffu, 0xffffffffu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu
};
static const uint32_t P256_N[8] = {
    0xfc632551u, 0xf3b9cac2u, 0xa7179e84u, 0xbce6faadu,
    0xffffffffu, 0xffffffffu, 0x00000000u, 0xffffffffu
};
static const uint32_t P256_N_RR[8] = {
    0xbe79eea2u, 0x83244c95u, 0x49bd6fa6u, 0x4699799cu,
    0x2b6bec59u, 0x2845b239u, 0xf3d95620u, 0x66e12d94u
};
static const uint32_t P256_N_ONE_M[8] = {
    0x039cdaafu, 0x0c46353du, 0x58e8617bu, 0x43190552u,
    0x00000000u, 0x00000000u, 0xffffffffu, 0x00000000u
};
static const uint32_t P256_N_MINUS_2[8] = {
    0xfc63254fu, 0xf3b9cac2u, 0xa7179e84u, 0xbce6faadu,
    0xffffffffu, 0xffffffffu, 0x00000000u, 0xffffffffu
};
static const uint32_t P256_B[8] = {
    0x27d2604bu, 0x3bce3c3eu, 0xcc53b0f6u, 0x651d06b0u,
    0x769886bcu, 0xb3ebbd55u, 0xaa3a93e7u, 0x5ac635d8u
};
static const uint32_t P256_GX[8] = {
    0xd898c296u, 0xf4a13945u, 0x2deb33a0u, 0x77037d81u,
    0x63a440f2u, 0xf8bce6e5u, 0xe12c4247u, 0x6b17d1f2u
};
static const uint32_t P256_GY[8] = {
    0x37bf51f5u, 0xcbb64068u, 0x6b315eceu, 0x2bce3357u,
    0x7c0f9e16u, 0x8ee7eb4au, 0xfe1a7f9bu, 0x4fe342e2u
};

#define P256_P_N0 0x00000001u
#define P256_N_N0 0xee00bc4fu

static const uint32_t U256_ONE[8] = { 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };

static void u256_from_be(uint32_t out[8], const uint8_t in[32])
{
    for (unsigned int i = 0; i < 8u; i++)
        out[7u - i] = rd_be32(in + i * 4u);
}

static void u256_to_be(uint8_t out[32], const uint32_t in[8])
{
    for (unsigned int i = 0; i < 8u; i++)
        wr_be32(out + i * 4u, in[7u - i]);
}

static bool u256_is_zero(const uint32_t a[8])
{
    uint32_t acc = 0u;
    for (unsigned int i = 0; i < 8u; i++)
        acc |= a[i];
    return acc == 0u;
}

static int u256_cmp(const uint32_t a[8], const uint32_t b[8])
{
    for (int i = 7; i >= 0; i--) {
        if (a[i] < b[i])
            return -1;
        if (a[i] > b[i])
            return 1;
    }
    return 0;
}

static void u256_copy(uint32_t dst[8], const uint32_t src[8])
{
    for (unsigned int i = 0; i < 8u; i++)
        dst[i] = src[i];
}

static void u256_cswap(uint32_t a[8], uint32_t b[8], uint32_t swap)
{
    uint32_t mask = (uint32_t)0 - (swap & 1u);
    for (unsigned int i = 0; i < 8u; i++) {
        uint32_t t = (a[i] ^ b[i]) & mask;
        a[i] ^= t;
        b[i] ^= t;
    }
}

static void mod_add(uint32_t out[8], const uint32_t a[8], const uint32_t b[8],
                    const uint32_t mod[8])
{
    uint32_t t[8], sub[8];
    uint64_t carry = 0u;
    for (unsigned int i = 0; i < 8u; i++) {
        uint64_t v = (uint64_t)a[i] + (uint64_t)b[i] + carry;
        t[i] = (uint32_t)v;
        carry = v >> 32;
    }
    uint64_t borrow = 0u;
    for (unsigned int i = 0; i < 8u; i++) {
        uint64_t diff = (uint64_t)t[i] - (uint64_t)mod[i] - borrow;
        sub[i] = (uint32_t)diff;
        borrow = (diff >> 63) & 1ULL;
    }
    uint32_t use_sub = (uint32_t)(carry | (borrow ^ 1ULL));
    uint32_t mask = (uint32_t)0 - (uint32_t)(use_sub != 0u);
    for (unsigned int i = 0; i < 8u; i++)
        out[i] = (sub[i] & mask) | (t[i] & ~mask);
}

static void mod_sub(uint32_t out[8], const uint32_t a[8], const uint32_t b[8],
                    const uint32_t mod[8])
{
    uint32_t t[8], add[8];
    uint64_t borrow = 0u;
    for (unsigned int i = 0; i < 8u; i++) {
        uint64_t diff = (uint64_t)a[i] - (uint64_t)b[i] - borrow;
        t[i] = (uint32_t)diff;
        borrow = (diff >> 63) & 1ULL;
    }
    uint64_t carry = 0u;
    for (unsigned int i = 0; i < 8u; i++) {
        uint64_t v = (uint64_t)t[i] + (uint64_t)mod[i] + carry;
        add[i] = (uint32_t)v;
        carry = v >> 32;
    }
    uint32_t mask = (uint32_t)0 - (uint32_t)(borrow & 1ULL);
    for (unsigned int i = 0; i < 8u; i++)
        out[i] = (add[i] & mask) | (t[i] & ~mask);
}

static void mont_mul(uint32_t out[8], const uint32_t a[8], const uint32_t b[8],
                     const uint32_t mod[8], uint32_t n0)
{
    uint32_t t[10];
    for (unsigned int i = 0; i < 10u; i++)
        t[i] = 0u;

    for (unsigned int i = 0; i < 8u; i++) {
        uint64_t carry = 0u;
        for (unsigned int j = 0; j < 8u; j++) {
            uint64_t v = (uint64_t)t[j] + (uint64_t)a[j] * (uint64_t)b[i] + carry;
            t[j] = (uint32_t)v;
            carry = v >> 32;
        }
        uint64_t v = (uint64_t)t[8] + carry;
        t[8] = (uint32_t)v;
        t[9] = (uint32_t)(v >> 32);

        uint32_t m = t[0] * n0;
        carry = ((uint64_t)t[0] + (uint64_t)m * (uint64_t)mod[0]) >> 32;
        for (unsigned int j = 1u; j < 8u; j++) {
            v = (uint64_t)t[j] + (uint64_t)m * (uint64_t)mod[j] + carry;
            t[j - 1u] = (uint32_t)v;
            carry = v >> 32;
        }
        v = (uint64_t)t[8] + carry;
        t[7] = (uint32_t)v;
        t[8] = t[9] + (uint32_t)(v >> 32);
    }

    uint32_t sub[8];
    uint64_t borrow = 0u;
    for (unsigned int i = 0; i < 8u; i++) {
        uint64_t diff = (uint64_t)t[i] - (uint64_t)mod[i] - borrow;
        sub[i] = (uint32_t)diff;
        borrow = (diff >> 63) & 1ULL;
    }
    uint32_t use_sub = (uint32_t)((uint64_t)t[8] | (borrow ^ 1ULL));
    uint32_t mask = (uint32_t)0 - (uint32_t)(use_sub != 0u);
    for (unsigned int i = 0; i < 8u; i++)
        out[i] = (sub[i] & mask) | (t[i] & ~mask);
}

static void mont_exp(uint32_t out[8], const uint32_t base_m[8], const uint32_t exp[8],
                     const uint32_t one_m[8], const uint32_t mod[8], uint32_t n0)
{
    uint32_t res[8], cur[8];
    u256_copy(res, one_m);
    u256_copy(cur, base_m);

    for (unsigned int i = 0; i < 8u; i++) {
        uint32_t w = exp[i];
        for (unsigned int bit = 0; bit < 32u; bit++) {
            uint32_t prod[8];
            mont_mul(prod, res, cur, mod, n0);
            uint32_t mask = (uint32_t)0 - ((w >> bit) & 1u);
            for (unsigned int k = 0; k < 8u; k++)
                res[k] = (prod[k] & mask) | (res[k] & ~mask);
            mont_mul(cur, cur, cur, mod, n0);
        }
    }
    u256_copy(out, res);
}

/* Field (mod p) helpers in Montgomery form */
static inline void fp_add(uint32_t r[8], const uint32_t a[8], const uint32_t b[8])
{
    mod_add(r, a, b, P256_P);
}

static inline void fp_sub(uint32_t r[8], const uint32_t a[8], const uint32_t b[8])
{
    mod_sub(r, a, b, P256_P);
}

static inline void fp_mul(uint32_t r[8], const uint32_t a[8], const uint32_t b[8])
{
    mont_mul(r, a, b, P256_P, P256_P_N0);
}

static inline void fp_to_mont(uint32_t r[8], const uint32_t a[8])
{
    fp_mul(r, a, P256_P_RR);
}

static inline void fp_from_mont(uint32_t r[8], const uint32_t a[8])
{
    fp_mul(r, a, U256_ONE);
}

static void fp_inv(uint32_t r[8], const uint32_t a_m[8])
{
    mont_exp(r, a_m, P256_P_MINUS_2, P256_P_ONE_M, P256_P, P256_P_N0);
}

/* Scalar (mod n) helpers in Montgomery form */
static inline void fn_add(uint32_t r[8], const uint32_t a[8], const uint32_t b[8])
{
    mod_add(r, a, b, P256_N);
}

static inline void fn_mul(uint32_t r[8], const uint32_t a[8], const uint32_t b[8])
{
    mont_mul(r, a, b, P256_N, P256_N_N0);
}

static inline void fn_to_mont(uint32_t r[8], const uint32_t a[8])
{
    fn_mul(r, a, P256_N_RR);
}

static inline void fn_from_mont(uint32_t r[8], const uint32_t a[8])
{
    fn_mul(r, a, U256_ONE);
}

static void fn_inv(uint32_t r[8], const uint32_t a_m[8])
{
    mont_exp(r, a_m, P256_N_MINUS_2, P256_N_ONE_M, P256_N, P256_N_N0);
}

typedef struct {
    uint32_t X[8];
    uint32_t Y[8];
    uint32_t Z[8];
} p256_proj_t;

static void p256_proj_cswap(p256_proj_t *a, p256_proj_t *b, uint32_t swap)
{
    u256_cswap(a->X, b->X, swap);
    u256_cswap(a->Y, b->Y, swap);
    u256_cswap(a->Z, b->Z, swap);
}

/*
 * Renes-Costello-Batina (2015, ePrint 2015/1060 Algorithm 4):
 * Complete, exception-free projective addition for a = -3 curves (Montgomery coords).
 */
static void p256_add_complete(p256_proj_t *out, const p256_proj_t *P, const p256_proj_t *Q,
                              const uint32_t b_m[8])
{
    uint32_t t0[8], t1[8], t2[8], t3[8], t4[8];
    uint32_t X3[8], Y3[8], Z3[8];

    fp_mul(t0, P->X, Q->X);
    fp_mul(t1, P->Y, Q->Y);
    fp_mul(t2, P->Z, Q->Z);
    fp_add(t3, P->X, P->Y);
    fp_add(t4, Q->X, Q->Y);
    fp_mul(t3, t3, t4);
    fp_add(t4, t0, t1);
    fp_sub(t3, t3, t4);
    fp_add(t4, P->Y, P->Z);
    fp_add(X3, Q->Y, Q->Z);
    fp_mul(t4, t4, X3);
    fp_add(X3, t1, t2);
    fp_sub(t4, t4, X3);
    fp_add(X3, P->X, P->Z);
    fp_add(Y3, Q->X, Q->Z);
    fp_mul(X3, X3, Y3);
    fp_add(Y3, t0, t2);
    fp_sub(Y3, X3, Y3);
    fp_mul(Z3, b_m, t2);
    fp_sub(X3, Y3, Z3);
    fp_add(Z3, X3, X3);
    fp_add(X3, X3, Z3);
    fp_sub(Z3, t1, X3);
    fp_add(X3, t1, X3);
    fp_mul(Y3, b_m, Y3);
    fp_add(t1, t2, t2);
    fp_add(t2, t1, t2);
    fp_sub(Y3, Y3, t2);
    fp_sub(Y3, Y3, t0);
    fp_add(t1, Y3, Y3);
    fp_add(Y3, t1, Y3);
    fp_add(t1, t0, t0);
    fp_add(t0, t1, t0);
    fp_sub(t0, t0, t2);
    fp_mul(t1, t4, Y3);
    fp_mul(t2, t0, Y3);
    fp_mul(Y3, X3, Z3);
    fp_add(Y3, Y3, t2);
    fp_mul(X3, t3, X3);
    fp_sub(X3, X3, t1);
    fp_mul(Z3, t4, Z3);
    fp_mul(t1, t3, t0);
    fp_add(Z3, Z3, t1);

    u256_copy(out->X, X3);
    u256_copy(out->Y, Y3);
    u256_copy(out->Z, Z3);
}

static bool p256_on_curve_limbs(const uint32_t x[8], const uint32_t y[8])
{
    if (u256_cmp(x, P256_P) >= 0 || u256_cmp(y, P256_P) >= 0)
        return false;

    uint32_t xm[8], ym[8], bm[8], lhs[8], rhs[8], x2[8], x3[8], three_x[8];
    fp_to_mont(xm, x);
    fp_to_mont(ym, y);
    fp_to_mont(bm, P256_B);

    fp_mul(lhs, ym, ym);       /* y^2 */
    fp_mul(x2, xm, xm);        /* x^2 */
    fp_mul(x3, x2, xm);        /* x^3 */
    fp_add(three_x, xm, xm);   /* 2x */
    fp_add(three_x, three_x, xm); /* 3x */
    fp_sub(rhs, x3, three_x);  /* x^3 - 3x */
    fp_add(rhs, rhs, bm);      /* x^3 - 3x + b */

    return u256_cmp(lhs, rhs) == 0;
}

bool hv_p256_point_is_on_curve(const uint8_t x[32], const uint8_t y[32])
{
    if (!x || !y)
        return false;
    uint32_t lx[8], ly[8];
    u256_from_be(lx, x);
    u256_from_be(ly, y);
    return p256_on_curve_limbs(lx, ly);
}

static void p256_scalarmult_proj(p256_proj_t *out, const uint32_t scalar[8], const uint32_t px[8],
                                 const uint32_t py[8])
{
    uint32_t bm[8];
    fp_to_mont(bm, P256_B);

    p256_proj_t R0, R1;
    tpm_memset(&R0, 0u, sizeof(R0));
    u256_copy(R0.Y, P256_P_ONE_M); /* Identity point (0 : 1 : 0) */

    fp_to_mont(R1.X, px);
    fp_to_mont(R1.Y, py);
    u256_copy(R1.Z, P256_P_ONE_M);

    /* Constant-time Montgomery ladder with RCB complete addition */
    uint32_t prev_bit = 0u;
    for (int limb = 7; limb >= 0; limb--) {
        uint32_t w = scalar[limb];
        for (int bit_idx = 31; bit_idx >= 0; bit_idx--) {
            uint32_t bit = (w >> bit_idx) & 1u;
            p256_proj_cswap(&R0, &R1, bit ^ prev_bit);
            prev_bit = bit;
            p256_proj_t sum, dbl;
            p256_add_complete(&sum, &R0, &R1, bm);
            p256_add_complete(&dbl, &R0, &R0, bm);
            R1 = sum;
            R0 = dbl;
        }
    }
    p256_proj_cswap(&R0, &R1, prev_bit);
    *out = R0;
    hv_crypto_memzero(&R0, sizeof(R0));
    hv_crypto_memzero(&R1, sizeof(R1));
}

static bool p256_proj_to_affine(uint8_t out_x[32], uint8_t out_y[32], const p256_proj_t *P)
{
    if (u256_is_zero(P->Z))
        return false;

    uint32_t zi[8], xm[8], ym[8], x[8], y[8];
    fp_inv(zi, P->Z);
    fp_mul(xm, P->X, zi);
    fp_mul(ym, P->Y, zi);
    fp_from_mont(x, xm);
    fp_from_mont(y, ym);
    u256_to_be(out_x, x);
    u256_to_be(out_y, y);
    return true;
}

bool hv_p256_scalarmult(const uint8_t d[32], const uint8_t px[32], const uint8_t py[32],
                        uint8_t out_x[32], uint8_t out_y[32])
{
    if (!d || !px || !py || !out_x || !out_y)
        return false;
    uint32_t ld[8], lx[8], ly[8];
    u256_from_be(ld, d);
    u256_from_be(lx, px);
    u256_from_be(ly, py);

    if (u256_is_zero(ld) || u256_cmp(ld, P256_N) >= 0) {
        hv_crypto_memzero(ld, sizeof(ld));
        return false;
    }
    if (!p256_on_curve_limbs(lx, ly)) {
        hv_crypto_memzero(ld, sizeof(ld));
        return false;
    }

    p256_proj_t R;
    p256_scalarmult_proj(&R, ld, lx, ly);
    bool ok = p256_proj_to_affine(out_x, out_y, &R);
    hv_crypto_memzero(ld, sizeof(ld));
    hv_crypto_memzero(&R, sizeof(R));
    return ok;
}

bool hv_p256_scalarmult_base(const uint8_t d[32], uint8_t out_x[32], uint8_t out_y[32])
{
    if (!d || !out_x || !out_y)
        return false;
    uint32_t ld[8];
    u256_from_be(ld, d);
    if (u256_is_zero(ld) || u256_cmp(ld, P256_N) >= 0) {
        hv_crypto_memzero(ld, sizeof(ld));
        return false;
    }
    p256_proj_t R;
    p256_scalarmult_proj(&R, ld, P256_GX, P256_GY);
    bool ok = p256_proj_to_affine(out_x, out_y, &R);
    hv_crypto_memzero(ld, sizeof(ld));
    hv_crypto_memzero(&R, sizeof(R));
    return ok;
}

static void u256_reduce_n(uint32_t a[8])
{
    if (u256_cmp(a, P256_N) >= 0)
        mod_sub(a, a, P256_N, P256_N);
}

bool hv_p256_ecdsa_sign_k(const uint8_t d[32], const uint8_t hash[32], const uint8_t k[32],
                          uint8_t out_r[32], uint8_t out_s[32])
{
    if (!d || !hash || !k || !out_r || !out_s)
        return false;

    uint32_t ld[8], lk[8], lz[8];
    u256_from_be(ld, d);
    u256_from_be(lk, k);
    u256_from_be(lz, hash);
    u256_reduce_n(lz);

    if (u256_is_zero(ld) || u256_cmp(ld, P256_N) >= 0 || u256_is_zero(lk) ||
        u256_cmp(lk, P256_N) >= 0) {
        hv_crypto_memzero(ld, sizeof(ld));
        hv_crypto_memzero(lk, sizeof(lk));
        return false;
    }

    uint8_t rx_b[32], ry_b[32];
    if (!hv_p256_scalarmult_base(k, rx_b, ry_b)) {
        hv_crypto_memzero(ld, sizeof(ld));
        hv_crypto_memzero(lk, sizeof(lk));
        return false;
    }

    uint32_t lr[8];
    u256_from_be(lr, rx_b);
    u256_reduce_n(lr);
    if (u256_is_zero(lr)) {
        hv_crypto_memzero(ld, sizeof(ld));
        hv_crypto_memzero(lk, sizeof(lk));
        return false;
    }

    /* s = k^-1 * (z + r * d) mod n */
    uint32_t dm[8], km[8], kinv[8], rm[8], zm[8], rdm[8], sum[8], sm[8], ls[8];
    fn_to_mont(dm, ld);
    fn_to_mont(km, lk);
    fn_to_mont(rm, lr);
    fn_to_mont(zm, lz);
    fn_inv(kinv, km);
    fn_mul(rdm, rm, dm);
    fn_add(sum, zm, rdm);
    fn_mul(sm, kinv, sum);
    fn_from_mont(ls, sm);

    bool ok = !u256_is_zero(ls);
    if (ok) {
        u256_to_be(out_r, lr);
        u256_to_be(out_s, ls);
    }

    hv_crypto_memzero(ld, sizeof(ld));
    hv_crypto_memzero(lk, sizeof(lk));
    hv_crypto_memzero(dm, sizeof(dm));
    hv_crypto_memzero(km, sizeof(km));
    hv_crypto_memzero(kinv, sizeof(kinv));
    return ok;
}

bool hv_p256_ecdsa_sign(hv_drbg_ctx_t *drbg, const uint8_t d[32], const uint8_t hash[32],
                        uint8_t out_r[32], uint8_t out_s[32])
{
    if (!drbg || !d || !hash || !out_r || !out_s)
        return false;

    uint8_t k_bytes[32];
    for (unsigned int attempt = 0; attempt < 32u; attempt++) {
        if (hv_drbg_generate(drbg, k_bytes, sizeof(k_bytes), hash, 32u) != HV_DRBG_OK) {
            hv_crypto_memzero(k_bytes, sizeof(k_bytes));
            return false;
        }
        if (hv_p256_ecdsa_sign_k(d, hash, k_bytes, out_r, out_s)) {
            hv_crypto_memzero(k_bytes, sizeof(k_bytes));
            return true;
        }
    }
    hv_crypto_memzero(k_bytes, sizeof(k_bytes));
    return false;
}

bool hv_p256_ecdsa_verify(const uint8_t qx[32], const uint8_t qy[32], const uint8_t hash[32],
                          const uint8_t r[32], const uint8_t s[32])
{
    if (!qx || !qy || !hash || !r || !s)
        return false;

    uint32_t lqx[8], lqy[8], lr[8], ls[8], lz[8];
    u256_from_be(lqx, qx);
    u256_from_be(lqy, qy);
    u256_from_be(lr, r);
    u256_from_be(ls, s);
    u256_from_be(lz, hash);
    u256_reduce_n(lz);

    if (!p256_on_curve_limbs(lqx, lqy))
        return false;
    if (u256_is_zero(lr) || u256_cmp(lr, P256_N) >= 0)
        return false;
    if (u256_is_zero(ls) || u256_cmp(ls, P256_N) >= 0)
        return false;

    /* w = s^-1 mod n; u1 = z*w mod n; u2 = r*w mod n */
    uint32_t sm[8], wm[8], zm[8], rm[8], u1m[8], u2m[8], u1[8], u2[8];
    fn_to_mont(sm, ls);
    fn_inv(wm, sm);
    fn_to_mont(zm, lz);
    fn_to_mont(rm, lr);
    fn_mul(u1m, zm, wm);
    fn_mul(u2m, rm, wm);
    fn_from_mont(u1, u1m);
    fn_from_mont(u2, u2m);

    /* X = u1*G + u2*Q */
    p256_proj_t P1, P2, X;
    uint32_t bm[8];
    fp_to_mont(bm, P256_B);
    p256_scalarmult_proj(&P1, u1, P256_GX, P256_GY);
    p256_scalarmult_proj(&P2, u2, lqx, lqy);
    p256_add_complete(&X, &P1, &P2, bm);

    uint8_t xx_b[32], xy_b[32];
    if (!p256_proj_to_affine(xx_b, xy_b, &X))
        return false;

    uint32_t lx[8];
    u256_from_be(lx, xx_b);
    u256_reduce_n(lx);
    return u256_cmp(lx, lr) == 0;
}

/* ============================================================================
 * TPM 2.0 Object, Session & Authorization Helpers
 * ============================================================================ */

static void tpm_derive_p256_scalar_from_seed(const uint8_t seed[32], const uint8_t *label,
                                             size_t label_len, const uint8_t *context,
                                             size_t context_len, uint8_t out_d[32])
{
    uint8_t prk[32];
    hv_hkdf_sha256_extract(label, label_len, seed, 32u, prk);
    for (uint8_t ctr = 0u; ctr < 16u; ctr++) {
        uint8_t info[96];
        size_t pos = 0u;
        size_t take = (context_len > 64u) ? 64u : context_len;
        if (context && take > 0u) {
            tpm_memcpy(info, context, take);
            pos += take;
        }
        info[pos++] = ctr;
        hv_hkdf_sha256_expand(prk, info, pos, out_d, 32u);
        uint32_t ld[8];
        u256_from_be(ld, out_d);
        if (!u256_is_zero(ld) && u256_cmp(ld, P256_N) < 0) {
            hv_crypto_memzero(prk, sizeof(prk));
            hv_crypto_memzero(ld, sizeof(ld));
            return;
        }
    }
    /* Unreachable with SHA-256 unless biased; force valid non-zero scalar < n */
    out_d[0] &= 0x7Fu;
    out_d[31] |= 0x01u;
    hv_crypto_memzero(prk, sizeof(prk));
}

static bool tpm_generate_p256_keypair(hv_drbg_ctx_t *drbg, uint8_t out_d[32], uint8_t out_x[32],
                                      uint8_t out_y[32])
{
    for (unsigned int attempt = 0; attempt < 32u; attempt++) {
        if (hv_drbg_generate(drbg, out_d, 32u, NULL, 0u) != HV_DRBG_OK)
            return false;
        uint32_t ld[8];
        u256_from_be(ld, out_d);
        bool valid = !u256_is_zero(ld) && u256_cmp(ld, P256_N) < 0;
        hv_crypto_memzero(ld, sizeof(ld));
        if (valid && hv_p256_scalarmult_base(out_d, out_x, out_y))
            return true;
    }
    return false;
}

static void tpm_compute_object_name(hv_tpm_object_t *obj)
{
    wr_be16(obj->name, TPM_ALG_SHA256);
    hv_sha256(obj->public_area, obj->public_len, obj->name + 2u);
    obj->name_len = 34u;
}

static hv_tpm_object_t *tpm_find_object(hv_win_tpm_ctx_t *ctx, uint32_t handle)
{
    if ((handle & TPM_HT_MASK) == TPM_HT_TRANSIENT) {
        for (unsigned int i = 0; i < HV_WIN_TPM_MAX_TRANSIENT; i++) {
            if (ctx->transient[i].in_use && ctx->transient[i].handle == handle)
                return &ctx->transient[i];
        }
    } else if ((handle & TPM_HT_MASK) == TPM_HT_PERSISTENT) {
        for (unsigned int i = 0; i < HV_WIN_TPM_MAX_PERSISTENT; i++) {
            if (ctx->persistent[i].in_use && ctx->persistent[i].handle == handle)
                return &ctx->persistent[i];
        }
    }
    return NULL;
}

static hv_tpm_object_t *tpm_alloc_transient(hv_win_tpm_ctx_t *ctx)
{
    for (unsigned int i = 0; i < HV_WIN_TPM_MAX_TRANSIENT; i++) {
        if (!ctx->transient[i].in_use) {
            tpm_memset(&ctx->transient[i], 0u, sizeof(ctx->transient[i]));
            ctx->transient[i].in_use = true;
            ctx->transient[i].handle = TPM_HT_TRANSIENT + i;
            return &ctx->transient[i];
        }
    }
    return NULL;
}

static hv_tpm_session_t *tpm_find_session(hv_win_tpm_ctx_t *ctx, uint32_t handle)
{
    for (unsigned int i = 0; i < HV_WIN_TPM_MAX_SESSIONS; i++) {
        if (ctx->sessions[i].in_use && ctx->sessions[i].handle == handle)
            return &ctx->sessions[i];
    }
    return NULL;
}

static hv_tpm_session_t *tpm_alloc_session(hv_win_tpm_ctx_t *ctx, uint8_t session_type)
{
    uint32_t base = (session_type == TPM_SE_HMAC) ? TPM_HT_HMAC_SESSION : TPM_HT_POLICY_SESSION;
    for (unsigned int i = 0; i < HV_WIN_TPM_MAX_SESSIONS; i++) {
        if (!ctx->sessions[i].in_use) {
            tpm_memset(&ctx->sessions[i], 0u, sizeof(ctx->sessions[i]));
            ctx->sessions[i].in_use = true;
            ctx->sessions[i].handle = base + i;
            ctx->sessions[i].session_type = session_type;
            return &ctx->sessions[i];
        }
    }
    return NULL;
}

static void tpm_session_reset_policy(hv_tpm_session_t *s)
{
    tpm_memset(s->policy_digest, 0u, 32u);
    s->is_auth_value_needed = false;
    s->pcr_bound = false;
    s->pcr_update_counter = 0u;
}

static const uint8_t *tpm_hierarchy_seed(const hv_win_tpm_ctx_t *ctx, uint32_t hierarchy)
{
    switch (hierarchy) {
    case TPM_RH_ENDORSEMENT:
        return ctx->eps;
    case TPM_RH_OWNER:
        return ctx->sps;
    case TPM_RH_PLATFORM:
        return ctx->pps;
    default:
        return NULL;
    }
}

static bool tpm_get_handle_name(hv_win_tpm_ctx_t *ctx, uint32_t handle, uint8_t out_name[34],
                                uint16_t *out_len)
{
    hv_tpm_object_t *obj = tpm_find_object(ctx, handle);
    if (obj) {
        tpm_memcpy(out_name, obj->name, obj->name_len);
        *out_len = obj->name_len;
        return true;
    }
    /* Permanent / PCR / Session handles use their 4-byte BE handle as Name */
    wr_be32(out_name, handle);
    *out_len = 4u;
    return true;
}

void hv_win_tpm_compute_session_hmac(const uint8_t *auth_value, size_t auth_value_len,
                                     const uint8_t cp_hash[32], const uint8_t *nonce_caller,
                                     size_t nonce_caller_len, const uint8_t *nonce_tpm,
                                     size_t nonce_tpm_len, uint8_t session_attrs,
                                     uint8_t out_hmac[32])
{
    hv_hmac_sha256_ctx_t hctx;
    hv_hmac_sha256_init(&hctx, auth_value, auth_value_len);
    hv_hmac_sha256_update(&hctx, cp_hash, 32u);
    if (nonce_caller && nonce_caller_len > 0u)
        hv_hmac_sha256_update(&hctx, nonce_caller, nonce_caller_len);
    if (nonce_tpm && nonce_tpm_len > 0u)
        hv_hmac_sha256_update(&hctx, nonce_tpm, nonce_tpm_len);
    hv_hmac_sha256_update(&hctx, &session_attrs, 1u);
    hv_hmac_sha256_final(&hctx, out_hmac);
}

/* Parsed TPMS_AUTH_COMMAND */
typedef struct {
    bool present;
    uint32_t session_handle;
    uint16_t nonce_len;
    const uint8_t *nonce;
    uint8_t attrs;
    uint16_t hmac_len;
    const uint8_t *hmac;
} tpm_auth_cmd_t;

static bool tpm_parse_auth_area(const uint8_t *buf, size_t len, size_t *pos, tpm_auth_cmd_t *out)
{
    tpm_memset(out, 0u, sizeof(*out));
    if (*pos + 4u > len)
        return false;
    uint32_t auth_size = rd_be32(buf + *pos);
    *pos += 4u;
    if (auth_size < 9u || *pos + auth_size > len)
        return false;

    size_t p = *pos;
    size_t end = *pos + auth_size;
    out->session_handle = rd_be32(buf + p);
    p += 4u;
    if (p + 2u > end)
        return false;
    out->nonce_len = rd_be16(buf + p);
    p += 2u;
    if (p + out->nonce_len + 3u > end)
        return false;
    out->nonce = buf + p;
    p += out->nonce_len;
    out->attrs = buf[p++];
    out->hmac_len = rd_be16(buf + p);
    p += 2u;
    if (p + out->hmac_len != end)
        return false;
    out->hmac = buf + p;
    out->present = true;
    *pos = end;
    return true;
}

static void tpm_compute_cphash(hv_win_tpm_ctx_t *ctx, uint32_t cc, const uint32_t *handles,
                               unsigned int num_handles, const uint8_t *params, size_t params_len,
                               uint8_t cp_hash[32])
{
    hv_sha256_ctx_t sctx;
    uint8_t be_cc[4];
    wr_be32(be_cc, cc);
    hv_sha256_init(&sctx);
    hv_sha256_update(&sctx, be_cc, 4u);
    for (unsigned int i = 0; i < num_handles; i++) {
        uint8_t name[34];
        uint16_t nlen = 0u;
        tpm_get_handle_name(ctx, handles[i], name, &nlen);
        hv_sha256_update(&sctx, name, nlen);
    }
    if (params && params_len > 0u)
        hv_sha256_update(&sctx, params, params_len);
    hv_sha256_final(&sctx, cp_hash);
}

static uint32_t tpm_verify_object_auth(hv_win_tpm_ctx_t *ctx, const hv_tpm_object_t *obj,
                                       const tpm_auth_cmd_t *auth, const uint8_t cp_hash[32],
                                       hv_tpm_session_t **used_session_out)
{
    if (used_session_out)
        *used_session_out = NULL;
    if (!auth->present)
        return TPM_RC_AUTH_UNAVAILABLE;

    if (auth->session_handle == TPM_RS_PW) {
        /* Password session is forbidden when TPMA_OBJECT_USERWITHAUTH is clear (BitLocker VMK!) */
        if ((obj->attributes & TPMA_OBJECT_USERWITHAUTH) == 0u)
            return TPM_RC_AUTH_UNAVAILABLE;
        if (auth->hmac_len != obj->auth_value_len) {
            ctx->da_failed_tries++;
            return TPM_RC_AUTH_FAIL;
        }
        if (obj->auth_value_len > 0u &&
            !hv_crypto_ct_eq(auth->hmac, obj->auth_value, obj->auth_value_len)) {
            ctx->da_failed_tries++;
            return TPM_RC_AUTH_FAIL;
        }
        return TPM_RC_SUCCESS;
    }

    hv_tpm_session_t *sess = tpm_find_session(ctx, auth->session_handle);
    if (!sess)
        return TPM_RC_HANDLE;

    if (sess->session_type == TPM_SE_TRIAL)
        return TPM_RC_ATTRIBUTES;

    if (sess->session_type == TPM_SE_HMAC) {
        if ((obj->attributes & TPMA_OBJECT_USERWITHAUTH) == 0u)
            return TPM_RC_AUTH_UNAVAILABLE;
        uint8_t exp_hmac[32];
        hv_win_tpm_compute_session_hmac(obj->auth_value, obj->auth_value_len, cp_hash, auth->nonce,
                                        auth->nonce_len, sess->nonce_tpm, sess->nonce_tpm_len,
                                        auth->attrs, exp_hmac);
        if (auth->hmac_len != 32u || !hv_crypto_ct_eq(auth->hmac, exp_hmac, 32u)) {
            hv_crypto_memzero(exp_hmac, sizeof(exp_hmac));
            ctx->da_failed_tries++;
            return TPM_RC_AUTH_FAIL;
        }
        hv_crypto_memzero(exp_hmac, sizeof(exp_hmac));
        if (used_session_out)
            *used_session_out = sess;
        return TPM_RC_SUCCESS;
    }

    /* TPM_SE_POLICY session */
    if (obj->auth_policy_len != 32u)
        return TPM_RC_POLICY_FAIL;

    /* Check PCR staleness if PolicyPCR was executed in this session */
    if (sess->pcr_bound && sess->pcr_update_counter != ctx->pcr_update_counter)
        return TPM_RC_PCR_CHANGED;

    if (!hv_crypto_ct_eq(sess->policy_digest, obj->auth_policy, 32u))
        return TPM_RC_POLICY_FAIL;

    /* If PolicyAuthValue was included in the policy chain, verify object's authValue (PIN) */
    if (sess->is_auth_value_needed) {
        uint8_t exp_hmac[32];
        hv_win_tpm_compute_session_hmac(obj->auth_value, obj->auth_value_len, cp_hash, auth->nonce,
                                        auth->nonce_len, sess->nonce_tpm, sess->nonce_tpm_len,
                                        auth->attrs, exp_hmac);
        if (auth->hmac_len != 32u || !hv_crypto_ct_eq(auth->hmac, exp_hmac, 32u)) {
            hv_crypto_memzero(exp_hmac, sizeof(exp_hmac));
            ctx->da_failed_tries++;
            return TPM_RC_AUTH_FAIL;
        }
        hv_crypto_memzero(exp_hmac, sizeof(exp_hmac));
    }

    if (used_session_out)
        *used_session_out = sess;
    return TPM_RC_SUCCESS;
}

static uint32_t tpm_verify_hierarchy_auth(hv_win_tpm_ctx_t *ctx, uint32_t hierarchy,
                                          const tpm_auth_cmd_t *auth, const uint8_t cp_hash[32])
{
    const uint8_t *expected = NULL;
    uint16_t exp_len = 0u;

    if (hierarchy == TPM_RH_OWNER) {
        expected = ctx->owner_auth;
        exp_len = ctx->owner_auth_len;
    } else if (hierarchy == TPM_RH_ENDORSEMENT) {
        expected = ctx->endorse_auth;
        exp_len = ctx->endorse_auth_len;
    } else if (hierarchy == TPM_RH_LOCKOUT) {
        expected = ctx->lockout_auth;
        exp_len = ctx->lockout_auth_len;
    } else if (hierarchy == TPM_RH_PLATFORM || hierarchy == TPM_RH_NULL) {
        exp_len = 0u;
    } else {
        return TPM_RC_HIERARCHY;
    }

    if (!auth->present) {
        return (exp_len == 0u) ? TPM_RC_SUCCESS : TPM_RC_AUTH_UNAVAILABLE;
    }

    if (auth->session_handle == TPM_RS_PW) {
        if (auth->hmac_len != exp_len)
            return TPM_RC_AUTH_FAIL;
        if (exp_len > 0u && !hv_crypto_ct_eq(auth->hmac, expected, exp_len))
            return TPM_RC_AUTH_FAIL;
        return TPM_RC_SUCCESS;
    }

    hv_tpm_session_t *sess = tpm_find_session(ctx, auth->session_handle);
    if (!sess)
        return TPM_RC_HANDLE;
    if (sess->session_type == TPM_SE_HMAC) {
        uint8_t exp_hmac[32];
        hv_win_tpm_compute_session_hmac(expected, exp_len, cp_hash, auth->nonce, auth->nonce_len,
                                        sess->nonce_tpm, sess->nonce_tpm_len, auth->attrs,
                                        exp_hmac);
        bool ok = (auth->hmac_len == 32u) && hv_crypto_ct_eq(auth->hmac, exp_hmac, 32u);
        hv_crypto_memzero(exp_hmac, sizeof(exp_hmac));
        return ok ? TPM_RC_SUCCESS : TPM_RC_AUTH_FAIL;
    }
    return TPM_RC_ATTRIBUTES;
}

static void tpm_finalize_used_session(hv_win_tpm_ctx_t *ctx, hv_tpm_session_t *sess,
                                      uint8_t session_attrs)
{
    if (!sess)
        return;
    if (sess->session_type == TPM_SE_POLICY)
        tpm_session_reset_policy(sess);
    if ((session_attrs & TPMA_SESSION_CONTINUESESSION) == 0u) {
        hv_crypto_memzero(sess, sizeof(*sess));
    } else {
        /* Roll nonceTPM on continued session per TPM 2.0 Part 1 */
        (void)hv_drbg_generate(&ctx->drbg, sess->nonce_tpm, 32u, NULL, 0u);
        sess->nonce_tpm_len = 32u;
    }
}

/* ============================================================================
 * Object Wrapping / Unwrapping (ChaCha20-Poly1305 bound to Parent + Name)
 * ============================================================================ */

/*
 * Wrapped TPM2B_PRIVATE payload format:
 *   nonce[12] || tag[16] || ciphertext[pt_len]
 * Plaintext sensitive structure (fixed layout):
 *   u16 type | u16 auth_len | u16 data_len | u16 reserved |
 *   auth_value[64] | seed_value[32] | ecc_priv[32] | sealed_data[128]
 * Total plaintext = 8 + 64 + 32 + 32 + 128 = 264 bytes -> wrapped = 292 bytes.
 */
#define TPM_WRAPPED_PT_LEN  264u
#define TPM_WRAPPED_TOT_LEN (12u + 16u + TPM_WRAPPED_PT_LEN)

static void tpm_derive_wrap_key(const uint8_t parent_seed[32], const uint8_t *obj_name,
                                size_t obj_name_len, uint8_t out_key[32])
{
    static const uint8_t salt[] = "ASIWIN-TPM2-OBJ-WRAP-V2";
    (void)hv_hkdf_sha256(salt, sizeof(salt) - 1u, parent_seed, 32u, obj_name, obj_name_len,
                         out_key, 32u);
}

static bool tpm_wrap_object_private(hv_win_tpm_ctx_t *ctx, const hv_tpm_object_t *parent,
                                    const hv_tpm_object_t *child, uint8_t out_priv[TPM_WRAPPED_TOT_LEN])
{
    uint8_t wrap_key[32];
    uint8_t nonce[12];
    uint8_t pt[TPM_WRAPPED_PT_LEN];

    if (hv_drbg_generate(&ctx->drbg, nonce, sizeof(nonce), child->name, child->name_len) !=
        HV_DRBG_OK)
        return false;

    tpm_memset(pt, 0u, sizeof(pt));
    wr_be16(pt + 0u, child->type);
    wr_be16(pt + 2u, child->auth_value_len);
    wr_be16(pt + 4u, child->sealed_len);
    wr_be16(pt + 6u, 0u);
    tpm_memcpy(pt + 8u, child->auth_value, HV_WIN_TPM_MAX_AUTH_LEN);
    tpm_memcpy(pt + 72u, child->seed_value, 32u);
    tpm_memcpy(pt + 104u, child->ecc_priv, 32u);
    tpm_memcpy(pt + 136u, child->sealed_data, HV_WIN_TPM_MAX_SEALED_LEN);

    tpm_derive_wrap_key(parent->seed_value, child->name, child->name_len, wrap_key);
    tpm_memcpy(out_priv, nonce, 12u);
    hv_chacha20_poly1305_encrypt(wrap_key, nonce, child->name, child->name_len, pt, sizeof(pt),
                                 out_priv + 28u, out_priv + 12u);

    hv_crypto_memzero(wrap_key, sizeof(wrap_key));
    hv_crypto_memzero(pt, sizeof(pt));
    return true;
}

static bool tpm_unwrap_object_private(const hv_tpm_object_t *parent, hv_tpm_object_t *child,
                                      const uint8_t *priv, size_t priv_len)
{
    if (priv_len != TPM_WRAPPED_TOT_LEN)
        return false;

    uint8_t wrap_key[32];
    uint8_t pt[TPM_WRAPPED_PT_LEN];
    tpm_derive_wrap_key(parent->seed_value, child->name, child->name_len, wrap_key);

    bool ok = hv_chacha20_poly1305_decrypt(wrap_key, priv, child->name, child->name_len,
                                           priv + 28u, sizeof(pt), priv + 12u, pt);
    hv_crypto_memzero(wrap_key, sizeof(wrap_key));
    if (!ok) {
        hv_crypto_memzero(pt, sizeof(pt));
        return false;
    }

    uint16_t type = rd_be16(pt + 0u);
    uint16_t auth_len = rd_be16(pt + 2u);
    uint16_t data_len = rd_be16(pt + 4u);
    if (type != child->type || auth_len > HV_WIN_TPM_MAX_AUTH_LEN ||
        data_len > HV_WIN_TPM_MAX_SEALED_LEN) {
        hv_crypto_memzero(pt, sizeof(pt));
        return false;
    }

    child->auth_value_len = auth_len;
    child->sealed_len = data_len;
    tpm_memcpy(child->auth_value, pt + 8u, HV_WIN_TPM_MAX_AUTH_LEN);
    tpm_memcpy(child->seed_value, pt + 72u, 32u);
    tpm_memcpy(child->ecc_priv, pt + 104u, 32u);
    tpm_memcpy(child->sealed_data, pt + 136u, HV_WIN_TPM_MAX_SEALED_LEN);

    hv_crypto_memzero(pt, sizeof(pt));
    return true;
}

/* ============================================================================
 * TPMT_PUBLIC Canonical Parser & Builder (ECC P-256 & KEYEDHASH)
 * ============================================================================ */

static bool tpm_parse_public_area(const uint8_t *pub, size_t pub_len, hv_tpm_object_t *obj,
                                  bool require_ecc_point)
{
    if (pub_len < 10u || pub_len > HV_WIN_TPM_MAX_PUBLIC_LEN)
        return false;

    size_t p = 0u;
    uint16_t type = rd_be16(pub + p);
    p += 2u;
    uint16_t name_alg = rd_be16(pub + p);
    p += 2u;
    uint32_t attrs = rd_be32(pub + p);
    p += 4u;
    if (name_alg != TPM_ALG_SHA256)
        return false;
    if (p + 2u > pub_len)
        return false;
    uint16_t ap_len = rd_be16(pub + p);
    p += 2u;
    if (ap_len > 32u || (ap_len != 0u && ap_len != 32u) || p + ap_len > pub_len)
        return false;

    obj->type = type;
    obj->name_alg = name_alg;
    obj->attributes = attrs;
    obj->auth_policy_len = ap_len;
    tpm_memset(obj->auth_policy, 0u, 32u);
    if (ap_len > 0u)
        tpm_memcpy(obj->auth_policy, pub + p, ap_len);
    p += ap_len;

    if (type == TPM_ALG_ECC) {
        /* TPMS_ECC_PARMS: symmetric(TPMT_SYM_DEF_OBJECT) + scheme(TPMT_ECC_SCHEME) + curveID(2) + kdf(2) */
        if (p + 2u > pub_len)
            return false;
        uint16_t sym_alg = rd_be16(pub + p);
        p += 2u;
        if (sym_alg != TPM_ALG_NULL) {
            /* keyBits(2) + mode(2) */
            if (p + 4u > pub_len)
                return false;
            p += 4u;
        }
        if (p + 2u > pub_len)
            return false;
        uint16_t scheme_alg = rd_be16(pub + p);
        p += 2u;
        if (scheme_alg != TPM_ALG_NULL) {
            if (p + 2u > pub_len)
                return false;
            p += 2u; /* hashAlg */
        }
        if (p + 4u > pub_len)
            return false;
        uint16_t curve_id = rd_be16(pub + p);
        p += 2u;
        uint16_t kdf_alg = rd_be16(pub + p);
        p += 2u;
        if (curve_id != TPM_ECC_NIST_P256)
            return false;
        if (kdf_alg != TPM_ALG_NULL) {
            if (p + 2u > pub_len)
                return false;
            p += 2u;
        }
        /* unique: TPMS_ECC_POINT (x: TPM2B, y: TPM2B) */
        if (p + 2u > pub_len)
            return false;
        uint16_t xlen = rd_be16(pub + p);
        p += 2u;
        if (p + xlen + 2u > pub_len)
            return false;
        const uint8_t *xp = pub + p;
        p += xlen;
        uint16_t ylen = rd_be16(pub + p);
        p += 2u;
        if (p + ylen != pub_len)
            return false;
        const uint8_t *yp = pub + p;

        if (require_ecc_point) {
            if (xlen != 32u || ylen != 32u || !hv_p256_point_is_on_curve(xp, yp))
                return false;
            tpm_memcpy(obj->ecc_pub_x, xp, 32u);
            tpm_memcpy(obj->ecc_pub_y, yp, 32u);
        }
    } else if (type == TPM_ALG_KEYEDHASH) {
        /* TPMS_KEYEDHASH_PARMS: scheme(u16, +hashAlg if HMAC) + unique(TPM2B_DIGEST) */
        if (p + 2u > pub_len)
            return false;
        uint16_t scheme = rd_be16(pub + p);
        p += 2u;
        if (scheme == TPM_ALG_HMAC) {
            if (p + 2u > pub_len)
                return false;
            p += 2u;
        } else if (scheme != TPM_ALG_NULL) {
            return false;
        }
        if (p + 2u > pub_len)
            return false;
        uint16_t ulen = rd_be16(pub + p);
        p += 2u;
        if (p + ulen != pub_len)
            return false;
    } else {
        return false;
    }

    tpm_memcpy(obj->public_area, pub, pub_len);
    obj->public_len = (uint16_t)pub_len;
    tpm_compute_object_name(obj);
    return true;
}

static bool tpm_rebuild_public_with_unique(const uint8_t *tmpl, size_t tmpl_len,
                                           hv_tpm_object_t *obj, const uint8_t *unique_digest)
{
    /* Copy everything before unique, then append the generated unique field */
    size_t p = 8u; /* type(2) + nameAlg(2) + attrs(4) */
    if (p + 2u > tmpl_len)
        return false;
    uint16_t ap_len = rd_be16(tmpl + p);
    p += 2u + ap_len;
    if (p > tmpl_len)
        return false;

    if (obj->type == TPM_ALG_ECC) {
        uint16_t sym = rd_be16(tmpl + p);
        p += 2u + ((sym != TPM_ALG_NULL) ? 4u : 0u);
        uint16_t sch = rd_be16(tmpl + p);
        p += 2u + ((sch != TPM_ALG_NULL) ? 2u : 0u);
        p += 2u; /* curveID */
        uint16_t kdf = rd_be16(tmpl + p);
        p += 2u + ((kdf != TPM_ALG_NULL) ? 2u : 0u);
        if (p + 68u > HV_WIN_TPM_MAX_PUBLIC_LEN)
            return false;
        tpm_memcpy(obj->public_area, tmpl, p);
        wr_be16(obj->public_area + p, 32u);
        tpm_memcpy(obj->public_area + p + 2u, obj->ecc_pub_x, 32u);
        wr_be16(obj->public_area + p + 34u, 32u);
        tpm_memcpy(obj->public_area + p + 36u, obj->ecc_pub_y, 32u);
        obj->public_len = (uint16_t)(p + 68u);
    } else if (obj->type == TPM_ALG_KEYEDHASH) {
        uint16_t sch = rd_be16(tmpl + p);
        p += 2u + ((sch == TPM_ALG_HMAC) ? 2u : 0u);
        if (p + 34u > HV_WIN_TPM_MAX_PUBLIC_LEN)
            return false;
        tpm_memcpy(obj->public_area, tmpl, p);
        wr_be16(obj->public_area + p, 32u);
        tpm_memcpy(obj->public_area + p + 2u, unique_digest, 32u);
        obj->public_len = (uint16_t)(p + 34u);
    } else {
        return false;
    }

    tpm_compute_object_name(obj);
    return true;
}

/* ============================================================================
 * PCR Selection Helpers
 * ============================================================================ */

static bool tpm_parse_and_hash_pcrs(const hv_win_tpm_ctx_t *ctx, const uint8_t *buf, size_t len,
                                    size_t *pos, uint8_t out_digest[32],
                                    uint32_t *out_mask, const uint8_t **raw_sel_ptr,
                                    size_t *raw_sel_len)
{
    size_t start = *pos;
    if (*pos + 4u > len)
        return false;
    uint32_t count = rd_be32(buf + *pos);
    *pos += 4u;
    if (count > 4u)
        return false;

    uint32_t mask = 0u;
    hv_sha256_ctx_t hctx;
    hv_sha256_init(&hctx);

    for (uint32_t i = 0; i < count; i++) {
        if (*pos + 3u > len)
            return false;
        uint16_t alg = rd_be16(buf + *pos);
        uint8_t sz = buf[*pos + 2u];
        *pos += 3u;
        if (sz > 4u || *pos + sz > len)
            return false;
        if (alg == TPM_ALG_SHA256) {
            for (uint8_t b = 0; b < sz; b++) {
                uint8_t byte = buf[*pos + b];
                for (unsigned int bit = 0; bit < 8u; bit++) {
                    unsigned int idx = (unsigned int)b * 8u + bit;
                    if ((byte & (1u << bit)) != 0u && idx < HV_WIN_TPM_PCR_COUNT) {
                        mask |= (1u << idx);
                        hv_sha256_update(&hctx, ctx->pcrs[idx], 32u);
                    }
                }
            }
        }
        *pos += sz;
    }

    hv_sha256_final(&hctx, out_digest);
    if (out_mask)
        *out_mask = mask;
    if (raw_sel_ptr)
        *raw_sel_ptr = buf + start;
    if (raw_sel_len)
        *raw_sel_len = *pos - start;
    return true;
}

/* ============================================================================
 * Response Writer Helper
 * ============================================================================ */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    bool overflow;
} tpm_writer_t;

static void tw_init(tpm_writer_t *w, uint8_t *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap;
    w->pos = 0u;
    w->overflow = false;
}

static void tw_bytes(tpm_writer_t *w, const uint8_t *src, size_t n)
{
    if (w->overflow || w->pos + n > w->cap) {
        w->overflow = true;
        return;
    }
    tpm_memcpy(w->buf + w->pos, src, n);
    w->pos += n;
}

static void tw_u8(tpm_writer_t *w, uint8_t v)
{
    tw_bytes(w, &v, 1u);
}

static void tw_be16(tpm_writer_t *w, uint16_t v)
{
    uint8_t b[2];
    wr_be16(b, v);
    tw_bytes(w, b, 2u);
}

static void tw_be32(tpm_writer_t *w, uint32_t v)
{
    uint8_t b[4];
    wr_be32(b, v);
    tw_bytes(w, b, 4u);
}

static void tw_be64(tpm_writer_t *w, uint64_t v)
{
    uint8_t b[8];
    wr_be64(b, v);
    tw_bytes(w, b, 8u);
}

static void tw_tpm2b(tpm_writer_t *w, const uint8_t *data, uint16_t len)
{
    tw_be16(w, len);
    if (len > 0u)
        tw_bytes(w, data, len);
}

static uint32_t tpm_write_error(uint8_t *rsp, size_t rsp_cap, size_t *out_len, uint32_t rc)
{
    if (rsp && rsp_cap >= 10u) {
        wr_be16(rsp + 0u, TPM_ST_NO_SESSIONS);
        wr_be32(rsp + 2u, 10u);
        wr_be32(rsp + 6u, rc);
    }
    if (out_len)
        *out_len = (rsp && rsp_cap >= 10u) ? 10u : 0u;
    return rc;
}

static uint32_t tpm_finish_response(uint8_t *rsp, size_t rsp_cap, size_t *out_len, bool has_sess,
                                    uint32_t resp_handle, bool has_resp_handle,
                                    const uint8_t *params, size_t params_len,
                                    const hv_tpm_session_t *sess, uint8_t sess_attrs)
{
    tpm_writer_t w;
    tw_init(&w, rsp, rsp_cap);
    tw_be16(&w, has_sess ? TPM_ST_SESSIONS : TPM_ST_NO_SESSIONS);
    tw_be32(&w, 0u); /* patched below */
    tw_be32(&w, TPM_RC_SUCCESS);
    if (has_resp_handle)
        tw_be32(&w, resp_handle);
    if (has_sess)
        tw_be32(&w, (uint32_t)params_len);
    if (params_len > 0u)
        tw_bytes(&w, params, params_len);
    if (has_sess) {
        /* TPMS_AUTH_RESPONSE: nonceTPM + sessionAttributes + hmac(0) */
        if (sess && sess->in_use)
            tw_tpm2b(&w, sess->nonce_tpm, sess->nonce_tpm_len);
        else
            tw_be16(&w, 0u);
        tw_u8(&w, sess_attrs);
        tw_be16(&w, 0u);
    }
    if (w.overflow)
        return tpm_write_error(rsp, rsp_cap, out_len, TPM_RC_MEMORY);

    wr_be32(rsp + 2u, (uint32_t)w.pos);
    if (out_len)
        *out_len = w.pos;
    return TPM_RC_SUCCESS;
}

/* ============================================================================
 * Lifecycle & Separate HKDF Hierarchy Seeds (EPS / SPS / PPS)
 * ============================================================================ */

static void tpm_derive_hierarchy_seeds(hv_win_tpm_ctx_t *ctx, const uint8_t *machine_ikm,
                                       size_t machine_ikm_len)
{
    static const uint8_t salt[] = "ASIWIN-FTPM-V2-HIERARCHIES";
    static const uint8_t info_eps[] = "ASIWIN-TPM2-EPS-V2";
    static const uint8_t info_sps[] = "ASIWIN-TPM2-SPS-V2";
    static const uint8_t info_pps[] = "ASIWIN-TPM2-PPS-V2";
    static const uint8_t info_vault[] = "ASIWIN-TPM2-VAULT-AEAD-V2";
    static const uint8_t info_fp[] = "ASIWIN-TPM2-SEED-FINGERPRINT-V2";

    uint8_t prk[32];
    hv_hkdf_sha256_extract(salt, sizeof(salt) - 1u, machine_ikm, machine_ikm_len, prk);
    (void)hv_hkdf_sha256_expand(prk, info_eps, sizeof(info_eps) - 1u, ctx->eps, 32u);
    (void)hv_hkdf_sha256_expand(prk, info_sps, sizeof(info_sps) - 1u, ctx->sps, 32u);
    (void)hv_hkdf_sha256_expand(prk, info_pps, sizeof(info_pps) - 1u, ctx->pps, 32u);
    (void)hv_hkdf_sha256_expand(prk, info_vault, sizeof(info_vault) - 1u, ctx->vault_aead_key, 32u);
    (void)hv_hkdf_sha256_expand(prk, info_fp, sizeof(info_fp) - 1u, ctx->seed_fingerprint, 32u);
    hv_crypto_memzero(prk, sizeof(prk));
}

int hv_win_tpm_init(hv_win_tpm_ctx_t *ctx, hv_win_build_profile_t build_profile,
                    const uint8_t *machine_ikm, size_t machine_ikm_len,
                    const hv_drbg_entropy_ops_t *entropy_ops)
{
    if (!ctx || !machine_ikm || machine_ikm_len < 16u)
        return -1;

    if (hv_drbg_selftest() != HV_DRBG_OK)
        return -2;

    hv_crypto_memzero(ctx, sizeof(*ctx));
    ctx->build_profile = build_profile;
    ctx->active_locality = -1;
    ctx->cmd_size = HV_WIN_TPM_DATA_BUF_SIZE;
    ctx->rsp_size = HV_WIN_TPM_DATA_BUF_SIZE;

    static const uint8_t pers[] = "ASIWIN-EL2-FTPM-DRBG-V2";
    if (entropy_ops) {
        if (hv_drbg_instantiate_platform(&ctx->drbg, entropy_ops, machine_ikm, machine_ikm_len,
                                         pers, sizeof(pers) - 1u) != HV_DRBG_OK)
            return -3;
    } else {
        uint8_t seed48[48];
        static const uint8_t fallback_info[] = "ASIWIN-FTPM-FALLBACK-SEED";
        (void)hv_hkdf_sha256(pers, sizeof(pers) - 1u, machine_ikm, machine_ikm_len, fallback_info,
                             sizeof(fallback_info) - 1u, seed48, sizeof(seed48));
        hv_drbg_status_t st =
            hv_drbg_instantiate(&ctx->drbg, seed48, 32u, seed48 + 32u, 16u, pers, sizeof(pers) - 1u);
        hv_crypto_memzero(seed48, sizeof(seed48));
        if (st != HV_DRBG_OK)
            return -3;
    }

    tpm_derive_hierarchy_seeds(ctx, machine_ikm, machine_ikm_len);
    if (hv_drbg_generate(&ctx->drbg, ctx->context_key, sizeof(ctx->context_key), NULL, 0u) !=
        HV_DRBG_OK)
        return -4;

    ctx->context_counter = 1ULL;
    ctx->reset_count = 1u;
    ctx->initialized = true;
    return 0;
}

int hv_win_tpm_cold_reboot(hv_win_tpm_ctx_t *ctx, const uint8_t *machine_ikm,
                           size_t machine_ikm_len, const hv_drbg_entropy_ops_t *entropy_ops)
{
    if (!ctx)
        return -1;
    hv_win_build_profile_t prof = ctx->build_profile;
    return hv_win_tpm_init(ctx, prof, machine_ikm, machine_ikm_len, entropy_ops);
}

void hv_win_tpm_wipe(hv_win_tpm_ctx_t *ctx)
{
    if (!ctx)
        return;
    hv_drbg_uninstantiate(&ctx->drbg);
    hv_crypto_memzero(ctx, sizeof(*ctx));
}

/* ============================================================================
 * TPM 2.0 Command Dispatcher (BitLocker + Windows Hello Full Suite)
 * ============================================================================ */

static const uint32_t g_supported_commands[] = {
    TPM_CC_EVICT_CONTROL,     TPM_CC_CREATE_PRIMARY,   TPM_CC_SELF_TEST,
    TPM_CC_STARTUP,           TPM_CC_SHUTDOWN,         TPM_CC_OBJECT_CHANGE_AUTH,
    TPM_CC_POLICY_SECRET,     TPM_CC_CREATE,           TPM_CC_ECDH_ZGEN,
    TPM_CC_LOAD,              TPM_CC_QUOTE,            TPM_CC_SIGN,
    TPM_CC_UNSEAL,            TPM_CC_CONTEXT_LOAD,     TPM_CC_CONTEXT_SAVE,
    TPM_CC_FLUSH_CONTEXT,     TPM_CC_POLICY_AUTH_VALUE, TPM_CC_POLICY_OR,
    TPM_CC_READ_PUBLIC,       TPM_CC_START_AUTH_SESSION, TPM_CC_GET_CAPABILITY,
    TPM_CC_GET_RANDOM,        TPM_CC_PCR_READ,         TPM_CC_POLICY_PCR,
    TPM_CC_POLICY_RESTART,    TPM_CC_PCR_EXTEND,       TPM_CC_POLICY_GET_DIGEST
};

/* ContextSave/ContextLoad fixed serialized payload sizes */
#define TPM_CTX_KIND_OBJECT  1u
#define TPM_CTX_KIND_SESSION 2u
#define TPM_CTX_BLOB_OVERHEAD (12u + 16u + 4u) /* nonce + tag + kind */

uint32_t hv_win_tpm_execute_cmd(hv_win_tpm_ctx_t *ctx, const uint8_t *cmd, size_t cmd_len,
                                uint8_t *rsp, size_t rsp_cap, size_t *out_rsp_len)
{
    if (!ctx || !ctx->initialized || !cmd || !rsp || rsp_cap < 10u)
        return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);

    if (cmd_len < 10u)
        return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);

    uint16_t tag = rd_be16(cmd + 0u);
    uint32_t decl_size = rd_be32(cmd + 2u);
    uint32_t cc = rd_be32(cmd + 6u);

    if (tag != TPM_ST_NO_SESSIONS && tag != TPM_ST_SESSIONS)
        return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_TAG);
    if (decl_size < 10u || decl_size > cmd_len)
        return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);

    bool has_sess = (tag == TPM_ST_SESSIONS);
    size_t len = (size_t)decl_size;
    size_t pos = 10u;

    if (!ctx->started && cc != TPM_CC_STARTUP)
        return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_INITIALIZE);

    uint8_t pbuf[HV_WIN_TPM_DATA_BUF_SIZE];
    tpm_writer_t pw;
    tw_init(&pw, pbuf, sizeof(pbuf));

    switch (cc) {
    case TPM_CC_STARTUP: {
        if (has_sess || pos + 2u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint16_t su = rd_be16(cmd + pos);
        if (su != TPM_SU_CLEAR && su != TPM_SU_STATE)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);
        if (su == TPM_SU_CLEAR || !ctx->state_saved) {
            tpm_memset(ctx->pcrs, 0u, sizeof(ctx->pcrs));
            ctx->pcr_update_counter = 0u;
            ctx->reset_count++;
        } else {
            ctx->restart_count++;
        }
        ctx->started = true;
        ctx->state_saved = false;
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, NULL, 0u, NULL, 0u);
    }

    case TPM_CC_SHUTDOWN: {
        if (has_sess || pos + 2u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint16_t su = rd_be16(cmd + pos);
        if (su != TPM_SU_CLEAR && su != TPM_SU_STATE)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);
        ctx->state_saved = (su == TPM_SU_STATE);
        ctx->started = false;
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, NULL, 0u, NULL, 0u);
    }

    case TPM_CC_SELF_TEST: {
        if (has_sess || pos + 1u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        if (hv_drbg_selftest() != HV_DRBG_OK)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, NULL, 0u, NULL, 0u);
    }

    case TPM_CC_GET_RANDOM: {
        if (has_sess || pos + 2u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint16_t req = rd_be16(cmd + pos);
        if (req > HV_WIN_TPM_MAX_RANDOM)
            req = HV_WIN_TPM_MAX_RANDOM;
        uint8_t rnd[HV_WIN_TPM_MAX_RANDOM];
        if (req > 0u && hv_drbg_generate(&ctx->drbg, rnd, req, NULL, 0u) != HV_DRBG_OK)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
        tw_tpm2b(&pw, rnd, req);
        hv_crypto_memzero(rnd, sizeof(rnd));
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, pbuf, pw.pos, NULL,
                                   0u);
    }

    case TPM_CC_GET_CAPABILITY: {
        if (has_sess || pos + 12u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t cap = rd_be32(cmd + pos);
        uint32_t prop = rd_be32(cmd + pos + 4u);
        uint32_t prop_cnt = rd_be32(cmd + pos + 8u);
        tw_u8(&pw, 0u); /* moreData = NO */
        tw_be32(&pw, cap);
        if (cap == TPM_CAP_COMMANDS) {
            size_t total = sizeof(g_supported_commands) / sizeof(g_supported_commands[0]);
            uint32_t matched = 0u;
            for (size_t i = 0; i < total && matched < prop_cnt; i++) {
                if (g_supported_commands[i] >= prop)
                    matched++;
            }
            tw_be32(&pw, matched);
            uint32_t emitted = 0u;
            for (size_t i = 0; i < total && emitted < matched; i++) {
                if (g_supported_commands[i] >= prop) {
                    tw_be32(&pw, g_supported_commands[i]);
                    emitted++;
                }
            }
        } else if (cap == TPM_CAP_PCRS) {
            tw_be32(&pw, 1u);
            tw_be16(&pw, TPM_ALG_SHA256);
            tw_u8(&pw, 3u);
            tw_u8(&pw, 0xFFu);
            tw_u8(&pw, 0xFFu);
            tw_u8(&pw, 0xFFu);
        } else if (cap == TPM_CAP_HANDLES) {
            uint32_t matched = 0u;
            uint32_t out_handles[16];
            if ((prop & TPM_HT_MASK) == TPM_HT_PERSISTENT) {
                for (unsigned int i = 0; i < HV_WIN_TPM_MAX_PERSISTENT && matched < prop_cnt; i++) {
                    if (ctx->persistent[i].in_use && ctx->persistent[i].handle >= prop)
                        out_handles[matched++] = ctx->persistent[i].handle;
                }
            } else if ((prop & TPM_HT_MASK) == TPM_HT_TRANSIENT) {
                for (unsigned int i = 0; i < HV_WIN_TPM_MAX_TRANSIENT && matched < prop_cnt; i++) {
                    if (ctx->transient[i].in_use && ctx->transient[i].handle >= prop)
                        out_handles[matched++] = ctx->transient[i].handle;
                }
            }
            tw_be32(&pw, matched);
            for (uint32_t i = 0; i < matched; i++)
                tw_be32(&pw, out_handles[i]);
        } else {
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);
        }
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, pbuf, pw.pos, NULL,
                                   0u);
    }

    case TPM_CC_PCR_READ: {
        if (has_sess)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_TAG);
        uint8_t dummy_dig[32];
        uint32_t mask = 0u;
        const uint8_t *raw_sel = NULL;
        size_t raw_sel_len = 0u;
        if (!tpm_parse_and_hash_pcrs(ctx, cmd, len, &pos, dummy_dig, &mask, &raw_sel,
                                     &raw_sel_len) ||
            pos != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        tw_be32(&pw, ctx->pcr_update_counter);
        tw_bytes(&pw, raw_sel, raw_sel_len);
        uint32_t n = 0u;
        for (unsigned int i = 0; i < HV_WIN_TPM_PCR_COUNT; i++) {
            if ((mask & (1u << i)) != 0u)
                n++;
        }
        tw_be32(&pw, n);
        for (unsigned int i = 0; i < HV_WIN_TPM_PCR_COUNT; i++) {
            if ((mask & (1u << i)) != 0u)
                tw_tpm2b(&pw, ctx->pcrs[i], 32u);
        }
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, pbuf, pw.pos, NULL,
                                   0u);
    }

    case TPM_CC_PCR_EXTEND: {
        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t pcr_idx = rd_be32(cmd + pos);
        pos += 4u;
        if (pcr_idx >= HV_WIN_TPM_PCR_COUNT)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint32_t dcnt = rd_be32(cmd + pos);
        pos += 4u;
        for (uint32_t i = 0; i < dcnt; i++) {
            if (pos + 2u > len)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
            uint16_t alg = rd_be16(cmd + pos);
            pos += 2u;
            size_t dlen = (alg == TPM_ALG_SHA256) ? 32u : ((alg == TPM_ALG_SHA1) ? 20u : 0u);
            if (dlen == 0u || pos + dlen > len)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);
            if (alg == TPM_ALG_SHA256) {
                uint8_t cat[64];
                tpm_memcpy(cat, ctx->pcrs[pcr_idx], 32u);
                tpm_memcpy(cat + 32u, cmd + pos, 32u);
                hv_sha256(cat, sizeof(cat), ctx->pcrs[pcr_idx]);
                ctx->pcr_update_counter++;
            }
            pos += dlen;
        }
        if (pos != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, NULL, 0u, NULL,
                                   auth.attrs);
    }

    case TPM_CC_START_AUTH_SESSION: {
        if (has_sess || pos + 8u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        /* tpmKey (4), bind (4) */
        pos += 8u;
        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t nc_len = rd_be16(cmd + pos);
        pos += 2u;
        if (nc_len < 16u || nc_len > 64u || pos + nc_len + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *nonce_caller = cmd + pos;
        pos += nc_len;
        uint16_t salt_len = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + salt_len + 1u + 2u + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        pos += salt_len;
        uint8_t sess_type = cmd[pos++];
        if (sess_type != TPM_SE_HMAC && sess_type != TPM_SE_POLICY && sess_type != TPM_SE_TRIAL)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);
        uint16_t sym_alg = rd_be16(cmd + pos);
        pos += 2u;
        if (sym_alg != TPM_ALG_NULL) {
            if (pos + 4u > len)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
            pos += 4u;
        }
        if (pos + 2u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t auth_hash = rd_be16(cmd + pos);
        if (auth_hash != TPM_ALG_SHA256)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SCHEME);

        hv_tpm_session_t *sess = tpm_alloc_session(ctx, sess_type);
        if (!sess)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SESSION_MEMORY);
        sess->auth_hash = auth_hash;
        if (hv_drbg_generate(&ctx->drbg, sess->nonce_tpm, 32u, nonce_caller, nc_len) != HV_DRBG_OK) {
            hv_crypto_memzero(sess, sizeof(*sess));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
        }
        sess->nonce_tpm_len = 32u;
        tpm_session_reset_policy(sess);

        tw_tpm2b(&pw, sess->nonce_tpm, sess->nonce_tpm_len);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, sess->handle, true, pbuf,
                                   pw.pos, NULL, 0u);
    }

    case TPM_CC_POLICY_PCR: {
        if (has_sess || pos + 6u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t sh = rd_be32(cmd + pos);
        pos += 4u;
        hv_tpm_session_t *sess = tpm_find_session(ctx, sh);
        if (!sess || (sess->session_type != TPM_SE_POLICY && sess->session_type != TPM_SE_TRIAL))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);

        uint16_t in_dig_len = rd_be16(cmd + pos);
        pos += 2u;
        if ((in_dig_len != 0u && in_dig_len != 32u) || pos + in_dig_len > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *in_dig = cmd + pos;
        pos += in_dig_len;

        uint8_t live_pcr_dig[32];
        const uint8_t *raw_sel = NULL;
        size_t raw_sel_len = 0u;
        if (!tpm_parse_and_hash_pcrs(ctx, cmd, len, &pos, live_pcr_dig, NULL, &raw_sel,
                                     &raw_sel_len) ||
            pos != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        /* Real policy session with explicit expected pcrDigest MUST verify live PCRs immediately */
        if (sess->session_type == TPM_SE_POLICY && in_dig_len == 32u) {
            if (!hv_crypto_ct_eq(in_dig, live_pcr_dig, 32u))
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);
        }

        const uint8_t *used_dig = (in_dig_len == 32u) ? in_dig : live_pcr_dig;

        /* policyDigest = SHA256(policyDigest || BE32(TPM_CC_POLICY_PCR) || pcrs || used_dig) */
        hv_sha256_ctx_t sctx;
        uint8_t cc_be[4];
        wr_be32(cc_be, TPM_CC_POLICY_PCR);
        hv_sha256_init(&sctx);
        hv_sha256_update(&sctx, sess->policy_digest, 32u);
        hv_sha256_update(&sctx, cc_be, 4u);
        hv_sha256_update(&sctx, raw_sel, raw_sel_len);
        hv_sha256_update(&sctx, used_dig, 32u);
        hv_sha256_final(&sctx, sess->policy_digest);

        if (sess->session_type == TPM_SE_POLICY) {
            sess->pcr_bound = true;
            sess->pcr_update_counter = ctx->pcr_update_counter;
        }
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, NULL, 0u, NULL, 0u);
    }

    case TPM_CC_POLICY_AUTH_VALUE: {
        if (has_sess || pos + 4u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t sh = rd_be32(cmd + pos);
        hv_tpm_session_t *sess = tpm_find_session(ctx, sh);
        if (!sess || (sess->session_type != TPM_SE_POLICY && sess->session_type != TPM_SE_TRIAL))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);

        hv_sha256_ctx_t sctx;
        uint8_t cc_be[4];
        wr_be32(cc_be, TPM_CC_POLICY_AUTH_VALUE);
        hv_sha256_init(&sctx);
        hv_sha256_update(&sctx, sess->policy_digest, 32u);
        hv_sha256_update(&sctx, cc_be, 4u);
        hv_sha256_final(&sctx, sess->policy_digest);
        sess->is_auth_value_needed = true;
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, NULL, 0u, NULL, 0u);
    }

    case TPM_CC_POLICY_OR: {
        if (has_sess || pos + 8u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t sh = rd_be32(cmd + pos);
        pos += 4u;
        hv_tpm_session_t *sess = tpm_find_session(ctx, sh);
        if (!sess || (sess->session_type != TPM_SE_POLICY && sess->session_type != TPM_SE_TRIAL))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);

        uint32_t count = rd_be32(cmd + pos);
        pos += 4u;
        if (count < 2u || count > 8u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);

        bool matched = false;
        hv_sha256_ctx_t sctx;
        uint8_t zeros32[32];
        uint8_t cc_be[4];
        tpm_memset(zeros32, 0u, sizeof(zeros32));
        wr_be32(cc_be, TPM_CC_POLICY_OR);
        hv_sha256_init(&sctx);
        hv_sha256_update(&sctx, zeros32, 32u);
        hv_sha256_update(&sctx, cc_be, 4u);

        for (uint32_t i = 0; i < count; i++) {
            if (pos + 2u > len)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
            uint16_t dlen = rd_be16(cmd + pos);
            pos += 2u;
            if (dlen != 32u || pos + 32u > len)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
            if (hv_crypto_ct_eq(sess->policy_digest, cmd + pos, 32u))
                matched = true;
            hv_sha256_update(&sctx, cmd + pos, 32u);
            pos += 32u;
        }
        if (pos != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        if (sess->session_type == TPM_SE_POLICY && !matched)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);

        hv_sha256_final(&sctx, sess->policy_digest);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, NULL, 0u, NULL, 0u);
    }

    case TPM_CC_POLICY_SECRET: {
        if (pos + 8u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t handles[2];
        handles[0] = rd_be32(cmd + pos); /* authHandle */
        handles[1] = rd_be32(cmd + pos + 4u); /* policySession */
        pos += 8u;

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;

        hv_tpm_session_t *psess = tpm_find_session(ctx, handles[1]);
        if (!psess ||
            (psess->session_type != TPM_SE_POLICY && psess->session_type != TPM_SE_TRIAL))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);

        /* Parse nonceTPM, cpHashA, policyRef, expiration */
        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t nt_len = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + nt_len + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        pos += nt_len;

        uint16_t cp_len = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + cp_len + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        pos += cp_len;

        uint16_t pref_len = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + pref_len + 4u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *pref = cmd + pos;

        /* Verify authHandle authorization (for non-trial sessions) */
        if (psess->session_type == TPM_SE_POLICY) {
            uint8_t cp_hash[32];
            tpm_compute_cphash(ctx, cc, handles, 2u, params_start, params_len, cp_hash);
            hv_tpm_object_t *aobj = tpm_find_object(ctx, handles[0]);
            uint32_t rc;
            if (aobj)
                rc = tpm_verify_object_auth(ctx, aobj, &auth, cp_hash, NULL);
            else
                rc = tpm_verify_hierarchy_auth(ctx, handles[0], &auth, cp_hash);
            if (rc != TPM_RC_SUCCESS)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, rc);
        }

        uint8_t auth_name[34];
        uint16_t auth_name_len = 0u;
        tpm_get_handle_name(ctx, handles[0], auth_name, &auth_name_len);

        /* TPM 2.0 Part 3 Sec 23.22:
         * tmp = SHA256(policyDigest || BE32(TPM_CC_POLICY_SECRET) || authObjectName)
         * policyDigest = SHA256(tmp || policyRef)
         */
        uint8_t tmp[32];
        uint8_t cc_be[4];
        wr_be32(cc_be, TPM_CC_POLICY_SECRET);
        hv_sha256_ctx_t sctx;
        hv_sha256_init(&sctx);
        hv_sha256_update(&sctx, psess->policy_digest, 32u);
        hv_sha256_update(&sctx, cc_be, 4u);
        hv_sha256_update(&sctx, auth_name, auth_name_len);
        hv_sha256_final(&sctx, tmp);

        hv_sha256_init(&sctx);
        hv_sha256_update(&sctx, tmp, 32u);
        if (pref_len > 0u)
            hv_sha256_update(&sctx, pref, pref_len);
        hv_sha256_final(&sctx, psess->policy_digest);

        /* Response: TPM2B_TIMEOUT(0) + TPMT_TK_AUTH(tag, hierarchy, digest=0) */
        tw_be16(&pw, 0u);
        tw_be16(&pw, TPM_ST_AUTH_SECRET);
        tw_be32(&pw, TPM_RH_NULL);
        tw_be16(&pw, 0u);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, pbuf, pw.pos,
                                   NULL, auth.attrs);
    }

    case TPM_CC_POLICY_RESTART: {
        if (has_sess || pos + 4u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t sh = rd_be32(cmd + pos);
        hv_tpm_session_t *sess = tpm_find_session(ctx, sh);
        if (!sess || (sess->session_type != TPM_SE_POLICY && sess->session_type != TPM_SE_TRIAL))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
        tpm_session_reset_policy(sess);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, NULL, 0u, NULL, 0u);
    }

    case TPM_CC_POLICY_GET_DIGEST: {
        if (has_sess || pos + 4u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t sh = rd_be32(cmd + pos);
        hv_tpm_session_t *sess = tpm_find_session(ctx, sh);
        if (!sess)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
        tw_tpm2b(&pw, sess->policy_digest, 32u);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, pbuf, pw.pos, NULL,
                                   0u);
    }

    case TPM_CC_CREATE_PRIMARY: {
        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t primary_handle = rd_be32(cmd + pos);
        pos += 4u;

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;

        const uint8_t *hseed = tpm_hierarchy_seed(ctx, primary_handle);
        uint8_t null_seed[32];
        if (!hseed) {
            if (primary_handle != TPM_RH_NULL)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HIERARCHY);
            if (hv_drbg_generate(&ctx->drbg, null_seed, 32u, NULL, 0u) != HV_DRBG_OK)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
            hseed = null_seed;
        }

        uint8_t cp_hash[32];
        tpm_compute_cphash(ctx, cc, &primary_handle, 1u, params_start, params_len, cp_hash);
        uint32_t auth_rc = tpm_verify_hierarchy_auth(ctx, primary_handle, &auth, cp_hash);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        /* inSensitive: TPM2B_SENSITIVE_CREATE (size + userAuth + data) */
        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t sens_sz = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + sens_sz > len || sens_sz < 4u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        size_t sp = pos;
        uint16_t uauth_len = rd_be16(cmd + sp);
        sp += 2u;
        if (uauth_len > HV_WIN_TPM_MAX_AUTH_LEN || sp + uauth_len + 2u > pos + sens_sz)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *uauth = cmd + sp;
        pos += sens_sz;

        /* inPublic: TPM2B_PUBLIC */
        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t pub_sz = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + pub_sz > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *in_pub = cmd + pos;
        pos += pub_sz;

        hv_tpm_object_t *obj = tpm_alloc_transient(ctx);
        if (!obj)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_OBJECT_MEMORY);
        obj->hierarchy = primary_handle;

        if (!tpm_parse_public_area(in_pub, pub_sz, obj, false) || obj->type != TPM_ALG_ECC) {
            hv_crypto_memzero(obj, sizeof(*obj));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_TYPE);
        }

        obj->auth_value_len = uauth_len;
        if (uauth_len > 0u)
            tpm_memcpy(obj->auth_value, uauth, uauth_len);

        /* Deterministically derive primary P-256 key & storage seedValue from hierarchy seed + template */
        uint8_t tmpl_hash[32];
        hv_sha256(in_pub, pub_sz, tmpl_hash);
        static const uint8_t lbl_key[] = "TPM2-PRIMARY-ECC-P256";
        static const uint8_t lbl_seed[] = "TPM2-PRIMARY-SEEDVALUE";
        tpm_derive_p256_scalar_from_seed(hseed, lbl_key, sizeof(lbl_key) - 1u, tmpl_hash, 32u,
                                         obj->ecc_priv);
        if (!hv_p256_scalarmult_base(obj->ecc_priv, obj->ecc_pub_x, obj->ecc_pub_y)) {
            hv_crypto_memzero(obj, sizeof(*obj));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
        }
        (void)hv_hkdf_sha256(lbl_seed, sizeof(lbl_seed) - 1u, hseed, 32u, tmpl_hash, 32u,
                             obj->seed_value, 32u);
        hv_crypto_memzero(null_seed, sizeof(null_seed));

        if (!tpm_rebuild_public_with_unique(in_pub, pub_sz, obj, NULL)) {
            hv_crypto_memzero(obj, sizeof(*obj));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
        }

        uint8_t creation_hash[32];
        hv_sha256(obj->public_area, obj->public_len, creation_hash);

        /* Response params: outPublic, creationData(0), creationHash, creationTicket, name */
        tw_tpm2b(&pw, obj->public_area, obj->public_len);
        tw_be16(&pw, 0u); /* creationData */
        tw_tpm2b(&pw, creation_hash, 32u);
        tw_be16(&pw, TPM_ST_CREATION);
        tw_be32(&pw, primary_handle);
        tw_be16(&pw, 0u); /* ticket digest */
        tw_tpm2b(&pw, obj->name, obj->name_len);

        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, obj->handle, true, pbuf,
                                   pw.pos, NULL, auth.attrs);
    }

    case TPM_CC_CREATE: {
        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t parent_handle = rd_be32(cmd + pos);
        pos += 4u;

        hv_tpm_object_t *parent = tpm_find_object(ctx, parent_handle);
        if (!parent || (parent->attributes & TPMA_OBJECT_RESTRICTED) == 0u ||
            (parent->attributes & TPMA_OBJECT_DECRYPT) == 0u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_TYPE);

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;

        uint8_t cp_hash[32];
        hv_tpm_session_t *used_sess = NULL;
        tpm_compute_cphash(ctx, cc, &parent_handle, 1u, params_start, params_len, cp_hash);
        uint32_t auth_rc = tpm_verify_object_auth(ctx, parent, &auth, cp_hash, &used_sess);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        /* inSensitive: TPM2B_SENSITIVE_CREATE */
        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t sens_sz = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + sens_sz > len || sens_sz < 4u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        size_t sp = pos;
        uint16_t uauth_len = rd_be16(cmd + sp);
        sp += 2u;
        if (uauth_len > HV_WIN_TPM_MAX_AUTH_LEN || sp + uauth_len + 2u > pos + sens_sz)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *uauth = cmd + sp;
        sp += uauth_len;
        uint16_t sdata_len = rd_be16(cmd + sp);
        sp += 2u;
        if (sdata_len > HV_WIN_TPM_MAX_SEALED_LEN || sp + sdata_len > pos + sens_sz)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *sdata = cmd + sp;
        pos += sens_sz;

        /* inPublic: TPM2B_PUBLIC */
        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t pub_sz = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + pub_sz > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *in_pub = cmd + pos;

        hv_tpm_object_t child;
        tpm_memset(&child, 0u, sizeof(child));
        child.hierarchy = parent->hierarchy;
        if (!tpm_parse_public_area(in_pub, pub_sz, &child, false))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_TYPE);

        child.auth_value_len = uauth_len;
        if (uauth_len > 0u)
            tpm_memcpy(child.auth_value, uauth, uauth_len);

        if (hv_drbg_generate(&ctx->drbg, child.seed_value, 32u, NULL, 0u) != HV_DRBG_OK)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);

        uint8_t unique_dig[32];
        tpm_memset(unique_dig, 0u, sizeof(unique_dig));

        if (child.type == TPM_ALG_ECC) {
            if (!tpm_generate_p256_keypair(&ctx->drbg, child.ecc_priv, child.ecc_pub_x,
                                           child.ecc_pub_y)) {
                hv_crypto_memzero(&child, sizeof(child));
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
            }
        } else if (child.type == TPM_ALG_KEYEDHASH) {
            if (sdata_len == 0u)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
            child.sealed_len = sdata_len;
            tpm_memcpy(child.sealed_data, sdata, sdata_len);
            /* unique = SHA256(seedValue || sealed_data) per TPM 2.0 Part 1 */
            hv_sha256_ctx_t uctx;
            hv_sha256_init(&uctx);
            hv_sha256_update(&uctx, child.seed_value, 32u);
            hv_sha256_update(&uctx, child.sealed_data, child.sealed_len);
            hv_sha256_final(&uctx, unique_dig);
        }

        if (!tpm_rebuild_public_with_unique(in_pub, pub_sz, &child, unique_dig)) {
            hv_crypto_memzero(&child, sizeof(child));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
        }

        uint8_t wrapped[TPM_WRAPPED_TOT_LEN];
        if (!tpm_wrap_object_private(ctx, parent, &child, wrapped)) {
            hv_crypto_memzero(&child, sizeof(child));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
        }

        uint8_t creation_hash[32];
        hv_sha256(child.public_area, child.public_len, creation_hash);

        tw_tpm2b(&pw, wrapped, (uint16_t)sizeof(wrapped));
        tw_tpm2b(&pw, child.public_area, child.public_len);
        tw_be16(&pw, 0u); /* creationData */
        tw_tpm2b(&pw, creation_hash, 32u);
        tw_be16(&pw, TPM_ST_CREATION);
        tw_be32(&pw, parent->hierarchy);
        tw_be16(&pw, 0u);

        hv_crypto_memzero(&child, sizeof(child));
        hv_crypto_memzero(wrapped, sizeof(wrapped));
        tpm_finalize_used_session(ctx, used_sess, auth.attrs);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, pbuf, pw.pos,
                                   used_sess, auth.attrs);
    }

    case TPM_CC_LOAD: {
        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t parent_handle = rd_be32(cmd + pos);
        pos += 4u;
        hv_tpm_object_t *parent = tpm_find_object(ctx, parent_handle);
        if (!parent || (parent->attributes & TPMA_OBJECT_RESTRICTED) == 0u ||
            (parent->attributes & TPMA_OBJECT_DECRYPT) == 0u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_TYPE);

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;

        uint8_t cp_hash[32];
        hv_tpm_session_t *used_sess = NULL;
        tpm_compute_cphash(ctx, cc, &parent_handle, 1u, params_start, params_len, cp_hash);
        uint32_t auth_rc = tpm_verify_object_auth(ctx, parent, &auth, cp_hash, &used_sess);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t priv_sz = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + priv_sz + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *in_priv = cmd + pos;
        pos += priv_sz;
        uint16_t pub_sz = rd_be16(cmd + pos);
        pos += 2u;
        if (pos + pub_sz != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *in_pub = cmd + pos;

        hv_tpm_object_t *obj = tpm_alloc_transient(ctx);
        if (!obj)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_OBJECT_MEMORY);
        obj->hierarchy = parent->hierarchy;

        if (!tpm_parse_public_area(in_pub, pub_sz, obj, true)) {
            hv_crypto_memzero(obj, sizeof(*obj));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_VALUE);
        }
        if (!tpm_unwrap_object_private(parent, obj, in_priv, priv_sz)) {
            hv_crypto_memzero(obj, sizeof(*obj));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_INTEGRITY);
        }

        tw_tpm2b(&pw, obj->name, obj->name_len);
        tpm_finalize_used_session(ctx, used_sess, auth.attrs);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, obj->handle, true, pbuf,
                                   pw.pos, used_sess, auth.attrs);
    }

    case TPM_CC_UNSEAL: {
        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t item_handle = rd_be32(cmd + pos);
        pos += 4u;
        hv_tpm_object_t *item = tpm_find_object(ctx, item_handle);
        if (!item)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
        if (item->type != TPM_ALG_KEYEDHASH ||
            (item->attributes & (TPMA_OBJECT_SIGN_ENCRYPT | TPMA_OBJECT_DECRYPT)) != 0u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_TYPE);

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        if (pos != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        uint8_t cp_hash[32];
        hv_tpm_session_t *used_sess = NULL;
        tpm_compute_cphash(ctx, cc, &item_handle, 1u, NULL, 0u, cp_hash);
        uint32_t auth_rc = tpm_verify_object_auth(ctx, item, &auth, cp_hash, &used_sess);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        tw_tpm2b(&pw, item->sealed_data, item->sealed_len);
        tpm_finalize_used_session(ctx, used_sess, auth.attrs);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, pbuf, pw.pos,
                                   used_sess, auth.attrs);
    }

    case TPM_CC_SIGN: {
        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t key_handle = rd_be32(cmd + pos);
        pos += 4u;
        hv_tpm_object_t *key = tpm_find_object(ctx, key_handle);
        if (!key)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
        if (key->type != TPM_ALG_ECC || (key->attributes & TPMA_OBJECT_SIGN_ENCRYPT) == 0u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_KEY);

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;

        uint8_t cp_hash[32];
        hv_tpm_session_t *used_sess = NULL;
        tpm_compute_cphash(ctx, cc, &key_handle, 1u, params_start, params_len, cp_hash);
        uint32_t auth_rc = tpm_verify_object_auth(ctx, key, &auth, cp_hash, &used_sess);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t dig_len = rd_be16(cmd + pos);
        pos += 2u;
        if (dig_len != 32u || pos + 32u + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *digest = cmd + pos;
        pos += 32u;

        uint16_t sig_alg = rd_be16(cmd + pos);
        pos += 2u;
        if (sig_alg == TPM_ALG_ECDSA) {
            if (pos + 2u > len || rd_be16(cmd + pos) != TPM_ALG_SHA256)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SCHEME);
            pos += 2u;
        } else if (sig_alg != TPM_ALG_NULL) {
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SCHEME);
        }

        uint8_t sig_r[32], sig_s[32];
        if (!hv_p256_ecdsa_sign(&ctx->drbg, key->ecc_priv, digest, sig_r, sig_s))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);

        /* TPMT_SIGNATURE: sigAlg(ECDSA) + hashAlg(SHA256) + r + s */
        tw_be16(&pw, TPM_ALG_ECDSA);
        tw_be16(&pw, TPM_ALG_SHA256);
        tw_tpm2b(&pw, sig_r, 32u);
        tw_tpm2b(&pw, sig_s, 32u);

        tpm_finalize_used_session(ctx, used_sess, auth.attrs);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, pbuf, pw.pos,
                                   used_sess, auth.attrs);
    }

    case TPM_CC_QUOTE: {
        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t sign_handle = rd_be32(cmd + pos);
        pos += 4u;
        hv_tpm_object_t *key = tpm_find_object(ctx, sign_handle);
        if (!key)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
        if (key->type != TPM_ALG_ECC || (key->attributes & TPMA_OBJECT_SIGN_ENCRYPT) == 0u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_KEY);

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;

        uint8_t cp_hash[32];
        hv_tpm_session_t *used_sess = NULL;
        tpm_compute_cphash(ctx, cc, &sign_handle, 1u, params_start, params_len, cp_hash);
        uint32_t auth_rc = tpm_verify_object_auth(ctx, key, &auth, cp_hash, &used_sess);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        /* qualifyingData (TPM2B_DATA) */
        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t qd_len = rd_be16(cmd + pos);
        pos += 2u;
        if (qd_len > 64u || pos + qd_len + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        const uint8_t *qd = cmd + pos;
        pos += qd_len;

        /* inScheme */
        uint16_t sig_alg = rd_be16(cmd + pos);
        pos += 2u;
        if (sig_alg == TPM_ALG_ECDSA) {
            if (pos + 2u > len || rd_be16(cmd + pos) != TPM_ALG_SHA256)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SCHEME);
            pos += 2u;
        } else if (sig_alg != TPM_ALG_NULL) {
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SCHEME);
        }

        /* PCRselect */
        uint8_t pcr_digest[32];
        const uint8_t *raw_sel = NULL;
        size_t raw_sel_len = 0u;
        if (!tpm_parse_and_hash_pcrs(ctx, cmd, len, &pos, pcr_digest, NULL, &raw_sel,
                                     &raw_sel_len) ||
            pos != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        /* Build canonical TPMS_ATTEST (TPM 2.0 Part 2 Sec 10.12.8) */
        uint8_t attest[256];
        tpm_writer_t aw;
        tw_init(&aw, attest, sizeof(attest));
        tw_be32(&aw, TPM_GENERATED_VALUE);
        tw_be16(&aw, TPM_ST_ATTEST_QUOTE);
        tw_tpm2b(&aw, key->name, key->name_len);
        tw_tpm2b(&aw, qd, qd_len);
        /* TPMS_CLOCK_INFO */
        tw_be64(&aw, ctx->clock_ms);
        tw_be32(&aw, ctx->reset_count);
        tw_be32(&aw, ctx->restart_count);
        tw_u8(&aw, 1u); /* safe = YES */
        /* firmwareVersion */
        tw_be64(&aw, 0x0002000C00000001ULL); /* AsiWin Wave 12 v2.12.1 */
        /* TPMS_QUOTE_INFO: pcrSelect + pcrDigest */
        tw_bytes(&aw, raw_sel, raw_sel_len);
        tw_tpm2b(&aw, pcr_digest, 32u);
        if (aw.overflow)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);

        uint8_t attest_digest[32];
        hv_sha256(attest, aw.pos, attest_digest);

        uint8_t sig_r[32], sig_s[32];
        if (!hv_p256_ecdsa_sign(&ctx->drbg, key->ecc_priv, attest_digest, sig_r, sig_s))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);

        /* Response: TPM2B_ATTEST quoted + TPMT_SIGNATURE signature */
        tw_tpm2b(&pw, attest, (uint16_t)aw.pos);
        tw_be16(&pw, TPM_ALG_ECDSA);
        tw_be16(&pw, TPM_ALG_SHA256);
        tw_tpm2b(&pw, sig_r, 32u);
        tw_tpm2b(&pw, sig_s, 32u);

        tpm_finalize_used_session(ctx, used_sess, auth.attrs);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, pbuf, pw.pos,
                                   used_sess, auth.attrs);
    }

    case TPM_CC_ECDH_ZGEN: {
        if (pos + 4u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t key_handle = rd_be32(cmd + pos);
        pos += 4u;
        hv_tpm_object_t *key = tpm_find_object(ctx, key_handle);
        if (!key)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
        if (key->type != TPM_ALG_ECC || (key->attributes & TPMA_OBJECT_DECRYPT) == 0u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_KEY);

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;

        uint8_t cp_hash[32];
        hv_tpm_session_t *used_sess = NULL;
        tpm_compute_cphash(ctx, cc, &key_handle, 1u, params_start, params_len, cp_hash);
        uint32_t auth_rc = tpm_verify_object_auth(ctx, key, &auth, cp_hash, &used_sess);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        /* TPM2B_ECC_POINT: u16 ptSize + TPM2B(x) + TPM2B(y) */
        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t pt_sz = rd_be16(cmd + pos);
        pos += 2u;
        if (pt_sz != 68u || pos + pt_sz != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t xlen = rd_be16(cmd + pos);
        uint16_t ylen = rd_be16(cmd + pos + 34u);
        if (xlen != 32u || ylen != 32u)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_ECC_POINT);

        const uint8_t *qx = cmd + pos + 2u;
        const uint8_t *qy = cmd + pos + 36u;
        uint8_t zx[32], zy[32];
        if (!hv_p256_scalarmult(key->ecc_priv, qx, qy, zx, zy))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_ECC_POINT);

        /* TPM2B_ECC_POINT outPoint */
        tw_be16(&pw, 68u);
        tw_tpm2b(&pw, zx, 32u);
        tw_tpm2b(&pw, zy, 32u);
        hv_crypto_memzero(zx, sizeof(zx));
        hv_crypto_memzero(zy, sizeof(zy));

        tpm_finalize_used_session(ctx, used_sess, auth.attrs);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, pbuf, pw.pos,
                                   used_sess, auth.attrs);
    }

    case TPM_CC_OBJECT_CHANGE_AUTH: {
        if (pos + 8u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t handles[2];
        handles[0] = rd_be32(cmd + pos);      /* objectHandle */
        handles[1] = rd_be32(cmd + pos + 4u); /* parentHandle */
        pos += 8u;

        hv_tpm_object_t *obj = tpm_find_object(ctx, handles[0]);
        hv_tpm_object_t *parent = tpm_find_object(ctx, handles[1]);
        if (!obj || !parent)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;

        uint8_t cp_hash[32];
        hv_tpm_session_t *used_sess = NULL;
        tpm_compute_cphash(ctx, cc, handles, 2u, params_start, params_len, cp_hash);
        uint32_t auth_rc = tpm_verify_object_auth(ctx, obj, &auth, cp_hash, &used_sess);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        if (pos + 2u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint16_t new_len = rd_be16(cmd + pos);
        pos += 2u;
        if (new_len > HV_WIN_TPM_MAX_AUTH_LEN || pos + new_len != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        hv_tpm_object_t copy = *obj;
        tpm_memset(copy.auth_value, 0u, sizeof(copy.auth_value));
        copy.auth_value_len = new_len;
        if (new_len > 0u)
            tpm_memcpy(copy.auth_value, cmd + pos, new_len);

        uint8_t wrapped[TPM_WRAPPED_TOT_LEN];
        if (!tpm_wrap_object_private(ctx, parent, &copy, wrapped)) {
            hv_crypto_memzero(&copy, sizeof(copy));
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);
        }
        hv_crypto_memzero(&copy, sizeof(copy));

        tw_tpm2b(&pw, wrapped, (uint16_t)sizeof(wrapped));
        hv_crypto_memzero(wrapped, sizeof(wrapped));
        tpm_finalize_used_session(ctx, used_sess, auth.attrs);
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, pbuf, pw.pos,
                                   used_sess, auth.attrs);
    }

    case TPM_CC_CONTEXT_SAVE: {
        if (has_sess || pos + 4u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t sh = rd_be32(cmd + pos);
        hv_tpm_object_t *obj =
            ((sh & TPM_HT_MASK) == TPM_HT_TRANSIENT) ? tpm_find_object(ctx, sh) : NULL;
        hv_tpm_session_t *sess = (!obj) ? tpm_find_session(ctx, sh) : NULL;
        if (!obj && !sess)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);

        uint64_t seq = ctx->context_counter++;
        uint32_t saved_handle = obj ? TPM_HT_TRANSIENT : sh;
        uint32_t hierarchy = obj ? obj->hierarchy : TPM_RH_NULL;

        uint8_t aad[16];
        wr_be64(aad, seq);
        wr_be32(aad + 8u, saved_handle);
        wr_be32(aad + 12u, hierarchy);

        uint8_t nonce[12];
        if (hv_drbg_generate(&ctx->drbg, nonce, 12u, aad, sizeof(aad)) != HV_DRBG_OK)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_FAILURE);

        uint8_t blob[TPM_CTX_BLOB_OVERHEAD + sizeof(hv_tpm_object_t)];
        size_t pt_len = obj ? sizeof(hv_tpm_object_t) : sizeof(hv_tpm_session_t);
        const uint8_t *pt_ptr = obj ? (const uint8_t *)obj : (const uint8_t *)sess;
        uint32_t kind = obj ? TPM_CTX_KIND_OBJECT : TPM_CTX_KIND_SESSION;

        tpm_memcpy(blob, nonce, 12u);
        wr_be32(blob + 28u, kind);
        /* AAD includes seq || savedHandle || hierarchy || kind */
        uint8_t full_aad[20];
        tpm_memcpy(full_aad, aad, 16u);
        wr_be32(full_aad + 16u, kind);
        hv_chacha20_poly1305_encrypt(ctx->context_key, nonce, full_aad, sizeof(full_aad), pt_ptr,
                                     pt_len, blob + TPM_CTX_BLOB_OVERHEAD, blob + 12u);

        /* TPMS_CONTEXT: sequence(8) + savedHandle(4) + hierarchy(4) + TPM2B_CONTEXT_DATA */
        tw_be64(&pw, seq);
        tw_be32(&pw, saved_handle);
        tw_be32(&pw, hierarchy);
        tw_tpm2b(&pw, blob, (uint16_t)(TPM_CTX_BLOB_OVERHEAD + pt_len));
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, pbuf, pw.pos, NULL,
                                   0u);
    }

    case TPM_CC_CONTEXT_LOAD: {
        if (has_sess || pos + 18u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint64_t seq = rd_be64(cmd + pos);
        uint32_t saved_handle = rd_be32(cmd + pos + 8u);
        uint32_t hierarchy = rd_be32(cmd + pos + 12u);
        uint16_t blen = rd_be16(cmd + pos + 16u);
        pos += 18u;
        if (blen < TPM_CTX_BLOB_OVERHEAD || pos + blen != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *blob = cmd + pos;
        uint32_t kind = rd_be32(blob + 28u);
        size_t ct_len = (size_t)blen - TPM_CTX_BLOB_OVERHEAD;

        uint8_t full_aad[20];
        wr_be64(full_aad, seq);
        wr_be32(full_aad + 8u, saved_handle);
        wr_be32(full_aad + 12u, hierarchy);
        wr_be32(full_aad + 16u, kind);

        if (kind == TPM_CTX_KIND_OBJECT && ct_len == sizeof(hv_tpm_object_t)) {
            hv_tpm_object_t tmp;
            if (!hv_chacha20_poly1305_decrypt(ctx->context_key, blob, full_aad, sizeof(full_aad),
                                              blob + TPM_CTX_BLOB_OVERHEAD, ct_len, blob + 12u,
                                              (uint8_t *)&tmp)) {
                hv_crypto_memzero(&tmp, sizeof(tmp));
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_INTEGRITY);
            }
            hv_tpm_object_t *slot = tpm_alloc_transient(ctx);
            if (!slot) {
                hv_crypto_memzero(&tmp, sizeof(tmp));
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_OBJECT_MEMORY);
            }
            uint32_t new_h = slot->handle;
            *slot = tmp;
            slot->in_use = true;
            slot->handle = new_h;
            hv_crypto_memzero(&tmp, sizeof(tmp));
            return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, new_h, true, NULL, 0u,
                                       NULL, 0u);
        } else if (kind == TPM_CTX_KIND_SESSION && ct_len == sizeof(hv_tpm_session_t)) {
            hv_tpm_session_t tmp;
            if (!hv_chacha20_poly1305_decrypt(ctx->context_key, blob, full_aad, sizeof(full_aad),
                                              blob + TPM_CTX_BLOB_OVERHEAD, ct_len, blob + 12u,
                                              (uint8_t *)&tmp)) {
                hv_crypto_memzero(&tmp, sizeof(tmp));
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_INTEGRITY);
            }
            /* Restore into existing matching handle or allocate new slot */
            hv_tpm_session_t *slot = tpm_find_session(ctx, saved_handle);
            if (!slot)
                slot = tpm_alloc_session(ctx, tmp.session_type);
            if (!slot) {
                hv_crypto_memzero(&tmp, sizeof(tmp));
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SESSION_MEMORY);
            }
            uint32_t h = slot->handle;
            *slot = tmp;
            slot->in_use = true;
            slot->handle = h;
            hv_crypto_memzero(&tmp, sizeof(tmp));
            return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, h, true, NULL, 0u, NULL,
                                       0u);
        }
        return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_INTEGRITY);
    }

    case TPM_CC_EVICT_CONTROL: {
        if (pos + 8u > len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t handles[2];
        handles[0] = rd_be32(cmd + pos);      /* auth (TPM_RH_OWNER / PLATFORM) */
        handles[1] = rd_be32(cmd + pos + 4u); /* objectHandle */
        pos += 8u;

        tpm_auth_cmd_t auth;
        tpm_memset(&auth, 0u, sizeof(auth));
        if (has_sess && !tpm_parse_auth_area(cmd, len, &pos, &auth))
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);

        const uint8_t *params_start = cmd + pos;
        size_t params_len = len - pos;
        if (pos + 4u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_SIZE);
        uint32_t persistent_handle = rd_be32(cmd + pos);
        if ((persistent_handle & TPM_HT_MASK) != TPM_HT_PERSISTENT)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);

        uint8_t cp_hash[32];
        tpm_compute_cphash(ctx, cc, handles, 2u, params_start, params_len, cp_hash);
        uint32_t auth_rc = tpm_verify_hierarchy_auth(ctx, handles[0], &auth, cp_hash);
        if (auth_rc != TPM_RC_SUCCESS)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, auth_rc);

        if ((handles[1] & TPM_HT_MASK) == TPM_HT_PERSISTENT) {
            /* Evict persistent handle */
            hv_tpm_object_t *pobj = tpm_find_object(ctx, handles[1]);
            if (!pobj)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
            hv_crypto_memzero(pobj, sizeof(*pobj));
            return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, NULL, 0u,
                                       NULL, auth.attrs);
        }

        /* Make transient object persistent */
        hv_tpm_object_t *tobj = tpm_find_object(ctx, handles[1]);
        if (!tobj)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
        if (tpm_find_object(ctx, persistent_handle) != NULL)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_NV_DEFINED);

        hv_tpm_object_t *dst = NULL;
        for (unsigned int i = 0; i < HV_WIN_TPM_MAX_PERSISTENT; i++) {
            if (!ctx->persistent[i].in_use) {
                dst = &ctx->persistent[i];
                break;
            }
        }
        if (!dst)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_OBJECT_MEMORY);

        *dst = *tobj;
        dst->in_use = true;
        dst->handle = persistent_handle;
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, has_sess, 0u, false, NULL, 0u, NULL,
                                   auth.attrs);
    }

    case TPM_CC_READ_PUBLIC: {
        if (has_sess || pos + 4u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t h = rd_be32(cmd + pos);
        hv_tpm_object_t *obj = tpm_find_object(ctx, h);
        if (!obj)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
        tw_tpm2b(&pw, obj->public_area, obj->public_len);
        tw_tpm2b(&pw, obj->name, obj->name_len);
        tw_tpm2b(&pw, obj->name, obj->name_len); /* qualifiedName */
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, pbuf, pw.pos, NULL,
                                   0u);
    }

    case TPM_CC_FLUSH_CONTEXT: {
        if (has_sess || pos + 4u != len)
            return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_SIZE);
        uint32_t h = rd_be32(cmd + pos);
        if ((h & TPM_HT_MASK) == TPM_HT_TRANSIENT) {
            hv_tpm_object_t *obj = tpm_find_object(ctx, h);
            if (!obj)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
            hv_crypto_memzero(obj, sizeof(*obj));
        } else {
            hv_tpm_session_t *sess = tpm_find_session(ctx, h);
            if (!sess)
                return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_HANDLE);
            hv_crypto_memzero(sess, sizeof(*sess));
        }
        return tpm_finish_response(rsp, rsp_cap, out_rsp_len, false, 0u, false, NULL, 0u, NULL, 0u);
    }

    default:
        return tpm_write_error(rsp, rsp_cap, out_rsp_len, TPM_RC_COMMAND_CODE);
    }
}

/* ============================================================================
 * CRB MMIO Interface (HV_WIN_TPM_CRB_BASE = 0x0F4000000, size 0x5000)
 * ============================================================================ */

bool hv_win_tpm_mmio_access(hv_win_tpm_ctx_t *ctx, uint64_t addr, uint64_t *val, bool is_write,
                            unsigned int size_shift)
{
    if (!ctx || !val || size_shift > 3u)
        return false;
    if (addr < HV_WIN_TPM_CRB_BASE || addr >= HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_CRB_SIZE)
        return false;

    uint64_t rel = addr - HV_WIN_TPM_CRB_BASE;
    unsigned int loc = (unsigned int)(rel >> 12);
    uint32_t reg = (uint32_t)(rel & 0xFFFu);
    size_t width = (size_t)1u << size_shift;
    if (loc >= 5u || reg + width > HV_WIN_TPM_LOCALITY_SIZE)
        return false;

    /* Data Buffer [+0x80 .. +0xFFF] */
    if (reg >= HV_WIN_TPM_DATA_BUF_OFF) {
        size_t off = (size_t)(reg - HV_WIN_TPM_DATA_BUF_OFF);
        if (off + width > HV_WIN_TPM_DATA_BUF_SIZE)
            return false;
        if (is_write) {
            for (size_t i = 0; i < width; i++)
                ctx->data_buf[off + i] = (uint8_t)((*val >> (i * 8u)) & 0xFFu);
        } else {
            uint64_t v = 0u;
            for (size_t i = 0; i < width; i++)
                v |= ((uint64_t)ctx->data_buf[off + i]) << (i * 8u);
            *val = v;
        }
        return true;
    }

    if (is_write) {
        uint32_t w32 = (uint32_t)(*val);
        switch (reg) {
        case TPM_CRB_REG_LOC_CTRL:
            if (w32 & TPM_LOC_CTRL_REQUEST_ACCESS) {
                if (ctx->active_locality < 0 || ctx->active_locality == (int)loc) {
                    ctx->active_locality = (int)loc;
                    ctx->loc_sts[loc] = TPM_LOC_STS_GRANTED;
                }
            } else if (w32 & TPM_LOC_CTRL_RELINQUISH) {
                if (ctx->active_locality == (int)loc) {
                    ctx->active_locality = -1;
                    ctx->loc_sts[loc] = 0u;
                }
            } else if (w32 & TPM_LOC_CTRL_SEIZE) {
                if (ctx->active_locality >= 0 && ctx->active_locality < (int)loc) {
                    ctx->loc_sts[ctx->active_locality] = TPM_LOC_STS_BEEN_SEIZED;
                    ctx->active_locality = (int)loc;
                    ctx->loc_sts[loc] = TPM_LOC_STS_GRANTED;
                }
            }
            return true;
        case TPM_CRB_REG_CTRL_REQ:
            if (w32 & TPM_CRB_REQ_GO_IDLE)
                ctx->ctrl_sts |= TPM_CRB_STS_IDLE;
            if (w32 & TPM_CRB_REQ_CMD_READY)
                ctx->ctrl_sts &= ~TPM_CRB_STS_IDLE;
            return true;
        case TPM_CRB_REG_CTRL_START:
            if (w32 & TPM_CRB_START_START) {
                uint8_t rsp[HV_WIN_TPM_DATA_BUF_SIZE];
                size_t rsp_len = 0u;
                (void)hv_win_tpm_execute_cmd(ctx, ctx->data_buf, HV_WIN_TPM_DATA_BUF_SIZE, rsp,
                                             sizeof(rsp), &rsp_len);
                if (rsp_len > 0u && rsp_len <= HV_WIN_TPM_DATA_BUF_SIZE)
                    tpm_memcpy(ctx->data_buf, rsp, rsp_len);
                ctx->ctrl_start = 0u;
            }
            return true;
        case TPM_CRB_REG_CTRL_CMD_SIZE:
            ctx->cmd_size = w32;
            return true;
        case TPM_CRB_REG_CTRL_RSP_SIZE:
            ctx->rsp_size = w32;
            return true;
        default:
            return true;
        }
    }

    switch (reg) {
    case TPM_CRB_REG_LOC_STATE: {
        uint32_t v = TPM_LOC_STATE_REG_VALID | TPM_LOC_STATE_ESTABLISHED;
        if (ctx->active_locality >= 0) {
            v |= TPM_LOC_STATE_ASSIGNED | (((uint32_t)ctx->active_locality & 7u) << 2);
        }
        *val = v;
        return true;
    }
    case TPM_CRB_REG_LOC_STS:
        *val = ctx->loc_sts[loc];
        return true;
    case TPM_CRB_REG_INTF_ID:
        /* CRB interface type=1, version=1, 64-bit addressing */
        *val = 0x00000111u;
        return true;
    case TPM_CRB_REG_CTRL_STS:
        *val = ctx->ctrl_sts;
        return true;
    case TPM_CRB_REG_CTRL_START:
        *val = ctx->ctrl_start;
        return true;
    case TPM_CRB_REG_CTRL_CMD_SIZE:
        *val = ctx->cmd_size;
        return true;
    case TPM_CRB_REG_CTRL_CMD_LADDR:
        *val = (uint32_t)(HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF);
        return true;
    case TPM_CRB_REG_CTRL_CMD_HADDR:
        *val = (uint32_t)((HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF) >> 32);
        return true;
    case TPM_CRB_REG_CTRL_RSP_SIZE:
        *val = ctx->rsp_size;
        return true;
    case TPM_CRB_REG_CTRL_RSP_ADDR:
        *val = HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF;
        return true;
    default:
        *val = 0u;
        return true;
    }
}

/* ============================================================================
 * ATPM v2 AEAD Persistence Serialization (ChaCha20-Poly1305 + Monotonic Epoch)
 *
 * Wire format (little-endian):
 *   Header (64 bytes):
 *     [0x00..0x03] magic = "ATPM" (0x4D505441)
 *     [0x04..0x07] version = 2
 *     [0x08..0x0B] header_size = 64
 *     [0x0C..0x0F] payload_len (bytes of ciphertext following header)
 *     [0x10..0x17] epoch (strictly monotonic anti-rollback counter)
 *     [0x18..0x23] nonce[12] (ChaCha20-Poly1305 96-bit nonce)
 *     [0x24..0x27] flags (bit 0 = AEAD_CHACHA20_POLY1305)
 *     [0x28..0x2F] reserved (0)
 *     [0x30..0x3F] tag[16] (Poly1305 authentication tag; AAD = header[0x00..0x2F])
 *   Ciphertext ([0x40 .. 0x40 + payload_len)):
 *     seed_fingerprint[32] | reset_count(4) | restart_count(4) | da_failed(4) |
 *     persistent_count(4) | clock_ms(8) | owner_auth_len(2) | endorse_auth_len(2) |
 *     lockout_auth_len(2) | rsv(2) | owner_auth[64] | endorse_auth[64] | lockout_auth[64] |
 *     persistent_records[persistent_count]
 * ============================================================================ */

#define ATPM_V2_AAD_LEN       48u
#define ATPM_V2_BASE_PT_LEN   (32u + 4u + 4u + 4u + 4u + 8u + 8u + 3u * HV_WIN_TPM_MAX_AUTH_LEN)
#define ATPM_V2_OBJ_REC_LEN   (4u + 4u + 2u + 2u + 4u + 2u + HV_WIN_TPM_MAX_PUBLIC_LEN + \
                               2u + 34u + 2u + 32u + 2u + HV_WIN_TPM_MAX_AUTH_LEN + \
                               32u + 32u + 32u + 32u + 2u + HV_WIN_TPM_MAX_SEALED_LEN)

int hv_win_tpm_vault_save(hv_win_tpm_ctx_t *ctx, uint8_t *out_buf, size_t out_cap,
                          size_t *out_len)
{
    if (!ctx || !ctx->initialized || !out_buf || !out_len)
        return -1;

    uint32_t pcount = 0u;
    for (unsigned int i = 0; i < HV_WIN_TPM_MAX_PERSISTENT; i++) {
        if (ctx->persistent[i].in_use)
            pcount++;
    }

    size_t pt_len = ATPM_V2_BASE_PT_LEN + (size_t)pcount * ATPM_V2_OBJ_REC_LEN;
    size_t tot_len = HV_WIN_TPM_VAULT_HDR_SIZE + pt_len;
    if (tot_len > out_cap || tot_len > HV_WIN_TPM_VAULT_MAX_SIZE)
        return -2;

    uint8_t pt[HV_WIN_TPM_VAULT_MAX_SIZE];
    tpm_memset(pt, 0u, pt_len);

    size_t p = 0u;
    tpm_memcpy(pt + p, ctx->seed_fingerprint, 32u);
    p += 32u;
    wr_le32(pt + p, ctx->reset_count);
    p += 4u;
    wr_le32(pt + p, ctx->restart_count);
    p += 4u;
    wr_le32(pt + p, ctx->da_failed_tries);
    p += 4u;
    wr_le32(pt + p, pcount);
    p += 4u;
    wr_le64(pt + p, ctx->clock_ms);
    p += 8u;
    wr_le16(pt + p, ctx->owner_auth_len);
    p += 2u;
    wr_le16(pt + p, ctx->endorse_auth_len);
    p += 2u;
    wr_le16(pt + p, ctx->lockout_auth_len);
    p += 2u;
    wr_le16(pt + p, 0u);
    p += 2u;
    tpm_memcpy(pt + p, ctx->owner_auth, HV_WIN_TPM_MAX_AUTH_LEN);
    p += HV_WIN_TPM_MAX_AUTH_LEN;
    tpm_memcpy(pt + p, ctx->endorse_auth, HV_WIN_TPM_MAX_AUTH_LEN);
    p += HV_WIN_TPM_MAX_AUTH_LEN;
    tpm_memcpy(pt + p, ctx->lockout_auth, HV_WIN_TPM_MAX_AUTH_LEN);
    p += HV_WIN_TPM_MAX_AUTH_LEN;

    for (unsigned int i = 0; i < HV_WIN_TPM_MAX_PERSISTENT; i++) {
        if (!ctx->persistent[i].in_use)
            continue;
        const hv_tpm_object_t *o = &ctx->persistent[i];
        wr_le32(pt + p, o->handle);
        p += 4u;
        wr_le32(pt + p, o->hierarchy);
        p += 4u;
        wr_le16(pt + p, o->type);
        p += 2u;
        wr_le16(pt + p, o->name_alg);
        p += 2u;
        wr_le32(pt + p, o->attributes);
        p += 4u;
        wr_le16(pt + p, o->public_len);
        p += 2u;
        tpm_memcpy(pt + p, o->public_area, HV_WIN_TPM_MAX_PUBLIC_LEN);
        p += HV_WIN_TPM_MAX_PUBLIC_LEN;
        wr_le16(pt + p, o->name_len);
        p += 2u;
        tpm_memcpy(pt + p, o->name, 34u);
        p += 34u;
        wr_le16(pt + p, o->auth_policy_len);
        p += 2u;
        tpm_memcpy(pt + p, o->auth_policy, 32u);
        p += 32u;
        wr_le16(pt + p, o->auth_value_len);
        p += 2u;
        tpm_memcpy(pt + p, o->auth_value, HV_WIN_TPM_MAX_AUTH_LEN);
        p += HV_WIN_TPM_MAX_AUTH_LEN;
        tpm_memcpy(pt + p, o->seed_value, 32u);
        p += 32u;
        tpm_memcpy(pt + p, o->ecc_priv, 32u);
        p += 32u;
        tpm_memcpy(pt + p, o->ecc_pub_x, 32u);
        p += 32u;
        tpm_memcpy(pt + p, o->ecc_pub_y, 32u);
        p += 32u;
        wr_le16(pt + p, o->sealed_len);
        p += 2u;
        tpm_memcpy(pt + p, o->sealed_data, HV_WIN_TPM_MAX_SEALED_LEN);
        p += HV_WIN_TPM_MAX_SEALED_LEN;
    }

    ctx->vault_epoch++;

    uint8_t nonce[12];
    uint8_t epoch_le[8];
    wr_le64(epoch_le, ctx->vault_epoch);
    if (hv_drbg_generate(&ctx->drbg, nonce, sizeof(nonce), epoch_le, sizeof(epoch_le)) !=
        HV_DRBG_OK) {
        hv_crypto_memzero(pt, pt_len);
        return -3;
    }

    tpm_memset(out_buf, 0u, HV_WIN_TPM_VAULT_HDR_SIZE);
    wr_le32(out_buf + 0x00u, HV_WIN_TPM_VAULT_MAGIC);
    wr_le32(out_buf + 0x04u, HV_WIN_TPM_VAULT_VERSION);
    wr_le32(out_buf + 0x08u, HV_WIN_TPM_VAULT_HDR_SIZE);
    wr_le32(out_buf + 0x0Cu, (uint32_t)pt_len);
    wr_le64(out_buf + 0x10u, ctx->vault_epoch);
    tpm_memcpy(out_buf + 0x18u, nonce, 12u);
    wr_le32(out_buf + 0x24u, 1u); /* AEAD_CHACHA20_POLY1305 */
    wr_le64(out_buf + 0x28u, 0ULL);

    hv_chacha20_poly1305_encrypt(ctx->vault_aead_key, nonce, out_buf, ATPM_V2_AAD_LEN, pt, pt_len,
                                 out_buf + HV_WIN_TPM_VAULT_HDR_SIZE, out_buf + 0x30u);

    hv_crypto_memzero(pt, pt_len);
    *out_len = tot_len;
    return 0;
}

int hv_win_tpm_vault_load(hv_win_tpm_ctx_t *ctx, const uint8_t *blob, size_t blob_len,
                          uint64_t min_epoch)
{
    if (!ctx || !ctx->initialized || !blob || blob_len < HV_WIN_TPM_VAULT_HDR_SIZE ||
        blob_len > HV_WIN_TPM_VAULT_MAX_SIZE)
        return -1;

    uint32_t magic = rd_le32(blob + 0x00u);
    uint32_t ver = rd_le32(blob + 0x04u);
    uint32_t hdr_sz = rd_le32(blob + 0x08u);
    uint32_t pt_len = rd_le32(blob + 0x0Cu);
    uint64_t epoch = rd_le64(blob + 0x10u);
    const uint8_t *nonce = blob + 0x18u;
    uint32_t flags = rd_le32(blob + 0x24u);
    uint64_t reserved = rd_le64(blob + 0x28u);
    const uint8_t *tag = blob + 0x30u;

    if (magic != HV_WIN_TPM_VAULT_MAGIC || ver != HV_WIN_TPM_VAULT_VERSION ||
        hdr_sz != HV_WIN_TPM_VAULT_HDR_SIZE || flags != 1u || reserved != 0ULL)
        return -2;
    if ((size_t)pt_len < ATPM_V2_BASE_PT_LEN ||
        HV_WIN_TPM_VAULT_HDR_SIZE + (size_t)pt_len != blob_len)
        return -3;
    if (epoch < min_epoch)
        return -4; /* Anti-rollback rejection */

    uint8_t pt[HV_WIN_TPM_VAULT_MAX_SIZE];
    if (!hv_chacha20_poly1305_decrypt(ctx->vault_aead_key, nonce, blob, ATPM_V2_AAD_LEN,
                                      blob + HV_WIN_TPM_VAULT_HDR_SIZE, pt_len, tag, pt)) {
        hv_crypto_memzero(pt, pt_len);
        return -5; /* AEAD tag / tamper / wrong-machine-key failure */
    }

    /* Verify hardware seed fingerprint binding */
    if (!hv_crypto_ct_eq(pt, ctx->seed_fingerprint, 32u)) {
        hv_crypto_memzero(pt, pt_len);
        return -6;
    }

    size_t p = 32u;
    uint32_t reset_cnt = rd_le32(pt + p);
    p += 4u;
    uint32_t restart_cnt = rd_le32(pt + p);
    p += 4u;
    uint32_t da_tries = rd_le32(pt + p);
    p += 4u;
    uint32_t pcount = rd_le32(pt + p);
    p += 4u;
    uint64_t clock_ms = rd_le64(pt + p);
    p += 8u;
    uint16_t oa_len = rd_le16(pt + p);
    p += 2u;
    uint16_t ea_len = rd_le16(pt + p);
    p += 2u;
    uint16_t la_len = rd_le16(pt + p);
    p += 2u;
    p += 2u;

    if (pcount > HV_WIN_TPM_MAX_PERSISTENT || oa_len > HV_WIN_TPM_MAX_AUTH_LEN ||
        ea_len > HV_WIN_TPM_MAX_AUTH_LEN || la_len > HV_WIN_TPM_MAX_AUTH_LEN ||
        ATPM_V2_BASE_PT_LEN + (size_t)pcount * ATPM_V2_OBJ_REC_LEN != (size_t)pt_len) {
        hv_crypto_memzero(pt, pt_len);
        return -7;
    }

    /* Stage persistent objects before committing to live context (all-or-nothing) */
    hv_tpm_object_t staged[HV_WIN_TPM_MAX_PERSISTENT];
    tpm_memset(staged, 0u, sizeof(staged));

    size_t oa_off = p;
    p += HV_WIN_TPM_MAX_AUTH_LEN;
    size_t ea_off = p;
    p += HV_WIN_TPM_MAX_AUTH_LEN;
    size_t la_off = p;
    p += HV_WIN_TPM_MAX_AUTH_LEN;

    for (uint32_t i = 0; i < pcount; i++) {
        hv_tpm_object_t *o = &staged[i];
        o->in_use = true;
        o->handle = rd_le32(pt + p);
        p += 4u;
        o->hierarchy = rd_le32(pt + p);
        p += 4u;
        o->type = rd_le16(pt + p);
        p += 2u;
        o->name_alg = rd_le16(pt + p);
        p += 2u;
        o->attributes = rd_le32(pt + p);
        p += 4u;
        o->public_len = rd_le16(pt + p);
        p += 2u;
        tpm_memcpy(o->public_area, pt + p, HV_WIN_TPM_MAX_PUBLIC_LEN);
        p += HV_WIN_TPM_MAX_PUBLIC_LEN;
        o->name_len = rd_le16(pt + p);
        p += 2u;
        tpm_memcpy(o->name, pt + p, 34u);
        p += 34u;
        o->auth_policy_len = rd_le16(pt + p);
        p += 2u;
        tpm_memcpy(o->auth_policy, pt + p, 32u);
        p += 32u;
        o->auth_value_len = rd_le16(pt + p);
        p += 2u;
        tpm_memcpy(o->auth_value, pt + p, HV_WIN_TPM_MAX_AUTH_LEN);
        p += HV_WIN_TPM_MAX_AUTH_LEN;
        tpm_memcpy(o->seed_value, pt + p, 32u);
        p += 32u;
        tpm_memcpy(o->ecc_priv, pt + p, 32u);
        p += 32u;
        tpm_memcpy(o->ecc_pub_x, pt + p, 32u);
        p += 32u;
        tpm_memcpy(o->ecc_pub_y, pt + p, 32u);
        p += 32u;
        o->sealed_len = rd_le16(pt + p);
        p += 2u;
        tpm_memcpy(o->sealed_data, pt + p, HV_WIN_TPM_MAX_SEALED_LEN);
        p += HV_WIN_TPM_MAX_SEALED_LEN;

        if ((o->handle & TPM_HT_MASK) != TPM_HT_PERSISTENT ||
            o->public_len > HV_WIN_TPM_MAX_PUBLIC_LEN || o->name_len > 34u ||
            o->auth_policy_len > 32u || o->auth_value_len > HV_WIN_TPM_MAX_AUTH_LEN ||
            o->sealed_len > HV_WIN_TPM_MAX_SEALED_LEN) {
            hv_crypto_memzero(staged, sizeof(staged));
            hv_crypto_memzero(pt, pt_len);
            return -8;
        }
    }

    /* Commit restored persistent state */
    ctx->vault_epoch = epoch;
    ctx->reset_count = reset_cnt;
    ctx->restart_count = restart_cnt;
    ctx->da_failed_tries = da_tries;
    ctx->clock_ms = clock_ms;
    ctx->owner_auth_len = oa_len;
    ctx->endorse_auth_len = ea_len;
    ctx->lockout_auth_len = la_len;
    tpm_memcpy(ctx->owner_auth, pt + oa_off, HV_WIN_TPM_MAX_AUTH_LEN);
    tpm_memcpy(ctx->endorse_auth, pt + ea_off, HV_WIN_TPM_MAX_AUTH_LEN);
    tpm_memcpy(ctx->lockout_auth, pt + la_off, HV_WIN_TPM_MAX_AUTH_LEN);
    tpm_memcpy(ctx->persistent, staged, sizeof(staged));

    hv_crypto_memzero(staged, sizeof(staged));
    hv_crypto_memzero(pt, pt_len);
    return 0;
}

/* ============================================================================
 * HVC 0xC6000038 Lockdown Handler (BETA/PROD Hard-Denies EXPORT/IMPORT)
 * ============================================================================ */

int64_t hv_win_tpm_hvc_nv(hv_win_tpm_ctx_t *ctx, uint64_t op, uint8_t *guest_buf, size_t guest_len,
                          uint64_t *out_x1)
{
    if (out_x1)
        *out_x1 = 0ULL;
    if (!ctx || !ctx->initialized)
        return HV_WIN_TPM_HVC_ERR_INVAL;

    if (op == HV_WIN_TPM_NV_OP_QUERY) {
        uint64_t caps = HV_WIN_TPM_CAP_VAULT_AEAD;
        if (ctx->build_profile != HV_WIN_BUILD_DEV)
            caps |= HV_WIN_TPM_CAP_LEGACY_NV_LOCKED;
        if (out_x1)
            *out_x1 = caps;
        return HV_WIN_TPM_HVC_OK;
    }

    if (op == HV_WIN_TPM_NV_OP_EXPORT || op == HV_WIN_TPM_NV_OP_IMPORT) {
        /* Hard security invariant: NEVER allow guest HVC 0xC6000038 NV export/import in BETA/PROD! */
        if (ctx->build_profile != HV_WIN_BUILD_DEV)
            return HV_WIN_TPM_HVC_ERR_DENIED;

        if (!guest_buf || guest_len == 0u)
            return HV_WIN_TPM_HVC_ERR_INVAL;

        if (op == HV_WIN_TPM_NV_OP_EXPORT) {
            size_t written = 0u;
            int rc = hv_win_tpm_vault_save(ctx, guest_buf, guest_len, &written);
            if (rc != 0)
                return (rc == -2) ? HV_WIN_TPM_HVC_ERR_NOSPC : HV_WIN_TPM_HVC_ERR_IO;
            if (out_x1)
                *out_x1 = (uint64_t)written;
            return HV_WIN_TPM_HVC_OK;
        } else {
            int rc = hv_win_tpm_vault_load(ctx, guest_buf, guest_len, ctx->vault_epoch);
            return (rc == 0) ? HV_WIN_TPM_HVC_OK : HV_WIN_TPM_HVC_ERR_IO;
        }
    }

    return HV_WIN_TPM_HVC_ERR_INVAL;
}
