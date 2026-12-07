/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX UAT Shadow Page-Table Packer & VMID 1 Policy Implementation
 * Freestanding C11.
 */

#include "agx_uat_packer.h"

static void agx_zero_bytes(void *ptr, size_t len) {
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static uint64_t agx_pa_limit(const agx_hw_profile_t *profile) {
    if (profile == NULL || profile->uat_pa_bits >= 63u) {
        return 0ULL;
    }
    return 1ULL << profile->uat_pa_bits;
}

static uint64_t agx_va_limit(const agx_hw_profile_t *profile) {
    if (profile == NULL || profile->uat_va_bits >= 63u) {
        return 0ULL;
    }
    return 1ULL << profile->uat_va_bits;
}

static void agx_diag_reset(agx_uat_packer_diag_t *diag) {
    if (diag != NULL) {
        agx_zero_bytes(diag, sizeof(*diag));
    }
}

static void agx_dirty_set(agx_uat_leaf_table_t *leaf, uint32_t group) {
    leaf->dirty_bitmap[group >> 6] |= (1ULL << (group & 63u));
}

/* ==========================================================================
 * VMID 1 Isolation Policy
 * ========================================================================== */

uint64_t agx_vmid_encode_vttbr(uint64_t stage2_root_pa, uint16_t vmid) {
    const uint64_t baddr_mask = (1ULL << 48) - 1ULL;
    return ((uint64_t)vmid << AGX_VTTBR_VMID_SHIFT) | (stage2_root_pa & baddr_mask);
}

uint16_t agx_vmid_extract_from_vttbr(uint64_t vttbr_el2) {
    return (uint16_t)((vttbr_el2 >> AGX_VTTBR_VMID_SHIFT) & AGX_VTTBR_VMID_MASK);
}

uint64_t agx_vmid_encode_tlbi_aside1os(uint16_t asid) {
    /* ARM64 TLBI ASIDE1OS operand carries ASID in bits [63:48] */
    return ((uint64_t)asid << AGX_UAT_TTBR_ASID_SHIFT);
}

agx_vmid_policy_t agx_vmid_policy_default(uint64_t stage2_root_pa) {
    agx_vmid_policy_t p;
    p.guest_vmid              = AGX_VMID_GUEST_ISOLATED;
    p.gpu_tlbi_vmid           = AGX_VMID_GPU_UAT;
    p.guest_vttbr_el2         = agx_vmid_encode_vttbr(stage2_root_pa,
                                                      AGX_VMID_GUEST_ISOLATED);
    p.el2_tge_during_gpu_tlbi = false;
    return p;
}

bool agx_vmid_policy_validate(const agx_vmid_policy_t *policy,
                              agx_vmid_diag_t *diag) {
    agx_vmid_diag_t local;
    agx_zero_bytes(&local, sizeof(local));

    if (policy == NULL) {
        local.violation = AGX_VMID_ERR_GPU_NOT_ZERO;
        if (diag != NULL) {
            *diag = local;
        }
        return false;
    }

    local.vttbr_encoded_vmid = agx_vmid_extract_from_vttbr(policy->guest_vttbr_el2);

    if (policy->gpu_tlbi_vmid != AGX_VMID_GPU_UAT) {
        local.violation = AGX_VMID_ERR_GPU_NOT_ZERO;
        local.asid_overlap_safe = false;
    } else if (policy->guest_vmid == AGX_VMID_GPU_UAT ||
               policy->guest_vmid == policy->gpu_tlbi_vmid) {
        local.violation = AGX_VMID_ERR_GUEST_COLLIDES_WITH_GPU;
        local.asid_overlap_safe = false;
    } else if (local.vttbr_encoded_vmid != policy->guest_vmid) {
        local.violation = AGX_VMID_ERR_VTTBR_VMID_MISMATCH;
        local.asid_overlap_safe = false;
    } else if (policy->el2_tge_during_gpu_tlbi) {
        local.violation = AGX_VMID_ERR_TGE_ENABLED_FOR_GPU_TLBI;
        local.asid_overlap_safe = false;
    } else {
        local.violation = AGX_VMID_OK;
        local.asid_overlap_safe = true;
    }

    if (diag != NULL) {
        *diag = local;
    }
    return local.violation == AGX_VMID_OK;
}

/* ==========================================================================
 * Native UAT Descriptor & TTBR Encoders
 * ========================================================================== */

agx_uat_status_t agx_uat_encode_leaf_pte(const agx_hw_profile_t *profile,
                                         uint32_t context_id,
                                         uint64_t phys_addr_16k,
                                         bool writable,
                                         bool gpu_private,
                                         uint64_t *out_pte) {
    if (profile == NULL || out_pte == NULL) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (context_id >= profile->uat_context_count) {
        return AGX_UAT_ERR_CONTEXT_INVALID;
    }
    if ((phys_addr_16k & (AGX_UAT_PAGE_SIZE - 1ULL)) != 0ULL) {
        return AGX_UAT_ERR_MISALIGNED;
    }
    const uint64_t pa_limit = agx_pa_limit(profile);
    if (phys_addr_16k == 0ULL || phys_addr_16k >= pa_limit) {
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    const uint32_t attr = gpu_private ? AGX_UAT_ATTR_CACHED_PRIVATE
                                      : AGX_UAT_ATTR_SHARED_COHERENT;
    const uint32_t ap = (context_id == AGX_UAT_FIRMWARE_CONTEXT)
                            ? AGX_UAT_AP_FW_GPU
                            : AGX_UAT_AP_GPU_ONLY;
    const uint32_t sh = gpu_private ? AGX_UAT_SH_INNER : AGX_UAT_SH_OUTER;

    uint64_t pte = phys_addr_16k |
                   AGX_UAT_PTE_OWNER |
                   AGX_UAT_PTE_AF |
                   AGX_UAT_PTE_SH(sh) |
                   AGX_UAT_PTE_AP(ap) |
                   AGX_UAT_PTE_ATTR(attr) |
                   AGX_UAT_PTE_LEAF;

    /* On Apple AGX, UXN=1 grants GPU write access on AP_GPU_ONLY mappings,
     * UXN=0 restricts GPU to read-only (matches Asahi uat.rs / apple_agx_uat.c). */
    if (writable) {
        pte |= AGX_UAT_PTE_UXN;
    }
    if (context_id != AGX_UAT_FIRMWARE_CONTEXT) {
        pte |= AGX_UAT_PTE_NG;
    }

    *out_pte = pte;
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_encode_l2_block_32mb(const agx_hw_profile_t *profile,
                                              uint32_t context_id,
                                              uint64_t phys_addr_32mb,
                                              bool writable,
                                              bool gpu_private,
                                              uint64_t *out_l2_pte) {
    if (profile == NULL || out_l2_pte == NULL) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (context_id >= profile->uat_context_count) {
        return AGX_UAT_ERR_CONTEXT_INVALID;
    }
    if ((phys_addr_32mb & (AGX_UAT_BLOCK_32MB_SIZE - 1ULL)) != 0ULL) {
        return AGX_UAT_ERR_MISALIGNED;
    }
    const uint64_t pa_limit = agx_pa_limit(profile);
    if (phys_addr_32mb == 0ULL || phys_addr_32mb >= pa_limit ||
        AGX_UAT_BLOCK_32MB_SIZE > pa_limit - phys_addr_32mb) {
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    const uint32_t attr = gpu_private ? AGX_UAT_ATTR_CACHED_PRIVATE
                                      : AGX_UAT_ATTR_SHARED_COHERENT;
    const uint32_t ap = (context_id == AGX_UAT_FIRMWARE_CONTEXT)
                            ? AGX_UAT_AP_FW_GPU
                            : AGX_UAT_AP_GPU_ONLY;
    const uint32_t sh = gpu_private ? AGX_UAT_SH_INNER : AGX_UAT_SH_OUTER;

    uint64_t pte = phys_addr_32mb |
                   AGX_UAT_PTE_OWNER |
                   AGX_UAT_PTE_AF |
                   AGX_UAT_PTE_SH(sh) |
                   AGX_UAT_PTE_AP(ap) |
                   AGX_UAT_PTE_ATTR(attr) |
                   AGX_UAT_PTE_BLOCK; /* L2 block: bit[0]=1, bit[1]=0 */

    if (writable) {
        pte |= AGX_UAT_PTE_UXN;
    }
    if (context_id != AGX_UAT_FIRMWARE_CONTEXT) {
        pte |= AGX_UAT_PTE_NG;
    }

    *out_l2_pte = pte;
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_encode_ttbr(const agx_hw_profile_t *profile,
                                     uint32_t context_id,
                                     uint64_t root_table_pa,
                                     uint64_t *out_ttbr) {
    if (profile == NULL || out_ttbr == NULL) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (context_id >= profile->uat_context_count) {
        return AGX_UAT_ERR_CONTEXT_INVALID;
    }
    if ((root_table_pa & (AGX_UAT_PAGE_SIZE - 1ULL)) != 0ULL) {
        return AGX_UAT_ERR_MISALIGNED;
    }
    const uint64_t pa_limit = agx_pa_limit(profile);
    if (root_table_pa == 0ULL || root_table_pa >= pa_limit) {
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    *out_ttbr = ((uint64_t)context_id << AGX_UAT_TTBR_ASID_SHIFT) |
                root_table_pa |
                AGX_UAT_TTBR_VALID;
    return AGX_UAT_OK;
}

/* ==========================================================================
 * Shadow Leaf Table Manager (4 KiB WDDM -> 16 KiB UAT)
 * ========================================================================== */

agx_uat_status_t agx_uat_leaf_init(agx_uat_leaf_table_t *leaf,
                                   const agx_hw_profile_t *profile,
                                   uint32_t context_id,
                                   uint64_t base_gpu_va,
                                   uint64_t native_table_pa) {
    if (leaf == NULL || profile == NULL) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (context_id >= profile->uat_context_count) {
        return AGX_UAT_ERR_CONTEXT_INVALID;
    }
    if ((base_gpu_va & (AGX_UAT_LEAF_SPAN_BYTES - 1ULL)) != 0ULL ||
        (native_table_pa & (AGX_UAT_PAGE_SIZE - 1ULL)) != 0ULL) {
        return AGX_UAT_ERR_MISALIGNED;
    }
    const uint64_t va_limit = agx_va_limit(profile);
    const uint64_t pa_limit = agx_pa_limit(profile);
    if (base_gpu_va >= va_limit ||
        AGX_UAT_LEAF_SPAN_BYTES > va_limit - base_gpu_va ||
        native_table_pa == 0ULL || native_table_pa >= pa_limit) {
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    agx_zero_bytes(leaf, sizeof(*leaf));
    leaf->profile         = profile;
    leaf->context_id      = context_id;
    leaf->base_gpu_va     = base_gpu_va;
    leaf->native_table_pa = native_table_pa;
    return AGX_UAT_OK;
}

static void agx_uat_demote_l2_block_if_active(agx_uat_leaf_table_t *leaf,
                                              bool *tlbi,
                                              uint32_t *tlbi_lo,
                                              uint32_t *tlbi_hi) {
    if (!leaf->l2_block_active) {
        return;
    }
    leaf->l2_block_active = false;
    leaf->l2_block_pte    = 0ULL;
    /* All 2048 L3 leaf PTEs are already materialized in native_ptes[]; mark dirty + TLBI */
    for (uint32_t g = 0u; g < AGX_UAT_LEAF_ENTRIES; ++g) {
        agx_dirty_set(leaf, g);
    }
    if (tlbi != NULL) {
        *tlbi = true;
    }
    if (tlbi_lo != NULL) {
        *tlbi_lo = 0u;
    }
    if (tlbi_hi != NULL) {
        *tlbi_hi = AGX_UAT_LEAF_ENTRIES - 1u;
    }
}

static void agx_uat_break_2mb_contig_for_group(agx_uat_leaf_table_t *leaf,
                                               uint32_t group,
                                               bool *tlbi,
                                               uint32_t *tlbi_lo,
                                               uint32_t *tlbi_hi) {
    const uint32_t block_base = (group / AGX_UAT_PAGES_PER_2MB) * AGX_UAT_PAGES_PER_2MB;
    if ((leaf->native_ptes[block_base] & AGX_UAT_PTE_CONTIGUOUS) == 0ULL &&
        (leaf->native_ptes[group] & AGX_UAT_PTE_CONTIGUOUS) == 0ULL) {
        return;
    }
    bool cleared_any = false;
    for (uint32_t g = block_base; g < block_base + AGX_UAT_PAGES_PER_2MB; ++g) {
        if ((leaf->native_ptes[g] & AGX_UAT_PTE_CONTIGUOUS) != 0ULL) {
            leaf->native_ptes[g] &= ~AGX_UAT_PTE_CONTIGUOUS;
            agx_dirty_set(leaf, g);
            cleared_any = true;
        }
    }
    if (cleared_any) {
        if (leaf->contiguous_2mb_count > 0u) {
            leaf->contiguous_2mb_count--;
        }
        if (tlbi != NULL) {
            *tlbi = true;
        }
        if (tlbi_lo != NULL && block_base < *tlbi_lo) {
            *tlbi_lo = block_base;
        }
        if (tlbi_hi != NULL && (block_base + AGX_UAT_PAGES_PER_2MB - 1u) > *tlbi_hi) {
            *tlbi_hi = block_base + AGX_UAT_PAGES_PER_2MB - 1u;
        }
    }
}

agx_uat_status_t agx_uat_pack_64k_fastpath(agx_uat_leaf_table_t *leaf,
                                           uint32_t start_64k_index,
                                           uint32_t count_64k,
                                           const uint64_t *phys_addrs_64k,
                                           uint32_t segment_id,
                                           uint32_t wddm_flags,
                                           agx_uat_packer_diag_t *diag) {
    agx_diag_reset(diag);
    if (leaf == NULL || leaf->profile == NULL || phys_addrs_64k == NULL ||
        count_64k == 0u) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_INVALID_ARG;
        }
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (start_64k_index >= AGX_WDDM_64KB_LEAF_ENTRIES ||
        count_64k > AGX_WDDM_64KB_LEAF_ENTRIES - start_64k_index) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
        }
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    const uint64_t pa_limit = agx_pa_limit(leaf->profile);
    const bool valid = (wddm_flags & AGX_WDDM_PTE_VALID) != 0u;
    const bool writable = (wddm_flags & AGX_WDDM_PTE_WRITE) != 0u;
    const bool gpu_private = (wddm_flags & AGX_WDDM_PTE_GPU_PRIVATE) != 0u;
    const uint32_t stored_flags = valid ? (wddm_flags | AGX_WDDM_PTE_64KB) : 0u;

    /* Pass 1: validate every 64 KiB physical address before mutating state */
    if (valid) {
        for (uint32_t i = 0u; i < count_64k; ++i) {
            const uint64_t pa = phys_addrs_64k[i];
            if ((pa & (AGX_WDDM_64KB_SIZE - 1ULL)) != 0ULL) {
                if (diag != NULL) {
                    diag->status = AGX_UAT_ERR_MISALIGNED;
                    diag->offending_logical_index =
                        (start_64k_index + i) * AGX_SUBPAGES_PER_64KB;
                    diag->offending_uat_group =
                        (start_64k_index + i) * AGX_UAT_PAGES_PER_64KB;
                    diag->expected_phys_addr = pa & ~(AGX_WDDM_64KB_SIZE - 1ULL);
                    diag->actual_phys_addr = pa;
                }
                return AGX_UAT_ERR_MISALIGNED;
            }
            if (pa == 0ULL || pa >= pa_limit || AGX_WDDM_64KB_SIZE > pa_limit - pa) {
                if (diag != NULL) {
                    diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
                    diag->offending_logical_index =
                        (start_64k_index + i) * AGX_SUBPAGES_PER_64KB;
                    diag->offending_uat_group =
                        (start_64k_index + i) * AGX_UAT_PAGES_PER_64KB;
                    diag->actual_phys_addr = pa;
                }
                return AGX_UAT_ERR_OUT_OF_RANGE;
            }
        }
    }

    /* Pass 2: batch-emit 16 logical 4 KiB PTEs + 4 native 16 KiB UAT PTEs per 64 KiB page */
    uint32_t written = 0u;
    uint32_t invalidated = 0u;
    bool tlbi = false;
    uint32_t first_group = start_64k_index * AGX_UAT_PAGES_PER_64KB;
    uint32_t tlbi_lo = first_group;
    uint32_t tlbi_hi = first_group + count_64k * AGX_UAT_PAGES_PER_64KB - 1u;

    agx_uat_demote_l2_block_if_active(leaf, &tlbi, &tlbi_lo, &tlbi_hi);

    for (uint32_t i = 0u; i < count_64k; ++i) {
        const uint32_t base_4k = (start_64k_index + i) * AGX_SUBPAGES_PER_64KB;
        const uint32_t base_uat = (start_64k_index + i) * AGX_UAT_PAGES_PER_64KB;
        const uint64_t pa64 = valid ? phys_addrs_64k[i] : 0ULL;

        agx_uat_break_2mb_contig_for_group(leaf, base_uat, &tlbi, &tlbi_lo, &tlbi_hi);

        for (uint32_t sub = 0u; sub < AGX_SUBPAGES_PER_64KB; ++sub) {
            agx_wddm_pte_t *lp = &leaf->logical[base_4k + sub];
            lp->phys_addr  = valid ? (pa64 + (uint64_t)sub * AGX_WDDM_PAGE_SIZE) : 0ULL;
            lp->segment_id = valid ? segment_id : 0u;
            lp->flags      = stored_flags;
        }

        for (uint32_t q = 0u; q < AGX_UAT_PAGES_PER_64KB; ++q) {
            const uint32_t g = base_uat + q;
            const uint64_t old_pte = leaf->native_ptes[g];
            uint64_t new_pte = 0ULL;

            if (valid) {
                (void)agx_uat_encode_leaf_pte(
                    leaf->profile, leaf->context_id,
                    pa64 + (uint64_t)q * AGX_UAT_PAGE_SIZE,
                    writable, gpu_private, &new_pte);
            }

            if (old_pte != new_pte) {
                if ((old_pte & AGX_UAT_PTE_VALID) != 0ULL) {
                    tlbi = true;
                    ++invalidated;
                    if ((new_pte & AGX_UAT_PTE_VALID) == 0ULL) {
                        --leaf->mapped_uat_count;
                    }
                } else if ((new_pte & AGX_UAT_PTE_VALID) != 0ULL) {
                    ++leaf->mapped_uat_count;
                }
                leaf->native_ptes[g] = new_pte;
                agx_dirty_set(leaf, g);
                ++written;
            }
        }
    }

    ++leaf->generation;

    if (diag != NULL) {
        diag->status                  = AGX_UAT_OK;
        diag->uat_entries_written     = written;
        diag->uat_entries_invalidated = invalidated;
        diag->fastpath_64k_batches    = count_64k;
        diag->needs_tlbi              = tlbi;
        diag->tlbi_first_group        = tlbi ? tlbi_lo : 0u;
        diag->tlbi_group_count        = tlbi ? (tlbi_hi - tlbi_lo + 1u) : 0u;
    }
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_pack_2mb_contiguous(agx_uat_leaf_table_t *leaf,
                                             uint32_t start_2mb_index,
                                             uint32_t count_2mb,
                                             const uint64_t *phys_addrs_2mb,
                                             uint32_t segment_id,
                                             uint32_t wddm_flags,
                                             agx_uat_packer_diag_t *diag) {
    agx_diag_reset(diag);
    if (leaf == NULL || leaf->profile == NULL || phys_addrs_2mb == NULL ||
        count_2mb == 0u) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_INVALID_ARG;
        }
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (start_2mb_index >= AGX_UAT_2MB_BLOCKS_PER_LEAF ||
        count_2mb > AGX_UAT_2MB_BLOCKS_PER_LEAF - start_2mb_index) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
        }
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    const uint64_t pa_limit = agx_pa_limit(leaf->profile);
    const bool valid = (wddm_flags & AGX_WDDM_PTE_VALID) != 0u;
    const bool writable = (wddm_flags & AGX_WDDM_PTE_WRITE) != 0u;
    const bool gpu_private = (wddm_flags & AGX_WDDM_PTE_GPU_PRIVATE) != 0u;
    const uint32_t stored_flags = valid ? (wddm_flags | AGX_WDDM_PTE_64KB) : 0u;

    /* Pass 1: validate every 2 MiB physical block before mutating leaf */
    if (valid) {
        for (uint32_t i = 0u; i < count_2mb; ++i) {
            const uint64_t pa = phys_addrs_2mb[i];
            if ((pa & (AGX_UAT_CONTIG_2MB_SIZE - 1ULL)) != 0ULL) {
                if (diag != NULL) {
                    diag->status = AGX_UAT_ERR_MISALIGNED;
                    diag->offending_uat_group =
                        (start_2mb_index + i) * AGX_UAT_PAGES_PER_2MB;
                    diag->offending_logical_index =
                        (start_2mb_index + i) * AGX_SUBPAGES_PER_2MB;
                    diag->expected_phys_addr = pa & ~(AGX_UAT_CONTIG_2MB_SIZE - 1ULL);
                    diag->actual_phys_addr = pa;
                }
                return AGX_UAT_ERR_MISALIGNED;
            }
            if (pa == 0ULL || pa >= pa_limit ||
                AGX_UAT_CONTIG_2MB_SIZE > pa_limit - pa) {
                if (diag != NULL) {
                    diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
                    diag->offending_uat_group =
                        (start_2mb_index + i) * AGX_UAT_PAGES_PER_2MB;
                    diag->actual_phys_addr = pa;
                }
                return AGX_UAT_ERR_OUT_OF_RANGE;
            }
        }
    }

    uint32_t written = 0u;
    uint32_t invalidated = 0u;
    bool tlbi = false;
    uint32_t tlbi_lo = start_2mb_index * AGX_UAT_PAGES_PER_2MB;
    uint32_t tlbi_hi = tlbi_lo + count_2mb * AGX_UAT_PAGES_PER_2MB - 1u;

    agx_uat_demote_l2_block_if_active(leaf, &tlbi, &tlbi_lo, &tlbi_hi);

    for (uint32_t i = 0u; i < count_2mb; ++i) {
        const uint32_t base_4k  = (start_2mb_index + i) * AGX_SUBPAGES_PER_2MB;
        const uint32_t base_uat = (start_2mb_index + i) * AGX_UAT_PAGES_PER_2MB;
        const uint64_t pa2m     = valid ? phys_addrs_2mb[i] : 0ULL;
        const bool was_contig   = (leaf->native_ptes[base_uat] & AGX_UAT_PTE_CONTIGUOUS) != 0ULL;

        for (uint32_t sub = 0u; sub < AGX_SUBPAGES_PER_2MB; ++sub) {
            agx_wddm_pte_t *lp = &leaf->logical[base_4k + sub];
            lp->phys_addr  = valid ? (pa2m + (uint64_t)sub * AGX_WDDM_PAGE_SIZE) : 0ULL;
            lp->segment_id = valid ? segment_id : 0u;
            lp->flags      = stored_flags;
        }

        for (uint32_t q = 0u; q < AGX_UAT_PAGES_PER_2MB; ++q) {
            const uint32_t g = base_uat + q;
            const uint64_t old_pte = leaf->native_ptes[g];
            uint64_t new_pte = 0ULL;
            if (valid) {
                (void)agx_uat_encode_leaf_pte(
                    leaf->profile, leaf->context_id,
                    pa2m + (uint64_t)q * AGX_UAT_PAGE_SIZE,
                    writable, gpu_private, &new_pte);
                new_pte |= AGX_UAT_PTE_CONTIGUOUS;
            }
            if (old_pte != new_pte) {
                if ((old_pte & AGX_UAT_PTE_VALID) != 0ULL) {
                    tlbi = true;
                    ++invalidated;
                    if ((new_pte & AGX_UAT_PTE_VALID) == 0ULL) {
                        --leaf->mapped_uat_count;
                    }
                } else if ((new_pte & AGX_UAT_PTE_VALID) != 0ULL) {
                    ++leaf->mapped_uat_count;
                }
                leaf->native_ptes[g] = new_pte;
                agx_dirty_set(leaf, g);
                ++written;
            }
        }

        if (valid && !was_contig) {
            leaf->contiguous_2mb_count++;
        } else if (!valid && was_contig && leaf->contiguous_2mb_count > 0u) {
            leaf->contiguous_2mb_count--;
        }
    }

    ++leaf->generation;

    if (diag != NULL) {
        diag->status                  = AGX_UAT_OK;
        diag->uat_entries_written     = written;
        diag->uat_entries_invalidated = invalidated;
        diag->contiguous_2mb_blocks   = valid ? count_2mb : 0u;
        diag->needs_tlbi              = tlbi;
        diag->tlbi_first_group        = tlbi ? tlbi_lo : 0u;
        diag->tlbi_group_count        = tlbi ? (tlbi_hi - tlbi_lo + 1u) : 0u;
    }
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_leaf_map_32mb_block(agx_uat_leaf_table_t *leaf,
                                             uint64_t phys_addr_32mb,
                                             uint32_t segment_id,
                                             uint32_t wddm_flags,
                                             agx_uat_packer_diag_t *diag) {
    agx_diag_reset(diag);
    if (leaf == NULL || leaf->profile == NULL) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_INVALID_ARG;
        }
        return AGX_UAT_ERR_INVALID_ARG;
    }

    const bool valid = (wddm_flags & AGX_WDDM_PTE_VALID) != 0u;
    const bool writable = (wddm_flags & AGX_WDDM_PTE_WRITE) != 0u;
    const bool gpu_private = (wddm_flags & AGX_WDDM_PTE_GPU_PRIVATE) != 0u;

    if (!valid) {
        return agx_uat_unmap_range(leaf, 0u, AGX_WDDM_LOGICAL_LEAF_ENTRIES, diag);
    }

    uint64_t l2_pte = 0ULL;
    agx_uat_status_t st = agx_uat_encode_l2_block_32mb(
        leaf->profile, leaf->context_id, phys_addr_32mb, writable, gpu_private, &l2_pte);
    if (st != AGX_UAT_OK) {
        if (diag != NULL) {
            diag->status = st;
            diag->actual_phys_addr = phys_addr_32mb;
        }
        return st;
    }

    /* Also keep shadow 2 MiB contiguous L3 table coherent so demotion is O(1) */
    uint64_t pas_2mb[AGX_UAT_2MB_BLOCKS_PER_LEAF];
    for (uint32_t i = 0u; i < AGX_UAT_2MB_BLOCKS_PER_LEAF; ++i) {
        pas_2mb[i] = phys_addr_32mb + (uint64_t)i * AGX_UAT_CONTIG_2MB_SIZE;
    }
    st = agx_uat_pack_2mb_contiguous(
        leaf, 0u, AGX_UAT_2MB_BLOCKS_PER_LEAF, pas_2mb, segment_id, wddm_flags, diag);
    if (st != AGX_UAT_OK) {
        return st;
    }

    leaf->l2_block_active = true;
    leaf->l2_block_pte    = l2_pte;
    if (diag != NULL) {
        diag->l2_block_32mb_used = true;
    }
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_map_unified_zerocopy(agx_uat_leaf_table_t *leaf,
                                              uint32_t start_uat_group,
                                              uint32_t uat_page_count,
                                              uint64_t base_phys_addr,
                                              uint32_t segment_id,
                                              bool writable,
                                              agx_uat_packer_diag_t *diag) {
    agx_diag_reset(diag);
    if (leaf == NULL || leaf->profile == NULL || uat_page_count == 0u) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_INVALID_ARG;
        }
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (start_uat_group >= AGX_UAT_LEAF_ENTRIES ||
        uat_page_count > AGX_UAT_LEAF_ENTRIES - start_uat_group) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
        }
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }
    if ((base_phys_addr & (AGX_UAT_PAGE_SIZE - 1ULL)) != 0ULL) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_MISALIGNED;
            diag->actual_phys_addr = base_phys_addr;
        }
        return AGX_UAT_ERR_MISALIGNED;
    }
    const uint64_t pa_limit  = agx_pa_limit(leaf->profile);
    const uint64_t map_bytes = (uint64_t)uat_page_count * AGX_UAT_PAGE_SIZE;
    if (base_phys_addr == 0ULL || base_phys_addr >= pa_limit ||
        map_bytes > pa_limit - base_phys_addr) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
            diag->actual_phys_addr = base_phys_addr;
        }
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    /* _CCA=1 unified memory: gpu_private=false => SHARED_COHERENT + OUTER shareable */
    const uint32_t flags = AGX_WDDM_PTE_VALID | (writable ? AGX_WDDM_PTE_WRITE : 0u);

    /* Fast path 1: Full 32 MiB L2 block */
    if (start_uat_group == 0u && uat_page_count == AGX_UAT_LEAF_ENTRIES &&
        (base_phys_addr & (AGX_UAT_BLOCK_32MB_SIZE - 1ULL)) == 0ULL) {
        return agx_uat_leaf_map_32mb_block(leaf, base_phys_addr, segment_id, flags, diag);
    }

    /* Fast path 2: Aligned 2 MiB contiguous blocks */
    if ((start_uat_group % AGX_UAT_PAGES_PER_2MB) == 0u &&
        (uat_page_count % AGX_UAT_PAGES_PER_2MB) == 0u &&
        (base_phys_addr & (AGX_UAT_CONTIG_2MB_SIZE - 1ULL)) == 0ULL) {
        const uint32_t start_2m = start_uat_group / AGX_UAT_PAGES_PER_2MB;
        const uint32_t cnt_2m   = uat_page_count / AGX_UAT_PAGES_PER_2MB;
        uint64_t pas[AGX_UAT_2MB_BLOCKS_PER_LEAF];
        for (uint32_t i = 0u; i < cnt_2m; ++i) {
            pas[i] = base_phys_addr + (uint64_t)i * AGX_UAT_CONTIG_2MB_SIZE;
        }
        return agx_uat_pack_2mb_contiguous(leaf, start_2m, cnt_2m, pas, segment_id, flags, diag);
    }

    /* Fast path 3: Aligned 64 KiB batches */
    if ((start_uat_group % AGX_UAT_PAGES_PER_64KB) == 0u &&
        (uat_page_count % AGX_UAT_PAGES_PER_64KB) == 0u &&
        (base_phys_addr & (AGX_WDDM_64KB_SIZE - 1ULL)) == 0ULL) {
        const uint32_t start_64k = start_uat_group / AGX_UAT_PAGES_PER_64KB;
        const uint32_t cnt_64k   = uat_page_count / AGX_UAT_PAGES_PER_64KB;
        uint64_t pas64[AGX_WDDM_64KB_LEAF_ENTRIES];
        for (uint32_t i = 0u; i < cnt_64k; ++i) {
            pas64[i] = base_phys_addr + (uint64_t)i * AGX_WDDM_64KB_SIZE;
        }
        return agx_uat_pack_64k_fastpath(leaf, start_64k, cnt_64k, pas64, segment_id, flags, diag);
    }

    /* General 16 KiB UAT leaf zero-copy mapping */
    agx_uat_packer_diag_t accum;
    agx_diag_reset(&accum);
    for (uint32_t i = 0u; i < uat_page_count; ++i) {
        const uint64_t pa16 = base_phys_addr + (uint64_t)i * AGX_UAT_PAGE_SIZE;
        agx_wddm_pte_t q[4];
        for (uint32_t j = 0u; j < AGX_SUBPAGES_PER_UAT_PAGE; ++j) {
            q[j].phys_addr  = pa16 + (uint64_t)j * AGX_WDDM_PAGE_SIZE;
            q[j].segment_id = segment_id;
            q[j].flags      = flags;
        }
        agx_uat_packer_diag_t step;
        agx_uat_status_t st = agx_uat_update_4k_range(
            leaf, (start_uat_group + i) * AGX_SUBPAGES_PER_UAT_PAGE,
            AGX_SUBPAGES_PER_UAT_PAGE, q, false, &step);
        if (st != AGX_UAT_OK) {
            if (diag != NULL) {
                *diag = step;
            }
            return st;
        }
        accum.uat_entries_written     += step.uat_entries_written;
        accum.uat_entries_invalidated += step.uat_entries_invalidated;
        if (step.needs_tlbi) {
            if (!accum.needs_tlbi) {
                accum.needs_tlbi       = true;
                accum.tlbi_first_group = step.tlbi_first_group;
                accum.tlbi_group_count = step.tlbi_group_count;
            } else {
                uint32_t lo = (step.tlbi_first_group < accum.tlbi_first_group)
                                  ? step.tlbi_first_group
                                  : accum.tlbi_first_group;
                uint32_t end_a = accum.tlbi_first_group + accum.tlbi_group_count;
                uint32_t end_b = step.tlbi_first_group + step.tlbi_group_count;
                uint32_t hi = (end_b > end_a) ? end_b : end_a;
                accum.tlbi_first_group = lo;
                accum.tlbi_group_count = hi - lo;
            }
        }
    }
    if (diag != NULL) {
        *diag = accum;
    }
    return AGX_UAT_OK;
}

