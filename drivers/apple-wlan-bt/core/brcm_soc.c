/* SPDX-License-Identifier: MIT */
/*
 * brcm_soc.c - Broadcom BCM4387 / BCM4388 / BCM4378 Apple Silicon PCIe SoC
 *              table, backplane MMIO/config helpers, ARMCR4/ARMCA7 reset
 *              sequences, and 16 KiB DART-safe DMA pool implementation.
 */

#include "brcm_soc.h"

/* ==========================================================================
 * Multi-SoC Broadcom Apple Silicon Chip Table
 * ========================================================================== */

static const brcm_chip_profile_t g_brcm_chip_profiles[] = {
    /* BCM4388 WLAN (14e4:4434): Apple M2 / M3 / M4 (Mac16,5 / Mac16,13) */
    {
        .vendor_id       = BRCM_PCI_VENDOR_ID,
        .device_id       = BRCM_PCI_DEV_BCM4388_WLAN,
        .chip_id         = BRCM_CHIP_ID_4388,
        .default_rev     = 2U,
        .func            = BRCM_FUNC_WLAN,
        .cpu_type        = BRCM_CPU_ARMCA7,
        .name            = "Broadcom BCM4388 Wi-Fi 6E WLAN (Apple M2/M3/M4)",
        .fw_prefix       = "brcmfmac4388c2-pcie",
        .bar0_min_size   = BRCM_T6041_WLAN_BAR0_SIZE, /* 64 KiB */
        .bar2_min_size   = 0x400000U,  /* >= 4 MiB (16 MiB BAR2 on Apple Silicon; RAM 0x200000..0x4E0000) */
        .cc_base         = 0x18000000U,
        .arm_core_base   = 0x18020000U,
        .arm_wrap_base   = 0x18120000U,
        .pcie2_core_base = 0x18001000U,
        .pcie2_wrap_base = 0x18101000U,
        .tcm_base        = 0x00200000U,
        .tcm_size        = 0x002E0000U, /* 2.875 MiB TCM (overridden by SYSMEM EROM probe) */
        .fw_load_offset  = 0x00000000U,
        .max_flowrings   = 256U
    },
    /* BCM4387 C2 WLAN (14e4:4433): Apple M2 Air (Mac14,2 / T8112) & M1/M2 Pro/Max */
    {
        .vendor_id       = BRCM_PCI_VENDOR_ID,
        .device_id       = BRCM_PCI_DEV_BCM4387_WLAN,
        .chip_id         = BRCM_CHIP_ID_4387,
        .default_rev     = 7U, /* C2 (upstream Linux brcmfmac pcie.c) */
        .func            = BRCM_FUNC_WLAN,
        .cpu_type        = BRCM_CPU_ARMCR4, /* Real BCM4387 C2 is ARM CR4 (0x83E), NOT CA7! */
        .name            = "Broadcom BCM4387 C2 Wi-Fi 6E WLAN (Apple M2 Air/Pro/Max)",
        .fw_prefix       = "brcmfmac4387c2-pcie",
        .bar0_min_size   = 0x10000U,   /* 64 KiB */
        .bar2_min_size   = 0x400000U,  /* >= 4 MiB (16 MiB on M2; RAM at 0x740000 + ~2.375 MiB) */
        .cc_base         = 0x18000000U,
        .arm_core_base   = 0x18002000U,
        .arm_wrap_base   = 0x18102000U,
        .pcie2_core_base = 0x18003000U,
        .pcie2_wrap_base = 0x18103000U,
        .tcm_base        = 0x00740000U, /* Linux brcmf_chip_tcm_rambase(4387) = 0x740000 */
        .tcm_size        = 0x00260000U, /* Default 2.375 MiB TCM (overridden by ARMCR4 probe) */
        .fw_load_offset  = 0x00000000U,
        .max_flowrings   = 256U
    },
    /* BCM4378 B1 WLAN (14e4:4425): Apple M1 / M1 Pro / M1 Max */
    {
        .vendor_id       = BRCM_PCI_VENDOR_ID,
        .device_id       = BRCM_PCI_DEV_BCM4378_WLAN,
        .chip_id         = BRCM_CHIP_ID_4378,
        .default_rev     = 3U, /* B1 */
        .func            = BRCM_FUNC_WLAN,
        .cpu_type        = BRCM_CPU_ARMCR4,
        .name            = "Broadcom BCM4378 B1 Wi-Fi 6 WLAN (Apple M1)",
        .fw_prefix       = "brcmfmac4378b1-pcie",
        .bar0_min_size   = 0x8000U,    /* 32 KiB */
        .bar2_min_size   = 0x400000U,  /* >= 4 MiB */
        .cc_base         = 0x18000000U,
        .arm_core_base   = 0x18002000U,
        .arm_wrap_base   = 0x18102000U,
        .pcie2_core_base = 0x18003000U,
        .pcie2_wrap_base = 0x18103000U,
        .tcm_base        = 0x00352000U, /* Linux brcmf_chip_tcm_rambase(4378) = 0x352000 */
        .tcm_size        = 0x00170000U, /* 1.4375 MiB TCM */
        .fw_load_offset  = 0x00000000U,
        .max_flowrings   = 128U
    },
    /* BCM4388 Bluetooth PCIe (14e4:5F72): Apple M2 / M3 / M4 (Mac16,5 / Mac16,13) */
    {
        .vendor_id       = BRCM_PCI_VENDOR_ID,
        .device_id       = BRCM_PCI_DEV_BCM4388_BT,
        .chip_id         = BRCM_CHIP_ID_4388,
        .default_rev     = 2U,
        .func            = BRCM_FUNC_BT,
        .cpu_type        = BRCM_CPU_NONE,
        .name            = "Broadcom BCM4388 Bluetooth PCIe (Apple M2/M3/M4)",
        .fw_prefix       = "brcmbt4388c2-apple",
        .bar0_min_size   = BRCM_T6041_BT_BAR0_SIZE, /* 32 KiB */
        .bar2_min_size   = 0x100000U,  /* >= 1 MiB (4 MiB / 16 MiB on Apple Silicon) */
        .cc_base         = 0x18000000U,
        .arm_core_base   = 0U,
        .arm_wrap_base   = 0U,
        .pcie2_core_base = BRCM_BT_BAR0_WINDOW1_4387, /* 0x18002000 (hci_bcm4377.c) */
        .pcie2_wrap_base = BRCM_BT_BAR0_WINDOW2_4387, /* 0x18109000 */
        .tcm_base        = 0U,
        .tcm_size        = 0x00100000U,
        .fw_load_offset  = 0U,
        .max_flowrings   = 0U
    },
    /* BCM4387 Bluetooth PCIe (14e4:5F71): Apple M2 Air (Mac14,2) & M1/M2 Pro/Max */
    {
        .vendor_id       = BRCM_PCI_VENDOR_ID,
        .device_id       = BRCM_PCI_DEV_BCM4387_BT,
        .chip_id         = BRCM_CHIP_ID_4387,
        .default_rev     = 5U,
        .func            = BRCM_FUNC_BT,
        .cpu_type        = BRCM_CPU_NONE,
        .name            = "Broadcom BCM4387 Bluetooth PCIe (Apple M2 Air/Pro/Max)",
        .fw_prefix       = "brcmbt4387c2-apple",
        .bar0_min_size   = 0x8000U,
        .bar2_min_size   = 0x100000U,
        .cc_base         = 0x18000000U,
        .arm_core_base   = 0U,
        .arm_wrap_base   = 0U,
        .pcie2_core_base = BRCM_BT_BAR0_WINDOW1_4387, /* 0x18002000 (hci_bcm4377.c) */
        .pcie2_wrap_base = BRCM_BT_BAR0_WINDOW2_4387, /* 0x18109000 */
        .tcm_base        = 0U,
        .tcm_size        = 0x00100000U,
        .fw_load_offset  = 0U,
        .max_flowrings   = 0U
    },
    /* BCM4378 Bluetooth PCIe (14e4:5F69): Apple M1 */
    {
        .vendor_id       = BRCM_PCI_VENDOR_ID,
        .device_id       = BRCM_PCI_DEV_BCM4378_BT,
        .chip_id         = BRCM_CHIP_ID_4378,
        .default_rev     = 3U,
        .func            = BRCM_FUNC_BT,
        .cpu_type        = BRCM_CPU_NONE,
        .name            = "Broadcom BCM4378 Bluetooth PCIe (Apple M1)",
        .fw_prefix       = "brcmbt4378b1-apple",
        .bar0_min_size   = 0x8000U,
        .bar2_min_size   = 0x100000U,
        .cc_base         = 0x18000000U,
        .arm_core_base   = 0U,
        .arm_wrap_base   = 0U,
        .pcie2_core_base = BRCM_BT_BAR0_WINDOW1_4387, /* 0x18002000 (hci_bcm4377.c) */
        .pcie2_wrap_base = BRCM_BT_BAR0_WINDOW2_4378, /* 0x1810A000 */
        .tcm_base        = 0U,
        .tcm_size        = 0x00100000U,
        .fw_load_offset  = 0U,
        .max_flowrings   = 0U
    }
};

