/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * test_ftpm_bitlocker.c — End-to-End Verification Suite for Wave 12 Phase 2:
 *   1. NIST SP 800-90A HMAC-SHA256-DRBG KAT, RFC 5869 HKDF, reseed interval,
 *      continuous RCT/APT health checks & platform RNDR/CNTPCT entropy collector.
 *   2. RFC 8439 ChaCha20-Poly1305 AEAD & RFC 6979 A.2.5 NIST P-256 ECDSA KAT.
 *   3. Separate HKDF hierarchy primary seeds (EPS != SPS != PPS).
 *   4. End-to-End BitLocker VMK Seal -> 5x Cold Reboot (ATPM v2 Vault Save/Reload)
 *      -> PolicyPCR(PCR 7+11) Unseal PASS -> Tampered PCR 7 Unseal REJECT
 *      (TPM_RC_POLICY_FAIL) -> Vault tamper & epoch rollback REJECT.
 *   5. Optional BitLocker Startup PIN (PolicyAuthValue) PASS / Wrong-PIN REJECT,
 *      TPM2_ObjectChangeAuth, TPM2_PolicyOR, TPM2_PolicySecret, TPM2_PolicyRestart.
 *   6. Windows Hello & Attestation: TPM2_Sign, TPM2_Quote P-256 ECDSA verify,
 *      TPM2_ECDH_ZGen, TPM2_ContextSave/ContextLoad, CRB MMIO @ 0x0F4000000.
 *   7. HVC 0xC6000038 lockdown hard-denying OP_EXPORT/OP_IMPORT in BETA & PROD.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hv_win_drbg.h"
#include "hv_win_tpm_bitlocker.h"

