/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_media_soc.h - Live-ADT-Verified Multi-SoC Hardware Media Topology
 *
 * Ground-truth hardware register maps, AIC2/AIC3 IRQs, DART-T8110/T8020
 * IOMMU descriptors, and PMGR power-domain DAGs extracted from:
 *   - Live Mac14,2 (Apple M2, T8112) ADT (`/Volumes/w11-dev/cache/mac14_2_adt_live.bin`)
 *   - Live Mac16,5 (Apple M4 Max, T6041) IODT (`/Volumes/w11-dev/cache/mac16_5_iodt_raw.txt`)
 *   - Apple M1 (T8103) baseline reference (Asahi Linux `t8103.dtsi`)
 *
 * Freestanding C11: zero libc, zero FPU, MSVC ARM64 `-mgeneral-regs-only` clean.
 */

#ifndef APPLE_MEDIA_SOC_H_
#define APPLE_MEDIA_SOC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../include/apple_media_ioctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Supported Apple Silicon SoC IDs */
typedef enum apple_media_soc_id {
    APPLE_MEDIA_SOC_UNKNOWN = 0u,
    APPLE_MEDIA_SOC_T8103   = 0x8103u, /* Apple M1 */
    APPLE_MEDIA_SOC_T8112   = 0x8112u, /* Apple M2 (Mac14,2 live ADT verified) */
    APPLE_MEDIA_SOC_T6020   = 0x6020u, /* Apple M2 Pro */
    APPLE_MEDIA_SOC_T6021   = 0x6021u, /* Apple M2 Max */
    APPLE_MEDIA_SOC_T8132   = 0x8132u, /* Apple M4 */
    APPLE_MEDIA_SOC_T6040   = 0x6040u, /* Apple M4 Pro */
    APPLE_MEDIA_SOC_T6041   = 0x6041u  /* Apple M4 Max (Mac16,5 live IODT verified) */
} apple_media_soc_id_t;

typedef enum apple_media_dart_ver {
    APPLE_MEDIA_DART_T8020 = 1u, /* M1 DART (TCR @ 0x100, TTBR @ 0x200) */
    APPLE_MEDIA_DART_T8110 = 2u  /* M2 / M4 DART (TCR @ 0x1000, TTBR @ 0x1400) */
} apple_media_dart_ver_t;

/* MMIO bank selectors passed to apple_media_mmio_ops_t */
#define APPLE_MEDIA_BANK_AVD_PIODMA   0u
#define APPLE_MEDIA_BANK_AVD_CODE     1u
#define APPLE_MEDIA_BANK_AVD_SRAM     2u
#define APPLE_MEDIA_BANK_AVD_MBOX     3u
#define APPLE_MEDIA_BANK_AVD_CTRL     4u
#define APPLE_MEDIA_BANK_DART_AVD     5u
#define APPLE_MEDIA_BANK_AVE_CORE     6u
#define APPLE_MEDIA_BANK_AVE_SRAM     7u
#define APPLE_MEDIA_BANK_AVE_MBOX     8u
#define APPLE_MEDIA_BANK_DART_AVE     9u
#define APPLE_MEDIA_BANK_AJP0         10u
#define APPLE_MEDIA_BANK_DART_AJP0    11u
#define APPLE_MEDIA_BANK_AJP1         12u
#define APPLE_MEDIA_BANK_DART_AJP1    13u
#define APPLE_MEDIA_BANK_PMGR         14u
#define APPLE_MEDIA_BANK_PMGR_VENC    15u
#define APPLE_MEDIA_BANK_PMGR_SYS     16u
#define APPLE_MEDIA_BANK_AVE1_CORE    17u
#define APPLE_MEDIA_BANK_AVE1_SRAM    18u
#define APPLE_MEDIA_BANK_AVE1_MBOX    19u
#define APPLE_MEDIA_BANK_DART_AVE1    20u
#define APPLE_MEDIA_BANK_APR0         21u
#define APPLE_MEDIA_BANK_APR0_CTRL    22u
#define APPLE_MEDIA_BANK_DART_APR0    23u
#define APPLE_MEDIA_BANK_APR1         24u
#define APPLE_MEDIA_BANK_APR1_CTRL    25u
#define APPLE_MEDIA_BANK_DART_APR1    26u
#define APPLE_MEDIA_BANK_DART_AVE_CPU 27u

