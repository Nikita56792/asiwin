/** @file
  AsiWinNvVarsFormat.h: Freestanding C11 binary serialization, validation,
  IEEE 802.3 CRC-32, canonical ordering, unchanged-skip comparison, and
  UEFI variable filtering for ESP file-backed NVRAM (\EFI\ASIWIN\NvVars.bin).

  Binary layout (all multi-byte integers little-endian):

  File Header (24 bytes):
    [0x00 .. 0x07]  char     Magic[8]        = "ASINV01\0"
    [0x08 .. 0x0B]  uint32_t Version         = 1
    [0x0C .. 0x0F]  uint32_t RecordCount     = number of variable records
    [0x10 .. 0x13]  uint32_t PayloadSize     = exact byte size of records after header
    [0x14 .. 0x17]  uint32_t PayloadCrc32    = IEEE 802.3 CRC-32 over [0x18 .. EOF)

  Variable Record (28 + NameSize + DataSize bytes), canonically sorted by (VendorGuid, Name):
    [0x00 .. 0x0F]  uint8_t  VendorGuid[16]  = raw UEFI EFI_GUID bytes
    [0x10 .. 0x13]  uint32_t Attributes      = UEFI variable attributes (must include NV)
    [0x14 .. 0x17]  uint32_t NameSize        = UTF-16LE byte length incl. NUL (even, 4..512)
    [0x18 .. 0x1B]  uint32_t DataSize        = variable data byte length (1..65536)
    [0x1C ..     ]  uint8_t  Name[NameSize]  = UTF-16LE NUL-terminated variable name
    [            ]  uint8_t  Data[DataSize]  = variable data payload

  Freestanding contract: depends ONLY on <stdbool.h>, <stddef.h>, <stdint.h> —
  zero heap allocations, zero libc calls, zero EDK2 header dependencies so the
  exact same translation unit compiles into both EDK2 DXE and host C11 ASan/UBSan tests.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef ASI_WIN_NVVARS_FORMAT_H
#define ASI_WIN_NVVARS_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ASI_NVVARS_MAGIC_SIZE          8u
#define ASI_NVVARS_VERSION             1u
#define ASI_NVVARS_HEADER_SIZE         24u
#define ASI_NVVARS_RECORD_HEADER_SIZE  28u

#define ASI_NVVARS_MAX_NAME_BYTES      512u          /* 255 UTF-16LE chars + NUL */
#define ASI_NVVARS_MAX_VAR_DATA_SIZE   (64u * 1024u) /* 64 KiB max per variable  */
#define ASI_NVVARS_MAX_STORE_SIZE      (256u * 1024u)/* 256 KiB max total file   */
#define ASI_NVVARS_MAX_RECORDS         4096u

/* Standard UEFI Variable Attribute bit definitions (UEFI 2.10 Section 8.2). */
#define ASI_EFI_VAR_NON_VOLATILE               0x00000001u
#define ASI_EFI_VAR_BOOTSERVICE_ACCESS         0x00000002u
#define ASI_EFI_VAR_RUNTIME_ACCESS             0x00000004u
#define ASI_EFI_VAR_HARDWARE_ERROR_RECORD      0x00000008u
#define ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS 0x00000010u
#define ASI_EFI_VAR_TIME_BASED_AUTH_WRITE      0x00000020u
#define ASI_EFI_VAR_APPEND_WRITE               0x00000040u

typedef enum {
  ASI_NVVARS_OK = 0,
  ASI_NVVARS_ERR_INVALID_ARG,
  ASI_NVVARS_ERR_TRUNCATED,
  ASI_NVVARS_ERR_BAD_MAGIC,
  ASI_NVVARS_ERR_BAD_VERSION,
  ASI_NVVARS_ERR_BAD_CRC,
  ASI_NVVARS_ERR_BAD_RECORD,
  ASI_NVVARS_ERR_TOO_LARGE,
  ASI_NVVARS_ERR_TOO_MANY_RECORDS,
  ASI_NVVARS_ERR_CALLBACK_STOP
} asi_nvvars_status_t;

typedef struct {
  uint8_t  bytes[16];
} asi_nvvars_guid_t;

typedef struct {
  asi_nvvars_guid_t  vendor_guid;
  uint32_t           attributes;
  const uint16_t     *name;      /* UTF-16LE, NUL-terminated */
  uint32_t           name_bytes; /* Byte length including NUL */
  const uint8_t      *data;
  uint32_t           data_size;
} asi_nvvars_record_t;

