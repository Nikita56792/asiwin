/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ane_hw.c - Freestanding C11 Apple Neural Engine Core & DART-T8110 Engine
 *
 * Implements:
 *   - 2-level 16 KiB DART-T8110 / DART-T8020 IOMMU mapper across DARTLLT/BRD/BWR
 *   - Safe staged bring-up state machine (ZERO MMIO reads on stub/gated/PMGR-off)
 *   - H14 ANE 256-bit Task Descriptor builder & 8-queue TQ submission ring
 *   - Monotonic 64-bit fence completion, ISR/DPC handler, watchdog recovery
 *   - D0 <-> D3 PMGR idle power gating (0 mW idle & Modern Standby)
 *
 * Freestanding C11: zero libc, zero FPU, zero bare static-assert keywords.
 */

#include "apple_ane_hw.h"

/* ==========================================================================
 * Internal Freestanding Helpers (Zero libc / Zero memcpy/memset Calls)
 * ========================================================================== */

static void aane_zero_bytes(void *dst, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static uint32_t aane_r32(const apple_ane_mmio_ops_t *mmio, uint32_t bank, uint32_t off)
{
    if (mmio == NULL || mmio->read32 == NULL) {
        return 0u;
    }
    return mmio->read32(mmio->ctx, bank, off);
}

static void aane_w32(const apple_ane_mmio_ops_t *mmio, uint32_t bank, uint32_t off, uint32_t val)
{
    if (mmio != NULL && mmio->write32 != NULL) {
        mmio->write32(mmio->ctx, bank, off, val);
    }
}

static void aane_udelay(const apple_ane_mmio_ops_t *mmio, uint32_t us)
{
    if (mmio != NULL && mmio->udelay != NULL) {
        mmio->udelay(mmio->ctx, us);
    }
}

static uint64_t aane_align_up_u64(uint64_t val, uint64_t align)
{
    uint64_t mask = align - 1ULL;
    if (val > (UINT64_MAX - mask)) {
        return 0ULL;
    }
    return (val + mask) & ~mask;
}

static bool aane_pa_valid(uint64_t pa, uint32_t pa_bits)
{
    uint64_t limit;
    if ((pa & AANE_DART_PAGE_MASK) != 0ULL) {
        return false;
    }
    if (pa_bits >= 64u) {
        return true;
    }
    limit = 1ULL << pa_bits;
    return pa < limit;
}

/* ==========================================================================
 * 1. Real 2-Level 16 KiB DART-T8110 / DART-T8020 Page-Table Engine
 * ========================================================================== */

bool apple_ane_dart_validate_signature(apple_ane_dart_ver_t ver,
                                       uint32_t p1, uint32_t p2,
                                       uint32_t p3, uint32_t p4)
{
    uint32_t ps_field;

    (void)p2;
    /* Guard against unmapped/power-gated 0xFFFFFFFF bus sentinel */
    if (p1 == 0xFFFFFFFFu || p2 == 0xFFFFFFFFu) {
        return false;
    }
    ps_field = (p1 & AANE_DART_PARAMS1_PS_MASK) >> AANE_DART_PARAMS1_PS_SHIFT;
    if (ps_field != AANE_DART_PARAMS1_16K_PS) {
        return false;
    }

    if (ver == APPLE_ANE_DART_T8110) {
        uint32_t pa_bits;
        uint32_t va_bits;
        uint32_t ver_maj;
        uint32_t sids;
        if (p3 == 0u || p3 == 0xFFFFFFFFu || p4 == 0u || p4 == 0xFFFFFFFFu) {
            return false;
        }
        pa_bits = (p3 >> AANE_DART_T8110_P3_PA_SHIFT) & AANE_DART_T8110_P3_PA_MASK;
        va_bits = (p3 >> AANE_DART_T8110_P3_VA_SHIFT) & AANE_DART_T8110_P3_VA_MASK;
        ver_maj = (p3 >> AANE_DART_T8110_P3_MAJ_SHIFT) & AANE_DART_T8110_P3_MAJ_MASK;
        sids    = p4 & AANE_DART_T8110_P4_SIDS_MASK;
        if (pa_bits < 36u || pa_bits > AANE_DART_MAX_PA_BITS) {
            return false;
        }
        if (va_bits < 32u || va_bits > 47u) {
            return false;
        }
        if (ver_maj < 1u || ver_maj > 15u) {
            return false;
        }
        if (sids == 0u || sids > 256u) {
            return false;
        }
    }
    return true;
}

uint32_t apple_ane_dart_encode_ttbr(apple_ane_dart_ver_t ver, uint64_t l1_pa)
{
    if ((l1_pa & AANE_DART_PAGE_MASK) != 0ULL) {
        return 0u;
    }
    if (ver == APPLE_ANE_DART_T8110) {
        if (l1_pa >= (1ULL << AANE_DART_T8110_TTBR_MAX_PA_BITS)) {
            return 0u;
        }
        {
            uint32_t addr_field = (uint32_t)((l1_pa >> AANE_DART_T8110_TTBR_SHIFT)
                                             << AANE_DART_T8110_TTBR_ADDR_SHF);
            return (addr_field & 0x3FFFFFFCu) | AANE_DART_T8110_TTBR_VALID;
        }
    }
    if (l1_pa >= (1ULL << 43u)) {
        return 0u;
    }
    return (uint32_t)((l1_pa >> AANE_DART_T8020_TTBR_SHIFT) & 0x7FFFFFFFu) |
           AANE_DART_T8020_TTBR_VALID;
}

uint64_t apple_ane_dart_encode_l1(apple_ane_dart_ver_t ver, uint64_t l2_pa)
{
    if (ver == APPLE_ANE_DART_T8110) {
        uint64_t paddr_bits = (l2_pa >> AANE_DART_T8110_PADDR_SHIFT) & AANE_DART_T8110_PADDR_MASK;
        return paddr_bits | AANE_DART_PTE_VALID;
    }
    return (l2_pa & AANE_DART_T8020_PADDR_MASK) | AANE_DART_PTE_VALID;
}

uint64_t apple_ane_dart_decode_l1(apple_ane_dart_ver_t ver, uint64_t l1_entry)
{
    if ((l1_entry & AANE_DART_PTE_VALID) == 0ULL) {
        return 0ULL;
    }
    if (ver == APPLE_ANE_DART_T8110) {
        return (l1_entry & AANE_DART_T8110_PADDR_MASK) << AANE_DART_T8110_PADDR_SHIFT;
    }
    return l1_entry & AANE_DART_T8020_PADDR_MASK;
}

uint64_t apple_ane_dart_encode_l2(apple_ane_dart_ver_t ver, uint64_t pa, uint32_t prot)
{
    uint64_t pte = AANE_DART_PTE_VALID | AANE_DART_PTE_SP_END_FULL;

    if (ver == APPLE_ANE_DART_T8110) {
        pte |= (pa >> AANE_DART_T8110_PADDR_SHIFT) & AANE_DART_T8110_PADDR_MASK;
        if ((prot & AANE_DART_PROT_WRITE) == 0u) {
            pte |= AANE_DART_T8110_NO_WRITE;
        }
        if ((prot & AANE_DART_PROT_READ) == 0u) {
            pte |= AANE_DART_T8110_NO_READ;
        }
        return pte;
    }

    pte |= (pa & AANE_DART_T8020_PADDR_MASK) | AANE_DART_T8020_PTE_DIS_SP;
    if ((prot & AANE_DART_PROT_WRITE) == 0u) {
        pte |= AANE_DART_T8020_NO_WRITE;
    }
    if ((prot & AANE_DART_PROT_READ) == 0u) {
        pte |= AANE_DART_T8020_NO_READ;
    }
    return pte;
}

uint64_t apple_ane_dart_decode_l2(apple_ane_dart_ver_t ver, uint64_t l2_entry)
{
    if ((l2_entry & AANE_DART_PTE_VALID) == 0ULL) {
        return 0ULL;
    }
    if (ver == APPLE_ANE_DART_T8110) {
        return (l2_entry & AANE_DART_T8110_PADDR_MASK) << AANE_DART_T8110_PADDR_SHIFT;
    }
    return l2_entry & AANE_DART_T8020_PADDR_MASK;
}

/* Iterate over all mapped ANE DART instances (LLT required; BRD & BWR optional) */
static uint32_t aane_dart_collect_banks(uint32_t bars_mapped_mask, uint32_t banks_out[3])
{
    uint32_t count = 0u;
    if ((bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT)) != 0u) {
        banks_out[count++] = APPLE_ANE_BANK_DART_LLT;
    }
    if ((bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BRD)) != 0u) {
        banks_out[count++] = APPLE_ANE_BANK_DART_BRD;
    }
    if ((bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BWR)) != 0u) {
        banks_out[count++] = APPLE_ANE_BANK_DART_BWR;
    }
    return count;
}

static apple_ane_status_t aane_dart_flush_bank(const apple_ane_dart_t *dart,
                                               uint32_t bank,
                                               uint32_t sid)
{
    if (dart->version == APPLE_ANE_DART_T8110) {
        uint32_t cmd = AANE_DART_T8110_TLB_FLUSH_SID | (sid & AANE_DART_T8110_TLB_SID_MASK);
        aane_w32(&dart->mmio, bank, AANE_DART_T8110_TLB_CMD, cmd);
        for (uint32_t iter = 0u; iter < AANE_DART_TLB_POLL_MAX; ++iter) {
            uint32_t st = aane_r32(&dart->mmio, bank, AANE_DART_T8110_TLB_CMD);
            if (st == 0xFFFFFFFFu) {
                return APPLE_ANE_ERR_HW_FAULT;
            }
            if ((st & AANE_DART_T8110_TLB_BUSY) == 0u) {
                return APPLE_ANE_OK;
            }
            aane_udelay(&dart->mmio, 1u);
        }
        return APPLE_ANE_ERR_TIMEOUT;
    }

    aane_w32(&dart->mmio, bank, AANE_DART_T8020_STREAM_SELECT, (1u << (sid & 31u)));
    aane_w32(&dart->mmio, bank, AANE_DART_T8020_STREAM_CMD, AANE_DART_T8020_CMD_INVALIDATE);
    for (uint32_t iter = 0u; iter < AANE_DART_TLB_POLL_MAX; ++iter) {
        uint32_t st = aane_r32(&dart->mmio, bank, AANE_DART_T8020_STREAM_CMD);
        if (st == 0xFFFFFFFFu) {
            return APPLE_ANE_ERR_HW_FAULT;
        }
        if ((st & AANE_DART_T8020_CMD_BUSY) == 0u) {
            return APPLE_ANE_OK;
        }
        aane_udelay(&dart->mmio, 1u);
    }
    return APPLE_ANE_ERR_TIMEOUT;
}

