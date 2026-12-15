/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * AsiWin Wave 13 — Comprehensive Unit & Fuzz Test Suite for Apple M4 FEAT_NV2
 * Nested Hyper-V / VBS / HVCI / WSL2 EL2 Modules:
 *   - hv_win_nv2_state.{h,c}
 *   - hv_win_nv2_s2.{h,c}
 *   - hv_win_nv2_gic_timer.{h,c}
 *
 * Compiled with:
 *   clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hv_win_nv2_gic_timer.h"
#include "hv_win_nv2_s2.h"
#include "hv_win_nv2_state.h"

/* ============================================================================
 * Test Harness
 * ============================================================================ */

static int g_tests_run = 0;
static int g_tests_passed = 0;
static uint64_t g_assertions = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_assertions++;                                                                            \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define RUN_TEST(fn)                                                                               \
    do {                                                                                           \
        g_tests_run++;                                                                             \
        fn();                                                                                      \
        g_tests_passed++;                                                                          \
        printf("[PASS] %s\n", #fn);                                                                \
    } while (0)

/* ============================================================================
 * Mock Apple M4 EL2 Hardware Backend
 * ============================================================================ */

enum mock_tlbi_kind {
    MOCK_TLBI_WRITE_VTTBR = 1,
    MOCK_TLBI_IPAS2E1IS = 2,
    MOCK_TLBI_VMALLS12E1IS = 3,
    MOCK_TLBI_ASIDE1OS = 4,
    MOCK_TLBI_VAE1OS = 5,
    MOCK_TLBI_VMALLE1OS = 6
};

struct mock_tlbi_event {
    enum mock_tlbi_kind kind;
    uint16_t active_vmid;
    uint64_t arg;
};

#define MOCK_TLBI_LOG_CAP 128u
#define MOCK_L1_PT_PAGES  64u
#define MOCK_L0_MAPS_CAP  64u

struct mock_l0_map {
    bool active;
    uint64_t l1_ipa_16k;
    uint64_t host_pa_16k;
    uint8_t perm;
};

struct mock_m4_hw {
    /* CPU registers */
    struct nv2_el1_reg_bank phys_el1;
    uint64_t phys_hcr_el2;
    uint64_t phys_vncr_el2;
    uint64_t phys_elr_el2;
    uint64_t phys_spsr_el2;
    uint64_t phys_vttbr_el2;
    uint32_t safe_wfe_count;
    uint32_t vncr_map_count;
    bool fail_vncr_map;

    /* GICv3 physical M4 ICH_*_EL2 (8 LRs on M4) */
    uint64_t hw_lrs[NV2_GIC_M4_MAX_HW_LRS];
    uint64_t hw_ich_hcr;
    uint64_t hw_ich_vmcr;
    uint64_t hw_ich_ap0r0;
    uint64_t hw_ich_ap1r0;
    bool l1_ppi_level[32];

    /* Timers */
    uint64_t cntpct;
    uint64_t hw_cntvoff;
    uint64_t hw_cnthp_cval;
    uint64_t hw_cnthp_ctl;

    /* Stage-2 & TLBI trace */
    struct mock_tlbi_event tlbi_log[MOCK_TLBI_LOG_CAP];
    uint32_t tlbi_log_len;
    uint64_t last_installed_pte;
    uint16_t last_installed_vmid;
    uint64_t last_installed_ipa;

    /* Mock L1 guest memory holding 4 KiB Stage-2 page tables */
    uint64_t pt_base_l1_ipa;
    uint64_t pt_mem[MOCK_L1_PT_PAGES][512]; /* 64 x 4 KiB pages */

    /* Mock L0 Stage-2 explicit mappings (fallback = identity on normal DRAM) */
    struct mock_l0_map l0_maps[MOCK_L0_MAPS_CAP];
    uint32_t num_l0_maps;
    bool l0_identity_fallback;
};

static struct mock_m4_hw g_hw;
static uint64_t g_nvmem[NV2_NVMEM_WORDS];

static void mock_hw_reset(void)
{
    memset(&g_hw, 0, sizeof(g_hw));
    memset(g_nvmem, 0, sizeof(g_nvmem));
    g_hw.pt_base_l1_ipa = 0x0000010020000000ULL;
    g_hw.l0_identity_fallback = true;
}

static void mock_record_tlbi(struct mock_m4_hw *hw, enum mock_tlbi_kind kind, uint64_t arg)
{
    if (hw->tlbi_log_len < MOCK_TLBI_LOG_CAP) {
        struct mock_tlbi_event *e = &hw->tlbi_log[hw->tlbi_log_len++];
        e->kind = kind;
        e->active_vmid = nv2_vttbr_extract_vmid(hw->phys_vttbr_el2);
        e->arg = arg;
    }
}

static void mock_add_l0_map(struct mock_m4_hw *hw, uint64_t l1_ipa_16k,
                            uint64_t host_pa_16k, uint8_t perm)
{
    CHECK(hw->num_l0_maps < MOCK_L0_MAPS_CAP);
    struct mock_l0_map *m = &hw->l0_maps[hw->num_l0_maps++];
    m->active = true;
    m->l1_ipa_16k = l1_ipa_16k & NV2_HOST_PAGE_MASK;
    m->host_pa_16k = host_pa_16k & NV2_HOST_PAGE_MASK;
    m->perm = perm;
}

/* S2 HW callbacks */
static bool mock_read_l1_ipa_u64(void *ctx, uint64_t l1_ipa, uint64_t *out_val)
{
    struct mock_m4_hw *hw = (struct mock_m4_hw *)ctx;
    if (l1_ipa < hw->pt_base_l1_ipa) {
        return false;
    }
    uint64_t off = l1_ipa - hw->pt_base_l1_ipa;
    uint64_t page = off >> 12;
    uint64_t idx = (off & 0xFFFULL) >> 3;
    if (page >= MOCK_L1_PT_PAGES) {
        return false;
    }
    *out_val = hw->pt_mem[page][idx];
    return true;
}

static bool mock_resolve_l0_s2(void *ctx, uint64_t l1_ipa_16k,
                               uint64_t *out_host_pa_16k, uint8_t *out_l0_perm)
{
    struct mock_m4_hw *hw = (struct mock_m4_hw *)ctx;
    uint64_t key = l1_ipa_16k & NV2_HOST_PAGE_MASK;
    for (uint32_t i = 0; i < hw->num_l0_maps; i++) {
        if (hw->l0_maps[i].active && hw->l0_maps[i].l1_ipa_16k == key) {
            *out_host_pa_16k = hw->l0_maps[i].host_pa_16k;
            *out_l0_perm = hw->l0_maps[i].perm;
            return true;
        }
    }
    if (hw->l0_identity_fallback) {
        *out_host_pa_16k = key;
        *out_l0_perm = NV2_PERM_RWX;
        return true;
    }
    return false;
}

static uint64_t mock_hw_read_vttbr(void *ctx)
{
    return ((struct mock_m4_hw *)ctx)->phys_vttbr_el2;
}

static void mock_hw_write_vttbr(void *ctx, uint64_t vttbr)
{
    struct mock_m4_hw *hw = (struct mock_m4_hw *)ctx;
    hw->phys_vttbr_el2 = vttbr;
    mock_record_tlbi(hw, MOCK_TLBI_WRITE_VTTBR, vttbr);
}

static void mock_hw_install_s2_pte(void *ctx, uint16_t hw_vmid,
                                   uint64_t l2_ipa_16k, uint64_t hw_pte)
{
    struct mock_m4_hw *hw = (struct mock_m4_hw *)ctx;
    hw->last_installed_vmid = hw_vmid;
    hw->last_installed_ipa = l2_ipa_16k;
    hw->last_installed_pte = hw_pte;
}

static void mock_hw_tlbi_ipas2e1is(void *ctx, uint64_t ipa_16k)
{
    mock_record_tlbi((struct mock_m4_hw *)ctx, MOCK_TLBI_IPAS2E1IS, ipa_16k);
}

static void mock_hw_tlbi_vmalls12e1is(void *ctx)
{
    mock_record_tlbi((struct mock_m4_hw *)ctx, MOCK_TLBI_VMALLS12E1IS, 0ULL);
}

static void mock_hw_tlbi_aside1os(void *ctx, uint64_t op)
{
    mock_record_tlbi((struct mock_m4_hw *)ctx, MOCK_TLBI_ASIDE1OS, op);
}

static void mock_hw_tlbi_vae1os(void *ctx, uint64_t op)
{
    mock_record_tlbi((struct mock_m4_hw *)ctx, MOCK_TLBI_VAE1OS, op);
}

static void mock_hw_tlbi_vmalle1os(void *ctx)
{
    mock_record_tlbi((struct mock_m4_hw *)ctx, MOCK_TLBI_VMALLE1OS, 0ULL);
}

static struct nv2_s2_hw_ops make_s2_ops(struct mock_m4_hw *hw)
{
    struct nv2_s2_hw_ops ops = {
        .ctx = hw,
        .read_l1_ipa_u64 = mock_read_l1_ipa_u64,
        .resolve_l0_s2 = mock_resolve_l0_s2,
        .hw_read_vttbr = mock_hw_read_vttbr,
        .hw_write_vttbr = mock_hw_write_vttbr,
        .hw_install_s2_pte = mock_hw_install_s2_pte,
        .hw_tlbi_ipas2e1is = mock_hw_tlbi_ipas2e1is,
        .hw_tlbi_vmalls12e1is = mock_hw_tlbi_vmalls12e1is,
        .hw_tlbi_aside1os = mock_hw_tlbi_aside1os,
        .hw_tlbi_vae1os = mock_hw_tlbi_vae1os,
        .hw_tlbi_vmalle1os = mock_hw_tlbi_vmalle1os,
    };
    return ops;
}

/* GIC HW callbacks */
static uint64_t mock_gic_read_lr(void *ctx, uint32_t lr)
{
    CHECK(lr < NV2_GIC_M4_MAX_HW_LRS);
    return ((struct mock_m4_hw *)ctx)->hw_lrs[lr];
}

static void mock_gic_write_lr(void *ctx, uint32_t lr, uint64_t val)
{
    CHECK(lr < NV2_GIC_M4_MAX_HW_LRS);
    ((struct mock_m4_hw *)ctx)->hw_lrs[lr] = val;
}

static uint64_t mock_gic_read_hcr(void *ctx) { return ((struct mock_m4_hw *)ctx)->hw_ich_hcr; }
static void mock_gic_write_hcr(void *ctx, uint64_t v) { ((struct mock_m4_hw *)ctx)->hw_ich_hcr = v; }
static uint64_t mock_gic_read_vmcr(void *ctx) { return ((struct mock_m4_hw *)ctx)->hw_ich_vmcr; }
static void mock_gic_write_vmcr(void *ctx, uint64_t v) { ((struct mock_m4_hw *)ctx)->hw_ich_vmcr = v; }
static uint64_t mock_gic_read_ap0r0(void *ctx) { return ((struct mock_m4_hw *)ctx)->hw_ich_ap0r0; }
static void mock_gic_write_ap0r0(void *ctx, uint64_t v) { ((struct mock_m4_hw *)ctx)->hw_ich_ap0r0 = v; }
static uint64_t mock_gic_read_ap1r0(void *ctx) { return ((struct mock_m4_hw *)ctx)->hw_ich_ap1r0; }
static void mock_gic_write_ap1r0(void *ctx, uint64_t v) { ((struct mock_m4_hw *)ctx)->hw_ich_ap1r0 = v; }

static void mock_set_l1_ppi(void *ctx, uint32_t ppi, bool asserted)
{
    CHECK(ppi < 32u);
    ((struct mock_m4_hw *)ctx)->l1_ppi_level[ppi] = asserted;
}

static struct nv2_gic_hw_ops make_gic_ops(struct mock_m4_hw *hw)
{
    struct nv2_gic_hw_ops ops = {
        .ctx = hw,
        .hw_read_lr = mock_gic_read_lr,
        .hw_write_lr = mock_gic_write_lr,
        .hw_read_hcr = mock_gic_read_hcr,
        .hw_write_hcr = mock_gic_write_hcr,
        .hw_read_vmcr = mock_gic_read_vmcr,
        .hw_write_vmcr = mock_gic_write_vmcr,
        .hw_read_ap0r0 = mock_gic_read_ap0r0,
        .hw_write_ap0r0 = mock_gic_write_ap0r0,
        .hw_read_ap1r0 = mock_gic_read_ap1r0,
        .hw_write_ap1r0 = mock_gic_write_ap1r0,
        .set_l1_ppi_level = mock_set_l1_ppi,
    };
    return ops;
}

/* Timer HW callbacks */
static uint64_t mock_read_cntpct(void *ctx) { return ((struct mock_m4_hw *)ctx)->cntpct; }
static void mock_write_cntvoff(void *ctx, uint64_t v) { ((struct mock_m4_hw *)ctx)->hw_cntvoff = v; }
static uint64_t mock_read_cntvoff(void *ctx) { return ((struct mock_m4_hw *)ctx)->hw_cntvoff; }
static void mock_write_cnthp_cval(void *ctx, uint64_t v) { ((struct mock_m4_hw *)ctx)->hw_cnthp_cval = v; }
static void mock_write_cnthp_ctl(void *ctx, uint64_t v) { ((struct mock_m4_hw *)ctx)->hw_cnthp_ctl = v; }

static struct nv2_timer_hw_ops make_timer_ops(struct mock_m4_hw *hw)
{
    struct nv2_timer_hw_ops ops = {
        .ctx = hw,
        .hw_read_cntpct = mock_read_cntpct,
        .hw_write_cntvoff = mock_write_cntvoff,
        .hw_read_cntvoff = mock_read_cntvoff,
        .hw_write_cnthp_cval = mock_write_cnthp_cval,
        .hw_write_cnthp_ctl = mock_write_cnthp_ctl,
        .set_l1_ppi_level = mock_set_l1_ppi,
    };
    return ops;
}

/* vCPU HW callbacks */
static void mock_read_el1_bank(void *ctx, struct nv2_el1_reg_bank *out)
{
    *out = ((struct mock_m4_hw *)ctx)->phys_el1;
}

static void mock_write_el1_bank(void *ctx, const struct nv2_el1_reg_bank *in)
{
    ((struct mock_m4_hw *)ctx)->phys_el1 = *in;
}

static void mock_write_hcr_el2(void *ctx, uint64_t hcr)
{
    ((struct mock_m4_hw *)ctx)->phys_hcr_el2 = hcr;
}

static void mock_write_vncr_el2(void *ctx, uint64_t base)
{
    ((struct mock_m4_hw *)ctx)->phys_vncr_el2 = base;
}

static void mock_write_elr_el2(void *ctx, uint64_t elr)
{
    ((struct mock_m4_hw *)ctx)->phys_elr_el2 = elr;
}

static void mock_write_spsr_el2(void *ctx, uint64_t spsr)
{
    ((struct mock_m4_hw *)ctx)->phys_spsr_el2 = spsr;
}

static bool mock_map_vncr_backing(void *ctx, uint64_t base, uint32_t off)
{
    struct mock_m4_hw *hw = (struct mock_m4_hw *)ctx;
    (void)base;
    (void)off;
    hw->vncr_map_count++;
    return !hw->fail_vncr_map;
}

static void mock_safe_wfe(void *ctx)
{
    ((struct mock_m4_hw *)ctx)->safe_wfe_count++;
}

static struct nv2_vcpu_hw_ops make_vcpu_ops(struct mock_m4_hw *hw)
{
    struct nv2_vcpu_hw_ops ops = {
        .ctx = hw,
        .hw_read_el1_bank = mock_read_el1_bank,
        .hw_write_el1_bank = mock_write_el1_bank,
        .hw_write_hcr_el2 = mock_write_hcr_el2,
        .hw_write_vncr_el2 = mock_write_vncr_el2,
        .hw_write_elr_el2 = mock_write_elr_el2,
        .hw_write_spsr_el2 = mock_write_spsr_el2,
        .map_vncr_backing = mock_map_vncr_backing,
        .hw_safe_wfe = mock_safe_wfe,
    };
    return ops;
}

/* Helper to build a 4 KiB L1 Stage-2 leaf descriptor */
static uint64_t make_l1_s2_leaf_4k(uint64_t l1_ipa_4k, uint8_t perm, bool af)
{
    if (perm == NV2_PERM_NONE) {
        return 0ULL;
    }
    uint64_t d = (l1_ipa_4k & NV2_S2_OA_MASK_4K) |
                 NV2_S2_DESC_TYPE_PAGE |
                 NV2_S2_SH_INNER |
                 (0xFULL << NV2_S2_MEMATTR_SHIFT);
    if (af) {
        d |= NV2_S2_AF;
    }
    uint64_t ap = 0ULL;
    if ((perm & NV2_PERM_R) != 0u) ap |= 1ULL;
    if ((perm & NV2_PERM_W) != 0u) ap |= 2ULL;
    d |= (ap << NV2_S2_S2AP_SHIFT);

    bool px = (perm & NV2_PERM_PX) != 0u;
    bool ux = (perm & NV2_PERM_UX) != 0u;
    uint64_t xn = 2ULL;
    if (px && ux) xn = 0ULL;
    else if (ux) xn = 1ULL;
    else if (px) xn = 3ULL;
    d |= (xn << NV2_S2_XN_SHIFT);
    return d;
}

/* Helper: wire a 4-level 4 KiB L1 Stage-2 tree (L0=p0, L1=p1, L2=p2, L3=p3) */
static uint64_t setup_l1_4level_pt(struct mock_m4_hw *hw, uint64_t l2_ipa_base,
                                   uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3)
{
    uint64_t i0 = (l2_ipa_base >> 39) & 0x1FFULL;
    uint64_t i1 = (l2_ipa_base >> 30) & 0x1FFULL;
    uint64_t i2 = (l2_ipa_base >> 21) & 0x1FFULL;

    hw->pt_mem[p0][i0] = (hw->pt_base_l1_ipa + (uint64_t)p1 * 4096ULL) | NV2_S2_DESC_TYPE_TABLE;
    hw->pt_mem[p1][i1] = (hw->pt_base_l1_ipa + (uint64_t)p2 * 4096ULL) | NV2_S2_DESC_TYPE_TABLE;
    hw->pt_mem[p2][i2] = (hw->pt_base_l1_ipa + (uint64_t)p3 * 4096ULL) | NV2_S2_DESC_TYPE_TABLE;

    return nv2_vttbr_encode(hw->pt_base_l1_ipa + (uint64_t)p0 * 4096ULL, 1u);
}

/* ============================================================================
 * Test 1: Canonical ABI Constants & VNCR_EL2 Memory Layout Integrity
 * ============================================================================ */

static void test_abi_and_vncr_layout(void)
{
    CHECK(HV_WIN_HVC_NV2_CTRL == 0xC6000043ULL);
    CHECK(HV_WIN_FLAG_NV2_NESTED == (1ULL << 29));
    CHECK(HV_WIN_FLAG_NV2_VBS == (1ULL << 30));
    CHECK(NV2_VMID_GPU_UAT == 0u);
    CHECK(NV2_VMID_L1_GUEST == 1u);
    CHECK(NV2_VMID_L2_MIN == 2u);
    CHECK(NV2_VMID_L2_MAX == 63u);
    CHECK(NV2_L2_VMID_SLOTS == 62u);

    /* Verify all required VNCR_EL2 offsets are aligned, in-bounds, valid, and unique */
    const uint32_t offsets[] = {
        NV2_VNCR_OFF_HCR_EL2,
        NV2_VNCR_OFF_VTTBR_EL2,
        NV2_VNCR_OFF_VTCR_EL2,
        NV2_VNCR_OFF_VBAR_EL2,
        NV2_VNCR_OFF_ELR_EL2,
        NV2_VNCR_OFF_SPSR_EL2,
        NV2_VNCR_OFF_ESR_EL2,
        NV2_VNCR_OFF_FAR_EL2,
        NV2_VNCR_OFF_HPFAR_EL2,
        NV2_VNCR_OFF_CNTVOFF_EL2,
        NV2_VNCR_OFF_CNTHCTL_EL2,
        NV2_VNCR_OFF_SCTLR_EL1,
        NV2_VNCR_OFF_TTBR0_EL1,
        NV2_VNCR_OFF_TTBR1_EL1,
        NV2_VNCR_OFF_TCR_EL1,
        NV2_VNCR_OFF_MAIR_EL1,
        NV2_VNCR_OFF_TPIDR_EL2,
        NV2_VNCR_OFF_VBAR_EL1,
        NV2_VNCR_OFF_ELR_EL1,
        NV2_VNCR_OFF_SPSR_EL1,
        NV2_VNCR_OFF_ESR_EL1,
        NV2_VNCR_OFF_FAR_EL1,
        NV2_VNCR_OFF_SP_EL1,
        NV2_VNCR_OFF_VMPIDR_EL2,
        NV2_VNCR_OFF_VPIDR_EL2,
        NV2_VNCR_OFF_VNCR_EL2
    };
    const size_t n = sizeof(offsets) / sizeof(offsets[0]);
    for (size_t i = 0; i < n; i++) {
        CHECK((offsets[i] & 7u) == 0u);
        CHECK(offsets[i] < NV2_VNCR_SIZE);
        CHECK(nv2_vncr_offset_is_valid(offsets[i]));
        for (size_t j = i + 1; j < n; j++) {
            CHECK(offsets[i] != offsets[j]);
        }
    }

    /* Check invalid offsets rejected */
    CHECK(!nv2_vncr_offset_is_valid(0x111u)); /* unaligned */
    CHECK(!nv2_vncr_offset_is_valid(0x1000u)); /* out of 4 KiB VNCR page */
    CHECK(!nv2_vncr_offset_is_valid(0x000u)); /* reserved */

    mock_hw_reset();
    struct hv_win_nv2_vcpu vcpu;
    CHECK(nv2_vcpu_init(&vcpu, 0u, HV_WIN_FLAG_NV2_NESTED, true,
                        g_nvmem, 0xFFFF800000010000ULL, NULL, NULL, NULL, NULL) == 0);
    CHECK(nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_TPIDR_EL2, 0x1122334455667788ULL));
    CHECK(nv2_vncr_read64(&vcpu, NV2_VNCR_OFF_TPIDR_EL2) == 0x1122334455667788ULL);
    CHECK(!nv2_vncr_write64(&vcpu, 0x1000u, 1ULL));
    CHECK(!nv2_vncr_write64(&vcpu, 0x023u, 1ULL));
    CHECK(nv2_vncr_read64(&vcpu, 0x1000u) == 0ULL);
}