static agx_uat_status_t agx_validate_quartet(const agx_uat_leaf_table_t *leaf,
                                             uint32_t group,
                                             const agx_wddm_pte_t q[4],
                                             bool allow_partial_staging,
                                             uint64_t *out_native_pte,
                                             agx_uat_packer_diag_t *diag) {
    uint32_t valid_count = 0u;
    for (uint32_t j = 0u; j < AGX_SUBPAGES_PER_UAT_PAGE; ++j) {
        if ((q[j].flags & AGX_WDDM_PTE_VALID) != 0u) {
            ++valid_count;
        }
    }

    if (valid_count == 0u) {
        *out_native_pte = 0ULL;
        return AGX_UAT_OK;
    }

    if (valid_count < AGX_SUBPAGES_PER_UAT_PAGE) {
        if (allow_partial_staging) {
            /* Keep staged in logical[], native 16 KiB UAT PTE remains unmapped */
            *out_native_pte = 0ULL;
            return AGX_UAT_OK;
        }
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_INCOMPLETE_16K_GROUP;
            diag->offending_uat_group = group;
            for (uint32_t j = 0u; j < AGX_SUBPAGES_PER_UAT_PAGE; ++j) {
                if ((q[j].flags & AGX_WDDM_PTE_VALID) == 0u) {
                    diag->offending_logical_index = group * 4u + j;
                    break;
                }
            }
        }
        return AGX_UAT_ERR_INCOMPLETE_16K_GROUP;
    }

    /* All 4 subpages are valid: enforce 16 KiB alignment, contiguity, segment & flags */
    const uint64_t base_pa = q[0].phys_addr;
    const uint32_t base_seg = q[0].segment_id;
    const uint32_t attr_mask = AGX_WDDM_PTE_VALID | AGX_WDDM_PTE_WRITE |
                               AGX_WDDM_PTE_GPU_PRIVATE;
    const uint32_t base_flags = q[0].flags & attr_mask;
    const uint64_t pa_limit = agx_pa_limit(leaf->profile);

    if ((base_pa & (AGX_UAT_PAGE_SIZE - 1ULL)) != 0ULL) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_MISALIGNED;
            diag->offending_uat_group = group;
            diag->offending_logical_index = group * 4u;
            diag->expected_phys_addr = base_pa & ~(AGX_UAT_PAGE_SIZE - 1ULL);
            diag->actual_phys_addr = base_pa;
        }
        return AGX_UAT_ERR_MISALIGNED;
    }

    if (base_pa == 0ULL || base_pa >= pa_limit ||
        AGX_UAT_PAGE_SIZE > pa_limit - base_pa) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
            diag->offending_uat_group = group;
            diag->offending_logical_index = group * 4u;
            diag->actual_phys_addr = base_pa;
        }
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    for (uint32_t j = 1u; j < AGX_SUBPAGES_PER_UAT_PAGE; ++j) {
        const uint64_t expected_pa = base_pa + (uint64_t)j * AGX_WDDM_PAGE_SIZE;
        if (q[j].phys_addr != expected_pa) {
            if (diag != NULL) {
                diag->status = AGX_UAT_ERR_NON_CONTIGUOUS_4K;
                diag->offending_uat_group = group;
                diag->offending_logical_index = group * 4u + j;
                diag->expected_phys_addr = expected_pa;
                diag->actual_phys_addr = q[j].phys_addr;
            }
            return AGX_UAT_ERR_NON_CONTIGUOUS_4K;
        }
        if (q[j].segment_id != base_seg) {
            if (diag != NULL) {
                diag->status = AGX_UAT_ERR_MIXED_SEGMENT_IN_16K;
                diag->offending_uat_group = group;
                diag->offending_logical_index = group * 4u + j;
                diag->expected_flags = base_seg;
                diag->actual_flags = q[j].segment_id;
            }
            return AGX_UAT_ERR_MIXED_SEGMENT_IN_16K;
        }
        if ((q[j].flags & attr_mask) != base_flags) {
            if (diag != NULL) {
                diag->status = AGX_UAT_ERR_MIXED_FLAGS_IN_16K;
                diag->offending_uat_group = group;
                diag->offending_logical_index = group * 4u + j;
                diag->expected_flags = base_flags;
                diag->actual_flags = q[j].flags & attr_mask;
            }
            return AGX_UAT_ERR_MIXED_FLAGS_IN_16K;
        }
    }

    return agx_uat_encode_leaf_pte(
        leaf->profile, leaf->context_id, base_pa,
        (base_flags & AGX_WDDM_PTE_WRITE) != 0u,
        (base_flags & AGX_WDDM_PTE_GPU_PRIVATE) != 0u,
        out_native_pte);
}

