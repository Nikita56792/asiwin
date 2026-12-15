/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_blackbox_ab.h — Wave 12 Phase 3:
 *   1. 4 MiB RAMOOPS Crash-Only Blackbox (HVC 0xC6000041) — outbound-only
 *      OP_QUERY(0) and OP_READ_AND_WIPE(1), zero inbound control path,
 *      ASIBB01\0 magic, IEEE CRC32, EL2 fault registers, per-CPU PCs, last
 *      256 trace events, and last 64 KiB secret-redacted log ring.
 *   2. Self-Contained RFC 8032 Ed25519 Verifier, ASISIG00 (160B) Manifest
 *      Signature & Anti-Rollback Verifier, and 3-Strike WDT A/B Slot
 *      Rollback State Machine (HVC 0xC6000042).
 *
 * Canonical ABI constants (specs/platform_abi.json):
 *   HV_WIN_HVC_BLACKBOX          = 0xC6000041ULL
 *   HV_WIN_HVC_BOOT_HEALTH       = 0xC6000042ULL
 *   HV_WIN_FLAG_BLACKBOX_RAMOOPS = (1ULL << 34)
 *
 * Freestanding C11: zero heap, zero floating-point, zero libc dependencies.
 */

#ifndef HV_WIN_BLACKBOX_AB_H
#define HV_WIN_BLACKBOX_AB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ============================================================================
 * Canonical ABI Constants
 * ============================================================================ */

#define HV_WIN_HVC_BLACKBOX             0xC6000041ULL
#define HV_WIN_HVC_BOOT_HEALTH          0xC6000042ULL
#define HV_WIN_FLAG_BLACKBOX_RAMOOPS    (1ULL << 34)

/* 4 MiB RAMOOPS Blackbox Constants */
#define HV_BLACKBOX_REGION_SIZE         (4u * 1024u * 1024u) /* 4 MiB reserved DRAM */
#define HV_BLACKBOX_MAGIC_LEN           8u                   /* "ASIBB01\0" */
#define HV_BLACKBOX_VERSION             1u
#define HV_BLACKBOX_MAX_CPUS            32u
#define HV_BLACKBOX_TRACE_CAP           256u
#define HV_BLACKBOX_LOG_CAP             (64u * 1024u)        /* 64 KiB sanitized log */

/* HVC 0xC6000041 Opcodes — STRICTLY OUTBOUND-ONLY! */
#define HV_BLACKBOX_OP_QUERY            0ULL
#define HV_BLACKBOX_OP_READ_AND_WIPE    1ULL

/* HVC 0xC6000042 Opcodes (A/B Slot Health & WDT Disarm) */
#define HV_BOOT_HEALTH_OP_QUERY         0ULL
#define HV_BOOT_HEALTH_OP_CONFIRM       1ULL

/* ASISIG00 160-byte Extension Header Constants (matches pack_boot_bin.py) */
#define HV_ASISIG_MAGIC_LEN             8u   /* "ASISIG00" */
#define HV_ASISIG_VERSION               1u
#define HV_ASISIG_SIZE                  160u
#define HV_ASISIG_ALG_NONE              0u
#define HV_ASISIG_ALG_ED25519           1u
#define HV_ASISIG_DOMAIN                "ASIBOOT0-SIG-V1"
#define HV_ASISIG_DOMAIN_LEN            15u

#define HV_ASIBOOT_FLAG_ED25519_SIG     (1u << 3)
#define HV_ASIBOOT_FLAG_AB_SLOT_META    (1u << 4)

/* A/B Slot Constants */
#define HV_AB_SLOT_A                    0u
#define HV_AB_SLOT_B                    1u
#define HV_AB_STATE_INACTIVE            0u
#define HV_AB_STATE_ACTIVE              1u
#define HV_AB_STATE_TRIAL               2u
#define HV_AB_STATE_CONFIRMED           3u
#define HV_AB_DEFAULT_MAX_STRIKES       3u
#define HV_AB_DEFAULT_WDT_SEC           120u

#define HV_AB_BUILD_DEV                 0u
#define HV_AB_BUILD_BETA                1u
#define HV_AB_BUILD_PROD                2u

/* Status Codes */
typedef enum {
    HV_BB_OK = 0,
    HV_BB_ERR_INVAL = -22,
    HV_BB_ERR_NO_CRASH = -2,
    HV_BB_ERR_CORRUPT = -5,
    HV_BB_ERR_DENIED = -13,
    HV_BB_ERR_UNSUPPORTED = -38,
    HV_BB_ERR_BUF_TOO_SMALL = -34,
    HV_BB_ERR_BAD_SIG = -1,
    HV_BB_ERR_ROLLBACK = -75,
    HV_BB_ERR_NO_FALLBACK = -19
} hv_bb_status_t;

