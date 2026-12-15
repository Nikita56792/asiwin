/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_vault.h - Wave 12 Phase 1 ASIWIN_EL2_VAULT 64 MiB Raw-Partition AEAD
 * Storage Engine.
 *
 * Self-contained freestanding C11 cryptography (zero external deps, zero heap,
 * zero FPU, zero banned string calls):
 *   - IEEE 802.3 CRC-32
 *   - FIPS 180-4 SHA-256
 *   - RFC 2104 HMAC-SHA256
 *   - RFC 5869 HKDF-SHA256
 *   - RFC 8439 ChaCha20-Poly1305 AEAD
 *   - Machine-bound master key & domain-separated subkeys (FTPM_NV, UEFI_NVRAM, AB_BOOT_META)
 *   - Double-buffered A/B ping-pong atomic commit with monotonic epoch & power-cut recovery
 */

#ifndef HV_WIN_VAULT_H_
#define HV_WIN_VAULT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Canonical ASIWIN_EL2_VAULT ABI Constants (specs/platform_abi.json)
 * ========================================================================== */

#define HV_VAULT_LBA_SIZE              4096u
#define HV_VAULT_PARTITION_BYTES       (64ULL * 1024ULL * 1024ULL) /* 64 MiB */
#define HV_VAULT_PARTITION_LBAS        (HV_VAULT_PARTITION_BYTES / HV_VAULT_LBA_SIZE) /* 16384 */

#define HV_VAULT_MAGIC_LEN             8u
#define HV_VAULT_MAGIC_BYTES           "ASIVAULT"
#define HV_VAULT_FORMAT_VERSION        1u

#define HV_VAULT_HKDF_SALT             "ASiW-EL2-VAULT-V1"
#define HV_VAULT_HKDF_SALT_LEN         17u

#define HV_VAULT_KEY_BYTES             32u
#define HV_VAULT_NONCE_BYTES           12u
#define HV_VAULT_TAG_BYTES             16u
#define HV_VAULT_SHA256_BYTES          32u
#define HV_VAULT_SLOT_HDR_BYTES        128u
#define HV_VAULT_SLOT_AAD_BYTES        48u /* Header bytes [0x00..0x2F] authenticated as AEAD AAD */

#define HV_VAULT_MAX_PAYLOAD_BYTES     65536u /* 64 KiB max payload per domain commit (zero-heap) */
#define HV_VAULT_MAX_RECORD_BYTES      (HV_VAULT_SLOT_HDR_BYTES + HV_VAULT_MAX_PAYLOAD_BYTES)
#define HV_VAULT_MAX_RECORD_LBAS       ((HV_VAULT_MAX_RECORD_BYTES + HV_VAULT_LBA_SIZE - 1u) / HV_VAULT_LBA_SIZE)

/* Fixed 4 KiB-aligned on-disk slot layout within 64 MiB (16384 LBAs) */
#define HV_VAULT_SUPERBLOCK_A_LBA      0ULL
#define HV_VAULT_SUPERBLOCK_B_LBA      1ULL

#define HV_VAULT_FTPM_SLOT0_LBA        16ULL
#define HV_VAULT_FTPM_SLOT1_LBA        1040ULL
#define HV_VAULT_FTPM_SLOT_LBAS        1024u /* 4 MiB per slot */

#define HV_VAULT_NVRAM_SLOT0_LBA       2064ULL
#define HV_VAULT_NVRAM_SLOT1_LBA       3088ULL
#define HV_VAULT_NVRAM_SLOT_LBAS       1024u /* 4 MiB per slot */

#define HV_VAULT_ABMETA_SLOT0_LBA      4112ULL
#define HV_VAULT_ABMETA_SLOT1_LBA      4368ULL
#define HV_VAULT_ABMETA_SLOT_LBAS      256u  /* 1 MiB per slot */

/* Canonical ASIWIN_EL2_VAULT GPT Type GUID: A51E1200-BA07-4F7D-8C2A-E127A0170001 */
extern const uint8_t HV_VAULT_GPT_TYPE_GUID[16];

/* ==========================================================================
 * Domains, Status Codes & Machine Identity
 * ========================================================================== */

typedef enum hv_vault_domain {
    HV_VAULT_DOMAIN_FTPM_NV      = 1u,
    HV_VAULT_DOMAIN_UEFI_NVRAM   = 2u,
    HV_VAULT_DOMAIN_AB_BOOT_META = 3u
} hv_vault_domain_t;