/* ============================================================================
 * Test 2: Effective Host HCR_EL2 (NV/NV1/NV2) & TID3 ID Synthesis
 * ============================================================================ */

static void test_host_hcr_and_tid3_synthesis(void)
{
    mock_hw_reset();
    struct nv2_vcpu_hw_ops vops = make_vcpu_ops(&g_hw);
    struct hv_win_nv2_vcpu vcpu;

    /* 1. Disabled (Profile A — Gaming Thin-EL2: 0x0000000793cf13bf): NV/NV1/NV2 MUST be 0 */
    const uint64_t profile_a_gaming = 0x0000000793cf13bfULL;
    const uint64_t profile_b_nv2    = 0x00000007f3cf13bfULL;
    CHECK((profile_a_gaming & (HV_WIN_FLAG_NV2_NESTED | HV_WIN_FLAG_NV2_VBS)) == 0ULL);
    CHECK((profile_b_nv2 & (HV_WIN_FLAG_NV2_NESTED | HV_WIN_FLAG_NV2_VBS)) ==
          (HV_WIN_FLAG_NV2_NESTED | HV_WIN_FLAG_NV2_VBS));
    CHECK(nv2_vcpu_init(&vcpu, 0u, profile_a_gaming, true, g_nvmem, 0xFFFF800000020000ULL,
                        NULL, NULL, NULL, &vops) == 0);
    CHECK(!vcpu.enabled && vcpu.mode == NV2_MODE_DISABLED);
    CHECK((vcpu.host_hcr_el2 & (NV2_HCR_NV | NV2_HCR_NV1 | NV2_HCR_NV2)) == 0ULL);
    CHECK((vcpu.host_hcr_el2 & NV2_HCR_TWI) != 0ULL); /* M4 locked WFI trap active */
    CHECK((nv2_synthesize_id_aa64mmfr2_el1(&vcpu, 0x0000000002000000ULL) &
           NV2_ID_AA64MMFR2_NV_MASK) == 0ULL);

    /* 2. Enabled (Profile B — Security + NV2: 0x00000007f3cf13bf): starts in L1 with E2H=0 */
    CHECK(nv2_vcpu_init(&vcpu, 0u, profile_b_nv2, true,
                        g_nvmem, 0xFFFF800000020000ULL, NULL, NULL, NULL, &vops) == 0);
    CHECK(vcpu.enabled && vcpu.vbs_advertised && vcpu.mode == NV2_MODE_L1);
    CHECK(g_hw.phys_vncr_el2 == 0xFFFF800000020000ULL);
    CHECK((g_hw.phys_hcr_el2 & (NV2_HCR_NV | NV2_HCR_NV2 | NV2_HCR_NV1)) ==
          (NV2_HCR_NV | NV2_HCR_NV2 | NV2_HCR_NV1));

    /* TID3: ID_AA64MMFR2_EL1.NV == 0b0010 and ID_AA64PFR0_EL1.EL2 == 0b0001 in L1 */
    uint64_t mmfr2 = nv2_synthesize_id_aa64mmfr2_el1(&vcpu, 0x1234000000005678ULL);
    CHECK(((mmfr2 & NV2_ID_AA64MMFR2_NV_MASK) >> NV2_ID_AA64MMFR2_NV_SHIFT) == 2ULL);
    CHECK((mmfr2 & ~NV2_ID_AA64MMFR2_NV_MASK) == 0x1234000000005678ULL);
    uint64_t pfr0 = nv2_synthesize_id_aa64pfr0_el1(&vcpu, 0x0000000000000011ULL);
    CHECK(((pfr0 & NV2_ID_AA64PFR0_EL2_MASK) >> NV2_ID_AA64PFR0_EL2_SHIFT) == 1ULL);

    /* 3. L1 hvax64.exe enables VHE (vHCR_EL2.E2H = 1) -> host HCR_EL2.NV1 MUST clear! */
    uint64_t v_hcr = NV2_HCR_RW | NV2_HCR_VM | NV2_HCR_E2H | NV2_HCR_NV | NV2_HCR_NV2;
    CHECK(nv2_handle_hcr_el2_access(&vcpu, true, &v_hcr));
    uint64_t rd_hcr = 0ULL;
    CHECK(nv2_handle_hcr_el2_access(&vcpu, false, &rd_hcr));
    /* L1 must not be allowed to set recursive NV/NV1/NV2 bits */
    CHECK((rd_hcr & (NV2_HCR_NV | NV2_HCR_NV1 | NV2_HCR_NV2)) == 0ULL);
    CHECK((rd_hcr & NV2_HCR_E2H) != 0ULL);
    /* Host HCR_EL2 keeps NV|NV2, clears NV1 because vHCR_EL2.E2H == 1 */
    CHECK((g_hw.phys_hcr_el2 & (NV2_HCR_NV | NV2_HCR_NV2)) == (NV2_HCR_NV | NV2_HCR_NV2));
    CHECK((g_hw.phys_hcr_el2 & NV2_HCR_NV1) == 0ULL);

    /* 4. L1 clears vHCR_EL2.E2H = 0 -> host HCR_EL2.NV1 MUST re-assert! */
    v_hcr = NV2_HCR_RW | NV2_HCR_VM;
    CHECK(nv2_handle_hcr_el2_access(&vcpu, true, &v_hcr));
    CHECK((g_hw.phys_hcr_el2 & NV2_HCR_NV1) != 0ULL);
}

