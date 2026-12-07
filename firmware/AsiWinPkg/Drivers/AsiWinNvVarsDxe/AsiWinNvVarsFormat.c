/** @file
  AsiWinNvVarsFormat.c: Freestanding C11 implementation of ESP file-backed
  UEFI NVRAM serialization, CRC-32 integrity validation, canonical sorting,
  unchanged-skip comparison, and variable filtering.

  Zero heap allocations, zero libc calls, zero unaligned typed pointer reads.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "AsiWinNvVarsFormat.h"

static const uint8_t  kNvVarsMagic[ASI_NVVARS_MAGIC_SIZE] = {
  'A', 'S', 'I', 'N', 'V', '0', '1', '\0'
};

/* EFI_GLOBAL_VARIABLE = {8BE4DF61-93CA-11D2-AA0D-00E098032B8C} (LE wire bytes). */
static const uint8_t  kEfiGlobalVariableGuidBytes[16] = {
  0x61u, 0xDFu, 0xE4u, 0x8Bu,
  0xCAu, 0x93u,
  0xD2u, 0x11u,
  0xAAu, 0x0Du, 0x00u, 0xE0u, 0x98u, 0x03u, 0x2Bu, 0x8Cu
};

/* Ephemeral / hardware-generated / read-only EFI_GLOBAL_VARIABLE names to skip. */
static const char *const  kExcludedGlobalAsciiNames[] = {
  "ConIn",
  "ConOut",
  "ErrOut",
  "ConInDev",
  "ConOutDev",
  "ErrOutDev",
  "LangCodes",
  "PlatformLangCodes",
  "OsIndicationsSupported",
  "BootOptionSupport",
  "BootCurrent",
  "HwErrRecSupport",
  "SetupMode",
  "SecureBoot",
  "SignatureSupport",
  "VendorKeys",
  "PKDefault",
  "KEKDefault",
  "dbDefault",
  "dbxDefault",
  "dbtDefault"
};

/* IEEE 802.3 reflected CRC-32 nibble table (poly 0xEDB88320, 64 bytes ROM). */
static const uint32_t  kCrc32NibbleTable[16] = {
  0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
  0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
  0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
  0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
};

