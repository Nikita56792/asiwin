/** @file
  test_nvvars_format.c: Pure C11 host unit test suite for AsiWinNvVarsFormat.

  Build & run (with AddressSanitizer + UndefinedBehaviorSanitizer):
    clang -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined \
      -O1 -g AsiWinNvVarsFormat.c test_nvvars_format.c -o /tmp/test_nvvars_format && \
      /tmp/test_nvvars_format

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "AsiWinNvVarsFormat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int  g_tests_run    = 0;
static int  g_tests_failed = 0;

#define EXPECT_TRUE(cond)                                                       \
  do {                                                                          \
    if (!(cond)) {                                                              \
      fprintf(stderr, "FAIL %s:%d: expected true: %s\n", __FILE__, __LINE__, #cond); \
      g_tests_failed++;                                                         \
      return;                                                                   \
    }                                                                           \
  } while (0)

#define EXPECT_EQ_U32(actual, expected)                                         \
  do {                                                                          \
    uint32_t  _a = (uint32_t)(actual);                                          \
    uint32_t  _e = (uint32_t)(expected);                                        \
    if (_a != _e) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s == 0x%x, expected 0x%x\n",                \
              __FILE__, __LINE__, #actual, _a, _e);                             \
      g_tests_failed++;                                                         \
      return;                                                                   \
    }                                                                           \
  } while (0)

#define RUN_TEST(fn)                                                            \
  do {                                                                          \
    int  _before = g_tests_failed;                                              \
    g_tests_run++;                                                              \
    fn();                                                                       \
    if (g_tests_failed == _before) {                                            \
      printf("[PASS] %s\n", #fn);                                               \
    } else {                                                                    \
      printf("[FAIL] %s\n", #fn);                                               \
    }                                                                           \
  } while (0)

/* EFI_GLOBAL_VARIABLE = {8BE4DF61-93CA-11D2-AA0D-00E098032B8C} */
static const asi_nvvars_guid_t  kGlobalGuid = {
  { 0x61u, 0xDFu, 0xE4u, 0x8Bu, 0xCAu, 0x93u, 0xD2u, 0x11u,
    0xAAu, 0x0Du, 0x00u, 0xE0u, 0x98u, 0x03u, 0x2Bu, 0x8Cu }
};

/* Microsoft/Windows custom UEFI vendor GUID example */
static const asi_nvvars_guid_t  kMsVendorGuid = {
  { 0xBDu, 0x9Au, 0xFAu, 0x77u, 0x59u, 0x03u, 0x32u, 0x4Du,
    0xBDu, 0x60u, 0x28u, 0xF4u, 0xE7u, 0x8Fu, 0x78u, 0x4Bu }
};

static const asi_nvvars_guid_t  kCustomGuid = {
  { 0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u,
    0x90u, 0xA0u, 0xB0u, 0xC0u, 0xD0u, 0xE0u, 0xF0u, 0x01u }
};

static const uint32_t  kAttrNvBsRt =
  ASI_EFI_VAR_NON_VOLATILE | ASI_EFI_VAR_BOOTSERVICE_ACCESS | ASI_EFI_VAR_RUNTIME_ACCESS;
static const uint32_t  kAttrVolBsRt =
  ASI_EFI_VAR_BOOTSERVICE_ACCESS | ASI_EFI_VAR_RUNTIME_ACCESS;

static uint32_t
ascii_to_u16 (
  const char  *ascii,
  uint16_t    *out,
  size_t      out_cap_chars
  )
{
  size_t  n;
  size_t  i;

  n = strlen (ascii);
  if (n + 1u > out_cap_chars) {
    abort ();
  }

  for (i = 0u; i <= n; i++) {
    out[i] = (uint16_t)(uint8_t)ascii[i];
  }

  return (uint32_t)((n + 1u) * 2u);
}