typedef struct apple_media_mmio_ops {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t bank, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t bank, uint32_t offset, uint32_t val);
    uint64_t (*read64)(void *ctx, uint32_t bank, uint32_t offset);
    void     (*write64)(void *ctx, uint32_t bank, uint32_t offset, uint64_t val);
    void     (*udelay)(void *ctx, uint32_t us);
    bool     (*is_bank_mapped)(void *ctx, uint32_t bank); /* Optional: NULL assumes mapped */
} apple_media_mmio_ops_t;

/* Apple PMGR PS register bit definitions (verified against m1n1 pmgr.c) */
#define APPLE_PMGR_PS_TARGET_MASK     0x0000000Fu
#define APPLE_PMGR_PS_ACTUAL_SHIFT    4u
#define APPLE_PMGR_PS_ACTUAL_MASK     0x000000F0u
#define APPLE_PMGR_PS_ACTIVE          0x0000000Fu
#define APPLE_PMGR_PS_OFF             0x00000000u
#define APPLE_PMGR_PS_RESET           (1u << 31)
#define APPLE_PMGR_POLL_MAX           10000u

/* Maximum PMGR power-domain entries in an engine's topological power-up chain */
#define APPLE_MEDIA_MAX_PMGR_DOMAINS  8u
#define APPLE_MEDIA_MAX_MMIO_REGS     6u
#define APPLE_MEDIA_MAX_IRQS          8u
#define APPLE_MEDIA_MAX_DART_SIDS     4u

typedef struct apple_media_mmio_region {
    uint64_t phys_base;
    uint32_t size;
    uint32_t reserved;
} apple_media_mmio_region_t;

typedef struct apple_media_pmgr_domain {
    const char *name;
    uint32_t    gate_id;     /* ADT pmgr device id (id2 on T8112) */
    uint32_t    bank;        /* APPLE_MEDIA_BANK_PMGR or APPLE_MEDIA_BANK_PMGR_VENC */
    uint64_t    ps_phys;     /* Exact physical address of PMGR PS register */
    uint32_t    ps_offset;   /* Offset from PMGR bank base */
    uint32_t    parent_id;   /* 0 if root domain */
} apple_media_pmgr_domain_t;

typedef struct apple_media_dart_desc {
    const char              *name;
    apple_media_dart_ver_t   version;
    uint32_t                 dart_id;
    uint64_t                 phys_base;
    uint32_t                 size;
    uint32_t                 cpudart_offset;  /* Non-zero for AVE CPUDART */
    uint64_t                 cpudart_base;    /* Second DART base (e.g. AVE CPUDART) */
    uint64_t                 smmu_base;       /* Optional SMMU base (AVE / APR) */
    uint64_t                 dapf_base;       /* Optional CPU_DAPF base (AVE) */
    uint32_t                 irq_aic;         /* Hardware AIC2/AIC3 fault IRQ */
    uint32_t                 sid_count;       /* Total SIDs supported (e.g. 16) */
    uint32_t                 active_sid_count;
    uint32_t                 active_sids[APPLE_MEDIA_MAX_DART_SIDS];
    bool                     has_bypass_15;   /* true on T8112 dart-ave */
    uint64_t                 vm_base;         /* ADT vm-base */
    uint64_t                 vm_size;         /* ADT vm-size */
} apple_media_dart_desc_t;

