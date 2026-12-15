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

#define EXPECT_EQ_U64(actual, expected)                                         \
  do {                                                                          \
    uint64_t  _a = (uint64_t)(actual);                                          \
    uint64_t  _e = (uint64_t)(expected);                                        \
    if (_a != _e) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s == 0x%llx, expected 0x%llx\n",            \
              __FILE__, __LINE__, #actual,                                      \
              (unsigned long long)_a, (unsigned long long)_e);                  \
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

/* EFI_IMAGE_SECURITY_DATABASE_GUID = {D719B2CB-3D3A-4596-A3BC-DAD00E67656F} */
static const asi_nvvars_guid_t  kImageSecurityDbGuid = {
  { 0xCBu, 0xB2u, 0x19u, 0xD7u, 0x3Au, 0x3Du, 0x96u, 0x45u,
    0xA3u, 0xBCu, 0xDAu, 0xD0u, 0x0Eu, 0x67u, 0x65u, 0x6Fu }
};

static const asi_nvvars_guid_t  kCustomGuid = {
  { 0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u,
    0x90u, 0xA0u, 0xB0u, 0xC0u, 0xD0u, 0xE0u, 0xF0u, 0x01u }
};

static const uint32_t  kAttrNvBsRt =
  ASI_EFI_VAR_NON_VOLATILE | ASI_EFI_VAR_BOOTSERVICE_ACCESS | ASI_EFI_VAR_RUNTIME_ACCESS;
static const uint32_t  kAttrNvBsRtTimeAuth =
  ASI_EFI_VAR_NON_VOLATILE | ASI_EFI_VAR_BOOTSERVICE_ACCESS |
  ASI_EFI_VAR_RUNTIME_ACCESS | ASI_EFI_VAR_TIME_BASED_AUTH_WRITE;
static const uint32_t  kAttrNvBsRtMonoAuth =
  ASI_EFI_VAR_NON_VOLATILE | ASI_EFI_VAR_BOOTSERVICE_ACCESS |
  ASI_EFI_VAR_RUNTIME_ACCESS | ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS;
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
  asi_nvvars_guid_t       guid;
  uint32_t                attributes;
  uint16_t                name[256];
  uint32_t                name_bytes;
  uint8_t                 data[256];
  uint32_t                data_size;
  asi_nvvars_auth_meta_t  auth_meta;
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
  dst->auth_meta = rec->auth_meta;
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

  memset (recs, 0, sizeof (recs));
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
  EXPECT_TRUE (memcmp (buf, "ASINV02\0", 8u) == 0);

  st = asi_nvvars_validate (buf, out_len, &hdr);
  EXPECT_EQ_U32 (st, ASI_NVVARS_OK);
  EXPECT_EQ_U32 (hdr.version, ASI_NVVARS_VERSION_V2);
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

    recs[0] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_conout, ascii_to_u16 ("ConOut", n_conout, 16u), d1, 4u, { 0 } };
    recs[1] = (asi_nvvars_record_t){ kMsVendorGuid, kAttrVolBsRt, n_vol, ascii_to_u16 ("Ephemeral", n_vol, 16u), d1, 4u, { 0 } };
    recs[2] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_ok, ascii_to_u16 ("BootOrder", n_ok, 16u), d1, 4u, { 0 } };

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
    write_le32_raw (crafted + 8u, ASI_NVVARS_VERSION_V1);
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

  recs[0] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n1, ascii_to_u16 ("BootOrder", n1, 16u), d1, sizeof (d1), { 0 } };
  recs[1] = (asi_nvvars_record_t){ kMsVendorGuid, kAttrNvBsRt, n2, ascii_to_u16 ("SetupFlag", n2, 16u), d2, sizeof (d2), { 0 } };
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

  /* Bad version (mismatched v1 in ASINV02 and unknown v3) */
  {
    uint32_t  visited = 0u;
    memcpy (corrupt, buf, out_len);
    write_le32_raw (corrupt + 8u, 1u);
    EXPECT_EQ_U32 (
      asi_nvvars_deserialize (corrupt, out_len, count_only_visitor, &visited, NULL),
      ASI_NVVARS_ERR_BAD_VERSION
      );
    EXPECT_EQ_U32 (visited, 0u);

    memcpy (corrupt, buf, out_len);
    write_le32_raw (corrupt + 8u, 3u);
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

  rec = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n1, ascii_to_u16 ("Timeout", n1, 16u), d1, sizeof (d1), { 0 } };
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

  order1[0] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_a, ascii_to_u16 ("BootOrder", n_a, 16u), d_a, sizeof (d_a), { 0 } };
  order1[1] = (asi_nvvars_record_t){ kMsVendorGuid, kAttrNvBsRt, n_b, ascii_to_u16 ("WinVar", n_b, 16u), d_b, sizeof (d_b), { 0 } };
  order1[2] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_c, ascii_to_u16 ("Boot0000", n_c, 16u), d_c, sizeof (d_c), { 0 } };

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
/* Test 8: 512 KiB total store cap enforcement                                */
/* -------------------------------------------------------------------------- */
static void
test_store_cap_enforcement (
  void
  )
{
  uint8_t              *big_payload;
  uint8_t              *out_buf;
  uint16_t             names[9][16];
  asi_nvvars_record_t  recs[9];
  size_t               out_len;
  uint32_t             out_crc;
  uint32_t             visited;
  int                  i;

  big_payload = (uint8_t *)malloc (60u * 1024u);
  out_buf     = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE + 64u);
  EXPECT_TRUE ((big_payload != NULL) && (out_buf != NULL));
  memset (big_payload, 0x5Au, 60u * 1024u);
  memset (recs, 0, sizeof (recs));

  for (i = 0; i < 9; i++) {
    char  tmp[16];
    snprintf (tmp, sizeof (tmp), "BigVar%d", i);
    recs[i].vendor_guid = kCustomGuid;
    recs[i].attributes  = kAttrNvBsRt;
    recs[i].name        = names[i];
    recs[i].name_bytes  = ascii_to_u16 (tmp, names[i], 16u);
    recs[i].data        = big_payload;
    recs[i].data_size   = 60u * 1024u;
  }

  /* 9 * 60 KiB = 540 KiB > 512 KiB cap -> must reject with TOO_LARGE */
  EXPECT_EQ_U32 (
    asi_nvvars_serialize (recs, 9u, out_buf, ASI_NVVARS_MAX_STORE_SIZE + 64u, &out_len, &out_crc),
    ASI_NVVARS_ERR_TOO_LARGE
    );

  /* 8 * 60 KiB = 480 KiB <= 512 KiB cap -> must succeed & validate */
  EXPECT_EQ_U32 (
    asi_nvvars_serialize (recs, 8u, out_buf, ASI_NVVARS_MAX_STORE_SIZE, &out_len, &out_crc),
    ASI_NVVARS_OK
    );
  visited = 0u;
  EXPECT_EQ_U32 (
    asi_nvvars_deserialize (out_buf, out_len, count_only_visitor, &visited, NULL),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U32 (visited, 8u);

  /* Over-cap file buffer must be rejected by validator */
  EXPECT_EQ_U32 (
    asi_nvvars_validate (out_buf, ASI_NVVARS_MAX_STORE_SIZE + 1u, NULL),
    ASI_NVVARS_ERR_TOO_LARGE
    );

  free (big_payload);
  free (out_buf);
}

