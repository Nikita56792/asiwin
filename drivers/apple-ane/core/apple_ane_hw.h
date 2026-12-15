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
#define AANE_DART_L0_SHIFT             36u   /* IOVA bits [46:36] -> 11-bit L0 index (41-bit M4) */
#define AANE_DART_L1_SHIFT             25u   /* IOVA bits [35:25] -> 11-bit L1 index */
#define AANE_DART_INDEX_MASK           0x7FFu
#define AANE_DART_L1_SPAN_BYTES        (1ULL << AANE_DART_L0_SHIFT) /* 64 GiB per L0 entry */
#define AANE_DART_VM_BASE_MASK         (~(AANE_DART_L1_SPAN_BYTES - 1ULL))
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
#define AANE_DART_PARAMS1_16K_PS       14u   /* LOG2_PGSZ: (1u << 14) == 16384 (verified vs dart8110.py & apple-dart.c) */
/* T8110 PARAMS3 (0x08): PA_WIDTH=[29:24], VA_WIDTH=[21:16], VER_MAJ=[15:8], VER_MIN=[7:0] */
#define AANE_DART_T8110_P3_PA_SHIFT    24u
#define AANE_DART_T8110_P3_PA_MASK     0x3Fu
#define AANE_DART_T8110_P3_VA_SHIFT    16u
#define AANE_DART_T8110_P3_VA_MASK     0x3Fu
#define AANE_DART_T8110_P3_MAJ_SHIFT   8u
#define AANE_DART_T8110_P3_MAJ_MASK    0xFFu
#define AANE_DART_T8110_P3_MIN_SHIFT   0u
#define AANE_DART_T8110_P3_MIN_MASK    0xFFu
#define AANE_DART_T8110_P4_SIDS_MASK   0x000001FFu
#define AANE_DART_T8110_TTBR_MAX_PA_BITS 42u /* TTBR bits [29:2] hold 28-bit PFN << 14 = 42-bit PA */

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
#define AANE_DART_T8110_TCR_FOUR_LEVEL (1u << 3) /* 3-table (L0->L1->L2) walk for >=64 GiB IOVA */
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