/* ============================================================================
 * Test 3: Full L1 hvax64 -> L2 VTL0/VTL1 ERET & Virtual Exception Round-Trip
 * ============================================================================ */

static void test_l1_to_l2_eret_and_exception_roundtrip(void)
{
    mock_hw_reset();
    struct nv2_s2_context s2;
    struct nv2_gic_state gic;
    struct nv2_timer_state timer;
    struct hv_win_nv2_vcpu vcpu;

    struct nv2_s2_hw_ops s2_ops = make_s2_ops(&g_hw);
    struct nv2_gic_hw_ops gic_ops = make_gic_ops(&g_hw);
    struct nv2_timer_hw_ops tim_ops = make_timer_ops(&g_hw);
    struct nv2_vcpu_hw_ops vcpu_ops = make_vcpu_ops(&g_hw);

    nv2_s2_init(&s2, &s2_ops, 0x10010000000ULL, 0x10010010000ULL);
    nv2_gic_init(&gic, &gic_ops, 16u, 8u);
    nv2_timer_init(&timer, &tim_ops, 0x100000ULL);
    CHECK(nv2_vcpu_init(&vcpu, 2u, HV_WIN_FLAG_NV2_NESTED | HV_WIN_FLAG_NV2_VBS, true,
                        g_nvmem, 0xFFFF800000040000ULL, &s2, &gic, &timer, &vcpu_ops) == 0);

    /* Configure L1 hvax64.exe vEL2 context in live physical *_EL1 */
    g_hw.phys_el1.vbar = 0xFFFFF80012340000ULL;
    g_hw.phys_el1.sctlr = 0x30D00805ULL;
    g_hw.phys_el1.ttbr0 = 0x10020000000ULL;
    g_hw.phys_el1.elr = 0xFFFFF80100004000ULL;  /* Target L2 VTL0 entry PC */
    g_hw.phys_el1.spsr = NV2_SPSR_M_EL1H;       /* Enter L2 at EL1h */

    /* Configure L2 VTL0 EL1 state in VNCR_EL2 (nvMem) */
    const uint64_t vtl0_vttbr = nv2_vttbr_encode(0x10030000000ULL, 10u);
    const uint64_t vtl0_vtcr = (24ULL) | (2ULL << NV2_VTCR_SL0_SHIFT) | NV2_VTCR_TG0_4K;
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_VTTBR_EL2, vtl0_vttbr);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_VTCR_EL2, vtl0_vtcr);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_CNTVOFF_EL2, 0x55000ULL);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_SCTLR_EL1, 0x30C50838ULL);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_TTBR0_EL1, 0x0000000080001000ULL);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_TTBR1_EL1, 0x0000000080002000ULL);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_VBAR_EL1, 0xFFFFF80200000000ULL);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_SP_EL1, 0xFFFFF8020001FFF0ULL);

    /* Program a virtual IRQ into L1's ICH_LR0 for L2 */
    uint64_t ich_hcr = NV2_ICH_HCR_EN;
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_HCR_EL2, true, &ich_hcr));
    uint64_t lr0 = nv2_gic_make_lr(42u, 0x40u, 1u, true, true, false, 0u);
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_LR0_EL2, true, &lr0));

    /* L1 executes ERET -> world switch into L2 VTL0! */
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_ENTERED_L2);
    CHECK(vcpu.mode == NV2_MODE_L2);
    CHECK(nv2_vmid_is_valid_l2(vcpu.active_l2_vmid));
    CHECK(nv2_vttbr_extract_vmid(g_hw.phys_vttbr_el2) == vcpu.active_l2_vmid);
    CHECK((g_hw.phys_hcr_el2 & (NV2_HCR_NV | NV2_HCR_NV1 | NV2_HCR_NV2 | NV2_HCR_AT)) == 0ULL);
    CHECK(g_hw.phys_el1.sctlr == 0x30C50838ULL);
    CHECK(g_hw.phys_el1.ttbr0 == 0x0000000080001000ULL);
    CHECK(g_hw.phys_el1.vbar == 0xFFFFF80200000000ULL);
    CHECK(g_hw.phys_elr_el2 == 0xFFFFF80100004000ULL);
    CHECK(g_hw.phys_spsr_el2 == NV2_SPSR_M_EL1H);
    CHECK(g_hw.hw_cntvoff == 0x155000ULL); /* l0 (0x100000) + l1 (0x55000) */
    CHECK(g_hw.hw_lrs[0] == lr0);

    /* In L2, ID_AA64MMFR2_EL1.NV and ID_AA64PFR0_EL1.EL2 MUST be masked to 0! */
    CHECK((nv2_synthesize_id_aa64mmfr2_el1(&vcpu, 0x02000000ULL) & NV2_ID_AA64MMFR2_NV_MASK) == 0ULL);
    CHECK((nv2_synthesize_id_aa64pfr0_el1(&vcpu, 0x00000111ULL) & NV2_ID_AA64PFR0_EL2_MASK) == 0ULL);

    /* Simulate L2 mutating its own EL1 registers and exiting via Stage-2 Data Abort */
    g_hw.phys_el1.ttbr0 = 0x0000000099990000ULL;
    g_hw.phys_el1.sp = 0xFFFFF8020001FD00ULL;
    const uint64_t l2_dabt_esr = (NV2_ESR_EC_DABT_LOWER << NV2_ESR_EC_SHIFT) | NV2_ESR_IL | 0x46ULL;
    const uint64_t l2_pc = 0xFFFFF80100004124ULL;
    const uint64_t l2_far = 0xFFFFAA0012345678ULL;
    const uint64_t l2_ipa = 0x0000000045678000ULL;

    CHECK(nv2_inject_exception_to_l1(&vcpu, NV2_EXC_SYNC, l2_dabt_esr,
                                     l2_pc, NV2_SPSR_M_EL1H, l2_far, l2_ipa));
    CHECK(vcpu.mode == NV2_MODE_L1);
    CHECK(nv2_vttbr_extract_vmid(g_hw.phys_vttbr_el2) == NV2_VMID_L1_GUEST);
    CHECK(g_hw.hw_cntvoff == 0x100000ULL); /* L0 base offset restored */
    CHECK(g_hw.hw_lrs[0] == 0ULL);         /* Physical LR scrubbed on exit */
    CHECK((g_hw.phys_hcr_el2 & (NV2_HCR_NV | NV2_HCR_NV2)) == (NV2_HCR_NV | NV2_HCR_NV2));

    /* Verify L1 sees exact injected vESR/vELR/vSPSR/vFAR/vHPFAR and vector jump */
    CHECK(g_hw.phys_el1.vbar == 0xFFFFF80012340000ULL);
    CHECK(g_hw.phys_el1.sctlr == 0x30D00805ULL);
    CHECK(g_hw.phys_el1.esr == l2_dabt_esr);
    CHECK(g_hw.phys_el1.elr == l2_pc);
    CHECK(g_hw.phys_el1.spsr == NV2_SPSR_M_EL1H);
    CHECK(g_hw.phys_el1.far == l2_far);
    CHECK(nv2_vncr_read64(&vcpu, NV2_VNCR_OFF_HPFAR_EL2) == ((l2_ipa >> 12) << 4));
    CHECK(g_hw.phys_elr_el2 == 0xFFFFF80012340000ULL + NV2_VEC_LOWER64_SYNC);
    CHECK(g_hw.phys_spsr_el2 == (NV2_SPSR_M_EL1H | NV2_SPSR_DAIF_MASK));

    /* Verify L2's mutated EL1 state was saved back into VNCR_EL2 */
    CHECK(nv2_vncr_read64(&vcpu, NV2_VNCR_OFF_TTBR0_EL1) == 0x0000000099990000ULL);
    CHECK(nv2_vncr_read64(&vcpu, NV2_VNCR_OFF_SP_EL1) == 0xFFFFF8020001FD00ULL);

    /* Test L1 -> L2 VTL1 (different vVTTBR -> gets a distinct VMID 2..63!) + IRQ exit */
    uint16_t vtl0_vmid = s2.roots[0].hw_vmid;
    const uint64_t vtl1_vttbr = nv2_vttbr_encode(0x10040000000ULL, 11u);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_VTTBR_EL2, vtl1_vttbr);
    g_hw.phys_el1.elr = 0xFFFFF80500008000ULL;
    g_hw.phys_el1.spsr = NV2_SPSR_M_EL0T; /* L2 user mode EL0t */
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_ENTERED_L2);
    CHECK(vcpu.active_l2_vmid != vtl0_vmid);
    CHECK(nv2_vmid_is_valid_l2(vcpu.active_l2_vmid));
    CHECK(nv2_inject_exception_to_l1(&vcpu, NV2_EXC_IRQ, 0ULL,
                                     0xFFFFF80500008010ULL, NV2_SPSR_M_EL0T, 0ULL, 0ULL));
    CHECK(g_hw.phys_elr_el2 == 0xFFFFF80012340000ULL + NV2_VEC_LOWER64_IRQ);

    /* Test L1 self-ERET (EL2h -> stays in L1 at physical EL1h, EL2t -> EL1t) */
    g_hw.phys_el1.elr = 0xFFFFF80012349990ULL;
    g_hw.phys_el1.spsr = NV2_SPSR_M_EL2H | 0x60000000ULL;
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_STAY_L1);
    CHECK(vcpu.mode == NV2_MODE_L1);
    CHECK(g_hw.phys_elr_el2 == 0xFFFFF80012349990ULL);
    CHECK(g_hw.phys_spsr_el2 == (NV2_SPSR_M_EL1H | 0x60000000ULL));

    g_hw.phys_el1.spsr = NV2_SPSR_M_EL2T;
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_STAY_L1);
    CHECK(g_hw.phys_spsr_el2 == NV2_SPSR_M_EL1T);

    /* Test illegal vSPSR_EL2 modes (AArch32, EL3, reserved) rejected safely */
    g_hw.phys_el1.spsr = NV2_SPSR_M_AARCH32 | 0x3ULL; /* AArch32 SVC */
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_ILLEGAL_SPSR);
    CHECK(vcpu.mode == NV2_MODE_L1);
    CHECK((vcpu.next_spsr_el2 & NV2_SPSR_IL) != 0ULL);

    g_hw.phys_el1.spsr = 0x0DULL; /* EL3h illegal */
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_ILLEGAL_SPSR);
    CHECK(vcpu.mode == NV2_MODE_L1);

    /* Test ESR_ISS_DABORT_VNCR backing page fault handling */
    uint32_t fault_off = 0u;
    uint64_t vncr_esr = (NV2_ESR_EC_DABT_LOWER << NV2_ESR_EC_SHIFT) | NV2_ESR_ISS_DABORT_VNCR;
    CHECK(nv2_handle_vncr_fault(&vcpu, vncr_esr,
                                0xFFFF800000040000ULL + NV2_VNCR_OFF_VTTBR_EL2,
                                &fault_off) == NV2_VNCR_FAULT_RESOLVED);
    CHECK(fault_off == NV2_VNCR_OFF_VTTBR_EL2);
    CHECK(g_hw.vncr_map_count == 1u);

    /* Non-VNCR data abort must not be claimed */
    CHECK(nv2_handle_vncr_fault(&vcpu, (NV2_ESR_EC_DABT_LOWER << NV2_ESR_EC_SHIFT),
                                0xFFFF800000040020ULL, &fault_off) == NV2_VNCR_FAULT_NOT_VNCR);
    /* Out-of-bounds or unaligned VNCR FAR rejected safely */
    CHECK(nv2_handle_vncr_fault(&vcpu, vncr_esr, 0xFFFF800000041000ULL, &fault_off) ==
          NV2_VNCR_FAULT_BAD_ADDR);
    CHECK(nv2_handle_vncr_fault(&vcpu, vncr_esr, 0xFFFF800000040023ULL, &fault_off) ==
          NV2_VNCR_FAULT_BAD_ADDR);
}

