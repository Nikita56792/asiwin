/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * AsiWin Wave 13 — Apple M4 FEAT_NV2 Per-vCPU vEL2 & VNCR_EL2 State Machine
 *
 * Freestanding EL2 C11 implementation:
 *   - Integer-only (zero FPU/FP types)
 *   - Zero dynamic heap allocation
 *   - Zero libc string dependencies
 */

#include "hv_win_nv2_state.h"

/* ============================================================================
 * Freestanding Memory Helpers
 * ============================================================================ */

static void nv2_st_zero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < len; i++) {
        p[i] = 0u;
    }
}

/* ============================================================================
 * VNCR_EL2 (nvMem) Backing Memory Accessors
 * ============================================================================ */

bool nv2_vncr_offset_is_valid(uint32_t offset)
{
    if ((offset & 7u) != 0u || offset >= NV2_VNCR_SIZE) {
        return false;
    }
    switch (offset) {
    case NV2_VNCR_OFF_VTTBR_EL2:
    case NV2_VNCR_OFF_VSTTBR_EL2:
    case NV2_VNCR_OFF_VTCR_EL2:
    case NV2_VNCR_OFF_VSTCR_EL2:
    case NV2_VNCR_OFF_VMPIDR_EL2:
    case NV2_VNCR_OFF_VPIDR_EL2:
    case NV2_VNCR_OFF_CNTVOFF_EL2:
    case NV2_VNCR_OFF_CNTHCTL_EL2:
    case NV2_VNCR_OFF_HPFAR_EL2:
    case NV2_VNCR_OFF_HCR_EL2:
    case NV2_VNCR_OFF_TPIDR_EL2:
    case NV2_VNCR_OFF_VNCR_EL2:
    case NV2_VNCR_OFF_AFSR0_EL1:
    case NV2_VNCR_OFF_CONTEXTIDR_EL1:
    case NV2_VNCR_OFF_SCTLR_EL1:
    case NV2_VNCR_OFF_TCR_EL1:
    case NV2_VNCR_OFF_AFSR1_EL1:
    case NV2_VNCR_OFF_AMAIR_EL1:
    case NV2_VNCR_OFF_ESR_EL1:
    case NV2_VNCR_OFF_MAIR_EL1:
    case NV2_VNCR_OFF_CNTKCTL_EL1:
    case NV2_VNCR_OFF_CPACR_EL1:
    case NV2_VNCR_OFF_SPSR_EL1:
    case NV2_VNCR_OFF_TTBR0_EL1:
    case NV2_VNCR_OFF_TTBR1_EL1:
    case NV2_VNCR_OFF_FAR_EL1:
    case NV2_VNCR_OFF_ELR_EL1:
    case NV2_VNCR_OFF_SP_EL1:
    case NV2_VNCR_OFF_VBAR_EL1:
    case NV2_VNCR_OFF_TPIDR_EL1:
    case NV2_VNCR_OFF_VBAR_EL2:
    case NV2_VNCR_OFF_ELR_EL2:
    case NV2_VNCR_OFF_SPSR_EL2:
    case NV2_VNCR_OFF_ESR_EL2:
    case NV2_VNCR_OFF_FAR_EL2:
    case NV2_VNCR_OFF_SCTLR_EL2:
    case NV2_VNCR_OFF_TTBR0_EL2:
    case NV2_VNCR_OFF_TTBR1_EL2:
    case NV2_VNCR_OFF_TCR_EL2:
    case NV2_VNCR_OFF_MAIR_EL2:
    case NV2_VNCR_OFF_SP_EL2:
        return true;
    default:
        return false;
    }
}

uint64_t nv2_vncr_read64(const struct hv_win_nv2_vcpu *vcpu, uint32_t offset)
{
    if (vcpu == NULL || vcpu->nv_mem == NULL) {
        return 0ULL;
    }
    if ((offset & 7u) != 0u || offset >= NV2_VNCR_SIZE) {
        return 0ULL;
    }
    return vcpu->nv_mem[offset >> 3];
}

bool nv2_vncr_write64(struct hv_win_nv2_vcpu *vcpu, uint32_t offset, uint64_t val)
{
    if (vcpu == NULL || vcpu->nv_mem == NULL) {
        return false;
    }
    if ((offset & 7u) != 0u || offset >= NV2_VNCR_SIZE) {
        return false;
    }
    vcpu->nv_mem[offset >> 3] = val;
    return true;
}

/* ============================================================================
 * Internal Sync Helpers Between Physical *_EL1 Bank and VNCR_EL2 (nvMem)
 * ============================================================================ */