/* -------------------------------------------------------------------------- */
/* Test 9: Runtime SetVariable serialization, monotonic sequence & EL2 flush  */
/* -------------------------------------------------------------------------- */
static void
test_runtime_set_variable_and_mailbox_sequence (
  void
  )
{
  asi_nvvars_rt_store_t   *store;
  uint8_t                 *mbox;
  uint8_t                 *work;
  uint16_t                n_var1[32];
  uint16_t                n_var2[32];
  uint32_t                nb1;
  uint32_t                nb2;
  static const uint8_t    d1[]  = { 0x01u, 0x02u, 0x03u, 0x04u };
  static const uint8_t    d1b[] = { 0xAAu, 0xBBu, 0xCCu, 0xDDu };
  static const uint8_t    d2[]  = { 0x10u, 0x20u };
  bool                    changed;
  uint64_t                seq;
  uint64_t                dirty_seq;
  asi_nvvars_mbox_info_t  info;

  store = (asi_nvvars_rt_store_t *)malloc (sizeof (*store));
  mbox  = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  work  = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  EXPECT_TRUE ((store != NULL) && (mbox != NULL) && (work != NULL));

  asi_nvvars_rt_store_init (store);
  EXPECT_EQ_U32 (asi_nvvars_mbox_init (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (info.sequence, 0u);
  EXPECT_EQ_U32 (info.flags, 0u);
  EXPECT_EQ_U32 (info.blob_hdr.record_count, 0u);
  EXPECT_TRUE (!asi_nvvars_mbox_is_dirty (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, NULL));

  nb1 = ascii_to_u16 ("RuntimeVarA", n_var1, 32u);
  nb2 = ascii_to_u16 ("RuntimeVarB", n_var2, 32u);

  /* Commit 1: runtime create */
  changed = false;
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_var1, nb1, &kCustomGuid, kAttrNvBsRt, d1, sizeof (d1), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);
  seq = 0u;
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, &seq),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U64 (seq, 1u);
  EXPECT_TRUE (asi_nvvars_mbox_is_dirty (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &dirty_seq));
  EXPECT_EQ_U64 (dirty_seq, 1u);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (info.sequence, 1u);
  EXPECT_EQ_U64 (info.commit_count, 1u);
  EXPECT_EQ_U64 (info.last_flush_seq, 0u);
  EXPECT_TRUE ((info.flags & (ASI_NVVARS_MBOX_FLAG_DIRTY | ASI_NVVARS_MBOX_FLAG_RUNTIME_WRITE)) ==
               (ASI_NVVARS_MBOX_FLAG_DIRTY | ASI_NVVARS_MBOX_FLAG_RUNTIME_WRITE));
  EXPECT_EQ_U32 (info.blob_hdr.record_count, 1u);

  /* Identical write must be a clean no-op (changed == false) */
  changed = true;
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_var1, nb1, &kCustomGuid, kAttrNvBsRt, d1, sizeof (d1), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (!changed);

  /* Simulate EL2 HVC OP_FLUSH ack for seq=1 */
  EXPECT_EQ_U32 (asi_nvvars_mbox_mark_flushed (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, 2u), ASI_NVVARS_ERR_INVALID_ARG);
  EXPECT_EQ_U32 (asi_nvvars_mbox_mark_flushed (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, 1u), ASI_NVVARS_OK);
  EXPECT_TRUE (!asi_nvvars_mbox_is_dirty (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, NULL));
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (info.last_flush_seq, 1u);
  EXPECT_TRUE ((info.flags & ASI_NVVARS_MBOX_FLAG_EL2_SYNCED) != 0u);

  /* Commit 2 & 3: update VarA and add VarB -> sequence strictly increases 1 -> 2 -> 3 */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_var1, nb1, &kCustomGuid, kAttrNvBsRt, d1b, sizeof (d1b), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, &seq),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U64 (seq, 2u);

  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_var2, nb2, &kMsVendorGuid, kAttrNvBsRt, d2, sizeof (d2), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, &seq),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U64 (seq, 3u);

  /* Stale flush sequence (< last_flush_seq=1) rejected; partial seq=2 keeps DIRTY; seq=3 clears DIRTY */
  EXPECT_EQ_U32 (asi_nvvars_mbox_mark_flushed (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, 0u), ASI_NVVARS_ERR_INVALID_ARG);
  EXPECT_EQ_U32 (asi_nvvars_mbox_mark_flushed (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, 2u), ASI_NVVARS_OK);
  EXPECT_TRUE (asi_nvvars_mbox_is_dirty (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &dirty_seq));
  EXPECT_EQ_U64 (dirty_seq, 3u);
  EXPECT_EQ_U32 (asi_nvvars_mbox_mark_flushed (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, 3u), ASI_NVVARS_OK);
  EXPECT_TRUE (!asi_nvvars_mbox_is_dirty (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, NULL));

  /* Monotonic sequence wrap guard (UINT64_MAX must fail cleanly without corrupting mailbox) */
  store->sequence = UINT64_MAX;
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, &seq),
    ASI_NVVARS_ERR_SEQ_OVERFLOW
    );
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (info.sequence, 3u);

  free (work);
  free (mbox);
  free (store);
}

/* -------------------------------------------------------------------------- */
/* Test 10: Runtime mailbox header & payload CRC-32 corruption rejection      */
/* -------------------------------------------------------------------------- */
static void
test_runtime_mailbox_crc_and_corruption (
  void
  )
{
  asi_nvvars_rt_store_t   *store;
  uint8_t                 *mbox;
  uint8_t                 *corrupt;
  uint8_t                 *work;
  uint16_t                n1[32];
  static const uint8_t    d1[] = { 0x05u, 0x00u };
  asi_nvvars_mbox_info_t  info;
  size_t                  pos;
  size_t                  total_valid;

  store   = (asi_nvvars_rt_store_t *)malloc (sizeof (*store));
  mbox    = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  corrupt = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  work    = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  EXPECT_TRUE ((store != NULL) && (mbox != NULL) && (corrupt != NULL) && (work != NULL));

  asi_nvvars_rt_store_init (store);
  EXPECT_EQ_U32 (asi_nvvars_mbox_init (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n1, ascii_to_u16 ("BootNext", n1, 32u), &kGlobalGuid, kAttrNvBsRt, d1, sizeof (d1), true, work, ASI_NVVARS_MAX_STORE_SIZE, NULL),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, NULL),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  total_valid = ASI_NVVARS_MBOX_HEADER_SIZE + info.payload_len;

  /* Every single byte flip across the 64-byte header AND embedded payload must fail validation */
  for (pos = 0u; pos < total_valid; pos++) {
    asi_nvvars_status_t  st;

    memcpy (corrupt, mbox, total_valid);
    corrupt[pos] ^= 0x01u;
    st            = asi_nvvars_mbox_validate (corrupt, total_valid, NULL);
    EXPECT_TRUE (st != ASI_NVVARS_OK);
  }

  /* Truncated mailbox buffers must be rejected cleanly */
  for (pos = 0u; pos < total_valid; pos++) {
    EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, pos, NULL), ASI_NVVARS_ERR_TRUNCATED);
  }

  /* Corrupted inner ASINV01 magic with forged outer mailbox CRCs must still fail */
  {
    uint32_t  forged_pcrc;
    uint32_t  forged_hcrc;
    uint8_t   hdr_tmp[ASI_NVVARS_MBOX_HEADER_SIZE];

    memcpy (corrupt, mbox, total_valid);
    corrupt[ASI_NVVARS_MBOX_HEADER_SIZE] = 'Z'; /* break ASINV01 magic */
    forged_pcrc = asi_nvvars_crc32 (corrupt + ASI_NVVARS_MBOX_HEADER_SIZE, info.payload_len);
    write_le32_raw (corrupt + 0x20u, forged_pcrc);
    memcpy (hdr_tmp, corrupt, ASI_NVVARS_MBOX_HEADER_SIZE);
    write_le32_raw (hdr_tmp + 0x24u, 0u);
    forged_hcrc = asi_nvvars_crc32 (hdr_tmp, ASI_NVVARS_MBOX_HEADER_SIZE);
    write_le32_raw (corrupt + 0x24u, forged_hcrc);

    EXPECT_EQ_U32 (asi_nvvars_mbox_validate (corrupt, total_valid, NULL), ASI_NVVARS_ERR_BAD_MAGIC);
  }

  free (work);
  free (corrupt);
  free (mbox);
  free (store);
}

