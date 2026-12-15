/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_avd.c - Freestanding C11 Apple Video Decoder (AVD) Core Engine
 *
 * Zero libc dependencies, zero FPU operations, strict bounds checking on
 * every bitstream read, Exp-Golomb decode, DART mapping, and MMIO loop.
 */

#include "apple_avd.h"

/* ==========================================================================
 * Freestanding Internal Helpers (Zero libc)
 * ========================================================================== */

static void avd_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static uint64_t avd_align_up_u64(uint64_t val, uint64_t align)
{
    uint64_t mask = align - 1ULL;
    if (align == 0ULL || val > (UINT64_MAX - mask)) {
        return 0ULL;
    }
    return (val + mask) & ~mask;
}

static uint32_t avd_mmio_r32(const apple_media_mmio_ops_t *mmio, uint32_t bank, uint32_t off)
{
    if (mmio == NULL || mmio->read32 == NULL) {
        return 0u;
    }
    return mmio->read32(mmio->ctx, bank, off);
}

static void avd_mmio_w32(const apple_media_mmio_ops_t *mmio,
                         uint32_t bank,
                         uint32_t off,
                         uint32_t val)
{
    if (mmio != NULL && mmio->write32 != NULL) {
        mmio->write32(mmio->ctx, bank, off, val);
    }
}

static void avd_udelay(const apple_media_mmio_ops_t *mmio, uint32_t us)
{
    if (mmio != NULL && mmio->udelay != NULL) {
        mmio->udelay(mmio->ctx, us);
    }
}

static uint32_t avd_fnv1a_words(const uint32_t *words, uint32_t count)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t w = words[i];
        for (uint32_t b = 0u; b < 4u; ++b) {
            h ^= (w >> (b * 8u)) & 0xFFu;
            h *= 16777619u;
        }
    }
    return h;
}

/* ==========================================================================
 * 1. Reusable DART-T8110 / DART-T8020 16 KiB IOMMU Implementation
 * ========================================================================== */

bool apple_media_dart_validate_signature(apple_media_dart_ver_t ver,
                                         uint32_t p1, uint32_t p2,
                                         uint32_t p3, uint32_t p4)
{
    uint32_t ps;
    if (p1 == 0u || p1 == 0xFFFFFFFFu || p2 == 0xFFFFFFFFu) {
        return false;
    }
    ps = (p1 & AMED_DART_PARAMS1_PS_MASK) >> AMED_DART_PARAMS1_PS_SHIFT;
    if (ps != AMED_DART_PARAMS1_16K_PS) {
        return false;
    }
    if (ver == APPLE_MEDIA_DART_T8020) {
        /* Real Apple DART PARAMS2 populates upper hardware capability fields (ways/ports/ASCs). */
        return true;
    }
    if (p3 == 0u || p3 == 0xFFFFFFFFu || p4 == 0u || p4 == 0xFFFFFFFFu) {
        return false;
    }
    {
        uint32_t pa_w = (p3 >> AMED_DART_T8110_P3_PA_SHIFT) & AMED_DART_T8110_P3_PA_MASK;
        uint32_t va_w = (p3 >> AMED_DART_T8110_P3_VA_SHIFT) & AMED_DART_T8110_P3_VA_MASK;
        uint32_t maj  = (p3 >> AMED_DART_T8110_P3_MAJ_SHIFT) & AMED_DART_T8110_P3_MAJ_MASK;
        uint32_t sids = p4 & AMED_DART_T8110_P4_SIDS_MASK;
        if (pa_w < 32u || pa_w > 48u || va_w < 32u || va_w > 48u ||
            maj < 1u || maj > 15u || sids < 1u || sids > 256u) {
            return false;
        }
    }
    return true;
}

uint64_t apple_media_dart_encode_table_pte(apple_media_dart_ver_t ver, uint64_t next_tbl_pa)
{
    if (next_tbl_pa == 0ULL || (next_tbl_pa & AMED_DART_PAGE_MASK) != 0ULL ||
        (next_tbl_pa >> AMED_DART_MAX_PA_BITS) != 0ULL) {
        return 0ULL;
    }
    if (ver == APPLE_MEDIA_DART_T8110) {
        return ((next_tbl_pa >> AMED_DART_T8110_PADDR_SHIFT) & AMED_DART_T8110_PADDR_MASK) |
               AMED_DART_T8110_PTE_VALID;
    }
    return (next_tbl_pa & 0x00000FFFFFFFC000ULL) | 1ULL;
}

uint64_t apple_media_dart_decode_table_pte(apple_media_dart_ver_t ver, uint64_t entry)
{
    if ((entry & 1ULL) == 0ULL) {
        return 0ULL;
    }
    if (ver == APPLE_MEDIA_DART_T8110) {
        return (entry & AMED_DART_T8110_PADDR_MASK) << AMED_DART_T8110_PADDR_SHIFT;
    }
    return entry & 0x00000FFFFFFFC000ULL;
}

uint64_t apple_media_dart_encode_pte(apple_media_dart_ver_t ver, uint64_t pa, uint32_t prot)
{
    uint64_t pte;
    if ((pa & AMED_DART_PAGE_MASK) != 0ULL) {
        return 0ULL;
    }
    if (ver == APPLE_MEDIA_DART_T8110) {
        /*
         * Exact Apple DART2 (T8110 / T8112 / T6041) 16 KiB PTE layout:
         *   bit  0       = VALID (1)
         *   bit  1       = NO_CACHE (0 = cache-coherent)
         *   bit  2       = NO_WRITE
         *   bit  3       = NO_READ
         *   bits [39:10] = PA[43:14] = (pa >> 4) & 0x000000FFFFFFFC00ULL
         *   bits [51:40] = 0xFFF (subpage end = full 16 KiB page)
         *   bits [63:52] = 0x000 (subpage start = 0)
         */
        pte = AMED_DART_T8110_PTE_VALID |
              ((pa >> AMED_DART_T8110_PADDR_SHIFT) & AMED_DART_T8110_PADDR_MASK) |
              AMED_DART_T8110_SUBPAGE_FULL;
        if ((prot & AMED_DART_PROT_WRITE) == 0u) {
            pte |= AMED_DART_T8110_NO_WRITE;
        }
        if ((prot & AMED_DART_PROT_READ) == 0u) {
            pte |= AMED_DART_T8110_NO_READ;
        }
    } else {
        /* T8020 (DART1) 16 KiB PTE: PA[39:14] in bits [39:14] */
        pte = (pa & 0x00000FFFFFFFC000ULL) | AMED_DART_PTE_VALID;
        if ((prot & AMED_DART_PROT_WRITE) == 0u) {
            pte |= AMED_DART_T8020_NO_WRITE;
        }
        if ((prot & AMED_DART_PROT_READ) == 0u) {
            pte |= AMED_DART_T8020_NO_READ;
        }
    }
    return pte;
}

uint64_t apple_media_dart_decode_pte(apple_media_dart_ver_t ver, uint64_t pte)
{
    if (ver == APPLE_MEDIA_DART_T8110) {
        if ((pte & AMED_DART_T8110_PTE_VALID) == 0ULL) {
            return 0ULL;
        }
        return (pte & AMED_DART_T8110_PADDR_MASK) << AMED_DART_T8110_PADDR_SHIFT;
    }
    if ((pte & AMED_DART_PTE_VALID) != AMED_DART_PTE_VALID) {
        return 0ULL;
    }
    return pte & 0x00000FFFFFFFC000ULL;
}

uint32_t apple_media_dart_encode_ttbr(apple_media_dart_ver_t ver, uint64_t root_pa)
{
    if ((root_pa & AMED_DART_PAGE_MASK) != 0ULL) {
        return 0u;
    }
    if (ver == APPLE_MEDIA_DART_T8110) {
        if (root_pa >= AMED_DART_T8110_TTBR_MAX_PA) {
            return 0u;
        }
        return (uint32_t)((((root_pa >> AMED_DART_PAGE_SHIFT) & 0x0FFFFFFFULL)
                           << AMED_DART_T8110_TTBR_SHIFT) |
                          AMED_DART_T8110_TTBR_VALID);
    }
    if (root_pa >= (1ULL << 43u)) {
        return 0u;
    }
    return (uint32_t)(((root_pa >> 12u) & 0x7FFFFFFFULL) | AMED_DART_T8020_TTBR_VALID);
}

static bool dart_paged_iova_to_indices(const apple_media_dart_t *dart,
                                       uint64_t iova,
                                       uint32_t *l0_out,
                                       uint32_t *l1_out,
                                       uint32_t *l2_out,
                                       uint32_t *slot_out)
{
    uint32_t l0_idx;
    uint32_t l1_idx;
    uint32_t l2_idx;
    uint32_t slot;

    if (dart == NULL || !dart->paged_mode || iova < dart->iova_base || iova >= dart->iova_limit) {
        return false;
    }
    l0_idx = (uint32_t)((iova >> AMED_DART_L0_SHIFT) & AMED_DART_INDEX_MASK);
    l1_idx = (uint32_t)((iova >> AMED_DART_L1_SHIFT) & AMED_DART_INDEX_MASK);
    l2_idx = (uint32_t)((iova >> AMED_DART_L2_SHIFT) & AMED_DART_INDEX_MASK);

    if (dart->four_level) {
        if (l0_idx != dart->l0_index) {
            return false;
        }
    } else if ((iova >> AMED_DART_L0_SHIFT) != 0ULL) {
        return false;
    }
    if (l1_idx < dart->l1_base_index) {
        return false;
    }
    slot = l1_idx - dart->l1_base_index;
    if (slot >= dart->l2_table_count) {
        return false;
    }

    *l0_out   = l0_idx;
    *l1_out   = l1_idx;
    *l2_out   = l2_idx;
    *slot_out = slot;
    return true;
}

static void dart_paged_maybe_reclaim_l1(apple_media_dart_t *dart, uint32_t l1_idx)
{
    uint32_t slot;
    const uint64_t *l2_va;

    if (dart == NULL || !dart->paged_mode || l1_idx < dart->l1_base_index) {
        return;
    }
    slot = l1_idx - dart->l1_base_index;
    if (slot >= dart->l2_table_count) {
        return;
    }
    l2_va = dart->l2_tables + ((size_t)slot * AMED_DART_ENTRIES_PER_TABLE);
    for (uint32_t i = 0u; i < AMED_DART_ENTRIES_PER_TABLE; ++i) {
        if ((l2_va[i] & 1ULL) != 0ULL) {
            return;
        }
    }
    dart->l1_table[l1_idx] = 0ULL;
}

static void dart_paged_clear_pages(apple_media_dart_t *dart, uint64_t iova, uint32_t page_count)
{
    uint32_t prev_l1 = UINT32_MAX;

    for (uint32_t p = 0u; p < page_count; ++p) {
        uint64_t cur = iova + ((uint64_t)p << AMED_DART_PAGE_SHIFT);
        uint32_t l0_idx = 0u, l1_idx = 0u, l2_idx = 0u, slot = 0u;
        uint64_t *l2_va;
        if (!dart_paged_iova_to_indices(dart, cur, &l0_idx, &l1_idx, &l2_idx, &slot)) {
            continue;
        }
        (void)l0_idx;
        if (prev_l1 != UINT32_MAX && l1_idx != prev_l1) {
            dart_paged_maybe_reclaim_l1(dart, prev_l1);
        }
        l2_va = dart->l2_tables + ((size_t)slot * AMED_DART_ENTRIES_PER_TABLE);
        l2_va[l2_idx] = 0ULL;
        prev_l1 = l1_idx;
    }
    if (prev_l1 != UINT32_MAX) {
        dart_paged_maybe_reclaim_l1(dart, prev_l1);
    }
}