static void nv2_sync_l1_bank_to_nvmem(struct hv_win_nv2_vcpu *vcpu)
{
    const struct nv2_el1_reg_bank *b = &vcpu->l1_el2_bank;
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_SCTLR_EL2, b->sctlr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_TTBR0_EL2, b->ttbr0);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_TTBR1_EL2, b->ttbr1);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_TCR_EL2, b->tcr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_MAIR_EL2, b->mair);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_VBAR_EL2, b->vbar);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_ELR_EL2, b->elr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_SPSR_EL2, b->spsr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_ESR_EL2, b->esr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_FAR_EL2, b->far);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_SP_EL2, b->sp);
}

static void nv2_sync_nvmem_to_l1_bank(struct hv_win_nv2_vcpu *vcpu)
{
    struct nv2_el1_reg_bank *b = &vcpu->l1_el2_bank;
    b->sctlr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_SCTLR_EL2);
    b->ttbr0 = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_TTBR0_EL2);
    b->ttbr1 = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_TTBR1_EL2);
    b->tcr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_TCR_EL2);
    b->mair = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_MAIR_EL2);
    b->vbar = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_VBAR_EL2);
    b->elr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_ELR_EL2);
    b->spsr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_SPSR_EL2);
    b->esr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_ESR_EL2);
    b->far = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_FAR_EL2);
    b->sp = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_SP_EL2);
}

static void nv2_load_l2_bank_from_nvmem(const struct hv_win_nv2_vcpu *vcpu,
                                        struct nv2_el1_reg_bank *out)
{
    nv2_st_zero(out, sizeof(*out));
    out->sctlr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_SCTLR_EL1);
    out->ttbr0 = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_TTBR0_EL1);
    out->ttbr1 = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_TTBR1_EL1);
    out->tcr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_TCR_EL1);
    out->mair = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_MAIR_EL1);
    out->vbar = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_VBAR_EL1);
    out->elr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_ELR_EL1);
    out->spsr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_SPSR_EL1);
    out->esr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_ESR_EL1);
    out->far = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_FAR_EL1);
    out->sp = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_SP_EL1);
    out->tpidr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_TPIDR_EL1);
}

static void nv2_save_l2_bank_to_nvmem(struct hv_win_nv2_vcpu *vcpu,
                                      const struct nv2_el1_reg_bank *in)
{
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_SCTLR_EL1, in->sctlr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_TTBR0_EL1, in->ttbr0);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_TTBR1_EL1, in->ttbr1);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_TCR_EL1, in->tcr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_MAIR_EL1, in->mair);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_VBAR_EL1, in->vbar);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_ELR_EL1, in->elr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_SPSR_EL1, in->spsr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_ESR_EL1, in->esr);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_FAR_EL1, in->far);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_SP_EL1, in->sp);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_TPIDR_EL1, in->tpidr);
}

static void nv2_apply_host_hcr(struct hv_win_nv2_vcpu *vcpu)
{
    vcpu->host_hcr_el2 = nv2_compute_host_hcr_el2(vcpu);
    if (vcpu->ops_set && vcpu->ops.hw_write_hcr_el2 != NULL) {
        vcpu->ops.hw_write_hcr_el2(vcpu->ops.ctx, vcpu->host_hcr_el2);
    }
}

/* ============================================================================
 * Per-vCPU Initialization
 * ============================================================================ */

int nv2_vcpu_init(struct hv_win_nv2_vcpu *vcpu,
                  uint32_t cpu_id,
                  uint64_t win_flags,
                  bool m4_wfi_trap,
                  uint64_t *nv_mem_buf,
                  uint64_t vncr_base_va,
                  struct nv2_s2_context *s2,
                  struct nv2_gic_state *gic,
                  struct nv2_timer_state *timer,
                  const struct nv2_vcpu_hw_ops *ops)
{
    if (vcpu == NULL || nv_mem_buf == NULL || cpu_id >= NV2_MAX_CPUS) {
        return -1;
    }
    if ((vncr_base_va & (NV2_VNCR_SIZE - 1ULL)) != 0ULL) {
        return -2; /* VNCR_EL2.BADDR must be at least 4 KiB aligned */
    }

    nv2_st_zero(vcpu, sizeof(*vcpu));
    nv2_st_zero(nv_mem_buf, NV2_VNCR_SIZE);

    vcpu->cpu_id = cpu_id;
    vcpu->win_flags = win_flags;
    vcpu->enabled = (win_flags & HV_WIN_FLAG_NV2_NESTED) != 0ULL;
    vcpu->vbs_advertised = vcpu->enabled && ((win_flags & HV_WIN_FLAG_NV2_VBS) != 0ULL);
    vcpu->m4_wfi_trap = m4_wfi_trap;
    vcpu->nv_mem = nv_mem_buf;
    vcpu->vncr_base_va = vncr_base_va;
    vcpu->s2 = s2;
    vcpu->gic = gic;
    vcpu->timer = timer;

    if (ops != NULL) {
        vcpu->ops = *ops;
        vcpu->ops_set = true;
    }

    vcpu->mode = vcpu->enabled ? NV2_MODE_L1 : NV2_MODE_DISABLED;
    vcpu->active_l2_vmid = NV2_VMID_L1_GUEST;

    /* Default reset vHCR_EL2: RW=1 (AArch64 L2), E2H=0 until hvax64 enables VHE */
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_HCR_EL2, NV2_HCR_RW);

    if (vcpu->ops_set && vcpu->ops.hw_write_vncr_el2 != NULL && vcpu->enabled) {
        vcpu->ops.hw_write_vncr_el2(vcpu->ops.ctx, vncr_base_va);
    }

    nv2_apply_host_hcr(vcpu);
    return 0;
}