/* ============================================================================
 * Test 4: 16 KiB Host vs 4 KiB Guest W^X Sub-Page Split (VBS / HVCI)
 * ============================================================================ */

static void test_wx_subpage_split_4k_over_16k(void)
{
    mock_hw_reset();
    struct nv2_s2_context s2;
    struct nv2_s2_hw_ops s2_ops = make_s2_ops(&g_hw);
    nv2_s2_init(&s2, &s2_ops, 0x10010000000ULL, 0x10010010000ULL);

    /*
     * Build a 4-level 4 KiB L1 Stage-2 table mapping a single 16 KiB frame
     * at L2 IPA 0x40000000 -> L1 IPA 0x10040000000 -> Host PA 0x10040000000:
     *   sub[0] (+0x0000): RX  (VTL1/HVCI kernel code!)
     *   sub[1] (+0x1000): RW  (kernel data!)
     *   sub[2] (+0x2000): RO  (read-only data)
     *   sub[3] (+0x3000): RX  (kernel code!)
     */
    const uint64_t l2_base = 0x0000000040000000ULL;
    const uint64_t host_16k = 0x0000010040000000ULL;
    const uint64_t vtcr_4k = (24ULL) | (2ULL << NV2_VTCR_SL0_SHIFT) | NV2_VTCR_TG0_4K;
    uint64_t l1_vttbr = setup_l1_4level_pt(&g_hw, l2_base, 0u, 1u, 2u, 3u);

    uint64_t l3_base_idx = (l2_base >> 12) & 0x1FFULL;
    g_hw.pt_mem[3][l3_base_idx + 0] = make_l1_s2_leaf_4k(host_16k + 0x0000ULL, NV2_PERM_RX, true);
    g_hw.pt_mem[3][l3_base_idx + 1] = make_l1_s2_leaf_4k(host_16k + 0x1000ULL, NV2_PERM_RW, true);
    g_hw.pt_mem[3][l3_base_idx + 2] = make_l1_s2_leaf_4k(host_16k + 0x2000ULL, NV2_PERM_RO, true);
    g_hw.pt_mem[3][l3_base_idx + 3] = make_l1_s2_leaf_4k(host_16k + 0x3000ULL, NV2_PERM_RX, true);

    struct nv2_s2_fault_result res;

    /* 1. Read on sub[0] (RX): installs R-only rest state (W=0, X=0), zero single-step */
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_base + 0x0040ULL, NV2_ACCESS_READ, &res);
    CHECK(res.action == NV2_S2_FAULT_RESOLVED);
    CHECK(res.wx_split);
    CHECK(!res.needs_single_step);
    CHECK(res.hw_perm == NV2_PERM_RO);
    CHECK((res.hw_perm & NV2_PERM_W) == 0u && (res.hw_perm & NV2_PERM_X) == 0u);

    /* 2. Exec on sub[0] (RX): flips HW 16K PTE to RX (W=0, PX=1) + single-step demotion */
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_base + 0x0080ULL, NV2_ACCESS_EXEC_EL1, &res);
    CHECK(res.action == NV2_S2_FAULT_RESOLVED_STEP);
    CHECK(res.wx_split && res.needs_single_step);
    CHECK((res.hw_perm & NV2_PERM_PX) != 0u);
    CHECK((res.hw_perm & NV2_PERM_W) == 0u); /* STRICT W^X! */

    /* Complete single-step -> demotes back to RO (W=0, X=0) */
    CHECK(nv2_s2_complete_single_step(&s2, l1_vttbr, l2_base) == 1u);
    const struct nv2_shadow_pte *pte = nv2_s2_lookup_pte(&s2, l1_vttbr, l2_base);
    CHECK(pte != NULL && pte->hw_perm == NV2_PERM_RO && pte->mode == NV2_SUBMODE_DEMOTED_RO);
    CHECK(!pte->needs_step_demote);

    /* 3. Write on sub[1] (RW): flips HW 16K PTE to RW (W=1, X=0) + single-step demotion */
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_base + 0x1020ULL, NV2_ACCESS_WRITE, &res);
    CHECK(res.action == NV2_S2_FAULT_RESOLVED_STEP);
    CHECK(res.wx_split && res.needs_single_step);
    CHECK((res.hw_perm & NV2_PERM_W) != 0u);
    CHECK((res.hw_perm & NV2_PERM_X) == 0u); /* STRICT W^X! */

    /* Complete single-step -> demotes back to RO (W=0, X=0) */
    CHECK(nv2_s2_complete_single_step(&s2, l1_vttbr, l2_base + 0x1000ULL) == 1u);
    pte = nv2_s2_lookup_pte(&s2, l1_vttbr, l2_base);
    CHECK(pte != NULL && pte->hw_perm == NV2_PERM_RO);

    /* 4. HVCI Attack 1: Attempt to WRITE into RX code sub[0] -> 100% REJECTED! */
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_base + 0x0010ULL, NV2_ACCESS_WRITE, &res);
    CHECK(res.action == NV2_S2_FAULT_INJECT_L1_PERM);
    pte = nv2_s2_lookup_pte(&s2, l1_vttbr, l2_base);
    CHECK(pte != NULL && (pte->hw_perm & NV2_PERM_W) == 0u);

    /* 5. HVCI Attack 2: Attempt to EXEC writable data sub[1] -> 100% REJECTED! */
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_base + 0x1004ULL, NV2_ACCESS_EXEC_EL1, &res);
    CHECK(res.action == NV2_S2_FAULT_INJECT_L1_PERM);
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_base + 0x1008ULL, NV2_ACCESS_EXEC_EL0, &res);
    CHECK(res.action == NV2_S2_FAULT_INJECT_L1_PERM);
    pte = nv2_s2_lookup_pte(&s2, l1_vttbr, l2_base);
    CHECK(pte != NULL && (pte->hw_perm & NV2_PERM_X) == 0u);

    /* 6. Attack 3: Attempt to WRITE or EXEC RO sub[2] -> 100% REJECTED! */
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_base + 0x2000ULL, NV2_ACCESS_WRITE, &res);
    CHECK(res.action == NV2_S2_FAULT_INJECT_L1_PERM);
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_base + 0x2000ULL, NV2_ACCESS_EXEC_EL1, &res);
    CHECK(res.action == NV2_S2_FAULT_INJECT_L1_PERM);

    /* 7. Partial-unmapped 16 KiB frame at +0x4000: sub[0]=RW, sub[1..3]=NONE */
    const uint64_t l2_partial = l2_base + 0x4000ULL;
    const uint64_t host_partial = host_16k + 0x4000ULL;
    g_hw.pt_mem[3][l3_base_idx + 4] = make_l1_s2_leaf_4k(host_partial, NV2_PERM_RW, true);
    g_hw.pt_mem[3][l3_base_idx + 5] = 0ULL;
    g_hw.pt_mem[3][l3_base_idx + 6] = 0ULL;
    g_hw.pt_mem[3][l3_base_idx + 7] = 0ULL;

    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_partial + 0x100ULL, NV2_ACCESS_READ, &res);
    CHECK(res.action == NV2_S2_FAULT_RESOLVED_STEP); /* Must demote to NONE because sub[1..3] unmapped */
    CHECK(nv2_s2_complete_single_step(&s2, l1_vttbr, l2_partial) == 1u);
    pte = nv2_s2_lookup_pte(&s2, l1_vttbr, l2_partial);
    CHECK(pte != NULL && pte->hw_perm == NV2_PERM_NONE && pte->hw_pte == 0ULL);

    /* Access to unmapped sub[1] -> Translation Fault injected to L1 */
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_partial + 0x1000ULL, NV2_ACCESS_READ, &res);
    CHECK(res.action == NV2_S2_FAULT_INJECT_L1_TRANS);

    /* 8. Uniform 16 KiB frame at +0x8000 (all 4 sub-pages RW) -> fast path, zero SS! */
    const uint64_t l2_unif = l2_base + 0x8000ULL;
    const uint64_t host_unif = host_16k + 0x8000ULL;
    for (uint32_t k = 0; k < 4u; k++) {
        g_hw.pt_mem[3][l3_base_idx + 8 + k] =
            make_l1_s2_leaf_4k(host_unif + (uint64_t)k * 4096ULL, NV2_PERM_RW, true);
    }
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_unif + 0x200ULL, NV2_ACCESS_WRITE, &res);
    CHECK(res.action == NV2_S2_FAULT_RESOLVED);
    CHECK(!res.wx_split && !res.needs_single_step && res.hw_perm == NV2_PERM_RW);

    /* 9. TLBI IPAS2* and VMALLS12* shadow invalidation */
    CHECK(nv2_s2_tlbi_ipas2(&s2, l1_vttbr, l2_base) == 1u);
    CHECK(nv2_s2_lookup_pte(&s2, l1_vttbr, l2_base) == NULL);
    CHECK(nv2_s2_lookup_pte(&s2, l1_vttbr, l2_unif) != NULL);
    CHECK(nv2_s2_tlbi_vmalls12(&s2, l1_vttbr, false) == 1u);
    CHECK(nv2_s2_lookup_pte(&s2, l1_vttbr, l2_unif) == NULL);
}

