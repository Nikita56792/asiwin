/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * AsiWin Wave 13 — Apple M4 FEAT_NV2 Virtual GICv3 ICH_*_EL2 Hardware
 * Multiplexer & Nested Timer Virtualizer
 *
 * Wave 11 Verified Hardware Fact:
 *   Apple M4 implements CPU-side GICv3 ICH_LR0..7_EL2 registers (verified by
 *   Wave 11 Direct ICC 0x03cf13bf). L0 traps L1 hvax64.exe accesses to
 *   ICH_*_EL2 (supporting up to 16 virtual List Registers) and hardware-
 *   multiplexes the highest-priority active/pending virtual LRs onto M4's
 *   physical ICH_LR0..7_EL2 when running L2, syncing state back on L2 exit
 *   and raising virtual Maintenance IRQ (PPI 25) to L1 vEL2.
 *
 * Nested Timers:
 *   Virtualizes CNTHP_{CTL,CVAL,TVAL}_EL2 (PPI 26) and CNTHV_{CTL,CVAL,TVAL}_EL2
 *   (PPI 28), composes hw_CNTVOFF_EL2 = l0_cntvoff + l1_vcntvoff on every
 *   L1 <-> L2 transition with zero QPC drift, and arbitrates L0 (240 Hz / 60 FPS)
 *   vs L1 Hyper-V timer deadlines.
 *
 * Freestanding EL2 C11: integer-only (no FPU/FP), fixed static state, no libc strings.
 */

