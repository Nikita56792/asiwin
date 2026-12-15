/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_dma_wx.c - Wave 12 Phase 1 DART DMA Lockdown Planner (USB & PCIe),
 * Thin-EL2 Stage-2 W^X Enforcer (16 KiB Granule) & SENR (0xF4008000) Sanitizer.
 *
 * Pure freestanding C11: zero libc, zero heap, zero FPU, zero banned string calls.
 */

#include "hv_win_dma_wx.h"

/* ==========================================================================
 * Freestanding Memory & Overflow-Safe Helpers
 * ========================================================================== */

static void dw_memset(void *dst, uint8_t val, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < len; i++) {
        p[i] = val;
    }
}

static inline bool dw_u64_add_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
#if defined(__clang__) || defined(__GNUC__)
    return __builtin_add_overflow(a, b, out);
#else
    if (b > UINT64_MAX - a) {
        return true;
    }
    *out = a + b;
    return false;
#endif
}

static bool dw_ranges_overlap(uint64_t a_base, uint64_t a_size,
                              uint64_t b_base, uint64_t b_size)
{
    if (a_size == 0ULL || b_size == 0ULL) {
        return false;
    }
    uint64_t a_end = 0ULL;
    uint64_t b_end = 0ULL;
    if (dw_u64_add_overflow(a_base, a_size, &a_end) ||
        dw_u64_add_overflow(b_base, b_size, &b_end)) {
        return true;
    }
    return (a_base < b_end) && (b_base < a_end);
}

static bool dw_range_contains(uint64_t outer_base, uint64_t outer_size,
                              uint64_t inner_base, uint64_t inner_size)
{
    if (outer_size == 0ULL || inner_size == 0ULL) {
        return false;
    }
    uint64_t outer_end = 0ULL;
    uint64_t inner_end = 0ULL;
    if (dw_u64_add_overflow(outer_base, outer_size, &outer_end) ||
        dw_u64_add_overflow(inner_base, inner_size, &inner_end)) {
        return false;
    }
    return (inner_base >= outer_base) && (inner_end <= outer_end);
}

/* ==========================================================================
 * 1. DART DMA Lockdown Planner (USB dart-usb0..3 & PCIe dart-apcie0..N)
 * ========================================================================== */

