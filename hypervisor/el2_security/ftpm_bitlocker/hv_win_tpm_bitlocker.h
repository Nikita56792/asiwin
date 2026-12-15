/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_tpm_bitlocker.h — Wave 12 Phase 2 EL2 BitLocker + Windows Hello
 * fTPM 2.0 Command Engine, NIST P-256 ECC/ECDSA/ECDH, ChaCha20-Poly1305 AEAD,
 * Separate HKDF Hierarchy Seeds (EPS/SPS/PPS), ATPM v2 Vault Serialization,
 * and HVC 0xC6000038 BETA/PROD Lockdown.
 *
 * Canonical ABI constants (specs/platform_abi.json):
 *   HV_WIN_TPM_CRB_BASE = 0x0F4000000ULL (size 0x5000, 5 localities)
 *   HV_WIN_HVC_TPM_NV   = 0xC6000038ULL  (export/import disabled in BETA/PROD)
 *
 * Freestanding C11: zero heap, zero floating-point, zero libc dependencies.
 */

#ifndef HV_WIN_TPM_BITLOCKER_H
#define HV_WIN_TPM_BITLOCKER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hv_win_drbg.h"

/* ============================================================================
 * Canonical AsiWin Platform ABI Constants
 * ============================================================================ */

#define HV_WIN_TPM_CRB_BASE         0x0F4000000ULL
#define HV_WIN_TPM_CRB_SIZE         0x5000ULL
#define HV_WIN_TPM_LOCALITY_SIZE    0x1000ULL
#define HV_WIN_TPM_DATA_BUF_OFF     0x80u
#define HV_WIN_TPM_DATA_BUF_SIZE    0xF80u

#define HV_WIN_HVC_TPM_NV           0xC6000038ULL
#define HV_WIN_TPM_NV_OP_QUERY      0ULL
#define HV_WIN_TPM_NV_OP_EXPORT     1ULL
#define HV_WIN_TPM_NV_OP_IMPORT     2ULL

#define HV_WIN_TPM_HVC_OK           0LL
#define HV_WIN_TPM_HVC_ERR_INVAL    (-22LL)
#define HV_WIN_TPM_HVC_ERR_DENIED   (-13LL)
#define HV_WIN_TPM_HVC_ERR_NOSPC    (-28LL)
#define HV_WIN_TPM_HVC_ERR_IO       (-5LL)

#define HV_WIN_TPM_CAP_VAULT_AEAD       (1ULL << 0)
#define HV_WIN_TPM_CAP_LEGACY_NV_LOCKED (1ULL << 1)

/* Build security profile (mirrors ASISIG00 build_profile) */
typedef enum {
    HV_WIN_BUILD_DEV = 0,
    HV_WIN_BUILD_BETA = 1,
    HV_WIN_BUILD_PROD = 2
} hv_win_build_profile_t;

/* ============================================================================
 * TCG TPM 2.0 Protocol Constants
 * ============================================================================ */

#define TPM_ST_NO_SESSIONS          0x8001u
#define TPM_ST_SESSIONS             0x8002u
#define TPM_ST_ATTEST_QUOTE         0x8018u
#define TPM_ST_CREATION             0x8021u
#define TPM_ST_VERIFIED             0x8022u
#define TPM_ST_AUTH_SECRET          0x8023u
#define TPM_ST_HASHCHECK            0x8024u
#define TPM_GENERATED_VALUE         0xFF544347u

#define TPM_SU_CLEAR                0x0000u
#define TPM_SU_STATE                0x0001u

/* Algorithms */
#define TPM_ALG_RSA                 0x0001u
#define TPM_ALG_SHA1                0x0004u
#define TPM_ALG_HMAC                0x0005u
#define TPM_ALG_AES                 0x0006u
#define TPM_ALG_KEYEDHASH           0x0008u
#define TPM_ALG_SHA256              0x000Bu
#define TPM_ALG_NULL                0x0010u
#define TPM_ALG_ECDSA               0x0018u
#define TPM_ALG_ECDH                0x0019u
#define TPM_ALG_ECC                 0x0023u
#define TPM_ALG_CFB                 0x0043u
#define TPM_ECC_NIST_P256           0x0003u

/* Session types */
#define TPM_SE_HMAC                 0x00u
#define TPM_SE_POLICY               0x01u
#define TPM_SE_TRIAL                0x03u