/* Pre-allocated 16 KiB-aligned 2/3-level page table backing pool (zero kernel heap) */
typedef struct apple_ane_dart_pt_pool {
    uint64_t *l0_va; /* Optional 16 KiB L0 table for >=64 GiB (41-bit M4) DART-T8110 */
    uint64_t  l0_pa;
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
    bool                     has_bypass;
    uint32_t                 bypass_sid;
    uint32_t                 pa_bits;
    uint32_t                 va_bits;
    bool                     locked;
    bool                     initialized;

    /* Dynamic IOVA window (leaves first 16 MiB of vm_base for __TEXT;__DATA) */
    uint64_t                 vm_base;     /* 64 GiB-aligned L1 base (0 on M1/M2, 0x10000000000 on M4) */
    uint64_t                 iova_base;
    uint64_t                 iova_limit;
    uint64_t                 next_iova_cursor;

    /* 2-level (L1->L2) or 3-level (L0->L1->L2 for >=64 GiB M4) 16 KiB page tables */
    bool                     four_level;
    uint32_t                 l0_index;
    uint64_t                *l0_va;
    uint64_t                 l0_pa;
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
 * 2. H13 / H14 / H16 ANE RTKit Mailbox, Task Manager (TM) & Task Queue (TQ)
 * ==========================================================================
 *
 * Register window offsets inside APPLE_ANE_BANK_ENGINE (`0x026A000000` on T8112,
 * `0x0484000000` on T6041).
 *
 * Silicon Verification & Hardware-Pending Classification:
 *   - 100% Live-ADT/IODT Verified:
 *       * M2 H14 (T8112): engine_base=0x26A000000, ane_type=0x80, preloaded_fw=1,
 *         dart-id=23, active SID={0}, 32 MiB SRAM, 15.8 TOPS.
 *       * M4 H16 (T8132): engine_base=0x500000000, ane_type=0x100, preloaded_fw=1,
 *         dart-id=25, active SID={0, 11(MPM)}, bypass-10, aux_regs[0], 64 MiB SRAM, 38.0 TOPS.
 *       * M4 H16 (T6041): engine_base=0x484000000, ane_type=0x110, preloaded_fw=1,
 *         dart-id=35, active SID={0, 11(MPM)}, bypass-15, aux_regs[0..3], 64 MiB SRAM, 38.0 TOPS.
 *   - Clean-Room Modelled / Hardware-Pending Silicon Validation (Gate N0):
 *       * ASC RTKit mailbox register offsets (+0x001000) and TM/TQ offsets
 *         (+0x20000 / +0x21000) follow the H13/H14 programming model (`eiln/ane`).
 *       * On M4 H16 (`ane_type == 0x100` / `0x110`), extended TD fields (`mpm_sid_mask`,
 *         `sram_tile_mask`, `bf16_tile_cfg`, `aux_channel_mask`) are marked
 *         HARDWARE-PENDING until captured by live M4 Gate N0 trace.
 */

/* Clean-room ASC / RTKit Firmware Mailbox block (+0x1000 inside ANE engine BAR) */
#define ANE_RTKIT_MBOX_BASE            0x00001000u
#define ANE_REG_RTKIT_CTRL             (ANE_RTKIT_MBOX_BASE + 0x0000u)
#define ANE_REG_RTKIT_TX_MSG0          (ANE_RTKIT_MBOX_BASE + 0x0008u)
#define ANE_REG_RTKIT_TX_MSG1          (ANE_RTKIT_MBOX_BASE + 0x000Cu)
#define ANE_REG_RTKIT_RX_MSG0          (ANE_RTKIT_MBOX_BASE + 0x0010u)
#define ANE_REG_RTKIT_RX_MSG1          (ANE_RTKIT_MBOX_BASE + 0x0014u)
#define ANE_REG_RTKIT_STATUS           (ANE_RTKIT_MBOX_BASE + 0x0018u)

#define ANE_RTKIT_CTRL_ENABLE          (1u << 0)
#define ANE_RTKIT_CTRL_RESET           (1u << 1)
#define ANE_RTKIT_STAT_MAILBOX_PRESENT (1u << 0)
#define ANE_RTKIT_STAT_TX_EMPTY        (1u << 1)
#define ANE_RTKIT_STAT_RX_READY        (1u << 2)
#define ANE_RTKIT_STAT_BOOTED          (1u << 3)
#define ANE_RTKIT_TX_SEND_BIT          (1u << 31)

#define ANE_RTKIT_EP_MGMT              0x00u
#define ANE_RTKIT_EP_CRASHLOG          0x01u
#define ANE_RTKIT_EP_SYSLOG            0x02u
#define ANE_RTKIT_EP_ANE_APP           0x20u

#define ANE_RTKIT_MSG_HELLO            0x01u
#define ANE_RTKIT_MSG_HELLO_ACK        0x02u
#define ANE_RTKIT_MSG_EP_START         0x05u
#define ANE_RTKIT_MSG_EP_ACK           0x06u
#define ANE_RTKIT_MSG_PWR_STATE        0x07u
#define ANE_RTKIT_MSG_PWR_ACK          0x08u
#define ANE_RTKIT_MSG_CRASH            0x0Fu
#define ANE_RTKIT_PROTO_VER            0x000Cu
#define ANE_RTKIT_POLL_MAX             10000u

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
#define APPLE_ANE_H16_TD_EXT_MAGIC     0xA6u

/* ==========================================================================
 * 3. RTKit Handshake, 256-Bit H14 TD & 512-Bit H16 Extended TD Layout
 * ========================================================================== */

typedef enum apple_ane_rtkit_mode {
    APPLE_ANE_RTKIT_UNINIT          = 0u,
    APPLE_ANE_RTKIT_MAILBOX_ACTIVE  = 1u, /* Full ASC RTKit HELLO/EP_START/PWR_D0 handshake */
    APPLE_ANE_RTKIT_PRELOADED_READY = 2u, /* iBoot/EL2 __TEXT;__DATA + TM_STATUS_FW_READY */
    APPLE_ANE_RTKIT_DIRECT_TM       = 3u, /* H13 direct host TQ mode (preloaded_fw == false) */
    APPLE_ANE_RTKIT_FAULT           = 4u
} apple_ane_rtkit_mode_t;

typedef struct apple_ane_rtkit_state {
    apple_ane_rtkit_mode_t mode;
    bool                   booted;
    uint16_t               protocol_ver;
    uint64_t               ep_mask;
    uint32_t               fw_status;
    uint32_t               handshake_steps;
    uint64_t               last_boot_ms;
} apple_ane_rtkit_state_t;

/*
 * Base 256-bit (32-byte) Hardware Task Descriptor (H13 / H14 / H16 common head):
 *   - queue_and_flags:
 *       [2:0]   = queue_id (TQ0..TQ7)
 *       [7:3]   = generation / ext hint (0 for H13/H14 base, 1 when H16 ext paired)
 *       [15:8]  = binding_count (1..APPLE_ANE_MAX_BIND_SURFACES)
 *       [23:16] = task_flags (APPLE_ANE_TASK_FLAG_*)
 *       [31:24] = APPLE_ANE_TD_MAGIC (0xA4)
 */
typedef struct apple_ane_td {
    uint64_t prog_iova;         /* Compiled HWX / TD program IOVA (64B aligned) */
    uint64_t weights_iova;      /* Optional model weights IOVA (0 if none) */
    uint32_t prog_size;         /* Program byte size */
    uint32_t td_count;          /* Number of chained TDs (1..256) */
    uint32_t queue_and_flags;   /* [2:0]=qid, [7:3]=gen_hint, [15:8]=bindings, [23:16]=flags, [31:24]=0xA4 */
    uint32_t task_tag;          /* Hardware task correlation tag */
} apple_ane_td_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_td_t) == 32u, ane_td_256bit_32b);

