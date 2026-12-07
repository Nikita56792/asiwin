/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ane_hw.h - Freestanding C11 Apple Neural Engine (H13/H14/H16) Core
 *
 * Implements:
 *   1. Real 2-level 16 KiB DART-T8110 / DART-T8020 IOMMU engine (`apple_ane_dart_*`)
 *      with synchronized triple-instance programming (`DARTLLT`, `DARTBRD`, `DARTBWR`),
 *      bit-exact TTBR / L1 / L2 PTE encodings verified against `m1n1/src/dart.c`,
 *      44-bit PA support (safe above 32 GiB and 1 TB DRAM), scatter-gather mapping,
 *      and full 2-level software translation verification.
 *   2. SError-proof staged hardware bring-up state machine:
 *        UNINIT -> BARS_MAPPED -> PMGR_CHECK -> DART_READY -> TQ_READY -> RUNNING
 *      (with safe STUB_ACPI / HW_GATED / IDLE_D3 / FAULTED states that NEVER touch
 *      power-gated MMIO before verifying EL2 + PMGR active state).
 *   3. H14 ANE Task Manager (TM) / 8-Queue Task Queue (TQ) / 256-bit Task
 *      Descriptor (TD) ring builder, monotonic 64-bit fence completion tracker,
 *      IRQ handler, watchdog timeout self-healing reset (with 5-reset storm guard),
 *      and D0 <-> D3 idle power gating (0 mW idle & Modern Standby).
 *
 * Register Verification Honesty Note:
 *   - 100% Live-ADT Verified (`mac14_2_adt_live.bin` & `mac16_5_iodt_raw.txt`):
 *       All ANE / DART-ANE / PMGR physical BAR bases & sizes, AIC2/AIC3 IRQs,
 *       PMGR PS offsets (`MMX`, `ANE_SYS`, `ANE_CPU`), triple-DART instances
 *       (`DARTLLT`/`DARTBRD`/`DARTBWR`/`DAPFLLT`), and DART-T8110 register layout.
 *   - Open-Source Reverse-Engineered / Modelled (`eiln/ane` / `libane` / `anxd`):
 *       TM / TQ / TD MMIO register offsets inside the `/arm-io/ane` engine BAR
 *       follow the documented H13/H14 TM/TQ programming model and remain gated
 *       behind Wave 32 EL2 `HV_WIN_FLAG_ANE` + Gate N0 live bare-metal probe.
 *
 * Freestanding C11: zero libc, zero FPU, zero bare static-assert keywords.
 */

#ifndef APPLE_ANE_HW_H_
#define APPLE_ANE_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_ane_soc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. Real 2-Level 16 KiB DART-T8110 / DART-T8020 Page-Table Engine
 * ========================================================================== */

#define AANE_DART_PAGE_SHIFT           14u
#define AANE_DART_PAGE_SIZE            (1u << AANE_DART_PAGE_SHIFT) /* 16384 */
#define AANE_DART_PAGE_MASK            ((uint64_t)AANE_DART_PAGE_SIZE - 1ULL)
#define AANE_DART_ENTRIES_PER_TABLE    2048u /* 16 KiB / 8 bytes */
#define AANE_DART_L2_SHIFT             14u   /* IOVA bits [24:14] -> 11-bit L2 index */
#define AANE_DART_L1_SHIFT             25u   /* IOVA bits [35:25] -> 11-bit L1 index */
#define AANE_DART_INDEX_MASK           0x7FFu
#define AANE_DART_L2_SPAN_BYTES        ((uint64_t)AANE_DART_ENTRIES_PER_TABLE * AANE_DART_PAGE_SIZE)
#define AANE_DART_MAX_L2_TABLES        16u   /* Up to 512 MiB IOVA coverage per device */
#define AANE_DART_MAX_MAPPINGS         256u  /* Matches APPLE_ANE_MAX_SURFACES */
#define AANE_DART_MAX_PA_BITS          44u   /* T8110 architectural PA[43:14] ceiling */
#define AANE_DART_TLB_POLL_MAX         10000u
#define AANE_DART_FW_RESERVE_BYTES     0x01000000ULL /* Reserve first 16 MiB IOVA for __TEXT;__DATA */