/* ============================================================================
 * Test 5: Compromised/Malicious L1 Blocked From All L0 Hard Security Exclusions
 * ============================================================================ */

static void test_malicious_l1_exclusion_enforcement(void)
{
    mock_hw_reset();
    struct nv2_s2_context s2;
    struct nv2_s2_hw_ops s2_ops = make_s2_ops(&g_hw);
    nv2_s2_init(&s2, &s2_ops, 0x10010000000ULL, 0x10010010000ULL);

    /* Register all 5 critical Apple M4 L0 Hard Security Exclusions */
    const uint64_t el2_ram_pa    = 0x0000010000000000ULL;
    const uint64_t vault_pa      = 0x0000010008000000ULL;
    const uint64_t sart_asc_pa   = 0x000000027BC00000ULL;
    const uint64_t pmgr_pa       = 0x000000023B700000ULL;
    const uint64_t usb_port0_pa  = 0x0000000502280000ULL;

    CHECK(nv2_s2_add_exclusion(&s2, el2_ram_pa,   el2_ram_pa   + 0x04000000ULL, NV2_EXCL_EL2_RAM) == 0);
    CHECK(nv2_s2_add_exclusion(&s2, vault_pa,     vault_pa     + 0x04000000ULL, NV2_EXCL_EL2_VAULT) == 0);
    CHECK(nv2_s2_add_exclusion(&s2, sart_asc_pa,  sart_asc_pa  + 0x00200000ULL, NV2_EXCL_SART_ASC) == 0);
    CHECK(nv2_s2_add_exclusion(&s2, pmgr_pa,      pmgr_pa      + 0x00080000ULL, NV2_EXCL_PMGR) == 0);
    CHECK(nv2_s2_add_exclusion(&s2, usb_port0_pa, usb_port0_pa + 0x00040000ULL, NV2_EXCL_USB_TETHER) == 0);

    const uint64_t l2_attack_base = 0x0000000060000000ULL;
    const uint64_t vtcr_4k = (24ULL) | (2ULL << NV2_VTCR_SL0_SHIFT) | NV2_VTCR_TG0_4K;
    uint64_t l1_vttbr = setup_l1_4level_pt(&g_hw, l2_attack_base, 0u, 1u, 2u, 3u);
    uint64_t l3_idx = (l2_attack_base >> 12) & 0x1FFULL;

    const uint64_t forbidden_targets[] = {
        el2_ram_pa,
        el2_ram_pa + 0x00120000ULL,
        vault_pa,
        vault_pa + 0x00004000ULL,
        sart_asc_pa,
        pmgr_pa,
        usb_port0_pa
    };
    const size_t num_targets = sizeof(forbidden_targets) / sizeof(forbidden_targets[0]);

    for (size_t i = 0; i < num_targets; i++) {
        uint64_t l2_ipa = l2_attack_base + ((uint64_t)i * NV2_HOST_PAGE_SIZE);
        uint64_t bad_pa = forbidden_targets[i];
        /* Malicious L1 maps ALL 4 sub-pages of this 16 KiB frame to the forbidden host PA */
        for (uint32_t s = 0; s < 4u; s++) {
            g_hw.pt_mem[3][l3_idx + i * 4u + s] =
                make_l1_s2_leaf_4k(bad_pa + (uint64_t)s * 4096ULL, NV2_PERM_RWX, true);
        }

        struct nv2_s2_fault_result res;
        nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_ipa, NV2_ACCESS_READ, &res);
        CHECK(res.action == NV2_S2_FAULT_L0_BLOCKED);
        CHECK(res.hw_pte == 0ULL);
        CHECK(nv2_s2_lookup_pte(&s2, l1_vttbr, l2_ipa) == NULL);

        nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_ipa, NV2_ACCESS_WRITE, &res);
        CHECK(res.action == NV2_S2_FAULT_L0_BLOCKED);
        CHECK(nv2_s2_lookup_pte(&s2, l1_vttbr, l2_ipa) == NULL);

        /* Also test identity passthrough attack (vHCR_EL2.VM == 0) */
        nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, false, bad_pa, NV2_ACCESS_READ, &res);
        CHECK(res.action == NV2_S2_FAULT_L0_BLOCKED);
    }

    CHECK(s2.stats.l0_exclusion_blocks == num_targets * 3u);

    /* Permission amplification attack: L0 marks host page RO, malicious L1 grants RWX */
    const uint64_t ro_l1_ipa = 0x0000010050000000ULL;
    const uint64_t l2_amp_ipa = l2_attack_base + 0x40000ULL;
    mock_add_l0_map(&g_hw, ro_l1_ipa, ro_l1_ipa, NV2_PERM_RO);
    for (uint32_t s = 0; s < 4u; s++) {
        g_hw.pt_mem[3][l3_idx + 64u + s] =
            make_l1_s2_leaf_4k(ro_l1_ipa + (uint64_t)s * 4096ULL, NV2_PERM_RWX, true);
    }

    struct nv2_s2_fault_result amp_res;
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_amp_ipa, NV2_ACCESS_WRITE, &amp_res);
    CHECK(amp_res.action == NV2_S2_FAULT_L0_BLOCKED);
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_amp_ipa, NV2_ACCESS_EXEC_EL1, &amp_res);
    CHECK(amp_res.action == NV2_S2_FAULT_L0_BLOCKED);
    /* Legitimate read still works and installs strictly RO */
    nv2_s2_handle_fault(&s2, l1_vttbr, vtcr_4k, true, l2_amp_ipa, NV2_ACCESS_READ, &amp_res);
    CHECK(amp_res.action == NV2_S2_FAULT_RESOLVED && amp_res.hw_perm == NV2_PERM_RO);

    /* Malicious L1 setting vVTTBR_EL2 inside EL2 RAM: table walker MUST refuse */
    uint64_t bad_vttbr = nv2_vttbr_encode(el2_ram_pa, 99u);
    struct nv2_l1_walk_result w;
    nv2_s2_walk_l1(&s2, bad_vttbr, vtcr_4k, 0x1000ULL, &w);
    CHECK(!w.valid);
}

/* ============================================================================
 * Test 6: VMID 0 Reservation Stress (200 L2 Roots) & AGX UAT TLBI Save/Restore
 * ============================================================================ */