typedef struct apple_media_avd_desc {
    uint64_t aperture_base;      /* ADT unified reg[0] base (e.g. 0x0268000000) */
    uint32_t aperture_size;      /* ADT unified reg[0] size (0x01404000) */
    uint32_t piodma_off;         /* +0x1070000 (size 0x4000) */
    uint32_t piodma_size;
    uint32_t code_off;           /* +0x1080000 (CM3 code RAM) */
    uint32_t code_size;
    uint32_t sram_off;           /* +0x1090000 (T8112) / +0x108C000 (T8103) */
    uint32_t sram_size;
    uint32_t mbox_off;           /* +0x10A0000 (T8112) / +0x1098000 (T8103) */
    uint32_t mbox_size;
    uint32_t ctrl_off;           /* +0x1100000 (single-register command pipe) */
    uint32_t ctrl_size;
    uint32_t avd_version;        /* ADT avd-version (4 on T8112) */
    uint32_t ads_present;        /* ADT ads-present (1 on T8112) */
    uint32_t decode_sps;         /* ADT decode-samples-per-second (112387 on T8112) */
    uint32_t h264_level;         /* ADT h264-playback-level (42 on T8112) */
    uint32_t reset_id;           /* ADT ARST id (124 = AVD_SYS on T8112) */
    uint32_t irq_count;          /* 7 full lines (mbox0..3, flag0..1, piodma) */
    uint32_t irqs_aic[APPLE_MEDIA_MAX_IRQS];
    uint32_t el2_remapped_spi;   /* Proposed Wave 32 GICv3 SPI outside [512..703] */
    apple_media_dart_desc_t dart;
    uint32_t pmgr_count;
    apple_media_pmgr_domain_t pmgr[APPLE_MEDIA_MAX_PMGR_DOMAINS];
} apple_media_avd_desc_t;

typedef struct apple_media_ave_desc {
    uint32_t engine_count;       /* 1 on T8112, 2 on T6041 */
    bool     firmware_preloaded; /* true on T8112 (ADT pre-loaded=1, __TEXT;__DATA) */
    uint32_t reg_count;
    apple_media_mmio_region_t regs[APPLE_MEDIA_MAX_MMIO_REGS];
    uint32_t irq_count;
    uint32_t irqs_aic[APPLE_MEDIA_MAX_IRQS];
    uint32_t el2_remapped_spi;   /* Proposed Wave 32 GICv3 SPI outside [512..703] */
    apple_media_dart_desc_t dart;
    uint32_t pmgr_count;
    apple_media_pmgr_domain_t pmgr[APPLE_MEDIA_MAX_PMGR_DOMAINS];
    /* Optional secondary AVE unit (ave1@85100000 on T6041) */
    uint32_t reg1_count;
    apple_media_mmio_region_t regs1[APPLE_MEDIA_MAX_MMIO_REGS];
    uint32_t irq1_count;
    uint32_t irqs1_aic[APPLE_MEDIA_MAX_IRQS];
    apple_media_dart_desc_t dart1;
    uint32_t pmgr1_count;
    apple_media_pmgr_domain_t pmgr1[APPLE_MEDIA_MAX_PMGR_DOMAINS];
} apple_media_ave_desc_t;

typedef struct apple_media_ajp_unit_desc {
    uint64_t phys_base;
    uint32_t size;
    uint32_t irq_aic;
    apple_media_dart_desc_t dart;
} apple_media_ajp_unit_desc_t;

typedef struct apple_media_ajp_desc {
    uint32_t unit_count; /* 2 on T8112 / T6041 (jpeg0 + jpeg1) */
    uint32_t el2_remapped_spi;
    apple_media_ajp_unit_desc_t units[2];
    uint32_t pmgr_count;
    apple_media_pmgr_domain_t pmgr[APPLE_MEDIA_MAX_PMGR_DOMAINS];
} apple_media_ajp_desc_t;

typedef struct apple_media_apr_desc {
    bool     present;            /* true on T8112 / T6041; false on M1 T8103 */
    uint32_t engine_count;       /* 1 on T8112, 2 on T6041 */
    uint64_t reg0_base;
    uint32_t reg0_size;
    uint64_t reg1_base;
    uint32_t reg1_size;
    uint32_t irq_count;
    uint32_t irqs_aic[4];
    apple_media_dart_desc_t dart;
    uint32_t pmgr_count;
    apple_media_pmgr_domain_t pmgr[APPLE_MEDIA_MAX_PMGR_DOMAINS];
    /* Optional secondary APR unit (apr1@85000000 on T6041) */
    uint64_t apr1_reg0_base;
    uint32_t apr1_reg0_size;
    uint64_t apr1_reg1_base;
    uint32_t apr1_reg1_size;
    uint32_t apr1_irq_aic;
    apple_media_dart_desc_t dart1;
    uint32_t pmgr1_count;
    apple_media_pmgr_domain_t pmgr1[APPLE_MEDIA_MAX_PMGR_DOMAINS];
} apple_media_apr_desc_t;

