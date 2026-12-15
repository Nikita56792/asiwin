/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_nvram_auth.h — Wave 12 Phase 2 EL2 Authenticated UEFI NVRAM Store
 * (HVC 0xC6000040) for AsiWin on Apple Silicon.
 *
 * Implements a 512 KiB EL2-private authenticated UEFI variable store supporting
 * up to 64 KiB single variables (e.g. Microsoft dbx), preserving full UEFI 2.10
 * metadata (TimeStamp, MonotonicCount, PubKeyIndex, Attributes), enforcing
 * strict one-way EndOfDxe lockdown against unauthenticated writes to Secure Boot
 * variables (PK, KEK, db, dbx, SecureBoot, SetupMode), and sealing to
 * ASIWIN_EL2_VAULT via ChaCha20-Poly1305 AEAD with monotonic anti-rollback epoch.
 *
 * Canonical ABI constants (specs/platform_abi.json):
 *   HV_WIN_HVC_NVRAM       = 0xC6000040ULL
 *   HV_WIN_FLAG_NVRAM_AUTH = (1ULL << 31)
 *
 * Freestanding C11: zero heap, zero floating-point, zero libc dependencies.
 */

#ifndef HV_WIN_NVRAM_AUTH_H
#define HV_WIN_NVRAM_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ============================================================================
 * Canonical ABI Constants
 * ============================================================================ */

#define HV_WIN_HVC_NVRAM            0xC6000040ULL
#define HV_WIN_FLAG_NVRAM_AUTH      (1ULL << 31)

#define HV_NVRAM_ABI_VERSION        2u

/* HVC 0xC6000040 Opcodes (X1) */
#define HV_NVRAM_OP_QUERY           0ULL
#define HV_NVRAM_OP_READ            1ULL
#define HV_NVRAM_OP_WRITE           2ULL
#define HV_NVRAM_OP_ERASE           3ULL
#define HV_NVRAM_OP_COMMIT_SEAL     4ULL
#define HV_NVRAM_OP_LOCK_END_OF_DXE 5ULL

/* Capacity limits */
#define HV_NVRAM_STORE_CAPACITY     (512u * 1024u) /* 512 KiB EL2-private arena */
#define HV_NVRAM_MAX_SINGLE_VAR     (64u * 1024u)  /* 64 KiB max single var (dbx) */
#define HV_NVRAM_MAX_NAME_BYTES     512u           /* 255 UTF-16LE chars + NUL */
#define HV_NVRAM_MAX_VARS           256u
#define HV_NVRAM_VAULT_MAGIC        0x564E5341u    /* "ASNV" LE */
#define HV_NVRAM_VAULT_VERSION      2u
#define HV_NVRAM_VAULT_HDR_SIZE     64u
#define HV_NVRAM_VAULT_MAX_SIZE     (HV_NVRAM_STORE_CAPACITY + 32768u)

/* UEFI 2.10 Variable Attributes (Section 8.2) */
#define HV_EFI_VAR_NON_VOLATILE               0x00000001u
#define HV_EFI_VAR_BOOTSERVICE_ACCESS         0x00000002u
#define HV_EFI_VAR_RUNTIME_ACCESS             0x00000004u
#define HV_EFI_VAR_HARDWARE_ERROR_RECORD      0x00000008u
#define HV_EFI_VAR_AUTHENTICATED_WRITE_ACCESS 0x00000010u
#define HV_EFI_VAR_TIME_BASED_AUTH_WRITE      0x00000020u
#define HV_EFI_VAR_APPEND_WRITE               0x00000040u

/* Query capability flags */
#define HV_NVRAM_CAP_AUTH_STORE     (1ULL << 0)
#define HV_NVRAM_CAP_AEAD_VAULT     (1ULL << 1)
#define HV_NVRAM_CAP_END_OF_DXE     (1ULL << 2)

/* Write flags */
#define HV_NVRAM_WFLAG_HAS_AUTH_MAC (1u << 0) /* auth_mac[32] verified against EL2 authority key */
#define HV_NVRAM_ERASE_FLAG_ALL     (1u << 0) /* Pre-EndOfDxe factory wipe only */

/* Return status codes (SMCCC64 signed 64-bit compatible) */
typedef enum {
    HV_NVRAM_OK = 0,
    HV_NVRAM_ERR_INVAL = -22,
    HV_NVRAM_ERR_NOT_FOUND = -2,
    HV_NVRAM_ERR_ACCESS_DENIED = -13,
    HV_NVRAM_ERR_SECURITY_VIOLATION = -1,
    HV_NVRAM_ERR_NO_SPACE = -28,
    HV_NVRAM_ERR_BUF_TOO_SMALL = -34,
    HV_NVRAM_ERR_BAD_VAULT = -5,
    HV_NVRAM_ERR_ROLLBACK = -75,
    HV_NVRAM_ERR_UNSUPPORTED = -38
} hv_nvram_status_t;

/* UEFI 2.10 EFI_TIME (16 bytes, little-endian wire layout) */
typedef struct {
    uint16_t year;       /* 1900..9999 (or 0 if unset) */
    uint8_t month;       /* 1..12 */
    uint8_t day;         /* 1..31 */
    uint8_t hour;        /* 0..23 */
    uint8_t minute;      /* 0..59 */
    uint8_t second;      /* 0..59 */
    uint8_t pad1;
    uint32_t nanosecond; /* 0..999999999 */
    int16_t timezone;    /* -1440..1440 or 2047 (EFI_UNSPECIFIED_TIMEZONE) */
    uint8_t daylight;
    uint8_t pad2;
} hv_efi_time_t;

