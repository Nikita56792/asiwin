/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ane_soc.h - Live-ADT-Verified Multi-SoC Apple Neural Engine Topology
 *
 * Ground-truth hardware register maps, AIC2/AIC3 IRQs, DART-T8110/T8020
 * triple-instance IOMMU descriptors (DARTLLT + DARTBRD + DARTBWR + DAPFLLT),
 * and PMGR power-domain DAGs extracted from:
 *   - Live Mac14,2 (Apple M2, T8112) ADT (`/Volumes/w11-dev/cache/mac14_2_adt_live.bin`)
 *   - Live Mac16,5 (Apple M4 Max, T6041) IODT (`/Volumes/w11-dev/cache/mac16_5_iodt_raw.txt`)
 *   - Apple M1 (T8103) / M2 Pro/Max (T6020/T6021) / M4 (T8132) reference specs
 *
 * Freestanding C11: zero libc, zero FPU, MSVC ARM64 `-mgeneral-regs-only` clean.
 */

#ifndef APPLE_ANE_SOC_H_
#define APPLE_ANE_SOC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../include/apple_ane_ioctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Supported Apple Silicon SoC IDs */
typedef enum apple_ane_soc_id {
    APPLE_ANE_SOC_UNKNOWN = 0u,
    APPLE_ANE_SOC_T8103   = 0x8103u, /* Apple M1 (H13 16c, 11.0 TOPS) */
    APPLE_ANE_SOC_T8112   = 0x8112u, /* Apple M2 (Mac14,2 live ADT verified, H14 16c, 15.8 TOPS) */
    APPLE_ANE_SOC_T6020   = 0x6020u, /* Apple M2 Pro (H14 16c, 15.8 TOPS) */
    APPLE_ANE_SOC_T6021   = 0x6021u, /* Apple M2 Max (H14 16c, 15.8 TOPS) */
    APPLE_ANE_SOC_T8132   = 0x8132u, /* Apple M4 (H16 16c, 38.0 TOPS) */
    APPLE_ANE_SOC_T6040   = 0x6040u, /* Apple M4 Pro (H16 16c, 38.0 TOPS) */
    APPLE_ANE_SOC_T6041   = 0x6041u  /* Apple M4 Max (Mac16,5 live IODT verified, H16 16c, 38.0 TOPS) */
} apple_ane_soc_id_t;

typedef enum apple_ane_dart_ver {
    APPLE_ANE_DART_T8020 = 1u, /* M1 DART (TCR @ 0x100, TTBR @ 0x200, 32 SIDs, 4 TTBRs/SID) */
    APPLE_ANE_DART_T8110 = 2u  /* M2 / M4 DART (TCR @ 0x1000, TTBR @ 0x1400, 1 TTBR/SID) */
} apple_ane_dart_ver_t;

/*
 * Remapped Wave 32 GICv3 platform SPI for ANE0:
 *   - PCIe GICv2m MSI Frame: [512..703]  (T8112 AIC2 520 & 521 COLLIDE here!)
 *   - Existing remapped SPIs:
 *       704..711 = XHCI1/2, 712 = ANS0, 713 = COM0, 714 = AGX0,
 *       715 = CAM0, 716 = GED0, 717 = VUART0, 718 = GFX-ASC,
 *       719..721 = AppleMedia (AVD0/AVE0/AJP0/APR0)
 *   - Next free non-colliding slot: 722 (`ASI_GIC_PLAT_ANE0_SPI`)
 */
#define APPLE_ANE_EL2_REMAPPED_SPI     722u

/* MMIO bank selectors passed to apple_ane_mmio_ops_t */
#define APPLE_ANE_BANK_ENGINE          0u /* /arm-io/ane reg[0] (trimmed before dart-ane) */
#define APPLE_ANE_BANK_PMGR            1u /* /arm-io/ane reg[1] (PMGR1 PS regs) */
#define APPLE_ANE_BANK_PMGR_PERF       2u /* /arm-io/ane reg[2] (ANE DVFS/perf regs) */
#define APPLE_ANE_BANK_DART_LLT        3u /* /arm-io/dart-ane reg[0] (DARTLLT) */
#define APPLE_ANE_BANK_DART_BRD        4u /* /arm-io/dart-ane reg[1] (DARTBRD) */
#define APPLE_ANE_BANK_DART_BWR        5u /* /arm-io/dart-ane reg[2] (DARTBWR) */
#define APPLE_ANE_BANK_DAPF_LLT        6u /* /arm-io/dart-ane reg[3] (DAPFLLT, EL2-owned) */
#define APPLE_ANE_BANK_AUX0            7u /* ane0 reg[3] (T6040/T6041 auxiliary window) */
#define APPLE_ANE_BANK_AUX1            8u /* ane0 reg[4] (T6040/T6041 auxiliary window) */
#define APPLE_ANE_BANK_AUX2            9u /* ane0 reg[5] (T6040/T6041 auxiliary window) */
#define APPLE_ANE_BANK_AUX3           10u /* ane0 reg[6] (T6040/T6041 auxiliary window) */
#define APPLE_ANE_BANK_ENGINE_UPPER   11u /* M4 H16 upper engine aperture (+0x1850000, 0x7B0000) */
#define APPLE_ANE_BANK_COUNT          12u
#define APPLE_ANE_MAX_AUX_REGS         4u

