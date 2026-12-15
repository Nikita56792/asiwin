/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_isp_cisp.c - Real Apple Silicon ASC7 CISP & Multi-DART-T8110 Core
 *
 * Freestanding C11: zero libc dependencies, zero floating-point operations,
 * bounded polling, clean fail-closed error handling.
 */

#include "apple_isp_cisp.h"

/* ==========================================================================
 * Freestanding Helpers (Zero libc, Zero FPU)
 * ========================================================================== */

static void cisp_memzero(void *dst, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static void cisp_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < len; ++i) {
        d[i] = s[i];
    }
}

static char cisp_toupper(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - ('a' - 'A'));
    }
    return c;
}

static bool cisp_streq_ci(const char *a, const char *b)
{
    size_t i = 0u;
    if (a == NULL || b == NULL) {
        return false;
    }
    while (a[i] != '\0' && b[i] != '\0') {
        if (cisp_toupper(a[i]) != cisp_toupper(b[i])) {
            return false;
        }
        i++;
    }
    return (a[i] == '\0' && b[i] == '\0');
}

static void cisp_strlcpy(char *dst, const char *src, size_t dst_sz)
{
    size_t i = 0u;
    if (dst == NULL || dst_sz == 0u) {
        return;
    }
    if (src != NULL) {
        while (i + 1u < dst_sz && src[i] != '\0') {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static uint64_t cisp_align_up_u64(uint64_t v, uint64_t align)
{
    uint64_t mask = align - 1ULL;
    if (v > UINT64_MAX - mask) {
        return 0ULL;
    }
    return (v + mask) & ~mask;
}

static uint32_t cisp_read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24u) |
           ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u) |
           (uint32_t)p[3];
}

static uint32_t cisp_mmio_r32(const apple_isp_mmio_ops_t *mmio, uint32_t bank, uint32_t off)
{
    if (mmio == NULL || mmio->read32 == NULL) {
        return 0xFFFFFFFFu;
    }
    return mmio->read32(mmio->ctx, bank, off);
}

static void cisp_mmio_w32(const apple_isp_mmio_ops_t *mmio, uint32_t bank,
                          uint32_t off, uint32_t val)
{
    if (mmio != NULL && mmio->write32 != NULL) {
        mmio->write32(mmio->ctx, bank, off, val);
    }
}

static void cisp_udelay(const apple_isp_mmio_ops_t *mmio, uint32_t us)
{
    if (mmio != NULL && mmio->udelay != NULL) {
        mmio->udelay(mmio->ctx, us);
    }
}

static void cisp_wmb(const apple_isp_cisp_dma_ops_t *dma)
{
    if (dma != NULL && dma->wmb != NULL) {
        dma->wmb(dma->ctx);
    }
}

static void cisp_rmb(const apple_isp_cisp_dma_ops_t *dma)
{
    if (dma != NULL && dma->rmb != NULL) {
        dma->rmb(dma->ctx);
    }
}

static uint64_t cisp_time_us(const apple_isp_cisp_dma_ops_t *dma)
{
    if (dma != NULL && dma->time_us != NULL) {
        return dma->time_us(dma->ctx);
    }
    return 0ULL;
}

static void cisp_sync_for_device(const apple_isp_cisp_dma_ops_t *dma, void *virt, size_t size)
{
    if (dma != NULL && dma->sync_for_device != NULL && virt != NULL && size > 0u) {
        dma->sync_for_device(dma->ctx, virt, size);
    }
}

static void cisp_sync_for_cpu(const apple_isp_cisp_dma_ops_t *dma, void *virt, size_t size)
{
    if (dma != NULL && dma->sync_for_cpu != NULL && virt != NULL && size > 0u) {
        dma->sync_for_cpu(dma->ctx, virt, size);
    }
}

static int32_t cisp_clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static uint32_t cisp_clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

/* ==========================================================================
 * Hardware Tables & Presets (Verified vs Asahi isp-drv.c & t8112-j413.dts)
 * ========================================================================== */

static const apple_isp_cisp_hw_t g_cisp_hw_t8103 = {
    .soc_id                  = APPLE_ISP_SOC_T8103,
    .isp_base                = 0x22A000000ULL,
    .aux_pmgr_base           = 0x23B700000ULL,
    .dart0_base              = 0x22C4A8000ULL,
    .dart1_base              = 0ULL,
    .dart2_base              = 0ULL,
    .pmgr_sys_off            = APPLE_ISP_PMGR_T8103_OFF,
    .pmgr_ver_off            = APPLE_ISP_PMGR_T8103_OFF,
    .pmu_base                = 0x23B704000ULL,
    .dsid_count              = 4u,
    .dsid_clr_base0          = 0x200014000ULL,
    .dsid_clr_base1          = 0x200054000ULL,
    .dsid_clr_base2          = 0x200094000ULL,
    .dsid_clr_base3          = 0x2000D4000ULL,
    .dsid_clr_range0         = 0x1000u,
    .dsid_clr_range1         = 0x1000u,
    .dsid_clr_range2         = 0x1000u,
    .dsid_clr_range3         = 0x1000u,
    .clock_scratch           = 0x23B738010ULL,
    .clock_base              = 0x23BC3C000ULL,
    .clock_bit               = 1u,
    .clock_size              = 4u,
    .bandwidth_scratch       = 0x23B73800CULL,
    .bandwidth_base          = 0x23BC3C000ULL,
    .bandwidth_bit           = 0u,
    .bandwidth_size          = 4u,
    .mbox_irq_enable_off     = ISP_CISP_MBOX_IRQ_ENABLE,
    .meta_size               = ISP_CISP_META_SIZE_T8103,
    .default_platform_id     = 0u,
    .default_temporal_filter = 1u,
    .scl1                    = false,
    .lpdp                    = false,
    .setfile_64bit           = true
};

static const apple_isp_cisp_hw_t g_cisp_hw_t8112 = {
    .soc_id                  = APPLE_ISP_SOC_T8112,
    .isp_base                = 0x22A000000ULL,
    .aux_pmgr_base           = 0x23B700000ULL,
    .dart0_base              = ISP_CISP_DART0_PHYS_T8112,
    .dart1_base              = ISP_CISP_DART1_PHYS_T8112,
    .dart2_base              = ISP_CISP_DART2_PHYS_T8112,
    .pmgr_sys_off            = ISP_CISP_PMGR_T8112_ISP_SYS,
    .pmgr_ver_off            = APPLE_ISP_PMGR_T8103_OFF,
    .pmu_base                = 0x23B704000ULL,
    .dsid_count              = 1u,
    .dsid_clr_base0          = 0x200F14000ULL,
    .dsid_clr_base1          = 0ULL,
    .dsid_clr_base2          = 0ULL,
    .dsid_clr_base3          = 0ULL,
    .dsid_clr_range0         = 0x1000u,
    .dsid_clr_range1         = 0u,
    .dsid_clr_range2         = 0u,
    .dsid_clr_range3         = 0u,
    .clock_scratch           = 0x23B3D0560ULL,
    .clock_base              = 0ULL,
    .clock_bit               = 0u,
    .clock_size              = 8u,
    .bandwidth_scratch       = 0x23B3D05D0ULL,
    .bandwidth_base          = 0ULL,
    .bandwidth_bit           = 0u,
    .bandwidth_size          = 8u,
    .mbox_irq_enable_off     = ISP_CISP_MBOX_IRQ_ENABLE,
    .meta_size               = ISP_CISP_META_SIZE_T8112,
    .default_platform_id     = 14u, /* Mac14,2 J413 sensor-type = 0x0e */
    .default_temporal_filter = 0u,  /* isp-imx558-cfg0.dtsi sets temporal-filter = 0 */
    .scl1                    = false,
    .lpdp                    = false,
    .setfile_64bit           = true
};

static const apple_isp_cisp_hw_t g_cisp_hw_t6020 = {
    .soc_id                  = APPLE_ISP_SOC_T6020,
    .isp_base                = 0x38A000000ULL,
    .aux_pmgr_base           = 0x290280000ULL,
    .dart0_base              = 0x38C4A8000ULL,
    .dart1_base              = 0x38C4B4000ULL,
    .dart2_base              = 0x38C4BC000ULL,
    .pmgr_sys_off            = APPLE_ISP_PMGR_T6020_OFF,
    .pmgr_ver_off            = APPLE_ISP_PMGR_T6020_OFF,
    .pmu_base                = 0x290284000ULL,
    .dsid_count              = 1u,
    .dsid_clr_base0          = 0x200F14000ULL,
    .dsid_clr_base1          = 0ULL,
    .dsid_clr_base2          = 0ULL,
    .dsid_clr_base3          = 0ULL,
    .dsid_clr_range0         = 0x1000u,
    .dsid_clr_range1         = 0u,
    .dsid_clr_range2         = 0u,
    .dsid_clr_range3         = 0u,
    .clock_scratch           = 0x28E3D10A8ULL,
    .clock_base              = 0ULL,
    .clock_bit               = 0u,
    .clock_size              = 8u,
    .bandwidth_scratch       = 0x28E3D1200ULL,
    .bandwidth_base          = 0ULL,
    .bandwidth_bit           = 0u,
    .bandwidth_size          = 8u,
    .mbox_irq_enable_off     = ISP_CISP_MBOX_IRQ_ENABLE,
    .meta_size               = ISP_CISP_META_SIZE_T8112,
    .default_platform_id     = 14u,
    .default_temporal_filter = 0u,
    .scl1                    = true,
    .lpdp                    = true,
    .setfile_64bit           = true
};

static const apple_isp_cisp_hw_t g_cisp_hw_t8132 = {
    .soc_id                  = APPLE_ISP_SOC_T8132,
    .isp_base                = 0x48C000000ULL,
    .aux_pmgr_base           = ISP_CISP_AUX_PMGR_PHYS_T8132,
    .dart0_base              = ISP_CISP_DART0_PHYS_T8132,
    .dart1_base              = ISP_CISP_DART1_PHYS_T8132,
    .dart2_base              = ISP_CISP_DART2_PHYS_T8132,
    .pmgr_sys_off            = ISP_CISP_PMGR_M4_SYS,
    .pmgr_ver_off            = APPLE_ISP_PMGR_M4_OFF,
    .pmu_base                = 0x380704000ULL,
    .dsid_count              = 1u,
    .dsid_clr_base0          = 0x48E914000ULL,
    .dsid_clr_base1          = 0ULL,
    .dsid_clr_base2          = 0ULL,
    .dsid_clr_base3          = 0ULL,
    .dsid_clr_range0         = 0x1000u,
    .dsid_clr_range1         = 0u,
    .dsid_clr_range2         = 0u,
    .dsid_clr_range3         = 0u,
    /* Physical addresses passed in CISP_OP_PMP_CTRL_SET FW payload only; NEVER access via host BAR1 (0x18000). */
    .clock_scratch           = 0x380720000ULL,
    .clock_base              = 0ULL,
    .clock_bit               = 0u,
    .clock_size              = 8u,
    .bandwidth_scratch       = 0x380720008ULL,
    .bandwidth_base          = 0ULL,
    .bandwidth_bit           = 0u,
    .bandwidth_size          = 8u,
    .mbox_irq_enable_off     = ISP_CISP_MBOX_IRQ_ENABLE_M3,
    .meta_size               = ISP_CISP_META_SIZE_T6031,
    .default_platform_id     = ISP_CISP_PLATFORM_ID_T8132,
    .default_temporal_filter = 0u,
    .scl1                    = true,
    .lpdp                    = true,
    .setfile_64bit           = true
};

static const apple_isp_cisp_hw_t g_cisp_hw_t6040 = {
    .soc_id                  = APPLE_ISP_SOC_T6040,
    .isp_base                = 0x580000000ULL,
    .aux_pmgr_base           = ISP_CISP_AUX_PMGR_PHYS_T6041,
    .dart0_base              = ISP_CISP_DART0_PHYS_T6041,
    .dart1_base              = ISP_CISP_DART1_PHYS_T6041,
    .dart2_base              = ISP_CISP_DART2_PHYS_T6041,
    .pmgr_sys_off            = ISP_CISP_PMGR_M4_SYS,
    .pmgr_ver_off            = APPLE_ISP_PMGR_M4_OFF,
    .pmu_base                = 0x502284000ULL,
    .dsid_count              = 1u,
    .dsid_clr_base0          = 0x582914000ULL,
    .dsid_clr_base1          = 0ULL,
    .dsid_clr_base2          = 0ULL,
    .dsid_clr_base3          = 0ULL,
    .dsid_clr_range0         = 0x1000u,
    .dsid_clr_range1         = 0u,
    .dsid_clr_range2         = 0u,
    .dsid_clr_range3         = 0u,
    .clock_scratch           = 0x5022A0000ULL,
    .clock_base              = 0ULL,
    .clock_bit               = 0u,
    .clock_size              = 8u,
    .bandwidth_scratch       = 0x5022A0008ULL,
    .bandwidth_base          = 0ULL,
    .bandwidth_bit           = 0u,
    .bandwidth_size          = 8u,
    .mbox_irq_enable_off     = ISP_CISP_MBOX_IRQ_ENABLE_M3,
    .meta_size               = ISP_CISP_META_SIZE_T6031,
    .default_platform_id     = ISP_CISP_PLATFORM_ID_T6041,
    .default_temporal_filter = 0u,
    .scl1                    = true,
    .lpdp                    = true,
    .setfile_64bit           = true
};

static const apple_isp_cisp_hw_t g_cisp_hw_t6041 = {
    .soc_id                  = APPLE_ISP_SOC_T6041,
    .isp_base                = 0x580000000ULL,
    .aux_pmgr_base           = ISP_CISP_AUX_PMGR_PHYS_T6041,
    .dart0_base              = ISP_CISP_DART0_PHYS_T6041,
    .dart1_base              = ISP_CISP_DART1_PHYS_T6041,
    .dart2_base              = ISP_CISP_DART2_PHYS_T6041,
    .pmgr_sys_off            = ISP_CISP_PMGR_M4_SYS,
    .pmgr_ver_off            = APPLE_ISP_PMGR_M4_OFF,
    .pmu_base                = 0x502284000ULL,
    .dsid_count              = 1u,
    .dsid_clr_base0          = 0x582914000ULL,
    .dsid_clr_base1          = 0ULL,
    .dsid_clr_base2          = 0ULL,
    .dsid_clr_base3          = 0ULL,
    .dsid_clr_range0         = 0x1000u,
    .dsid_clr_range1         = 0u,
    .dsid_clr_range2         = 0u,
    .dsid_clr_range3         = 0u,
    .clock_scratch           = 0x5022A0000ULL,
    .clock_base              = 0ULL,
    .clock_bit               = 0u,
    .clock_size              = 8u,
    .bandwidth_scratch       = 0x5022A0008ULL,
    .bandwidth_base          = 0ULL,
    .bandwidth_bit           = 0u,
    .bandwidth_size          = 8u,
    .mbox_irq_enable_off     = ISP_CISP_MBOX_IRQ_ENABLE_M3,
    .meta_size               = ISP_CISP_META_SIZE_T6031,
    .default_platform_id     = ISP_CISP_PLATFORM_ID_T6041,
    .default_temporal_filter = 0u,
    .scl1                    = true,
    .lpdp                    = true,
    .setfile_64bit           = true
};

typedef struct cisp_pmgr_domain {
    uint32_t offset;
    bool     force_disable;
    bool     force_reset;
} cisp_pmgr_domain_t;

/* Exact T8112 ISP sub-domain order from t8112.dtsi + t8112-pmgr.dtsi */
static const cisp_pmgr_domain_t g_t8112_pmgr_subdomains[ISP_CISP_PMGR_SUBDOMAIN_COUNT] = {
    { 0x4000u, true,  false }, /* ps_isp_set0  */
    { 0x4008u, true,  true  }, /* ps_isp_set1  */
    { 0x4010u, true,  true  }, /* ps_isp_set2  */
    { 0x4018u, false, false }, /* ps_isp_fe    */
    { 0x4020u, false, false }, /* ps_isp_set4  */
    { 0x4028u, false, false }, /* ps_isp_set5  */
    { 0x4030u, false, false }, /* ps_isp_set6  */
    { 0x4038u, false, false }, /* ps_isp_set7  */
    { 0x4040u, false, false }, /* ps_isp_set8  */
    { 0x4048u, false, false }, /* ps_isp_set9  */
    { 0x4058u, false, false }, /* ps_isp_set10 */
    { 0x4060u, false, false }, /* ps_isp_set11 */
    { 0x4050u, false, false }  /* ps_isp_set12 */
};

/* M4 (T8132 / T6040 / T6041) ISP sub-domains within aux_pmgr [0x4000..0x402C) */
static const cisp_pmgr_domain_t g_m4_pmgr_subdomains[ISP_CISP_PMGR_M4_SUBDOMAIN_COUNT] = {
    { 0x4000u, false, false },
    { 0x4008u, false, false },
    { 0x4010u, false, false },
    { 0x4018u, false, false },
    { 0x4020u, false, false },
    { 0x4028u, false, false }
};

static bool cisp_soc_is_m4(apple_isp_soc_id_t soc_id)
{
    return (soc_id == APPLE_ISP_SOC_T8132 ||
            soc_id == APPLE_ISP_SOC_T6040 ||
            soc_id == APPLE_ISP_SOC_T6041);
}

const apple_isp_cisp_hw_t *apple_isp_cisp_get_hw(apple_isp_soc_id_t soc_id)
{
    switch (soc_id) {
    case APPLE_ISP_SOC_T8103:
        return &g_cisp_hw_t8103;
    case APPLE_ISP_SOC_T8112:
        return &g_cisp_hw_t8112;
    case APPLE_ISP_SOC_T6020:
    case APPLE_ISP_SOC_T6021:
        return &g_cisp_hw_t6020;
    case APPLE_ISP_SOC_T8132:
        return &g_cisp_hw_t8132;
    case APPLE_ISP_SOC_T6040:
        return &g_cisp_hw_t6040;
    case APPLE_ISP_SOC_T6041:
        return &g_cisp_hw_t6041;
    default:
        return &g_cisp_hw_t8112;
    }
}

