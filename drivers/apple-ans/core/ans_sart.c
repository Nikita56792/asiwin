/* SPDX-License-Identifier: MIT */
/*
 * ans_sart.c - Apple SART v0/v2/v3/v4 window table management.
 */

#include "ans_sart.h"

static uint32_t sart_r32(const ans_sart_t *sart, uint32_t off)
{
    return sart->ops->read32(sart->ctx, ANS_BANK_SART, off);
}

static void sart_w32(ans_sart_t *sart, uint32_t off, uint32_t val)
{
    sart->ops->write32(sart->ctx, ANS_BANK_SART, off, val);
}

static bool sart_validate_region(uint32_t version, uint64_t paddr, uint64_t size,
                                 uint32_t *paddr_pages_out, uint32_t *size_pages_out)
{
    if ((paddr & ANS_SART_PAGE_MASK) != 0 || (size & ANS_SART_PAGE_MASK) != 0) {
        return false;
    }
    if (size > 0 && paddr > UINT64_MAX - size) {
        return false;
    }

    uint64_t paddr_pages = paddr >> ANS_SART_PAGE_SHIFT;
    uint64_t size_pages = size >> ANS_SART_PAGE_SHIFT;

    /* PADDR register is 32 bits wide after >> 12 (supports up to 44-bit PA / 16 TiB) */
    if (paddr_pages > UINT32_MAX) {
        return false;
    }

    uint64_t max_size_pages = 0;
    switch (version) {
    case 0u:
        max_size_pages = ANS_SART0_SIZE_MAX_PAGES;
        break;
    case 2u:
        max_size_pages = ANS_SART2_SIZE_MAX_PAGES;
        break;
    case 3u:
        max_size_pages = ANS_SART3_SIZE_MAX_PAGES;
        break;
    case 4u:
        max_size_pages = ANS_SART4_SIZE_MAX_PAGES;
        break;
    default:
        return false;
    }

    if (size_pages > max_size_pages) {
        return false;
    }

    *paddr_pages_out = (uint32_t)paddr_pages;
    *size_pages_out = (uint32_t)size_pages;
    return true;
}

bool ans_sart_init(ans_sart_t *sart, const ans_mmio_ops_t *ops, void *ctx, uint32_t version)
{
    if (!sart || !ans_mmio_ops_valid(ops)) {
        return false;
    }

    ans_memzero(sart, sizeof(*sart));
    sart->ops = ops;
    sart->ctx = ctx;
    sart->version = version;

    switch (version) {
    case 0u:
        sart->flags_allow   = ANS_SART0_FLAGS_ALLOW;
        sart->config_offset = ANS_SART0_CONFIG_OFFSET;
        sart->paddr_offset  = ANS_SART0_PADDR_OFFSET;
        break;
    case 2u:
        sart->flags_allow   = ANS_SART2_FLAGS_ALLOW;
        sart->config_offset = ANS_SART2_CONFIG_OFFSET;
        sart->paddr_offset  = ANS_SART2_PADDR_OFFSET;
        break;
    case 3u:
        sart->flags_allow   = ANS_SART3_FLAGS_ALLOW;
        sart->config_offset = ANS_SART3_CONFIG_OFFSET;
        sart->paddr_offset  = ANS_SART3_PADDR_OFFSET;
        sart->size_offset   = ANS_SART3_SIZE_OFFSET;
        break;
    case 4u:
        sart->flags_allow   = ANS_SART4_FLAGS_ALLOW;
        sart->config_offset = ANS_SART4_CONFIG_OFFSET;
        sart->paddr_offset  = ANS_SART4_PADDR_OFFSET;
        sart->size_offset   = ANS_SART4_SIZE_OFFSET;
        break;
    default:
        return false;
    }

    sart->initialized = true;

    for (uint32_t i = 0; i < ANS_SART_MAX_ENTRIES; i++) {
        ans_sart_entry_t entry;
        if (ans_sart_get_entry(sart, i, &entry) && entry.flags != 0) {
            sart->protected_mask |= (1u << i);
        }
    }

    return true;
}

bool ans_sart_get_entry(const ans_sart_t *sart, uint32_t index, ans_sart_entry_t *out)
{
    if (!sart || !sart->initialized || !out || index >= ANS_SART_MAX_ENTRIES) {
        return false;
    }

    uint32_t stride = index * 4u;
    uint32_t cfg = sart_r32(sart, sart->config_offset + stride);
    uint32_t pa_reg = sart_r32(sart, sart->paddr_offset + stride);

    out->paddr = (uint64_t)pa_reg << ANS_SART_PAGE_SHIFT;

    switch (sart->version) {
    case 0u:
        out->flags = (uint8_t)((cfg >> ANS_SART0_FLAGS_SHIFT) & ANS_SART0_FLAGS_MASK);
        out->size  = (uint64_t)(cfg & (uint32_t)ANS_SART0_SIZE_MAX_PAGES) << ANS_SART_PAGE_SHIFT;
        return true;
    case 2u:
        out->flags = (uint8_t)((cfg >> ANS_SART2_FLAGS_SHIFT) & ANS_SART2_FLAGS_MASK);
        out->size  = (uint64_t)(cfg & (uint32_t)ANS_SART2_SIZE_MAX_PAGES) << ANS_SART_PAGE_SHIFT;
        return true;
    case 3u:
    case 4u: {
        uint32_t sz_reg = sart_r32(sart, sart->size_offset + stride);
        out->flags = (uint8_t)(cfg & 0xffu);
        out->size  = (uint64_t)(sz_reg & (uint32_t)ANS_SART3_SIZE_MAX_PAGES) << ANS_SART_PAGE_SHIFT;
        return true;
    }
    default:
        return false;
    }
}