/* -------------------------------------------------------------------------- */
/* Test 11: Runtime attribute checks, APPEND_WRITE, compaction & cap overflow */
/* -------------------------------------------------------------------------- */
static void
test_runtime_attr_bounds_and_overflow_rejection (
  void
  )
{
  asi_nvvars_rt_store_t   *store;
  uint8_t                 *mbox;
  uint8_t                 *work;
  uint8_t                 *big;
  uint16_t                n_tmp[32];
  uint32_t                nb;
  bool                    changed;
  const uint8_t           *got_data;
  uint32_t                got_size;
  uint32_t                got_attr;
  asi_nvvars_mbox_info_t  info;
  uint32_t                iter;

  store = (asi_nvvars_rt_store_t *)malloc (sizeof (*store));
  mbox  = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  work  = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  big   = (uint8_t *)malloc (ASI_NVVARS_MAX_VAR_DATA_SIZE + 16u);
  EXPECT_TRUE ((store != NULL) && (mbox != NULL) && (work != NULL) && (big != NULL));
  memset (big, 0x3Cu, ASI_NVVARS_MAX_VAR_DATA_SIZE + 16u);

  asi_nvvars_rt_store_init (store);
  EXPECT_EQ_U32 (asi_nvvars_mbox_init (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE), ASI_NVVARS_OK);

  nb = ascii_to_u16 ("RtCheck", n_tmp, 32u);

  /* At runtime, NV|BS without RT must be rejected with INVALID_ATTR */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, ASI_EFI_VAR_NON_VOLATILE | ASI_EFI_VAR_BOOTSERVICE_ACCESS, big, 16u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_ERR_INVALID_ATTR
    );
  EXPECT_TRUE (!changed);

  /* DataSize > 0 with Attributes == 0 rejected */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, 0u, big, 4u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_ERR_INVALID_ATTR
    );

  /* Volatile and excluded global variables cleanly ignored (OK, changed == false) */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrVolBsRt, big, 8u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (!changed);

  {
    uint16_t  n_conout[16];
    uint32_t  nb_co = ascii_to_u16 ("ConOut", n_conout, 16u);

    EXPECT_EQ_U32 (
      asi_nvvars_rt_store_set (store, n_conout, nb_co, &kGlobalGuid, kAttrNvBsRt, big, 8u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
      ASI_NVVARS_OK
      );
    EXPECT_TRUE (!changed);
  }

  /* Oversize (>64 KiB) single variable rejected */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrNvBsRt, big, ASI_NVVARS_MAX_VAR_DATA_SIZE + 1u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_ERR_TOO_LARGE
    );
  EXPECT_TRUE (!changed);

  /* APPEND_WRITE happy path + zero-size APPEND_WRITE non-delete + overflow rejection */
  {
    static const uint8_t  part1[] = { 0x11u, 0x22u };
    static const uint8_t  part2[] = { 0x33u, 0x44u, 0x55u };
    static const uint8_t  both[]  = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u };

    EXPECT_EQ_U32 (
      asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrNvBsRt, part1, sizeof (part1), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
      ASI_NVVARS_OK
      );
    EXPECT_TRUE (changed);

    /* APPEND_WRITE with DataSize == 0 must NOT delete the variable */
    EXPECT_EQ_U32 (
      asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrNvBsRt | ASI_EFI_VAR_APPEND_WRITE, NULL, 0u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
      ASI_NVVARS_OK
      );
    EXPECT_TRUE (!changed);

    EXPECT_EQ_U32 (
      asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrNvBsRt | ASI_EFI_VAR_APPEND_WRITE, part2, sizeof (part2), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
      ASI_NVVARS_OK
      );
    EXPECT_TRUE (changed);

    EXPECT_EQ_U32 (asi_nvvars_rt_store_get (store, n_tmp, nb, &kCustomGuid, &got_attr, &got_data, &got_size), ASI_NVVARS_OK);
    EXPECT_EQ_U32 (got_attr, kAttrNvBsRt);
    EXPECT_EQ_U32 (got_size, sizeof (both));
    EXPECT_TRUE (memcmp (got_data, both, sizeof (both)) == 0);

    /* Appending 64 KiB onto 5 bytes exceeds 64 KiB limit -> must reject & keep original 5 bytes intact */
    EXPECT_EQ_U32 (
      asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrNvBsRt | ASI_EFI_VAR_APPEND_WRITE, big, ASI_NVVARS_MAX_VAR_DATA_SIZE, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
      ASI_NVVARS_ERR_TOO_LARGE
      );
    EXPECT_EQ_U32 (asi_nvvars_rt_store_get (store, n_tmp, nb, &kCustomGuid, &got_attr, &got_data, &got_size), ASI_NVVARS_OK);
    EXPECT_EQ_U32 (got_size, sizeof (both));
    EXPECT_TRUE (memcmp (got_data, both, sizeof (both)) == 0);
  }

  /* Arena compaction stress: 100 overwrites of 8 KiB = 800 KiB churn inside 512 KiB arena */
  for (iter = 0u; iter < 100u; iter++) {
    memset (big, (int)(iter & 0xFFu), 8192u);
    EXPECT_EQ_U32 (
      asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrNvBsRt, big, 8192u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
      ASI_NVVARS_OK
      );
    EXPECT_TRUE (changed);
  }
  EXPECT_EQ_U32 (asi_nvvars_rt_store_get (store, n_tmp, nb, &kCustomGuid, &got_attr, &got_data, &got_size), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (got_size, 8192u);
  EXPECT_EQ_U32 (got_data[0], 99u);
  EXPECT_EQ_U32 (got_data[8191], 99u);

  /* Total 512 KiB store cap enforcement with atomic rollback (mailbox stays intact!) */
  asi_nvvars_rt_store_init (store);
  for (iter = 0u; iter < 8u; iter++) {
    char  vname[16];
    snprintf (vname, sizeof (vname), "CapVar%u", iter);
    nb = ascii_to_u16 (vname, n_tmp, 32u);
    EXPECT_EQ_U32 (
      asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrNvBsRt, big, 60u * 1024u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
      ASI_NVVARS_OK
      );
    EXPECT_TRUE (changed);
  }
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, NULL),
    ASI_NVVARS_OK
    );
  /* 9th 40 KiB variable pushes store to ~520 KiB > 512 KiB cap -> must fail cleanly */
  nb = ascii_to_u16 ("CapOverflow", n_tmp, 32u);
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, n_tmp, nb, &kCustomGuid, kAttrNvBsRt, big, 40u * 1024u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_ERR_TOO_LARGE
    );
  EXPECT_TRUE (!changed);
  EXPECT_EQ_U32 (store->entry_count, 8u);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (info.blob_hdr.record_count, 8u);

  free (big);
  free (work);
  free (mbox);
  free (store);
}