/* Shared DART identification registers */
#define AANE_DART_PARAMS1              0x0000u
#define AANE_DART_PARAMS2              0x0004u
#define AANE_DART_T8110_PARAMS3        0x0008u
#define AANE_DART_T8110_PARAMS4        0x000Cu
#define AANE_DART_PARAMS1_PS_SHIFT     24u
#define AANE_DART_PARAMS1_PS_MASK      (0xFu << 24)
#define AANE_DART_PARAMS1_16K_PS       2u    /* (4096 << 2) == 16384 */
#define AANE_DART_T8110_P3_PA_MASK     0x000000FFu
#define AANE_DART_T8110_P4_SIDS_MASK   0x000001FFu

/* DART-T8020 registers (M1 T8103 — verified against m1n1 dart.c) */
#define AANE_DART_T8020_STREAM_CMD     0x0020u
#define AANE_DART_T8020_CMD_BUSY       (1u << 2)
#define AANE_DART_T8020_CMD_INVALIDATE (1u << 20)
#define AANE_DART_T8020_STREAM_SELECT  0x0034u
#define AANE_DART_T8020_ERROR          0x0040u
#define AANE_DART_T8020_ERROR_FLAG     (1u << 31)
#define AANE_DART_T8020_ERROR_ADDR_LO  0x0050u
#define AANE_DART_T8020_ERROR_ADDR_HI  0x0054u
#define AANE_DART_T8020_CONFIG         0x0060u
#define AANE_DART_T8020_CONFIG_LOCK    (1u << 15)
#define AANE_DART_T8020_ENABLE_STREAMS 0x00FCu
#define AANE_DART_T8020_TCR_BASE       0x0100u
#define AANE_DART_T8020_TCR_XLAT_EN    (1u << 7)
#define AANE_DART_T8020_TTBR_BASE      0x0200u
#define AANE_DART_T8020_TTBR_STRIDE    16u
#define AANE_DART_T8020_TTBR_VALID     (1u << 31)
#define AANE_DART_T8020_TTBR_SHIFT     12u

/* DART-T8110 registers (M2 / M4 — verified against live T8112 dart-ane & m1n1 dart.c) */
#define AANE_DART_T8110_TLB_CMD        0x0080u
#define AANE_DART_T8110_TLB_FLUSH_ALL  (0u << 8)
#define AANE_DART_T8110_TLB_FLUSH_SID  (1u << 8)
#define AANE_DART_T8110_TLB_BUSY       (1u << 31)
#define AANE_DART_T8110_TLB_SID_MASK   0x00FFu
#define AANE_DART_T8110_ERROR          0x0100u
#define AANE_DART_T8110_ERROR_FLAG     (1u << 31)
#define AANE_DART_T8110_ERROR_ADDR_LO  0x0170u
#define AANE_DART_T8110_ERROR_ADDR_HI  0x0174u
#define AANE_DART_T8110_PROTECT        0x0200u
#define AANE_DART_T8110_PROTECT_TTBR   (1u << 0)
#define AANE_DART_T8110_ENABLE_STREAMS 0x0C00u
#define AANE_DART_T8110_TCR_BASE       0x1000u
#define AANE_DART_T8110_TCR_XLAT_EN    (1u << 0)
#define AANE_DART_T8110_TTBR_BASE      0x1400u
#define AANE_DART_T8110_TTBR_VALID     (1u << 0)
#define AANE_DART_T8110_TTBR_SHIFT     14u
#define AANE_DART_T8110_TTBR_ADDR_SHF  2u

/* Protection flags & hardware PTE encodings */
#define AANE_DART_PROT_READ            (1u << 0)
#define AANE_DART_PROT_WRITE           (1u << 1)
#define AANE_DART_PROT_RW              (AANE_DART_PROT_READ | AANE_DART_PROT_WRITE)

#define AANE_DART_PTE_VALID            (1ULL << 0)
#define AANE_DART_PTE_SP_END_FULL      (0xFFFULL << 40)