static int g_tests_run;
static int g_tests_passed;
static int g_assertions;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_assertions++;                                                                            \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);      \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define RUN_TEST(fn)                                                                               \
    do {                                                                                           \
        g_tests_run++;                                                                             \
        fn();                                                                                      \
        g_tests_passed++;                                                                          \
        printf("[PASS] %s\n", #fn);                                                                \
    } while (0)

/* ============================================================================
 * Hex & TPM Command Builder Helpers
 * ============================================================================ */

static void hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
    for (size_t i = 0; i < out_len; i++) {
        unsigned int v = 0;
        CHECK(sscanf(hex + i * 2u, "%2x", &v) == 1);
        out[i] = (uint8_t)v;
    }
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

typedef struct {
    uint8_t buf[HV_WIN_TPM_DATA_BUF_SIZE];
    size_t pos;
} cmd_buf_t;

static void cb_begin(cmd_buf_t *c, uint16_t tag, uint32_t cc)
{
    memset(c, 0, sizeof(*c));
    put_be16(c->buf + 0, tag);
    put_be32(c->buf + 6, cc);
    c->pos = 10;
}

static void cb_u8(cmd_buf_t *c, uint8_t v)
{
    CHECK(c->pos + 1 <= sizeof(c->buf));
    c->buf[c->pos++] = v;
}

static void cb_be16(cmd_buf_t *c, uint16_t v)
{
    CHECK(c->pos + 2 <= sizeof(c->buf));
    put_be16(c->buf + c->pos, v);
    c->pos += 2;
}

static void cb_be32(cmd_buf_t *c, uint32_t v)
{
    CHECK(c->pos + 4 <= sizeof(c->buf));
    put_be32(c->buf + c->pos, v);
    c->pos += 4;
}

static void cb_bytes(cmd_buf_t *c, const uint8_t *p, size_t n)
{
    CHECK(c->pos + n <= sizeof(c->buf));
    if (n > 0)
        memcpy(c->buf + c->pos, p, n);
    c->pos += n;
}

static void cb_tpm2b(cmd_buf_t *c, const uint8_t *p, uint16_t n)
{
    cb_be16(c, n);
    cb_bytes(c, p, n);
}

static void cb_auth_pw(cmd_buf_t *c, const uint8_t *pw, uint16_t pw_len)
{
    cb_be32(c, (uint32_t)(9u + pw_len));
    cb_be32(c, TPM_RS_PW);
    cb_be16(c, 0u);
    cb_u8(c, 0u);
    cb_tpm2b(c, pw, pw_len);
}

static void cb_auth_session(cmd_buf_t *c, uint32_t sess_handle, const uint8_t *nonce,
                            uint16_t nonce_len, uint8_t attrs, const uint8_t *hmac,
                            uint16_t hmac_len)
{
    cb_be32(c, (uint32_t)(9u + nonce_len + hmac_len));
    cb_be32(c, sess_handle);
    cb_tpm2b(c, nonce, nonce_len);
    cb_u8(c, attrs);
    cb_tpm2b(c, hmac, hmac_len);
}

static uint32_t cb_exec(hv_win_tpm_ctx_t *tpm, cmd_buf_t *c, uint8_t *rsp, size_t rsp_cap,
                        size_t *rsp_len)
{
    put_be32(c->buf + 2, (uint32_t)c->pos);
    return hv_win_tpm_execute_cmd(tpm, c->buf, c->pos, rsp, rsp_cap, rsp_len);
}

/* Mock platform entropy source */
typedef struct {
    uint64_t rndr_state;
    uint64_t cnt_state;
    uint64_t pmu_state;
    bool has_rndr;
    bool stuck_mode;
} mock_entropy_t;

static bool mock_read_rndr(uint64_t *out, bool reseed, void *ctx)
{
    mock_entropy_t *m = (mock_entropy_t *)ctx;
    if (!m->has_rndr)
        return false;
    if (m->stuck_mode) {
        *out = 0xCAFEBABECAFEBABEULL;
        return true;
    }
    m->rndr_state = m->rndr_state * 6364136223846793005ULL + (reseed ? 0x9E3779B97F4A7C15ULL : 1ULL);
    *out = m->rndr_state ^ (m->rndr_state >> 29);
    return true;
}

static uint64_t mock_read_cnt(void *ctx)
{
    mock_entropy_t *m = (mock_entropy_t *)ctx;
    if (m->stuck_mode)
        return 0x12345678ULL;
    m->cnt_state += 37ULL + ((m->cnt_state >> 3) & 0x1FULL);
    return m->cnt_state;
}

static uint64_t mock_read_pmu(void *ctx)
{
    mock_entropy_t *m = (mock_entropy_t *)ctx;
    if (m->stuck_mode)
        return 0ULL;
    m->pmu_state = m->pmu_state * 2862933555777941757ULL + 3037000493ULL;
    return m->pmu_state;
}

static const uint8_t g_machine_ikm[32] = {
    0x41, 0x53, 0x49, 0x57, 0x49, 0x4e, 0x2d, 0x4d, 0x34, 0x2d, 0x4a, 0x37, 0x31, 0x35, 0x2d, 0x45,
    0x43, 0x49, 0x44, 0x2d, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0xde, 0xad, 0xbe, 0xef
};

/* ============================================================================
 * Suite 1: NIST SP 800-90A HMAC-SHA256-DRBG, HKDF RFC 5869, RCT/APT Health
 * ============================================================================ */

static void test_drbg_nist_and_health(void)
{
    /* 1. Built-in NIST SP 800-90A & RFC 6979 KAT */
    CHECK(hv_drbg_selftest() == HV_DRBG_OK);

    /* 2. RFC 5869 HKDF-SHA256 Test Case 1 */
    uint8_t ikm[22], salt[13], info[10], okm[42], exp_okm[42];
    hex_to_bytes("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", ikm, sizeof(ikm));
    hex_to_bytes("000102030405060708090a0b0c", salt, sizeof(salt));
    hex_to_bytes("f0f1f2f3f4f5f6f7f8f9", info, sizeof(info));
    hex_to_bytes("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865",
                 exp_okm, sizeof(exp_okm));
    CHECK(hv_hkdf_sha256(salt, sizeof(salt), ikm, sizeof(ikm), info, sizeof(info), okm,
                         sizeof(okm)) == HV_DRBG_OK);
    CHECK(memcmp(okm, exp_okm, sizeof(okm)) == 0);

    /* 3. NIST SP 800-90A HMAC_DRBG with personalization + reseed + additional input */
    uint8_t ent2[32], non2[16], pers2[18], ent_r[32], add_r[2], add1[16], add2[16];
    uint8_t exp_o1[64], exp_o2[64], out[64];
    hex_to_bytes("06b89e74595e5c8e3529a1e31562802793f8636b006a5f6f977b16a64810c849", ent2, 32);
    hex_to_bytes("0e83a14c518e6b482348215763a02b74", non2, 16);
    hex_to_bytes("41534957494e2d454c322d445242472d5631", pers2, 18);
    hex_to_bytes("7e2b989d65f80a26829528f7f7d3a03d9973212767b56b7d1a4c6e3b98a82e0a", ent_r, 32);
    add_r[0] = 0xaa;
    add_r[1] = 0xbb;
    hex_to_bytes("00112233445566778899aabbccddeeff", add1, 16);
    hex_to_bytes("ffeeddccbbaa99887766554433221100", add2, 16);
    hex_to_bytes("888ce06f2934ad9aa41a9285d437b5de6ba7a650aa4d751762bef3904477b6b9"
                 "4b58cb68cf6405631a4e259772ffcacff6a64098ffc47b4f2debad2e2e3cd2ed",
                 exp_o1, 64);
    hex_to_bytes("ac10a8584bc12ddd8afedf2b32de297df96a6d6606eeadbf5442163028ed6cc5"
                 "e2f53e06198db19e0d0e6b8402c160e84934c9f4ef3351ddeaa49630234082a6",
                 exp_o2, 64);

    hv_drbg_ctx_t drbg;
    CHECK(hv_drbg_instantiate(&drbg, ent2, 32, non2, 16, pers2, 18) == HV_DRBG_OK);
    CHECK(hv_drbg_reseed(&drbg, ent_r, 32, add_r, 2) == HV_DRBG_OK);
    CHECK(hv_drbg_generate(&drbg, out, 64, add1, 16) == HV_DRBG_OK);
    CHECK(memcmp(out, exp_o1, 64) == 0);
    CHECK(hv_drbg_generate(&drbg, out, 64, add2, 16) == HV_DRBG_OK);
    CHECK(memcmp(out, exp_o2, 64) == 0);

    /* 4. Mandatory reseed interval enforcement */
    hv_drbg_set_reseed_interval(&drbg, 3ULL);
    CHECK(hv_drbg_generate(&drbg, out, 32, NULL, 0) == HV_DRBG_OK); /* reseed_counter: 3 -> 4 */
    CHECK(hv_drbg_generate(&drbg, out, 32, NULL, 0) == HV_DRBG_ERR_RESEED_REQUIRED);
    CHECK(hv_drbg_reseed(&drbg, ent_r, 32, NULL, 0) == HV_DRBG_OK);
    CHECK(hv_drbg_generate(&drbg, out, 32, NULL, 0) == HV_DRBG_OK);
    hv_drbg_uninstantiate(&drbg);

    /* 5. Continuous SP 800-90B RCT & APT health checks */
    hv_drbg_health_t h;
    hv_drbg_health_init(&h, 5u, 64u, 40u);
    for (int i = 0; i < 4; i++)
        CHECK(hv_drbg_health_feed(&h, 0xAAAAULL) == HV_DRBG_OK);
    CHECK(hv_drbg_health_feed(&h, 0xAAAAULL) == HV_DRBG_ERR_HEALTH_RCT);
    CHECK(h.failed);

    hv_drbg_health_init(&h, 21u, 32u, 10u);
    hv_drbg_status_t apt_st = HV_DRBG_OK;
    for (uint64_t i = 0; i < 32u && apt_st == HV_DRBG_OK; i++) {
        uint64_t s = ((i & 1u) == 0u) ? 0x55ULL : (0x100ULL + i);
        apt_st = hv_drbg_health_feed(&h, s);
    }
    CHECK(apt_st == HV_DRBG_ERR_HEALTH_APT);

    /* 6. Platform entropy collection: healthy RNDR+CNTPCT+PMU passes, stuck source fails RCT */
    mock_entropy_t me = { 0x1122334455667788ULL, 1000ULL, 7777ULL, true, false };
    hv_drbg_entropy_ops_t ops = { mock_read_rndr, mock_read_cnt, mock_read_pmu, &me };
    CHECK(hv_drbg_instantiate_platform(&drbg, &ops, g_machine_ikm, sizeof(g_machine_ikm),
                                       (const uint8_t *)"TEST", 4) == HV_DRBG_OK);
    CHECK(hv_drbg_generate(&drbg, out, 32, NULL, 0) == HV_DRBG_OK);
    CHECK(hv_drbg_reseed_platform(&drbg, &ops, g_machine_ikm, sizeof(g_machine_ikm), NULL, 0) ==
          HV_DRBG_OK);
    hv_drbg_uninstantiate(&drbg);

    me.stuck_mode = true;
    CHECK(hv_drbg_instantiate_platform(&drbg, &ops, g_machine_ikm, sizeof(g_machine_ikm), NULL,
                                       0) == HV_DRBG_ERR_HEALTH_RCT);
}

/* ============================================================================
 * Suite 2: RFC 8439 ChaCha20-Poly1305 AEAD & RFC 6979 A.2.5 P-256 ECDSA KAT
 * ============================================================================ */

static void test_aead_and_p256_kat(void)
{
    /* RFC 8439 Section 2.8.2 */
    uint8_t key[32], nonce[12], aad[12], exp_ct[114], exp_tag[16], ct[114], tag[16], dec[114];
    const char *pt_str =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the "
        "future, sunscreen would be it.";
    CHECK(strlen(pt_str) == 114u);
    hex_to_bytes("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f", key, 32);
    hex_to_bytes("070000004041424344454647", nonce, 12);
    hex_to_bytes("50515253c0c1c2c3c4c5c6c7", aad, 12);
    hex_to_bytes("d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
                 "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
                 "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
                 "3ff4def08e4b7a9de576d26586cec64b6116",
                 exp_ct, 114);
    hex_to_bytes("1ae10b594f09e26a7e902ecbd0600691", exp_tag, 16);

    hv_chacha20_poly1305_encrypt(key, nonce, aad, 12, (const uint8_t *)pt_str, 114, ct, tag);
    CHECK(memcmp(ct, exp_ct, 114) == 0);
    CHECK(memcmp(tag, exp_tag, 16) == 0);
    CHECK(hv_chacha20_poly1305_decrypt(key, nonce, aad, 12, ct, 114, tag, dec));
    CHECK(memcmp(dec, pt_str, 114) == 0);

    /* Tampered ciphertext must fail and zeroize plaintext buffer */
    ct[10] ^= 0x01u;
    CHECK(!hv_chacha20_poly1305_decrypt(key, nonce, aad, 12, ct, 114, tag, dec));
    for (size_t i = 0; i < 114u; i++)
        CHECK(dec[i] == 0u);

    /* RFC 6979 Section A.2.5 P-256 ECDSA KAT */
    uint8_t d[32], k[32], qx[32], qy[32], exp_qx[32], exp_qy[32], r[32], s[32], exp_r[32],
        exp_s[32], h[32];
    hex_to_bytes("c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721", d, 32);
    hex_to_bytes("a6e3c57dd01abe90086538398355dd4c3b17aa873382b0f24d6129493d8aad60", k, 32);
    hex_to_bytes("60fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb6", exp_qx, 32);
    hex_to_bytes("7903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299", exp_qy, 32);
    hex_to_bytes("efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716", exp_r, 32);
    hex_to_bytes("f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8", exp_s, 32);

    CHECK(hv_p256_scalarmult_base(d, qx, qy));
    CHECK(memcmp(qx, exp_qx, 32) == 0 && memcmp(qy, exp_qy, 32) == 0);
    CHECK(hv_p256_point_is_on_curve(qx, qy));

    hv_sha256((const uint8_t *)"sample", 6, h);
    CHECK(hv_p256_ecdsa_sign_k(d, h, k, r, s));
    CHECK(memcmp(r, exp_r, 32) == 0 && memcmp(s, exp_s, 32) == 0);
    CHECK(hv_p256_ecdsa_verify(qx, qy, h, r, s));

    /* Tampered hash or signature MUST fail */
    h[0] ^= 0x80u;
    CHECK(!hv_p256_ecdsa_verify(qx, qy, h, r, s));
    h[0] ^= 0x80u;
    s[31] ^= 0x01u;
    CHECK(!hv_p256_ecdsa_verify(qx, qy, h, r, s));

    /* Off-curve point MUST be rejected */
    qy[31] ^= 0x01u;
    CHECK(!hv_p256_point_is_on_curve(qx, qy));
}

/* ============================================================================
 * Helper TPM Command Wrappers for End-to-End BitLocker & Hello Flows
 * ============================================================================ */

static void tpm_startup_clear(hv_win_tpm_ctx_t *tpm)
{
    cmd_buf_t c;
    uint8_t rsp[256];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_STARTUP);
    cb_be16(&c, TPM_SU_CLEAR);
    CHECK(cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
}

static void tpm_pcr_extend(hv_win_tpm_ctx_t *tpm, uint32_t pcr, const uint8_t digest[32])
{
    cmd_buf_t c;
    uint8_t rsp[256];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_PCR_EXTEND);
    cb_be32(&c, pcr);
    cb_auth_pw(&c, NULL, 0);
    cb_be32(&c, 1u);
    cb_be16(&c, TPM_ALG_SHA256);
    cb_bytes(&c, digest, 32);
    CHECK(cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
}

static uint32_t tpm_create_primary_ecc(hv_win_tpm_ctx_t *tpm, uint32_t hierarchy, uint32_t attrs,
                                       uint8_t out_pub[256], uint16_t *out_pub_len)
{
    cmd_buf_t c;
    uint8_t rsp[1024];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_CREATE_PRIMARY);
    cb_be32(&c, hierarchy);
    cb_auth_pw(&c, NULL, 0);
    /* inSensitive (userAuth=0, data=0) */
    cb_be16(&c, 4u);
    cb_be16(&c, 0u);
    cb_be16(&c, 0u);
    /* inPublic: ECC P-256 storage key template */
    uint8_t pub_tmpl[32];
    size_t tp = 0;
    put_be16(pub_tmpl + tp, TPM_ALG_ECC);
    tp += 2;
    put_be16(pub_tmpl + tp, TPM_ALG_SHA256);
    tp += 2;
    put_be32(pub_tmpl + tp, attrs);
    tp += 4;
    put_be16(pub_tmpl + tp, 0u); /* authPolicy len = 0 */
    tp += 2;
    put_be16(pub_tmpl + tp, TPM_ALG_AES); /* symmetric */
    tp += 2;
    put_be16(pub_tmpl + tp, 128u);
    tp += 2;
    put_be16(pub_tmpl + tp, TPM_ALG_CFB);
    tp += 2;
    put_be16(pub_tmpl + tp, TPM_ALG_NULL); /* scheme */
    tp += 2;
    put_be16(pub_tmpl + tp, TPM_ECC_NIST_P256);
    tp += 2;
    put_be16(pub_tmpl + tp, TPM_ALG_NULL); /* kdf */
    tp += 2;
    put_be16(pub_tmpl + tp, 0u); /* unique.x */
    tp += 2;
    put_be16(pub_tmpl + tp, 0u); /* unique.y */
    tp += 2;
    cb_tpm2b(&c, pub_tmpl, (uint16_t)tp);
    cb_be16(&c, 0u); /* outsideInfo */
    cb_be32(&c, 0u); /* creationPCR count = 0 */
    CHECK(cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint32_t handle = be32(rsp + 10);
    if (out_pub && out_pub_len) {
        uint16_t plen = be16(rsp + 18);
        CHECK(plen <= 256u);
        memcpy(out_pub, rsp + 20, plen);
        *out_pub_len = plen;
    }
    return handle;
}

static uint32_t tpm_start_session(hv_win_tpm_ctx_t *tpm, uint8_t sess_type, uint8_t nonce_tpm[32])
{
    cmd_buf_t c;
    uint8_t rsp[256];
    size_t rlen = 0;
    uint8_t nc[16];
    memset(nc, 0x3Cu, sizeof(nc));
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_START_AUTH_SESSION);
    cb_be32(&c, TPM_RH_NULL);
    cb_be32(&c, TPM_RH_NULL);
    cb_tpm2b(&c, nc, 16);
    cb_be16(&c, 0u); /* salt */
    cb_u8(&c, sess_type);
    cb_be16(&c, TPM_ALG_NULL);
    cb_be16(&c, TPM_ALG_SHA256);
    CHECK(cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint32_t sh = be32(rsp + 10);
    if (nonce_tpm) {
        CHECK(be16(rsp + 14) == 32u);
        memcpy(nonce_tpm, rsp + 16, 32);
    }
    return sh;
}

static uint32_t tpm_policy_pcr(hv_win_tpm_ctx_t *tpm, uint32_t sh, const uint8_t *expected_dig,
                               uint16_t dig_len, uint32_t pcr_mask)
{
    cmd_buf_t c;
    uint8_t rsp[256];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_PCR);
    cb_be32(&c, sh);
    cb_tpm2b(&c, expected_dig, dig_len);
    cb_be32(&c, 1u);
    cb_be16(&c, TPM_ALG_SHA256);
    cb_u8(&c, 3u);
    cb_u8(&c, (uint8_t)(pcr_mask & 0xFFu));
    cb_u8(&c, (uint8_t)((pcr_mask >> 8) & 0xFFu));
    cb_u8(&c, (uint8_t)((pcr_mask >> 16) & 0xFFu));
    return cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen);
}