/* -------------------------------------------------------------------------- */
/* Test 12: Delete-variable tombstones, re-creation & tombstone ring eviction */
/* -------------------------------------------------------------------------- */
static void
test_runtime_delete_variable_tombstones (
  void
  )
{
  asi_nvvars_rt_store_t   *store;
  uint8_t                 *mbox;
  uint8_t                 *work;
  uint16_t                na[32], nb_u16[32], nc[32];
  uint32_t                len_a, len_b, len_c;
  static const uint8_t    da[]  = { 0x01u };
  static const uint8_t    db[]  = { 0x02u, 0x03u };
  static const uint8_t    db2[] = { 0x99u, 0x88u, 0x77u };
  static const uint8_t    dc[]  = { 0x04u, 0x05u, 0x06u };
  bool                    changed;
  uint64_t                del_seq;
  asi_nvvars_mbox_info_t  info;
  capture_ctx_t           cap;
  uint32_t                replayed;
  uint32_t                i;

  store = (asi_nvvars_rt_store_t *)malloc (sizeof (*store));
  mbox  = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  work  = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  EXPECT_TRUE ((store != NULL) && (mbox != NULL) && (work != NULL));

  asi_nvvars_rt_store_init (store);
  EXPECT_EQ_U32 (asi_nvvars_mbox_init (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE), ASI_NVVARS_OK);

  len_a = ascii_to_u16 ("VarA", na, 32u);
  len_b = ascii_to_u16 ("VarB", nb_u16, 32u);
  len_c = ascii_to_u16 ("VarC", nc, 32u);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, na, len_a, &kCustomGuid, kAttrNvBsRt, da, sizeof (da), true, work, ASI_NVVARS_MAX_STORE_SIZE, NULL), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, nb_u16, len_b, &kCustomGuid, kAttrNvBsRt, db, sizeof (db), true, work, ASI_NVVARS_MAX_STORE_SIZE, NULL), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, nc, len_c, &kCustomGuid, kAttrNvBsRt, dc, sizeof (dc), true, work, ASI_NVVARS_MAX_STORE_SIZE, NULL), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, NULL), ASI_NVVARS_OK);

  /* Canonical UEFI delete: Attributes=0, DataSize=0, Data=NULL */
  changed = false;
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, nb_u16, len_b, &kCustomGuid, 0u, NULL, 0u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_get (store, nb_u16, len_b, &kCustomGuid, NULL, NULL, NULL), ASI_NVVARS_ERR_NOT_FOUND);
  del_seq = 0u;
  EXPECT_TRUE (asi_nvvars_rt_store_has_tombstone (store, nb_u16, len_b, &kCustomGuid, &del_seq));
  EXPECT_EQ_U64 (del_seq, 2u);

  /* Deleting again must return NOT_FOUND with changed == false */
  changed = true;
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, nb_u16, len_b, &kCustomGuid, 0u, NULL, 0u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_ERR_NOT_FOUND
    );
  EXPECT_TRUE (!changed);

  /* Delete VarC with explicit NV|BS|RT + DataSize=0 */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, nc, len_c, &kCustomGuid, kAttrNvBsRt, NULL, 0u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (store->tombstone_count, 2u);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, NULL), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (info.tombstone_count, 2u);
  EXPECT_TRUE ((info.flags & ASI_NVVARS_MBOX_FLAG_HAS_TOMBSTONES) != 0u);
  EXPECT_EQ_U32 (info.blob_hdr.record_count, 1u);

  /* Re-creating VarB clears VarB's tombstone while preserving VarC's tombstone */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (store, nb_u16, len_b, &kCustomGuid, kAttrNvBsRt, db2, sizeof (db2), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);
  EXPECT_TRUE (!asi_nvvars_rt_store_has_tombstone (store, nb_u16, len_b, &kCustomGuid, NULL));
  EXPECT_TRUE (asi_nvvars_rt_store_has_tombstone (store, nc, len_c, &kCustomGuid, NULL));
  EXPECT_EQ_U32 (store->tombstone_count, 1u);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, NULL), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (info.blob_hdr.record_count, 2u);

  memset (&cap, 0, sizeof (cap));
  replayed = 0u;
  EXPECT_EQ_U32 (
    asi_nvvars_deserialize (mbox + ASI_NVVARS_MBOX_HEADER_SIZE, info.payload_len, capture_visitor, &cap, &replayed),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U32 (replayed, 2u);
  EXPECT_EQ_U32 (cap.items[0].data_size, sizeof (da));
  EXPECT_EQ_U32 (cap.items[1].data_size, sizeof (db2));
  EXPECT_TRUE (memcmp (cap.items[1].data, db2, sizeof (db2)) == 0);

  /* Tombstone FIFO ring stress (> ASI_NVVARS_RT_MAX_TOMBSTONES create/delete cycles) */
  for (i = 0u; i < ASI_NVVARS_RT_MAX_TOMBSTONES + 25u; i++) {
    char      tmp[24];
    uint16_t  u16[24];
    uint32_t  nb_i;

    snprintf (tmp, sizeof (tmp), "TombStress_%03u", i);
    nb_i = ascii_to_u16 (tmp, u16, 24u);
    EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, u16, nb_i, &kCustomGuid, kAttrNvBsRt, da, sizeof (da), true, work, ASI_NVVARS_MAX_STORE_SIZE, NULL), ASI_NVVARS_OK);
    EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, u16, nb_i, &kCustomGuid, 0u, NULL, 0u, true, work, ASI_NVVARS_MAX_STORE_SIZE, NULL), ASI_NVVARS_OK);
  }
  EXPECT_TRUE (store->tombstone_count <= ASI_NVVARS_RT_MAX_TOMBSTONES);
  EXPECT_EQ_U32 (store->tombstone_count, ASI_NVVARS_RT_MAX_TOMBSTONES);

  free (work);
  free (mbox);
  free (store);
}