agx_uat_status_t agx_uat_update_4k_range(agx_uat_leaf_table_t *leaf,
                                         uint32_t start_4k_index,
                                         uint32_t count_4k,
                                         const agx_wddm_pte_t *entries,
                                         bool allow_partial_staging,
                                         agx_uat_packer_diag_t *diag) {
    agx_diag_reset(diag);
    if (leaf == NULL || leaf->profile == NULL || entries == NULL || count_4k == 0u) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_INVALID_ARG;
        }
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (start_4k_index >= AGX_WDDM_LOGICAL_LEAF_ENTRIES ||
        count_4k > AGX_WDDM_LOGICAL_LEAF_ENTRIES - start_4k_index) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
        }
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    const uint32_t end_4k = start_4k_index + count_4k;
    const uint32_t first_group = start_4k_index / AGX_SUBPAGES_PER_UAT_PAGE;
    const uint32_t last_group  = (end_4k - 1u) / AGX_SUBPAGES_PER_UAT_PAGE;
    const uint64_t pa_limit    = agx_pa_limit(leaf->profile);

    /* Pass 1: validate input alignment + every affected 16 KiB quartet without mutating leaf */
    for (uint32_t i = 0u; i < count_4k; ++i) {
        if ((entries[i].flags & AGX_WDDM_PTE_VALID) != 0u) {
            if ((entries[i].phys_addr & (AGX_WDDM_PAGE_SIZE - 1ULL)) != 0ULL) {
                if (diag != NULL) {
                    diag->status = AGX_UAT_ERR_MISALIGNED;
                    diag->offending_logical_index = start_4k_index + i;
                    diag->offending_uat_group = (start_4k_index + i) / 4u;
                    diag->expected_phys_addr =
                        entries[i].phys_addr & ~(AGX_WDDM_PAGE_SIZE - 1ULL);
                    diag->actual_phys_addr = entries[i].phys_addr;
                }
                return AGX_UAT_ERR_MISALIGNED;
            }
            if (entries[i].phys_addr == 0ULL || entries[i].phys_addr >= pa_limit) {
                if (diag != NULL) {
                    diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
                    diag->offending_logical_index = start_4k_index + i;
                    diag->offending_uat_group = (start_4k_index + i) / 4u;
                    diag->actual_phys_addr = entries[i].phys_addr;
                }
                return AGX_UAT_ERR_OUT_OF_RANGE;
            }
        }
    }

    for (uint32_t g = first_group; g <= last_group; ++g) {
        agx_wddm_pte_t candidate_q[4];
        for (uint32_t j = 0u; j < AGX_SUBPAGES_PER_UAT_PAGE; ++j) {
            const uint32_t idx = g * 4u + j;
            if (idx >= start_4k_index && idx < end_4k) {
                candidate_q[j] = entries[idx - start_4k_index];
            } else {
                candidate_q[j] = leaf->logical[idx];
            }
        }
        uint64_t ignored_pte = 0ULL;
        agx_uat_status_t st = agx_validate_quartet(
            leaf, g, candidate_q, allow_partial_staging, &ignored_pte, diag);
        if (st != AGX_UAT_OK) {
            /* Transactional failure: leaf->logical and leaf->native_ptes untouched */
            return st;
        }
    }

    /* Pass 2: commit logical shadow + native 16 KiB UAT PTEs */
    for (uint32_t i = 0u; i < count_4k; ++i) {
        agx_wddm_pte_t e = entries[i];
        if ((e.flags & AGX_WDDM_PTE_VALID) == 0u) {
            e.phys_addr  = 0ULL;
            e.segment_id = 0u;
            e.flags      = 0u;
        }
        leaf->logical[start_4k_index + i] = e;
    }

    uint32_t written = 0u;
    uint32_t invalidated = 0u;
    bool tlbi = false;
    uint32_t tlbi_lo = AGX_UAT_LEAF_ENTRIES;
    uint32_t tlbi_hi = 0u;

    agx_uat_demote_l2_block_if_active(leaf, &tlbi, &tlbi_lo, &tlbi_hi);

    for (uint32_t g = first_group; g <= last_group; ++g) {
        agx_uat_break_2mb_contig_for_group(leaf, g, &tlbi, &tlbi_lo, &tlbi_hi);
        uint64_t new_pte = 0ULL;
        (void)agx_validate_quartet(leaf, g, &leaf->logical[g * 4u],
                                   allow_partial_staging, &new_pte, NULL);
        const uint64_t old_pte = leaf->native_ptes[g];
        if (old_pte != new_pte) {
            if ((old_pte & AGX_UAT_PTE_VALID) != 0ULL) {
                tlbi = true;
                ++invalidated;
                if (g < tlbi_lo) {
                    tlbi_lo = g;
                }
                if (g > tlbi_hi) {
                    tlbi_hi = g;
                }
                if ((new_pte & AGX_UAT_PTE_VALID) == 0ULL) {
                    --leaf->mapped_uat_count;
                }
            } else if ((new_pte & AGX_UAT_PTE_VALID) != 0ULL) {
                ++leaf->mapped_uat_count;
            }
            leaf->native_ptes[g] = new_pte;
            agx_dirty_set(leaf, g);
            ++written;
        }
    }

    ++leaf->generation;

    if (diag != NULL) {
        diag->status                  = AGX_UAT_OK;
        diag->uat_entries_written     = written;
        diag->uat_entries_invalidated = invalidated;
        diag->needs_tlbi              = tlbi;
        diag->tlbi_first_group        = tlbi ? tlbi_lo : 0u;
        diag->tlbi_group_count        = tlbi ? (tlbi_hi - tlbi_lo + 1u) : 0u;
    }
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_unmap_range(agx_uat_leaf_table_t *leaf,
                                     uint32_t start_4k_index,
                                     uint32_t count_4k,
                                     agx_uat_packer_diag_t *diag) {
    agx_diag_reset(diag);
    if (leaf == NULL || leaf->profile == NULL || count_4k == 0u) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_INVALID_ARG;
        }
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (start_4k_index >= AGX_WDDM_LOGICAL_LEAF_ENTRIES ||
        count_4k > AGX_WDDM_LOGICAL_LEAF_ENTRIES - start_4k_index) {
        if (diag != NULL) {
            diag->status = AGX_UAT_ERR_OUT_OF_RANGE;
        }
        return AGX_UAT_ERR_OUT_OF_RANGE;
    }

    const uint32_t end_4k = start_4k_index + count_4k;
    const uint32_t first_group = start_4k_index / AGX_SUBPAGES_PER_UAT_PAGE;
    const uint32_t last_group  = (end_4k - 1u) / AGX_SUBPAGES_PER_UAT_PAGE;

    for (uint32_t i = start_4k_index; i < end_4k; ++i) {
        leaf->logical[i].phys_addr  = 0ULL;
        leaf->logical[i].segment_id = 0u;
        leaf->logical[i].flags      = 0u;
    }

    uint32_t invalidated = 0u;
    bool tlbi = false;
    uint32_t tlbi_lo = AGX_UAT_LEAF_ENTRIES;
    uint32_t tlbi_hi = 0u;

    agx_uat_demote_l2_block_if_active(leaf, &tlbi, &tlbi_lo, &tlbi_hi);

    for (uint32_t g = first_group; g <= last_group; ++g) {
        agx_uat_break_2mb_contig_for_group(leaf, g, &tlbi, &tlbi_lo, &tlbi_hi);
        if ((leaf->native_ptes[g] & AGX_UAT_PTE_VALID) != 0ULL) {
            leaf->native_ptes[g] = 0ULL;
            agx_dirty_set(leaf, g);
            --leaf->mapped_uat_count;
            ++invalidated;
            tlbi = true;
            if (g < tlbi_lo) {
                tlbi_lo = g;
            }
            if (g > tlbi_hi) {
                tlbi_hi = g;
            }
        }
    }

    ++leaf->generation;

    if (diag != NULL) {
        diag->status                  = AGX_UAT_OK;
        diag->uat_entries_written     = invalidated;
        diag->uat_entries_invalidated = invalidated;
        diag->needs_tlbi              = tlbi;
        diag->tlbi_first_group        = tlbi ? tlbi_lo : 0u;
        diag->tlbi_group_count        = tlbi ? (tlbi_hi - tlbi_lo + 1u) : 0u;
    }
    return AGX_UAT_OK;
}

