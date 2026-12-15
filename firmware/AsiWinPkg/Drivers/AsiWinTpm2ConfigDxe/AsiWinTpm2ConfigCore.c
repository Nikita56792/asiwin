/** @file
  AsiWinTpm2ConfigCore.c: Freestanding C11 implementation of CRB fTPM 2.0
  candidate resolution and TCG PTP register validation.

  Zero heap allocations, zero libc calls, zero EDK2 header dependencies.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "AsiWinTpm2ConfigCore.h"

static void
tpm_zero_result (
  asi_tpm2_probe_result_t  *out
  )
{
  uint8_t  *p;
  size_t   i;

  p = (uint8_t *)out;
  for (i = 0u; i < sizeof (*out); i++) {
    p[i] = 0u;
  }
}

bool
asi_tpm2_resolve_candidate_base (
  const asi_tpm2_platform_hint_t  *hint,
  uint64_t                        *out_base,
  uint64_t                        *out_size,
  asi_tpm2_probe_status_t         *out_reason
  )
{
  uint64_t  base;
  uint64_t  size;

  if (out_base != NULL) {
    *out_base = 0u;
  }

  if (out_size != NULL) {
    *out_size = 0u;
  }

  if (hint == NULL) {
    if (out_reason != NULL) {
      *out_reason = ASI_TPM2_PROBE_ERR_INVALID_ARG;
    }

    return false;
  }

  /* Explicit status="disabled" in FDT always suppresses MMIO probing. */
  if (hint->fdt_disabled) {
    if (out_reason != NULL) {
      *out_reason = ASI_TPM2_PROBE_ERR_DISABLED;
    }

    return false;
  }

  if (hint->fdt_present) {
    base = (hint->fdt_base != 0u) ? hint->fdt_base : ASI_TPM2_CRB_BASE_DEFAULT;
    size = (hint->fdt_size != 0u) ? hint->fdt_size : ASI_TPM2_CRB_SIZE;
  } else if (hint->allow_canonical_probe) {
    base = ASI_TPM2_CRB_BASE_DEFAULT;
    size = ASI_TPM2_CRB_SIZE;
  } else {
    if (out_reason != NULL) {
      *out_reason = ASI_TPM2_PROBE_ABSENT;
    }

    return false;
  }

  /* Require 4 KiB page alignment, at least Locality 0 (4 KiB), and no address wrap. */
  if (((base & 0xFFFULL) != 0u) ||
      (size < ASI_TPM2_CRB_MIN_WINDOW_SIZE) ||
      ((size & 0xFFFULL) != 0u) ||
      (base > (UINT64_MAX - size)))
  {
    if (out_reason != NULL) {
      *out_reason = ASI_TPM2_PROBE_ERR_BAD_ADDRESS;
    }

    return false;
  }

  if (out_base != NULL) {
    *out_base = base;
  }

  if (out_size != NULL) {
    *out_size = size;
  }

  if (out_reason != NULL) {
    *out_reason = ASI_TPM2_PROBE_ABSENT;
  }

  return true;
}