static void tpm_policy_get_digest(hv_win_tpm_ctx_t *tpm, uint32_t sh, uint8_t out_dig[32])
{
    cmd_buf_t c;
    uint8_t rsp[256];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_GET_DIGEST);
    cb_be32(&c, sh);
    CHECK(cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    CHECK(be16(rsp + 10) == 32u);
    memcpy(out_dig, rsp + 12, 32);
}

static void tpm_flush(hv_win_tpm_ctx_t *tpm, uint32_t h)
{
    cmd_buf_t c;
    uint8_t rsp[64];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_FLUSH_CONTEXT);
    cb_be32(&c, h);
    CHECK(cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
}

static void tpm_create_sealed_vmk(hv_win_tpm_ctx_t *tpm, uint32_t srk_handle,
                                  const uint8_t *pin, uint16_t pin_len, const uint8_t *vmk,
                                  uint16_t vmk_len, const uint8_t policy_dig[32], uint32_t attrs,
                                  uint8_t *out_priv, uint16_t *out_priv_len, uint8_t *out_pub,
                                  uint16_t *out_pub_len)
{
    cmd_buf_t c;
    uint8_t rsp[1536];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_CREATE);
    cb_be32(&c, srk_handle);
    cb_auth_pw(&c, NULL, 0);
    /* inSensitive */
    cb_be16(&c, (uint16_t)(4u + pin_len + vmk_len));
    cb_tpm2b(&c, pin, pin_len);
    cb_tpm2b(&c, vmk, vmk_len);
    /* inPublic: KEYEDHASH sealed data with authPolicy */
    uint8_t pub[64];
    size_t pp = 0;
    put_be16(pub + pp, TPM_ALG_KEYEDHASH);
    pp += 2;
    put_be16(pub + pp, TPM_ALG_SHA256);
    pp += 2;
    put_be32(pub + pp, attrs);
    pp += 4;
    put_be16(pub + pp, 32u);
    pp += 2;
    memcpy(pub + pp, policy_dig, 32);
    pp += 32;
    put_be16(pub + pp, TPM_ALG_NULL); /* scheme = NULL for sealed data */
    pp += 2;
    put_be16(pub + pp, 0u); /* unique */
    pp += 2;
    cb_tpm2b(&c, pub, (uint16_t)pp);
    cb_be16(&c, 0u); /* outsideInfo */
    cb_be32(&c, 0u); /* creationPCR */

    CHECK(cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    size_t rp = 14; /* header(10) + paramSize(4) */
    uint16_t priv_sz = be16(rsp + rp);
    rp += 2;
    memcpy(out_priv, rsp + rp, priv_sz);
    *out_priv_len = priv_sz;
    rp += priv_sz;
    uint16_t pub_sz = be16(rsp + rp);
    rp += 2;
    memcpy(out_pub, rsp + rp, pub_sz);
    *out_pub_len = pub_sz;
}

static uint32_t tpm_load_obj(hv_win_tpm_ctx_t *tpm, uint32_t parent_handle,
                             const uint8_t *priv, uint16_t priv_len, const uint8_t *pub,
                             uint16_t pub_len, uint32_t *out_handle, uint8_t out_name[34])
{
    cmd_buf_t c;
    uint8_t rsp[512];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_LOAD);
    cb_be32(&c, parent_handle);
    cb_auth_pw(&c, NULL, 0);
    cb_tpm2b(&c, priv, priv_len);
    cb_tpm2b(&c, pub, pub_len);
    uint32_t rc = cb_exec(tpm, &c, rsp, sizeof(rsp), &rlen);
    if (rc == TPM_RC_SUCCESS) {
        if (out_handle)
            *out_handle = be32(rsp + 10);
        if (out_name) {
            CHECK(be16(rsp + 18) == 34u);
            memcpy(out_name, rsp + 20, 34);
        }
    }
    return rc;
}

