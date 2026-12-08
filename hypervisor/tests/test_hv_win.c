/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * Comprehensive host C11 unit test suite for unified-m1n1-win:
 *   - hv_win_vgic (GICv3 distributor/redistributor, SiliconCamp 0004..0010 fixes,
 *                  Windows HAL running-priority preemption, VENG1=0, HCR_EL2.VI,
 *                  byte-lane IPRIORITYR, EOImode 0, deferred ACTIVE-without-EOI)
 *   - hv_win_msi  (Dynamic AIC3 high-IRQ -> SPI 512..767 translation & inverse)
 *   - hv_win_psci (ADT-driven multi-cluster PSCI topology for T6041 16c/14c,
 *                  T6040, T8132, T8112, T6020/T6021, T8103)
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hv_win.h"
#include "hv_win_agx.h"
#include "hv_win_aop.h"
#include "hv_win_msi.h"
#include "hv_win_pcie.h"
#include "hv_win_psci.h"
#include "hv_win_tpm.h"
#include "hv_win_vgic.h"
#include "hv_win_vmid.h"
#include "hv_win_vuart.h"
#include "hv_win_xhci.h"
#include "hv_win_cam.c"
#include "hv_win_cppc.c"
#include "hv_win_sleep.c"

/* SoC chip IDs */
#define TEST_T8103 0x8103u
#define TEST_T8112 0x8112u
#define TEST_T8132 0x8132u
#define TEST_T6020 0x6020u
#define TEST_T6021 0x6021u
#define TEST_T6040 0x6040u
#define TEST_T6041 0x6041u

static int g_tests_run;
static int g_tests_passed;
static int g_assertions;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_assertions++;                                                                            \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);      \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define RUN_TEST(fn)                                                                               \
    do {                                                                                           \
        g_tests_run++;                                                                             \
        fn();                                                                                      \
        g_tests_passed++;                                                                          \
        printf("[PASS] %s\n", #fn);                                                                \
    } while (0)

/* ============================================================================
 * Mock EL2 hardware backend for vGIC host testing
 * ============================================================================ */

struct aic_event {
    u32 aic_irq;
    bool masked;
};

struct aff_event {
    u32 aic_irq;
    int cpu;
};

struct mock_hw {
    u32 num_cpus;
    int current_cpu;
    u64 mpidr[MAX_CPUS];
    u64 lrs[MAX_CPUS][HV_WIN_VGIC_MAX_LRS];
    u64 vmcr[MAX_CPUS];
    bool vi[MAX_CPUS];
    u32 ipi_count[MAX_CPUS];

    struct aic_event mask_log[128];
    u32 mask_log_len;

    struct aff_event aff_log[64];
    u32 aff_log_len;
};

static struct mock_hw g_hw;

static u64 mock_read_lr(int cpu, u32 lr)
{
    CHECK(cpu >= 0 && cpu < MAX_CPUS && lr < HV_WIN_VGIC_MAX_LRS);
    return g_hw.lrs[cpu][lr];
}

static void mock_write_lr(int cpu, u32 lr, u64 val)
{
    CHECK(cpu >= 0 && cpu < MAX_CPUS && lr < HV_WIN_VGIC_MAX_LRS);
    g_hw.lrs[cpu][lr] = val;
}

static u32 mock_num_lrs(int cpu)
{
    (void)cpu;
    return HV_WIN_VGIC_MAX_LRS;
}

static u64 mock_read_vmcr(int cpu)
{
    CHECK(cpu >= 0 && cpu < MAX_CPUS);
    return g_hw.vmcr[cpu];
}

static void mock_write_vmcr(int cpu, u64 val)
{
    CHECK(cpu >= 0 && cpu < MAX_CPUS);
    g_hw.vmcr[cpu] = val;
}

static void mock_set_vi(int cpu, bool asserted)
{
    CHECK(cpu >= 0 && cpu < MAX_CPUS);
    g_hw.vi[cpu] = asserted;
}

static void mock_aic_set_mask(u32 aic_irq, bool masked)
{
    if (g_hw.mask_log_len < 128u) {
        g_hw.mask_log[g_hw.mask_log_len].aic_irq = aic_irq;
        g_hw.mask_log[g_hw.mask_log_len].masked = masked;
        g_hw.mask_log_len++;
    }
}

static void mock_aic_set_affinity(u32 aic_irq, int cpu)
{
    if (g_hw.aff_log_len < 64u) {
        g_hw.aff_log[g_hw.aff_log_len].aic_irq = aic_irq;
        g_hw.aff_log[g_hw.aff_log_len].cpu = cpu;
        g_hw.aff_log_len++;
    }
}

static int mock_smp_id(void)
{
    return g_hw.current_cpu;
}

static u64 mock_smp_get_mpidr(int cpu)
{
    CHECK(cpu >= 0 && (u32)cpu < g_hw.num_cpus);
    return g_hw.mpidr[cpu];
}

static int mock_smp_get_id(u64 mpidr)
{
    u64 target = mpidr & 0xFFFFFFULL;
    for (u32 i = 0; i < g_hw.num_cpus; i++) {
        if ((g_hw.mpidr[i] & 0xFFFFFFULL) == target)
            return (int)i;
    }
    return -1;
}

static void mock_smp_send_ipi(int cpu)
{
    CHECK(cpu >= 0 && (u32)cpu < g_hw.num_cpus);
    g_hw.ipi_count[cpu]++;
}

static const struct hv_win_vgic_ops g_mock_vgic_ops = {
    .read_lr = mock_read_lr,
    .write_lr = mock_write_lr,
    .num_lrs = mock_num_lrs,
    .read_vmcr = mock_read_vmcr,
    .write_vmcr = mock_write_vmcr,
    .set_vi = mock_set_vi,
    .aic_set_mask = mock_aic_set_mask,
    .aic_set_affinity = mock_aic_set_affinity,
    .smp_id = mock_smp_id,
    .smp_get_mpidr = mock_smp_get_mpidr,
    .smp_get_id = mock_smp_get_id,
    .smp_send_ipi = mock_smp_send_ipi,
};

static void setup_t6041_16c_hw(u64 pa_bits)
{
    memset(&g_hw, 0, sizeof(g_hw));
    g_hw.num_cpus = 16;
    /* Cluster 0: 4E (0x0..0x3), Cluster 1: 6P (0x10100..0x10105), Cluster 2: 6P (0x10200..0x10205) */
    for (u32 i = 0; i < 4; i++)
        g_hw.mpidr[i] = 0x80000000ULL | i;
    for (u32 i = 0; i < 6; i++)
        g_hw.mpidr[4 + i] = 0x80010100ULL | i;
    for (u32 i = 0; i < 6; i++)
        g_hw.mpidr[10 + i] = 0x80010200ULL | i;
    for (u32 i = 0; i < 16; i++)
        g_hw.vmcr[i] = (0xFFULL << HV_ICH_VMCR_VPMR_SHIFT);

    hv_win_msi_reset();
    hv_win_vgic_set_ops(&g_mock_vgic_ops);
    CHECK(hv_win_vgic_init_state(16, pa_bits) == 0);
}

static void setup_t8132_10c_hw(void)
{
    memset(&g_hw, 0, sizeof(g_hw));
    g_hw.num_cpus = 10;
    /* Cluster 0: 6E (0x0..0x5), Cluster 1: 4P (0x10100..0x10103) */
    for (u32 i = 0; i < 6; i++)
        g_hw.mpidr[i] = 0x80000000ULL | i;
    for (u32 i = 0; i < 4; i++)
        g_hw.mpidr[6 + i] = 0x80010100ULL | i;
    for (u32 i = 0; i < 10; i++)
        g_hw.vmcr[i] = (0xFFULL << HV_ICH_VMCR_VPMR_SHIFT);

    hv_win_msi_reset();
    hv_win_vgic_set_ops(&g_mock_vgic_ops);
    CHECK(hv_win_vgic_init_state(10, 42) == 0);
}

static void setup_t8112_8c_hw(void)
{
    memset(&g_hw, 0, sizeof(g_hw));
    g_hw.num_cpus = 8;
    for (u32 i = 0; i < 4; i++)
        g_hw.mpidr[i] = 0x80000000ULL | i;
    for (u32 i = 0; i < 4; i++)
        g_hw.mpidr[4 + i] = 0x80010100ULL | i;
    for (u32 i = 0; i < 8; i++)
        g_hw.vmcr[i] = (0xFFULL << HV_ICH_VMCR_VPMR_SHIFT);

    hv_win_msi_reset();
    hv_win_vgic_set_ops(&g_mock_vgic_ops);
    CHECK(hv_win_vgic_init_state(8, 36) == 0);
}

static bool gicd_rw(u64 off, u64 *val, bool write, int width)
{
    return hv_win_vgic_dist_access(NULL, hv_win_vgic_dist_base() + off, val, write, width);
}

static bool gicr_rw(u32 cpu, u64 off, u64 *val, bool write, int width)
{
    u64 addr = hv_win_vgic_redist_base() + (u64)cpu * HV_WIN_VGIC_REDIST_STRIDE + off;
    return hv_win_vgic_redist_access(NULL, addr, val, write, width);
}

/* ============================================================================
 * Test 1: Dynamic address window (36-bit vs >36-bit PA) & multi-SoC geometry
 * ============================================================================ */

static void test_vgic_window_and_geometry(void)
{
    u64 dist = 0, redist = 0;

    /* M1 (T8103) / M2 (T8112): 36-bit PA -> 0xF00000000 / 0xF10000000 */
    hv_win_vgic_select_window(36, &dist, &redist);
    CHECK(dist == 0x0F0000000ULL);
    CHECK(redist == 0x0F1000000ULL);

    /* M4 (T8132) / M4 Max (T6041): 40/42/44-bit PA -> 0x5000000000 / 0x5100000000 */
    hv_win_vgic_select_window(40, &dist, &redist);
    CHECK(dist == 0x5000000000ULL);
    CHECK(redist == 0x5100000000ULL);

    hv_win_vgic_select_window(42, &dist, &redist);
    CHECK(dist == 0x5000000000ULL);
    CHECK(redist == 0x5100000000ULL);

    hv_win_vgic_select_window(44, &dist, &redist);
    CHECK(dist == 0x5000000000ULL);
    CHECK(redist == 0x5100000000ULL);

    setup_t8112_8c_hw();
    CHECK(hv_win_vgic_num_cpus() == 8);
    CHECK(hv_win_vgic_dist_base() == 0x0F0000000ULL);
    CHECK(hv_win_vgic_redist_base() == 0x0F1000000ULL);

    setup_t6041_16c_hw(42);
    CHECK(hv_win_vgic_num_cpus() == 16);
    CHECK(hv_win_vgic_dist_base() == 0x5000000000ULL);
    CHECK(hv_win_vgic_redist_base() == 0x5100000000ULL);
}

/* ============================================================================
 * Test 2: Address-based redistributor frame decode for all 16 CPUs (T6041)
 * ============================================================================ */

static void test_vgic_redist_decode_all_16_cpus(void)
{
    setup_t6041_16c_hw(42);
    g_hw.current_cpu = 0; /* All accesses originate from boot CPU 0 */

    struct hv_win_vgic_redist_addr dec;
    CHECK(!hv_win_vgic_redist_decode(0x50FFFF0000ULL, 0x5100000000ULL, 16, &dec));
    CHECK(!hv_win_vgic_redist_decode(0x5100000000ULL + 16ULL * 0x20000ULL, 0x5100000000ULL, 16,
                                     &dec));

    for (u32 cpu = 0; cpu < 16; cpu++) {
        u64 frame_base = 0x5100000000ULL + (u64)cpu * 0x20000ULL;

        /* Verify address decoder formula (addr - base) / 0x20000 */
        CHECK(hv_win_vgic_redist_decode(frame_base + GICR_WAKER, 0x5100000000ULL, 16, &dec));
        CHECK(dec.cpu == cpu);
        CHECK(dec.reg == GICR_WAKER);

        CHECK(hv_win_vgic_redist_decode(frame_base + GICR_ISENABLER0, 0x5100000000ULL, 16, &dec));
        CHECK(dec.cpu == cpu);
        CHECK(dec.reg == GICR_ISENABLER0);

        /* GICR_TYPER: check MPIDR affinity, Processor_Number, Last bit, and zero LPI/DPGS bits */
        u64 typer = 0;
        CHECK(gicr_rw(cpu, GICR_TYPER, &typer, false, 3));
        CHECK(((typer >> 8) & 0xFFFFULL) == cpu);
        CHECK((typer & (GICR_TYPER_PLPIS | GICR_TYPER_VLPIS | GICR_TYPER_DIRECT_LPI |
                        GICR_TYPER_DPGS)) == 0);
        if (cpu == 15)
            CHECK((typer & GICR_TYPER_LAST) != 0);
        else
            CHECK((typer & GICR_TYPER_LAST) == 0);

        u64 expected_aff = (g_hw.mpidr[cpu] & 0xFFFFFFULL);
        CHECK(((typer >> 32) & 0xFFFFFFULL) == expected_aff);

        /* GICR_PIDR2 advertises GICv3 */
        u64 pidr2 = 0;
        CHECK(gicr_rw(cpu, GICR_PIDR2, &pidr2, false, 2));
        CHECK(pidr2 == 0x30u);

        /* GICR_WAKER reset = ProcessorSleep|ChildrenAsleep (0x6), clearing wakes immediately */
        u64 waker = 0;
        CHECK(gicr_rw(cpu, GICR_WAKER, &waker, false, 2));
        CHECK(waker == (GICR_WAKER_PROCESSOR_SLEEP | GICR_WAKER_CHILDREN_ASLEEP));

        u64 wake_cmd = waker & ~GICR_WAKER_PROCESSOR_SLEEP; /* RMW preserving ChildrenAsleep bit */
        CHECK(gicr_rw(cpu, GICR_WAKER, &wake_cmd, true, 2));
        CHECK(gicr_rw(cpu, GICR_WAKER, &waker, false, 2));
        CHECK(waker == 0);

        /* Putting PE back to sleep sets both bits */
        u64 sleep_cmd = GICR_WAKER_PROCESSOR_SLEEP;
        CHECK(gicr_rw(cpu, GICR_WAKER, &sleep_cmd, true, 2));
        CHECK(gicr_rw(cpu, GICR_WAKER, &waker, false, 2));
        CHECK(waker == (GICR_WAKER_PROCESSOR_SLEEP | GICR_WAKER_CHILDREN_ASLEEP));

        /* GICR_CTLR: EnableLPIs, DPG*, RWP, UWP stay 0 */
        u64 ctlr_w = 0xFFFFFFFFULL;
        CHECK(gicr_rw(cpu, GICR_CTLR, &ctlr_w, true, 2));
        u64 ctlr_r = 0xDEAD;
        CHECK(gicr_rw(cpu, GICR_CTLR, &ctlr_r, false, 2));
        CHECK(ctlr_r == 0);
    }

    /* Out-of-bounds CPU 16 access must fault (return false) */
    u64 dummy = 0;
    CHECK(!gicr_rw(16, GICR_TYPER, &dummy, false, 3));
}

/* ============================================================================
 * Test 3: SiliconCamp 0004..0010 conformance fixes
 * ============================================================================ */

static void test_vgic_conformance_0004_0010(void)
{
    setup_t6041_16c_hw(42);
    u64 val = 0;

    /* 0009: GICD_CTLR DS=1 layout -> reset is DS|ARE|EnableGrp1 (bit 1, NOT bit 0) */
    CHECK(gicd_rw(GICD_CTLR, &val, false, 2));
    CHECK(val == (GICD_CTLR_DS | GICD_CTLR_ARE | GICD_CTLR_ENABLE_GRP1));
    CHECK((val & GICD_CTLR_ENABLE_GRP0) == 0);
    CHECK((val & GICD_CTLR_RWP) == 0);

    /* 0006: GICD_TYPER has No1N=1 and LPIS=0 */
    CHECK(gicd_rw(GICD_TYPER, &val, false, 2));
    CHECK((val & GICD_TYPER_NO1N) != 0);
    CHECK((val & GICD_TYPER_LPIS) == 0);
    CHECK((val & GICD_TYPER_ITLINES_MASK) == 31u);

    /* 0006: GICD_IROUTER.IRM (bit 31) normalized to 0 on store and read-back */
    u64 route_w = GICD_IROUTER_IRM | 0x00010205ULL; /* CPU 15 (cluster2 core5) + IRM */
    CHECK(gicd_rw(GICD_IROUTER32 + (100u - 32u) * 8u, &route_w, true, 3));
    u64 route_r = 0;
    CHECK(gicd_rw(GICD_IROUTER32 + (100u - 32u) * 8u, &route_r, false, 3));
    CHECK((route_r & GICD_IROUTER_IRM) == 0);
    CHECK(route_r == 0x00010205ULL);
    CHECK(g_hw.aff_log_len == 1 && g_hw.aff_log[0].aic_irq == 100 && g_hw.aff_log[0].cpu == 15);

    /* 0004: Unknown MPIDR in GICD_IROUTER does not pass cpu=-1 to aic_set_affinity */
    u64 bad_route = 0x00010909ULL;
    CHECK(gicd_rw(GICD_IROUTER32 + (101u - 32u) * 8u, &bad_route, true, 3));
    CHECK(g_hw.aff_log_len == 1); /* Still 1, bad MPIDR was guarded */

    /* 0007: GICD_IGROUPR0 is RES0, GICD_IGROUPR1..31 always report Group 1 */
    CHECK(gicd_rw(GICD_IGROUPR0, &val, false, 2));
    CHECK(val == 0);
    u64 grp0_attempt = 0;
    CHECK(gicd_rw(GICD_IGROUPR0 + 4u, &grp0_attempt, true, 2));
    CHECK(gicd_rw(GICD_IGROUPR0 + 4u, &val, false, 2));
    CHECK(val == 0xFFFFFFFFu);

    /* 0008: GICD_ISACTIVER W1S and GICD_ICACTIVER W1C over shared bitmap */
    u64 act_bits = (1ULL << 5) | (1ULL << 12);
    CHECK(gicd_rw(GICD_ISACTIVER0 + 4u, &act_bits, true, 2));
    CHECK(gicd_rw(GICD_ISACTIVER0 + 4u, &val, false, 2));
    CHECK(val == act_bits);
    CHECK(gicd_rw(GICD_ICACTIVER0 + 4u, &val, false, 2));
    CHECK(val == act_bits);

    u64 clr_bit = (1ULL << 5);
    CHECK(gicd_rw(GICD_ICACTIVER0 + 4u, &clr_bit, true, 2));
    CHECK(gicd_rw(GICD_ISACTIVER0 + 4u, &val, false, 2));
    CHECK(val == (1ULL << 12));
    CHECK(gicd_rw(GICD_ICACTIVER0 + 4u, &val, false, 2));
    CHECK(val == (1ULL << 12));

    /* 0007: GICD_ISPENDR / GICD_ICPENDR read-back & W1S/W1C */
    u64 pend_bits = (1ULL << 7);
    CHECK(gicd_rw(GICD_ISPENDR0 + 8u, &pend_bits, true, 2));
    CHECK(gicd_rw(GICD_ISPENDR0 + 8u, &val, false, 2));
    CHECK(val == pend_bits);
    CHECK(gicd_rw(GICD_ICPENDR0 + 8u, &pend_bits, true, 2));
    CHECK(gicd_rw(GICD_ISPENDR0 + 8u, &val, false, 2));
    CHECK(val == 0);

    /* 0004: GICD_ISENABLER unmasks AIC (false), GICD_ICENABLER masks AIC (true), RWP stays 0 */
    g_hw.mask_log_len = 0;
    u64 en_bit = (1ULL << 4); /* Bank 2, bit 4 -> SPI 68 */
    CHECK(gicd_rw(GICD_ISENABLER0 + 8u, &en_bit, true, 2));
    CHECK(g_hw.mask_log_len == 1 && g_hw.mask_log[0].aic_irq == 68 && !g_hw.mask_log[0].masked);
    CHECK(gicd_rw(GICD_ICENABLER0 + 8u, &en_bit, true, 2));
    CHECK(g_hw.mask_log_len == 2 && g_hw.mask_log[1].aic_irq == 68 && g_hw.mask_log[1].masked);
    CHECK(gicd_rw(GICD_CTLR, &val, false, 2));
    CHECK((val & GICD_CTLR_RWP) == 0);

    /* 0007: GICR SGI-frame enable/pending/active banks are independent & strict W1S */
    u64 sgi0 = 1ULL << 0;
    u64 sgi1 = 1ULL << 1;
    u64 ppi18 = 1ULL << 18;
    u64 zero = 0;

    CHECK(gicr_rw(0, GICR_ISENABLER0, &sgi0, true, 2));
    CHECK(gicr_rw(0, GICR_ISENABLER0, &zero, true, 2)); /* Writing 0 must NOT clear sgi0! */
    CHECK(gicr_rw(0, GICR_ISENABLER0, &val, false, 2));
    CHECK(val == sgi0);
    CHECK(gicr_rw(0, GICR_ISACTIVER0, &val, false, 2));
    CHECK(val == 0); /* Must NOT leak into active0! */

    CHECK(gicr_rw(0, GICR_ISPENDR0, &ppi18, true, 2));
    CHECK(gicr_rw(0, GICR_ISPENDR0, &val, false, 2));
    CHECK(val == ppi18);
    CHECK(gicr_rw(0, GICR_ISENABLER0, &val, false, 2));
    CHECK(val == sgi0);
    CHECK(gicr_rw(0, GICR_ISACTIVER0, &val, false, 2));
    CHECK(val == 0);

    /* 0009: Group 1 bit 1 gating (setting bit 0 alone must keep delivery disabled) */
    u64 ctlr_grp0_only = GICD_CTLR_DS | GICD_CTLR_ARE | GICD_CTLR_ENABLE_GRP0;
    CHECK(gicd_rw(GICD_CTLR, &ctlr_grp0_only, true, 2));
    CHECK(!hv_win_vgic_irq_enabled(0, 0)); /* SGI 0 enabled in GICR, but Grp1 is OFF! */

    /* Queue SGI 0 (enabled in GICR, gated by Grp1=0) and SGI 1 (disabled in GICR) */
    hv_win_vgic_queue_irq(0, 0, HV_WIN_VGIC_Q_SGI);
    hv_win_vgic_queue_irq(0, 0, HV_WIN_VGIC_Q_SGI); /* Duplicate must coalesce */
    hv_win_vgic_queue_irq(0, 1, HV_WIN_VGIC_Q_SGI);

    /* 0010: Change SGI 0 priority to 0x30 while queued, then turn on Group 1 (bit 1) */
    u64 prio_sgi0 = 0x30;
    CHECK(gicr_rw(0, GICR_IPRIORITYR0 + 0u, &prio_sgi0, true, 0));
    u64 ctlr_grp1 = GICD_CTLR_DS | GICD_CTLR_ARE | GICD_CTLR_ENABLE_GRP1;
    CHECK(gicd_rw(GICD_CTLR, &ctlr_grp1, true, 2)); /* Drains SGI 0, keeps disabled SGI 1 queued */

    CHECK(g_hw.vi[0] == true);
    CHECK(hv_win_vgic_do_iar1(0) == 0);
    CHECK(hv_win_vgic_running_priority(0) == 0x30); /* Delivered at updated priority 0x30! */
    hv_win_vgic_do_eoir1(0, 0);
    CHECK(hv_win_vgic_do_iar1(0) == HV_WIN_VGIC_SPURIOUS_ID); /* No duplicate SGI 0! */

    /* Now enable SGI 1 -> queued SGI 1 drains immediately without resending! */
    CHECK(gicr_rw(0, GICR_ISENABLER0, &sgi1, true, 2));
    CHECK(g_hw.vi[0] == true);
    CHECK(hv_win_vgic_do_iar1(0) == 1);
    hv_win_vgic_do_eoir1(0, 1);

    /* 0007: Compaction check — disabled SGI 2 ahead of enabled SGI 3 must NOT block SGI 3 */
    u64 sgi3 = 1ULL << 3;
    CHECK(gicr_rw(0, GICR_ISENABLER0, &sgi3, true, 2));
    hv_win_vgic_queue_irq(0, 2, HV_WIN_VGIC_Q_SGI); /* Disabled */
    hv_win_vgic_queue_irq(0, 3, HV_WIN_VGIC_Q_SGI); /* Enabled */
    hv_win_vgic_drain_pending(0);
    CHECK(hv_win_vgic_do_iar1(0) == 3);
    hv_win_vgic_do_eoir1(0, 3);

    /* 0010: Aligned 32-bit read of GICR_IPRIORITYR4 must return stored value, NOT corrupt it */
    u64 ppi_word = 0x50403020ULL;
    CHECK(gicr_rw(0, GICR_IPRIORITYR0 + 16u, &ppi_word, true, 2));
    u64 read_buf = 0xDEADBEEFULL;
    CHECK(gicr_rw(0, GICR_IPRIORITYR0 + 16u, &read_buf, false, 2));
    CHECK(read_buf == 0x50403020ULL);
    /* Second read confirms it was not clobbered by read_buf */
    read_buf = 0;
    CHECK(gicr_rw(0, GICR_IPRIORITYR0 + 16u, &read_buf, false, 2));
    CHECK(read_buf == 0x50403020ULL);
}

/* ============================================================================
 * Test 4: Windows HAL byte-lane IPRIORITYR writes & reads (GICR + GICD)
 * ============================================================================ */

static void test_vgic_windows_byte_lane_ipriorityr(void)
{
    setup_t6041_16c_hw(42);

    /* Initialize GICR_IPRIORITYR4 (PPIs 16, 17, 18, 19) to 0xA0 each */
    u64 w = 0xA0A0A0A0ULL;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 16u, &w, true, 2));

    /* Byte-lane write to offset 0 (PPI 16) must NOT clobber PPI 17, 18, 19! */
    u64 b0 = 0x20;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 16u, &b0, true, 0));
    u64 b1 = 0x40;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 17u, &b1, true, 0));
    u64 b2 = 0x60;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 18u, &b2, true, 0));
    u64 b3 = 0x80;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 19u, &b3, true, 0));

    CHECK(hv_win_vgic_get_priority(5, 16) == 0x20);
    CHECK(hv_win_vgic_get_priority(5, 17) == 0x40);
    CHECK(hv_win_vgic_get_priority(5, 18) == 0x60);
    CHECK(hv_win_vgic_get_priority(5, 19) == 0x80);

    /* Re-write only byte 0 -> bytes 1, 2, 3 must remain intact */
    u64 b0_new = 0x10;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 16u, &b0_new, true, 0));
    u64 check_word = 0;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 16u, &check_word, false, 2));
    CHECK(check_word == 0x80604010ULL);

    /* Byte-lane reads */
    u64 rb = 0;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 18u, &rb, false, 0));
    CHECK(rb == 0x60);

    /* Halfword write to PPI 18..19 */
    u64 hw = 0xC0B0ULL;
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 18u, &hw, true, 1));
    CHECK(gicr_rw(5, GICR_IPRIORITYR0 + 16u, &check_word, false, 2));
    CHECK(check_word == 0xC0B04010ULL);

    /* Distributor byte-lane writes to SPIs 512..515 (T6041 MSI window) */
    u64 d_init = 0x90807060ULL;
    CHECK(gicd_rw(GICD_IPRIORITYR0 + 512u, &d_init, true, 2));
    u64 d_byte = 0x38;
    CHECK(gicd_rw(GICD_IPRIORITYR0 + 513u, &d_byte, true, 0));
    CHECK(hv_win_vgic_get_priority(0, 512) == 0x60);
    CHECK(hv_win_vgic_get_priority(0, 513) == 0x38);
    CHECK(hv_win_vgic_get_priority(0, 514) == 0x80);
    CHECK(hv_win_vgic_get_priority(0, 515) == 0x90);

    /* Distributor bytes 0..31 are RES0/WI under ARE=1 */
    u64 res_try = 0x55;
    CHECK(gicd_rw(GICD_IPRIORITYR0 + 17u, &res_try, true, 0));
    u64 res_out = 0xFF;
    CHECK(gicd_rw(GICD_IPRIORITYR0 + 17u, &res_out, false, 0));
    CHECK(res_out == 0);
}

/* ============================================================================
 * Test 5: Windows HAL running-priority preemption, VENG1=0, HCR_EL2.VI,
 *         EOImode 0, and deferred ACTIVE-without-EOI
 * ============================================================================ */

static void test_vgic_windows_preemption_and_deferred_active(void)
{
    setup_t6041_16c_hw(42);
    int cpu = 0;

    /* Map T6041 PCIe0 MSI AIC 2071..2102 -> SPI 512..543 and ANS2 2583 -> SPI 544 */
    u32 spi_msi = 0, spi_ans2 = 0;
    CHECK(hv_win_msi_map_range(2071, 32, "pcie0-msi", &spi_msi) == 0 && spi_msi == 512);
    CHECK(hv_win_msi_map_irq(2583, "ans2-nvme", &spi_ans2) == 0 && spi_ans2 == 544);

    /* Enable PPI 18 (vtimer), SPI 512 (PCIe MSI), SPI 544 (ANS2 NVMe), SPI 827 (WDT) */
    u64 ppi18_mask = 1ULL << HV_WIN_VGIC_PPI_VTIMER;
    CHECK(gicr_rw(cpu, GICR_ISENABLER0, &ppi18_mask, true, 2));
    u64 spi512_mask = 1ULL << (512u % 32u);
    CHECK(gicd_rw(GICD_ISENABLER0 + (512u / 32u) * 4u, &spi512_mask, true, 2));
    u64 spi544_mask = 1ULL << (544u % 32u);
    CHECK(gicd_rw(GICD_ISENABLER0 + (544u / 32u) * 4u, &spi544_mask, true, 2));
    u64 spi827_mask = 1ULL << (827u % 32u);
    CHECK(gicd_rw(GICD_ISENABLER0 + (827u / 32u) * 4u, &spi827_mask, true, 2));

    /* Program Windows-style priorities via byte-lane writes:
     *   PPI 18 (clock timer) = 0x40 (high IRQL)
     *   SPI 512 (PCIe MSI)   = 0xA0 (device IRQL)
     *   SPI 544 (ANS2 NVMe)  = 0xA0 (same device IRQL)
     *   SPI 827 (Watchdog)   = 0xC0 (lower IRQL)
     */
    u64 p_timer = 0x40, p_dev = 0xA0, p_low = 0xC0;
    CHECK(gicr_rw(cpu, GICR_IPRIORITYR0 + 18u, &p_timer, true, 0));
    CHECK(gicd_rw(GICD_IPRIORITYR0 + 512u, &p_dev, true, 0));
    CHECK(gicd_rw(GICD_IPRIORITYR0 + 544u, &p_dev, true, 0));
    CHECK(gicd_rw(GICD_IPRIORITYR0 + 827u, &p_low, true, 0));

    /* Verify VENG1=0 and EOImode=0 enforcement */
    hv_win_vgic_write_ctlr(cpu, 0xFF);
    CHECK(hv_win_vgic_read_ctlr(cpu) == (4ULL << 8)); /* PRIbits=4, EOImode=0 */
    CHECK((g_hw.vmcr[cpu] & (HV_ICH_VMCR_VENG0 | HV_ICH_VMCR_VENG1 | HV_ICH_VMCR_VEOIM)) == 0);

    hv_win_vgic_write_pmr(cpu, 0xFF);
    CHECK(hv_win_vgic_read_pmr(cpu) == 0xFF);
    CHECK((g_hw.vmcr[cpu] & HV_ICH_VMCR_VENG1) == 0);
    CHECK(hv_win_vgic_running_priority(cpu) == 0xFF);

    /* 1) Physical AIC3 IRQ 2071 (PCIe MSI -> SPI 512, prio 0xA0) arrives */
    g_hw.mask_log_len = 0;
    hv_win_vgic_deliver_aic_irq(cpu, 2071);
    CHECK(g_hw.mask_log_len == 1 && g_hw.mask_log[0].aic_irq == 2071 && g_hw.mask_log[0].masked);
    CHECK(g_hw.vi[cpu] == true);

    /* PMR masking (Windows raises IRQL to 0x80 -> masks 0xA0!) */
    hv_win_vgic_write_pmr(cpu, 0x80);
    CHECK(g_hw.vi[cpu] == false);
    CHECK(hv_win_vgic_do_iar1(cpu) == HV_WIN_VGIC_SPURIOUS_ID);

    /* Lower IRQL (PMR -> 0xFF) -> VI re-asserts */
    hv_win_vgic_write_pmr(cpu, 0xFF);
    CHECK(g_hw.vi[cpu] == true);

    /* Acknowledge SPI 512 -> transitions to ACTIVE (0b10), RPR becomes 0xA0, VI drops */
    CHECK(hv_win_vgic_do_iar1(cpu) == 512);
    CHECK(hv_win_vgic_running_priority(cpu) == 0xA0);
    CHECK(g_hw.vi[cpu] == false);

    /* 2) DEFERRED ACTIVE-WITHOUT-EOI: leave SPI 512 ACTIVE while other IRQs arrive! */
    /* Same-priority ANS2 (AIC 2583 -> SPI 544, prio 0xA0) and lower-priority WDT (827, prio 0xC0) */
    hv_win_vgic_deliver_aic_irq(cpu, 2583);
    hv_win_vgic_deliver_aic_irq(cpu, 827);
    /* Neither 0xA0 nor 0xC0 can preempt running_priority 0xA0 -> VI MUST remain 0! */
    CHECK(g_hw.vi[cpu] == false);
    CHECK(hv_win_vgic_do_iar1(cpu) == HV_WIN_VGIC_SPURIOUS_ID);

    /* 3) Higher-priority timer PPI 18 (prio 0x40 < running_priority 0xA0) arrives -> PREEMPTS! */
    CHECK(hv_win_vgic_inject_irq(cpu, HV_WIN_VGIC_PPI_VTIMER, 0x40, false, true, false, 0));
    CHECK(g_hw.vi[cpu] == true);
    CHECK(hv_win_vgic_do_iar1(cpu) == HV_WIN_VGIC_PPI_VTIMER);
    CHECK(hv_win_vgic_running_priority(cpu) == 0x40);
    CHECK(g_hw.vi[cpu] == false);

    /* 4) EOI timer PPI 18 (EOImode 0) -> RPR restores to still-active SPI 512 (0xA0)! */
    hv_win_vgic_do_eoir1(cpu, HV_WIN_VGIC_PPI_VTIMER);
    CHECK(hv_win_vgic_running_priority(cpu) == 0xA0);
    CHECK(g_hw.vi[cpu] == false); /* 544 (0xA0) and 827 (0xC0) still blocked by active 512! */

    /* 5) Re-trigger SPI 512 while STILL ACTIVE without EOI -> coalesces to Active+Pending (0b11) */
    CHECK(hv_win_vgic_inject_irq(cpu, 512, 0xA0, false, true, false, 0));
    CHECK(g_hw.vi[cpu] == false); /* Active+Pending MUST NOT re-signal while active! */
    CHECK(hv_win_vgic_do_iar1(cpu) == HV_WIN_VGIC_SPURIOUS_ID);

    /* 6) Finally EOI SPI 512 -> Active+Pending transitions to Pending (0b01), RPR=0xFF, VI=1! */
    g_hw.mask_log_len = 0;
    hv_win_vgic_do_eoir1(cpu, 512);
    /* EOI must unmask exact physical AIC3 IRQ 2071 (NOT 512!) */
    CHECK(g_hw.mask_log_len == 1 && g_hw.mask_log[0].aic_irq == 2071 && !g_hw.mask_log[0].masked);
    CHECK(hv_win_vgic_running_priority(cpu) == 0xFF);
    CHECK(g_hw.vi[cpu] == true);

    /* Drain remaining pending interrupts in priority order: 512 & 544 (both 0xA0) before 827 (0xC0) */
    u32 first = hv_win_vgic_do_iar1(cpu);
    CHECK(first == 512 || first == 544);
    hv_win_vgic_do_eoir1(cpu, first);

    u32 second = hv_win_vgic_do_iar1(cpu);
    CHECK((second == 512 || second == 544) && second != first);
    g_hw.mask_log_len = 0;
    hv_win_vgic_do_eoir1(cpu, second);
    u32 expected_unmask = (second == 544) ? 2583u : 2071u;
    CHECK(g_hw.mask_log_len == 1 && g_hw.mask_log[0].aic_irq == expected_unmask &&
          !g_hw.mask_log[0].masked);

    /* Finally lowest-priority WDT (827, prio 0xC0) is delivered and unmasks AIC 827 */
    CHECK(g_hw.vi[cpu] == true);
    CHECK(hv_win_vgic_do_iar1(cpu) == 827);
    g_hw.mask_log_len = 0;
    hv_win_vgic_do_eoir1(cpu, 827);
    CHECK(g_hw.mask_log_len == 1 && g_hw.mask_log[0].aic_irq == 827 && !g_hw.mask_log[0].masked);
    CHECK(g_hw.vi[cpu] == false);
    CHECK(hv_win_vgic_running_priority(cpu) == 0xFF);

    /* ICC_IGRPEN1_EL1 disable/enable gating */
    CHECK(hv_win_vgic_inject_irq(cpu, HV_WIN_VGIC_PPI_VTIMER, 0x40, false, true, false, 0));
    CHECK(g_hw.vi[cpu] == true);
    hv_win_vgic_write_igrpen1(cpu, 0);
    CHECK(g_hw.vi[cpu] == false);
    CHECK(hv_win_vgic_do_iar1(cpu) == HV_WIN_VGIC_SPURIOUS_ID);
    hv_win_vgic_write_igrpen1(cpu, 1);
    CHECK(g_hw.vi[cpu] == true);
    CHECK(hv_win_vgic_do_iar1(cpu) == HV_WIN_VGIC_PPI_VTIMER);
    hv_win_vgic_do_eoir1(cpu, HV_WIN_VGIC_PPI_VTIMER);
}

/* ============================================================================
 * Test 6: Dynamic AIC3 high-IRQ / MSI translation (T6041, T8132, T8112)
 * ============================================================================ */

static void test_msi_translation_t6041_t8132_t8112(void)
{
    /* --- T6041 (M4 Max): PCIe0 MSI 2071..2102 + ANS2 2583 + ANS mbox 1530..1533 + UART 1559 --- */
    hv_win_msi_reset();

    u32 pcie_spi = 0, ans2_spi = 0, mbox_spi = 0, uart_spi = 0;
    CHECK(hv_win_msi_map_range(2071, 32, "t6041-pcie0", &pcie_spi) == 0);
    CHECK(pcie_spi == 512);
    CHECK(hv_win_msi_map_irq(2583, "t6041-ans2", &ans2_spi) == 0);
    CHECK(ans2_spi == 544);
    CHECK(hv_win_msi_map_range(1530, 4, "t6041-ans-mbox", &mbox_spi) == 0);
    CHECK(mbox_spi == 545);
    CHECK(hv_win_msi_map_irq(1559, "t6041-uart0", &uart_spi) == 0);
    CHECK(uart_spi == 549);

    /* Exact bijection across all 32 PCIe MSI vectors 2071..2102 */
    for (u32 i = 0; i < 32; i++) {
        CHECK(hv_win_msi_aic_to_guest(2071u + i) == 512u + i);
        CHECK(hv_win_msi_guest_to_aic(512u + i) == 2071u + i);
        CHECK(hv_win_msi_is_translated_spi(512u + i));
    }

    /* ANS2 2583, mailbox 1530..1533, UART 1559 */
    CHECK(hv_win_msi_aic_to_guest(2583) == 544);
    CHECK(hv_win_msi_guest_to_aic(544) == 2583);
    for (u32 i = 0; i < 4; i++) {
        CHECK(hv_win_msi_aic_to_guest(1530u + i) == 545u + i);
        CHECK(hv_win_msi_guest_to_aic(545u + i) == 1530u + i);
    }
    CHECK(hv_win_msi_aic_to_guest(1559) == 549);
    CHECK(hv_win_msi_guest_to_aic(549) == 1559);

    /* Unclaimed low AIC IRQs pass through 1:1 (e.g. T6041 Watchdog AIC 827) */
    CHECK(hv_win_msi_aic_to_guest(827) == 827);
    CHECK(hv_win_msi_guest_to_aic(827) == 827);
    CHECK(!hv_win_msi_is_translated_spi(827));

    /* Raw AIC 512..549 must NOT collide with claimed guest SPIs */
    CHECK(hv_win_msi_aic_to_guest(512) == 0);
    CHECK(hv_win_msi_aic_to_guest(544) == 0);

    /* Unmapped high AIC IRQ (>1019) returns 0 and is safely masked on delivery */
    CHECK(hv_win_msi_aic_to_guest(3000) == 0);
    CHECK(hv_win_msi_guest_to_aic(17) == 0);   /* PPI has no AIC line */
    CHECK(hv_win_msi_guest_to_aic(1020) == 0); /* Reserved INTID */

    setup_t6041_16c_hw(42);
    CHECK(hv_win_msi_map_range(2071, 32, "t6041-pcie0", &pcie_spi) == 0);
    CHECK(hv_win_msi_map_irq(2583, "t6041-ans2", &ans2_spi) == 0);
    g_hw.mask_log_len = 0;
    hv_win_vgic_deliver_aic_irq(0, 3000);
    CHECK(g_hw.mask_log_len == 1 && g_hw.mask_log[0].aic_irq == 3000 && g_hw.mask_log[0].masked);
    CHECK(hv_win_vgic_get_diag()->unmapped_aic_irqs == 1);

    /* Reject invalid/overlapping registrations */
    CHECK(hv_win_msi_map_fixed(2075, 4, 600, "overlap-aic") < 0);
    CHECK(hv_win_msi_map_fixed(2600, 4, 540, "overlap-spi") < 0);
    CHECK(hv_win_msi_map_fixed(2600, 4, 500, "below-512") < 0);
    CHECK(hv_win_msi_map_fixed(2600, 4, 766, "past-767") < 0);
    CHECK(hv_win_msi_map_fixed(2600, 0, 600, "zero-cnt") < 0);

    /* --- T8132 (M4): full 256-vector PCIe MSI window 1506..1761 -> SPI 512..767 --- */
    setup_t8132_10c_hw();
    u32 t8132_spi = 0;
    CHECK(hv_win_msi_map_range(1506, 256, "t8132-apcie", &t8132_spi) == 0);
    CHECK(t8132_spi == 512);
    for (u32 i = 0; i < 256; i++) {
        CHECK(hv_win_msi_aic_to_guest(1506u + i) == 512u + i);
        CHECK(hv_win_msi_guest_to_aic(512u + i) == 1506u + i);
    }
    /* Window full -> next allocation must fail cleanly */
    u32 extra = 0;
    CHECK(hv_win_msi_map_irq(2000, "overflow", &extra) < 0);

    /* GICD_ISENABLER / GICD_ICENABLER for SPI 512 touches AIC 1506, not 512! */
    g_hw.mask_log_len = 0;
    u64 bit0 = 1ULL << 0;
    CHECK(gicd_rw(GICD_ISENABLER0 + (512u / 32u) * 4u, &bit0, true, 2));
    CHECK(g_hw.mask_log_len == 1 && g_hw.mask_log[0].aic_irq == 1506 && !g_hw.mask_log[0].masked);
    CHECK(gicd_rw(GICD_ICENABLER0 + (512u / 32u) * 4u, &bit0, true, 2));
    CHECK(g_hw.mask_log_len == 2 && g_hw.mask_log[1].aic_irq == 1506 && g_hw.mask_log[1].masked);

    /* --- T8112 (M2): 1:1 passthrough for SPIs 32..1019 when no high-AIC window claimed --- */
    hv_win_msi_reset();
    CHECK(hv_win_msi_aic_to_guest(32) == 32);
    CHECK(hv_win_msi_aic_to_guest(600) == 600);
    CHECK(hv_win_msi_guest_to_aic(600) == 600);
    CHECK(hv_win_msi_aic_to_guest(1019) == 1019);
    CHECK(hv_win_msi_guest_to_aic(1019) == 1019);
}

/* ============================================================================
 * Test 7: Cross-cluster SGI routing on 16-core M4 Max (ICC_SGI1R_EL1)
 * ============================================================================ */

static void test_vgic_sgi_16core_m4_max(void)
{
    setup_t6041_16c_hw(42);
    g_hw.current_cpu = 0;

    /* Enable SGI 5 on all 16 CPUs (clears setup IPIs before targeted SGI check) */
    u64 sgi5 = 1ULL << 5;
    for (u32 c = 0; c < 16; c++)
        CHECK(gicr_rw(c, GICR_ISENABLER0, &sgi5, true, 2));
    memset(g_hw.ipi_count, 0, sizeof(g_hw.ipi_count));

    /* Targeted SGI 5 from CPU 0 -> cluster 2, core 5 (MPIDR Aff2=1, Aff1=2, Aff0=5 -> CPU 15) */
    u64 sgir = (1ULL << 32) | (2ULL << 16) | (5ULL << HV_ICC_SGI_IRQ_SHIFT) | (1ULL << 5);
    CHECK(hv_win_vgic_write_sgi1r(0, sgir));
    CHECK(g_hw.ipi_count[15] == 1);
    for (u32 c = 0; c < 15; c++)
        CHECK(g_hw.ipi_count[c] == 0);

    /* CPU 15 takes IPI, drains SGI queue, and acknowledges SGI 5 */
    g_hw.current_cpu = 15;
    hv_win_vgic_drain_sgis(15);
    CHECK(g_hw.vi[15] == true);
    CHECK(hv_win_vgic_do_iar1(15) == 5);
    hv_win_vgic_do_eoir1(15, 5);

    /* Broadcast SGI 5 (IRM = others) from CPU 0 -> reaches CPUs 1..15, NOT CPU 0 */
    memset(g_hw.ipi_count, 0, sizeof(g_hw.ipi_count));
    g_hw.current_cpu = 0;
    u64 sgir_all = (HV_ICC_SGI_IRM_OTHERS << HV_ICC_SGI_IRM_SHIFT) | (5ULL << HV_ICC_SGI_IRQ_SHIFT);
    CHECK(hv_win_vgic_write_sgi1r(0, sgir_all));
    CHECK(g_hw.ipi_count[0] == 0);
    for (u32 c = 1; c < 16; c++)
        CHECK(g_hw.ipi_count[c] == 1);
}

/* ============================================================================
 * Test 8: ADT-driven multi-cluster PSCI topology across all SoCs & binned SKUs
 * ============================================================================ */

struct mock_psci_hw {
    int current_cpu;
    u32 started_count;
    u32 last_started_cpu;
    u64 last_entry;
    u64 last_ctx;
    u32 stopped_count;
    u32 sys_off_count;
    u32 sys_reset_count;
};

static struct mock_psci_hw g_psci_hw;

static int mock_psci_cur_cpu(void)
{
    return g_psci_hw.current_cpu;
}

static int mock_psci_start_cpu(u32 cpu_id, u64 entry_point, u64 context_id)
{
    g_psci_hw.started_count++;
    g_psci_hw.last_started_cpu = cpu_id;
    g_psci_hw.last_entry = entry_point;
    g_psci_hw.last_ctx = context_id;
    return HV_PSCI_SUCCESS;
}

static int mock_psci_stop_cpu(u32 cpu_id)
{
    (void)cpu_id;
    g_psci_hw.stopped_count++;
    return HV_PSCI_SUCCESS;
}

static void mock_psci_sys_off(void)
{
    g_psci_hw.sys_off_count++;
}

static void mock_psci_sys_reset(void)
{
    g_psci_hw.sys_reset_count++;
}

static const struct hv_win_psci_ops g_mock_psci_ops = {
    .current_cpu = mock_psci_cur_cpu,
    .start_cpu = mock_psci_start_cpu,
    .stop_cpu = mock_psci_stop_cpu,
    .system_off = mock_psci_sys_off,
    .system_reset = mock_psci_sys_reset,
};

static u32 build_cluster_descs(struct hv_win_psci_cpu_desc *out, const u32 *cores_per_cluster,
                               const char *types, u32 nclusters)
{
    u32 idx = 0;
    for (u32 cl = 0; cl < nclusters; cl++) {
        for (u32 core = 0; core < cores_per_cluster[cl]; core++) {
            struct hv_win_psci_cpu_desc *d = &out[idx];
            memset(d, 0, sizeof(*d));
            d->cpu_id = idx;
            d->die_id = 0;
            d->cluster_id = (u8)cl;
            d->core_id = (u8)core;
            d->cluster_type = types[cl];
            d->reg = (cl << 8) | core;
            d->is_boot_cpu = (idx == 0);
            idx++;
        }
    }
    return idx;
}

static s64 psci_call(u64 x0, u64 x1, u64 x2, u64 x3)
{
    u64 ret = x0;
    CHECK(hv_win_psci_dispatch(&ret, x1, x2, x3));
    return (s64)ret;
}

static void test_psci_t6041_16c_and_14c_and_multi_soc(void)
{
    struct hv_win_psci_cpu_desc descs[MAX_CPUS];

    memset(&g_psci_hw, 0, sizeof(g_psci_hw));
    hv_win_psci_set_ops(&g_mock_psci_ops);

    /* --- 1) T6041 (M4 Max 16c full die: 3 clusters 4E + 6P + 6P) --- */
    const u32 t6041_16c_counts[3] = {4, 6, 6};
    const char t6041_types[3] = {'E', 'P', 'P'};
    u32 n = build_cluster_descs(descs, t6041_16c_counts, t6041_types, 3);
    CHECK(n == 16);
    CHECK(hv_win_psci_init_topology(TEST_T6041, descs, n) == 0);

    const struct hv_win_psci_topology *topo = hv_win_psci_get_topology();
    CHECK(topo->num_cpus == 16);
    CHECK(topo->num_clusters == 3);
    CHECK(topo->num_e_cores == 4);
    CHECK(topo->num_p_cores == 12);
    CHECK(topo->cpu_start_off == 0x88000ULL);

    /* Verify SMCCC / PSCI version & features */
    CHECK(psci_call(HV_SMCCC_VERSION, 0, 0, 0) == HV_SMCCC_VERSION_1_1);
    CHECK(psci_call(HV_PSCI_FN_VERSION, 0, 0, 0) == HV_PSCI_VERSION_1_1);
    CHECK(psci_call(HV_PSCI_FN_FEATURES, HV_PSCI_FN_CPU_ON_64, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_FEATURES, 0x840000FFu, 0, 0) == HV_PSCI_NOT_SUPPORTED);
    CHECK(psci_call(HV_PSCI_FN_MIGRATE_INFO_TYPE, 0, 0, 0) == HV_PSCI_TOS_NOT_PRESENT_MP);

    /* Boot CPU 0 is ON; clusters 1 & 2 are OFF initially */
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, 0x0, 0, 0) == HV_PSCI_AFFINITY_ON);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, 0x10100, 1, 0) == HV_PSCI_AFFINITY_OFF);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, 0x10200, 1, 0) == HV_PSCI_AFFINITY_OFF);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, 0x0, 2, 0) == HV_PSCI_AFFINITY_ON);

    /* Last remaining online CPU (CPU 0) cannot turn itself OFF */
    g_psci_hw.current_cpu = 0;
    CHECK(psci_call(HV_PSCI_FN_CPU_OFF, 0, 0, 0) == HV_PSCI_DENIED);

    /* Bring up all 15 secondary CPUs across all 3 clusters */
    for (u32 i = 1; i < 16; i++) {
        u64 mpidr = topo->cpus[i].mpidr & 0xFFFFFFULL;
        CHECK(hv_win_psci_mpidr_to_cpu(mpidr) == (int)i);
        CHECK(psci_call(HV_PSCI_FN_CPU_ON_64, mpidr, 0x800100000ULL + i * 0x1000ULL, i) ==
              HV_PSCI_SUCCESS);
        CHECK(g_psci_hw.last_started_cpu == i);
        CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, mpidr, 0, 0) == HV_PSCI_AFFINITY_ON);
    }
    CHECK(g_psci_hw.started_count == 15);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, 0x10105, 1, 0) == HV_PSCI_AFFINITY_ON);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, 0x10205, 1, 0) == HV_PSCI_AFFINITY_ON);

    /* Duplicate CPU_ON returns ALREADY_ON; bad address returns INVALID_ADDRESS */
    CHECK(psci_call(HV_PSCI_FN_CPU_ON_64, 0x10205, 0x800100000ULL, 0) == HV_PSCI_ALREADY_ON);
    CHECK(psci_call(HV_PSCI_FN_CPU_ON_64, 0x10205, 0x800100001ULL, 0) == HV_PSCI_INVALID_ADDRESS);
    CHECK(psci_call(HV_PSCI_FN_CPU_ON_64, 0x10206, 0x800100000ULL, 0) == HV_PSCI_INVALID_PARAMETERS);

    /* Power off all 6 cores in cluster 2 -> cluster 2 affinity transitions to OFF */
    for (u32 c = 10; c < 16; c++) {
        g_psci_hw.current_cpu = (int)c;
        CHECK(psci_call(HV_PSCI_FN_CPU_OFF, 0, 0, 0) == HV_PSCI_SUCCESS);
    }
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, 0x10200, 1, 0) == HV_PSCI_AFFINITY_OFF);
    CHECK(topo->clusters[2].power_state == HV_PSCI_PSTATE_OFF);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, 0x10100, 1, 0) == HV_PSCI_AFFINITY_ON);

    /* CPU_SUSPEND validation */
    CHECK(psci_call(HV_PSCI_FN_CPU_SUSPEND_64, 0x00000001u, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_CPU_SUSPEND_64, 0x80000000u, 0, 0) == HV_PSCI_INVALID_PARAMETERS);

    /* SYSTEM_OFF and SYSTEM_RESET hooks */
    CHECK(psci_call(HV_PSCI_FN_SYSTEM_OFF, 0, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(g_psci_hw.sys_off_count == 1);
    CHECK(psci_call(HV_PSCI_FN_SYSTEM_RESET, 0, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(g_psci_hw.sys_reset_count == 1);

    /* --- 2) T6041 (M4 Max 14c binned SKU: 4E + 5P + 5P) — must NOT panic! --- */
    const u32 t6041_14c_counts[3] = {4, 5, 5};
    n = build_cluster_descs(descs, t6041_14c_counts, t6041_types, 3);
    CHECK(n == 14);
    CHECK(hv_win_psci_init_topology(TEST_T6041, descs, n) == 0);
    CHECK(topo->num_cpus == 14 && topo->num_clusters == 3 && topo->num_e_cores == 4 &&
          topo->num_p_cores == 10);
    CHECK(hv_win_psci_mpidr_to_cpu(0x10104) == 8);
    CHECK(hv_win_psci_mpidr_to_cpu(0x10204) == 13);
    /* Binned-off 6th cores in clusters 1 & 2 must be rejected cleanly */
    CHECK(hv_win_psci_mpidr_to_cpu(0x10105) == -1);
    CHECK(hv_win_psci_mpidr_to_cpu(0x10205) == -1);
    CHECK(psci_call(HV_PSCI_FN_CPU_ON_64, 0x10105, 0x800100000ULL, 0) == HV_PSCI_INVALID_PARAMETERS);

    /* --- 3) T6040 (M4 Pro 12c: 4E + 4P + 4P) --- */
    const u32 t6040_12c_counts[3] = {4, 4, 4};
    n = build_cluster_descs(descs, t6040_12c_counts, t6041_types, 3);
    CHECK(hv_win_psci_init_topology(TEST_T6040, descs, n) == 0);
    CHECK(topo->num_cpus == 12 && topo->num_clusters == 3 && topo->cpu_start_off == 0x88000ULL);

    /* --- 4) T8132 (M4 10c: 6E + 4P) and binned 9c (5E + 4P) --- */
    const u32 t8132_10c_counts[2] = {6, 4};
    const char two_cl_types[2] = {'E', 'P'};
    n = build_cluster_descs(descs, t8132_10c_counts, two_cl_types, 2);
    CHECK(hv_win_psci_init_topology(TEST_T8132, descs, n) == 0);
    CHECK(topo->num_cpus == 10 && topo->num_clusters == 2 && topo->num_e_cores == 6 &&
          topo->num_p_cores == 4 && topo->cpu_start_off == 0x34000ULL);
    CHECK(hv_win_psci_mpidr_to_cpu(0x00005) == 5);
    CHECK(hv_win_psci_mpidr_to_cpu(0x10103) == 9);

    const u32 t8132_9c_counts[2] = {5, 4};
    n = build_cluster_descs(descs, t8132_9c_counts, two_cl_types, 2);
    CHECK(hv_win_psci_init_topology(TEST_T8132, descs, n) == 0);
    CHECK(topo->num_cpus == 9 && topo->num_e_cores == 5 && topo->num_p_cores == 4);

    /* --- 5) T8112 (M2 8c: 4E + 4P) --- */
    const u32 m2_counts[2] = {4, 4};
    n = build_cluster_descs(descs, m2_counts, two_cl_types, 2);
    CHECK(hv_win_psci_init_topology(TEST_T8112, descs, n) == 0);
    CHECK(topo->num_cpus == 8 && topo->num_clusters == 2 && topo->cpu_start_off == 0x34000ULL);

    /* --- 6) T6020 (M2 Pro 10c: 4E + 4P + 2P) & T6021 (M2 Max 12c: 4E + 4P + 4P) --- */
    const u32 t6020_10c_counts[3] = {4, 4, 2};
    n = build_cluster_descs(descs, t6020_10c_counts, t6041_types, 3);
    CHECK(hv_win_psci_init_topology(TEST_T6020, descs, n) == 0);
    CHECK(topo->num_cpus == 10 && topo->num_clusters == 3 && topo->cpu_start_off == 0x28000ULL);

    const u32 t6021_12c_counts[3] = {4, 4, 4};
    n = build_cluster_descs(descs, t6021_12c_counts, t6041_types, 3);
    CHECK(hv_win_psci_init_topology(TEST_T6021, descs, n) == 0);
    CHECK(topo->num_cpus == 12 && topo->num_clusters == 3 && topo->cpu_start_off == 0x28000ULL);

    /* --- 7) T8103 (M1 8c: 4E + 4P) --- */
    n = build_cluster_descs(descs, m2_counts, two_cl_types, 2);
    CHECK(hv_win_psci_init_topology(TEST_T8103, descs, n) == 0);
    CHECK(topo->num_cpus == 8 && topo->num_clusters == 2 && topo->cpu_start_off == 0x54000ULL);

    /* Unknown chip_id rejected cleanly instead of dereferencing uninitialized pointer */
    CHECK(hv_win_psci_init_topology(0x9999u, descs, n) < 0);
}

/* ============================================================================
 * Mock MMIO / DART / Stage-2 hardware backend for PCIe & xHCI host testing
 * ============================================================================ */

#define MOCK_REG_SLOTS 8192u
#define MOCK_MAP_SLOTS 64u
#define MOCK_IRQ_SLOTS 512u

struct mock_reg_entry {
    u64 addr;
    u32 val;
    bool used;
    bool read_only;
};

struct mock_stage2_entry {
    u64 ipa;
    u64 pa;
    u64 size;
    enum hv_win_stage2_attr attr;
};

struct mock_pcie_hw {
    struct mock_reg_entry regs[MOCK_REG_SLOTS];
    u32 reg_count;

    struct mock_stage2_entry maps[MOCK_MAP_SLOTS];
    u32 map_count;

    u32 unmasked_irqs[MOCK_IRQ_SLOTS];
    u32 unmasked_count;
    u32 masked_irqs[MOCK_IRQ_SLOTS];
    u32 masked_count;

    u32 write_count;
    u32 read_count;
};

static struct mock_pcie_hw g_pcie_hw;

static void mock_pcie_reset(void)
{
    memset(&g_pcie_hw, 0, sizeof(g_pcie_hw));
}

static struct mock_reg_entry *mock_reg_find(u64 addr, bool create)
{
    for (u32 i = 0; i < g_pcie_hw.reg_count; i++) {
        if (g_pcie_hw.regs[i].used && g_pcie_hw.regs[i].addr == addr)
            return &g_pcie_hw.regs[i];
    }
    if (!create)
        return NULL;
    CHECK(g_pcie_hw.reg_count < MOCK_REG_SLOTS);
    struct mock_reg_entry *e = &g_pcie_hw.regs[g_pcie_hw.reg_count++];
    e->addr = addr;
    e->val = 0;
    e->used = true;
    e->read_only = false;
    return e;
}

static void mock_reg_preset(u64 addr, u32 val, bool read_only)
{
    struct mock_reg_entry *e = mock_reg_find(addr, true);
    e->val = val;
    e->read_only = read_only;
}

static u32 mock_pcie_read32(u64 addr)
{
    g_pcie_hw.read_count++;
    struct mock_reg_entry *e = mock_reg_find(addr, false);
    return e ? e->val : 0u;
}

static void mock_pcie_write32(u64 addr, u32 val)
{
    g_pcie_hw.write_count++;
    struct mock_reg_entry *e = mock_reg_find(addr, true);
    if (!e->read_only)
        e->val = val;
}

static bool mock_pcie_is_mapped(u64 ipa)
{
    for (u32 i = 0; i < g_pcie_hw.map_count; i++) {
        const struct mock_stage2_entry *m = &g_pcie_hw.maps[i];
        if (ipa >= m->ipa && ipa < m->ipa + m->size)
            return true;
    }
    return false;
}

static int mock_pcie_map_stage2(u64 ipa, u64 pa, u64 size, enum hv_win_stage2_attr attr)
{
    CHECK(g_pcie_hw.map_count < MOCK_MAP_SLOTS);
    struct mock_stage2_entry *m = &g_pcie_hw.maps[g_pcie_hw.map_count++];
    m->ipa = ipa;
    m->pa = pa;
    m->size = size;
    m->attr = attr;
    return 0;
}

static void mock_pcie_aic_set_mask(u32 aic_irq, bool masked)
{
    if (masked) {
        if (g_pcie_hw.masked_count < MOCK_IRQ_SLOTS)
            g_pcie_hw.masked_irqs[g_pcie_hw.masked_count++] = aic_irq;
    } else if (g_pcie_hw.unmasked_count < MOCK_IRQ_SLOTS) {
        g_pcie_hw.unmasked_irqs[g_pcie_hw.unmasked_count++] = aic_irq;
    }
}

static const struct hv_win_pcie_ops g_mock_pcie_ops = {
    .read32 = mock_pcie_read32,
    .write32 = mock_pcie_write32,
    .is_mapped = mock_pcie_is_mapped,
    .map_stage2 = mock_pcie_map_stage2,
    .aic_set_mask = mock_pcie_aic_set_mask,
};

static const struct mock_stage2_entry *mock_find_map(u64 ipa)
{
    for (u32 i = 0; i < g_pcie_hw.map_count; i++) {
        if (g_pcie_hw.maps[i].ipa == ipa)
            return &g_pcie_hw.maps[i];
    }
    return NULL;
}

/* ============================================================================
 * Test 9: Multi-SoC hv_win_pcie (T6041, T8132, T8112) MSIMAP, DART & Stage-2
 * ============================================================================ */

static void test_pcie_multi_soc_msimap_dart_stage2(void)
{
    hv_win_pcie_set_ops(&g_mock_pcie_ops);

    /* --- 1) T6041 (M4 Max): ECAM 0x1CB0000000, RC 0x414000000, 4 DARTs, 32 MSIs 2071..2102 --- */
    mock_pcie_reset();
    hv_win_msi_reset();

    const struct hv_win_pcie_profile *t6041 = hv_win_pcie_get_soc_profile(TEST_T6041);
    CHECK(t6041 != NULL);
    CHECK(t6041->ecam_base == 0x1CB0000000ULL && t6041->ecam_size == 0x10000000ULL);
    CHECK(t6041->rc_base == 0x414000000ULL);
    CHECK(t6041->mmio32_base == 0xB80000000ULL && t6041->mmio32_size == 0x40000000ULL);
    CHECK(t6041->prefetch_base == 0xBC0000000ULL && t6041->prefetch_size == 0x20000000ULL);
    CHECK(t6041->dart_count == 2u);
    CHECK(t6041->dart_bases[0] == 0x410000000ULL && t6041->dart_bases[1] == 0x411000000ULL);
    CHECK(t6041->msi_aic_base == 2071u && t6041->msi_count == 32u);

    const u64 t6041_ports[2] = {0x415000000ULL, 0x416000000ULL};
    struct hv_win_pcie_status st;
    CHECK(hv_win_pcie_handoff_profile(t6041, t6041_ports, 2u, 42u, &st) == 0);
    CHECK(st.windows_mapped == 3u && st.windows_failed == 0u);
    CHECK(st.darts_total == 2u && st.darts_bypassed == 2u && st.darts_failed == 0u);
    CHECK(st.ports_programmed == 2u && st.msimap_entries_ok == 64u &&
          st.msimap_entries_failed == 0u);
    CHECK(st.msi_registered && st.msi_spi_base == 512u && st.msi_spi_count == 32u);

    /* Verify Stage-2 Device-nGnRE on ECAM & MMIO32, Normal-WB on Prefetch */
    const struct mock_stage2_entry *m_ecam = mock_find_map(0x1CB0000000ULL);
    const struct mock_stage2_entry *m_mmio32 = mock_find_map(0xB80000000ULL);
    const struct mock_stage2_entry *m_pref = mock_find_map(0xBC0000000ULL);
    CHECK(m_ecam && m_ecam->size == 0x10000000ULL && m_ecam->attr == HV_WIN_STAGE2_DEVICE_NGNRE);
    CHECK(m_mmio32 && m_mmio32->size == 0x40000000ULL &&
          m_mmio32->attr == HV_WIN_STAGE2_DEVICE_NGNRE);
    CHECK(m_pref && m_pref->size == 0x20000000ULL && m_pref->attr == HV_WIN_STAGE2_NORMAL_WB);

    /* Verify DART bypass TCR values across both verified T6041 DARTs (T8110 BYPASS_DART | BYPASS_DAPF = 0x6) */
    const u32 t8110_bypass = HV_WIN_DART_T8110_TCR_BYPASS_DART | HV_WIN_DART_T8110_TCR_BYPASS_DAPF;
    for (u32 d = 0; d < 2u; d++) {
        CHECK(mock_pcie_read32(t6041->dart_bases[d] + HV_WIN_DART_T8110_ENABLE_STREAMS) == ~0u);
        CHECK(mock_pcie_read32(t6041->dart_bases[d] + HV_WIN_DART_T8110_TCR_OFF) == t8110_bypass);
        CHECK(mock_pcie_read32(t6041->dart_bases[d] + HV_WIN_DART_T8110_TCR_OFF + 4ULL * 255u) ==
              t8110_bypass);
    }

    /* Verify MSIMAP programmed entries, Gen2 MSIADDR/MSICFG, & hv_win_msi bijective translation */
    CHECK(mock_pcie_read32(t6041_ports[0] + HV_WIN_PCIE_T602X_MSIADDR_OFF) == 0xFFFFF000u);
    CHECK(mock_pcie_read32(t6041_ports[0] + HV_WIN_PCIE_MSICFG_OFF) == HV_WIN_PCIE_MSICFG_EN);
    CHECK(mock_pcie_read32(t6041_ports[0] + HV_WIN_PCIE_MSIMAP_OFF + 4ULL * 0u) ==
          (HV_WIN_PCIE_MSIMAP_VALID | 0u));
    CHECK(mock_pcie_read32(t6041_ports[1] + HV_WIN_PCIE_MSIMAP_OFF + 4ULL * 31u) ==
          (HV_WIN_PCIE_MSIMAP_VALID | 31u));
    CHECK(hv_win_msi_aic_to_guest(2071u) == 512u);
    CHECK(hv_win_msi_aic_to_guest(2102u) == 543u);
    CHECK(hv_win_msi_guest_to_aic(512u) == 2071u);
    CHECK(hv_win_msi_guest_to_aic(543u) == 2102u);
    /* MSI AIC lines must stay masked at EL2 handoff until Windows enables each SPI in GICD_ISENABLER */
    CHECK(g_pcie_hw.unmasked_count == 0u);
    CHECK(g_pcie_hw.masked_count == 32u);
    CHECK(g_pcie_hw.masked_irqs[0] == 2071u && g_pcie_hw.masked_irqs[31] == 2102u);

    /* --- 2) T8132 (M4): 256-entry MSIMAP 1506..1761 -> guest SPIs 512..767 --- */
    mock_pcie_reset();
    hv_win_msi_reset();

    const struct hv_win_pcie_profile *t8132 = hv_win_pcie_get_soc_profile(TEST_T8132);
    CHECK(t8132 != NULL);
    CHECK(t8132->msi_aic_base == 1506u && t8132->msi_count == 256u);

    const u64 t8132_port = 0x095000000ULL;
    CHECK(hv_win_pcie_handoff_profile(t8132, &t8132_port, 1u, 42u, &st) == 0);
    CHECK(st.windows_mapped == 3u && st.darts_bypassed == 3u);
    CHECK(st.ports_programmed == 1u && st.msimap_entries_ok == 256u);
    CHECK(hv_win_msi_aic_to_guest(1506u) == 512u);
    CHECK(hv_win_msi_aic_to_guest(1761u) == 767u);
    CHECK(hv_win_msi_guest_to_aic(767u) == 1761u);
    CHECK(mock_pcie_read32(t8132_port + HV_WIN_PCIE_MSIMAP_OFF + 4ULL * 255u) ==
          (HV_WIN_PCIE_MSIMAP_VALID | 255u));

    /* --- 3) T8112 (M2): 36-bit PA windows & bounds checks --- */
    mock_pcie_reset();
    hv_win_msi_reset();

    const struct hv_win_pcie_profile *t8112 = hv_win_pcie_get_soc_profile(TEST_T8112);
    CHECK(t8112 != NULL);
    CHECK(t8112->pa_bits == 36u && t8112->ecam_base == 0x690000000ULL);
    const u64 t8112_port = 0x681000000ULL;
    CHECK(hv_win_pcie_handoff_profile(t8112, &t8112_port, 1u, 36u, &st) == 0);
    CHECK(st.windows_mapped == 3u && st.darts_bypassed == 1u && st.ports_programmed == 1u &&
          st.msimap_entries_ok == 32u);
    CHECK(mock_pcie_read32(t8112_port + HV_WIN_PCIE_MSIADDR_OFF) == 0xFFFFF000u);
    CHECK(mock_pcie_read32(t8112_port + HV_WIN_PCIE_MSIBASE_OFF) == 0u);
    CHECK(mock_pcie_read32(t8112_port + HV_WIN_PCIE_MSICFG_OFF) ==
          (HV_WIN_PCIE_MSICFG_EN | (5u << HV_WIN_PCIE_MSICFG_L2SHIFT)));

    /* Stage-2 PA bounds enforcement: T6041 ECAM 0x1CB0000000 must fail under 36-bit PA! */
    CHECK(hv_win_pcie_map_window(0x1CB0000000ULL, 0x10000000ULL, 36u, HV_WIN_STAGE2_DEVICE_NGNRE) <
          0);
    /* Unaligned base or zero size rejected cleanly */
    CHECK(hv_win_pcie_map_window(0x690001000ULL, 0x4000ULL, 36u, HV_WIN_STAGE2_DEVICE_NGNRE) < 0);
    CHECK(hv_win_pcie_map_window(0x690000000ULL, 0ULL, 36u, HV_WIN_STAGE2_DEVICE_NGNRE) < 0);

    /* --- 4) DART bypass negative paths: T8020 32-stream, locked DART, stuck stream --- */
    mock_pcie_reset();
    struct hv_win_dart_result dr;
    CHECK(hv_win_pcie_dart_bypass(0x231000000ULL, HV_WIN_DART_T8020, &dr) == 0);
    CHECK(dr.total_streams == 32u && dr.bypassed_streams == 32u && dr.stuck_streams == 0u);
    CHECK(mock_pcie_read32(0x231000000ULL + HV_WIN_DART_T8020_TCR_OFF) ==
          (HV_WIN_DART_T8020_TCR_BYPASS_DART | HV_WIN_DART_T8020_TCR_BYPASS_DAPF));

    /* Locked T8110 DART must be detected and left unmodified */
    mock_pcie_reset();
    mock_reg_preset(0x410000000ULL + HV_WIN_DART_T8110_PROTECT, HV_WIN_DART_T8110_PROTECT_TTBR_TCR,
                    true);
    CHECK(hv_win_pcie_dart_bypass(0x410000000ULL, HV_WIN_DART_T8110, &dr) == -1);
    CHECK(dr.locked && dr.bypassed_streams == 0u);

    /* Stuck stream readback mismatch (stream 7 stays translating) must fail verification */
    mock_pcie_reset();
    mock_reg_preset(0x411000000ULL + HV_WIN_DART_T8110_TCR_OFF + 4ULL * 7u,
                    HV_WIN_DART_T8110_TCR_TRANSLATE, true);
    CHECK(hv_win_pcie_dart_bypass(0x411000000ULL, HV_WIN_DART_T8110, &dr) == -2);
    CHECK(dr.stuck_streams == 1u && dr.first_stuck_sid == 7u && dr.bypassed_streams == 255u);

    /* MSIMAP readback mismatch (entry 5 stuck at 0) must fail verification */
    mock_pcie_reset();
    mock_reg_preset(0x415000000ULL + HV_WIN_PCIE_MSIMAP_OFF + 4ULL * 5u, 0u, true);
    u32 ok = 0, bad = 0;
    CHECK(hv_win_pcie_program_msimap(0x415000000ULL, 32u, &ok, &bad) == -2);
    CHECK(ok == 31u && bad == 1u);

    /* --- 5) GICv2m MSI doorbell/data translation & Gen1 RID2SID (both 01:00.0 & 01:00.1 -> SID 0) --- */
    CHECK(hv_win_pcie_msi_guest_addr_to_hw(0xFFFFF040u, 0xFFFFF000u) == 0xFFFFF000u);
    CHECK(hv_win_pcie_msi_guest_addr_to_hw(0xFFFFF000u, 0xFFFFF000u) == 0xFFFFF000u);
    CHECK(hv_win_pcie_msi_guest_addr_to_hw(0x12345040u, 0xFFFFF000u) == 0x12345040u);
    CHECK(hv_win_pcie_msi_guest_data_to_hw(512u, 512u, 32u) == 0u);
    CHECK(hv_win_pcie_msi_guest_data_to_hw(543u, 512u, 32u) == 31u);
    CHECK(hv_win_pcie_msi_guest_data_to_hw(544u, 512u, 32u) == 544u);
    CHECK(hv_win_pcie_msi_guest_data_to_hw(5u, 512u, 32u) == 5u);
    CHECK(hv_win_pcie_make_rid2sid(1u, 0u, 0u, 0u) == 0x80000100u);
    CHECK(hv_win_pcie_make_rid2sid(1u, 0u, 1u, 0u) == 0x80000101u);

    /* Verify T8110 DART bypass clears stale TTBR & ERROR_MASK and reads PARAMS2.BYPASS_SUPPORT */
    mock_pcie_reset();
    mock_reg_preset(0x681008000ULL + HV_WIN_DART_PARAMS2, HV_WIN_DART_PARAMS2_BYPASS_SUPPORT, true);
    mock_reg_preset(0x681008000ULL + HV_WIN_DART_T8110_TTBR_OFF, 0x80001234u, false);
    mock_reg_preset(0x681008000ULL + HV_WIN_DART_T8110_ERROR_MASK, 0xFFFFFFFFu, false);
    CHECK(hv_win_pcie_dart_bypass(0x681008000ULL, HV_WIN_DART_T8110, &dr) == 0);
    CHECK(dr.supports_bypass);
    CHECK(mock_pcie_read32(0x681008000ULL + HV_WIN_DART_T8110_TTBR_OFF) == 0u);
    CHECK(mock_pcie_read32(0x681008000ULL + HV_WIN_DART_T8110_ERROR_MASK) == 0u);
}

/* ============================================================================
 * Test 10: Multi-SoC hv_win_xhci (T6041 usb-drd0..2, T8112, T8103)
 * ============================================================================ */

static void test_xhci_t6041_and_multi_soc(void)
{
    hv_win_pcie_set_ops(&g_mock_pcie_ops);
    mock_pcie_reset();
    hv_win_msi_reset();

    /* Pre-populate T6041 PCIe0 MSI range (2071..2102 -> SPI 512..543) to test coexistence */
    CHECK(hv_win_msi_map_fixed(2071u, 32u, 512u, "t6041-pcie0") == 0);

    const struct hv_win_xhci_profile *t6041 = hv_win_xhci_get_soc_profile(TEST_T6041);
    CHECK(t6041 != NULL && t6041->ctrl_count == 3u);
    CHECK(t6041->ctrls[0].drd_base == 0x382280000ULL &&
          t6041->ctrls[0].dart_base == 0x382F00000ULL && t6041->ctrls[0].irq_base == 1619u);
    CHECK(t6041->ctrls[1].drd_base == 0x38A280000ULL &&
          t6041->ctrls[1].dart_base == 0x38AF00000ULL && t6041->ctrls[1].irq_base == 1651u);
    CHECK(t6041->ctrls[2].drd_base == 0x392280000ULL &&
          t6041->ctrls[2].dart_base == 0x392F00000ULL && t6041->ctrls[2].irq_base == 1683u);

    struct hv_win_xhci_status xst;
    CHECK(hv_win_xhci_handoff_profile(t6041, 0u, 42u, &xst) == 0);
    CHECK(xst.ctrls_total == 3u && xst.ctrls_handed_off == 3u && xst.ctrls_failed == 0u);
    /* 3 controllers x 2 DART instances (primary + blk) = 6 DARTs bypassed */
    CHECK(xst.darts_bypassed == 6u && xst.darts_failed == 0u);
    /* 3 controllers x 4 AIC3 IRQs = 12 IRQs translated into safe guest SPIs [544..555] */
    CHECK(xst.irqs_mapped == 12u);

    for (u32 i = 0; i < 3u; i++) {
        CHECK(xst.per_ctrl[i].handed_off && xst.per_ctrl[i].mmio_mapped &&
              xst.per_ctrl[i].dart_bypassed && xst.per_ctrl[i].irq_translated);
        CHECK(xst.per_ctrl[i].guest_spi_base >= HV_WIN_MSI_SPI_BASE + 32u);
        CHECK(xst.per_ctrl[i].guest_spi_base + 3u <= HV_WIN_MSI_SPI_END);

        /* Verify Stage-2 mapping rounded up 0x11800 -> 0x14000 as Device-nGnRE */
        const struct mock_stage2_entry *m = mock_find_map(t6041->ctrls[i].drd_base);
        CHECK(m != NULL && m->size == 0x14000ULL && m->attr == HV_WIN_STAGE2_DEVICE_NGNRE);

        /* Verify bijective hv_win_msi forward + inverse lookup for all 4 IRQs of usb-drd{i} */
        for (u32 q = 0; q < 4u; q++) {
            u32 aic_irq = t6041->ctrls[i].irq_base + q;
            u32 gspi = xst.per_ctrl[i].guest_spi_base + q;
            CHECK(hv_win_msi_aic_to_guest(aic_irq) == gspi);
            CHECK(hv_win_msi_guest_to_aic(gspi) == aic_irq);
        }
    }

    /* Debug port exclusion (skip_mask bit 0 skips usb-drd0 while handing off usb-drd1..2) */
    mock_pcie_reset();
    hv_win_msi_reset();
    CHECK(hv_win_xhci_handoff_profile(t6041, 1u << 0, 42u, &xst) == 0);
    CHECK(xst.ctrls_skipped == 1u && xst.ctrls_handed_off == 2u);
    CHECK(xst.per_ctrl[0].skipped && !xst.per_ctrl[0].mmio_mapped);
    CHECK(xst.per_ctrl[1].handed_off && xst.per_ctrl[2].handed_off);

    /* T8112 (M2, T8110 DART, live Mac14,2 high AIC2 IRQs 1031..1034 / 1112..1115 -> safe SPIs) */
    mock_pcie_reset();
    hv_win_msi_reset();
    const struct hv_win_xhci_profile *t8112 = hv_win_xhci_get_soc_profile(TEST_T8112);
    CHECK(t8112 != NULL && t8112->ctrl_count == 2u);
    CHECK(hv_win_xhci_handoff_profile(t8112, 1u << 0, 36u, &xst) == 0);
    CHECK(xst.ctrls_skipped == 1u && xst.ctrls_handed_off == 1u && xst.darts_bypassed == 2u);
    CHECK(xst.per_ctrl[1].irq_translated && xst.per_ctrl[1].guest_spi_base == HV_WIN_XHCI1_SPI_BASE);
    CHECK(hv_win_msi_aic_to_guest(1112u) == 704u && hv_win_msi_guest_to_aic(704u) == 1112u);

    /* T8103 (M1, T8020 32-stream DART) */
    mock_pcie_reset();
    hv_win_msi_reset();
    const struct hv_win_xhci_profile *t8103 = hv_win_xhci_get_soc_profile(TEST_T8103);
    CHECK(t8103 != NULL && t8103->ctrl_count == 2u);
    CHECK(hv_win_xhci_handoff_profile(t8103, 0u, 36u, &xst) == 0);
    CHECK(xst.ctrls_handed_off == 2u && xst.darts_bypassed == 4u);
    CHECK(mock_pcie_read32(t8103->ctrls[0].dart_base + HV_WIN_DART_T8020_TCR_OFF) ==
          (HV_WIN_DART_T8020_TCR_BYPASS_DART | HV_WIN_DART_T8020_TCR_BYPASS_DAPF));

    /* xHCI halted handoff clear-plan & HCCPARAMS1.AC64 masking */
    struct hv_win_xhci_clear_plan cp;
    CHECK(hv_win_xhci_handoff_clear_plan(0u, HV_WIN_XHCI_USBSTS_HCH | HV_WIN_XHCI_USBSTS_HSE,
                                         HV_WIN_XHCI_IMAN_IP, false, &cp));
    CHECK(cp.reset && cp.usbsts_w1c == HV_WIN_XHCI_USBSTS_HSE &&
          cp.iman_w1c == HV_WIN_XHCI_IMAN_IP);
    /* Running controller must NOT be cleared */
    CHECK(!hv_win_xhci_handoff_clear_plan(HV_WIN_XHCI_USBCMD_RUN, HV_WIN_XHCI_USBSTS_HSE,
                                          HV_WIN_XHCI_IMAN_IP, false, &cp));
    /* HCCPARAMS1.AC64 (bit 0 at 0x10) cleared while other bits preserved */
    CHECK(hv_win_xhci_cap_read_for_guest(0x10ULL, 0x00050121ULL, 2) == 0x00050120ULL);
    CHECK(hv_win_xhci_cap_read_for_guest(0x14ULL, 0x00000001ULL, 2) == 0x00000001ULL);
}

/* ============================================================================
 * Test 11: hv_win_vmid (VMID 1 Guest Isolation vs GPU VMID 0 UAT & HVC Broker)
 * ============================================================================ */

enum mock_vmid_evt_kind {
    VMID_EVT_WRITE_VTTBR = 1,
    VMID_EVT_TLBI_VMALLS12 = 2,
    VMID_EVT_TLBI_ASIDE1OS = 3,
    VMID_EVT_TLBI_VAE1OS = 4,
    VMID_EVT_TLBI_VMALLE1OS = 5,
};

struct mock_vmid_evt {
    enum mock_vmid_evt_kind kind;
    u64 arg;
    u16 active_vmid; /* VTTBR_EL2.VMID observed at the moment of the operation */
};

struct mock_vmid_hw {
    u64 vttbr;
    struct mock_vmid_evt log[64];
    u32 log_len;
};

static struct mock_vmid_hw g_vmid_hw;

static void mock_vmid_record(enum mock_vmid_evt_kind kind, u64 arg)
{
    if (g_vmid_hw.log_len < 64u) {
        g_vmid_hw.log[g_vmid_hw.log_len].kind = kind;
        g_vmid_hw.log[g_vmid_hw.log_len].arg = arg;
        g_vmid_hw.log[g_vmid_hw.log_len].active_vmid = hv_win_vmid_extract_vmid(g_vmid_hw.vttbr);
        g_vmid_hw.log_len++;
    }
}

static u64 mock_read_vttbr(void)
{
    return g_vmid_hw.vttbr;
}

static void mock_write_vttbr(u64 val)
{
    g_vmid_hw.vttbr = val;
    mock_vmid_record(VMID_EVT_WRITE_VTTBR, val);
}

static void mock_tlbi_vmalls12e1is(void)
{
    mock_vmid_record(VMID_EVT_TLBI_VMALLS12, 0ULL);
}

static void mock_tlbi_aside1os(u64 operand)
{
    mock_vmid_record(VMID_EVT_TLBI_ASIDE1OS, operand);
}

static void mock_tlbi_vae1os(u64 operand)
{
    mock_vmid_record(VMID_EVT_TLBI_VAE1OS, operand);
}

static void mock_tlbi_vmalle1os(void)
{
    mock_vmid_record(VMID_EVT_TLBI_VMALLE1OS, 0ULL);
}

static void mock_noop_barrier(void)
{
}

static const struct hv_win_vmid_ops g_mock_vmid_ops = {
    .read_vttbr = mock_read_vttbr,
    .write_vttbr = mock_write_vttbr,
    .tlbi_vmalls12e1is = mock_tlbi_vmalls12e1is,
    .tlbi_aside1os = mock_tlbi_aside1os,
    .tlbi_vae1os = mock_tlbi_vae1os,
    .tlbi_vmalle1os = mock_tlbi_vmalle1os,
    .isb = mock_noop_barrier,
    .dsb_ishst = mock_noop_barrier,
    .dsb_osh = mock_noop_barrier,
};

static void test_vmid1_isolation_and_uat_hvc(void)
{
    const u64 root_pa = 0x10040000000ULL; /* 42-bit T6041 DRAM Stage-2 Ltop, 16 KiB aligned */

    memset(&g_vmid_hw, 0, sizeof(g_vmid_hw));
    hv_win_vmid_reset();
    hv_win_vmid_set_ops(&g_mock_vmid_ops);

    /* Pure VTTBR_EL2 encoding/decoding invariants */
    u64 v_guest = hv_win_vmid_encode_vttbr(root_pa, HV_WIN_VMID_GUEST_WIN);
    u64 v_gpu = hv_win_vmid_encode_vttbr(root_pa, HV_WIN_VMID_GPU_UAT);
    CHECK(v_guest == ((1ULL << 48) | root_pa));
    CHECK(v_gpu == root_pa);
    CHECK(hv_win_vmid_extract_vmid(v_guest) == 1u);
    CHECK(hv_win_vmid_extract_vmid(v_gpu) == 0u);
    CHECK(hv_win_vmid_extract_baddr(v_guest) == root_pa);
    CHECK(hv_win_vmid_extract_baddr(v_gpu) == root_pa);

    /* HVC query before enabling must report NOT_ACTIVE cleanly */
    u64 x0 = HV_WIN_HVC_VMID_QUERY, x1 = 0, x2 = 0, x3 = 0;
    CHECK(hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_VMID_STATUS_NOT_ACTIVE && x1 == 0u && x3 == 0u);

    /* Invalid / unaligned Stage-2 root rejected */
    CHECK(hv_win_vmid_enable_root(0ULL) < 0);
    CHECK(hv_win_vmid_enable_root(root_pa + 0x1000ULL) < 0);
    CHECK(!hv_win_vmid_is_active());

    /* Enable VMID 1 isolation for Windows Stage-2 */
    CHECK(hv_win_vmid_enable_root(root_pa) == 0);
    CHECK(hv_win_vmid_is_active());
    CHECK(g_vmid_hw.vttbr == v_guest);
    CHECK(hv_win_vmid_extract_vmid(g_vmid_hw.vttbr) == HV_WIN_VMID_GUEST_WIN);
    CHECK(g_vmid_hw.log_len == 2u);
    CHECK(g_vmid_hw.log[0].kind == VMID_EVT_WRITE_VTTBR && g_vmid_hw.log[0].active_vmid == 1u);
    CHECK(g_vmid_hw.log[1].kind == VMID_EVT_TLBI_VMALLS12 && g_vmid_hw.log[1].active_vmid == 1u);

    /* Secondary CPU init applies VMID=1 cleanly */
    g_vmid_hw.vttbr = v_gpu;
    CHECK(hv_win_vmid_init_cpu() == 0);
    CHECK(hv_win_vmid_extract_vmid(g_vmid_hw.vttbr) == 1u);

    /* AppleAgx KMD HVC query confirms VMID=1 guest vs VMID=0 GPU UAT isolation */
    x0 = HV_WIN_HVC_VMID_QUERY;
    x1 = x2 = x3 = 0;
    CHECK(hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_VMID_STATUS_OK);
    CHECK(x1 == HV_WIN_VMID_GUEST_WIN);
    CHECK(x2 == HV_WIN_VMID_GPU_UAT);
    CHECK((x3 & (HV_WIN_VMID_FLAG_ACTIVE | HV_WIN_VMID_FLAG_UAT_BROKER_READY)) ==
          (HV_WIN_VMID_FLAG_ACTIVE | HV_WIN_VMID_FLAG_UAT_BROKER_READY));

    /* EL2 UAT broker TLBI ASIDE1OS via HVC: MUST bracket under VMID=0 and restore VMID=1 */
    g_vmid_hw.log_len = 0;
    x0 = HV_WIN_HVC_UAT_TLBI_ASID;
    x1 = 17u; /* GPU ASID 17 */
    x2 = x3 = 0;
    CHECK(hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_VMID_STATUS_OK && x1 == 1u);
    CHECK(g_vmid_hw.log_len == 3u);
    CHECK(g_vmid_hw.log[0].kind == VMID_EVT_WRITE_VTTBR && g_vmid_hw.log[0].active_vmid == 0u);
    CHECK(g_vmid_hw.log[1].kind == VMID_EVT_TLBI_ASIDE1OS && g_vmid_hw.log[1].active_vmid == 0u &&
          g_vmid_hw.log[1].arg == (17ULL << 48));
    CHECK(g_vmid_hw.log[2].kind == VMID_EVT_WRITE_VTTBR && g_vmid_hw.log[2].active_vmid == 1u);
    CHECK(hv_win_vmid_extract_vmid(g_vmid_hw.vttbr) == 1u);

    /* EL2 UAT broker TLBI VAE1OS via HVC for 4 pages under ASID 5 */
    g_vmid_hw.log_len = 0;
    x0 = HV_WIN_HVC_UAT_TLBI_VA;
    x1 = 5u;
    x2 = 0x1100000000ULL;
    x3 = 4u;
    CHECK(hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_VMID_STATUS_OK && x1 == 4u);
    CHECK(g_vmid_hw.log_len == 6u);
    CHECK(g_vmid_hw.log[0].kind == VMID_EVT_WRITE_VTTBR && g_vmid_hw.log[0].active_vmid == 0u);
    for (u32 p = 0; p < 4u; p++) {
        u64 expected_va = 0x1100000000ULL + (u64)p * HV_WIN_UAT_PAGE_SIZE;
        u64 expected_op = (5ULL << 48) | ((expected_va >> 12) & GENMASK(43, 0));
        CHECK(g_vmid_hw.log[1u + p].kind == VMID_EVT_TLBI_VAE1OS);
        CHECK(g_vmid_hw.log[1u + p].active_vmid == 0u);
        CHECK(g_vmid_hw.log[1u + p].arg == expected_op);
    }
    CHECK(g_vmid_hw.log[5].kind == VMID_EVT_WRITE_VTTBR && g_vmid_hw.log[5].active_vmid == 1u);
    CHECK(hv_win_vmid_extract_vmid(g_vmid_hw.vttbr) == 1u);

    /* EL2 UAT broker TLBI VMALLE1OS via HVC */
    g_vmid_hw.log_len = 0;
    x0 = HV_WIN_HVC_UAT_TLBI_ALL;
    x1 = x2 = x3 = 0;
    CHECK(hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_VMID_STATUS_OK && x1 == 1u);
    CHECK(g_vmid_hw.log_len == 3u);
    CHECK(g_vmid_hw.log[1].kind == VMID_EVT_TLBI_VMALLE1OS && g_vmid_hw.log[1].active_vmid == 0u);
    CHECK(hv_win_vmid_extract_vmid(g_vmid_hw.vttbr) == 1u);

    /* Invalid HVC arguments & unrelated HVC IDs handled safely */
    x0 = HV_WIN_HVC_UAT_TLBI_VA;
    x1 = 5u;
    x2 = 0x10000ULL;
    x3 = 0u; /* zero pages -> INVALID_ARG */
    CHECK(hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_VMID_STATUS_INVALID_ARG);

    x0 = 0xDEADBEEFULL;
    CHECK(!hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));

    const struct hv_win_vmid_state *vs = hv_win_vmid_get_state();
    CHECK(vs->active && vs->guest_vmid == 1u && vs->gpu_uat_vmid == 0u);
    CHECK(vs->uat_tlbi_asid_count == 1u && vs->uat_tlbi_va_count == 4u &&
          vs->uat_tlbi_all_count == 1u && vs->query_count == 2u);
}

/* ============================================================================
 * Test 12: Production reliability invariants (partial-SID DART, IROUTER SPI,
 *          deterministic XHC1/XHC2/ANS0/COM0 SPI partition)
 * ============================================================================ */

static void test_l4_production_reliability_invariants(void)
{
    /* 1) Partial-SID T8110 DART (real dart-usb1 has 16 SIDs; SIDs 16..255 are RAZ/WI) */
    hv_win_pcie_set_ops(&g_mock_pcie_ops);
    mock_pcie_reset();
    const u64 dart_usb1 = 0x502F00000ULL;
    mock_reg_preset(dart_usb1 + HV_WIN_DART_T8110_ENABLE_STREAMS + 0ULL, 0x0000FFFFu, true);
    for (u32 w = 1; w < HV_WIN_DART_T8110_ENABLE_WORDS; w++)
        mock_reg_preset(dart_usb1 + HV_WIN_DART_T8110_ENABLE_STREAMS + 4ULL * w, 0u, true);
    /* Unimplemented SIDs 16..255 stay 0 (RAZ/WI) */
    for (u32 sid = 16; sid < 32; sid++)
        mock_reg_preset(dart_usb1 + HV_WIN_DART_T8110_TCR_OFF + 4ULL * sid, 0u, true);
    struct hv_win_dart_result dr;
    CHECK(hv_win_pcie_dart_bypass(dart_usb1, HV_WIN_DART_T8110, &dr) == 0);
    CHECK(dr.total_streams == 16u && dr.bypassed_streams == 16u && dr.stuck_streams == 0u);

    /* 2) Deterministic platform SPI partition [704..767] coexisting with PCIe MSI [512..703] */
    hv_win_msi_reset();
    CHECK(hv_win_msi_map_fixed(2071u, 32u, 512u, "apcie0") == 0);
    CHECK(hv_win_msi_map_fixed(1651u, 4u, HV_WIN_XHCI1_SPI_BASE, "usb-drd1") == 0);
    CHECK(hv_win_msi_map_fixed(1683u, 4u, HV_WIN_XHCI2_SPI_BASE, "usb-drd2") == 0);
    CHECK(hv_win_msi_map_fixed(2583u, 1u, HV_WIN_ANS_SPI_BASE, "ans2") == 0);
    CHECK(hv_win_msi_map_fixed(1559u, 1u, HV_WIN_UART_SPI_BASE, "uart0") == 0);
    CHECK(hv_win_msi_aic_to_guest(1651u) == 704u && hv_win_msi_guest_to_aic(704u) == 1651u);
    CHECK(hv_win_msi_aic_to_guest(2583u) == 712u && hv_win_msi_guest_to_aic(712u) == 2583u);
    CHECK(hv_win_msi_aic_to_guest(1559u) == 713u && hv_win_msi_guest_to_aic(713u) == 1559u);

    /* 3) Cross-CPU GICD_IROUTER SPI routing: AIC IRQ arrives on CPU 0, routed to CPU 5 */
    setup_t6041_16c_hw(42);
    g_hw.current_cpu = 0;
    CHECK(hv_win_msi_map_fixed(1112u, 4u, 704u, "usb-drd1") == 0);
    /* Enable SPI 704 and route it to CPU 5 (MPIDR 0x10101) */
    u64 en_bit = 1ULL << (704u % 32u);
    CHECK(gicd_rw(GICD_ISENABLER0 + (704u / 32u) * 4u, &en_bit, true, 2));
    u64 route_cpu5 = g_hw.mpidr[5];
    CHECK(gicd_rw(GICD_IROUTER32 + (704u - 32u) * 8u, &route_cpu5, true, 3));
    memset(g_hw.ipi_count, 0, sizeof(g_hw.ipi_count));
    /* Deliver physical AIC IRQ 1112 on CPU 0 -> must queue SPI 704 on CPU 5 and send IPI! */
    hv_win_vgic_deliver_aic_irq(0, 1112u);
    CHECK(g_hw.ipi_count[5] == 1u);
    g_hw.current_cpu = 5;
    hv_win_vgic_drain_pending(5);
    CHECK(g_hw.vi[5] == true);
    CHECK(hv_win_vgic_do_iar1(5) == 704u);
    hv_win_vgic_do_eoir1(5, 704u);
}

/* ============================================================================
 * Suite 13: TCG PC Client CRB fTPM 2.0 Emulator (hv_win_tpm)
 * ============================================================================ */

static u64 g_tpm_mock_ticks;

static u64 test_tpm_clock_ticks(void)
{
    return g_tpm_mock_ticks;
}

static u32 test_tpm_read32(u32 loc, u32 reg)
{
    u64 val = 0;
    CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + ((u64)loc << 12) + reg, &val, false, 2));
    return (u32)val;
}

static u64 test_tpm_read64(u32 loc, u32 reg)
{
    u64 val = 0;
    CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + ((u64)loc << 12) + reg, &val, false, 3));
    return val;
}

static void test_tpm_write32(u32 loc, u32 reg, u32 v)
{
    u64 val = v;
    CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + ((u64)loc << 12) + reg, &val, true, 2));
}

static void test_tpm_write64(u32 loc, u32 reg, u64 v)
{
    u64 val = v;
    CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + ((u64)loc << 12) + reg, &val, true, 3));
}

static u16 test_be16(const u8 *p)
{
    return ((u16)p[0] << 8) | (u16)p[1];
}

static u32 test_be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static u64 test_be64(const u8 *p)
{
    return ((u64)test_be32(p) << 32) | (u64)test_be32(p + 4);
}

static void test_put_be16(u8 *p, u16 v)
{
    p[0] = (u8)(v >> 8);
    p[1] = (u8)(v & 0xFFu);
}

static void test_put_be32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24);
    p[1] = (u8)((v >> 16) & 0xFFu);
    p[2] = (u8)((v >> 8) & 0xFFu);
    p[3] = (u8)(v & 0xFFu);
}

static u32 test_tpm_submit(const u8 *cmd, u32 cmd_len, u8 *rsp, u32 rsp_cap)
{
    /* Write command bytes through CRB data buffer MMIO using mixed 8B/4B/1B writes */
    u32 off = 0;
    while (off + 8u <= cmd_len) {
        u64 w = 0;
        for (u32 b = 0; b < 8u; b++)
            w |= ((u64)cmd[off + b] << (b * 8u));
        test_tpm_write64(0, HV_WIN_TPM_DATA_BUF_OFF + off, w);
        off += 8u;
    }
    while (off < cmd_len) {
        u64 bval = cmd[off];
        CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF + off, &bval,
                                     true, 0));
        off++;
    }

    /* Trigger execution via CTRL_START */
    test_tpm_write32(0, TPM_CRB_REG_CTRL_START, TPM_CRB_START_START);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_START) == 0u);

    /* Read 10-byte response header first, then remaining payload via MMIO */
    for (u32 i = 0; i < 10u; i++) {
        u64 bval = 0;
        CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF + i, &bval,
                                     false, 0));
        rsp[i] = (u8)(bval & 0xFFu);
    }
    u32 rsp_len = test_be32(rsp + 2);
    CHECK(rsp_len >= 10u && rsp_len <= rsp_cap);
    for (u32 i = 10u; i < rsp_len; i++) {
        u64 bval = 0;
        CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF + i, &bval,
                                     false, 0));
        rsp[i] = (u8)(bval & 0xFFu);
    }
    return rsp_len;
}

static void test_tpm2_crb_emulator(void)
{
    g_tpm_mock_ticks = 24000000ULL * 10ULL; /* t = 10.000s */
    hv_win_tpm_set_host_clock(test_tpm_clock_ticks, 24000000ULL);
    hv_win_tpm_reset();

    /* 1. Verify SHA-256 FIPS 180-4 known test vectors ("", "abc") */
    static const u8 sha256_empty[32] = {
        0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14, 0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9,
        0x24, 0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c, 0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52,
        0xb8, 0x55,
    };
    static const u8 sha256_abc[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22,
        0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00,
        0x15, 0xad,
    };
    u8 digest[32];
    hv_win_tpm_sha256((const u8 *)"", 0, digest);
    CHECK(memcmp(digest, sha256_empty, 32) == 0);
    hv_win_tpm_sha256((const u8 *)"abc", 3, digest);
    CHECK(memcmp(digest, sha256_abc, 32) == 0);

    /* 2. Bounds check MMIO window [0x0F4000000, +0x5000) */
    u64 tmp = 0;
    CHECK(!hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE - 4ULL, &tmp, false, 2));
    CHECK(!hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_CRB_SIZE, &tmp, false, 2));

    /* 3. Verify TCG CRB control & locality registers */
    CHECK(test_tpm_read32(0, TPM_CRB_REG_LOC_STATE) ==
          (TPM_LOC_STATE_REG_VALID | TPM_LOC_STATE_ESTABLISHED));
    CHECK(test_tpm_read32(0, TPM_CRB_REG_LOC_STS) == 0u);
    test_tpm_write32(0, TPM_CRB_REG_LOC_CTRL, TPM_LOC_CTRL_REQUEST_ACCESS);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_LOC_STATE) ==
          (TPM_LOC_STATE_REG_VALID | TPM_LOC_STATE_ASSIGNED | TPM_LOC_STATE_ESTABLISHED));
    CHECK(test_tpm_read32(0, TPM_CRB_REG_LOC_STS) == TPM_LOC_STS_GRANTED);

    /* Locality 2 can seize from Locality 0 */
    test_tpm_write32(2, TPM_CRB_REG_LOC_CTRL, TPM_LOC_CTRL_SEIZE);
    CHECK(test_tpm_read32(2, TPM_CRB_REG_LOC_STS) == TPM_LOC_STS_GRANTED);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_LOC_STS) == TPM_LOC_STS_BEEN_SEIZED);
    test_tpm_write32(2, TPM_CRB_REG_LOC_CTRL, TPM_LOC_CTRL_RELINQUISH);
    test_tpm_write32(0, TPM_CRB_REG_LOC_CTRL, TPM_LOC_CTRL_REQUEST_ACCESS);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_LOC_STS) == TPM_LOC_STS_GRANTED);

    /* INTF_ID (32-bit + 64-bit), CTRL_EXT, CTRL_REQ/STS, CMD/RSP buffer descriptors */
    CHECK(test_tpm_read32(0, TPM_CRB_REG_INTF_ID) == TPM_CRB_INTF_ID_LO);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_INTF_ID_HI) == TPM_CRB_INTF_ID_HI);
    CHECK(test_tpm_read64(0, TPM_CRB_REG_INTF_ID) ==
          (((u64)TPM_CRB_INTF_ID_HI << 32) | TPM_CRB_INTF_ID_LO));

    test_tpm_write64(0, TPM_CRB_REG_CTRL_EXT, 0x1122334455667788ULL);
    CHECK(test_tpm_read64(0, TPM_CRB_REG_CTRL_EXT) == 0x1122334455667788ULL);

    test_tpm_write32(0, TPM_CRB_REG_CTRL_REQ, TPM_CRB_REQ_GO_IDLE);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_REQ) == 0u);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_STS) == TPM_CRB_STS_IDLE);
    test_tpm_write32(0, TPM_CRB_REG_CTRL_REQ, TPM_CRB_REQ_CMD_READY);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_STS) == 0u);

    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_CMD_SIZE) == HV_WIN_TPM_DATA_BUF_SIZE);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_CMD_LADDR) == 0xF4000080u);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_CMD_HADDR) == 0u);
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_RSP_SIZE) == HV_WIN_TPM_DATA_BUF_SIZE);
    CHECK(test_tpm_read64(0, TPM_CRB_REG_CTRL_RSP_ADDR) == 0x00000000F4000080ULL);

    u8 cmd[256];
    u8 rsp[512];

    /* 4. TPM2_Startup(CLEAR) + idempotent second call -> TPM_RC_INITIALIZE */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be16(rsp + 0) == TPM_ST_NO_SESSIONS);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_INITIALIZE);

    /* 5. TPM2_SelfTest + TPM2_GetTestResult */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 11u);
    test_put_be32(cmd + 6, TPM_CC_SELF_TEST);
    cmd[10] = 1u; /* fullTest = YES */
    CHECK(test_tpm_submit(cmd, 11u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 10u);
    test_put_be32(cmd + 6, TPM_CC_GET_TEST_RESULT);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 16u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be16(rsp + 10) == 0u);
    CHECK(test_be32(rsp + 12) == TPM_RC_SUCCESS);

    /* 6. TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES) */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 22u);
    test_put_be32(cmd + 6, TPM_CC_GET_CAPABILITY);
    test_put_be32(cmd + 10, TPM_CAP_TPM_PROPERTIES);
    test_put_be32(cmd + 14, TPM_PT_FAMILY_INDICATOR);
    test_put_be32(cmd + 18, 64u);
    u32 rlen = test_tpm_submit(cmd, 22u, rsp, sizeof(rsp));
    CHECK(rlen > 19u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(rsp[10] == 0u); /* moreData = NO */
    CHECK(test_be32(rsp + 11) == TPM_CAP_TPM_PROPERTIES);
    u32 prop_cnt = test_be32(rsp + 15);
    CHECK(prop_cnt >= 10u);

    bool saw_family = false, saw_mfr = false, saw_vendor = false, saw_fw = false, saw_pcr = false;
    bool saw_inbuf = false, saw_maxrsp = false, saw_rev = false;
    for (u32 i = 0; i < prop_cnt; i++) {
        u32 p = test_be32(rsp + 19u + i * 8u);
        u32 v = test_be32(rsp + 19u + i * 8u + 4u);
        if (p == TPM_PT_FAMILY_INDICATOR) {
            CHECK(v == 0x322E3000u); /* "2.0\0" */
            saw_family = true;
        } else if (p == TPM_PT_LEVEL) {
            CHECK(v == 0u);
        } else if (p == TPM_PT_REVISION) {
            CHECK(v == 159u);
            saw_rev = true;
        } else if (p == TPM_PT_MANUFACTURER) {
            CHECK(v == 0x4150504Cu); /* "APPL" */
            saw_mfr = true;
        } else if (p == TPM_PT_VENDOR_STRING_1) {
            CHECK(v == 0x41536957u); /* "ASiW" */
            saw_vendor = true;
        } else if (p == TPM_PT_FIRMWARE_VERSION_1) {
            CHECK(v == 0x00010000u);
            saw_fw = true;
        } else if (p == TPM_PT_PCR_COUNT) {
            CHECK(v == 24u);
            saw_pcr = true;
        } else if (p == TPM_PT_PCR_SELECT_MIN) {
            CHECK(v == 3u);
        } else if (p == TPM_PT_INPUT_BUFFER) {
            CHECK(v == 0xF80u);
            saw_inbuf = true;
        } else if (p == TPM_PT_MAX_RESPONSE_SIZE) {
            CHECK(v == 0xF80u);
            saw_maxrsp = true;
        }
    }
    CHECK(saw_family && saw_rev && saw_mfr && saw_vendor && saw_fw && saw_pcr && saw_inbuf &&
          saw_maxrsp);

    /* Pagination check: propertyCount = 2 must set moreData = 1 */
    test_put_be32(cmd + 18, 2u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 19u + 16u);
    CHECK(rsp[10] == 1u);
    CHECK(test_be32(rsp + 15) == 2u);

    /* TPM_CAP_PCRS: SHA-256 bank, 24 PCRs */
    test_put_be32(cmd + 10, TPM_CAP_PCRS);
    test_put_be32(cmd + 14, 0u);
    test_put_be32(cmd + 18, 8u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 25u);
    CHECK(test_be32(rsp + 15) == 1u);
    CHECK(test_be16(rsp + 19) == TPM_ALG_SHA256);
    CHECK(rsp[21] == 3u && rsp[22] == 0xFFu && rsp[23] == 0xFFu && rsp[24] == 0xFFu);

    /* TPM_CAP_COMMANDS + TPM_CAP_ALGS */
    test_put_be32(cmd + 10, TPM_CAP_COMMANDS);
    test_put_be32(cmd + 14, 0u);
    test_put_be32(cmd + 18, 32u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 19u + 31u * 4u);
    CHECK(test_be32(rsp + 15) == 31u);
    u32 prev_cc = 0;
    for (u32 i = 0; i < 31u; i++) {
        u32 cc = test_be32(rsp + 19u + i * 4u) & 0xFFFFu;
        CHECK(cc > prev_cc); /* Strictly ascending TPM_CAP_COMMANDS invariant */
        prev_cc = cc;
    }

    test_put_be32(cmd + 10, TPM_CAP_ALGS);
    test_put_be32(cmd + 14, 0u);
    test_put_be32(cmd + 18, 32u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 19u + 19u * 6u);
    CHECK(test_be32(rsp + 15) == 19u);
    CHECK(test_be16(rsp + 19u) == TPM_ALG_RSA && test_be16(rsp + 25u) == TPM_ALG_SHA1 &&
          test_be16(rsp + 19u + 7u * 6u) == TPM_ALG_SHA256);
    u16 prev_alg = 0;
    for (u32 i = 0; i < 19u; i++) {
        u16 alg = test_be16(rsp + 19u + i * 6u);
        CHECK(alg > prev_alg); /* Strictly ascending TPM_CAP_ALGS invariant */
        prev_alg = alg;
    }

    /* 7. TPM2_GetRandom: distinct non-zero 32-byte outputs + 64-byte cap */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_GET_RANDOM);
    test_put_be16(cmd + 10, 32u);
    u8 rand1[32], rand2[32];
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 44u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be16(rsp + 10) == 32u);
    memcpy(rand1, rsp + 12, 32);

    g_tpm_mock_ticks += 12345ULL;
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 44u);
    memcpy(rand2, rsp + 12, 32);
    CHECK(memcmp(rand1, rand2, 32) != 0);

    test_put_be16(cmd + 10, 128u);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 12u + HV_WIN_TPM_MAX_RANDOM);
    CHECK(test_be16(rsp + 10) == HV_WIN_TPM_MAX_RANDOM);

    /* 8. TPM2_PCR_Read (initial zero) -> TPM2_PCR_Extend (TPM_ST_SESSIONS) -> TPM2_PCR_Read */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 20u);
    test_put_be32(cmd + 6, TPM_CC_PCR_READ);
    test_put_be32(cmd + 10, 1u);
    test_put_be16(cmd + 14, TPM_ALG_SHA256);
    cmd[16] = 3u;
    cmd[17] = 0x01u; /* PCR 0 */
    cmd[18] = 0x00u;
    cmd[19] = 0x00u;
    CHECK(test_tpm_submit(cmd, 20u, rsp, sizeof(rsp)) == 10u + 4u + 10u + 4u + 34u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be32(rsp + 10) == 0u); /* pcrUpdateCounter == 0 */
    CHECK(test_be32(rsp + 24) == 1u); /* 1 digest */
    CHECK(test_be16(rsp + 28) == 32u);
    u8 zeros[32];
    memset(zeros, 0, sizeof(zeros));
    CHECK(memcmp(rsp + 30, zeros, 32) == 0);

    /* Extend PCR 0 using TPM_ST_SESSIONS (9-byte empty PWAP session) with 0xAA*32 */
    u8 ext_val[32];
    memset(ext_val, 0xAA, sizeof(ext_val));
    u32 pos = 0;
    test_put_be16(cmd + pos, TPM_ST_SESSIONS);
    pos += 2;
    pos += 4; /* commandSize filled below */
    test_put_be32(cmd + pos, TPM_CC_PCR_EXTEND);
    pos += 4;
    test_put_be32(cmd + pos, 0u); /* pcrHandle = PCR 0 */
    pos += 4;
    test_put_be32(cmd + pos, 9u); /* authSize = 9 */
    pos += 4;
    test_put_be32(cmd + pos, 0x40000009u); /* TPM_RS_PW */
    pos += 4;
    test_put_be16(cmd + pos, 0u); /* nonce.size = 0 */
    pos += 2;
    cmd[pos++] = 0u; /* sessionAttributes = 0 */
    test_put_be16(cmd + pos, 0u); /* hmac.size = 0 */
    pos += 2;
    test_put_be32(cmd + pos, 1u); /* TPML_DIGEST_VALUES count = 1 */
    pos += 4;
    test_put_be16(cmd + pos, TPM_ALG_SHA256);
    pos += 2;
    memcpy(cmd + pos, ext_val, 32);
    pos += 32;
    test_put_be32(cmd + 2, pos);
    CHECK(test_tpm_submit(cmd, pos, rsp, sizeof(rsp)) == 19u);
    CHECK(test_be16(rsp + 0) == TPM_ST_SESSIONS);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be32(rsp + 10) == 0u); /* parameterSize = 0 */

    /* Compute expected PCR0 = SHA-256(0x00*32 || 0xAA*32) and compare against PCR_Read */
    u8 concat[64], expected_pcr0[32];
    memset(concat, 0, 32);
    memcpy(concat + 32, ext_val, 32);
    hv_win_tpm_sha256(concat, 64, expected_pcr0);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 20u);
    test_put_be32(cmd + 6, TPM_CC_PCR_READ);
    test_put_be32(cmd + 10, 1u);
    test_put_be16(cmd + 14, TPM_ALG_SHA256);
    cmd[16] = 3u;
    cmd[17] = 0x01u;
    cmd[18] = 0x00u;
    cmd[19] = 0x00u;
    CHECK(test_tpm_submit(cmd, 20u, rsp, sizeof(rsp)) == 62u);
    CHECK(test_be32(rsp + 10) == 1u); /* pcrUpdateCounter == 1 */
    CHECK(memcmp(rsp + 30, expected_pcr0, 32) == 0);

    /* Invalid PCR handle (24) must return TPM_RC_HANDLE */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 52u);
    test_put_be32(cmd + 6, TPM_CC_PCR_EXTEND);
    test_put_be32(cmd + 10, 24u);
    test_put_be32(cmd + 14, 1u);
    test_put_be16(cmd + 18, TPM_ALG_SHA256);
    memcpy(cmd + 20, ext_val, 32);
    CHECK(test_tpm_submit(cmd, 52u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_HANDLE);

    /* 9. TPM2_ReadClock advances accurately in milliseconds */
    g_tpm_mock_ticks += 24000000ULL * 2ULL + 24000ULL * 500ULL; /* +2500 ms */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 10u);
    test_put_be32(cmd + 6, TPM_CC_READ_CLOCK);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 35u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be64(rsp + 10) == 2500ULL);
    CHECK(test_be64(rsp + 18) == 2500ULL);
    CHECK(test_be32(rsp + 26) == 1u); /* resetCount = 1 */
    CHECK(test_be32(rsp + 30) == 0u); /* restartCount = 0 */
    CHECK(rsp[34] == 1u);             /* safe = YES */

    /* 10. Shutdown(STATE) + Startup(STATE) preserves PCR 0; Shutdown(CLEAR) + Startup(CLEAR) wipes it */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_SHUTDOWN);
    test_put_be16(cmd + 10, TPM_SU_STATE);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_STATE);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    test_put_be32(cmd + 2, 20u);
    test_put_be32(cmd + 6, TPM_CC_PCR_READ);
    test_put_be32(cmd + 10, 1u);
    test_put_be16(cmd + 14, TPM_ALG_SHA256);
    cmd[16] = 3u;
    cmd[17] = 0x01u;
    cmd[18] = 0x00u;
    cmd[19] = 0x00u;
    CHECK(test_tpm_submit(cmd, 20u, rsp, sizeof(rsp)) == 62u);
    CHECK(memcmp(rsp + 30, expected_pcr0, 32) == 0);

    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_SHUTDOWN);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);

    test_put_be32(cmd + 2, 20u);
    test_put_be32(cmd + 6, TPM_CC_PCR_READ);
    test_put_be32(cmd + 10, 1u);
    test_put_be16(cmd + 14, TPM_ALG_SHA256);
    cmd[16] = 3u;
    cmd[17] = 0x01u;
    cmd[18] = 0x00u;
    cmd[19] = 0x00u;
    CHECK(test_tpm_submit(cmd, 20u, rsp, sizeof(rsp)) == 62u);
    CHECK(memcmp(rsp + 30, zeros, 32) == 0);

    /* Unknown command code returns TPM_RC_COMMAND_CODE */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 10u);
    test_put_be32(cmd + 6, 0x00000199u);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_COMMAND_CODE);

    /* Clean reset restores default state */
    hv_win_tpm_reset();
    CHECK(test_tpm_read32(0, TPM_CRB_REG_LOC_STS) == 0u);
    hv_win_tpm_set_host_clock(NULL, 24000000ULL);
}

/* ============================================================================
 * Suite 14: Bounded-Latency 30-Bit Shadow FB Blitter (hv_win.h)
 * ============================================================================ */

static u64 g_fb_mock_clock_ticks = 0;
static u64 g_fb_mock_clock_step = 0;

static u64 test_fb_mock_clock(void)
{
    u64 now = g_fb_mock_clock_ticks;
    g_fb_mock_clock_ticks += g_fb_mock_clock_step;
    return now;
}

static void test_fb_shadow_60hz_blitter(void)
{
    const u32 width = 64u;
    const u32 height = 1664u; /* Full Retina M2/M4 panel height */
    const u32 stride = width * 4u;
    const size_t total = (size_t)stride * (size_t)height;
    const u32 expected_dirty_ticks =
        (height + HV_WIN_FB_MAX_DIRTY_PER_TICK - 1u) / HV_WIN_FB_MAX_DIRTY_PER_TICK;
    const u32 expected_scan_ticks =
        (height + HV_WIN_FB_MAX_SCAN_PER_TICK - 1u) / HV_WIN_FB_MAX_SCAN_PER_TICK;

    CHECK(HV_WIN_FB_MAX_SCAN_PER_TICK <= 320u && HV_WIN_FB_MAX_SCAN_PER_TICK >= 128u);
    CHECK(HV_WIN_FB_MAX_DIRTY_PER_TICK <= 128u && HV_WIN_FB_MAX_DIRTY_PER_TICK >= 64u);
    CHECK(HV_WIN_FB_MAX_BUDGET_US <= 1200ULL && HV_WIN_FB_MAX_BUDGET_US >= 500ULL);

    u32 *shadow = (u32 *)calloc(height * width, sizeof(u32));
    u32 *hw_fb = (u32 *)calloc(height * width, sizeof(u32));
    CHECK(shadow != NULL && hw_fb != NULL);

    struct hv_win_fb_shadow_state st;
    CHECK(hv_win_fb_shadow_setup_state(&st, (u64)(uintptr_t)shadow, (u64)(uintptr_t)hw_fb, width,
                                       height, stride) == 0);
    CHECK(st.enabled && st.pending);

    /* 1. Initial full-frame paint is strictly bounded by HV_WIN_FB_MAX_DIRTY_PER_TICK per tick
     *    and converges across all 1664 rows in exact ceil(1664 / 96) = 18 ticks */
    u32 init_ticks = 0;
    u32 init_total = 0;
    do {
        u32 prev_y = st.cursor_y;
        u32 d = hv_win_fb_shadow_step(&st);
        CHECK(d > 0u && d <= HV_WIN_FB_MAX_DIRTY_PER_TICK);
        if (st.pending)
            CHECK(st.cursor_y == prev_y + d);
        else
            CHECK(st.cursor_y == 0u);
        init_total += d;
        init_ticks++;
    } while (st.pending && init_ticks < 64u);
    CHECK(init_ticks == expected_dirty_ticks);
    CHECK(init_total == height);
    CHECK(!st.pending && st.cursor_y == 0u);

    /* 2. Static frame performs 0 conversions AND strictly bounds scanned rows per tick
     *    to HV_WIN_FB_MAX_SCAN_PER_TICK (completing a full sweep in ceil(1664/288) = 6 ticks) */
    u32 scan_ticks = 0;
    do {
        u32 prev_y = st.cursor_y;
        CHECK(hv_win_fb_shadow_step(&st) == 0u);
        scan_ticks++;
        if (st.pending) {
            CHECK(st.cursor_y == prev_y + HV_WIN_FB_MAX_SCAN_PER_TICK);
            CHECK(st.cursor_y < height);
        } else {
            CHECK(st.cursor_y == 0u);
        }
    } while (st.pending && scan_ticks < 32u);
    CHECK(scan_ticks == expected_scan_ticks);
    CHECK(!st.pending && st.cursor_y == 0u);

    /* 3. Plant sentinel in an untouched row (y=500) to verify unchanged rows are skipped */
    hw_fb[500u * width] = 0xDEADBEEFu;

    /* 4. Multi-band animation dirtying top (y=0..31), mid (y=800..831), and bottom (y=1632..1663)
     *    (96 rows spanning the entire 1664-row panel) converges in <= expected_scan_ticks bounded
     *    slices with every tick obeying both scan and dirty caps */
    const u32 px_red = 0x00FF0000u;   /* BGRX8: R=255 -> 0x3FF00000 */
    const u32 px_green = 0x0000FF00u; /* BGRX8: G=255 -> 0x000FFC00 */
    const u32 px_blue = 0x000000FFu;  /* BGRX8: B=255 -> 0x000003FF */
    for (u32 y = 0; y < 32u; y++)
        for (u32 x = 0; x < width; x++)
            shadow[y * width + x] = px_red;
    for (u32 y = 800u; y < 832u; y++)
        for (u32 x = 0; x < width; x++)
            shadow[y * width + x] = px_green;
    for (u32 y = 1632u; y < 1664u; y++)
        for (u32 x = 0; x < width; x++)
            shadow[y * width + x] = px_blue;

    u32 anim_ticks = 0;
    u32 anim_dirty = 0;
    do {
        u32 prev_y = st.cursor_y;
        u32 d = hv_win_fb_shadow_step(&st);
        u32 advanced = st.pending ? (st.cursor_y - prev_y) : (height - prev_y);
        CHECK(d <= HV_WIN_FB_MAX_DIRTY_PER_TICK);
        CHECK(advanced > 0u && advanced <= HV_WIN_FB_MAX_SCAN_PER_TICK);
        anim_dirty += d;
        anim_ticks++;
    } while (st.pending && anim_ticks < 32u);
    CHECK(anim_dirty == 96u);
    CHECK(anim_ticks == expected_scan_ticks);
    CHECK(!st.pending && st.cursor_y == 0u);

    /* Verify exact 30-bit x2r10g10b10 conversion across top, mid, bottom rows */
    CHECK(hw_fb[0u * width + 0u] == 0x3FF00000u);
    CHECK(hw_fb[31u * width + width - 1u] == 0x3FF00000u);
    CHECK(hw_fb[800u * width + 7u] == 0x000FFC00u);
    CHECK(hw_fb[1663u * width + width - 1u] == 0x000003FFu);
    /* Untouched row sentinel MUST remain untouched (not rewritten) */
    CHECK(hw_fb[500u * width] == 0xDEADBEEFu);

    /* 5. Contiguous single-band animation (96 dirty rows at y=0..95) completes in 1 single tick */
    for (u32 y = 0; y < HV_WIN_FB_MAX_DIRTY_PER_TICK; y++)
        for (u32 x = 0; x < width; x++)
            shadow[y * width + x] = px_green;
    u32 band_d = hv_win_fb_shadow_step(&st);
    CHECK(band_d == HV_WIN_FB_MAX_DIRTY_PER_TICK);
    CHECK(st.pending && st.cursor_y == HV_WIN_FB_MAX_DIRTY_PER_TICK);
    /* Drain remainder of frame cleanly */
    while (st.pending)
        CHECK(hv_win_fb_shadow_step(&st) == 0u);
    CHECK(st.cursor_y == 0u);

    /* 6. Full-screen flash (all 1664 rows changed) completes in exact ceil(1664/96) = 18 ticks */
    for (u32 y = 0; y < height; y++)
        for (u32 x = 0; x < width; x++)
            shadow[y * width + x] = 0x00FFFFFFu;

    u32 flash_ticks = 0;
    u32 flash_total = 0;
    do {
        u32 d = hv_win_fb_shadow_step(&st);
        CHECK(d > 0u && d <= HV_WIN_FB_MAX_DIRTY_PER_TICK);
        flash_total += d;
        flash_ticks++;
    } while (st.pending && flash_ticks < 64u);
    CHECK(flash_ticks == expected_dirty_ticks);
    CHECK(flash_total == height);
    CHECK(hw_fb[0] == 0x3FFFFFFFu);
    CHECK(hw_fb[500u * width] == 0x3FFFFFFFu);
    CHECK(hw_fb[(height - 1u) * width + (width - 1u)] == 0x3FFFFFFFu);

    /* 7. Wall-clock CNTPCT budget preemption & seamless cursor_y resume (hv_win_fb_shadow_step_budgeted) */
    for (u32 y = 0; y < 25u; y++)
        for (u32 x = 0; x < width; x++)
            shadow[y * width + x] = px_red;
    g_fb_mock_clock_ticks = 100000ULL;
    g_fb_mock_clock_step = 1000ULL; /* t0=100k; checks at row 1..5 see 1k,2k,3k,4k,5k -> stops at 5 rows */
    u32 b_d1 = hv_win_fb_shadow_step_budgeted(&st, test_fb_mock_clock, 5000ULL);
    CHECK(b_d1 == 5u && st.pending && st.cursor_y == 5u);
    u32 b_total = b_d1;
    u32 b_ticks = 1u;
    while (st.pending && b_ticks < 400u) {
        u32 prev_y = st.cursor_y;
        u32 d = hv_win_fb_shadow_step_budgeted(&st, test_fb_mock_clock, 5000ULL);
        u32 adv = st.pending ? (st.cursor_y - prev_y) : (height - prev_y);
        CHECK(adv >= 1u && adv <= 5u);
        b_total += d;
        b_ticks++;
    }
    CHECK(!st.pending && st.cursor_y == 0u && b_total == 25u);
    CHECK(hw_fb[24u * width + 0u] == 0x3FF00000u);

    /* Extreme tight budget (1 tick): MUST still advance >= 1 row per call (zero livelock) */
    g_fb_mock_clock_step = 50000ULL;
    CHECK(hv_win_fb_shadow_step_budgeted(&st, test_fb_mock_clock, 1ULL) == 0u);
    CHECK(st.pending && st.cursor_y == 1u);
    st.cursor_y = 0u;
    st.pending = false;

    /* 8. 8-way 64-byte row hash sensitivity across low, mid, and MSB (bit 63) bit flips */
    u64 h_base = hv_win_fb_shadow_hash_row((const u64 *)shadow, width);
    shadow[15] ^= (1u << 31); /* Flip bit 63 of u64 pair 7 inside 8-way loop */
    u64 h_bit63 = hv_win_fb_shadow_hash_row((const u64 *)shadow, width);
    CHECK(h_bit63 != h_base);
    shadow[15] ^= (1u << 31);
    shadow[0] ^= 1u;
    u64 h_bit0 = hv_win_fb_shadow_hash_row((const u64 *)shadow, width);
    CHECK(h_bit0 != h_base && h_bit0 != h_bit63);
    shadow[0] ^= 1u;

    /* 9. Odd-width scalar tail pixel conversion + 50% dimmed LUT pair/tail check */
    u32 odd_src[18];
    u32 odd_dst[18];
    memset(odd_src, 0, sizeof(odd_src));
    memset(odd_dst, 0, sizeof(odd_dst));
    odd_src[0] = 0x00FF0000u;
    odd_src[1] = 0x0000FF00u;
    odd_src[16] = 0x00804020u; /* R=0x80->0x202, G=0x40->0x101, B=0x20->0x080 */
    CHECK(hv_win_fb_shadow_setup_state(&st, (u64)(uintptr_t)odd_src, (u64)(uintptr_t)odd_dst, 17u,
                                       1u, 72u) == 0);
    CHECK(hv_win_fb_shadow_step(&st) == 1u);
    CHECK(odd_dst[16] == ((0x202u << 20) | (0x101u << 10) | 0x080u));

    hv_win_fb_shadow_set_brightness(&st, 50u);
    CHECK(st.pending && st.cursor_y == 0u);
    CHECK(hv_win_fb_shadow_step(&st) == 1u);
    CHECK(odd_dst[0] == (st.lut_r[0xFFu] | st.lut_g[0u] | st.lut_b[0u]));
    CHECK(odd_dst[1] == (st.lut_r[0u] | st.lut_g[0xFFu] | st.lut_b[0u]));
    CHECK(odd_dst[16] == (st.lut_r[0x80u] | st.lut_g[0x40u] | st.lut_b[0x20u]));

    (void)total;
    free(shadow);
    free(hw_fb);
}

/* ============================================================================
 * Suite 15: Named HV_WIN_FLAG_* Macros & Apple Hardware TSO SoC Gating
 * ============================================================================ */

static void test_win_flags_and_tso_soc_gating(void)
{
    /* Verify bit layout of HV_WIN_FLAG_* macros */
    CHECK(HV_WIN_FLAG_PCIE == 1ULL);
    CHECK(HV_WIN_FLAG_XHCI == 2ULL);
    CHECK(HV_WIN_FLAG_ANS == 4ULL);
    CHECK(HV_WIN_FLAG_MTP == 8ULL);
    CHECK(HV_WIN_FLAG_AGX == 16ULL);
    CHECK(HV_WIN_FLAG_TPM == 32ULL);
    CHECK(HV_WIN_FLAG_TSO == 64ULL);

    /* All M1 / M2 / M3 SoCs must enable Apple Hardware TSO */
    static const u32 supported_socs[] = {
        0x8103u, 0x6000u, 0x6001u, 0x6002u, /* M1 family */
        0x8112u, 0x6020u, 0x6021u, 0x6022u, /* M2 family */
        0x8122u, 0x6030u, 0x6031u, 0x6034u, /* M3 family */
    };
    for (size_t i = 0; i < sizeof(supported_socs) / sizeof(supported_socs[0]); i++)
        CHECK(hv_win_tso_soc_supported(supported_socs[i]));

    /* M4 family (T8132/T6040/T6041), M5, and unknown SoCs must safely skip TSO */
    static const u32 unsupported_socs[] = {
        0x8132u, /* M4 */
        0x6040u, /* M4 Pro */
        0x6041u, /* M4 Max */
        0x6050u, /* M5 Pro */
        0x6051u, /* M5 Max */
        0x6032u, /* M3 Ultra (not in whitelist) */
        0x8015u, /* A11 */
        0x0000u,
        0xFFFFu,
    };
    for (size_t i = 0; i < sizeof(unsupported_socs) / sizeof(unsupported_socs[0]); i++)
        CHECK(!hv_win_tso_soc_supported(unsupported_socs[i]));
}

/* ============================================================================
 * Suite 16: Modern Standby (S0ix) & PSCI CPU_SUSPEND / SYSTEM_SUSPEND
 * ============================================================================ */

struct mock_s0ix_hw {
    int current_cpu;
    u64 ram_base;
    u64 ram_size;
    bool pending_irq;
    u32 next_wake_irq;
    u32 wait_calls;
    u32 last_wait_mode;
    u32 quiesce_calls;
    u32 resume_calls;
    u32 order_seq;
    u32 quiesce_seq;
    u32 wait_seq;
    u32 resume_seq;
    u8 sys_pstate_during_wait;
    u8 cpu_pstate_during_wait;
};

static struct mock_s0ix_hw g_s0ix_hw;

static int mock_s0ix_cur_cpu(void)
{
    return g_s0ix_hw.current_cpu;
}

static int mock_s0ix_start_cpu(u32 cpu_id, u64 entry_point, u64 context_id)
{
    (void)cpu_id;
    (void)entry_point;
    (void)context_id;
    return HV_PSCI_SUCCESS;
}

static int mock_s0ix_stop_cpu(u32 cpu_id)
{
    (void)cpu_id;
    return HV_PSCI_SUCCESS;
}

static bool mock_s0ix_validate_ram(u64 addr)
{
    return addr >= g_s0ix_hw.ram_base && addr < g_s0ix_hw.ram_base + g_s0ix_hw.ram_size;
}

static bool mock_s0ix_has_pending_irq(u32 cpu_id)
{
    (void)cpu_id;
    return g_s0ix_hw.pending_irq;
}

static u32 mock_s0ix_wait_for_wake(u32 cpu_id, u32 wait_mode)
{
    const struct hv_win_psci_topology *topo = hv_win_psci_get_topology();
    g_s0ix_hw.wait_calls++;
    g_s0ix_hw.last_wait_mode = wait_mode;
    g_s0ix_hw.wait_seq = ++g_s0ix_hw.order_seq;
    g_s0ix_hw.sys_pstate_during_wait = topo->system_power_state;
    g_s0ix_hw.cpu_pstate_during_wait = topo->cpus[cpu_id].power_state;
    return g_s0ix_hw.next_wake_irq;
}

static void mock_s0ix_quiesce(void)
{
    g_s0ix_hw.quiesce_calls++;
    g_s0ix_hw.quiesce_seq = ++g_s0ix_hw.order_seq;
}

static void mock_s0ix_resume(void)
{
    g_s0ix_hw.resume_calls++;
    g_s0ix_hw.resume_seq = ++g_s0ix_hw.order_seq;
}

static const struct hv_win_psci_ops g_mock_s0ix_ops = {
    .current_cpu = mock_s0ix_cur_cpu,
    .start_cpu = mock_s0ix_start_cpu,
    .stop_cpu = mock_s0ix_stop_cpu,
    .validate_ram_addr = mock_s0ix_validate_ram,
    .has_pending_irq = mock_s0ix_has_pending_irq,
    .wait_for_wake = mock_s0ix_wait_for_wake,
    .system_quiesce = mock_s0ix_quiesce,
    .system_resume = mock_s0ix_resume,
};

static s64 psci_call_ex(u64 x0, u64 x1, u64 x2, u64 x3, struct hv_win_psci_resume_ctx *resume_out)
{
    u64 ret = x0;
    CHECK(hv_win_psci_dispatch_ex(&ret, x1, x2, x3, resume_out));
    return (s64)ret;
}

static void test_psci_modern_standby_s0ix_and_suspend(void)
{
    struct hv_win_psci_cpu_desc descs[MAX_CPUS];
    const u32 m2_counts[2] = {4, 4};
    const char m2_types[2] = {'E', 'P'};
    u32 n = build_cluster_descs(descs, m2_counts, m2_types, 2);

    memset(&g_s0ix_hw, 0, sizeof(g_s0ix_hw));
    g_s0ix_hw.current_cpu = 0;
    g_s0ix_hw.ram_base = 0x800000000ULL;
    g_s0ix_hw.ram_size = 0x200000000ULL; /* 8 GiB guest RAM */

    hv_win_psci_set_ops(&g_mock_s0ix_ops);
    CHECK(hv_win_psci_init_topology(TEST_T8112, descs, n) == 0);

    const struct hv_win_psci_topology *topo = hv_win_psci_get_topology();
    const struct hv_win_psci_stats *stats = hv_win_psci_get_stats();
    CHECK(stats->cpu_suspend_count == 0);
    CHECK(stats->system_suspend_count == 0);
    CHECK(stats->last_wake_irq == HV_PSCI_WAKE_IRQ_NONE);

    /* 1) PSCI_FEATURES advertises CPU_SUSPEND and SYSTEM_SUSPEND (both 32-bit and 64-bit) as 0 */
    CHECK(psci_call(HV_PSCI_FN_FEATURES, HV_PSCI_FN_CPU_SUSPEND_32, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_FEATURES, HV_PSCI_FN_CPU_SUSPEND_64, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_FEATURES, HV_PSCI_FN_SYSTEM_SUSPEND_32, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_FEATURES, HV_PSCI_FN_SYSTEM_SUSPEND_64, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_FEATURES, 0xC40000FFu, 0, 0) == HV_PSCI_NOT_SUPPORTED);

    /* 2) CPU_SUSPEND parameter validation (reserved bits [31:26], [23:17], and PowerLevel=3) */
    struct hv_win_psci_resume_ctx resume;
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, 0x80000000u, 0, 0, &resume) ==
          HV_PSCI_INVALID_PARAMETERS);
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, 0x00020000u, 0, 0, &resume) ==
          HV_PSCI_INVALID_PARAMETERS);
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, 0x03000000u, 0, 0, &resume) ==
          HV_PSCI_INVALID_PARAMETERS);
    CHECK(!resume.valid);
    CHECK(g_s0ix_hw.wait_calls == 0);

    /* 3) CPU_SUSPEND Standby (StateType bit 16 == 0) with pending IRQ -> immediate return, no WFI */
    g_s0ix_hw.pending_irq = true;
    g_s0ix_hw.next_wake_irq = HV_PSCI_WAKE_IRQ_TIMER;
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, 0x00000001u, 0, 0, &resume) == HV_PSCI_SUCCESS);
    CHECK(!resume.valid); /* EL1 state preserved */
    CHECK(g_s0ix_hw.wait_calls == 0);
    CHECK(stats->cpu_suspend_count == 1);
    CHECK(stats->cpu_suspend_standby_count == 1);

    /* 4) CPU_SUSPEND Standby (StateType == 0) with no pending IRQ -> bounded wait, EL1 preserved */
    g_s0ix_hw.pending_irq = false;
    g_s0ix_hw.next_wake_irq = HV_PSCI_WAKE_IRQ_TIMER;
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, 0x01000002u, 0, 0, &resume) == HV_PSCI_SUCCESS);
    CHECK(!resume.valid);
    CHECK(g_s0ix_hw.wait_calls == 1);
    CHECK(g_s0ix_hw.last_wait_mode == HV_PSCI_WAIT_STANDBY);
    CHECK(g_s0ix_hw.cpu_pstate_during_wait == HV_PSCI_PSTATE_STANDBY);
    CHECK(topo->cpus[0].power_state == HV_PSCI_PSTATE_RUN);
    CHECK(stats->cpu_suspend_count == 2);
    CHECK(stats->cpu_suspend_standby_count == 2);
    CHECK(stats->last_wake_irq == HV_PSCI_WAKE_IRQ_TIMER);

    /* 5) CPU_SUSPEND Power-down (StateType bit 16 == 1): invalid address rejection */
    const u32 pstate_pd_core = (1u << HV_PSCI_PWRSTATE_TYPE_SHIFT) | 0x0001u;
    const u32 pstate_pd_cluster =
        (1u << HV_PSCI_PWRSTATE_LEVEL_SHIFT) | (1u << HV_PSCI_PWRSTATE_TYPE_SHIFT) | 0x0002u;
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, pstate_pd_core, 0ULL, 0x1234ULL, &resume) ==
          HV_PSCI_INVALID_ADDRESS);
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, pstate_pd_core, 0x880010002ULL, 0x1234ULL,
                       &resume) == HV_PSCI_INVALID_ADDRESS);
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, pstate_pd_core, 0x27BCC0000ULL, 0x1234ULL,
                       &resume) == HV_PSCI_INVALID_ADDRESS); /* MMIO outside guest RAM */
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, pstate_pd_core, 0xA00000000ULL, 0x1234ULL,
                       &resume) == HV_PSCI_INVALID_ADDRESS); /* Past end of guest RAM */
    CHECK(!resume.valid);
    CHECK(g_s0ix_hw.wait_calls == 1);
    CHECK(stats->cpu_suspend_powerdown_count == 0);

    /* 6) CPU_SUSPEND Power-down (StateType == 1) with valid RAM entry point -> warm-resume handoff */
    const u64 pd_ep = 0x880040000ULL;
    const u64 pd_ctx = 0xCAFEBABE12345678ULL;
    g_s0ix_hw.next_wake_irq = HV_PSCI_WAKE_IRQ_PTIMER;
    CHECK(psci_call_ex(HV_PSCI_FN_CPU_SUSPEND_64, pstate_pd_cluster, pd_ep, pd_ctx, &resume) ==
          HV_PSCI_SUCCESS);
    CHECK(g_s0ix_hw.wait_calls == 2);
    CHECK(g_s0ix_hw.last_wait_mode == HV_PSCI_WAIT_POWERDOWN);
    CHECK(g_s0ix_hw.cpu_pstate_during_wait == HV_PSCI_PSTATE_OFF);
    CHECK(topo->cpus[0].power_state == HV_PSCI_PSTATE_RUN);
    CHECK(resume.valid);
    CHECK(resume.entry_point == pd_ep);
    CHECK(resume.context_id == pd_ctx);
    CHECK(resume.spsr == HV_PSCI_RESUME_SPSR); /* 0x3C5: EL1h, DAIF masked */
    CHECK(resume.sctlr == HV_PSCI_RESUME_SCTLR); /* MMU off */
    CHECK(resume.wake_irq == HV_PSCI_WAKE_IRQ_PTIMER);
    CHECK(stats->cpu_suspend_count == 3);
    CHECK(stats->cpu_suspend_powerdown_count == 1);
    CHECK(stats->last_wake_irq == HV_PSCI_WAKE_IRQ_PTIMER);
    CHECK(hv_win_psci_get_last_resume()->entry_point == pd_ep);
    CHECK(hv_win_psci_get_last_resume()->context_id == pd_ctx);

    /* 7) SYSTEM_SUSPEND must return PSCI_DENIED when any secondary CPU is still online */
    u64 cpu1_mpidr = topo->cpus[1].mpidr & 0xFFFFFFULL;
    CHECK(psci_call(HV_PSCI_FN_CPU_ON_64, cpu1_mpidr, 0x880020000ULL, 1) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, cpu1_mpidr, 0, 0) == HV_PSCI_AFFINITY_ON);

    g_s0ix_hw.current_cpu = 0;
    CHECK(psci_call_ex(HV_PSCI_FN_SYSTEM_SUSPEND_64, 0x880080000ULL, 0xDEADBEEFULL, 0, &resume) ==
          HV_PSCI_DENIED);
    CHECK(!resume.valid);
    CHECK(g_s0ix_hw.quiesce_calls == 0);
    CHECK(g_s0ix_hw.resume_calls == 0);
    CHECK(stats->system_suspend_count == 0);

    /* 8) Power off secondary CPU 1 -> CPU 0 is now the sole online core */
    g_s0ix_hw.current_cpu = 1;
    CHECK(psci_call(HV_PSCI_FN_CPU_OFF, 0, 0, 0) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, cpu1_mpidr, 0, 0) == HV_PSCI_AFFINITY_OFF);

    /* 9) SYSTEM_SUSPEND rejects invalid entry_point_address (zero, unaligned, out-of-RAM) */
    g_s0ix_hw.current_cpu = 0;
    CHECK(psci_call_ex(HV_PSCI_FN_SYSTEM_SUSPEND_64, 0ULL, 0x1111ULL, 0, &resume) ==
          HV_PSCI_INVALID_ADDRESS);
    CHECK(psci_call_ex(HV_PSCI_FN_SYSTEM_SUSPEND_64, 0x880080003ULL, 0x1111ULL, 0, &resume) ==
          HV_PSCI_INVALID_ADDRESS);
    CHECK(psci_call_ex(HV_PSCI_FN_SYSTEM_SUSPEND_64, 0x24EB14000ULL, 0x1111ULL, 0, &resume) ==
          HV_PSCI_INVALID_ADDRESS);
    CHECK(!resume.valid);
    CHECK(g_s0ix_hw.quiesce_calls == 0);
    CHECK(stats->system_suspend_count == 0);

    /* 10) SYSTEM_SUSPEND clean S0ix cycle woken by DockChannel keyboard/trackpad IRQ 850 */
    const u64 s0ix_ep = 0x880080000ULL;
    const u64 s0ix_ctx = 0x50175017AABBCCDDULL;
    g_s0ix_hw.next_wake_irq = HV_PSCI_WAKE_IRQ_DOCKCHANNEL; /* 850 */
    CHECK(psci_call_ex(HV_PSCI_FN_SYSTEM_SUSPEND_64, s0ix_ep, s0ix_ctx, 0, &resume) ==
          HV_PSCI_SUCCESS);
    CHECK(g_s0ix_hw.quiesce_calls == 1);
    CHECK(g_s0ix_hw.resume_calls == 1);
    CHECK(g_s0ix_hw.last_wait_mode == HV_PSCI_WAIT_SYSTEM);
    CHECK(g_s0ix_hw.quiesce_seq < g_s0ix_hw.wait_seq);
    CHECK(g_s0ix_hw.wait_seq < g_s0ix_hw.resume_seq);
    CHECK(g_s0ix_hw.sys_pstate_during_wait == HV_PSCI_PSTATE_OFF);
    CHECK(g_s0ix_hw.cpu_pstate_during_wait == HV_PSCI_PSTATE_OFF);
    CHECK(topo->system_power_state == HV_PSCI_PSTATE_RUN);
    CHECK(topo->cpus[0].power_state == HV_PSCI_PSTATE_RUN);
    CHECK(resume.valid);
    CHECK(resume.entry_point == s0ix_ep);
    CHECK(resume.context_id == s0ix_ctx);
    CHECK(resume.spsr == HV_PSCI_RESUME_SPSR);
    CHECK(resume.sctlr == HV_PSCI_RESUME_SCTLR);
    CHECK(resume.wake_irq == HV_PSCI_WAKE_IRQ_DOCKCHANNEL);
    CHECK(stats->system_suspend_count == 1);
    CHECK(stats->last_wake_irq == HV_PSCI_WAKE_IRQ_DOCKCHANNEL);

    /* 11) Second S0ix cycle woken by SMC lid / power-button IRQ 499 */
    const u64 s0ix_ep2 = 0x880090000ULL;
    const u64 s0ix_ctx2 = 0x0000000049904990ULL;
    g_s0ix_hw.next_wake_irq = HV_PSCI_WAKE_IRQ_SMC; /* 499 */
    CHECK(psci_call_ex(HV_PSCI_FN_SYSTEM_SUSPEND_64, s0ix_ep2, s0ix_ctx2, 0, &resume) ==
          HV_PSCI_SUCCESS);
    CHECK(g_s0ix_hw.quiesce_calls == 2);
    CHECK(g_s0ix_hw.resume_calls == 2);
    CHECK(resume.valid);
    CHECK(resume.entry_point == s0ix_ep2);
    CHECK(resume.context_id == s0ix_ctx2);
    CHECK(resume.wake_irq == HV_PSCI_WAKE_IRQ_SMC);
    CHECK(stats->system_suspend_count == 2);
    CHECK(stats->last_wake_irq == HV_PSCI_WAKE_IRQ_SMC);

    /* 12) SMC32 SYSTEM_SUSPEND_32 masks upper 32 bits of entry_point / context_id */
    g_s0ix_hw.ram_base = 0x40000000ULL;
    g_s0ix_hw.ram_size = 0x40000000ULL;
    g_s0ix_hw.next_wake_irq = HV_PSCI_WAKE_IRQ_TIMER;
    CHECK(psci_call_ex(HV_PSCI_FN_SYSTEM_SUSPEND_32, 0xFFFF000041000000ULL, 0xAAAA000012345678ULL,
                       0, &resume) == HV_PSCI_SUCCESS);
    CHECK(resume.valid);
    CHECK(resume.entry_point == 0x41000000ULL);
    CHECK(resume.context_id == 0x12345678ULL);
    CHECK(stats->system_suspend_count == 3);
    CHECK(stats->last_wake_irq == HV_PSCI_WAKE_IRQ_TIMER);

    hv_win_psci_set_ops(NULL);
}

/* ============================================================================
 * Suite 17: Red-Team Fault-Injection & Security Edge Cases (FB, TPM, PSCI, vGIC, PCIe)
 * ============================================================================ */

static int mock_s0ix_stop_cpu_deny(u32 cpu_id)
{
    (void)cpu_id;
    return HV_PSCI_DENIED;
}

static void test_red_team_fault_injection_and_edge_cases(void)
{
    /* --- 1. FB Shadow Blitter negative / overflow / overlap / SWAR edge cases --- */
    u32 fb_buf[64 * 4];
    u32 hw_buf[64 * 4];
    memset(fb_buf, 0, sizeof(fb_buf));
    memset(hw_buf, 0, sizeof(hw_buf));

    struct hv_win_fb_shadow_state fb_st;
    memset(&fb_st, 0, sizeof(fb_st));

    /* 32-bit width*4 overflow attack: 0x40000001 * 4 wraps to 4 in u32! Must be rejected. */
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, (u64)(uintptr_t)fb_buf, (u64)(uintptr_t)hw_buf,
                                       0x40000001u, 1u, 8u) < 0);
    CHECK(!fb_st.enabled);

    /* Stride < width*4, oversized width/height, unaligned PAs, overlapping buffers, u64 wrap */
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, (u64)(uintptr_t)fb_buf, (u64)(uintptr_t)hw_buf, 64u,
                                       1u, 128u) < 0);
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, (u64)(uintptr_t)fb_buf, (u64)(uintptr_t)hw_buf,
                                       HV_WIN_FB_MAX_WIDTH + 1u, 1u,
                                       (HV_WIN_FB_MAX_WIDTH + 2u) * 4u) < 0);
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, (u64)(uintptr_t)fb_buf, (u64)(uintptr_t)hw_buf, 64u,
                                       HV_WIN_FB_MAX_HEIGHT + 1u, 256u) < 0);
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, (u64)(uintptr_t)fb_buf + 4ULL,
                                       (u64)(uintptr_t)hw_buf, 16u, 1u, 64u) < 0);
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, (u64)(uintptr_t)fb_buf,
                                       (u64)(uintptr_t)fb_buf, 16u, 1u, 64u) < 0);
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, (u64)(uintptr_t)fb_buf,
                                       (u64)(uintptr_t)fb_buf + 64ULL, 16u, 2u, 64u) < 0);
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, 0xFFFFFFFFFFFFFFF8ULL, (u64)(uintptr_t)hw_buf, 16u,
                                       1u, 64u) < 0);

    /* SWAR 2-pixel conversion must match scalar across alpha=0xFF and all boundary channel values */
    static const u8 ch_vals[] = {0x00u, 0x01u, 0x3Fu, 0x40u, 0x7Fu, 0x80u, 0xBFu, 0xC0u, 0xFEu, 0xFFu};
    for (size_t i = 0; i < sizeof(ch_vals); i++) {
        for (size_t j = 0; j < sizeof(ch_vals); j++) {
            u32 p0 = 0xFF000000u | ((u32)ch_vals[i] << 16) | ((u32)ch_vals[j] << 8) | ch_vals[i];
            u32 p1 = 0xAA000000u | ((u32)ch_vals[j] << 16) | ((u32)ch_vals[i] << 8) | ch_vals[j];
            u64 packed = (u64)p0 | ((u64)p1 << 32);
            u64 swar = hv_win_bgrx8x2_to_x2r10g10b10x2(packed);
            u32 exp0 = hv_win_bgrx8_to_x2r10g10b10(p0);
            u32 exp1 = hv_win_bgrx8_to_x2r10g10b10(p1);
            CHECK((u32)(swar & 0xFFFFFFFFULL) == exp0);
            CHECK((u32)(swar >> 32) == exp1);
            CHECK((exp0 >> 30) == 0u && (exp1 >> 30) == 0u);
        }
    }

    /* Teardown disables cleanly */
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, (u64)(uintptr_t)fb_buf, (u64)(uintptr_t)hw_buf, 16u,
                                       2u, 64u) == 0);
    CHECK(fb_st.enabled && hv_win_fb_shadow_step(&fb_st) == 2u);
    CHECK(hv_win_fb_shadow_setup_state(&fb_st, 0, 0, 0, 0, 0) == 0);
    CHECK(!fb_st.enabled && !fb_st.pending && hv_win_fb_shadow_step(&fb_st) == 0u);

    /* --- 2. TPM 2.0 CRB security & fault-injection --- */
    g_tpm_mock_ticks = 24000000ULL * 50ULL;
    hv_win_tpm_set_host_clock(test_tpm_clock_ticks, 24000000ULL);
    hv_win_tpm_reset();

    /* Per-locality CMD/RSP buffer IPA */
    CHECK(test_tpm_read32(2, TPM_CRB_REG_CTRL_CMD_LADDR) == 0xF4002080u);
    CHECK(test_tpm_read32(2, TPM_CRB_REG_CTRL_RSP_ADDR) == 0xF4002080u);

    /* 1-byte and 2-byte partial writes to stateful R/W CTRL_INT_ENABLE preserve sibling bytes */
    test_tpm_write32(0, TPM_CRB_REG_CTRL_INT_ENABLE, 0xAABBCCDDu);
    u64 wv = 0x55ULL;
    CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + TPM_CRB_REG_CTRL_INT_ENABLE + 1u, &wv, true,
                                 0));
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_INT_ENABLE) == 0xAABB55DDu);
    wv = 0x1234ULL;
    CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + TPM_CRB_REG_CTRL_INT_ENABLE + 2u, &wv, true,
                                 1));
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_INT_ENABLE) == 0x123455DDu);

    /* Unaligned 8-byte write across CTRL_EXT + 1 (previously 1u << 64 UB!) */
    test_tpm_write64(0, TPM_CRB_REG_CTRL_EXT, 0x00000000000000EEULL);
    wv = 0x0011223344556677ULL;
    CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + TPM_CRB_REG_CTRL_EXT + 1u, &wv, true, 3));
    CHECK(test_tpm_read32(0, TPM_CRB_REG_CTRL_EXT) == 0x556677EEu);
    CHECK((test_tpm_read32(0, TPM_CRB_REG_CTRL_EXT_HI) & 0x00FFFFFFu) == 0x00223344u);

    /* 16-byte (width=4) read on control regs must zero val[1] (no stack leak) */
    u64 wide_out[2] = {0xDEADDEADDEADDEADULL, 0xBEEFBEEFBEEFBEEFULL};
    CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + TPM_CRB_REG_INTF_ID, wide_out, false, 4));
    CHECK(wide_out[0] == (((u64)TPM_CRB_INTF_ID_HI << 32) | TPM_CRB_INTF_ID_LO));
    CHECK(wide_out[1] == (((u64)test_tpm_read32(0, TPM_CRB_REG_CTRL_EXT_HI) << 32) |
                          test_tpm_read32(0, TPM_CRB_REG_CTRL_EXT)));

    /* Request locality 0 and start TPM */
    test_tpm_write32(0, TPM_CRB_REG_LOC_CTRL, TPM_LOC_CTRL_REQUEST_ACCESS);
    u8 cmd[128], rsp[128];
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* Malformed headers: cmd_size < 10, cmd_size > DATA_BUF_SIZE, u32 max, bad tag, bad sessions */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 9u);
    test_put_be32(cmd + 6, TPM_CC_GET_TEST_RESULT);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_COMMAND_SIZE);

    test_put_be32(cmd + 2, HV_WIN_TPM_DATA_BUF_SIZE + 1u);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_COMMAND_SIZE);

    test_put_be32(cmd + 2, 0xFFFFFFFFu);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_COMMAND_SIZE);

    test_put_be16(cmd + 0, 0x8000u);
    test_put_be32(cmd + 2, 10u);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_BAD_TAG);

    test_put_be16(cmd + 0, TPM_ST_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_GET_RANDOM);
    test_put_be16(cmd + 10, 16u);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_BAD_TAG);

    /* Trailing garbage bytes on PCR_Read must be rejected with TPM_RC_COMMAND_SIZE */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 24u); /* 4 trailing junk bytes */
    test_put_be32(cmd + 6, TPM_CC_PCR_READ);
    test_put_be32(cmd + 10, 1u);
    test_put_be16(cmd + 14, TPM_ALG_SHA256);
    cmd[16] = 3u;
    cmd[17] = 0x01u;
    cmd[18] = 0x00u;
    cmd[19] = 0x00u;
    test_put_be32(cmd + 20, 0xDEADBEEFu);
    CHECK(test_tpm_submit(cmd, 24u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_COMMAND_SIZE);

    /* TPM_CAP_COMMANDS with prop >= 0x10000 must return 0 entries (no 16-bit wraparound) */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 22u);
    test_put_be32(cmd + 6, TPM_CC_GET_CAPABILITY);
    test_put_be32(cmd + 10, TPM_CAP_COMMANDS);
    test_put_be32(cmd + 14, 0x00010000u);
    test_put_be32(cmd + 18, 32u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 19u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(rsp[10] == 0u && test_be32(rsp + 15) == 0u);

    /* CRB_CTRL_CANCEL cancels command cleanly and clears without deadlock */
    test_tpm_write32(0, TPM_CRB_REG_CTRL_CANCEL, 1u);
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 10u);
    test_put_be32(cmd + 6, TPM_CC_GET_TEST_RESULT);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_CANCELED);
    test_tpm_write32(0, TPM_CRB_REG_CTRL_CANCEL, 0u);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 16u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* Cross-command buffer scrubbing: GetRandom(64) followed by 16-byte GetTestResult scrubs [16..75] */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_GET_RANDOM);
    test_put_be16(cmd + 10, 64u);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 76u);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 10u);
    test_put_be32(cmd + 6, TPM_CC_GET_TEST_RESULT);
    CHECK(test_tpm_submit(cmd, 10u, rsp, sizeof(rsp)) == 16u);
    for (u32 off = 16u; off < 76u; off += 4u) {
        u64 leaked = 0xFFFFFFFFULL;
        CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF + off, &leaked,
                                     false, 2));
        CHECK(leaked == 0ULL);
    }

    /* Cross-locality buffer scrubbing on relinquish */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_GET_RANDOM);
    test_put_be16(cmd + 10, 32u);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 44u);
    test_tpm_write32(0, TPM_CRB_REG_LOC_CTRL, TPM_LOC_CTRL_RELINQUISH);
    for (u32 off = 0u; off < 44u; off += 4u) {
        u64 leaked = 0xFFFFFFFFULL;
        CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF + off, &leaked,
                                     false, 2));
        CHECK(leaked == 0ULL);
    }
    hv_win_tpm_set_host_clock(NULL, 24000000ULL);

    /* --- 3. PSCI CPU_OFF rollback + CPU_ON RAM validation --- */
    struct hv_win_psci_cpu_desc descs[MAX_CPUS];
    const u32 m2_counts[2] = {4, 4};
    const char m2_types[2] = {'E', 'P'};
    u32 n = build_cluster_descs(descs, m2_counts, m2_types, 2);

    memset(&g_s0ix_hw, 0, sizeof(g_s0ix_hw));
    g_s0ix_hw.current_cpu = 0;
    g_s0ix_hw.ram_base = 0x800000000ULL;
    g_s0ix_hw.ram_size = 0x200000000ULL;

    struct hv_win_psci_ops deny_ops = g_mock_s0ix_ops;
    deny_ops.stop_cpu = mock_s0ix_stop_cpu_deny;
    hv_win_psci_set_ops(&deny_ops);
    CHECK(hv_win_psci_init_topology(TEST_T8112, descs, n) == 0);

    const struct hv_win_psci_topology *topo = hv_win_psci_get_topology();
    u64 cpu1_mpidr = topo->cpus[1].mpidr & 0xFFFFFFULL;

    /* CPU_ON must reject non-RAM entry point when validate_ram_addr is provided */
    CHECK(psci_call(HV_PSCI_FN_CPU_ON_64, cpu1_mpidr, 0x27BCC0000ULL, 0) ==
          HV_PSCI_INVALID_ADDRESS);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, cpu1_mpidr, 0, 0) == HV_PSCI_AFFINITY_OFF);

    /* Bring CPU 1 online cleanly */
    CHECK(psci_call(HV_PSCI_FN_CPU_ON_64, cpu1_mpidr, 0x880020000ULL, 0) == HV_PSCI_SUCCESS);
    CHECK(psci_call(HV_PSCI_FN_AFFINITY_INFO_64, cpu1_mpidr, 0, 0) == HV_PSCI_AFFINITY_ON);

    /* If platform stop_cpu denies CPU_OFF (e.g. BSP refusal), topology MUST roll back to ON */
    g_s0ix_hw.current_cpu = 0;
    CHECK(psci_call(HV_PSCI_FN_CPU_OFF, 0, 0, 0) == HV_PSCI_DENIED);
    CHECK(topo->cpus[0].affinity_state == HV_PSCI_AFFINITY_ON);
    CHECK(topo->cpus[0].power_state == HV_PSCI_PSTATE_RUN);
    hv_win_psci_set_ops(NULL);

    /* --- 4. vGIC hv_win_vgic_irq_in_flight() for S0ix wake-IRQ storm prevention --- */
    setup_t8112_8c_hw();
    u64 val = 0;
    /* Enable SPI 724 (ANS2 NVMe) and SPI 850 (DockChannel MTP) */
    val = (1ULL << (724u % 32u));
    CHECK(hv_win_vgic_dist_access(NULL, HV_WIN_VGIC_DIST_BASE_36 + GICD_ISENABLER0 + (724u / 32u) * 4u,
                                  &val, true, 2));
    val = (1ULL << (850u % 32u));
    CHECK(hv_win_vgic_dist_access(NULL, HV_WIN_VGIC_DIST_BASE_36 + GICD_ISENABLER0 + (850u / 32u) * 4u,
                                  &val, true, 2));
    CHECK(!hv_win_vgic_irq_in_flight(0, 724u));
    CHECK(!hv_win_vgic_irq_in_flight(0, 850u));

    hv_win_vgic_deliver_aic_irq(0, 850u);
    CHECK(hv_win_vgic_irq_in_flight(0, 850u));
    CHECK(!hv_win_vgic_irq_in_flight(0, 724u));
    CHECK(hv_win_vgic_do_iar1(0) == 850u);
    CHECK(hv_win_vgic_irq_in_flight(0, 850u)); /* Active in LR */
    hv_win_vgic_do_eoir1(0, 850u);
    CHECK(!hv_win_vgic_irq_in_flight(0, 850u));

    /* --- 5. PCIe T8132 pre-registered 192-vector ADT MSI window compatibility --- */
    hv_win_pcie_set_ops(&g_mock_pcie_ops);
    mock_pcie_reset();
    hv_win_msi_reset();
    u32 spi_out = 0;
    CHECK(hv_win_msi_map_range(1506u, HV_WIN_MSI_PCIE_SPI_COUNT, "apcie0", &spi_out) == 0);
    CHECK(spi_out == HV_WIN_MSI_SPI_BASE);
    const struct hv_win_pcie_profile *t8132 = hv_win_pcie_get_soc_profile(TEST_T8132);
    const u64 t8132_port = 0x095000000ULL;
    struct hv_win_pcie_status pst;
    CHECK(hv_win_pcie_handoff_profile(t8132, &t8132_port, 1u, 42u, &pst) == 0);
    CHECK(pst.msi_registered && pst.msi_spi_base == 512u &&
          pst.msi_spi_count == HV_WIN_MSI_PCIE_SPI_COUNT);
    CHECK(g_pcie_hw.unmasked_count == 0u);
    CHECK(g_pcie_hw.masked_count == HV_WIN_MSI_PCIE_SPI_COUNT);
    hv_win_pcie_set_ops(NULL);
}

/* ============================================================================
 * Suite 18: TPM 2.0 Windows Hello PIN & BitLocker Commands + Fault Injection
 * ============================================================================ */

static u32 build_ecc_p256_template(u8 *dst)
{
    u32 p = 0;
    test_put_be16(dst + p, TPM_ALG_ECC);
    p += 2;
    test_put_be16(dst + p, TPM_ALG_SHA256);
    p += 2;
    test_put_be32(dst + p, 0x00030072u); /* fixedTPM|fixedParent|sensitiveDataOrigin|userWithAuth|restricted|decrypt */
    p += 4;
    test_put_be16(dst + p, 0u); /* authPolicy.size = 0 */
    p += 2;
    /* TPMS_ECC_PARMS: AES-128-CFB, scheme=NULL, curve=NIST_P256, kdf=NULL */
    test_put_be16(dst + p, TPM_ALG_AES);
    p += 2;
    test_put_be16(dst + p, 128u);
    p += 2;
    test_put_be16(dst + p, 0x0043u); /* TPM_ALG_CFB */
    p += 2;
    test_put_be16(dst + p, TPM_ALG_NULL);
    p += 2;
    test_put_be16(dst + p, TPM_ECC_NIST_P256);
    p += 2;
    test_put_be16(dst + p, TPM_ALG_NULL);
    p += 2;
    /* TPMS_ECC_POINT unique: empty x, y */
    test_put_be16(dst + p, 0u);
    p += 2;
    test_put_be16(dst + p, 0u);
    p += 2;
    return p;
}

static u32 build_rsa_2048_template(u8 *dst)
{
    u32 p = 0;
    test_put_be16(dst + p, TPM_ALG_RSA);
    p += 2;
    test_put_be16(dst + p, TPM_ALG_SHA256);
    p += 2;
    test_put_be32(dst + p, 0x000300B2u); /* EK attributes */
    p += 4;
    test_put_be16(dst + p, 0u); /* authPolicy.size = 0 */
    p += 2;
    /* TPMS_RSA_PARMS: AES-128-CFB, scheme=NULL, keyBits=2048, exponent=0 */
    test_put_be16(dst + p, TPM_ALG_AES);
    p += 2;
    test_put_be16(dst + p, 128u);
    p += 2;
    test_put_be16(dst + p, 0x0043u);
    p += 2;
    test_put_be16(dst + p, TPM_ALG_NULL);
    p += 2;
    test_put_be16(dst + p, 2048u);
    p += 2;
    test_put_be32(dst + p, 0u);
    p += 4;
    /* TPM2B_PUBLIC_KEY_RSA unique: empty */
    test_put_be16(dst + p, 0u);
    p += 2;
    return p;
}

static u32 build_create_primary_cmd(u8 *cmd, u16 tag, u32 hierarchy, const u8 *tmpl, u32 tmpl_len,
                                    u32 pwap_hmac_len)
{
    u32 pos = 0;
    test_put_be16(cmd + pos, tag);
    pos += 2;
    pos += 4; /* commandSize filled at end */
    test_put_be32(cmd + pos, TPM_CC_CREATE_PRIMARY);
    pos += 4;
    test_put_be32(cmd + pos, hierarchy);
    pos += 4;

    if (tag == TPM_ST_SESSIONS) {
        u32 auth_sz = 9u + pwap_hmac_len;
        test_put_be32(cmd + pos, auth_sz);
        pos += 4;
        test_put_be32(cmd + pos, TPM_RS_PW);
        pos += 4;
        test_put_be16(cmd + pos, 0u);
        pos += 2;
        cmd[pos++] = 0u;
        test_put_be16(cmd + pos, (u16)pwap_hmac_len);
        pos += 2;
        for (u32 i = 0; i < pwap_hmac_len; i++)
            cmd[pos++] = 0x5Au;
    }

    /* inSensitive (4 bytes: 2B userAuth(0) + 2B data(0)) */
    test_put_be16(cmd + pos, 4u);
    pos += 2;
    test_put_be16(cmd + pos, 0u);
    pos += 2;
    test_put_be16(cmd + pos, 0u);
    pos += 2;

    /* inPublic */
    test_put_be16(cmd + pos, (u16)tmpl_len);
    pos += 2;
    memcpy(cmd + pos, tmpl, tmpl_len);
    pos += tmpl_len;

    /* outsideInfo = empty, creationPCR.count = 0 */
    test_put_be16(cmd + pos, 0u);
    pos += 2;
    test_put_be32(cmd + pos, 0u);
    pos += 4;

    test_put_be32(cmd + 2, pos);
    return pos;
}

static u32 build_start_auth_session_cmd(u8 *cmd, u8 session_type, u16 sym_alg, u16 auth_hash,
                                        u16 nonce_len)
{
    u32 pos = 0;
    test_put_be16(cmd + pos, TPM_ST_NO_SESSIONS);
    pos += 2;
    pos += 4;
    test_put_be32(cmd + pos, TPM_CC_START_AUTH_SESSION);
    pos += 4;
    test_put_be32(cmd + pos, TPM_RH_NULL); /* tpmKey */
    pos += 4;
    test_put_be32(cmd + pos, TPM_RH_NULL); /* bind */
    pos += 4;
    test_put_be16(cmd + pos, nonce_len);
    pos += 2;
    for (u16 i = 0; i < nonce_len; i++)
        cmd[pos++] = (u8)(0x10u + (i & 0x3Fu));
    test_put_be16(cmd + pos, 0u); /* encryptedSalt */
    pos += 2;
    cmd[pos++] = session_type;
    test_put_be16(cmd + pos, sym_alg);
    pos += 2;
    if (sym_alg == TPM_ALG_AES) {
        test_put_be16(cmd + pos, 128u);
        pos += 2;
        test_put_be16(cmd + pos, 0x0043u); /* CFB */
        pos += 2;
    }
    test_put_be16(cmd + pos, auth_hash);
    pos += 2;
    test_put_be32(cmd + 2, pos);
    return pos;
}

static void test_tpm2_windows_hello_and_bitlocker(void)
{
    g_tpm_mock_ticks = 24000000ULL * 20ULL;
    hv_win_tpm_set_host_clock(test_tpm_clock_ticks, 24000000ULL);
    hv_win_tpm_reset();

    u8 cmd[640];
    u8 rsp[1024];

    /* Startup(CLEAR) required before session/key/NV commands */
    u32 slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 32u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_INITIALIZE);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* 1. TPM2_StartAuthSession: HMAC (0x02xxxxxx), Policy (0x03xxxxxx), Trial (0x03xxxxxx) */
    slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 32u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 hmac_sess = test_be32(rsp + 10);
    CHECK((hmac_sess >> 24) == TPM_HT_HMAC_SESS);
    CHECK(test_be16(rsp + 14) == 32u);
    u8 nonce1[32];
    memcpy(nonce1, rsp + 16, 32u);

    g_tpm_mock_ticks += 9999ULL;
    slen = build_start_auth_session_cmd(cmd, TPM_SE_POLICY, TPM_ALG_AES, TPM_ALG_SHA256, 16u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 pol_sess = test_be32(rsp + 10);
    CHECK((pol_sess >> 24) == TPM_HT_POLICY_SESS);
    CHECK(memcmp(nonce1, rsp + 16, 32u) != 0);

    slen = build_start_auth_session_cmd(cmd, TPM_SE_TRIAL, TPM_ALG_NULL, TPM_ALG_SHA256, 32u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 trial_sess = test_be32(rsp + 10);
    CHECK((trial_sess >> 24) == TPM_HT_POLICY_SESS && trial_sess != pol_sess);

    /* Fill remaining 5 session slots -> 9th must fail with TPM_RC_SESSION_HANDLES */
    u32 extra_sess[5];
    for (u32 i = 0; i < 5u; i++) {
        slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 16u);
        CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u);
        CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
        extra_sess[i] = test_be32(rsp + 10);
    }
    slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 16u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SESSION_HANDLES);

    /* TPM2_FlushContext cleans up sessions & rejects double-flush */
    for (u32 i = 0; i < 5u; i++) {
        test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
        test_put_be32(cmd + 2, 14u);
        test_put_be32(cmd + 6, TPM_CC_FLUSH_CONTEXT);
        test_put_be32(cmd + 10, extra_sess[i]);
        CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
        CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    }
    test_put_be32(cmd + 10, extra_sess[0]);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_HANDLE_P1); /* 0x1CB: flushHandle is parameter #1 */

    /* 2. TPM2_CreatePrimary (ECC P-256 SRK under TPM_RH_OWNER, ST_SESSIONS PWAP) */
    u8 ecc_tmpl[64];
    u32 ecc_tmpl_len = build_ecc_p256_template(ecc_tmpl);
    u32 clen = build_create_primary_cmd(cmd, TPM_ST_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_tmpl_len, 0u);
    u32 rlen = test_tpm_submit(cmd, clen, rsp, sizeof(rsp));
    CHECK(rlen > 100u);
    CHECK(test_be16(rsp + 0) == TPM_ST_SESSIONS);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 srk_transient = test_be32(rsp + 10);
    CHECK(srk_transient == 0x80000000u);
    u32 param_sz = test_be32(rsp + 14);
    CHECK(rlen == 18u + param_sz + 5u);

    /* Parse CreatePrimary response fields and verify SHA-256 Name + CreationHash + Ticket */
    u32 rp = 18u;
    u16 srk_pub_sz = test_be16(rsp + rp);
    CHECK(srk_pub_sz == ecc_tmpl_len + 64u); /* +32B x + 32B y */
    u8 srk_pub[256];
    memcpy(srk_pub, rsp + rp + 2u, srk_pub_sz);
    rp += 2u + srk_pub_sz;

    u16 cdata_sz = test_be16(rsp + rp);
    CHECK(cdata_sz >= 50u);
    u8 expected_chash[32];
    hv_win_tpm_sha256(rsp + rp + 2u, cdata_sz, expected_chash);
    rp += 2u + cdata_sz;

    CHECK(test_be16(rsp + rp) == 32u);
    CHECK(memcmp(rsp + rp + 2u, expected_chash, 32u) == 0);
    rp += 34u;

    CHECK(test_be16(rsp + rp) == TPM_ST_CREATION);
    CHECK(test_be32(rsp + rp + 2u) == TPM_RH_OWNER);
    CHECK(test_be16(rsp + rp + 6u) == 32u);
    rp += 40u;

    u16 srk_name_sz = test_be16(rsp + rp);
    CHECK(srk_name_sz == 34u);
    u8 srk_name[34];
    memcpy(srk_name, rsp + rp + 2u, 34u);
    rp += 36u;
    CHECK(rp == 18u + param_sz);

    /* Verify Name == 0x000B || SHA256(outPublic) */
    u8 pub_digest[32];
    hv_win_tpm_sha256(srk_pub, srk_pub_sz, pub_digest);
    CHECK(test_be16(srk_name) == TPM_ALG_SHA256);
    CHECK(memcmp(srk_name + 2u, pub_digest, 32u) == 0);

    /* 3. TPM2_CreatePrimary (RSA-2048 EK under TPM_RH_ENDORSEMENT, ST_NO_SESSIONS) */
    u8 rsa_tmpl[64];
    u32 rsa_tmpl_len = build_rsa_2048_template(rsa_tmpl);
    clen = build_create_primary_cmd(cmd, TPM_ST_NO_SESSIONS, TPM_RH_ENDORSEMENT, rsa_tmpl,
                                    rsa_tmpl_len, 0u);
    rlen = test_tpm_submit(cmd, clen, rsp, sizeof(rsp));
    CHECK(rlen > 350u);
    CHECK(test_be16(rsp + 0) == TPM_ST_NO_SESSIONS);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 ek_transient = test_be32(rsp + 10);
    CHECK(ek_transient == 0x80000001u);
    u16 ek_pub_sz = test_be16(rsp + 14);
    CHECK(ek_pub_sz == rsa_tmpl_len + 256u); /* 256B RSA-2048 modulus */
    /* Verify RSA-2048 modulus MSB=1 and LSB=1 (full width & odd) */
    u32 mod_off = 14u + 2u + (rsa_tmpl_len - 2u) + 2u;
    CHECK((rsp[mod_off] & 0x80u) != 0);
    CHECK((rsp[mod_off + 255u] & 0x01u) != 0);

    /* 4. TPM2_ReadPublic on active transient SRK handle */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_READ_PUBLIC);
    test_put_be32(cmd + 10, srk_transient);
    rlen = test_tpm_submit(cmd, 14u, rsp, sizeof(rsp));
    CHECK(rlen == 10u + 2u + srk_pub_sz + 36u + 36u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be16(rsp + 10) == srk_pub_sz);
    CHECK(memcmp(rsp + 12, srk_pub, srk_pub_sz) == 0);
    CHECK(test_be16(rsp + 12 + srk_pub_sz) == 34u);
    CHECK(memcmp(rsp + 14 + srk_pub_sz, srk_name, 34u) == 0);

    /* Verify QualifiedName == 0x000B || SHA256(be32(TPM_RH_OWNER) || srk_name) */
    u8 qn_in[38], expected_qn_digest[32];
    test_put_be32(qn_in, TPM_RH_OWNER);
    memcpy(qn_in + 4, srk_name, 34u);
    hv_win_tpm_sha256(qn_in, sizeof(qn_in), expected_qn_digest);
    u32 qn_off = 14u + srk_pub_sz + 34u;
    CHECK(test_be16(rsp + qn_off) == 34u);
    CHECK(test_be16(rsp + qn_off + 2u) == TPM_ALG_SHA256);
    CHECK(memcmp(rsp + qn_off + 4u, expected_qn_digest, 32u) == 0);

    /* Unknown handle -> TPM_RC_HANDLE */
    test_put_be32(cmd + 10, 0x81000001u);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_HANDLE);

    /* 5. TPM2_EvictControl: persist SRK -> 0x81000001 and EK -> 0x81010001 */
    u32 ep = 0;
    test_put_be16(cmd + ep, TPM_ST_SESSIONS);
    ep += 2;
    ep += 4;
    test_put_be32(cmd + ep, TPM_CC_EVICT_CONTROL);
    ep += 4;
    test_put_be32(cmd + ep, TPM_RH_OWNER);
    ep += 4;
    test_put_be32(cmd + ep, srk_transient);
    ep += 4;
    test_put_be32(cmd + ep, 9u);
    ep += 4;
    test_put_be32(cmd + ep, TPM_RS_PW);
    ep += 4;
    test_put_be16(cmd + ep, 0u);
    ep += 2;
    cmd[ep++] = 0u;
    test_put_be16(cmd + ep, 0u);
    ep += 2;
    test_put_be32(cmd + ep, 0x81000001u);
    ep += 4;
    test_put_be32(cmd + 2, ep);
    CHECK(test_tpm_submit(cmd, ep, rsp, sizeof(rsp)) == 19u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* Duplicate EvictControl to same persistent handle -> TPM_RC_NV_DEFINED */
    CHECK(test_tpm_submit(cmd, ep, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_NV_DEFINED);

    /* Persist EK -> 0x81010001 */
    test_put_be32(cmd + 14, ek_transient);
    test_put_be32(cmd + ep - 4u, 0x81010001u);
    CHECK(test_tpm_submit(cmd, ep, rsp, sizeof(rsp)) == 19u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* Flush transient SRK -> transient gone, persistent 0x81000001 still readable! */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_FLUSH_CONTEXT);
    test_put_be32(cmd + 10, srk_transient);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    test_put_be32(cmd + 6, TPM_CC_READ_PUBLIC);
    test_put_be32(cmd + 10, srk_transient);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_HANDLE);

    test_put_be32(cmd + 10, 0x81000001u);
    rlen = test_tpm_submit(cmd, 14u, rsp, sizeof(rsp));
    CHECK(rlen == 10u + 2u + srk_pub_sz + 36u + 36u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(memcmp(rsp + 12, srk_pub, srk_pub_sz) == 0);

    /* TPM_CAP_HANDLES enumerates persistent handles {0x81000001, 0x81010001} */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 22u);
    test_put_be32(cmd + 6, TPM_CC_GET_CAPABILITY);
    test_put_be32(cmd + 10, TPM_CAP_HANDLES);
    test_put_be32(cmd + 14, 0x81000000u);
    test_put_be32(cmd + 18, 8u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 19u + 8u);
    CHECK(test_be32(rsp + 15) == 2u);
    CHECK(test_be32(rsp + 19) == 0x81000001u && test_be32(rsp + 23) == 0x81010001u);

    /* 6. TPM2_NV_ReadPublic: unprovisioned -> TPM_RC_HANDLE; provisioned -> valid NV_PUBLIC + NAME */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_NV_READ_PUBLIC);
    test_put_be32(cmd + 10, TPM_NV_INDEX_EK_CERT_RSA2048);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_HANDLE);

    CHECK(hv_win_tpm_define_nv_index(TPM_NV_INDEX_EK_CERT_RSA2048, TPM_ALG_SHA256, 0x00040002u,
                                     NULL, 0u, 1024u) == 0);
    rlen = test_tpm_submit(cmd, 14u, rsp, sizeof(rsp));
    CHECK(rlen == 10u + 2u + 14u + 2u + 34u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be16(rsp + 10) == 14u);
    CHECK(test_be32(rsp + 12) == TPM_NV_INDEX_EK_CERT_RSA2048);
    CHECK(test_be16(rsp + 16) == TPM_ALG_SHA256);
    CHECK(test_be32(rsp + 18) == 0x00040002u);
    CHECK(test_be16(rsp + 24) == 1024u);
    u8 nv_digest[32];
    hv_win_tpm_sha256(rsp + 12, 14u, nv_digest);
    CHECK(test_be16(rsp + 26) == 34u);
    CHECK(test_be16(rsp + 28) == TPM_ALG_SHA256);
    CHECK(memcmp(rsp + 30, nv_digest, 32u) == 0);

    /* Non-NV handle passed to NV_ReadPublic -> TPM_RC_HANDLE */
    test_put_be32(cmd + 10, 0x81000001u);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_HANDLE);

    /* 7. Shutdown(CLEAR) + Startup(CLEAR) clears sessions & transients, preserves persistent & NV */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_SHUTDOWN);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);

    /* Previously live session & EK transient are gone; persistent SRK 0x81000001 survives */
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_FLUSH_CONTEXT);
    test_put_be32(cmd + 10, hmac_sess);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_HANDLE_P1);

    test_put_be32(cmd + 6, TPM_CC_READ_PUBLIC);
    test_put_be32(cmd + 10, 0x81000001u);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u + 2u + srk_pub_sz + 36u + 36u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* Deterministic primary key re-creation produces identical SRK public & name */
    clen = build_create_primary_cmd(cmd, TPM_ST_NO_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_tmpl_len, 0u);
    rlen = test_tpm_submit(cmd, clen, rsp, sizeof(rsp));
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be16(rsp + 14) == srk_pub_sz);
    CHECK(memcmp(rsp + 16, srk_pub, srk_pub_sz) == 0);

    /* Evict persistent 0x81000001 */
    ep = 0;
    test_put_be16(cmd + ep, TPM_ST_NO_SESSIONS);
    ep += 2;
    test_put_be32(cmd + ep, 22u);
    ep += 4;
    test_put_be32(cmd + ep, TPM_CC_EVICT_CONTROL);
    ep += 4;
    test_put_be32(cmd + ep, TPM_RH_OWNER);
    ep += 4;
    test_put_be32(cmd + ep, 0x81000001u);
    ep += 4;
    test_put_be32(cmd + ep, 0x81000001u);
    ep += 4;
    CHECK(test_tpm_submit(cmd, ep, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_READ_PUBLIC);
    test_put_be32(cmd + 10, 0x81000001u);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_HANDLE);

    /* 8. Negative / truncated / overflow / trailing-byte / bad-tag fault injection */
    /* 8a. Non-empty PWAP HMAC on CreatePrimary -> TPM_RC_AUTH_FAIL */
    clen = build_create_primary_cmd(cmd, TPM_ST_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_tmpl_len, 4u);
    CHECK(test_tpm_submit(cmd, clen, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_AUTH_FAIL);

    /* 8b. Truncated CreatePrimary -> TPM_RC_COMMAND_SIZE */
    clen = build_create_primary_cmd(cmd, TPM_ST_NO_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_tmpl_len, 0u);
    test_put_be32(cmd + 2, clen - 3u);
    CHECK(test_tpm_submit(cmd, clen - 3u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_COMMAND_SIZE);

    /* 8c. Trailing garbage byte on CreatePrimary -> TPM_RC_COMMAND_SIZE */
    clen = build_create_primary_cmd(cmd, TPM_ST_NO_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_tmpl_len, 0u);
    cmd[clen] = 0xFFu;
    test_put_be32(cmd + 2, clen + 1u);
    CHECK(test_tpm_submit(cmd, clen + 1u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_COMMAND_SIZE);

    /* 8d. Overflowed inPublic length (0xFFFF) -> TPM_RC_SIZE */
    clen = build_create_primary_cmd(cmd, TPM_ST_NO_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_tmpl_len, 0u);
    test_put_be16(cmd + 20u, 0xFFFFu);
    CHECK(test_tpm_submit(cmd, clen, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SIZE);

    /* 8e. Invalid sessionType (0x77) -> TPM_RC_VALUE */
    slen = build_start_auth_session_cmd(cmd, 0x77u, TPM_ALG_NULL, TPM_ALG_SHA256, 32u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_VALUE);

    /* 8f. Too-short nonceCaller (4 bytes < 16) -> TPM_RC_SIZE */
    slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 4u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SIZE);

    /* 8g. Bad tag TPM_ST_SESSIONS on ReadPublic / NV_ReadPublic / FlushContext -> TPM_RC_BAD_TAG */
    test_put_be16(cmd + 0, TPM_ST_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_READ_PUBLIC);
    test_put_be32(cmd + 10, 0x81010001u);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_BAD_TAG);

    /* 8h. Verify data buffer tail is scrubbed to zero after error response (zero leakage) */
    for (u32 off = 10u; off < 64u; off++) {
        u64 b = 0xFFu;
        CHECK(hv_win_tpm_mmio_access(HV_WIN_TPM_CRB_BASE + HV_WIN_TPM_DATA_BUF_OFF + off, &b, false,
                                     0));
        CHECK(b == 0u);
    }
}

/* ============================================================================
 * Suite 19: Non-Destructive Soft S0ix xHCI Suspend / Resume & Exit-Guest Quiesce
 * ============================================================================ */

struct mock_xhci_hw {
    u32 usbcmd;
    u32 usbsts;
    u32 write_count;
    u32 hcrst_writes;
    u32 mask_log_len;
    struct {
        u32 aic_irq;
        bool masked;
    } mask_log[64];
};

static struct mock_xhci_hw g_xhci_soft_hw;

static u32 mock_xhci_read32(u64 addr)
{
    u64 off = addr & 0xFFFFULL;
    if (off == 0x00u)
        return 0x20u; /* CAPLENGTH = 0x20 */
    if (off == 0x20u)
        return g_xhci_soft_hw.usbcmd;
    if (off == 0x24u)
        return g_xhci_soft_hw.usbsts;
    return 0u;
}

static void mock_xhci_write32(u64 addr, u32 val)
{
    g_xhci_soft_hw.write_count++;
    u64 off = addr & 0xFFFFULL;
    if (off == 0x20u) {
        if (val & HV_WIN_XHCI_USBCMD_HCRST) {
            g_xhci_soft_hw.hcrst_writes++;
            g_xhci_soft_hw.usbcmd = 0u;
            g_xhci_soft_hw.usbsts = HV_WIN_XHCI_USBSTS_HCH;
        } else {
            g_xhci_soft_hw.usbcmd = val;
            if (!(val & HV_WIN_XHCI_USBCMD_RUN))
                g_xhci_soft_hw.usbsts |= HV_WIN_XHCI_USBSTS_HCH;
        }
    }
}

static void mock_xhci_aic_set_mask(u32 aic_irq, bool masked)
{
    if (g_xhci_soft_hw.mask_log_len < 64u) {
        g_xhci_soft_hw.mask_log[g_xhci_soft_hw.mask_log_len].aic_irq = aic_irq;
        g_xhci_soft_hw.mask_log[g_xhci_soft_hw.mask_log_len].masked = masked;
        g_xhci_soft_hw.mask_log_len++;
    }
}

static int mock_xhci_current_cpu(void)
{
    return 0;
}

static const struct hv_win_xhci_ops g_mock_xhci_ops = {
    .read32 = mock_xhci_read32,
    .write32 = mock_xhci_write32,
    .aic_set_mask = mock_xhci_aic_set_mask,
    .current_cpu = mock_xhci_current_cpu,
};

static void test_xhci_soft_s0ix_suspend_resume(void)
{
    setup_t6041_16c_hw(42);
    g_hw.current_cpu = 0;

    hv_win_pcie_set_ops(&g_mock_pcie_ops);
    mock_pcie_reset();
    hv_win_xhci_set_ops(&g_mock_xhci_ops);
    memset(&g_xhci_soft_hw, 0, sizeof(g_xhci_soft_hw));
    g_xhci_soft_hw.usbcmd = HV_WIN_XHCI_USBCMD_RUN | HV_WIN_XHCI_USBCMD_INTE;
    g_xhci_soft_hw.usbsts = 0u; /* Controller running with active USBXHCI.SYS rings */

    /* Hand off T8112 Port 1 (usb-drd1: AIC 1112..1115 -> SPI 704..707), skip Port 0 */
    const struct hv_win_xhci_profile *t8112 = hv_win_xhci_get_soc_profile(TEST_T8112);
    CHECK(t8112 != NULL);
    struct hv_win_xhci_status xst;
    CHECK(hv_win_xhci_handoff_profile(t8112, 1u, 36u, &xst) == 0);
    CHECK(xst.per_ctrl[0].skipped && xst.per_ctrl[1].handed_off);
    CHECK(xst.per_ctrl[1].guest_spi_base == 704u && xst.per_ctrl[1].guest_spi_count == 4u);

    /* Guest USBXHCI.SYS enables SPIs 704 and 706 (leaves 705 and 707 disabled) */
    u64 en_bits = (1ULL << (704u % 32u)) | (1ULL << (706u % 32u));
    CHECK(gicd_rw(GICD_ISENABLER0 + (704u / 32u) * 4u, &en_bits, true, 2));

    /* 1. Soft S0ix suspend: masks AIC 1112..1115 WITHOUT writing USBCMD.HCRST */
    g_xhci_soft_hw.mask_log_len = 0;
    g_xhci_soft_hw.write_count = 0;
    g_xhci_soft_hw.hcrst_writes = 0;
    hv_win_xhci_suspend_soft();
    CHECK(hv_win_xhci_is_soft_suspended());
    CHECK(g_xhci_soft_hw.write_count == 0u);  /* ZERO MMIO writes! */
    CHECK(g_xhci_soft_hw.hcrst_writes == 0u); /* HCRST NEVER written! */
    CHECK(g_xhci_soft_hw.usbcmd == (HV_WIN_XHCI_USBCMD_RUN | HV_WIN_XHCI_USBCMD_INTE));
    CHECK(g_xhci_soft_hw.mask_log_len == 4u);
    for (u32 k = 0; k < 4u; k++) {
        CHECK(g_xhci_soft_hw.mask_log[k].aic_irq == 1112u + k);
        CHECK(g_xhci_soft_hw.mask_log[k].masked == true);
    }

    /* 2. Double-suspend idempotency: no extra mask calls or MMIO writes */
    hv_win_xhci_suspend_soft();
    CHECK(hv_win_xhci_is_soft_suspended());
    CHECK(g_xhci_soft_hw.mask_log_len == 4u);
    CHECK(g_xhci_soft_hw.write_count == 0u);

    /* 3. Simulate SPI 706 (AIC 1114) currently in-flight in vGIC LR before wake */
    hv_win_vgic_deliver_aic_irq(0, 1114u);
    CHECK(hv_win_vgic_do_iar1(0) == 706u);
    CHECK(hv_win_vgic_irq_in_flight(0, 706u));

    /* 4. Soft S0ix resume: unmasks ONLY 1112 (SPI 704); keeps 1113/1115 masked & 1114 masked (in-flight) */
    g_xhci_soft_hw.mask_log_len = 0;
    hv_win_xhci_resume_soft();
    CHECK(!hv_win_xhci_is_soft_suspended());
    CHECK(g_xhci_soft_hw.write_count == 0u);  /* Still ZERO MMIO writes! */
    CHECK(g_xhci_soft_hw.hcrst_writes == 0u);
    CHECK(g_xhci_soft_hw.mask_log_len == 4u);
    CHECK(g_xhci_soft_hw.mask_log[0].aic_irq == 1112u && !g_xhci_soft_hw.mask_log[0].masked);
    CHECK(g_xhci_soft_hw.mask_log[1].aic_irq == 1113u && g_xhci_soft_hw.mask_log[1].masked);
    CHECK(g_xhci_soft_hw.mask_log[2].aic_irq == 1114u && g_xhci_soft_hw.mask_log[2].masked);
    CHECK(g_xhci_soft_hw.mask_log[3].aic_irq == 1115u && g_xhci_soft_hw.mask_log[3].masked);

    /* 5. Double-resume idempotency: second call is a clean no-op */
    hv_win_xhci_resume_soft();
    CHECK(!hv_win_xhci_is_soft_suspended());
    CHECK(g_xhci_soft_hw.mask_log_len == 4u);
    CHECK(g_xhci_soft_hw.write_count == 0u);

    /* EOI SPI 706 cleanly */
    hv_win_vgic_do_eoir1(0, 706u);

    /* 6. Exit-guest / reboot teardown (hv_win_xhci_quiesce) STILL halts and resets via HCRST */
    g_xhci_soft_hw.write_count = 0;
    g_xhci_soft_hw.hcrst_writes = 0;
    hv_win_xhci_quiesce();
    CHECK(g_xhci_soft_hw.hcrst_writes == 1u);
    CHECK(g_xhci_soft_hw.write_count >= 2u); /* Halt (RS=0) + HCRST */
    CHECK((g_xhci_soft_hw.usbsts & HV_WIN_XHCI_USBSTS_HCH) != 0);

    /* Second quiesce is a clean no-op */
    hv_win_xhci_quiesce();
    CHECK(g_xhci_soft_hw.hcrst_writes == 1u);

    hv_win_xhci_set_ops(NULL);
    hv_win_pcie_set_ops(NULL);
}

/* ============================================================================
 * Suite 20: Opt-In Stage-2 MMIO Flags, Port 0 Hard-Refusal & AGX0/CAM0 SPI Remap
 * ============================================================================ */

static void test_optin_mmio_flags_port0_guard_and_spi_remap(void)
{
    /* 1. Verify bit layout & zero overlap with default --flags 0xF */
    CHECK(HV_WIN_FLAG_POWER == 0x80ULL);
    CHECK(HV_WIN_FLAG_AUDIO == 0x100ULL);
    CHECK(HV_WIN_FLAG_CAMERA == 0x200ULL);
    CHECK(HV_WIN_FLAG_EXT_DP == 0x400ULL);
    CHECK((HV_WIN_FLAGS_OPTIN_MMIO & 0xFULL) == 0ULL);
    CHECK(HV_WIN_PLAT_AGX0_SPI == 714u);
    CHECK(HV_WIN_PLAT_CAM0_SPI == 715u);

    /* 2. 16 KiB MMIO boundary alignment (ALIGN_DOWN / ALIGN_UP) */
    u64 ab = 0, as = 0;
    CHECK(hv_win_align_mmio_16k(0x23E810000ULL, 0x14ULL, &ab, &as));
    CHECK(ab == 0x23E810000ULL && as == 0x4000ULL);
    CHECK(hv_win_align_mmio_16k(0x23B0400D4ULL, 0x18ULL, &ab, &as));
    CHECK(ab == 0x23B040000ULL && as == 0x4000ULL);
    CHECK(hv_win_align_mmio_16k(0x502280000ULL, 0x402CULL, &ab, &as));
    CHECK(ab == 0x502280000ULL && as == 0x8000ULL);
    CHECK(!hv_win_align_mmio_16k(0ULL, 0x4000ULL, &ab, &as));
    CHECK(!hv_win_align_mmio_16k(0x23E050000ULL, 0ULL, &ab, &as));
    CHECK(!hv_win_align_mmio_16k(0xFFFFFFFFFFFFF000ULL, 0x2000ULL, &ab, &as));

    /* 3. Port 0 (ATC0 tether) hard-refusal invariant for HV_WIN_FLAG_EXT_DP */
    CHECK(!hv_win_ext_dp_node_allowed(NULL));
    CHECK(!hv_win_ext_dp_node_allowed(""));
    CHECK(!hv_win_ext_dp_node_allowed("/arm-io/atc-phy0"));
    CHECK(!hv_win_ext_dp_node_allowed("/arm-io/atc0-dpxbar"));
    CHECK(!hv_win_ext_dp_node_allowed("/arm-io/usb-drd0"));
    CHECK(!hv_win_ext_dp_node_allowed("/arm-io/dart-usb0"));
    CHECK(hv_win_ext_dp_node_allowed("/arm-io/atc-phy1"));
    CHECK(hv_win_ext_dp_node_allowed("/arm-io/atc1-dpxbar"));
    CHECK(hv_win_ext_dp_node_allowed("/arm-io/dcpext"));
    CHECK(hv_win_ext_dp_node_allowed("/arm-io/dcpext0"));

    /* Address guard refuses Port 0 on T8112 and T6041 (including partial page overlap) */
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T8112, 0x382A90000ULL, 0x4000ULL));
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T8112, 0x382800000ULL, 0x4000ULL));
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T8112, 0x38304C000ULL, 0x4000ULL));
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T8112, 0x382280000ULL, 0x11800ULL));
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T8112, 0x381FFC000ULL, 0x8000ULL));
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T6041, 0x382A90000ULL, 0x4000ULL));
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T6041, 0x382800000ULL, 0x4000ULL));
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T6041, 0x38324C000ULL, 0x4000ULL));
    /* T6041 PMGR1 (0x502800000) must also be refused on T6041 */
    CHECK(!hv_win_ext_dp_addr_allowed(TEST_T6041, 0x502800000ULL, 0x4000ULL));

    /* Port 1 (ATC1) + DCPext ARE cleanly allowed on both T8112 and T6041 */
    CHECK(hv_win_ext_dp_addr_allowed(TEST_T8112, 0x502A90000ULL, 0x4000ULL));
    CHECK(hv_win_ext_dp_addr_allowed(TEST_T8112, 0x502800000ULL, 0x4000ULL));
    CHECK(hv_win_ext_dp_addr_allowed(TEST_T8112, 0x50304C000ULL, 0x4000ULL));
    CHECK(hv_win_ext_dp_addr_allowed(TEST_T8112, 0x271C00000ULL, 0x6C000ULL));
    CHECK(hv_win_ext_dp_addr_allowed(TEST_T6041, 0x38AA90000ULL, 0x4000ULL));
    CHECK(hv_win_ext_dp_addr_allowed(TEST_T6041, 0x38A800000ULL, 0x4000ULL));
    CHECK(hv_win_ext_dp_addr_allowed(TEST_T6041, 0x38B24C000ULL, 0x4000ULL));
    CHECK(hv_win_ext_dp_addr_allowed(TEST_T6041, 0x3A2E00000ULL, 0x88000ULL));

    /* 4. AGX0 (T8112 697 -> 714) & CAM0 (T6041 646 -> 715) SPI remap contract */
    CHECK(hv_win_agx_needs_spi_remap(TEST_T8112, 697u));
    CHECK(!hv_win_agx_needs_spi_remap(TEST_T6041, 1481u));
    CHECK(hv_win_cam_needs_spi_remap(TEST_T6041, 646u));
    CHECK(!hv_win_cam_needs_spi_remap(TEST_T8112, 269u));

    setup_t6041_16c_hw(42);
    g_hw.current_cpu = 0;

    /* Map full 192-vector PCIe MSI window [512..703], then AGX0 (697->714) & CAM0 (646->715) */
    u32 pcie_spi = 0;
    CHECK(hv_win_msi_map_range(2071u, HV_WIN_MSI_PCIE_SPI_COUNT, "apcie0", &pcie_spi) == 0);
    CHECK(pcie_spi == 512u);
    CHECK(hv_win_msi_map_platform_irq(697u, HV_WIN_PLAT_AGX0_SPI, "agx0") == 0);
    CHECK(hv_win_msi_map_platform_irq(697u, HV_WIN_PLAT_AGX0_SPI, "agx0") == 0); /* Idempotent */
    CHECK(hv_win_msi_map_platform_irq(646u, HV_WIN_PLAT_CAM0_SPI, "cam0") == 0);

    /* Exact forward & inverse bijection, ZERO collision with PCIe MSI [512..703] */
    CHECK(hv_win_msi_aic_to_guest(697u) == 714u);
    CHECK(hv_win_msi_guest_to_aic(714u) == 697u);
    CHECK(hv_win_msi_aic_to_guest(646u) == 715u);
    CHECK(hv_win_msi_guest_to_aic(715u) == 646u);
    /* PCIe MSI slots 697 and 646 still resolve to their PCIe AIC IRQs, NOT AGX0/CAM0! */
    CHECK(hv_win_msi_guest_to_aic(697u) == 2071u + (697u - 512u));
    CHECK(hv_win_msi_guest_to_aic(646u) == 2071u + (646u - 512u));

    /* End-to-end vGIC delivery for AGX0 (697 -> 714) and CAM0 (646 -> 715) */
    u64 agx_cam_en = (1ULL << (714u % 32u)) | (1ULL << (715u % 32u));
    g_hw.mask_log_len = 0;
    CHECK(gicd_rw(GICD_ISENABLER0 + (714u / 32u) * 4u, &agx_cam_en, true, 2));
    CHECK(g_hw.mask_log_len == 2u);
    CHECK(g_hw.mask_log[0].aic_irq == 697u && !g_hw.mask_log[0].masked);
    CHECK(g_hw.mask_log[1].aic_irq == 646u && !g_hw.mask_log[1].masked);

    hv_win_vgic_deliver_aic_irq(0, 697u);
    CHECK(hv_win_vgic_do_iar1(0) == 714u);
    hv_win_vgic_do_eoir1(0, 714u);

    hv_win_vgic_deliver_aic_irq(0, 646u);
    CHECK(hv_win_vgic_do_iar1(0) == 715u);
    hv_win_vgic_do_eoir1(0, 715u);

    /* 5. Dynamic hv_win_msi_map_range & hv_win_pcie NEVER double-claim SPIs 714/715 */
    hv_win_msi_reset();
    CHECK(hv_win_msi_map_platform_irq(697u, HV_WIN_PLAT_AGX0_SPI, "agx0") == 0);
    /* Raw guest SPI 697 must NOT alias remapped physical AIC 697 even when PCIe MSI is absent */
    CHECK(hv_win_msi_guest_to_aic(697u) == 0u);

    /* Dynamic range allocations filling past 704 must skip 714..716 and 718..722 */
    u32 dyn_base = 0;
    CHECK(hv_win_msi_map_range(2000u, 192u, "pcie", &dyn_base) == 0 && dyn_base == 512u);
    CHECK(hv_win_msi_map_range(2200u, 10u, "x", &dyn_base) == 0 && dyn_base == 704u);
    CHECK(hv_win_msi_map_range(2220u, 2u, "after-714-716-718-722", &dyn_base) == 0 &&
          dyn_base == 723u);
    CHECK(hv_win_msi_map_irq(2222u, "slot-717", &dyn_base) == 0 && dyn_base == 717u);
    CHECK(hv_win_msi_map_irq(2223u, "skip-718-722", &dyn_base) == 0 && dyn_base == 725u);

    /* T8132 256-vector PCIe handoff clamps cleanly to 192 ([512..703]) when 714/715 is registered */
    hv_win_msi_reset();
    CHECK(hv_win_msi_map_platform_irq(697u, HV_WIN_PLAT_AGX0_SPI, "agx0") == 0);
    CHECK(hv_win_msi_map_platform_irq(646u, HV_WIN_PLAT_CAM0_SPI, "cam0") == 0);
    hv_win_pcie_set_ops(&g_mock_pcie_ops);
    mock_pcie_reset();
    const struct hv_win_pcie_profile *t8132 = hv_win_pcie_get_soc_profile(TEST_T8132);
    const u64 t8132_port = 0x095000000ULL;
    struct hv_win_pcie_status pst;
    CHECK(hv_win_pcie_handoff_profile(t8132, &t8132_port, 1u, 42u, &pst) == 0);
    CHECK(pst.msi_registered && pst.msi_spi_base == 512u &&
          pst.msi_spi_count == HV_WIN_MSI_PCIE_SPI_COUNT);
    CHECK(hv_win_msi_aic_to_guest(697u) == 714u);
    CHECK(hv_win_msi_aic_to_guest(646u) == 715u);
    hv_win_pcie_set_ops(NULL);
}

/* ============================================================================
 * Test 21: AOP RTKit/EPIC v2 protocol, SRAM bootargs TLV, ALS/LAS & J413 PDM
 * ============================================================================ */

static void test_aop_rtkit_epic_and_bootargs(void)
{
    /* 1. Pure integer IEEE-754 float32 -> u32 lux decoder (no EL2 FPU) */
    CHECK(hv_win_aop_f32_to_u32(0x00000000u) == 0u);     /* +0.0f */
    CHECK(hv_win_aop_f32_to_u32(0x3F000000u) == 0u);     /* 0.5f */
    CHECK(hv_win_aop_f32_to_u32(0x3F800000u) == 1u);     /* 1.0f */
    CHECK(hv_win_aop_f32_to_u32(0x437A8000u) == 250u);   /* 250.5f */
    CHECK(hv_win_aop_f32_to_u32(0x47C35000u) == 100000u);/* 100000.0f */
    CHECK(hv_win_aop_f32_to_u32(0xC0A00000u) == 0u);     /* -5.0f -> 0 */
    CHECK(hv_win_aop_f32_to_u32(0x7FC00000u) == 0u);     /* NaN -> 0 */
    CHECK(hv_win_aop_f32_to_u32(0x7F800000u) == 0x00FFFFFFu); /* +Inf -> clamped */

    /* 2. Dynamic EPIC v2 ring block_size calculation (64B and 128B alignment) */
    u32 bs = 0;
    CHECK(hv_win_aop_calc_ring_block_size(0x8000u, 0x7E80u, &bs) && bs == 0x80u); /* 128B */
    CHECK(hv_win_aop_calc_ring_block_size(0x4000u, 0x3F40u, &bs) && bs == 0x40u); /* 64B */
    CHECK(!hv_win_aop_calc_ring_block_size(0x4000u, 0x4000u, &bs));
    CHECK(!hv_win_aop_calc_ring_block_size(0x4000u, 0x3F41u, &bs)); /* not divisible by 3 */
    CHECK(!hv_win_aop_calc_ring_block_size(0x100u, 0x0u, &bs));

    /* 3. AOP SRAM bootargs TLV patcher (T8112 patched, T8103 skipped, OOB rejected) */
    u8 sram[0x400];
    memset(sram, 0, sizeof(sram));
    /* Place 4 TLVs at offset 0x280: EC0p(8B), nCal(4B), alig(4B), AOPt(4B) */
    u32 tlv_off = 0x280u;
    u32 p = tlv_off;
    /* EC0p (0x45433070), len=8, initial=0x99 */
    u32 k0 = AOP_BOOTARG_EC0P, l0 = 8u;
    memcpy(sram + p, &k0, 4);
    memcpy(sram + p + 4, &l0, 4);
    sram[p + 8] = 0x99u;
    p += 16u;
    /* nCal (0x6E43616C), len=4, initial=1 */
    u32 k1 = AOP_BOOTARG_NCAL, l1 = 4u, v1 = 1u;
    memcpy(sram + p, &k1, 4);
    memcpy(sram + p + 4, &l1, 4);
    memcpy(sram + p + 8, &v1, 4);
    p += 12u;
    /* alig (0x616C6967), len=4, initial=64 */
    u32 k2 = AOP_BOOTARG_ALIG, l2 = 4u, v2 = 64u;
    memcpy(sram + p, &k2, 4);
    memcpy(sram + p + 4, &l2, 4);
    memcpy(sram + p + 8, &v2, 4);
    p += 12u;
    /* AOPt (0x414F5074), len=4, initial=3 */
    u32 k3 = AOP_BOOTARG_AOPT, l3 = 4u, v3 = 3u;
    memcpy(sram + p, &k3, 4);
    memcpy(sram + p + 4, &l3, 4);
    memcpy(sram + p + 8, &v3, 4);
    p += 12u;
    u32 tlv_sz = p - tlv_off;
    memcpy(sram + 0x22Cu, &tlv_off, 4);
    memcpy(sram + 0x230u, &tlv_sz, 4);

    /* T8103 (M1) must skip bootargs patching */
    CHECK(hv_win_aop_patch_bootargs_buf(sram, sizeof(sram), TEST_T8103) == 0);
    u32 check_v = 0;
    memcpy(&check_v, sram + tlv_off + 16u + 12u + 8u, 4);
    CHECK(check_v == 64u);

    /* T8112 (M2) patches all 4 keys */
    CHECK(hv_win_aop_patch_bootargs_buf(sram, sizeof(sram), TEST_T8112) == 4);
    u64 ec0p_out = 0;
    memcpy(&ec0p_out, sram + tlv_off + 8u, 8);
    CHECK(ec0p_out == 0x020000ULL);
    memcpy(&check_v, sram + tlv_off + 16u + 8u, 4);
    CHECK(check_v == 0u); /* nCal */
    memcpy(&check_v, sram + tlv_off + 16u + 12u + 8u, 4);
    CHECK(check_v == 128u); /* alig */
    memcpy(&check_v, sram + tlv_off + 16u + 12u + 12u + 8u, 4);
    CHECK(check_v == 0u); /* AOPt */

    /* OOB bootargs header rejected cleanly */
    u32 bad_sz = 0x9000u;
    memcpy(sram + 0x230u, &bad_sz, 4);
    CHECK(hv_win_aop_patch_bootargs_buf(sram, sizeof(sram), TEST_T8112) < 0);

    /* 4. ALS model detection & Redbird (0x28) / FireFish2 (0x1D) report parsing */
    const u8 redbird_reply[] = {0, 0, 0, 0, 'R', 'e', 'd', 'b', 'i', 'r', 'd', 0};
    const u8 firefish_reply[] = {0, 0, 0, 0, 'F', 'i', 'r', 'e', 'F', 'i', 's', 'h', '2', 0};
    CHECK(hv_win_aop_detect_als_lux_offset(redbird_reply, sizeof(redbird_reply), 0x1Du) == 0x28u);
    CHECK(hv_win_aop_detect_als_lux_offset(firefish_reply, sizeof(firefish_reply), 0x28u) == 0x1Du);

    u8 als_rep[0x40];
    memset(als_rep, 0, sizeof(als_rep));
    u32 lux_bits_rb = 0x43C80000u; /* 400.0f */
    u32 lux_bits_ff = 0x42F00000u; /* 120.0f */
    memcpy(als_rep + AOP_ALS_LUX_OFF_REDBIRD, &lux_bits_rb, 4);
    memcpy(als_rep + AOP_ALS_LUX_OFF_FIREFISH2, &lux_bits_ff, 4);
    u32 lux = 0;
    CHECK(hv_win_aop_parse_als_report(als_rep, sizeof(als_rep), AOP_ALS_LUX_OFF_REDBIRD, &lux) &&
          lux == 400u);
    CHECK(hv_win_aop_parse_als_report(als_rep, sizeof(als_rep), AOP_ALS_LUX_OFF_FIREFISH2, &lux) &&
          lux == 120u);
    CHECK(!hv_win_aop_parse_als_report(als_rep, 0x10u, AOP_ALS_LUX_OFF_REDBIRD, &lux));

    /* 4b. ALS fallback parser: alternate float32 probe, FireFish2 0xEC raw, Redbird non-0xEC raw */
    {
        u8 rep[0x40];
        bool used_raw = false;
        u32 off = AOP_ALS_LUX_OFF_REDBIRD;

        /* Alternate float32 auto-probe when configured offset reads 0.0f */
        memset(rep, 0, sizeof(rep));
        u32 bits_250 = 0x437A0000u; /* 250.0f at 0x24 */
        memcpy(rep + 0x24u, &bits_250, 4);
        CHECK(hv_win_aop_parse_als_report_fallback(rep, sizeof(rep), &off, &lux, &used_raw));
        CHECK(lux == 250u && off == 0x24u && !used_raw);

        /* FireFish2 uncalibrated 0.0f with 0xEC header & live raw clear channel at 0x19 */
        memset(rep, 0, sizeof(rep));
        rep[0] = 0xECu;
        u32 clear_raw = 800u; /* (800 + 7) / 8 = 100 lux */
        memcpy(rep + 0x19u, &clear_raw, 4);
        off = AOP_ALS_LUX_OFF_FIREFISH2;
        CHECK(hv_win_aop_parse_als_report_fallback(rep, sizeof(rep), &off, &lux, &used_raw));
        CHECK(lux == 100u && off == AOP_ALS_LUX_OFF_FIREFISH2 && used_raw);

        /* Redbird uncalibrated 0.0f with non-0xEC header & aligned raw channels at 0x10..0x27 */
        memset(rep, 0, sizeof(rep));
        rep[0] = 0x01u;
        u32 rb_ch2 = 1600u; /* (1600 + 7) / 8 = 200 lux */
        memcpy(rep + 0x18u, &rb_ch2, 4);
        off = AOP_ALS_LUX_OFF_REDBIRD;
        CHECK(hv_win_aop_parse_als_report_fallback(rep, sizeof(rep), &off, &lux, &used_raw));
        CHECK(lux == 200u && off == AOP_ALS_LUX_OFF_REDBIRD && used_raw);
    }

    /* 5. LAS hinge angle report parsing (0..180 deg -> 0..1800 ddeg) */
    u8 las_rep[4] = {0x01u, 115u, 0u, 0u};
    u32 ddeg = 0;
    CHECK(hv_win_aop_parse_las_report(las_rep, sizeof(las_rep), &ddeg) && ddeg == 1150u);
    las_rep[1] = 200u;
    CHECK(!hv_win_aop_parse_las_report(las_rep, sizeof(las_rep), &ddeg));

    /* 6. J413 PDMConfig (632B) & DecimatorConfig (496B) factory defaults */
    struct aop_pdm_config pdm;
    struct aop_decimator_config decm;
    hv_win_aop_fill_j413_pdm_defaults(&pdm, &decm);
    CHECK(sizeof(pdm) == 632u);
    CHECK(sizeof(decm) == 496u);
    CHECK(pdm.bytes_per_sample == 2u);
    CHECK(pdm.clock_source == AOP_FOURCC('p', 'l', 'l', ' '));
    CHECK(pdm.pdm_frequency == 2400000u && pdm.pdmc_frequency == 24000000u);
    CHECK(pdm.latency == 15u && pdm.ratio_r1 == 15u && pdm.ratio_r2 == 5u && pdm.ratio_r3 == 2u);
    CHECK(pdm.filter_lengths == 0x542C47u && pdm.coeff_bulk == 120u);
    CHECK(pdm.mic_turn_on_time_ms == 20u && pdm.mic_settle_time_ms == 50u);
    CHECK(pdm.coefficients[0] == 904 && pdm.coefficients[99] == 117165954);
    CHECK(pdm.coefficients[100] == 0 && decm.coefficients[99] == 117165954);
}

/* ============================================================================
 * Test 22: Unified Sensor/Control MMIO Page @ 0xF4008000 & GED0 Virtual SPI 716
 * ============================================================================ */

static u32 g_test_disp_pct = 100u;
static u32 g_test_kbd_lvl = 0u;
static u32 g_test_aop_polls = 0u;
static u64 g_test_smc_shmem = 0x000000023FE6E000ULL;

static u32 test_sp_set_disp(u32 pct)
{
    if (pct < 10u)
        pct = 10u;
    if (pct > 100u)
        pct = 100u;
    g_test_disp_pct = pct;
    return pct;
}
static u32 test_sp_get_disp(void) { return g_test_disp_pct; }
static u32 test_sp_set_kbd(u32 lvl)
{
    if (lvl > 255u)
        lvl = 255u;
    g_test_kbd_lvl = lvl;
    return lvl;
}
static u32 test_sp_get_kbd(void) { return g_test_kbd_lvl; }
static bool test_sp_kbd_ready(void) { return true; }
static bool test_sp_shadow_en(void) { return true; }
static void test_sp_aop_poll(void) { g_test_aop_polls++; }
static u64 test_sp_get_smc_shmem(void) { return g_test_smc_shmem; }
static void test_sp_pulse_ged0(void) { hv_win_vgic_pulse_virtual_spi(HV_WIN_PLAT_GED0_SPI); }

static void test_unified_sensor_page_and_ged0_spi716(void)
{
    /* 1. Critical collision bugfix invariant: 0xF4008000 strictly above TPM0 0xF4000000..0xF4007FFF */
    CHECK(HV_WIN_BL_MMIO_BASE == 0xF4008000ULL);
    u64 tpm_s2_end =
        HV_WIN_TPM_CRB_BASE + ((HV_WIN_TPM_CRB_SIZE + 0x3FFFULL) & ~0x3FFFULL);
    CHECK(tpm_s2_end == 0x0F4008000ULL);
    CHECK(HV_WIN_BL_MMIO_BASE >= tpm_s2_end);

    /* 2. GED0 virtual SPI 716 has NO physical AIC mapping & ADMAC-AOP IRQ 359 passes 1:1 */
    setup_t8112_8c_hw();
    g_hw.current_cpu = 0;
    CHECK(HV_WIN_PLAT_GED0_SPI == 716u);
    CHECK(hv_win_msi_guest_to_aic(716u) == 0u);
    CHECK(hv_win_msi_aic_to_guest(716u) == 0u);
    CHECK(hv_win_msi_aic_to_guest(359u) == 359u);
    CHECK(hv_win_msi_guest_to_aic(359u) == 359u);

    /* Enable GICD + SPI 716 in vGIC; confirm ZERO physical AIC unmask happens for virtual SPI 716 */
    u64 ctlr = GICD_CTLR_ENABLE_GRP1 | GICD_CTLR_ARE | GICD_CTLR_DS;
    CHECK(gicd_rw(GICD_CTLR, &ctlr, true, 2));
    hv_win_vgic_write_igrpen1(0, 1u);
    hv_win_vgic_write_pmr(0, 0xFFu);
    u64 en716 = (1ULL << (716u % 32u));
    g_hw.mask_log_len = 0;
    CHECK(gicd_rw(GICD_ISENABLER0 + (716u / 32u) * 4u, &en716, true, 2));
    CHECK(g_hw.mask_log_len == 0u);

    /* 3. Exercise every register in Unified Sensor/Control Page @ 0xF4008000 */
    g_test_disp_pct = 100u;
    g_test_kbd_lvl = 0u;
    g_test_aop_polls = 0u;
    hv_win_aop_host_reset();

    u64 test_flags = 0x12345678000001BFULL;
    struct hv_win_sensor_page_state sp;
    hv_win_sensor_page_init(&sp, test_flags);

    static const struct hv_win_sensor_page_ops sp_ops = {
        .set_display = test_sp_set_disp,
        .get_display = test_sp_get_disp,
        .set_kbd = test_sp_set_kbd,
        .get_kbd = test_sp_get_kbd,
        .kbd_ready = test_sp_kbd_ready,
        .shadow_enabled = test_sp_shadow_en,
        .aop_poll = test_sp_aop_poll,
        .aop_get_als_lux = hv_win_aop_get_als_lux,
        .aop_get_hinge_ddeg = hv_win_aop_get_hinge_angle_ddeg,
        .aop_mic_set_enabled = hv_win_aop_mic_set_enabled,
        .aop_is_mic_ready = hv_win_aop_is_mic_ready,
        .aop_is_mic_active = hv_win_aop_is_mic_active,
        .aop_get_status = hv_win_aop_get_status,
        .get_smc_shmem = test_sp_get_smc_shmem,
        .pulse_ged0_spi = test_sp_pulse_ged0,
    };

    u64 v = 0;
    /* Display brightness & kbd backlight */
    v = 75u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x00u, &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x00u, &v, false) && v == 75u);
    v = 180u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x04u, &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x04u, &v, false) && v == 180u);

    /* ALS falls back to SMC cached value when AOP ALS absent, then prefers live AOP ALS */
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x08u, &v, false) &&
          v == 0xFFFFFFFFu && g_test_aop_polls == 1u);
    v = 333u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x08u, &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x08u, &v, false) && v == 333u);

    hv_win_aop_host_set_state(true, true, false, true, 512u, true, 1080u);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x08u, &v, false) && v == 512u);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x14u, &v, false) && v == 1080u);

    /* LID_CLOSED change sets EVENT_STATUS bit0 and pulses virtual GED0 SPI 716! */
    v = 1u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x10u, &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x10u, &v, false) && v == 1u);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x28u, &v, false) &&
          (v & HV_WIN_BL_EVT_LID_CHANGED) != 0u);
    CHECK(hv_win_vgic_do_iar1(0) == HV_WIN_PLAT_GED0_SPI);
    g_hw.mask_log_len = 0;
    hv_win_vgic_do_eoir1(0, HV_WIN_PLAT_GED0_SPI);
    CHECK(g_hw.mask_log_len == 0u); /* EOI on virtual SPI 716 never touches physical AIC */

    /* W1C clears bit0 */
    v = HV_WIN_BL_EVT_LID_CHANGED;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x28u, &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x28u, &v, false) && v == 0u);

    /* Telemetry temps + AC_ONLINE + thermal trip */
    v = 3150u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x18u, &v, true));
    v = 3200u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x1Cu, &v, true));
    v = 3010u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x20u, &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x18u, &v, false) && v == 3150u);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x1Cu, &v, false) && v == 3200u);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x20u, &v, false) && v == 3010u);

    /* AC_ONLINE initial write seeds, second toggle triggers AC_CHANGED + SPI 716 */
    v = 1u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x24u, &v, true));
    v = 0u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x24u, &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x28u, &v, false) &&
          (v & HV_WIN_BL_EVT_AC_CHANGED) != 0u);
    CHECK(hv_win_vgic_do_iar1(0) == HV_WIN_PLAT_GED0_SPI);
    hv_win_vgic_do_eoir1(0, HV_WIN_PLAT_GED0_SPI);

    /* AOP_MIC_CTRL (+0x30) & AOP_STATUS (+0x34) */
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x30u, &v, false) &&
          v == 0x2u); /* ready=1, req=0, active=0 */
    v = 1u;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x30u, &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x30u, &v, false) &&
          v == 0x7u); /* req=1 | ready=1 | active=1 */
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x34u, &v, false) &&
          (v & HV_WIN_AOP_STATUS_MIC_ACTIVE) != 0u);

    /* MAGIC_CAPS (+0x0C) reflects all 8 live capability bits */
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x0Cu, &v, false) &&
          v == (HV_WIN_BL_MAGIC_PREFIX | 0xFFu));

    /* SMC_SHMEM_LO (+0x38) & SMC_SHMEM_HI (+0x3C) — read-only live SMC SRAM PA */
    CHECK(HV_WIN_BL_OFF_SMC_SHMEM_LO == 0x38u);
    CHECK(HV_WIN_BL_OFF_SMC_SHMEM_HI == 0x3Cu);
    g_test_smc_shmem = 0x000000023FE6E000ULL;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_OFF_SMC_SHMEM_LO,
                                    &v, false) &&
          v == 0x3FE6E000u);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_OFF_SMC_SHMEM_HI,
                                    &v, false) &&
          v == 0x00000002u);
    /* Verify strictly read-only: guest writes to +0x38/+0x3C are ignored */
    v = 0xDEADBEEFu;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_OFF_SMC_SHMEM_LO,
                                    &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_OFF_SMC_SHMEM_HI,
                                    &v, true));
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_OFF_SMC_SHMEM_LO,
                                    &v, false) &&
          v == 0x3FE6E000u);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_OFF_SMC_SHMEM_HI,
                                    &v, false) &&
          v == 0x00000002u);
    /* NULL ops safely returns 0 */
    CHECK(hv_win_sensor_page_access(&sp, NULL, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_OFF_SMC_SHMEM_LO,
                                    &v, false) &&
          v == 0u);
    CHECK(hv_win_sensor_page_access(&sp, NULL, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_OFF_SMC_SHMEM_HI,
                                    &v, false) &&
          v == 0u);

    /* HV_WIN_FLAGS_LO (+0x40) & HV_WIN_FLAGS_HI (+0x44) */
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x40u, &v, false) &&
          v == 0x000001BFu);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + 0x44u, &v, false) &&
          v == 0x12345678u);
}

/* ============================================================================
 * Test 23: Standalone ASIBOOT0 Manifest ABI & Win Flags Derivation
 * ============================================================================ */

static void test_asiboot0_manifest_abi_and_flags(void)
{
    CHECK(sizeof(struct asiboot0_manifest) == 160u);
    CHECK(offsetof(struct asiboot0_manifest, header_crc32) == 80u);

    /* Default pack_boot_bin.py flags (0x1701: DISP_PHYS | VMID1 | PCIE | XHCI | XZ) */
    u32 def_flags = ASIBOOT0_FLAG_DISPLAY_PHYSICAL | ASIBOOT0_FLAG_VMID1_ISOLATION |
                    ASIBOOT0_FLAG_PCIE_HANDOFF | ASIBOOT0_FLAG_XHCI_HANDOFF |
                    ASIBOOT0_FLAG_XZ_PAYLOAD;
    u64 wf = hv_win_asiboot0_derive_flags(def_flags);
    CHECK((wf & HV_WIN_FLAG_PCIE) != 0ULL);
    CHECK((wf & HV_WIN_FLAG_XHCI) != 0ULL);
    CHECK((wf & HV_WIN_FLAG_ANS) != 0ULL);
    CHECK((wf & HV_WIN_FLAG_MTP) != 0ULL);
    CHECK((wf & HV_WIN_FLAG_TPM) != 0ULL);
    CHECK((wf & HV_WIN_FLAG_POWER) != 0ULL);
    CHECK((wf & HV_WIN_FLAG_AUDIO) != 0ULL);

    /* Without PCIe/xHCI handoff flags, those bits stay off */
    u64 wf_min = hv_win_asiboot0_derive_flags(ASIBOOT0_FLAG_DISPLAY_PHYSICAL | ASIBOOT0_FLAG_XZ_PAYLOAD);
    CHECK((wf_min & HV_WIN_FLAG_PCIE) == 0ULL);
    CHECK((wf_min & HV_WIN_FLAG_XHCI) == 0ULL);
    CHECK((wf_min & HV_WIN_FLAG_ANS) != 0ULL);

    /* Upper 16-bit explicit hv_win_init flags override */
    u64 wf_custom = hv_win_asiboot0_derive_flags((0x03FFu << 16) | def_flags);
    CHECK(wf_custom == 0x03FFULL);
}

/* ============================================================================
 * Test 24: EL2 VUART/VLink + fTPM Auth Persistence + SENR FB/SCAP Interlock
 * ============================================================================ */

static u8 g_t24_rx_buf[256];
static size_t g_t24_rx_len;
static size_t g_t24_rx_pos;
static u8 g_t24_tx_buf[256];
static size_t g_t24_tx_len;
static u32 g_t24_spi_pulses;
static bool g_t24_can_write_flag;

static s64 t24_can_read(void) { return (s64)(g_t24_rx_len - g_t24_rx_pos); }
static bool t24_can_write(void) { return g_t24_can_write_flag; }
static s64 t24_read(void *buf, size_t len)
{
    size_t avail = g_t24_rx_len - g_t24_rx_pos;
    if (len > avail)
        len = avail;
    memcpy(buf, g_t24_rx_buf + g_t24_rx_pos, len);
    g_t24_rx_pos += len;
    return (s64)len;
}
static s64 t24_write(const void *buf, size_t len)
{
    if (g_t24_tx_len + len > sizeof(g_t24_tx_buf))
        len = sizeof(g_t24_tx_buf) - g_t24_tx_len;
    memcpy(g_t24_tx_buf + g_t24_tx_len, buf, len);
    g_t24_tx_len += len;
    return (s64)len;
}
static u64 t24_translate(u64 gva, bool write)
{
    (void)write;
    return gva;
}
static void t24_pulse_spi(u32 spi)
{
    if (spi == HV_WIN_PLAT_VUART0_SPI)
        g_t24_spi_pulses++;
}
static void t24_get_fb(u64 *pa, u32 *w, u32 *h, u32 *stride)
{
    if (pa)
        *pa = 0xBDC000000ULL;
    if (w)
        *w = 2560u;
    if (h)
        *h = 1664u;
    if (stride)
        *stride = 10240u;
}
static bool t24_vuart_attached_true(void) { return true; }

static void test_vuart_vlink_ftpm_auth_and_sensor_fb_caps(void)
{
    /* 1. PL011 MMIO IDs + TX/RX + SPI 717 + VLink HVC arbitration */
    g_t24_rx_len = 4;
    g_t24_rx_pos = 0;
    memcpy(g_t24_rx_buf, "TEST", 4);
    g_t24_tx_len = 0;
    g_t24_spi_pulses = 0;
    g_t24_can_write_flag = false; /* Simulate DTR=0 during early UEFI boot */

    struct hv_win_vuart_host_ops vops = {
        .usb_attached = true,
        .can_read = t24_can_read,
        .can_write = t24_can_write,
        .read = t24_read,
        .write = t24_write,
        .translate = t24_translate,
        .pulse_spi = t24_pulse_spi,
    };
    hv_win_vuart_set_host_ops(&vops);
    hv_win_vuart_init();
    CHECK(hv_win_vuart_is_attached() == true);
    CHECK(hv_win_vuart_is_ready() == false); /* DTR=0 */
    g_t24_can_write_flag = true;
    CHECK(hv_win_vuart_is_ready() == true);  /* DTR=1 */

    u64 val = 0;
    CHECK(hv_win_vuart_mmio_hook(NULL, HV_WIN_VUART_MMIO_BASE + PL011_PERIPHID0, &val, false, 4) &&
          val == 0x11ULL);
    CHECK(hv_win_vuart_mmio_hook(NULL, HV_WIN_VUART_MMIO_BASE + PL011_PCELLID3, &val, false, 4) &&
          val == 0xB1ULL);

    /* Enable RX IRQ and poll -> pulses SPI 717 */
    val = PL011_INT_RX;
    CHECK(hv_win_vuart_mmio_hook(NULL, HV_WIN_VUART_MMIO_BASE + PL011_UARTIMSC, &val, true, 4));
    CHECK(g_t24_spi_pulses >= 1u);

    /* Bulk VLink write & read claim channel cleanly */
    u8 tx_msg[8] = {'V', 'L', 'N', 'K', 1, 2, 3, 4};
    u64 x0 = WEL2_VLINK_WRITE, x1 = (u64)(uintptr_t)tx_msg, x2 = sizeof(tx_msg);
    CHECK(hv_win_vuart_dispatch_hvc(&x0, &x1, &x2) && x0 == sizeof(tx_msg));
    CHECK(g_t24_tx_len == sizeof(tx_msg) && memcmp(g_t24_tx_buf, tx_msg, sizeof(tx_msg)) == 0);

    u8 rx_out[16] = {0};
    x0 = WEL2_VLINK_READ;
    x1 = (u64)(uintptr_t)rx_out;
    x2 = sizeof(rx_out);
    CHECK(hv_win_vuart_dispatch_hvc(&x0, &x1, &x2) && x0 == 4ULL);
    CHECK(memcmp(rx_out, "TEST", 4) == 0);

    /* 2. SENR page FB geometry (+0x48..+0x58) + SCAP BIT(8)/BIT(9) mutual exclusion */
    struct hv_win_sensor_page_state sp;
    struct hv_win_sensor_page_ops sp_ops;
    memset(&sp_ops, 0, sizeof(sp_ops));
    sp_ops.vuart_attached = t24_vuart_attached_true;
    sp_ops.get_fb_info = t24_get_fb;

    hv_win_standalone = false;
    hv_win_sensor_page_init(&sp, HV_WIN_FLAG_XHCI | HV_WIN_FLAG_AGX);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_REG_MAGIC_CAPS,
                                    &val, false));
    CHECK((val & HV_WIN_BL_CAP_VUART_PL011) != 0ULL);
    CHECK((val & HV_WIN_BL_CAP_STANDALONE_XHC0) == 0ULL);

    hv_win_standalone = true;
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_REG_MAGIC_CAPS,
                                    &val, false));
    CHECK((val & HV_WIN_BL_CAP_VUART_PL011) == 0ULL);
    CHECK((val & HV_WIN_BL_CAP_STANDALONE_XHC0) != 0ULL);
    hv_win_standalone = false;

    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_REG_FB_PA_LO,
                                    &val, false) &&
          val == 0xDC000000ULL);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_REG_FB_PA_HI,
                                    &val, false) &&
          val == 0x0000000BULL);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_REG_FB_WIDTH,
                                    &val, false) &&
          val == 2560ULL);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_REG_FB_HEIGHT,
                                    &val, false) &&
          val == 1664ULL);
    CHECK(hv_win_sensor_page_access(&sp, &sp_ops, HV_WIN_BL_MMIO_BASE + HV_WIN_BL_REG_FB_STRIDE,
                                    &val, false) &&
          val == 10240ULL);

    /* 3. fTPM 2.0 HierarchyChangeAuth persistence (fixes Windows Event ID 15 / rc=0x98e) */
    hv_win_tpm_reset();
    u8 cmd[128], rsp[128];
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u && test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* Set Owner auth = "secret\0\0" (trailing zeros stripped per TPM2 spec) */
    const u8 new_auth[8] = {'s', 'e', 'c', 'r', 'e', 't', 0, 0};
    u32 p = 0;
    test_put_be16(cmd + p, TPM_ST_SESSIONS); p += 2;
    p += 4;
    test_put_be32(cmd + p, TPM_CC_HIERARCHY_CHANGE_AUTH); p += 4;
    test_put_be32(cmd + p, TPM_RH_OWNER); p += 4;
    test_put_be32(cmd + p, 9u); p += 4;
    test_put_be32(cmd + p, TPM_RS_PW); p += 4;
    test_put_be16(cmd + p, 0u); p += 2;
    cmd[p++] = 0u;
    test_put_be16(cmd + p, 0u); p += 2;
    test_put_be16(cmd + p, (u16)sizeof(new_auth)); p += 2;
    memcpy(cmd + p, new_auth, sizeof(new_auth)); p += (u32)sizeof(new_auth);
    test_put_be32(cmd + 2, p);
    CHECK(test_tpm_submit(cmd, p, rsp, sizeof(rsp)) >= 10u && test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* Wrong auth (empty) must fail with TPM_RC_AUTH_FAIL (0x98e); stripped "secret" succeeds! */
    u8 ecc_tmpl[64];
    u32 ecc_len = build_ecc_p256_template(ecc_tmpl);
    u32 cp_len = build_create_primary_cmd(cmd, TPM_ST_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_len, 0u);
    CHECK(test_tpm_submit(cmd, cp_len, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == 0x98Eu); /* TPM_RC_AUTH_FAIL */
}

/* Independent NIST P-256 curve validator (bitwise mod-p arithmetic, independent of Solinas):
 * checks 0 < x < p, 0 < y < p, and y^2 == x^3 - 3x + b (mod p). */
static void test_p256_be_to_le(u32 out[8], const u8 in[32])
{
    for (unsigned int i = 0; i < 8u; i++)
        out[7u - i] = test_be32(in + i * 4u);
}

static int test_p256_cmp(const u32 a[8], const u32 b[8])
{
    for (int i = 7; i >= 0; i--) {
        if (a[i] != b[i])
            return (a[i] > b[i]) ? 1 : -1;
    }
    return 0;
}

static bool test_p256_is_zero(const u32 a[8])
{
    u32 acc = 0u;
    for (unsigned int i = 0; i < 8u; i++)
        acc |= a[i];
    return acc == 0u;
}

static void test_p256_add_mod(u32 out[8], const u32 a[8], const u32 b[8], const u32 p[8])
{
    u64 c = 0ULL;
    for (unsigned int i = 0; i < 8u; i++) {
        u64 s = (u64)a[i] + (u64)b[i] + c;
        out[i] = (u32)s;
        c = s >> 32;
    }
    if (c || test_p256_cmp(out, p) >= 0) {
        u64 bw = 0ULL;
        for (unsigned int i = 0; i < 8u; i++) {
            u64 ai = (u64)out[i];
            u64 bi = (u64)p[i] + bw;
            out[i] = (u32)(ai - bi);
            bw = (ai < bi) ? 1ULL : 0ULL;
        }
    }
}

static void test_p256_sub_mod(u32 out[8], const u32 a[8], const u32 b[8], const u32 p[8])
{
    u64 bw = 0ULL;
    for (unsigned int i = 0; i < 8u; i++) {
        u64 ai = (u64)a[i];
        u64 bi = (u64)b[i] + bw;
        out[i] = (u32)(ai - bi);
        bw = (ai < bi) ? 1ULL : 0ULL;
    }
    if (bw) {
        u64 c = 0ULL;
        for (unsigned int i = 0; i < 8u; i++) {
            u64 s = (u64)out[i] + (u64)p[i] + c;
            out[i] = (u32)s;
            c = s >> 32;
        }
    }
}

static void test_p256_mul_mod(u32 out[8], const u32 a[8], const u32 b[8], const u32 p[8])
{
    u32 acc[8] = {0};
    u32 addend[8];
    memcpy(addend, a, sizeof(addend));
    for (unsigned int i = 0; i < 256u; i++) {
        if ((b[i >> 5] >> (i & 31u)) & 1u)
            test_p256_add_mod(acc, acc, addend, p);
        test_p256_add_mod(addend, addend, addend, p);
    }
    memcpy(out, acc, sizeof(acc));
}

static bool test_p256_point_on_curve(const u8 x_be[32], const u8 y_be[32])
{
    static const u32 p[8] = {
        0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u,
        0x00000000u, 0x00000000u, 0x00000001u, 0xFFFFFFFFu,
    };
    static const u32 b[8] = {
        0x27D2604Bu, 0x3BCE3C3Eu, 0xCC53B0F6u, 0x651D06B0u,
        0x769886BCu, 0xB3EBBD55u, 0xAA3A93E7u, 0x5AC635D8u,
    };
    u32 x[8], y[8];
    test_p256_be_to_le(x, x_be);
    test_p256_be_to_le(y, y_be);
    if (test_p256_is_zero(x) || test_p256_cmp(x, p) >= 0)
        return false;
    if (test_p256_is_zero(y) || test_p256_cmp(y, p) >= 0)
        return false;

    u32 y2[8], x2[8], x3[8], x3_m3x[8], rhs[8], three_x[8];
    test_p256_mul_mod(y2, y, y, p);
    test_p256_mul_mod(x2, x, x, p);
    test_p256_mul_mod(x3, x2, x, p);
    test_p256_add_mod(three_x, x, x, p);
    test_p256_add_mod(three_x, three_x, x, p);
    test_p256_sub_mod(x3_m3x, x3, three_x, p);
    test_p256_add_mod(rhs, x3_m3x, b, p);
    return memcmp(y2, rhs, sizeof(y2)) == 0;
}

static void test_tpm2_windows_provisioning_spec_compliance(void)
{
    g_tpm_mock_ticks = 24000000ULL * 30ULL;
    hv_win_tpm_set_host_clock(test_tpm_clock_ticks, 24000000ULL);
    hv_win_tpm_reset();

    u8 cmd[640];
    u8 rsp[1024];

    /* Startup(CLEAR) */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* 1. Format-1 TPM_RC_HANDLE codes (TPM 2.0 Part 2 §6.6.3 — fixes Windows Get-Tpm 0x80284001) */
    CHECK(TPM_RC_HANDLE == 0x0000018Bu);
    CHECK(TPM_RC_HANDLE_2 == 0x0000028Bu);
    CHECK(TPM_RC_HANDLE_P1 == 0x000001CBu);
    CHECK(TPM_RC_HANDLE_S1 == 0x0000098Bu);

    /* ReadPublic on missing SRK 0x81000001 -> 0x18B (TPM_RC_HANDLE | TPM_RC_1) */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_READ_PUBLIC);
    test_put_be32(cmd + 10, 0x81000001u);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == 0x0000018Bu);

    /* NV_ReadPublic on missing EK cert 0x01C00002 -> 0x18B */
    test_put_be32(cmd + 6, TPM_CC_NV_READ_PUBLIC);
    test_put_be32(cmd + 10, TPM_NV_INDEX_EK_CERT_RSA2048);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == 0x0000018Bu);

    /* FlushContext on nonexistent handle -> 0x1CB (TPM_RC_HANDLE | TPM_RC_P | TPM_RC_1) */
    test_put_be32(cmd + 6, TPM_CC_FLUSH_CONTEXT);
    test_put_be32(cmd + 10, 0x80000000u);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == 0x000001CBu);

    /* EvictControl on nonexistent objectHandle -> 0x28B (handle #2), bad persistent -> 0x1CB (param #1) */
    u32 ep = 0;
    test_put_be16(cmd + ep, TPM_ST_NO_SESSIONS); ep += 2;
    test_put_be32(cmd + ep, 22u); ep += 4;
    test_put_be32(cmd + ep, TPM_CC_EVICT_CONTROL); ep += 4;
    test_put_be32(cmd + ep, TPM_RH_OWNER); ep += 4;
    test_put_be32(cmd + ep, 0x80000002u); ep += 4; /* nonexistent transient objectHandle */
    test_put_be32(cmd + ep, 0x81000001u); ep += 4;
    CHECK(test_tpm_submit(cmd, ep, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == 0x0000028Bu);

    test_put_be32(cmd + 18, 0x81800001u); /* platform range with owner auth -> param #1 */
    CHECK(test_tpm_submit(cmd, ep, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == 0x000001CBu);

    /* StartAuthSession with invalid bind handle -> 0x28B (handle #2) */
    u32 slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 16u);
    test_put_be32(cmd + 14u, 0x80000003u); /* nonexistent bind */
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == 0x0000028Bu);

    /* 2. TPM2_CreatePrimary (ECC P-256 SRK): verify pcrDigest == SHA-256(""), continueSession == 1,
     *    and genuine NIST P-256 curve point y^2 == x^3 - 3x + b (mod p)! */
    static const u8 k_sha256_empty[32] = {
        0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
        0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
        0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
        0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55,
    };
    u8 ecc_tmpl[64];
    u32 ecc_tmpl_len = build_ecc_p256_template(ecc_tmpl);
    u32 clen = build_create_primary_cmd(cmd, TPM_ST_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_tmpl_len, 0u);
    u32 rlen = test_tpm_submit(cmd, clen, rsp, sizeof(rsp));
    CHECK(rlen > 100u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 srk_h = test_be32(rsp + 10);
    u32 param_sz = test_be32(rsp + 14);
    CHECK(rlen == 18u + param_sz + 5u);
    /* PWAP response MUST set TPMA_SESSION.continueSession = 0x01 */
    CHECK(test_be16(rsp + 18u + param_sz) == 0u);
    CHECK(rsp[18u + param_sz + 2u] == 0x01u);
    CHECK(test_be16(rsp + 18u + param_sz + 3u) == 0u);

    /* Verify ECC P-256 point (x, y) in outPublic lies on NIST P-256 */
    u16 pub_sz = test_be16(rsp + 18u);
    CHECK(pub_sz == ecc_tmpl_len + 64u);
    u32 xy_off = 20u + (ecc_tmpl_len - 4u);
    CHECK(test_be16(rsp + xy_off) == 32u);
    CHECK(test_be16(rsp + xy_off + 34u) == 32u);
    u8 srk_x[32], srk_y[32];
    memcpy(srk_x, rsp + xy_off + 2u, 32u);
    memcpy(srk_y, rsp + xy_off + 36u, 32u);
    CHECK(test_p256_point_on_curve(srk_x, srk_y));

    /* Verify TPMS_CREATION_DATA.pcrDigest == SHA-256("") when creationPCR.count == 0 */
    u32 cdata_off = 20u + pub_sz;
    u16 cdata_sz = test_be16(rsp + cdata_off);
    CHECK(cdata_sz == 55u);
    CHECK(test_be32(rsp + cdata_off + 2u) == 0u); /* pcrSelect.count == 0 */
    CHECK(test_be16(rsp + cdata_off + 6u) == 32u);
    CHECK(memcmp(rsp + cdata_off + 8u, k_sha256_empty, 32u) == 0);

    /* Second ECC key under TPM_RH_ENDORSEMENT also lies on NIST P-256 and is distinct */
    clen = build_create_primary_cmd(cmd, TPM_ST_NO_SESSIONS, TPM_RH_ENDORSEMENT, ecc_tmpl, ecc_tmpl_len, 0u);
    rlen = test_tpm_submit(cmd, clen, rsp, sizeof(rsp));
    CHECK(rlen > 100u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 ek_ecc_h = test_be32(rsp + 10);
    u32 xy_off2 = 16u + (ecc_tmpl_len - 4u);
    CHECK(test_p256_point_on_curve(rsp + xy_off2 + 2u, rsp + xy_off2 + 36u));
    CHECK(memcmp(rsp + xy_off2 + 2u, srk_x, 32u) != 0);

    /* Flush ECC EK before creating NULL-hierarchy primary */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_FLUSH_CONTEXT);
    test_put_be32(cmd + 10, ek_ecc_h);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u && test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* 3. TPM2_CreatePrimary under TPM_RH_NULL: creationTicket.digest.size == 0, EvictControl -> TPM_RC_VALUE */
    clen = build_create_primary_cmd(cmd, TPM_ST_NO_SESSIONS, TPM_RH_NULL, ecc_tmpl, ecc_tmpl_len, 0u);
    rlen = test_tpm_submit(cmd, clen, rsp, sizeof(rsp));
    CHECK(rlen > 100u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 null_h = test_be32(rsp + 10);
    u32 np = 14u;
    np += 2u + test_be16(rsp + np); /* outPublic */
    np += 2u + test_be16(rsp + np); /* creationData */
    np += 2u + test_be16(rsp + np); /* creationHash */
    CHECK(test_be16(rsp + np) == TPM_ST_CREATION);
    CHECK(test_be32(rsp + np + 2u) == TPM_RH_NULL);
    CHECK(test_be16(rsp + np + 6u) == 0u); /* NULL ticket has empty digest */

    ep = 0;
    test_put_be16(cmd + ep, TPM_ST_NO_SESSIONS); ep += 2;
    test_put_be32(cmd + ep, 22u); ep += 4;
    test_put_be32(cmd + ep, TPM_CC_EVICT_CONTROL); ep += 4;
    test_put_be32(cmd + ep, TPM_RH_OWNER); ep += 4;
    test_put_be32(cmd + ep, null_h); ep += 4;
    test_put_be32(cmd + ep, 0x81000002u); ep += 4;
    CHECK(test_tpm_submit(cmd, ep, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == TPM_RC_VALUE);

    /* Flush NULL handle and SRK handle */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_FLUSH_CONTEXT);
    test_put_be32(cmd + 10, null_h);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    test_put_be32(cmd + 10, srk_h);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u && test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* 4. Non-empty creationPCR (PCR 0): extend PCR 0, verify pcrSelect & pcrDigest == SHA-256(PCR0) */
    u8 ext_digest[32];
    memset(ext_digest, 0xA5, sizeof(ext_digest));
    u32 xp = 0;
    test_put_be16(cmd + xp, TPM_ST_SESSIONS); xp += 2;
    xp += 4;
    test_put_be32(cmd + xp, TPM_CC_PCR_EXTEND); xp += 4;
    test_put_be32(cmd + xp, 0u); xp += 4; /* PCR 0 */
    test_put_be32(cmd + xp, 9u); xp += 4;
    test_put_be32(cmd + xp, TPM_RS_PW); xp += 4;
    test_put_be16(cmd + xp, 0u); xp += 2;
    cmd[xp++] = 0u;
    test_put_be16(cmd + xp, 0u); xp += 2;
    test_put_be32(cmd + xp, 1u); xp += 4; /* count = 1 */
    test_put_be16(cmd + xp, TPM_ALG_SHA256); xp += 2;
    memcpy(cmd + xp, ext_digest, 32u); xp += 32u;
    test_put_be32(cmd + 2, xp);
    CHECK(test_tpm_submit(cmd, xp, rsp, sizeof(rsp)) == 19u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(rsp[16u] == 0x01u); /* PWAP continueSession == 1 */

    u8 pcr0_concat[64], expected_pcr0[32], expected_pcr_digest[32];
    memset(pcr0_concat, 0, 32u);
    memcpy(pcr0_concat + 32u, ext_digest, 32u);
    hv_win_tpm_sha256(pcr0_concat, sizeof(pcr0_concat), expected_pcr0);
    hv_win_tpm_sha256(expected_pcr0, sizeof(expected_pcr0), expected_pcr_digest);

    /* Build CreatePrimary with TPM_ALG_RSAES (0 extra scheme bytes) AND creationPCR = {SHA256: PCR 0} */
    u8 rsaes_tmpl[64];
    u32 rsaes_len = build_rsa_2048_template(rsaes_tmpl);
    /* Overwrite scheme (offset 16 in build_rsa_2048_template) from TPM_ALG_NULL to TPM_ALG_RSAES */
    test_put_be16(rsaes_tmpl + 16u, TPM_ALG_RSAES);
    clen = build_create_primary_cmd(cmd, TPM_ST_NO_SESSIONS, TPM_RH_OWNER, rsaes_tmpl, rsaes_len, 0u);
    /* Replace trailing 4-byte creationPCR (count=0) with 1 bank selecting PCR 0 (10 bytes total) */
    u32 pcr_pos = clen - 4u;
    test_put_be32(cmd + pcr_pos, 1u);
    test_put_be16(cmd + pcr_pos + 4u, TPM_ALG_SHA256);
    cmd[pcr_pos + 6u] = 3u;
    cmd[pcr_pos + 7u] = 0x01u; /* PCR 0 */
    cmd[pcr_pos + 8u] = 0x00u;
    cmd[pcr_pos + 9u] = 0x00u;
    clen = pcr_pos + 10u;
    test_put_be32(cmd + 2, clen);
    rlen = test_tpm_submit(cmd, clen, rsp, sizeof(rsp));
    CHECK(rlen > 350u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 cdoff = 14u + 2u + test_be16(rsp + 14u);
    CHECK(test_be16(rsp + cdoff) == 61u); /* 55 + 6 bytes for 1 SHA-256 PCR selection */
    CHECK(test_be32(rsp + cdoff + 2u) == 1u);
    CHECK(test_be16(rsp + cdoff + 6u) == TPM_ALG_SHA256);
    CHECK(rsp[cdoff + 8u] == 3u && rsp[cdoff + 9u] == 0x01u);
    CHECK(test_be16(rsp + cdoff + 12u) == 32u);
    CHECK(memcmp(rsp + cdoff + 14u, expected_pcr_digest, 32u) == 0);

    /* 5. TPM_CAP_HANDLES(TPM_HT_LOADED_SESSION=0x02000000) returns BOTH HMAC & Policy sessions;
     *    TPM_HT_SAVED_SESSION (0x03000000) returns 0; invalid session #1 -> TPM_RC_HANDLE_S1 (0x98B). */
    slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 16u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 h_hmac = test_be32(rsp + 10);
    slen = build_start_auth_session_cmd(cmd, TPM_SE_POLICY, TPM_ALG_NULL, TPM_ALG_SHA256, 16u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 h_pol = test_be32(rsp + 10);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 22u);
    test_put_be32(cmd + 6, TPM_CC_GET_CAPABILITY);
    test_put_be32(cmd + 10, TPM_CAP_HANDLES);
    test_put_be32(cmd + 14, 0x02000000u); /* TPM_HT_LOADED_SESSION */
    test_put_be32(cmd + 18, 8u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 19u + 8u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS && test_be32(rsp + 15) == 2u);
    CHECK(test_be32(rsp + 19) == h_hmac && test_be32(rsp + 23) == h_pol);

    test_put_be32(cmd + 14, 0x03000000u); /* TPM_HT_SAVED_SESSION -> 0 */
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 19u);
    CHECK(test_be32(rsp + 6) == TPM_RC_SUCCESS && test_be32(rsp + 15) == 0u);

    /* Invalid session handle in auth area -> TPM_RC_HANDLE_S1 (0x98B) */
    clen = build_create_primary_cmd(cmd, TPM_ST_SESSIONS, TPM_RH_OWNER, ecc_tmpl, ecc_tmpl_len, 0u);
    test_put_be32(cmd + 18u, 0x02000099u); /* bogus session handle #1 */
    CHECK(test_tpm_submit(cmd, clen, rsp, sizeof(rsp)) == 10u);
    CHECK(test_be32(rsp + 6) == 0x0000098Bu);
}

/* ============================================================================
 * Test 26: M2 T8112 T8110 DART 16 KiB 2-Level Page-Table Translation & WEL2 HVCs
 * ============================================================================ */

static void test_pcie_t8110_dart_translation_and_hvc(void)
{
    /* 1. Verify exact T8110 L1/L2 PTE and TTBR encoding against m1n1/src/dart.c */
    CHECK(hv_win_pcie_dart_t8110_encode_l2_pte(0xBD2650000ULL) == 0x000FFF00BD265001ULL);
    CHECK(hv_win_pcie_dart_t8110_encode_l2_pte(0xBD3658000ULL) == 0x000FFF00BD365801ULL);
    CHECK(hv_win_pcie_dart_t8110_encode_l2_pte(0xBD36F4000ULL) == 0x000FFF00BD36F401ULL);
    CHECK(hv_win_pcie_dart_t8110_decode_pte_pa(0x000FFF00BD265001ULL) == 0xBD2650000ULL);
    CHECK(hv_win_pcie_dart_t8110_encode_l1_pte(0x800204000ULL) == 0x0000000080020401ULL);
    CHECK(hv_win_pcie_dart_t8110_encode_ttbr(0x800200000ULL) == 0x00800201u);

    /* 2. Simulate exact live M2 T8112 dart-apcie0 @ 0x681008000 (BYPASS_SUPPORT=0, VA=32, PA=36) */
    mock_pcie_reset();
    hv_win_msi_reset();
    hv_win_pcie_set_ops(&g_mock_pcie_ops);
    hv_win_pcie_dart_reset();

    const struct hv_win_pcie_profile *t8112 = hv_win_pcie_get_soc_profile(TEST_T8112);
    CHECK(t8112 != NULL);
    const u64 dbase = t8112->dart_bases[0];
    const u64 port0 = 0x681000000ULL;
    mock_reg_preset(dbase + HV_WIN_DART_PARAMS1, 0x9ed83020u, true);
    mock_reg_preset(dbase + HV_WIN_DART_PARAMS2, 0x30110002u, true);
    mock_reg_preset(dbase + HV_WIN_DART_T8110_PARAMS3, 0x24200101u, true);
    mock_reg_preset(dbase + HV_WIN_DART_T8110_PARAMS4, 0x00100010u, true);
    mock_reg_preset(dbase + HV_WIN_DART_T8110_ENABLE_STREAMS, 0x0000FFFFu, true);

    struct hv_win_pcie_status st;
    CHECK(hv_win_pcie_handoff_profile(t8112, &port0, 1u, 36u, &st) == 0);
    CHECK(st.darts_total == 1u && st.darts_translated == 1u && st.darts_bypassed == 0u &&
          st.darts_failed == 0u);
    CHECK(hv_win_pcie_dart_get_mode() == HV_WIN_PCIE_DART_MODE_XLATE_32);

    u32 exp_ttbr = hv_win_pcie_dart_t8110_encode_ttbr(hv_win_pcie_dart_get_l1_pa());
    CHECK(mock_pcie_read32(dbase + HV_WIN_DART_T8110_TCR_OFF) == HV_WIN_DART_T8110_TCR_TRANSLATE);
    CHECK(mock_pcie_read32(dbase + HV_WIN_DART_T8110_TTBR_OFF) == exp_ttbr);
    CHECK(mock_pcie_read32(dbase + HV_WIN_DART_T8110_TCR_OFF + 4ULL * 15u) ==
          HV_WIN_DART_T8110_TCR_TRANSLATE);

    /* 3. HVC MAP with sub-16 KiB offset preservation (0xB_D265_1000 -> 0x0100_1000) */
    u64 x0 = WEL2_PCIE_DART_MAP, x1 = 0xBD2651000ULL, x2 = 0x1000ULL, x3 = 0ULL;
    CHECK(hv_win_pcie_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == 0x01001000ULL);
    u64 l1_pte = 0ULL, l2_pte = 0ULL;
    CHECK(hv_win_pcie_dart_walk_iova(0x01001000ULL, &l1_pte, &l2_pte) == 0xBD2651000ULL);
    CHECK(l2_pte == 0x000FFF00BD265001ULL);

    /* Idempotent re-map */
    x0 = WEL2_PCIE_DART_MAP;
    x1 = 0xBD2651000ULL;
    x2 = 0x1000ULL;
    x3 = 0ULL;
    CHECK(hv_win_pcie_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == 0x01001000ULL);

    /* INFO selectors 0..3 */
    mock_reg_preset(dbase + HV_WIN_DART_T8110_ERROR, 0x80000004u, true);
    mock_reg_preset(dbase + HV_WIN_DART_T8110_ERROR_ADDR_LO, 0x01001000u, true);
    mock_reg_preset(dbase + HV_WIN_DART_T8110_ERROR_ADDR_HI, 0x00000000u, true);
    CHECK(hv_win_pcie_dart_info(0ULL) ==
          (((u64)HV_WIN_PCIE_DART_MODE_XLATE_32 << 32) | 0x80000004ULL));
    CHECK(hv_win_pcie_dart_info(1ULL) == 0x0000000001001000ULL);
    CHECK(hv_win_pcie_dart_info(2ULL) == ((1ULL << 32) | 0x4000ULL));
    CHECK(hv_win_pcie_dart_info(3ULL) ==
          (((u64)HV_WIN_DART_T8110_TCR_TRANSLATE << 32) | (u64)exp_ttbr));

    /* Unmap clears PTE and frees region */
    x0 = WEL2_PCIE_DART_UNMAP;
    x1 = 0x01001000ULL;
    x2 = 0x1000ULL;
    x3 = 0ULL;
    CHECK(hv_win_pcie_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == 0ULL);
    CHECK(hv_win_pcie_dart_walk_iova(0x01001000ULL, NULL, NULL) == 0ULL);
    CHECK(hv_win_pcie_dart_info(2ULL) == 0ULL);

    /* Bounds rejections */
    CHECK(hv_win_pcie_dart_map(0ULL, 0x4000ULL, 0ULL) == 0ULL);
    CHECK(hv_win_pcie_dart_map(0x1000000000ULL, 0x4000ULL, 0ULL) == 0ULL);
    CHECK(hv_win_pcie_dart_map(0xBD2650000ULL, (64ULL << 20) + 1ULL, 0ULL) == 0ULL);

    /* 4. Bypass pass-through on T6041 (BYPASS_SUPPORT=1, VA=42, PA=42) */
    mock_pcie_reset();
    hv_win_msi_reset();
    hv_win_pcie_dart_reset();
    const struct hv_win_pcie_profile *t6041 = hv_win_pcie_get_soc_profile(TEST_T6041);
    for (u32 d = 0; d < t6041->dart_count; d++) {
        mock_reg_preset(t6041->dart_bases[d] + HV_WIN_DART_PARAMS1, 0x9ed83020u, true);
        mock_reg_preset(t6041->dart_bases[d] + HV_WIN_DART_PARAMS2, 0x30110003u, true);
        mock_reg_preset(t6041->dart_bases[d] + HV_WIN_DART_T8110_PARAMS3,
                        (42u << 24) | (42u << 16) | 0x0200u, true);
    }
    const u64 t6041_ports[2] = {0x415000000ULL, 0x416000000ULL};
    CHECK(hv_win_pcie_handoff_profile(t6041, t6041_ports, 2u, 42u, &st) == 0);
    CHECK(hv_win_pcie_dart_get_mode() == HV_WIN_PCIE_DART_MODE_BYPASS);
    CHECK(hv_win_pcie_dart_map(0x100D2651000ULL, 0x1000ULL, 0ULL) == 0x100D2651000ULL);
    CHECK(hv_win_pcie_dart_unmap(0x100D2651000ULL, 0x1000ULL, 0ULL) == 0ULL);
    hv_win_pcie_set_ops(NULL);
}

/* Independent RFC 2104 HMAC-SHA256 & TPM 2.0 KDFa helpers for host verification of fTPM sessions */
static void test_hmac_sha256(const u8 *key, size_t key_len, const u8 *msg, size_t msg_len,
                             u8 out[32])
{
    u8 kblk[64];
    memset(kblk, 0, sizeof(kblk));
    if (key && key_len > 64u)
        hv_win_tpm_sha256(key, key_len, kblk);
    else if (key && key_len > 0u)
        memcpy(kblk, key, key_len);

    u8 inner_in[64u + 1024u];
    u8 outer_in[64u + 32u];
    for (unsigned int i = 0; i < 64u; i++) {
        inner_in[i] = (u8)(kblk[i] ^ 0x36u);
        outer_in[i] = (u8)(kblk[i] ^ 0x5Cu);
    }
    if (msg && msg_len > 0u)
        memcpy(inner_in + 64u, msg, msg_len);
    hv_win_tpm_sha256(inner_in, 64u + msg_len, outer_in + 64u);
    hv_win_tpm_sha256(outer_in, sizeof(outer_in), out);
}

static void test_kdfa_ath_sha256(const u8 *key, size_t key_len, const u8 *nonce_tpm,
                                 u16 nonce_tpm_len, const u8 *nonce_caller, u16 nonce_caller_len,
                                 u8 out[32])
{
    u8 msg[256];
    u32 p = 0u;
    test_put_be32(msg + p, 1u);
    p += 4u;
    msg[p++] = 'A';
    msg[p++] = 'T';
    msg[p++] = 'H';
    msg[p++] = 0x00u;
    memcpy(msg + p, nonce_tpm, nonce_tpm_len);
    p += nonce_tpm_len;
    memcpy(msg + p, nonce_caller, nonce_caller_len);
    p += nonce_caller_len;
    test_put_be32(msg + p, 256u);
    p += 4u;
    test_hmac_sha256(key, key_len, msg, p, out);
}

static void test_tpm2_initialize_tpm_lockout_hmac_session(void)
{
    hv_win_tpm_reset();
    u8 cmd[512], rsp[1024];

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 12u);
    test_put_be32(cmd + 6, TPM_CC_STARTUP);
    test_put_be16(cmd + 10, TPM_SU_CLEAR);
    CHECK(test_tpm_submit(cmd, 12u, rsp, sizeof(rsp)) == 10u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* 1. Exact Windows 11 Initialize-Tpm / ProvisionAuths sequence:
     *    TPM2_StartAuthSession(tpmKey=TPM_RH_NULL, bind=TPM_RH_LOCKOUT, TPM_SE_HMAC, SHA256).
     *    Previously returned TPM_RC_HANDLE_2 (0x28B -> HRESULT 0x8028008B)! */
    u32 slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 32u);
    test_put_be32(cmd + 14u, TPM_RH_LOCKOUT);
    u8 start_nonce_caller[32];
    memcpy(start_nonce_caller, cmd + 20u, 32u);
    u32 rlen = test_tpm_submit(cmd, slen, rsp, sizeof(rsp));
    CHECK(rlen == 48u && test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 sess = test_be32(rsp + 10u);
    CHECK((sess >> 24) == TPM_HT_HMAC_SESS);
    CHECK(test_be16(rsp + 14u) == 32u);
    u8 nonce_tpm[32];
    memcpy(nonce_tpm, rsp + 16u, 32u);

    /* Derive sessionKey = KDFa(SHA256, "" (empty old lockoutAuth), "ATH\0", nonceTPM, nonceCaller, 256) */
    u8 sess_key[32];
    test_kdfa_ath_sha256(NULL, 0u, nonce_tpm, 32u, start_nonce_caller, 32u, sess_key);

    /* 2. TPM2_HierarchyChangeAuth(TPM_RH_LOCKOUT, new_lockout_auth) with bound HMAC session */
    const u8 new_lockout_auth[20] = {
        0x91, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA,
        0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x10, 0x20, 0x30, 0x40, 0x51,
    };
    u8 cmd_nonce[32];
    for (unsigned int i = 0; i < 32u; i++)
        cmd_nonce[i] = (u8)(0xC0u + i);

    u8 cp_in[4u + 4u + 2u + 20u];
    test_put_be32(cp_in + 0u, TPM_CC_HIERARCHY_CHANGE_AUTH);
    test_put_be32(cp_in + 4u, TPM_RH_LOCKOUT);
    test_put_be16(cp_in + 8u, 20u);
    memcpy(cp_in + 10u, new_lockout_auth, 20u);
    u8 cp_hash[32];
    hv_win_tpm_sha256(cp_in, sizeof(cp_in), cp_hash);

    u8 hmac_in[32u + 32u + 32u + 1u];
    memcpy(hmac_in + 0u, cp_hash, 32u);
    memcpy(hmac_in + 32u, cmd_nonce, 32u);
    memcpy(hmac_in + 64u, nonce_tpm, 32u);
    hmac_in[96u] = 0x00u; /* continueSession = CLEAR */
    u8 cmd_hmac[32];
    test_hmac_sha256(sess_key, 32u, hmac_in, sizeof(hmac_in), cmd_hmac);

    u32 p = 0u;
    test_put_be16(cmd + p, TPM_ST_SESSIONS); p += 2u;
    p += 4u;
    test_put_be32(cmd + p, TPM_CC_HIERARCHY_CHANGE_AUTH); p += 4u;
    test_put_be32(cmd + p, TPM_RH_LOCKOUT); p += 4u;
    test_put_be32(cmd + p, 4u + 2u + 32u + 1u + 2u + 32u); p += 4u;
    test_put_be32(cmd + p, sess); p += 4u;
    test_put_be16(cmd + p, 32u); p += 2u;
    memcpy(cmd + p, cmd_nonce, 32u); p += 32u;
    cmd[p++] = 0x00u;
    test_put_be16(cmd + p, 32u); p += 2u;
    memcpy(cmd + p, cmd_hmac, 32u); p += 32u;
    test_put_be16(cmd + p, 20u); p += 2u;
    memcpy(cmd + p, new_lockout_auth, 20u); p += 20u;
    test_put_be32(cmd + 2u, p);

    rlen = test_tpm_submit(cmd, p, rsp, sizeof(rsp));
    /* Response: 10B hdr + 4B paramSize(0) + 2B nonceTpm(32) + 32B + 1B attrs(0) + 2B hmac(32) + 32B = 83B */
    CHECK(rlen == 83u && test_be32(rsp + 6u) == TPM_RC_SUCCESS);
    CHECK(test_be32(rsp + 10u) == 0u);
    CHECK(test_be16(rsp + 14u) == 32u);
    CHECK(rsp[48u] == 0x00u);
    CHECK(test_be16(rsp + 49u) == 32u);

    /* Verify response HMAC bit-for-bit (as TpmCoreProvisioning.dll Session::ValidateResponseAuth does!) */
    u8 rp_in[8];
    test_put_be32(rp_in + 0u, TPM_RC_SUCCESS);
    test_put_be32(rp_in + 4u, TPM_CC_HIERARCHY_CHANGE_AUTH);
    u8 rp_hash[32];
    hv_win_tpm_sha256(rp_in, sizeof(rp_in), rp_hash);
    memcpy(hmac_in + 0u, rp_hash, 32u);
    memcpy(hmac_in + 32u, rsp + 16u, 32u); /* fresh nonceTPM */
    memcpy(hmac_in + 64u, cmd_nonce, 32u);
    hmac_in[96u] = 0x00u;
    u8 exp_rsp_hmac[32];
    test_hmac_sha256(sess_key, 32u, hmac_in, sizeof(hmac_in), exp_rsp_hmac);
    CHECK(memcmp(rsp + 51u, exp_rsp_hmac, 32u) == 0);

    /* 3. Verify TPM_PT_PERMANENT.lockoutAuthSet (bit 2) == 1 => Windows Get-Tpm TpmOwned == True! */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 22u);
    test_put_be32(cmd + 6, TPM_CC_GET_CAPABILITY);
    test_put_be32(cmd + 10, TPM_CAP_TPM_PROPERTIES);
    test_put_be32(cmd + 14, 0x00000200u); /* TPM_PT_PERMANENT */
    test_put_be32(cmd + 18, 1u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 27u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 perm = test_be32(rsp + 23u);
    CHECK((perm & 0x04u) != 0u); /* lockoutAuthSet */
    CHECK((perm & 0x07u) != 0u); /* Windows TpmCore20::IsOwned */

    /* 4. Bound HMAC session with NEW lockoutAuth -> TPM2_DictionaryAttackParameters(32, 86400, 0) */
    slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 32u);
    test_put_be32(cmd + 14u, TPM_RH_LOCKOUT);
    memcpy(start_nonce_caller, cmd + 20u, 32u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);
    sess = test_be32(rsp + 10u);
    memcpy(nonce_tpm, rsp + 16u, 32u);
    test_kdfa_ath_sha256(new_lockout_auth, 20u, nonce_tpm, 32u, start_nonce_caller, 32u, sess_key);

    u8 da_cp[4u + 4u + 12u];
    test_put_be32(da_cp + 0u, TPM_CC_DICTIONARY_ATTACK_PARAMETERS);
    test_put_be32(da_cp + 4u, TPM_RH_LOCKOUT);
    test_put_be32(da_cp + 8u, 32u);
    test_put_be32(da_cp + 12u, 86400u);
    test_put_be32(da_cp + 16u, 0u);
    hv_win_tpm_sha256(da_cp, sizeof(da_cp), cp_hash);
    memcpy(hmac_in + 0u, cp_hash, 32u);
    memcpy(hmac_in + 32u, cmd_nonce, 32u);
    memcpy(hmac_in + 64u, nonce_tpm, 32u);
    hmac_in[96u] = 0x01u; /* continueSession = SET */
    test_hmac_sha256(sess_key, 32u, hmac_in, sizeof(hmac_in), cmd_hmac);

    p = 0u;
    test_put_be16(cmd + p, TPM_ST_SESSIONS); p += 2u;
    p += 4u;
    test_put_be32(cmd + p, TPM_CC_DICTIONARY_ATTACK_PARAMETERS); p += 4u;
    test_put_be32(cmd + p, TPM_RH_LOCKOUT); p += 4u;
    test_put_be32(cmd + p, 4u + 2u + 32u + 1u + 2u + 32u); p += 4u;
    test_put_be32(cmd + p, sess); p += 4u;
    test_put_be16(cmd + p, 32u); p += 2u;
    memcpy(cmd + p, cmd_nonce, 32u); p += 32u;
    cmd[p++] = 0x01u;
    test_put_be16(cmd + p, 32u); p += 2u;
    memcpy(cmd + p, cmd_hmac, 32u); p += 32u;
    test_put_be32(cmd + p, 32u); p += 4u;
    test_put_be32(cmd + p, 86400u); p += 4u;
    test_put_be32(cmd + p, 0u); p += 4u;
    test_put_be32(cmd + 2u, p);

    /* Corrupt 1 byte of command HMAC first -> must fail with TPM_RC_AUTH_FAIL (0x98E) */
    cmd[p - 13u] ^= 0xFFu;
    CHECK(test_tpm_submit(cmd, p, rsp, sizeof(rsp)) == 10u &&
          test_be32(rsp + 6) == TPM_RC_AUTH_FAIL);
    cmd[p - 13u] ^= 0xFFu;

    rlen = test_tpm_submit(cmd, p, rsp, sizeof(rsp));
    CHECK(rlen == 83u && test_be32(rsp + 6u) == TPM_RC_SUCCESS);
    CHECK(rsp[48u] == 0x01u);
    test_put_be32(rp_in + 4u, TPM_CC_DICTIONARY_ATTACK_PARAMETERS);
    hv_win_tpm_sha256(rp_in, sizeof(rp_in), rp_hash);
    memcpy(hmac_in + 0u, rp_hash, 32u);
    memcpy(hmac_in + 32u, rsp + 16u, 32u);
    memcpy(hmac_in + 64u, cmd_nonce, 32u);
    hmac_in[96u] = 0x01u;
    test_hmac_sha256(sess_key, 32u, hmac_in, sizeof(hmac_in), exp_rsp_hmac);
    CHECK(memcmp(rsp + 51u, exp_rsp_hmac, 32u) == 0);
    memcpy(nonce_tpm, rsp + 16u, 32u); /* updated nonceTPM for continued session */

    /* 5. ProvisionLockoutPolicy: StartAuthSession(TRIAL) -> PolicyCommandCode(CLEAR) -> PolicyGetDigest */
    slen = build_start_auth_session_cmd(cmd, TPM_SE_TRIAL, TPM_ALG_NULL, TPM_ALG_SHA256, 32u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 trial_sess = test_be32(rsp + 10u);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 18u);
    test_put_be32(cmd + 6, TPM_CC_POLICY_COMMAND_CODE);
    test_put_be32(cmd + 10, trial_sess);
    test_put_be32(cmd + 14, TPM_CC_CLEAR);
    CHECK(test_tpm_submit(cmd, 18u, rsp, sizeof(rsp)) == 10u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_POLICY_GET_DIGEST);
    test_put_be32(cmd + 10, trial_sess);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 44u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);
    CHECK(test_be16(rsp + 10u) == 32u);
    u8 pol_in[40];
    memset(pol_in, 0, 32u);
    test_put_be32(pol_in + 32u, TPM_CC_POLICY_COMMAND_CODE);
    test_put_be32(pol_in + 36u, TPM_CC_CLEAR);
    u8 exp_pol[32];
    hv_win_tpm_sha256(pol_in, sizeof(pol_in), exp_pol);
    CHECK(memcmp(rsp + 12u, exp_pol, 32u) == 0);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 14u);
    test_put_be32(cmd + 6, TPM_CC_FLUSH_CONTEXT);
    test_put_be32(cmd + 10, trial_sess);
    CHECK(test_tpm_submit(cmd, 14u, rsp, sizeof(rsp)) == 10u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);

    /* 6. Unbound HMAC session HierarchyChangeAuth(TPM_RH_OWNER) uses NEW auth for response HMAC */
    slen = build_start_auth_session_cmd(cmd, TPM_SE_HMAC, TPM_ALG_NULL, TPM_ALG_SHA256, 32u);
    CHECK(test_tpm_submit(cmd, slen, rsp, sizeof(rsp)) == 48u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);
    u32 unbound_sess = test_be32(rsp + 10u);
    u8 ub_nonce_tpm[32];
    memcpy(ub_nonce_tpm, rsp + 16u, 32u);

    const u8 owner_pw[8] = {'W', 'i', 'n', '1', '1', '!', 0, 0};
    u8 ub_cp[4u + 4u + 2u + 8u];
    test_put_be32(ub_cp + 0u, TPM_CC_HIERARCHY_CHANGE_AUTH);
    test_put_be32(ub_cp + 4u, TPM_RH_OWNER);
    test_put_be16(ub_cp + 8u, 8u);
    memcpy(ub_cp + 10u, owner_pw, 8u);
    hv_win_tpm_sha256(ub_cp, sizeof(ub_cp), cp_hash);
    memcpy(hmac_in + 0u, cp_hash, 32u);
    memcpy(hmac_in + 32u, cmd_nonce, 32u);
    memcpy(hmac_in + 64u, ub_nonce_tpm, 32u);
    hmac_in[96u] = 0x00u;
    test_hmac_sha256(NULL, 0u, hmac_in, sizeof(hmac_in), cmd_hmac); /* old ownerAuth is empty */

    p = 0u;
    test_put_be16(cmd + p, TPM_ST_SESSIONS); p += 2u;
    p += 4u;
    test_put_be32(cmd + p, TPM_CC_HIERARCHY_CHANGE_AUTH); p += 4u;
    test_put_be32(cmd + p, TPM_RH_OWNER); p += 4u;
    test_put_be32(cmd + p, 4u + 2u + 32u + 1u + 2u + 32u); p += 4u;
    test_put_be32(cmd + p, unbound_sess); p += 4u;
    test_put_be16(cmd + p, 32u); p += 2u;
    memcpy(cmd + p, cmd_nonce, 32u); p += 32u;
    cmd[p++] = 0x00u;
    test_put_be16(cmd + p, 32u); p += 2u;
    memcpy(cmd + p, cmd_hmac, 32u); p += 32u;
    test_put_be16(cmd + p, 8u); p += 2u;
    memcpy(cmd + p, owner_pw, 8u); p += 8u;
    test_put_be32(cmd + 2u, p);
    rlen = test_tpm_submit(cmd, p, rsp, sizeof(rsp));
    CHECK(rlen == 83u && test_be32(rsp + 6u) == TPM_RC_SUCCESS);
    test_put_be32(rp_in + 4u, TPM_CC_HIERARCHY_CHANGE_AUTH);
    hv_win_tpm_sha256(rp_in, sizeof(rp_in), rp_hash);
    memcpy(hmac_in + 0u, rp_hash, 32u);
    memcpy(hmac_in + 32u, rsp + 16u, 32u);
    memcpy(hmac_in + 64u, cmd_nonce, 32u);
    hmac_in[96u] = 0x00u;
    /* Response HMAC of unbound HierarchyChangeAuth is keyed with NEW stripped auth ("Win11!") */
    test_hmac_sha256(owner_pw, 6u, hmac_in, sizeof(hmac_in), exp_rsp_hmac);
    CHECK(memcmp(rsp + 51u, exp_rsp_hmac, 32u) == 0);

    /* 7. TPM2_Clear(TPM_RH_LOCKOUT) on the continued bound HMAC session clears owner & lockout auths */
    u8 clr_cp[8];
    test_put_be32(clr_cp + 0u, TPM_CC_CLEAR);
    test_put_be32(clr_cp + 4u, TPM_RH_LOCKOUT);
    hv_win_tpm_sha256(clr_cp, sizeof(clr_cp), cp_hash);
    memcpy(hmac_in + 0u, cp_hash, 32u);
    memcpy(hmac_in + 32u, cmd_nonce, 32u);
    memcpy(hmac_in + 64u, nonce_tpm, 32u);
    hmac_in[96u] = 0x00u;
    test_hmac_sha256(sess_key, 32u, hmac_in, sizeof(hmac_in), cmd_hmac);

    p = 0u;
    test_put_be16(cmd + p, TPM_ST_SESSIONS); p += 2u;
    p += 4u;
    test_put_be32(cmd + p, TPM_CC_CLEAR); p += 4u;
    test_put_be32(cmd + p, TPM_RH_LOCKOUT); p += 4u;
    test_put_be32(cmd + p, 4u + 2u + 32u + 1u + 2u + 32u); p += 4u;
    test_put_be32(cmd + p, sess); p += 4u;
    test_put_be16(cmd + p, 32u); p += 2u;
    memcpy(cmd + p, cmd_nonce, 32u); p += 32u;
    cmd[p++] = 0x00u;
    test_put_be16(cmd + p, 32u); p += 2u;
    memcpy(cmd + p, cmd_hmac, 32u); p += 32u;
    test_put_be32(cmd + 2u, p);
    rlen = test_tpm_submit(cmd, p, rsp, sizeof(rsp));
    CHECK(rlen == 83u && test_be32(rsp + 6u) == TPM_RC_SUCCESS);
    test_put_be32(rp_in + 4u, TPM_CC_CLEAR);
    hv_win_tpm_sha256(rp_in, sizeof(rp_in), rp_hash);
    memcpy(hmac_in + 0u, rp_hash, 32u);
    memcpy(hmac_in + 32u, rsp + 16u, 32u);
    memcpy(hmac_in + 64u, cmd_nonce, 32u);
    hmac_in[96u] = 0x00u;
    test_hmac_sha256(sess_key, 32u, hmac_in, sizeof(hmac_in), exp_rsp_hmac);
    CHECK(memcmp(rsp + 51u, exp_rsp_hmac, 32u) == 0);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 22u);
    test_put_be32(cmd + 6, TPM_CC_GET_CAPABILITY);
    test_put_be32(cmd + 10, TPM_CAP_TPM_PROPERTIES);
    test_put_be32(cmd + 14, 0x00000200u);
    test_put_be32(cmd + 18, 1u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 27u &&
          (test_be32(rsp + 23u) & 0x07u) == 0u);

    /* 8. TPM2_TestParms rejects RSA-3072 & AES-256-CFB while accepting RSA-2048 & AES-128-CFB */
    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 18u);
    test_put_be32(cmd + 6, TPM_CC_TEST_PARMS);
    test_put_be16(cmd + 10, TPM_ALG_SYMCIPHER);
    test_put_be16(cmd + 12, TPM_ALG_AES);
    test_put_be16(cmd + 14, 256u);
    test_put_be16(cmd + 16, TPM_ALG_CFB);
    CHECK(test_tpm_submit(cmd, 18u, rsp, sizeof(rsp)) == 10u &&
          test_be32(rsp + 6) == TPM_RC_KEY_SIZE);

    test_put_be16(cmd + 14, 128u);
    CHECK(test_tpm_submit(cmd, 18u, rsp, sizeof(rsp)) == 10u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);

    test_put_be16(cmd + 0, TPM_ST_NO_SESSIONS);
    test_put_be32(cmd + 2, 22u);
    test_put_be32(cmd + 6, TPM_CC_TEST_PARMS);
    test_put_be16(cmd + 10, TPM_ALG_RSA);
    test_put_be16(cmd + 12, TPM_ALG_NULL); /* sym */
    test_put_be16(cmd + 14, TPM_ALG_NULL); /* scheme */
    test_put_be16(cmd + 16, 3072u);        /* keyBits */
    test_put_be32(cmd + 18, 0u);           /* exponent */
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 10u &&
          test_be32(rsp + 6) == TPM_RC_KEY_SIZE);

    test_put_be16(cmd + 16, 2048u);
    CHECK(test_tpm_submit(cmd, 22u, rsp, sizeof(rsp)) == 10u &&
          test_be32(rsp + 6) == TPM_RC_SUCCESS);
}

/* ============================================================================
 * Suite 28: USB-C xHCI Hot-Plug Recycle HVC, Port 0 Protection & Status Pack
 * ============================================================================ */

enum mock_recycle_evt_kind {
    MOCK_EVT_HALT = 1,
    MOCK_EVT_TEARDOWN = 2,
    MOCK_EVT_MDELAY = 3,
    MOCK_EVT_BRINGUP = 4,
    MOCK_EVT_USBSTS_W1C = 5,
    MOCK_EVT_IMAN_W1C = 6,
};

struct mock_recycle_hw {
    u32 usbcmd[HV_WIN_XHCI_MAX_CONTROLLERS];
    u32 usbsts[HV_WIN_XHCI_MAX_CONTROLLERS];
    u32 iman[HV_WIN_XHCI_MAX_CONTROLLERS];
    u32 portsc[HV_WIN_XHCI_MAX_CONTROLLERS];
    u32 mmio_reads;
    u32 mmio_writes;
    u32 evt_len;
    struct {
        enum mock_recycle_evt_kind kind;
        u32 arg;
    } evts[64];
    u32 mask_log_len;
    struct {
        u32 aic_irq;
        bool masked;
    } mask_log[64];
};

static struct mock_recycle_hw g_rc_hw;

static void mock_rc_push_evt(enum mock_recycle_evt_kind kind, u32 arg)
{
    if (g_rc_hw.evt_len < 64u) {
        g_rc_hw.evts[g_rc_hw.evt_len].kind = kind;
        g_rc_hw.evts[g_rc_hw.evt_len].arg = arg;
        g_rc_hw.evt_len++;
    }
}

static u32 mock_rc_port_from_addr(u64 addr)
{
    u64 base = addr & ~0xFFFFULL;
    if (base == 0x382280000ULL)
        return 0u;
    if (base == 0x502280000ULL)
        return 1u;
    return HV_WIN_XHCI_MAX_CONTROLLERS;
}

static u32 mock_rc_read32(u64 addr)
{
    g_rc_hw.mmio_reads++;
    u32 p = mock_rc_port_from_addr(addr);
    if (p >= HV_WIN_XHCI_MAX_CONTROLLERS)
        return 0u;
    u64 off = addr & 0xFFFFULL;
    if (off == 0x00u)
        return 0x20u; /* CAPLENGTH = 0x20 */
    if (off == 0x18u)
        return 0x440u; /* RTSOFF = 0x440 */
    if (off == 0x20u)
        return g_rc_hw.usbcmd[p];
    if (off == 0x24u)
        return g_rc_hw.usbsts[p];
    if (off == 0x420u)
        return g_rc_hw.portsc[p]; /* caplen (0x20) + 0x400 */
    if (off == 0x460u)
        return g_rc_hw.iman[p]; /* rtsoff (0x440) + 0x20 */
    return 0u;
}

static void mock_rc_write32(u64 addr, u32 val)
{
    g_rc_hw.mmio_writes++;
    u32 p = mock_rc_port_from_addr(addr);
    if (p >= HV_WIN_XHCI_MAX_CONTROLLERS)
        return;
    u64 off = addr & 0xFFFFULL;
    if (off == 0x20u) {
        g_rc_hw.usbcmd[p] = val;
        if (!(val & HV_WIN_XHCI_USBCMD_RUN)) {
            g_rc_hw.usbsts[p] |= HV_WIN_XHCI_USBSTS_HCH;
            mock_rc_push_evt(MOCK_EVT_HALT, p);
        }
    } else if (off == 0x24u) {
        g_rc_hw.usbsts[p] &= ~(val & HV_WIN_XHCI_USBSTS_W1C);
        mock_rc_push_evt(MOCK_EVT_USBSTS_W1C, val);
    } else if (off == 0x460u) {
        g_rc_hw.iman[p] &= ~(val & HV_WIN_XHCI_IMAN_IP);
        mock_rc_push_evt(MOCK_EVT_IMAN_W1C, val);
    }
}

static void mock_rc_aic_set_mask(u32 aic_irq, bool masked)
{
    if (g_rc_hw.mask_log_len < 64u) {
        g_rc_hw.mask_log[g_rc_hw.mask_log_len].aic_irq = aic_irq;
        g_rc_hw.mask_log[g_rc_hw.mask_log_len].masked = masked;
        g_rc_hw.mask_log_len++;
    }
}

static int mock_rc_current_cpu(void)
{
    return 0;
}

static int mock_rc_phy_teardown(u32 idx)
{
    mock_rc_push_evt(MOCK_EVT_TEARDOWN, idx);
    return 0;
}

static int mock_rc_phy_bringup(u32 idx)
{
    mock_rc_push_evt(MOCK_EVT_BRINGUP, idx);
    /* Simulate post-DWC3-reset controller halted with stale W1C status + IMAN.IP pending. */
    if (idx < HV_WIN_XHCI_MAX_CONTROLLERS) {
        g_rc_hw.usbcmd[idx] = 0u;
        g_rc_hw.usbsts[idx] = HV_WIN_XHCI_USBSTS_HCH | (1u << 3) | (1u << 4);
        g_rc_hw.iman[idx] = HV_WIN_XHCI_IMAN_IP;
    }
    return 0;
}

static void mock_rc_mdelay(u32 ms)
{
    mock_rc_push_evt(MOCK_EVT_MDELAY, ms);
}

static const struct hv_win_xhci_ops g_mock_rc_xhci_ops = {
    .read32 = mock_rc_read32,
    .write32 = mock_rc_write32,
    .aic_set_mask = mock_rc_aic_set_mask,
    .current_cpu = mock_rc_current_cpu,
    .phy_teardown = mock_rc_phy_teardown,
    .phy_bringup = mock_rc_phy_bringup,
    .mdelay_fn = mock_rc_mdelay,
};

static void test_xhci_hotplug_recycle_and_hvc(void)
{
    setup_t6041_16c_hw(42);
    g_hw.current_cpu = 0;
    hv_win_standalone = false;

    hv_win_pcie_set_ops(&g_mock_pcie_ops);
    mock_pcie_reset();
    hv_win_xhci_set_ops(&g_mock_rc_xhci_ops);
    memset(&g_rc_hw, 0, sizeof(g_rc_hw));
    g_rc_hw.usbcmd[1] = HV_WIN_XHCI_USBCMD_RUN | HV_WIN_XHCI_USBCMD_INTE;
    g_rc_hw.usbsts[1] = 0u;
    g_rc_hw.portsc[1] = 0x00000E03u; /* CCS | PED | PP | HS */

    /* 1. T8112 tethered handoff (skip_mask=1u): Port 0 protected, Port 1 handed off */
    const struct hv_win_xhci_profile *t8112 = hv_win_xhci_get_soc_profile(TEST_T8112);
    CHECK(t8112 != NULL);
    struct hv_win_xhci_status xst;
    CHECK(hv_win_xhci_handoff_profile(t8112, 1u, 36u, &xst) == 0);
    CHECK(xst.per_ctrl[0].skipped && !xst.per_ctrl[0].handed_off);
    CHECK(!xst.per_ctrl[1].skipped && xst.per_ctrl[1].handed_off);

    /* Port 0 MUST be rejected even with FORCE_HALT; OOB & invalid flags rejected */
    CHECK(hv_win_xhci_recycle(0u, 0u) == -1);
    CHECK(hv_win_xhci_recycle(0u, HV_WIN_USB_RECYCLE_FORCE_HALT) == -1);
    CHECK(hv_win_xhci_recycle(2u, 0u) == -1);
    CHECK(hv_win_xhci_recycle(99u, 0u) == -1);
    CHECK(hv_win_xhci_recycle(1u, HV_WIN_USB_RECYCLE_TEARDOWN_ONLY |
                                      HV_WIN_USB_RECYCLE_BRINGUP_ONLY) == -1);
    CHECK(g_rc_hw.evt_len == 0u && g_rc_hw.mmio_reads == 0u && g_rc_hw.mmio_writes == 0u);

    /* Port 0 status: SKIPPED=1, HANDED_OFF=0, STANDALONE=0, PORTSC=0 (never touched MMIO) */
    u64 st0 = hv_win_xhci_query_status(0u);
    CHECK((st0 & HV_WIN_USB_STATUS_HANDED_OFF) == 0ULL);
    CHECK((st0 & HV_WIN_USB_STATUS_SKIPPED) != 0ULL);
    CHECK((st0 & HV_WIN_USB_STATUS_STANDALONE) == 0ULL);
    CHECK(((st0 >> HV_WIN_USB_STATUS_RECYCLE_SHIFT) & HV_WIN_USB_STATUS_RECYCLE_MASK) == 0ULL);
    CHECK((st0 >> HV_WIN_USB_STATUS_PORTSC_SHIFT) == 0ULL);
    CHECK(g_rc_hw.mmio_reads == 0u);

    /* 2. Guest enables SPI 704 & 706 (leaves 705 & 707 disabled); put SPI 706 in-flight */
    u64 en_bits = (1ULL << (704u % 32u)) | (1ULL << (706u % 32u));
    CHECK(gicd_rw(GICD_ISENABLER0 + (704u / 32u) * 4u, &en_bits, true, 2));
    hv_win_vgic_deliver_aic_irq(0, 1114u);
    CHECK(hv_win_vgic_do_iar1(0) == 706u);
    CHECK(hv_win_vgic_irq_in_flight(0, 706u));

    /* 3. Running xHCI rejected with -16 (-EBUSY) when FORCE_HALT=0, IRQ masks restored */
    g_rc_hw.mask_log_len = 0;
    CHECK(hv_win_xhci_recycle(1u, 0u) == -16);
    CHECK(g_rc_hw.evt_len == 0u);
    CHECK(g_rc_hw.mask_log_len == 8u);
    for (u32 k = 0; k < 4u; k++)
        CHECK(g_rc_hw.mask_log[k].aic_irq == 1112u + k && g_rc_hw.mask_log[k].masked);
    CHECK(g_rc_hw.mask_log[4].aic_irq == 1112u && !g_rc_hw.mask_log[4].masked);
    CHECK(g_rc_hw.mask_log[5].aic_irq == 1113u && g_rc_hw.mask_log[5].masked);
    CHECK(g_rc_hw.mask_log[6].aic_irq == 1114u && g_rc_hw.mask_log[6].masked); /* in-flight */
    CHECK(g_rc_hw.mask_log[7].aic_irq == 1115u && g_rc_hw.mask_log[7].masked);

    /* Query running Port 1 status bitpacking */
    u64 st1 = hv_win_xhci_query_status(1u);
    CHECK((st1 & HV_WIN_USB_STATUS_HANDED_OFF) != 0ULL);
    CHECK((st1 & HV_WIN_USB_STATUS_SKIPPED) == 0ULL);
    CHECK((st1 & HV_WIN_USB_STATUS_XHCI_RUNNING) != 0ULL);
    CHECK((st1 & HV_WIN_USB_STATUS_XHCI_HALTED) == 0ULL);
    CHECK(((st1 >> HV_WIN_USB_STATUS_RECYCLE_SHIFT) & HV_WIN_USB_STATUS_RECYCLE_MASK) == 0ULL);
    CHECK((u32)(st1 >> HV_WIN_USB_STATUS_PORTSC_SHIFT) == 0x00000E03u);

    /* 4. Full recycle with FORCE_HALT=1: halt -> teardown -> 5ms dwell -> bringup -> DART -> W1C */
    const u64 dart1_tcr0 = t8112->ctrls[1].dart_base + HV_WIN_DART_T8110_TCR_OFF;
    const u64 dart1_blk_tcr0 = t8112->ctrls[1].dart_blk_base + HV_WIN_DART_T8110_TCR_OFF;
    const u32 bypass_tcr = HV_WIN_DART_T8110_TCR_BYPASS_DART | HV_WIN_DART_T8110_TCR_BYPASS_DAPF;
    /* Clobber both DART TCRs back to TRANSLATE to prove recycle re-applies bypass */
    mock_pcie_write32(dart1_tcr0, HV_WIN_DART_T8110_TCR_TRANSLATE);
    mock_pcie_write32(dart1_blk_tcr0, HV_WIN_DART_T8110_TCR_TRANSLATE);

    g_rc_hw.evt_len = 0;
    g_rc_hw.mask_log_len = 0;
    CHECK(hv_win_xhci_recycle(1u, HV_WIN_USB_RECYCLE_FORCE_HALT) == 0);

    CHECK(g_rc_hw.evt_len == 6u);
    CHECK(g_rc_hw.evts[0].kind == MOCK_EVT_HALT && g_rc_hw.evts[0].arg == 1u);
    CHECK(g_rc_hw.evts[1].kind == MOCK_EVT_TEARDOWN && g_rc_hw.evts[1].arg == 1u);
    CHECK(g_rc_hw.evts[2].kind == MOCK_EVT_MDELAY && g_rc_hw.evts[2].arg == 5u);
    CHECK(g_rc_hw.evts[3].kind == MOCK_EVT_BRINGUP && g_rc_hw.evts[3].arg == 1u);
    CHECK(g_rc_hw.evts[4].kind == MOCK_EVT_USBSTS_W1C &&
          (g_rc_hw.evts[4].arg & ((1u << 3) | (1u << 4))) == ((1u << 3) | (1u << 4)));
    CHECK(g_rc_hw.evts[5].kind == MOCK_EVT_IMAN_W1C &&
          (g_rc_hw.evts[5].arg & HV_WIN_XHCI_IMAN_IP) != 0u);

    /* Both dart-usb1 and dart-usb1-blk were re-bypassed */
    CHECK(mock_pcie_read32(dart1_tcr0) == bypass_tcr);
    CHECK(mock_pcie_read32(dart1_blk_tcr0) == bypass_tcr);

    /* AIC IRQ masks saved/masked before recycle and restored properly after */
    CHECK(g_rc_hw.mask_log_len == 8u);
    CHECK(g_rc_hw.mask_log[4].aic_irq == 1112u && !g_rc_hw.mask_log[4].masked);
    CHECK(g_rc_hw.mask_log[5].aic_irq == 1113u && g_rc_hw.mask_log[5].masked);
    CHECK(g_rc_hw.mask_log[6].aic_irq == 1114u && g_rc_hw.mask_log[6].masked);
    CHECK(g_rc_hw.mask_log[7].aic_irq == 1115u && g_rc_hw.mask_log[7].masked);

    /* EOI SPI 706 cleanly */
    hv_win_vgic_do_eoir1(0, 706u);

    /* Query status after recycle: halted=1, running=0, recycle_count=1 */
    st1 = hv_win_xhci_query_status(1u);
    CHECK((st1 & HV_WIN_USB_STATUS_XHCI_HALTED) != 0ULL);
    CHECK((st1 & HV_WIN_USB_STATUS_XHCI_RUNNING) == 0ULL);
    CHECK(((st1 >> HV_WIN_USB_STATUS_RECYCLE_SHIFT) & HV_WIN_USB_STATUS_RECYCLE_MASK) == 1ULL);

    /* 5. HVC dispatch: TEARDOWN_ONLY, STATUS while torn down, BRINGUP_ONLY, spoof guard */
    u64 x0 = HV_WIN_HVC_USB_RECYCLE, x1 = (1ULL << 32) | 1ULL, x2 = 0ULL;
    CHECK(hv_win_xhci_dispatch_hvc(&x0, &x1, &x2) && x0 == (u64)(s64)-1);
    x0 = HV_WIN_HVC_USB_RECYCLE;
    x1 = 1ULL;
    x2 = (1ULL << 8); /* reserved flag bit */
    CHECK(hv_win_xhci_dispatch_hvc(&x0, &x1, &x2) && x0 == (u64)(s64)-1);
    x0 = 0xC6000099ULL;
    CHECK(!hv_win_xhci_dispatch_hvc(&x0, &x1, &x2));

    g_rc_hw.evt_len = 0;
    x0 = HV_WIN_HVC_USB_RECYCLE;
    x1 = 1ULL;
    x2 = HV_WIN_USB_RECYCLE_TEARDOWN_ONLY;
    CHECK(hv_win_xhci_dispatch_hvc(&x0, &x1, &x2) && x0 == 0ULL);
    CHECK(g_rc_hw.evt_len == 1u && g_rc_hw.evts[0].kind == MOCK_EVT_TEARDOWN);

    /* Status while torn down reports HALTED and PORTSC=0 without probing clamped MMIO */
    u32 reads_before = g_rc_hw.mmio_reads;
    x0 = HV_WIN_HVC_USB_STATUS;
    x1 = 1ULL;
    CHECK(hv_win_xhci_dispatch_hvc(&x0, &x1, &x2));
    CHECK(g_rc_hw.mmio_reads == reads_before);
    CHECK((x0 & HV_WIN_USB_STATUS_XHCI_HALTED) != 0ULL);
    CHECK(((x0 >> HV_WIN_USB_STATUS_RECYCLE_SHIFT) & HV_WIN_USB_STATUS_RECYCLE_MASK) == 2ULL);
    CHECK((x0 >> HV_WIN_USB_STATUS_PORTSC_SHIFT) == 0ULL);

    /* BRINGUP_ONLY brings Port 1 back up cleanly + increments recycle_count to 3 */
    g_rc_hw.evt_len = 0;
    g_rc_hw.portsc[1] = 0x000002A0u;
    x0 = HV_WIN_HVC_USB_RECYCLE;
    x1 = 1ULL;
    x2 = HV_WIN_USB_RECYCLE_BRINGUP_ONLY;
    CHECK(hv_win_xhci_dispatch_hvc(&x0, &x1, &x2) && x0 == 0ULL);
    CHECK(g_rc_hw.evt_len == 3u && g_rc_hw.evts[0].kind == MOCK_EVT_BRINGUP);

    x0 = HV_WIN_HVC_USB_STATUS;
    x1 = 1ULL;
    CHECK(hv_win_xhci_dispatch_hvc(&x0, &x1, &x2));
    CHECK(((x0 >> HV_WIN_USB_STATUS_RECYCLE_SHIFT) & HV_WIN_USB_STATUS_RECYCLE_MASK) == 3ULL);
    CHECK((u32)(x0 >> HV_WIN_USB_STATUS_PORTSC_SHIFT) == 0x000002A0u);

    /* 6. Standalone mode (skip_mask=0u): BOTH Port 0 and Port 1 recycle cleanly */
    hv_win_msi_reset();
    mock_pcie_reset();
    hv_win_standalone = true;
    CHECK(hv_win_xhci_handoff_profile(t8112, 0u, 36u, &xst) == 0);
    CHECK(xst.per_ctrl[0].handed_off && xst.per_ctrl[1].handed_off);
    g_rc_hw.usbcmd[0] = 0u;
    g_rc_hw.usbsts[0] = HV_WIN_XHCI_USBSTS_HCH;
    g_rc_hw.portsc[0] = 0x00000E03u;
    g_rc_hw.evt_len = 0;
    CHECK(hv_win_xhci_recycle(0u, 0u) == 0);
    CHECK(hv_win_xhci_recycle(1u, 0u) == 0);
    u64 st0_sa = hv_win_xhci_query_status(0u);
    u64 st1_sa = hv_win_xhci_query_status(1u);
    CHECK((st0_sa & (HV_WIN_USB_STATUS_HANDED_OFF | HV_WIN_USB_STATUS_STANDALONE)) ==
          (HV_WIN_USB_STATUS_HANDED_OFF | HV_WIN_USB_STATUS_STANDALONE));
    CHECK((st0_sa & HV_WIN_USB_STATUS_SKIPPED) == 0ULL);
    CHECK(((st0_sa >> HV_WIN_USB_STATUS_RECYCLE_SHIFT) & HV_WIN_USB_STATUS_RECYCLE_MASK) == 1ULL);
    CHECK((u32)(st0_sa >> HV_WIN_USB_STATUS_PORTSC_SHIFT) == 0x00000E03u);
    CHECK((st1_sa & (HV_WIN_USB_STATUS_HANDED_OFF | HV_WIN_USB_STATUS_STANDALONE)) ==
          (HV_WIN_USB_STATUS_HANDED_OFF | HV_WIN_USB_STATUS_STANDALONE));
    CHECK(((st1_sa >> HV_WIN_USB_STATUS_RECYCLE_SHIFT) & HV_WIN_USB_STATUS_RECYCLE_MASK) == 1ULL);

    hv_win_standalone = false;
    hv_win_xhci_set_ops(NULL);
    hv_win_pcie_set_ops(NULL);
}

/* ============================================================================
 * Suite 29: M2 G14G GFX-ASC SPI 718 Mapping & Zero-Collision Isolation
 * ============================================================================ */

static void test_gfx_asc_spi718_mapping_and_isolation(void)
{
    /* 1. Verify constants strictly inside [704..767] and disjoint from MSI/AGX0/VUART0 */
    CHECK(HV_WIN_PLAT_GFX_ASC_SPI == 718u);
    CHECK(HV_WIN_T8112_GFX_ASC_AIC_IRQ == 712u);
    CHECK(HV_WIN_PLAT_GFX_ASC_SPI > HV_WIN_MSI_PCIE_SPI_END);
    CHECK(HV_WIN_PLAT_GFX_ASC_SPI <= HV_WIN_MSI_SPI_END);
    CHECK(HV_WIN_PLAT_GFX_ASC_SPI != HV_WIN_PLAT_AGX0_SPI);
    CHECK(HV_WIN_PLAT_GFX_ASC_SPI != HV_WIN_PLAT_CAM0_SPI);
    CHECK(HV_WIN_PLAT_GFX_ASC_SPI != HV_WIN_PLAT_GED0_SPI);
    CHECK(HV_WIN_PLAT_GFX_ASC_SPI != HV_WIN_PLAT_VUART0_SPI);

    setup_t6041_16c_hw(42);
    g_hw.current_cpu = 0;

    /* 2. Register full 192-vector PCIe MSI [512..703], AGX0 (697->714), GFX-ASC (712->718) */
    u32 pcie_spi = 0;
    CHECK(hv_win_msi_map_range(2071u, HV_WIN_MSI_PCIE_SPI_COUNT, "apcie0", &pcie_spi) == 0);
    CHECK(pcie_spi == 512u);
    CHECK(hv_win_msi_map_platform_irq(HV_WIN_T8112_AGX0_AIC_IRQ, HV_WIN_PLAT_AGX0_SPI, "agx0") == 0);
    CHECK(hv_win_msi_map_platform_irq(HV_WIN_T8112_GFX_ASC_AIC_IRQ, HV_WIN_PLAT_GFX_ASC_SPI,
                                      "gfx-asc") == 0);
    /* Idempotent re-registration succeeds */
    CHECK(hv_win_msi_map_platform_irq(HV_WIN_T8112_GFX_ASC_AIC_IRQ, HV_WIN_PLAT_GFX_ASC_SPI,
                                      "gfx-asc") == 0);
    /* Conflicting AIC IRQ on occupied SPI 718 is rejected */
    CHECK(hv_win_msi_map_platform_irq(711u, HV_WIN_PLAT_GFX_ASC_SPI, "conflict") < 0);

    /* 3. Exact forward/inverse lookup & zero aliasing/collision */
    CHECK(hv_win_msi_aic_to_guest(712u) == 718u);
    CHECK(hv_win_msi_guest_to_aic(718u) == 712u);
    CHECK(hv_win_msi_guest_to_aic(712u) == 0u); /* raw SPI 712 cannot alias remapped AIC 712 */
    CHECK(hv_win_msi_aic_to_guest(697u) == 714u);
    CHECK(hv_win_msi_guest_to_aic(714u) == 697u);
    CHECK(hv_win_msi_guest_to_aic(HV_WIN_PLAT_VUART0_SPI) == HV_WIN_PLAT_VUART0_SPI);
    CHECK(hv_win_msi_guest_to_aic(703u) == 2071u + (703u - 512u));
    CHECK(hv_win_msi_is_translated_spi(718u));
    CHECK(!hv_win_msi_is_translated_spi(HV_WIN_PLAT_VUART0_SPI));

    /* 4. End-to-end vGIC enable -> physical AIC 712 unmask -> deliver -> IAR1=718 -> EOIR1 */
    u64 en = 1ULL << (718u % 32u);
    g_hw.mask_log_len = 0;
    CHECK(gicd_rw(GICD_ISENABLER0 + (718u / 32u) * 4u, &en, true, 2));
    CHECK(g_hw.mask_log_len == 1u);
    CHECK(g_hw.mask_log[0].aic_irq == 712u && !g_hw.mask_log[0].masked);

    hv_win_vgic_deliver_aic_irq(0, 712u);
    CHECK(hv_win_vgic_do_iar1(0) == 718u);
    hv_win_vgic_do_eoir1(0, 718u);
}

/* ============================================================================
 * Mock EL2 backend & Suites 30-32: Phase-2 M2 G14G "AGG1" Handoff, 6 Normal-WB
 * Carveouts, HV_WIN_HVC_AGX_INFO (0xC6000034), HV_WIN_HVC_AGX_PS_GFX (0xC6000035)
 * ============================================================================ */

struct mock_agx_map_rec {
    u64 ipa;
    u64 pa;
    u64 size;
};

struct mock_agx_env {
    struct mock_agx_map_rec wb_maps[16];
    u32 wb_map_count;
    u64 hook_ipa;
    u64 hook_size;
    u32 hook_count;
    u32 alloc_count;
    u32 cache_clean_count;
    size_t cache_clean_bytes;
    u64 next_alloc_pa;
    u8 backing[0x24000];
    u64 ram_start;
    u64 ram_end;
    u32 ps_gfx_reg;
    u32 ps_gfx_set_count;
    u32 ps_gfx_auto_enable_count;
    u8 ps_gfx_modes[16];
    bool ps_gfx_fail_set;
    bool fill_zero_placeholder;
};

static struct mock_agx_env g_agx_mock;

static int mock_agx_map_wb(u64 ipa, u64 pa, u64 size)
{
    if (g_agx_mock.wb_map_count >= 16u)
        return -1;
    g_agx_mock.wb_maps[g_agx_mock.wb_map_count].ipa = ipa;
    g_agx_mock.wb_maps[g_agx_mock.wb_map_count].pa = pa;
    g_agx_mock.wb_maps[g_agx_mock.wb_map_count].size = size;
    g_agx_mock.wb_map_count++;
    return 0;
}

static int mock_agx_map_hook(u64 ipa, u64 size)
{
    g_agx_mock.hook_ipa = ipa;
    g_agx_mock.hook_size = size;
    g_agx_mock.hook_count++;
    return 0;
}

static bool mock_agx_is_ram(u64 ipa)
{
    return ipa >= g_agx_mock.ram_start && ipa < g_agx_mock.ram_end;
}

static u64 mock_agx_alloc_reserved(size_t size, void **va_out)
{
    if (size > sizeof(g_agx_mock.backing))
        return 0ULL;
    g_agx_mock.alloc_count++;
    if (va_out)
        *va_out = g_agx_mock.backing;
    return g_agx_mock.next_alloc_pa;
}

static void mock_agx_cache_clean(void *va, size_t size)
{
    (void)va;
    g_agx_mock.cache_clean_count++;
    g_agx_mock.cache_clean_bytes = size;
}

static int mock_agx_query_sizes(u32 *maj, u32 *min, u32 os_fw[3], size_t *a_sz, size_t *b_sz,
                                size_t *g_sz)
{
    *maj = HV_WIN_AGX_T8112_FW_MAJ;
    *min = HV_WIN_AGX_T8112_FW_MIN;
    os_fw[0] = 13u;
    os_fw[1] = 5u;
    os_fw[2] = 0u;
    *a_sz = HV_WIN_AGX_T8112_HWDATA_A_SIZE;
    *b_sz = HV_WIN_AGX_T8112_HWDATA_B_SIZE;
    *g_sz = HV_WIN_AGX_T8112_GLOBALS_SIZE;
    return 0;
}

static int mock_agx_fill_initdata(void *a, size_t a_cap, void *b, size_t b_cap, void *g,
                                  size_t g_cap, struct hv_win_agx_initdata_meta *meta)
{
    CHECK(a_cap >= HV_WIN_AGX_T8112_HWDATA_A_SIZE);
    CHECK(b_cap >= HV_WIN_AGX_T8112_HWDATA_B_SIZE);
    CHECK(g_cap >= HV_WIN_AGX_T8112_GLOBALS_SIZE);

    if (!g_agx_mock.fill_zero_placeholder) {
        u8 *pa = (u8 *)a;
        u8 *pb = (u8 *)b;
        u8 *pg = (u8 *)g;
        for (size_t i = 0; i < HV_WIN_AGX_T8112_HWDATA_A_SIZE; i++)
            pa[i] = (u8)((i * 7u + 0x11u) & 0xFFu);
        for (size_t i = 0; i < HV_WIN_AGX_T8112_HWDATA_B_SIZE; i++)
            pb[i] = (u8)((i * 13u + 0x22u) & 0xFFu);
        for (size_t i = 0; i < HV_WIN_AGX_T8112_GLOBALS_SIZE; i++)
            pg[i] = (u8)((i * 29u + 0x33u) & 0xFFu);
    }

    meta->compat_maj = 13u;
    meta->compat_min = 5u;
    meta->os_fw[0] = 13u;
    meta->os_fw[1] = 5u;
    meta->os_fw[2] = 0u;
    meta->gpu_rev_id = 3u;     /* B0 */
    meta->hw_core_mask = 0x1fdu; /* Live 8-core M2 Mac14,2 */
    meta->active_cores = 8u;
    meta->data_a_size = HV_WIN_AGX_T8112_HWDATA_A_SIZE;
    meta->data_b_size = HV_WIN_AGX_T8112_HWDATA_B_SIZE;
    meta->globals_size = HV_WIN_AGX_T8112_GLOBALS_SIZE;
    return 0;
}

static u32 mock_agx_ps_gfx_read(u64 pa)
{
    CHECK(pa == HV_WIN_AGX_T8112_PS_GFX_PA);
    return g_agx_mock.ps_gfx_reg;
}

static int mock_agx_ps_gfx_set_mode(u64 pa, u8 target_mode)
{
    CHECK(pa == HV_WIN_AGX_T8112_PS_GFX_PA);
    if (g_agx_mock.ps_gfx_set_count < 16u)
        g_agx_mock.ps_gfx_modes[g_agx_mock.ps_gfx_set_count] = target_mode;
    g_agx_mock.ps_gfx_set_count++;
    if (g_agx_mock.ps_gfx_fail_set)
        return -1;
    g_agx_mock.ps_gfx_reg = ((u32)(target_mode & 0xFu) << 4) | (u32)(target_mode & 0xFu);
    return 0;
}

static void mock_agx_ps_gfx_set_auto_enable(u64 pa)
{
    CHECK(pa == HV_WIN_AGX_T8112_PS_GFX_PA);
    g_agx_mock.ps_gfx_auto_enable_count++;
    g_agx_mock.ps_gfx_reg |= HV_WIN_AGX_PMGR_AUTO_ENABLE;
}

static const struct hv_win_agx_ops g_mock_agx_ops = {
    .map_normal_wb = mock_agx_map_wb,
    .map_mmio_hook = mock_agx_map_hook,
    .is_ram_mapped = mock_agx_is_ram,
    .alloc_reserved = mock_agx_alloc_reserved,
    .cache_clean = mock_agx_cache_clean,
    .query_initdata_sizes = mock_agx_query_sizes,
    .fill_initdata = mock_agx_fill_initdata,
    .ps_gfx_read = mock_agx_ps_gfx_read,
    .ps_gfx_set_mode = mock_agx_ps_gfx_set_mode,
    .ps_gfx_set_auto_enable = mock_agx_ps_gfx_set_auto_enable,
};

static struct hv_win_agx_prepare_cfg make_mac14_2_g14g_cfg(bool hook)
{
    struct hv_win_agx_prepare_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.chip_id = HV_WIN_AGX_T8112_CHIP_ID;
    cfg.pa_bits = 36u;
    cfg.min_dram_pa = HV_WIN_AGX_MIN_DRAM_PA;
    cfg.sgx_spi = HV_WIN_PLAT_AGX0_SPI;
    cfg.gfx_asc_spi = HV_WIN_PLAT_GFX_ASC_SPI;
    cfg.sgx_mmio_base = 0x204000000ULL;
    cfg.sgx_mmio_size = 0x4000000ULL;
    cfg.gfx_asc_mmio_base = 0x206400000ULL;
    cfg.gfx_asc_mmio_size = 0x6c000ULL;
    cfg.ps_gfx_pa = HV_WIN_AGX_T8112_PS_GFX_PA;
    cfg.install_ps_gfx_hook = hook;
    /* Verified live Mac14,2 ADT /arm-io/sgx UAT carveouts */
    cfg.iboot.ttbs_base = 0xbfffb8000ULL;
    cfg.iboot.ttbs_size = 0x4000ULL;
    cfg.iboot.pagetables_base = 0xbfff78000ULL;
    cfg.iboot.pagetables_size = 0x40000ULL;
    cfg.iboot.handoff_base = 0xbfff70000ULL;
    cfg.iboot.handoff_size = 0x4000ULL;
    return cfg;
}

static void test_agx_g14g_agg1_stamp_and_info_header_abi(void)
{
    /* 1. Flag bit 12 isolation & ABI sizes */
    CHECK(HV_WIN_FLAG_AGX_WDDM == 0x1000ULL);
    CHECK((HV_WIN_FLAG_AGX_WDDM & HV_WIN_FLAGS_DEFAULT_L4) == 0ULL);
    CHECK((HV_WIN_FLAG_AGX_WDDM & HV_WIN_FLAG_AGX) == 0ULL);
    CHECK((HV_WIN_FLAG_AGX_WDDM & HV_WIN_AWFL_OPTIN_MASK) == 0ULL);
    CHECK(HV_WIN_AGX_HANDOFF_SIGNATURE == 0x31474741u);
    CHECK(sizeof(struct hv_win_agx_handoff_stamp_v1) == 160u);
    CHECK(sizeof(struct hv_win_agx_carveout_desc) == 24u);
    CHECK(sizeof(struct hv_win_agx_handoff_info_v1) == 400u);

    /* 2. IEEE 802.3 zlib CRC32 golden test vector ("123456789" -> 0xCBF43926) */
    CHECK(hv_win_agx_crc32("123456789", 9u) == 0xCBF43926u);
    CHECK(hv_win_agx_crc32(NULL, 4u) == 0u);

    /* 3. Exact G14G V13.5 stamp offsets & payload-overlap guard */
    CHECK(hv_win_agx_stamp_offset(HV_WIN_AGX_T8112_HWDATA_A_MAP, HV_WIN_AGX_T8112_HWDATA_A_SIZE) ==
          0x7f60u);
    CHECK(hv_win_agx_stamp_offset(HV_WIN_AGX_T8112_HWDATA_B_MAP, HV_WIN_AGX_T8112_HWDATA_B_SIZE) ==
          0x3f60u);
    CHECK(hv_win_agx_stamp_offset(HV_WIN_AGX_T8112_GLOBALS_MAP, HV_WIN_AGX_T8112_GLOBALS_SIZE) ==
          0x13f60u);
    CHECK(hv_win_agx_stamp_offset(0x4000u, 0u) == 0u);
    CHECK(hv_win_agx_stamp_offset(0x4000u, 0x3f61u) == 0u);
    CHECK(hv_win_agx_stamp_offset(0x80u, 0x10u) == 0u);

    /* 4. Stamp generation & Glass-compatible validation gate (pass + negative cases) */
    static u8 buf_a[HV_WIN_AGX_T8112_HWDATA_A_MAP];
    static u8 buf_b[HV_WIN_AGX_T8112_HWDATA_B_MAP];
    static u8 buf_g[HV_WIN_AGX_T8112_GLOBALS_MAP];
    memset(buf_a, 0, sizeof(buf_a));
    memset(buf_b, 0, sizeof(buf_b));
    memset(buf_g, 0, sizeof(buf_g));

    struct hv_win_agx_handoff_stamp_v1 tmpl;
    memset(&tmpl, 0, sizeof(tmpl));
    tmpl.chip_id = HV_WIN_AGX_T8112_CHIP_ID;
    tmpl.gpu_gen = HV_WIN_AGX_T8112_GPU_GEN;
    tmpl.gpu_variant = HV_WIN_AGX_T8112_GPU_VARIANT;
    tmpl.gpu_core = HV_WIN_AGX_T8112_GPU_CORE;
    tmpl.gpu_rev_id = 3u;
    tmpl.num_cores = 8u;
    tmpl.firmware_compat_maj = 13u;
    tmpl.firmware_compat_min = 5u;
    tmpl.builder_arm = HV_WIN_AGX_BUILDER_G14_V13_5;
    tmpl.os_firmware_0 = 13u;
    tmpl.os_firmware_1 = 5u;
    tmpl.hwdata_a_size = HV_WIN_AGX_T8112_HWDATA_A_SIZE;
    tmpl.hwdata_b_size = HV_WIN_AGX_T8112_HWDATA_B_SIZE;
    tmpl.globals_size = HV_WIN_AGX_T8112_GLOBALS_SIZE;
    tmpl.hwdata_a_map_size = HV_WIN_AGX_T8112_HWDATA_A_MAP;
    tmpl.hwdata_b_map_size = HV_WIN_AGX_T8112_HWDATA_B_MAP;
    tmpl.globals_map_size = HV_WIN_AGX_T8112_GLOBALS_MAP;
    tmpl.reservation_base = 0xbde540000ULL;
    tmpl.reservation_size = 0x24000ULL;
    tmpl.hwdata_a_base = 0xbde544000ULL;
    tmpl.hwdata_b_base = 0xbde54c000ULL;
    tmpl.globals_base = 0xbde550000ULL;

    /* All-zero placeholder must be refused by BOTH stamper and validator */
    CHECK(hv_win_agx_stamp_apertures(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                     sizeof(buf_g), &tmpl, NULL) ==
          HV_WIN_AGX_HANDOFF_ERR_PLACEHOLDER);
    CHECK(hv_win_agx_validate_g14g_handoff(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                           sizeof(buf_g), NULL) ==
          HV_WIN_AGX_HANDOFF_ERR_PLACEHOLDER);

    /* Populate non-zero payloads, stamp, and verify */
    buf_a[0] = 0xA5u;
    buf_a[HV_WIN_AGX_T8112_HWDATA_A_SIZE - 1u] = 0x5Au;
    buf_b[0] = 0x3Cu;
    buf_g[0] = 0xC3u;

    struct hv_win_agx_handoff_stamp_v1 master, verified;
    CHECK(hv_win_agx_stamp_apertures(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                     sizeof(buf_g), &tmpl, &master) == HV_WIN_AGX_HANDOFF_OK);
    CHECK(hv_win_agx_validate_g14g_handoff(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                           sizeof(buf_g), &verified) == HV_WIN_AGX_HANDOFF_OK);
    CHECK(memcmp(&master, &verified, sizeof(master)) == 0);
    CHECK(verified.signature == HV_WIN_AGX_HANDOFF_SIGNATURE);
    CHECK(verified.builder_arm == HV_WIN_AGX_BUILDER_G14_V13_5);
    CHECK(verified.chip_id == 0x8112u && verified.gpu_variant == 'G' && verified.gpu_core == 15u);

    /* Wrong map size -> ERR_ARGUMENT */
    CHECK(hv_win_agx_validate_g14g_handoff(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                           0x18000u, NULL) == HV_WIN_AGX_HANDOFF_ERR_ARGUMENT);

    /* 1-bit payload corruption -> ERR_CONTENT */
    buf_a[17] ^= 0x01u;
    CHECK(hv_win_agx_validate_g14g_handoff(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                           sizeof(buf_g), NULL) == HV_WIN_AGX_HANDOFF_ERR_CONTENT);
    buf_a[17] ^= 0x01u;

    /* 1-bit stamp corruption -> ERR_STAMP */
    buf_b[0x3f60u + 156u] ^= 0x80u;
    CHECK(hv_win_agx_validate_g14g_handoff(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                           sizeof(buf_g), NULL) == HV_WIN_AGX_HANDOFF_ERR_STAMP);
    buf_b[0x3f60u + 156u] ^= 0x80u;

    /* Cross-aperture incoherence (different reservation_base in globals, validly re-CRC'd) */
    struct hv_win_agx_handoff_stamp_v1 sg;
    memcpy(&sg, buf_g + 0x13f60u, sizeof(sg));
    sg.reservation_base += 0x4000ULL;
    sg.stamp_crc32 = 0u;
    sg.stamp_crc32 = hv_win_agx_crc32(&sg, sizeof(sg));
    memcpy(buf_g + 0x13f60u, &sg, sizeof(sg));
    CHECK(hv_win_agx_validate_g14g_handoff(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                           sizeof(buf_g), NULL) ==
          HV_WIN_AGX_HANDOFF_ERR_INCOHERENT);

    /* Wrong variant (T6020 / G14X builder arm 5) -> ERR_VARIANT */
    struct hv_win_agx_handoff_stamp_v1 bad_var = tmpl;
    bad_var.chip_id = 0x6020u;
    bad_var.builder_arm = HV_WIN_AGX_BUILDER_G14X_V13_5;
    CHECK(hv_win_agx_stamp_apertures(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                     sizeof(buf_g), &bad_var, NULL) == HV_WIN_AGX_HANDOFF_OK);
    CHECK(hv_win_agx_validate_g14g_handoff(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b), buf_g,
                                           sizeof(buf_g), NULL) == HV_WIN_AGX_HANDOFF_ERR_VARIANT);
}

static void test_agx_g14g_carveouts_normal_wb_and_prepare(void)
{
    /* 1. Alignment, DRAM floor, PA-width, and wraparound checks */
    CHECK(hv_win_agx_carveout_valid(0xbfffb8000ULL, 0x4000ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(hv_win_agx_carveout_valid(0xbfff78000ULL, 0x40000ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(hv_win_agx_carveout_valid(0xbfff70000ULL, 0x4000ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(!hv_win_agx_carveout_valid(0xbfffb8004ULL, 0x4000ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(!hv_win_agx_carveout_valid(0xbfffb8000ULL, 0x421cULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(!hv_win_agx_carveout_valid(0ULL, 0x4000ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(!hv_win_agx_carveout_valid(0xbfffb8000ULL, 0ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    /* Never allow MMIO addresses (< 0x800000000) to be mapped as Normal-WB DRAM carveouts */
    CHECK(!hv_win_agx_carveout_valid(0x204000000ULL, 0x4000ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(!hv_win_agx_carveout_valid(0x23b700000ULL, 0x4000ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    /* PA-width ceiling check (36-bit vs 42-bit) */
    CHECK(!hv_win_agx_carveout_valid(0x1000000000ULL, 0x4000ULL, 36u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(hv_win_agx_carveout_valid(0x1000000000ULL, 0x4000ULL, 42u, HV_WIN_AGX_MIN_DRAM_PA));
    CHECK(!hv_win_agx_carveout_valid(0xFFFFFFFFFFFFC000ULL, 0x8000ULL, 52u, 0ULL));

    /* 2. Disjointness checks */
    struct hv_win_agx_carveout_desc d[3];
    memset(d, 0, sizeof(d));
    d[0].phys_base = 0xbfff70000ULL;
    d[0].map_size = 0x4000ULL;
    d[1].phys_base = 0xbfff78000ULL;
    d[1].map_size = 0x40000ULL;
    d[2].phys_base = 0xbfffb8000ULL;
    d[2].map_size = 0x4000ULL;
    CHECK(hv_win_agx_carveouts_disjoint(d, 3u));
    d[0].map_size = 0x10000ULL; /* Overlaps d[1] at 0xbfff78000 */
    CHECK(!hv_win_agx_carveouts_disjoint(d, 3u));

    /* 3. Legacy HV_WIN_FLAG_AGX standalone 3-UAT Normal-WB mapping leaves WDDM ready=false */
    memset(&g_agx_mock, 0, sizeof(g_agx_mock));
    hv_win_agx_reset();
    hv_win_agx_set_ops(&g_mock_agx_ops);
    struct hv_win_agx_prepare_cfg cfg = make_mac14_2_g14g_cfg(true);
    CHECK(hv_win_agx_map_iboot_uat_carveouts(&cfg.iboot, 36u, HV_WIN_AGX_MIN_DRAM_PA) == 0);
    CHECK(g_agx_mock.wb_map_count == 3u);
    CHECK(g_agx_mock.wb_maps[0].ipa == 0xbfffb8000ULL && g_agx_mock.wb_maps[0].size == 0x4000ULL);
    CHECK(g_agx_mock.wb_maps[1].ipa == 0xbfff78000ULL && g_agx_mock.wb_maps[1].size == 0x40000ULL);
    CHECK(g_agx_mock.wb_maps[2].ipa == 0xbfff70000ULL && g_agx_mock.wb_maps[2].size == 0x4000ULL);
    CHECK(hv_win_agx_get_state()->iboot_mapped);
    CHECK(!hv_win_agx_get_state()->ready);

    /* 4. Refuse reservation colliding with guest usable RAM (is_ram_mapped guard) */
    g_agx_mock.ram_start = 0x810000000ULL;
    g_agx_mock.ram_end = 0xbc0000000ULL;
    g_agx_mock.next_alloc_pa = 0xbbff00000ULL; /* Inside guest usable RAM! */
    CHECK(hv_win_agx_prepare_g14g_with_cfg(&cfg) == -9);
    CHECK(!hv_win_agx_get_state()->ready);

    /* 5. Refuse reservation if Rust initdata produced all-zero placeholder */
    g_agx_mock.next_alloc_pa = 0xbde540000ULL; /* Clean top-of-RAM above shadow FB */
    g_agx_mock.fill_zero_placeholder = true;
    CHECK(hv_win_agx_prepare_g14g_with_cfg(&cfg) == -14);
    CHECK(!hv_win_agx_get_state()->ready);
    g_agx_mock.fill_zero_placeholder = false;

    /* 6. Full Phase-2 G14G V13.5 preparation: 6 Normal-WB carveouts + info page + ps_gfx hook */
    hv_win_agx_reset();
    g_agx_mock.wb_map_count = 0u;
    g_agx_mock.alloc_count = 0u;
    g_agx_mock.hook_count = 0u;
    g_agx_mock.cache_clean_count = 0u;
    g_agx_mock.ps_gfx_reg = 0xFFu;
    CHECK(hv_win_agx_prepare_g14g_with_cfg(&cfg) == 0);

    const struct hv_win_agx_state *st = hv_win_agx_get_state();
    CHECK(st->ready && st->iboot_mapped && st->ps_gfx_enabled && st->ps_gfx_hooked);
    CHECK(st->info_pa == 0xbde540000ULL);
    CHECK(st->reservation_size == 0x24000ULL);
    CHECK(g_agx_mock.alloc_count == 1u);
    CHECK(g_agx_mock.cache_clean_count == 1u && g_agx_mock.cache_clean_bytes == 0x24000u);
    /* All 6 GPU DRAM carveouts + 1 "AGG1" info page mapped Normal-WB (7 mappings total) */
    CHECK(g_agx_mock.wb_map_count == 7u);
    CHECK(g_agx_mock.wb_maps[0].ipa == 0xbfffb8000ULL && g_agx_mock.wb_maps[0].size == 0x4000ULL);
    CHECK(g_agx_mock.wb_maps[1].ipa == 0xbfff78000ULL && g_agx_mock.wb_maps[1].size == 0x40000ULL);
    CHECK(g_agx_mock.wb_maps[2].ipa == 0xbfff70000ULL && g_agx_mock.wb_maps[2].size == 0x4000ULL);
    CHECK(g_agx_mock.wb_maps[3].ipa == 0xbde544000ULL && g_agx_mock.wb_maps[3].size == 0x8000ULL);
    CHECK(g_agx_mock.wb_maps[4].ipa == 0xbde54c000ULL && g_agx_mock.wb_maps[4].size == 0x4000ULL);
    CHECK(g_agx_mock.wb_maps[5].ipa == 0xbde550000ULL && g_agx_mock.wb_maps[5].size == 0x14000ULL);
    CHECK(g_agx_mock.wb_maps[6].ipa == 0xbde540000ULL && g_agx_mock.wb_maps[6].size == 0x4000ULL);
    /* Guarded ps_gfx hook installed on 16 KiB PMGR page 0x23b700000 */
    CHECK(g_agx_mock.hook_count == 1u);
    CHECK(g_agx_mock.hook_ipa == HV_WIN_AGX_T8112_PS_GFX_PAGE_PA &&
          g_agx_mock.hook_size == HV_WIN_AGX_PAGE_SIZE);

    /* Validate "AGG1" info page written at backing[0] AND all 3 calibration apertures */
    struct hv_win_agx_handoff_info_v1 live_info;
    memcpy(&live_info, g_agx_mock.backing, sizeof(live_info));
    CHECK(hv_win_agx_validate_info_header(&live_info, 36u, HV_WIN_AGX_MIN_DRAM_PA) ==
          HV_WIN_AGX_HANDOFF_OK);
    CHECK(live_info.hw_core_mask == 0x1fdu && live_info.active_cores == 8u);
    CHECK(live_info.sgx_spi == 714u && live_info.gfx_asc_spi == 718u);
    CHECK(live_info.ps_gfx_pa == HV_WIN_AGX_T8112_PS_GFX_PA);
    CHECK(hv_win_agx_validate_g14g_handoff(g_agx_mock.backing + 0x4000u, 0x8000u,
                                           g_agx_mock.backing + 0xc000u, 0x4000u,
                                           g_agx_mock.backing + 0x10000u, 0x14000u, NULL) ==
          HV_WIN_AGX_HANDOFF_OK);

    /* 7. Warm re-entry idempotency: reuses reservation without leaking alloc_reserved() */
    hv_win_agx_disable_guest_access();
    CHECK(!hv_win_agx_get_state()->ready);
    g_agx_mock.wb_map_count = 0u;
    CHECK(hv_win_agx_prepare_g14g_with_cfg(&cfg) == 0);
    CHECK(g_agx_mock.alloc_count == 1u); /* Reused cached reservation! */
    CHECK(hv_win_agx_get_state()->info_pa == 0xbde540000ULL);
    CHECK(g_agx_mock.wb_map_count == 7u);

    hv_win_agx_set_ops(NULL);
    hv_win_agx_reset();
}

static void test_agx_hvc_info_ps_gfx_and_vmid_orthogonality(void)
{
    memset(&g_agx_mock, 0, sizeof(g_agx_mock));
    g_agx_mock.ram_start = 0x810000000ULL;
    g_agx_mock.ram_end = 0xbc0000000ULL;
    g_agx_mock.next_alloc_pa = 0xbde540000ULL;
    g_agx_mock.ps_gfx_reg = 0xFFu; /* ACTIVE */
    hv_win_agx_reset();
    hv_win_agx_set_ops(&g_mock_agx_ops);

    /* 1. Before prepare: both AGX HVCs report NOT_READY (-1) */
    u64 x0 = HV_WIN_HVC_AGX_INFO, x1 = HV_WIN_AGX_INFO_SUB_HEADER, x2 = 0ULL, x3 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_AGX_STATUS_NOT_READY && x1 == 0ULL && x2 == 0ULL && x3 == 0ULL);

    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = HV_WIN_AGX_PS_OP_QUERY;
    x2 = 0ULL;
    x3 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_AGX_STATUS_NOT_READY);

    /* 2. Prepare G14G V13.5 handoff and verify HV_WIN_HVC_AGX_INFO (0xC6000034) */
    struct hv_win_agx_prepare_cfg cfg = make_mac14_2_g14g_cfg(true);
    CHECK(hv_win_agx_prepare_g14g_with_cfg(&cfg) == 0);

    x0 = HV_WIN_HVC_AGX_INFO;
    x1 = HV_WIN_AGX_INFO_SUB_HEADER;
    x2 = 0ULL;
    x3 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_AGX_STATUS_OK);
    CHECK(x1 == 0xbde540000ULL);
    CHECK(x2 == HV_WIN_AGX_INFO_SIZE);
    CHECK((x3 >> 32) == HV_WIN_AGX_T8112_CHIP_ID);
    CHECK((x3 & (HV_WIN_AGX_INFO_FLAG_INITDATA_READY | HV_WIN_AGX_INFO_FLAG_CARVEOUTS_WB |
                 HV_WIN_AGX_INFO_FLAG_PS_GFX_HVC | HV_WIN_AGX_INFO_FLAG_PS_GFX_HOOKED)) ==
          (HV_WIN_AGX_INFO_FLAG_INITDATA_READY | HV_WIN_AGX_INFO_FLAG_CARVEOUTS_WB |
           HV_WIN_AGX_INFO_FLAG_PS_GFX_HVC | HV_WIN_AGX_INFO_FLAG_PS_GFX_HOOKED));

    /* Query all 6 carveouts via HV_WIN_AGX_INFO_SUB_CARVEOUT */
    static const u64 exp_pa[6] = {
        0xbfffb8000ULL, 0xbfff78000ULL, 0xbfff70000ULL,
        0xbde544000ULL, 0xbde54c000ULL, 0xbde550000ULL,
    };
    static const u64 exp_sz[6] = {
        0x4000ULL, 0x40000ULL, 0x4000ULL, 0x8000ULL, 0x4000ULL, 0x14000ULL,
    };
    static const u32 exp_pay[6] = {
        0u, 0u, 0u,
        HV_WIN_AGX_T8112_HWDATA_A_SIZE, HV_WIN_AGX_T8112_HWDATA_B_SIZE,
        HV_WIN_AGX_T8112_GLOBALS_SIZE,
    };
    for (u32 i = 0u; i < HV_WIN_AGX_CARVEOUT_COUNT; i++) {
        x0 = HV_WIN_HVC_AGX_INFO;
        x1 = HV_WIN_AGX_INFO_SUB_CARVEOUT;
        x2 = (u64)i;
        x3 = 0ULL;
        CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
        CHECK(x0 == HV_WIN_AGX_STATUS_OK);
        CHECK(x1 == exp_pa[i] && x2 == exp_sz[i]);
        CHECK((u32)(x3 >> 32) == exp_pay[i]);
        CHECK((x3 & HV_WIN_AGX_CARVEOUT_FLAG_NORMAL_WB) != 0ULL);
        CHECK((x3 & HV_WIN_AGX_CARVEOUT_FLAG_MAPPED_S2) != 0ULL);
    }

    /* Out-of-bounds carveout & bad subfunc rejected */
    x0 = HV_WIN_HVC_AGX_INFO;
    x1 = HV_WIN_AGX_INFO_SUB_CARVEOUT;
    x2 = 6ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3) && x0 == HV_WIN_AGX_STATUS_INVALID_ARG);
    x0 = HV_WIN_HVC_AGX_INFO;
    x1 = 99ULL;
    x2 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3) && x0 == HV_WIN_AGX_STATUS_INVALID_ARG);

    /* 3. Verify HV_WIN_HVC_AGX_PS_GFX (0xC6000035): QUERY / OFF / CLKGATE / ON / RESET / errors */
    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = HV_WIN_AGX_PS_OP_QUERY;
    x2 = 0ULL;
    x3 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_AGX_STATUS_OK && x1 == 0xFFULL && x2 == HV_WIN_AGX_T8112_PS_GFX_PA &&
          x3 == 0xFULL);

    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = HV_WIN_AGX_PS_OP_POWER_OFF;
    x2 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_AGX_STATUS_OK && x1 == 0x00ULL && x3 == 0x0ULL);

    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = HV_WIN_AGX_PS_OP_CLKGATE;
    x2 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_AGX_STATUS_OK && x1 == 0x44ULL && x3 == 0x4ULL);

    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = HV_WIN_AGX_PS_OP_POWER_ON;
    x2 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_AGX_STATUS_OK && x1 == 0xFFULL && x3 == 0xFULL);

    g_agx_mock.ps_gfx_set_count = 0u;
    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = HV_WIN_AGX_PS_OP_RESET;
    x2 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
    CHECK(x0 == HV_WIN_AGX_STATUS_OK && x1 == 0xFFULL && x3 == 0xFULL);
    CHECK(g_agx_mock.ps_gfx_set_count == 2u);
    CHECK(g_agx_mock.ps_gfx_modes[0] == HV_WIN_AGX_PMGR_PS_PWRGATE);
    CHECK(g_agx_mock.ps_gfx_modes[1] == HV_WIN_AGX_PMGR_PS_ACTIVE);

    /* Non-zero reserved x2 flags and invalid op rejected without touching hardware */
    u32 sets_before = g_agx_mock.ps_gfx_set_count;
    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = HV_WIN_AGX_PS_OP_POWER_OFF;
    x2 = 1ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3) && x0 == HV_WIN_AGX_STATUS_INVALID_ARG);
    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = 7ULL;
    x2 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3) && x0 == HV_WIN_AGX_STATUS_INVALID_ARG);
    CHECK(g_agx_mock.ps_gfx_set_count == sets_before);

    /* Hardware timeout propagates HV_WIN_AGX_STATUS_IO_ERR (-3) */
    g_agx_mock.ps_gfx_fail_set = true;
    x0 = HV_WIN_HVC_AGX_PS_GFX;
    x1 = HV_WIN_AGX_PS_OP_POWER_OFF;
    x2 = 0ULL;
    CHECK(hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3) && x0 == HV_WIN_AGX_STATUS_IO_ERR);
    g_agx_mock.ps_gfx_fail_set = false;

    /* 4. Guarded ps_gfx MMIO hook: ONLY 0x23b700430 responds; unrelated PMGR domains blocked */
    u64 v = 0xDEADBEEFULL;
    CHECK(hv_win_agx_ps_gfx_mmio_access(0x23b7001b0ULL, &v, false, 2) && v == 0ULL);
    u64 blocked_before = hv_win_agx_get_state()->ps_gfx_blocked_writes;
    sets_before = g_agx_mock.ps_gfx_set_count;
    v = 0ULL;
    CHECK(hv_win_agx_ps_gfx_mmio_access(0x23b700000ULL, &v, true, 2));
    CHECK(hv_win_agx_ps_gfx_mmio_access(0x23b7001b0ULL, &v, true, 2)); /* ps_sio_busif */
    CHECK(hv_win_agx_ps_gfx_mmio_access(0x23b700428ULL, &v, true, 2));
    CHECK(hv_win_agx_ps_gfx_mmio_access(0x23b700434ULL, &v, true, 2));
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 3)); /* 64b refused */
    v = 0x5ULL; /* Invalid PMGR mode refused */
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    CHECK(hv_win_agx_get_state()->ps_gfx_blocked_writes == blocked_before + 6ULL);
    CHECK(g_agx_mock.ps_gfx_set_count == sets_before);

    /* Valid 32-bit write to exact ps_gfx PA succeeds (including ACTIVE | PMGR_AUTO_ENABLE BIT(28)) */
    v = 0x0ULL;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, false, 2) && v == 0x00ULL);
    v = 0xFULL;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, false, 2) && v == 0xFFULL);

    /* ACTIVE | BIT(28) (apple_pmgr_single_gpu_enable_auto) -> BIT(28) readback succeeds */
    u32 auto_before = g_agx_mock.ps_gfx_auto_enable_count;
    v = (u64)HV_WIN_AGX_PMGR_AUTO_ENABLE | 0xFFULL;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    CHECK(g_agx_mock.ps_gfx_auto_enable_count == auto_before + 1u);
    v = 0ULL;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, false, 2));
    CHECK((v & HV_WIN_AGX_PMGR_AUTO_ENABLE) != 0ULL && (v & 0xFFULL) == 0xFFULL);

    /* PWRGATE | BIT(28) must NOT set BIT(28) */
    v = (u64)HV_WIN_AGX_PMGR_AUTO_ENABLE | (u64)HV_WIN_AGX_PMGR_PS_PWRGATE;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, false, 2) && v == 0x00ULL);
    CHECK(g_agx_mock.ps_gfx_auto_enable_count == auto_before + 1u);

    /* RESET (BIT(31)) and DEV_DISABLE (BIT(10)) writes MUST remain blocked! */
    blocked_before = hv_win_agx_get_state()->ps_gfx_blocked_writes;
    sets_before = g_agx_mock.ps_gfx_set_count;
    v = (u64)HV_WIN_AGX_PMGR_RESET | (u64)HV_WIN_AGX_PMGR_PS_ACTIVE;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    v = (u64)HV_WIN_AGX_PMGR_RESET | (u64)HV_WIN_AGX_PMGR_AUTO_ENABLE |
        (u64)HV_WIN_AGX_PMGR_PS_ACTIVE;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    v = (u64)HV_WIN_AGX_PMGR_DEV_DISABLE | (u64)HV_WIN_AGX_PMGR_PS_ACTIVE;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    v = (u64)HV_WIN_AGX_PMGR_DEV_DISABLE | (u64)HV_WIN_AGX_PMGR_PS_PWRGATE;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    CHECK(hv_win_agx_get_state()->ps_gfx_blocked_writes == blocked_before + 4ULL);
    CHECK(g_agx_mock.ps_gfx_set_count == sets_before);
    CHECK(g_agx_mock.ps_gfx_reg == 0x00u);

    /* Restore ACTIVE | BIT(28) */
    v = (u64)HV_WIN_AGX_PMGR_AUTO_ENABLE | (u64)HV_WIN_AGX_PMGR_PS_ACTIVE;
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, true, 2));
    CHECK(hv_win_agx_ps_gfx_mmio_access(HV_WIN_AGX_T8112_PS_GFX_PA, &v, false, 2));
    CHECK((v & HV_WIN_AGX_PMGR_AUTO_ENABLE) != 0ULL && (v & 0xFFULL) == 0xFFULL);

    /* 5. Strict orthogonality with hv_win_vmid UAT TLBI HVCs (0xC6000010..13) */
    static const u64 other_hvcs[] = {
        HV_WIN_HVC_VMID_QUERY,   HV_WIN_HVC_VMID_QUERY_32, HV_WIN_HVC_UAT_TLBI_ASID,
        HV_WIN_HVC_UAT_TLBI_VA,  HV_WIN_HVC_UAT_TLBI_ALL,  HV_WIN_HVC_USB_RECYCLE,
        HV_WIN_HVC_USB_STATUS,   0xC6000000ULL,
    };
    for (size_t i = 0; i < sizeof(other_hvcs) / sizeof(other_hvcs[0]); i++) {
        x0 = other_hvcs[i];
        x1 = 0x11ULL;
        x2 = 0x22ULL;
        x3 = 0x33ULL;
        CHECK(!hv_win_agx_dispatch_hvc(&x0, &x1, &x2, &x3));
        CHECK(x0 == other_hvcs[i] && x1 == 0x11ULL && x2 == 0x22ULL && x3 == 0x33ULL);
    }

    x0 = HV_WIN_HVC_AGX_INFO;
    x1 = 0ULL;
    x2 = 0ULL;
    x3 = 0ULL;
    CHECK(!hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));
    x0 = HV_WIN_HVC_AGX_PS_GFX;
    CHECK(!hv_win_vmid_dispatch_hvc(&x0, &x1, &x2, &x3));

    hv_win_agx_set_ops(NULL);
    hv_win_agx_reset();
}

/* ============================================================================
 * Wave 32 Additive Unit Tests:
 *   33. Warm-reboot pristine iBoot GPU UAT carveout snapshot (288 KiB) + GFX-ASC quiesce
 *   34. Modern Standby S0ix HVC (0xC6000037) + CYC_OVRD deep-WFI + SMC IRQ 502/999 + GED0 716
 *   35. EL2 CPPC v3 4 KiB Dynamic CPU Frequency Feedback Page (0xF4009000)
 *   36. AppleCamera Live 1080p ISP HVC (0xC6000036) & BAR3..6 ABI
 * ============================================================================ */

struct w32_agx_snap_env {
    u8 backing[0x24000];
    u8 ttbs[0x4000];
    u8 pt[0x40000];
    u8 handoff[0x4000];
    u8 snap[0x48000];
    u32 ps_gfx_reg;
    bool asc_running;
    u32 asc_stop_cnt;
    u32 asc_i2a_pending;
    u32 clear_auto_cnt;
    u32 cache_clean_cnt;
    u64 cache_clean_bytes;
};
static struct w32_agx_snap_env g_w32_agx;

static int w32_agx_map_wb(u64 ipa, u64 pa, u64 size)
{
    (void)ipa;
    (void)pa;
    (void)size;
    return 0;
}
static int w32_agx_map_hook(u64 ipa, u64 size)
{
    (void)ipa;
    (void)size;
    return 0;
}
static bool w32_agx_is_ram(u64 ipa)
{
    (void)ipa;
    return false;
}
static u64 w32_agx_alloc_res(size_t size, void **va_out)
{
    if (size > sizeof(g_w32_agx.backing))
        return 0ULL;
    if (va_out)
        *va_out = g_w32_agx.backing;
    return 0xbde540000ULL;
}
static void w32_agx_cache_clean(void *va, size_t size)
{
    (void)va;
    g_w32_agx.cache_clean_cnt++;
    g_w32_agx.cache_clean_bytes += size;
}
static int w32_agx_query_sizes(u32 *maj, u32 *min, u32 os_fw[3], size_t *a, size_t *b, size_t *g)
{
    *maj = HV_WIN_AGX_T8112_FW_MAJ;
    *min = HV_WIN_AGX_T8112_FW_MIN;
    os_fw[0] = 13u;
    os_fw[1] = 5u;
    os_fw[2] = 0u;
    *a = HV_WIN_AGX_T8112_HWDATA_A_SIZE;
    *b = HV_WIN_AGX_T8112_HWDATA_B_SIZE;
    *g = HV_WIN_AGX_T8112_GLOBALS_SIZE;
    return 0;
}
static int w32_agx_fill_initdata(void *a, size_t ac, void *b, size_t bc, void *g, size_t gc,
                                 struct hv_win_agx_initdata_meta *m)
{
    (void)ac;
    (void)bc;
    (void)gc;
    memset(a, 0xA5, HV_WIN_AGX_T8112_HWDATA_A_SIZE);
    memset(b, 0x5A, HV_WIN_AGX_T8112_HWDATA_B_SIZE);
    memset(g, 0x3C, HV_WIN_AGX_T8112_GLOBALS_SIZE);
    m->compat_maj = 13u;
    m->compat_min = 5u;
    m->os_fw[0] = 13u;
    m->os_fw[1] = 5u;
    m->os_fw[2] = 0u;
    m->gpu_rev_id = 3u;
    m->hw_core_mask = 0x1fdu;
    m->active_cores = 8u;
    m->data_a_size = HV_WIN_AGX_T8112_HWDATA_A_SIZE;
    m->data_b_size = HV_WIN_AGX_T8112_HWDATA_B_SIZE;
    m->globals_size = HV_WIN_AGX_T8112_GLOBALS_SIZE;
    return 0;
}
static u32 w32_agx_ps_read(u64 pa)
{
    (void)pa;
    return g_w32_agx.ps_gfx_reg;
}
static int w32_agx_ps_set(u64 pa, u8 mode)
{
    (void)pa;
    g_w32_agx.ps_gfx_reg = ((u32)(mode & 0xFu) << 4) | (u32)(mode & 0xFu);
    return 0;
}
static void w32_agx_ps_auto_set(u64 pa)
{
    (void)pa;
    g_w32_agx.ps_gfx_reg |= HV_WIN_AGX_PMGR_AUTO_ENABLE;
}
static void *w32_agx_alloc_snap(size_t size)
{
    return (size <= sizeof(g_w32_agx.snap)) ? g_w32_agx.snap : NULL;
}
static void *w32_agx_phys_to_va(u64 pa)
{
    if (pa == 0xbfffb8000ULL)
        return g_w32_agx.ttbs;
    if (pa == 0xbfff78000ULL)
        return g_w32_agx.pt;
    if (pa == 0xbfff70000ULL)
        return g_w32_agx.handoff;
    return NULL;
}
static bool w32_agx_asc_running(u64 base)
{
    CHECK(base == HV_WIN_AGX_T8112_GFX_ASC_MMIO_PA);
    return g_w32_agx.asc_running;
}
static u32 w32_agx_asc_stop(u64 base)
{
    CHECK(base == HV_WIN_AGX_T8112_GFX_ASC_MMIO_PA);
    g_w32_agx.asc_running = false;
    g_w32_agx.asc_stop_cnt++;
    u32 d = g_w32_agx.asc_i2a_pending;
    g_w32_agx.asc_i2a_pending = 0u;
    return d;
}
static void w32_agx_ps_auto_clear(u64 pa)
{
    CHECK(pa == HV_WIN_AGX_T8112_PS_GFX_PA);
    g_w32_agx.clear_auto_cnt++;
    g_w32_agx.ps_gfx_reg &= ~HV_WIN_AGX_PMGR_AUTO_ENABLE;
}

static void test_agx_warm_reboot_pristine_uat_snapshot(void)
{
    memset(&g_w32_agx, 0, sizeof(g_w32_agx));
    g_w32_agx.ps_gfx_reg = 0xFFu;
    for (size_t i = 0; i < sizeof(g_w32_agx.ttbs); i++)
        g_w32_agx.ttbs[i] = (u8)((i * 5u + 1u) & 0xFFu);
    for (size_t i = 0; i < sizeof(g_w32_agx.pt); i++)
        g_w32_agx.pt[i] = (u8)((i * 11u + 2u) & 0xFFu);
    for (size_t i = 0; i < sizeof(g_w32_agx.handoff); i++)
        g_w32_agx.handoff[i] = (u8)((i * 17u + 3u) & 0xFFu);

    u32 crc_ttbs = hv_win_agx_crc32(g_w32_agx.ttbs, sizeof(g_w32_agx.ttbs));
    u32 crc_pt = hv_win_agx_crc32(g_w32_agx.pt, sizeof(g_w32_agx.pt));
    u32 crc_ho = hv_win_agx_crc32(g_w32_agx.handoff, sizeof(g_w32_agx.handoff));

    struct hv_win_agx_ops ops = {
        .map_normal_wb = w32_agx_map_wb,
        .map_mmio_hook = w32_agx_map_hook,
        .is_ram_mapped = w32_agx_is_ram,
        .alloc_reserved = w32_agx_alloc_res,
        .cache_clean = w32_agx_cache_clean,
        .query_initdata_sizes = w32_agx_query_sizes,
        .fill_initdata = w32_agx_fill_initdata,
        .ps_gfx_read = w32_agx_ps_read,
        .ps_gfx_set_mode = w32_agx_ps_set,
        .ps_gfx_set_auto_enable = w32_agx_ps_auto_set,
        .alloc_snapshot = w32_agx_alloc_snap,
        .phys_to_va = w32_agx_phys_to_va,
        .gfx_asc_is_running = w32_agx_asc_running,
        .gfx_asc_stop_and_drain = w32_agx_asc_stop,
        .ps_gfx_clear_auto_enable = w32_agx_ps_auto_clear,
    };

    struct hv_win_agx_prepare_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.chip_id = HV_WIN_AGX_T8112_CHIP_ID;
    cfg.pa_bits = 36u;
    cfg.min_dram_pa = HV_WIN_AGX_MIN_DRAM_PA;
    cfg.sgx_spi = HV_WIN_PLAT_AGX0_SPI;
    cfg.gfx_asc_spi = HV_WIN_PLAT_GFX_ASC_SPI;
    cfg.sgx_mmio_base = 0x204000000ULL;
    cfg.sgx_mmio_size = 0x4000000ULL;
    cfg.gfx_asc_mmio_base = HV_WIN_AGX_T8112_GFX_ASC_MMIO_PA;
    cfg.gfx_asc_mmio_size = 0x6c000ULL;
    cfg.ps_gfx_pa = HV_WIN_AGX_T8112_PS_GFX_PA;
    cfg.install_ps_gfx_hook = true;
    cfg.iboot.ttbs_base = 0xbfffb8000ULL;
    cfg.iboot.ttbs_size = 0x4000ULL;
    cfg.iboot.pagetables_base = 0xbfff78000ULL;
    cfg.iboot.pagetables_size = 0x40000ULL;
    cfg.iboot.handoff_base = 0xbfff70000ULL;
    cfg.iboot.handoff_size = 0x4000ULL;

    hv_win_agx_reset();
    hv_win_agx_set_ops(&ops);
    CHECK(hv_win_agx_prepare_g14g_with_cfg(&cfg) == 0);
    const struct hv_win_agx_state *st = hv_win_agx_get_state();
    CHECK(st->uat_snapshot_valid && st->uat_snapshot_size == 0x48000ULL);
    CHECK(st->uat_snapshot_restore_count == 0ULL);

    /* Dirty UAT carveouts + leave GFX-ASC running + set PMGR_AUTO_ENABLE */
    memset(g_w32_agx.ttbs, 0xFF, sizeof(g_w32_agx.ttbs));
    memset(g_w32_agx.pt, 0xAA, sizeof(g_w32_agx.pt));
    memset(g_w32_agx.handoff, 0x55, sizeof(g_w32_agx.handoff));
    g_w32_agx.asc_running = true;
    g_w32_agx.asc_i2a_pending = 5u;
    g_w32_agx.ps_gfx_reg = HV_WIN_AGX_PMGR_AUTO_ENABLE | 0xFFu;

    hv_win_agx_disable_guest_access();
    CHECK(st->uat_snapshot_valid && !st->ready);

    u32 cc_before = g_w32_agx.cache_clean_cnt;
    CHECK(hv_win_agx_prepare_g14g_with_cfg(&cfg) == 0);
    CHECK(!g_w32_agx.asc_running && g_w32_agx.asc_stop_cnt == 1u);
    CHECK(g_w32_agx.asc_i2a_pending == 0u && st->gfx_asc_i2a_drained_total == 5ULL);
    CHECK((g_w32_agx.ps_gfx_reg & HV_WIN_AGX_PMGR_AUTO_ENABLE) == 0u);
    CHECK(st->uat_snapshot_restore_count == 1ULL);
    CHECK(g_w32_agx.cache_clean_cnt >= cc_before + 3u);
    CHECK(hv_win_agx_crc32(g_w32_agx.ttbs, sizeof(g_w32_agx.ttbs)) == crc_ttbs);
    CHECK(hv_win_agx_crc32(g_w32_agx.pt, sizeof(g_w32_agx.pt)) == crc_pt);
    CHECK(hv_win_agx_crc32(g_w32_agx.handoff, sizeof(g_w32_agx.handoff)) == crc_ho);

    hv_win_agx_set_ops(NULL);
    hv_win_agx_reset();
}

struct w32_sleep_env {
    u64 ticks;
    u64 freq;
    bool cyc_safe;
    bool standalone;
    u32 disp_bl;
    u32 kbd_bl;
    u32 lid_closed;
    bool panel_on;
    u32 tick_hz;
    u32 wdt_susp;
    u32 wdt_res;
    u32 xhci_susp;
    u32 xhci_res;
    bool smc_armed;
    u32 ged_evts;
    u32 ged_pulses;
};
static struct w32_sleep_env g_w32_slp;

static u64 w32_slp_ticks(void) { return g_w32_slp.ticks; }
static u64 w32_slp_freq(void) { return g_w32_slp.freq; }
static bool w32_slp_cyc(void) { return g_w32_slp.cyc_safe; }
static bool w32_slp_sa(void) { return g_w32_slp.standalone; }
static u32 w32_slp_get_bl(void) { return g_w32_slp.disp_bl; }
static void w32_slp_set_bl(u32 p) { g_w32_slp.disp_bl = p; }
static u32 w32_slp_get_kbd(void) { return g_w32_slp.kbd_bl; }
static void w32_slp_set_kbd(u32 l) { g_w32_slp.kbd_bl = l; }
static void w32_slp_panel(bool on) { g_w32_slp.panel_on = on; }
static void w32_slp_tick(u32 hz) { g_w32_slp.tick_hz = hz; }
static void w32_slp_wdt_s(void) { g_w32_slp.wdt_susp++; }
static void w32_slp_wdt_r(void) { g_w32_slp.wdt_res++; }
static void w32_slp_xhci_s(void) { g_w32_slp.xhci_susp++; }
static void w32_slp_xhci_r(void) { g_w32_slp.xhci_res++; }
static void w32_slp_smc(bool arm) { g_w32_slp.smc_armed = arm; }
static u32 w32_slp_lid(void) { return g_w32_slp.lid_closed; }
static void w32_slp_ged(u32 ev, bool clr)
{
    if (clr)
        g_w32_slp.lid_closed = 0u;
    g_w32_slp.ged_evts |= ev;
    g_w32_slp.ged_pulses++;
}

static void test_sleep_ctrl_hvc_deep_wfi_and_smc_irq502(void)
{
    CHECK(HV_PSCI_WAKE_IRQ_SMC == 502u);
    static const u32 t8112_smc[4] = {499u, 500u, 501u, 502u};
    static const u32 t6041_smc[4] = {996u, 997u, 998u, 999u};
    CHECK(hv_win_psci_select_smc_wake_irq(t8112_smc, 4u) == 502u);
    CHECK(hv_win_psci_select_smc_wake_irq(t6041_smc, 4u) == 999u);
    CHECK(!hv_win_psci_should_use_deep_wfi(true, false, HV_PSCI_WAIT_STANDBY, 1u));
    CHECK(!hv_win_psci_should_use_deep_wfi(true, false, HV_PSCI_WAIT_STANDBY, 2u));
    CHECK(hv_win_psci_should_use_deep_wfi(true, true, HV_PSCI_WAIT_STANDBY, 1u));
    CHECK(!hv_win_psci_should_use_deep_wfi(false, true, HV_PSCI_WAIT_SYSTEM, 2u));

    memset(&g_w32_slp, 0, sizeof(g_w32_slp));
    g_w32_slp.freq = 24000000ULL;
    g_w32_slp.ticks = 24000000ULL * 50ULL;
    g_w32_slp.cyc_safe = true;
    g_w32_slp.disp_bl = 80u;
    g_w32_slp.kbd_bl = 200u;
    g_w32_slp.panel_on = true;
    g_w32_slp.tick_hz = 240u;

    struct hv_win_sleep_ops sops = {
        .read_cntpct = w32_slp_ticks,
        .read_cntfrq = w32_slp_freq,
        .cyc_ovrd_safe = w32_slp_cyc,
        .is_standalone = w32_slp_sa,
        .get_display_bl = w32_slp_get_bl,
        .set_display_bl = w32_slp_set_bl,
        .get_kbd_bl = w32_slp_get_kbd,
        .set_kbd_bl = w32_slp_set_kbd,
        .set_panel_power = w32_slp_panel,
        .set_tick_hz = w32_slp_tick,
        .wdt_suspend = w32_slp_wdt_s,
        .wdt_resume = w32_slp_wdt_r,
        .xhci_suspend_soft = w32_slp_xhci_s,
        .xhci_resume_soft = w32_slp_xhci_r,
        .arm_smc_wake = w32_slp_smc,
        .get_lid_closed = w32_slp_lid,
        .inject_ged0_event = w32_slp_ged,
    };
    hv_win_sleep_reset();
    hv_win_sleep_set_ops(&sops);

    u64 x0 = HV_WIN_HVC_SLEEP_CTRL;
    CHECK(hv_win_sleep_dispatch_hvc(&x0, APPLE_SLEEP_OP_GET_CAPS, 0ULL, 0ULL) && x0 == 0x1FFULL);

    g_w32_slp.lid_closed = 1u;
    x0 = HV_WIN_HVC_SLEEP_CTRL;
    CHECK(hv_win_sleep_dispatch_hvc(&x0, APPLE_SLEEP_OP_ENTER_STANDBY, APPLE_SLEEP_LEVEL_DEEP_DRIPS,
                                    APPLE_SLEEP_WAKE_DEFAULT_MASK) &&
          x0 == 0ULL);
    CHECK(hv_win_sleep_is_standby() && hv_win_sleep_display_blanked() &&
          hv_win_sleep_is_deep_wfi_active());
    CHECK(g_w32_slp.tick_hz == 2u && !g_w32_slp.panel_on && g_w32_slp.kbd_bl == 0u &&
          g_w32_slp.smc_armed);

    g_w32_slp.ticks += 24000000ULL * 3ULL;
    hv_win_sleep_on_wake_event(APPLE_SLEEP_WAKE_LID_OPEN | APPLE_SLEEP_WAKE_PWRBTN);
    CHECK(g_w32_slp.lid_closed == 0u);
    CHECK((g_w32_slp.ged_evts & (HV_WIN_BL_EVT_LID_CHANGED | HV_WIN_BL_EVT_PWRBTN)) ==
          (HV_WIN_BL_EVT_LID_CHANGED | HV_WIN_BL_EVT_PWRBTN));

    x0 = HV_WIN_HVC_SLEEP_CTRL;
    CHECK(hv_win_sleep_dispatch_hvc(&x0, APPLE_SLEEP_OP_EXIT_STANDBY, 0ULL, 0ULL));
    CHECK((x0 & APPLE_SLEEP_SMCCC_ERR_BIT) == 0ULL);
    CHECK(((x0 >> APPLE_SLEEP_EXIT_RES_SHIFT) & APPLE_SLEEP_EXIT_RES_MASK) == 3000000ULL);
    CHECK(!hv_win_sleep_is_standby() && !hv_win_sleep_display_blanked());
    CHECK(g_w32_slp.panel_on && g_w32_slp.disp_bl == 80u && g_w32_slp.kbd_bl == 200u &&
          g_w32_slp.tick_hz == 240u);

    x0 = HV_WIN_HVC_SLEEP_CTRL;
    CHECK(hv_win_sleep_dispatch_hvc(&x0, APPLE_SLEEP_OP_QUERY_STATUS, 0ULL, 0ULL));
    CHECK((x0 & APPLE_SLEEP_SMCCC_ERR_BIT) == 0ULL);
    CHECK(((x0 >> APPLE_SLEEP_STATUS_RES_SHIFT) & APPLE_SLEEP_STATUS_RES_MASK) == 3000000ULL);

    /* OP 5 PULSE_PWRBTN: Touch ID power button -> EVTS bit 3 (0x08) + GED0 SPI 716 */
    CHECK(HV_WIN_SLEEP_OP_PULSE_PWRBTN == 5u);
    CHECK(APPLE_SLEEP_OP_PULSE_PWRBTN == 5u);
    g_w32_slp.ged_evts = 0u;
    g_w32_slp.lid_closed = 1u;
    u32 slp_pulses_before = g_w32_slp.ged_pulses;
    const struct hv_win_sleep_state *sst = hv_win_sleep_get_state();
    u64 slp_ged_before = sst->ged0_inject_count;
    CHECK(sst->pwrbtn_pulse_count == 0ULL);

    x0 = HV_WIN_HVC_SLEEP_CTRL;
    CHECK(hv_win_sleep_dispatch_hvc(&x0, HV_WIN_SLEEP_OP_PULSE_PWRBTN, 0ULL, 0ULL));
    CHECK(x0 == 0ULL);
    CHECK(g_w32_slp.ged_evts == HV_WIN_BL_EVT_PWRBTN);
    CHECK((g_w32_slp.ged_evts & (HV_WIN_BL_EVT_LID_CHANGED | HV_WIN_BL_EVT_AC_CHANGED)) == 0u);
    CHECK(g_w32_slp.lid_closed == 1u);
    CHECK(g_w32_slp.ged_pulses == slp_pulses_before + 1u);
    CHECK(sst->ged0_inject_count == slp_ged_before + 1ULL);
    CHECK(sst->pwrbtn_pulse_count == 1ULL);
    CHECK((sst->last_wake_reason & APPLE_SLEEP_WAKE_PWRBTN) != 0u);
    CHECK((sst->last_wake_reason & APPLE_SLEEP_WAKE_AC_PLUG) == 0u);

    x0 = HV_WIN_HVC_SLEEP_CTRL;
    CHECK(hv_win_sleep_dispatch_hvc(&x0, HV_WIN_SLEEP_OP_PULSE_PWRBTN, 0ULL, 0ULL) && x0 == 0ULL);
    CHECK(g_w32_slp.ged_pulses == slp_pulses_before + 2u);
    CHECK(sst->pwrbtn_pulse_count == 2ULL);

    hv_win_sleep_set_ops(NULL);
    hv_win_sleep_reset();
}

struct w32_cppc_env {
    u64 ticks;
    u32 e_ps;
    u32 p_ps;
};
static struct w32_cppc_env g_w32_cppc;

static u64 w32_cppc_ticks(void) { return g_w32_cppc.ticks; }
static u64 w32_cppc_freq(void) { return 24000000ULL; }
static bool w32_cppc_read_ps(u64 base, u32 *out)
{
    if (base == 0x210E00000ULL) {
        *out = g_w32_cppc.e_ps;
        return true;
    }
    if (base == 0x211E00000ULL) {
        *out = g_w32_cppc.p_ps;
        return true;
    }
    return false;
}
static bool w32_cppc_write_ps(u64 base, u32 cid, u32 ps)
{
    (void)cid;
    if (base == 0x210E00000ULL) {
        g_w32_cppc.e_ps = ps;
        return true;
    }
    if (base == 0x211E00000ULL) {
        g_w32_cppc.p_ps = ps;
        return true;
    }
    return false;
}

static void test_cppc_v3_dynamic_freq_feedback_page(void)
{
    g_w32_cppc.ticks = 24000000ULL;
    g_w32_cppc.e_ps = 1u;  /* 600 MHz */
    g_w32_cppc.p_ps = 17u; /* 3492 MHz */

    struct hv_win_cppc_ops cops = {
        .read_cntpct = w32_cppc_ticks,
        .read_cntfrq = w32_cppc_freq,
        .read_cluster_pstate = w32_cppc_read_ps,
        .write_cluster_pstate = w32_cppc_write_ps,
    };
    hv_win_cppc_set_ops(&cops);

    struct hv_win_cppc_cpu_cfg cpus[8];
    for (u32 i = 0u; i < 8u; i++) {
        memset(&cpus[i], 0, sizeof(cpus[i]));
        cpus[i].cpu_id = i;
        cpus[i].cluster_id = (i < 4u) ? 0u : 1u;
        cpus[i].cluster_type = (i < 4u) ? 'E' : 'P';
    }
    CHECK(hv_win_cppc_init_topology(TEST_T8112, cpus, 8u) == 0);

    u64 v = 0ULL;
    u64 c0 = HV_WIN_CPPC_MMIO_BASE;
    u64 c4 = HV_WIN_CPPC_MMIO_BASE + 4u * HV_WIN_CPPC_CPU_STRIDE;
    CHECK(hv_win_cppc_mmio_access(c0 + HV_WIN_CPPC_REG_HIGHEST_PERF, &v, false, 2) && v == 2424ULL);
    CHECK(hv_win_cppc_mmio_access(c4 + HV_WIN_CPPC_REG_HIGHEST_PERF, &v, false, 2) && v == 3492ULL);
    CHECK(hv_win_cppc_mmio_access(c4 + HV_WIN_CPPC_REG_NOMINAL_PERF, &v, false, 2) && v == 2424ULL);
    CHECK(hv_win_cppc_mmio_access(c0 + HV_WIN_CPPC_REG_LOWEST_PERF, &v, false, 2) && v == 600ULL);

    g_w32_cppc.ticks += 240000ULL; /* 10,000 us */
    u64 r0 = 0ULL, d0 = 0ULL, r4 = 0ULL, d4 = 0ULL;
    CHECK(hv_win_cppc_mmio_access(c0 + HV_WIN_CPPC_REG_REF_COUNTER, &r0, false, 3));
    CHECK(hv_win_cppc_mmio_access(c0 + HV_WIN_CPPC_REG_DELIV_COUNTER, &d0, false, 3));
    CHECK(r0 == 24240000ULL && d0 == 6000000ULL);

    CHECK(hv_win_cppc_mmio_access(c4 + HV_WIN_CPPC_REG_REF_COUNTER, &r4, false, 3));
    CHECK(hv_win_cppc_mmio_access(c4 + HV_WIN_CPPC_REG_DELIV_COUNTER, &d4, false, 3));
    CHECK(r4 == 24240000ULL && d4 == 34920000ULL);

    hv_win_cppc_set_ops(NULL);
    hv_win_cppc_reset();
}

static u8 g_w32_cam_ram[4096];
static bool w32_cam_is_ram(u64 ipa)
{
    return ipa >= 0x820000000ULL && ipa < 0x820000000ULL + sizeof(g_w32_cam_ram);
}
static void *w32_cam_phys_to_va(u64 pa)
{
    return w32_cam_is_ram(pa) ? (g_w32_cam_ram + (pa - 0x820000000ULL)) : NULL;
}

static void test_camera_hvc_0xC6000036_and_bar36_abi(void)
{
    memset(g_w32_cam_ram, 0, sizeof(g_w32_cam_ram));
    struct hv_win_cam_ops cam_ops = {
        .is_ram_mapped = w32_cam_is_ram,
        .phys_to_va = w32_cam_phys_to_va,
    };
    hv_win_cam_reset();
    hv_win_cam_set_ops(&cam_ops);

    struct hv_win_cam_info ci;
    memset(&ci, 0, sizeof(ci));
    ci.magic = HV_WIN_CAM_INFO_MAGIC;
    ci.version = HV_WIN_CAM_INFO_VER;
    ci.flags = HV_WIN_CAM_FLAG_FW_LOADED | HV_WIN_CAM_FLAG_DAPF_INIT;
    ci.platform_id = HV_WIN_CAM_T8112_PLATFORM_ID;
    ci.seg0_phys = 0xBFA000000ULL;
    ci.seg0_iova = 0x0ULL;
    ci.seg0_size = 0x400000ULL;
    ci.seg1_phys = 0xBFA400000ULL;
    ci.seg1_iova = 0x400000ULL;
    ci.seg1_size = 0x200000ULL;
    ci.heap_phys = 0xBFA600000ULL;
    ci.heap_iova = 0x600000ULL;
    ci.heap_size = 0xA00000ULL;
    ci.heap_top = 0x1000000ULL;
    ci.vm_size = HV_WIN_CAM_DEFAULT_VM_SIZE;
    ci.dart_count = 3u;
    CHECK(hv_win_cam_configure(TEST_T8112, &ci) == 0);

    u64 x0 = HV_WIN_HVC_CAM_INFO, x1 = 0x820000000ULL, x2 = 0x70ULL, x3 = 0ULL;
    CHECK(hv_win_cam_dispatch_hvc(&x0, &x1, &x2, &x3) && x0 == HV_WIN_CAM_STATUS_OK);
    CHECK(x1 == (((u64)TEST_T8112 << 32) | (u64)ci.flags));
    CHECK(x2 == (((u64)14u << 32) | 3ULL));
    CHECK(x3 == ci.heap_top);
    CHECK(memcmp(g_w32_cam_ram, &ci, sizeof(ci)) == 0);

    /* Non-RAM PA rejected cleanly */
    x0 = HV_WIN_HVC_CAM_INFO;
    x1 = HV_WIN_CAM_T8112_MBOX_PA;
    x2 = 0x70ULL;
    CHECK(hv_win_cam_dispatch_hvc(&x0, &x1, &x2, &x3) && x0 == HV_WIN_CAM_STATUS_INVALID_ARG);

    hv_win_cam_set_ops(NULL);
    hv_win_cam_reset();
}

static bool w32_ranges_overlap(u64 a_base, u64 a_size, u64 b_base, u64 b_size)
{
    return a_base < (b_base + b_size) && b_base < (a_base + a_size);
}

static void test_media_ane_optin_and_cam_agx_coexistence(void)
{
    /* 1. Opt-in HV_WIN_FLAG_MEDIA (0x400000) & HV_WIN_FLAG_ANE (0x800000) isolation */
    CHECK(HV_WIN_FLAG_MEDIA == 0x00400000ULL);
    CHECK(HV_WIN_FLAG_ANE == 0x00800000ULL);
    CHECK((HV_WIN_FLAG_MEDIA & HV_WIN_FLAGS_DEFAULT_L4) == 0ULL);
    CHECK((HV_WIN_FLAG_ANE & HV_WIN_FLAGS_DEFAULT_L4) == 0ULL);
    CHECK((HV_WIN_FLAG_MEDIA & HV_WIN_FLAG_ANE) == 0ULL);

    /* 2. Platform SPIs 719..722 reservation & bijective T8112 AIC2 <-> vGIC translation */
    CHECK(HV_WIN_PLAT_AVD0_SPI == 719u && HV_WIN_PLAT_AVE0_SPI == 720u &&
          HV_WIN_PLAT_AJP0_SPI == 721u && HV_WIN_PLAT_ANE0_SPI == 722u);

    hv_win_msi_reset();
    CHECK(hv_win_msi_map_platform_irq(HV_WIN_T8112_AVD0_AIC_IRQ, HV_WIN_PLAT_AVD0_SPI, "avd0") ==
          0);
    CHECK(hv_win_msi_map_platform_irq(HV_WIN_T8112_AVE0_AIC_IRQ, HV_WIN_PLAT_AVE0_SPI, "ave0") ==
          0);
    CHECK(hv_win_msi_map_platform_irq(HV_WIN_T8112_AJP0_AIC_IRQ, HV_WIN_PLAT_AJP0_SPI, "ajp0") ==
          0);
    CHECK(hv_win_msi_map_platform_irq(HV_WIN_T8112_ANE0_AIC_IRQ, HV_WIN_PLAT_ANE0_SPI, "ane0") ==
          0);
    CHECK(hv_win_msi_aic_to_guest(667u) == 719u && hv_win_msi_guest_to_aic(719u) == 667u);
    CHECK(hv_win_msi_aic_to_guest(692u) == 720u && hv_win_msi_guest_to_aic(720u) == 692u);
    CHECK(hv_win_msi_aic_to_guest(725u) == 721u && hv_win_msi_guest_to_aic(721u) == 725u);
    CHECK(hv_win_msi_aic_to_guest(520u) == 722u && hv_win_msi_guest_to_aic(722u) == 520u);
    hv_win_msi_reset();

    /* 3. Safe CAM0 + AGX_WDDM coexistence: skip ONLY PMGR1 0x23B700000 page */
    CHECK(!hv_win_cam_bar_allowed(true, 0x23B700000ULL, 0x18000ULL));
    CHECK(!hv_win_cam_bar_allowed(true, 0x23B700000ULL, 0x4000ULL));
    CHECK(hv_win_cam_bar_allowed(false, 0x23B700000ULL, 0x18000ULL));
    CHECK(hv_win_cam_bar_allowed(true, 0x22A000000ULL, 0x4000000ULL));
    CHECK(hv_win_cam_bar_allowed(true, 0x23C260000ULL, 0x4000ULL));
    CHECK(hv_win_cam_bar_allowed(true, 0x22C4C4000ULL, 0x4000ULL));
    CHECK(hv_win_cam_bar_allowed(true, 0x22C4A8000ULL, 0x4000ULL));
    CHECK(hv_win_cam_bar_allowed(true, 0x22C4B4000ULL, 0x4000ULL));
    CHECK(hv_win_cam_bar_allowed(true, 0x22C4BC000ULL, 0x4000ULL));

    /* 4. Unconditional PMGR1 & AGX non-overlap guard for MED0 (12 BARs) & ANE0 (6 BARs) */
    static const u64 med0_bars[12][2] = {
        {0x268000000ULL, 0x01010000ULL}, {0x269010000ULL, 0x00004000ULL},
        {0x269014000ULL, 0x003F0000ULL}, {0x267100000ULL, 0x0045C000ULL},
        {0x267800000ULL, 0x00800000ULL}, {0x267050000ULL, 0x00008000ULL},
        {0x267030000ULL, 0x00004000ULL}, {0x267040000ULL, 0x00004000ULL},
        {0x265000000ULL, 0x00004000ULL}, {0x265004000ULL, 0x00004000ULL},
        {0x265008000ULL, 0x00004000ULL}, {0x26500C000ULL, 0x00004000ULL},
    };
    static const u64 ane0_bars[6][2] = {
        {0x26A000000ULL, 0x01800000ULL}, {0x26B800000ULL, 0x00004000ULL},
        {0x26B810000ULL, 0x00004000ULL}, {0x26B820000ULL, 0x00004000ULL},
        {0x26B804000ULL, 0x00004000ULL}, {0x23B724000ULL, 0x00004000ULL},
    };
    for (size_t i = 0; i < 12u; i++) {
        CHECK(hv_win_accel_mmio_allowed(TEST_T8112, med0_bars[i][0], med0_bars[i][1]));
        CHECK(!w32_ranges_overlap(med0_bars[i][0], med0_bars[i][1], 0x204000000ULL, 0x4000000ULL));
        CHECK(!w32_ranges_overlap(med0_bars[i][0], med0_bars[i][1], 0x23B700000ULL, 0x18000ULL));
    }
    for (size_t i = 0; i < 6u; i++) {
        CHECK(hv_win_accel_mmio_allowed(TEST_T8112, ane0_bars[i][0], ane0_bars[i][1]));
        CHECK(!w32_ranges_overlap(ane0_bars[i][0], ane0_bars[i][1], 0x204000000ULL, 0x4000000ULL));
        CHECK(!w32_ranges_overlap(ane0_bars[i][0], ane0_bars[i][1], 0x23B700000ULL, 0x18000ULL));
    }
    CHECK(!hv_win_accel_mmio_allowed(TEST_T8112, 0x23B700000ULL, 0x18000ULL));
    CHECK(!hv_win_accel_mmio_allowed(TEST_T8112, 0x23B708000ULL, 0x4000ULL));
    CHECK(!hv_win_accel_mmio_allowed(TEST_T8112, 0x204000000ULL, 0x4000000ULL));
    CHECK(!hv_win_accel_mmio_allowed(TEST_T6041, 0x502800278ULL, 0x7DACULL));
    CHECK(!hv_win_accel_mmio_allowed(TEST_T6041, 0x502280000ULL, 0x18000ULL));
    CHECK(hv_win_accel_mmio_allowed(TEST_T6041, 0x5022A0000ULL, 0x4000ULL));
}

int main(void)
{
    RUN_TEST(test_vgic_window_and_geometry);
    RUN_TEST(test_vgic_redist_decode_all_16_cpus);
    RUN_TEST(test_vgic_conformance_0004_0010);
    RUN_TEST(test_vgic_windows_byte_lane_ipriorityr);
    RUN_TEST(test_vgic_windows_preemption_and_deferred_active);
    RUN_TEST(test_msi_translation_t6041_t8132_t8112);
    RUN_TEST(test_vgic_sgi_16core_m4_max);
    RUN_TEST(test_psci_t6041_16c_and_14c_and_multi_soc);
    RUN_TEST(test_pcie_multi_soc_msimap_dart_stage2);
    RUN_TEST(test_xhci_t6041_and_multi_soc);
    RUN_TEST(test_vmid1_isolation_and_uat_hvc);
    RUN_TEST(test_l4_production_reliability_invariants);
    RUN_TEST(test_tpm2_crb_emulator);
    RUN_TEST(test_fb_shadow_60hz_blitter);
    RUN_TEST(test_win_flags_and_tso_soc_gating);
    RUN_TEST(test_psci_modern_standby_s0ix_and_suspend);
    RUN_TEST(test_red_team_fault_injection_and_edge_cases);
    RUN_TEST(test_tpm2_windows_hello_and_bitlocker);
    RUN_TEST(test_xhci_soft_s0ix_suspend_resume);
    RUN_TEST(test_optin_mmio_flags_port0_guard_and_spi_remap);
    RUN_TEST(test_aop_rtkit_epic_and_bootargs);
    RUN_TEST(test_unified_sensor_page_and_ged0_spi716);
    RUN_TEST(test_asiboot0_manifest_abi_and_flags);
    RUN_TEST(test_vuart_vlink_ftpm_auth_and_sensor_fb_caps);
    RUN_TEST(test_tpm2_windows_provisioning_spec_compliance);
    RUN_TEST(test_pcie_t8110_dart_translation_and_hvc);
    RUN_TEST(test_tpm2_initialize_tpm_lockout_hmac_session);
    RUN_TEST(test_xhci_hotplug_recycle_and_hvc);
    RUN_TEST(test_gfx_asc_spi718_mapping_and_isolation);
    RUN_TEST(test_agx_g14g_agg1_stamp_and_info_header_abi);
    RUN_TEST(test_agx_g14g_carveouts_normal_wb_and_prepare);
    RUN_TEST(test_agx_hvc_info_ps_gfx_and_vmid_orthogonality);
    RUN_TEST(test_agx_warm_reboot_pristine_uat_snapshot);
    RUN_TEST(test_sleep_ctrl_hvc_deep_wfi_and_smc_irq502);
    RUN_TEST(test_cppc_v3_dynamic_freq_feedback_page);
    RUN_TEST(test_camera_hvc_0xC6000036_and_bar36_abi);
    RUN_TEST(test_media_ane_optin_and_cam_agx_coexistence);

    printf("\nALL %d/%d TEST SUITES PASSED (%d assertions verified, 0 failures)\n", g_tests_passed,
           g_tests_run, g_assertions);
    return 0;
}
