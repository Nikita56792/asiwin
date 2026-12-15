/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * AsiWin Wave 13 — Apple M4 FEAT_NV2 Nested Shadow Stage-2 MMU (S2_L0_L2)
 *
 * Freestanding EL2 C11 implementation:
 *   - Integer-only (zero FPU/FP types)
 *   - Zero dynamic heap allocation (fixed pools only)
 *   - Zero libc string dependencies
 */

#include "hv_win_nv2_s2.h"

/* ============================================================================
 * Freestanding Memory Helpers (no libc dependency)
 * ============================================================================ */

static void nv2_s2_zero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < len; i++) {
        p[i] = 0u;
    }
}

/* ============================================================================
 * Stage-2 Descriptor Encoding / Decoding Helpers
 * ============================================================================ */

uint8_t nv2_s2_decode_desc_perm(uint64_t desc)
{
    if ((desc & NV2_S2_DESC_VALID) == 0ULL) {
        return NV2_PERM_NONE;
    }

    uint8_t perm = NV2_PERM_NONE;
    uint64_t s2ap = (desc & NV2_S2_S2AP_MASK) >> NV2_S2_S2AP_SHIFT;
    if ((s2ap & 1ULL) != 0ULL) {
        perm |= NV2_PERM_R;
    }
    if ((s2ap & 2ULL) != 0ULL) {
        perm |= NV2_PERM_W;
    }

    /* ARMv8 Stage-2 XN[1:0] at bits [54:53] (with FEAT_XNX semantics):
     *   0b00: EL1 & EL0 executable
     *   0b01: EL0 executable only
     *   0b10: neither EL1 nor EL0 executable
     *   0b11: EL1 executable only
     */
    uint64_t xn = (desc & NV2_S2_XN_MASK) >> NV2_S2_XN_SHIFT;
    if (xn == 0ULL) {
        perm |= (NV2_PERM_PX | NV2_PERM_UX);
    } else if (xn == 1ULL) {
        perm |= NV2_PERM_UX;
    } else if (xn == 3ULL) {
        perm |= NV2_PERM_PX;
    }

    return perm;
}

uint64_t nv2_s2_encode_hw_pte(uint64_t host_pa_16k, uint8_t perm, uint8_t memattr)
{
    if (perm == NV2_PERM_NONE) {
        return 0ULL;
    }

    uint64_t desc = (host_pa_16k & NV2_S2_OA_MASK_16K & NV2_M4_PA_MASK) |
                    NV2_S2_DESC_TYPE_PAGE |
                    NV2_S2_AF |
                    NV2_S2_SH_INNER |
                    (((uint64_t)(memattr & 0xFu)) << NV2_S2_MEMATTR_SHIFT);

    uint64_t s2ap = 0ULL;
    if ((perm & NV2_PERM_R) != 0u) {
        s2ap |= 1ULL;
    }
    if ((perm & NV2_PERM_W) != 0u) {
        s2ap |= 2ULL;
    }
    desc |= (s2ap << NV2_S2_S2AP_SHIFT);

    bool px = (perm & NV2_PERM_PX) != 0u;
    bool ux = (perm & NV2_PERM_UX) != 0u;
    uint64_t xn = 2ULL; /* no-exec */
    if (px && ux) {
        xn = 0ULL;
    } else if (ux && !px) {
        xn = 1ULL;
    } else if (px && !ux) {
        xn = 3ULL;
    }
    desc |= (xn << NV2_S2_XN_SHIFT);

    return desc;
}

static bool nv2_perm_allows(uint8_t perm, enum nv2_access_kind access)
{
    switch (access) {
    case NV2_ACCESS_READ:
        return (perm & NV2_PERM_R) != 0u;
    case NV2_ACCESS_WRITE:
        return (perm & NV2_PERM_W) != 0u;
    case NV2_ACCESS_EXEC_EL1:
        return (perm & NV2_PERM_PX) != 0u;
    case NV2_ACCESS_EXEC_EL0:
        return (perm & NV2_PERM_UX) != 0u;
    default:
        return false;
    }
}

/* ============================================================================
 * Bracketed Hardware Stage-2 TLBI Helpers (always restore active VTTBR_EL2!)
 * ============================================================================ */

static void nv2_s2_emit_tlbi_ipas2_for_root(struct nv2_s2_context *s2,
                                            const struct nv2_s2_root *root,
                                            uint64_t l2_ipa_16k)
{
    if (!s2->ops_set || s2->ops.hw_tlbi_ipas2e1is == NULL) {
        return;
    }
    uint64_t saved = (s2->ops.hw_read_vttbr != NULL)
                         ? s2->ops.hw_read_vttbr(s2->ops.ctx)
                         : s2->active_vttbr_el2;
    bool switched = (saved != root->shadow_vttbr) && (s2->ops.hw_write_vttbr != NULL);
    if (switched) {
        s2->ops.hw_write_vttbr(s2->ops.ctx, root->shadow_vttbr);
    }
    s2->ops.hw_tlbi_ipas2e1is(s2->ops.ctx, l2_ipa_16k & NV2_HOST_PAGE_MASK);
    if (switched) {
        s2->ops.hw_write_vttbr(s2->ops.ctx, saved);
    }
}

static void nv2_s2_emit_tlbi_vmalls12_for_root(struct nv2_s2_context *s2,
                                               const struct nv2_s2_root *root)
{
    if (!s2->ops_set || s2->ops.hw_tlbi_vmalls12e1is == NULL) {
        return;
    }
    uint64_t saved = (s2->ops.hw_read_vttbr != NULL)
                         ? s2->ops.hw_read_vttbr(s2->ops.ctx)
                         : s2->active_vttbr_el2;
    bool switched = (saved != root->shadow_vttbr) && (s2->ops.hw_write_vttbr != NULL);
    if (switched) {
        s2->ops.hw_write_vttbr(s2->ops.ctx, root->shadow_vttbr);
    }
    s2->ops.hw_tlbi_vmalls12e1is(s2->ops.ctx);
    if (switched) {
        s2->ops.hw_write_vttbr(s2->ops.ctx, saved);
    }
}

