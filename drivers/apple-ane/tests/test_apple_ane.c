/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_apple_ane.c - Host ASan/UBSan Verification Suite for AppleAne (NPU)
 *
 * Covers:
 *   1. Multi-SoC ANE descriptor table & live-ADT T8112 / live-IODT T6041 ground truth
 *   2. Frozen "AANE" IOCTL ABI struct sizes, CTL_CODEs, and strict header validation
 *   3. Real 2-level 16 KiB DART-T8110 & DART-T8020 page table engine (L1->L2 walks,
 *      triple-instance DARTLLT/BRD/BWR programming, >32 GiB & >1 TB PAs, SG, unmap,
 *      TLB flush, fault reporting, locked DART)
 *   4. SError-proof safe bring-up: 0-BAR stub ACPI, legacy APPL8900 COM0 UART0 BAR
 *      rejection (0 MMIO reads/writes!), EL2 gate closed, PMGR OFF / 0xFFFFFFFF guard,
 *      PMGR parent-first power-on failure rollback
 *   5. Full mock H14 ANE lifecycle: staged bring-up, 256-bit TD construction, 8-queue
 *      TQ submission + BAR1 programming, IRQ completion + fence signaling, DART fault
 *      handling, D0 <-> D3 0 mW idle gating + auto-wake, watchdog reset + 5-reset storm
 *      guard (FAULTED)
 *   6. End-to-end IOCTL caps/stats/surface/submit/wait simulation
 */

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apple_ane_ioctl.h"
#include "apple_ane_soc.h"
#include "apple_ane_hw.h"

static uint32_t g_tests_passed = 0u;
static uint32_t g_assertions   = 0u;

#define CHECK(cond) do { \
    g_assertions++; \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    fn(); \
    g_tests_passed++; \
    printf("[PASS] %s\n", #fn); \
} while (0)

/* ==========================================================================
 * Mock Hardware Register Fabric (PMGR + Triple DART-T8110/T8020 + H14 ANE)
 * ========================================================================== */

#define MOCK_PMGR_SLOTS 32u

typedef struct mock_pmgr_entry {
    uint32_t offset;
    uint32_t value;
    bool     fail_power_on;
    bool     return_all_ones;
} mock_pmgr_entry_t;

typedef struct mock_dart_regs {
    uint32_t params1;
    uint32_t params2;
    uint32_t params3;
    uint32_t params4;
    uint32_t protect;
    uint32_t config;
    uint32_t enabled_streams[8];
    uint32_t tcr[32];
    uint32_t ttbr[32];
    uint32_t error_reg;
    uint32_t error_lo;
    uint32_t error_hi;
    uint32_t tlb_flushes;
    bool     tlb_timeout;
} mock_dart_regs_t;

typedef struct mock_tq_regs {
    uint32_t ctrl;
    uint32_t status;
    uint32_t td_addr_lo;
    uint32_t td_addr_hi;
    uint32_t td_size;
    uint32_t weights_lo;
    uint32_t weights_hi;
    uint32_t task_tag;
    uint32_t enqueue_count;
    uint32_t bar1_lo[APPLE_ANE_MAX_BIND_SURFACES];
    uint32_t bar1_hi[APPLE_ANE_MAX_BIND_SURFACES];
} mock_tq_regs_t;

typedef struct mock_ane_hw {
    /* Read/write telemetry per bank (proves ZERO MMIO on stub/gated/PMGR-off!) */
    uint32_t read_counts[APPLE_ANE_BANK_COUNT];
    uint32_t write_counts[APPLE_ANE_BANK_COUNT];
    uint32_t total_reads;
    uint32_t total_writes;

    /* PMGR power-domain simulation + power sequence order log */
    mock_pmgr_entry_t pmgr[MOCK_PMGR_SLOTS];
    uint32_t          pmgr_count;
    uint32_t          pmgr_seq_log[32];
    bool              pmgr_seq_on[32];
    uint32_t          pmgr_seq_len;
    uint32_t          pmgr_reset_count;

    /* Triple DART instances: 0=LLT, 1=BRD, 2=BWR */
    mock_dart_regs_t  dart[3];
    apple_ane_dart_ver_t dart_ver;

    /* H14 ANE TM + 8x TQ registers */
    uint32_t          tm_info;
    uint32_t          tm_ctrl;
    uint32_t          tm_status;
    uint32_t          tm_irq_status;
    uint32_t          tm_irq_mask;
    uint32_t          tm_completed_tag;
    uint32_t          tm_error_code;
    mock_tq_regs_t    tq[APPLE_ANE_MAX_QUEUES];
    uint32_t          udelay_us_total;
} mock_ane_hw_t;

static mock_pmgr_entry_t *mock_find_pmgr(mock_ane_hw_t *m, uint32_t offset)
{
    for (uint32_t i = 0u; i < m->pmgr_count; ++i) {
        if (m->pmgr[i].offset == offset) {
            return &m->pmgr[i];
        }
    }
    return NULL;
}

static void mock_init(mock_ane_hw_t *m, const apple_ane_soc_profile_t *soc)
{
    memset(m, 0, sizeof(*m));
    m->dart_ver = soc->dart.version;

    for (uint32_t i = 0u; i < soc->pmgr_count && i < MOCK_PMGR_SLOTS; ++i) {
        m->pmgr[i].offset = soc->pmgr[i].ps_offset;
        m->pmgr[i].value  = 0u; /* Starts powered OFF (0 mW) */
        m->pmgr_count++;
    }

    for (uint32_t d = 0u; d < 3u; ++d) {
        m->dart[d].params1 = (AANE_DART_PARAMS1_16K_PS << AANE_DART_PARAMS1_PS_SHIFT) | 0x00020001u;
        m->dart[d].params2 = 0x00000001u;
        m->dart[d].params3 = (soc->pa_bits & 0xFFu) | (36u << 8u) | (2u << 16u);
        m->dart[d].params4 = soc->dart.sid_count & 0x1FFu;
    }

    m->tm_info   = 0x48313400u | (soc->ane_type & 0xFFu); /* "H14" + ane_type */
    m->tm_status = ANE_TM_STATUS_IDLE | ANE_TM_STATUS_FW_READY;
}

static uint32_t mock_read32(void *ctx, uint32_t bank, uint32_t off)
{
    mock_ane_hw_t *m = (mock_ane_hw_t *)ctx;
    m->total_reads++;
    if (bank < APPLE_ANE_BANK_COUNT) {
        m->read_counts[bank]++;
    }

    if (bank == APPLE_ANE_BANK_PMGR) {
        mock_pmgr_entry_t *e = mock_find_pmgr(m, off);
        if (e == NULL || e->return_all_ones) {
            return 0xFFFFFFFFu;
        }
        return e->value;
    }

    if (bank == APPLE_ANE_BANK_DART_LLT ||
        bank == APPLE_ANE_BANK_DART_BRD ||
        bank == APPLE_ANE_BANK_DART_BWR) {
        uint32_t idx = bank - APPLE_ANE_BANK_DART_LLT;
        mock_dart_regs_t *dr = &m->dart[idx];
        if (off == AANE_DART_PARAMS1) return dr->params1;
        if (off == AANE_DART_PARAMS2) return dr->params2;
        if (off == AANE_DART_T8110_PARAMS3) return dr->params3;
        if (off == AANE_DART_T8110_PARAMS4) return dr->params4;
        if (m->dart_ver == APPLE_ANE_DART_T8110) {
            if (off == AANE_DART_T8110_PROTECT) return dr->protect;
            if (off == AANE_DART_T8110_TLB_CMD) return dr->tlb_timeout ? AANE_DART_T8110_TLB_BUSY : 0u;
            if (off == AANE_DART_T8110_ERROR) return dr->error_reg;
            if (off == AANE_DART_T8110_ERROR_ADDR_LO) return dr->error_lo;
            if (off == AANE_DART_T8110_ERROR_ADDR_HI) return dr->error_hi;
            if (off >= AANE_DART_T8110_TCR_BASE && off < AANE_DART_T8110_TCR_BASE + 128u) {
                return dr->tcr[(off - AANE_DART_T8110_TCR_BASE) / 4u];
            }
            if (off >= AANE_DART_T8110_TTBR_BASE && off < AANE_DART_T8110_TTBR_BASE + 128u) {
                return dr->ttbr[(off - AANE_DART_T8110_TTBR_BASE) / 4u];
            }
        } else {
            if (off == AANE_DART_T8020_CONFIG) return dr->config;
            if (off == AANE_DART_T8020_STREAM_CMD) return dr->tlb_timeout ? AANE_DART_T8020_CMD_BUSY : 0u;
            if (off == AANE_DART_T8020_ENABLE_STREAMS) return dr->enabled_streams[0];
            if (off == AANE_DART_T8020_ERROR) return dr->error_reg;
            if (off == AANE_DART_T8020_ERROR_ADDR_LO) return dr->error_lo;
            if (off == AANE_DART_T8020_ERROR_ADDR_HI) return dr->error_hi;
        }
        return 0u;
    }

    if (bank == APPLE_ANE_BANK_ENGINE) {
        if (off == ANE_REG_TM_INFO) return m->tm_info;
        if (off == ANE_REG_TM_CTRL) return m->tm_ctrl;
        if (off == ANE_REG_TM_STATUS) return m->tm_status;
        if (off == ANE_REG_TM_IRQ_STATUS) return m->tm_irq_status;
        if (off == ANE_REG_TM_IRQ_MASK) return m->tm_irq_mask;
        if (off == ANE_REG_TM_COMPLETED_TAG) return m->tm_completed_tag;
        if (off == ANE_REG_TM_ERROR_CODE) return m->tm_error_code;
        if (off >= ANE_TQ_BASE && off < ANE_TQ_BASE + APPLE_ANE_MAX_QUEUES * ANE_TQ_STRIDE) {
            uint32_t qid = (off - ANE_TQ_BASE) / ANE_TQ_STRIDE;
            uint32_t qoff = (off - ANE_TQ_BASE) % ANE_TQ_STRIDE;
            if (qoff == ANE_TQ_OFF_CTRL) return m->tq[qid].ctrl;
            if (qoff == ANE_TQ_OFF_STATUS) return m->tq[qid].status;
        }
    }
    return 0u;
}

