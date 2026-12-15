/** @file
  test_blackbox_dxe.c: Pure C11 host unit test suite for AsiWinBlackboxCore.

  Build & run (with AddressSanitizer + UndefinedBehaviorSanitizer):
    clang -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined \
      -O1 -g AsiWinBlackboxCore.c test_blackbox_dxe.c -o /tmp/test_blackbox_dxe && \
      /tmp/test_blackbox_dxe

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "AsiWinBlackboxCore.h"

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

static void
test_canonical_hvc_constants_and_crc32 (
  void
  )
{
  static const uint8_t  vec[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };

  EXPECT_EQ_U64 (HV_WIN_HVC_BLACKBOX, 0xC6000041ULL);
  EXPECT_EQ_U64 (ASI_BLACKBOX_HVC_OP_QUERY, 0ULL);
  EXPECT_EQ_U64 (ASI_BLACKBOX_HVC_OP_READ_AND_WIPE, 1ULL);
  EXPECT_EQ_U64 (HV_WIN_HVC_BOOT_HEALTH, 0xC6000042ULL);
  EXPECT_EQ_U64 (ASI_BOOT_HEALTH_HVC_OP_QUERY, 0ULL);
  EXPECT_EQ_U64 (ASI_BOOT_HEALTH_HVC_OP_CONFIRM, 1ULL);
  EXPECT_EQ_U32 (ASI_BLACKBOX_MAX_RECORD_SIZE, 4u * 1024u * 1024u);
  EXPECT_EQ_U32 (asi_blackbox_crc32 (vec, sizeof (vec)), 0xCBF43926u);
}

static void
test_asibb01_encode_validate_and_format (
  void
  )
{
  static const char      kTrace[] = "EL2 PANIC: Stage-2 W^X violation ESR=0x92000047 FAR=0xfffff80001234000\n";
  asi_blackbox_header_t  in_hdr;
  asi_blackbox_header_t  out_hdr;
  uint8_t                buf[512];
  size_t                 out_len;
  char                   info_str[512];
  size_t                 info_len;

  memset (&in_hdr, 0, sizeof (in_hdr));
  in_hdr.crash_reason    = 0x000000A5u;
  in_hdr.boot_seq        = 17ULL;
  in_hdr.timestamp_ticks = 0x112233445566ULL;
  in_hdr.active_slot     = ASI_BOOT_SLOT_B;
  in_hdr.boot_attempts   = 2u;
  in_hdr.flags           = ASI_BLACKBOX_FLAG_SANITIZED | ASI_BLACKBOX_FLAG_STAGE2_FAULT;

  out_len = 0u;
  EXPECT_EQ_U32 (
    asi_blackbox_encode (&in_hdr, (const uint8_t *)kTrace, strlen (kTrace), buf, sizeof (buf), &out_len),
    ASI_BB_OK
    );
  EXPECT_TRUE (memcmp (buf, "ASIBB01\0", 8u) == 0);
  EXPECT_EQ_U32 ((uint32_t)out_len, (uint32_t)(ASI_BLACKBOX_HEADER_SIZE + strlen (kTrace)));

  memset (&out_hdr, 0, sizeof (out_hdr));
  EXPECT_EQ_U32 (asi_blackbox_validate (buf, out_len, &out_hdr), ASI_BB_OK);
  EXPECT_EQ_U32 (out_hdr.version, ASI_BLACKBOX_VERSION);
  EXPECT_EQ_U32 (out_hdr.header_size, ASI_BLACKBOX_HEADER_SIZE);
  EXPECT_EQ_U32 (out_hdr.payload_size, (uint32_t)strlen (kTrace));
  EXPECT_EQ_U32 (out_hdr.crash_reason, 0x000000A5u);
  EXPECT_EQ_U64 (out_hdr.boot_seq, 17ULL);
  EXPECT_EQ_U64 (out_hdr.timestamp_ticks, 0x112233445566ULL);
  EXPECT_EQ_U32 (out_hdr.active_slot, ASI_BOOT_SLOT_B);
  EXPECT_EQ_U32 (out_hdr.boot_attempts, 2u);
  EXPECT_EQ_U32 (out_hdr.flags, ASI_BLACKBOX_FLAG_SANITIZED | ASI_BLACKBOX_FLAG_STAGE2_FAULT);

  /* Format volatile UEFI variable AsiWinLastCrashInfo */
  info_len = asi_blackbox_format_crash_info (&out_hdr, true, info_str, sizeof (info_str));
  EXPECT_TRUE (info_len > 0u);
  EXPECT_TRUE (strstr (info_str, "magic=ASIBB01\n") != NULL);
  EXPECT_TRUE (strstr (info_str, "reason=0x000000a5\n") != NULL);
  EXPECT_TRUE (strstr (info_str, "boot_seq=17\n") != NULL);
  EXPECT_TRUE (strstr (info_str, "active_slot=B\n") != NULL);
  EXPECT_TRUE (strstr (info_str, "persisted=1\n") != NULL);
  EXPECT_TRUE (strstr (info_str, "esp_path=\\EFI\\ASIWIN\\last_crash.bin\n") != NULL);

  /* Undersized output buffer fails safely */
  EXPECT_EQ_U32 ((uint32_t)asi_blackbox_format_crash_info (&out_hdr, false, info_str, 16u), 0u);

  /* Empty payload (header-only crash record) is valid */
  in_hdr.active_slot = ASI_BOOT_SLOT_A;
  EXPECT_EQ_U32 (asi_blackbox_encode (&in_hdr, NULL, 0u, buf, sizeof (buf), &out_len), ASI_BB_OK);
  EXPECT_EQ_U32 ((uint32_t)out_len, ASI_BLACKBOX_HEADER_SIZE);
  EXPECT_EQ_U32 (asi_blackbox_validate (buf, out_len, &out_hdr), ASI_BB_OK);
  EXPECT_EQ_U32 (out_hdr.payload_size, 0u);
  EXPECT_EQ_U32 (out_hdr.payload_crc32, 0u);
}