static bool aane_dart_iova_to_indices(const apple_ane_dart_t *dart,
                                      uint64_t iova,
                                      uint32_t *l0_out,
                                      uint32_t *l1_out,
                                      uint32_t *l2_out)
{
    uint64_t rel;

    if (dart == NULL || iova < dart->vm_base) {
        return false;
    }
    rel = iova - dart->vm_base;
    if (rel >= AANE_DART_L1_SPAN_BYTES) {
        return false;
    }
    *l0_out = (uint32_t)((iova >> AANE_DART_L0_SHIFT) & AANE_DART_INDEX_MASK);
    *l1_out = (uint32_t)((rel >> AANE_DART_L1_SHIFT) & AANE_DART_INDEX_MASK);
    *l2_out = (uint32_t)((rel >> AANE_DART_L2_SHIFT) & AANE_DART_INDEX_MASK);
    return true;
}

static apple_ane_status_t aane_dart_program_sid_on_bank(const apple_ane_dart_t *dart,
                                                        uint32_t bank,
                                                        uint32_t sid)
{
    uint64_t root_pa = dart->four_level ? dart->l0_pa : dart->l1_pa;
    uint32_t ttbr = apple_ane_dart_encode_ttbr(dart->version, root_pa);

    if (dart->version == APPLE_ANE_DART_T8110) {
        uint32_t en_off = AANE_DART_T8110_ENABLE_STREAMS + (4u * (sid >> 5u));
        uint32_t tcr = AANE_DART_T8110_TCR_XLAT_EN |
                       (dart->four_level ? AANE_DART_T8110_TCR_FOUR_LEVEL : 0u);
        aane_w32(&dart->mmio, bank, en_off, 1u << (sid & 31u));
        if (!dart->locked) {
            aane_w32(&dart->mmio, bank, AANE_DART_T8110_TTBR_BASE + (4u * sid), ttbr);
            aane_w32(&dart->mmio, bank, AANE_DART_T8110_TCR_BASE + (4u * sid), tcr);
        }
        return APPLE_ANE_OK;
    }

    {
        uint32_t enabled = aane_r32(&dart->mmio, bank, AANE_DART_T8020_ENABLE_STREAMS);
        aane_w32(&dart->mmio, bank, AANE_DART_T8020_ENABLE_STREAMS, enabled | (1u << (sid & 31u)));
        if (!dart->locked) {
            uint32_t ttbr_off = AANE_DART_T8020_TTBR_BASE + (AANE_DART_T8020_TTBR_STRIDE * sid);
            aane_w32(&dart->mmio, bank, ttbr_off, ttbr);
            aane_w32(&dart->mmio, bank, AANE_DART_T8020_TCR_BASE + (4u * sid),
                     AANE_DART_T8020_TCR_XLAT_EN);
        }
    }
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_dart_init(apple_ane_dart_t *dart,
                                       const apple_ane_dart_desc_t *desc,
                                       const apple_ane_mmio_ops_t *mmio,
                                       uint32_t bars_mapped_mask,
                                       const apple_ane_dart_pt_pool_t *pool)
{
    uint32_t p1, p2, p3, p4;
    uint32_t pa_bits;
    uint32_t va_bits;
    uint32_t root_pa_bits;
    uint32_t sids;
    bool needs_four_level;
    uint64_t vm_start;
    uint64_t vm_end;
    uint64_t max_pool_bytes;

    if (dart == NULL || desc == NULL || mmio == NULL || pool == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if ((bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT)) == 0u) {
        return APPLE_ANE_ERR_HW_GATED;
    }
    if (pool->l1_va == NULL || pool->l2_count == 0u || pool->l2_count > AANE_DART_MAX_L2_TABLES) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if ((pool->l1_pa & AANE_DART_PAGE_MASK) != 0ULL) {
        return APPLE_ANE_ERR_MISALIGNED;
    }
    if (pool->l0_va != NULL && (pool->l0_pa & AANE_DART_PAGE_MASK) != 0ULL) {
        return APPLE_ANE_ERR_MISALIGNED;
    }
    for (uint32_t i = 0u; i < pool->l2_count; ++i) {
        if (pool->l2_va[i] == NULL || (pool->l2_pa[i] & AANE_DART_PAGE_MASK) != 0ULL) {
            return APPLE_ANE_ERR_MISALIGNED;
        }
    }

    /* Validate DARTLLT hardware signature before programming */
    p1 = aane_r32(mmio, APPLE_ANE_BANK_DART_LLT, AANE_DART_PARAMS1);
    p2 = aane_r32(mmio, APPLE_ANE_BANK_DART_LLT, AANE_DART_PARAMS2);
    p3 = (desc->version == APPLE_ANE_DART_T8110)
             ? aane_r32(mmio, APPLE_ANE_BANK_DART_LLT, AANE_DART_T8110_PARAMS3)
             : 0u;
    p4 = (desc->version == APPLE_ANE_DART_T8110)
             ? aane_r32(mmio, APPLE_ANE_BANK_DART_LLT, AANE_DART_T8110_PARAMS4)
             : desc->sid_count;

    if (!apple_ane_dart_validate_signature(desc->version, p1, p2, p3, p4)) {
        return APPLE_ANE_ERR_HW_FAULT;
    }

    pa_bits = (desc->version == APPLE_ANE_DART_T8110)
                  ? ((p3 >> AANE_DART_T8110_P3_PA_SHIFT) & AANE_DART_T8110_P3_PA_MASK)
                  : 36u;
    va_bits = (desc->version == APPLE_ANE_DART_T8110)
                  ? ((p3 >> AANE_DART_T8110_P3_VA_SHIFT) & AANE_DART_T8110_P3_VA_MASK)
                  : 36u;
    sids = (desc->version == APPLE_ANE_DART_T8110)
               ? (p4 & AANE_DART_T8110_P4_SIDS_MASK)
               : desc->sid_count;
    if (sids > 32u && desc->version == APPLE_ANE_DART_T8020) {
        sids = 32u;
    }
    if (desc->has_bypass && desc->bypass_sid >= sids) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }

    needs_four_level = (desc->vm_base >= AANE_DART_L1_SPAN_BYTES) ||
                       (desc->vm_size != 0ULL &&
                        desc->vm_base <= (UINT64_MAX - desc->vm_size) &&
                        (desc->vm_base + desc->vm_size) > AANE_DART_L1_SPAN_BYTES);
    if (needs_four_level) {
        /*
         * 1 TiB / >=64 GiB IOVA window (M4 T8132/T6040/T6041, M2 Pro/Max) MUST
         * use 3-level T8110 translation with a caller-supplied L0 table. Fail
         * closed rather than silently falling back to 2-level (36-bit) mode
         * that cannot reach 0x10000000000.
         */
        if (desc->version != APPLE_ANE_DART_T8110) {
            return APPLE_ANE_ERR_UNSUPPORTED;
        }
        if (va_bits <= 36u || desc->vm_base >= (1ULL << va_bits)) {
            return APPLE_ANE_ERR_OUT_OF_RANGE;
        }
        if (pool->l0_va == NULL || pool->l0_pa == 0ULL) {
            return APPLE_ANE_ERR_INVALID_ARG;
        }
    }

    root_pa_bits = (desc->version == APPLE_ANE_DART_T8110 &&
                    pa_bits > AANE_DART_T8110_TTBR_MAX_PA_BITS)
                       ? AANE_DART_T8110_TTBR_MAX_PA_BITS
                       : pa_bits;
    if (!aane_pa_valid(pool->l1_pa, needs_four_level ? pa_bits : root_pa_bits)) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (pool->l0_va != NULL && !aane_pa_valid(pool->l0_pa, root_pa_bits)) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    for (uint32_t i = 0u; i < pool->l2_count; ++i) {
        if (!aane_pa_valid(pool->l2_pa[i], pa_bits)) {
            return APPLE_ANE_ERR_OUT_OF_RANGE;
        }
    }

    aane_zero_bytes(dart, sizeof(*dart));
    dart->mmio             = *mmio;
    dart->version          = desc->version;
    dart->bars_mapped_mask = bars_mapped_mask;
    dart->sid_count        = sids;
    dart->has_bypass       = desc->has_bypass;
    dart->bypass_sid       = desc->bypass_sid;
    dart->pa_bits          = pa_bits;
    dart->va_bits          = va_bits;
    dart->l1_va            = pool->l1_va;
    dart->l1_pa            = pool->l1_pa;
    dart->l2_pool_size     = pool->l2_count;
    dart->vm_base          = desc->vm_base & AANE_DART_VM_BASE_MASK;
    dart->l0_index         = (uint32_t)((dart->vm_base >> AANE_DART_L0_SHIFT) & AANE_DART_INDEX_MASK);
    dart->four_level       = needs_four_level;

    /* Zero L0 (if 3-level >=64 GiB), L1, & all L2 tables cleanly */
    if (dart->four_level) {
        dart->l0_va = pool->l0_va;
        dart->l0_pa = pool->l0_pa;
        aane_zero_bytes(dart->l0_va, (size_t)AANE_DART_ENTRIES_PER_TABLE * sizeof(uint64_t));
        dart->l0_va[dart->l0_index] = apple_ane_dart_encode_l1(dart->version, dart->l1_pa);
    }
    aane_zero_bytes(dart->l1_va, (size_t)AANE_DART_ENTRIES_PER_TABLE * sizeof(uint64_t));
    for (uint32_t i = 0u; i < pool->l2_count; ++i) {
        aane_zero_bytes(pool->l2_va[i], (size_t)AANE_DART_ENTRIES_PER_TABLE * sizeof(uint64_t));
        dart->l2_slots[i].bound        = false;
        dart->l2_slots[i].l1_index     = 0u;
        dart->l2_slots[i].mapped_pages = 0u;
        dart->l2_slots[i].va           = pool->l2_va[i];
        dart->l2_slots[i].pa           = pool->l2_pa[i];
    }

    /* Check hardware TTBR/TCR lock status */
    if (desc->version == APPLE_ANE_DART_T8110) {
        uint32_t prot_reg = aane_r32(mmio, APPLE_ANE_BANK_DART_LLT, AANE_DART_T8110_PROTECT);
        dart->locked = ((prot_reg & AANE_DART_T8110_PROTECT_TTBR) != 0u);
    } else {
        uint32_t cfg_reg = aane_r32(mmio, APPLE_ANE_BANK_DART_LLT, AANE_DART_T8020_CONFIG);
        dart->locked = ((cfg_reg & AANE_DART_T8020_CONFIG_LOCK) != 0u);
    }

    /*
     * Compute dynamic tensor IOVA window:
     * Reserve the first 16 MiB of `vm_base` (when vm_size allows) so iBoot's
     * pre-loaded `__TEXT;__DATA` ANE firmware segments are never overlapped.
     */
    vm_start = (desc->vm_base != 0ULL) ? desc->vm_base : (uint64_t)AANE_DART_PAGE_SIZE;
    if (desc->vm_size > (AANE_DART_FW_RESERVE_BYTES + AANE_DART_L2_SPAN_BYTES)) {
        vm_start += AANE_DART_FW_RESERVE_BYTES;
    }
    vm_start = aane_align_up_u64(vm_start, AANE_DART_PAGE_SIZE);

    max_pool_bytes = (uint64_t)pool->l2_count * AANE_DART_L2_SPAN_BYTES;
    vm_end = vm_start + max_pool_bytes;
    {
        uint64_t l1_win_end = dart->vm_base + AANE_DART_L1_SPAN_BYTES;
        if (l1_win_end > dart->vm_base && l1_win_end > vm_start && l1_win_end < vm_end) {
            vm_end = l1_win_end;
        }
    }
    if (desc->vm_size != 0ULL) {
        uint64_t desc_end = desc->vm_base + desc->vm_size;
        if (desc_end >= desc->vm_base && desc_end > vm_start && desc_end < vm_end) {
            vm_end = desc_end & ~AANE_DART_PAGE_MASK;
        }
    }
    if (va_bits < 64u) {
        uint64_t va_limit = 1ULL << va_bits;
        if (va_limit < vm_end) {
            vm_end = va_limit;
        }
    }
    if (vm_end <= vm_start) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }

    dart->iova_base        = vm_start;
    dart->iova_limit       = vm_end;
    dart->next_iova_cursor = vm_start;
    dart->initialized      = true;

    /* Program all active SIDs described by the SoC ADT */
    for (uint32_t i = 0u; i < desc->active_sid_count && i < APPLE_ANE_MAX_DART_SIDS; ++i) {
        apple_ane_status_t st = apple_ane_dart_enable_sid(dart, desc->active_sids[i]);
        if (st != APPLE_ANE_OK) {
            dart->initialized = false;
            return st;
        }
    }

    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_dart_enable_sid(apple_ane_dart_t *dart, uint32_t sid)
{
    uint32_t banks[3];
    uint32_t bcount;
    apple_ane_status_t st;

    if (dart == NULL || !dart->initialized || sid >= dart->sid_count ||
        (dart->has_bypass && sid == dart->bypass_sid)) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    bcount = aane_dart_collect_banks(dart->bars_mapped_mask, banks);
    if (bcount == 0u) {
        return APPLE_ANE_ERR_HW_GATED;
    }

    for (uint32_t b = 0u; b < bcount; ++b) {
        st = aane_dart_program_sid_on_bank(dart, banks[b], sid);
        if (st != APPLE_ANE_OK) {
            return st;
        }
    }
    if (sid < 32u) {
        dart->enabled_sid_mask |= (1u << sid);
    }
    return apple_ane_dart_flush_tlb(dart, sid);
}

