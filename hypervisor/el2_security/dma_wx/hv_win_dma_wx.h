/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_dma_wx.h - Wave 12 Phase 1 DART DMA Lockdown Planner (USB & PCIe),
 * Thin-EL2 Stage-2 W^X Enforcer (16 KiB Granule) & SENR (0xF4008000) Sanitizer.
 *
 * Pure freestanding C11: zero external deps, zero heap, zero FPU, zero banned string calls.
 */

#ifndef HV_WIN_DMA_WX_H_
#define HV_WIN_DMA_WX_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. Apple DART-T8020 / DART-T8110 DMA Lockdown Constants
 * ========================================================================== */

#define HV_DART_PAGE_SHIFT             14u
#define HV_DART_PAGE_SIZE              (1ULL << HV_DART_PAGE_SHIFT) /* 16 KiB */
#define HV_DART_PAGE_MASK              (HV_DART_PAGE_SIZE - 1ULL)
#define HV_DART_ENTRIES_PER_TABLE      2048u /* 16 KiB / 8 B */
#define HV_DART_L2_SPAN_BYTES          ((uint64_t)HV_DART_ENTRIES_PER_TABLE * HV_DART_PAGE_SIZE) /* 32 MiB */
#define HV_DART_L1_SPAN_BYTES          ((uint64_t)HV_DART_ENTRIES_PER_TABLE * HV_DART_L2_SPAN_BYTES) /* 64 GiB */

#define HV_DART_MAX_SIDS               64u
#define HV_DART_MAX_FORBIDDEN_RANGES   32u

/* DART-T8020 TCR bits (M1 T8103) */
#define HV_DART_T8020_TCR_XLAT_EN      (1u << 7)
#define HV_DART_T8020_TCR_BYPASS_DART  (1u << 8)
#define HV_DART_T8020_TCR_BYPASS_DAPF  (1u << 12)
#define HV_DART_T8020_CONFIG_LOCK      (1u << 15)

/* DART-T8110 TCR bits (M2 / M4) */
#define HV_DART_T8110_TCR_XLAT_EN      (1u << 0)
#define HV_DART_T8110_TCR_BYPASS_DART  (1u << 1)
#define HV_DART_T8110_TCR_BYPASS_DAPF  (1u << 2)
#define HV_DART_T8110_TCR_FOUR_LEVEL   (1u << 3)
#define HV_DART_T8110_PROTECT_TTBR     (1u << 0)

/* Hardware DART PTE bit definitions */
#define HV_DART_PTE_VALID              (1ULL << 0)
#define HV_DART_PTE_SP_END_FULL        (0xFFFULL << 40)
#define HV_DART_T8020_PTE_DIS_SP       (1ULL << 1)
#define HV_DART_T8020_NO_WRITE         (1ULL << 7)
#define HV_DART_T8020_NO_READ          (1ULL << 8)
#define HV_DART_T8020_PADDR_MASK       0x000000FFFFFFC000ULL /* PA[39:14] */
#define HV_DART_T8110_NO_WRITE         (1ULL << 2)
#define HV_DART_T8110_NO_READ          (1ULL << 3)
#define HV_DART_T8110_PADDR_SHIFT      4u
#define HV_DART_T8110_PADDR_MASK       0x000000FFFFFFFC00ULL /* PA[43:14] in [39:10] */

typedef enum hv_dart_version {
    HV_DART_VER_T8020 = 1, /* M1 */
    HV_DART_VER_T8110 = 2  /* M2 / M4 */
} hv_dart_version_t;

typedef enum hv_dart_controller {
    HV_DART_DEV_USB0   = 0,
    HV_DART_DEV_USB1   = 1,
    HV_DART_DEV_USB2   = 2,
    HV_DART_DEV_USB3   = 3,
    HV_DART_DEV_APCIE0 = 4,
    HV_DART_DEV_APCIE1 = 5,
    HV_DART_DEV_APCIE2 = 6,
    HV_DART_DEV_APCIE3 = 7
} hv_dart_controller_t;

typedef enum hv_dart_forbidden_kind {
    HV_DART_FORBID_EL2_RAM = 1,
    HV_DART_FORBID_MMIO    = 2,
    HV_DART_FORBID_VAULT   = 3
} hv_dart_forbidden_kind_t;

typedef struct hv_dart_range {
    uint64_t                 base;
    uint64_t                 size;
    hv_dart_forbidden_kind_t kind;
} hv_dart_range_t;

