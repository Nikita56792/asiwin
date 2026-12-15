/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_nvram_auth.c — Wave 12 Phase 2 EL2 Authenticated UEFI NVRAM Store
 * (HVC 0xC6000040) with 512 KiB EL2-private backing store, 64 KiB single-var
 * support (Microsoft dbx), strict EndOfDxe lockdown, UEFI 2.10 TimeStamp /
 * MonotonicCount / PubKeyIndex preservation, and streaming ChaCha20-Poly1305
 * AEAD sealing for ASIWIN_EL2_VAULT.
 *
 * Completely self-contained freestanding C11: zero heap, zero floating-point,
 * zero libc dependencies, tiny EL2 stack footprint (< 2 KiB).
 */

#include "hv_win_nvram_auth.h"

/* ============================================================================
 * Freestanding Memory & Endianness Primitives
 * ============================================================================ */

static void nv_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

static void nv_memmove_down(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

static void nv_memset(void *dst, uint8_t v, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++)
        d[i] = v;
}

static void nv_memzero(void *ptr, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    if (!p)
        return;
    for (size_t i = 0; i < n; i++)
        p[i] = 0u;
}

static bool nv_ct_eq(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0u;
    for (size_t i = 0; i < n; i++)
        diff |= (uint8_t)(pa[i] ^ pb[i]);
    return diff == 0u;
}

static inline uint32_t nv_rotr32(uint32_t x, unsigned int n)
{
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t nv_rotl32(uint32_t x, unsigned int n)
{
    return (x << n) | (x >> (32u - n));
}

static inline uint16_t nv_rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t nv_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t nv_rd_le64(const uint8_t *p)
{
    return (uint64_t)nv_rd_le32(p) | ((uint64_t)nv_rd_le32(p + 4) << 32);
}

static inline void nv_wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void nv_wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void nv_wr_le64(uint8_t *p, uint64_t v)
{
    nv_wr_le32(p, (uint32_t)v);
    nv_wr_le32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t nv_rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void nv_wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline void nv_wr_be64(uint8_t *p, uint64_t v)
{
    nv_wr_be32(p, (uint32_t)(v >> 32));
    nv_wr_be32(p + 4, (uint32_t)v);
}

/* ============================================================================
 * Self-Contained SHA-256, HMAC-SHA256, HKDF-SHA256 & Streaming ChaCha20-Poly1305
 * ============================================================================ */

static const uint32_t g_nv_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u
};

typedef struct {
    uint32_t st[8];
    uint64_t bits;
    uint8_t buf[64];
    size_t len;
} nv_sha256_t;

static void nv_sha256_block(uint32_t st[8], const uint8_t b[64])
{
    uint32_t w[64];
    for (unsigned int i = 0; i < 16u; i++)
        w[i] = nv_rd_be32(b + i * 4u);
    for (unsigned int i = 16u; i < 64u; i++) {
        uint32_t s0 = nv_rotr32(w[i - 15u], 7u) ^ nv_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = nv_rotr32(w[i - 2u], 17u) ^ nv_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = st[0], b0 = st[1], c = st[2], d = st[3];
    uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (unsigned int i = 0; i < 64u; i++) {
        uint32_t S1 = nv_rotr32(e, 6u) ^ nv_rotr32(e, 11u) ^ nv_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + g_nv_sha256_k[i] + w[i];
        uint32_t S0 = nv_rotr32(a, 2u) ^ nv_rotr32(a, 13u) ^ nv_rotr32(a, 22u);
        uint32_t maj = (a & b0) ^ (a & c) ^ (b0 & c);
        uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b0;
        b0 = a;
        a = t1 + t2;
    }
    st[0] += a;
    st[1] += b0;
    st[2] += c;
    st[3] += d;
    st[4] += e;
    st[5] += f;
    st[6] += g;
    st[7] += h;
    nv_memzero(w, sizeof(w));
}

static void nv_sha256_init(nv_sha256_t *c)
{
    c->st[0] = 0x6a09e667u;
    c->st[1] = 0xbb67ae85u;
    c->st[2] = 0x3c6ef372u;
    c->st[3] = 0xa54ff53au;
    c->st[4] = 0x510e527fu;
    c->st[5] = 0x9b05688cu;
    c->st[6] = 0x1f83d9abu;
    c->st[7] = 0x5be0cd19u;
    c->bits = 0ULL;
    c->len = 0u;
}

static void nv_sha256_update(nv_sha256_t *c, const uint8_t *data, size_t n)
{
    if (!data || n == 0u)
        return;
    c->bits += (uint64_t)n * 8ULL;
    if (c->len > 0u) {
        size_t need = 64u - c->len;
        if (n < need) {
            nv_memcpy(c->buf + c->len, data, n);
            c->len += n;
            return;
        }
        nv_memcpy(c->buf + c->len, data, need);
        nv_sha256_block(c->st, c->buf);
        data += need;
        n -= need;
        c->len = 0u;
    }
    while (n >= 64u) {
        nv_sha256_block(c->st, data);
        data += 64u;
        n -= 64u;
    }
    if (n > 0u) {
        nv_memcpy(c->buf, data, n);
        c->len = n;
    }
}

static void nv_sha256_final(nv_sha256_t *c, uint8_t out[32])
{
    c->buf[c->len++] = 0x80u;
    if (c->len > 56u) {
        nv_memset(c->buf + c->len, 0u, 64u - c->len);
        nv_sha256_block(c->st, c->buf);
        c->len = 0u;
    }
    nv_memset(c->buf + c->len, 0u, 56u - c->len);
    nv_wr_be64(c->buf + 56u, c->bits);
    nv_sha256_block(c->st, c->buf);
    for (unsigned int i = 0; i < 8u; i++)
        nv_wr_be32(out + i * 4u, c->st[i]);
    nv_memzero(c, sizeof(*c));
}

static void nv_sha256(const uint8_t *d, size_t n, uint8_t out[32])
{
    nv_sha256_t c;
    nv_sha256_init(&c);
    nv_sha256_update(&c, d, n);
    nv_sha256_final(&c, out);
}

static void nv_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *msg, size_t msg_len,
                           uint8_t out[32])
{
    uint8_t kb[64], ipad[64], opad[64], inner[32];
    nv_memset(kb, 0u, sizeof(kb));
    if (key_len > 64u)
        nv_sha256(key, key_len, kb);
    else if (key && key_len > 0u)
        nv_memcpy(kb, key, key_len);
    for (unsigned int i = 0; i < 64u; i++) {
        ipad[i] = (uint8_t)(kb[i] ^ 0x36u);
        opad[i] = (uint8_t)(kb[i] ^ 0x5cu);
    }
    nv_sha256_t c;
    nv_sha256_init(&c);
    nv_sha256_update(&c, ipad, 64u);
    nv_sha256_update(&c, msg, msg_len);
    nv_sha256_final(&c, inner);

    nv_sha256_init(&c);
    nv_sha256_update(&c, opad, 64u);
    nv_sha256_update(&c, inner, 32u);
    nv_sha256_final(&c, out);

    nv_memzero(kb, sizeof(kb));
    nv_memzero(ipad, sizeof(ipad));
    nv_memzero(opad, sizeof(opad));
    nv_memzero(inner, sizeof(inner));
}

static void nv_hkdf_expand_32(const uint8_t prk[32], const uint8_t *info, size_t info_len,
                              uint8_t out[32])
{
    uint8_t buf[96];
    size_t take = (info_len > 95u) ? 95u : info_len;
    if (info && take > 0u)
        nv_memcpy(buf, info, take);
    buf[take] = 1u;
    nv_hmac_sha256(prk, 32u, buf, take + 1u, out);
    nv_memzero(buf, sizeof(buf));
}

static void nv_chacha20_qr(uint32_t s[16], unsigned int a, unsigned int b, unsigned int c,
                           unsigned int d)
{
    s[a] += s[b];
    s[d] = nv_rotl32(s[d] ^ s[a], 16u);
    s[c] += s[d];
    s[b] = nv_rotl32(s[b] ^ s[c], 12u);
    s[a] += s[b];
    s[d] = nv_rotl32(s[d] ^ s[a], 8u);
    s[c] += s[d];
    s[b] = nv_rotl32(s[b] ^ s[c], 7u);
}

static void nv_chacha20_block(const uint8_t key[32], uint32_t ctr, const uint8_t nonce[12],
                              uint8_t out[64])
{
    uint32_t init[16], w[16];
    init[0] = 0x61707865u;
    init[1] = 0x3320646eu;
    init[2] = 0x79622d32u;
    init[3] = 0x6b206574u;
    for (unsigned int i = 0; i < 8u; i++)
        init[4u + i] = nv_rd_le32(key + i * 4u);
    init[12] = ctr;
    init[13] = nv_rd_le32(nonce + 0u);
    init[14] = nv_rd_le32(nonce + 4u);
    init[15] = nv_rd_le32(nonce + 8u);
    for (unsigned int i = 0; i < 16u; i++)
        w[i] = init[i];
    for (unsigned int r = 0; r < 10u; r++) {
        nv_chacha20_qr(w, 0, 4, 8, 12);
        nv_chacha20_qr(w, 1, 5, 9, 13);
        nv_chacha20_qr(w, 2, 6, 10, 14);
        nv_chacha20_qr(w, 3, 7, 11, 15);
        nv_chacha20_qr(w, 0, 5, 10, 15);
        nv_chacha20_qr(w, 1, 6, 11, 12);
        nv_chacha20_qr(w, 2, 7, 8, 13);
        nv_chacha20_qr(w, 3, 4, 9, 14);
    }
    for (unsigned int i = 0; i < 16u; i++)
        nv_wr_le32(out + i * 4u, w[i] + init[i]);
    nv_memzero(init, sizeof(init));
    nv_memzero(w, sizeof(w));
}

typedef struct {
    uint8_t key[32];
    uint8_t nonce[12];
    uint32_t counter;
    uint8_t ks[64];
    size_t ks_pos;
} nv_chacha_stream_t;

static void nv_chacha_stream_init(nv_chacha_stream_t *s, const uint8_t key[32],
                                  const uint8_t nonce[12])
{
    nv_memcpy(s->key, key, 32u);
    nv_memcpy(s->nonce, nonce, 12u);
    s->counter = 1u;
    s->ks_pos = 64u;
}

static void nv_chacha_stream_xor(nv_chacha_stream_t *s, const uint8_t *in, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (s->ks_pos == 64u) {
            nv_chacha20_block(s->key, s->counter++, s->nonce, s->ks);
            s->ks_pos = 0u;
        }
        uint8_t b = (uint8_t)(in[i] ^ s->ks[s->ks_pos++]);
        if (out)
            out[i] = b;
    }
}