void apple_isp_cisp_classify_bars(const apple_isp_mmio_desc_t *bars,
                                  uint32_t bar_count,
                                  apple_isp_bar_map_result_t *out)
{
    if (out == NULL) {
        return;
    }
    cisp_memzero(out, sizeof(*out));
    for (uint32_t b = 0u; b < 7u; ++b) {
        out->bank_bar_idx[b] = -1;
    }
    if (bars == NULL || bar_count == 0u) {
        return;
    }

    for (uint32_t i = 0u; i < bar_count && i < ISP_CISP_BAR_MAP_MAX; ++i) {
        uint64_t pa  = bars[i].phys_base;
        uint64_t len = bars[i].length;

        if (i == 0u || pa == 0x22A000000ULL || pa == 0x38A000000ULL ||
            pa == 0x48C000000ULL || pa == 0x480000000ULL || pa == 0x580000000ULL) {
            out->bank_bar_idx[APPLE_ISP_BANK_ISP] = (int32_t)i;
            out->isp_base = pa;

            /* Support untrimmed raw ADT/IODT reg[0] containing CISP MBOX/GPIO/MBOX2 */
            if (pa == 0x22A000000ULL && len >= (uint64_t)(ISP_CISP_MBOX_BAR0_OFFSET + 0x1000u)) {
                out->bank_bar_idx[APPLE_ISP_BANK_CISP_MBOX] = (int32_t)i;
                out->mbox_bar_offset = ISP_CISP_MBOX_BAR0_OFFSET;
                out->has_mbox = true;
            } else if ((pa == 0x48C000000ULL || pa == 0x480000000ULL || pa == 0x580000000ULL) &&
                       !out->has_mbox &&
                       len >= (uint64_t)(ISP_CISP_MBOX_BAR0_OFFSET_M4 + 0x1000u)) {
                out->bank_bar_idx[APPLE_ISP_BANK_CISP_MBOX] = (int32_t)i;
                out->mbox_bar_offset = ISP_CISP_MBOX_BAR0_OFFSET_M4;
                out->has_mbox = true;
            }
        } else if ((pa == 0x23B700000ULL || pa == 0x290280000ULL || pa == 0x2D0700000ULL ||
                    pa == ISP_CISP_AUX_PMGR_PHYS_T8132 || pa == ISP_CISP_AUX_PMGR_PHYS_T6041) &&
                   len >= (uint64_t)(ISP_CISP_PMGR_M4_SYS + 4u)) {
            out->bank_bar_idx[APPLE_ISP_BANK_AUX] = (int32_t)i;
            out->aux_size = len;
            out->has_pmgr = true;
        } else if (pa == ISP_CISP_MBOX_PHYS_T8112 || pa == 0x38C4C4000ULL ||
                   pa == ISP_CISP_MBOX_PHYS_T8132 || pa == ISP_CISP_MBOX_PHYS_T6041 ||
                   pa == 0x48E924000ULL || pa == 0x582924000ULL ||
                   pa == 0x48E8FC000ULL || pa == 0x48E91C000ULL ||
                   pa == 0x4828FC000ULL || pa == 0x5828FC000ULL ||
                   pa == 0x48291C000ULL || pa == 0x58291C000ULL) {
            out->bank_bar_idx[APPLE_ISP_BANK_CISP_MBOX] = (int32_t)i;
            /* M4 (T8132/T6040/T6041) 0x8000 window starting at 0x48E920000 / 0x582920000
             * places CISP MBOX/GPIO/MBOX2 at +0x4000 (0x48E924000 / 0x582924000). */
            if ((pa == ISP_CISP_MBOX_PHYS_T8132 || pa == ISP_CISP_MBOX_PHYS_T6041) &&
                len >= 0x5000ULL) {
                out->mbox_bar_offset = 0x4000u;
            } else {
                out->mbox_bar_offset = 0u;
            }
            out->has_mbox = true;
        } else if (pa == ISP_CISP_DART0_PHYS_T8112 || pa == 0x38C4A8000ULL ||
                   pa == ISP_CISP_DART0_PHYS_T8132 || pa == ISP_CISP_DART0_PHYS_T6041) {
            out->bank_bar_idx[APPLE_ISP_BANK_DART] = (int32_t)i;
            out->dart_mask |= APPLE_ISP_MDART_MASK_DART0;
            out->dart0_base = pa;
            out->dart0_size = (uint32_t)len;
        } else if (pa == ISP_CISP_DART1_PHYS_T8112 || pa == 0x38C4B4000ULL ||
                   pa == ISP_CISP_DART1_PHYS_T8132 || pa == ISP_CISP_DART1_PHYS_T6041) {
            out->bank_bar_idx[APPLE_ISP_BANK_DART1] = (int32_t)i;
            out->dart_mask |= APPLE_ISP_MDART_MASK_DART1;
        } else if (pa == ISP_CISP_DART2_PHYS_T8112 || pa == 0x38C4BC000ULL ||
                   pa == ISP_CISP_DART2_PHYS_T8132 || pa == ISP_CISP_DART2_PHYS_T6041) {
            out->bank_bar_idx[APPLE_ISP_BANK_DART2] = (int32_t)i;
            out->dart_mask |= APPLE_ISP_MDART_MASK_DART2;
        }
    }
}

bool apple_isp_cisp_get_j413_preset(uint32_t width, uint32_t height,
                                    apple_isp_cisp_preset_t *out_preset)
{
    if (out_preset == NULL) {
        return false;
    }
    cisp_memzero(out_preset, sizeof(*out_preset));

    if (width == 1920u && height == 1080u) {
        out_preset->config_index  = 0u;
        out_preset->input_w       = 1920u;
        out_preset->input_h       = 1920u;
        out_preset->crop_x        = 0u;
        out_preset->crop_y        = 420u;
        out_preset->crop_w        = 1920u;
        out_preset->crop_h        = 1080u;
        out_preset->output_w      = 1920u;
        out_preset->output_h      = 1080u;
        out_preset->strides[0]    = 1920u;
        out_preset->strides[1]    = 1920u;
        out_preset->strides[2]    = 0u;
        out_preset->plane_size[0] = 1920u * 1080u;
        out_preset->plane_size[1] = 1920u * 540u;
        out_preset->total_size    = out_preset->plane_size[0] + out_preset->plane_size[1];
        return true;
    }
    if (width == 1280u && height == 720u) {
        out_preset->config_index  = 0u;
        out_preset->input_w       = 1920u;
        out_preset->input_h       = 1920u;
        out_preset->crop_x        = 0u;
        out_preset->crop_y        = 420u;
        out_preset->crop_w        = 1920u;
        out_preset->crop_h        = 1080u;
        out_preset->output_w      = 1280u;
        out_preset->output_h      = 720u;
        out_preset->strides[0]    = 1280u;
        out_preset->strides[1]    = 1280u;
        out_preset->strides[2]    = 0u;
        out_preset->plane_size[0] = 1280u * 720u;
        out_preset->plane_size[1] = 1280u * 360u;
        out_preset->total_size    = out_preset->plane_size[0] + out_preset->plane_size[1];
        return true;
    }
    return false;
}

bool apple_isp_cisp_get_m4_preset(uint32_t width, uint32_t height,
                                  bool center_stage,
                                  apple_isp_cisp_preset_t *out_preset)
{
    if (out_preset == NULL) {
        return false;
    }
    cisp_memzero(out_preset, sizeof(*out_preset));

    if (width == APPLE_ISP_MP12_WIDTH && height == APPLE_ISP_MP12_HEIGHT) {
        out_preset->config_index  = 0u;
        out_preset->input_w       = APPLE_ISP_MP12_WIDTH;
        out_preset->input_h       = APPLE_ISP_MP12_HEIGHT;
        out_preset->crop_x        = 0u;
        out_preset->crop_y        = 0u;
        out_preset->crop_w        = APPLE_ISP_MP12_WIDTH;
        out_preset->crop_h        = APPLE_ISP_MP12_HEIGHT;
        out_preset->output_w      = APPLE_ISP_MP12_WIDTH;
        out_preset->output_h      = APPLE_ISP_MP12_HEIGHT;
        out_preset->strides[0]    = APPLE_ISP_MP12_WIDTH;
        out_preset->strides[1]    = APPLE_ISP_MP12_WIDTH;
        out_preset->strides[2]    = 0u;
        out_preset->plane_size[0] = APPLE_ISP_MP12_WIDTH * APPLE_ISP_MP12_HEIGHT;
        out_preset->plane_size[1] = APPLE_ISP_MP12_WIDTH * (APPLE_ISP_MP12_HEIGHT / 2u);
        out_preset->total_size    = out_preset->plane_size[0] + out_preset->plane_size[1];
        return true;
    }

    if (width == APPLE_ISP_QHD1440_WIDTH && height == APPLE_ISP_QHD1440_HEIGHT) {
        out_preset->config_index  = 0u;
        out_preset->input_w       = APPLE_ISP_MP12_WIDTH;
        out_preset->input_h       = APPLE_ISP_MP12_HEIGHT;
        if (center_stage) {
            out_preset->crop_w    = APPLE_ISP_QHD1440_WIDTH;
            out_preset->crop_h    = APPLE_ISP_QHD1440_HEIGHT;
            out_preset->crop_x    = (APPLE_ISP_MP12_WIDTH - APPLE_ISP_QHD1440_WIDTH) / 2u;  /* 736 */
            out_preset->crop_y    = (APPLE_ISP_MP12_HEIGHT - APPLE_ISP_QHD1440_HEIGHT) / 2u; /* 792 */
        } else {
            out_preset->crop_x    = 0u;
            out_preset->crop_y    = 378u; /* Centered 16:9 (4032x2268) inside 4032x3024 */
            out_preset->crop_w    = APPLE_ISP_MP12_WIDTH;
            out_preset->crop_h    = 2268u;
        }
        out_preset->output_w      = APPLE_ISP_QHD1440_WIDTH;
        out_preset->output_h      = APPLE_ISP_QHD1440_HEIGHT;
        out_preset->strides[0]    = APPLE_ISP_QHD1440_WIDTH;
        out_preset->strides[1]    = APPLE_ISP_QHD1440_WIDTH;
        out_preset->strides[2]    = 0u;
        out_preset->plane_size[0] = APPLE_ISP_QHD1440_WIDTH * APPLE_ISP_QHD1440_HEIGHT;
        out_preset->plane_size[1] = APPLE_ISP_QHD1440_WIDTH * (APPLE_ISP_QHD1440_HEIGHT / 2u);
        out_preset->total_size    = out_preset->plane_size[0] + out_preset->plane_size[1];
        return true;
    }

    if (width == APPLE_ISP_FHD1080_WIDTH && height == APPLE_ISP_FHD1080_HEIGHT) {
        out_preset->config_index  = 0u;
        out_preset->input_w       = APPLE_ISP_MP12_WIDTH;
        out_preset->input_h       = APPLE_ISP_MP12_HEIGHT;
        if (center_stage) {
            out_preset->crop_w    = APPLE_ISP_QHD1440_WIDTH;
            out_preset->crop_h    = APPLE_ISP_QHD1440_HEIGHT;
            out_preset->crop_x    = (APPLE_ISP_MP12_WIDTH - APPLE_ISP_QHD1440_WIDTH) / 2u;
            out_preset->crop_y    = (APPLE_ISP_MP12_HEIGHT - APPLE_ISP_QHD1440_HEIGHT) / 2u;
        } else {
            out_preset->crop_x    = 0u;
            out_preset->crop_y    = 378u;
            out_preset->crop_w    = APPLE_ISP_MP12_WIDTH;
            out_preset->crop_h    = 2268u;
        }
        out_preset->output_w      = APPLE_ISP_FHD1080_WIDTH;
        out_preset->output_h      = APPLE_ISP_FHD1080_HEIGHT;
        out_preset->strides[0]    = APPLE_ISP_FHD1080_WIDTH;
        out_preset->strides[1]    = APPLE_ISP_FHD1080_WIDTH;
        out_preset->strides[2]    = 0u;
        out_preset->plane_size[0] = APPLE_ISP_FHD1080_WIDTH * APPLE_ISP_FHD1080_HEIGHT;
        out_preset->plane_size[1] = APPLE_ISP_FHD1080_WIDTH * (APPLE_ISP_FHD1080_HEIGHT / 2u);
        out_preset->total_size    = out_preset->plane_size[0] + out_preset->plane_size[1];
        return true;
    }

    if (width == APPLE_ISP_HD720_WIDTH && height == APPLE_ISP_HD720_HEIGHT) {
        out_preset->config_index  = 0u;
        out_preset->input_w       = APPLE_ISP_MP12_WIDTH;
        out_preset->input_h       = APPLE_ISP_MP12_HEIGHT;
        if (center_stage) {
            out_preset->crop_w    = APPLE_ISP_FHD1080_WIDTH;
            out_preset->crop_h    = APPLE_ISP_FHD1080_HEIGHT;
            out_preset->crop_x    = (APPLE_ISP_MP12_WIDTH - APPLE_ISP_FHD1080_WIDTH) / 2u;
            out_preset->crop_y    = (APPLE_ISP_MP12_HEIGHT - APPLE_ISP_FHD1080_HEIGHT) / 2u;
        } else {
            out_preset->crop_x    = 0u;
            out_preset->crop_y    = 378u;
            out_preset->crop_w    = APPLE_ISP_MP12_WIDTH;
            out_preset->crop_h    = 2268u;
        }
        out_preset->output_w      = APPLE_ISP_HD720_WIDTH;
        out_preset->output_h      = APPLE_ISP_HD720_HEIGHT;
        out_preset->strides[0]    = APPLE_ISP_HD720_WIDTH;
        out_preset->strides[1]    = APPLE_ISP_HD720_WIDTH;
        out_preset->strides[2]    = 0u;
        out_preset->plane_size[0] = APPLE_ISP_HD720_WIDTH * APPLE_ISP_HD720_HEIGHT;
        out_preset->plane_size[1] = APPLE_ISP_HD720_WIDTH * (APPLE_ISP_HD720_HEIGHT / 2u);
        out_preset->total_size    = out_preset->plane_size[0] + out_preset->plane_size[1];
        return true;
    }

    return false;
}

bool apple_isp_cisp_get_preset(apple_isp_soc_id_t soc_id,
                               uint32_t width, uint32_t height,
                               bool center_stage,
                               apple_isp_cisp_preset_t *out_preset)
{
    if (cisp_soc_is_m4(soc_id)) {
        return apple_isp_cisp_get_m4_preset(width, height, center_stage, out_preset);
    }
    return apple_isp_cisp_get_j413_preset(width, height, out_preset);
}

void apple_isp_cisp_apply_ptz_to_preset(const apple_isp_cisp_controls_t *ctrl,
                                        apple_isp_cisp_preset_t *preset)
{
    uint32_t eff_zoom;
    int32_t eff_pan;
    int32_t eff_tilt;
    uint32_t crop_w;
    uint32_t crop_h;
    uint32_t avail_x;
    uint32_t avail_y;
    int64_t cx;
    int64_t cy;

    if (ctrl == NULL || preset == NULL || preset->input_w < 64u || preset->input_h < 64u) {
        return;
    }

    eff_zoom = (uint32_t)cisp_clamp_i32(ctrl->zoom, 100, 400);
    eff_pan  = cisp_clamp_i32(ctrl->pan, -45, 45);
    eff_tilt = cisp_clamp_i32(ctrl->tilt, -45, 45);

    crop_w = (preset->crop_w != 0u && preset->crop_w <= preset->input_w)
           ? preset->crop_w
           : preset->input_w;
    crop_h = (preset->crop_h != 0u && preset->crop_h <= preset->input_h)
           ? preset->crop_h
           : preset->input_h;

    if (eff_zoom > 100u) {
        crop_w = (crop_w * 100u) / eff_zoom;
        crop_h = (crop_h * 100u) / eff_zoom;
    }
    if (crop_w < 320u) {
        crop_w = (preset->input_w >= 320u) ? 320u : preset->input_w;
    }
    if (crop_h < 180u) {
        crop_h = (preset->input_h >= 180u) ? 180u : preset->input_h;
    }
    crop_w &= ~1u;
    crop_h &= ~1u;
    if (crop_w > preset->input_w) {
        crop_w = preset->input_w & ~1u;
    }
    if (crop_h > preset->input_h) {
        crop_h = preset->input_h & ~1u;
    }

    avail_x = preset->input_w - crop_w;
    avail_y = preset->input_h - crop_h;

    cx = (int64_t)(avail_x / 2u) + (((int64_t)eff_pan * (int64_t)(avail_x / 2u)) / 45LL);
    cy = (int64_t)(avail_y / 2u) + (((int64_t)eff_tilt * (int64_t)(avail_y / 2u)) / 45LL);

    if (cx < 0LL) {
        cx = 0LL;
    } else if (cx > (int64_t)avail_x) {
        cx = (int64_t)avail_x;
    }
    if (cy < 0LL) {
        cy = 0LL;
    } else if (cy > (int64_t)avail_y) {
        cy = (int64_t)avail_y;
    }

    preset->crop_x = ((uint32_t)cx) & ~1u;
    preset->crop_y = ((uint32_t)cy) & ~1u;
    preset->crop_w = crop_w;
    preset->crop_h = crop_h;
}

int32_t apple_isp_cisp_exposure_ev_to_us(int32_t ev)
{
    int32_t clamped = cisp_clamp_i32(ev, -13, -1);
    uint32_t shift  = (uint32_t)(-clamped);
    uint32_t us     = 1000000u >> shift;
    return (int32_t)cisp_clamp_u32(us, 100u, 33333u);
}

void apple_isp_cisp_controls_default(apple_isp_cisp_controls_t *ctrl)
{
    if (ctrl == NULL) {
        return;
    }
    cisp_memzero(ctrl, sizeof(*ctrl));
    ctrl->exposure_ev         = -6;
    ctrl->exposure_us         = 16667u;
    ctrl->auto_exposure       = true;
    ctrl->zoom                = 100;
    ctrl->pan                 = 0;
    ctrl->tilt                = 0;
    ctrl->focus               = 0;
    ctrl->auto_focus          = true;
    ctrl->center_stage_enable = false;
    ctrl->brightness          = 0;
    ctrl->contrast            = 100;
    ctrl->white_balance       = 5500;
    ctrl->auto_white_balance  = true;
    ctrl->gain                = 200;
    ctrl->backlight_comp      = 0;
}