typedef struct hv_dart_lockdown_cfg {
    hv_dart_controller_t controller;
    hv_dart_version_t    version;
    uint32_t             sid_count;        /* Number of hardware SIDs (<= 64) */
    uint64_t             active_sid_mask;  /* All SIDs used by this USB/PCIe controller */
    uint64_t             bypass_sid_mask;  /* Hardware MSI bypass SIDs ONLY (subset of active) */

    uint64_t             dart_mmio_base;   /* DART controller MMIO BAR (unmapped from guest S2) */
    uint64_t             dart_mmio_size;

    uint64_t             phys_ram_base;    /* Total DRAM start (EL2 owns [phys_ram_base, guest_ram_base)) */
    uint64_t             guest_ram_base;   /* 16 KiB aligned guest DRAM start */
    uint64_t             guest_ram_size;   /* 16 KiB aligned guest DRAM size */

    /* Explicit hardware MSI doorbell target allowed ONLY for bypass_sid_mask */
    bool                 has_msi_doorbell;
    uint64_t             msi_doorbell_pa;
    uint64_t             msi_doorbell_size;
} hv_dart_lockdown_cfg_t;

typedef struct hv_dart_lockdown_plan {
    bool                 valid;
    hv_dart_controller_t controller;
    hv_dart_version_t    version;
    uint32_t             sid_count;
    uint64_t             xlat_sid_mask;    /* SIDs with TCR_XLAT_EN and ZERO BYPASS */
    uint64_t             bypass_sid_mask;  /* Preserved hardware MSI bypass SIDs */
    uint32_t             sid_tcr[HV_DART_MAX_SIDS];
    bool                 four_level;       /* 3-table L0->L1->L2 walk for >= 64 GiB IOVA */
    bool                 lock_ttbr_config; /* PROTECT_TTBR / CONFIG_LOCK */
    bool                 unmap_dart_mmio_s2;

    uint64_t             dart_mmio_base;
    uint64_t             dart_mmio_size;
    uint64_t             phys_ram_base;
    uint64_t             guest_ram_base;
    uint64_t             guest_ram_size;

    bool                 has_msi_doorbell;
    uint64_t             msi_doorbell_pa;
    uint64_t             msi_doorbell_size;

    /* Computed Stage-2-aligned 16 KiB page table geometry */
    uint64_t             mapped_16k_pages;
    uint32_t             l0_tables;
    uint32_t             l1_tables;
    uint32_t             l2_tables;
    uint64_t             total_pt_bytes;

    /* Explicitly forbidden target PA ranges (EL2 RAM, MMIO, Vault buffers) */
    uint32_t             forbidden_count;
    hv_dart_range_t      forbidden[HV_DART_MAX_FORBIDDEN_RANGES];
} hv_dart_lockdown_plan_t;

typedef enum hv_dart_dma_status {
    HV_DART_DMA_ALLOW = 0,
    HV_DART_DMA_DENY_INVALID_ARG,
    HV_DART_DMA_DENY_INACTIVE_SID,
    HV_DART_DMA_DENY_OVERFLOW,
    HV_DART_DMA_DENY_EL2_RAM,
    HV_DART_DMA_DENY_MMIO,
    HV_DART_DMA_DENY_VAULT,
    HV_DART_DMA_DENY_OUT_OF_GUEST_RAM,
    HV_DART_DMA_DENY_IOVA_PA_MISMATCH,
    HV_DART_DMA_DENY_BYPASS_NOT_MSI
} hv_dart_dma_status_t;

/* ==========================================================================
 * 2. Thin-EL2 Stage-2 W^X Enforcer (16 KiB Granule)
 * ========================================================================== */

#define HV_WX_PAGE_SIZE                16384ULL
#define HV_WX_PAGE_MASK                (HV_WX_PAGE_SIZE - 1ULL)
#define HV_WX_MAX_LOCKED_EL2_REGIONS   32u
#define HV_WX_MAX_GUEST_REGIONS        256u

/* Stage-2 Permission Bits */
#define HV_S2_PERM_NONE                0u
#define HV_S2_PERM_R                   (1u << 0)
#define HV_S2_PERM_W                   (1u << 1)
#define HV_S2_PERM_X                   (1u << 2)
#define HV_S2_PERM_RW                  (HV_S2_PERM_R | HV_S2_PERM_W)
#define HV_S2_PERM_RX                  (HV_S2_PERM_R | HV_S2_PERM_X)
#define HV_S2_PERM_RWX                 (HV_S2_PERM_R | HV_S2_PERM_W | HV_S2_PERM_X)

