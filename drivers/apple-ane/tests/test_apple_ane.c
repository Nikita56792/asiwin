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
#include "apple_ane_ep.h"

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

    /* H14/H16 ANE RTKit Mailbox + TM + 8x TQ registers */
    bool              rtkit_mailbox_present;
    bool              rtkit_no_reply;
    bool              rtkit_inject_crash;
    bool              rtkit_bad_reply_op;
    uint32_t          rtkit_ctrl;
    uint32_t          rtkit_status;
    uint32_t          rtkit_rx0;
    uint32_t          rtkit_rx1;
    uint32_t          rtkit_tx0_latch;
    uint32_t          rtkit_tx_count;
    uint8_t           rtkit_tx_ep_log[8];
    uint8_t           rtkit_tx_op_log[8];
    uint64_t          rtkit_tx_pay_log[8];
    uint32_t          tm_info;
    uint32_t          tm_ctrl;
    uint32_t          tm_status;
    uint32_t          tm_irq_status;
    uint32_t          tm_irq_mask;
    uint32_t          tm_completed_tag;
    uint32_t          tm_error_code;
    uint32_t          h16_id_reg;
    uint32_t          h16_tm_reads;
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
        uint32_t va_bits = (soc->dart.vm_base >= AANE_DART_L1_SPAN_BYTES)
                               ? ((soc->soc_id == APPLE_ANE_SOC_T8132) ? 41u : 42u)
                               : 36u;
        uint32_t ver_maj = (soc->ane_gen >= APPLE_ANE_GEN_H16) ? 2u : 1u;
        m->dart[d].params1 = (AANE_DART_PARAMS1_16K_PS << AANE_DART_PARAMS1_PS_SHIFT) | 0x00020001u;
        m->dart[d].params2 = 0x00000001u;
        /* Exact hardware DART_T8110_PARAMS3: PA=[29:24], VA=[21:16], MAJ=[15:8], MIN=[7:0] */
        m->dart[d].params3 = ((soc->pa_bits & AANE_DART_T8110_P3_PA_MASK) << AANE_DART_T8110_P3_PA_SHIFT) |
                             ((va_bits & AANE_DART_T8110_P3_VA_MASK) << AANE_DART_T8110_P3_VA_SHIFT) |
                             ((ver_maj & AANE_DART_T8110_P3_MAJ_MASK) << AANE_DART_T8110_P3_MAJ_SHIFT) |
                             0u;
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
        if (off == 0x0000u) return m->h16_id_reg;
        if (off >= ANE_REG_TM_INFO) m->h16_tm_reads++;
        if (off == ANE_REG_RTKIT_CTRL) return m->rtkit_ctrl;
        if (off == ANE_REG_RTKIT_STATUS) {
            uint32_t st = m->rtkit_status;
            if (m->rtkit_mailbox_present) {
                st |= ANE_RTKIT_STAT_MAILBOX_PRESENT;
            }
            return st;
        }
        if (off == ANE_REG_RTKIT_RX_MSG0) return m->rtkit_rx0;
        if (off == ANE_REG_RTKIT_RX_MSG1) {
            uint32_t rx1 = m->rtkit_rx1;
            m->rtkit_status &= ~ANE_RTKIT_STAT_RX_READY;
            return rx1;
        }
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
        if (off == ANE_REG_RTKIT_CTRL) {
            m->rtkit_ctrl = val;
        } else if (off == ANE_REG_RTKIT_TX_MSG0) {
            m->rtkit_tx0_latch = val;
        } else if (off == ANE_REG_RTKIT_TX_MSG1) {
            if ((val & ANE_RTKIT_TX_SEND_BIT) != 0u) {
                uint8_t tx_ep  = (uint8_t)(val & 0xFFu);
                uint8_t tx_op  = (uint8_t)((val >> 16u) & 0xFFu);
                uint64_t tx_pay = (uint64_t)m->rtkit_tx0_latch |
                                  (((uint64_t)((val >> 8u) & 0xFFu)) << 32u);
                if (m->rtkit_tx_count < 8u) {
                    m->rtkit_tx_ep_log[m->rtkit_tx_count]  = tx_ep;
                    m->rtkit_tx_op_log[m->rtkit_tx_count]  = tx_op;
                    m->rtkit_tx_pay_log[m->rtkit_tx_count] = tx_pay;
                }
                m->rtkit_tx_count++;

                if (!m->rtkit_no_reply) {
                    uint8_t rx_ep = tx_ep;
                    uint8_t rx_op = 0u;
                    uint64_t rx_pay = tx_pay;
                    if (m->rtkit_inject_crash) {
                        rx_ep = ANE_RTKIT_EP_CRASHLOG;
                        rx_op = ANE_RTKIT_MSG_CRASH;
                        rx_pay = 0xBAD0ULL;
                    } else if (m->rtkit_bad_reply_op) {
                        rx_op = 0x7Fu;
                    } else if (tx_op == ANE_RTKIT_MSG_HELLO) {
                        rx_op = ANE_RTKIT_MSG_HELLO_ACK;
                        rx_pay = (uint64_t)ANE_RTKIT_PROTO_VER;
                    } else if (tx_op == ANE_RTKIT_MSG_EP_START) {
                        rx_op = ANE_RTKIT_MSG_EP_ACK;
                        rx_pay = tx_pay;
                    } else if (tx_op == ANE_RTKIT_MSG_PWR_STATE) {
                        rx_op = ANE_RTKIT_MSG_PWR_ACK;
                        rx_pay = tx_pay;
                        m->rtkit_status |= ANE_RTKIT_STAT_BOOTED;
                    }
                    m->rtkit_rx0 = (uint32_t)(rx_pay & 0xFFFFFFFFULL);
                    m->rtkit_rx1 = ((uint32_t)rx_ep) |
                                   (((uint32_t)((rx_pay >> 32u) & 0xFFULL)) << 8u) |
                                   (((uint32_t)rx_op) << 16u);
                    m->rtkit_status |= ANE_RTKIT_STAT_RX_READY;
                }
            }
        } else if (off == ANE_REG_TM_CTRL) m->tm_ctrl = val;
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

/* Host backing pool for 2/3-level 16 KiB DART page tables */
typedef struct host_pt_pool {
    uint64_t *l0_mem;
    uint64_t *l1_mem;
    uint64_t *l2_mem[4];
    apple_ane_dart_pt_pool_t pool;
} host_pt_pool_t;