typedef struct {
  uint32_t  version;
  uint32_t  record_count;
  uint32_t  payload_size;
  uint32_t  payload_crc32;
} asi_nvvars_header_info_t;

/**
  Visitor callback invoked for each validated, persistable record during
  asi_nvvars_deserialize(). Return true to continue, false to stop early.
**/
typedef bool (*asi_nvvars_visit_fn)(
  const asi_nvvars_record_t  *rec,
  void                       *ctx
  );

/**
  Compute standard IEEE 802.3 CRC-32 (polynomial 0xEDB88320, init ~0, xorout ~0).
**/
uint32_t
asi_nvvars_crc32 (
  const uint8_t  *data,
  size_t         len
  );

/**
  Validate that a UTF-16LE variable name buffer is non-empty, even-sized,
  within ASI_NVVARS_MAX_NAME_BYTES, NUL-terminated at the final code unit,
  and contains no embedded NUL code units.
**/
bool
asi_nvvars_is_valid_name (
  const uint16_t  *name,
  uint32_t        name_bytes
  );

/**
  Determine whether a UEFI variable should be persisted to / replayed from
  \EFI\ASIWIN\NvVars.bin.

  Excludes:
    - Volatile-only variables (missing EFI_VARIABLE_NON_VOLATILE)
    - Variables without EFI_VARIABLE_BOOTSERVICE_ACCESS or with APPEND_WRITE
    - Invalid/empty/oversize names (>512 B) or empty/oversize data (>64 KiB)
    - Ephemeral console handles & hardware/firmware read-only EFI_GLOBAL_VARIABLE
      entries (ConIn, ConOut, ErrOut, ConInDev, ConOutDev, ErrOutDev, LangCodes,
      PlatformLangCodes, OsIndicationsSupported, BootOptionSupport, BootCurrent,
      HwErrRecSupport, SetupMode, SecureBoot, SignatureSupport, VendorKeys,
      PKDefault, KEKDefault, dbDefault, dbxDefault, dbtDefault).
**/
bool
asi_nvvars_should_persist (
  const uint16_t           *name,
  uint32_t                 name_bytes,
  const asi_nvvars_guid_t  *vendor_guid,
  uint32_t                 attributes,
  uint32_t                 data_size
  );

/**
  Filter, canonically sort (by VendorGuid then UTF-16LE Name, deduplicating
  identical keys by keeping the last entry), and serialize records into out_buf
  with the 24-byte header and IEEE 802.3 CRC-32 over the payload.

  Note: The records[] array is compacted and sorted in-place (if record_count > 0).
  Total serialized output is capped at min(out_cap, ASI_NVVARS_MAX_STORE_SIZE).
**/
asi_nvvars_status_t
asi_nvvars_serialize (
  asi_nvvars_record_t  *records,
  size_t               record_count,
  uint8_t              *out_buf,
  size_t               out_cap,
  size_t               *out_len,
  uint32_t             *out_crc32
  );

/**
  Strictly validate a serialized NvVars.bin buffer (Pass 1):
    - Size bounds (24 B .. 256 KiB)
    - Exact magic ("ASINV01\0") and version (1)
    - Exact payload_size == buf_len - 24
    - RecordCount <= ASI_NVVARS_MAX_RECORDS
    - IEEE 802.3 CRC-32 match over payload
    - Structural walk over all RecordCount records verifying bounds, valid
      UTF-16LE NUL-terminated names, data sizes, NON_VOLATILE attribute, and
      exact byte consumption (no truncated or trailing bytes).
**/
asi_nvvars_status_t
asi_nvvars_validate (
  const uint8_t             *buf,
  size_t                    buf_len,
  asi_nvvars_header_info_t  *out_hdr
  );

/**
  Validate the entire buffer first (all-or-nothing) and then invoke visitor()
  for every record that passes asi_nvvars_should_persist().
  If a file is corrupt or truncated, visitor() is NEVER called.
**/
asi_nvvars_status_t
asi_nvvars_deserialize (
  const uint8_t        *buf,
  size_t               buf_len,
  asi_nvvars_visit_fn  visitor,
  void                 *ctx,
  uint32_t             *out_replayed_count
  );

/**
  Compare two serialized NvVars buffers (length + CRC-32 fast path + full byte
  equality) to determine whether an ESP write can be skipped cleanly.
**/
bool
asi_nvvars_buffers_equal (
  const uint8_t  *a,
  size_t         a_len,
  uint32_t       a_crc,
  const uint8_t  *b,
  size_t         b_len,
  uint32_t       b_crc
  );

#endif /* ASI_WIN_NVVARS_FORMAT_H */