static void
test_asibb01_corruption_and_bounds_rejection (
  void
  )
{
  static const uint8_t   kPayload[] = { 'C', 'R', 'A', 'S', 'H', '_', 'L', 'O', 'G', '\n' };
  asi_blackbox_header_t  hdr;
  uint8_t                buf[256];
  uint8_t                corrupt[256];
  size_t                 out_len;
  size_t                 pos;

  memset (&hdr, 0, sizeof (hdr));
  hdr.crash_reason  = 0xDEAD0001u;
  hdr.boot_seq      = 3ULL;
  hdr.active_slot   = ASI_BOOT_SLOT_A;
  hdr.boot_attempts = 1u;
  hdr.flags         = ASI_BLACKBOX_FLAG_WDT_TIMEOUT;

  EXPECT_EQ_U32 (asi_blackbox_encode (&hdr, kPayload, sizeof (kPayload), buf, sizeof (buf), &out_len), ASI_BB_OK);

  /* Every single byte flip in header or payload must fail validation */
  for (pos = 0u; pos < out_len; pos++) {
    memcpy (corrupt, buf, out_len);
    corrupt[pos] ^= 0x01u;
    EXPECT_TRUE (asi_blackbox_validate (corrupt, out_len, NULL) != ASI_BB_OK);
  }

  /* Every truncated length must fail with TRUNCATED */
  for (pos = 0u; pos < out_len; pos++) {
    EXPECT_EQ_U32 (asi_blackbox_validate (buf, pos, NULL), ASI_BB_ERR_TRUNCATED);
  }

  /* Trailing byte fails with TRUNCATED */
  buf[out_len] = 0u;
  EXPECT_EQ_U32 (asi_blackbox_validate (buf, out_len + 1u, NULL), ASI_BB_ERR_TRUNCATED);

  /* > 4 MiB record rejected */
  EXPECT_EQ_U32 (asi_blackbox_validate (buf, ASI_BLACKBOX_MAX_RECORD_SIZE + 1u, NULL), ASI_BB_ERR_TOO_LARGE);

  /* Invalid active_slot (> 1) rejected on encode */
  hdr.active_slot = 2u;
  EXPECT_EQ_U32 (asi_blackbox_encode (&hdr, kPayload, sizeof (kPayload), buf, sizeof (buf), &out_len), ASI_BB_ERR_BAD_SLOT);
}