/* T8020 PTE bits */
#define AANE_DART_T8020_PTE_DIS_SP     (1ULL << 1)
#define AANE_DART_T8020_NO_WRITE       (1ULL << 7)
#define AANE_DART_T8020_NO_READ        (1ULL << 8)
#define AANE_DART_T8020_PADDR_MASK     0x000000FFFFFFC000ULL /* PA[39:14] in [39:14] */

/* T8110 PTE bits */
#define AANE_DART_T8110_PTE_REALTIME   (1ULL << 1)
#define AANE_DART_T8110_NO_WRITE       (1ULL << 2)
#define AANE_DART_T8110_NO_READ        (1ULL << 3)
#define AANE_DART_T8110_PADDR_SHIFT    4u
#define AANE_DART_T8110_PADDR_MASK     0x000000FFFFFFFC00ULL /* PA[43:14] in [39:10] */

/* Pre-allocated 16 KiB-aligned 2-level page table backing pool (zero kernel heap) */
typedef struct apple_ane_dart_pt_pool {
    uint64_t *l1_va;
    uint64_t  l1_pa;
    uint32_t  l2_count;
    uint64_t *l2_va[AANE_DART_MAX_L2_TABLES];
    uint64_t  l2_pa[AANE_DART_MAX_L2_TABLES];
} apple_ane_dart_pt_pool_t;

typedef struct apple_ane_dart_l2_slot {
    bool      bound;
    uint32_t  l1_index;      /* L1 index [0..2047] bound to this L2 table */
    uint32_t  mapped_pages;  /* Reference count of active leaf PTEs */
    uint64_t *va;
    uint64_t  pa;
} apple_ane_dart_l2_slot_t;

typedef struct apple_ane_dart_mapping {
    bool     in_use;
    uint32_t sid;
    uint64_t iova;
    uint64_t pa_first;
    uint64_t size;
    uint32_t page_count;
    uint32_t prot;
    bool     contiguous;
} apple_ane_dart_mapping_t;

typedef struct apple_ane_dart {
    apple_ane_mmio_ops_t     mmio;
    apple_ane_dart_ver_t     version;
    uint32_t                 bars_mapped_mask;
    uint32_t                 sid_count;
    uint32_t                 enabled_sid_mask;
    uint32_t                 pa_bits;
    bool                     locked;
    bool                     initialized;

    /* Dynamic IOVA window (leaves first 16 MiB of vm_base for __TEXT;__DATA) */
    uint64_t                 iova_base;
    uint64_t                 iova_limit;
    uint64_t                 next_iova_cursor;

    /* 2-level 16 KiB page tables */
    uint64_t                *l1_va;
    uint64_t                 l1_pa;
    uint32_t                 l2_pool_size;
    apple_ane_dart_l2_slot_t l2_slots[AANE_DART_MAX_L2_TABLES];

    /* Active surface mappings & telemetry */
    apple_ane_dart_mapping_t mappings[AANE_DART_MAX_MAPPINGS];
    uint32_t                 active_mappings;
    uint64_t                 mapped_bytes;
    uint64_t                 tlb_flushes;
    uint64_t                 fault_count;
    uint64_t                 last_fault_iova;
    uint32_t                 last_fault_status;
} apple_ane_dart_t;

/* DART low-level bit encoding & signature verification */
bool     apple_ane_dart_validate_signature(apple_ane_dart_ver_t ver,
                                           uint32_t p1, uint32_t p2,
                                           uint32_t p3, uint32_t p4);
uint32_t apple_ane_dart_encode_ttbr(apple_ane_dart_ver_t ver, uint64_t l1_pa);
uint64_t apple_ane_dart_encode_l1(apple_ane_dart_ver_t ver, uint64_t l2_pa);
uint64_t apple_ane_dart_decode_l1(apple_ane_dart_ver_t ver, uint64_t l1_entry);
uint64_t apple_ane_dart_encode_l2(apple_ane_dart_ver_t ver, uint64_t pa, uint32_t prot);
uint64_t apple_ane_dart_decode_l2(apple_ane_dart_ver_t ver, uint64_t l2_entry);

