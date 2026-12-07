/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX UAT Shadow Page-Table Packer (4 KiB WDDM -> 16 KiB UAT)
 * & VMID 1 Cross-Domain TLB Isolation Policy
 *
 * Freestanding C11 (no libc/malloc dependencies).
 */

#ifndef APPLE_AGX_UAT_PACKER_H_
#define APPLE_AGX_UAT_PACKER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Page & table geometry */
#define AGX_WDDM_PAGE_SHIFT           12u
#define AGX_WDDM_PAGE_SIZE            0x1000ULL
#define AGX_UAT_PAGE_SHIFT            14u
#define AGX_UAT_PAGE_SIZE             0x4000ULL
#define AGX_WDDM_64KB_SHIFT           16u
#define AGX_WDDM_64KB_SIZE            0x10000ULL
#define AGX_UAT_CONTIG_2MB_SHIFT      21u
#define AGX_UAT_CONTIG_2MB_SIZE       0x200000ULL   /* 128 x 16 KiB = 2 MiB */
#define AGX_UAT_BLOCK_32MB_SHIFT      25u
#define AGX_UAT_BLOCK_32MB_SIZE       0x2000000ULL  /* 2048 x 16 KiB = 32 MiB L2 block */

#define AGX_SUBPAGES_PER_UAT_PAGE     4u     /* 4 x 4 KiB = 16 KiB */
#define AGX_UAT_PAGES_PER_64KB        4u     /* 4 x 16 KiB = 64 KiB */
#define AGX_SUBPAGES_PER_64KB         16u    /* 16 x 4 KiB = 64 KiB */
#define AGX_UAT_PAGES_PER_2MB         128u   /* 128 x 16 KiB = 2 MiB contiguous block */
#define AGX_SUBPAGES_PER_2MB          512u   /* 512 x 4 KiB = 2 MiB */
#define AGX_UAT_2MB_BLOCKS_PER_LEAF   16u    /* 16 x 2 MiB = 32 MiB */

#define AGX_UAT_LEAF_ENTRIES          2048u  /* 2048 x 16 KiB = 32 MiB */
#define AGX_WDDM_LOGICAL_LEAF_ENTRIES 8192u  /* 8192 x 4 KiB  = 32 MiB */
#define AGX_WDDM_64KB_LEAF_ENTRIES    512u   /* 512 x 64 KiB  = 32 MiB */
#define AGX_UAT_LEAF_SPAN_BYTES       (AGX_UAT_LEAF_ENTRIES * AGX_UAT_PAGE_SIZE)
#define AGX_UAT_DIRTY_WORDS           (AGX_UAT_LEAF_ENTRIES / 64u)

#define AGX_UAT_MAX_CONTEXTS          64u
#define AGX_UAT_FIRMWARE_CONTEXT      0u
#define AGX_UAT_USER_CONTEXT_MIN      1u
#define AGX_UAT_USER_CONTEXT_MAX      62u
#define AGX_UAT_QUAL_CONTEXT          63u

/* ARM64 16 KiB Apple AGX UAT PTE descriptor bitfields */
#define AGX_UAT_PTE_VALID             (1ULL << 0)
#define AGX_UAT_PTE_BLOCK             (1ULL << 0) /* L2 32 MiB block (bit[1]=0) */
#define AGX_UAT_PTE_LEAF              (3ULL << 0) /* L3 16 KiB page (bits[1:0]=11) */
#define AGX_UAT_PTE_ATTR(v)           (((uint64_t)(v) & 0x7ULL) << 2)
#define AGX_UAT_PTE_AP(v)             (((uint64_t)(v) & 0x3ULL) << 6)
#define AGX_UAT_PTE_SH(v)             (((uint64_t)(v) & 0x3ULL) << 8)
#define AGX_UAT_PTE_AF                (1ULL << 10)
#define AGX_UAT_PTE_NG                (1ULL << 11)
#define AGX_UAT_PTE_CONTIGUOUS        (1ULL << 52) /* 128 x 16 KiB = 2 MiB TLB entry */
#define AGX_UAT_PTE_PXN               (1ULL << 53)
#define AGX_UAT_PTE_UXN               (1ULL << 54)
#define AGX_UAT_PTE_OWNER             (1ULL << 55)

#define AGX_UAT_ATTR_CACHED_PRIVATE   0u /* GPU-only cached (non-coherent) */
#define AGX_UAT_ATTR_DEVICE           1u
#define AGX_UAT_ATTR_SHARED_COHERENT  2u /* CPU+GPU coherent (Asahi default) */

#define AGX_UAT_AP_FW_GPU             0u
#define AGX_UAT_AP_FW_ONLY            1u
#define AGX_UAT_AP_GPU_ONLY           2u

#define AGX_UAT_SH_OUTER              2u
#define AGX_UAT_SH_INNER              3u

