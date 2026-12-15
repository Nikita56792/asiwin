/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * AsiWin Wave 13 — Apple M4 FEAT_NV2 Virtual GICv3 ICH_*_EL2 Hardware
 * Multiplexer & Nested Timer Virtualizer
 *
 * Freestanding EL2 C11 implementation:
 *   - Integer-only (zero FPU/FP types)
 *   - Zero dynamic heap allocation
 *   - Zero libc string dependencies
 */

#include "hv_win_nv2_gic_timer.h"

/* ============================================================================
 * Freestanding Memory Helpers
 * ============================================================================ */

static void nv2_gt_zero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < len; i++) {
        p[i] = 0u;
    }
}

/* ============================================================================
 * Virtual GICv3 ICH_*_EL2 Implementation
 * ============================================================================ */

static uint64_t nv2_gic_build_vtr(uint32_t v_num_lrs)
{
    /* PRIbits = 5 (encoded 4), PREbits = 5 (encoded 4), A3V=1, TDS=1, IDbits=16b (0) */
    uint64_t list_regs = (v_num_lrs > 0u) ? ((uint64_t)(v_num_lrs - 1u) & NV2_ICH_VTR_LISTREGS_MASK) : 0ULL;
    return list_regs |
           NV2_ICH_VTR_TDS |
           NV2_ICH_VTR_A3V |
           (4ULL << NV2_ICH_VTR_PREBITS_SHIFT) |
           (4ULL << NV2_ICH_VTR_PRIBITS_SHIFT);
}

static void nv2_gic_update_maint_irq(struct nv2_gic_state *gic)
{
    bool pending = nv2_gic_maint_irq_pending(gic);
    if (pending && !gic->maint_irq_asserted) {
        gic->stats.maint_irq_assertions++;
    }
    gic->maint_irq_asserted = pending;
    if (gic->ops_set && gic->ops.set_l1_ppi_level != NULL) {
        gic->ops.set_l1_ppi_level(gic->ops.ctx, NV2_PPI_MAINT_IRQ, pending);
    }
}

void nv2_gic_init(struct nv2_gic_state *gic, const struct nv2_gic_hw_ops *ops,
                  uint32_t v_num_lrs, uint32_t hw_num_lrs)
{
    if (gic == NULL) {
        return;
    }
    nv2_gt_zero(gic, sizeof(*gic));

    if (ops != NULL) {
        gic->ops = *ops;
        gic->ops_set = true;
    }

    if (v_num_lrs == 0u || v_num_lrs > NV2_GIC_MAX_VIRT_LRS) {
        v_num_lrs = NV2_GIC_MAX_VIRT_LRS;
    }
    if (hw_num_lrs == 0u || hw_num_lrs > NV2_GIC_M4_MAX_HW_LRS) {
        hw_num_lrs = NV2_GIC_M4_MAX_HW_LRS;
    }

    gic->v_num_lrs = v_num_lrs;
    gic->hw_num_lrs = hw_num_lrs;
    gic->allow_hw_bit = false; /* Hardened default: strip L1 HW bit on M4 */
    gic->v_vtr = nv2_gic_build_vtr(v_num_lrs);

    for (uint32_t i = 0; i < NV2_GIC_M4_MAX_HW_LRS; i++) {
        gic->hw_to_virt[i] = -1;
    }
}

uint64_t nv2_gic_compute_eisr(const struct nv2_gic_state *gic)
{
    if (gic == NULL) {
        return 0ULL;
    }
    uint64_t eisr = 0ULL;
    for (uint32_t i = 0; i < gic->v_num_lrs; i++) {
        uint64_t lr = gic->v_lrs[i];
        uint64_t state = lr & NV2_ICH_LR_STATE_MASK;
        bool is_hw = (lr & NV2_ICH_LR_HW) != 0ULL;
        bool eoi_bit = (lr & NV2_ICH_LR_EOI) != 0ULL;
        if (state == NV2_ICH_LR_STATE_INVALID && !is_hw && eoi_bit) {
            eisr |= (1ULL << i);
        }
    }
    return eisr;
}