/* ==========================================================================
 * 16 KiB DART-Safe DMA Pool Allocator
 * ========================================================================== */

brcm_status_t brcm_dma_pool_init(brcm_dma_pool_t *pool,
                                 void            *base_vaddr,
                                 uint64_t         base_iova,
                                 size_t           total_size)
{
    if (pool == NULL || base_vaddr == NULL || base_iova == 0ULL || total_size < BRCM_DMA_GRANULE) {
        return BRCM_ERR_INVALID_ARG;
    }
    /* Apple Silicon DART IOMMU requires 16 KiB alignment on IOVA.
     * On Windows 11 ARM64 (4 KiB PAGE_SIZE), WdfCommonBufferCreateWithConfig()
     * with AlignmentRequirement = 16 KiB guarantees 16 KiB IOVA alignment but
     * only guarantees 4 KiB (PAGE_SIZE) alignment on the CPU virtual address. */
    if (!brcm_dma_is_aligned(base_iova)) {
        return BRCM_ERR_DMA_ALIGN;
    }
    if ((((uint64_t)(uintptr_t)base_vaddr) & 0xFFFULL) != 0ULL) {
        return BRCM_ERR_DMA_ALIGN;
    }

    size_t aligned_total = total_size & ~(size_t)BRCM_DMA_GRANULE_MASK;
    if (base_iova > (UINT64_MAX - (uint64_t)aligned_total)) {
        return BRCM_ERR_INVALID_ARG;
    }

    pool->base_vaddr = (uint8_t *)base_vaddr;
    pool->base_iova  = base_iova;
    pool->total_size = aligned_total;
    pool->offset     = 0U;
    return BRCM_OK;
}

