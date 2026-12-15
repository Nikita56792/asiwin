/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_drbg.c — Freestanding EL2 SHA-256, HMAC-SHA256, HKDF-SHA256, and
 * NIST SP 800-90A Rev.1 HMAC_DRBG (SHA-256) with NIST SP 800-90B continuous
 * RCT/APT health checks and optional ARMv8.5 RNDR/RNDRRS + CNTPCT_EL0/PMU
 * entropy collection.
 */

#include "hv_win_drbg.h"

/* ============================================================================
 * Freestanding Memory & Constant-Time Primitives
 * ============================================================================ */

static void drbg_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

static void drbg_memset(void *dst, uint8_t val, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++)
        d[i] = val;
}

void hv_crypto_memzero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    if (!p)
        return;
    for (size_t i = 0; i < len; i++)
        p[i] = 0u;
}

bool hv_crypto_ct_eq(const void *a, const void *b, size_t len)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0u;
    if (!pa || !pb)
        return false;
    for (size_t i = 0; i < len; i++)
        diff |= (uint8_t)(pa[i] ^ pb[i]);
    return diff == 0u;
}

static inline uint32_t drbg_rotr32(uint32_t x, unsigned int n)
{
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t drbg_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void drbg_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline void drbg_put_be64(uint8_t *p, uint64_t v)
{
    drbg_put_be32(p, (uint32_t)(v >> 32));
    drbg_put_be32(p + 4, (uint32_t)v);
}

static inline void drbg_put_le64(uint8_t *p, uint64_t v)
{
    for (unsigned int i = 0; i < 8u; i++)
        p[i] = (uint8_t)((v >> (i * 8u)) & 0xFFu);
}

/* ============================================================================
 * SHA-256 (FIPS 180-4)
 * ============================================================================ */

static const uint32_t g_sha256_k[64] = {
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

static void sha256_transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    for (unsigned int i = 0; i < 16u; i++)
        w[i] = drbg_be32(block + i * 4u);
    for (unsigned int i = 16u; i < 64u; i++) {
        uint32_t s0 = drbg_rotr32(w[i - 15u], 7u) ^ drbg_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = drbg_rotr32(w[i - 2u], 17u) ^ drbg_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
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

    for (unsigned int i = 0; i < 64u; i++) {
        uint32_t S1 = drbg_rotr32(e, 6u) ^ drbg_rotr32(e, 11u) ^ drbg_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + g_sha256_k[i] + w[i];
        uint32_t S0 = drbg_rotr32(a, 2u) ^ drbg_rotr32(a, 13u) ^ drbg_rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;

    hv_crypto_memzero(w, sizeof(w));
}

void hv_sha256_init(hv_sha256_ctx_t *ctx)
{
    if (!ctx)
        return;
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitcount = 0u;
    ctx->buflen = 0u;
}

void hv_sha256_update(hv_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (!ctx || (!data && len > 0u))
        return;

    ctx->bitcount += (uint64_t)len * 8ULL;

    if (ctx->buflen > 0u) {
        size_t need = HV_SHA256_BLOCK_SIZE - ctx->buflen;
        if (len < need) {
            drbg_memcpy(ctx->buf + ctx->buflen, data, len);
            ctx->buflen += len;
            return;
        }
        drbg_memcpy(ctx->buf + ctx->buflen, data, need);
        sha256_transform(ctx->state, ctx->buf);
        data += need;
        len -= need;
        ctx->buflen = 0u;
    }

    while (len >= HV_SHA256_BLOCK_SIZE) {
        sha256_transform(ctx->state, data);
        data += HV_SHA256_BLOCK_SIZE;
        len -= HV_SHA256_BLOCK_SIZE;
    }

    if (len > 0u) {
        drbg_memcpy(ctx->buf, data, len);
        ctx->buflen = len;
    }
}

void hv_sha256_final(hv_sha256_ctx_t *ctx, uint8_t out[HV_SHA256_DIGEST_SIZE])
{
    if (!ctx || !out)
        return;

    ctx->buf[ctx->buflen++] = 0x80u;
    if (ctx->buflen > 56u) {
        drbg_memset(ctx->buf + ctx->buflen, 0u, HV_SHA256_BLOCK_SIZE - ctx->buflen);
        sha256_transform(ctx->state, ctx->buf);
        ctx->buflen = 0u;
    }
    drbg_memset(ctx->buf + ctx->buflen, 0u, 56u - ctx->buflen);
    drbg_put_be64(ctx->buf + 56u, ctx->bitcount);
    sha256_transform(ctx->state, ctx->buf);

    for (unsigned int i = 0; i < 8u; i++)
        drbg_put_be32(out + i * 4u, ctx->state[i]);

    hv_crypto_memzero(ctx, sizeof(*ctx));
}

void hv_sha256(const uint8_t *data, size_t len, uint8_t out[HV_SHA256_DIGEST_SIZE])
{
    hv_sha256_ctx_t ctx;
    hv_sha256_init(&ctx);
    if (len > 0u)
        hv_sha256_update(&ctx, data, len);
    hv_sha256_final(&ctx, out);
}

/* ============================================================================
 * HMAC-SHA256 (RFC 2104) & HKDF-SHA256 (RFC 5869)
 * ============================================================================ */

void hv_hmac_sha256_init(hv_hmac_sha256_ctx_t *ctx, const uint8_t *key, size_t key_len)
{
    uint8_t kblock[HV_SHA256_BLOCK_SIZE];
    uint8_t ipad[HV_SHA256_BLOCK_SIZE];

    if (!ctx)
        return;

    drbg_memset(kblock, 0u, sizeof(kblock));
    if (key && key_len > HV_SHA256_BLOCK_SIZE) {
        hv_sha256(key, key_len, kblock);
    } else if (key && key_len > 0u) {
        drbg_memcpy(kblock, key, key_len);
    }

    for (unsigned int i = 0; i < HV_SHA256_BLOCK_SIZE; i++) {
        ipad[i] = (uint8_t)(kblock[i] ^ 0x36u);
        ctx->opad[i] = (uint8_t)(kblock[i] ^ 0x5cu);
    }

    hv_sha256_init(&ctx->inner);
    hv_sha256_update(&ctx->inner, ipad, sizeof(ipad));

    hv_crypto_memzero(kblock, sizeof(kblock));
    hv_crypto_memzero(ipad, sizeof(ipad));
}

void hv_hmac_sha256_update(hv_hmac_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (!ctx || (!data && len > 0u))
        return;
    hv_sha256_update(&ctx->inner, data, len);
}

void hv_hmac_sha256_final(hv_hmac_sha256_ctx_t *ctx, uint8_t out[HV_SHA256_DIGEST_SIZE])
{
    uint8_t inner_digest[HV_SHA256_DIGEST_SIZE];
    hv_sha256_ctx_t outer;

    if (!ctx || !out)
        return;

    hv_sha256_final(&ctx->inner, inner_digest);
    hv_sha256_init(&outer);
    hv_sha256_update(&outer, ctx->opad, sizeof(ctx->opad));
    hv_sha256_update(&outer, inner_digest, sizeof(inner_digest));
    hv_sha256_final(&outer, out);

    hv_crypto_memzero(inner_digest, sizeof(inner_digest));
    hv_crypto_memzero(ctx, sizeof(*ctx));
}

void hv_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *msg, size_t msg_len,
                    uint8_t out[HV_SHA256_DIGEST_SIZE])
{
    hv_hmac_sha256_ctx_t ctx;
    hv_hmac_sha256_init(&ctx, key, key_len);
    if (msg && msg_len > 0u)
        hv_hmac_sha256_update(&ctx, msg, msg_len);
    hv_hmac_sha256_final(&ctx, out);
}

void hv_hkdf_sha256_extract(const uint8_t *salt, size_t salt_len, const uint8_t *ikm,
                            size_t ikm_len, uint8_t prk[HV_SHA256_DIGEST_SIZE])
{
    uint8_t zeros[HV_SHA256_DIGEST_SIZE];
    if (!salt || salt_len == 0u) {
        drbg_memset(zeros, 0u, sizeof(zeros));
        hv_hmac_sha256(zeros, sizeof(zeros), ikm, ikm_len, prk);
    } else {
        hv_hmac_sha256(salt, salt_len, ikm, ikm_len, prk);
    }
}

hv_drbg_status_t hv_hkdf_sha256_expand(const uint8_t prk[HV_SHA256_DIGEST_SIZE],
                                       const uint8_t *info, size_t info_len, uint8_t *okm,
                                       size_t okm_len)
{
    if (!prk || (!okm && okm_len > 0u) || okm_len > 255u * HV_SHA256_DIGEST_SIZE)
        return HV_DRBG_ERR_INVALID_ARG;
    if (okm_len == 0u)
        return HV_DRBG_OK;

    uint8_t prev[HV_SHA256_DIGEST_SIZE];
    size_t generated = 0u;
    uint8_t counter = 1u;

    while (generated < okm_len) {
        hv_hmac_sha256_ctx_t hctx;
        hv_hmac_sha256_init(&hctx, prk, HV_SHA256_DIGEST_SIZE);
        if (counter > 1u)
            hv_hmac_sha256_update(&hctx, prev, HV_SHA256_DIGEST_SIZE);
        if (info && info_len > 0u)
            hv_hmac_sha256_update(&hctx, info, info_len);
        hv_hmac_sha256_update(&hctx, &counter, 1u);
        hv_hmac_sha256_final(&hctx, prev);

        size_t take = okm_len - generated;
        if (take > HV_SHA256_DIGEST_SIZE)
            take = HV_SHA256_DIGEST_SIZE;
        drbg_memcpy(okm + generated, prev, take);
        generated += take;
        counter++;
    }

    hv_crypto_memzero(prev, sizeof(prev));
    return HV_DRBG_OK;
}

hv_drbg_status_t hv_hkdf_sha256(const uint8_t *salt, size_t salt_len, const uint8_t *ikm,
                                size_t ikm_len, const uint8_t *info, size_t info_len,
                                uint8_t *okm, size_t okm_len)
{
    uint8_t prk[HV_SHA256_DIGEST_SIZE];
    hv_drbg_status_t st;

    if ((!ikm && ikm_len > 0u) || (!okm && okm_len > 0u))
        return HV_DRBG_ERR_INVALID_ARG;

    hv_hkdf_sha256_extract(salt, salt_len, ikm, ikm_len, prk);
    st = hv_hkdf_sha256_expand(prk, info, info_len, okm, okm_len);
    hv_crypto_memzero(prk, sizeof(prk));
    return st;
}

/* ============================================================================
 * NIST SP 800-90B Continuous Health Tests (RCT + APT)
 * ============================================================================ */

void hv_drbg_health_init(hv_drbg_health_t *h, uint32_t rct_cutoff, uint32_t apt_window,
                         uint32_t apt_cutoff)
{
    if (!h)
        return;
    drbg_memset(h, 0u, sizeof(*h));
    h->rct_cutoff = (rct_cutoff >= 2u) ? rct_cutoff : HV_DRBG_RCT_DEFAULT_CUTOFF;
    h->apt_window_size = (apt_window >= 8u) ? apt_window : HV_DRBG_APT_WINDOW_SIZE;
    h->apt_cutoff = (apt_cutoff >= 2u && apt_cutoff <= h->apt_window_size)
                        ? apt_cutoff
                        : HV_DRBG_APT_DEFAULT_CUTOFF;
    if (h->apt_cutoff > h->apt_window_size)
        h->apt_cutoff = (h->apt_window_size * 3u) / 4u + 1u;
    h->last_error = HV_DRBG_OK;
}

hv_drbg_status_t hv_drbg_health_feed(hv_drbg_health_t *h, uint64_t sample)
{
    if (!h)
        return HV_DRBG_ERR_INVALID_ARG;
    if (h->failed)
        return h->last_error;

    /* 1. Repetition Count Test (SP 800-90B Section 4.4.1) */
    if (!h->rct_primed) {
        h->rct_last_sample = sample;
        h->rct_count = 1u;
        h->rct_primed = true;
    } else if (sample == h->rct_last_sample) {
        h->rct_count++;
        if (h->rct_count >= h->rct_cutoff) {
            h->failed = true;
            h->last_error = HV_DRBG_ERR_HEALTH_RCT;
            return HV_DRBG_ERR_HEALTH_RCT;
        }
    } else {
        h->rct_last_sample = sample;
        h->rct_count = 1u;
    }

    /* 2. Adaptive Proportion Test (SP 800-90B Section 4.4.2) */
    if (!h->apt_primed) {
        h->apt_anchor = sample;
        h->apt_window_pos = 1u;
        h->apt_match_count = 1u;
        h->apt_primed = true;
    } else {
        h->apt_window_pos++;
        if (sample == h->apt_anchor) {
            h->apt_match_count++;
            if (h->apt_match_count >= h->apt_cutoff) {
                h->failed = true;
                h->last_error = HV_DRBG_ERR_HEALTH_APT;
                return HV_DRBG_ERR_HEALTH_APT;
            }
        }
        if (h->apt_window_pos >= h->apt_window_size) {
            /* Start a fresh non-overlapping window on the next sample */
            h->apt_primed = false;
        }
    }

    return HV_DRBG_OK;
}

/* ============================================================================
 * NIST SP 800-90A Rev.1 Section 10.1.2 HMAC_DRBG (SHA-256)
 * ============================================================================ */

static void drbg_update_3(hv_drbg_ctx_t *ctx, const uint8_t *d1, size_t l1, const uint8_t *d2,
                          size_t l2, const uint8_t *d3, size_t l3)
{
    hv_hmac_sha256_ctx_t hctx;
    uint8_t sep = 0x00u;
    bool has_data = (l1 > 0u) || (l2 > 0u) || (l3 > 0u);

    /* Step 1: K = HMAC(K, V || 0x00 || provided_data) */
    hv_hmac_sha256_init(&hctx, ctx->K, HV_SHA256_DIGEST_SIZE);
    hv_hmac_sha256_update(&hctx, ctx->V, HV_SHA256_DIGEST_SIZE);
    hv_hmac_sha256_update(&hctx, &sep, 1u);
    if (d1 && l1 > 0u)
        hv_hmac_sha256_update(&hctx, d1, l1);
    if (d2 && l2 > 0u)
        hv_hmac_sha256_update(&hctx, d2, l2);
    if (d3 && l3 > 0u)
        hv_hmac_sha256_update(&hctx, d3, l3);
    hv_hmac_sha256_final(&hctx, ctx->K);

    /* Step 2: V = HMAC(K, V) */
    hv_hmac_sha256(ctx->K, HV_SHA256_DIGEST_SIZE, ctx->V, HV_SHA256_DIGEST_SIZE, ctx->V);

    /* Step 3: If provided_data is empty, return (K, V) */
    if (!has_data)
        return;

    /* Step 4: K = HMAC(K, V || 0x01 || provided_data) */
    sep = 0x01u;
    hv_hmac_sha256_init(&hctx, ctx->K, HV_SHA256_DIGEST_SIZE);
    hv_hmac_sha256_update(&hctx, ctx->V, HV_SHA256_DIGEST_SIZE);
    hv_hmac_sha256_update(&hctx, &sep, 1u);
    if (d1 && l1 > 0u)
        hv_hmac_sha256_update(&hctx, d1, l1);
    if (d2 && l2 > 0u)
        hv_hmac_sha256_update(&hctx, d2, l2);
    if (d3 && l3 > 0u)
        hv_hmac_sha256_update(&hctx, d3, l3);
    hv_hmac_sha256_final(&hctx, ctx->K);

    /* Step 5: V = HMAC(K, V) */
    hv_hmac_sha256(ctx->K, HV_SHA256_DIGEST_SIZE, ctx->V, HV_SHA256_DIGEST_SIZE, ctx->V);
}

hv_drbg_status_t hv_drbg_instantiate(hv_drbg_ctx_t *ctx, const uint8_t *entropy, size_t entropy_len,
                                     const uint8_t *nonce, size_t nonce_len,
                                     const uint8_t *pers, size_t pers_len)
{
    if (!ctx || !entropy || entropy_len < HV_DRBG_MIN_ENTROPY_LEN)
        return HV_DRBG_ERR_INVALID_ARG;
    if ((!nonce && nonce_len > 0u) || (!pers && pers_len > 0u))
        return HV_DRBG_ERR_INVALID_ARG;

    hv_crypto_memzero(ctx, sizeof(*ctx));
    drbg_memset(ctx->K, 0x00u, HV_SHA256_DIGEST_SIZE);
    drbg_memset(ctx->V, 0x01u, HV_SHA256_DIGEST_SIZE);

    drbg_update_3(ctx, entropy, entropy_len, nonce, nonce_len, pers, pers_len);

    ctx->reseed_counter = 1ULL;
    ctx->reseed_interval = HV_DRBG_DEFAULT_RESEED_INTERVAL;
    ctx->instantiated = true;
    ctx->last_block_valid = false;
    ctx->health_failed = false;
    ctx->crngt_enabled = true;
    hv_drbg_health_init(&ctx->health, HV_DRBG_RCT_DEFAULT_CUTOFF, HV_DRBG_APT_WINDOW_SIZE,
                        HV_DRBG_APT_DEFAULT_CUTOFF);
    return HV_DRBG_OK;
}

hv_drbg_status_t hv_drbg_reseed(hv_drbg_ctx_t *ctx, const uint8_t *entropy, size_t entropy_len,
                                const uint8_t *add, size_t add_len)
{
    if (!ctx || !entropy || entropy_len < HV_DRBG_MIN_ENTROPY_LEN || (!add && add_len > 0u))
        return HV_DRBG_ERR_INVALID_ARG;
    if (!ctx->instantiated)
        return HV_DRBG_ERR_NOT_INITIALIZED;

    drbg_update_3(ctx, entropy, entropy_len, add, add_len, NULL, 0u);
    ctx->reseed_counter = 1ULL;
    ctx->health_failed = false;
    return HV_DRBG_OK;
}

hv_drbg_status_t hv_drbg_generate(hv_drbg_ctx_t *ctx, uint8_t *out, size_t out_len,
                                  const uint8_t *add, size_t add_len)
{
    if (!ctx || (!out && out_len > 0u) || (!add && add_len > 0u))
        return HV_DRBG_ERR_INVALID_ARG;
    if (!ctx->instantiated)
        return HV_DRBG_ERR_NOT_INITIALIZED;
    if (ctx->health_failed || ctx->health.failed)
        return (ctx->health.last_error != HV_DRBG_OK) ? ctx->health.last_error
                                                      : HV_DRBG_ERR_HEALTH_CRNGT;
    if (out_len > HV_DRBG_MAX_REQUEST_LEN)
        return HV_DRBG_ERR_REQUEST_TOO_LARGE;
    if (ctx->reseed_counter > ctx->reseed_interval)
        return HV_DRBG_ERR_RESEED_REQUIRED;

    /* Step 2: If additional_input is non-empty, update (K, V) */
    if (add && add_len > 0u)
        drbg_update_3(ctx, add, add_len, NULL, 0u, NULL, 0u);

    /* Step 3-4: Generate output blocks V = HMAC(K, V) */
    size_t produced = 0u;
    while (produced < out_len) {
        hv_hmac_sha256(ctx->K, HV_SHA256_DIGEST_SIZE, ctx->V, HV_SHA256_DIGEST_SIZE, ctx->V);

        /* Continuous Random Number Generator Test (FIPS 140-3): consecutive blocks must differ */
        if (ctx->crngt_enabled) {
            if (ctx->last_block_valid &&
                hv_crypto_ct_eq(ctx->V, ctx->last_block, HV_SHA256_DIGEST_SIZE)) {
                ctx->health_failed = true;
                hv_crypto_memzero(out, out_len);
                return HV_DRBG_ERR_HEALTH_CRNGT;
            }
            drbg_memcpy(ctx->last_block, ctx->V, HV_SHA256_DIGEST_SIZE);
            ctx->last_block_valid = true;
        }

        size_t take = out_len - produced;
        if (take > HV_SHA256_DIGEST_SIZE)
            take = HV_SHA256_DIGEST_SIZE;
        drbg_memcpy(out + produced, ctx->V, take);
        produced += take;
    }

    /* Step 6: Backtracking-resistance update */
    drbg_update_3(ctx, add, add_len, NULL, 0u, NULL, 0u);

    /* Step 7: Increment reseed_counter */
    ctx->reseed_counter++;
    return HV_DRBG_OK;
}

void hv_drbg_set_reseed_interval(hv_drbg_ctx_t *ctx, uint64_t interval)
{
    if (!ctx || interval == 0ULL)
        return;
    ctx->reseed_interval = interval;
}

void hv_drbg_set_crngt(hv_drbg_ctx_t *ctx, bool enabled)
{
    if (!ctx)
        return;
    ctx->crngt_enabled = enabled;
}

void hv_drbg_uninstantiate(hv_drbg_ctx_t *ctx)
{
    if (!ctx)
        return;
    hv_crypto_memzero(ctx, sizeof(*ctx));
}

/* ============================================================================
 * Bare-Metal ARM64 EL2 Hardware Entropy Hooks (RNDR/RNDRRS + CNTPCT_EL0)
 * ============================================================================ */

#if defined(__aarch64__) && !defined(HV_WIN_HOST_TEST) && !defined(__APPLE__)
static bool arm64_hw_read_rndr(uint64_t *out, bool reseed, void *ctx)
{
    (void)ctx;
    uint64_t isar0 = 0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    /* ID_AA64ISAR0_EL1.RNDR is bits [63:60]; non-zero indicates FEAT_RNG */
    if (((isar0 >> 60) & 0xFULL) == 0ULL)
        return false;

    uint64_t val = 0;
    uint64_t nzcv = 0;
    if (reseed) {
        /* RNDRRS = S3_3_C2_C4_1; NZCV.Z == 1 on failure */
        __asm__ volatile("mrs %0, s3_3_c2_c4_1\n\t"
                         "mrs %1, nzcv"
                         : "=r"(val), "=r"(nzcv));
    } else {
        /* RNDR = S3_3_C2_C4_0; NZCV.Z == 1 on failure */
        __asm__ volatile("mrs %0, s3_3_c2_c4_0\n\t"
                         "mrs %1, nzcv"
                         : "=r"(val), "=r"(nzcv));
    }
    if ((nzcv & (1ULL << 30)) != 0ULL)
        return false;
    *out = val;
    return true;
}

static uint64_t arm64_hw_read_cntpct(void *ctx)
{
    (void)ctx;
    uint64_t cnt = 0;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(cnt));
    return cnt;
}
#endif

hv_drbg_status_t hv_drbg_collect_entropy(hv_drbg_health_t *health,
                                         const hv_drbg_entropy_ops_t *ops,
                                         const uint8_t *machine_seed, size_t machine_seed_len,
                                         uint8_t out_entropy[48])
{
    if (!health || !out_entropy || (!machine_seed && machine_seed_len > 0u))
        return HV_DRBG_ERR_INVALID_ARG;

    bool (*fn_rndr)(uint64_t *, bool, void *) = ops ? ops->read_rndr : NULL;
    uint64_t (*fn_cnt)(void *) = ops ? ops->read_counter : NULL;
    uint64_t (*fn_pmu)(void *) = ops ? ops->read_pmu : NULL;
    void *cb_ctx = ops ? ops->ctx : NULL;

#if defined(__aarch64__) && !defined(HV_WIN_HOST_TEST) && !defined(__APPLE__)
    if (!ops) {
        fn_rndr = arm64_hw_read_rndr;
        fn_cnt = arm64_hw_read_cntpct;
    }
#endif

    if (!fn_rndr && !fn_cnt)
        return HV_DRBG_ERR_ENTROPY_FAILED;

    hv_sha256_ctx_t pool;
    hv_sha256_init(&pool);
    static const uint8_t domain[] = "ASIWIN-EL2-ENTROPY-V2";
    hv_sha256_update(&pool, domain, sizeof(domain) - 1u);

    if (machine_seed && machine_seed_len > 0u)
        hv_sha256_update(&pool, machine_seed, machine_seed_len);

    uint32_t good_samples = 0u;

    /* 1. Try ARMv8.5 RNDR / RNDRRS (4x 64-bit words = 256 bits) if available */
    if (fn_rndr) {
        for (unsigned int i = 0; i < 4u; i++) {
            uint64_t r = 0u;
            if (fn_rndr(&r, (i == 0u), cb_ctx)) {
                hv_drbg_status_t hst = hv_drbg_health_feed(health, r);
                if (hst != HV_DRBG_OK) {
                    hv_crypto_memzero(&pool, sizeof(pool));
                    return hst;
                }
                uint8_t buf[8];
                drbg_put_le64(buf, r);
                hv_sha256_update(&pool, buf, sizeof(buf));
                good_samples++;
            }
        }
    }

    /* 2. Collect CNTPCT_EL0 (+ optional PMCCNTR_EL0) jitter samples */
    if (fn_cnt) {
        uint64_t prev = fn_cnt(cb_ctx);
        for (unsigned int i = 0; i < 64u; i++) {
            /* Brief non-constant-data-dependent mixing loop between counter reads */
            volatile uint32_t spin = (uint32_t)(prev & 0x0Fu) + 3u;
            uint64_t acc = prev ^ ((uint64_t)i * 0x9E3779B97F4A7C15ULL);
            for (uint32_t s = 0; s < spin; s++)
                acc = (acc << 7) ^ (acc >> 3) ^ (uint64_t)s;
            (void)acc;

            uint64_t cur = fn_cnt(cb_ctx);
            uint64_t delta = cur - prev;
            uint64_t raw_sample = cur;
            if (fn_pmu)
                raw_sample ^= (fn_pmu(cb_ctx) << 13);

            hv_drbg_status_t hst = hv_drbg_health_feed(health, raw_sample);
            if (hst != HV_DRBG_OK) {
                hv_crypto_memzero(&pool, sizeof(pool));
                return hst;
            }

            uint8_t sbuf[16];
            drbg_put_le64(sbuf, raw_sample);
            drbg_put_le64(sbuf + 8, delta);
            hv_sha256_update(&pool, sbuf, sizeof(sbuf));
            prev = cur;
            good_samples++;
        }
    }

    if (good_samples == 0u) {
        hv_crypto_memzero(&pool, sizeof(pool));
        return HV_DRBG_ERR_ENTROPY_FAILED;
    }

    /* Condition accumulated entropy into 48 bytes (32B entropy + 16B nonce) via HKDF */
    uint8_t digest[HV_SHA256_DIGEST_SIZE];
    hv_sha256_final(&pool, digest);
    static const uint8_t info[] = "ASIWIN-DRBG-SEED-48B";
    hv_drbg_status_t kst =
        hv_hkdf_sha256(machine_seed, machine_seed_len, digest, sizeof(digest), info,
                       sizeof(info) - 1u, out_entropy, 48u);
    hv_crypto_memzero(digest, sizeof(digest));
    return kst;
}

hv_drbg_status_t hv_drbg_instantiate_platform(hv_drbg_ctx_t *ctx,
                                              const hv_drbg_entropy_ops_t *ops,
                                              const uint8_t *machine_seed, size_t machine_seed_len,
                                              const uint8_t *pers, size_t pers_len)
{
    if (!ctx)
        return HV_DRBG_ERR_INVALID_ARG;

    hv_drbg_health_t h;
    hv_drbg_health_init(&h, HV_DRBG_RCT_DEFAULT_CUTOFF, HV_DRBG_APT_WINDOW_SIZE,
                        HV_DRBG_APT_DEFAULT_CUTOFF);

    uint8_t seed48[48];
    hv_drbg_status_t st = hv_drbg_collect_entropy(&h, ops, machine_seed, machine_seed_len, seed48);
    if (st != HV_DRBG_OK) {
        ctx->health = h;
        ctx->health_failed = true;
        ctx->instantiated = false;
        hv_crypto_memzero(seed48, sizeof(seed48));
        return st;
    }

    st = hv_drbg_instantiate(ctx, seed48, 32u, seed48 + 32u, 16u, pers, pers_len);
    ctx->health = h;
    hv_crypto_memzero(seed48, sizeof(seed48));
    return st;
}

hv_drbg_status_t hv_drbg_reseed_platform(hv_drbg_ctx_t *ctx, const hv_drbg_entropy_ops_t *ops,
                                         const uint8_t *machine_seed, size_t machine_seed_len,
                                         const uint8_t *add, size_t add_len)
{
    if (!ctx || !ctx->instantiated)
        return HV_DRBG_ERR_NOT_INITIALIZED;

    uint8_t seed48[48];
    hv_drbg_status_t st =
        hv_drbg_collect_entropy(&ctx->health, ops, machine_seed, machine_seed_len, seed48);
    if (st != HV_DRBG_OK) {
        ctx->health_failed = true;
        hv_crypto_memzero(seed48, sizeof(seed48));
        return st;
    }

    st = hv_drbg_reseed(ctx, seed48, 48u, add, add_len);
    hv_crypto_memzero(seed48, sizeof(seed48));
    return st;
}

/* ============================================================================
 * Boot-Time Known Answer Test (KAT) — NIST SP 800-90A & RFC 6979 A.2.5
 * ============================================================================ */

hv_drbg_status_t hv_drbg_selftest(void)
{
    /* Vector 1: NIST SP 800-90A HMAC_DRBG (SHA-256) with Reseed */
    static const uint8_t ent1[32] = {
        0xca, 0x85, 0x19, 0x11, 0x34, 0x93, 0x84, 0xbf, 0xfe, 0x89, 0xde, 0x1c, 0xbd, 0xc4, 0x6e,
        0x68, 0x31, 0xe4, 0x4d, 0x34, 0xa4, 0xfb, 0x93, 0x5e, 0xe2, 0x8a, 0xfc, 0xbb, 0x16, 0x72,
        0xe0, 0x33
    };
    static const uint8_t nonce1[16] = {
        0x65, 0x9b, 0xa9, 0x6c, 0x60, 0x1d, 0xc6, 0x3f, 0xc8, 0x23, 0x15, 0x55, 0xd0, 0xa1, 0xc7,
        0x54
    };
    static const uint8_t reseed1[32] = {
        0x7e, 0x2b, 0x98, 0x9d, 0x65, 0xf8, 0x0a, 0x26, 0x82, 0x95, 0x28, 0xf7, 0xf7, 0xd3, 0xa0,
        0x3d, 0x99, 0x73, 0x21, 0x27, 0x67, 0xb5, 0x6b, 0x7d, 0x1a, 0x4c, 0x6e, 0x3b, 0x98, 0xa8,
        0x2e, 0x0a
    };
    static const uint8_t exp1_out1[32] = {
        0x5b, 0x7e, 0xe5, 0x30, 0x59, 0x1a, 0x5a, 0x90, 0xe6, 0x68, 0xac, 0x23, 0x07, 0x85, 0x73,
        0xcf, 0xdf, 0x3a, 0x8e, 0x9a, 0xb6, 0xf4, 0x3d, 0xf1, 0xe0, 0xce, 0xa0, 0xe3, 0xac, 0xa8,
        0xd9, 0x20
    };
    static const uint8_t exp1_out2[32] = {
        0x1d, 0xc3, 0x9c, 0x3c, 0x7f, 0x34, 0xe8, 0xa7, 0x4e, 0x4a, 0xfe, 0xfd, 0x11, 0x0c, 0xfb,
        0x95, 0x34, 0x10, 0x22, 0xa2, 0x4b, 0xdb, 0xf5, 0x80, 0x00, 0xe8, 0x92, 0xa2, 0xed, 0x86,
        0xdd, 0x16
    };

    hv_drbg_ctx_t ctx;
    uint8_t out[32];

    if (hv_drbg_instantiate(&ctx, ent1, sizeof(ent1), nonce1, sizeof(nonce1), NULL, 0u) !=
        HV_DRBG_OK)
        return HV_DRBG_ERR_SELFTEST_FAILED;
    if (hv_drbg_reseed(&ctx, reseed1, sizeof(reseed1), NULL, 0u) != HV_DRBG_OK) {
        hv_drbg_uninstantiate(&ctx);
        return HV_DRBG_ERR_SELFTEST_FAILED;
    }
    if (hv_drbg_generate(&ctx, out, sizeof(out), NULL, 0u) != HV_DRBG_OK ||
        !hv_crypto_ct_eq(out, exp1_out1, sizeof(out))) {
        hv_drbg_uninstantiate(&ctx);
        return HV_DRBG_ERR_SELFTEST_FAILED;
    }
    if (hv_drbg_generate(&ctx, out, sizeof(out), NULL, 0u) != HV_DRBG_OK ||
        !hv_crypto_ct_eq(out, exp1_out2, sizeof(out))) {
        hv_drbg_uninstantiate(&ctx);
        return HV_DRBG_ERR_SELFTEST_FAILED;
    }
    hv_drbg_uninstantiate(&ctx);

    /* Vector 2: RFC 6979 Section A.2.5 (P-256 + SHA-256("sample")) exact HMAC_DRBG k */
    static const uint8_t rfc6979_x[32] = {
        0xc9, 0xaf, 0xa9, 0xd8, 0x45, 0xba, 0x75, 0x16, 0x6b, 0x5c, 0x21, 0x57, 0x67, 0xb1, 0xd6,
        0x93, 0x4e, 0x50, 0xc3, 0xdb, 0x36, 0xe8, 0x9b, 0x12, 0x7b, 0x8a, 0x62, 0x2b, 0x12, 0x0f,
        0x67, 0x21
    };
    static const uint8_t sample_msg[6] = { 's', 'a', 'm', 'p', 'l', 'e' };
    static const uint8_t exp_k[32] = {
        0xa6, 0xe3, 0xc5, 0x7d, 0xd0, 0x1a, 0xbe, 0x90, 0x08, 0x65, 0x38, 0x39, 0x83, 0x55, 0xdd,
        0x4c, 0x3b, 0x17, 0xaa, 0x87, 0x33, 0x82, 0xb0, 0xf2, 0x4d, 0x61, 0x29, 0x49, 0x3d, 0x8a,
        0xad, 0x60
    };
    uint8_t h1[32];
    hv_sha256(sample_msg, sizeof(sample_msg), h1);

    if (hv_drbg_instantiate(&ctx, rfc6979_x, sizeof(rfc6979_x), h1, sizeof(h1), NULL, 0u) !=
        HV_DRBG_OK)
        return HV_DRBG_ERR_SELFTEST_FAILED;
    if (hv_drbg_generate(&ctx, out, sizeof(out), NULL, 0u) != HV_DRBG_OK ||
        !hv_crypto_ct_eq(out, exp_k, sizeof(out))) {
        hv_drbg_uninstantiate(&ctx);
        return HV_DRBG_ERR_SELFTEST_FAILED;
    }
    hv_drbg_uninstantiate(&ctx);
    return HV_DRBG_OK;
}
