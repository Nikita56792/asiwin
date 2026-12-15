/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Transport B — Apple DockChannel MTP (dockchannel,t8002 + iop,ascwrap-v6 RTKit)
 */

#include "asi_dockchannel_mtp.h"

/* ==========================================================================
 * IEEE CRC-32 (0xEDB88320)
 * ========================================================================== */

uint32_t asi_crc32_ieee(uint32_t seed, const void *data, size_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t crc;

    if (!data || size == 0u) {
        return seed;
    }

    crc = ~seed;
    while (size--) {
        crc ^= (uint32_t)(*bytes++);
        for (unsigned int bit = 0; bit < 8u; ++bit) {
            if ((crc & 1u) != 0u) {
                crc = (crc >> 1) ^ 0xEDB88320u;
            } else {
                crc >>= 1;
            }
        }
    }
    return ~crc;
}

/* ==========================================================================
 * Multi-SoC / Board DockChannel MTP & Trackpad Descriptor Table
 * ========================================================================== */

static char asi_ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

static bool asi_ascii_ieq(const char *a, const char *b)
{
    size_t i = 0u;
    if (!a || !b) {
        return false;
    }
    while (a[i] != '\0' && b[i] != '\0') {
        if (asi_ascii_lower(a[i]) != asi_ascii_lower(b[i])) {
            return false;
        }
        i++;
    }
    return a[i] == '\0' && b[i] == '\0';
}

/* Match board/SKU token ignoring optional "AP" suffix (e.g. "J616cAP" == "j616c") */
static bool asi_board_token_eq(const char *input, const char *target)
{
    size_t i = 0u;
    if (!input || !target || input[0] == '\0' || target[0] == '\0') {
        return false;
    }
    while (target[i] != '\0') {
        if (asi_ascii_lower(input[i]) != asi_ascii_lower(target[i])) {
            return false;
        }
        i++;
    }
    if (input[i] == '\0') {
        return true;
    }
    if (asi_ascii_lower(input[i]) == 'a' &&
        asi_ascii_lower(input[i + 1u]) == 'p' &&
        input[i + 2u] == '\0') {
        return true;
    }
    return false;
}

static bool asi_ascii_icontains(const char *haystack, const char *needle)
{
    size_t nlen = 0u;
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    while (needle[nlen] != '\0') {
        nlen++;
    }
    for (size_t i = 0u; haystack[i] != '\0'; ++i) {
        size_t j = 0u;
        while (j < nlen && haystack[i + j] != '\0' &&
               asi_ascii_lower(haystack[i + j]) == asi_ascii_lower(needle[j])) {
            j++;
        }
        if (j == nlen) {
            return true;
        }
    }
    return false;
}

static const asi_input_board_profile_t k_input_board_profiles[] = {
    /* T8112 (M2 MacBook Air 13.6" J413 / Mac14,2) */
    {
        .soc_id          = ASI_INPUT_SOC_T8112,
        .soc_name        = "T8112",
        .board_id        = "j413",
        .model_id        = "Mac14,2",
        .dc_irq_base     = ASI_T8112_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T8112_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T8112_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T8112_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T8112_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = ASI_T8112_DC_MTP_IRQ,
        .tp_width_hmm    = 11500u,
        .tp_height_hmm   = 7600u,
        .tp_min_x        = -6400,
        .tp_max_x        = 6400,
        .tp_min_y        = -200,
        .tp_max_y        = 7500
    },
    /* T8112 (M2 MacBook Air 15.3" J415 / Mac14,15) */
    {
        .soc_id          = ASI_INPUT_SOC_T8112,
        .soc_name        = "T8112",
        .board_id        = "j415",
        .model_id        = "Mac14,15",
        .dc_irq_base     = ASI_T8112_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T8112_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T8112_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T8112_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T8112_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = ASI_T8112_DC_MTP_IRQ,
        .tp_width_hmm    = 13500u,
        .tp_height_hmm   = 8400u,
        .tp_min_x        = -6800,
        .tp_max_x        = 6800,
        .tp_min_y        = -200,
        .tp_max_y        = 8100
    },
    /* T8132 (M4 MacBook Air 13.6" J613 / J713 / Mac16,12) */
    {
        .soc_id          = ASI_INPUT_SOC_T8132,
        .soc_name        = "T8132",
        .board_id        = "j613",
        .model_id        = "Mac16,12",
        .dc_irq_base     = ASI_T8132_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T8132_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T8132_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T8132_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T8132_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = 0u,
        .tp_width_hmm    = 11500u,
        .tp_height_hmm   = 7600u,
        .tp_min_x        = -6400,
        .tp_max_x        = 6400,
        .tp_min_y        = -200,
        .tp_max_y        = 7500
    },
    /* T8132 (M4 MacBook Air 15.3" J615 / J715 / Mac16,13) */
    {
        .soc_id          = ASI_INPUT_SOC_T8132,
        .soc_name        = "T8132",
        .board_id        = "j615",
        .model_id        = "Mac16,13",
        .dc_irq_base     = ASI_T8132_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T8132_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T8132_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T8132_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T8132_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = 0u,
        .tp_width_hmm    = 13500u,
        .tp_height_hmm   = 8400u,
        .tp_min_x        = -6800,
        .tp_max_x        = 6800,
        .tp_min_y        = -200,
        .tp_max_y        = 8100
    },
    /* T8132 (M4 MacBook Pro 14" J604 / Mac16,1) */
    {
        .soc_id          = ASI_INPUT_SOC_T8132,
        .soc_name        = "T8132",
        .board_id        = "j604",
        .model_id        = "Mac16,1",
        .dc_irq_base     = ASI_T8132_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T8132_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T8132_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T8132_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T8132_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = 0u,
        .tp_width_hmm    = 13500u,
        .tp_height_hmm   = 8200u,
        .tp_min_x        = -6300,
        .tp_max_x        = 6300,
        .tp_min_y        = -200,
        .tp_max_y        = 7600
    },
    /* T6040 (M4 Pro MacBook Pro 14" J614s / Mac16,8) */
    {
        .soc_id          = ASI_INPUT_SOC_T6040,
        .soc_name        = "T6040",
        .board_id        = "j614s",
        .model_id        = "Mac16,8",
        .dc_irq_base     = ASI_T6041_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T6041_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T6041_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T6041_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T6041_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = ASI_T6041_DC_MTP_IRQ,
        .tp_width_hmm    = 13500u,
        .tp_height_hmm   = 8200u,
        .tp_min_x        = -6300,
        .tp_max_x        = 6300,
        .tp_min_y        = -200,
        .tp_max_y        = 7600
    },
    /* T6040 (M4 Pro MacBook Pro 16" J616s / Mac16,7) */
    {
        .soc_id          = ASI_INPUT_SOC_T6040,
        .soc_name        = "T6040",
        .board_id        = "j616s",
        .model_id        = "Mac16,7",
        .dc_irq_base     = ASI_T6041_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T6041_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T6041_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T6041_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T6041_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = ASI_T6041_DC_MTP_IRQ,
        .tp_width_hmm    = 15600u,
        .tp_height_hmm   = 9600u,
        .tp_min_x        = -7200,
        .tp_max_x        = 7200,
        .tp_min_y        = -200,
        .tp_max_y        = 9200
    },
    /* T6041 (M4 Max MacBook Pro 14" J614c / Mac16,6) */
    {
        .soc_id          = ASI_INPUT_SOC_T6041,
        .soc_name        = "T6041",
        .board_id        = "j614c",
        .model_id        = "Mac16,6",
        .dc_irq_base     = ASI_T6041_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T6041_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T6041_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T6041_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T6041_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = ASI_T6041_DC_MTP_IRQ,
        .tp_width_hmm    = 13500u,
        .tp_height_hmm   = 8200u,
        .tp_min_x        = -6300,
        .tp_max_x        = 6300,
        .tp_min_y        = -200,
        .tp_max_y        = 7600
    },
    /* T6041 (M4 Max MacBook Pro 16" J616c / Mac16,5) */
    {
        .soc_id          = ASI_INPUT_SOC_T6041,
        .soc_name        = "T6041",
        .board_id        = "j616c",
        .model_id        = "Mac16,5",
        .dc_irq_base     = ASI_T6041_DC_MTP_IRQ_BASE,
        .dc_cfg_base     = ASI_T6041_DC_MTP_CFG_BASE,
        .dc_data_base    = ASI_T6041_DC_MTP_DATA_BASE,
        .asc_base        = ASI_T6041_MTP_ASC_BASE,
        .asc_mbox_offset = ASI_T6041_MTP_ASC_MBOX_OFFSET,
        .dc_irq          = ASI_T6041_DC_MTP_IRQ,
        .tp_width_hmm    = 15600u,
        .tp_height_hmm   = 9600u,
        .tp_min_x        = -7200,
        .tp_max_x        = 7200,
        .tp_min_y        = -200,
        .tp_max_y        = 9200
    }
};

#define ASI_INPUT_BOARD_PROFILE_COUNT \
    (sizeof(k_input_board_profiles) / sizeof(k_input_board_profiles[0]))

