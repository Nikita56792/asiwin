/** @file
  AsiWinNvVarsFormat.h: Freestanding C11 binary serialization, validation,
  IEEE 802.3 CRC-32, canonical ordering, unchanged-skip comparison, UEFI
  variable filtering, authenticated variable metadata (ASINV02), EndOfDxe lock
  enforcement, and post-ExitBootServices runtime shadow store + EL2 mailbox
  bridge for ESP/EL2-backed NVRAM (\EFI\ASIWIN\NvVars.bin).

  Binary layout (all multi-byte integers little-endian):

  File Header (24 bytes):
    [0x00 .. 0x07]  char     Magic[8]        = "ASINV02\0" (v2) or "ASINV01\0" (legacy v1)
    [0x08 .. 0x0B]  uint32_t Version         = 2 (ASINV02) or 1 (ASINV01)
    [0x0C .. 0x0F]  uint32_t RecordCount     = number of variable records
    [0x10 .. 0x13]  uint32_t PayloadSize     = exact byte size of records after header
    [0x14 .. 0x17]  uint32_t PayloadCrc32    = IEEE 802.3 CRC-32 over [0x18 .. EOF)

  Legacy ASINV01 Variable Record (28 + NameSize + DataSize bytes):
    [0x00 .. 0x0F]  uint8_t  VendorGuid[16]  = raw UEFI EFI_GUID bytes
    [0x10 .. 0x13]  uint32_t Attributes      = UEFI variable attributes (must include NV)
    [0x14 .. 0x17]  uint32_t NameSize        = UTF-16LE byte length incl. NUL (even, 4..512)
    [0x18 .. 0x1B]  uint32_t DataSize        = variable data byte length (1..65536)
    [0x1C ..     ]  uint8_t  Name[NameSize]  = UTF-16LE NUL-terminated variable name
    [            ]  uint8_t  Data[DataSize]  = variable data payload

  ASINV02 Authenticated Variable Record (60 + NameSize + DataSize bytes),
  canonically sorted by (VendorGuid, Name):
    [0x00 .. 0x0F]  uint8_t  VendorGuid[16]  = raw UEFI EFI_GUID bytes
    [0x10 .. 0x13]  uint32_t Attributes      = UEFI variable attributes (must include NV)
    [0x14 .. 0x17]  uint32_t NameSize        = UTF-16LE byte length incl. NUL (even, 4..512)
    [0x18 .. 0x1B]  uint32_t DataSize        = variable data byte length (1..65536)
    [0x1C .. 0x23]  uint64_t MonotonicCount  = UEFI authenticated variable monotonic counter
    [0x24 .. 0x33]  uint8_t  TimeStamp[16]   = UEFI EFI_TIME wire bytes (16 bytes)
    [0x34 .. 0x37]  uint32_t PubKeyIndex     = EDK2 AuthVariableLib CertDB public key index
    [0x38 .. 0x3B]  uint32_t AuthFlags       = ASI_NVVARS_REC_FLAG_*
    [0x3C ..     ]  uint8_t  Name[NameSize]  = UTF-16LE NUL-terminated variable name
    [            ]  uint8_t  Data[DataSize]  = variable data payload

  Runtime Persistence Mailbox (physically contiguous EfiRuntimeServicesData,
  registered with EL2 via SMCCC64 HVC ASI_NVVARS_RUNTIME_HVC_ID = 0xC6000040):

  Mailbox Header (64 bytes, ARM64 cacheline-aligned):
    [0x00 .. 0x07]  char     Magic[8]        = "ASIMBX1\0"
    [0x08 .. 0x0B]  uint32_t Version         = 1
    [0x0C .. 0x0F]  uint32_t HeaderSize      = 64
    [0x10 .. 0x17]  uint64_t Sequence        = strictly monotonic commit sequence counter
    [0x18 .. 0x1B]  uint32_t Flags           = ASI_NVVARS_MBOX_FLAG_*
    [0x1C .. 0x1F]  uint32_t PayloadLen      = byte length of embedded ASINV02/ASINV01 blob
    [0x20 .. 0x23]  uint32_t PayloadCrc32    = IEEE 802.3 CRC-32 over [0x40 .. 0x40+PayloadLen)
    [0x24 .. 0x27]  uint32_t HeaderCrc32     = IEEE 802.3 CRC-32 over [0x00 .. 0x40) w/ [0x24..0x27]=0
    [0x28 .. 0x2B]  uint32_t PayloadCapacity = max payload bytes (ASI_NVVARS_MAX_STORE_SIZE)
    [0x2C .. 0x2F]  uint32_t TombstoneCount  = runtime deletion tombstones tracked since boot sync
    [0x30 .. 0x37]  uint64_t CommitCount     = cumulative runtime SetVariable commits
    [0x38 .. 0x3F]  uint64_t LastFlushSeq    = highest Sequence acknowledged by EL2 HVC flush
    [0x40 ..     ]  uint8_t  Payload[...]    = complete canonical ASINV02\0 NvVars.bin image

  Freestanding contract: depends ONLY on <stdbool.h>, <stddef.h>, <stdint.h> —
  zero heap allocations, zero libc calls, zero EDK2 header dependencies so the
  exact same translation unit compiles into both EDK2 DXE_RUNTIME_DRIVER and
  host C11 ASan/UBSan tests.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef ASI_WIN_NVVARS_FORMAT_H
#define ASI_WIN_NVVARS_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ASI_NVVARS_MAGIC_SIZE             8u
#define ASI_NVVARS_VERSION_V1             1u
#define ASI_NVVARS_VERSION_V2             2u
#define ASI_NVVARS_VERSION                ASI_NVVARS_VERSION_V2
#define ASI_NVVARS_HEADER_SIZE            24u
#define ASI_NVVARS_RECORD_HEADER_SIZE_V1  28u
#define ASI_NVVARS_RECORD_HEADER_SIZE_V2  60u
#define ASI_NVVARS_RECORD_HEADER_SIZE     ASI_NVVARS_RECORD_HEADER_SIZE_V2
#define ASI_NVVARS_EFI_TIME_SIZE          16u

#define ASI_NVVARS_MAX_NAME_BYTES         512u           /* 255 UTF-16LE chars + NUL      */
#define ASI_NVVARS_MAX_VAR_DATA_SIZE      (64u * 1024u)  /* 64 KiB max per variable (dbx) */
#define ASI_NVVARS_MAX_STORE_SIZE         (512u * 1024u) /* 512 KiB max total store       */
#define ASI_NVVARS_MAX_RECORDS            4096u

