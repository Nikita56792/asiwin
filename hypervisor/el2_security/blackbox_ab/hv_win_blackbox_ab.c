/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_blackbox_ab.c — Wave 12 Phase 3:
 *   1. 4 MiB RAMOOPS Crash-Only Blackbox (HVC 0xC6000041) with ASIBB01\0
 *      magic, IEEE 802.3 CRC32, EL2 crash regs, per-CPU PCs, 256-event trace
 *      ring, 64 KiB secret-redacted log ring, and strictly outbound-only HVC.
 *   2. Self-Contained SHA-512 & RFC 8032 Ed25519 Signature Verifier, ASISIG00
 *      (160B) Manifest & Anti-Rollback Verifier, and 3-Strike WDT A/B Slot
 *      Rollback State Machine (HVC 0xC6000042).
 *
 * Completely freestanding C11: zero heap, zero floating-point, zero libc calls.
 */

#include "hv_win_blackbox_ab.h"

/* ============================================================================
 * Freestanding Memory, Endianness & IEEE 802.3 CRC-32 Helpers
 * ============================================================================ */

static void bb_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

static void bb_memset(void *dst, uint8_t v, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++)
        d[i] = v;
}

static void bb_memzero(void *ptr, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    if (!p)
        return;
    for (size_t i = 0; i < n; i++)
        p[i] = 0u;
}

static bool bb_ct_eq(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0u;
    for (size_t i = 0; i < n; i++)
        diff |= (uint8_t)(pa[i] ^ pb[i]);
    return diff == 0u;
}

static inline uint16_t bb_rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t bb_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t bb_rd_le64(const uint8_t *p)
{
    return (uint64_t)bb_rd_le32(p) | ((uint64_t)bb_rd_le32(p + 4) << 32);
}

static inline void bb_wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t bb_rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t bb_rd_be64(const uint8_t *p)
{
    return ((uint64_t)bb_rd_be32(p) << 32) | (uint64_t)bb_rd_be32(p + 4);
}

static inline void bb_wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline void bb_wr_be64(uint8_t *p, uint64_t v)
{
    bb_wr_be32(p, (uint32_t)(v >> 32));
    bb_wr_be32(p + 4, (uint32_t)v);
}

static inline uint32_t bb_rotr32(uint32_t x, unsigned int n)
{
    return (x >> n) | (x << (32u - n));
}

static inline uint64_t bb_rotr64(uint64_t x, unsigned int n)
{
    return (x >> n) | (x << (64u - n));
}

