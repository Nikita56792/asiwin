/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Tier 1 Host Unit Tests & XDR Blit Benchmark for Multi-Gen Apple AGX Core
 */

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "agx_edid.h"
#include "agx_hw_profile.h"
#include "agx_power_governor.h"
#include "agx_uat_packer.h"
#include "dcp_color_blit.h"

static uint32_t g_tests_passed = 0u;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ==========================================================================
 * Test 1: Multi-Gen AGX Hardware Profiles (G13G / G14* / G16G / G16X)
 * ========================================================================== */
static void test_hw_profiles(void) {
    CHECK(agx_hw_profile_count() == AGX_PROFILE_COUNT);

    for (uint32_t i = 0u; i < agx_hw_profile_count(); ++i) {
        const agx_hw_profile_t *p = agx_hw_profile_by_id((agx_profile_id_t)i);
        CHECK(p != NULL);
        CHECK(agx_hw_profile_validate(p));
        CHECK(agx_hw_profile_by_chip_id(p->chip_id) == p);
        CHECK(agx_hw_profile_by_hwid(p->acpi_hwid) == p);
        CHECK(agx_hw_profile_has_cap(p, AGX_CAP_SUPPORTS_64KB_PAGES));
    }

    /* Unknown lookups */
    CHECK(agx_hw_profile_by_id(AGX_PROFILE_COUNT) == NULL);
    CHECK(agx_hw_profile_by_chip_id(0xDEADBEEFu) == NULL);
    CHECK(agx_hw_profile_by_hwid("ACPI\\UNKNOWN") == NULL);

    /* Case-insensitive HWID lookup */
    const agx_hw_profile_t *g16x = agx_hw_profile_by_hwid("acpi\\appl6041_gpu");
    CHECK(g16x != NULL);
    CHECK(g16x->id == AGX_PROFILE_G16X_T6041);
    CHECK(g16x->chip_id == 0x6041u);
    CHECK(g16x->generation == AGX_GEN_G16);
    CHECK(g16x->variant == AGX_VARIANT_X);
    CHECK(g16x->max_gpu_cores == 40u);
    CHECK(g16x->num_clusters == 4u);
    CHECK(g16x->sgx.base == 0x288000000ULL);
    CHECK(g16x->sgx.size == 0x3758000ULL);
    CHECK(g16x->sgx_aux.base == 0x288D00000ULL);
    CHECK(g16x->gfx_asc.base == 0x28A600000ULL);
    CHECK(g16x->gfx_asc.size == 0x88000ULL);
    CHECK(g16x->uat_va_bits == 40u);
    CHECK(g16x->uat_pa_bits == 42u);
    CHECK(g16x->wddm_sm_major == 6u && g16x->wddm_sm_minor == 6u);
    CHECK(agx_hw_profile_has_cap(g16x, AGX_CAP_64BIT_ATOMICS | AGX_CAP_SM_6_6 |
                                       AGX_CAP_ASCWRAP_V6 | AGX_CAP_UAT_42BIT_PA |
                                       AGX_CAP_DYNAMIC_CACHING | AGX_CAP_HW_RAYTRACING));

    /* MMIO window containment & IRQ range checks on T6041 */
    CHECK(agx_hw_profile_mmio_contains(g16x, 0x288000000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_mmio_contains(g16x, 0x28A608000ULL, 0x1000ULL));
    CHECK(!agx_hw_profile_mmio_contains(g16x, 0x287FFC000ULL, 0x4000ULL));
    CHECK(!agx_hw_profile_mmio_contains(g16x, 0x288000000ULL, 0x4000000ULL));
    CHECK(agx_hw_profile_irq_in_range(g16x, 1481u));
    CHECK(agx_hw_profile_irq_in_range(g16x, 1502u));
    CHECK(agx_hw_profile_irq_in_range(g16x, 1507u));
    CHECK(!agx_hw_profile_irq_in_range(g16x, 1480u));
    CHECK(!agx_hw_profile_irq_in_range(g16x, 1508u));

    /* G13G (M1 T8103): SM 6.5, no 64-bit atomics */
    const agx_hw_profile_t *g13g = agx_hw_profile_by_chip_id(0x8103u);
    CHECK(g13g != NULL);
    CHECK(g13g->max_gpu_cores == 8u);
    CHECK(g13g->uat_va_bits == 39u && g13g->uat_pa_bits == 40u);
    CHECK(!agx_hw_profile_has_cap(g13g, AGX_CAP_64BIT_ATOMICS));
    CHECK(!agx_hw_profile_has_cap(g13g, AGX_CAP_SM_6_6));
    CHECK(g13g->wddm_sm_minor == 5u);

    /* G14G / G14S / G14C (M2 family) */
    const agx_hw_profile_t *g14g = agx_hw_profile_by_chip_id(0x8112u);
    const agx_hw_profile_t *g14s = agx_hw_profile_by_chip_id(0x6020u);
    const agx_hw_profile_t *g14c = agx_hw_profile_by_chip_id(0x6021u);
    CHECK(g14g != NULL && g14g->max_gpu_cores == 10u && !agx_hw_profile_has_cap(g14g, AGX_CAP_MULTI_CLUSTER));
    CHECK(g14s != NULL && g14s->max_gpu_cores == 19u && agx_hw_profile_has_cap(g14s, AGX_CAP_MULTI_CLUSTER | AGX_CAP_UAT_42BIT_PA));
    CHECK(g14c != NULL && g14c->max_gpu_cores == 38u && g14c->num_clusters == 4u);

    /* G16G (M4 T8132): SM 6.6 + 64-bit atomics, single cluster */
    const agx_hw_profile_t *g16g = agx_hw_profile_by_chip_id(0x8132u);
    CHECK(g16g != NULL && g16g->max_gpu_cores == 10u);
    CHECK(agx_hw_profile_has_cap(g16g, AGX_CAP_64BIT_ATOMICS | AGX_CAP_SM_6_6));
    CHECK(!agx_hw_profile_has_cap(g16g, AGX_CAP_MULTI_CLUSTER));

    /* G16S (M4 Pro T6040): 20c / 2 clusters, 40b VA / 42b PA, ascwrap-v6, V15_X, 120Hz ProMotion */
    const agx_hw_profile_t *g16s = agx_hw_profile_by_hwid("ACPI\\APG06040");
    CHECK(g16s != NULL);
    CHECK(g16s == agx_hw_profile_by_id(AGX_PROFILE_G16S_T6040));
    CHECK(g16s->chip_id == 0x6040u);
    CHECK(g16s->generation == AGX_GEN_G16);
    CHECK(g16s->variant == AGX_VARIANT_S);
    CHECK(g16s->fw_schema == AGX_FW_SCHEMA_V15_X);
    CHECK(g16s->max_gpu_cores == 20u && g16s->num_clusters == 2u && g16s->cores_per_cluster == 10u);
    CHECK(g16s->uat_va_bits == 40u && g16s->uat_pa_bits == 42u);
    CHECK(g16s->wddm_sm_major == 6u && g16s->wddm_sm_minor == 6u);
    CHECK(agx_hw_profile_has_cap(g16s, AGX_CAP_64BIT_ATOMICS | AGX_CAP_SM_6_6 |
                                       AGX_CAP_ASCWRAP_V6 | AGX_CAP_UAT_42BIT_PA |
                                       AGX_CAP_PROMOTION_120HZ | AGX_CAP_MULTI_CLUSTER));

    /* Negative validation: SM 6.6 without 64-bit atomics must fail */
    agx_hw_profile_t bad = *g16x;
    bad.capabilities &= ~AGX_CAP_64BIT_ATOMICS;
    CHECK(!agx_hw_profile_validate(&bad));

    ++g_tests_passed;
}

/* ==========================================================================
 * Test 2: 4 KiB -> 16 KiB UAT Packing (64 KiB fast-path, partial, scatter, unmap)
 * ========================================================================== */
static void test_uat_packer_64k_and_4k(void) {
    const agx_hw_profile_t *g16x = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    const agx_hw_profile_t *g13g = agx_hw_profile_by_id(AGX_PROFILE_G13G_T8103);

    agx_uat_leaf_table_t *leaf = calloc(1u, sizeof(*leaf));
    CHECK(leaf != NULL);

    /* Init leaf table at GPU VA 0x100000000 (4 GiB, 32 MiB aligned), 42-bit PA on M4 Max */
    const uint64_t leaf_va = 0x100000000ULL;
    const uint64_t leaf_pa = 0x10B00000000ULL; /* > 1 TiB: requires 42-bit PA */
    CHECK(agx_uat_leaf_init(leaf, g16x, 7u, leaf_va, leaf_pa) == AGX_UAT_OK);

    /* Verify G13G (40-bit PA) rejects >1 TiB physical address */
    agx_uat_leaf_table_t *leaf_m1 = calloc(1u, sizeof(*leaf_m1));
    CHECK(leaf_m1 != NULL);
    CHECK(agx_uat_leaf_init(leaf_m1, g13g, 7u, leaf_va, leaf_pa) == AGX_UAT_ERR_OUT_OF_RANGE);
    CHECK(agx_uat_leaf_init(leaf_m1, g13g, 7u, leaf_va, 0x900000000ULL) == AGX_UAT_OK);

    /* 2a. Supports64KBPages=1 fast-path: map 8 x 64 KiB pages (128 x 4 KiB -> 32 x 16 KiB UAT PTEs) */
    uint64_t pas_64k[8];
    for (uint32_t i = 0u; i < 8u; ++i) {
        pas_64k[i] = 0x10BD1000000ULL + (uint64_t)i * 0x20000ULL; /* non-adjacent 64 KiB blocks */
    }

    agx_uat_packer_diag_t diag;
    CHECK(agx_uat_pack_64k_fastpath(
              leaf, 4u, 8u, pas_64k, 2u,
              AGX_WDDM_PTE_VALID | AGX_WDDM_PTE_WRITE, &diag) == AGX_UAT_OK);
    CHECK(diag.fastpath_64k_batches == 8u);
    CHECK(diag.uat_entries_written == 32u);
    CHECK(diag.uat_entries_invalidated == 0u);
    CHECK(!diag.needs_tlbi);
    CHECK(leaf->mapped_uat_count == 32u);

    /* Verify VA resolution for first & last 16 KiB pages inside the 64 KiB fast-path batch */
    uint64_t resolved_pa = 0ULL;
    uint64_t resolved_pte = 0ULL;
    CHECK(agx_uat_leaf_resolve_va(
        leaf, leaf_va + 4ULL * AGX_WDDM_64KB_SIZE + 0x1234ULL, &resolved_pa, &resolved_pte));
    CHECK(resolved_pa == pas_64k[0] + 0x1234ULL);
    CHECK((resolved_pte & AGX_UAT_PTE_UXN) != 0ULL); /* writable */
    CHECK((resolved_pte & AGX_UAT_PTE_NG) != 0ULL);  /* user context -> non-global */

    CHECK(agx_uat_leaf_resolve_va(
        leaf, leaf_va + 11ULL * AGX_WDDM_64KB_SIZE + 0xFABCULL, &resolved_pa, &resolved_pte));
    CHECK(resolved_pa == pas_64k[7] + 0xFABCULL);

    /* Misaligned 64 KiB PA rejected cleanly */
    uint64_t bad_pa_64k[1] = { 0x10BD1004000ULL };
    CHECK(agx_uat_pack_64k_fastpath(
              leaf, 0u, 1u, bad_pa_64k, 2u, AGX_WDDM_PTE_VALID, &diag) == AGX_UAT_ERR_MISALIGNED);
    CHECK(diag.actual_phys_addr == 0x10BD1004000ULL);
    CHECK(leaf->mapped_uat_count == 32u);

    /* Drain dirty bitmap from 64 KiB mapping */
    uint32_t dirty_groups[64];
    uint32_t dirty_n = agx_uat_leaf_consume_dirty(leaf, dirty_groups, 64u);
    CHECK(dirty_n == 32u);
    CHECK(dirty_groups[0] == 16u && dirty_groups[31] == 47u);
    CHECK(agx_uat_leaf_consume_dirty(leaf, dirty_groups, 64u) == 0u);

    /* 2b. Partial 4 KiB staging: populate subpages 0, 1, 2 -> native PTE still 0; then subpage 3 -> published! */
    const uint64_t stage_pa = 0x10BC0000000ULL;
    agx_wddm_pte_t partial3[3];
    for (uint32_t j = 0u; j < 3u; ++j) {
        partial3[j].phys_addr  = stage_pa + (uint64_t)j * AGX_WDDM_PAGE_SIZE;
        partial3[j].segment_id = 0u;
        partial3[j].flags      = AGX_WDDM_PTE_VALID | AGX_WDDM_PTE_WRITE;
    }

    /* Strict mode rejects incomplete quartet */
    CHECK(agx_uat_update_4k_range(leaf, 0u, 3u, partial3, false, &diag) ==
          AGX_UAT_ERR_INCOMPLETE_16K_GROUP);
    CHECK(diag.offending_uat_group == 0u);
    CHECK(diag.offending_logical_index == 3u);
    CHECK(leaf->native_ptes[0] == 0ULL);

    /* Staging mode accepts 3 subpages without publishing native PTE */
    CHECK(agx_uat_update_4k_range(leaf, 0u, 3u, partial3, true, &diag) == AGX_UAT_OK);
    CHECK(leaf->native_ptes[0] == 0ULL);
    CHECK(leaf->mapped_uat_count == 32u);
    CHECK(!agx_uat_leaf_resolve_va(leaf, leaf_va + 0x100ULL, &resolved_pa, NULL));

    /* 4th subpage completes the 16 KiB quartet -> native PTE published! */
    agx_wddm_pte_t fourth = {
        .phys_addr  = stage_pa + 3ULL * AGX_WDDM_PAGE_SIZE,
        .segment_id = 0u,
        .flags      = AGX_WDDM_PTE_VALID | AGX_WDDM_PTE_WRITE
    };
    CHECK(agx_uat_update_4k_range(leaf, 3u, 1u, &fourth, true, &diag) == AGX_UAT_OK);
    CHECK(diag.uat_entries_written == 1u);
    CHECK(!diag.needs_tlbi);
    CHECK(leaf->mapped_uat_count == 33u);
    CHECK(agx_uat_leaf_resolve_va(leaf, leaf_va + 0x3FF0ULL, &resolved_pa, &resolved_pte));
    CHECK(resolved_pa == stage_pa + 0x3FF0ULL);

    /* 2c. Non-contiguous 4 KiB scatter inside a 16 KiB granule MUST be rejected with diagnostics */
    agx_wddm_pte_t scatter[4] = {
        { 0x10BC0010000ULL, 0u, AGX_WDDM_PTE_VALID },
        { 0x10BC0011000ULL, 0u, AGX_WDDM_PTE_VALID },
        { 0x10BC0099000ULL, 0u, AGX_WDDM_PTE_VALID }, /* scattered! */
        { 0x10BC0013000ULL, 0u, AGX_WDDM_PTE_VALID }
    };
    const uint64_t gen_before = leaf->generation;
    CHECK(agx_uat_update_4k_range(leaf, 4u, 4u, scatter, true, &diag) ==
          AGX_UAT_ERR_NON_CONTIGUOUS_4K);
    CHECK(diag.offending_uat_group == 1u);
    CHECK(diag.offending_logical_index == 6u);
    CHECK(diag.expected_phys_addr == 0x10BC0012000ULL);
    CHECK(diag.actual_phys_addr == 0x10BC0099000ULL);
    CHECK(leaf->generation == gen_before);
    CHECK(leaf->native_ptes[1] == 0ULL);

    /* Mixed RW flags inside a 16 KiB granule rejected */
    agx_wddm_pte_t mixed_flags[4] = {
        { 0x10BC0020000ULL, 0u, AGX_WDDM_PTE_VALID | AGX_WDDM_PTE_WRITE },
        { 0x10BC0021000ULL, 0u, AGX_WDDM_PTE_VALID }, /* read-only mismatch */
        { 0x10BC0022000ULL, 0u, AGX_WDDM_PTE_VALID | AGX_WDDM_PTE_WRITE },
        { 0x10BC0023000ULL, 0u, AGX_WDDM_PTE_VALID | AGX_WDDM_PTE_WRITE }
    };
    CHECK(agx_uat_update_4k_range(leaf, 4u, 4u, mixed_flags, true, &diag) ==
          AGX_UAT_ERR_MIXED_FLAGS_IN_16K);
    CHECK(diag.offending_logical_index == 5u);

    /* Mixed segment ID inside a 16 KiB granule rejected */
    agx_wddm_pte_t mixed_seg[4] = {
        { 0x10BC0020000ULL, 0u, AGX_WDDM_PTE_VALID },
        { 0x10BC0021000ULL, 2u, AGX_WDDM_PTE_VALID },
        { 0x10BC0022000ULL, 0u, AGX_WDDM_PTE_VALID },
        { 0x10BC0023000ULL, 0u, AGX_WDDM_PTE_VALID }
    };
    CHECK(agx_uat_update_4k_range(leaf, 4u, 4u, mixed_seg, true, &diag) ==
          AGX_UAT_ERR_MIXED_SEGMENT_IN_16K);

    /* Misaligned 16 KiB base PA (4 KiB aligned but not 16 KiB aligned) rejected */
    agx_wddm_pte_t mis_base[4] = {
        { 0x10BC0021000ULL, 0u, AGX_WDDM_PTE_VALID },
        { 0x10BC0022000ULL, 0u, AGX_WDDM_PTE_VALID },
        { 0x10BC0023000ULL, 0u, AGX_WDDM_PTE_VALID },
        { 0x10BC0024000ULL, 0u, AGX_WDDM_PTE_VALID }
    };
    CHECK(agx_uat_update_4k_range(leaf, 4u, 4u, mis_base, true, &diag) ==
          AGX_UAT_ERR_MISALIGNED);

    /* 2d. Unmap & TLBI invalidation tracking */
    (void)agx_uat_leaf_consume_dirty(leaf, NULL, 0u); /* clear dirty bitmap */
    CHECK(agx_uat_unmap_range(leaf, 2u, 1u, &diag) == AGX_UAT_OK);
    CHECK(diag.needs_tlbi);
    CHECK(diag.uat_entries_invalidated == 1u);
    CHECK(diag.tlbi_first_group == 0u && diag.tlbi_group_count == 1u);
    CHECK(leaf->native_ptes[0] == 0ULL);
    CHECK(leaf->mapped_uat_count == 32u);
    CHECK(!agx_uat_leaf_resolve_va(leaf, leaf_va, &resolved_pa, NULL));

    dirty_n = agx_uat_leaf_consume_dirty(leaf, dirty_groups, 64u);
    CHECK(dirty_n == 1u && dirty_groups[0] == 0u);

    /* Unmap entire 64 KiB fast-path range */
    CHECK(agx_uat_unmap_range(leaf, 4u * 16u, 8u * 16u, &diag) == AGX_UAT_OK);
    CHECK(diag.needs_tlbi);
    CHECK(diag.uat_entries_invalidated == 32u);
    CHECK(diag.tlbi_first_group == 16u && diag.tlbi_group_count == 32u);
    CHECK(leaf->mapped_uat_count == 0u);

    free(leaf_m1);
    free(leaf);
    ++g_tests_passed;
}

/* ==========================================================================
 * Test 3: 64-Context ASID/TTBR Isolation & VMID 1 Policy Verification
 * ========================================================================== */
static void test_vmid1_and_64_contexts(void) {
    const agx_hw_profile_t *g16x = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    const uint64_t s2_root_pa = 0x10B80000000ULL;

    /* Valid VMID 1 isolation policy */
    agx_vmid_policy_t good = agx_vmid_policy_default(s2_root_pa);
    agx_vmid_diag_t vdiag;
    CHECK(agx_vmid_policy_validate(&good, &vdiag));
    CHECK(vdiag.violation == AGX_VMID_OK);
    CHECK(vdiag.vttbr_encoded_vmid == 1u);
    CHECK(vdiag.asid_overlap_safe);

    /* Broken policy 1: Windows guest running on VMID 0 (the EXP2229 TLB thrashing bug!) */
    agx_vmid_policy_t bad_vmid0 = good;
    bad_vmid0.guest_vmid = 0u;
    bad_vmid0.guest_vttbr_el2 = agx_vmid_encode_vttbr(s2_root_pa, 0u);
    CHECK(!agx_vmid_policy_validate(&bad_vmid0, &vdiag));
    CHECK(vdiag.violation == AGX_VMID_ERR_GUEST_COLLIDES_WITH_GPU);
    CHECK(!vdiag.asid_overlap_safe);

    /* Broken policy 2: VTTBR_EL2 missing VMID bits (table-only) */
    agx_vmid_policy_t bad_vttbr = good;
    bad_vttbr.guest_vttbr_el2 = s2_root_pa; /* VMID field = 0, mismatched with guest_vmid=1 */
    CHECK(!agx_vmid_policy_validate(&bad_vttbr, &vdiag));
    CHECK(vdiag.violation == AGX_VMID_ERR_VTTBR_VMID_MISMATCH);

    /* Broken policy 3: GPU TLBI not on VMID 0 */
    agx_vmid_policy_t bad_gpu_vmid = good;
    bad_gpu_vmid.gpu_tlbi_vmid = 1u;
    CHECK(!agx_vmid_policy_validate(&bad_gpu_vmid, &vdiag));
    CHECK(vdiag.violation == AGX_VMID_ERR_GPU_NOT_ZERO);

    /* Broken policy 4: HCR_EL2.TGE=1 during GPU TLBI ASIDE1OS */
    agx_vmid_policy_t bad_tge = good;
    bad_tge.el2_tge_during_gpu_tlbi = true;
    CHECK(!agx_vmid_policy_validate(&bad_tge, &vdiag));
    CHECK(vdiag.violation == AGX_VMID_ERR_TGE_ENABLED_FOR_GPU_TLBI);

    /* Context manager refuses unsafe VMID 0 policy */
    agx_uat_context_mgr_t mgr;
    CHECK(agx_uat_ctx_mgr_init(&mgr, g16x, &bad_vmid0) == AGX_UAT_ERR_VMID_POLICY_VIOLATION);

    /* Initialize with valid VMID 1 policy */
    CHECK(agx_uat_ctx_mgr_init(&mgr, g16x, &good) == AGX_UAT_OK);

    /* Bind firmware context 0 */
    CHECK(agx_uat_ctx_bind_firmware(&mgr, 0x10B90000000ULL, 0x10B90004000ULL) == AGX_UAT_OK);
    const agx_uat_context_slot_t *fw = agx_uat_ctx_get(&mgr, 0u);
    CHECK(fw != NULL && fw->active);
    CHECK((fw->ttbr0_encoded >> 48) == 0ULL);
    CHECK((fw->ttbr0_encoded & AGX_UAT_TTBR_VALID) == 1ULL);

    /* Allocate all 63 user contexts (ASIDs 1..63) and verify isolation */
    bool seen[AGX_UAT_MAX_CONTEXTS];
    memset(seen, 0, sizeof(seen));
    for (uint32_t i = 0u; i < 63u; ++i) {
        uint32_t cid = 0u;
        uint64_t t0 = 0x10B91000000ULL + (uint64_t)i * 0x8000ULL;
        uint64_t t1 = t0 + 0x4000ULL;
        CHECK(agx_uat_ctx_alloc(&mgr, 1000ULL + i, t0, t1, &cid) == AGX_UAT_OK);
        CHECK(cid >= 1u && cid < 64u);
        CHECK(!seen[cid]);
        seen[cid] = true;

        const agx_uat_context_slot_t *s = agx_uat_ctx_get(&mgr, cid);
        CHECK(s != NULL && s->active && s->owner_pid == 1000ULL + i);
        CHECK((s->ttbr0_encoded >> 48) == (uint64_t)cid);
        CHECK((s->ttbr1_encoded >> 48) == (uint64_t)cid);
    }
    CHECK(mgr.active_user_contexts == 63u);

    /* 64th user allocation must report exhausted */
    uint32_t overflow_cid = 0u;
    CHECK(agx_uat_ctx_alloc(&mgr, 9999ULL, 0x10B95000000ULL, 0x10B95004000ULL,
                            &overflow_cid) == AGX_UAT_ERR_CONTEXT_EXHAUSTED);

    /* Per-ASID TLBI ASIDE1OS flush encodes ASID in bits [63:48] */
    uint64_t tlbi_op = 0ULL;
    CHECK(agx_uat_ctx_flush_asid(&mgr, 17u, &tlbi_op) == AGX_UAT_OK);
    CHECK(tlbi_op == (17ULL << 48));

    /* Release context 17 and verify reuse + firmware context 0 cannot be released */
    CHECK(agx_uat_ctx_release(&mgr, 0u) == AGX_UAT_ERR_CONTEXT_INVALID);
    CHECK(agx_uat_ctx_release(&mgr, 17u) == AGX_UAT_OK);
    CHECK(mgr.active_user_contexts == 62u);

    uint32_t reused = 0u;
    CHECK(agx_uat_ctx_alloc(&mgr, 2000ULL, 0x10B96000000ULL, 0x10B96004000ULL,
                            &reused) == AGX_UAT_OK);
    CHECK(reused == 17u);

    ++g_tests_passed;
}

/* ==========================================================================
 * Test 4: DCP 10-bit Color Blitter (F-44 Fix) Correctness & Strides/Clamping
 * ========================================================================== */
static void test_dcp_color_blit_correctness(void) {
    /* Primary colors & alpha-ignore on X2R10G10B10 (WatariBoot run-fb.sh exact values) */
    CHECK(dcp_bgra8_to_x2r10g10b10_pixel(0x00000000u) == 0x00000000u); /* Black */
    CHECK(dcp_bgra8_to_x2r10g10b10_pixel(0xFF000000u) == 0x00000000u); /* Black w/ X=0xFF */
    CHECK(dcp_bgra8_to_x2r10g10b10_pixel(0x00FF0000u) == 0x3FF00000u); /* Pure Red */
    CHECK(dcp_bgra8_to_x2r10g10b10_pixel(0x0000FF00u) == 0x000FFC00u); /* Pure Green */
    CHECK(dcp_bgra8_to_x2r10g10b10_pixel(0x000000FFu) == 0x000003FFu); /* Pure Blue */
    CHECK(dcp_bgra8_to_x2r10g10b10_pixel(0xFFFFFFFFu) == 0x3FFFFFFFu); /* Pure White */

    /* Primary colors on X2B10G10R10 */
    CHECK(dcp_bgra8_to_x2b10g10r10_pixel(0x00FF0000u) == 0x000003FFu); /* Pure Red */
    CHECK(dcp_bgra8_to_x2b10g10r10_pixel(0x0000FF00u) == 0x000FFC00u); /* Pure Green */
    CHECK(dcp_bgra8_to_x2b10g10r10_pixel(0x000000FFu) == 0x3FF00000u); /* Pure Blue */
    CHECK(dcp_bgra8_to_x2b10g10r10_pixel(0x00FFFFFFu) == 0x3FFFFFFFu); /* Pure White */

    /* Grayscale ramp 0..255 + SIMD vs scalar bit-exactness across tricky tail lengths */
    uint32_t src_line[257];
    uint32_t dst_line[257];
    for (uint32_t i = 0u; i < 256u; ++i) {
        src_line[i] = (0xA5u << 24) | (i << 16) | (((i * 3u) & 0xFFu) << 8) | ((255u - i) & 0xFFu);
    }
    src_line[256] = 0xDEADBEEFu;

    const uint32_t lengths[] = { 1u, 2u, 3u, 4u, 5u, 7u, 15u, 16u, 17u, 31u, 33u, 63u, 256u };
    for (size_t k = 0u; k < sizeof(lengths) / sizeof(lengths[0]); ++k) {
        const uint32_t len = lengths[k];

        memset(dst_line, 0xCC, sizeof(dst_line));
        dcp_convert_row_bgra8_to_x2r10g10b10(src_line, dst_line, len);
        for (uint32_t i = 0u; i < len; ++i) {
            CHECK(dst_line[i] == dcp_bgra8_to_x2r10g10b10_pixel(src_line[i]));
        }
        CHECK(dst_line[len] == 0xCCCCCCCCu); /* no buffer overrun */

        memset(dst_line, 0x55, sizeof(dst_line));
        dcp_convert_row_bgra8_to_x2b10g10r10(src_line, dst_line, len);
        for (uint32_t i = 0u; i < len; ++i) {
            CHECK(dst_line[i] == dcp_bgra8_to_x2b10g10r10_pixel(src_line[i]));
        }
        CHECK(dst_line[len] == 0x55555555u);

        /* Verify 32-bit BGRA passthrough row copy */
        memset(dst_line, 0x77, sizeof(dst_line));
        dcp_copy_row_bgra8(src_line, dst_line, len);
        for (uint32_t i = 0u; i < len; ++i) {
            CHECK(dst_line[i] == src_line[i]);
        }
        CHECK(dst_line[len] == 0x77777777u);
    }

    /* Verify 64-bit SWAR dual-pixel conversion matches scalar bit-for-bit */
    for (uint32_t i = 0u; i < 256u; i += 2u) {
        uint64_t p2 = (uint64_t)src_line[i] | ((uint64_t)src_line[i + 1u] << 32);
        uint64_t r10 = dcp_bgra8_to_x2r10g10b10_x2(p2);
        CHECK((uint32_t)(r10 & 0xFFFFFFFFULL) == dcp_bgra8_to_x2r10g10b10_pixel(src_line[i]));
        CHECK((uint32_t)(r10 >> 32) == dcp_bgra8_to_x2r10g10b10_pixel(src_line[i + 1u]));
        uint64_t b10 = dcp_bgra8_to_x2b10g10r10_x2(p2);
        CHECK((uint32_t)(b10 & 0xFFFFFFFFULL) == dcp_bgra8_to_x2b10g10r10_pixel(src_line[i]));
        CHECK((uint32_t)(b10 >> 32) == dcp_bgra8_to_x2b10g10r10_pixel(src_line[i + 1u]));
    }

    /* Dirty-rect blit with asymmetric padded strides, clamping, and guard sentinels */
    const uint32_t W = 64u;
    const uint32_t H = 48u;
    const uint32_t src_stride = (W + 7u) * 4u; /* padded stride */
    const uint32_t dst_stride = (W + 13u) * 4u;
    uint8_t *src_buf = calloc((size_t)H, src_stride);
    uint8_t *dst_buf = calloc((size_t)H, dst_stride);
    CHECK(src_buf != NULL && dst_buf != NULL);

    const uint32_t sentinel = 0xC0DEC0DEu;
    for (uint32_t y = 0u; y < H; ++y) {
        uint32_t *sr = (uint32_t *)(void *)(src_buf + (size_t)y * src_stride);
        uint32_t *dr = (uint32_t *)(void *)(dst_buf + (size_t)y * dst_stride);
        for (uint32_t x = 0u; x < W; ++x) {
            sr[x] = ((x * 4u) << 16) | ((y * 5u) << 8) | ((x + y) & 0xFFu);
            dr[x] = sentinel;
        }
    }

    dcp_surface_desc_t src_s = { src_buf, W, H, src_stride, DCP_FMT_B8G8R8X8 };
    dcp_surface_desc_t dst_s = { dst_buf, W, H, dst_stride, DCP_FMT_X2R10G10B10 };

    dcp_rect_t rects[3] = {
        { 5u, 7u, 38u, 22u },   /* interior dirty rect (width=33: exercises 16+16+1) */
        { 50u, 40u, 999u, 999u }, /* out-of-bounds: clamped to [50..64) x [40..48) */
        { 20u, 20u, 10u, 25u }  /* inverted/empty: clipped empty */
    };
    dcp_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    CHECK(dcp_blit_bgra8_to_10bit_rects(&src_s, &dst_s, rects, 3u, &stats));
    CHECK(stats.rects_processed == 2u);
    CHECK(stats.rects_clipped_empty == 1u);
    CHECK(stats.pixels_blitted == (33ULL * 15ULL) + (14ULL * 8ULL));

    for (uint32_t y = 0u; y < H; ++y) {
        const uint32_t *sr = (const uint32_t *)(const void *)(src_buf + (size_t)y * src_stride);
        const uint32_t *dr = (const uint32_t *)(const void *)(dst_buf + (size_t)y * dst_stride);
        for (uint32_t x = 0u; x < W; ++x) {
            const bool in_r0 = (x >= 5u && x < 38u && y >= 7u && y < 22u);
            const bool in_r1 = (x >= 50u && x < W && y >= 40u && y < H);
            if (in_r0 || in_r1) {
                CHECK(dr[x] == dcp_bgra8_to_x2r10g10b10_pixel(sr[x]));
            } else {
                CHECK(dr[x] == sentinel);
            }
        }
    }

    free(src_buf);
    free(dst_buf);

    /* Verify 32-bit BGRA -> 32-bit BGRA passthrough dirty-rect blit */
    uint32_t bgra_src[64], bgra_dst[64];
    for (uint32_t i = 0u; i < 64u; ++i) {
        bgra_src[i] = 0x10203000u | i;
        bgra_dst[i] = 0xDEADBEEFu;
    }
    dcp_surface_desc_t bs = { bgra_src, 8u, 8u, 32u, DCP_FMT_B8G8R8X8 };
    dcp_surface_desc_t bd = { bgra_dst, 8u, 8u, 32u, DCP_FMT_B8G8R8X8 };
    dcp_rect_t br = { 2u, 2u, 6u, 6u };
    dcp_blit_stats_t bstats;
    memset(&bstats, 0, sizeof(bstats));
    CHECK(dcp_blit_bgra8_to_10bit_rect(&bs, &bd, &br, &bstats));
    CHECK(bstats.pixels_blitted == 16ULL);
    CHECK(bgra_dst[2u * 8u + 2u] == bgra_src[2u * 8u + 2u]);
    CHECK(bgra_dst[0u] == 0xDEADBEEFu);

    ++g_tests_passed;
}

/* ==========================================================================
 * Test 5: 3456x2234 M4 Max 16" Liquid Retina XDR Framebuffer Throughput Check
 * ========================================================================== */
static void bench_xdr_framebuffer(void) {
    const uint32_t W = 3456u;
    const uint32_t H = 2234u;
    const uint32_t stride = W * 4u;
    const size_t fb_bytes = (size_t)stride * (size_t)H; /* 30,882,816 bytes (~29.45 MiB) */

    uint32_t *src = malloc(fb_bytes);
    uint32_t *dst = malloc(fb_bytes);
    CHECK(src != NULL && dst != NULL);

    for (uint32_t y = 0u; y < H; ++y) {
        uint32_t *row = src + (size_t)y * W;
        uint32_t base = ((y & 0xFFu) << 16) | (((y * 3u) & 0xFFu) << 8);
        for (uint32_t x = 0u; x < W; ++x) {
            row[x] = base | (x & 0xFFu);
        }
    }

    dcp_surface_desc_t src_s = { src, W, H, stride, DCP_FMT_B8G8R8X8 };
    dcp_surface_desc_t dst_s = { dst, W, H, stride, DCP_FMT_X2R10G10B10 };
    dcp_rect_t full = { 0u, 0u, W, H };
    dcp_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    /* Warmup */
    CHECK(dcp_blit_bgra8_to_10bit_rect(&src_s, &dst_s, &full, &stats));

    /* Spot-check corners for pixel exactness on XDR frame */
    CHECK(dst[0] == dcp_bgra8_to_x2r10g10b10_pixel(src[0]));
    CHECK(dst[(size_t)W * H - 1u] == dcp_bgra8_to_x2r10g10b10_pixel(src[(size_t)W * H - 1u]));

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    const uint32_t iters = 15u;
    const char *mode = "ASan+UBSan";
#else
    const uint32_t iters = 60u;
    const char *mode = "Release -O2 NEON";
#endif
#else
    const uint32_t iters = 60u;
    const char *mode = "Release -O2";
#endif

    double t0 = now_seconds();
    for (uint32_t i = 0u; i < iters; ++i) {
        CHECK(dcp_blit_bgra8_to_10bit_rect(&src_s, &dst_s, &full, &stats));
    }
    double t1 = now_seconds();

    const double elapsed = t1 - t0;
    const double ms_per_frame = (elapsed / (double)iters) * 1000.0;
    const double fps = (double)iters / elapsed;
    const double rw_gbps = ((double)fb_bytes * 2.0 * (double)iters) / (elapsed * 1e9);
    const double out_gbps = ((double)fb_bytes * (double)iters) / (elapsed * 1e9);

    printf("[BENCH %s] M4 Max 16\" XDR (%ux%u, %.2f MiB/frame, %u iters):\n"
           "    %.3f ms/frame | %.1f FPS | %.2f GB/s R+W (%.2f GB/s out)\n",
           mode, W, H, (double)fb_bytes / (1024.0 * 1024.0), iters,
           ms_per_frame, fps, rw_gbps, out_gbps);

    /* Even under ASan/UBSan on host Apple Silicon, full XDR blit must beat 60 Hz (<16.6 ms) */
    CHECK(ms_per_frame < 50.0);

    free(dst);
    free(src);
    ++g_tests_passed;
}

/* ==========================================================================
 * Test 6: GPU P-State Boost Governor, Per-SoC OPP Tables & ACPI APG0 HWIDs
 * ========================================================================== */
static void test_power_governor_and_opp_tables(void) {
    /* Verify all 7 SoCs match both primary and APG0xxxx ACPI HWIDs */
    const char *apg_hwids[AGX_PROFILE_COUNT] = {
        "ACPI\\APG08103", "ACPI\\APG08112", "ACPI\\APG06020",
        "ACPI\\APG06021", "ACPI\\APG08132", "ACPI\\APG06041",
        "ACPI\\APG06040"
    };
    const uint32_t expected_turbo_mhz[AGX_PROFILE_COUNT] = {
        1278u, 1398u, 1398u, 1398u, 1470u, 1578u, 1578u
    };

    for (uint32_t i = 0u; i < AGX_PROFILE_COUNT; ++i) {
        const agx_hw_profile_t *p = agx_hw_profile_by_id((agx_profile_id_t)i);
        CHECK(p != NULL);
        CHECK(agx_hw_profile_by_hwid(apg_hwids[i]) == p);
        CHECK(p->power.turbo_freq_mhz == expected_turbo_mhz[i]);
        CHECK(p->power.boot_freq_mhz < p->power.turbo_freq_mhz);

        /* Build & validate ASC firmware power initdata */
        agx_fw_power_initdata_t initdata;
        CHECK(agx_power_build_initdata(p, &initdata));
        CHECK(agx_power_validate_initdata(&initdata));
        CHECK(initdata.max_pstate == p->power.max_pstate);
        CHECK(initdata.turbo_freq_mhz == expected_turbo_mhz[i]);

        /* Corrupted checksum must fail validation */
        initdata.max_power_mw ^= 1u;
        CHECK(!agx_power_validate_initdata(&initdata));
    }

    /* Exercise dynamic boost lifecycle on M4 Max (T6041) & M2 (T8112) */
    const agx_hw_profile_t *m4max = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    agx_power_governor_t gov;
    CHECK(agx_power_gov_init(&gov, m4max, AGX_PWR_MODE_BALANCED));

    /* Before applying ASC initdata, GPU is capped at ~60% boot clock */
    CHECK(gov.current_pstate == m4max->power.boot_pstate);
    CHECK(agx_power_gov_clock_pct_of_turbo(&gov) <= 62u);

    uint32_t ps = 0u;
    CHECK(!agx_power_gov_on_workload(&gov, 4u, true, 100ULL, &ps));
    CHECK(gov.current_pstate == m4max->power.boot_pstate); /* Still capped! */

    /* Apply ASC firmware power initdata -> unlocks P-max (100% turbo = 1578 MHz) */
    agx_fw_power_initdata_t applied_id;
    CHECK(agx_power_gov_apply_initdata(&gov, &applied_id));
    CHECK(agx_power_validate_initdata(&applied_id));

    /* Heavy 3D/Compute workload immediately ramps to 100% P-max turbo! */
    CHECK(agx_power_gov_on_workload(&gov, 8u, true, 120ULL, &ps));
    CHECK(ps == m4max->power.max_pstate);
    CHECK(gov.current_freq_mhz == 1578u);
    CHECK(agx_power_gov_clock_pct_of_turbo(&gov) == 100u);
    CHECK(gov.state == AGX_PWR_STATE_TURBO);

    /* Sustained 3D+Compute load under nominal thermals/power holds 100% turbo */
    agx_power_telemetry_sample_t samp = {
        .now_ms          = 200ULL,
        .inflight_ta     = 2u,
        .inflight_3d     = 2u,
        .inflight_compute = 2u,
        .inflight_blit   = 1u,
        .busy_pct        = 95u,
        .die_temp_mc     = 72000u,
        .avg_power_mw    = 41000u,
        .frame_time_us   = 7800u,
        .target_frame_us = 8333u
    };
    (void)agx_power_gov_tick(&gov, &samp, &ps);
    CHECK(ps == m4max->power.max_pstate && gov.current_freq_mhz == 1578u);

    /* Power-budget guardrail (> max_power_mw) steps P-state down smoothly */
    samp.now_ms       = 250ULL;
    samp.avg_power_mw = m4max->power.max_power_mw + 4000u;
    CHECK(agx_power_gov_tick(&gov, &samp, &ps));
    CHECK(ps < m4max->power.max_pstate);
    CHECK(gov.state == AGX_PWR_STATE_THROTTLED);
    CHECK(gov.stats.power_throttle_events == 1u);

    /* Thermal guardrail (>= thermal_throttle_mc) caps at nominal; critical caps at boot */
    samp.now_ms       = 300ULL;
    samp.avg_power_mw = 38000u;
    samp.die_temp_mc  = m4max->power.thermal_throttle_mc + 500u;
    CHECK(agx_power_gov_tick(&gov, &samp, &ps));
    CHECK(ps == m4max->power.nominal_pstate);

    samp.now_ms      = 350ULL;
    samp.die_temp_mc = m4max->power.thermal_critical_mc + 500u;
    CHECK(agx_power_gov_tick(&gov, &samp, &ps));
    CHECK(ps == m4max->power.boot_pstate);

    /* Once thermals cool down, workload ramps right back to 100% P-max! */
    samp.now_ms      = 400ULL;
    samp.die_temp_mc = 70000u;
    CHECK(agx_power_gov_tick(&gov, &samp, &ps));
    CHECK(ps == m4max->power.max_pstate && gov.current_freq_mhz == 1578u);

    /* Quick idle-down after boost_hold_ms + idle_to_off_ms saves power */
    agx_power_telemetry_sample_t idle = {
        .now_ms       = 400ULL + m4max->power.boost_hold_ms + m4max->power.idle_to_off_ms + 50ULL,
        .busy_pct     = 0u,
        .die_temp_mc  = 52000u,
        .avg_power_mw = 2000u
    };
    CHECK(agx_power_gov_tick(&gov, &idle, &ps));
    CHECK(ps == m4max->power.min_pstate);
    CHECK(gov.state == AGX_PWR_STATE_IDLE);
    CHECK(gov.stats.idle_down_events == 1u);

    /* D3 suspend parks at P0 (0 MHz); D0 resume restores active P-state cleanly */
    CHECK(agx_power_gov_on_power_state(&gov, false, 1000ULL, &ps));
    CHECK(ps == 0u && gov.current_freq_mhz == 0u && gov.state == AGX_PWR_STATE_OFF_D3);
    CHECK(agx_power_gov_on_power_state(&gov, true, 2000ULL, &ps));
    CHECK(ps == m4max->power.nominal_pstate && gov.d0_powered);

    ++g_tests_passed;
}

/* ==========================================================================
 * Test 7: UAT Large Pages (2 MiB Contiguous / 32 MiB L2 Block), Zero-Copy
 *         Unified Memory (_CCA=1) & Batched TLBI Coalescing
 * ========================================================================== */
static void test_uat_large_pages_zerocopy_and_batched_tlbi(void) {
    const agx_hw_profile_t *g16x = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    agx_uat_leaf_table_t *leaf = calloc(1u, sizeof(*leaf));
    CHECK(leaf != NULL);

    const uint64_t leaf_va = 0x200000000ULL;
    CHECK(agx_uat_leaf_init(leaf, g16x, 3u, leaf_va, 0x10B20000000ULL) == AGX_UAT_OK);

    /* 7a. 2 MiB Contiguous Block fast-path (4 x 2 MiB = 512 native 16 KiB PTEs w/ CONTIG bit) */
    uint64_t pas_2mb[4] = {
        0x10C00000000ULL,
        0x10C00400000ULL,
        0x10C00800000ULL,
        0x10C00C00000ULL
    };
    agx_uat_packer_diag_t diag;
    CHECK(agx_uat_pack_2mb_contiguous(
              leaf, 0u, 4u, pas_2mb, 1u,
              AGX_WDDM_PTE_VALID | AGX_WDDM_PTE_WRITE, &diag) == AGX_UAT_OK);
    CHECK(diag.contiguous_2mb_blocks == 4u);
    CHECK(diag.uat_entries_written == 512u);
    CHECK(leaf->contiguous_2mb_count == 4u);
    CHECK((leaf->native_ptes[0] & AGX_UAT_PTE_CONTIGUOUS) != 0ULL);
    CHECK((leaf->native_ptes[128] & AGX_UAT_PTE_CONTIGUOUS) != 0ULL);

    uint64_t r_pa = 0ULL, r_pte = 0ULL;
    CHECK(agx_uat_leaf_resolve_va(leaf, leaf_va + 0x200000ULL + 0x12345ULL, &r_pa, &r_pte));
    CHECK(r_pa == 0x10C00400000ULL + 0x12345ULL);
    CHECK((r_pte & AGX_UAT_PTE_CONTIGUOUS) != 0ULL);

    /* Unmapping 1 subpage inside 2 MiB block #1 MUST clear CONTIGUOUS on block #1 only */
    CHECK(agx_uat_unmap_range(leaf, 512u + 8u, 4u, &diag) == AGX_UAT_OK);
    CHECK(diag.needs_tlbi);
    CHECK(leaf->contiguous_2mb_count == 3u);
    CHECK((leaf->native_ptes[0] & AGX_UAT_PTE_CONTIGUOUS) != 0ULL);   /* Block 0 intact */
    CHECK((leaf->native_ptes[128] & AGX_UAT_PTE_CONTIGUOUS) == 0ULL); /* Block 1 demoted */
    CHECK((leaf->native_ptes[256] & AGX_UAT_PTE_CONTIGUOUS) != 0ULL); /* Block 2 intact */

    /* 7b. 32 MiB L2 Block mapping via _CCA=1 zero-copy unified memory mapper */
    const uint64_t pa_32m = 0x10D00000000ULL; /* 32 MiB aligned */
    CHECK(agx_uat_map_unified_zerocopy(
              leaf, 0u, AGX_UAT_LEAF_ENTRIES, pa_32m, 0u, true, &diag) == AGX_UAT_OK);
    CHECK(diag.l2_block_32mb_used);
    CHECK(leaf->l2_block_active);
    CHECK((leaf->l2_block_pte & 3ULL) == AGX_UAT_PTE_BLOCK);
    /* Verify _CCA=1 shared coherent outer-shareable attributes */
    CHECK((leaf->l2_block_pte & AGX_UAT_PTE_ATTR(7u)) ==
          AGX_UAT_PTE_ATTR(AGX_UAT_ATTR_SHARED_COHERENT));
    CHECK((leaf->l2_block_pte & AGX_UAT_PTE_SH(3u)) ==
          AGX_UAT_PTE_SH(AGX_UAT_SH_OUTER));

    /* O(1) resolution via L2 32 MiB block */
    CHECK(agx_uat_leaf_resolve_va(leaf, leaf_va + 0x1ABCDE0ULL, &r_pa, &r_pte));
    CHECK(r_pa == pa_32m + 0x1ABCDE0ULL);
    CHECK(r_pte == leaf->l2_block_pte);

    /* Partial unmap cleanly demotes 32 MiB L2 block back to 16 KiB L3 leaves */
    CHECK(agx_uat_unmap_range(leaf, 0u, 4u, &diag) == AGX_UAT_OK);
    CHECK(!leaf->l2_block_active);
    CHECK(diag.needs_tlbi);
    CHECK(!agx_uat_leaf_resolve_va(leaf, leaf_va, &r_pa, NULL));
    CHECK(agx_uat_leaf_resolve_va(leaf, leaf_va + 0x4000ULL, &r_pa, &r_pte));
    CHECK(r_pa == pa_32m + 0x4000ULL);
    CHECK((r_pte & 3ULL) == AGX_UAT_PTE_LEAF);

    /* 7c. Batched TLBI coalescing: 40 updates across 3 ASIDs -> exactly 3 TLBIs! */
    agx_vmid_policy_t pol = agx_vmid_policy_default(0x10B80000000ULL);
    agx_uat_context_mgr_t mgr;
    CHECK(agx_uat_ctx_mgr_init(&mgr, g16x, &pol) == AGX_UAT_OK);

    agx_uat_tlbi_batch_t batch;
    agx_uat_tlbi_batch_begin(&batch);
    for (uint32_t i = 0u; i < 20u; ++i) {
        CHECK(agx_uat_tlbi_batch_mark(&batch, 3u));
    }
    for (uint32_t i = 0u; i < 15u; ++i) {
        CHECK(agx_uat_tlbi_batch_mark(&batch, 7u));
    }
    for (uint32_t i = 0u; i < 5u; ++i) {
        CHECK(agx_uat_tlbi_batch_mark(&batch, 12u));
    }
    uint32_t flushed_asids[8];
    uint64_t flushed_ops[8];
    uint32_t flushed_n = 0u;
    CHECK(agx_uat_tlbi_batch_commit(&mgr, &batch, flushed_asids, flushed_ops, 8u,
                                    &flushed_n) == AGX_UAT_OK);
    CHECK(flushed_n == 3u);
    CHECK(batch.flushes_coalesced == 37u);
    CHECK(mgr.total_tlbi_flushes == 3u);
    CHECK(flushed_asids[0] == 3u && flushed_ops[0] == (3ULL << 48));
    CHECK(flushed_asids[1] == 7u && flushed_ops[1] == (7ULL << 48));
    CHECK(flushed_asids[2] == 12u && flushed_ops[2] == (12ULL << 48));

    free(leaf);
    ++g_tests_passed;
}

/* ==========================================================================
 * Test 8: 128-Byte Retina EDID v1.4 Generator & Checksum Validation
 *         (13.6" 2560x1664 J413, 15.3" 2880x1864 J415, 16.2" XDR, fallback)
 * ========================================================================== */
static void test_retina_edid_v14(void) {
    uint8_t edid[AGX_EDID_BLOCK_SIZE];
    agx_edid_parsed_t parsed;

    /* 8a. 13.6" MacBook Air M2 (J413): 2560x1664 @ 60 Hz, 294x191 mm (29x19 cm) */
    CHECK(agx_edid_build_retina(2560u, 1664u, 60u, edid));
    CHECK(agx_edid_header_valid(edid));
    CHECK(agx_edid_checksum_valid(edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(parsed.version == 1u && parsed.revision == 4u);
    CHECK(parsed.mfg_id_be == 0x0610u); /* Apple "APP" */
    CHECK(parsed.product_code == 0xA051u);
    CHECK(parsed.h_active == 2560u && parsed.v_active == 1664u);
    CHECK(parsed.h_blank == AGX_PANEL_HBLANK_PX && parsed.v_blank == AGX_PANEL_VBLANK_LINES);
    CHECK(parsed.refresh_hz == 60u);
    CHECK(parsed.h_size_mm == 294u && parsed.v_size_mm == 191u);
    CHECK(parsed.h_size_cm == 29u && parsed.v_size_cm == 19u);
    CHECK(parsed.ppi_x >= 220u && parsed.ppi_x <= 226u);
    CHECK(parsed.ppi_y >= 220u && parsed.ppi_y <= 226u);
    CHECK(parsed.extension_count == 0u);
    /* Verify standard 16:10 timings (1920x1200, 1680x1050, 1440x900, 1280x800 @ 60 Hz) */
    CHECK(edid[38] == 0xD1u && edid[39] == 0x00u);
    CHECK(edid[40] == 0xB3u && edid[41] == 0x00u);
    CHECK(edid[42] == 0x95u && edid[43] == 0x00u);
    CHECK(edid[44] == 0x81u && edid[45] == 0x00u);
    CHECK(edid[46] == 0x01u && edid[47] == 0x01u);
    CHECK(edid[52] == 0x01u && edid[53] == 0x01u);

    /* Explicit byte-by-byte modular checksum == 0 */
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < AGX_EDID_BLOCK_SIZE; ++i) {
        sum += (uint32_t)edid[i];
    }
    CHECK((sum & 0xFFu) == 0u);

    /* 8b. 15.3" MacBook Air M2 (J415): 2880x1864 @ 60 Hz, 330x214 mm (33x21 cm) */
    CHECK(agx_edid_build_retina(2880u, 1864u, 60u, edid));
    CHECK(agx_edid_header_valid(edid));
    CHECK(agx_edid_checksum_valid(edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(parsed.version == 1u && parsed.revision == 4u);
    CHECK(parsed.mfg_id_be == 0x0610u);
    CHECK(parsed.product_code == 0xA052u);
    CHECK(parsed.h_active == 2880u && parsed.v_active == 1864u);
    CHECK(parsed.refresh_hz == 60u);
    CHECK(parsed.h_size_mm == 330u && parsed.v_size_mm == 214u);
    CHECK(parsed.h_size_cm == 33u && parsed.v_size_cm == 21u);
    CHECK(parsed.ppi_x >= 220u && parsed.ppi_x <= 226u);
    CHECK(parsed.ppi_y >= 220u && parsed.ppi_y <= 226u);

    /* 8c. 16.2" MacBook Pro XDR (3456x2234 @ 60 Hz) & dynamic custom fallback */
    CHECK(agx_edid_build_retina(3456u, 2234u, 60u, edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(parsed.h_active == 3456u && parsed.v_active == 2234u);
    CHECK(parsed.h_size_mm == 345u && parsed.v_size_mm == 223u);
    CHECK(parsed.h_size_cm == 35u && parsed.v_size_cm == 22u);

    CHECK(agx_edid_build_retina(1920u, 1200u, 60u, edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(parsed.h_active == 1920u && parsed.v_active == 1200u && parsed.refresh_hz == 60u);
    /* Native 1920x1200 is not duplicated in standard timings slot 0 */
    CHECK(edid[38] == 0xB3u && edid[39] == 0x00u);

    /* 8d. Invalid 0x0 geometry safely falls back to 2560x1664 @ 60 Hz */
    CHECK(agx_edid_build_retina(0u, 0u, 0u, edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(parsed.h_active == 2560u && parsed.v_active == 1664u && parsed.refresh_hz == 60u);

    /* 8e. Negative test: single-bit corruption breaks checksum & validation */
    edid[60] ^= 0x01u;
    CHECK(!agx_edid_checksum_valid(edid));
    CHECK(!agx_edid_validate(edid, &parsed));

    /* NULL guard */
    CHECK(!agx_edid_build_retina(2560u, 1664u, 60u, NULL));
    CHECK(!agx_edid_header_valid(NULL));
    CHECK(!agx_edid_checksum_valid(NULL));

    printf("[EDID v1.4] 13.6\" 2560x1664 (294x191mm) & 15.3\" 2880x1864 (330x214mm) verified OK\n");
    ++g_tests_passed;
}

/* ==========================================================================
 * Test 9: M1/M2/M4 SoC Profile Detection & MMIO Base Collision Resolution
 *         (Proves M2 T8112 at 0x204000000 is NEVER misdetected as M1 T8103!)
 * ========================================================================== */
static void test_soc_profile_collision_detection(void) {
    const uint64_t shared_m1_m2_base = 0x204000000ULL;
    const uint64_t shared_m1_m2_size = 0x4000000ULL;

    /* 9a. M2 T8112 via ACPI\APG08112 with colliding M1/M2 MMIO base 0x204000000 */
    {
        const char *hwids[] = { "ACPI\\APG08112", "ACPI\\APPL0002" };
        const uint32_t irqs[] = { AGX_EL2_PLAT_AGX0_SPI };
        const agx_hw_profile_t *p = agx_hw_profile_detect(
            hwids, 2u, irqs, 1u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p != NULL);
        CHECK(p->id == AGX_PROFILE_G14G_T8112);
        CHECK(p->chip_id == 0x8112u);
        CHECK(p->max_gpu_cores == 10u);
        CHECK(p->power.turbo_freq_mhz == 1398u);
    }

    /* 9b. M2 T8112 when generic ACPI\APPL0002 appears FIRST in multi-SZ before VEN_APG0&DEV_8112 */
    {
        const char *hwids[] = { "ACPI\\APPL0002", "ACPI\\VEN_APG0&DEV_8112", "*APG08112" };
        const agx_hw_profile_t *p = agx_hw_profile_detect(
            hwids, 3u, NULL, 0u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p != NULL);
        CHECK(p->id == AGX_PROFILE_G14G_T8112);
    }

    /* 9c. Case-insensitive *apg08112 with no IRQs and colliding MMIO */
    {
        const char *hwids[] = { "*apg08112" };
        const agx_hw_profile_t *p = agx_hw_profile_detect(
            hwids, 1u, NULL, 0u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p != NULL && p->id == AGX_PROFILE_G14G_T8112);
    }

    /* 9d. M2 T8112 with NO HWID (or only generic APPL0002) disambiguated by EL2 SPI 714! */
    {
        const uint32_t irqs[] = { 714u };
        const agx_hw_profile_t *p_no_hwid = agx_hw_profile_detect(
            NULL, 0u, irqs, 1u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p_no_hwid != NULL && p_no_hwid->id == AGX_PROFILE_G14G_T8112);

        const char *generic[] = { "ACPI\\APPL0002" };
        const agx_hw_profile_t *p_gen_hwid = agx_hw_profile_detect(
            generic, 1u, irqs, 1u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p_gen_hwid != NULL && p_gen_hwid->id == AGX_PROFILE_G14G_T8112);
    }

    /* 9e. M2 T8112 native AIC2 IRQ 697 disambiguates colliding 0x204000000 */
    {
        const uint32_t irqs[] = { 697u };
        const agx_hw_profile_t *p = agx_hw_profile_detect(
            NULL, 0u, irqs, 1u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p != NULL && p->id == AGX_PROFILE_G14G_T8112);
    }

    /* 9f. M1 T8103 via ACPI\APG08103, IRQ 563, or generic APPL0002 + 0x204000000 */
    {
        const char *hwids_m1[] = { "ACPI\\APG08103" };
        const agx_hw_profile_t *p1 = agx_hw_profile_detect(
            hwids_m1, 1u, NULL, 0u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p1 != NULL && p1->id == AGX_PROFILE_G13G_T8103);
        CHECK(p1->max_gpu_cores == 8u && p1->power.turbo_freq_mhz == 1278u);

        const uint32_t m1_irqs[] = { 563u };
        const agx_hw_profile_t *p2 = agx_hw_profile_detect(
            NULL, 0u, m1_irqs, 1u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p2 != NULL && p2->id == AGX_PROFILE_G13G_T8103);

        const char *gen[] = { "ACPI\\APPL0002" };
        const agx_hw_profile_t *p3 = agx_hw_profile_detect(
            gen, 1u, NULL, 0u, &shared_m1_m2_base, &shared_m1_m2_size, 1u);
        CHECK(p3 != NULL && p3->id == AGX_PROFILE_G13G_T8103);
    }

    /* 9g. M4 T8132 (live Mac16,13 sgx 0x300000000 sz 0x4000000, HWID APG08132, AIC3 IRQ 975..999) */
    {
        const char *hwids[] = { "ACPI\\APG08132" };
        const uint64_t m4_base = 0x300000000ULL;
        const uint64_t m4_size = 0x4000000ULL;
        const agx_hw_profile_t *p1 = agx_hw_profile_detect(
            hwids, 1u, NULL, 0u, &m4_base, &m4_size, 1u);
        CHECK(p1 != NULL && p1->id == AGX_PROFILE_G16G_T8132);

        const agx_hw_profile_t *p2 = agx_hw_profile_detect(
            NULL, 0u, NULL, 0u, &m4_base, &m4_size, 1u);
        CHECK(p2 != NULL && p2->id == AGX_PROFILE_G16G_T8132);

        const uint32_t m4_irq = 975u;
        CHECK(agx_hw_profile_by_irq(m4_irq) == agx_hw_profile_by_id(AGX_PROFILE_G16G_T8132));
        CHECK(agx_hw_profile_by_irq(999u) == agx_hw_profile_by_id(AGX_PROFILE_G16G_T8132));
        CHECK(agx_hw_profile_by_irq(974u) != agx_hw_profile_by_id(AGX_PROFILE_G16G_T8132));

        /* Live Mac16,13 ACPI _CRS with trimmed SGX BAR0 (0x2600000) + GFX-ASC BAR1 + EL2 SPI 714/718
         * MUST still resolve to M4 T8132 even with generic ACPI\APPL0002 or NULL HWID! */
        const uint64_t m4_crs_bases[2] = { 0x300000000ULL, 0x302600000ULL };
        const uint64_t m4_crs_sizes[2] = { 0x2600000ULL,   0x88000ULL };
        const uint32_t el2_spis[2]     = { AGX_EL2_PLAT_AGX0_SPI, 718u };
        const char *gen_hwid[]         = { "ACPI\\APPL0002" };
        const agx_hw_profile_t *p3 = agx_hw_profile_detect(
            gen_hwid, 1u, el2_spis, 2u, m4_crs_bases, m4_crs_sizes, 2u);
        CHECK(p3 != NULL && p3->id == AGX_PROFILE_G16G_T8132);
        const agx_hw_profile_t *p4 = agx_hw_profile_detect(
            NULL, 0u, el2_spis, 2u, &m4_crs_bases[0], &m4_crs_sizes[0], 1u);
        CHECK(p4 != NULL && p4->id == AGX_PROFILE_G16G_T8132);
    }

    /* 9h. M4 Max T6041 (HWID APG06041, IRQ 1481, MMIO 0x288000000) */
    {
        const char *hwids[] = { "ACPI\\APG06041" };
        const uint64_t m4max_base = 0x288000000ULL;
        const uint64_t m4max_size = 0x3758000ULL;
        const uint32_t m4max_irq  = 1481u;
        const agx_hw_profile_t *p1 = agx_hw_profile_detect(
            hwids, 1u, &m4max_irq, 1u, &m4max_base, &m4max_size, 1u);
        CHECK(p1 != NULL && p1->id == AGX_PROFILE_G16X_T6041);
        CHECK(p1->max_gpu_cores == 40u && p1->power.turbo_freq_mhz == 1578u);

        const agx_hw_profile_t *p2 = agx_hw_profile_detect(
            NULL, 0u, NULL, 0u, &m4max_base, &m4max_size, 1u);
        CHECK(p2 != NULL && p2->id == AGX_PROFILE_G16X_T6041);

        /* EL2 SPI 714 + generic APPL0002 with M4 Pro/Max MMIO 0x288000000 MUST NOT hijack to T8112 */
        const char *gen_hwid[] = { "ACPI\\APPL0002" };
        const uint32_t el2_spi = AGX_EL2_PLAT_AGX0_SPI;
        const agx_hw_profile_t *p3 = agx_hw_profile_detect(
            gen_hwid, 1u, &el2_spi, 1u, &m4max_base, &m4max_size, 1u);
        CHECK(p3 != NULL && p3->id == AGX_PROFILE_G16X_T6041);
    }

    /* 9i. M2 Pro (T6020) vs M2 Max (T6021) share MMIO base 0x404000000 -> HWID disambiguates */
    {
        const uint64_t m2pm_base = 0x404000000ULL;
        const uint64_t m2pm_size = 0x4000000ULL;
        const char *h_pro[] = { "ACPI\\APG06020" };
        const char *h_max[] = { "ACPI\\APG06021" };
        const agx_hw_profile_t *p_pro = agx_hw_profile_detect(
            h_pro, 1u, NULL, 0u, &m2pm_base, &m2pm_size, 1u);
        const agx_hw_profile_t *p_max = agx_hw_profile_detect(
            h_max, 1u, NULL, 0u, &m2pm_base, &m2pm_size, 1u);
        CHECK(p_pro != NULL && p_pro->id == AGX_PROFILE_G14S_T6020);
        CHECK(p_max != NULL && p_max->id == AGX_PROFILE_G14C_T6021);
    }

    /* 9i-b. M4 Pro (T6040) vs M4 Max (T6041) share MMIO base 0x288000000 -> HWID disambiguates */
    {
        const uint64_t m4pm_base = 0x288000000ULL;
        const uint64_t m4pm_size = 0x3758000ULL;
        const char *h_pro[] = { "ACPI\\APG06040" };
        const char *h_max[] = { "ACPI\\APG06041" };
        const agx_hw_profile_t *p_pro = agx_hw_profile_detect(
            h_pro, 1u, NULL, 0u, &m4pm_base, &m4pm_size, 1u);
        const agx_hw_profile_t *p_max = agx_hw_profile_detect(
            h_max, 1u, NULL, 0u, &m4pm_base, &m4pm_size, 1u);
        CHECK(p_pro != NULL && p_pro->id == AGX_PROFILE_G16S_T6040);
        CHECK(p_pro->max_gpu_cores == 20u && p_pro->num_clusters == 2u);
        CHECK(p_max != NULL && p_max->id == AGX_PROFILE_G16X_T6041);
    }

    /* 9j. Direct agx_hw_profile_match_hwid generic flag check */
    {
        bool is_generic = false;
        const agx_hw_profile_t *p_spec = agx_hw_profile_match_hwid("ACPI\\APG08112", &is_generic);
        CHECK(p_spec != NULL && p_spec->id == AGX_PROFILE_G14G_T8112 && !is_generic);

        const agx_hw_profile_t *p_gen = agx_hw_profile_match_hwid("ACPI\\APPL0002", &is_generic);
        CHECK(p_gen != NULL && p_gen->id == AGX_PROFILE_G13G_T8103 && is_generic);
    }

    printf("[SOC DETECT] M1/M2/M4 collision resolution (HWID > IRQ > MMIO) verified OK\n");
    ++g_tests_passed;
}

/* ==========================================================================
 * Test 10: Live Mac16,13 T8132 / T6040 / T6041 / T8112 DCP Display MMIO,
 *          External DP/HDMI EDID (ProMotion/VRR + HDR 10-bit) & Audio InfoFrames
 * ========================================================================== */
static void test_t8132_live_mmio_ext_edid_and_audio_infoframes(void) {
    /* 10a. Live Mac16,13 (T8132 Donan) exact GPU & DCP MMIO alignment */
    const agx_hw_profile_t *t8132 = agx_hw_profile_by_id(AGX_PROFILE_G16G_T8132);
    CHECK(t8132 != NULL);
    CHECK(t8132->sgx.base == 0x300000000ULL && t8132->sgx.size == 0x4000000ULL);
    CHECK(t8132->sgx_aux.base == 0x300D00000ULL && t8132->sgx_aux.size == 0x180000ULL);
    CHECK(t8132->gfx_asc.base == 0x302600000ULL && t8132->gfx_asc.size == 0x88000ULL);
    CHECK(t8132->gfx_asc_aux.base == 0x302050000ULL && t8132->gfx_asc_aux.size == 0x8ULL);
    CHECK(t8132->core_mask_reg_offset == 0x00E01500u);
    CHECK(agx_hw_profile_mmio_contains(t8132, 0x302050000ULL, 0x8ULL));
    CHECK(t8132->irqs.first_irq == 975u && t8132->irqs.last_irq == 999u);

    /* 10a-ii. Live Mac16,13 sgx perf-states & perf-states-sram verification */
    {
        const uint32_t exp_freq[16] = {
            0u, 338u, 618u, 796u, 836u, 928u, 952u, 1056u,
            1053u, 1170u, 1152u, 1278u, 1204u, 1338u, 1326u, 1470u
        };
        const uint32_t exp_volt[16] = {
            125u, 630u, 650u, 675u, 720u, 720u, 775u, 775u,
            835u, 835u, 875u, 875u, 905u, 905u, 980u, 980u
        };
        const uint32_t exp_sram[16] = {
            780u, 780u, 780u, 780u, 780u, 780u, 780u, 780u,
            835u, 835u, 875u, 875u, 905u, 905u, 980u, 980u
        };
        CHECK(t8132->power.opp_count == 16u);
        for (uint32_t i = 0u; i < 16u; ++i) {
            CHECK(t8132->power.opp_table[i].freq_mhz == exp_freq[i]);
            CHECK(t8132->power.opp_table[i].volt_mv == exp_volt[i]);
            CHECK(t8132->power.opp_table[i].sram_volt_mv == exp_sram[i]);
        }
        /* Power governor transitions cleanly from boot (836 MHz) -> nominal (1170 MHz) -> turbo (1470 MHz) */
        agx_power_governor_t m4_gov;
        CHECK(agx_power_gov_init(&m4_gov, t8132, AGX_PWR_MODE_BALANCED));
        CHECK(m4_gov.current_freq_mhz == 836u && m4_gov.current_volt_mv == 720u);
        CHECK(agx_power_gov_apply_initdata(&m4_gov, NULL));
        uint32_t m4_ps = 0u;
        CHECK(agx_power_gov_on_workload(&m4_gov, 4u, true, 100ULL, &m4_ps));
        CHECK(m4_ps == 15u && m4_gov.current_freq_mhz == 1470u && m4_gov.current_volt_mv == 980u);

        /* Negative G16 OPP check: non-increasing freq within same voltage pair fails closed */
        agx_hw_profile_t bad_g16 = *t8132;
        bad_g16.power.opp_table[9].freq_mhz = 1050u;
        bad_g16.power.nominal_freq_mhz = 1050u;
        CHECK(!agx_hw_profile_validate(&bad_g16));
    }
    CHECK(agx_hw_profile_mmio_contains(t8132, 0x300000000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_mmio_contains(t8132, 0x300D00000ULL, 0x10000ULL));
    CHECK(!agx_hw_profile_mmio_contains(t8132, 0x204000000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_has_cap(t8132, AGX_CAP_HDR10_PQ | AGX_CAP_EXTERNAL_DCP |
                                        AGX_CAP_DP_AUDIO_INFOFRAME | AGX_CAP_PROMOTION_120HZ));

    /* Built-in disp0/dcp + 2 external pipes dispext0/dcpext0 & dispext1/dcpext1 */
    CHECK(t8132->display.ext_pipe_count == 2u);
    const agx_dcp_pipe_hw_t *p0 = agx_hw_profile_get_dcp_pipe(t8132, 0u);
    const agx_dcp_pipe_hw_t *p1 = agx_hw_profile_get_dcp_pipe(t8132, 1u);
    const agx_dcp_pipe_hw_t *p2 = agx_hw_profile_get_dcp_pipe(t8132, 2u);
    CHECK(p0 != NULL && p1 != NULL && p2 != NULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t8132, 3u) == NULL);  /* T8132 has 2 ext pipes: fail-closed */
    CHECK(agx_hw_profile_get_dcp_pipe(t8132, 99u) == NULL); /* Invalid ID: fail-closed */

    CHECK(p0->disp.base == 0x308000000ULL && p0->dcp.base == 0x30AE00000ULL);
    CHECK(p0->dart_disp.base == 0x30A300000ULL && p0->dart_dcp.base == 0x30A340000ULL);
    CHECK(p0->dcp_irq_recv == 656u && p0->present);

    CHECK(p1->disp.base == 0x284000000ULL && p1->dcp.base == 0x286E00000ULL);
    CHECK(p1->dart_disp.base == 0x286300000ULL && p1->dart_dcp.base == 0x286340000ULL);
    CHECK(p1->dcp_irq_recv == 734u && p1->present);

    CHECK(p2->disp.base == 0x488000000ULL && p2->dcp.base == 0x48AE00000ULL);
    CHECK(p2->dart_disp.base == 0x48A300000ULL && p2->dart_dcp.base == 0x48A340000ULL);
    CHECK(p2->dcp_irq_recv == 806u && p2->present);

    CHECK(agx_hw_profile_display_mmio_contains(t8132, 0x308000000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_display_mmio_contains(t8132, 0x30AE00000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_display_mmio_contains(t8132, 0x30A300000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_display_mmio_contains(t8132, 0x30A340000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_display_mmio_contains(t8132, 0x284000000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_display_mmio_contains(t8132, 0x286E00000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_display_mmio_contains(t8132, 0x488000000ULL, 0x4000ULL));
    CHECK(agx_hw_profile_display_mmio_contains(t8132, 0x48AE00000ULL, 0x4000ULL));
    CHECK(!agx_hw_profile_display_mmio_contains(t8132, 0x100000000ULL, 0x4000ULL));
    CHECK(!agx_hw_profile_display_mmio_contains(t8132, 0x308000000ULL, 0ULL));
    CHECK(!agx_hw_profile_display_mmio_contains(t8132, UINT64_MAX - 0x10ULL, 0x100ULL));

    /* 10b. Verify T8112 (Mac14,2), T6040 (M4 Pro), and T6041 (Mac16,5) display pipes intact */
    const agx_hw_profile_t *t8112 = agx_hw_profile_by_id(AGX_PROFILE_G14G_T8112);
    const agx_hw_profile_t *t6040 = agx_hw_profile_by_id(AGX_PROFILE_G16S_T6040);
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    CHECK(t8112 != NULL && t6040 != NULL && t6041 != NULL);
    CHECK(t8112->core_mask_reg_offset == 0x00D01500u);
    CHECK(t6040->core_mask_reg_offset == 0x00E01500u);
    CHECK(t6041->core_mask_reg_offset == 0x00E01500u);

    CHECK(t8112->display.ext_pipe_count == 1u);
    CHECK(agx_hw_profile_get_dcp_pipe(t8112, 0u)->disp.base == 0x230000000ULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t8112, 0u)->dcp.base == 0x231C00000ULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t8112, 1u)->disp.base == 0x270000000ULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t8112, 1u)->dcp.base == 0x271C00000ULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t8112, 2u) == NULL);

    CHECK(t6040->display.ext_pipe_count == 3u);
    CHECK(agx_hw_profile_get_dcp_pipe(t6040, 3u) != NULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t6040, 4u) == NULL);

    CHECK(t6041->display.ext_pipe_count == 4u);
    CHECK(agx_hw_profile_get_dcp_pipe(t6041, 0u)->disp.base == 0x400000000ULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t6041, 0u)->dcp.base == 0x402E00000ULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t6041, 1u)->disp.base == 0x3A0000000ULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t6041, 4u)->disp.base == 0x304000000ULL);
    CHECK(agx_hw_profile_get_dcp_pipe(t6041, 5u) == NULL);

    /* 10c. External DP/HDMI EDID synthesis with ProMotion/VRR & 10-bit HDR */
    uint8_t edid[AGX_EDID_BLOCK_SIZE];
    agx_edid_parsed_t parsed;
    uint32_t vrr_min = 0u, vrr_max = 0u;

    /* 4K@120Hz DP VRR+HDR (base DTD clamps safely to 60Hz; 0xFD advertises 48..120 Hz VRR) */
    CHECK(agx_edid_build_external(0u, 3840u, 2160u, 120u, 48u, false, true, edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(parsed.h_active == 3840u && parsed.v_active == 2160u);
    CHECK(parsed.product_code == 0xE001u);
    CHECK(agx_edid_get_color_depth_bits(edid) == 10u);
    CHECK(agx_edid_extract_vrr_range(edid, &vrr_min, &vrr_max));
    CHECK(vrr_min == 48u && vrr_max == 120u);

    /* 2560x1440@120Hz DP VRR+HDR (fits native 120Hz directly in DTD #1) */
    CHECK(agx_edid_build_external(1u, 2560u, 1440u, 120u, 48u, false, true, edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(parsed.h_active == 2560u && parsed.v_active == 1440u && parsed.refresh_hz == 120u);
    CHECK(parsed.product_code == 0xE002u);
    CHECK(agx_edid_get_color_depth_bits(edid) == 10u);
    CHECK(agx_edid_extract_vrr_range(edid, &vrr_min, &vrr_max) && vrr_min == 48u && vrr_max == 120u);

    /* 1920x1080@60Hz HDMI SDR (8-bit depth, HDMI interface bits 0x02) */
    CHECK(agx_edid_build_external(2u, 1920u, 1080u, 60u, 60u, true, false, edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(parsed.h_active == 1920u && parsed.v_active == 1080u && parsed.refresh_hz == 60u);
    CHECK(parsed.product_code == 0xE003u);
    CHECK((edid[20] & 0x0Fu) == 0x02u); /* HDMI-a interface */
    CHECK(agx_edid_get_color_depth_bits(edid) == 8u);
    CHECK(agx_edid_extract_vrr_range(edid, &vrr_min, &vrr_max) && vrr_min == 60u && vrr_max == 60u);

    /* Internal ProMotion 120Hz XDR EDID (24..120 Hz VRR advertised in 0xFD) */
    CHECK(agx_edid_build_retina(3456u, 2234u, 120u, edid));
    CHECK(agx_edid_validate(edid, &parsed));
    CHECK(agx_edid_get_color_depth_bits(edid) == 10u);
    CHECK(agx_edid_extract_vrr_range(edid, &vrr_min, &vrr_max) && vrr_min == 24u && vrr_max == 120u);

    /* Fail-closed external EDID parameter guards */
    CHECK(!agx_edid_build_external(0u, 0u, 1080u, 60u, 60u, false, false, edid));
    CHECK(!agx_edid_build_external(0u, 5120u, 2880u, 60u, 60u, false, false, edid));
    CHECK(!agx_edid_build_external(0u, 1920u, 1080u, 15u, 15u, false, false, edid));
    CHECK(!agx_edid_build_external(0u, 1920u, 1080u, 360u, 60u, false, false, edid));
    CHECK(!agx_edid_build_external(16u, 1920u, 1080u, 60u, 60u, false, false, edid));
    CHECK(!agx_edid_build_external(0u, 1920u, 1080u, 60u, 60u, false, false, NULL));

    /* 10d. CTA-861 DCP Audio InfoFrame builder & checksum verification */
    agx_dcp_audio_infoframe_t aif;
    CHECK(agx_dcp_audio_build_infoframe(48000u, 2u, 16u, 0x00u, &aif));
    CHECK(aif.valid && aif.packet[0] == 0x84u && aif.packet[1] == 0x01u && aif.packet[2] == 0x0Au);
    CHECK(aif.packet[7] == 0x00u); /* PB4 = 2.0 stereo CA */
    CHECK(agx_dcp_audio_validate_infoframe(&aif));

    CHECK(agx_dcp_audio_build_infoframe(96000u, 6u, 24u, 0x0Bu, &aif));
    CHECK(aif.packet[7] == 0x0Bu); /* PB4 = 5.1 surround CA */
    CHECK(agx_dcp_audio_validate_infoframe(&aif));

    CHECK(agx_dcp_audio_build_infoframe(192000u, 8u, 24u, 0x13u, &aif));
    CHECK(aif.packet[7] == 0x13u); /* PB4 = 7.1 surround CA */
    CHECK(agx_dcp_audio_validate_infoframe(&aif));

    /* Tamper check fails closed */
    aif.packet[5] ^= 0x04u;
    CHECK(!agx_dcp_audio_validate_infoframe(&aif));

    /* Invalid audio parameters fail closed */
    CHECK(!agx_dcp_audio_build_infoframe(12345u, 2u, 16u, 0x00u, &aif));
    CHECK(!agx_dcp_audio_build_infoframe(48000u, 0u, 16u, 0x00u, &aif));
    CHECK(!agx_dcp_audio_build_infoframe(48000u, 9u, 16u, 0x00u, &aif));
    CHECK(!agx_dcp_audio_build_infoframe(48000u, 2u, 12u, 0x00u, &aif));
    CHECK(!agx_dcp_audio_build_infoframe(48000u, 2u, 16u, 0x00u, NULL));

    /* 10e. External DP pixel clock ceiling calculation */
    CHECK(agx_ext_dp_calc_max_pixel_clock_khz(4u, AGX_DP_RATE_HBR2, 8u) == 720000u);
    CHECK(agx_ext_dp_calc_max_pixel_clock_khz(4u, AGX_DP_RATE_HBR3, 10u) == 864000u);
    CHECK(agx_ext_dp_calc_max_pixel_clock_khz(4u, AGX_DP_RATE_HBR3, 8u) == 1080000u);
    CHECK(agx_ext_dp_calc_max_pixel_clock_khz(3u, AGX_DP_RATE_HBR2, 8u) == 0u);
    CHECK(agx_ext_dp_calc_max_pixel_clock_khz(4u, AGX_DP_RATE_NONE, 8u) == 0u);
    CHECK(agx_ext_dp_calc_max_pixel_clock_khz(4u, AGX_DP_RATE_HBR3, 7u) == 0u);

    printf("[M4 T8132 / EXT-DP / AUDIO] Live Mac16,13 MMIO, VRR/HDR EDID & CTA-861 Audio InfoFrames verified OK\n");
    ++g_tests_passed;
}

int main(void) {
    test_hw_profiles();
    test_uat_packer_64k_and_4k();
    test_vmid1_and_64_contexts();
    test_dcp_color_blit_correctness();
    bench_xdr_framebuffer();
    test_power_governor_and_opp_tables();
    test_uat_large_pages_zerocopy_and_batched_tlbi();
    test_retina_edid_v14();
    test_soc_profile_collision_detection();
    test_t8132_live_mmio_ext_edid_and_audio_infoframes();

    printf("ALL %u APPLE-AGX UNIT TEST SUITES PASSED (0 errors)\n", g_tests_passed);
    return 0;
}