#define HV_VAULT_DOMAIN_COUNT          3u

typedef enum hv_vault_status {
    HV_VAULT_OK                = 0,
    HV_VAULT_ERR_INVALID_ARG   = -1,
    HV_VAULT_ERR_NOT_INIT      = -2,
    HV_VAULT_ERR_IO            = -3,
    HV_VAULT_ERR_EMPTY         = -4,
    HV_VAULT_ERR_CORRUPT       = -5,
    HV_VAULT_ERR_AUTH_FAILED   = -6,
    HV_VAULT_ERR_ROLLBACK      = -7,
    HV_VAULT_ERR_BUF_TOO_SMALL = -8,
    HV_VAULT_ERR_EPOCH_EXHAUST = -9
} hv_vault_status_t;

typedef struct hv_vault_machine_id {
    uint64_t ecid;
    uint64_t die_id;
    uint32_t board_id;
    char     serial[32];
    size_t   serial_len;
    char     product[32];
    size_t   product_len;
} hv_vault_machine_id_t;

/* Abstract 4 KiB raw-partition block I/O backend (LBAs are partition-relative [0..16383]) */
typedef struct hv_vault_blk_ops {
    bool (*read_lbas)(void *ctx, uint64_t rel_lba, uint32_t count, uint8_t *dst);
    bool (*write_lbas)(void *ctx, uint64_t rel_lba, uint32_t count, const uint8_t *src);
    bool (*flush)(void *ctx);
} hv_vault_blk_ops_t;

typedef struct hv_vault_domain_state {
    uint8_t  key[HV_VAULT_KEY_BYTES];
    uint64_t slot_lba[2];
    uint32_t slot_cap_lbas;
    uint64_t active_epoch;
    uint64_t min_known_epoch;
    uint32_t active_slot;   /* 0 or 1 */
    bool     has_valid_slot;
} hv_vault_domain_state_t;

typedef struct hv_vault_ctx {
    bool                    initialized;
    hv_vault_blk_ops_t      ops;
    void                   *ops_ctx;
    uint8_t                 master_prk[HV_VAULT_KEY_BYTES];
    uint8_t                 master_key[HV_VAULT_KEY_BYTES];
    hv_vault_domain_state_t domains[HV_VAULT_DOMAIN_COUNT];

    /* Fixed zero-heap scratch buffers for slot encryption/decryption & block I/O */
    uint8_t                 io_buf[HV_VAULT_MAX_RECORD_LBAS * HV_VAULT_LBA_SIZE];
    uint8_t                 cand_buf[2][HV_VAULT_MAX_RECORD_LBAS * HV_VAULT_LBA_SIZE];
} hv_vault_ctx_t;

/* ==========================================================================
 * Self-Contained Cryptographic Primitives API
 * ========================================================================== */

typedef struct hv_sha256_ctx {
    uint32_t state[8];
    uint64_t total_bytes;
    uint8_t  buf[64];
    size_t   buf_len;
} hv_sha256_ctx_t;

uint32_t hv_vault_crc32(const void *data, size_t len);

void hv_sha256_init(hv_sha256_ctx_t *ctx);
void hv_sha256_update(hv_sha256_ctx_t *ctx, const void *data, size_t len);
void hv_sha256_final(hv_sha256_ctx_t *ctx, uint8_t digest[HV_VAULT_SHA256_BYTES]);
void hv_sha256(const void *data, size_t len, uint8_t digest[HV_VAULT_SHA256_BYTES]);

void hv_hmac_sha256(const uint8_t *key, size_t key_len,
                    const uint8_t *msg, size_t msg_len,
                    uint8_t mac[HV_VAULT_SHA256_BYTES]);

void hv_hkdf_sha256_extract(const uint8_t *salt, size_t salt_len,
                            const uint8_t *ikm, size_t ikm_len,
                            uint8_t prk[HV_VAULT_SHA256_BYTES]);

bool hv_hkdf_sha256_expand(const uint8_t prk[HV_VAULT_SHA256_BYTES],
                           const uint8_t *info, size_t info_len,
                           uint8_t *okm, size_t okm_len);

bool hv_hkdf_sha256(const uint8_t *salt, size_t salt_len,
                    const uint8_t *ikm, size_t ikm_len,
                    const uint8_t *info, size_t info_len,
                    uint8_t *okm, size_t okm_len);