/*
 * M4 H16 (ane_type == 0x100 on T8132, 0x110 on T6040/T6041) 512-bit Extended Task Descriptor Layout:
 *   - `base`: shared 256-bit H13/H14/H16 base TD header.
 *   - `mpm_sid_mask` [LIVE-IODT VERIFIED SID 0 & SID 11]:
 *       Bitmask of DART SIDs active for H16 task (`1u << 0` = mapper-ane0,
 *       `1u << 11` = mapper-ane0-mpm).
 *   - `bf16_tile_cfg`, `sram_tile_mask`, `aux_channel_mask`, `hw_pending_rsvd`:
 *       [HARDWARE-PENDING M4 SILICON VALIDATION — Gate N0]
 *       Extrapolated from M4 IODT (`sram=64MiB`, `BF16`, `aux_regs[0..3]`).
 *       Must be validated via live M4 Mac16,x trace before bare-metal H16 run.
 */
typedef struct apple_ane_h16_td_ext {
    apple_ane_td_t base;             /* 32 bytes: H14-compatible common TD */
    uint32_t       ext_magic_gen;    /* [7:0]=0xA6, [15:8]=ane_gen (16), [31:16]=dtype */
    uint32_t       mpm_sid_mask;     /* Bit 0 (ane0) | Bit 11 (ane0-mpm) [IODT-verified SIDs] */
    uint32_t       sram_tile_mask;   /* [HARDWARE-PENDING M4] 64 MiB SRAM tile allocation mask */
    uint32_t       bf16_tile_cfg;    /* [HARDWARE-PENDING M4] BF16/FP16 tile precision mode */
    uint32_t       aux_channel_mask; /* [HARDWARE-PENDING M4] aux_regs[0..3] channel mask */
    uint32_t       hw_pending_rsvd[3]; /* Reserved / zeroed until M4 Gate N0 trace */
} apple_ane_h16_td_ext_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_h16_td_ext_t) == 64u, ane_h16_td_512bit_64b);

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
    bool     el2_hw_ready;      /* True when EL2 HV_WIN_FLAG_ANE pre-powered PMGR & omitted PMGR1 BAR */
} apple_ane_hw_config_t;

