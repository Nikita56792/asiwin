/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * test_dma_wx.c - Unit tests for DART DMA Lockdown Planner, Thin-EL2 Stage-2 W^X
 * Enforcer & SENR (0xF4008000) Sanitizer (Wave 12 Phase 1)
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hv_win_dma_wx.h"

static int g_tests_run = 0;
static int g_tests_passed = 0;
static int g_assertions = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        g_assertions++;                                                                         \
        if (!(cond)) {                                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                     \
            exit(1);                                                                            \
        }                                                                                       \
    } while (0)

#define RUN_TEST(fn)                                                                            \
    do {                                                                                        \
        g_tests_run++;                                                                          \
        fn();                                                                                   \
        g_tests_passed++;                                                                       \
        printf("[PASS] %s\n", #fn);                                                             \
    } while (0)

#define TEST_M4_PHYS_BASE   0x10000000000ULL
#define TEST_M4_GUEST_BASE  0x10010000000ULL /* 256 MiB EL2 reserved below guest RAM */
#define TEST_M4_GUEST_SIZE  (16ULL * 1024ULL * 1024ULL * 1024ULL) /* 16 GiB */
#define TEST_USB_DART_MMIO  0x502F80000ULL
#define TEST_PCIE_DART_MMIO 0x691008000ULL
#define TEST_MSI_DOORBELL   0x690004000ULL
#define TEST_VAULT_BUF_PA   0x10004000000ULL /* Inside EL2 RAM */
#define TEST_SENR_FLAGS     0x0000000793CF13BFULL

static void test_dart_usb_and_pcie_lockdown(void)
{
    /* 1. USB DART (dart-usb1 on M4 T8132, DART-T8110, 4-level >= 64 GiB IOVA) */
    hv_dart_lockdown_cfg_t usb_cfg;
    memset(&usb_cfg, 0, sizeof(usb_cfg));
    usb_cfg.controller = HV_DART_DEV_USB1;
    usb_cfg.version = HV_DART_VER_T8110;
    usb_cfg.sid_count = 16u;
    usb_cfg.active_sid_mask = 0x0003u; /* SIDs 0 and 1 */
    usb_cfg.bypass_sid_mask = 0u;      /* Zero bypass on USB! */
    usb_cfg.dart_mmio_base = TEST_USB_DART_MMIO;
    usb_cfg.dart_mmio_size = 0x4000ULL;
    usb_cfg.phys_ram_base = TEST_M4_PHYS_BASE;
    usb_cfg.guest_ram_base = TEST_M4_GUEST_BASE;
    usb_cfg.guest_ram_size = TEST_M4_GUEST_SIZE;

    hv_dart_lockdown_plan_t usb_plan;
    CHECK(hv_dart_plan_init(&usb_plan, &usb_cfg));
    CHECK(usb_plan.valid);
    CHECK(usb_plan.four_level);
    CHECK(usb_plan.lock_ttbr_config);
    CHECK(usb_plan.unmap_dart_mmio_s2);
    CHECK(usb_plan.l0_tables == 1u);
    CHECK(usb_plan.l1_tables == 1u);
    CHECK(usb_plan.l2_tables == 512u); /* 16 GiB / 32 MiB */
    CHECK(usb_plan.mapped_16k_pages == (TEST_M4_GUEST_SIZE >> 14));

    /* Verify BYPASS_DART & BYPASS_DAPF are CLEARED and XLAT_EN is SET on SID 0..1 */
    for (uint32_t sid = 0; sid < 2u; sid++) {
        uint32_t tcr = usb_plan.sid_tcr[sid];
        CHECK((tcr & HV_DART_T8110_TCR_XLAT_EN) != 0u);
        CHECK((tcr & HV_DART_T8110_TCR_FOUR_LEVEL) != 0u);
        CHECK((tcr & (HV_DART_T8110_TCR_BYPASS_DART | HV_DART_T8110_TCR_BYPASS_DAPF)) == 0u);
    }
    CHECK(usb_plan.sid_tcr[5] == 0u); /* Unused SID disabled */

    /* Register Vault buffer & SART MMIO as forbidden */
    CHECK(hv_dart_plan_add_forbidden(&usb_plan, TEST_VAULT_BUF_PA, 0x100000ULL,
                                     HV_DART_FORBID_VAULT));

    /* Guest RAM DMA allowed */
    CHECK(hv_dart_plan_validate_dma(&usb_plan, 0u, TEST_M4_GUEST_BASE + 0x10000ULL,
                                    TEST_M4_GUEST_BASE + 0x10000ULL, 16384ULL, true) ==
          HV_DART_DMA_ALLOW);

    /* EL2 RAM, DART MMIO, Vault, inactive SID, IOVA!=PA, overflow all denied */
    CHECK(hv_dart_plan_validate_dma(&usb_plan, 0u, TEST_M4_PHYS_BASE, TEST_M4_PHYS_BASE,
                                    16384ULL, true) == HV_DART_DMA_DENY_EL2_RAM);
    CHECK(hv_dart_plan_validate_dma(&usb_plan, 0u, TEST_USB_DART_MMIO, TEST_USB_DART_MMIO,
                                    4096ULL, true) == HV_DART_DMA_DENY_MMIO);
    CHECK(hv_dart_plan_validate_dma(&usb_plan, 5u, TEST_M4_GUEST_BASE, TEST_M4_GUEST_BASE,
                                    4096ULL, true) == HV_DART_DMA_DENY_INACTIVE_SID);
    CHECK(hv_dart_plan_validate_dma(&usb_plan, 0u, TEST_M4_GUEST_BASE,
                                    TEST_M4_GUEST_BASE + 0x4000ULL, 4096ULL, true) ==
          HV_DART_DMA_DENY_IOVA_PA_MISMATCH);
    CHECK(hv_dart_plan_validate_dma(&usb_plan, 0u, UINT64_MAX - 10ULL, UINT64_MAX - 10ULL,
                                    100ULL, true) == HV_DART_DMA_DENY_OVERFLOW);

    /* Materialize T8110 16 KiB PTE for guest RAM vs EL2 RAM */
    uint64_t pte = 0ULL;
    CHECK(hv_dart_plan_materialize_l2_pte(&usb_plan, TEST_M4_GUEST_BASE + 0x40000ULL,
                                          true, true, &pte));
    CHECK((pte & HV_DART_PTE_VALID) != 0ULL);
    CHECK(((pte & HV_DART_T8110_PADDR_MASK) << HV_DART_T8110_PADDR_SHIFT) ==
          (TEST_M4_GUEST_BASE + 0x40000ULL));
    CHECK(!hv_dart_plan_materialize_l2_pte(&usb_plan, TEST_M4_PHYS_BASE + 0x4000ULL,
                                           true, true, &pte));
    CHECK(pte == 0ULL);

    /* 2. PCIe DART (dart-apcie0) preserving MSI bypass SID 15 */
    hv_dart_lockdown_cfg_t pcie_cfg = usb_cfg;
    pcie_cfg.controller = HV_DART_DEV_APCIE0;
    pcie_cfg.active_sid_mask = (1ULL << 1) | (1ULL << 15);
    pcie_cfg.bypass_sid_mask = (1ULL << 15); /* Hardware MSI bypass SID */
    pcie_cfg.dart_mmio_base = TEST_PCIE_DART_MMIO;
    pcie_cfg.has_msi_doorbell = true;
    pcie_cfg.msi_doorbell_pa = TEST_MSI_DOORBELL;
    pcie_cfg.msi_doorbell_size = 0x4000ULL;

    hv_dart_lockdown_plan_t pcie_plan;
    CHECK(hv_dart_plan_init(&pcie_plan, &pcie_cfg));
    CHECK((pcie_plan.sid_tcr[1] & HV_DART_T8110_TCR_XLAT_EN) != 0u);
    CHECK((pcie_plan.sid_tcr[1] & (HV_DART_T8110_TCR_BYPASS_DART | HV_DART_T8110_TCR_BYPASS_DAPF)) == 0u);
    CHECK(pcie_plan.sid_tcr[15] == (HV_DART_T8110_TCR_BYPASS_DART | HV_DART_T8110_TCR_BYPASS_DAPF));

    /* Bypass SID 15 can hit MSI doorbell, NOT EL2 RAM or arbitrary guest RAM */
    CHECK(hv_dart_plan_validate_dma(&pcie_plan, 15u, TEST_MSI_DOORBELL, TEST_MSI_DOORBELL,
                                    4ULL, true) == HV_DART_DMA_ALLOW);
    CHECK(hv_dart_plan_validate_dma(&pcie_plan, 15u, TEST_M4_PHYS_BASE, TEST_M4_PHYS_BASE,
                                    4ULL, true) == HV_DART_DMA_DENY_EL2_RAM);
    CHECK(hv_dart_plan_validate_dma(&pcie_plan, 15u, TEST_M4_GUEST_BASE, TEST_M4_GUEST_BASE,
                                    4ULL, true) == HV_DART_DMA_DENY_BYPASS_NOT_MSI);

    /* Reject plan where ALL active SIDs are bypassed */
    pcie_cfg.active_sid_mask = (1ULL << 15);
    CHECK(!hv_dart_plan_init(&pcie_plan, &pcie_cfg));
}

static void test_stage2_wx_enforcer(void)
{
    hv_win_wx_state_t wx;
    CHECK(hv_win_wx_init(&wx, TEST_M4_PHYS_BASE, TEST_M4_GUEST_BASE, TEST_M4_GUEST_SIZE,
                         TEST_SENR_FLAGS, 0x001Fu) == HV_WX_OK);

    /* Register EL2 .text, .rodata, Vault, fTPM, ANS-FW protected ranges */
    CHECK(hv_win_wx_add_el2_region(&wx, TEST_M4_PHYS_BASE + 0x0000000ULL, 0x0100000ULL,
                                   HV_EL2_REGION_TEXT) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, TEST_M4_PHYS_BASE + 0x0100000ULL, 0x0100000ULL,
                                   HV_EL2_REGION_RODATA) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, TEST_M4_PHYS_BASE + 0x0400000ULL, 0x0200000ULL,
                                   HV_EL2_REGION_VAULT) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, TEST_M4_PHYS_BASE + 0x0600000ULL, 0x0100000ULL,
                                   HV_EL2_REGION_FTPM) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, TEST_M4_PHYS_BASE + 0x0700000ULL, 0x0200000ULL,
                                   HV_EL2_REGION_ANS_FW) == HV_WX_OK);
    CHECK(hv_win_wx_lock_el2_regions(&wx) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, TEST_M4_PHYS_BASE + 0x0900000ULL, 0x4000ULL,
                                   HV_EL2_REGION_DATA) == HV_WX_ERR_ALREADY_LOCKED);

    /* Map 64 MiB guest RAM as RW, plus a pre-EBS RWX loader block */
    CHECK(hv_win_wx_map_guest(&wx, TEST_M4_GUEST_BASE, TEST_M4_GUEST_BASE,
                              64ULL * 1024ULL * 1024ULL, HV_S2_PERM_RW) == HV_WX_OK);
    CHECK(hv_win_wx_map_guest(&wx, TEST_M4_GUEST_BASE + 0x08000000ULL,
                              TEST_M4_GUEST_BASE + 0x08000000ULL,
                              0x100000ULL, HV_S2_PERM_RWX) == HV_WX_OK);

    /* ExitBootServices: permanently enforces W^X & strips W from pre-EBS RWX */
    CHECK(hv_win_wx_exit_boot_services(&wx) == HV_WX_OK);
    CHECK(hv_win_wx_verify_invariants(&wx));

    uint32_t perms = 0u;
    CHECK(hv_win_wx_query_page(&wx, TEST_M4_GUEST_BASE + 0x08000000ULL, NULL, &perms));
    CHECK(perms == HV_S2_PERM_RX); /* W stripped! */

    /* Split middle 2 MiB kernel .text region to locked RX */
    uint64_t ktext = TEST_M4_GUEST_BASE + 0x01000000ULL;
    CHECK(hv_win_wx_lock_code_region(&wx, ktext, 0x00200000ULL) == HV_WX_OK);
    CHECK(hv_win_wx_query_page(&wx, ktext - HV_WX_PAGE_SIZE, NULL, &perms));
    CHECK(perms == HV_S2_PERM_RW);
    CHECK(hv_win_wx_query_page(&wx, ktext, NULL, &perms));
    CHECK(perms == HV_S2_PERM_RX);
    CHECK(hv_win_wx_query_page(&wx, ktext + 0x00200000ULL, NULL, &perms));
    CHECK(perms == HV_S2_PERM_RW);

    /* Post-EBS RWX/WX escalation MUST fail! */
    CHECK(hv_win_wx_set_perms(&wx, TEST_M4_GUEST_BASE, 0x4000ULL, HV_S2_PERM_RWX) ==
          HV_WX_ERR_WX_VIOLATION);
    CHECK(hv_win_wx_set_perms(&wx, TEST_M4_GUEST_BASE, 0x4000ULL, HV_S2_PERM_W | HV_S2_PERM_X) ==
          HV_WX_ERR_WX_VIOLATION);
    CHECK(hv_win_wx_map_guest(&wx, TEST_M4_GUEST_BASE + 0x10000000ULL,
                              TEST_M4_GUEST_BASE + 0x10000000ULL,
                              0x4000ULL, HV_S2_PERM_RWX) == HV_WX_ERR_WX_VIOLATION);

    /* Downgrading locked RX code back to RW MUST fail! */
    CHECK(hv_win_wx_set_perms(&wx, ktext, 0x4000ULL, HV_S2_PERM_RW) == HV_WX_ERR_CODE_LOCKED);

    /* Attempting to map EL2 RAM / Vault / fTPM into guest Stage-2 MUST fail! */
    CHECK(hv_win_wx_map_guest(&wx, TEST_M4_GUEST_BASE + 0x20000000ULL,
                              TEST_M4_PHYS_BASE + 0x0400000ULL,
                              0x4000ULL, HV_S2_PERM_R) == HV_WX_ERR_EL2_PROTECTED);

    /* Stage-2 PTE encoding rejects RWX and sets XN on RW */
    uint64_t pte = 0ULL;
    CHECK(!hv_win_wx_encode_s2_pte(TEST_M4_GUEST_BASE, HV_S2_PERM_RWX, &pte));
    CHECK(hv_win_wx_encode_s2_pte(TEST_M4_GUEST_BASE, HV_S2_PERM_RW, &pte));
    CHECK((pte & HV_S2_PTE_XN_ALL) == HV_S2_PTE_XN_ALL);
    CHECK(hv_win_wx_encode_s2_pte(TEST_M4_GUEST_BASE, HV_S2_PERM_RX, &pte));
    CHECK((pte & HV_S2_PTE_XN_ALL) == 0ULL);
    CHECK((pte & HV_S2_PTE_S2AP_RW) == HV_S2_PTE_S2AP_RO);

    CHECK(hv_win_wx_verify_invariants(&wx));
}