uint64_t nv2_gic_compute_elrsr(const struct nv2_gic_state *gic)
{
    if (gic == NULL) {
        return 0ULL;
    }
    uint64_t elrsr = 0ULL;
    for (uint32_t i = 0; i < gic->v_num_lrs; i++) {
        uint64_t lr = gic->v_lrs[i];
        uint64_t state = lr & NV2_ICH_LR_STATE_MASK;
        bool is_hw = (lr & NV2_ICH_LR_HW) != 0ULL;
        bool eoi_bit = (lr & NV2_ICH_LR_EOI) != 0ULL;
        if (state == NV2_ICH_LR_STATE_INVALID && (is_hw || !eoi_bit)) {
            elrsr |= (1ULL << i);
        }
    }
    return elrsr;
}

uint64_t nv2_gic_compute_misr(const struct nv2_gic_state *gic)
{
    if (gic == NULL) {
        return 0ULL;
    }

    uint64_t misr = 0ULL;
    uint32_t valid_count = 0u;
    uint32_t pending_count = 0u;

    for (uint32_t i = 0; i < gic->v_num_lrs; i++) {
        uint64_t state = gic->v_lrs[i] & NV2_ICH_LR_STATE_MASK;
        if (state != NV2_ICH_LR_STATE_INVALID) {
            valid_count++;
        }
        if (state == NV2_ICH_LR_STATE_PENDING || state == NV2_ICH_LR_STATE_PEND_ACT) {
            pending_count++;
        }
    }

    if (nv2_gic_compute_eisr(gic) != 0ULL) {
        misr |= NV2_ICH_MISR_EOI;
    }
    if ((gic->v_hcr & NV2_ICH_HCR_UIE) != 0ULL && valid_count <= 1u) {
        misr |= NV2_ICH_MISR_U;
    }
    uint64_t eoicount = (gic->v_hcr & NV2_ICH_HCR_EOICOUNT_MASK) >> NV2_ICH_HCR_EOICOUNT_SHIFT;
    if ((gic->v_hcr & NV2_ICH_HCR_LRENPIE) != 0ULL && eoicount != 0ULL) {
        misr |= NV2_ICH_MISR_LRENP;
    }
    if ((gic->v_hcr & NV2_ICH_HCR_NPIE) != 0ULL && pending_count == 0u) {
        misr |= NV2_ICH_MISR_NP;
    }
    if ((gic->v_hcr & NV2_ICH_HCR_VGRP0EIE) != 0ULL &&
        (gic->v_vmcr & NV2_ICH_VMCR_VENG0) != 0ULL) {
        misr |= NV2_ICH_MISR_VGRP0E;
    }
    if ((gic->v_hcr & NV2_ICH_HCR_VGRP0DIE) != 0ULL &&
        (gic->v_vmcr & NV2_ICH_VMCR_VENG0) == 0ULL) {
        misr |= NV2_ICH_MISR_VGRP0D;
    }
    if ((gic->v_hcr & NV2_ICH_HCR_VGRP1EIE) != 0ULL &&
        (gic->v_vmcr & NV2_ICH_VMCR_VENG1) != 0ULL) {
        misr |= NV2_ICH_MISR_VGRP1E;
    }
    if ((gic->v_hcr & NV2_ICH_HCR_VGRP1DIE) != 0ULL &&
        (gic->v_vmcr & NV2_ICH_VMCR_VENG1) == 0ULL) {
        misr |= NV2_ICH_MISR_VGRP1D;
    }

    return misr;
}

bool nv2_gic_maint_irq_pending(const struct nv2_gic_state *gic)
{
    if (gic == NULL) {
        return false;
    }
    if ((gic->v_hcr & NV2_ICH_HCR_EN) == 0ULL) {
        return false;
    }
    return nv2_gic_compute_misr(gic) != 0ULL;
}

static bool nv2_gic_decode_lr_index(uint32_t sysreg_enc, uint32_t *out_idx)
{
    if (sysreg_enc >= NV2_SYS_ICH_LR0_EL2 && sysreg_enc <= NV2_SYS_ICH_LR7_EL2) {
        *out_idx = sysreg_enc - NV2_SYS_ICH_LR0_EL2;
        return true;
    }
    if (sysreg_enc >= NV2_SYS_ICH_LR8_EL2 && sysreg_enc <= NV2_SYS_ICH_LR15_EL2) {
        *out_idx = 8u + (sysreg_enc - NV2_SYS_ICH_LR8_EL2);
        return true;
    }
    return false;
}