static void
write_le32_raw (
  uint8_t   *p,
  uint32_t  v
  )
{
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

typedef struct {
  asi_nvvars_guid_t  guid;
  uint32_t           attributes;
  uint16_t           name[256];
  uint32_t           name_bytes;
  uint8_t            data[256];
  uint32_t           data_size;
} captured_var_t;

typedef struct {
  captured_var_t  items[32];
  uint32_t        count;
} capture_ctx_t;

static bool
capture_visitor (
  const asi_nvvars_record_t  *rec,
  void                       *ctx
  )
{
  capture_ctx_t   *cap;
  captured_var_t  *dst;

  cap = (capture_ctx_t *)ctx;
  if (cap->count >= 32u) {
    return false;
  }

  dst             = &cap->items[cap->count++];
  dst->guid       = rec->vendor_guid;
  dst->attributes = rec->attributes;
  dst->name_bytes = rec->name_bytes;
  memcpy (dst->name, rec->name, rec->name_bytes);
  dst->data_size = rec->data_size;
  if (rec->data_size <= sizeof (dst->data)) {
    memcpy (dst->data, rec->data, rec->data_size);
  }

  return true;
}

static bool
count_only_visitor (
  const asi_nvvars_record_t  *rec,
  void                       *ctx
  )
{
  uint32_t  *cnt;

  (void)rec;
  cnt = (uint32_t *)ctx;
  (*cnt)++;
  return true;
}

/* -------------------------------------------------------------------------- */
/* Test 1: Canonical IEEE 802.3 CRC-32 vectors                                */
/* -------------------------------------------------------------------------- */
static void
test_crc32_vectors (
  void
  )
{
  static const uint8_t  vec[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };

  EXPECT_EQ_U32 (asi_nvvars_crc32 (vec, 0u), 0x00000000u);
  EXPECT_EQ_U32 (asi_nvvars_crc32 (vec, sizeof (vec)), 0xCBF43926u);
  EXPECT_EQ_U32 (asi_nvvars_crc32 (NULL, 0u), 0x00000000u);
}

/* -------------------------------------------------------------------------- */
/* Test 2: Full round-trip serialization & deserialization                    */
/* -------------------------------------------------------------------------- */
static void
test_serialize_deserialize_roundtrip (
  void
  )
{
  uint16_t             n_boot_order[32];
  uint16_t             n_boot0000[32];
  uint16_t             n_boot_next[32];
  uint16_t             n_win_upd[32];
  static const uint8_t d_boot_order[] = { 0x00u, 0x00u, 0x01u, 0x00u };
  static const uint8_t d_boot0000[]   = { 0x01u, 0x00u, 0x00u, 0x00u, 0x10u, 0x00u, 'W', 0, 'i', 0, 'n', 0, 0, 0 };
  static const uint8_t d_boot_next[]  = { 0x01u, 0x00u };
  static const uint8_t d_win_upd[]    = { 0xDEu, 0xADu, 0xBEu, 0xEFu, 0x42u };

  asi_nvvars_record_t       recs[4];
  uint8_t                   buf[4096];
  size_t                    out_len;
  uint32_t                  out_crc;
  asi_nvvars_header_info_t  hdr;
  capture_ctx_t             cap;
  uint32_t                  replayed;
  asi_nvvars_status_t       st;

  recs[0].vendor_guid = kGlobalGuid;
  recs[0].attributes  = kAttrNvBsRt;
  recs[0].name        = n_boot_order;
  recs[0].name_bytes  = ascii_to_u16 ("BootOrder", n_boot_order, 32u);
  recs[0].data        = d_boot_order;
  recs[0].data_size   = sizeof (d_boot_order);

  recs[1].vendor_guid = kGlobalGuid;
  recs[1].attributes  = kAttrNvBsRt;
  recs[1].name        = n_boot0000;
  recs[1].name_bytes  = ascii_to_u16 ("Boot0000", n_boot0000, 32u);
  recs[1].data        = d_boot0000;
  recs[1].data_size   = sizeof (d_boot0000);

  recs[2].vendor_guid = kGlobalGuid;
  recs[2].attributes  = kAttrNvBsRt;
  recs[2].name        = n_boot_next;
  recs[2].name_bytes  = ascii_to_u16 ("BootNext", n_boot_next, 32u);
  recs[2].data        = d_boot_next;
  recs[2].data_size   = sizeof (d_boot_next);

  recs[3].vendor_guid = kMsVendorGuid;
  recs[3].attributes  = kAttrNvBsRt;
  recs[3].name        = n_win_upd;
  recs[3].name_bytes  = ascii_to_u16 ("WindowsUpdateState", n_win_upd, 32u);
  recs[3].data        = d_win_upd;
  recs[3].data_size   = sizeof (d_win_upd);

  out_len = 0u;
  out_crc = 0u;
  st      = asi_nvvars_serialize (recs, 4u, buf, sizeof (buf), &out_len, &out_crc);
  EXPECT_EQ_U32 (st, ASI_NVVARS_OK);
  EXPECT_TRUE (out_len > ASI_NVVARS_HEADER_SIZE);
  EXPECT_TRUE (memcmp (buf, "ASINV01\0", 8u) == 0);

  st = asi_nvvars_validate (buf, out_len, &hdr);
  EXPECT_EQ_U32 (st, ASI_NVVARS_OK);
  EXPECT_EQ_U32 (hdr.version, ASI_NVVARS_VERSION);
  EXPECT_EQ_U32 (hdr.record_count, 4u);
  EXPECT_EQ_U32 (hdr.payload_size, (uint32_t)(out_len - ASI_NVVARS_HEADER_SIZE));
  EXPECT_EQ_U32 (hdr.payload_crc32, out_crc);

  memset (&cap, 0, sizeof (cap));
  replayed = 0u;
  st       = asi_nvvars_deserialize (buf, out_len, capture_visitor, &cap, &replayed);
  EXPECT_EQ_U32 (st, ASI_NVVARS_OK);
  EXPECT_EQ_U32 (replayed, 4u);
  EXPECT_EQ_U32 (cap.count, 4u);

  /* Canonical order: kGlobalGuid (0x61...) sorts before kMsVendorGuid (0xBD...),
     and within kGlobalGuid: "Boot0000" < "BootNext" < "BootOrder". */
  EXPECT_TRUE (memcmp (cap.items[0].guid.bytes, kGlobalGuid.bytes, 16u) == 0);
  EXPECT_EQ_U32 (cap.items[0].data_size, sizeof (d_boot0000));
  EXPECT_TRUE (memcmp (cap.items[0].data, d_boot0000, sizeof (d_boot0000)) == 0);

  EXPECT_EQ_U32 (cap.items[1].data_size, sizeof (d_boot_next));
  EXPECT_TRUE (memcmp (cap.items[1].data, d_boot_next, sizeof (d_boot_next)) == 0);

  EXPECT_EQ_U32 (cap.items[2].data_size, sizeof (d_boot_order));
  EXPECT_TRUE (memcmp (cap.items[2].data, d_boot_order, sizeof (d_boot_order)) == 0);

  EXPECT_TRUE (memcmp (cap.items[3].guid.bytes, kMsVendorGuid.bytes, 16u) == 0);
  EXPECT_EQ_U32 (cap.items[3].data_size, sizeof (d_win_upd));
  EXPECT_TRUE (memcmp (cap.items[3].data, d_win_upd, sizeof (d_win_upd)) == 0);
}

/* -------------------------------------------------------------------------- */
/* Test 3: Empty store round-trip                                             */
/* -------------------------------------------------------------------------- */
static void
test_empty_store (
  void
  )
{
  uint8_t                   buf[64];
  size_t                    out_len;
  uint32_t                  out_crc;
  asi_nvvars_header_info_t  hdr;
  uint32_t                  visited;
  uint32_t                  replayed;
  asi_nvvars_status_t       st;

  st = asi_nvvars_serialize (NULL, 0u, buf, sizeof (buf), &out_len, &out_crc);
  EXPECT_EQ_U32 (st, ASI_NVVARS_OK);
  EXPECT_EQ_U32 ((uint32_t)out_len, ASI_NVVARS_HEADER_SIZE);
  EXPECT_EQ_U32 (out_crc, 0u);

  st = asi_nvvars_validate (buf, out_len, &hdr);
  EXPECT_EQ_U32 (st, ASI_NVVARS_OK);
  EXPECT_EQ_U32 (hdr.record_count, 0u);
  EXPECT_EQ_U32 (hdr.payload_size, 0u);

  visited  = 0u;
  replayed = 99u;
  st       = asi_nvvars_deserialize (buf, out_len, count_only_visitor, &visited, &replayed);
  EXPECT_EQ_U32 (st, ASI_NVVARS_OK);
  EXPECT_EQ_U32 (visited, 0u);
  EXPECT_EQ_U32 (replayed, 0u);
}

/* -------------------------------------------------------------------------- */
/* Test 4: Variable filtering (save-time and load-time)                       */
/* -------------------------------------------------------------------------- */
static void
test_variable_filtering (
  void
  )
{
  static const char *const  excluded[] = {
    "ConIn", "ConOut", "ErrOut",
    "ConInDev", "ConOutDev", "ErrOutDev",
    "LangCodes", "PlatformLangCodes",
    "OsIndicationsSupported", "BootOptionSupport", "BootCurrent",
    "HwErrRecSupport", "SetupMode", "SecureBoot",
    "SignatureSupport", "VendorKeys",
    "PKDefault", "KEKDefault", "dbDefault", "dbxDefault", "dbtDefault"
  };

  uint16_t  name_buf[300];
  size_t    i;

  for (i = 0u; i < sizeof (excluded) / sizeof (excluded[0]); i++) {
    uint32_t  nb;

    nb = ascii_to_u16 (excluded[i], name_buf, 300u);
    /* Excluded under EFI_GLOBAL_VARIABLE */
    EXPECT_TRUE (!asi_nvvars_should_persist (name_buf, nb, &kGlobalGuid, kAttrNvBsRt, 16u));
    /* Allowed under a custom non-global vendor GUID */
    EXPECT_TRUE (asi_nvvars_should_persist (name_buf, nb, &kCustomGuid, kAttrNvBsRt, 16u));
  }

  /* Persistable global variables */
  {
    uint32_t  nb = ascii_to_u16 ("BootOrder", name_buf, 300u);
    EXPECT_TRUE (asi_nvvars_should_persist (name_buf, nb, &kGlobalGuid, kAttrNvBsRt, 4u));
    /* Volatile-only rejected */
    EXPECT_TRUE (!asi_nvvars_should_persist (name_buf, nb, &kGlobalGuid, kAttrVolBsRt, 4u));
    /* Missing BS_ACCESS rejected */
    EXPECT_TRUE (!asi_nvvars_should_persist (name_buf, nb, &kGlobalGuid, ASI_EFI_VAR_NON_VOLATILE, 4u));
    /* APPEND_WRITE rejected */
    EXPECT_TRUE (!asi_nvvars_should_persist (name_buf, nb, &kGlobalGuid, kAttrNvBsRt | ASI_EFI_VAR_APPEND_WRITE, 4u));
    /* Empty and >64 KiB rejected; exact 64 KiB accepted */
    EXPECT_TRUE (!asi_nvvars_should_persist (name_buf, nb, &kGlobalGuid, kAttrNvBsRt, 0u));
    EXPECT_TRUE (asi_nvvars_should_persist (name_buf, nb, &kGlobalGuid, kAttrNvBsRt, ASI_NVVARS_MAX_VAR_DATA_SIZE));
    EXPECT_TRUE (!asi_nvvars_should_persist (name_buf, nb, &kGlobalGuid, kAttrNvBsRt, ASI_NVVARS_MAX_VAR_DATA_SIZE + 1u));
  }

  /* Invalid name edge cases */
  name_buf[0] = 0u;
  EXPECT_TRUE (!asi_nvvars_is_valid_name (name_buf, 2u)); /* empty string */
  name_buf[0] = 'A';
  name_buf[1] = 'B'; /* missing NUL */
  EXPECT_TRUE (!asi_nvvars_is_valid_name (name_buf, 4u));
  name_buf[0] = 'A';
  name_buf[1] = 0u;
  name_buf[2] = 'B';
  name_buf[3] = 0u; /* embedded NUL */
  EXPECT_TRUE (!asi_nvvars_is_valid_name (name_buf, 8u));
  EXPECT_TRUE (!asi_nvvars_is_valid_name (name_buf, 5u)); /* odd bytes */

  /* Save-time filtering drops volatile & ConOut while keeping BootOrder */
  {
    uint16_t             n_conout[16];
    uint16_t             n_vol[16];
    uint16_t             n_ok[16];
    static const uint8_t d1[4] = { 1, 2, 3, 4 };
    asi_nvvars_record_t  recs[3];
    uint8_t              buf[512];
    size_t               out_len;
    uint32_t             out_crc;
    asi_nvvars_header_info_t hdr;

    recs[0] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_conout, ascii_to_u16 ("ConOut", n_conout, 16u), d1, 4u };
    recs[1] = (asi_nvvars_record_t){ kMsVendorGuid, kAttrVolBsRt, n_vol, ascii_to_u16 ("Ephemeral", n_vol, 16u), d1, 4u };
    recs[2] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_ok, ascii_to_u16 ("BootOrder", n_ok, 16u), d1, 4u };

    EXPECT_EQ_U32 (asi_nvvars_serialize (recs, 3u, buf, sizeof (buf), &out_len, &out_crc), ASI_NVVARS_OK);
    EXPECT_EQ_U32 (asi_nvvars_validate (buf, out_len, &hdr), ASI_NVVARS_OK);
    EXPECT_EQ_U32 (hdr.record_count, 1u);
  }

  /* Load-time filtering skips an injected ConOut record even with valid CRC */
  {
    uint8_t   crafted[256];
    uint8_t   *p;
    uint32_t  payload_sz;
    uint32_t  crc;
    uint32_t  visited = 0u;
    uint32_t  replayed = 0u;
    uint16_t  n_conout[16];
    uint16_t  n_boot[16];
    uint32_t  nb_conout = ascii_to_u16 ("ConOut", n_conout, 16u);
    uint32_t  nb_boot   = ascii_to_u16 ("BootNext", n_boot, 16u);

    p = crafted + ASI_NVVARS_HEADER_SIZE;
    /* Record 0: ConOut (NV|BS|RT under EFI_GLOBAL_VARIABLE) */
    memcpy (p, kGlobalGuid.bytes, 16u);
    write_le32_raw (p + 16u, kAttrNvBsRt);
    write_le32_raw (p + 20u, nb_conout);
    write_le32_raw (p + 24u, 2u);
    p += 28u;
    memcpy (p, n_conout, nb_conout);
    p += nb_conout;
    p[0] = 0xAAu;
    p[1] = 0xBBu;
    p += 2u;

    /* Record 1: BootNext (NV|BS|RT under EFI_GLOBAL_VARIABLE) */
    memcpy (p, kGlobalGuid.bytes, 16u);
    write_le32_raw (p + 16u, kAttrNvBsRt);
    write_le32_raw (p + 20u, nb_boot);
    write_le32_raw (p + 24u, 2u);
    p += 28u;
    memcpy (p, n_boot, nb_boot);
    p += nb_boot;
    p[0] = 0x02u;
    p[1] = 0x00u;
    p += 2u;

    payload_sz = (uint32_t)((size_t)(p - crafted) - ASI_NVVARS_HEADER_SIZE);
    crc        = asi_nvvars_crc32 (crafted + ASI_NVVARS_HEADER_SIZE, payload_sz);
    memcpy (crafted, "ASINV01\0", 8u);
    write_le32_raw (crafted + 8u, ASI_NVVARS_VERSION);
    write_le32_raw (crafted + 12u, 2u);
    write_le32_raw (crafted + 16u, payload_sz);
    write_le32_raw (crafted + 20u, crc);

    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (crafted, ASI_NVVARS_HEADER_SIZE + payload_sz, count_only_visitor, &visited, &replayed),
      ASI_NVVARS_OK
      );
    EXPECT_EQ_U32 (visited, 1u);
    EXPECT_EQ_U32 (replayed, 1u);
  }
}

