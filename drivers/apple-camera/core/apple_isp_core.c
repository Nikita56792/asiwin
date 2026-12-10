/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_isp_core.c - Freestanding Multi-SoC Apple Camera ISP Core
 *
 * Zero libc dependencies, zero floating-point operations, bounded timeouts.
 */

#include "apple_isp_core.h"

/* ==========================================================================
 * Freestanding Internal Helpers (Zero libc)
 * ========================================================================== */

static void isp_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static char isp_toupper_ascii(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - ('a' - 'A'));
    }
    return c;
}

static bool isp_str_contains_ci(const char *haystack, const char *needle)
{
    if (haystack == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }
    for (size_t i = 0u; haystack[i] != '\0'; ++i) {
        size_t j = 0u;
        while (needle[j] != '\0' && haystack[i + j] != '\0' &&
               isp_toupper_ascii(haystack[i + j]) == isp_toupper_ascii(needle[j])) {
            j++;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

static uint64_t isp_align_up_u64(uint64_t val, uint64_t align)
{
    uint64_t mask = align - 1ULL;
    if (val > UINT64_MAX - mask) {
        return 0ULL;
    }
    return (val + mask) & ~mask;
}

static bool isp_is_pow2_u32(uint32_t v)
{
    return (v != 0u) && ((v & (v - 1u)) == 0u);
}

static uint8_t isp_clamp_u8(int32_t v)
{
    if (v < 0) {
        return 0u;
    }
    if (v > 255) {
        return 255u;
    }
    return (uint8_t)v;
}

static uint32_t isp_clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static int32_t isp_clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static uint32_t isp_mmio_r32(const apple_isp_mmio_ops_t *ops, uint32_t bank, uint32_t off)
{
    if (ops == NULL || ops->read32 == NULL) {
        return 0u;
    }
    return ops->read32(ops->ctx, bank, off);
}

static void isp_mmio_w32(const apple_isp_mmio_ops_t *ops,
                         uint32_t bank,
                         uint32_t off,
                         uint32_t val)
{
    if (ops != NULL && ops->write32 != NULL) {
        ops->write32(ops->ctx, bank, off, val);
    }
}

static uint64_t isp_mmio_r64(const apple_isp_mmio_ops_t *ops, uint32_t bank, uint32_t off)
{
    if (ops == NULL || ops->read64 == NULL) {
        return 0ULL;
    }
    return ops->read64(ops->ctx, bank, off);
}

static void isp_mmio_w64(const apple_isp_mmio_ops_t *ops,
                         uint32_t bank,
                         uint32_t off,
                         uint64_t val)
{
    if (ops != NULL && ops->write64 != NULL) {
        ops->write64(ops->ctx, bank, off, val);
    }
}

static void isp_mmio_udelay(const apple_isp_mmio_ops_t *ops, uint32_t us)
{
    if (ops != NULL && ops->udelay != NULL) {
        ops->udelay(ops->ctx, us);
    }
}

/* ==========================================================================
 * 1. Multi-SoC Apple ISP Hardware Profile Table
 * ========================================================================== */

static const apple_isp_soc_profile_t g_apple_isp_profiles[] = {
    {
        /* Apple M1 (T8103) — 720p FaceTime HD */
        .soc_id           = APPLE_ISP_SOC_T8103,
        .fw_gen           = APPLE_ISP_GEN_H13,
        .soc_name         = "T8103",
        .marketing_name   = "Apple M1",
        .acpi_hid         = "APC08103",
        .sensor_desc      = "FaceTime HD 720p Camera",
        .isp_base         = 0x22A000000ULL,
        .isp_size         = 0x04000000u,
        .asc_mbox_offset  = 0x00008000u,
        .aux_pmgr_base    = 0x23B700000ULL,
        .aux_pmgr_size    = 0x00018000u,
        .dart_base        = 0x22C4A8000ULL,
        .dart_size        = 0x00004000u,
        .dart_type        = APPLE_ISP_DART_T8020,
        .dart_sid_count   = 16u,
        .dart_default_sid = 0u,
        .isp_irqs         = { 269u, 270u, 271u, 272u },
        .dart_irq         = 274u,
        .pa_bits          = 36u,
        .dram_base        = 0x00800000000ULL, /* 32 GiB */
        .iova_base        = 0x00018000000ULL,
        .iova_size        = 0x00060000000ULL, /* 1.5 GiB IOVA window */
        .max_width        = APPLE_ISP_HD720_WIDTH,
        .max_height       = APPLE_ISP_HD720_HEIGHT,
        .max_fps          = 30u,
        .sensor_mp        = 1u,
        .has_center_stage = false
    },
    {
        /* Apple M2 Air (T8112 / Mac14,2) — Real ADT /arm-io/isp + /arm-io/dart-isp */
        .soc_id           = APPLE_ISP_SOC_T8112,
        .fw_gen           = APPLE_ISP_GEN_H14,
        .soc_name         = "T8112",
        .marketing_name   = "Apple M2",
        .acpi_hid         = "APC08112",
        .sensor_desc      = "FaceTime HD 1080p Camera",
        .isp_base         = 0x22A000000ULL,   /* t8112_mac14_2.json /arm-io/isp reg[0] */
        .isp_size         = 0x04000000u,
        .asc_mbox_offset  = 0x00008000u,
        .aux_pmgr_base    = 0x23B700000ULL,   /* /arm-io/isp reg[1] */
        .aux_pmgr_size    = 0x00018000u,
        .dart_base        = 0x22C4A8000ULL,   /* /arm-io/dart-isp reg[0] */
        .dart_size        = 0x00004000u,
        .dart_type        = APPLE_ISP_DART_T8110,
        .dart_sid_count   = 256u,
        .dart_default_sid = 0u,
        .isp_irqs         = { 269u, 270u, 271u, 272u },
        .dart_irq         = 274u,
        .pa_bits          = 36u,
        .dram_base        = 0x00800000000ULL, /* 32 GiB */
        .iova_base        = 0x00018000000ULL,
        .iova_size        = 0x00060000000ULL,
        .max_width        = APPLE_ISP_FHD1080_WIDTH,
        .max_height       = APPLE_ISP_FHD1080_HEIGHT,
        .max_fps          = 30u,
        .sensor_mp        = 2u,
        .has_center_stage = false
    },
    {
        /* Apple M2 Pro (T6020) — 1080p FaceTime HD */
        .soc_id           = APPLE_ISP_SOC_T6020,
        .fw_gen           = APPLE_ISP_GEN_H14,
        .soc_name         = "T6020",
        .marketing_name   = "Apple M2 Pro",
        .acpi_hid         = "APC06020",
        .sensor_desc      = "FaceTime HD 1080p Camera",
        .isp_base         = 0x38A000000ULL,
        .isp_size         = 0x04000000u,
        .asc_mbox_offset  = 0x00008000u,
        .aux_pmgr_base    = 0x39B700000ULL,
        .aux_pmgr_size    = 0x00018000u,
        .dart_base        = 0x38C4A8000ULL,
        .dart_size        = 0x00004000u,
        .dart_type        = APPLE_ISP_DART_T8110,
        .dart_sid_count   = 256u,
        .dart_default_sid = 0u,
        .isp_irqs         = { 269u, 270u, 271u, 272u },
        .dart_irq         = 274u,
        .pa_bits          = 42u,
        .dram_base        = 0x10000000000ULL, /* 1 TB */
        .iova_base        = 0x00018000000ULL,
        .iova_size        = 0x00060000000ULL,
        .max_width        = APPLE_ISP_FHD1080_WIDTH,
        .max_height       = APPLE_ISP_FHD1080_HEIGHT,
        .max_fps          = 30u,
        .sensor_mp        = 2u,
        .has_center_stage = false
    },
    {
        /* Apple M2 Max (T6021) — 1080p FaceTime HD */
        .soc_id           = APPLE_ISP_SOC_T6021,
        .fw_gen           = APPLE_ISP_GEN_H14,
        .soc_name         = "T6021",
        .marketing_name   = "Apple M2 Max",
        .acpi_hid         = "APC06021",
        .sensor_desc      = "FaceTime HD 1080p Camera",
        .isp_base         = 0x38A000000ULL,
        .isp_size         = 0x04000000u,
        .asc_mbox_offset  = 0x00008000u,
        .aux_pmgr_base    = 0x39B700000ULL,
        .aux_pmgr_size    = 0x00018000u,
        .dart_base        = 0x38C4A8000ULL,
        .dart_size        = 0x00004000u,
        .dart_type        = APPLE_ISP_DART_T8110,
        .dart_sid_count   = 256u,
        .dart_default_sid = 0u,
        .isp_irqs         = { 269u, 270u, 271u, 272u },
        .dart_irq         = 274u,
        .pa_bits          = 42u,
        .dram_base        = 0x10000000000ULL, /* 1 TB */
        .iova_base        = 0x00018000000ULL,
        .iova_size        = 0x00060000000ULL,
        .max_width        = APPLE_ISP_FHD1080_WIDTH,
        .max_height       = APPLE_ISP_FHD1080_HEIGHT,
        .max_fps          = 30u,
        .sensor_mp        = 2u,
        .has_center_stage = false
    },
    {
        /* Apple M4 (T8132 / Donan) — 12MP Center Stage */
        .soc_id           = APPLE_ISP_SOC_T8132,
        .fw_gen           = APPLE_ISP_GEN_H16,
        .soc_name         = "T8132",
        .marketing_name   = "Apple M4",
        .acpi_hid         = "APC08132",
        .sensor_desc      = "12MP Center Stage Camera",
        .isp_base         = 0x48C000000ULL,   /* Mac16,13 T8132 live isp@8C000000 reg[0] */
        .isp_size         = 0x03FF0000u,
        .asc_mbox_offset  = 0x00008000u,
        .aux_pmgr_base    = 0x380700000ULL,
        .aux_pmgr_size    = 0x00018000u,
        .dart_base        = 0x48E8C0000ULL,   /* Mac16,13 T8132 live dart-isp@8E8C0000 reg[0] */
        .dart_size        = 0x0000C000u,
        .dart_type        = APPLE_ISP_DART_T8110,
        .dart_sid_count   = 256u,
        .dart_default_sid = 0u,
        .isp_irqs         = { 369u, 370u, 371u, 372u }, /* Mac16,13 ADT /arm-io/isp interrupts */
        .dart_irq         = 387u,                       /* Mac16,13 ADT /arm-io/dart-isp irq */
        .pa_bits          = 42u,
        .dram_base        = 0x10000000000ULL, /* 1 TB */
        .iova_base        = 0x10000000000ULL, /* Mac16,13 ADT dart-isp vm-base (41-bit) */
        .iova_size        = 0x000E0000000ULL, /* Mac16,13 ADT dart-isp vm-size (3.5 GiB) */
        .max_width        = APPLE_ISP_MP12_WIDTH,
        .max_height       = APPLE_ISP_MP12_HEIGHT,
        .max_fps          = 30u,
        .sensor_mp        = 12u,
        .has_center_stage = true
    },
    {
        /* Apple M4 Pro (T6040) — 12MP Center Stage */
        .soc_id           = APPLE_ISP_SOC_T6040,
        .fw_gen           = APPLE_ISP_GEN_H16,
        .soc_name         = "T6040",
        .marketing_name   = "Apple M4 Pro",
        .acpi_hid         = "APC06040",
        .sensor_desc      = "12MP Center Stage Camera",
        .isp_base         = 0x580000000ULL,
        .isp_size         = 0x03FF0000u,
        .asc_mbox_offset  = 0x00008000u,
        .aux_pmgr_base    = 0x502280000ULL,
        .aux_pmgr_size    = 0x0000402Cu,
        .dart_base        = 0x5828C0000ULL,
        .dart_size        = 0x0000C000u,
        .dart_type        = APPLE_ISP_DART_T8110,
        .dart_sid_count   = 256u,
        .dart_default_sid = 0u,
        .isp_irqs         = { 646u, 647u, 648u, 649u },
        .dart_irq         = 664u,
        .pa_bits          = 42u,
        .dram_base        = 0x10000000000ULL, /* 1 TB */
        .iova_base        = 0x00018000000ULL,
        .iova_size        = 0x00060000000ULL,
        .max_width        = APPLE_ISP_MP12_WIDTH,
        .max_height       = APPLE_ISP_MP12_HEIGHT,
        .max_fps          = 30u,
        .sensor_mp        = 12u,
        .has_center_stage = true
    },
    {
        /* Apple M4 Max (T6041 / Mac16,5) — Real IODT isp0@80000000 + dart-isp0@828C0000 */
        .soc_id           = APPLE_ISP_SOC_T6041,
        .fw_gen           = APPLE_ISP_GEN_H16,
        .soc_name         = "T6041",
        .marketing_name   = "Apple M4 Max",
        .acpi_hid         = "APC06041",
        .sensor_desc      = "12MP Center Stage Camera",
        .isp_base         = 0x580000000ULL,   /* t6041_mac16_5.json isp0@80000000 reg[0] */
        .isp_size         = 0x03FF0000u,
        .asc_mbox_offset  = 0x00008000u,
        .aux_pmgr_base    = 0x502280000ULL,   /* isp0 reg[1] */
        .aux_pmgr_size    = 0x0000402Cu,
        .dart_base        = 0x5828C0000ULL,   /* dart-isp0@828C0000 reg[0] */
        .dart_size        = 0x0000C000u,
        .dart_type        = APPLE_ISP_DART_T8110,
        .dart_sid_count   = 256u,
        .dart_default_sid = 0u,
        .isp_irqs         = { 646u, 647u, 648u, 649u },
        .dart_irq         = 664u,
        .pa_bits          = 42u,
        .dram_base        = 0x10000000000ULL, /* 1 TB */
        .iova_base        = 0x00018000000ULL,
        .iova_size        = 0x00060000000ULL,
        .max_width        = APPLE_ISP_MP12_WIDTH,
        .max_height       = APPLE_ISP_MP12_HEIGHT,
        .max_fps          = 30u,
        .sensor_mp        = 12u,
        .has_center_stage = true
    }
};

size_t apple_isp_profile_count(void)
{
    return sizeof(g_apple_isp_profiles) / sizeof(g_apple_isp_profiles[0]);
}

const apple_isp_soc_profile_t *apple_isp_profile_at(size_t index)
{
    if (index >= apple_isp_profile_count()) {
        return NULL;
    }
    return &g_apple_isp_profiles[index];
}

const apple_isp_soc_profile_t *apple_isp_find_profile_by_chip_id(uint32_t chip_id)
{
    size_t count = apple_isp_profile_count();
    for (size_t i = 0u; i < count; ++i) {
        if ((uint32_t)g_apple_isp_profiles[i].soc_id == chip_id) {
            return &g_apple_isp_profiles[i];
        }
    }
    return NULL;
}

const apple_isp_soc_profile_t *apple_isp_find_profile_by_hid(const char *hid)
{
    size_t count = apple_isp_profile_count();
    if (hid == NULL) {
        return NULL;
    }
    for (size_t i = 0u; i < count; ++i) {
        if (isp_str_contains_ci(hid, g_apple_isp_profiles[i].acpi_hid)) {
            return &g_apple_isp_profiles[i];
        }
    }
    /* Generic ACPI\APPL000B defaults to T8112 until refined by MMIO base */
    if (isp_str_contains_ci(hid, "APPL000B")) {
        return apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    }
    return NULL;
}

const apple_isp_soc_profile_t *apple_isp_find_profile_by_base(uint64_t isp_base,
                                                              uint64_t dart_base,
                                                              uint32_t dart_size)
{
    if (isp_base == 0x580000000ULL || dart_base == 0x5828C0000ULL) {
        return apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6041);
    }
    if (isp_base == 0x48C000000ULL || dart_base == 0x48E8C0000ULL ||
        isp_base == 0x480000000ULL || dart_base == 0x4828C0000ULL) {
        return apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8132);
    }
    if (isp_base == 0x38A000000ULL || dart_base == 0x38C4A8000ULL) {
        return apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6020);
    }
    if (isp_base == 0x22A000000ULL || dart_base == 0x22C4A8000ULL) {
        /* Both T8103 and T8112 share 0x22A000000; default to T8112 unless caller knows T8103 */
        (void)dart_size;
        return apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    }
    return NULL;
}

bool apple_isp_profile_supports_mode(const apple_isp_soc_profile_t *prof,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t fps)
{
    bool res_ok = false;

    if (prof == NULL || fps == 0u || fps > prof->max_fps) {
        return false;
    }
    if (width == APPLE_ISP_HD720_WIDTH && height == APPLE_ISP_HD720_HEIGHT) {
        res_ok = true;
    } else if (width == APPLE_ISP_FHD1080_WIDTH && height == APPLE_ISP_FHD1080_HEIGHT) {
        res_ok = true;
    } else if (width == APPLE_ISP_QHD1440_WIDTH && height == APPLE_ISP_QHD1440_HEIGHT) {
        res_ok = true;
    } else if (width == APPLE_ISP_MP12_WIDTH && height == APPLE_ISP_MP12_HEIGHT) {
        res_ok = true;
    }
    if (!res_ok) {
        return false;
    }
    return (width <= prof->max_width) && (height <= prof->max_height);
}