apple_media_status_t apple_media_dart_init(apple_media_dart_t *dart,
                                           const apple_media_dart_desc_t *desc,
                                           const apple_media_mmio_ops_t *mmio,
                                           uint32_t mmio_bank,
                                           uint64_t *pte_table,
                                           size_t pte_count,
                                           uint64_t l1_table_pa)
{
    uint64_t iova_base;
    bool four_level;

    if (dart == NULL || desc == NULL || mmio == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if ((l1_table_pa & AMED_DART_PAGE_MASK) != 0ULL) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }
    if (desc->version == APPLE_MEDIA_DART_T8110 &&
        l1_table_pa >= AMED_DART_T8110_TTBR_MAX_PA) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if (pte_table != NULL && pte_count == 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    iova_base  = (desc->vm_base >= AMED_DART_PAGE_SIZE) ? desc->vm_base : AMED_DART_PAGE_SIZE;
    four_level = (desc->version == APPLE_MEDIA_DART_T8110 &&
                  iova_base >= AMED_DART_FOUR_LEVEL_BASE);

    if (four_level) {
        /*
         * T8132 / 41-bit+ 3-table DART walk (TTBR -> L0 -> L1 -> L2) requires
         * at least 3 contiguous 16 KiB tables (L0 + L1 + >=1 L2 = 6144 entries)
         * and a valid 42-bit TTBR-encodable root physical address.
         */
        if (pte_table == NULL || l1_table_pa == 0ULL) {
            return APPLE_MEDIA_ERR_INVALID_ARG;
        }
        if (pte_count < AMED_DART_MIN_3LEVEL_ENTRIES) {
            return APPLE_MEDIA_ERR_NO_MEMORY;
        }
        if (iova_base >= (1ULL << 47u)) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
    }

    avd_memzero(dart, sizeof(*dart));
    dart->mmio      = *mmio;
    dart->mmio_bank = mmio_bank;
    dart->version   = desc->version;
    dart->sid_count = (desc->sid_count > 0u) ? desc->sid_count : 16u;
    dart->pa_bits   = AMED_DART_MAX_PA_BITS;
    dart->iova_base = iova_base;
    dart->pte_table = pte_table;
    dart->pte_count = pte_count;

    if (four_level) {
        size_t total_tables = pte_count / AMED_DART_ENTRIES_PER_TABLE;
        uint64_t total_bytes = (uint64_t)total_tables * (uint64_t)AMED_DART_PAGE_SIZE;
        uint32_t l0_idx = (uint32_t)((iova_base >> AMED_DART_L0_SHIFT) & AMED_DART_INDEX_MASK);
        uint32_t l1_base = (uint32_t)((iova_base >> AMED_DART_L1_SHIFT) & AMED_DART_INDEX_MASK);
        uint32_t l2_avail = (uint32_t)(total_tables - 2u);
        uint32_t max_l2_in_l0 = AMED_DART_ENTRIES_PER_TABLE - l1_base;
        uint64_t l1_win_base = iova_base & ~(AMED_DART_L2_SPAN_BYTES - 1ULL);
        uint64_t table_end;

        if (l1_table_pa > (UINT64_MAX - total_bytes) ||
            ((l1_table_pa + total_bytes - 1ULL) >> AMED_DART_MAX_PA_BITS) != 0ULL) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        if (l2_avail > max_l2_in_l0) {
            l2_avail = max_l2_in_l0;
        }
        avd_memzero(pte_table, total_tables * AMED_DART_ENTRIES_PER_TABLE * sizeof(uint64_t));

        dart->four_level     = true;
        dart->paged_mode     = true;
        dart->l0_index       = l0_idx;
        dart->l1_base_index  = l1_base;
        dart->l2_table_count = l2_avail;
        dart->l0_table       = pte_table;
        dart->l0_table_pa    = l1_table_pa;
        dart->l1_table       = pte_table + AMED_DART_ENTRIES_PER_TABLE;
        dart->l1_table_pa    = l1_table_pa + (uint64_t)AMED_DART_PAGE_SIZE;
        dart->l2_tables      = pte_table + (2u * AMED_DART_ENTRIES_PER_TABLE);
        dart->l2_tables_pa   = l1_table_pa + (2ULL * (uint64_t)AMED_DART_PAGE_SIZE);

        /* Link L0[l0_index] -> L1 physical address */
        dart->l0_table[l0_idx] =
            apple_media_dart_encode_table_pte(dart->version, dart->l1_table_pa);

        table_end = l1_win_base + ((uint64_t)l2_avail * AMED_DART_L2_SPAN_BYTES);
        if (desc->vm_size > 0ULL && iova_base <= (UINT64_MAX - desc->vm_size)) {
            uint64_t desc_end = iova_base + desc->vm_size;
            if (desc_end < table_end) {
                table_end = desc_end & ~AMED_DART_PAGE_MASK;
            }
        }
        dart->iova_limit = table_end;
    } else if (pte_table != NULL &&
               pte_count >= AMED_DART_MIN_2LEVEL_ENTRIES &&
               l1_table_pa != 0ULL) {
        /* Real 2-level hardware page table (TTBR -> L1 -> L2) */
        size_t total_tables = pte_count / AMED_DART_ENTRIES_PER_TABLE;
        uint64_t total_bytes = (uint64_t)total_tables * (uint64_t)AMED_DART_PAGE_SIZE;
        uint32_t l1_base = (uint32_t)((iova_base >> AMED_DART_L1_SHIFT) & AMED_DART_INDEX_MASK);
        uint32_t l2_avail = (uint32_t)(total_tables - 1u);
        uint32_t max_l2_in_l1 = AMED_DART_ENTRIES_PER_TABLE - l1_base;
        uint64_t l1_win_base = iova_base & ~(AMED_DART_L2_SPAN_BYTES - 1ULL);
        uint64_t table_end;

        if (l1_table_pa > (UINT64_MAX - total_bytes) ||
            ((l1_table_pa + total_bytes - 1ULL) >> AMED_DART_MAX_PA_BITS) != 0ULL) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        if (l2_avail > max_l2_in_l1) {
            l2_avail = max_l2_in_l1;
        }
        avd_memzero(pte_table, total_tables * AMED_DART_ENTRIES_PER_TABLE * sizeof(uint64_t));

        dart->four_level     = false;
        dart->paged_mode     = true;
        dart->l1_base_index  = l1_base;
        dart->l2_table_count = l2_avail;
        dart->l1_table       = pte_table;
        dart->l1_table_pa    = l1_table_pa;
        dart->l2_tables      = pte_table + AMED_DART_ENTRIES_PER_TABLE;
        dart->l2_tables_pa   = l1_table_pa + (uint64_t)AMED_DART_PAGE_SIZE;

        table_end = l1_win_base + ((uint64_t)l2_avail * AMED_DART_L2_SPAN_BYTES);
        if (desc->vm_size > 0ULL && iova_base <= (UINT64_MAX - desc->vm_size)) {
            uint64_t desc_end = iova_base + desc->vm_size;
            if (desc_end < table_end) {
                table_end = desc_end & ~AMED_DART_PAGE_MASK;
            }
        }
        dart->iova_limit = table_end;
    } else if (pte_table != NULL) {
        uint64_t table_span = (uint64_t)pte_count * (uint64_t)AMED_DART_PAGE_SIZE;
        dart->iova_limit  = dart->iova_base + table_span;
        dart->l1_table_pa = l1_table_pa;
        avd_memzero(pte_table, pte_count * sizeof(uint64_t));
    } else {
        uint64_t span = (desc->vm_size > 0ULL && desc->vm_size < 0x100000000ULL)
                        ? desc->vm_size : 0x40000000ULL;
        dart->iova_limit  = dart->iova_base + span;
        dart->l1_table_pa = l1_table_pa;
    }
    if (dart->iova_limit <= dart->iova_base) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    dart->initialized = true;

    /* Clear any stale T8110 DART error flags when bank is mapped & responsive */
    if (dart->version == APPLE_MEDIA_DART_T8110 &&
        (dart->mmio.is_bank_mapped == NULL ||
         dart->mmio.is_bank_mapped(dart->mmio.ctx, dart->mmio_bank))) {
        uint32_t err = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_T8110_ERROR);
        if (err != 0u && err != 0xFFFFFFFFu) {
            avd_mmio_w32(&dart->mmio, dart->mmio_bank, AMED_DART_T8110_ERROR, err);
        }
    }
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_media_dart_probe_hw(apple_media_dart_t *dart)
{
    uint32_t p1;
    uint32_t p2;
    uint32_t p3 = 0u;
    uint32_t p4 = 0u;

    if (dart == NULL || !dart->initialized) {
        return APPLE_MEDIA_ERR_STATE;
    }
    if (dart->mmio.is_bank_mapped != NULL &&
        !dart->mmio.is_bank_mapped(dart->mmio.ctx, dart->mmio_bank)) {
        return APPLE_MEDIA_ERR_NO_HW;
    }

    p1 = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_PARAMS1);
    p2 = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_PARAMS2);
    if (dart->version == APPLE_MEDIA_DART_T8110) {
        p3 = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_T8110_PARAMS3);
        p4 = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_T8110_PARAMS4);
    }

    if (!apple_media_dart_validate_signature(dart->version, p1, p2, p3, p4)) {
        return APPLE_MEDIA_ERR_NO_HW;
    }

    if (dart->version == APPLE_MEDIA_DART_T8110) {
        uint32_t prot = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_T8110_PROTECT);
        uint32_t pa_w = (p3 >> AMED_DART_T8110_P3_PA_SHIFT) & AMED_DART_T8110_P3_PA_MASK;
        uint32_t va_w = (p3 >> AMED_DART_T8110_P3_VA_SHIFT) & AMED_DART_T8110_P3_VA_MASK;
        uint32_t hw_sids = p4 & AMED_DART_T8110_P4_SIDS_MASK;
        uint64_t va_cap;
        uint64_t root_pa;

        if (prot == 0xFFFFFFFFu) {
            return APPLE_MEDIA_ERR_NO_HW;
        }
        if ((prot & AMED_DART_T8110_PROTECT_TTBR) != 0u) {
            return APPLE_MEDIA_ERR_STATE;
        }
        if (dart->four_level && va_w <= 36u) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        va_cap = (va_w < 64u) ? (1ULL << va_w) : UINT64_MAX;
        if (dart->iova_base >= va_cap) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }

        root_pa = dart->four_level ? dart->l0_table_pa : dart->l1_table_pa;
        if (root_pa != 0ULL && pa_w < 64u && (root_pa >> pa_w) != 0ULL) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        if (dart->paged_mode && pa_w < 64u) {
            uint64_t l2_last_pa = dart->l2_tables_pa +
                                  ((uint64_t)(dart->l2_table_count > 0u ? (dart->l2_table_count - 1u) : 0u) *
                                   (uint64_t)AMED_DART_PAGE_SIZE);
            if ((dart->l1_table_pa >> pa_w) != 0ULL || (l2_last_pa >> pa_w) != 0ULL) {
                return APPLE_MEDIA_ERR_OUT_OF_RANGE;
            }
        }

        if (pa_w < dart->pa_bits) {
            dart->pa_bits = pa_w;
        }
        if (hw_sids < dart->sid_count) {
            dart->sid_count = hw_sids;
        }
        if (dart->iova_limit > va_cap) {
            dart->iova_limit = va_cap;
        }
        if (dart->iova_limit <= dart->iova_base) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
    } else {
        uint32_t cfg = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_T8020_CONFIG);
        if (cfg == 0xFFFFFFFFu) {
            return APPLE_MEDIA_ERR_NO_HW;
        }
        if ((cfg & AMED_DART_T8020_CONFIG_LOCK) != 0u) {
            return APPLE_MEDIA_ERR_STATE;
        }
    }

    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_media_dart_enable_sid(apple_media_dart_t *dart, uint32_t sid)
{
    uint64_t root_pa;
    uint32_t ttbr_val;

    if (dart == NULL || !dart->initialized) {
        return APPLE_MEDIA_ERR_STATE;
    }
    if (sid >= dart->sid_count || sid >= 32u) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if (dart->four_level && (!dart->paged_mode || dart->l0_table == NULL || dart->l0_table_pa == 0ULL)) {
        return APPLE_MEDIA_ERR_STATE;
    }

    root_pa  = dart->four_level ? dart->l0_table_pa : dart->l1_table_pa;
    ttbr_val = apple_media_dart_encode_ttbr(dart->version, root_pa);
    if (ttbr_val == 0u) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    if (dart->version == APPLE_MEDIA_DART_T8110) {
        uint32_t tcr_val = AMED_DART_T8110_TCR_XLAT_EN |
                           (dart->four_level ? AMED_DART_T8110_TCR_FOUR_LEVEL : 0u);
        avd_mmio_w32(&dart->mmio, dart->mmio_bank,
                     AMED_DART_T8110_TTBR_BASE + (sid * 4u), ttbr_val);
        avd_mmio_w32(&dart->mmio, dart->mmio_bank,
                     AMED_DART_T8110_TCR_BASE + (sid * 4u), tcr_val);
        dart->enabled_sid_mask |= (1u << sid);
        avd_mmio_w32(&dart->mmio, dart->mmio_bank,
                     AMED_DART_T8110_ENABLE_STREAMS, dart->enabled_sid_mask);
    } else {
        avd_mmio_w32(&dart->mmio, dart->mmio_bank,
                     AMED_DART_T8020_TTBR_BASE + (sid * AMED_DART_T8020_TTBR_STRIDE), ttbr_val);
        avd_mmio_w32(&dart->mmio, dart->mmio_bank,
                     AMED_DART_T8020_TCR_BASE + (sid * 4u), AMED_DART_T8020_TCR_XLAT_EN);
        dart->enabled_sid_mask |= (1u << sid);
    }

    return apple_media_dart_flush_tlb(dart, sid);
}

apple_media_status_t apple_media_dart_flush_tlb(apple_media_dart_t *dart, uint32_t sid)
{
    if (dart == NULL || !dart->initialized) {
        return APPLE_MEDIA_ERR_STATE;
    }
    if (sid >= dart->sid_count) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    if (dart->version == APPLE_MEDIA_DART_T8110) {
        uint32_t cmd = AMED_DART_T8110_TLB_FLUSH_SID | (sid & AMED_DART_T8110_TLB_SID_MASK);
        avd_mmio_w32(&dart->mmio, dart->mmio_bank, AMED_DART_T8110_TLB_OP, cmd);
        for (uint32_t i = 0u; i < AMED_DART_TLB_POLL_MAX; ++i) {
            uint32_t st = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_T8110_TLB_OP);
            if (st == 0xFFFFFFFFu) {
                return APPLE_MEDIA_ERR_NO_HW;
            }
            if ((st & AMED_DART_T8110_TLB_BUSY) == 0u) {
                dart->tlb_flushes++;
                return APPLE_MEDIA_OK;
            }
            avd_udelay(&dart->mmio, 1u);
        }
        return APPLE_MEDIA_ERR_TIMEOUT;
    }

    avd_mmio_w32(&dart->mmio, dart->mmio_bank, AMED_DART_T8020_TLB_SIDMASK, (1u << sid));
    avd_mmio_w32(&dart->mmio, dart->mmio_bank, AMED_DART_T8020_TLB_OP, AMED_DART_T8020_TLB_OP_FLUSH);
    for (uint32_t i = 0u; i < AMED_DART_TLB_POLL_MAX; ++i) {
        uint32_t st = avd_mmio_r32(&dart->mmio, dart->mmio_bank, AMED_DART_T8020_TLB_OP);
        if (st == 0xFFFFFFFFu) {
            return APPLE_MEDIA_ERR_NO_HW;
        }
        if ((st & AMED_DART_T8020_TLB_OP_BUSY) == 0u) {
            dart->tlb_flushes++;
            return APPLE_MEDIA_OK;
        }
        avd_udelay(&dart->mmio, 1u);
    }
    return APPLE_MEDIA_ERR_TIMEOUT;
}