static void test_vmid0_reservation_and_agx_uat_tlbi_stress(void)
{
    mock_hw_reset();
    struct nv2_s2_context s2;
    struct nv2_s2_hw_ops s2_ops = make_s2_ops(&g_hw);
    const uint64_t l1_root = 0x10010000000ULL;
    const uint64_t uat_root = 0x10010040000ULL;
    nv2_s2_init(&s2, &s2_ops, l1_root, uat_root);

    const uint64_t vtcr_4k = (24ULL) | (2ULL << NV2_VTCR_SL0_SHIFT) | NV2_VTCR_TG0_4K;

    /* Attempting to set active guest VTTBR to VMID 0 MUST be rejected */
    CHECK(nv2_s2_set_active_vttbr(&s2, nv2_vttbr_encode(l1_root, NV2_VMID_GPU_UAT)) < 0);

    /* Cycle 200 distinct L2 roots through the 62-slot VMID [2..63] LRU */
    uint32_t seen_vmid_mask_lo = 0u; /* bits 0..31 */
    uint32_t seen_vmid_mask_hi = 0u; /* bits 32..63 */

    for (uint32_t i = 0; i < 200u; i++) {
        uint64_t l1_vttbr = nv2_vttbr_encode(0x10060000000ULL + (uint64_t)i * 0x4000ULL,
                                             (uint16_t)(i + 1u));
        struct nv2_s2_root *r = nv2_s2_get_or_alloc_root(&s2, l1_vttbr, vtcr_4k);
        CHECK(r != NULL);
        /* HARD INVARIANT: VMID 0 and VMID 1 are NEVER assigned to L2! */
        CHECK(r->hw_vmid != NV2_VMID_GPU_UAT);
        CHECK(r->hw_vmid != NV2_VMID_L1_GUEST);
        CHECK(r->hw_vmid >= NV2_VMID_L2_MIN && r->hw_vmid <= NV2_VMID_L2_MAX);
        CHECK(nv2_vttbr_extract_vmid(r->shadow_vttbr) == r->hw_vmid);

        if (r->hw_vmid < 32u) {
            seen_vmid_mask_lo |= (1u << r->hw_vmid);
        } else {
            seen_vmid_mask_hi |= (1u << (r->hw_vmid - 32u));
        }

        /* Activate this L2 shadow VTTBR on hardware, then trigger AGX UAT TLBI! */
        CHECK(nv2_s2_set_active_vttbr(&s2, r->shadow_vttbr) == 0);
        CHECK(g_hw.phys_vttbr_el2 == r->shadow_vttbr);

        if ((i % 7u) == 0u) {
            /* Test 0xC6000011 (ASID), 0xC6000012 (VA 4 pages), 0xC6000013 (ALL) */
            g_hw.tlbi_log_len = 0u;
            uint64_t x0 = HV_WIN_HVC_UAT_TLBI_ASID, x1 = 19ULL, x2 = 0ULL, x3 = 0ULL;
            CHECK(nv2_s2_dispatch_agx_uat_hvc(&s2, &x0, &x1, &x2, &x3));
            CHECK(x0 == NV2_UAT_STATUS_OK && x1 == 1ULL);
            CHECK(g_hw.tlbi_log_len == 3u);
            CHECK(g_hw.tlbi_log[0].kind == MOCK_TLBI_WRITE_VTTBR && g_hw.tlbi_log[0].active_vmid == 0u);
            CHECK(g_hw.tlbi_log[1].kind == MOCK_TLBI_ASIDE1OS && g_hw.tlbi_log[1].active_vmid == 0u);
            CHECK(g_hw.tlbi_log[2].kind == MOCK_TLBI_WRITE_VTTBR &&
                  g_hw.tlbi_log[2].active_vmid == r->hw_vmid);
            /* CRITICAL: Exact L2 shadow VTTBR restored, NOT hardcoded VMID 1! */
            CHECK(g_hw.phys_vttbr_el2 == r->shadow_vttbr);

            g_hw.tlbi_log_len = 0u;
            x0 = HV_WIN_HVC_UAT_TLBI_VA;
            x1 = 7ULL;
            x2 = 0x1100000000ULL;
            x3 = 4ULL;
            CHECK(nv2_s2_dispatch_agx_uat_hvc(&s2, &x0, &x1, &x2, &x3));
            CHECK(x0 == NV2_UAT_STATUS_OK && x1 == 4ULL);
            CHECK(g_hw.tlbi_log_len == 6u);
            CHECK(g_hw.tlbi_log[0].active_vmid == 0u);
            for (uint32_t p = 0; p < 4u; p++) {
                CHECK(g_hw.tlbi_log[1u + p].kind == MOCK_TLBI_VAE1OS);
                CHECK(g_hw.tlbi_log[1u + p].active_vmid == 0u);
            }
            CHECK(g_hw.tlbi_log[5].active_vmid == r->hw_vmid);
            CHECK(g_hw.phys_vttbr_el2 == r->shadow_vttbr);

            g_hw.tlbi_log_len = 0u;
            x0 = HV_WIN_HVC_UAT_TLBI_ALL;
            x1 = x2 = x3 = 0ULL;
            CHECK(nv2_s2_dispatch_agx_uat_hvc(&s2, &x0, &x1, &x2, &x3));
            CHECK(x0 == NV2_UAT_STATUS_OK && x1 == 1ULL);
            CHECK(g_hw.tlbi_log[1].kind == MOCK_TLBI_VMALLE1OS && g_hw.tlbi_log[1].active_vmid == 0u);
            CHECK(g_hw.phys_vttbr_el2 == r->shadow_vttbr);
        }
    }

    /* All 62 L2 VMIDs (2..63) exercised, bits 0 and 1 strictly ZERO */
    CHECK((seen_vmid_mask_lo & 0x3u) == 0u);
    CHECK(seen_vmid_mask_lo == 0xFFFFFFFCu);
    CHECK(seen_vmid_mask_hi == 0xFFFFFFFFu);
    CHECK(s2.stats.vmid_evictions == (200u - NV2_L2_VMID_SLOTS));

    /* Also verify UAT TLBI when L1 (VMID 1) is active restores VMID 1 */
    CHECK(nv2_s2_set_active_vttbr(&s2, s2.l1_vttbr_el2) == 0);
    uint64_t x0 = HV_WIN_HVC_UAT_TLBI_ALL, x1 = 0ULL, x2 = 0ULL, x3 = 0ULL;
    CHECK(nv2_s2_dispatch_agx_uat_hvc(&s2, &x0, &x1, &x2, &x3));
    CHECK(x0 == NV2_UAT_STATUS_OK && g_hw.phys_vttbr_el2 == s2.l1_vttbr_el2);

    /* Invalid UAT TLBI args rejected cleanly without changing VTTBR */
    x0 = HV_WIN_HVC_UAT_TLBI_VA;
    x1 = 3ULL;
    x2 = 0x10000ULL;
    x3 = 0ULL;
    CHECK(nv2_s2_dispatch_agx_uat_hvc(&s2, &x0, &x1, &x2, &x3));
    CHECK(x0 == NV2_UAT_STATUS_INVALID_ARG);
    CHECK(g_hw.phys_vttbr_el2 == s2.l1_vttbr_el2);
}

/* ============================================================================
 * Test 7: GICv3 ICH_LR0..15 -> M4 hw_ICH_LR0..7 Multiplexing & PPI 25
 * ============================================================================ */

static void test_gic_ich_lr_hw_mux_and_ppi25(void)
{
    mock_hw_reset();
    struct nv2_gic_state gic;
    struct nv2_gic_hw_ops gic_ops = make_gic_ops(&g_hw);
    nv2_gic_init(&gic, &gic_ops, 16u, 8u);

    /* 1. Verify ICH_VTR_EL2 (16 virtual LRs -> ListRegs=15) & RO enforcement */
    uint64_t val = 0ULL;
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_VTR_EL2, false, &val));
    CHECK((val & NV2_ICH_VTR_LISTREGS_MASK) == 15ULL);
    CHECK(!nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_VTR_EL2, true, &val));
    CHECK(!nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_MISR_EL2, true, &val));
    CHECK(!nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_EISR_EL2, true, &val));
    CHECK(!nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_ELRSR_EL2, true, &val));

    /* All 16 virtual LRs initially free in ELRSR */
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_ELRSR_EL2, false, &val));
    CHECK(val == 0xFFFFULL);

    /* Enable virtual CPU interface & VMCR */
    uint64_t hcr = NV2_ICH_HCR_EN | NV2_ICH_HCR_UIE | NV2_ICH_HCR_LRENPIE;
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_HCR_EL2, true, &hcr));
    uint64_t vmcr = NV2_ICH_VMCR_VENG1 | (0xF0ULL << NV2_ICH_VMCR_VPMR_SHIFT);
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_VMCR_EL2, true, &vmcr));

    /* 0 valid LRs with UIE=1 & EN=1 -> Underflow maintenance IRQ (PPI 25) asserted! */
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_MISR_EL2, false, &val));
    CHECK((val & NV2_ICH_MISR_U) != 0ULL);
    CHECK(g_hw.l1_ppi_level[NV2_PPI_MAINT_IRQ]);

    /* 2. Populate 12 virtual LRs (overflowing M4's 8 physical LRs by 4!):
     *    - LR10: Active, prio 0xA0 (Active MUST be prioritized over Pending!)
     *    - LR13: Pending+Active, prio 0x90 (MUST be prioritized!)
     *    - LR0..LR9: Pending with priorities 0x80, 0x20, 0x60, 0x10, 0xB0, 0x30,
     *                0x40 (HW=1 pINTID=512!), 0x70, 0x50, 0xC0
     */
    const uint8_t pend_prios[10] = { 0x80, 0x20, 0x60, 0x10, 0xB0, 0x30, 0x40, 0x70, 0x50, 0xC0 };
    for (uint32_t i = 0; i < 10u; i++) {
        bool is_hw = (i == 6u);
        uint64_t lr = nv2_gic_make_lr(100u + i, pend_prios[i], 1u, true, !is_hw, is_hw,
                                      is_hw ? 512u : 0u);
        uint32_t enc = (i < 8u) ? (NV2_SYS_ICH_LR0_EL2 + i) : (NV2_SYS_ICH_LR8_EL2 + (i - 8u));
        CHECK(nv2_gic_handle_sysreg(&gic, enc, true, &lr));
    }
    uint64_t lr10 = nv2_gic_make_lr(210u, 0xA0u, 2u, true, true, false, 0u); /* Active */
    uint64_t lr13 = nv2_gic_make_lr(213u, 0x90u, 3u, true, true, false, 0u); /* Pend+Act */
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_LR8_EL2 + 2u, true, &lr10));
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_LR8_EL2 + 5u, true, &lr13));

    /* Now 12 valid LRs (>1) -> Underflow clears and PPI 25 deasserts */
    CHECK(!g_hw.l1_ppi_level[NV2_PPI_MAINT_IRQ]);

    /* 3. Multiplex onto M4's 8 physical ICH_LR0..7 */
    CHECK(nv2_gic_load_l2(&gic) == 8u);
    CHECK(gic.last_overflow_count == 4u);
    /* Overflow MUST arm hardware UIE | NPIE for refill */
    CHECK((g_hw.hw_ich_hcr & (NV2_ICH_HCR_UIE | NV2_ICH_HCR_NPIE)) ==
          (NV2_ICH_HCR_UIE | NV2_ICH_HCR_NPIE));

    /* Verify exact priority selection in physical M4 hw_ICH_LR0..7:
     *   slot 0: vLR13 (Active+Pending, prio 0x90) -> vINTID 213
     *   slot 1: vLR10 (Active, prio 0xA0)         -> vINTID 210
     *   slot 2: vLR3  (Pending, prio 0x10)        -> vINTID 103
     *   slot 3: vLR1  (Pending, prio 0x20)        -> vINTID 101
     *   slot 4: vLR5  (Pending, prio 0x30)        -> vINTID 105
     *   slot 5: vLR6  (Pending, prio 0x40, HW sanitized!) -> vINTID 106
     *   slot 6: vLR8  (Pending, prio 0x50)        -> vINTID 108
     *   slot 7: vLR2  (Pending, prio 0x60)        -> vINTID 102
     */
    const uint32_t expected_vintids[8] = { 213u, 210u, 103u, 101u, 105u, 106u, 108u, 102u };
    for (uint32_t s = 0; s < 8u; s++) {
        CHECK((g_hw.hw_lrs[s] & NV2_ICH_LR_VINTID_MASK) == expected_vintids[s]);
    }
    /* Verify HW=1 on slot 5 (vLR6) was sanitized to HW=0, EOI=1 on M4 hardware! */
    CHECK((g_hw.hw_lrs[5] & NV2_ICH_LR_HW) == 0ULL);
    CHECK((g_hw.hw_lrs[5] & NV2_ICH_LR_EOI) != 0ULL);
    CHECK(gic.stats.hw_bit_sanitizations == 1u);

    /* 4. Simulate L2 EOI'ing slot 1 (vLR10 -> State=00, EOI=1) and slot 5 (vLR6 -> State=00),
     *    plus 1 non-present EOI (EOIcount=1) in hw_ICH_HCR_EL2 */
    g_hw.hw_lrs[1] &= ~NV2_ICH_LR_STATE_MASK;
    g_hw.hw_lrs[5] &= ~NV2_ICH_LR_STATE_MASK;
    g_hw.hw_ich_hcr |= (1ULL << NV2_ICH_HCR_EOICOUNT_SHIFT);

    CHECK(nv2_gic_sync_from_l2(&gic)); /* Maintenance IRQ PPI 25 MUST fire! */
    CHECK(g_hw.l1_ppi_level[NV2_PPI_MAINT_IRQ]);

    /* All 8 physical M4 LRs MUST be scrubbed to 0 after L2 exit */
    for (uint32_t s = 0; s < 8u; s++) {
        CHECK(g_hw.hw_lrs[s] == 0ULL);
    }

    /* Check EISR (bit 10 for vLR10!), MISR (EOI | LRENP!), and vLR6 HW=1/pINTID restored */
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_EISR_EL2, false, &val));
    CHECK(val == (1ULL << 10));
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_MISR_EL2, false, &val));
    CHECK((val & (NV2_ICH_MISR_EOI | NV2_ICH_MISR_LRENP)) ==
          (NV2_ICH_MISR_EOI | NV2_ICH_MISR_LRENP));

    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_LR0_EL2 + 6u, false, &val));
    CHECK((val & NV2_ICH_LR_HW) != 0ULL);
    CHECK(((val & NV2_ICH_LR_PINTID_MASK) >> NV2_ICH_LR_PINTID_SHIFT) == 512ULL);
    CHECK((val & NV2_ICH_LR_STATE_MASK) == NV2_ICH_LR_STATE_INVALID);

    /* Disabling ICH_HCR.EN MUST deassert PPI 25 even while MISR is non-zero */
    hcr = 0ULL;
    CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_HCR_EL2, true, &hcr));
    CHECK(!g_hw.l1_ppi_level[NV2_PPI_MAINT_IRQ]);
}