/* Standard UEFI Variable Attribute bit definitions (UEFI 2.10 Section 8.2). */
#define ASI_EFI_VAR_NON_VOLATILE               0x00000001u
#define ASI_EFI_VAR_BOOTSERVICE_ACCESS         0x00000002u
#define ASI_EFI_VAR_RUNTIME_ACCESS             0x00000004u
#define ASI_EFI_VAR_HARDWARE_ERROR_RECORD      0x00000008u
#define ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS 0x00000010u
#define ASI_EFI_VAR_TIME_BASED_AUTH_WRITE      0x00000020u
#define ASI_EFI_VAR_APPEND_WRITE               0x00000040u

#define ASI_EFI_VAR_AUTH_WRITE_MASK \
  (ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS | ASI_EFI_VAR_TIME_BASED_AUTH_WRITE)

/* ASINV02 per-record authenticated variable metadata flags. */
#define ASI_NVVARS_REC_FLAG_HAS_AUTH_META      (1u << 0)
#define ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH    (1u << 1)
#define ASI_NVVARS_REC_FLAG_MONOTONIC_AUTH     (1u << 2)

/* SMCCC64 EL2 vendor hypercall for authenticated & post-ExitBootServices NVRAM
 * persistence (canonical HV_WIN_HVC_NVRAM = 0xC6000040 in specs/platform_abi.json). */