bool agx_uat_leaf_resolve_va(const agx_uat_leaf_table_t *leaf,
                             uint64_t gpu_va,
                             uint64_t *out_phys_addr,
                             uint64_t *out_native_pte) {
    if (leaf == NULL || gpu_va < leaf->base_gpu_va) {
        return false;
    }
    const uint64_t offset = gpu_va - leaf->base_gpu_va;
    if (offset >= AGX_UAT_LEAF_SPAN_BYTES) {
        return false;
    }
    if (leaf->l2_block_active && (leaf->l2_block_pte & AGX_UAT_PTE_VALID) != 0ULL) {
        const uint64_t pa_mask = (agx_pa_limit(leaf->profile) - 1ULL) &
                                 ~(AGX_UAT_BLOCK_32MB_SIZE - 1ULL);
        const uint64_t pa_base = leaf->l2_block_pte & pa_mask;
        if (out_phys_addr != NULL) {
            *out_phys_addr = pa_base + offset;
        }
        if (out_native_pte != NULL) {
            *out_native_pte = leaf->l2_block_pte;
        }
        return true;
    }
    const uint32_t group = (uint32_t)(offset >> AGX_UAT_PAGE_SHIFT);
    const uint64_t pte = leaf->native_ptes[group];
    if ((pte & AGX_UAT_PTE_VALID) == 0ULL) {
        return false;
    }
    const uint64_t pa_mask = (agx_pa_limit(leaf->profile) - 1ULL) &
                             ~(AGX_UAT_PAGE_SIZE - 1ULL);
    const uint64_t pa_base = pte & pa_mask;
    if (out_phys_addr != NULL) {
        *out_phys_addr = pa_base + (offset & (AGX_UAT_PAGE_SIZE - 1ULL));
    }
    if (out_native_pte != NULL) {
        *out_native_pte = pte;
    }
    return true;
}