/* Permanent & Range Handles */
#define TPM_RH_OWNER                0x40000001u
#define TPM_RH_NULL                 0x40000007u
#define TPM_RS_PW                   0x40000009u
#define TPM_RH_LOCKOUT              0x4000000Au
#define TPM_RH_ENDORSEMENT          0x4000000Bu
#define TPM_RH_PLATFORM             0x4000000Cu

#define TPM_HT_HMAC_SESSION         0x02000000u
#define TPM_HT_POLICY_SESSION       0x03000000u
#define TPM_HT_TRANSIENT            0x80000000u
#define TPM_HT_PERSISTENT           0x81000000u
#define TPM_HT_MASK                 0xFF000000u

/* Object attributes (TPMA_OBJECT) */
#define TPMA_OBJECT_FIXEDTPM            (1u << 1)
#define TPMA_OBJECT_FIXEDPARENT         (1u << 4)
#define TPMA_OBJECT_SENSITIVEDATAORIGIN (1u << 5)
#define TPMA_OBJECT_USERWITHAUTH        (1u << 6)
#define TPMA_OBJECT_ADMINWITHPOLICY     (1u << 7)
#define TPMA_OBJECT_NODA                (1u << 10)
#define TPMA_OBJECT_RESTRICTED          (1u << 16)
#define TPMA_OBJECT_DECRYPT             (1u << 17)
#define TPMA_OBJECT_SIGN_ENCRYPT        (1u << 18)

/* Session attributes */
#define TPMA_SESSION_CONTINUESESSION    (1u << 0)

/* Command codes (strictly ascending) */
#define TPM_CC_EVICT_CONTROL        0x00000120u
#define TPM_CC_CREATE_PRIMARY       0x00000131u
#define TPM_CC_SELF_TEST            0x00000143u
#define TPM_CC_STARTUP              0x00000144u
#define TPM_CC_SHUTDOWN             0x00000145u
#define TPM_CC_OBJECT_CHANGE_AUTH   0x00000150u
#define TPM_CC_POLICY_SECRET        0x00000151u
#define TPM_CC_CREATE               0x00000153u
#define TPM_CC_ECDH_ZGEN            0x00000154u
#define TPM_CC_LOAD                 0x00000157u
#define TPM_CC_QUOTE                0x00000158u
#define TPM_CC_SIGN                 0x0000015Du
#define TPM_CC_UNSEAL               0x0000015Eu
#define TPM_CC_CONTEXT_LOAD         0x00000161u
#define TPM_CC_CONTEXT_SAVE         0x00000162u
#define TPM_CC_FLUSH_CONTEXT        0x00000165u
#define TPM_CC_POLICY_AUTH_VALUE    0x0000016Bu
#define TPM_CC_POLICY_OR            0x00000171u
#define TPM_CC_READ_PUBLIC          0x00000173u
#define TPM_CC_START_AUTH_SESSION   0x00000176u
#define TPM_CC_GET_CAPABILITY       0x0000017Au
#define TPM_CC_GET_RANDOM           0x0000017Bu
#define TPM_CC_PCR_READ             0x0000017Eu
#define TPM_CC_POLICY_PCR           0x0000017Fu
#define TPM_CC_POLICY_RESTART       0x00000180u
#define TPM_CC_PCR_EXTEND           0x00000182u
#define TPM_CC_POLICY_GET_DIGEST    0x00000189u

/* Response codes */
#define TPM_RC_SUCCESS              0x00000000u
#define TPM_RC_TAG                  0x0000001Eu
#define TPM_RC_ATTRIBUTES           0x00000082u
#define TPM_RC_VALUE                0x00000084u
#define TPM_RC_HIERARCHY            0x00000085u
#define TPM_RC_TYPE                 0x0000008Au
#define TPM_RC_HANDLE               0x0000008Bu
#define TPM_RC_SCHEME               0x00000092u
#define TPM_RC_SIZE                 0x00000095u
#define TPM_RC_INSUFFICIENT         0x0000009Au
#define TPM_RC_KEY                  0x0000009Cu
#define TPM_RC_INTEGRITY            0x0000009Fu
#define TPM_RC_ECC_POINT            0x000000A7u
#define TPM_RC_INITIALIZE           0x00000100u
#define TPM_RC_FAILURE              0x00000101u
#define TPM_RC_PCR_CHANGED          0x00000127u
#define TPM_RC_AUTH_UNAVAILABLE     0x0000012Fu
#define TPM_RC_COMMAND_SIZE         0x00000142u
#define TPM_RC_COMMAND_CODE         0x00000143u
#define TPM_RC_AUTH_FAIL            0x0000098Eu /* TPM_RC_S | TPM_RC_1 | (RC_FMT1 + 0x0E) */
#define TPM_RC_POLICY_FAIL          0x0000099Du /* TPM_RC_S | TPM_RC_1 | (RC_FMT1 + 0x1D) */
#define TPM_RC_OBJECT_MEMORY        0x00000902u
#define TPM_RC_SESSION_MEMORY       0x00000903u
#define TPM_RC_MEMORY               0x00000904u
#define TPM_RC_NV_DEFINED           0x0000014Cu