apple_isp_status_t apple_isp_cisp_validate_controls(const apple_isp_cisp_t *cisp,
                                                    apple_isp_cisp_controls_t *ctrl)
{
    if (ctrl == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    ctrl->exposure_ev   = cisp_clamp_i32(ctrl->exposure_ev, -13, -1);
    ctrl->exposure_us   = cisp_clamp_u32(ctrl->exposure_us, 100u, 33333u);
    ctrl->zoom          = cisp_clamp_i32(ctrl->zoom, 100, 400);
    ctrl->pan           = cisp_clamp_i32(ctrl->pan, -45, 45);
    ctrl->tilt          = cisp_clamp_i32(ctrl->tilt, -45, 45);
    ctrl->focus         = cisp_clamp_i32(ctrl->focus, 0, 255);
    ctrl->brightness    = cisp_clamp_i32(ctrl->brightness, -100, 100);
    ctrl->contrast      = cisp_clamp_i32(ctrl->contrast, 0, 200);
    ctrl->white_balance = cisp_clamp_i32(ctrl->white_balance, 2500, 10000);
    ctrl->gain          = cisp_clamp_i32(ctrl->gain, 100, 6400);
    ctrl->backlight_comp = cisp_clamp_i32(ctrl->backlight_comp, 0, 1);

    if (cisp == NULL || !cisp->has_center_stage) {
        ctrl->center_stage_enable = false;
    }
    return APPLE_ISP_OK;
}

static bool cisp_seg_valid(uint64_t phys, uint64_t iova, uint64_t size,
                           uint64_t vm_base, uint64_t vm_size)
{
    uint64_t rel_iova;

    if (size == 0ULL || phys == 0ULL) {
        return false;
    }
    if ((phys & APPLE_ISP_PAGE_MASK) != 0ULL ||
        (iova & APPLE_ISP_PAGE_MASK) != 0ULL ||
        (size & APPLE_ISP_PAGE_MASK) != 0ULL) {
        return false;
    }
    if (phys > UINT64_MAX - size || iova > UINT64_MAX - size) {
        return false;
    }
    if ((phys + size - 1ULL) >= (1ULL << APPLE_ISP_DART_MAX_PA_BITS)) {
        return false;
    }
    if (iova < vm_base) {
        return false;
    }
    rel_iova = iova - vm_base;
    if (rel_iova > vm_size || size > (vm_size - rel_iova)) {
        return false;
    }
    return true;
}

bool apple_isp_el2_cam_info_valid(const apple_isp_el2_cam_info_t *info)
{
    uint64_t vm_base;
    uint64_t vm_sz;

    if (info == NULL) {
        return false;
    }
    if (info->magic != APPLE_ISP_EL2_CAM_INFO_MAGIC ||
        info->version < APPLE_ISP_EL2_CAM_INFO_VER) {
        return false;
    }
    if ((info->flags & APPLE_ISP_EL2_FLAG_FW_LOADED) == 0u) {
        return false;
    }
    vm_sz = (info->vm_size != 0ULL) ? info->vm_size : ISP_CISP_DEFAULT_VM_SIZE;
    if (vm_sz > ((uint64_t)APPLE_ISP_MDART_MAX_L2 * APPLE_ISP_MDART_L2_SPAN) ||
        (vm_sz & APPLE_ISP_PAGE_MASK) != 0ULL) {
        return false;
    }
    /* Derive 64 GiB-aligned vm_base from seg0_iova: 0 on M1/M2, 0x10000000000 on M4.
     * Clamp strictly within the T8132 ISP DART 41-bit input width (< 1ULL << 41). */
    vm_base = info->seg0_iova & APPLE_ISP_MDART_VM_BASE_MASK;
    if (info->seg0_iova >= APPLE_ISP_MDART_MAX_IOVA ||
        vm_base >= APPLE_ISP_MDART_MAX_IOVA ||
        vm_sz > (APPLE_ISP_MDART_MAX_IOVA - vm_base)) {
        return false;
    }
    if (!cisp_seg_valid(info->seg0_phys, info->seg0_iova, info->seg0_size, vm_base, vm_sz) ||
        !cisp_seg_valid(info->seg1_phys, info->seg1_iova, info->seg1_size, vm_base, vm_sz) ||
        !cisp_seg_valid(info->heap_phys, info->heap_iova, info->heap_size, vm_base, vm_sz)) {
        return false;
    }
    if (info->heap_top < (info->heap_iova + info->heap_size) ||
        (info->heap_top & APPLE_ISP_PAGE_MASK) != 0ULL ||
        info->heap_top < vm_base ||
        (info->heap_top - vm_base) >= vm_sz) {
        return false;
    }
    return true;
}

const char *apple_isp_cisp_stage_name(apple_isp_cisp_stage_t stage)
{
    switch (stage) {
    case APPLE_ISP_STAGE_UNINIT:               return "UNINIT";
    case APPLE_ISP_STAGE_BARS_MAPPED:          return "BARS_MAPPED";
    case APPLE_ISP_STAGE_NO_MBOX_BAR:          return "NO_MBOX_BAR";
    case APPLE_ISP_STAGE_NO_FW_SEGMENTS:       return "NO_FW_SEGMENTS";
    case APPLE_ISP_STAGE_DART_INIT_FAILED:     return "DART_INIT_FAILED";
    case APPLE_ISP_STAGE_DART_READY:           return "DART_READY";
    case APPLE_ISP_STAGE_PMGR_FAILED:          return "PMGR_FAILED";
    case APPLE_ISP_STAGE_BOOT_STAGE1_TIMEOUT:  return "BOOT_STAGE1_TIMEOUT";
    case APPLE_ISP_STAGE_BOOT_STAGE2_TIMEOUT:  return "BOOT_STAGE2_TIMEOUT";
    case APPLE_ISP_STAGE_BOOT_STAGE3_TIMEOUT:  return "BOOT_STAGE3_TIMEOUT";
    case APPLE_ISP_STAGE_CMD_PROC_FAILED:      return "CMD_PROC_FAILED";
    case APPLE_ISP_STAGE_SENSOR_DETECT_FAILED: return "SENSOR_DETECT_FAILED";
    case APPLE_ISP_STAGE_READY:                return "READY";
    case APPLE_ISP_STAGE_CONFIGURED:           return "CONFIGURED";
    case APPLE_ISP_STAGE_STREAMING:            return "STREAMING";
    case APPLE_ISP_STAGE_STOPPED:              return "STOPPED";
    default:                                   return "UNKNOWN";
    }
}

const char *apple_isp_cisp_sensor_name(uint32_t sensor_version)
{
    switch (sensor_version) {
    case ISP_CISP_SENSOR_IMX558: return "Sony IMX558 (1080p FaceTime HD)";
    case ISP_CISP_SENSOR_IMX248: return "Sony IMX248 (720p FaceTime HD)";
    case ISP_CISP_SENSOR_IMX364: return "Sony IMX364 (1080p Studio Display)";
    default:                     return "Unknown Apple ISP Sensor";
    }
}

/* ==========================================================================
 * 1. 2-Level Multi-DART-T8110 IOMMU Manager (isp_dart0 / isp_dart1 / isp_dart2)
 * ========================================================================== */

static uint32_t mdart_bank_for_idx(uint32_t idx)
{
    if (idx == 0u) {
        return APPLE_ISP_BANK_DART;
    }
    if (idx == 1u) {
        return APPLE_ISP_BANK_DART1;
    }
    return APPLE_ISP_BANK_DART2;
}

static uint64_t mdart_encode_l1_entry(uint64_t l2_pa)
{
    return (((l2_pa >> APPLE_DART_T8110_PTE_PADDR_SHIFT) & APPLE_DART_T8110_PTE_PADDR_MASK) |
            APPLE_DART_T8110_PTE_VALID);
}

static bool mdart_range_overlaps(const apple_isp_mdart_t *mdart, uint64_t start, uint64_t size)
{
    uint64_t end = start + size;
    for (uint32_t i = 0u; i < APPLE_ISP_MDART_MAX_MAPS; ++i) {
        const apple_isp_mdart_region_t *r = &mdart->regions[i];
        if (!r->in_use) {
            continue;
        }
        if (start < (r->iova + r->size) && end > r->iova) {
            return true;
        }
    }
    return false;
}

static apple_isp_status_t mdart_ensure_l2(apple_isp_mdart_t *mdart, uint32_t l1_idx)
{
    void *virt = NULL;
    uint64_t pa = 0ULL;

    if (l1_idx >= APPLE_ISP_MDART_MAX_L2) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (mdart->l2_virt[l1_idx] != NULL) {
        return APPLE_ISP_OK;
    }
    if (mdart->dma.alloc_dma == NULL ||
        !mdart->dma.alloc_dma(mdart->dma.ctx, APPLE_ISP_PAGE_SIZE, &virt, &pa)) {
        return APPLE_ISP_ERR_NOMEM;
    }
    if (virt == NULL || (pa & APPLE_ISP_PAGE_MASK) != 0ULL ||
        pa >= (1ULL << APPLE_ISP_DART_MAX_PA_BITS)) {
        if (mdart->dma.free_dma != NULL && virt != NULL) {
            mdart->dma.free_dma(mdart->dma.ctx, virt, pa, APPLE_ISP_PAGE_SIZE);
        }
        return APPLE_ISP_ERR_BOUNDS;
    }
    cisp_memzero(virt, APPLE_ISP_PAGE_SIZE);
    cisp_wmb(&mdart->dma);

    mdart->l2_virt[l1_idx] = (uint64_t *)virt;
    mdart->l2_pa[l1_idx]   = pa;
    mdart->l1_virt[l1_idx] = mdart_encode_l1_entry(pa);
    mdart->l2_count++;
    cisp_wmb(&mdart->dma);
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_mdart_init(apple_isp_mdart_t *mdart,
                                        const apple_isp_mmio_ops_t *mmio,
                                        const apple_isp_cisp_dma_ops_t *dma,
                                        uint32_t dart_mask,
                                        uint32_t sid,
                                        uint64_t heap_top,
                                        uint64_t vm_size)
{
    void *l0_virt = NULL;
    uint64_t l0_pa = 0ULL;
    void *l1_virt = NULL;
    uint64_t l1_pa = 0ULL;
    uint64_t vm_base;
    bool four_level;

    if (mdart == NULL || mmio == NULL || dma == NULL || dma->alloc_dma == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if ((dart_mask & APPLE_ISP_MDART_MASK_ALL_T8112) == 0u || sid >= 256u) {
        return APPLE_ISP_ERR_ARG;
    }
    vm_base = heap_top & APPLE_ISP_MDART_VM_BASE_MASK;
    if ((heap_top & APPLE_ISP_PAGE_MASK) != 0ULL ||
        (vm_size & APPLE_ISP_PAGE_MASK) != 0ULL ||
        vm_size == 0ULL ||
        vm_base >= APPLE_ISP_MDART_MAX_IOVA ||
        vm_size > (APPLE_ISP_MDART_MAX_IOVA - vm_base) ||
        (heap_top - vm_base) >= vm_size ||
        vm_size > ((uint64_t)APPLE_ISP_MDART_MAX_L2 * APPLE_ISP_MDART_L2_SPAN)) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    four_level = (vm_base >= APPLE_ISP_MDART_L1_SPAN);

    cisp_memzero(mdart, sizeof(*mdart));
    if (four_level) {
        if (!dma->alloc_dma(dma->ctx, APPLE_ISP_PAGE_SIZE, &l0_virt, &l0_pa)) {
            return APPLE_ISP_ERR_NOMEM;
        }
        /* L0 is programmed into T8110 TTBR[29:2] << 14 -> strictly < 42-bit PA */
        if (l0_virt == NULL || l0_pa == 0ULL || (l0_pa & APPLE_ISP_PAGE_MASK) != 0ULL ||
            l0_pa >= APPLE_DART_T8110_TTBR_MAX_PA) {
            if (dma->free_dma != NULL && l0_virt != NULL) {
                dma->free_dma(dma->ctx, l0_virt, l0_pa, APPLE_ISP_PAGE_SIZE);
            }
            return APPLE_ISP_ERR_BOUNDS;
        }
        cisp_memzero(l0_virt, APPLE_ISP_PAGE_SIZE);
    }

    if (!dma->alloc_dma(dma->ctx, APPLE_ISP_PAGE_SIZE, &l1_virt, &l1_pa)) {
        if (dma->free_dma != NULL && l0_virt != NULL) {
            dma->free_dma(dma->ctx, l0_virt, l0_pa, APPLE_ISP_PAGE_SIZE);
        }
        return APPLE_ISP_ERR_NOMEM;
    }
    /* When !four_level, L1 is installed directly in T8110 TTBR -> strictly < 42-bit PA */
    {
        uint64_t l1_max_pa = four_level ? (1ULL << APPLE_ISP_DART_MAX_PA_BITS)
                                        : APPLE_DART_T8110_TTBR_MAX_PA;
        if (l1_virt == NULL || l1_pa == 0ULL || (l1_pa & APPLE_ISP_PAGE_MASK) != 0ULL ||
            l1_pa >= l1_max_pa) {
            if (dma->free_dma != NULL && l1_virt != NULL) {
                dma->free_dma(dma->ctx, l1_virt, l1_pa, APPLE_ISP_PAGE_SIZE);
            }
            if (dma->free_dma != NULL && l0_virt != NULL) {
                dma->free_dma(dma->ctx, l0_virt, l0_pa, APPLE_ISP_PAGE_SIZE);
            }
            return APPLE_ISP_ERR_BOUNDS;
        }
    }
    cisp_memzero(l1_virt, APPLE_ISP_PAGE_SIZE);

    mdart->mmio        = *mmio;
    mdart->dma         = *dma;
    mdart->dart_mask   = dart_mask & APPLE_ISP_MDART_MASK_ALL_T8112;
    mdart->sid         = sid;
    mdart->vm_base     = vm_base;
    mdart->heap_top    = heap_top;
    mdart->vm_size     = vm_size;
    mdart->four_level  = four_level;
    mdart->l0_virt     = (uint64_t *)l0_virt;
    mdart->l0_pa       = l0_pa;
    mdart->l0_idx      = (uint32_t)((vm_base >> APPLE_ISP_MDART_L0_SHIFT) & 0x7FFu);
    mdart->l1_virt     = (uint64_t *)l1_virt;
    mdart->l1_pa       = l1_pa;
    if (four_level) {
        cisp_wmb(&mdart->dma);
        mdart->l0_virt[mdart->l0_idx] = mdart_encode_l1_entry(l1_pa);
        cisp_wmb(&mdart->dma);
    }
    mdart->initialized = true;
    return APPLE_ISP_OK;
}

static void mdart_deactivate_banks(apple_isp_mdart_t *mdart, uint32_t bank_mask)
{
    uint32_t dis_off;
    uint32_t dis_bit;
    uint32_t cmd;

    if (mdart == NULL || bank_mask == 0u) {
        return;
    }
    dis_off = APPLE_DART_T8110_DISABLE_STREAMS + ((mdart->sid >> 5u) * 4u);
    dis_bit = 1u << (mdart->sid & 31u);
    cmd     = APPLE_DART_T8110_TLB_OP_FLUSH_SID | (mdart->sid & APPLE_DART_T8110_TLB_SID_MASK);

    for (uint32_t d = 0u; d < 3u; ++d) {
        uint32_t bank;
        uint32_t protect;

        if ((bank_mask & (1u << d)) == 0u) {
            continue;
        }
        bank = mdart_bank_for_idx(d);
        protect = cisp_mmio_r32(&mdart->mmio, bank, APPLE_DART_T8110_PROTECT);
        if (protect == 0xFFFFFFFFu) {
            continue;
        }
        cisp_mmio_w32(&mdart->mmio, bank, dis_off, dis_bit);
        if ((protect & APPLE_DART_T8110_PROTECT_TTBR_TCR) == 0u) {
            cisp_mmio_w32(&mdart->mmio, bank,
                          APPLE_DART_T8110_TCR_BASE + (mdart->sid * 4u), 0u);
            cisp_mmio_w32(&mdart->mmio, bank,
                          APPLE_DART_T8110_TTBR_BASE + (mdart->sid * 4u), 0u);
        }
        cisp_wmb(&mdart->dma);
        cisp_mmio_w32(&mdart->mmio, bank, APPLE_DART_T8110_TLB_OP, cmd);
        for (uint32_t poll = 0u; poll < APPLE_ISP_DART_TLB_MAX_POLLS; ++poll) {
            uint32_t op = cisp_mmio_r32(&mdart->mmio, bank, APPLE_DART_T8110_TLB_OP);
            if (op == 0xFFFFFFFFu || (op & APPLE_DART_T8110_TLB_OP_BUSY) == 0u) {
                break;
            }
            cisp_udelay(&mdart->mmio, 1u);
        }
    }
    mdart->programmed_mask &= ~bank_mask;
}

void apple_isp_mdart_destroy(apple_isp_mdart_t *mdart)
{
    if (mdart == NULL || !mdart->initialized) {
        return;
    }
    /* Clear TTBR/TCR and disable stream on all programmed banks BEFORE freeing L0/L1/L2 */
    if (mdart->activated || mdart->programmed_mask != 0u) {
        uint32_t mask = (mdart->programmed_mask != 0u) ? mdart->programmed_mask : mdart->dart_mask;
        mdart_deactivate_banks(mdart, mask);
    }
    if (mdart->dma.free_dma != NULL) {
        for (uint32_t i = 0u; i < APPLE_ISP_MDART_MAX_L2; ++i) {
            if (mdart->l2_virt[i] != NULL) {
                mdart->dma.free_dma(mdart->dma.ctx, mdart->l2_virt[i],
                                    mdart->l2_pa[i], APPLE_ISP_PAGE_SIZE);
                mdart->l2_virt[i] = NULL;
                mdart->l2_pa[i]   = 0ULL;
            }
        }
        if (mdart->l1_virt != NULL) {
            mdart->dma.free_dma(mdart->dma.ctx, mdart->l1_virt,
                                mdart->l1_pa, APPLE_ISP_PAGE_SIZE);
            mdart->l1_virt = NULL;
            mdart->l1_pa   = 0ULL;
        }
        if (mdart->l0_virt != NULL) {
            mdart->dma.free_dma(mdart->dma.ctx, mdart->l0_virt,
                                mdart->l0_pa, APPLE_ISP_PAGE_SIZE);
            mdart->l0_virt = NULL;
            mdart->l0_pa   = 0ULL;
        }
    }
    mdart->initialized     = false;
    mdart->activated       = false;
    mdart->programmed_mask = 0u;
}

apple_isp_status_t apple_isp_mdart_flush_tlb(apple_isp_mdart_t *mdart)
{
    uint32_t cmd;

    if (mdart == NULL || !mdart->initialized) {
        return APPLE_ISP_ERR_STATE;
    }
    cisp_wmb(&mdart->dma);
    cmd = APPLE_DART_T8110_TLB_OP_FLUSH_SID | (mdart->sid & APPLE_DART_T8110_TLB_SID_MASK);

    for (uint32_t d = 0u; d < 3u; ++d) {
        uint32_t bank;
        bool done = false;

        if ((mdart->dart_mask & (1u << d)) == 0u) {
            continue;
        }
        bank = mdart_bank_for_idx(d);
        cisp_mmio_w32(&mdart->mmio, bank, APPLE_DART_T8110_TLB_OP, cmd);
        for (uint32_t poll = 0u; poll < APPLE_ISP_DART_TLB_MAX_POLLS; ++poll) {
            uint32_t op = cisp_mmio_r32(&mdart->mmio, bank, APPLE_DART_T8110_TLB_OP);
            if (op == 0xFFFFFFFFu) {
                return APPLE_ISP_ERR_NO_HW;
            }
            if ((op & APPLE_DART_T8110_TLB_OP_BUSY) == 0u) {
                done = true;
                break;
            }
            cisp_udelay(&mdart->mmio, 1u);
        }
        if (!done) {
            return APPLE_ISP_ERR_TIMEOUT;
        }
    }

    mdart->tlb_flushes++;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_mdart_activate(apple_isp_mdart_t *mdart)
{
    uint64_t root_pa;
    uint32_t ttbr_val;
    uint32_t tcr_val;
    uint32_t en_off;
    uint32_t en_bit;
    apple_isp_status_t st;

    if (mdart == NULL || !mdart->initialized) {
        return APPLE_ISP_ERR_STATE;
    }

    root_pa  = mdart->four_level ? mdart->l0_pa : mdart->l1_pa;
    ttbr_val = apple_isp_dart_encode_ttbr(APPLE_ISP_DART_T8110, root_pa);
    if (ttbr_val == 0u) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    tcr_val  = APPLE_DART_T8110_TCR_TRANSLATE_EN |
               (mdart->four_level ? APPLE_DART_T8110_TCR_FOUR_LEVEL : 0u);
    en_off   = APPLE_DART_T8110_ENABLE_STREAMS + ((mdart->sid >> 5u) * 4u);
    en_bit   = 1u << (mdart->sid & 31u);
    mdart->locked_mask = 0u;

    /*
     * Pre-check all present DART banks BEFORE touching any TTBR/TCR or stream
     * enable register: if ANY bank is TTBR/TCR-locked (PROTECT_TTBR_TCR), it
     * would ignore our newly allocated L0/L1 root table and silently fault on
     * dynamic CAM1 IPC mappings, so we fail-closed with APPLE_ISP_ERR_STATE.
     */
    for (uint32_t d = 0u; d < 3u; ++d) {
        uint32_t bank;
        uint32_t protect;

        if ((mdart->dart_mask & (1u << d)) == 0u) {
            continue;
        }
        bank = mdart_bank_for_idx(d);
        protect = cisp_mmio_r32(&mdart->mmio, bank, APPLE_DART_T8110_PROTECT);
        if (protect == 0xFFFFFFFFu) {
            return APPLE_ISP_ERR_NO_HW;
        }
        if ((protect & APPLE_DART_T8110_PROTECT_TTBR_TCR) != 0u) {
            mdart->locked_mask |= (1u << d);
        }
    }
    if (mdart->locked_mask != 0u) {
        return APPLE_ISP_ERR_STATE;
    }

    for (uint32_t d = 0u; d < 3u; ++d) {
        uint32_t bank;

        if ((mdart->dart_mask & (1u << d)) == 0u) {
            continue;
        }
        bank = mdart_bank_for_idx(d);
        cisp_mmio_w32(&mdart->mmio, bank, en_off, en_bit);
        cisp_mmio_w32(&mdart->mmio, bank,
                      APPLE_DART_T8110_TTBR_BASE + (mdart->sid * 4u), ttbr_val);
        cisp_mmio_w32(&mdart->mmio, bank,
                      APPLE_DART_T8110_TCR_BASE + (mdart->sid * 4u), tcr_val);
        mdart->programmed_mask |= (1u << d);
    }

    st = apple_isp_mdart_flush_tlb(mdart);
    if (st != APPLE_ISP_OK) {
        /* Roll back installed TTBR/TCR and disable stream before returning error */
        mdart_deactivate_banks(mdart, mdart->programmed_mask);
        mdart->activated = false;
        return st;
    }

    mdart->activated = true;
    return APPLE_ISP_OK;
}

static apple_isp_status_t mdart_write_ptes(apple_isp_mdart_t *mdart,
                                           uint64_t iova,
                                           uint64_t phys,
                                           uint32_t pages,
                                           uint32_t prot)
{
    for (uint32_t p = 0u; p < pages; ++p) {
        uint64_t cur_iova = iova + ((uint64_t)p << APPLE_ISP_PAGE_SHIFT);
        uint64_t cur_pa   = phys + ((uint64_t)p << APPLE_ISP_PAGE_SHIFT);
        uint32_t l0_idx   = (uint32_t)((cur_iova >> APPLE_ISP_MDART_L0_SHIFT) & 0x7FFu);
        uint32_t l1_idx   = (uint32_t)((cur_iova >> 25u) & 0x7FFu);
        uint32_t l2_idx   = (uint32_t)((cur_iova >> 14u) & 0x7FFu);
        apple_isp_status_t st;

        if (mdart->four_level && l0_idx != mdart->l0_idx) {
            st = APPLE_ISP_ERR_BOUNDS;
        } else {
            st = mdart_ensure_l2(mdart, l1_idx);
        }
        if (st != APPLE_ISP_OK) {
            /* Roll back partially written pages */
            for (uint32_t r = 0u; r < p; ++r) {
                uint64_t ri = iova + ((uint64_t)r << APPLE_ISP_PAGE_SHIFT);
                uint32_t rl1 = (uint32_t)((ri >> 25u) & 0x7FFu);
                uint32_t rl2 = (uint32_t)((ri >> 14u) & 0x7FFu);
                if (rl1 < APPLE_ISP_MDART_MAX_L2 && mdart->l2_virt[rl1] != NULL) {
                    mdart->l2_virt[rl1][rl2] = 0ULL;
                }
            }
            return st;
        }
        mdart->l2_virt[l1_idx][l2_idx] =
            apple_isp_dart_encode_pte(APPLE_ISP_DART_T8110, cur_pa, prot);
    }
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_mdart_map_fixed(apple_isp_mdart_t *mdart,
                                             uint64_t iova,
                                             uint64_t phys,
                                             uint64_t size,
                                             uint32_t prot)
{
    uint32_t slot = APPLE_ISP_MDART_MAX_MAPS;
    uint32_t pages;
    apple_isp_status_t st;

    if (mdart == NULL || !mdart->initialized) {
        return APPLE_ISP_ERR_STATE;
    }
    if (!cisp_seg_valid(phys, iova, size, mdart->vm_base, mdart->vm_size)) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (mdart_range_overlaps(mdart, iova, size)) {
        return APPLE_ISP_ERR_BUSY;
    }
    for (uint32_t i = 0u; i < APPLE_ISP_MDART_MAX_MAPS; ++i) {
        if (!mdart->regions[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == APPLE_ISP_MDART_MAX_MAPS) {
        return APPLE_ISP_ERR_NOMEM;
    }

    pages = (uint32_t)(size >> APPLE_ISP_PAGE_SHIFT);
    st = mdart_write_ptes(mdart, iova, phys, pages, prot);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    mdart->regions[slot].in_use = true;
    mdart->regions[slot].fixed  = true;
    mdart->regions[slot].iova   = iova;
    mdart->regions[slot].size   = size;
    mdart->regions[slot].pages  = pages;
    mdart->active_regions++;
    mdart->mapped_bytes += size;

    if (mdart->activated) {
        st = apple_isp_mdart_flush_tlb(mdart);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_mdart_map_alloc(apple_isp_mdart_t *mdart,
                                             uint64_t phys,
                                             uint64_t size,
                                             uint32_t prot,
                                             uint64_t *iova_out)
{
    uint64_t aligned_size;
    uint64_t candidate;
    uint32_t slot = APPLE_ISP_MDART_MAX_MAPS;
    uint32_t pages;
    apple_isp_status_t st;

    if (mdart == NULL || !mdart->initialized || iova_out == NULL || size == 0ULL) {
        return APPLE_ISP_ERR_ARG;
    }
    aligned_size = cisp_align_up_u64(size, APPLE_ISP_PAGE_SIZE);
    if (aligned_size == 0ULL || (phys & APPLE_ISP_PAGE_MASK) != 0ULL ||
        phys == 0ULL || phys > UINT64_MAX - aligned_size ||
        (phys + aligned_size - 1ULL) >= (1ULL << APPLE_ISP_DART_MAX_PA_BITS)) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    for (uint32_t i = 0u; i < APPLE_ISP_MDART_MAX_MAPS; ++i) {
        if (!mdart->regions[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == APPLE_ISP_MDART_MAX_MAPS) {
        return APPLE_ISP_ERR_NOMEM;
    }

    /* Bottom-up allocation starting at heap_top inside [vm_base, vm_base + vm_size) */
    {
        uint64_t vm_end = mdart->vm_base + mdart->vm_size;
        if (aligned_size > (vm_end - mdart->heap_top)) {
            return APPLE_ISP_ERR_NOMEM;
        }
        candidate = mdart->heap_top;
        while (candidate <= vm_end - aligned_size) {
            bool bumped = false;
            uint64_t cand_end = candidate + aligned_size;
            for (uint32_t i = 0u; i < APPLE_ISP_MDART_MAX_MAPS; ++i) {
                const apple_isp_mdart_region_t *r = &mdart->regions[i];
                if (!r->in_use) {
                    continue;
                }
                if (candidate < (r->iova + r->size) && cand_end > r->iova) {
                    candidate = r->iova + r->size;
                    bumped = true;
                    break;
                }
            }
            if (!bumped) {
                break;
            }
        }
        if (candidate > vm_end - aligned_size) {
            return APPLE_ISP_ERR_NOMEM;
        }
    }

    pages = (uint32_t)(aligned_size >> APPLE_ISP_PAGE_SHIFT);
    st = mdart_write_ptes(mdart, candidate, phys, pages, prot);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    mdart->regions[slot].in_use = true;
    mdart->regions[slot].fixed  = false;
    mdart->regions[slot].iova   = candidate;
    mdart->regions[slot].size   = aligned_size;
    mdart->regions[slot].pages  = pages;
    mdart->active_regions++;
    mdart->mapped_bytes += aligned_size;

    if (mdart->activated) {
        st = apple_isp_mdart_flush_tlb(mdart);
        if (st != APPLE_ISP_OK) {
            (void)apple_isp_mdart_unmap(mdart, candidate);
            return st;
        }
    }

    *iova_out = candidate;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_mdart_unmap(apple_isp_mdart_t *mdart, uint64_t iova)
{
    if (mdart == NULL || !mdart->initialized) {
        return APPLE_ISP_ERR_STATE;
    }
    for (uint32_t i = 0u; i < APPLE_ISP_MDART_MAX_MAPS; ++i) {
        apple_isp_mdart_region_t *r = &mdart->regions[i];
        if (!r->in_use || r->iova != iova) {
            continue;
        }
        for (uint32_t p = 0u; p < r->pages; ++p) {
            uint64_t cur = r->iova + ((uint64_t)p << APPLE_ISP_PAGE_SHIFT);
            uint32_t l1_idx = (uint32_t)((cur >> 25u) & 0x7FFu);
            uint32_t l2_idx = (uint32_t)((cur >> 14u) & 0x7FFu);
            if (l1_idx < APPLE_ISP_MDART_MAX_L2 && mdart->l2_virt[l1_idx] != NULL) {
                mdart->l2_virt[l1_idx][l2_idx] = 0ULL;
            }
        }
        if (mdart->mapped_bytes >= r->size) {
            mdart->mapped_bytes -= r->size;
        }
        if (mdart->active_regions > 0u) {
            mdart->active_regions--;
        }
        cisp_memzero(r, sizeof(*r));
        if (mdart->activated) {
            return apple_isp_mdart_flush_tlb(mdart);
        }
        return APPLE_ISP_OK;
    }
    return APPLE_ISP_ERR_BOUNDS;
}

apple_isp_status_t apple_isp_mdart_walk(const apple_isp_mdart_t *mdart,
                                        uint64_t iova,
                                        uint64_t *pa_out)
{
    uint32_t l1_idx;
    uint32_t l2_idx;
    uint64_t l1e;
    uint64_t l2e;
    uint64_t l2_pa_dec;
    uint64_t leaf_pa;

    if (mdart == NULL || !mdart->initialized || pa_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (iova < mdart->vm_base || (iova - mdart->vm_base) >= mdart->vm_size) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (mdart->four_level) {
        uint32_t l0_idx = (uint32_t)((iova >> APPLE_ISP_MDART_L0_SHIFT) & 0x7FFu);
        uint64_t l0e;
        uint64_t l1_pa_dec;
        if (mdart->l0_virt == NULL || l0_idx != mdart->l0_idx) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        l0e = mdart->l0_virt[l0_idx];
        if ((l0e & APPLE_DART_T8110_PTE_VALID) == 0ULL) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        l1_pa_dec = (l0e & APPLE_DART_T8110_PTE_PADDR_MASK) << APPLE_DART_T8110_PTE_PADDR_SHIFT;
        if (l1_pa_dec != mdart->l1_pa) {
            return APPLE_ISP_ERR_PROTO;
        }
    }

    l1_idx = (uint32_t)((iova >> 25u) & 0x7FFu);
    l2_idx = (uint32_t)((iova >> 14u) & 0x7FFu);
    if (l1_idx >= APPLE_ISP_MDART_MAX_L2 || mdart->l2_virt[l1_idx] == NULL) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    l1e = mdart->l1_virt[l1_idx];
    if ((l1e & APPLE_DART_T8110_PTE_VALID) == 0ULL) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    l2_pa_dec = (l1e & APPLE_DART_T8110_PTE_PADDR_MASK) << APPLE_DART_T8110_PTE_PADDR_SHIFT;
    if (l2_pa_dec != mdart->l2_pa[l1_idx]) {
        return APPLE_ISP_ERR_PROTO;
    }

    l2e = mdart->l2_virt[l1_idx][l2_idx];
    if ((l2e & APPLE_DART_T8110_PTE_VALID) == 0ULL) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    leaf_pa = apple_isp_dart_decode_pte(APPLE_ISP_DART_T8110, l2e);
    *pa_out = leaf_pa + (iova & APPLE_ISP_PAGE_MASK);
    return APPLE_ISP_OK;
}

/* ==========================================================================
 * 2. Surface Allocation & Translation Helpers
 * ========================================================================== */

static apple_isp_status_t cisp_alloc_surf(apple_isp_cisp_t *cisp,
                                          uint64_t size,
                                          apple_isp_cisp_surf_t *out_surf)
{
    uint64_t aligned_sz;
    void *virt = NULL;
    uint64_t pa = 0ULL;
    uint64_t iova = 0ULL;
    apple_isp_status_t st;

    if (cisp == NULL || out_surf == NULL || size == 0ULL || cisp->dma.alloc_dma == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    aligned_sz = cisp_align_up_u64(size, APPLE_ISP_PAGE_SIZE);
    if (aligned_sz == 0ULL || aligned_sz > (64ULL * 1024ULL * 1024ULL)) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (!cisp->dma.alloc_dma(cisp->dma.ctx, (size_t)aligned_sz, &virt, &pa) || virt == NULL) {
        return APPLE_ISP_ERR_NOMEM;
    }
    cisp_memzero(virt, (size_t)aligned_sz);

    st = apple_isp_mdart_map_alloc(&cisp->mdart, pa, aligned_sz, APPLE_DART_PROT_RW, &iova);
    if (st != APPLE_ISP_OK) {
        if (cisp->dma.free_dma != NULL) {
            cisp->dma.free_dma(cisp->dma.ctx, virt, pa, (size_t)aligned_sz);
        }
        return st;
    }

    cisp_memzero(out_surf, sizeof(*out_surf));
    out_surf->allocated = true;
    out_surf->iova      = iova;
    out_surf->phys      = pa;
    out_surf->size      = aligned_sz;
    out_surf->virt      = virt;
    return APPLE_ISP_OK;
}

static void cisp_free_surf(apple_isp_cisp_t *cisp, apple_isp_cisp_surf_t *surf)
{
    if (cisp == NULL || surf == NULL || !surf->allocated) {
        return;
    }
    if (cisp->mdart.initialized) {
        (void)apple_isp_mdart_unmap(&cisp->mdart, surf->iova);
    }
    if (cisp->dma.free_dma != NULL && surf->virt != NULL) {
        cisp->dma.free_dma(cisp->dma.ctx, surf->virt, surf->phys, (size_t)surf->size);
    }
    cisp_memzero(surf, sizeof(*surf));
}

static uint8_t *cisp_translate_surf(const apple_isp_cisp_surf_t *surf,
                                    uint64_t iova,
                                    uint64_t size)
{
    uint64_t end;
    if (surf == NULL || !surf->allocated || surf->virt == NULL) {
        return NULL;
    }
    if (iova > UINT64_MAX - size) {
        return NULL;
    }
    end = iova + size;
    if (iova < surf->iova || end > (surf->iova + surf->size)) {
        return NULL;
    }
    return ((uint8_t *)surf->virt) + (size_t)(iova - surf->iova);
}

static void cisp_collect_gc(apple_isp_cisp_t *cisp)
{
    cisp->log_surf = NULL;
    cisp->bt_surf  = NULL;
    for (uint32_t i = cisp->gc_count; i > 0u; --i) {
        cisp_free_surf(cisp, &cisp->gc_surfs[i - 1u]);
    }
    cisp->gc_count = 0u;
}

/* ==========================================================================
 * 3. T8112 14-Domain PMGR Power Control
 * ========================================================================== */

static bool cisp_aux_offset_in_bounds(const apple_isp_cisp_t *cisp, uint32_t offset)
{
    if (cisp == NULL || cisp->aux_bar_size < 4ULL) {
        return false;
    }
    return ((uint64_t)offset <= (cisp->aux_bar_size - 4ULL));
}

static apple_isp_status_t cisp_pmgr_set_domain(apple_isp_cisp_t *cisp,
                                               uint32_t offset,
                                               bool on,
                                               bool force_disable,
                                               bool force_reset)
{
    uint32_t target = on ? ISP_CISP_PMGR_PS_ACTIVE : ISP_CISP_PMGR_PS_OFF;
    uint32_t val;
    uint32_t clear_mask;

    if (!cisp->has_pmgr) {
        return APPLE_ISP_OK;
    }
    if (!cisp_aux_offset_in_bounds(cisp, offset)) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    val = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_AUX, offset);
    if (val == 0xFFFFFFFFu) {
        return APPLE_ISP_ERR_NO_HW;
    }
    if ((val & ISP_CISP_PMGR_PARENT_OFF) != 0u) {
        return APPLE_ISP_ERR_STATE;
    }

    if (!on && force_reset) {
        val |= ISP_CISP_PMGR_RESET;
        cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_AUX, offset, val);
        cisp_udelay(&cisp->mmio, 10u);
    }

    clear_mask = ISP_CISP_PMGR_AUTO_ENABLE | ISP_CISP_PMGR_WAS_CLKGATED |
                 ISP_CISP_PMGR_WAS_PWRGATED | ISP_CISP_PMGR_PS_TARGET_MASK;
    if (on && force_disable) {
        clear_mask |= ISP_CISP_PMGR_DEV_DISABLE;
    }
    val = (val & ~clear_mask) | target;
    if (!on && force_disable) {
        val |= ISP_CISP_PMGR_DEV_DISABLE;
    }
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_AUX, offset, val);

    for (uint32_t poll = 0u; poll < APPLE_ISP_PMGR_MAX_POLLS; ++poll) {
        uint32_t cur = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_AUX, offset);
        uint32_t actual;
        if (cur == 0xFFFFFFFFu) {
            return APPLE_ISP_ERR_NO_HW;
        }
        actual = (cur & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
        if (actual == target || (!on && offset == 0x4020u && actual == 4u)) {
            if (on && force_reset && (cur & ISP_CISP_PMGR_RESET) != 0u) {
                cur &= ~ISP_CISP_PMGR_RESET;
                cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_AUX, offset, cur);
                cisp_udelay(&cisp->mmio, 10u);
            }
            return APPLE_ISP_OK;
        }
        cisp_udelay(&cisp->mmio, 1u);
    }
    return APPLE_ISP_ERR_TIMEOUT;
}

apple_isp_status_t apple_isp_cisp_set_aux_bar_size(apple_isp_cisp_t *cisp, uint64_t aux_bar_size)
{
    if (cisp == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    cisp->aux_bar_size = aux_bar_size;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cisp_pmgr_power_sys(apple_isp_cisp_t *cisp, bool on)
{
    apple_isp_status_t st;

    if (cisp == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (!cisp->has_pmgr) {
        return APPLE_ISP_OK;
    }
    if (cisp->hw != NULL && cisp->hw->soc_id == APPLE_ISP_SOC_T8112) {
        if (on) {
            /* Ensure parent fabric ps_rmx1 is active; never power off ps_rmx1 */
            st = cisp_pmgr_set_domain(cisp, ISP_CISP_PMGR_T8112_RMX1, true, false, false);
            if (st != APPLE_ISP_OK) {
                return st;
            }
        }
        return cisp_pmgr_set_domain(cisp, ISP_CISP_PMGR_T8112_ISP_SYS, on, false, false);
    }
    if (cisp->hw != NULL && cisp->hw->pmgr_sys_off != 0u) {
        return cisp_pmgr_set_domain(cisp, cisp->hw->pmgr_sys_off, on, false, false);
    }
    return APPLE_ISP_ERR_NO_HW;
}

apple_isp_status_t apple_isp_cisp_pmgr_power_subdomains(apple_isp_cisp_t *cisp, bool on)
{
    const cisp_pmgr_domain_t *domains = NULL;
    uint32_t domain_count = 0u;

    if (cisp == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (!cisp->has_pmgr || cisp->hw == NULL) {
        cisp->pds_active = on;
        return APPLE_ISP_OK;
    }

    if (cisp->hw->soc_id == APPLE_ISP_SOC_T8112) {
        domains      = g_t8112_pmgr_subdomains;
        domain_count = ISP_CISP_PMGR_SUBDOMAIN_COUNT;
    } else if (cisp_soc_is_m4(cisp->hw->soc_id)) {
        domains      = g_m4_pmgr_subdomains;
        domain_count = ISP_CISP_PMGR_M4_SUBDOMAIN_COUNT;
    } else {
        uint32_t single_off = (cisp->hw->pmgr_ver_off != 0u)
                                  ? cisp->hw->pmgr_ver_off
                                  : cisp->hw->pmgr_sys_off;
        if (single_off == 0u) {
            return APPLE_ISP_ERR_NO_HW;
        }
        apple_isp_status_t st = cisp_pmgr_set_domain(cisp, single_off, on, false, false);
        if (st == APPLE_ISP_OK) {
            cisp->pds_active = on;
        }
        return st;
    }

    if (on) {
        if (cisp->pds_active) {
            return APPLE_ISP_OK;
        }
        for (uint32_t i = 0u; i < domain_count; ++i) {
            const cisp_pmgr_domain_t *d = &domains[i];
            apple_isp_status_t st = cisp_pmgr_set_domain(cisp, d->offset, true,
                                                         d->force_disable, d->force_reset);
            if (st != APPLE_ISP_OK) {
                while (i > 0u) {
                    --i;
                    (void)cisp_pmgr_set_domain(cisp, domains[i].offset,
                                               false, domains[i].force_disable,
                                               domains[i].force_reset);
                }
                return st;
            }
        }
        cisp->pds_active = true;
        return APPLE_ISP_OK;
    }

    if (!cisp->pds_active) {
        return APPLE_ISP_OK;
    }
    for (uint32_t i = domain_count; i > 0u; --i) {
        const cisp_pmgr_domain_t *d = &domains[i - 1u];
        (void)cisp_pmgr_set_domain(cisp, d->offset, false, d->force_disable, d->force_reset);
    }
    cisp->pds_active = false;
    return APPLE_ISP_OK;
}

/* ==========================================================================
 * 4. IPC Channel Ring Mechanics (Asahi isp-ipc.c + isp-v4l2.c)
 * ========================================================================== */

static uint8_t *cisp_chan_slot_virt(const apple_isp_cisp_chan_t *ch, uint32_t idx)
{
    return ch->virt + ((size_t)idx * ISP_CISP_IPC_MSG_SIZE);
}

static void cisp_chan_read_msg(const apple_isp_cisp_chan_t *ch,
                               uint32_t idx,
                               apple_isp_cisp_msg_t *out)
{
    const volatile uint64_t *src = (const volatile uint64_t *)cisp_chan_slot_virt(ch, idx);
    out->arg0 = src[0];
    out->arg1 = src[1];
    out->arg2 = src[2];
    out->arg3 = src[3];
    out->arg4 = src[4];
    out->arg5 = src[5];
    out->arg6 = src[6];
    out->arg7 = src[7];
}

static void cisp_chan_write_msg(apple_isp_cisp_t *cisp,
                                apple_isp_cisp_chan_t *ch,
                                uint32_t idx,
                                const apple_isp_cisp_msg_t *msg)
{
    volatile uint64_t *dst = (volatile uint64_t *)cisp_chan_slot_virt(ch, idx);
    dst[1] = msg->arg1;
    dst[2] = msg->arg2;
    dst[3] = msg->arg3;
    dst[4] = msg->arg4;
    dst[5] = msg->arg5;
    dst[6] = msg->arg6;
    dst[7] = msg->arg7;
    /* Write arg0 last because bit 0 indicates message ownership / validity */
    cisp_wmb(&cisp->dma);
    dst[0] = msg->arg0;
    cisp_wmb(&cisp->dma);
}

static void cisp_chan_advance(apple_isp_cisp_chan_t *ch)
{
    if (ch->num == 0u || ch->cursor + 1u >= ch->num) {
        ch->cursor = 0u;
    } else {
        ch->cursor += 1u;
    }
}

static bool cisp_chan_rx_done(const apple_isp_cisp_msg_t *req)
{
    uint64_t low = req->arg0 & 0xFULL;
    return (low == ISP_CISP_IPC_FLAG_ACK) || (low == ISP_CISP_IPC_FLAG_TERM_ACK);
}

static apple_isp_status_t cisp_handle_tm(apple_isp_cisp_t *cisp, apple_isp_cisp_chan_t *ch)
{
    if (cisp->dma.on_log != NULL && cisp->log_surf != NULL) {
        uint64_t iova = ch->req.arg0 & ~ISP_CISP_IPC_FLAG_TERM_ACK;
        uint64_t sz   = ch->req.arg1;
        if (iova != 0ULL && sz > 0ULL && sz <= 512ULL) {
            uint8_t *p = cisp_translate_surf(cisp->log_surf, iova, sz);
            if (p != NULL) {
                cisp->dma.on_log(cisp->dma.ctx, (const char *)p, (size_t)sz);
            }
        }
    }
    cisp_memzero(&ch->rsp, sizeof(ch->rsp));
    ch->rsp.arg0 = ISP_CISP_IPC_FLAG_ACK;
    cisp->tm_msg_count++;
    return APPLE_ISP_OK;
}

static apple_isp_status_t cisp_handle_sm(apple_isp_cisp_t *cisp, apple_isp_cisp_chan_t *ch)
{
    cisp_memzero(&ch->rsp, sizeof(ch->rsp));

    if (ch->req.arg0 == 0ULL) {
        apple_isp_cisp_surf_t *surf;
        apple_isp_status_t st;

        if (cisp->gc_count >= ISP_CISP_MAX_GC_SURFACES || ch->req.arg1 == 0ULL) {
            return APPLE_ISP_ERR_NOMEM;
        }
        surf = &cisp->gc_surfs[cisp->gc_count];
        st = cisp_alloc_surf(cisp, ch->req.arg1, surf);
        if (st != APPLE_ISP_OK) {
            return st;
        }
        surf->type_tag = ch->req.arg2;
        cisp->gc_count++;
        cisp->sm_alloc_count++;

        if (surf->type_tag == 0x4C4F47ULL) { /* "LOG" */
            cisp->log_surf = surf;
        } else if (surf->type_tag == 0x4D495343ULL && surf->size == ISP_CISP_BT_SURF_SIZE) {
            /* "MISC" 0xC000 buffer exchange table surface */
            cisp->bt_surf = surf;
        }

        ch->rsp.arg0 = surf->iova | ISP_CISP_IPC_FLAG_ACK;
        ch->rsp.arg1 = 0ULL;
        ch->rsp.arg2 = 0ULL;
    } else {
        /* Free requests are deferred to GC on firmware shutdown (matching Asahi isp-ipc.c) */
        ch->rsp.arg0 = ch->req.arg0 | ISP_CISP_IPC_FLAG_ACK;
        ch->rsp.arg1 = 0ULL;
        ch->rsp.arg2 = 0ULL;
    }
    return APPLE_ISP_OK;
}

static apple_isp_status_t cisp_handle_bt(apple_isp_cisp_t *cisp, apple_isp_cisp_chan_t *ch)
{
    const uint8_t *raw;
    apple_isp_cisp_buflist_hdr_t hdr;
    uint64_t max_entries;
    bool render_ok;

    if (ch->req.arg1 < sizeof(apple_isp_cisp_buflist_hdr_t)) {
        return APPLE_ISP_ERR_PROTO;
    }
    raw = cisp_translate_surf(cisp->bt_surf, ch->req.arg0, ch->req.arg1);
    if (raw == NULL) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    cisp_rmb(&cisp->dma);
    cisp_sync_for_cpu(&cisp->dma, cisp->bt_surf->virt, (size_t)cisp->bt_surf->size);
    cisp_memcpy(&hdr, raw, sizeof(hdr));
    max_entries = (ch->req.arg1 - sizeof(apple_isp_cisp_buflist_hdr_t)) /
                  sizeof(apple_isp_cisp_buflist_entry_t);
    if (hdr.num_buffers > max_entries) {
        return APPLE_ISP_ERR_PROTO;
    }

    render_ok = (ch->req.arg2 == ISP_CISP_BUFEXC_FLAG_RENDER);
    for (uint64_t i = 0ULL; i < hdr.num_buffers; ++i) {
        apple_isp_cisp_buflist_entry_t ent;
        size_t off = sizeof(apple_isp_cisp_buflist_hdr_t) +
                     ((size_t)i * sizeof(apple_isp_cisp_buflist_entry_t));
        cisp_memcpy(&ent, raw + off, sizeof(ent));

        if (ent.pool_type == CISP_POOL_META) {
            for (uint32_t m = 0u; m < ISP_CISP_META_BUF_COUNT; ++m) {
                if (cisp->meta_surfs[m].allocated &&
                    ent.iovas[0] == cisp->meta_surfs[m].iova) {
                    cisp->meta_surfs[m].submitted = false;
                    break;
                }
            }
        } else {
            for (uint32_t s = 0u; s < cisp->slot_count; ++s) {
                apple_isp_cisp_frame_slot_t *slot = &cisp->slots[s];
                if (slot->state == ISP_CISP_SLOT_SUBMITTED &&
                    slot->surf.iova == ent.iovas[0]) {
                    cisp_sync_for_cpu(&cisp->dma, slot->surf.virt, (size_t)slot->surf.size);
                    slot->state        = ISP_CISP_SLOT_COMPLETED;
                    slot->seq          = ++cisp->frame_seq;
                    slot->timestamp_us = cisp_time_us(&cisp->dma);
                    slot->error        = !render_ok;
                    if (render_ok) {
                        cisp->frames_captured++;
                    } else {
                        cisp->frames_dropped++;
                    }
                    if (cisp->dma.on_frame != NULL) {
                        cisp->dma.on_frame(cisp->dma.ctx, s, slot->seq,
                                           slot->timestamp_us, slot->error);
                    }
                    break;
                }
            }
        }
    }

    cisp_memzero(&ch->rsp, sizeof(ch->rsp));
    ch->rsp.arg0 = ch->req.arg0 | ISP_CISP_IPC_FLAG_ACK;
    ch->rsp.arg1 = 0ULL;
    ch->rsp.arg2 = ISP_CISP_BUFEXC_FLAG_ACK;
    return APPLE_ISP_OK;
}

static apple_isp_status_t cisp_service_chan(apple_isp_cisp_t *cisp, int32_t idx, uint32_t kind)
{
    apple_isp_cisp_chan_t *ch;

    if (idx < 0 || (uint32_t)idx >= cisp->num_ipc_chans) {
        return APPLE_ISP_OK;
    }
    ch = &cisp->chans[idx];
    if (!ch->valid || ch->virt == NULL || ch->num == 0u) {
        return APPLE_ISP_OK;
    }

    for (uint32_t iter = 0u; iter < APPLE_ISP_IPC_MAX_DRAIN; ++iter) {
        apple_isp_status_t st;
        cisp_rmb(&cisp->dma);
        cisp_chan_read_msg(ch, ch->cursor, &ch->req);
        if (cisp_chan_rx_done(&ch->req)) {
            return APPLE_ISP_OK;
        }
        if (kind == 0u) {
            st = cisp_handle_sm(cisp, ch);
        } else if (kind == 1u) {
            st = cisp_handle_tm(cisp, ch);
        } else {
            st = cisp_handle_bt(cisp, ch);
        }
        if (st != APPLE_ISP_OK) {
            cisp->last_error = st;
            return st;
        }
        cisp_chan_write_msg(cisp, ch, ch->cursor, &ch->rsp);
        cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX,
                      ISP_CISP_MBOX2_IRQ_DOORBELL, ch->doorbell);
        cisp_chan_advance(ch);
    }
    return APPLE_ISP_OK;
}

bool apple_isp_cisp_isr(apple_isp_cisp_t *cisp)
{
    uint32_t status;

    if (cisp == NULL || !cisp->has_mbox) {
        return false;
    }
    status = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_MBOX_IRQ_INTERRUPT);
    if (status == 0u || status == 0xFFFFFFFFu) {
        return false;
    }
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_MBOX2_IRQ_ACK, status);
    cisp->irq_count++;
    return true;
}

apple_isp_status_t apple_isp_cisp_service_t2h(apple_isp_cisp_t *cisp)
{
    apple_isp_status_t st;

    if (cisp == NULL || !cisp->has_mbox) {
        return APPLE_ISP_ERR_STATE;
    }
    /* Handle SHAREDMALLOC first (commands may block waiting for SM), then TERMINAL, then BUF_T2H */
    st = cisp_service_chan(cisp, cisp->idx_sm, 0u);
    if (st != APPLE_ISP_OK) {
        return st;
    }
    st = cisp_service_chan(cisp, cisp->idx_tm, 1u);
    if (st != APPLE_ISP_OK) {
        return st;
    }
    return cisp_service_chan(cisp, cisp->idx_bt, 2u);
}

static apple_isp_status_t cisp_chan_send(apple_isp_cisp_t *cisp,
                                         apple_isp_cisp_chan_t *ch,
                                         bool wait_ack)
{
    if (cisp == NULL || ch == NULL || !ch->valid || ch->virt == NULL) {
        return APPLE_ISP_ERR_STATE;
    }

    cisp_chan_write_msg(cisp, ch, ch->cursor, &ch->req);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX,
                  ISP_CISP_MBOX2_IRQ_DOORBELL, ch->doorbell);
    cisp->ipc_cmd_sent++;

    if (!wait_ack) {
        cisp_chan_advance(ch);
        return APPLE_ISP_OK;
    }

    for (uint32_t poll = 0u; poll < cisp->cmd_poll_limit; ++poll) {
        /* Service T2H SHAREDMALLOC/TERMINAL/BUF_T2H while waiting for ACK */
        (void)apple_isp_cisp_service_t2h(cisp);

        cisp_rmb(&cisp->dma);
        cisp_chan_read_msg(ch, ch->cursor, &ch->rsp);
        if (ch->rsp.arg0 == (ch->req.arg0 | ISP_CISP_IPC_FLAG_ACK)) {
            cisp_chan_advance(ch);
            cisp->ipc_cmd_ack++;
            return APPLE_ISP_OK;
        }
        cisp_udelay(&cisp->mmio, cisp->poll_delay_us);
    }

    cisp->last_error = APPLE_ISP_ERR_TIMEOUT;
    return APPLE_ISP_ERR_TIMEOUT;
}

static apple_isp_status_t cisp_cmd_send(apple_isp_cisp_t *cisp,
                                        const void *args,
                                        uint32_t insize,
                                        uint32_t outsize,
                                        bool wait_ack)
{
    apple_isp_cisp_chan_t *io;

    if (cisp == NULL || args == NULL || cisp->idx_io < 0 ||
        cisp->cmd_virt == NULL || insize > cisp->cmd_max_bytes ||
        outsize > cisp->cmd_max_bytes) {
        return APPLE_ISP_ERR_STATE;
    }
    io = &cisp->chans[cisp->idx_io];
    cisp_memcpy(cisp->cmd_virt, args, insize);
    cisp_sync_for_device(&cisp->dma, cisp->cmd_virt, insize);
    cisp_wmb(&cisp->dma);

    cisp_memzero(&io->req, sizeof(io->req));
    io->req.arg0 = cisp->cmd_iova;
    io->req.arg1 = (uint64_t)insize;
    io->req.arg2 = (uint64_t)outsize;
    return cisp_chan_send(cisp, io, wait_ack);
}

static apple_isp_status_t cisp_cmd_send_read(apple_isp_cisp_t *cisp,
                                             void *args,
                                             uint32_t size)
{
    apple_isp_status_t st = cisp_cmd_send(cisp, args, size, size, true);
    if (st != APPLE_ISP_OK) {
        return st;
    }
    cisp_rmb(&cisp->dma);
    cisp_sync_for_cpu(&cisp->dma, cisp->cmd_virt, size);
    cisp_memcpy(args, cisp->cmd_virt, size);
    return APPLE_ISP_OK;
}

/* ==========================================================================
 * 5. CISP Command Wrappers (Asahi isp-cmd.c)
 * ========================================================================== */

static apple_isp_status_t cisp_cmd_send_u32(apple_isp_cisp_t *cisp, uint32_t op,
                                            uint32_t val, bool inout)
{
    cisp_cmd_u32_t a;
    a.opcode = CISP_OPCODE_VAL(op);
    a.val    = val;
    return cisp_cmd_send(cisp, &a, (uint32_t)sizeof(a), inout ? (uint32_t)sizeof(a) : 0u, true);
}

static apple_isp_status_t cisp_cmd_send_ch_u32(apple_isp_cisp_t *cisp, uint32_t op,
                                               uint32_t ch, uint32_t val)
{
    cisp_cmd_ch_u32_t a;
    a.opcode = CISP_OPCODE_VAL(op);
    a.chan   = ch;
    a.val    = val;
    return cisp_cmd_send(cisp, &a, (uint32_t)sizeof(a), 0u, true);
}

static apple_isp_status_t cisp_cmd_start_processor(apple_isp_cisp_t *cisp)
{
    const apple_isp_cisp_hw_t *hw = cisp->hw;
    apple_isp_status_t st;

    st = cisp_cmd_send_u32(cisp, CISP_OP_PRINT_ENABLE, 1u, true);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    if (hw->pmu_base != 0ULL) {
        cisp_cmd_set_pmu_base_t a;
        a.opcode   = CISP_OPCODE_VAL(CISP_OP_SET_ISP_PMU_BASE);
        a.pmu_base = hw->pmu_base;
        st = cisp_cmd_send(cisp, &a, (uint32_t)sizeof(a), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    if (hw->dsid_count == 1u && hw->dsid_clr_base0 != 0ULL && hw->dsid_clr_range0 != 0u) {
        cisp_cmd_set_dsid_base_t a;
        a.opcode         = CISP_OPCODE_VAL(CISP_OP_SET_DSID_CLR_REG_BASE);
        a.dsid_clr_base  = hw->dsid_clr_base0;
        a.dsid_clr_range = hw->dsid_clr_range0;
        st = cisp_cmd_send(cisp, &a, (uint32_t)sizeof(a), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    } else if (hw->dsid_count > 1u && hw->dsid_count <= 4u &&
               hw->dsid_clr_base0 != 0ULL && hw->dsid_clr_range0 != 0u) {
        cisp_cmd_set_dsid_base2_t a;
        a.opcode          = CISP_OPCODE_VAL(CISP_OP_SET_DSID_CLR_REG_BASE2);
        a.dsid_clr_base0  = hw->dsid_clr_base0;
        a.dsid_clr_base1  = hw->dsid_clr_base1;
        a.dsid_clr_base2  = hw->dsid_clr_base2;
        a.dsid_clr_base3  = hw->dsid_clr_base3;
        a.dsid_clr_range0 = hw->dsid_clr_range0;
        a.dsid_clr_range1 = hw->dsid_clr_range1;
        a.dsid_clr_range2 = hw->dsid_clr_range2;
        a.dsid_clr_range3 = hw->dsid_clr_range3;
        st = cisp_cmd_send(cisp, &a, (uint32_t)sizeof(a), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    if (hw->clock_scratch != 0ULL && hw->bandwidth_scratch != 0ULL &&
        hw->clock_size > 0u && hw->clock_size <= 8u &&
        hw->bandwidth_size > 0u && hw->bandwidth_size <= 8u) {
        cisp_cmd_pmp_ctrl_set_t a;
        cisp_memzero(&a, sizeof(a));
        a.opcode            = CISP_OPCODE_VAL(CISP_OP_PMP_CTRL_SET);
        a.clock_scratch     = hw->clock_scratch;
        a.clock_base        = hw->clock_base;
        a.clock_bit         = hw->clock_bit;
        a.clock_size        = hw->clock_size;
        a.bandwidth_scratch = hw->bandwidth_scratch;
        a.bandwidth_base    = hw->bandwidth_base;
        a.bandwidth_bit     = hw->bandwidth_bit;
        a.bandwidth_size    = hw->bandwidth_size;
        st = cisp_cmd_send(cisp, &a, (uint32_t)sizeof(a), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    return cisp_cmd_send_u32(cisp, CISP_OP_START, 0u, false);
}

static apple_isp_status_t cisp_send_property(apple_isp_cisp_t *cisp,
                                             uint32_t prop_id,
                                             int32_t value,
                                             uint32_t flags)
{
    cisp_cmd_ch_property_t p;
    p.opcode  = CISP_OPCODE_VAL(CISP_OP_CH_PROPERTY_WRITE);
    p.chan    = cisp->current_ch;
    p.prop_id = prop_id;
    p.value   = value;
    p.flags   = flags;
    return cisp_cmd_send(cisp, &p, (uint32_t)sizeof(p), 0u, true);
}

static apple_isp_status_t cisp_push_controls_to_fw(apple_isp_cisp_t *cisp)
{
    const apple_isp_cisp_controls_t *ctrl = &cisp->controls;
    uint32_t ae_flags = ctrl->auto_exposure ? ISP_CISP_CTRL_FLAG_AUTO : ISP_CISP_CTRL_FLAG_MANUAL;
    uint32_t wb_flags = ctrl->auto_white_balance ? ISP_CISP_CTRL_FLAG_AUTO : ISP_CISP_CTRL_FLAG_MANUAL;
    uint32_t af_flags = ctrl->auto_focus ? ISP_CISP_CTRL_FLAG_AUTO : ISP_CISP_CTRL_FLAG_MANUAL;
    apple_isp_status_t st;

    st = cisp_send_property(cisp, CISP_PROP_EXPOSURE_US, (int32_t)ctrl->exposure_us, ae_flags);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_ISO_GAIN, ctrl->gain, ISP_CISP_CTRL_FLAG_MANUAL);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_WB_TEMP_KELVIN, ctrl->white_balance, wb_flags);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_BRIGHTNESS, ctrl->brightness, ISP_CISP_CTRL_FLAG_MANUAL);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_CONTRAST, ctrl->contrast, ISP_CISP_CTRL_FLAG_MANUAL);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_BACKLIGHT_COMP, ctrl->backlight_comp, ISP_CISP_CTRL_FLAG_MANUAL);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_ZOOM, ctrl->zoom, ISP_CISP_CTRL_FLAG_MANUAL);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_PAN, ctrl->pan, ISP_CISP_CTRL_FLAG_MANUAL);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_TILT, ctrl->tilt, ISP_CISP_CTRL_FLAG_MANUAL);
    if (st != APPLE_ISP_OK) return st;
    st = cisp_send_property(cisp, CISP_PROP_FOCUS, ctrl->focus, af_flags);
    if (st != APPLE_ISP_OK) return st;
    return cisp_send_property(cisp, CISP_PROP_CENTER_STAGE,
                              ctrl->center_stage_enable ? 1 : 0, af_flags);
}

/* ==========================================================================
 * 6. 3-Stage ASC7 Firmware Boot & Clean Shutdown (Asahi isp-fw.c)
 * ========================================================================== */

static apple_isp_status_t cisp_reset_coproc(apple_isp_cisp_t *cisp)
{
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_EDPRCR, 0x2u);

    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_FABRIC_0, 0x00FF00FFu);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_FABRIC_1, 0x00FF00FFu);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_FABRIC_2, 0x00FF00FFu);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_FABRIC_3, 0x00FF00FFu);

    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_IRQ_MASK_0, 0xFFFFFFFFu);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_IRQ_MASK_1, 0xFFFFFFFFu);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_IRQ_MASK_2, 0xFFFFFFFFu);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_IRQ_MASK_3, 0xFFFFFFFFu);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_IRQ_MASK_4, 0xFFFFFFFFu);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_IRQ_MASK_5, 0xFFFFFFFFu);

    for (uint32_t r = 0u; r < 128u; ++r) {
        if (cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_FABRIC_WAIT0) == 0u) {
            break;
        }
    }
    for (uint32_t r = 0u; r < 128u; ++r) {
        if (cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_FABRIC_WAIT1) == 0u) {
            break;
        }
    }

    for (uint32_t r = 0u; r < cisp->boot_poll_limit; ++r) {
        uint32_t st = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_STATUS);
        if (st == 0xFFFFFFFFu) {
            return APPLE_ISP_ERR_NO_HW;
        }
        if ((st & ISP_CISP_COPROC_IN_WFI) != 0u) {
            return APPLE_ISP_OK;
        }
        cisp_udelay(&cisp->mmio, cisp->poll_delay_us);
    }
    return APPLE_ISP_ERR_TIMEOUT;
}