static uint32_t bb_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (unsigned int b = 0; b < 8u; b++) {
            uint32_t mask = (uint32_t)0 - (crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint32_t bb_crc32(const uint8_t *data, size_t len)
{
    return bb_crc32_update(0u, data, len);
}

/* ============================================================================
 * Self-Contained SHA-256 (for ASISIG00 Manifest Transcript) & SHA-512 (Ed25519)
 * ============================================================================ */

static const uint32_t g_bb_sha256_k[64] = {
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
} bb_sha256_t;

static void bb_sha256_block(uint32_t st[8], const uint8_t b[64])
{
    uint32_t w[64];
    for (unsigned int i = 0; i < 16u; i++)
        w[i] = bb_rd_be32(b + i * 4u);
    for (unsigned int i = 16u; i < 64u; i++) {
        uint32_t s0 = bb_rotr32(w[i - 15u], 7u) ^ bb_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = bb_rotr32(w[i - 2u], 17u) ^ bb_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = st[0], b0 = st[1], c = st[2], d = st[3];
    uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (unsigned int i = 0; i < 64u; i++) {
        uint32_t S1 = bb_rotr32(e, 6u) ^ bb_rotr32(e, 11u) ^ bb_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + g_bb_sha256_k[i] + w[i];
        uint32_t S0 = bb_rotr32(a, 2u) ^ bb_rotr32(a, 13u) ^ bb_rotr32(a, 22u);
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
}

static void bb_sha256_init(bb_sha256_t *c)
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

static void bb_sha256_update(bb_sha256_t *c, const uint8_t *d, size_t n)
{
    if (!d || n == 0u)
        return;
    c->bits += (uint64_t)n * 8ULL;
    if (c->len > 0u) {
        size_t need = 64u - c->len;
        if (n < need) {
            bb_memcpy(c->buf + c->len, d, n);
            c->len += n;
            return;
        }
        bb_memcpy(c->buf + c->len, d, need);
        bb_sha256_block(c->st, c->buf);
        d += need;
        n -= need;
        c->len = 0u;
    }
    while (n >= 64u) {
        bb_sha256_block(c->st, d);
        d += 64u;
        n -= 64u;
    }
    if (n > 0u) {
        bb_memcpy(c->buf, d, n);
        c->len = n;
    }
}

static void bb_sha256_final(bb_sha256_t *c, uint8_t out[32])
{
    c->buf[c->len++] = 0x80u;
    if (c->len > 56u) {
        bb_memset(c->buf + c->len, 0u, 64u - c->len);
        bb_sha256_block(c->st, c->buf);
        c->len = 0u;
    }
    bb_memset(c->buf + c->len, 0u, 56u - c->len);
    bb_wr_be64(c->buf + 56u, c->bits);
    bb_sha256_block(c->st, c->buf);
    for (unsigned int i = 0; i < 8u; i++)
        bb_wr_be32(out + i * 4u, c->st[i]);
}

/* SHA-512 (FIPS 180-4) for RFC 8032 Ed25519 */
static const uint64_t g_sha512_k[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL
};

typedef struct {
    uint64_t st[8];
    uint64_t bits_lo;
    uint64_t bits_hi;
    uint8_t buf[128];
    size_t len;
} bb_sha512_t;

static void bb_sha512_block(uint64_t st[8], const uint8_t b[128])
{
    uint64_t w[80];
    for (unsigned int i = 0; i < 16u; i++)
        w[i] = bb_rd_be64(b + i * 8u);
    for (unsigned int i = 16u; i < 80u; i++) {
        uint64_t s0 = bb_rotr64(w[i - 15u], 1u) ^ bb_rotr64(w[i - 15u], 8u) ^ (w[i - 15u] >> 7);
        uint64_t s1 = bb_rotr64(w[i - 2u], 19u) ^ bb_rotr64(w[i - 2u], 61u) ^ (w[i - 2u] >> 6);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint64_t a = st[0], b0 = st[1], c = st[2], d = st[3];
    uint64_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (unsigned int i = 0; i < 80u; i++) {
        uint64_t S1 = bb_rotr64(e, 14u) ^ bb_rotr64(e, 18u) ^ bb_rotr64(e, 41u);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = h + S1 + ch + g_sha512_k[i] + w[i];
        uint64_t S0 = bb_rotr64(a, 28u) ^ bb_rotr64(a, 34u) ^ bb_rotr64(a, 39u);
        uint64_t maj = (a & b0) ^ (a & c) ^ (b0 & c);
        uint64_t t2 = S0 + maj;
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
}

static void bb_sha512_init(bb_sha512_t *c)
{
    c->st[0] = 0x6a09e667f3bcc908ULL;
    c->st[1] = 0xbb67ae8584caa73bULL;
    c->st[2] = 0x3c6ef372fe94f82bULL;
    c->st[3] = 0xa54ff53a5f1d36f1ULL;
    c->st[4] = 0x510e527fade682d1ULL;
    c->st[5] = 0x9b05688c2b3e6c1fULL;
    c->st[6] = 0x1f83d9abfb41bd6bULL;
    c->st[7] = 0x5be0cd19137e2179ULL;
    c->bits_lo = 0ULL;
    c->bits_hi = 0ULL;
    c->len = 0u;
}

static void bb_sha512_update(bb_sha512_t *c, const uint8_t *d, size_t n)
{
    if (!d || n == 0u)
        return;
    uint64_t add_lo = (uint64_t)n << 3;
    uint64_t add_hi = (uint64_t)n >> 61;
    c->bits_lo += add_lo;
    if (c->bits_lo < add_lo)
        c->bits_hi++;
    c->bits_hi += add_hi;

    if (c->len > 0u) {
        size_t need = 128u - c->len;
        if (n < need) {
            bb_memcpy(c->buf + c->len, d, n);
            c->len += n;
            return;
        }
        bb_memcpy(c->buf + c->len, d, need);
        bb_sha512_block(c->st, c->buf);
        d += need;
        n -= need;
        c->len = 0u;
    }
    while (n >= 128u) {
        bb_sha512_block(c->st, d);
        d += 128u;
        n -= 128u;
    }
    if (n > 0u) {
        bb_memcpy(c->buf, d, n);
        c->len = n;
    }
}

static void bb_sha512_final(bb_sha512_t *c, uint8_t out[64])
{
    c->buf[c->len++] = 0x80u;
    if (c->len > 112u) {
        bb_memset(c->buf + c->len, 0u, 128u - c->len);
        bb_sha512_block(c->st, c->buf);
        c->len = 0u;
    }
    bb_memset(c->buf + c->len, 0u, 112u - c->len);
    bb_wr_be64(c->buf + 112u, c->bits_hi);
    bb_wr_be64(c->buf + 120u, c->bits_lo);
    bb_sha512_block(c->st, c->buf);
    for (unsigned int i = 0; i < 8u; i++)
        bb_wr_be64(out + i * 8u, c->st[i]);
}

/* ============================================================================
 * Self-Contained RFC 8032 Ed25519 Signature Verifier (GF(2^255 - 19))
 * ============================================================================ */

typedef int64_t gf[16];

static const gf ED_GF0 = { 0 };
static const gf ED_GF1 = { 1 };
static const gf ED_D = {
    0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203
};
static const gf ED_D2 = {
    0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406
};
static const gf ED_I = {
    0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83
};
static const gf ED_BX = {
    0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169
};
static const gf ED_BY = {
    0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666
};

static const uint32_t ED_L_LIMBS[8] = {
    0x5cf5d3edu, 0x5812631au, 0xa2f79cd6u, 0x14def9deu,
    0x00000000u, 0x00000000u, 0x00000000u, 0x10000000u
};

static void gf_copy(gf o, const gf a)
{
    for (unsigned int i = 0; i < 16u; i++)
        o[i] = a[i];
}

static void gf_add(gf o, const gf a, const gf b)
{
    for (unsigned int i = 0; i < 16u; i++)
        o[i] = a[i] + b[i];
}

static void gf_sub(gf o, const gf a, const gf b)
{
    for (unsigned int i = 0; i < 16u; i++)
        o[i] = a[i] - b[i];
}

/* UB-free carry propagation (zero negative bit-shifts!) */
static void gf_carry(gf o)
{
    for (unsigned int i = 0; i < 16u; i++) {
        int64_t v = o[i];
        int64_t c = (v >= 0) ? (v >> 16) : -(((-v) + 65535LL) >> 16);
        o[i] = v - c * 65536LL;
        if (i < 15u)
            o[i + 1u] += c;
        else
            o[0] += c * 38LL;
    }
}

static void gf_mul(gf o, const gf a, const gf b)
{
    int64_t t[31];
    for (unsigned int i = 0; i < 31u; i++)
        t[i] = 0;
    for (unsigned int i = 0; i < 16u; i++) {
        for (unsigned int j = 0; j < 16u; j++)
            t[i + j] += a[i] * b[j];
    }
    for (unsigned int i = 0; i < 15u; i++)
        t[i] += 38LL * t[i + 16u];
    for (unsigned int i = 0; i < 16u; i++)
        o[i] = t[i];
    gf_carry(o);
    gf_carry(o);
}

static void gf_sqr(gf o, const gf a)
{
    gf_mul(o, a, a);
}

static void gf_pack(uint8_t o[32], const gf n)
{
    gf t, m;
    gf_copy(t, n);
    gf_carry(t);
    gf_carry(t);
    gf_carry(t);

    /* Reduce mod p = 2^255 - 19 at most twice */
    for (unsigned int j = 0; j < 2u; j++) {
        m[0] = t[0] - 0xffedLL;
        for (unsigned int i = 1u; i < 15u; i++) {
            int64_t borrow = (m[i - 1u] < 0) ? 1LL : 0LL;
            m[i - 1u] += borrow * 65536LL;
            m[i] = t[i] - 0xffffLL - borrow;
        }
        int64_t borrow14 = (m[14] < 0) ? 1LL : 0LL;
        m[14] += borrow14 * 65536LL;
        m[15] = t[15] - 0x7fffLL - borrow14;
        if (m[15] >= 0)
            gf_copy(t, m);
    }

    for (unsigned int i = 0; i < 16u; i++) {
        o[2u * i] = (uint8_t)(t[i] & 0xFFLL);
        o[2u * i + 1u] = (uint8_t)((t[i] >> 8) & 0xFFLL);
    }
}

static bool gf_neq(const gf a, const gf b)
{
    uint8_t c[32], d[32];
    gf_pack(c, a);
    gf_pack(d, b);
    return !bb_ct_eq(c, d, 32u);
}

static uint8_t gf_parity(const gf a)
{
    uint8_t d[32];
    gf_pack(d, a);
    return (uint8_t)(d[0] & 1u);
}

static void gf_inv(gf o, const gf i_in)
{
    gf c;
    gf_copy(c, i_in);
    /* a^(p-2) mod p; p-2 = 2^255 - 21 */
    for (int a = 253; a >= 0; a--) {
        gf_sqr(c, c);
        if (a != 2 && a != 4)
            gf_mul(c, c, i_in);
    }
    gf_copy(o, c);
}

static void gf_pow2523(gf o, const gf i_in)
{
    gf c;
    gf_copy(c, i_in);
    /* a^((p-5)/8) = a^(2^252 - 3) */
    for (int a = 250; a >= 0; a--) {
        gf_sqr(c, c);
        if (a != 1)
            gf_mul(c, c, i_in);
    }
    gf_copy(o, c);
}

/* Extended twisted Edwards point (X : Y : Z : T) with x=X/Z, y=Y/Z, xy=T/Z */
typedef struct {
    gf X;
    gf Y;
    gf Z;
    gf T;
} ed_pt_t;

static void ed_pt_identity(ed_pt_t *p)
{
    gf_copy(p->X, ED_GF0);
    gf_copy(p->Y, ED_GF1);
    gf_copy(p->Z, ED_GF1);
    gf_copy(p->T, ED_GF0);
}

static void ed_pt_add(ed_pt_t *p, const ed_pt_t *q)
{
    gf a, b, c, d, t, e, f, g, h;
    gf_sub(a, p->Y, p->X);
    gf_sub(t, q->Y, q->X);
    gf_mul(a, a, t);
    gf_add(b, p->X, p->Y);
    gf_add(t, q->X, q->Y);
    gf_mul(b, b, t);
    gf_mul(c, p->T, q->T);
    gf_mul(c, c, ED_D2);
    gf_mul(d, p->Z, q->Z);
    gf_add(d, d, d);
    gf_sub(e, b, a);
    gf_sub(f, d, c);
    gf_add(g, d, c);
    gf_add(h, b, a);

    gf_mul(p->X, e, f);
    gf_mul(p->Y, h, g);
    gf_mul(p->T, e, h);
    gf_mul(p->Z, f, g);
}

static void ed_pt_scalarmult(ed_pt_t *out, const ed_pt_t *base, const uint8_t s[32])
{
    ed_pt_t r, q;
    ed_pt_identity(&r);
    q = *base;

    for (unsigned int i = 0; i < 256u; i++) {
        uint8_t bit = (uint8_t)((s[i >> 3] >> (i & 7u)) & 1u);
        if (bit)
            ed_pt_add(&r, &q);
        ed_pt_t q2 = q;
        ed_pt_add(&q, &q2);
    }
    *out = r;
}

static void ed_pt_pack(uint8_t out[32], const ed_pt_t *p)
{
    gf tx, ty, zi;
    gf_inv(zi, p->Z);
    gf_mul(tx, p->X, zi);
    gf_mul(ty, p->Y, zi);
    gf_pack(out, ty);
    out[31] ^= (uint8_t)(gf_parity(tx) << 7);
}

/* Strict RFC 8032 Section 5.1.3 point decompression */
static bool ed_pt_unpack_strict(ed_pt_t *r, const uint8_t p[32])
{
    uint8_t sign = (uint8_t)(p[31] >> 7);

    /* Decode y and enforce strict canonical y < 2^255 - 19 */
    gf y;
    for (unsigned int i = 0; i < 16u; i++)
        y[i] = (int64_t)p[2u * i] + ((int64_t)p[2u * i + 1u] << 8);
    y[15] &= 0x7FFFLL;

    /* Check y < p = 2^255 - 19 */
    bool top_ones = (y[15] == 0x7FFFLL);
    for (unsigned int i = 1u; i < 15u; i++)
        top_ones = top_ones && (y[i] == 0xFFFFLL);
    if (top_ones && y[0] >= 0xFFEDLL)
        return false;

    gf num, den, den2, den4, den6, chk, t, x;
    gf_sqr(num, y);
    gf_mul(den, num, ED_D);
    gf_sub(num, num, ED_GF1);  /* u = y^2 - 1 */
    gf_add(den, den, ED_GF1);  /* v = d*y^2 + 1 */

    gf_sqr(den2, den);
    gf_sqr(den4, den2);
    gf_mul(den6, den4, den2);
    gf_mul(t, den6, num);
    gf_mul(t, t, den);         /* u * v^7 */
    gf_pow2523(t, t);          /* (u * v^7)^((p-5)/8) */
    gf_mul(t, t, num);
    gf_mul(t, t, den2);
    gf_mul(x, t, den);         /* x = u * v^3 * (u * v^7)^((p-5)/8) */

    gf_sqr(chk, x);
    gf_mul(chk, chk, den);     /* v * x^2 */
    if (gf_neq(chk, num)) {
        gf neg_num;
        gf_sub(neg_num, ED_GF0, num);
        if (gf_neq(chk, neg_num))
            return false;
        gf_mul(x, x, ED_I);
    }

    /* Check x == 0 with sign == 1 (non-canonical per RFC 8032 Sec 5.1.3) */
    uint8_t x_packed[32];
    gf_pack(x_packed, x);
    bool x_is_zero = true;
    for (unsigned int i = 0; i < 32u; i++) {
        if (x_packed[i] != 0u)
            x_is_zero = false;
    }
    if (x_is_zero && sign == 1u)
        return false;

    if ((x_packed[0] & 1u) != sign)
        gf_sub(x, ED_GF0, x);

    gf_copy(r->X, x);
    gf_copy(r->Y, y);
    gf_copy(r->Z, ED_GF1);
    gf_mul(r->T, r->X, r->Y);
    return true;
}

static bool ed_scalar_lt_l(const uint8_t s[32])
{
    uint32_t w[8];
    for (unsigned int i = 0; i < 8u; i++)
        w[i] = bb_rd_le32(s + i * 4u);
    for (int i = 7; i >= 0; i--) {
        if (w[i] < ED_L_LIMBS[i])
            return true;
        if (w[i] > ED_L_LIMBS[i])
            return false;
    }
    return false; /* equal -> not strictly less */
}

static void ed_reduce_mod_l(uint8_t out[32], const uint8_t h[64])
{
    uint32_t rem[9];
    for (unsigned int i = 0; i < 9u; i++)
        rem[i] = 0u;

    for (int byte_idx = 63; byte_idx >= 0; byte_idx--) {
        uint8_t b = h[byte_idx];
        for (int bit = 7; bit >= 0; bit--) {
            uint32_t carry = (uint32_t)((b >> bit) & 1u);
            for (unsigned int i = 0; i < 9u; i++) {
                uint32_t next_c = rem[i] >> 31;
                rem[i] = (rem[i] << 1) | carry;
                carry = next_c;
            }
            bool ge = (rem[8] != 0u);
            if (!ge) {
                ge = true;
                for (int i = 7; i >= 0; i--) {
                    if (rem[i] < ED_L_LIMBS[i]) {
                        ge = false;
                        break;
                    }
                    if (rem[i] > ED_L_LIMBS[i]) {
                        ge = true;
                        break;
                    }
                }
            }
            if (ge) {
                uint64_t borrow = 0u;
                for (unsigned int i = 0; i < 8u; i++) {
                    uint64_t diff = (uint64_t)rem[i] - (uint64_t)ED_L_LIMBS[i] - borrow;
                    rem[i] = (uint32_t)diff;
                    borrow = (diff >> 63) & 1ULL;
                }
                rem[8] -= (uint32_t)borrow;
            }
        }
    }
    for (unsigned int i = 0; i < 8u; i++)
        bb_wr_le32(out + i * 4u, rem[i]);
}

bool hv_ed25519_verify(const uint8_t pubkey[32], const uint8_t *msg, size_t msg_len,
                       const uint8_t sig[64])
{
    if (!pubkey || (!msg && msg_len > 0u) || !sig)
        return false;

    const uint8_t *R_bytes = sig;
    const uint8_t *S_bytes = sig + 32u;

    /* 1. RFC 8032 Sec 5.1.7: enforce S < L (reject malleable signatures) */
    if (!ed_scalar_lt_l(S_bytes))
        return false;

    /* 2. Decode A (pubkey) and R strictly */
    ed_pt_t A, R;
    if (!ed_pt_unpack_strict(&A, pubkey))
        return false;
    if (!ed_pt_unpack_strict(&R, R_bytes))
        return false;

    /* 3. Compute k = SHA512(R || A || M) mod L */
    bb_sha512_t sh;
    uint8_t h[64], k[32];
    bb_sha512_init(&sh);
    bb_sha512_update(&sh, R_bytes, 32u);
    bb_sha512_update(&sh, pubkey, 32u);
    if (msg_len > 0u)
        bb_sha512_update(&sh, msg, msg_len);
    bb_sha512_final(&sh, h);
    ed_reduce_mod_l(k, h);

    /* 4. Verify [S]B == R + [k]A */
    ed_pt_t B, sB, kA, rhs;
    gf_copy(B.X, ED_BX);
    gf_copy(B.Y, ED_BY);
    gf_copy(B.Z, ED_GF1);
    gf_mul(B.T, B.X, B.Y);

    ed_pt_scalarmult(&sB, &B, S_bytes);
    ed_pt_scalarmult(&kA, &A, k);
    rhs = R;
    ed_pt_add(&rhs, &kA);

    uint8_t lhs_enc[32], rhs_enc[32];
    ed_pt_pack(lhs_enc, &sB);
    ed_pt_pack(rhs_enc, &rhs);
    return bb_ct_eq(lhs_enc, rhs_enc, 32u);
}

/* ============================================================================
 * 4 MiB RAMOOPS Crash-Only Blackbox (HVC 0xC6000041 — Outbound-Only)
 * ============================================================================ */

static const uint8_t g_bb_magic[8] = { 'A', 'S', 'I', 'B', 'B', '0', '1', '\0' };

static uint32_t bb_compute_record_crc(const hv_blackbox_record_t *rec)
{
    hv_blackbox_hdr_t hdr_copy = rec->hdr;
    hdr_copy.crc32 = 0u;
    uint32_t crc = bb_crc32_update(0u, (const uint8_t *)&hdr_copy, sizeof(hdr_copy));
    crc = bb_crc32_update(crc, (const uint8_t *)rec->traces, sizeof(rec->traces));
    crc = bb_crc32_update(crc, rec->log_ring, sizeof(rec->log_ring));
    return crc;
}

static bool bb_record_is_valid_crash(const hv_blackbox_record_t *rec)
{
    if (!bb_ct_eq(rec->hdr.magic, g_bb_magic, 8u))
        return false;
    if (rec->hdr.version != HV_BLACKBOX_VERSION || rec->hdr.header_size != sizeof(hv_blackbox_hdr_t))
        return false;
    if (rec->hdr.valid_crash != 1u)
        return false;
    if (rec->hdr.trace_count > HV_BLACKBOX_TRACE_CAP || rec->hdr.log_len > HV_BLACKBOX_LOG_CAP ||
        rec->hdr.num_cpus > HV_BLACKBOX_MAX_CPUS)
        return false;
    return bb_compute_record_crc(rec) == rec->hdr.crc32;
}

static void bb_reset_region(hv_win_blackbox_ctx_t *ctx, uint64_t boot_id)
{
    bb_memzero(ctx->region, ctx->region_size);
    hv_blackbox_record_t *rec = (hv_blackbox_record_t *)ctx->region;
    bb_memcpy(rec->hdr.magic, g_bb_magic, 8u);
    rec->hdr.version = HV_BLACKBOX_VERSION;
    rec->hdr.header_size = (uint32_t)sizeof(hv_blackbox_hdr_t);
    rec->hdr.valid_crash = 0u;
    rec->hdr.boot_id = boot_id;
    rec->hdr.crc32 = bb_compute_record_crc(rec);
    ctx->has_prior_crash = false;
}

hv_bb_status_t hv_win_blackbox_attach(hv_win_blackbox_ctx_t *ctx, uint8_t *region,
                                      size_t region_size, uint64_t boot_id)
{
    if (!ctx || !region || region_size < sizeof(hv_blackbox_record_t))
        return HV_BB_ERR_INVAL;

    ctx->region = region;
    ctx->region_size = region_size;
    ctx->initialized = true;

    const hv_blackbox_record_t *rec = (const hv_blackbox_record_t *)region;
    if (bb_record_is_valid_crash(rec)) {
        /* Preserve warm-reboot crash dump until AsiWinHealthSvc reads and wipes it! */
        ctx->has_prior_crash = true;
        return HV_BB_OK;
    }

    bb_reset_region(ctx, boot_id);
    return HV_BB_OK;
}

void hv_win_blackbox_trace(hv_win_blackbox_ctx_t *ctx, uint64_t timestamp_ns, uint16_t cpu_id,
                           uint16_t event_type, uint32_t flags, uint64_t arg0, uint64_t arg1)
{
    if (!ctx || !ctx->initialized || ctx->has_prior_crash)
        return;

    hv_blackbox_record_t *rec = (hv_blackbox_record_t *)ctx->region;
    uint32_t slot = rec->hdr.trace_write_idx % HV_BLACKBOX_TRACE_CAP;
    rec->traces[slot].timestamp_ns = timestamp_ns;
    rec->traces[slot].cpu_id = cpu_id;
    rec->traces[slot].event_type = event_type;
    rec->traces[slot].flags = flags;
    rec->traces[slot].arg0 = arg0;
    rec->traces[slot].arg1 = arg1;
    rec->hdr.trace_write_idx = (slot + 1u) % HV_BLACKBOX_TRACE_CAP;
    if (rec->hdr.trace_count < HV_BLACKBOX_TRACE_CAP)
        rec->hdr.trace_count++;
}

static char bb_toupper(char c)
{
    if (c >= 'a' && c <= 'z')
        return (char)(c - ('a' - 'A'));
    return c;
}

static bool bb_is_delim(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == ';' || c == '"' ||
           c == '\'' || c == ')' || c == ']' || c == '}';
}

static const char *const g_secret_prefixes[] = {
    "EPS=",      "SPS=",      "PPS=",     "VMK=",       "PIN=",
    "PASSWORD=", "PASS=",     "SECRET=",  "SEED=",      "AUTH_KEY=",
    "AEAD_KEY=", "PRIV_KEY=", "PRIVATE=", "DRBG_K=",    "DRBG_V=",
    "TPM_PRIV=", "KEY="
};

static size_t bb_match_secret_prefix(const char *s, size_t remaining)
{
    size_t count = sizeof(g_secret_prefixes) / sizeof(g_secret_prefixes[0]);
    for (size_t k = 0; k < count; k++) {
        const char *pat = g_secret_prefixes[k];
        size_t plen = 0u;
        while (pat[plen] != '\0')
            plen++;
        if (remaining < plen)
            continue;
        bool ok = true;
        for (size_t j = 0; j < plen; j++) {
            if (bb_toupper(s[j]) != pat[j]) {
                ok = false;
                break;
            }
        }
        if (ok)
            return plen;
    }
    return 0u;
}

static void bb_log_push_byte(hv_blackbox_record_t *rec, uint8_t ch)
{
    rec->log_ring[rec->hdr.log_write_pos] = ch;
    rec->hdr.log_write_pos = (rec->hdr.log_write_pos + 1u) % HV_BLACKBOX_LOG_CAP;
    if (rec->hdr.log_len < HV_BLACKBOX_LOG_CAP)
        rec->hdr.log_len++;
}

void hv_win_blackbox_log(hv_win_blackbox_ctx_t *ctx, const char *msg, size_t len)
{
    if (!ctx || !ctx->initialized || ctx->has_prior_crash || !msg || len == 0u)
        return;

    hv_blackbox_record_t *rec = (hv_blackbox_record_t *)ctx->region;
    static const char redacted[] = "[REDACTED]";
    size_t i = 0u;

    while (i < len) {
        size_t mlen = bb_match_secret_prefix(msg + i, len - i);
        if (mlen > 0u) {
            /* Emit key label (e.g. "VMK="), then replace secret value with [REDACTED] */
            for (size_t j = 0; j < mlen; j++)
                bb_log_push_byte(rec, (uint8_t)msg[i + j]);
            i += mlen;
            while (i < len && !bb_is_delim(msg[i]))
                i++;
            for (size_t j = 0; j < sizeof(redacted) - 1u; j++)
                bb_log_push_byte(rec, (uint8_t)redacted[j]);
            rec->hdr.redactions_count++;
        } else {
            bb_log_push_byte(rec, (uint8_t)msg[i]);
            i++;
        }
    }
}

bool hv_win_blackbox_contains_secret_marker(const uint8_t *buf, size_t len)
{
    if (!buf || len == 0u)
        return false;
    static const char redacted[] = "[REDACTED]";
    const size_t rlen = sizeof(redacted) - 1u;

    for (size_t i = 0; i < len; i++) {
        size_t mlen = bb_match_secret_prefix((const char *)(buf + i), len - i);
        if (mlen > 0u) {
            size_t vpos = i + mlen;
            if (vpos + rlen > len)
                return true;
            if (!bb_ct_eq(buf + vpos, redacted, rlen))
                return true;
        }
    }
    return false;
}

hv_bb_status_t hv_win_blackbox_capture_panic(hv_win_blackbox_ctx_t *ctx, hv_panic_reason_t reason,
                                             uint64_t timestamp_ns, uint32_t crashing_cpu,
                                             uint64_t elr_el2, uint64_t esr_el2, uint64_t far_el2,
                                             uint64_t spsr_el2, uint64_t hcr_el2,
                                             uint64_t vttbr_el2, const uint64_t *cpu_pcs,
                                             uint32_t num_cpus)
{
    if (!ctx || !ctx->initialized || reason == HV_PANIC_NONE)
        return HV_BB_ERR_INVAL;

    hv_blackbox_record_t *rec = (hv_blackbox_record_t *)ctx->region;
    rec->hdr.panic_reason = (uint32_t)reason;
    rec->hdr.panic_timestamp_ns = timestamp_ns;
    rec->hdr.crashing_cpu = crashing_cpu;
    rec->hdr.elr_el2 = elr_el2;
    rec->hdr.esr_el2 = esr_el2;
    rec->hdr.far_el2 = far_el2;
    rec->hdr.spsr_el2 = spsr_el2;
    rec->hdr.hcr_el2 = hcr_el2;
    rec->hdr.vttbr_el2 = vttbr_el2;

    uint32_t copy_cpus = (num_cpus > HV_BLACKBOX_MAX_CPUS) ? HV_BLACKBOX_MAX_CPUS : num_cpus;
    rec->hdr.num_cpus = copy_cpus;
    bb_memset(rec->hdr.cpu_pc, 0u, sizeof(rec->hdr.cpu_pc));
    if (cpu_pcs && copy_cpus > 0u) {
        for (uint32_t i = 0; i < copy_cpus; i++)
            rec->hdr.cpu_pc[i] = cpu_pcs[i];
    }

    rec->hdr.valid_crash = 1u;
    rec->hdr.crc32 = bb_compute_record_crc(rec);
    ctx->has_prior_crash = true;
    return HV_BB_OK;
}

int64_t hv_win_blackbox_hvc(hv_win_blackbox_ctx_t *ctx, uint64_t op, uint8_t *out_buf,
                            size_t out_cap, size_t *out_len, hv_blackbox_query_t *query_out)
{
    if (!ctx || !ctx->initialized)
        return (int64_t)HV_BB_ERR_INVAL;

    const hv_blackbox_record_t *rec = (const hv_blackbox_record_t *)ctx->region;

    /* STRICTLY OUTBOUND-ONLY: ONLY OP_QUERY (0) and OP_READ_AND_WIPE (1) exist! */
    if (op == HV_BLACKBOX_OP_QUERY) {
        bool valid = ctx->has_prior_crash && bb_record_is_valid_crash(rec);
        if (query_out) {
            bb_memset(query_out, 0u, sizeof(*query_out));
            query_out->has_crash = valid;
            query_out->crc_valid = valid;
            if (valid) {
                query_out->panic_reason = rec->hdr.panic_reason;
                query_out->crashing_cpu = rec->hdr.crashing_cpu;
                query_out->trace_count = rec->hdr.trace_count;
                query_out->log_len = rec->hdr.log_len;
                query_out->redactions_count = rec->hdr.redactions_count;
                query_out->boot_id = rec->hdr.boot_id;
                query_out->elr_el2 = rec->hdr.elr_el2;
                query_out->esr_el2 = rec->hdr.esr_el2;
                query_out->far_el2 = rec->hdr.far_el2;
                query_out->dump_size = (uint32_t)(sizeof(hv_blackbox_hdr_t) +
                                                  (size_t)rec->hdr.trace_count *
                                                      sizeof(hv_blackbox_trace_evt_t) +
                                                  (size_t)rec->hdr.log_len);
            }
        }
        return (int64_t)HV_BB_OK;
    }

    if (op == HV_BLACKBOX_OP_READ_AND_WIPE) {
        if (!ctx->has_prior_crash)
            return (int64_t)HV_BB_ERR_NO_CRASH;
        if (!bb_record_is_valid_crash(rec)) {
            /* Corrupt crash buffer: wipe cleanly and report corruption */
            bb_reset_region(ctx, rec->hdr.boot_id + 1ULL);
            return (int64_t)HV_BB_ERR_CORRUPT;
        }

        size_t trace_bytes = (size_t)rec->hdr.trace_count * sizeof(hv_blackbox_trace_evt_t);
        size_t log_bytes = (size_t)rec->hdr.log_len;
        size_t need = sizeof(hv_blackbox_hdr_t) + trace_bytes + log_bytes;
        if (out_len)
            *out_len = need;
        if (!out_buf || out_cap < need)
            return (int64_t)HV_BB_ERR_BUF_TOO_SMALL;

        /* Copy header */
        bb_memcpy(out_buf, &rec->hdr, sizeof(hv_blackbox_hdr_t));
        size_t pos = sizeof(hv_blackbox_hdr_t);

        /* Copy chronological trace ring (oldest -> newest) */
        uint32_t tcnt = rec->hdr.trace_count;
        uint32_t tstart =
            (tcnt == HV_BLACKBOX_TRACE_CAP) ? (rec->hdr.trace_write_idx % HV_BLACKBOX_TRACE_CAP) : 0u;
        for (uint32_t i = 0; i < tcnt; i++) {
            uint32_t idx = (tstart + i) % HV_BLACKBOX_TRACE_CAP;
            bb_memcpy(out_buf + pos, &rec->traces[idx], sizeof(hv_blackbox_trace_evt_t));
            pos += sizeof(hv_blackbox_trace_evt_t);
        }

        /* Copy chronological sanitized log ring (oldest -> newest) */
        if (log_bytes > 0u) {
            uint32_t lstart = (log_bytes == HV_BLACKBOX_LOG_CAP) ? rec->hdr.log_write_pos : 0u;
            uint32_t first_chunk = HV_BLACKBOX_LOG_CAP - lstart;
            if (first_chunk > log_bytes)
                first_chunk = (uint32_t)log_bytes;
            bb_memcpy(out_buf + pos, rec->log_ring + lstart, first_chunk);
            if (first_chunk < log_bytes)
                bb_memcpy(out_buf + pos + first_chunk, rec->log_ring, log_bytes - first_chunk);
            pos += log_bytes;
        }

        /* Immediately WIPE entire 4 MiB RAMOOPS region so crash dump is read-once! */
        uint64_t next_boot = rec->hdr.boot_id + 1ULL;
        bb_reset_region(ctx, next_boot);
        return (int64_t)HV_BB_OK;
    }

    /* Zero inbound control path: reject all other opcodes */
    return (int64_t)HV_BB_ERR_UNSUPPORTED;
}

/* ============================================================================
 * ASISIG00 (160-byte) Extension Header Parser & Ed25519 Manifest Verifier
 * ============================================================================ */

static const uint8_t g_asisig_magic[8] = { 'A', 'S', 'I', 'S', 'I', 'G', '0', '0' };

hv_bb_status_t hv_win_asisig_parse(const uint8_t raw[HV_ASISIG_SIZE], hv_asisig_t *out)
{
    if (!raw || !out)
        return HV_BB_ERR_INVAL;
    if (!bb_ct_eq(raw, g_asisig_magic, 8u))
        return HV_BB_ERR_CORRUPT;

    uint16_t ver = bb_rd_le16(raw + 0x08u);
    uint16_t hsz = bb_rd_le16(raw + 0x0Au);
    uint16_t alg = bb_rd_le16(raw + 0x0Cu);
    uint8_t slot = raw[0x0Eu];
    uint8_t sstate = raw[0x0Fu];
    uint8_t bprof = raw[0x10u];
    uint8_t smax = raw[0x11u];
    uint16_t rsv0 = bb_rd_le16(raw + 0x12u);
    uint32_t ext_crc = bb_rd_le32(raw + 0x14u);

    if (ver != HV_ASISIG_VERSION || hsz != HV_ASISIG_SIZE || rsv0 != 0u)
        return HV_BB_ERR_CORRUPT;
    if (slot > HV_AB_SLOT_B || sstate > HV_AB_STATE_CONFIRMED || bprof > HV_AB_BUILD_PROD)
        return HV_BB_ERR_CORRUPT;

    uint8_t copy[HV_ASISIG_SIZE];
    bb_memcpy(copy, raw, HV_ASISIG_SIZE);
    bb_memset(copy + 0x14u, 0u, 4u);
    if (bb_crc32(copy, HV_ASISIG_SIZE) != ext_crc)
        return HV_BB_ERR_CORRUPT;

    out->version = ver;
    out->header_size = hsz;
    out->sig_alg = alg;
    out->ab_slot = slot;
    out->slot_state = sstate;
    out->build_profile = bprof;
    out->boot_strikes_max = smax;
    out->reserved0 = rsv0;
    out->ext_crc32 = ext_crc;
    out->rollback_epoch = bb_rd_le64(raw + 0x18u);
    bb_memcpy(out->signer_pubkey, raw + 0x20u, 32u);
    bb_memcpy(out->signed_manifest_sha256, raw + 0x40u, 32u);
    bb_memcpy(out->signature, raw + 0x60u, 64u);
    return HV_BB_OK;
}

hv_bb_status_t hv_win_asisig_verify(const uint8_t manifest_160[160], const uint8_t *mtp_ext_72,
                                    const uint8_t *bgrt_ext_72,
                                    const uint8_t asisig_160[HV_ASISIG_SIZE],
                                    const uint8_t trusted_pubkey[32], uint64_t min_rollback_epoch,
                                    hv_asisig_t *parsed_out)
{
    if (!manifest_160 || !asisig_160 || !trusted_pubkey)
        return HV_BB_ERR_INVAL;

    hv_asisig_t sig;
    hv_bb_status_t pst = hv_win_asisig_parse(asisig_160, &sig);
    if (pst != HV_BB_OK)
        return pst;

    if (sig.sig_alg != HV_ASISIG_ALG_ED25519)
        return HV_BB_ERR_BAD_SIG;

    /* Anti-rollback gate */
    if (sig.rollback_epoch < min_rollback_epoch)
        return HV_BB_ERR_ROLLBACK;

    /* Signer public key MUST match pinned trusted root key */
    if (!bb_ct_eq(sig.signer_pubkey, trusted_pubkey, 32u))
        return HV_BB_ERR_BAD_SIG;

    /* Recompute canonical signed_manifest_sha256 transcript */
    bb_sha256_t sh;
    uint8_t digest[32];
    bb_sha256_init(&sh);
    bb_sha256_update(&sh, manifest_160, 160u);
    if (mtp_ext_72)
        bb_sha256_update(&sh, mtp_ext_72, 72u);
    if (bgrt_ext_72)
        bb_sha256_update(&sh, bgrt_ext_72, 72u);
    /* ASISIG00 immutable metadata: [0x00..0x13] + rollback_epoch[0x18..0x1F] + pubkey[0x20..0x3F] */
    bb_sha256_update(&sh, asisig_160, 0x14u);
    bb_sha256_update(&sh, asisig_160 + 0x18u, 8u + 32u);
    bb_sha256_final(&sh, digest);

    if (!bb_ct_eq(digest, sig.signed_manifest_sha256, 32u))
        return HV_BB_ERR_BAD_SIG;

    /* Verify RFC 8032 Ed25519 signature over domain "ASIBOOT0-SIG-V1" || digest */
    uint8_t dom_msg[HV_ASISIG_DOMAIN_LEN + 32u];
    bb_memcpy(dom_msg, HV_ASISIG_DOMAIN, HV_ASISIG_DOMAIN_LEN);
    bb_memcpy(dom_msg + HV_ASISIG_DOMAIN_LEN, digest, 32u);

    if (!hv_ed25519_verify(trusted_pubkey, dom_msg, sizeof(dom_msg), sig.signature))
        return HV_BB_ERR_BAD_SIG;

    if (parsed_out)
        *parsed_out = sig;
    return HV_BB_OK;
}

/* ============================================================================
 * 3-Strike WDT A/B Slot Selector & HVC 0xC6000042 BOOT_HEALTHY Handler
 * ============================================================================ */

static const uint8_t g_ab_magic[8] = { 'A', 'S', 'I', 'A', 'B', '0', '1', '\0' };

static uint32_t ab_compute_crc(const hv_win_ab_state_t *st)
{
    hv_win_ab_state_t copy = *st;
    copy.crc32 = 0u;
    return bb_crc32((const uint8_t *)&copy, sizeof(copy));
}

static void ab_seal_crc(hv_win_ab_state_t *st)
{
    st->crc32 = ab_compute_crc(st);
}

void hv_win_ab_init(hv_win_ab_state_t *st, uint64_t initial_epoch)
{
    if (!st)
        return;
    bb_memset(st, 0u, sizeof(*st));
    bb_memcpy(st->magic, g_ab_magic, 8u);
    st->version = 1u;
    st->active_slot = HV_AB_SLOT_A;
    st->max_strikes = HV_AB_DEFAULT_MAX_STRIKES;
    st->trial_strikes = 0u;
    st->wdt_armed = 0u;
    st->last_rollback_occurred = 0u;
    st->slot_state[HV_AB_SLOT_A] = HV_AB_STATE_CONFIRMED;
    st->slot_state[HV_AB_SLOT_B] = HV_AB_STATE_INACTIVE;
    st->slot_epoch[HV_AB_SLOT_A] = initial_epoch;
    st->slot_epoch[HV_AB_SLOT_B] = 0ULL;
    st->min_rollback_epoch = initial_epoch;
    st->wdt_timeout_sec = HV_AB_DEFAULT_WDT_SEC;
    st->wdt_elapsed_sec = 0u;
    ab_seal_crc(st);
}

bool hv_win_ab_validate(const hv_win_ab_state_t *st)
{
    if (!st)
        return false;
    if (!bb_ct_eq(st->magic, g_ab_magic, 8u) || st->version != 1u)
        return false;
    if (st->active_slot > HV_AB_SLOT_B || st->max_strikes == 0u)
        return false;
    return ab_compute_crc(st) == st->crc32;
}

hv_bb_status_t hv_win_ab_stage_update(hv_win_ab_state_t *st, uint8_t target_slot,
                                      uint64_t new_epoch)
{
    if (!hv_win_ab_validate(st) || target_slot > HV_AB_SLOT_B)
        return HV_BB_ERR_INVAL;
    if (target_slot == st->active_slot)
        return HV_BB_ERR_DENIED; /* Never overwrite currently active confirmed slot */
    if (new_epoch < st->min_rollback_epoch)
        return HV_BB_ERR_ROLLBACK;

    st->slot_state[target_slot] = HV_AB_STATE_TRIAL;
    st->slot_epoch[target_slot] = new_epoch;
    st->active_slot = target_slot;
    st->trial_strikes = 0u;
    st->last_rollback_occurred = 0u;
    ab_seal_crc(st);
    return HV_BB_OK;
}

hv_bb_status_t hv_win_ab_select_boot_slot(hv_win_ab_state_t *st, uint8_t *selected_slot_out)
{
    if (!hv_win_ab_validate(st) || !selected_slot_out)
        return HV_BB_ERR_INVAL;

    uint8_t cur = st->active_slot;
    uint8_t other = (uint8_t)(cur ^ 1u);

    if (st->slot_state[cur] == HV_AB_STATE_TRIAL) {
        if (st->trial_strikes >= st->max_strikes) {
            /* 3-STRIKE AUTOMATIC FALLBACK: demote broken trial slot -> restore confirmed slot */
            if (st->slot_state[other] != HV_AB_STATE_CONFIRMED &&
                st->slot_state[other] != HV_AB_STATE_ACTIVE)
                return HV_BB_ERR_NO_FALLBACK;

            st->slot_state[cur] = HV_AB_STATE_INACTIVE;
            st->active_slot = other;
            st->trial_strikes = 0u;
            st->last_rollback_occurred = 1u;
            st->total_rollbacks++;
            cur = other;
        } else {
            st->trial_strikes++;
        }
    }

    st->wdt_armed = 1u;
    st->wdt_elapsed_sec = 0u;
    st->total_boots++;
    ab_seal_crc(st);

    *selected_slot_out = cur;
    return HV_BB_OK;
}

bool hv_win_ab_wdt_tick(hv_win_ab_state_t *st, uint32_t delta_sec)
{
    if (!hv_win_ab_validate(st) || !st->wdt_armed)
        return false;
    if (st->wdt_elapsed_sec > 0xFFFFFFFFu - delta_sec)
        st->wdt_elapsed_sec = 0xFFFFFFFFu;
    else
        st->wdt_elapsed_sec += delta_sec;
    ab_seal_crc(st);
    return st->wdt_elapsed_sec >= st->wdt_timeout_sec;
}

int64_t hv_win_boot_health_hvc(hv_win_ab_state_t *st, uint64_t op,
                               hv_boot_health_status_t *status_out)
{
    if (!hv_win_ab_validate(st))
        return (int64_t)HV_BB_ERR_CORRUPT;

    if (op == HV_BOOT_HEALTH_OP_CONFIRM) {
        uint8_t cur = st->active_slot;
        st->wdt_armed = 0u;
        st->wdt_elapsed_sec = 0u;
        if (st->slot_state[cur] == HV_AB_STATE_TRIAL ||
            st->slot_state[cur] == HV_AB_STATE_ACTIVE) {
            st->slot_state[cur] = HV_AB_STATE_CONFIRMED;
            st->trial_strikes = 0u;
            if (st->slot_epoch[cur] > st->min_rollback_epoch)
                st->min_rollback_epoch = st->slot_epoch[cur];
        }
        ab_seal_crc(st);
    } else if (op != HV_BOOT_HEALTH_OP_QUERY) {
        return (int64_t)HV_BB_ERR_UNSUPPORTED;
    }

    if (status_out) {
        bb_memset(status_out, 0u, sizeof(*status_out));
        status_out->active_slot = st->active_slot;
        status_out->slot_a_state = st->slot_state[HV_AB_SLOT_A];
        status_out->slot_b_state = st->slot_state[HV_AB_SLOT_B];
        status_out->trial_strikes = st->trial_strikes;
        status_out->max_strikes = st->max_strikes;
        status_out->wdt_armed = (st->wdt_armed != 0u);
        status_out->last_rollback_occurred = (st->last_rollback_occurred != 0u);
        status_out->min_rollback_epoch = st->min_rollback_epoch;
        status_out->total_boots = st->total_boots;
        status_out->total_rollbacks = st->total_rollbacks;
    }
    return (int64_t)HV_BB_OK;
}