uint32_t agx_uat_leaf_consume_dirty(agx_uat_leaf_table_t *leaf,
                                    uint32_t *out_group_indices,
                                    uint32_t max_indices) {
    if (leaf == NULL) {
        return 0u;
    }
    uint32_t count = 0u;
    for (uint32_t w = 0u; w < AGX_UAT_DIRTY_WORDS; ++w) {
        uint64_t word = leaf->dirty_bitmap[w];
        if (word == 0ULL) {
            continue;
        }
        uint64_t remaining = word;
        for (uint32_t bit = 0u; bit < 64u && word != 0ULL; ++bit) {
            const uint64_t mask = 1ULL << bit;
            if ((word & mask) != 0ULL) {
                if (out_group_indices != NULL && count < max_indices) {
                    out_group_indices[count] = (w << 6) | bit;
                    remaining &= ~mask;
                    ++count;
                } else if (out_group_indices == NULL) {
                    remaining &= ~mask;
                    ++count;
                } else {
                    leaf->dirty_bitmap[w] = remaining;
                    return count;
                }
                word &= ~mask;
            }
        }
        leaf->dirty_bitmap[w] = remaining;
    }
    return count;
}

/* ==========================================================================
 * Multi-Context ASID/TTBR Manager (64 Contexts)
 * ========================================================================== */