/* ============================================================================
 * Effective Host HCR_EL2 & TID3 ID Register Virtualization
 * ============================================================================ */

uint64_t nv2_compute_host_hcr_el2(const struct hv_win_nv2_vcpu *vcpu)
{
    if (vcpu == NULL) {
        return NV2_L0_BASE_HCR_EL2;
    }

    uint64_t base = NV2_L0_BASE_HCR_EL2;
    if (vcpu->m4_wfi_trap) {
        base |= NV2_HCR_TWI;
    }

    if (!vcpu->enabled || vcpu->mode == NV2_MODE_DISABLED) {
        return base;
    }

    uint64_t v_hcr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_HCR_EL2);

    if (vcpu->mode == NV2_MODE_L1) {
        /*
         * ARMv8.4 FEAT_NV2 L1 configuration:
         *   - HCR_NV | HCR_NV2 enabled so hardware redirects EL2 sysregs to VNCR_EL2
         *     and traps ERET / TLBI IPAS2* / TLBI VMALLS12* / AT to L0.
         *   - HCR_NV1 set IFF vHCR_EL2.E2H == 0 (non-VHE L1 redirects *_EL1 to VNCR).
         */
        uint64_t hcr = (base | NV2_HCR_NV | NV2_HCR_NV2 | NV2_HCR_AT) & ~NV2_HCR_TGE;
        if ((v_hcr & NV2_HCR_E2H) == 0ULL) {
            hcr |= NV2_HCR_NV1;
        } else {
            hcr &= ~NV2_HCR_NV1;
        }
        return hcr;
    }

    /*
     * NV2_MODE_L2:
     *   - Clear NV, NV1, NV2, AT so L2 runs as a standard EL1/EL0 guest and never
     *     touches L1's VNCR_EL2 page.
     *   - Merge L1's guest traps & virtual interrupt flags with L0's mandatory controls.
     */
    const uint64_t l1_fwd_mask =
        NV2_HCR_TWI | NV2_HCR_TWE | NV2_HCR_TACR | NV2_HCR_TSW | NV2_HCR_TPC |
        NV2_HCR_TPU | NV2_HCR_TTLB | NV2_HCR_TVM | NV2_HCR_TRVM |
        NV2_HCR_VF | NV2_HCR_VI | NV2_HCR_VSE | NV2_HCR_HCD;

    uint64_t hcr = base | (v_hcr & l1_fwd_mask);
    hcr &= ~(NV2_HCR_NV | NV2_HCR_NV1 | NV2_HCR_NV2 | NV2_HCR_AT | NV2_HCR_TGE);
    return hcr;
}

uint64_t nv2_synthesize_id_aa64mmfr2_el1(const struct hv_win_nv2_vcpu *vcpu,
                                         uint64_t hw_id_aa64mmfr2)
{
    uint64_t val = hw_id_aa64mmfr2 & ~NV2_ID_AA64MMFR2_NV_MASK;
    if (vcpu != NULL && vcpu->enabled && vcpu->mode == NV2_MODE_L1) {
        /* Advertise FEAT_NV2 (NV == 0b0010) to L1 hvax64.exe under TID3 */
        val |= NV2_ID_AA64MMFR2_NV_FEAT_NV2;
    }
    return val;
}

