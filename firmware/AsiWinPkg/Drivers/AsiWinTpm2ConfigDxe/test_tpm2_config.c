/** @file
  test_tpm2_config.c: Pure C11 host unit test suite for AsiWinTpm2ConfigCore.

  Build & run (with AddressSanitizer + UndefinedBehaviorSanitizer):
    clang -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined \
      -O1 -g AsiWinTpm2ConfigCore.c test_tpm2_config.c -o /tmp/test_tpm2_config && \
      /tmp/test_tpm2_config

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "AsiWinTpm2ConfigCore.h"

#include <stdio.h>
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

typedef struct {
  uint64_t  expected_base;
  uint32_t  intf_id_lo;
  uint32_t  intf_id_hi;
  uint32_t  loc_state;
  uint32_t  cmd_buf_size;
  uint32_t  rsp_buf_size;
  uint32_t  read_count;
  bool      unexpected_addr;
} mock_crb_t;

static uint32_t
mock_crb_read32 (
  uint64_t  addr,
  void      *ctx
  )
{
  mock_crb_t  *m = (mock_crb_t *)ctx;
  uint64_t    off;

  m->read_count++;
  if (addr < m->expected_base) {
    m->unexpected_addr = true;
    return 0xFFFFFFFFu;
  }

  off = addr - m->expected_base;
  switch (off) {
    case ASI_TPM2_CRB_REG_LOC_STATE:     return m->loc_state;
    case ASI_TPM2_CRB_REG_INTF_ID_LO:    return m->intf_id_lo;
    case ASI_TPM2_CRB_REG_INTF_ID_HI:    return m->intf_id_hi;
    case ASI_TPM2_CRB_REG_CTRL_CMD_SIZE: return m->cmd_buf_size;
    case ASI_TPM2_CRB_REG_CTRL_RSP_SIZE: return m->rsp_buf_size;
    default:
      m->unexpected_addr = true;
      return 0xFFFFFFFFu;
  }
}

static void
init_apple_ftpm_mock (
  mock_crb_t  *m,
  uint64_t    base
  )
{
  memset (m, 0, sizeof (*m));
  m->expected_base = base;
  m->intf_id_lo    = ASI_TPM2_CRB_APPLE_INTF_ID_LO; /* 0x000A5311: CRB active, Ver 1 */
  m->intf_id_hi    = ASI_TPM2_CRB_APPLE_INTF_ID_HI; /* 0x0001106B: DID=1, VID=Apple */
  m->loc_state     = ASI_TPM2_LOC_STATE_REG_VALID | ASI_TPM2_LOC_STATE_ESTABLISHED;
  m->cmd_buf_size  = ASI_TPM2_CRB_DEFAULT_BUF_SIZE; /* 0xF80 */
  m->rsp_buf_size  = ASI_TPM2_CRB_DEFAULT_BUF_SIZE;
}

static void
test_canonical_constants (
  void
  )
{
  EXPECT_EQ_U64 (ASI_TPM2_CRB_BASE_DEFAULT, 0x0F4000000ULL);
  EXPECT_EQ_U64 (ASI_TPM2_CRB_SIZE, 0x5000ULL);
  EXPECT_EQ_U32 (ASI_TPM2_CRB_LOCALITIES, 5u);
  EXPECT_EQ_U32 (ASI_TPM2_CRB_REG_INTF_ID_LO, 0x30u);
  EXPECT_EQ_U32 (ASI_TPM2_CRB_REG_INTF_ID_HI, 0x34u);
  EXPECT_EQ_U32 (ASI_TPM2_CRB_APPLE_INTF_ID_HI, 0x0001106Bu);
  EXPECT_EQ_U32 (ASI_TPM2_CRB_APPLE_VID, 0x106Bu);
  EXPECT_EQ_U32 (ASI_TPM2_CRB_APPLE_INTF_ID_LO & ASI_TPM2_CRB_INTF_TYPE_MASK, 1u);
  EXPECT_EQ_U32 (ASI_TPM2_HASH_ALG_SHA256, 0x00000002u);
}