brcm_status_t brcm_dma_pool_alloc(brcm_dma_pool_t *pool,
                                  size_t           size,
                                  brcm_dma_buf_t  *out_buf)
{
    if (pool == NULL || out_buf == NULL || size == 0U || pool->base_vaddr == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t aligned_size = brcm_dma_align_up_size(size);
    if (aligned_size < size) {
        return BRCM_ERR_NO_SPACE; /* Overflow */
    }
    if (pool->offset > pool->total_size || aligned_size > (pool->total_size - pool->offset)) {
        return BRCM_ERR_NO_SPACE;
    }

    out_buf->vaddr = pool->base_vaddr + pool->offset;
    out_buf->iova  = pool->base_iova + (uint64_t)pool->offset;
    out_buf->size  = aligned_size;

    brcm_memzero(out_buf->vaddr, aligned_size);
    pool->offset += aligned_size;
    return BRCM_OK;
}

size_t brcm_dma_pool_remaining(const brcm_dma_pool_t *pool)
{
    if (pool == NULL || pool->offset >= pool->total_size) {
        return 0U;
    }
    return pool->total_size - pool->offset;
}

/* ==========================================================================
 * Chip Profile Lookup & Device Initialization
 * ========================================================================== */

size_t brcm_chip_profile_count(void)
{
    return sizeof(g_brcm_chip_profiles) / sizeof(g_brcm_chip_profiles[0]);
}

const brcm_chip_profile_t *brcm_chip_profile_at(size_t index)
{
    if (index >= brcm_chip_profile_count()) {
        return NULL;
    }
    return &g_brcm_chip_profiles[index];
}

const brcm_chip_profile_t *brcm_lookup_pci_device(uint16_t vendor_id,
                                                  uint16_t device_id)
{
    size_t n = brcm_chip_profile_count();
    for (size_t i = 0; i < n; i++) {
        if (g_brcm_chip_profiles[i].vendor_id == vendor_id &&
            g_brcm_chip_profiles[i].device_id == device_id) {
            return &g_brcm_chip_profiles[i];
        }
    }
    return NULL;
}

static void brcm_barrier(const brcm_device_t *dev)
{
    if (dev->ops->barrier != NULL) {
        dev->ops->barrier(dev->ops_ctx);
    }
}

static void brcm_stall(const brcm_device_t *dev, uint32_t us)
{
    if (dev->ops->stall_us != NULL) {
        dev->ops->stall_us(dev->ops_ctx, us);
    }
}

static uint32_t brcm_dmp_get_desc(brcm_device_t *dev, uint32_t *erom_addr, uint8_t *out_type)
{
    uint32_t val = brcm_bp_read32(dev, *erom_addr);
    *erom_addr += 4U;
    if (out_type != NULL) {
        uint8_t t = (uint8_t)(val & BRCM_DMP_DESC_TYPE_MSK);
        if ((t & (uint8_t)(0xFFU & ~BRCM_DMP_DESC_ADDRSIZE_GT32)) == BRCM_DMP_DESC_ADDRESS) {
            t = (uint8_t)BRCM_DMP_DESC_ADDRESS;
        }
        *out_type = t;
    }
    return val;
}

static uint32_t brcm_probe_armcr4_ramsize(brcm_device_t *dev)
{
    if (dev->arm_core_base == 0U || dev->arm_wrap_base == 0U) {
        return 0U;
    }

    /*
     * Exact upstream Linux brcmf_chip_recognition -> brcmf_chip_set_passive ->
     * brcmf_chip_tcm_ramsize(cr4): ensure ARMCR4 is clocked and out of reset
     * (in CPUHALT passive state) before reading ARMCR4_CAP / BANKIDX / BANKINFO.
     */
    if (!brcm_core_is_up(dev, dev->arm_wrap_base)) {
        if (brcm_armcr4_halt(dev) != BRCM_OK) {
            return 0U;
        }
    }

    uint32_t corecap = brcm_bp_read32(dev, dev->arm_core_base + BRCM_ARMCR4_CAP);
    if (corecap == 0U || corecap == 0xFFFFFFFFU) {
        return 0U;
    }

    uint32_t nab  = (corecap & BRCM_ARMCR4_TCBANB_MASK) >> BRCM_ARMCR4_TCBANB_SHIFT;
    uint32_t nbb  = (corecap & BRCM_ARMCR4_TCBBNB_MASK) >> BRCM_ARMCR4_TCBBNB_SHIFT;
    uint32_t totb = nab + nbb;
    if (totb == 0U || totb > 30U) {
        return 0U;
    }

    uint32_t total = 0U;
    for (uint32_t idx = 0U; idx < totb; idx++) {
        brcm_bp_write32(dev, dev->arm_core_base + BRCM_ARMCR4_BANKIDX, idx);
        uint32_t bxinfo = brcm_bp_read32(dev, dev->arm_core_base + BRCM_ARMCR4_BANKINFO);
        if (bxinfo == 0xFFFFFFFFU) {
            return 0U;
        }
        /* Handle BCM4387 trailing odd-sized 1024-byte TCM blocks (ARMCR4_BLK_1K_MASK) */
        uint32_t blksize = BRCM_ARMCR4_BSZ_MULT;
        if ((bxinfo & BRCM_ARMCR4_BLK_1K_MASK) != 0U) {
            blksize >>= 3;
        }
        uint32_t bsz = ((bxinfo & BRCM_ARMCR4_BSZ_MASK) + 1U) * blksize;
        if (total > (UINT32_MAX - bsz)) {
            return 0U;
        }
        total += bsz;
    }
    return total;
}

static uint32_t brcm_probe_sysmem_ramsize(brcm_device_t *dev)
{
    if (dev->sysmem_core_base == 0U || dev->sysmem_wrap_base == 0U) {
        return 0U;
    }
    if (!brcm_core_is_up(dev, dev->sysmem_wrap_base)) {
        (void)brcm_core_reset(dev, dev->sysmem_wrap_base, 0U);
    }

    uint32_t coreinfo = brcm_bp_read32(dev, dev->sysmem_core_base + BRCM_SYSMEM_REG_COREINFO);
    if (coreinfo == 0U || coreinfo == 0xFFFFFFFFU) {
        return 0U;
    }

    /*
     * Exact upstream AsahiLinux brcmf_chip_sysmem_ramsize():
     *   - SYSMEM corerev >= 12 (BCM4388 C2 rev 12): ROM banks in [31:24], RAM banks in [23:16].
     *   - SYSMEM corerev < 12: ROM banks in [9:5], RAM banks in [4:0].
     *   - RAM banks start at bank index (nrb + 0..nb-1), skipping ROM banks.
     */
    uint32_t nrb = 0U;
    uint32_t nb  = 0U;
    if (dev->sysmem_rev >= 12U) {
        nrb = (coreinfo & BRCM_SYSMEM_NEW_ROMNB_MASK) >> BRCM_SYSMEM_NEW_ROMNB_SHIFT;
        nb  = (coreinfo & BRCM_SYSMEM_NEW_SRNB_MASK) >> BRCM_SYSMEM_NEW_SRNB_SHIFT;
    } else {
        nrb = (coreinfo & BRCM_SYSMEM_ROMNB_MASK) >> BRCM_SYSMEM_ROMNB_SHIFT;
        nb  = (coreinfo & BRCM_SYSMEM_SRNB_MASK) >> BRCM_SYSMEM_SRNB_SHIFT;
    }
    if (nb == 0U || nb > 64U || nrb > 64U) {
        return 0U;
    }

    uint32_t total = 0U;
    for (uint32_t idx = 0U; idx < nb; idx++) {
        uint32_t bankidx = ((uint32_t)BRCM_SYSMEM_MEMTYPE_RAM << BRCM_SYSMEM_BANKIDX_MEMTYPE_SH) |
                           (nrb + idx);
        brcm_bp_write32(dev, dev->sysmem_core_base + BRCM_SYSMEM_REG_BANKIDX, bankidx);
        uint32_t bankinfo = brcm_bp_read32(dev, dev->sysmem_core_base + BRCM_SYSMEM_REG_BANKINFO);
        if (bankinfo == 0xFFFFFFFFU) {
            return 0U;
        }
        uint32_t bsz = ((bankinfo & BRCM_SYSMEM_BANKINFO_SZMASK) + 1U) * BRCM_SYSMEM_BANKINFO_SZBASE;
        if (total > (UINT32_MAX - bsz)) {
            return 0U;
        }
        total += bsz;
    }
    return total;
}

static void brcm_chip_erom_scan(brcm_device_t *dev)
{
    uint32_t erom_addr = brcm_bp_read32(dev, dev->cc_base + BRCM_CC_REG_EROMPTR);
    if (erom_addr == 0U || erom_addr == 0xFFFFFFFFU || erom_addr < 0x18000000U ||
        (erom_addr & 3U) != 0U) {
        return;
    }

    /*
     * Walk Broadcom AXI/BCMA DMP EROM table (up to full 4 KiB / 1024 words) to
     * discover exact hardware core/wrapper bases, CPU core type (ARMCR4 vs ARMCA7),
     * all D11 cores (BCM4387/4388 have 3 D11 cores), SYSMEM RAM/ROM apertures,
     * and PCIe2 revision (rev >= 64 uses 64-bit PCIe2 mailbox registers).
     */
    const uint32_t max_words = 1024U;
    uint32_t words_read      = 0U;
    uint32_t erom_ram_size   = 0U;
    uint8_t  desc_type       = 0U;
    uint32_t val             = brcm_dmp_get_desc(dev, &erom_addr, &desc_type);
    words_read++;

    while (desc_type != BRCM_DMP_DESC_EOT && val != 0xFFFFFFFFU && words_read < max_words) {
        /* Match Linux brcmf_chip_dmp_erom_scan: skip invalid/empty/non-component descriptors */
        if ((val & BRCM_DMP_DESC_VALID) == 0U ||
            desc_type == BRCM_DMP_DESC_EMPTY ||
            desc_type != BRCM_DMP_DESC_COMPONENT) {
            val = brcm_dmp_get_desc(dev, &erom_addr, &desc_type);
            words_read++;
            continue;
        }

        uint16_t core_id = (uint16_t)((val & BRCM_DMP_COMP_PARTNUM_MASK) >> BRCM_DMP_COMP_PARTNUM_SHIFT);

        /* Second component descriptor carries core revision in [31:24] */
        uint32_t comp_b = brcm_dmp_get_desc(dev, &erom_addr, &desc_type);
        words_read++;
        if (desc_type != BRCM_DMP_DESC_COMPONENT) {
            break;
        }
        uint16_t core_rev = (uint16_t)((comp_b & BRCM_DMP_COMP_REVISION_MASK) >> BRCM_DMP_COMP_REVISION_SHIFT);

        uint32_t core_base       = 0U;
        uint32_t swrap_base      = 0U;
        uint32_t mwrap_base      = 0U;
        uint32_t mem_base        = 0U;
        uint32_t mem_size        = 0U;
        bool     has_zero_rom    = false;
        bool     has_master_port = false;

        /* Consume master-port & address descriptors belonging to this core */
        val = brcm_dmp_get_desc(dev, &erom_addr, &desc_type);
        words_read++;
        while (desc_type != BRCM_DMP_DESC_COMPONENT &&
               desc_type != BRCM_DMP_DESC_EOT &&
               val != 0xFFFFFFFFU &&
               words_read < max_words) {
            if ((val & BRCM_DMP_DESC_VALID) != 0U) {
                if (desc_type == BRCM_DMP_DESC_MASTER_PORT) {
                    has_master_port = true;
                } else if (desc_type == BRCM_DMP_DESC_ADDRESS) {
                    uint32_t addr    = val & BRCM_DMP_SLAVE_ADDR_BASE;
                    uint32_t addr_hi = 0U;
                    uint32_t stype   = (val & BRCM_DMP_SLAVE_TYPE_MASK) >> BRCM_DMP_SLAVE_TYPE_SHIFT;
                    uint32_t sztyp   = (val & BRCM_DMP_SLAVE_SIZE_TYPE_MASK) >> BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT;
                    bool     gt32    = (val & BRCM_DMP_DESC_ADDRSIZE_GT32) != 0U;
                    uint32_t reg_sz  = 0U;
                    uint32_t sz_hi   = 0U;

                    if (gt32 && words_read < max_words) {
                        addr_hi = brcm_dmp_get_desc(dev, &erom_addr, NULL); /* high 32b addr */
                        words_read++;
                    }
                    if (sztyp == BRCM_DMP_SLAVE_SIZE_4K) {
                        reg_sz = BRCM_DMP_SLAVE_SIZE_4K_BYTES;
                    } else if (sztyp == BRCM_DMP_SLAVE_SIZE_8K) {
                        reg_sz = BRCM_DMP_SLAVE_SIZE_8K_BYTES;
                    } else if (sztyp == BRCM_DMP_SLAVE_SIZE_16K) {
                        reg_sz = BRCM_DMP_SLAVE_SIZE_16K_BYTES;
                    } else if (sztyp == BRCM_DMP_SLAVE_SIZE_DESC && words_read < max_words) {
                        uint32_t szd = brcm_dmp_get_desc(dev, &erom_addr, NULL);
                        words_read++;
                        reg_sz = szd & BRCM_DMP_SLAVE_SIZE_MASK;
                        if ((szd & BRCM_DMP_DESC_ADDRSIZE_GT32) != 0U && words_read < max_words) {
                            sz_hi = brcm_dmp_get_desc(dev, &erom_addr, NULL); /* high 32b size */
                            words_read++;
                        }
                    }

                    /*
                     * Match Linux brcmf_chip_dmp_get_regaddr():
                     * Only 4 KiB / 8 KiB backplane register windows (>= 0x18000000) define
                     * core_base or wrapper base; larger memory/TCM apertures must NOT
                     * overwrite core register base!
                     */
                    bool is_reg_sz = (sztyp == BRCM_DMP_SLAVE_SIZE_4K || sztyp == BRCM_DMP_SLAVE_SIZE_8K);
                    if (is_reg_sz && addr_hi == 0U && addr >= 0x18000000U) {
                        if (stype == BRCM_DMP_SLAVE_TYPE_SLAVE && core_base == 0U) {
                            core_base = addr;
                        } else if (stype == BRCM_DMP_SLAVE_TYPE_SWRAP && swrap_base == 0U) {
                            swrap_base = addr;
                        } else if (stype == BRCM_DMP_SLAVE_TYPE_MWRAP && mwrap_base == 0U) {
                            mwrap_base = addr;
                        }
                    } else if (core_id == BRCM_CORE_ID_SYSMEM &&
                               stype == BRCM_DMP_SLAVE_TYPE_SLAVE &&
                               addr_hi == 0U && sz_hi == 0U &&
                               addr < 0x18000000U && reg_sz >= 0x00080000U) {
                        /*
                         * SYSMEM (0x849) low-memory slave apertures:
                         *   - addr == 0x00000000 (>= 512 KiB): on-chip BootROM (e.g. 2 MiB on BCM4388C2)
                         *   - addr >  0x00000000 (< 0x18000000): TCM SRAM window (e.g. 0x00200000 + 0x002E0000)
                         */
                        if (addr == 0U) {
                            has_zero_rom = true;
                        } else if (mem_base == 0U) {
                            mem_base = addr;
                            mem_size = reg_sz;
                        }
                    }
                }
            }

            val = brcm_dmp_get_desc(dev, &erom_addr, &desc_type);
            words_read++;
        }

        /* Prefer MWRAP for bus-master cores (ARMCR4/ARMCA7/PCIe2/D11) and SWRAP for slave cores */
        uint32_t wrap_base = has_master_port
                                 ? (mwrap_base != 0U ? mwrap_base : swrap_base)
                                 : (swrap_base != 0U ? swrap_base : mwrap_base);

        if (core_base != 0U) {
            if (core_id == BRCM_CORE_ID_CHIPCOMMON) {
                dev->cc_base = core_base;
            } else if (core_id == BRCM_CORE_ID_ARMCR4) {
                dev->cpu_type      = BRCM_CPU_ARMCR4;
                dev->arm_core_base = core_base;
                if (wrap_base != 0U) {
                    dev->arm_wrap_base = wrap_base;
                }
            } else if (core_id == BRCM_CORE_ID_ARMCA7) {
                dev->cpu_type      = BRCM_CPU_ARMCA7;
                dev->arm_core_base = core_base;
                if (wrap_base != 0U) {
                    dev->arm_wrap_base = wrap_base;
                }
            } else if (core_id == BRCM_CORE_ID_PCIE2) {
                dev->pcie2_core_base = core_base;
                if (wrap_base != 0U) {
                    dev->pcie2_wrap_base = wrap_base;
                }
                dev->pcie2_rev   = core_rev;
                dev->pcie2_is_64 = (core_rev >= 64U);
            } else if (core_id == BRCM_CORE_ID_SYSMEM) {
                dev->sysmem_core_base = core_base;
                dev->sysmem_rev       = core_rev;
                if (wrap_base != 0U) {
                    dev->sysmem_wrap_base = wrap_base;
                }
                if (has_zero_rom) {
                    dev->sysmem_has_rom0   = true;
                    dev->skip_reset_vector = true;
                }
                if (mem_base != 0U) {
                    dev->tcm_base = mem_base;
                    erom_ram_size = mem_size;
                }
            } else if (core_id == BRCM_CORE_ID_80211) {
                if (dev->d11_core_count < BRCM_MAX_D11_CORES) {
                    uint32_t idx = dev->d11_core_count++;
                    dev->d11_core_bases[idx] = core_base;
                    dev->d11_wrap_bases[idx] = wrap_base;
                    if (idx == 0U) {
                        dev->d11_core_base = core_base;
                        if (wrap_base != 0U) {
                            dev->d11_wrap_base = wrap_base;
                        }
                    } else if (idx == 1U) {
                        dev->d11_core_base2 = core_base;
                        if (wrap_base != 0U) {
                            dev->d11_wrap_base2 = wrap_base;
                        }
                    }
                }
            }
            dev->erom_probed = true;
        }
    }

    /* Probe exact hardware TCM RAM size matching upstream Linux brcmf_chip_get_raminfo() */
    uint32_t hw_ramsize = 0U;
    if (dev->cpu_type == BRCM_CPU_ARMCR4 && dev->arm_core_base != 0U) {
        hw_ramsize = brcm_probe_armcr4_ramsize(dev);
    } else if (dev->sysmem_core_base != 0U) {
        hw_ramsize = brcm_probe_sysmem_ramsize(dev);
    }
    if (hw_ramsize >= 0x00100000U && hw_ramsize <= 0x00400000U) {
        dev->tcm_size = hw_ramsize;
    } else if (erom_ram_size >= 0x00100000U && erom_ram_size <= 0x00400000U) {
        /* Fallback to SYSMEM EROM slave aperture size if BANKINFO probe is unavailable */
        dev->tcm_size = erom_ram_size;
    }
}

brcm_status_t brcm_device_init(brcm_device_t        *dev,
                               uint16_t              vendor_id,
                               uint16_t              device_id,
                               uint32_t              bar0_size,
                               uint32_t              bar2_size,
                               const brcm_bus_ops_t *ops,
                               void                 *ops_ctx)
{
    if (dev == NULL || ops == NULL ||
        ops->bar0_read32 == NULL || ops->bar0_write32 == NULL ||
        ops->bar2_read32 == NULL || ops->bar2_write32 == NULL ||
        ops->cfg_read32 == NULL  || ops->cfg_write32 == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    const brcm_chip_profile_t *prof = brcm_lookup_pci_device(vendor_id, device_id);
    if (prof == NULL) {
        return BRCM_ERR_UNSUPPORTED;
    }

    if (bar0_size < prof->bar0_min_size || bar2_size < prof->bar2_min_size) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_memzero(dev, sizeof(*dev));
    dev->profile         = prof;
    dev->ops             = ops;
    dev->ops_ctx         = ops_ctx;
    dev->bar0_size       = bar0_size;
    dev->bar2_size       = bar2_size;
    dev->cur_bar0_win    = 0xFFFFFFFFU;
    dev->cur_wrap_win    = 0xFFFFFFFFU;
    dev->cpu_type        = prof->cpu_type;
    dev->cc_base         = prof->cc_base;
    dev->arm_core_base   = prof->arm_core_base;
    dev->arm_wrap_base   = prof->arm_wrap_base;
    dev->pcie2_core_base = prof->pcie2_core_base;
    dev->pcie2_wrap_base = prof->pcie2_wrap_base;
    dev->tcm_base        = prof->tcm_base;
    dev->tcm_size        = prof->tcm_size;
    dev->skip_reset_vector = (prof->chip_id == BRCM_CHIP_ID_4388);

    /* For WLAN function, steer BAR0 to ChipCommon, read CHIPID, and probe EROM/SYSMEM. */
    if (prof->func == BRCM_FUNC_WLAN) {
        brcm_status_t st = brcm_set_bar0_window(dev, dev->cc_base);
        if (st != BRCM_OK) {
            return st;
        }
        uint32_t chipid_reg = ops->bar0_read32(ops_ctx, BRCM_CC_REG_CHIPID);
        uint16_t hw_chip_id = (uint16_t)(chipid_reg & BRCM_CC_CHIPID_ID_MASK);
        uint8_t  hw_rev     = (uint8_t)((chipid_reg >> BRCM_CC_CHIPID_REV_SHIFT) &
                                        BRCM_CC_CHIPID_REV_MASK);
        if (hw_chip_id == 0U || hw_chip_id == 0xFFFFU) {
            return BRCM_ERR_HW_FAULT;
        }
        dev->chip_id  = hw_chip_id;
        dev->chip_rev = hw_rev;

        /* Dynamically discover real ARMCA7 / PCIe2 / SYSMEM / D11 bases & TCM size via EROM */
        brcm_chip_erom_scan(dev);

        /*
         * Synchronize PCIe2 BAR2 window configuration register 0x4E0 via
         * PCIE2REG_CONFIGADDR / CONFIGDATA (Linux brcmf_pcie_attach).
         * Without this read-modify-writeback, BAR2 TCM window on BCM4387 C2
         * can remain improperly sized or unsynchronized across warm boot/D3.
         */
        st = brcm_pcie_sync_bar2_config(dev);
        if (st != BRCM_OK) {
            return st;
        }

        /* Re-park BAR0 window on ChipCommon after attach sync */
        (void)brcm_set_bar0_window(dev, dev->cc_base);
    } else {
        /*
         * BT PCIe function (Linux hci_bcm4377.c): NEVER read undecoded BAR0+0x2000!
         * Verify link liveness safely via PCI config space Vendor/Device ID (0x00)
         * and program the real BCM4378/BCM4387/BCM4388 PCIe config space windows.
         */
        brcm_status_t st = brcm_bt_program_windows(dev);
        if (st != BRCM_OK) {
            return st;
        }
        dev->chip_id  = prof->chip_id;
        dev->chip_rev = prof->default_rev;
    }

    dev->initialized = true;
    return BRCM_OK;
}

/* ==========================================================================
 * BAR0 Window Steering & Backplane Register Access
 * ========================================================================== */

brcm_status_t brcm_bt_program_windows(brcm_device_t *dev)
{
    if (dev == NULL || dev->profile == NULL || dev->ops == NULL ||
        dev->ops->cfg_read32 == NULL || dev->ops->cfg_write32 == NULL ||
        dev->profile->func != BRCM_FUNC_BT) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t vid_did = dev->ops->cfg_read32(dev->ops_ctx, BRCM_PCI_CFG_VENDOR_DEVICE_ID);
    if (vid_did == 0xFFFFFFFFU ||
        (uint16_t)(vid_did & 0xFFFFU) != dev->profile->vendor_id ||
        (uint16_t)(vid_did >> 16) != dev->profile->device_id) {
        return BRCM_ERR_HW_FAULT;
    }

    /*
     * Real Linux hci_bcm4377.c (bcm4377_init_cfg) PCIe config space window init for
     * Apple Silicon Broadcom BCM4378 / BCM4387 / BCM4388 Function 1:
     *   0x80 (BAR0_WINDOW1)       = 0x18002000 (BT PCIe2 core -> BAR0 + 0x0000..0x0FFF)
     *   0x70 (BAR0_WINDOW2)       = 0x18109000 (4387/4388) or 0x1810A000 (4378)
     *   0x74 (BAR0_CORE2_WINDOW1) = 0x18011000 (ChipCommon/OTP -> BAR0 + 0x4000..0x4FFF)
     *   0x78 (BAR0_CORE2_WINDOW2) = 0x18106000 (4387/4388) or 0x18107000 (4378)
     *   0x84 (BAR2_WINDOW)        = 0x19000000
     *   0x88 (SUBSYSTEM_CTRL)     = clear BIT(19) on BCM4387 ONLY (preserve BIT(19) on
     *                               BCM4378/BCM4388 per upstream hci_bcm4377.c) AND ALWAYS set BIT(16)!
     */
    dev->ops->cfg_write32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_WINDOW1,
                          dev->profile->pcie2_core_base);
    dev->ops->cfg_write32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_WINDOW2,
                          dev->profile->pcie2_wrap_base);
    dev->ops->cfg_write32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW1,
                          BRCM_BT_BAR0_CORE2_WINDOW1_DEFAULT);
    if (dev->profile->chip_id == BRCM_CHIP_ID_4378) {
        dev->ops->cfg_write32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW2,
                              BRCM_BT_BAR0_CORE2_WINDOW2_4378);
    } else if (dev->profile->chip_id == BRCM_CHIP_ID_4387 ||
               dev->profile->chip_id == BRCM_CHIP_ID_4388) {
        dev->ops->cfg_write32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW2,
                              BRCM_BT_BAR0_CORE2_WINDOW2_4387);
    }
    dev->ops->cfg_write32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR2_WINDOW,
                          BRCM_BT_BAR2_WINDOW_DEFAULT);

    uint32_t subsys = dev->ops->cfg_read32(dev->ops_ctx, BRCM_BT_PCIECFG_SUBSYSTEM_CTRL);
    if (subsys != 0xFFFFFFFFU) {
        /* Upstream Linux hci_bcm4377.c sets clear_pciecfg_subsystem_ctrl_bit19 ONLY on BCM4387;
         * BCM4388 (commit 08c22b522620) preserves BIT(19) and only sets BIT(16). */
        if (dev->profile->chip_id == BRCM_CHIP_ID_4387) {
            subsys &= ~BRCM_BT_SUBSYSTEM_CTRL_BIT19;
        }
        subsys |= BRCM_BT_SUBSYSTEM_CTRL_BIT16;
        dev->ops->cfg_write32(dev->ops_ctx, BRCM_BT_PCIECFG_SUBSYSTEM_CTRL, subsys);
        (void)dev->ops->cfg_read32(dev->ops_ctx, BRCM_BT_PCIECFG_SUBSYSTEM_CTRL);
    }
    brcm_barrier(dev);
    brcm_stall(dev, 10000U); /* Allow BAR0/BAR2 windows & subsystem clock to settle */

    dev->cur_bar0_win = dev->profile->pcie2_core_base;
    dev->cur_wrap_win = dev->profile->pcie2_wrap_base;
    return BRCM_OK;
}