/* -------------------------------------------------------------------------- */
/* Test 5: CRC-32 corruption, bad magic, bad version, bad record count        */
/* -------------------------------------------------------------------------- */
static void
test_corruption_rejection (
  void
  )
{
  uint16_t             n1[16];
  uint16_t             n2[16];
  static const uint8_t d1[] = { 0x00u, 0x00u };
  static const uint8_t d2[] = { 0x11u, 0x22u, 0x33u, 0x44u };
  asi_nvvars_record_t  recs[2];
  uint8_t              buf[512];
  uint8_t              corrupt[512];
  size_t               out_len;
  uint32_t             out_crc;
  size_t               pos;

  recs[0] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n1, ascii_to_u16 ("BootOrder", n1, 16u), d1, sizeof (d1) };
  recs[1] = (asi_nvvars_record_t){ kMsVendorGuid, kAttrNvBsRt, n2, ascii_to_u16 ("SetupFlag", n2, 16u), d2, sizeof (d2) };
  EXPECT_EQ_U32 (asi_nvvars_serialize (recs, 2u, buf, sizeof (buf), &out_len, &out_crc), ASI_NVVARS_OK);

  /* Every single payload byte flip must trigger ASI_NVVARS_ERR_BAD_CRC & 0 callbacks */
  for (pos = ASI_NVVARS_HEADER_SIZE; pos < out_len; pos++) {
    uint32_t  visited = 0u;

    memcpy (corrupt, buf, out_len);
    corrupt[pos] ^= 0x01u;
    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (corrupt, out_len, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_BAD_CRC
      );
    EXPECT_EQ_U32 (visited, 0u);
  }

  /* Corrupt CRC field itself */
  {
    uint32_t  visited = 0u;
    memcpy (corrupt, buf, out_len);
    corrupt[20] ^= 0x80u;
    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (corrupt, out_len, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_BAD_CRC
      );
    EXPECT_EQ_U32 (visited, 0u);
  }

  /* Bad magic */
  {
    uint32_t  visited = 0u;
    memcpy (corrupt, buf, out_len);
    corrupt[0] = 'X';
    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (corrupt, out_len, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_BAD_MAGIC
      );
    EXPECT_EQ_U32 (visited, 0u);
  }

  /* Bad version */
  {
    uint32_t  visited = 0u;
    memcpy (corrupt, buf, out_len);
    write_le32_raw (corrupt + 8u, 2u);
    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (corrupt, out_len, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_BAD_VERSION
      );
    EXPECT_EQ_U32 (visited, 0u);
  }

  /* RecordCount mismatch (too low -> leftover bytes, too high -> truncated) */
  {
    uint32_t  visited = 0u;
    memcpy (corrupt, buf, out_len);
    write_le32_raw (corrupt + 12u, 1u);
    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (corrupt, out_len, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_TRUNCATED
      );
    EXPECT_EQ_U32 (visited, 0u);

    memcpy (corrupt, buf, out_len);
    write_le32_raw (corrupt + 12u, 3u);
    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (corrupt, out_len, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_TRUNCATED
      );
    EXPECT_EQ_U32 (visited, 0u);
  }
}