/* ============================================================================
 * Test 8: Nested CNTVOFF_EL2 Composition, Timer Arbitration & M4 WFI Routing
 * ============================================================================ */

static void test_nested_timer_cntvoff_and_wfi_coexistence(void)
{
    mock_hw_reset();
    struct nv2_timer_state timer;
    struct nv2_timer_hw_ops tim_ops = make_timer_ops(&g_hw);
    struct nv2_vcpu_hw_ops vops = make_vcpu_ops(&g_hw);
    struct hv_win_nv2_vcpu vcpu;

    const uint64_t l0_off = 0x0000001234567890ULL;
    const uint64_t l1_off = 0x00000000FEDCBA00ULL;
    g_hw.cntpct = 0x0000005000000000ULL;

    nv2_timer_init(&timer, &tim_ops, l0_off);
    CHECK(g_hw.hw_cntvoff == l0_off);

    /* 1. Zero-drift CNTVOFF_EL2 composition on L1 -> L2 -> L1 */
    uint64_t composed = nv2_timer_enter_l2(&timer, l1_off);
    CHECK(composed == (l0_off + l1_off));
    CHECK(g_hw.hw_cntvoff == composed);
    uint64_t l1_cntvct = g_hw.cntpct - l0_off;
    uint64_t l2_cntvct = nv2_timer_l2_cntvct(&timer, g_hw.cntpct);
    CHECK(l2_cntvct == (l1_cntvct - l1_off)); /* EXACT zero drift! */

    /* Advance physical counter by 24,000,000 ticks (1s at 24 MHz Apple Silicon) */
    g_hw.cntpct += 24000000ULL;
    CHECK(nv2_timer_l2_cntvct(&timer, g_hw.cntpct) == l2_cntvct + 24000000ULL);

    CHECK(nv2_timer_exit_l2(&timer) == l0_off);
    CHECK(g_hw.hw_cntvoff == l0_off);

    /* 2. Virtualize CNTHP_{CTL,CVAL,TVAL}_EL2 (PPI 26) & CNTHV_*_EL2 (PPI 28) */
    uint64_t v = 10000ULL;
    CHECK(nv2_timer_handle_sysreg(&timer, NV2_SYS_CNTHP_TVAL_EL2, true, &v));
    CHECK(timer.cnthp_cval == g_hw.cntpct + 10000ULL);
    v = NV2_TIMER_CTL_ENABLE;
    CHECK(nv2_timer_handle_sysreg(&timer, NV2_SYS_CNTHP_CTL_EL2, true, &v));
    CHECK(!g_hw.l1_ppi_level[NV2_PPI_HYP_PHYS_TIMER]);

    /* Arbitrate against L0 240 Hz deadline (100,000 ticks away): L1 CNTHP (10,000) wins! */
    struct nv2_timer_arb_result arb;
    nv2_timer_arbitrate(&timer, g_hw.cntpct, g_hw.cntpct + 100000ULL, &arb);
    CHECK(!arb.l0_is_earliest);
    CHECK(arb.chosen_hw_deadline == g_hw.cntpct + 10000ULL);
    CHECK(g_hw.hw_cnthp_cval == g_hw.cntpct + 10000ULL);

    /* Program L1 CNTHV closer (5,000 ticks away in L1 virtual counter): CNTHV wins! */
    v = 5000ULL;
    CHECK(nv2_timer_handle_sysreg(&timer, NV2_SYS_CNTHV_TVAL_EL2, true, &v));
    v = NV2_TIMER_CTL_ENABLE;
    CHECK(nv2_timer_handle_sysreg(&timer, NV2_SYS_CNTHV_CTL_EL2, true, &v));
    nv2_timer_arbitrate(&timer, g_hw.cntpct, g_hw.cntpct + 100000ULL, &arb);
    CHECK(!arb.l0_is_earliest);
    CHECK(arb.chosen_hw_deadline == g_hw.cntpct + 5000ULL);

    /* Advance 6,000 ticks -> CNTHV fires PPI 28, CNTHP not yet fired! */
    g_hw.cntpct += 6000ULL;
    nv2_timer_arbitrate(&timer, g_hw.cntpct, g_hw.cntpct + 100000ULL, &arb);
    CHECK(arb.cnthv_irq_pending && g_hw.l1_ppi_level[NV2_PPI_HYP_VIRT_TIMER]);
    CHECK(!arb.cnthp_irq_pending && !g_hw.l1_ppi_level[NV2_PPI_HYP_PHYS_TIMER]);
    CHECK(nv2_timer_handle_sysreg(&timer, NV2_SYS_CNTHV_CTL_EL2, false, &v));
    CHECK((v & NV2_TIMER_CTL_ISTATUS) != 0ULL);

    /* Advance another 5,000 ticks -> CNTHP fires PPI 26, L0 is now earliest upcoming! */
    g_hw.cntpct += 5000ULL;
    nv2_timer_arbitrate(&timer, g_hw.cntpct, g_hw.cntpct + 100000ULL, &arb);
    CHECK(arb.cnthp_irq_pending && g_hw.l1_ppi_level[NV2_PPI_HYP_PHYS_TIMER]);
    CHECK(arb.l0_is_earliest && arb.chosen_hw_deadline == g_hw.cntpct + 100000ULL);

    /* 3. Apple M4 WFI -> WFE Coexistence with vHCR_EL2.TWI routing */
    CHECK(nv2_vcpu_init(&vcpu, 0u, HV_WIN_FLAG_NV2_NESTED, true, g_nvmem,
                        0xFFFF800000080000ULL, NULL, NULL, &timer, &vops) == 0);
    g_hw.phys_el1.vbar = 0xFFFFF80055550000ULL;
    g_hw.phys_el1.elr = 0xFFFFF80100001000ULL;
    g_hw.phys_el1.spsr = NV2_SPSR_M_EL1H;

    /* L1 WFI -> safe WFE wakeup, PC += 4 */
    CHECK(nv2_handle_wfi(&vcpu, 0xFFFFF80055551000ULL, NV2_SPSR_M_EL1H) == NV2_WFI_EMULATED_WFE);
    CHECK(g_hw.safe_wfe_count == 1u);
    CHECK(g_hw.phys_elr_el2 == 0xFFFFF80055551004ULL);

    /* Enter L2 with vHCR_EL2.TWI == 0 -> L2 WFI performs safe WFE wakeup! */
    uint64_t vhcr = NV2_HCR_RW;
    CHECK(nv2_handle_hcr_el2_access(&vcpu, true, &vhcr));
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_ENTERED_L2);
    CHECK(nv2_handle_wfi(&vcpu, 0xFFFFF80100001020ULL, NV2_SPSR_M_EL1H) == NV2_WFI_EMULATED_WFE);
    CHECK(vcpu.mode == NV2_MODE_L2);
    CHECK(g_hw.safe_wfe_count == 2u);
    CHECK(g_hw.phys_elr_el2 == 0xFFFFF80100001024ULL);

    /* Exit back to L1, set vHCR_EL2.TWI == 1, re-enter L2 -> L2 WFI injects trap to L1! */
    CHECK(nv2_inject_exception_to_l1(&vcpu, NV2_EXC_IRQ, 0ULL,
                                     0xFFFFF80100001024ULL, NV2_SPSR_M_EL1H, 0ULL, 0ULL));
    vhcr = NV2_HCR_RW | NV2_HCR_TWI;
    CHECK(nv2_handle_hcr_el2_access(&vcpu, true, &vhcr));
    g_hw.phys_el1.elr = 0xFFFFF80100002000ULL;
    g_hw.phys_el1.spsr = NV2_SPSR_M_EL1H;
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_ENTERED_L2);

    CHECK(nv2_handle_wfi(&vcpu, 0xFFFFF80100002040ULL, NV2_SPSR_M_EL1H) == NV2_WFI_INJECTED_TO_L1);
    CHECK(vcpu.mode == NV2_MODE_L1);
    CHECK(g_hw.safe_wfe_count == 2u); /* Did NOT call L0 WFE */
    CHECK(g_hw.phys_el1.elr == 0xFFFFF80100002040ULL); /* Unadvanced PC per ARM ARM! */
    CHECK(((g_hw.phys_el1.esr & NV2_ESR_EC_MASK) >> NV2_ESR_EC_SHIFT) == NV2_ESR_EC_WFX);
    CHECK((g_hw.phys_el1.esr & NV2_ESR_ISS_WFX_WFE) == 0ULL); /* TI=0 -> WFI */
    CHECK(g_hw.phys_elr_el2 == 0xFFFFF80055550000ULL + NV2_VEC_LOWER64_SYNC);
}

/* ============================================================================
 * Test 9: Read-Only HVC 0xC6000043 (HV_WIN_HVC_NV2_CTRL) Telemetry & Guards
 * ============================================================================ */

