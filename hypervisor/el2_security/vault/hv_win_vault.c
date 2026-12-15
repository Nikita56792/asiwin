/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_vault.c - Wave 12 Phase 1 ASIWIN_EL2_VAULT 64 MiB Raw-Partition AEAD
 * Storage Engine.
 *
 * Pure freestanding C11: zero external deps, zero heap, zero FPU, zero banned string calls.
 */

#include "hv_win_vault.h"

/* Canonical ASIWIN_EL2_VAULT GPT Type GUID: A51E1200-BA07-4F7D-8C2A-E127A0170001 */
const uint8_t HV_VAULT_GPT_TYPE_GUID[16] = {
    0x00u, 0x12u, 0x1Eu, 0xA5u,
    0x07u, 0xBAu,
    0x7Du, 0x4Fu,
    0x8Cu, 0x2Au,
    0xE1u, 0x27u, 0xA0u, 0x17u, 0x00u, 0x01u
};

/* ==========================================================================
 * Freestanding Memory, Endian & Constant-Time Helpers
 * ========================================================================== */

static void v_memset(void *dst, uint8_t val, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < len; i++) {
        p[i] = val;
    }
}

static void v_secure_zero(void *dst, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0; i < len; i++) {
        p[i] = 0u;
    }
}

static void v_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

static bool v_ct_memeq(const void *a, const void *b, size_t len)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(pa[i] ^ pb[i]);
    }
    return diff == 0u;
}

static bool v_is_all_zero(const uint8_t *buf, size_t len)
{
    uint8_t acc = 0u;
    for (size_t i = 0; i < len; i++) {
        acc |= buf[i];
    }
    return acc == 0u;
}

static uint32_t v_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t v_rd_le64(const uint8_t *p)
{
    return (uint64_t)v_rd_le32(p) | ((uint64_t)v_rd_le32(p + 4) << 32);
}