static void host_pt_pool_init(host_pt_pool_t *hp, uint64_t pa_base)
{
    memset(hp, 0, sizeof(*hp));
    hp->l0_mem = (uint64_t *)calloc(AANE_DART_ENTRIES_PER_TABLE, sizeof(uint64_t));
    hp->l1_mem = (uint64_t *)calloc(AANE_DART_ENTRIES_PER_TABLE, sizeof(uint64_t));
    CHECK(hp->l0_mem != NULL && hp->l1_mem != NULL);
    hp->pool.l0_va    = hp->l0_mem;
    hp->pool.l0_pa    = pa_base + (5ULL * AANE_DART_PAGE_SIZE);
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
    free(hp->l0_mem);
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
    CHECK(m2->dart.has_bypass == true && m2->dart.bypass_sid == 15u);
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

    /* T8132 (Apple M4 / Mac16,13 live binary ADT verified) */
    const apple_ane_soc_profile_t *m4 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8132);
    CHECK(m4 != NULL);
    CHECK(m4->live_adt_verified == true);
    CHECK(m4->ane_gen == APPLE_ANE_GEN_H16);
    CHECK(m4->ane_type == 0x100u);
    CHECK(m4->engine_base == 0x0500000000ULL);
    CHECK(m4->engine_raw_size == 0x02000000u);
    CHECK(m4->engine_base + m4->engine_trim_size == m4->dart.llt_base);
    CHECK(m4->pmgr_base == 0x0380700000ULL);
    CHECK(m4->pmgr_perf_base == 0x0380724000ULL);
    CHECK(m4->aux_regs[0].base == 0x03803C0000ULL && m4->aux_regs[0].size == 0x00030000u);
    CHECK(m4->ane_irq_aic == 629u);
    CHECK(m4->dart.irq_aic == 630u);
    CHECK(m4->dart.dart_id == 25u);
    CHECK(m4->dart.has_bypass == true && m4->dart.bypass_sid == 10u);
    CHECK(m4->dart.active_sid_count == 2u && m4->dart.active_sids[0] == 0u && m4->dart.active_sids[1] == 11u);
    CHECK(m4max->dart.has_bypass == true && m4max->dart.bypass_sid == 15u);
    CHECK(apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8103)->dart.has_bypass == false);
    CHECK(m4->dart.vm_base == 0x010000000000ULL);
    CHECK(m4->dart.vm_size == 0x030000000000ULL);
    CHECK(m4->dart.llt_base == 0x0501800000ULL);
    CHECK(m4->dart.brd_base == 0x0501820000ULL);
    CHECK(m4->dart.bwr_base == 0x0501840000ULL);
    CHECK(m4->dart.dapf_base == 0x0501810000ULL);
    CHECK(m4->pmgr_count == 2u);
    CHECK(m4->pmgr[0].gate_id == 0x124u && m4->pmgr[0].ps_phys == 0x0380700570ULL &&
          m4->pmgr[0].ps_offset == 0x0570u);
    CHECK(m4->pmgr[1].gate_id == 0x18Cu && m4->pmgr[1].ps_phys == 0x038070C008ULL &&
          m4->pmgr[1].ps_offset == 0xC008u && m4->pmgr[1].parent_id == 0x124u);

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

    /* T8132 Mac16,13 live-silicon BAR matching */
    CHECK(apple_ane_soc_match_bar(m4, 0x0500000000ULL, 0x01800000u, &bank) && bank == APPLE_ANE_BANK_ENGINE);
    CHECK(apple_ane_soc_match_bar(m4, 0x0380700000ULL, 0x00018000u, &bank) && bank == APPLE_ANE_BANK_PMGR);
    CHECK(apple_ane_soc_match_bar(m4, 0x0380724000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_PMGR_PERF);
    CHECK(apple_ane_soc_match_bar(m4, 0x03803C0000ULL, 0x00030000u, &bank) && bank == APPLE_ANE_BANK_AUX0);
    CHECK(apple_ane_soc_match_bar(m4, 0x0501800000ULL, 0x0000C000u, &bank) && bank == APPLE_ANE_BANK_DART_LLT);
    CHECK(apple_ane_soc_match_bar(m4, 0x0501820000ULL, 0x0000C000u, &bank) && bank == APPLE_ANE_BANK_DART_BRD);
    CHECK(apple_ane_soc_match_bar(m4, 0x0501840000ULL, 0x0000C000u, &bank) && bank == APPLE_ANE_BANK_DART_BWR);
    CHECK(apple_ane_soc_match_bar(m4, 0x0501810000ULL, 0x00004000u, &bank) && bank == APPLE_ANE_BANK_DAPF_LLT);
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

    /* Signature checks (exact hardware PARAMS3: PA=[29:24], VA=[21:16], MAJ=[15:8], MIN=[7:0]) */
    {
        const uint32_t p3_m2     = (36u << 24u) | (36u << 16u) | (1u << 8u) | 0u;
        const uint32_t p3_m4     = (42u << 24u) | (41u << 16u) | (2u << 8u) | 0u; /* Live M4 T8132 */
        const uint32_t p3_m4max  = (42u << 24u) | (42u << 16u) | (2u << 8u) | 1u; /* M4 Max minor=1 */
        const uint32_t p3_bad_pa = (32u << 24u) | (36u << 16u) | (1u << 8u) | 0u; /* PA < 36 */
        CHECK(!apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, 0xFFFFFFFFu, 0u, p3_m2, 16u));
        CHECK(!apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, 0u, 0u, p3_m2, 16u)); /* 4K not 16K */
        CHECK(!apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, (2u << 24u), 0u, p3_m4, 16u)); /* Bogus legacy 2 rejected */
        CHECK(!apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, (14u << 24u), 0u, p3_bad_pa, 16u));
        CHECK(!apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, (14u << 24u), 0u, 36u, 16u)); /* Legacy PA-in-[7:0] rejected */
        CHECK(apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, (14u << 24u), 0u, p3_m2, 16u));
        CHECK(apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, 0x9E313020u, 0x2011007Fu, p3_m4, 16u)); /* Live M4 silicon */
        CHECK(apple_ane_dart_validate_signature(APPLE_ANE_DART_T8110, (14u << 24u), 0u, p3_m4max, 16u));
        CHECK(apple_ane_dart_encode_ttbr(APPLE_ANE_DART_T8110, (1ULL << 42u)) == 0u);
    }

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

    /* 3. Verify 42-bit PA M4 Max (T6041), 41-bit 3-level M4 (T8132), & M1 (T8103 DART-T8020) */
    mock_init(&m, m4);
    host_pt_pool_init(&hp, 0x010100000000ULL); /* Above 1 TB DRAM! */
    /* Fail-closed when >=64 GiB (1 TiB) window omits L0 table */
    {
        apple_ane_dart_pt_pool_t no_l0 = hp.pool;
        no_l0.l0_va = NULL;
        no_l0.l0_pa = 0ULL;
        CHECK(apple_ane_dart_init(&dart, &m4->dart, &ops, triple_mask, &no_l0) == APPLE_ANE_ERR_INVALID_ARG);
    }
    CHECK(apple_ane_dart_init(&dart, &m4->dart, &ops, triple_mask, &hp.pool) == APPLE_ANE_OK);
    CHECK(dart.four_level == true && dart.pa_bits == 42u && dart.va_bits == 42u);
    CHECK((dart.enabled_sid_mask & ((1u << 0u) | (1u << 11u))) == ((1u << 0u) | (1u << 11u)));
    uint64_t m4_iova = 0ULL;
    CHECK(apple_ane_dart_map(&dart, 0u, pa_m4, 0x8000ULL, AANE_DART_PROT_RW, &m4_iova) == APPLE_ANE_OK);
    CHECK(apple_ane_dart_translate(&dart, 0u, m4_iova + 0x4004ULL, &pa_out) == APPLE_ANE_OK);
    CHECK(pa_out == pa_m4 + 0x4004ULL);
    host_pt_pool_free(&hp);

    /* 3b. M4 (T8132 Mac16,13) 41-bit IOVA (vm_base=0x10000000000) + 3-level L0->L1->L2 walk */
    {
        const apple_ane_soc_profile_t *t8132 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8132);
        uint64_t *l0_mem = (uint64_t *)calloc(AANE_DART_ENTRIES_PER_TABLE, sizeof(uint64_t));
        uint64_t l0_pa = 0x010100040000ULL;
        uint64_t t8132_iova = 0ULL;
        uint64_t span_size = 40ULL * 1024ULL * 1024ULL; /* Spans L1[0] and L1[1] inside L0[16] */
        CHECK(t8132 != NULL && l0_mem != NULL);
        mock_init(&m, t8132);
        host_pt_pool_init(&hp, 0x010100000000ULL);

        /* Fail-closed: T8132 1 TiB window MUST reject omitted L0 instead of falling back to 2-level */
        hp.pool.l0_va = NULL;
        hp.pool.l0_pa = 0ULL;
        CHECK(apple_ane_dart_init(&dart, &t8132->dart, &ops, triple_mask, &hp.pool) == APPLE_ANE_ERR_INVALID_ARG);

        /* Fail-closed: hardware PARAMS3 with 36-bit VA_WIDTH cannot reach 0x10000000000 */
        hp.pool.l0_va = l0_mem;
        hp.pool.l0_pa = l0_pa;
        m.dart[0].params3 = (42u << 24u) | (36u << 16u) | (2u << 8u) | 0u;
        CHECK(apple_ane_dart_init(&dart, &t8132->dart, &ops, triple_mask, &hp.pool) == APPLE_ANE_ERR_OUT_OF_RANGE);
        /* Restore real M4 T8132 PARAMS3 (PA=42, VA=41, MAJ=2, MIN=0) */
        m.dart[0].params3 = (42u << 24u) | (41u << 16u) | (2u << 8u) | 0u;

        /* Fail-closed: >=42-bit L0 PA exceeds TTBR encoding */
        hp.pool.l0_pa = (1ULL << 42u);
        CHECK(apple_ane_dart_init(&dart, &t8132->dart, &ops, triple_mask, &hp.pool) == APPLE_ANE_ERR_OUT_OF_RANGE);
        hp.pool.l0_pa = l0_pa;

        CHECK(apple_ane_dart_init(&dart, &t8132->dart, &ops, triple_mask, &hp.pool) == APPLE_ANE_OK);
        CHECK(dart.has_bypass == true && dart.bypass_sid == 10u);
        /* Bypass SID 10 must never be configured as a translated page-table stream */
        CHECK(apple_ane_dart_enable_sid(&dart, 10u) == APPLE_ANE_ERR_INVALID_ARG);
        CHECK(m.dart[0].ttbr[10] == 0u && m.dart[0].tcr[10] == 0u);
        CHECK(dart.four_level == true);
        CHECK(dart.pa_bits == 42u && dart.va_bits == 41u);
        CHECK(dart.vm_base == 0x010000000000ULL);
        CHECK(dart.l0_index == 16u);
        CHECK(dart.iova_base == 0x010001000000ULL);
        CHECK(apple_ane_dart_decode_l1(APPLE_ANE_DART_T8110, l0_mem[16u]) == hp.pool.l1_pa);
        for (uint32_t d = 0u; d < 3u; ++d) {
            CHECK(m.dart[d].ttbr[0] == apple_ane_dart_encode_ttbr(APPLE_ANE_DART_T8110, l0_pa));
            CHECK(m.dart[d].tcr[0] == (AANE_DART_T8110_TCR_XLAT_EN | AANE_DART_T8110_TCR_FOUR_LEVEL));
        }
        CHECK(apple_ane_dart_map(&dart, 0u, pa_m4, span_size, AANE_DART_PROT_RW, &t8132_iova) == APPLE_ANE_OK);
        CHECK(t8132_iova == 0x010001000000ULL);
        CHECK(apple_ane_dart_translate(&dart, 0u, t8132_iova + 0x100u, &pa_out) == APPLE_ANE_OK);
        CHECK(pa_out == pa_m4 + 0x100u);
        /* +16 MiB crosses 0x10002000000 (L0[16] -> L1[1] -> L2[0]) */
        CHECK(apple_ane_dart_translate(&dart, 0u, t8132_iova + 0x01000000ULL + 0x77Cu, &pa_out) == APPLE_ANE_OK);
        CHECK(pa_out == pa_m4 + 0x01000000ULL + 0x77Cu);
        /* Wrong-L0 / below-vm_base IOVAs rejected cleanly */
        CHECK(apple_ane_dart_translate(&dart, 0u, 0x000001000000ULL, &pa_out) == APPLE_ANE_ERR_OUT_OF_RANGE);
        CHECK(apple_ane_dart_translate(&dart, 0u, 0x020001000000ULL, &pa_out) == APPLE_ANE_ERR_OUT_OF_RANGE);
        CHECK(apple_ane_dart_unmap(&dart, t8132_iova) == APPLE_ANE_OK);
        CHECK(dart.active_mappings == 0u && dart.mapped_bytes == 0ULL);
        CHECK(hp.l1_mem[0] == 0ULL && hp.l1_mem[1] == 0ULL);
        host_pt_pool_free(&hp);
        free(l0_mem);
    }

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
        apple_ane_hw_config_t cfg = { matched_mask, true, true, 0u, 0u, false };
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
        apple_ane_hw_config_t cfg = { full_mask, false, false, 0u, 0u, false };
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
        apple_ane_hw_config_t cfg = { full_mask, true, false, 0u, 0u, false };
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
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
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
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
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
    apple_ane_hw_config_t cfg = { full_mask, true, true, 2000u, 2000u, false };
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
    /* DIRQL ISR must ack & mask level-triggered IRQ before DPC runs */
    CHECK(apple_ane_hw_ack_and_mask_irq(&hw) == true);
    CHECK(m.tm_irq_status == 0u);
    CHECK(m.tm_irq_mask == 0u);
    CHECK(apple_ane_hw_handle_irq(&hw, 1020ULL, &done_cnt) == APPLE_ANE_OK);
    CHECK(done_cnt == 2u);
    CHECK(hw.in_flight == 0u);
    CHECK(apple_ane_hw_is_fence_signaled(&hw, fence1));
    CHECK(apple_ane_hw_is_fence_signaled(&hw, fence2));
    CHECK(m.tm_irq_status == 0u); /* Cleared! */
    CHECK(m.tm_irq_mask == ANE_TM_IRQ_ALL); /* Unmasked after DPC! */

    /* 5. D0 -> D3 idle gating (child-first ANE_CPU -> ANE_SYS; shared MMX 0x05D stays ON!) */
    m.pmgr_seq_len = 0u;
    CHECK(apple_ane_hw_maybe_idle_d3(&hw, 2500ULL) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_RUNNING); /* Only 1480 ms elapsed < 2000 ms */
    CHECK(apple_ane_hw_maybe_idle_d3(&hw, 3100ULL) == APPLE_ANE_OK);
    CHECK(hw.state == APPLE_ANE_STATE_IDLE_D3);
    CHECK(hw.d3_idle_entries == 1u);
    CHECK(m.pmgr_seq_len == 2u);
    CHECK(m.pmgr_seq_log[0] == 0xC008u && m.pmgr_seq_on[0] == false); /* ANE_CPU off first */
    CHECK(m.pmgr_seq_log[1] == 0x04A8u && m.pmgr_seq_on[1] == false); /* ANE_SYS off second; MMX kept active */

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
    CHECK(hw.last_failed_fence == fence3);
    {
        /* Verify M4 T8132 upper engine aperture (BAR6 = 0x501850000+0x7B0000) matches cleanly */
        const apple_ane_soc_profile_t *m4p = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8132);
        uint32_t ub = 99u;
        CHECK(m4p != NULL && apple_ane_soc_match_bar(m4p, 0x0501850000ULL, 0x007B0000u, &ub));
        CHECK(ub == APPLE_ANE_BANK_ENGINE_UPPER);
    }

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
    apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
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
    apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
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
    apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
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

/* ==========================================================================
 * Test 9: WRITE_SURFACE / READ_SURFACE Bounds & Negative Overflow Cases
 * ========================================================================== */

