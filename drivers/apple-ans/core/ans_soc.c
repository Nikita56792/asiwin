/* SPDX-License-Identifier: MIT */
/*
 * ans_soc.c - Multi-SoC profile table and Guest IPA -> Host PA translation.
 */

#include "ans_soc.h"

static const ans_soc_profile_t g_soc_profiles[] = {
    /* Apple M1 (T8103 / Tonga / H13) */
    {
        .soc_id               = ANS_SOC_T8103,
        .chip_id              = 0x8103u,
        .soc_name             = "T8103",
        .marketing_name       = "Apple M1",
        .acpi_hwid            = "ACPI\\APPL0003",
        .nvme_layout          = ANS_LAYOUT_UNIFIED,
        .nvme_secure_bar      = false,
        .needs_ioq_workaround = false,
        .pa_bits              = 36u,
        .dram_base            = 0x800000000ULL,
        .nvme_base            = 0x27BCC0000ULL,
        .nvme_size            = 0x40000u,
        .nvmmu_base           = 0x27BCC0000ULL,
        .nvmmu_size           = 0x40000u,
        .asc_base             = 0x277400000ULL,
        .asc_size             = 0x88000u,
        .mbox_base            = 0x277408000ULL,
        .mbox_size            = 0x4000u,
        .sart_base            = 0x27BC50000ULL,
        .sart_size            = 0x4000u,
        .sart_version         = 2u,
        .nvme_irq             = 590u,
        .mbox_irq_base        = 586u,
        .rtkit_min_ver        = 11u,
        .rtkit_max_ver        = 12u,
        .max_queue_depth      = 64u,
        .default_dma_map      = {
            .low_alias_enabled = true,
            .low_ipa_base      = ANS_M1_LOW_IPA_BASE,
            .low_ipa_size      = ANS_M1_LOW_IPA_SIZE,
            .low_pa_base       = ANS_M1_LOW_PA_BASE,
            .ram_base          = ANS_M1_RAM_BASE,
            .ram_end           = ANS_M1_RAM_END,
            .pa_bits           = 36u,
        },
    },
    /* Apple M2 (T8112 / Staten / H14) */
    {
        .soc_id               = ANS_SOC_T8112,
        .chip_id              = 0x8112u,
        .soc_name             = "T8112",
        .marketing_name       = "Apple M2",
        .acpi_hwid            = "ACPI\\APPL8112",
        .nvme_layout          = ANS_LAYOUT_UNIFIED,
        .nvme_secure_bar      = false,
        .needs_ioq_workaround = false,
        .pa_bits              = 36u,
        .dram_base            = 0x800000000ULL,
        .nvme_base            = 0x27BCC0000ULL,
        .nvme_size            = 0x60000u,       /* T8112 live ADT reg[3] */
        .nvmmu_base           = 0x27BCC0000ULL,
        .nvmmu_size           = 0x60000u,
        .asc_base             = 0x277400000ULL,
        .asc_size             = 0x6C000u,       /* T8112 live ADT reg[0] */
        .mbox_base            = 0x277408000ULL,
        .mbox_size            = 0x4000u,
        .sart_base            = 0x27BC50000ULL,
        .sart_size            = 0xC000u,        /* T8112 live ADT sart-ans */
        .sart_version         = 3u,
        .nvme_irq             = 724u,           /* T8112 AIC2 IRQ 724 */
        .mbox_irq_base        = 717u,           /* T8112 AIC2 IRQs 717-720 */
        .rtkit_min_ver        = 11u,
        .rtkit_max_ver        = 12u,
        .max_queue_depth      = 64u,
        .default_dma_map      = {
            .low_alias_enabled = true,
            .low_ipa_base      = ANS_M1_LOW_IPA_BASE,
            .low_ipa_size      = ANS_M1_LOW_IPA_SIZE,
            .low_pa_base       = ANS_M1_LOW_PA_BASE,
            .ram_base          = 0x800000000ULL,
            .ram_end           = 0xE00000000ULL,
            .pa_bits           = 36u,
        },
    },
    /* Apple M2 Pro (T6020 / Rhodes Chop / H14) */
    {
        .soc_id               = ANS_SOC_T6020,
        .chip_id              = 0x6020u,
        .soc_name             = "T6020",
        .marketing_name       = "Apple M2 Pro",
        .acpi_hwid            = "ACPI\\APPL6020",
        .nvme_layout          = ANS_LAYOUT_UNIFIED,
        .nvme_secure_bar      = false,
        .needs_ioq_workaround = false,
        .pa_bits              = 42u,
        .dram_base            = ANS_M4_DRAM_BASE,
        .nvme_base            = 0x38BCC0000ULL,
        .nvme_size            = 0x40000u,
        .nvmmu_base           = 0x38BCC0000ULL,
        .nvmmu_size           = 0x40000u,
        .asc_base             = 0x387400000ULL,
        .asc_size             = 0x88000u,
        .mbox_base            = 0x387408000ULL,
        .mbox_size            = 0x4000u,
        .sart_base            = 0x38BC50000ULL,
        .sart_size            = 0x4000u,
        .sart_version         = 3u,
        .nvme_irq             = 1054u,
        .mbox_irq_base        = 1050u,
        .rtkit_min_ver        = 11u,
        .rtkit_max_ver        = 12u,
        .max_queue_depth      = 64u,
        .default_dma_map      = {
            .low_alias_enabled = true,
            .low_ipa_base      = ANS_M4_LOW_IPA_BASE,
            .low_ipa_size      = ANS_M4_LOW_IPA_SIZE,
            .low_pa_base       = ANS_M4_LOW_PA_BASE,
            .ram_base          = ANS_M4_RAM_BASE,
            .ram_end           = 0x10800000000ULL,
            .pa_bits           = 42u,
        },
    },
    /* Apple M2 Max (T6021 / Rhodes / H14) */
    {
        .soc_id               = ANS_SOC_T6021,
        .chip_id              = 0x6021u,
        .soc_name             = "T6021",
        .marketing_name       = "Apple M2 Max",
        .acpi_hwid            = "ACPI\\APPL6021",
        .nvme_layout          = ANS_LAYOUT_UNIFIED,
        .nvme_secure_bar      = false,
        .needs_ioq_workaround = false,
        .pa_bits              = 42u,
        .dram_base            = ANS_M4_DRAM_BASE,
        .nvme_base            = 0x38BCC0000ULL,
        .nvme_size            = 0x40000u,
        .nvmmu_base           = 0x38BCC0000ULL,
        .nvmmu_size           = 0x40000u,
        .asc_base             = 0x387400000ULL,
        .asc_size             = 0x88000u,
        .mbox_base            = 0x387408000ULL,
        .mbox_size            = 0x4000u,
        .sart_base            = 0x38BC50000ULL,
        .sart_size            = 0x4000u,
        .sart_version         = 3u,
        .nvme_irq             = 1054u,
        .mbox_irq_base        = 1050u,
        .rtkit_min_ver        = 11u,
        .rtkit_max_ver        = 12u,
        .max_queue_depth      = 64u,
        .default_dma_map      = {
            .low_alias_enabled = true,
            .low_ipa_base      = ANS_M4_LOW_IPA_BASE,
            .low_ipa_size      = ANS_M4_LOW_IPA_SIZE,
            .low_pa_base       = ANS_M4_LOW_PA_BASE,
            .ram_base          = ANS_M4_RAM_BASE,
            .ram_end           = 0x11800000000ULL,
            .pa_bits           = 42u,
        },
    },
    /* Apple M4 (T8132 / Donan / H16 / Mac16,13 live hardware) */
    {
        .soc_id               = ANS_SOC_T8132,
        .chip_id              = 0x8132u,
        .soc_name             = "T8132",
        .marketing_name       = "Apple M4",
        .acpi_hwid            = "ACPI\\APPL8132",
        .nvme_layout          = ANS_LAYOUT_UNIFIED,
        .nvme_secure_bar      = true,
        .needs_ioq_workaround = true,
        .pa_bits              = 42u,
        .dram_base            = ANS_M4_DRAM_BASE,
        .nvme_base            = 0x4C5CC0000ULL, /* Unified reg[9] (NVMe + Linear-SQ + NVMMU); reg[3] bus-faults */
        .nvme_size            = 0x60000u,
        .nvmmu_base           = 0x4C5CC0000ULL, /* Unified reg[9] (same as nvme_base) */
        .nvmmu_size           = 0x60000u,
        .asc_base             = 0x481600000ULL, /* Live Mac16,13 ADT ans reg[0] */
        .asc_size             = 0x88000u,
        .mbox_base            = 0x481608000ULL, /* Live Mac16,13 ADT ans reg[0] + 0x8000 */
        .mbox_size            = 0x4000u,
        .sart_base            = 0x485C50000ULL, /* Live Mac16,13 ADT sart-ans */
        .sart_size            = 0xC000u,
        .sart_version         = 3u,             /* Live Mac16,13 ADT: sart-version = 3 (SARTv3, PADDR=+0x40, SIZE=+0x80) */
        .nvme_irq             = 1018u,
        .mbox_irq_base        = 1003u,
        .rtkit_min_ver        = 11u,
        .rtkit_max_ver        = 12u,
        .max_queue_depth      = 64u,
        .default_dma_map      = {
            .low_alias_enabled = true,
            .low_ipa_base      = ANS_M4_LOW_IPA_BASE,
            .low_ipa_size      = ANS_M4_LOW_IPA_SIZE,
            .low_pa_base       = ANS_M4_LOW_PA_BASE,
            .ram_base          = ANS_M4_RAM_BASE,
            .ram_end           = 0x10800000000ULL,
            .pa_bits           = 42u,
        },
    },
    /* Apple M4 Pro (T6040 / Brava Chop / H16) */
    {
        .soc_id               = ANS_SOC_T6040,
        .chip_id              = 0x6040u,
        .soc_name             = "T6040",
        .marketing_name       = "Apple M4 Pro",
        .acpi_hwid            = "ACPI\\APPL6040",
        .nvme_layout          = ANS_LAYOUT_UNIFIED,
        .nvme_secure_bar      = true,
        .needs_ioq_workaround = true,
        .pa_bits              = 42u,
        .dram_base            = ANS_M4_DRAM_BASE,
        .nvme_base            = 0x44DCC0000ULL, /* Unified reg[9] Brava NVMe + Linear-SQ + NVMMU */
        .nvme_size            = 0x60000u,
        .nvmmu_base           = 0x44DCC0000ULL, /* Unified reg[9] (same as nvme_base) */
        .nvmmu_size           = 0x60000u,
        .asc_base             = 0x409600000ULL, /* reg[0] Brava ASC */
        .asc_size             = 0x88000u,
        .mbox_base            = 0x409608000ULL, /* reg[0] + 0x8000 */
        .mbox_size            = 0x4000u,
        .sart_base            = 0x40DC50000ULL, /* /arm-io/sart-ans */
        .sart_size            = 0xC000u,
        .sart_version         = 3u,             /* Brava SARTv3 */
        .nvme_irq             = 2583u,          /* AIC3 IRQ 2583 */
        .mbox_irq_base        = 1530u,          /* AIC3 IRQs 1530-1533 */
        .rtkit_min_ver        = 11u,
        .rtkit_max_ver        = 12u,
        .max_queue_depth      = 64u,
        .default_dma_map      = {
            .low_alias_enabled = true,
            .low_ipa_base      = ANS_M4_LOW_IPA_BASE,
            .low_ipa_size      = ANS_M4_LOW_IPA_SIZE,
            .low_pa_base       = ANS_M4_LOW_PA_BASE,
            .ram_base          = ANS_M4_RAM_BASE,
            .ram_end           = ANS_M4_MAX_RAM_END,
            .pa_bits           = 42u,
        },
    },
    /* Apple M4 Max (T6041 / Brava / H16 / Mac16,5 live IODT manifest) */
    {
        .soc_id               = ANS_SOC_T6041,
        .chip_id              = 0x6041u,
        .soc_name             = "T6041",
        .marketing_name       = "Apple M4 Max",
        .acpi_hwid            = "ACPI\\APPL6041",
        .nvme_layout          = ANS_LAYOUT_UNIFIED,
        .nvme_secure_bar      = true,
        .needs_ioq_workaround = true,
        .pa_bits              = 42u,
        .dram_base            = ANS_M4_DRAM_BASE,
        .nvme_base            = 0x44DCC0000ULL, /* Unified reg[9] live IODT (NVMe + Linear-SQ + NVMMU) */
        .nvme_size            = 0x60000u,
        .nvmmu_base           = 0x44DCC0000ULL, /* Unified reg[9] (same as nvme_base) */
        .nvmmu_size           = 0x60000u,
        .asc_base             = 0x409600000ULL, /* reg[0] live IODT */
        .asc_size             = 0x88000u,
        .mbox_base            = 0x409608000ULL, /* reg[0] + 0x8000 */
        .mbox_size            = 0x4000u,
        .sart_base            = 0x40DC50000ULL, /* /arm-io/sart-ans */
        .sart_size            = 0xC000u,
        .sart_version         = 3u,             /* T6041 live IODT: SARTv3 */
        .nvme_irq             = 2583u,          /* AIC3 IRQ 2583 */
        .mbox_irq_base        = 1530u,          /* AIC3 IRQs 1530-1533 */
        .rtkit_min_ver        = 11u,
        .rtkit_max_ver        = 12u,
        .max_queue_depth      = 64u,
        .default_dma_map      = {
            .low_alias_enabled = true,
            .low_ipa_base      = ANS_M4_LOW_IPA_BASE,
            .low_ipa_size      = ANS_M4_LOW_IPA_SIZE,
            .low_pa_base       = ANS_M4_LOW_PA_BASE,
            .ram_base          = ANS_M4_RAM_BASE,
            .ram_end           = ANS_M4_MAX_RAM_END,
            .pa_bits           = 42u,
        },
    },
};