#define ASI_NVVARS_RUNTIME_HVC_ID         0xC6000040ULL
#define ASI_NVVARS_HVC_OP_QUERY           0ULL  /* Probe: X0=0 & X1=ABI version/caps, or ENOSYS/-1 */
#define ASI_NVVARS_HVC_OP_REGISTER        1ULL  /* Register mailbox: X2=GPA, X3=TotalBytes */
#define ASI_NVVARS_HVC_OP_FLUSH           2ULL  /* Flush mailbox to EL2 backing: X2=GPA, X3=Sequence */
#define ASI_NVVARS_HVC_OP_LOAD            3ULL  /* Boot-time readback of retained mailbox: X2=GPA, X3=Cap */
#define ASI_NVVARS_HVC_OP_COMMIT_SEAL     4ULL  /* Seal authenticated NVRAM to EL2 vault: X2=GPA, X3=Seq */
#define ASI_NVVARS_HVC_OP_LOCK_END_OF_DXE 5ULL  /* Irreversibly latch EndOfDxe auth lock in EL2 */
#define ASI_NVVARS_HVC_ABI_VERSION        2u

/* Shared runtime mailbox envelope constants. */
#define ASI_NVVARS_MBOX_MAGIC_SIZE        8u
#define ASI_NVVARS_MBOX_VERSION           1u
#define ASI_NVVARS_MBOX_HEADER_SIZE       64u
#define ASI_NVVARS_MBOX_TOTAL_SIZE        (ASI_NVVARS_MBOX_HEADER_SIZE + ASI_NVVARS_MAX_STORE_SIZE)

/* Mailbox header flags. */
#define ASI_NVVARS_MBOX_FLAG_DIRTY             (1u << 0)
#define ASI_NVVARS_MBOX_FLAG_RUNTIME_WRITE     (1u << 1)
#define ASI_NVVARS_MBOX_FLAG_EL2_SYNCED        (1u << 2)
#define ASI_NVVARS_MBOX_FLAG_HAS_TOMBSTONES    (1u << 3)
#define ASI_NVVARS_MBOX_FLAG_OVERFLOW          (1u << 4)
#define ASI_NVVARS_MBOX_FLAG_END_OF_DXE_LOCKED (1u << 5)
#define ASI_NVVARS_MBOX_FLAG_AUTH_SEALED       (1u << 6)

/* Runtime shadow store bounds (offset-addressed: zero interior pointers). */
#define ASI_NVVARS_RT_MAX_ENTRIES         256u
#define ASI_NVVARS_RT_MAX_TOMBSTONES      128u
#define ASI_NVVARS_RT_ARENA_SIZE          ASI_NVVARS_MAX_STORE_SIZE
#define ASI_NVVARS_RT_TOMB_ARENA_SIZE     (16u * 1024u)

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
  ASI_NVVARS_ERR_CALLBACK_STOP,
  ASI_NVVARS_ERR_INVALID_ATTR,
  ASI_NVVARS_ERR_NOT_FOUND,
  ASI_NVVARS_ERR_SEQ_OVERFLOW,
  ASI_NVVARS_ERR_LOCKED
} asi_nvvars_status_t;

typedef struct {
  uint8_t  bytes[16];
} asi_nvvars_guid_t;

/* Wire-compatible UEFI EFI_TIME structure (16 bytes). */
typedef struct {
  uint16_t  year;
  uint8_t   month;
  uint8_t   day;
  uint8_t   hour;
  uint8_t   minute;
  uint8_t   second;
  uint8_t   pad1;
  uint32_t  nanosecond;
  int16_t   time_zone;
  uint8_t   daylight;
  uint8_t   pad2;
} asi_nvvars_efi_time_t;

/* ASINV02 authenticated variable metadata matching EDK2 AUTHENTICATED_VARIABLE_HEADER. */
typedef struct {
  uint64_t               monotonic_count;
  asi_nvvars_efi_time_t  time_stamp;
  uint32_t               pub_key_index;
  uint32_t               flags;
} asi_nvvars_auth_meta_t;

typedef struct {
  asi_nvvars_guid_t       vendor_guid;
  uint32_t                attributes;
  const uint16_t          *name;      /* UTF-16LE, NUL-terminated */
  uint32_t                name_bytes; /* Byte length including NUL */
  const uint8_t           *data;
  uint32_t                data_size;
  asi_nvvars_auth_meta_t  auth_meta;  /* ASINV02 auth metadata (zeroed for ASINV01) */
} asi_nvvars_record_t;