/* Bitmask helpers for bars_mapped_mask */
#define APPLE_ANE_BANK_BIT(b)          (1u << (b))

typedef struct apple_ane_mmio_ops {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t bank, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t bank, uint32_t offset, uint32_t val);
    uint64_t (*read64)(void *ctx, uint32_t bank, uint32_t offset);
    void     (*write64)(void *ctx, uint32_t bank, uint32_t offset, uint64_t val);
    void     (*udelay)(void *ctx, uint32_t us);
} apple_ane_mmio_ops_t;

/* Apple PMGR PS register bit definitions (verified against m1n1 pmgr.c) */
#define APPLE_ANE_PMGR_PS_TARGET_MASK  0x0000000Fu
#define APPLE_ANE_PMGR_PS_ACTUAL_SHIFT 4u
#define APPLE_ANE_PMGR_PS_ACTUAL_MASK  0x000000F0u
#define APPLE_ANE_PMGR_PS_ACTIVE       0x0000000Fu
#define APPLE_ANE_PMGR_PS_OFF          0x00000000u
#define APPLE_ANE_PMGR_PS_RESET        (1u << 31)
#define APPLE_ANE_PMGR_POLL_MAX        10000u

#define APPLE_ANE_MAX_PMGR_DOMAINS     4u
#define APPLE_ANE_MAX_DART_SIDS        4u

typedef struct apple_ane_pmgr_domain {
    const char *name;
    uint32_t    gate_id;     /* ADT pmgr device id2 (e.g. 0x5D MMX, 0x88 ANE_SYS, 0xD1 ANE_CPU) */
    uint32_t    bank;        /* APPLE_ANE_BANK_PMGR */
    uint64_t    ps_phys;     /* Exact physical address of PMGR PS register */
    uint32_t    ps_offset;   /* Offset from pmgr_base */
    uint32_t    parent_id;   /* 0 if root domain */
} apple_ane_pmgr_domain_t;

typedef struct apple_ane_dart_desc {
    const char           *name;
    apple_ane_dart_ver_t  version;
    uint32_t              dart_id;       /* Live ADT dart-id (23 on T8112, 35 on T6041) */
    uint64_t              llt_base;      /* reg[0]: DARTLLT (Low-Latency / Task DART) */
    uint32_t              llt_size;
    uint64_t              brd_base;      /* reg[1]: DARTBRD (Bulk Read DART, 0 if single) */
    uint32_t              brd_size;
    uint64_t              bwr_base;      /* reg[2]: DARTBWR (Bulk Write DART, 0 if single) */
    uint32_t              bwr_size;
    uint64_t              dapf_base;     /* reg[3]: DAPFLLT (initialized by EL2 dapf_init) */
    uint32_t              dapf_size;
    uint32_t              irq_aic;       /* Hardware AIC2/AIC3 fault IRQ (521 on T8112) */
    uint32_t              sid_count;     /* Total SIDs (16 on T8112) */
    uint32_t              active_sid_count;
    uint32_t              active_sids[APPLE_ANE_MAX_DART_SIDS];
    bool                  has_bypass;    /* ADT bypass-<sid> property present (10 on T8132, 15 on T8112/T6041) */
    uint32_t              bypass_sid;    /* Hardware DART bypass SID when has_bypass is true */
    bool                  requires_dapf; /* True when EL2 must run dapf_init("/arm-io/dart-ane", ...) */
    uint64_t              vm_base;       /* ADT vm-base (0x0800000000 on T8112) */
    uint64_t              vm_size;       /* ADT vm-size (0x07FFFF0000 on T8112) */
} apple_ane_dart_desc_t;

typedef struct apple_ane_aux_reg {
    uint64_t base;
    uint32_t size;
} apple_ane_aux_reg_t;