static apple_isp_status_t cisp_boot_stage1(apple_isp_cisp_t *cisp)
{
    apple_isp_status_t st;

    st = apple_isp_cisp_pmgr_power_sys(cisp, true);
    if (st != APPLE_ISP_OK) {
        cisp->stage = APPLE_ISP_STAGE_PMGR_FAILED;
        return st;
    }
    st = apple_isp_cisp_pmgr_power_subdomains(cisp, true);
    if (st != APPLE_ISP_OK) {
        cisp->stage = APPLE_ISP_STAGE_PMGR_FAILED;
        return st;
    }

    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_CLOCK_EN, 1u);

    st = cisp_reset_coproc(cisp);
    if (st != APPLE_ISP_OK) {
        cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE1_TIMEOUT;
        return st;
    }

    for (uint32_t g = 0u; g < 8u; ++g) {
        cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_0 + (g * 4u), 0u);
    }
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, cisp->hw->mbox_irq_enable_off, 0u);

    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_CONTROL, 0x0u);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_CONTROL, 0x10u);

    for (uint32_t r = 0u; r < cisp->boot_poll_limit; ++r) {
        uint32_t val = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_7);
        if (val == ISP_CISP_BOOT_MAGIC_FW_READY) {
            return APPLE_ISP_OK;
        }
        cisp_udelay(&cisp->mmio, cisp->poll_delay_us);
    }
    cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE1_TIMEOUT;
    return APPLE_ISP_ERR_TIMEOUT;
}