bool hv_dart_plan_init(hv_dart_lockdown_plan_t *plan,
                       const hv_dart_lockdown_cfg_t *cfg)
{
    if (!plan || !cfg) {
        return false;
    }
    dw_memset(plan, 0, sizeof(*plan));

    if (cfg->version != HV_DART_VER_T8020 && cfg->version != HV_DART_VER_T8110) {
        return false;
    }
    if (cfg->sid_count == 0u || cfg->sid_count > HV_DART_MAX_SIDS) {
        return false;
    }
    if (cfg->version == HV_DART_VER_T8020 && cfg->sid_count > 16u) {
        return false;
    }

    uint64_t valid_sid_mask = (cfg->sid_count == 64u)
                                  ? UINT64_MAX
                                  : ((1ULL << cfg->sid_count) - 1ULL);
    if ((cfg->active_sid_mask & ~valid_sid_mask) != 0ULL) {
        return false;
    }
    if ((cfg->bypass_sid_mask & ~cfg->active_sid_mask) != 0ULL) {
        return false; /* Bypass SIDs must be explicit subset of active SIDs */
    }

    uint64_t xlat_mask = cfg->active_sid_mask & ~cfg->bypass_sid_mask;
    if (xlat_mask == 0ULL) {
        return false; /* Never allow a DART lockdown plan with zero translated SIDs! */
    }

    /* Validate 16 KiB Stage-2 alignment & PA bounds */
    if (cfg->guest_ram_size == 0ULL || cfg->guest_ram_base < cfg->phys_ram_base) {
        return false;
    }
    if ((cfg->phys_ram_base & HV_DART_PAGE_MASK) != 0ULL ||
        (cfg->guest_ram_base & HV_DART_PAGE_MASK) != 0ULL ||
        (cfg->guest_ram_size & HV_DART_PAGE_MASK) != 0ULL) {
        return false;
    }
    if (cfg->dart_mmio_size == 0ULL || (cfg->dart_mmio_base & HV_DART_PAGE_MASK) != 0ULL) {
        return false;
    }

    uint64_t guest_end = 0ULL;
    uint64_t dart_end = 0ULL;
    if (dw_u64_add_overflow(cfg->guest_ram_base, cfg->guest_ram_size, &guest_end) ||
        dw_u64_add_overflow(cfg->dart_mmio_base, cfg->dart_mmio_size, &dart_end)) {
        return false;
    }

    /* Check architectural DART PA limits */
    uint64_t max_pa = (cfg->version == HV_DART_VER_T8020) ? (1ULL << 40) : (1ULL << 44);
    if (guest_end > max_pa) {
        return false;
    }

    /* Guest RAM must not overlap DART MMIO */
    if (dw_ranges_overlap(cfg->guest_ram_base, cfg->guest_ram_size,
                          cfg->dart_mmio_base, cfg->dart_mmio_size)) {
        return false;
    }

    /* If MSI bypass SIDs are preserved, MSI doorbell PA must be explicit & outside EL2 RAM */
    uint64_t el2_size = cfg->guest_ram_base - cfg->phys_ram_base;
    if (cfg->bypass_sid_mask != 0ULL) {
        if (!cfg->has_msi_doorbell || cfg->msi_doorbell_size == 0ULL) {
            return false;
        }
        uint64_t msi_end = 0ULL;
        if (dw_u64_add_overflow(cfg->msi_doorbell_pa, cfg->msi_doorbell_size, &msi_end)) {
            return false;
        }
        if (el2_size > 0ULL &&
            dw_ranges_overlap(cfg->msi_doorbell_pa, cfg->msi_doorbell_size,
                              cfg->phys_ram_base, el2_size)) {
            return false;
        }
    }

    bool four_level = (cfg->version == HV_DART_VER_T8110) && (guest_end > HV_DART_L1_SPAN_BYTES);

    /* Compute per-SID TCR values: replace BYPASS_DART|BYPASS_DAPF with XLAT_EN on all xlat SIDs */
    for (uint32_t sid = 0; sid < cfg->sid_count; sid++) {
        uint64_t bit = 1ULL << sid;
        if ((xlat_mask & bit) != 0ULL) {
            if (cfg->version == HV_DART_VER_T8020) {
                plan->sid_tcr[sid] = HV_DART_T8020_TCR_XLAT_EN;
            } else {
                plan->sid_tcr[sid] = HV_DART_T8110_TCR_XLAT_EN |
                                     (four_level ? HV_DART_T8110_TCR_FOUR_LEVEL : 0u);
            }
        } else if ((cfg->bypass_sid_mask & bit) != 0ULL) {
            if (cfg->version == HV_DART_VER_T8020) {
                plan->sid_tcr[sid] = HV_DART_T8020_TCR_BYPASS_DART | HV_DART_T8020_TCR_BYPASS_DAPF;
            } else {
                plan->sid_tcr[sid] = HV_DART_T8110_TCR_BYPASS_DART | HV_DART_T8110_TCR_BYPASS_DAPF;
            }
        } else {
            /* Unused SID: translation off AND bypass off -> hardware drops all DMA */
            plan->sid_tcr[sid] = 0u;
        }
    }

    /* Compute exact 16 KiB translation table counts covering [guest_ram_base, guest_end) */
    uint64_t first_l2 = cfg->guest_ram_base / HV_DART_L2_SPAN_BYTES;
    uint64_t last_l2  = (guest_end - 1ULL) / HV_DART_L2_SPAN_BYTES;
    uint64_t first_l1 = cfg->guest_ram_base / HV_DART_L1_SPAN_BYTES;
    uint64_t last_l1  = (guest_end - 1ULL) / HV_DART_L1_SPAN_BYTES;

    plan->controller = cfg->controller;
    plan->version = cfg->version;
    plan->sid_count = cfg->sid_count;
    plan->xlat_sid_mask = xlat_mask;
    plan->bypass_sid_mask = cfg->bypass_sid_mask;
    plan->four_level = four_level;
    plan->lock_ttbr_config = true;
    plan->unmap_dart_mmio_s2 = true;
    plan->dart_mmio_base = cfg->dart_mmio_base;
    plan->dart_mmio_size = cfg->dart_mmio_size;
    plan->phys_ram_base = cfg->phys_ram_base;
    plan->guest_ram_base = cfg->guest_ram_base;
    plan->guest_ram_size = cfg->guest_ram_size;
    plan->has_msi_doorbell = cfg->has_msi_doorbell;
    plan->msi_doorbell_pa = cfg->msi_doorbell_pa;
    plan->msi_doorbell_size = cfg->msi_doorbell_size;

    plan->mapped_16k_pages = cfg->guest_ram_size >> HV_DART_PAGE_SHIFT;
    plan->l0_tables = four_level ? 1u : 0u;
    plan->l1_tables = (uint32_t)(last_l1 - first_l1 + 1ULL);
    plan->l2_tables = (uint32_t)(last_l2 - first_l2 + 1ULL);
    plan->total_pt_bytes = ((uint64_t)plan->l0_tables +
                            (uint64_t)plan->l1_tables +
                            (uint64_t)plan->l2_tables) * HV_DART_PAGE_SIZE;

    plan->valid = true;

    /* Automatically register EL2 RAM & DART MMIO as permanently forbidden DMA targets */
    if (el2_size > 0ULL) {
        if (!hv_dart_plan_add_forbidden(plan, cfg->phys_ram_base, el2_size,
                                        HV_DART_FORBID_EL2_RAM)) {
            plan->valid = false;
            return false;
        }
    }
    if (!hv_dart_plan_add_forbidden(plan, cfg->dart_mmio_base, cfg->dart_mmio_size,
                                    HV_DART_FORBID_MMIO)) {
        plan->valid = false;
        return false;
    }

    return true;
}

bool hv_dart_plan_add_forbidden(hv_dart_lockdown_plan_t *plan,
                                uint64_t base,
                                uint64_t size,
                                hv_dart_forbidden_kind_t kind)
{
    if (!plan || !plan->valid || size == 0ULL) {
        return false;
    }
    uint64_t end = 0ULL;
    if (dw_u64_add_overflow(base, size, &end)) {
        return false;
    }
    if (plan->forbidden_count >= HV_DART_MAX_FORBIDDEN_RANGES) {
        return false;
    }
    hv_dart_range_t *r = &plan->forbidden[plan->forbidden_count++];
    r->base = base;
    r->size = size;
    r->kind = kind;
    return true;
}

