/** @file
  AsiWinTpm2ConfigCore.h: Freestanding C11 CRB fTPM 2.0 probe & validation
  engine for AsiWinTpm2ConfigDxe.

  Validates TCG PC Client Platform TPM Profile (PTP) Command Response Buffer
  (CRB) registers at HV_WIN_TPM_CRB_BASE (0x0F4000000, 5 localities, 0x5000 B)
  or an FDT-advertised /soc/tpm base before activating EDK2 dynamic PCDs
  (PcdTpmBaseAddress, PcdTpmInstanceGuid, PcdTpm2HashMask).

  Freestanding contract: depends ONLY on <stdbool.h>, <stddef.h>, <stdint.h> —
  zero heap allocations, zero libc calls, zero EDK2 header dependencies so the
  exact same translation unit compiles into both EDK2 DXE_DRIVER and host C11
  ASan/UBSan tests.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef ASI_WIN_TPM2_CONFIG_CORE_H
#define ASI_WIN_TPM2_CONFIG_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Canonical Apple Silicon EL2 CRB fTPM 2.0 MMIO window (specs/platform_abi.json). */
#define ASI_TPM2_CRB_BASE_DEFAULT      0x0F4000000ULL
#define ASI_TPM2_CRB_SIZE              0x5000ULL      /* 5 localities x 4 KiB */
#define ASI_TPM2_CRB_LOCALITIES        5u
#define ASI_TPM2_CRB_MIN_WINDOW_SIZE   0x1000ULL      /* At least Locality 0 (4 KiB) */

/* TCG PTP CRB Locality 0 register offsets. */
#define ASI_TPM2_CRB_REG_LOC_STATE     0x000u
#define ASI_TPM2_CRB_REG_LOC_CTRL      0x008u
#define ASI_TPM2_CRB_REG_LOC_STS       0x00Cu
#define ASI_TPM2_CRB_REG_INTF_ID_LO    0x030u
#define ASI_TPM2_CRB_REG_INTF_ID_HI    0x034u
#define ASI_TPM2_CRB_REG_CTRL_REQ      0x040u
#define ASI_TPM2_CRB_REG_CTRL_STS      0x044u
#define ASI_TPM2_CRB_REG_CTRL_CMD_SIZE 0x058u
#define ASI_TPM2_CRB_REG_CTRL_RSP_SIZE 0x064u

/* CRB TPM_LOC_STATE_0 bit definitions. */
#define ASI_TPM2_LOC_STATE_ESTABLISHED (1u << 0)
#define ASI_TPM2_LOC_STATE_ASSIGNED    (1u << 1)
#define ASI_TPM2_LOC_STATE_REG_VALID   (1u << 7)

/* CRB TPM_INTF_ID_0 bit definitions (TCG PC Client PTP 2.0). */
#define ASI_TPM2_CRB_INTF_TYPE_MASK    0x0000000Fu
#define ASI_TPM2_CRB_INTF_TYPE_FIFO    0x0u
#define ASI_TPM2_CRB_INTF_TYPE_CRB     0x1u
#define ASI_TPM2_CRB_INTF_VER_SHIFT    4u
#define ASI_TPM2_CRB_INTF_VER_MASK     0x0000000Fu

/* Apple Silicon EL2 fTPM canonical INTF_ID_HI (DID=0x0001, VID=0x106B Apple). */
#define ASI_TPM2_CRB_APPLE_VID         0x106Bu
#define ASI_TPM2_CRB_APPLE_DID         0x0001u
#define ASI_TPM2_CRB_APPLE_INTF_ID_HI  0x0001106Bu
#define ASI_TPM2_CRB_APPLE_INTF_ID_LO  0x000A5311u

/* CRB data buffer sanity bounds (Apple EL2 fTPM exposes 0xF80 = 3968 bytes). */
#define ASI_TPM2_CRB_MIN_BUF_SIZE      0x0400u        /* 1 KiB minimum usable buffer */
#define ASI_TPM2_CRB_MAX_BUF_SIZE      0x1000u        /* Within 4 KiB locality frame */
#define ASI_TPM2_CRB_DEFAULT_BUF_SIZE  0x0F80u