const asi_input_board_profile_t *asi_input_get_board_table(size_t *out_count)
{
    if (out_count) {
        *out_count = ASI_INPUT_BOARD_PROFILE_COUNT;
    }
    return k_input_board_profiles;
}

const asi_input_board_profile_t *asi_input_find_board_by_id(const char *board_id)
{
    if (!board_id || board_id[0] == '\0') {
        return NULL;
    }
    for (size_t i = 0u; i < ASI_INPUT_BOARD_PROFILE_COUNT; ++i) {
        if (asi_board_token_eq(board_id, k_input_board_profiles[i].board_id)) {
            return &k_input_board_profiles[i];
        }
    }
    /* Map M4 Air J713/J715 aliases to J613/J615 profiles */
    if (asi_board_token_eq(board_id, "j713")) {
        return asi_input_find_board_by_id("j613");
    }
    if (asi_board_token_eq(board_id, "j715")) {
        return asi_input_find_board_by_id("j615");
    }
    return NULL;
}

static const asi_input_board_profile_t *find_profile_by_soc(asi_input_soc_id_t soc_id)
{
    /* Return canonical default board per SoC (j413, j613, j616s, j616c) */
    switch (soc_id) {
    case ASI_INPUT_SOC_T8112:
        return asi_input_find_board_by_id("j413");
    case ASI_INPUT_SOC_T8132:
        return asi_input_find_board_by_id("j613");
    case ASI_INPUT_SOC_T6040:
        return asi_input_find_board_by_id("j616s");
    case ASI_INPUT_SOC_T6041:
    default:
        return asi_input_find_board_by_id("j616c");
    }
}

const asi_input_board_profile_t *asi_input_resolve_board_profile(
    const char *board_id,
    const char *model_id,
    const char *soc_name,
    uint32_t    midr_part,
    uint32_t    cpu_count,
    uint64_t    mmio0_base)
{
    const asi_input_board_profile_t *exact;

    /* 1. Exact board ID match (e.g. j413, j415, j613, j615, j604, j614s, j616s, j614c, j616c) */
    exact = asi_input_find_board_by_id(board_id);
    if (exact != NULL) {
        return exact;
    }

    /* Handle unsuffixed SMBIOS SkuNumber "J614" / "J616" using model/SoC disambiguation */
    if (board_id && asi_board_token_eq(board_id, "j614")) {
        if ((model_id && asi_ascii_ieq(model_id, "Mac16,8")) ||
            (soc_name && asi_ascii_icontains(soc_name, "6040"))) {
            return asi_input_find_board_by_id("j614s");
        }
        return asi_input_find_board_by_id("j614c");
    }
    if (board_id && asi_board_token_eq(board_id, "j616")) {
        if ((model_id && asi_ascii_ieq(model_id, "Mac16,7")) ||
            (soc_name && asi_ascii_icontains(soc_name, "6040"))) {
            return asi_input_find_board_by_id("j616s");
        }
        return asi_input_find_board_by_id("j616c");
    }

    /* 2. Exact SMBIOS product model match (Mac14,2 .. Mac16,13) */
    if (model_id && model_id[0] != '\0') {
        for (size_t i = 0u; i < ASI_INPUT_BOARD_PROFILE_COUNT; ++i) {
            if (asi_ascii_ieq(model_id, k_input_board_profiles[i].model_id)) {
                return &k_input_board_profiles[i];
            }
        }
    }

    /* 3. Explicit SoC name hint (T8112 / T8132 / T6040 / T6041) */
    if (soc_name && soc_name[0] != '\0') {
        if (asi_ascii_icontains(soc_name, "T8112") || asi_ascii_icontains(soc_name, "M2")) {
            return find_profile_by_soc(ASI_INPUT_SOC_T8112);
        }
        if (asi_ascii_icontains(soc_name, "T8132")) {
            return find_profile_by_soc(ASI_INPUT_SOC_T8132);
        }
        if (asi_ascii_icontains(soc_name, "T6040") || asi_ascii_icontains(soc_name, "M4 Pro")) {
            return find_profile_by_soc(ASI_INPUT_SOC_T6040);
        }
        if (asi_ascii_icontains(soc_name, "T6041") || asi_ascii_icontains(soc_name, "M4 Max")) {
            return find_profile_by_soc(ASI_INPUT_SOC_T6041);
        }
    }

    /* 4. ARM64 MIDR_EL1 PartNum + CPU count hint */
    if (midr_part == 0x32u || midr_part == 0x33u) {
        return find_profile_by_soc(ASI_INPUT_SOC_T8112);
    }
    if (midr_part == 0x52u || midr_part == 0x53u) {
        return find_profile_by_soc(ASI_INPUT_SOC_T8132);
    }
    if (midr_part == 0x58u || midr_part == 0x59u) {
        return (cpu_count > 0u && cpu_count <= 14u)
                   ? find_profile_by_soc(ASI_INPUT_SOC_T6040)
                   : find_profile_by_soc(ASI_INPUT_SOC_T6041);
    }

    /* 5. Exact table lookup by DockChannel IRQ BAR (never a raw address threshold) */
    if (mmio0_base != 0ULL) {
        for (size_t i = 0u; i < ASI_INPUT_BOARD_PROFILE_COUNT; ++i) {
            if (k_input_board_profiles[i].dc_irq_base == mmio0_base) {
                return &k_input_board_profiles[i];
            }
        }
    }

    /* 6. Safe default: T6041 (Mac16,5 / J616c) */
    return find_profile_by_soc(ASI_INPUT_SOC_T6041);
}

static const asi_input_board_profile_t *resolve_board_token_exact(
    const char *board_token,
    const char *model_a,
    const char *model_b,
    const char *soc_name)
{
    const asi_input_board_profile_t *exact;

    if (!board_token || board_token[0] == '\0') {
        return NULL;
    }
    exact = asi_input_find_board_by_id(board_token);
    if (exact != NULL) {
        return exact;
    }
    if (asi_board_token_eq(board_token, "j614")) {
        if ((model_a && asi_ascii_ieq(model_a, "Mac16,8")) ||
            (model_b && asi_ascii_ieq(model_b, "Mac16,8")) ||
            (soc_name && asi_ascii_icontains(soc_name, "6040"))) {
            return asi_input_find_board_by_id("j614s");
        }
        return asi_input_find_board_by_id("j614c");
    }
    if (asi_board_token_eq(board_token, "j616")) {
        if ((model_a && asi_ascii_ieq(model_a, "Mac16,7")) ||
            (model_b && asi_ascii_ieq(model_b, "Mac16,7")) ||
            (soc_name && asi_ascii_icontains(soc_name, "6040"))) {
            return asi_input_find_board_by_id("j616s");
        }
        return asi_input_find_board_by_id("j616c");
    }
    return NULL;
}

static const asi_input_board_profile_t *resolve_model_token_exact(const char *model_id)
{
    if (!model_id || model_id[0] == '\0') {
        return NULL;
    }
    for (size_t i = 0u; i < ASI_INPUT_BOARD_PROFILE_COUNT; ++i) {
        if (asi_ascii_ieq(model_id, k_input_board_profiles[i].model_id)) {
            return &k_input_board_profiles[i];
        }
    }
    return NULL;
}

const asi_input_board_profile_t *asi_input_resolve_board_profile_smbios(
    const char *system_sku,
    const char *system_sku_number,
    const char *system_version,
    const char *system_product_name,
    const char *board_override,
    const char *soc_name,
    uint32_t    midr_part,
    uint32_t    cpu_count,
    uint64_t    mmio0_base)
{
    const asi_input_board_profile_t *prof;

    /* 1. Explicit device/service BoardId override, then SystemSKU, then SystemSkuNumber */
    prof = resolve_board_token_exact(board_override, system_version,
                                     system_product_name, soc_name);
    if (prof != NULL) {
        return prof;
    }
    prof = resolve_board_token_exact(system_sku, system_version,
                                     system_product_name, soc_name);
    if (prof != NULL) {
        return prof;
    }
    prof = resolve_board_token_exact(system_sku_number, system_version,
                                     system_product_name, soc_name);
    if (prof != NULL) {
        return prof;
    }

    /* 2. SMBIOS SystemVersion FIRST (UEFI puts "Mac16,13", "Mac14,2", ... here),
     *    falling back to SystemProductName if SystemVersion is absent or misses. */
    prof = resolve_model_token_exact(system_version);
    if (prof != NULL) {
        return prof;
    }
    prof = resolve_model_token_exact(system_product_name);
    if (prof != NULL) {
        return prof;
    }

    /* 3. Fall back to SoC name / MIDR+CPU / MMIO BAR / default resolution */
    return asi_input_resolve_board_profile(NULL, NULL, soc_name,
                                           midr_part, cpu_count, mmio0_base);
}

/* ==========================================================================
 * Default DockChannel MTP Config & MMIO Helpers
 * ========================================================================== */