/* Variable slot metadata (offset-addressed into arena[], zero interior pointers) */
typedef struct {
    bool in_use;
    uint8_t vendor_guid[16];
    uint32_t attributes;
    hv_efi_time_t timestamp;
    uint64_t monotonic_count;
    uint32_t pub_key_index;
    uint32_t name_bytes;
    uint32_t data_size;
    uint32_t arena_offset; /* Name[name_bytes] immediately followed by Data[data_size] */
} hv_nvram_entry_t;

/* Request/Response descriptor passed across HVC 0xC6000040 (EL1 <-> EL2) */
typedef struct {
    uint8_t vendor_guid[16];
    const uint16_t *name;      /* UTF-16LE NUL-terminated (for READ/WRITE/ERASE) */
    uint32_t name_bytes;       /* Byte length incl. NUL (even, 4..512) */
    uint32_t attributes;
    hv_efi_time_t timestamp;
    uint64_t monotonic_count;
    uint32_t pub_key_index;
    uint32_t flags;            /* HV_NVRAM_WFLAG_* or HV_NVRAM_ERASE_FLAG_* */
    uint8_t auth_mac[32];      /* HMAC-SHA256 auth proof when HV_NVRAM_WFLAG_HAS_AUTH_MAC set */

    /* Input buffer (for OP_WRITE) or Output buffer (for OP_READ / OP_COMMIT_SEAL) */
    const uint8_t *in_data;
    uint32_t in_size;

    uint8_t *out_data;
    uint32_t out_cap;
    uint32_t out_size;

    /* For OP_READ enumeration when name == NULL && name_bytes == 0 */
    uint32_t enum_index;
    uint16_t *out_name;
    uint32_t out_name_cap;
    uint32_t out_name_bytes;
} hv_nvram_req_t;

/* Query output structure for OP_QUERY */
typedef struct {
    uint32_t abi_version;
    uint64_t caps;
    uint32_t store_capacity;
    uint32_t arena_used;
    uint32_t live_bytes;
    uint32_t var_count;
    uint64_t vault_epoch;
    bool end_of_dxe_locked;
    bool dirty;
} hv_nvram_query_t;

/* EL2-private NVRAM store context (zero heap, static 512 KiB backing arena) */
typedef struct {
    bool initialized;
    bool end_of_dxe_locked; /* One-way latch until cold reboot */
    bool dirty;
    bool has_auth_key;

    uint8_t vault_aead_key[32];
    uint8_t seed_fingerprint[32];
    uint8_t auth_key[32]; /* Enrolled EL2 authority HMAC key for post-EndOfDxe auth vars */
    uint64_t vault_epoch;
    uint64_t nonce_counter;

    uint32_t var_count;
    uint32_t arena_used;
    hv_nvram_entry_t entries[HV_NVRAM_MAX_VARS];
    uint8_t arena[HV_NVRAM_STORE_CAPACITY];
} hv_win_nvram_ctx_t;

/* ============================================================================
 * Public EL2 API
 * ============================================================================ */

/* Initialize EL2 NVRAM store and derive machine-bound AEAD key from machine_ikm */
int hv_win_nvram_init(hv_win_nvram_ctx_t *ctx, const uint8_t *machine_ikm, size_t machine_ikm_len);

/* Provision EL2 authority verification key (only permitted BEFORE EndOfDxe!) */
hv_nvram_status_t hv_win_nvram_set_auth_key(hv_win_nvram_ctx_t *ctx, const uint8_t key[32]);

/* Compute canonical authenticated-write HMAC proof over (GUID, Name, Attrs, TS, MC, Data) */
void hv_win_nvram_compute_auth_mac(const uint8_t auth_key[32], const uint8_t vendor_guid[16],
                                   const uint16_t *name, uint32_t name_bytes, uint32_t attributes,
                                   const hv_efi_time_t *ts, uint64_t monotonic_count,
                                   const uint8_t *data, uint32_t data_size, uint8_t out_mac[32]);

/* Primary HVC 0xC6000040 dispatcher */
int64_t hv_win_nvram_hvc(hv_win_nvram_ctx_t *ctx, uint64_t op, hv_nvram_req_t *req,
                         hv_nvram_query_t *query_out);

/* AEAD Vault seal/unseal for ASIWIN_EL2_VAULT */
hv_nvram_status_t hv_win_nvram_vault_seal(hv_win_nvram_ctx_t *ctx, uint8_t *out_buf, size_t out_cap,
                                          size_t *out_len);

hv_nvram_status_t hv_win_nvram_vault_unseal(hv_win_nvram_ctx_t *ctx, const uint8_t *blob,
                                            size_t blob_len, uint64_t min_epoch);

/* Compare two UEFI EFI_TIME timestamps (<0 if a<b, 0 if a==b, >0 if a>b) */
int hv_efi_time_cmp(const hv_efi_time_t *a, const hv_efi_time_t *b);

/* Zeroize all EL2 NVRAM memory & keys */
void hv_win_nvram_wipe(hv_win_nvram_ctx_t *ctx);

#endif /* HV_WIN_NVRAM_AUTH_H */