static apple_isp_status_t cisp_boot_stage2(apple_isp_cisp_t *cisp)
{
    uint32_t num_chans;
    uint32_t args_offset;
    uint32_t extra_size;
    uint64_t args_off_total;
    uint64_t cmd_off_total;
    uint64_t args_iova;
    uint8_t *args_virt;
    apple_isp_cisp_bootargs_t args;
    apple_isp_status_t st;

    num_chans   = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_0);
    args_offset = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_1);
    extra_size  = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_3);

    if (num_chans == 0u || num_chans > ISP_CISP_MAX_IPC_CHANS ||
        extra_size == 0u || extra_size > (64u * 1024u * 1024u)) {
        cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE2_TIMEOUT;
        return APPLE_ISP_ERR_PROTO;
    }

    args_off_total = (uint64_t)args_offset + 0x40ULL;
    cmd_off_total  = args_off_total + (uint64_t)sizeof(args) + 0x40ULL;
    if (cmd_off_total >= cisp->ipc_surf.size ||
        (cisp->ipc_surf.size - cmd_off_total) < ISP_CISP_BUFEXC_STAT_SIZE) {
        cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE2_TIMEOUT;
        return APPLE_ISP_ERR_BOUNDS;
    }

    cisp->num_ipc_chans = num_chans;

    st = cisp_alloc_surf(cisp, (uint64_t)extra_size, &cisp->extra_surf);
    if (st != APPLE_ISP_OK) {
        cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE2_TIMEOUT;
        return st;
    }

    args_iova = cisp->ipc_surf.iova + args_off_total;
    args_virt = ((uint8_t *)cisp->ipc_surf.virt) + (size_t)args_off_total;
    cisp->cmd_iova      = cisp->ipc_surf.iova + cmd_off_total;
    cisp->cmd_virt      = ((uint8_t *)cisp->ipc_surf.virt) + (size_t)cmd_off_total;
    cisp->cmd_max_bytes = cisp->ipc_surf.size - cmd_off_total;

    cisp_memzero(&args, sizeof(args));
    {
        uint64_t shared_end = cisp->mdart.vm_base + 0x10000000ULL;
        uint64_t unk_iova1_full;
        if (cisp->mdart.vm_size != 0ULL &&
            cisp->mdart.vm_size < 0x10000000ULL &&
            cisp->mdart.vm_base <= (UINT64_MAX - cisp->mdart.vm_size)) {
            shared_end = cisp->mdart.vm_base + cisp->mdart.vm_size;
        }
        args.ipc_iova    = cisp->ipc_surf.iova;
        args.ipc_size    = (uint32_t)cisp->ipc_surf.size;
        args.shared_base = cisp->el2_info.heap_top;
        args.shared_size = (args.shared_base < shared_end)
                         ? (shared_end - args.shared_base)
                         : 0x01000000ULL;
        args.extra_iova  = cisp->extra_surf.iova;
        args.extra_size  = cisp->extra_surf.size;
        args.platform_id = cisp->platform_id;
        args.unk5        = 0x40u;
        args.unk7        = 0x1u;
        /* `unk_iova1` at offset 0xBC (before pad_c0 @ 0xC0) is a 32-bit M1/M2 ABI field;
         * only populate when the full IOVA fits in 32 bits, never truncate 41-bit M4 IOVAs. */
        unk_iova1_full   = args_iova + (uint64_t)sizeof(args) - 0xCULL;
        args.unk_iova1   = (unk_iova1_full <= 0xFFFFFFFFULL)
                         ? (uint32_t)unk_iova1_full
                         : 0u;
        args.unk9        = 0x3u;
    }
    cisp_memcpy(args_virt, &args, sizeof(args));

    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_0,
                  (uint32_t)(args_iova & 0xFFFFFFFFULL));
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_1,
                  (uint32_t)(args_iova >> 32u));
    cisp_wmb(&cisp->dma);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_7,
                  ISP_CISP_BOOT_MAGIC_HOST_GO);

    for (uint32_t r = 0u; r < cisp->boot_poll_limit; ++r) {
        uint32_t val = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_7);
        if (val == ISP_CISP_BOOT_MAGIC_FW_READY) {
            return APPLE_ISP_OK;
        }
        cisp_udelay(&cisp->mmio, cisp->poll_delay_us);
    }

    cisp_free_surf(cisp, &cisp->extra_surf);
    cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE2_TIMEOUT;
    return APPLE_ISP_ERR_TIMEOUT;
}