/* -------------------------------------------------------------------------- */
/* Test 6: Truncated files & trailing garbage rejection                       */
/* -------------------------------------------------------------------------- */
static void
test_truncated_and_trailing_rejection (
  void
  )
{
  uint16_t             n1[16];
  static const uint8_t d1[] = { 0xAAu, 0xBBu, 0xCCu };
  asi_nvvars_record_t  rec;
  uint8_t              buf[256];
  size_t               out_len;
  uint32_t             out_crc;
  size_t               trunc_len;

  rec = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n1, ascii_to_u16 ("Timeout", n1, 16u), d1, sizeof (d1) };
  EXPECT_EQ_U32 (asi_nvvars_serialize (&rec, 1u, buf, sizeof (buf), &out_len, &out_crc), ASI_NVVARS_OK);

  /* Every truncated length from 0 .. out_len - 1 must fail cleanly with 0 callbacks */
  for (trunc_len = 0u; trunc_len < out_len; trunc_len++) {
    uint32_t  visited = 0u;

    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (buf, trunc_len, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_TRUNCATED
      );
    EXPECT_EQ_U32 (visited, 0u);
  }

  /* Trailing extra byte must fail */
  buf[out_len] = 0x00u;
  {
    uint32_t  visited = 0u;
    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (buf, out_len + 1u, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_TRUNCATED
      );
    EXPECT_EQ_U32 (visited, 0u);
  }
}