uint64_t nv2_synthesize_id_aa64pfr0_el1(const struct hv_win_nv2_vcpu *vcpu,
                                        uint64_t hw_id_aa64pfr0)
{
    uint64_t val = hw_id_aa64pfr0 & ~NV2_ID_AA64PFR0_EL2_MASK;
    if (vcpu != NULL && vcpu->enabled && vcpu->mode == NV2_MODE_L1) {
        /* Advertise AArch64 EL2 support to L1, hide from L2 */
        val |= NV2_ID_AA64PFR0_EL2_AARCH64;
    }
    return val;
}

bool nv2_handle_hcr_el2_access(struct hv_win_nv2_vcpu *vcpu, bool is_write, uint64_t *val)
{
    if (vcpu == NULL || val == NULL || !vcpu->enabled || vcpu->mode != NV2_MODE_L1) {
        return false;
    }

    if (is_write) {
        /* Do not allow L1 to enable L3 recursive FEAT_NV/NV1/NV2 nesting */
        uint64_t sanitized = (*val) & ~(NV2_HCR_NV | NV2_HCR_NV1 | NV2_HCR_NV2);
        nv2_vncr_write64(vcpu, NV2_VNCR_OFF_HCR_EL2, sanitized);
        vcpu->stats.hcr_writes++;
        /* Immediately update host HCR_EL2 (dynamically toggles HCR_NV1 on E2H change) */
        nv2_apply_host_hcr(vcpu);
    } else {
        *val = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_HCR_EL2);
    }
    return true;
}

/* ============================================================================
 * L1 vEL2 -> L2 vEL1/vEL0 ERET Trap Emulation (ESR_EC_ERET = 0x1A)
 * ============================================================================ */

enum nv2_eret_result nv2_handle_eret(struct hv_win_nv2_vcpu *vcpu)
{
    if (vcpu == NULL || !vcpu->enabled || vcpu->mode != NV2_MODE_L1) {
        return NV2_ERET_NOT_IN_L1;
    }

    /* Capture L1's live physical *_EL1 registers (which alias L1's *_EL2 under NV) */
    if (vcpu->ops_set && vcpu->ops.hw_read_el1_bank != NULL) {
        vcpu->ops.hw_read_el1_bank(vcpu->ops.ctx, &vcpu->l1_el2_bank);
        nv2_sync_l1_bank_to_nvmem(vcpu);
    } else {
        nv2_sync_nvmem_to_l1_bank(vcpu);
    }

    uint64_t v_elr = vcpu->l1_el2_bank.elr;
    uint64_t v_spsr = vcpu->l1_el2_bank.spsr;

    /* Apple Silicon has no AArch32 execution state: reject M[4] == 1 */
    if ((v_spsr & NV2_SPSR_M_AARCH32) != 0ULL) {
        vcpu->next_spsr_el2 = (v_spsr & ~NV2_SPSR_M_MASK) | NV2_SPSR_M_EL1H | NV2_SPSR_IL;
        vcpu->next_elr_el2 = v_elr;
        vcpu->stats.illegal_erets++;
        return NV2_ERET_ILLEGAL_SPSR;
    }

    uint64_t target_mode = v_spsr & NV2_SPSR_M_MASK;

    /* Case 1: L1 vEL2 self-ERET (returning to EL2t or EL2h within hvax64.exe) */
    if (target_mode == NV2_SPSR_M_EL2T || target_mode == NV2_SPSR_M_EL2H) {
        uint64_t mapped_mode =
            (target_mode == NV2_SPSR_M_EL2T) ? NV2_SPSR_M_EL1T : NV2_SPSR_M_EL1H;
        uint64_t phys_spsr = (v_spsr & ~NV2_SPSR_M_MASK) | mapped_mode;

        vcpu->next_elr_el2 = v_elr;
        vcpu->next_spsr_el2 = phys_spsr;
        if (vcpu->ops_set) {
            if (vcpu->ops.hw_write_elr_el2 != NULL) {
                vcpu->ops.hw_write_elr_el2(vcpu->ops.ctx, v_elr);
            }
            if (vcpu->ops.hw_write_spsr_el2 != NULL) {
                vcpu->ops.hw_write_spsr_el2(vcpu->ops.ctx, phys_spsr);
            }
        }
        vcpu->stats.l1_self_erets++;
        return NV2_ERET_STAY_L1;
    }

    /* Case 2: Illegal target mode (EL3 or reserved encodings) */
    if (target_mode != NV2_SPSR_M_EL0T &&
        target_mode != NV2_SPSR_M_EL1T &&
        target_mode != NV2_SPSR_M_EL1H) {
        vcpu->next_spsr_el2 = (v_spsr & ~NV2_SPSR_M_MASK) | NV2_SPSR_M_EL1H | NV2_SPSR_IL;
        vcpu->next_elr_el2 = v_elr;
        vcpu->stats.illegal_erets++;
        return NV2_ERET_ILLEGAL_SPSR;
    }