bool nv2_gic_handle_sysreg(struct nv2_gic_state *gic, uint32_t sysreg_enc,
                           bool is_write, uint64_t *val)
{
    if (gic == NULL || val == NULL) {
        return false;
    }

    uint32_t lr_idx = 0u;
    if (nv2_gic_decode_lr_index(sysreg_enc, &lr_idx)) {
        if (lr_idx >= gic->v_num_lrs) {
            return false; /* Unimplemented virtual LR index */
        }
        if (is_write) {
            gic->v_lrs[lr_idx] = *val;
            gic->stats.sysreg_writes++;
            nv2_gic_update_maint_irq(gic);
        } else {
            *val = gic->v_lrs[lr_idx];
            gic->stats.sysreg_reads++;
        }
        return true;
    }

    switch (sysreg_enc) {
    case NV2_SYS_ICH_VTR_EL2:
        if (is_write) {
            return false; /* Read-only */
        }
        *val = gic->v_vtr;
        gic->stats.sysreg_reads++;
        return true;

    case NV2_SYS_ICH_HCR_EL2:
        if (is_write) {
            /* Mask RES0 bits; preserve architected control + EOIcount bits */
            const uint64_t hcr_rw_mask =
                NV2_ICH_HCR_EN | NV2_ICH_HCR_UIE | NV2_ICH_HCR_LRENPIE |
                NV2_ICH_HCR_NPIE | NV2_ICH_HCR_VGRP0EIE | NV2_ICH_HCR_VGRP0DIE |
                NV2_ICH_HCR_VGRP1EIE | NV2_ICH_HCR_VGRP1DIE | NV2_ICH_HCR_TC |
                NV2_ICH_HCR_TALL0 | NV2_ICH_HCR_TALL1 | NV2_ICH_HCR_TSEI |
                NV2_ICH_HCR_TDIR | NV2_ICH_HCR_EOICOUNT_MASK;
            gic->v_hcr = (*val) & hcr_rw_mask;
            gic->stats.sysreg_writes++;
            nv2_gic_update_maint_irq(gic);
        } else {
            *val = gic->v_hcr;
            gic->stats.sysreg_reads++;
        }
        return true;

    case NV2_SYS_ICH_VMCR_EL2:
        if (is_write) {
            gic->v_vmcr = (*val) & 0xFFFFFFFFULL;
            gic->stats.sysreg_writes++;
            nv2_gic_update_maint_irq(gic);
        } else {
            *val = gic->v_vmcr;
            gic->stats.sysreg_reads++;
        }
        return true;

    case NV2_SYS_ICH_MISR_EL2:
        if (is_write) {
            return false; /* Read-only */
        }
        *val = nv2_gic_compute_misr(gic);
        gic->stats.sysreg_reads++;
        return true;

    case NV2_SYS_ICH_EISR_EL2:
        if (is_write) {
            return false; /* Read-only */
        }
        *val = nv2_gic_compute_eisr(gic);
        gic->stats.sysreg_reads++;
        return true;

    case NV2_SYS_ICH_ELRSR_EL2:
        if (is_write) {
            return false; /* Read-only */
        }
        *val = nv2_gic_compute_elrsr(gic);
        gic->stats.sysreg_reads++;
        return true;

    case NV2_SYS_ICH_AP0R0_EL2:
        if (is_write) {
            gic->v_ap0r0 = (*val) & 0xFFFFFFFFULL;
            gic->stats.sysreg_writes++;
        } else {
            *val = gic->v_ap0r0;
            gic->stats.sysreg_reads++;
        }
        return true;

    case NV2_SYS_ICH_AP1R0_EL2:
        if (is_write) {
            gic->v_ap1r0 = (*val) & 0xFFFFFFFFULL;
            gic->stats.sysreg_writes++;
        } else {
            *val = gic->v_ap1r0;
            gic->stats.sysreg_reads++;
        }
        return true;

    default:
        return false;
    }
}