agx_uat_status_t agx_uat_ctx_mgr_init(agx_uat_context_mgr_t *mgr,
                                      const agx_hw_profile_t *profile,
                                      const agx_vmid_policy_t *vmid_policy) {
    if (mgr == NULL || profile == NULL || vmid_policy == NULL) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    agx_vmid_diag_t vdiag;
    if (!agx_vmid_policy_validate(vmid_policy, &vdiag)) {
        return AGX_UAT_ERR_VMID_POLICY_VIOLATION;
    }

    agx_zero_bytes(mgr, sizeof(*mgr));
    mgr->profile           = profile;
    mgr->vmid_policy       = *vmid_policy;
    mgr->vmid_policy_valid = true;
    for (uint32_t i = 0u; i < AGX_UAT_MAX_CONTEXTS; ++i) {
        mgr->slots[i].context_id = i;
    }
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_ctx_bind_firmware(agx_uat_context_mgr_t *mgr,
                                           uint64_t ttbr0_pa,
                                           uint64_t ttbr1_pa) {
    if (mgr == NULL || mgr->profile == NULL || !mgr->vmid_policy_valid) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    uint64_t t0 = 0ULL;
    uint64_t t1 = 0ULL;
    agx_uat_status_t st = agx_uat_encode_ttbr(
        mgr->profile, AGX_UAT_FIRMWARE_CONTEXT, ttbr0_pa, &t0);
    if (st != AGX_UAT_OK) {
        return st;
    }
    st = agx_uat_encode_ttbr(
        mgr->profile, AGX_UAT_FIRMWARE_CONTEXT, ttbr1_pa, &t1);
    if (st != AGX_UAT_OK) {
        return st;
    }

    agx_uat_context_slot_t *slot = &mgr->slots[AGX_UAT_FIRMWARE_CONTEXT];
    slot->active        = true;
    slot->owner_pid     = 0ULL;
    slot->ttbr0_pa      = ttbr0_pa;
    slot->ttbr1_pa      = ttbr1_pa;
    slot->ttbr0_encoded = t0;
    slot->ttbr1_encoded = t1;
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_ctx_alloc(agx_uat_context_mgr_t *mgr,
                                   uint64_t owner_pid,
                                   uint64_t ttbr0_pa,
                                   uint64_t ttbr1_pa,
                                   uint32_t *out_context_id) {
    if (mgr == NULL || mgr->profile == NULL || !mgr->vmid_policy_valid ||
        out_context_id == NULL) {
        return AGX_UAT_ERR_INVALID_ARG;
    }

    /* User contexts span 1..63 (0 is reserved for firmware) */
    uint32_t chosen = AGX_UAT_MAX_CONTEXTS;
    for (uint32_t i = AGX_UAT_USER_CONTEXT_MIN; i < mgr->profile->uat_context_count; ++i) {
        if (!mgr->slots[i].active) {
            chosen = i;
            break;
        }
    }
    if (chosen == AGX_UAT_MAX_CONTEXTS) {
        return AGX_UAT_ERR_CONTEXT_EXHAUSTED;
    }

    uint64_t t0 = 0ULL;
    uint64_t t1 = 0ULL;
    agx_uat_status_t st = agx_uat_encode_ttbr(mgr->profile, chosen, ttbr0_pa, &t0);
    if (st != AGX_UAT_OK) {
        return st;
    }
    st = agx_uat_encode_ttbr(mgr->profile, chosen, ttbr1_pa, &t1);
    if (st != AGX_UAT_OK) {
        return st;
    }

    agx_uat_context_slot_t *slot = &mgr->slots[chosen];
    slot->active        = true;
    slot->owner_pid     = owner_pid;
    slot->ttbr0_pa      = ttbr0_pa;
    slot->ttbr1_pa      = ttbr1_pa;
    slot->ttbr0_encoded = t0;
    slot->ttbr1_encoded = t1;
    slot->pending_tlbi  = true;
    ++mgr->active_user_contexts;

    *out_context_id = chosen;
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_ctx_release(agx_uat_context_mgr_t *mgr,
                                     uint32_t context_id) {
    if (mgr == NULL || mgr->profile == NULL || !mgr->vmid_policy_valid) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    if (context_id == AGX_UAT_FIRMWARE_CONTEXT ||
        context_id >= mgr->profile->uat_context_count) {
        return AGX_UAT_ERR_CONTEXT_INVALID;
    }
    agx_uat_context_slot_t *slot = &mgr->slots[context_id];
    if (!slot->active) {
        return AGX_UAT_ERR_CONTEXT_INVALID;
    }

    slot->active            = false;
    slot->owner_pid         = 0ULL;
    slot->ttbr0_pa          = 0ULL;
    slot->ttbr1_pa          = 0ULL;
    slot->ttbr0_encoded     = 0ULL;
    slot->ttbr1_encoded     = 0ULL;
    slot->last_tlbi_operand = agx_vmid_encode_tlbi_aside1os((uint16_t)context_id);
    slot->pending_tlbi      = false;
    ++slot->tlbi_epoch;
    ++mgr->total_tlbi_flushes;
    --mgr->active_user_contexts;
    return AGX_UAT_OK;
}

agx_uat_status_t agx_uat_ctx_flush_asid(agx_uat_context_mgr_t *mgr,
                                        uint32_t context_id,
                                        uint64_t *out_tlbi_operand) {
    if (mgr == NULL || mgr->profile == NULL) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    agx_vmid_diag_t vdiag;
    if (!mgr->vmid_policy_valid ||
        !agx_vmid_policy_validate(&mgr->vmid_policy, &vdiag)) {
        return AGX_UAT_ERR_VMID_POLICY_VIOLATION;
    }
    if (context_id >= mgr->profile->uat_context_count) {
        return AGX_UAT_ERR_CONTEXT_INVALID;
    }

    agx_uat_context_slot_t *slot = &mgr->slots[context_id];
    const uint64_t operand = agx_vmid_encode_tlbi_aside1os((uint16_t)context_id);
    slot->last_tlbi_operand = operand;
    slot->pending_tlbi      = false;
    ++slot->tlbi_epoch;
    ++mgr->total_tlbi_flushes;
    if (out_tlbi_operand != NULL) {
        *out_tlbi_operand = operand;
    }
    return AGX_UAT_OK;
}

const agx_uat_context_slot_t *agx_uat_ctx_get(const agx_uat_context_mgr_t *mgr,
                                              uint32_t context_id) {
    if (mgr == NULL || context_id >= AGX_UAT_MAX_CONTEXTS) {
        return NULL;
    }
    return &mgr->slots[context_id];
}

/* ==========================================================================
 * Batched TLBI Coalescer (1 TLBI ASIDE1OS per Dirty ASID per Batch)
 * ========================================================================== */

void agx_uat_tlbi_batch_begin(agx_uat_tlbi_batch_t *batch) {
    if (batch != NULL) {
        agx_zero_bytes(batch, sizeof(*batch));
    }
}

bool agx_uat_tlbi_batch_mark(agx_uat_tlbi_batch_t *batch, uint32_t context_id) {
    if (batch == NULL || context_id >= AGX_UAT_MAX_CONTEXTS) {
        return false;
    }
    batch->dirty_asid_mask |= (1ULL << context_id);
    batch->mark_calls++;
    return true;
}

agx_uat_status_t agx_uat_tlbi_batch_commit(agx_uat_context_mgr_t *mgr,
                                           agx_uat_tlbi_batch_t *batch,
                                           uint32_t *out_asids,
                                           uint64_t *out_tlbi_operands,
                                           uint32_t max_out,
                                           uint32_t *out_flushed_count) {
    if (out_flushed_count != NULL) {
        *out_flushed_count = 0u;
    }
    if (mgr == NULL || batch == NULL) {
        return AGX_UAT_ERR_INVALID_ARG;
    }
    agx_vmid_diag_t vdiag;
    if (!mgr->vmid_policy_valid ||
        !agx_vmid_policy_validate(&mgr->vmid_policy, &vdiag)) {
        return AGX_UAT_ERR_VMID_POLICY_VIOLATION;
    }

    uint32_t flushed = 0u;
    uint64_t mask = batch->dirty_asid_mask;
    for (uint32_t cid = 0u; cid < AGX_UAT_MAX_CONTEXTS && mask != 0ULL; ++cid) {
        const uint64_t bit = 1ULL << cid;
        if ((mask & bit) != 0ULL) {
            uint64_t operand = 0ULL;
            agx_uat_status_t st = agx_uat_ctx_flush_asid(mgr, cid, &operand);
            if (st != AGX_UAT_OK) {
                return st;
            }
            if (out_asids != NULL && flushed < max_out) {
                out_asids[flushed] = cid;
            }
            if (out_tlbi_operands != NULL && flushed < max_out) {
                out_tlbi_operands[flushed] = operand;
            }
            ++flushed;
            mask &= ~bit;
        }
    }

    batch->dirty_asid_mask      = 0ULL;
    batch->unique_asids_flushed = flushed;
    batch->flushes_coalesced    = (batch->mark_calls >= flushed)
                                      ? (batch->mark_calls - flushed)
                                      : 0u;

    if (out_flushed_count != NULL) {
        *out_flushed_count = flushed;
    }
    return AGX_UAT_OK;
}