brcm_status_t brcm_set_bar0_window(brcm_device_t *dev, uint32_t bp_addr)
{
    if (dev == NULL || dev->ops == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t win = bp_addr & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (dev->cur_bar0_win == win) {
        return BRCM_OK;
    }

    for (uint32_t retry = 0U; retry < 4U; retry++) {
        dev->ops->cfg_write32(dev->ops_ctx, BRCM_PCIE_CFG_BAR0_WIN, win);
        brcm_barrier(dev);
        uint32_t rb = dev->ops->cfg_read32(dev->ops_ctx, BRCM_PCIE_CFG_BAR0_WIN);
        if (rb == win) {
            dev->cur_bar0_win = win;
            return BRCM_OK;
        }
        brcm_stall(dev, 10U);
    }

    return BRCM_ERR_HW_FAULT;
}

brcm_status_t brcm_set_wrapper_window(brcm_device_t *dev, uint32_t wrap_addr)
{
    if (dev == NULL || dev->ops == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t win = wrap_addr & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (dev->cur_wrap_win == win) {
        return BRCM_OK;
    }

    for (uint32_t retry = 0U; retry < 4U; retry++) {
        dev->ops->cfg_write32(dev->ops_ctx, BRCM_PCIE_CFG_BAR0_WRAPPERBASE, win);
        brcm_barrier(dev);
        uint32_t rb = dev->ops->cfg_read32(dev->ops_ctx, BRCM_PCIE_CFG_BAR0_WRAPPERBASE);
        if (rb == win) {
            dev->cur_wrap_win = win;
            return BRCM_OK;
        }
        brcm_stall(dev, 10U);
    }

    return BRCM_ERR_HW_FAULT;
}

brcm_status_t brcm_pcie_sync_bar2_config(brcm_device_t *dev)
{
    if (dev == NULL || dev->ops == NULL || dev->pcie2_core_base == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact upstream Linux brcmfmac/pcie.c brcmf_pcie_attach() BAR2 sync:
     *   1. Select PCIe2 core via BAR0_WINDOW (0x80) with read-back verify.
     *   2. Point PCIE2REG_CONFIGADDR (0x120) to 0x4E0 (BAR2_CONFIG).
     *   3. Read PCIE2REG_CONFIGDATA (0x124) and write it back to latch BAR2
     *      window sizing inside the PCIe2 endpoint core.
     *   4. Read back to flush posted MMIO writes and verify link liveness.
     */
    brcm_status_t st = brcm_set_bar0_window(dev, dev->pcie2_core_base);
    if (st != BRCM_OK) {
        return st;
    }

    brcm_bp_write32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGADDR,
                    BRCM_PCIE_CFGREG_REG_BAR2_CONFIG);
    uint32_t cfg = brcm_bp_read32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGDATA);
    if (cfg == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }
    brcm_bp_write32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGDATA, cfg);
    uint32_t cfg_rb = brcm_bp_read32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGDATA);
    if (cfg_rb == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }

    /*
     * Upstream Linux brcmfmac/pcie.c:
     *   - brcmf_pcie_attach() ONLY touches 0x4E0 (REG_BAR2_CONFIG).
     *   - 0x4F4 (REG_BAR3_CONFIG) is ONLY touched in brcmf_pcie_reset_device()
     *     on legacy PCIe2 cores with rev <= 13, NEVER on rev >= 64 (BCM4378/4387/4388)!
     */
    if (dev->pcie2_rev > 0U && dev->pcie2_rev <= 13U) {
        brcm_bp_write32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGADDR,
                        BRCM_PCIE_CFGREG_REG_BAR3_CONFIG);
        uint32_t cfg3 = brcm_bp_read32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGDATA);
        if (cfg3 != 0xFFFFFFFFU) {
            brcm_bp_write32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGDATA, cfg3);
            (void)brcm_bp_read32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGDATA);
        }
    }

    /* Confirm PCIe config BAR0_WIN readback remains coherent after PCIe2 sync */
    uint32_t win_rb = dev->ops->cfg_read32(dev->ops_ctx, BRCM_PCIE_CFG_BAR0_WIN);
    if (win_rb != dev->cur_bar0_win) {
        dev->cur_bar0_win = 0xFFFFFFFFU;
        st = brcm_set_bar0_window(dev, dev->pcie2_core_base);
        if (st != BRCM_OK) {
            return st;
        }
    }

    dev->bar2_synced = true;
    return BRCM_OK;
}

