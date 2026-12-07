/** @file
  Host C11 ASan/UBSan contract test for AsiWinAgxWddmCore (Phase-2 Mac14,2 /
  T8112 / G14G UEFI AGBP 1 GiB backing pool + ACPI AGX0/APG28112 SSDT +
  legacy DSDT rename).

  Links directly against Borealis Glass's unmodified C validators:
    - Glass/drivers/AppleAgxWddm/core/agxw_backing_pool.c
    - Glass/drivers/AppleAgxWddm/core/agxw_resources.c
    - Glass/drivers/AppleAgxGpu/cores/agx-resource-core/agx_resource.c
    - Glass/drivers/AppleAgxGpu/cores/agx-carveout-core/agx_carveout.c
    - Glass/drivers/AppleDisplay/AppleDisplayDcpResourceCore.c

  Build & run example:
    clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -O1 -g \
      -I. \
      -I/Volumes/w11-dev/borealis-build/Glass/drivers/AppleAgxWddm/core \
      -I/Volumes/w11-dev/borealis-build/Glass/drivers/AppleAgxGpu/cores/agx-resource-core \
      -I/Volumes/w11-dev/borealis-build/Glass/drivers/AppleAgxGpu/cores/agx-carveout-core \
      -I/Volumes/w11-dev/borealis-build/Glass/drivers/AppleDisplay \
      AsiWinAgxWddmCore.c test_agx_wddm_uefi.c \
      /Volumes/w11-dev/borealis-build/Glass/drivers/AppleAgxWddm/core/agxw_backing_pool.c \
      /Volumes/w11-dev/borealis-build/Glass/drivers/AppleAgxWddm/core/agxw_resources.c \
      /Volumes/w11-dev/borealis-build/Glass/drivers/AppleAgxGpu/cores/agx-resource-core/agx_resource.c \
      /Volumes/w11-dev/borealis-build/Glass/drivers/AppleAgxGpu/cores/agx-carveout-core/agx_carveout.c \
      /Volumes/w11-dev/borealis-build/Glass/drivers/AppleDisplay/AppleDisplayDcpResourceCore.c \
      -o /tmp/test_agx_wddm_uefi && /tmp/test_agx_wddm_uefi

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AsiWinAgxWddmCore.h"
#include "agx_carveout.h"
#include "agx_resource.h"
#include "agxw_backing_pool.h"
#include "agxw_resources.h"
#include "AppleDisplayDcpResourceCore.h"

/* ---- Compile-time ABI parity against Glass headers ---- */
#define ASSERT_AGBP_FIELD_PARITY(field)                                        \
  _Static_assert (                                                             \
    offsetof (asi_agbp_v1_header_t, field) ==                                  \
      offsetof (struct agxw_backing_pool_v1, field),                           \
    "AGBP v1 field offset mismatch: " #field                                   \
    )

_Static_assert (
  sizeof (asi_agbp_v1_header_t) == sizeof (struct agxw_backing_pool_v1),
  "AGBP v1 struct size mismatch"
  );
ASSERT_AGBP_FIELD_PARITY (signature);
ASSERT_AGBP_FIELD_PARITY (version);
ASSERT_AGBP_FIELD_PARITY (structure_size);
ASSERT_AGBP_FIELD_PARITY (flags);
ASSERT_AGBP_FIELD_PARITY (header_crc32);
ASSERT_AGBP_FIELD_PARITY (reservation_base);
ASSERT_AGBP_FIELD_PARITY (reservation_size);
ASSERT_AGBP_FIELD_PARITY (data_base);
ASSERT_AGBP_FIELD_PARITY (data_size);
ASSERT_AGBP_FIELD_PARITY (guest_memory_base);
ASSERT_AGBP_FIELD_PARITY (original_guest_top);
ASSERT_AGBP_FIELD_PARITY (physical_memory_top);
ASSERT_AGBP_FIELD_PARITY (page_shift);
ASSERT_AGBP_FIELD_PARITY (page_count);
ASSERT_AGBP_FIELD_PARITY (chip_id);
ASSERT_AGBP_FIELD_PARITY (gpu_generation);
ASSERT_AGBP_FIELD_PARITY (gpu_variant);
ASSERT_AGBP_FIELD_PARITY (reserved0);
ASSERT_AGBP_FIELD_PARITY (gpu_initdata_base);
ASSERT_AGBP_FIELD_PARITY (gpu_initdata_size);
ASSERT_AGBP_FIELD_PARITY (wireless_base);
ASSERT_AGBP_FIELD_PARITY (wireless_size);
ASSERT_AGBP_FIELD_PARITY (reserved1);