static hv_dart_dma_status_t dart_check_forbidden(const hv_dart_lockdown_plan_t *plan,
                                                 uint64_t pa,
                                                 uint64_t len)
{
    for (uint32_t i = 0; i < plan->forbidden_count; i++) {
        if (dw_ranges_overlap(pa, len, plan->forbidden[i].base, plan->forbidden[i].size)) {
            switch (plan->forbidden[i].kind) {
            case HV_DART_FORBID_EL2_RAM: return HV_DART_DMA_DENY_EL2_RAM;
            case HV_DART_FORBID_VAULT:   return HV_DART_DMA_DENY_VAULT;
            case HV_DART_FORBID_MMIO:
            default:                     return HV_DART_DMA_DENY_MMIO;
            }
        }
    }
    return HV_DART_DMA_ALLOW;
}

hv_dart_dma_status_t hv_dart_plan_validate_dma(const hv_dart_lockdown_plan_t *plan,
                                               uint32_t sid,
                                               uint64_t iova,
                                               uint64_t pa,
                                               uint64_t len,
                                               bool is_write)
{
    (void)is_write;
    if (!plan || !plan->valid || len == 0ULL || sid >= plan->sid_count) {
        return HV_DART_DMA_DENY_INVALID_ARG;
    }

    uint64_t iova_end = 0ULL;
    uint64_t pa_end = 0ULL;
    if (dw_u64_add_overflow(iova, len, &iova_end) ||
        dw_u64_add_overflow(pa, len, &pa_end)) {
        return HV_DART_DMA_DENY_OVERFLOW;
    }

    uint64_t sid_bit = 1ULL << sid;
    bool is_bypass = (plan->bypass_sid_mask & sid_bit) != 0ULL;
    bool is_xlat   = (plan->xlat_sid_mask & sid_bit) != 0ULL;

    if (!is_bypass && !is_xlat) {
        return HV_DART_DMA_DENY_INACTIVE_SID;
    }

    /* Check forbidden ranges FIRST (EL2 RAM, MMIO, ASIWIN_EL2_VAULT) */
    hv_dart_dma_status_t f_pa = dart_check_forbidden(plan, pa, len);
    if (f_pa != HV_DART_DMA_ALLOW) {
        return f_pa;
    }
    hv_dart_dma_status_t f_iova = dart_check_forbidden(plan, iova, len);
    if (f_iova != HV_DART_DMA_ALLOW) {
        return f_iova;
    }

    if (is_bypass) {
        /* Hardware MSI bypass SID is ONLY permitted for the explicit MSI doorbell PA */
        if (iova != pa) {
            return HV_DART_DMA_DENY_IOVA_PA_MISMATCH;
        }
        if (plan->has_msi_doorbell &&
            dw_range_contains(plan->msi_doorbell_pa, plan->msi_doorbell_size, pa, len)) {
            return HV_DART_DMA_ALLOW;
        }
        return HV_DART_DMA_DENY_BYPASS_NOT_MSI;
    }

    /* Translated SID: Stage-2 identity mapping strictly inside [guest_ram_base, guest_end) */
    if (iova != pa) {
        return HV_DART_DMA_DENY_IOVA_PA_MISMATCH;
    }
    if (!dw_range_contains(plan->guest_ram_base, plan->guest_ram_size, pa, len)) {
        return HV_DART_DMA_DENY_OUT_OF_GUEST_RAM;
    }

    return HV_DART_DMA_ALLOW;
}

bool hv_dart_plan_materialize_l2_pte(const hv_dart_lockdown_plan_t *plan,
                                     uint64_t iova_16k,
                                     bool allow_read,
                                     bool allow_write,
                                     uint64_t *pte_out)
{
    if (!plan || !plan->valid || !pte_out) {
        return false;
    }
    *pte_out = 0ULL;

    if ((iova_16k & HV_DART_PAGE_MASK) != 0ULL) {
        return false;
    }
    if (dart_check_forbidden(plan, iova_16k, HV_DART_PAGE_SIZE) != HV_DART_DMA_ALLOW) {
        return false;
    }
    if (!dw_range_contains(plan->guest_ram_base, plan->guest_ram_size,
                           iova_16k, HV_DART_PAGE_SIZE)) {
        return false;
    }

    uint64_t pte = HV_DART_PTE_VALID | HV_DART_PTE_SP_END_FULL;
    if (plan->version == HV_DART_VER_T8110) {
        pte |= (iova_16k >> HV_DART_T8110_PADDR_SHIFT) & HV_DART_T8110_PADDR_MASK;
        if (!allow_write) {
            pte |= HV_DART_T8110_NO_WRITE;
        }
        if (!allow_read) {
            pte |= HV_DART_T8110_NO_READ;
        }
    } else {
        pte |= (iova_16k & HV_DART_T8020_PADDR_MASK) | HV_DART_T8020_PTE_DIS_SP;
        if (!allow_write) {
            pte |= HV_DART_T8020_NO_WRITE;
        }
        if (!allow_read) {
            pte |= HV_DART_T8020_NO_READ;
        }
    }

    *pte_out = pte;
    return true;
}