static void
test_boot_cfg_valid_profiles (
  void
  )
{
  /* Exact BootConfigGenerator.swift format for Profile A (gaming_wx) with CRLF */
  static const char  kProfileA[] =
    "# AsiWin EL2 Boot Configuration (WINESP:\\EFI\\ASIWIN\\boot.cfg)\r\n"
    "schema=1\r\n"
    "profile=gaming_wx\r\n"
    "el2_wx=1\r\n"
    "feat_nv2=0\r\n"
    "win_flags=0x0000000793cf13bf\r\n"
    "vault_guid=A51E1200-BA07-4F7D-8C2A-E127A0170001\r\n"
    "active_slot=A\r\n"
    "max_attempts=3\r\n"
    "soc_id=t8132\r\n"
    "board_id=j715\r\n"
    "boot_bin=asiwin-t8132-boot.bin\r\n"
    "whql_signed=0\r\n"
    "future_key=ignored_cleanly\r\n";

  /* Profile B (security_nv2) on Slot B */
  static const char  kProfileB[] =
    "profile = security_nv2\n"
    "active_slot = B\n"
    "win_flags = 0x00000007f3cf13bf\n"
    "feat_nv2 = 1\n"
    "el2_wx = 1\n"
    "max_attempts = 5\n"
    "whql_signed = 1\n";

  /* Minimal valid boot.cfg (defaults inferred) */
  static const char  kMinimal[] =
    "profile=gaming_wx\n"
    "active_slot=a\n"
    "win_flags=0x01cf13bf\n";

  asi_boot_cfg_t  cfg;
  char            summary[512];

  EXPECT_EQ_U32 (asi_boot_cfg_parse (kProfileA, strlen (kProfileA), &cfg), ASI_BB_OK);
  EXPECT_EQ_U32 (cfg.schema_version, 1u);
  EXPECT_EQ_U32 (cfg.profile, ASI_BOOT_PROFILE_GAMING_WX);
  EXPECT_EQ_U32 (cfg.active_slot, ASI_BOOT_SLOT_A);
  EXPECT_EQ_U64 (cfg.win_flags, ASI_WIN_FLAGS_PROFILE_GAMING_WX);
  EXPECT_TRUE (cfg.el2_wx);
  EXPECT_TRUE (!cfg.feat_nv2);
  EXPECT_EQ_U32 (cfg.max_attempts, 3u);
  EXPECT_TRUE (!cfg.whql_signed);
  EXPECT_TRUE (strcmp (cfg.soc_id, "t8132") == 0);
  EXPECT_TRUE (strcmp (cfg.board_id, "j715") == 0);
  EXPECT_TRUE (strcmp (cfg.boot_bin, "asiwin-t8132-boot.bin") == 0);
  EXPECT_TRUE (strcmp (cfg.vault_guid, "A51E1200-BA07-4F7D-8C2A-E127A0170001") == 0);

  EXPECT_EQ_U32 (asi_boot_cfg_parse (kProfileB, strlen (kProfileB), &cfg), ASI_BB_OK);
  EXPECT_EQ_U32 (cfg.profile, ASI_BOOT_PROFILE_SECURITY_NV2);
  EXPECT_EQ_U32 (cfg.active_slot, ASI_BOOT_SLOT_B);
  EXPECT_EQ_U64 (cfg.win_flags, ASI_WIN_FLAGS_PROFILE_SECURITY_NV2);
  EXPECT_TRUE (cfg.feat_nv2);
  EXPECT_TRUE (cfg.el2_wx);
  EXPECT_EQ_U32 (cfg.max_attempts, 5u);
  EXPECT_TRUE (cfg.whql_signed);

  EXPECT_TRUE (asi_boot_cfg_format_summary (&cfg, summary, sizeof (summary)) > 0u);
  EXPECT_TRUE (strstr (summary, "profile=security_nv2\n") != NULL);
  EXPECT_TRUE (strstr (summary, "active_slot=B\n") != NULL);
  EXPECT_TRUE (strstr (summary, "win_flags=0x00000007f3cf13bf\n") != NULL);

  EXPECT_EQ_U32 (asi_boot_cfg_parse (kMinimal, strlen (kMinimal), &cfg), ASI_BB_OK);
  EXPECT_EQ_U32 (cfg.profile, ASI_BOOT_PROFILE_GAMING_WX);
  EXPECT_EQ_U32 (cfg.active_slot, ASI_BOOT_SLOT_A);
  EXPECT_EQ_U64 (cfg.win_flags, 0x01CF13BFULL);
  EXPECT_EQ_U32 (cfg.max_attempts, 3u);
}

