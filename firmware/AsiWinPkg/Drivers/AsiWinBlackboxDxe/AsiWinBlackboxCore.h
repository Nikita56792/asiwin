/** @file
  AsiWinBlackboxCore.h: Freestanding C11 RAMOOPS crash-only flight recorder
  validator (ASIBB01\0), AsiWinLastCrashInfo formatter, and \EFI\ASIWIN\boot.cfg
  parser/validator for AsiWinBlackboxDxe.

  Security boundary:
    - HVC 0xC6000041 (HV_WIN_HVC_BLACKBOX) is strictly OUTBOUND read-and-wipe
      ONLY (OP_QUERY=0, OP_READ_AND_WIPE=1); zero inbound control channel, zero
      secrets or private keys.
    - HVC 0xC6000042 (HV_WIN_HVC_BOOT_HEALTH) provides read-only A/B slot
      telemetry (OP_QUERY=0) and post-boot slot confirmation (OP_CONFIRM=1).

  Binary layout of ASIBB01\0 crash record (all integers little-endian):
    [0x00 .. 0x07]  char     Magic[8]        = "ASIBB01\0"
    [0x08 .. 0x0B]  uint32_t Version         = 1
    [0x0C .. 0x0F]  uint32_t HeaderSize      = 64
    [0x10 .. 0x13]  uint32_t PayloadSize     = byte length of payload after header
    [0x14 .. 0x17]  uint32_t PayloadCrc32    = IEEE 802.3 CRC-32 over [0x40 .. EOF)
    [0x18 .. 0x1B]  uint32_t HeaderCrc32     = IEEE 802.3 CRC-32 over [0x00 .. 0x40) w/ [0x18..0x1B]=0
    [0x1C .. 0x1F]  uint32_t CrashReason     = EL2 panic/WDT/SError reason code
    [0x20 .. 0x27]  uint64_t BootSeq         = monotonic boot/crash sequence number
    [0x28 .. 0x2F]  uint64_t TimestampTicks  = CNTPCT_EL0 ticks at crash capture
    [0x30 .. 0x33]  uint32_t ActiveSlot      = 0 (Slot A) or 1 (Slot B)
    [0x34 .. 0x37]  uint32_t BootAttempts    = A/B boot attempt count at crash
    [0x38 .. 0x3B]  uint32_t Flags           = ASI_BLACKBOX_FLAG_*
    [0x3C .. 0x3F]  uint32_t Reserved        = 0
    [0x40 ..     ]  uint8_t  Payload[...]    = sanitized crash trace (max 4 MiB - 64 B)

  Freestanding contract: depends ONLY on <stdbool.h>, <stddef.h>, <stdint.h> —
  zero heap allocations, zero libc calls, zero EDK2 header dependencies.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef ASI_WIN_BLACKBOX_CORE_H
#define ASI_WIN_BLACKBOX_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Canonical SMCCC64 EL2 HVC IDs (must match specs/platform_abi.json). */
#ifndef HV_WIN_HVC_BLACKBOX
#define HV_WIN_HVC_BLACKBOX                 0xC6000041ULL
#endif
#define ASI_BLACKBOX_HVC_OP_QUERY           0ULL /* Probe crash presence: X0=0, X1=total_bytes, X2=seq */
#define ASI_BLACKBOX_HVC_OP_READ_AND_WIPE   1ULL /* Copy to X2=GPA (cap X3) & atomically wipe RAMOOPS */

#ifndef HV_WIN_HVC_BOOT_HEALTH
#define HV_WIN_HVC_BOOT_HEALTH              0xC6000042ULL
#endif
#define ASI_BOOT_HEALTH_HVC_OP_QUERY        0ULL /* Query active A/B slot & attempt telemetry */
#define ASI_BOOT_HEALTH_HVC_OP_CONFIRM      1ULL /* Confirm active slot BOOT_HEALTHY */

/* ASIBB01 crash record constants (4 MiB RAMOOPS ceiling).
 * Supports both compact 64-byte ASIBB01 records and full 392-byte EL2
 * hv_blackbox_hdr_t records from hypervisor/el2_security/blackbox_ab. */