uint32_t brcm_bp_read32(brcm_device_t *dev, uint32_t bp_addr)
{
    if (dev == NULL || dev->ops == NULL) {
        return 0xFFFFFFFFU;
    }
    if (brcm_set_bar0_window(dev, bp_addr) != BRCM_OK) {
        return 0xFFFFFFFFU;
    }
    uint32_t off = bp_addr & (BRCM_BAR0_WIN_SIZE - 1U);
    return dev->ops->bar0_read32(dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + off);
}

void brcm_bp_write32(brcm_device_t *dev, uint32_t bp_addr, uint32_t val)
{
    if (dev == NULL || dev->ops == NULL) {
        return;
    }
    if (brcm_set_bar0_window(dev, bp_addr) != BRCM_OK) {
        return;
    }
    uint32_t off = bp_addr & (BRCM_BAR0_WIN_SIZE - 1U);
    dev->ops->bar0_write32(dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + off, val);
    brcm_barrier(dev);
}

/*
 * AI/BCMA Wrapper Access (Linux brcmf_pcie_buscore_prep_addr):
 * Always steer the primary BAR0_WIN (PCI cfg 0x80) to wrap_base and access
 * BAR0 + 0x0000 + reg! On BCM4387 C2 (PCIe2 rev >= 64), legacy cfg 0x70 +
 * BAR0+0x1000 is not guaranteed to map the AI wrapper and fails readback
 * with 0xFFFFFFFF (causing STATUS_IO_DEVICE_ERROR / 0xC0000185 during reset).
 */