typedef struct {
  uint32_t  version;
  uint32_t  record_count;
  uint32_t  payload_size;
  uint32_t  payload_crc32;
} asi_nvvars_header_info_t;

typedef struct {
  asi_nvvars_guid_t       vendor_guid;
  uint32_t                attributes;
  uint32_t                name_offset; /* 2-byte aligned offset inside arena[] */
  uint32_t                name_bytes;
  uint32_t                data_offset;
  uint32_t                data_size;
  asi_nvvars_auth_meta_t  auth_meta;
  uint8_t                 in_use;
  uint8_t                 reserved[3];
} asi_nvvars_rt_entry_t;

typedef struct {
  asi_nvvars_guid_t  vendor_guid;
  uint64_t           deleted_seq;
  uint32_t           name_offset; /* 2-byte aligned offset inside tomb_arena[] */
  uint32_t           name_bytes;
} asi_nvvars_rt_tombstone_t;

/*
 * Offset-addressed runtime shadow store (resides in EfiRuntimeServicesData).
 * Stores zero persistent interior pointers so SetVirtualAddressMap() only
 * needs to convert the single top-level pointer to this struct.
 */
typedef struct {
  uint64_t                   sequence;
  uint64_t                   commit_count;
  uint32_t                   entry_count;
  uint32_t                   arena_used;
  uint32_t                   tombstone_count;
  uint32_t                   tomb_arena_used;
  uint8_t                    end_of_dxe_locked;
  uint8_t                    reserved_lock[3];
  uint32_t                   reserved_pad;
  asi_nvvars_rt_entry_t      entries[ASI_NVVARS_RT_MAX_ENTRIES];
  asi_nvvars_rt_tombstone_t  tombstones[ASI_NVVARS_RT_MAX_TOMBSTONES];
  asi_nvvars_record_t        scratch_recs[ASI_NVVARS_RT_MAX_ENTRIES];
  uint64_t                   arena_align_guard;
  uint8_t                    arena[ASI_NVVARS_RT_ARENA_SIZE];
  uint64_t                   tomb_align_guard;
  uint8_t                    tomb_arena[ASI_NVVARS_RT_TOMB_ARENA_SIZE];
} asi_nvvars_rt_store_t;

typedef struct {
  uint32_t                  version;
  uint32_t                  header_size;
  uint64_t                  sequence;
  uint32_t                  flags;
  uint32_t                  payload_len;
  uint32_t                  payload_crc32;
  uint32_t                  header_crc32;
  uint32_t                  payload_capacity;
  uint32_t                  tombstone_count;
  uint64_t                  commit_count;
  uint64_t                  last_flush_seq;
  asi_nvvars_header_info_t  blob_hdr;
} asi_nvvars_mbox_info_t;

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
  Return true if a variable carries authenticated write attributes or is a
  UEFI Secure Boot policy variable (PK, KEK, db, dbx, dbt).
**/
bool
asi_nvvars_is_auth_variable (
  const uint16_t           *name,
  uint32_t                 name_bytes,
  const asi_nvvars_guid_t  *vendor_guid,
  uint32_t                 attributes
  );

/**
  Compare two UEFI EFI_TIME timestamps chronologically (year, month, day,
  hour, minute, second, nanosecond). Returns <0 if a < b, 0 if equal, >0 if a > b.
**/
int
asi_nvvars_compare_efi_time (
  const asi_nvvars_efi_time_t  *a,
  const asi_nvvars_efi_time_t  *b
  );

/**
  Decode a 16-byte little-endian UEFI EFI_TIME wire buffer into out_time.
**/
void
asi_nvvars_decode_efi_time (
  const uint8_t          raw[ASI_NVVARS_EFI_TIME_SIZE],
  asi_nvvars_efi_time_t  *out_time
  );

