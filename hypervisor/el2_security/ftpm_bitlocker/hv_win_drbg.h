/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_drbg.h — Freestanding EL2 SHA-256, HMAC-SHA256, HKDF-SHA256, and
 * NIST SP 800-90A Rev.1 HMAC_DRBG (SHA-256) with NIST SP 800-90B continuous
 * Repetition Count Test (RCT) & Adaptive Proportion Test (APT) health checks.
 *
 * Replaces weak PRNGs (xorshift64*) in AsiWin EL2 fTPM 2.0 (Wave 12 Phase 2).
 * Zero heap allocations, zero floating-point, zero libc dependencies.
 */

#ifndef HV_WIN_DRBG_H
#define HV_WIN_DRBG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HV_SHA256_DIGEST_SIZE   32u
#define HV_SHA256_BLOCK_SIZE    64u

/* NIST SP 800-90A Table 2 limits for HMAC_DRBG with SHA-256 (256-bit security) */
#define HV_DRBG_MIN_ENTROPY_LEN 32u
#define HV_DRBG_MAX_REQUEST_LEN 65536u
#define HV_DRBG_DEFAULT_RESEED_INTERVAL 10000ULL

/* NIST SP 800-90B continuous health test defaults */
#define HV_DRBG_RCT_DEFAULT_CUTOFF  21u
#define HV_DRBG_APT_WINDOW_SIZE     512u
#define HV_DRBG_APT_DEFAULT_CUTOFF  325u

typedef enum {
    HV_DRBG_OK = 0,
    HV_DRBG_ERR_INVALID_ARG = -1,
    HV_DRBG_ERR_NOT_INITIALIZED = -2,
    HV_DRBG_ERR_RESEED_REQUIRED = -3,
    HV_DRBG_ERR_REQUEST_TOO_LARGE = -4,
    HV_DRBG_ERR_ENTROPY_FAILED = -5,
    HV_DRBG_ERR_HEALTH_RCT = -6,
    HV_DRBG_ERR_HEALTH_APT = -7,
    HV_DRBG_ERR_HEALTH_CRNGT = -8,
    HV_DRBG_ERR_SELFTEST_FAILED = -9
} hv_drbg_status_t;

typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t buf[HV_SHA256_BLOCK_SIZE];
    size_t buflen;
} hv_sha256_ctx_t;

typedef struct {
    hv_sha256_ctx_t inner;
    uint8_t opad[HV_SHA256_BLOCK_SIZE];
} hv_hmac_sha256_ctx_t;

/*
 * Pluggable hardware entropy callbacks for bare-metal ARM64 EL2 and host tests.
 *   - read_rndr: Optional ARMv8.5 FEAT_RNG (RNDR/RNDRRS) hook; returns false if unavailable.
 *   - read_counter: CNTPCT_EL0 (or mock) monotonic counter for jitter sampling.
 *   - read_pmu: Optional PMCCNTR_EL0 cycle counter for additional jitter mixing.
 */
typedef struct {
    bool (*read_rndr)(uint64_t *out, bool reseed, void *ctx);
    uint64_t (*read_counter)(void *ctx);
    uint64_t (*read_pmu)(void *ctx);
    void *ctx;
} hv_drbg_entropy_ops_t;

/* Continuous SP 800-90B health test state (RCT + APT) */
typedef struct {
    uint64_t rct_last_sample;
    uint32_t rct_count;
    uint32_t rct_cutoff;
    bool rct_primed;

    uint64_t apt_anchor;
    uint32_t apt_window_pos;
    uint32_t apt_match_count;
    uint32_t apt_window_size;
    uint32_t apt_cutoff;
    bool apt_primed;

    bool failed;
    hv_drbg_status_t last_error;
} hv_drbg_health_t;

/* Full NIST SP 800-90A HMAC-SHA256-DRBG instance */
typedef struct {
    uint8_t K[HV_SHA256_DIGEST_SIZE];
    uint8_t V[HV_SHA256_DIGEST_SIZE];
    uint8_t last_block[HV_SHA256_DIGEST_SIZE];
    uint64_t reseed_counter;
    uint64_t reseed_interval;
    bool instantiated;
    bool last_block_valid;
    bool health_failed;
    bool crngt_enabled;
    hv_drbg_health_t health;
} hv_drbg_ctx_t;

/* Constant-time primitives (freestanding) */
void hv_crypto_memzero(void *ptr, size_t len);
bool hv_crypto_ct_eq(const void *a, const void *b, size_t len);