/* ARMv8 Stage-2 L3 Descriptor Bits (16 KiB granule) */
#define HV_S2_PTE_VALID_PAGE           0x3ULL
#define HV_S2_PTE_AF                   (1ULL << 10)
#define HV_S2_PTE_SH_INNER             (3ULL << 8)
#define HV_S2_PTE_S2AP_RO              (1ULL << 6)
#define HV_S2_PTE_S2AP_WO              (2ULL << 6)
#define HV_S2_PTE_S2AP_RW              (3ULL << 6)
#define HV_S2_PTE_XN_ALL               (2ULL << 53) /* EL1 & EL0 Execute-Never */
#define HV_S2_PTE_PA_MASK              0x0000FFFFFFFFC000ULL

typedef enum hv_el2_region_kind {
    HV_EL2_REGION_TEXT      = 1,
    HV_EL2_REGION_RODATA    = 2,
    HV_EL2_REGION_DATA      = 3,
    HV_EL2_REGION_VAULT     = 4,
    HV_EL2_REGION_FTPM      = 5,
    HV_EL2_REGION_ANS_FW    = 6,
    HV_EL2_REGION_DART_MMIO = 7,
    HV_EL2_REGION_SART_MMIO = 8
} hv_el2_region_kind_t;

typedef struct hv_el2_locked_region {
    uint64_t             pa_base;
    uint64_t             size;
    hv_el2_region_kind_t kind;
} hv_el2_locked_region_t;

typedef struct hv_wx_guest_region {
    bool     in_use;
    uint64_t ipa_base;
    uint64_t pa_base;
    uint64_t size;
    uint32_t perms;
    bool     code_locked_rx; /* Once locked RX, cannot revert to writable */
} hv_wx_guest_region_t;

typedef enum hv_wx_status {
    HV_WX_OK = 0,
    HV_WX_ERR_INVALID_ARG,
    HV_WX_ERR_NOT_INIT,
    HV_WX_ERR_ALIGN,
    HV_WX_ERR_OVERFLOW,
    HV_WX_ERR_EL2_PROTECTED,
    HV_WX_ERR_OUT_OF_GUEST_RAM,
    HV_WX_ERR_WX_VIOLATION,
    HV_WX_ERR_CODE_LOCKED,
    HV_WX_ERR_NOT_MAPPED,
    HV_WX_ERR_OVERLAP,
    HV_WX_ERR_TABLE_FULL,
    HV_WX_ERR_ALREADY_LOCKED
} hv_wx_status_t;

/* ==========================================================================
 * 3. SENR Unified EL2 Sensor/Control Page (0xF4008000, SPEC-EL2-002)
 * ========================================================================== */

#define HV_SENR_MMIO_BASE              0xF4008000ULL
#define HV_SENR_MMIO_SIZE              0x4000ULL
#define HV_SENR_MAGIC_HI               0x424C0000u /* "BL" in SCAP[31:16] */

#define HV_SENR_REG_BLDP               0x00u /* RW: Display brightness [10..100] */
#define HV_SENR_REG_BLKB               0x04u /* RW: Keyboard backlight [0..255] */
#define HV_SENR_REG_ALSL               0x08u /* RO: Ambient Light Sensor lux */
#define HV_SENR_REG_SCAP               0x0Cu /* RO: Magic & capability mask (SENR_CAPS) */
#define HV_SENR_REG_LIDC               0x10u /* RO: Lid state (0=open, 1=closed) */
#define HV_SENR_REG_HANG               0x14u /* RO: Hinge angle [0..1800] or 0xFFFFFFFF */
#define HV_SENR_REG_TMPC               0x18u /* RO: CPU temp dK [2732..3782], fallback 3082 */
#define HV_SENR_REG_TMPG               0x1Cu /* RO: GPU temp dK */
#define HV_SENR_REG_TMPB               0x20u /* RO: Battery temp dK */
#define HV_SENR_REG_ACON               0x24u /* RO: AC online (0/1) */
#define HV_SENR_REG_EVTS               0x28u /* RW1C: Latched EL2 event bits */
#define HV_SENR_REG_AMIC               0x30u /* RW: AOP 3-mic power (0/1) */
#define HV_SENR_REG_ASTS               0x34u /* RO: AOP RTKit/EPIC status */
#define HV_SENR_REG_FLGL               0x40u /* RO: Low 32 bits of EL2 hv_win flags */
#define HV_SENR_REG_FLGH               0x44u /* RO: High 32 bits of EL2 hv_win flags */
#define HV_SENR_REG_THERM_CAP_PCT      0x68u /* RW: Wave 11 thermal cap % [25..100] */
#define HV_SENR_REG_STANDBY_FLOOR      0x6Cu /* RW: Wave 11 standby floor % [0..100] */
#define HV_SENR_REG_SENR_CAPS          0x70u /* RO: Wave 11 extended SENR capability bits */
#define HV_SENR_CAP_CPPC_OWNS_THERM    0x00000001u