apple_ane_status_t apple_ane_dart_restore_hw(apple_ane_dart_t *dart)
{
    if (dart == NULL || !dart->initialized) {
        return APPLE_ANE_ERR_STATE;
    }
    for (uint32_t sid = 0u; sid < 32u && sid < dart->sid_count; ++sid) {
        if ((dart->enabled_sid_mask & (1u << sid)) != 0u) {
            apple_ane_status_t st = apple_ane_dart_enable_sid(dart, sid);
            if (st != APPLE_ANE_OK) {
                return st;
            }
        }
    }
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_dart_flush_tlb(apple_ane_dart_t *dart, uint32_t sid)
{
    uint32_t banks[3];
    uint32_t bcount;

    if (dart == NULL || !dart->initialized || sid >= dart->sid_count ||
        (dart->has_bypass && sid == dart->bypass_sid)) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    bcount = aane_dart_collect_banks(dart->bars_mapped_mask, banks);
    if (bcount == 0u) {
        return APPLE_ANE_ERR_HW_GATED;
    }

    for (uint32_t b = 0u; b < bcount; ++b) {
        apple_ane_status_t st = aane_dart_flush_bank(dart, banks[b], sid);
        if (st != APPLE_ANE_OK) {
            return st;
        }
    }
    dart->tlb_flushes++;
    return APPLE_ANE_OK;
}

static apple_ane_dart_l2_slot_t *aane_dart_get_or_alloc_l2(apple_ane_dart_t *dart,
                                                           uint32_t l1_idx,
                                                           bool create)
{
    for (uint32_t i = 0u; i < dart->l2_pool_size; ++i) {
        if (dart->l2_slots[i].bound && dart->l2_slots[i].l1_index == l1_idx) {
            return &dart->l2_slots[i];
        }
    }
    if (!create) {
        return NULL;
    }
    for (uint32_t i = 0u; i < dart->l2_pool_size; ++i) {
        if (!dart->l2_slots[i].bound) {
            apple_ane_dart_l2_slot_t *slot = &dart->l2_slots[i];
            aane_zero_bytes(slot->va, (size_t)AANE_DART_ENTRIES_PER_TABLE * sizeof(uint64_t));
            slot->bound        = true;
            slot->l1_index     = l1_idx;
            slot->mapped_pages = 0u;
            dart->l1_va[l1_idx] = apple_ane_dart_encode_l1(dart->version, slot->pa);
            return slot;
        }
    }
    return NULL;
}

static bool aane_dart_range_overlaps(const apple_ane_dart_t *dart,
                                     uint64_t start,
                                     uint64_t size)
{
    uint64_t end = start + size;
    if (end < start) {
        return true;
    }
    for (uint32_t i = 0u; i < AANE_DART_MAX_MAPPINGS; ++i) {
        if (!dart->mappings[i].in_use) {
            continue;
        }
        uint64_t m_start = dart->mappings[i].iova;
        uint64_t m_end   = m_start + dart->mappings[i].size;
        if (start < m_end && m_start < end) {
            return true;
        }
    }
    return false;
}

static bool aane_dart_alloc_iova(apple_ane_dart_t *dart, uint64_t size, uint64_t *iova_out)
{
    uint64_t cand = dart->next_iova_cursor;
    uint32_t pass;

    if (size == 0ULL || size > (dart->iova_limit - dart->iova_base)) {
        return false;
    }

    for (pass = 0u; pass < 2u; ++pass) {
        while (cand <= (dart->iova_limit - size)) {
            if (!aane_dart_range_overlaps(dart, cand, size)) {
                *iova_out = cand;
                dart->next_iova_cursor = (cand + size < dart->iova_limit)
                                             ? (cand + size)
                                             : dart->iova_base;
                return true;
            }
            /* Skip past the conflicting mapping to avoid O(N^2) page stepping */
            uint64_t next_cand = cand + AANE_DART_PAGE_SIZE;
            for (uint32_t i = 0u; i < AANE_DART_MAX_MAPPINGS; ++i) {
                if (!dart->mappings[i].in_use) {
                    continue;
                }
                uint64_t m_start = dart->mappings[i].iova;
                uint64_t m_end   = m_start + dart->mappings[i].size;
                if (cand < m_end && m_start < (cand + size) && m_end > next_cand) {
                    next_cand = m_end;
                }
            }
            cand = next_cand;
        }
        cand = dart->iova_base;
    }
    return false;
}

static void aane_dart_clear_pages(apple_ane_dart_t *dart, uint64_t iova, uint32_t page_count)
{
    for (uint32_t p = 0u; p < page_count; ++p) {
        uint64_t cur = iova + ((uint64_t)p << AANE_DART_PAGE_SHIFT);
        uint32_t l0_idx = 0u;
        uint32_t l1_idx = 0u;
        uint32_t l2_idx = 0u;
        apple_ane_dart_l2_slot_t *slot;
        if (!aane_dart_iova_to_indices(dart, cur, &l0_idx, &l1_idx, &l2_idx)) {
            continue;
        }
        (void)l0_idx;
        slot = aane_dart_get_or_alloc_l2(dart, l1_idx, false);
        if (slot != NULL && (slot->va[l2_idx] & AANE_DART_PTE_VALID) != 0ULL) {
            slot->va[l2_idx] = 0ULL;
            if (slot->mapped_pages > 0u) {
                slot->mapped_pages--;
            }
            if (slot->mapped_pages == 0u) {
                dart->l1_va[l1_idx] = 0ULL;
                slot->bound = false;
            }
        }
    }
}

static apple_ane_status_t aane_dart_map_internal(apple_ane_dart_t *dart,
                                                 uint32_t sid,
                                                 const uint64_t *page_pas,
                                                 uint64_t contig_pa,
                                                 uint32_t page_count,
                                                 uint32_t prot,
                                                 uint64_t *iova_out)
{
    uint64_t size;
    uint64_t iova = 0ULL;
    uint32_t slot_idx = AANE_DART_MAX_MAPPINGS;
    apple_ane_status_t st;

    if (dart == NULL || !dart->initialized || iova_out == NULL || page_count == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (sid >= dart->sid_count || (prot & AANE_DART_PROT_RW) == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (sid < 32u && (dart->enabled_sid_mask & (1u << sid)) == 0u) {
        return APPLE_ANE_ERR_STATE;
    }
    if ((uint64_t)page_count > ((uint64_t)dart->l2_pool_size * AANE_DART_ENTRIES_PER_TABLE)) {
        return APPLE_ANE_ERR_NO_MEMORY;
    }

    size = (uint64_t)page_count << AANE_DART_PAGE_SHIFT;

    /* Validate every physical page BEFORE mutating any L1/L2 page-table entry */
    for (uint32_t p = 0u; p < page_count; ++p) {
        uint64_t pa = (page_pas != NULL)
                          ? page_pas[p]
                          : (contig_pa + ((uint64_t)p << AANE_DART_PAGE_SHIFT));
        if (!aane_pa_valid(pa, dart->pa_bits)) {
            return ((pa & AANE_DART_PAGE_MASK) != 0ULL)
                       ? APPLE_ANE_ERR_MISALIGNED
                       : APPLE_ANE_ERR_OUT_OF_RANGE;
        }
    }

    for (uint32_t i = 0u; i < AANE_DART_MAX_MAPPINGS; ++i) {
        if (!dart->mappings[i].in_use) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == AANE_DART_MAX_MAPPINGS) {
        return APPLE_ANE_ERR_NO_MEMORY;
    }

    if (!aane_dart_alloc_iova(dart, size, &iova)) {
        return APPLE_ANE_ERR_NO_MEMORY;
    }

    /* Populate 2-level (L1 -> L2) or 3-level (L0 -> L1 -> L2) page-table entries */
    for (uint32_t p = 0u; p < page_count; ++p) {
        uint64_t cur = iova + ((uint64_t)p << AANE_DART_PAGE_SHIFT);
        uint64_t pa = (page_pas != NULL)
                          ? page_pas[p]
                          : (contig_pa + ((uint64_t)p << AANE_DART_PAGE_SHIFT));
        uint32_t l0_idx = 0u;
        uint32_t l1_idx = 0u;
        uint32_t l2_idx = 0u;
        apple_ane_dart_l2_slot_t *l2;
        if (!aane_dart_iova_to_indices(dart, cur, &l0_idx, &l1_idx, &l2_idx)) {
            aane_dart_clear_pages(dart, iova, p);
            return APPLE_ANE_ERR_OUT_OF_RANGE;
        }
        (void)l0_idx;
        l2 = aane_dart_get_or_alloc_l2(dart, l1_idx, true);
        if (l2 == NULL) {
            aane_dart_clear_pages(dart, iova, p);
            return APPLE_ANE_ERR_NO_MEMORY;
        }
        l2->va[l2_idx] = apple_ane_dart_encode_l2(dart->version, pa, prot);
        l2->mapped_pages++;
    }

    st = apple_ane_dart_flush_tlb(dart, sid);
    if (st != APPLE_ANE_OK) {
        aane_dart_clear_pages(dart, iova, page_count);
        return st;
    }

    dart->mappings[slot_idx].in_use     = true;
    dart->mappings[slot_idx].sid        = sid;
    dart->mappings[slot_idx].iova       = iova;
    dart->mappings[slot_idx].pa_first   = (page_pas != NULL) ? page_pas[0] : contig_pa;
    dart->mappings[slot_idx].size       = size;
    dart->mappings[slot_idx].page_count = page_count;
    dart->mappings[slot_idx].prot       = prot;
    dart->mappings[slot_idx].contiguous = (page_pas == NULL);
    dart->active_mappings++;
    dart->mapped_bytes += size;

    *iova_out = iova;
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_dart_map(apple_ane_dart_t *dart,
                                      uint32_t sid,
                                      uint64_t pa,
                                      uint64_t size,
                                      uint32_t prot,
                                      uint64_t *iova_out)
{
    uint64_t aligned_size;
    uint32_t page_count;

    if (size == 0ULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if ((pa & AANE_DART_PAGE_MASK) != 0ULL) {
        return APPLE_ANE_ERR_MISALIGNED;
    }
    aligned_size = aane_align_up_u64(size, AANE_DART_PAGE_SIZE);
    if (aligned_size == 0ULL || (aligned_size >> AANE_DART_PAGE_SHIFT) > 0xFFFFFFFFULL) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    page_count = (uint32_t)(aligned_size >> AANE_DART_PAGE_SHIFT);
    return aane_dart_map_internal(dart, sid, NULL, pa, page_count, prot, iova_out);
}

apple_ane_status_t apple_ane_dart_map_sg(apple_ane_dart_t *dart,
                                         uint32_t sid,
                                         const uint64_t *page_pas,
                                         uint32_t page_count,
                                         uint32_t prot,
                                         uint64_t *iova_out)
{
    if (page_pas == NULL || page_count == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    return aane_dart_map_internal(dart, sid, page_pas, 0ULL, page_count, prot, iova_out);
}

apple_ane_status_t apple_ane_dart_unmap(apple_ane_dart_t *dart, uint64_t iova)
{
    if (dart == NULL || !dart->initialized) {
        return APPLE_ANE_ERR_STATE;
    }
    for (uint32_t i = 0u; i < AANE_DART_MAX_MAPPINGS; ++i) {
        if (dart->mappings[i].in_use && dart->mappings[i].iova == iova) {
            uint32_t sid = dart->mappings[i].sid;
            uint32_t pages = dart->mappings[i].page_count;
            uint64_t size = dart->mappings[i].size;

            aane_dart_clear_pages(dart, iova, pages);
            dart->mappings[i].in_use = false;
            if (dart->active_mappings > 0u) {
                dart->active_mappings--;
            }
            if (dart->mapped_bytes >= size) {
                dart->mapped_bytes -= size;
            }
            return apple_ane_dart_flush_tlb(dart, sid);
        }
    }
    return APPLE_ANE_ERR_INVALID_HANDLE;
}

apple_ane_status_t apple_ane_dart_translate(const apple_ane_dart_t *dart,
                                            uint32_t sid,
                                            uint64_t iova,
                                            uint64_t *pa_out)
{
    uint32_t l0_idx = 0u;
    uint32_t l1_idx = 0u;
    uint32_t l2_idx = 0u;
    uint64_t l1_entry;
    uint64_t l2_pa;
    uint64_t l2_entry;
    uint64_t page_pa;
    const apple_ane_dart_l2_slot_t *l2_slot = NULL;

    if (dart == NULL || !dart->initialized || pa_out == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (sid >= dart->sid_count || (sid < 32u && (dart->enabled_sid_mask & (1u << sid)) == 0u)) {
        return APPLE_ANE_ERR_STATE;
    }
    if (iova < dart->iova_base || iova >= dart->iova_limit) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }

    /* Authentic 2-level (L1->L2) or 3-level (L0->L1->L2 for >=64 GiB M4) walk */
    if (!aane_dart_iova_to_indices(dart, iova, &l0_idx, &l1_idx, &l2_idx)) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (dart->four_level) {
        uint64_t l0_entry = dart->l0_va[l0_idx];
        uint64_t l1_pa_walk = apple_ane_dart_decode_l1(dart->version, l0_entry);
        if (l1_pa_walk == 0ULL || l1_pa_walk != dart->l1_pa) {
            return APPLE_ANE_ERR_OUT_OF_RANGE;
        }
    }

    l1_entry = dart->l1_va[l1_idx];
    l2_pa = apple_ane_dart_decode_l1(dart->version, l1_entry);
    if (l2_pa == 0ULL) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }

    for (uint32_t i = 0u; i < dart->l2_pool_size; ++i) {
        if (dart->l2_slots[i].bound && dart->l2_slots[i].pa == l2_pa) {
            l2_slot = &dart->l2_slots[i];
            break;
        }
    }
    if (l2_slot == NULL) {
        return APPLE_ANE_ERR_DART_FAULT;
    }

    l2_entry = l2_slot->va[l2_idx];
    page_pa = apple_ane_dart_decode_l2(dart->version, l2_entry);
    if (page_pa == 0ULL) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }

    *pa_out = page_pa | (iova & AANE_DART_PAGE_MASK);
    return APPLE_ANE_OK;
}

bool apple_ane_dart_check_fault(apple_ane_dart_t *dart)
{
    uint32_t banks[3];
    uint32_t bcount;
    bool faulted = false;

    if (dart == NULL || !dart->initialized) {
        return false;
    }
    bcount = aane_dart_collect_banks(dart->bars_mapped_mask, banks);
    for (uint32_t b = 0u; b < bcount; ++b) {
        uint32_t err_off = (dart->version == APPLE_ANE_DART_T8110)
                               ? AANE_DART_T8110_ERROR
                               : AANE_DART_T8020_ERROR;
        uint32_t lo_off  = (dart->version == APPLE_ANE_DART_T8110)
                               ? AANE_DART_T8110_ERROR_ADDR_LO
                               : AANE_DART_T8020_ERROR_ADDR_LO;
        uint32_t hi_off  = (dart->version == APPLE_ANE_DART_T8110)
                               ? AANE_DART_T8110_ERROR_ADDR_HI
                               : AANE_DART_T8020_ERROR_ADDR_HI;
        uint32_t flag    = (dart->version == APPLE_ANE_DART_T8110)
                               ? AANE_DART_T8110_ERROR_FLAG
                               : AANE_DART_T8020_ERROR_FLAG;
        uint32_t err = aane_r32(&dart->mmio, banks[b], err_off);
        if (err != 0xFFFFFFFFu && (err & flag) != 0u) {
            uint32_t lo = aane_r32(&dart->mmio, banks[b], lo_off);
            uint32_t hi = aane_r32(&dart->mmio, banks[b], hi_off);
            dart->fault_count++;
            dart->last_fault_status = err;
            dart->last_fault_iova   = (uint64_t)lo | ((uint64_t)hi << 32u);
            /* Write-1-to-clear latched DART error flag */
            aane_w32(&dart->mmio, banks[b], err_off, err);
            faulted = true;
        }
    }
    return faulted;
}

/* ==========================================================================
 * 2. Safe Staged Bring-Up State Machine & D0 <-> D3 Idle Gating
 * ========================================================================== */

static apple_ane_status_t aane_rtkit_mbox_exchange(apple_ane_hw_t *hw,
                                                  uint8_t ep,
                                                  uint8_t msg_op,
                                                  uint64_t payload,
                                                  uint8_t expected_reply_op,
                                                  uint64_t *reply_payload_out)
{
    uint32_t tx_lo = (uint32_t)(payload & 0xFFFFFFFFULL);
    uint32_t tx_hi = (((uint32_t)ep) & 0xFFu) |
                     (((uint32_t)((payload >> 32u) & 0xFFULL)) << 8u) |
                     ((((uint32_t)msg_op) & 0xFFu) << 16u) |
                     ANE_RTKIT_TX_SEND_BIT;

    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_RTKIT_TX_MSG0, tx_lo);
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_RTKIT_TX_MSG1, tx_hi);

    for (uint32_t iter = 0u; iter < ANE_RTKIT_POLL_MAX; ++iter) {
        uint32_t st = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_RTKIT_STATUS);
        if (st == 0xFFFFFFFFu) {
            return APPLE_ANE_ERR_HW_FAULT;
        }
        if ((st & ANE_RTKIT_STAT_RX_READY) != 0u) {
            uint32_t rx0 = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_RTKIT_RX_MSG0);
            uint32_t rx1 = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_RTKIT_RX_MSG1);
            uint8_t  rx_ep = (uint8_t)(rx1 & 0xFFu);
            uint8_t  rx_op = (uint8_t)((rx1 >> 16u) & 0xFFu);
            uint64_t rx_pay = (uint64_t)rx0 | (((uint64_t)((rx1 >> 8u) & 0xFFu)) << 32u);

            if (rx_ep == ANE_RTKIT_EP_CRASHLOG || rx_op == ANE_RTKIT_MSG_CRASH) {
                return APPLE_ANE_ERR_HW_FAULT;
            }
            if (rx_ep == ep && rx_op == expected_reply_op) {
                if (reply_payload_out != NULL) {
                    *reply_payload_out = rx_pay;
                }
                return APPLE_ANE_OK;
            }
            return APPLE_ANE_ERR_STATE;
        }
        aane_udelay(&hw->mmio, 1u);
    }
    return APPLE_ANE_ERR_TIMEOUT;
}

