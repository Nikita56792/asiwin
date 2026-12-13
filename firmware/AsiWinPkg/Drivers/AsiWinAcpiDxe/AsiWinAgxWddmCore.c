/** @file
  AsiWinAgxWddmCore.c: Freestanding C11 implementation of the Phase-2 Apple M2
  (T8112 / G14G) UEFI/ACPI AGX0 (APG28112) + 1 GiB AGBP Backing Pool contract.

  Zero heap allocations, zero libc calls, zero EDK2 header dependencies.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "AsiWinAgxWddmCore.h"

/* ACPI QWordMemory TypeSpecificFlags (ACPI 6.5 Table 6.45 / 19.6.109) */
#define ASI_ACPI_MEM_NONCACHEABLE_RW  0x01U /* NonCacheable, ReadWrite -> CM flags 0x00 */
#define ASI_ACPI_MEM_CACHEABLE_RW     0x03U /* Cacheable, ReadWrite    -> CM flags 0x20 */

static void
agx_memset (
  void     *dst,
  uint8_t  val,
  size_t   len
  )
{
  uint8_t  *p = (uint8_t *)dst;
  size_t   i;

  for (i = 0; i < len; i++) {
    p[i] = val;
  }
}

static void
agx_memcpy (
  void        *dst,
  const void  *src,
  size_t      len
  )
{
  uint8_t        *d = (uint8_t *)dst;
  const uint8_t  *s = (const uint8_t *)src;
  size_t         i;

  for (i = 0; i < len; i++) {
    d[i] = s[i];
  }
}

static int
agx_memcmp (
  const void  *a,
  const void  *b,
  size_t      len
  )
{
  const uint8_t  *pa = (const uint8_t *)a;
  const uint8_t  *pb = (const uint8_t *)b;
  size_t         i;

  for (i = 0; i < len; i++) {
    if (pa[i] != pb[i]) {
      return (int)pa[i] - (int)pb[i];
    }
  }

  return 0;
}