static void mock_write32(void *ctx, uint32_t bank, uint32_t off, uint32_t val)
{
    mock_ane_hw_t *m = (mock_ane_hw_t *)ctx;
    m->total_writes++;
    if (bank < APPLE_ANE_BANK_COUNT) {
        m->write_counts[bank]++;
    }

    if (bank == APPLE_ANE_BANK_PMGR) {
        mock_pmgr_entry_t *e = mock_find_pmgr(m, off);
        if (e != NULL) {
            if ((val & APPLE_ANE_PMGR_PS_RESET) != 0u) {
                m->pmgr_reset_count++;
            }
            uint32_t target = val & APPLE_ANE_PMGR_PS_TARGET_MASK;
            uint32_t prev_actual = (e->value & APPLE_ANE_PMGR_PS_ACTUAL_MASK) >> APPLE_ANE_PMGR_PS_ACTUAL_SHIFT;
            if (!e->fail_power_on || target == APPLE_ANE_PMGR_PS_OFF) {
                e->value = (val & ~APPLE_ANE_PMGR_PS_ACTUAL_MASK) |
                           (target << APPLE_ANE_PMGR_PS_ACTUAL_SHIFT);
                if (target != prev_actual && m->pmgr_seq_len < 32u) {
                    m->pmgr_seq_log[m->pmgr_seq_len] = off;
                    m->pmgr_seq_on[m->pmgr_seq_len]  = (target == APPLE_ANE_PMGR_PS_ACTIVE);
                    m->pmgr_seq_len++;
                }
            } else {
                e->value = val & ~APPLE_ANE_PMGR_PS_ACTUAL_MASK;
            }
        }
        return;
    }

    if (bank == APPLE_ANE_BANK_DART_LLT ||
        bank == APPLE_ANE_BANK_DART_BRD ||
        bank == APPLE_ANE_BANK_DART_BWR) {
        uint32_t idx = bank - APPLE_ANE_BANK_DART_LLT;
        mock_dart_regs_t *dr = &m->dart[idx];
        if (m->dart_ver == APPLE_ANE_DART_T8110) {
            if (off == AANE_DART_T8110_TLB_CMD) {
                dr->tlb_flushes++;
            } else if (off == AANE_DART_T8110_ERROR) {
                dr->error_reg &= ~val;
            } else if (off >= AANE_DART_T8110_ENABLE_STREAMS &&
                       off < AANE_DART_T8110_ENABLE_STREAMS + 32u) {
                dr->enabled_streams[(off - AANE_DART_T8110_ENABLE_STREAMS) / 4u] |= val;
            } else if (off >= AANE_DART_T8110_TCR_BASE && off < AANE_DART_T8110_TCR_BASE + 128u) {
                dr->tcr[(off - AANE_DART_T8110_TCR_BASE) / 4u] = val;
            } else if (off >= AANE_DART_T8110_TTBR_BASE && off < AANE_DART_T8110_TTBR_BASE + 128u) {
                dr->ttbr[(off - AANE_DART_T8110_TTBR_BASE) / 4u] = val;
            }
        } else {
            if (off == AANE_DART_T8020_STREAM_CMD) {
                dr->tlb_flushes++;
            } else if (off == AANE_DART_T8020_ERROR) {
                dr->error_reg &= ~val;
            } else if (off == AANE_DART_T8020_ENABLE_STREAMS) {
                dr->enabled_streams[0] = val;
            } else if (off >= AANE_DART_T8020_TCR_BASE && off < AANE_DART_T8020_TCR_BASE + 128u) {
                dr->tcr[(off - AANE_DART_T8020_TCR_BASE) / 4u] = val;
            } else if (off >= AANE_DART_T8020_TTBR_BASE &&
                       off < AANE_DART_T8020_TTBR_BASE + 32u * AANE_DART_T8020_TTBR_STRIDE) {
                uint32_t sid = (off - AANE_DART_T8020_TTBR_BASE) / AANE_DART_T8020_TTBR_STRIDE;
                dr->ttbr[sid] = val;
            }
        }
        return;
    }

    if (bank == APPLE_ANE_BANK_ENGINE) {
        if (off == ANE_REG_TM_CTRL) m->tm_ctrl = val;
        else if (off == ANE_REG_TM_IRQ_MASK) m->tm_irq_mask = val;
        else if (off == ANE_REG_TM_IRQ_CLEAR) m->tm_irq_status &= ~val;
        else if (off >= ANE_TQ_BASE && off < ANE_TQ_BASE + APPLE_ANE_MAX_QUEUES * ANE_TQ_STRIDE) {
            uint32_t qid = (off - ANE_TQ_BASE) / ANE_TQ_STRIDE;
            uint32_t qoff = (off - ANE_TQ_BASE) % ANE_TQ_STRIDE;
            mock_tq_regs_t *q = &m->tq[qid];
            if (qoff == ANE_TQ_OFF_CTRL) q->ctrl = val;
            else if (qoff == ANE_TQ_OFF_TD_ADDR_LO) q->td_addr_lo = val;
            else if (qoff == ANE_TQ_OFF_TD_ADDR_HI) q->td_addr_hi = val;
            else if (qoff == ANE_TQ_OFF_TD_SIZE) q->td_size = val;
            else if (qoff == ANE_TQ_OFF_WEIGHTS_LO) q->weights_lo = val;
            else if (qoff == ANE_TQ_OFF_WEIGHTS_HI) q->weights_hi = val;
            else if (qoff == ANE_TQ_OFF_TASK_TAG) q->task_tag = val;
            else if (qoff == ANE_TQ_OFF_ENQUEUE && val != 0u) q->enqueue_count++;
            else if (qoff >= ANE_TQ_OFF_BAR1_LO(0) &&
                     qoff < ANE_TQ_OFF_BAR1_LO(APPLE_ANE_MAX_BIND_SURFACES)) {
                uint32_t bdx = (qoff - ANE_TQ_OFF_BAR1_LO(0)) / 8u;
                if (((qoff - ANE_TQ_OFF_BAR1_LO(0)) % 8u) == 0u) {
                    q->bar1_lo[bdx] = val;
                } else {
                    q->bar1_hi[bdx] = val;
                }
            }
        }
    }
}

static void mock_udelay(void *ctx, uint32_t us)
{
    mock_ane_hw_t *m = (mock_ane_hw_t *)ctx;
    m->udelay_us_total += us;
}

static apple_ane_mmio_ops_t mock_make_ops(mock_ane_hw_t *m)
{
    apple_ane_mmio_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx     = m;
    ops.read32  = mock_read32;
    ops.write32 = mock_write32;
    ops.udelay  = mock_udelay;
    return ops;
}

/* Host backing pool for 2-level 16 KiB DART page tables */
typedef struct host_pt_pool {
    uint64_t *l1_mem;
    uint64_t *l2_mem[4];
    apple_ane_dart_pt_pool_t pool;
} host_pt_pool_t;