#define HV_SENR_BLDP_MIN               10u
#define HV_SENR_BLDP_MAX               100u
#define HV_SENR_BLKB_MAX               255u
#define HV_SENR_THERM_CAP_MIN_PCT      25u
#define HV_SENR_THERM_CAP_MAX_PCT      100u
#define HV_SENR_STANDBY_FLOOR_MAX      100u
#define HV_SENR_TEMP_MIN_DK            2732u /* 0.0 C */
#define HV_SENR_TEMP_MAX_DK            3782u /* 105.0 C */
#define HV_SENR_TEMP_FALLBACK_DK       3082u /* 35.0 C */
#define HV_SENR_HANG_MAX               1800u /* 180.0 deg */
#define HV_SENR_UNAVAILABLE            0xFFFFFFFFu
#define HV_SENR_EVTS_VALID_MASK        0x0000000Fu /* bit 0 = lid change, bits 1..3 reserved events */

typedef enum hv_senr_status {
    HV_SENR_OK = 0,
    HV_SENR_ERR_NOT_INIT,
    HV_SENR_ERR_ALIGN_OR_WIDTH,
    HV_SENR_ERR_UNMAPPED,
    HV_SENR_ERR_READ_ONLY,
    HV_SENR_ERR_OUT_OF_RANGE
} hv_senr_status_t;

typedef struct hv_senr_state {
    uint32_t bldp;
    uint32_t blkb;
    uint32_t alsl;
    uint32_t scap;
    uint32_t lidc;
    uint32_t hang;
    uint32_t tmpc;
    uint32_t tmpg;
    uint32_t tmpb;
    uint32_t acon;
    uint32_t evts;
    uint32_t amic;
    uint32_t asts;
    uint32_t flgl;
    uint32_t flgh;
    uint32_t therm_cap_pct;
    uint32_t standby_floor;
    uint32_t senr_caps;
    uint64_t blocked_writes;
} hv_senr_state_t;

typedef struct hv_win_wx_state {
    bool                   initialized;
    bool                   post_ebs;       /* Permanently latched at ExitBootServices */
    bool                   el2_locked;     /* EL2 protected region table permanently locked */
    uint64_t               phys_ram_base;
    uint64_t               guest_ram_base;
    uint64_t               guest_ram_size;

    uint32_t               el2_region_count;
    hv_el2_locked_region_t el2_regions[HV_WX_MAX_LOCKED_EL2_REGIONS];

    uint32_t               guest_region_count;
    hv_wx_guest_region_t   guest_regions[HV_WX_MAX_GUEST_REGIONS];

    hv_senr_state_t        senr;

    /* Security violation audit counters */
    uint64_t               wx_violations_blocked;
    uint64_t               el2_map_attempts_blocked;
    uint64_t               code_downgrade_blocked;
} hv_win_wx_state_t;

/* ==========================================================================
 * Public API: DART DMA Lockdown Planner
 * ========================================================================== */

bool hv_dart_plan_init(hv_dart_lockdown_plan_t *plan,
                       const hv_dart_lockdown_cfg_t *cfg);

/* Register additional forbidden target ranges (MMIO BARs, Vault reserved buffers) */
bool hv_dart_plan_add_forbidden(hv_dart_lockdown_plan_t *plan,
                                uint64_t base,
                                uint64_t size,
                                hv_dart_forbidden_kind_t kind);