static void test_hvc_0xC6000043_readonly_telemetry(void)
{
    mock_hw_reset();
    struct nv2_s2_context s2;
    struct nv2_gic_state gic;
    struct hv_win_nv2_vcpu vcpu;
    struct nv2_s2_hw_ops s2_ops = make_s2_ops(&g_hw);
    struct nv2_gic_hw_ops gic_ops = make_gic_ops(&g_hw);

    nv2_s2_init(&s2, &s2_ops, 0x10010000000ULL, 0x10010010000ULL);
    nv2_gic_init(&gic, &gic_ops, 16u, 8u);
    CHECK(nv2_vcpu_init(&vcpu, 0u, HV_WIN_FLAG_NV2_NESTED | HV_WIN_FLAG_NV2_VBS, true,
                        g_nvmem, 0xFFFF800000090000ULL, &s2, &gic, NULL, NULL) == 0);

    /* OP_QUERY_CAPS (0) */
    uint64_t x0 = HV_WIN_HVC_NV2_CTRL, x1 = HV_WIN_NV2_OP_QUERY_CAPS, x2 = 0ULL, x3 = 0ULL;
    CHECK(hv_win_nv2_handle_hvc(&vcpu, &x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_NV2_STATUS_OK);
    CHECK((x1 & HV_WIN_NV2_CAP_FEAT_NV2) != 0ULL);
    CHECK((x1 & HV_WIN_NV2_CAP_HW_ICH_LR_MUX) != 0ULL);
    CHECK((x1 & HV_WIN_NV2_CAP_VMID0_UAT_SAFE) != 0ULL);
    CHECK((x1 & HV_WIN_NV2_CAP_VBS_HVCI) != 0ULL);
    CHECK((x2 >> 32) == 8ULL);                         /* M4 hw_num_lrs == 8 */
    CHECK(((x2 >> 16) & 0xFFULL) == NV2_VMID_L2_MAX);  /* 63 */
    CHECK(((x2 >> 8) & 0xFFULL) == NV2_VMID_L2_MIN);   /* 2 */
    CHECK((x2 & 0xFFULL) == NV2_VMID_L1_GUEST);        /* 1 */
    CHECK(x3 == (HV_WIN_FLAG_NV2_NESTED | HV_WIN_FLAG_NV2_VBS));

    /* OP_QUERY_STATUS (1) */
    x0 = HV_WIN_HVC_NV2_CTRL;
    x1 = HV_WIN_NV2_OP_QUERY_STATUS;
    CHECK(hv_win_nv2_handle_hvc(&vcpu, &x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_NV2_STATUS_OK);
    CHECK((x1 & 1ULL) == 1ULL);
    CHECK(((x1 >> 8) & 0xFFULL) == NV2_MODE_L1);
    CHECK(((x1 >> 16) & 0xFFFFULL) == NV2_VMID_L1_GUEST);

    /* OP_QUERY_STATS (2) */
    x0 = HV_WIN_HVC_NV2_CTRL;
    x1 = HV_WIN_NV2_OP_QUERY_STATS;
    CHECK(hv_win_nv2_handle_hvc(&vcpu, &x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_NV2_STATUS_OK);

    /* Unknown/mutating opcodes MUST be rejected read-only */
    x0 = HV_WIN_HVC_NV2_CTRL;
    x1 = 99ULL;
    CHECK(hv_win_nv2_handle_hvc(&vcpu, &x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_NV2_STATUS_INVALID_ARG);

    /* Unrelated HVC ID returns false */
    x0 = 0xC6000040ULL;
    CHECK(!hv_win_nv2_handle_hvc(&vcpu, &x0, &x1, &x2, &x3));

    /* Calling 0xC6000043 directly from L2 MUST be DENIED */
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_VTTBR_EL2, nv2_vttbr_encode(0x10050000000ULL, 5u));
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_ELR_EL2, 0xFFFFF80100000000ULL);
    nv2_vncr_write64(&vcpu, NV2_VNCR_OFF_SPSR_EL2, NV2_SPSR_M_EL1H);
    CHECK(nv2_handle_eret(&vcpu) == NV2_ERET_ENTERED_L2);
    x0 = HV_WIN_HVC_NV2_CTRL;
    x1 = HV_WIN_NV2_OP_QUERY_CAPS;
    CHECK(hv_win_nv2_handle_hvc(&vcpu, &x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_NV2_STATUS_DENIED);
}

/* ============================================================================
 * Test 10: Deterministic Fuzz Suite (2,000 Iterations of W^X, Exclusions, VMID, GIC)
 * ============================================================================ */

static uint64_t fuzz_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void test_fuzz_nv2_wx_vmid_gic_invariants(void)
{
    mock_hw_reset();
    struct nv2_s2_context s2;
    struct nv2_gic_state gic;
    struct nv2_s2_hw_ops s2_ops = make_s2_ops(&g_hw);
    struct nv2_gic_hw_ops gic_ops = make_gic_ops(&g_hw);

    nv2_s2_init(&s2, &s2_ops, 0x10010000000ULL, 0x10010010000ULL);
    nv2_gic_init(&gic, &gic_ops, 16u, 8u);

    const uint64_t excl_base = 0x0000010000000000ULL;
    const uint64_t excl_end  = 0x0000010004000000ULL;
    CHECK(nv2_s2_add_exclusion(&s2, excl_base, excl_end, NV2_EXCL_EL2_RAM) == 0);

    const uint64_t vtcr_4k = (24ULL) | (2ULL << NV2_VTCR_SL0_SHIFT) | NV2_VTCR_TG0_4K;
    const uint64_t l2_base = 0x0000000080000000ULL;
    uint64_t l1_vttbr_wx = setup_l1_4level_pt(&g_hw, l2_base, 0u, 1u, 2u, 3u);
    uint64_t l3_idx = (l2_base >> 12) & 0x1FFULL;
    const uint64_t safe_host_16k = 0x0000010080000000ULL;

    const uint8_t perm_palette[4] = { NV2_PERM_NONE, NV2_PERM_RO, NV2_PERM_RW, NV2_PERM_RX };
    uint64_t rng = 0xA51F04C41337BEEFULL;

    for (uint32_t iter = 0; iter < 2000u; iter++) {
        /* A. Randomize 4 KiB sub-page W^X split permissions inside a 16 KiB host frame */
        uint8_t sub_p[4];
        bool has_w = false, has_x = false;
        for (uint32_t s = 0; s < 4u; s++) {
            sub_p[s] = perm_palette[fuzz_next(&rng) & 3ULL];
            if ((sub_p[s] & NV2_PERM_W) != 0u) has_w = true;
            if ((sub_p[s] & NV2_PERM_X) != 0u) has_x = true;
            g_hw.pt_mem[3][l3_idx + s] =
                make_l1_s2_leaf_4k(safe_host_16k + (uint64_t)s * 4096ULL, sub_p[s], true);
        }
        nv2_s2_tlbi_ipas2(&s2, l1_vttbr_wx, l2_base);

        /* Probe every sub-page with a random access */
        uint32_t target_s = (uint32_t)(fuzz_next(&rng) & 3ULL);
        enum nv2_access_kind acc = (enum nv2_access_kind)(fuzz_next(&rng) & 3ULL);
        struct nv2_s2_fault_result res;
        nv2_s2_handle_fault(&s2, l1_vttbr_wx, vtcr_4k, true,
                            l2_base + (uint64_t)target_s * 4096ULL, acc, &res);

        if (sub_p[target_s] == NV2_PERM_NONE) {
            CHECK(res.action == NV2_S2_FAULT_INJECT_L1_TRANS);
        } else {
            bool allowed =
                (acc == NV2_ACCESS_READ && (sub_p[target_s] & NV2_PERM_R) != 0u) ||
                (acc == NV2_ACCESS_WRITE && (sub_p[target_s] & NV2_PERM_W) != 0u) ||
                (acc == NV2_ACCESS_EXEC_EL1 && (sub_p[target_s] & NV2_PERM_PX) != 0u) ||
                (acc == NV2_ACCESS_EXEC_EL0 && (sub_p[target_s] & NV2_PERM_UX) != 0u);
            if (!allowed) {
                CHECK(res.action == NV2_S2_FAULT_INJECT_L1_PERM);
            } else {
                CHECK(res.action == NV2_S2_FAULT_RESOLVED ||
                      res.action == NV2_S2_FAULT_RESOLVED_STEP);
                /* ABSOLUTE W^X INVARIANT: hw_perm NEVER simultaneously sets W and X! */
                CHECK(!((res.hw_perm & NV2_PERM_W) != 0u && (res.hw_perm & NV2_PERM_X) != 0u));
                if (has_w && has_x) {
                    CHECK(res.wx_split);
                }
                if (res.needs_single_step) {
                    CHECK(nv2_s2_complete_single_step(&s2, l1_vttbr_wx, l2_base) == 1u);
                    const struct nv2_shadow_pte *p = nv2_s2_lookup_pte(&s2, l1_vttbr_wx, l2_base);
                    CHECK(p != NULL);
                    CHECK((p->hw_perm & NV2_PERM_W) == 0u && (p->hw_perm & NV2_PERM_X) == 0u);
                }
            }
        }

        /* B. Random L0 exclusion attack -> 100% blocked */
        uint64_t bad_off = (fuzz_next(&rng) % 0x1000u) * NV2_HOST_PAGE_SIZE;
        nv2_s2_handle_fault(&s2, l1_vttbr_wx, vtcr_4k, false, excl_base + bad_off,
                            NV2_ACCESS_WRITE, &res);
        CHECK(res.action == NV2_S2_FAULT_L0_BLOCKED);

        /* C. Random VMID allocation + AGX UAT TLBI save/restore */
        uint32_t root_id = (uint32_t)(fuzz_next(&rng) % 150u);
        uint64_t rand_vttbr = nv2_vttbr_encode(0x10090000000ULL + (uint64_t)root_id * 0x4000ULL,
                                               (uint16_t)(root_id + 1u));
        struct nv2_s2_root *r = nv2_s2_get_or_alloc_root(&s2, rand_vttbr, vtcr_4k);
        CHECK(r != NULL && nv2_vmid_is_valid_l2(r->hw_vmid));
        CHECK(nv2_s2_set_active_vttbr(&s2, r->shadow_vttbr) == 0);

        uint64_t flushed = 0ULL;
        CHECK(nv2_vmid_save_restore_for_agx_tlbi(&s2, NV2_UAT_TLBI_ASID,
                                                 fuzz_next(&rng) & 0xFFULL,
                                                 0ULL, 0ULL, &flushed) == NV2_UAT_STATUS_OK);
        CHECK(g_hw.phys_vttbr_el2 == r->shadow_vttbr);

        /* D. Random 16-LR -> 8-HW-LR GIC mux load & sync */
        if ((iter & 7u) == 0u) {
            uint64_t h = NV2_ICH_HCR_EN | NV2_ICH_HCR_UIE;
            CHECK(nv2_gic_handle_sysreg(&gic, NV2_SYS_ICH_HCR_EL2, true, &h));
            for (uint32_t l = 0; l < 16u; l++) {
                uint64_t rv = fuzz_next(&rng);
                uint8_t st = (uint8_t)(rv & 3u);
                uint8_t pr = (uint8_t)((rv >> 8) & 0xF0u);
                bool hw_b = ((rv >> 16) & 1u) != 0u;
                uint64_t lr = nv2_gic_make_lr(32u + l, pr, st, true, !hw_b, hw_b, (uint16_t)(32u + l));
                uint32_t enc = (l < 8u) ? (NV2_SYS_ICH_LR0_EL2 + l) : (NV2_SYS_ICH_LR8_EL2 + (l - 8u));
                CHECK(nv2_gic_handle_sysreg(&gic, enc, true, &lr));
            }
            uint32_t loaded = nv2_gic_load_l2(&gic);
            CHECK(loaded <= NV2_GIC_M4_MAX_HW_LRS);
            for (uint32_t s = 0; s < NV2_GIC_M4_MAX_HW_LRS; s++) {
                /* HW bit MUST never be exposed directly to M4 hardware */
                CHECK((g_hw.hw_lrs[s] & NV2_ICH_LR_HW) == 0ULL);
            }
            (void)nv2_gic_sync_from_l2(&gic);
            for (uint32_t s = 0; s < NV2_GIC_M4_MAX_HW_LRS; s++) {
                CHECK(g_hw.hw_lrs[s] == 0ULL);
            }
        }
    }
}

/* ============================================================================
 * Main Entry Point
 * ============================================================================ */

int main(void)
{
    printf("=== AsiWin Wave 13: Apple M4 FEAT_NV2 Nested Hyper-V / VBS / WSL2 Suite ===\n");

    RUN_TEST(test_abi_and_vncr_layout);
    RUN_TEST(test_host_hcr_and_tid3_synthesis);
    RUN_TEST(test_l1_to_l2_eret_and_exception_roundtrip);
    RUN_TEST(test_wx_subpage_split_4k_over_16k);
    RUN_TEST(test_malicious_l1_exclusion_enforcement);
    RUN_TEST(test_vmid0_reservation_and_agx_uat_tlbi_stress);
    RUN_TEST(test_gic_ich_lr_hw_mux_and_ppi25);
    RUN_TEST(test_nested_timer_cntvoff_and_wfi_coexistence);
    RUN_TEST(test_hvc_0xC6000043_readonly_telemetry);
    RUN_TEST(test_fuzz_nv2_wx_vmid_gic_invariants);

    printf("===========================================================================\n");
    printf("SUMMARY: %d/%d tests PASSED, %llu assertions verified.\n",
           g_tests_passed, g_tests_run, (unsigned long long)g_assertions);
    return 0;
}