static void host_pt_pool_init(host_pt_pool_t *hp, uint64_t pa_base)
{
    memset(hp, 0, sizeof(*hp));
    hp->l1_mem = (uint64_t *)calloc(AANE_DART_ENTRIES_PER_TABLE, sizeof(uint64_t));
    CHECK(hp->l1_mem != NULL);
    hp->pool.l1_va    = hp->l1_mem;
    hp->pool.l1_pa    = pa_base;
    hp->pool.l2_count = 4u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        hp->l2_mem[i] = (uint64_t *)calloc(AANE_DART_ENTRIES_PER_TABLE, sizeof(uint64_t));
        CHECK(hp->l2_mem[i] != NULL);
        hp->pool.l2_va[i] = hp->l2_mem[i];
        hp->pool.l2_pa[i] = pa_base + ((uint64_t)(i + 1u) * AANE_DART_PAGE_SIZE);
    }
}

static void host_pt_pool_free(host_pt_pool_t *hp)
{
    free(hp->l1_mem);
    for (uint32_t i = 0u; i < 4u; ++i) {
        free(hp->l2_mem[i]);
    }
}

/* ==========================================================================
 * Test 1: Multi-SoC Descriptors & Live-ADT Ground-Truth Verification
 * ========================================================================== */

static void test_soc_profiles_and_live_adt_truth(void)
{
    CHECK(apple_ane_soc_profile_count() == 7u);

    /* Primary target: Apple M2 T8112 (Mac14,2 live binary ADT verified) */
    const apple_ane_soc_profile_t *m2 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    CHECK(m2 != NULL);
    CHECK(m2->live_adt_verified == true);
    CHECK(m2->ane_gen == APPLE_ANE_GEN_H14);
    CHECK(m2->ane_type == 0x80u);
    CHECK(m2->core_count == 16u);
    CHECK(m2->peak_tops_x10 == 158u);
    CHECK(m2->preloaded_fw == true);
    CHECK(m2->engine_base == 0x026A000000ULL);
    CHECK(m2->engine_raw_size == 0x02000000u);
    CHECK(m2->engine_trim_size == 0x01800000u);
    CHECK(m2->engine_base + m2->engine_trim_size == m2->dart.llt_base); /* Non-overlapping! */
    CHECK(m2->pmgr_base == 0x023B700000ULL);
    CHECK(m2->pmgr_size == 0x00018000u);
    CHECK(m2->pmgr_perf_base == 0x023B724000ULL);
    CHECK(m2->ane_irq_aic == 520u);
    CHECK(m2->dart.irq_aic == 521u);
    CHECK(m2->el2_remapped_spi == 722u);
    CHECK(m2->dart.version == APPLE_ANE_DART_T8110);
    CHECK(m2->dart.dart_id == 23u);
    CHECK(m2->dart.llt_base == 0x026B800000ULL);
    CHECK(m2->dart.brd_base == 0x026B810000ULL);
    CHECK(m2->dart.bwr_base == 0x026B820000ULL);
    CHECK(m2->dart.dapf_base == 0x026B804000ULL);
    CHECK(m2->dart.requires_dapf == true);
    CHECK(m2->dart.vm_base == 0x0800000000ULL);
    CHECK(m2->dart.vm_size == 0x07FFFF0000ULL);
    CHECK(m2->pmgr_count == 3u);
    CHECK(m2->pmgr[0].gate_id == 0x05Du && m2->pmgr[0].ps_phys == 0x023B700368ULL);
    CHECK(m2->pmgr[1].gate_id == 0x088u && m2->pmgr[1].ps_phys == 0x023B7004A8ULL);
    CHECK(m2->pmgr[2].gate_id == 0x0D1u && m2->pmgr[2].ps_phys == 0x023B70C008ULL);

    /* Live IODT T6041 (M4 Max, Mac16,5) */
    const apple_ane_soc_profile_t *m4max = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T6041);
    CHECK(m4max != NULL);
    CHECK(m4max->live_adt_verified == true);
    CHECK(m4max->ane_gen == APPLE_ANE_GEN_H16);
    CHECK(m4max->ane_type == 0x110u);
    CHECK(m4max->peak_tops_x10 == 380u);
    CHECK(m4max->engine_base == 0x0484000000ULL);
    CHECK(m4max->dart.llt_base == 0x0485800000ULL);
    CHECK(m4max->dart.brd_base == 0x0485820000ULL);
    CHECK(m4max->dart.bwr_base == 0x0485840000ULL);
    CHECK(m4max->dart.dapf_base == 0x0485810000ULL);
    CHECK(m4max->ane_irq_aic == 1054u);
    CHECK(m4max->dart.irq_aic == 1055u);
    CHECK(m4max->el2_remapped_spi == 722u);

    /* T6040 (M4 Pro H16 38 TOPS) */
    const apple_ane_soc_profile_t *m4pro = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T6040);
    CHECK(m4pro != NULL);
    CHECK(m4pro->live_adt_verified == false);
    CHECK(m4pro->ane_gen == APPLE_ANE_GEN_H16);
    CHECK(m4pro->ane_type == 0x110u);
    CHECK(m4pro->core_count == 16u);
    CHECK(m4pro->peak_tops_x10 == 380u);
    CHECK(m4pro->pa_bits == 42u);
    CHECK(m4pro->el2_remapped_spi == 722u);
    CHECK(strcmp(m4pro->acpi_hid, "APN06040") == 0);

    /* Verify SPI 722 non-collision across EVERY profile */
    for (size_t i = 0u; i < apple_ane_soc_profile_count(); ++i) {
        const apple_ane_soc_profile_t *p = apple_ane_soc_profile_at(i);
        CHECK(p != NULL);
        CHECK(p->el2_remapped_spi == 722u);
        CHECK(p->el2_remapped_spi >= 704u && p->el2_remapped_spi <= 767u);
        CHECK(p->el2_remapped_spi != 718u); /* GFX-ASC */
        CHECK(p->el2_remapped_spi != 719u && p->el2_remapped_spi != 720u && p->el2_remapped_spi != 721u);
    }

    /* ACPI HID resolution (including legacy APPL8900 & generic APPL000F) */
    CHECK(apple_ane_soc_find_by_hid("ACPI\\APN08112") == m2);
    CHECK(apple_ane_soc_find_by_hid("acpi\\apn06041") == m4max);
    CHECK(apple_ane_soc_find_by_hid("ACPI\\APN08103")->soc_id == APPLE_ANE_SOC_T8103);
    CHECK(apple_ane_soc_find_by_hid("ACPI\\APN06020")->soc_id == APPLE_ANE_SOC_T6020);
    CHECK(apple_ane_soc_find_by_hid("ACPI\\APN06021")->soc_id == APPLE_ANE_SOC_T6021);
    CHECK(apple_ane_soc_find_by_hid("ACPI\\APN08132")->soc_id == APPLE_ANE_SOC_T8132);
    CHECK(apple_ane_soc_find_by_hid("ACPI\\APN06040") == m4pro);
    CHECK(apple_ane_soc_find_by_hid("ACPI\\APPL000F") == m2);
    CHECK(apple_ane_soc_find_by_hid("ACPI\\APPL8900") == m2);
    CHECK(apple_ane_soc_find_by_hid("ACPI\\UNKNOWN0") == NULL);

    /* Strict BAR matching: accepts real ANE/DART/PMGR BARs and REJECTS foreign COM0 UART0 */
    uint32_t bank = 99u;
    CHECK(apple_ane_soc_match_bar(m2, 0x026A000000ULL, 0x01800000u, &bank) && bank == APPLE_ANE_BANK_ENGINE);
    CHECK(apple_ane_soc_match_bar(m2, 0x023B700000ULL, 0x00018000u, &bank) && bank == APPLE_ANE_BANK_PMGR);
    CHECK(apple_ane_soc_match_bar(m2, 0x026B800000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_DART_LLT);
    CHECK(apple_ane_soc_match_bar(m2, 0x026B810000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_DART_BRD);
    CHECK(apple_ane_soc_match_bar(m2, 0x026B820000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_DART_BWR);
    CHECK(apple_ane_soc_match_bar(m2, 0x026B804000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_DAPF_LLT);
    /* Foreign COM0 S5L UART0 BAR on legacy APPL8900 MUST be rejected! */
    CHECK(!apple_ane_soc_match_bar(m2, 0x0235200000ULL, 0x00004000u, &bank));
    CHECK(!apple_ane_soc_match_bar(m2, 0x0204000000ULL, 0x02400000u, &bank)); /* AGX0 */

    /* T6041 & T6040 ane0 reg[3..6] BAR matching (t6041_mac16_5.json) */
    CHECK(apple_ane_soc_match_bar(m4max, 0x0484000000ULL, 0x01800000u, &bank) && bank == APPLE_ANE_BANK_ENGINE);
    CHECK(apple_ane_soc_match_bar(m4max, 0x0502280000ULL, 0x00018000u, &bank) && bank == APPLE_ANE_BANK_PMGR);
    CHECK(apple_ane_soc_match_bar(m4max, 0x05022A0000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_PMGR_PERF);
    CHECK(apple_ane_soc_match_bar(m4max, 0x05003C0000ULL, 0x00030000u, &bank) && bank == APPLE_ANE_BANK_AUX0);
    CHECK(apple_ane_soc_match_bar(m4max, 0x0212000000ULL, 0x00FF4000u, &bank) && bank == APPLE_ANE_BANK_AUX1);
    CHECK(apple_ane_soc_match_bar(m4max, 0x0522000000ULL, 0x02000000u, &bank) && bank == APPLE_ANE_BANK_AUX2);
    CHECK(apple_ane_soc_match_bar(m4max, 0x0508374000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_AUX3);
    CHECK(apple_ane_soc_match_bar(m4pro, 0x05003C0000ULL, 0x00030000u, &bank) && bank == APPLE_ANE_BANK_AUX0);
    CHECK(apple_ane_soc_match_bar(m4pro, 0x0212000000ULL, 0x00FF4000u, &bank) && bank == APPLE_ANE_BANK_AUX1);
    CHECK(apple_ane_soc_match_bar(m4pro, 0x0522000000ULL, 0x02000000u, &bank) && bank == APPLE_ANE_BANK_AUX2);
    CHECK(apple_ane_soc_match_bar(m4pro, 0x0508374000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_AUX3);
    CHECK(!apple_ane_soc_match_bar(m4max, 0x0508374000ULL, 0x00001000u, &bank)); /* Too small */
    CHECK(!apple_ane_soc_match_bar(m4max, 0x0288000000ULL, 0x01000000u, &bank)); /* AGX0 */
}

/* ==========================================================================
 * Test 2: Frozen "AANE" IOCTL Wire ABI & Header Validation
 * ========================================================================== */

static void test_ioctl_abi_and_validation(void)
{
    CHECK(sizeof(apple_ane_ioctl_hdr_t) == 24u);
    CHECK(sizeof(apple_ane_get_caps_t) == 80u);
    CHECK(sizeof(apple_ane_alloc_surface_t) == 80u);
    CHECK(sizeof(apple_ane_free_surface_t) == 32u);
    CHECK(sizeof(apple_ane_surface_binding_t) == 8u);
    CHECK(sizeof(apple_ane_submit_task_t) == 128u);
    CHECK(sizeof(apple_ane_wait_fence_t) == 56u);
    CHECK(sizeof(apple_ane_stats_t) == 112u);
    CHECK(sizeof(apple_ane_td_t) == 32u);

    CHECK((IOCTL_APPLE_ANE_GET_CAPS & 3u) == 0u); /* METHOD_BUFFERED */
    CHECK(((IOCTL_APPLE_ANE_GET_CAPS >> 14u) & 3u) == 3u); /* RW access */
    CHECK(IOCTL_APPLE_ANE_GET_CAPS != IOCTL_APPLE_ANE_ALLOC_SURFACE);
    CHECK(IOCTL_APPLE_ANE_SUBMIT_TASK != IOCTL_APPLE_ANE_WAIT_FENCE);
    CHECK(IOCTL_APPLE_ANE_WAIT_FENCE != IOCTL_APPLE_ANE_GET_STATS);

    apple_ane_ioctl_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic       = APPLE_ANE_IOCTL_MAGIC;
    hdr.abi_version = APPLE_ANE_ABI_VERSION;
    hdr.struct_size = (uint32_t)sizeof(apple_ane_get_caps_t);
    CHECK(apple_ane_validate_ioctl_hdr(&hdr, sizeof(apple_ane_get_caps_t), sizeof(apple_ane_get_caps_t)) == APPLE_ANE_OK);

    /* Reject short buffer, bad magic, bad version, bad struct_size, non-zero reserved */
    CHECK(apple_ane_validate_ioctl_hdr(&hdr, sizeof(apple_ane_get_caps_t) - 1u, sizeof(apple_ane_get_caps_t)) == APPLE_ANE_ERR_BUFFER_TOO_SMALL);
    hdr.magic = 0xDEADBEEFu;
    CHECK(apple_ane_validate_ioctl_hdr(&hdr, sizeof(apple_ane_get_caps_t), sizeof(apple_ane_get_caps_t)) == APPLE_ANE_ERR_BAD_MAGIC);
    hdr.magic = APPLE_ANE_IOCTL_MAGIC;
    hdr.abi_version = 2u;
    CHECK(apple_ane_validate_ioctl_hdr(&hdr, sizeof(apple_ane_get_caps_t), sizeof(apple_ane_get_caps_t)) == APPLE_ANE_ERR_BAD_VERSION);
    hdr.abi_version = APPLE_ANE_ABI_VERSION;
    hdr.reserved = 1u;
    CHECK(apple_ane_validate_ioctl_hdr(&hdr, sizeof(apple_ane_get_caps_t), sizeof(apple_ane_get_caps_t)) == APPLE_ANE_ERR_INVALID_ARG);
}

/* ==========================================================================
 * Test 3: Real 2-Level 16 KiB DART-T8110 & DART-T8020 Page-Table Engine
 * ========================================================================== */

static void test_dart_t8110_and_t8020_2level_pagetables(void)
{
    const apple_ane_soc_profile_t *m2 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    const apple_ane_soc_profile_t *m4 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T6041);
    const apple_ane_soc_profile_t *m1 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8103);

    /* 1. Exact bit-level TTBR / L1 / L2 encode+decode (including >32 GiB & >1 TB PAs) */
    uint64_t pa_m2 = 0x000812344000ULL; /* >32 GiB DRAM on M2 */
    uint64_t pa_m4 = 0x010480008000ULL; /* >1 TB DRAM on M4 Max */
    uint64_t l1_m4 = apple_ane_dart_encode_l1(APPLE_ANE_DART_T8110, pa_m4);
    CHECK((l1_m4 & AANE_DART_PTE_VALID) != 0ULL);
    CHECK(apple_ane_dart_decode_l1(APPLE_ANE_DART_T8110, l1_m4) == pa_m4);

    uint64_t l2_ro = apple_ane_dart_encode_l2(APPLE_ANE_DART_T8110, pa_m4, AANE_DART_PROT_READ);
    CHECK((l2_ro & AANE_DART_T8110_NO_WRITE) != 0ULL);
    CHECK((l2_ro & AANE_DART_T8110_NO_READ) == 0ULL);
    CHECK(apple_ane_dart_decode_l2(APPLE_ANE_DART_T8110, l2_ro) == pa_m4);

    uint32_t ttbr_t8110 = apple_ane_dart_encode_ttbr(APPLE_ANE_DART_T8110, pa_m2);
    CHECK((ttbr_t8110 & AANE_DART_T8110_TTBR_VALID) == 1u);
    CHECK((((uint64_t)(ttbr_t8110 >> 2u)) << 14u) == pa_m2);

    uint64_t l2_m1 = apple_ane_dart_encode_l2(APPLE_ANE_DART_T8020, pa_m2, AANE_DART_PROT_RW);
    CHECK((l2_m1 & AANE_DART_T8020_PTE_DIS_SP) != 0ULL);
    CHECK(apple_ane_dart_decode_l2(APPLE_ANE_DART_T8020, l2_m1) == pa_m2);

    /* Signature checks */
    CHECK(!apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, 0xFFFFFFFFu, 0u, 36u, 16u));
    CHECK(!apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, 0u, 0u, 36u, 16u)); /* 4K not 16K */
    CHECK(!apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, (2u << 24u), 0u, 32u, 16u)); /* pa_bits < 36 */
    CHECK(apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, (2u << 24u), 0u, 36u, 16u));

    /* 2. Full T8112 triple-DART (LLT + BRD + BWR) 2-level mapping across L2 boundary (>32 MiB!) */
    mock_ane_hw_t m;
    mock_init(&m, m2);
    apple_ane_mmio_ops_t ops = mock_make_ops(&m);
    host_pt_pool_t hp;
    host_pt_pool_init(&hp, 0x000810000000ULL); /* 16 KiB aligned DRAM above 32 GiB */

    uint32_t triple_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT) |
                           APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BRD) |
                           APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BWR);
    apple_ane_dart_t dart;
    CHECK(apple_ane_dart_init(&dart, &m2->dart, &ops, triple_mask, &hp.pool) == APPLE_ANE_OK);

    /* Verify all 3 DART instances received identical TTBR[0], TCR[0], and initial TLB flush! */
    for (uint32_t d = 0u; d < 3u; ++d) {
        CHECK(m.dart[d].ttbr[0] == apple_ane_dart_encode_ttbr(APPLE_ANE_DART_T8110, hp.pool.l1_pa));
        CHECK(m.dart[d].tcr[0] == AANE_DART_T8110_TCR_XLAT_EN);
        CHECK(m.dart[d].tlb_flushes == 1u);
    }
    /* Verify first 16 MiB IOVA reserved for __TEXT;__DATA firmware! */
    CHECK(dart.iova_base == 0x0801000000ULL);

    /* Map 40 MiB contiguous tensor (spans L1 index 1024 AND 1025 -> 2 L2 tables!) */
    uint64_t big_size = 40ULL * 1024ULL * 1024ULL;
    uint64_t big_pa   = 0x000820000000ULL;
    uint64_t big_iova = 0ULL;
    CHECK(apple_ane_dart_map(&dart, 0u, big_pa, big_size, AANE_DART_PROT_RW, &big_iova) == APPLE_ANE_OK);
    CHECK(big_iova == 0x0801000000ULL);

    /* Verify authentic 2-level L1->L2 walk across start, mid-page offset, L1 boundary, and end */
    uint64_t pa_out = 0ULL;
    CHECK(apple_ane_dart_translate(&dart, 0u, big_iova + 0x123u, &pa_out) == APPLE_ANE_OK);
    CHECK(pa_out == big_pa + 0x123u);
    /* Offset +16 MiB crosses 0x0802000000 (L1 index 1025!) */
    CHECK(apple_ane_dart_translate(&dart, 0u, big_iova + 0x01000000ULL + 0x456u, &pa_out) == APPLE_ANE_OK);
    CHECK(pa_out == big_pa + 0x01000000ULL + 0x456u);
    CHECK(apple_ane_dart_translate(&dart, 0u, big_iova + big_size - 0x4000ULL + 0x3FFCu, &pa_out) == APPLE_ANE_OK);
    CHECK(pa_out == big_pa + big_size - 0x4000ULL + 0x3FFCu);

    /* Scatter-gather non-contiguous mapping */
    uint64_t sg_pas[3] = { 0x000830000000ULL, 0x000834014000ULL, 0x00083900C000ULL };
    uint64_t sg_iova = 0ULL;
    CHECK(apple_ane_dart_map_sg(&dart, 0u, sg_pas, 3u, AANE_DART_PROT_READ, &sg_iova) == APPLE_ANE_OK);
    for (uint32_t p = 0u; p < 3u; ++p) {
        CHECK(apple_ane_dart_translate(&dart, 0u, sg_iova + ((uint64_t)p << 14u) + 0x80u, &pa_out) == APPLE_ANE_OK);
        CHECK(pa_out == sg_pas[p] + 0x80u);
    }

    /* Misaligned PA & PA exceeding 36-bit T8112 limit rejected cleanly */
    uint64_t bad_iova = 0ULL;
    CHECK(apple_ane_dart_map(&dart, 0u, 0x000820001000ULL, 0x4000ULL, AANE_DART_PROT_RW, &bad_iova) == APPLE_ANE_ERR_MISALIGNED);
    CHECK(apple_ane_dart_map(&dart, 0u, 0x001000000000ULL, 0x4000ULL, AANE_DART_PROT_RW, &bad_iova) == APPLE_ANE_ERR_OUT_OF_RANGE);

    /* Unmap clears L2 PTEs, reclaims empty L1 entries, flushes all 3 DART TLBs */
    uint32_t flushes_before = m.dart[0].tlb_flushes;
    CHECK(apple_ane_dart_unmap(&dart, big_iova) == APPLE_ANE_OK);
    CHECK(m.dart[0].tlb_flushes == flushes_before + 1u);
    CHECK(m.dart[1].tlb_flushes == flushes_before + 1u);
    CHECK(m.dart[2].tlb_flushes == flushes_before + 1u);
    CHECK(apple_ane_dart_translate(&dart, 0u, big_iova, &pa_out) == APPLE_ANE_ERR_OUT_OF_RANGE);
    CHECK(apple_ane_dart_unmap(&dart, sg_iova) == APPLE_ANE_OK);
    CHECK(dart.active_mappings == 0u && dart.mapped_bytes == 0ULL);

    /* Fault detection & clear */
    m.dart[1].error_reg = AANE_DART_T8110_ERROR_FLAG | 0x0004u;
    m.dart[1].error_lo  = 0x01234000u;
    m.dart[1].error_hi  = 0x00000008u;
    CHECK(apple_ane_dart_check_fault(&dart) == true);
    CHECK(dart.fault_count == 1u);
    CHECK(dart.last_fault_iova == 0x000801234000ULL);
    CHECK(m.dart[1].error_reg == 0u);

    host_pt_pool_free(&hp);

    /* 3. Verify 42-bit PA M4 Max (T6041) & M1 (T8103 DART-T8020) initialization */
    mock_init(&m, m4);
    host_pt_pool_init(&hp, 0x010100000000ULL); /* Above 1 TB DRAM! */
    CHECK(apple_ane_dart_init(&dart, &m4->dart, &ops, triple_mask, &hp.pool) == APPLE_ANE_OK);
    CHECK((dart.enabled_sid_mask & ((1u << 0u) | (1u << 11u))) == ((1u << 0u) | (1u << 11u)));
    uint64_t m4_iova = 0ULL;
    CHECK(apple_ane_dart_map(&dart, 0u, pa_m4, 0x8000ULL, AANE_DART_PROT_RW, &m4_iova) == APPLE_ANE_OK);
    CHECK(apple_ane_dart_translate(&dart, 0u, m4_iova + 0x4004ULL, &pa_out) == APPLE_ANE_OK);
    CHECK(pa_out == pa_m4 + 0x4004ULL);
    host_pt_pool_free(&hp);

    mock_init(&m, m1);
    host_pt_pool_init(&hp, 0x000805000000ULL);
    CHECK(apple_ane_dart_init(&dart, &m1->dart, &ops, APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT), &hp.pool) == APPLE_ANE_OK);
    CHECK(m.dart[0].tcr[0] == AANE_DART_T8020_TCR_XLAT_EN);
    host_pt_pool_free(&hp);
}