/* ============================================================================
 * Initialization & L0 Hard Security Exclusions
 * ============================================================================ */

void nv2_s2_init(struct nv2_s2_context *s2, const struct nv2_s2_hw_ops *ops,
                 uint64_t l1_root_pa, uint64_t uat_root_pa)
{
    if (s2 == NULL) {
        return;
    }

    nv2_s2_zero(s2, sizeof(*s2));

    if (ops != NULL) {
        s2->ops = *ops;
        s2->ops_set = true;
    }

    s2->l1_vttbr_el2 = nv2_vttbr_encode(l1_root_pa & NV2_HOST_PAGE_MASK, NV2_VMID_L1_GUEST);
    s2->active_vttbr_el2 = s2->l1_vttbr_el2;
    s2->uat_root_pa = uat_root_pa & NV2_HOST_PAGE_MASK;

    /* Pre-assign disjoint hardware VMIDs strictly in [2..63] and 16 KiB shadow roots */
    for (uint32_t i = 0; i < NV2_L2_VMID_SLOTS; i++) {
        uint16_t vmid = (uint16_t)(NV2_VMID_L2_MIN + i);
        uint64_t root_pa = NV2_S2_SHADOW_ROOT_PA_BASE + ((uint64_t)i * NV2_HOST_PAGE_SIZE);
        s2->roots[i].hw_vmid = vmid;
        s2->roots[i].shadow_root_pa = root_pa;
        s2->roots[i].shadow_vttbr = nv2_vttbr_encode(root_pa, vmid);
        s2->roots[i].valid = false;
        s2->roots[i].pinned = false;
    }
}

int nv2_s2_add_exclusion(struct nv2_s2_context *s2, uint64_t host_pa_start,
                         uint64_t host_pa_end, enum nv2_excl_kind kind)
{
    if (s2 == NULL || host_pa_end <= host_pa_start || kind == NV2_EXCL_NONE) {
        return -1;
    }
    if (s2->num_exclusions >= NV2_S2_MAX_EXCLUSIONS) {
        return -2;
    }

    struct nv2_s2_exclusion *ex = &s2->exclusions[s2->num_exclusions++];
    ex->host_pa_start = host_pa_start;
    ex->host_pa_end = host_pa_end;
    ex->kind = kind;
    ex->active = true;
    return 0;
}

bool nv2_s2_is_host_pa_excluded(const struct nv2_s2_context *s2,
                                uint64_t host_pa, uint64_t size)
{
    if (s2 == NULL || size == 0ULL) {
        return true; /* Fail-closed */
    }
    /* Reject wrap-around ranges */
    if (host_pa > (UINT64_MAX - size)) {
        return true;
    }
    uint64_t range_end = host_pa + size;

    /* Also enforce 42-bit Apple M4 PA ceiling */
    if ((range_end - 1ULL) > NV2_M4_PA_MASK) {
        return true;
    }

    for (uint32_t i = 0; i < s2->num_exclusions; i++) {
        const struct nv2_s2_exclusion *ex = &s2->exclusions[i];
        if (!ex->active) {
            continue;
        }
        /* Half-open interval overlap: [host_pa, range_end) intersects [start, end) */
        if (host_pa < ex->host_pa_end && range_end > ex->host_pa_start) {
            return true;
        }
    }

    return false;
}

/* ============================================================================
 * Fixed-Pool Shadow Root Allocator (Strictly VMID 2..63 LRU)
 * ============================================================================ */

static void nv2_s2_purge_root_ptes(struct nv2_s2_context *s2, uint16_t slot)
{
    struct nv2_s2_root *root = &s2->roots[slot];
    for (uint32_t i = 0; i < NV2_S2_SHADOW_PTE_POOL_CAP; i++) {
        if (s2->pte_pool[i].in_use && s2->pte_pool[i].root_slot == slot) {
            if (s2->ops_set && s2->ops.hw_install_s2_pte != NULL) {
                s2->ops.hw_install_s2_pte(s2->ops.ctx, root->hw_vmid,
                                          s2->pte_pool[i].l2_ipa_16k, 0ULL);
            }
            nv2_s2_zero(&s2->pte_pool[i], sizeof(s2->pte_pool[i]));
        }
    }
    root->mapped_entries = 0u;
}

struct nv2_s2_root *nv2_s2_find_root(struct nv2_s2_context *s2, uint64_t l1_vttbr)
{
    if (s2 == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < NV2_L2_VMID_SLOTS; i++) {
        if (s2->roots[i].valid && s2->roots[i].l1_vttbr == l1_vttbr) {
            return &s2->roots[i];
        }
    }
    return NULL;
}