bool ans_sart_set_entry(ans_sart_t *sart, uint32_t index, uint8_t flags,
                        uint64_t paddr, uint64_t size)
{
    if (!sart || !sart->initialized || index >= ANS_SART_MAX_ENTRIES) {
        return false;
    }
    if (ans_sart_is_protected(sart, index)) {
        return false;
    }

    uint32_t paddr_pages = 0;
    uint32_t size_pages = 0;
    if (!sart_validate_region(sart->version, paddr, size, &paddr_pages, &size_pages)) {
        return false;
    }

    uint32_t stride = index * 4u;

    /*
     * Write address/size before enabling flags (or clear config first when disabling)
     * so hardware never observes a half-programmed active window.
     */
    if (flags == 0) {
        sart_w32(sart, sart->config_offset + stride, 0u);
        sart->ops->barrier(sart->ctx);
        sart_w32(sart, sart->paddr_offset + stride, 0u);
        if (sart->version >= 3u) {
            sart_w32(sart, sart->size_offset + stride, 0u);
        }
        sart->ops->barrier(sart->ctx);
        return true;
    }

    if (size == 0) {
        return false;
    }
    if (sart->version == 0u && (flags & ANS_SART0_FLAGS_MASK) == 0u) {
        return false;
    }

    switch (sart->version) {
    case 0u: {
        uint32_t cfg = (((uint32_t)flags & ANS_SART0_FLAGS_MASK) << ANS_SART0_FLAGS_SHIFT) |
                       (size_pages & (uint32_t)ANS_SART0_SIZE_MAX_PAGES);
        sart_w32(sart, sart->paddr_offset + stride, paddr_pages);
        sart->ops->barrier(sart->ctx);
        sart_w32(sart, sart->config_offset + stride, cfg);
        sart->ops->barrier(sart->ctx);
        return true;
    }
    case 2u: {
        uint32_t cfg = (((uint32_t)flags & ANS_SART2_FLAGS_MASK) << ANS_SART2_FLAGS_SHIFT) |
                       (size_pages & (uint32_t)ANS_SART2_SIZE_MAX_PAGES);
        sart_w32(sart, sart->paddr_offset + stride, paddr_pages);
        sart->ops->barrier(sart->ctx);
        sart_w32(sart, sart->config_offset + stride, cfg);
        sart->ops->barrier(sart->ctx);
        return true;
    }
    case 3u:
    case 4u:
        sart_w32(sart, sart->paddr_offset + stride, paddr_pages);
        sart_w32(sart, sart->size_offset + stride, size_pages);
        sart->ops->barrier(sart->ctx);
        sart_w32(sart, sart->config_offset + stride, (uint32_t)flags);
        sart->ops->barrier(sart->ctx);
        return true;
    default:
        return false;
    }
}

bool ans_sart_add_allowed(ans_sart_t *sart, uint64_t paddr, uint64_t size)
{
    if (!sart || !sart->initialized || size == 0) {
        return false;
    }

    uint32_t dummy_pa = 0;
    uint32_t dummy_sz = 0;
    if (!sart_validate_region(sart->version, paddr, size, &dummy_pa, &dummy_sz)) {
        return false;
    }

    for (uint32_t i = 0; i < ANS_SART_MAX_ENTRIES; i++) {
        if (ans_sart_is_protected(sart, i)) {
            continue;
        }
        ans_sart_entry_t entry;
        if (!ans_sart_get_entry(sart, i, &entry)) {
            return false;
        }
        if (entry.flags != 0) {
            continue;
        }
        return ans_sart_set_entry(sart, i, sart->flags_allow, paddr, size);
    }

    return false;
}

bool ans_sart_remove_allowed(ans_sart_t *sart, uint64_t paddr, uint64_t size)
{
    if (!sart || !sart->initialized || size == 0) {
        return false;
    }

    for (uint32_t i = 0; i < ANS_SART_MAX_ENTRIES; i++) {
        if (ans_sart_is_protected(sart, i)) {
            continue;
        }
        ans_sart_entry_t entry;
        if (!ans_sart_get_entry(sart, i, &entry)) {
            return false;
        }
        if (entry.flags == 0) {
            continue;
        }
        if (entry.paddr == paddr && entry.size == size) {
            return ans_sart_set_entry(sart, i, 0u, 0ULL, 0ULL);
        }
    }

    return false;
}