static int32_t cisp_find_chan_idx(const apple_isp_cisp_t *cisp, const char *name)
{
    for (uint32_t i = 0u; i < cisp->num_ipc_chans; ++i) {
        if (cisp->chans[i].valid && cisp_streq_ci(cisp->chans[i].name, name)) {
            return (int32_t)i;
        }
    }
    return -1;
}

static apple_isp_status_t cisp_boot_stage3(apple_isp_cisp_t *cisp)
{
    uint64_t table_iova;
    uint64_t table_sz;
    uint8_t *table_virt;

    cisp_rmb(&cisp->dma);
    table_iova = (uint64_t)cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_0) |
                 ((uint64_t)cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_1) << 32u);
    table_sz   = (uint64_t)cisp->num_ipc_chans * (uint64_t)sizeof(apple_isp_cisp_chan_desc_t);
    table_virt = cisp_translate_surf(&cisp->ipc_surf, table_iova, table_sz);
    if (table_virt == NULL) {
        cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE3_TIMEOUT;
        return APPLE_ISP_ERR_PROTO;
    }

    cisp_memzero(cisp->chans, sizeof(cisp->chans));
    for (uint32_t i = 0u; i < cisp->num_ipc_chans; ++i) {
        apple_isp_cisp_chan_desc_t desc;
        apple_isp_cisp_chan_t *ch = &cisp->chans[i];
        uint64_t ring_sz;
        uint8_t *ring_virt;

        cisp_memcpy(&desc, table_virt + ((size_t)i * sizeof(desc)), sizeof(desc));
        desc.name[63] = '\0';

        if (desc.num == 0u || desc.num > 256u || desc.src >= 32u ||
            (desc.type != ISP_CISP_IPC_CHAN_CMD &&
             desc.type != ISP_CISP_IPC_CHAN_REPLY &&
             desc.type != ISP_CISP_IPC_CHAN_REPORT)) {
            cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE3_TIMEOUT;
            return APPLE_ISP_ERR_PROTO;
        }

        ring_sz   = (uint64_t)desc.num * (uint64_t)ISP_CISP_IPC_MSG_SIZE;
        ring_virt = cisp_translate_surf(&cisp->ipc_surf, desc.iova, ring_sz);
        if (ring_virt == NULL) {
            cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE3_TIMEOUT;
            return APPLE_ISP_ERR_BOUNDS;
        }

        ch->valid    = true;
        cisp_strlcpy(ch->name, desc.name, sizeof(ch->name));
        ch->type     = desc.type;
        ch->src      = desc.src;
        ch->doorbell = 1u << desc.src;
        ch->num      = desc.num;
        ch->cursor   = 0u;
        ch->iova     = desc.iova;
        ch->size     = ring_sz;
        ch->virt     = ring_virt;
    }

    cisp->idx_tm = cisp_find_chan_idx(cisp, "TERMINAL");
    cisp->idx_io = cisp_find_chan_idx(cisp, "IO");
    cisp->idx_dg = cisp_find_chan_idx(cisp, "DEBUG");
    cisp->idx_bh = cisp_find_chan_idx(cisp, "BUF_H2T");
    cisp->idx_bt = cisp_find_chan_idx(cisp, "BUF_T2H");
    cisp->idx_sm = cisp_find_chan_idx(cisp, "SHAREDMALLOC");
    cisp->idx_it = cisp_find_chan_idx(cisp, "IO_T2H");

    if (cisp->idx_tm < 0 || cisp->idx_io < 0 || cisp->idx_dg < 0 ||
        cisp->idx_bh < 0 || cisp->idx_bt < 0 || cisp->idx_sm < 0 ||
        cisp->idx_it < 0) {
        cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE3_TIMEOUT;
        return APPLE_ISP_ERR_PROTO;
    }

    /* Pre-mask COMMAND rings with ISP_IPC_FLAG_ACK before signalling Stage 3 */
    for (uint32_t i = 0u; i < cisp->num_ipc_chans; ++i) {
        apple_isp_cisp_chan_t *ch = &cisp->chans[i];
        if (!ch->valid || ch->type != ISP_CISP_IPC_CHAN_CMD) {
            continue;
        }
        for (uint32_t j = 0u; j < ch->num; ++j) {
            apple_isp_cisp_msg_t m;
            cisp_memzero(&m, sizeof(m));
            m.arg0 = ISP_CISP_IPC_FLAG_ACK;
            cisp_chan_write_msg(cisp, ch, j, &m);
        }
    }

    cisp_wmb(&cisp->dma);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_3,
                  ISP_CISP_BOOT_MAGIC_FW_READY);

    for (uint32_t r = 0u; r < cisp->boot_poll_limit; ++r) {
        uint32_t val = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_3);
        if (val == 0u) {
            return APPLE_ISP_OK;
        }
        cisp_udelay(&cisp->mmio, cisp->poll_delay_us);
    }

    cisp->stage = APPLE_ISP_STAGE_BOOT_STAGE3_TIMEOUT;
    return APPLE_ISP_ERR_TIMEOUT;
}

/* ==========================================================================
 * 7. Public Lifecycle, Boot, Detection, Capture & Streaming API
 * ========================================================================== */