/* ==========================================================================
 * 2. DART-ISP 16 KiB Stream DMA Allocator & 64-bit IOVA Mapper
 * ========================================================================== */

static bool isp_is_valid_dart_bar_size(uint64_t len)
{
    return (len >= (uint64_t)APPLE_DART_BAR_MIN_SIZE) &&
           (len <= (uint64_t)APPLE_DART_BAR_MAX_SIZE) &&
           ((len & ((uint64_t)APPLE_ISP_PAGE_SIZE - 1ULL)) == 0ULL);
}

static bool isp_is_known_non_dart_base(uint64_t pa)
{
    size_t count = apple_isp_profile_count();
    for (size_t i = 0u; i < count; ++i) {
        if (pa == g_apple_isp_profiles[i].isp_base ||
            pa == g_apple_isp_profiles[i].aux_pmgr_base) {
            return true;
        }
    }
    return false;
}

bool apple_isp_dart_validate_signature(apple_isp_dart_type_t expected_type,
                                       uint32_t params1,
                                       uint32_t params2,
                                       uint32_t params3,
                                       uint32_t params4)
{
    uint32_t page_shift;

    if (params1 == 0u || params1 == 0xFFFFFFFFu || params2 == 0xFFFFFFFFu) {
        return false;
    }

    page_shift = (params1 & APPLE_DART_PARAMS1_PAGE_SHIFT_MASK) >>
                 APPLE_DART_PARAMS1_PAGE_SHIFT_POS;
    if (page_shift != APPLE_DART_PARAMS1_16K_PAGE_SHIFT) {
        return false;
    }

    if (expected_type == APPLE_ISP_DART_T8020) {
        /* Real Apple DART PARAMS2 populates upper hardware capability fields (ways/ports/ASCs). */
        return true;
    }

    /* T8110 (M2 / M2 Pro/Max / M4 / M4 Max): verify PARAMS3 & PARAMS4 */
    if (params3 == 0u || params3 == 0xFFFFFFFFu ||
        params4 == 0u || params4 == 0xFFFFFFFFu) {
        return false;
    }
    {
        uint32_t pa_width = (params3 >> APPLE_DART_T8110_PARAMS3_PA_SHIFT) &
                            APPLE_DART_T8110_PARAMS3_PA_MASK;
        uint32_t va_width = (params3 >> APPLE_DART_T8110_PARAMS3_VA_SHIFT) &
                            APPLE_DART_T8110_PARAMS3_VA_MASK;
        uint32_t ver_maj  = (params3 >> APPLE_DART_T8110_PARAMS3_MAJ_SHIFT) &
                            APPLE_DART_T8110_PARAMS3_MAJ_MASK;
        uint32_t num_sids = params4 & APPLE_DART_T8110_PARAMS4_SIDS_MASK;

        if (pa_width < 32u || pa_width > 48u ||
            va_width < 32u || va_width > 48u ||
            ver_maj < 1u || ver_maj > 15u ||
            num_sids < 1u || num_sids > 256u) {
            return false;
        }
    }
    return true;
}

static bool isp_probe_bar_is_dart(const apple_isp_soc_profile_t *prof,
                                  const apple_isp_mmio_desc_t   *bar,
                                  uint32_t                       bar_idx,
                                  apple_isp_bar_probe32_fn       probe32,
                                  void                          *probe_ctx)
{
    uint32_t p1;
    uint32_t p2;
    uint32_t p3;
    uint32_t p4;
    apple_isp_dart_type_t expected_type =
        (prof != NULL) ? prof->dart_type : APPLE_ISP_DART_T8110;

    if (bar == NULL || probe32 == NULL || !isp_is_valid_dart_bar_size(bar->length)) {
        return false;
    }
    if (isp_is_known_non_dart_base(bar->phys_base)) {
        return false;
    }

    p1 = probe32(probe_ctx, bar_idx, APPLE_DART_PARAMS1);
    p2 = probe32(probe_ctx, bar_idx, APPLE_DART_PARAMS2);
    p3 = probe32(probe_ctx, bar_idx, APPLE_DART_T8110_PARAMS3);
    p4 = probe32(probe_ctx, bar_idx, APPLE_DART_T8110_PARAMS4);

    if (apple_isp_dart_validate_signature(expected_type, p1, p2, p3, p4)) {
        return true;
    }
    /* When profile came from generic HID, also allow T8110 if T8020 expected or vice versa */
    if (prof == NULL &&
        apple_isp_dart_validate_signature(APPLE_ISP_DART_T8020, p1, p2, p3, p4)) {
        return true;
    }
    return false;
}

apple_isp_status_t apple_isp_find_dart_bar(const apple_isp_soc_profile_t *prof,
                                           const apple_isp_mmio_desc_t   *bars,
                                           uint32_t                       bar_count,
                                           apple_isp_bar_probe32_fn       probe32,
                                           void                          *probe_ctx,
                                           uint32_t                      *out_bar_idx)
{
    size_t prof_count = apple_isp_profile_count();

    if (bars == NULL || bar_count < 2u || out_bar_idx == NULL) {
        return APPLE_ISP_ERR_NO_HW;
    }

    /* Pass 1: Explicit match against active SoC profile's known dart-isp PA & size */
    if (prof != NULL) {
        for (uint32_t i = 1u; i < bar_count; ++i) {
            if (bars[i].phys_base == prof->dart_base &&
                isp_is_valid_dart_bar_size(bars[i].length) &&
                bars[i].length >= (uint64_t)prof->dart_size) {
                *out_bar_idx = i;
                return APPLE_ISP_OK;
            }
        }
    }

    /* Pass 2: Explicit match against any known Apple Silicon dart-isp PA & size
     * (e.g. M2 0x22C4A8000/0x4000 at BAR4, M2 Pro/Max 0x38C4A8000, M4 0x48E8C0000, M4 Max 0x5828C0000) */
    for (uint32_t i = 1u; i < bar_count; ++i) {
        if (!isp_is_valid_dart_bar_size(bars[i].length)) {
            continue;
        }
        for (size_t p = 0u; p < prof_count; ++p) {
            if (bars[i].phys_base == g_apple_isp_profiles[p].dart_base &&
                bars[i].length >= (uint64_t)g_apple_isp_profiles[p].dart_size) {
                *out_bar_idx = i;
                return APPLE_ISP_OK;
            }
        }
    }

    /* Pass 3: Read-only DART register signature probe on 16K..64K candidate BARs.
     * Prefer BAR index 4 when 5+ BARs are present (standard M2 ACPI _CRS layout),
     * then inspect remaining candidate BARs. Never blindly fall back to bar_count - 1! */
    if (probe32 != NULL) {
        if (bar_count >= 5u &&
            isp_probe_bar_is_dart(prof, &bars[4], 4u, probe32, probe_ctx)) {
            *out_bar_idx = 4u;
            return APPLE_ISP_OK;
        }
        for (uint32_t i = 1u; i < bar_count; ++i) {
            if (bar_count >= 5u && i == 4u) {
                continue;
            }
            if (isp_probe_bar_is_dart(prof, &bars[i], i, probe32, probe_ctx)) {
                *out_bar_idx = i;
                return APPLE_ISP_OK;
            }
        }
    }

    /* Refuse to guess: no validated dart-isp BAR found */
    return APPLE_ISP_ERR_NO_HW;
}

uint64_t apple_isp_dart_encode_pte(apple_isp_dart_type_t type,
                                   uint64_t pa,
                                   uint32_t prot)
{
    uint64_t aligned_pa = pa & ~APPLE_ISP_PAGE_MASK;

    if (type == APPLE_ISP_DART_T8020) {
        /* T8020 (DART1): bits [1:0]=VALID|SP_DIS, PA in [39:14] (ext [43:40]), NO_WRITE=7, NO_READ=8 */
        uint64_t pte = APPLE_DART_PTE_VALID | (aligned_pa & 0x00000FFFFFFFC000ULL);
        if ((prot & APPLE_DART_PROT_READ) == 0u) {
            pte |= APPLE_DART_T8020_PTE_NO_READ;
        }
        if ((prot & APPLE_DART_PROT_WRITE) == 0u) {
            pte |= APPLE_DART_T8020_PTE_NO_WRITE;
        }
        return pte;
    }

    /* Real Apple DART2 (T8110 / T8112 / T6020 / T8132 / T6041):
     *   bit  0       = VALID (1)
     *   bit  1       = NO_CACHE (0 = coherent/cacheable)
     *   bit  2       = NO_WRITE
     *   bit  3       = NO_READ
     *   bits [39:10] = PA[43:14] = (PA >> 4) & GENMASK_ULL(39, 10)
     *   bits [51:40] = 0xFFF (subpage end = full 16 KiB page)
     *   bits [63:52] = 0x000 (subpage start = 0)
     */
    {
        uint64_t pte = APPLE_DART_T8110_PTE_VALID |
                       ((aligned_pa >> APPLE_DART_T8110_PTE_PADDR_SHIFT) &
                        APPLE_DART_T8110_PTE_PADDR_MASK) |
                       APPLE_DART_T8110_SUBPAGE_END_FULL;
        if ((prot & APPLE_DART_PROT_READ) == 0u) {
            pte |= APPLE_DART_T8110_PTE_NO_READ;
        }
        if ((prot & APPLE_DART_PROT_WRITE) == 0u) {
            pte |= APPLE_DART_T8110_PTE_NO_WRITE;
        }
        return pte;
    }
}

uint64_t apple_isp_dart_decode_pte(apple_isp_dart_type_t type, uint64_t pte)
{
    if (type == APPLE_ISP_DART_T8020) {
        if ((pte & APPLE_DART_PTE_VALID) != APPLE_DART_PTE_VALID) {
            return 0ULL;
        }
        return pte & 0x00000FFFFFFFC000ULL;
    }
    if ((pte & APPLE_DART_T8110_PTE_VALID) == 0ULL) {
        return 0ULL;
    }
    return (pte & APPLE_DART_T8110_PTE_PADDR_MASK) << APPLE_DART_T8110_PTE_PADDR_SHIFT;
}

uint32_t apple_isp_dart_encode_ttbr(apple_isp_dart_type_t type, uint64_t l1_pa)
{
    if ((l1_pa & APPLE_ISP_PAGE_MASK) != 0ULL) {
        return 0u;
    }
    if (type == APPLE_ISP_DART_T8020) {
        if (l1_pa >= (1ULL << 43u)) {
            return 0u;
        }
        return APPLE_DART_T8020_TTBR_VALID | (uint32_t)((l1_pa >> 12u) & 0x7FFFFFFFULL);
    }
    /* T8110: bits [29:2] hold PA >> 14 (strictly 42-bit PA < 4 TB), bit 0 = VALID */
    if (l1_pa >= APPLE_DART_T8110_TTBR_MAX_PA) {
        return 0u;
    }
    return APPLE_DART_T8110_TTBR_VALID |
           (uint32_t)(((l1_pa >> APPLE_ISP_PAGE_SHIFT) & 0x0FFFFFFFULL) << APPLE_DART_T8110_TTBR_ADDR_SHIFT);
}

static uint64_t isp_dart_encode_table_pte(apple_isp_dart_type_t type, uint64_t next_tbl_pa)
{
    if (next_tbl_pa == 0ULL || (next_tbl_pa & APPLE_ISP_PAGE_MASK) != 0ULL ||
        next_tbl_pa >= (1ULL << APPLE_ISP_DART_MAX_PA_BITS)) {
        return 0ULL;
    }
    if (type == APPLE_ISP_DART_T8110) {
        return ((next_tbl_pa >> APPLE_DART_T8110_PTE_PADDR_SHIFT) &
                APPLE_DART_T8110_PTE_PADDR_MASK) |
               APPLE_DART_T8110_PTE_VALID;
    }
    return (next_tbl_pa & 0x00000FFFFFFFC000ULL) | 1ULL;
}

static uint64_t isp_dart_decode_table_pte(apple_isp_dart_type_t type, uint64_t entry)
{
    if ((entry & 1ULL) == 0ULL) {
        return 0ULL;
    }
    if (type == APPLE_ISP_DART_T8110) {
        return (entry & APPLE_DART_T8110_PTE_PADDR_MASK) << APPLE_DART_T8110_PTE_PADDR_SHIFT;
    }
    return entry & 0x00000FFFFFFFC000ULL;
}

