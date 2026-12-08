/** @file
  AsiWinAgxWddmCore.h: Freestanding C11 Phase-2 Apple Silicon (T8112/G14G,
  T8132/G16G, T6040/G16S, T6041/G16X) UEFI/ACPI contract builder for Borealis
  AppleAgxWddm (ACPI\APG28112 / APG28132 / APG26040 / APG26041) +
  1 GiB AGBP Backing Pool handoff.

  Contract parity:
    - EL2 HVC ABI:      unified-m1n1-win/src/hv/hv_win_agx.h
    - AGBP v1 ABI:      Glass/drivers/AppleAgxWddm/core/agxw_backing_pool.{h,c}
    - T8112 _CRS ABI:   Glass/drivers/AppleAgxWddm/core/agxw_resources.{h,c}
                        Glass/drivers/AppleAgxGpu/cores/agx-resource-core/agx_resource.{h,c}

  Freestanding contract: depends ONLY on <stdbool.h>, <stddef.h>, <stdint.h> —
  zero heap allocations, zero libc calls, zero EDK2 header dependencies so the
  exact same translation unit compiles into both EDK2 DXE and host C11 ASan/UBSan
  tests linked directly against Glass's validators.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef ASI_WIN_AGX_WDDM_CORE_H
#define ASI_WIN_AGX_WDDM_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ASI_AGX_PACKED  __attribute__((packed))

/* ---- Return status codes ---- */
#define ASI_AGX_WDDM_OK            0
#define ASI_AGX_WDDM_ERR_ARG       (-1)
#define ASI_AGX_WDDM_ERR_SMALL     (-2)
#define ASI_AGX_WDDM_ERR_MAGIC     (-3)
#define ASI_AGX_WDDM_ERR_CRC       (-4)
#define ASI_AGX_WDDM_ERR_VARIANT   (-5)
#define ASI_AGX_WDDM_ERR_FLAGS     (-6)
#define ASI_AGX_WDDM_ERR_ALIGN     (-7)
#define ASI_AGX_WDDM_ERR_SIZE      (-8)
#define ASI_AGX_WDDM_ERR_OVERLAP   (-9)
#define ASI_AGX_WDDM_ERR_NO_SPACE  (-10)

/* ---- EL2 SMCCC64 HVC ABI (matches m1n1 hv_win_agx.h) ---- */
#define ASI_HV_WIN_HVC_AGX_INFO          0xC6000034ULL
#define ASI_HV_WIN_HVC_AGX_PS_GFX        0xC6000035ULL
#define ASI_HV_WIN_AGX_STATUS_OK         0ULL
#define ASI_HV_WIN_AGX_INFO_SUB_HEADER   0ULL
#define ASI_HV_WIN_AGX_INFO_SUB_CARVEOUT 1ULL

/* "AGG1" EL2 metadata info header constants */
#define ASI_AGX_INFO_MAGIC               0x31474741U /* "AGG1" */
#define ASI_AGX_INFO_VERSION             1U
#define ASI_AGX_INFO_SIZE                400U
#define ASI_AGX_HANDOFF_STAMP_SIZE       160U
#define ASI_AGX_INFO_FLAG_INITDATA_READY (1U << 0)
#define ASI_AGX_INFO_FLAG_CARVEOUTS_WB   (1U << 1)
#define ASI_AGX_INFO_FLAG_PS_GFX_HVC     (1U << 2)
#define ASI_AGX_INFO_FLAG_PS_GFX_HOOKED  (1U << 3)
#define ASI_AGX_INFO_FLAG_VMID_ISOLATED  (1U << 4)

/* Carveout slot indices (aligned with ACPI _CRS memory resources [2..7]) */
#define ASI_AGX_CARVEOUT_TTBS            0U
#define ASI_AGX_CARVEOUT_PAGETABLES      1U
#define ASI_AGX_CARVEOUT_HANDOFF         2U
#define ASI_AGX_CARVEOUT_HWDATA_A        3U
#define ASI_AGX_CARVEOUT_HWDATA_B        4U
#define ASI_AGX_CARVEOUT_GLOBALS         5U
#define ASI_AGX_CARVEOUT_COUNT           6U

#define ASI_AGX_CARVEOUT_FLAG_NORMAL_WB  (1U << 0)
#define ASI_AGX_CARVEOUT_FLAG_IBOOT      (1U << 1)
#define ASI_AGX_CARVEOUT_FLAG_EL2_ALLOC  (1U << 2)
#define ASI_AGX_CARVEOUT_FLAG_MAPPED_S2  (1U << 3)
#define ASI_AGX_CARVEOUT_FLAG_RO_HINT    (1U << 4)