static uint32_t
agx_get_le32 (
  const uint8_t  *p
  )
{
  return (uint32_t)p[0] |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void
agx_put_le16 (
  uint8_t   *p,
  uint16_t  v
  )
{
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void
agx_put_le32 (
  uint8_t   *p,
  uint32_t  v
  )
{
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
  p[2] = (uint8_t)((v >> 16) & 0xFFU);
  p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void
agx_put_le64 (
  uint8_t   *p,
  uint64_t  v
  )
{
  agx_put_le32 (p + 0, (uint32_t)(v & 0xFFFFFFFFULL));
  agx_put_le32 (p + 4, (uint32_t)(v >> 32));
}

static uint8_t
agx_acpi_sum (
  const uint8_t  *buf,
  size_t         len
  )
{
  uint8_t  sum = 0U;
  size_t   i;

  for (i = 0; i < len; i++) {
    sum = (uint8_t)(sum + buf[i]);
  }

  return sum;
}

static bool
agx_range_valid_16k (
  uint64_t  base,
  uint64_t  size
  )
{
  if ((base == 0ULL) || (size == 0ULL)) {
    return false;
  }

  if (((base & (ASI_AGX_PAGE_SIZE - 1ULL)) != 0ULL) ||
      ((size & (ASI_AGX_PAGE_SIZE - 1ULL)) != 0ULL))
  {
    return false;
  }

  if (base > UINT64_MAX - size) {
    return false;
  }

  return true;
}

uint32_t
asi_agx_crc32 (
  const void  *data,
  size_t      length
  )
{
  const uint8_t  *bytes = (const uint8_t *)data;
  uint32_t       crc    = 0xFFFFFFFFU;
  size_t         i;

  if ((bytes == NULL) && (length != 0U)) {
    return 0U;
  }

  for (i = 0; i < length; i++) {
    unsigned int  bit;

    crc ^= bytes[i];
    for (bit = 0U; bit < 8U; bit++) {
      crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
  }

  return ~crc;
}

bool
asi_agx_ranges_overlap (
  uint64_t  a_base,
  uint64_t  a_len,
  uint64_t  b_base,
  uint64_t  b_len
  )
{
  uint64_t  a_end;
  uint64_t  b_end;

  if ((a_len == 0ULL) || (b_len == 0ULL)) {
    return false;
  }

  if ((a_base > UINT64_MAX - a_len) || (b_base > UINT64_MAX - b_len)) {
    return true;
  }

  a_end = a_base + a_len;
  b_end = b_base + b_len;
  return (a_base < b_end) && (b_base < a_end);
}

int
asi_agx_validate_carveouts (
  const asi_agx_carveout_desc_t  carveouts[ASI_AGX_CARVEOUT_COUNT]
  )
{
  uint32_t  i;
  uint32_t  j;

  if (carveouts == NULL) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  for (i = 0U; i < ASI_AGX_CARVEOUT_COUNT; i++) {
    asi_agx_carveout_desc_t  c;

    agx_memcpy (&c, &carveouts[i], sizeof (c));
    if (!agx_range_valid_16k (c.phys_base, c.map_size) ||
        (c.phys_base < ASI_AGX_MIN_DRAM_PA))
    {
      return ASI_AGX_WDDM_ERR_ALIGN;
    }

    if ((c.flags & ASI_AGX_CARVEOUT_FLAG_NORMAL_WB) == 0U) {
      return ASI_AGX_WDDM_ERR_FLAGS;
    }
  }

  if ((carveouts[ASI_AGX_CARVEOUT_HWDATA_A].map_size != ASI_AGX_T8112_HWDATA_A_MAP_SIZE) ||
      (carveouts[ASI_AGX_CARVEOUT_HWDATA_B].map_size != ASI_AGX_T8112_HWDATA_B_MAP_SIZE) ||
      (carveouts[ASI_AGX_CARVEOUT_GLOBALS].map_size != ASI_AGX_T8112_GLOBALS_MAP_SIZE))
  {
    return ASI_AGX_WDDM_ERR_SIZE;
  }

  for (i = 0U; i < ASI_AGX_CARVEOUT_COUNT; i++) {
    for (j = i + 1U; j < ASI_AGX_CARVEOUT_COUNT; j++) {
      if (asi_agx_ranges_overlap (
            carveouts[i].phys_base,
            carveouts[i].map_size,
            carveouts[j].phys_base,
            carveouts[j].map_size
            ))
      {
        return ASI_AGX_WDDM_ERR_OVERLAP;
      }
    }
  }

  return ASI_AGX_WDDM_OK;
}

int
asi_agx_validate_handoff_info (
  const asi_agx_handoff_info_v1_t  *info
  )
{
  asi_agx_handoff_info_v1_t  copy;
  uint32_t                   recorded_crc;
  int                        rc;

  if (info == NULL) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  agx_memcpy (&copy, info, sizeof (copy));

  if ((copy.signature != ASI_AGX_INFO_MAGIC) ||
      (copy.version != ASI_AGX_INFO_VERSION) ||
      (copy.structure_size != ASI_AGX_INFO_SIZE) ||
      (copy.reserved != 0U))
  {
    return ASI_AGX_WDDM_ERR_MAGIC;
  }

  recorded_crc    = copy.info_crc32;
  copy.info_crc32 = 0U;
  if ((recorded_crc == 0U) || (asi_agx_crc32 (&copy, sizeof (copy)) != recorded_crc)) {
    return ASI_AGX_WDDM_ERR_CRC;
  }

  if (copy.chip_id != ASI_AGX_T8112_CHIP_ID) {
    return ASI_AGX_WDDM_ERR_VARIANT;
  }

  if ((copy.flags & (ASI_AGX_INFO_FLAG_INITDATA_READY | ASI_AGX_INFO_FLAG_CARVEOUTS_WB)) !=
      (ASI_AGX_INFO_FLAG_INITDATA_READY | ASI_AGX_INFO_FLAG_CARVEOUTS_WB))
  {
    return ASI_AGX_WDDM_ERR_FLAGS;
  }

  if ((copy.gfx_asc_spi < ASI_AGX_GIC_SPI_MIN) ||
      (copy.gfx_asc_spi > ASI_AGX_GIC_SPI_MAX))
  {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  rc = asi_agx_validate_carveouts (copy.carveouts);
  if (rc != ASI_AGX_WDDM_OK) {
    return rc;
  }

  return ASI_AGX_WDDM_OK;
}

static bool
agx_overlaps_any (
  uint64_t                    base,
  uint64_t                    len,
  const asi_agx_phys_range_t  *forbidden,
  size_t                      forbidden_count
  )
{
  size_t  i;

  for (i = 0; i < forbidden_count; i++) {
    if (asi_agx_ranges_overlap (base, len, forbidden[i].base, forbidden[i].length)) {
      return true;
    }
  }

  return false;
}

int
asi_agx_select_agbp_base (
  const asi_agx_phys_range_t  *conv_ranges,
  size_t                      conv_count,
  const asi_agx_phys_range_t  *forbidden_ranges,
  size_t                      forbidden_count,
  uint64_t                    guest_memory_base,
  uint64_t                    *out_base
  )
{
  const uint64_t  need = ASI_AGBP_V1_RESERVATION_SIZE;
  const uint64_t  page_mask = ASI_AGBP_V1_PAGE_SIZE - 1ULL;
  const uint64_t  local_mask = ASI_AGBP_V1_LOCAL_ALIGN - 1ULL;
  uint64_t        best = 0ULL;
  size_t          i;

  if ((conv_ranges == NULL) || (conv_count == 0U) || (out_base == NULL) ||
      ((guest_memory_base & page_mask) != 0ULL))
  {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  if ((forbidden_ranges == NULL) && (forbidden_count != 0U)) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  for (i = 0; i < conv_count; i++) {
    uint64_t  r_start = conv_ranges[i].base;
    uint64_t  r_len   = conv_ranges[i].length;
    uint64_t  r_end;
    uint64_t  max_base;
    uint64_t  cand;

    if ((r_len < need) || (r_start > UINT64_MAX - r_len)) {
      continue;
    }

    r_end    = r_start + r_len;
    max_base = (r_end - need) & ~page_mask;
    if ((max_base < r_start) || (max_base <= guest_memory_base)) {
      continue;
    }

    /* Prefer a 16 KiB-aligned reservation_base whose data_base (+0x4000) is 64 KiB-aligned
     * so Glass's VidMm Use64KBPages partition has a 0-byte alignment gap. */
    cand = max_base;
    if ((max_base >= ASI_AGBP_V1_HEADER_SIZE) &&
        (max_base <= UINT64_MAX - ASI_AGBP_V1_HEADER_SIZE))
    {
      uint64_t  data_aligned = ((max_base + ASI_AGBP_V1_HEADER_SIZE) & ~local_mask) -
                               ASI_AGBP_V1_HEADER_SIZE;

      if ((data_aligned >= r_start) &&
          (data_aligned > guest_memory_base) &&
          (data_aligned <= max_base) &&
          !agx_overlaps_any (data_aligned, need, forbidden_ranges, forbidden_count))
      {
        cand = data_aligned;
      }
    }

    if (agx_overlaps_any (cand, need, forbidden_ranges, forbidden_count)) {
      if ((cand != max_base) &&
          !agx_overlaps_any (max_base, need, forbidden_ranges, forbidden_count))
      {
        cand = max_base;
      } else {
        continue;
      }
    }

    if (cand > best) {
      best = cand;
    }
  }

  if (best == 0ULL) {
    return ASI_AGX_WDDM_ERR_NO_SPACE;
  }

  *out_base = best;
  return ASI_AGX_WDDM_OK;
}

int
asi_agx_build_agbp_header_page (
  void                  *header_page,
  size_t                header_page_size,
  uint64_t              reservation_base,
  uint64_t              guest_memory_base,
  uint64_t              physical_memory_top,
  asi_agbp_v1_header_t  *out_header
  )
{
  asi_agbp_v1_header_t  hdr;
  uint64_t              reservation_end;
  uint32_t              crc;

  if ((header_page == NULL) || (header_page_size != (size_t)ASI_AGBP_V1_HEADER_SIZE)) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  if (!agx_range_valid_16k (reservation_base, ASI_AGBP_V1_RESERVATION_SIZE)) {
    return ASI_AGX_WDDM_ERR_ALIGN;
  }

  if (((guest_memory_base & (ASI_AGBP_V1_PAGE_SIZE - 1ULL)) != 0ULL) ||
      (guest_memory_base >= reservation_base))
  {
    return ASI_AGX_WDDM_ERR_ALIGN;
  }

  reservation_end = reservation_base + ASI_AGBP_V1_RESERVATION_SIZE;
  if (physical_memory_top < reservation_end) {
    return ASI_AGX_WDDM_ERR_SIZE;
  }

  /* Zero the complete 16 KiB header page so bytes [128..16383] are strictly 0. */
  agx_memset (header_page, 0U, header_page_size);

  agx_memset (&hdr, 0U, sizeof (hdr));
  hdr.signature           = ASI_AGBP_V1_SIGNATURE;
  hdr.version             = ASI_AGBP_V1_VERSION;
  hdr.structure_size      = ASI_AGBP_V1_STRUCT_SIZE;
  hdr.flags               = ASI_AGBP_V1_REQUIRED_FLAGS;
  hdr.header_crc32        = 0U;
  hdr.reservation_base    = reservation_base;
  hdr.reservation_size    = ASI_AGBP_V1_RESERVATION_SIZE;
  hdr.data_base           = reservation_base + ASI_AGBP_V1_HEADER_SIZE;
  hdr.data_size           = ASI_AGBP_V1_DATA_SIZE;
  hdr.guest_memory_base   = guest_memory_base;
  hdr.original_guest_top  = reservation_end;
  hdr.physical_memory_top = physical_memory_top;
  hdr.page_shift          = ASI_AGBP_V1_PAGE_SHIFT;
  hdr.page_count          = ASI_AGBP_V1_PAGE_COUNT;
  hdr.chip_id             = ASI_AGX_T8112_CHIP_ID;
  hdr.gpu_generation      = ASI_AGX_T8112_GPU_GEN;
  hdr.gpu_variant         = ASI_AGX_T8112_GPU_VARIANT;
  hdr.reserved0           = 0U;
  hdr.gpu_initdata_base   = 0ULL;
  hdr.gpu_initdata_size   = 0ULL;
  hdr.wireless_base       = 0ULL;
  hdr.wireless_size       = 0ULL;
  hdr.reserved1           = 0ULL;

  crc = asi_agx_crc32 (&hdr, sizeof (hdr));
  if (crc == 0U) {
    return ASI_AGX_WDDM_ERR_CRC;
  }

  hdr.header_crc32 = crc;
  agx_memcpy (header_page, &hdr, sizeof (hdr));

  if (out_header != NULL) {
    agx_memcpy (out_header, &hdr, sizeof (hdr));
  }

  return ASI_AGX_WDDM_OK;
}

static size_t
aml_pkglen_bytes (
  size_t  payload_len
  )
{
  if (payload_len + 1U <= 63U) {
    return 1U;
  }

  if (payload_len + 2U <= 4095U) {
    return 2U;
  }

  if (payload_len + 3U <= 1048575U) {
    return 3U;
  }

  return 4U;
}

static size_t
aml_emit_pkglen (
  uint8_t  *out,
  size_t   payload_len
  )
{
  size_t  nbytes = aml_pkglen_bytes (payload_len);
  size_t  total  = payload_len + nbytes;

  if (nbytes == 1U) {
    out[0] = (uint8_t)total;
    return 1U;
  }

  if (nbytes == 2U) {
    out[0] = (uint8_t)(0x40U | (total & 0x0FU));
    out[1] = (uint8_t)((total >> 4) & 0xFFU);
    return 2U;
  }

  if (nbytes == 3U) {
    out[0] = (uint8_t)(0x80U | (total & 0x0FU));
    out[1] = (uint8_t)((total >> 4) & 0xFFU);
    out[2] = (uint8_t)((total >> 12) & 0xFFU);
    return 3U;
  }

  out[0] = (uint8_t)(0xC0U | (total & 0x0FU));
  out[1] = (uint8_t)((total >> 4) & 0xFFU);
  out[2] = (uint8_t)((total >> 12) & 0xFFU);
  out[3] = (uint8_t)((total >> 20) & 0xFFU);
  return 4U;
}

static void
aml_emit_qword_memory (
  uint8_t   *out,
  uint64_t  base,
  uint64_t  length,
  uint8_t   type_specific_flags
  )
{
  /* ACPI 6.5 Section 6.4.3.5.1 QWord Address Space Descriptor (46 bytes):
   *   [0]      = 0x8A (QWord Address Space)
   *   [1..2]   = 0x002B (43 bytes following header)
   *   [3]      = 0x00 (Memory range)
   *   [4]      = 0x0D (ResourceConsumer | PosDecode | MinFixed | MaxFixed)
   *   [5]      = type_specific_flags (0x01=NonCacheable RW, 0x03=Cacheable RW)
   *   [6..13]  = Granularity (0)
   *   [14..21] = Address Minimum (base)
   *   [22..29] = Address Maximum (base + length - 1)
   *   [30..37] = Translation Offset (0)
   *   [38..45] = Address Length (length)
   */
  out[0] = 0x8AU;
  agx_put_le16 (out + 1, 43U);
  out[3] = 0x00U;
  out[4] = 0x0DU;
  out[5] = type_specific_flags;
  agx_put_le64 (out + 6, 0ULL);
  agx_put_le64 (out + 14, base);
  agx_put_le64 (out + 22, base + length - 1ULL);
  agx_put_le64 (out + 30, 0ULL);
  agx_put_le64 (out + 38, length);
}

static void
aml_emit_ext_interrupt (
  uint8_t   *out,
  uint32_t  gsiv
  )
{
  /* ACPI 6.5 Section 6.4.3.6 Extended Interrupt Descriptor (9 bytes):
   *   [0]    = 0x89 (Extended Interrupt)
   *   [1..2] = 0x0006 (6 bytes following header)
   *   [3]    = 0x01 (ResourceConsumer | Level | ActiveHigh | Exclusive)
   *   [4]    = 0x01 (1 interrupt number)
   *   [5..8] = GSIV (LE u32)
   */
  out[0] = 0x89U;
  agx_put_le16 (out + 1, 6U);
  out[3] = 0x01U;
  out[4] = 0x01U;
  agx_put_le32 (out + 5, gsiv);
}

int64_t
asi_agx_build_wddm_ssdt (
  uint8_t                        *buf,
  size_t                         cap,
  const asi_agx_wddm_ssdt_cfg_t  *cfg
  )
{
  /* Exact T8112 Phase-2 _CRS memory order: [0..9] mandatory + optional [10] BootFB */
  asi_agx_phys_range_t  ranges[11];
  uint8_t               flags[11];
  uint32_t              mem_count;
  uint32_t              i;
  uint32_t              j;
  int                   rc;
  size_t                res_len;
  size_t                buf_size_enc_len;
  size_t                crs_buf_payload;
  size_t                crs_buf_total;
  size_t                crs_name_total;
  size_t                dev_payload;
  size_t                dev_total;
  size_t                scope_payload;
  size_t                scope_total;
  size_t                table_len;
  size_t                off;

  /* Fixed Name/Method AML snippets inside Device (AGX0):
   *   Name (_HID, "APG28112") -> 08 '_''H''I''D' 0D 'A''P''G''2''8''1''1''2' 00 (15B)
   *   Name (_UID, Zero)       -> 08 '_''U''I''D' 00                             (6B)
   *   Name (_CCA, One)        -> 08 '_''C''C''A' 01                             (6B)
   *   Method (_STA, 0, NotSerialized) { Return (0x0F) }
   *                           -> 14 09 '_''S''T''A' 00 A4 0A 0F                 (10B)
   */
  static const uint8_t  kHidUidCca[27] = {
    0x08U, '_', 'H', 'I', 'D', 0x0DU, 'A', 'P', 'G', '2', '8', '1', '1', '2', 0x00U,
    0x08U, '_', 'U', 'I', 'D', 0x00U,
    0x08U, '_', 'C', 'C', 'A', 0x01U
  };
  static const uint8_t  kStaMethod[10] = {
    0x14U, 0x09U, '_', 'S', 'T', 'A', 0x00U, 0xA4U, 0x0AU, 0x0FU
  };

  if ((buf == NULL) || (cfg == NULL)) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  if ((cfg->gfx_asc_gsiv < ASI_AGX_GIC_SPI_MIN) ||
      (cfg->gfx_asc_gsiv > ASI_AGX_GIC_SPI_MAX))
  {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  rc = asi_agx_validate_carveouts (cfg->carveouts);
  if (rc != ASI_AGX_WDDM_OK) {
    return rc;
  }

  /* [0] ASC, [1] SGX */
  ranges[0].base   = ASI_AGX_T8112_ASC_BASE;
  ranges[0].length = ASI_AGX_T8112_ASC_SIZE;
  flags[0]         = ASI_ACPI_MEM_NONCACHEABLE_RW;

  ranges[1].base   = ASI_AGX_T8112_SGX_BASE;
  ranges[1].length = ASI_AGX_T8112_SGX_SIZE;
  flags[1]         = ASI_ACPI_MEM_NONCACHEABLE_RW;

  /* [2..7] EL2 GPU DRAM carveouts: TTBS, Pagetables, Handoff, HwDataA, HwDataB, Globals */
  for (i = 0U; i < ASI_AGX_CARVEOUT_COUNT; i++) {
    ranges[2U + i].base   = cfg->carveouts[i].phys_base;
    ranges[2U + i].length = cfg->carveouts[i].map_size;
    flags[2U + i]         = ASI_ACPI_MEM_NONCACHEABLE_RW;
  }

  /* [8] External PMGR page (0x23b700000 + 0x4000; ps_gfx @ +0x430) */
  ranges[8].base   = ASI_AGX_T8112_PMGR_BASE;
  ranges[8].length = ASI_AGX_T8112_PMGR_SIZE;
  flags[8]         = ASI_ACPI_MEM_NONCACHEABLE_RW;

  /* [9] AGBP 1 GiB + 16 KiB backing pool (MUST be Cacheable -> CM flags == 0x20!) */
  if ((cfg->agbp_size != ASI_AGBP_V1_RESERVATION_SIZE) ||
      !agx_range_valid_16k (cfg->agbp_base, cfg->agbp_size))
  {
    return ASI_AGX_WDDM_ERR_SIZE;
  }

  ranges[9].base   = cfg->agbp_base;
  ranges[9].length = cfg->agbp_size;
  flags[9]         = ASI_ACPI_MEM_CACHEABLE_RW;

  mem_count = 10U;

  /* [10] Optional UEFI GOP BootFB ownership window */
  if ((cfg->boot_fb_base != 0ULL) || (cfg->boot_fb_size != 0ULL)) {
    if (!agx_range_valid_16k (cfg->boot_fb_base, cfg->boot_fb_size)) {
      return ASI_AGX_WDDM_ERR_ALIGN;
    }

    ranges[10].base   = cfg->boot_fb_base;
    ranges[10].length = cfg->boot_fb_size;
    flags[10]         = ASI_ACPI_MEM_NONCACHEABLE_RW;
    mem_count         = 11U;
  }

  /* Verify all memory windows are strictly pairwise non-overlapping. */
  for (i = 0U; i < mem_count; i++) {
    for (j = i + 1U; j < mem_count; j++) {
      if (asi_agx_ranges_overlap (
            ranges[i].base,
            ranges[i].length,
            ranges[j].base,
            ranges[j].length
            ))
      {
        return ASI_AGX_WDDM_ERR_OVERLAP;
      }
    }
  }

  /* Compute exact AML sizes bottom-up. */
  res_len          = (size_t)mem_count * 46U + 9U + 2U; /* QWordMem*N + ExtInt + EndTag */
  buf_size_enc_len = (res_len <= 0xFFU) ? 2U : 3U;      /* BytePrefix or WordPrefix */
  crs_buf_payload  = buf_size_enc_len + res_len;
  crs_buf_total    = 1U + aml_pkglen_bytes (crs_buf_payload) + crs_buf_payload; /* 0x11 BufferOp */
  crs_name_total   = 5U + crs_buf_total;                                        /* 08 "_CRS" + Buffer */

  dev_payload = 4U + sizeof (kHidUidCca) + crs_name_total + sizeof (kStaMethod); /* "AGX0" + body */
  dev_total   = 2U + aml_pkglen_bytes (dev_payload) + dev_payload;               /* 5B 82 DeviceOp */

  scope_payload = 5U + dev_total;                                                /* "\_SB_" + Device */
  scope_total   = 1U + aml_pkglen_bytes (scope_payload) + scope_payload;         /* 10 ScopeOp */

  table_len = 36U + scope_total;
  if (table_len > cap) {
    return ASI_AGX_WDDM_ERR_SMALL;
  }

  agx_memset (buf, 0U, table_len);

  /* ACPI 6.5 SDT Header (36 bytes) */
  buf[0] = 'S';
  buf[1] = 'S';
  buf[2] = 'D';
  buf[3] = 'T';
  agx_put_le32 (buf + 4, (uint32_t)table_len);
  buf[8] = 2U; /* Revision 2 (64-bit integer AML) */
  buf[9] = 0U; /* Checksum filled at end */
  agx_memcpy (buf + 10, "APPLE ", 6U);
  agx_memcpy (buf + 16, "T8112AGX", 8U);
  agx_put_le32 (buf + 24, ASI_AGX_T8112_CHIP_ID);
  buf[28] = 'A';
  buf[29] = 'S';
  buf[30] = 'I';
  buf[31] = 'A';
  agx_put_le32 (buf + 32, 1U);

  off = 36U;

  /* Scope (\_SB_) */
  buf[off++] = 0x10U; /* ScopeOp */
  off       += aml_emit_pkglen (buf + off, scope_payload);
  buf[off++] = '\\';
  buf[off++] = '_';
  buf[off++] = 'S';
  buf[off++] = 'B';
  buf[off++] = '_';

  /* Device (AGX0) */
  buf[off++] = 0x5BU; /* ExtOpPrefix */
  buf[off++] = 0x82U; /* DeviceOp */
  off       += aml_emit_pkglen (buf + off, dev_payload);
  buf[off++] = 'A';
  buf[off++] = 'G';
  buf[off++] = 'X';
  buf[off++] = '0';

  /* Name (_HID, "APG28112"), Name (_UID, 0), Name (_CCA, 1) */
  agx_memcpy (buf + off, kHidUidCca, sizeof (kHidUidCca));
  off += sizeof (kHidUidCca);

  /* Name (_CRS, ResourceTemplate () { ... }) */
  buf[off++] = 0x08U; /* NameOp */
  buf[off++] = '_';
  buf[off++] = 'C';
  buf[off++] = 'R';
  buf[off++] = 'S';
  buf[off++] = 0x11U; /* BufferOp */
  off       += aml_emit_pkglen (buf + off, crs_buf_payload);
  if (res_len <= 0xFFU) {
    buf[off++] = 0x0AU; /* BytePrefix */
    buf[off++] = (uint8_t)res_len;
  } else {
    buf[off++] = 0x0BU; /* WordPrefix */
    agx_put_le16 (buf + off, (uint16_t)res_len);
    off += 2U;
  }

  for (i = 0U; i < mem_count; i++) {
    aml_emit_qword_memory (buf + off, ranges[i].base, ranges[i].length, flags[i]);
    off += 46U;
  }

  aml_emit_ext_interrupt (buf + off, cfg->gfx_asc_gsiv);
  off += 9U;

  /* EndTag */
  buf[off++] = 0x79U;
  buf[off++] = 0x00U;

  /* Method (_STA, 0, NotSerialized) { Return (0x0F) } */
  agx_memcpy (buf + off, kStaMethod, sizeof (kStaMethod));
  off += sizeof (kStaMethod);

  if (off != table_len) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  /* Seal ACPI SDT checksum byte [9] */
  buf[9] = (uint8_t)(0U - agx_acpi_sum (buf, table_len));
  return (int64_t)table_len;
}

bool
asi_agx_patch_dsdt_rename_legacy_agx0_for_chip (
  uint8_t   *dsdt,
  size_t    dsdt_size,
  uint32_t  chip_id
  )
{
  static const uint8_t  kReplacementHid[8] = {
    'A', 'P', 'G', '0', 'K', 'M', 'D', '0'
  };
  uint8_t               legacy_tail[19] = {
    'A', 'G', 'X', '0',
    0x08U, '_', 'H', 'I', 'D', 0x0DU,
    'A', 'P', 'G', '0', '0', '0', '0', '0', 0x00U
  };
  uint32_t              table_len;
  size_t                idx;

  if (chip_id == ASI_AGX_T8112_CHIP_ID) {
    legacy_tail[14] = '8';
    legacy_tail[15] = '1';
    legacy_tail[16] = '1';
    legacy_tail[17] = '2';
  } else if (chip_id == ASI_AGX_T8132_CHIP_ID) {
    legacy_tail[14] = '8';
    legacy_tail[15] = '1';
    legacy_tail[16] = '3';
    legacy_tail[17] = '2';
  } else if (chip_id == ASI_AGX_T6040_CHIP_ID) {
    legacy_tail[14] = '6';
    legacy_tail[15] = '0';
    legacy_tail[16] = '4';
    legacy_tail[17] = '0';
  } else if (chip_id == ASI_AGX_T6041_CHIP_ID) {
    legacy_tail[14] = '6';
    legacy_tail[15] = '0';
    legacy_tail[16] = '4';
    legacy_tail[17] = '1';
  } else {
    return false;
  }

  if ((dsdt == NULL) || (dsdt_size < 36U + 3U + sizeof (legacy_tail))) {
    return false;
  }

  table_len = agx_get_le32 (dsdt + 4);
  if ((table_len < 36U + 3U + sizeof (legacy_tail)) || (table_len > dsdt_size)) {
    return false;
  }

  for (idx = 36U; idx + 3U + sizeof (legacy_tail) <= (size_t)table_len; idx++) {
    size_t  pkg_len_bytes;
    size_t  name_off;

    if ((dsdt[idx] != 0x5BU) || (dsdt[idx + 1U] != 0x82U)) {
      continue;
    }

    pkg_len_bytes = (size_t)(dsdt[idx + 2U] >> 6) + 1U;
    name_off      = idx + 2U + pkg_len_bytes;
    if (name_off + sizeof (legacy_tail) > (size_t)table_len) {
      continue;
    }

    if (agx_memcmp (dsdt + name_off, legacy_tail, sizeof (legacy_tail)) == 0) {
      /* Rename legacy Device (AGX0) -> Device (AGXK) and _HID "APG0xxxx" -> "APG0KMD0".
       * Combined with clearing ASI_ACPI_AWFL_AGX (_STA == 0x00), legacy KMDOD AGX
       * is completely dormant and cannot conflict with the dynamic WDDM SSDT AGX0. */
      dsdt[name_off + 3U] = 'K';
      agx_memcpy (dsdt + name_off + 10U, kReplacementHid, sizeof (kReplacementHid));
      dsdt[9] = 0U;
      dsdt[9] = (uint8_t)(0U - agx_acpi_sum (dsdt, (size_t)table_len));
      return true;
    }
  }

  return false;
}

bool
asi_agx_patch_dsdt_rename_legacy_agx0 (
  uint8_t  *dsdt,
  size_t   dsdt_size
  )
{
  return asi_agx_patch_dsdt_rename_legacy_agx0_for_chip (
           dsdt,
           dsdt_size,
           ASI_AGX_T8112_CHIP_ID
           );
}

static uint64_t
agx_align_up_16k (
  uint64_t  val
  )
{
  if (val > UINT64_MAX - (ASI_AGX_PAGE_SIZE - 1ULL)) {
    return 0ULL;
  }

  return (val + (ASI_AGX_PAGE_SIZE - 1ULL)) & ~(ASI_AGX_PAGE_SIZE - 1ULL);
}

static bool
agx_g16_dram_range_valid (
  uint64_t  base,
  uint64_t  size,
  uint64_t  pa_limit
  )
{
  if (!agx_range_valid_16k (base, size)) {
    return false;
  }

  if (base < ASI_AGX_M4_MIN_DRAM_PA) {
    return false;
  }

  if (base + size > pa_limit) {
    return false;
  }

  return true;
}

bool
asi_agx_chip_is_g16 (
  uint32_t  chip_id
  )
{
  return (chip_id == ASI_AGX_T8132_CHIP_ID) ||
         (chip_id == ASI_AGX_T6040_CHIP_ID) ||
         (chip_id == ASI_AGX_T6041_CHIP_ID);
}

int
asi_agx_validate_g16_carveouts (
  const asi_agx_carveout_desc_t  carveouts[ASI_AGX_CARVEOUT_COUNT],
  uint64_t                       shared_l2_base,
  uint64_t                       shared_l2_size
  )
{
  asi_agx_phys_range_t  ranges[ASI_AGX_CARVEOUT_COUNT + 1U];
  uint32_t              count = 0U;
  uint32_t              i;
  uint32_t              j;

  if (carveouts == NULL) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  for (i = 0U; i < ASI_AGX_CARVEOUT_COUNT; i++) {
    asi_agx_carveout_desc_t  c;

    agx_memcpy (&c, &carveouts[i], sizeof (c));

    /* Slot 5 (__DATA_SHARED_RO) is optional on M4 G16 (absent on live Mac16,13 T8132). */
    if ((i == ASI_AGX_CARVEOUT_G16_FW_SHARED_RO) &&
        (c.phys_base == 0ULL) &&
        (c.map_size == 0ULL) &&
        (c.payload_size == 0U) &&
        (c.flags == 0U))
    {
      continue;
    }

    if (!agx_g16_dram_range_valid (c.phys_base, c.map_size, ASI_AGX_M4_PA_LIMIT)) {
      return ASI_AGX_WDDM_ERR_ALIGN;
    }

    if ((c.flags & ASI_AGX_CARVEOUT_FLAG_NORMAL_WB) == 0U) {
      return ASI_AGX_WDDM_ERR_FLAGS;
    }

    ranges[count].base   = c.phys_base;
    ranges[count].length = c.map_size;
    count++;
  }

  if (!agx_g16_dram_range_valid (shared_l2_base, shared_l2_size, ASI_AGX_M4_PA_LIMIT)) {
    return ASI_AGX_WDDM_ERR_ALIGN;
  }

  ranges[count].base   = shared_l2_base;
  ranges[count].length = shared_l2_size;
  count++;

  for (i = 0U; i < count; i++) {
    for (j = i + 1U; j < count; j++) {
      if (asi_agx_ranges_overlap (
            ranges[i].base,
            ranges[i].length,
            ranges[j].base,
            ranges[j].length
            ))
      {
        return ASI_AGX_WDDM_ERR_OVERLAP;
      }
    }
  }

  return ASI_AGX_WDDM_OK;
}

int
asi_agx_validate_g16_handoff_info (
  const asi_agx_handoff_info_v1_t  *info,
  uint32_t                         expected_chip_id
  )
{
  static const uint32_t      kRequiredFlags = ASI_AGX_INFO_FLAG_INITDATA_READY |
                                              ASI_AGX_INFO_FLAG_CARVEOUTS_WB |
                                              ASI_AGX_INFO_FLAG_G16_UAT42 |
                                              ASI_AGX_INFO_FLAG_G16_ASC_V6;
  asi_agx_handoff_info_v1_t  copy;
  asi_agx_phys_range_t       ranges[ASI_AGX_CARVEOUT_COUNT];
  uint32_t                   count = 0U;
  uint32_t                   recorded_crc;
  uint32_t                   i;
  uint32_t                   j;

  if (info == NULL) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  agx_memcpy (&copy, info, sizeof (copy));

  if ((copy.signature != ASI_AGX_INFO_MAGIC) ||
      (copy.version != ASI_AGX_INFO_VERSION) ||
      (copy.structure_size != ASI_AGX_INFO_SIZE) ||
      (copy.reserved != 0U))
  {
    return ASI_AGX_WDDM_ERR_MAGIC;
  }

  recorded_crc    = copy.info_crc32;
  copy.info_crc32 = 0U;
  if ((recorded_crc == 0U) || (asi_agx_crc32 (&copy, sizeof (copy)) != recorded_crc)) {
    return ASI_AGX_WDDM_ERR_CRC;
  }

  if (!asi_agx_chip_is_g16 (copy.chip_id) ||
      ((expected_chip_id != 0U) && (copy.chip_id != expected_chip_id)))
  {
    return ASI_AGX_WDDM_ERR_VARIANT;
  }

  if ((copy.flags & kRequiredFlags) != kRequiredFlags) {
    return ASI_AGX_WDDM_ERR_FLAGS;
  }

  if ((copy.gfx_asc_spi < ASI_AGX_GIC_SPI_MIN) ||
      (copy.gfx_asc_spi > ASI_AGX_GIC_SPI_MAX))
  {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  for (i = 0U; i < ASI_AGX_CARVEOUT_COUNT; i++) {
    asi_agx_carveout_desc_t  c;

    agx_memcpy (&c, &copy.carveouts[i], sizeof (c));
    if ((i == ASI_AGX_CARVEOUT_G16_FW_SHARED_RO) &&
        (c.phys_base == 0ULL) &&
        (c.map_size == 0ULL) &&
        (c.payload_size == 0U) &&
        (c.flags == 0U))
    {
      continue;
    }

    if (!agx_g16_dram_range_valid (c.phys_base, c.map_size, ASI_AGX_M4_PA_LIMIT)) {
      return ASI_AGX_WDDM_ERR_ALIGN;
    }

    if ((c.flags & ASI_AGX_CARVEOUT_FLAG_NORMAL_WB) == 0U) {
      return ASI_AGX_WDDM_ERR_FLAGS;
    }

    ranges[count].base   = c.phys_base;
    ranges[count].length = c.map_size;
    count++;
  }

  for (i = 0U; i < count; i++) {
    for (j = i + 1U; j < count; j++) {
      if (asi_agx_ranges_overlap (
            ranges[i].base,
            ranges[i].length,
            ranges[j].base,
            ranges[j].length
            ))
      {
        return ASI_AGX_WDDM_ERR_OVERLAP;
      }
    }
  }

  return ASI_AGX_WDDM_OK;
}

int
asi_agx_validate_g16_ext (
  const asi_agx_g16_ext_v1_t  *ext,
  uint32_t                    expected_chip_id
  )
{
  asi_agx_g16_ext_v1_t  copy;
  uint32_t              recorded_crc;
  uint64_t              pa_limit;
  uint64_t              text_map;
  uint64_t              data_map;

  if (ext == NULL) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  agx_memcpy (&copy, ext, sizeof (copy));

  if ((copy.signature != ASI_AGX_G16_EXT_MAGIC) ||
      (copy.version != ASI_AGX_G16_EXT_VERSION) ||
      (copy.structure_size != ASI_AGX_G16_EXT_SIZE) ||
      (copy.reserved != 0U))
  {
    return ASI_AGX_WDDM_ERR_MAGIC;
  }

  recorded_crc   = copy.ext_crc32;
  copy.ext_crc32 = 0U;
  if ((recorded_crc == 0U) || (asi_agx_crc32 (&copy, sizeof (copy)) != recorded_crc)) {
    return ASI_AGX_WDDM_ERR_CRC;
  }

  if (!asi_agx_chip_is_g16 (copy.chip_id) ||
      ((expected_chip_id != 0U) && (copy.chip_id != expected_chip_id)) ||
      (copy.gpu_gen != ASI_AGX_M4_GPU_GEN) ||
      (copy.pa_bits < ASI_AGX_M4_PA_BITS) ||
      (copy.pa_bits > 52U) ||
      (copy.ascwrap_version != ASI_AGX_ASCWRAP_V6_VER))
  {
    return ASI_AGX_WDDM_ERR_VARIANT;
  }

  pa_limit = 1ULL << copy.pa_bits;

  if (!agx_g16_dram_range_valid (copy.shared_l2_base, copy.shared_l2_size, pa_limit)) {
    return ASI_AGX_WDDM_ERR_ALIGN;
  }

  text_map = agx_align_up_16k ((uint64_t)copy.fw_text_size);
  data_map = agx_align_up_16k ((uint64_t)copy.fw_data_size);
  if ((copy.fw_text_size == 0U) ||
      (copy.fw_data_size == 0U) ||
      !agx_g16_dram_range_valid (copy.fw_text_pa, text_map, pa_limit) ||
      !agx_g16_dram_range_valid (copy.fw_data_pa, data_map, pa_limit))
  {
    return ASI_AGX_WDDM_ERR_SIZE;
  }

  if ((copy.fw_shared_ro_size > 0U) || (copy.fw_shared_ro_pa != 0ULL)) {
    uint64_t  ro_map = agx_align_up_16k ((uint64_t)copy.fw_shared_ro_size);

    if ((copy.fw_shared_ro_size == 0U) ||
        !agx_g16_dram_range_valid (copy.fw_shared_ro_pa, ro_map, pa_limit))
    {
      return ASI_AGX_WDDM_ERR_SIZE;
    }
  }

  return ASI_AGX_WDDM_OK;
}

int64_t
asi_agx_build_g16_wddm_ssdt (
  uint8_t                            *buf,
  size_t                             cap,
  const asi_agx_g16_wddm_ssdt_cfg_t  *cfg
  )
{
  /* Exact Glass-m4 G16 _CRS order (EnableDcpTakeover=0):
   *   [0] SGX MMIO (NonCacheable RW)
   *   [1] GFX-ASC MMIO (NonCacheable RW)
   *   [2] gfx-handoff (carveouts[2], Cacheable RW -> CM 0x20)
   *   [3] gpu-region / TTBs (carveouts[0], Cacheable RW -> CM 0x20)
   *   [4] gfx-shared-region / Pagetables (carveouts[1], Cacheable RW -> CM 0x20)
   *   [5] gfx-shared-l2-region (shared_l2, Cacheable RW -> CM 0x20)
   *   [6] FW __TEXT (carveouts[3], Cacheable RW -> CM 0x20)
   *   [7] FW __DATA (carveouts[4], Cacheable RW -> CM 0x20)
   *   [8] FW __DATA_SHARED_RO (carveouts[5], Cacheable RW -> CM 0x20, ONLY if size > 0)
   *   IRQ [0] = GFX-ASC SPI (Level, ActiveHigh, Exclusive) */
  asi_agx_phys_range_t  ranges[16];
  uint8_t               flags[16];
  uint32_t              mem_count;
  uint32_t              i;
  uint32_t              j;
  uint64_t              def_sgx_base;
  uint64_t              def_sgx_size;
  uint64_t              def_asc_base;
  uint64_t              def_asc_size;
  uint64_t              sgx_base;
  uint64_t              sgx_size;
  uint64_t              asc_base;
  uint64_t              asc_size;
  const char            *hid_str;
  const char            *oem_tid;
  int                   rc;
  size_t                res_len;
  size_t                buf_size_enc_len;
  size_t                crs_buf_payload;
  size_t                crs_buf_total;
  size_t                crs_name_total;
  size_t                dev_payload;
  size_t                dev_total;
  size_t                scope_payload;
  size_t                scope_total;
  size_t                table_len;
  size_t                off;
  uint8_t               hid_uid_cca[27] = {
    0x08U, '_', 'H', 'I', 'D', 0x0DU, 'A', 'P', 'G', '2', '0', '0', '0', '0', 0x00U,
    0x08U, '_', 'U', 'I', 'D', 0x00U,
    0x08U, '_', 'C', 'C', 'A', 0x01U
  };
  static const uint8_t  kStaMethod[10] = {
    0x14U, 0x09U, '_', 'S', 'T', 'A', 0x00U, 0xA4U, 0x0AU, 0x0FU
  };

  if ((buf == NULL) || (cfg == NULL)) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  if (cfg->chip_id == ASI_AGX_T8132_CHIP_ID) {
    hid_str      = "APG28132";
    oem_tid      = "T8132AGX";
    def_sgx_base = ASI_AGX_G16G_SGX_BASE;
    def_sgx_size = ASI_AGX_G16G_SGX_SIZE;
    def_asc_base = ASI_AGX_G16G_ASC_BASE;
    def_asc_size = ASI_AGX_G16G_ASC_SIZE;
  } else if (cfg->chip_id == ASI_AGX_T6040_CHIP_ID) {
    hid_str      = "APG26040";
    oem_tid      = "T6040AGX";
    def_sgx_base = ASI_AGX_G16S_SGX_BASE;
    def_sgx_size = ASI_AGX_G16S_SGX_SIZE;
    def_asc_base = ASI_AGX_G16S_ASC_BASE;
    def_asc_size = ASI_AGX_G16S_ASC_SIZE;
  } else if (cfg->chip_id == ASI_AGX_T6041_CHIP_ID) {
    hid_str      = "APG26041";
    oem_tid      = "T6041AGX";
    def_sgx_base = ASI_AGX_G16C_SGX_BASE;
    def_sgx_size = ASI_AGX_G16C_SGX_SIZE;
    def_asc_base = ASI_AGX_G16C_ASC_BASE;
    def_asc_size = ASI_AGX_G16C_ASC_SIZE;
  } else {
    return ASI_AGX_WDDM_ERR_VARIANT;
  }

  if ((cfg->gfx_asc_gsiv < ASI_AGX_GIC_SPI_MIN) ||
      (cfg->gfx_asc_gsiv > ASI_AGX_GIC_SPI_MAX))
  {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  rc = asi_agx_validate_g16_carveouts (
         cfg->carveouts,
         cfg->shared_l2_base,
         cfg->shared_l2_size
         );
  if (rc != ASI_AGX_WDDM_OK) {
    return rc;
  }

  sgx_base = (cfg->sgx_mmio_base != 0ULL) ? cfg->sgx_mmio_base : def_sgx_base;
  sgx_size = (cfg->sgx_mmio_size != 0ULL) ? cfg->sgx_mmio_size : def_sgx_size;
  asc_base = (cfg->gfx_asc_mmio_base != 0ULL) ? cfg->gfx_asc_mmio_base : def_asc_base;
  asc_size = (cfg->gfx_asc_mmio_size != 0ULL) ? cfg->gfx_asc_mmio_size : def_asc_size;

  if (!agx_range_valid_16k (sgx_base, sgx_size) ||
      !agx_range_valid_16k (asc_base, asc_size))
  {
    return ASI_AGX_WDDM_ERR_ALIGN;
  }

  /* [0] SGX MMIO, [1] GFX-ASC MMIO (NonCacheable RW) */
  ranges[0].base   = sgx_base;
  ranges[0].length = sgx_size;
  flags[0]         = ASI_ACPI_MEM_NONCACHEABLE_RW;

  ranges[1].base   = asc_base;
  ranges[1].length = asc_size;
  flags[1]         = ASI_ACPI_MEM_NONCACHEABLE_RW;

  /* [2] gfx-handoff (carveouts[2]) */
  ranges[2].base   = cfg->carveouts[ASI_AGX_CARVEOUT_HANDOFF].phys_base;
  ranges[2].length = cfg->carveouts[ASI_AGX_CARVEOUT_HANDOFF].map_size;
  flags[2]         = ASI_ACPI_MEM_CACHEABLE_RW;

  /* [3] gpu-region / TTBs (carveouts[0]) */
  ranges[3].base   = cfg->carveouts[ASI_AGX_CARVEOUT_TTBS].phys_base;
  ranges[3].length = cfg->carveouts[ASI_AGX_CARVEOUT_TTBS].map_size;
  flags[3]         = ASI_ACPI_MEM_CACHEABLE_RW;

  /* [4] gfx-shared-region / Pagetables (carveouts[1]) */
  ranges[4].base   = cfg->carveouts[ASI_AGX_CARVEOUT_PAGETABLES].phys_base;
  ranges[4].length = cfg->carveouts[ASI_AGX_CARVEOUT_PAGETABLES].map_size;
  flags[4]         = ASI_ACPI_MEM_CACHEABLE_RW;

  /* [5] gfx-shared-l2-region (shared_l2) */
  ranges[5].base   = cfg->shared_l2_base;
  ranges[5].length = cfg->shared_l2_size;
  flags[5]         = ASI_ACPI_MEM_CACHEABLE_RW;

  /* [6] FW __TEXT (carveouts[3]) */
  ranges[6].base   = cfg->carveouts[ASI_AGX_CARVEOUT_G16_FW_TEXT].phys_base;
  ranges[6].length = cfg->carveouts[ASI_AGX_CARVEOUT_G16_FW_TEXT].map_size;
  flags[6]         = ASI_ACPI_MEM_CACHEABLE_RW;

  /* [7] FW __DATA (carveouts[4]) */
  ranges[7].base   = cfg->carveouts[ASI_AGX_CARVEOUT_G16_FW_DATA].phys_base;
  ranges[7].length = cfg->carveouts[ASI_AGX_CARVEOUT_G16_FW_DATA].map_size;
  flags[7]         = ASI_ACPI_MEM_CACHEABLE_RW;

  mem_count = 8U;

  /* [8] FW __DATA_SHARED_RO (carveouts[5]): emit ONLY if map_size > 0 */
  if (cfg->carveouts[ASI_AGX_CARVEOUT_G16_FW_SHARED_RO].map_size > 0ULL) {
    ranges[8].base   = cfg->carveouts[ASI_AGX_CARVEOUT_G16_FW_SHARED_RO].phys_base;
    ranges[8].length = cfg->carveouts[ASI_AGX_CARVEOUT_G16_FW_SHARED_RO].map_size;
    flags[8]         = ASI_ACPI_MEM_CACHEABLE_RW;
    mem_count        = 9U;
  }

  /* Optional trailing 7 T8132 internal DCP MMIO windows (exact enum asi_direct_role order) */
  if ((cfg->include_dcp_windows != 0U) && (cfg->chip_id == ASI_AGX_T8132_CHIP_ID)) {
    static const asi_agx_phys_range_t  kT8132DcpWins[ASI_AGX_T8132_DCP_WINDOW_COUNT] = {
      { ASI_AGX_T8132_DCP_DISP0_BASE,      ASI_AGX_T8132_DCP_DISP0_SIZE      },
      { ASI_AGX_T8132_DCP_DISP1_BASE,      ASI_AGX_T8132_DCP_DISP1_SIZE      },
      { ASI_AGX_T8132_DCP_DISP0_DART_BASE, ASI_AGX_T8132_DCP_DISP0_DART_SIZE },
      { ASI_AGX_T8132_DCP_DART_BASE,       ASI_AGX_T8132_DCP_DART_SIZE       },
      { ASI_AGX_T8132_DCP_DISP2_BASE,      ASI_AGX_T8132_DCP_DISP2_SIZE      },
      { ASI_AGX_T8132_DCP_DISP3_BASE,      ASI_AGX_T8132_DCP_DISP3_SIZE      },
      { ASI_AGX_T8132_DCP_DISP4_BASE,      ASI_AGX_T8132_DCP_DISP4_SIZE      },
    };

    for (i = 0U; i < ASI_AGX_T8132_DCP_WINDOW_COUNT; i++) {
      ranges[mem_count] = kT8132DcpWins[i];
      flags[mem_count]  = ASI_ACPI_MEM_NONCACHEABLE_RW;
      mem_count++;
    }
  }

  /* Verify all emitted memory windows are strictly pairwise non-overlapping. */
  for (i = 0U; i < mem_count; i++) {
    for (j = i + 1U; j < mem_count; j++) {
      if (asi_agx_ranges_overlap (
            ranges[i].base,
            ranges[i].length,
            ranges[j].base,
            ranges[j].length
            ))
      {
        return ASI_AGX_WDDM_ERR_OVERLAP;
      }
    }
  }

  agx_memcpy (hid_uid_cca + 6U, hid_str, 8U);

  /* Compute exact AML sizes bottom-up. */
  res_len          = (size_t)mem_count * 46U + 9U + 2U; /* QWordMem*N + ExtInt + EndTag */
  buf_size_enc_len = (res_len <= 0xFFU) ? 2U : 3U;      /* BytePrefix or WordPrefix */
  crs_buf_payload  = buf_size_enc_len + res_len;
  crs_buf_total    = 1U + aml_pkglen_bytes (crs_buf_payload) + crs_buf_payload; /* 0x11 BufferOp */
  crs_name_total   = 5U + crs_buf_total;                                        /* 08 "_CRS" + Buffer */

  dev_payload = 4U + sizeof (hid_uid_cca) + crs_name_total + sizeof (kStaMethod); /* "AGX0" + body */
  dev_total   = 2U + aml_pkglen_bytes (dev_payload) + dev_payload;                /* 5B 82 DeviceOp */

  scope_payload = 5U + dev_total;                                                 /* "\_SB_" + Device */
  scope_total   = 1U + aml_pkglen_bytes (scope_payload) + scope_payload;          /* 10 ScopeOp */

  table_len = 36U + scope_total;
  if (table_len > cap) {
    return ASI_AGX_WDDM_ERR_SMALL;
  }

  agx_memset (buf, 0U, table_len);

  /* ACPI 6.5 SDT Header (36 bytes) */
  buf[0] = 'S';
  buf[1] = 'S';
  buf[2] = 'D';
  buf[3] = 'T';
  agx_put_le32 (buf + 4, (uint32_t)table_len);
  buf[8] = 2U; /* Revision 2 (64-bit integer AML) */
  buf[9] = 0U; /* Checksum filled at end */
  agx_memcpy (buf + 10, "APPLE ", 6U);
  agx_memcpy (buf + 16, oem_tid, 8U);
  agx_put_le32 (buf + 24, cfg->chip_id);
  buf[28] = 'A';
  buf[29] = 'S';
  buf[30] = 'I';
  buf[31] = 'A';
  agx_put_le32 (buf + 32, 1U);

  off = 36U;

  /* Scope (\_SB_) */
  buf[off++] = 0x10U; /* ScopeOp */
  off       += aml_emit_pkglen (buf + off, scope_payload);
  buf[off++] = '\\';
  buf[off++] = '_';
  buf[off++] = 'S';
  buf[off++] = 'B';
  buf[off++] = '_';

  /* Device (AGX0) */
  buf[off++] = 0x5BU; /* ExtOpPrefix */
  buf[off++] = 0x82U; /* DeviceOp */
  off       += aml_emit_pkglen (buf + off, dev_payload);
  buf[off++] = 'A';
  buf[off++] = 'G';
  buf[off++] = 'X';
  buf[off++] = '0';

  /* Name (_HID, "APG28132"/"APG26040"/"APG26041"), Name (_UID, 0), Name (_CCA, 1) */
  agx_memcpy (buf + off, hid_uid_cca, sizeof (hid_uid_cca));
  off += sizeof (hid_uid_cca);

  /* Name (_CRS, ResourceTemplate () { ... }) */
  buf[off++] = 0x08U; /* NameOp */
  buf[off++] = '_';
  buf[off++] = 'C';
  buf[off++] = 'R';
  buf[off++] = 'S';
  buf[off++] = 0x11U; /* BufferOp */
  off       += aml_emit_pkglen (buf + off, crs_buf_payload);
  if (res_len <= 0xFFU) {
    buf[off++] = 0x0AU; /* BytePrefix */
    buf[off++] = (uint8_t)res_len;
  } else {
    buf[off++] = 0x0BU; /* WordPrefix */
    agx_put_le16 (buf + off, (uint16_t)res_len);
    off += 2U;
  }

  for (i = 0U; i < mem_count; i++) {
    aml_emit_qword_memory (buf + off, ranges[i].base, ranges[i].length, flags[i]);
    off += 46U;
  }

  /* IRQ [0]: GFX-ASC SPI (Level, ActiveHigh, Exclusive) */
  aml_emit_ext_interrupt (buf + off, cfg->gfx_asc_gsiv);
  off += 9U;

  /* EndTag */
  buf[off++] = 0x79U;
  buf[off++] = 0x00U;

  /* Method (_STA, 0, NotSerialized) { Return (0x0F) } */
  agx_memcpy (buf + off, kStaMethod, sizeof (kStaMethod));
  off += sizeof (kStaMethod);

  if (off != table_len) {
    return ASI_AGX_WDDM_ERR_ARG;
  }

  /* Seal ACPI SDT checksum byte [9] */
  buf[9] = (uint8_t)(0U - agx_acpi_sum (buf, table_len));
  return (int64_t)table_len;
}