struct nv2_s2_root *nv2_s2_get_or_alloc_root(struct nv2_s2_context *s2,
                                             uint64_t l1_vttbr,
                                             uint64_t l1_vtcr)
{
    if (s2 == NULL) {
        return NULL;
    }

    s2->lru_clock++;

    /* 1. Fast path: hit in existing VMID 2..63 slot */
    struct nv2_s2_root *existing = nv2_s2_find_root(s2, l1_vttbr);
    if (existing != NULL) {
        existing->l1_vtcr = l1_vtcr;
        existing->last_used_seq = s2->lru_clock;
        s2->stats.vmid_lru_hits++;
        return existing;
    }

    /* 2. Free slot scan */
    int32_t free_idx = -1;
    int32_t lru_idx = -1;
    uint64_t oldest_seq = UINT64_MAX;

    for (uint32_t i = 0; i < NV2_L2_VMID_SLOTS; i++) {
        if (!s2->roots[i].valid) {
            free_idx = (int32_t)i;
            break;
        }
        if (!s2->roots[i].pinned && s2->roots[i].last_used_seq < oldest_seq) {
            oldest_seq = s2->roots[i].last_used_seq;
            lru_idx = (int32_t)i;
        }
    }

    uint16_t chosen = 0u;
    if (free_idx >= 0) {
        chosen = (uint16_t)free_idx;
        s2->active_l2_roots++;
    } else if (lru_idx >= 0) {
        chosen = (uint16_t)lru_idx;
        /* Flush evicted L2 VM's shadow entries and hardware TLB before VMID reuse */
        nv2_s2_purge_root_ptes(s2, chosen);
        nv2_s2_emit_tlbi_vmalls12_for_root(s2, &s2->roots[chosen]);
        s2->stats.vmid_evictions++;
    } else {
        return NULL; /* All 62 slots pinned */
    }

    struct nv2_s2_root *root = &s2->roots[chosen];
    /* Belt-and-suspenders VMID invariant enforcement */
    if (!nv2_vmid_is_valid_l2(root->hw_vmid)) {
        return NULL;
    }

    root->valid = true;
    root->l1_vttbr = l1_vttbr;
    root->l1_vtcr = l1_vtcr;
    root->last_used_seq = s2->lru_clock;
    root->generation++;
    root->mapped_entries = 0u;
    s2->stats.vmid_allocations++;

    return root;
}

/* ============================================================================
 * L1 4 KiB Stage-2 Table Walker (L2-IPA -> L1-IPA)
 * ============================================================================ */

static bool nv2_s2_safe_read_l1_desc(const struct nv2_s2_context *s2,
                                     uint64_t l1_ipa, uint64_t *out_desc)
{
    if (s2 == NULL || !s2->ops_set || s2->ops.read_l1_ipa_u64 == NULL) {
        return false;
    }
    if ((l1_ipa & 7ULL) != 0ULL) {
        return false;
    }
    /* Defense-in-depth: if resolve_l0_s2 is wired, ensure L1's own page-table page
     * is resident in L0 S2 and NEVER points into an L0-excluded host region! */
    if (s2->ops.resolve_l0_s2 != NULL) {
        uint64_t host_pa_16k = 0ULL;
        uint8_t l0_perm = NV2_PERM_NONE;
        if (!s2->ops.resolve_l0_s2(s2->ops.ctx, l1_ipa & NV2_HOST_PAGE_MASK,
                                   &host_pa_16k, &l0_perm)) {
            return false;
        }
        if ((l0_perm & NV2_PERM_R) == 0u) {
            return false;
        }
        if (nv2_s2_is_host_pa_excluded(s2, host_pa_16k, NV2_HOST_PAGE_SIZE)) {
            return false;
        }
    }
    return s2->ops.read_l1_ipa_u64(s2->ops.ctx, l1_ipa, out_desc);
}

void nv2_s2_walk_l1(const struct nv2_s2_context *s2,
                    uint64_t l1_vttbr, uint64_t l1_vtcr,
                    uint64_t l2_ipa, struct nv2_l1_walk_result *out)
{
    if (out == NULL) {
        return;
    }
    nv2_s2_zero(out, sizeof(*out));

    if (s2 == NULL) {
        return;
    }

    /* Validate 4 KiB granule (TG0 == 0b00, standard for Windows hvax64.exe) */
    uint64_t tg0 = l1_vtcr & NV2_VTCR_TG0_MASK;
    if (tg0 != NV2_VTCR_TG0_4K) {
        out->out_of_range = true;
        return;
    }

    uint32_t t0sz = (uint32_t)(l1_vtcr & NV2_VTCR_T0SZ_MASK);
    if (t0sz < 16u || t0sz > 39u) {
        out->out_of_range = true;
        return;
    }
    uint32_t ia_bits = 64u - t0sz;
    if (ia_bits < 64u && (l2_ipa >> ia_bits) != 0ULL) {
        out->out_of_range = true;
        return;
    }

    /* Decode starting level from SL0 (for 4 KiB granule):
     *   SL0 = 0b00 -> start at Level 2
     *   SL0 = 0b01 -> start at Level 1
     *   SL0 = 0b10 -> start at Level 0
     */
    uint32_t sl0 = (uint32_t)((l1_vtcr & NV2_VTCR_SL0_MASK) >> NV2_VTCR_SL0_SHIFT);
    uint32_t start_level;
    if (sl0 == 0u) {
        start_level = 2u;
    } else if (sl0 == 1u) {
        start_level = 1u;
    } else if (sl0 == 2u) {
        start_level = 0u;
    } else {
        out->out_of_range = true;
        return;
    }

    uint64_t table_ipa = nv2_vttbr_extract_baddr(l1_vttbr) & NV2_GUEST_PAGE_MASK;
    if (table_ipa == 0ULL) {
        out->level = (uint8_t)start_level;
        return;
    }

    for (uint32_t level = start_level; level <= 3u; level++) {
        out->level = (uint8_t)level;
        uint32_t shift = 12u + (3u - level) * 9u; /* L0:39, L1:30, L2:21, L3:12 */
        uint64_t idx = (l2_ipa >> shift) & 0x1FFULL;
        uint64_t desc_addr = table_ipa + (idx * 8ULL);
        uint64_t desc = 0ULL;

        if (!nv2_s2_safe_read_l1_desc(s2, desc_addr, &desc)) {
            return;
        }

        uint64_t dtype = desc & NV2_S2_DESC_TYPE_MASK;
        if ((dtype & NV2_S2_DESC_VALID) == 0ULL) {
            return; /* Translation fault at this level */
        }

        if (level < 3u) {
            if (dtype == NV2_S2_DESC_TYPE_TABLE) {
                table_ipa = desc & NV2_S2_OA_MASK_4K;
                continue;
            }
            if (dtype == NV2_S2_DESC_TYPE_BLOCK && (level == 1u || level == 2u)) {
                if ((desc & NV2_S2_AF) == 0ULL) {
                    out->access_flag_fault = true;
                    return;
                }
                uint64_t block_size = 1ULL << shift;
                uint64_t block_mask = ~(block_size - 1ULL);
                uint64_t oa_base = desc & NV2_S2_OA_MASK_4K & block_mask;
                uint64_t within = (l2_ipa & (block_size - 1ULL)) & NV2_GUEST_PAGE_MASK;
                out->valid = true;
                out->l1_ipa_4k = oa_base | within;
                out->perm = nv2_s2_decode_desc_perm(desc);
                out->memattr = (uint8_t)((desc & NV2_S2_MEMATTR_MASK) >> NV2_S2_MEMATTR_SHIFT);
                return;
            }
            return; /* Invalid block at level 0 */
        }

        /* Level 3: must be page descriptor (0b11) */
        if (dtype != NV2_S2_DESC_TYPE_PAGE) {
            return;
        }
        if ((desc & NV2_S2_AF) == 0ULL) {
            out->access_flag_fault = true;
            return;
        }
        out->valid = true;
        out->l1_ipa_4k = desc & NV2_S2_OA_MASK_4K;
        out->perm = nv2_s2_decode_desc_perm(desc);
        out->memattr = (uint8_t)((desc & NV2_S2_MEMATTR_MASK) >> NV2_S2_MEMATTR_SHIFT);
        return;
    }
}