/* ==========================================================================
 * 2. Thin-EL2 Stage-2 W^X Enforcer (16 KiB Granule)
 * ========================================================================== */

static bool wx_perms_valid(uint32_t perms)
{
    return (perms & ~HV_S2_PERM_RWX) == 0u;
}

static bool wx_is_wx_violation(uint32_t perms)
{
    return ((perms & HV_S2_PERM_W) != 0u) && ((perms & HV_S2_PERM_X) != 0u);
}

static bool wx_overlaps_any_el2_region(const hv_win_wx_state_t *st,
                                       uint64_t pa_base,
                                       uint64_t size)
{
    for (uint32_t i = 0; i < st->el2_region_count; i++) {
        if (dw_ranges_overlap(pa_base, size,
                              st->el2_regions[i].pa_base, st->el2_regions[i].size)) {
            return true;
        }
    }
    return false;
}

hv_wx_status_t hv_win_wx_init(hv_win_wx_state_t *st,
                              uint64_t phys_ram_base,
                              uint64_t guest_ram_base,
                              uint64_t guest_ram_size,
                              uint64_t el2_win_flags,
                              uint16_t senr_caps_lo)
{
    if (!st || guest_ram_size == 0ULL || guest_ram_base < phys_ram_base) {
        return HV_WX_ERR_INVALID_ARG;
    }
    if ((phys_ram_base & HV_WX_PAGE_MASK) != 0ULL ||
        (guest_ram_base & HV_WX_PAGE_MASK) != 0ULL ||
        (guest_ram_size & HV_WX_PAGE_MASK) != 0ULL) {
        return HV_WX_ERR_ALIGN;
    }
    uint64_t guest_end = 0ULL;
    if (dw_u64_add_overflow(guest_ram_base, guest_ram_size, &guest_end)) {
        return HV_WX_ERR_OVERFLOW;
    }

    dw_memset(st, 0, sizeof(*st));
    st->phys_ram_base = phys_ram_base;
    st->guest_ram_base = guest_ram_base;
    st->guest_ram_size = guest_ram_size;

    /* Initialize SENR (0xF4008000) to safe SPEC-EL2-002 defaults */
    st->senr.bldp = 75u;
    st->senr.blkb = 0u;
    st->senr.alsl = HV_SENR_UNAVAILABLE;
    st->senr.scap = HV_SENR_MAGIC_HI | (uint32_t)senr_caps_lo;
    st->senr.lidc = 0u;
    st->senr.hang = HV_SENR_UNAVAILABLE;
    st->senr.tmpc = HV_SENR_TEMP_FALLBACK_DK;
    st->senr.tmpg = HV_SENR_TEMP_FALLBACK_DK;
    st->senr.tmpb = HV_SENR_TEMP_FALLBACK_DK;
    st->senr.acon = 1u;
    st->senr.evts = 0u;
    st->senr.amic = 0u;
    st->senr.asts = 0u;
    st->senr.flgl = (uint32_t)(el2_win_flags & 0xFFFFFFFFULL);
    st->senr.flgh = (uint32_t)(el2_win_flags >> 32);
    st->senr.therm_cap_pct = HV_SENR_THERM_CAP_MAX_PCT;
    st->senr.standby_floor = 0u;
    st->senr.senr_caps = HV_SENR_CAP_CPPC_OWNS_THERM;

    st->initialized = true;
    return HV_WX_OK;
}

hv_wx_status_t hv_win_wx_add_el2_region(hv_win_wx_state_t *st,
                                        uint64_t pa_base,
                                        uint64_t size,
                                        hv_el2_region_kind_t kind)
{
    if (!st || !st->initialized) {
        return HV_WX_ERR_NOT_INIT;
    }
    if (st->el2_locked) {
        return HV_WX_ERR_ALREADY_LOCKED;
    }
    if (size == 0ULL) {
        return HV_WX_ERR_INVALID_ARG;
    }
    if ((pa_base & HV_WX_PAGE_MASK) != 0ULL || (size & HV_WX_PAGE_MASK) != 0ULL) {
        return HV_WX_ERR_ALIGN;
    }
    uint64_t end = 0ULL;
    if (dw_u64_add_overflow(pa_base, size, &end)) {
        return HV_WX_ERR_OVERFLOW;
    }
    if (st->el2_region_count >= HV_WX_MAX_LOCKED_EL2_REGIONS) {
        return HV_WX_ERR_TABLE_FULL;
    }

    /* Ensure no already-mapped guest region overlaps this EL2 protected range */
    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        if (st->guest_regions[i].in_use &&
            dw_ranges_overlap(st->guest_regions[i].pa_base, st->guest_regions[i].size,
                              pa_base, size)) {
            return HV_WX_ERR_OVERLAP;
        }
    }

    hv_el2_locked_region_t *r = &st->el2_regions[st->el2_region_count++];
    r->pa_base = pa_base;
    r->size = size;
    r->kind = kind;
    return HV_WX_OK;
}