/* Deterministic GICv3 LR priority comparator: returns true if a outranks b */
static bool nv2_gic_lr_outranks(uint64_t lr_a, uint32_t idx_a,
                                uint64_t lr_b, uint32_t idx_b)
{
    uint64_t st_a = (lr_a & NV2_ICH_LR_STATE_MASK) >> NV2_ICH_LR_STATE_SHIFT;
    uint64_t st_b = (lr_b & NV2_ICH_LR_STATE_MASK) >> NV2_ICH_LR_STATE_SHIFT;
    bool act_a = (st_a == 2ULL || st_a == 3ULL);
    bool act_b = (st_b == 2ULL || st_b == 3ULL);

    /* 1. Active / Pending+Active entries MUST stay resident in HW LRs for EOI matching */
    if (act_a != act_b) {
        return act_a;
    }

    /* 2. Lower numeric priority byte = higher GICv3 priority */
    uint8_t prio_a = (uint8_t)((lr_a & NV2_ICH_LR_PRIO_MASK) >> NV2_ICH_LR_PRIO_SHIFT);
    uint8_t prio_b = (uint8_t)((lr_b & NV2_ICH_LR_PRIO_MASK) >> NV2_ICH_LR_PRIO_SHIFT);
    if (prio_a != prio_b) {
        return prio_a < prio_b;
    }

    /* 3. Group 0 precedes Group 1 */
    bool grp1_a = (lr_a & NV2_ICH_LR_GROUP) != 0ULL;
    bool grp1_b = (lr_b & NV2_ICH_LR_GROUP) != 0ULL;
    if (grp1_a != grp1_b) {
        return !grp1_a;
    }

    /* 4. Stable index tie-breaker */
    return idx_a < idx_b;
}

uint32_t nv2_gic_load_l2(struct nv2_gic_state *gic)
{
    if (gic == NULL) {
        return 0u;
    }

    /* Collect all valid (State != Invalid) virtual LR indices */
    uint32_t cand[NV2_GIC_MAX_VIRT_LRS];
    uint32_t cand_count = 0u;
    for (uint32_t i = 0; i < gic->v_num_lrs; i++) {
        if ((gic->v_lrs[i] & NV2_ICH_LR_STATE_MASK) != NV2_ICH_LR_STATE_INVALID) {
            cand[cand_count++] = i;
        }
    }

    /* Insertion sort candidates by GICv3 priority (N <= 16, zero heap) */
    for (uint32_t i = 1u; i < cand_count; i++) {
        uint32_t key_idx = cand[i];
        uint64_t key_lr = gic->v_lrs[key_idx];
        uint32_t j = i;
        while (j > 0u && nv2_gic_lr_outranks(key_lr, key_idx,
                                             gic->v_lrs[cand[j - 1u]], cand[j - 1u])) {
            cand[j] = cand[j - 1u];
            j--;
        }
        cand[j] = key_idx;
    }

    uint32_t load_count = (cand_count < gic->hw_num_lrs) ? cand_count : gic->hw_num_lrs;
    uint32_t overflow = (cand_count > gic->hw_num_lrs) ? (cand_count - gic->hw_num_lrs) : 0u;

    for (uint32_t slot = 0; slot < gic->hw_num_lrs; slot++) {
        gic->hw_to_virt[slot] = -1;
        gic->hw_sanitized_hw_bit[slot] = false;
        gic->hw_saved_pintid[slot] = 0u;

        uint64_t hw_val = 0ULL;
        if (slot < load_count) {
            uint32_t vidx = cand[slot];
            uint64_t vlr = gic->v_lrs[vidx];
            gic->hw_to_virt[slot] = (int8_t)vidx;

            if (!gic->allow_hw_bit && (vlr & NV2_ICH_LR_HW) != 0ULL) {
                /* Security: never let L1 spoof physical AIC/GIC EOI via HW bit */
                gic->hw_sanitized_hw_bit[slot] = true;
                gic->hw_saved_pintid[slot] =
                    (uint16_t)((vlr & NV2_ICH_LR_PINTID_MASK) >> NV2_ICH_LR_PINTID_SHIFT);
                hw_val = (vlr & ~(NV2_ICH_LR_HW | NV2_ICH_LR_PINTID_MASK)) | NV2_ICH_LR_EOI;
                gic->stats.hw_bit_sanitizations++;
            } else {
                hw_val = vlr;
            }
        }

        if (gic->ops_set && gic->ops.hw_write_lr != NULL) {
            gic->ops.hw_write_lr(gic->ops.ctx, slot, hw_val);
        }
    }

    /* Program M4 physical VMCR, AP0R0, AP1R0, and HCR */
    uint64_t hw_hcr = gic->v_hcr & ~(NV2_ICH_HCR_EOICOUNT_MASK);
    if (overflow > 0u) {
        /* Force hardware underflow/NP maintenance trap to L0 so L0 refills overflow LRs */
        hw_hcr |= NV2_ICH_HCR_UIE | NV2_ICH_HCR_NPIE;
        gic->stats.lr_overflow_events++;
    }

    if (gic->ops_set) {
        if (gic->ops.hw_write_vmcr != NULL) {
            gic->ops.hw_write_vmcr(gic->ops.ctx, gic->v_vmcr);
        }
        if (gic->ops.hw_write_ap0r0 != NULL) {
            gic->ops.hw_write_ap0r0(gic->ops.ctx, gic->v_ap0r0);
        }
        if (gic->ops.hw_write_ap1r0 != NULL) {
            gic->ops.hw_write_ap1r0(gic->ops.ctx, gic->v_ap1r0);
        }
        if (gic->ops.hw_write_hcr != NULL) {
            gic->ops.hw_write_hcr(gic->ops.ctx, hw_hcr);
        }
    }

    gic->loaded_hw_hcr = hw_hcr;
    gic->last_overflow_count = overflow;
    gic->l2_loaded = true;
    gic->stats.l2_loads++;
    return load_count;
}