/* ============================================================================
 * Fixed-Pool Shadow 16 KiB PTE Lookup / Allocation
 * ============================================================================ */

static struct nv2_shadow_pte *nv2_s2_find_pte_mut(struct nv2_s2_context *s2,
                                                  uint16_t root_slot,
                                                  uint64_t l2_ipa_16k)
{
    uint64_t key = l2_ipa_16k & NV2_HOST_PAGE_MASK;
    for (uint32_t i = 0; i < NV2_S2_SHADOW_PTE_POOL_CAP; i++) {
        if (s2->pte_pool[i].in_use &&
            s2->pte_pool[i].root_slot == root_slot &&
            s2->pte_pool[i].l2_ipa_16k == key) {
            return &s2->pte_pool[i];
        }
    }
    return NULL;
}

static struct nv2_shadow_pte *nv2_s2_alloc_pte(struct nv2_s2_context *s2,
                                               uint16_t root_slot,
                                               uint64_t l2_ipa_16k)
{
    struct nv2_shadow_pte *existing = nv2_s2_find_pte_mut(s2, root_slot, l2_ipa_16k);
    if (existing != NULL) {
        return existing;
    }

    int32_t free_idx = -1;
    int32_t lru_idx = -1;
    uint64_t oldest_seq = UINT64_MAX;

    for (uint32_t i = 0; i < NV2_S2_SHADOW_PTE_POOL_CAP; i++) {
        if (!s2->pte_pool[i].in_use) {
            free_idx = (int32_t)i;
            break;
        }
        if (s2->pte_pool[i].last_used_seq < oldest_seq) {
            oldest_seq = s2->pte_pool[i].last_used_seq;
            lru_idx = (int32_t)i;
        }
    }

    uint32_t idx;
    if (free_idx >= 0) {
        idx = (uint32_t)free_idx;
    } else if (lru_idx >= 0) {
        idx = (uint32_t)lru_idx;
        struct nv2_shadow_pte *victim = &s2->pte_pool[idx];
        struct nv2_s2_root *vroot = &s2->roots[victim->root_slot];
        if (s2->ops_set && s2->ops.hw_install_s2_pte != NULL) {
            s2->ops.hw_install_s2_pte(s2->ops.ctx, vroot->hw_vmid,
                                      victim->l2_ipa_16k, 0ULL);
        }
        nv2_s2_emit_tlbi_ipas2_for_root(s2, vroot, victim->l2_ipa_16k);
        if (vroot->mapped_entries > 0u) {
            vroot->mapped_entries--;
        }
        s2->stats.pte_pool_evictions++;
    } else {
        return NULL;
    }

    struct nv2_shadow_pte *pte = &s2->pte_pool[idx];
    nv2_s2_zero(pte, sizeof(*pte));
    pte->in_use = true;
    pte->root_slot = root_slot;
    pte->l2_ipa_16k = l2_ipa_16k & NV2_HOST_PAGE_MASK;
    s2->roots[root_slot].mapped_entries++;
    return pte;
}

const struct nv2_shadow_pte *nv2_s2_lookup_pte(const struct nv2_s2_context *s2,
                                               uint64_t l1_vttbr,
                                               uint64_t l2_ipa_16k)
{
    if (s2 == NULL) {
        return NULL;
    }
    uint64_t key = l2_ipa_16k & NV2_HOST_PAGE_MASK;
    for (uint32_t slot = 0; slot < NV2_L2_VMID_SLOTS; slot++) {
        if (s2->roots[slot].valid && s2->roots[slot].l1_vttbr == l1_vttbr) {
            for (uint32_t i = 0; i < NV2_S2_SHADOW_PTE_POOL_CAP; i++) {
                if (s2->pte_pool[i].in_use &&
                    s2->pte_pool[i].root_slot == (uint16_t)slot &&
                    s2->pte_pool[i].l2_ipa_16k == key) {
                    return &s2->pte_pool[i];
                }
            }
            return NULL;
        }
    }
    return NULL;
}

/* ============================================================================
 * L2 Stage-2 Fault Composer (4 KiB L1 -> 16 KiB HW + W^X Split + L0 Exclusions)
 * ============================================================================ */

void nv2_s2_handle_fault(struct nv2_s2_context *s2,
                         uint64_t l1_vttbr, uint64_t l1_vtcr,
                         bool l1_s2_enabled,
                         uint64_t fault_l2_ipa,
                         enum nv2_access_kind access,
                         struct nv2_s2_fault_result *out)
{
    if (out == NULL) {
        return;
    }
    nv2_s2_zero(out, sizeof(*out));
    out->fault_l2_ipa = fault_l2_ipa;