typedef struct apple_ane_hw {
    const apple_ane_soc_profile_t *soc;
    apple_ane_mmio_ops_t           mmio;
    apple_ane_hw_state_t           state;
    uint32_t                       bars_mapped_mask;
    bool                           el2_ane_enabled;
    bool                           allow_pmgr_power;
    bool                           el2_hw_ready;
    uint32_t                       watchdog_ms;
    uint32_t                       idle_d3_ms;

    /* Embedded 2-level 16 KiB DART-ANE engine & RTKit handshake state */
    apple_ane_dart_t               dart;
    apple_ane_rtkit_state_t        rtkit;

    /* TQ submission ring & monotonic 64-bit fence tracking */
    apple_ane_ring_slot_t          ring[APPLE_ANE_RING_DEPTH];
    uint32_t                       ring_head;
    uint32_t                       ring_tail;
    uint32_t                       in_flight;
    uint32_t                       next_task_tag;
    uint64_t                       next_fence;
    uint64_t                       completed_fence;
    uint64_t                       last_failed_fence;
    uint64_t                       last_activity_ms;
    uint32_t                       consecutive_resets;
    uint32_t                       hw_tm_info;
    uint32_t                       pending_irq_stat;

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

/* Clean-room RTKit / preloaded firmware boot & TQ handshake */
apple_ane_status_t apple_ane_rtkit_boot(apple_ane_hw_t *hw, uint64_t now_ms);
apple_ane_status_t apple_ane_tq_handshake(const apple_ane_hw_t *hw, uint32_t queue_id);

/* 256-bit H14 TD & 512-bit H16 Extended TD construction, submission, IRQ & watchdog */
apple_ane_status_t apple_ane_td_build(apple_ane_td_t *td_out,
                                      const apple_ane_task_params_t *params,
                                      uint32_t task_tag);
apple_ane_status_t apple_ane_td_validate_for_soc(const apple_ane_soc_profile_t *soc,
                                                 const apple_ane_task_params_t *params,
                                                 apple_ane_dtype_t dtype);
apple_ane_status_t apple_ane_td_build_for_soc(apple_ane_td_t *td_out,
                                              const apple_ane_soc_profile_t *soc,
                                              const apple_ane_task_params_t *params,
                                              apple_ane_dtype_t dtype,
                                              uint32_t task_tag);
apple_ane_status_t apple_ane_h16_td_ext_init(apple_ane_h16_td_ext_t *ext_out,
                                             const apple_ane_soc_profile_t *soc,
                                             const apple_ane_task_params_t *params,
                                             apple_ane_dtype_t dtype,
                                             uint32_t task_tag);
apple_ane_status_t apple_ane_hw_submit_task(apple_ane_hw_t *hw,
                                            const apple_ane_task_params_t *params,
                                            uint64_t now_ms,
                                            uint64_t *fence_out);
bool               apple_ane_hw_ack_and_mask_irq(apple_ane_hw_t *hw);
apple_ane_status_t apple_ane_hw_handle_irq(apple_ane_hw_t *hw,
                                           uint64_t now_ms,
                                           uint32_t *completed_count_out);
apple_ane_status_t apple_ane_hw_check_watchdog(apple_ane_hw_t *hw,
                                               uint64_t now_ms,
                                               bool *reset_performed_out);
bool               apple_ane_hw_is_fence_signaled(const apple_ane_hw_t *hw, uint64_t fence);

/* Shared IOCTL header validator, surface transfer bounds check & telemetry snapshots */
apple_ane_status_t apple_ane_validate_ioctl_hdr(const apple_ane_ioctl_hdr_t *hdr,
                                                size_t actual_size,
                                                size_t expected_size);
apple_ane_status_t apple_ane_validate_surface_xfer(const apple_ane_surface_xfer_t *xfer,
                                                   uint64_t surface_bytes,
                                                   size_t input_bytes,
                                                   size_t output_bytes,
                                                   bool is_write);
void               apple_ane_hw_fill_caps(const apple_ane_hw_t *hw,
                                          apple_ane_get_caps_t *caps);
void               apple_ane_hw_fill_stats(const apple_ane_hw_t *hw,
                                           uint32_t active_surfaces,
                                           apple_ane_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANE_HW_H_ */