uint32_t brcm_wrap_read32(brcm_device_t *dev, uint32_t wrap_base, uint32_t reg)
{
    if (dev == NULL || dev->ops == NULL || wrap_base == 0U || reg >= BRCM_BAR0_WIN_SIZE) {
        return 0xFFFFFFFFU;
    }
    return brcm_bp_read32(dev, wrap_base + reg);
}

void brcm_wrap_write32(brcm_device_t *dev, uint32_t wrap_base, uint32_t reg, uint32_t val)
{
    if (dev == NULL || dev->ops == NULL || wrap_base == 0U || reg >= BRCM_BAR0_WIN_SIZE) {
        return;
    }
    brcm_bp_write32(dev, wrap_base + reg, val);
}

/* ==========================================================================
 * BCMA / AI Wrapper Reset Sequences
 * ========================================================================== */

bool brcm_core_is_up(brcm_device_t *dev, uint32_t wrap_base)
{
    if (dev == NULL || wrap_base == 0U) {
        return false;
    }
    uint32_t ioctrl = brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_IOCTRL);
    if ((ioctrl & (BRCM_IOCTRL_FGC | BRCM_IOCTRL_CLK)) != BRCM_IOCTRL_CLK) {
        return false;
    }
    uint32_t resetctl = brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_RESETCTL);
    return (resetctl & BRCM_RESETCTL_RESET) == 0U;
}

brcm_status_t brcm_core_disable_ex(brcm_device_t *dev,
                                   uint32_t       wrap_base,
                                   uint32_t       prereset,
                                   uint32_t       reset)
{
    if (dev == NULL || wrap_base == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t resetctl = brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_RESETCTL);
    if (resetctl == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }
    if ((resetctl & BRCM_RESETCTL_RESET) != 0U) {
        /* Already in reset; match Linux brcmf_chip_ai_coredisable in_reset_configure */
        brcm_wrap_write32(dev, wrap_base, BRCM_WRAP_IOCTRL,
                          reset | BRCM_IOCTRL_FGC | BRCM_IOCTRL_CLK);
        (void)brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_IOCTRL);
        return BRCM_OK;
    }

    /* Upstream brcmf_chip_ai_coredisable: apply prereset | FGC | CLK before asserting reset */
    brcm_wrap_write32(dev, wrap_base, BRCM_WRAP_IOCTRL,
                      prereset | BRCM_IOCTRL_FGC | BRCM_IOCTRL_CLK);
    (void)brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_IOCTRL);
    brcm_stall(dev, 10U);

    /* Assert reset on wrapper */
    brcm_wrap_write32(dev, wrap_base, BRCM_WRAP_RESETCTL, BRCM_RESETCTL_RESET);
    brcm_stall(dev, 20U);

    uint32_t tries = 0U;
    for (;;) {
        uint32_t cur = brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_RESETCTL);
        if (cur == 0xFFFFFFFFU) {
            return BRCM_ERR_HW_FAULT;
        }
        if ((cur & BRCM_RESETCTL_RESET) != 0U) {
            break;
        }
        if (++tries > 100U) {
            return BRCM_ERR_TIMEOUT;
        }
        brcm_stall(dev, 10U);
    }

    /* in_reset_configure: MUST keep FGC | CLK asserted while in reset (upstream chip.c:379) */
    brcm_wrap_write32(dev, wrap_base, BRCM_WRAP_IOCTRL,
                      reset | BRCM_IOCTRL_FGC | BRCM_IOCTRL_CLK);
    (void)brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_IOCTRL);
    return BRCM_OK;
}