bool nv2_gic_sync_from_l2(struct nv2_gic_state *gic)
{
    if (gic == NULL) {
        return false;
    }

    if (gic->l2_loaded) {
        for (uint32_t slot = 0; slot < gic->hw_num_lrs; slot++) {
            int8_t vidx = gic->hw_to_virt[slot];
            if (vidx >= 0 && (uint32_t)vidx < gic->v_num_lrs) {
                uint64_t hw_val = (gic->ops_set && gic->ops.hw_read_lr != NULL)
                                      ? gic->ops.hw_read_lr(gic->ops.ctx, slot)
                                      : 0ULL;

                if (gic->hw_sanitized_hw_bit[slot]) {
                    /* Restore L1's HW=1 & pINTID while keeping hardware's updated State */
                    uint64_t state_bits = hw_val & NV2_ICH_LR_STATE_MASK;
                    uint64_t restored = (hw_val & ~(NV2_ICH_LR_EOI | NV2_ICH_LR_PINTID_MASK)) |
                                        NV2_ICH_LR_HW |
                                        (((uint64_t)gic->hw_saved_pintid[slot]
                                          << NV2_ICH_LR_PINTID_SHIFT) &
                                         NV2_ICH_LR_PINTID_MASK);
                    restored = (restored & ~NV2_ICH_LR_STATE_MASK) | state_bits;
                    gic->v_lrs[vidx] = restored;
                } else {
                    gic->v_lrs[vidx] = hw_val;
                }
            }

            /* Scrub physical M4 LR so L2 virtual IRQs never bleed into L1 */
            if (gic->ops_set && gic->ops.hw_write_lr != NULL) {
                gic->ops.hw_write_lr(gic->ops.ctx, slot, 0ULL);
            }
            gic->hw_to_virt[slot] = -1;
            gic->hw_sanitized_hw_bit[slot] = false;
            gic->hw_saved_pintid[slot] = 0u;
        }

        if (gic->ops_set) {
            if (gic->ops.hw_read_vmcr != NULL) {
                gic->v_vmcr = gic->ops.hw_read_vmcr(gic->ops.ctx) & 0xFFFFFFFFULL;
            }
            if (gic->ops.hw_read_ap0r0 != NULL) {
                gic->v_ap0r0 = gic->ops.hw_read_ap0r0(gic->ops.ctx) & 0xFFFFFFFFULL;
            }
            if (gic->ops.hw_read_ap1r0 != NULL) {
                gic->v_ap1r0 = gic->ops.hw_read_ap1r0(gic->ops.ctx) & 0xFFFFFFFFULL;
            }
            if (gic->ops.hw_read_hcr != NULL) {
                uint64_t hw_hcr_now = gic->ops.hw_read_hcr(gic->ops.ctx);
                uint64_t hw_eoi_cnt =
                    (hw_hcr_now & NV2_ICH_HCR_EOICOUNT_MASK) >> NV2_ICH_HCR_EOICOUNT_SHIFT;
                if (hw_eoi_cnt != 0ULL) {
                    uint64_t cur_eoi_cnt =
                        (gic->v_hcr & NV2_ICH_HCR_EOICOUNT_MASK) >> NV2_ICH_HCR_EOICOUNT_SHIFT;
                    uint64_t sum = cur_eoi_cnt + hw_eoi_cnt;
                    if (sum > 31ULL) {
                        sum = 31ULL;
                    }
                    gic->v_hcr = (gic->v_hcr & ~NV2_ICH_HCR_EOICOUNT_MASK) |
                                 (sum << NV2_ICH_HCR_EOICOUNT_SHIFT);
                }
            }
            if (gic->ops.hw_write_hcr != NULL) {
                /* Disable L2 virtual interface while L1 vEL2 runs */
                gic->ops.hw_write_hcr(gic->ops.ctx, 0ULL);
            }
        }

        gic->l2_loaded = false;
        gic->stats.l2_syncs++;
    }

    nv2_gic_update_maint_irq(gic);
    return gic->maint_irq_asserted;
}