/* DART lifecycle, multi-instance TTBR/TCR programming, & 2-level surface mapping */
apple_ane_status_t apple_ane_dart_init(apple_ane_dart_t *dart,
                                       const apple_ane_dart_desc_t *desc,
                                       const apple_ane_mmio_ops_t *mmio,
                                       uint32_t bars_mapped_mask,
                                       const apple_ane_dart_pt_pool_t *pool);
apple_ane_status_t apple_ane_dart_restore_hw(apple_ane_dart_t *dart);
apple_ane_status_t apple_ane_dart_enable_sid(apple_ane_dart_t *dart, uint32_t sid);
apple_ane_status_t apple_ane_dart_flush_tlb(apple_ane_dart_t *dart, uint32_t sid);
apple_ane_status_t apple_ane_dart_map(apple_ane_dart_t *dart,
                                      uint32_t sid,
                                      uint64_t pa,
                                      uint64_t size,
                                      uint32_t prot,
                                      uint64_t *iova_out);
apple_ane_status_t apple_ane_dart_map_sg(apple_ane_dart_t *dart,
                                         uint32_t sid,
                                         const uint64_t *page_pas,
                                         uint32_t page_count,
                                         uint32_t prot,
                                         uint64_t *iova_out);
apple_ane_status_t apple_ane_dart_unmap(apple_ane_dart_t *dart, uint64_t iova);
apple_ane_status_t apple_ane_dart_translate(const apple_ane_dart_t *dart,
                                            uint32_t sid,
                                            uint64_t iova,
                                            uint64_t *pa_out);
bool               apple_ane_dart_check_fault(apple_ane_dart_t *dart);

/* ==========================================================================
 * 2. H13 / H14 ANE Task Manager (TM) & Task Queue (TQ) Register Model
 * ==========================================================================
 *
 * Register window offsets inside APPLE_ANE_BANK_ENGINE (`0x026A000000` on T8112).
 * Follows the open-source H13/H14 TM/TQ/BAR1 model (`eiln/ane`, `libane`, `anxd`).
 * Gate N0 (Wave 32 live probe) will verify exact H14 silicon offsets before
 * live submission is enabled on bare metal.
 */

/* Task Manager (TM) global control & status block (+0x20000) */
#define ANE_TM_BASE                    0x00020000u
#define ANE_REG_TM_INFO                (ANE_TM_BASE + 0x0000u)
#define ANE_REG_TM_CTRL                (ANE_TM_BASE + 0x0004u)
#define ANE_REG_TM_STATUS              (ANE_TM_BASE + 0x0008u)
#define ANE_REG_TM_IRQ_STATUS          (ANE_TM_BASE + 0x0010u)
#define ANE_REG_TM_IRQ_MASK            (ANE_TM_BASE + 0x0014u)
#define ANE_REG_TM_IRQ_CLEAR           (ANE_TM_BASE + 0x0018u)
#define ANE_REG_TM_COMPLETED_TAG       (ANE_TM_BASE + 0x0020u)
#define ANE_REG_TM_ERROR_CODE          (ANE_TM_BASE + 0x0024u)

#define ANE_TM_CTRL_ENABLE             (1u << 0)
#define ANE_TM_CTRL_RESET              (1u << 1)
#define ANE_TM_CTRL_TQ_ENABLE          (1u << 2)

#define ANE_TM_STATUS_IDLE             (1u << 0)
#define ANE_TM_STATUS_BUSY             (1u << 1)
#define ANE_TM_STATUS_FAULT            (1u << 2)
#define ANE_TM_STATUS_FW_READY         (1u << 3)

#define ANE_TM_IRQ_TASK_DONE           (1u << 0)
#define ANE_TM_IRQ_TASK_ERR            (1u << 1)
#define ANE_TM_IRQ_DART_FAULT          (1u << 2)
#define ANE_TM_IRQ_WATCHDOG            (1u << 3)
#define ANE_TM_IRQ_ALL                 0x0000000Fu

/* Per-Queue Task Queue (TQ0..TQ7) register blocks (+0x21000, stride 0x100) */
#define ANE_TQ_BASE                    0x00021000u
#define ANE_TQ_STRIDE                  0x00000100u
#define ANE_TQ_REG(qid, off)           (ANE_TQ_BASE + ((qid) * ANE_TQ_STRIDE) + (off))