apple_isp_status_t apple_isp_cisp_init(apple_isp_cisp_t *cisp,
                                       apple_isp_soc_id_t soc_id,
                                       const apple_isp_mmio_ops_t *mmio,
                                       const apple_isp_cisp_dma_ops_t *dma,
                                       uint32_t dart_mask,
                                       bool has_pmgr,
                                       bool has_mbox,
                                       const apple_isp_el2_cam_info_t *el2_info)
{
    apple_isp_status_t st;
    uint64_t vm_sz;

    const apple_isp_soc_profile_t *prof;

    if (cisp == NULL || mmio == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    cisp_memzero(cisp, sizeof(*cisp));
    cisp->hw              = apple_isp_cisp_get_hw(soc_id);
    prof                  = apple_isp_find_profile_by_chip_id((uint32_t)cisp->hw->soc_id);
    cisp->mmio            = *mmio;
    if (dma != NULL) {
        cisp->dma         = *dma;
    }
    cisp->has_pmgr         = has_pmgr;
    cisp->has_mbox         = has_mbox;
    cisp->aux_bar_size     = (prof != NULL && prof->aux_pmgr_size != 0u)
                           ? (uint64_t)prof->aux_pmgr_size
                           : 0x18000ULL;
    cisp->has_center_stage = cisp_soc_is_m4(cisp->hw->soc_id);
    cisp->platform_id      = cisp->hw->default_platform_id;
    cisp->temporal_filter  = cisp->hw->default_temporal_filter;
    cisp->boot_poll_limit  = 1000u;
    cisp->cmd_poll_limit   = 3000u;
    cisp->poll_delay_us    = 1000u;
    cisp->idx_tm = -1;
    cisp->idx_io = -1;
    cisp->idx_dg = -1;
    cisp->idx_bh = -1;
    cisp->idx_bt = -1;
    cisp->idx_sm = -1;
    cisp->idx_it = -1;

    apple_isp_cisp_controls_default(&cisp->controls);
    (void)apple_isp_cisp_get_preset(cisp->hw->soc_id, 1920u, 1080u,
                                    cisp->controls.center_stage_enable, &cisp->active_preset);

    cisp->stage = APPLE_ISP_STAGE_BARS_MAPPED;

    if (!has_mbox) {
        cisp->stage      = APPLE_ISP_STAGE_NO_MBOX_BAR;
        cisp->last_error = APPLE_ISP_ERR_NO_HW;
        return APPLE_ISP_OK;
    }

    if (el2_info == NULL || !apple_isp_el2_cam_info_valid(el2_info)) {
        cisp->stage      = APPLE_ISP_STAGE_NO_FW_SEGMENTS;
        cisp->last_error = APPLE_ISP_ERR_NO_HW;
        return APPLE_ISP_OK;
    }

    cisp->el2_info = *el2_info;
    if (el2_info->platform_id != 0u) {
        cisp->platform_id = el2_info->platform_id;
    }

    /* Power on ps_rmx1 + ps_isp_sys BEFORE touching any ISP coproc or DART MMIO!
     * On live T8112/T8103, reading ISP_CISP_COPROC_ASC_VERSION (0x22B800000) ALSO
     * requires the SoC version subdomain (PMGR1+0x4018 ps_isp_fe on T8103/T8112,
     * 0x4008 on T6020/T6021; matches m1n1 src/isp.c:110-120) to be ACTIVE, otherwise
     * reading 0x22B800000 raises a hardware Synchronous External Abort (ESR=0x92000010)! */
    st = apple_isp_cisp_pmgr_power_sys(cisp, true);
    if (st != APPLE_ISP_OK) {
        cisp->stage      = APPLE_ISP_STAGE_PMGR_FAILED;
        cisp->last_error = st;
        return st;
    }

    /* Strict fail-closed PMGR power-gate guard:
     * NEVER read ISP_CISP_COPROC_ASC_VERSION unless PMGR is present AND the SoC
     * version domain is verified PS_ACTUAL == 0xF (avoids ESR=0x92000010!). */
    if (cisp->has_pmgr && cisp->hw != NULL) {
        uint32_t ver_pmgr_off = apple_isp_profile_pmgr_offset(cisp->hw->soc_id);
        if (ver_pmgr_off == 0u) {
            cisp->stage      = APPLE_ISP_STAGE_PMGR_FAILED;
            cisp->last_error = APPLE_ISP_ERR_NO_HW;
            return APPLE_ISP_ERR_NO_HW;
        }
        if (!cisp_aux_offset_in_bounds(cisp, ver_pmgr_off)) {
            cisp->stage      = APPLE_ISP_STAGE_PMGR_FAILED;
            cisp->last_error = APPLE_ISP_ERR_BOUNDS;
            return APPLE_ISP_ERR_BOUNDS;
        }
        uint32_t cur = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_AUX, ver_pmgr_off);
        if (cur == 0xFFFFFFFFu) {
            cisp->stage      = APPLE_ISP_STAGE_PMGR_FAILED;
            cisp->last_error = APPLE_ISP_ERR_NO_HW;
            return APPLE_ISP_ERR_NO_HW;
        }
        if ((cur & ISP_CISP_PMGR_PARENT_OFF) != 0u) {
            cisp->stage      = APPLE_ISP_STAGE_PMGR_FAILED;
            cisp->last_error = APPLE_ISP_ERR_STATE;
            return APPLE_ISP_ERR_STATE;
        }
        uint32_t actual = (cur & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
        bool was_active = (actual == ISP_CISP_PMGR_PS_ACTIVE);
        apple_isp_status_t vst = was_active
            ? APPLE_ISP_OK
            : cisp_pmgr_set_domain(cisp, ver_pmgr_off, true, false, false);
        if (vst != APPLE_ISP_OK) {
            cisp->stage      = APPLE_ISP_STAGE_PMGR_FAILED;
            cisp->last_error = vst;
            return vst;
        }
        uint32_t post = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_AUX, ver_pmgr_off);
        uint32_t post_actual = (post & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
        if (post == 0xFFFFFFFFu || (post & ISP_CISP_PMGR_PARENT_OFF) != 0u ||
            post_actual != ISP_CISP_PMGR_PS_ACTIVE) {
            cisp->stage      = APPLE_ISP_STAGE_PMGR_FAILED;
            cisp->last_error = APPLE_ISP_ERR_STATE;
            return APPLE_ISP_ERR_STATE;
        }
        /* M4 (T8132/T604x) ISP fabric does not expose the M1/M2 ASC_VERSION register
         * at +0x01800000 (live Mac16,13 silicon raises dfsc=0x10 External Abort +
         * SPTM-locked L2C SError, matching m1n1-m4/src/isp.c). */
        if (!cisp_soc_is_m4(cisp->hw->soc_id)) {
            cisp->asc_version = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_ISP,
                                              ISP_CISP_COPROC_ASC_VERSION);
        }
        if (!was_active) {
            (void)cisp_pmgr_set_domain(cisp, ver_pmgr_off, false, false, false);
        }
    }

    vm_sz = (el2_info->vm_size != 0ULL) ? el2_info->vm_size : ISP_CISP_DEFAULT_VM_SIZE;
    st = apple_isp_mdart_init(&cisp->mdart, mmio, &cisp->dma,
                              dart_mask, 0u, el2_info->heap_top, vm_sz);
    if (st != APPLE_ISP_OK) {
        cisp->stage      = APPLE_ISP_STAGE_DART_INIT_FAILED;
        cisp->last_error = st;
        return st;
    }

    /* Map fixed iBoot/m1n1 firmware segments (__TEXT, __DATA, Heap) */
    st = apple_isp_mdart_map_fixed(&cisp->mdart, el2_info->seg0_iova,
                                   el2_info->seg0_phys, el2_info->seg0_size,
                                   APPLE_DART_PROT_RW);
    if (st == APPLE_ISP_OK) {
        st = apple_isp_mdart_map_fixed(&cisp->mdart, el2_info->seg1_iova,
                                       el2_info->seg1_phys, el2_info->seg1_size,
                                       APPLE_DART_PROT_RW);
    }
    if (st == APPLE_ISP_OK) {
        st = apple_isp_mdart_map_fixed(&cisp->mdart, el2_info->heap_iova,
                                       el2_info->heap_phys, el2_info->heap_size,
                                       APPLE_DART_PROT_RW);
    }
    if (st == APPLE_ISP_OK) {
        st = apple_isp_mdart_activate(&cisp->mdart);
    }
    if (st != APPLE_ISP_OK) {
        apple_isp_mdart_destroy(&cisp->mdart);
        cisp->stage      = APPLE_ISP_STAGE_DART_INIT_FAILED;
        cisp->last_error = st;
        return st;
    }

    /* Allocate static firmware IPC & calibration data surfaces */
    st = cisp_alloc_surf(cisp, ISP_CISP_IPC_SURF_SIZE, &cisp->ipc_surf);
    if (st == APPLE_ISP_OK) {
        st = cisp_alloc_surf(cisp, ISP_CISP_DATA_SURF_SIZE, &cisp->data_surf);
    }
    if (st != APPLE_ISP_OK) {
        cisp_free_surf(cisp, &cisp->ipc_surf);
        apple_isp_mdart_destroy(&cisp->mdart);
        cisp->stage      = APPLE_ISP_STAGE_DART_INIT_FAILED;
        cisp->last_error = st;
        return st;
    }

    cisp->stage      = APPLE_ISP_STAGE_DART_READY;
    cisp->last_error = APPLE_ISP_OK;
    return APPLE_ISP_OK;
}

void apple_isp_cisp_destroy(apple_isp_cisp_t *cisp)
{
    if (cisp == NULL) {
        return;
    }
    if (cisp->streaming) {
        (void)apple_isp_cisp_stop_streaming(cisp);
    }
    if (cisp->fw_booted) {
        (void)apple_isp_cisp_shutdown(cisp);
    }
    apple_isp_cisp_free_frame_slots(cisp);
    for (uint32_t i = 0u; i < ISP_CISP_META_BUF_COUNT; ++i) {
        cisp_free_surf(cisp, &cisp->meta_surfs[i]);
    }
    cisp_collect_gc(cisp);
    cisp_free_surf(cisp, &cisp->extra_surf);
    cisp_free_surf(cisp, &cisp->data_surf);
    cisp_free_surf(cisp, &cisp->ipc_surf);
    apple_isp_mdart_destroy(&cisp->mdart);
}

apple_isp_status_t apple_isp_cisp_set_calibration(apple_isp_cisp_t *cisp,
                                                  const uint8_t *data,
                                                  uint32_t size)
{
    if (cisp == NULL || data == NULL || size < 16u || size > ISP_CISP_DATA_SURF_SIZE) {
        return APPLE_ISP_ERR_ARG;
    }
    cisp->setfile_ptr  = data;
    cisp->setfile_size = size;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cisp_boot(apple_isp_cisp_t *cisp)
{
    apple_isp_status_t st;

    if (cisp == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (!cisp->has_mbox) {
        cisp->stage      = APPLE_ISP_STAGE_NO_MBOX_BAR;
        cisp->last_error = APPLE_ISP_ERR_NO_HW;
        return APPLE_ISP_ERR_NO_HW;
    }
    if (!cisp->mdart.initialized || !cisp->ipc_surf.allocated || !cisp->data_surf.allocated) {
        cisp->stage      = APPLE_ISP_STAGE_NO_FW_SEGMENTS;
        cisp->last_error = APPLE_ISP_ERR_NO_HW;
        return APPLE_ISP_ERR_NO_HW;
    }
    if (cisp->fw_booted) {
        return APPLE_ISP_OK;
    }

    st = cisp_boot_stage1(cisp);
    if (st != APPLE_ISP_OK) {
        cisp->last_error = st;
        (void)apple_isp_cisp_pmgr_power_subdomains(cisp, false);
        cisp_collect_gc(cisp);
        return st;
    }

    st = cisp_boot_stage2(cisp);
    if (st != APPLE_ISP_OK) {
        cisp->last_error = st;
        cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_CONTROL, 0u);
        (void)apple_isp_cisp_pmgr_power_subdomains(cisp, false);
        cisp_collect_gc(cisp);
        return st;
    }

    st = cisp_boot_stage3(cisp);
    if (st != APPLE_ISP_OK) {
        cisp->last_error = st;
        cisp_free_surf(cisp, &cisp->extra_surf);
        cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_CONTROL, 0u);
        (void)apple_isp_cisp_pmgr_power_subdomains(cisp, false);
        cisp_collect_gc(cisp);
        return st;
    }

    /* Enable MBOX interrupts and start command processor */
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, cisp->hw->mbox_irq_enable_off, 0xFu);

    st = cisp_cmd_start_processor(cisp);
    if (st != APPLE_ISP_OK) {
        cisp->stage      = APPLE_ISP_STAGE_CMD_PROC_FAILED;
        cisp->last_error = st;
        cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, cisp->hw->mbox_irq_enable_off, 0u);
        cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_1,
                      ISP_CISP_BOOT_MAGIC_SHUTDOWN);
        cisp_free_surf(cisp, &cisp->extra_surf);
        cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_CONTROL, 0u);
        (void)apple_isp_cisp_pmgr_power_subdomains(cisp, false);
        cisp_collect_gc(cisp);
        return st;
    }

    (void)apple_isp_cisp_service_t2h(cisp);
    cisp->fw_booted  = true;
    cisp->stage      = APPLE_ISP_STAGE_READY;
    cisp->last_error = APPLE_ISP_OK;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cisp_detect_camera(apple_isp_cisp_t *cisp)
{
    cisp_cmd_config_get_t cfg;
    apple_isp_status_t st;

    if (cisp == NULL || !cisp->fw_booted) {
        return APPLE_ISP_ERR_STATE;
    }

    cisp_memzero(&cfg, sizeof(cfg));
    cfg.opcode = CISP_OPCODE_VAL(CISP_OP_CONFIG_GET);
    st = cisp_cmd_send_read(cisp, &cfg, (uint32_t)sizeof(cfg));
    if (st != APPLE_ISP_OK) {
        cisp->stage      = APPLE_ISP_STAGE_SENSOR_DETECT_FAILED;
        cisp->last_error = st;
        return st;
    }
    if (cfg.num_channels == 0u) {
        cisp->stage      = APPLE_ISP_STAGE_SENSOR_DETECT_FAILED;
        cisp->last_error = APPLE_ISP_ERR_NO_HW;
        return APPLE_ISP_ERR_NO_HW;
    }

    cisp->num_cam_channels = (cfg.num_channels > 6u) ? 6u : cfg.num_channels;
    cisp->current_ch       = 0u;
    cisp->timestamp_freq   = cfg.timestamp_freq;

    cisp_memzero(&cisp->scratch_ch_info, sizeof(cisp->scratch_ch_info));
    cisp->scratch_ch_info.opcode = CISP_OPCODE_VAL(CISP_OP_CH_INFO_GET);
    cisp->scratch_ch_info.chan   = cisp->current_ch;
    st = cisp_cmd_send_read(cisp, &cisp->scratch_ch_info, (uint32_t)sizeof(cisp->scratch_ch_info));
    if (st != APPLE_ISP_OK) {
        cisp->stage      = APPLE_ISP_STAGE_SENSOR_DETECT_FAILED;
        cisp->last_error = st;
        return st;
    }

    cisp->sensor_version = cisp->scratch_ch_info.version;
    cisp->sensor_presets = cisp->scratch_ch_info.num_presets;
    cisp_memzero(cisp->module_sn, sizeof(cisp->module_sn));
    cisp_memcpy(cisp->module_sn, cisp->scratch_ch_info.module_sn, 20u);
    cisp->module_sn[20] = '\0';

    cisp->stage      = APPLE_ISP_STAGE_READY;
    cisp->last_error = APPLE_ISP_OK;
    return APPLE_ISP_OK;
}

static apple_isp_status_t cisp_cmd_buffer_pool_cfg(apple_isp_cisp_t *cisp,
                                                   uint32_t ch,
                                                   uint16_t pool_type)
{
    cisp_cmd_ch_buffer_pool_config_set_t a;
    cisp_memzero(&a, sizeof(a));
    a.opcode      = CISP_OPCODE_VAL(CISP_OP_CH_BUFFER_POOL_CONFIG_SET);
    a.chan        = ch;
    a.type        = pool_type;
    a.count       = (uint16_t)ISP_CISP_META_BUF_COUNT;
    a.meta_size0  = cisp->hw->meta_size;
    a.meta_size1  = cisp->hw->meta_size;
    a.data_blocks = 1u;
    a.compress    = 0u;
    return cisp_cmd_send(cisp, &a, (uint32_t)sizeof(a), (uint32_t)sizeof(a), true);
}