static void
test_boot_cfg_invalid_inputs_rejected (
  void
  )
{
  asi_boot_cfg_t  cfg;

  /* Unknown profile */
  {
    const char *s = "profile=turbo_unsafe\nactive_slot=A\nwin_flags=0x0000000793cf13bf\n";
    EXPECT_EQ_U32 (asi_boot_cfg_parse (s, strlen (s), &cfg), ASI_BB_ERR_INVALID_PROFILE);
  }

  /* Unknown active_slot */
  {
    const char *s = "profile=gaming_wx\nactive_slot=C\nwin_flags=0x0000000793cf13bf\n";
    EXPECT_EQ_U32 (asi_boot_cfg_parse (s, strlen (s), &cfg), ASI_BB_ERR_INVALID_SLOT);
  }

  /* Invalid win_flags (zero, malformed hex, trailing garbage) */
  {
    const char *s1 = "profile=gaming_wx\nactive_slot=A\nwin_flags=0x0\n";
    const char *s2 = "profile=gaming_wx\nactive_slot=A\nwin_flags=0x\n";
    const char *s3 = "profile=gaming_wx\nactive_slot=A\nwin_flags=0x123ZZ\n";
    EXPECT_EQ_U32 (asi_boot_cfg_parse (s1, strlen (s1), &cfg), ASI_BB_ERR_INVALID_FLAGS);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (s2, strlen (s2), &cfg), ASI_BB_ERR_INVALID_FLAGS);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (s3, strlen (s3), &cfg), ASI_BB_ERR_INVALID_FLAGS);
  }

  /* Profile <-> win_flags / feat_nv2 coherence mismatches */
  {
    /* gaming_wx with NV2 flags set */
    const char *m1 = "profile=gaming_wx\nactive_slot=A\nwin_flags=0x00000007f3cf13bf\n";
    /* gaming_wx with feat_nv2=1 */
    const char *m2 = "profile=gaming_wx\nactive_slot=A\nwin_flags=0x0000000793cf13bf\nfeat_nv2=1\n";
    /* security_nv2 missing NV2_NESTED bit */
    const char *m3 = "profile=security_nv2\nactive_slot=A\nwin_flags=0x0000000793cf13bf\n";
    /* security_nv2 with feat_nv2=0 */
    const char *m4 = "profile=security_nv2\nactive_slot=A\nwin_flags=0x00000007f3cf13bf\nfeat_nv2=0\n";

    EXPECT_EQ_U32 (asi_boot_cfg_parse (m1, strlen (m1), &cfg), ASI_BB_ERR_PROFILE_FLAG_MISMATCH);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (m2, strlen (m2), &cfg), ASI_BB_ERR_PROFILE_FLAG_MISMATCH);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (m3, strlen (m3), &cfg), ASI_BB_ERR_PROFILE_FLAG_MISMATCH);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (m4, strlen (m4), &cfg), ASI_BB_ERR_PROFILE_FLAG_MISMATCH);
  }

  /* Missing required fields */
  {
    const char *no_flags = "profile=gaming_wx\nactive_slot=A\n";
    const char *no_slot  = "profile=gaming_wx\nwin_flags=0x0000000793cf13bf\n";
    const char *no_prof  = "active_slot=A\nwin_flags=0x0000000793cf13bf\n";
    EXPECT_EQ_U32 (asi_boot_cfg_parse (no_flags, strlen (no_flags), &cfg), ASI_BB_ERR_MISSING_FIELD);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (no_slot, strlen (no_slot), &cfg), ASI_BB_ERR_MISSING_FIELD);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (no_prof, strlen (no_prof), &cfg), ASI_BB_ERR_MISSING_FIELD);
  }

  /* Syntax, schema, boolean, range, embedded NUL, and oversize checks */
  {
    const char  bad_syn[]   = "not_a_key_value_line\n";
    const char  bad_sch[]   = "schema=99\nprofile=gaming_wx\nactive_slot=A\nwin_flags=0x01\n";
    const char  bad_bool[]  = "profile=gaming_wx\nactive_slot=A\nwin_flags=0x01\nel2_wx=maybe\n";
    const char  bad_range[] = "profile=gaming_wx\nactive_slot=A\nwin_flags=0x01\nmax_attempts=0\n";
    const char  with_nul[]  = "profile=gaming_wx\0active_slot=A\nwin_flags=0x01\n";

    EXPECT_EQ_U32 (asi_boot_cfg_parse (bad_syn, strlen (bad_syn), &cfg), ASI_BB_ERR_SYNTAX);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (bad_sch, strlen (bad_sch), &cfg), ASI_BB_ERR_INVALID_SCHEMA);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (bad_bool, strlen (bad_bool), &cfg), ASI_BB_ERR_INVALID_BOOL);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (bad_range, strlen (bad_range), &cfg), ASI_BB_ERR_INVALID_RANGE);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (with_nul, sizeof (with_nul) - 1u, &cfg), ASI_BB_ERR_SYNTAX);
    EXPECT_EQ_U32 (asi_boot_cfg_parse (bad_syn, ASI_BOOT_CFG_MAX_FILE_SIZE + 1u, &cfg), ASI_BB_ERR_TOO_LARGE);
  }
}