/* Panic reason codes */
typedef enum {
    HV_PANIC_NONE = 0,
    HV_PANIC_EL2_SYNC = 1,
    HV_PANIC_EL2_SERROR = 2,
    HV_PANIC_WDT_TIMEOUT = 3,
    HV_PANIC_WX_VIOLATION = 4,
    HV_PANIC_DMA_VIOLATION = 5,
    HV_PANIC_ANS_FIREWALL = 6,
    HV_PANIC_ASSERT = 7
} hv_panic_reason_t;

/* ============================================================================
 * RAMOOPS Blackbox Structures (Survive Warm Reboot in Reserved 4 MiB DRAM)
 * ============================================================================ */

typedef struct {
    uint64_t timestamp_ns;
    uint16_t cpu_id;
    uint16_t event_type;
    uint32_t flags;
    uint64_t arg0;
    uint64_t arg1;
} hv_blackbox_trace_evt_t;

typedef struct {
    uint8_t magic[HV_BLACKBOX_MAGIC_LEN]; /* "ASIBB01\0" */
    uint32_t version;
    uint32_t header_size;
    uint32_t crc32;        /* IEEE 802.3 CRC32 over header(crc32=0) + traces + log */
    uint32_t valid_crash;  /* 1 iff crash snapshot captured */
    uint64_t boot_id;
    uint64_t panic_timestamp_ns;
    uint32_t panic_reason;
    uint32_t crashing_cpu;
    uint32_t num_cpus;
    uint32_t redactions_count;
    uint64_t elr_el2;
    uint64_t esr_el2;
    uint64_t far_el2;
    uint64_t spsr_el2;
    uint64_t hcr_el2;
    uint64_t vttbr_el2;
    uint64_t cpu_pc[HV_BLACKBOX_MAX_CPUS];
    uint32_t trace_write_idx;
    uint32_t trace_count;
    uint32_t log_write_pos;
    uint32_t log_len;
    uint32_t reserved[4];
} hv_blackbox_hdr_t;

/* Complete structured payload inside the 4 MiB RAMOOPS DRAM region */
typedef struct {
    hv_blackbox_hdr_t hdr;
    hv_blackbox_trace_evt_t traces[HV_BLACKBOX_TRACE_CAP];
    uint8_t log_ring[HV_BLACKBOX_LOG_CAP];
} hv_blackbox_record_t;

typedef struct {
    uint8_t *region;      /* Backing 4 MiB warm-reboot-persistent DRAM buffer */
    size_t region_size;   /* Must be == HV_BLACKBOX_REGION_SIZE (or >= sizeof(record)) */
    bool initialized;
    bool has_prior_crash; /* True when initialized over a valid warm-reboot crash dump */
} hv_win_blackbox_ctx_t;

typedef struct {
    bool has_crash;
    bool crc_valid;
    uint32_t panic_reason;
    uint32_t crashing_cpu;
    uint32_t trace_count;
    uint32_t log_len;
    uint32_t redactions_count;
    uint32_t dump_size;
    uint64_t boot_id;
    uint64_t elr_el2;
    uint64_t esr_el2;
    uint64_t far_el2;
} hv_blackbox_query_t;

/* ============================================================================
 * ASISIG00 Parsed Metadata & A/B Rollback State Structures
 * ============================================================================ */

typedef struct {
    uint16_t version;
    uint16_t header_size;
    uint16_t sig_alg;
    uint8_t ab_slot;
    uint8_t slot_state;
    uint8_t build_profile;
    uint8_t boot_strikes_max;
    uint16_t reserved0;
    uint32_t ext_crc32;
    uint64_t rollback_epoch;
    uint8_t signer_pubkey[32];
    uint8_t signed_manifest_sha256[32];
    uint8_t signature[64];
} hv_asisig_t;

typedef struct {
    uint8_t magic[8]; /* "ASIAB01\0" */
    uint32_t version;
    uint32_t crc32;
    uint8_t active_slot;
    uint8_t max_strikes;
    uint8_t trial_strikes;
    uint8_t wdt_armed;
    uint8_t last_rollback_occurred;
    uint8_t reserved0[3];
    uint8_t slot_state[2];
    uint8_t reserved1[6];
    uint64_t slot_epoch[2];
    uint64_t min_rollback_epoch;
    uint32_t wdt_timeout_sec;
    uint32_t wdt_elapsed_sec;
    uint32_t total_boots;
    uint32_t total_rollbacks;
} hv_win_ab_state_t;

typedef struct {
    uint8_t active_slot;
    uint8_t slot_a_state;
    uint8_t slot_b_state;
    uint8_t trial_strikes;
    uint8_t max_strikes;
    bool wdt_armed;
    bool last_rollback_occurred;
    uint64_t min_rollback_epoch;
    uint32_t total_boots;
    uint32_t total_rollbacks;
} hv_boot_health_status_t;

/* ============================================================================
 * Blackbox RAMOOPS API (HVC 0xC6000041)
 * ============================================================================ */