static void test_write_read_surface_bounds_and_negative_cases(void)
{
    CHECK(sizeof(apple_ane_surface_xfer_t) == 56u);
    CHECK((IOCTL_APPLE_ANE_WRITE_SURFACE & 3u) == 0u); /* METHOD_BUFFERED */
    CHECK((IOCTL_APPLE_ANE_READ_SURFACE & 3u) == 0u);  /* METHOD_BUFFERED */
    CHECK(((IOCTL_APPLE_ANE_WRITE_SURFACE >> 14u) & 3u) == 3u);
    CHECK(((IOCTL_APPLE_ANE_READ_SURFACE >> 14u) & 3u) == 3u);
    CHECK(IOCTL_APPLE_ANE_WRITE_SURFACE != IOCTL_APPLE_ANE_READ_SURFACE);
    CHECK(IOCTL_APPLE_ANE_WRITE_SURFACE != IOCTL_APPLE_ANE_GET_STATS);
    CHECK(IOCTL_APPLE_ANE_READ_SURFACE != IOCTL_APPLE_ANE_SUBMIT_TASK);

    apple_ane_surface_xfer_t xfer;
    const uint64_t surf_sz = 16384ULL;

    /* Valid write at offset 0, middle, and exact tail boundary */
    memset(&xfer, 0, sizeof(xfer));
    xfer.hdr.magic       = APPLE_ANE_IOCTL_MAGIC;
    xfer.hdr.abi_version = APPLE_ANE_ABI_VERSION;
    xfer.hdr.struct_size = (uint32_t)sizeof(xfer);
    xfer.surface_handle  = 1u;
    xfer.offset          = 0ULL;
    xfer.length          = 256ULL;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 256u, sizeof(xfer), true) == APPLE_ANE_OK);
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer), sizeof(xfer) + 256u, false) == APPLE_ANE_OK);

    xfer.offset = surf_sz - 128ULL;
    xfer.length = 128ULL;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 128u, sizeof(xfer), true) == APPLE_ANE_OK);
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer), sizeof(xfer) + 128u, false) == APPLE_ANE_OK);

    /* Negative: NULL, short header, bad magic/version/struct_size/flags/reserved */
    CHECK(apple_ane_validate_surface_xfer(NULL, surf_sz, 128u, 128u, true) == APPLE_ANE_ERR_INVALID_ARG);
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) - 1u, sizeof(xfer), true) == APPLE_ANE_ERR_BUFFER_TOO_SMALL);
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 128u, sizeof(xfer) - 1u, true) == APPLE_ANE_ERR_BUFFER_TOO_SMALL);

    xfer.hdr.magic = 0x12345678u;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 128u, sizeof(xfer), true) == APPLE_ANE_ERR_BAD_MAGIC);
    xfer.hdr.magic = APPLE_ANE_IOCTL_MAGIC;

    xfer.hdr.abi_version = 99u;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 128u, sizeof(xfer), true) == APPLE_ANE_ERR_BAD_VERSION);
    xfer.hdr.abi_version = APPLE_ANE_ABI_VERSION;

    xfer.hdr.flags = 1u;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 128u, sizeof(xfer), true) == APPLE_ANE_ERR_INVALID_ARG);
    xfer.hdr.flags = 0u;

    xfer.reserved = 0xDEADu;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 128u, sizeof(xfer), true) == APPLE_ANE_ERR_INVALID_ARG);
    xfer.reserved = 0u;

    xfer.surface_handle = 0u;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 128u, sizeof(xfer), true) == APPLE_ANE_ERR_INVALID_ARG);
    xfer.surface_handle = 1u;

    xfer.length = 0ULL;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer), sizeof(xfer), true) == APPLE_ANE_ERR_INVALID_ARG);

    /* Negative: out-of-range & uint64 wraparound attacks */
    xfer.offset = surf_sz - 128ULL;
    xfer.length = 129ULL; /* 1 byte past surface end */
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 256u, sizeof(xfer), true) == APPLE_ANE_ERR_OUT_OF_RANGE);
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer), sizeof(xfer) + 256u, false) == APPLE_ANE_ERR_OUT_OF_RANGE);

    xfer.offset = surf_sz;
    xfer.length = 1ULL;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 16u, sizeof(xfer), true) == APPLE_ANE_ERR_OUT_OF_RANGE);

    xfer.offset = UINT64_MAX - 15ULL;
    xfer.length = 32ULL; /* offset + length wraps around to 16! */
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 64u, sizeof(xfer), true) == APPLE_ANE_ERR_OUT_OF_RANGE);
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer), sizeof(xfer) + 64u, false) == APPLE_ANE_ERR_OUT_OF_RANGE);

    xfer.offset = 16ULL;
    xfer.length = UINT64_MAX - 8ULL; /* offset + length wraps around to 7! */
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 64u, sizeof(xfer), true) == APPLE_ANE_ERR_OUT_OF_RANGE);

    CHECK(apple_ane_validate_surface_xfer(&xfer, 0ULL, sizeof(xfer) + 64u, sizeof(xfer), true) == APPLE_ANE_ERR_OUT_OF_RANGE);

    /* Negative: wire payload buffer shorter than length by 1 byte */
    xfer.offset = 0ULL;
    xfer.length = 256ULL;
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer) + 255u, sizeof(xfer), true) == APPLE_ANE_ERR_BUFFER_TOO_SMALL);
    CHECK(apple_ane_validate_surface_xfer(&xfer, surf_sz, sizeof(xfer), sizeof(xfer) + 255u, false) == APPLE_ANE_ERR_BUFFER_TOO_SMALL);
}

/* ==========================================================================
 * Test 10: RTKit Boot Handshake, TQ Handshake & EL2 HW_READY Gate
 * ========================================================================== */

static void test_rtkit_boot_handshake_and_el2_hw_ready(void)
{
    const apple_ane_soc_profile_t *m2 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    const apple_ane_soc_profile_t *m1 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8103);
    mock_ane_hw_t m;
    apple_ane_mmio_ops_t ops = mock_make_ops(&m);
    host_pt_pool_t hp;
    host_pt_pool_init(&hp, 0x000810000000ULL);

    uint32_t full_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)     |
                         APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT);

    /* Case A: Full 3-step ASC RTKit Mailbox Handshake (HELLO -> EP_START -> PWR_STATE) */
    {
        mock_init(&m, m2);
        m.rtkit_mailbox_present = true;
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 1000ULL) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_RUNNING);
        CHECK(hw.rtkit.booted == true);
        CHECK(hw.rtkit.mode == APPLE_ANE_RTKIT_MAILBOX_ACTIVE);
        CHECK(hw.rtkit.protocol_ver == ANE_RTKIT_PROTO_VER);
        CHECK(hw.rtkit.handshake_steps == 3u);
        CHECK(hw.rtkit.ep_mask == ((1ULL << ANE_RTKIT_EP_MGMT) | (1ULL << ANE_RTKIT_EP_ANE_APP)));
        CHECK(hw.rtkit.last_boot_ms == 1000ULL);
        CHECK(m.rtkit_tx_count == 3u);
        CHECK(m.rtkit_tx_ep_log[0] == ANE_RTKIT_EP_MGMT && m.rtkit_tx_op_log[0] == ANE_RTKIT_MSG_HELLO);
        CHECK(m.rtkit_tx_ep_log[1] == ANE_RTKIT_EP_MGMT && m.rtkit_tx_op_log[1] == ANE_RTKIT_MSG_EP_START);
        CHECK(m.rtkit_tx_pay_log[1] == (uint64_t)ANE_RTKIT_EP_ANE_APP);
        CHECK(m.rtkit_tx_ep_log[2] == ANE_RTKIT_EP_MGMT && m.rtkit_tx_op_log[2] == ANE_RTKIT_MSG_PWR_STATE);
        CHECK(m.rtkit_tx_pay_log[2] == 0x20ULL);

        apple_ane_get_caps_t caps;
        memset(&caps, 0, sizeof(caps));
        apple_ane_hw_fill_caps(&hw, &caps);
        CHECK((caps.cap_flags & APPLE_ANE_CAP_COMPUTE_ONLY) != 0ULL);
        CHECK((caps.cap_flags & APPLE_ANE_CAP_RTKIT_READY) != 0ULL);

        /* TQ handshake checks */
        CHECK(apple_ane_tq_handshake(&hw, 0u) == APPLE_ANE_OK);
        CHECK(apple_ane_tq_handshake(&hw, 8u) == APPLE_ANE_ERR_OUT_OF_RANGE);
        m.tq[0].ctrl = 0u;
        CHECK(apple_ane_tq_handshake(&hw, 0u) == APPLE_ANE_ERR_STATE);
        m.tq[0].ctrl = ANE_TQ_CTRL_ENABLE;
        m.tq[0].status = ANE_TQ_STATUS_FULL;
        CHECK(apple_ane_tq_handshake(&hw, 0u) == APPLE_ANE_ERR_BUSY);
        m.tq[0].status = 0u;
    }

    /* Case B: RTKit Crashlog fault -> APPLE_ANE_ERR_HW_FAULT & HW_GATED */
    {
        mock_init(&m, m2);
        m.rtkit_mailbox_present = true;
        m.rtkit_inject_crash    = true;
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 1000ULL) == APPLE_ANE_ERR_HW_FAULT);
        CHECK(hw.state == APPLE_ANE_STATE_HW_GATED);
        CHECK(hw.rtkit.mode == APPLE_ANE_RTKIT_FAULT);
        CHECK(hw.rtkit.booted == false);
    }

    /* Case C: RTKit timeout & unexpected reply op */
    {
        mock_init(&m, m2);
        m.rtkit_mailbox_present = true;
        m.rtkit_no_reply        = true;
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 1000ULL) == APPLE_ANE_ERR_TIMEOUT);
        CHECK(hw.state == APPLE_ANE_STATE_HW_GATED);

        mock_init(&m, m2);
        m.rtkit_mailbox_present = true;
        m.rtkit_bad_reply_op    = true;
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 1000ULL) == APPLE_ANE_ERR_STATE);
        CHECK(hw.state == APPLE_ANE_STATE_HW_GATED);
    }

    /* Case D: Preloaded FW without TM_STATUS_FW_READY -> APPLE_ANE_ERR_STATE */
    {
        mock_init(&m, m2);
        m.tm_status = ANE_TM_STATUS_IDLE; /* FW_READY cleared */
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 1000ULL) == APPLE_ANE_ERR_STATE);
        CHECK(hw.rtkit.mode == APPLE_ANE_RTKIT_FAULT);
    }

    /* Case E: H13 (T8103, preloaded_fw=false) -> APPLE_ANE_RTKIT_DIRECT_TM */
    {
        mock_init(&m, m1);
        m.tm_status = ANE_TM_STATUS_IDLE;
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg = { full_mask, true, true, 0u, 0u, false };
        CHECK(apple_ane_hw_init(&hw, m1, &ops, &cfg) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 1000ULL) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_RUNNING);
        CHECK(hw.rtkit.mode == APPLE_ANE_RTKIT_DIRECT_TM);
        CHECK(hw.rtkit.booted == true);
    }

    /* Case F: EL2 withheld PMGR1 BAR — el2_hw_ready=false fails closed, true brings up with 0 PMGR MMIO */
    {
        uint32_t no_pmgr_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                                APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT) |
                                APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DAPF_LLT);
        mock_init(&m, m2);
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg_closed = { no_pmgr_mask, true, false, 0u, 0u, false };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg_closed) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 100ULL) == APPLE_ANE_ERR_HW_GATED);
        CHECK(m.total_reads == 0u && m.total_writes == 0u);

        apple_ane_hw_config_t cfg_el2 = { no_pmgr_mask, true, false, 0u, 0u, true };
        CHECK(apple_ane_hw_init(&hw, m2, &ops, &cfg_el2) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 200ULL) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_RUNNING);
        CHECK(m.read_counts[APPLE_ANE_BANK_PMGR] == 0u);
        CHECK(m.write_counts[APPLE_ANE_BANK_PMGR] == 0u);
        CHECK(apple_ane_hw_enter_idle_d3(&hw) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_exit_idle_d0(&hw, 400ULL) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_RUNNING);
    }

    /* Case G: M4 T8132 H16 EL2-managed PMGR -> 3-level DART_READY, reads ANE+0x0000, 0 reads >= 0x20000 */
    {
        const apple_ane_soc_profile_t *m4 = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8132);
        CHECK(m4 != NULL);
        uint32_t m4_el2_mask = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                               APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT) |
                               APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DAPF_LLT);
        mock_init(&m, m4);
        m.h16_id_reg = 0x00000008u;
        apple_ane_hw_t hw;
        apple_ane_hw_config_t cfg_m4 = { m4_el2_mask, true, false, 0u, 0u, true };
        CHECK(apple_ane_hw_init(&hw, m4, &ops, &cfg_m4) == APPLE_ANE_OK);
        CHECK(apple_ane_hw_bringup(&hw, &hp.pool, 300ULL) == APPLE_ANE_OK);
        CHECK(hw.state == APPLE_ANE_STATE_DART_READY);
        CHECK(hw.dart.initialized && hw.dart.four_level);
        CHECK(hw.hw_tm_info == 0x00000008u);
        CHECK(m.h16_tm_reads == 0u);
        CHECK(m.read_counts[APPLE_ANE_BANK_PMGR] == 0u);
        uint64_t m4_iova = 0ULL;
        CHECK(apple_ane_dart_map(&hw.dart, 0u, 0x10020000000ULL, 0x4000ULL,
                                 AANE_DART_PROT_RW, &m4_iova) == APPLE_ANE_OK);
    }

    host_pt_pool_free(&hp);
}