hv_wx_status_t hv_win_wx_lock_el2_regions(hv_win_wx_state_t *st)
{
    if (!st || !st->initialized) {
        return HV_WX_ERR_NOT_INIT;
    }
    st->el2_locked = true;
    return HV_WX_OK;
}

static int wx_alloc_guest_slot(hv_win_wx_state_t *st)
{
    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        if (!st->guest_regions[i].in_use) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t wx_free_guest_slots(const hv_win_wx_state_t *st)
{
    uint32_t count = 0u;
    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        if (!st->guest_regions[i].in_use) {
            count++;
        }
    }
    return count;
}

hv_wx_status_t hv_win_wx_map_guest(hv_win_wx_state_t *st,
                                   uint64_t ipa_base,
                                   uint64_t pa_base,
                                   uint64_t size,
                                   uint32_t perms)
{
    if (!st || !st->initialized) {
        return HV_WX_ERR_NOT_INIT;
    }
    if (size == 0ULL || !wx_perms_valid(perms)) {
        return HV_WX_ERR_INVALID_ARG;
    }
    if ((ipa_base & HV_WX_PAGE_MASK) != 0ULL ||
        (pa_base & HV_WX_PAGE_MASK) != 0ULL ||
        (size & HV_WX_PAGE_MASK) != 0ULL) {
        return HV_WX_ERR_ALIGN;
    }
    uint64_t ipa_end = 0ULL;
    uint64_t pa_end = 0ULL;
    if (dw_u64_add_overflow(ipa_base, size, &ipa_end) ||
        dw_u64_add_overflow(pa_base, size, &pa_end)) {
        return HV_WX_ERR_OVERFLOW;
    }

    /* Block ANY mapping overlapping EL2 protected regions or EL2 DRAM */
    uint64_t el2_dram_size = st->guest_ram_base - st->phys_ram_base;
    if ((el2_dram_size > 0ULL && dw_ranges_overlap(pa_base, size, st->phys_ram_base, el2_dram_size)) ||
        wx_overlaps_any_el2_region(st, pa_base, size)) {
        st->el2_map_attempts_blocked++;
        return HV_WX_ERR_EL2_PROTECTED;
    }

    /* Target PA must reside strictly within guest RAM */
    if (!dw_range_contains(st->guest_ram_base, st->guest_ram_size, pa_base, size)) {
        st->el2_map_attempts_blocked++;
        return HV_WX_ERR_OUT_OF_GUEST_RAM;
    }

    /* Post-ExitBootServices strict W^X enforcement: !(writable && executable) */
    if (st->post_ebs && wx_is_wx_violation(perms)) {
        st->wx_violations_blocked++;
        return HV_WX_ERR_WX_VIOLATION;
    }

    /* Reject overlapping IPA mappings */
    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        if (st->guest_regions[i].in_use &&
            dw_ranges_overlap(st->guest_regions[i].ipa_base, st->guest_regions[i].size,
                              ipa_base, size)) {
            return HV_WX_ERR_OVERLAP;
        }
    }

    int slot = wx_alloc_guest_slot(st);
    if (slot < 0) {
        return HV_WX_ERR_TABLE_FULL;
    }

    hv_wx_guest_region_t *r = &st->guest_regions[slot];
    r->in_use = true;
    r->ipa_base = ipa_base;
    r->pa_base = pa_base;
    r->size = size;
    r->perms = perms;
    r->code_locked_rx = false;
    st->guest_region_count++;
    return HV_WX_OK;
}