brcm_status_t brcm_core_disable(brcm_device_t *dev, uint32_t wrap_base, uint32_t ioctrl_bits)
{
    return brcm_core_disable_ex(dev, wrap_base, ioctrl_bits, ioctrl_bits);
}

brcm_status_t brcm_core_reset_ex(brcm_device_t *dev,
                                 uint32_t       wrap_base,
                                 uint32_t       prereset,
                                 uint32_t       reset,
                                 uint32_t       postreset)
{
    if (dev == NULL || wrap_base == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* 1. Put core cleanly into reset with FGC | CLK asserted (brcmf_chip_ai_coredisable) */
    brcm_status_t st = brcm_core_disable_ex(dev, wrap_base, prereset, reset);
    if (st != BRCM_OK) {
        return st;
    }

    /* 2. Release reset while keeping clocks forced (retry write 0 per upstream brcmf_chip_ai_resetcore) */
    uint32_t tries = 0U;
    for (;;) {
        uint32_t cur = brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_RESETCTL);
        if (cur == 0xFFFFFFFFU) {
            return BRCM_ERR_HW_FAULT;
        }
        if ((cur & BRCM_RESETCTL_RESET) == 0U) {
            break;
        }
        brcm_wrap_write32(dev, wrap_base, BRCM_WRAP_RESETCTL, 0U);
        if (++tries > 50U) {
            return BRCM_ERR_TIMEOUT;
        }
        brcm_stall(dev, 50U);
    }

    /* 3. Clear FGC and apply postreset | CLK so dynamic clock gating resumes */
    brcm_wrap_write32(dev, wrap_base, BRCM_WRAP_IOCTRL, postreset | BRCM_IOCTRL_CLK);
    (void)brcm_wrap_read32(dev, wrap_base, BRCM_WRAP_IOCTRL);
    brcm_stall(dev, 1U);

    return BRCM_OK;
}

brcm_status_t brcm_core_reset(brcm_device_t *dev, uint32_t wrap_base, uint32_t ioctrl_bits)
{
    return brcm_core_reset_ex(dev, wrap_base, ioctrl_bits, ioctrl_bits, ioctrl_bits);
}

/* ==========================================================================
 * ARMCR4 (BCM4378 / BCM4387) & ARMCA7 (BCM4388) Halt / Boot Sequences
 * ========================================================================== */

brcm_status_t brcm_armcr4_halt(brcm_device_t *dev)
{
    if (dev == NULL || dev->profile == NULL || dev->cpu_type != BRCM_CPU_ARMCR4) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact upstream Linux brcmf_chip_cr4_set_passive() + brcmf_chip_disable_arm():
     *   1. Reset ARMCR4 core into passive halted state (OUT OF RESET, CLK=1,
     *      CPUHALT=1) so internal TCM RAM is clocked and accessible over BAR2!
     *   2. ONLY disable (hold in reset) all D11 cores (BCM4387 has 3 D11 cores).
     *      NEVER release D11 reset here — firmware deasserts D11 reset itself
     *      ("Releasing reset ourselves breaks BCM4387 in weird ways").
     */
    uint32_t cur_ioctrl = brcm_wrap_read32(dev, dev->arm_wrap_base, BRCM_WRAP_IOCTRL);
    if (cur_ioctrl == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }
    brcm_status_t st = brcm_core_reset_ex(dev,
                                          dev->arm_wrap_base,
                                          cur_ioctrl & BRCM_IOCTRL_CPUHALT,
                                          BRCM_IOCTRL_CPUHALT,
                                          BRCM_IOCTRL_CPUHALT);
    if (st != BRCM_OK) {
        return st;
    }

    for (uint32_t i = 0U; i < dev->d11_core_count && i < BRCM_MAX_D11_CORES; i++) {
        if (dev->d11_wrap_bases[i] != 0U) {
            (void)brcm_core_disable_ex(dev,
                                       dev->d11_wrap_bases[i],
                                       BRCM_D11_IOCTL_PHYRESET | BRCM_D11_IOCTL_PHYCLOCKEN,
                                       BRCM_D11_IOCTL_PHYCLOCKEN);
        }
    }
    return BRCM_OK;
}

brcm_status_t brcm_armcr4_boot(brcm_device_t *dev, uint32_t reset_vec_word)
{
    if (dev == NULL || dev->profile == NULL || dev->cpu_type != BRCM_CPU_ARMCR4) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact upstream Linux brcmf_chip_cr4_set_active() + brcmf_pcie_buscore_activate():
     *   1. Write first 32-bit firmware reset instruction to BAR2 + 0 (ATCM reset vector).
     *   2. Cycle ARMCR4 reset with prereset=CPUHALT, reset=0, postreset=0 so CR4
     *      leaves reset cleanly with CPUHALT cleared and executes from 0x0.
     */
    if (reset_vec_word != 0U) {
        dev->ops->bar2_write32(dev->ops_ctx, 0U, reset_vec_word);
        brcm_barrier(dev);
    }

    brcm_status_t st = brcm_core_reset_ex(dev, dev->arm_wrap_base,
                                          BRCM_IOCTRL_CPUHALT, 0U, 0U);
    if (st != BRCM_OK) {
        return st;
    }

    /* Park BAR0 on PCIe2 core so mailbox/ISR accesses are immediately coherent */
    if (dev->pcie2_core_base != 0U) {
        (void)brcm_set_bar0_window(dev, dev->pcie2_core_base);
    }
    return BRCM_OK;
}

brcm_status_t brcm_armca7_halt(brcm_device_t *dev)
{
    if (dev == NULL || dev->profile == NULL || dev->cpu_type != BRCM_CPU_ARMCA7) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact AsahiLinux / upstream brcmf_chip_ca7_set_passive() (commit ab89bd729c3e):
     *   1. Reset ARMCA7 into passive halted state (OUT OF RESET, CLK=1, CPUHALT=1) —
     *      NEVER leave the ARM core held in reset with clocks gated off!
     *   2. Disable (hold in reset) all D11 cores with prereset=(PHYRESET|PHYCLOCKEN),
     *      reset=PHYCLOCKEN — let firmware enable D11 itself on boot!
     *   3. Ensure SYSMEM core is clocked & out of reset so BAR2 TCM is writable.
     */
    uint32_t cur_ioctrl = brcm_wrap_read32(dev, dev->arm_wrap_base, BRCM_WRAP_IOCTRL);
    if (cur_ioctrl == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }
    brcm_status_t st = brcm_core_reset_ex(dev,
                                          dev->arm_wrap_base,
                                          cur_ioctrl & BRCM_IOCTRL_CPUHALT,
                                          BRCM_IOCTRL_CPUHALT,
                                          BRCM_IOCTRL_CPUHALT);
    if (st != BRCM_OK) {
        return st;
    }

    for (uint32_t i = 0U; i < dev->d11_core_count && i < BRCM_MAX_D11_CORES; i++) {
        if (dev->d11_wrap_bases[i] != 0U) {
            (void)brcm_core_disable_ex(dev,
                                       dev->d11_wrap_bases[i],
                                       BRCM_D11_IOCTL_PHYRESET | BRCM_D11_IOCTL_PHYCLOCKEN,
                                       BRCM_D11_IOCTL_PHYCLOCKEN);
        }
    }
    if (dev->sysmem_wrap_base != 0U && !brcm_core_is_up(dev, dev->sysmem_wrap_base)) {
        (void)brcm_core_reset_ex(dev, dev->sysmem_wrap_base, 0U, 0U, 0U);
    }
    return BRCM_OK;
}