void asi_dockchannel_cfg_from_profile(asi_dockchannel_cfg_t *cfg,
                                      const asi_input_board_profile_t *profile,
                                      const asi_mmio_ops_t *mmio)
{
    if (!cfg) {
        return;
    }
    asi_memzero(cfg, sizeof(*cfg));
    if (profile) {
        cfg->irq_base        = profile->dc_irq_base;
        cfg->cfg_base        = profile->dc_cfg_base;
        cfg->data_base       = profile->dc_data_base;
        cfg->asc_base        = profile->asc_base;
        cfg->asc_mbox_offset = profile->asc_mbox_offset
                                   ? profile->asc_mbox_offset
                                   : ASI_ASC_MBOX_OFFSET_DEFAULT;
    } else {
        cfg->irq_base        = ASI_T6041_DC_MTP_IRQ_BASE;
        cfg->cfg_base        = ASI_T6041_DC_MTP_CFG_BASE;
        cfg->data_base       = ASI_T6041_DC_MTP_DATA_BASE;
        cfg->asc_base        = ASI_T6041_MTP_ASC_BASE;
        cfg->asc_mbox_offset = ASI_T6041_MTP_ASC_MBOX_OFFSET;
    }
    cfg->rx_threshold = 1u;
    cfg->tx_threshold = 4u;
    cfg->mtp_app_ep   = ASI_RTKIT_EP_MTP_DEFAULT;
    if (mmio) {
        cfg->mmio = *mmio;
    }
}

void asi_dockchannel_cfg_t6041_defaults(asi_dockchannel_cfg_t *cfg,
                                        const asi_mmio_ops_t *mmio)
{
    asi_dockchannel_cfg_from_profile(cfg, asi_input_find_board_by_id("j616c"), mmio);
}

static inline uint32_t dc_rd32(const asi_dockchannel_mtp_t *ctx, uint64_t addr)
{
    return ctx->cfg.mmio.read32(ctx->cfg.mmio.ctx, addr);
}

static inline void dc_wr32(const asi_dockchannel_mtp_t *ctx, uint64_t addr, uint32_t val)
{
    ctx->cfg.mmio.write32(ctx->cfg.mmio.ctx, addr, val);
}

static inline uint64_t dc_rd64(const asi_dockchannel_mtp_t *ctx, uint64_t addr)
{
    if (ctx->cfg.mmio.read64) {
        return ctx->cfg.mmio.read64(ctx->cfg.mmio.ctx, addr);
    }
    uint64_t lo = dc_rd32(ctx, addr);
    uint64_t hi = dc_rd32(ctx, addr + 4u);
    return lo | (hi << 32);
}

static inline void dc_wr64(const asi_dockchannel_mtp_t *ctx, uint64_t addr, uint64_t val)
{
    if (ctx->cfg.mmio.write64) {
        ctx->cfg.mmio.write64(ctx->cfg.mmio.ctx, addr, val);
        return;
    }
    dc_wr32(ctx, addr, (uint32_t)(val & 0xFFFFFFFFu));
    dc_wr32(ctx, addr + 4u, (uint32_t)(val >> 32));
}

/* ==========================================================================
 * DockChannel (t8002) FIFO Ring MMIO Engine
 * ========================================================================== */

uint32_t asi_dc_fifo_rx_count(const asi_dockchannel_mtp_t *ctx)
{
    if (!ctx || !ctx->cfg.mmio.read32) {
        return 0u;
    }
    return dc_rd32(ctx, ctx->cfg.data_base + ASI_DC_DATA_RX_COUNT);
}

uint32_t asi_dc_fifo_tx_free(const asi_dockchannel_mtp_t *ctx)
{
    if (!ctx || !ctx->cfg.mmio.read32) {
        return 0u;
    }
    return dc_rd32(ctx, ctx->cfg.data_base + ASI_DC_DATA_TX_FREE);
}

size_t asi_dc_fifo_read(asi_dockchannel_mtp_t *ctx, uint8_t *dst, size_t max_len)
{
    size_t read_bytes = 0u;
    uint32_t avail;

    if (!ctx || !dst || max_len == 0u || !ctx->cfg.mmio.read32) {
        return 0u;
    }

    avail = asi_dc_fifo_rx_count(ctx);
    if (avail == 0u) {
        return 0u;
    }
    if ((size_t)avail > max_len) {
        avail = (uint32_t)max_len;
    }

    /* Use 32-bit FIFO pops for bulk 4-byte chunks */
    while (avail >= 4u) {
        uint32_t w = dc_rd32(ctx, ctx->cfg.data_base + ASI_DC_DATA_RX32);
        asi_put_le32(dst + read_bytes, w);
        read_bytes += 4u;
        avail -= 4u;
    }

    /* Remaining 1..3 bytes via RX8 register: bits [15:8] = byte, bit 0 = valid */
    while (avail > 0u) {
        uint32_t raw = dc_rd32(ctx, ctx->cfg.data_base + ASI_DC_DATA_RX8);
        if ((raw & ASI_DC_RX8_VALID_BIT) == 0u) {
            break;
        }
        dst[read_bytes++] = (uint8_t)((raw >> 8) & 0xFFu);
        avail--;
    }

    return read_bytes;
}

size_t asi_dc_fifo_write(asi_dockchannel_mtp_t *ctx, const uint8_t *src, size_t len)
{
    size_t written = 0u;
    uint32_t free_bytes;

    if (!ctx || !src || len == 0u || !ctx->cfg.mmio.read32 || !ctx->cfg.mmio.write32) {
        return 0u;
    }

    free_bytes = asi_dc_fifo_tx_free(ctx);
    if (free_bytes == 0u) {
        return 0u;
    }
    if ((size_t)free_bytes > len) {
        free_bytes = (uint32_t)len;
    }

    while (free_bytes >= 4u) {
        uint32_t w = asi_get_le32(src + written);
        dc_wr32(ctx, ctx->cfg.data_base + ASI_DC_DATA_TX32, w);
        written += 4u;
        free_bytes -= 4u;
    }

    while (free_bytes > 0u) {
        dc_wr32(ctx, ctx->cfg.data_base + ASI_DC_DATA_TX8, (uint32_t)src[written]);
        written++;
        free_bytes--;
    }

    return written;
}

void asi_dc_irq_set_mask(asi_dockchannel_mtp_t *ctx, uint32_t mask)
{
    if (!ctx || !ctx->cfg.mmio.write32) {
        return;
    }
    dc_wr32(ctx, ctx->cfg.irq_base + ASI_DC_IRQ_MASK, mask);
}

uint32_t asi_dc_irq_read_and_ack(asi_dockchannel_mtp_t *ctx)
{
    uint32_t flags;

    if (!ctx || !ctx->cfg.mmio.read32 || !ctx->cfg.mmio.write32) {
        return 0u;
    }
    flags = dc_rd32(ctx, ctx->cfg.irq_base + ASI_DC_IRQ_FLAG);
    if (flags != 0u) {
        dc_wr32(ctx, ctx->cfg.irq_base + ASI_DC_IRQ_FLAG, flags);
    }
    return flags;
}

/* ==========================================================================
 * DockChannel-HID Packet Framing & Sub-Device Routing
 * ========================================================================== */

asi_subdev_t asi_dchid_subdev_decode(uint8_t wire_subdev)
{
    switch (wire_subdev) {
    case ASI_DCHID_SUBDEV_MGMT:
        return ASI_SUBDEV_MGMT;
    case ASI_DCHID_SUBDEV_KEYBOARD:
        return ASI_SUBDEV_KEYBOARD;
    case ASI_DCHID_SUBDEV_TRACKPAD:
        return ASI_SUBDEV_TRACKPAD;
    case ASI_DCHID_SUBDEV_STM:
        return ASI_SUBDEV_STM;
    case ASI_DCHID_SUBDEV_ACTUATOR:
        return ASI_SUBDEV_ACTUATOR;
    case ASI_DCHID_SUBDEV_ACCEL:
        return ASI_SUBDEV_ACCEL;
    default:
        return ASI_SUBDEV_UNKNOWN;
    }
}

uint8_t asi_dchid_subdev_encode(asi_subdev_t subdev)
{
    switch (subdev) {
    case ASI_SUBDEV_MGMT:
        return ASI_DCHID_SUBDEV_MGMT;
    case ASI_SUBDEV_KEYBOARD:
        return ASI_DCHID_SUBDEV_KEYBOARD;
    case ASI_SUBDEV_TRACKPAD:
        return ASI_DCHID_SUBDEV_TRACKPAD;
    case ASI_SUBDEV_STM:
        return ASI_DCHID_SUBDEV_STM;
    case ASI_SUBDEV_ACTUATOR:
        return ASI_DCHID_SUBDEV_ACTUATOR;
    case ASI_SUBDEV_ACCEL:
        return ASI_DCHID_SUBDEV_ACCEL;
    default:
        return ASI_DCHID_SUBDEV_MGMT;
    }
}