hv_wx_status_t hv_win_wx_set_perms(hv_win_wx_state_t *st,
                                   uint64_t ipa_base,
                                   uint64_t size,
                                   uint32_t new_perms)
{
    if (!st || !st->initialized) {
        return HV_WX_ERR_NOT_INIT;
    }
    if (size == 0ULL || !wx_perms_valid(new_perms)) {
        return HV_WX_ERR_INVALID_ARG;
    }
    if ((ipa_base & HV_WX_PAGE_MASK) != 0ULL || (size & HV_WX_PAGE_MASK) != 0ULL) {
        return HV_WX_ERR_ALIGN;
    }
    uint64_t req_end = 0ULL;
    if (dw_u64_add_overflow(ipa_base, size, &req_end)) {
        return HV_WX_ERR_OVERFLOW;
    }

    if (st->post_ebs && wx_is_wx_violation(new_perms)) {
        st->wx_violations_blocked++;
        return HV_WX_ERR_WX_VIOLATION;
    }

    /* Pre-flight transactional validation: full coverage, no locked-code downgrade, slot budget */
    uint64_t covered = 0ULL;
    uint32_t extra_slots_needed = 0u;

    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        const hv_wx_guest_region_t *r = &st->guest_regions[i];
        if (!r->in_use || !dw_ranges_overlap(r->ipa_base, r->size, ipa_base, size)) {
            continue;
        }
        if (r->code_locked_rx && ((new_perms & HV_S2_PERM_W) != 0u)) {
            st->code_downgrade_blocked++;
            return HV_WX_ERR_CODE_LOCKED;
        }

        uint64_t r_end = r->ipa_base + r->size;
        uint64_t ov_start = (r->ipa_base > ipa_base) ? r->ipa_base : ipa_base;
        uint64_t ov_end = (r_end < req_end) ? r_end : req_end;
        covered += (ov_end - ov_start);

        if (r->ipa_base < ov_start) {
            extra_slots_needed++;
        }
        if (r_end > ov_end) {
            extra_slots_needed++;
        }
    }

    if (covered != size) {
        return HV_WX_ERR_NOT_MAPPED;
    }
    if (extra_slots_needed > wx_free_guest_slots(st)) {
        return HV_WX_ERR_TABLE_FULL;
    }

    /* Apply splits & permission updates (snapshot active count boundary by iterating fixed array) */
    uint32_t touched[HV_WX_MAX_GUEST_REGIONS];
    uint32_t touched_count = 0u;
    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        if (st->guest_regions[i].in_use &&
            dw_ranges_overlap(st->guest_regions[i].ipa_base, st->guest_regions[i].size,
                              ipa_base, size)) {
            touched[touched_count++] = i;
        }
    }

    for (uint32_t t = 0; t < touched_count; t++) {
        hv_wx_guest_region_t orig = st->guest_regions[touched[t]];
        uint64_t orig_end = orig.ipa_base + orig.size;
        uint64_t ov_start = (orig.ipa_base > ipa_base) ? orig.ipa_base : ipa_base;
        uint64_t ov_end = (orig_end < req_end) ? orig_end : req_end;

        /* Update middle overlapping piece in-place */
        hv_wx_guest_region_t *mid = &st->guest_regions[touched[t]];
        mid->ipa_base = ov_start;
        mid->pa_base = orig.pa_base + (ov_start - orig.ipa_base);
        mid->size = ov_end - ov_start;
        mid->perms = new_perms;
        mid->code_locked_rx = orig.code_locked_rx;

        /* Create prefix if needed */
        if (orig.ipa_base < ov_start) {
            int pslot = wx_alloc_guest_slot(st);
            hv_wx_guest_region_t *pre = &st->guest_regions[pslot];
            pre->in_use = true;
            pre->ipa_base = orig.ipa_base;
            pre->pa_base = orig.pa_base;
            pre->size = ov_start - orig.ipa_base;
            pre->perms = orig.perms;
            pre->code_locked_rx = orig.code_locked_rx;
            st->guest_region_count++;
        }

        /* Create suffix if needed */
        if (orig_end > ov_end) {
            int sslot = wx_alloc_guest_slot(st);
            hv_wx_guest_region_t *suf = &st->guest_regions[sslot];
            suf->in_use = true;
            suf->ipa_base = ov_end;
            suf->pa_base = orig.pa_base + (ov_end - orig.ipa_base);
            suf->size = orig_end - ov_end;
            suf->perms = orig.perms;
            suf->code_locked_rx = orig.code_locked_rx;
            st->guest_region_count++;
        }
    }

    return HV_WX_OK;
}

hv_wx_status_t hv_win_wx_lock_code_region(hv_win_wx_state_t *st,
                                          uint64_t ipa_base,
                                          uint64_t size)
{
    /* First transition the exact sub-range cleanly to RX (R | X, no W) */
    hv_wx_status_t rc = hv_win_wx_set_perms(st, ipa_base, size, HV_S2_PERM_RX);
    if (rc != HV_WX_OK) {
        return rc;
    }

    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        hv_wx_guest_region_t *r = &st->guest_regions[i];
        if (r->in_use && dw_ranges_overlap(r->ipa_base, r->size, ipa_base, size)) {
            r->code_locked_rx = true;
        }
    }
    return HV_WX_OK;
}

hv_wx_status_t hv_win_wx_exit_boot_services(hv_win_wx_state_t *st)
{
    if (!st || !st->initialized) {
        return HV_WX_ERR_NOT_INIT;
    }

    st->el2_locked = true;
    st->post_ebs = true;

    /* Sanitize any pre-EBS RWX/WX mapping by stripping W so !(W && X) holds everywhere */
    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        hv_wx_guest_region_t *r = &st->guest_regions[i];
        if (r->in_use && wx_is_wx_violation(r->perms)) {
            r->perms &= ~HV_S2_PERM_W;
        }
    }

    return HV_WX_OK;
}

bool hv_win_wx_query_page(const hv_win_wx_state_t *st,
                          uint64_t ipa_16k,
                          uint64_t *pa_out,
                          uint32_t *perms_out)
{
    if (!st || !st->initialized || (ipa_16k & HV_WX_PAGE_MASK) != 0ULL) {
        return false;
    }
    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        const hv_wx_guest_region_t *r = &st->guest_regions[i];
        if (r->in_use && dw_range_contains(r->ipa_base, r->size, ipa_16k, HV_WX_PAGE_SIZE)) {
            if (pa_out) {
                *pa_out = r->pa_base + (ipa_16k - r->ipa_base);
            }
            if (perms_out) {
                *perms_out = r->perms;
            }
            return true;
        }
    }
    return false;
}

