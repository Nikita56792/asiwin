/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_media_soc.c - Live-ADT-Verified Multi-SoC Hardware Media Profiles
 *
 * Every address, size, IRQ, DART SID, and PMGR PS register for T8112 (Mac14,2)
 * was extracted directly from `/Volumes/w11-dev/cache/mac14_2_adt_live.bin`
 * and cross-verified against upstream Asahi Linux `t8112.dtsi`.
 * T6041 (Mac16,5) addresses were extracted from `mac16_5_iodt_raw.txt`.
 *
 * Freestanding C11: zero libc, zero FPU, bounded MMIO polling.
 */

#include "apple_media_soc.h"

static char amed_toupper_ascii(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - ('a' - 'A'));
    }
    return c;
}

static bool amed_str_contains_ci(const char *hay, const char *needle)
{
    if (hay == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }
    for (size_t i = 0u; hay[i] != '\0'; ++i) {
        size_t j = 0u;
        while (needle[j] != '\0' && hay[i + j] != '\0' &&
               amed_toupper_ascii(hay[i + j]) == amed_toupper_ascii(needle[j])) {
            j++;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

static uint32_t amed_mmio_r32(const apple_media_mmio_ops_t *mmio,
                              uint32_t bank,
                              uint32_t offset)
{
    if (mmio == NULL || mmio->read32 == NULL) {
        return 0u;
    }
    return mmio->read32(mmio->ctx, bank, offset);
}

static void amed_mmio_w32(const apple_media_mmio_ops_t *mmio,
                          uint32_t bank,
                          uint32_t offset,
                          uint32_t val)
{
    if (mmio != NULL && mmio->write32 != NULL) {
        mmio->write32(mmio->ctx, bank, offset, val);
    }
}

static void amed_udelay(const apple_media_mmio_ops_t *mmio, uint32_t us)
{
    if (mmio != NULL && mmio->udelay != NULL) {
        mmio->udelay(mmio->ctx, us);
    }
}

/* ==========================================================================
 * Multi-SoC Hardware Media Topology Table
 * ========================================================================== */

static const apple_media_soc_profile_t g_apple_media_profiles[] = {
    {
        /*
         * PRIMARY TARGET: Apple M2 (T8112 / Mac14,2)
         * 100% Ground-Truth Live ADT Verified (`/Volumes/w11-dev/cache/mac14_2_adt_live.bin`)
         *
         * Honest Capability Truth:
         *   - AVD0: HW H.264, HEVC (8-bit & 10-bit), VP9 (8-bit & 10-bit) decode.
         *           NO hardware AV1 decode (AV1 HW arrived in M3 T8122).
         *   - AVE0: HW H.264, HEVC (8-bit & 10-bit) encode (ave2 coprocessor, pre-loaded FW).
         *   - AJP0/1: Dual HW JPEG engines (jpeg0 + jpeg1, hw-type e0008).
         *   - APR0: HW Apple ProRes 422/4444 engine (apr,c0 — new in M2 vs M1 base).
         *   - MSR0: HW Media Scaler & Rotator (scaler0, hw-ver 13).
         */
        .soc_id            = APPLE_MEDIA_SOC_T8112,
        .soc_name          = "T8112",
        .marketing_name    = "Apple M2 (Mac14,2)",
        .acpi_hid          = "APM08112",
        .pmgr_base         = 0x023B700000ULL,
        .pmgr_size         = 0x000CC000u,
        .pmgr_venc_base    = 0x023B708000ULL,
        .pmgr_venc_size    = 0x00004000u,
        .cap_flags         = APPLE_MEDIA_CAP_AVD_H264_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC10_DEC |
                             APPLE_MEDIA_CAP_AVD_VP9_DEC    |
                             APPLE_MEDIA_CAP_AVD_VP9_10_DEC |
                             APPLE_MEDIA_CAP_AVE_H264_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC10_ENC |
                             APPLE_MEDIA_CAP_AJP_JPEG_DEC   |
                             APPLE_MEDIA_CAP_APR_PRORES     |
                             APPLE_MEDIA_CAP_MSR_SCALER,
        .max_decode_width  = 8192u,
        .max_decode_height = 4320u,
        .max_encode_width  = 4096u,
        .max_encode_height = 2160u,
        .hw_av1_decode     = false,
        .hw_prores         = true,
        .avd = {
            .aperture_base    = 0x0268000000ULL,
            .aperture_size    = 0x01404000u,
            .piodma_off       = 0x01070000u, /* 0x0269070000 */
            .piodma_size      = 0x00004000u,
            .code_off         = 0x01080000u, /* 0x0269080000 (CM3 code) */
            .code_size        = 0x00010000u,
            .sram_off         = 0x01090000u, /* 0x0269090000 (CM3 SRAM) */
            .sram_size        = 0x00010000u,
            .mbox_off         = 0x010A0000u, /* 0x02690A0000 (CM3 MBOX) */
            .mbox_size        = 0x00004000u,
            .ctrl_off         = 0x01100000u, /* 0x0269100000 (AVD CTRL) */
            .ctrl_size        = 0x00010000u,
            .avd_version      = 4u,
            .ads_present      = 1u,
            .decode_sps       = 112387u,
            .h264_level       = 42u,
            .reset_id         = 124u,        /* 0x07C = AVD_SYS */
            .irq_count        = 7u,
            /* AIC2 667..673 collide with GICv2m MSI [512..703] -> EL2 remaps to SPI 719 (718 reserved for GFX-ASC) */
            .irqs_aic         = { 667u, 668u, 669u, 670u, 671u, 672u, 673u, 0u },
            .el2_remapped_spi = 719u,
            .dart = {
                .name             = "dart-avd",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 20u,
                .phys_base        = 0x0269010000ULL,
                .size             = 0x00004000u,
                .cpudart_offset   = 0u,
                .cpudart_base     = 0ULL,
                .smmu_base        = 0ULL,
                .dapf_base        = 0ULL,
                .irq_aic          = 674u,
                .sid_count        = 16u,
                .active_sid_count = 3u,
                .active_sids      = { 0u, 1u, 2u, 0u }, /* avd, piodma, adsbuf */
                .has_bypass_15    = false,
                .vm_base          = 0x000000000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            /* Parent-first topological PMGR power-up order */
            .pmgr_count       = 2u,
            .pmgr = {
                { "MMX",     0x05Du, APPLE_MEDIA_BANK_PMGR, 0x023B700368ULL, 0x0368u, 0u },
                { "AVD_SYS", 0x07Cu, APPLE_MEDIA_BANK_PMGR, 0x023B700448ULL, 0x0448u, 0x05Du }
            }
        },
        .ave = {
            .engine_count       = 1u,
            .firmware_preloaded = true, /* ADT: pre-loaded=1, segment-names="__TEXT;__DATA" */
            .reg_count          = 5u,
            .regs = {
                { 0x0267100000ULL, 0x0045C000u, 0u }, /* reg[0]: AVE2 core registers */
                { 0x0267800000ULL, 0x00800000u, 0u }, /* reg[1]: AVE2 SRAM / FW window */
                { 0x0267050000ULL, 0x00008000u, 0u }, /* reg[2]: AVE2 ASC/AKF mailbox */
                { 0x023B708000ULL, 0x00004000u, 0u }, /* reg[3]: PMGR VENC sub-domains */
                { 0x0266000000ULL, 0x01000000u, 0u }, /* reg[4]: AVE2 fabric/aux window */
                { 0ULL, 0u, 0u }
            },
            .irq_count          = 5u,
            /* AIC2 685..692 collide with GICv2m MSI [512..703] -> EL2 remaps to SPI 720 */
            .irqs_aic           = { 692u, 686u, 685u, 688u, 687u, 0u, 0u, 0u },
            .el2_remapped_spi   = 720u,
            .dart = {
                .name             = "dart-ave",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 19u,
                .phys_base        = 0x0267030000ULL, /* reg[0]: DART */
                .size             = 0x00004000u,
                .cpudart_offset   = 0x00010000u,
                .cpudart_base     = 0x0267040000ULL, /* reg[1]: CPUDART */
                .smmu_base        = 0x0267020000ULL, /* reg[2]: SMMU */
                .dapf_base        = 0x0267044000ULL, /* reg[3]: CPU_DAPF */
                .irq_aic          = 689u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 15u, 0u, 0u },
                .has_bypass_15    = true,
                .vm_base          = 0x0800000000ULL, /* 32 GiB */
                .vm_size          = 0x07FFFF0000ULL
            },
            /* Parent-first 7-domain PMGR DAG for AVE2 */
            .pmgr_count         = 7u,
            .pmgr = {
                { "RMX1",       0x05Bu, APPLE_MEDIA_BANK_PMGR,      0x023B700358ULL, 0x0358u, 0u },
                { "VENC_SYS",   0x07Bu, APPLE_MEDIA_BANK_PMGR,      0x023B700440ULL, 0x0440u, 0x05Bu },
                { "VENC_DMA",   0x0C0u, APPLE_MEDIA_BANK_PMGR_VENC, 0x023B708000ULL, 0x0000u, 0x07Bu },
                { "VENC_PIPE4", 0x0C1u, APPLE_MEDIA_BANK_PMGR_VENC, 0x023B708008ULL, 0x0008u, 0x0C0u },
                { "VENC_PIPE5", 0x0C2u, APPLE_MEDIA_BANK_PMGR_VENC, 0x023B708010ULL, 0x0010u, 0x0C0u },
                { "VENC_ME0",   0x0C3u, APPLE_MEDIA_BANK_PMGR_VENC, 0x023B708018ULL, 0x0018u, 0x0C2u },
                { "VENC_ME1",   0x0C4u, APPLE_MEDIA_BANK_PMGR_VENC, 0x023B708020ULL, 0x0020u, 0x0C2u }
            }
        },
        .ajp = {
            .unit_count       = 2u,
            .el2_remapped_spi = 721u,
            .units = {
                {
                    .phys_base = 0x0265000000ULL,
                    .size      = 0x00004000u,
                    .irq_aic   = 725u,
                    .dart = {
                        .name             = "dart-jpeg0",
                        .version          = APPLE_MEDIA_DART_T8110,
                        .dart_id          = 17u,
                        .phys_base        = 0x0265004000ULL,
                        .size             = 0x00004000u,
                        .irq_aic          = 726u,
                        .sid_count        = 16u,
                        .active_sid_count = 1u,
                        .active_sids      = { 0u, 0u, 0u, 0u },
                        .vm_base          = 0x000004000ULL,
                        .vm_size          = 0xFFFFF0000ULL
                    }
                },
                {
                    .phys_base = 0x0265008000ULL,
                    .size      = 0x00004000u,
                    .irq_aic   = 728u,
                    .dart = {
                        .name             = "dart-jpeg1",
                        .version          = APPLE_MEDIA_DART_T8110,
                        .dart_id          = 18u,
                        .phys_base        = 0x026500C000ULL,
                        .size             = 0x00004000u,
                        .irq_aic          = 729u,
                        .sid_count        = 16u,
                        .active_sid_count = 1u,
                        .active_sids      = { 0u, 0u, 0u, 0u },
                        .vm_base          = 0x000004000ULL,
                        .vm_size          = 0xFFFFF0000ULL
                    }
                }
            },
            .pmgr_count       = 2u,
            .pmgr = {
                { "CMX", 0x05Cu, APPLE_MEDIA_BANK_PMGR, 0x023B700360ULL, 0x0360u, 0u },
                { "JPG", 0x072u, APPLE_MEDIA_BANK_PMGR, 0x023B7003F8ULL, 0x03F8u, 0x05Cu }
            }
        },
        .apr = {
            .present      = true,
            .engine_count = 1u,
            .reg0_base    = 0x027D000000ULL,
            .reg0_size    = 0x00004000u,
            .reg1_base    = 0x027C000000ULL,
            .reg1_size    = 0x00004000u,
            .irq_count    = 2u,
            .irqs_aic     = { 906u, 943u, 0u, 0u },
            .dart = {
                .name             = "dart-apr",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 21u,
                .phys_base        = 0x027D028000ULL,
                .size             = 0x00004000u,
                .smmu_base        = 0x027D024000ULL,
                .irq_aic          = 905u,
                .sid_count        = 16u,
                .active_sid_count = 1u,
                .active_sids      = { 0u, 0u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFE00000ULL
            },
            .pmgr_count   = 2u,
            .pmgr = {
                { "RMX0",   0x05Au, APPLE_MEDIA_BANK_PMGR, 0x023B700350ULL, 0x0350u, 0u },
                { "SCODEC", 0x089u, APPLE_MEDIA_BANK_PMGR, 0x023B7004B0ULL, 0x04B0u, 0x05Au }
            }
        },
        .msr = {
            .present      = true,
            .engine_count = 1u,
            .reg0_base    = 0x0263000000ULL,
            .reg0_size  = 0x00028000u,
            .reg1_base  = 0x0263210000ULL,
            .reg1_size  = 0x00004000u,
            .reg2_base  = 0x0263204000ULL,
            .reg2_size  = 0x00004000u,
            .hw_version = 13u,
            .irq_count  = 2u,
            .irqs_aic   = { 733u, 735u, 0u, 0u },
            .dart = {
                .name             = "dart-scaler",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 16u,
                .phys_base        = 0x0263200000ULL,
                .size             = 0x00004000u,
                .irq_aic          = 734u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 1u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count = 3u,
            .pmgr = {
                { "IMX",          0x025u, APPLE_MEDIA_BANK_PMGR, 0x023B7001A8ULL, 0x01A8u, 0u },
                { "MSR",          0x074u, APPLE_MEDIA_BANK_PMGR, 0x023B700408ULL, 0x0408u, 0x025u },
                { "MSR_ASE_CORE", 0x077u, APPLE_MEDIA_BANK_PMGR, 0x023B700420ULL, 0x0420u, 0x074u }
            }
        }
    },
    {
        /*
         * APPLE M4 (T8132 / Donan):
         *   - AVD0 (avd-version 6): HW H.264, HEVC (8/10-bit), VP9 (8/10-bit), AV1 decode.
         *   - AVE0: 1x AVE2 encoder (H.264 / HEVC 8/10-bit).
         *   - AJP0/1: Dual HW JPEG engines.
         *   - APR0: 1x Apple ProRes accelerator.
         *   - MSR0: 1x Media Scaler & Rotator (hw-ver 16).
         *   - PMGR base: 0x0380700000 (matching soc_profiles.json & T8132 ANE/PMGR).
         */
        .soc_id            = APPLE_MEDIA_SOC_T8132,
        .soc_name          = "T8132",
        .marketing_name    = "Apple M4",
        .acpi_hid          = "APM08132",
        .pmgr_base         = 0x0380700000ULL,
        .pmgr_size         = 0x000CC000u,
        .pmgr_venc_base    = 0x0380708000ULL,
        .pmgr_venc_size    = 0x00004000u,
        .pmgr_sys_base     = 0ULL,
        .pmgr_sys_size     = 0u,
        .cap_flags         = APPLE_MEDIA_CAP_AVD_H264_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC10_DEC |
                             APPLE_MEDIA_CAP_AVD_VP9_DEC    |
                             APPLE_MEDIA_CAP_AVD_VP9_10_DEC |
                             APPLE_MEDIA_CAP_AVD_AV1_DEC    |
                             APPLE_MEDIA_CAP_AVE_H264_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC10_ENC |
                             APPLE_MEDIA_CAP_AJP_JPEG_DEC   |
                             APPLE_MEDIA_CAP_APR_PRORES     |
                             APPLE_MEDIA_CAP_MSR_SCALER,
        .max_decode_width  = 8192u,
        .max_decode_height = 4320u,
        .max_encode_width  = 4096u,
        .max_encode_height = 2160u,
        .hw_av1_decode     = true,
        .hw_prores         = true,
        .avd = {
            .aperture_base    = 0x0268000000ULL,
            .aperture_size    = 0x01404000u,
            .piodma_off       = 0x01070000u,
            .piodma_size      = 0x00004000u,
            .code_off         = 0x01080000u,
            .code_size        = 0x00010000u,
            .sram_off         = 0x01090000u,
            .sram_size        = 0x00010000u,
            .mbox_off         = 0x010A0000u,
            .mbox_size        = 0x00004000u,
            .ctrl_off         = 0x01100000u,
            .ctrl_size        = 0x00010000u,
            .avd_version      = 6u,
            .ads_present      = 1u,
            .decode_sps       = 224774u,
            .h264_level       = 52u,
            .reset_id         = 124u,
            .irq_count        = 2u,
            .irqs_aic         = { 1442u, 1443u, 0u, 0u, 0u, 0u, 0u, 0u },
            .el2_remapped_spi = 719u,
            .dart = {
                .name             = "dart-avd0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 20u,
                .phys_base        = 0x0269010000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 1449u,
                .sid_count        = 16u,
                .active_sid_count = 3u,
                .active_sids      = { 0u, 1u, 2u, 0u },
                .vm_base          = 0x000000000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count       = 2u,
            .pmgr = {
                { "MMX",     0x05Du, APPLE_MEDIA_BANK_PMGR, 0x0380700368ULL, 0x0368u, 0u },
                { "AVD_SYS", 0x07Cu, APPLE_MEDIA_BANK_PMGR, 0x0380700448ULL, 0x0448u, 0x05Du }
            }
        },
        .ave = {
            /* Live Mac16,13 (T8132 Apple M4) ADT/IODT verified MMIO */
            .engine_count       = 1u,
            .firmware_preloaded = true,
            .reg_count          = 4u,
            .regs = {
                { 0x0421100000ULL, 0x0045C000u, 0u }, /* reg[0]: AVE2 core registers */
                { 0x0421800000ULL, 0x00800000u, 0u }, /* reg[1]: AVE2 SRAM / FW window */
                { 0x0421050000ULL, 0x00004000u, 0u }, /* reg[2]: AVE2 ASC/AKF mailbox */
                { 0x0380708000ULL, 0x00004000u, 0u }, /* reg[3]: PMGR VENC window */
                { 0ULL, 0u, 0u },
                { 0ULL, 0u, 0u }
            },
            .irq_count          = 5u,
            .irqs_aic           = { 1464u, 1458u, 1457u, 1460u, 1459u, 0u, 0u, 0u },
            .el2_remapped_spi   = 720u,
            .dart = {
                .name             = "dart-ave0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 19u,
                .phys_base        = 0x0421080000ULL,
                .size             = 0x0000C000u,
                .cpudart_offset   = 0x00020000u,
                .cpudart_base     = 0x04210A0000ULL,
                .smmu_base        = 0x0421094000ULL,
                .dapf_base        = 0x04210B0000ULL,
                .irq_aic          = 1461u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 15u, 0u, 0u },
                .has_bypass_15    = true,
                .vm_base          = 0x0800000000ULL,
                .vm_size          = 0x07FFFF0000ULL
            },
            .pmgr_count         = 7u,
            .pmgr = {
                { "RMX1",       0x05Bu, APPLE_MEDIA_BANK_PMGR,      0x0380700358ULL, 0x0358u, 0u },
                { "VENC_SYS",   0x07Bu, APPLE_MEDIA_BANK_PMGR,      0x0380700440ULL, 0x0440u, 0x05Bu },
                { "VENC_DMA",   0x0C0u, APPLE_MEDIA_BANK_PMGR_VENC, 0x0380708000ULL, 0x0000u, 0x07Bu },
                { "VENC_PIPE4", 0x0C1u, APPLE_MEDIA_BANK_PMGR_VENC, 0x0380708008ULL, 0x0008u, 0x0C0u },
                { "VENC_PIPE5", 0x0C2u, APPLE_MEDIA_BANK_PMGR_VENC, 0x0380708010ULL, 0x0010u, 0x0C0u },
                { "VENC_ME0",   0x0C3u, APPLE_MEDIA_BANK_PMGR_VENC, 0x0380708018ULL, 0x0018u, 0x0C2u },
                { "VENC_ME1",   0x0C4u, APPLE_MEDIA_BANK_PMGR_VENC, 0x0380708020ULL, 0x0020u, 0x0C2u }
            }
        },
        .ajp = {
            .unit_count       = 2u,
            .el2_remapped_spi = 721u,
            .units = {
                {
                    .phys_base = 0x0265000000ULL,
                    .size      = 0x00044000u,
                    .irq_aic   = 1538u,
                    .dart = {
                        .name             = "dart-jpeg0",
                        .version          = APPLE_MEDIA_DART_T8110,
                        .dart_id          = 17u,
                        .phys_base        = 0x0265004000ULL,
                        .size             = 0x0000C000u,
                        .irq_aic          = 1539u,
                        .sid_count        = 16u,
                        .active_sid_count = 1u,
                        .active_sids      = { 0u, 0u, 0u, 0u },
                        .vm_base          = 0x000004000ULL,
                        .vm_size          = 0xFFFFF0000ULL
                    }
                },
                {
                    .phys_base = 0x0265008000ULL,
                    .size      = 0x00044000u,
                    .irq_aic   = 1543u,
                    .dart = {
                        .name             = "dart-jpeg1",
                        .version          = APPLE_MEDIA_DART_T8110,
                        .dart_id          = 18u,
                        .phys_base        = 0x026500C000ULL,
                        .size             = 0x0000C000u,
                        .irq_aic          = 1544u,
                        .sid_count        = 16u,
                        .active_sid_count = 1u,
                        .active_sids      = { 0u, 0u, 0u, 0u },
                        .vm_base          = 0x000004000ULL,
                        .vm_size          = 0xFFFFF0000ULL
                    }
                }
            },
            .pmgr_count       = 2u,
            .pmgr = {
                { "CMX", 0x05Cu, APPLE_MEDIA_BANK_PMGR, 0x0380700360ULL, 0x0360u, 0u },
                { "JPG", 0x072u, APPLE_MEDIA_BANK_PMGR, 0x03807003F8ULL, 0x03F8u, 0x05Cu }
            }
        },
        .apr = {
            /* Live Mac16,13 (T8132 Apple M4) ADT/IODT verified MMIO (reg[2]=0x02810C0000 sz 0x4000) */
            .present      = true,
            .engine_count = 1u,
            .reg0_base    = 0x0281000000ULL,
            .reg0_size    = 0x00004000u,
            .reg1_base    = 0x0280000000ULL,
            .reg1_size    = 0x01000000u,
            .irq_count    = 1u,
            .irqs_aic     = { 1960u, 0u, 0u, 0u },
            .dart = {
                .name             = "dart-apr0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 21u,
                .phys_base        = 0x0281020000ULL,
                .size             = 0x0000C000u,
                .smmu_base        = 0ULL,
                .irq_aic          = 1959u,
                .sid_count        = 16u,
                .active_sid_count = 1u,
                .active_sids      = { 0u, 0u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count   = 2u,
            .pmgr = {
                { "RMX0",   0x05Au, APPLE_MEDIA_BANK_PMGR, 0x0380700350ULL, 0x0350u, 0u },
                { "SCODEC", 0x089u, APPLE_MEDIA_BANK_PMGR, 0x03807004B0ULL, 0x04B0u, 0x05Au }
            }
        },
        .msr = {
            .present      = true,
            .engine_count = 1u,
            .reg0_base    = 0x0263000000ULL,
            .reg0_size    = 0x00038000u,
            .reg1_base    = 0x0263210000ULL,
            .reg1_size    = 0x00004000u,
            .reg2_base    = 0x0263204000ULL,
            .reg2_size    = 0x00004000u,
            .hw_version   = 16u,
            .irq_count    = 2u,
            .irqs_aic     = { 1547u, 1549u, 0u, 0u },
            .dart = {
                .name             = "dart-scaler0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 16u,
                .phys_base        = 0x0263200000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 1548u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 1u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count   = 3u,
            .pmgr = {
                { "IMX",           0x025u, APPLE_MEDIA_BANK_PMGR, 0x03807001A8ULL, 0x01A8u, 0u },
                { "MSR0",          0x074u, APPLE_MEDIA_BANK_PMGR, 0x0380700408ULL, 0x0408u, 0x025u },
                { "MSR0_ASE_CORE", 0x077u, APPLE_MEDIA_BANK_PMGR, 0x0380700420ULL, 0x0420u, 0x074u }
            }
        }
    },
    {
        /*
         * APPLE M4 PRO (T6040 / Brava Chop):
         *   - Shares T604x Brava media & PMGR register map with single AVE0, APR0, MSR0.
         *   - AVD0 (avd-version 6): HW H.264, HEVC (8/10-bit), VP9 (8/10-bit), AV1 decode.
         */
        .soc_id            = APPLE_MEDIA_SOC_T6040,
        .soc_name          = "T6040",
        .marketing_name    = "Apple M4 Pro",
        .acpi_hid          = "APM06040",
        .pmgr_base         = 0x0502800000ULL,
        .pmgr_size         = 0x001E0000u,
        .pmgr_venc_base    = 0x0502808000ULL,
        .pmgr_venc_size    = 0x00004000u,
        .pmgr_sys_base     = 0x0508300000ULL,
        .pmgr_sys_size     = 0x00080000u,
        .cap_flags         = APPLE_MEDIA_CAP_AVD_H264_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC10_DEC |
                             APPLE_MEDIA_CAP_AVD_VP9_DEC    |
                             APPLE_MEDIA_CAP_AVD_VP9_10_DEC |
                             APPLE_MEDIA_CAP_AVD_AV1_DEC    |
                             APPLE_MEDIA_CAP_AVE_H264_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC10_ENC |
                             APPLE_MEDIA_CAP_AJP_JPEG_DEC   |
                             APPLE_MEDIA_CAP_APR_PRORES     |
                             APPLE_MEDIA_CAP_MSR_SCALER,
        .max_decode_width  = 8192u,
        .max_decode_height = 4320u,
        .max_encode_width  = 4096u,
        .max_encode_height = 2160u,
        .hw_av1_decode     = true,
        .hw_prores         = true,
        .avd = {
            .aperture_base    = 0x0280000000ULL,
            .aperture_size    = 0x01404000u,
            .piodma_off       = 0x01070000u,
            .piodma_size      = 0x00004000u,
            .code_off         = 0x01080000u,
            .code_size        = 0x00010000u,
            .sram_off         = 0x01090000u,
            .sram_size        = 0x00010000u,
            .mbox_off         = 0x010A0000u,
            .mbox_size        = 0x00004000u,
            .ctrl_off         = 0x01100000u,
            .ctrl_size        = 0x00010000u,
            .avd_version      = 6u,
            .ads_present      = 1u,
            .decode_sps       = 224774u,
            .h264_level       = 52u,
            .reset_id         = 0x022u,
            .irq_count        = 2u,
            .irqs_aic         = { 1442u, 1443u, 0u, 0u, 0u, 0u, 0u, 0u },
            .el2_remapped_spi = 719u,
            .dart = {
                .name             = "dart-avd0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x24u,
                .phys_base        = 0x0281020000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 1449u,
                .sid_count        = 16u,
                .active_sid_count = 3u,
                .active_sids      = { 0u, 1u, 2u, 0u },
                .vm_base          = 0x000000000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count       = 3u,
            .pmgr = {
                { "AFI",      0x016u, APPLE_MEDIA_BANK_PMGR, 0x0502800110ULL, 0x0110u, 0u },
                { "FAB0_SOC", 0x021u, APPLE_MEDIA_BANK_PMGR, 0x0502800168ULL, 0x0168u, 0x016u },
                { "AVD_SYS",  0x022u, APPLE_MEDIA_BANK_PMGR, 0x0502800170ULL, 0x0170u, 0x021u }
            }
        },
        .ave = {
            .engine_count       = 1u, /* M4 Pro: single AVE0 */
            .firmware_preloaded = true,
            .reg_count          = 5u,
            .regs = {
                { 0x0283100000ULL, 0x0045C000u, 0u },
                { 0x0283800000ULL, 0x00800000u, 0u },
                { 0x0283050000ULL, 0x00004000u, 0u },
                { 0x0502800278ULL, 0x00007DACu, 0u },
                { 0x0282000000ULL, 0x00008000u, 0u },
                { 0ULL, 0u, 0u }
            },
            .irq_count          = 5u,
            .irqs_aic           = { 1464u, 1458u, 1457u, 1460u, 1459u, 0u, 0u, 0u },
            .el2_remapped_spi   = 720u,
            .dart = {
                .name             = "dart-ave0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 19u,
                .phys_base        = 0x02830A0000ULL,
                .size             = 0x0000C000u,
                .cpudart_base     = 0x0283080000ULL,
                .smmu_base        = 0x0283094000ULL,
                .dapf_base        = 0x02830B0000ULL,
                .irq_aic          = 1461u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 12u, 0u, 0u },
                .vm_base          = 0x0800000000ULL,
                .vm_size          = 0x07FFFF0000ULL
            },
            .pmgr_count         = 8u,
            .pmgr = {
                { "AFI",         0x016u, APPLE_MEDIA_BANK_PMGR,      0x0502800110ULL, 0x0110u, 0u },
                { "FAB0_SOC",    0x021u, APPLE_MEDIA_BANK_PMGR,      0x0502800168ULL, 0x0168u, 0x016u },
                { "VENC0_SYS",   0x043u, APPLE_MEDIA_BANK_PMGR,      0x0502800278ULL, 0x0278u, 0x021u },
                { "VENC0_DMA",   0x09Bu, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808000ULL, 0x0000u, 0x043u },
                { "VENC0_PIPE4", 0x09Cu, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808008ULL, 0x0008u, 0x09Bu },
                { "VENC0_PIPE5", 0x09Du, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808010ULL, 0x0010u, 0x09Bu },
                { "VENC0_ME0",   0x09Eu, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808018ULL, 0x0018u, 0x09Bu },
                { "VENC0_ME1",   0x09Fu, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808020ULL, 0x0020u, 0x09Eu }
            }
        },
        .ajp = {
            .unit_count       = 2u,
            .el2_remapped_spi = 721u,
            .units = {
                {
                    .phys_base = 0x0487000000ULL,
                    .size      = 0x00044000u,
                    .irq_aic   = 1538u,
                    .dart = {
                        .name             = "dart-jpeg0",
                        .version          = APPLE_MEDIA_DART_T8110,
                        .dart_id          = 0x21u,
                        .phys_base        = 0x0487020000ULL,
                        .size             = 0x0000C000u,
                        .irq_aic          = 1539u,
                        .sid_count        = 16u,
                        .active_sid_count = 1u,
                        .active_sids      = { 0u, 0u, 0u, 0u },
                        .vm_base          = 0x000004000ULL,
                        .vm_size          = 0xFFFFF0000ULL
                    }
                },
                {
                    .phys_base = 0x0487060000ULL,
                    .size      = 0x00044000u,
                    .irq_aic   = 1543u,
                    .dart = {
                        .name             = "dart-jpeg1",
                        .version          = APPLE_MEDIA_DART_T8110,
                        .dart_id          = 0x22u,
                        .phys_base        = 0x0487080000ULL,
                        .size             = 0x0000C000u,
                        .irq_aic          = 1544u,
                        .sid_count        = 16u,
                        .active_sid_count = 1u,
                        .active_sids      = { 0u, 0u, 0u, 0u },
                        .vm_base          = 0x000004000ULL,
                        .vm_size          = 0xFFFFF0000ULL
                    }
                }
            },
            .pmgr_count       = 3u,
            .pmgr = {
                { "AFC",      0x023u, APPLE_MEDIA_BANK_PMGR,     0x0502800178ULL, 0x0178u, 0u },
                { "FAB4_SOC", 0x0A7u, APPLE_MEDIA_BANK_PMGR_SYS, 0x0508300128ULL, 0x0128u, 0x023u },
                { "JPG",      0x0F6u, APPLE_MEDIA_BANK_PMGR_SYS, 0x05083003A0ULL, 0x03A0u, 0x0A7u }
            }
        },
        .apr = {
            .present      = true,
            .engine_count = 1u,
            .reg0_base    = 0x0301000000ULL,
            .reg0_size    = 0x00004000u,
            .reg1_base    = 0x0300000000ULL,
            .reg1_size    = 0x01000000u,
            .irq_count    = 1u,
            .irqs_aic     = { 1960u, 0u, 0u, 0u },
            .dart = {
                .name             = "dart-apr0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x1Fu,
                .phys_base        = 0x0301020000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 1959u,
                .sid_count        = 16u,
                .active_sid_count = 1u,
                .active_sids      = { 1u, 0u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count   = 3u,
            .pmgr = {
                { "AFI",      0x016u, APPLE_MEDIA_BANK_PMGR, 0x0502800110ULL, 0x0110u, 0u },
                { "FAB1_SOC", 0x04Eu, APPLE_MEDIA_BANK_PMGR, 0x05028002D0ULL, 0x02D0u, 0x016u },
                { "SCODEC",   0x059u, APPLE_MEDIA_BANK_PMGR, 0x0502800328ULL, 0x0328u, 0x04Eu }
            }
        },
        .msr = {
            .present      = true,
            .engine_count = 1u,
            .reg0_base    = 0x0521000000ULL,
            .reg0_size    = 0x00038000u,
            .reg1_base    = 0x0521210000ULL,
            .reg1_size    = 0x00004000u,
            .reg2_base    = 0x0521204000ULL,
            .reg2_size    = 0x00004000u,
            .hw_version   = 16u,
            .irq_count    = 2u,
            .irqs_aic     = { 1547u, 1549u, 0u, 0u },
            .dart = {
                .name             = "dart-scaler0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x1Bu,
                .phys_base        = 0x0521260000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 1548u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 1u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count   = 4u,
            .pmgr = {
                { "AFI",           0x016u, APPLE_MEDIA_BANK_PMGR, 0x0502800110ULL, 0x0110u, 0u },
                { "FAB5_SOC",      0x07Cu, APPLE_MEDIA_BANK_PMGR, 0x0502800440ULL, 0x0440u, 0x016u },
                { "MSR0",          0x082u, APPLE_MEDIA_BANK_PMGR, 0x0502800470ULL, 0x0470u, 0x07Cu },
                { "MSR0_ASE_CORE", 0x083u, APPLE_MEDIA_BANK_PMGR, 0x0502800478ULL, 0x0478u, 0x082u }
            }
        }
    },
    {
        /*
         * FUTURE TARGET: Apple M4 Max (T6041 / Mac16,5)
         * Live IODT Verified (`mac16_5_iodt_raw.txt`):
         *   - Adds HW AV1 decode, dual AVE0/AVE1 encoders, dual APR0/APR1 ProRes, dual Scalers,
         *     and full PMGR power-domain DAGs across PMGR0 (0x0502800000) & PMGR1 (0x0508300000).
         */
        .soc_id            = APPLE_MEDIA_SOC_T6041,
        .soc_name          = "T6041",
        .marketing_name    = "Apple M4 Max (Mac16,5)",
        .acpi_hid          = "APM06041",
        .pmgr_base         = 0x0502800000ULL,
        .pmgr_size         = 0x001E0000u,
        .pmgr_venc_base    = 0x0502808000ULL,
        .pmgr_venc_size    = 0x00004000u,
        .pmgr_sys_base     = 0x0508300000ULL,
        .pmgr_sys_size     = 0x00080000u,
        .cap_flags         = APPLE_MEDIA_CAP_AVD_H264_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC10_DEC |
                             APPLE_MEDIA_CAP_AVD_VP9_DEC    |
                             APPLE_MEDIA_CAP_AVD_VP9_10_DEC |
                             APPLE_MEDIA_CAP_AVD_AV1_DEC    |
                             APPLE_MEDIA_CAP_AVE_H264_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC10_ENC |
                             APPLE_MEDIA_CAP_AJP_JPEG_DEC   |
                             APPLE_MEDIA_CAP_APR_PRORES     |
                             APPLE_MEDIA_CAP_MSR_SCALER,
        .max_decode_width  = 8192u,
        .max_decode_height = 4320u,
        .max_encode_width  = 8192u,
        .max_encode_height = 4320u,
        .hw_av1_decode     = true,
        .hw_prores         = true,
        .avd = {
            .aperture_base    = 0x0280000000ULL,
            .aperture_size    = 0x01404000u,
            .piodma_off       = 0x01070000u,
            .piodma_size      = 0x00004000u,
            .code_off         = 0x01080000u,
            .code_size        = 0x00010000u,
            .sram_off         = 0x01090000u,
            .sram_size        = 0x00010000u,
            .mbox_off         = 0x010A0000u,
            .mbox_size        = 0x00004000u,
            .ctrl_off         = 0x01100000u,
            .ctrl_size        = 0x00010000u,
            .avd_version      = 6u,
            .ads_present      = 1u,
            .decode_sps       = 224774u,
            .h264_level       = 52u,
            .reset_id         = 0x022u,
            .irq_count        = 2u,
            .irqs_aic         = { 1442u, 1443u, 0u, 0u, 0u, 0u, 0u, 0u },
            .el2_remapped_spi = 719u,
            .dart = {
                .name             = "dart-avd0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x24u,
                .phys_base        = 0x0281020000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 1449u,
                .sid_count        = 16u,
                .active_sid_count = 3u,
                .active_sids      = { 0u, 1u, 2u, 0u },
                .vm_base          = 0x000000000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count       = 3u,
            .pmgr = {
                { "AFI",      0x016u, APPLE_MEDIA_BANK_PMGR, 0x0502800110ULL, 0x0110u, 0u },
                { "FAB0_SOC", 0x021u, APPLE_MEDIA_BANK_PMGR, 0x0502800168ULL, 0x0168u, 0x016u },
                { "AVD_SYS",  0x022u, APPLE_MEDIA_BANK_PMGR, 0x0502800170ULL, 0x0170u, 0x021u }
            }
        },
        .ave = {
            .engine_count       = 2u, /* ave0 + ave1 */
            .firmware_preloaded = true,
            .reg_count          = 5u,
            .regs = {
                { 0x0283100000ULL, 0x0045C000u, 0u },
                { 0x0283800000ULL, 0x00800000u, 0u },
                { 0x0283050000ULL, 0x00004000u, 0u },
                { 0x0502800278ULL, 0x00007DACu, 0u },
                { 0x0282000000ULL, 0x00008000u, 0u },
                { 0ULL, 0u, 0u }
            },
            .irq_count          = 5u,
            .irqs_aic           = { 1464u, 1458u, 1457u, 1460u, 1459u, 0u, 0u, 0u },
            .el2_remapped_spi   = 720u,
            .dart = {
                .name             = "dart-ave0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 19u,
                .phys_base        = 0x02830A0000ULL,
                .size             = 0x0000C000u,
                .cpudart_base     = 0x0283080000ULL,
                .smmu_base        = 0x0283094000ULL,
                .dapf_base        = 0x02830B0000ULL,
                .irq_aic          = 1461u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 12u, 0u, 0u },
                .vm_base          = 0x0800000000ULL,
                .vm_size          = 0x07FFFF0000ULL
            },
            .pmgr_count         = 8u,
            .pmgr = {
                { "AFI",         0x016u, APPLE_MEDIA_BANK_PMGR,      0x0502800110ULL, 0x0110u, 0u },
                { "FAB0_SOC",    0x021u, APPLE_MEDIA_BANK_PMGR,      0x0502800168ULL, 0x0168u, 0x016u },
                { "VENC0_SYS",   0x043u, APPLE_MEDIA_BANK_PMGR,      0x0502800278ULL, 0x0278u, 0x021u },
                { "VENC0_DMA",   0x09Bu, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808000ULL, 0x0000u, 0x043u },
                { "VENC0_PIPE4", 0x09Cu, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808008ULL, 0x0008u, 0x09Bu },
                { "VENC0_PIPE5", 0x09Du, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808010ULL, 0x0010u, 0x09Bu },
                { "VENC0_ME0",   0x09Eu, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808018ULL, 0x0018u, 0x09Bu },
                { "VENC0_ME1",   0x09Fu, APPLE_MEDIA_BANK_PMGR_VENC, 0x0502808020ULL, 0x0020u, 0x09Eu }
            },
            /* ave1@85100000 (live Mac16,5 IODT verified) */
            .reg1_count         = 5u,
            .regs1 = {
                { 0x0285100000ULL, 0x0045C000u, 0u },
                { 0x0285800000ULL, 0x00800000u, 0u },
                { 0x0285050000ULL, 0x00004000u, 0u },
                { 0x05028002A0ULL, 0x0000002Cu, 0u },
                { 0x0284000000ULL, 0x00008000u, 0u },
                { 0ULL, 0u, 0u }
            },
            .irq1_count         = 5u,
            .irqs1_aic          = { 1476u, 1470u, 1469u, 1472u, 1471u, 0u, 0u, 0u },
            .dart1 = {
                .name             = "dart-ave1",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x20u,
                .phys_base        = 0x02850A0000ULL,
                .size             = 0x0000C000u,
                .cpudart_base     = 0x0285080000ULL,
                .smmu_base        = 0x0285094000ULL,
                .dapf_base        = 0x02850B0000ULL,
                .irq_aic          = 1473u,
                .sid_count        = 16u,
                .active_sid_count = 1u,
                .active_sids      = { 0u, 0u, 0u, 0u },
                .vm_base          = 0x0800000000ULL,
                .vm_size          = 0x07FFFF0000ULL
            },
            .pmgr1_count        = 8u,
            .pmgr1 = {
                { "AFI",         0x016u, APPLE_MEDIA_BANK_PMGR, 0x0502800110ULL, 0x0110u, 0u },
                { "FAB0_SOC",    0x021u, APPLE_MEDIA_BANK_PMGR, 0x0502800168ULL, 0x0168u, 0x016u },
                { "VENC1_SYS",   0x048u, APPLE_MEDIA_BANK_PMGR, 0x05028002A0ULL, 0x02A0u, 0x021u },
                { "VENC1_DMA",   0x049u, APPLE_MEDIA_BANK_PMGR, 0x05028002A8ULL, 0x02A8u, 0x048u },
                { "VENC1_PIPE4", 0x04Au, APPLE_MEDIA_BANK_PMGR, 0x05028002B0ULL, 0x02B0u, 0x049u },
                { "VENC1_PIPE5", 0x04Bu, APPLE_MEDIA_BANK_PMGR, 0x05028002B8ULL, 0x02B8u, 0x049u },
                { "VENC1_ME0",   0x04Cu, APPLE_MEDIA_BANK_PMGR, 0x05028002C0ULL, 0x02C0u, 0x049u },
                { "VENC1_ME1",   0x04Du, APPLE_MEDIA_BANK_PMGR, 0x05028002C8ULL, 0x02C8u, 0x04Cu }
            }
        },
        .ajp = {
            .unit_count       = 2u,
            .el2_remapped_spi = 721u,
            .units = {
                {
                    .phys_base = 0x0487000000ULL,
                    .size      = 0x00044000u,
                    .irq_aic   = 1538u,
                    .dart = {
                        .name             = "dart-jpeg0",
                        .version          = APPLE_MEDIA_DART_T8110,
                        .dart_id          = 0x21u,
                        .phys_base        = 0x0487020000ULL,
                        .size             = 0x0000C000u,
                        .irq_aic          = 1539u,
                        .sid_count        = 16u,
                        .active_sid_count = 1u,
                        .active_sids      = { 0u, 0u, 0u, 0u },
                        .vm_base          = 0x000004000ULL,
                        .vm_size          = 0xFFFFF0000ULL
                    }
                },
                {
                    .phys_base = 0x0487060000ULL,
                    .size      = 0x00044000u,
                    .irq_aic   = 1543u,
                    .dart = {
                        .name             = "dart-jpeg1",
                        .version          = APPLE_MEDIA_DART_T8110,
                        .dart_id          = 0x22u,
                        .phys_base        = 0x0487080000ULL,
                        .size             = 0x0000C000u,
                        .irq_aic          = 1544u,
                        .sid_count        = 16u,
                        .active_sid_count = 1u,
                        .active_sids      = { 0u, 0u, 0u, 0u },
                        .vm_base          = 0x000004000ULL,
                        .vm_size          = 0xFFFFF0000ULL
                    }
                }
            },
            .pmgr_count       = 3u,
            .pmgr = {
                { "AFC",      0x023u, APPLE_MEDIA_BANK_PMGR,     0x0502800178ULL, 0x0178u, 0u },
                { "FAB4_SOC", 0x0A7u, APPLE_MEDIA_BANK_PMGR_SYS, 0x0508300128ULL, 0x0128u, 0x023u },
                { "JPG",      0x0F6u, APPLE_MEDIA_BANK_PMGR_SYS, 0x05083003A0ULL, 0x03A0u, 0x0A7u }
            }
        },
        .apr = {
            .present      = true,
            .engine_count = 2u,
            .reg0_base    = 0x0301000000ULL,
            .reg0_size    = 0x00004000u,
            .reg1_base    = 0x0300000000ULL,
            .reg1_size    = 0x01000000u,
            .irq_count    = 1u,
            .irqs_aic     = { 1960u, 0u, 0u, 0u },
            .dart = {
                .name             = "dart-apr0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x1Fu,
                .phys_base        = 0x0301020000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 1959u,
                .sid_count        = 16u,
                .active_sid_count = 1u,
                .active_sids      = { 1u, 0u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count   = 3u,
            .pmgr = {
                { "AFI",      0x016u, APPLE_MEDIA_BANK_PMGR, 0x0502800110ULL, 0x0110u, 0u },
                { "FAB1_SOC", 0x04Eu, APPLE_MEDIA_BANK_PMGR, 0x05028002D0ULL, 0x02D0u, 0x016u },
                { "SCODEC",   0x059u, APPLE_MEDIA_BANK_PMGR, 0x0502800328ULL, 0x0328u, 0x04Eu }
            },
            /* apr1@85000000 (live Mac16,5 IODT verified) */
            .apr1_reg0_base = 0x0585000000ULL,
            .apr1_reg0_size = 0x00004000u,
            .apr1_reg1_base = 0x0584000000ULL,
            .apr1_reg1_size = 0x01000000u,
            .apr1_irq_aic   = 2010u,
            .dart1 = {
                .name             = "dart-apr1",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x20u,
                .phys_base        = 0x0585020000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 2007u,
                .sid_count        = 16u,
                .active_sid_count = 1u,
                .active_sids      = { 0u, 0u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr1_count  = 3u,
            .pmgr1 = {
                { "AFI",      0x016u, APPLE_MEDIA_BANK_PMGR,     0x0502800110ULL, 0x0110u, 0u },
                { "FAB6_SOC", 0x084u, APPLE_MEDIA_BANK_PMGR,     0x0502800480ULL, 0x0480u, 0x016u },
                { "PRORES",   0x0F7u, APPLE_MEDIA_BANK_PMGR_SYS, 0x05083003A8ULL, 0x03A8u, 0x084u }
            }
        },
        .msr = {
            .present        = true,
            .engine_count   = 2u,
            .reg0_base      = 0x0521000000ULL,
            .reg0_size      = 0x00038000u,
            .reg1_base      = 0x0521210000ULL,
            .reg1_size      = 0x00004000u,
            .reg2_base      = 0x0521204000ULL,
            .reg2_size      = 0x00004000u,
            .hw_version     = 16u,
            .irq_count      = 2u,
            .irqs_aic       = { 1547u, 1549u, 0u, 0u },
            .dart = {
                .name             = "dart-scaler0",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x1Bu,
                .phys_base        = 0x0521260000ULL,
                .size             = 0x0000C000u,
                .irq_aic          = 1548u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 1u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr_count     = 4u,
            .pmgr = {
                { "AFI",           0x016u, APPLE_MEDIA_BANK_PMGR, 0x0502800110ULL, 0x0110u, 0u },
                { "FAB5_SOC",      0x07Cu, APPLE_MEDIA_BANK_PMGR, 0x0502800440ULL, 0x0440u, 0x016u },
                { "MSR0",          0x082u, APPLE_MEDIA_BANK_PMGR, 0x0502800470ULL, 0x0470u, 0x07Cu },
                { "MSR0_ASE_CORE", 0x083u, APPLE_MEDIA_BANK_PMGR, 0x0502800478ULL, 0x0478u, 0x082u }
            },
            /* scaler1@87000000 (live Mac16,5 IODT verified) */
            .msr1_reg0_base = 0x0587000000ULL,
            .msr1_reg0_size = 0x00038000u,
            .msr1_reg1_base = 0x0587210000ULL,
            .msr1_reg1_size = 0x00004000u,
            .msr1_reg2_base = 0x0587204000ULL,
            .msr1_reg2_size = 0x00004000u,
            .msr1_irq_count = 2u,
            .msr1_irqs_aic  = { 1553u, 1555u, 0u, 0u },
            .dart1 = {
                .name             = "dart-scaler1",
                .version          = APPLE_MEDIA_DART_T8110,
                .dart_id          = 0x1Cu,
                .phys_base        = 0x0587260000ULL,
                .size             = 0x00020000u,
                .irq_aic          = 1554u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 1u, 0u, 0u },
                .vm_base          = 0x000004000ULL,
                .vm_size          = 0xFFFFF0000ULL
            },
            .pmgr1_count    = 4u,
            .pmgr1 = {
                { "AFI",           0x016u, APPLE_MEDIA_BANK_PMGR,     0x0502800110ULL, 0x0110u, 0u },
                { "FAB6_SOC",      0x084u, APPLE_MEDIA_BANK_PMGR,     0x0502800480ULL, 0x0480u, 0x016u },
                { "MSR1",          0x0F8u, APPLE_MEDIA_BANK_PMGR_SYS, 0x05083003B0ULL, 0x03B0u, 0x084u },
                { "MSR1_ASE_CORE", 0x0F9u, APPLE_MEDIA_BANK_PMGR_SYS, 0x05083003B8ULL, 0x03B8u, 0x0F8u }
            }
        }
    },
    {
        /*
         * BASELINE REFERENCE: Apple M1 (T8103)
         * Upstream Asahi Linux `t8103.dtsi` (DART-T8020, no HW ProRes, no HW AV1).
         */
        .soc_id            = APPLE_MEDIA_SOC_T8103,
        .soc_name          = "T8103",
        .marketing_name    = "Apple M1",
        .acpi_hid          = "APM08103",
        .pmgr_base         = 0x023B700000ULL,
        .pmgr_size         = 0x00018000u,
        .pmgr_venc_base    = 0x023B708000ULL,
        .pmgr_venc_size    = 0x00004000u,
        .cap_flags         = APPLE_MEDIA_CAP_AVD_H264_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC_DEC   |
                             APPLE_MEDIA_CAP_AVD_HEVC10_DEC |
                             APPLE_MEDIA_CAP_AVD_VP9_DEC    |
                             APPLE_MEDIA_CAP_AVE_H264_ENC   |
                             APPLE_MEDIA_CAP_AVE_HEVC_ENC   |
                             APPLE_MEDIA_CAP_AJP_JPEG_DEC   |
                             APPLE_MEDIA_CAP_MSR_SCALER,
        .max_decode_width  = 8192u,
        .max_decode_height = 4320u,
        .max_encode_width  = 4096u,
        .max_encode_height = 2160u,
        .hw_av1_decode     = false,
        .hw_prores         = false,
        .avd = {
            .aperture_base    = 0x0268000000ULL,
            .aperture_size    = 0x01404000u,
            .piodma_off       = 0x01070000u, /* 0x0269070000 */
            .piodma_size      = 0x00004000u,
            .code_off         = 0x01080000u, /* 0x0269080000 (0xC000 on T8103) */
            .code_size        = 0x0000C000u,
            .sram_off         = 0x0108C000u, /* 0x026908C000 */
            .sram_size        = 0x0000C000u,
            .mbox_off         = 0x01098000u, /* 0x0269098000 */
            .mbox_size        = 0x00004000u,
            .ctrl_off         = 0x01100000u, /* 0x0269100000 */
            .ctrl_size        = 0x00010000u,
            .avd_version      = 3u,
            .ads_present      = 1u,
            .decode_sps       = 84000u,
            .h264_level       = 42u,
            .reset_id         = 0u,
            .irq_count        = 7u,
            .irqs_aic         = { 540u, 541u, 542u, 543u, 544u, 545u, 546u, 0u },
            .el2_remapped_spi = 719u,
            .dart = {
                .name             = "dart-avd",
                .version          = APPLE_MEDIA_DART_T8020,
                .dart_id          = 20u,
                .phys_base        = 0x0269010000ULL,
                .size             = 0x00004000u,
                .irq_aic          = 547u,
                .sid_count        = 16u,
                .active_sid_count = 2u,
                .active_sids      = { 0u, 1u, 0u, 0u },
                .vm_base          = 0x000000000ULL,
                .vm_size          = 0x0FFFF0000ULL
            },
            .pmgr_count       = 0u
        },
        .ave = {
            .engine_count       = 1u,
            .firmware_preloaded = true,
            .reg_count          = 1u,
            .regs               = { { 0x0267100000ULL, 0x0045C000u, 0u } },
            .irq_count          = 0u,
            .el2_remapped_spi   = 720u,
            .dart = {
                .name             = "dart-ave",
                .version          = APPLE_MEDIA_DART_T8020,
                .phys_base        = 0x0267030000ULL,
                .size             = 0x00004000u,
                .sid_count        = 16u,
                .active_sid_count = 1u,
                .active_sids      = { 0u, 0u, 0u, 0u },
                .vm_base          = 0x0800000000ULL,
                .vm_size          = 0x07FFFF0000ULL
            },
            .pmgr_count         = 0u
        },
        .ajp = {
            .unit_count       = 2u,
            .el2_remapped_spi = 721u,
            .units = {
                {
                    .phys_base = 0x0265000000ULL,
                    .size      = 0x00004000u,
                    .irq_aic   = 598u,
                    .dart = {
                        .name = "dart-jpeg0", .version = APPLE_MEDIA_DART_T8020,
                        .phys_base = 0x0265004000ULL, .size = 0x00004000u,
                        .sid_count = 16u, .active_sid_count = 1u,
                        .vm_base = 0x4000ULL, .vm_size = 0x0FFFF0000ULL
                    }
                },
                {
                    .phys_base = 0x0265008000ULL,
                    .size      = 0x00004000u,
                    .irq_aic   = 601u,
                    .dart = {
                        .name = "dart-jpeg1", .version = APPLE_MEDIA_DART_T8020,
                        .phys_base = 0x026500C000ULL, .size = 0x00004000u,
                        .sid_count = 16u, .active_sid_count = 1u,
                        .vm_base = 0x4000ULL, .vm_size = 0x0FFFF0000ULL
                    }
                }
            },
            .pmgr_count       = 0u
        },
        .apr = { .present = false, .engine_count = 0u },
        .msr = { .present = true, .engine_count = 1u, .reg0_base = 0x0263000000ULL, .reg0_size = 0x00028000u }
    }
};

size_t apple_media_soc_profile_count(void)
{
    return sizeof(g_apple_media_profiles) / sizeof(g_apple_media_profiles[0]);
}

const apple_media_soc_profile_t *apple_media_soc_find_by_id(apple_media_soc_id_t soc_id)
{
    size_t n = apple_media_soc_profile_count();
    for (size_t i = 0u; i < n; ++i) {
        if (g_apple_media_profiles[i].soc_id == soc_id) {
            return &g_apple_media_profiles[i];
        }
    }
    return NULL;
}

const apple_media_soc_profile_t *apple_media_soc_find_by_hid(const char *acpi_hid)
{
    size_t n = apple_media_soc_profile_count();
    if (acpi_hid == NULL || acpi_hid[0] == '\0') {
        return NULL;
    }
    for (size_t i = 0u; i < n; ++i) {
        if (amed_str_contains_ci(acpi_hid, g_apple_media_profiles[i].acpi_hid)) {
            return &g_apple_media_profiles[i];
        }
    }
    /* Generic ACPI\APPL000E defaults to live-verified T8112 M2 profile */
    if (amed_str_contains_ci(acpi_hid, "APPL000E")) {
        return &g_apple_media_profiles[0];
    }
    return NULL;
}

bool apple_media_soc_supports_codec(const apple_media_soc_profile_t *prof,
                                    apple_media_codec_t codec,
                                    apple_media_direction_t dir)
{
    if (prof == NULL) {
        return false;
    }
    if (dir == APPLE_MEDIA_DIR_DECODE) {
        switch (codec) {
        case APPLE_MEDIA_CODEC_H264:
            return (prof->cap_flags & APPLE_MEDIA_CAP_AVD_H264_DEC) != 0ULL;
        case APPLE_MEDIA_CODEC_HEVC:
            return (prof->cap_flags & APPLE_MEDIA_CAP_AVD_HEVC_DEC) != 0ULL;
        case APPLE_MEDIA_CODEC_VP9:
            return (prof->cap_flags & APPLE_MEDIA_CAP_AVD_VP9_DEC) != 0ULL;
        case APPLE_MEDIA_CODEC_JPEG:
            return (prof->cap_flags & APPLE_MEDIA_CAP_AJP_JPEG_DEC) != 0ULL;
        case APPLE_MEDIA_CODEC_PRORES:
            return prof->hw_prores && ((prof->cap_flags & APPLE_MEDIA_CAP_APR_PRORES) != 0ULL);
        case APPLE_MEDIA_CODEC_AV1:
            return prof->hw_av1_decode && ((prof->cap_flags & APPLE_MEDIA_CAP_AVD_AV1_DEC) != 0ULL);
        default:
            return false;
        }
    } else if (dir == APPLE_MEDIA_DIR_ENCODE) {
        switch (codec) {
        case APPLE_MEDIA_CODEC_H264:
            return (prof->cap_flags & APPLE_MEDIA_CAP_AVE_H264_ENC) != 0ULL;
        case APPLE_MEDIA_CODEC_HEVC:
            return (prof->cap_flags & APPLE_MEDIA_CAP_AVE_HEVC_ENC) != 0ULL;
        case APPLE_MEDIA_CODEC_PRORES:
            return prof->hw_prores && ((prof->cap_flags & APPLE_MEDIA_CAP_APR_PRORES) != 0ULL);
        default:
            return false;
        }
    }
    return false;
}

/* ==========================================================================
 * PMGR Power-Domain Control (Parent-First Power-On, Reverse Power-Off)
 * ========================================================================== */

apple_media_status_t apple_media_pmgr_set_domain(const apple_media_mmio_ops_t *mmio,
                                                 const apple_media_pmgr_domain_t *dom,
                                                 bool power_on)
{
    uint32_t target = power_on ? APPLE_PMGR_PS_ACTIVE : APPLE_PMGR_PS_OFF;
    uint32_t cur;

    if (mmio == NULL || dom == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    cur = amed_mmio_r32(mmio, dom->bank, dom->ps_offset);
    cur = (cur & ~APPLE_PMGR_PS_TARGET_MASK) | target;
    amed_mmio_w32(mmio, dom->bank, dom->ps_offset, cur);

    for (uint32_t i = 0u; i < APPLE_PMGR_POLL_MAX; ++i) {
        uint32_t v = amed_mmio_r32(mmio, dom->bank, dom->ps_offset);
        uint32_t actual = (v & APPLE_PMGR_PS_ACTUAL_MASK) >> APPLE_PMGR_PS_ACTUAL_SHIFT;
        if (actual == target) {
            return APPLE_MEDIA_OK;
        }
        amed_udelay(mmio, 1u);
    }
    return APPLE_MEDIA_ERR_TIMEOUT;
}

apple_media_status_t apple_media_pmgr_reset_domain(const apple_media_mmio_ops_t *mmio,
                                                   const apple_media_pmgr_domain_t *dom)
{
    uint32_t cur;

    if (mmio == NULL || dom == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    cur = amed_mmio_r32(mmio, dom->bank, dom->ps_offset);
    amed_mmio_w32(mmio, dom->bank, dom->ps_offset, cur | APPLE_PMGR_PS_RESET);
    amed_udelay(mmio, 10u);
    amed_mmio_w32(mmio, dom->bank, dom->ps_offset, cur & ~APPLE_PMGR_PS_RESET);
    amed_udelay(mmio, 10u);
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_media_pmgr_power_chain(const apple_media_mmio_ops_t *mmio,
                                                  const apple_media_pmgr_domain_t *domains,
                                                  uint32_t count,
                                                  bool power_on)
{
    if (mmio == NULL || (count > 0u && domains == NULL)) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (count > APPLE_MEDIA_MAX_PMGR_DOMAINS) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    if (power_on) {
        for (uint32_t i = 0u; i < count; ++i) {
            apple_media_status_t st = apple_media_pmgr_set_domain(mmio, &domains[i], true);
            if (st != APPLE_MEDIA_OK) {
                return st;
            }
        }
    } else {
        for (uint32_t i = count; i > 0u; --i) {
            apple_media_status_t st = apple_media_pmgr_set_domain(mmio, &domains[i - 1u], false);
            if (st != APPLE_MEDIA_OK) {
                return st;
            }
        }
    }
    return APPLE_MEDIA_OK;
}