/* ==========================================================================
 * Test 4: Safe Stub-ACPI & SError / Synchronous External Abort Guards
 * ========================================================================== */

static void test_safe_stub_acpi_and_serror_guards(void)
{
    const apple_ane_soc_profile_t *m2 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    mock_ane_hw_t m;
    apple_ane_mmio_ops_t ops = mock_make_ops(&m);
    host_pt_pool_t hp;
    host_pt_pool_init(&hp, 0x000810000000ULL);

    /* Case A: 0-BAR Stub ACPI -> STUB_ACPI with STRICTLY 0 MMIO reads & 0 writes */
    {
        mock_init(&m, m2);
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.bars_mapped_mask = 0u;
        cfg.el2_ane_enabled  = false;
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_STUB_ACPI);
        CHECK(apple_ane_hw_bringup(&hw, NULL, 100ULL) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_STUB_ACPI);
        CHECK(m.total_reads == 0u && m.total_writes == 0u);

        /* Submitting a task in STUB_ACPI cleanly returns HW_GATED with 0 MMIO */
        apple_ane_task_params_t tp;
        uint64_t fence = 0ULL;
        memset(&tp, 0, sizeof(tp));
        tp.program_iova = 0x0801000000ULL;
        tp.program_size = 64u;
        tp.td_count = 1u;
        tp.binding_count = 1u;
        tp.binding_iovas[0] = 0x0801010000ULL;
        CHECK(apple_ane_hw_submit_task(&hw, &tp, 200ULL, &fence) == APPLE_ANE_ERR_HW_GATED);
        CHECK(m.total_reads == 0u && m.total_writes == 0u);

        apple_ane_get_caps_t caps;
        memset(&caps, 0, sizeof(caps));
        apple_ane_hw_fill_caps(&hw, &caps);
        CHECK(caps.hw_state == APPLE_ANE_STATE_STUB_ACPI);
        CHECK((caps.cap_flags & APPLE_ANE_CAP_STUB_MODE) != 0ULL);
        CHECK((caps.cap_flags & APPLE_ANE_CAP_HW_ACTIVE) == 0ULL);
    }

    /* Case B: Legacy ACPI\APPL8900 (COM0 UART0 @ 0x235200000) -> 0 matched BARs -> 0 MMIO */
    {
        mock_init(&m, m2);
        uint32_t matched_mask = 0u;
        uint32_t bank = 0u;
        if (apple_ane_soc_match_bar(m2, 0x0235200000ULL, 0x4000u, &bank)) {
            matched_mask |= APPLE_ANE_BANK_BIT(bank);
        }
        CHECK(matched_mask == 0u);
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { matched_mask, true, true, 0u, 0u };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_STUB_ACPI);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_OK);
        CHECK(m.total_reads == 0u && m.total_writes == 0u);
    }

    uint32_t full_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT) |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BRD) |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BWR);

    /* Case C: BARs mapped, EL2 HV_WIN_FLAG_ANE gate CLOSED -> 0 MMIO reads anywhere! */
    {
        mock_init(&m, m2);
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, false, false, 0u, 0u };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_BARS_MAPPED);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_ERR_HW_GATED);
        CHECK(hw.state == APPLE_ANE_STATE_HW_GATED);
        CHECK(m.total_reads == 0u && m.total_writes == 0u);
    }

    /* Case D: EL2 gate OPEN, PMGR domains OFF, allow_pmgr_power=false ->
     * Reads PMGR ONLY; STRICTLY 0 reads to ANE or DART-ANE (no AppleCamera SError!) */
    {
        mock_init(&m, m2);
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, true, false, 0u, 0u };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_ERR_HW_GATED);
        CHECK(hw.state == APPLE_ANE_STATE_HW_GATED);
        CHECK(m.read_counts[APPLE_ANE_BANK_PMGR] > 0u);
        CHECK(m.read_counts[APPLE_ANE_BANK_ENGINE] == 0u);
        CHECK(m.read_counts[APPLE_ANE_BANK_DART_LLT] == 0u);
        CHECK(m.read_counts[APPLE_ANE_BANK_DART_BRD] == 0u);
        CHECK(m.read_counts[APPLE_ANE_BANK_DART_BWR] == 0u);
        CHECK(m.total_writes == 0u);
    }

    /* Case E: PMGR returns 0xFFFFFFFF -> cleanly gated with 0 ANE/DART reads */
    {
        mock_init(&m, m2);
        m.pmgr[0].return_all_ones = true;
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_ERR_HW_GATED);
        CHECK(hw.state == APPLE_ANE_STATE_HW_GATED);
        CHECK(m.read_counts[APPLE_ANE_BANK_ENGINE] == 0u);
        CHECK(m.read_counts[APPLE_ANE_BANK_DART_LLT] == 0u);
    }

    /* Case F: PMGR power-on failure on ANE_CPU rolls back ANE_SYS & MMX child-first */
    {
        mock_init(&m, m2);
        m.pmgr[2].fail_power_on = true; /* ANE_CPU fails to come up */
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_ERR_TIMEOUT);
        CHECK(hw.state == APPLE_ANE_STATE_HW_GATED);
        CHECK(!apple_ane_pmgr_domain_is_active(&ops, &m2->pmgr[0])); /* MMX rolled back OFF */
        CHECK(!apple_ane_pmgr_domain_is_active(&ops, &m2->pmgr[1])); /* ANE_SYS rolled back OFF */
        CHECK(m.read_counts[APPLE_ANE_BANK_ENGINE] == 0u);
        CHECK(m.read_counts[APPLE_ANE_BANK_DART_LLT] == 0u);
    }

    host_pt_pool_free(&hp);
}