#define AGX_UAT_TTBR_VALID            1ULL
#define AGX_UAT_TTBR_ASID_SHIFT       48u

/* Logical WDDM VidMm PTE flags */
#define AGX_WDDM_PTE_VALID            (1u << 0)
#define AGX_WDDM_PTE_WRITE            (1u << 1)
#define AGX_WDDM_PTE_GPU_PRIVATE      (1u << 2)
#define AGX_WDDM_PTE_64KB             (1u << 3)

/* VMID isolation constants (EXP2229/2230/2232 root-cause fix) */
#define AGX_VMID_GPU_UAT              0u
#define AGX_VMID_GUEST_ISOLATED       1u
#define AGX_VTTBR_VMID_SHIFT          48u
#define AGX_VTTBR_VMID_MASK           0xFFFFULL

typedef enum agx_uat_status {
    AGX_UAT_OK = 0,
    AGX_UAT_ERR_INVALID_ARG,
    AGX_UAT_ERR_MISALIGNED,
    AGX_UAT_ERR_OUT_OF_RANGE,
    AGX_UAT_ERR_NON_CONTIGUOUS_4K,
    AGX_UAT_ERR_MIXED_FLAGS_IN_16K,
    AGX_UAT_ERR_MIXED_SEGMENT_IN_16K,
    AGX_UAT_ERR_INCOMPLETE_16K_GROUP,
    AGX_UAT_ERR_CONTEXT_INVALID,
    AGX_UAT_ERR_CONTEXT_IN_USE,
    AGX_UAT_ERR_CONTEXT_EXHAUSTED,
    AGX_UAT_ERR_VMID_POLICY_VIOLATION
} agx_uat_status_t;

typedef enum agx_vmid_violation {
    AGX_VMID_OK = 0,
    AGX_VMID_ERR_GPU_NOT_ZERO,
    AGX_VMID_ERR_GUEST_COLLIDES_WITH_GPU,
    AGX_VMID_ERR_VTTBR_VMID_MISMATCH,
    AGX_VMID_ERR_TGE_ENABLED_FOR_GPU_TLBI
} agx_vmid_violation_t;

/*
 * VMID 1 isolation policy:
 *  - Apple AGX UAT hardware snoops EL1&0 broadcast TLBI ASIDE1OS on VMID 0.
 *  - Windows guest EL1 MUST run on VMID 1 (encoded in VTTBR_EL2[63:48]) so
 *    Windows CPU TLBIs never evict GPU ASIDs 1..63.
 *  - EL2 hypervisor GPU broker issues TLBI ASIDE1OS with HCR_EL2.TGE=0 on VMID 0.
 */
typedef struct agx_vmid_policy {
    uint16_t guest_vmid;
    uint16_t gpu_tlbi_vmid;
    uint64_t guest_vttbr_el2;
    bool     el2_tge_during_gpu_tlbi;
} agx_vmid_policy_t;

typedef struct agx_vmid_diag {
    agx_vmid_violation_t violation;
    uint16_t             vttbr_encoded_vmid;
    bool                 asid_overlap_safe;
} agx_vmid_diag_t;

typedef struct agx_wddm_pte {
    uint64_t phys_addr;  /* 4 KiB aligned Guest PA / IPA */
    uint32_t segment_id; /* 0=sys, 1=aperture, 2=local, 3=pool */
    uint32_t flags;      /* AGX_WDDM_PTE_* */
} agx_wddm_pte_t;

typedef struct agx_uat_packer_diag {
    agx_uat_status_t status;
    uint32_t         offending_logical_index;
    uint32_t         offending_uat_group;
    uint64_t         expected_phys_addr;
    uint64_t         actual_phys_addr;
    uint32_t         expected_flags;
    uint32_t         actual_flags;
    uint32_t         uat_entries_written;
    uint32_t         uat_entries_invalidated;
    uint32_t         fastpath_64k_batches;
    uint32_t         contiguous_2mb_blocks;
    bool             l2_block_32mb_used;
    bool             needs_tlbi;
    uint32_t         tlbi_first_group;
    uint32_t         tlbi_group_count;
} agx_uat_packer_diag_t;

typedef struct agx_uat_leaf_table {
    const agx_hw_profile_t *profile;
    uint32_t                context_id;
    uint64_t                base_gpu_va;
    uint64_t                native_table_pa;
    bool                    l2_block_active;
    uint64_t                l2_block_pte;
    agx_wddm_pte_t          logical[AGX_WDDM_LOGICAL_LEAF_ENTRIES];
    uint64_t                native_ptes[AGX_UAT_LEAF_ENTRIES];
    uint64_t                dirty_bitmap[AGX_UAT_DIRTY_WORDS];
    uint32_t                mapped_uat_count;
    uint32_t                contiguous_2mb_count;
    uint64_t                generation;
} agx_uat_leaf_table_t;