/*
 * Attach to the 4 MiB RAMOOPS region at boot.
 * If a valid ASIBB01\0 crash record with matching CRC32 already exists in DRAM
 * from a prior warm-reboot panic, preserves it (has_prior_crash=true) for
 * outbound read-and-wipe by AsiWinHealthSvc; otherwise initializes fresh ring.
 */
hv_bb_status_t hv_win_blackbox_attach(hv_win_blackbox_ctx_t *ctx, uint8_t *region,
                                      size_t region_size, uint64_t boot_id);

/* Record EL2 trace event into lock-free 256-entry ring (EL2-internal only) */
void hv_win_blackbox_trace(hv_win_blackbox_ctx_t *ctx, uint64_t timestamp_ns, uint16_t cpu_id,
                           uint16_t event_type, uint32_t flags, uint64_t arg0, uint64_t arg1);

/* Append text to 64 KiB log ring with automatic secret redaction (EL2-internal only) */
void hv_win_blackbox_log(hv_win_blackbox_ctx_t *ctx, const char *msg, size_t len);

/* Capture EL2 panic context (ELR/ESR/FAR/per-CPU PCs) and seal CRC32 before warm reboot */
hv_bb_status_t hv_win_blackbox_capture_panic(hv_win_blackbox_ctx_t *ctx, hv_panic_reason_t reason,
                                             uint64_t timestamp_ns, uint32_t crashing_cpu,
                                             uint64_t elr_el2, uint64_t esr_el2, uint64_t far_el2,
                                             uint64_t spsr_el2, uint64_t hcr_el2,
                                             uint64_t vttbr_el2, const uint64_t *cpu_pcs,
                                             uint32_t num_cpus);

/* Check whether a log buffer contains any unredacted secret patterns */
bool hv_win_blackbox_contains_secret_marker(const uint8_t *buf, size_t len);

/*
 * HVC 0xC6000041 Outbound-Only Dispatcher:
 *   OP_QUERY (0): returns metadata of preserved crash dump.
 *   OP_READ_AND_WIPE (1): copies complete linearized crash record (header +
 *     chronological traces + chronological sanitized log) into out_buf and
 *     immediately wipes the entire 4 MiB RAMOOPS region!
 *   ALL other opcodes are hard-rejected (zero inbound control path).
 */
int64_t hv_win_blackbox_hvc(hv_win_blackbox_ctx_t *ctx, uint64_t op, uint8_t *out_buf,
                            size_t out_cap, size_t *out_len, hv_blackbox_query_t *query_out);

/* ============================================================================
 * Self-Contained RFC 8032 Ed25519 Verifier & ASISIG00 Manifest Verification
 * ============================================================================ */

bool hv_ed25519_verify(const uint8_t pubkey[32], const uint8_t *msg, size_t msg_len,
                       const uint8_t sig[64]);

hv_bb_status_t hv_win_asisig_parse(const uint8_t raw[HV_ASISIG_SIZE], hv_asisig_t *out);

hv_bb_status_t hv_win_asisig_verify(const uint8_t manifest_160[160], const uint8_t *mtp_ext_72,
                                    const uint8_t *bgrt_ext_72,
                                    const uint8_t asisig_160[HV_ASISIG_SIZE],
                                    const uint8_t trusted_pubkey[32], uint64_t min_rollback_epoch,
                                    hv_asisig_t *parsed_out);

/* ============================================================================
 * 3-Strike WDT A/B Slot Selector & HVC 0xC6000042 BOOT_HEALTHY Handler
 * ============================================================================ */

void hv_win_ab_init(hv_win_ab_state_t *st, uint64_t initial_epoch);
bool hv_win_ab_validate(const hv_win_ab_state_t *st);

/* Stage an OTA update into inactive slot as TRIAL (enforces anti-rollback) */
hv_bb_status_t hv_win_ab_stage_update(hv_win_ab_state_t *st, uint8_t target_slot,
                                      uint64_t new_epoch);

/*
 * Select boot slot at EL2 startup:
 *   - Increments trial_strikes on TRIAL slot and arms 120s boot WDT.
 *   - After 3 failed strikes without BOOT_HEALTHY, automatically rolls back
 *     Slot B -> Slot A (last CONFIRMED slot) and flags last_rollback_occurred!
 */
hv_bb_status_t hv_win_ab_select_boot_slot(hv_win_ab_state_t *st, uint8_t *selected_slot_out);

/* Advance WDT clock; returns true if WDT expired while armed (crash/reboot needed) */
bool hv_win_ab_wdt_tick(hv_win_ab_state_t *st, uint32_t delta_sec);

/* HVC 0xC6000042 Dispatcher: OP_QUERY(0) and OP_CONFIRM(1, BOOT_HEALTHY) */
int64_t hv_win_boot_health_hvc(hv_win_ab_state_t *st, uint64_t op,
                               hv_boot_health_status_t *status_out);

#endif /* HV_WIN_BLACKBOX_AB_H */