static uint16_t
nv_read_le16 (
  const uint8_t  *p
  )
{
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
nv_read_le32 (
  const uint8_t  *p
  )
{
  return ((uint32_t)p[0]) |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void
nv_write_le16 (
  uint8_t   *p,
  uint16_t  v
  )
{
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void
nv_write_le32 (
  uint8_t   *p,
  uint32_t  v
  )
{
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void
nv_copy_bytes (
  uint8_t        *dst,
  const uint8_t  *src,
  size_t         len
  )
{
  size_t  i;

  for (i = 0; i < len; i++) {
    dst[i] = src[i];
  }
}

static int
nv_cmp_bytes (
  const uint8_t  *a,
  const uint8_t  *b,
  size_t         len
  )
{
  size_t  i;

  for (i = 0; i < len; i++) {
    if (a[i] != b[i]) {
      return (a[i] < b[i]) ? -1 : 1;
    }
  }

  return 0;
}

static bool
nv_name_equals_ascii (
  const uint16_t  *name,
  uint32_t        name_bytes,
  const char      *ascii
  )
{
  uint32_t  chars;
  uint32_t  i;

  chars = name_bytes / 2u;
  if (chars == 0u) {
    return false;
  }

  for (i = 0u; i < chars - 1u; i++) {
    if (ascii[i] == '\0') {
      return false;
    }

    if (name[i] != (uint16_t)(uint8_t)ascii[i]) {
      return false;
    }
  }

  return (ascii[chars - 1u] == '\0') && (name[chars - 1u] == 0u);
}

static bool
nv_is_valid_name_raw (
  const uint8_t  *raw_name,
  uint32_t       name_bytes
  )
{
  uint32_t  chars;
  uint32_t  i;

  if ((raw_name == NULL) ||
      (name_bytes < 4u) ||
      (name_bytes > ASI_NVVARS_MAX_NAME_BYTES) ||
      ((name_bytes & 1u) != 0u))
  {
    return false;
  }

  chars = name_bytes / 2u;
  if (nv_read_le16 (raw_name + (size_t)(chars - 1u) * 2u) != 0u) {
    return false;
  }

  for (i = 0u; i < chars - 1u; i++) {
    if (nv_read_le16 (raw_name + (size_t)i * 2u) == 0u) {
      return false;
    }
  }

  return true;
}

static int
nv_compare_records (
  const asi_nvvars_record_t  *a,
  const asi_nvvars_record_t  *b
  )
{
  int       gcmp;
  uint32_t  a_chars;
  uint32_t  b_chars;
  uint32_t  min_chars;
  uint32_t  i;

  gcmp = nv_cmp_bytes (a->vendor_guid.bytes, b->vendor_guid.bytes, 16u);
  if (gcmp != 0) {
    return gcmp;
  }

  a_chars   = a->name_bytes / 2u;
  b_chars   = b->name_bytes / 2u;
  min_chars = (a_chars < b_chars) ? a_chars : b_chars;
  for (i = 0u; i < min_chars; i++) {
    if (a->name[i] != b->name[i]) {
      return (a->name[i] < b->name[i]) ? -1 : 1;
    }
  }

  if (a_chars != b_chars) {
    return (a_chars < b_chars) ? -1 : 1;
  }

  return 0;
}

static void
nv_sift_down (
  asi_nvvars_record_t  *arr,
  size_t               start,
  size_t               end
  )
{
  size_t  root;

  root = start;
  while ((root * 2u + 1u) <= end) {
    size_t  child;
    size_t  swap_idx;

    child    = root * 2u + 1u;
    swap_idx = root;

    if (nv_compare_records (&arr[swap_idx], &arr[child]) < 0) {
      swap_idx = child;
    }

    if ((child + 1u <= end) && (nv_compare_records (&arr[swap_idx], &arr[child + 1u]) < 0)) {
      swap_idx = child + 1u;
    }

    if (swap_idx == root) {
      return;
    }

    {
      asi_nvvars_record_t  tmp;

      tmp           = arr[root];
      arr[root]     = arr[swap_idx];
      arr[swap_idx] = tmp;
    }

    root = swap_idx;
  }
}

static void
nv_heapsort_records (
  asi_nvvars_record_t  *arr,
  size_t               count
  )
{
  size_t  start;
  size_t  end;

  if (count < 2u) {
    return;
  }

  start = (count - 2u) / 2u;
  for (;;) {
    nv_sift_down (arr, start, count - 1u);
    if (start == 0u) {
      break;
    }

    start--;
  }

  end = count - 1u;
  while (end > 0u) {
    asi_nvvars_record_t  tmp;

    tmp      = arr[end];
    arr[end] = arr[0];
    arr[0]   = tmp;
    end--;
    nv_sift_down (arr, 0u, end);
  }
}

uint32_t
asi_nvvars_crc32 (
  const uint8_t  *data,
  size_t         len
  )
{
  uint32_t  crc;
  size_t    i;

  crc = 0xFFFFFFFFu;
  if (data == NULL) {
    return 0u;
  }

  for (i = 0u; i < len; i++) {
    uint8_t  b;

    b   = data[i];
    crc = (crc >> 4) ^ kCrc32NibbleTable[(crc ^ (uint32_t)(b & 0x0Fu)) & 0x0Fu];
    crc = (crc >> 4) ^ kCrc32NibbleTable[(crc ^ (uint32_t)(b >> 4)) & 0x0Fu];
  }

  return crc ^ 0xFFFFFFFFu;
}

bool
asi_nvvars_is_valid_name (
  const uint16_t  *name,
  uint32_t        name_bytes
  )
{
  uint32_t  chars;
  uint32_t  i;

  if ((name == NULL) ||
      (name_bytes < 4u) ||
      (name_bytes > ASI_NVVARS_MAX_NAME_BYTES) ||
      ((name_bytes & 1u) != 0u))
  {
    return false;
  }

  chars = name_bytes / 2u;
  if (name[chars - 1u] != 0u) {
    return false;
  }

  for (i = 0u; i < chars - 1u; i++) {
    if (name[i] == 0u) {
      return false;
    }
  }

  return true;
}

bool
asi_nvvars_should_persist (
  const uint16_t           *name,
  uint32_t                 name_bytes,
  const asi_nvvars_guid_t  *vendor_guid,
  uint32_t                 attributes,
  uint32_t                 data_size
  )
{
  size_t  idx;

  if ((vendor_guid == NULL) || !asi_nvvars_is_valid_name (name, name_bytes)) {
    return false;
  }

  /* Must be non-volatile and accessible during boot services. */
  if ((attributes & ASI_EFI_VAR_NON_VOLATILE) == 0u) {
    return false;
  }

  if ((attributes & ASI_EFI_VAR_BOOTSERVICE_ACCESS) == 0u) {
    return false;
  }

  if ((attributes & ASI_EFI_VAR_APPEND_WRITE) != 0u) {
    return false;
  }

  /* Reject empty or oversize (>64 KiB) payloads. */
  if ((data_size == 0u) || (data_size > ASI_NVVARS_MAX_VAR_DATA_SIZE)) {
    return false;
  }

  /* Skip ephemeral console handles and firmware/read-only EFI_GLOBAL_VARIABLE entries. */
  if (nv_cmp_bytes (vendor_guid->bytes, kEfiGlobalVariableGuidBytes, 16u) == 0) {
    size_t  n_excl;

    n_excl = sizeof (kExcludedGlobalAsciiNames) / sizeof (kExcludedGlobalAsciiNames[0]);
    for (idx = 0u; idx < n_excl; idx++) {
      if (nv_name_equals_ascii (name, name_bytes, kExcludedGlobalAsciiNames[idx])) {
        return false;
      }
    }
  }

  return true;
}

asi_nvvars_status_t
asi_nvvars_serialize (
  asi_nvvars_record_t  *records,
  size_t               record_count,
  uint8_t              *out_buf,
  size_t               out_cap,
  size_t               *out_len,
  uint32_t             *out_crc32
  )
{
  size_t    effective_cap;
  size_t    kept;
  size_t    unique_count;
  size_t    i;
  size_t    offset;
  uint32_t  payload_size;
  uint32_t  crc;

  if ((out_buf == NULL) || (out_len == NULL)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if ((record_count > 0u) && (records == NULL)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  effective_cap = out_cap;
  if (effective_cap > ASI_NVVARS_MAX_STORE_SIZE) {
    effective_cap = ASI_NVVARS_MAX_STORE_SIZE;
  }

  if (effective_cap < ASI_NVVARS_HEADER_SIZE) {
    return ASI_NVVARS_ERR_TOO_LARGE;
  }

  /* Filter records in-place to persistable entries only. */
  kept = 0u;
  for (i = 0u; i < record_count; i++) {
    if ((records[i].data == NULL) ||
        !asi_nvvars_should_persist (
           records[i].name,
           records[i].name_bytes,
           &records[i].vendor_guid,
           records[i].attributes,
           records[i].data_size
           ))
    {
      continue;
    }

    if (kept != i) {
      records[kept] = records[i];
    }

    kept++;
  }

  if (kept > ASI_NVVARS_MAX_RECORDS) {
    return ASI_NVVARS_ERR_TOO_MANY_RECORDS;
  }

  /* Canonical ordering by (VendorGuid, Name) for deterministic byte layout. */
  nv_heapsort_records (records, kept);

  /* Deduplicate identical (VendorGuid, Name) keys deterministically (keep last). */
  unique_count = 0u;
  for (i = 0u; i < kept; i++) {
    if ((unique_count > 0u) && (nv_compare_records (&records[unique_count - 1u], &records[i]) == 0)) {
      records[unique_count - 1u] = records[i];
    } else {
      if (unique_count != i) {
        records[unique_count] = records[i];
      }

      unique_count++;
    }
  }

  /* Emit payload starting immediately after the 24-byte header. */
  offset = ASI_NVVARS_HEADER_SIZE;
  for (i = 0u; i < unique_count; i++) {
    size_t    rec_total;
    uint32_t  c;
    uint32_t  chars;

    rec_total = (size_t)ASI_NVVARS_RECORD_HEADER_SIZE +
                (size_t)records[i].name_bytes +
                (size_t)records[i].data_size;
    if ((rec_total > effective_cap) || (offset > effective_cap - rec_total)) {
      return ASI_NVVARS_ERR_TOO_LARGE;
    }

    nv_copy_bytes (out_buf + offset, records[i].vendor_guid.bytes, 16u);
    nv_write_le32 (out_buf + offset + 16u, records[i].attributes);
    nv_write_le32 (out_buf + offset + 20u, records[i].name_bytes);
    nv_write_le32 (out_buf + offset + 24u, records[i].data_size);
    offset += ASI_NVVARS_RECORD_HEADER_SIZE;

    chars = records[i].name_bytes / 2u;
    for (c = 0u; c < chars; c++) {
      nv_write_le16 (out_buf + offset + (size_t)c * 2u, records[i].name[c]);
    }

    offset += records[i].name_bytes;

    nv_copy_bytes (out_buf + offset, records[i].data, records[i].data_size);
    offset += records[i].data_size;
  }

  payload_size = (uint32_t)(offset - ASI_NVVARS_HEADER_SIZE);
  crc          = asi_nvvars_crc32 (out_buf + ASI_NVVARS_HEADER_SIZE, payload_size);

  /* Emit 24-byte file header. */
  nv_copy_bytes (out_buf, kNvVarsMagic, ASI_NVVARS_MAGIC_SIZE);
  nv_write_le32 (out_buf + 8u, ASI_NVVARS_VERSION);
  nv_write_le32 (out_buf + 12u, (uint32_t)unique_count);
  nv_write_le32 (out_buf + 16u, payload_size);
  nv_write_le32 (out_buf + 20u, crc);

  *out_len = offset;
  if (out_crc32 != NULL) {
    *out_crc32 = crc;
  }

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_validate (
  const uint8_t             *buf,
  size_t                    buf_len,
  asi_nvvars_header_info_t  *out_hdr
  )
{
  uint32_t  version;
  uint32_t  record_count;
  uint32_t  payload_size;
  uint32_t  stored_crc;
  uint32_t  computed_crc;
  size_t    offset;
  uint32_t  i;

  if (buf == NULL) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if (buf_len < ASI_NVVARS_HEADER_SIZE) {
    return ASI_NVVARS_ERR_TRUNCATED;
  }

  if (buf_len > ASI_NVVARS_MAX_STORE_SIZE) {
    return ASI_NVVARS_ERR_TOO_LARGE;
  }

  if (nv_cmp_bytes (buf, kNvVarsMagic, ASI_NVVARS_MAGIC_SIZE) != 0) {
    return ASI_NVVARS_ERR_BAD_MAGIC;
  }

  version      = nv_read_le32 (buf + 8u);
  record_count = nv_read_le32 (buf + 12u);
  payload_size = nv_read_le32 (buf + 16u);
  stored_crc   = nv_read_le32 (buf + 20u);

  if (version != ASI_NVVARS_VERSION) {
    return ASI_NVVARS_ERR_BAD_VERSION;
  }

  if (record_count > ASI_NVVARS_MAX_RECORDS) {
    return ASI_NVVARS_ERR_TOO_MANY_RECORDS;
  }

  if ((size_t)payload_size != (buf_len - ASI_NVVARS_HEADER_SIZE)) {
    return ASI_NVVARS_ERR_TRUNCATED;
  }

  computed_crc = asi_nvvars_crc32 (buf + ASI_NVVARS_HEADER_SIZE, payload_size);
  if (computed_crc != stored_crc) {
    return ASI_NVVARS_ERR_BAD_CRC;
  }

  /* Structural pass over all records to guarantee exact framing before replay. */
  offset = ASI_NVVARS_HEADER_SIZE;
  for (i = 0u; i < record_count; i++) {
    uint32_t  attributes;
    uint32_t  name_bytes;
    uint32_t  data_size;
    size_t    remaining;
    size_t    body_bytes;

    remaining = buf_len - offset;
    if (remaining < ASI_NVVARS_RECORD_HEADER_SIZE) {
      return ASI_NVVARS_ERR_TRUNCATED;
    }

    attributes = nv_read_le32 (buf + offset + 16u);
    name_bytes = nv_read_le32 (buf + offset + 20u);
    data_size  = nv_read_le32 (buf + offset + 24u);
    offset    += ASI_NVVARS_RECORD_HEADER_SIZE;
    remaining -= ASI_NVVARS_RECORD_HEADER_SIZE;

    if ((name_bytes < 4u) ||
        (name_bytes > ASI_NVVARS_MAX_NAME_BYTES) ||
        ((name_bytes & 1u) != 0u))
    {
      return ASI_NVVARS_ERR_BAD_RECORD;
    }

    if ((data_size == 0u) || (data_size > ASI_NVVARS_MAX_VAR_DATA_SIZE)) {
      return ASI_NVVARS_ERR_BAD_RECORD;
    }

    if ((attributes & ASI_EFI_VAR_NON_VOLATILE) == 0u) {
      return ASI_NVVARS_ERR_BAD_RECORD;
    }

    body_bytes = (size_t)name_bytes + (size_t)data_size;
    if (body_bytes > remaining) {
      return ASI_NVVARS_ERR_TRUNCATED;
    }

    if (!nv_is_valid_name_raw (buf + offset, name_bytes)) {
      return ASI_NVVARS_ERR_BAD_RECORD;
    }

    offset += body_bytes;
  }

  if (offset != buf_len) {
    return ASI_NVVARS_ERR_TRUNCATED;
  }

  if (out_hdr != NULL) {
    out_hdr->version       = version;
    out_hdr->record_count  = record_count;
    out_hdr->payload_size  = payload_size;
    out_hdr->payload_crc32 = stored_crc;
  }

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_deserialize (
  const uint8_t        *buf,
  size_t               buf_len,
  asi_nvvars_visit_fn  visitor,
  void                 *ctx,
  uint32_t             *out_replayed_count
  )
{
  asi_nvvars_header_info_t  hdr;
  asi_nvvars_status_t       st;
  size_t                    offset;
  uint32_t                  i;
  uint32_t                  replayed;
  uint16_t                  aligned_name[ASI_NVVARS_MAX_NAME_BYTES / 2u];

  if (out_replayed_count != NULL) {
    *out_replayed_count = 0u;
  }

  if (visitor == NULL) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  /* Pass 1: Strict all-or-nothing integrity + framing validation. */
  st = asi_nvvars_validate (buf, buf_len, &hdr);
  if (st != ASI_NVVARS_OK) {
    return st;
  }

  /* Pass 2: Replay persistable records with aligned UTF-16LE name buffers. */
  offset   = ASI_NVVARS_HEADER_SIZE;
  replayed = 0u;
  for (i = 0u; i < hdr.record_count; i++) {
    asi_nvvars_record_t  rec;
    uint32_t             c;
    uint32_t             chars;

    nv_copy_bytes (rec.vendor_guid.bytes, buf + offset, 16u);
    rec.attributes = nv_read_le32 (buf + offset + 16u);
    rec.name_bytes = nv_read_le32 (buf + offset + 20u);
    rec.data_size  = nv_read_le32 (buf + offset + 24u);
    offset        += ASI_NVVARS_RECORD_HEADER_SIZE;

    chars = rec.name_bytes / 2u;
    for (c = 0u; c < chars; c++) {
      aligned_name[c] = nv_read_le16 (buf + offset + (size_t)c * 2u);
    }

    rec.name = aligned_name;
    offset  += rec.name_bytes;

    rec.data = buf + offset;
    offset  += rec.data_size;

    if (!asi_nvvars_should_persist (
           rec.name,
           rec.name_bytes,
           &rec.vendor_guid,
           rec.attributes,
           rec.data_size
           ))
    {
      continue;
    }

    if (!visitor (&rec, ctx)) {
      if (out_replayed_count != NULL) {
        *out_replayed_count = replayed;
      }

      return ASI_NVVARS_ERR_CALLBACK_STOP;
    }

    replayed++;
  }

  if (out_replayed_count != NULL) {
    *out_replayed_count = replayed;
  }

  return ASI_NVVARS_OK;
}

bool
asi_nvvars_buffers_equal (
  const uint8_t  *a,
  size_t         a_len,
  uint32_t       a_crc,
  const uint8_t  *b,
  size_t         b_len,
  uint32_t       b_crc
  )
{
  if ((a == NULL) || (b == NULL)) {
    return false;
  }

  if ((a_len != b_len) || (a_crc != b_crc)) {
    return false;
  }

  return nv_cmp_bytes (a, b, a_len) == 0;
}