/* ---- Verified Mac14,2 (T8112 / M2 / G14G) fixed hardware & reservation ABI ---- */
#define ASI_AGX_PAGE_SIZE                0x4000ULL
#define ASI_AGX_MIN_DRAM_PA              0x800000000ULL
#define ASI_AGX_T8112_CHIP_ID            0x8112U
#define ASI_AGX_T8112_GPU_GEN            14U
#define ASI_AGX_T8112_GPU_VARIANT        0x47U /* 'G' */

#define ASI_AGX_T8112_ASC_BASE           0x206400000ULL
#define ASI_AGX_T8112_ASC_SIZE           0x40000ULL
#define ASI_AGX_T8112_SGX_BASE           0x204000000ULL
#define ASI_AGX_T8112_SGX_SIZE           0x1000000ULL
#define ASI_AGX_T8112_PMGR_BASE          0x23B700000ULL
#define ASI_AGX_T8112_PMGR_SIZE          0x4000ULL
#define ASI_AGX_T8112_PMGR_PS_GFX_OFF    0x430ULL

#define ASI_AGX_T8112_HWDATA_A_MAP_SIZE  0x8000ULL
#define ASI_AGX_T8112_HWDATA_B_MAP_SIZE  0x4000ULL
#define ASI_AGX_T8112_GLOBALS_MAP_SIZE   0x14000ULL

/* ---- Apple M4 family (T8132 G16G, T6040 G16S, T6041 G16X) AGX WDDM descriptors ---- */
#define ASI_AGX_M4_MIN_DRAM_PA           0x10000000000ULL
#define ASI_AGX_M4_GPU_GEN               16U
#define ASI_AGX_M4_ASC_SIZE              0x88000ULL
#define ASI_AGX_M4_SGX_SIZE              0x1000000ULL
#define ASI_AGX_M4_PMGR_SIZE             0x4000ULL

#define ASI_AGX_T8132_CHIP_ID            0x8132U
#define ASI_AGX_T8132_GPU_VARIANT        0x47U /* 'G' */
/* Live Mac16,13 (J715AP / T8132) verified sgx@0 = 0x300000000 (sz 0x4000000) & pmgr = 0x380700000. */
#define ASI_AGX_T8132_ASC_BASE           0x302600000ULL
#define ASI_AGX_T8132_SGX_BASE           0x300000000ULL
#define ASI_AGX_T8132_PMGR_BASE          0x380700000ULL

#define ASI_AGX_T6040_CHIP_ID            0x6040U
#define ASI_AGX_T6040_GPU_VARIANT        0x53U /* 'S' */
#define ASI_AGX_T6040_ASC_BASE           0x28A600000ULL
#define ASI_AGX_T6040_SGX_BASE           0x288000000ULL
#define ASI_AGX_T6040_PMGR_BASE          0x502280000ULL

#define ASI_AGX_T6041_CHIP_ID            0x6041U
#define ASI_AGX_T6041_GPU_VARIANT        0x58U /* 'X' */
#define ASI_AGX_T6041_ASC_BASE           0x28A600000ULL
#define ASI_AGX_T6041_SGX_BASE           0x288000000ULL
#define ASI_AGX_T6041_PMGR_BASE          0x502280000ULL

typedef struct {
  uint32_t    chip_id;
  uint16_t    gpu_generation;
  uint8_t     gpu_variant;
  uint8_t     strict_t8112_carveout_sizes;
  uint64_t    min_dram_pa;
  uint64_t    asc_base;
  uint64_t    asc_size;
  uint64_t    sgx_base;
  uint64_t    sgx_size;
  uint64_t    pmgr_base;
  uint64_t    pmgr_size;
  const char  *wddm_hid;     /* 8 chars: "APG28112", "APG28132", "APG26040", "APG26041" */
  const char  *legacy_hid;   /* 8 chars: "APG08112", "APG08132", "APG06040", "APG06041" */
  const char  *oem_table_id; /* 8 chars: "T8112AGX", "T8132AGX", "T6040AGX", "T6041AGX" */
  const char  *label;        /* e.g. "T8112/G14G", "T8132/G16G", "T6040/G16S", "T6041/G16X" */
} asi_agx_soc_desc_t;

/* EL2 vGICv3 INTID == ACPI GSIV for gfx-asc recv-not-empty (T8112 AIC2 712 -> INTID 718).
 * Matches hv_win_msi.h HV_WIN_PLAT_GFX_ASC_SPI and DsdtT8112.asl GSIV numbering. */