    /* Case 3: Valid L1 vEL2 -> L2 vEL1/vEL0 World Switch */
    uint64_t v_vttbr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_VTTBR_EL2);
    uint64_t v_vtcr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_VTCR_EL2);
    uint64_t v_cntvoff = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_CNTVOFF_EL2);

    uint16_t l2_vmid = NV2_VMID_L2_MIN;
    if (vcpu->s2 != NULL) {
        struct nv2_s2_root *root = nv2_s2_get_or_alloc_root(vcpu->s2, v_vttbr, v_vtcr);
        if (root == NULL || !nv2_vmid_is_valid_l2(root->hw_vmid)) {
            return NV2_ERET_S2_FAILED;
        }
        l2_vmid = root->hw_vmid;
        if (nv2_s2_set_active_vttbr(vcpu->s2, root->shadow_vttbr) != 0) {
            return NV2_ERET_S2_FAILED;
        }
    }

    /* Load L2's EL1 system registers from VNCR_EL2 into physical *_EL1 */
    if (vcpu->ops_set && vcpu->ops.hw_write_el1_bank != NULL) {
        struct nv2_el1_reg_bank l2_bank;
        nv2_load_l2_bank_from_nvmem(vcpu, &l2_bank);
        vcpu->ops.hw_write_el1_bank(vcpu->ops.ctx, &l2_bank);
    }

    /* Compose nested virtual timer offset: hw_CNTVOFF_EL2 = l0_off + l1_vCNTVOFF */
    if (vcpu->timer != NULL) {
        nv2_timer_enter_l2(vcpu->timer, v_cntvoff);
    }

    /* Hardware-multiplex L1 virtual ICH_LR0..15 onto M4 physical ICH_LR0..7 */
    if (vcpu->gic != NULL) {
        nv2_gic_load_l2(vcpu->gic);
    }

    /* Switch mode to L2 and reprogram host HCR_EL2 (NV=0, NV1=0, NV2=0) */
    vcpu->mode = NV2_MODE_L2;
    vcpu->active_l2_vmid = l2_vmid;
    nv2_apply_host_hcr(vcpu);

    /* Program physical ELR_EL2 and SPSR_EL2 for L2 entry */
    vcpu->next_elr_el2 = v_elr;
    vcpu->next_spsr_el2 = v_spsr;
    if (vcpu->ops_set) {
        if (vcpu->ops.hw_write_elr_el2 != NULL) {
            vcpu->ops.hw_write_elr_el2(vcpu->ops.ctx, v_elr);
        }
        if (vcpu->ops.hw_write_spsr_el2 != NULL) {
            vcpu->ops.hw_write_spsr_el2(vcpu->ops.ctx, v_spsr);
        }
    }

    vcpu->stats.l1_to_l2_erets++;
    return NV2_ERET_ENTERED_L2;
}

/* ============================================================================
 * L2 -> L1 (or L1 Self) Virtual Exception Injection to vVBAR_EL2
 * ============================================================================ */

static uint64_t nv2_compute_vector_offset(bool from_lower_el,
                                          uint64_t guest_pstate,
                                          enum nv2_exc_type exc_type)
{
    uint64_t slot = ((uint64_t)exc_type & 3ULL) * 0x80ULL;
    if (from_lower_el) {
        return NV2_VEC_LOWER64_SYNC + slot; /* 0x400 / 0x480 / 0x500 / 0x580 */
    }
    uint64_t m = guest_pstate & NV2_SPSR_M_MASK;
    if (m == NV2_SPSR_M_EL1T || m == NV2_SPSR_M_EL2T) {
        return NV2_VEC_CUR_SP0_SYNC + slot; /* 0x000 / 0x080 / 0x100 / 0x180 */
    }
    return NV2_VEC_CUR_SPX_SYNC + slot; /* 0x200 / 0x280 / 0x300 / 0x380 */
}