typedef struct {
    uint32_t r[5], h[5], pad[4];
    uint8_t buf[16];
    size_t buflen;
} nv_poly1305_t;

static void nv_poly_init(nv_poly1305_t *st, const uint8_t key[32])
{
    st->r[0] = (nv_rd_le32(key + 0u)) & 0x3ffffffu;
    st->r[1] = (nv_rd_le32(key + 3u) >> 2) & 0x3ffff03u;
    st->r[2] = (nv_rd_le32(key + 6u) >> 4) & 0x3ffc0ffu;
    st->r[3] = (nv_rd_le32(key + 9u) >> 6) & 0x3f03fffu;
    st->r[4] = (nv_rd_le32(key + 12u) >> 8) & 0x00fffffu;
    for (unsigned int i = 0; i < 5u; i++)
        st->h[i] = 0u;
    for (unsigned int i = 0; i < 4u; i++)
        st->pad[i] = nv_rd_le32(key + 16u + i * 4u);
    st->buflen = 0u;
}

static void nv_poly_blocks(nv_poly1305_t *st, const uint8_t *m, size_t bytes, bool is_final)
{
    const uint32_t hibit = is_final ? 0u : (1u << 24);
    uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;
    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];

    while (bytes >= 16u) {
        h0 += (nv_rd_le32(m + 0u)) & 0x3ffffffu;
        h1 += (nv_rd_le32(m + 3u) >> 2) & 0x3ffffffu;
        h2 += (nv_rd_le32(m + 6u) >> 4) & 0x3ffffffu;
        h3 += (nv_rd_le32(m + 9u) >> 6) & 0x3ffffffu;
        h4 += (nv_rd_le32(m + 12u) >> 8) | hibit;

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

static void nv_poly_update(nv_poly1305_t *st, const uint8_t *m, size_t bytes)
{
    if (!m || bytes == 0u)
        return;
    if (st->buflen > 0u) {
        size_t take = 16u - st->buflen;
        if (take > bytes)
            take = bytes;
        nv_memcpy(st->buf + st->buflen, m, take);
        st->buflen += take;
        m += take;
        bytes -= take;
        if (st->buflen == 16u) {
            nv_poly_blocks(st, st->buf, 16u, false);
            st->buflen = 0u;
        }
    }
    if (bytes >= 16u) {
        size_t full = bytes & ~(size_t)15u;
        nv_poly_blocks(st, m, full, false);
        m += full;
        bytes -= full;
    }
    if (bytes > 0u) {
        nv_memcpy(st->buf, m, bytes);
        st->buflen = bytes;
    }
}

static void nv_poly_final(nv_poly1305_t *st, uint8_t mac[16])
{
    if (st->buflen > 0u) {
        size_t i = st->buflen;
        st->buf[i++] = 1u;
        while (i < 16u)
            st->buf[i++] = 0u;
        nv_poly_blocks(st, st->buf, 16u, true);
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
    h0 = (h0 & ~mask) | (g0 & mask);
    h1 = (h1 & ~mask) | (g1 & mask);
    h2 = (h2 & ~mask) | (g2 & mask);
    h3 = (h3 & ~mask) | (g3 & mask);
    h4 = (h4 & ~mask) | (g4 & mask);

    h0 = h0 | (h1 << 26);
    h1 = (h1 >> 6) | (h2 << 20);
    h2 = (h2 >> 12) | (h3 << 14);
    h3 = (h3 >> 18) | (h4 << 8);

    uint64_t f = (uint64_t)h0 + st->pad[0];
    h0 = (uint32_t)f;
    f = (uint64_t)h1 + st->pad[1] + (f >> 32);
    h1 = (uint32_t)f;
    f = (uint64_t)h2 + st->pad[2] + (f >> 32);
    h2 = (uint32_t)f;
    f = (uint64_t)h3 + st->pad[3] + (f >> 32);
    h3 = (uint32_t)f;

    nv_wr_le32(mac + 0u, h0);
    nv_wr_le32(mac + 4u, h1);
    nv_wr_le32(mac + 8u, h2);
    nv_wr_le32(mac + 12u, h3);
    nv_memzero(st, sizeof(*st));
}

static void nv_aead_compute_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                                size_t aad_len, const uint8_t *ct, size_t ct_len, uint8_t tag[16])
{
    static const uint8_t zeros[16] = { 0 };
    uint8_t otk[64], lens[16];
    nv_poly1305_t p;

    nv_chacha20_block(key, 0u, nonce, otk);
    nv_poly_init(&p, otk);
    if (aad && aad_len > 0u) {
        nv_poly_update(&p, aad, aad_len);
        size_t pad = (16u - (aad_len & 15u)) & 15u;
        if (pad > 0u)
            nv_poly_update(&p, zeros, pad);
    }
    if (ct && ct_len > 0u) {
        nv_poly_update(&p, ct, ct_len);
        size_t pad = (16u - (ct_len & 15u)) & 15u;
        if (pad > 0u)
            nv_poly_update(&p, zeros, pad);
    }
    nv_wr_le64(lens, (uint64_t)aad_len);
    nv_wr_le64(lens + 8u, (uint64_t)ct_len);
    nv_poly_update(&p, lens, 16u);
    nv_poly_final(&p, tag);
    nv_memzero(otk, sizeof(otk));
}

/* ============================================================================
 * UEFI Variable Name, TimeStamp & Secure Boot Policy Classification
 * ============================================================================ */

/* EFI_GLOBAL_VARIABLE = 8BE4DF61-93CA-11D2-AA0D-00E098032B8C */
static const uint8_t g_efi_global_guid[16] = {
    0x61, 0xDF, 0xE4, 0x8B, 0xCA, 0x93, 0xD2, 0x11, 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C
};

/* EFI_IMAGE_SECURITY_DATABASE_GUID = D719B2CB-3D3A-4596-A3BC-DAD00E67656F */
static const uint8_t g_efi_img_sec_db_guid[16] = {
    0xCB, 0xB2, 0x19, 0xD7, 0x3A, 0x3D, 0x96, 0x45, 0xA3, 0xBC, 0xDA, 0xD0, 0x0E, 0x67, 0x65, 0x6F
};

typedef enum {
    SB_VAR_NONE = 0,
    SB_VAR_AUTH_DB,   /* PK, KEK, db, dbx, dbt, dbr */
    SB_VAR_RO_STATUS  /* SecureBoot, SetupMode, AuditMode, DeployedMode, VendorKeys, *Default */
} sb_var_class_t;

static bool nv_is_valid_utf16_name(const uint16_t *name, uint32_t name_bytes)
{
    if (!name || name_bytes < 4u || name_bytes > HV_NVRAM_MAX_NAME_BYTES || (name_bytes & 1u) != 0u)
        return false;
    uint32_t chars = name_bytes / 2u;
    if (name[chars - 1u] != 0u)
        return false;
    for (uint32_t i = 0; i < chars - 1u; i++) {
        if (name[i] == 0u)
            return false;
    }
    return true;
}

static bool nv_name_eq_ascii(const uint16_t *name, uint32_t name_bytes, const char *ascii)
{
    uint32_t chars = name_bytes / 2u;
    uint32_t i = 0u;
    while (ascii[i] != '\0') {
        if (i + 1u >= chars)
            return false;
        if (name[i] != (uint16_t)(uint8_t)ascii[i])
            return false;
        i++;
    }
    return (i + 1u == chars) && (name[i] == 0u);
}

static sb_var_class_t nv_classify_sb_var(const uint8_t guid[16], const uint16_t *name,
                                         uint32_t name_bytes)
{
    if (nv_ct_eq(guid, g_efi_global_guid, 16u)) {
        if (nv_name_eq_ascii(name, name_bytes, "PK") || nv_name_eq_ascii(name, name_bytes, "KEK"))
            return SB_VAR_AUTH_DB;
        if (nv_name_eq_ascii(name, name_bytes, "SecureBoot") ||
            nv_name_eq_ascii(name, name_bytes, "SetupMode") ||
            nv_name_eq_ascii(name, name_bytes, "AuditMode") ||
            nv_name_eq_ascii(name, name_bytes, "DeployedMode") ||
            nv_name_eq_ascii(name, name_bytes, "VendorKeys") ||
            nv_name_eq_ascii(name, name_bytes, "SignatureSupport") ||
            nv_name_eq_ascii(name, name_bytes, "PKDefault") ||
            nv_name_eq_ascii(name, name_bytes, "KEKDefault") ||
            nv_name_eq_ascii(name, name_bytes, "dbDefault") ||
            nv_name_eq_ascii(name, name_bytes, "dbxDefault") ||
            nv_name_eq_ascii(name, name_bytes, "dbtDefault"))
            return SB_VAR_RO_STATUS;
    } else if (nv_ct_eq(guid, g_efi_img_sec_db_guid, 16u)) {
        if (nv_name_eq_ascii(name, name_bytes, "db") ||
            nv_name_eq_ascii(name, name_bytes, "dbx") ||
            nv_name_eq_ascii(name, name_bytes, "dbt") ||
            nv_name_eq_ascii(name, name_bytes, "dbr"))
            return SB_VAR_AUTH_DB;
    }
    return SB_VAR_NONE;
}

int hv_efi_time_cmp(const hv_efi_time_t *a, const hv_efi_time_t *b)
{
    if (a->year != b->year)
        return (a->year < b->year) ? -1 : 1;
    if (a->month != b->month)
        return (a->month < b->month) ? -1 : 1;
    if (a->day != b->day)
        return (a->day < b->day) ? -1 : 1;
    if (a->hour != b->hour)
        return (a->hour < b->hour) ? -1 : 1;
    if (a->minute != b->minute)
        return (a->minute < b->minute) ? -1 : 1;
    if (a->second != b->second)
        return (a->second < b->second) ? -1 : 1;
    if (a->nanosecond != b->nanosecond)
        return (a->nanosecond < b->nanosecond) ? -1 : 1;
    return 0;
}

static void nv_pack_efi_time(uint8_t out[16], const hv_efi_time_t *t)
{
    nv_wr_le16(out + 0u, t->year);
    out[2] = t->month;
    out[3] = t->day;
    out[4] = t->hour;
    out[5] = t->minute;
    out[6] = t->second;
    out[7] = t->pad1;
    nv_wr_le32(out + 8u, t->nanosecond);
    nv_wr_le16(out + 12u, (uint16_t)t->timezone);
    out[14] = t->daylight;
    out[15] = t->pad2;
}

static void nv_unpack_efi_time(const uint8_t in[16], hv_efi_time_t *t)
{
    t->year = nv_rd_le16(in + 0u);
    t->month = in[2];
    t->day = in[3];
    t->hour = in[4];
    t->minute = in[5];
    t->second = in[6];
    t->pad1 = in[7];
    t->nanosecond = nv_rd_le32(in + 8u);
    t->timezone = (int16_t)nv_rd_le16(in + 12u);
    t->daylight = in[14];
    t->pad2 = in[15];
}

void hv_win_nvram_compute_auth_mac(const uint8_t auth_key[32], const uint8_t vendor_guid[16],
                                   const uint16_t *name, uint32_t name_bytes, uint32_t attributes,
                                   const hv_efi_time_t *ts, uint64_t monotonic_count,
                                   const uint8_t *data, uint32_t data_size, uint8_t out_mac[32])
{
    static const uint8_t dom[] = "ASIWIN-NVRAM-AUTH-V1";
    uint8_t attr_be[4], mc_be[8], ts_raw[16], digest[32];
    hv_efi_time_t zero_ts;
    nv_memset(&zero_ts, 0u, sizeof(zero_ts));

    nv_wr_be32(attr_be, attributes & ~HV_EFI_VAR_APPEND_WRITE);
    nv_wr_be64(mc_be, monotonic_count);
    nv_pack_efi_time(ts_raw, ts ? ts : &zero_ts);

    nv_sha256_t s;
    nv_sha256_init(&s);
    nv_sha256_update(&s, dom, sizeof(dom) - 1u);
    nv_sha256_update(&s, vendor_guid, 16u);
    if (name && name_bytes > 0u)
        nv_sha256_update(&s, (const uint8_t *)name, name_bytes);
    nv_sha256_update(&s, attr_be, 4u);
    nv_sha256_update(&s, ts_raw, 16u);
    nv_sha256_update(&s, mc_be, 8u);
    if (data && data_size > 0u)
        nv_sha256_update(&s, data, data_size);
    nv_sha256_final(&s, digest);

    nv_hmac_sha256(auth_key, 32u, digest, sizeof(digest), out_mac);
    nv_memzero(digest, sizeof(digest));
}

/* ============================================================================
 * Arena & Entry Table Management (Zero Heap, In-Place Compaction)
 * ============================================================================ */

static int nv_find_entry(const hv_win_nvram_ctx_t *ctx, const uint8_t guid[16],
                         const uint16_t *name, uint32_t name_bytes)
{
    for (unsigned int i = 0; i < HV_NVRAM_MAX_VARS; i++) {
        const hv_nvram_entry_t *e = &ctx->entries[i];
        if (!e->in_use || e->name_bytes != name_bytes)
            continue;
        if (!nv_ct_eq(e->vendor_guid, guid, 16u))
            continue;
        if (nv_ct_eq(ctx->arena + e->arena_offset, name, name_bytes))
            return (int)i;
    }
    return -1;
}

static uint32_t nv_live_bytes(const hv_win_nvram_ctx_t *ctx)
{
    uint32_t total = 0u;
    for (unsigned int i = 0; i < HV_NVRAM_MAX_VARS; i++) {
        if (ctx->entries[i].in_use)
            total += ctx->entries[i].name_bytes + ctx->entries[i].data_size;
    }
    return total;
}

static void nv_compact_arena(hv_win_nvram_ctx_t *ctx)
{
    uint32_t cursor = 0u;
    bool visited[HV_NVRAM_MAX_VARS];
    nv_memset(visited, 0u, sizeof(visited));

    for (;;) {
        int best = -1;
        uint32_t best_off = 0xFFFFFFFFu;
        for (unsigned int i = 0; i < HV_NVRAM_MAX_VARS; i++) {
            if (ctx->entries[i].in_use && !visited[i] && ctx->entries[i].arena_offset < best_off) {
                best_off = ctx->entries[i].arena_offset;
                best = (int)i;
            }
        }
        if (best < 0)
            break;
        visited[best] = true;
        hv_nvram_entry_t *e = &ctx->entries[best];
        uint32_t span = e->name_bytes + e->data_size;
        if (e->arena_offset != cursor) {
            nv_memmove_down(ctx->arena + cursor, ctx->arena + e->arena_offset, span);
            e->arena_offset = cursor;
        }
        cursor += span;
    }
    if (cursor < ctx->arena_used)
        nv_memset(ctx->arena + cursor, 0u, ctx->arena_used - cursor);
    ctx->arena_used = cursor;
}

static bool nv_arena_alloc(hv_win_nvram_ctx_t *ctx, uint32_t bytes, uint32_t *out_off)
{
    if (bytes > HV_NVRAM_STORE_CAPACITY)
        return false;
    if (ctx->arena_used + bytes > HV_NVRAM_STORE_CAPACITY) {
        nv_compact_arena(ctx);
        if (ctx->arena_used + bytes > HV_NVRAM_STORE_CAPACITY)
            return false;
    }
    *out_off = ctx->arena_used;
    ctx->arena_used += bytes;
    return true;
}

/* ============================================================================
 * Lifecycle & Key Provisioning
 * ============================================================================ */

int hv_win_nvram_init(hv_win_nvram_ctx_t *ctx, const uint8_t *machine_ikm, size_t machine_ikm_len)
{
    if (!ctx || !machine_ikm || machine_ikm_len < 16u)
        return HV_NVRAM_ERR_INVAL;

    nv_memzero(ctx, sizeof(*ctx));

    static const uint8_t salt[] = "ASIWIN-NVRAM-AUTH-V2";
    static const uint8_t info_aead[] = "ASIWIN-NVRAM-VAULT-AEAD-V2";
    static const uint8_t info_fp[] = "ASIWIN-NVRAM-SEED-FP-V2";

    uint8_t prk[32];
    nv_hmac_sha256(salt, sizeof(salt) - 1u, machine_ikm, machine_ikm_len, prk);
    nv_hkdf_expand_32(prk, info_aead, sizeof(info_aead) - 1u, ctx->vault_aead_key);
    nv_hkdf_expand_32(prk, info_fp, sizeof(info_fp) - 1u, ctx->seed_fingerprint);
    nv_memzero(prk, sizeof(prk));

    ctx->initialized = true;
    return HV_NVRAM_OK;
}

hv_nvram_status_t hv_win_nvram_set_auth_key(hv_win_nvram_ctx_t *ctx, const uint8_t key[32])
{
    if (!ctx || !ctx->initialized || !key)
        return HV_NVRAM_ERR_INVAL;
    /* Authority key cannot be swapped by untrusted OS after EndOfDxe! */
    if (ctx->end_of_dxe_locked)
        return HV_NVRAM_ERR_ACCESS_DENIED;
    nv_memcpy(ctx->auth_key, key, 32u);
    ctx->has_auth_key = true;
    return HV_NVRAM_OK;
}

void hv_win_nvram_wipe(hv_win_nvram_ctx_t *ctx)
{
    if (!ctx)
        return;
    nv_memzero(ctx, sizeof(*ctx));
}

/* ============================================================================
 * Core Operations (READ, WRITE, ERASE, LOCK_END_OF_DXE)
 * ============================================================================ */

static hv_nvram_status_t nv_op_read(const hv_win_nvram_ctx_t *ctx, hv_nvram_req_t *req)
{
    if (!req)
        return HV_NVRAM_ERR_INVAL;

    int idx = -1;
    if (req->name == NULL && req->name_bytes == 0u) {
        /* Index-based enumeration */
        uint32_t seen = 0u;
        for (unsigned int i = 0; i < HV_NVRAM_MAX_VARS; i++) {
            if (!ctx->entries[i].in_use)
                continue;
            if (seen == req->enum_index) {
                idx = (int)i;
                break;
            }
            seen++;
        }
        if (idx < 0)
            return HV_NVRAM_ERR_NOT_FOUND;
    } else {
        if (!nv_is_valid_utf16_name(req->name, req->name_bytes))
            return HV_NVRAM_ERR_INVAL;
        idx = nv_find_entry(ctx, req->vendor_guid, req->name, req->name_bytes);
        if (idx < 0)
            return HV_NVRAM_ERR_NOT_FOUND;
    }

    const hv_nvram_entry_t *e = &ctx->entries[idx];
    nv_memcpy(req->vendor_guid, e->vendor_guid, 16u);
    req->attributes = e->attributes;
    req->timestamp = e->timestamp;
    req->monotonic_count = e->monotonic_count;
    req->pub_key_index = e->pub_key_index;
    req->out_name_bytes = e->name_bytes;
    req->out_size = e->data_size;

    if (req->out_name) {
        if (req->out_name_cap < e->name_bytes)
            return HV_NVRAM_ERR_BUF_TOO_SMALL;
        nv_memcpy(req->out_name, ctx->arena + e->arena_offset, e->name_bytes);
    }

    if (req->out_data == NULL || req->out_cap < e->data_size)
        return HV_NVRAM_ERR_BUF_TOO_SMALL;
    if (e->data_size > 0u)
        nv_memcpy(req->out_data, ctx->arena + e->arena_offset + e->name_bytes, e->data_size);
    return HV_NVRAM_OK;
}

static hv_nvram_status_t nv_check_post_dxe_auth(const hv_win_nvram_ctx_t *ctx,
                                                const hv_nvram_req_t *req,
                                                const hv_nvram_entry_t *existing,
                                                sb_var_class_t sb_cls, bool is_erase)
{
    if (sb_cls == SB_VAR_RO_STATUS)
        return HV_NVRAM_ERR_ACCESS_DENIED;

    bool requires_auth = (sb_cls == SB_VAR_AUTH_DB);
    if (existing && (existing->attributes & (HV_EFI_VAR_TIME_BASED_AUTH_WRITE |
                                             HV_EFI_VAR_AUTHENTICATED_WRITE_ACCESS)) != 0u)
        requires_auth = true;
    if ((req->attributes &
         (HV_EFI_VAR_TIME_BASED_AUTH_WRITE | HV_EFI_VAR_AUTHENTICATED_WRITE_ACCESS)) != 0u)
        requires_auth = true;

    if (!requires_auth) {
        /* Normal runtime variable: must have RUNTIME_ACCESS after EndOfDxe */
        uint32_t chk_attrs = existing ? existing->attributes : req->attributes;
        if ((chk_attrs & HV_EFI_VAR_RUNTIME_ACCESS) == 0u)
            return HV_NVRAM_ERR_ACCESS_DENIED;
        return HV_NVRAM_OK;
    }

    /* Authenticated Secure Boot variable after EndOfDxe:
     * MUST have enrolled authority key + valid HMAC proof + monotonic TimeStamp/Counter! */
    if (!ctx->has_auth_key || (req->flags & HV_NVRAM_WFLAG_HAS_AUTH_MAC) == 0u)
        return HV_NVRAM_ERR_ACCESS_DENIED;

    if (!is_erase && (req->attributes & (HV_EFI_VAR_TIME_BASED_AUTH_WRITE |
                                         HV_EFI_VAR_AUTHENTICATED_WRITE_ACCESS)) == 0u)
        return HV_NVRAM_ERR_ACCESS_DENIED;

    uint32_t mac_attrs = (is_erase && existing) ? existing->attributes : req->attributes;
    uint8_t exp_mac[32];
    hv_win_nvram_compute_auth_mac(ctx->auth_key, req->vendor_guid, req->name, req->name_bytes,
                                  mac_attrs, &req->timestamp, req->monotonic_count,
                                  is_erase ? NULL : req->in_data, is_erase ? 0u : req->in_size,
                                  exp_mac);
    bool mac_ok = nv_ct_eq(exp_mac, req->auth_mac, 32u);
    nv_memzero(exp_mac, sizeof(exp_mac));
    if (!mac_ok)
        return HV_NVRAM_ERR_SECURITY_VIOLATION;

    if (existing) {
        bool is_append = (!is_erase) && ((req->attributes & HV_EFI_VAR_APPEND_WRITE) != 0u);
        if ((existing->attributes & HV_EFI_VAR_TIME_BASED_AUTH_WRITE) != 0u) {
            int tcmp = hv_efi_time_cmp(&req->timestamp, &existing->timestamp);
            if (is_append ? (tcmp < 0) : (tcmp <= 0))
                return HV_NVRAM_ERR_SECURITY_VIOLATION; /* Timestamp rollback rejected */
        }
        if ((existing->attributes & HV_EFI_VAR_AUTHENTICATED_WRITE_ACCESS) != 0u) {
            if (req->monotonic_count <= existing->monotonic_count)
                return HV_NVRAM_ERR_SECURITY_VIOLATION; /* Counter rollback rejected */
        }
    }

    return HV_NVRAM_OK;
}

static hv_nvram_status_t nv_op_write(hv_win_nvram_ctx_t *ctx, const hv_nvram_req_t *req)
{
    if (!req || !nv_is_valid_utf16_name(req->name, req->name_bytes))
        return HV_NVRAM_ERR_INVAL;
    if (req->in_size > HV_NVRAM_MAX_SINGLE_VAR || (req->in_size > 0u && !req->in_data))
        return HV_NVRAM_ERR_INVAL;
    if ((req->attributes & HV_EFI_VAR_NON_VOLATILE) == 0u ||
        (req->attributes & HV_EFI_VAR_BOOTSERVICE_ACCESS) == 0u)
        return HV_NVRAM_ERR_INVAL;

    sb_var_class_t sb_cls = nv_classify_sb_var(req->vendor_guid, req->name, req->name_bytes);
    int idx = nv_find_entry(ctx, req->vendor_guid, req->name, req->name_bytes);
    hv_nvram_entry_t *existing = (idx >= 0) ? &ctx->entries[idx] : NULL;

    bool is_append = (req->attributes & HV_EFI_VAR_APPEND_WRITE) != 0u;
    uint32_t stored_attrs = req->attributes & ~HV_EFI_VAR_APPEND_WRITE;

    if (ctx->end_of_dxe_locked) {
        hv_nvram_status_t ast =
            nv_check_post_dxe_auth(ctx, req, existing, sb_cls, (req->in_size == 0u && !is_append));
        if (ast != HV_NVRAM_OK)
            return ast;
    }

    /* Delete when in_size == 0 without APPEND_WRITE */
    if (req->in_size == 0u && !is_append) {
        if (!existing)
            return HV_NVRAM_ERR_NOT_FOUND;
        nv_memset(ctx->arena + existing->arena_offset, 0u,
                  existing->name_bytes + existing->data_size);
        nv_memset(existing, 0u, sizeof(*existing));
        ctx->var_count--;
        ctx->dirty = true;
        return HV_NVRAM_OK;
    }

    if (existing) {
        /* Attribute compatibility check (UEFI 2.10: base attributes must match existing) */
        if (stored_attrs != existing->attributes)
            return HV_NVRAM_ERR_INVAL;

        if (is_append) {
            if (req->in_size == 0u)
                return HV_NVRAM_OK;
            if (existing->data_size > HV_NVRAM_MAX_SINGLE_VAR - req->in_size)
                return HV_NVRAM_ERR_NO_SPACE;

            uint32_t new_data_sz = existing->data_size + req->in_size;
            uint32_t new_span = existing->name_bytes + new_data_sz;
            uint32_t old_off = existing->arena_offset;
            uint32_t old_span = existing->name_bytes + existing->data_size;

            uint32_t projected_live = nv_live_bytes(ctx) - old_span + new_span;
            if (projected_live > HV_NVRAM_STORE_CAPACITY)
                return HV_NVRAM_ERR_NO_SPACE;

            if (old_off + old_span == ctx->arena_used &&
                ctx->arena_used + req->in_size <= HV_NVRAM_STORE_CAPACITY) {
                /* Fast-path in-place tail append */
                nv_memcpy(ctx->arena + old_off + old_span, req->in_data, req->in_size);
                ctx->arena_used += req->in_size;
            } else {
                uint32_t new_off = 0u;
                if (ctx->arena_used + new_span > HV_NVRAM_STORE_CAPACITY) {
                    nv_compact_arena(ctx);
                    old_off = existing->arena_offset;
                }
                if (!nv_arena_alloc(ctx, new_span, &new_off))
                    return HV_NVRAM_ERR_NO_SPACE;

                nv_memcpy(ctx->arena + new_off, ctx->arena + old_off, old_span);
                nv_memcpy(ctx->arena + new_off + old_span, req->in_data, req->in_size);
                nv_memset(ctx->arena + old_off, 0u, old_span);
                existing->arena_offset = new_off;
            }

            existing->data_size = new_data_sz;
            if (hv_efi_time_cmp(&req->timestamp, &existing->timestamp) > 0)
                existing->timestamp = req->timestamp;
            if (req->monotonic_count > existing->monotonic_count)
                existing->monotonic_count = req->monotonic_count;
            existing->pub_key_index = req->pub_key_index;
            ctx->dirty = true;
            return HV_NVRAM_OK;
        }

        /* Replace existing variable */
        uint32_t new_span = req->name_bytes + req->in_size;
        uint32_t old_span = existing->name_bytes + existing->data_size;
        if (new_span <= old_span) {
            /* Fits in-place cleanly (zero fragmentation!) */
            nv_memcpy(ctx->arena + existing->arena_offset + existing->name_bytes, req->in_data,
                      req->in_size);
            if (new_span < old_span)
                nv_memset(ctx->arena + existing->arena_offset + new_span, 0u, old_span - new_span);
            existing->data_size = req->in_size;
        } else {
            uint32_t projected_live = nv_live_bytes(ctx) - old_span + new_span;
            if (projected_live > HV_NVRAM_STORE_CAPACITY)
                return HV_NVRAM_ERR_NO_SPACE;

            /* Free old slot temporarily so compaction reclaims its bytes before allocating new */
            hv_nvram_entry_t saved = *existing;
            nv_memset(ctx->arena + existing->arena_offset, 0u, old_span);
            existing->in_use = false;

            uint32_t new_off = 0u;
            if (!nv_arena_alloc(ctx, new_span, &new_off)) {
                /* Should never fail given projected_live check */
                *existing = saved;
                return HV_NVRAM_ERR_NO_SPACE;
            }
            *existing = saved;
            existing->in_use = true;
            existing->arena_offset = new_off;
            existing->data_size = req->in_size;
            nv_memcpy(ctx->arena + new_off, req->name, req->name_bytes);
            nv_memcpy(ctx->arena + new_off + req->name_bytes, req->in_data, req->in_size);
        }

        existing->timestamp = req->timestamp;
        existing->monotonic_count = req->monotonic_count;
        existing->pub_key_index = req->pub_key_index;
        ctx->dirty = true;
        return HV_NVRAM_OK;
    }

    /* Create new variable */
    if (req->in_size == 0u)
        return HV_NVRAM_ERR_INVAL;
    if (ctx->var_count >= HV_NVRAM_MAX_VARS)
        return HV_NVRAM_ERR_NO_SPACE;

    int free_idx = -1;
    for (unsigned int i = 0; i < HV_NVRAM_MAX_VARS; i++) {
        if (!ctx->entries[i].in_use) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0)
        return HV_NVRAM_ERR_NO_SPACE;

    uint32_t span = req->name_bytes + req->in_size;
    uint32_t off = 0u;
    if (!nv_arena_alloc(ctx, span, &off))
        return HV_NVRAM_ERR_NO_SPACE;

    hv_nvram_entry_t *e = &ctx->entries[free_idx];
    nv_memset(e, 0u, sizeof(*e));
    e->in_use = true;
    nv_memcpy(e->vendor_guid, req->vendor_guid, 16u);
    e->attributes = stored_attrs;
    e->timestamp = req->timestamp;
    e->monotonic_count = req->monotonic_count;
    e->pub_key_index = req->pub_key_index;
    e->name_bytes = req->name_bytes;
    e->data_size = req->in_size;
    e->arena_offset = off;

    nv_memcpy(ctx->arena + off, req->name, req->name_bytes);
    nv_memcpy(ctx->arena + off + req->name_bytes, req->in_data, req->in_size);
    ctx->var_count++;
    ctx->dirty = true;
    return HV_NVRAM_OK;
}

static hv_nvram_status_t nv_op_erase(hv_win_nvram_ctx_t *ctx, const hv_nvram_req_t *req)
{
    if (!req)
        return HV_NVRAM_ERR_INVAL;

    if ((req->flags & HV_NVRAM_ERASE_FLAG_ALL) != 0u && req->name == NULL && req->name_bytes == 0u) {
        if (ctx->end_of_dxe_locked)
            return HV_NVRAM_ERR_ACCESS_DENIED;
        nv_memset(ctx->entries, 0u, sizeof(ctx->entries));
        nv_memset(ctx->arena, 0u, sizeof(ctx->arena));
        ctx->var_count = 0u;
        ctx->arena_used = 0u;
        ctx->dirty = true;
        return HV_NVRAM_OK;
    }

    if (!nv_is_valid_utf16_name(req->name, req->name_bytes))
        return HV_NVRAM_ERR_INVAL;

    sb_var_class_t sb_cls = nv_classify_sb_var(req->vendor_guid, req->name, req->name_bytes);
    int idx = nv_find_entry(ctx, req->vendor_guid, req->name, req->name_bytes);
    if (idx < 0) {
        if (ctx->end_of_dxe_locked && sb_cls != SB_VAR_NONE)
            return HV_NVRAM_ERR_ACCESS_DENIED;
        return HV_NVRAM_ERR_NOT_FOUND;
    }

    hv_nvram_entry_t *e = &ctx->entries[idx];
    if (ctx->end_of_dxe_locked) {
        hv_nvram_status_t ast = nv_check_post_dxe_auth(ctx, req, e, sb_cls, true);
        if (ast != HV_NVRAM_OK)
            return ast;
    }

    nv_memset(ctx->arena + e->arena_offset, 0u, e->name_bytes + e->data_size);
    nv_memset(e, 0u, sizeof(*e));
    ctx->var_count--;
    ctx->dirty = true;
    return HV_NVRAM_OK;
}

/* ============================================================================
 * Streaming ChaCha20-Poly1305 AEAD Vault Seal & Unseal (ASNV v2, Zero Stack Bloat)
 *
 * Vault Binary Format (LE):
 *   Header (64 bytes):
 *     [0x00..0x03] magic       = "ASNV" (0x564E5341)
 *     [0x04..0x07] version     = 2
 *     [0x08..0x0B] header_size = 64
 *     [0x0C..0x0F] payload_len (ciphertext length)
 *     [0x10..0x17] epoch       (strictly monotonic anti-rollback counter)
 *     [0x18..0x23] nonce[12]
 *     [0x24..0x27] flags       (bit 0 = AEAD_CHACHA20_POLY1305)
 *     [0x28..0x2F] reserved    (0)
 *     [0x30..0x3F] tag[16]     (Poly1305 tag; AAD = header[0x00..0x2F])
 *   Encrypted Payload:
 *     seed_fingerprint[32] | var_count(4) | has_auth_key(4) | auth_key[32]
 *     For each variable (var_count records):
 *       Record Header (56 bytes):
 *         vendor_guid[16] | attributes(4) | timestamp[16] |
 *         monotonic_count(8) | pub_key_index(4) | name_bytes(4) | data_size(4)
 *       Name[name_bytes] | Data[data_size]
 * ============================================================================ */

#define ASNV_AAD_LEN        48u
#define ASNV_PREFIX_LEN     (32u + 4u + 4u + 32u) /* 72 bytes */
#define ASNV_REC_HDR_LEN    56u

hv_nvram_status_t hv_win_nvram_vault_seal(hv_win_nvram_ctx_t *ctx, uint8_t *out_buf, size_t out_cap,
                                          size_t *out_len)
{
    if (!ctx || !ctx->initialized || !out_buf || !out_len)
        return HV_NVRAM_ERR_INVAL;

    size_t payload_len = ASNV_PREFIX_LEN;
    uint32_t live_cnt = 0u;
    for (unsigned int i = 0; i < HV_NVRAM_MAX_VARS; i++) {
        if (!ctx->entries[i].in_use)
            continue;
        live_cnt++;
        payload_len +=
            ASNV_REC_HDR_LEN + (size_t)ctx->entries[i].name_bytes + (size_t)ctx->entries[i].data_size;
    }

    size_t total_len = HV_NVRAM_VAULT_HDR_SIZE + payload_len;
    if (total_len > out_cap || total_len > HV_NVRAM_VAULT_MAX_SIZE)
        return HV_NVRAM_ERR_BUF_TOO_SMALL;

    ctx->vault_epoch++;
    ctx->nonce_counter++;

    /* Derive unique per-seal 96-bit nonce from epoch + nonce_counter + key */
    uint8_t nonce_in[16], nonce_hash[32], nonce[12];
    nv_wr_le64(nonce_in, ctx->vault_epoch);
    nv_wr_le64(nonce_in + 8u, ctx->nonce_counter);
    nv_hmac_sha256(ctx->vault_aead_key, 32u, nonce_in, sizeof(nonce_in), nonce_hash);
    nv_memcpy(nonce, nonce_hash, 12u);
    nv_memzero(nonce_hash, sizeof(nonce_hash));

    /* Write plaintext header AAD [0x00..0x2F] */
    nv_memset(out_buf, 0u, HV_NVRAM_VAULT_HDR_SIZE);
    nv_wr_le32(out_buf + 0x00u, HV_NVRAM_VAULT_MAGIC);
    nv_wr_le32(out_buf + 0x04u, HV_NVRAM_VAULT_VERSION);
    nv_wr_le32(out_buf + 0x08u, HV_NVRAM_VAULT_HDR_SIZE);
    nv_wr_le32(out_buf + 0x0Cu, (uint32_t)payload_len);
    nv_wr_le64(out_buf + 0x10u, ctx->vault_epoch);
    nv_memcpy(out_buf + 0x18u, nonce, 12u);
    nv_wr_le32(out_buf + 0x24u, 1u); /* AEAD_CHACHA20_POLY1305 */
    nv_wr_le64(out_buf + 0x28u, 0ULL);

    /* Stream-encrypt payload directly into out_buf + 64 */
    nv_chacha_stream_t cs;
    nv_chacha_stream_init(&cs, ctx->vault_aead_key, nonce);

    uint8_t *dst = out_buf + HV_NVRAM_VAULT_HDR_SIZE;
    size_t pos = 0u;

    uint8_t prefix[ASNV_PREFIX_LEN];
    nv_memcpy(prefix + 0u, ctx->seed_fingerprint, 32u);
    nv_wr_le32(prefix + 32u, live_cnt);
    nv_wr_le32(prefix + 36u, ctx->has_auth_key ? 1u : 0u);
    nv_memcpy(prefix + 40u, ctx->auth_key, 32u);
    nv_chacha_stream_xor(&cs, prefix, dst + pos, sizeof(prefix));
    nv_memzero(prefix, sizeof(prefix));
    pos += sizeof(prefix);

    for (unsigned int i = 0; i < HV_NVRAM_MAX_VARS; i++) {
        const hv_nvram_entry_t *e = &ctx->entries[i];
        if (!e->in_use)
            continue;
        uint8_t rhdr[ASNV_REC_HDR_LEN];
        nv_memcpy(rhdr + 0u, e->vendor_guid, 16u);
        nv_wr_le32(rhdr + 16u, e->attributes);
        nv_pack_efi_time(rhdr + 20u, &e->timestamp);
        nv_wr_le64(rhdr + 36u, e->monotonic_count);
        nv_wr_le32(rhdr + 44u, e->pub_key_index);
        nv_wr_le32(rhdr + 48u, e->name_bytes);
        nv_wr_le32(rhdr + 52u, e->data_size);
        nv_chacha_stream_xor(&cs, rhdr, dst + pos, sizeof(rhdr));
        pos += sizeof(rhdr);

        uint32_t span = e->name_bytes + e->data_size;
        nv_chacha_stream_xor(&cs, ctx->arena + e->arena_offset, dst + pos, span);
        pos += span;
    }
    nv_memzero(&cs, sizeof(cs));

    nv_aead_compute_tag(ctx->vault_aead_key, nonce, out_buf, ASNV_AAD_LEN, dst, payload_len,
                        out_buf + 0x30u);

    ctx->dirty = false;
    *out_len = total_len;
    return HV_NVRAM_OK;
}

hv_nvram_status_t hv_win_nvram_vault_unseal(hv_win_nvram_ctx_t *ctx, const uint8_t *blob,
                                            size_t blob_len, uint64_t min_epoch)
{
    if (!ctx || !ctx->initialized || !blob || blob_len < HV_NVRAM_VAULT_HDR_SIZE ||
        blob_len > HV_NVRAM_VAULT_MAX_SIZE)
        return HV_NVRAM_ERR_BAD_VAULT;

    uint32_t magic = nv_rd_le32(blob + 0x00u);
    uint32_t ver = nv_rd_le32(blob + 0x04u);
    uint32_t hdr_sz = nv_rd_le32(blob + 0x08u);
    uint32_t payload_len = nv_rd_le32(blob + 0x0Cu);
    uint64_t epoch = nv_rd_le64(blob + 0x10u);
    const uint8_t *nonce = blob + 0x18u;
    uint32_t flags = nv_rd_le32(blob + 0x24u);
    uint64_t reserved = nv_rd_le64(blob + 0x28u);
    const uint8_t *tag = blob + 0x30u;

    if (magic != HV_NVRAM_VAULT_MAGIC || ver != HV_NVRAM_VAULT_VERSION ||
        hdr_sz != HV_NVRAM_VAULT_HDR_SIZE || flags != 1u || reserved != 0ULL)
        return HV_NVRAM_ERR_BAD_VAULT;
    if ((size_t)payload_len < ASNV_PREFIX_LEN ||
        HV_NVRAM_VAULT_HDR_SIZE + (size_t)payload_len != blob_len)
        return HV_NVRAM_ERR_BAD_VAULT;
    if (epoch < min_epoch)
        return HV_NVRAM_ERR_ROLLBACK;

    const uint8_t *ct = blob + HV_NVRAM_VAULT_HDR_SIZE;

    /* 1. Authenticate AEAD tag BEFORE touching any live state */
    uint8_t exp_tag[16];
    nv_aead_compute_tag(ctx->vault_aead_key, nonce, blob, ASNV_AAD_LEN, ct, payload_len, exp_tag);
    bool tag_ok = nv_ct_eq(exp_tag, tag, 16u);
    nv_memzero(exp_tag, sizeof(exp_tag));
    if (!tag_ok)
        return HV_NVRAM_ERR_SECURITY_VIOLATION;

    /* 2. Pass 1 (dry-run validation using streaming ChaCha20, zero mutation of ctx) */
    nv_chacha_stream_t cs;
    nv_chacha_stream_init(&cs, ctx->vault_aead_key, nonce);

    uint8_t prefix[ASNV_PREFIX_LEN];
    nv_chacha_stream_xor(&cs, ct, prefix, sizeof(prefix));
    if (!nv_ct_eq(prefix, ctx->seed_fingerprint, 32u)) {
        nv_memzero(prefix, sizeof(prefix));
        nv_memzero(&cs, sizeof(cs));
        return HV_NVRAM_ERR_SECURITY_VIOLATION;
    }
    uint32_t vcnt = nv_rd_le32(prefix + 32u);
    uint32_t has_ak = nv_rd_le32(prefix + 36u);
    nv_memzero(prefix, sizeof(prefix));
    if (vcnt > HV_NVRAM_MAX_VARS || (has_ak != 0u && has_ak != 1u)) {
        nv_memzero(&cs, sizeof(cs));
        return HV_NVRAM_ERR_BAD_VAULT;
    }

    size_t pos = ASNV_PREFIX_LEN;
    size_t total_arena_need = 0u;
    for (uint32_t i = 0; i < vcnt; i++) {
        if (pos + ASNV_REC_HDR_LEN > payload_len) {
            nv_memzero(&cs, sizeof(cs));
            return HV_NVRAM_ERR_BAD_VAULT;
        }
        uint8_t rhdr[ASNV_REC_HDR_LEN];
        nv_chacha_stream_xor(&cs, ct + pos, rhdr, sizeof(rhdr));
        pos += sizeof(rhdr);

        uint32_t nbytes = nv_rd_le32(rhdr + 48u);
        uint32_t dsize = nv_rd_le32(rhdr + 52u);
        if (nbytes < 4u || nbytes > HV_NVRAM_MAX_NAME_BYTES || (nbytes & 1u) != 0u ||
            dsize > HV_NVRAM_MAX_SINGLE_VAR) {
            nv_memzero(&cs, sizeof(cs));
            return HV_NVRAM_ERR_BAD_VAULT;
        }
        if (pos + (size_t)nbytes + (size_t)dsize > payload_len) {
            nv_memzero(&cs, sizeof(cs));
            return HV_NVRAM_ERR_BAD_VAULT;
        }
        /* Decrypt name into tiny stack buffer to validate UTF-16LE NUL termination */
        uint16_t name_tmp[HV_NVRAM_MAX_NAME_BYTES / 2u];
        nv_chacha_stream_xor(&cs, ct + pos, (uint8_t *)name_tmp, nbytes);
        pos += nbytes;
        if (!nv_is_valid_utf16_name(name_tmp, nbytes)) {
            nv_memzero(name_tmp, sizeof(name_tmp));
            nv_memzero(&cs, sizeof(cs));
            return HV_NVRAM_ERR_BAD_VAULT;
        }
        nv_memzero(name_tmp, sizeof(name_tmp));
        /* Advance keystream past data without storing */
        nv_chacha_stream_xor(&cs, ct + pos, NULL, dsize);
        pos += dsize;
        total_arena_need += (size_t)nbytes + (size_t)dsize;
    }
    nv_memzero(&cs, sizeof(cs));
    if (pos != payload_len || total_arena_need > HV_NVRAM_STORE_CAPACITY)
        return HV_NVRAM_ERR_BAD_VAULT;

    /* 3. Pass 2: validated 100% — atomically commit decrypted records into ctx */
    nv_memset(ctx->entries, 0u, sizeof(ctx->entries));
    nv_memset(ctx->arena, 0u, sizeof(ctx->arena));
    ctx->var_count = 0u;
    ctx->arena_used = 0u;

    nv_chacha_stream_init(&cs, ctx->vault_aead_key, nonce);
    nv_chacha_stream_xor(&cs, ct, prefix, sizeof(prefix));
    ctx->has_auth_key = (nv_rd_le32(prefix + 36u) != 0u);
    nv_memcpy(ctx->auth_key, prefix + 40u, 32u);
    nv_memzero(prefix, sizeof(prefix));

    pos = ASNV_PREFIX_LEN;
    for (uint32_t i = 0; i < vcnt; i++) {
        uint8_t rhdr[ASNV_REC_HDR_LEN];
        nv_chacha_stream_xor(&cs, ct + pos, rhdr, sizeof(rhdr));
        pos += sizeof(rhdr);

        hv_nvram_entry_t *e = &ctx->entries[i];
        e->in_use = true;
        nv_memcpy(e->vendor_guid, rhdr + 0u, 16u);
        e->attributes = nv_rd_le32(rhdr + 16u);
        nv_unpack_efi_time(rhdr + 20u, &e->timestamp);
        e->monotonic_count = nv_rd_le64(rhdr + 36u);
        e->pub_key_index = nv_rd_le32(rhdr + 44u);
        e->name_bytes = nv_rd_le32(rhdr + 48u);
        e->data_size = nv_rd_le32(rhdr + 52u);
        e->arena_offset = ctx->arena_used;

        uint32_t span = e->name_bytes + e->data_size;
        nv_chacha_stream_xor(&cs, ct + pos, ctx->arena + e->arena_offset, span);
        pos += span;
        ctx->arena_used += span;
        ctx->var_count++;
    }
    nv_memzero(&cs, sizeof(cs));

    ctx->vault_epoch = epoch;
    ctx->dirty = false;
    return HV_NVRAM_OK;
}

/* ============================================================================
 * Primary HVC 0xC6000040 Dispatcher
 * ============================================================================ */

int64_t hv_win_nvram_hvc(hv_win_nvram_ctx_t *ctx, uint64_t op, hv_nvram_req_t *req,
                         hv_nvram_query_t *query_out)
{
    if (!ctx || !ctx->initialized)
        return (int64_t)HV_NVRAM_ERR_INVAL;

    switch (op) {
    case HV_NVRAM_OP_QUERY:
        if (query_out) {
            nv_memset(query_out, 0u, sizeof(*query_out));
            query_out->abi_version = HV_NVRAM_ABI_VERSION;
            query_out->caps = HV_NVRAM_CAP_AUTH_STORE | HV_NVRAM_CAP_AEAD_VAULT |
                              (ctx->end_of_dxe_locked ? HV_NVRAM_CAP_END_OF_DXE : 0ULL);
            query_out->store_capacity = HV_NVRAM_STORE_CAPACITY;
            query_out->arena_used = ctx->arena_used;
            query_out->live_bytes = nv_live_bytes(ctx);
            query_out->var_count = ctx->var_count;
            query_out->vault_epoch = ctx->vault_epoch;
            query_out->end_of_dxe_locked = ctx->end_of_dxe_locked;
            query_out->dirty = ctx->dirty;
        }
        return (int64_t)HV_NVRAM_OK;

    case HV_NVRAM_OP_READ:
        return (int64_t)nv_op_read(ctx, req);

    case HV_NVRAM_OP_WRITE:
        return (int64_t)nv_op_write(ctx, req);

    case HV_NVRAM_OP_ERASE:
        return (int64_t)nv_op_erase(ctx, req);

    case HV_NVRAM_OP_COMMIT_SEAL: {
        if (!req || !req->out_data || req->out_cap == 0u)
            return (int64_t)HV_NVRAM_ERR_INVAL;
        size_t sealed_len = 0u;
        hv_nvram_status_t st =
            hv_win_nvram_vault_seal(ctx, req->out_data, req->out_cap, &sealed_len);
        if (st == HV_NVRAM_OK)
            req->out_size = (uint32_t)sealed_len;
        return (int64_t)st;
    }

    case HV_NVRAM_OP_LOCK_END_OF_DXE:
        /* One-way latch: once locked, cannot be unlocked until cold reboot */
        ctx->end_of_dxe_locked = true;
        return (int64_t)HV_NVRAM_OK;

    default:
        return (int64_t)HV_NVRAM_ERR_UNSUPPORTED;
    }
}