#define ASI_AGX_T8112_GFX_ASC_GSIV       718U
#define ASI_AGX_GIC_SPI_MIN              32U
#define ASI_AGX_GIC_SPI_MAX              1019U

/* ---- Authenticated GPU Backing Pool ("AGBP") ABI v1 (matches Glass agxw_backing_pool.h) ---- */
#define ASI_AGBP_V1_SIGNATURE            0x50424741U /* "AGBP" */
#define ASI_AGBP_V1_VERSION              1U
#define ASI_AGBP_V1_STRUCT_SIZE          128U
#define ASI_AGBP_V1_PAGE_SHIFT           14U
#define ASI_AGBP_V1_PAGE_SIZE            0x4000ULL
#define ASI_AGBP_V1_HEADER_SIZE          ASI_AGBP_V1_PAGE_SIZE
#define ASI_AGBP_V1_DATA_SIZE            0x40000000ULL /* 1 GiB */
#define ASI_AGBP_V1_RESERVATION_SIZE     (ASI_AGBP_V1_HEADER_SIZE + ASI_AGBP_V1_DATA_SIZE)
#define ASI_AGBP_V1_PAGE_COUNT           65536U
#define ASI_AGBP_V1_LOCAL_ALIGN          0x10000ULL /* 64 KiB VidMm Use64KBPages alignment */
#define ASI_AGBP_V1_REQUIRED_FLAGS       0x1FU

/* Wire-identical to m1n1 struct hv_win_agx_carveout_desc (24 bytes) */
typedef struct ASI_AGX_PACKED {
  uint64_t phys_base;
  uint64_t map_size;
  uint32_t payload_size;
  uint32_t flags;
} asi_agx_carveout_desc_t;

/* Wire-identical to m1n1 struct hv_win_agx_handoff_stamp_v1 (160 bytes) */
typedef struct ASI_AGX_PACKED {
  uint32_t signature;
  uint16_t version;
  uint16_t structure_size;
  uint32_t generator_abi;
  uint32_t role;

  uint32_t chip_id;
  uint32_t gpu_gen;
  uint32_t gpu_variant;
  uint32_t gpu_core;
  uint32_t gpu_rev_id;
  uint32_t num_cores;

  uint32_t firmware_compat_maj;
  uint32_t firmware_compat_min;

  uint32_t builder_arm;

  uint32_t os_firmware_0;
  uint32_t os_firmware_1;
  uint32_t os_firmware_2;

  uint32_t hwdata_a_size;
  uint32_t hwdata_b_size;
  uint32_t globals_size;

  uint32_t hwdata_a_map_size;
  uint32_t hwdata_b_map_size;
  uint32_t globals_map_size;

  uint32_t reserved0;
  uint32_t reserved1;

  uint64_t reservation_base;
  uint64_t reservation_size;
  uint64_t hwdata_a_base;
  uint64_t hwdata_b_base;
  uint64_t globals_base;

  uint32_t hwdata_a_crc32;
  uint32_t hwdata_b_crc32;
  uint32_t globals_crc32;

  uint32_t reserved2;
  uint32_t reserved3;

  uint32_t stamp_crc32;
} asi_agx_handoff_stamp_v1_t;

/* Wire-identical to m1n1 struct hv_win_agx_handoff_info_v1 (400 bytes) */
typedef struct ASI_AGX_PACKED {
  uint32_t                   signature;
  uint16_t                   version;
  uint16_t                   structure_size;
  uint32_t                   flags;
  uint32_t                   chip_id;

  uint32_t                   hw_core_mask;
  uint32_t                   active_cores;
  uint32_t                   sgx_spi;
  uint32_t                   gfx_asc_spi;

  uint64_t                   sgx_mmio_base;
  uint64_t                   sgx_mmio_size;
  uint64_t                   gfx_asc_mmio_base;
  uint64_t                   gfx_asc_mmio_size;
  uint64_t                   ps_gfx_pa;
  uint64_t                   agbp_base;
  uint64_t                   agbp_size;

  asi_agx_carveout_desc_t    carveouts[ASI_AGX_CARVEOUT_COUNT];
  asi_agx_handoff_stamp_v1_t stamp;

  uint32_t                   info_crc32;
  uint32_t                   reserved;
} asi_agx_handoff_info_v1_t;