/* -------------------------------------------------------------------------- */
/* Test 13: bcdedit /bootsequence (BootNext/BootOrder/Boot0001) cold-boot     */
/*          round-trip persistence & single-shot BootNext consumption         */
/* -------------------------------------------------------------------------- */
static void
test_bcdedit_bootsequence_cold_boot_roundtrip (
  void
  )
{
  asi_nvvars_rt_store_t   *boot1_store;
  asi_nvvars_rt_store_t   *boot2_store;
  uint8_t                 *mbox;
  uint8_t                 *work;
  uint8_t                 *boot1_esp_blob;
  size_t                  boot1_esp_len;
  uint32_t                boot1_esp_crc;

  uint16_t                n_boot0000[32];
  uint16_t                n_boot0001[32];
  uint16_t                n_boot_order[32];
  uint16_t                n_boot_next[32];
  uint16_t                n_timeout[32];
  uint32_t                nb_b0, nb_b1, nb_bo, nb_bn, nb_to;

  static const uint8_t    d_boot0000[] = {
    0x01u, 0x00u, 0x00u, 0x00u, 0x0Cu, 0x00u,
    'W', 0, 'i', 0, 'n', 0, '1', 0, '1', 0, 0, 0
  };
  static const uint8_t    d_boot0001_v1[] = {
    0x01u, 0x00u, 0x00u, 0x00u, 0x0Cu, 0x00u,
    'T', 0, 'e', 0, 's', 0, 't', 0, '1', 0, 0, 0
  };
  static const uint8_t    d_boot0001_v2[] = {
    0x01u, 0x00u, 0x00u, 0x00u, 0x0Eu, 0x00u,
    'V', 0, 'H', 0, 'D', 0, 'X', 0, 'S', 0, 'b', 0, 0, 0
  };
  static const uint8_t    d_order_init[] = { 0x00u, 0x00u };
  static const uint8_t    d_order_upd[]  = { 0x00u, 0x00u, 0x01u, 0x00u };
  static const uint8_t    d_boot_next[]  = { 0x01u, 0x00u };
  static const uint8_t    d_timeout[]    = { 0x03u, 0x00u };

  asi_nvvars_record_t     init_recs[3];
  asi_nvvars_mbox_info_t  info;
  uint64_t                seq;
  bool                    changed;
  const uint8_t           *got_data;
  uint32_t                got_size;
  uint32_t                got_attr;

  boot1_store    = (asi_nvvars_rt_store_t *)malloc (sizeof (*boot1_store));
  boot2_store    = (asi_nvvars_rt_store_t *)malloc (sizeof (*boot2_store));
  mbox           = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  work           = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  boot1_esp_blob = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  EXPECT_TRUE ((boot1_store != NULL) && (boot2_store != NULL) && (mbox != NULL) &&
               (work != NULL) && (boot1_esp_blob != NULL));

  nb_b0 = ascii_to_u16 ("Boot0000", n_boot0000, 32u);
  nb_b1 = ascii_to_u16 ("Boot0001", n_boot0001, 32u);
  nb_bo = ascii_to_u16 ("BootOrder", n_boot_order, 32u);
  nb_bn = ascii_to_u16 ("BootNext", n_boot_next, 32u);
  nb_to = ascii_to_u16 ("Timeout", n_timeout, 32u);

  /* --- Boot 1 (Boot Services): load baseline \EFI\ASIWIN\NvVars.bin --- */
  init_recs[0] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_boot0000, nb_b0, d_boot0000, sizeof (d_boot0000), { 0 } };
  init_recs[1] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_boot_order, nb_bo, d_order_init, sizeof (d_order_init), { 0 } };
  init_recs[2] = (asi_nvvars_record_t){ kGlobalGuid, kAttrNvBsRt, n_timeout, nb_to, d_timeout, sizeof (d_timeout), { 0 } };

  boot1_esp_len = 0u;
  boot1_esp_crc = 0u;
  EXPECT_EQ_U32 (asi_nvvars_serialize (init_recs, 3u, boot1_esp_blob, ASI_NVVARS_MAX_STORE_SIZE, &boot1_esp_len, &boot1_esp_crc), ASI_NVVARS_OK);

  asi_nvvars_rt_store_init (boot1_store);
  EXPECT_EQ_U32 (asi_nvvars_mbox_init (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_load_blob (boot1_store, boot1_esp_blob, boot1_esp_len), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (boot1_store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, false, &seq), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (seq, 1u);
  EXPECT_EQ_U32 (asi_nvvars_mbox_mark_flushed (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, seq), ASI_NVVARS_OK);

  /* --- Boot 1 (Post-ExitBootServices Runtime in Windows 11):
         Simulate `bcdedit /bootsequence {vhdx-test}` writing Boot0001, BootOrder, BootNext --- */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (boot1_store, n_boot0001, nb_b1, &kGlobalGuid, kAttrNvBsRt, d_boot0001_v1, sizeof (d_boot0001_v1), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (boot1_store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, &seq), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (seq, 2u);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (boot1_store, n_boot0001, nb_b1, &kGlobalGuid, kAttrNvBsRt, d_boot0001_v2, sizeof (d_boot0001_v2), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (boot1_store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, &seq), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (seq, 3u);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (boot1_store, n_boot_order, nb_bo, &kGlobalGuid, kAttrNvBsRt, d_order_upd, sizeof (d_order_upd), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (boot1_store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, &seq), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (seq, 4u);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (boot1_store, n_boot_next, nb_bn, &kGlobalGuid, kAttrNvBsRt, d_boot_next, sizeof (d_boot_next), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (boot1_store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, &seq), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (seq, 5u);

  /* Verify EL2 ENOSYS fallback leaves mailbox DIRTY & valid in RAM before flush */
  EXPECT_TRUE (asi_nvvars_mbox_is_dirty (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, NULL));
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (info.commit_count, 4u);

  /* Simulate EL2 HVC OP_FLUSH persisting mailbox across cold boot */
  EXPECT_EQ_U32 (asi_nvvars_mbox_mark_flushed (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, seq), ASI_NVVARS_OK);

  /* --- Boot 2 (Cold Boot): fresh UEFI instance restores from EL2 mailbox --- */
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (info.sequence, 5u);
  EXPECT_EQ_U64 (info.last_flush_seq, 5u);
  EXPECT_TRUE ((info.flags & ASI_NVVARS_MBOX_FLAG_RUNTIME_WRITE) != 0u);
  EXPECT_TRUE ((info.flags & ASI_NVVARS_MBOX_FLAG_EL2_SYNCED) != 0u);
  EXPECT_EQ_U32 (info.blob_hdr.record_count, 5u);

  asi_nvvars_rt_store_init (boot2_store);
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_load_blob (boot2_store, mbox + ASI_NVVARS_MBOX_HEADER_SIZE, info.payload_len),
    ASI_NVVARS_OK
    );

  /* Verify BootNext, BootOrder, Boot0000, Boot0001 (v2), and Timeout survived intact */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_get (boot2_store, n_boot_next, nb_bn, &kGlobalGuid, &got_attr, &got_data, &got_size), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (got_size, 2u);
  EXPECT_TRUE (memcmp (got_data, d_boot_next, 2u) == 0);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_get (boot2_store, n_boot_order, nb_bo, &kGlobalGuid, &got_attr, &got_data, &got_size), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (got_size, 4u);
  EXPECT_TRUE (memcmp (got_data, d_order_upd, 4u) == 0);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_get (boot2_store, n_boot0001, nb_b1, &kGlobalGuid, &got_attr, &got_data, &got_size), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (got_size, sizeof (d_boot0001_v2));
  EXPECT_TRUE (memcmp (got_data, d_boot0001_v2, sizeof (d_boot0001_v2)) == 0);

  EXPECT_EQ_U32 (asi_nvvars_rt_store_get (boot2_store, n_boot0000, nb_b0, &kGlobalGuid, &got_attr, &got_data, &got_size), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (got_size, sizeof (d_boot0000));
  EXPECT_TRUE (memcmp (got_data, d_boot0000, sizeof (d_boot0000)) == 0);

  /* --- Boot 2 BDS consumes BootNext once (UEFI 3.1.2) so Boot 3 returns to Golden --- */
  boot2_store->sequence = info.sequence;
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set (boot2_store, n_boot_next, nb_bn, &kGlobalGuid, 0u, NULL, 0u, false, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);
  EXPECT_TRUE (asi_nvvars_rt_store_has_tombstone (boot2_store, n_boot_next, nb_bn, &kGlobalGuid, NULL));
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (boot2_store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, false, &seq), ASI_NVVARS_OK);
  EXPECT_EQ_U64 (seq, 6u);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (info.blob_hdr.record_count, 4u);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_get (boot2_store, n_boot_next, nb_bn, &kGlobalGuid, NULL, NULL, NULL), ASI_NVVARS_ERR_NOT_FOUND);

  free (boot1_esp_blob);
  free (work);
  free (mbox);
  free (boot2_store);
  free (boot1_store);
}

/* -------------------------------------------------------------------------- */
/* Test 14: Canonical HVC 0xC6000040 ABI constants & 512 KiB / 64 KiB bounds  */
/* -------------------------------------------------------------------------- */
static void
test_hvc_id_0xc6000040_and_limits (
  void
  )
{
  EXPECT_EQ_U64 (ASI_NVVARS_RUNTIME_HVC_ID, 0xC6000040ULL);
  EXPECT_TRUE (ASI_NVVARS_RUNTIME_HVC_ID != (0xC6000040ULL - 1ULL));
  EXPECT_EQ_U64 (ASI_NVVARS_HVC_OP_QUERY, 0ULL);
  EXPECT_EQ_U64 (ASI_NVVARS_HVC_OP_REGISTER, 1ULL);
  EXPECT_EQ_U64 (ASI_NVVARS_HVC_OP_FLUSH, 2ULL);
  EXPECT_EQ_U64 (ASI_NVVARS_HVC_OP_LOAD, 3ULL);
  EXPECT_EQ_U64 (ASI_NVVARS_HVC_OP_COMMIT_SEAL, 4ULL);
  EXPECT_EQ_U64 (ASI_NVVARS_HVC_OP_LOCK_END_OF_DXE, 5ULL);
  EXPECT_EQ_U32 (ASI_NVVARS_MAX_STORE_SIZE, 0x80000u);
  EXPECT_EQ_U32 (ASI_NVVARS_MAX_VAR_DATA_SIZE, 0x10000u);
  EXPECT_EQ_U32 (ASI_NVVARS_RECORD_HEADER_SIZE_V1, 28u);
  EXPECT_EQ_U32 (ASI_NVVARS_RECORD_HEADER_SIZE_V2, 60u);
}

/* -------------------------------------------------------------------------- */
/* Test 15: ASINV02 auth metadata round-trip & backward-compatible ASINV01    */
/* -------------------------------------------------------------------------- */
static void
test_asinv02_auth_metadata_roundtrip_and_v1_compat (
  void
  )
{
  uint16_t                  n_pk[16];
  uint16_t                  n_db[16];
  static const uint8_t      d_pk[] = { 0x30u, 0x82u, 0x01u, 0x0Au, 0x55u, 0xAAu };
  static const uint8_t      d_db[] = { 0xA1u, 0xB2u, 0xC3u, 0xD4u };
  asi_nvvars_record_t       recs[2];
  uint8_t                   buf_v2[2048];
  uint8_t                   buf_v1[2048];
  size_t                    len_v2, len_v1;
  uint32_t                  crc_v2, crc_v1;
  asi_nvvars_header_info_t  hdr;
  capture_ctx_t             cap;
  uint32_t                  replayed;
  asi_nvvars_rt_store_t     *store;
  uint8_t                   *work;
  uint8_t                   *mbox;
  asi_nvvars_mbox_info_t    minfo;
  asi_nvvars_auth_meta_t    got_meta;

  memset (recs, 0, sizeof (recs));
  recs[0].vendor_guid = kGlobalGuid;
  recs[0].attributes  = kAttrNvBsRtTimeAuth;
  recs[0].name        = n_pk;
  recs[0].name_bytes  = ascii_to_u16 ("PK", n_pk, 16u);
  recs[0].data        = d_pk;
  recs[0].data_size   = sizeof (d_pk);
  recs[0].auth_meta.monotonic_count       = 0x0123456789ABCDEFULL;
  recs[0].auth_meta.time_stamp.year       = 2026u;
  recs[0].auth_meta.time_stamp.month      = 12u;
  recs[0].auth_meta.time_stamp.day        = 15u;
  recs[0].auth_meta.time_stamp.hour       = 11u;
  recs[0].auth_meta.time_stamp.minute     = 30u;
  recs[0].auth_meta.time_stamp.second     = 45u;
  recs[0].auth_meta.time_stamp.nanosecond = 987654321u;
  recs[0].auth_meta.time_stamp.time_zone  = -300;
  recs[0].auth_meta.time_stamp.daylight   = 1u;
  recs[0].auth_meta.pub_key_index         = 7u;
  recs[0].auth_meta.flags                 = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;

  recs[1].vendor_guid = kImageSecurityDbGuid;
  recs[1].attributes  = kAttrNvBsRtTimeAuth;
  recs[1].name        = n_db;
  recs[1].name_bytes  = ascii_to_u16 ("db", n_db, 16u);
  recs[1].data        = d_db;
  recs[1].data_size   = sizeof (d_db);
  recs[1].auth_meta.monotonic_count       = 42ULL;
  recs[1].auth_meta.time_stamp.year       = 2025u;
  recs[1].auth_meta.time_stamp.month      = 6u;
  recs[1].auth_meta.time_stamp.day        = 1u;
  recs[1].auth_meta.pub_key_index         = 13u;
  recs[1].auth_meta.flags                 = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;

  /* 1. Serialize as ASINV02 and verify all auth metadata fields round-trip exactly */
  EXPECT_EQ_U32 (asi_nvvars_serialize (recs, 2u, buf_v2, sizeof (buf_v2), &len_v2, &crc_v2), ASI_NVVARS_OK);
  EXPECT_TRUE (memcmp (buf_v2, "ASINV02\0", 8u) == 0);
  EXPECT_EQ_U32 (asi_nvvars_validate (buf_v2, len_v2, &hdr), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (hdr.version, ASI_NVVARS_VERSION_V2);
  EXPECT_EQ_U32 (hdr.record_count, 2u);

  memset (&cap, 0, sizeof (cap));
  replayed = 0u;
  EXPECT_EQ_U32 (asi_nvvars_deserialize (buf_v2, len_v2, capture_visitor, &cap, &replayed), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (replayed, 2u);
  /* kGlobalGuid (0x61..) sorts before kImageSecurityDbGuid (0xCB..) */
  EXPECT_EQ_U64 (cap.items[0].auth_meta.monotonic_count, 0x0123456789ABCDEFULL);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.year, 2026u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.month, 12u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.day, 15u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.hour, 11u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.minute, 30u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.second, 45u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.nanosecond, 987654321u);
  EXPECT_TRUE (cap.items[0].auth_meta.time_stamp.time_zone == -300);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.daylight, 1u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.pub_key_index, 7u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.flags, ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH);

  EXPECT_EQ_U64 (cap.items[1].auth_meta.monotonic_count, 42ULL);
  EXPECT_EQ_U32 (cap.items[1].auth_meta.time_stamp.year, 2025u);
  EXPECT_EQ_U32 (cap.items[1].auth_meta.pub_key_index, 13u);

  /* 2. Backward-compatible ASINV01 decode & automatic upgrade to ASINV02 in runtime store */
  EXPECT_EQ_U32 (asi_nvvars_serialize_v1 (recs, 2u, buf_v1, sizeof (buf_v1), &len_v1, &crc_v1), ASI_NVVARS_OK);
  EXPECT_TRUE (memcmp (buf_v1, "ASINV01\0", 8u) == 0);
  EXPECT_EQ_U32 (asi_nvvars_validate (buf_v1, len_v1, &hdr), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (hdr.version, ASI_NVVARS_VERSION_V1);
  EXPECT_EQ_U32 (hdr.record_count, 2u);
  EXPECT_TRUE (len_v2 == len_v1 + 2u * (ASI_NVVARS_RECORD_HEADER_SIZE_V2 - ASI_NVVARS_RECORD_HEADER_SIZE_V1));

  memset (&cap, 0, sizeof (cap));
  EXPECT_EQ_U32 (asi_nvvars_deserialize (buf_v1, len_v1, capture_visitor, &cap, &replayed), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (replayed, 2u);
  EXPECT_EQ_U64 (cap.items[0].auth_meta.monotonic_count, 0ULL);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.time_stamp.year, 0u);
  EXPECT_EQ_U32 (cap.items[0].auth_meta.pub_key_index, 0u);

  /* Cross-mismatched ASINV01 magic with version 2 must fail */
  buf_v1[8] = 2u;
  EXPECT_EQ_U32 (asi_nvvars_validate (buf_v1, len_v1, NULL), ASI_NVVARS_ERR_BAD_VERSION);
  buf_v1[8] = 1u;

  store = (asi_nvvars_rt_store_t *)malloc (sizeof (*store));
  work  = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  mbox  = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  EXPECT_TRUE ((store != NULL) && (work != NULL) && (mbox != NULL));

  asi_nvvars_rt_store_init (store);
  EXPECT_EQ_U32 (asi_nvvars_mbox_init (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE), ASI_NVVARS_OK);
  /* Load legacy ASINV01 blob, then commit -> mailbox payload upgrades cleanly to ASINV02 */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_load_blob (store, buf_v1, len_v1), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, false, NULL), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &minfo), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (minfo.blob_hdr.version, ASI_NVVARS_VERSION_V2);
  EXPECT_EQ_U32 (minfo.blob_hdr.record_count, 2u);

  /* Load ASINV02 blob -> runtime store preserves exact auth_meta */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_load_blob (store, buf_v2, len_v2), ASI_NVVARS_OK);
  memset (&got_meta, 0, sizeof (got_meta));
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_get_auth (store, n_pk, recs[0].name_bytes, &kGlobalGuid, NULL, NULL, NULL, &got_meta),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U64 (got_meta.monotonic_count, 0x0123456789ABCDEFULL);
  EXPECT_EQ_U32 (got_meta.time_stamp.year, 2026u);
  EXPECT_EQ_U32 (got_meta.pub_key_index, 7u);

  free (mbox);
  free (work);
  free (store);
}

/* -------------------------------------------------------------------------- */
/* Test 16: Full 64 KiB Microsoft UEFI dbx payload inside 512 KiB store       */
/* -------------------------------------------------------------------------- */
static void
test_64kib_dbx_payload_and_512kib_store (
  void
  )
{
  asi_nvvars_rt_store_t   *store;
  uint8_t                 *mbox;
  uint8_t                 *work;
  uint8_t                 *dbx_buf;
  uint16_t                n_dbx[16];
  uint16_t                n_db[16];
  uint32_t                nb_dbx, nb_db;
  asi_nvvars_auth_meta_t  dbx_meta;
  asi_nvvars_auth_meta_t  got_meta;
  asi_nvvars_mbox_info_t  info;
  const uint8_t           *got_data;
  uint32_t                got_size;
  uint32_t                got_attr;
  bool                    changed;
  size_t                  i;

  store   = (asi_nvvars_rt_store_t *)malloc (sizeof (*store));
  mbox    = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  work    = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  dbx_buf = (uint8_t *)malloc (ASI_NVVARS_MAX_VAR_DATA_SIZE + 16u);
  EXPECT_TRUE ((store != NULL) && (mbox != NULL) && (work != NULL) && (dbx_buf != NULL));

  for (i = 0u; i < ASI_NVVARS_MAX_VAR_DATA_SIZE; i++) {
    dbx_buf[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
  }

  asi_nvvars_rt_store_init (store);
  EXPECT_EQ_U32 (asi_nvvars_mbox_init (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE), ASI_NVVARS_OK);

  nb_dbx = ascii_to_u16 ("dbx", n_dbx, 16u);
  nb_db  = ascii_to_u16 ("db", n_db, 16u);

  memset (&dbx_meta, 0, sizeof (dbx_meta));
  dbx_meta.time_stamp.year  = 2026u;
  dbx_meta.time_stamp.month = 11u;
  dbx_meta.time_stamp.day   = 20u;
  dbx_meta.pub_key_index    = 2u;
  dbx_meta.flags            = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;

  /* 65537 B (> 64 KiB) must be rejected */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, kAttrNvBsRtTimeAuth, dbx_buf, ASI_NVVARS_MAX_VAR_DATA_SIZE + 1u, &dbx_meta, false, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_ERR_TOO_LARGE
    );
  EXPECT_TRUE (!changed);

  /* Exact 64 KiB (0x10000) Microsoft UEFI dbx payload must succeed */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, kAttrNvBsRtTimeAuth, dbx_buf, ASI_NVVARS_MAX_VAR_DATA_SIZE, &dbx_meta, false, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);

  /* Add a second 32 KiB db certificate bundle alongside 64 KiB dbx */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_set_auth (store, n_db, nb_db, &kImageSecurityDbGuid, kAttrNvBsRtTimeAuth, dbx_buf, 32u * 1024u, &dbx_meta, false, work, ASI_NVVARS_MAX_STORE_SIZE, &changed),
    ASI_NVVARS_OK
    );
  EXPECT_TRUE (changed);

  /* Commit to ASIMBX1 mailbox and verify round-trip of full 64 KiB dbx */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, false, NULL),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (info.blob_hdr.version, ASI_NVVARS_VERSION_V2);
  EXPECT_EQ_U32 (info.blob_hdr.record_count, 2u);
  EXPECT_EQ_U32 (info.payload_capacity, ASI_NVVARS_MAX_STORE_SIZE);

  /* Reload into fresh store and verify every byte of 64 KiB dbx + TimeStamp */
  asi_nvvars_rt_store_init (store);
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_load_blob (store, mbox + ASI_NVVARS_MBOX_HEADER_SIZE, info.payload_len),
    ASI_NVVARS_OK
    );
  memset (&got_meta, 0, sizeof (got_meta));
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_get_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, &got_attr, &got_data, &got_size, &got_meta),
    ASI_NVVARS_OK
    );
  EXPECT_EQ_U32 (got_attr, kAttrNvBsRtTimeAuth);
  EXPECT_EQ_U32 (got_size, ASI_NVVARS_MAX_VAR_DATA_SIZE);
  EXPECT_TRUE (memcmp (got_data, dbx_buf, ASI_NVVARS_MAX_VAR_DATA_SIZE) == 0);
  EXPECT_EQ_U32 (got_meta.time_stamp.year, 2026u);
  EXPECT_EQ_U32 (got_meta.time_stamp.month, 11u);
  EXPECT_EQ_U32 (got_meta.time_stamp.day, 20u);
  EXPECT_EQ_U32 (got_meta.pub_key_index, 2u);

  free (dbx_buf);
  free (work);
  free (mbox);
  free (store);
}