/* Capabilities */
#define TPM_CAP_ALGS                0x00000000u
#define TPM_CAP_HANDLES             0x00000001u
#define TPM_CAP_COMMANDS            0x00000002u
#define TPM_CAP_PCRS                0x00000005u
#define TPM_CAP_TPM_PROPERTIES      0x00000006u

/* CRB MMIO registers (per locality) */
#define TPM_CRB_REG_LOC_STATE       0x00u
#define TPM_CRB_REG_LOC_CTRL        0x08u
#define TPM_CRB_REG_LOC_STS         0x0Cu
#define TPM_CRB_REG_INTF_ID         0x30u
#define TPM_CRB_REG_CTRL_REQ        0x40u
#define TPM_CRB_REG_CTRL_STS        0x44u
#define TPM_CRB_REG_CTRL_CANCEL     0x48u
#define TPM_CRB_REG_CTRL_START      0x4Cu
#define TPM_CRB_REG_CTRL_CMD_SIZE   0x58u
#define TPM_CRB_REG_CTRL_CMD_LADDR  0x5Cu
#define TPM_CRB_REG_CTRL_CMD_HADDR  0x60u
#define TPM_CRB_REG_CTRL_RSP_SIZE   0x64u
#define TPM_CRB_REG_CTRL_RSP_ADDR   0x68u

#define TPM_LOC_STATE_ESTABLISHED   (1u << 0)
#define TPM_LOC_STATE_ASSIGNED      (1u << 1)
#define TPM_LOC_STATE_REG_VALID     (1u << 7)
#define TPM_LOC_CTRL_REQUEST_ACCESS (1u << 0)
#define TPM_LOC_CTRL_RELINQUISH     (1u << 1)
#define TPM_LOC_CTRL_SEIZE          (1u << 2)
#define TPM_LOC_STS_GRANTED         (1u << 0)
#define TPM_LOC_STS_BEEN_SEIZED     (1u << 1)
#define TPM_CRB_REQ_CMD_READY       (1u << 0)
#define TPM_CRB_REQ_GO_IDLE         (1u << 1)
#define TPM_CRB_STS_IDLE            (1u << 1)
#define TPM_CRB_START_START         (1u << 0)

/* ============================================================================
 * Capacity & Persistence Constants
 * ============================================================================ */

#define HV_WIN_TPM_PCR_COUNT        24u
#define HV_WIN_TPM_MAX_TRANSIENT    8u
#define HV_WIN_TPM_MAX_PERSISTENT   8u
#define HV_WIN_TPM_MAX_SESSIONS     8u
#define HV_WIN_TPM_MAX_PUBLIC_LEN   256u
#define HV_WIN_TPM_MAX_SEALED_LEN   128u
#define HV_WIN_TPM_MAX_AUTH_LEN     64u
#define HV_WIN_TPM_MAX_RANDOM       64u

#define HV_WIN_TPM_VAULT_MAGIC      0x4D505441u /* "ATPM" LE */
#define HV_WIN_TPM_VAULT_VERSION    2u
#define HV_WIN_TPM_VAULT_HDR_SIZE   64u
#define HV_WIN_TPM_VAULT_MAX_SIZE   16384u

/* ============================================================================
 * Self-Contained ChaCha20-Poly1305 AEAD (RFC 8439) & NIST P-256 ECC/ECDSA
 * ============================================================================ */

void hv_chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12],
                                  const uint8_t *aad, size_t aad_len, const uint8_t *pt,
                                  size_t pt_len, uint8_t *ct, uint8_t tag[16]);

bool hv_chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12],
                                  const uint8_t *aad, size_t aad_len, const uint8_t *ct,
                                  size_t ct_len, const uint8_t tag[16], uint8_t *pt);