/* ============================================================================
 * Suite 3: Separate HKDF Hierarchy Seeds (EPS != SPS != PPS)
 * ============================================================================ */

static void test_separate_hierarchy_seeds(void)
{
    mock_entropy_t me = { 0xABCDEF0123456789ULL, 500ULL, 999ULL, true, false };
    hv_drbg_entropy_ops_t ops = { mock_read_rndr, mock_read_cnt, mock_read_pmu, &me };
    hv_win_tpm_ctx_t tpm;
    CHECK(hv_win_tpm_init(&tpm, HV_WIN_BUILD_PROD, g_machine_ikm, sizeof(g_machine_ikm), &ops) ==
          0);
    tpm_startup_clear(&tpm);

    /* EPS, SPS, PPS MUST be pairwise distinct */
    CHECK(memcmp(tpm.eps, tpm.sps, 32) != 0);
    CHECK(memcmp(tpm.eps, tpm.pps, 32) != 0);
    CHECK(memcmp(tpm.sps, tpm.pps, 32) != 0);
    CHECK(memcmp(tpm.sps, tpm.vault_aead_key, 32) != 0);

    uint32_t storage_attrs = TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT |
                             TPMA_OBJECT_SENSITIVEDATAORIGIN | TPMA_OBJECT_USERWITHAUTH |
                             TPMA_OBJECT_RESTRICTED | TPMA_OBJECT_DECRYPT;
    uint8_t pub_ek[256], pub_srk[256], pub_plat[256];
    uint16_t len_ek = 0, len_srk = 0, len_plat = 0;

    uint32_t h_ek = tpm_create_primary_ecc(&tpm, TPM_RH_ENDORSEMENT, storage_attrs, pub_ek, &len_ek);
    uint32_t h_srk = tpm_create_primary_ecc(&tpm, TPM_RH_OWNER, storage_attrs, pub_srk, &len_srk);
    uint32_t h_plat =
        tpm_create_primary_ecc(&tpm, TPM_RH_PLATFORM, storage_attrs, pub_plat, &len_plat);
    CHECK(len_ek == len_srk && len_srk == len_plat);
    CHECK(memcmp(pub_ek, pub_srk, len_ek) != 0);
    CHECK(memcmp(pub_ek, pub_plat, len_ek) != 0);
    CHECK(memcmp(pub_srk, pub_plat, len_srk) != 0);

    tpm_flush(&tpm, h_ek);
    tpm_flush(&tpm, h_srk);
    tpm_flush(&tpm, h_plat);
    hv_win_tpm_wipe(&tpm);
}

/* ============================================================================
 * Suite 4: End-to-End BitLocker VMK Seal -> 5x Cold Reboot -> PolicyPCR(7+11)
 *          Unseal PASS -> Tampered PCR 7 Unseal REJECT (TPM_RC_POLICY_FAIL)
 * ============================================================================ */

static void test_bitlocker_vmk_5x_cold_reboot_and_tamper(void)
{
    mock_entropy_t me = { 0x55AA55AA12345678ULL, 2000ULL, 4242ULL, true, false };
    hv_drbg_entropy_ops_t ops = { mock_read_rndr, mock_read_cnt, mock_read_pmu, &me };
    hv_win_tpm_ctx_t tpm;
    CHECK(hv_win_tpm_init(&tpm, HV_WIN_BUILD_PROD, g_machine_ikm, sizeof(g_machine_ikm), &ops) ==
          0);
    tpm_startup_clear(&tpm);

    /* Clean boot measurements for PCR 7 (Secure Boot authority) & PCR 11 (BitLocker Access) */
    uint8_t pcr7_clean[32], pcr11_clean[32], pcr7_tampered[32];
    hv_sha256((const uint8_t *)"ASIWIN-SECUREBOOT-PK-KEK-DB-CLEAN", 33, pcr7_clean);
    hv_sha256((const uint8_t *)"WINDOWS-BITLOCKER-ACCESS-CONTROL", 32, pcr11_clean);
    hv_sha256((const uint8_t *)"EVIL-MODIFIED-BOOT-BIN-MEASUREMENT", 34, pcr7_tampered);

    tpm_pcr_extend(&tpm, 7, pcr7_clean);
    tpm_pcr_extend(&tpm, 11, pcr11_clean);

    /* 1. Create SRK and persist at 0x81000001 via TPM2_EvictControl */
    uint32_t srk_attrs = TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT |
                         TPMA_OBJECT_SENSITIVEDATAORIGIN | TPMA_OBJECT_USERWITHAUTH |
                         TPMA_OBJECT_RESTRICTED | TPMA_OBJECT_DECRYPT;
    uint32_t h_srk_tmp = tpm_create_primary_ecc(&tpm, TPM_RH_OWNER, srk_attrs, NULL, NULL);

    cmd_buf_t c;
    uint8_t rsp[1024];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_EVICT_CONTROL);
    cb_be32(&c, TPM_RH_OWNER);
    cb_be32(&c, h_srk_tmp);
    cb_auth_pw(&c, NULL, 0);
    cb_be32(&c, 0x81000001u);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    tpm_flush(&tpm, h_srk_tmp);

    /* 2. Build BitLocker PolicyPCR(PCR 7 + PCR 11) via Trial session */
    const uint32_t pcr_7_11_mask = (1u << 7) | (1u << 11);
    uint32_t trial = tpm_start_session(&tpm, TPM_SE_TRIAL, NULL);
    CHECK(tpm_policy_pcr(&tpm, trial, NULL, 0, pcr_7_11_mask) == TPM_RC_SUCCESS);
    uint8_t bitlocker_policy[32];
    tpm_policy_get_digest(&tpm, trial, bitlocker_policy);
    tpm_flush(&tpm, trial);

    /* 3. Seal 32-byte BitLocker VMK (USERWITHAUTH=0 so password bypass is impossible!) */
    uint8_t vmk[32];
    for (unsigned int i = 0; i < 32u; i++)
        vmk[i] = (uint8_t)(0xB0u + i);
    uint8_t sealed_priv[512], sealed_pub[256];
    uint16_t sealed_priv_len = 0, sealed_pub_len = 0;
    tpm_create_sealed_vmk(&tpm, 0x81000001u, NULL, 0, vmk, sizeof(vmk), bitlocker_policy,
                          TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT, sealed_priv,
                          &sealed_priv_len, sealed_pub, &sealed_pub_len);

    /* 4. Save ATPM v2 AEAD vault */
    uint8_t vault_blob[HV_WIN_TPM_VAULT_MAX_SIZE];
    size_t vault_len = 0;
    CHECK(hv_win_tpm_vault_save(&tpm, vault_blob, sizeof(vault_blob), &vault_len) == 0);
    uint64_t expected_epoch = 1ULL;

    /* 5. Simulate 5x Cold Reboots (Vault Reload -> PCR 7+11 Measure -> Unseal PASS) */
    for (int boot = 1; boot <= 5; boot++) {
        CHECK(hv_win_tpm_cold_reboot(&tpm, g_machine_ikm, sizeof(g_machine_ikm), &ops) == 0);
        CHECK(hv_win_tpm_vault_load(&tpm, vault_blob, vault_len, expected_epoch) == 0);
        tpm_startup_clear(&tpm);
        tpm_pcr_extend(&tpm, 7, pcr7_clean);
        tpm_pcr_extend(&tpm, 11, pcr11_clean);

        uint32_t h_vmk = 0;
        CHECK(tpm_load_obj(&tpm, 0x81000001u, sealed_priv, sealed_priv_len, sealed_pub,
                           sealed_pub_len, &h_vmk, NULL) == TPM_RC_SUCCESS);

        /* Password bypass attempt MUST be rejected (USERWITHAUTH is clear) */
        cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
        cb_be32(&c, h_vmk);
        cb_auth_pw(&c, NULL, 0);
        CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_AUTH_UNAVAILABLE);

        /* Real PolicyPCR(PCR 7+11) Unseal MUST recover exact 32-byte VMK */
        uint32_t psess = tpm_start_session(&tpm, TPM_SE_POLICY, NULL);
        CHECK(tpm_policy_pcr(&tpm, psess, NULL, 0, pcr_7_11_mask) == TPM_RC_SUCCESS);
        cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
        cb_be32(&c, h_vmk);
        cb_auth_session(&c, psess, NULL, 0, 0u, NULL, 0);
        CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
        CHECK(be16(rsp + 14) == 32u);
        CHECK(memcmp(rsp + 16, vmk, 32) == 0);

        /* Save incremented epoch vault for next reboot */
        CHECK(hv_win_tpm_vault_save(&tpm, vault_blob, sizeof(vault_blob), &vault_len) == 0);
        expected_epoch++;
    }

    /* 6. Tampered PCR 7 boot MUST FAIL Unseal with exact TPM_RC_POLICY_FAIL */
    CHECK(hv_win_tpm_cold_reboot(&tpm, g_machine_ikm, sizeof(g_machine_ikm), &ops) == 0);
    CHECK(hv_win_tpm_vault_load(&tpm, vault_blob, vault_len, expected_epoch) == 0);
    tpm_startup_clear(&tpm);
    tpm_pcr_extend(&tpm, 7, pcr7_tampered); /* <-- Tampered! */
    tpm_pcr_extend(&tpm, 11, pcr11_clean);

    uint32_t h_vmk = 0;
    CHECK(tpm_load_obj(&tpm, 0x81000001u, sealed_priv, sealed_priv_len, sealed_pub, sealed_pub_len,
                       &h_vmk, NULL) == TPM_RC_SUCCESS);
    uint32_t bad_sess = tpm_start_session(&tpm, TPM_SE_POLICY, NULL);
    CHECK(tpm_policy_pcr(&tpm, bad_sess, NULL, 0, pcr_7_11_mask) == TPM_RC_SUCCESS);
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
    cb_be32(&c, h_vmk);
    cb_auth_session(&c, bad_sess, NULL, 0, 0u, NULL, 0);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_POLICY_FAIL);

    /* 6.5 Stale PCR change between PolicyPCR and Unseal MUST return TPM_RC_PCR_CHANGED */
    CHECK(hv_win_tpm_cold_reboot(&tpm, g_machine_ikm, sizeof(g_machine_ikm), &ops) == 0);
    CHECK(hv_win_tpm_vault_load(&tpm, vault_blob, vault_len, expected_epoch) == 0);
    tpm_startup_clear(&tpm);
    tpm_pcr_extend(&tpm, 7, pcr7_clean);
    tpm_pcr_extend(&tpm, 11, pcr11_clean);
    CHECK(tpm_load_obj(&tpm, 0x81000001u, sealed_priv, sealed_priv_len, sealed_pub, sealed_pub_len,
                       &h_vmk, NULL) == TPM_RC_SUCCESS);
    uint32_t stale_sess = tpm_start_session(&tpm, TPM_SE_POLICY, NULL);
    CHECK(tpm_policy_pcr(&tpm, stale_sess, NULL, 0, pcr_7_11_mask) == TPM_RC_SUCCESS);
    /* Extend PCR 7 AFTER PolicyPCR before Unseal */
    tpm_pcr_extend(&tpm, 7, pcr7_tampered);
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
    cb_be32(&c, h_vmk);
    cb_auth_session(&c, stale_sess, NULL, 0, 0u, NULL, 0);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_PCR_CHANGED);

    /* 7. Tampered sealed private blob MUST fail TPM2_Load with TPM_RC_INTEGRITY */
    sealed_priv[40] ^= 0x01u;
    CHECK(tpm_load_obj(&tpm, 0x81000001u, sealed_priv, sealed_priv_len, sealed_pub, sealed_pub_len,
                       &h_vmk, NULL) == TPM_RC_INTEGRITY);

    /* 8. ATPM v2 AEAD tamper, anti-rollback epoch, and wrong-machine key checks */
    uint8_t bad_vault[HV_WIN_TPM_VAULT_MAX_SIZE];
    memcpy(bad_vault, vault_blob, vault_len);
    bad_vault[0x10] ^= 0x01u; /* flip epoch in AAD */
    CHECK(hv_win_tpm_vault_load(&tpm, bad_vault, vault_len, 0) < 0);

    memcpy(bad_vault, vault_blob, vault_len);
    bad_vault[HV_WIN_TPM_VAULT_HDR_SIZE + 4] ^= 0x80u; /* flip ciphertext */
    CHECK(hv_win_tpm_vault_load(&tpm, bad_vault, vault_len, 0) < 0);

    /* Anti-rollback: require min_epoch > current vault_epoch -> REJECT */
    CHECK(hv_win_tpm_vault_load(&tpm, vault_blob, vault_len, expected_epoch + 1ULL) == -4);

    /* Wrong machine hardware identity MUST fail vault decryption */
    uint8_t other_ikm[32];
    memcpy(other_ikm, g_machine_ikm, 32);
    other_ikm[0] ^= 0xFFu;
    hv_win_tpm_ctx_t other_tpm;
    CHECK(hv_win_tpm_init(&other_tpm, HV_WIN_BUILD_PROD, other_ikm, sizeof(other_ikm), &ops) == 0);
    CHECK(hv_win_tpm_vault_load(&other_tpm, vault_blob, vault_len, 0) == -5);

    hv_win_tpm_wipe(&other_tpm);
    hv_win_tpm_wipe(&tpm);
}