/* ==========================================================================
 * Test 5: Full Mock H14 ANE Bring-Up, TD/TQ Submit, IRQ, Fence, D3, Watchdog
 * ========================================================================== */

static void test_full_h14_ane_bringup_submit_irq_fence_watchdog_d3(void)
{
    const apple_ane_soc_profile_t *m2 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    mock_ane_hw_t m;
    mock_init(&m, m2);
    apple_ane_mmio_ops_t ops = mock_make_ops(&m);
    host_pt_pool_t hp;
    host_pt_pool_init(&hp, 0x000810000000ULL);

    uint32_t full_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT) |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BRD) |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BWR);

    apple_ane_hw_t hw;
    apple_ane_hw_config_t cfg = { full_mask, true, true, 2000u, 2000u };
    CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_BARS_MAPPED);

    /* 1. Full staged bring-up: verify parent-first PMGR order MMX -> ANE_SYS -> ANE_CPU */
    CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 1000ULL) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_RUNNING);
    CHECK(m.pmgr_seq_len == 3u);
    CHECK(m.pmgr_seq_log[0] == 0x0368u && m.pmgr_seq_on[0] == true); /* MMX */
    CHECK(m.pmgr_seq_log[1] == 0x04A8u && m.pmgr_seq_on[1] == true); /* ANE_SYS */
    CHECK(m.pmgr_seq_log[2] == 0xC008u && m.pmgr_seq_on[2] == true); /* ANE_CPU */
    CHECK((m.tm_ctrl & (ANE_TM_CTRL_ENABLE | ANE_TM_CTRL_TQ_ENABLE)) ==
          (ANE_TM_CTRL_ENABLE | ANE_TM_CTRL_TQ_ENABLE));
    CHECK(m.tm_irq_mask == ANE_TM_IRQ_ALL);

    /* 2. Map surfaces through DART-ANE (program, weights, input, output) */
    uint64_t prog_iova = 0ULL, wts_iova = 0ULL, in_iova = 0ULL, out_iova = 0ULL;
    CHECK(apple_ane_dart_map(&hw.dart, 0u, 0x000840000000ULL, 0x10000ULL, AANE_DART_PROT_READ, &prog_iova) == APPLE_ANE_OK);
    CHECK(apple_ane_dart_map(&hw.dart, 0u, 0x000841000000ULL, 0x40000ULL, AANE_DART_PROT_READ, &wts_iova) == APPLE_ANE_OK);
    CHECK(apple_ane_dart_map(&hw.dart, 0u, 0x000842000000ULL, 0x08000ULL, AANE_DART_PROT_READ, &in_iova) == APPLE_ANE_OK);
    CHECK(apple_ane_dart_map(&hw.dart, 0u, 0x000843000000ULL, 0x08000ULL, AANE_DART_PROT_RW, &out_iova) == APPLE_ANE_OK);

    /* 3. Verify TD builder rejection of invalid parameters */
    apple_ane_td_t td;
    apple_ane_task_params_t bad;
    memset(&bad, 0, sizeof(bad));
    bad.queue_id = 8u; /* Invalid >= 8 */
    CHECK(apple_ane_td_build(&td, &bad, 1u) == APPLE_ANE_ERR_OUT_OF_RANGE);
    bad.queue_id = 0u;
    bad.program_iova = prog_iova + 16u; /* Misaligned (must be 64B) */
    bad.program_size = 256u;
    bad.td_count = 1u;
    bad.binding_count = 1u;
    bad.binding_iovas[0] = in_iova;
    CHECK(apple_ane_td_build(&td, &bad, 1u) == APPLE_ANE_ERR_MISALIGNED);

    /* 4. Submit 2 tasks on TQ0 and TQ7, inspect mock registers, then complete via IRQ */
    apple_ane_task_params_t tp;
    memset(&tp, 0, sizeof(tp));
    tp.queue_id         = 0u;
    tp.task_flags       = APPLE_ANE_TASK_FLAG_REALTIME | APPLE_ANE_TASK_FLAG_FENCE_IRQ;
    tp.program_iova     = prog_iova;
    tp.program_size     = 4096u;
    tp.weights_iova     = wts_iova;
    tp.td_count         = 4u;
    tp.binding_count    = 2u;
    tp.binding_iovas[0] = in_iova;
    tp.binding_iovas[1] = out_iova;

    uint64_t fence1 = 0ULL, fence2 = 0ULL;
    CHECK(apple_ane_hw_submit_task(&hw, &tp, 1010ULL, &fence1) == APPLE_ANE_OK);
    CHECK(fence1 == 1ULL);
    CHECK(!apple_ane_hw_is_fence_signaled(&hw, fence1));
    CHECK(m.tq[0].enqueue_count == 1u);
    CHECK(((uint64_t)m.tq[0].bar1_lo[0] | ((uint64_t)m.tq[0].bar1_hi[0] << 32u)) == in_iova);
    CHECK(((uint64_t)m.tq[0].bar1_lo[1] | ((uint64_t)m.tq[0].bar1_hi[1] << 32u)) == out_iova);
    CHECK(((uint64_t)m.tq[0].td_addr_lo | ((uint64_t)m.tq[0].td_addr_hi << 32u)) == prog_iova);

    tp.queue_id = 7u;
    CHECK(apple_ane_hw_submit_task(&hw, &tp, 1015ULL, &fence2) == APPLE_ANE_OK);
    CHECK(fence2 == 2ULL);
    CHECK(m.tq[7].enqueue_count == 1u);
    CHECK(hw.in_flight == 2u);

    /* Cannot enter D3 idle while tasks are in flight! */
    CHECK(apple_ane_hw_enter_idle_d3(&hw) == APPLE_ANE_ERR_BUSY);

    /* Simulate completion IRQ retiring both tasks up to tag 2 */
    m.tm_completed_tag = 2u;
    m.tm_irq_status    = ANE_TM_IRQ_TASK_DONE;
    uint32_t done_cnt = 0u;
    CHECK(apple_ane_hw_handle_irq(&hw, 1020ULL, &done_cnt) == APPLE_ANE_OK);
    CHECK(done_cnt == 2u);
    CHECK(hw.in_flight == 0u);
    CHECK(apple_ane_hw_is_fence_signaled(&hw, fence1));
    CHECK(apple_ane_hw_is_fence_signaled(&hw, fence2));
    CHECK(m.tm_irq_status == 0u); /* Cleared! */

    /* 5. D0 -> D3 0 mW idle gating (child-first ANE_CPU -> ANE_SYS -> MMX) & auto-wake! */
    m.pmgr_seq_len = 0u;
    CHECK(apple_ane_hw_maybe_idle_d3(&hw, 2500ULL) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_RUNNING); /* Only 1480 ms elapsed < 2000 ms */
    CHECK(apple_ane_hw_maybe_idle_d3(&hw, 3100ULL) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_IDLE_D3);
    CHECK(hw.d3_idle_entries == 1u);
    CHECK(m.pmgr_seq_len == 3u);
    CHECK(m.pmgr_seq_log[0] == 0xC008u && m.pmgr_seq_on[0] == false); /* ANE_CPU off first */
    CHECK(m.pmgr_seq_log[1] == 0x04A8u && m.pmgr_seq_on[1] == false); /* ANE_SYS off second */
    CHECK(m.pmgr_seq_log[2] == 0x0368u && m.pmgr_seq_on[2] == false); /* MMX off last */

    /* Submitting a new task while in IDLE_D3 transparently wakes back to D0 & preserves DART! */
    uint64_t fence3 = 0ULL;
    CHECK(apple_ane_hw_submit_task(&hw, &tp, 3500ULL, &fence3) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_RUNNING);
    CHECK(fence3 == 3ULL);
    uint64_t pa_verify = 0ULL;
    CHECK(apple_ane_dart_translate(&hw.dart, 0u, out_iova, &pa_verify) == APPLE_ANE_OK);
    CHECK(pa_verify == 0x000843000000ULL);

    /* Simulate DART fault IRQ on task 3 */
    m.dart[0].error_reg = AANE_DART_T8110_ERROR_FLAG | 0x0002u;
    m.dart[0].error_lo  = 0x01050000u;
    m.dart[0].error_hi  = 0x00000008u;
    m.tm_irq_status     = ANE_TM_IRQ_DART_FAULT;
    CHECK(apple_ane_hw_handle_irq(&hw, 3510ULL, &done_cnt) == APPLE_ANE_ERR_DART_FAULT);
    CHECK(hw.dart.fault_count == 1u && hw.tasks_failed == 1u && hw.in_flight == 0u);

    /* 6. Watchdog timeout recovery & 5-reset storm guard -> FAULTED */
    uint64_t t = 4000ULL;
    for (uint32_t r = 1u; r <= APPLE_ANE_MAX_CONSEC_RESETS; ++r) {
        uint64_t f = 0ULL;
        bool reset_done = false;
        CHECK(apple_ane_hw_submit_task(&hw, &tp, t, &f) == APPLE_ANE_OK);
        /* Not timed out yet at +1000 ms */
        CHECK(apple_ane_hw_check_watchdog(&hw, t + 1000ULL, &reset_done) == APPLE_ANE_OK);
        CHECK(!reset_done);
        /* Timed out at +2500 ms */
        apple_ane_status_t wst = apple_ane_hw_check_watchdog(&hw, t + 2500ULL, &reset_done);
        CHECK(reset_done == true);
        CHECK(apple_ane_hw_is_fence_signaled(&hw, f));
        if (r < APPLE_ANE_MAX_CONSEC_RESETS) {
            CHECK(wst == APPLE_ANE_ERR_TIMEOUT);
            CHECK(hw.state == APPLE_ANE_STATE_RUNNING);
        } else {
            CHECK(wst == APPLE_ANE_ERR_HW_FAULT);
            CHECK(hw.state == APPLE_ANE_STATE_FAULTED);
        }
        t += 3000ULL;
    }
    CHECK(hw.watchdog_resets == APPLE_ANE_MAX_CONSEC_RESETS);
    CHECK(m.pmgr_reset_count == APPLE_ANE_MAX_CONSEC_RESETS - 1u);

    /* Once FAULTED, further submits are strictly blocked */
    uint64_t blocked_fence = 0ULL;
    CHECK(apple_ane_hw_submit_task(&hw, &tp, t, &blocked_fence) == APPLE_ANE_ERR_HW_FAULT);

    CHECK(apple_ane_hw_shutdown(&hw) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_UNINIT);
    host_pt_pool_free(&hp);
}