bool hv_p256_point_is_on_curve(const uint8_t x[32], const uint8_t y[32]);

bool hv_p256_scalarmult_base(const uint8_t d[32], uint8_t out_x[32], uint8_t out_y[32]);

bool hv_p256_scalarmult(const uint8_t d[32], const uint8_t px[32], const uint8_t py[32],
                        uint8_t out_x[32], uint8_t out_y[32]);

bool hv_p256_ecdsa_sign_k(const uint8_t d[32], const uint8_t hash[32], const uint8_t k[32],
                          uint8_t out_r[32], uint8_t out_s[32]);

bool hv_p256_ecdsa_sign(hv_drbg_ctx_t *drbg, const uint8_t d[32], const uint8_t hash[32],
                        uint8_t out_r[32], uint8_t out_s[32]);

bool hv_p256_ecdsa_verify(const uint8_t qx[32], const uint8_t qy[32], const uint8_t hash[32],
                          const uint8_t r[32], const uint8_t s[32]);

/* ============================================================================
 * TPM 2.0 Internal State Structures (Zero Heap, Fixed Size)
 * ============================================================================ */

typedef struct {
    bool in_use;
    uint32_t handle;
    uint32_t hierarchy;
    uint16_t type;       /* TPM_ALG_ECC or TPM_ALG_KEYEDHASH */
    uint16_t name_alg;   /* TPM_ALG_SHA256 */
    uint32_t attributes; /* TPMA_OBJECT */
    uint16_t public_len;
    uint8_t public_area[HV_WIN_TPM_MAX_PUBLIC_LEN];
    uint16_t name_len;
    uint8_t name[34]; /* 2-byte alg + 32-byte SHA-256 */
    uint16_t auth_policy_len;
    uint8_t auth_policy[32];
    uint16_t auth_value_len;
    uint8_t auth_value[HV_WIN_TPM_MAX_AUTH_LEN];
    uint8_t seed_value[32]; /* For storage parents / unique derivation */
    uint8_t ecc_priv[32];   /* NIST P-256 private scalar d (if type == TPM_ALG_ECC) */
    uint8_t ecc_pub_x[32];
    uint8_t ecc_pub_y[32];
    uint16_t sealed_len;
    uint8_t sealed_data[HV_WIN_TPM_MAX_SEALED_LEN]; /* If type == TPM_ALG_KEYEDHASH */
} hv_tpm_object_t;

typedef struct {
    bool in_use;
    uint32_t handle;
    uint8_t session_type; /* TPM_SE_HMAC / TPM_SE_POLICY / TPM_SE_TRIAL */
    uint16_t auth_hash;   /* TPM_ALG_SHA256 */
    uint8_t nonce_tpm[32];
    uint16_t nonce_tpm_len;
    uint8_t policy_digest[32];
    bool is_auth_value_needed;
    bool pcr_bound;
    uint32_t pcr_update_counter;
} hv_tpm_session_t;

typedef struct {
    bool initialized;
    bool started;
    bool state_saved;
    hv_win_build_profile_t build_profile;

    /* Separate 256-bit hierarchy primary seeds derived via HKDF-SHA256 */
    uint8_t eps[32];            /* Endorsement Primary Seed */
    uint8_t sps[32];            /* Storage Primary Seed */
    uint8_t pps[32];            /* Platform Primary Seed */
    uint8_t vault_aead_key[32]; /* ChaCha20-Poly1305 key for ATPM v2 */
    uint8_t seed_fingerprint[32];
    uint8_t context_key[32];    /* Boot-ephemeral ContextSave/Load key */
    uint64_t context_counter;

    /* NIST SP 800-90A HMAC-SHA256-DRBG */
    hv_drbg_ctx_t drbg;

    /* Persistent counters & auth values */
    uint64_t vault_epoch;
    uint32_t reset_count;
    uint32_t restart_count;
    uint32_t pcr_update_counter;
    uint32_t da_failed_tries;
    uint64_t clock_ms;

    uint16_t owner_auth_len;
    uint8_t owner_auth[HV_WIN_TPM_MAX_AUTH_LEN];
    uint16_t endorse_auth_len;
    uint8_t endorse_auth[HV_WIN_TPM_MAX_AUTH_LEN];
    uint16_t lockout_auth_len;
    uint8_t lockout_auth[HV_WIN_TPM_MAX_AUTH_LEN];

    /* 24 SHA-256 PCRs (volatile across cold boots; preserved across Shutdown(STATE)) */
    uint8_t pcrs[HV_WIN_TPM_PCR_COUNT][32];

    /* Object & Session tables */
    hv_tpm_object_t transient[HV_WIN_TPM_MAX_TRANSIENT];
    hv_tpm_object_t persistent[HV_WIN_TPM_MAX_PERSISTENT];
    hv_tpm_session_t sessions[HV_WIN_TPM_MAX_SESSIONS];

    /* CRB MMIO interface state */
    int active_locality;
    uint32_t loc_sts[5];
    uint32_t ctrl_sts;
    uint32_t ctrl_start;
    uint32_t cmd_size;
    uint32_t rsp_size;
    uint8_t data_buf[HV_WIN_TPM_DATA_BUF_SIZE];
} hv_win_tpm_ctx_t;