static bool isp_dart_paged_iova_to_indices(const apple_isp_dart_t *dart,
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
    l0_idx = (uint32_t)((iova >> APPLE_DART_L0_SHIFT) & APPLE_DART_INDEX_MASK);
    l1_idx = (uint32_t)((iova >> APPLE_DART_L1_SHIFT) & APPLE_DART_INDEX_MASK);
    l2_idx = (uint32_t)((iova >> APPLE_DART_L2_SHIFT) & APPLE_DART_INDEX_MASK);
    if (dart->four_level) {
        if (l0_idx != dart->l0_index) {
            return false;
        }
    } else if ((iova >> APPLE_DART_L0_SHIFT) != 0ULL) {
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

static void isp_dart_paged_maybe_reclaim_l1(apple_isp_dart_t *dart, uint32_t l1_idx)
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
    l2_va = dart->l2_tables + ((size_t)slot * APPLE_DART_ENTRIES_PER_TABLE);
    for (uint32_t i = 0u; i < APPLE_DART_ENTRIES_PER_TABLE; ++i) {
        if ((l2_va[i] & 1ULL) != 0ULL) {
            return;
        }
    }
    dart->l1_table[l1_idx] = 0ULL;
}

static void isp_dart_paged_clear_pages(apple_isp_dart_t *dart, uint64_t iova, uint32_t page_count)
{
    uint32_t prev_l1 = UINT32_MAX;

    for (uint32_t p = 0u; p < page_count; ++p) {
        uint64_t cur = iova + ((uint64_t)p << APPLE_ISP_PAGE_SHIFT);
        uint32_t l0_idx = 0u, l1_idx = 0u, l2_idx = 0u, slot = 0u;
        uint64_t *l2_va;
        if (!isp_dart_paged_iova_to_indices(dart, cur, &l0_idx, &l1_idx, &l2_idx, &slot)) {
            continue;
        }
        (void)l0_idx;
        if (prev_l1 != UINT32_MAX && l1_idx != prev_l1) {
            isp_dart_paged_maybe_reclaim_l1(dart, prev_l1);
        }
        l2_va = dart->l2_tables + ((size_t)slot * APPLE_DART_ENTRIES_PER_TABLE);
        l2_va[l2_idx] = 0ULL;
        prev_l1 = l1_idx;
    }
    if (prev_l1 != UINT32_MAX) {
        isp_dart_paged_maybe_reclaim_l1(dart, prev_l1);
    }
}

static apple_isp_status_t isp_dart_paged_write_page(apple_isp_dart_t *dart,
                                                    uint64_t iova,
                                                    uint64_t pa,
                                                    uint32_t prot)
{
    uint32_t l0_idx = 0u, l1_idx = 0u, l2_idx = 0u, slot = 0u;
    uint64_t *l2_va;
    uint64_t l2_pa;

    if (!isp_dart_paged_iova_to_indices(dart, iova, &l0_idx, &l1_idx, &l2_idx, &slot)) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    (void)l0_idx;
    l2_va = dart->l2_tables + ((size_t)slot * APPLE_DART_ENTRIES_PER_TABLE);
    l2_pa = dart->l2_tables_pa + ((uint64_t)slot * (uint64_t)APPLE_ISP_PAGE_SIZE);
    if ((dart->l1_table[l1_idx] & 1ULL) == 0ULL) {
        dart->l1_table[l1_idx] = isp_dart_encode_table_pte(dart->type, l2_pa);
    }
    l2_va[l2_idx] = apple_isp_dart_encode_pte(dart->type, pa, prot);
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_dart_init(apple_isp_dart_t *dart,
                                       const apple_isp_soc_profile_t *prof,
                                       const apple_isp_mmio_ops_t *mmio,
                                       uint64_t *pte_table,
                                       size_t pte_count,
                                       uint64_t l1_table_pa)
{
    bool four_level;

    if (dart == NULL || prof == NULL || mmio == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (prof->iova_size < APPLE_ISP_PAGE_SIZE ||
        (prof->iova_base & APPLE_ISP_PAGE_MASK) != 0ULL ||
        (prof->iova_size & APPLE_ISP_PAGE_MASK) != 0ULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (prof->iova_base > UINT64_MAX - prof->iova_size) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (l1_table_pa != 0ULL && (l1_table_pa & APPLE_ISP_PAGE_MASK) != 0ULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (prof->dart_type == APPLE_ISP_DART_T8110 &&
        l1_table_pa >= APPLE_DART_T8110_TTBR_MAX_PA) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    four_level = (prof->dart_type == APPLE_ISP_DART_T8110 &&
                  prof->iova_base >= APPLE_DART_L1_SPAN_BYTES);
    if (four_level) {
        /*
         * Single-DART 3-level mode (T8132 41-bit IOVA): must have a real L0->L1->L2
         * backing buffer (>= 3 x 16 KiB tables = 6144 entries), valid 42-bit TTBR
         * root PA, and IOVA aperture strictly < (1ULL << 41).
         */
        if (prof->iova_base >= APPLE_ISP_DART_T8132_MAX_IOVA ||
            prof->iova_size > (APPLE_ISP_DART_T8132_MAX_IOVA - prof->iova_base)) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        if (pte_table == NULL || l1_table_pa == 0ULL) {
            return APPLE_ISP_ERR_ARG;
        }
        if (pte_count < APPLE_DART_MIN_3LEVEL_ENTRIES) {
            return APPLE_ISP_ERR_NOMEM;
        }
    }

    isp_memzero(dart, sizeof(*dart));
    dart->mmio       = *mmio;
    dart->type       = prof->dart_type;
    dart->sid_count  = prof->dart_sid_count;
    dart->active_sid = prof->dart_default_sid;
    dart->pa_bits    = prof->pa_bits;
    dart->iova_base  = prof->iova_base;
    dart->iova_limit = prof->iova_base + prof->iova_size;
    dart->pte_table  = pte_table;
    dart->pte_count  = pte_count;

    if (four_level) {
        size_t total_tables = pte_count / APPLE_DART_ENTRIES_PER_TABLE;
        uint64_t total_bytes = (uint64_t)total_tables * (uint64_t)APPLE_ISP_PAGE_SIZE;
        uint32_t l0_idx = (uint32_t)((prof->iova_base >> APPLE_DART_L0_SHIFT) & APPLE_DART_INDEX_MASK);
        uint32_t l1_base = (uint32_t)((prof->iova_base >> APPLE_DART_L1_SHIFT) & APPLE_DART_INDEX_MASK);
        uint32_t l2_avail = (uint32_t)(total_tables - 2u);
        uint32_t max_l2_in_l0 = APPLE_DART_ENTRIES_PER_TABLE - l1_base;
        uint64_t l1_win_base = prof->iova_base & ~(APPLE_DART_L2_SPAN_BYTES - 1ULL);
        uint64_t table_end;

        if (l1_table_pa > (UINT64_MAX - total_bytes) ||
            (l1_table_pa + total_bytes - 1ULL) >= (1ULL << APPLE_ISP_DART_MAX_PA_BITS)) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        if (l2_avail > max_l2_in_l0) {
            l2_avail = max_l2_in_l0;
        }
        isp_memzero(pte_table, total_tables * APPLE_DART_ENTRIES_PER_TABLE * sizeof(uint64_t));

        dart->four_level     = true;
        dart->paged_mode     = true;
        dart->l0_index       = l0_idx;
        dart->l1_base_index  = l1_base;
        dart->l2_table_count = l2_avail;
        dart->l0_table       = pte_table;
        dart->l0_table_pa    = l1_table_pa;
        dart->l1_table       = pte_table + APPLE_DART_ENTRIES_PER_TABLE;
        dart->l1_table_pa    = l1_table_pa + (uint64_t)APPLE_ISP_PAGE_SIZE;
        dart->l2_tables      = pte_table + (2u * APPLE_DART_ENTRIES_PER_TABLE);
        dart->l2_tables_pa   = l1_table_pa + (2ULL * (uint64_t)APPLE_ISP_PAGE_SIZE);

        dart->l0_table[l0_idx] = isp_dart_encode_table_pte(dart->type, dart->l1_table_pa);

        table_end = l1_win_base + ((uint64_t)l2_avail * APPLE_DART_L2_SPAN_BYTES);
        if (table_end < dart->iova_limit) {
            dart->iova_limit = table_end;
        }
    } else if (pte_table != NULL &&
               pte_count >= APPLE_DART_MIN_2LEVEL_ENTRIES &&
               l1_table_pa != 0ULL) {
        size_t total_tables = pte_count / APPLE_DART_ENTRIES_PER_TABLE;
        uint64_t total_bytes = (uint64_t)total_tables * (uint64_t)APPLE_ISP_PAGE_SIZE;
        uint32_t l1_base = (uint32_t)((prof->iova_base >> APPLE_DART_L1_SHIFT) & APPLE_DART_INDEX_MASK);
        uint32_t l2_avail = (uint32_t)(total_tables - 1u);
        uint32_t max_l2_in_l1 = APPLE_DART_ENTRIES_PER_TABLE - l1_base;
        uint64_t l1_win_base = prof->iova_base & ~(APPLE_DART_L2_SPAN_BYTES - 1ULL);
        uint64_t table_end;

        if (l1_table_pa > (UINT64_MAX - total_bytes) ||
            (l1_table_pa + total_bytes - 1ULL) >= (1ULL << APPLE_ISP_DART_MAX_PA_BITS)) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        if (l2_avail > max_l2_in_l1) {
            l2_avail = max_l2_in_l1;
        }
        isp_memzero(pte_table, total_tables * APPLE_DART_ENTRIES_PER_TABLE * sizeof(uint64_t));

        dart->four_level     = false;
        dart->paged_mode     = true;
        dart->l1_base_index  = l1_base;
        dart->l2_table_count = l2_avail;
        dart->l1_table       = pte_table;
        dart->l1_table_pa    = l1_table_pa;
        dart->l2_tables      = pte_table + APPLE_DART_ENTRIES_PER_TABLE;
        dart->l2_tables_pa   = l1_table_pa + (uint64_t)APPLE_ISP_PAGE_SIZE;

        table_end = l1_win_base + ((uint64_t)l2_avail * APPLE_DART_L2_SPAN_BYTES);
        if (table_end < dart->iova_limit) {
            dart->iova_limit = table_end;
        }
    } else {
        dart->l1_table_pa = l1_table_pa;
        if (pte_table != NULL && pte_count > 0u) {
            isp_memzero(pte_table, pte_count * sizeof(uint64_t));
        }
    }
    if (dart->iova_limit <= dart->iova_base) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    dart->initialized = true;

    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_dart_flush_tlb(apple_isp_dart_t *dart, uint32_t sid)
{
    if (dart == NULL || !dart->initialized) {
        return APPLE_ISP_ERR_STATE;
    }
    if (sid >= dart->sid_count) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    if (dart->type == APPLE_ISP_DART_T8020) {
        uint32_t mask = (sid < 32u) ? (1u << sid) : 0xFFFFFFFFu;
        isp_mmio_w32(&dart->mmio, APPLE_ISP_BANK_DART, APPLE_DART_T8020_TLB_SIDMASK, mask);
        isp_mmio_w32(&dart->mmio, APPLE_ISP_BANK_DART, APPLE_DART_T8020_TLB_OP,
                     APPLE_DART_T8020_TLB_OP_FLUSH);
        for (uint32_t poll = 0u; poll < APPLE_ISP_DART_TLB_MAX_POLLS; ++poll) {
            uint32_t op = isp_mmio_r32(&dart->mmio, APPLE_ISP_BANK_DART, APPLE_DART_T8020_TLB_OP);
            if ((op & APPLE_DART_T8020_TLB_OP_BUSY) == 0u) {
                dart->tlb_flushes++;
                return APPLE_ISP_OK;
            }
            isp_mmio_udelay(&dart->mmio, 1u);
        }
        return APPLE_ISP_ERR_TIMEOUT;
    }

    {
        uint32_t cmd = APPLE_DART_T8110_TLB_OP_FLUSH_SID | (sid & APPLE_DART_T8110_TLB_SID_MASK);
        isp_mmio_w32(&dart->mmio, APPLE_ISP_BANK_DART, APPLE_DART_T8110_TLB_OP, cmd);
    }
    for (uint32_t poll = 0u; poll < APPLE_ISP_DART_TLB_MAX_POLLS; ++poll) {
        uint32_t op = isp_mmio_r32(&dart->mmio, APPLE_ISP_BANK_DART, APPLE_DART_T8110_TLB_OP);
        if ((op & APPLE_DART_T8110_TLB_OP_BUSY) == 0u) {
            dart->tlb_flushes++;
            return APPLE_ISP_OK;
        }
        isp_mmio_udelay(&dart->mmio, 1u);
    }
    return APPLE_ISP_ERR_TIMEOUT;
}

apple_isp_status_t apple_isp_dart_enable_stream(apple_isp_dart_t *dart, uint32_t sid)
{
    uint64_t root_pa;
    uint32_t ttbr_val;

    if (dart == NULL || !dart->initialized) {
        return APPLE_ISP_ERR_STATE;
    }
    if (sid >= dart->sid_count) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (dart->four_level && (!dart->paged_mode || dart->l0_table == NULL || dart->l0_table_pa == 0ULL)) {
        return APPLE_ISP_ERR_STATE;
    }

    root_pa  = dart->four_level ? dart->l0_table_pa : dart->l1_table_pa;
    ttbr_val = apple_isp_dart_encode_ttbr(dart->type, root_pa);
    if (ttbr_val == 0u) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    if (dart->type == APPLE_ISP_DART_T8020) {
        uint32_t ttbr_off = APPLE_DART_T8020_TTBR_BASE + (sid * APPLE_DART_T8020_TTBR_STRIDE);
        uint32_t tcr_off  = APPLE_DART_T8020_TCR_BASE + (sid * 4u);
        isp_mmio_w32(&dart->mmio, APPLE_ISP_BANK_DART, ttbr_off, ttbr_val);
        isp_mmio_w32(&dart->mmio, APPLE_ISP_BANK_DART, tcr_off, APPLE_DART_T8020_TCR_TRANSLATE_EN);
    } else {
        uint32_t protect = isp_mmio_r32(&dart->mmio, APPLE_ISP_BANK_DART, APPLE_DART_T8110_PROTECT);
        uint32_t en_off  = APPLE_DART_T8110_ENABLE_STREAMS + ((sid >> 5u) * 4u);
        isp_mmio_w32(&dart->mmio, APPLE_ISP_BANK_DART, en_off, 1u << (sid & 31u));
        /* Respect iBoot DART_T8110_PROTECT_TTBR_TCR lock bit if set */
        if ((protect & APPLE_DART_T8110_PROTECT_TTBR_TCR) == 0u) {
            uint32_t ttbr_off = APPLE_DART_T8110_TTBR_BASE + (sid * 4u);
            uint32_t tcr_off  = APPLE_DART_T8110_TCR_BASE + (sid * 4u);
            uint32_t tcr_val  = APPLE_DART_T8110_TCR_TRANSLATE_EN |
                                (dart->four_level ? APPLE_DART_T8110_TCR_FOUR_LEVEL : 0u);
            isp_mmio_w32(&dart->mmio, APPLE_ISP_BANK_DART, ttbr_off, ttbr_val);
            isp_mmio_w32(&dart->mmio, APPLE_ISP_BANK_DART, tcr_off, tcr_val);
        }
    }

    dart->active_sid = sid;
    dart->stream_enabled = true;
    return apple_isp_dart_flush_tlb(dart, sid);
}

static bool dart_range_overlaps(const apple_isp_dart_t *dart, uint64_t start, uint64_t size)
{
    uint64_t end = start + size;
    for (uint32_t i = 0u; i < APPLE_ISP_DART_MAX_MAPPINGS; ++i) {
        const apple_isp_dart_mapping_t *m = &dart->mappings[i];
        if (!m->in_use) {
            continue;
        }
        if (start < (m->iova + m->size) && end > m->iova) {
            return true;
        }
    }
    return false;
}

static apple_isp_status_t dart_alloc_iova(const apple_isp_dart_t *dart,
                                          uint64_t aligned_size,
                                          uint64_t *iova_out)
{
    uint64_t candidate = dart->iova_base;
    uint64_t max_window = dart->iova_limit;

    if (!dart->paged_mode && dart->pte_table != NULL && dart->pte_count > 0u) {
        uint64_t pte_window_bytes = (uint64_t)dart->pte_count << APPLE_ISP_PAGE_SHIFT;
        if (dart->iova_base <= UINT64_MAX - pte_window_bytes) {
            uint64_t pte_limit = dart->iova_base + pte_window_bytes;
            if (pte_limit < max_window) {
                max_window = pte_limit;
            }
        }
    }

    if (aligned_size == 0ULL || aligned_size > (max_window - dart->iova_base)) {
        return APPLE_ISP_ERR_NOMEM;
    }

    /* Bounded first-fit search over existing mapping endpoints */
    for (uint32_t attempt = 0u; attempt <= APPLE_ISP_DART_MAX_MAPPINGS; ++attempt) {
        if (candidate > max_window - aligned_size) {
            return APPLE_ISP_ERR_NOMEM;
        }
        if (!dart_range_overlaps(dart, candidate, aligned_size)) {
            *iova_out = candidate;
            return APPLE_ISP_OK;
        }
        /* Advance candidate past the overlapping mapping */
        {
            uint64_t next_cand = candidate;
            for (uint32_t i = 0u; i < APPLE_ISP_DART_MAX_MAPPINGS; ++i) {
                const apple_isp_dart_mapping_t *m = &dart->mappings[i];
                if (!m->in_use) {
                    continue;
                }
                if (candidate < (m->iova + m->size) && (candidate + aligned_size) > m->iova) {
                    if (m->iova + m->size > next_cand) {
                        next_cand = m->iova + m->size;
                    }
                }
            }
            if (next_cand <= candidate) {
                return APPLE_ISP_ERR_NOMEM;
            }
            candidate = next_cand;
        }
    }
    return APPLE_ISP_ERR_NOMEM;
}

static bool dart_pa_valid(uint64_t pa)
{
    uint64_t max_pa = (1ULL << APPLE_ISP_DART_MAX_PA_BITS) - 1ULL;
    return ((pa & APPLE_ISP_PAGE_MASK) == 0ULL) && (pa <= max_pa);
}

apple_isp_status_t apple_isp_dart_map(apple_isp_dart_t *dart,
                                      uint64_t pa,
                                      uint64_t size,
                                      uint32_t prot,
                                      uint64_t *iova_out)
{
    uint64_t aligned_size;
    uint64_t iova = 0ULL;
    uint32_t pages;
    uint32_t slot = APPLE_ISP_DART_MAX_MAPPINGS;
    apple_isp_status_t st;

    if (dart == NULL || !dart->initialized || iova_out == NULL || size == 0ULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (!dart_pa_valid(pa)) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    aligned_size = isp_align_up_u64(size, APPLE_ISP_PAGE_SIZE);
    if (aligned_size == 0ULL || pa > UINT64_MAX - aligned_size) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if ((pa + aligned_size - 1ULL) >= (1ULL << APPLE_ISP_DART_MAX_PA_BITS)) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    pages = (uint32_t)(aligned_size >> APPLE_ISP_PAGE_SHIFT);
    if (pages == 0u) {
        return APPLE_ISP_ERR_ARG;
    }

    for (uint32_t i = 0u; i < APPLE_ISP_DART_MAX_MAPPINGS; ++i) {
        if (!dart->mappings[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == APPLE_ISP_DART_MAX_MAPPINGS) {
        return APPLE_ISP_ERR_NOMEM;
    }

    st = dart_alloc_iova(dart, aligned_size, &iova);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    if (dart->paged_mode) {
        for (uint32_t p = 0u; p < pages; ++p) {
            uint64_t cur_iova = iova + ((uint64_t)p << APPLE_ISP_PAGE_SHIFT);
            uint64_t page_pa  = pa + ((uint64_t)p << APPLE_ISP_PAGE_SHIFT);
            st = isp_dart_paged_write_page(dart, cur_iova, page_pa, prot);
            if (st != APPLE_ISP_OK) {
                isp_dart_paged_clear_pages(dart, iova, p);
                return st;
            }
        }
    } else if (dart->pte_table != NULL) {
        size_t base_idx = (size_t)((iova - dart->iova_base) >> APPLE_ISP_PAGE_SHIFT);
        if (base_idx + (size_t)pages > dart->pte_count) {
            return APPLE_ISP_ERR_NOMEM;
        }
        for (uint32_t p = 0u; p < pages; ++p) {
            uint64_t page_pa = pa + ((uint64_t)p << APPLE_ISP_PAGE_SHIFT);
            dart->pte_table[base_idx + (size_t)p] =
                apple_isp_dart_encode_pte(dart->type, page_pa, prot);
        }
    }

    dart->mappings[slot].in_use     = true;
    dart->mappings[slot].sid        = dart->active_sid;
    dart->mappings[slot].iova       = iova;
    dart->mappings[slot].pa_first   = pa;
    dart->mappings[slot].size       = aligned_size;
    dart->mappings[slot].page_count = pages;
    dart->mappings[slot].prot       = prot;
    dart->mappings[slot].contiguous = true;
    dart->active_mappings++;
    dart->mapped_bytes += aligned_size;

    st = apple_isp_dart_flush_tlb(dart, dart->active_sid);
    if (st != APPLE_ISP_OK) {
        (void)apple_isp_dart_unmap(dart, iova);
        return st;
    }

    *iova_out = iova;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_dart_map_sg(apple_isp_dart_t *dart,
                                         const uint64_t *page_pas,
                                         uint32_t page_count,
                                         uint32_t prot,
                                         uint64_t *iova_out)
{
    uint64_t aligned_size;
    uint64_t iova = 0ULL;
    uint32_t slot = APPLE_ISP_DART_MAX_MAPPINGS;
    apple_isp_status_t st;

    if (dart == NULL || !dart->initialized || page_pas == NULL ||
        page_count == 0u || iova_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    for (uint32_t p = 0u; p < page_count; ++p) {
        if (!dart_pa_valid(page_pas[p])) {
            return APPLE_ISP_ERR_BOUNDS;
        }
    }

    aligned_size = (uint64_t)page_count << APPLE_ISP_PAGE_SHIFT;

    for (uint32_t i = 0u; i < APPLE_ISP_DART_MAX_MAPPINGS; ++i) {
        if (!dart->mappings[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == APPLE_ISP_DART_MAX_MAPPINGS) {
        return APPLE_ISP_ERR_NOMEM;
    }

    st = dart_alloc_iova(dart, aligned_size, &iova);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    if (dart->paged_mode) {
        for (uint32_t p = 0u; p < page_count; ++p) {
            uint64_t cur_iova = iova + ((uint64_t)p << APPLE_ISP_PAGE_SHIFT);
            st = isp_dart_paged_write_page(dart, cur_iova, page_pas[p], prot);
            if (st != APPLE_ISP_OK) {
                isp_dart_paged_clear_pages(dart, iova, p);
                return st;
            }
        }
    } else if (dart->pte_table != NULL) {
        size_t base_idx = (size_t)((iova - dart->iova_base) >> APPLE_ISP_PAGE_SHIFT);
        if (base_idx + (size_t)page_count > dart->pte_count) {
            return APPLE_ISP_ERR_NOMEM;
        }
        for (uint32_t p = 0u; p < page_count; ++p) {
            dart->pte_table[base_idx + (size_t)p] =
                apple_isp_dart_encode_pte(dart->type, page_pas[p], prot);
        }
    }

    dart->mappings[slot].in_use     = true;
    dart->mappings[slot].sid        = dart->active_sid;
    dart->mappings[slot].iova       = iova;
    dart->mappings[slot].pa_first   = page_pas[0];
    dart->mappings[slot].size       = aligned_size;
    dart->mappings[slot].page_count = page_count;
    dart->mappings[slot].prot       = prot;
    dart->mappings[slot].contiguous = false;
    dart->active_mappings++;
    dart->mapped_bytes += aligned_size;

    st = apple_isp_dart_flush_tlb(dart, dart->active_sid);
    if (st != APPLE_ISP_OK) {
        (void)apple_isp_dart_unmap(dart, iova);
        return st;
    }

    *iova_out = iova;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_dart_unmap(apple_isp_dart_t *dart, uint64_t iova)
{
    if (dart == NULL || !dart->initialized) {
        return APPLE_ISP_ERR_STATE;
    }

    for (uint32_t i = 0u; i < APPLE_ISP_DART_MAX_MAPPINGS; ++i) {
        apple_isp_dart_mapping_t *m = &dart->mappings[i];
        if (!m->in_use || m->iova != iova) {
            continue;
        }
        if (dart->paged_mode) {
            isp_dart_paged_clear_pages(dart, m->iova, m->page_count);
        } else if (dart->pte_table != NULL) {
            size_t base_idx = (size_t)((m->iova - dart->iova_base) >> APPLE_ISP_PAGE_SHIFT);
            for (uint32_t p = 0u; p < m->page_count; ++p) {
                if (base_idx + (size_t)p < dart->pte_count) {
                    dart->pte_table[base_idx + (size_t)p] = 0ULL;
                }
            }
        }
        if (dart->mapped_bytes >= m->size) {
            dart->mapped_bytes -= m->size;
        }
        if (dart->active_mappings > 0u) {
            dart->active_mappings--;
        }
        {
            uint32_t sid = m->sid;
            isp_memzero(m, sizeof(*m));
            return apple_isp_dart_flush_tlb(dart, sid);
        }
    }
    return APPLE_ISP_ERR_BOUNDS;
}

apple_isp_status_t apple_isp_dart_translate(const apple_isp_dart_t *dart,
                                            uint64_t iova,
                                            uint64_t *pa_out)
{
    if (dart == NULL || !dart->initialized || pa_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (iova < dart->iova_base || iova >= dart->iova_limit) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    if (dart->paged_mode) {
        uint64_t expected_root = dart->four_level ? dart->l0_table_pa : dart->l1_table_pa;
        uint32_t ttbr = apple_isp_dart_encode_ttbr(dart->type, expected_root);
        uint64_t walk_root;
        uint32_t l1_idx;
        uint32_t l2_idx;
        uint64_t l2_pa;
        uint64_t delta;
        uint64_t l2_slot;
        uint64_t l2e;
        uint64_t valid_mask = (dart->type == APPLE_ISP_DART_T8110)
                            ? APPLE_DART_T8110_PTE_VALID
                            : APPLE_DART_PTE_VALID;

        if (ttbr == 0u) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        if (dart->type == APPLE_ISP_DART_T8110) {
            walk_root = ((uint64_t)((ttbr >> APPLE_DART_T8110_TTBR_ADDR_SHIFT) & 0x0FFFFFFFu))
                        << APPLE_ISP_PAGE_SHIFT;
        } else {
            walk_root = ((uint64_t)(ttbr & 0x7FFFFFFFu)) << 12u;
        }
        if (walk_root != expected_root) {
            return APPLE_ISP_ERR_PROTO;
        }
        if (dart->four_level) {
            uint32_t l0_idx = (uint32_t)((iova >> APPLE_DART_L0_SHIFT) & APPLE_DART_INDEX_MASK);
            uint64_t l1_pa;
            if (dart->l0_table == NULL) {
                return APPLE_ISP_ERR_BOUNDS;
            }
            l1_pa = isp_dart_decode_table_pte(dart->type, dart->l0_table[l0_idx]);
            if (l1_pa == 0ULL) {
                return APPLE_ISP_ERR_BOUNDS;
            }
            if (l1_pa != dart->l1_table_pa) {
                return APPLE_ISP_ERR_PROTO;
            }
        }
        l1_idx = (uint32_t)((iova >> APPLE_DART_L1_SHIFT) & APPLE_DART_INDEX_MASK);
        l2_idx = (uint32_t)((iova >> APPLE_DART_L2_SHIFT) & APPLE_DART_INDEX_MASK);
        if (dart->l1_table == NULL) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        l2_pa = isp_dart_decode_table_pte(dart->type, dart->l1_table[l1_idx]);
        if (l2_pa == 0ULL || l2_pa < dart->l2_tables_pa) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        delta = l2_pa - dart->l2_tables_pa;
        if ((delta & APPLE_ISP_PAGE_MASK) != 0ULL) {
            return APPLE_ISP_ERR_PROTO;
        }
        l2_slot = delta >> APPLE_ISP_PAGE_SHIFT;
        if (l2_slot >= (uint64_t)dart->l2_table_count) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        l2e = dart->l2_tables[((size_t)l2_slot * APPLE_DART_ENTRIES_PER_TABLE) + l2_idx];
        if ((l2e & valid_mask) != valid_mask) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        *pa_out = apple_isp_dart_decode_pte(dart->type, l2e) + (iova & APPLE_ISP_PAGE_MASK);
        return APPLE_ISP_OK;
    }

    /* Prefer hardware PTE table decode when present (works for both contiguous & SG!) */
    if (dart->pte_table != NULL) {
        size_t idx = (size_t)((iova - dart->iova_base) >> APPLE_ISP_PAGE_SHIFT);
        uint64_t page_off = iova & APPLE_ISP_PAGE_MASK;
        if (idx >= dart->pte_count) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        {
            uint64_t pte = dart->pte_table[idx];
            uint64_t valid_mask = (dart->type == APPLE_ISP_DART_T8110)
                                ? APPLE_DART_T8110_PTE_VALID
                                : APPLE_DART_PTE_VALID;
            uint64_t base_pa = apple_isp_dart_decode_pte(dart->type, pte);
            if ((pte & valid_mask) != valid_mask) {
                return APPLE_ISP_ERR_BOUNDS;
            }
            *pa_out = base_pa + page_off;
            return APPLE_ISP_OK;
        }
    }

    for (uint32_t i = 0u; i < APPLE_ISP_DART_MAX_MAPPINGS; ++i) {
        const apple_isp_dart_mapping_t *m = &dart->mappings[i];
        if (m->in_use && iova >= m->iova && iova < (m->iova + m->size)) {
            if (!m->contiguous) {
                return APPLE_ISP_ERR_UNSUPPORTED;
            }
            *pa_out = m->pa_first + (iova - m->iova);
            return APPLE_ISP_OK;
        }
    }
    return APPLE_ISP_ERR_BOUNDS;
}

/* ==========================================================================
 * 3. ASC / CISP Hardware Probe & RTKit v12 Mailbox Client
 * ========================================================================== */

uint32_t apple_isp_profile_pmgr_offset(apple_isp_soc_id_t soc_id)
{
    switch (soc_id) {
    case APPLE_ISP_SOC_T8103:
    case APPLE_ISP_SOC_T8112:
        return APPLE_ISP_PMGR_T8103_OFF;
    case APPLE_ISP_SOC_T6020:
    case APPLE_ISP_SOC_T6021:
        return APPLE_ISP_PMGR_T6020_OFF;
    case APPLE_ISP_SOC_T8132:
    case APPLE_ISP_SOC_T6040:
    case APPLE_ISP_SOC_T6041:
        return APPLE_ISP_PMGR_M4_OFF;
    default:
        return 0u;
    }
}

static bool isp_pmgr_set_mode(const apple_isp_mmio_ops_t *mmio,
                              uint32_t pmgr_off,
                              uint32_t target_mode,
                              uint32_t *reg_out)
{
    uint32_t clear_mask = APPLE_ISP_PMGR_AUTO_ENABLE |
                          APPLE_ISP_PMGR_WAS_CLKGATED |
                          APPLE_ISP_PMGR_WAS_PWRGATED |
                          APPLE_ISP_PMGR_PS_TARGET_MASK;
    uint32_t val = isp_mmio_r32(mmio, APPLE_ISP_BANK_AUX, pmgr_off);

    if (val == 0xFFFFFFFFu) {
        if (reg_out != NULL) {
            *reg_out = val;
        }
        return false;
    }

    val = (val & ~clear_mask) | (target_mode & APPLE_ISP_PMGR_PS_TARGET_MASK);
    isp_mmio_w32(mmio, APPLE_ISP_BANK_AUX, pmgr_off, val);

    for (uint32_t poll = 0u; poll < APPLE_ISP_PMGR_MAX_POLLS; ++poll) {
        uint32_t cur = isp_mmio_r32(mmio, APPLE_ISP_BANK_AUX, pmgr_off);
        uint32_t actual = (cur & APPLE_ISP_PMGR_PS_ACTUAL_MASK) >> APPLE_ISP_PMGR_PS_ACTUAL_SHIFT;
        if (cur == 0xFFFFFFFFu) {
            if (reg_out != NULL) {
                *reg_out = cur;
            }
            return false;
        }
        if (actual == (target_mode & APPLE_ISP_PMGR_PS_TARGET_MASK)) {
            if (reg_out != NULL) {
                *reg_out = cur;
            }
            return true;
        }
        isp_mmio_udelay(mmio, 1u);
    }

    if (reg_out != NULL) {
        *reg_out = isp_mmio_r32(mmio, APPLE_ISP_BANK_AUX, pmgr_off);
    }
    return false;
}

apple_isp_status_t apple_isp_hw_probe_state(const apple_isp_soc_profile_t *prof,
                                            const apple_isp_mmio_ops_t *mmio,
                                            bool has_aux_pmgr,
                                            apple_isp_hw_probe_t *probe_out)
{
    apple_isp_hw_probe_t probe;
    uint32_t pmgr_off;
    uint32_t pmgr_val;
    uint32_t actual;

    if (prof == NULL || mmio == NULL || probe_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    isp_memzero(&probe, sizeof(probe));
    pmgr_off = apple_isp_profile_pmgr_offset(prof->soc_id);

    /* Never touch BAR0 (ISP_COPROC_CONTROL / ISP_ASC_VERSION) unless we can verify
     * the SoC's ISP PMGR domain is powered ACTIVE (matches m1n1 src/isp.c:105-115;
     * reading a power-gated BAR0 on Apple Silicon triggers an asynchronous SError!). */
    if (!has_aux_pmgr || pmgr_off == 0u) {
        *probe_out = probe;
        return APPLE_ISP_ERR_NO_HW;
    }
    if (prof->aux_pmgr_size != 0u &&
        ((uint64_t)prof->aux_pmgr_size < 4ULL ||
         (uint64_t)pmgr_off > ((uint64_t)prof->aux_pmgr_size - 4ULL))) {
        *probe_out = probe;
        return APPLE_ISP_ERR_BOUNDS;
    }

    pmgr_val = isp_mmio_r32(mmio, APPLE_ISP_BANK_AUX, pmgr_off);
    probe.pmgr_checked    = true;
    probe.pmgr_reg_before = pmgr_val;
    probe.pmgr_reg_after  = pmgr_val;

    if (pmgr_val == 0xFFFFFFFFu) {
        *probe_out = probe;
        return APPLE_ISP_ERR_NO_HW;
    }

    if ((pmgr_val & APPLE_ISP_PMGR_PARENT_OFF) != 0u) {
        probe.pmgr_parent_off = true;
        *probe_out = probe;
        return APPLE_ISP_ERR_STATE;
    }

    actual = (pmgr_val & APPLE_ISP_PMGR_PS_ACTUAL_MASK) >> APPLE_ISP_PMGR_PS_ACTUAL_SHIFT;
    if (actual == APPLE_ISP_PMGR_PS_ACTIVE) {
        probe.pmgr_was_active = true;
    } else {
        if (!isp_pmgr_set_mode(mmio, pmgr_off, APPLE_ISP_PMGR_PS_ACTIVE, &probe.pmgr_reg_after)) {
            *probe_out = probe;
            return APPLE_ISP_ERR_TIMEOUT;
        }
        probe.pmgr_enabled_for_probe = true;
        /* Fail-closed re-verify PS_ACTUAL == 0xF before touching ISP_ASC_VERSION */
        if (((probe.pmgr_reg_after & APPLE_ISP_PMGR_PS_ACTUAL_MASK) >> APPLE_ISP_PMGR_PS_ACTUAL_SHIFT) !=
            APPLE_ISP_PMGR_PS_ACTIVE) {
            *probe_out = probe;
            return APPLE_ISP_ERR_STATE;
        }
    }

    /* Power domain is confirmed ACTIVE: safe to read ISP_ASC_VERSION (0x22B800000,
     * exact match to m1n1 src/isp.c:105-115). Only read ISP_COPROC_CONTROL/STATUS
     * (0x22B400044/48) when PMGR was ALREADY active at entry (meaning EL2/iBoot booted
     * all ISP sub-domains); when PMGR was PWRGATE at entry, the ASC is definitely halted
     * and sub-domain 0x22B400044 is power-gated (reading it triggers an External Abort!). */
    /* M4 (T8132/T6040/T6041) does not expose M1/M2 ISP_ASC_VERSION (+0x1800000; live
     * silicon raises dfsc=0x10 External Abort + SPTM-locked L2C SError). */
    if (prof->soc_id == APPLE_ISP_SOC_T8132 ||
        prof->soc_id == APPLE_ISP_SOC_T6040 ||
        prof->soc_id == APPLE_ISP_SOC_T6041) {
        probe.asc_version   = 0u;
        probe.version_valid = false;
    } else {
        probe.asc_version = isp_mmio_r32(mmio, APPLE_ISP_BANK_ISP, APPLE_ISP_ASC_VERSION);
        probe.version_valid = (probe.asc_version != 0u && probe.asc_version != 0xFFFFFFFFu);
    }

    if (probe.pmgr_was_active) {
        probe.coproc_control = isp_mmio_r32(mmio, APPLE_ISP_BANK_ASC, APPLE_ISP_COPROC_CONTROL);
        probe.coproc_status  = isp_mmio_r32(mmio, APPLE_ISP_BANK_ASC, APPLE_ISP_COPROC_STATUS);
        probe.warm_running   = (probe.coproc_control != 0xFFFFFFFFu &&
                                (probe.coproc_control & APPLE_ISP_ASC_CPU_CONTROL_START) != 0u);
    } else {
        probe.coproc_control = 0u;
        probe.coproc_status  = 0u;
        probe.warm_running   = false;
    }

    /* If we temporarily powered on PMGR just to probe and the ASC is NOT running,
     * power-gate it back cleanly just like m1n1 src/isp.c:114. */
    if (probe.pmgr_enabled_for_probe && !probe.warm_running) {
        (void)isp_pmgr_set_mode(mmio, pmgr_off, APPLE_ISP_PMGR_PS_PWRGATE, &probe.pmgr_reg_after);
    }

    *probe_out = probe;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_rtkit_init(apple_isp_rtkit_t *rtk,
                                        const apple_isp_soc_profile_t *prof,
                                        const apple_isp_mmio_ops_t *mmio,
                                        apple_isp_dart_t *dart,
                                        const apple_isp_rtkit_alloc_ops_t *alloc_ops,
                                        apple_isp_cisp_rx_fn cisp_cb,
                                        void *cisp_cb_ctx)
{
    if (rtk == NULL || prof == NULL || mmio == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    isp_memzero(rtk, sizeof(*rtk));
    rtk->mmio        = *mmio;
    rtk->mbox_offset = prof->asc_mbox_offset;
    rtk->dart        = dart;
    if (alloc_ops != NULL) {
        rtk->alloc_ops = *alloc_ops;
    }
    rtk->cisp_cb     = cisp_cb;
    rtk->cisp_cb_ctx = cisp_cb_ctx;
    rtk->state       = APPLE_ISP_RTKIT_RESET;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_rtkit_send(apple_isp_rtkit_t *rtk,
                                        uint8_t ep,
                                        uint64_t msg0)
{
    uint32_t ctrl_off;
    uint32_t send0_off;
    uint32_t send1_off;

    if (rtk == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    ctrl_off  = rtk->mbox_offset + APPLE_ISP_MBOX_A2I_CONTROL;
    send0_off = rtk->mbox_offset + APPLE_ISP_MBOX_A2I_SEND0;
    send1_off = rtk->mbox_offset + APPLE_ISP_MBOX_A2I_SEND1;

    for (uint32_t poll = 0u; poll < APPLE_ISP_MBOX_MAX_POLLS; ++poll) {
        uint32_t ctrl = isp_mmio_r32(&rtk->mmio, APPLE_ISP_BANK_ASC, ctrl_off);
        if (ctrl == 0xFFFFFFFFu) {
            return APPLE_ISP_ERR_NO_HW;
        }
        if ((ctrl & APPLE_ISP_MBOX_CTRL_FULL) == 0u) {
            isp_mmio_w64(&rtk->mmio, APPLE_ISP_BANK_ASC, send0_off, msg0);
            isp_mmio_w32(&rtk->mmio, APPLE_ISP_BANK_ASC, send1_off, (uint32_t)ep);
            rtk->stats.tx_messages++;
            return APPLE_ISP_OK;
        }
        isp_mmio_udelay(&rtk->mmio, 1u);
    }
    return APPLE_ISP_ERR_TIMEOUT;
}

apple_isp_status_t apple_isp_rtkit_send_cisp(apple_isp_rtkit_t *rtk, uint64_t msg0)
{
    if (rtk == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (rtk->state != APPLE_ISP_RTKIT_BOOTED) {
        return APPLE_ISP_ERR_STATE;
    }
    return apple_isp_rtkit_send(rtk, APPLE_ISP_RTKIT_EP_CISP, msg0);
}

apple_isp_status_t apple_isp_rtkit_recv(apple_isp_rtkit_t *rtk,
                                        uint64_t *msg0_out,
                                        uint32_t *msg1_out)
{
    uint32_t ctrl_off;
    uint32_t recv0_off;
    uint32_t recv1_off;
    uint32_t ctrl;

    if (rtk == NULL || msg0_out == NULL || msg1_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    ctrl_off  = rtk->mbox_offset + APPLE_ISP_MBOX_I2A_CONTROL;
    recv0_off = rtk->mbox_offset + APPLE_ISP_MBOX_I2A_RECV0;
    recv1_off = rtk->mbox_offset + APPLE_ISP_MBOX_I2A_RECV1;

    ctrl = isp_mmio_r32(&rtk->mmio, APPLE_ISP_BANK_ASC, ctrl_off);
    if (ctrl == 0xFFFFFFFFu) {
        return APPLE_ISP_ERR_NO_HW;
    }
    if ((ctrl & APPLE_ISP_MBOX_CTRL_EMPTY) != 0u) {
        return APPLE_ISP_EMPTY;
    }

    *msg0_out = isp_mmio_r64(&rtk->mmio, APPLE_ISP_BANK_ASC, recv0_off);
    *msg1_out = isp_mmio_r32(&rtk->mmio, APPLE_ISP_BANK_ASC, recv1_off);
    rtk->stats.rx_messages++;
    return APPLE_ISP_OK;
}

static void rtkit_release_buf(apple_isp_rtkit_t *rtk, apple_isp_rtkit_buf_t *slot)
{
    if (rtk == NULL || slot == NULL) {
        return;
    }
    if (slot->driver_owned && slot->va != NULL) {
        if (rtk->dart != NULL && slot->iova != 0ULL) {
            (void)apple_isp_dart_unmap(rtk->dart, slot->iova);
        }
        if (rtk->alloc_ops.free_dma != NULL) {
            rtk->alloc_ops.free_dma(rtk->alloc_ops.ctx, slot->va, slot->pa, slot->size);
        }
    }
    slot->va           = NULL;
    slot->pa           = 0ULL;
    slot->iova         = 0ULL;
    slot->size         = 0ULL;
    slot->driver_owned = false;
}

static apple_isp_status_t rtkit_handle_buf_req(apple_isp_rtkit_t *rtk,
                                               uint8_t ep,
                                               uint64_t msg0,
                                               apple_isp_rtkit_buf_t *slot)
{
    uint64_t pages = (msg0 >> APPLE_ISP_RTKIT_BUF_PAGES_SHIFT) & APPLE_ISP_RTKIT_BUF_PAGES_MASK;
    uint64_t fw_iova = msg0 & APPLE_ISP_RTKIT_BUF_IOVA_MASK;
    uint64_t bytes;
    uint64_t reply_iova;

    rtk->stats.buffer_requests++;

    if (pages == 0ULL) {
        pages = 1ULL;
    }
    bytes = pages << APPLE_ISP_PAGE_SHIFT;

    /* Release any previously allocated driver-owned DMA buffer in this slot to prevent leaks */
    rtkit_release_buf(rtk, slot);

    if (fw_iova != 0ULL) {
        /* Firmware provided its own static IOVA; simply record and acknowledge */
        slot->iova         = fw_iova;
        slot->size         = bytes;
        slot->driver_owned = false;
        reply_iova         = fw_iova;
    } else {
        uint64_t pa = 0ULL;
        void *va = NULL;
        uint64_t mapped_iova = 0ULL;

        if (rtk->alloc_ops.alloc_dma == NULL || rtk->dart == NULL) {
            return APPLE_ISP_ERR_NOMEM;
        }
        va = rtk->alloc_ops.alloc_dma(rtk->alloc_ops.ctx, bytes, &pa);
        if (va == NULL) {
            return APPLE_ISP_ERR_NOMEM;
        }
        {
            apple_isp_status_t st = apple_isp_dart_map(rtk->dart, pa, bytes,
                                                       APPLE_DART_PROT_RW, &mapped_iova);
            if (st != APPLE_ISP_OK) {
                if (rtk->alloc_ops.free_dma != NULL) {
                    rtk->alloc_ops.free_dma(rtk->alloc_ops.ctx, va, pa, bytes);
                }
                return st;
            }
        }
        slot->va           = va;
        slot->pa           = pa;
        slot->iova         = mapped_iova;
        slot->size         = bytes;
        slot->driver_owned = true;
        reply_iova         = mapped_iova;
    }

    {
        uint64_t reply = apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_BUF_REQUEST) |
                         ((pages & APPLE_ISP_RTKIT_BUF_PAGES_MASK) << APPLE_ISP_RTKIT_BUF_PAGES_SHIFT) |
                         (reply_iova & APPLE_ISP_RTKIT_BUF_IOVA_MASK);
        return apple_isp_rtkit_send(rtk, ep, reply);
    }
}

static apple_isp_status_t rtkit_start_endpoint(apple_isp_rtkit_t *rtk, uint8_t ep)
{
    uint64_t msg;
    apple_isp_status_t st;

    if (ep < 64u && ((rtk->ep_started & (1ULL << ep)) != 0ULL)) {
        return APPLE_ISP_OK;
    }
    msg = apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_START_EP) |
          ((uint64_t)ep << APPLE_ISP_RTKIT_START_EP_SHIFT) |
          APPLE_ISP_RTKIT_START_EP_FLAG;
    st = apple_isp_rtkit_send(rtk, APPLE_ISP_RTKIT_EP_MGMT, msg);
    if (st == APPLE_ISP_OK && ep < 64u) {
        rtk->ep_started |= (1ULL << ep);
    }
    return st;
}

static apple_isp_status_t rtkit_handle_mgmt(apple_isp_rtkit_t *rtk, uint64_t msg0)
{
    uint32_t mtype = apple_isp_rtkit_msg_type(msg0);

    switch (mtype) {
    case APPLE_ISP_RTKIT_MGMT_HELLO: {
        uint32_t min_ver = (uint32_t)(msg0 & 0xFFFFULL);
        uint32_t max_ver = (uint32_t)((msg0 >> 16u) & 0xFFFFULL);
        uint32_t chosen;

        if (max_ver < APPLE_ISP_RTKIT_MIN_VERSION || min_ver > APPLE_ISP_RTKIT_MAX_VERSION) {
            return APPLE_ISP_ERR_UNSUPPORTED;
        }
        chosen = (max_ver <= APPLE_ISP_RTKIT_MAX_VERSION) ? max_ver : APPLE_ISP_RTKIT_MAX_VERSION;
        rtk->version = chosen;
        rtk->state   = APPLE_ISP_RTKIT_HELLO_DONE;

        {
            uint64_t ack = apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_HELLO_ACK) |
                           ((uint64_t)chosen) |
                           ((uint64_t)chosen << 16u);
            return apple_isp_rtkit_send(rtk, APPLE_ISP_RTKIT_EP_MGMT, ack);
        }
    }

    case APPLE_ISP_RTKIT_MGMT_EPMAP: {
        uint32_t base = (uint32_t)((msg0 >> APPLE_ISP_RTKIT_EPMAP_BASE_SHIFT) & 0x7ULL);
        uint32_t bits = (uint32_t)(msg0 & 0xFFFFFFFFULL);
        bool done     = (msg0 & APPLE_ISP_RTKIT_EPMAP_DONE_BIT) != 0ULL;
        uint64_t reply;
        apple_isp_status_t st;

        if (base == 0u) {
            rtk->ep_bitmap |= (uint64_t)bits;
        } else if (base == 1u) {
            rtk->ep_bitmap |= ((uint64_t)bits << 32u);
        }

        reply = apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_EPMAP_REPLY) |
                ((uint64_t)base << APPLE_ISP_RTKIT_EPMAP_BASE_SHIFT) |
                (done ? 0ULL : APPLE_ISP_RTKIT_EPMAP_MORE_BIT);
        st = apple_isp_rtkit_send(rtk, APPLE_ISP_RTKIT_EP_MGMT, reply);
        if (st != APPLE_ISP_OK) {
            return st;
        }

        if (done) {
            static const uint8_t start_list[] = {
                APPLE_ISP_RTKIT_EP_CRASHLOG,
                APPLE_ISP_RTKIT_EP_SYSLOG,
                APPLE_ISP_RTKIT_EP_DEBUG,
                APPLE_ISP_RTKIT_EP_IOREPORT,
                APPLE_ISP_RTKIT_EP_OSLOG,
                APPLE_ISP_RTKIT_EP_CISP
            };
            rtk->state = APPLE_ISP_RTKIT_EPMAP_DONE;
            for (size_t i = 0u; i < sizeof(start_list); ++i) {
                uint8_t ep = start_list[i];
                if ((rtk->ep_bitmap & (1ULL << ep)) != 0ULL) {
                    st = rtkit_start_endpoint(rtk, ep);
                    if (st != APPLE_ISP_OK) {
                        return st;
                    }
                }
            }
            /* Request IOP power ON */
            {
                uint64_t pwr = apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_IOP_PWR_STATE) |
                               APPLE_ISP_RTKIT_PWR_ON;
                st = apple_isp_rtkit_send(rtk, APPLE_ISP_RTKIT_EP_MGMT, pwr);
                if (st != APPLE_ISP_OK) {
                    return st;
                }
            }
        }
        return APPLE_ISP_OK;
    }

    case APPLE_ISP_RTKIT_MGMT_IOP_PWR_ACK: {
        uint32_t pwr_state = (uint32_t)(msg0 & APPLE_ISP_RTKIT_PWR_MASK);
        if (pwr_state == APPLE_ISP_RTKIT_PWR_ON) {
            uint64_t ap_on = apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_AP_PWR_STATE) |
                             APPLE_ISP_RTKIT_PWR_ON;
            rtk->state = APPLE_ISP_RTKIT_BOOTED;
            return apple_isp_rtkit_send(rtk, APPLE_ISP_RTKIT_EP_MGMT, ap_on);
        }
        if (pwr_state == APPLE_ISP_RTKIT_PWR_QUIESCED) {
            rtk->state = APPLE_ISP_RTKIT_QUIESCED;
            return APPLE_ISP_OK;
        }
        if (pwr_state == APPLE_ISP_RTKIT_PWR_SLEEP || pwr_state == APPLE_ISP_RTKIT_PWR_OFF) {
            rtk->state = APPLE_ISP_RTKIT_SLEEPING;
            return APPLE_ISP_OK;
        }
        return APPLE_ISP_OK;
    }

    case APPLE_ISP_RTKIT_MGMT_AP_PWR_ACK:
        return APPLE_ISP_OK;

    default:
        return APPLE_ISP_OK;
    }
}

static apple_isp_status_t rtkit_dispatch_msg(apple_isp_rtkit_t *rtk,
                                             uint64_t msg0,
                                             uint32_t msg1)
{
    uint8_t ep = (uint8_t)(msg1 & 0xFFu);
    uint32_t mtype = apple_isp_rtkit_msg_type(msg0);

    switch (ep) {
    case APPLE_ISP_RTKIT_EP_MGMT:
        return rtkit_handle_mgmt(rtk, msg0);

    case APPLE_ISP_RTKIT_EP_CRASHLOG:
        if (mtype == APPLE_ISP_RTKIT_MSG_BUF_REQUEST) {
            return rtkit_handle_buf_req(rtk, ep, msg0, &rtk->crashlog_buf);
        }
        rtk->stats.crash_events++;
        rtk->state = APPLE_ISP_RTKIT_CRASHED;
        return APPLE_ISP_ERR_CRASHED;

    case APPLE_ISP_RTKIT_EP_SYSLOG:
        if (mtype == APPLE_ISP_RTKIT_MSG_BUF_REQUEST) {
            return rtkit_handle_buf_req(rtk, ep, msg0, &rtk->syslog_buf);
        }
        if (mtype == APPLE_ISP_RTKIT_MSG_SYSLOG_INIT ||
            mtype == APPLE_ISP_RTKIT_MSG_SYSLOG_LOG) {
            rtk->stats.syslog_acks++;
            return apple_isp_rtkit_send(rtk, ep, msg0);
        }
        return APPLE_ISP_OK;

    case APPLE_ISP_RTKIT_EP_DEBUG:
        /* Acknowledge debug messages directly */
        return apple_isp_rtkit_send(rtk, ep, msg0);

    case APPLE_ISP_RTKIT_EP_IOREPORT:
        if (mtype == APPLE_ISP_RTKIT_MSG_BUF_REQUEST) {
            return rtkit_handle_buf_req(rtk, ep, msg0, &rtk->ioreport_buf);
        }
        if (mtype == APPLE_ISP_RTKIT_MSG_IOREPORT_ACK8 ||
            mtype == APPLE_ISP_RTKIT_MSG_IOREPORT_ACKC) {
            rtk->stats.ioreport_acks++;
            return apple_isp_rtkit_send(rtk, ep, msg0);
        }
        return APPLE_ISP_OK;

    case APPLE_ISP_RTKIT_EP_OSLOG:
        if (mtype == APPLE_ISP_RTKIT_MSG_BUF_REQUEST) {
            return rtkit_handle_buf_req(rtk, ep, msg0, &rtk->oslog_buf);
        }
        if (mtype == APPLE_ISP_RTKIT_MSG_OSLOG_INIT ||
            mtype == APPLE_ISP_RTKIT_MSG_OSLOG_ACK) {
            rtk->stats.oslog_acks++;
            return apple_isp_rtkit_send(rtk, ep, msg0);
        }
        return APPLE_ISP_OK;

    case APPLE_ISP_RTKIT_EP_CISP:
        rtk->stats.cisp_rx_messages++;
        if (rtk->cisp_cb != NULL) {
            rtk->cisp_cb(rtk->cisp_cb_ctx, msg0, msg1);
        }
        return APPLE_ISP_OK;

    default:
        return APPLE_ISP_OK;
    }
}

apple_isp_status_t apple_isp_rtkit_process_msg(apple_isp_rtkit_t *rtk,
                                               uint64_t msg0,
                                               uint32_t msg1)
{
    if (rtk == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    rtk->stats.rx_messages++;
    return rtkit_dispatch_msg(rtk, msg0, msg1);
}

apple_isp_status_t apple_isp_rtkit_poll(apple_isp_rtkit_t *rtk,
                                        uint32_t max_msgs,
                                        uint32_t *processed_out)
{
    uint32_t count = 0u;
    uint32_t limit = (max_msgs == 0u) ? APPLE_ISP_IPC_MAX_DRAIN : max_msgs;

    if (rtk == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    while (count < limit) {
        uint64_t msg0 = 0ULL;
        uint32_t msg1 = 0u;
        apple_isp_status_t st = apple_isp_rtkit_recv(rtk, &msg0, &msg1);
        if (st == APPLE_ISP_EMPTY) {
            break;
        }
        if (st != APPLE_ISP_OK) {
            if (processed_out != NULL) {
                *processed_out = count;
            }
            return st;
        }
        count++;
        st = rtkit_dispatch_msg(rtk, msg0, msg1);
        if (st != APPLE_ISP_OK) {
            if (processed_out != NULL) {
                *processed_out = count;
            }
            return st;
        }
    }

    if (processed_out != NULL) {
        *processed_out = count;
    }
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_rtkit_boot(apple_isp_rtkit_t *rtk)
{
    apple_isp_status_t st;
    uint32_t cpu_ctrl;

    if (rtk == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    /* Release ASC coprocessor core from reset */
    cpu_ctrl = isp_mmio_r32(&rtk->mmio, APPLE_ISP_BANK_ASC, APPLE_ISP_ASC_CPU_CONTROL);
    isp_mmio_w32(&rtk->mmio, APPLE_ISP_BANK_ASC, APPLE_ISP_ASC_CPU_CONTROL,
                 cpu_ctrl | APPLE_ISP_ASC_CPU_CONTROL_START);

    rtk->state         = APPLE_ISP_RTKIT_WAKING;
    rtk->attached_warm = false;

    /* Send IOP_PWR_STATE(INIT) */
    st = apple_isp_rtkit_send(rtk, APPLE_ISP_RTKIT_EP_MGMT,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_IOP_PWR_STATE) |
                              APPLE_ISP_RTKIT_PWR_INIT);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    /* Bounded handshake loop */
    for (uint32_t step = 0u; step < APPLE_ISP_RTKIT_BOOT_MAX_STEPS; ++step) {
        uint32_t got = 0u;
        st = apple_isp_rtkit_poll(rtk, 16u, &got);
        if (st != APPLE_ISP_OK) {
            return st;
        }
        if (rtk->state == APPLE_ISP_RTKIT_BOOTED) {
            return APPLE_ISP_OK;
        }
        if (rtk->state == APPLE_ISP_RTKIT_CRASHED) {
            return APPLE_ISP_ERR_CRASHED;
        }
        if (got == 0u) {
            isp_mmio_udelay(&rtk->mmio, 100u);
        }
    }
    return APPLE_ISP_ERR_TIMEOUT;
}

apple_isp_status_t apple_isp_rtkit_attach_running(apple_isp_rtkit_t *rtk)
{
    uint32_t cpu_ctrl;
    uint32_t drained = 0u;
    apple_isp_status_t st;

    if (rtk == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    cpu_ctrl = isp_mmio_r32(&rtk->mmio, APPLE_ISP_BANK_ASC, APPLE_ISP_ASC_CPU_CONTROL);
    if (cpu_ctrl == 0xFFFFFFFFu) {
        return APPLE_ISP_ERR_NO_HW;
    }
    if ((cpu_ctrl & APPLE_ISP_ASC_CPU_CONTROL_START) == 0u) {
        return APPLE_ISP_ERR_STATE;
    }

    /* Mark pre-booted v12 RTKit with CISP + system endpoints active */
    rtk->version       = APPLE_ISP_RTKIT_MAX_VERSION;
    rtk->ep_bitmap     = (1ULL << APPLE_ISP_RTKIT_EP_MGMT) |
                         (1ULL << APPLE_ISP_RTKIT_EP_CRASHLOG) |
                         (1ULL << APPLE_ISP_RTKIT_EP_SYSLOG) |
                         (1ULL << APPLE_ISP_RTKIT_EP_DEBUG) |
                         (1ULL << APPLE_ISP_RTKIT_EP_IOREPORT) |
                         (1ULL << APPLE_ISP_RTKIT_EP_OSLOG) |
                         (1ULL << APPLE_ISP_RTKIT_EP_CISP);
    rtk->ep_started    = rtk->ep_bitmap;
    rtk->state         = APPLE_ISP_RTKIT_BOOTED;
    rtk->attached_warm = true;

    /* Safely service any pending messages already in I2A FIFO */
    st = apple_isp_rtkit_poll(rtk, APPLE_ISP_IPC_MAX_DRAIN, &drained);
    return st;
}

static void rtkit_release_all_bufs(apple_isp_rtkit_t *rtk)
{
    rtkit_release_buf(rtk, &rtk->crashlog_buf);
    rtkit_release_buf(rtk, &rtk->syslog_buf);
    rtkit_release_buf(rtk, &rtk->ioreport_buf);
    rtkit_release_buf(rtk, &rtk->oslog_buf);
}

apple_isp_status_t apple_isp_rtkit_shutdown(apple_isp_rtkit_t *rtk)
{
    apple_isp_status_t st;

    if (rtk == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (rtk->state == APPLE_ISP_RTKIT_RESET || rtk->state == APPLE_ISP_RTKIT_SLEEPING) {
        rtkit_release_all_bufs(rtk);
        return APPLE_ISP_OK;
    }

    st = apple_isp_rtkit_send(rtk, APPLE_ISP_RTKIT_EP_MGMT,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_IOP_PWR_STATE) |
                              APPLE_ISP_RTKIT_PWR_SLEEP);
    if (st != APPLE_ISP_OK) {
        rtkit_release_all_bufs(rtk);
        return st;
    }

    for (uint32_t step = 0u; step < 32u; ++step) {
        uint32_t got = 0u;
        st = apple_isp_rtkit_poll(rtk, 8u, &got);
        if (st != APPLE_ISP_OK) {
            rtkit_release_all_bufs(rtk);
            return st;
        }
        if (rtk->state == APPLE_ISP_RTKIT_SLEEPING || rtk->state == APPLE_ISP_RTKIT_QUIESCED) {
            rtkit_release_all_bufs(rtk);
            return APPLE_ISP_OK;
        }
        isp_mmio_udelay(&rtk->mmio, 100u);
    }

    /* Even if firmware does not emit ACK in sleep transition, mark sleeping cleanly */
    rtk->state = APPLE_ISP_RTKIT_SLEEPING;
    rtkit_release_all_bufs(rtk);
    return APPLE_ISP_OK;
}

/* ==========================================================================
 * 4. Apple ISP IPC Channel Ring-Buffer Protocol (Asahi apple-isp Model)
 * ========================================================================== */

static const char *const g_chan_names[APPLE_ISP_CHAN_COUNT] = {
    "TERMINAL",
    "IO",
    "DEBUG",
    "BUF_H2T",
    "BUF_T2H",
    "SHAREDMALLOC",
    "IO_T2H"
};

static const apple_isp_chan_dir_t g_chan_dirs[APPLE_ISP_CHAN_COUNT] = {
    APPLE_ISP_CHAN_DIR_T2H, /* TERMINAL */
    APPLE_ISP_CHAN_DIR_H2T, /* IO */
    APPLE_ISP_CHAN_DIR_T2H, /* DEBUG */
    APPLE_ISP_CHAN_DIR_H2T, /* BUF_H2T */
    APPLE_ISP_CHAN_DIR_T2H, /* BUF_T2H */
    APPLE_ISP_CHAN_DIR_T2H, /* SHAREDMALLOC */
    APPLE_ISP_CHAN_DIR_T2H  /* IO_T2H */
};

const char *apple_isp_chan_name(apple_isp_chan_id_t id)
{
    if ((uint32_t)id >= (uint32_t)APPLE_ISP_CHAN_COUNT) {
        return "INVALID";
    }
    return g_chan_names[id];
}

apple_isp_status_t apple_isp_ipc_init(apple_isp_ipc_t *ipc,
                                      apple_isp_rtkit_t *rtk,
                                      void *ring_mem_va,
                                      uint64_t ring_mem_iova,
                                      size_t ring_mem_bytes,
                                      uint32_t entries_per_chan)
{
    size_t bytes_per_chan;
    size_t required_bytes;
    uint8_t *base_va;

    if (ipc == NULL || rtk == NULL || ring_mem_va == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (!isp_is_pow2_u32(entries_per_chan) || entries_per_chan < 4u || entries_per_chan > 1024u) {
        return APPLE_ISP_ERR_ARG;
    }
    if ((ring_mem_iova & 0x3FULL) != 0ULL) {
        return APPLE_ISP_ERR_ARG;
    }

    bytes_per_chan = (size_t)entries_per_chan * sizeof(apple_isp_chan_entry_t);
    required_bytes = bytes_per_chan * (size_t)APPLE_ISP_CHAN_COUNT;
    if (ring_mem_bytes < required_bytes) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    isp_memzero(ipc, sizeof(*ipc));
    isp_memzero(ring_mem_va, required_bytes);

    ipc->rtk            = rtk;
    ipc->ring_base_iova = ring_mem_iova;
    base_va             = (uint8_t *)ring_mem_va;

    for (uint32_t i = 0u; i < (uint32_t)APPLE_ISP_CHAN_COUNT; ++i) {
        apple_isp_chan_t *ch = &ipc->chans[i];
        ch->id          = (apple_isp_chan_id_t)i;
        ch->dir         = g_chan_dirs[i];
        ch->name        = g_chan_names[i];
        ch->ring        = (apple_isp_chan_entry_t *)(void *)(base_va + ((size_t)i * bytes_per_chan));
        ch->ring_iova   = ring_mem_iova + ((uint64_t)i * (uint64_t)bytes_per_chan);
        ch->num_entries = entries_per_chan;
        ch->cursor      = 0u;
        ch->seq         = 0u;
        ch->total_msgs  = 0ULL;
    }

    ipc->initialized = true;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_ipc_send(apple_isp_ipc_t *ipc,
                                      apple_isp_chan_id_t ch_id,
                                      const apple_isp_chan_entry_t *entry)
{
    apple_isp_chan_t *ch;
    apple_isp_chan_entry_t slot_copy;
    uint32_t idx;
    uint64_t doorbell;

    if (ipc == NULL || !ipc->initialized || entry == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if ((uint32_t)ch_id >= (uint32_t)APPLE_ISP_CHAN_COUNT) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    ch = &ipc->chans[ch_id];
    if (ch->dir != APPLE_ISP_CHAN_DIR_H2T || ch->ring == NULL) {
        return APPLE_ISP_ERR_PROTO;
    }

    idx = ch->cursor & (ch->num_entries - 1u);
    slot_copy = *entry;
    slot_copy.seq   = ++ch->seq;
    slot_copy.flags |= APPLE_ISP_ENTRY_FLAG_VALID;
    ch->ring[idx] = slot_copy;

    ch->cursor = (idx + 1u) & (ch->num_entries - 1u);
    ch->total_msgs++;

    doorbell = ((uint64_t)slot_copy.opcode << CISP_MBOX_CMD_SHIFT) |
               (((uint64_t)ch_id & CISP_MBOX_CHAN_MASK) << CISP_MBOX_CHAN_SHIFT) |
               ((uint64_t)idx & CISP_MBOX_RING_IDX_MASK);

    return apple_isp_rtkit_send_cisp(ipc->rtk, doorbell);
}

apple_isp_status_t apple_isp_ipc_recv(apple_isp_ipc_t *ipc,
                                      apple_isp_chan_id_t ch_id,
                                      apple_isp_chan_entry_t *entry_out)
{
    apple_isp_chan_t *ch;
    uint32_t idx;
    apple_isp_chan_entry_t *slot;

    if (ipc == NULL || !ipc->initialized || entry_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if ((uint32_t)ch_id >= (uint32_t)APPLE_ISP_CHAN_COUNT) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    ch = &ipc->chans[ch_id];
    if (ch->dir != APPLE_ISP_CHAN_DIR_T2H || ch->ring == NULL) {
        return APPLE_ISP_ERR_PROTO;
    }

    idx = ch->cursor & (ch->num_entries - 1u);
    slot = &ch->ring[idx];
    if ((slot->flags & APPLE_ISP_ENTRY_FLAG_VALID) == 0u) {
        return APPLE_ISP_EMPTY;
    }

    *entry_out = *slot;
    /* Clear valid bit after consumption so wrap-around cannot re-read stale entries */
    slot->flags &= ~APPLE_ISP_ENTRY_FLAG_VALID;

    ch->cursor = (idx + 1u) & (ch->num_entries - 1u);
    ch->total_msgs++;
    return APPLE_ISP_OK;
}

/* ==========================================================================
 * 5. Video Frame Pipeline, AE/AWB Controls & High-Level CISP Commands
 * ========================================================================== */

void apple_isp_controls_default(apple_isp_controls_t *ctrl)
{
    if (ctrl == NULL) {
        return;
    }
    isp_memzero(ctrl, sizeof(*ctrl));
    ctrl->ae_enable           = true;
    ctrl->exposure_us         = 16667u; /* ~1/60s default */
    ctrl->iso_gain            = 200u;
    ctrl->awb_enable          = true;
    ctrl->wb_temp_kelvin      = 5500u;  /* Daylight neutral */
    ctrl->wb_tint             = 0;
    ctrl->brightness          = 0;
    ctrl->contrast            = 100u;
    ctrl->saturation          = 100u;
    ctrl->center_stage_enable = false;
}

apple_isp_status_t apple_isp_validate_controls(const apple_isp_soc_profile_t *prof,
                                               apple_isp_controls_t *ctrl)
{
    if (ctrl == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    ctrl->exposure_us    = isp_clamp_u32(ctrl->exposure_us, 100u, 33333u);
    ctrl->iso_gain       = isp_clamp_u32(ctrl->iso_gain, 100u, 6400u);
    ctrl->wb_temp_kelvin = isp_clamp_u32(ctrl->wb_temp_kelvin, 2500u, 10000u);
    ctrl->wb_tint        = isp_clamp_i32(ctrl->wb_tint, -100, 100);
    ctrl->brightness     = isp_clamp_i32(ctrl->brightness, -100, 100);
    ctrl->contrast       = isp_clamp_u32(ctrl->contrast, 0u, 200u);
    ctrl->saturation     = isp_clamp_u32(ctrl->saturation, 0u, 200u);
    if (prof == NULL || !prof->has_center_stage) {
        ctrl->center_stage_enable = false;
    }
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_calc_frame_layout(apple_isp_pixel_format_t format,
                                               uint32_t width,
                                               uint32_t height,
                                               apple_isp_frame_layout_t *out)
{
    uint64_t y_stride;
    uint64_t uv_stride = 0ULL;
    uint64_t y_bytes;
    uint64_t uv_bytes = 0ULL;
    uint64_t total;

    if (out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u) {
        return APPLE_ISP_ERR_ARG;
    }
    if (width > 8192u || height > 8192u) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    switch (format) {
    case APPLE_ISP_FMT_NV12:
        y_stride  = (uint64_t)width;
        uv_stride = (uint64_t)width;
        y_bytes   = y_stride * (uint64_t)height;
        uv_bytes  = uv_stride * ((uint64_t)height / 2ULL);
        total     = y_bytes + uv_bytes;
        break;
    case APPLE_ISP_FMT_YUY2:
        y_stride = (uint64_t)width * 2ULL;
        y_bytes  = y_stride * (uint64_t)height;
        total    = y_bytes;
        break;
    case APPLE_ISP_FMT_BGRA32:
        y_stride = (uint64_t)width * 4ULL;
        y_bytes  = y_stride * (uint64_t)height;
        total    = y_bytes;
        break;
    default:
        return APPLE_ISP_ERR_UNSUPPORTED;
    }

    if (total > (uint64_t)UINT32_MAX) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    isp_memzero(out, sizeof(*out));
    out->format         = format;
    out->width          = width;
    out->height         = height;
    out->y_stride       = (uint32_t)y_stride;
    out->uv_stride      = (uint32_t)uv_stride;
    out->y_plane_bytes  = (uint32_t)y_bytes;
    out->uv_plane_bytes = (uint32_t)uv_bytes;
    out->total_bytes    = (uint32_t)total;
    return APPLE_ISP_OK;
}

static apple_isp_status_t isp_fill_video_mode(uint32_t mode_index,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t fps,
                                              apple_isp_pixel_format_t format,
                                              apple_isp_video_mode_t *out)
{
    apple_isp_frame_layout_t layout;
    apple_isp_status_t st;

    if (out == NULL || fps == 0u) {
        return APPLE_ISP_ERR_ARG;
    }
    st = apple_isp_calc_frame_layout(format, width, height, &layout);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    isp_memzero(out, sizeof(*out));
    out->mode_index               = mode_index;
    out->width                    = width;
    out->height                   = height;
    out->fps                      = fps;
    out->format                   = format;
    out->stride_bytes             = layout.y_stride;
    out->frame_bytes              = layout.total_bytes;
    out->avg_time_per_frame_100ns = APPLE_ISP_100NS_PER_SEC / (uint64_t)fps;

    if (format == APPLE_ISP_FMT_NV12) {
        out->fourcc              = APPLE_ISP_FOURCC_NV12;
        out->bits_per_pixel      = 12u;
        out->requires_sw_convert = false;
    } else if (format == APPLE_ISP_FMT_YUY2) {
        out->fourcc              = APPLE_ISP_FOURCC_YUY2;
        out->bits_per_pixel      = 16u;
        out->requires_sw_convert = true;
    } else if (format == APPLE_ISP_FMT_BGRA32) {
        out->fourcc              = APPLE_ISP_FOURCC_BGRA;
        out->bits_per_pixel      = 32u;
        out->requires_sw_convert = true;
    } else {
        return APPLE_ISP_ERR_UNSUPPORTED;
    }
    return APPLE_ISP_OK;
}

size_t apple_isp_enum_video_modes(const apple_isp_soc_profile_t *prof,
                                  apple_isp_video_mode_t *modes_out,
                                  size_t max_modes)
{
    typedef struct mode_spec {
        uint32_t                 width;
        uint32_t                 height;
        uint32_t                 fps;
        apple_isp_pixel_format_t format;
    } mode_spec_t;

    /* Standard Windows camera modes + M4 1440p Center Stage & 12MP 4032x3024 */
    static const mode_spec_t k_standard_modes[APPLE_ISP_MAX_VIDEO_MODES] = {
        { APPLE_ISP_FHD1080_WIDTH, APPLE_ISP_FHD1080_HEIGHT, APPLE_ISP_DEFAULT_FPS, APPLE_ISP_FMT_NV12 },
        { APPLE_ISP_HD720_WIDTH,   APPLE_ISP_HD720_HEIGHT,   APPLE_ISP_DEFAULT_FPS, APPLE_ISP_FMT_NV12 },
        { APPLE_ISP_HD720_WIDTH,   APPLE_ISP_HD720_HEIGHT,   APPLE_ISP_DEFAULT_FPS, APPLE_ISP_FMT_YUY2 },
        { APPLE_ISP_QHD1440_WIDTH, APPLE_ISP_QHD1440_HEIGHT, APPLE_ISP_DEFAULT_FPS, APPLE_ISP_FMT_NV12 },
        { APPLE_ISP_MP12_WIDTH,    APPLE_ISP_MP12_HEIGHT,    APPLE_ISP_DEFAULT_FPS, APPLE_ISP_FMT_NV12 }
    };

    size_t count = 0u;

    if (prof == NULL) {
        return 0u;
    }

    for (size_t i = 0u; i < APPLE_ISP_MAX_VIDEO_MODES; ++i) {
        const mode_spec_t *spec = &k_standard_modes[i];
        if (!apple_isp_profile_supports_mode(prof, spec->width, spec->height, spec->fps)) {
            continue;
        }
        if (modes_out != NULL && count < max_modes) {
            (void)isp_fill_video_mode((uint32_t)count, spec->width, spec->height,
                                      spec->fps, spec->format, &modes_out[count]);
        }
        count++;
    }
    return count;
}

apple_isp_status_t apple_isp_negotiate_video_mode(const apple_isp_soc_profile_t *prof,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t fps,
                                                  apple_isp_pixel_format_t format,
                                                  apple_isp_video_mode_t *selected_out)
{
    apple_isp_video_mode_t modes[APPLE_ISP_MAX_VIDEO_MODES];
    size_t count;

    if (prof == NULL || selected_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    count = apple_isp_enum_video_modes(prof, modes, APPLE_ISP_MAX_VIDEO_MODES);
    if (count == 0u) {
        return APPLE_ISP_ERR_UNSUPPORTED;
    }

    /* Wildcard request (0x0@0) selects highest preferred mode for this SoC */
    if (width == 0u && height == 0u && fps == 0u) {
        if (format == (apple_isp_pixel_format_t)0u) {
            *selected_out = modes[0];
            return APPLE_ISP_OK;
        }
        for (size_t i = 0u; i < count; ++i) {
            if (modes[i].format == format) {
                *selected_out = modes[i];
                return APPLE_ISP_OK;
            }
        }
        return APPLE_ISP_ERR_UNSUPPORTED;
    }

    /* Exact match across supported standard Windows camera modes */
    for (size_t i = 0u; i < count; ++i) {
        bool fps_match = (fps == 0u) || (modes[i].fps == fps);
        if (modes[i].width == width && modes[i].height == height &&
            fps_match && modes[i].format == format) {
            *selected_out = modes[i];
            return APPLE_ISP_OK;
        }
    }

    return APPLE_ISP_ERR_UNSUPPORTED;
}

apple_isp_status_t apple_isp_dev_set_format(apple_isp_dev_t *dev,
                                            uint32_t width,
                                            uint32_t height,
                                            uint32_t fps,
                                            apple_isp_pixel_format_t format,
                                            apple_isp_video_mode_t *applied_out)
{
    apple_isp_video_mode_t mode;
    apple_isp_status_t st;

    if (dev == NULL || dev->profile == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (dev->stream_state == APPLE_ISP_STREAM_STREAMING) {
        return APPLE_ISP_ERR_BUSY;
    }

    st = apple_isp_negotiate_video_mode(dev->profile, width, height, fps, format, &mode);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    dev->negotiated_mode = mode;
    if (applied_out != NULL) {
        *applied_out = mode;
    }
    return APPLE_ISP_OK;
}

/* ==========================================================================
 * 5b. 4-Slot Zero-Tear Circular Frame Capture Queue (Monotonic 100ns PTS)
 * ========================================================================== */

void apple_isp_frame_queue_init(apple_isp_frame_queue_t *q, uint32_t fps)
{
    uint32_t safe_fps = (fps == 0u) ? APPLE_ISP_DEFAULT_FPS : fps;

    if (q == NULL) {
        return;
    }
    isp_memzero(q, sizeof(*q));
    q->frame_duration_100ns = APPLE_ISP_100NS_PER_SEC / (uint64_t)safe_fps;
    if (q->frame_duration_100ns == 0ULL) {
        q->frame_duration_100ns = 333333ULL;
    }
}

void apple_isp_frame_queue_reset(apple_isp_frame_queue_t *q, uint32_t fps)
{
    uint32_t safe_fps = (fps == 0u) ? APPLE_ISP_DEFAULT_FPS : fps;
    uint64_t saved_pts;

    if (q == NULL) {
        return;
    }
    saved_pts = q->last_pts_100ns;
    isp_memzero(q->entries, sizeof(q->entries));
    q->prod_idx             = 0u;
    q->cons_idx             = 0u;
    q->frame_duration_100ns = APPLE_ISP_100NS_PER_SEC / (uint64_t)safe_fps;
    if (q->frame_duration_100ns == 0ULL) {
        q->frame_duration_100ns = 333333ULL;
    }
    /* Preserve monotonic 100ns PTS watermark across stream restarts */
    q->last_pts_100ns = saved_pts;
}

uint32_t apple_isp_frame_queue_count(const apple_isp_frame_queue_t *q)
{
    if (q == NULL) {
        return 0u;
    }
    return (uint32_t)(q->prod_idx - q->cons_idx);
}

apple_isp_status_t apple_isp_frame_queue_push(apple_isp_frame_queue_t *q,
                                              uint32_t slot_id,
                                              const apple_isp_frame_meta_t *meta,
                                              bool *dropped_oldest_out)
{
    uint32_t depth;
    uint32_t write_slot;
    uint64_t pts_100ns;
    apple_isp_queued_frame_t *entry;
    bool dropped = false;

    if (q == NULL || meta == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (q->frame_duration_100ns == 0ULL) {
        q->frame_duration_100ns = APPLE_ISP_100NS_PER_SEC / (uint64_t)APPLE_ISP_DEFAULT_FPS;
    }

    /* Enforce strictly monotonic 100ns presentation timestamps (Windows MF REFERENCE_TIME) */
    pts_100ns = (meta->timestamp_100ns != 0ULL)
                    ? meta->timestamp_100ns
                    : (meta->timestamp_ns / 100ULL);
    if (pts_100ns <= q->last_pts_100ns) {
        if (q->last_pts_100ns <= (UINT64_MAX - q->frame_duration_100ns)) {
            pts_100ns = q->last_pts_100ns + q->frame_duration_100ns;
        } else {
            pts_100ns = UINT64_MAX;
        }
    }
    q->last_pts_100ns = pts_100ns;

    /* If full (4 slots), evict oldest unconsumed entry cleanly without tearing */
    depth = (uint32_t)(q->prod_idx - q->cons_idx);
    if (depth >= APPLE_ISP_CAPTURE_QUEUE_SLOTS) {
        uint32_t evict_slot = q->cons_idx & APPLE_ISP_CAPTURE_QUEUE_MASK;
        q->entries[evict_slot].valid = false;
        q->cons_idx++;
        q->overrun_drops++;
        q->total_dropped++;
        dropped = true;
    }

    /* Write payload before advancing monotonic prod_idx */
    write_slot = q->prod_idx & APPLE_ISP_CAPTURE_QUEUE_MASK;
    entry = &q->entries[write_slot];
    entry->slot_id              = slot_id;
    entry->sequence             = meta->sequence;
    entry->pts_100ns            = pts_100ns;
    entry->meta                 = *meta;
    entry->meta.timestamp_100ns = pts_100ns;
    entry->valid                = true;

    q->prod_idx++;
    q->total_pushed++;

    if (dropped_oldest_out != NULL) {
        *dropped_oldest_out = dropped;
    }
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_frame_queue_pop(apple_isp_frame_queue_t *q,
                                             apple_isp_queued_frame_t *out)
{
    uint32_t read_slot;
    apple_isp_queued_frame_t *entry;

    if (q == NULL || out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (q->prod_idx == q->cons_idx) {
        return APPLE_ISP_EMPTY;
    }

    read_slot = q->cons_idx & APPLE_ISP_CAPTURE_QUEUE_MASK;
    entry = &q->entries[read_slot];
    *out = *entry;
    entry->valid = false;

    q->cons_idx++;
    q->total_popped++;
    return APPLE_ISP_OK;
}

void apple_isp_frame_queue_record_error_drop(apple_isp_frame_queue_t *q)
{
    if (q == NULL) {
        return;
    }
    q->error_drops++;
    q->total_dropped++;
}

apple_isp_status_t apple_isp_dequeue_frame(apple_isp_dev_t *dev,
                                           apple_isp_queued_frame_t *frame_out)
{
    if (dev == NULL || frame_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    return apple_isp_frame_queue_pop(&dev->capture_queue, frame_out);
}

static void apple_isp_internal_cisp_cb(void *ctx, uint64_t msg0, uint32_t msg1)
{
    apple_isp_dev_t *dev = (apple_isp_dev_t *)ctx;
    (void)msg0;
    (void)msg1;
    if (dev == NULL) {
        return;
    }
    /* CISP mailbox notifications wake frame polling; actual ring drain runs in poll_frame */
}

apple_isp_status_t apple_isp_dev_init(apple_isp_dev_t *dev,
                                      const apple_isp_soc_profile_t *prof,
                                      const apple_isp_mmio_ops_t *mmio,
                                      const apple_isp_rtkit_alloc_ops_t *alloc_ops,
                                      uint64_t *dart_pte_table,
                                      size_t dart_pte_count,
                                      uint64_t dart_l1_pa,
                                      void *ipc_ring_va,
                                      uint64_t ipc_ring_pa,
                                      size_t ipc_ring_bytes)
{
    apple_isp_status_t st;
    uint64_t ipc_iova = 0ULL;

    if (dev == NULL || prof == NULL || mmio == NULL || ipc_ring_va == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (ipc_ring_bytes < APPLE_ISP_IPC_TOTAL_RING_BYTES) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    isp_memzero(dev, sizeof(*dev));
    dev->profile            = prof;
    dev->stream_state       = APPLE_ISP_STREAM_POWERED_OFF;
    dev->privacy_led_active = false;
    apple_isp_controls_default(&dev->controls);
    apple_isp_frame_queue_init(&dev->capture_queue, prof->max_fps);
    (void)apple_isp_negotiate_video_mode(prof, 0u, 0u, 0u, APPLE_ISP_FMT_NV12,
                                         &dev->negotiated_mode);

    st = apple_isp_dart_init(&dev->dart, prof, mmio, dart_pte_table, dart_pte_count, dart_l1_pa);
    if (st != APPLE_ISP_OK) {
        return st;
    }
    st = apple_isp_dart_enable_stream(&dev->dart, prof->dart_default_sid);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = apple_isp_dart_map(&dev->dart, ipc_ring_pa, (uint64_t)ipc_ring_bytes,
                            APPLE_DART_PROT_RW, &ipc_iova);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = apple_isp_rtkit_init(&dev->rtk, prof, mmio, &dev->dart, alloc_ops,
                              apple_isp_internal_cisp_cb, dev);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    st = apple_isp_ipc_init(&dev->ipc, &dev->rtk, ipc_ring_va, ipc_iova,
                            ipc_ring_bytes, APPLE_ISP_CHAN_DEFAULT_ENTRIES);
    return st;
}

apple_isp_status_t apple_isp_dev_boot(apple_isp_dev_t *dev, bool prefer_warm_attach)
{
    apple_isp_status_t st;
    apple_isp_chan_entry_t boot_cmd;

    if (dev == NULL || dev->profile == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    if (prefer_warm_attach) {
        st = apple_isp_rtkit_attach_running(&dev->rtk);
        if (st == APPLE_ISP_ERR_NO_HW) {
            /* Dead / unmapped ASC MMIO: fail fast without attempting cold reset */
            return st;
        }
        if (st != APPLE_ISP_OK) {
            st = apple_isp_rtkit_boot(&dev->rtk);
        }
    } else {
        st = apple_isp_rtkit_boot(&dev->rtk);
    }
    if (st != APPLE_ISP_OK) {
        return st;
    }

    /* Announce IPC ring table IOVA to CISP firmware */
    isp_memzero(&boot_cmd, sizeof(boot_cmd));
    boot_cmd.opcode = CISP_CMD_START;
    boot_cmd.arg0   = dev->ipc.ring_base_iova;
    boot_cmd.arg1   = (uint64_t)APPLE_ISP_IPC_TOTAL_RING_BYTES;
    boot_cmd.aux0   = (uint32_t)dev->profile->soc_id;
    boot_cmd.aux1   = (uint32_t)dev->profile->fw_gen;
    st = apple_isp_ipc_send(&dev->ipc, APPLE_ISP_CHAN_IO, &boot_cmd);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    dev->stream_state       = APPLE_ISP_STREAM_IDLE;
    dev->privacy_led_active = false;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cmd_set_file_load(apple_isp_dev_t *dev,
                                               uint64_t setfile_pa,
                                               uint32_t setfile_size)
{
    uint64_t iova = 0ULL;
    apple_isp_chan_entry_t cmd;
    apple_isp_status_t st;

    if (dev == NULL || setfile_size == 0u) {
        return APPLE_ISP_ERR_ARG;
    }
    if (dev->rtk.state != APPLE_ISP_RTKIT_BOOTED) {
        return APPLE_ISP_ERR_STATE;
    }

    st = apple_isp_dart_map(&dev->dart, setfile_pa, (uint64_t)setfile_size,
                            APPLE_DART_PROT_READ, &iova);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    isp_memzero(&cmd, sizeof(cmd));
    cmd.opcode = CISP_CMD_CH_SET_FILE_LOAD;
    cmd.arg0   = iova;
    cmd.arg1   = (uint64_t)setfile_size;
    st = apple_isp_ipc_send(&dev->ipc, APPLE_ISP_CHAN_IO, &cmd);
    if (st != APPLE_ISP_OK) {
        (void)apple_isp_dart_unmap(&dev->dart, iova);
        return st;
    }

    dev->setfile_loaded = true;
    dev->setfile_iova   = iova;
    dev->setfile_size   = setfile_size;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_register_frame_slot(apple_isp_dev_t *dev,
                                                 uint32_t slot_id,
                                                 void *va,
                                                 uint64_t pa,
                                                 uint32_t capacity_bytes)
{
    uint64_t iova = 0ULL;
    apple_isp_status_t st;

    if (dev == NULL || va == NULL || capacity_bytes == 0u) {
        return APPLE_ISP_ERR_ARG;
    }
    if (slot_id >= APPLE_ISP_MAX_FRAME_BUFS) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (dev->slots[slot_id].registered) {
        return APPLE_ISP_ERR_BUSY;
    }

    st = apple_isp_dart_map(&dev->dart, pa, (uint64_t)capacity_bytes,
                            APPLE_DART_PROT_RW, &iova);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    isp_memzero(&dev->slots[slot_id], sizeof(dev->slots[slot_id]));
    dev->slots[slot_id].registered     = true;
    dev->slots[slot_id].inflight       = false;
    dev->slots[slot_id].slot_id        = slot_id;
    dev->slots[slot_id].va             = va;
    dev->slots[slot_id].pa             = pa;
    dev->slots[slot_id].iova           = iova;
    dev->slots[slot_id].capacity_bytes = capacity_bytes;
    dev->registered_slots++;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cmd_start_stream(apple_isp_dev_t *dev,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t fps)
{
    apple_isp_frame_layout_t layout;
    apple_isp_chan_entry_t cmd;
    apple_isp_status_t st;

    if (dev == NULL || dev->profile == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (dev->rtk.state != APPLE_ISP_RTKIT_BOOTED) {
        return APPLE_ISP_ERR_STATE;
    }
    if (dev->stream_state == APPLE_ISP_STREAM_STREAMING) {
        return APPLE_ISP_ERR_BUSY;
    }
    if (width == 0u && height == 0u && fps == 0u) {
        width  = dev->negotiated_mode.width;
        height = dev->negotiated_mode.height;
        fps    = dev->negotiated_mode.fps;
    }
    if (!apple_isp_profile_supports_mode(dev->profile, width, height, fps)) {
        return APPLE_ISP_ERR_UNSUPPORTED;
    }

    st = apple_isp_calc_frame_layout(APPLE_ISP_FMT_NV12, width, height, &layout);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    isp_memzero(&cmd, sizeof(cmd));
    cmd.opcode = CISP_CMD_CH_START;
    cmd.aux0   = width;
    cmd.aux1   = height;
    cmd.aux2   = fps;
    cmd.aux3   = (uint32_t)APPLE_ISP_FMT_NV12;

    st = apple_isp_ipc_send(&dev->ipc, APPLE_ISP_CHAN_IO, &cmd);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    dev->active_width       = width;
    dev->active_height      = height;
    dev->active_fps         = fps;
    dev->active_layout      = layout;
    dev->stream_state       = APPLE_ISP_STREAM_STREAMING;
    dev->privacy_led_active = true;
    apple_isp_frame_queue_reset(&dev->capture_queue, fps);
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cmd_queue_buffer(apple_isp_dev_t *dev, uint32_t slot_id)
{
    apple_isp_frame_slot_t *slot;
    apple_isp_chan_entry_t entry;
    apple_isp_status_t st;

    if (dev == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (dev->stream_state != APPLE_ISP_STREAM_STREAMING) {
        return APPLE_ISP_ERR_STATE;
    }
    if (slot_id >= APPLE_ISP_MAX_FRAME_BUFS) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    slot = &dev->slots[slot_id];
    if (!slot->registered) {
        return APPLE_ISP_ERR_STATE;
    }
    if (slot->inflight) {
        return APPLE_ISP_ERR_BUSY;
    }
    if (slot->capacity_bytes < dev->active_layout.total_bytes) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    isp_memzero(&entry, sizeof(entry));
    entry.opcode = CISP_CMD_CH_BUFFER_RETURN;
    entry.arg0   = slot->iova; /* NV12 Y plane IOVA */
    entry.arg1   = slot->iova + (uint64_t)dev->active_layout.y_plane_bytes; /* NV12 UV plane IOVA */
    entry.arg2   = (uint64_t)slot_id;
    entry.aux0   = dev->active_width;
    entry.aux1   = dev->active_height;
    entry.aux2   = dev->active_layout.total_bytes;

    st = apple_isp_ipc_send(&dev->ipc, APPLE_ISP_CHAN_BUF_H2T, &entry);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    slot->inflight = true;
    dev->frames_queued++;
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cmd_poll_frame(apple_isp_dev_t *dev,
                                            uint32_t *completed_slot_out,
                                            apple_isp_frame_meta_t *meta_out)
{
    apple_isp_chan_entry_t entry;
    apple_isp_status_t st;
    uint32_t slot_id;
    apple_isp_frame_slot_t *slot;

    if (dev == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (!dev->ipc.initialized) {
        return APPLE_ISP_ERR_STATE;
    }

    st = apple_isp_ipc_recv(&dev->ipc, APPLE_ISP_CHAN_BUF_T2H, &entry);
    if (st != APPLE_ISP_OK) {
        return st;
    }

    if (entry.arg2 >= (uint64_t)APPLE_ISP_MAX_FRAME_BUFS) {
        dev->frames_dropped++;
        apple_isp_frame_queue_record_error_drop(&dev->capture_queue);
        return APPLE_ISP_ERR_PROTO;
    }

    slot_id = (uint32_t)entry.arg2;
    slot = &dev->slots[slot_id];
    if (!slot->registered) {
        dev->frames_dropped++;
        apple_isp_frame_queue_record_error_drop(&dev->capture_queue);
        return APPLE_ISP_ERR_PROTO;
    }

    slot->inflight = false;

    if (entry.status != 0u || (entry.flags & APPLE_ISP_ENTRY_FLAG_ERROR) != 0u) {
        dev->frames_dropped++;
        apple_isp_frame_queue_record_error_drop(&dev->capture_queue);
        return APPLE_ISP_ERR_PROTO;
    }

    dev->frames_completed++;
    if (entry.arg1 > dev->last_timestamp_ns) {
        dev->last_timestamp_ns = entry.arg1;
    } else {
        /* Guarantee monotonic timestamp even if firmware sends 0 */
        dev->last_timestamp_ns += 33333333ULL;
    }

    isp_memzero(&slot->meta, sizeof(slot->meta));
    slot->meta.sequence        = dev->frames_completed;
    slot->meta.timestamp_ns    = dev->last_timestamp_ns;
    slot->meta.timestamp_100ns = dev->last_timestamp_ns / 100ULL;
    slot->meta.width           = dev->active_width;
    slot->meta.height          = dev->active_height;
    slot->meta.format          = APPLE_ISP_FMT_NV12;
    slot->meta.y_stride        = dev->active_layout.y_stride;
    slot->meta.uv_stride       = dev->active_layout.uv_stride;
    slot->meta.payload_bytes   = (entry.aux2 != 0u && entry.aux2 <= slot->capacity_bytes)
                                     ? entry.aux2
                                     : dev->active_layout.total_bytes;
    slot->meta.exposure_us     = dev->controls.exposure_us;
    slot->meta.iso_gain        = dev->controls.iso_gain;
    slot->meta.wb_temp_kelvin  = dev->controls.wb_temp_kelvin;
    slot->meta.flags           = APPLE_ISP_FRAME_FLAG_VALID | APPLE_ISP_FRAME_FLAG_KEYFRAME;

    (void)apple_isp_frame_queue_push(&dev->capture_queue, slot_id, &slot->meta, NULL);
    slot->meta.timestamp_100ns = dev->capture_queue.last_pts_100ns;

    dev->latest_slot      = slot_id;
    dev->has_latest_frame = true;

    if (completed_slot_out != NULL) {
        *completed_slot_out = slot_id;
    }
    if (meta_out != NULL) {
        *meta_out = slot->meta;
    }
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_cmd_set_controls(apple_isp_dev_t *dev,
                                              const apple_isp_controls_t *ctrl)
{
    apple_isp_controls_t sanitized;
    apple_isp_chan_entry_t cmd;
    apple_isp_status_t st;

    if (dev == NULL || ctrl == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    sanitized = *ctrl;
    (void)apple_isp_validate_controls(dev->profile, &sanitized);
    dev->controls = sanitized;

    if (dev->rtk.state != APPLE_ISP_RTKIT_BOOTED || !dev->ipc.initialized) {
        return APPLE_ISP_OK;
    }

    isp_memzero(&cmd, sizeof(cmd));
    cmd.opcode = CISP_CMD_CH_SET_CONTROLS;
    cmd.arg0   = ((uint64_t)(sanitized.ae_enable ? 1u : 0u)) |
                 ((uint64_t)(sanitized.awb_enable ? 1u : 0u) << 1u) |
                 ((uint64_t)(sanitized.center_stage_enable ? 1u : 0u) << 2u);
    cmd.aux0   = sanitized.exposure_us;
    cmd.aux1   = sanitized.iso_gain;
    cmd.aux2   = sanitized.wb_temp_kelvin;
    cmd.aux3   = (uint32_t)((sanitized.brightness + 100) & 0xFF) |
                 ((sanitized.contrast & 0xFFu) << 8u) |
                 ((sanitized.saturation & 0xFFu) << 16u);

    st = apple_isp_ipc_send(&dev->ipc, APPLE_ISP_CHAN_IO, &cmd);
    return st;
}

apple_isp_status_t apple_isp_cmd_stop_stream(apple_isp_dev_t *dev)
{
    apple_isp_status_t st = APPLE_ISP_OK;

    if (dev == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    if (dev->stream_state == APPLE_ISP_STREAM_STREAMING &&
        dev->rtk.state == APPLE_ISP_RTKIT_BOOTED &&
        dev->ipc.initialized) {
        apple_isp_chan_entry_t cmd;
        isp_memzero(&cmd, sizeof(cmd));
        cmd.opcode = CISP_CMD_CH_STOP;
        st = apple_isp_ipc_send(&dev->ipc, APPLE_ISP_CHAN_IO, &cmd);
    }

    /* Always reclaim inflight slots and turn hardware privacy LED OFF */
    for (uint32_t i = 0u; i < APPLE_ISP_MAX_FRAME_BUFS; ++i) {
        dev->slots[i].inflight = false;
    }
    dev->privacy_led_active = false;
    if (dev->stream_state == APPLE_ISP_STREAM_STREAMING) {
        dev->stream_state = APPLE_ISP_STREAM_IDLE;
    }
    return st;
}

apple_isp_status_t apple_isp_cmd_power_down(apple_isp_dev_t *dev)
{
    apple_isp_status_t st = APPLE_ISP_OK;

    if (dev == NULL) {
        return APPLE_ISP_ERR_ARG;
    }

    if (dev->stream_state == APPLE_ISP_STREAM_STREAMING) {
        (void)apple_isp_cmd_stop_stream(dev);
    }

    if (dev->rtk.state == APPLE_ISP_RTKIT_BOOTED && dev->ipc.initialized) {
        apple_isp_chan_entry_t cmd;
        isp_memzero(&cmd, sizeof(cmd));
        cmd.opcode = CISP_CMD_POWER_DOWN;
        st = apple_isp_ipc_send(&dev->ipc, APPLE_ISP_CHAN_IO, &cmd);
    }

    /* Hardware privacy indicator and sensor power MUST be OFF after power_down */
    dev->privacy_led_active = false;
    dev->stream_state       = APPLE_ISP_STREAM_POWERED_OFF;

    if (dev->rtk.state == APPLE_ISP_RTKIT_BOOTED) {
        apple_isp_status_t rtk_st = apple_isp_rtkit_shutdown(&dev->rtk);
        if (st == APPLE_ISP_OK) {
            st = rtk_st;
        }
    }
    return st;
}

/* ==========================================================================
 * 6. Fast Kernel-Safe Integer Color Converters (Zero FPU)
 * ========================================================================== */

apple_isp_status_t apple_isp_nv12_to_yuy2(const uint8_t *y_plane,
                                          const uint8_t *uv_plane,
                                          uint32_t y_stride,
                                          uint32_t uv_stride,
                                          uint32_t width,
                                          uint32_t height,
                                          uint8_t *dst,
                                          uint32_t dst_stride,
                                          size_t dst_size)
{
    uint64_t min_dst_stride;
    uint64_t required_dst_bytes;

    if (y_plane == NULL || uv_plane == NULL || dst == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u) {
        return APPLE_ISP_ERR_ARG;
    }
    if (y_stride < width || uv_stride < width) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    min_dst_stride = (uint64_t)width * 2ULL;
    if ((uint64_t)dst_stride < min_dst_stride) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    required_dst_bytes = (uint64_t)dst_stride * (uint64_t)height;
    if (required_dst_bytes > (uint64_t)dst_size) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    for (uint32_t row = 0u; row < height; ++row) {
        const uint8_t *y_row  = y_plane + ((size_t)row * (size_t)y_stride);
        const uint8_t *uv_row = uv_plane + ((size_t)(row >> 1u) * (size_t)uv_stride);
        uint8_t *d_row        = dst + ((size_t)row * (size_t)dst_stride);

        for (uint32_t col = 0u; col < width; col += 2u) {
            uint8_t y0 = y_row[col];
            uint8_t y1 = y_row[col + 1u];
            uint8_t u  = uv_row[col];
            uint8_t v  = uv_row[col + 1u];
            size_t out_off = (size_t)col * 2u;

            d_row[out_off + 0u] = y0;
            d_row[out_off + 1u] = u;
            d_row[out_off + 2u] = y1;
            d_row[out_off + 3u] = v;
        }
    }

    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_nv12_to_bgra32(const uint8_t *y_plane,
                                            const uint8_t *uv_plane,
                                            uint32_t y_stride,
                                            uint32_t uv_stride,
                                            uint32_t width,
                                            uint32_t height,
                                            uint8_t *dst,
                                            uint32_t dst_stride,
                                            size_t dst_size)
{
    uint64_t min_dst_stride;
    uint64_t required_dst_bytes;

    if (y_plane == NULL || uv_plane == NULL || dst == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u) {
        return APPLE_ISP_ERR_ARG;
    }
    if (y_stride < width || uv_stride < width) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    min_dst_stride = (uint64_t)width * 4ULL;
    if ((uint64_t)dst_stride < min_dst_stride) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    required_dst_bytes = (uint64_t)dst_stride * (uint64_t)height;
    if (required_dst_bytes > (uint64_t)dst_size) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    /* Pure integer BT.601 studio-swing NV12 -> BGRA32 (zero FPU, kernel-safe):
     *   C = Y - 16, D = U - 128, E = V - 128
     *   R = clamp8((298*C + 409*E + 128) >> 8)
     *   G = clamp8((298*C - 100*D - 208*E + 128) >> 8)
     *   B = clamp8((298*C + 516*D + 128) >> 8)
     */
    for (uint32_t row = 0u; row < height; ++row) {
        const uint8_t *y_row  = y_plane + ((size_t)row * (size_t)y_stride);
        const uint8_t *uv_row = uv_plane + ((size_t)(row >> 1u) * (size_t)uv_stride);
        uint8_t *d_row        = dst + ((size_t)row * (size_t)dst_stride);

        for (uint32_t col = 0u; col < width; col += 2u) {
            int32_t d = (int32_t)uv_row[col] - 128;
            int32_t e = (int32_t)uv_row[col + 1u] - 128;
            int32_t r_uv = (409 * e) + 128;
            int32_t g_uv = (-100 * d) - (208 * e) + 128;
            int32_t b_uv = (516 * d) + 128;

            int32_t c0 = ((int32_t)y_row[col] - 16) * 298;
            int32_t c1 = ((int32_t)y_row[col + 1u] - 16) * 298;

            size_t out0 = (size_t)col * 4u;
            size_t out1 = out0 + 4u;

            d_row[out0 + 0u] = isp_clamp_u8((c0 + b_uv) >> 8);
            d_row[out0 + 1u] = isp_clamp_u8((c0 + g_uv) >> 8);
            d_row[out0 + 2u] = isp_clamp_u8((c0 + r_uv) >> 8);
            d_row[out0 + 3u] = 0xFFu;

            d_row[out1 + 0u] = isp_clamp_u8((c1 + b_uv) >> 8);
            d_row[out1 + 1u] = isp_clamp_u8((c1 + g_uv) >> 8);
            d_row[out1 + 2u] = isp_clamp_u8((c1 + r_uv) >> 8);
            d_row[out1 + 3u] = 0xFFu;
        }
    }

    return APPLE_ISP_OK;
}