asi_tpm2_probe_status_t
asi_tpm2_validate_crb_regs (
  uint32_t                 intf_id_lo,
  uint32_t                 intf_id_hi,
  uint32_t                 loc_state,
  uint32_t                 cmd_buf_size,
  uint32_t                 rsp_buf_size,
  asi_tpm2_probe_result_t  *out
  )
{
  uint32_t  intf_type;
  uint32_t  intf_ver;
  uint16_t  vid;
  uint16_t  did;
  bool      is_apple;

  if (out == NULL) {
    return ASI_TPM2_PROBE_ERR_INVALID_ARG;
  }

  out->active        = false;
  out->is_apple_ftpm = false;
  out->intf_id_lo    = intf_id_lo;
  out->intf_id_hi    = intf_id_hi;
  out->loc_state     = loc_state;
  out->cmd_buf_size  = cmd_buf_size;
  out->rsp_buf_size  = rsp_buf_size;
  out->hash_mask     = 0u;

  /* Bus float (0xFFFFFFFF) or zero-filled unmapped MMIO means no TPM present. */
  if ((intf_id_lo == 0x00000000u) || (intf_id_lo == 0xFFFFFFFFu)) {
    out->status = ASI_TPM2_PROBE_ABSENT;
    return out->status;
  }

  /* TCG PTP CRB: InterfaceType bits [3:0] MUST be 1 (CRB active), InterfaceVersion [7:4] >= 1. */
  intf_type = intf_id_lo & ASI_TPM2_CRB_INTF_TYPE_MASK;
  intf_ver  = (intf_id_lo >> ASI_TPM2_CRB_INTF_VER_SHIFT) & ASI_TPM2_CRB_INTF_VER_MASK;
  if ((intf_type != ASI_TPM2_CRB_INTF_TYPE_CRB) || (intf_ver < 1u)) {
    out->status = ASI_TPM2_PROBE_ERR_NOT_CRB;
    return out->status;
  }

  if ((intf_id_hi == 0x00000000u) || (intf_id_hi == 0xFFFFFFFFu)) {
    out->status = ASI_TPM2_PROBE_ERR_BAD_VID;
    return out->status;
  }

  vid            = (uint16_t)(intf_id_hi & 0xFFFFu);
  did            = (uint16_t)((intf_id_hi >> 16) & 0xFFFFu);
  out->vendor_id = vid;
  out->device_id = did;

  if ((vid == 0x0000u) || (vid == 0xFFFFu)) {
    out->status = ASI_TPM2_PROBE_ERR_BAD_VID;
    return out->status;
  }

  /* TPM_LOC_STATE_0 must be valid (BIT7 = tpmRegValidSts set, not bus-float). */
  if ((loc_state == 0xFFFFFFFFu) || ((loc_state & ASI_TPM2_LOC_STATE_REG_VALID) == 0u)) {
    out->status = ASI_TPM2_PROBE_ERR_BAD_LOC_STATE;
    return out->status;
  }

  /* Verify CRB command and response data buffer sizes are sane (1 KiB .. 4 KiB). */
  if ((cmd_buf_size == 0xFFFFFFFFu) ||
      (rsp_buf_size == 0xFFFFFFFFu) ||
      (cmd_buf_size < ASI_TPM2_CRB_MIN_BUF_SIZE) ||
      (cmd_buf_size > ASI_TPM2_CRB_MAX_BUF_SIZE) ||
      (rsp_buf_size < ASI_TPM2_CRB_MIN_BUF_SIZE) ||
      (rsp_buf_size > ASI_TPM2_CRB_MAX_BUF_SIZE))
  {
    out->status = ASI_TPM2_PROBE_ERR_BAD_BUF_SIZE;
    return out->status;
  }

  is_apple           = (intf_id_hi == ASI_TPM2_CRB_APPLE_INTF_ID_HI) ||
                       (vid == ASI_TPM2_CRB_APPLE_VID);
  out->active        = true;
  out->is_apple_ftpm = is_apple;
  out->hash_mask     = ASI_TPM2_HASH_ALG_SHA256;
  out->status        = is_apple ? ASI_TPM2_PROBE_ACTIVE_APPLE_FTPM
                                : ASI_TPM2_PROBE_ACTIVE_GENERIC_CRB;
  return out->status;
}

asi_tpm2_probe_status_t
asi_tpm2_probe_crb (
  const asi_tpm2_platform_hint_t  *hint,
  asi_tpm2_mmio_read32_fn         read32,
  void                            *ctx,
  asi_tpm2_probe_result_t         *out
  )
{
  uint64_t                 base;
  uint64_t                 size;
  asi_tpm2_probe_status_t  reason;
  uint32_t                 intf_id_lo;
  uint32_t                 intf_id_hi;
  uint32_t                 loc_state;
  uint32_t                 cmd_buf_size;
  uint32_t                 rsp_buf_size;

  if ((hint == NULL) || (out == NULL)) {
    return ASI_TPM2_PROBE_ERR_INVALID_ARG;
  }

  tpm_zero_result (out);

  base   = 0u;
  size   = 0u;
  reason = ASI_TPM2_PROBE_ABSENT;
  if (!asi_tpm2_resolve_candidate_base (hint, &base, &size, &reason)) {
    out->status = reason;
    return out->status;
  }

  if (read32 == NULL) {
    out->status = ASI_TPM2_PROBE_ERR_INVALID_ARG;
    return out->status;
  }

  out->base_addr = base;
  out->mmio_size = size;

  intf_id_lo   = read32 (base + ASI_TPM2_CRB_REG_INTF_ID_LO, ctx);
  intf_id_hi   = read32 (base + ASI_TPM2_CRB_REG_INTF_ID_HI, ctx);
  loc_state    = read32 (base + ASI_TPM2_CRB_REG_LOC_STATE, ctx);
  cmd_buf_size = read32 (base + ASI_TPM2_CRB_REG_CTRL_CMD_SIZE, ctx);
  rsp_buf_size = read32 (base + ASI_TPM2_CRB_REG_CTRL_RSP_SIZE, ctx);

  return asi_tpm2_validate_crb_regs (
           intf_id_lo,
           intf_id_hi,
           loc_state,
           cmd_buf_size,
           rsp_buf_size,
           out
           );
}