static void
test_apple_ftpm_fdt_activation (
  void
  )
{
  asi_tpm2_platform_hint_t  hint;
  asi_tpm2_probe_result_t   res;
  mock_crb_t                mock;

  memset (&hint, 0, sizeof (hint));
  hint.fdt_present = true;
  hint.fdt_base    = ASI_TPM2_CRB_BASE_DEFAULT;
  hint.fdt_size    = ASI_TPM2_CRB_SIZE;

  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);

  EXPECT_EQ_U32 (
    asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res),
    ASI_TPM2_PROBE_ACTIVE_APPLE_FTPM
    );
  EXPECT_TRUE (res.active);
  EXPECT_TRUE (res.is_apple_ftpm);
  EXPECT_TRUE (!mock.unexpected_addr);
  EXPECT_EQ_U32 (mock.read_count, 5u);
  EXPECT_EQ_U64 (res.base_addr, 0x0F4000000ULL);
  EXPECT_EQ_U64 (res.mmio_size, 0x5000ULL);
  EXPECT_EQ_U32 (res.vendor_id, 0x106Bu);
  EXPECT_EQ_U32 (res.device_id, 0x0001u);
  EXPECT_EQ_U32 (res.hash_mask, ASI_TPM2_HASH_ALG_SHA256);
}

static void
test_canonical_fallback_probe_without_fdt (
  void
  )
{
  asi_tpm2_platform_hint_t  hint;
  asi_tpm2_probe_result_t   res;
  mock_crb_t                mock;

  memset (&hint, 0, sizeof (hint));
  hint.allow_canonical_probe = true;

  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);

  EXPECT_EQ_U32 (
    asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res),
    ASI_TPM2_PROBE_ACTIVE_APPLE_FTPM
    );
  EXPECT_TRUE (res.active);
  EXPECT_EQ_U64 (res.base_addr, ASI_TPM2_CRB_BASE_DEFAULT);
  EXPECT_EQ_U32 (res.hash_mask, ASI_TPM2_HASH_ALG_SHA256);
}

static void
test_generic_crb_custom_fdt_base (
  void
  )
{
  asi_tpm2_platform_hint_t  hint;
  asi_tpm2_probe_result_t   res;
  mock_crb_t                mock;
  uint64_t                  custom_base = 0x0FED40000ULL;

  memset (&hint, 0, sizeof (hint));
  hint.fdt_present = true;
  hint.fdt_base    = custom_base;
  hint.fdt_size    = 0x5000ULL;

  init_apple_ftpm_mock (&mock, custom_base);
  mock.intf_id_hi = 0x00021014u; /* IBM/swtpm VID=0x1014, DID=0x0002 */

  EXPECT_EQ_U32 (
    asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res),
    ASI_TPM2_PROBE_ACTIVE_GENERIC_CRB
    );
  EXPECT_TRUE (res.active);
  EXPECT_TRUE (!res.is_apple_ftpm);
  EXPECT_EQ_U64 (res.base_addr, custom_base);
  EXPECT_EQ_U32 (res.vendor_id, 0x1014u);
  EXPECT_EQ_U32 (res.device_id, 0x0002u);
  EXPECT_EQ_U32 (res.hash_mask, ASI_TPM2_HASH_ALG_SHA256);
}

static void
test_safe_absence_zero_mmio_reads (
  void
  )
{
  asi_tpm2_platform_hint_t  hint;
  asi_tpm2_probe_result_t   res;
  mock_crb_t                mock;

  /* Case 1: QEMU virt without FDT TPM node -> zero MMIO probes! */
  memset (&hint, 0, sizeof (hint));
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);

  EXPECT_EQ_U32 (
    asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res),
    ASI_TPM2_PROBE_ABSENT
    );
  EXPECT_TRUE (!res.active);
  EXPECT_EQ_U32 (mock.read_count, 0u);
  EXPECT_EQ_U32 (res.hash_mask, 0u);

  /* Case 2: FDT status="disabled" suppresses probe even if canonical fallback set */
  memset (&hint, 0, sizeof (hint));
  hint.fdt_present           = true;
  hint.fdt_disabled          = true;
  hint.allow_canonical_probe = true;
  EXPECT_EQ_U32 (
    asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res),
    ASI_TPM2_PROBE_ERR_DISABLED
    );
  EXPECT_TRUE (!res.active);
  EXPECT_EQ_U32 (mock.read_count, 0u);
}