brcm_status_t brcm_armca7_boot(brcm_device_t *dev, uint32_t reset_vec_word)
{
    if (dev == NULL || dev->profile == NULL || dev->cpu_type != BRCM_CPU_ARMCA7) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact AsahiLinux brcmf_chip_ca7_set_active() + brcmf_pcie_buscore_activate()
     * (commit 4407b62a9ded):
     *   1. On BCM4388 / signed-boot / ROM-at-zero SoCs, 0x0000_0000 is read-only
     *      BootROM (2 MiB on BCM4388C2), NOT RAM! Writing BAR2 + 0 triggers a
     *      PCIe bus abort / Synchronous External Abort, so SKIP it whenever
     *      skip_reset_vector, sysmem_has_rom0, or chip_id == BRCM_CHIP_ID_4388.
     *   2. Reset ARMCA7 with prereset=CPUHALT, reset=0, postreset=0 so CPUHALT
     *      clears cleanly upon reset deassertion and CA7 boots.
     */
    if (!dev->skip_reset_vector && !dev->sysmem_has_rom0 &&
        dev->chip_id != BRCM_CHIP_ID_4388 && reset_vec_word != 0U) {
        dev->ops->bar2_write32(dev->ops_ctx, 0U, reset_vec_word);
        brcm_barrier(dev);
    }

    brcm_status_t st = brcm_core_reset_ex(dev, dev->arm_wrap_base,
                                          BRCM_IOCTRL_CPUHALT, 0U, 0U);
    if (st != BRCM_OK) {
        return st;
    }

    /* Park BAR0 on PCIe2 core so mailbox/ISR accesses are immediately coherent */
    if (dev->pcie2_core_base != 0U) {
        (void)brcm_set_bar0_window(dev, dev->pcie2_core_base);
    }
    return BRCM_OK;
}

brcm_status_t brcm_chip_reset_for_fw(brcm_device_t *dev)
{
    if (dev == NULL || !dev->initialized || dev->profile == NULL) {
        return BRCM_ERR_NOT_READY;
    }

    if (dev->cpu_type == BRCM_CPU_ARMCR4) {
        return brcm_armcr4_halt(dev);
    }
    if (dev->cpu_type == BRCM_CPU_ARMCA7) {
        return brcm_armca7_halt(dev);
    }
    return BRCM_ERR_UNSUPPORTED;
}

brcm_status_t brcm_chip_start_fw(brcm_device_t *dev, uint32_t reset_vec)
{
    if (dev == NULL || !dev->initialized || dev->profile == NULL) {
        return BRCM_ERR_NOT_READY;
    }

    if (dev->cpu_type == BRCM_CPU_ARMCR4) {
        return brcm_armcr4_boot(dev, reset_vec);
    }
    if (dev->cpu_type == BRCM_CPU_ARMCA7) {
        return brcm_armca7_boot(dev, reset_vec);
    }
    return BRCM_ERR_UNSUPPORTED;
}

/* ==========================================================================
 * PCIe Function-Level Reset (FLR) & Power State Management (D0 <-> D3hot)
 * ========================================================================== */

static uint32_t brcm_pci_find_capability(brcm_device_t *dev, uint8_t target_cap_id)
{
    uint32_t cap_ptr_dw = dev->ops->cfg_read32(dev->ops_ctx, BRCM_PCI_CFG_CAP_PTR);
    uint32_t cap_off    = cap_ptr_dw & 0xFCU;

    for (uint32_t hops = 0U; hops < 48U && cap_off >= 0x40U && cap_off < 0x100U; hops++) {
        uint32_t hdr = dev->ops->cfg_read32(dev->ops_ctx, cap_off);
        if (hdr == 0U || hdr == 0xFFFFFFFFU) {
            return 0U;
        }
        uint8_t cap_id = (uint8_t)(hdr & 0xFFU);
        if (cap_id == target_cap_id) {
            return cap_off;
        }
        uint32_t next_off = (hdr >> 8) & 0xFCU;
        if (next_off == cap_off) {
            break;
        }
        cap_off = next_off;
    }
    return 0U;
}

brcm_status_t brcm_pcie_flr(brcm_device_t *dev)
{
    if (dev == NULL || !dev->initialized || dev->ops == NULL) {
        return BRCM_ERR_NOT_READY;
    }

    uint32_t exp_cap = brcm_pci_find_capability(dev, BRCM_PCI_CAP_ID_EXP);
    if (exp_cap == 0U || exp_cap > 0xF4U) {
        return BRCM_ERR_UNSUPPORTED;
    }

    uint32_t devcap = dev->ops->cfg_read32(dev->ops_ctx, exp_cap + BRCM_PCI_EXP_DEVCAP_OFFSET);
    if (devcap == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }
    if ((devcap & BRCM_PCI_EXP_DEVCAP_FLR) == 0U) {
        return BRCM_ERR_UNSUPPORTED;
    }

    /* Wait for any pending PCIe transactions before issuing FLR (bounded 100 ms) */
    bool trpnd_cleared = false;
    for (uint32_t tries = 0U; tries < 100U; tries++) {
        uint32_t devctl_sta = dev->ops->cfg_read32(dev->ops_ctx,
                                                   exp_cap + BRCM_PCI_EXP_DEVCTL_OFFSET);
        if (devctl_sta == 0xFFFFFFFFU) {
            return BRCM_ERR_HW_FAULT;
        }
        if ((devctl_sta & BRCM_PCI_EXP_DEVSTA_TRPND) == 0U) {
            trpnd_cleared = true;
            break;
        }
        brcm_stall(dev, 1000U);
    }
    if (!trpnd_cleared) {
        return BRCM_ERR_TIMEOUT;
    }

    /* Initiate PCIe Function-Level Reset */
    uint32_t devctl = dev->ops->cfg_read32(dev->ops_ctx, exp_cap + BRCM_PCI_EXP_DEVCTL_OFFSET);
    if (devctl == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }
    devctl = (devctl & 0xFFFFU) | BRCM_PCI_EXP_DEVCTL_BCR_FLR;
    dev->ops->cfg_write32(dev->ops_ctx, exp_cap + BRCM_PCI_EXP_DEVCTL_OFFSET, devctl);
    brcm_barrier(dev);

    /* PCIe spec mandates >= 100 ms recovery after FLR */
    brcm_stall(dev, 100000U);

    /* Invalidate cached BAR0 windows and BAR2 sync state since FLR resets PCIe config registers */
    dev->cur_bar0_win = 0xFFFFFFFFU;
    dev->cur_wrap_win = 0xFFFFFFFFU;
    dev->bar2_synced  = false;
    return BRCM_OK;
}

brcm_status_t brcm_pcie_set_power_state(brcm_device_t *dev, uint32_t d_state)
{
    if (dev == NULL || !dev->initialized || dev->ops == NULL ||
        (d_state != 0U && d_state != 3U)) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t pm_cap = brcm_pci_find_capability(dev, BRCM_PCI_CAP_ID_PM);
    if (pm_cap == 0U || pm_cap > 0xF8U) {
        return BRCM_ERR_UNSUPPORTED;
    }

    uint32_t pmcsr = dev->ops->cfg_read32(dev->ops_ctx, pm_cap + BRCM_PCI_PM_CTRL_OFFSET);
    if (pmcsr == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }
    pmcsr = (pmcsr & ~BRCM_PCI_PM_CTRL_STATE_MASK) | (d_state & BRCM_PCI_PM_CTRL_STATE_MASK);
    dev->ops->cfg_write32(dev->ops_ctx, pm_cap + BRCM_PCI_PM_CTRL_OFFSET, pmcsr);
    brcm_barrier(dev);
    brcm_stall(dev, 10000U); /* 10 ms PCIe D0 <-> D3hot settle */

    if (d_state == 0U) {
        dev->cur_bar0_win = 0xFFFFFFFFU;
        dev->cur_wrap_win = 0xFFFFFFFFU;
        dev->bar2_synced  = false;
    }
    return BRCM_OK;
}