static bool ans_str_ieq(const char *a, const char *b)
{
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'a' && ca <= 'z') {
            ca = (char)(ca - ('a' - 'A'));
        }
        if (cb >= 'a' && cb <= 'z') {
            cb = (char)(cb - ('a' - 'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

size_t ans_soc_profile_count(void)
{
    return sizeof(g_soc_profiles) / sizeof(g_soc_profiles[0]);
}

const ans_soc_profile_t *ans_soc_profile_at(size_t index)
{
    if (index >= ans_soc_profile_count()) {
        return NULL;
    }
    return &g_soc_profiles[index];
}

const ans_soc_profile_t *ans_soc_get_profile(ans_soc_id_t soc_id)
{
    for (size_t i = 0; i < ans_soc_profile_count(); i++) {
        if (g_soc_profiles[i].soc_id == soc_id) {
            return &g_soc_profiles[i];
        }
    }
    return NULL;
}

const ans_soc_profile_t *ans_soc_lookup_chip_id(uint32_t chip_id)
{
    for (size_t i = 0; i < ans_soc_profile_count(); i++) {
        if (g_soc_profiles[i].chip_id == chip_id) {
            return &g_soc_profiles[i];
        }
    }
    return NULL;
}

const ans_soc_profile_t *ans_soc_lookup_acpi_hwid(const char *hwid)
{
    if (!hwid) {
        return NULL;
    }
    /* Support both full ACPI\APPLxxxx and bare APPLxxxx forms */
    if (ans_str_ieq(hwid, "APPL0003") || ans_str_ieq(hwid, "ACPI\\APPL0003") ||
        ans_str_ieq(hwid, "APPL8103") || ans_str_ieq(hwid, "ACPI\\APPL8103")) {
        return ans_soc_get_profile(ANS_SOC_T8103);
    }
    if (ans_str_ieq(hwid, "APPL8112") || ans_str_ieq(hwid, "ACPI\\APPL8112")) {
        return ans_soc_get_profile(ANS_SOC_T8112);
    }
    if (ans_str_ieq(hwid, "APPL6020") || ans_str_ieq(hwid, "ACPI\\APPL6020")) {
        return ans_soc_get_profile(ANS_SOC_T6020);
    }
    if (ans_str_ieq(hwid, "APPL6021") || ans_str_ieq(hwid, "ACPI\\APPL6021")) {
        return ans_soc_get_profile(ANS_SOC_T6021);
    }
    if (ans_str_ieq(hwid, "APPL8132") || ans_str_ieq(hwid, "ACPI\\APPL8132")) {
        return ans_soc_get_profile(ANS_SOC_T8132);
    }
    if (ans_str_ieq(hwid, "APPL6040") || ans_str_ieq(hwid, "ACPI\\APPL6040")) {
        return ans_soc_get_profile(ANS_SOC_T6040);
    }
    if (ans_str_ieq(hwid, "APPL6041") || ans_str_ieq(hwid, "ACPI\\APPL6041")) {
        return ans_soc_get_profile(ANS_SOC_T6041);
    }
    return NULL;
}

const ans_soc_profile_t *ans_soc_lookup_nvme_base(uint64_t nvme_base)
{
    /* Match only valid unified reg[9] bases on M4-series (never faulting reg[3]) */
    if (nvme_base == 0x44DCC0000ULL) {
        return ans_soc_get_profile(ANS_SOC_T6041);
    }
    if (nvme_base == 0x4C5CC0000ULL) {
        return ans_soc_get_profile(ANS_SOC_T8132);
    }
    if (nvme_base == 0x38BCC0000ULL) {
        return ans_soc_get_profile(ANS_SOC_T6020);
    }
    if (nvme_base == 0x27BCC0000ULL) {
        return ans_soc_get_profile(ANS_SOC_T8103);
    }
    return NULL;
}

static bool range_contains(uint64_t base, uint64_t size, uint64_t addr, uint64_t bytes)
{
    if (size == 0 || bytes == 0) {
        return false;
    }
    if (addr < base) {
        return false;
    }
    uint64_t offset = addr - base;
    return offset < size && bytes <= size - offset;
}

static bool range_overlaps(uint64_t base_a, uint64_t size_a, uint64_t base_b, uint64_t size_b)
{
    if (size_a == 0 || size_b == 0) {
        return false;
    }
    if (base_a > UINT64_MAX - size_a || base_b > UINT64_MAX - size_b) {
        return true;
    }
    return base_a < base_b + size_b && base_b < base_a + size_a;
}

static bool pa_within_width(uint64_t pa, uint64_t bytes, uint32_t pa_bits)
{
    if (pa_bits == 0 || pa_bits > 64u) {
        return false;
    }
    if (pa > UINT64_MAX - bytes) {
        return false;
    }
    if (pa_bits == 64u) {
        return true;
    }
    uint64_t limit = 1ULL << pa_bits;
    return pa < limit && bytes <= limit - pa;
}

bool ans_ipa_to_pa(const ans_dma_map_t *map, uint64_t ipa, uint64_t bytes, uint64_t *pa_out)
{
    if (!pa_out) {
        return false;
    }
    *pa_out = 0;

    if (!map || bytes == 0 || ipa > UINT64_MAX - bytes) {
        return false;
    }

    if (map->low_alias_enabled && map->low_ipa_size > 0) {
        if (map->low_ipa_base > UINT64_MAX - map->low_ipa_size ||
            map->low_pa_base > UINT64_MAX - map->low_ipa_size) {
            return false;
        }
        if (range_contains(map->low_ipa_base, map->low_ipa_size, ipa, bytes)) {
            uint64_t offset = ipa - map->low_ipa_base;
            uint64_t pa = map->low_pa_base + offset;
            if (!pa_within_width(pa, bytes, map->pa_bits)) {
                return false;
            }
            *pa_out = pa;
            return true;
        }
    }

    if (map->ram_end > map->ram_base) {
        uint64_t ram_size = map->ram_end - map->ram_base;
        if (range_contains(map->ram_base, ram_size, ipa, bytes)) {
            /* Reject direct access to the host backing of the low-IPA alias */
            if (map->low_alias_enabled &&
                range_overlaps(map->low_pa_base, map->low_ipa_size, ipa, bytes)) {
                return false;
            }
            if (!pa_within_width(ipa, bytes, map->pa_bits)) {
                return false;
            }
            *pa_out = ipa;
            return true;
        }
    }

    return false;
}

void ans_dma_map_init_identity(ans_dma_map_t *map, uint64_t ram_base, uint64_t ram_size,
                               uint32_t pa_bits)
{
    if (!map) {
        return;
    }
    ans_memzero(map, sizeof(*map));
    map->low_alias_enabled = false;
    map->ram_base = ram_base;
    map->ram_end = (ram_size <= UINT64_MAX - ram_base) ? (ram_base + ram_size) : UINT64_MAX;
    map->pa_bits = pa_bits;
}

void ans_dma_map_init_aliased(ans_dma_map_t *map,
                              uint64_t low_ipa_base, uint64_t low_ipa_size, uint64_t low_pa_base,
                              uint64_t ram_base, uint64_t ram_end, uint32_t pa_bits)
{
    if (!map) {
        return;
    }
    ans_memzero(map, sizeof(*map));
    map->low_alias_enabled = true;
    map->low_ipa_base = low_ipa_base;
    map->low_ipa_size = low_ipa_size;
    map->low_pa_base = low_pa_base;
    map->ram_base = ram_base;
    map->ram_end = ram_end;
    map->pa_bits = pa_bits;
}