/* ============================================================================
 * Suite 5: Optional Startup PIN (PolicyAuthValue), ObjectChangeAuth,
 *          PolicyOR, PolicySecret & PolicyRestart
 * ============================================================================ */

static void test_pin_policy_or_secret_and_change_auth(void)
{
    mock_entropy_t me = { 0x9988776655443322ULL, 3000ULL, 1111ULL, true, false };
    hv_drbg_entropy_ops_t ops = { mock_read_rndr, mock_read_cnt, mock_read_pmu, &me };
    hv_win_tpm_ctx_t tpm;
    CHECK(hv_win_tpm_init(&tpm, HV_WIN_BUILD_PROD, g_machine_ikm, sizeof(g_machine_ikm), &ops) ==
          0);
    tpm_startup_clear(&tpm);

    uint8_t pcr7[32];
    hv_sha256((const uint8_t *)"PIN-BOOT-PCR7", 13, pcr7);
    tpm_pcr_extend(&tpm, 7, pcr7);

    uint32_t srk_attrs = TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT |
                         TPMA_OBJECT_SENSITIVEDATAORIGIN | TPMA_OBJECT_USERWITHAUTH |
                         TPMA_OBJECT_RESTRICTED | TPMA_OBJECT_DECRYPT;
    uint32_t srk = tpm_create_primary_ecc(&tpm, TPM_RH_OWNER, srk_attrs, NULL, NULL);

    /* Build PolicyPCR(7) + PolicyAuthValue digest via Trial session */
    cmd_buf_t c;
    uint8_t rsp[1024];
    size_t rlen = 0;
    uint32_t trial = tpm_start_session(&tpm, TPM_SE_TRIAL, NULL);
    CHECK(tpm_policy_pcr(&tpm, trial, NULL, 0, (1u << 7)) == TPM_RC_SUCCESS);
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_AUTH_VALUE);
    cb_be32(&c, trial);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint8_t pin_policy[32];
    tpm_policy_get_digest(&tpm, trial, pin_policy);

    /* Verify PolicyRestart zeroes trial session digest */
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_RESTART);
    cb_be32(&c, trial);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint8_t zero_dig[32], got_dig[32];
    memset(zero_dig, 0, 32);
    tpm_policy_get_digest(&tpm, trial, got_dig);
    CHECK(memcmp(got_dig, zero_dig, 32) == 0);
    tpm_flush(&tpm, trial);

    /* Seal VMK with Startup PIN "847291" */
    const uint8_t pin1[] = "847291";
    const uint8_t pin_bad[] = "000000";
    const uint8_t pin2[] = "991122";
    const uint8_t vmk[] = "BITLOCKER-VMK-WITH-STARTUP-PIN!!";
    uint8_t priv[512], pub[256], obj_name[34];
    uint16_t priv_len = 0, pub_len = 0;
    tpm_create_sealed_vmk(&tpm, srk, pin1, 6, vmk, 32, pin_policy,
                          TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT |
                              TPMA_OBJECT_ADMINWITHPOLICY,
                          priv, &priv_len, pub, &pub_len);

    uint32_t h_vmk = 0;
    CHECK(tpm_load_obj(&tpm, srk, priv, priv_len, pub, pub_len, &h_vmk, obj_name) ==
          TPM_RC_SUCCESS);

    /* Compute cpHash for TPM2_Unseal(h_vmk) = SHA256(BE32(TPM_CC_UNSEAL) || obj_name) */
    uint8_t cp_in[4 + 34], cp_hash[32];
    put_be32(cp_in, TPM_CC_UNSEAL);
    memcpy(cp_in + 4, obj_name, 34);
    hv_sha256(cp_in, sizeof(cp_in), cp_hash);

    /* 1. Wrong PIN MUST be rejected with TPM_RC_AUTH_FAIL */
    uint8_t nonce_tpm[32], nonce_caller[16], hmac[32];
    memset(nonce_caller, 0x7Au, sizeof(nonce_caller));
    uint32_t psess = tpm_start_session(&tpm, TPM_SE_POLICY, nonce_tpm);
    CHECK(tpm_policy_pcr(&tpm, psess, NULL, 0, (1u << 7)) == TPM_RC_SUCCESS);
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_AUTH_VALUE);
    cb_be32(&c, psess);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    hv_win_tpm_compute_session_hmac(pin_bad, 6, cp_hash, nonce_caller, 16, nonce_tpm, 32,
                                    TPMA_SESSION_CONTINUESESSION, hmac);
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
    cb_be32(&c, h_vmk);
    cb_auth_session(&c, psess, nonce_caller, 16, TPMA_SESSION_CONTINUESESSION, hmac, 32);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_AUTH_FAIL);

    /* 2. Right PIN MUST PASS Unseal */
    hv_win_tpm_compute_session_hmac(pin1, 6, cp_hash, nonce_caller, 16, nonce_tpm, 32, 0u, hmac);
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
    cb_be32(&c, h_vmk);
    cb_auth_session(&c, psess, nonce_caller, 16, 0u, hmac, 32);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    CHECK(be16(rsp + 14) == 32u && memcmp(rsp + 16, vmk, 32) == 0);

    /* 3. TPM2_ObjectChangeAuth: rotate Startup PIN pin1 -> pin2 under policy session */
    uint8_t srk_name[34];
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_READ_PUBLIC);
    cb_be32(&c, srk);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint16_t srk_pub_len = be16(rsp + 10);
    CHECK(be16(rsp + 12 + srk_pub_len) == 34u);
    memcpy(srk_name, rsp + 14 + srk_pub_len, 34);

    uint8_t oca_cp_in[4 + 34 + 34 + 2 + 6], oca_cp_hash[32];
    put_be32(oca_cp_in, TPM_CC_OBJECT_CHANGE_AUTH);
    memcpy(oca_cp_in + 4, obj_name, 34);
    memcpy(oca_cp_in + 38, srk_name, 34);
    put_be16(oca_cp_in + 72, 6u);
    memcpy(oca_cp_in + 74, pin2, 6);
    hv_sha256(oca_cp_in, sizeof(oca_cp_in), oca_cp_hash);

    psess = tpm_start_session(&tpm, TPM_SE_POLICY, nonce_tpm);
    CHECK(tpm_policy_pcr(&tpm, psess, NULL, 0, (1u << 7)) == TPM_RC_SUCCESS);
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_AUTH_VALUE);
    cb_be32(&c, psess);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    hv_win_tpm_compute_session_hmac(pin1, 6, oca_cp_hash, nonce_caller, 16, nonce_tpm, 32, 0u,
                                    hmac);

    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_OBJECT_CHANGE_AUTH);
    cb_be32(&c, h_vmk);
    cb_be32(&c, srk);
    cb_auth_session(&c, psess, nonce_caller, 16, 0u, hmac, 32);
    cb_tpm2b(&c, pin2, 6);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint16_t new_priv_len = be16(rsp + 14);
    uint8_t new_priv[512];
    memcpy(new_priv, rsp + 16, new_priv_len);

    tpm_flush(&tpm, h_vmk);
    CHECK(tpm_load_obj(&tpm, srk, new_priv, new_priv_len, pub, pub_len, &h_vmk, NULL) ==
          TPM_RC_SUCCESS);

    /* Old PIN fails, new PIN passes! */
    psess = tpm_start_session(&tpm, TPM_SE_POLICY, nonce_tpm);
    CHECK(tpm_policy_pcr(&tpm, psess, NULL, 0, (1u << 7)) == TPM_RC_SUCCESS);
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_AUTH_VALUE);
    cb_be32(&c, psess);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    hv_win_tpm_compute_session_hmac(pin1, 6, cp_hash, nonce_caller, 16, nonce_tpm, 32,
                                    TPMA_SESSION_CONTINUESESSION, hmac);
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
    cb_be32(&c, h_vmk);
    cb_auth_session(&c, psess, nonce_caller, 16, TPMA_SESSION_CONTINUESESSION, hmac, 32);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_AUTH_FAIL);

    hv_win_tpm_compute_session_hmac(pin2, 6, cp_hash, nonce_caller, 16, nonce_tpm, 32, 0u, hmac);
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
    cb_be32(&c, h_vmk);
    cb_auth_session(&c, psess, nonce_caller, 16, 0u, hmac, 32);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    CHECK(memcmp(rsp + 16, vmk, 32) == 0);
    tpm_flush(&tpm, h_vmk);

    /* 4. PolicyOR(Branch A = PolicyPCR(7), Branch B = PolicySecret(TPM_RH_OWNER)) */
    uint8_t branch_a[32], branch_b[32], or_policy[32];
    trial = tpm_start_session(&tpm, TPM_SE_TRIAL, NULL);
    CHECK(tpm_policy_pcr(&tpm, trial, NULL, 0, (1u << 7)) == TPM_RC_SUCCESS);
    tpm_policy_get_digest(&tpm, trial, branch_a);

    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_RESTART);
    cb_be32(&c, trial);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);

    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_POLICY_SECRET);
    cb_be32(&c, TPM_RH_OWNER);
    cb_be32(&c, trial);
    cb_auth_pw(&c, NULL, 0);
    cb_be16(&c, 0u); /* nonceTPM */
    cb_be16(&c, 0u); /* cpHashA */
    cb_be16(&c, 0u); /* policyRef */
    cb_be32(&c, 0u); /* expiration */
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    tpm_policy_get_digest(&tpm, trial, branch_b);

    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_OR);
    cb_be32(&c, trial);
    cb_be32(&c, 2u);
    cb_tpm2b(&c, branch_a, 32);
    cb_tpm2b(&c, branch_b, 32);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    tpm_policy_get_digest(&tpm, trial, or_policy);
    tpm_flush(&tpm, trial);

    tpm_create_sealed_vmk(&tpm, srk, NULL, 0, vmk, 32, or_policy, TPMA_OBJECT_FIXEDTPM, priv,
                          &priv_len, pub, &pub_len);
    CHECK(tpm_load_obj(&tpm, srk, priv, priv_len, pub, pub_len, &h_vmk, NULL) == TPM_RC_SUCCESS);

    /* Unseal via Branch B (PolicySecret -> PolicyOR) MUST succeed */
    psess = tpm_start_session(&tpm, TPM_SE_POLICY, NULL);
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_POLICY_SECRET);
    cb_be32(&c, TPM_RH_OWNER);
    cb_be32(&c, psess);
    cb_auth_pw(&c, NULL, 0);
    cb_be16(&c, 0u);
    cb_be16(&c, 0u);
    cb_be16(&c, 0u);
    cb_be32(&c, 0u);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);

    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_POLICY_OR);
    cb_be32(&c, psess);
    cb_be32(&c, 2u);
    cb_tpm2b(&c, branch_a, 32);
    cb_tpm2b(&c, branch_b, 32);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);

    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_UNSEAL);
    cb_be32(&c, h_vmk);
    cb_auth_session(&c, psess, NULL, 0, 0u, NULL, 0);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    CHECK(memcmp(rsp + 16, vmk, 32) == 0);

    hv_win_tpm_wipe(&tpm);
}