#define ANE_TQ_OFF_CTRL                0x0000u /* Queue enable / reset / QoS priority */
#define ANE_TQ_OFF_STATUS              0x0004u /* Queue depth / empty / full / fault */
#define ANE_TQ_OFF_TD_ADDR_LO          0x0008u /* Program / TD IOVA low 32 bits */
#define ANE_TQ_OFF_TD_ADDR_HI          0x000Cu /* Program / TD IOVA high 32 bits */
#define ANE_TQ_OFF_TD_SIZE             0x0010u /* Program size + td_count packed */
#define ANE_TQ_OFF_WEIGHTS_LO          0x0014u /* Weights buffer IOVA low 32 bits */
#define ANE_TQ_OFF_WEIGHTS_HI          0x0018u /* Weights buffer IOVA high 32 bits */
#define ANE_TQ_OFF_TASK_TAG            0x001Cu /* Monotonic task tag / flags */
#define ANE_TQ_OFF_ENQUEUE             0x0020u /* Write 1 to ring TQ doorbell */
/* TQ_BAR1(qid, bdx): 8 surface binding slots (64-bit IOVA each, +0x40..+0x7F) */
#define ANE_TQ_OFF_BAR1_LO(bdx)        (0x0040u + ((bdx) * 8u))
#define ANE_TQ_OFF_BAR1_HI(bdx)        (0x0044u + ((bdx) * 8u))

#define ANE_TQ_CTRL_ENABLE             (1u << 0)
#define ANE_TQ_CTRL_RESET              (1u << 1)
#define ANE_TQ_STATUS_FULL             (1u << 1)

/* Watchdog & Idle D3 power-gating defaults */
#define APPLE_ANE_WATCHDOG_TIMEOUT_MS  2000u
#define APPLE_ANE_IDLE_D3_TIMEOUT_MS   2000u
#define APPLE_ANE_MAX_CONSEC_RESETS    5u
#define APPLE_ANE_TD_MAGIC             0xA4u

/* ==========================================================================
 * 3. 256-Bit Hardware Task Descriptor (TD) & Submission Engine State
 * ========================================================================== */

typedef struct apple_ane_td {
    uint64_t prog_iova;         /* Compiled HWX / TD program IOVA (64B aligned) */
    uint64_t weights_iova;      /* Optional model weights IOVA (0 if none) */
    uint32_t prog_size;         /* Program byte size */
    uint32_t td_count;          /* Number of chained TDs (1..256) */
    uint32_t queue_and_flags;   /* [2:0]=qid, [15:8]=bindings, [23:16]=flags, [31:24]=0xA4 */
    uint32_t task_tag;          /* Hardware task correlation tag */
} apple_ane_td_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_td_t) == 32u, ane_td_256bit_32b);

typedef struct apple_ane_ring_slot {
    bool           in_use;
    uint32_t       queue_id;
    uint32_t       task_tag;
    uint32_t       binding_count;
    uint64_t       fence_value;
    uint64_t       submit_time_ms;
    apple_ane_td_t td;
    uint64_t       binding_iovas[APPLE_ANE_MAX_BIND_SURFACES];
} apple_ane_ring_slot_t;

typedef struct apple_ane_task_params {
    uint32_t queue_id;
    uint32_t task_flags;
    uint64_t program_iova;
    uint32_t program_size;
    uint64_t weights_iova;      /* 0 if unused */
    uint32_t td_count;          /* 1..256 */
    uint32_t binding_count;     /* 1..APPLE_ANE_MAX_BIND_SURFACES */
    uint64_t binding_iovas[APPLE_ANE_MAX_BIND_SURFACES];
} apple_ane_task_params_t;

typedef struct apple_ane_hw_config {
    uint32_t bars_mapped_mask;  /* Bitmask of APPLE_ANE_BANK_BIT(...) mapped by OS */
    bool     el2_ane_enabled;   /* True ONLY when Wave 32 EL2 HV_WIN_FLAG_ANE is verified active */
    bool     allow_pmgr_power;  /* True when driver is allowed to sequence PMGR domains */
    uint32_t watchdog_ms;       /* 0 => default APPLE_ANE_WATCHDOG_TIMEOUT_MS */
    uint32_t idle_d3_ms;        /* 0 => default APPLE_ANE_IDLE_D3_TIMEOUT_MS */
} apple_ane_hw_config_t;