static void test_senr_register_sanitization(void)
{
    hv_win_wx_state_t wx;
    CHECK(hv_win_wx_init(&wx, TEST_M4_PHYS_BASE, TEST_M4_GUEST_BASE, TEST_M4_GUEST_SIZE,
                         TEST_SENR_FLAGS, 0x001Fu) == HV_WX_OK);

    /* Verify initial magic & flags */
    uint32_t val = 0u;
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_SCAP, 4u, &val) == HV_SENR_OK);
    CHECK(val == (HV_SENR_MAGIC_HI | 0x001Fu));
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_FLGL, 4u, &val) == HV_SENR_OK);
    CHECK(val == (uint32_t)(TEST_SENR_FLAGS & 0xFFFFFFFFULL));
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_FLGH, 4u, &val) == HV_SENR_OK);
    CHECK(val == (uint32_t)(TEST_SENR_FLAGS >> 32));

    /* Valid RW writes: BLDP [10..100], BLKB [0..255], AMIC [0..1] */
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLDP, 4u, 10u) == HV_SENR_OK);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLDP, 4u, 100u) == HV_SENR_OK);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLKB, 4u, 255u) == HV_SENR_OK);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_AMIC, 4u, 1u) == HV_SENR_OK);

    /* Out-of-range RW writes MUST be rejected & leave stored values unchanged */
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLDP, 4u, 9u) ==
          HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLDP, 4u, 101u) ==
          HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLKB, 4u, 256u) ==
          HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_AMIC, 4u, 2u) ==
          HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLDP, 4u, &val) == HV_SENR_OK);
    CHECK(val == 100u);

    /* RO register spoofing (FLGL, FLGH, SCAP, SENR_CAPS, TMPC, LIDC, ALSL, HANG, ASTS) MUST be rejected */
    const uint32_t ro_regs[] = {
        HV_SENR_REG_ALSL, HV_SENR_REG_SCAP, HV_SENR_REG_LIDC, HV_SENR_REG_HANG,
        HV_SENR_REG_TMPC, HV_SENR_REG_TMPG, HV_SENR_REG_TMPB, HV_SENR_REG_ACON,
        HV_SENR_REG_ASTS, HV_SENR_REG_FLGL, HV_SENR_REG_FLGH, HV_SENR_REG_SENR_CAPS
    };
    for (size_t i = 0; i < sizeof(ro_regs) / sizeof(ro_regs[0]); i++) {
        CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + ro_regs[i], 4u, 0xDEADBEEFu) ==
              HV_SENR_ERR_READ_ONLY);
    }
    /* Thermal cap & standby floor bounds */
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_THERM_CAP_PCT, 4u, 24u) ==
          HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_THERM_CAP_PCT, 4u, 101u) ==
          HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_THERM_CAP_PCT, 4u, 80u) ==
          HV_SENR_OK);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_STANDBY_FLOOR, 4u, 101u) ==
          HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_STANDBY_FLOOR, 4u, 50u) ==
          HV_SENR_OK);
    /* FLGL / SCAP must remain untouched */
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_FLGL, 4u, &val) == HV_SENR_OK);
    CHECK(val == (uint32_t)(TEST_SENR_FLAGS & 0xFFFFFFFFULL));

    /* EVTS RW1C: clears latched bit 0, rejects reserved bits */
    hv_win_senr_el2_raise_event(&wx, 0x1u);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_EVTS, 4u, 0x80000000u) ==
          HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_EVTS, 4u, 0x1u) == HV_SENR_OK);
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_EVTS, 4u, &val) == HV_SENR_OK);
    CHECK(val == 0u);

    /* EL2 temp setter clamps out-of-range readings to safe 3082 dK (35.0 C) */
    hv_win_senr_el2_set_temps(&wx, 100u, 9999u, 3200u);
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_TMPC, 4u, &val) == HV_SENR_OK);
    CHECK(val == HV_SENR_TEMP_FALLBACK_DK);
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_TMPG, 4u, &val) == HV_SENR_OK);
    CHECK(val == HV_SENR_TEMP_FALLBACK_DK);
    CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_TMPB, 4u, &val) == HV_SENR_OK);
    CHECK(val == 3200u);
}

int main(void)
{
    RUN_TEST(test_dart_usb_and_pcie_lockdown);
    RUN_TEST(test_stage2_wx_enforcer);
    RUN_TEST(test_senr_register_sanitization);

    printf("ALL DMA_WX TESTS PASSED: %d/%d tests (%d assertions)\n",
           g_tests_passed, g_tests_run, g_assertions);
    return 0;
}