bool nv2_inject_exception_to_l1(struct hv_win_nv2_vcpu *vcpu,
                                enum nv2_exc_type exc_type,
                                uint64_t esr,
                                uint64_t guest_pc,
                                uint64_t guest_pstate,
                                uint64_t far,
                                uint64_t fault_ipa)
{
    if (vcpu == NULL || !vcpu->enabled || vcpu->mode == NV2_MODE_DISABLED) {
        return false;
    }

    bool from_l2 = (vcpu->mode == NV2_MODE_L2);

    if (from_l2) {
        /* 1. Sync M4 physical ICH_LR0..7 back to L1 virtual GICv3 state */
        if (vcpu->gic != NULL) {
            nv2_gic_sync_from_l2(vcpu->gic);
        }

        /* 2. Save L2's physical *_EL1 register bank back into VNCR_EL2 (nvMem) */
        if (vcpu->ops_set && vcpu->ops.hw_read_el1_bank != NULL) {
            struct nv2_el1_reg_bank l2_bank;
            vcpu->ops.hw_read_el1_bank(vcpu->ops.ctx, &l2_bank);
            nv2_save_l2_bank_to_nvmem(vcpu, &l2_bank);
        }

        /* 3. Restore L1 Stage-2 VTTBR_EL2 (VMID 1) */
        if (vcpu->s2 != NULL) {
            nv2_s2_set_active_vttbr(vcpu->s2, vcpu->s2->l1_vttbr_el2);
        }

        /* 4. Restore L0 base CNTVOFF_EL2 */
        if (vcpu->timer != NULL) {
            nv2_timer_exit_l2(vcpu->timer);
        }

        vcpu->stats.l2_to_l1_exits++;
    } else {
        /* Already in L1: capture current live physical *_EL1 before modifying */
        if (vcpu->ops_set && vcpu->ops.hw_read_el1_bank != NULL) {
            vcpu->ops.hw_read_el1_bank(vcpu->ops.ctx, &vcpu->l1_el2_bank);
            nv2_sync_l1_bank_to_nvmem(vcpu);
        } else {
            nv2_sync_nvmem_to_l1_bank(vcpu);
        }
    }

    /* Populate virtual EL2 exception registers (vESR/vELR/vSPSR/vFAR/vHPFAR) */
    uint64_t hpfar = ((fault_ipa >> 12) & 0x0000000FFFFFFFFFULL) << 4;
    uint64_t saved_spsr = guest_pstate;
    if (!from_l2) {
        /* Map physical EL1t/EL1h back to architectural EL2t/EL2h in vSPSR_EL2 */
        uint64_t m = guest_pstate & NV2_SPSR_M_MASK;
        if (m == NV2_SPSR_M_EL1T) {
            saved_spsr = (guest_pstate & ~NV2_SPSR_M_MASK) | NV2_SPSR_M_EL2T;
        } else if (m == NV2_SPSR_M_EL1H) {
            saved_spsr = (guest_pstate & ~NV2_SPSR_M_MASK) | NV2_SPSR_M_EL2H;
        }
    }

    vcpu->l1_el2_bank.esr = esr;
    vcpu->l1_el2_bank.elr = guest_pc;
    vcpu->l1_el2_bank.spsr = saved_spsr;
    vcpu->l1_el2_bank.far = far;
    nv2_sync_l1_bank_to_nvmem(vcpu);
    nv2_vncr_write64(vcpu, NV2_VNCR_OFF_HPFAR_EL2, hpfar);

    /* Restore L1's *_EL2 bank (including freshly populated vESR/vELR/vSPSR/vFAR) */
    if (vcpu->ops_set && vcpu->ops.hw_write_el1_bank != NULL) {
        vcpu->ops.hw_write_el1_bank(vcpu->ops.ctx, &vcpu->l1_el2_bank);
    }

    /* Compute entry vector: vVBAR_EL2 + ARMv8 vector offset */
    uint64_t v_vbar = vcpu->l1_el2_bank.vbar;
    if (v_vbar == 0ULL) {
        v_vbar = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_VBAR_EL2);
    }
    uint64_t vec_off = nv2_compute_vector_offset(from_l2, guest_pstate, exc_type);
    uint64_t target_pc = (v_vbar & ~0x7FFULL) + vec_off;
    uint64_t l1_entry_spsr = NV2_SPSR_M_EL1H | NV2_SPSR_DAIF_MASK; /* 0x3C5 */

    /* Switch mode back to L1 and reprogram host HCR_EL2 (NV=1, NV2=1, NV1=!E2H) */
    vcpu->mode = NV2_MODE_L1;
    vcpu->active_l2_vmid = NV2_VMID_L1_GUEST;
    nv2_apply_host_hcr(vcpu);

    vcpu->next_elr_el2 = target_pc;
    vcpu->next_spsr_el2 = l1_entry_spsr;
    if (vcpu->ops_set) {
        if (vcpu->ops.hw_write_elr_el2 != NULL) {
            vcpu->ops.hw_write_elr_el2(vcpu->ops.ctx, target_pc);
        }
        if (vcpu->ops.hw_write_spsr_el2 != NULL) {
            vcpu->ops.hw_write_spsr_el2(vcpu->ops.ctx, l1_entry_spsr);
        }
    }

    vcpu->stats.injected_exceptions++;
    return true;
}