/* ==========================================================================
 * Test 11: H16 512-Bit Extended TD Fields & Per-SoC Dtype Validation
 * ========================================================================== */

static void test_h16_extended_td_fields_and_validation(void)
{
    const apple_ane_soc_profile_t *m1    = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8103);
    const apple_ane_soc_profile_t *m2    = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    const apple_ane_soc_profile_t *m4    = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8132);
    const apple_ane_soc_profile_t *m4max = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T6041);

    CHECK(sizeof(apple_ane_h16_td_ext_t) == 64u);

    apple_ane_task_params_t tp;
    memset(&tp, 0, sizeof(tp));
    tp.queue_id         = 3u;
    tp.task_flags       = APPLE_ANE_TASK_FLAG_REALTIME | APPLE_ANE_TASK_FLAG_FENCE_IRQ;
    tp.program_iova     = 0x010001000000ULL;
    tp.program_size     = 256u;
    tp.weights_iova     = 0x010002000000ULL;
    tp.td_count         = 2u;
    tp.binding_count    = 2u;
    tp.binding_iovas[0] = 0x010003000000ULL;
    tp.binding_iovas[1] = 0x010004000000ULL;

    /* BF16 rejected on H13/H14, accepted on H16 */
    CHECK(apple_ane_td_validate_for_soc(m1, &tp, APPLE_ANE_DTYPE_BF16) == APPLE_ANE_ERR_UNSUPPORTED);
    CHECK(apple_ane_td_validate_for_soc(m2, &tp, APPLE_ANE_DTYPE_BF16) == APPLE_ANE_ERR_UNSUPPORTED);
    CHECK(m4->ane_type == 0x100u && m4max->ane_type == 0x110u);
    CHECK(apple_ane_td_validate_for_soc(m4, &tp, APPLE_ANE_DTYPE_BF16) == APPLE_ANE_OK);
    CHECK(apple_ane_td_validate_for_soc(m4max, &tp, APPLE_ANE_DTYPE_BF16) == APPLE_ANE_OK);
    CHECK(apple_ane_td_validate_for_soc(m4max, &tp, (apple_ane_dtype_t)99u) == APPLE_ANE_ERR_INVALID_ARG);
    {
        apple_ane_soc_profile_t bogus_h16 = *m4;
        bogus_h16.ane_type = 0x120u;
        CHECK(apple_ane_td_validate_for_soc(&bogus_h16, &tp, APPLE_ANE_DTYPE_BF16) == APPLE_ANE_ERR_STATE);
        bogus_h16 = *m4;
        bogus_h16.pa_bits = 36u;
        CHECK(apple_ane_td_validate_for_soc(&bogus_h16, &tp, APPLE_ANE_DTYPE_FP16) == APPLE_ANE_ERR_STATE);
    }

    /* Base TD gen hint: bit 3 clear on H14, bit 3 set on H16, 0xA4 magic preserved */
    apple_ane_td_t td_h14, td_h16;
    CHECK(apple_ane_td_build_for_soc(&td_h14, m2, &tp, APPLE_ANE_DTYPE_FP16, 5u) == APPLE_ANE_OK);
    CHECK((td_h14.queue_and_flags >> 24u) == APPLE_ANE_TD_MAGIC);
    CHECK(((td_h14.queue_and_flags >> 3u) & 0x1Fu) == 0u);
    CHECK((td_h14.queue_and_flags & 0x7u) == 3u);

    CHECK(apple_ane_td_build_for_soc(&td_h16, m4max, &tp, APPLE_ANE_DTYPE_BF16, 6u) == APPLE_ANE_OK);
    CHECK((td_h16.queue_and_flags >> 24u) == APPLE_ANE_TD_MAGIC);
    CHECK(((td_h16.queue_and_flags >> 3u) & 0x1Fu) == 1u);
    CHECK((td_h16.queue_and_flags & 0x7u) == 3u);

    /* 512-bit H16 Extended TD: rejected on H14/H13, exact fields on T6041 & T8132 */
    apple_ane_h16_td_ext_t ext;
    CHECK(apple_ane_h16_td_ext_init(&ext, m2, &tp, APPLE_ANE_DTYPE_FP16, 1u) == APPLE_ANE_ERR_UNSUPPORTED);
    CHECK(apple_ane_h16_td_ext_init(&ext, m1, &tp, APPLE_ANE_DTYPE_FP16, 1u) == APPLE_ANE_ERR_UNSUPPORTED);

    CHECK(apple_ane_h16_td_ext_init(&ext, m4max, &tp, APPLE_ANE_DTYPE_BF16, 42u) == APPLE_ANE_OK);
    CHECK((ext.base.queue_and_flags >> 24u) == APPLE_ANE_TD_MAGIC);
    CHECK(((ext.base.queue_and_flags >> 3u) & 0x1Fu) == 1u);
    CHECK(ext.base.task_tag == 42u);
    CHECK((ext.ext_magic_gen & 0xFFu) == APPLE_ANE_H16_TD_EXT_MAGIC);
    CHECK(((ext.ext_magic_gen >> 8u) & 0xFFu) == APPLE_ANE_GEN_H16);
    CHECK(((ext.ext_magic_gen >> 16u) & 0xFFFFu) == APPLE_ANE_DTYPE_BF16);
    CHECK(ext.mpm_sid_mask == ((1u << 0u) | (1u << 11u)));
    CHECK(ext.sram_tile_mask == 0x0000FFFFu);
    CHECK(ext.bf16_tile_cfg == 1u);
    CHECK(ext.aux_channel_mask == 0x0Fu);
    CHECK(ext.hw_pending_rsvd[0] == 0u && ext.hw_pending_rsvd[1] == 0u && ext.hw_pending_rsvd[2] == 0u);

    CHECK(apple_ane_h16_td_ext_init(&ext, m4, &tp, APPLE_ANE_DTYPE_FP16, 43u) == APPLE_ANE_OK);
    CHECK(ext.bf16_tile_cfg == 0u);
    CHECK(ext.aux_channel_mask == 0x01u); /* Mac16,13 T8132 has 1 aux_reg (reg[3]) */
    CHECK(ext.mpm_sid_mask == ((1u << 0u) | (1u << 11u)));
}

/* ==========================================================================
 * Test 12: UMD 64-Byte ANE SRAM Row Padding & IEEE-754 FP16 Helpers
 * ========================================================================== */

static void test_umd_64b_padding_and_fp16_helpers(void)
{
    CHECK(sizeof(ane_ep_program_header_t) == 64u);
    CHECK(sizeof(ane_ep_lowered_op_record_t) == 64u);

    /* Non-64B-aligned widths across FP16 and INT8 */
    const uint32_t widths[] = { 1u, 3u, 17u, 32u, 33u, 64u, 65u };
    for (size_t wi = 0u; wi < (sizeof(widths) / sizeof(widths[0])); ++wi) {
        uint32_t w = widths[wi];
        ane_ep_tensor_layout_t lay;

        /* FP16 [1, 2, 3, w] */
        CHECK(ane_ep_calc_tensor_layout(1u, 2u, 3u, w, APPLE_ANE_DTYPE_FP16, &lay) == APPLE_ANE_OK);
        CHECK((lay.row_stride_bytes % ANE_EP_ROW_ALIGN) == 0u);
        CHECK(lay.row_stride_bytes >= w * 2u);
        CHECK(lay.row_stride_bytes < w * 2u + ANE_EP_ROW_ALIGN);
        CHECK((lay.surface_alloc_bytes % APPLE_ANE_PAGE_SIZE) == 0ULL);

        uint8_t *src = (uint8_t *)malloc((size_t)lay.unpadded_total_bytes);
        uint8_t *pad = (uint8_t *)malloc((size_t)lay.padded_total_bytes);
        uint8_t *dst = (uint8_t *)malloc((size_t)lay.unpadded_total_bytes);
        CHECK(src != NULL && pad != NULL && dst != NULL);

        for (size_t i = 0u; i < (size_t)lay.unpadded_total_bytes; ++i) {
            src[i] = (uint8_t)((i * 37u + wi + 1u) & 0xFFu);
        }
        memset(pad, 0xCC, (size_t)lay.padded_total_bytes);
        memset(dst, 0x00, (size_t)lay.unpadded_total_bytes);

        CHECK(ane_ep_pack_tensor_64b(&lay, src, (size_t)lay.unpadded_total_bytes,
                                     pad, (size_t)lay.padded_total_bytes) == APPLE_ANE_OK);

        /* Verify every tail padding byte in [row_bytes_unpadded .. row_stride_bytes) is strictly 0 */
        uint64_t rows = (uint64_t)lay.n * lay.c * lay.h;
        for (uint64_t r = 0ULL; r < rows; ++r) {
            const uint8_t *row_ptr = pad + (size_t)(r * lay.row_stride_bytes);
            for (uint32_t p = lay.row_bytes_unpadded; p < lay.row_stride_bytes; ++p) {
                CHECK(row_ptr[p] == 0u);
            }
        }

        CHECK(ane_ep_unpack_tensor_64b(&lay, pad, (size_t)lay.padded_total_bytes,
                                       dst, (size_t)lay.unpadded_total_bytes) == APPLE_ANE_OK);
        CHECK(memcmp(src, dst, (size_t)lay.unpadded_total_bytes) == 0);

        free(src);
        free(pad);
        free(dst);
    }

    /* Negative layout & overflow checks */
    ane_ep_tensor_layout_t bad_lay;
    CHECK(ane_ep_calc_tensor_layout(0u, 1u, 1u, 1u, APPLE_ANE_DTYPE_FP16, &bad_lay) == APPLE_ANE_ERR_INVALID_ARG);
    CHECK(ane_ep_calc_tensor_layout(1u, 1u, 1u, 0xFFFFFFF0u, APPLE_ANE_DTYPE_FP16, &bad_lay) == APPLE_ANE_ERR_OUT_OF_RANGE);

    /* IEEE-754 FP32 <-> FP16 exact checks */
    CHECK(ane_ep_fp32_to_fp16(0.0f) == 0x0000u);
    CHECK(ane_ep_fp32_to_fp16(-0.0f) == 0x8000u);
    CHECK(ane_ep_fp32_to_fp16(1.0f) == 0x3C00u);
    CHECK(ane_ep_fp32_to_fp16(-2.5f) == 0xC100u);
    CHECK(ane_ep_fp32_to_fp16(65504.0f) == 0x7BFFu);
    CHECK(ane_ep_fp32_to_fp16(100000.0f) == 0x7C00u); /* Overflow -> +Inf */
    CHECK(ane_ep_fp16_to_fp32(0x3C00u) == 1.0f);
    CHECK(ane_ep_fp16_to_fp32(0xC100u) == -2.5f);
    CHECK(ane_ep_fp16_to_fp32(0x7BFFu) == 65504.0f);
    uint16_t nan_h = ane_ep_fp32_to_fp16(0.0f / 0.0f);
    CHECK((nan_h & 0x7C00u) == 0x7C00u && (nan_h & 0x03FFu) != 0u);
}

/* ==========================================================================
 * Test 13: End-to-End UMD `apple_ane_ep.c` -> Mock KMDF -> HW Execute -> ORT
 * ========================================================================== */

typedef struct mock_kmdf_surface {
    bool     in_use;
    uint32_t handle;
    uint32_t usage_flags;
    uint32_t dtype;
    uint32_t dart_sid;
    uint64_t actual_size;
    uint64_t iova;
    uint8_t *cpu_va;
} mock_kmdf_surface_t;