/* -------------------------------------------------------------------------- */
/* Test 17: EndOfDxe lock, anti-rollback & vault seal flags                   */
/* -------------------------------------------------------------------------- */
static void
test_end_of_dxe_lock_enforcement (
  void
  )
{
  asi_nvvars_rt_store_t   *store;
  uint8_t                 *mbox;
  uint8_t                 *work;
  uint16_t                n_pk[16], n_dbx[16], n_mono[16], n_boot_next[16];
  uint32_t                nb_pk, nb_dbx, nb_mono, nb_bn;
  static const uint8_t    v1[] = { 0x11u, 0x22u, 0x33u };
  static const uint8_t    v2[] = { 0x44u, 0x55u, 0x66u, 0x77u };
  static const uint8_t    bn[] = { 0x02u, 0x00u };
  asi_nvvars_auth_meta_t  meta_t1, meta_t0, meta_t2;
  asi_nvvars_auth_meta_t  meta_m1, meta_m2;
  asi_nvvars_auth_meta_t  got_meta;
  asi_nvvars_mbox_info_t  info;
  const uint8_t           *got_data;
  uint32_t                got_size;
  bool                    changed;

  store = (asi_nvvars_rt_store_t *)malloc (sizeof (*store));
  mbox  = (uint8_t *)malloc (ASI_NVVARS_MBOX_TOTAL_SIZE);
  work  = (uint8_t *)malloc (ASI_NVVARS_MAX_STORE_SIZE);
  EXPECT_TRUE ((store != NULL) && (mbox != NULL) && (work != NULL));

  asi_nvvars_rt_store_init (store);
  EXPECT_EQ_U32 (asi_nvvars_mbox_init (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE), ASI_NVVARS_OK);
  EXPECT_TRUE (!asi_nvvars_rt_store_is_end_of_dxe_locked (store));

  nb_pk   = ascii_to_u16 ("PK", n_pk, 16u);
  nb_dbx  = ascii_to_u16 ("dbx", n_dbx, 16u);
  nb_mono = ascii_to_u16 ("MonoVar", n_mono, 16u);
  nb_bn   = ascii_to_u16 ("BootNext", n_boot_next, 16u);

  memset (&meta_t0, 0, sizeof (meta_t0));
  meta_t0.time_stamp.year  = 2025u;
  meta_t0.time_stamp.month = 1u;
  meta_t0.time_stamp.day   = 1u;
  meta_t0.flags            = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;

  memset (&meta_t1, 0, sizeof (meta_t1));
  meta_t1.time_stamp.year  = 2026u;
  meta_t1.time_stamp.month = 6u;
  meta_t1.time_stamp.day   = 15u;
  meta_t1.pub_key_index    = 1u;
  meta_t1.flags            = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;

  memset (&meta_t2, 0, sizeof (meta_t2));
  meta_t2.time_stamp.year  = 2026u;
  meta_t2.time_stamp.month = 12u;
  meta_t2.time_stamp.day   = 15u;
  meta_t2.pub_key_index    = 1u;
  meta_t2.flags            = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;

  memset (&meta_m1, 0, sizeof (meta_m1));
  meta_m1.monotonic_count = 10ULL;
  meta_m1.flags           = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_MONOTONIC_AUTH;

  memset (&meta_m2, 0, sizeof (meta_m2));
  meta_m2.monotonic_count = 11ULL;
  meta_m2.flags           = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_MONOTONIC_AUTH;

  /* Pre-EndOfDxe: enroll PK, dbx, and monotonic auth variable */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_pk, nb_pk, &kGlobalGuid, kAttrNvBsRtTimeAuth, v1, sizeof (v1), &meta_t1, false, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, kAttrNvBsRtTimeAuth, v1, sizeof (v1), &meta_t1, false, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_mono, nb_mono, &kCustomGuid, kAttrNvBsRtMonoAuth, v1, sizeof (v1), &meta_m1, false, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);

  /* Latch EndOfDxe lock + commit + mark EL2 vault sealed */
  asi_nvvars_rt_store_lock_end_of_dxe (store);
  EXPECT_TRUE (asi_nvvars_rt_store_is_end_of_dxe_locked (store));
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, false, NULL), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_mbox_mark_sealed (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, true, true), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_TRUE ((info.flags & ASI_NVVARS_MBOX_FLAG_END_OF_DXE_LOCKED) != 0u);
  EXPECT_TRUE ((info.flags & ASI_NVVARS_MBOX_FLAG_AUTH_SEALED) != 0u);

  /* Post-EndOfDxe: bulk blob replacement is blocked */
  EXPECT_EQ_U32 (
    asi_nvvars_rt_store_load_blob (store, mbox + ASI_NVVARS_MBOX_HEADER_SIZE, info.payload_len),
    ASI_NVVARS_ERR_LOCKED
    );

  /* Post-EndOfDxe: unauthenticated overwrite / downgrade / delete of PK & dbx rejected */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, n_pk, nb_pk, &kGlobalGuid, kAttrNvBsRt, v2, sizeof (v2), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_ERR_LOCKED);
  EXPECT_TRUE (!changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, n_pk, nb_pk, &kGlobalGuid, kAttrNvBsRtTimeAuth, v2, sizeof (v2), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_ERR_LOCKED);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, n_pk, nb_pk, &kGlobalGuid, 0u, NULL, 0u, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_ERR_LOCKED);

  /* Post-EndOfDxe: TimeStamp rollback (t0 < t1) and replay (t1 == t1) rejected */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, kAttrNvBsRtTimeAuth, v2, sizeof (v2), &meta_t0, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_ERR_LOCKED);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, kAttrNvBsRtTimeAuth, v2, sizeof (v2), &meta_t1, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_ERR_LOCKED);

  /* Post-EndOfDxe: MonotonicCount replay (10 <= 10) rejected */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_mono, nb_mono, &kCustomGuid, kAttrNvBsRtMonoAuth, v2, sizeof (v2), &meta_m1, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_ERR_LOCKED);

  /* Post-EndOfDxe: Valid authenticated dbx update (t2 > t1) succeeds */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, kAttrNvBsRtTimeAuth, v2, sizeof (v2), &meta_t2, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_get_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, NULL, &got_data, &got_size, &got_meta), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (got_size, sizeof (v2));
  EXPECT_TRUE (memcmp (got_data, v2, sizeof (v2)) == 0);
  EXPECT_EQ_U32 (got_meta.time_stamp.month, 12u);

  /* Post-EndOfDxe: Valid authenticated APPEND_WRITE with equal TimeStamp succeeds */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, kAttrNvBsRtTimeAuth | ASI_EFI_VAR_APPEND_WRITE, v1, sizeof (v1), &meta_t2, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);
  EXPECT_EQ_U32 (asi_nvvars_rt_store_get (store, n_dbx, nb_dbx, &kImageSecurityDbGuid, NULL, &got_data, &got_size), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (got_size, sizeof (v2) + sizeof (v1));

  /* Post-EndOfDxe: Valid monotonic increment (11 > 10) succeeds */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set_auth (store, n_mono, nb_mono, &kCustomGuid, kAttrNvBsRtMonoAuth, v2, sizeof (v2), &meta_m2, true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);

  /* Post-EndOfDxe: Normal non-authenticated runtime BootNext write succeeds */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_set (store, n_boot_next, nb_bn, &kGlobalGuid, kAttrNvBsRt, bn, sizeof (bn), true, work, ASI_NVVARS_MAX_STORE_SIZE, &changed), ASI_NVVARS_OK);
  EXPECT_TRUE (changed);

  /* Mailbox commits after EndOfDxe always preserve END_OF_DXE_LOCKED flag */
  EXPECT_EQ_U32 (asi_nvvars_rt_store_commit_mailbox (store, mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, work, ASI_NVVARS_MAX_STORE_SIZE, true, NULL), ASI_NVVARS_OK);
  EXPECT_EQ_U32 (asi_nvvars_mbox_validate (mbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &info), ASI_NVVARS_OK);
  EXPECT_TRUE ((info.flags & ASI_NVVARS_MBOX_FLAG_END_OF_DXE_LOCKED) != 0u);

  free (work);
  free (mbox);
  free (store);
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
  RUN_TEST (test_runtime_set_variable_and_mailbox_sequence);
  RUN_TEST (test_runtime_mailbox_crc_and_corruption);
  RUN_TEST (test_runtime_attr_bounds_and_overflow_rejection);
  RUN_TEST (test_runtime_delete_variable_tombstones);
  RUN_TEST (test_bcdedit_bootsequence_cold_boot_roundtrip);
  RUN_TEST (test_hvc_id_0xc6000040_and_limits);
  RUN_TEST (test_asinv02_auth_metadata_roundtrip_and_v1_compat);
  RUN_TEST (test_64kib_dbx_payload_and_512kib_store);
  RUN_TEST (test_end_of_dxe_lock_enforcement);

  printf("\n=== AsiWinNvVarsFormat host unit tests: %d run, %d failed ===\n",
         g_tests_run, g_tests_failed);
  return (g_tests_failed == 0) ? 0 : 1;
}