apple_ane_status_t apple_ane_rtkit_boot(apple_ane_hw_t *hw, uint64_t now_ms)
{
    uint32_t tm_info;
    uint32_t tm_status;
    uint32_t rtk_stat;

    if (hw == NULL || hw->soc == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (hw->state == APPLE_ANE_STATE_STUB_ACPI || hw->state == APPLE_ANE_STATE_HW_GATED) {
        return APPLE_ANE_ERR_HW_GATED;
    }
    if (hw->state == APPLE_ANE_STATE_FAULTED) {
        return APPLE_ANE_ERR_HW_FAULT;
    }
    if (hw->state == APPLE_ANE_STATE_UNINIT) {
        return APPLE_ANE_ERR_STATE;
    }
    if ((hw->bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)) == 0u) {
        return APPLE_ANE_ERR_HW_GATED;
    }

    aane_zero_bytes(&hw->rtkit, sizeof(hw->rtkit));

    /* Probe TM_INFO & TM_STATUS first; reject 0xFFFFFFFF bus sentinel or fault */
    tm_info = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_INFO);
    tm_status = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_STATUS);
    if (tm_info == 0xFFFFFFFFu || tm_status == 0xFFFFFFFFu ||
        (tm_status & ANE_TM_STATUS_FAULT) != 0u) {
        hw->rtkit.mode = APPLE_ANE_RTKIT_FAULT;
        return APPLE_ANE_ERR_HW_FAULT;
    }
    hw->hw_tm_info = tm_info;
    hw->rtkit.fw_status = tm_status;

    rtk_stat = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_RTKIT_STATUS);
    if (rtk_stat == 0xFFFFFFFFu) {
        hw->rtkit.mode = APPLE_ANE_RTKIT_FAULT;
        return APPLE_ANE_ERR_HW_FAULT;
    }

    if ((rtk_stat & ANE_RTKIT_STAT_MAILBOX_PRESENT) != 0u) {
        uint64_t ack_pay = 0ULL;
        apple_ane_status_t st;

        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_RTKIT_CTRL, ANE_RTKIT_CTRL_ENABLE);

        /* Step 1: RTKit HELLO -> HELLO_ACK (negotiate protocol version 12) */
        st = aane_rtkit_mbox_exchange(hw, ANE_RTKIT_EP_MGMT, ANE_RTKIT_MSG_HELLO,
                                      ((uint64_t)ANE_RTKIT_PROTO_VER << 16u) | ANE_RTKIT_PROTO_VER,
                                      ANE_RTKIT_MSG_HELLO_ACK, &ack_pay);
        if (st != APPLE_ANE_OK) {
            hw->rtkit.mode = APPLE_ANE_RTKIT_FAULT;
            return st;
        }
        hw->rtkit.protocol_ver = (uint16_t)(ack_pay & 0xFFFFu);
        hw->rtkit.handshake_steps = 1u;

        /* Step 2: Start ANE application endpoint (0x20) */
        st = aane_rtkit_mbox_exchange(hw, ANE_RTKIT_EP_MGMT, ANE_RTKIT_MSG_EP_START,
                                      (uint64_t)ANE_RTKIT_EP_ANE_APP,
                                      ANE_RTKIT_MSG_EP_ACK, &ack_pay);
        if (st != APPLE_ANE_OK) {
            hw->rtkit.mode = APPLE_ANE_RTKIT_FAULT;
            return st;
        }
        hw->rtkit.ep_mask = (1ULL << ANE_RTKIT_EP_MGMT) | (1ULL << ANE_RTKIT_EP_ANE_APP);
        hw->rtkit.handshake_steps = 2u;

        /* Step 3: Transition RTKit power state to D0 active (0x20) */
        st = aane_rtkit_mbox_exchange(hw, ANE_RTKIT_EP_MGMT, ANE_RTKIT_MSG_PWR_STATE,
                                      0x20ULL,
                                      ANE_RTKIT_MSG_PWR_ACK, &ack_pay);
        if (st != APPLE_ANE_OK) {
            hw->rtkit.mode = APPLE_ANE_RTKIT_FAULT;
            return st;
        }
        hw->rtkit.handshake_steps = 3u;
        hw->rtkit.mode            = APPLE_ANE_RTKIT_MAILBOX_ACTIVE;
        hw->rtkit.booted          = true;
        hw->rtkit.last_boot_ms    = now_ms;
        return APPLE_ANE_OK;
    }

    if (hw->soc->preloaded_fw) {
        /*
         * M2 H14 / M4 H16 iBoot/EL2 pre-loaded `__TEXT;__DATA` path:
         * When RTKit mailbox is already bootstrapped by iBoot/EL2, verify
         * `ANE_TM_STATUS_FW_READY` before enabling TQ0..TQ7.
         */
        if ((tm_status & ANE_TM_STATUS_FW_READY) == 0u) {
            hw->rtkit.mode = APPLE_ANE_RTKIT_FAULT;
            return APPLE_ANE_ERR_STATE;
        }
        hw->rtkit.mode            = APPLE_ANE_RTKIT_PRELOADED_READY;
        hw->rtkit.booted          = true;
        hw->rtkit.protocol_ver    = ANE_RTKIT_PROTO_VER;
        hw->rtkit.ep_mask         = (1ULL << ANE_RTKIT_EP_MGMT);
        hw->rtkit.handshake_steps = 1u;
        hw->rtkit.last_boot_ms    = now_ms;
        return APPLE_ANE_OK;
    }

    /* H13 (T8103) direct host TQ submission path */
    hw->rtkit.mode            = APPLE_ANE_RTKIT_DIRECT_TM;
    hw->rtkit.booted          = true;
    hw->rtkit.handshake_steps = 1u;
    hw->rtkit.last_boot_ms    = now_ms;
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_tq_handshake(const apple_ane_hw_t *hw, uint32_t queue_id)
{
    uint32_t tm_status;
    uint32_t tq_ctrl;
    uint32_t tq_stat;

    if (hw == NULL || hw->soc == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (queue_id >= APPLE_ANE_MAX_QUEUES) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (hw->state == APPLE_ANE_STATE_STUB_ACPI || hw->state == APPLE_ANE_STATE_HW_GATED) {
        return APPLE_ANE_ERR_HW_GATED;
    }
    if (!hw->rtkit.booted || hw->state != APPLE_ANE_STATE_RUNNING) {
        return APPLE_ANE_ERR_STATE;
    }

    tm_status = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_STATUS);
    if (tm_status == 0xFFFFFFFFu || (tm_status & ANE_TM_STATUS_FAULT) != 0u) {
        return APPLE_ANE_ERR_HW_FAULT;
    }

    tq_ctrl = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(queue_id, ANE_TQ_OFF_CTRL));
    tq_stat = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(queue_id, ANE_TQ_OFF_STATUS));
    if (tq_ctrl == 0xFFFFFFFFu || tq_stat == 0xFFFFFFFFu) {
        return APPLE_ANE_ERR_HW_FAULT;
    }
    if ((tq_ctrl & ANE_TQ_CTRL_ENABLE) == 0u) {
        return APPLE_ANE_ERR_STATE;
    }
    if ((tq_stat & ANE_TQ_STATUS_FULL) != 0u) {
        return APPLE_ANE_ERR_BUSY;
    }
    return APPLE_ANE_OK;
}