typedef struct apple_ane_soc_profile {
    apple_ane_soc_id_t      soc_id;
    apple_ane_gen_t         ane_gen;
    const char             *soc_name;
    const char             *marketing_name;
    const char             *acpi_hid;         /* Per-SoC HID (e.g. "APN08112") */
    const char             *adt_compatible;   /* Live ADT compatible ("ane,t8020") */
    const char             *dts_compatible;   /* Linux/DTS compatible ("apple,t8112-ane") */
    uint32_t                ane_type;         /* Live ADT ane-type (0x80 T8112, 0x100 T8132, 0x110 T6041) */
    uint32_t                core_count;       /* 16 cores on M1/M2/M4 */
    uint32_t                peak_tops_x10;    /* 110=11.0, 158=15.8, 380=38.0 TOPS */
    uint32_t                sram_size_kib;    /* On-chip ANE SRAM in KiB */
    uint32_t                pa_bits;          /* 36 (M1/M2) or 42 (M2 Pro/Max, M4/M4 Max) */
    bool                    preloaded_fw;     /* Live ADT pre-loaded=1 (__TEXT;__DATA) */
    bool                    live_adt_verified;/* True for T8112 (Mac14,2) & T6041 (Mac16,5) */
    uint64_t                cap_flags;        /* Static hardware APPLE_ANE_CAP_* flags */

    /* Engine & PMGR MMIO apertures */
    uint64_t                engine_base;       /* /arm-io/ane reg[0] base */
    uint32_t                engine_raw_size;   /* Raw ADT reg[0] size (0x2000000 = 32 MiB) */
    uint32_t                engine_trim_size;  /* ACPI-safe trimmed size disjoint from dart-ane */
    uint64_t                engine_upper_base; /* M4 H16 upper engine base (+0x1850000), 0 if N/A */
    uint32_t                engine_upper_size; /* M4 H16 upper engine size (0x7B0000), 0 if N/A */
    uint64_t                pmgr_base;         /* /arm-io/ane reg[1] PMGR1 base */
    uint32_t                pmgr_size;        /* /arm-io/ane reg[1] size */
    uint64_t                pmgr_perf_base;   /* /arm-io/ane reg[2] PMGR perf base */
    uint32_t                pmgr_perf_size;   /* /arm-io/ane reg[2] size */
    apple_ane_aux_reg_t     aux_regs[APPLE_ANE_MAX_AUX_REGS]; /* Optional ane0 reg[3..6] */

    /* Interrupt routing */
    uint32_t                ane_irq_aic;      /* Live ADT /arm-io/ane IRQ (520 on T8112) */
    uint32_t                el2_remapped_spi; /* Safe remapped GICv3 SPI (722) */

    /* Triple-instance DART-ANE & PMGR power-domain DAG */
    apple_ane_dart_desc_t   dart;
    uint32_t                pmgr_count;
    apple_ane_pmgr_domain_t pmgr[APPLE_ANE_MAX_PMGR_DOMAINS];
} apple_ane_soc_profile_t;

/* Profile lookup & strict physical-BAR matching helpers */
size_t apple_ane_soc_profile_count(void);
const apple_ane_soc_profile_t *apple_ane_soc_profile_at(size_t index);
const apple_ane_soc_profile_t *apple_ane_soc_find_by_id(apple_ane_soc_id_t soc_id);
const apple_ane_soc_profile_t *apple_ane_soc_find_by_hid(const char *acpi_hid);

/*
 * Match a physical BAR address + length strictly against known ANE/DART/PMGR
 * windows for `prof`. Returns true and writes the bank index (APPLE_ANE_BANK_*)
 * on exact match; returns false for unrelated BARs (e.g. COM0 UART0 0x235200000
 * on legacy ACPI\APPL8900), ensuring AppleAne NEVER touches foreign hardware!
 */
bool apple_ane_soc_match_bar(const apple_ane_soc_profile_t *prof,
                             uint64_t phys_base,
                             uint32_t length,
                             uint32_t *bank_out);

/* Read-only PMGR power-state check (NEVER writes; safe before ANE/DART reads) */
bool apple_ane_pmgr_domain_is_active(const apple_ane_mmio_ops_t *mmio,
                                     const apple_ane_pmgr_domain_t *dom);
bool apple_ane_pmgr_chain_is_active(const apple_ane_mmio_ops_t *mmio,
                                    const apple_ane_soc_profile_t *prof);

/* PMGR power-domain sequencing (parent-first power-on, child-first power-off, soft reset) */
apple_ane_status_t apple_ane_pmgr_set_domain(const apple_ane_mmio_ops_t *mmio,
                                             const apple_ane_pmgr_domain_t *dom,
                                             bool power_on);
apple_ane_status_t apple_ane_pmgr_reset_domain(const apple_ane_mmio_ops_t *mmio,
                                               const apple_ane_pmgr_domain_t *dom);
apple_ane_status_t apple_ane_pmgr_power_chain(const apple_ane_mmio_ops_t *mmio,
                                              const apple_ane_soc_profile_t *prof,
                                              bool power_on);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANE_SOC_H_ */