static void
write_le32_test (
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
write_le64_test (
  uint8_t   *p,
  uint64_t  v
  )
{
  write_le32_test (p, (uint32_t)(v & 0xFFFFFFFFu));
  write_le32_test (p + 4u, (uint32_t)(v >> 32));
}

static void
test_el2_hv_blackbox_hdr_392_validation (
  void
  )
{
  static const char      kLog[] = "EL2 W^X panic captured (secrets redacted)\n";
  uint8_t                rec[ASI_BLACKBOX_EL2_HEADER_SIZE + 64u + 64u];
  size_t                 total_len;
  uint32_t               crc;
  asi_blackbox_header_t  out_hdr;
  char                   info_str[512];

  memset (rec, 0, sizeof (rec));
  memcpy (rec + 0x00u, "ASIBB01\0", 8u);
  write_le32_test (rec + 0x08u, ASI_BLACKBOX_VERSION);
  write_le32_test (rec + 0x0Cu, ASI_BLACKBOX_EL2_HEADER_SIZE);
  write_le32_test (rec + 0x10u, 0u);  /* crc32 placeholder */
  write_le32_test (rec + 0x14u, 1u);  /* valid_crash = 1 */
  write_le64_test (rec + 0x18u, 99ULL); /* boot_id */
  write_le64_test (rec + 0x20u, 123456789ULL); /* panic_timestamp_ns */
  write_le32_test (rec + 0x28u, 4u);  /* HV_PANIC_WX_VIOLATION */
  write_le32_test (rec + 0x2Cu, 3u);  /* crashing_cpu */
  write_le32_test (rec + 0x30u, 10u); /* num_cpus */
  write_le64_test (rec + 0x38u, 0xFFFF800000123456ULL); /* elr_el2 */
  write_le64_test (rec + 0x40u, 0x0000000092000047ULL); /* esr_el2 */
  write_le64_test (rec + 0x48u, 0xFFFFF80004001000ULL); /* far_el2 */
  write_le32_test (rec + 0x16Cu, 2u); /* trace_count */
  write_le32_test (rec + 0x174u, (uint32_t)strlen (kLog)); /* log_len */

  memcpy (rec + ASI_BLACKBOX_EL2_HEADER_SIZE + 64u, kLog, strlen (kLog));
  total_len = ASI_BLACKBOX_EL2_HEADER_SIZE + 64u + strlen (kLog);

  crc = asi_blackbox_crc32 (rec, total_len);
  write_le32_test (rec + 0x10u, crc);

  memset (&out_hdr, 0, sizeof (out_hdr));
  EXPECT_EQ_U32 (asi_blackbox_validate (rec, total_len, &out_hdr), ASI_BB_OK);
  EXPECT_TRUE (out_hdr.is_el2_full_record);
  EXPECT_EQ_U32 (out_hdr.header_size, ASI_BLACKBOX_EL2_HEADER_SIZE);
  EXPECT_EQ_U64 (out_hdr.boot_seq, 99ULL);
  EXPECT_EQ_U32 (out_hdr.crash_reason, 4u);
  EXPECT_EQ_U32 (out_hdr.crashing_cpu, 3u);
  EXPECT_EQ_U64 (out_hdr.elr_el2, 0xFFFF800000123456ULL);
  EXPECT_EQ_U64 (out_hdr.esr_el2, 0x0000000092000047ULL);
  EXPECT_EQ_U64 (out_hdr.far_el2, 0xFFFFF80004001000ULL);
  EXPECT_EQ_U32 (out_hdr.trace_count, 2u);
  EXPECT_EQ_U32 (out_hdr.log_len, (uint32_t)strlen (kLog));

  EXPECT_TRUE (asi_blackbox_format_crash_info (&out_hdr, true, info_str, sizeof (info_str)) > 0u);
  EXPECT_TRUE (strstr (info_str, "elr_el2=0xffff800000123456\n") != NULL);
  EXPECT_TRUE (strstr (info_str, "esr_el2=0x0000000092000047\n") != NULL);
  EXPECT_TRUE (strstr (info_str, "far_el2=0xfffff80004001000\n") != NULL);

  /* Bit flip in elr_el2 must fail CRC32 */
  rec[0x38u] ^= 0x01u;
  EXPECT_EQ_U32 (asi_blackbox_validate (rec, total_len, NULL), ASI_BB_ERR_BAD_CRC);
  rec[0x38u] ^= 0x01u;

  /* valid_crash == 0 with forged CRC must be rejected */
  write_le32_test (rec + 0x10u, 0u);
  write_le32_test (rec + 0x14u, 0u);
  crc = asi_blackbox_crc32 (rec, total_len);
  write_le32_test (rec + 0x10u, crc);
  EXPECT_EQ_U32 (asi_blackbox_validate (rec, total_len, NULL), ASI_BB_ERR_BAD_VERSION);
}

int
main (
  void
  )
{
  RUN_TEST (test_canonical_hvc_constants_and_crc32);
  RUN_TEST (test_asibb01_encode_validate_and_format);
  RUN_TEST (test_asibb01_corruption_and_bounds_rejection);
  RUN_TEST (test_el2_hv_blackbox_hdr_392_validation);
  RUN_TEST (test_boot_cfg_valid_profiles);
  RUN_TEST (test_boot_cfg_invalid_inputs_rejected);

  printf ("\n=== AsiWinBlackboxCore host unit tests: %d run, %d failed ===\n",
          g_tests_run, g_tests_failed);
  return (g_tests_failed == 0) ? 0 : 1;
}