static void v_wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void v_wr_le64(uint8_t *p, uint64_t v)
{
    v_wr_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    v_wr_le32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t v_rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static void v_wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void v_wr_be64(uint8_t *p, uint64_t v)
{
    v_wr_be32(p, (uint32_t)(v >> 32));
    v_wr_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static inline uint32_t v_rotr32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t v_rotl32(uint32_t x, uint32_t n)
{
    return (x << n) | (x >> (32u - n));
}

/* ==========================================================================
 * 1. IEEE 802.3 CRC-32
 * ========================================================================== */

uint32_t hv_vault_crc32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)p[i];
        for (uint32_t b = 0; b < 8u; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

/* ==========================================================================
 * 2. FIPS 180-4 SHA-256
 * ========================================================================== */

static const uint32_t SHA256_K[64] = {
    0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u,
    0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
    0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u,
    0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
    0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu,
    0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
    0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u,
    0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
    0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u,
    0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
    0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u,
    0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
    0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u,
    0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
    0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u,
    0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u
};

static void sha256_transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    for (uint32_t i = 0; i < 16u; i++) {
        w[i] = v_rd_be32(&block[i * 4u]);
    }
    for (uint32_t i = 16u; i < 64u; i++) {
        uint32_t s0 = v_rotr32(w[i - 15u], 7u) ^ v_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = v_rotr32(w[i - 2u], 17u) ^ v_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (uint32_t i = 0; i < 64u; i++) {
        uint32_t S1 = v_rotr32(e, 6u) ^ v_rotr32(e, 11u) ^ v_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = v_rotr32(a, 2u) ^ v_rotr32(a, 13u) ^ v_rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;

    v_secure_zero(w, sizeof(w));
}

void hv_sha256_init(hv_sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6A09E667u;
    ctx->state[1] = 0xBB67AE85u;
    ctx->state[2] = 0x3C6EF372u;
    ctx->state[3] = 0xA54FF53Au;
    ctx->state[4] = 0x510E527Fu;
    ctx->state[5] = 0x9B05688Cu;
    ctx->state[6] = 0x1F83D9ABu;
    ctx->state[7] = 0x5BE0CD19u;
    ctx->total_bytes = 0ULL;
    ctx->buf_len = 0u;
    v_memset(ctx->buf, 0, sizeof(ctx->buf));
}

void hv_sha256_update(hv_sha256_ctx_t *ctx, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    ctx->total_bytes += (uint64_t)len;

    if (ctx->buf_len > 0u) {
        size_t take = 64u - ctx->buf_len;
        if (len < take) {
            v_memcpy(&ctx->buf[ctx->buf_len], p, len);
            ctx->buf_len += len;
            return;
        }
        v_memcpy(&ctx->buf[ctx->buf_len], p, take);
        sha256_transform(ctx->state, ctx->buf);
        p += take;
        len -= take;
        ctx->buf_len = 0u;
    }

    while (len >= 64u) {
        sha256_transform(ctx->state, p);
        p += 64u;
        len -= 64u;
    }

    if (len > 0u) {
        v_memcpy(ctx->buf, p, len);
        ctx->buf_len = len;
    }
}

void hv_sha256_final(hv_sha256_ctx_t *ctx, uint8_t digest[HV_VAULT_SHA256_BYTES])
{
    uint64_t total_bits = ctx->total_bytes << 3;
    ctx->buf[ctx->buf_len++] = 0x80u;

    if (ctx->buf_len > 56u) {
        v_memset(&ctx->buf[ctx->buf_len], 0, 64u - ctx->buf_len);
        sha256_transform(ctx->state, ctx->buf);
        ctx->buf_len = 0u;
    }

    v_memset(&ctx->buf[ctx->buf_len], 0, 56u - ctx->buf_len);
    v_wr_be64(&ctx->buf[56], total_bits);
    sha256_transform(ctx->state, ctx->buf);

    for (uint32_t i = 0; i < 8u; i++) {
        v_wr_be32(&digest[i * 4u], ctx->state[i]);
    }

    v_secure_zero(ctx, sizeof(*ctx));
}

void hv_sha256(const void *data, size_t len, uint8_t digest[HV_VAULT_SHA256_BYTES])
{
    hv_sha256_ctx_t ctx;
    hv_sha256_init(&ctx);
    if (len > 0u) {
        hv_sha256_update(&ctx, data, len);
    }
    hv_sha256_final(&ctx, digest);
}

/* ==========================================================================
 * 3. RFC 2104 HMAC-SHA256 & RFC 5869 HKDF-SHA256
 * ========================================================================== */

void hv_hmac_sha256(const uint8_t *key, size_t key_len,
                    const uint8_t *msg, size_t msg_len,
                    uint8_t mac[HV_VAULT_SHA256_BYTES])
{
    uint8_t k_block[64];
    uint8_t ipad[64];
    uint8_t opad[64];
    uint8_t inner_hash[HV_VAULT_SHA256_BYTES];
    hv_sha256_ctx_t sha;

    v_memset(k_block, 0, sizeof(k_block));
    if (key_len > 64u) {
        hv_sha256(key, key_len, k_block);
    } else if (key_len > 0u && key) {
        v_memcpy(k_block, key, key_len);
    }

    for (size_t i = 0; i < 64u; i++) {
        ipad[i] = (uint8_t)(k_block[i] ^ 0x36u);
        opad[i] = (uint8_t)(k_block[i] ^ 0x5Cu);
    }

    hv_sha256_init(&sha);
    hv_sha256_update(&sha, ipad, 64u);
    if (msg_len > 0u && msg) {
        hv_sha256_update(&sha, msg, msg_len);
    }
    hv_sha256_final(&sha, inner_hash);

    hv_sha256_init(&sha);
    hv_sha256_update(&sha, opad, 64u);
    hv_sha256_update(&sha, inner_hash, HV_VAULT_SHA256_BYTES);
    hv_sha256_final(&sha, mac);

    v_secure_zero(k_block, sizeof(k_block));
    v_secure_zero(ipad, sizeof(ipad));
    v_secure_zero(opad, sizeof(opad));
    v_secure_zero(inner_hash, sizeof(inner_hash));
}

void hv_hkdf_sha256_extract(const uint8_t *salt, size_t salt_len,
                            const uint8_t *ikm, size_t ikm_len,
                            uint8_t prk[HV_VAULT_SHA256_BYTES])
{
    uint8_t zero_salt[HV_VAULT_SHA256_BYTES];
    if (!salt || salt_len == 0u) {
        v_memset(zero_salt, 0, sizeof(zero_salt));
        hv_hmac_sha256(zero_salt, sizeof(zero_salt), ikm, ikm_len, prk);
    } else {
        hv_hmac_sha256(salt, salt_len, ikm, ikm_len, prk);
    }
}

bool hv_hkdf_sha256_expand(const uint8_t prk[HV_VAULT_SHA256_BYTES],
                           const uint8_t *info, size_t info_len,
                           uint8_t *okm, size_t okm_len)
{
    if (!prk || !okm || okm_len == 0u || okm_len > (255u * HV_VAULT_SHA256_BYTES)) {
        return false;
    }

    size_t n = (okm_len + HV_VAULT_SHA256_BYTES - 1u) / HV_VAULT_SHA256_BYTES;
    uint8_t t_prev[HV_VAULT_SHA256_BYTES];
    size_t t_prev_len = 0u;
    size_t out_pos = 0u;

    /* Streaming HMAC over T(i-1) || info || counter_byte */
    uint8_t k_block[64];
    uint8_t ipad[64];
    uint8_t opad[64];
    v_memset(k_block, 0, sizeof(k_block));
    v_memcpy(k_block, prk, HV_VAULT_SHA256_BYTES);
    for (size_t i = 0; i < 64u; i++) {
        ipad[i] = (uint8_t)(k_block[i] ^ 0x36u);
        opad[i] = (uint8_t)(k_block[i] ^ 0x5Cu);
    }

    for (size_t ctr = 1u; ctr <= n; ctr++) {
        hv_sha256_ctx_t sha;
        uint8_t inner[HV_VAULT_SHA256_BYTES];
        uint8_t c_byte = (uint8_t)ctr;

        hv_sha256_init(&sha);
        hv_sha256_update(&sha, ipad, 64u);
        if (t_prev_len > 0u) {
            hv_sha256_update(&sha, t_prev, t_prev_len);
        }
        if (info && info_len > 0u) {
            hv_sha256_update(&sha, info, info_len);
        }
        hv_sha256_update(&sha, &c_byte, 1u);
        hv_sha256_final(&sha, inner);

        hv_sha256_init(&sha);
        hv_sha256_update(&sha, opad, 64u);
        hv_sha256_update(&sha, inner, HV_VAULT_SHA256_BYTES);
        hv_sha256_final(&sha, t_prev);
        t_prev_len = HV_VAULT_SHA256_BYTES;

        size_t rem = okm_len - out_pos;
        size_t take = (rem < HV_VAULT_SHA256_BYTES) ? rem : HV_VAULT_SHA256_BYTES;
        v_memcpy(&okm[out_pos], t_prev, take);
        out_pos += take;

        v_secure_zero(inner, sizeof(inner));
    }

    v_secure_zero(t_prev, sizeof(t_prev));
    v_secure_zero(k_block, sizeof(k_block));
    v_secure_zero(ipad, sizeof(ipad));
    v_secure_zero(opad, sizeof(opad));
    return true;
}

bool hv_hkdf_sha256(const uint8_t *salt, size_t salt_len,
                    const uint8_t *ikm, size_t ikm_len,
                    const uint8_t *info, size_t info_len,
                    uint8_t *okm, size_t okm_len)
{
    uint8_t prk[HV_VAULT_SHA256_BYTES];
    hv_hkdf_sha256_extract(salt, salt_len, ikm, ikm_len, prk);
    bool ok = hv_hkdf_sha256_expand(prk, info, info_len, okm, okm_len);
    v_secure_zero(prk, sizeof(prk));
    return ok;
}

/* ==========================================================================
 * 4. RFC 8439 ChaCha20 & Poly1305 & AEAD_CHACHA20_POLY1305
 * ========================================================================== */

#define CHACHA_QR(a, b, c, d)                \
    do {                                     \
        (a) += (b); (d) ^= (a); (d) = v_rotl32((d), 16u); \
        (c) += (d); (b) ^= (c); (b) = v_rotl32((b), 12u); \
        (a) += (b); (d) ^= (a); (d) = v_rotl32((d), 8u);  \
        (c) += (d); (b) ^= (c); (b) = v_rotl32((b), 7u);  \
    } while (0)

void hv_chacha20_block(const uint8_t key[HV_VAULT_KEY_BYTES],
                       uint32_t counter,
                       const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                       uint8_t out[64])
{
    uint32_t st[16];
    uint32_t ws[16];

    st[0]  = 0x61707865u; /* "expa" */
    st[1]  = 0x3320646Eu; /* "nd 3" */
    st[2]  = 0x79622D32u; /* "2-by" */
    st[3]  = 0x6B206574u; /* "te k" */
    st[4]  = v_rd_le32(key + 0u);
    st[5]  = v_rd_le32(key + 4u);
    st[6]  = v_rd_le32(key + 8u);
    st[7]  = v_rd_le32(key + 12u);
    st[8]  = v_rd_le32(key + 16u);
    st[9]  = v_rd_le32(key + 20u);
    st[10] = v_rd_le32(key + 24u);
    st[11] = v_rd_le32(key + 28u);
    st[12] = counter;
    st[13] = v_rd_le32(nonce + 0u);
    st[14] = v_rd_le32(nonce + 4u);
    st[15] = v_rd_le32(nonce + 8u);

    for (uint32_t i = 0; i < 16u; i++) {
        ws[i] = st[i];
    }

    for (uint32_t r = 0; r < 10u; r++) {
        /* Column rounds */
        CHACHA_QR(ws[0], ws[4], ws[8],  ws[12]);
        CHACHA_QR(ws[1], ws[5], ws[9],  ws[13]);
        CHACHA_QR(ws[2], ws[6], ws[10], ws[14]);
        CHACHA_QR(ws[3], ws[7], ws[11], ws[15]);
        /* Diagonal rounds */
        CHACHA_QR(ws[0], ws[5], ws[10], ws[15]);
        CHACHA_QR(ws[1], ws[6], ws[11], ws[12]);
        CHACHA_QR(ws[2], ws[7], ws[8],  ws[13]);
        CHACHA_QR(ws[3], ws[4], ws[9],  ws[14]);
    }

    for (uint32_t i = 0; i < 16u; i++) {
        v_wr_le32(&out[i * 4u], ws[i] + st[i]);
    }

    v_secure_zero(st, sizeof(st));
    v_secure_zero(ws, sizeof(ws));
}

bool hv_chacha20_xor(const uint8_t key[HV_VAULT_KEY_BYTES],
                     uint32_t initial_counter,
                     const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                     const uint8_t *in,
                     uint8_t *out,
                     size_t len)
{
    if (!key || !nonce) {
        return false;
    }
    if (len == 0u) {
        return true;
    }
    if (!in || !out) {
        return false;
    }

    uint64_t num_blocks = ((uint64_t)len + 63ULL) / 64ULL;
    if ((uint64_t)initial_counter + num_blocks > 0x100000000ULL) {
        return false; /* Prevent 32-bit block counter wrap */
    }

    uint8_t ks[64];
    uint32_t ctr = initial_counter;
    size_t pos = 0u;

    while (pos < len) {
        hv_chacha20_block(key, ctr++, nonce, ks);
        size_t take = (len - pos < 64u) ? (len - pos) : 64u;
        for (size_t i = 0; i < take; i++) {
            out[pos + i] = (uint8_t)(in[pos + i] ^ ks[i]);
        }
        pos += take;
    }

    v_secure_zero(ks, sizeof(ks));
    return true;
}

/* Constant-time streaming Poly1305 (5 x 26-bit limbs mod 2^130 - 5) */
typedef struct poly1305_ctx {
    uint32_t r[5];
    uint32_t h[5];
    uint32_t pad[4];
    uint8_t  buf[16];
    size_t   buf_len;
} poly1305_ctx_t;

static void poly1305_init(poly1305_ctx_t *st, const uint8_t otk[32])
{
    uint32_t t0 = v_rd_le32(otk + 0u)  & 0x0FFFFFFFu;
    uint32_t t1 = v_rd_le32(otk + 4u)  & 0x0FFFFFFCu;
    uint32_t t2 = v_rd_le32(otk + 8u)  & 0x0FFFFFFCu;
    uint32_t t3 = v_rd_le32(otk + 12u) & 0x0FFFFFFCu;

    st->r[0] = t0 & 0x03FFFFFFu;
    st->r[1] = ((t0 >> 26) | (t1 << 6))  & 0x03FFFFFFu;
    st->r[2] = ((t1 >> 20) | (t2 << 12)) & 0x03FFFFFFu;
    st->r[3] = ((t2 >> 14) | (t3 << 18)) & 0x03FFFFFFu;
    st->r[4] = (t3 >> 8);

    st->h[0] = 0u;
    st->h[1] = 0u;
    st->h[2] = 0u;
    st->h[3] = 0u;
    st->h[4] = 0u;

    st->pad[0] = v_rd_le32(otk + 16u);
    st->pad[1] = v_rd_le32(otk + 20u);
    st->pad[2] = v_rd_le32(otk + 24u);
    st->pad[3] = v_rd_le32(otk + 28u);

    v_memset(st->buf, 0, sizeof(st->buf));
    st->buf_len = 0u;
}

static void poly1305_block(poly1305_ctx_t *st, const uint8_t blk[16], bool is_final_partial)
{
    uint32_t hibit = is_final_partial ? 0u : (1u << 24);
    uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;

    uint32_t m0 = v_rd_le32(blk + 0u);
    uint32_t m1 = v_rd_le32(blk + 4u);
    uint32_t m2 = v_rd_le32(blk + 8u);
    uint32_t m3 = v_rd_le32(blk + 12u);

    uint32_t h0 = st->h[0] + (m0 & 0x03FFFFFFu);
    uint32_t h1 = st->h[1] + (((m0 >> 26) | (m1 << 6))  & 0x03FFFFFFu);
    uint32_t h2 = st->h[2] + (((m1 >> 20) | (m2 << 12)) & 0x03FFFFFFu);
    uint32_t h3 = st->h[3] + (((m2 >> 14) | (m3 << 18)) & 0x03FFFFFFu);
    uint32_t h4 = st->h[4] + ((m3 >> 8) | hibit);

    uint64_t d0 = ((uint64_t)h0 * r0) + ((uint64_t)h1 * s4) + ((uint64_t)h2 * s3) +
                  ((uint64_t)h3 * s2) + ((uint64_t)h4 * s1);
    uint64_t d1 = ((uint64_t)h0 * r1) + ((uint64_t)h1 * r0) + ((uint64_t)h2 * s4) +
                  ((uint64_t)h3 * s3) + ((uint64_t)h4 * s2);
    uint64_t d2 = ((uint64_t)h0 * r2) + ((uint64_t)h1 * r1) + ((uint64_t)h2 * r0) +
                  ((uint64_t)h3 * s4) + ((uint64_t)h4 * s3);
    uint64_t d3 = ((uint64_t)h0 * r3) + ((uint64_t)h1 * r2) + ((uint64_t)h2 * r1) +
                  ((uint64_t)h3 * r0) + ((uint64_t)h4 * s4);
    uint64_t d4 = ((uint64_t)h0 * r4) + ((uint64_t)h1 * r3) + ((uint64_t)h2 * r2) +
                  ((uint64_t)h3 * r1) + ((uint64_t)h4 * r0);

    uint64_t c;
    c = d0 >> 26; h0 = (uint32_t)d0 & 0x03FFFFFFu;
    d1 += c; c = d1 >> 26; h1 = (uint32_t)d1 & 0x03FFFFFFu;
    d2 += c; c = d2 >> 26; h2 = (uint32_t)d2 & 0x03FFFFFFu;
    d3 += c; c = d3 >> 26; h3 = (uint32_t)d3 & 0x03FFFFFFu;
    d4 += c; c = d4 >> 26; h4 = (uint32_t)d4 & 0x03FFFFFFu;

    uint64_t h0_ext = (uint64_t)h0 + (c * 5ULL);
    c = h0_ext >> 26;
    h0 = (uint32_t)h0_ext & 0x03FFFFFFu;
    h1 += (uint32_t)c;

    st->h[0] = h0;
    st->h[1] = h1;
    st->h[2] = h2;
    st->h[3] = h3;
    st->h[4] = h4;
}

static void poly1305_update(poly1305_ctx_t *st, const uint8_t *msg, size_t len)
{
    if (len == 0u || !msg) {
        return;
    }

    if (st->buf_len > 0u) {
        size_t take = 16u - st->buf_len;
        if (len < take) {
            v_memcpy(&st->buf[st->buf_len], msg, len);
            st->buf_len += len;
            return;
        }
        v_memcpy(&st->buf[st->buf_len], msg, take);
        poly1305_block(st, st->buf, false);
        msg += take;
        len -= take;
        st->buf_len = 0u;
    }

    while (len >= 16u) {
        poly1305_block(st, msg, false);
        msg += 16u;
        len -= 16u;
    }

    if (len > 0u) {
        v_memcpy(st->buf, msg, len);
        st->buf_len = len;
    }
}

static void poly1305_final(poly1305_ctx_t *st, uint8_t tag[HV_VAULT_TAG_BYTES])
{
    if (st->buf_len > 0u) {
        uint8_t last[16];
        v_memset(last, 0, sizeof(last));
        v_memcpy(last, st->buf, st->buf_len);
        last[st->buf_len] = 0x01u;
        poly1305_block(st, last, true);
        v_secure_zero(last, sizeof(last));
    }

    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint32_t c;

    c = h1 >> 26; h1 &= 0x03FFFFFFu;
    h2 += c; c = h2 >> 26; h2 &= 0x03FFFFFFu;
    h3 += c; c = h3 >> 26; h3 &= 0x03FFFFFFu;
    h4 += c; c = h4 >> 26; h4 &= 0x03FFFFFFu;
    h0 += c * 5u; c = h0 >> 26; h0 &= 0x03FFFFFFu;
    h1 += c;

    /* Compute g = h + 5 - 2^130 to conditionally reduce mod (2^130 - 5) */
    uint32_t g0 = h0 + 5u; c = g0 >> 26; g0 &= 0x03FFFFFFu;
    uint32_t g1 = h1 + c;  c = g1 >> 26; g1 &= 0x03FFFFFFu;
    uint32_t g2 = h2 + c;  c = g2 >> 26; g2 &= 0x03FFFFFFu;
    uint32_t g3 = h3 + c;  c = g3 >> 26; g3 &= 0x03FFFFFFu;
    uint32_t g4 = (h4 + c) - (1u << 26);

    /* Constant-time select: mask == 0xFFFFFFFF if h >= 2^130 - 5, else 0 */
    uint32_t mask = (g4 >> 31) - 1u;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    /* Pack 5 x 26-bit limbs into 4 x 32-bit words */
    uint32_t f0 = (h0) | (h1 << 26);
    uint32_t f1 = (h1 >> 6) | (h2 << 20);
    uint32_t f2 = (h2 >> 12) | (h3 << 14);
    uint32_t f3 = (h3 >> 18) | (h4 << 8);

    uint64_t acc = (uint64_t)f0 + (uint64_t)st->pad[0];
    v_wr_le32(tag + 0u, (uint32_t)acc);
    acc = (uint64_t)f1 + (uint64_t)st->pad[1] + (acc >> 32);
    v_wr_le32(tag + 4u, (uint32_t)acc);
    acc = (uint64_t)f2 + (uint64_t)st->pad[2] + (acc >> 32);
    v_wr_le32(tag + 8u, (uint32_t)acc);
    acc = (uint64_t)f3 + (uint64_t)st->pad[3] + (acc >> 32);
    v_wr_le32(tag + 12u, (uint32_t)acc);

    v_secure_zero(st, sizeof(*st));
}

void hv_poly1305_mac(const uint8_t otk[32],
                     const uint8_t *msg,
                     size_t msg_len,
                     uint8_t tag[HV_VAULT_TAG_BYTES])
{
    poly1305_ctx_t st;
    poly1305_init(&st, otk);
    poly1305_update(&st, msg, msg_len);
    poly1305_final(&st, tag);
}

static void aead_compute_tag(const uint8_t key[HV_VAULT_KEY_BYTES],
                             const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *ct, size_t ct_len,
                             uint8_t tag[HV_VAULT_TAG_BYTES])
{
    uint8_t blk0[64];
    uint8_t zeros[16];
    uint8_t lens[16];
    poly1305_ctx_t p;

    v_memset(zeros, 0, sizeof(zeros));
    hv_chacha20_block(key, 0u, nonce, blk0);
    poly1305_init(&p, blk0);

    if (aad && aad_len > 0u) {
        poly1305_update(&p, aad, aad_len);
        size_t rem = aad_len & 15u;
        if (rem != 0u) {
            poly1305_update(&p, zeros, 16u - rem);
        }
    }

    if (ct && ct_len > 0u) {
        poly1305_update(&p, ct, ct_len);
        size_t rem = ct_len & 15u;
        if (rem != 0u) {
            poly1305_update(&p, zeros, 16u - rem);
        }
    }

    v_wr_le64(lens + 0u, (uint64_t)aad_len);
    v_wr_le64(lens + 8u, (uint64_t)ct_len);
    poly1305_update(&p, lens, 16u);
    poly1305_final(&p, tag);

    v_secure_zero(blk0, sizeof(blk0));
}

bool hv_chacha20_poly1305_seal(const uint8_t key[HV_VAULT_KEY_BYTES],
                               const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                               const uint8_t *aad, size_t aad_len,
                               const uint8_t *plaintext, size_t pt_len,
                               uint8_t *ciphertext,
                               uint8_t tag[HV_VAULT_TAG_BYTES])
{
    if (!key || !nonce || !tag) {
        return false;
    }
    if (pt_len > 0u && (!plaintext || !ciphertext)) {
        return false;
    }
    if (!hv_chacha20_xor(key, 1u, nonce, plaintext, ciphertext, pt_len)) {
        return false;
    }
    aead_compute_tag(key, nonce, aad, aad_len, ciphertext, pt_len, tag);
    return true;
}

bool hv_chacha20_poly1305_open(const uint8_t key[HV_VAULT_KEY_BYTES],
                               const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                               const uint8_t *aad, size_t aad_len,
                               const uint8_t *ciphertext, size_t ct_len,
                               const uint8_t tag[HV_VAULT_TAG_BYTES],
                               uint8_t *plaintext)
{
    if (!key || !nonce || !tag) {
        return false;
    }
    if (ct_len > 0u && (!ciphertext || !plaintext)) {
        return false;
    }

    uint8_t expected[HV_VAULT_TAG_BYTES];
    aead_compute_tag(key, nonce, aad, aad_len, ciphertext, ct_len, expected);
    bool match = v_ct_memeq(expected, tag, HV_VAULT_TAG_BYTES);
    v_secure_zero(expected, sizeof(expected));

    if (!match) {
        if (plaintext && ct_len > 0u) {
            v_secure_zero(plaintext, ct_len);
        }
        return false;
    }

    return hv_chacha20_xor(key, 1u, nonce, ciphertext, plaintext, ct_len);
}

/* ==========================================================================
 * 5. ASIWIN_EL2_VAULT Key Derivation, Superblock & A/B Ping-Pong Engine
 * ========================================================================== */

static int domain_to_index(hv_vault_domain_t domain)
{
    switch (domain) {
    case HV_VAULT_DOMAIN_FTPM_NV:      return 0;
    case HV_VAULT_DOMAIN_UEFI_NVRAM:   return 1;
    case HV_VAULT_DOMAIN_AB_BOOT_META: return 2;
    default:                           return -1;
    }
}

bool hv_vault_get_slot_lba(hv_vault_domain_t domain, uint32_t slot,
                           uint64_t *lba_out, uint32_t *cap_lbas_out)
{
    if (slot > 1u || !lba_out || !cap_lbas_out) {
        return false;
    }
    switch (domain) {
    case HV_VAULT_DOMAIN_FTPM_NV:
        *lba_out = (slot == 0u) ? HV_VAULT_FTPM_SLOT0_LBA : HV_VAULT_FTPM_SLOT1_LBA;
        *cap_lbas_out = HV_VAULT_FTPM_SLOT_LBAS;
        return true;
    case HV_VAULT_DOMAIN_UEFI_NVRAM:
        *lba_out = (slot == 0u) ? HV_VAULT_NVRAM_SLOT0_LBA : HV_VAULT_NVRAM_SLOT1_LBA;
        *cap_lbas_out = HV_VAULT_NVRAM_SLOT_LBAS;
        return true;
    case HV_VAULT_DOMAIN_AB_BOOT_META:
        *lba_out = (slot == 0u) ? HV_VAULT_ABMETA_SLOT0_LBA : HV_VAULT_ABMETA_SLOT1_LBA;
        *cap_lbas_out = HV_VAULT_ABMETA_SLOT_LBAS;
        return true;
    default:
        return false;
    }
}

void hv_vault_make_nonce(hv_vault_domain_t domain, uint64_t epoch,
                         uint8_t nonce[HV_VAULT_NONCE_BYTES])
{
    v_wr_le32(nonce + 0u, (uint32_t)domain);
    v_wr_le64(nonce + 4u, epoch);
}

hv_vault_status_t hv_vault_init(hv_vault_ctx_t *ctx,
                                const hv_vault_machine_id_t *machine_id,
                                const hv_vault_blk_ops_t *ops,
                                void *ops_ctx)
{
    if (!ctx || !machine_id || !ops || !ops->read_lbas || !ops->write_lbas) {
        return HV_VAULT_ERR_INVALID_ARG;
    }
    if (machine_id->serial_len > sizeof(machine_id->serial) ||
        machine_id->product_len > sizeof(machine_id->product)) {
        return HV_VAULT_ERR_INVALID_ARG;
    }

    v_secure_zero(ctx, sizeof(*ctx));
    ctx->ops = *ops;
    ctx->ops_ctx = ops_ctx;

    /* Serialize IKM = ECID || die_id || board_id || len(serial) || serial || len(product) || product */
    uint8_t ikm[8u + 8u + 4u + 4u + 32u + 4u + 32u];
    size_t pos = 0u;
    v_wr_le64(&ikm[pos], machine_id->ecid); pos += 8u;
    v_wr_le64(&ikm[pos], machine_id->die_id); pos += 8u;
    v_wr_le32(&ikm[pos], machine_id->board_id); pos += 4u;
    v_wr_le32(&ikm[pos], (uint32_t)machine_id->serial_len); pos += 4u;
    if (machine_id->serial_len > 0u) {
        v_memcpy(&ikm[pos], machine_id->serial, machine_id->serial_len);
        pos += machine_id->serial_len;
    }
    v_wr_le32(&ikm[pos], (uint32_t)machine_id->product_len); pos += 4u;
    if (machine_id->product_len > 0u) {
        v_memcpy(&ikm[pos], machine_id->product, machine_id->product_len);
        pos += machine_id->product_len;
    }

    /* HKDF-SHA256(salt="ASiW-EL2-VAULT-V1", ikm) */
    hv_hkdf_sha256_extract((const uint8_t *)HV_VAULT_HKDF_SALT, HV_VAULT_HKDF_SALT_LEN,
                           ikm, pos, ctx->master_prk);
    v_secure_zero(ikm, sizeof(ikm));

    static const uint8_t master_info[] = "ASiW-EL2-VAULT-MASTER-V1";
    static const uint8_t dom0_info[]   = "ASiW-VAULT-DOMAIN-FTPM-NV-V1";
    static const uint8_t dom1_info[]   = "ASiW-VAULT-DOMAIN-UEFI-NVRAM-V1";
    static const uint8_t dom2_info[]   = "ASiW-VAULT-DOMAIN-AB-BOOT-META-V1";

    if (!hv_hkdf_sha256_expand(ctx->master_prk, master_info, sizeof(master_info) - 1u,
                               ctx->master_key, HV_VAULT_KEY_BYTES)) {
        v_secure_zero(ctx, sizeof(*ctx));
        return HV_VAULT_ERR_CORRUPT;
    }

    /* Derive domain-separated subkeys from master_key via HKDF-Extract/Expand */
    uint8_t sub_prk[HV_VAULT_SHA256_BYTES];
    hv_hkdf_sha256_extract((const uint8_t *)HV_VAULT_HKDF_SALT, HV_VAULT_HKDF_SALT_LEN,
                           ctx->master_key, HV_VAULT_KEY_BYTES, sub_prk);

    bool ok = true;
    ok &= hv_hkdf_sha256_expand(sub_prk, dom0_info, sizeof(dom0_info) - 1u,
                                ctx->domains[0].key, HV_VAULT_KEY_BYTES);
    ok &= hv_hkdf_sha256_expand(sub_prk, dom1_info, sizeof(dom1_info) - 1u,
                                ctx->domains[1].key, HV_VAULT_KEY_BYTES);
    ok &= hv_hkdf_sha256_expand(sub_prk, dom2_info, sizeof(dom2_info) - 1u,
                                ctx->domains[2].key, HV_VAULT_KEY_BYTES);
    v_secure_zero(sub_prk, sizeof(sub_prk));

    if (!ok) {
        v_secure_zero(ctx, sizeof(*ctx));
        return HV_VAULT_ERR_CORRUPT;
    }

    hv_vault_get_slot_lba(HV_VAULT_DOMAIN_FTPM_NV, 0u,
                          &ctx->domains[0].slot_lba[0], &ctx->domains[0].slot_cap_lbas);
    hv_vault_get_slot_lba(HV_VAULT_DOMAIN_FTPM_NV, 1u,
                          &ctx->domains[0].slot_lba[1], &ctx->domains[0].slot_cap_lbas);

    hv_vault_get_slot_lba(HV_VAULT_DOMAIN_UEFI_NVRAM, 0u,
                          &ctx->domains[1].slot_lba[0], &ctx->domains[1].slot_cap_lbas);
    hv_vault_get_slot_lba(HV_VAULT_DOMAIN_UEFI_NVRAM, 1u,
                          &ctx->domains[1].slot_lba[1], &ctx->domains[1].slot_cap_lbas);

    hv_vault_get_slot_lba(HV_VAULT_DOMAIN_AB_BOOT_META, 0u,
                          &ctx->domains[2].slot_lba[0], &ctx->domains[2].slot_cap_lbas);
    hv_vault_get_slot_lba(HV_VAULT_DOMAIN_AB_BOOT_META, 1u,
                          &ctx->domains[2].slot_lba[1], &ctx->domains[2].slot_cap_lbas);

    ctx->initialized = true;
    return HV_VAULT_OK;
}

void hv_vault_wipe(hv_vault_ctx_t *ctx)
{
    if (ctx) {
        v_secure_zero(ctx, sizeof(*ctx));
    }
}

static void vault_build_superblock(uint8_t blk[HV_VAULT_LBA_SIZE], uint32_t copy_id)
{
    v_memset(blk, 0, HV_VAULT_LBA_SIZE);
    v_memcpy(blk + 0u, HV_VAULT_MAGIC_BYTES, HV_VAULT_MAGIC_LEN);
    v_wr_le32(blk + 8u, HV_VAULT_FORMAT_VERSION);
    v_wr_le32(blk + 12u, copy_id);
    v_wr_le64(blk + 16u, HV_VAULT_PARTITION_BYTES);
    v_wr_le32(blk + 24u, HV_VAULT_LBA_SIZE);
    v_wr_le32(blk + 28u, HV_VAULT_DOMAIN_COUNT);
    v_wr_le64(blk + 32u, HV_VAULT_FTPM_SLOT0_LBA);
    v_wr_le64(blk + 40u, HV_VAULT_FTPM_SLOT1_LBA);
    v_wr_le64(blk + 48u, HV_VAULT_NVRAM_SLOT0_LBA);
    v_wr_le64(blk + 56u, HV_VAULT_NVRAM_SLOT1_LBA);
    v_wr_le64(blk + 64u, HV_VAULT_ABMETA_SLOT0_LBA);
    v_wr_le64(blk + 72u, HV_VAULT_ABMETA_SLOT1_LBA);
    uint32_t crc = hv_vault_crc32(blk, 80u);
    v_wr_le32(blk + 80u, crc);
}

static bool vault_validate_superblock(const uint8_t blk[HV_VAULT_LBA_SIZE], uint32_t copy_id)
{
    if (!v_ct_memeq(blk + 0u, HV_VAULT_MAGIC_BYTES, HV_VAULT_MAGIC_LEN)) {
        return false;
    }
    if (v_rd_le32(blk + 8u) != HV_VAULT_FORMAT_VERSION) {
        return false;
    }
    if (v_rd_le32(blk + 12u) != copy_id) {
        return false;
    }
    if (v_rd_le64(blk + 16u) != HV_VAULT_PARTITION_BYTES ||
        v_rd_le32(blk + 24u) != HV_VAULT_LBA_SIZE ||
        v_rd_le32(blk + 28u) != HV_VAULT_DOMAIN_COUNT) {
        return false;
    }
    if (hv_vault_crc32(blk, 80u) != v_rd_le32(blk + 80u)) {
        return false;
    }
    return true;
}

hv_vault_status_t hv_vault_format_superblock(hv_vault_ctx_t *ctx)
{
    if (!ctx || !ctx->initialized) {
        return HV_VAULT_ERR_NOT_INIT;
    }

    uint8_t sb[HV_VAULT_LBA_SIZE];
    vault_build_superblock(sb, 0u);
    if (!ctx->ops.write_lbas(ctx->ops_ctx, HV_VAULT_SUPERBLOCK_A_LBA, 1u, sb)) {
        return HV_VAULT_ERR_IO;
    }
    if (ctx->ops.flush && !ctx->ops.flush(ctx->ops_ctx)) {
        return HV_VAULT_ERR_IO;
    }

    vault_build_superblock(sb, 1u);
    if (!ctx->ops.write_lbas(ctx->ops_ctx, HV_VAULT_SUPERBLOCK_B_LBA, 1u, sb)) {
        return HV_VAULT_ERR_IO;
    }
    if (ctx->ops.flush && !ctx->ops.flush(ctx->ops_ctx)) {
        return HV_VAULT_ERR_IO;
    }

    return HV_VAULT_OK;
}

hv_vault_status_t hv_vault_verify_superblock(hv_vault_ctx_t *ctx)
{
    if (!ctx || !ctx->initialized) {
        return HV_VAULT_ERR_NOT_INIT;
    }

    uint8_t sb[HV_VAULT_LBA_SIZE];
    if (ctx->ops.read_lbas(ctx->ops_ctx, HV_VAULT_SUPERBLOCK_A_LBA, 1u, sb) &&
        vault_validate_superblock(sb, 0u)) {
        return HV_VAULT_OK;
    }
    if (ctx->ops.read_lbas(ctx->ops_ctx, HV_VAULT_SUPERBLOCK_B_LBA, 1u, sb) &&
        vault_validate_superblock(sb, 1u)) {
        return HV_VAULT_OK;
    }
    return HV_VAULT_ERR_CORRUPT;
}

hv_vault_status_t hv_vault_set_min_epoch(hv_vault_ctx_t *ctx,
                                         hv_vault_domain_t domain,
                                         uint64_t min_epoch)
{
    if (!ctx || !ctx->initialized) {
        return HV_VAULT_ERR_NOT_INIT;
    }
    int idx = domain_to_index(domain);
    if (idx < 0) {
        return HV_VAULT_ERR_INVALID_ARG;
    }
    /* Monotonic anti-rollback floor: never permit lowering */
    if (min_epoch < ctx->domains[idx].min_known_epoch) {
        return HV_VAULT_ERR_ROLLBACK;
    }
    ctx->domains[idx].min_known_epoch = min_epoch;
    return HV_VAULT_OK;
}

hv_vault_status_t hv_vault_commit(hv_vault_ctx_t *ctx,
                                  hv_vault_domain_t domain,
                                  const uint8_t *payload,
                                  size_t payload_len,
                                  uint64_t *new_epoch_out)
{
    if (!ctx || !ctx->initialized) {
        return HV_VAULT_ERR_NOT_INIT;
    }
    int idx = domain_to_index(domain);
    if (idx < 0 || payload_len > HV_VAULT_MAX_PAYLOAD_BYTES) {
        return HV_VAULT_ERR_INVALID_ARG;
    }
    if (payload_len > 0u && !payload) {
        return HV_VAULT_ERR_INVALID_ARG;
    }

    hv_vault_domain_state_t *d = &ctx->domains[idx];

    /* Monotonic epoch strictly advances above both active_epoch and min_known_epoch */
    uint64_t base_epoch = (d->active_epoch > d->min_known_epoch) ? d->active_epoch : d->min_known_epoch;
    if (base_epoch == UINT64_MAX) {
        return HV_VAULT_ERR_EPOCH_EXHAUST;
    }
    uint64_t next_epoch = base_epoch + 1ULL;
    uint32_t target_slot = d->has_valid_slot ? (d->active_slot ^ 1u) : 0u;
    uint64_t target_lba = d->slot_lba[target_slot];

    size_t total_bytes = HV_VAULT_SLOT_HDR_BYTES + payload_len;
    uint32_t num_lbas = (uint32_t)((total_bytes + HV_VAULT_LBA_SIZE - 1u) / HV_VAULT_LBA_SIZE);
    if (num_lbas == 0u || num_lbas > d->slot_cap_lbas || num_lbas > HV_VAULT_MAX_RECORD_LBAS) {
        return HV_VAULT_ERR_INVALID_ARG;
    }

    uint8_t *rec = ctx->io_buf;
    v_memset(rec, 0, (size_t)num_lbas * HV_VAULT_LBA_SIZE);

    /* Serialize 128-byte slot header (first 48 bytes are AEAD AAD) */
    uint8_t nonce[HV_VAULT_NONCE_BYTES];
    hv_vault_make_nonce(domain, next_epoch, nonce);

    v_memcpy(rec + 0x00u, HV_VAULT_MAGIC_BYTES, HV_VAULT_MAGIC_LEN);
    v_wr_le32(rec + 0x08u, HV_VAULT_FORMAT_VERSION);
    v_wr_le32(rec + 0x0Cu, (uint32_t)domain);
    v_wr_le32(rec + 0x10u, target_slot);
    v_wr_le32(rec + 0x14u, (uint32_t)payload_len);
    v_wr_le64(rec + 0x18u, next_epoch);
    v_memcpy(rec + 0x20u, nonce, HV_VAULT_NONCE_BYTES);
    v_wr_le32(rec + 0x2Cu, 0u); /* flags */

    /* AEAD encrypt payload with header[0x00..0x2F] bound as AAD */
    uint8_t tag[HV_VAULT_TAG_BYTES];
    if (!hv_chacha20_poly1305_seal(d->key, nonce,
                                   rec, HV_VAULT_SLOT_AAD_BYTES,
                                   payload, payload_len,
                                   rec + HV_VAULT_SLOT_HDR_BYTES, tag)) {
        v_secure_zero(rec, (size_t)num_lbas * HV_VAULT_LBA_SIZE);
        return HV_VAULT_ERR_CORRUPT;
    }

    v_memcpy(rec + 0x30u, tag, HV_VAULT_TAG_BYTES);
    uint32_t hdr_crc = hv_vault_crc32(rec, 0x40u);
    v_wr_le32(rec + 0x40u, hdr_crc);

    /*
     * Atomic power-cut commit ordering:
     * 1. Write tail ciphertext LBAs (1..num_lbas-1) to INACTIVE slot and flush.
     * 2. Write header + head ciphertext LBA (0) to INACTIVE slot and flush.
     * Active slot is NEVER modified during commit.
     */
    if (num_lbas > 1u) {
        if (!ctx->ops.write_lbas(ctx->ops_ctx, target_lba + 1ULL, num_lbas - 1u,
                                 rec + HV_VAULT_LBA_SIZE)) {
            v_secure_zero(rec, (size_t)num_lbas * HV_VAULT_LBA_SIZE);
            return HV_VAULT_ERR_IO;
        }
        if (ctx->ops.flush && !ctx->ops.flush(ctx->ops_ctx)) {
            v_secure_zero(rec, (size_t)num_lbas * HV_VAULT_LBA_SIZE);
            return HV_VAULT_ERR_IO;
        }
    }

    if (!ctx->ops.write_lbas(ctx->ops_ctx, target_lba, 1u, rec)) {
        v_secure_zero(rec, (size_t)num_lbas * HV_VAULT_LBA_SIZE);
        return HV_VAULT_ERR_IO;
    }
    if (ctx->ops.flush && !ctx->ops.flush(ctx->ops_ctx)) {
        v_secure_zero(rec, (size_t)num_lbas * HV_VAULT_LBA_SIZE);
        return HV_VAULT_ERR_IO;
    }

    v_secure_zero(rec, (size_t)num_lbas * HV_VAULT_LBA_SIZE);
    v_secure_zero(tag, sizeof(tag));

    /* Advance domain state strictly AFTER durable write + flush succeed */
    d->active_slot = target_slot;
    d->active_epoch = next_epoch;
    d->min_known_epoch = next_epoch;
    d->has_valid_slot = true;
    if (new_epoch_out) {
        *new_epoch_out = next_epoch;
    }
    return HV_VAULT_OK;
}

typedef struct slot_probe_result {
    bool              empty;
    bool              valid;
    hv_vault_status_t err;
    uint64_t          epoch;
    uint32_t          payload_len;
} slot_probe_result_t;

static slot_probe_result_t vault_probe_slot(hv_vault_ctx_t *ctx,
                                            hv_vault_domain_t domain,
                                            const hv_vault_domain_state_t *d,
                                            uint32_t slot,
                                            uint8_t *pt_out)
{
    slot_probe_result_t res;
    v_memset(&res, 0, sizeof(res));
    res.err = HV_VAULT_ERR_CORRUPT;

    uint8_t *raw = ctx->io_buf;
    uint64_t base_lba = d->slot_lba[slot];

    /* Read block 0 containing the 128-byte header */
    if (!ctx->ops.read_lbas(ctx->ops_ctx, base_lba, 1u, raw)) {
        res.err = HV_VAULT_ERR_IO;
        return res;
    }

    if (v_is_all_zero(raw, HV_VAULT_LBA_SIZE)) {
        res.empty = true;
        res.err = HV_VAULT_ERR_EMPTY;
        return res;
    }

    /* Validate header magic, version, domain, slot, bounds, nonce, reserved, CRC32 */
    if (!v_ct_memeq(raw + 0x00u, HV_VAULT_MAGIC_BYTES, HV_VAULT_MAGIC_LEN)) {
        return res;
    }
    if (v_rd_le32(raw + 0x08u) != HV_VAULT_FORMAT_VERSION) {
        return res;
    }
    if (v_rd_le32(raw + 0x0Cu) != (uint32_t)domain) {
        return res;
    }
    if (v_rd_le32(raw + 0x10u) != slot) {
        return res;
    }
    uint32_t payload_len = v_rd_le32(raw + 0x14u);
    uint64_t epoch = v_rd_le64(raw + 0x18u);
    uint32_t flags = v_rd_le32(raw + 0x2Cu);
    if (payload_len > HV_VAULT_MAX_PAYLOAD_BYTES || epoch == 0ULL || flags != 0u) {
        return res;
    }

    uint8_t expected_nonce[HV_VAULT_NONCE_BYTES];
    hv_vault_make_nonce(domain, epoch, expected_nonce);
    if (!v_ct_memeq(raw + 0x20u, expected_nonce, HV_VAULT_NONCE_BYTES)) {
        return res;
    }

    if (!v_is_all_zero(raw + 0x44u, HV_VAULT_SLOT_HDR_BYTES - 0x44u)) {
        return res;
    }

    uint32_t stored_crc = v_rd_le32(raw + 0x40u);
    if (hv_vault_crc32(raw, 0x40u) != stored_crc) {
        return res;
    }

    size_t total_bytes = HV_VAULT_SLOT_HDR_BYTES + (size_t)payload_len;
    uint32_t num_lbas = (uint32_t)((total_bytes + HV_VAULT_LBA_SIZE - 1u) / HV_VAULT_LBA_SIZE);
    if (num_lbas > d->slot_cap_lbas || num_lbas > HV_VAULT_MAX_RECORD_LBAS) {
        return res;
    }

    if (num_lbas > 1u) {
        if (!ctx->ops.read_lbas(ctx->ops_ctx, base_lba + 1ULL, num_lbas - 1u,
                                raw + HV_VAULT_LBA_SIZE)) {
            res.err = HV_VAULT_ERR_IO;
            return res;
        }
    }

    /* Verify ChaCha20-Poly1305 AEAD tag & decrypt into candidate buffer */
    if (!hv_chacha20_poly1305_open(d->key, expected_nonce,
                                   raw, HV_VAULT_SLOT_AAD_BYTES,
                                   raw + HV_VAULT_SLOT_HDR_BYTES, payload_len,
                                   raw + 0x30u, pt_out)) {
        res.err = HV_VAULT_ERR_AUTH_FAILED;
        return res;
    }

    res.valid = true;
    res.err = HV_VAULT_OK;
    res.epoch = epoch;
    res.payload_len = payload_len;
    return res;
}

hv_vault_status_t hv_vault_load(hv_vault_ctx_t *ctx,
                                hv_vault_domain_t domain,
                                uint8_t *out_buf,
                                size_t out_buf_cap,
                                size_t *out_len,
                                uint64_t *out_epoch,
                                uint32_t *out_slot)
{
    if (!ctx || !ctx->initialized) {
        return HV_VAULT_ERR_NOT_INIT;
    }
    int idx = domain_to_index(domain);
    if (idx < 0 || !out_len) {
        return HV_VAULT_ERR_INVALID_ARG;
    }

    hv_vault_domain_state_t *d = &ctx->domains[idx];
    slot_probe_result_t s[2];

    s[0] = vault_probe_slot(ctx, domain, d, 0u, ctx->cand_buf[0]);
    s[1] = vault_probe_slot(ctx, domain, d, 1u, ctx->cand_buf[1]);
    v_secure_zero(ctx->io_buf, sizeof(ctx->io_buf));

    if (!s[0].valid && !s[1].valid) {
        v_secure_zero(ctx->cand_buf, sizeof(ctx->cand_buf));
        if (s[0].empty && s[1].empty && d->min_known_epoch == 0ULL) {
            return HV_VAULT_ERR_EMPTY;
        }
        if (s[0].err == HV_VAULT_ERR_AUTH_FAILED || s[1].err == HV_VAULT_ERR_AUTH_FAILED) {
            return HV_VAULT_ERR_AUTH_FAILED;
        }
        if (s[0].err == HV_VAULT_ERR_IO && s[1].err == HV_VAULT_ERR_IO) {
            return HV_VAULT_ERR_IO;
        }
        return HV_VAULT_ERR_CORRUPT;
    }

    uint32_t best = 0u;
    if (s[0].valid && s[1].valid) {
        if (s[0].epoch == s[1].epoch) {
            /* Duplicate epoch across A/B slots indicates tamper/replay */
            v_secure_zero(ctx->cand_buf, sizeof(ctx->cand_buf));
            return HV_VAULT_ERR_CORRUPT;
        }
        best = (s[1].epoch > s[0].epoch) ? 1u : 0u;
    } else {
        best = s[0].valid ? 0u : 1u;
    }

    /* Strict anti-rollback check */
    if (s[best].epoch < d->min_known_epoch) {
        v_secure_zero(ctx->cand_buf, sizeof(ctx->cand_buf));
        return HV_VAULT_ERR_ROLLBACK;
    }

    if (s[best].payload_len > out_buf_cap) {
        *out_len = s[best].payload_len;
        v_secure_zero(ctx->cand_buf, sizeof(ctx->cand_buf));
        return HV_VAULT_ERR_BUF_TOO_SMALL;
    }
    if (s[best].payload_len > 0u) {
        if (!out_buf) {
            v_secure_zero(ctx->cand_buf, sizeof(ctx->cand_buf));
            return HV_VAULT_ERR_INVALID_ARG;
        }
        v_memcpy(out_buf, ctx->cand_buf[best], s[best].payload_len);
    }

    v_secure_zero(ctx->cand_buf, sizeof(ctx->cand_buf));

    d->active_slot = best;
    d->active_epoch = s[best].epoch;
    d->min_known_epoch = s[best].epoch;
    d->has_valid_slot = true;

    *out_len = s[best].payload_len;
    if (out_epoch) {
        *out_epoch = s[best].epoch;
    }
    if (out_slot) {
        *out_slot = best;
    }
    return HV_VAULT_OK;
}