_Static_assert (ASI_AGBP_V1_SIGNATURE == AGXW_BACKING_POOL_V1_SIGNATURE, "AGBP sig");
_Static_assert (ASI_AGBP_V1_REQUIRED_FLAGS == AGXW_BACKING_POOL_V1_REQUIRED_FLAGS, "AGBP flags");
_Static_assert (ASI_AGBP_V1_RESERVATION_SIZE == AGXW_BACKING_POOL_V1_RESERVATION_SIZE, "AGBP size");
_Static_assert (ASI_AGX_T8112_ASC_BASE == NTASI_AGX_T8112_ASC_BASE, "T8112 ASC base");
_Static_assert (ASI_AGX_T8112_ASC_SIZE == NTASI_AGX_T8112_ASC_SIZE, "T8112 ASC size");
_Static_assert (ASI_AGX_T8112_SGX_BASE == NTASI_AGX_T8112_SGX_BASE, "T8112 SGX base");
_Static_assert (ASI_AGX_T8112_SGX_SIZE == NTASI_AGX_T8112_SGX_SIZE, "T8112 SGX size");
_Static_assert (ASI_AGX_T8112_PMGR_BASE == NTASI_AGX_T8112_PMGR_BASE, "T8112 PMGR base");
_Static_assert (ASI_AGX_T8112_PMGR_SIZE == NTASI_AGX_T8112_PMGR_SIZE, "T8112 PMGR size");
_Static_assert (ASI_AGX_T8112_HWDATA_A_MAP_SIZE == NTASI_AGX_T8112_HWDATA_A_RESERVATION_SIZE, "HwDataA");
_Static_assert (ASI_AGX_T8112_HWDATA_B_MAP_SIZE == NTASI_AGX_T8112_HWDATA_B_RESERVATION_SIZE, "HwDataB");
_Static_assert (ASI_AGX_T8112_GLOBALS_MAP_SIZE == NTASI_AGX_T8112_GLOBALS_RESERVATION_SIZE, "Globals");

static int  g_failures = 0;

static void
check (
  bool        cond,
  const char  *what
  )
{
  if (!cond) {
    fprintf (stderr, "FAIL: %s\n", what);
    g_failures++;
  }
}