/* ============================================================================
 * Nested Timer Virtualizer Implementation
 * ============================================================================ */

static uint64_t nv2_timer_now_cntpct(const struct nv2_timer_state *timer)
{
    if (timer != NULL && timer->ops_set && timer->ops.hw_read_cntpct != NULL) {
        return timer->ops.hw_read_cntpct(timer->ops.ctx);
    }
    return 0ULL;
}

static bool nv2_timer_condition_met(uint64_t now_ticks, uint64_t cval)
{
    /* ARMv8 Generic Timer compare: (now - cval) >= 0 in 64-bit signed arithmetic */
    return (int64_t)(now_ticks - cval) >= 0;
}

static void nv2_timer_refresh_irqs(struct nv2_timer_state *timer, uint64_t now_cntpct)
{
    /* L1 CNTHP (PPI 26) compares against physical counter CNTPCT_EL0 */
    bool hp_en = (timer->cnthp_ctl & NV2_TIMER_CTL_ENABLE) != 0ULL;
    bool hp_mask = (timer->cnthp_ctl & NV2_TIMER_CTL_IMASK) != 0ULL;
    bool hp_met = hp_en && nv2_timer_condition_met(now_cntpct, timer->cnthp_cval);

    if (hp_met) {
        timer->cnthp_ctl |= NV2_TIMER_CTL_ISTATUS;
    } else {
        timer->cnthp_ctl &= ~NV2_TIMER_CTL_ISTATUS;
    }
    bool hp_irq = hp_met && !hp_mask;
    if (hp_irq && !timer->cnthp_irq_asserted) {
        timer->stats.cnthp_irqs++;
    }
    timer->cnthp_irq_asserted = hp_irq;
    if (timer->ops_set && timer->ops.set_l1_ppi_level != NULL) {
        timer->ops.set_l1_ppi_level(timer->ops.ctx, NV2_PPI_HYP_PHYS_TIMER, hp_irq);
    }

    /* L1 CNTHV (PPI 28) compares against L1's virtual counter (CNTPCT - l0_cntvoff) */
    uint64_t now_l1_virt = now_cntpct - timer->l0_cntvoff;
    bool hv_en = (timer->cnthv_ctl & NV2_TIMER_CTL_ENABLE) != 0ULL;
    bool hv_mask = (timer->cnthv_ctl & NV2_TIMER_CTL_IMASK) != 0ULL;
    bool hv_met = hv_en && nv2_timer_condition_met(now_l1_virt, timer->cnthv_cval);

    if (hv_met) {
        timer->cnthv_ctl |= NV2_TIMER_CTL_ISTATUS;
    } else {
        timer->cnthv_ctl &= ~NV2_TIMER_CTL_ISTATUS;
    }
    bool hv_irq = hv_met && !hv_mask;
    if (hv_irq && !timer->cnthv_irq_asserted) {
        timer->stats.cnthv_irqs++;
    }
    timer->cnthv_irq_asserted = hv_irq;
    if (timer->ops_set && timer->ops.set_l1_ppi_level != NULL) {
        timer->ops.set_l1_ppi_level(timer->ops.ctx, NV2_PPI_HYP_VIRT_TIMER, hv_irq);
    }
}

