/** @file
  AsiWinNvVarsFormat.c: Freestanding C11 implementation of ESP/EL2-backed
  UEFI NVRAM serialization (ASINV02 + backward-compatible ASINV01 decode),
  authenticated variable metadata (TimeStamp, MonotonicCount, PubKeyIndex),
  EndOfDxe lock enforcement, CRC-32 integrity validation, canonical sorting,
  unchanged-skip comparison, and runtime shadow store + EL2 mailbox bridge.

  Zero heap allocations, zero libc calls, zero unaligned typed pointer reads.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "AsiWinNvVarsFormat.h"

static const uint8_t  kNvVarsMagicV1[ASI_NVVARS_MAGIC_SIZE] = {
  'A', 'S', 'I', 'N', 'V', '0', '1', '\0'
};

static const uint8_t  kNvVarsMagicV2[ASI_NVVARS_MAGIC_SIZE] = {
  'A', 'S', 'I', 'N', 'V', '0', '2', '\0'
};

static const uint8_t  kMboxMagic[ASI_NVVARS_MBOX_MAGIC_SIZE] = {
  'A', 'S', 'I', 'M', 'B', 'X', '1', '\0'
};

/* EFI_GLOBAL_VARIABLE = {8BE4DF61-93CA-11D2-AA0D-00E098032B8C} (LE wire bytes). */
static const uint8_t  kEfiGlobalVariableGuidBytes[16] = {
  0x61u, 0xDFu, 0xE4u, 0x8Bu,
  0xCAu, 0x93u,
  0xD2u, 0x11u,
  0xAAu, 0x0Du, 0x00u, 0xE0u, 0x98u, 0x03u, 0x2Bu, 0x8Cu
};