bool hv_win_wx_encode_s2_pte(uint64_t pa_16k, uint32_t perms, uint64_t *pte_out)
{
    if (!pte_out || (pa_16k & HV_WX_PAGE_MASK) != 0ULL || !wx_perms_valid(perms)) {
        return false;
    }
    *pte_out = 0ULL;

    /* Hard W^X invariant at PTE encoding layer */
    if (wx_is_wx_violation(perms)) {
        return false;
    }
    if (perms == HV_S2_PERM_NONE) {
        return true; /* Unmapped invalid descriptor (0) */
    }

    uint64_t pte = (pa_16k & HV_S2_PTE_PA_MASK) |
                   HV_S2_PTE_VALID_PAGE |
                   HV_S2_PTE_AF |
                   HV_S2_PTE_SH_INNER;

    if ((perms & HV_S2_PERM_R) && (perms & HV_S2_PERM_W)) {
        pte |= HV_S2_PTE_S2AP_RW;
    } else if (perms & HV_S2_PERM_R) {
        pte |= HV_S2_PTE_S2AP_RO;
    } else if (perms & HV_S2_PERM_W) {
        pte |= HV_S2_PTE_S2AP_WO;
    }

    if ((perms & HV_S2_PERM_X) == 0u) {
        pte |= HV_S2_PTE_XN_ALL;
    }

    *pte_out = pte;
    return true;
}

bool hv_win_wx_verify_invariants(const hv_win_wx_state_t *st)
{
    if (!st || !st->initialized) {
        return false;
    }
    uint64_t el2_dram_size = st->guest_ram_base - st->phys_ram_base;

    for (uint32_t i = 0; i < HV_WX_MAX_GUEST_REGIONS; i++) {
        const hv_wx_guest_region_t *r = &st->guest_regions[i];
        if (!r->in_use) {
            continue;
        }
        /* Post-EBS strict W^X invariant */
        if (st->post_ebs && wx_is_wx_violation(r->perms)) {
            return false;
        }
        /* Zero overlap with EL2 DRAM or any locked EL2 region */
        if (el2_dram_size > 0ULL &&
            dw_ranges_overlap(r->pa_base, r->size, st->phys_ram_base, el2_dram_size)) {
            return false;
        }
        if (wx_overlaps_any_el2_region(st, r->pa_base, r->size)) {
            return false;
        }
        /* Strictly inside guest RAM */
        if (!dw_range_contains(st->guest_ram_base, st->guest_ram_size, r->pa_base, r->size)) {
            return false;
        }
    }
    return true;
}

/* ==========================================================================
 * 3. SENR Unified EL2 Sensor/Control Page (0xF4008000) Sanitizer
 * ========================================================================== */

hv_senr_status_t hv_win_senr_guest_read(const hv_win_wx_state_t *st,
                                        uint64_t addr,
                                        uint32_t width,
                                        uint32_t *val_out)
{
    if (!st || !st->initialized || !val_out) {
        return HV_SENR_ERR_NOT_INIT;
    }
    if (width != 4u || (addr & 3ULL) != 0ULL) {
        return HV_SENR_ERR_ALIGN_OR_WIDTH;
    }
    if (addr < HV_SENR_MMIO_BASE || addr >= (HV_SENR_MMIO_BASE + HV_SENR_MMIO_SIZE)) {
        return HV_SENR_ERR_UNMAPPED;
    }

    uint32_t off = (uint32_t)(addr - HV_SENR_MMIO_BASE);
    switch (off) {
    case HV_SENR_REG_BLDP: *val_out = st->senr.bldp; return HV_SENR_OK;
    case HV_SENR_REG_BLKB: *val_out = st->senr.blkb; return HV_SENR_OK;
    case HV_SENR_REG_ALSL: *val_out = st->senr.alsl; return HV_SENR_OK;
    case HV_SENR_REG_SCAP: *val_out = st->senr.scap; return HV_SENR_OK;
    case HV_SENR_REG_LIDC: *val_out = st->senr.lidc; return HV_SENR_OK;
    case HV_SENR_REG_HANG: *val_out = st->senr.hang; return HV_SENR_OK;
    case HV_SENR_REG_TMPC: *val_out = st->senr.tmpc; return HV_SENR_OK;
    case HV_SENR_REG_TMPG: *val_out = st->senr.tmpg; return HV_SENR_OK;
    case HV_SENR_REG_TMPB: *val_out = st->senr.tmpb; return HV_SENR_OK;
    case HV_SENR_REG_ACON: *val_out = st->senr.acon; return HV_SENR_OK;
    case HV_SENR_REG_EVTS: *val_out = st->senr.evts; return HV_SENR_OK;
    case HV_SENR_REG_AMIC: *val_out = st->senr.amic; return HV_SENR_OK;
    case HV_SENR_REG_ASTS: *val_out = st->senr.asts; return HV_SENR_OK;
    case HV_SENR_REG_FLGL:          *val_out = st->senr.flgl; return HV_SENR_OK;
    case HV_SENR_REG_FLGH:          *val_out = st->senr.flgh; return HV_SENR_OK;
    case HV_SENR_REG_THERM_CAP_PCT: *val_out = st->senr.therm_cap_pct; return HV_SENR_OK;
    case HV_SENR_REG_STANDBY_FLOOR: *val_out = st->senr.standby_floor; return HV_SENR_OK;
    case HV_SENR_REG_SENR_CAPS:     *val_out = st->senr.senr_caps; return HV_SENR_OK;
    default:
        *val_out = 0u;
        return HV_SENR_ERR_UNMAPPED;
    }
}