#define ASI_BLACKBOX_MAGIC_SIZE             8u
#define ASI_BLACKBOX_VERSION                1u
#define ASI_BLACKBOX_HEADER_SIZE            64u
#define ASI_BLACKBOX_EL2_HEADER_SIZE        392u /* sizeof(hv_blackbox_hdr_t) = 0x188 */
#define ASI_BLACKBOX_EL2_TRACE_EVT_SIZE     32u  /* sizeof(hv_blackbox_trace_evt_t)   */
#define ASI_BLACKBOX_MAX_RECORD_SIZE        (4u * 1024u * 1024u) /* 4 MiB RAMOOPS */
#define ASI_BLACKBOX_MAX_PAYLOAD_SIZE       (ASI_BLACKBOX_MAX_RECORD_SIZE - ASI_BLACKBOX_HEADER_SIZE)

/* ASIBB01 header flags. */
#define ASI_BLACKBOX_FLAG_SANITIZED         (1u << 0)
#define ASI_BLACKBOX_FLAG_TRUNCATED         (1u << 1)
#define ASI_BLACKBOX_FLAG_WDT_TIMEOUT       (1u << 2)
#define ASI_BLACKBOX_FLAG_SERROR            (1u << 3)
#define ASI_BLACKBOX_FLAG_STAGE2_FAULT      (1u << 4)

/* Canonical boot.cfg validation bounds & Wave 12/13 feature flag bits. */
#define ASI_BOOT_CFG_MAX_FILE_SIZE          (16u * 1024u)
#define ASI_BOOT_CFG_SUPPORTED_SCHEMA       1u
#define ASI_BOOT_CFG_DEFAULT_MAX_ATTEMPTS   3u
#define ASI_BOOT_CFG_MAX_ATTEMPTS_LIMIT     10u
#define ASI_BOOT_CFG_STR_MAX                64u

#define ASI_WIN_FLAG_BIT_THIN_EL2_WX        (1ULL << 28)
#define ASI_WIN_FLAG_BIT_NV2_NESTED         (1ULL << 29)
#define ASI_WIN_FLAG_BIT_NV2_VBS            (1ULL << 30)
#define ASI_WIN_FLAG_BIT_NVRAM_AUTH         (1ULL << 31)
#define ASI_WIN_FLAG_BIT_ANS_LBA_FIREWALL   (1ULL << 32)
#define ASI_WIN_FLAG_BIT_DMA_DART_LOCKDOWN  (1ULL << 33)
#define ASI_WIN_FLAG_BIT_BLACKBOX_RAMOOPS   (1ULL << 34)

#define ASI_WIN_FLAGS_PROFILE_GAMING_WX     0x0000000793CF13BFULL
#define ASI_WIN_FLAGS_PROFILE_SECURITY_NV2  0x00000007F3CF13BFULL

typedef enum {
  ASI_BB_OK = 0,
  ASI_BB_ERR_INVALID_ARG,
  ASI_BB_ERR_TRUNCATED,
  ASI_BB_ERR_TOO_LARGE,
  ASI_BB_ERR_BAD_MAGIC,
  ASI_BB_ERR_BAD_VERSION,
  ASI_BB_ERR_BAD_CRC,
  ASI_BB_ERR_BAD_SLOT,
  ASI_BB_ERR_SYNTAX,
  ASI_BB_ERR_MISSING_FIELD,
  ASI_BB_ERR_INVALID_SCHEMA,
  ASI_BB_ERR_INVALID_PROFILE,
  ASI_BB_ERR_INVALID_SLOT,
  ASI_BB_ERR_INVALID_FLAGS,
  ASI_BB_ERR_PROFILE_FLAG_MISMATCH,
  ASI_BB_ERR_INVALID_BOOL,
  ASI_BB_ERR_INVALID_RANGE
} asi_bb_status_t;

typedef enum {
  ASI_BOOT_PROFILE_UNKNOWN = 0,
  ASI_BOOT_PROFILE_GAMING_WX,
  ASI_BOOT_PROFILE_SECURITY_NV2
} asi_boot_profile_t;

typedef enum {
  ASI_BOOT_SLOT_A = 0,
  ASI_BOOT_SLOT_B = 1
} asi_boot_slot_t;