/* EDK2 SecurityPkg PcdTpm2HashMask bitmask (matches HASH_ALG_SHA256 = BIT1). */
#define ASI_TPM2_HASH_ALG_SHA1         0x00000001u
#define ASI_TPM2_HASH_ALG_SHA256       0x00000002u
#define ASI_TPM2_HASH_ALG_SHA384       0x00000004u
#define ASI_TPM2_HASH_ALG_SHA512       0x00000008u

/* Optional EL2 HVC for fTPM NV bridge availability probe (read-only info). */
#ifndef HV_WIN_HVC_TPM_NV
#define HV_WIN_HVC_TPM_NV              0xC6000038ULL
#endif
#define ASI_TPM2_EL2_NV_OP_INFO        0ULL

typedef enum {
  ASI_TPM2_PROBE_ABSENT = 0,
  ASI_TPM2_PROBE_ACTIVE_APPLE_FTPM,
  ASI_TPM2_PROBE_ACTIVE_GENERIC_CRB,
  ASI_TPM2_PROBE_ERR_INVALID_ARG,
  ASI_TPM2_PROBE_ERR_DISABLED,
  ASI_TPM2_PROBE_ERR_BAD_ADDRESS,
  ASI_TPM2_PROBE_ERR_NOT_CRB,
  ASI_TPM2_PROBE_ERR_BAD_VID,
  ASI_TPM2_PROBE_ERR_BAD_LOC_STATE,
  ASI_TPM2_PROBE_ERR_BAD_BUF_SIZE
} asi_tpm2_probe_status_t;

typedef struct {
  bool      fdt_present;           /* True if an enabled FDT TPM node was found */
  bool      fdt_disabled;          /* True if FDT explicitly marked TPM status="disabled" */
  uint64_t  fdt_base;              /* FDT reg base address (0 -> default 0x0F4000000) */
  uint64_t  fdt_size;              /* FDT reg window size (0 -> default 0x5000) */
  bool      allow_canonical_probe; /* Safe to probe 0x0F4000000 when FDT node is absent */
} asi_tpm2_platform_hint_t;

typedef struct {
  asi_tpm2_probe_status_t  status;
  bool                     active;
  bool                     is_apple_ftpm;
  uint64_t                 base_addr;
  uint64_t                 mmio_size;
  uint32_t                 intf_id_lo;
  uint32_t                 intf_id_hi;
  uint16_t                 vendor_id;
  uint16_t                 device_id;
  uint32_t                 loc_state;
  uint32_t                 cmd_buf_size;
  uint32_t                 rsp_buf_size;
  uint32_t                 hash_mask;
} asi_tpm2_probe_result_t;

/**
  MMIO 32-bit read callback injected by EDK2 (MmioRead32) or host tests.
**/
typedef uint32_t (*asi_tpm2_mmio_read32_fn)(
  uint64_t  addr,
  void      *ctx
  );

/**
  Resolve whether a safe CRB MMIO candidate base/size should be mapped & probed
  given FDT discovery and platform environment hints.
  Returns false when TPM is explicitly disabled or unsafe to probe (e.g. QEMU
  virt without an FDT TPM node), guaranteeing zero unmapped MMIO reads.
**/
bool
asi_tpm2_resolve_candidate_base (
  const asi_tpm2_platform_hint_t  *hint,
  uint64_t                        *out_base,
  uint64_t                        *out_size,
  asi_tpm2_probe_status_t         *out_reason
  );

/**
  Validate raw CRB Locality 0 register values read from a mapped TPM2 window.
  Populates *out with status, active flag, Apple fTPM classification, VID/DID,
  and recommended PcdTpm2HashMask (HASH_ALG_SHA256).
**/
asi_tpm2_probe_status_t
asi_tpm2_validate_crb_regs (
  uint32_t                 intf_id_lo,
  uint32_t                 intf_id_hi,
  uint32_t                 loc_state,
  uint32_t                 cmd_buf_size,
  uint32_t                 rsp_buf_size,
  asi_tpm2_probe_result_t  *out
  );

/**
  End-to-end CRB TPM2 discovery & register probe using the supplied MMIO reader.
  If TPM is disabled or absent, never calls read32() and leaves out->active=false.
**/
asi_tpm2_probe_status_t
asi_tpm2_probe_crb (
  const asi_tpm2_platform_hint_t  *hint,
  asi_tpm2_mmio_read32_fn         read32,
  void                            *ctx,
  asi_tpm2_probe_result_t         *out
  );

#endif /* ASI_WIN_TPM2_CONFIG_CORE_H */