static apple_ane_status_t aane_tq_init_hw(apple_ane_hw_t *hw)
{
    uint32_t info;
    uint32_t status;

    /* Probe TM_INFO first and reject unmapped 0xFFFFFFFF bus sentinel */
    info = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_INFO);
    if (info == 0xFFFFFFFFu) {
        return APPLE_ANE_ERR_HW_FAULT;
    }
    hw->hw_tm_info = info;

    /* Soft-reset Task Manager & clear stale interrupts */
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_MASK, 0u);
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_CTRL, ANE_TM_CTRL_RESET);
    aane_udelay(&hw->mmio, 10u);
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_CTRL,
             ANE_TM_CTRL_ENABLE | ANE_TM_CTRL_TQ_ENABLE);
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_CLEAR, ANE_TM_IRQ_ALL);

    /* Enable all 8 hardware QoS Task Queues (TQ0..TQ7) */
    for (uint32_t q = 0u; q < APPLE_ANE_MAX_QUEUES; ++q) {
        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE,
                 ANE_TQ_REG(q, ANE_TQ_OFF_CTRL), ANE_TQ_CTRL_RESET);
        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE,
                 ANE_TQ_REG(q, ANE_TQ_OFF_CTRL), ANE_TQ_CTRL_ENABLE);
    }

    /* Verify TM is not reporting a hard fault before unmasking IRQs */
    status = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_STATUS);
    if (status == 0xFFFFFFFFu || (status & ANE_TM_STATUS_FAULT) != 0u) {
        return APPLE_ANE_ERR_HW_FAULT;
    }

    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_MASK, ANE_TM_IRQ_ALL);
    return APPLE_ANE_OK;
}

static void aane_tq_quiesce_hw(apple_ane_hw_t *hw)
{
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_MASK, 0u);
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_CLEAR, ANE_TM_IRQ_ALL);
    for (uint32_t q = 0u; q < APPLE_ANE_MAX_QUEUES; ++q) {
        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(q, ANE_TQ_OFF_CTRL), 0u);
    }
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_CTRL, 0u);
}