/* ============================================================================
 * Suite 6: TPM2_Sign, TPM2_Quote Verify, TPM2_ECDH_ZGen, ContextSave/Load, CRB
 * ============================================================================ */

static void test_hello_sign_quote_ecdh_context_and_crb(void)
{
    mock_entropy_t me = { 0xCAFE123456789ABCULL, 4000ULL, 2222ULL, true, false };
    hv_drbg_entropy_ops_t ops = { mock_read_rndr, mock_read_cnt, mock_read_pmu, &me };
    hv_win_tpm_ctx_t tpm;
    CHECK(hv_win_tpm_init(&tpm, HV_WIN_BUILD_PROD, g_machine_ikm, sizeof(g_machine_ikm), &ops) ==
          0);
    tpm_startup_clear(&tpm);

    uint8_t m0[32], m7[32];
    hv_sha256((const uint8_t *)"UEFI-PCR0", 9, m0);
    hv_sha256((const uint8_t *)"SB-PCR7", 7, m7);
    tpm_pcr_extend(&tpm, 0, m0);
    tpm_pcr_extend(&tpm, 7, m7);

    uint32_t srk_attrs = TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT |
                         TPMA_OBJECT_SENSITIVEDATAORIGIN | TPMA_OBJECT_USERWITHAUTH |
                         TPMA_OBJECT_RESTRICTED | TPMA_OBJECT_DECRYPT;
    uint32_t srk = tpm_create_primary_ecc(&tpm, TPM_RH_OWNER, srk_attrs, NULL, NULL);

    /* 1. Create P-256 AIK signing key under SRK */
    cmd_buf_t c;
    uint8_t rsp[1536];
    size_t rlen = 0;
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_CREATE);
    cb_be32(&c, srk);
    cb_auth_pw(&c, NULL, 0);
    cb_be16(&c, 4u);
    cb_be16(&c, 0u);
    cb_be16(&c, 0u);
    uint8_t ecc_tmpl[32];
    size_t tp = 0;
    put_be16(ecc_tmpl + tp, TPM_ALG_ECC);
    tp += 2;
    put_be16(ecc_tmpl + tp, TPM_ALG_SHA256);
    tp += 2;
    put_be32(ecc_tmpl + tp, TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_SENSITIVEDATAORIGIN |
                                TPMA_OBJECT_USERWITHAUTH | TPMA_OBJECT_SIGN_ENCRYPT |
                                TPMA_OBJECT_DECRYPT);
    tp += 4;
    put_be16(ecc_tmpl + tp, 0u);
    tp += 2;
    put_be16(ecc_tmpl + tp, TPM_ALG_NULL);
    tp += 2;
    put_be16(ecc_tmpl + tp, TPM_ALG_ECDSA);
    tp += 2;
    put_be16(ecc_tmpl + tp, TPM_ALG_SHA256);
    tp += 2;
    put_be16(ecc_tmpl + tp, TPM_ECC_NIST_P256);
    tp += 2;
    put_be16(ecc_tmpl + tp, TPM_ALG_NULL);
    tp += 2;
    put_be16(ecc_tmpl + tp, 0u);
    tp += 2;
    put_be16(ecc_tmpl + tp, 0u);
    tp += 2;
    cb_tpm2b(&c, ecc_tmpl, (uint16_t)tp);
    cb_be16(&c, 0u);
    cb_be32(&c, 0u);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);

    size_t rp = 14;
    uint16_t aik_priv_len = be16(rsp + rp);
    rp += 2;
    uint8_t aik_priv[512];
    memcpy(aik_priv, rsp + rp, aik_priv_len);
    rp += aik_priv_len;
    uint16_t aik_pub_len = be16(rsp + rp);
    rp += 2;
    uint8_t aik_pub[256];
    memcpy(aik_pub, rsp + rp, aik_pub_len);

    /* Extract P-256 public point (qx, qy) from tail of aik_pub */
    const uint8_t *aik_qx = aik_pub + aik_pub_len - 66u;
    const uint8_t *aik_qy = aik_pub + aik_pub_len - 32u;
    CHECK(hv_p256_point_is_on_curve(aik_qx, aik_qy));

    uint32_t h_aik = 0;
    CHECK(tpm_load_obj(&tpm, srk, aik_priv, aik_priv_len, aik_pub, aik_pub_len, &h_aik, NULL) ==
          TPM_RC_SUCCESS);

    /* 2. TPM2_Sign + real P-256 ECDSA verify */
    uint8_t hello_digest[32];
    hv_sha256((const uint8_t *)"WINDOWS-HELLO-CHALLENGE-NONCE", 29, hello_digest);
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_SIGN);
    cb_be32(&c, h_aik);
    cb_auth_pw(&c, NULL, 0);
    cb_tpm2b(&c, hello_digest, 32);
    cb_be16(&c, TPM_ALG_ECDSA);
    cb_be16(&c, TPM_ALG_SHA256);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    CHECK(be16(rsp + 14) == TPM_ALG_ECDSA && be16(rsp + 16) == TPM_ALG_SHA256);
    CHECK(be16(rsp + 18) == 32u && be16(rsp + 52) == 32u);
    CHECK(hv_p256_ecdsa_verify(aik_qx, aik_qy, hello_digest, rsp + 20, rsp + 54));

    /* 3. TPM2_Quote over PCR 0 + 7 -> parse TPMS_ATTEST & verify P-256 ECDSA signature */
    const uint8_t qnonce[] = "ATTEST-NONCE-123";
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_QUOTE);
    cb_be32(&c, h_aik);
    cb_auth_pw(&c, NULL, 0);
    cb_tpm2b(&c, qnonce, 16);
    cb_be16(&c, TPM_ALG_ECDSA);
    cb_be16(&c, TPM_ALG_SHA256);
    cb_be32(&c, 1u);
    cb_be16(&c, TPM_ALG_SHA256);
    cb_u8(&c, 3u);
    cb_u8(&c, 0x81u); /* PCR 0 + PCR 7 */
    cb_u8(&c, 0x00u);
    cb_u8(&c, 0x00u);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);

    size_t qp = 14;
    uint16_t attest_len = be16(rsp + qp);
    qp += 2;
    const uint8_t *attest = rsp + qp;
    qp += attest_len;
    CHECK(be32(attest + 0) == TPM_GENERATED_VALUE);
    CHECK(be16(attest + 4) == TPM_ST_ATTEST_QUOTE);
    CHECK(be16(rsp + qp) == TPM_ALG_ECDSA && be16(rsp + qp + 2) == TPM_ALG_SHA256);
    uint8_t attest_hash[32];
    hv_sha256(attest, attest_len, attest_hash);
    CHECK(hv_p256_ecdsa_verify(aik_qx, aik_qy, attest_hash, rsp + qp + 6, rsp + qp + 40));

    /* 4. TPM2_ECDH_ZGen: verify d_A * Q_B == d_B * Q_A and reject off-curve peer point */
    uint8_t peer_d[32], peer_qx[32], peer_qy[32], expected_zx[32], expected_zy[32];
    hex_to_bytes("11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff", peer_d, 32);
    CHECK(hv_p256_scalarmult_base(peer_d, peer_qx, peer_qy));
    CHECK(hv_p256_scalarmult(peer_d, aik_qx, aik_qy, expected_zx, expected_zy));

    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_ECDH_ZGEN);
    cb_be32(&c, h_aik);
    cb_auth_pw(&c, NULL, 0);
    cb_be16(&c, 68u);
    cb_tpm2b(&c, peer_qx, 32);
    cb_tpm2b(&c, peer_qy, 32);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    CHECK(be16(rsp + 14) == 68u && be16(rsp + 16) == 32u && be16(rsp + 50) == 32u);
    CHECK(memcmp(rsp + 18, expected_zx, 32) == 0 && memcmp(rsp + 52, expected_zy, 32) == 0);

    peer_qy[31] ^= 0x01u; /* Off-curve point MUST fail with TPM_RC_ECC_POINT */
    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_ECDH_ZGEN);
    cb_be32(&c, h_aik);
    cb_auth_pw(&c, NULL, 0);
    cb_be16(&c, 68u);
    cb_tpm2b(&c, peer_qx, 32);
    cb_tpm2b(&c, peer_qy, 32);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_ECC_POINT);

    /* 5. TPM2_ContextSave -> FlushContext -> ContextLoad -> TPM2_Sign still works */
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_CONTEXT_SAVE);
    cb_be32(&c, h_aik);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint8_t saved_ctx[1536];
    size_t saved_ctx_len = rlen - 10u;
    memcpy(saved_ctx, rsp + 10, saved_ctx_len);

    tpm_flush(&tpm, h_aik);

    /* Tampered context blob MUST fail TPM2_ContextLoad with TPM_RC_INTEGRITY */
    uint8_t bad_ctx[1536];
    memcpy(bad_ctx, saved_ctx, saved_ctx_len);
    bad_ctx[saved_ctx_len - 4] ^= 0x40u;
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_CONTEXT_LOAD);
    cb_bytes(&c, bad_ctx, saved_ctx_len);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_INTEGRITY);

    /* Valid ContextLoad restores key and signs cleanly */
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_CONTEXT_LOAD);
    cb_bytes(&c, saved_ctx, saved_ctx_len);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint32_t h_aik_reloaded = be32(rsp + 10);

    cb_begin(&c, TPM_ST_SESSIONS, TPM_CC_SIGN);
    cb_be32(&c, h_aik_reloaded);
    cb_auth_pw(&c, NULL, 0);
    cb_tpm2b(&c, hello_digest, 32);
    cb_be16(&c, TPM_ALG_ECDSA);
    cb_be16(&c, TPM_ALG_SHA256);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    CHECK(hv_p256_ecdsa_verify(aik_qx, aik_qy, hello_digest, rsp + 20, rsp + 54));

    /* 5b. TPM2_ContextSave/Load for a Policy Session + TPM_CAP_COMMANDS ascending check */
    uint32_t ps = tpm_start_session(&tpm, TPM_SE_POLICY, NULL);
    CHECK(tpm_policy_pcr(&tpm, ps, NULL, 0, (1u << 7)) == TPM_RC_SUCCESS);
    uint8_t dig_before[32], dig_after[32];
    tpm_policy_get_digest(&tpm, ps, dig_before);

    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_CONTEXT_SAVE);
    cb_be32(&c, ps);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    size_t ps_blob_len = rlen - 10u;
    memcpy(saved_ctx, rsp + 10, ps_blob_len);
    tpm_flush(&tpm, ps);

    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_CONTEXT_LOAD);
    cb_bytes(&c, saved_ctx, ps_blob_len);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint32_t ps_reloaded = be32(rsp + 10);
    tpm_policy_get_digest(&tpm, ps_reloaded, dig_after);
    CHECK(memcmp(dig_before, dig_after, 32) == 0);
    tpm_flush(&tpm, ps_reloaded);

    /* TPM_CAP_COMMANDS strictly ascending invariant */
    cb_begin(&c, TPM_ST_NO_SESSIONS, TPM_CC_GET_CAPABILITY);
    cb_be32(&c, TPM_CAP_COMMANDS);
    cb_be32(&c, 0x00000100u);
    cb_be32(&c, 64u);
    CHECK(cb_exec(&tpm, &c, rsp, sizeof(rsp), &rlen) == TPM_RC_SUCCESS);
    uint32_t cmd_cnt = be32(rsp + 15);
    CHECK(cmd_cnt >= 25u);
    uint32_t prev_cc = 0u;
    for (uint32_t i = 0; i < cmd_cnt; i++) {
        uint32_t cc_val = be32(rsp + 19 + i * 4u);
        CHECK(cc_val > prev_cc);
        prev_cc = cc_val;
    }

    /* 6. CRB MMIO at canonical 0x0F4000000 (size 0x5000); legacy 0xF4010000 MUST fail */
    uint64_t mv = 0;
    CHECK(!hv_win_tpm_mmio_access(&tpm, 0x0F4010000ULL, &mv, false, 2));
    mv = TPM_LOC_CTRL_REQUEST_ACCESS;
    CHECK(hv_win_tpm_mmio_access(&tpm, HV_WIN_TPM_CRB_BASE + TPM_CRB_REG_LOC_CTRL, &mv, true, 2));
    CHECK(hv_win_tpm_mmio_access(&tpm, HV_WIN_TPM_CRB_BASE + TPM_CRB_REG_LOC_STS, &mv, false, 2));
    CHECK(mv == TPM_LOC_STS_GRANTED);

    /* Submit TPM2_GetRandom(32) via CRB DATA_BUF + CTRL_START */
    uint8_t gr_cmd[12] = { 0x80, 0x01, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x01, 0x7B, 0x00, 0x20 };
    for (size_t i = 0; i < sizeof(gr_cmd); i++) {
        uint64_t b = gr_cmd[i];
        CHECK(hv_win_tpm_mmio_access(&tpm, HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF + i, &b,
                                     true, 0));
    }
    mv = TPM_CRB_START_START;
    CHECK(hv_win_tpm_mmio_access(&tpm, HV_WIN_TPM_CRB_BASE + TPM_CRB_REG_CTRL_START, &mv, true, 2));
    CHECK(hv_win_tpm_mmio_access(&tpm, HV_WIN_TPM_CRB_BASE + TPM_CRB_REG_CTRL_START, &mv, false,
                                 2));
    CHECK(mv == 0ULL);
    uint8_t gr_rsp[44];
    for (size_t i = 0; i < sizeof(gr_rsp); i++) {
        uint64_t b = 0;
        CHECK(hv_win_tpm_mmio_access(&tpm, HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF + i, &b,
                                     false, 0));
        gr_rsp[i] = (uint8_t)b;
    }
    CHECK(be32(gr_rsp + 2) == 44u && be32(gr_rsp + 6) == TPM_RC_SUCCESS &&
          be16(gr_rsp + 10) == 32u);

    hv_win_tpm_wipe(&tpm);
}