static bool dchid_hdr_parse(const uint8_t raw[ASI_DCHID_HDR_SIZE],
                            asi_dchid_hdr_t *out)
{
    out->magic     = asi_get_le16(raw + 0u);
    out->hdr_len   = asi_get_le16(raw + 2u);
    out->subdev    = raw[4];
    out->msg_type  = raw[5];
    out->report_id = raw[6];
    out->flags     = raw[7];
    out->length    = asi_get_le32(raw + 8u);
    out->seq       = asi_get_le32(raw + 12u);

    if (out->magic != ASI_DCHID_MAGIC ||
        out->hdr_len != ASI_DCHID_HDR_SIZE ||
        out->length > ASI_DCHID_MAX_PAYLOAD) {
        return false;
    }
    return true;
}

asi_status_t asi_dchid_packet_encode(uint8_t wire_subdev, uint8_t msg_type,
                                     uint8_t report_id, uint8_t flags,
                                     uint32_t seq,
                                     const uint8_t *payload, uint32_t payload_len,
                                     uint8_t *out_buf, size_t out_cap,
                                     size_t *out_len)
{
    size_t total;
    uint32_t crc;

    if (!out_buf || !out_len || (payload_len > 0u && !payload)) {
        return ASI_ERR_ARG;
    }
    if (payload_len > ASI_DCHID_MAX_PAYLOAD) {
        return ASI_ERR_LENGTH;
    }
    total = (size_t)ASI_DCHID_HDR_SIZE + (size_t)payload_len + (size_t)ASI_DCHID_CRC_SIZE;
    if (total > out_cap) {
        return ASI_ERR_LENGTH;
    }

    asi_put_le16(out_buf + 0u, ASI_DCHID_MAGIC);
    asi_put_le16(out_buf + 2u, ASI_DCHID_HDR_SIZE);
    out_buf[4] = wire_subdev;
    out_buf[5] = msg_type;
    out_buf[6] = report_id;
    out_buf[7] = flags;
    asi_put_le32(out_buf + 8u, payload_len);
    asi_put_le32(out_buf + 12u, seq);

    if (payload_len > 0u) {
        asi_memcpy(out_buf + ASI_DCHID_HDR_SIZE, payload, payload_len);
    }

    crc = asi_crc32_ieee(0u, out_buf, ASI_DCHID_HDR_SIZE + (size_t)payload_len);
    asi_put_le32(out_buf + ASI_DCHID_HDR_SIZE + (size_t)payload_len, crc);
    *out_len = total;
    return ASI_OK;
}

asi_status_t asi_dchid_packet_decode(const uint8_t *raw, size_t raw_len,
                                     asi_dchid_hdr_t *out_hdr,
                                     const uint8_t **out_payload)
{
    asi_dchid_hdr_t hdr;
    size_t expected;
    uint32_t computed;
    uint32_t wire_crc;

    if (!raw || !out_hdr || !out_payload) {
        return ASI_ERR_ARG;
    }
    if (raw_len < ASI_DCHID_HDR_SIZE + ASI_DCHID_CRC_SIZE) {
        return ASI_ERR_LENGTH;
    }
    if (!dchid_hdr_parse(raw, &hdr)) {
        return ASI_ERR_PROTO;
    }

    expected = (size_t)ASI_DCHID_HDR_SIZE + (size_t)hdr.length + (size_t)ASI_DCHID_CRC_SIZE;
    if (raw_len != expected) {
        return ASI_ERR_LENGTH;
    }

    computed = asi_crc32_ieee(0u, raw, ASI_DCHID_HDR_SIZE + (size_t)hdr.length);
    wire_crc = asi_get_le32(raw + ASI_DCHID_HDR_SIZE + (size_t)hdr.length);
    if (computed != wire_crc) {
        return ASI_ERR_CRC;
    }

    *out_hdr = hdr;
    *out_payload = raw + ASI_DCHID_HDR_SIZE;
    return ASI_OK;
}

/* ==========================================================================
 * RTKit MTP Endpoint Bring-Up State Machine (iop,ascwrap-v6)
 * ========================================================================== */

static inline uint64_t asc_mbox_base(const asi_dockchannel_mtp_t *ctx)
{
    uint64_t off = ctx->cfg.asc_mbox_offset
                       ? ctx->cfg.asc_mbox_offset
                       : ASI_ASC_MBOX_OFFSET_DEFAULT;
    return ctx->cfg.asc_base + off;
}

static bool asc_can_send(const asi_dockchannel_mtp_t *ctx)
{
    uint64_t mbox = asc_mbox_base(ctx);
    uint32_t ctrl = dc_rd32(ctx, mbox + ASI_ASC_MBOX_A2I_CONTROL);
    return (ctrl & ASI_ASC_MBOX_CTRL_FULL) == 0u;
}

static bool asc_can_recv(const asi_dockchannel_mtp_t *ctx)
{
    uint64_t mbox = asc_mbox_base(ctx);
    uint32_t ctrl = dc_rd32(ctx, mbox + ASI_ASC_MBOX_I2A_CONTROL);
    return (ctrl & ASI_ASC_MBOX_CTRL_EMPTY) == 0u;
}

static asi_status_t asc_send_msg(asi_dockchannel_mtp_t *ctx, uint8_t ep, uint64_t msg0)
{
    uint64_t mbox = asc_mbox_base(ctx);

    if (!asc_can_send(ctx)) {
        return ASI_ERR_FULL;
    }
    dc_wr64(ctx, mbox + ASI_ASC_MBOX_A2I_SEND0, msg0);
    dc_wr64(ctx, mbox + ASI_ASC_MBOX_A2I_SEND1, (uint64_t)ep);
    ctx->rtkit.msgs_tx++;
    return ASI_OK;
}

static asi_status_t asc_recv_msg(asi_dockchannel_mtp_t *ctx, uint8_t *out_ep, uint64_t *out_msg0)
{
    uint64_t mbox = asc_mbox_base(ctx);

    if (!asc_can_recv(ctx)) {
        return ASI_ERR_EMPTY;
    }
    *out_msg0 = dc_rd64(ctx, mbox + ASI_ASC_MBOX_I2A_RECV0);
    *out_ep   = (uint8_t)(dc_rd64(ctx, mbox + ASI_ASC_MBOX_I2A_RECV1) & 0xFFu);
    ctx->rtkit.msgs_rx++;
    return ASI_OK;
}

static inline uint64_t rtkit_mgmt_msg(uint8_t type, uint64_t payload)
{
    return (((uint64_t)type & ASI_RTKIT_MGMT_TYPE_MASK) << ASI_RTKIT_MGMT_TYPE_SHIFT) | payload;
}

asi_status_t asi_rtkit_mtp_start(asi_dockchannel_mtp_t *ctx)
{
    uint32_t cpu_ctrl;
    asi_status_t st;

    if (!ctx) {
        return ASI_ERR_ARG;
    }
    asi_memzero(&ctx->rtkit, sizeof(ctx->rtkit));
    ctx->rtkit.mtp_ep = ctx->cfg.mtp_app_ep ? ctx->cfg.mtp_app_ep : ASI_RTKIT_EP_MTP_DEFAULT;

    if (ctx->cfg.asc_base == 0u) {
        /* RTKit managed externally (e.g., bootloader/firmware already brought up MTP) */
        ctx->rtkit.state = ASI_RTKIT_STATE_READY;
        ctx->rtkit.iop_power = ASI_RTKIT_PWR_ON;
        return ASI_OK;
    }
    if (!ctx->cfg.mmio.read32 || !ctx->cfg.mmio.write32) {
        ctx->rtkit.state = ASI_RTKIT_STATE_ERROR;
        return ASI_ERR_ARG;
    }

    /* Start ASC CPU core if not already running */
    cpu_ctrl = dc_rd32(ctx, ctx->cfg.asc_base + ASI_ASC_CPU_CONTROL);
    if ((cpu_ctrl & ASI_ASC_CPU_CONTROL_START) == 0u) {
        dc_wr32(ctx, ctx->cfg.asc_base + ASI_ASC_CPU_CONTROL,
                cpu_ctrl | ASI_ASC_CPU_CONTROL_START);
    }

    /* Send IOP_PWR_STATE(INIT) wakeup on EP 0 */
    st = asc_send_msg(ctx, ASI_RTKIT_EP_MGMT,
                      rtkit_mgmt_msg(ASI_RTKIT_MGMT_IOP_PWR_STATE, ASI_RTKIT_PWR_INIT));
    if (st != ASI_OK) {
        ctx->rtkit.state = ASI_RTKIT_STATE_ERROR;
        return st;
    }

    ctx->rtkit.state = ASI_RTKIT_STATE_WAIT_HELLO;
    return ASI_OK;
}