    if (s2 == NULL || !s2->ops_set || s2->ops.resolve_l0_s2 == NULL) {
        out->action = NV2_S2_FAULT_L0_BLOCKED;
        return;
    }

    s2->stats.l2_faults_total++;

    struct nv2_s2_root *root = nv2_s2_get_or_alloc_root(s2, l1_vttbr, l1_vtcr);
    if (root == NULL) {
        out->action = NV2_S2_FAULT_NO_MEMORY;
        return;
    }
    uint16_t root_slot = (uint16_t)(root - &s2->roots[0]);
    out->hw_vmid = root->hw_vmid;

    uint64_t l2_ipa_16k = fault_l2_ipa & NV2_HOST_PAGE_MASK;
    uint8_t sub_idx = (uint8_t)((fault_l2_ipa >> NV2_GUEST_PAGE_SHIFT) & 3ULL);
    out->sub_index = sub_idx;

    /* Step 1: Resolve the faulting 4 KiB sub-page through L1 S2 (or identity if VM==0) */
    struct nv2_l1_walk_result fault_walk;
    nv2_s2_zero(&fault_walk, sizeof(fault_walk));
    if (l1_s2_enabled) {
        nv2_s2_walk_l1(s2, l1_vttbr, l1_vtcr, fault_l2_ipa, &fault_walk);
        if (fault_walk.out_of_range) {
            out->action = NV2_S2_FAULT_INJECT_L1_ADDR;
            out->synthetic_esr_dfsc = 0x00ULL; /* Address size fault L0 */
            s2->stats.l2_faults_injected_l1++;
            return;
        }
        if (fault_walk.access_flag_fault) {
            out->action = NV2_S2_FAULT_INJECT_L1_TRANS;
            out->synthetic_esr_dfsc = 0x08ULL + fault_walk.level; /* Access flag fault */
            s2->stats.l2_faults_injected_l1++;
            return;
        }
        if (!fault_walk.valid) {
            out->action = NV2_S2_FAULT_INJECT_L1_TRANS;
            out->synthetic_esr_dfsc = 0x04ULL + fault_walk.level; /* Translation fault */
            s2->stats.l2_faults_injected_l1++;
            return;
        }
    } else {
        /* L1 has vHCR_EL2.VM == 0: identity L2-IPA == L1-IPA, still bounded by L0 S2! */
        fault_walk.valid = true;
        fault_walk.level = 3u;
        fault_walk.l1_ipa_4k = fault_l2_ipa & NV2_GUEST_PAGE_MASK;
        fault_walk.perm = NV2_PERM_RWX;
        fault_walk.memattr = 0xFu; /* Normal WB */
    }

    out->fault_l1_ipa = fault_walk.l1_ipa_4k | (fault_l2_ipa & 0xFFFULL);

    /* Step 2: Check L1's own permission on the faulting 4 KiB sub-page FIRST */
    if (!nv2_perm_allows(fault_walk.perm, access)) {
        out->action = NV2_S2_FAULT_INJECT_L1_PERM;
        out->synthetic_esr_dfsc = 0x0CULL + fault_walk.level; /* Permission fault */
        s2->stats.l2_faults_injected_l1++;
        s2->stats.wx_violations_blocked++;
        return;
    }

    /* Step 3: Compose with L0's 16 KiB Stage-2 table AND enforce L0 Hard Exclusions! */
    uint64_t target_host_pa_16k = 0ULL;
    uint8_t fault_l0_perm = NV2_PERM_NONE;
    uint64_t fault_l1_16k = fault_walk.l1_ipa_4k & NV2_HOST_PAGE_MASK;

    if (!s2->ops.resolve_l0_s2(s2->ops.ctx, fault_l1_16k,
                               &target_host_pa_16k, &fault_l0_perm)) {
        out->action = NV2_S2_FAULT_L0_BLOCKED;
        s2->stats.l0_exclusion_blocks++;
        return;
    }
    target_host_pa_16k &= NV2_HOST_PAGE_MASK;

    /* CRITICAL SECURITY INVARIANT: NEVER allow L2 to touch ANY L0-excluded host page */
    if (nv2_s2_is_host_pa_excluded(s2, target_host_pa_16k, NV2_HOST_PAGE_SIZE)) {
        out->action = NV2_S2_FAULT_L0_BLOCKED;
        s2->stats.l0_exclusion_blocks++;
        return;
    }

    uint8_t fault_eff_perm = (uint8_t)(fault_walk.perm & fault_l0_perm);
    if (!nv2_perm_allows(fault_eff_perm, access)) {
        out->action = NV2_S2_FAULT_L0_BLOCKED;
        s2->stats.l0_exclusion_blocks++;
        return;
    }

    /* Verify exact 4 KiB sub-page offset alignment inside the 16 KiB host frame */
    uint8_t fault_l1_sub = (uint8_t)((fault_walk.l1_ipa_4k >> NV2_GUEST_PAGE_SHIFT) & 3ULL);
    if (fault_l1_sub != sub_idx) {
        /* 16 KiB hardware Stage-2 cannot rotate 4 KiB sub-page offset inside a 16 KiB frame */
        out->action = NV2_S2_FAULT_L0_BLOCKED;
        s2->stats.l0_exclusion_blocks++;
        return;
    }

    out->resolved_host_pa = target_host_pa_16k | (fault_l2_ipa & (NV2_HOST_PAGE_SIZE - 1ULL));

    /* Step 4: Inspect all 4 guest 4 KiB sub-pages inside this 16 KiB frame */
    uint8_t sub_perm[NV2_SUBPAGES_PER_HOST_PAGE];
    bool non_contiguous = false;