typedef struct apple_ane_hw {
    const apple_ane_soc_profile_t *soc;
    apple_ane_mmio_ops_t           mmio;
    apple_ane_hw_state_t           state;
    uint32_t                       bars_mapped_mask;
    bool                           el2_ane_enabled;
    bool                           allow_pmgr_power;
    uint32_t                       watchdog_ms;
    uint32_t                       idle_d3_ms;

    /* Embedded 2-level 16 KiB DART-ANE engine */
    apple_ane_dart_t               dart;

    /* TQ submission ring & monotonic 64-bit fence tracking */
    apple_ane_ring_slot_t          ring[APPLE_ANE_RING_DEPTH];
    uint32_t                       ring_head;
    uint32_t                       ring_tail;
    uint32_t                       in_flight;
    uint32_t                       next_task_tag;
    uint64_t                       next_fence;
    uint64_t                       completed_fence;
    uint64_t                       last_activity_ms;
    uint32_t                       consecutive_resets;
    uint32_t                       hw_tm_info;

    /* Telemetry counters */
    uint64_t                       tasks_submitted;
    uint64_t                       tasks_completed;
    uint64_t                       tasks_failed;
    uint64_t                       watchdog_resets;
    uint64_t                       irqs_serviced;
    uint64_t                       d3_idle_entries;
} apple_ane_hw_t;

/* Safe staged bring-up & lifecycle API */
apple_ane_status_t apple_ane_hw_init(apple_ane_hw_t *hw,
                                     const apple_ane_soc_profile_t *soc,
                                     const apple_ane_mmio_ops_t *mmio,
                                     const apple_ane_hw_config_t *cfg);
apple_ane_status_t apple_ane_hw_bringup(apple_ane_hw_t *hw,
                                        const apple_ane_dart_pt_pool_t *pt_pool,
                                        uint64_t now_ms);
apple_ane_status_t apple_ane_hw_enter_idle_d3(apple_ane_hw_t *hw);
apple_ane_status_t apple_ane_hw_exit_idle_d0(apple_ane_hw_t *hw, uint64_t now_ms);
apple_ane_status_t apple_ane_hw_maybe_idle_d3(apple_ane_hw_t *hw, uint64_t now_ms);
apple_ane_status_t apple_ane_hw_shutdown(apple_ane_hw_t *hw);

/* 256-bit TD construction, TQ submission, IRQ completion, fence & watchdog */
apple_ane_status_t apple_ane_td_build(apple_ane_td_t *td_out,
                                      const apple_ane_task_params_t *params,
                                      uint32_t task_tag);
apple_ane_status_t apple_ane_hw_submit_task(apple_ane_hw_t *hw,
                                            const apple_ane_task_params_t *params,
                                            uint64_t now_ms,
                                            uint64_t *fence_out);
apple_ane_status_t apple_ane_hw_handle_irq(apple_ane_hw_t *hw,
                                           uint64_t now_ms,
                                           uint32_t *completed_count_out);
apple_ane_status_t apple_ane_hw_check_watchdog(apple_ane_hw_t *hw,
                                               uint64_t now_ms,
                                               bool *reset_performed_out);
bool               apple_ane_hw_is_fence_signaled(const apple_ane_hw_t *hw, uint64_t fence);

/* Shared IOCTL header validator & capability / stats snapshot helpers */
apple_ane_status_t apple_ane_validate_ioctl_hdr(const apple_ane_ioctl_hdr_t *hdr,
                                                size_t actual_size,
                                                size_t expected_size);
void               apple_ane_hw_fill_caps(const apple_ane_hw_t *hw,
                                          apple_ane_get_caps_t *caps);
void               apple_ane_hw_fill_stats(const apple_ane_hw_t *hw,
                                           uint32_t active_surfaces,
                                           apple_ane_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANE_HW_H_ */