static void
test_invalid_registers_and_bad_addresses_rejected (
  void
  )
{
  asi_tpm2_platform_hint_t  hint;
  asi_tpm2_probe_result_t   res;
  mock_crb_t                mock;

  memset (&hint, 0, sizeof (hint));
  hint.fdt_present = true;
  hint.fdt_base    = ASI_TPM2_CRB_BASE_DEFAULT;
  hint.fdt_size    = ASI_TPM2_CRB_SIZE;

  /* 1. Bus float (0xFFFFFFFF) -> ABSENT */
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  mock.intf_id_lo = 0xFFFFFFFFu;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ABSENT);
  EXPECT_TRUE (!res.active);

  /* 2. Zeroed MMIO -> ABSENT */
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  mock.intf_id_lo = 0u;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ABSENT);
  EXPECT_TRUE (!res.active);

  /* 3. FIFO/TIS interface (InterfaceType == 0) -> ERR_NOT_CRB */
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  mock.intf_id_lo = 0x000A5310u;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_NOT_CRB);
  EXPECT_TRUE (!res.active);

  /* 4. Bad InterfaceVersion == 0 -> ERR_NOT_CRB */
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  mock.intf_id_lo = 0x000A5301u;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_NOT_CRB);
  EXPECT_TRUE (!res.active);

  /* 5. Invalid VID (0x0000 and 0xFFFF) -> ERR_BAD_VID */
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  mock.intf_id_hi = 0x00010000u;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_BAD_VID);
  EXPECT_TRUE (!res.active);

  mock.intf_id_hi = 0x0001FFFFu;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_BAD_VID);
  EXPECT_TRUE (!res.active);

  /* 6. LOC_STATE missing BIT7 RegValid -> ERR_BAD_LOC_STATE */
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  mock.loc_state = ASI_TPM2_LOC_STATE_ESTABLISHED;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_BAD_LOC_STATE);
  EXPECT_TRUE (!res.active);

  /* 7. Oversize / undersize CRB command/response buffer -> ERR_BAD_BUF_SIZE */
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  mock.cmd_buf_size = 0x100u;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_BAD_BUF_SIZE);
  EXPECT_TRUE (!res.active);

  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  mock.rsp_buf_size = 0x2000u;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_BAD_BUF_SIZE);
  EXPECT_TRUE (!res.active);

  /* 8. Unaligned FDT base address -> ERR_BAD_ADDRESS (zero MMIO reads) */
  init_apple_ftpm_mock (&mock, ASI_TPM2_CRB_BASE_DEFAULT);
  hint.fdt_base = ASI_TPM2_CRB_BASE_DEFAULT + 0x100ULL;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_BAD_ADDRESS);
  EXPECT_EQ_U32 (mock.read_count, 0u);

  /* 9. NULL arguments rejected cleanly */
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (NULL, mock_crb_read32, &mock, &res), ASI_TPM2_PROBE_ERR_INVALID_ARG);
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, mock_crb_read32, &mock, NULL), ASI_TPM2_PROBE_ERR_INVALID_ARG);
  hint.fdt_base = ASI_TPM2_CRB_BASE_DEFAULT;
  EXPECT_EQ_U32 (asi_tpm2_probe_crb (&hint, NULL, &mock, &res), ASI_TPM2_PROBE_ERR_INVALID_ARG);
}

int
main (
  void
  )
{
  RUN_TEST (test_canonical_constants);
  RUN_TEST (test_apple_ftpm_fdt_activation);
  RUN_TEST (test_canonical_fallback_probe_without_fdt);
  RUN_TEST (test_generic_crb_custom_fdt_base);
  RUN_TEST (test_safe_absence_zero_mmio_reads);
  RUN_TEST (test_invalid_registers_and_bad_addresses_rejected);

  printf ("\n=== AsiWinTpm2ConfigCore host unit tests: %d run, %d failed ===\n",
          g_tests_run, g_tests_failed);
  return (g_tests_failed == 0) ? 0 : 1;
}