/* ==========================================================================
 * Test 6: End-to-End IOCTL Caps & Stats Snapshot Verification
 * ========================================================================== */

static void test_ioctl_caps_and_stats_snapshot(void)
{
    const apple_ane_soc_profile_t *m2 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    mock_ane_hw_t m;
    mock_init(&m, m2);
    apple_ane_mmio_ops_t ops = mock_make_ops(&m);
    host_pt_pool_t hp;
    host_pt_pool_init(&hp, 0x000810000000ULL);

    uint32_t full_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT);

    apple_ane_hw_t hw;
    apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u };
    CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
    CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 500ULL) == APPLE_ANE_OK);

    apple_ane_get_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    caps.hdr.magic       = APPLE_ANE_IOCTL_MAGIC;
    caps.hdr.abi_version = APPLE_ANE_ABI_VERSION;
    caps.hdr.struct_size = (uint32_t)sizeof(caps);
    CHECK(apple_ane_validate_ioctl_hdr(&caps.hdr, sizeof(caps), sizeof(caps)) == APPLE_ANE_OK);
    apple_ane_hw_fill_caps(&hw, &caps);
    CHECK(caps.soc_id == APPLE_ANE_SOC_T8112);
    CHECK(caps.ane_gen == APPLE_ANE_GEN_H14);
    CHECK(caps.ane_type == 0x80u);
    CHECK(caps.core_count == 16u);
    CHECK(caps.peak_tops_x10 == 158u);
    CHECK(caps.hw_state == APPLE_ANE_STATE_RUNNING);
    CHECK((caps.cap_flags & APPLE_ANE_CAP_HW_ACTIVE) != 0ULL);
    CHECK((caps.cap_flags & APPLE_ANE_CAP_STUB_MODE) == 0ULL);
    CHECK(caps.remapped_spi == 722u);
    CHECK(caps.dart_page_size == 16384u);

    apple_ane_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    stats.hdr.magic       = APPLE_ANE_IOCTL_MAGIC;
    stats.hdr.abi_version = APPLE_ANE_ABI_VERSION;
    stats.hdr.struct_size = (uint32_t)sizeof(stats);
    CHECK(apple_ane_validate_ioctl_hdr(&stats.hdr, sizeof(stats), sizeof(stats)) == APPLE_ANE_OK);
    apple_ane_hw_fill_stats(&hw, 2u, &stats);
    CHECK(stats.hw_state == APPLE_ANE_STATE_RUNNING);
    CHECK(stats.active_surfaces == 2u);
    CHECK(stats.dart_tlb_flushes == 1u);

    host_pt_pool_free(&hp);
}