apple_ane_status_t apple_ane_hw_init(apple_ane_hw_t *hw,
                                     const apple_ane_soc_profile_t *soc,
                                     const apple_ane_mmio_ops_t *mmio,
                                     const apple_ane_hw_config_t *cfg)
{
    const uint32_t req_bars = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE) |
                              APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT);

    if (hw == NULL || soc == NULL || cfg == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    aane_zero_bytes(hw, sizeof(*hw));
    hw->soc              = soc;
    hw->bars_mapped_mask = cfg->bars_mapped_mask;
    hw->el2_ane_enabled  = cfg->el2_ane_enabled;
    hw->allow_pmgr_power = cfg->allow_pmgr_power;
    hw->el2_hw_ready     = cfg->el2_hw_ready;
    hw->watchdog_ms      = (cfg->watchdog_ms != 0u) ? cfg->watchdog_ms : APPLE_ANE_WATCHDOG_TIMEOUT_MS;
    hw->idle_d3_ms       = (cfg->idle_d3_ms != 0u) ? cfg->idle_d3_ms : APPLE_ANE_IDLE_D3_TIMEOUT_MS;
    hw->next_task_tag    = 1u;
    hw->next_fence       = 1ULL;
    if (mmio != NULL) {
        hw->mmio = *mmio;
    }

    /*
     * Stub ACPI / Legacy APPL8900 fallback:
     * When ANE engine or DART-ANE BARs are absent (e.g. 0-BAR stub or legacy
     * COM0 APPL8900 node), enter STUB_ACPI cleanly with ZERO MMIO reads/writes!
     */
    if ((cfg->bars_mapped_mask & req_bars) != req_bars) {
        hw->state = APPLE_ANE_STATE_STUB_ACPI;
        return APPLE_ANE_OK;
    }

    if (mmio == NULL || mmio->read32 == NULL || mmio->write32 == NULL) {
        hw->state = APPLE_ANE_STATE_STUB_ACPI;
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    hw->state = APPLE_ANE_STATE_BARS_MAPPED;
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_hw_bringup(apple_ane_hw_t *hw,
                                        const apple_ane_dart_pt_pool_t *pt_pool,
                                        uint64_t now_ms)
{
    apple_ane_status_t st;

    if (hw == NULL || hw->soc == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (hw->state == APPLE_ANE_STATE_STUB_ACPI) {
        /* Stub mode succeeds with 0 MMIO touches; caller stays in STUB_ACPI */
        return APPLE_ANE_OK;
    }
    if (hw->state == APPLE_ANE_STATE_FAULTED) {
        return APPLE_ANE_ERR_HW_FAULT;
    }
    if (hw->state == APPLE_ANE_STATE_RUNNING) {
        return APPLE_ANE_OK;
    }
    if (hw->state != APPLE_ANE_STATE_BARS_MAPPED &&
        hw->state != APPLE_ANE_STATE_HW_GATED &&
        hw->state != APPLE_ANE_STATE_IDLE_D3) {
        return APPLE_ANE_ERR_STATE;
    }

    /*
     * STAGE 1: PMGR_CHECK (SError / Synchronous External Abort Guard!)
     * NEVER read ANE or DART-ANE BARs until BOTH:
     *   1. Wave 32 EL2 HV_WIN_FLAG_ANE gate is confirmed active, AND
     *   2. PMGR MMX + ANE_SYS (+ ANE_CPU) actual power state is verified ACTIVE (0xF).
     */
    hw->state = APPLE_ANE_STATE_PMGR_CHECK;

    if (!hw->el2_ane_enabled) {
        hw->state = APPLE_ANE_STATE_HW_GATED;
        return APPLE_ANE_ERR_HW_GATED;
    }
    if ((hw->bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) != 0u) {
        if (!apple_ane_pmgr_chain_is_active(&hw->mmio, hw->soc)) {
            if (!hw->allow_pmgr_power) {
                hw->state = APPLE_ANE_STATE_HW_GATED;
                return APPLE_ANE_ERR_HW_GATED;
            }
            st = apple_ane_pmgr_power_chain(&hw->mmio, hw->soc, true);
            if (st != APPLE_ANE_OK || !apple_ane_pmgr_chain_is_active(&hw->mmio, hw->soc)) {
                hw->state = APPLE_ANE_STATE_HW_GATED;
                return (st == APPLE_ANE_OK) ? APPLE_ANE_ERR_HW_GATED : st;
            }
        }
    } else if (!hw->el2_hw_ready) {
        /*
         * When PMGR1 is withheld from the guest (as done by EL2 `hv_win_ane_map_mmio`
         * so Windows cannot touch shared SoC PMGR1), EL2 must explicitly signal
         * `el2_hw_ready` confirming ANE & DART-ANE domains are already powered on.
         */
        hw->state = APPLE_ANE_STATE_HW_GATED;
        return APPLE_ANE_ERR_HW_GATED;
    }

    /*
     * STAGE 2: DART_READY (2-Level 16 KiB DART-T8110 / T8020 Initialization)
     */
    if (pt_pool == NULL) {
        hw->state = APPLE_ANE_STATE_HW_GATED;
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = apple_ane_dart_init(&hw->dart, &hw->soc->dart, &hw->mmio,
                             hw->bars_mapped_mask, pt_pool);
    if (st != APPLE_ANE_OK) {
        hw->state = APPLE_ANE_STATE_HW_GATED;
        return st;
    }
    hw->state = APPLE_ANE_STATE_DART_READY;

    /*
     * Live-verified M4 H16 (T8132 / T6040 / T6041, ane_type >= 0x100) safety guard:
     * Under EL2-managed PMGR (el2_hw_ready == true, PMGR BAR withheld from guest),
     * live T8132 silicon exposes ANE+0x0000 (ID=0x00000008) and DART-ANE0 (0x501800000,
     * PARAMS1=0x1e313020), whereas H13/H14 TM_INFO (+0x20000) raises a hardware
     * dfsc=0x10 Synchronous External Abort + SPTM-locked L2C SError. Stay cleanly
     * in APPLE_ANE_STATE_DART_READY (3-level DART-ANE active, zero H13/H14 TM reads).
     */
    if (hw->soc->ane_gen == APPLE_ANE_GEN_H16 && hw->el2_hw_ready &&
        (hw->bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) == 0u) {
        uint32_t h16_id = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, 0x0000u);
        if (h16_id == 0xFFFFFFFFu) {
            hw->state = APPLE_ANE_STATE_HW_GATED;
            return APPLE_ANE_ERR_HW_GATED;
        }
        hw->hw_tm_info = h16_id;
        return APPLE_ANE_OK;
    }

    /*
     * STAGE 2.5: RTKit / Preloaded Firmware Boot Handshake
     */
    st = apple_ane_rtkit_boot(hw, now_ms);
    if (st != APPLE_ANE_OK) {
        hw->state = APPLE_ANE_STATE_HW_GATED;
        return st;
    }

    /*
     * STAGE 3: TQ_READY (Task Manager & 8-Queue TQ Initialization)
     */
    st = aane_tq_init_hw(hw);
    if (st != APPLE_ANE_OK) {
        hw->state = APPLE_ANE_STATE_HW_GATED;
        return st;
    }
    hw->state = APPLE_ANE_STATE_TQ_READY;

    /*
     * STAGE 4: RUNNING (Active D0 Operational State)
     */
    hw->last_activity_ms   = now_ms;
    hw->consecutive_resets = 0u;
    hw->state              = APPLE_ANE_STATE_RUNNING;
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_hw_enter_idle_d3(apple_ane_hw_t *hw)
{
    if (hw == NULL || hw->soc == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (hw->state == APPLE_ANE_STATE_STUB_ACPI ||
        hw->state == APPLE_ANE_STATE_HW_GATED ||
        hw->state == APPLE_ANE_STATE_IDLE_D3) {
        return APPLE_ANE_OK;
    }
    if (hw->state != APPLE_ANE_STATE_RUNNING &&
        hw->state != APPLE_ANE_STATE_TQ_READY &&
        hw->state != APPLE_ANE_STATE_DART_READY) {
        return APPLE_ANE_ERR_STATE;
    }
    if (hw->in_flight > 0u) {
        return APPLE_ANE_ERR_BUSY;
    }

    /* Quiesce TQ + mask IRQs only when H13/H14 TQ is live (never touch +0x20000 on M4 DART_READY) */
    if (hw->state == APPLE_ANE_STATE_RUNNING || hw->state == APPLE_ANE_STATE_TQ_READY) {
        aane_tq_quiesce_hw(hw);
    }

    if (hw->allow_pmgr_power &&
        (hw->bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) != 0u) {
        apple_ane_status_t st = apple_ane_pmgr_power_chain(&hw->mmio, hw->soc, false);
        if (st != APPLE_ANE_OK) {
            return st;
        }
    }

    hw->d3_idle_entries++;
    hw->state = APPLE_ANE_STATE_IDLE_D3;
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_hw_exit_idle_d0(apple_ane_hw_t *hw, uint64_t now_ms)
{
    apple_ane_status_t st;

    if (hw == NULL || hw->soc == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (hw->state == APPLE_ANE_STATE_STUB_ACPI || hw->state == APPLE_ANE_STATE_HW_GATED) {
        return APPLE_ANE_OK;
    }
    if (hw->state == APPLE_ANE_STATE_RUNNING) {
        hw->last_activity_ms = now_ms;
        return APPLE_ANE_OK;
    }
    if (hw->state != APPLE_ANE_STATE_IDLE_D3) {
        return APPLE_ANE_ERR_STATE;
    }

    /* Parent-first power-on: MMX -> ANE_SYS -> ANE_CPU (when PMGR1 BAR is mapped) */
    if ((hw->bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) != 0u) {
        if (!apple_ane_pmgr_chain_is_active(&hw->mmio, hw->soc)) {
            if (!hw->allow_pmgr_power) {
                hw->state = APPLE_ANE_STATE_HW_GATED;
                return APPLE_ANE_ERR_HW_GATED;
            }
            st = apple_ane_pmgr_power_chain(&hw->mmio, hw->soc, true);
            if (st != APPLE_ANE_OK) {
                return st;
            }
        }
    } else if (!hw->el2_hw_ready) {
        hw->state = APPLE_ANE_STATE_HW_GATED;
        return APPLE_ANE_ERR_HW_GATED;
    }

    /* Restore DART-ANE TTBR/TCR + TLB flush (preserving all existing L1/L2 mappings) */
    st = apple_ane_dart_restore_hw(&hw->dart);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    /* Mirror apple_ane_hw_bringup() M4 H16 safety guard: NEVER touch H13/H14 +0x20000
     * or RTKit mailbox on EL2-managed M4 H16 wake (prevents dfsc=0x10 External Abort!). */
    if (hw->soc->ane_gen == APPLE_ANE_GEN_H16 && hw->el2_hw_ready &&
        (hw->bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) == 0u) {
        uint32_t h16_id = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, 0x0000u);
        if (h16_id == 0xFFFFFFFFu) {
            hw->state = APPLE_ANE_STATE_HW_GATED;
            return APPLE_ANE_ERR_HW_GATED;
        }
        hw->hw_tm_info       = h16_id;
        hw->last_activity_ms = now_ms;
        hw->state            = APPLE_ANE_STATE_DART_READY;
        return APPLE_ANE_OK;
    }

    /* Re-verify RTKit / preloaded firmware handshake */
    st = apple_ane_rtkit_boot(hw, now_ms);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    /* Re-enable TM & TQ0..TQ7 */
    st = aane_tq_init_hw(hw);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    hw->last_activity_ms = now_ms;
    hw->state = APPLE_ANE_STATE_RUNNING;
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_hw_maybe_idle_d3(apple_ane_hw_t *hw, uint64_t now_ms)
{
    if (hw == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (hw->state != APPLE_ANE_STATE_RUNNING || hw->in_flight > 0u) {
        return APPLE_ANE_OK;
    }
    if (now_ms >= hw->last_activity_ms && (now_ms - hw->last_activity_ms) >= hw->idle_d3_ms) {
        return apple_ane_hw_enter_idle_d3(hw);
    }
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_hw_shutdown(apple_ane_hw_t *hw)
{
    if (hw == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (hw->state == APPLE_ANE_STATE_RUNNING || hw->state == APPLE_ANE_STATE_TQ_READY) {
        /* Fail any abandoned in-flight slots during teardown */
        for (uint32_t i = 0u; i < APPLE_ANE_RING_DEPTH; ++i) {
            if (hw->ring[i].in_use) {
                hw->ring[i].in_use = false;
                hw->tasks_failed++;
            }
        }
        hw->in_flight = 0u;
        (void)apple_ane_hw_enter_idle_d3(hw);
    }
    hw->state = APPLE_ANE_STATE_UNINIT;
    return APPLE_ANE_OK;
}

/* ==========================================================================
 * 3. 256-Bit TD Builder, TQ Submission Ring, IRQ Handler & Watchdog Recovery
 * ========================================================================== */

apple_ane_status_t apple_ane_td_build(apple_ane_td_t *td_out,
                                      const apple_ane_task_params_t *params,
                                      uint32_t task_tag)
{
    if (td_out == NULL || params == NULL || task_tag == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (params->queue_id >= APPLE_ANE_MAX_QUEUES) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if ((params->task_flags & ~APPLE_ANE_TASK_FLAGS_MASK) != 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (params->program_iova == 0ULL || params->program_size == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if ((params->program_iova & (APPLE_ANE_TD_ALIGN - 1ULL)) != 0ULL) {
        return APPLE_ANE_ERR_MISALIGNED;
    }
    if (params->weights_iova != 0ULL &&
        (params->weights_iova & (APPLE_ANE_TD_ALIGN - 1ULL)) != 0ULL) {
        return APPLE_ANE_ERR_MISALIGNED;
    }
    if (params->td_count == 0u || params->td_count > 256u) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (params->binding_count == 0u || params->binding_count > APPLE_ANE_MAX_BIND_SURFACES) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    for (uint32_t i = 0u; i < params->binding_count; ++i) {
        if (params->binding_iovas[i] == 0ULL) {
            return APPLE_ANE_ERR_INVALID_ARG;
        }
        if ((params->binding_iovas[i] & (APPLE_ANE_TD_ALIGN - 1ULL)) != 0ULL) {
            return APPLE_ANE_ERR_MISALIGNED;
        }
    }

    td_out->prog_iova       = params->program_iova;
    td_out->weights_iova    = params->weights_iova;
    td_out->prog_size       = params->program_size;
    td_out->td_count        = params->td_count;
    td_out->queue_and_flags = (params->queue_id & 0x7u) |
                              ((params->binding_count & 0xFFu) << 8u) |
                              ((params->task_flags & 0xFFu) << 16u) |
                              ((uint32_t)APPLE_ANE_TD_MAGIC << 24u);
    td_out->task_tag        = task_tag;
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_td_validate_for_soc(const apple_ane_soc_profile_t *soc,
                                                 const apple_ane_task_params_t *params,
                                                 apple_ane_dtype_t dtype)
{
    if (soc == NULL || params == NULL || dtype > APPLE_ANE_DTYPE_BF16) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (dtype == APPLE_ANE_DTYPE_BF16 && (soc->cap_flags & APPLE_ANE_CAP_BF16) == 0ULL) {
        /* BF16 neural tiles are native on M4 H16+ only (unsupported on M1 H13 / M2 H14) */
        return APPLE_ANE_ERR_UNSUPPORTED;
    }
    if (soc->ane_gen == APPLE_ANE_GEN_H16) {
        if ((soc->ane_type != 0x100u && soc->ane_type != 0x110u) || soc->pa_bits < 42u) {
            return APPLE_ANE_ERR_STATE;
        }
    }
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_td_build_for_soc(apple_ane_td_t *td_out,
                                              const apple_ane_soc_profile_t *soc,
                                              const apple_ane_task_params_t *params,
                                              apple_ane_dtype_t dtype,
                                              uint32_t task_tag)
{
    apple_ane_status_t st = apple_ane_td_validate_for_soc(soc, params, dtype);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    st = apple_ane_td_build(td_out, params, task_tag);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (soc->ane_gen == APPLE_ANE_GEN_H16) {
        /* Mark bits [7:3] = 1 (H16 extended descriptor hint) while preserving [31:24] = 0xA4 */
        td_out->queue_and_flags |= (1u << 3u);
    }
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_h16_td_ext_init(apple_ane_h16_td_ext_t *ext_out,
                                             const apple_ane_soc_profile_t *soc,
                                             const apple_ane_task_params_t *params,
                                             apple_ane_dtype_t dtype,
                                             uint32_t task_tag)
{
    apple_ane_status_t st;
    uint32_t sid_mask = 0u;

    if (ext_out == NULL || soc == NULL || params == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (soc->ane_gen != APPLE_ANE_GEN_H16) {
        return APPLE_ANE_ERR_UNSUPPORTED;
    }
    aane_zero_bytes(ext_out, sizeof(*ext_out));
    st = apple_ane_td_build_for_soc(&ext_out->base, soc, params, dtype, task_tag);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    for (uint32_t i = 0u; i < soc->dart.active_sid_count && i < APPLE_ANE_MAX_DART_SIDS; ++i) {
        uint32_t sid = soc->dart.active_sids[i];
        if (sid < 32u) {
            sid_mask |= (1u << sid);
        }
    }

    ext_out->ext_magic_gen = ((uint32_t)APPLE_ANE_H16_TD_EXT_MAGIC) |
                             (((uint32_t)soc->ane_gen & 0xFFu) << 8u) |
                             (((uint32_t)dtype & 0xFFFFu) << 16u);
    ext_out->mpm_sid_mask     = sid_mask; /* Verified M4 IODT SIDs: bit 0 (ane0) | bit 11 (mpm) */
    /* Hardware-pending M4 Gate N0 silicon fields (initialized conservatively to 0 / 1x bank): */
    ext_out->sram_tile_mask   = (soc->sram_size_kib >= 65536u) ? 0x0000FFFFu : 0x000000FFu;
    ext_out->bf16_tile_cfg    = (dtype == APPLE_ANE_DTYPE_BF16) ? 1u : 0u;
    {
        uint32_t aux_mask = 0u;
        for (uint32_t i = 0u; i < APPLE_ANE_MAX_AUX_REGS; ++i) {
            if (soc->aux_regs[i].base != 0ULL && soc->aux_regs[i].size != 0u) {
                aux_mask |= (1u << i);
            }
        }
        ext_out->aux_channel_mask = aux_mask;
    }
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_hw_submit_task(apple_ane_hw_t *hw,
                                            const apple_ane_task_params_t *params,
                                            uint64_t now_ms,
                                            uint64_t *fence_out)
{
    apple_ane_td_t td;
    apple_ane_status_t st;
    uint32_t qid;
    uint32_t slot_idx;
    uint32_t tag;
    uint64_t fence;
    apple_ane_ring_slot_t *slot;

    if (hw == NULL || params == NULL || fence_out == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (hw->state == APPLE_ANE_STATE_STUB_ACPI || hw->state == APPLE_ANE_STATE_HW_GATED) {
        return APPLE_ANE_ERR_HW_GATED;
    }
    if (hw->state == APPLE_ANE_STATE_FAULTED) {
        return APPLE_ANE_ERR_HW_FAULT;
    }
    /* Transparently wake from 0 mW D3 idle on demand */
    if (hw->state == APPLE_ANE_STATE_IDLE_D3) {
        st = apple_ane_hw_exit_idle_d0(hw, now_ms);
        if (st != APPLE_ANE_OK) {
            return st;
        }
    }
    if (hw->state != APPLE_ANE_STATE_RUNNING) {
        return APPLE_ANE_ERR_STATE;
    }
    if (hw->in_flight >= APPLE_ANE_RING_DEPTH) {
        return APPLE_ANE_ERR_BUSY;
    }

    tag = hw->next_task_tag;
    if (tag == 0u) {
        tag = 1u;
    }
    st = apple_ane_td_build_for_soc(&td, hw->soc, params, APPLE_ANE_DTYPE_RAW, tag);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    qid = params->queue_id;
    st = apple_ane_tq_handshake(hw, qid);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    /* Program TQ_BAR1 surface binding slots [0..binding_count-1] */
    for (uint32_t i = 0u; i < params->binding_count; ++i) {
        uint64_t biova = params->binding_iovas[i];
        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_BAR1_LO(i)),
                 (uint32_t)(biova & 0xFFFFFFFFULL));
        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_BAR1_HI(i)),
                 (uint32_t)(biova >> 32u));
    }

    /* Program 256-bit TD payload registers & ring TQ_ENQUEUE doorbell */
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_TD_ADDR_LO),
             (uint32_t)(td.prog_iova & 0xFFFFFFFFULL));
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_TD_ADDR_HI),
             (uint32_t)(td.prog_iova >> 32u));
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_WEIGHTS_LO),
             (uint32_t)(td.weights_iova & 0xFFFFFFFFULL));
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_WEIGHTS_HI),
             (uint32_t)(td.weights_iova >> 32u));
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_TD_SIZE),
             (td.prog_size & 0x00FFFFFFu) | ((td.td_count & 0xFFu) << 24u));
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_TASK_TAG),
             td.task_tag);
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_TQ_REG(qid, ANE_TQ_OFF_ENQUEUE), 1u);

    /* Record in-flight slot & advance monotonic fence */
    fence = hw->next_fence++;
    hw->next_task_tag = (tag == 0xFFFFFFFFu) ? 1u : (tag + 1u);

    slot_idx = hw->ring_tail % APPLE_ANE_RING_DEPTH;
    slot = &hw->ring[slot_idx];
    slot->in_use         = true;
    slot->queue_id       = qid;
    slot->task_tag       = tag;
    slot->binding_count  = params->binding_count;
    slot->fence_value    = fence;
    slot->submit_time_ms = now_ms;
    slot->td             = td;
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_BIND_SURFACES; ++i) {
        slot->binding_iovas[i] = (i < params->binding_count) ? params->binding_iovas[i] : 0ULL;
    }

    hw->ring_tail = (hw->ring_tail + 1u) % APPLE_ANE_RING_DEPTH;
    hw->in_flight++;
    hw->tasks_submitted++;
    hw->last_activity_ms = now_ms;

    *fence_out = fence;
    return APPLE_ANE_OK;
}

bool apple_ane_hw_ack_and_mask_irq(apple_ane_hw_t *hw)
{
    uint32_t irq_stat;

    if (hw == NULL) {
        return false;
    }
    if (hw->state != APPLE_ANE_STATE_RUNNING && hw->state != APPLE_ANE_STATE_TQ_READY) {
        return false;
    }
    irq_stat = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_STATUS);
    if (irq_stat == 0u || irq_stat == 0xFFFFFFFFu) {
        return false;
    }
    /* W1C clear + mask at DIRQL before returning TRUE so level-triggered SPI 722
     * deasserts immediately and cannot enter an infinite DIRQL interrupt storm. */
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_CLEAR, irq_stat & ANE_TM_IRQ_ALL);
    aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_MASK, 0u);
    hw->pending_irq_stat |= (irq_stat & ANE_TM_IRQ_ALL);
    return true;
}