hv_senr_status_t hv_win_senr_guest_write(hv_win_wx_state_t *st,
                                         uint64_t addr,
                                         uint32_t width,
                                         uint32_t val)
{
    if (!st || !st->initialized) {
        return HV_SENR_ERR_NOT_INIT;
    }
    if (width != 4u || (addr & 3ULL) != 0ULL) {
        st->senr.blocked_writes++;
        return HV_SENR_ERR_ALIGN_OR_WIDTH;
    }
    if (addr < HV_SENR_MMIO_BASE || addr >= (HV_SENR_MMIO_BASE + HV_SENR_MMIO_SIZE)) {
        st->senr.blocked_writes++;
        return HV_SENR_ERR_UNMAPPED;
    }

    uint32_t off = (uint32_t)(addr - HV_SENR_MMIO_BASE);
    switch (off) {
    case HV_SENR_REG_BLDP:
        if (val < HV_SENR_BLDP_MIN || val > HV_SENR_BLDP_MAX) {
            st->senr.blocked_writes++;
            return HV_SENR_ERR_OUT_OF_RANGE;
        }
        st->senr.bldp = val;
        return HV_SENR_OK;

    case HV_SENR_REG_BLKB:
        if (val > HV_SENR_BLKB_MAX) {
            st->senr.blocked_writes++;
            return HV_SENR_ERR_OUT_OF_RANGE;
        }
        st->senr.blkb = val;
        return HV_SENR_OK;

    case HV_SENR_REG_EVTS:
        /* RW1C: allow clearing ONLY valid event bits; reject spoofing reserved bits */
        if ((val & ~HV_SENR_EVTS_VALID_MASK) != 0u) {
            st->senr.blocked_writes++;
            return HV_SENR_ERR_OUT_OF_RANGE;
        }
        st->senr.evts &= ~(val & HV_SENR_EVTS_VALID_MASK);
        return HV_SENR_OK;

    case HV_SENR_REG_AMIC:
        if (val > 1u) {
            st->senr.blocked_writes++;
            return HV_SENR_ERR_OUT_OF_RANGE;
        }
        st->senr.amic = val;
        return HV_SENR_OK;

    case HV_SENR_REG_THERM_CAP_PCT:
        if (val < HV_SENR_THERM_CAP_MIN_PCT || val > HV_SENR_THERM_CAP_MAX_PCT) {
            st->senr.blocked_writes++;
            return HV_SENR_ERR_OUT_OF_RANGE;
        }
        st->senr.therm_cap_pct = val;
        return HV_SENR_OK;

    case HV_SENR_REG_STANDBY_FLOOR:
        if (val > HV_SENR_STANDBY_FLOOR_MAX) {
            st->senr.blocked_writes++;
            return HV_SENR_ERR_OUT_OF_RANGE;
        }
        st->senr.standby_floor = val;
        return HV_SENR_OK;

    /* Strictly Read-Only registers: prevent spoofing flags, caps, thermals, lid/ALS */
    case HV_SENR_REG_ALSL:
    case HV_SENR_REG_SCAP:
    case HV_SENR_REG_LIDC:
    case HV_SENR_REG_HANG:
    case HV_SENR_REG_TMPC:
    case HV_SENR_REG_TMPG:
    case HV_SENR_REG_TMPB:
    case HV_SENR_REG_ACON:
    case HV_SENR_REG_ASTS:
    case HV_SENR_REG_FLGL:
    case HV_SENR_REG_FLGH:
    case HV_SENR_REG_SENR_CAPS:
        st->senr.blocked_writes++;
        return HV_SENR_ERR_READ_ONLY;

    default:
        st->senr.blocked_writes++;
        return HV_SENR_ERR_UNMAPPED;
    }
}

static uint32_t senr_sanitize_temp(uint32_t dk)
{
    if (dk < HV_SENR_TEMP_MIN_DK || dk > HV_SENR_TEMP_MAX_DK) {
        return HV_SENR_TEMP_FALLBACK_DK;
    }
    return dk;
}

void hv_win_senr_el2_set_temps(hv_win_wx_state_t *st,
                               uint32_t cpu_dk,
                               uint32_t gpu_dk,
                               uint32_t bat_dk)
{
    if (!st || !st->initialized) {
        return;
    }
    st->senr.tmpc = senr_sanitize_temp(cpu_dk);
    st->senr.tmpg = senr_sanitize_temp(gpu_dk);
    st->senr.tmpb = senr_sanitize_temp(bat_dk);
}

void hv_win_senr_el2_set_lid_hinge(hv_win_wx_state_t *st,
                                   bool lid_closed,
                                   uint32_t hinge_decideg)
{
    if (!st || !st->initialized) {
        return;
    }
    st->senr.lidc = lid_closed ? 1u : 0u;
    if (hinge_decideg <= HV_SENR_HANG_MAX) {
        st->senr.hang = hinge_decideg;
    } else {
        st->senr.hang = HV_SENR_UNAVAILABLE;
    }
}

void hv_win_senr_el2_raise_event(hv_win_wx_state_t *st, uint32_t event_bits)
{
    if (!st || !st->initialized) {
        return;
    }
    st->senr.evts |= (event_bits & HV_SENR_EVTS_VALID_MASK);
}