/* EFI_IMAGE_SECURITY_DATABASE_GUID = {D719B2CB-3D3A-4596-A3BC-DAD00E67656F} (LE wire bytes). */
static const uint8_t  kEfiImageSecurityDbGuidBytes[16] = {
  0xCBu, 0xB2u, 0x19u, 0xD7u,
  0x3Au, 0x3Du,
  0x96u, 0x45u,
  0xA3u, 0xBCu, 0xDAu, 0xD0u, 0x0Eu, 0x67u, 0x65u, 0x6Fu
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

static uint64_t
nv_read_le64 (
  const uint8_t  *p
  )
{
  return ((uint64_t)nv_read_le32 (p)) |
         ((uint64_t)nv_read_le32 (p + 4u) << 32);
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
nv_write_le64 (
  uint8_t   *p,
  uint64_t  v
  )
{
  nv_write_le32 (p, (uint32_t)(v & 0xFFFFFFFFu));
  nv_write_le32 (p + 4u, (uint32_t)(v >> 32));
}

static void
nv_zero_bytes (
  uint8_t  *dst,
  size_t   len
  )
{
  size_t  i;

  for (i = 0u; i < len; i++) {
    dst[i] = 0u;
  }
}

static void
nv_copy_bytes (
  uint8_t        *dst,
  const uint8_t  *src,
  size_t         len
  )
{
  size_t  i;

  for (i = 0u; i < len; i++) {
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

  for (i = 0u; i < len; i++) {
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

static bool
nv_auth_meta_equal (
  const asi_nvvars_auth_meta_t  *a,
  const asi_nvvars_auth_meta_t  *b
  )
{
  if ((a->monotonic_count != b->monotonic_count) ||
      (a->pub_key_index != b->pub_key_index) ||
      (a->flags != b->flags) ||
      (a->time_stamp.year != b->time_stamp.year) ||
      (a->time_stamp.month != b->time_stamp.month) ||
      (a->time_stamp.day != b->time_stamp.day) ||
      (a->time_stamp.hour != b->time_stamp.hour) ||
      (a->time_stamp.minute != b->time_stamp.minute) ||
      (a->time_stamp.second != b->time_stamp.second) ||
      (a->time_stamp.pad1 != b->time_stamp.pad1) ||
      (a->time_stamp.nanosecond != b->time_stamp.nanosecond) ||
      (a->time_stamp.time_zone != b->time_stamp.time_zone) ||
      (a->time_stamp.daylight != b->time_stamp.daylight) ||
      (a->time_stamp.pad2 != b->time_stamp.pad2))
  {
    return false;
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
asi_nvvars_is_auth_variable (
  const uint16_t           *name,
  uint32_t                 name_bytes,
  const asi_nvvars_guid_t  *vendor_guid,
  uint32_t                 attributes
  )
{
  if ((attributes & ASI_EFI_VAR_AUTH_WRITE_MASK) != 0u) {
    return true;
  }

  if ((vendor_guid == NULL) || !asi_nvvars_is_valid_name (name, name_bytes)) {
    return false;
  }

  if (nv_cmp_bytes (vendor_guid->bytes, kEfiGlobalVariableGuidBytes, 16u) == 0) {
    if (nv_name_equals_ascii (name, name_bytes, "PK") ||
        nv_name_equals_ascii (name, name_bytes, "KEK"))
    {
      return true;
    }
  }

  if (nv_cmp_bytes (vendor_guid->bytes, kEfiImageSecurityDbGuidBytes, 16u) == 0) {
    if (nv_name_equals_ascii (name, name_bytes, "db") ||
        nv_name_equals_ascii (name, name_bytes, "dbx") ||
        nv_name_equals_ascii (name, name_bytes, "dbt"))
    {
      return true;
    }
  }

  return false;
}

int
asi_nvvars_compare_efi_time (
  const asi_nvvars_efi_time_t  *a,
  const asi_nvvars_efi_time_t  *b
  )
{
  if ((a == NULL) || (b == NULL)) {
    if (a == b) {
      return 0;
    }

    return (a == NULL) ? -1 : 1;
  }

  if (a->year != b->year) {
    return (a->year < b->year) ? -1 : 1;
  }

  if (a->month != b->month) {
    return (a->month < b->month) ? -1 : 1;
  }

  if (a->day != b->day) {
    return (a->day < b->day) ? -1 : 1;
  }

  if (a->hour != b->hour) {
    return (a->hour < b->hour) ? -1 : 1;
  }

  if (a->minute != b->minute) {
    return (a->minute < b->minute) ? -1 : 1;
  }

  if (a->second != b->second) {
    return (a->second < b->second) ? -1 : 1;
  }

  if (a->nanosecond != b->nanosecond) {
    return (a->nanosecond < b->nanosecond) ? -1 : 1;
  }

  return 0;
}

void
asi_nvvars_decode_efi_time (
  const uint8_t          raw[ASI_NVVARS_EFI_TIME_SIZE],
  asi_nvvars_efi_time_t  *out_time
  )
{
  if ((raw == NULL) || (out_time == NULL)) {
    return;
  }

  out_time->year       = nv_read_le16 (raw + 0u);
  out_time->month      = raw[2];
  out_time->day        = raw[3];
  out_time->hour       = raw[4];
  out_time->minute     = raw[5];
  out_time->second     = raw[6];
  out_time->pad1       = raw[7];
  out_time->nanosecond = nv_read_le32 (raw + 8u);
  out_time->time_zone  = (int16_t)nv_read_le16 (raw + 12u);
  out_time->daylight   = raw[14];
  out_time->pad2       = raw[15];
}

void
asi_nvvars_encode_efi_time (
  const asi_nvvars_efi_time_t  *time_val,
  uint8_t                      out_raw[ASI_NVVARS_EFI_TIME_SIZE]
  )
{
  if ((time_val == NULL) || (out_raw == NULL)) {
    return;
  }

  nv_write_le16 (out_raw + 0u, time_val->year);
  out_raw[2] = time_val->month;
  out_raw[3] = time_val->day;
  out_raw[4] = time_val->hour;
  out_raw[5] = time_val->minute;
  out_raw[6] = time_val->second;
  out_raw[7] = time_val->pad1;
  nv_write_le32 (out_raw + 8u, time_val->nanosecond);
  nv_write_le16 (out_raw + 12u, (uint16_t)time_val->time_zone);
  out_raw[14] = time_val->daylight;
  out_raw[15] = time_val->pad2;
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

static asi_nvvars_status_t
nv_serialize_with_version (
  asi_nvvars_record_t  *records,
  size_t               record_count,
  uint32_t             version,
  uint8_t              *out_buf,
  size_t               out_cap,
  size_t               *out_len,
  uint32_t             *out_crc32
  )
{
  size_t         effective_cap;
  size_t         kept;
  size_t         unique_count;
  size_t         i;
  size_t         offset;
  size_t         rec_hdr_size;
  const uint8_t  *magic;
  uint32_t       payload_size;
  uint32_t       crc;

  if ((out_buf == NULL) || (out_len == NULL)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if ((record_count > 0u) && (records == NULL)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if (version == ASI_NVVARS_VERSION_V2) {
    magic        = kNvVarsMagicV2;
    rec_hdr_size = ASI_NVVARS_RECORD_HEADER_SIZE_V2;
  } else if (version == ASI_NVVARS_VERSION_V1) {
    magic        = kNvVarsMagicV1;
    rec_hdr_size = ASI_NVVARS_RECORD_HEADER_SIZE_V1;
  } else {
    return ASI_NVVARS_ERR_BAD_VERSION;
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

    rec_total = rec_hdr_size +
                (size_t)records[i].name_bytes +
                (size_t)records[i].data_size;
    if ((rec_total > effective_cap) || (offset > effective_cap - rec_total)) {
      return ASI_NVVARS_ERR_TOO_LARGE;
    }

    nv_copy_bytes (out_buf + offset, records[i].vendor_guid.bytes, 16u);
    nv_write_le32 (out_buf + offset + 16u, records[i].attributes);
    nv_write_le32 (out_buf + offset + 20u, records[i].name_bytes);
    nv_write_le32 (out_buf + offset + 24u, records[i].data_size);

    if (version == ASI_NVVARS_VERSION_V2) {
      nv_write_le64 (out_buf + offset + 28u, records[i].auth_meta.monotonic_count);
      asi_nvvars_encode_efi_time (&records[i].auth_meta.time_stamp, out_buf + offset + 36u);
      nv_write_le32 (out_buf + offset + 52u, records[i].auth_meta.pub_key_index);
      nv_write_le32 (out_buf + offset + 56u, records[i].auth_meta.flags);
    }

    offset += rec_hdr_size;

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
  nv_copy_bytes (out_buf, magic, ASI_NVVARS_MAGIC_SIZE);
  nv_write_le32 (out_buf + 8u, version);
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
asi_nvvars_serialize (
  asi_nvvars_record_t  *records,
  size_t               record_count,
  uint8_t              *out_buf,
  size_t               out_cap,
  size_t               *out_len,
  uint32_t             *out_crc32
  )
{
  return nv_serialize_with_version (
           records,
           record_count,
           ASI_NVVARS_VERSION_V2,
           out_buf,
           out_cap,
           out_len,
           out_crc32
           );
}

asi_nvvars_status_t
asi_nvvars_serialize_v1 (
  asi_nvvars_record_t  *records,
  size_t               record_count,
  uint8_t              *out_buf,
  size_t               out_cap,
  size_t               *out_len,
  uint32_t             *out_crc32
  )
{
  return nv_serialize_with_version (
           records,
           record_count,
           ASI_NVVARS_VERSION_V1,
           out_buf,
           out_cap,
           out_len,
           out_crc32
           );
}

asi_nvvars_status_t
asi_nvvars_validate (
  const uint8_t             *buf,
  size_t                    buf_len,
  asi_nvvars_header_info_t  *out_hdr
  )
{
  uint32_t  expected_version;
  size_t    rec_hdr_size;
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

  if (nv_cmp_bytes (buf, kNvVarsMagicV2, ASI_NVVARS_MAGIC_SIZE) == 0) {
    expected_version = ASI_NVVARS_VERSION_V2;
    rec_hdr_size     = ASI_NVVARS_RECORD_HEADER_SIZE_V2;
  } else if (nv_cmp_bytes (buf, kNvVarsMagicV1, ASI_NVVARS_MAGIC_SIZE) == 0) {
    expected_version = ASI_NVVARS_VERSION_V1;
    rec_hdr_size     = ASI_NVVARS_RECORD_HEADER_SIZE_V1;
  } else {
    return ASI_NVVARS_ERR_BAD_MAGIC;
  }

  version      = nv_read_le32 (buf + 8u);
  record_count = nv_read_le32 (buf + 12u);
  payload_size = nv_read_le32 (buf + 16u);
  stored_crc   = nv_read_le32 (buf + 20u);

  if (version != expected_version) {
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
    if (remaining < rec_hdr_size) {
      return ASI_NVVARS_ERR_TRUNCATED;
    }

    attributes = nv_read_le32 (buf + offset + 16u);
    name_bytes = nv_read_le32 (buf + offset + 20u);
    data_size  = nv_read_le32 (buf + offset + 24u);
    offset    += rec_hdr_size;
    remaining -= rec_hdr_size;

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
  size_t                    rec_hdr_size;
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

  rec_hdr_size = (hdr.version == ASI_NVVARS_VERSION_V2)
                   ? ASI_NVVARS_RECORD_HEADER_SIZE_V2
                   : ASI_NVVARS_RECORD_HEADER_SIZE_V1;

  /* Pass 2: Replay persistable records with aligned UTF-16LE name buffers. */
  offset   = ASI_NVVARS_HEADER_SIZE;
  replayed = 0u;
  for (i = 0u; i < hdr.record_count; i++) {
    asi_nvvars_record_t  rec;
    uint32_t             c;
    uint32_t             chars;

    nv_zero_bytes ((uint8_t *)&rec, sizeof (rec));
    nv_copy_bytes (rec.vendor_guid.bytes, buf + offset, 16u);
    rec.attributes = nv_read_le32 (buf + offset + 16u);
    rec.name_bytes = nv_read_le32 (buf + offset + 20u);
    rec.data_size  = nv_read_le32 (buf + offset + 24u);

    if (hdr.version == ASI_NVVARS_VERSION_V2) {
      rec.auth_meta.monotonic_count = nv_read_le64 (buf + offset + 28u);
      asi_nvvars_decode_efi_time (buf + offset + 36u, &rec.auth_meta.time_stamp);
      rec.auth_meta.pub_key_index   = nv_read_le32 (buf + offset + 52u);
      rec.auth_meta.flags           = nv_read_le32 (buf + offset + 56u);
    }

    offset += rec_hdr_size;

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

/* -------------------------------------------------------------------------- */
/* Post-ExitBootServices Runtime Shadow Store & EL2 Mailbox Implementation    */
/* -------------------------------------------------------------------------- */

static bool
nv_utf16_matches_raw (
  const uint8_t   *raw_name,
  uint32_t        raw_bytes,
  const uint16_t  *name,
  uint32_t        name_bytes
  )
{
  uint32_t  chars;
  uint32_t  i;

  if (raw_bytes != name_bytes) {
    return false;
  }

  chars = name_bytes / 2u;
  for (i = 0u; i < chars; i++) {
    if (nv_read_le16 (raw_name + (size_t)i * 2u) != name[i]) {
      return false;
    }
  }

  return true;
}

static void
nv_write_utf16_raw (
  uint8_t         *dst,
  const uint16_t  *name,
  uint32_t        name_bytes
  )
{
  uint32_t  chars;
  uint32_t  i;

  chars = name_bytes / 2u;
  for (i = 0u; i < chars; i++) {
    nv_write_le16 (dst + (size_t)i * 2u, name[i]);
  }
}

static int
nv_rt_find_entry (
  const asi_nvvars_rt_store_t  *store,
  const asi_nvvars_guid_t      *vendor_guid,
  const uint16_t               *name,
  uint32_t                     name_bytes
  )
{
  uint32_t  i;

  for (i = 0u; i < ASI_NVVARS_RT_MAX_ENTRIES; i++) {
    const asi_nvvars_rt_entry_t  *e;

    e = &store->entries[i];
    if (!e->in_use) {
      continue;
    }

    if ((nv_cmp_bytes (e->vendor_guid.bytes, vendor_guid->bytes, 16u) == 0) &&
        nv_utf16_matches_raw (store->arena + e->name_offset, e->name_bytes, name, name_bytes))
    {
      return (int)i;
    }
  }

  return -1;
}

static int
nv_rt_find_free_slot (
  const asi_nvvars_rt_store_t  *store
  )
{
  uint32_t  i;

  for (i = 0u; i < ASI_NVVARS_RT_MAX_ENTRIES; i++) {
    if (!store->entries[i].in_use) {
      return (int)i;
    }
  }

  return -1;
}

static int
nv_rt_find_tombstone (
  const asi_nvvars_rt_store_t  *store,
  const asi_nvvars_guid_t      *vendor_guid,
  const uint16_t               *name,
  uint32_t                     name_bytes
  )
{
  uint32_t  i;

  for (i = 0u; i < store->tombstone_count; i++) {
    const asi_nvvars_rt_tombstone_t  *t;

    t = &store->tombstones[i];
    if ((nv_cmp_bytes (t->vendor_guid.bytes, vendor_guid->bytes, 16u) == 0) &&
        nv_utf16_matches_raw (store->tomb_arena + t->name_offset, t->name_bytes, name, name_bytes))
    {
      return (int)i;
    }
  }

  return -1;
}

static void
nv_rt_remove_tombstone (
  asi_nvvars_rt_store_t    *store,
  const asi_nvvars_guid_t  *vendor_guid,
  const uint16_t           *name,
  uint32_t                 name_bytes
  )
{
  int       idx;
  uint32_t  i;

  idx = nv_rt_find_tombstone (store, vendor_guid, name, name_bytes);
  if (idx < 0) {
    return;
  }

  for (i = (uint32_t)idx; i + 1u < store->tombstone_count; i++) {
    store->tombstones[i] = store->tombstones[i + 1u];
  }

  store->tombstone_count--;
  if (store->tombstone_count == 0u) {
    store->tomb_arena_used = 0u;
  }
}

static bool
nv_rt_compact_tomb_arena (
  asi_nvvars_rt_store_t  *store,
  uint8_t                *work_buf,
  size_t                 work_cap
  )
{
  uint32_t  new_used;
  uint32_t  i;

  if ((work_buf == NULL) || (work_cap < ASI_NVVARS_RT_TOMB_ARENA_SIZE)) {
    return false;
  }

  new_used = 0u;
  for (i = 0u; i < store->tombstone_count; i++) {
    asi_nvvars_rt_tombstone_t  *t;
    uint32_t                   aligned_off;

    t           = &store->tombstones[i];
    aligned_off = (new_used + 1u) & ~1u;
    if ((t->name_bytes > ASI_NVVARS_RT_TOMB_ARENA_SIZE) ||
        (aligned_off > ASI_NVVARS_RT_TOMB_ARENA_SIZE - t->name_bytes))
    {
      return false;
    }

    nv_copy_bytes (work_buf + aligned_off, store->tomb_arena + t->name_offset, t->name_bytes);
    t->name_offset = aligned_off;
    new_used       = aligned_off + t->name_bytes;
  }

  nv_copy_bytes (store->tomb_arena, work_buf, new_used);
  store->tomb_arena_used = new_used;
  return true;
}

static void
nv_rt_add_tombstone (
  asi_nvvars_rt_store_t    *store,
  const asi_nvvars_guid_t  *vendor_guid,
  const uint16_t           *name,
  uint32_t                 name_bytes,
  uint64_t                 deleted_seq,
  uint8_t                  *work_buf,
  size_t                   work_cap
  )
{
  int       existing;
  uint32_t  aligned_off;

  existing = nv_rt_find_tombstone (store, vendor_guid, name, name_bytes);
  if (existing >= 0) {
    store->tombstones[existing].deleted_seq = deleted_seq;
    return;
  }

  /* Evict oldest tombstone if table is full (FIFO ring policy). */
  if (store->tombstone_count >= ASI_NVVARS_RT_MAX_TOMBSTONES) {
    uint32_t  i;

    for (i = 0u; i + 1u < store->tombstone_count; i++) {
      store->tombstones[i] = store->tombstones[i + 1u];
    }

    store->tombstone_count--;
  }

  aligned_off = (store->tomb_arena_used + 1u) & ~1u;
  if ((name_bytes > ASI_NVVARS_RT_TOMB_ARENA_SIZE) ||
      (aligned_off > ASI_NVVARS_RT_TOMB_ARENA_SIZE - name_bytes))
  {
    /* Compact fragmented tomb_arena; if still full, evict oldest entries. */
    (void)nv_rt_compact_tomb_arena (store, work_buf, work_cap);
    aligned_off = (store->tomb_arena_used + 1u) & ~1u;

    while (((name_bytes > ASI_NVVARS_RT_TOMB_ARENA_SIZE) ||
            (aligned_off > ASI_NVVARS_RT_TOMB_ARENA_SIZE - name_bytes)) &&
           (store->tombstone_count > 0u))
    {
      uint32_t  i;

      for (i = 0u; i + 1u < store->tombstone_count; i++) {
        store->tombstones[i] = store->tombstones[i + 1u];
      }

      store->tombstone_count--;
      if (!nv_rt_compact_tomb_arena (store, work_buf, work_cap)) {
        store->tombstone_count = 0u;
        store->tomb_arena_used = 0u;
      }

      aligned_off = (store->tomb_arena_used + 1u) & ~1u;
    }

    if ((name_bytes > ASI_NVVARS_RT_TOMB_ARENA_SIZE) ||
        (aligned_off > ASI_NVVARS_RT_TOMB_ARENA_SIZE - name_bytes))
    {
      return;
    }
  }

  nv_write_utf16_raw (store->tomb_arena + aligned_off, name, name_bytes);
  store->tombstones[store->tombstone_count].vendor_guid = *vendor_guid;
  store->tombstones[store->tombstone_count].deleted_seq = deleted_seq;
  store->tombstones[store->tombstone_count].name_offset = aligned_off;
  store->tombstones[store->tombstone_count].name_bytes  = name_bytes;
  store->tombstone_count++;
  store->tomb_arena_used = aligned_off + name_bytes;
}

static bool
nv_rt_compact_arena (
  asi_nvvars_rt_store_t  *store,
  uint8_t                *work_buf,
  size_t                 work_cap
  )
{
  uint32_t  new_used;
  uint32_t  i;

  if ((work_buf == NULL) || (work_cap < ASI_NVVARS_RT_ARENA_SIZE)) {
    return false;
  }

  new_used = 0u;
  for (i = 0u; i < ASI_NVVARS_RT_MAX_ENTRIES; i++) {
    asi_nvvars_rt_entry_t  *e;
    uint32_t               aligned_name;
    uint32_t               data_off;
    size_t                 needed;

    e = &store->entries[i];
    if (!e->in_use) {
      continue;
    }

    aligned_name = (new_used + 1u) & ~1u;
    needed       = (size_t)e->name_bytes + (size_t)e->data_size;
    if ((needed > ASI_NVVARS_RT_ARENA_SIZE) ||
        ((size_t)aligned_name > (size_t)ASI_NVVARS_RT_ARENA_SIZE - needed))
    {
      return false;
    }

    data_off = aligned_name + e->name_bytes;
    nv_copy_bytes (work_buf + aligned_name, store->arena + e->name_offset, e->name_bytes);
    nv_copy_bytes (work_buf + data_off, store->arena + e->data_offset, e->data_size);
    e->name_offset = aligned_name;
    e->data_offset = data_off;
    new_used       = data_off + e->data_size;
  }

  nv_copy_bytes (store->arena, work_buf, new_used);
  store->arena_used = new_used;
  return true;
}

static bool
nv_rt_fits_store_cap (
  const asi_nvvars_rt_store_t  *store,
  int                          replace_idx,
  uint32_t                     add_name_bytes,
  uint32_t                     add_data_size
  )
{
  size_t    total;
  size_t    rec_sz;
  uint32_t  i;

  total = ASI_NVVARS_HEADER_SIZE;
  for (i = 0u; i < ASI_NVVARS_RT_MAX_ENTRIES; i++) {
    const asi_nvvars_rt_entry_t  *e;

    e = &store->entries[i];
    if (!e->in_use || ((int)i == replace_idx)) {
      continue;
    }

    rec_sz = (size_t)ASI_NVVARS_RECORD_HEADER_SIZE_V2 +
             (size_t)e->name_bytes +
             (size_t)e->data_size;
    if ((rec_sz > ASI_NVVARS_MAX_STORE_SIZE) ||
        (total > ASI_NVVARS_MAX_STORE_SIZE - rec_sz))
    {
      return false;
    }

    total += rec_sz;
  }

  if (add_data_size > 0u) {
    rec_sz = (size_t)ASI_NVVARS_RECORD_HEADER_SIZE_V2 +
             (size_t)add_name_bytes +
             (size_t)add_data_size;
    if ((rec_sz > ASI_NVVARS_MAX_STORE_SIZE) ||
        (total > ASI_NVVARS_MAX_STORE_SIZE - rec_sz))
    {
      return false;
    }

    total += rec_sz;
  }

  return total <= ASI_NVVARS_MAX_STORE_SIZE;
}

void
asi_nvvars_rt_store_init (
  asi_nvvars_rt_store_t  *store
  )
{
  if (store == NULL) {
    return;
  }

  nv_zero_bytes ((uint8_t *)store, sizeof (*store));
}

void
asi_nvvars_rt_store_lock_end_of_dxe (
  asi_nvvars_rt_store_t  *store
  )
{
  if (store == NULL) {
    return;
  }

  store->end_of_dxe_locked = 1u;
}

bool
asi_nvvars_rt_store_is_end_of_dxe_locked (
  const asi_nvvars_rt_store_t  *store
  )
{
  if (store == NULL) {
    return false;
  }

  return (store->end_of_dxe_locked != 0u);
}

typedef struct {
  asi_nvvars_rt_store_t  *store;
  asi_nvvars_status_t    err;
} nv_rt_load_ctx_t;

static bool
nv_rt_load_visitor (
  const asi_nvvars_record_t  *rec,
  void                       *ctx
  )
{
  nv_rt_load_ctx_t       *lctx;
  asi_nvvars_rt_store_t  *store;
  uint32_t               slot;
  uint32_t               aligned_name;
  uint32_t               data_off;
  size_t                 needed;

  lctx  = (nv_rt_load_ctx_t *)ctx;
  store = lctx->store;

  if (store->entry_count >= ASI_NVVARS_RT_MAX_ENTRIES) {
    lctx->err = ASI_NVVARS_ERR_TOO_MANY_RECORDS;
    return false;
  }

  aligned_name = (store->arena_used + 1u) & ~1u;
  needed       = (size_t)rec->name_bytes + (size_t)rec->data_size;
  if ((needed > ASI_NVVARS_RT_ARENA_SIZE) ||
      ((size_t)aligned_name > (size_t)ASI_NVVARS_RT_ARENA_SIZE - needed))
  {
    lctx->err = ASI_NVVARS_ERR_TOO_LARGE;
    return false;
  }

  data_off = aligned_name + rec->name_bytes;
  nv_write_utf16_raw (store->arena + aligned_name, rec->name, rec->name_bytes);
  nv_copy_bytes (store->arena + data_off, rec->data, rec->data_size);

  slot                             = store->entry_count;
  store->entries[slot].vendor_guid = rec->vendor_guid;
  store->entries[slot].attributes  = rec->attributes;
  store->entries[slot].name_offset = aligned_name;
  store->entries[slot].name_bytes  = rec->name_bytes;
  store->entries[slot].data_offset = data_off;
  store->entries[slot].data_size   = rec->data_size;
  store->entries[slot].auth_meta   = rec->auth_meta;
  store->entries[slot].in_use      = 1u;
  store->entry_count++;
  store->arena_used = data_off + rec->data_size;

  return true;
}

asi_nvvars_status_t
asi_nvvars_rt_store_load_blob (
  asi_nvvars_rt_store_t  *store,
  const uint8_t          *blob,
  size_t                 blob_len
  )
{
  asi_nvvars_header_info_t  hdr;
  asi_nvvars_status_t       st;
  nv_rt_load_ctx_t          lctx;
  uint32_t                  i;

  if ((store == NULL) || (blob == NULL)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if (store->end_of_dxe_locked != 0u) {
    return ASI_NVVARS_ERR_LOCKED;
  }

  st = asi_nvvars_validate (blob, blob_len, &hdr);
  if (st != ASI_NVVARS_OK) {
    return st;
  }

  if (hdr.record_count > ASI_NVVARS_RT_MAX_ENTRIES) {
    return ASI_NVVARS_ERR_TOO_MANY_RECORDS;
  }

  /* Clear live entries & tombstones while preserving monotonic sequence/commit counters. */
  for (i = 0u; i < ASI_NVVARS_RT_MAX_ENTRIES; i++) {
    store->entries[i].in_use = 0u;
  }

  store->entry_count     = 0u;
  store->arena_used      = 0u;
  store->tombstone_count = 0u;
  store->tomb_arena_used = 0u;

  lctx.store = store;
  lctx.err   = ASI_NVVARS_OK;
  st         = asi_nvvars_deserialize (blob, blob_len, nv_rt_load_visitor, &lctx, NULL);
  if (st != ASI_NVVARS_OK) {
    return (lctx.err != ASI_NVVARS_OK) ? lctx.err : st;
  }

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_rt_store_set_auth (
  asi_nvvars_rt_store_t         *store,
  const uint16_t                *name,
  uint32_t                      name_bytes,
  const asi_nvvars_guid_t       *vendor_guid,
  uint32_t                      attributes,
  const uint8_t                 *data,
  uint32_t                      data_size,
  const asi_nvvars_auth_meta_t  *auth_meta,
  bool                          at_runtime,
  uint8_t                       *work_buf,
  size_t                        work_cap,
  bool                          *out_changed
  )
{
  int                     existing;
  bool                    is_append;
  bool                    target_is_auth;
  uint32_t                persisted_attrs;
  uint32_t                new_data_size;
  uint32_t                aligned_name;
  uint32_t                data_off;
  size_t                  needed;
  int                     target_slot;
  asi_nvvars_auth_meta_t  resolved_meta;

  if (out_changed != NULL) {
    *out_changed = false;
  }

  if ((store == NULL) ||
      (vendor_guid == NULL) ||
      !asi_nvvars_is_valid_name (name, name_bytes))
  {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if ((data_size > 0u) && (data == NULL)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  is_append = ((attributes & ASI_EFI_VAR_APPEND_WRITE) != 0u);

  /* Case 1: Delete semantics (UEFI 2.10 Section 8.2: DataSize == 0 without APPEND_WRITE). */
  if (data_size == 0u) {
    if (is_append) {
      /* APPEND_WRITE with DataSize == 0 is a no-op and does not delete. */
      return ASI_NVVARS_OK;
    }

    if ((attributes != 0u) && ((attributes & ASI_EFI_VAR_NON_VOLATILE) == 0u)) {
      /* Volatile variable delete: outside NV store scope. */
      return ASI_NVVARS_OK;
    }

    if (at_runtime && (attributes != 0u)) {
      uint32_t  req = ASI_EFI_VAR_BOOTSERVICE_ACCESS | ASI_EFI_VAR_RUNTIME_ACCESS;

      if ((attributes & req) != req) {
        return ASI_NVVARS_ERR_INVALID_ATTR;
      }
    }

    existing = nv_rt_find_entry (store, vendor_guid, name, name_bytes);
    if (existing < 0) {
      return ASI_NVVARS_ERR_NOT_FOUND;
    }

    /* Enforce EndOfDxe lock on authenticated / Secure Boot policy variable deletions. */
    if ((store->end_of_dxe_locked != 0u) &&
        asi_nvvars_is_auth_variable (name, name_bytes, vendor_guid, store->entries[existing].attributes))
    {
      const asi_nvvars_rt_entry_t  *e = &store->entries[existing];

      if ((auth_meta == NULL) ||
          ((auth_meta->flags & ASI_NVVARS_REC_FLAG_HAS_AUTH_META) == 0u) ||
          ((attributes & ASI_EFI_VAR_AUTH_WRITE_MASK) == 0u))
      {
        return ASI_NVVARS_ERR_LOCKED;
      }

      if ((e->attributes & ASI_EFI_VAR_TIME_BASED_AUTH_WRITE) != 0u) {
        if (asi_nvvars_compare_efi_time (&auth_meta->time_stamp, &e->auth_meta.time_stamp) <= 0) {
          return ASI_NVVARS_ERR_LOCKED;
        }
      }

      if ((e->attributes & ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS) != 0u) {
        if (auth_meta->monotonic_count <= e->auth_meta.monotonic_count) {
          return ASI_NVVARS_ERR_LOCKED;
        }
      }
    }

    store->entries[existing].in_use = 0u;
    store->entry_count--;
    nv_rt_add_tombstone (
      store,
      vendor_guid,
      name,
      name_bytes,
      store->sequence + 1u,
      work_buf,
      work_cap
      );
    if (out_changed != NULL) {
      *out_changed = true;
    }

    return ASI_NVVARS_OK;
  }

  /* DataSize > 0 with Attributes == 0 is invalid per UEFI 2.10 Section 8.2. */
  if (attributes == 0u) {
    return ASI_NVVARS_ERR_INVALID_ATTR;
  }

  /* Volatile-only variables are not persisted into the NV store. */
  if ((attributes & ASI_EFI_VAR_NON_VOLATILE) == 0u) {
    return ASI_NVVARS_OK;
  }

  /* Validate access attributes strictly (especially at runtime). */
  if (at_runtime) {
    uint32_t  req = ASI_EFI_VAR_BOOTSERVICE_ACCESS | ASI_EFI_VAR_RUNTIME_ACCESS;

    if ((attributes & req) != req) {
      return ASI_NVVARS_ERR_INVALID_ATTR;
    }
  } else {
    if ((attributes & ASI_EFI_VAR_BOOTSERVICE_ACCESS) == 0u) {
      return ASI_NVVARS_ERR_INVALID_ATTR;
    }
  }

  if (data_size > ASI_NVVARS_MAX_VAR_DATA_SIZE) {
    return ASI_NVVARS_ERR_TOO_LARGE;
  }

  persisted_attrs = attributes & ~ASI_EFI_VAR_APPEND_WRITE;
  if (!asi_nvvars_should_persist (name, name_bytes, vendor_guid, persisted_attrs, data_size)) {
    /* Excluded ephemeral/read-only global variable: ignore cleanly. */
    return ASI_NVVARS_OK;
  }

  existing = nv_rt_find_entry (store, vendor_guid, name, name_bytes);

  /* Determine whether this variable is protected by authenticated NVRAM lock rules. */
  target_is_auth = asi_nvvars_is_auth_variable (name, name_bytes, vendor_guid, persisted_attrs);
  if ((existing >= 0) &&
      asi_nvvars_is_auth_variable (name, name_bytes, vendor_guid, store->entries[existing].attributes))
  {
    target_is_auth = true;
  }

  /* Normalize resolved ASINV02 auth metadata. */
  nv_zero_bytes ((uint8_t *)&resolved_meta, sizeof (resolved_meta));
  if (auth_meta != NULL) {
    resolved_meta = *auth_meta;
    if ((persisted_attrs & ASI_EFI_VAR_TIME_BASED_AUTH_WRITE) != 0u) {
      resolved_meta.flags |= ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;
    }

    if ((persisted_attrs & ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS) != 0u) {
      resolved_meta.flags |= ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_MONOTONIC_AUTH;
    }
  } else if ((persisted_attrs & ASI_EFI_VAR_AUTH_WRITE_MASK) != 0u) {
    if ((persisted_attrs & ASI_EFI_VAR_TIME_BASED_AUTH_WRITE) != 0u) {
      resolved_meta.flags |= ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;
    }

    if ((persisted_attrs & ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS) != 0u) {
      resolved_meta.flags |= ASI_NVVARS_REC_FLAG_MONOTONIC_AUTH;
    }
  }

  /* Enforce EndOfDxe lock on authenticated / Secure Boot policy variables BEFORE any mutation. */
  if ((store->end_of_dxe_locked != 0u) && target_is_auth) {
    if (((persisted_attrs & ASI_EFI_VAR_AUTH_WRITE_MASK) == 0u) ||
        (auth_meta == NULL) ||
        ((auth_meta->flags & ASI_NVVARS_REC_FLAG_HAS_AUTH_META) == 0u))
    {
      return ASI_NVVARS_ERR_LOCKED;
    }

    if (existing >= 0) {
      const asi_nvvars_rt_entry_t  *e = &store->entries[existing];

      /* Disallow stripping or changing authentication attribute bits post-EndOfDxe. */
      if ((e->attributes & ASI_EFI_VAR_AUTH_WRITE_MASK) !=
          (persisted_attrs & ASI_EFI_VAR_AUTH_WRITE_MASK))
      {
        return ASI_NVVARS_ERR_LOCKED;
      }

      if ((persisted_attrs & ASI_EFI_VAR_TIME_BASED_AUTH_WRITE) != 0u) {
        int  tcmp = asi_nvvars_compare_efi_time (&resolved_meta.time_stamp, &e->auth_meta.time_stamp);

        if (is_append) {
          if (tcmp < 0) {
            return ASI_NVVARS_ERR_LOCKED;
          }

          if (tcmp == 0) {
            resolved_meta.time_stamp = e->auth_meta.time_stamp;
          }
        } else {
          if (tcmp <= 0) {
            return ASI_NVVARS_ERR_LOCKED;
          }
        }
      }

      if ((persisted_attrs & ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS) != 0u) {
        if (resolved_meta.monotonic_count <= e->auth_meta.monotonic_count) {
          return ASI_NVVARS_ERR_LOCKED;
        }
      }
    }
  }

  if (existing >= 0) {
    const asi_nvvars_rt_entry_t  *e = &store->entries[existing];

    if (is_append) {
      if (e->attributes != persisted_attrs) {
        return ASI_NVVARS_ERR_INVALID_ATTR;
      }

      if (data_size > (ASI_NVVARS_MAX_VAR_DATA_SIZE - e->data_size)) {
        return ASI_NVVARS_ERR_TOO_LARGE;
      }

      if (auth_meta == NULL) {
        resolved_meta = e->auth_meta;
      }

      new_data_size = e->data_size + data_size;
    } else {
      /* Unchanged value + attributes + auth metadata: clean no-op. */
      if ((e->attributes == persisted_attrs) &&
          (e->data_size == data_size) &&
          nv_auth_meta_equal (&e->auth_meta, &resolved_meta) &&
          (nv_cmp_bytes (store->arena + e->data_offset, data, data_size) == 0))
      {
        return ASI_NVVARS_OK;
      }

      new_data_size = data_size;
    }

    target_slot = existing;
  } else {
    if (store->entry_count >= ASI_NVVARS_RT_MAX_ENTRIES) {
      return ASI_NVVARS_ERR_TOO_MANY_RECORDS;
    }

    target_slot = nv_rt_find_free_slot (store);
    if (target_slot < 0) {
      return ASI_NVVARS_ERR_TOO_MANY_RECORDS;
    }

    new_data_size = data_size;
  }

  /* Enforce total 512 KiB serialized ASINV02 store cap BEFORE mutating anything. */
  if (!nv_rt_fits_store_cap (store, existing, name_bytes, new_data_size)) {
    return ASI_NVVARS_ERR_TOO_LARGE;
  }

  /* Ensure arena space, compacting live entries if fragmented. */
  aligned_name = (store->arena_used + 1u) & ~1u;
  needed       = (size_t)name_bytes + (size_t)new_data_size;
  if ((needed > ASI_NVVARS_RT_ARENA_SIZE) ||
      ((size_t)aligned_name > (size_t)ASI_NVVARS_RT_ARENA_SIZE - needed))
  {
    if (!nv_rt_compact_arena (store, work_buf, work_cap)) {
      return ASI_NVVARS_ERR_TOO_LARGE;
    }

    aligned_name = (store->arena_used + 1u) & ~1u;
    if ((needed > ASI_NVVARS_RT_ARENA_SIZE) ||
        ((size_t)aligned_name > (size_t)ASI_NVVARS_RT_ARENA_SIZE - needed))
    {
      return ASI_NVVARS_ERR_TOO_LARGE;
    }
  }

  data_off = aligned_name + name_bytes;
  nv_write_utf16_raw (store->arena + aligned_name, name, name_bytes);

  if ((existing >= 0) && is_append) {
    uint32_t  old_off  = store->entries[existing].data_offset;
    uint32_t  old_size = store->entries[existing].data_size;

    nv_copy_bytes (store->arena + data_off, store->arena + old_off, old_size);
    nv_copy_bytes (store->arena + data_off + old_size, data, data_size);
  } else {
    nv_copy_bytes (store->arena + data_off, data, data_size);
  }

  store->arena_used = data_off + new_data_size;

  store->entries[target_slot].vendor_guid = *vendor_guid;
  store->entries[target_slot].attributes  = persisted_attrs;
  store->entries[target_slot].name_offset = aligned_name;
  store->entries[target_slot].name_bytes  = name_bytes;
  store->entries[target_slot].data_offset = data_off;
  store->entries[target_slot].data_size   = new_data_size;
  store->entries[target_slot].auth_meta   = resolved_meta;
  if (existing < 0) {
    store->entries[target_slot].in_use = 1u;
    store->entry_count++;
  }

  /* Clear any prior deletion tombstone since this key is live again. */
  nv_rt_remove_tombstone (store, vendor_guid, name, name_bytes);

  if (out_changed != NULL) {
    *out_changed = true;
  }

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_rt_store_set (
  asi_nvvars_rt_store_t    *store,
  const uint16_t           *name,
  uint32_t                 name_bytes,
  const asi_nvvars_guid_t  *vendor_guid,
  uint32_t                 attributes,
  const uint8_t            *data,
  uint32_t                 data_size,
  bool                     at_runtime,
  uint8_t                  *work_buf,
  size_t                   work_cap,
  bool                     *out_changed
  )
{
  return asi_nvvars_rt_store_set_auth (
           store,
           name,
           name_bytes,
           vendor_guid,
           attributes,
           data,
           data_size,
           NULL,
           at_runtime,
           work_buf,
           work_cap,
           out_changed
           );
}

asi_nvvars_status_t
asi_nvvars_rt_store_get_auth (
  const asi_nvvars_rt_store_t  *store,
  const uint16_t               *name,
  uint32_t                     name_bytes,
  const asi_nvvars_guid_t      *vendor_guid,
  uint32_t                     *out_attributes,
  const uint8_t                **out_data,
  uint32_t                     *out_data_size,
  asi_nvvars_auth_meta_t       *out_auth_meta
  )
{
  int                          idx;
  const asi_nvvars_rt_entry_t  *e;

  if ((store == NULL) ||
      (vendor_guid == NULL) ||
      !asi_nvvars_is_valid_name (name, name_bytes))
  {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  idx = nv_rt_find_entry (store, vendor_guid, name, name_bytes);
  if (idx < 0) {
    return ASI_NVVARS_ERR_NOT_FOUND;
  }

  e = &store->entries[idx];
  if (out_attributes != NULL) {
    *out_attributes = e->attributes;
  }

  if (out_data != NULL) {
    *out_data = store->arena + e->data_offset;
  }

  if (out_data_size != NULL) {
    *out_data_size = e->data_size;
  }

  if (out_auth_meta != NULL) {
    *out_auth_meta = e->auth_meta;
  }

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_rt_store_get (
  const asi_nvvars_rt_store_t  *store,
  const uint16_t               *name,
  uint32_t                     name_bytes,
  const asi_nvvars_guid_t      *vendor_guid,
  uint32_t                     *out_attributes,
  const uint8_t                **out_data,
  uint32_t                     *out_data_size
  )
{
  return asi_nvvars_rt_store_get_auth (
           store,
           name,
           name_bytes,
           vendor_guid,
           out_attributes,
           out_data,
           out_data_size,
           NULL
           );
}

bool
asi_nvvars_rt_store_has_tombstone (
  const asi_nvvars_rt_store_t  *store,
  const uint16_t               *name,
  uint32_t                     name_bytes,
  const asi_nvvars_guid_t      *vendor_guid,
  uint64_t                     *out_deleted_seq
  )
{
  int  idx;

  if ((store == NULL) ||
      (vendor_guid == NULL) ||
      !asi_nvvars_is_valid_name (name, name_bytes))
  {
    return false;
  }

  idx = nv_rt_find_tombstone (store, vendor_guid, name, name_bytes);
  if (idx < 0) {
    return false;
  }

  if (out_deleted_seq != NULL) {
    *out_deleted_seq = store->tombstones[idx].deleted_seq;
  }

  return true;
}

asi_nvvars_status_t
asi_nvvars_rt_store_serialize (
  asi_nvvars_rt_store_t  *store,
  uint8_t                *out_buf,
  size_t                 out_cap,
  size_t                 *out_len,
  uint32_t               *out_crc32
  )
{
  size_t    rec_count;
  uint32_t  i;

  if ((store == NULL) || (out_buf == NULL) || (out_len == NULL)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  rec_count = 0u;
  for (i = 0u; i < ASI_NVVARS_RT_MAX_ENTRIES; i++) {
    const asi_nvvars_rt_entry_t  *e = &store->entries[i];

    if (!e->in_use) {
      continue;
    }

    store->scratch_recs[rec_count].vendor_guid = e->vendor_guid;
    store->scratch_recs[rec_count].attributes  = e->attributes;
    store->scratch_recs[rec_count].name        = (const uint16_t *)(const void *)(store->arena + e->name_offset);
    store->scratch_recs[rec_count].name_bytes  = e->name_bytes;
    store->scratch_recs[rec_count].data        = store->arena + e->data_offset;
    store->scratch_recs[rec_count].data_size   = e->data_size;
    store->scratch_recs[rec_count].auth_meta   = e->auth_meta;
    rec_count++;
  }

  return asi_nvvars_serialize (
           store->scratch_recs,
           rec_count,
           out_buf,
           out_cap,
           out_len,
           out_crc32
           );
}

static uint32_t
nv_mbox_calc_header_crc (
  const uint8_t  *hdr
  )
{
  uint8_t  tmp[ASI_NVVARS_MBOX_HEADER_SIZE];

  nv_copy_bytes (tmp, hdr, ASI_NVVARS_MBOX_HEADER_SIZE);
  nv_write_le32 (tmp + 0x24u, 0u);
  return asi_nvvars_crc32 (tmp, ASI_NVVARS_MBOX_HEADER_SIZE);
}

static asi_nvvars_status_t
nv_mbox_validate_header_only (
  const uint8_t  *mbox_buf,
  size_t         mbox_len
  )
{
  uint32_t  version;
  uint32_t  header_size;
  uint32_t  stored_hcrc;
  uint32_t  calc_hcrc;

  if (mbox_buf == NULL) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if (mbox_len < ASI_NVVARS_MBOX_HEADER_SIZE) {
    return ASI_NVVARS_ERR_TRUNCATED;
  }

  if (nv_cmp_bytes (mbox_buf, kMboxMagic, ASI_NVVARS_MBOX_MAGIC_SIZE) != 0) {
    return ASI_NVVARS_ERR_BAD_MAGIC;
  }

  version     = nv_read_le32 (mbox_buf + 0x08u);
  header_size = nv_read_le32 (mbox_buf + 0x0Cu);
  if ((version != ASI_NVVARS_MBOX_VERSION) || (header_size != ASI_NVVARS_MBOX_HEADER_SIZE)) {
    return ASI_NVVARS_ERR_BAD_VERSION;
  }

  stored_hcrc = nv_read_le32 (mbox_buf + 0x24u);
  calc_hcrc   = nv_mbox_calc_header_crc (mbox_buf);
  if (stored_hcrc != calc_hcrc) {
    return ASI_NVVARS_ERR_BAD_CRC;
  }

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_mbox_init (
  uint8_t  *mbox_buf,
  size_t   mbox_cap
  )
{
  size_t               payload_cap;
  size_t               empty_len;
  uint32_t             empty_crc;
  uint32_t             payload_crc;
  uint32_t             hdr_crc;
  asi_nvvars_status_t  st;

  if (mbox_buf == NULL) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if (mbox_cap < (ASI_NVVARS_MBOX_HEADER_SIZE + ASI_NVVARS_HEADER_SIZE)) {
    return ASI_NVVARS_ERR_TOO_LARGE;
  }

  payload_cap = mbox_cap - ASI_NVVARS_MBOX_HEADER_SIZE;
  if (payload_cap > ASI_NVVARS_MAX_STORE_SIZE) {
    payload_cap = ASI_NVVARS_MAX_STORE_SIZE;
  }

  nv_zero_bytes (mbox_buf, ASI_NVVARS_MBOX_HEADER_SIZE);

  empty_len = 0u;
  empty_crc = 0u;
  st        = asi_nvvars_serialize (
                NULL,
                0u,
                mbox_buf + ASI_NVVARS_MBOX_HEADER_SIZE,
                payload_cap,
                &empty_len,
                &empty_crc
                );
  if (st != ASI_NVVARS_OK) {
    return st;
  }

  payload_crc = asi_nvvars_crc32 (mbox_buf + ASI_NVVARS_MBOX_HEADER_SIZE, empty_len);

  nv_copy_bytes (mbox_buf, kMboxMagic, ASI_NVVARS_MBOX_MAGIC_SIZE);
  nv_write_le32 (mbox_buf + 0x08u, ASI_NVVARS_MBOX_VERSION);
  nv_write_le32 (mbox_buf + 0x0Cu, ASI_NVVARS_MBOX_HEADER_SIZE);
  nv_write_le64 (mbox_buf + 0x10u, 0u);
  nv_write_le32 (mbox_buf + 0x18u, 0u);
  nv_write_le32 (mbox_buf + 0x1Cu, (uint32_t)empty_len);
  nv_write_le32 (mbox_buf + 0x20u, payload_crc);
  nv_write_le32 (mbox_buf + 0x24u, 0u);
  nv_write_le32 (mbox_buf + 0x28u, (uint32_t)payload_cap);
  nv_write_le32 (mbox_buf + 0x2Cu, 0u);
  nv_write_le64 (mbox_buf + 0x30u, 0u);
  nv_write_le64 (mbox_buf + 0x38u, 0u);

  hdr_crc = nv_mbox_calc_header_crc (mbox_buf);
  nv_write_le32 (mbox_buf + 0x24u, hdr_crc);
  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_rt_store_commit_mailbox (
  asi_nvvars_rt_store_t  *store,
  uint8_t                *mbox_buf,
  size_t                 mbox_cap,
  uint8_t                *work_buf,
  size_t                 work_cap,
  bool                   is_runtime_write,
  uint64_t               *out_sequence
  )
{
  size_t               payload_cap;
  size_t               ser_cap;
  size_t               blob_len;
  uint32_t             blob_crc;
  uint32_t             payload_crc;
  uint32_t             hdr_crc;
  uint32_t             flags;
  uint64_t             prev_flush_seq;
  uint64_t             next_seq;
  asi_nvvars_status_t  st;

  if ((store == NULL) || (mbox_buf == NULL) || (work_buf == NULL)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  if (mbox_cap < (ASI_NVVARS_MBOX_HEADER_SIZE + ASI_NVVARS_HEADER_SIZE)) {
    return ASI_NVVARS_ERR_TOO_LARGE;
  }

  payload_cap = mbox_cap - ASI_NVVARS_MBOX_HEADER_SIZE;
  if (payload_cap > ASI_NVVARS_MAX_STORE_SIZE) {
    payload_cap = ASI_NVVARS_MAX_STORE_SIZE;
  }

  ser_cap = (work_cap < payload_cap) ? work_cap : payload_cap;

  /* Strictly guard monotonic sequence counter against 64-bit wrap. */
  if (store->sequence == UINT64_MAX) {
    return ASI_NVVARS_ERR_SEQ_OVERFLOW;
  }

  /* Serialize into work_buf first so mailbox remains intact on any error. */
  blob_len = 0u;
  blob_crc = 0u;
  st       = asi_nvvars_rt_store_serialize (store, work_buf, ser_cap, &blob_len, &blob_crc);
  if (st != ASI_NVVARS_OK) {
    return st;
  }

  /* Preserve LastFlushSeq from a valid prior header if present. */
  prev_flush_seq = 0u;
  if (nv_mbox_validate_header_only (mbox_buf, mbox_cap) == ASI_NVVARS_OK) {
    prev_flush_seq = nv_read_le64 (mbox_buf + 0x38u);
  }

  next_seq        = store->sequence + 1u;
  store->sequence = next_seq;
  if (is_runtime_write && (store->commit_count < UINT64_MAX)) {
    store->commit_count++;
  }

  nv_copy_bytes (mbox_buf + ASI_NVVARS_MBOX_HEADER_SIZE, work_buf, blob_len);
  payload_crc = asi_nvvars_crc32 (mbox_buf + ASI_NVVARS_MBOX_HEADER_SIZE, blob_len);

  flags = ASI_NVVARS_MBOX_FLAG_DIRTY;
  if (is_runtime_write) {
    flags |= ASI_NVVARS_MBOX_FLAG_RUNTIME_WRITE;
  }

  if (store->tombstone_count > 0u) {
    flags |= ASI_NVVARS_MBOX_FLAG_HAS_TOMBSTONES;
  }

  if (store->end_of_dxe_locked != 0u) {
    flags |= ASI_NVVARS_MBOX_FLAG_END_OF_DXE_LOCKED;
  }

  nv_copy_bytes (mbox_buf, kMboxMagic, ASI_NVVARS_MBOX_MAGIC_SIZE);
  nv_write_le32 (mbox_buf + 0x08u, ASI_NVVARS_MBOX_VERSION);
  nv_write_le32 (mbox_buf + 0x0Cu, ASI_NVVARS_MBOX_HEADER_SIZE);
  nv_write_le64 (mbox_buf + 0x10u, next_seq);
  nv_write_le32 (mbox_buf + 0x18u, flags);
  nv_write_le32 (mbox_buf + 0x1Cu, (uint32_t)blob_len);
  nv_write_le32 (mbox_buf + 0x20u, payload_crc);
  nv_write_le32 (mbox_buf + 0x24u, 0u);
  nv_write_le32 (mbox_buf + 0x28u, (uint32_t)payload_cap);
  nv_write_le32 (mbox_buf + 0x2Cu, store->tombstone_count);
  nv_write_le64 (mbox_buf + 0x30u, store->commit_count);
  nv_write_le64 (mbox_buf + 0x38u, prev_flush_seq);

  hdr_crc = nv_mbox_calc_header_crc (mbox_buf);
  nv_write_le32 (mbox_buf + 0x24u, hdr_crc);

  if (out_sequence != NULL) {
    *out_sequence = next_seq;
  }

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_mbox_validate (
  const uint8_t           *mbox_buf,
  size_t                  mbox_len,
  asi_nvvars_mbox_info_t  *out_info
  )
{
  asi_nvvars_status_t       st;
  uint32_t                  payload_len;
  uint32_t                  payload_crc;
  uint32_t                  payload_cap;
  uint32_t                  calc_pcrc;
  asi_nvvars_header_info_t  blob_hdr;

  st = nv_mbox_validate_header_only (mbox_buf, mbox_len);
  if (st != ASI_NVVARS_OK) {
    return st;
  }

  payload_len = nv_read_le32 (mbox_buf + 0x1Cu);
  payload_crc = nv_read_le32 (mbox_buf + 0x20u);
  payload_cap = nv_read_le32 (mbox_buf + 0x28u);

  if ((payload_cap == 0u) || (payload_cap > ASI_NVVARS_MAX_STORE_SIZE)) {
    return ASI_NVVARS_ERR_TOO_LARGE;
  }

  if ((payload_len < ASI_NVVARS_HEADER_SIZE) ||
      (payload_len > payload_cap) ||
      ((size_t)payload_len > (mbox_len - ASI_NVVARS_MBOX_HEADER_SIZE)))
  {
    return ASI_NVVARS_ERR_TRUNCATED;
  }

  calc_pcrc = asi_nvvars_crc32 (mbox_buf + ASI_NVVARS_MBOX_HEADER_SIZE, payload_len);
  if (calc_pcrc != payload_crc) {
    return ASI_NVVARS_ERR_BAD_CRC;
  }

  st = asi_nvvars_validate (mbox_buf + ASI_NVVARS_MBOX_HEADER_SIZE, payload_len, &blob_hdr);
  if (st != ASI_NVVARS_OK) {
    return st;
  }

  if (out_info != NULL) {
    out_info->version          = nv_read_le32 (mbox_buf + 0x08u);
    out_info->header_size      = nv_read_le32 (mbox_buf + 0x0Cu);
    out_info->sequence         = nv_read_le64 (mbox_buf + 0x10u);
    out_info->flags            = nv_read_le32 (mbox_buf + 0x18u);
    out_info->payload_len      = payload_len;
    out_info->payload_crc32    = payload_crc;
    out_info->header_crc32     = nv_read_le32 (mbox_buf + 0x24u);
    out_info->payload_capacity = payload_cap;
    out_info->tombstone_count  = nv_read_le32 (mbox_buf + 0x2Cu);
    out_info->commit_count     = nv_read_le64 (mbox_buf + 0x30u);
    out_info->last_flush_seq   = nv_read_le64 (mbox_buf + 0x38u);
    out_info->blob_hdr         = blob_hdr;
  }

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_mbox_mark_flushed (
  uint8_t   *mbox_buf,
  size_t    mbox_len,
  uint64_t  flushed_seq
  )
{
  asi_nvvars_status_t  st;
  uint64_t             cur_seq;
  uint64_t             prev_flush_seq;
  uint32_t             flags;
  uint32_t             hdr_crc;

  st = nv_mbox_validate_header_only (mbox_buf, mbox_len);
  if (st != ASI_NVVARS_OK) {
    return st;
  }

  cur_seq        = nv_read_le64 (mbox_buf + 0x10u);
  prev_flush_seq = nv_read_le64 (mbox_buf + 0x38u);
  if ((flushed_seq > cur_seq) || (flushed_seq < prev_flush_seq)) {
    return ASI_NVVARS_ERR_INVALID_ARG;
  }

  flags = nv_read_le32 (mbox_buf + 0x18u);
  if (flushed_seq == cur_seq) {
    flags &= ~ASI_NVVARS_MBOX_FLAG_DIRTY;
    flags |= ASI_NVVARS_MBOX_FLAG_EL2_SYNCED;
  }

  nv_write_le32 (mbox_buf + 0x18u, flags);
  nv_write_le64 (mbox_buf + 0x38u, flushed_seq);
  nv_write_le32 (mbox_buf + 0x24u, 0u);
  hdr_crc = nv_mbox_calc_header_crc (mbox_buf);
  nv_write_le32 (mbox_buf + 0x24u, hdr_crc);

  return ASI_NVVARS_OK;
}

asi_nvvars_status_t
asi_nvvars_mbox_mark_sealed (
  uint8_t  *mbox_buf,
  size_t   mbox_len,
  bool     auth_sealed,
  bool     end_of_dxe_locked
  )
{
  asi_nvvars_status_t  st;
  uint32_t             flags;
  uint32_t             hdr_crc;

  st = nv_mbox_validate_header_only (mbox_buf, mbox_len);
  if (st != ASI_NVVARS_OK) {
    return st;
  }

  flags = nv_read_le32 (mbox_buf + 0x18u);
  if (auth_sealed) {
    flags |= ASI_NVVARS_MBOX_FLAG_AUTH_SEALED;
  }

  if (end_of_dxe_locked) {
    flags |= ASI_NVVARS_MBOX_FLAG_END_OF_DXE_LOCKED;
  }

  nv_write_le32 (mbox_buf + 0x18u, flags);
  nv_write_le32 (mbox_buf + 0x24u, 0u);
  hdr_crc = nv_mbox_calc_header_crc (mbox_buf);
  nv_write_le32 (mbox_buf + 0x24u, hdr_crc);

  return ASI_NVVARS_OK;
}

bool
asi_nvvars_mbox_is_dirty (
  const uint8_t  *mbox_buf,
  size_t         mbox_len,
  uint64_t       *out_sequence
  )
{
  uint32_t  flags;

  if (nv_mbox_validate_header_only (mbox_buf, mbox_len) != ASI_NVVARS_OK) {
    return false;
  }

  flags = nv_read_le32 (mbox_buf + 0x18u);
  if ((flags & ASI_NVVARS_MBOX_FLAG_DIRTY) == 0u) {
    return false;
  }

  if (out_sequence != NULL) {
    *out_sequence = nv_read_le64 (mbox_buf + 0x10u);
  }

  return true;
}