asi_status_t asi_rtkit_mtp_step(asi_dockchannel_mtp_t *ctx)
{
    uint8_t ep = 0u;
    uint64_t msg0 = 0u;
    uint8_t msg_type;
    asi_status_t st;

    if (!ctx) {
        return ASI_ERR_ARG;
    }
    if (ctx->rtkit.state == ASI_RTKIT_STATE_READY) {
        return ASI_COMPLETE;
    }
    if (ctx->rtkit.state == ASI_RTKIT_STATE_CRASHED ||
        ctx->rtkit.state == ASI_RTKIT_STATE_ERROR) {
        return ASI_ERR_STATE;
    }
    if (ctx->cfg.asc_base == 0u || !ctx->cfg.mmio.read32 || !ctx->cfg.mmio.write32) {
        return ASI_ERR_ARG;
    }

    /* If we are in START_EPS state, emit START_EP messages + IOP_PWR_ON */
    if (ctx->rtkit.state == ASI_RTKIT_STATE_START_EPS) {
        static const uint8_t k_sys_eps[] = {
            ASI_RTKIT_EP_CRASHLOG,
            ASI_RTKIT_EP_SYSLOG,
            ASI_RTKIT_EP_DEBUG,
            ASI_RTKIT_EP_IOREPORT,
            ASI_RTKIT_EP_OSLOG
        };

        for (size_t i = 0; i < sizeof(k_sys_eps); ++i) {
            uint8_t sep = k_sys_eps[i];
            if ((ctx->rtkit.sys_ep_bitmap & (1ULL << sep)) != 0u) {
                uint64_t body = ASI_RTKIT_START_EP_FLAG | ((uint64_t)sep << 32);
                st = asc_send_msg(ctx, ASI_RTKIT_EP_MGMT,
                                  rtkit_mgmt_msg(ASI_RTKIT_MGMT_START_EP, body));
                if (st != ASI_OK) {
                    return st;
                }
            }
        }

        /* Start MTP application endpoint (e.g. 0x20) */
        {
            uint64_t body = ASI_RTKIT_START_EP_FLAG | ((uint64_t)ctx->rtkit.mtp_ep << 32);
            st = asc_send_msg(ctx, ASI_RTKIT_EP_MGMT,
                              rtkit_mgmt_msg(ASI_RTKIT_MGMT_START_EP, body));
            if (st != ASI_OK) {
                return st;
            }
        }

        /* Request IOP power ON */
        st = asc_send_msg(ctx, ASI_RTKIT_EP_MGMT,
                          rtkit_mgmt_msg(ASI_RTKIT_MGMT_IOP_PWR_STATE, ASI_RTKIT_PWR_ON));
        if (st != ASI_OK) {
            return st;
        }
        ctx->rtkit.state = ASI_RTKIT_STATE_WAIT_IOP_PWR;
        return ASI_OK;
    }

    /* Poll I2A mailbox */
    st = asc_recv_msg(ctx, &ep, &msg0);
    if (st == ASI_ERR_EMPTY) {
        return ASI_OK;
    }
    if (st != ASI_OK) {
        return st;
    }

    if (ep == ASI_RTKIT_EP_CRASHLOG) {
        ctx->rtkit.state = ASI_RTKIT_STATE_CRASHED;
        return ASI_ERR_PROTO;
    }
    if (ep != ASI_RTKIT_EP_MGMT) {
        /* Ignore non-mgmt chatter during boot */
        return ASI_OK;
    }

    msg_type = (uint8_t)((msg0 >> ASI_RTKIT_MGMT_TYPE_SHIFT) & ASI_RTKIT_MGMT_TYPE_MASK);

    switch (ctx->rtkit.state) {
    case ASI_RTKIT_STATE_WAIT_HELLO: {
        uint16_t min_ver;
        uint16_t max_ver;
        uint16_t want_ver;
        uint64_t reply;

        if (msg_type != ASI_RTKIT_MGMT_HELLO) {
            return ASI_ERR_PROTO;
        }
        min_ver = (uint16_t)(msg0 & 0xFFFFu);
        max_ver = (uint16_t)((msg0 >> 16) & 0xFFFFu);
        if (min_ver > ASI_RTKIT_MAX_VERSION || max_ver < ASI_RTKIT_MIN_VERSION) {
            ctx->rtkit.state = ASI_RTKIT_STATE_ERROR;
            return ASI_ERR_PROTO;
        }
        want_ver = (max_ver < ASI_RTKIT_MAX_VERSION) ? max_ver : ASI_RTKIT_MAX_VERSION;
        ctx->rtkit.negotiated_ver = want_ver;

        reply = rtkit_mgmt_msg(ASI_RTKIT_MGMT_HELLO_ACK,
                               (uint64_t)want_ver | ((uint64_t)want_ver << 16));
        st = asc_send_msg(ctx, ASI_RTKIT_EP_MGMT, reply);
        if (st != ASI_OK) {
            return st;
        }
        ctx->rtkit.state = ASI_RTKIT_STATE_WAIT_EPMAP;
        return ASI_OK;
    }

    case ASI_RTKIT_STATE_WAIT_EPMAP: {
        uint32_t bitmap;
        uint32_t base;
        bool done;
        uint64_t reply;

        if (msg_type != ASI_RTKIT_MGMT_EPMAP) {
            return ASI_ERR_PROTO;
        }
        bitmap = (uint32_t)(msg0 & 0xFFFFFFFFu);
        base   = (uint32_t)((msg0 >> 32) & 0x7u);
        done   = (msg0 & ASI_RTKIT_EPMAP_DONE) != 0u;

        if (base == 0u) {
            ctx->rtkit.sys_ep_bitmap |= (uint64_t)bitmap;
        } else if (base == 1u) {
            ctx->rtkit.app_ep_bitmap |= (uint64_t)bitmap;
            /* Auto-select first advertised app endpoint if configured as 0 */
            if (ctx->cfg.mtp_app_ep == 0u && bitmap != 0u) {
                for (uint8_t b = 0u; b < 32u; ++b) {
                    if ((bitmap & (1u << b)) != 0u) {
                        ctx->rtkit.mtp_ep = (uint8_t)(32u + b);
                        break;
                    }
                }
            }
        }

        reply = rtkit_mgmt_msg(ASI_RTKIT_MGMT_EPMAP_REPLY,
                               ((uint64_t)base << 32) |
                               (done ? ASI_RTKIT_EPMAP_DONE : ASI_RTKIT_EPMAP_REPLY_MORE));
        st = asc_send_msg(ctx, ASI_RTKIT_EP_MGMT, reply);
        if (st != ASI_OK) {
            return st;
        }
        if (done) {
            ctx->rtkit.state = ASI_RTKIT_STATE_START_EPS;
        }
        return ASI_OK;
    }

    case ASI_RTKIT_STATE_WAIT_IOP_PWR: {
        if (msg_type != ASI_RTKIT_MGMT_IOP_PWR_ACK) {
            return ASI_OK;
        }
        ctx->rtkit.iop_power = (uint32_t)(msg0 & 0xFFFFu);
        if (ctx->rtkit.iop_power == ASI_RTKIT_PWR_ON) {
            ctx->rtkit.state = ASI_RTKIT_STATE_READY;
            return ASI_COMPLETE;
        }
        return ASI_OK;
    }

    default:
        return ASI_ERR_STATE;
    }
}

bool asi_rtkit_mtp_is_ready(const asi_dockchannel_mtp_t *ctx)
{
    return ctx && ctx->rtkit.state == ASI_RTKIT_STATE_READY;
}

/* ==========================================================================
 * Streaming RX State Machine & Unified Transport Vtable
 * ========================================================================== */

static void dc_rx_reset(asi_dockchannel_mtp_t *ctx)
{
    ctx->rx_phase = ASI_DC_RX_SEEK_MAGIC;
    ctx->hdr_pos = 0u;
    ctx->payload_pos = 0u;
    ctx->crc_pos = 0u;
    asi_memzero(&ctx->cur_hdr, sizeof(ctx->cur_hdr));
}

static asi_status_t dc_mtp_v_init(void *impl)
{
    asi_dockchannel_mtp_t *ctx = (asi_dockchannel_mtp_t *)impl;
    asi_status_t st;

    if (!ctx || !ctx->cfg.mmio.read32 || !ctx->cfg.mmio.write32) {
        return ASI_ERR_ARG;
    }

    dc_rx_reset(ctx);
    ctx->tx_seq = 0u;
    ctx->rx_packets = 0u;
    ctx->tx_packets = 0u;
    ctx->crc_errors = 0u;
    ctx->resync_count = 0u;

    /* Program DockChannel FIFO thresholds and unmask RX IRQ */
    if (ctx->cfg.cfg_base != 0u) {
        dc_wr32(ctx, ctx->cfg.cfg_base + ASI_DC_CFG_TX_THRESH,
                ctx->cfg.tx_threshold ? ctx->cfg.tx_threshold : 4u);
        dc_wr32(ctx, ctx->cfg.cfg_base + ASI_DC_CFG_RX_THRESH,
                ctx->cfg.rx_threshold ? ctx->cfg.rx_threshold : 1u);
    }

    /* Clear any stale IRQ flags and enable RX watermark interrupt */
    (void)asi_dc_irq_read_and_ack(ctx);
    asi_dc_irq_set_mask(ctx, ASI_DC_IRQ_RX);

    /* Kick off RTKit MTP bring-up if ASC is configured */
    st = asi_rtkit_mtp_start(ctx);
    if (st != ASI_OK) {
        return st;
    }

    ctx->initialized = true;
    return ASI_OK;
}