    for (uint32_t s = 0; s < NV2_SUBPAGES_PER_HOST_PAGE; s++) {
        if (s == (uint32_t)sub_idx) {
            sub_perm[s] = fault_eff_perm;
            continue;
        }
        uint64_t sib_l2_ipa = l2_ipa_16k + ((uint64_t)s * NV2_GUEST_PAGE_SIZE);
        struct nv2_l1_walk_result sib_walk;
        nv2_s2_zero(&sib_walk, sizeof(sib_walk));

        if (l1_s2_enabled) {
            nv2_s2_walk_l1(s2, l1_vttbr, l1_vtcr, sib_l2_ipa, &sib_walk);
        } else {
            sib_walk.valid = true;
            sib_walk.l1_ipa_4k = sib_l2_ipa;
            sib_walk.perm = NV2_PERM_RWX;
        }

        if (!sib_walk.valid) {
            sub_perm[s] = NV2_PERM_NONE;
            continue;
        }

        uint64_t sib_host_pa_16k = 0ULL;
        uint8_t sib_l0_perm = NV2_PERM_NONE;
        if (!s2->ops.resolve_l0_s2(s2->ops.ctx, sib_walk.l1_ipa_4k & NV2_HOST_PAGE_MASK,
                                   &sib_host_pa_16k, &sib_l0_perm)) {
            sub_perm[s] = NV2_PERM_NONE;
            non_contiguous = true;
            continue;
        }
        sib_host_pa_16k &= NV2_HOST_PAGE_MASK;
        uint8_t sib_l1_sub = (uint8_t)((sib_walk.l1_ipa_4k >> NV2_GUEST_PAGE_SHIFT) & 3ULL);
        if (sib_host_pa_16k != target_host_pa_16k ||
            sib_l1_sub != (uint8_t)s ||
            nv2_s2_is_host_pa_excluded(s2, sib_host_pa_16k, NV2_HOST_PAGE_SIZE)) {
            sub_perm[s] = NV2_PERM_NONE;
            non_contiguous = true;
            continue;
        }

        sub_perm[s] = (uint8_t)(sib_walk.perm & sib_l0_perm);
    }

    /* Step 5: Classify uniform vs heterogeneous / W^X split 16 KiB frame */
    bool uniform = (!non_contiguous) &&
                   (sub_perm[0] == sub_perm[1]) &&
                   (sub_perm[1] == sub_perm[2]) &&
                   (sub_perm[2] == sub_perm[3]);

    bool has_any_w = false;
    bool has_any_x = false;
    bool all_readable = true;
    bool all_writable = true;
    bool all_exec_px = true;
    bool all_exec_ux = true;

    for (uint32_t s = 0; s < NV2_SUBPAGES_PER_HOST_PAGE; s++) {
        if ((sub_perm[s] & NV2_PERM_W) != 0u) {
            has_any_w = true;
        } else {
            all_writable = false;
        }
        if ((sub_perm[s] & NV2_PERM_X) != 0u) {
            has_any_x = true;
        }
        if ((sub_perm[s] & NV2_PERM_R) == 0u) {
            all_readable = false;
        }
        if ((sub_perm[s] & NV2_PERM_PX) == 0u) {
            all_exec_px = false;
        }
        if ((sub_perm[s] & NV2_PERM_UX) == 0u) {
            all_exec_ux = false;
        }
    }

    bool wx_split = (!uniform) && has_any_w && has_any_x;

    uint8_t hw_perm = NV2_PERM_NONE;
    enum nv2_subpage_mode mode = NV2_SUBMODE_UNIFORM;
    bool needs_step = false;

    if (uniform) {
        hw_perm = sub_perm[0];
        mode = NV2_SUBMODE_UNIFORM;
        needs_step = false;
    } else {
        if (wx_split) {
            s2->stats.wx_split_detected++;
        }

        if (access == NV2_ACCESS_WRITE) {
            /* STRICT W^X: X bits MUST be 0 when flipping to Write! */
            hw_perm = (uint8_t)((fault_eff_perm & NV2_PERM_R) | NV2_PERM_W);
            mode = NV2_SUBMODE_ACTIVE_W;
            needs_step = !all_writable;
            s2->stats.wx_flips_to_write++;
        } else if (access == NV2_ACCESS_EXEC_EL1 || access == NV2_ACCESS_EXEC_EL0) {
            /* STRICT W^X: W bit MUST be 0 when flipping to Exec! */
            uint8_t exec_bit = (access == NV2_ACCESS_EXEC_EL1) ? NV2_PERM_PX : NV2_PERM_UX;
            hw_perm = (uint8_t)((fault_eff_perm & NV2_PERM_R) | exec_bit);
            mode = NV2_SUBMODE_ACTIVE_X;
            bool all_have_this_exec =
                (access == NV2_ACCESS_EXEC_EL1) ? all_exec_px : all_exec_ux;
            needs_step = !all_have_this_exec;
            s2->stats.wx_flips_to_exec++;
        } else {
            /* Read access on split frame: R-only (W=0, X=0) */
            hw_perm = NV2_PERM_RO;
            if (all_readable) {
                mode = NV2_SUBMODE_DEMOTED_RO;
                needs_step = false;
            } else {
                mode = NV2_SUBMODE_ACTIVE_R;
                needs_step = true;
            }
        }
    }

    /* Allocate or update fixed-pool shadow 16 KiB PTE */
    struct nv2_shadow_pte *pte = nv2_s2_alloc_pte(s2, root_slot, l2_ipa_16k);
    if (pte == NULL) {
        out->action = NV2_S2_FAULT_NO_MEMORY;
        return;
    }

    bool had_prev = (pte->hw_pte != 0ULL);
    uint64_t new_hw_pte = nv2_s2_encode_hw_pte(target_host_pa_16k, hw_perm, fault_walk.memattr);

    pte->host_pa_16k = target_host_pa_16k;
    pte->hw_pte = new_hw_pte;
    pte->last_used_seq = ++s2->lru_clock;
    for (uint32_t s = 0; s < NV2_SUBPAGES_PER_HOST_PAGE; s++) {
        pte->sub_perm[s] = sub_perm[s];
    }
    pte->hw_perm = hw_perm;
    pte->active_subpage = sub_idx;
    pte->mode = mode;
    pte->wx_split = wx_split;
    pte->needs_step_demote = needs_step;