/* ============================================================================
 * ESR_ISS_DABORT_VNCR (BIT(13)) Backing Page Fault Handler
 * ============================================================================ */

enum nv2_vncr_fault_result nv2_handle_vncr_fault(struct hv_win_nv2_vcpu *vcpu,
                                                 uint64_t esr,
                                                 uint64_t far,
                                                 uint32_t *out_offset)
{
    if (out_offset != NULL) {
        *out_offset = 0u;
    }
    if (vcpu == NULL || !vcpu->enabled) {
        return NV2_VNCR_FAULT_NOT_VNCR;
    }

    uint64_t ec = (esr & NV2_ESR_EC_MASK) >> NV2_ESR_EC_SHIFT;
    if (ec != NV2_ESR_EC_DABT_LOWER || (esr & NV2_ESR_ISS_DABORT_VNCR) == 0ULL) {
        return NV2_VNCR_FAULT_NOT_VNCR;
    }

    vcpu->stats.vncr_faults++;

    /* Verify FAR lies strictly inside [vncr_base_va, vncr_base_va + 4096) */
    if (far < vcpu->vncr_base_va ||
        (far - vcpu->vncr_base_va) >= (uint64_t)NV2_VNCR_SIZE) {
        return NV2_VNCR_FAULT_BAD_ADDR;
    }

    uint32_t offset = (uint32_t)(far - vcpu->vncr_base_va);
    if ((offset & 7u) != 0u) {
        return NV2_VNCR_FAULT_BAD_ADDR;
    }
    if (out_offset != NULL) {
        *out_offset = offset;
    }

    if (vcpu->ops_set && vcpu->ops.map_vncr_backing != NULL) {
        if (!vcpu->ops.map_vncr_backing(vcpu->ops.ctx, vcpu->vncr_base_va, offset)) {
            return NV2_VNCR_FAULT_MAP_FAILED;
        }
    }
    return NV2_VNCR_FAULT_RESOLVED;
}

/* ============================================================================
 * Apple M4 WFI -> WFE Coexistence with vHCR_EL2.TWI Routing
 * ============================================================================ */

enum nv2_wfi_action nv2_handle_wfi(struct hv_win_nv2_vcpu *vcpu,
                                   uint64_t guest_pc,
                                   uint64_t guest_pstate)
{
    if (vcpu != NULL && vcpu->enabled && vcpu->mode == NV2_MODE_L2) {
        uint64_t v_hcr = nv2_vncr_read64(vcpu, NV2_VNCR_OFF_HCR_EL2);
        if ((v_hcr & NV2_HCR_TWI) != 0ULL) {
            /* L1 requested L2 WFI trap: inject virtual WFx (CV=1, COND=0xE, TI=0 WFI)
             * to vVBAR_EL2. Per ARM ARM, vELR_EL2 stays at guest_pc (unadvanced). */
            uint64_t wfi_esr = (NV2_ESR_EC_WFX << NV2_ESR_EC_SHIFT) |
                               NV2_ESR_IL | (1ULL << 24) | (0xEULL << 20);
            nv2_inject_exception_to_l1(vcpu, NV2_EXC_SYNC, wfi_esr,
                                       guest_pc, guest_pstate, 0ULL, 0ULL);
            vcpu->stats.wfi_injected_l1++;
            return NV2_WFI_INJECTED_TO_L1;
        }
    }

    /* Otherwise perform safe M4 L0 WFE wakeup and advance guest PC past WFI (+4) */
    if (vcpu != NULL) {
        if (vcpu->ops_set && vcpu->ops.hw_safe_wfe != NULL) {
            vcpu->ops.hw_safe_wfe(vcpu->ops.ctx);
        }
        vcpu->next_elr_el2 = guest_pc + 4ULL;
        vcpu->next_spsr_el2 = guest_pstate;
        if (vcpu->ops_set && vcpu->ops.hw_write_elr_el2 != NULL) {
            vcpu->ops.hw_write_elr_el2(vcpu->ops.ctx, vcpu->next_elr_el2);
        }
        vcpu->stats.wfi_emulated_wfe++;
    }
    return NV2_WFI_EMULATED_WFE;
}

/* ============================================================================
 * Canonical Read-Only HVC 0xC6000043 (HV_WIN_HVC_NV2_CTRL) Dispatcher
 * ============================================================================ */