static asi_status_t dc_mtp_v_poll_rx(void *impl, asi_rx_event_t *out_event)
{
    asi_dockchannel_mtp_t *ctx = (asi_dockchannel_mtp_t *)impl;
    size_t budget = ASI_DC_POLL_MAX_BYTES;

    if (!ctx || !out_event) {
        return ASI_ERR_ARG;
    }
    if (!ctx->initialized) {
        return ASI_ERR_STATE;
    }
    if (asi_dc_fifo_rx_count(ctx) == 0u) {
        return ASI_ERR_EMPTY;
    }

    while (budget > 0u && asi_dc_fifo_rx_count(ctx) > 0u) {
        switch (ctx->rx_phase) {
        case ASI_DC_RX_SEEK_MAGIC: {
            uint8_t byte = 0u;
            if (asi_dc_fifo_read(ctx, &byte, 1u) != 1u) {
                return ASI_OK;
            }
            budget--;
            if (ctx->hdr_pos == 0u) {
                if (byte == (uint8_t)(ASI_DCHID_MAGIC & 0xFFu)) {
                    ctx->hdr_buf[0] = byte;
                    ctx->hdr_pos = 1u;
                } else {
                    ctx->resync_count++;
                }
            } else {
                if (byte == (uint8_t)((ASI_DCHID_MAGIC >> 8) & 0xFFu)) {
                    ctx->hdr_buf[1] = byte;
                    ctx->hdr_pos = 2u;
                    ctx->rx_phase = ASI_DC_RX_HDR_REST;
                } else if (byte == (uint8_t)(ASI_DCHID_MAGIC & 0xFFu)) {
                    ctx->hdr_buf[0] = byte;
                    ctx->hdr_pos = 1u;
                    ctx->resync_count++;
                } else {
                    ctx->hdr_pos = 0u;
                    ctx->resync_count++;
                }
            }
            break;
        }

        case ASI_DC_RX_HDR_REST: {
            size_t need = ASI_DCHID_HDR_SIZE - ctx->hdr_pos;
            size_t got = asi_dc_fifo_read(ctx, ctx->hdr_buf + ctx->hdr_pos, need);
            if (got == 0u) {
                return ASI_OK;
            }
            budget = (got >= budget) ? 0u : (budget - got);
            ctx->hdr_pos += got;
            if (ctx->hdr_pos < ASI_DCHID_HDR_SIZE) {
                return ASI_OK;
            }
            if (!dchid_hdr_parse(ctx->hdr_buf, &ctx->cur_hdr)) {
                ctx->resync_count++;
                dc_rx_reset(ctx);
                return ASI_ERR_PROTO;
            }
            ctx->payload_pos = 0u;
            ctx->crc_pos = 0u;
            ctx->rx_phase = (ctx->cur_hdr.length > 0u)
                                ? ASI_DC_RX_PAYLOAD
                                : ASI_DC_RX_CRC;
            break;
        }

        case ASI_DC_RX_PAYLOAD: {
            size_t need = (size_t)ctx->cur_hdr.length - ctx->payload_pos;
            size_t got = asi_dc_fifo_read(ctx, ctx->payload_buf + ctx->payload_pos, need);
            if (got == 0u) {
                return ASI_OK;
            }
            budget = (got >= budget) ? 0u : (budget - got);
            ctx->payload_pos += got;
            if (ctx->payload_pos < (size_t)ctx->cur_hdr.length) {
                return ASI_OK;
            }
            ctx->rx_phase = ASI_DC_RX_CRC;
            break;
        }

        case ASI_DC_RX_CRC: {
            size_t need = ASI_DCHID_CRC_SIZE - ctx->crc_pos;
            size_t got = asi_dc_fifo_read(ctx, ctx->crc_buf + ctx->crc_pos, need);
            if (got == 0u) {
                return ASI_OK;
            }
            budget = (got >= budget) ? 0u : (budget - got);
            ctx->crc_pos += got;
            if (ctx->crc_pos < ASI_DCHID_CRC_SIZE) {
                return ASI_OK;
            }

            {
                uint32_t crc = asi_crc32_ieee(0u, ctx->hdr_buf, ASI_DCHID_HDR_SIZE);
                if (ctx->cur_hdr.length > 0u) {
                    crc = asi_crc32_ieee(crc, ctx->payload_buf, ctx->cur_hdr.length);
                }
                uint32_t wire_crc = asi_get_le32(ctx->crc_buf);
                if (crc != wire_crc) {
                    ctx->crc_errors++;
                    dc_rx_reset(ctx);
                    return ASI_ERR_CRC;
                }
            }

            asi_memzero(out_event, sizeof(*out_event));
            out_event->subdev    = asi_dchid_subdev_decode(ctx->cur_hdr.subdev);
            out_event->msg_type  = ctx->cur_hdr.msg_type;
            out_event->report_id = ctx->cur_hdr.report_id;
            out_event->flags     = ctx->cur_hdr.flags;
            out_event->length    = (uint16_t)ctx->cur_hdr.length;
            if (ctx->cur_hdr.length > 0u) {
                asi_memcpy(out_event->payload, ctx->payload_buf, ctx->cur_hdr.length);
            }

            ctx->rx_packets++;
            dc_rx_reset(ctx);
            return ASI_COMPLETE;
        }
        }
    }

    /* If we exhausted the per-call byte budget while still seeking magic,
     * report ASI_ERR_PROTO so a stuck/noisy FIFO can never livelock CPU. */
    if (budget == 0u && ctx->rx_phase == ASI_DC_RX_SEEK_MAGIC) {
        dc_rx_reset(ctx);
        return ASI_ERR_PROTO;
    }

    return ASI_OK;
}

static asi_status_t dc_mtp_v_send_tx(void *impl, asi_subdev_t subdev,
                                     uint8_t msg_type, const uint8_t *data,
                                     size_t len)
{
    asi_dockchannel_mtp_t *ctx = (asi_dockchannel_mtp_t *)impl;
    size_t frame_len = 0u;
    size_t written;
    uint8_t wire_subdev;
    uint8_t report_id;
    asi_status_t st;

    if (!ctx || (len > 0u && !data)) {
        return ASI_ERR_ARG;
    }
    if (!ctx->initialized) {
        return ASI_ERR_STATE;
    }
    if (len > ASI_DCHID_MAX_PAYLOAD) {
        return ASI_ERR_LENGTH;
    }

    wire_subdev = asi_dchid_subdev_encode(subdev);
    report_id   = (len > 0u) ? data[0] : 0u;
    st = asi_dchid_packet_encode(wire_subdev, msg_type, report_id, 0u,
                                 ++ctx->tx_seq, data, (uint32_t)len,
                                 ctx->tx_frame_buf, sizeof(ctx->tx_frame_buf),
                                 &frame_len);
    if (st != ASI_OK) {
        return st;
    }

    if (asi_dc_fifo_tx_free(ctx) < (uint32_t)frame_len) {
        return ASI_ERR_FULL;
    }

    written = asi_dc_fifo_write(ctx, ctx->tx_frame_buf, frame_len);
    if (written != frame_len) {
        return ASI_ERR_FULL;
    }

    ctx->tx_packets++;
    return ASI_OK;
}

static asi_status_t dc_mtp_v_ack_irq(void *impl, uint32_t *out_irq_status)
{
    asi_dockchannel_mtp_t *ctx = (asi_dockchannel_mtp_t *)impl;
    uint32_t flags;

    if (!ctx) {
        return ASI_ERR_ARG;
    }
    flags = asi_dc_irq_read_and_ack(ctx);
    if (out_irq_status) {
        *out_irq_status = flags;
    }
    return ASI_OK;
}

static asi_status_t dc_mtp_v_reset(void *impl)
{
    asi_dockchannel_mtp_t *ctx = (asi_dockchannel_mtp_t *)impl;
    uint8_t drain[64];
    size_t drained = 0u;

    if (!ctx) {
        return ASI_ERR_ARG;
    }
    dc_rx_reset(ctx);
    /* Bounded drain of stale RX FIFO bytes so a stuck FIFO can never livelock */
    while (drained < ASI_DC_RESET_MAX_DRAIN_BYTES && asi_dc_fifo_rx_count(ctx) > 0u) {
        size_t chunk = ASI_DC_RESET_MAX_DRAIN_BYTES - drained;
        if (chunk > sizeof(drain)) {
            chunk = sizeof(drain);
        }
        size_t got = asi_dc_fifo_read(ctx, drain, chunk);
        if (got == 0u) {
            break;
        }
        drained += got;
    }
    (void)asi_dc_irq_read_and_ack(ctx);
    return ASI_OK;
}

static const asi_transport_ops_t k_dc_mtp_ops = {
    .init    = dc_mtp_v_init,
    .poll_rx = dc_mtp_v_poll_rx,
    .send_tx = dc_mtp_v_send_tx,
    .ack_irq = dc_mtp_v_ack_irq,
    .reset   = dc_mtp_v_reset
};