/* ==========================================================================
 * Test 7: Locked DART Guard, Ring Full & TQ Backpressure, TM Fault Sentinels
 * ========================================================================== */

static void test_dart_locked_ring_backpressure_and_sentinels(void)
{
    const apple_ane_soc_profile_t *m2 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    mock_ane_hw_t m;
    apple_ane_mmio_ops_t ops = mock_make_ops(&m);
    host_pt_pool_t hp;
    host_pt_pool_init(&hp, 0x000810000000ULL);

    uint32_t full_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT);

    /* 1. Locked DART must NOT overwrite pre-existing TTBR/TCR */
    mock_init(&m, m2);
    m.dart[0].protect = AANE_DART_T8110_PROTECT_TTBR;
    m.dart[0].ttbr[0] = 0x12345679u;
    m.dart[0].tcr[0]  = 0x00000001u;
    apple_ane_dart_t dart;
    CHECK(apple_ane_dart_init(&dart, &m2->dart, &ops,
                              APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT), &hp.pool) == APPLE_ANE_OK);
    CHECK(dart.locked == true);
    CHECK(m.dart[0].ttbr[0] == 0x12345679u);
    CHECK(m.dart[0].tcr[0] == 0x00000001u);

    /* 2. TM_INFO == 0xFFFFFFFF bus fault sentinel during bring-up -> HW_GATED */
    mock_init(&m, m2);
    m.tm_info = 0xFFFFFFFFu;
    apple_ane_hw_t hw;
    apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u };
    CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
    CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_ERR_HW_FAULT);
    CHECK(hw.state == APPLE_ANE_STATE_HW_GATED);

    /* 3. Ring-full (32 in-flight) & hardware TQ_STATUS_FULL backpressure */
    mock_init(&m, m2);
    CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
    CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_OK);

    apple_ane_task_params_t tp;
    memset(&tp, 0, sizeof(tp));
    tp.queue_id         = 2u;
    tp.program_iova     = 0x0801000000ULL;
    tp.program_size     = 512u;
    tp.td_count         = 1u;
    tp.binding_count    = 1u;
    tp.binding_iovas[0] = 0x0801010000ULL;

    /* Hardware TQ full -> BUSY without incrementing in_flight */
    m.tq[2].status = ANE_TQ_STATUS_FULL;
    uint64_t f = 0ULL;
    CHECK(apple_ane_hw_submit_task(&hw, &tp, 200ULL, &f) == APPLE_ANE_ERR_BUSY);
    CHECK(hw.in_flight == 0u);
    m.tq[2].status = 0u;

    /* Fill all 32 ring slots; 33rd must return BUSY */
    for (uint32_t i = 0u; i < APPLE_ANE_RING_DEPTH; ++i) {
        CHECK(apple_ane_hw_submit_task(&hw, &tp, 200ULL + i, &f) == APPLE_ANE_OK);
        CHECK(f == (uint64_t)(i + 1u));
    }
    CHECK(hw.in_flight == APPLE_ANE_RING_DEPTH);
    CHECK(apple_ane_hw_submit_task(&hw, &tp, 300ULL, &f) == APPLE_ANE_ERR_BUSY);

    /* Complete all 32 slots via IRQ tag=32 -> ring drains cleanly & accepts slot 33 */
    m.tm_completed_tag = 32u;
    m.tm_irq_status    = ANE_TM_IRQ_TASK_DONE;
    uint32_t done_cnt = 0u;
    CHECK(apple_ane_hw_handle_irq(&hw, 310ULL, &done_cnt) == APPLE_ANE_OK);
    CHECK(done_cnt == APPLE_ANE_RING_DEPTH);
    CHECK(hw.in_flight == 0u);
    CHECK(apple_ane_hw_submit_task(&hw, &tp, 320ULL, &f) == APPLE_ANE_OK);
    CHECK(f == 33ULL);

    host_pt_pool_free(&hp);
}