/* Batched TLBI invalidation coalescer (1 TLBI ASIDE1OS per dirty ASID per batch) */
typedef struct agx_uat_tlbi_batch {
    uint64_t dirty_asid_mask;       /* Bit N => ASID N needs TLBI */
    uint32_t mark_calls;            /* Total individual invalidations recorded */
    uint32_t unique_asids_flushed;  /* Actual hardware TLBIs issued on commit */
    uint32_t flushes_coalesced;     /* mark_calls - unique_asids_flushed */
} agx_uat_tlbi_batch_t;

typedef struct agx_uat_context_slot {
    bool     active;
    uint32_t context_id;
    uint64_t owner_pid;
    uint64_t ttbr0_pa;
    uint64_t ttbr1_pa;
    uint64_t ttbr0_encoded;
    uint64_t ttbr1_encoded;
    uint64_t tlbi_epoch;
    uint64_t last_tlbi_operand;
    bool     pending_tlbi;
} agx_uat_context_slot_t;

typedef struct agx_uat_context_mgr {
    const agx_hw_profile_t *profile;
    agx_vmid_policy_t       vmid_policy;
    bool                    vmid_policy_valid;
    agx_uat_context_slot_t  slots[AGX_UAT_MAX_CONTEXTS];
    uint32_t                active_user_contexts;
    uint64_t                total_tlbi_flushes;
} agx_uat_context_mgr_t;

/* VMID 1 isolation helpers */
uint64_t agx_vmid_encode_vttbr(uint64_t stage2_root_pa, uint16_t vmid);
uint16_t agx_vmid_extract_from_vttbr(uint64_t vttbr_el2);
uint64_t agx_vmid_encode_tlbi_aside1os(uint16_t asid);
agx_vmid_policy_t agx_vmid_policy_default(uint64_t stage2_root_pa);
bool agx_vmid_policy_validate(const agx_vmid_policy_t *policy,
                              agx_vmid_diag_t *diag);

/* Native UAT PTE, 32 MiB L2 Block & TTBR encoding */
agx_uat_status_t agx_uat_encode_leaf_pte(const agx_hw_profile_t *profile,
                                         uint32_t context_id,
                                         uint64_t phys_addr_16k,
                                         bool writable,
                                         bool gpu_private,
                                         uint64_t *out_pte);
agx_uat_status_t agx_uat_encode_l2_block_32mb(const agx_hw_profile_t *profile,
                                              uint32_t context_id,
                                              uint64_t phys_addr_32mb,
                                              bool writable,
                                              bool gpu_private,
                                              uint64_t *out_l2_pte);
agx_uat_status_t agx_uat_encode_ttbr(const agx_hw_profile_t *profile,
                                     uint32_t context_id,
                                     uint64_t root_table_pa,
                                     uint64_t *out_ttbr);

/* Shadow 4 KiB -> 16 KiB leaf table manager */
agx_uat_status_t agx_uat_leaf_init(agx_uat_leaf_table_t *leaf,
                                   const agx_hw_profile_t *profile,
                                   uint32_t context_id,
                                   uint64_t base_gpu_va,
                                   uint64_t native_table_pa);

/*
 * Supports64KBPages=1 fast-path:
 * Maps `count_64k` aligned 64 KiB pages starting at `start_64k_index` (0..511).
 * Each 64 KiB page populates 16 contiguous logical 4 KiB PTEs and emits
 * 4 native 16 KiB UAT PTEs in one batch.
 */
agx_uat_status_t agx_uat_pack_64k_fastpath(agx_uat_leaf_table_t *leaf,
                                           uint32_t start_64k_index,
                                           uint32_t count_64k,
                                           const uint64_t *phys_addrs_64k,
                                           uint32_t segment_id,
                                           uint32_t wddm_flags,
                                           agx_uat_packer_diag_t *diag);

/*
 * Large-page 2 MiB ARM64 Contiguous Block fast-path:
 * Maps `count_2mb` aligned 2 MiB blocks starting at `start_2mb_index` (0..15).
 * Emits 128 native 16 KiB UAT PTEs per block with AGX_UAT_PTE_CONTIGUOUS set
 * so the Apple AGX TLB caches each 2 MiB range as a single TLB entry (128x).
 */
agx_uat_status_t agx_uat_pack_2mb_contiguous(agx_uat_leaf_table_t *leaf,
                                             uint32_t start_2mb_index,
                                             uint32_t count_2mb,
                                             const uint64_t *phys_addrs_2mb,
                                             uint32_t segment_id,
                                             uint32_t wddm_flags,
                                             agx_uat_packer_diag_t *diag);

/*
 * 32 MiB L2 Block Mapping (covers the entire leaf table with 1 L2 descriptor):
 * Eliminates L3 page table walks and cuts TLB footprint by 2048x for huge
 * contiguous GPU heaps / framebuffers / ML compute tensors.
 */