apple_ane_status_t apple_ane_hw_handle_irq(apple_ane_hw_t *hw,
                                           uint64_t now_ms,
                                           uint32_t *completed_count_out)
{
    uint32_t irq_raw;
    uint32_t irq_hw;
    uint32_t irq_stat;
    uint32_t completed = 0u;
    bool dart_fault;
    apple_ane_status_t ret = APPLE_ANE_OK;

    if (hw == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (completed_count_out != NULL) {
        *completed_count_out = 0u;
    }
    if (hw->state != APPLE_ANE_STATE_RUNNING && hw->state != APPLE_ANE_STATE_TQ_READY) {
        hw->pending_irq_stat = 0u;
        return APPLE_ANE_OK;
    }

    irq_raw = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_STATUS);
    if (irq_raw == 0xFFFFFFFFu) {
        hw->pending_irq_stat = 0u;
        return APPLE_ANE_ERR_HW_FAULT;
    }
    irq_hw = irq_raw & ANE_TM_IRQ_ALL;
    if (irq_hw != 0u) {
        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_CLEAR, irq_hw);
    }
    irq_stat = hw->pending_irq_stat | irq_hw;
    hw->pending_irq_stat = 0u;
    if (irq_stat == 0u) {
        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_MASK, ANE_TM_IRQ_ALL);
        return APPLE_ANE_OK;
    }

    hw->irqs_serviced++;
    hw->last_activity_ms = now_ms;

    /* Check DART-ANE fault registers on any fault IRQ */
    dart_fault = ((irq_stat & ANE_TM_IRQ_DART_FAULT) != 0u) &&
                 apple_ane_dart_check_fault(&hw->dart);

    if ((irq_stat & (ANE_TM_IRQ_TASK_ERR | ANE_TM_IRQ_DART_FAULT | ANE_TM_IRQ_WATCHDOG)) != 0u ||
        dart_fault) {
        /* Retire oldest in-flight task as failed */
        if (hw->in_flight > 0u) {
            apple_ane_ring_slot_t *slot = &hw->ring[hw->ring_head % APPLE_ANE_RING_DEPTH];
            if (slot->in_use) {
                slot->in_use = false;
                if (slot->fence_value > hw->completed_fence) {
                    hw->completed_fence = slot->fence_value;
                }
                if (slot->fence_value > hw->last_failed_fence) {
                    hw->last_failed_fence = slot->fence_value;
                }
                hw->ring_head = (hw->ring_head + 1u) % APPLE_ANE_RING_DEPTH;
                hw->in_flight--;
                hw->tasks_failed++;
                completed++;
            }
        }
        ret = dart_fault ? APPLE_ANE_ERR_DART_FAULT : APPLE_ANE_ERR_HW_FAULT;
    } else if ((irq_stat & ANE_TM_IRQ_TASK_DONE) != 0u && hw->in_flight > 0u) {
        uint32_t done_tag = aane_r32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_COMPLETED_TAG);
        while (hw->in_flight > 0u) {
            apple_ane_ring_slot_t *slot = &hw->ring[hw->ring_head % APPLE_ANE_RING_DEPTH];
            if (!slot->in_use) {
                break;
            }
            /* Retire slots up to and including done_tag (or at least head if done_tag == 0) */
            slot->in_use = false;
            if (slot->fence_value > hw->completed_fence) {
                hw->completed_fence = slot->fence_value;
            }
            hw->ring_head = (hw->ring_head + 1u) % APPLE_ANE_RING_DEPTH;
            hw->in_flight--;
            hw->tasks_completed++;
            hw->consecutive_resets = 0u;
            completed++;
            if (done_tag == 0u || slot->task_tag == done_tag) {
                break;
            }
        }
    }

    if (hw->state == APPLE_ANE_STATE_RUNNING || hw->state == APPLE_ANE_STATE_TQ_READY) {
        aane_w32(&hw->mmio, APPLE_ANE_BANK_ENGINE, ANE_REG_TM_IRQ_MASK, ANE_TM_IRQ_ALL);
    }
    if (completed_count_out != NULL) {
        *completed_count_out = completed;
    }
    return ret;
}