typedef struct {
  uint32_t  version;
  uint32_t  header_size;
  uint32_t  payload_size;
  uint32_t  payload_crc32;
  uint32_t  header_crc32;
  uint32_t  crash_reason;
  uint64_t  boot_seq;
  uint64_t  timestamp_ticks;
  uint32_t  active_slot;
  uint32_t  boot_attempts;
  uint32_t  flags;
  /* Extended EL2 hv_blackbox_hdr_t telemetry (populated when header_size == 392). */
  bool      is_el2_full_record;
  uint32_t  crashing_cpu;
  uint32_t  trace_count;
  uint32_t  log_len;
  uint64_t  elr_el2;
  uint64_t  esr_el2;
  uint64_t  far_el2;
} asi_blackbox_header_t;

typedef struct {
  uint32_t            schema_version;
  asi_boot_profile_t  profile;
  asi_boot_slot_t     active_slot;
  uint64_t            win_flags;
  bool                has_el2_wx;
  bool                el2_wx;
  bool                has_feat_nv2;
  bool                feat_nv2;
  uint32_t            max_attempts;
  bool                whql_signed;
  char                vault_guid[ASI_BOOT_CFG_STR_MAX];
  char                soc_id[ASI_BOOT_CFG_STR_MAX];
  char                board_id[ASI_BOOT_CFG_STR_MAX];
  char                boot_bin[ASI_BOOT_CFG_STR_MAX];
} asi_boot_cfg_t;

/**
  Compute standard IEEE 802.3 CRC-32 (polynomial 0xEDB88320, init ~0, xorout ~0).
**/
uint32_t
asi_blackbox_crc32 (
  const uint8_t  *data,
  size_t         len
  );

/**
  Encode a canonical ASIBB01\0 crash record with dual CRC-32 (PayloadCrc32 +
  HeaderCrc32) into out_buf.
**/
asi_bb_status_t
asi_blackbox_encode (
  const asi_blackbox_header_t  *hdr_fields,
  const uint8_t                *payload,
  size_t                       payload_len,
  uint8_t                      *out_buf,
  size_t                       out_cap,
  size_t                       *out_len
  );

/**
  Strictly validate an ASIBB01\0 crash record read from EL2 HVC 0xC6000041:
    - Bounds (64 B .. 4 MiB)
    - Exact magic ("ASIBB01\0"), Version == 1, HeaderSize == 64
    - HeaderCrc32 match over [0x00..0x40) with [0x18..0x1B]=0
    - Exact PayloadSize == buf_len - 64
    - PayloadCrc32 match over [0x40..EOF)
    - Valid ActiveSlot (0=A or 1=B)
**/
asi_bb_status_t
asi_blackbox_validate (
  const uint8_t          *buf,
  size_t                 buf_len,
  asi_blackbox_header_t  *out_hdr
  );

/**
  Format a compact, NUL-terminated ASCII key=value summary suitable for the
  volatile UEFI variable "AsiWinLastCrashInfo" collected by Windows
  asiwin_diag_bundle.ps1. Returns bytes written (excluding NUL) or 0 on error.
**/
size_t
asi_blackbox_format_crash_info (
  const asi_blackbox_header_t  *hdr,
  bool                         persisted_to_esp,
  char                         *out_buf,
  size_t                       out_cap
  );

/**
  Strictly parse and validate \EFI\ASIWIN\boot.cfg text:
    - Required fields: profile=gaming_wx|security_nv2, active_slot=A|B, win_flags=<u64>
    - Cross-validates profile <-> win_flags <-> feat_nv2 coherence
    - Validates optional fields: schema=1, el2_wx=0|1, feat_nv2=0|1,
      max_attempts=1..10, whql_signed=0|1, vault_guid, soc_id, board_id, boot_bin
    - Ignores blank lines, # comments, and unknown forward-compatible keys
    - Zero heap allocations, rejects embedded NULs and >16 KiB files
**/
asi_bb_status_t
asi_boot_cfg_parse (
  const char      *text,
  size_t          text_len,
  asi_boot_cfg_t  *out_cfg
  );

/**
  Format a compact, NUL-terminated ASCII key=value summary of a validated
  asi_boot_cfg_t for volatile UEFI telemetry ("AsiWinBootConfig").
**/
size_t
asi_boot_cfg_format_summary (
  const asi_boot_cfg_t  *cfg,
  char                  *out_buf,
  size_t                out_cap
  );

#endif /* ASI_WIN_BLACKBOX_CORE_H */