/* -------------------------------------------------------------------------- */
/* Test 7: Canonical ordering & unchanged-skip logic                          */
/* -------------------------------------------------------------------------- */
static void
test_unchanged_skip_and_canonical_order (
  void
  )
{
  uint16_t             n_a[16];
  uint16_t             n_b[16];
  uint16_t             n_c[16];
  static const uint8_t d_a[]  = { 0x01u, 0x02u };
  static const uint8_t d_b[]  = { 0x03u, 0x04u, 0x05u };
  static const uint8_t d_c[]  = { 0x06u };
  static const uint8_t d_b2[] = { 0x03u, 0xFFu, 0x05u };

  asi_nvvars_record_t  order1[3];
  asi_nvvars_record_t  order2[3];
  asi_nvvars_record_t  modified[3];

  uint8_t              buf1[512];
  uint8_t              buf2[512];
  uint8_t              buf3[512];
  size_t               len1, len2, len3;
  uint32_t             crc1, crc2, crc3;

  order1[0] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_a, ascii_to_u16 ("BootOrder", n_a, 16u), d_a, sizeof (d_a) };
  order1[1] = (asi_nvvars_record_t){ kMsVendorGuid, kAttrNvBsRt, n_b, ascii_to_u16 ("WinVar", n_b, 16u), d_b, sizeof (d_b) };
  order1[2] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_c, ascii_to_u16 ("Boot0000", n_c, 16u), d_c, sizeof (d_c) };

  /* Reversed / permuted order representing different GetNextVariableName order */
  order2[0] = order1[2];
  order2[1] = order1[0];
  order2[2] = order1[1];

  EXPECT_EQ_U32 (asi_nvvars_serialize (order1, 3u, buf1, sizeof (buf1), &len1, &crc1), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_serialize (order2, 3u, buf2, sizeof (buf2), &len2, &crc2), ASI_NVVARS_OK);

  /* Must be byte-for-byte identical -> skip ESP write! */
  EXPECT_EQ_U32 ((uint32_t)len1, (uint32_t)len2);
  EXPECT_EQ_U32 (crc1, crc2);
  EXPECT_TRUE (asi_nvvars_buffers_equal (buf1, len1, crc1, buf2, len2, crc2));

  /* Mutate a single byte in WinVar -> must detect change and require write! */
  modified[0]      = order1[0];
  modified[1]      = order1[1];
  modified[2]      = order1[2];
  modified[1].data = d_b2;
  EXPECT_EQ_U32 (asi_nvvars_serialize (modified, 3u, buf3, sizeof (buf3), &len3, &crc3), ASI_NVVARS_OK);
  EXPECT_TRUE (!asi_nvvars_buffers_equal (buf1, len1, crc1, buf3, len3, crc3));
}