/* ==========================================================================
 * Test 8: H16 (0x110) T6040/T6041 TQ Descriptor & 42-Bit PA Verification
 * ========================================================================== */

static void test_h16_t6040_t6041_tq_and_42bit_pa(void)
{
    const apple_ane_soc_profile_t *m4pro = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T6040);
    CHECK(m4pro != NULL);
    CHECK(m4pro->ane_type == 0x110u && m4pro->pa_bits == 42u);

    mock_ane_hw_t m;
    mock_init(&m, m4pro);
    m.tm_info = 0x48313600u | (m4pro->ane_type & 0xFFu); /* H16 */
    apple_ane_mmio_ops_t ops = mock_make_ops(&m);

    host_pt_pool_t hp;
    host_pt_pool_init(&hp, 0x01000000000ULL); /* Exact 40-bit/42-bit boundary PA */

    uint32_t full_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT) |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BRD) |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BWR) |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_AUX0)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_AUX1)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_AUX2)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_AUX3);

    apple_ane_hw_t hw;
    apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u };
    CHECK(apple_ane_hw_init(&hw, m4pro, &ops, &cfg) == APPLE_ANE_OK);
    CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_RUNNING);

    /* Map high 42-bit PAs (starting at exact 0x10000000000ULL = 1 TiB) */
    uint64_t prog_pa    = 0x01000000000ULL;
    uint64_t weights_pa = 0x02000000000ULL;
    uint64_t tensor_pa  = 0x03FFFFFC000ULL; /* Top of 42-bit PA space */
    uint64_t prog_iova = 0ULL, weights_iova = 0ULL, tensor_iova = 0ULL;
    CHECK(apple_ane_dart_map(&hw.dart, 0u, prog_pa, 0x8000ULL, AANE_DART_PROT_READ, &prog_iova) == APPLE_ANE_OK);
    CHECK(apple_ane_dart_map(&hw.dart, 0u, weights_pa, 0x10000ULL, AANE_DART_PROT_READ, &weights_iova) == APPLE_ANE_OK);
    CHECK(apple_ane_dart_map(&hw.dart, 0u, tensor_pa, 0x4000ULL, AANE_DART_PROT_RW, &tensor_iova) == APPLE_ANE_OK);
    /* Bit 42 (0x040000000000ULL) MUST be rejected as out-of-range for 42-bit PA */
    uint64_t bad_iova = 0ULL;
    CHECK(apple_ane_dart_map(&hw.dart, 0u, 0x040000000000ULL, 0x4000ULL, AANE_DART_PROT_RW, &bad_iova) == APPLE_ANE_ERR_OUT_OF_RANGE);

    uint64_t pa_verify = 0ULL;
    CHECK(apple_ane_dart_translate(&hw.dart, 0u, prog_iova + 0x100u, &pa_verify) == APPLE_ANE_OK);
    CHECK(pa_verify == prog_pa + 0x100u);
    CHECK(apple_ane_dart_translate(&hw.dart, 0u, tensor_iova + 0x80u, &pa_verify) == APPLE_ANE_OK);
    CHECK(pa_verify == tensor_pa + 0x80u);

    /* Verify H16 TQ descriptor fields and submit on TQ1 */
    apple_ane_task_params_t tp;
    memset(&tp, 0, sizeof(tp));
    tp.queue_id         = 1u;
    tp.task_flags       = APPLE_ANE_TASK_FLAG_REALTIME | APPLE_ANE_TASK_FLAG_FENCE_IRQ;
    tp.program_iova     = prog_iova;
    tp.program_size     = 8192u;
    tp.weights_iova     = weights_iova;
    tp.td_count         = 2u;
    tp.binding_count    = 1u;
    tp.binding_iovas[0] = tensor_iova;

    apple_ane_td_t td;
    CHECK(apple_ane_td_build(&td, &tp, 7u) == APPLE_ANE_OK);
    CHECK((td.queue_and_flags >> 24u) == APPLE_ANE_TD_MAGIC);
    CHECK((td.queue_and_flags & 0x7u) == 1u);
    CHECK(((td.queue_and_flags >> 16u) & 0xFFu) == tp.task_flags);

    uint64_t fence = 0ULL;
    CHECK(apple_ane_hw_submit_task(&hw, &tp, 200ULL, &fence) == APPLE_ANE_OK);
    CHECK(fence == 1ULL);
    CHECK(m.tq[1].enqueue_count == 1u);
    CHECK(((uint64_t)m.tq[1].td_addr_lo | ((uint64_t)m.tq[1].td_addr_hi << 32u)) == prog_iova);
    CHECK(((uint64_t)m.tq[1].weights_lo | ((uint64_t)m.tq[1].weights_hi << 32u)) == weights_iova);
    CHECK(((uint64_t)m.tq[1].bar1_lo[0] | ((uint64_t)m.tq[1].bar1_hi[0] << 32u)) == tensor_iova);

    m.tm_completed_tag = 1u;
    m.tm_irq_status    = ANE_TM_IRQ_TASK_DONE;
    uint32_t done_cnt  = 0u;
    CHECK(apple_ane_hw_handle_irq(&hw, 210ULL, &done_cnt) == APPLE_ANE_OK);
    CHECK(done_cnt == 1u);
    CHECK(apple_ane_hw_is_fence_signaled(&hw, fence));

    apple_ane_get_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    apple_ane_hw_fill_caps(&hw, &caps);
    CHECK(caps.soc_id == APPLE_ANE_SOC_T6040);
    CHECK(caps.ane_gen == APPLE_ANE_GEN_H16);
    CHECK(caps.ane_type == 0x110u);
    CHECK((caps.cap_flags & APPLE_ANE_CAP_BF16) != 0ULL);

    host_pt_pool_free(&hp);
}

int main(void)
{
    printf("=== AppleAne (Apple Neural Engine NPU) Host ASan/UBSan Test Suite ===\n");
    RUN_TEST(test_soc_profiles_and_live_adt_truth);
    RUN_TEST(test_ioctl_abi_and_validation);
    RUN_TEST(test_dart_t8110_and_t8020_2level_pagetables);
    RUN_TEST(test_safe_stub_acpi_and_serror_guards);
    RUN_TEST(test_full_h14_ane_bringup_submit_irq_fence_watchdog_d3);
    RUN_TEST(test_ioctl_caps_and_stats_snapshot);
    RUN_TEST(test_dart_locked_ring_backpressure_and_sentinels);
    RUN_TEST(test_h16_t6040_t6041_tq_and_42bit_pa);
    printf("=== ALL %u TESTS PASSED (%u assertions, 0 failures) ===\n",
           g_tests_passed, g_assertions);
    return 0;
}