asi_status_t asi_dockchannel_mtp_transport_bind(asi_dockchannel_mtp_t *ctx,
                                                const asi_dockchannel_cfg_t *cfg,
                                                asi_transport_t *out_transport)
{
    if (!ctx || !cfg || !cfg->mmio.read32 || !cfg->mmio.write32 || !out_transport) {
        return ASI_ERR_ARG;
    }

    asi_memzero(ctx, sizeof(*ctx));
    ctx->cfg = *cfg;
    dc_rx_reset(ctx);

    out_transport->kind = ASI_TRANSPORT_DOCKCHANNEL_MTP;
    out_transport->ops  = &k_dc_mtp_ops;
    out_transport->impl = ctx;
    return ASI_OK;
}

asi_status_t asi_dchid_build_real_led_packet_ex(uint8_t iface_id,
                                                uint8_t seq,
                                                uint8_t led_mask,
                                                uint8_t out_pkt[ASI_REAL_DCHID_LED_PKT_SIZE])
{
    uint32_t sum = 0u;

    if (!out_pkt || iface_id >= ASI_REAL_DCHID_MAX_IFACES) {
        return ASI_ERR_ARG;
    }

    asi_memzero(out_pkt, ASI_REAL_DCHID_LED_PKT_SIZE);

    /* 8-byte real DockChannel-HID outer header (Asahi Linux dockchannel-hid.c):
     *   [0]=hdr_len (8), [1]=channel (0x11 CMD), [2..3]=pkt_len (12 LE),
     *   [4]=seq, [5]=iface_id (2 KEYBOARD on J413), [6..7]=0 */
    out_pkt[0] = 8u;
    out_pkt[1] = ASI_REAL_DCHID_CH_CMD;
    asi_put_le16(out_pkt + 2u, 12u);
    out_pkt[4] = seq;
    out_pkt[5] = iface_id;

    /* 8-byte sub-header:
     *   [8]=flags (0x40 = (HID_OUTPUT_REPORT=1 << 6) | REQ_SET_REPORT=0),
     *   [9]=0, [10..11]=sub_len (2 LE), [12..15]=retcode (0) */
    out_pkt[8] = ASI_REAL_DCHID_FLAGS_SET_OUTPUT;
    asi_put_le16(out_pkt + 10u, 2u);

    /* 4-byte aligned HID output report payload: [0]=Report ID 0x01, [1]=LED mask */
    out_pkt[16] = 0x01u;
    out_pkt[17] = (uint8_t)(led_mask & 0x1Fu);

    /* Trailing 32-bit word checksum so sum of all 6 LE32 words == 0xFFFFFFFF */
    for (size_t i = 0u; i < 20u; i += 4u) {
        sum += asi_get_le32(out_pkt + i);
    }
    asi_put_le32(out_pkt + 20u, 0xFFFFFFFFu - sum);
    return ASI_OK;
}

asi_status_t asi_dchid_build_real_led_packet(uint8_t led_mask,
                                             uint8_t out_pkt[ASI_REAL_DCHID_LED_PKT_SIZE])
{
    return asi_dchid_build_real_led_packet_ex(ASI_REAL_DCHID_IF_KBD, 0u,
                                              led_mask, out_pkt);
}

asi_status_t asi_real_dc_tx_write_packet(const asi_mmio_ops_t *mmio,
                                         uint64_t data_base,
                                         const uint8_t *pkt,
                                         size_t pkt_len)
{
    uint32_t tx_free;

    if (!mmio || !mmio->read32 || !mmio->write32 || !pkt ||
        pkt_len == 0u || (pkt_len & 3u) != 0u) {
        return ASI_ERR_ARG;
    }

    tx_free = mmio->read32(mmio->ctx, data_base + ASI_REAL_DC_DATA_TX_FREE);
    if (tx_free == 0xFFFFFFFFu || tx_free < (uint32_t)pkt_len) {
        return ASI_ERR_FULL;
    }

    for (size_t off = 0u; off < pkt_len; off += 4u) {
        mmio->write32(mmio->ctx, data_base + ASI_REAL_DC_DATA_TX32,
                      asi_get_le32(pkt + off));
    }
    return ASI_OK;
}

bool asi_dchid_is_real_led_ack(const asi_real_dchid_pkt_t *pkt,
                               uint8_t kbd_iface)
{
    return pkt != NULL &&
           pkt->channel == ASI_REAL_DCHID_CH_CMD &&
           pkt->iface == kbd_iface &&
           pkt->sub_flags == ASI_REAL_DCHID_FLAGS_SET_OUTPUT &&
           pkt->sub_len >= 1u &&
           pkt->payload != NULL &&
           pkt->payload[0] == 0x01u;
}

asi_status_t asi_dchid_build_real_get_feature_packet(uint8_t iface_id,
                                                     uint8_t report_id,
                                                     uint8_t seq,
                                                     uint8_t out_pkt[ASI_REAL_DCHID_CMD_PKT_SIZE])
{
    uint32_t sum = 0u;

    if (!out_pkt || iface_id >= ASI_REAL_DCHID_MAX_IFACES) {
        return ASI_ERR_ARG;
    }

    asi_memzero(out_pkt, ASI_REAL_DCHID_CMD_PKT_SIZE);

    /* 8-byte outer header: hdr_len=8, channel=0x11 CMD, length=12 (8 sub + 4 aligned pay) */
    out_pkt[0] = 8u;
    out_pkt[1] = ASI_REAL_DCHID_CH_CMD;
    asi_put_le16(out_pkt + 2u, 12u);
    out_pkt[4] = seq;
    out_pkt[5] = iface_id;

    /* 8-byte sub-header: flags=(HID_FEATURE_REPORT<<6)|REQ_GET_REPORT (0x81), length=1 */
    out_pkt[8] = ASI_REAL_DCHID_FLAGS_GET_FEATURE;
    asi_put_le16(out_pkt + 10u, 1u);

    /* 4-byte padded payload: [0]=report_id */
    out_pkt[16] = report_id;

    for (size_t i = 0u; i < 20u; i += 4u) {
        sum += asi_get_le32(out_pkt + i);
    }
    asi_put_le32(out_pkt + 20u, 0xFFFFFFFFu - sum);
    return ASI_OK;
}

void asi_d9_calib_init(asi_d9_calib_state_t *st)
{
    if (!st) {
        return;
    }
    asi_memzero(st, sizeof(*st));
}

void asi_d9_calib_on_d0_entry(asi_d9_calib_state_t *st)
{
    if (!st) {
        return;
    }
    if (!st->dims_from_d9) {
        st->deferred_sent     = false;
        st->deferred_attempts = 0u;
    }
}

void asi_d9_calib_mark_applied(asi_d9_calib_state_t *st)
{
    if (!st) {
        return;
    }
    st->dims_from_d9 = true;
}

asi_status_t asi_d9_calib_try_send_deferred(asi_d9_calib_state_t *st,
                                            const asi_mmio_ops_t *mmio,
                                            uint64_t data_base)
{
    uint8_t pkt[ASI_REAL_DCHID_CMD_PKT_SIZE];
    uint32_t tx_free;
    asi_status_t wr_st;

    if (!st || !mmio || !mmio->read32 || !mmio->write32) {
        return ASI_ERR_ARG;
    }
    if (st->dims_from_d9 || st->deferred_sent) {
        return ASI_OK;
    }
    if (st->deferred_attempts >= ASI_DC_D9_DEFERRED_MAX_ATTEMPTS) {
        return ASI_ERR_FULL;
    }

    tx_free = mmio->read32(mmio->ctx, data_base + ASI_REAL_DC_DATA_TX_FREE);
    if (tx_free == 0u || tx_free == 0xFFFFFFFFu ||
        tx_free < (uint32_t)ASI_REAL_DCHID_CMD_PKT_SIZE) {
        st->deferred_attempts++;
        return ASI_ERR_FULL;
    }

    wr_st = asi_dchid_build_real_get_feature_packet(
        ASI_REAL_DCHID_IF_MT, 0xD9u, st->tx_seq, pkt);
    if (wr_st != ASI_OK) {
        return wr_st;
    }

    wr_st = asi_real_dc_tx_write_packet(mmio, data_base, pkt, sizeof(pkt));
    if (wr_st != ASI_OK) {
        st->deferred_attempts++;
        return wr_st;
    }

    st->tx_seq        = (uint8_t)(st->tx_seq + 1u);
    st->deferred_sent = true;
    return ASI_COMPLETE;
}

static uint32_t real_dchid_sum_words(const uint8_t *buf, size_t len)
{
    uint32_t sum = 0u;
    for (size_t i = 0u; i + 4u <= len; i += 4u) {
        sum += asi_get_le32(buf + i);
    }
    return sum;
}

void asi_real_dchid_rx_reset(asi_real_dchid_rx_t *rx)
{
    if (!rx) {
        return;
    }
    rx->hdr_pos    = 0u;
    rx->body_pos   = 0u;
    rx->body_need  = 0u;
    rx->pkt_len    = 0u;
    rx->channel    = 0u;
    rx->seq        = 0u;
    rx->iface      = 0u;
    rx->replay_pos = 0u;
    rx->replay_len = 0u;
}