/* -------------------------------------------------------------------------- */
/* Test 8: 256 KiB total store cap enforcement                                */
/* -------------------------------------------------------------------------- */
static void
test_store_cap_enforcement (
  void
  )
{
  uint8_t              *big_payload;
  uint8_t              *out_buf;
  uint16_t             names[5][16];
  asi_nvvars_record_t  recs[5];
  size_t               out_len;
  uint32_t             out_crc;
  uint32_t             visited;
  int                  i;

  big_payload = (uint8_t *)malloc (60u * 1024u);
  out_buf     = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE + 64u);
  EXPECT_TRUE ((big_payload != NULL) && (out_buf != NULL));
  memset (big_payload, 0x5Au, 60u * 1024u);

  for (i = 0; i < 5; i++) {
    char  tmp[16];
    snprintf (tmp, sizeof (tmp), "BigVar%d", i);
    recs[i].vendor_guid = kCustomGuid;
    recs[i].attributes  = kAttrNvBsRt;
    recs[i].name        = names[i];
    recs[i].name_bytes  = ascii_to_u16 (tmp, names[i], 16u);
    recs[i].data        = big_payload;
    recs[i].data_size   = 60u * 1024u;
  }

  /* 5 * 60 KiB = 300 KiB > 256 KiB cap -> must reject with TOO_LARGE */
  EXPECT_EQ_U32 (
    asi_nvvars_serialize (recs, 5u, out_buf, ASI_NVVARS_MAX_STORE_SIZE + 64u, &out_len, &out_crc),
    ASI_NVVARS_ERR_TOO_LARGE
    );

  /* 3 * 60 KiB = 180 KiB <= 256 KiB cap -> must succeed & validate */
  EXPECT_EQ_U32 (
    asi_nvvars_serialize (recs, 3u, out_buf, ASI_NVVARS_MAX_STORE_SIZE, &out_len, &out_crc),
    ASI_NVVARS_OK
    );
  visited = 0u;
  EXPECT_EQ_U32 (
    asi_nvvars_deserialize (out_buf, out_len, count_only_visitor, &visited, NULL),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U32 (visited, 3u);

  /* Over-cap file buffer must be rejected by validator */
  EXPECT_EQ_U32 (
    asi_nvvars_validate (out_buf, ASI_NVVARS_MAX_STORE_SIZE + 1u, NULL),
    ASI_NVVARS_ERR_TOO_LARGE
    );

  free (big_payload);
  free (out_buf);
}

int
main (
  void
  )
{
  RUN_TEST (test_crc32_vectors);
  RUN_TEST (test_serialize_deserialize_roundtrip);
  RUN_TEST (test_empty_store);
  RUN_TEST (test_variable_filtering);
  RUN_TEST (test_corruption_rejection);
  RUN_TEST (test_truncated_and_trailing_rejection);
  RUN_TEST (test_unchanged_skip_and_canonical_order);
  RUN_TEST (test_store_cap_enforcement);

  printf("\n=== AsiWinNvVarsFormat host unit tests: %d run, %d failed ===\n",
         g_tests_run, g_tests_failed);
  return (g_tests_failed == 0) ? 0 : 1;
}