void nv2_timer_init(struct nv2_timer_state *timer, const struct nv2_timer_hw_ops *ops,
                    uint64_t l0_cntvoff)
{
    if (timer == NULL) {
        return;
    }
    nv2_gt_zero(timer, sizeof(*timer));

    if (ops != NULL) {
        timer->ops = *ops;
        timer->ops_set = true;
    }

    timer->l0_cntvoff = l0_cntvoff;
    timer->l1_vcntvoff = 0ULL;
    timer->hw_cntvoff = l0_cntvoff;
    timer->in_l2 = false;

    if (timer->ops_set && timer->ops.hw_write_cntvoff != NULL) {
        timer->ops.hw_write_cntvoff(timer->ops.ctx, l0_cntvoff);
    }
}

bool nv2_timer_handle_sysreg(struct nv2_timer_state *timer, uint32_t sysreg_enc,
                             bool is_write, uint64_t *val)
{
    if (timer == NULL || val == NULL) {
        return false;
    }

    uint64_t now_cntpct = nv2_timer_now_cntpct(timer);
    uint64_t now_l1_virt = now_cntpct - timer->l0_cntvoff;

    switch (sysreg_enc) {
    case NV2_SYS_CNTHP_CTL_EL2:
        if (is_write) {
            timer->cnthp_ctl = (*val) & (NV2_TIMER_CTL_ENABLE | NV2_TIMER_CTL_IMASK);
            nv2_timer_refresh_irqs(timer, now_cntpct);
            timer->stats.sysreg_writes++;
        } else {
            nv2_timer_refresh_irqs(timer, now_cntpct);
            *val = timer->cnthp_ctl;
            timer->stats.sysreg_reads++;
        }
        return true;

    case NV2_SYS_CNTHP_CVAL_EL2:
        if (is_write) {
            timer->cnthp_cval = *val;
            nv2_timer_refresh_irqs(timer, now_cntpct);
            timer->stats.sysreg_writes++;
        } else {
            *val = timer->cnthp_cval;
            timer->stats.sysreg_reads++;
        }
        return true;

    case NV2_SYS_CNTHP_TVAL_EL2:
        if (is_write) {
            int64_t signed_tval = (int64_t)(int32_t)(uint32_t)(*val);
            timer->cnthp_cval = now_cntpct + (uint64_t)signed_tval;
            nv2_timer_refresh_irqs(timer, now_cntpct);
            timer->stats.sysreg_writes++;
        } else {
            uint32_t tval32 = (uint32_t)(timer->cnthp_cval - now_cntpct);
            *val = (uint64_t)tval32;
            timer->stats.sysreg_reads++;
        }
        return true;

    case NV2_SYS_CNTHV_CTL_EL2:
        if (is_write) {
            timer->cnthv_ctl = (*val) & (NV2_TIMER_CTL_ENABLE | NV2_TIMER_CTL_IMASK);
            nv2_timer_refresh_irqs(timer, now_cntpct);
            timer->stats.sysreg_writes++;
        } else {
            nv2_timer_refresh_irqs(timer, now_cntpct);
            *val = timer->cnthv_ctl;
            timer->stats.sysreg_reads++;
        }
        return true;

    case NV2_SYS_CNTHV_CVAL_EL2:
        if (is_write) {
            timer->cnthv_cval = *val;
            nv2_timer_refresh_irqs(timer, now_cntpct);
            timer->stats.sysreg_writes++;
        } else {
            *val = timer->cnthv_cval;
            timer->stats.sysreg_reads++;
        }
        return true;

    case NV2_SYS_CNTHV_TVAL_EL2:
        if (is_write) {
            int64_t signed_tval = (int64_t)(int32_t)(uint32_t)(*val);
            timer->cnthv_cval = now_l1_virt + (uint64_t)signed_tval;
            nv2_timer_refresh_irqs(timer, now_cntpct);
            timer->stats.sysreg_writes++;
        } else {
            uint32_t tval32 = (uint32_t)(timer->cnthv_cval - now_l1_virt);
            *val = (uint64_t)tval32;
            timer->stats.sysreg_reads++;
        }
        return true;

    default:
        return false;
    }
}