static bool real_dchid_hdr_valid(const uint8_t hdr[8])
{
    uint8_t  ch      = hdr[1];
    uint16_t pkt_len = asi_get_le16(hdr + 2u);
    uint8_t  iface   = hdr[5];
    return hdr[0] == 8u &&
           (ch == ASI_REAL_DCHID_CH_CMD || ch == ASI_REAL_DCHID_CH_REPORT) &&
           iface < ASI_REAL_DCHID_MAX_IFACES &&
           hdr[6] == 0u &&
           hdr[7] == 0u &&
           pkt_len >= 8u &&
           (pkt_len & 3u) == 0u &&
           ((uint32_t)pkt_len + 4u) <= ASI_REAL_DCHID_RX_BUF_SIZE;
}

static void real_dchid_trim_hdr_candidates(asi_real_dchid_rx_t *rx)
{
    while (rx->hdr_pos > 0u) {
        bool keep = (rx->hdr[0] == 8u);
        if (keep && rx->hdr_pos >= 2u &&
            rx->hdr[1] != ASI_REAL_DCHID_CH_CMD &&
            rx->hdr[1] != ASI_REAL_DCHID_CH_REPORT) {
            keep = false;
        }
        if (keep && rx->hdr_pos >= 4u) {
            uint16_t pl = asi_get_le16(rx->hdr + 2u);
            if (pl < 8u || (pl & 3u) != 0u ||
                ((uint32_t)pl + 4u) > ASI_REAL_DCHID_RX_BUF_SIZE) {
                keep = false;
            }
        }
        if (keep && rx->hdr_pos >= 6u &&
            rx->hdr[5] >= ASI_REAL_DCHID_MAX_IFACES) {
            keep = false;
        }
        if (keep && rx->hdr_pos >= 7u && rx->hdr[6] != 0u) {
            keep = false;
        }
        if (keep) {
            break;
        }
        for (uint32_t k = 0u; k + 1u < rx->hdr_pos; ++k) {
            rx->hdr[k] = rx->hdr[k + 1u];
        }
        rx->hdr_pos--;
    }
}

static void real_dchid_prepend_rescan(asi_real_dchid_rx_t *rx)
{
    uint32_t rem    = (rx->replay_len >= rx->replay_pos) ? (rx->replay_len - rx->replay_pos) : 0u;
    uint32_t prefix = 7u + rx->body_need;
    uint32_t cap    = (uint32_t)sizeof(rx->replay);

    if (prefix > cap) {
        prefix = cap;
    }
    if (rem > cap - prefix) {
        rem = cap - prefix;
    }
    if (rem > 0u) {
        if (prefix > rx->replay_pos) {
            for (uint32_t i = rem; i > 0u; --i) {
                rx->replay[prefix + i - 1u] = rx->replay[rx->replay_pos + i - 1u];
            }
        } else if (prefix < rx->replay_pos) {
            for (uint32_t i = 0u; i < rem; ++i) {
                rx->replay[prefix + i] = rx->replay[rx->replay_pos + i];
            }
        }
    }
    for (uint32_t i = 0u; i < 7u && i < prefix; ++i) {
        rx->replay[i] = rx->hdr[1u + i];
    }
    if (prefix > 7u) {
        asi_memcpy(rx->replay + 7u, rx->body, (size_t)(prefix - 7u));
    }
    rx->replay_pos = 0u;
    rx->replay_len = prefix + rem;
    rx->hdr_pos    = 0u;
    rx->body_pos   = 0u;
    rx->body_need  = 0u;
    rx->pkt_len    = 0u;
    rx->channel    = 0u;
    rx->seq        = 0u;
    rx->iface      = 0u;
}

asi_status_t asi_real_dchid_rx_feed(asi_real_dchid_rx_t *rx,
                                    const uint8_t *src, size_t src_len,
                                    size_t *out_consumed,
                                    asi_real_dchid_pkt_t *out_pkt)
{
    size_t pos = 0u;
    bool   had_crc_err = false;
    bool   rescan_only = false;

    if (!rx || (!src && src_len > 0u) || !out_consumed || !out_pkt) {
        return ASI_ERR_ARG;
    }
    *out_consumed = 0u;
    asi_memzero(out_pkt, sizeof(*out_pkt));

    for (;;) {
        bool have_replay = (rx->replay_pos < rx->replay_len);
        if (!have_replay && (rescan_only || pos >= src_len)) {
            if (had_crc_err && rx->body_need == 0u) {
                real_dchid_trim_hdr_candidates(rx);
            }
            break;
        }

        if (rx->body_need == 0u) {
            /* Phase 1: collect and validate 8-byte outer DockChannel-HID header */
            bool from_replay = have_replay;
            while (rx->hdr_pos < 8u) {
                if (rx->replay_pos < rx->replay_len) {
                    rx->hdr[rx->hdr_pos++] = rx->replay[rx->replay_pos++];
                    from_replay = true;
                } else if (!rescan_only && pos < src_len) {
                    rx->hdr[rx->hdr_pos++] = src[pos++];
                    from_replay = false;
                } else {
                    break;
                }
            }
            if (rx->hdr_pos < 8u) {
                if (had_crc_err) {
                    real_dchid_trim_hdr_candidates(rx);
                }
                break;
            }

            if (!real_dchid_hdr_valid(rx->hdr)) {
                /* Slide header window by 1 byte to resync without flushing FIFO */
                for (uint32_t k = 0u; k < 7u; ++k) {
                    rx->hdr[k] = rx->hdr[k + 1u];
                }
                rx->hdr_pos = 7u;
                if (!from_replay) {
                    rx->resync_count++;
                }
                continue;
            }

            rx->channel   = rx->hdr[1];
            rx->pkt_len   = asi_get_le16(rx->hdr + 2u);
            rx->seq       = rx->hdr[4];
            rx->iface     = rx->hdr[5];
            rx->body_pos  = 0u;
            rx->body_need = (uint32_t)rx->pkt_len + 4u;
        }

        /* Phase 2: collect body + 4-byte ones'-complement checksum */
        while (rx->body_pos < rx->body_need) {
            size_t need_left = (size_t)(rx->body_need - rx->body_pos);
            if (rx->replay_pos < rx->replay_len) {
                size_t avail = (size_t)(rx->replay_len - rx->replay_pos);
                size_t take  = (avail < need_left) ? avail : need_left;
                asi_memcpy(rx->body + rx->body_pos, rx->replay + rx->replay_pos, take);
                rx->body_pos   += (uint32_t)take;
                rx->replay_pos += (uint32_t)take;
            } else if (!rescan_only && pos < src_len) {
                size_t avail = src_len - pos;
                size_t take  = (avail < need_left) ? avail : need_left;
                asi_memcpy(rx->body + rx->body_pos, src + pos, take);
                rx->body_pos += (uint32_t)take;
                pos          += take;
            } else {
                break;
            }
        }

        if (rx->body_pos < rx->body_need) {
            break;
        }

        {
            uint32_t csum = real_dchid_sum_words(rx->hdr, 8u) +
                            real_dchid_sum_words(rx->body, (size_t)rx->body_need);
            uint16_t pkt_len = rx->pkt_len;
            uint8_t  channel = rx->channel;
            uint8_t  seq     = rx->seq;
            uint8_t  iface   = rx->iface;

            if (csum != 0xFFFFFFFFu) {
                if (!had_crc_err) {
                    rx->checksum_errors++;
                }
                had_crc_err = true;
                /* Rescan hdr[1..7] + body[0..body_need-1] instead of discarding them */
                real_dchid_prepend_rescan(rx);
                rescan_only = true;
                continue;
            }

            {
                uint8_t  sub_flags = rx->body[0];
                uint16_t sub_len   = asi_get_le16(rx->body + 2u);
                uint32_t retcode   = asi_get_le32(rx->body + 4u);

                /* Reset active frame state while preserving any queued replay bytes */
                rx->hdr_pos   = 0u;
                rx->body_pos  = 0u;
                rx->body_need = 0u;
                rx->pkt_len   = 0u;
                rx->channel   = 0u;
                rx->seq       = 0u;
                rx->iface     = 0u;
                if (rx->replay_pos >= rx->replay_len) {
                    rx->replay_pos = 0u;
                    rx->replay_len = 0u;
                }

                if ((uint32_t)sub_len + 8u > (uint32_t)pkt_len) {
                    rx->resync_count++;
                    *out_consumed = pos;
                    return ASI_ERR_PROTO;
                }

                *out_consumed      = pos;
                out_pkt->channel   = channel;
                out_pkt->seq       = seq;
                out_pkt->iface     = iface;
                out_pkt->sub_flags = sub_flags;
                out_pkt->sub_len   = sub_len;
                out_pkt->retcode   = retcode;
                out_pkt->payload   = rx->body + 8u;
                return ASI_COMPLETE;
            }
        }
    }

    if (rx->replay_pos >= rx->replay_len) {
        rx->replay_pos = 0u;
        rx->replay_len = 0u;
    }
    *out_consumed = pos;
    return had_crc_err ? ASI_ERR_CRC : ASI_ERR_EMPTY;
}