static bool dart_range_overlaps(const apple_media_dart_t *dart, uint64_t start, uint64_t size)
{
    uint64_t end = start + size;
    for (uint32_t i = 0u; i < AMED_DART_MAX_MAPPINGS; ++i) {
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

static apple_media_status_t dart_alloc_iova(const apple_media_dart_t *dart,
                                            uint64_t aligned_size,
                                            uint64_t *out_iova)
{
    uint64_t cursor = dart->iova_base;
    /* Guard page between allocations to catch DMA overruns */
    uint64_t guard = AMED_DART_PAGE_SIZE;

    while (cursor <= dart->iova_limit && (dart->iova_limit - cursor) >= aligned_size) {
        if (!dart_range_overlaps(dart, cursor, aligned_size)) {
            *out_iova = cursor;
            return APPLE_MEDIA_OK;
        }
        /* Advance past overlapping mapping */
        uint64_t next = cursor + AMED_DART_PAGE_SIZE;
        for (uint32_t i = 0u; i < AMED_DART_MAX_MAPPINGS; ++i) {
            if (!dart->mappings[i].in_use) {
                continue;
            }
            uint64_t m_start = dart->mappings[i].iova;
            uint64_t m_end   = m_start + dart->mappings[i].size;
            if (cursor < m_end && m_start < (cursor + aligned_size)) {
                if (m_end + guard > next) {
                    next = m_end + guard;
                }
            }
        }
        if (next <= cursor) {
            break;
        }
        cursor = next;
    }
    return APPLE_MEDIA_ERR_NO_MEMORY;
}

static apple_media_status_t dart_commit_mapping(apple_media_dart_t *dart,
                                                uint32_t sid,
                                                const uint64_t *page_pas,
                                                uint64_t contig_pa,
                                                uint32_t page_count,
                                                uint32_t prot,
                                                bool contiguous,
                                                uint64_t *iova_out)
{
    uint64_t size_bytes;
    uint64_t iova = 0ULL;
    uint32_t slot = AMED_DART_MAX_MAPPINGS;
    apple_media_status_t st;

    if (dart == NULL || !dart->initialized || iova_out == NULL || page_count == 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (sid >= dart->sid_count) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if ((prot & AMED_DART_PROT_RW) == 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    size_bytes = (uint64_t)page_count * (uint64_t)AMED_DART_PAGE_SIZE;

    for (uint32_t i = 0u; i < AMED_DART_MAX_MAPPINGS; ++i) {
        if (!dart->mappings[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == AMED_DART_MAX_MAPPINGS) {
        return APPLE_MEDIA_ERR_NO_MEMORY;
    }

    st = dart_alloc_iova(dart, size_bytes, &iova);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }

    /* Validate all PAs before mutating PTE table */
    for (uint32_t p = 0u; p < page_count; ++p) {
        uint64_t pa = contiguous
                      ? (contig_pa + ((uint64_t)p * (uint64_t)AMED_DART_PAGE_SIZE))
                      : page_pas[p];
        if ((pa & AMED_DART_PAGE_MASK) != 0ULL) {
            return APPLE_MEDIA_ERR_MISALIGNED;
        }
        if ((pa >> dart->pa_bits) != 0ULL) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
    }

    if (dart->paged_mode) {
        for (uint32_t p = 0u; p < page_count; ++p) {
            uint64_t cur = iova + ((uint64_t)p << AMED_DART_PAGE_SHIFT);
            uint64_t pa = contiguous
                          ? (contig_pa + ((uint64_t)p * (uint64_t)AMED_DART_PAGE_SIZE))
                          : page_pas[p];
            uint32_t l0_idx = 0u, l1_idx = 0u, l2_idx = 0u, l2_slot = 0u;
            uint64_t *l2_va;
            uint64_t l2_pa;
            if (!dart_paged_iova_to_indices(dart, cur, &l0_idx, &l1_idx, &l2_idx, &l2_slot)) {
                dart_paged_clear_pages(dart, iova, p);
                return APPLE_MEDIA_ERR_OUT_OF_RANGE;
            }
            (void)l0_idx;
            l2_va = dart->l2_tables + ((size_t)l2_slot * AMED_DART_ENTRIES_PER_TABLE);
            l2_pa = dart->l2_tables_pa + ((uint64_t)l2_slot * (uint64_t)AMED_DART_PAGE_SIZE);
            if ((dart->l1_table[l1_idx] & 1ULL) == 0ULL) {
                dart->l1_table[l1_idx] = apple_media_dart_encode_table_pte(dart->version, l2_pa);
            }
            l2_va[l2_idx] = apple_media_dart_encode_pte(dart->version, pa, prot);
        }
    } else if (dart->pte_table != NULL) {
        uint64_t base_idx = (iova - dart->iova_base) >> AMED_DART_PAGE_SHIFT;
        if (base_idx + (uint64_t)page_count > (uint64_t)dart->pte_count) {
            return APPLE_MEDIA_ERR_NO_MEMORY;
        }
        for (uint32_t p = 0u; p < page_count; ++p) {
            uint64_t pa = contiguous
                          ? (contig_pa + ((uint64_t)p * (uint64_t)AMED_DART_PAGE_SIZE))
                          : page_pas[p];
            dart->pte_table[base_idx + p] = apple_media_dart_encode_pte(dart->version, pa, prot);
        }
    }

    dart->mappings[slot].in_use     = true;
    dart->mappings[slot].sid        = sid;
    dart->mappings[slot].iova       = iova;
    dart->mappings[slot].pa_first   = contiguous ? contig_pa : page_pas[0];
    dart->mappings[slot].size       = size_bytes;
    dart->mappings[slot].page_count = page_count;
    dart->mappings[slot].prot       = prot;
    dart->mappings[slot].contiguous = contiguous;
    dart->active_mappings++;
    dart->mapped_bytes += size_bytes;

    st = apple_media_dart_flush_tlb(dart, sid);
    if (st != APPLE_MEDIA_OK) {
        /* Roll back cleanly on TLB flush timeout */
        if (dart->paged_mode) {
            dart_paged_clear_pages(dart, iova, page_count);
        } else if (dart->pte_table != NULL) {
            uint64_t base_idx = (iova - dart->iova_base) >> AMED_DART_PAGE_SHIFT;
            for (uint32_t p = 0u; p < page_count; ++p) {
                dart->pte_table[base_idx + p] = 0ULL;
            }
        }
        dart->mappings[slot].in_use = false;
        dart->active_mappings--;
        dart->mapped_bytes -= size_bytes;
        return st;
    }

    *iova_out = iova;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_media_dart_map(apple_media_dart_t *dart,
                                          uint32_t sid,
                                          uint64_t pa,
                                          uint64_t size,
                                          uint32_t prot,
                                          uint64_t *iova_out)
{
    uint64_t aligned;
    if (size == 0ULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    aligned = avd_align_up_u64(size, AMED_DART_PAGE_SIZE);
    if (aligned == 0ULL || (aligned >> AMED_DART_PAGE_SHIFT) > 0x100000ULL) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    return dart_commit_mapping(dart, sid, NULL, pa,
                               (uint32_t)(aligned >> AMED_DART_PAGE_SHIFT),
                               prot, true, iova_out);
}

apple_media_status_t apple_media_dart_map_sg(apple_media_dart_t *dart,
                                             uint32_t sid,
                                             const uint64_t *page_pas,
                                             uint32_t page_count,
                                             uint32_t prot,
                                             uint64_t *iova_out)
{
    if (page_pas == NULL || page_count == 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    return dart_commit_mapping(dart, sid, page_pas, 0ULL, page_count, prot, false, iova_out);
}

apple_media_status_t apple_media_dart_unmap(apple_media_dart_t *dart, uint64_t iova)
{
    if (dart == NULL || !dart->initialized) {
        return APPLE_MEDIA_ERR_STATE;
    }
    for (uint32_t i = 0u; i < AMED_DART_MAX_MAPPINGS; ++i) {
        if (!dart->mappings[i].in_use || dart->mappings[i].iova != iova) {
            continue;
        }
        uint32_t sid = dart->mappings[i].sid;
        if (dart->paged_mode) {
            dart_paged_clear_pages(dart, iova, dart->mappings[i].page_count);
        } else if (dart->pte_table != NULL) {
            uint64_t base_idx = (iova - dart->iova_base) >> AMED_DART_PAGE_SHIFT;
            for (uint32_t p = 0u; p < dart->mappings[i].page_count; ++p) {
                if ((base_idx + p) < (uint64_t)dart->pte_count) {
                    dart->pte_table[base_idx + p] = 0ULL;
                }
            }
        }
        dart->mapped_bytes -= dart->mappings[i].size;
        dart->active_mappings--;
        dart->mappings[i].in_use = false;
        return apple_media_dart_flush_tlb(dart, sid);
    }
    return APPLE_MEDIA_ERR_INVALID_HANDLE;
}

apple_media_status_t apple_media_dart_translate(const apple_media_dart_t *dart,
                                                uint32_t sid,
                                                uint64_t iova,
                                                uint64_t *pa_out)
{
    if (dart == NULL || !dart->initialized || pa_out == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < AMED_DART_MAX_MAPPINGS; ++i) {
        const apple_media_dart_mapping_t *m = &dart->mappings[i];
        if (!m->in_use || m->sid != sid) {
            continue;
        }
        if (iova >= m->iova && iova < (m->iova + m->size)) {
            uint64_t offset = iova - m->iova;
            if (dart->paged_mode) {
                uint64_t expected_root = dart->four_level ? dart->l0_table_pa : dart->l1_table_pa;
                uint32_t ttbr = apple_media_dart_encode_ttbr(dart->version, expected_root);
                uint64_t walk_root;
                uint32_t l1_idx;
                uint32_t l2_idx;
                uint64_t l2_pa;
                uint64_t delta;
                uint64_t l2_slot;
                uint64_t page_pa;

                if (ttbr == 0u) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                if (dart->version == APPLE_MEDIA_DART_T8110) {
                    walk_root = ((uint64_t)((ttbr >> AMED_DART_T8110_TTBR_SHIFT) & 0x0FFFFFFFu))
                                << AMED_DART_PAGE_SHIFT;
                } else {
                    walk_root = ((uint64_t)(ttbr & 0x7FFFFFFFu)) << 12u;
                }
                if (walk_root != expected_root) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                if (dart->four_level) {
                    uint32_t l0_idx = (uint32_t)((iova >> AMED_DART_L0_SHIFT) & AMED_DART_INDEX_MASK);
                    uint64_t l1_pa;
                    if (dart->l0_table == NULL) {
                        return APPLE_MEDIA_ERR_HW_FAULT;
                    }
                    l1_pa = apple_media_dart_decode_table_pte(dart->version, dart->l0_table[l0_idx]);
                    if (l1_pa == 0ULL || l1_pa != dart->l1_table_pa) {
                        return APPLE_MEDIA_ERR_HW_FAULT;
                    }
                }
                l1_idx = (uint32_t)((iova >> AMED_DART_L1_SHIFT) & AMED_DART_INDEX_MASK);
                l2_idx = (uint32_t)((iova >> AMED_DART_L2_SHIFT) & AMED_DART_INDEX_MASK);
                if (dart->l1_table == NULL) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                l2_pa = apple_media_dart_decode_table_pte(dart->version, dart->l1_table[l1_idx]);
                if (l2_pa == 0ULL || l2_pa < dart->l2_tables_pa) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                delta = l2_pa - dart->l2_tables_pa;
                if ((delta & AMED_DART_PAGE_MASK) != 0ULL) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                l2_slot = delta >> AMED_DART_PAGE_SHIFT;
                if (l2_slot >= (uint64_t)dart->l2_table_count) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                page_pa = apple_media_dart_decode_pte(
                    dart->version,
                    dart->l2_tables[((size_t)l2_slot * AMED_DART_ENTRIES_PER_TABLE) + l2_idx]);
                if (page_pa == 0ULL) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                *pa_out = page_pa | (iova & AMED_DART_PAGE_MASK);
                return APPLE_MEDIA_OK;
            }
            if (dart->pte_table != NULL) {
                uint64_t pte_idx = (iova - dart->iova_base) >> AMED_DART_PAGE_SHIFT;
                if (pte_idx >= (uint64_t)dart->pte_count) {
                    return APPLE_MEDIA_ERR_OUT_OF_RANGE;
                }
                uint64_t page_pa = apple_media_dart_decode_pte(dart->version,
                                                               dart->pte_table[pte_idx]);
                if (page_pa == 0ULL) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                *pa_out = page_pa | (iova & AMED_DART_PAGE_MASK);
                return APPLE_MEDIA_OK;
            }
            if (m->contiguous) {
                *pa_out = m->pa_first + offset;
                return APPLE_MEDIA_OK;
            }
            return APPLE_MEDIA_ERR_UNSUPPORTED;
        }
    }
    return APPLE_MEDIA_ERR_INVALID_HANDLE;
}

/* ==========================================================================
 * 2. Strict Bounds-Checked RBSP Bitreader (Zero UB, Zero Out-of-Bounds)
 * ========================================================================== */

/* Clean cached-byte RBSP bitreader */
typedef struct avd_rbsp_br {
    const uint8_t *data;
    size_t         len;
    size_t         byte_pos;
    uint8_t        cur_byte;
    uint8_t        bits_left;  /* 0..8 bits remaining in cur_byte */
    uint8_t        zero_count;
    bool           unescape;
    bool           overrun;
} avd_rbsp_br_t;

static void rbr_init(avd_rbsp_br_t *br, const uint8_t *data, size_t len, bool unescape)
{
    br->data       = data;
    br->len        = len;
    br->byte_pos   = 0u;
    br->cur_byte   = 0u;
    br->bits_left  = 0u;
    br->zero_count = 0u;
    br->unescape   = unescape;
    br->overrun    = false;
}

static bool rbr_refill(avd_rbsp_br_t *br)
{
    while (br->byte_pos < br->len) {
        uint8_t b = br->data[br->byte_pos++];
        if (br->unescape && br->zero_count >= 2u && b == 0x03u) {
            br->zero_count = 0u;
            continue;
        }
        if (b == 0x00u) {
            if (br->zero_count < 255u) {
                br->zero_count++;
            }
        } else {
            br->zero_count = 0u;
        }
        br->cur_byte  = b;
        br->bits_left = 8u;
        return true;
    }
    br->overrun = true;
    return false;
}

static uint32_t rbr_read_bits(avd_rbsp_br_t *br, uint32_t n)
{
    uint32_t val = 0u;
    if (n == 0u) {
        return 0u;
    }
    if (n > 32u || br->overrun) {
        br->overrun = true;
        return 0u;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        if (br->bits_left == 0u) {
            if (!rbr_refill(br)) {
                return 0u;
            }
        }
        br->bits_left--;
        val = (val << 1u) | (uint32_t)((br->cur_byte >> br->bits_left) & 1u);
    }
    return val;
}

static void rbr_skip_bits(avd_rbsp_br_t *br, uint32_t n)
{
    for (uint32_t i = 0u; i < n && !br->overrun; ++i) {
        (void)rbr_read_bits(br, 1u);
    }
}

static uint32_t rbr_read_ue(avd_rbsp_br_t *br)
{
    uint32_t zeros = 0u;
    while (!br->overrun && zeros < 31u) {
        if (rbr_read_bits(br, 1u) == 1u) {
            break;
        }
        zeros++;
    }
    if (br->overrun || zeros >= 31u) {
        br->overrun = true;
        return 0u;
    }
    if (zeros == 0u) {
        return 0u;
    }
    {
        uint32_t suffix = rbr_read_bits(br, zeros);
        if (br->overrun) {
            return 0u;
        }
        return ((1u << zeros) - 1u) + suffix;
    }
}

static int32_t rbr_read_se(avd_rbsp_br_t *br)
{
    uint32_t code = rbr_read_ue(br);
    if (br->overrun) {
        return 0;
    }
    if ((code & 1u) != 0u) {
        return (int32_t)((code + 1u) >> 1u);
    }
    return -(int32_t)(code >> 1u);
}

static bool rbr_has_more_bits(const avd_rbsp_br_t *br)
{
    return !br->overrun && (br->bits_left > 0u || br->byte_pos < br->len);
}

/* ==========================================================================
 * 3. Annex-B Scanner & H.264 / HEVC / VP9 Bitstream Parsers
 * ========================================================================== */

apple_media_status_t apple_avd_scan_annexb(const uint8_t *buf,
                                           size_t len,
                                           bool is_hevc,
                                           avd_nal_span_t *out_nals,
                                           uint32_t max_nals,
                                           uint32_t *out_count)
{
    uint32_t count = 0u;
    size_t i = 0u;

    if (buf == NULL || len < 4u || out_nals == NULL || max_nals == 0u || out_count == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    while (i + 3u < len && count < max_nals) {
        size_t sc_len = 0u;
        if (buf[i] == 0x00u && buf[i + 1u] == 0x00u && buf[i + 2u] == 0x01u) {
            sc_len = 3u;
        } else if (i + 4u < len &&
                   buf[i] == 0x00u && buf[i + 1u] == 0x00u &&
                   buf[i + 2u] == 0x00u && buf[i + 3u] == 0x01u) {
            sc_len = 4u;
        }
        if (sc_len == 0u) {
            i++;
            continue;
        }

        size_t nal_start = i + sc_len;
        if (nal_start >= len) {
            break;
        }
        /* Find next start code */
        size_t j = nal_start;
        while (j + 2u < len) {
            if (buf[j] == 0x00u && buf[j + 1u] == 0x00u &&
                (buf[j + 2u] == 0x01u || (j + 3u < len && buf[j + 2u] == 0x00u && buf[j + 3u] == 0x01u))) {
                break;
            }
            j++;
        }
        if (j + 2u >= len) {
            j = len;
        }
        /* Strip trailing zero padding bytes */
        size_t nal_end = j;
        while (nal_end > nal_start && buf[nal_end - 1u] == 0x00u) {
            nal_end--;
        }
        if (nal_end > nal_start) {
            uint8_t h0 = buf[nal_start];
            out_nals[count].offset = (uint32_t)nal_start;
            out_nals[count].length = (uint32_t)(nal_end - nal_start);
            if (is_hevc) {
                if ((nal_end - nal_start) < 2u) {
                    return APPLE_MEDIA_ERR_BITSTREAM;
                }
                out_nals[count].nal_type    = (uint8_t)((h0 >> 1u) & 0x3Fu);
                out_nals[count].nal_ref_idc = (uint8_t)(buf[nal_start + 1u] & 0x07u);
            } else {
                out_nals[count].nal_type    = (uint8_t)(h0 & 0x1Fu);
                out_nals[count].nal_ref_idc = (uint8_t)((h0 >> 5u) & 0x03u);
            }
            out_nals[count].reserved[0] = 0u;
            out_nals[count].reserved[1] = 0u;
            count++;
        }
        i = j;
    }

    *out_count = count;
    return (count > 0u) ? APPLE_MEDIA_OK : APPLE_MEDIA_ERR_BITSTREAM;
}

static void h264_skip_scaling_list(avd_rbsp_br_t *br, uint32_t size)
{
    int32_t last_scale = 8;
    int32_t next_scale = 8;
    for (uint32_t j = 0u; j < size && !br->overrun; ++j) {
        if (next_scale != 0) {
            int32_t delta = rbr_read_se(br);
            next_scale = (last_scale + delta + 256) % 256;
        }
        last_scale = (next_scale == 0) ? last_scale : next_scale;
    }
}

apple_media_status_t apple_avd_parse_h264_sps(const uint8_t *nal,
                                              size_t nal_len,
                                              avd_h264_sps_t *out_sps)
{
    avd_rbsp_br_t br;
    uint32_t sps_id;
    uint32_t log2_mfn_m4;
    uint32_t poc_type;
    uint32_t pic_w_mbs_m1;
    uint32_t pic_h_map_m1;
    uint32_t crop_flag;
    uint32_t crop_l = 0u, crop_r = 0u, crop_t = 0u, crop_b = 0u;

    if (nal == NULL || nal_len < 4u || out_sps == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if ((nal[0] & 0x1Fu) != AVD_H264_NAL_SPS || (nal[0] & 0x80u) != 0u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    avd_memzero(out_sps, sizeof(*out_sps));
    rbr_init(&br, nal + 1u, nal_len - 1u, true);

    out_sps->profile_idc      = (uint8_t)rbr_read_bits(&br, 8u);
    out_sps->constraint_flags = (uint8_t)rbr_read_bits(&br, 8u);
    out_sps->level_idc        = (uint8_t)rbr_read_bits(&br, 8u);
    sps_id                    = rbr_read_ue(&br);
    if (br.overrun || sps_id > 31u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_sps->sps_id            = (uint8_t)sps_id;
    out_sps->chroma_format_idc = 1u; /* Default 4:2:0 */
    out_sps->bit_depth_luma    = 8u;
    out_sps->bit_depth_chroma  = 8u;

    /* High profile family carries chroma format, bit depth, and optional scaling matrices */
    if (out_sps->profile_idc == 100u || out_sps->profile_idc == 110u ||
        out_sps->profile_idc == 122u || out_sps->profile_idc == 244u ||
        out_sps->profile_idc == 44u  || out_sps->profile_idc == 83u  ||
        out_sps->profile_idc == 86u  || out_sps->profile_idc == 118u ||
        out_sps->profile_idc == 128u) {
        uint32_t cf = rbr_read_ue(&br);
        if (br.overrun || cf > 3u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_sps->chroma_format_idc = (uint8_t)cf;
        if (cf == 3u) {
            (void)rbr_read_bits(&br, 1u); /* separate_colour_plane_flag */
        }
        uint32_t bd_l = rbr_read_ue(&br);
        uint32_t bd_c = rbr_read_ue(&br);
        if (br.overrun || bd_l > 6u || bd_c > 6u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_sps->bit_depth_luma   = (uint8_t)(8u + bd_l);
        out_sps->bit_depth_chroma = (uint8_t)(8u + bd_c);
        (void)rbr_read_bits(&br, 1u); /* qpprime_y_zero_transform_bypass_flag */
        if (rbr_read_bits(&br, 1u) != 0u) {
            uint32_t sl_cnt = (cf != 3u) ? 8u : 12u;
            for (uint32_t i = 0u; i < sl_cnt && !br.overrun; ++i) {
                if (rbr_read_bits(&br, 1u) != 0u) {
                    h264_skip_scaling_list(&br, (i < 6u) ? 16u : 64u);
                }
            }
        }
    }

    log2_mfn_m4 = rbr_read_ue(&br);
    poc_type    = rbr_read_ue(&br);
    if (br.overrun || log2_mfn_m4 > 12u || poc_type > 2u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_sps->log2_max_frame_num = (uint8_t)(log2_mfn_m4 + 4u);
    out_sps->poc_type           = (uint8_t)poc_type;

    if (poc_type == 0u) {
        uint32_t poc_m4 = rbr_read_ue(&br);
        if (br.overrun || poc_m4 > 12u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_sps->log2_max_poc_lsb = (uint8_t)(poc_m4 + 4u);
    } else if (poc_type == 1u) {
        (void)rbr_read_bits(&br, 1u);
        (void)rbr_read_se(&br);
        (void)rbr_read_se(&br);
        uint32_t cycle = rbr_read_ue(&br);
        if (br.overrun || cycle > 255u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        for (uint32_t i = 0u; i < cycle && !br.overrun; ++i) {
            (void)rbr_read_se(&br);
        }
    }

    {
        uint32_t refs = rbr_read_ue(&br);
        if (br.overrun || refs > 16u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_sps->max_num_ref_frames = (uint8_t)refs;
    }
    (void)rbr_read_bits(&br, 1u); /* gaps_in_frame_num_value_allowed_flag */

    pic_w_mbs_m1 = rbr_read_ue(&br);
    pic_h_map_m1 = rbr_read_ue(&br);
    out_sps->frame_mbs_only = (uint8_t)rbr_read_bits(&br, 1u);
    if (br.overrun || pic_w_mbs_m1 > 511u || pic_h_map_m1 > 511u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    if (out_sps->frame_mbs_only == 0u) {
        (void)rbr_read_bits(&br, 1u); /* mb_adaptive_frame_field_flag */
    }
    out_sps->direct_8x8_inference = (uint8_t)rbr_read_bits(&br, 1u);

    crop_flag = rbr_read_bits(&br, 1u);
    if (crop_flag != 0u) {
        crop_l = rbr_read_ue(&br);
        crop_r = rbr_read_ue(&br);
        crop_t = rbr_read_ue(&br);
        crop_b = rbr_read_ue(&br);
    }
    if (br.overrun) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    out_sps->mb_width  = pic_w_mbs_m1 + 1u;
    out_sps->mb_height = (pic_h_map_m1 + 1u) * (2u - (uint32_t)out_sps->frame_mbs_only);
    {
        uint32_t coded_w = out_sps->mb_width * 16u;
        uint32_t coded_h = out_sps->mb_height * 16u;
        uint32_t unit_x  = (out_sps->chroma_format_idc == 1u || out_sps->chroma_format_idc == 2u) ? 2u : 1u;
        uint32_t unit_y  = ((out_sps->chroma_format_idc == 1u) ? 2u : 1u) * (2u - (uint32_t)out_sps->frame_mbs_only);
        uint32_t sub_x   = (crop_l + crop_r) * unit_x;
        uint32_t sub_y   = (crop_t + crop_b) * unit_y;
        if (sub_x >= coded_w || sub_y >= coded_h) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_sps->width  = coded_w - sub_x;
        out_sps->height = coded_h - sub_y;
    }
    out_sps->valid = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_parse_h264_pps(const uint8_t *nal,
                                              size_t nal_len,
                                              uint8_t sps_chroma_format,
                                              avd_h264_pps_t *out_pps)
{
    avd_rbsp_br_t br;
    uint32_t pps_id, sps_id, slice_groups, l0, l1;
    int32_t init_qp_m26, chroma_qp;

    (void)sps_chroma_format;
    if (nal == NULL || nal_len < 2u || out_pps == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if ((nal[0] & 0x1Fu) != AVD_H264_NAL_PPS || (nal[0] & 0x80u) != 0u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    avd_memzero(out_pps, sizeof(*out_pps));
    rbr_init(&br, nal + 1u, nal_len - 1u, true);

    pps_id = rbr_read_ue(&br);
    sps_id = rbr_read_ue(&br);
    if (br.overrun || pps_id > 255u || sps_id > 31u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_pps->pps_id                      = (uint8_t)pps_id;
    out_pps->sps_id                      = (uint8_t)sps_id;
    out_pps->cabac_flag                  = (uint8_t)rbr_read_bits(&br, 1u);
    out_pps->bottom_field_pic_order_flag = (uint8_t)rbr_read_bits(&br, 1u);
    slice_groups                         = rbr_read_ue(&br);
    if (br.overrun || slice_groups > 0u) {
        /* FMO (num_slice_groups_minus1 > 0) is unsupported in hardware Baseline/Main/High decoders */
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    l0 = rbr_read_ue(&br);
    l1 = rbr_read_ue(&br);
    if (br.overrun || l0 > 31u || l1 > 31u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_pps->num_ref_idx_l0_active  = (uint8_t)(l0 + 1u);
    out_pps->num_ref_idx_l1_active  = (uint8_t)(l1 + 1u);
    out_pps->weighted_pred_flag     = (uint8_t)rbr_read_bits(&br, 1u);
    out_pps->weighted_bipred_idc    = (uint8_t)rbr_read_bits(&br, 2u);
    init_qp_m26                     = rbr_read_se(&br);
    (void)rbr_read_se(&br); /* pic_init_qs_minus26 */
    chroma_qp                       = rbr_read_se(&br);
    if (br.overrun || init_qp_m26 < -26 || init_qp_m26 > 25 || chroma_qp < -12 || chroma_qp > 12) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_pps->pic_init_qp            = (int8_t)(26 + init_qp_m26);
    out_pps->chroma_qp_index_offset = (int8_t)chroma_qp;
    out_pps->deblocking_filter_ctrl = (uint8_t)rbr_read_bits(&br, 1u);
    out_pps->constrained_intra_pred = (uint8_t)rbr_read_bits(&br, 1u);
    (void)rbr_read_bits(&br, 1u); /* redundant_pic_cnt_present_flag */
    if (br.overrun) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    /* Optional High-profile transform_8x8_mode_flag if more RBSP bits remain before trailing stop bit */
    if (rbr_has_more_bits(&br) && (br.byte_pos < br.len || br.bits_left > 1u)) {
        out_pps->transform_8x8_mode = (uint8_t)rbr_read_bits(&br, 1u);
    }
    out_pps->valid = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_parse_h264_slice_hdr(const uint8_t *nal,
                                                    size_t nal_len,
                                                    const avd_h264_sps_t *sps,
                                                    const avd_h264_pps_t *pps,
                                                    avd_h264_slice_hdr_t *out_slice)
{
    avd_rbsp_br_t br;
    uint8_t nal_type;
    uint32_t first_mb, stype, pps_id;

    if (nal == NULL || nal_len < 2u || sps == NULL || !sps->valid ||
        pps == NULL || !pps->valid || out_slice == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    nal_type = (uint8_t)(nal[0] & 0x1Fu);
    if ((nal_type != AVD_H264_NAL_SLICE && nal_type != AVD_H264_NAL_IDR_SLICE) ||
        (nal[0] & 0x80u) != 0u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    avd_memzero(out_slice, sizeof(*out_slice));
    rbr_init(&br, nal + 1u, nal_len - 1u, true);

    out_slice->is_idr      = (nal_type == AVD_H264_NAL_IDR_SLICE);
    out_slice->nal_ref_idc = (uint8_t)((nal[0] >> 5u) & 0x03u);

    first_mb = rbr_read_ue(&br);
    stype    = rbr_read_ue(&br);
    pps_id   = rbr_read_ue(&br);
    if (br.overrun || stype > 9u || pps_id != pps->pps_id) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    if (first_mb >= (sps->mb_width * sps->mb_height)) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    out_slice->first_mb_in_slice = first_mb;
    out_slice->slice_type        = (uint8_t)(stype % 5u);
    out_slice->pps_id            = (uint8_t)pps_id;
    out_slice->frame_num         = (uint16_t)rbr_read_bits(&br, sps->log2_max_frame_num);

    if (sps->frame_mbs_only == 0u) {
        if (rbr_read_bits(&br, 1u) != 0u) {
            (void)rbr_read_bits(&br, 1u);
        }
    }
    if (out_slice->is_idr) {
        uint32_t idr_id = rbr_read_ue(&br);
        if (br.overrun || idr_id > 65535u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_slice->idr_pic_id = (uint16_t)idr_id;
    }
    if (sps->poc_type == 0u) {
        out_slice->poc_lsb = (uint16_t)rbr_read_bits(&br, sps->log2_max_poc_lsb);
        if (pps->bottom_field_pic_order_flag != 0u) {
            (void)rbr_read_se(&br);
        }
    }
    if (br.overrun) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_slice->valid = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_parse_hevc_sps(const uint8_t *nal,
                                              size_t nal_len,
                                              avd_hevc_sps_t *out_sps)
{
    avd_rbsp_br_t br;
    uint8_t nal_type;
    uint32_t max_sub_m1;
    uint32_t sps_id, cf, w, h, conf_flag;
    uint32_t crop_l = 0u, crop_r = 0u, crop_t = 0u, crop_b = 0u;
    uint32_t bd_l, bd_c, poc_m4, min_cb_m3, diff_cb;

    if (nal == NULL || nal_len < 16u || out_sps == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    nal_type = (uint8_t)((nal[0] >> 1u) & 0x3Fu);
    if ((nal[0] & 0x80u) != 0u || nal_type != AVD_HEVC_NAL_SPS) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    avd_memzero(out_sps, sizeof(*out_sps));
    /* HEVC NAL header is 2 bytes */
    rbr_init(&br, nal + 2u, nal_len - 2u, true);

    out_sps->vps_id = (uint8_t)rbr_read_bits(&br, 4u);
    max_sub_m1      = rbr_read_bits(&br, 3u);
    (void)rbr_read_bits(&br, 1u); /* sps_temporal_id_nesting_flag */
    if (br.overrun || max_sub_m1 > 6u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_sps->max_sub_layers = (uint8_t)(max_sub_m1 + 1u);

    /* profile_tier_level(1, max_sub_m1) — ITU-T H.265 7.3.3 */
    (void)rbr_read_bits(&br, 2u); /* general_profile_space */
    out_sps->general_tier_flag   = (uint8_t)rbr_read_bits(&br, 1u);
    out_sps->general_profile_idc = (uint8_t)rbr_read_bits(&br, 5u);
    rbr_skip_bits(&br, 32u);      /* general_profile_compatibility_flag[32] */
    rbr_skip_bits(&br, 48u);      /* constraint indicators + reserved 44 bits */
    out_sps->general_level_idc   = (uint8_t)rbr_read_bits(&br, 8u);

    if (max_sub_m1 > 0u) {
        uint8_t sub_prof[8] = { 0u };
        uint8_t sub_lvl[8]  = { 0u };
        for (uint32_t i = 0u; i < max_sub_m1; ++i) {
            sub_prof[i] = (uint8_t)rbr_read_bits(&br, 1u);
            sub_lvl[i]  = (uint8_t)rbr_read_bits(&br, 1u);
        }
        for (uint32_t i = max_sub_m1; i < 8u; ++i) {
            rbr_skip_bits(&br, 2u);
        }
        for (uint32_t i = 0u; i < max_sub_m1; ++i) {
            if (sub_prof[i] != 0u) {
                rbr_skip_bits(&br, 88u);
            }
            if (sub_lvl[i] != 0u) {
                rbr_skip_bits(&br, 8u);
            }
        }
    }

    sps_id = rbr_read_ue(&br);
    cf     = rbr_read_ue(&br);
    if (br.overrun || sps_id > 15u || cf > 3u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_sps->sps_id            = (uint8_t)sps_id;
    out_sps->chroma_format_idc = (uint8_t)cf;
    if (cf == 3u) {
        (void)rbr_read_bits(&br, 1u); /* separate_colour_plane_flag */
    }

    w = rbr_read_ue(&br);
    h = rbr_read_ue(&br);
    if (br.overrun || w < 16u || w > 8192u || h < 16u || h > 4320u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_sps->coded_width  = w;
    out_sps->coded_height = h;

    conf_flag = rbr_read_bits(&br, 1u);
    if (conf_flag != 0u) {
        crop_l = rbr_read_ue(&br);
        crop_r = rbr_read_ue(&br);
        crop_t = rbr_read_ue(&br);
        crop_b = rbr_read_ue(&br);
    }

    bd_l   = rbr_read_ue(&br);
    bd_c   = rbr_read_ue(&br);
    poc_m4 = rbr_read_ue(&br);
    if (br.overrun || bd_l > 4u || bd_c > 4u || poc_m4 > 12u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_sps->bit_depth_luma   = (uint8_t)(8u + bd_l);
    out_sps->bit_depth_chroma = (uint8_t)(8u + bd_c);
    out_sps->log2_max_poc_lsb = (uint8_t)(4u + poc_m4);

    /* Skip sub_layer_ordering_info */
    {
        uint32_t ord_present = rbr_read_bits(&br, 1u);
        uint32_t start_i = (ord_present != 0u) ? 0u : max_sub_m1;
        for (uint32_t i = start_i; i <= max_sub_m1 && !br.overrun; ++i) {
            (void)rbr_read_ue(&br); /* max_dec_pic_buffering_minus1 */
            (void)rbr_read_ue(&br); /* max_num_reorder_pics */
            (void)rbr_read_ue(&br); /* max_latency_increase_plus1 */
        }
    }

    min_cb_m3 = rbr_read_ue(&br);
    diff_cb   = rbr_read_ue(&br);
    if (br.overrun || min_cb_m3 > 3u || (min_cb_m3 + 3u + diff_cb) > 6u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_sps->ctb_size = (uint8_t)(1u << (min_cb_m3 + 3u + diff_cb));

    {
        uint32_t sub_w = (cf == 1u || cf == 2u) ? 2u : 1u;
        uint32_t sub_h = (cf == 1u) ? 2u : 1u;
        uint32_t dx    = (crop_l + crop_r) * sub_w;
        uint32_t dy    = (crop_t + crop_b) * sub_h;
        if (dx >= w || dy >= h) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_sps->width  = w - dx;
        out_sps->height = h - dy;
    }
    out_sps->valid = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_parse_vp9_hdr(const uint8_t *frame,
                                             size_t frame_len,
                                             avd_vp9_frame_hdr_t *out_hdr)
{
    avd_rbsp_br_t br;
    uint32_t marker, prof_lo, prof_hi, prof;

    if (frame == NULL || frame_len < 6u || out_hdr == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    avd_memzero(out_hdr, sizeof(*out_hdr));
    /* VP9 uncompressed header does NOT use H.264/HEVC RBSP emulation prevention */
    rbr_init(&br, frame, frame_len, false);

    marker = rbr_read_bits(&br, 2u);
    if (marker != 2u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    prof_lo = rbr_read_bits(&br, 1u);
    prof_hi = rbr_read_bits(&br, 1u);
    prof    = (prof_hi << 1u) | prof_lo;
    if (prof == 3u) {
        if (rbr_read_bits(&br, 1u) != 0u) {
            return APPLE_MEDIA_ERR_BITSTREAM; /* reserved_zero */
        }
    }
    out_hdr->profile   = (uint8_t)prof;
    out_hdr->bit_depth = (prof >= 2u) ? 10u : 8u;

    if (rbr_read_bits(&br, 1u) != 0u) {
        out_hdr->show_existing_frame = true;
        out_hdr->frame_to_show_idx   = (uint8_t)rbr_read_bits(&br, 3u);
        if (br.overrun) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_hdr->valid = true;
        return APPLE_MEDIA_OK;
    }

    out_hdr->is_keyframe     = (rbr_read_bits(&br, 1u) == 0u);
    out_hdr->show_frame      = (rbr_read_bits(&br, 1u) != 0u);
    out_hdr->error_resilient = (rbr_read_bits(&br, 1u) != 0u);

    if (out_hdr->is_keyframe) {
        uint32_t sync0 = rbr_read_bits(&br, 8u);
        uint32_t sync1 = rbr_read_bits(&br, 8u);
        uint32_t sync2 = rbr_read_bits(&br, 8u);
        if (br.overrun || sync0 != 0x49u || sync1 != 0x83u || sync2 != 0x42u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        /* color_config() */
        if (prof >= 2u) {
            out_hdr->bit_depth = (rbr_read_bits(&br, 1u) != 0u) ? 12u : 10u;
        }
        out_hdr->color_space = (uint8_t)rbr_read_bits(&br, 3u);
        if (out_hdr->color_space != 7u) { /* != CS_RGB */
            (void)rbr_read_bits(&br, 1u); /* color_range */
            if (prof == 1u || prof == 3u) {
                (void)rbr_read_bits(&br, 2u); /* subsampling x/y */
                (void)rbr_read_bits(&br, 1u); /* reserved_zero */
            }
        } else if (prof == 1u || prof == 3u) {
            (void)rbr_read_bits(&br, 1u);
        }

        /* frame_size() */
        out_hdr->width  = rbr_read_bits(&br, 16u) + 1u;
        out_hdr->height = rbr_read_bits(&br, 16u) + 1u;
        if (br.overrun || out_hdr->width < 16u || out_hdr->width > 8192u ||
            out_hdr->height < 16u || out_hdr->height > 4320u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        /* render_size() */
        if (rbr_read_bits(&br, 1u) != 0u) {
            rbr_skip_bits(&br, 32u);
        }
    } else {
        if (!out_hdr->show_frame) {
            out_hdr->intra_only = (rbr_read_bits(&br, 1u) != 0u);
        }
        if (!out_hdr->error_resilient) {
            rbr_skip_bits(&br, 2u); /* reset_frame_context */
        }
        if (out_hdr->intra_only) {
            uint32_t sync0 = rbr_read_bits(&br, 8u);
            uint32_t sync1 = rbr_read_bits(&br, 8u);
            uint32_t sync2 = rbr_read_bits(&br, 8u);
            if (br.overrun || sync0 != 0x49u || sync1 != 0x83u || sync2 != 0x42u) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
            if (prof > 0u) {
                if (prof >= 2u) {
                    out_hdr->bit_depth = (rbr_read_bits(&br, 1u) != 0u) ? 12u : 10u;
                }
                out_hdr->color_space = (uint8_t)rbr_read_bits(&br, 3u);
                if (out_hdr->color_space != 7u) {
                    (void)rbr_read_bits(&br, 1u);
                    if (prof == 1u || prof == 3u) {
                        rbr_skip_bits(&br, 3u);
                    }
                } else if (prof == 1u || prof == 3u) {
                    (void)rbr_read_bits(&br, 1u);
                }
            }
            rbr_skip_bits(&br, 8u); /* refresh_frame_flags */
            out_hdr->width  = rbr_read_bits(&br, 16u) + 1u;
            out_hdr->height = rbr_read_bits(&br, 16u) + 1u;
            if (br.overrun) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
        }
    }

    out_hdr->valid = !br.overrun;
    return out_hdr->valid ? APPLE_MEDIA_OK : APPLE_MEDIA_ERR_BITSTREAM;
}

/* ==========================================================================
 * 3b. Freestanding AV1 OBU Scanner & Sequence/Frame/Tile-Group Parsers
 * ========================================================================== */

static uint32_t avd_av1_read_uvlc(avd_rbsp_br_t *br)
{
    uint32_t leading_zeros = 0u;
    while (!br->overrun && leading_zeros < 32u) {
        if (rbr_read_bits(br, 1u) != 0u) {
            break;
        }
        leading_zeros++;
    }
    if (br->overrun) {
        return 0u;
    }
    if (leading_zeros >= 32u) {
        return 0xFFFFFFFFu;
    }
    if (leading_zeros == 0u) {
        return 0u;
    }
    {
        uint32_t suffix = rbr_read_bits(br, leading_zeros);
        if (br->overrun) {
            return 0u;
        }
        return suffix + ((1u << leading_zeros) - 1u);
    }
}

static uint32_t avd_av1_tile_log2(uint32_t blk_size, uint32_t target)
{
    uint32_t k = 0u;
    while ((blk_size << k) < target && k < 16u) {
        k++;
    }
    return k;
}

static uint32_t avd_av1_read_ns(avd_rbsp_br_t *br, uint32_t n)
{
    uint32_t w = 0u;
    uint32_t m;
    uint32_t v;
    if (n <= 1u) {
        return 0u;
    }
    while ((1u << w) <= n && w < 31u) {
        w++;
    }
    m = (1u << w) - n;
    v = (w > 1u) ? rbr_read_bits(br, w - 1u) : 0u;
    if (v < m) {
        return v;
    }
    {
        uint32_t extra = rbr_read_bits(br, 1u);
        return (v << 1u) - m + extra;
    }
}

static void avd_av1_byte_align(avd_rbsp_br_t *br)
{
    br->bits_left = 0u;
}

apple_media_status_t apple_avd_decode_leb128(const uint8_t *buf,
                                             size_t len,
                                             size_t *bytes_read,
                                             uint64_t *out_val)
{
    uint64_t value = 0ULL;
    if (buf == NULL || bytes_read == NULL || out_val == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (len == 0u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    for (size_t i = 0u; i < 8u; ++i) {
        uint8_t byte;
        if (i >= len) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        byte = buf[i];
        value |= ((uint64_t)(byte & 0x7Fu) << (i * 7u));
        if ((byte & 0x80u) == 0u) {
            if (value > 0xFFFFFFFFULL) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
            *bytes_read = i + 1u;
            *out_val    = value;
            return APPLE_MEDIA_OK;
        }
    }
    return APPLE_MEDIA_ERR_BITSTREAM;
}

apple_media_status_t apple_avd_scan_av1_obus(const uint8_t *buf,
                                             size_t len,
                                             avd_obu_span_t *out_obus,
                                             uint32_t max_obus,
                                             uint32_t *out_count)
{
    size_t pos = 0u;
    uint32_t count = 0u;

    if (buf == NULL || len == 0u || out_obus == NULL || max_obus == 0u || out_count == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    *out_count = 0u;
    while (pos < len) {
        size_t hdr_off = pos;
        uint8_t hdr = buf[pos++];
        uint8_t forbidden = (hdr >> 7u) & 1u;
        uint8_t obu_type  = (hdr >> 3u) & 0x0Fu;
        bool has_ext      = ((hdr >> 2u) & 1u) != 0u;
        bool has_size     = ((hdr >> 1u) & 1u) != 0u;
        uint8_t tid = 0u;
        uint8_t sid = 0u;
        uint32_t payload_len = 0u;

        if (forbidden != 0u || obu_type == 0u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        if (has_ext) {
            uint8_t ext;
            if (pos >= len) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
            ext = buf[pos++];
            tid = (ext >> 5u) & 7u;
            sid = (ext >> 3u) & 3u;
        }
        if (has_size) {
            size_t leb_bytes = 0u;
            uint64_t obu_size = 0ULL;
            apple_media_status_t st = apple_avd_decode_leb128(buf + pos, len - pos,
                                                              &leb_bytes, &obu_size);
            if (st != APPLE_MEDIA_OK) {
                return st;
            }
            pos += leb_bytes;
            if (obu_size > (uint64_t)(len - pos)) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
            payload_len = (uint32_t)obu_size;
        } else {
            size_t rem = len - pos;
            if (rem > 0xFFFFFFFFu) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
            payload_len = (uint32_t)rem;
        }

        if (count < max_obus) {
            avd_obu_span_t *span = &out_obus[count];
            span->header_offset  = (uint32_t)hdr_off;
            span->payload_offset = (uint32_t)pos;
            span->payload_length = payload_len;
            span->obu_type       = obu_type;
            span->temporal_id    = tid;
            span->spatial_id     = sid;
            span->has_extension  = has_ext;
            span->has_size_field = has_size;
        }
        count++;
        pos += (size_t)payload_len;
    }

    if (count == 0u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    *out_count = (count < max_obus) ? count : max_obus;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_parse_av1_seq_hdr(const uint8_t *payload,
                                                 size_t len,
                                                 avd_av1_seq_hdr_t *out_seq)
{
    avd_rbsp_br_t br;
    uint32_t op_cnt;

    if (payload == NULL || out_seq == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    avd_memzero(out_seq, sizeof(*out_seq));
    if (len < 4u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    rbr_init(&br, payload, len, false);
    out_seq->seq_profile = (uint8_t)rbr_read_bits(&br, 3u);
    if (br.overrun || out_seq->seq_profile > 2u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_seq->still_picture                = (rbr_read_bits(&br, 1u) != 0u);
    out_seq->reduced_still_picture_header = (rbr_read_bits(&br, 1u) != 0u);

    if (out_seq->reduced_still_picture_header) {
        out_seq->seq_level_idx                  = (uint8_t)rbr_read_bits(&br, 5u);
        out_seq->seq_force_screen_content_tools = 2u;
        out_seq->seq_force_integer_mv           = 2u;
    } else {
        bool timing_info_present = (rbr_read_bits(&br, 1u) != 0u);
        bool init_disp_present;
        if (timing_info_present) {
            rbr_skip_bits(&br, 32u); /* num_units_in_display_tick */
            rbr_skip_bits(&br, 32u); /* time_scale */
            if (rbr_read_bits(&br, 1u) != 0u) { /* equal_picture_interval */
                (void)avd_av1_read_uvlc(&br);
            }
            out_seq->decoder_model_info_present = (rbr_read_bits(&br, 1u) != 0u);
            if (out_seq->decoder_model_info_present) {
                out_seq->buffer_delay_length = (uint8_t)(rbr_read_bits(&br, 5u) + 1u);
                rbr_skip_bits(&br, 32u); /* num_units_in_decoding_tick */
                rbr_skip_bits(&br, 10u); /* buffer_removal_time/frame_presentation_time lengths */
            }
        }
        init_disp_present = (rbr_read_bits(&br, 1u) != 0u);
        op_cnt = rbr_read_bits(&br, 5u) + 1u;
        for (uint32_t i = 0u; i < op_cnt && !br.overrun; ++i) {
            uint32_t op_idc = rbr_read_bits(&br, 12u);
            uint8_t lvl     = (uint8_t)rbr_read_bits(&br, 5u);
            uint8_t tier    = 0u;
            (void)op_idc;
            if (lvl > 7u) {
                tier = (uint8_t)rbr_read_bits(&br, 1u);
            }
            if (i == 0u) {
                out_seq->seq_level_idx = lvl;
                out_seq->seq_tier      = tier;
            }
            if (out_seq->decoder_model_info_present) {
                bool dm_present = (rbr_read_bits(&br, 1u) != 0u);
                if (i == 0u) {
                    out_seq->operating_decoder_model_present = dm_present;
                }
                if (dm_present) {
                    rbr_skip_bits(&br, (uint32_t)out_seq->buffer_delay_length * 2u + 1u);
                }
            }
            if (init_disp_present) {
                if (rbr_read_bits(&br, 1u) != 0u) {
                    rbr_skip_bits(&br, 4u);
                }
            }
        }
    }

    out_seq->frame_width_bits  = (uint8_t)(rbr_read_bits(&br, 4u) + 1u);
    out_seq->frame_height_bits = (uint8_t)(rbr_read_bits(&br, 4u) + 1u);
    out_seq->max_width         = rbr_read_bits(&br, out_seq->frame_width_bits) + 1u;
    out_seq->max_height        = rbr_read_bits(&br, out_seq->frame_height_bits) + 1u;
    if (br.overrun || out_seq->max_width < 16u || out_seq->max_width > 8192u ||
        out_seq->max_height < 16u || out_seq->max_height > 4320u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    if (!out_seq->reduced_still_picture_header) {
        out_seq->frame_id_numbers_present = (rbr_read_bits(&br, 1u) != 0u);
        if (out_seq->frame_id_numbers_present) {
            out_seq->delta_frame_id_length      = (uint8_t)(rbr_read_bits(&br, 4u) + 2u);
            out_seq->additional_frame_id_length = (uint8_t)(rbr_read_bits(&br, 3u) + 1u);
        }
    }

    out_seq->use_128x128_superblock = (rbr_read_bits(&br, 1u) != 0u);
    out_seq->enable_filter_intra      = (rbr_read_bits(&br, 1u) != 0u);
    out_seq->enable_intra_edge_filter = (rbr_read_bits(&br, 1u) != 0u);

    if (!out_seq->reduced_still_picture_header) {
        out_seq->enable_interintra_compound = (rbr_read_bits(&br, 1u) != 0u);
        out_seq->enable_masked_compound     = (rbr_read_bits(&br, 1u) != 0u);
        out_seq->enable_warped_motion       = (rbr_read_bits(&br, 1u) != 0u);
        out_seq->enable_dual_filter         = (rbr_read_bits(&br, 1u) != 0u);
        out_seq->enable_order_hint          = (rbr_read_bits(&br, 1u) != 0u);
        if (out_seq->enable_order_hint) {
            out_seq->enable_jnt_comp      = (rbr_read_bits(&br, 1u) != 0u);
            out_seq->enable_ref_frame_mvs = (rbr_read_bits(&br, 1u) != 0u);
        }
        if (rbr_read_bits(&br, 1u) != 0u) { /* seq_choose_screen_content_tools */
            out_seq->seq_force_screen_content_tools = 2u;
        } else {
            out_seq->seq_force_screen_content_tools = (uint8_t)rbr_read_bits(&br, 1u);
        }
        if (out_seq->seq_force_screen_content_tools > 0u) {
            if (rbr_read_bits(&br, 1u) != 0u) { /* seq_choose_integer_mv */
                out_seq->seq_force_integer_mv = 2u;
            } else {
                out_seq->seq_force_integer_mv = (uint8_t)rbr_read_bits(&br, 1u);
            }
        } else {
            out_seq->seq_force_integer_mv = 2u;
        }
        if (out_seq->enable_order_hint) {
            out_seq->order_hint_bits = (uint8_t)(rbr_read_bits(&br, 3u) + 1u);
        }
    }

    out_seq->enable_superres    = (rbr_read_bits(&br, 1u) != 0u);
    out_seq->enable_cdef        = (rbr_read_bits(&br, 1u) != 0u);
    out_seq->enable_restoration = (rbr_read_bits(&br, 1u) != 0u);

    /* color_config() */
    {
        bool high_bd = (rbr_read_bits(&br, 1u) != 0u);
        if (out_seq->seq_profile == 2u && high_bd) {
            out_seq->bit_depth = (rbr_read_bits(&br, 1u) != 0u) ? 12u : 10u;
        } else {
            out_seq->bit_depth = high_bd ? 10u : 8u;
        }
        if (out_seq->seq_profile == 1u) {
            out_seq->mono_chrome = false;
        } else {
            out_seq->mono_chrome = (rbr_read_bits(&br, 1u) != 0u);
        }
        if (rbr_read_bits(&br, 1u) != 0u) { /* color_description_present_flag */
            out_seq->color_primaries          = (uint8_t)rbr_read_bits(&br, 8u);
            out_seq->transfer_characteristics = (uint8_t)rbr_read_bits(&br, 8u);
            out_seq->matrix_coefficients      = (uint8_t)rbr_read_bits(&br, 8u);
        } else {
            out_seq->color_primaries          = 2u;
            out_seq->transfer_characteristics = 2u;
            out_seq->matrix_coefficients      = 2u;
        }
        if (out_seq->mono_chrome) {
            (void)rbr_read_bits(&br, 1u); /* color_range */
            out_seq->subsampling_x = true;
            out_seq->subsampling_y = true;
        } else if (out_seq->color_primaries == 1u &&
                   out_seq->transfer_characteristics == 13u &&
                   out_seq->matrix_coefficients == 0u) {
            out_seq->subsampling_x = false;
            out_seq->subsampling_y = false;
        } else {
            (void)rbr_read_bits(&br, 1u); /* color_range */
            if (out_seq->seq_profile == 0u) {
                out_seq->subsampling_x = true;
                out_seq->subsampling_y = true;
            } else if (out_seq->seq_profile == 1u) {
                out_seq->subsampling_x = false;
                out_seq->subsampling_y = false;
            } else if (out_seq->bit_depth == 12u) {
                out_seq->subsampling_x = (rbr_read_bits(&br, 1u) != 0u);
                out_seq->subsampling_y = out_seq->subsampling_x
                                         ? (rbr_read_bits(&br, 1u) != 0u) : false;
            } else {
                out_seq->subsampling_x = true;
                out_seq->subsampling_y = false;
            }
            if (out_seq->subsampling_x && out_seq->subsampling_y) {
                (void)rbr_read_bits(&br, 2u); /* chroma_sample_position */
            }
        }
        if (!out_seq->mono_chrome) {
            (void)rbr_read_bits(&br, 1u); /* separate_uv_delta_q */
        }
    }

    out_seq->film_grain_params_present = (rbr_read_bits(&br, 1u) != 0u);
    out_seq->valid = !br.overrun;
    return out_seq->valid ? APPLE_MEDIA_OK : APPLE_MEDIA_ERR_BITSTREAM;
}

static void avd_av1_parse_frame_size_and_render(avd_rbsp_br_t *br,
                                                const avd_av1_seq_hdr_t *seq,
                                                avd_av1_frame_hdr_t *hdr)
{
    if (hdr->frame_size_override_flag) {
        hdr->width  = rbr_read_bits(br, seq->frame_width_bits) + 1u;
        hdr->height = rbr_read_bits(br, seq->frame_height_bits) + 1u;
    } else {
        hdr->width  = seq->max_width;
        hdr->height = seq->max_height;
    }
    if (seq->enable_superres) {
        if (rbr_read_bits(br, 1u) != 0u) { /* use_superres */
            (void)rbr_read_bits(br, 3u);   /* coded_denom */
        }
    }
    if (rbr_read_bits(br, 1u) != 0u) { /* render_and_frame_size_different */
        hdr->render_width  = rbr_read_bits(br, 16u) + 1u;
        hdr->render_height = rbr_read_bits(br, 16u) + 1u;
    } else {
        hdr->render_width  = hdr->width;
        hdr->render_height = hdr->height;
    }
}

static bool avd_av1_parse_tile_info(avd_rbsp_br_t *br,
                                    const avd_av1_seq_hdr_t *seq,
                                    avd_av1_frame_hdr_t *hdr)
{
    uint32_t mi_cols = 2u * ((hdr->width + 7u) >> 3u);
    uint32_t mi_rows = 2u * ((hdr->height + 7u) >> 3u);
    uint32_t sb_cols = seq->use_128x128_superblock ? ((mi_cols + 31u) >> 5u) : ((mi_cols + 15u) >> 4u);
    uint32_t sb_rows = seq->use_128x128_superblock ? ((mi_rows + 31u) >> 5u) : ((mi_rows + 15u) >> 4u);
    uint32_t sb_shift = seq->use_128x128_superblock ? 5u : 4u;
    uint32_t max_tile_w_sb = 4096u >> (sb_shift + 2u);
    uint32_t max_tile_area_sb = (4096u * 2304u) >> (2u * sb_shift + 4u);
    uint32_t min_log2_cols = avd_av1_tile_log2(max_tile_w_sb, sb_cols);
    uint32_t max_log2_cols = avd_av1_tile_log2(1u, (sb_cols < 64u) ? sb_cols : 64u);
    uint32_t max_log2_rows = avd_av1_tile_log2(1u, (sb_rows < 64u) ? sb_rows : 64u);
    uint32_t min_log2_tiles = avd_av1_tile_log2(max_tile_area_sb, sb_rows * sb_cols);
    uint32_t cols_log2 = min_log2_cols;
    uint32_t rows_log2;

    if (min_log2_cols > min_log2_tiles) {
        min_log2_tiles = min_log2_cols;
    }

    if (rbr_read_bits(br, 1u) != 0u) { /* uniform_tile_spacing_flag */
        uint32_t tile_w_sb, tile_h_sb, start, cnt;
        while (cols_log2 < max_log2_cols && !br->overrun) {
            if (rbr_read_bits(br, 1u) == 0u) {
                break;
            }
            cols_log2++;
        }
        tile_w_sb = (sb_cols + (1u << cols_log2) - 1u) >> cols_log2;
        if (tile_w_sb == 0u) {
            tile_w_sb = 1u;
        }
        cnt = 0u;
        for (start = 0u; start < sb_cols; start += tile_w_sb) {
            cnt++;
        }
        hdr->tile_cols = (uint16_t)cnt;

        {
            uint32_t min_log2_rows = (min_log2_tiles > cols_log2) ? (min_log2_tiles - cols_log2) : 0u;
            rows_log2 = min_log2_rows;
            while (rows_log2 < max_log2_rows && !br->overrun) {
                if (rbr_read_bits(br, 1u) == 0u) {
                    break;
                }
                rows_log2++;
            }
            tile_h_sb = (sb_rows + (1u << rows_log2) - 1u) >> rows_log2;
            if (tile_h_sb == 0u) {
                tile_h_sb = 1u;
            }
            cnt = 0u;
            for (start = 0u; start < sb_rows; start += tile_h_sb) {
                cnt++;
            }
            hdr->tile_rows = (uint16_t)cnt;
        }
    } else {
        uint32_t widest_sb = 0u;
        uint32_t start = 0u;
        uint32_t cols = 0u;
        uint32_t rows = 0u;
        uint32_t max_h_sb;
        while (start < sb_cols && cols < 64u && !br->overrun) {
            uint32_t rem = sb_cols - start;
            uint32_t mw = (rem < max_tile_w_sb) ? rem : max_tile_w_sb;
            uint32_t w_sb = avd_av1_read_ns(br, mw) + 1u;
            if (w_sb > widest_sb) {
                widest_sb = w_sb;
            }
            start += w_sb;
            cols++;
        }
        if (cols == 0u || start < sb_cols) {
            return false;
        }
        if (min_log2_tiles > 0u) {
            max_h_sb = max_tile_area_sb / ((widest_sb > 0u) ? widest_sb : 1u);
        } else {
            max_h_sb = sb_rows;
        }
        if (max_h_sb == 0u) {
            max_h_sb = 1u;
        }
        start = 0u;
        while (start < sb_rows && rows < 64u && !br->overrun) {
            uint32_t rem = sb_rows - start;
            uint32_t mh = (rem < max_h_sb) ? rem : max_h_sb;
            uint32_t h_sb = avd_av1_read_ns(br, mh) + 1u;
            start += h_sb;
            rows++;
        }
        if (rows == 0u || start < sb_rows) {
            return false;
        }
        hdr->tile_cols = (uint16_t)cols;
        hdr->tile_rows = (uint16_t)rows;
        cols_log2 = avd_av1_tile_log2(1u, cols);
        rows_log2 = avd_av1_tile_log2(1u, rows);
    }

    hdr->tile_cols_log2 = (uint8_t)cols_log2;
    hdr->tile_rows_log2 = (uint8_t)rows_log2;
    if ((cols_log2 + rows_log2) > 0u) {
        (void)rbr_read_bits(br, cols_log2 + rows_log2); /* context_update_tile_id */
        hdr->tile_size_bytes = (uint8_t)(rbr_read_bits(br, 2u) + 1u);
    } else {
        hdr->tile_size_bytes = 0u;
    }
    return !br->overrun && hdr->tile_cols >= 1u && hdr->tile_rows >= 1u;
}

apple_media_status_t apple_avd_parse_av1_frame_hdr(const uint8_t *payload,
                                                   size_t len,
                                                   const avd_av1_seq_hdr_t *seq,
                                                   avd_av1_frame_hdr_t *out_hdr)
{
    avd_rbsp_br_t br;
    bool frame_is_intra;

    if (payload == NULL || seq == NULL || !seq->valid || out_hdr == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    avd_memzero(out_hdr, sizeof(*out_hdr));
    if (len < 2u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    rbr_init(&br, payload, len, false);
    if (seq->reduced_still_picture_header) {
        out_hdr->show_existing_frame = false;
        out_hdr->frame_type          = AVD_AV1_FRAME_KEY;
        out_hdr->is_keyframe         = true;
        out_hdr->intra_only          = true;
        out_hdr->show_frame          = true;
        out_hdr->showable_frame      = false;
        out_hdr->refresh_frame_flags = 0xFFu;
        frame_is_intra               = true;
    } else {
        out_hdr->show_existing_frame = (rbr_read_bits(&br, 1u) != 0u);
        if (out_hdr->show_existing_frame) {
            out_hdr->frame_to_show_map_idx = (uint8_t)rbr_read_bits(&br, 3u);
            if (seq->decoder_model_info_present && !seq->operating_decoder_model_present) {
                rbr_skip_bits(&br, 1u);
            }
            if (seq->frame_id_numbers_present) {
                rbr_skip_bits(&br, (uint32_t)seq->delta_frame_id_length +
                                   (uint32_t)seq->additional_frame_id_length);
            }
            if (br.overrun) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
            out_hdr->show_frame = true;
            out_hdr->width      = seq->max_width;
            out_hdr->height     = seq->max_height;
            out_hdr->tile_cols  = 1u;
            out_hdr->tile_rows  = 1u;
            avd_av1_byte_align(&br);
            out_hdr->header_bytes_consumed = (uint32_t)br.byte_pos;
            out_hdr->valid                 = true;
            return APPLE_MEDIA_OK;
        }

        out_hdr->frame_type  = (uint8_t)rbr_read_bits(&br, 2u);
        out_hdr->is_keyframe = (out_hdr->frame_type == AVD_AV1_FRAME_KEY);
        frame_is_intra       = (out_hdr->frame_type == AVD_AV1_FRAME_KEY ||
                                out_hdr->frame_type == AVD_AV1_FRAME_INTRA_ONLY);
        out_hdr->intra_only  = frame_is_intra;
        out_hdr->show_frame  = (rbr_read_bits(&br, 1u) != 0u);
        if (out_hdr->show_frame) {
            out_hdr->showable_frame = (out_hdr->frame_type != AVD_AV1_FRAME_KEY);
        } else {
            out_hdr->showable_frame = (rbr_read_bits(&br, 1u) != 0u);
        }

        if (out_hdr->frame_type == AVD_AV1_FRAME_SWITCH ||
            (out_hdr->frame_type == AVD_AV1_FRAME_KEY && out_hdr->show_frame)) {
            out_hdr->error_resilient_mode = true;
        } else {
            out_hdr->error_resilient_mode = (rbr_read_bits(&br, 1u) != 0u);
        }
        out_hdr->disable_cdf_update = (rbr_read_bits(&br, 1u) != 0u);

        if (seq->seq_force_screen_content_tools == 2u) {
            out_hdr->allow_screen_content_tools = (rbr_read_bits(&br, 1u) != 0u);
        } else {
            out_hdr->allow_screen_content_tools = (seq->seq_force_screen_content_tools != 0u);
        }
        if (out_hdr->allow_screen_content_tools) {
            if (seq->seq_force_integer_mv == 2u) {
                out_hdr->force_integer_mv = (rbr_read_bits(&br, 1u) != 0u);
            } else {
                out_hdr->force_integer_mv = (seq->seq_force_integer_mv != 0u);
            }
        } else {
            out_hdr->force_integer_mv = false;
        }

        if (seq->frame_id_numbers_present) {
            rbr_skip_bits(&br, (uint32_t)seq->delta_frame_id_length +
                               (uint32_t)seq->additional_frame_id_length);
        }
        if (out_hdr->frame_type == AVD_AV1_FRAME_SWITCH) {
            out_hdr->frame_size_override_flag = true;
        } else {
            out_hdr->frame_size_override_flag = (rbr_read_bits(&br, 1u) != 0u);
        }
        if (seq->enable_order_hint) {
            rbr_skip_bits(&br, seq->order_hint_bits);
        }
        if (!frame_is_intra && !out_hdr->error_resilient_mode) {
            (void)rbr_read_bits(&br, 3u); /* primary_ref_frame */
        }
        if (out_hdr->frame_type == AVD_AV1_FRAME_SWITCH ||
            (out_hdr->frame_type == AVD_AV1_FRAME_KEY && out_hdr->show_frame)) {
            out_hdr->refresh_frame_flags = 0xFFu;
        } else {
            out_hdr->refresh_frame_flags = (uint8_t)rbr_read_bits(&br, 8u);
        }
        if ((!frame_is_intra || out_hdr->refresh_frame_flags != 0xFFu) &&
            out_hdr->error_resilient_mode && seq->enable_order_hint) {
            rbr_skip_bits(&br, 8u * (uint32_t)seq->order_hint_bits);
        }
    }

    if (frame_is_intra) {
        avd_av1_parse_frame_size_and_render(&br, seq, out_hdr);
        if (out_hdr->allow_screen_content_tools) {
            (void)rbr_read_bits(&br, 1u); /* allow_intrabc */
        }
    } else {
        bool short_sig = seq->enable_order_hint ? (rbr_read_bits(&br, 1u) != 0u) : false;
        if (short_sig) {
            rbr_skip_bits(&br, 6u); /* last_frame_idx + gold_frame_idx */
        }
        for (uint32_t i = 0u; i < 7u; ++i) {
            if (!short_sig) {
                rbr_skip_bits(&br, 3u); /* ref_frame_idx */
            }
            if (seq->frame_id_numbers_present) {
                rbr_skip_bits(&br, seq->delta_frame_id_length);
            }
        }
        if (out_hdr->frame_size_override_flag && !out_hdr->error_resilient_mode) {
            bool found = false;
            for (uint32_t i = 0u; i < 7u; ++i) {
                if (rbr_read_bits(&br, 1u) != 0u) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                avd_av1_parse_frame_size_and_render(&br, seq, out_hdr);
            } else {
                out_hdr->width         = seq->max_width;
                out_hdr->height        = seq->max_height;
                out_hdr->render_width  = seq->max_width;
                out_hdr->render_height = seq->max_height;
            }
        } else {
            avd_av1_parse_frame_size_and_render(&br, seq, out_hdr);
        }
        if (!out_hdr->force_integer_mv) {
            (void)rbr_read_bits(&br, 1u); /* allow_high_precision_mv */
        }
        if (rbr_read_bits(&br, 1u) == 0u) { /* !is_filter_switchable */
            (void)rbr_read_bits(&br, 2u);
        }
        (void)rbr_read_bits(&br, 1u); /* is_motion_mode_switchable */
        if (!out_hdr->error_resilient_mode && seq->enable_ref_frame_mvs) {
            (void)rbr_read_bits(&br, 1u); /* use_ref_frame_mvs */
        }
    }

    if (!seq->reduced_still_picture_header && !out_hdr->disable_cdf_update) {
        (void)rbr_read_bits(&br, 1u); /* disable_frame_end_update_cdf */
    }

    if (br.overrun || out_hdr->width < 16u || out_hdr->width > 8192u ||
        out_hdr->height < 16u || out_hdr->height > 4320u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    if (!avd_av1_parse_tile_info(&br, seq, out_hdr)) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    avd_av1_byte_align(&br);
    out_hdr->header_bytes_consumed = (uint32_t)br.byte_pos;
    out_hdr->valid                 = !br.overrun;
    return out_hdr->valid ? APPLE_MEDIA_OK : APPLE_MEDIA_ERR_BITSTREAM;
}

apple_media_status_t apple_avd_parse_av1_tile_group(const uint8_t *payload,
                                                    size_t len,
                                                    const avd_av1_frame_hdr_t *hdr,
                                                    avd_av1_tile_group_t *out_tg)
{
    avd_rbsp_br_t br;
    uint32_t num_tiles;

    if (payload == NULL || hdr == NULL || !hdr->valid || out_tg == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    avd_memzero(out_tg, sizeof(*out_tg));
    if (len == 0u || hdr->tile_cols == 0u || hdr->tile_rows == 0u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    num_tiles = (uint32_t)hdr->tile_cols * (uint32_t)hdr->tile_rows;
    if (num_tiles == 0u || num_tiles > 4096u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_tg->num_tiles = (uint16_t)num_tiles;

    rbr_init(&br, payload, len, false);
    if (num_tiles > 1u) {
        out_tg->tile_start_and_end_present = (rbr_read_bits(&br, 1u) != 0u);
    }
    if (num_tiles == 1u || !out_tg->tile_start_and_end_present) {
        out_tg->tg_start = 0u;
        out_tg->tg_end   = (uint16_t)(num_tiles - 1u);
    } else {
        uint32_t tile_bits = (uint32_t)hdr->tile_cols_log2 + (uint32_t)hdr->tile_rows_log2;
        if (tile_bits == 0u || tile_bits > 16u) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        out_tg->tg_start = (uint16_t)rbr_read_bits(&br, tile_bits);
        out_tg->tg_end   = (uint16_t)rbr_read_bits(&br, tile_bits);
        if (br.overrun || out_tg->tg_start > out_tg->tg_end || out_tg->tg_end >= num_tiles) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
    }

    avd_av1_byte_align(&br);
    if (br.overrun || br.byte_pos > len) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    out_tg->payload_offset = (uint32_t)br.byte_pos;
    out_tg->payload_length = (uint32_t)(len - br.byte_pos);
    out_tg->valid          = true;
    return APPLE_MEDIA_OK;
}

/* ==========================================================================
 * 4. AVD CM3 Instruction Stream Builders (`cm3_h264`, `cm3_h265`, `cm3_vp9`)
 * ========================================================================== */

static bool avd_validate_job_io(const avd_decode_job_io_t *io, uint32_t width, bool is_10bit)
{
    uint32_t min_row;
    if (io == NULL || io->bitstream_iova == 0ULL || io->bitstream_len == 0u ||
        io->output_y_iova == 0ULL || io->output_uv_iova == 0ULL) {
        return false;
    }
    if (io->ref_count > APPLE_MEDIA_MAX_DPB_REFS) {
        return false;
    }
    if ((io->output_stride & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) != 0u) {
        return false;
    }
    min_row = is_10bit ? (width * 2u) : width;
    if (io->output_stride < min_row) {
        return false;
    }
    return true;
}

static void inst_push(avd_cm3_inst_stream_t *s, uint32_t word)
{
    if (s->word_count < AVD_CM3_MAX_INST_WORDS) {
        s->words[s->word_count++] = word;
    }
}

apple_media_status_t apple_avd_build_cm3_h264_inst(const avd_h264_sps_t *sps,
                                                   const avd_h264_pps_t *pps,
                                                   const avd_h264_slice_hdr_t *slice,
                                                   const avd_decode_job_io_t *io,
                                                   avd_cm3_inst_stream_t *out_inst)
{
    if (sps == NULL || !sps->valid || pps == NULL || !pps->valid ||
        slice == NULL || !slice->valid || out_inst == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!avd_validate_job_io(io, sps->width, (sps->bit_depth_luma > 8u) || io->output_p010)) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }

    avd_memzero(out_inst, sizeof(*out_inst));
    out_inst->codec = APPLE_MEDIA_CODEC_H264;

    /* Word 0..1: Header magic & codec/profile word */
    inst_push(out_inst, AVD_CM3_INST_MAGIC);
    inst_push(out_inst, ((uint32_t)APPLE_MEDIA_CODEC_H264 << 24u) |
                        ((uint32_t)sps->profile_idc << 16u) |
                        ((uint32_t)sps->level_idc << 8u) |
                        ((uint32_t)sps->bit_depth_luma & 0xFFu));
    /* Word 2..3: Coded MB dims + display dims */
    inst_push(out_inst, (sps->mb_width & 0xFFFFu) | ((sps->mb_height & 0xFFFFu) << 16u));
    inst_push(out_inst, (sps->width & 0xFFFFu) | ((sps->height & 0xFFFFu) << 16u));
    /* Word 4: SPS/PPS hardware flags */
    inst_push(out_inst, ((uint32_t)pps->cabac_flag << 0u) |
                        ((uint32_t)pps->transform_8x8_mode << 1u) |
                        ((uint32_t)pps->weighted_pred_flag << 2u) |
                        ((uint32_t)(pps->weighted_bipred_idc & 3u) << 3u) |
                        ((uint32_t)sps->frame_mbs_only << 5u) |
                        ((uint32_t)sps->direct_8x8_inference << 6u) |
                        ((uint32_t)pps->deblocking_filter_ctrl << 7u) |
                        ((uint32_t)pps->constrained_intra_pred << 8u) |
                        ((uint32_t)(sps->max_num_ref_frames & 0x1Fu) << 12u) |
                        ((uint32_t)(uint8_t)pps->pic_init_qp << 20u));
    /* Word 5: Slice descriptor */
    inst_push(out_inst, ((uint32_t)(slice->is_idr ? 1u : 0u) << 0u) |
                        ((uint32_t)(slice->slice_type & 7u) << 1u) |
                        ((uint32_t)(slice->nal_ref_idc & 3u) << 4u) |
                        ((uint32_t)slice->frame_num << 16u));
    inst_push(out_inst, ((uint32_t)slice->poc_lsb) | ((uint32_t)slice->idr_pic_id << 16u));
    /* Bitstream & output surface IOVAs */
    inst_push(out_inst, (uint32_t)(io->bitstream_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->bitstream_iova >> 32u));
    inst_push(out_inst, io->bitstream_len);
    inst_push(out_inst, io->output_stride | (io->output_p010 ? (1u << 31u) : 0u));
    inst_push(out_inst, (uint32_t)(io->output_y_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->output_y_iova >> 32u));
    inst_push(out_inst, (uint32_t)(io->output_uv_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->output_uv_iova >> 32u));
    inst_push(out_inst, (uint32_t)(io->ads_scratch_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->ads_scratch_iova >> 32u));
    /* DPB reference list */
    inst_push(out_inst, io->ref_count);
    for (uint32_t r = 0u; r < io->ref_count; ++r) {
        inst_push(out_inst, (uint32_t)(io->ref_iovas[r] & 0xFFFFFFFFULL));
        inst_push(out_inst, (uint32_t)(io->ref_iovas[r] >> 32u));
    }
    /* End-of-frame commit sentinel */
    inst_push(out_inst, AVD_CM3_INST_COMMIT_SENTINEL);
    out_inst->checksum = avd_fnv1a_words(out_inst->words, out_inst->word_count);
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_build_cm3_h265_inst(const avd_hevc_sps_t *sps,
                                                   const avd_decode_job_io_t *io,
                                                   avd_cm3_inst_stream_t *out_inst)
{
    bool is_10bit;
    if (sps == NULL || !sps->valid || out_inst == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    is_10bit = (sps->bit_depth_luma > 8u) || io->output_p010;
    if (!avd_validate_job_io(io, sps->width, is_10bit)) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }

    avd_memzero(out_inst, sizeof(*out_inst));
    out_inst->codec = APPLE_MEDIA_CODEC_HEVC;

    inst_push(out_inst, AVD_CM3_INST_MAGIC);
    inst_push(out_inst, ((uint32_t)APPLE_MEDIA_CODEC_HEVC << 24u) |
                        ((uint32_t)sps->general_profile_idc << 16u) |
                        ((uint32_t)sps->general_level_idc << 8u) |
                        ((uint32_t)sps->bit_depth_luma & 0xFFu));
    inst_push(out_inst, (sps->coded_width & 0xFFFFu) | ((sps->coded_height & 0xFFFFu) << 16u));
    inst_push(out_inst, (sps->width & 0xFFFFu) | ((sps->height & 0xFFFFu) << 16u));
    inst_push(out_inst, ((uint32_t)sps->ctb_size) |
                        ((uint32_t)sps->chroma_format_idc << 8u) |
                        ((uint32_t)sps->log2_max_poc_lsb << 12u) |
                        ((uint32_t)(is_10bit ? 1u : 0u) << 20u));
    inst_push(out_inst, ((uint32_t)((io->tile_cols > 0u) ? io->tile_cols : 1u)) |
                        ((uint32_t)((io->tile_rows > 0u) ? io->tile_rows : 1u) << 16u));
    inst_push(out_inst, (uint32_t)(io->bitstream_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->bitstream_iova >> 32u));
    inst_push(out_inst, io->bitstream_len);
    inst_push(out_inst, io->output_stride | (is_10bit ? (1u << 31u) : 0u));
    inst_push(out_inst, (uint32_t)(io->output_y_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->output_y_iova >> 32u));
    inst_push(out_inst, (uint32_t)(io->output_uv_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->output_uv_iova >> 32u));
    inst_push(out_inst, (uint32_t)(io->ads_scratch_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->ads_scratch_iova >> 32u));
    inst_push(out_inst, io->ref_count);
    for (uint32_t r = 0u; r < io->ref_count; ++r) {
        inst_push(out_inst, (uint32_t)(io->ref_iovas[r] & 0xFFFFFFFFULL));
        inst_push(out_inst, (uint32_t)(io->ref_iovas[r] >> 32u));
    }
    inst_push(out_inst, AVD_CM3_INST_COMMIT_SENTINEL);
    out_inst->checksum = avd_fnv1a_words(out_inst->words, out_inst->word_count);
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_build_cm3_vp9_inst(const avd_vp9_frame_hdr_t *hdr,
                                                  const avd_decode_job_io_t *io,
                                                  avd_cm3_inst_stream_t *out_inst)
{
    bool is_10bit;
    uint32_t w, h;
    if (hdr == NULL || !hdr->valid || out_inst == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    w        = (hdr->width > 0u) ? hdr->width : 64u;
    h        = (hdr->height > 0u) ? hdr->height : 64u;
    is_10bit = (hdr->bit_depth > 8u) || io->output_p010;
    if (!avd_validate_job_io(io, w, is_10bit)) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }

    avd_memzero(out_inst, sizeof(*out_inst));
    out_inst->codec = APPLE_MEDIA_CODEC_VP9;

    inst_push(out_inst, AVD_CM3_INST_MAGIC);
    inst_push(out_inst, ((uint32_t)APPLE_MEDIA_CODEC_VP9 << 24u) |
                        ((uint32_t)hdr->profile << 16u) |
                        ((uint32_t)hdr->bit_depth << 8u) |
                        ((uint32_t)hdr->color_space & 0x7u));
    inst_push(out_inst, (w & 0xFFFFu) | ((h & 0xFFFFu) << 16u));
    inst_push(out_inst, ((uint32_t)(hdr->is_keyframe ? 1u : 0u) << 0u) |
                        ((uint32_t)(hdr->show_frame ? 1u : 0u) << 1u) |
                        ((uint32_t)(hdr->error_resilient ? 1u : 0u) << 2u) |
                        ((uint32_t)(hdr->intra_only ? 1u : 0u) << 3u) |
                        ((uint32_t)hdr->tile_cols_log2 << 8u) |
                        ((uint32_t)hdr->tile_rows_log2 << 12u));
    inst_push(out_inst, (uint32_t)(io->bitstream_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->bitstream_iova >> 32u));
    inst_push(out_inst, io->bitstream_len);
    inst_push(out_inst, io->output_stride | (is_10bit ? (1u << 31u) : 0u));
    inst_push(out_inst, (uint32_t)(io->output_y_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->output_y_iova >> 32u));
    inst_push(out_inst, (uint32_t)(io->output_uv_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->output_uv_iova >> 32u));
    inst_push(out_inst, io->ref_count);
    for (uint32_t r = 0u; r < io->ref_count; ++r) {
        inst_push(out_inst, (uint32_t)(io->ref_iovas[r] & 0xFFFFFFFFULL));
        inst_push(out_inst, (uint32_t)(io->ref_iovas[r] >> 32u));
    }
    inst_push(out_inst, AVD_CM3_INST_COMMIT_SENTINEL);
    out_inst->checksum = avd_fnv1a_words(out_inst->words, out_inst->word_count);
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_build_cm3_av1_inst(const apple_media_soc_profile_t *soc,
                                                  const avd_av1_seq_hdr_t *seq,
                                                  const avd_av1_frame_hdr_t *hdr,
                                                  const avd_decode_job_io_t *io,
                                                  avd_cm3_inst_stream_t *out_inst)
{
    bool is_10bit;
    uint32_t tool_flags = 0u;
    uint32_t t_cols;
    uint32_t t_rows;

    if (soc == NULL || seq == NULL || !seq->valid || hdr == NULL || !hdr->valid || out_inst == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!soc->hw_av1_decode || soc->avd.avd_version < 4u) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    is_10bit = (seq->bit_depth > 8u) || io->output_p010;
    if (!avd_validate_job_io(io, hdr->width, is_10bit)) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }

    avd_memzero(out_inst, sizeof(*out_inst));
    out_inst->codec = APPLE_MEDIA_CODEC_AV1;

    if (seq->use_128x128_superblock) tool_flags |= (1u << 0u);
    if (seq->enable_cdef)            tool_flags |= (1u << 1u);
    if (seq->enable_restoration)     tool_flags |= (1u << 2u);
    if (seq->enable_warped_motion)   tool_flags |= (1u << 3u);
    if (seq->enable_order_hint)      tool_flags |= (1u << 4u);
    if (seq->film_grain_params_present) tool_flags |= (1u << 5u);
    if (hdr->is_keyframe)            tool_flags |= (1u << 6u);
    if (hdr->intra_only)             tool_flags |= (1u << 7u);
    if (hdr->show_frame)             tool_flags |= (1u << 8u);
    if (hdr->error_resilient_mode)   tool_flags |= (1u << 9u);
    if (hdr->allow_screen_content_tools) tool_flags |= (1u << 10u);
    if (hdr->force_integer_mv)       tool_flags |= (1u << 11u);
    if (is_10bit)                    tool_flags |= (1u << 12u);

    t_cols = (hdr->tile_cols > 0u) ? (uint32_t)hdr->tile_cols
                                   : ((io->tile_cols > 0u) ? (uint32_t)io->tile_cols : 1u);
    t_rows = (hdr->tile_rows > 0u) ? (uint32_t)hdr->tile_rows
                                   : ((io->tile_rows > 0u) ? (uint32_t)io->tile_rows : 1u);

    /* AVD v6 CM3 sequential AV1 command packet */
    inst_push(out_inst, AVD_CM3_INST_MAGIC);
    inst_push(out_inst, ((uint32_t)APPLE_MEDIA_CODEC_AV1 << 24u) |
                        ((uint32_t)(seq->seq_profile & 0x0Fu) << 16u) |
                        ((uint32_t)(soc->avd.avd_version & 0xFFu) << 8u) |
                        ((uint32_t)seq->bit_depth & 0xFFu));
    inst_push(out_inst, AVD_CM3_V6_AV1_CMD_TAG);
    inst_push(out_inst, (seq->max_width & 0xFFFFu) | ((seq->max_height & 0xFFFFu) << 16u));
    inst_push(out_inst, (hdr->width & 0xFFFFu) | ((hdr->height & 0xFFFFu) << 16u));
    inst_push(out_inst, tool_flags | ((uint32_t)hdr->refresh_frame_flags << 16u) |
                        ((uint32_t)(hdr->frame_type & 0x03u) << 24u));
    inst_push(out_inst, (t_cols & 0xFFFFu) | ((t_rows & 0xFFFFu) << 16u));
    inst_push(out_inst, (uint32_t)(io->bitstream_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->bitstream_iova >> 32u));
    inst_push(out_inst, io->bitstream_len);
    inst_push(out_inst, io->output_stride | (is_10bit ? (1u << 31u) : 0u));
    inst_push(out_inst, (uint32_t)(io->output_y_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->output_y_iova >> 32u));
    inst_push(out_inst, (uint32_t)(io->output_uv_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->output_uv_iova >> 32u));
    inst_push(out_inst, (uint32_t)(io->ads_scratch_iova & 0xFFFFFFFFULL));
    inst_push(out_inst, (uint32_t)(io->ads_scratch_iova >> 32u));
    inst_push(out_inst, io->ref_count);
    for (uint32_t r = 0u; r < io->ref_count; ++r) {
        inst_push(out_inst, (uint32_t)(io->ref_iovas[r] & 0xFFFFFFFFULL));
        inst_push(out_inst, (uint32_t)(io->ref_iovas[r] >> 32u));
    }
    inst_push(out_inst, AVD_CM3_INST_COMMIT_SENTINEL);
    out_inst->checksum = avd_fnv1a_words(out_inst->words, out_inst->word_count);
    return APPLE_MEDIA_OK;
}

/* ==========================================================================
 * 5. AVD Power-On, Firmware Load, Submission Ring & Watchdog Recovery
 * ========================================================================== */

apple_media_status_t apple_avd_init(apple_avd_engine_t *avd,
                                    const apple_media_soc_profile_t *soc,
                                    const apple_media_mmio_ops_t *mmio,
                                    uint64_t *dart_pte_table,
                                    size_t dart_pte_count,
                                    uint64_t dart_l1_pa)
{
    apple_media_status_t st;
    if (avd == NULL || soc == NULL || mmio == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    avd_memzero(avd, sizeof(*avd));
    avd->soc        = soc;
    avd->mmio       = *mmio;
    avd->state      = APPLE_AVD_STATE_OFF;
    avd->next_fence = 1ULL;

    st = apple_media_dart_init(&avd->dart, &soc->avd.dart, mmio,
                               APPLE_MEDIA_BANK_DART_AVD,
                               dart_pte_table, dart_pte_count, dart_l1_pa);
    return st;
}

apple_media_status_t apple_avd_power_on(apple_avd_engine_t *avd)
{
    apple_media_status_t st;
    if (avd == NULL || avd->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    /* 1. Power up PMGR chain: MMX -> AVD_SYS */
    st = apple_media_pmgr_power_chain(&avd->mmio, avd->soc->avd.pmgr,
                                      avd->soc->avd.pmgr_count, true);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }

    /* 2. Enable all active DART-AVD streams (SID 0: avd, SID 1: piodma, SID 2: adsbuf) */
    for (uint32_t i = 0u; i < avd->soc->avd.dart.active_sid_count; ++i) {
        st = apple_media_dart_enable_sid(&avd->dart, avd->soc->avd.dart.active_sids[i]);
        if (st != APPLE_MEDIA_OK) {
            return st;
        }
    }

    /* 3. Verify AVD CTRL bus is responsive before soft-resetting PIODMA/CTRL/MBOX */
    if (avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_STATUS) == 0xFFFFFFFFu) {
        return APPLE_MEDIA_ERR_NO_HW;
    }
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_CTRL, AVD_PIODMA_CTRL_RESET);
    avd_udelay(&avd->mmio, 5u);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_CTRL, AVD_PIODMA_CTRL_ENABLE);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_STAT,
                 AVD_PIODMA_IRQ_DONE | AVD_PIODMA_IRQ_ERR);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_MASK,
                 AVD_PIODMA_IRQ_DONE | AVD_PIODMA_IRQ_ERR);

    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_RESET, AVD_CTRL_RESET_SOFT);
    avd_udelay(&avd->mmio, 5u);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_RESET, 0u);

    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_CLEAR, AVD_MBOX_IRQ_ALL);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_MASK, AVD_MBOX_IRQ_ALL);

    avd->pending_mbox_stat   = 0u;
    avd->pending_flag_stat   = 0u;
    avd->pending_piodma_stat = 0u;
    avd->pending_ctrl_stat   = 0u;
    avd->state = avd->cm3_fw_loaded ? APPLE_AVD_STATE_READY : APPLE_AVD_STATE_POWERED;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_power_off(apple_avd_engine_t *avd)
{
    if (avd == NULL || avd->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_MASK, 0u);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_MASK, 0u);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_CLEAR, AVD_MBOX_IRQ_ALL);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_STAT,
                 AVD_PIODMA_IRQ_DONE | AVD_PIODMA_IRQ_ERR);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_CTRL, AVD_MBOX_CTRL_CM3_RESET);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_CTRL, 0u);
    avd->pending_mbox_stat   = 0u;
    avd->pending_flag_stat   = 0u;
    avd->pending_piodma_stat = 0u;
    avd->pending_ctrl_stat   = 0u;
    avd->state = APPLE_AVD_STATE_OFF;
    return apple_media_pmgr_power_chain(&avd->mmio, avd->soc->avd.pmgr,
                                        avd->soc->avd.pmgr_count, false);
}

apple_media_status_t apple_avd_load_cm3_firmware(apple_avd_engine_t *avd,
                                                 const uint32_t *fw_words,
                                                 uint32_t word_count)
{
    uint32_t byte_len;
    if (avd == NULL || avd->soc == NULL || fw_words == NULL || word_count == 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (avd->state == APPLE_AVD_STATE_OFF) {
        return APPLE_MEDIA_ERR_STATE;
    }
    if (word_count > (avd->soc->avd.code_size / 4u)) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    byte_len = word_count * 4u;

    /* Hold CM3 in reset while writing code RAM */
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_CTRL, AVD_MBOX_CTRL_CM3_RESET);
    for (uint32_t i = 0u; i < word_count; ++i) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CODE, i * 4u, fw_words[i]);
    }
    /* Release reset & boot CM3 */
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_CTRL, AVD_MBOX_CTRL_CM3_START);

    avd->cm3_fw_loaded = true;
    avd->cm3_fw_bytes  = byte_len;
    avd->state         = APPLE_AVD_STATE_READY;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_submit(apple_avd_engine_t *avd,
                                      uint32_t session_id,
                                      const avd_cm3_inst_stream_t *inst,
                                      uint64_t now_ms,
                                      uint64_t *out_fence)
{
    apple_avd_ring_entry_t *slot;
    uint64_t fence;

    if (avd == NULL || inst == NULL || out_fence == NULL || inst->word_count == 0u ||
        inst->word_count > AVD_CM3_MAX_INST_WORDS) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (avd->state != APPLE_AVD_STATE_READY) {
        return (avd->state == APPLE_AVD_STATE_FAULTED) ? APPLE_MEDIA_ERR_HW_FAULT : APPLE_MEDIA_ERR_STATE;
    }
    if (!apple_media_soc_supports_codec(avd->soc, inst->codec, APPLE_MEDIA_DIR_DECODE)) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    if (inst->words[0] != AVD_CM3_INST_MAGIC ||
        inst->words[inst->word_count - 1u] != AVD_CM3_INST_COMMIT_SENTINEL) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    if (avd->in_flight >= APPLE_AVD_RING_DEPTH) {
        return APPLE_MEDIA_ERR_BUSY;
    }

    /* Stream instructions sequentially through AVD CTRL single-register FIFO with bounded poll */
    for (uint32_t i = 0u; i < inst->word_count; ++i) {
        bool ready = false;
        for (uint32_t poll = 0u; poll < APPLE_AVD_CTRL_POLL_MAX; ++poll) {
            uint32_t st = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_STATUS);
            if (st == 0xFFFFFFFFu) {
                return APPLE_MEDIA_ERR_NO_HW;
            }
            if ((st & AVD_CTRL_STATUS_FAULT) != 0u) {
                return APPLE_MEDIA_ERR_HW_FAULT;
            }
            if ((st & AVD_CTRL_STATUS_FIFO_FULL) == 0u) {
                ready = true;
                break;
            }
            avd_udelay(&avd->mmio, 1u);
        }
        if (!ready) {
            return APPLE_MEDIA_ERR_TIMEOUT;
        }
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_CMD_FIFO, inst->words[i]);
    }

    fence = avd->next_fence++;
    slot  = &avd->ring[avd->head];
    slot->active         = true;
    slot->completed      = false;
    slot->failed         = false;
    slot->session_id     = session_id;
    slot->codec          = inst->codec;
    slot->fence          = fence;
    slot->submit_time_ms = now_ms;
    slot->inst_words     = inst->word_count;
    slot->inst_checksum  = inst->checksum;

    avd->head = (avd->head + 1u) % APPLE_AVD_RING_DEPTH;
    avd->in_flight++;
    avd->frames_submitted++;

    /* Ring CM3 mailbox doorbell with fence tag */
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_TX_MSG0,
                 (uint32_t)(fence & 0xFFFFFFFFULL));
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_TX_MSG1,
                 (uint32_t)(fence >> 32u));
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_DOORBELL, 1u);

    *out_fence = fence;
    return APPLE_MEDIA_OK;
}

bool apple_avd_ack_and_mask_irq(apple_avd_engine_t *avd)
{
    uint32_t mbox_raw;
    uint32_t flag_raw;
    uint32_t piodma_raw;
    uint32_t ctrl_raw;
    uint32_t mbox_stat;
    uint32_t flag_stat;
    uint32_t piodma_stat;
    uint32_t ctrl_stat;

    if (avd == NULL || avd->state == APPLE_AVD_STATE_OFF) {
        return false;
    }

    mbox_raw   = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_STAT);
    flag_raw   = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_FLAG_STAT);
    piodma_raw = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_STAT);
    ctrl_raw   = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_IRQ_STAT);

    mbox_stat   = (mbox_raw != 0xFFFFFFFFu) ? mbox_raw : 0u;
    flag_stat   = (flag_raw != 0xFFFFFFFFu) ? flag_raw : 0u;
    piodma_stat = (piodma_raw != 0xFFFFFFFFu) ? piodma_raw : 0u;
    ctrl_stat   = (ctrl_raw != 0xFFFFFFFFu) ? ctrl_raw : 0u;

    if (mbox_stat == 0u && flag_stat == 0u && piodma_stat == 0u && ctrl_stat == 0u) {
        return false;
    }

    /* Mask and W1C-acknowledge at DIRQL before queuing DPC so level-triggered SPIs cannot storm */
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_MASK, 0u);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_MASK, 0u);

    if (mbox_stat != 0u) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_CLEAR, mbox_stat);
    }
    if (flag_stat != 0u) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_FLAG_CLEAR, flag_stat);
    }
    if (piodma_stat != 0u) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_STAT, piodma_stat);
    }
    if (ctrl_stat != 0u) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_IRQ_CLEAR, ctrl_stat);
    }

    avd->pending_mbox_stat   |= mbox_stat;
    avd->pending_flag_stat   |= flag_stat;
    avd->pending_piodma_stat |= piodma_stat;
    avd->pending_ctrl_stat   |= ctrl_stat;
    return true;
}

apple_media_status_t apple_avd_handle_irq(apple_avd_engine_t *avd, uint32_t *out_completed)
{
    uint32_t mbox_raw;
    uint32_t flag_raw;
    uint32_t piodma_raw;
    uint32_t ctrl_raw;
    uint32_t mbox_hw;
    uint32_t flag_hw;
    uint32_t piodma_hw;
    uint32_t ctrl_hw;
    uint32_t mbox_stat;
    uint32_t flag_stat;
    uint32_t piodma_stat;
    uint32_t ctrl_stat;
    uint32_t completed = 0u;
    apple_media_status_t ret = APPLE_MEDIA_OK;

    if (avd == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    mbox_raw   = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_STAT);
    flag_raw   = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_FLAG_STAT);
    piodma_raw = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_STAT);
    ctrl_raw   = avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_IRQ_STAT);

    mbox_hw   = (mbox_raw != 0xFFFFFFFFu) ? mbox_raw : 0u;
    flag_hw   = (flag_raw != 0xFFFFFFFFu) ? flag_raw : 0u;
    piodma_hw = (piodma_raw != 0xFFFFFFFFu) ? piodma_raw : 0u;
    ctrl_hw   = (ctrl_raw != 0xFFFFFFFFu) ? ctrl_raw : 0u;

    if (mbox_hw != 0u) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_CLEAR, mbox_hw);
    }
    if (flag_hw != 0u) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_FLAG_CLEAR, flag_hw);
    }
    if (piodma_hw != 0u) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_STAT, piodma_hw);
    }
    if (ctrl_hw != 0u) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_IRQ_CLEAR, ctrl_hw);
    }

    mbox_stat   = avd->pending_mbox_stat   | mbox_hw;
    flag_stat   = avd->pending_flag_stat   | flag_hw;
    piodma_stat = avd->pending_piodma_stat | piodma_hw;
    ctrl_stat   = avd->pending_ctrl_stat   | ctrl_hw;

    avd->pending_mbox_stat   = 0u;
    avd->pending_flag_stat   = 0u;
    avd->pending_piodma_stat = 0u;
    avd->pending_ctrl_stat   = 0u;

    if (mbox_stat == 0u && flag_stat == 0u && piodma_stat == 0u && ctrl_stat == 0u) {
        if (out_completed != NULL) {
            *out_completed = 0u;
        }
        return APPLE_MEDIA_OK;
    }

    avd->irqs_serviced++;

    if ((flag_stat & AVD_MBOX_FLAG_DECODE_ERR) != 0u || (piodma_stat & AVD_PIODMA_IRQ_ERR) != 0u) {
        if (avd->in_flight > 0u) {
            apple_avd_ring_entry_t *e = &avd->ring[avd->tail];
            e->active    = false;
            e->failed    = true;
            e->completed = true;
            avd->completed_fence = e->fence;
            if (e->fence > avd->last_failed_fence) {
                avd->last_failed_fence = e->fence;
            }
            avd->tail = (avd->tail + 1u) % APPLE_AVD_RING_DEPTH;
            avd->in_flight--;
        }
        ret = APPLE_MEDIA_ERR_HW_FAULT;
        goto unmask_out;
    }

    if (((flag_stat & AVD_MBOX_FLAG_DECODE_DONE) != 0u ||
         (mbox_stat & (AVD_MBOX_IRQ_MBOX0 | AVD_MBOX_IRQ_FLAG0)) != 0u) &&
        avd->in_flight > 0u) {
        uint64_t rx_lo = (uint64_t)avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_RX_MSG0);
        uint64_t rx_hi = (uint64_t)avd_mmio_r32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_RX_MSG1);
        uint64_t target_fence = rx_lo | (rx_hi << 32u);

        while (avd->in_flight > 0u) {
            apple_avd_ring_entry_t *e = &avd->ring[avd->tail];
            if (target_fence != 0ULL && e->fence > target_fence) {
                break;
            }
            e->active    = false;
            e->completed = true;
            avd->completed_fence = e->fence;
            avd->tail = (avd->tail + 1u) % APPLE_AVD_RING_DEPTH;
            avd->in_flight--;
            avd->frames_completed++;
            avd->consec_resets = 0u;
            completed++;
            if (target_fence == 0ULL) {
                break; /* Complete one frame if RX_MSG fence register is unused */
            }
        }
    }

unmask_out:
    if (avd->state == APPLE_AVD_STATE_POWERED || avd->state == APPLE_AVD_STATE_READY) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_MASK,
                     AVD_PIODMA_IRQ_DONE | AVD_PIODMA_IRQ_ERR);
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_MASK, AVD_MBOX_IRQ_ALL);
    }
    if (out_completed != NULL) {
        *out_completed = completed;
    }
    return ret;
}

apple_media_status_t apple_avd_check_fence(const apple_avd_engine_t *avd,
                                           uint64_t fence,
                                           bool *out_signaled)
{
    if (avd == NULL || out_signaled == NULL || fence == 0ULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    *out_signaled = (avd->completed_fence >= fence);
    if (*out_signaled) {
        for (uint32_t i = 0u; i < APPLE_AVD_RING_DEPTH; ++i) {
            if (avd->ring[i].fence == fence && avd->ring[i].failed) {
                return APPLE_MEDIA_ERR_HW_FAULT;
            }
        }
        if (avd->last_failed_fence >= fence && avd->state == APPLE_AVD_STATE_FAULTED) {
            return APPLE_MEDIA_ERR_HW_FAULT;
        }
    }
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_watchdog_check(apple_avd_engine_t *avd, uint64_t now_ms)
{
    if (avd == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (avd->in_flight == 0u) {
        return APPLE_MEDIA_OK;
    }
    {
        const apple_avd_ring_entry_t *oldest = &avd->ring[avd->tail];
        if (oldest->active && now_ms >= oldest->submit_time_ms &&
            (now_ms - oldest->submit_time_ms) >= APPLE_AVD_WATCHDOG_TIMEOUT_MS) {
            return apple_avd_recover(avd);
        }
    }
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_avd_recover(apple_avd_engine_t *avd)
{
    apple_media_status_t st;
    if (avd == NULL || avd->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    avd->state = APPLE_AVD_STATE_RECOVERING;
    avd->watchdog_resets++;
    avd->consec_resets++;

    /* Drain all stuck in-flight ring entries as failed so waiting threads unblock */
    while (avd->in_flight > 0u) {
        apple_avd_ring_entry_t *e = &avd->ring[avd->tail];
        e->active    = false;
        e->failed    = true;
        e->completed = true;
        if (e->fence > avd->completed_fence) {
            avd->completed_fence = e->fence;
        }
        if (e->fence > avd->last_failed_fence) {
            avd->last_failed_fence = e->fence;
        }
        avd->tail = (avd->tail + 1u) % APPLE_AVD_RING_DEPTH;
        avd->in_flight--;
    }

    /* Hardware soft reset via AVD CTRL + PMGR AVD_SYS reset pulse */
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_RESET, AVD_CTRL_RESET_SOFT);
    avd_udelay(&avd->mmio, 10u);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_CTRL, AVD_REG_CTRL_RESET, 0u);
    if (avd->soc->avd.pmgr_count > 0u) {
        (void)apple_media_pmgr_reset_domain(&avd->mmio,
                                            &avd->soc->avd.pmgr[avd->soc->avd.pmgr_count - 1u]);
    }

    /* Flush DART-AVD TLBs for all active SIDs */
    for (uint32_t i = 0u; i < avd->soc->avd.dart.active_sid_count; ++i) {
        st = apple_media_dart_flush_tlb(&avd->dart, avd->soc->avd.dart.active_sids[i]);
        if (st != APPLE_MEDIA_OK) {
            avd->state = APPLE_AVD_STATE_FAULTED;
            return APPLE_MEDIA_ERR_HW_FAULT;
        }
    }

    /* Storm protection (matching AppleAgx TDR guard) */
    avd->pending_mbox_stat   = 0u;
    avd->pending_flag_stat   = 0u;
    avd->pending_piodma_stat = 0u;
    avd->pending_ctrl_stat   = 0u;
    if (avd->consec_resets >= APPLE_AVD_MAX_CONSEC_RESETS) {
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_MASK, 0u);
        avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_MASK, 0u);
        avd->state = APPLE_AVD_STATE_FAULTED;
        return APPLE_MEDIA_ERR_HW_FAULT;
    }

    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_PIODMA, AVD_REG_PIODMA_IRQ_MASK,
                 AVD_PIODMA_IRQ_DONE | AVD_PIODMA_IRQ_ERR);
    avd_mmio_w32(&avd->mmio, APPLE_MEDIA_BANK_AVD_MBOX, AVD_REG_MBOX_IRQ_MASK, AVD_MBOX_IRQ_ALL);
    avd->state = avd->cm3_fw_loaded ? APPLE_AVD_STATE_READY : APPLE_AVD_STATE_POWERED;
    return APPLE_MEDIA_ERR_TIMEOUT;
}