typedef struct mock_kmdf_dev {
    const apple_ane_soc_profile_t *soc;
    mock_ane_hw_t                  mmio_hw;
    apple_ane_mmio_ops_t           ops;
    host_pt_pool_t                 pt_pool;
    apple_ane_hw_t                 hw;
    uint64_t                       next_pa;
    uint32_t                       next_handle;
    uint32_t                       active_surfaces;
    mock_kmdf_surface_t            surfaces[APPLE_ANE_MAX_SURFACES];
    uint64_t                       now_ms;
    uint32_t                       ioctl_write_count;
    uint32_t                       ioctl_read_count;
    uint32_t                       ioctl_submit_count;
    uint32_t                       last_prog_size;
    uint8_t                        last_prog_snapshot[2048];
} mock_kmdf_dev_t;

static mock_kmdf_surface_t *mock_kmdf_find_surface(mock_kmdf_dev_t *d, uint32_t h)
{
    if (h == 0u) return NULL;
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
        if (d->surfaces[i].in_use && d->surfaces[i].handle == h) {
            return &d->surfaces[i];
        }
    }
    return NULL;
}

static void mock_kmdf_init(mock_kmdf_dev_t *d,
                           apple_ane_soc_id_t soc_id,
                           bool stub_mode,
                           bool hw_gated_mode)
{
    memset(d, 0, sizeof(*d));
    d->soc = apple_ane_soc_find_by_id(soc_id);
    CHECK(d->soc != NULL);
    mock_init(&d->mmio_hw, d->soc);
    if (!stub_mode && !hw_gated_mode) {
        d->mmio_hw.rtkit_mailbox_present = true;
    }
    d->ops         = mock_make_ops(&d->mmio_hw);
    d->next_handle = 1u;
    d->now_ms      = 1000ULL;

    uint64_t pa_base = (d->soc->pa_bits >= 42u) ? 0x010100000000ULL : 0x000810000000ULL;
    host_pt_pool_init(&d->pt_pool, pa_base);
    d->next_pa = pa_base + 0x01000000ULL;

    uint32_t bars = stub_mode ? 0u
                              : (APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)   |
                                 APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)     |
                                 APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT) |
                                 APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BRD) |
                                 APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_BWR));
    apple_ane_hw_config_t cfg = {
        bars,
        !stub_mode && !hw_gated_mode,
        !stub_mode && !hw_gated_mode,
        2000u,
        2000u,
        false
    };
    CHECK(apple_ane_hw_init(&d->hw, d->soc, &d->ops, &cfg) == APPLE_ANE_OK);
    apple_ane_status_t bst = apple_ane_hw_bringup(&d->hw, &d->pt_pool.pool, d->now_ms);
    if (stub_mode) {
        CHECK(bst == APPLE_ANE_OK && d->hw.state == APPLE_ANE_STATE_STUB_ACPI);
    } else if (hw_gated_mode) {
        CHECK(bst == APPLE_ANE_ERR_HW_GATED && d->hw.state == APPLE_ANE_STATE_HW_GATED);
    } else {
        CHECK(bst == APPLE_ANE_OK && d->hw.state == APPLE_ANE_STATE_RUNNING);
    }
}

static void mock_kmdf_destroy(mock_kmdf_dev_t *d)
{
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
        if (d->surfaces[i].in_use) {
            free(d->surfaces[i].cpu_va);
            d->surfaces[i].cpu_va = NULL;
            d->surfaces[i].in_use = false;
        }
    }
    host_pt_pool_free(&d->pt_pool);
}

/* Mock ANE hardware execution of lowered 'ANEP' ops on 64-byte row-padded surfaces */
static void mock_ane_execute_program(mock_kmdf_dev_t *d,
                                     const mock_kmdf_surface_t *prog,
                                     const mock_kmdf_surface_t *wts,
                                     const apple_ane_submit_task_t *req)
{
    ane_ep_program_header_t hdr;
    CHECK(req->program_size >= sizeof(hdr));
    memcpy(&hdr, prog->cpu_va + req->program_offset, sizeof(hdr));
    CHECK(hdr.magic == ANE_EP_LOWERED_PROG_MAGIC);
    CHECK(hdr.version == ANE_EP_LOWERED_PROG_VER);
    CHECK(hdr.row_align_bytes == ANE_EP_ROW_ALIGN);
    CHECK(hdr.op_count == req->td_count);

    /* Snapshot lowered program for test inspection */
    d->last_prog_size = (req->program_size <= sizeof(d->last_prog_snapshot))
                            ? req->program_size
                            : (uint32_t)sizeof(d->last_prog_snapshot);
    memcpy(d->last_prog_snapshot, prog->cpu_va + req->program_offset, d->last_prog_size);

    for (uint32_t op_i = 0u; op_i < hdr.op_count; ++op_i) {
        ane_ep_lowered_op_record_t rec;
        memcpy(&rec,
               prog->cpu_va + req->program_offset + sizeof(hdr) +
                   ((size_t)op_i * sizeof(rec)),
               sizeof(rec));

        CHECK(rec.in_binding_idx < req->binding_count);
        CHECK(rec.out_binding_idx < req->binding_count);
        const mock_kmdf_surface_t *in_s =
            mock_kmdf_find_surface(d, req->bindings[rec.in_binding_idx].surface_handle);
        mock_kmdf_surface_t *out_s =
            mock_kmdf_find_surface(d, req->bindings[rec.out_binding_idx].surface_handle);
        CHECK(in_s != NULL && out_s != NULL);

        if (rec.dtype == APPLE_ANE_DTYPE_FP16) {
            if (rec.op_type == ANE_EP_OP_CONV1X1) {
                CHECK(wts != NULL);
                for (uint32_t n = 0u; n < rec.n; ++n) {
                    for (uint32_t co = 0u; co < rec.c_out; ++co) {
                        const uint8_t *w_row = wts->cpu_va + ((size_t)co * rec.weight_row_stride);
                        for (uint32_t h = 0u; h < rec.h; ++h) {
                            uint8_t *out_row = out_s->cpu_va +
                                               ((size_t)((n * rec.c_out + co) * rec.h + h) *
                                                rec.out_row_stride);
                            for (uint32_t w = 0u; w < rec.w; ++w) {
                                float acc = 0.0f;
                                for (uint32_t ci = 0u; ci < rec.c_in; ++ci) {
                                    const uint8_t *in_row = in_s->cpu_va +
                                                            ((size_t)((n * rec.c_in + ci) * rec.h + h) *
                                                             rec.in_row_stride);
                                    uint16_t xh = 0u, wh = 0u;
                                    memcpy(&xh, in_row + (size_t)(w * 2u), 2u);
                                    memcpy(&wh, w_row + (size_t)(ci * 2u), 2u);
                                    acc += ane_ep_fp16_to_fp32(xh) * ane_ep_fp16_to_fp32(wh);
                                }
                                uint16_t yh = ane_ep_fp32_to_fp16(acc);
                                memcpy(out_row + (size_t)(w * 2u), &yh, 2u);
                            }
                        }
                    }
                }
            } else if (rec.op_type == ANE_EP_OP_ELEMWISE_ADD) {
                CHECK(rec.in2_binding_idx < req->binding_count);
                const mock_kmdf_surface_t *in2_s =
                    mock_kmdf_find_surface(d, req->bindings[rec.in2_binding_idx].surface_handle);
                CHECK(in2_s != NULL);
                uint32_t rows = rec.n * rec.c_out * rec.h;
                for (uint32_t r = 0u; r < rows; ++r) {
                    const uint8_t *a_row = in_s->cpu_va + ((size_t)r * rec.in_row_stride);
                    const uint8_t *b_row = in2_s->cpu_va + ((size_t)r * rec.in_row_stride);
                    uint8_t       *o_row = out_s->cpu_va + ((size_t)r * rec.out_row_stride);
                    for (uint32_t w = 0u; w < rec.w; ++w) {
                        uint16_t ah = 0u, bh = 0u;
                        memcpy(&ah, a_row + (size_t)(w * 2u), 2u);
                        memcpy(&bh, b_row + (size_t)(w * 2u), 2u);
                        uint16_t yh = ane_ep_fp32_to_fp16(ane_ep_fp16_to_fp32(ah) +
                                                          ane_ep_fp16_to_fp32(bh));
                        memcpy(o_row + (size_t)(w * 2u), &yh, 2u);
                    }
                }
            } else if (rec.op_type == ANE_EP_OP_ELEMWISE_RELU) {
                uint32_t rows = rec.n * rec.c_out * rec.h;
                for (uint32_t r = 0u; r < rows; ++r) {
                    const uint8_t *a_row = in_s->cpu_va + ((size_t)r * rec.in_row_stride);
                    uint8_t       *o_row = out_s->cpu_va + ((size_t)r * rec.out_row_stride);
                    for (uint32_t w = 0u; w < rec.w; ++w) {
                        uint16_t ah = 0u;
                        memcpy(&ah, a_row + (size_t)(w * 2u), 2u);
                        float v = ane_ep_fp16_to_fp32(ah);
                        uint16_t yh = ane_ep_fp32_to_fp16((v > 0.0f) ? v : 0.0f);
                        memcpy(o_row + (size_t)(w * 2u), &yh, 2u);
                    }
                }
            }
        } else if (rec.dtype == APPLE_ANE_DTYPE_INT8 && rec.op_type == ANE_EP_OP_MATMUL) {
            CHECK(wts != NULL);
            for (uint32_t n = 0u; n < rec.n; ++n) {
                for (uint32_t co = 0u; co < rec.c_out; ++co) {
                    const int8_t *w_row = (const int8_t *)(wts->cpu_va +
                                                           ((size_t)co * rec.weight_row_stride));
                    for (uint32_t h = 0u; h < rec.h; ++h) {
                        int8_t *out_row = (int8_t *)(out_s->cpu_va +
                                                     ((size_t)((n * rec.c_out + co) * rec.h + h) *
                                                      rec.out_row_stride));
                        for (uint32_t w = 0u; w < rec.w; ++w) {
                            int32_t acc = 0;
                            for (uint32_t ci = 0u; ci < rec.c_in; ++ci) {
                                const int8_t *in_row =
                                    (const int8_t *)(in_s->cpu_va +
                                                     ((size_t)((n * rec.c_in + ci) * rec.h + h) *
                                                      rec.in_row_stride));
                                acc += (int32_t)in_row[w] * (int32_t)w_row[ci];
                            }
                            int64_t scaled = ((int64_t)acc * (int64_t)rec.quant_scale_q16) >> 16;
                            scaled += rec.quant_zero_point;
                            if (scaled > 127) scaled = 127;
                            if (scaled < -128) scaled = -128;
                            out_row[w] = (int8_t)scaled;
                        }
                    }
                }
            }
        }
    }
}

static apple_ane_status_t mock_kmdf_open(void *ctx, const char *path, void **handle_out)
{
    (void)path;
    *handle_out = ctx;
    return APPLE_ANE_OK;
}

static void mock_kmdf_close(void *ctx, void *handle)
{
    (void)ctx;
    (void)handle;
}