apple_isp_status_t apple_isp_cisp_configure_capture(apple_isp_cisp_t *cisp,
                                                    uint32_t width,
                                                    uint32_t height)
{
    apple_isp_cisp_preset_t preset;
    uint32_t ch;
    apple_isp_status_t st;

    if (cisp == NULL || !cisp->fw_booted) {
        return APPLE_ISP_ERR_STATE;
    }
    if (!apple_isp_cisp_get_preset(cisp->hw->soc_id, width, height,
                                   cisp->controls.center_stage_enable, &preset)) {
        return APPLE_ISP_ERR_UNSUPPORTED;
    }
    apple_isp_cisp_apply_ptz_to_preset(&cisp->controls, &preset);
    cisp->active_preset = preset;
    ch = cisp->current_ch;

    (void)cisp_cmd_send_u32(cisp, CISP_OP_FLICKER_SENSOR_SET, 0u, true);

    /* Optional calibration setfile load into data_surf */
    cisp->setfile_loaded = false;
    if (cisp->setfile_ptr != NULL && cisp->setfile_size >= 16u &&
        cisp->setfile_size <= cisp->data_surf.size) {
        bool magic_ok = true;
        if (cisp->sensor_version == ISP_CISP_SENSOR_IMX558) {
            uint32_t be_magic = cisp_read_be32(cisp->setfile_ptr);
            magic_ok = (be_magic == ISP_CISP_SETFILE_J413_MAGIC &&
                        cisp->setfile_size >= ISP_CISP_SETFILE_J413_SIZE);
        }
        if (magic_ok) {
            cisp_cmd_ch_set_file_load64_t sf;
            uint32_t load_sz = (cisp->sensor_version == ISP_CISP_SENSOR_IMX558)
                             ? ISP_CISP_SETFILE_J413_SIZE
                             : cisp->setfile_size;
            cisp_memcpy(cisp->data_surf.virt, cisp->setfile_ptr, load_sz);
            cisp_sync_for_device(&cisp->dma, cisp->data_surf.virt, load_sz);
            cisp_wmb(&cisp->dma);
            sf.opcode = CISP_OPCODE_VAL(CISP_OP_CH_SET_FILE_LOAD);
            sf.chan   = ch;
            sf.addr   = cisp->data_surf.iova;
            sf.size   = load_sz;
            if (cisp_cmd_send(cisp, &sf, (uint32_t)sizeof(sf), 0u, true) == APPLE_ISP_OK) {
                cisp->setfile_loaded = true;
            }
        }
    }

    if (cisp->hw->lpdp) {
        cisp_cmd_ch_lpdp_tuning_set_t lpdp;
        lpdp.opcode = CISP_OPCODE_VAL(CISP_OP_CH_LPDP_HS_RECEIVER_TUNING);
        lpdp.chan   = ch;
        lpdp.unk1   = 1u;
        lpdp.unk2   = 15u;
        st = cisp_cmd_send(cisp, &lpdp, (uint32_t)sizeof(lpdp), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_CH_SBS_ENABLE, ch, 1u);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_CH_CAMERA_CONFIG_SELECT, ch, preset.config_index);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_CH_BUFFER_RECYCLE_MODE_SET, ch,
                              CISP_RECYCLE_MODE_EMPTY_ONLY);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_u32(cisp, CISP_OP_CH_BUFFER_RECYCLE_START, ch, false);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    {
        cisp_cmd_ch_crop_set_t crop;
        crop.opcode = CISP_OPCODE_VAL(cisp->hw->scl1 ? CISP_OP_CH_CROP_SCL1_SET
                                                     : CISP_OP_CH_CROP_SET);
        crop.chan   = ch;
        crop.x1     = preset.crop_x;
        crop.y1     = preset.crop_y;
        crop.x2     = preset.crop_w;
        crop.y2     = preset.crop_h;
        st = cisp_cmd_send(cisp, &crop, (uint32_t)sizeof(crop), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    {
        cisp_cmd_ch_output_config_set_t outc;
        cisp_memzero(&outc, sizeof(outc));
        outc.opcode       = CISP_OPCODE_VAL(cisp->hw->scl1 ? CISP_OP_CH_OUTPUT_CONFIG_SCL1_SET
                                                           : CISP_OP_CH_OUTPUT_CONFIG_SET);
        outc.chan         = ch;
        outc.width        = preset.output_w;
        outc.height       = preset.output_h;
        outc.colorspace   = CISP_COLORSPACE_BT709;
        outc.format       = CISP_OUT_FMT_YUV_2PLANE;
        outc.strides[0]   = preset.strides[0];
        outc.strides[1]   = preset.strides[1];
        outc.strides[2]   = preset.strides[2];
        outc.padding_rows = 0u;
        outc.unk_h0       = preset.output_h;
        outc.compress     = 0u;
        outc.unk_w2       = preset.output_w;
        st = cisp_cmd_send(cisp, &outc, (uint32_t)sizeof(outc), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_CH_PREVIEW_STREAM_SET, ch, 1u);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_u32(cisp, CISP_OP_CH_CNR_START, ch, false);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    {
        cisp_cmd_ch_mbnr_enable_t mbnr;
        mbnr.opcode        = CISP_OPCODE_VAL(CISP_OP_CH_MBNR_ENABLE);
        mbnr.chan          = ch;
        mbnr.use_case      = 0u;
        mbnr.mode          = CISP_MBNR_ENABLE_VAL;
        mbnr.enable_chroma = 1u;
        st = cisp_cmd_send(cisp, &mbnr, (uint32_t)sizeof(mbnr), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    {
        cisp_cmd_ch_ae_fd_scene_metering_t ae;
        ae.opcode = CISP_OPCODE_VAL(CISP_OP_APPLE_CH_AE_FD_SCENE_METERING);
        ae.chan   = ch;
        ae.unk_c  = 0x000000B8u;
        ae.unk_10 = 0x02000200u;
        ae.unk_14 = 0x00280800u;
        ae.unk_18 = 0x00E10028u;
        ae.unk_1c = 0x000A0399u;
        ae.unk_20 = 0x03CC02CCu;
        st = cisp_cmd_send(cisp, &ae, (uint32_t)sizeof(ae), (uint32_t)sizeof(ae), true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_APPLE_CH_AE_METERING_MODE, ch, 3u);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_CH_AE_STABILITY_SET, ch, 32u);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_CH_AE_STABILITY_TO_STABLE_SET, ch, 20u);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    {
        cisp_cmd_ch_sif_pixel_format_set_t sif;
        sif.opcode   = CISP_OPCODE_VAL(CISP_OP_CH_SIF_PIXEL_FORMAT_SET);
        sif.chan     = ch;
        sif.format   = 3u;
        sif.type     = 1u;
        sif.compress = 0u;
        sif.unk_10   = 0u;
        st = cisp_cmd_send(cisp, &sif, (uint32_t)sizeof(sif), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_CH_AE_FRAME_RATE_MAX_SET, ch, CISP_FPS_MAX_DEN);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_ch_u32(cisp, CISP_OP_CH_AE_FRAME_RATE_MIN_SET, ch, CISP_FPS_MIN_DEN);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    {
        cisp_cmd_ch_temp_filter_start_t tf;
        tf.opcode = CISP_OPCODE_VAL(CISP_OP_APPLE_CH_TEMP_FILTER_START);
        tf.chan   = ch;
        tf.unk_c  = 1u;
        tf.unk_10 = cisp->temporal_filter;
        st = cisp_cmd_send(cisp, &tf, (uint32_t)sizeof(tf), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    st = cisp_cmd_send_u32(cisp, CISP_OP_APPLE_CH_MOTION_HIST_START, ch, false);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_u32(cisp, CISP_OP_APPLE_CH_TEMP_FILTER_ENABLE, ch, false);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_buffer_pool_cfg(cisp, ch, CISP_POOL_META);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_buffer_pool_cfg(cisp, ch, CISP_POOL_META_CAPTURE);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_push_controls_to_fw(cisp);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    cisp->stage      = APPLE_ISP_STAGE_CONFIGURED;
    cisp->last_error = APPLE_ISP_OK;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cisp_set_controls(apple_isp_cisp_t *cisp,
                                               const apple_isp_cisp_controls_t *ctrl)
{
    apple_isp_cisp_controls_t sanitized;
    apple_isp_status_t st;

    if (cisp == NULL || ctrl == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    sanitized = *ctrl;
    (void)apple_isp_cisp_validate_controls(cisp, &sanitized);
    cisp->controls = sanitized;
    cisp->control_updates++;

    if (cisp->active_preset.output_w != 0u && cisp->active_preset.output_h != 0u) {
        apple_isp_cisp_preset_t updated;
        if (apple_isp_cisp_get_preset(cisp->hw != NULL ? cisp->hw->soc_id : APPLE_ISP_SOC_T8112,
                                      cisp->active_preset.output_w,
                                      cisp->active_preset.output_h,
                                      sanitized.center_stage_enable,
                                      &updated)) {
            apple_isp_cisp_apply_ptz_to_preset(&sanitized, &updated);
            cisp->active_preset = updated;
        }
    }

    if (!cisp->fw_booted || !cisp->has_mbox) {
        return APPLE_ISP_OK;
    }

    st = cisp_push_controls_to_fw(cisp);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    if (cisp->streaming && cisp->hw != NULL) {
        cisp_cmd_ch_crop_set_t crop;
        crop.opcode = CISP_OPCODE_VAL(cisp->hw->scl1 ? CISP_OP_CH_CROP_SCL1_SET
                                                     : CISP_OP_CH_CROP_SET);
        crop.chan   = cisp->current_ch;
        crop.x1     = cisp->active_preset.crop_x;
        crop.y1     = cisp->active_preset.crop_y;
        crop.x2     = cisp->active_preset.crop_w;
        crop.y2     = cisp->active_preset.crop_h;
        st = cisp_cmd_send(cisp, &crop, (uint32_t)sizeof(crop), 0u, true);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cisp_get_controls(const apple_isp_cisp_t *cisp,
                                               apple_isp_cisp_controls_t *ctrl_out)
{
    if (cisp == NULL || ctrl_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    *ctrl_out = cisp->controls;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cisp_alloc_frame_slots(apple_isp_cisp_t *cisp, uint32_t count)
{
    uint64_t frame_sz;

    if (cisp == NULL || !cisp->mdart.initialized ||
        count == 0u || count > ISP_CISP_MAX_FRAME_SLOTS) {
        return APPLE_ISP_ERR_ARG;
    }
    apple_isp_cisp_free_frame_slots(cisp);

    frame_sz = (uint64_t)cisp->active_preset.total_size;
    if (frame_sz == 0ULL) {
        return APPLE_ISP_ERR_STATE;
    }

    /* Ensure metadata surfaces are allocated */
    for (uint32_t m = 0u; m < ISP_CISP_META_BUF_COUNT; ++m) {
        if (!cisp->meta_surfs[m].allocated) {
            apple_isp_status_t st = cisp_alloc_surf(cisp, ISP_CISP_META_SURF_ALLOC_SIZE,
                                                    &cisp->meta_surfs[m]);
            if (st != APPLE_ISP_OK) {
                return st;
            }
        }
        cisp->meta_surfs[m].submitted = false;
    }

    for (uint32_t i = 0u; i < count; ++i) {
        apple_isp_status_t st = cisp_alloc_surf(cisp, frame_sz, &cisp->slots[i].surf);
        if (st != APPLE_ISP_OK) {
            apple_isp_cisp_free_frame_slots(cisp);
            return st;
        }
        cisp->slots[i].state        = ISP_CISP_SLOT_PENDING;
        cisp->slots[i].seq          = 0u;
        cisp->slots[i].timestamp_us = 0ULL;
        cisp->slots[i].error        = false;
        cisp->slot_count            = i + 1u;
    }
    return APPLE_ISP_OK;
}

void apple_isp_cisp_free_frame_slots(apple_isp_cisp_t *cisp)
{
    if (cisp == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < ISP_CISP_MAX_FRAME_SLOTS; ++i) {
        if (cisp->slots[i].surf.allocated) {
            cisp_free_surf(cisp, &cisp->slots[i].surf);
        }
        cisp->slots[i].state = ISP_CISP_SLOT_FREE;
    }
    cisp->slot_count = 0u;
}

apple_isp_status_t apple_isp_cisp_submit_buffers(apple_isp_cisp_t *cisp)
{
    apple_isp_cisp_chan_t *bh;
    apple_isp_cisp_buflist_hdr_t hdr;
    uint32_t count = 0u;
    size_t offset = sizeof(hdr);
    uint64_t total_len;
    apple_isp_status_t st;

    if (cisp == NULL || !cisp->fw_booted || cisp->idx_bh < 0 || cisp->cmd_virt == NULL) {
        return APPLE_ISP_ERR_STATE;
    }
    bh = &cisp->chans[cisp->idx_bh];

    /* Package unsubmitted metadata surfaces */
    for (uint32_t m = 0u; m < ISP_CISP_META_BUF_COUNT; ++m) {
        apple_isp_cisp_buflist_entry_t ent;
        if (!cisp->meta_surfs[m].allocated || cisp->meta_surfs[m].submitted) {
            continue;
        }
        if (offset + sizeof(ent) > cisp->cmd_max_bytes) {
            break;
        }
        cisp_memzero(&ent, sizeof(ent));
        ent.num_planes = 1u;
        ent.pool_type  = CISP_POOL_META;
        ent.iovas[0]   = cisp->meta_surfs[m].iova;
        ent.flags[0]   = ISP_CISP_BUFLIST_FLAG_DEFAULT;
        cisp_memcpy(cisp->cmd_virt + offset, &ent, sizeof(ent));
        offset += sizeof(ent);
        cisp->meta_surfs[m].submitted = true;
        count++;
    }

    /* Package pending NV12 capture frame slots (2 planes: Y + UV) */
    for (uint32_t s = 0u; s < cisp->slot_count; ++s) {
        apple_isp_cisp_buflist_entry_t ent;
        if (cisp->slots[s].state != ISP_CISP_SLOT_PENDING || !cisp->slots[s].surf.allocated) {
            continue;
        }
        if (offset + sizeof(ent) > cisp->cmd_max_bytes) {
            break;
        }
        cisp_memzero(&ent, sizeof(ent));
        ent.num_planes = 2u;
        ent.pool_type  = cisp->hw->scl1 ? CISP_POOL_RENDERED_SCL1 : CISP_POOL_RENDERED;
        ent.iovas[0]   = cisp->slots[s].surf.iova;
        ent.flags[0]   = ISP_CISP_BUFLIST_FLAG_DEFAULT;
        ent.iovas[1]   = cisp->slots[s].surf.iova + (uint64_t)cisp->active_preset.plane_size[0];
        ent.flags[1]   = ISP_CISP_BUFLIST_FLAG_DEFAULT;
        cisp_memcpy(cisp->cmd_virt + offset, &ent, sizeof(ent));
        cisp_sync_for_device(&cisp->dma, cisp->slots[s].surf.virt,
                             (size_t)cisp->slots[s].surf.size);
        offset += sizeof(ent);
        cisp->slots[s].state = ISP_CISP_SLOT_SUBMITTED;
        count++;
    }

    if (count == 0u) {
        return APPLE_ISP_OK;
    }

    hdr.type        = 1ULL;
    hdr.num_buffers = (uint64_t)count;
    cisp_memcpy(cisp->cmd_virt, &hdr, sizeof(hdr));
    cisp_sync_for_device(&cisp->dma, cisp->cmd_virt, offset);
    cisp_wmb(&cisp->dma);

    total_len = ((uint64_t)offset < ISP_CISP_BUFEXC_STAT_SIZE)
              ? (uint64_t)ISP_CISP_BUFEXC_STAT_SIZE
              : (uint64_t)offset;

    cisp_memzero(&bh->req, sizeof(bh->req));
    bh->req.arg0 = cisp->cmd_iova;
    bh->req.arg1 = total_len;
    bh->req.arg2 = ISP_CISP_BUFEXC_FLAG_COMMAND;

    st = cisp_chan_send(cisp, bh, true);
    if (st != APPLE_ISP_OK) {
        /* Roll back submitted flags on failure */
        for (uint32_t m = 0u; m < ISP_CISP_META_BUF_COUNT; ++m) {
            cisp->meta_surfs[m].submitted = false;
        }
        for (uint32_t s = 0u; s < cisp->slot_count; ++s) {
            if (cisp->slots[s].state == ISP_CISP_SLOT_SUBMITTED) {
                cisp->slots[s].state = ISP_CISP_SLOT_PENDING;
            }
        }
    }
    return st;
}

apple_isp_status_t apple_isp_cisp_start_streaming(apple_isp_cisp_t *cisp,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t num_slots)
{
    apple_isp_status_t st;

    if (cisp == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (cisp->streaming) {
        return APPLE_ISP_OK;
    }

    if (!cisp->fw_booted) {
        st = apple_isp_cisp_boot(cisp);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }
    if (cisp->sensor_version == 0u) {
        st = apple_isp_cisp_detect_camera(cisp);
        if (st != APPLE_ISP_OK) {
            return st;
        }
    }

    st = apple_isp_cisp_configure_capture(cisp, width, height);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = apple_isp_cisp_alloc_frame_slots(cisp, num_slots);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = apple_isp_cisp_submit_buffers(cisp);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = cisp_cmd_send_u32(cisp, CISP_OP_CH_START, cisp->current_ch, false);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    cisp->streaming  = true;
    cisp->stage      = APPLE_ISP_STAGE_STREAMING;
    cisp->last_error = APPLE_ISP_OK;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cisp_stop_streaming(apple_isp_cisp_t *cisp)
{
    if (cisp == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (!cisp->streaming) {
        return APPLE_ISP_OK;
    }

    if (cisp->fw_booted) {
        (void)cisp_cmd_send_u32(cisp, CISP_OP_CH_STOP, cisp->current_ch, false);
        (void)cisp_cmd_send_u32(cisp, CISP_OP_CH_BUFFER_RETURN, cisp->current_ch, false);
        /* Bounded drain of in-flight T2H returns before callers free/unmap frame slots */
        for (uint32_t poll = 0u; poll < 50u; ++poll) {
            bool any_inflight = false;
            (void)apple_isp_cisp_service_t2h(cisp);
            for (uint32_t i = 0u; i < cisp->slot_count && i < ISP_CISP_MAX_FRAME_SLOTS; ++i) {
                if (cisp->slots[i].state == ISP_CISP_SLOT_SUBMITTED ||
                    (cisp->slots[i].surf.allocated && cisp->slots[i].surf.submitted)) {
                    any_inflight = true;
                    break;
                }
            }
            if (!any_inflight) {
                break;
            }
            if (cisp->mmio.udelay != NULL) {
                cisp->mmio.udelay(cisp->mmio.ctx, 1000u);
            } else {
                break;
            }
        }
    }

    cisp->streaming = false;
    cisp->stage     = APPLE_ISP_STAGE_STOPPED;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cisp_shutdown(apple_isp_cisp_t *cisp)
{
    apple_isp_status_t st = APPLE_ISP_OK;

    if (cisp == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (cisp->streaming) {
        (void)apple_isp_cisp_stop_streaming(cisp);
    }
    if (!cisp->fw_booted) {
        return APPLE_ISP_OK;
    }

    /* Suspend sequence matching Asahi isp_stop_command_processor */
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_0,
                  ISP_CISP_BOOT_MAGIC_HOST_GO);
    {
        cisp_cmd_empty_t susp;
        susp.opcode = CISP_OPCODE_VAL(CISP_OP_SUSPEND);
        st = cisp_cmd_send(cisp, &susp, (uint32_t)sizeof(susp), 0u, true);
    }
    if (st == APPLE_ISP_OK) {
        bool acked = false;
        for (uint32_t r = 0u; r < cisp->boot_poll_limit; ++r) {
            uint32_t v = cisp_mmio_r32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_0);
            if (v == ISP_CISP_BOOT_MAGIC_FW_READY) {
                acked = true;
                break;
            }
            cisp_udelay(&cisp->mmio, cisp->poll_delay_us);
        }
        if (!acked) {
            st = APPLE_ISP_ERR_TIMEOUT;
        }
    }

    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, cisp->hw->mbox_irq_enable_off, 0u);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_CISP_MBOX, ISP_CISP_GPIO_1,
                  ISP_CISP_BOOT_MAGIC_SHUTDOWN);
    cisp_mmio_w32(&cisp->mmio, APPLE_ISP_BANK_ISP, ISP_CISP_COPROC_CONTROL, 0u);
    (void)apple_isp_cisp_pmgr_power_subdomains(cisp, false);

    cisp_free_surf(cisp, &cisp->extra_surf);
    cisp_collect_gc(cisp);
    cisp->fw_booted = false;
    cisp->stage     = APPLE_ISP_STAGE_STOPPED;
    cisp->last_error = st;
    return st;
}

int32_t apple_isp_cisp_pop_completed_frame(apple_isp_cisp_t *cisp,
                                           uint32_t *seq_out,
                                           uint64_t *ts_us_out,
                                           bool *error_out)
{
    int32_t best = -1;
    uint32_t best_seq = 0xFFFFFFFFu;

    if (cisp == NULL) {
        return -1;
    }
    for (uint32_t i = 0u; i < cisp->slot_count; ++i) {
        if (cisp->slots[i].state == ISP_CISP_SLOT_COMPLETED &&
            cisp->slots[i].seq < best_seq) {
            best_seq = cisp->slots[i].seq;
            best     = (int32_t)i;
        }
    }
    if (best >= 0) {
        cisp_sync_for_cpu(&cisp->dma, cisp->slots[best].surf.virt,
                          (size_t)cisp->slots[best].surf.size);
        if (seq_out != NULL) {
            *seq_out = cisp->slots[best].seq;
        }
        if (ts_us_out != NULL) {
            *ts_us_out = cisp->slots[best].timestamp_us;
        }
        if (error_out != NULL) {
            *error_out = cisp->slots[best].error;
        }
    }
    return best;
}

apple_isp_status_t apple_isp_cisp_requeue_frame(apple_isp_cisp_t *cisp, uint32_t slot_idx)
{
    if (cisp == NULL || slot_idx >= cisp->slot_count || !cisp->slots[slot_idx].surf.allocated) {
        return APPLE_ISP_ERR_ARG;
    }
    cisp->slots[slot_idx].state = ISP_CISP_SLOT_PENDING;
    cisp->slots[slot_idx].error = false;
    return APPLE_ISP_OK;
}