/* Wire-identical to Glass struct agxw_backing_pool_v1 (128 bytes) */
typedef struct ASI_AGX_PACKED {
  uint32_t signature;
  uint16_t version;
  uint16_t structure_size;
  uint32_t flags;
  uint32_t header_crc32;
  uint64_t reservation_base;
  uint64_t reservation_size;
  uint64_t data_base;
  uint64_t data_size;
  uint64_t guest_memory_base;
  uint64_t original_guest_top;
  uint64_t physical_memory_top;
  uint32_t page_shift;
  uint32_t page_count;
  uint32_t chip_id;
  uint16_t gpu_generation;
  uint8_t  gpu_variant;
  uint8_t  reserved0;
  uint64_t gpu_initdata_base;
  uint64_t gpu_initdata_size;
  uint64_t wireless_base;
  uint64_t wireless_size;
  uint64_t reserved1;
} asi_agbp_v1_header_t;

_Static_assert (sizeof (asi_agx_carveout_desc_t) == 24U,
                "asi_agx_carveout_desc_t must be 24 bytes");
_Static_assert (sizeof (asi_agx_handoff_stamp_v1_t) == ASI_AGX_HANDOFF_STAMP_SIZE,
                "asi_agx_handoff_stamp_v1_t must be 160 bytes");
_Static_assert (sizeof (asi_agx_handoff_info_v1_t) == ASI_AGX_INFO_SIZE,
                "asi_agx_handoff_info_v1_t must be 400 bytes");
_Static_assert (offsetof (asi_agx_handoff_info_v1_t, carveouts) == 88U,
                "asi_agx_handoff_info_v1_t.carveouts offset must be 88");
_Static_assert (offsetof (asi_agx_handoff_info_v1_t, stamp) == 232U,
                "asi_agx_handoff_info_v1_t.stamp offset must be 232");
_Static_assert (offsetof (asi_agx_handoff_info_v1_t, info_crc32) == 392U,
                "asi_agx_handoff_info_v1_t.info_crc32 offset must be 392");
_Static_assert (sizeof (asi_agbp_v1_header_t) == ASI_AGBP_V1_STRUCT_SIZE,
                "asi_agbp_v1_header_t must be 128 bytes");
_Static_assert (offsetof (asi_agbp_v1_header_t, reservation_base) == 16U,
                "asi_agbp_v1_header_t.reservation_base offset must be 16");
_Static_assert (offsetof (asi_agbp_v1_header_t, original_guest_top) == 56U,
                "asi_agbp_v1_header_t.original_guest_top offset must be 56");
_Static_assert (offsetof (asi_agbp_v1_header_t, chip_id) == 80U,
                "asi_agbp_v1_header_t.chip_id offset must be 80");
_Static_assert (offsetof (asi_agbp_v1_header_t, gpu_variant) == 86U,
                "asi_agbp_v1_header_t.gpu_variant offset must be 86");
_Static_assert (offsetof (asi_agbp_v1_header_t, reserved1) == 120U,
                "asi_agbp_v1_header_t.reserved1 offset must be 120");

typedef struct {
  uint64_t base;
  uint64_t length;
} asi_agx_phys_range_t;

typedef struct {
  asi_agx_carveout_desc_t carveouts[ASI_AGX_CARVEOUT_COUNT]; /* [2..7]: TTBS..Globals */
  uint64_t                agbp_base;                         /* [9]: 16 KiB aligned */
  uint64_t                agbp_size;                         /* [9]: 0x40004000 */
  uint64_t                boot_fb_base;                      /* [10]: 0 = omit BootFB */
  uint64_t                boot_fb_size;                      /* [10]: 0 = omit BootFB */
  uint32_t                gfx_asc_gsiv;                      /* IRQ: 718 (Level, ActiveHigh, Exclusive) */
} asi_agx_wddm_ssdt_cfg_t;

/* Pure IEEE 802.3 zlib CRC-32 (reflected polynomial 0xEDB88320). */
uint32_t
asi_agx_crc32 (
  const void  *data,
  size_t      length
  );

/* Returns true iff two non-empty non-wrapping ranges overlap (adjacency is allowed). */
bool
asi_agx_ranges_overlap (
  uint64_t  a_base,
  uint64_t  a_len,
  uint64_t  b_base,
  uint64_t  b_len
  );

/* Lookup verified AGX WDDM SoC descriptor by Apple chip ID (0x8112/0x8132/0x6040/0x6041). */
const asi_agx_soc_desc_t *
asi_agx_soc_desc_by_chip_id (
  uint32_t  chip_id
  );

/* Validate the 6 EL2 GPU DRAM carveout descriptors for a specific Apple Silicon chip ID. */
int
asi_agx_validate_carveouts_for_chip (
  const asi_agx_carveout_desc_t  carveouts[ASI_AGX_CARVEOUT_COUNT],
  uint32_t                       chip_id
  );