static apple_ane_status_t mock_kmdf_ioctl(void *ctx,
                                          void *handle,
                                          uint32_t ioctl_code,
                                          const void *in_buf,
                                          size_t in_size,
                                          void *out_buf,
                                          size_t out_size,
                                          size_t *bytes_returned_out)
{
    mock_kmdf_dev_t *d = (mock_kmdf_dev_t *)ctx;
    apple_ane_status_t ast = APPLE_ANE_OK;
    size_t ret = 0u;
    (void)handle;

    if (in_buf == NULL || out_buf == NULL || in_size < sizeof(apple_ane_ioctl_hdr_t) ||
        out_size < sizeof(apple_ane_ioctl_hdr_t)) {
        return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    }

    /* Copy common input struct into out_buf (simulating METHOD_BUFFERED SystemBuffer) */
    {
        size_t copy_n = (in_size < out_size) ? in_size : out_size;
        if (in_buf != out_buf) {
            memcpy(out_buf, in_buf, copy_n);
        }
    }

    switch (ioctl_code) {
    case IOCTL_APPLE_ANE_GET_CAPS: {
        apple_ane_get_caps_t *req = (apple_ane_get_caps_t *)out_buf;
        if (out_size < sizeof(*req)) return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, in_size, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            apple_ane_hw_fill_caps(&d->hw, req);
            ret = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }
    case IOCTL_APPLE_ANE_GET_STATS: {
        apple_ane_stats_t *req = (apple_ane_stats_t *)out_buf;
        if (out_size < sizeof(*req)) return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, in_size, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            apple_ane_hw_fill_stats(&d->hw, d->active_surfaces, req);
            ret = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }
    case IOCTL_APPLE_ANE_ALLOC_SURFACE: {
        apple_ane_alloc_surface_t *req = (apple_ane_alloc_surface_t *)out_buf;
        if (out_size < sizeof(*req)) return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, in_size, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            uint64_t aligned = (req->size_bytes + AANE_DART_PAGE_MASK) & ~AANE_DART_PAGE_MASK;
            if (req->size_bytes == 0ULL || aligned > (64ULL * 1024ULL * 1024ULL)) {
                ast = APPLE_ANE_ERR_OUT_OF_RANGE;
            } else if (d->hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                       d->hw.state == APPLE_ANE_STATE_HW_GATED) {
                ast = APPLE_ANE_ERR_HW_GATED;
            } else {
                uint32_t prot = ((req->usage_flags & (APPLE_ANE_SURF_OUTPUT_TENSOR |
                                                      APPLE_ANE_SURF_INTERMEDIATE)) != 0u)
                                    ? AANE_DART_PROT_RW
                                    : AANE_DART_PROT_READ;
                uint64_t iova = 0ULL;
                uint64_t pa = d->next_pa;
                d->next_pa += aligned;
                ast = apple_ane_dart_map(&d->hw.dart, 0u, pa, aligned, prot, &iova);
                if (ast == APPLE_ANE_OK) {
                    uint8_t *mem = (uint8_t *)calloc(1u, (size_t)aligned);
                    if (mem == NULL) {
                        (void)apple_ane_dart_unmap(&d->hw.dart, iova);
                        ast = APPLE_ANE_ERR_NO_MEMORY;
                    } else {
                        for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
                            if (!d->surfaces[i].in_use) {
                                d->surfaces[i].in_use      = true;
                                d->surfaces[i].handle      = d->next_handle++;
                                d->surfaces[i].usage_flags = req->usage_flags;
                                d->surfaces[i].dtype       = req->dtype;
                                d->surfaces[i].dart_sid    = 0u;
                                d->surfaces[i].actual_size = aligned;
                                d->surfaces[i].iova        = iova;
                                d->surfaces[i].cpu_va      = mem;
                                d->active_surfaces++;
                                req->surface_handle = d->surfaces[i].handle;
                                req->dart_sid       = 0u;
                                req->actual_size    = aligned;
                                req->device_iova    = iova;
                                break;
                            }
                        }
                    }
                }
            }
            ret = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }
    case IOCTL_APPLE_ANE_FREE_SURFACE: {
        apple_ane_free_surface_t *req = (apple_ane_free_surface_t *)out_buf;
        if (out_size < sizeof(*req)) return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, in_size, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            mock_kmdf_surface_t *s = mock_kmdf_find_surface(d, req->surface_handle);
            if (s == NULL) {
                ast = APPLE_ANE_ERR_INVALID_HANDLE;
            } else {
                (void)apple_ane_dart_unmap(&d->hw.dart, s->iova);
                free(s->cpu_va);
                memset(s, 0, sizeof(*s));
                if (d->active_surfaces > 0u) d->active_surfaces--;
            }
            ret = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }
    case IOCTL_APPLE_ANE_WRITE_SURFACE: {
        apple_ane_surface_xfer_t *req = (apple_ane_surface_xfer_t *)out_buf;
        if (out_size < sizeof(*req)) return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, in_size, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            req->bytes_copied = 0ULL;
            if (d->hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                d->hw.state == APPLE_ANE_STATE_HW_GATED) {
                ast = APPLE_ANE_ERR_HW_GATED;
            } else {
                mock_kmdf_surface_t *s = mock_kmdf_find_surface(d, req->surface_handle);
                if (s == NULL) {
                    ast = APPLE_ANE_ERR_INVALID_HANDLE;
                } else {
                    ast = apple_ane_validate_surface_xfer(req, s->actual_size,
                                                          in_size, out_size, true);
                    if (ast == APPLE_ANE_OK) {
                        memcpy(s->cpu_va + req->offset,
                               (const uint8_t *)in_buf + sizeof(*req),
                               (size_t)req->length);
                        req->bytes_copied = req->length;
                        d->ioctl_write_count++;
                    }
                }
            }
            ret = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }
    case IOCTL_APPLE_ANE_READ_SURFACE: {
        apple_ane_surface_xfer_t *req = (apple_ane_surface_xfer_t *)out_buf;
        if (out_size < sizeof(*req)) return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, in_size, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            req->bytes_copied = 0ULL;
            ret = sizeof(*req);
            if (d->hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                d->hw.state == APPLE_ANE_STATE_HW_GATED) {
                ast = APPLE_ANE_ERR_HW_GATED;
            } else {
                mock_kmdf_surface_t *s = mock_kmdf_find_surface(d, req->surface_handle);
                if (s == NULL) {
                    ast = APPLE_ANE_ERR_INVALID_HANDLE;
                } else {
                    ast = apple_ane_validate_surface_xfer(req, s->actual_size,
                                                          in_size, out_size, false);
                    if (ast == APPLE_ANE_OK) {
                        memcpy((uint8_t *)out_buf + sizeof(*req),
                               s->cpu_va + req->offset,
                               (size_t)req->length);
                        req->bytes_copied = req->length;
                        ret = sizeof(*req) + (size_t)req->length;
                        d->ioctl_read_count++;
                    }
                }
            }
        }
        req->hdr.status = (int32_t)ast;
        break;
    }
    case IOCTL_APPLE_ANE_SUBMIT_TASK: {
        apple_ane_submit_task_t *req = (apple_ane_submit_task_t *)out_buf;
        if (out_size < sizeof(*req)) return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, in_size, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            if (d->hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                d->hw.state == APPLE_ANE_STATE_HW_GATED) {
                ast = APPLE_ANE_ERR_HW_GATED;
            } else {
                mock_kmdf_surface_t *prog = mock_kmdf_find_surface(d, req->program_handle);
                mock_kmdf_surface_t *wts  = (req->weights_handle != 0u)
                                                ? mock_kmdf_find_surface(d, req->weights_handle)
                                                : NULL;
                if (prog == NULL || (req->weights_handle != 0u && wts == NULL)) {
                    ast = APPLE_ANE_ERR_INVALID_HANDLE;
                } else {
                    apple_ane_task_params_t tp;
                    memset(&tp, 0, sizeof(tp));
                    tp.queue_id      = req->queue_id;
                    tp.task_flags    = req->task_flags;
                    tp.program_iova  = prog->iova + req->program_offset;
                    tp.program_size  = req->program_size;
                    tp.weights_iova  = (wts != NULL) ? wts->iova : 0ULL;
                    tp.td_count      = req->td_count;
                    tp.binding_count = req->binding_count;
                    for (uint32_t i = 0u; i < req->binding_count; ++i) {
                        mock_kmdf_surface_t *bs =
                            mock_kmdf_find_surface(d, req->bindings[i].surface_handle);
                        if (bs == NULL) {
                            ast = APPLE_ANE_ERR_INVALID_HANDLE;
                            break;
                        }
                        tp.binding_iovas[i] = bs->iova + req->bindings[i].byte_offset;
                    }
                    if (ast == APPLE_ANE_OK) {
                        uint64_t fence = 0ULL;
                        d->now_ms += 5ULL;
                        ast = apple_ane_hw_submit_task(&d->hw, &tp, d->now_ms, &fence);
                        if (ast == APPLE_ANE_OK) {
                            req->out_fence_value = fence;
                            d->ioctl_submit_count++;
                            /* Execute mock ANE ops & raise hardware completion IRQ */
                            mock_ane_execute_program(d, prog, wts, req);
                            d->mmio_hw.tm_completed_tag = d->mmio_hw.tq[req->queue_id].task_tag;
                            d->mmio_hw.tm_irq_status    = ANE_TM_IRQ_TASK_DONE;
                            uint32_t done_cnt = 0u;
                            CHECK(apple_ane_hw_handle_irq(&d->hw, d->now_ms + 1ULL, &done_cnt) == APPLE_ANE_OK);
                            CHECK(done_cnt == 1u);
                        }
                    }
                }
            }
            ret = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }
    case IOCTL_APPLE_ANE_WAIT_FENCE: {
        apple_ane_wait_fence_t *req = (apple_ane_wait_fence_t *)out_buf;
        if (out_size < sizeof(*req)) return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, in_size, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            bool sig = apple_ane_hw_is_fence_signaled(&d->hw, req->fence_value);
            req->completed_fence = d->hw.completed_fence;
            req->hw_state        = (uint32_t)d->hw.state;
            req->signaled        = sig ? 1u : 0u;
            ast = sig ? APPLE_ANE_OK : APPLE_ANE_ERR_TIMEOUT;
            ret = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }
    default:
        return APPLE_ANE_ERR_UNSUPPORTED;
    }

    if (bytes_returned_out != NULL) {
        *bytes_returned_out = ret;
    }
    return ast;
}

static ane_ep_transport_ops_t mock_kmdf_transport(mock_kmdf_dev_t *d)
{
    ane_ep_transport_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx   = d;
    ops.open  = mock_kmdf_open;
    ops.close = mock_kmdf_close;
    ops.ioctl = mock_kmdf_ioctl;
    return ops;
}