/**
  Encode a UEFI EFI_TIME structure into a 16-byte little-endian wire buffer.
**/
void
asi_nvvars_encode_efi_time (
  const asi_nvvars_efi_time_t  *time_val,
  uint8_t                      out_raw[ASI_NVVARS_EFI_TIME_SIZE]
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
  in canonical ASINV02\0 format (version 2, preserving TimeStamp, MonotonicCount,
  and PubKeyIndex) with the 24-byte header and IEEE 802.3 CRC-32 over payload.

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
  Serialize records into legacy ASINV01\0 format (version 1, 28-byte record
  headers without extended auth metadata) for backward-compatibility testing.
**/
asi_nvvars_status_t
asi_nvvars_serialize_v1 (
  asi_nvvars_record_t  *records,
  size_t               record_count,
  uint8_t              *out_buf,
  size_t               out_cap,
  size_t               *out_len,
  uint32_t             *out_crc32
  );

/**
  Strictly validate a serialized NvVars.bin buffer (Pass 1):
    - Size bounds (24 B .. 512 KiB)
    - Exact magic + version pairing: ("ASINV02\0", 2) or legacy ("ASINV01\0", 1)
    - Exact payload_size == buf_len - 24
    - RecordCount <= ASI_NVVARS_MAX_RECORDS
    - IEEE 802.3 CRC-32 match over payload
    - Structural walk over all RecordCount records verifying bounds, valid
      UTF-16LE NUL-terminated names, data sizes (<= 64 KiB), NON_VOLATILE
      attribute, and exact byte consumption (no truncated or trailing bytes).
**/
asi_nvvars_status_t
asi_nvvars_validate (
  const uint8_t             *buf,
  size_t                    buf_len,
  asi_nvvars_header_info_t  *out_hdr
  );

/**
  Validate the entire buffer first (all-or-nothing, accepting both ASINV02 and
  backward-compatible ASINV01) and then invoke visitor() for every record that
  passes asi_nvvars_should_persist(). For ASINV01 records, rec->auth_meta is
  zero-initialized. If a file is corrupt or truncated, visitor() is NEVER called.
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

/* -------------------------------------------------------------------------- */
/* Post-ExitBootServices Runtime Shadow Store & EL2 Mailbox API               */
/* -------------------------------------------------------------------------- */

/**
  Zero-initialize a runtime shadow variable store.
**/
void
asi_nvvars_rt_store_init (
  asi_nvvars_rt_store_t  *store
  );

/**
  Irreversibly latch the EndOfDxe authenticated-variable lock on store.
  Once locked, unauthenticated mutations, attribute downgrades, deletes without
  newer auth metadata, and TimeStamp/MonotonicCount rollbacks on authenticated
  or Secure Boot policy variables are rejected with ASI_NVVARS_ERR_LOCKED.
**/
void
asi_nvvars_rt_store_lock_end_of_dxe (
  asi_nvvars_rt_store_t  *store
  );

/**
  Return true if EndOfDxe lock has been latched on store.
**/
bool
asi_nvvars_rt_store_is_end_of_dxe_locked (
  const asi_nvvars_rt_store_t  *store
  );

/**
  Populate a runtime shadow store from a validated ASINV02\0 or ASINV01\0
  NvVars.bin image. Clears prior live entries and tombstones while preserving
  monotonic sequence and commit counters. Fails with ASI_NVVARS_ERR_LOCKED if
  EndOfDxe lock is already latched; on any error, the store is left untouched.
**/
asi_nvvars_status_t
asi_nvvars_rt_store_load_blob (
  asi_nvvars_rt_store_t  *store,
  const uint8_t          *blob,
  size_t                 blob_len
  );

/**
  Apply a UEFI SetVariable() mutation to the runtime shadow store with optional
  authenticated variable metadata (TimeStamp, MonotonicCount, PubKeyIndex).

  Supports:
    - Create / replace persistable NV variables (preserving ASINV02 auth_meta)
    - Append writes (ASI_EFI_VAR_APPEND_WRITE)
    - Variable deletion (data_size == 0 without APPEND_WRITE, or attributes == 0)
      with explicit tombstone tracking (cleared if the key is later recreated)
    - EndOfDxe lock enforcement on authenticated / Secure Boot policy variables
    - Runtime attribute enforcement (at_runtime=true requires NV|BS|RT for writes)
    - Per-variable (64 KiB) and total serialized store (512 KiB) cap enforcement
      with rollback-free rejection (store untouched on error)
    - Zero-allocation arena compaction using work_buf when fragmented
**/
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
  );