/* Validate the 6 EL2 GPU DRAM carveout descriptors (alignment, WB flag, exact T8112 sizes, disjointness). */
int
asi_agx_validate_carveouts (
  const asi_agx_carveout_desc_t  carveouts[ASI_AGX_CARVEOUT_COUNT]
  );

/* Validate the 400-byte "AGG1" EL2 metadata info header for a specific expected chip ID. */
int
asi_agx_validate_handoff_info_for_chip (
  const asi_agx_handoff_info_v1_t  *info,
  uint32_t                         expected_chip_id
  );

/* Validate the 400-byte "AGG1" EL2 metadata info header returned via HV_WIN_HVC_AGX_INFO (T8112). */
int
asi_agx_validate_handoff_info (
  const asi_agx_handoff_info_v1_t  *info
  );

/* Select the highest valid 16 KiB-aligned AGBP reservation base inside conventional DRAM
 * strictly above guest_memory_base, disjoint from all forbidden_ranges, preferring a
 * 64 KiB-aligned data_base (base + 0x4000) when available. */
int
asi_agx_select_agbp_base (
  const asi_agx_phys_range_t  *conv_ranges,
  size_t                      conv_count,
  const asi_agx_phys_range_t  *forbidden_ranges,
  size_t                      forbidden_count,
  uint64_t                    guest_memory_base,
  uint64_t                    *out_base
  );

/* Zero the complete 16 KiB header page [0..16383] and seal AGBP v1 for a specific chip ID. */
int
asi_agx_build_agbp_header_page_for_chip (
  void                  *header_page,
  size_t                header_page_size,
  uint64_t              reservation_base,
  uint64_t              guest_memory_base,
  uint64_t              physical_memory_top,
  uint32_t              chip_id,
  asi_agbp_v1_header_t  *out_header
  );

/* Zero the complete 16 KiB header page [0..16383], populate the exact 128-byte packed
 * T8112 G14G AGBP v1 header (flags = 0x1F, IEEE 802.3 CRC32 sealed).
 * Caller MUST flush DC CVAC (WriteBackDataCacheRange) after this call! */
int
asi_agx_build_agbp_header_page (
  void                  *header_page,
  size_t                header_page_size,
  uint64_t              reservation_base,
  uint64_t              guest_memory_base,
  uint64_t              physical_memory_top,
  asi_agbp_v1_header_t  *out_header
  );

/* Patch an in-memory DSDT AML copy for a specific chip ID to rename legacy Device(AGX0) ->
 * Device(AGXK) and legacy _HID ("APG08112"/"APG08132"/"APG06040"/"APG06041") -> "APG0KMD0". */
bool
asi_agx_patch_dsdt_rename_legacy_agx0_for_chip (
  uint8_t   *dsdt,
  size_t    dsdt_size,
  uint32_t  chip_id
  );

/* Patch an in-memory T8112 DSDT AML copy to rename legacy KMDOD Device(AGX0) -> Device(AGXK)
 * and _HID "APG08112" -> "APG0KMD0" (recomputing DSDT checksum) so the dynamic WDDM SSDT
 * \_SB.AGX0 never collides in the ACPI namespace. */
bool
asi_agx_patch_dsdt_rename_legacy_agx0 (
  uint8_t  *dsdt,
  size_t   dsdt_size
  );

/* Build the complete ACPI 6.5 SSDT ("TxxxxAGX") for a specific chip ID defining \_SB.AGX0
 * (_HID = "APG28112"/"APG28132"/"APG26040"/"APG26041") with _CRS [0..9] (+ optional [10] BootFB). */
int64_t
asi_agx_build_wddm_ssdt_for_chip (
  uint8_t                        *buf,
  size_t                         cap,
  const asi_agx_wddm_ssdt_cfg_t  *cfg,
  uint32_t                       chip_id
  );

/* Build the complete ACPI 6.5 SSDT ("T8112AGX") defining \_SB.AGX0 (_HID = "APG28112")
 * with strict _CRS order [0..9] (+ optional [10] BootFB) and exactly 1 IRQ (gfx-asc).
 * Returns total SSDT byte length (> 0) on success, or negative ASI_AGX_WDDM_ERR_*. */
int64_t
asi_agx_build_wddm_ssdt (
  uint8_t                        *buf,
  size_t                         cap,
  const asi_agx_wddm_ssdt_cfg_t  *cfg
  );

#endif /* ASI_WIN_AGX_WDDM_CORE_H */