/* RFC 8439 ChaCha20 & Poly1305 & AEAD */
void hv_chacha20_block(const uint8_t key[HV_VAULT_KEY_BYTES],
                       uint32_t counter,
                       const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                       uint8_t out[64]);

bool hv_chacha20_xor(const uint8_t key[HV_VAULT_KEY_BYTES],
                     uint32_t initial_counter,
                     const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                     const uint8_t *in,
                     uint8_t *out,
                     size_t len);

void hv_poly1305_mac(const uint8_t otk[32],
                     const uint8_t *msg,
                     size_t msg_len,
                     uint8_t tag[HV_VAULT_TAG_BYTES]);

bool hv_chacha20_poly1305_seal(const uint8_t key[HV_VAULT_KEY_BYTES],
                               const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                               const uint8_t *aad, size_t aad_len,
                               const uint8_t *plaintext, size_t pt_len,
                               uint8_t *ciphertext,
                               uint8_t tag[HV_VAULT_TAG_BYTES]);

bool hv_chacha20_poly1305_open(const uint8_t key[HV_VAULT_KEY_BYTES],
                               const uint8_t nonce[HV_VAULT_NONCE_BYTES],
                               const uint8_t *aad, size_t aad_len,
                               const uint8_t *ciphertext, size_t ct_len,
                               const uint8_t tag[HV_VAULT_TAG_BYTES],
                               uint8_t *plaintext);

/* ==========================================================================
 * Vault Lifecycle, Key Derivation & Atomic A/B Commit / Recovery API
 * ========================================================================== */

/* Initialize vault context, derive machine-bound master key & 3 domain subkeys */
hv_vault_status_t hv_vault_init(hv_vault_ctx_t *ctx,
                                const hv_vault_machine_id_t *machine_id,
                                const hv_vault_blk_ops_t *ops,
                                void *ops_ctx);

/* Securely zeroize all keys and scratch buffers */
void hv_vault_wipe(hv_vault_ctx_t *ctx);

/* Format & write redundant superblocks (LBA 0 and LBA 1) */
hv_vault_status_t hv_vault_format_superblock(hv_vault_ctx_t *ctx);

/* Verify superblock integrity (recovers from backup LBA 1 if LBA 0 is torn) */
hv_vault_status_t hv_vault_verify_superblock(hv_vault_ctx_t *ctx);

/* Set external anti-rollback floor for a domain (monotonic: cannot be lowered) */
hv_vault_status_t hv_vault_set_min_epoch(hv_vault_ctx_t *ctx,
                                         hv_vault_domain_t domain,
                                         uint64_t min_epoch);

/*
 * Atomic A/B ping-pong commit:
 * Writes AEAD-encrypted record with epoch = active_epoch + 1 and deterministic
 * nonce = (domain_id || epoch) strictly into the INACTIVE slot, writing data blocks
 * before header block + flush so a power cut at ANY byte preserves the previous slot.
 */
hv_vault_status_t hv_vault_commit(hv_vault_ctx_t *ctx,
                                  hv_vault_domain_t domain,
                                  const uint8_t *payload,
                                  size_t payload_len,
                                  uint64_t *new_epoch_out);

/*
 * Power-cut tolerant load & recovery:
 * Inspects Slot 0 & Slot 1, verifies magic/version/domain/slot/nonce/CRC32/Poly1305,
 * selects the valid slot with the highest epoch, transparently recovers the previous
 * valid slot if the newest slot is torn/corrupted, and rejects any replay/rollback
 * where best valid epoch < min_known_epoch.
 */
hv_vault_status_t hv_vault_load(hv_vault_ctx_t *ctx,
                                hv_vault_domain_t domain,
                                uint8_t *out_buf,
                                size_t out_buf_cap,
                                size_t *out_len,
                                uint64_t *out_epoch,
                                uint32_t *out_slot);

/* Query deterministic 12-byte nonce (domain_id || epoch) */
void hv_vault_make_nonce(hv_vault_domain_t domain, uint64_t epoch,
                         uint8_t nonce[HV_VAULT_NONCE_BYTES]);

/* Query slot LBA bounds for a domain & slot (0 or 1) */
bool hv_vault_get_slot_lba(hv_vault_domain_t domain, uint32_t slot,
                           uint64_t *lba_out, uint32_t *cap_lbas_out);

#ifdef __cplusplus
}
#endif

#endif /* HV_WIN_VAULT_H_ */