/**
  Apply a standard UEFI SetVariable() mutation without explicit auth metadata.
  Delegates to asi_nvvars_rt_store_set_auth(..., NULL, ...).
**/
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
  );

/**
  Look up a live variable and its ASINV02 authenticated metadata in the runtime
  shadow store.
**/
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
  );

/**
  Look up a live variable in the runtime shadow store.
**/
asi_nvvars_status_t
asi_nvvars_rt_store_get (
  const asi_nvvars_rt_store_t  *store,
  const uint16_t               *name,
  uint32_t                     name_bytes,
  const asi_nvvars_guid_t      *vendor_guid,
  uint32_t                     *out_attributes,
  const uint8_t                **out_data,
  uint32_t                     *out_data_size
  );

/**
  Check whether a deleted variable tombstone exists for (VendorGuid, Name).
**/
bool
asi_nvvars_rt_store_has_tombstone (
  const asi_nvvars_rt_store_t  *store,
  const uint16_t               *name,
  uint32_t                     name_bytes,
  const asi_nvvars_guid_t      *vendor_guid,
  uint64_t                     *out_deleted_seq
  );

/**
  Serialize all live entries in store into canonical ASINV02\0 format using
  store->scratch_recs[] (zero stack pressure, zero heap allocations).
**/
asi_nvvars_status_t
asi_nvvars_rt_store_serialize (
  asi_nvvars_rt_store_t  *store,
  uint8_t                *out_buf,
  size_t                 out_cap,
  size_t                 *out_len,
  uint32_t               *out_crc32
  );

/**
  Initialize an empty, valid ASIMBX1\0 shared runtime mailbox buffer.
**/
asi_nvvars_status_t
asi_nvvars_mbox_init (
  uint8_t  *mbox_buf,
  size_t   mbox_cap
  );

/**
  Serialize store into work_buf and atomically commit it into the shared EL2
  mailbox buffer with a strictly monotonic sequence counter, payload CRC-32,
  and header CRC-32. If serialization fails, mbox_buf is left unmodified.
**/
asi_nvvars_status_t
asi_nvvars_rt_store_commit_mailbox (
  asi_nvvars_rt_store_t  *store,
  uint8_t                *mbox_buf,
  size_t                 mbox_cap,
  uint8_t                *work_buf,
  size_t                 work_cap,
  bool                   is_runtime_write,
  uint64_t               *out_sequence
  );

/**
  Strictly validate both the 64-byte ASIMBX1\0 mailbox header (magic, version,
  header_size, header CRC-32, bounds, payload CRC-32) and the embedded
  ASINV02\0 / ASINV01\0 NvVars payload.
**/
asi_nvvars_status_t
asi_nvvars_mbox_validate (
  const uint8_t           *mbox_buf,
  size_t                  mbox_len,
  asi_nvvars_mbox_info_t  *out_info
  );

/**
  Record that EL2 successfully flushed up to flushed_seq, updating LastFlushSeq,
  clearing DIRTY / setting EL2_SYNCED when flushed_seq == Sequence, and
  recomputing HeaderCrc32.
**/
asi_nvvars_status_t
asi_nvvars_mbox_mark_flushed (
  uint8_t   *mbox_buf,
  size_t    mbox_len,
  uint64_t  flushed_seq
  );

/**
  Record EL2 authenticated vault sealing and/or EndOfDxe lock status flags in
  the mailbox header and recompute HeaderCrc32.
**/
asi_nvvars_status_t
asi_nvvars_mbox_mark_sealed (
  uint8_t  *mbox_buf,
  size_t   mbox_len,
  bool     auth_sealed,
  bool     end_of_dxe_locked
  );

/**
  Return true if the mailbox header is valid and currently marked DIRTY.
**/
bool
asi_nvvars_mbox_is_dirty (
  const uint8_t  *mbox_buf,
  size_t         mbox_len,
  uint64_t       *out_sequence
  );

#endif /* ASI_WIN_NVVARS_FORMAT_H */