uint64_t nv2_timer_enter_l2(struct nv2_timer_state *timer, uint64_t l1_vcntvoff)
{
    if (timer == NULL) {
        return 0ULL;
    }
    timer->l1_vcntvoff = l1_vcntvoff;
    /* Exact 64-bit unsigned composition: CNTVCT_L2 = CNTPCT - (l0 + l1) = CNTVCT_L1 - l1 */
    uint64_t composed = timer->l0_cntvoff + l1_vcntvoff;
    timer->hw_cntvoff = composed;
    timer->in_l2 = true;
    timer->stats.l2_offset_loads++;

    if (timer->ops_set && timer->ops.hw_write_cntvoff != NULL) {
        timer->ops.hw_write_cntvoff(timer->ops.ctx, composed);
    }
    return composed;
}

uint64_t nv2_timer_exit_l2(struct nv2_timer_state *timer)
{
    if (timer == NULL) {
        return 0ULL;
    }
    timer->hw_cntvoff = timer->l0_cntvoff;
    timer->in_l2 = false;
    timer->stats.l1_offset_restores++;

    if (timer->ops_set && timer->ops.hw_write_cntvoff != NULL) {
        timer->ops.hw_write_cntvoff(timer->ops.ctx, timer->l0_cntvoff);
    }
    return timer->l0_cntvoff;
}

void nv2_timer_arbitrate(struct nv2_timer_state *timer, uint64_t now_cntpct,
                         uint64_t l0_next_deadline,
                         struct nv2_timer_arb_result *out)
{
    if (timer == NULL) {
        return;
    }

    nv2_timer_refresh_irqs(timer, now_cntpct);

    uint64_t best = l0_next_deadline;
    bool l0_earliest = true;

    /* Check L1 CNTHP deadline if enabled, unmasked, and not yet expired */
    if ((timer->cnthp_ctl & NV2_TIMER_CTL_ENABLE) != 0ULL &&
        (timer->cnthp_ctl & NV2_TIMER_CTL_IMASK) == 0ULL &&
        !timer->cnthp_irq_asserted) {
        if ((int64_t)(timer->cnthp_cval - best) < 0) {
            best = timer->cnthp_cval;
            l0_earliest = false;
        }
    }

    /* Check L1 CNTHV deadline mapped back to physical counter domain (cval + l0_cntvoff) */
    if ((timer->cnthv_ctl & NV2_TIMER_CTL_ENABLE) != 0ULL &&
        (timer->cnthv_ctl & NV2_TIMER_CTL_IMASK) == 0ULL &&
        !timer->cnthv_irq_asserted) {
        uint64_t hv_phys_deadline = timer->cnthv_cval + timer->l0_cntvoff;
        if ((int64_t)(hv_phys_deadline - best) < 0) {
            best = hv_phys_deadline;
            l0_earliest = false;
        }
    }

    if (timer->ops_set) {
        if (timer->ops.hw_write_cnthp_cval != NULL) {
            timer->ops.hw_write_cnthp_cval(timer->ops.ctx, best);
        }
        if (timer->ops.hw_write_cnthp_ctl != NULL) {
            timer->ops.hw_write_cnthp_ctl(timer->ops.ctx, NV2_TIMER_CTL_ENABLE);
        }
    }

    timer->stats.arbitrations++;

    if (out != NULL) {
        out->chosen_hw_deadline = best;
        out->l0_is_earliest = l0_earliest;
        out->cnthp_irq_pending = timer->cnthp_irq_asserted;
        out->cnthv_irq_pending = timer->cnthv_irq_asserted;
    }
}