    if (s2->ops.hw_install_s2_pte != NULL) {
        s2->ops.hw_install_s2_pte(s2->ops.ctx, root->hw_vmid, l2_ipa_16k, new_hw_pte);
    }
    if (had_prev) {
        nv2_s2_emit_tlbi_ipas2_for_root(s2, root, l2_ipa_16k);
    }

    out->hw_pte = new_hw_pte;
    out->hw_perm = hw_perm;
    out->wx_split = wx_split;
    out->needs_single_step = needs_step;
    out->action = needs_step ? NV2_S2_FAULT_RESOLVED_STEP : NV2_S2_FAULT_RESOLVED;
    s2->stats.l2_faults_resolved++;
}

uint32_t nv2_s2_complete_single_step(struct nv2_s2_context *s2,
                                     uint64_t l1_vttbr,
                                     uint64_t fault_l2_ipa)
{
    if (s2 == NULL) {
        return 0u;
    }
    struct nv2_s2_root *root = nv2_s2_find_root(s2, l1_vttbr);
    if (root == NULL) {
        return 0u;
    }
    uint16_t root_slot = (uint16_t)(root - &s2->roots[0]);
    struct nv2_shadow_pte *pte = nv2_s2_find_pte_mut(s2, root_slot, fault_l2_ipa);
    if (pte == NULL || !pte->needs_step_demote) {
        return 0u;
    }

    bool all_readable = true;
    for (uint32_t s = 0; s < NV2_SUBPAGES_PER_HOST_PAGE; s++) {
        if ((pte->sub_perm[s] & NV2_PERM_R) == 0u) {
            all_readable = false;
            break;
        }
    }

    uint8_t rest_perm = all_readable ? NV2_PERM_RO : NV2_PERM_NONE;
    uint8_t memattr = (uint8_t)((pte->hw_pte & NV2_S2_MEMATTR_MASK) >> NV2_S2_MEMATTR_SHIFT);
    uint64_t demoted_pte = nv2_s2_encode_hw_pte(pte->host_pa_16k, rest_perm, memattr);

    pte->hw_perm = rest_perm;
    pte->hw_pte = demoted_pte;
    pte->mode = all_readable ? NV2_SUBMODE_DEMOTED_RO : NV2_SUBMODE_DEMOTED_NONE;
    pte->needs_step_demote = false;

    if (s2->ops_set && s2->ops.hw_install_s2_pte != NULL) {
        s2->ops.hw_install_s2_pte(s2->ops.ctx, root->hw_vmid, pte->l2_ipa_16k, demoted_pte);
    }
    nv2_s2_emit_tlbi_ipas2_for_root(s2, root, pte->l2_ipa_16k);
    s2->stats.wx_step_demotions++;
    return 1u;
}

/* ============================================================================
 * L1 Stage-2 TLBI Interception (TLBI IPAS2* & TLBI VMALLS12*)
 * ============================================================================ */

uint32_t nv2_s2_tlbi_ipas2(struct nv2_s2_context *s2, uint64_t l1_vttbr,
                           uint64_t l2_ipa)
{
    if (s2 == NULL) {
        return 0u;
    }
    s2->stats.tlbi_ipas2_count++;

    struct nv2_s2_root *root = nv2_s2_find_root(s2, l1_vttbr);
    if (root == NULL) {
        return 0u;
    }
    uint16_t root_slot = (uint16_t)(root - &s2->roots[0]);
    uint64_t key_16k = l2_ipa & NV2_HOST_PAGE_MASK;
    uint32_t removed = 0u;

    struct nv2_shadow_pte *pte = nv2_s2_find_pte_mut(s2, root_slot, key_16k);
    if (pte != NULL) {
        if (s2->ops_set && s2->ops.hw_install_s2_pte != NULL) {
            s2->ops.hw_install_s2_pte(s2->ops.ctx, root->hw_vmid, key_16k, 0ULL);
        }
        nv2_s2_zero(pte, sizeof(*pte));
        if (root->mapped_entries > 0u) {
            root->mapped_entries--;
        }
        removed = 1u;
    }

    nv2_s2_emit_tlbi_ipas2_for_root(s2, root, key_16k);
    return removed;
}

uint32_t nv2_s2_tlbi_vmalls12(struct nv2_s2_context *s2, uint64_t l1_vttbr,
                              bool all_l2_roots)
{
    if (s2 == NULL) {
        return 0u;
    }
    s2->stats.tlbi_vmalls12_count++;

    uint32_t flushed_roots = 0u;
    if (all_l2_roots) {
        for (uint32_t i = 0; i < NV2_L2_VMID_SLOTS; i++) {
            if (!s2->roots[i].valid) {
                continue;
            }
            nv2_s2_purge_root_ptes(s2, (uint16_t)i);
            nv2_s2_emit_tlbi_vmalls12_for_root(s2, &s2->roots[i]);
            flushed_roots++;
        }
        return flushed_roots;
    }

    struct nv2_s2_root *root = nv2_s2_find_root(s2, l1_vttbr);
    if (root == NULL) {
        return 0u;
    }
    uint16_t root_slot = (uint16_t)(root - &s2->roots[0]);
    nv2_s2_purge_root_ptes(s2, root_slot);
    nv2_s2_emit_tlbi_vmalls12_for_root(s2, root);
    return 1u;
}

/* ============================================================================
 * Active VTTBR Tracking & AGX GPU UAT TLBI Save/Restore (0xC6000011..13)
 * ============================================================================ */

