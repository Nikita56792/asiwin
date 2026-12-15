/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ane_soc.c - Live-ADT-Verified Multi-SoC Apple Neural Engine Profiles
 *
 * Ground-truth hardware extraction sources:
 *   - T8112 (Apple M2, Mac14,2): 100% live-verified directly from binary ADT
 *     `/Volumes/w11-dev/cache/mac14_2_adt_live.bin` (`/arm-io/ane`,
 *     `/arm-io/dart-ane`, `/arm-io/pmgr`).
 *   - T6041 (Apple M4 Max, Mac16,5): 100% live-verified directly from IODT
 *     `/Volumes/w11-dev/cache/mac16_5_iodt_raw.txt` (`ane0@84000000`,
 *     `dart-ane0@85800000`).
 *   - T8103 (M1), T6020/T6021 (M2 Pro/Max), T8132 (M4): reference SoC maps
 *     aligned with Asahi Linux & Apple Silicon platform conventions (flagged
 *     `live_adt_verified = false` until captured from live hardware).
 *
 * Freestanding C11: zero libc, zero FPU, bounded MMIO polling.
 */

#include "apple_ane_soc.h"

static char aane_toupper_ascii(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - ('a' - 'A'));
    }
    return c;
}

static bool aane_str_contains_ci(const char *hay, const char *needle)
{
    if (hay == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }
    for (size_t i = 0u; hay[i] != '\0'; ++i) {
        size_t j = 0u;
        while (needle[j] != '\0' && hay[i + j] != '\0' &&
               aane_toupper_ascii(hay[i + j]) == aane_toupper_ascii(needle[j])) {
            j++;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

static uint32_t aane_mmio_r32(const apple_ane_mmio_ops_t *mmio,
                              uint32_t bank,
                              uint32_t offset)
{
    if (mmio == NULL || mmio->read32 == NULL) {
        return 0u;
    }
    return mmio->read32(mmio->ctx, bank, offset);
}

static void aane_mmio_w32(const apple_ane_mmio_ops_t *mmio,
                          uint32_t bank,
                          uint32_t offset,
                          uint32_t val)
{
    if (mmio != NULL && mmio->write32 != NULL) {
        mmio->write32(mmio->ctx, bank, offset, val);
    }
}

static void aane_udelay(const apple_ane_mmio_ops_t *mmio, uint32_t us)
{
    if (mmio != NULL && mmio->udelay != NULL) {
        mmio->udelay(mmio->ctx, us);
    }
}

/* ==========================================================================
 * Multi-SoC Apple Neural Engine Descriptor Table
 * ========================================================================== */

static const apple_ane_soc_profile_t g_apple_ane_profiles[] = {
    {
        /*
         * 1. PRIMARY TARGET: Apple M2 (T8112 / Mac14,2) — H14 16-core ANE (15.8 TOPS)
         * 100% Ground-Truth Live ADT Verified (`/Volumes/w11-dev/cache/mac14_2_adt_live.bin`)
         *
         * Live ADT `/arm-io/ane`:
         *   compatible    = "ane,t8020", ane-type = 0x80 (128 = H14)
         *   reg[0]        = 0x026A000000 size 0x02000000 (trimmed to 0x01800000 for ACPI non-overlap)
         *   reg[1]        = 0x023B700000 size 0x00018000 (PMGR1: MMX/ANE_SYS/ANE_CPU)
         *   reg[2]        = 0x023B724000 size 0x00004000 (PMGR1 ANE perf/DVFS)
         *   interrupts    = 520 (AIC2; COLLIDES w/ MSI [512..703] -> Wave 32 SPI 722!)
         *   pre-loaded    = 1, segment-names = "__TEXT;__DATA"
         *   power-gates   = 0x185 (ANE-SYS-V -> ANE_SYS 0x88 -> MMX 0x5D)
         *
         * Live ADT `/arm-io/dart-ane`:
         *   compatible    = "dart,t8110", dart-id = 23 (0x17), sid-count = 16, bypass-15
         *   reg[0]        = 0x026B800000 size 0x4000 (DARTLLT)
         *   reg[1]        = 0x026B810000 size 0x4000 (DARTBRD)
         *   reg[2]        = 0x026B820000 size 0x4000 (DARTBWR)
         *   reg[3]        = 0x026B804000 size 0x4000 (DAPFLLT — EL2 dapf_init required!)
         *   interrupts    = 521 (AIC2; COLLIDES w/ MSI [512..703] -> Wave 32 SPI 722!)
         *   mapper-ane    = sid 0, vm-base = 0x0800000000, vm-size = 0x07FFFF0000
         */
        .soc_id            = APPLE_ANE_SOC_T8112,
        .ane_gen           = APPLE_ANE_GEN_H14,
        .soc_name          = "T8112",
        .marketing_name    = "Apple M2 (Mac14,2, H14 16-core ANE)",
        .acpi_hid          = "APN08112",
        .adt_compatible    = "ane,t8020",
        .dts_compatible    = "apple,t8112-ane",
        .ane_type          = 0x00000080u,
        .core_count        = 16u,
        .peak_tops_x10     = 158u, /* 15.8 TOPS */
        .sram_size_kib     = 32768u, /* 32 MiB */
        .pa_bits           = 36u,
        .preloaded_fw      = true,
        .live_adt_verified = true,
        .cap_flags         = APPLE_ANE_CAP_FP16           |
                             APPLE_ANE_CAP_INT8           |
                             APPLE_ANE_CAP_DART_T8110     |
                             APPLE_ANE_CAP_TRIPLE_DART    |
                             APPLE_ANE_CAP_PRELOADED_FW   |
                             APPLE_ANE_CAP_IDLE_D3_GATING |
                             APPLE_ANE_CAP_UMA_COHERENT,
        .engine_base       = 0x026A000000ULL,
        .engine_raw_size   = 0x02000000u,
        .engine_trim_size  = 0x01800000u, /* [0x26A000000..0x26B7FFFFF], disjoint from dart-ane */
        .pmgr_base         = 0x023B700000ULL,
        .pmgr_size         = 0x00018000u,
        .pmgr_perf_base    = 0x023B724000ULL,
        .pmgr_perf_size    = 0x00004000u,
        .ane_irq_aic       = 520u,
        .el2_remapped_spi  = APPLE_ANE_EL2_REMAPPED_SPI, /* 722 */
        .dart = {
            .name             = "dart-ane",
            .version          = APPLE_ANE_DART_T8110,
            .dart_id          = 23u,
            .llt_base         = 0x026B800000ULL,
            .llt_size         = 0x00004000u,
            .brd_base         = 0x026B810000ULL,
            .brd_size         = 0x00004000u,
            .bwr_base         = 0x026B820000ULL,
            .bwr_size         = 0x00004000u,
            .dapf_base        = 0x026B804000ULL,
            .dapf_size        = 0x00004000u,
            .irq_aic          = 521u,
            .sid_count        = 16u,
            .active_sid_count = 1u,
            .active_sids      = { 0u, 0u, 0u, 0u }, /* mapper-ane @ SID 0 */
            .has_bypass       = true,
            .bypass_sid       = 15u,
            .requires_dapf    = true,
            .vm_base          = 0x0800000000ULL, /* 32 GiB */
            .vm_size          = 0x07FFFF0000ULL  /* ~32 GiB window */
        },
        /* Parent-first live-ADT PMGR DAG: MMX (0x5D) -> ANE_SYS (0x88) -> ANE_CPU (0xD1) */
        .pmgr_count        = 3u,
        .pmgr = {
            { "MMX",     0x05Du, APPLE_ANE_BANK_PMGR, 0x023B700368ULL, 0x0368u, 0u },
            { "ANE_SYS", 0x088u, APPLE_ANE_BANK_PMGR, 0x023B7004A8ULL, 0x04A8u, 0x05Du },
            { "ANE_CPU", 0x0D1u, APPLE_ANE_BANK_PMGR, 0x023B70C008ULL, 0xC008u, 0x088u }
        }
    },
    {
        /*
         * 2. Apple M1 (T8103) — H13 16-core ANE (11.0 TOPS, DART-T8020)
         * Reference baseline aligned with Asahi Linux `t8103` & `eiln/ane`.
         */
        .soc_id            = APPLE_ANE_SOC_T8103,
        .ane_gen           = APPLE_ANE_GEN_H13,
        .soc_name          = "T8103",
        .marketing_name    = "Apple M1 (T8103, H13 16-core ANE)",
        .acpi_hid          = "APN08103",
        .adt_compatible    = "ane,t8020",
        .dts_compatible    = "apple,t8103-ane",
        .ane_type          = 0x00000060u,
        .core_count        = 16u,
        .peak_tops_x10     = 110u, /* 11.0 TOPS */
        .sram_size_kib     = 32768u,
        .pa_bits           = 36u,
        .preloaded_fw      = false, /* H13 M1 supports direct host TQ submission */
        .live_adt_verified = false,
        .cap_flags         = APPLE_ANE_CAP_FP16           |
                             APPLE_ANE_CAP_INT8           |
                             APPLE_ANE_CAP_DART_T8020     |
                             APPLE_ANE_CAP_TRIPLE_DART    |
                             APPLE_ANE_CAP_IDLE_D3_GATING |
                             APPLE_ANE_CAP_UMA_COHERENT,
        .engine_base       = 0x026A000000ULL,
        .engine_raw_size   = 0x02000000u,
        .engine_trim_size  = 0x01800000u,
        .pmgr_base         = 0x023B700000ULL,
        .pmgr_size         = 0x00018000u,
        .pmgr_perf_base    = 0x023B724000ULL,
        .pmgr_perf_size    = 0x00004000u,
        .ane_irq_aic       = 496u,
        .el2_remapped_spi  = APPLE_ANE_EL2_REMAPPED_SPI, /* 722 */
        .dart = {
            .name             = "dart-ane",
            .version          = APPLE_ANE_DART_T8020,
            .dart_id          = 16u,
            .llt_base         = 0x026B800000ULL,
            .llt_size         = 0x00004000u,
            .brd_base         = 0x026B808000ULL,
            .brd_size         = 0x00004000u,
            .bwr_base         = 0x026B810000ULL,
            .bwr_size         = 0x00004000u,
            .dapf_base        = 0x026B804000ULL,
            .dapf_size        = 0x00004000u,
            .irq_aic          = 497u,
            .sid_count        = 16u,
            .active_sid_count = 1u,
            .active_sids      = { 0u, 0u, 0u, 0u },
            .has_bypass       = false,
            .bypass_sid       = 0u,
            .requires_dapf    = false,
            .vm_base          = 0x0000004000ULL,
            .vm_size          = 0x00FFFFC000ULL
        },
        .pmgr_count        = 2u,
        .pmgr = {
            { "MMX",     0x05Du, APPLE_ANE_BANK_PMGR, 0x023B700368ULL, 0x0368u, 0u },
            { "ANE_SYS", 0x088u, APPLE_ANE_BANK_PMGR, 0x023B7004A8ULL, 0x04A8u, 0x05Du }
        }
    },
    {
        /*
         * 3. Apple M2 Pro (T6020) — H14 16-core ANE (15.8 TOPS, 42-bit PA)
         */
        .soc_id            = APPLE_ANE_SOC_T6020,
        .ane_gen           = APPLE_ANE_GEN_H14,
        .soc_name          = "T6020",
        .marketing_name    = "Apple M2 Pro (T6020, H14 16-core ANE)",
        .acpi_hid          = "APN06020",
        .adt_compatible    = "ane,t8020",
        .dts_compatible    = "apple,t6020-ane",
        .ane_type          = 0x00000080u,
        .core_count        = 16u,
        .peak_tops_x10     = 158u, /* 15.8 TOPS */
        .sram_size_kib     = 32768u,
        .pa_bits           = 42u,
        .preloaded_fw      = true,
        .live_adt_verified = false,
        .cap_flags         = APPLE_ANE_CAP_FP16           |
                             APPLE_ANE_CAP_INT8           |
                             APPLE_ANE_CAP_DART_T8110     |
                             APPLE_ANE_CAP_TRIPLE_DART    |
                             APPLE_ANE_CAP_PRELOADED_FW   |
                             APPLE_ANE_CAP_IDLE_D3_GATING |
                             APPLE_ANE_CAP_UMA_COHERENT,
        .engine_base       = 0x0390000000ULL,
        .engine_raw_size   = 0x02000000u,
        .engine_trim_size  = 0x01800000u,
        .pmgr_base         = 0x038E000000ULL,
        .pmgr_size         = 0x00018000u,
        .pmgr_perf_base    = 0x038E024000ULL,
        .pmgr_perf_size    = 0x00004000u,
        .ane_irq_aic       = 840u,
        .el2_remapped_spi  = APPLE_ANE_EL2_REMAPPED_SPI, /* 722 */
        .dart = {
            .name             = "dart-ane",
            .version          = APPLE_ANE_DART_T8110,
            .dart_id          = 23u,
            .llt_base         = 0x0391800000ULL,
            .llt_size         = 0x00004000u,
            .brd_base         = 0x0391810000ULL,
            .brd_size         = 0x00004000u,
            .bwr_base         = 0x0391820000ULL,
            .bwr_size         = 0x00004000u,
            .dapf_base        = 0x0391804000ULL,
            .dapf_size        = 0x00004000u,
            .irq_aic          = 841u,
            .sid_count        = 16u,
            .active_sid_count = 1u,
            .active_sids      = { 0u, 0u, 0u, 0u },
            .has_bypass       = true,
            .bypass_sid       = 15u,
            .requires_dapf    = true,
            .vm_base          = 0x010000000000ULL,
            .vm_size          = 0x0007FFFF0000ULL
        },
        .pmgr_count        = 2u,
        .pmgr = {
            { "MMX",     0x05Du, APPLE_ANE_BANK_PMGR, 0x038E000368ULL, 0x0368u, 0u },
            { "ANE_SYS", 0x088u, APPLE_ANE_BANK_PMGR, 0x038E0004A8ULL, 0x04A8u, 0x05Du }
        }
    },
    {
        /*
         * 4. Apple M2 Max (T6021) — H14 16-core ANE (15.8 TOPS, 42-bit PA)
         */
        .soc_id            = APPLE_ANE_SOC_T6021,
        .ane_gen           = APPLE_ANE_GEN_H14,
        .soc_name          = "T6021",
        .marketing_name    = "Apple M2 Max (T6021, H14 16-core ANE)",
        .acpi_hid          = "APN06021",
        .adt_compatible    = "ane,t8020",
        .dts_compatible    = "apple,t6021-ane",
        .ane_type          = 0x00000080u,
        .core_count        = 16u,
        .peak_tops_x10     = 158u, /* 15.8 TOPS */
        .sram_size_kib     = 32768u,
        .pa_bits           = 42u,
        .preloaded_fw      = true,
        .live_adt_verified = false,
        .cap_flags         = APPLE_ANE_CAP_FP16           |
                             APPLE_ANE_CAP_INT8           |
                             APPLE_ANE_CAP_DART_T8110     |
                             APPLE_ANE_CAP_TRIPLE_DART    |
                             APPLE_ANE_CAP_PRELOADED_FW   |
                             APPLE_ANE_CAP_IDLE_D3_GATING |
                             APPLE_ANE_CAP_UMA_COHERENT,
        .engine_base       = 0x0390000000ULL,
        .engine_raw_size   = 0x02000000u,
        .engine_trim_size  = 0x01800000u,
        .pmgr_base         = 0x038E000000ULL,
        .pmgr_size         = 0x00018000u,
        .pmgr_perf_base    = 0x038E024000ULL,
        .pmgr_perf_size    = 0x00004000u,
        .ane_irq_aic       = 840u,
        .el2_remapped_spi  = APPLE_ANE_EL2_REMAPPED_SPI, /* 722 */
        .dart = {
            .name             = "dart-ane",
            .version          = APPLE_ANE_DART_T8110,
            .dart_id          = 23u,
            .llt_base         = 0x0391800000ULL,
            .llt_size         = 0x00004000u,
            .brd_base         = 0x0391810000ULL,
            .brd_size         = 0x00004000u,
            .bwr_base         = 0x0391820000ULL,
            .bwr_size         = 0x00004000u,
            .dapf_base        = 0x0391804000ULL,
            .dapf_size        = 0x00004000u,
            .irq_aic          = 841u,
            .sid_count        = 16u,
            .active_sid_count = 1u,
            .active_sids      = { 0u, 0u, 0u, 0u },
            .has_bypass       = true,
            .bypass_sid       = 15u,
            .requires_dapf    = true,
            .vm_base          = 0x010000000000ULL,
            .vm_size          = 0x0007FFFF0000ULL
        },
        .pmgr_count        = 2u,
        .pmgr = {
            { "MMX",     0x05Du, APPLE_ANE_BANK_PMGR, 0x038E000368ULL, 0x0368u, 0u },
            { "ANE_SYS", 0x088u, APPLE_ANE_BANK_PMGR, 0x038E0004A8ULL, 0x04A8u, 0x05Du }
        }
    },
    {
        /*
         * 5. Apple M4 (T8132 / Mac16,13) — H16 16-core ANE (38.0 TOPS, 42-bit PA)
         * Live-verified from Mac16,13 T8132 binary ADT:
         *   ane      : reg[0] 0x0500000000 (sz 0x2000000, trimmed 0x1800000 before dart-ane)
         *              reg[1] 0x0380700000 (sz 0x18000, PMGR)
         *              reg[2] 0x0380724000 (sz 0x4000, PMGR perf)
         *              reg[3] 0x03803C0000 (sz 0x30000, aux[0])
         *              compatible = "ane,t8020", ane-type = 0x100 (256)
         *              interrupts = {629, 642}, power-gates = {0x124 (ANE-SYS-V -> 0x09B ANE_SYS),
         *              0x18C (ANE-SYS-V-PMP)} -> PMGR PS regs +0x0570 (ANE_SYS), +0xC008 (ANE_CPU)
         *   dart-ane : reg[0] 0x0501800000 (sz 0xC000, DARTLLT)
         *              reg[1] 0x0501820000 (sz 0xC000, DARTBRD)
         *              reg[2] 0x0501840000 (sz 0xC000, DARTBWR)
         *              reg[3] 0x0501810000 (sz 0x4000, DAPFLLT)
         *              dart-id = 25, irq = 630, sid = [0, 0xa, 0xb, 0xf], bypass-10, mappers {0, 11},
         *              vm-base = 0x10000000000, vm-size = 0x30000000000
         */
        .soc_id            = APPLE_ANE_SOC_T8132,
        .ane_gen           = APPLE_ANE_GEN_H16,
        .soc_name          = "T8132",
        .marketing_name    = "Apple M4 (T8132, H16 16-core ANE)",
        .acpi_hid          = "APN08132",
        .adt_compatible    = "ane,t8020",
        .dts_compatible    = "apple,t8132-ane",
        .ane_type          = 0x00000100u,
        .core_count        = 16u,
        .peak_tops_x10     = 380u, /* 38.0 TOPS */
        .sram_size_kib     = 65536u,
        .pa_bits           = 42u,
        .preloaded_fw      = true,
        .live_adt_verified = true,
        .cap_flags         = APPLE_ANE_CAP_FP16           |
                             APPLE_ANE_CAP_INT8           |
                             APPLE_ANE_CAP_BF16           |
                             APPLE_ANE_CAP_DART_T8110     |
                             APPLE_ANE_CAP_TRIPLE_DART    |
                             APPLE_ANE_CAP_PRELOADED_FW   |
                             APPLE_ANE_CAP_IDLE_D3_GATING |
                             APPLE_ANE_CAP_UMA_COHERENT,
        .engine_base       = 0x0500000000ULL,
        .engine_raw_size   = 0x02000000u,
        .engine_trim_size  = 0x01800000u, /* [0x500000000..0x5017FFFFF], disjoint from dart-ane */
        .engine_upper_base = 0x0501850000ULL,
        .engine_upper_size = 0x007B0000u, /* [0x501850000..0x501FFFFFF], H16 Scratch/DB/CE/Telemetry */
        .pmgr_base         = 0x0380700000ULL,
        .pmgr_size         = 0x00018000u,
        .pmgr_perf_base    = 0x0380724000ULL,
        .pmgr_perf_size    = 0x00004000u,
        .aux_regs = {
            { 0x03803C0000ULL, 0x00030000u }, /* reg[3] live Mac16,13 verified */
            { 0ULL, 0u },
            { 0ULL, 0u },
            { 0ULL, 0u }
        },
        .ane_irq_aic       = 629u,
        .el2_remapped_spi  = APPLE_ANE_EL2_REMAPPED_SPI, /* 722 */
        .dart = {
            .name             = "dart-ane",
            .version          = APPLE_ANE_DART_T8110,
            .dart_id          = 25u,
            .llt_base         = 0x0501800000ULL,
            .llt_size         = 0x0000C000u,
            .brd_base         = 0x0501820000ULL,
            .brd_size         = 0x0000C000u,
            .bwr_base         = 0x0501840000ULL,
            .bwr_size         = 0x0000C000u,
            .dapf_base        = 0x0501810000ULL,
            .dapf_size        = 0x00004000u,
            .irq_aic          = 630u,
            .sid_count        = 16u,
            .active_sid_count = 2u,
            .active_sids      = { 0u, 11u, 0u, 0u }, /* mapper-ane + mapper-ane-mpm */
            .has_bypass       = true,
            .bypass_sid       = 10u,                 /* Live Mac16,13 ADT bypass-10 */
            .requires_dapf    = true,
            .vm_base          = 0x010000000000ULL,
            .vm_size          = 0x030000000000ULL
        },
        .pmgr_count        = 2u,
        .pmgr = {
            { "ANE_SYS", 0x124u, APPLE_ANE_BANK_PMGR, 0x0380700570ULL, 0x0570u, 0u },
            { "ANE_CPU", 0x18Cu, APPLE_ANE_BANK_PMGR, 0x038070C008ULL, 0xC008u, 0x124u }
        }
    },
    {
        /*
         * 6. Apple M4 Pro (T6040) — H16 16-core ANE (38.0 TOPS, 42-bit PA)
         */
        .soc_id            = APPLE_ANE_SOC_T6040,
        .ane_gen           = APPLE_ANE_GEN_H16,
        .soc_name          = "T6040",
        .marketing_name    = "Apple M4 Pro (T6040, H16 16-core ANE)",
        .acpi_hid          = "APN06040",
        .adt_compatible    = "ane,t8020",
        .dts_compatible    = "apple,t6040-ane",
        .ane_type          = 0x00000110u,
        .core_count        = 16u,
        .peak_tops_x10     = 380u, /* 38.0 TOPS */
        .sram_size_kib     = 65536u,
        .pa_bits           = 42u,
        .preloaded_fw      = true,
        .live_adt_verified = false,
        .cap_flags         = APPLE_ANE_CAP_FP16           |
                             APPLE_ANE_CAP_INT8           |
                             APPLE_ANE_CAP_BF16           |
                             APPLE_ANE_CAP_DART_T8110     |
                             APPLE_ANE_CAP_TRIPLE_DART    |
                             APPLE_ANE_CAP_PRELOADED_FW   |
                             APPLE_ANE_CAP_IDLE_D3_GATING |
                             APPLE_ANE_CAP_UMA_COHERENT,
        .engine_base       = 0x0484000000ULL,
        .engine_raw_size   = 0x02000000u,
        .engine_trim_size  = 0x01800000u,
        .engine_upper_base = 0x0485850000ULL,
        .engine_upper_size = 0x007B0000u,
        .pmgr_base         = 0x0502280000ULL,
        .pmgr_size         = 0x00018000u,
        .pmgr_perf_base    = 0x05022A0000ULL,
        .pmgr_perf_size    = 0x00004000u,
        .aux_regs = {
            { 0x05003C0000ULL, 0x00030000u }, /* reg[3] */
            { 0x0212000000ULL, 0x00FF4000u }, /* reg[4] */
            { 0x0522000000ULL, 0x02000000u }, /* reg[5] */
            { 0x0508374000ULL, 0x00004000u }  /* reg[6] */
        },
        .ane_irq_aic       = 1054u,
        .el2_remapped_spi  = APPLE_ANE_EL2_REMAPPED_SPI, /* 722 */
        .dart = {
            .name             = "dart-ane0",
            .version          = APPLE_ANE_DART_T8110,
            .dart_id          = 35u,
            .llt_base         = 0x0485800000ULL,
            .llt_size         = 0x0000C000u,
            .brd_base         = 0x0485820000ULL,
            .brd_size         = 0x0000C000u,
            .bwr_base         = 0x0485840000ULL,
            .bwr_size         = 0x0000C000u,
            .dapf_base        = 0x0485810000ULL,
            .dapf_size        = 0x00004000u,
            .irq_aic          = 1055u,
            .sid_count        = 16u,
            .active_sid_count = 2u,
            .active_sids      = { 0u, 11u, 0u, 0u }, /* mapper-ane0 @ 0, mapper-ane0-mpm @ 0xB */
            .has_bypass       = true,
            .bypass_sid       = 15u,
            .requires_dapf    = true,
            .vm_base          = 0x010000000000ULL,
            .vm_size          = 0x0007FFFF0000ULL
        },
        .pmgr_count        = 2u,
        .pmgr = {
            { "ANE0_SYS", 0x193u, APPLE_ANE_BANK_PMGR, 0x05022804A8ULL, 0x04A8u, 0u },
            { "ANE0_CPU", 0x1EDu, APPLE_ANE_BANK_PMGR, 0x050228C008ULL, 0xC008u, 0x193u }
        }
    },
    {
        /*
         * 7. Apple M4 Max (T6041 / Mac16,5) — H16 16-core ANE (38.0 TOPS, 42-bit PA)
         * 100% Ground-Truth Live IODT Verified (`/Volumes/w11-dev/cache/mac16_5_iodt_raw.txt`)
         *
         * Live IODT `ane0@84000000`:
         *   compatible   = "ane,t8020", ane-type = 0x110 (272 = H16)
         *   reg[0]       = 0x0484000000 size 0x02000000 (trimmed to 0x01800000 before dart-ane0)
         *   reg[1]       = 0x0502280000 size 0x00018000 (PMGR)
         *   reg[2]       = 0x05022A0000 size 0x00004000 (PMGR perf)
         *   interrupts   = 1054 (AIC3 > 1019 GICv3 ceiling -> Wave 32 SPI 722!)
         *   pre-loaded   = 1, segment-names = "__TEXT;__DATA"
         *
         * Live IODT `dart-ane0@85800000`:
         *   compatible   = "dart,t8110", dart-id = 0x23 (35)
         *   reg[0]       = 0x0485800000 size 0xC000 (DARTLLT)
         *   reg[1]       = 0x0485820000 size 0xC000 (DARTBRD)
         *   reg[2]       = 0x0485840000 size 0xC000 (DARTBWR)
         *   reg[3]       = 0x0485810000 size 0x4000 (DAPFLLT)
         *   interrupts   = 1055 (AIC3 > 1019 -> Wave 32 SPI 722!)
         *   mappers      = mapper-ane0 (SID 0), mapper-ane0-mpm (SID 0xB = 11)
         */
        .soc_id            = APPLE_ANE_SOC_T6041,
        .ane_gen           = APPLE_ANE_GEN_H16,
        .soc_name          = "T6041",
        .marketing_name    = "Apple M4 Max (Mac16,5, H16 16-core ANE)",
        .acpi_hid          = "APN06041",
        .adt_compatible    = "ane,t8020",
        .dts_compatible    = "apple,t6041-ane",
        .ane_type          = 0x00000110u,
        .core_count        = 16u,
        .peak_tops_x10     = 380u, /* 38.0 TOPS */
        .sram_size_kib     = 65536u,
        .pa_bits           = 42u,
        .preloaded_fw      = true,
        .live_adt_verified = true,
        .cap_flags         = APPLE_ANE_CAP_FP16           |
                             APPLE_ANE_CAP_INT8           |
                             APPLE_ANE_CAP_BF16           |
                             APPLE_ANE_CAP_DART_T8110     |
                             APPLE_ANE_CAP_TRIPLE_DART    |
                             APPLE_ANE_CAP_PRELOADED_FW   |
                             APPLE_ANE_CAP_IDLE_D3_GATING |
                             APPLE_ANE_CAP_UMA_COHERENT,
        .engine_base       = 0x0484000000ULL,
        .engine_raw_size   = 0x02000000u,
        .engine_trim_size  = 0x01800000u,
        .engine_upper_base = 0x0485850000ULL,
        .engine_upper_size = 0x007B0000u,
        .pmgr_base         = 0x0502280000ULL,
        .pmgr_size         = 0x00018000u,
        .pmgr_perf_base    = 0x05022A0000ULL,
        .pmgr_perf_size    = 0x00004000u,
        .aux_regs = {
            { 0x05003C0000ULL, 0x00030000u }, /* reg[3] */
            { 0x0212000000ULL, 0x00FF4000u }, /* reg[4] */
            { 0x0522000000ULL, 0x02000000u }, /* reg[5] */
            { 0x0508374000ULL, 0x00004000u }  /* reg[6] */
        },
        .ane_irq_aic       = 1054u,
        .el2_remapped_spi  = APPLE_ANE_EL2_REMAPPED_SPI, /* 722 */
        .dart = {
            .name             = "dart-ane0",
            .version          = APPLE_ANE_DART_T8110,
            .dart_id          = 35u,
            .llt_base         = 0x0485800000ULL,
            .llt_size         = 0x0000C000u,
            .brd_base         = 0x0485820000ULL,
            .brd_size         = 0x0000C000u,
            .bwr_base         = 0x0485840000ULL,
            .bwr_size         = 0x0000C000u,
            .dapf_base        = 0x0485810000ULL,
            .dapf_size        = 0x00004000u,
            .irq_aic          = 1055u,
            .sid_count        = 16u,
            .active_sid_count = 2u,
            .active_sids      = { 0u, 11u, 0u, 0u }, /* mapper-ane0 @ 0, mapper-ane0-mpm @ 0xB */
            .has_bypass       = true,
            .bypass_sid       = 15u,
            .requires_dapf    = true,
            .vm_base          = 0x010000000000ULL,
            .vm_size          = 0x0007FFFF0000ULL
        },
        .pmgr_count        = 2u,
        .pmgr = {
            { "ANE0_SYS", 0x193u, APPLE_ANE_BANK_PMGR, 0x05022804A8ULL, 0x04A8u, 0u },
            { "ANE0_CPU", 0x1EDu, APPLE_ANE_BANK_PMGR, 0x050228C008ULL, 0xC008u, 0x193u }
        }
    }
};

/* ==========================================================================
 * Profile Lookup & Strict Physical BAR Matching
 * ========================================================================== */

size_t apple_ane_soc_profile_count(void)
{
    return sizeof(g_apple_ane_profiles) / sizeof(g_apple_ane_profiles[0]);
}

const apple_ane_soc_profile_t *apple_ane_soc_profile_at(size_t index)
{
    if (index >= apple_ane_soc_profile_count()) {
        return NULL;
    }
    return &g_apple_ane_profiles[index];
}

const apple_ane_soc_profile_t *apple_ane_soc_find_by_id(apple_ane_soc_id_t soc_id)
{
    for (size_t i = 0u; i < apple_ane_soc_profile_count(); ++i) {
        if (g_apple_ane_profiles[i].soc_id == soc_id) {
            return &g_apple_ane_profiles[i];
        }
    }
    return NULL;
}

const apple_ane_soc_profile_t *apple_ane_soc_find_by_hid(const char *acpi_hid)
{
    if (acpi_hid == NULL || acpi_hid[0] == '\0') {
        return NULL;
    }
    for (size_t i = 0u; i < apple_ane_soc_profile_count(); ++i) {
        if (aane_str_contains_ci(acpi_hid, g_apple_ane_profiles[i].acpi_hid)) {
            return &g_apple_ane_profiles[i];
        }
    }
    /* Generic NPU CID ("APPL000F") or legacy stub HID ("APPL8900") defaults to live T8112 */
    if (aane_str_contains_ci(acpi_hid, "APPL000F") ||
        aane_str_contains_ci(acpi_hid, "APPL8900")) {
        return apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    }
    return NULL;
}

bool apple_ane_soc_match_bar(const apple_ane_soc_profile_t *prof,
                             uint64_t phys_base,
                             uint32_t length,
                             uint32_t *bank_out)
{
    if (prof == NULL || bank_out == NULL || phys_base == 0ULL || length == 0u) {
        return false;
    }

    if (phys_base == prof->engine_base && length >= 0x4000u) {
        *bank_out = APPLE_ANE_BANK_ENGINE;
        return true;
    }
    if (prof->engine_upper_base != 0ULL && phys_base == prof->engine_upper_base &&
        length >= 0x4000u) {
        *bank_out = APPLE_ANE_BANK_ENGINE_UPPER;
        return true;
    }
    if (phys_base == prof->pmgr_base && length >= 0x1000u) {
        *bank_out = APPLE_ANE_BANK_PMGR;
        return true;
    }
    if (prof->pmgr_perf_base != 0ULL && phys_base == prof->pmgr_perf_base && length >= 0x1000u) {
        *bank_out = APPLE_ANE_BANK_PMGR_PERF;
        return true;
    }
    if (phys_base == prof->dart.llt_base && length >= 0x4000u) {
        *bank_out = APPLE_ANE_BANK_DART_LLT;
        return true;
    }
    if (prof->dart.brd_base != 0ULL && phys_base == prof->dart.brd_base && length >= 0x4000u) {
        *bank_out = APPLE_ANE_BANK_DART_BRD;
        return true;
    }
    if (prof->dart.bwr_base != 0ULL && phys_base == prof->dart.bwr_base && length >= 0x4000u) {
        *bank_out = APPLE_ANE_BANK_DART_BWR;
        return true;
    }
    if (prof->dart.dapf_base != 0ULL && phys_base == prof->dart.dapf_base && length >= 0x4000u) {
        *bank_out = APPLE_ANE_BANK_DAPF_LLT;
        return true;
    }
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_AUX_REGS; ++i) {
        if (prof->aux_regs[i].base != 0ULL && prof->aux_regs[i].size != 0u &&
            phys_base == prof->aux_regs[i].base && length >= 0x4000u) {
            *bank_out = APPLE_ANE_BANK_AUX0 + i;
            return true;
        }
    }

    /* Foreign BAR (e.g. COM0 UART0 @ 0x235200000) -> strictly reject */
    return false;
}

/* ==========================================================================
 * PMGR Power-Domain Check & Topological Sequencer
 * ========================================================================== */

bool apple_ane_pmgr_domain_is_active(const apple_ane_mmio_ops_t *mmio,
                                     const apple_ane_pmgr_domain_t *dom)
{
    uint32_t val;
    uint32_t actual;

    if (mmio == NULL || mmio->read32 == NULL || dom == NULL) {
        return false;
    }
    val = aane_mmio_r32(mmio, dom->bank, dom->ps_offset);
    /* Guard against all-1s bus/unmapped sentinel */
    if (val == 0xFFFFFFFFu) {
        return false;
    }
    actual = (val & APPLE_ANE_PMGR_PS_ACTUAL_MASK) >> APPLE_ANE_PMGR_PS_ACTUAL_SHIFT;
    return actual == APPLE_ANE_PMGR_PS_ACTIVE;
}

bool apple_ane_pmgr_chain_is_active(const apple_ane_mmio_ops_t *mmio,
                                    const apple_ane_soc_profile_t *prof)
{
    if (mmio == NULL || prof == NULL || prof->pmgr_count == 0u) {
        return false;
    }
    for (uint32_t i = 0u; i < prof->pmgr_count; ++i) {
        if (!apple_ane_pmgr_domain_is_active(mmio, &prof->pmgr[i])) {
            return false;
        }
    }
    return true;
}

apple_ane_status_t apple_ane_pmgr_set_domain(const apple_ane_mmio_ops_t *mmio,
                                             const apple_ane_pmgr_domain_t *dom,
                                             bool power_on)
{
    uint32_t target = power_on ? APPLE_ANE_PMGR_PS_ACTIVE : APPLE_ANE_PMGR_PS_OFF;
    uint32_t cur;

    if (mmio == NULL || mmio->read32 == NULL || mmio->write32 == NULL || dom == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    cur = aane_mmio_r32(mmio, dom->bank, dom->ps_offset);
    if (cur == 0xFFFFFFFFu) {
        return APPLE_ANE_ERR_HW_GATED;
    }
    cur = (cur & ~APPLE_ANE_PMGR_PS_TARGET_MASK) | target;
    aane_mmio_w32(mmio, dom->bank, dom->ps_offset, cur);

    for (uint32_t iter = 0u; iter < APPLE_ANE_PMGR_POLL_MAX; ++iter) {
        uint32_t reg = aane_mmio_r32(mmio, dom->bank, dom->ps_offset);
        uint32_t actual = (reg & APPLE_ANE_PMGR_PS_ACTUAL_MASK) >> APPLE_ANE_PMGR_PS_ACTUAL_SHIFT;
        if (actual == target) {
            return APPLE_ANE_OK;
        }
        aane_udelay(mmio, 1u);
    }
    return APPLE_ANE_ERR_TIMEOUT;
}

apple_ane_status_t apple_ane_pmgr_reset_domain(const apple_ane_mmio_ops_t *mmio,
                                               const apple_ane_pmgr_domain_t *dom)
{
    uint32_t cur;

    if (mmio == NULL || mmio->read32 == NULL || mmio->write32 == NULL || dom == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    cur = aane_mmio_r32(mmio, dom->bank, dom->ps_offset);
    if (cur == 0xFFFFFFFFu) {
        return APPLE_ANE_ERR_HW_GATED;
    }
    aane_mmio_w32(mmio, dom->bank, dom->ps_offset, cur | APPLE_ANE_PMGR_PS_RESET);
    aane_udelay(mmio, 10u);
    aane_mmio_w32(mmio, dom->bank, dom->ps_offset, cur & ~APPLE_ANE_PMGR_PS_RESET);
    aane_udelay(mmio, 10u);
    return APPLE_ANE_OK;
}

apple_ane_status_t apple_ane_pmgr_power_chain(const apple_ane_mmio_ops_t *mmio,
                                              const apple_ane_soc_profile_t *prof,
                                              bool power_on)
{
    if (mmio == NULL || prof == NULL || prof->pmgr_count == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    if (power_on) {
        /* Parent-first power-on: MMX -> ANE_SYS -> ANE_CPU */
        for (uint32_t i = 0u; i < prof->pmgr_count; ++i) {
            apple_ane_status_t st = apple_ane_pmgr_set_domain(mmio, &prof->pmgr[i], true);
            if (st != APPLE_ANE_OK) {
                /* Roll back already-enabled domains child-first on failure */
                for (uint32_t r = i; r > 0u; --r) {
                    (void)apple_ane_pmgr_set_domain(mmio, &prof->pmgr[r - 1u], false);
                }
                return st;
            }
        }
    } else {
        /* Child-first power-off: ANE_CPU -> ANE_SYS (NEVER power off shared parent
         * domain MMX 0x05D, which is shared with AVD video decoder on M1/M2!). */
        for (uint32_t i = prof->pmgr_count; i > 0u; --i) {
            const apple_ane_pmgr_domain_t *dom = &prof->pmgr[i - 1u];
            if (dom->gate_id == 0x05Du) {
                continue;
            }
            apple_ane_status_t st = apple_ane_pmgr_set_domain(mmio, dom, false);
            if (st != APPLE_ANE_OK) {
                return st;
            }
        }
    }
    return APPLE_ANE_OK;
}