/* ============================================================================
 * Lifecycle, Command Dispatch, CRB MMIO, Vault AEAD, and HVC Lockdown API
 * ============================================================================ */

/*
 * Initialize EL2 fTPM context:
 *   - Runs hv_drbg_selftest() KAT
 *   - Instantiates NIST SP 800-90A DRBG from entropy ops + machine_ikm
 *   - Derives distinct EPS, SPS, PPS, and vault_aead_key via HKDF-SHA256
 *   - Derives boot-ephemeral context_key for ContextSave/ContextLoad
 */
int hv_win_tpm_init(hv_win_tpm_ctx_t *ctx, hv_win_build_profile_t build_profile,
                    const uint8_t *machine_ikm, size_t machine_ikm_len,
                    const hv_drbg_entropy_ops_t *entropy_ops);

/*
 * Simulate cold reboot (preserves hardware identity & build_profile, wipes PCRs,
 * transient objects, sessions, and rotates context_key; caller then loads ATPM v2).
 */
int hv_win_tpm_cold_reboot(hv_win_tpm_ctx_t *ctx, const uint8_t *machine_ikm,
                           size_t machine_ikm_len, const hv_drbg_entropy_ops_t *entropy_ops);

/* Execute raw big-endian TPM 2.0 command buffer and produce response buffer */
uint32_t hv_win_tpm_execute_cmd(hv_win_tpm_ctx_t *ctx, const uint8_t *cmd, size_t cmd_len,
                                uint8_t *rsp, size_t rsp_cap, size_t *out_rsp_len);

/* CRB MMIO access at HV_WIN_TPM_CRB_BASE (0x0F4000000, size 0x5000) */
bool hv_win_tpm_mmio_access(hv_win_tpm_ctx_t *ctx, uint64_t addr, uint64_t *val, bool is_write,
                            unsigned int size_shift);

/*
 * ATPM v2 AEAD Persistence Serialization (ChaCha20-Poly1305 + monotonic epoch)
 * for ASIWIN_EL2_VAULT.
 */
int hv_win_tpm_vault_save(hv_win_tpm_ctx_t *ctx, uint8_t *out_buf, size_t out_cap,
                          size_t *out_len);

int hv_win_tpm_vault_load(hv_win_tpm_ctx_t *ctx, const uint8_t *blob, size_t blob_len,
                          uint64_t min_epoch);

/*
 * HVC 0xC6000038 handler:
 *   OP_EXPORT (1) and OP_IMPORT (2) are HARD-DENIED in HV_WIN_BUILD_BETA / PROD!
 */
int64_t hv_win_tpm_hvc_nv(hv_win_tpm_ctx_t *ctx, uint64_t op, uint8_t *guest_buf, size_t guest_len,
                          uint64_t *out_x1);

/* Helper to compute TPM 2.0 session HMAC for policy/HMAC auth (Part 1 Sec 19.6.5) */
void hv_win_tpm_compute_session_hmac(const uint8_t *auth_value, size_t auth_value_len,
                                     const uint8_t cp_hash[32], const uint8_t *nonce_caller,
                                     size_t nonce_caller_len, const uint8_t *nonce_tpm,
                                     size_t nonce_tpm_len, uint8_t session_attrs,
                                     uint8_t out_hmac[32]);

/* Cleanly wipe all sensitive key material from ctx */
void hv_win_tpm_wipe(hv_win_tpm_ctx_t *ctx);

#endif /* HV_WIN_TPM_BITLOCKER_H */