/* Validate a proposed DMA transaction / IOVA->PA mapping under the lockdown plan */
hv_dart_dma_status_t hv_dart_plan_validate_dma(const hv_dart_lockdown_plan_t *plan,
                                               uint32_t sid,
                                               uint64_t iova,
                                               uint64_t pa,
                                               uint64_t len,
                                               bool is_write);

/* Materialize exact hardware DART-T8020 or DART-T8110 16 KiB leaf PTE (0 if denied) */
bool hv_dart_plan_materialize_l2_pte(const hv_dart_lockdown_plan_t *plan,
                                     uint64_t iova_16k,
                                     bool allow_read,
                                     bool allow_write,
                                     uint64_t *pte_out);

/* ==========================================================================
 * Public API: Thin-EL2 Stage-2 W^X Enforcer & SENR Sanitizer
 * ========================================================================== */

hv_wx_status_t hv_win_wx_init(hv_win_wx_state_t *st,
                              uint64_t phys_ram_base,
                              uint64_t guest_ram_base,
                              uint64_t guest_ram_size,
                              uint64_t el2_win_flags,
                              uint16_t senr_caps_lo);

/* Register an EL2 protected range (permanently unmapped from guest Stage-2) */
hv_wx_status_t hv_win_wx_add_el2_region(hv_win_wx_state_t *st,
                                        uint64_t pa_base,
                                        uint64_t size,
                                        hv_el2_region_kind_t kind);

/* Permanently seal EL2 protected region list (cannot be unlocked or modified) */
hv_wx_status_t hv_win_wx_lock_el2_regions(hv_win_wx_state_t *st);

/* Map a 16 KiB-aligned guest Stage-2 region (checks EL2 exclusions & W^X) */
hv_wx_status_t hv_win_wx_map_guest(hv_win_wx_state_t *st,
                                   uint64_t ipa_base,
                                   uint64_t pa_base,
                                   uint64_t size,
                                   uint32_t perms);

/* Transition permissions on an existing guest 16 KiB sub-range (supports splitting) */
hv_wx_status_t hv_win_wx_set_perms(hv_win_wx_state_t *st,
                                   uint64_t ipa_base,
                                   uint64_t size,
                                   uint32_t new_perms);

/* Permanently lock a guest RX code region against reverting to writable */
hv_wx_status_t hv_win_wx_lock_code_region(hv_win_wx_state_t *st,
                                          uint64_t ipa_base,
                                          uint64_t size);

/*
 * Latch ExitBootServices: permanently enables strict W^X, locks EL2 regions,
 * and strips W from any pre-EBS RWX/WX mappings so every guest page satisfies !(W && X).
 */
hv_wx_status_t hv_win_wx_exit_boot_services(hv_win_wx_state_t *st);

/* Query effective Stage-2 permissions for a single 16 KiB guest IPA */
bool hv_win_wx_query_page(const hv_win_wx_state_t *st,
                          uint64_t ipa_16k,
                          uint64_t *pa_out,
                          uint32_t *perms_out);

/* Encode ARMv8 Stage-2 16 KiB L3 descriptor (rejects RWX/WX -> returns false) */
bool hv_win_wx_encode_s2_pte(uint64_t pa_16k, uint32_t perms, uint64_t *pte_out);

/* Audit entire Stage-2 map: returns true iff every guest page has !(W && X) and zero EL2 overlap */
bool hv_win_wx_verify_invariants(const hv_win_wx_state_t *st);

/* SENR (0xF4008000) guest MMIO read/write sanitization */
hv_senr_status_t hv_win_senr_guest_read(const hv_win_wx_state_t *st,
                                        uint64_t addr,
                                        uint32_t width,
                                        uint32_t *val_out);

hv_senr_status_t hv_win_senr_guest_write(hv_win_wx_state_t *st,
                                         uint64_t addr,
                                         uint32_t width,
                                         uint32_t val);

/* EL2-trusted telemetry setters (with SPEC-EL2-002 safe range clamping) */
void hv_win_senr_el2_set_temps(hv_win_wx_state_t *st,
                               uint32_t cpu_dk,
                               uint32_t gpu_dk,
                               uint32_t bat_dk);
void hv_win_senr_el2_set_lid_hinge(hv_win_wx_state_t *st,
                                   bool lid_closed,
                                   uint32_t hinge_decideg);
void hv_win_senr_el2_raise_event(hv_win_wx_state_t *st, uint32_t event_bits);

#ifdef __cplusplus
}
#endif

#endif /* HV_WIN_DMA_WX_H_ */