int nv2_s2_set_active_vttbr(struct nv2_s2_context *s2, uint64_t vttbr)
{
    if (s2 == NULL) {
        return -1;
    }
    uint16_t vmid = nv2_vttbr_extract_vmid(vttbr);
    /* NEVER allow active guest execution context to run under VMID 0! */
    if (vmid == NV2_VMID_GPU_UAT) {
        return -2;
    }
    if (vmid != NV2_VMID_L1_GUEST && !nv2_vmid_is_valid_l2(vmid)) {
        return -3;
    }
    s2->active_vttbr_el2 = vttbr;
    if (s2->ops_set && s2->ops.hw_write_vttbr != NULL) {
        s2->ops.hw_write_vttbr(s2->ops.ctx, vttbr);
    }
    return 0;
}

uint64_t nv2_vmid_save_restore_for_agx_tlbi(struct nv2_s2_context *s2,
                                            enum nv2_uat_tlbi_op op,
                                            uint64_t asid,
                                            uint64_t va_start,
                                            uint64_t page_count,
                                            uint64_t *out_flushed)
{
    if (out_flushed != NULL) {
        *out_flushed = 0ULL;
    }
    if (s2 == NULL || !s2->ops_set ||
        s2->ops.hw_read_vttbr == NULL || s2->ops.hw_write_vttbr == NULL) {
        return NV2_UAT_STATUS_NOT_ACTIVE;
    }

    /* Validate arguments before switching hardware VTTBR_EL2 */
    switch (op) {
    case NV2_UAT_TLBI_ASID:
        if (asid > 0xFFFFULL || s2->ops.hw_tlbi_aside1os == NULL) {
            return NV2_UAT_STATUS_INVALID_ARG;
        }
        break;
    case NV2_UAT_TLBI_VA:
        if (asid > 0xFFFFULL || page_count == 0ULL ||
            page_count > NV2_UAT_MAX_VA_PAGES ||
            s2->ops.hw_tlbi_vae1os == NULL) {
            return NV2_UAT_STATUS_INVALID_ARG;
        }
        if ((va_start & (NV2_UAT_PAGE_SIZE - 1ULL)) != 0ULL) {
            return NV2_UAT_STATUS_INVALID_ARG;
        }
        break;
    case NV2_UAT_TLBI_ALL:
        if (s2->ops.hw_tlbi_vmalle1os == NULL) {
            return NV2_UAT_STATUS_INVALID_ARG;
        }
        break;
    default:
        return NV2_UAT_STATUS_INVALID_ARG;
    }

    /*
     * CRITICAL WAVE 13 INVARIANT:
     * Save the CURRENTLY ACTIVE hardware VTTBR_EL2 (which may be L1 VMID 1 OR
     * any active L2 shadow root VMID 2..63 — NEVER hardcode VMID 1!).
     */
    uint64_t saved_vttbr = s2->ops.hw_read_vttbr(s2->ops.ctx);
    uint64_t uat_baddr = (s2->uat_root_pa != 0ULL)
                             ? s2->uat_root_pa
                             : nv2_vttbr_extract_baddr(saved_vttbr);
    uint64_t uat_vttbr = nv2_vttbr_encode(uat_baddr, NV2_VMID_GPU_UAT);

    /* Switch strictly to VMID 0 for AGX UAT Stage-1 TLBI */
    s2->ops.hw_write_vttbr(s2->ops.ctx, uat_vttbr);

    uint64_t flushed = 0ULL;
    if (op == NV2_UAT_TLBI_ASID) {
        uint64_t operand = (asid & 0xFFFFULL) << 48;
        s2->ops.hw_tlbi_aside1os(s2->ops.ctx, operand);
        flushed = 1ULL;
    } else if (op == NV2_UAT_TLBI_VA) {
        for (uint64_t p = 0; p < page_count; p++) {
            uint64_t va = va_start + (p * NV2_UAT_PAGE_SIZE);
            uint64_t operand = ((asid & 0xFFFFULL) << 48) | ((va >> 12) & 0x00000FFFFFFFFFFFULL);
            s2->ops.hw_tlbi_vae1os(s2->ops.ctx, operand);
        }
        flushed = page_count;
    } else {
        s2->ops.hw_tlbi_vmalle1os(s2->ops.ctx);
        flushed = 1ULL;
    }

    /* Restore EXACT saved L1 or L2 shadow VTTBR_EL2 */
    s2->ops.hw_write_vttbr(s2->ops.ctx, saved_vttbr);
    s2->active_vttbr_el2 = saved_vttbr;
    s2->stats.agx_uat_tlbi_calls++;

    if (out_flushed != NULL) {
        *out_flushed = flushed;
    }
    return NV2_UAT_STATUS_OK;
}

bool nv2_s2_dispatch_agx_uat_hvc(struct nv2_s2_context *s2,
                                 uint64_t *x0, uint64_t *x1,
                                 uint64_t *x2, uint64_t *x3)
{
    if (x0 == NULL || x1 == NULL || x2 == NULL || x3 == NULL) {
        return false;
    }

    uint64_t func = *x0;
    uint64_t flushed = 0ULL;
    uint64_t st;

    if (func == HV_WIN_HVC_UAT_TLBI_ASID) {
        st = nv2_vmid_save_restore_for_agx_tlbi(s2, NV2_UAT_TLBI_ASID,
                                                *x1, 0ULL, 0ULL, &flushed);
        *x0 = st;
        *x1 = flushed;
        return true;
    }
    if (func == HV_WIN_HVC_UAT_TLBI_VA) {
        st = nv2_vmid_save_restore_for_agx_tlbi(s2, NV2_UAT_TLBI_VA,
                                                *x1, *x2, *x3, &flushed);
        *x0 = st;
        *x1 = flushed;
        return true;
    }
    if (func == HV_WIN_HVC_UAT_TLBI_ALL) {
        st = nv2_vmid_save_restore_for_agx_tlbi(s2, NV2_UAT_TLBI_ALL,
                                                0ULL, 0ULL, 0ULL, &flushed);
        *x0 = st;
        *x1 = flushed;
        return true;
    }
    return false;
}