bool hv_win_nv2_handle_hvc(struct hv_win_nv2_vcpu *vcpu,
                           uint64_t *x0, uint64_t *x1,
                           uint64_t *x2, uint64_t *x3)
{
    if (x0 == NULL || x1 == NULL || x2 == NULL || x3 == NULL) {
        return false;
    }
    if (*x0 != HV_WIN_HVC_NV2_CTRL) {
        return false;
    }

    /* Strictly deny direct L0 NV2 telemetry HVC from untrusted L2 guests */
    if (vcpu == NULL) {
        *x0 = HV_WIN_NV2_STATUS_NOT_ENABLED;
        *x1 = *x2 = *x3 = 0ULL;
        return true;
    }
    if (vcpu->mode == NV2_MODE_L2) {
        *x0 = HV_WIN_NV2_STATUS_DENIED;
        *x1 = *x2 = *x3 = 0ULL;
        return true;
    }

    uint64_t op = *x1;
    vcpu->stats.hvc_ctrl_queries++;

    if (op == HV_WIN_NV2_OP_QUERY_CAPS) {
        uint64_t caps = 0ULL;
        if (vcpu->enabled) {
            caps |= HV_WIN_NV2_CAP_FEAT_NV2 |
                    HV_WIN_NV2_CAP_SHADOW_S2_4K_16K |
                    HV_WIN_NV2_CAP_HW_ICH_LR_MUX |
                    HV_WIN_NV2_CAP_NESTED_TIMER |
                    HV_WIN_NV2_CAP_VMID0_UAT_SAFE |
                    HV_WIN_NV2_CAP_WX_SUBPAGE_SPLIT;
            if (vcpu->vbs_advertised) {
                caps |= HV_WIN_NV2_CAP_VBS_HVCI;
            }
            if (vcpu->m4_wfi_trap) {
                caps |= HV_WIN_NV2_CAP_M4_WFI_WFE_SAFE;
            }
        }
        uint32_t hw_lrs = (vcpu->gic != NULL) ? vcpu->gic->hw_num_lrs : NV2_GIC_M4_MAX_HW_LRS;
        *x0 = HV_WIN_NV2_STATUS_OK;
        *x1 = caps;
        *x2 = (((uint64_t)hw_lrs) << 32) |
              (((uint64_t)NV2_VMID_L2_MAX) << 16) |
              (((uint64_t)NV2_VMID_L2_MIN) << 8) |
              ((uint64_t)NV2_VMID_L1_GUEST);
        *x3 = vcpu->win_flags & (HV_WIN_FLAG_NV2_NESTED | HV_WIN_FLAG_NV2_VBS);
        return true;
    }

    if (op == HV_WIN_NV2_OP_QUERY_STATUS) {
        uint32_t roots = (vcpu->s2 != NULL) ? vcpu->s2->active_l2_roots : 0u;
        uint64_t active_vttbr = (vcpu->s2 != NULL) ? vcpu->s2->active_vttbr_el2 : 0ULL;
        uint16_t cur_vmid = (vcpu->mode == NV2_MODE_L2) ? vcpu->active_l2_vmid : NV2_VMID_L1_GUEST;

        *x0 = HV_WIN_NV2_STATUS_OK;
        *x1 = (vcpu->enabled ? 1ULL : 0ULL) |
              (((uint64_t)vcpu->mode) << 8) |
              (((uint64_t)cur_vmid) << 16) |
              (((uint64_t)roots) << 32);
        *x2 = active_vttbr;
        *x3 = vcpu->host_hcr_el2;
        return true;
    }

    if (op == HV_WIN_NV2_OP_QUERY_STATS) {
        uint64_t wx_flips = (vcpu->s2 != NULL)
                                ? (vcpu->s2->stats.wx_flips_to_write +
                                   vcpu->s2->stats.wx_flips_to_exec)
                                : 0ULL;
        uint64_t excl_blocks = (vcpu->s2 != NULL) ? vcpu->s2->stats.l0_exclusion_blocks : 0ULL;

        *x0 = HV_WIN_NV2_STATUS_OK;
        *x1 = vcpu->stats.l1_to_l2_erets;
        *x2 = vcpu->stats.l2_to_l1_exits;
        *x3 = (wx_flips & 0xFFFFFFFFULL) | ((excl_blocks & 0xFFFFFFFFULL) << 32);
        return true;
    }

    /* Read-only boundary: reject all unknown/mutating opcodes without modifying state */
    *x0 = HV_WIN_NV2_STATUS_INVALID_ARG;
    *x1 = *x2 = *x3 = 0ULL;
    return true;
}