#ifndef HV_WIN_NV2_GIC_TIMER_H
#define HV_WIN_NV2_GIC_TIMER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ============================================================================
 * AArch64 System Register Encoding Helper (matches ESR_EL2 ISS layout)
 *   Packed as: (op0 << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2
 * ============================================================================ */

#define NV2_SYSREG_ENC(op0, op1, crn, crm, op2)                                                    \
    ((((uint32_t)(op0) & 0x3u) << 14) | (((uint32_t)(op1) & 0x7u) << 11) |                         \
     (((uint32_t)(crn) & 0xFu) << 7) | (((uint32_t)(crm) & 0xFu) << 3) |                           \
     ((uint32_t)(op2) & 0x7u))

/* GICv3 Hypervisor Control Register Encodings (op0=3, op1=4, CRn=12) */
#define NV2_SYS_ICH_AP0R0_EL2       NV2_SYSREG_ENC(3, 4, 12, 8, 0)
#define NV2_SYS_ICH_AP1R0_EL2       NV2_SYSREG_ENC(3, 4, 12, 9, 0)
#define NV2_SYS_ICH_HCR_EL2         NV2_SYSREG_ENC(3, 4, 12, 11, 0)
#define NV2_SYS_ICH_VTR_EL2         NV2_SYSREG_ENC(3, 4, 12, 11, 1)
#define NV2_SYS_ICH_MISR_EL2        NV2_SYSREG_ENC(3, 4, 12, 11, 2)
#define NV2_SYS_ICH_EISR_EL2        NV2_SYSREG_ENC(3, 4, 12, 11, 3)
#define NV2_SYS_ICH_ELRSR_EL2       NV2_SYSREG_ENC(3, 4, 12, 11, 5)
#define NV2_SYS_ICH_VMCR_EL2        NV2_SYSREG_ENC(3, 4, 12, 11, 7)

#define NV2_SYS_ICH_LR0_EL2         NV2_SYSREG_ENC(3, 4, 12, 12, 0)
#define NV2_SYS_ICH_LR7_EL2         NV2_SYSREG_ENC(3, 4, 12, 12, 7)
#define NV2_SYS_ICH_LR8_EL2         NV2_SYSREG_ENC(3, 4, 12, 13, 0)
#define NV2_SYS_ICH_LR15_EL2        NV2_SYSREG_ENC(3, 4, 12, 13, 7)

/* EL2 Generic Timer Register Encodings (op0=3, op1=4, CRn=14) */
#define NV2_SYS_CNTHP_TVAL_EL2      NV2_SYSREG_ENC(3, 4, 14, 2, 0)
#define NV2_SYS_CNTHP_CTL_EL2       NV2_SYSREG_ENC(3, 4, 14, 2, 1)
#define NV2_SYS_CNTHP_CVAL_EL2      NV2_SYSREG_ENC(3, 4, 14, 2, 2)
#define NV2_SYS_CNTHV_TVAL_EL2      NV2_SYSREG_ENC(3, 4, 14, 3, 0)
#define NV2_SYS_CNTHV_CTL_EL2       NV2_SYSREG_ENC(3, 4, 14, 3, 1)
#define NV2_SYS_CNTHV_CVAL_EL2      NV2_SYSREG_ENC(3, 4, 14, 3, 2)

/* ============================================================================
 * GICv3 ICH_*_EL2 Bit Definitions (ARM IHI 0069)
 * ============================================================================ */

#define NV2_GIC_MAX_VIRT_LRS        16u
#define NV2_GIC_M4_MAX_HW_LRS       8u  /* Apple M4 physical ICH_LR0..7_EL2 */

/* Standard ARM SBSA / Windows ARM64 PPI assignments */
#define NV2_PPI_MAINT_IRQ           25u /* GICv3 Hypervisor Maintenance Interrupt */
#define NV2_PPI_HYP_PHYS_TIMER      26u /* CNTHP_EL2 */
#define NV2_PPI_VIRT_TIMER          27u /* CNTV_EL0 */
#define NV2_PPI_HYP_VIRT_TIMER      28u /* CNTHV_EL2 */
#define NV2_PPI_PHYS_TIMER          30u /* CNTP_EL0 */

/* ICH_HCR_EL2 bits */
#define NV2_ICH_HCR_EN              (1ULL << 0)
#define NV2_ICH_HCR_UIE             (1ULL << 1)
#define NV2_ICH_HCR_LRENPIE         (1ULL << 2)
#define NV2_ICH_HCR_NPIE            (1ULL << 3)
#define NV2_ICH_HCR_VGRP0EIE        (1ULL << 4)
#define NV2_ICH_HCR_VGRP0DIE        (1ULL << 5)
#define NV2_ICH_HCR_VGRP1EIE        (1ULL << 6)
#define NV2_ICH_HCR_VGRP1DIE        (1ULL << 7)
#define NV2_ICH_HCR_TC              (1ULL << 10)
#define NV2_ICH_HCR_TALL0           (1ULL << 11)
#define NV2_ICH_HCR_TALL1           (1ULL << 12)
#define NV2_ICH_HCR_TSEI            (1ULL << 13)
#define NV2_ICH_HCR_TDIR            (1ULL << 14)
#define NV2_ICH_HCR_EOICOUNT_SHIFT  27u
#define NV2_ICH_HCR_EOICOUNT_MASK   (0x1FULL << NV2_ICH_HCR_EOICOUNT_SHIFT)

/* ICH_MISR_EL2 bits */
#define NV2_ICH_MISR_EOI            (1ULL << 0)
#define NV2_ICH_MISR_U              (1ULL << 1)
#define NV2_ICH_MISR_LRENP          (1ULL << 2)
#define NV2_ICH_MISR_NP             (1ULL << 3)
#define NV2_ICH_MISR_VGRP0E         (1ULL << 4)
#define NV2_ICH_MISR_VGRP0D         (1ULL << 5)
#define NV2_ICH_MISR_VGRP1E         (1ULL << 6)
#define NV2_ICH_MISR_VGRP1D         (1ULL << 7)

/* ICH_VMCR_EL2 bits */
#define NV2_ICH_VMCR_VENG0          (1ULL << 0)
#define NV2_ICH_VMCR_VENG1          (1ULL << 1)
#define NV2_ICH_VMCR_VACKCTL        (1ULL << 2)
#define NV2_ICH_VMCR_VFIQEN         (1ULL << 3)
#define NV2_ICH_VMCR_VCBPR          (1ULL << 4)
#define NV2_ICH_VMCR_VEOIM          (1ULL << 9)
#define NV2_ICH_VMCR_VBPR1_SHIFT    18u
#define NV2_ICH_VMCR_VBPR0_SHIFT    21u
#define NV2_ICH_VMCR_VPMR_SHIFT     24u
#define NV2_ICH_VMCR_VPMR_MASK      (0xFFULL << NV2_ICH_VMCR_VPMR_SHIFT)

/* ICH_LR<n>_EL2 fields */
#define NV2_ICH_LR_VINTID_MASK      0xFFFFFFFFULL
#define NV2_ICH_LR_PINTID_SHIFT     32u
#define NV2_ICH_LR_PINTID_MASK      (0x3FFULL << NV2_ICH_LR_PINTID_SHIFT)
#define NV2_ICH_LR_EOI              (1ULL << 41) /* valid when HW == 0 */
#define NV2_ICH_LR_PRIO_SHIFT       48u
#define NV2_ICH_LR_PRIO_MASK        (0xFFULL << NV2_ICH_LR_PRIO_SHIFT)
#define NV2_ICH_LR_GROUP            (1ULL << 60) /* 0=Grp0, 1=Grp1 */
#define NV2_ICH_LR_HW               (1ULL << 61)
#define NV2_ICH_LR_STATE_SHIFT      62u
#define NV2_ICH_LR_STATE_MASK       (3ULL << NV2_ICH_LR_STATE_SHIFT)
#define NV2_ICH_LR_STATE_INVALID    (0ULL << NV2_ICH_LR_STATE_SHIFT)
#define NV2_ICH_LR_STATE_PENDING    (1ULL << NV2_ICH_LR_STATE_SHIFT)
#define NV2_ICH_LR_STATE_ACTIVE     (2ULL << NV2_ICH_LR_STATE_SHIFT)
#define NV2_ICH_LR_STATE_PEND_ACT   (3ULL << NV2_ICH_LR_STATE_SHIFT)

/* ICH_VTR_EL2 fields */
#define NV2_ICH_VTR_LISTREGS_MASK   0x1FULL
#define NV2_ICH_VTR_TDS             (1ULL << 19)
#define NV2_ICH_VTR_A3V             (1ULL << 22)
#define NV2_ICH_VTR_PREBITS_SHIFT   26u
#define NV2_ICH_VTR_PRIBITS_SHIFT   29u

/* Generic Timer CTL register bits */
#define NV2_TIMER_CTL_ENABLE        (1ULL << 0)
#define NV2_TIMER_CTL_IMASK         (1ULL << 1)
#define NV2_TIMER_CTL_ISTATUS       (1ULL << 2)

/* ============================================================================
 * Hardware Ops for GICv3 ICH_*_EL2 Multiplexing & Nested Timers
 * ============================================================================ */

struct nv2_gic_hw_ops {
    void *ctx;
    uint64_t (*hw_read_lr)(void *ctx, uint32_t lr_idx);
    void (*hw_write_lr)(void *ctx, uint32_t lr_idx, uint64_t val);
    uint64_t (*hw_read_hcr)(void *ctx);
    void (*hw_write_hcr)(void *ctx, uint64_t val);
    uint64_t (*hw_read_vmcr)(void *ctx);
    void (*hw_write_vmcr)(void *ctx, uint64_t val);
    uint64_t (*hw_read_ap0r0)(void *ctx);
    void (*hw_write_ap0r0)(void *ctx, uint64_t val);
    uint64_t (*hw_read_ap1r0)(void *ctx);
    void (*hw_write_ap1r0)(void *ctx, uint64_t val);
    /* Notify L0 vGIC/state machine to assert/deassert L1 virtual PPI (e.g., PPI 25) */
    void (*set_l1_ppi_level)(void *ctx, uint32_t ppi_intid, bool asserted);
};

struct nv2_timer_hw_ops {
    void *ctx;
    uint64_t (*hw_read_cntpct)(void *ctx);
    void (*hw_write_cntvoff)(void *ctx, uint64_t offset);
    uint64_t (*hw_read_cntvoff)(void *ctx);
    void (*hw_write_cnthp_cval)(void *ctx, uint64_t cval);
    void (*hw_write_cnthp_ctl)(void *ctx, uint64_t ctl);
    void (*set_l1_ppi_level)(void *ctx, uint32_t ppi_intid, bool asserted);
};

/* ============================================================================
 * Per-vCPU GICv3 ICH_*_EL2 Virtualization & Multiplexer State
 * ============================================================================ */

struct nv2_gic_stats {
    uint64_t sysreg_reads;
    uint64_t sysreg_writes;
    uint64_t l2_loads;
    uint64_t l2_syncs;
    uint64_t lr_overflow_events;
    uint64_t maint_irq_assertions;
    uint64_t hw_bit_sanitizations;
};

struct nv2_gic_state {
    struct nv2_gic_hw_ops ops;
    bool ops_set;

    uint32_t v_num_lrs;  /* Virtual LRs exposed to L1 (1..16, default 16) */
    uint32_t hw_num_lrs; /* Physical M4 LRs available (1..8, default 8) */
    bool allow_hw_bit;   /* Default false: prevent L1 from spoofing physical EOI */

    /* L1-visible virtual ICH_*_EL2 registers */
    uint64_t v_hcr;
    uint64_t v_vtr;
    uint64_t v_vmcr;
    uint64_t v_ap0r0;
    uint64_t v_ap1r0;
    uint64_t v_lrs[NV2_GIC_MAX_VIRT_LRS];

    /* Hardware multiplexer mapping while L2 is loaded */
    bool l2_loaded;
    int8_t hw_to_virt[NV2_GIC_M4_MAX_HW_LRS];          /* -1 if HW LR unused */
    bool hw_sanitized_hw_bit[NV2_GIC_M4_MAX_HW_LRS];   /* True if L0 stripped HW bit */
    uint16_t hw_saved_pintid[NV2_GIC_M4_MAX_HW_LRS];   /* Saved pINTID if stripped */
    uint32_t last_overflow_count;                      /* Valid vLRs that didn't fit HW */
    uint64_t loaded_hw_hcr;                            /* Base hw_ICH_HCR_EL2 on L2 entry */

    bool maint_irq_asserted; /* PPI 25 currently asserted to L1 vEL2 */

    struct nv2_gic_stats stats;
};

/* ============================================================================
 * Per-vCPU Nested Timer Virtualizer State
 * ============================================================================ */

struct nv2_timer_stats {
    uint64_t sysreg_reads;
    uint64_t sysreg_writes;
    uint64_t l2_offset_loads;
    uint64_t l1_offset_restores;
    uint64_t cnthp_irqs;
    uint64_t cnthv_irqs;
    uint64_t arbitrations;
};

struct nv2_timer_arb_result {
    uint64_t chosen_hw_deadline;
    bool l0_is_earliest;
    bool cnthp_irq_pending; /* PPI 26 */
    bool cnthv_irq_pending; /* PPI 28 */
};

struct nv2_timer_state {
    struct nv2_timer_hw_ops ops;
    bool ops_set;

    uint64_t l0_cntvoff;   /* L0 base offset for L1 */
    uint64_t l1_vcntvoff;  /* L1's virtual CNTVOFF_EL2 for active L2 */
    uint64_t hw_cntvoff;   /* Currently programmed hardware CNTVOFF_EL2 */
    bool in_l2;

    /* L1 EL2 Physical Timer (CNTHP_*_EL2, PPI 26) */
    uint64_t cnthp_ctl;
    uint64_t cnthp_cval;
    bool cnthp_irq_asserted;

    /* L1 EL2 Virtual Timer (CNTHV_*_EL2, PPI 28) */
    uint64_t cnthv_ctl;
    uint64_t cnthv_cval;
    bool cnthv_irq_asserted;

    struct nv2_timer_stats stats;
};

/* ============================================================================
 * GICv3 ICH_*_EL2 Public API
 * ============================================================================ */

void nv2_gic_init(struct nv2_gic_state *gic, const struct nv2_gic_hw_ops *ops,
                  uint32_t v_num_lrs, uint32_t hw_num_lrs);

/* Derived read-only GICv3 registers */
uint64_t nv2_gic_compute_eisr(const struct nv2_gic_state *gic);
uint64_t nv2_gic_compute_elrsr(const struct nv2_gic_state *gic);
uint64_t nv2_gic_compute_misr(const struct nv2_gic_state *gic);
bool nv2_gic_maint_irq_pending(const struct nv2_gic_state *gic);

/* Trap & emulate L1 MRS/MSR accesses to ICH_*_EL2 */
bool nv2_gic_handle_sysreg(struct nv2_gic_state *gic, uint32_t sysreg_enc,
                           bool is_write, uint64_t *val);

/* Multiplex highest-priority virtual ICH_LR0..15 onto M4 physical ICH_LR0..7 */
uint32_t nv2_gic_load_l2(struct nv2_gic_state *gic);

/* Sync M4 physical ICH_LR0..7 back into virtual state & raise PPI 25 if needed */
bool nv2_gic_sync_from_l2(struct nv2_gic_state *gic);

/* Helper to construct a GICv3 ICH_LR value */
static inline uint64_t nv2_gic_make_lr(uint32_t vintid, uint8_t prio, uint8_t state,
                                       bool group1, bool eoi_maint, bool hw, uint16_t pintid)
{
    uint64_t lr = ((uint64_t)vintid & NV2_ICH_LR_VINTID_MASK) |
                  (((uint64_t)prio << NV2_ICH_LR_PRIO_SHIFT) & NV2_ICH_LR_PRIO_MASK) |
                  (((uint64_t)(state & 3u) << NV2_ICH_LR_STATE_SHIFT) & NV2_ICH_LR_STATE_MASK);
    if (group1) {
        lr |= NV2_ICH_LR_GROUP;
    }
    if (hw) {
        lr |= NV2_ICH_LR_HW |
              (((uint64_t)pintid << NV2_ICH_LR_PINTID_SHIFT) & NV2_ICH_LR_PINTID_MASK);
    } else if (eoi_maint) {
        lr |= NV2_ICH_LR_EOI;
    }
    return lr;
}

/* ============================================================================
 * Nested Timer Virtualizer Public API
 * ============================================================================ */

void nv2_timer_init(struct nv2_timer_state *timer, const struct nv2_timer_hw_ops *ops,
                    uint64_t l0_cntvoff);

/* Trap & emulate L1 MRS/MSR accesses to CNTHP_*_EL2 and CNTHV_*_EL2 */
bool nv2_timer_handle_sysreg(struct nv2_timer_state *timer, uint32_t sysreg_enc,
                             bool is_write, uint64_t *val);

/* Compose hw_CNTVOFF_EL2 = l0_cntvoff + l1_vcntvoff on L1 -> L2 entry */
uint64_t nv2_timer_enter_l2(struct nv2_timer_state *timer, uint64_t l1_vcntvoff);

/* Restore hw_CNTVOFF_EL2 = l0_cntvoff on L2 -> L1 exit */
uint64_t nv2_timer_exit_l2(struct nv2_timer_state *timer);

/* Compute L2 virtual counter with zero QPC drift */
static inline uint64_t nv2_timer_l2_cntvct(const struct nv2_timer_state *timer,
                                           uint64_t now_cntpct)
{
    return now_cntpct - (timer->l0_cntvoff + timer->l1_vcntvoff);
}

/* Arbitrate L0 (240 Hz/60 FPS) vs L1 CNTHP/CNTHV deadlines & assert PPI 26/28 */
void nv2_timer_arbitrate(struct nv2_timer_state *timer, uint64_t now_cntpct,
                         uint64_t l0_next_deadline,
                         struct nv2_timer_arb_result *out);

#endif /* HV_WIN_NV2_GIC_TIMER_H */