static void test_umd_ep_end_to_end_h14_h16_and_ort_fallback(void)
{
    /* Scenario A: M2 H14 Active — FP16 (Conv1x1 -> Add -> ReLU) + INT8 MatMul */
    {
        mock_kmdf_dev_t dev;
        mock_kmdf_init(&dev, APPLE_ANE_SOC_T8112, false, false);
        ane_ep_transport_ops_t xport = mock_kmdf_transport(&dev);

        ane_ep_session_t *sess = NULL;
        CHECK(ane_ep_open_with_transport("\\\\.\\AppleAne", &xport, &sess) == APPLE_ANE_OK);
        CHECK(sess != NULL);

        apple_ane_get_caps_t caps;
        CHECK(ane_ep_query_caps(sess, &caps) == APPLE_ANE_OK);
        CHECK(caps.soc_id == APPLE_ANE_SOC_T8112 && caps.ane_gen == APPLE_ANE_GEN_H14);
        CHECK((caps.cap_flags & APPLE_ANE_CAP_RTKIT_READY) != 0ULL);

        ane_ep_mcdm_adapter_info_t mcdm;
        CHECK(ane_ep_get_mcdm_adapter_info(sess, &mcdm) == APPLE_ANE_OK);
        CHECK(mcdm.compute_only && mcdm.hw_ready && mcdm.rtkit_ready);
        CHECK(!mcdm.stub_mode && !mcdm.el2_gated);
        CHECK(strcmp(mcdm.ep_dll_name, "AppleAneEp.dll") == 0);

        /* Allocate FP16 tensors with non-64B-aligned W=3 -> 64B row padded! */
        /* Input X: [1, 2, 2, 3], Weights W: [1, 1, 2, 2], Bias B: [1, 2, 2, 3], Interm, Out */
        ane_ep_surface_t s_in, s_wts, s_bias, s_mid1, s_mid2, s_out;
        ane_ep_surface_desc_t sd;

        memset(&sd, 0, sizeof(sd));
        sd.usage_flags = APPLE_ANE_SURF_INPUT_TENSOR;
        sd.dtype = APPLE_ANE_DTYPE_FP16;
        sd.dim_n = 1u; sd.dim_c = 2u; sd.dim_h = 2u; sd.dim_w = 3u;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_in) == APPLE_ANE_OK);
        CHECK(s_in.has_layout && s_in.layout.row_stride_bytes == 64u);
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_bias) == APPLE_ANE_OK);

        sd.usage_flags = APPLE_ANE_SURF_WEIGHTS;
        sd.dim_n = 1u; sd.dim_c = 1u; sd.dim_h = 2u; sd.dim_w = 2u;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_wts) == APPLE_ANE_OK);

        sd.usage_flags = APPLE_ANE_SURF_INTERMEDIATE;
        sd.dim_n = 1u; sd.dim_c = 2u; sd.dim_h = 2u; sd.dim_w = 3u;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_mid1) == APPLE_ANE_OK);
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_mid2) == APPLE_ANE_OK);

        sd.usage_flags = APPLE_ANE_SURF_OUTPUT_TENSOR;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_out) == APPLE_ANE_OK);

        /* Upload X (12 FP16 elems), W (2x2), and Bias B (12 FP16 elems) */
        const float x_f[12] = {
            1.0f, -2.0f, 3.0f,  4.0f, -1.0f, 2.0f, /* c=0 */
            2.0f,  1.0f, -1.0f, 0.5f,  2.0f, -3.0f /* c=1 */
        };
        const float w_f[4] = {
            2.0f, -1.0f, /* co=0: 2*c0 - 1*c1 */
            1.0f,  3.0f  /* co=1: 1*c0 + 3*c1 */
        };
        const float b_f[12] = {
            -1.0f,  0.5f, -5.0f,  0.0f,  1.0f,  0.0f,
             0.0f, -2.0f,  0.5f, -1.0f, -3.0f,  5.0f
        };
        uint16_t x_h[12], w_h[4], b_h[12], out_h[12];
        for (uint32_t i = 0u; i < 12u; ++i) {
            x_h[i] = ane_ep_fp32_to_fp16(x_f[i]);
            b_h[i] = ane_ep_fp32_to_fp16(b_f[i]);
        }
        for (uint32_t i = 0u; i < 4u; ++i) {
            w_h[i] = ane_ep_fp32_to_fp16(w_f[i]);
        }

        CHECK(ane_ep_write_tensor(sess, s_in.handle, 0ULL, x_h, sizeof(x_h), &s_in.layout) == APPLE_ANE_OK);
        CHECK(ane_ep_write_tensor(sess, s_wts.handle, 0ULL, w_h, sizeof(w_h), &s_wts.layout) == APPLE_ANE_OK);
        CHECK(ane_ep_write_tensor(sess, s_bias.handle, 0ULL, b_h, sizeof(b_h), &s_bias.layout) == APPLE_ANE_OK);

        /* Build 3-node graph: Conv1x1(X, W) -> mid1; Add(mid1, B) -> mid2; ReLU(mid2) -> out */
        ane_ep_graph_node_t nodes[3];
        memset(nodes, 0, sizeof(nodes));
        nodes[0].op              = ANE_EP_OP_CONV1X1;
        nodes[0].dtype           = APPLE_ANE_DTYPE_FP16;
        nodes[0].input_surface   = s_in.handle;
        nodes[0].weights_surface = s_wts.handle;
        nodes[0].output_surface  = s_mid1.handle;
        nodes[0].n = 1u; nodes[0].c_in = 2u; nodes[0].c_out = 2u; nodes[0].h = 2u; nodes[0].w = 3u;

        nodes[1].op             = ANE_EP_OP_ELEMWISE_ADD;
        nodes[1].dtype          = APPLE_ANE_DTYPE_FP16;
        nodes[1].input_surface  = s_mid1.handle;
        nodes[1].input2_surface = s_bias.handle;
        nodes[1].output_surface = s_mid2.handle;
        nodes[1].n = 1u; nodes[1].c_in = 2u; nodes[1].c_out = 2u; nodes[1].h = 2u; nodes[1].w = 3u;

        nodes[2].op             = ANE_EP_OP_ELEMWISE_RELU;
        nodes[2].dtype          = APPLE_ANE_DTYPE_FP16;
        nodes[2].input_surface  = s_mid2.handle;
        nodes[2].output_surface = s_out.handle;
        nodes[2].n = 1u; nodes[2].c_in = 2u; nodes[2].c_out = 2u; nodes[2].h = 2u; nodes[2].w = 3u;

        ane_ep_graph_desc_t graph = { nodes, 3u, 0u };
        uint64_t fence1 = 0ULL;
        CHECK(ane_ep_submit_graph(sess, &graph, 0u, APPLE_ANE_TASK_FLAG_REALTIME | APPLE_ANE_TASK_FLAG_FENCE_IRQ, &fence1) == APPLE_ANE_OK);
        CHECK(fence1 == 1ULL);

        bool signaled = false;
        CHECK(ane_ep_wait_fence(sess, fence1, 1000u, &signaled) == APPLE_ANE_OK);
        CHECK(signaled == true);

        memset(out_h, 0, sizeof(out_h));
        CHECK(ane_ep_read_tensor(sess, s_out.handle, 0ULL, out_h, sizeof(out_h), &s_out.layout) == APPLE_ANE_OK);

        /* Verify exact ReLU(Conv1x1(X, W) + B) for every element */
        for (uint32_t co = 0u; co < 2u; ++co) {
            for (uint32_t hw = 0u; hw < 6u; ++hw) {
                float expected = w_f[co * 2u + 0u] * x_f[0u * 6u + hw] +
                                 w_f[co * 2u + 1u] * x_f[1u * 6u + hw] +
                                 b_f[co * 6u + hw];
                if (expected < 0.0f) expected = 0.0f;
                float got = ane_ep_fp16_to_fp32(out_h[co * 6u + hw]);
                CHECK(got == expected);
            }
        }

        /* Verify INT8 MatMul end-to-end */
        ane_ep_surface_t si_in, si_wt, si_out;
        memset(&sd, 0, sizeof(sd));
        sd.usage_flags = APPLE_ANE_SURF_INPUT_TENSOR;
        sd.dtype = APPLE_ANE_DTYPE_INT8;
        sd.dim_n = 1u; sd.dim_c = 2u; sd.dim_h = 2u; sd.dim_w = 2u;
        CHECK(ane_ep_alloc_surface(sess, &sd, &si_in) == APPLE_ANE_OK);
        sd.usage_flags = APPLE_ANE_SURF_WEIGHTS;
        sd.dim_n = 1u; sd.dim_c = 1u; sd.dim_h = 2u; sd.dim_w = 2u;
        CHECK(ane_ep_alloc_surface(sess, &sd, &si_wt) == APPLE_ANE_OK);
        sd.usage_flags = APPLE_ANE_SURF_OUTPUT_TENSOR;
        sd.dim_n = 1u; sd.dim_c = 2u; sd.dim_h = 2u; sd.dim_w = 2u;
        CHECK(ane_ep_alloc_surface(sess, &sd, &si_out) == APPLE_ANE_OK);

        const int8_t ix[8] = { 3, -2, 4, 1,   1, 5, -2, 2 }; /* c0=[3,-2,4,1], c1=[1,5,-2,2] */
        const int8_t iw[4] = { 2, 1,   -1, 3 };
        int8_t iy[8];
        CHECK(ane_ep_write_tensor(sess, si_in.handle, 0ULL, ix, sizeof(ix), &si_in.layout) == APPLE_ANE_OK);
        CHECK(ane_ep_write_tensor(sess, si_wt.handle, 0ULL, iw, sizeof(iw), &si_wt.layout) == APPLE_ANE_OK);

        ane_ep_graph_node_t mm_node;
        memset(&mm_node, 0, sizeof(mm_node));
        mm_node.op              = ANE_EP_OP_MATMUL;
        mm_node.dtype           = APPLE_ANE_DTYPE_INT8;
        mm_node.input_surface   = si_in.handle;
        mm_node.weights_surface = si_wt.handle;
        mm_node.output_surface  = si_out.handle;
        mm_node.n = 1u; mm_node.c_in = 2u; mm_node.c_out = 2u; mm_node.h = 2u; mm_node.w = 2u;
        mm_node.quant_scale_q16 = 65536; /* 1.0 */

        ane_ep_graph_desc_t mm_graph = { &mm_node, 1u, 0u };
        uint64_t fence2 = 0ULL;
        CHECK(ane_ep_submit_graph(sess, &mm_graph, 1u, APPLE_ANE_TASK_FLAG_FENCE_IRQ, &fence2) == APPLE_ANE_OK);
        CHECK(fence2 == 2ULL);
        CHECK(ane_ep_wait_fence(sess, fence2, 1000u, &signaled) == APPLE_ANE_OK && signaled);
        CHECK(ane_ep_read_tensor(sess, si_out.handle, 0ULL, iy, sizeof(iy), &si_out.layout) == APPLE_ANE_OK);
        /* co=0: 2*c0 + 1*c1 = [7, 1, 6, 4]; co=1: -1*c0 + 3*c1 = [0, 17, -10, 5] */
        const int8_t expected_iy[8] = { 7, 1, 6, 4,   0, 17, -10, 5 };
        CHECK(memcmp(iy, expected_iy, sizeof(expected_iy)) == 0);

        /* BF16 rejected cleanly on M2 H14 */
        mm_node.dtype = APPLE_ANE_DTYPE_BF16;
        uint64_t bad_fence = 0ULL;
        CHECK(ane_ep_submit_graph(sess, &mm_graph, 0u, 0u, &bad_fence) == APPLE_ANE_ERR_UNSUPPORTED);

        apple_ane_stats_t stats;
        CHECK(ane_ep_query_stats(sess, &stats) == APPLE_ANE_OK);
        CHECK(stats.tasks_submitted == 2ULL && stats.tasks_completed == 2ULL);
        CHECK(dev.ioctl_write_count >= 7u && dev.ioctl_read_count == 2u && dev.ioctl_submit_count == 2u);

        CHECK(ane_ep_free_surface(sess, s_in.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, s_wts.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, s_bias.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, s_mid1.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, s_mid2.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, s_out.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, si_in.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, si_wt.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, si_out.handle) == APPLE_ANE_OK);
        ane_ep_close(sess);
        CHECK(dev.active_surfaces == 0u);

        /* ORT EP C ABI on active M2 H14 */
        int dummy_ort_opts = 0;
        OrtSessionOptions *ort_opts = (OrtSessionOptions *)&dummy_ort_opts;
        ane_ep_ort_options_t ep_opts;
        memset(&ep_opts, 0, sizeof(ep_opts));
        ep_opts.struct_size        = (uint32_t)sizeof(ep_opts);
        ep_opts.preferred_queue_id = 2u;
        ep_opts.ane_flags          = ANE_EP_ORT_FLAG_USE_FP16 | ANE_EP_ORT_FLAG_USE_INT8;
        ep_opts.transport          = &xport;

        OrtStatus *ost = OrtSessionOptionsAppendExecutionProvider_AppleAne_V2(ort_opts, &ep_opts);
        CHECK(ost == NULL);
        ane_ep_ort_binding_info_t binfo;
        CHECK(ane_ep_ort_get_binding(ort_opts, &binfo));
        CHECK(binfo.attached && binfo.hw_ready && !binfo.cpu_fallback_active);
        CHECK(binfo.preferred_queue_id == 2u && binfo.caps.ane_gen == APPLE_ANE_GEN_H14);
        ane_ep_ort_detach(ort_opts);
        CHECK(!ane_ep_ort_get_binding(ort_opts, &binfo));

        /* BF16 flag rejected on M2 H14 */
        ep_opts.ane_flags |= ANE_EP_ORT_FLAG_USE_BF16;
        ost = OrtSessionOptionsAppendExecutionProvider_AppleAne_V2(ort_opts, &ep_opts);
        CHECK(ost != NULL);
        CHECK(ane_ep_ort_status_code(ost) == APPLE_ANE_ERR_UNSUPPORTED);
        ane_ep_ort_release_status(ost);

        mock_kmdf_destroy(&dev);
    }

    /* Scenario B: M4 Max (T6041) H16 Active — BF16 lowering emits 64-byte apple_ane_h16_td_ext_t */
    {
        mock_kmdf_dev_t dev;
        mock_kmdf_init(&dev, APPLE_ANE_SOC_T6041, false, false);
        ane_ep_transport_ops_t xport = mock_kmdf_transport(&dev);

        ane_ep_session_t *sess = NULL;
        CHECK(ane_ep_open_with_transport("\\\\.\\AppleAne", &xport, &sess) == APPLE_ANE_OK);

        ane_ep_surface_t s_in, s_out;
        ane_ep_surface_desc_t sd;
        memset(&sd, 0, sizeof(sd));
        sd.usage_flags = APPLE_ANE_SURF_INPUT_TENSOR;
        sd.dtype = APPLE_ANE_DTYPE_BF16;
        sd.dim_n = 1u; sd.dim_c = 4u; sd.dim_h = 2u; sd.dim_w = 5u;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_in) == APPLE_ANE_OK);
        sd.usage_flags = APPLE_ANE_SURF_OUTPUT_TENSOR;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_out) == APPLE_ANE_OK);

        ane_ep_graph_node_t node;
        memset(&node, 0, sizeof(node));
        node.op             = ANE_EP_OP_ELEMWISE_GELU;
        node.dtype          = APPLE_ANE_DTYPE_BF16;
        node.input_surface  = s_in.handle;
        node.output_surface = s_out.handle;
        node.n = 1u; node.c_in = 4u; node.c_out = 4u; node.h = 2u; node.w = 5u;
        ane_ep_graph_desc_t graph = { &node, 1u, 0u };

        uint64_t fence = 0ULL;
        CHECK(ane_ep_submit_graph(sess, &graph, 4u, APPLE_ANE_TASK_FLAG_REALTIME, &fence) == APPLE_ANE_OK);
        CHECK(fence == 1ULL);

        /* Inspect uploaded H16 program blob directly */
        ane_ep_program_header_t phdr;
        apple_ane_h16_td_ext_t td_ext;
        CHECK(dev.last_prog_size >= sizeof(phdr) + sizeof(ane_ep_lowered_op_record_t) + sizeof(td_ext));
        memcpy(&phdr, dev.last_prog_snapshot, sizeof(phdr));
        CHECK(phdr.magic == ANE_EP_LOWERED_PROG_MAGIC && phdr.ane_gen == APPLE_ANE_GEN_H16);
        CHECK(phdr.td_stride == 64u && phdr.row_align_bytes == 64u);
        memcpy(&td_ext, dev.last_prog_snapshot + phdr.td_offset, sizeof(td_ext));
        CHECK((td_ext.base.queue_and_flags >> 24u) == APPLE_ANE_TD_MAGIC);
        CHECK(((td_ext.base.queue_and_flags >> 3u) & 0x1Fu) == 1u);
        CHECK((td_ext.base.queue_and_flags & 0x7u) == 4u);
        CHECK((td_ext.ext_magic_gen & 0xFFu) == APPLE_ANE_H16_TD_EXT_MAGIC);
        CHECK(((td_ext.ext_magic_gen >> 16u) & 0xFFFFu) == APPLE_ANE_DTYPE_BF16);
        CHECK(td_ext.mpm_sid_mask == ((1u << 0u) | (1u << 11u)));
        CHECK(td_ext.bf16_tile_cfg == 1u);
        CHECK(td_ext.aux_channel_mask == 0x0Fu);

        /* ORT EP C ABI accepts BF16 on M4 H16 */
        int dummy_ort = 0;
        OrtSessionOptions *ort_opts = (OrtSessionOptions *)&dummy_ort;
        ane_ep_ort_options_t ep_opts;
        memset(&ep_opts, 0, sizeof(ep_opts));
        ep_opts.struct_size = (uint32_t)sizeof(ep_opts);
        ep_opts.ane_flags   = ANE_EP_ORT_FLAG_USE_FP16 | ANE_EP_ORT_FLAG_USE_BF16;
        ep_opts.transport   = &xport;
        OrtStatus *ost = OrtSessionOptionsAppendExecutionProvider_AppleAne_V2(ort_opts, &ep_opts);
        CHECK(ost == NULL);
        ane_ep_ort_detach(ort_opts);

        CHECK(ane_ep_free_surface(sess, s_in.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, s_out.handle) == APPLE_ANE_OK);
        ane_ep_close(sess);
        mock_kmdf_destroy(&dev);
    }

    /* Scenario B2: M4 (T8132 / Mac16,13, ane_type=0x100, bypass-10) H16 Active */
    {
        mock_kmdf_dev_t dev;
        mock_kmdf_init(&dev, APPLE_ANE_SOC_T8132, false, false);
        ane_ep_transport_ops_t xport = mock_kmdf_transport(&dev);

        ane_ep_session_t *sess = NULL;
        CHECK(ane_ep_open_with_transport("\\\\.\\AppleAne", &xport, &sess) == APPLE_ANE_OK);

        apple_ane_get_caps_t caps;
        CHECK(ane_ep_query_caps(sess, &caps) == APPLE_ANE_OK);
        CHECK(caps.soc_id == APPLE_ANE_SOC_T8132 && caps.ane_gen == APPLE_ANE_GEN_H16 &&
              caps.ane_type == 0x100u);

        ane_ep_surface_t s_in, s_out;
        ane_ep_surface_desc_t sd;
        memset(&sd, 0, sizeof(sd));
        sd.usage_flags = APPLE_ANE_SURF_INPUT_TENSOR;
        sd.dtype = APPLE_ANE_DTYPE_BF16;
        sd.dim_n = 1u; sd.dim_c = 2u; sd.dim_h = 2u; sd.dim_w = 4u;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_in) == APPLE_ANE_OK);
        sd.usage_flags = APPLE_ANE_SURF_OUTPUT_TENSOR;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s_out) == APPLE_ANE_OK);

        ane_ep_graph_node_t node;
        memset(&node, 0, sizeof(node));
        node.op             = ANE_EP_OP_ELEMWISE_GELU;
        node.dtype          = APPLE_ANE_DTYPE_BF16;
        node.input_surface  = s_in.handle;
        node.output_surface = s_out.handle;
        node.n = 1u; node.c_in = 2u; node.c_out = 2u; node.h = 2u; node.w = 4u;
        ane_ep_graph_desc_t graph = { &node, 1u, 0u };

        uint64_t fence = 0ULL;
        CHECK(ane_ep_submit_graph(sess, &graph, 2u, APPLE_ANE_TASK_FLAG_REALTIME, &fence) == APPLE_ANE_OK);
        CHECK(fence == 1ULL);

        CHECK(ane_ep_free_surface(sess, s_in.handle) == APPLE_ANE_OK);
        CHECK(ane_ep_free_surface(sess, s_out.handle) == APPLE_ANE_OK);
        ane_ep_close(sess);
        mock_kmdf_destroy(&dev);
    }

    /* Scenario C: STUB_ACPI & HW_GATED fail-closed & graceful CPU fallback */
    for (int mode = 0; mode < 2; ++mode) {
        bool is_stub = (mode == 0);
        mock_kmdf_dev_t dev;
        mock_kmdf_init(&dev, APPLE_ANE_SOC_T8112, is_stub, !is_stub);
        ane_ep_transport_ops_t xport = mock_kmdf_transport(&dev);

        ane_ep_session_t *sess = NULL;
        CHECK(ane_ep_open_with_transport("\\\\.\\AppleAne", &xport, &sess) == APPLE_ANE_OK);

        ane_ep_mcdm_adapter_info_t mcdm;
        CHECK(ane_ep_get_mcdm_adapter_info(sess, &mcdm) == APPLE_ANE_OK);
        CHECK(!mcdm.hw_ready);
        CHECK(is_stub ? mcdm.stub_mode : mcdm.el2_gated);

        ane_ep_surface_t s;
        ane_ep_surface_desc_t sd;
        memset(&sd, 0, sizeof(sd));
        sd.usage_flags = APPLE_ANE_SURF_INPUT_TENSOR;
        sd.dtype = APPLE_ANE_DTYPE_FP16;
        sd.size_bytes = 4096ULL;
        CHECK(ane_ep_alloc_surface(sess, &sd, &s) == APPLE_ANE_ERR_HW_GATED);

        ane_ep_graph_node_t dummy_node;
        memset(&dummy_node, 0, sizeof(dummy_node));
        ane_ep_graph_desc_t dummy_graph = { &dummy_node, 1u, 0u };
        uint64_t fence = 0ULL;
        CHECK(ane_ep_submit_graph(sess, &dummy_graph, 0u, 0u, &fence) == APPLE_ANE_ERR_HW_GATED);
        CHECK(dev.mmio_hw.total_reads == 0u && dev.mmio_hw.total_writes == 0u);
        ane_ep_close(sess);

        /* ORT EP without fallback flag -> fails closed with APPLE_ANE_ERR_HW_GATED */
        int dummy_ort = 0;
        OrtSessionOptions *ort_opts = (OrtSessionOptions *)&dummy_ort;
        ane_ep_ort_options_t ep_opts;
        memset(&ep_opts, 0, sizeof(ep_opts));
        ep_opts.struct_size = (uint32_t)sizeof(ep_opts);
        ep_opts.ane_flags   = ANE_EP_ORT_FLAG_USE_FP16;
        ep_opts.transport   = &xport;
        OrtStatus *ost = OrtSessionOptionsAppendExecutionProvider_AppleAne_V2(ort_opts, &ep_opts);
        CHECK(ost != NULL);
        CHECK(ane_ep_ort_status_code(ost) == APPLE_ANE_ERR_HW_GATED);
        CHECK(strstr(ane_ep_ort_status_message(ost), is_stub ? "STUB_ACPI" : "HW_GATED") != NULL);
        ane_ep_ort_release_status(ost);

        /* ORT EP with ALLOW_CPU_FALLBACK -> attaches cleanly with cpu_fallback_active=true */
        ep_opts.ane_flags = ANE_EP_ORT_FLAG_USE_FP16 | ANE_EP_ORT_FLAG_ALLOW_CPU_FALLBACK;
        ost = OrtSessionOptionsAppendExecutionProvider_AppleAne_V2(ort_opts, &ep_opts);
        CHECK(ost == NULL);
        ane_ep_ort_binding_info_t binfo;
        CHECK(ane_ep_ort_get_binding(ort_opts, &binfo));
        CHECK(binfo.attached && !binfo.hw_ready && binfo.cpu_fallback_active);
        ane_ep_ort_detach(ort_opts);

        mock_kmdf_destroy(&dev);
    }

    /* NULL OrtSessionOptions & host default transport (non-Windows) negative checks */
    {
        OrtStatus *ost = OrtSessionOptionsAppendExecutionProvider_AppleAne(NULL, 0u);
        CHECK(ost != NULL && ane_ep_ort_status_code(ost) == APPLE_ANE_ERR_INVALID_ARG);
        ane_ep_ort_release_status(ost);

        int dummy_ort = 0;
        ost = OrtSessionOptionsAppendExecutionProvider_AppleAne((OrtSessionOptions *)&dummy_ort, 0u);
        CHECK(ost != NULL && ane_ep_ort_status_code(ost) == APPLE_ANE_ERR_NO_HW);
        ane_ep_ort_release_status(ost);
    }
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
    RUN_TEST(test_write_read_surface_bounds_and_negative_cases);
    RUN_TEST(test_rtkit_boot_handshake_and_el2_hw_ready);
    RUN_TEST(test_h16_extended_td_fields_and_validation);
    RUN_TEST(test_umd_64b_padding_and_fp16_helpers);
    RUN_TEST(test_umd_ep_end_to_end_h14_h16_and_ort_fallback);
    printf("=== ALL %u TESTS PASSED (%u assertions, 0 failures) ===\n",
           g_tests_passed, g_assertions);
    return 0;
}