typedef struct apple_media_msr_desc {
    bool     present;
    uint32_t engine_count; /* 1 on T8112/T8132/T6040, 2 on T6041 */
    uint64_t reg0_base;
    uint32_t reg0_size;
    uint64_t reg1_base;
    uint32_t reg1_size;
    uint64_t reg2_base;
    uint32_t reg2_size;
    uint64_t reg3_base;
    uint32_t reg3_size;
    uint32_t hw_version;
    uint32_t irq_count;
    uint32_t irqs_aic[4];
    apple_media_dart_desc_t dart;
    uint32_t pmgr_count;
    apple_media_pmgr_domain_t pmgr[APPLE_MEDIA_MAX_PMGR_DOMAINS];
    /* Optional secondary MSR unit (scaler1@87000000 on T6041) */
    uint64_t msr1_reg0_base;
    uint32_t msr1_reg0_size;
    uint64_t msr1_reg1_base;
    uint32_t msr1_reg1_size;
    uint64_t msr1_reg2_base;
    uint32_t msr1_reg2_size;
    uint32_t msr1_irq_count;
    uint32_t msr1_irqs_aic[4];
    apple_media_dart_desc_t dart1;
    uint32_t pmgr1_count;
    apple_media_pmgr_domain_t pmgr1[APPLE_MEDIA_MAX_PMGR_DOMAINS];
} apple_media_msr_desc_t;

typedef struct apple_media_soc_profile {
    apple_media_soc_id_t soc_id;
    const char          *soc_name;
    const char          *marketing_name;
    const char          *acpi_hid;
    uint64_t             pmgr_base;
    uint32_t             pmgr_size;
    uint64_t             pmgr_venc_base;
    uint32_t             pmgr_venc_size;
    uint64_t             pmgr_sys_base;
    uint32_t             pmgr_sys_size;
    uint64_t             cap_flags;        /* Honest hardware capability bitmask */
    uint32_t             max_decode_width;
    uint32_t             max_decode_height;
    uint32_t             max_encode_width;
    uint32_t             max_encode_height;
    bool                 hw_av1_decode;    /* FALSE on M1/M2; TRUE on M3/M4 */
    bool                 hw_prores;        /* FALSE on M1 base; TRUE on M2/M4 */
    apple_media_avd_desc_t avd;
    apple_media_ave_desc_t ave;
    apple_media_ajp_desc_t ajp;
    apple_media_apr_desc_t apr;
    apple_media_msr_desc_t msr;
} apple_media_soc_profile_t;

/* Profile lookup & capability helpers */
size_t apple_media_soc_profile_count(void);
const apple_media_soc_profile_t *apple_media_soc_find_by_id(apple_media_soc_id_t soc_id);
const apple_media_soc_profile_t *apple_media_soc_find_by_hid(const char *acpi_hid);
bool apple_media_soc_supports_codec(const apple_media_soc_profile_t *prof,
                                    apple_media_codec_t codec,
                                    apple_media_direction_t dir);

/* PMGR power-domain sequencing (parent-first power-on, child-first power-off, soft reset) */
apple_media_status_t apple_media_pmgr_set_domain(const apple_media_mmio_ops_t *mmio,
                                                 const apple_media_pmgr_domain_t *dom,
                                                 bool power_on);
apple_media_status_t apple_media_pmgr_reset_domain(const apple_media_mmio_ops_t *mmio,
                                                   const apple_media_pmgr_domain_t *dom);
apple_media_status_t apple_media_pmgr_power_chain(const apple_media_mmio_ops_t *mmio,
                                                  const apple_media_pmgr_domain_t *domains,
                                                  uint32_t count,
                                                  bool power_on);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_MEDIA_SOC_H_ */