agx_uat_status_t agx_uat_leaf_map_32mb_block(agx_uat_leaf_table_t *leaf,
                                             uint64_t phys_addr_32mb,
                                             uint32_t segment_id,
                                             uint32_t wddm_flags,
                                             agx_uat_packer_diag_t *diag);

/*
 * Zero-copy unified memory (_CCA=1) coherent mapper:
 * Maps a contiguous CPU+GPU shared allocation (AGX_UAT_ATTR_SHARED_COHERENT,
 * outer-shareable, zero staging copies) using the largest legal page size:
 * 32 MiB L2 block -> 2 MiB contiguous -> 64 KiB fast-path -> 16 KiB leaf.
 */
agx_uat_status_t agx_uat_map_unified_zerocopy(agx_uat_leaf_table_t *leaf,
                                              uint32_t start_uat_group,
                                              uint32_t uat_page_count,
                                              uint64_t base_phys_addr,
                                              uint32_t segment_id,
                                              bool writable,
                                              agx_uat_packer_diag_t *diag);

/*
 * General 4 KiB update path (handles partial 4 KiB updates, staging, unmaps,
 * and strict contiguity validation within every affected 16 KiB UAT granule).
 *
 * If `allow_partial_staging` is true, a 16 KiB quartet that has only a subset
 * of its 4 subpages valid is staged in `logical[]` with its native PTE cleared
 * until the remaining subpages arrive. If false, any incomplete quartet is
 * rejected with AGX_UAT_ERR_INCOMPLETE_16K_GROUP.
 *
 * Non-contiguous 4 KiB PAs, misaligned 16 KiB bases, or mixed RW/segment/cache
 * attributes inside a 16 KiB quartet are ALWAYS rejected with diagnostics and
 * full transactional rollback (leaving `leaf` unchanged).
 */
agx_uat_status_t agx_uat_update_4k_range(agx_uat_leaf_table_t *leaf,
                                         uint32_t start_4k_index,
                                         uint32_t count_4k,
                                         const agx_wddm_pte_t *entries,
                                         bool allow_partial_staging,
                                         agx_uat_packer_diag_t *diag);

agx_uat_status_t agx_uat_unmap_range(agx_uat_leaf_table_t *leaf,
                                     uint32_t start_4k_index,
                                     uint32_t count_4k,
                                     agx_uat_packer_diag_t *diag);

bool agx_uat_leaf_resolve_va(const agx_uat_leaf_table_t *leaf,
                             uint64_t gpu_va,
                             uint64_t *out_phys_addr,
                             uint64_t *out_native_pte);

uint32_t agx_uat_leaf_consume_dirty(agx_uat_leaf_table_t *leaf,
                                    uint32_t *out_group_indices,
                                    uint32_t max_indices);

/* Multi-context ASID/TTBR manager (up to 64 contexts) */
agx_uat_status_t agx_uat_ctx_mgr_init(agx_uat_context_mgr_t *mgr,
                                      const agx_hw_profile_t *profile,
                                      const agx_vmid_policy_t *vmid_policy);
agx_uat_status_t agx_uat_ctx_bind_firmware(agx_uat_context_mgr_t *mgr,
                                           uint64_t ttbr0_pa,
                                           uint64_t ttbr1_pa);
agx_uat_status_t agx_uat_ctx_alloc(agx_uat_context_mgr_t *mgr,
                                   uint64_t owner_pid,
                                   uint64_t ttbr0_pa,
                                   uint64_t ttbr1_pa,
                                   uint32_t *out_context_id);
agx_uat_status_t agx_uat_ctx_release(agx_uat_context_mgr_t *mgr,
                                     uint32_t context_id);
agx_uat_status_t agx_uat_ctx_flush_asid(agx_uat_context_mgr_t *mgr,
                                        uint32_t context_id,
                                        uint64_t *out_tlbi_operand);
const agx_uat_context_slot_t *agx_uat_ctx_get(const agx_uat_context_mgr_t *mgr,
                                              uint32_t context_id);

/* Batched TLBI invalidation coalescing (1 TLBI per dirty ASID per batch) */
void agx_uat_tlbi_batch_begin(agx_uat_tlbi_batch_t *batch);
bool agx_uat_tlbi_batch_mark(agx_uat_tlbi_batch_t *batch, uint32_t context_id);
agx_uat_status_t agx_uat_tlbi_batch_commit(agx_uat_context_mgr_t *mgr,
                                           agx_uat_tlbi_batch_t *batch,
                                           uint32_t *out_asids,
                                           uint64_t *out_tlbi_operands,
                                           uint32_t max_out,
                                           uint32_t *out_flushed_count);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_UAT_PACKER_H_ */