/* ============================================================================
 * Suite 7: HVC 0xC6000038 Lockdown in BETA & PROD vs DEV
 * ============================================================================ */

static void test_hvc_c6000038_lockdown(void)
{
    mock_entropy_t me = { 0x13579BDF2468ACE0ULL, 5000ULL, 3333ULL, true, false };
    hv_drbg_entropy_ops_t ops = { mock_read_rndr, mock_read_cnt, mock_read_pmu, &me };
    uint8_t buf[HV_WIN_TPM_VAULT_MAX_SIZE];
    uint64_t x1 = 0;

    /* PROD profile: OP_EXPORT and OP_IMPORT MUST be hard-denied (-13) */
    hv_win_tpm_ctx_t tpm;
    CHECK(hv_win_tpm_init(&tpm, HV_WIN_BUILD_PROD, g_machine_ikm, sizeof(g_machine_ikm), &ops) ==
          0);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_QUERY, NULL, 0, &x1) == HV_WIN_TPM_HVC_OK);
    CHECK((x1 & HV_WIN_TPM_CAP_LEGACY_NV_LOCKED) != 0ULL);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_EXPORT, buf, sizeof(buf), &x1) ==
          HV_WIN_TPM_HVC_ERR_DENIED);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_IMPORT, buf, sizeof(buf), &x1) ==
          HV_WIN_TPM_HVC_ERR_DENIED);
    hv_win_tpm_wipe(&tpm);

    /* BETA profile: OP_EXPORT and OP_IMPORT MUST ALSO be hard-denied (-13) */
    CHECK(hv_win_tpm_init(&tpm, HV_WIN_BUILD_BETA, g_machine_ikm, sizeof(g_machine_ikm), &ops) ==
          0);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_QUERY, NULL, 0, &x1) == HV_WIN_TPM_HVC_OK);
    CHECK((x1 & HV_WIN_TPM_CAP_LEGACY_NV_LOCKED) != 0ULL);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_EXPORT, buf, sizeof(buf), &x1) ==
          HV_WIN_TPM_HVC_ERR_DENIED);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_IMPORT, buf, sizeof(buf), &x1) ==
          HV_WIN_TPM_HVC_ERR_DENIED);
    hv_win_tpm_wipe(&tpm);

    /* DEV profile: OP_EXPORT and OP_IMPORT succeed for tethered dev bring-up */
    CHECK(hv_win_tpm_init(&tpm, HV_WIN_BUILD_DEV, g_machine_ikm, sizeof(g_machine_ikm), &ops) == 0);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_QUERY, NULL, 0, &x1) == HV_WIN_TPM_HVC_OK);
    CHECK((x1 & HV_WIN_TPM_CAP_LEGACY_NV_LOCKED) == 0ULL);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_EXPORT, buf, sizeof(buf), &x1) ==
          HV_WIN_TPM_HVC_OK);
    CHECK(x1 > HV_WIN_TPM_VAULT_HDR_SIZE);
    CHECK(hv_win_tpm_hvc_nv(&tpm, HV_WIN_TPM_NV_OP_IMPORT, buf, (size_t)x1, NULL) ==
          HV_WIN_TPM_HVC_OK);
    hv_win_tpm_wipe(&tpm);
}

int main(void)
{
    RUN_TEST(test_drbg_nist_and_health);
    RUN_TEST(test_aead_and_p256_kat);
    RUN_TEST(test_separate_hierarchy_seeds);
    RUN_TEST(test_bitlocker_vmk_5x_cold_reboot_and_tamper);
    RUN_TEST(test_pin_policy_or_secret_and_change_auth);
    RUN_TEST(test_hello_sign_quote_ecdh_context_and_crb);
    RUN_TEST(test_hvc_c6000038_lockdown);

    printf("ALL %d/%d fTPM BitLocker suites PASSED (%d assertions)\n", g_tests_passed, g_tests_run,
           g_assertions);
    return 0;
}