apple_ane_status_t apple_ane_hw_check_watchdog(apple_ane_hw_t *hw,
                                               uint64_t now_ms,
                                               bool *reset_performed_out)
{
    apple_ane_ring_slot_t *oldest;
    apple_ane_status_t st;

    if (reset_performed_out != NULL) {
        *reset_performed_out = false;
    }
    if (hw == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (hw->state != APPLE_ANE_STATE_RUNNING || hw->in_flight == 0u) {
        return APPLE_ANE_OK;
    }

    oldest = &hw->ring[hw->ring_head % APPLE_ANE_RING_DEPTH];
    if (!oldest->in_use || now_ms < oldest->submit_time_ms) {
        return APPLE_ANE_OK;
    }
    if ((now_ms - oldest->submit_time_ms) < hw->watchdog_ms) {
        return APPLE_ANE_OK;
    }

    /* Watchdog timeout tripped: abort all in-flight tasks & advance fence to unblock waiters */
    while (hw->in_flight > 0u) {
        apple_ane_ring_slot_t *slot = &hw->ring[hw->ring_head % APPLE_ANE_RING_DEPTH];
        if (slot->in_use) {
            slot->in_use = false;
            if (slot->fence_value > hw->completed_fence) {
                hw->completed_fence = slot->fence_value;
            }
            if (slot->fence_value > hw->last_failed_fence) {
                hw->last_failed_fence = slot->fence_value;
            }
            hw->tasks_failed++;
        }
        hw->ring_head = (hw->ring_head + 1u) % APPLE_ANE_RING_DEPTH;
        hw->in_flight--;
    }

    hw->watchdog_resets++;
    hw->consecutive_resets++;
    if (reset_performed_out != NULL) {
        *reset_performed_out = true;
    }

    /* Storm guard: trip FAULTED after 5 consecutive watchdog hangs */
    if (hw->consecutive_resets >= APPLE_ANE_MAX_CONSEC_RESETS) {
        aane_tq_quiesce_hw(hw);
        hw->state = APPLE_ANE_STATE_FAULTED;
        return APPLE_ANE_ERR_HW_FAULT;
    }

    /* Self-healing reset: quiesce TQ -> PMGR reset ANE_SYS -> restore DART -> re-init TQ */
    aane_tq_quiesce_hw(hw);
    if (hw->allow_pmgr_power &&
        (hw->bars_mapped_mask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) != 0u &&
        hw->soc->pmgr_count >= 2u) {
        (void)apple_ane_pmgr_reset_domain(&hw->mmio, &hw->soc->pmgr[1]);
    }
    st = apple_ane_dart_restore_hw(&hw->dart);
    if (st != APPLE_ANE_OK) {
        hw->state = APPLE_ANE_STATE_FAULTED;
        return st;
    }
    st = aane_tq_init_hw(hw);
    if (st != APPLE_ANE_OK) {
        hw->state = APPLE_ANE_STATE_FAULTED;
        return st;
    }

    hw->last_activity_ms = now_ms;
    return APPLE_ANE_ERR_TIMEOUT;
}

bool apple_ane_hw_is_fence_signaled(const apple_ane_hw_t *hw, uint64_t fence)
{
    if (hw == NULL || fence == 0ULL) {
        return true;
    }
    return hw->completed_fence >= fence;
}

/* ==========================================================================
 * 4. Shared Frozen IOCTL Validator & Telemetry Snapshots
 * ========================================================================== */

apple_ane_status_t apple_ane_validate_ioctl_hdr(const apple_ane_ioctl_hdr_t *hdr,
                                                size_t actual_size,
                                                size_t expected_size)
{
    if (hdr == NULL || actual_size < expected_size) {
        return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    }
    if (hdr->magic != APPLE_ANE_IOCTL_MAGIC) {
        return APPLE_ANE_ERR_BAD_MAGIC;
    }
    if (hdr->abi_version != APPLE_ANE_ABI_VERSION) {
        return APPLE_ANE_ERR_BAD_VERSION;
    }
    if (hdr->struct_size != (uint32_t)expected_size || hdr->reserved != 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_validate_surface_xfer(const apple_ane_surface_xfer_t *xfer,
                                                   uint64_t surface_bytes,
                                                   size_t input_bytes,
                                                   size_t output_bytes,
                                                   bool is_write)
{
    apple_ane_status_t st;

    if (xfer == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = apple_ane_validate_ioctl_hdr(&xfer->hdr, input_bytes, sizeof(*xfer));
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (output_bytes < sizeof(*xfer)) {
        return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    }
    if (xfer->hdr.flags != 0u || xfer->reserved != 0u ||
        xfer->surface_handle == 0u || xfer->length == 0ULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (surface_bytes == 0ULL ||
        xfer->offset > surface_bytes ||
        xfer->length > (surface_bytes - xfer->offset)) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (is_write) {
        size_t avail_in = input_bytes - sizeof(*xfer);
        if (xfer->length > (uint64_t)avail_in) {
            return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        }
    } else {
        size_t avail_out = output_bytes - sizeof(*xfer);
        if (xfer->length > (uint64_t)avail_out) {
            return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        }
    }
    return APPLE_ANE_OK;
}

void apple_ane_hw_fill_caps(const apple_ane_hw_t *hw, apple_ane_get_caps_t *caps)
{
    uint64_t flags;

    if (hw == NULL || hw->soc == NULL || caps == NULL) {
        return;
    }

    flags = hw->soc->cap_flags | APPLE_ANE_CAP_COMPUTE_ONLY;
    if (hw->rtkit.booted) {
        flags |= APPLE_ANE_CAP_RTKIT_READY;
    }
    if (hw->state == APPLE_ANE_STATE_STUB_ACPI) {
        flags |= APPLE_ANE_CAP_STUB_MODE;
    } else if (hw->state == APPLE_ANE_STATE_HW_GATED || !hw->el2_ane_enabled) {
        flags |= APPLE_ANE_CAP_EL2_GATED;
    }
    if (hw->state == APPLE_ANE_STATE_RUNNING || hw->state == APPLE_ANE_STATE_IDLE_D3) {
        flags |= APPLE_ANE_CAP_HW_ACTIVE;
    }

    caps->soc_id           = (uint32_t)hw->soc->soc_id;
    caps->ane_gen          = (uint32_t)hw->soc->ane_gen;
    caps->ane_type         = hw->soc->ane_type;
    caps->core_count       = hw->soc->core_count;
    caps->peak_tops_x10    = hw->soc->peak_tops_x10;
    caps->hw_state         = (uint32_t)hw->state;
    caps->cap_flags        = flags;
    caps->dart_page_size   = AANE_DART_PAGE_SIZE;
    caps->max_queues       = APPLE_ANE_MAX_QUEUES;
    caps->max_surfaces     = APPLE_ANE_MAX_SURFACES;
    caps->sram_size_kib    = hw->soc->sram_size_kib;
    caps->remapped_spi     = hw->soc->el2_remapped_spi;
    caps->bars_mapped_mask = hw->bars_mapped_mask;
}

void apple_ane_hw_fill_stats(const apple_ane_hw_t *hw,
                             uint32_t active_surfaces,
                             apple_ane_stats_t *stats)
{
    if (hw == NULL || stats == NULL) {
        return;
    }
    stats->hw_state             = (uint32_t)hw->state;
    stats->active_surfaces      = active_surfaces;
    stats->tasks_submitted      = hw->tasks_submitted;
    stats->tasks_completed      = hw->tasks_completed;
    stats->tasks_failed         = hw->tasks_failed;
    stats->watchdog_resets      = hw->watchdog_resets;
    stats->dart_tlb_flushes     = hw->dart.tlb_flushes;
    stats->dart_faults          = hw->dart.fault_count;
    stats->irqs_serviced        = hw->irqs_serviced;
    stats->d3_idle_entries      = hw->d3_idle_entries;
    stats->last_completed_fence = hw->completed_fence;
    stats->mapped_bytes         = hw->dart.mapped_bytes;
}