/* SHA-256 (FIPS 180-4) */
void hv_sha256_init(hv_sha256_ctx_t *ctx);
void hv_sha256_update(hv_sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void hv_sha256_final(hv_sha256_ctx_t *ctx, uint8_t out[HV_SHA256_DIGEST_SIZE]);
void hv_sha256(const uint8_t *data, size_t len, uint8_t out[HV_SHA256_DIGEST_SIZE]);

/* HMAC-SHA256 (RFC 2104 / FIPS 198-1) */
void hv_hmac_sha256_init(hv_hmac_sha256_ctx_t *ctx, const uint8_t *key, size_t key_len);
void hv_hmac_sha256_update(hv_hmac_sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void hv_hmac_sha256_final(hv_hmac_sha256_ctx_t *ctx, uint8_t out[HV_SHA256_DIGEST_SIZE]);
void hv_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *msg, size_t msg_len,
                    uint8_t out[HV_SHA256_DIGEST_SIZE]);

/* HKDF-SHA256 (RFC 5869) */
void hv_hkdf_sha256_extract(const uint8_t *salt, size_t salt_len, const uint8_t *ikm,
                            size_t ikm_len, uint8_t prk[HV_SHA256_DIGEST_SIZE]);
hv_drbg_status_t hv_hkdf_sha256_expand(const uint8_t prk[HV_SHA256_DIGEST_SIZE],
                                       const uint8_t *info, size_t info_len, uint8_t *okm,
                                       size_t okm_len);
hv_drbg_status_t hv_hkdf_sha256(const uint8_t *salt, size_t salt_len, const uint8_t *ikm,
                                size_t ikm_len, const uint8_t *info, size_t info_len,
                                uint8_t *okm, size_t okm_len);

/* SP 800-90B continuous health tests */
void hv_drbg_health_init(hv_drbg_health_t *h, uint32_t rct_cutoff, uint32_t apt_window,
                         uint32_t apt_cutoff);
hv_drbg_status_t hv_drbg_health_feed(hv_drbg_health_t *h, uint64_t sample);

/* NIST SP 800-90A HMAC-SHA256-DRBG API */
hv_drbg_status_t hv_drbg_instantiate(hv_drbg_ctx_t *ctx, const uint8_t *entropy, size_t entropy_len,
                                     const uint8_t *nonce, size_t nonce_len,
                                     const uint8_t *pers, size_t pers_len);
hv_drbg_status_t hv_drbg_reseed(hv_drbg_ctx_t *ctx, const uint8_t *entropy, size_t entropy_len,
                                const uint8_t *add, size_t add_len);
hv_drbg_status_t hv_drbg_generate(hv_drbg_ctx_t *ctx, uint8_t *out, size_t out_len,
                                  const uint8_t *add, size_t add_len);
void hv_drbg_set_reseed_interval(hv_drbg_ctx_t *ctx, uint64_t interval);
void hv_drbg_set_crngt(hv_drbg_ctx_t *ctx, bool enabled);
void hv_drbg_uninstantiate(hv_drbg_ctx_t *ctx);

/*
 * Platform entropy collection & conditioned instantiate/reseed:
 * Combines optional RNDR/RNDRRS + CNTPCT_EL0/PMU jitter + machine seed,
 * enforces continuous RCT + APT health checks on all raw samples, and
 * conditions into 48 bytes (32B entropy + 16B nonce) for SP 800-90A.
 */
hv_drbg_status_t hv_drbg_collect_entropy(hv_drbg_health_t *health,
                                         const hv_drbg_entropy_ops_t *ops,
                                         const uint8_t *machine_seed, size_t machine_seed_len,
                                         uint8_t out_entropy[48]);

hv_drbg_status_t hv_drbg_instantiate_platform(hv_drbg_ctx_t *ctx,
                                              const hv_drbg_entropy_ops_t *ops,
                                              const uint8_t *machine_seed, size_t machine_seed_len,
                                              const uint8_t *pers, size_t pers_len);

hv_drbg_status_t hv_drbg_reseed_platform(hv_drbg_ctx_t *ctx, const hv_drbg_entropy_ops_t *ops,
                                         const uint8_t *machine_seed, size_t machine_seed_len,
                                         const uint8_t *add, size_t add_len);

/* Boot-time Known Answer Test (KAT) against official NIST SP 800-90A vectors */
hv_drbg_status_t hv_drbg_selftest(void);

#endif /* HV_WIN_DRBG_H */