static uint16_t
rd_le16 (
  const uint8_t  *p
  )
{
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
rd_le32 (
  const uint8_t  *p
  )
{
  return (uint32_t)p[0] |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t
rd_le64 (
  const uint8_t  *p
  )
{
  return (uint64_t)rd_le32 (p) | ((uint64_t)rd_le32 (p + 4) << 32);
}

static uint8_t
acpi_checksum (
  const uint8_t  *buf,
  size_t         len
  )
{
  uint8_t  sum = 0;
  size_t   i;

  for (i = 0; i < len; i++) {
    sum = (uint8_t)(sum + buf[i]);
  }

  return sum;
}

static void
fill_sample_t8112_carveouts (
  asi_agx_carveout_desc_t  c[ASI_AGX_CARVEOUT_COUNT]
  )
{
  const uint32_t  iboot_flags = ASI_AGX_CARVEOUT_FLAG_NORMAL_WB |
                                ASI_AGX_CARVEOUT_FLAG_IBOOT |
                                ASI_AGX_CARVEOUT_FLAG_MAPPED_S2;
  const uint32_t  el2_flags   = ASI_AGX_CARVEOUT_FLAG_NORMAL_WB |
                                ASI_AGX_CARVEOUT_FLAG_EL2_ALLOC |
                                ASI_AGX_CARVEOUT_FLAG_MAPPED_S2 |
                                ASI_AGX_CARVEOUT_FLAG_RO_HINT;

  memset (c, 0, sizeof (asi_agx_carveout_desc_t) * ASI_AGX_CARVEOUT_COUNT);
  c[ASI_AGX_CARVEOUT_TTBS].phys_base       = UINT64_C (0xBFFFBC000);
  c[ASI_AGX_CARVEOUT_TTBS].map_size        = UINT64_C (0x4000);
  c[ASI_AGX_CARVEOUT_TTBS].flags           = iboot_flags;

  c[ASI_AGX_CARVEOUT_PAGETABLES].phys_base = UINT64_C (0xBFFF78000);
  c[ASI_AGX_CARVEOUT_PAGETABLES].map_size  = UINT64_C (0x40000);
  c[ASI_AGX_CARVEOUT_PAGETABLES].flags     = iboot_flags;

  c[ASI_AGX_CARVEOUT_HANDOFF].phys_base    = UINT64_C (0xBFFF70000);
  c[ASI_AGX_CARVEOUT_HANDOFF].map_size     = UINT64_C (0x4000);
  c[ASI_AGX_CARVEOUT_HANDOFF].flags        = iboot_flags;

  c[ASI_AGX_CARVEOUT_HWDATA_A].phys_base    = UINT64_C (0xBDE510000);
  c[ASI_AGX_CARVEOUT_HWDATA_A].map_size     = ASI_AGX_T8112_HWDATA_A_MAP_SIZE;
  c[ASI_AGX_CARVEOUT_HWDATA_A].payload_size = 0x4500U;
  c[ASI_AGX_CARVEOUT_HWDATA_A].flags        = el2_flags;

  c[ASI_AGX_CARVEOUT_HWDATA_B].phys_base    = UINT64_C (0xBDE518000);
  c[ASI_AGX_CARVEOUT_HWDATA_B].map_size     = ASI_AGX_T8112_HWDATA_B_MAP_SIZE;
  c[ASI_AGX_CARVEOUT_HWDATA_B].payload_size = 0x2000U;
  c[ASI_AGX_CARVEOUT_HWDATA_B].flags        = el2_flags;

  c[ASI_AGX_CARVEOUT_GLOBALS].phys_base    = UINT64_C (0xBDE51C000);
  c[ASI_AGX_CARVEOUT_GLOBALS].map_size     = ASI_AGX_T8112_GLOBALS_MAP_SIZE;
  c[ASI_AGX_CARVEOUT_GLOBALS].payload_size = 0x10000U;
  c[ASI_AGX_CARVEOUT_GLOBALS].flags        = el2_flags;
}

static void
test_agbp_selector_header_and_glass_validator (
  void
  )
{
  const uint64_t  guest_base = UINT64_C (0x810000000);
  const uint64_t  guest_end  = UINT64_C (0xBD0000000);
  /* PrePi puts 64 MiB UefiMemoryBase at top of guest RAM [0xBCC000000..0xBD0000000). */
  const uint64_t  conv_end   = UINT64_C (0xBCC000000);
  const uint64_t  phys_top   = UINT64_C (0xC00000000);

  asi_agx_phys_range_t  conv[1] = {
    { guest_base, conv_end - guest_base }
  };
  asi_agx_phys_range_t  forbidden[2] = {
    { UINT64_C (0xBDE510000), UINT64_C (0x34000) },
    { UINT64_C (0xBDC000000), UINT64_C (0x1040000) }
  };
  uint64_t  agbp_base = 0ULL;
  uint8_t   *hdr_page = NULL;
  asi_agbp_v1_header_t  built_hdr;
  struct agxw_backing_pool_v1  glass_hdr;
  struct agxw_backing_pool_v1_partition  part;

  check (
    asi_agx_select_agbp_base (conv, 1, forbidden, 2, guest_base, &agbp_base) == ASI_AGX_WDDM_OK,
    "select AGBP base in 16 GiB Mac14,2 layout"
    );
  check (
    (agbp_base & (ASI_AGBP_V1_PAGE_SIZE - 1ULL)) == 0ULL &&
    agbp_base > guest_base &&
    agbp_base + ASI_AGBP_V1_RESERVATION_SIZE <= conv_end &&
    ((agbp_base + ASI_AGBP_V1_HEADER_SIZE) & (ASI_AGBP_V1_LOCAL_ALIGN - 1ULL)) == 0ULL,
    "selected AGBP base is 16 KiB aligned with 64 KiB aligned data_base"
    );

  /* Poison 16 KiB header page before building so we prove trailing bytes [128..16383] get zeroed. */
  hdr_page = malloc ((size_t)ASI_AGBP_V1_HEADER_SIZE);
  check (hdr_page != NULL, "allocate 16 KiB header page");
  if (hdr_page == NULL) {
    return;
  }

  memset (hdr_page, 0xA5, (size_t)ASI_AGBP_V1_HEADER_SIZE);
  memset (&built_hdr, 0, sizeof (built_hdr));
  check (
    asi_agx_build_agbp_header_page (
      hdr_page,
      (size_t)ASI_AGBP_V1_HEADER_SIZE,
      agbp_base,
      guest_base,
      phys_top,
      &built_hdr
      ) == ASI_AGX_WDDM_OK,
    "build T8112 G14G AGBP v1 header page"
    );
  check (
    built_hdr.signature == AGXW_BACKING_POOL_V1_SIGNATURE &&
    built_hdr.version == 1U &&
    built_hdr.structure_size == 128U &&
    built_hdr.flags == 0x1FU &&
    built_hdr.chip_id == 0x8112U &&
    built_hdr.gpu_generation == 14U &&
    built_hdr.gpu_variant == (uint8_t)'G' &&
    built_hdr.page_shift == 14U &&
    built_hdr.page_count == 65536U &&
    built_hdr.original_guest_top == agbp_base + ASI_AGBP_V1_RESERVATION_SIZE &&
    built_hdr.header_crc32 == agxw_backing_pool_crc32 (hdr_page, 0) + built_hdr.header_crc32,
    "built AGBP header fields match exact Phase-2 T8112 G14G contract"
    );

  /* Feed directly into Glass's unmodified agxw_backing_pool_v1_validate(). */
  memset (&glass_hdr, 0, sizeof (glass_hdr));
  check (
    agxw_backing_pool_v1_validate (
      hdr_page,
      (size_t)ASI_AGBP_V1_HEADER_SIZE,
      agbp_base,
      ASI_AGBP_V1_RESERVATION_SIZE,
      &glass_hdr
      ) == AGXW_BACKING_POOL_OK,
    "Glass agxw_backing_pool_v1_validate() accepts UEFI-built T8112 AGBP header"
    );
  check (
    glass_hdr.chip_id == 0x8112U &&
    glass_hdr.gpu_generation == 14U &&
    glass_hdr.gpu_variant == (uint8_t)'G' &&
    glass_hdr.flags == 0x1FU &&
    glass_hdr.reservation_base == agbp_base &&
    glass_hdr.reservation_size == ASI_AGBP_V1_RESERVATION_SIZE &&
    glass_hdr.data_base == agbp_base + ASI_AGBP_V1_HEADER_SIZE &&
    glass_hdr.data_size == ASI_AGBP_V1_DATA_SIZE &&
    glass_hdr.guest_memory_base == guest_base &&
    glass_hdr.original_guest_top == agbp_base + ASI_AGBP_V1_RESERVATION_SIZE &&
    glass_hdr.physical_memory_top == phys_top &&
    glass_hdr.header_crc32 == built_hdr.header_crc32,
    "Glass decoded AGBP fields match byte-for-byte"
    );

  /* Feed into Glass's VidMm Use64KBPages partitioner: 0-byte alignment gap! */
  memset (&part, 0, sizeof (part));
  check (
    agxw_backing_pool_v1_partition_local (
      &glass_hdr,
      AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE,
      256U,
      &part
      ) == AGXW_BACKING_POOL_OK &&
    part.alignment_gap_size == 0ULL &&
    part.vidmm_local_size == AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE &&
    (part.vidmm_local_base & (AGXW_BACKING_POOL_LOCAL_SEGMENT_ALIGNMENT - 1ULL)) == 0ULL,
    "Glass agxw_backing_pool_v1_partition_local() passes with 0-byte alignment gap"
    );

  /* Verify Glass carveout gate accepts all 6 EL2 carveouts + AGBP once excluded from OS RAM. */
  {
    asi_agx_carveout_desc_t          c[ASI_AGX_CARVEOUT_COUNT];
    struct ntasi_agx_carveout_range  os_ranges[2];
    struct ntasi_agx_carveout_range  carveouts[ASI_AGX_CARVEOUT_COUNT + 1];
    enum ntasi_agx_carveout_verdict  verdicts[ASI_AGX_CARVEOUT_COUNT + 1];
    size_t                           first_unsafe = 99;
    size_t                           i;

    fill_sample_t8112_carveouts (c);
    os_ranges[0].start  = guest_base;
    os_ranges[0].length = agbp_base - guest_base;
    os_ranges[1].start  = agbp_base + ASI_AGBP_V1_RESERVATION_SIZE;
    os_ranges[1].length = guest_end - os_ranges[1].start;

    for (i = 0; i < ASI_AGX_CARVEOUT_COUNT; i++) {
      carveouts[i].start  = c[i].phys_base;
      carveouts[i].length = c[i].map_size;
    }

    carveouts[ASI_AGX_CARVEOUT_COUNT].start  = agbp_base;
    carveouts[ASI_AGX_CARVEOUT_COUNT].length = ASI_AGBP_V1_RESERVATION_SIZE;

    check (
      ntasi_agx_carveout_classify_all (
        carveouts,
        ASI_AGX_CARVEOUT_COUNT + 1,
        os_ranges,
        2,
        verdicts,
        &first_unsafe
        ) == NTASI_AGX_CARVEOUT_OK &&
      first_unsafe == ASI_AGX_CARVEOUT_COUNT + 1,
      "Glass agx-carveout-core classifies all 6 carveouts + AGBP as RESERVED"
      );
  }

  /* Negative tests on trailing byte & CRC. */
  hdr_page[ASI_AGBP_V1_HEADER_SIZE - 1U] = 0x01U;
  check (
    agxw_backing_pool_v1_validate (
      hdr_page,
      (size_t)ASI_AGBP_V1_HEADER_SIZE,
      agbp_base,
      ASI_AGBP_V1_RESERVATION_SIZE,
      &glass_hdr
      ) == AGXW_BACKING_POOL_ERR_TRAILING,
    "Glass rejects non-zero trailing byte in AGBP header page"
    );
  hdr_page[ASI_AGBP_V1_HEADER_SIZE - 1U] = 0x00U;
  hdr_page[12] ^= 0x01U; /* Flip bit in header_crc32 */
  check (
    agxw_backing_pool_v1_validate (
      hdr_page,
      (size_t)ASI_AGBP_V1_HEADER_SIZE,
      agbp_base,
      ASI_AGBP_V1_RESERVATION_SIZE,
      &glass_hdr
      ) == AGXW_BACKING_POOL_ERR_CRC,
    "Glass rejects corrupted AGBP header CRC32"
    );

  /* Negative builder / selector checks. */
  check (
    asi_agx_build_agbp_header_page (
      hdr_page,
      (size_t)ASI_AGBP_V1_HEADER_SIZE,
      agbp_base + 0x1000ULL,
      guest_base,
      phys_top,
      NULL
      ) == ASI_AGX_WDDM_ERR_ALIGN,
    "builder rejects 4 KiB-only misaligned AGBP base"
    );
  check (
    asi_agx_build_agbp_header_page (
      hdr_page,
      (size_t)ASI_AGBP_V1_HEADER_SIZE,
      guest_base,
      guest_base,
      phys_top,
      NULL
      ) == ASI_AGX_WDDM_ERR_ALIGN,
    "builder rejects reservation_base == guest_memory_base"
    );
  check (
    asi_agx_build_agbp_header_page (
      hdr_page,
      (size_t)ASI_AGBP_V1_HEADER_SIZE,
      agbp_base,
      guest_base,
      agbp_base + ASI_AGBP_V1_RESERVATION_SIZE - 0x4000ULL,
      NULL
      ) == ASI_AGX_WDDM_ERR_SIZE,
    "builder rejects physical_memory_top < original_guest_top"
    );
  {
    asi_agx_phys_range_t  tiny[1] = {
      { guest_base, UINT64_C (0x20000000) } /* 512 MiB < 1 GiB + 16 KiB */
    };
    uint64_t              out = 0ULL;
    check (
      asi_agx_select_agbp_base (tiny, 1, NULL, 0, guest_base, &out) == ASI_AGX_WDDM_ERR_NO_SPACE,
      "selector returns ERR_NO_SPACE when RAM < 1 GiB + 16 KiB"
      );
  }

  free (hdr_page);
}

static void
seal_info_crc (
  asi_agx_handoff_info_v1_t  *info
  )
{
  info->info_crc32 = 0U;
  info->info_crc32 = asi_agx_crc32 (info, sizeof (*info));
}

static void
test_agg1_handoff_info_validation (
  void
  )
{
  asi_agx_handoff_info_v1_t  info;

  memset (&info, 0, sizeof (info));
  info.signature      = ASI_AGX_INFO_MAGIC;
  info.version        = ASI_AGX_INFO_VERSION;
  info.structure_size = ASI_AGX_INFO_SIZE;
  info.flags          = ASI_AGX_INFO_FLAG_INITDATA_READY |
                        ASI_AGX_INFO_FLAG_CARVEOUTS_WB |
                        ASI_AGX_INFO_FLAG_PS_GFX_HVC |
                        ASI_AGX_INFO_FLAG_PS_GFX_HOOKED |
                        ASI_AGX_INFO_FLAG_VMID_ISOLATED;
  info.chip_id           = ASI_AGX_T8112_CHIP_ID;
  info.hw_core_mask      = 0x1FDU;
  info.active_cores      = 8U;
  info.sgx_spi           = 714U;
  info.gfx_asc_spi       = ASI_AGX_T8112_GFX_ASC_GSIV;
  info.sgx_mmio_base     = ASI_AGX_T8112_SGX_BASE;
  info.sgx_mmio_size     = ASI_AGX_T8112_SGX_SIZE;
  info.gfx_asc_mmio_base = ASI_AGX_T8112_ASC_BASE;
  info.gfx_asc_mmio_size = ASI_AGX_T8112_ASC_SIZE;
  info.ps_gfx_pa         = ASI_AGX_T8112_PMGR_BASE + ASI_AGX_T8112_PMGR_PS_GFX_OFF;
  fill_sample_t8112_carveouts (info.carveouts);
  seal_info_crc (&info);

  check (
    asi_agx_validate_handoff_info (&info) == ASI_AGX_WDDM_OK,
    "valid AGG1 info header accepted"
    );

  /* Corrupt CRC */
  info.info_crc32 ^= 0x80U;
  check (
    asi_agx_validate_handoff_info (&info) == ASI_AGX_WDDM_ERR_CRC,
    "corrupted AGG1 info CRC rejected"
    );
  seal_info_crc (&info);

  /* Wrong chip_id (T6020) */
  info.chip_id = 0x6020U;
  seal_info_crc (&info);
  check (
    asi_agx_validate_handoff_info (&info) == ASI_AGX_WDDM_ERR_VARIANT,
    "non-T8112 AGG1 chip_id rejected"
    );
  info.chip_id = ASI_AGX_T8112_CHIP_ID;

  /* Wrong HwDataA size */
  info.carveouts[ASI_AGX_CARVEOUT_HWDATA_A].map_size = 0x4000ULL;
  seal_info_crc (&info);
  check (
    asi_agx_validate_handoff_info (&info) == ASI_AGX_WDDM_ERR_SIZE,
    "wrong HwDataA size rejected"
    );
  info.carveouts[ASI_AGX_CARVEOUT_HWDATA_A].map_size = ASI_AGX_T8112_HWDATA_A_MAP_SIZE;

  /* Overlapping carveouts */
  info.carveouts[ASI_AGX_CARVEOUT_HWDATA_B].phys_base =
    info.carveouts[ASI_AGX_CARVEOUT_HWDATA_A].phys_base + 0x4000ULL;
  seal_info_crc (&info);
  check (
    asi_agx_validate_handoff_info (&info) == ASI_AGX_WDDM_ERR_OVERLAP,
    "overlapping carveouts rejected"
    );
}

/* Decode an AML PkgLength starting at p, advancing *pos past the length bytes
 * and returning the total package length (including the PkgLength bytes themselves). */
static size_t
parse_aml_pkglen (
  const uint8_t  *buf,
  size_t         len,
  size_t         *pos
  )
{
  uint8_t  lead;
  size_t   follow;
  size_t   pkg_len;

  if (*pos >= len) {
    return 0;
  }

  lead   = buf[(*pos)++];
  follow = (size_t)(lead >> 6);
  if (follow == 0) {
    return (size_t)(lead & 0x3FU);
  }

  if (*pos + follow > len) {
    return 0;
  }

  pkg_len = (size_t)(lead & 0x0FU);
  for (size_t i = 0; i < follow; i++) {
    pkg_len |= (size_t)buf[(*pos)++] << (4U + i * 8U);
  }

  return pkg_len;
}

static bool
parse_ssdt_crs_into_glass (
  const uint8_t                   *aml,
  size_t                          aml_len,
  struct agxw_resource_inventory  *inv,
  uint32_t                        *out_gsiv,
  uint8_t                         *out_irq_flags
  )
{
  size_t    pos;
  size_t    scope_end;
  size_t    dev_end;
  size_t    buf_end;
  size_t    res_len;
  uint32_t  ordinal = 0;
  bool      found_end_tag = false;

  if ((aml_len < 36U) || (memcmp (aml, "SSDT", 4) != 0) ||
      (rd_le32 (aml + 4) != (uint32_t)aml_len) ||
      (acpi_checksum (aml, aml_len) != 0U) ||
      (memcmp (aml + 16, "T8112AGX", 8) != 0))
  {
    return false;
  }

  pos = 36U;
  /* Scope (\_SB_) */
  if (aml[pos++] != 0x10U) {
    return false;
  }

  {
    size_t  start = pos;
    size_t  plen  = parse_aml_pkglen (aml, aml_len, &pos);
    scope_end = start + plen;
    if ((plen == 0) || (scope_end != aml_len)) {
      return false;
    }
  }

  if ((pos + 5U > scope_end) || (memcmp (aml + pos, "\\_SB_", 5) != 0)) {
    return false;
  }

  pos += 5U;

  /* Device (AGX0) */
  if ((pos + 2U > scope_end) || (aml[pos] != 0x5BU) || (aml[pos + 1U] != 0x82U)) {
    return false;
  }

  pos += 2U;
  {
    size_t  start = pos;
    size_t  plen  = parse_aml_pkglen (aml, scope_end, &pos);
    dev_end = start + plen;
    if ((plen == 0) || (dev_end != scope_end)) {
      return false;
    }
  }

  if ((pos + 4U > dev_end) || (memcmp (aml + pos, "AGX0", 4) != 0)) {
    return false;
  }

  pos += 4U;

  /* Name (_HID, "APG28112"), Name (_UID, Zero), Name (_CCA, One) */
  static const uint8_t  kExpectedPrefix[27] = {
    0x08U, '_', 'H', 'I', 'D', 0x0DU, 'A', 'P', 'G', '2', '8', '1', '1', '2', 0x00U,
    0x08U, '_', 'U', 'I', 'D', 0x00U,
    0x08U, '_', 'C', 'C', 'A', 0x01U
  };
  if ((pos + sizeof (kExpectedPrefix) > dev_end) ||
      (memcmp (aml + pos, kExpectedPrefix, sizeof (kExpectedPrefix)) != 0))
  {
    return false;
  }

  pos += sizeof (kExpectedPrefix);

  /* Name (_CRS, Buffer (...) { ... }) */
  if ((pos + 6U > dev_end) || (aml[pos] != 0x08U) ||
      (memcmp (aml + pos + 1U, "_CRS", 4) != 0) || (aml[pos + 5U] != 0x11U))
  {
    return false;
  }

  pos += 6U;
  {
    size_t  start = pos;
    size_t  plen  = parse_aml_pkglen (aml, dev_end, &pos);
    buf_end = start + plen;
    if ((plen == 0) || (buf_end > dev_end)) {
      return false;
    }
  }

  if (aml[pos] == 0x0AU) {
    res_len = aml[pos + 1U];
    pos    += 2U;
  } else if (aml[pos] == 0x0BU) {
    res_len = rd_le16 (aml + pos + 1U);
    pos    += 3U;
  } else {
    return false;
  }

  if (pos + res_len != buf_end) {
    return false;
  }

  agxw_resource_inventory_init (inv);
  *out_gsiv      = 0U;
  *out_irq_flags = 0U;

  while (pos < buf_end) {
    uint8_t  tag = aml[pos];

    if (tag == 0x79U) {
      if (pos + 2U != buf_end) {
        return false;
      }

      found_end_tag = true;
      pos          += 2U;
      break;
    }

    if (tag == 0x8AU) {
      /* QWord Address Space Descriptor (ACPI 6.5 6.4.3.5.1) */
      uint16_t  dlen;
      uint8_t   res_type;
      uint8_t   gen_flags;
      uint8_t   ts_flags;
      uint64_t  min_addr;
      uint64_t  max_addr;
      uint64_t  len_addr;
      uint32_t  win_cm_flags;

      if (pos + 46U > buf_end) {
        return false;
      }

      dlen      = rd_le16 (aml + pos + 1U);
      res_type  = aml[pos + 3U];
      gen_flags = aml[pos + 4U];
      ts_flags  = aml[pos + 5U];
      min_addr  = rd_le64 (aml + pos + 14U);
      max_addr  = rd_le64 (aml + pos + 22U);
      len_addr  = rd_le64 (aml + pos + 38U);

      if ((dlen != 43U) || (res_type != 0x00U) || (gen_flags != 0x0DU) ||
          (len_addr == 0ULL) || (max_addr != min_addr + len_addr - 1ULL))
      {
        return false;
      }

      /* Map ACPI QWordMemory TypeSpecificFlags bits [2:1] (MEM cacheability) to
       * Windows CM_PARTIAL_RESOURCE_DESCRIPTOR.Flags:
       *   0x01 (NonCacheable, ReadWrite) -> 0x00
       *   0x03 (Cacheable, ReadWrite)    -> 0x20 (CM_RESOURCE_MEMORY_CACHEABLE)
       */
      if (ts_flags == 0x01U) {
        win_cm_flags = 0U;
      } else if (ts_flags == 0x03U) {
        win_cm_flags = AGXW_RESOURCE_MEMORY_CACHEABLE_FLAG;
      } else {
        return false;
      }

      if (agxw_resource_inventory_add (
            inv,
            AGXW_RESOURCE_DESCRIPTOR_MEMORY,
            ordinal++,
            min_addr,
            len_addr,
            win_cm_flags
            ) != AGXW_RESOURCES_OK)
      {
        return false;
      }

      pos += 46U;
    } else if (tag == 0x89U) {
      /* Extended Interrupt Descriptor (ACPI 6.5 6.4.3.6) */
      uint16_t  dlen;
      uint8_t   iflags;
      uint8_t   icount;
      uint32_t  gsiv;

      if (pos + 9U > buf_end) {
        return false;
      }

      dlen   = rd_le16 (aml + pos + 1U);
      iflags = aml[pos + 3U];
      icount = aml[pos + 4U];
      gsiv   = rd_le32 (aml + pos + 5U);
      if ((dlen != 6U) || (icount != 1U)) {
        return false;
      }

      *out_gsiv      = gsiv;
      *out_irq_flags = iflags;
      if (agxw_resource_inventory_add (
            inv,
            AGXW_RESOURCE_DESCRIPTOR_INTERRUPT,
            ordinal++,
            0ULL,
            0ULL,
            0U
            ) != AGXW_RESOURCES_OK)
      {
        return false;
      }

      pos += 9U;
    } else {
      return false;
    }
  }

  /* Verify Method (_STA, 0, NotSerialized) { Return (0x0F) } immediately follows _CRS. */
  static const uint8_t  kExpectedSta[10] = {
    0x14U, 0x09U, '_', 'S', 'T', 'A', 0x00U, 0xA4U, 0x0AU, 0x0FU
  };
  if (!found_end_tag || (pos + sizeof (kExpectedSta) != dev_end) ||
      (memcmp (aml + pos, kExpectedSta, sizeof (kExpectedSta)) != 0))
  {
    return false;
  }

  return true;
}

static void
maybe_dump_file (
  const char     *dump_dir,
  const char     *name,
  const uint8_t  *data,
  size_t         len
  )
{
  char  path[512];
  FILE  *fp;

  if (dump_dir == NULL) {
    return;
  }

  snprintf (path, sizeof (path), "%s/%s", dump_dir, name);
  fp = fopen (path, "wb");
  if (fp != NULL) {
    (void)fwrite (data, 1, len, fp);
    fclose (fp);
  }
}

static bool
aml_contains_bytes (
  const uint8_t  *haystack,
  size_t         haystack_len,
  const char     *needle,
  size_t         needle_len
  )
{
  size_t  i;

  if (needle_len > haystack_len) {
    return false;
  }

  for (i = 0U; i + needle_len <= haystack_len; i++) {
    if (memcmp (haystack + i, needle, needle_len) == 0) {
      return true;
    }
  }

  return false;
}

static void
test_wddm_ssdt_crs_against_glass (
  const char  *dump_dir
  )
{
  asi_agx_wddm_ssdt_cfg_t         cfg;
  uint8_t                         aml[1024];
  int64_t                         len;
  struct agxw_resource_inventory  inv;
  uint32_t                        gsiv      = 0U;
  uint8_t                         irq_flags = 0U;

  /* Case A: 10-resource layout (no BootFB) */
  memset (&cfg, 0, sizeof (cfg));
  fill_sample_t8112_carveouts (cfg.carveouts);
  cfg.agbp_base    = UINT64_C (0xB8BFFC000);
  cfg.agbp_size    = ASI_AGBP_V1_RESERVATION_SIZE;
  cfg.boot_fb_base = 0ULL;
  cfg.boot_fb_size = 0ULL;
  cfg.gfx_asc_gsiv = ASI_AGX_T8112_GFX_ASC_GSIV;

  len = asi_agx_build_wddm_ssdt (aml, sizeof (aml), &cfg);
  check (len > 36 && len < (int64_t)sizeof (aml), "10-resource T8112AGX SSDT builds");
  check (
    aml_contains_bytes (aml, (size_t)len, "APG28112", 8U) &&
    !aml_contains_bytes (aml, (size_t)len, "APG08112", 8U),
    "10-resource T8112AGX SSDT emits _HID APG28112 (distinct from legacy KMDOD APG08112)"
    );
  maybe_dump_file (dump_dir, "ssdt_t8112_10res.aml", aml, (size_t)len);

  check (
    parse_ssdt_crs_into_glass (aml, (size_t)len, &inv, &gsiv, &irq_flags),
    "parse 10-resource SSDT AML _CRS directly into Glass inventory"
    );
  check (
    agxw_resource_inventory_finalize (&inv, NULL, 0U) == AGXW_RESOURCES_OK,
    "Glass agxw_resource_inventory_finalize() accepts 10-resource T8112 SSDT"
    );
  check (
    inv.soc_kind == (uint8_t)NTASI_AGX_SOC_T8112 &&
    inv.pmgr_external_present == 1U &&
    inv.unified_display_present == 0U &&
    inv.memory_count == AGXW_T8112_RESOURCE_WITH_POOL_MEMORY_COUNT &&
    inv.backing_pool_index == AGXW_T8112_RESOURCE_BACKING_POOL_MEMORY_INDEX &&
    inv.interrupt_count == 1U &&
    inv.first_interrupt_ordinal == 10U &&
    inv.display.boot_framebuffer_present == 0 &&
    gsiv == 718U &&
    irq_flags == 0x01U,
    "10-resource Glass inventory matches T8112 G14G contract (GSIV=718, Level/ActiveHigh/Exclusive)"
    );

  /* Case B: 11-resource layout with 2560x1664 BootFB [10] */
  cfg.boot_fb_base = UINT64_C (0xBDC000000);
  cfg.boot_fb_size = UINT64_C (0x1040000); /* 10240 * 1664 = 16.25 MiB */

  len = asi_agx_build_wddm_ssdt (aml, sizeof (aml), &cfg);
  check (len > 36 && len < (int64_t)sizeof (aml), "11-resource T8112AGX SSDT builds");
  check (
    aml_contains_bytes (aml, (size_t)len, "APG28112", 8U) &&
    !aml_contains_bytes (aml, (size_t)len, "APG08112", 8U),
    "11-resource T8112AGX SSDT emits _HID APG28112 (distinct from legacy KMDOD APG08112)"
    );
  maybe_dump_file (dump_dir, "ssdt_t8112_11res.aml", aml, (size_t)len);

  check (
    parse_ssdt_crs_into_glass (aml, (size_t)len, &inv, &gsiv, &irq_flags),
    "parse 11-resource SSDT AML _CRS directly into Glass inventory"
    );
  check (
    agxw_resource_inventory_finalize (&inv, NULL, 0U) == AGXW_RESOURCES_OK,
    "Glass agxw_resource_inventory_finalize() accepts 11-resource T8112 SSDT with BootFB"
    );
  check (
    inv.soc_kind == (uint8_t)NTASI_AGX_SOC_T8112 &&
    inv.pmgr_external_present == 1U &&
    inv.unified_display_present == 0U &&
    inv.memory_count == AGXW_T8112_RESOURCE_WITH_BOOTFB_MEMORY_COUNT &&
    inv.backing_pool_index == AGXW_T8112_RESOURCE_BACKING_POOL_MEMORY_INDEX &&
    inv.interrupt_count == 1U &&
    inv.first_interrupt_ordinal == 11U &&
    inv.display.boot_framebuffer_present == 1 &&
    inv.display.boot_framebuffer.start == UINT64_C (0xBDC000000) &&
    inv.display.boot_framebuffer.length == UINT64_C (0x1040000) &&
    asi_disp_boot_framebuffer_matches (&inv.display, UINT64_C (0xBDC000000), 10240U, 1664U) == 1 &&
    gsiv == 718U &&
    irq_flags == 0x01U,
    "11-resource Glass inventory + asi_disp_boot_framebuffer_matches() pass"
    );

  /* Negative SSDT builder tests */
  check (
    asi_agx_build_wddm_ssdt (aml, 64U, &cfg) == ASI_AGX_WDDM_ERR_SMALL,
    "SSDT builder rejects too-small output buffer"
    );
  cfg.boot_fb_base = cfg.agbp_base + 0x10000ULL;
  check (
    asi_agx_build_wddm_ssdt (aml, sizeof (aml), &cfg) == ASI_AGX_WDDM_ERR_OVERLAP,
    "SSDT builder rejects BootFB overlapping AGBP pool"
    );
  cfg.boot_fb_base = 0ULL;
  cfg.boot_fb_size = 0ULL;
  cfg.agbp_size    = ASI_AGBP_V1_DATA_SIZE; /* Missing 16 KiB header */
  check (
    asi_agx_build_wddm_ssdt (aml, sizeof (aml), &cfg) == ASI_AGX_WDDM_ERR_SIZE,
    "SSDT builder rejects wrong AGBP size"
    );
}

static void
test_patch_compiled_dsdt_t8112 (
  const char  *dsdt_path,
  const char  *dump_dir
  )
{
  FILE     *fp;
  long     fsize;
  uint8_t  *buf;
  size_t   nread;
  bool     found_agxk = false;
  bool     found_kmd0 = false;
  bool     found_agx0 = false;

  if (dsdt_path == NULL) {
    return;
  }

  fp = fopen (dsdt_path, "rb");
  check (fp != NULL, "open compiled DsdtT8112.aml");
  if (fp == NULL) {
    return;
  }

  fseek (fp, 0, SEEK_END);
  fsize = ftell (fp);
  fseek (fp, 0, SEEK_SET);
  check (fsize > 36 && fsize < 1024 * 1024, "DsdtT8112.aml size valid");
  buf = malloc ((size_t)fsize);
  check (buf != NULL, "allocate buffer for DsdtT8112.aml");
  if (buf == NULL) {
    fclose (fp);
    return;
  }

  nread = fread (buf, 1, (size_t)fsize, fp);
  fclose (fp);
  check (nread == (size_t)fsize, "read full DsdtT8112.aml");
  check (acpi_checksum (buf, (size_t)fsize) == 0U, "original DsdtT8112.aml checksum == 0");

  check (
    asi_agx_patch_dsdt_rename_legacy_agx0 (buf, (size_t)fsize),
    "patch compiled DsdtT8112.aml to rename legacy AGX0 -> AGXK / APG0KMD0"
    );
  check (acpi_checksum (buf, (size_t)fsize) == 0U, "patched DsdtT8112.aml checksum == 0");
  check (
    !asi_agx_patch_dsdt_rename_legacy_agx0 (buf, (size_t)fsize),
    "second call to rename legacy AGX0 returns false (already renamed)"
    );

  for (size_t i = 36U; i + 8U <= (size_t)fsize; i++) {
    if (memcmp (buf + i, "AGX0", 4) == 0) {
      found_agx0 = true;
    }

    if (memcmp (buf + i, "AGXK", 4) == 0) {
      found_agxk = true;
    }

    if (memcmp (buf + i, "APG0KMD0", 8) == 0) {
      found_kmd0 = true;
    }
  }

  check (!found_agx0 && found_agxk && found_kmd0, "legacy AGX0 fully renamed to AGXK / APG0KMD0");
  maybe_dump_file (dump_dir, "dsdt_t8112_patched.aml", buf, (size_t)fsize);
  free (buf);
}

int
main (
  int   argc,
  char  **argv
  )
{
  const char  *dsdt_path = NULL;
  const char  *dump_dir  = NULL;

  for (int i = 1; i < argc; i++) {
    if ((strcmp (argv[i], "--dsdt") == 0) && (i + 1 < argc)) {
      dsdt_path = argv[++i];
    } else if ((strcmp (argv[i], "--dump-dir") == 0) && (i + 1 < argc)) {
      dump_dir = argv[++i];
    }
  }

  test_agbp_selector_header_and_glass_validator ();
  test_agg1_handoff_info_validation ();
  test_wddm_ssdt_crs_against_glass (dump_dir);
  test_patch_compiled_dsdt_t8112 (dsdt_path, dump_dir);

  if (g_failures != 0) {
    fprintf (stderr, "test_agx_wddm_uefi: %d check(s) FAILED\n", g_failures);
    return 1;
  }

  puts ("test_agx_wddm_uefi: ALL CHECKS PASSED (AGBP + T8112 _CRS + carveout + DSDT rename)");
  return 0;
}
