/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_apple_camera.c - Comprehensive ASan + UBSan Host Test Suite for AppleCamera ISP Core
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apple_isp_core.h"
#include "apple_isp_fw.h"

/* ==========================================================================
 * Test Harness & Mock Hardware (DART + ASC/RTKit v12 Firmware Simulator)
 * ========================================================================== */

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

typedef struct mock_mbox_msg {
    uint64_t msg0;
    uint32_t msg1;
} mock_mbox_msg_t;

#define MOCK_FIFO_CAP 64u

typedef struct mock_isp_hw {
    /* DART registers */
    uint32_t dart_tcr[256];
    uint32_t dart_ttbr[256];
    uint32_t dart_enable_streams[8];
    uint32_t dart_protect;
    uint32_t dart_tlb_op;
    uint32_t dart_tlb_sid;
    bool     dart_tlb_stuck_busy;
    apple_isp_dart_type_t dart_type;

    /* ASC / Mailbox / Coproc / PMGR registers */
    uint32_t asc_cpu_ctrl;
    uint32_t asc_cpu_status;
    uint32_t asc_version;
    uint32_t pmgr_isp_reg;
    bool     pmgr_stuck;
    uint32_t bar0_reads;
    uint32_t mbox_offset;
    bool     a2i_stuck_full;
    bool     mbox_dead_all_ones;
    uint64_t a2i_pending_msg0;

    /* I2A FIFO (firmware -> host) */
    mock_mbox_msg_t i2a_fifo[MOCK_FIFO_CAP];
    uint32_t        i2a_head;
    uint32_t        i2a_tail;
    uint32_t        i2a_count;

    /* A2I log (host -> firmware) */
    mock_mbox_msg_t a2i_log[MOCK_FIFO_CAP];
    uint32_t        a2i_log_count;

    /* Automated RTKit v12 firmware state machine */
    bool     auto_rtkit_fw;
    uint32_t fw_syslog_buf_acks;
    uint32_t fw_oslog_buf_acks;
    uint32_t fw_ioreport_buf_acks;

    /* Fake physical DMA allocator (above 1 TB for M4 Max stress testing!) */
    uint64_t next_dma_pa;
    void    *dma_allocs[16];
    uint32_t dma_alloc_count;
} mock_isp_hw_t;

static void mock_i2a_push(mock_isp_hw_t *hw, uint8_t ep, uint64_t msg0)
{
    CHECK(hw->i2a_count < MOCK_FIFO_CAP);
    hw->i2a_fifo[hw->i2a_tail].msg0 = msg0;
    hw->i2a_fifo[hw->i2a_tail].msg1 = (uint32_t)ep;
    hw->i2a_tail = (hw->i2a_tail + 1u) % MOCK_FIFO_CAP;
    hw->i2a_count++;
}

static void mock_fw_on_a2i(mock_isp_hw_t *hw, uint8_t ep, uint64_t msg0)
{
    if (hw->a2i_log_count < MOCK_FIFO_CAP) {
        hw->a2i_log[hw->a2i_log_count].msg0 = msg0;
        hw->a2i_log[hw->a2i_log_count].msg1 = (uint32_t)ep;
        hw->a2i_log_count++;
    }
    if (!hw->auto_rtkit_fw) {
        return;
    }

    if (ep == APPLE_ISP_RTKIT_EP_MGMT) {
        uint32_t mtype = apple_isp_rtkit_msg_type(msg0);
        if (mtype == APPLE_ISP_RTKIT_MGMT_IOP_PWR_STATE) {
            uint32_t pwr = (uint32_t)(msg0 & APPLE_ISP_RTKIT_PWR_MASK);
            if (pwr == APPLE_ISP_RTKIT_PWR_INIT) {
                /* Send HELLO v11..v12 */
                uint64_t hello = apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_HELLO) |
                                 (uint64_t)APPLE_ISP_RTKIT_MIN_VERSION |
                                 ((uint64_t)APPLE_ISP_RTKIT_MAX_VERSION << 16u);
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_MGMT, hello);
            } else if (pwr == APPLE_ISP_RTKIT_PWR_ON) {
                /* Emit system endpoint traffic & buffer requests before IOP_PWR_ACK(ON) */
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_SYSLOG,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_BUF_REQUEST) |
                              (2ULL << APPLE_ISP_RTKIT_BUF_PAGES_SHIFT));
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_OSLOG,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_BUF_REQUEST) |
                              (1ULL << APPLE_ISP_RTKIT_BUF_PAGES_SHIFT));
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_IOREPORT,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_BUF_REQUEST) |
                              (1ULL << APPLE_ISP_RTKIT_BUF_PAGES_SHIFT));
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_SYSLOG,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_SYSLOG_INIT));
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_SYSLOG,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_SYSLOG_LOG) | 0x1234ULL);
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_OSLOG,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_OSLOG_INIT));
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_OSLOG,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_OSLOG_ACK) | 0x56ULL);
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_IOREPORT,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_IOREPORT_ACK8) | 0x78ULL);
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_IOREPORT,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_IOREPORT_ACKC) | 0x9AULL);
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_MGMT,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_IOP_PWR_ACK) |
                              APPLE_ISP_RTKIT_PWR_ON);
            } else if (pwr == APPLE_ISP_RTKIT_PWR_SLEEP) {
                mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_MGMT,
                              apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_IOP_PWR_ACK) |
                              APPLE_ISP_RTKIT_PWR_SLEEP);
            }
        } else if (mtype == APPLE_ISP_RTKIT_MGMT_HELLO_ACK) {
            /* Send EPMAP base 0 (eps 0..31) with DONE bit -> includes CRASHLOG/SYSLOG/DEBUG/IOREPORT/OSLOG,
             * and base 1 (eps 32..63) with CISP (0x20 = bit 0 of base 1)! */
            uint32_t low_eps = (1u << APPLE_ISP_RTKIT_EP_MGMT) |
                               (1u << APPLE_ISP_RTKIT_EP_CRASHLOG) |
                               (1u << APPLE_ISP_RTKIT_EP_SYSLOG) |
                               (1u << APPLE_ISP_RTKIT_EP_DEBUG) |
                               (1u << APPLE_ISP_RTKIT_EP_IOREPORT) |
                               (1u << APPLE_ISP_RTKIT_EP_OSLOG);
            uint32_t hi_eps  = (1u << (APPLE_ISP_RTKIT_EP_CISP - 32u));
            mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_MGMT,
                          apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_EPMAP) |
                          (0ULL << APPLE_ISP_RTKIT_EPMAP_BASE_SHIFT) | (uint64_t)low_eps);
            mock_i2a_push(hw, APPLE_ISP_RTKIT_EP_MGMT,
                          apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MGMT_EPMAP) |
                          APPLE_ISP_RTKIT_EPMAP_DONE_BIT |
                          (1ULL << APPLE_ISP_RTKIT_EPMAP_BASE_SHIFT) | (uint64_t)hi_eps);
        }
    } else if (ep == APPLE_ISP_RTKIT_EP_SYSLOG &&
               apple_isp_rtkit_msg_type(msg0) == APPLE_ISP_RTKIT_MSG_BUF_REQUEST) {
        hw->fw_syslog_buf_acks++;
    } else if (ep == APPLE_ISP_RTKIT_EP_OSLOG &&
               apple_isp_rtkit_msg_type(msg0) == APPLE_ISP_RTKIT_MSG_BUF_REQUEST) {
        hw->fw_oslog_buf_acks++;
    } else if (ep == APPLE_ISP_RTKIT_EP_IOREPORT &&
               apple_isp_rtkit_msg_type(msg0) == APPLE_ISP_RTKIT_MSG_BUF_REQUEST) {
        hw->fw_ioreport_buf_acks++;
    }
}

static uint32_t mock_mmio_r32(void *ctx, uint32_t bank, uint32_t off)
{
    mock_isp_hw_t *hw = (mock_isp_hw_t *)ctx;

    if (bank == APPLE_ISP_BANK_DART) {
        if (hw->dart_type == APPLE_ISP_DART_T8020) {
            if (off == APPLE_DART_T8020_TLB_OP) {
                return hw->dart_tlb_stuck_busy ? APPLE_DART_T8020_TLB_OP_BUSY : 0u;
            }
        } else {
            if (off == APPLE_DART_T8110_TLB_OP) {
                return hw->dart_tlb_stuck_busy ? APPLE_DART_T8110_TLB_OP_BUSY : 0u;
            }
            if (off == APPLE_DART_T8110_PROTECT) {
                return hw->dart_protect;
            }
        }
        return 0u;
    }

    if (bank == APPLE_ISP_BANK_AUX) {
        if (off == APPLE_ISP_PMGR_T8103_OFF || off == APPLE_ISP_PMGR_T6020_OFF) {
            return hw->pmgr_isp_reg;
        }
        return 0u;
    }

    if (bank == APPLE_ISP_BANK_ISP) {
        hw->bar0_reads++;
        if (off == APPLE_ISP_ASC_VERSION) {
            return hw->asc_version;
        }
        return 0u;
    }

    if (bank == APPLE_ISP_BANK_ASC) {
        if (off == APPLE_ISP_ASC_CPU_CONTROL) {
            hw->bar0_reads++;
            return hw->asc_cpu_ctrl;
        }
        if (off == APPLE_ISP_COPROC_STATUS) {
            hw->bar0_reads++;
            return hw->asc_cpu_status;
        }
        if (off == hw->mbox_offset + APPLE_ISP_MBOX_A2I_CONTROL) {
            if (hw->mbox_dead_all_ones) {
                return 0xFFFFFFFFu;
            }
            return hw->a2i_stuck_full ? APPLE_ISP_MBOX_CTRL_FULL : 0u;
        }
        if (off == hw->mbox_offset + APPLE_ISP_MBOX_I2A_CONTROL) {
            if (hw->mbox_dead_all_ones) {
                return 0xFFFFFFFFu;
            }
            return (hw->i2a_count == 0u) ? APPLE_ISP_MBOX_CTRL_EMPTY : 0u;
        }
        if (off == hw->mbox_offset + APPLE_ISP_MBOX_I2A_RECV1) {
            if (hw->i2a_count == 0u) {
                return 0u;
            }
            uint32_t m1 = hw->i2a_fifo[hw->i2a_head].msg1;
            hw->i2a_head = (hw->i2a_head + 1u) % MOCK_FIFO_CAP;
            hw->i2a_count--;
            return m1;
        }
    }
    return 0u;
}

static void mock_mmio_w32(void *ctx, uint32_t bank, uint32_t off, uint32_t val)
{
    mock_isp_hw_t *hw = (mock_isp_hw_t *)ctx;

    if (bank == APPLE_ISP_BANK_DART) {
        if (hw->dart_type == APPLE_ISP_DART_T8020) {
            if (off == APPLE_DART_T8020_TLB_OP) {
                hw->dart_tlb_op = val;
            } else if (off == APPLE_DART_T8020_TLB_SIDMASK) {
                hw->dart_tlb_sid = val;
            } else if (off >= APPLE_DART_T8020_TCR_BASE && off < APPLE_DART_T8020_TCR_BASE + 128u) {
                hw->dart_tcr[(off - APPLE_DART_T8020_TCR_BASE) / 4u] = val;
            } else if (off >= APPLE_DART_T8020_TTBR_BASE &&
                       off < APPLE_DART_T8020_TTBR_BASE + 32u * APPLE_DART_T8020_TTBR_STRIDE) {
                uint32_t sid = (off - APPLE_DART_T8020_TTBR_BASE) / APPLE_DART_T8020_TTBR_STRIDE;
                hw->dart_ttbr[sid] = val;
            }
        } else {
            if (off == APPLE_DART_T8110_TLB_OP) {
                hw->dart_tlb_op  = val;
                hw->dart_tlb_sid = val & APPLE_DART_T8110_TLB_SID_MASK;
            } else if (off >= APPLE_DART_T8110_ENABLE_STREAMS &&
                       off < APPLE_DART_T8110_ENABLE_STREAMS + 32u) {
                hw->dart_enable_streams[(off - APPLE_DART_T8110_ENABLE_STREAMS) / 4u] |= val;
            } else if (off >= APPLE_DART_T8110_TCR_BASE && off < APPLE_DART_T8110_TCR_BASE + 1024u) {
                hw->dart_tcr[(off - APPLE_DART_T8110_TCR_BASE) / 4u] = val;
            } else if (off >= APPLE_DART_T8110_TTBR_BASE && off < APPLE_DART_T8110_TTBR_BASE + 1024u) {
                hw->dart_ttbr[(off - APPLE_DART_T8110_TTBR_BASE) / 4u] = val;
            }
        }
        return;
    }

    if (bank == APPLE_ISP_BANK_AUX) {
        if (off == APPLE_ISP_PMGR_T8103_OFF || off == APPLE_ISP_PMGR_T6020_OFF) {
            uint32_t target = val & APPLE_ISP_PMGR_PS_TARGET_MASK;
            if (hw->pmgr_stuck) {
                hw->pmgr_isp_reg = (hw->pmgr_isp_reg & ~APPLE_ISP_PMGR_PS_TARGET_MASK) | target;
            } else {
                hw->pmgr_isp_reg = (val & ~APPLE_ISP_PMGR_PS_ACTUAL_MASK) |
                                   (target << APPLE_ISP_PMGR_PS_ACTUAL_SHIFT);
            }
        }
        return;
    }

    if (bank == APPLE_ISP_BANK_ASC) {
        if (off == APPLE_ISP_ASC_CPU_CONTROL) {
            hw->asc_cpu_ctrl = val;
            return;
        }
        if (off == hw->mbox_offset + APPLE_ISP_MBOX_A2I_SEND1) {
            mock_fw_on_a2i(hw, (uint8_t)(val & 0xFFu), hw->a2i_pending_msg0);
            return;
        }
    }
}

static uint64_t mock_mmio_r64(void *ctx, uint32_t bank, uint32_t off)
{
    mock_isp_hw_t *hw = (mock_isp_hw_t *)ctx;
    if (bank == APPLE_ISP_BANK_ASC && off == hw->mbox_offset + APPLE_ISP_MBOX_I2A_RECV0) {
        if (hw->i2a_count == 0u) {
            return 0ULL;
        }
        return hw->i2a_fifo[hw->i2a_head].msg0;
    }
    return 0ULL;
}

static void mock_mmio_w64(void *ctx, uint32_t bank, uint32_t off, uint64_t val)
{
    mock_isp_hw_t *hw = (mock_isp_hw_t *)ctx;
    if (bank == APPLE_ISP_BANK_ASC && off == hw->mbox_offset + APPLE_ISP_MBOX_A2I_SEND0) {
        hw->a2i_pending_msg0 = val;
    }
}

static void mock_mmio_udelay(void *ctx, uint32_t us)
{
    (void)ctx;
    (void)us;
}

static void *mock_alloc_dma(void *ctx, uint64_t size, uint64_t *pa_out)
{
    mock_isp_hw_t *hw = (mock_isp_hw_t *)ctx;
    void *ptr;
    uint64_t aligned = (size + APPLE_ISP_PAGE_MASK) & ~APPLE_ISP_PAGE_MASK;
    if (hw->dma_alloc_count >= 16u) {
        return NULL;
    }
    ptr = calloc(1u, (size_t)aligned);
    if (ptr == NULL) {
        return NULL;
    }
    *pa_out = hw->next_dma_pa;
    hw->next_dma_pa += aligned;
    hw->dma_allocs[hw->dma_alloc_count++] = ptr;
    return ptr;
}

static void mock_free_dma(void *ctx, void *va, uint64_t pa, uint64_t size)
{
    mock_isp_hw_t *hw = (mock_isp_hw_t *)ctx;
    (void)pa;
    (void)size;
    for (uint32_t i = 0u; i < hw->dma_alloc_count; ++i) {
        if (hw->dma_allocs[i] == va) {
            free(va);
            hw->dma_allocs[i] = NULL;
            return;
        }
    }
}

static void mock_hw_cleanup(mock_isp_hw_t *hw)
{
    for (uint32_t i = 0u; i < hw->dma_alloc_count; ++i) {
        free(hw->dma_allocs[i]);
        hw->dma_allocs[i] = NULL;
    }
    hw->dma_alloc_count = 0u;
}

static apple_isp_mmio_ops_t mock_make_mmio(mock_isp_hw_t *hw)
{
    apple_isp_mmio_ops_t ops;
    ops.ctx     = hw;
    ops.read32  = mock_mmio_r32;
    ops.write32 = mock_mmio_w32;
    ops.read64  = mock_mmio_r64;
    ops.write64 = mock_mmio_w64;
    ops.udelay  = mock_mmio_udelay;
    return ops;
}

/* ==========================================================================
 * Test 1: Multi-SoC ISP Hardware Profiles (M1 / M2 / M2 Pro/Max / M4 / M4 Max)
 * ========================================================================== */

static void test_soc_profiles(void)
{
    const apple_isp_soc_profile_t *m1   = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8103);
    const apple_isp_soc_profile_t *m2   = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    const apple_isp_soc_profile_t *m2p  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6020);
    const apple_isp_soc_profile_t *m2m  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6021);
    const apple_isp_soc_profile_t *m4   = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8132);
    const apple_isp_soc_profile_t *m4m  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6041);

    CHECK(apple_isp_profile_count() == 6u);
    CHECK(m1 != NULL && m2 != NULL && m2p != NULL && m2m != NULL && m4 != NULL && m4m != NULL);
    CHECK(apple_isp_profile_at(6u) == NULL);
    CHECK(apple_isp_find_profile_by_chip_id(0xDEADu) == NULL);

    /* Real M2 Air (T8112) ADT hardware addresses */
    CHECK(m2->isp_base == 0x22A000000ULL);
    CHECK(m2->isp_size == 0x4000000u);
    CHECK(m2->dart_base == 0x22C4A8000ULL);
    CHECK(m2->dart_size == 0x4000u);
    CHECK(m2->dart_type == APPLE_ISP_DART_T8110);
    CHECK(m2->isp_irqs[0] == 269u && m2->isp_irqs[3] == 272u && m2->dart_irq == 274u);
    CHECK(m2->max_width == 1920u && m2->max_height == 1080u && !m2->has_center_stage);

    /* Real M4 Max (T6041) IODT hardware addresses */
    CHECK(m4m->isp_base == 0x580000000ULL);
    CHECK(m4m->isp_size == 0x3FF0000u);
    CHECK(m4m->dart_base == 0x5828C0000ULL);
    CHECK(m4m->dart_size == 0xC000u);
    CHECK(m4m->dart_type == APPLE_ISP_DART_T8110);
    CHECK(m4m->isp_irqs[0] == 646u && m4m->isp_irqs[3] == 649u && m4m->dart_irq == 664u);
    CHECK(m4m->dram_base == 0x10000000000ULL); /* 1 TB */
    CHECK(m4m->sensor_mp == 12u && m4m->has_center_stage);

    /* M1 720p vs M2/M4 1080p mode gating */
    CHECK(apple_isp_profile_supports_mode(m1, 1280u, 720u, 30u));
    CHECK(!apple_isp_profile_supports_mode(m1, 1920u, 1080u, 30u));
    CHECK(apple_isp_profile_supports_mode(m2, 1280u, 720u, 30u));
    CHECK(apple_isp_profile_supports_mode(m2, 1920u, 1080u, 30u));
    CHECK(apple_isp_profile_supports_mode(m4m, 1920u, 1080u, 30u));
    CHECK(!apple_isp_profile_supports_mode(m4m, 1920u, 1080u, 60u));
    CHECK(!apple_isp_profile_supports_mode(m4m, 640u, 480u, 30u));

    /* ACPI HID & physical base lookup */
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC08103") == m1);
    CHECK(apple_isp_find_profile_by_hid("acpi\\apc08112") == m2);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC06020") == m2p);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC06021") == m2m);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC08132") == m4);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC06041") == m4m);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APPL000B") == m2);
    CHECK(apple_isp_find_profile_by_base(0x580000000ULL, 0x5828C0000ULL, 0xC000u) == m4m);
    CHECK(apple_isp_find_profile_by_base(0x22A000000ULL, 0x22C4A8000ULL, 0x4000u) == m2);

    printf("[PASS] test_soc_profiles (6 SoCs: T8103/T8112/T6020/T6021/T8132/T6041)\n");
}

/* ==========================================================================
 * Test 2: DART-ISP 64-bit IOVA Allocation (>32 GiB & >1 TB) + Faults
 * ========================================================================== */

static void test_dart_64bit_iova(void)
{
    const apple_isp_soc_profile_t *m4m = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6041);
    const apple_isp_soc_profile_t *m1  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8103);
    mock_isp_hw_t hw;
    apple_isp_mmio_ops_t mmio;
    apple_isp_dart_t dart;
    uint64_t ptes[512];
    uint64_t iova1 = 0ULL, iova2 = 0ULL, iova_sg = 0ULL, iova_reuse = 0ULL;
    uint64_t pa_out = 0ULL;

    /* PTE round-trip above 32 GiB, above 1 TB, and up to 45-bit PA */
    {
        const uint64_t test_pas[] = {
            0x000080004000ULL, /* > 32 GiB (M1/M2 DRAM) */
            0x00088765C000ULL, /* > 34 GiB */
            0x010000000000ULL, /* Exact 1 TB (M4 Max DRAM base) */
            0x0108ABCD4000ULL, /* > 1 TB + 34 GiB */
            0x03FF12348000ULL, /* ~4 TB (42-bit max range) */
            0x12345678C000ULL  /* 45-bit PA (>18 TB) */
        };
        for (size_t i = 0u; i < sizeof(test_pas) / sizeof(test_pas[0]); ++i) {
            uint64_t pte_8110 = apple_isp_dart_encode_pte(APPLE_ISP_DART_T8110,
                                                          test_pas[i], APPLE_DART_PROT_RW);
            uint64_t dec_8110 = apple_isp_dart_decode_pte(APPLE_ISP_DART_T8110, pte_8110);
            CHECK(dec_8110 == test_pas[i]);

            uint64_t pte_8020 = apple_isp_dart_encode_pte(APPLE_ISP_DART_T8020,
                                                          test_pas[i], APPLE_DART_PROT_RW);
            uint64_t dec_8020 = apple_isp_dart_decode_pte(APPLE_ISP_DART_T8020, pte_8020);
            CHECK(dec_8020 == test_pas[i]);
        }
    }

    /* Full T8110 DART stream map/translate/unmap/reuse */
    memset(&hw, 0, sizeof(hw));
    hw.dart_type = APPLE_ISP_DART_T8110;
    mmio = mock_make_mmio(&hw);

    CHECK(apple_isp_dart_init(&dart, m4m, &mmio, ptes, 512u, 0x10020000000ULL) == APPLE_ISP_OK);
    CHECK(apple_isp_dart_enable_stream(&dart, 0u) == APPLE_ISP_OK);
    CHECK(hw.dart_enable_streams[0] == 1u);
    CHECK(hw.dart_tcr[0] == APPLE_DART_T8110_TCR_TRANSLATE_EN);
    CHECK((hw.dart_ttbr[0] & APPLE_DART_T8110_TTBR_VALID) != 0u);
    CHECK(hw.dart_tlb_op == (APPLE_DART_T8110_TLB_OP_FLUSH_SID | 0u));

    /* Verify T8110 PROTECT lock prevents overwriting iBoot TTBR/TCR */
    {
        hw.dart_protect = APPLE_DART_T8110_PROTECT_TTBR_TCR;
        hw.dart_tcr[5]  = 0xAABBCCDDu;
        hw.dart_ttbr[5] = 0x11223344u;
        CHECK(apple_isp_dart_enable_stream(&dart, 5u) == APPLE_ISP_OK);
        CHECK((hw.dart_enable_streams[0] & (1u << 5)) != 0u);
        CHECK(hw.dart_tcr[5] == 0xAABBCCDDu);
        CHECK(hw.dart_ttbr[5] == 0x11223344u);
        CHECK(hw.dart_tlb_op == (APPLE_DART_T8110_TLB_OP_FLUSH_SID | 5u));
        hw.dart_protect = 0u;
        CHECK(apple_isp_dart_enable_stream(&dart, 0u) == APPLE_ISP_OK);
    }

    /* Map >32 GiB and >1 TB buffers */
    CHECK(apple_isp_dart_map(&dart, 0x00810000000ULL, 4u * APPLE_ISP_PAGE_SIZE,
                             APPLE_DART_PROT_RW, &iova1) == APPLE_ISP_OK);
    CHECK(apple_isp_dart_map(&dart, 0x10040000000ULL, 8u * APPLE_ISP_PAGE_SIZE,
                             APPLE_DART_PROT_RW, &iova2) == APPLE_ISP_OK);
    CHECK(iova2 == iova1 + 4u * APPLE_ISP_PAGE_SIZE);

    CHECK(apple_isp_dart_translate(&dart, iova1 + 0x1234ULL, &pa_out) == APPLE_ISP_OK);
    CHECK(pa_out == 0x00810001234ULL);
    CHECK(apple_isp_dart_translate(&dart, iova2 + (5u * APPLE_ISP_PAGE_SIZE) + 0x3FFCu, &pa_out) == APPLE_ISP_OK);
    CHECK(pa_out == 0x10040000000ULL + (5u * APPLE_ISP_PAGE_SIZE) + 0x3FFCu);

    /* Scatter-gather mapping mixing >32 GiB and >1 TB non-contiguous pages */
    {
        const uint64_t sg_pas[3] = {
            0x00855550000ULL,
            0x10099994000ULL,
            0x10123458000ULL
        };
        CHECK(apple_isp_dart_map_sg(&dart, sg_pas, 3u, APPLE_DART_PROT_READ, &iova_sg) == APPLE_ISP_OK);
        for (uint32_t p = 0u; p < 3u; ++p) {
            CHECK(apple_isp_dart_translate(&dart, iova_sg + ((uint64_t)p * APPLE_ISP_PAGE_SIZE) + 0x40ULL,
                                           &pa_out) == APPLE_ISP_OK);
            CHECK(pa_out == sg_pas[p] + 0x40ULL);
        }
    }

    /* Unmap first block and verify IOVA slot reuse */
    CHECK(apple_isp_dart_unmap(&dart, iova1) == APPLE_ISP_OK);
    CHECK(apple_isp_dart_translate(&dart, iova1, &pa_out) == APPLE_ISP_ERR_BOUNDS);
    CHECK(apple_isp_dart_map(&dart, 0x10088880000ULL, 4u * APPLE_ISP_PAGE_SIZE,
                             APPLE_DART_PROT_RW, &iova_reuse) == APPLE_ISP_OK);
    CHECK(iova_reuse == iova1);

    /* Fault checks: unaligned PA, stuck TLB busy timeout, T8020 DART enable */
    CHECK(apple_isp_dart_map(&dart, 0x10000001000ULL, APPLE_ISP_PAGE_SIZE,
                             APPLE_DART_PROT_RW, &iova_reuse) == APPLE_ISP_ERR_BOUNDS);
    hw.dart_tlb_stuck_busy = true;
    CHECK(apple_isp_dart_flush_tlb(&dart, 0u) == APPLE_ISP_ERR_TIMEOUT);

    /* Verify M1 T8020 DART path */
    hw.dart_tlb_stuck_busy = false;
    hw.dart_type = APPLE_ISP_DART_T8020;
    CHECK(apple_isp_dart_init(&dart, m1, &mmio, ptes, 512u, 0x802000000ULL) == APPLE_ISP_OK);
    CHECK(apple_isp_dart_enable_stream(&dart, 0u) == APPLE_ISP_OK);
    CHECK(hw.dart_tcr[0] == APPLE_DART_T8020_TCR_TRANSLATE_EN);

    printf("[PASS] test_dart_64bit_iova (T8020 & T8110, >32 GiB & >1 TB PA, SG, reuse, timeout)\n");
}

/* ==========================================================================
 * Test 3: RTKit v12 Cold Boot, Warm Attach, Endpoints & Crash Handling
 * ========================================================================== */

static uint32_t g_cisp_rx_seen = 0u;
static uint64_t g_cisp_last_msg = 0ULL;

static void test_cisp_cb(void *ctx, uint64_t msg0, uint32_t msg1)
{
    (void)ctx;
    (void)msg1;
    g_cisp_rx_seen++;
    g_cisp_last_msg = msg0;
}

static void test_rtkit_v12_and_warm_attach(void)
{
    const apple_isp_soc_profile_t *m2 = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    mock_isp_hw_t hw;
    apple_isp_mmio_ops_t mmio;
    apple_isp_rtkit_alloc_ops_t alloc_ops;
    apple_isp_dart_t dart;
    apple_isp_rtkit_t rtk;
    uint64_t ptes[512];
    uint32_t processed = 0u;

    memset(&hw, 0, sizeof(hw));
    hw.dart_type     = APPLE_ISP_DART_T8110;
    hw.mbox_offset   = m2->asc_mbox_offset;
    hw.auto_rtkit_fw = true;
    hw.next_dma_pa   = 0x00820000000ULL;
    mmio = mock_make_mmio(&hw);

    alloc_ops.ctx       = &hw;
    alloc_ops.alloc_dma = mock_alloc_dma;
    alloc_ops.free_dma  = mock_free_dma;

    CHECK(apple_isp_dart_init(&dart, m2, &mmio, ptes, 512u, 0x00810000000ULL) == APPLE_ISP_OK);
    CHECK(apple_isp_dart_enable_stream(&dart, 0u) == APPLE_ISP_OK);

    g_cisp_rx_seen = 0u;
    CHECK(apple_isp_rtkit_init(&rtk, m2, &mmio, &dart, &alloc_ops, test_cisp_cb, NULL) == APPLE_ISP_OK);

    /* Warm attach must fail when ASC CPU is still in reset */
    CHECK(apple_isp_rtkit_attach_running(&rtk) == APPLE_ISP_ERR_STATE);

    /* Cold RTKit v12 boot */
    CHECK(apple_isp_rtkit_boot(&rtk) == APPLE_ISP_OK);
    CHECK(rtk.state == APPLE_ISP_RTKIT_BOOTED);
    CHECK(rtk.version == 12u);
    CHECK((rtk.ep_started & (1ULL << APPLE_ISP_RTKIT_EP_CISP)) != 0ULL);
    CHECK(rtk.stats.buffer_requests == 3u);
    CHECK(rtk.stats.syslog_acks == 2u);
    CHECK(rtk.stats.oslog_acks == 2u);
    CHECK(rtk.stats.ioreport_acks == 2u);
    CHECK(hw.fw_syslog_buf_acks == 1u);
    CHECK(hw.fw_oslog_buf_acks == 1u);
    CHECK(hw.fw_ioreport_buf_acks == 1u);

    /* CISP app message delivery (via poll and via ISR-buffered process_msg) */
    mock_i2a_push(&hw, APPLE_ISP_RTKIT_EP_CISP, 0xCAFEBABE12345678ULL);
    CHECK(apple_isp_rtkit_poll(&rtk, 8u, &processed) == APPLE_ISP_OK);
    CHECK(processed == 1u && g_cisp_rx_seen == 1u && g_cisp_last_msg == 0xCAFEBABE12345678ULL);
    CHECK(apple_isp_rtkit_process_msg(&rtk, 0xFEEDFACE87654321ULL, APPLE_ISP_RTKIT_EP_CISP) == APPLE_ISP_OK);
    CHECK(g_cisp_rx_seen == 2u && g_cisp_last_msg == 0xFEEDFACE87654321ULL);

    /* Warm attach when ASC is already running */
    {
        apple_isp_rtkit_t warm_rtk;
        CHECK(apple_isp_rtkit_init(&warm_rtk, m2, &mmio, &dart, &alloc_ops, test_cisp_cb, NULL) == APPLE_ISP_OK);
        CHECK(apple_isp_rtkit_attach_running(&warm_rtk) == APPLE_ISP_OK);
        CHECK(warm_rtk.state == APPLE_ISP_RTKIT_BOOTED && warm_rtk.attached_warm);
    }

    /* Crashlog fault detection */
    mock_i2a_push(&hw, APPLE_ISP_RTKIT_EP_CRASHLOG, 0x00000000DEAD0001ULL);
    CHECK(apple_isp_rtkit_poll(&rtk, 8u, &processed) == APPLE_ISP_ERR_CRASHED);
    CHECK(rtk.state == APPLE_ISP_RTKIT_CRASHED && rtk.stats.crash_events == 1u);

    /* Bounded TX timeout when A2I FIFO stays full */
    hw.a2i_stuck_full = true;
    CHECK(apple_isp_rtkit_send(&rtk, APPLE_ISP_RTKIT_EP_MGMT, 0ULL) == APPLE_ISP_ERR_TIMEOUT);

    mock_hw_cleanup(&hw);
    printf("[PASS] test_rtkit_v12_and_warm_attach (boot, warm attach, OSLOG/SYSLOG/IOREPORT/CISP, crash, timeout)\n");
}

/* ==========================================================================
 * Test 4: ISP IPC Channel Ring-Buffer Protocol + Full Stream Lifecycle
 * ========================================================================== */

static void test_ipc_and_stream_lifecycle(void)
{
    const apple_isp_soc_profile_t *m4m = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6041);
    mock_isp_hw_t hw;
    apple_isp_mmio_ops_t mmio;
    apple_isp_rtkit_alloc_ops_t alloc_ops;
    apple_isp_dev_t dev;
    uint64_t ptes[1024];
    uint8_t *ipc_ring = NULL;
    uint8_t *frame0 = NULL;
    uint8_t *frame1 = NULL;
    apple_isp_frame_layout_t fhd_layout;
    apple_isp_controls_t ctrl;
    apple_isp_frame_meta_t meta;
    uint32_t done_slot = 99u;

    CHECK(sizeof(apple_isp_chan_entry_t) == 64u);
    CHECK(strcmp(apple_isp_chan_name(APPLE_ISP_CHAN_TERMINAL), "TERMINAL") == 0);
    CHECK(strcmp(apple_isp_chan_name(APPLE_ISP_CHAN_IO), "IO") == 0);
    CHECK(strcmp(apple_isp_chan_name(APPLE_ISP_CHAN_DEBUG), "DEBUG") == 0);
    CHECK(strcmp(apple_isp_chan_name(APPLE_ISP_CHAN_BUF_H2T), "BUF_H2T") == 0);
    CHECK(strcmp(apple_isp_chan_name(APPLE_ISP_CHAN_BUF_T2H), "BUF_T2H") == 0);
    CHECK(strcmp(apple_isp_chan_name(APPLE_ISP_CHAN_SHAREDMALLOC), "SHAREDMALLOC") == 0);
    CHECK(strcmp(apple_isp_chan_name(APPLE_ISP_CHAN_IO_T2H), "IO_T2H") == 0);

    CHECK(apple_isp_calc_frame_layout(APPLE_ISP_FMT_NV12, 1920u, 1080u, &fhd_layout) == APPLE_ISP_OK);
    CHECK(fhd_layout.total_bytes == 1920u * 1080u * 3u / 2u);

    ipc_ring = (uint8_t *)calloc(1u, APPLE_ISP_IPC_TOTAL_RING_BYTES);
    frame0   = (uint8_t *)calloc(1u, (size_t)fhd_layout.total_bytes + APPLE_ISP_PAGE_SIZE);
    frame1   = (uint8_t *)calloc(1u, (size_t)fhd_layout.total_bytes + APPLE_ISP_PAGE_SIZE);
    CHECK(ipc_ring != NULL && frame0 != NULL && frame1 != NULL);

    memset(&hw, 0, sizeof(hw));
    hw.dart_type     = APPLE_ISP_DART_T8110;
    hw.mbox_offset   = m4m->asc_mbox_offset;
    hw.auto_rtkit_fw = true;
    hw.next_dma_pa   = 0x10050000000ULL; /* > 1 TB */
    mmio = mock_make_mmio(&hw);

    alloc_ops.ctx       = &hw;
    alloc_ops.alloc_dma = mock_alloc_dma;
    alloc_ops.free_dma  = mock_free_dma;

    CHECK(apple_isp_dev_init(&dev, m4m, &mmio, &alloc_ops, ptes, 1024u,
                             0x10010000000ULL, ipc_ring, 0x10020000000ULL,
                             APPLE_ISP_IPC_TOTAL_RING_BYTES) == APPLE_ISP_OK);
    CHECK(!dev.privacy_led_active);

    CHECK(apple_isp_dev_boot(&dev, false) == APPLE_ISP_OK);
    CHECK(dev.stream_state == APPLE_ISP_STREAM_IDLE);
    CHECK(!dev.privacy_led_active);
    CHECK(dev.ipc.chans[APPLE_ISP_CHAN_IO].ring[0].opcode == CISP_CMD_START);

    /* Load setfile */
    CHECK(apple_isp_cmd_set_file_load(&dev, 0x10030000000ULL, 65536u) == APPLE_ISP_OK);
    CHECK(dev.setfile_loaded);
    CHECK(dev.ipc.chans[APPLE_ISP_CHAN_IO].ring[1].opcode == CISP_CMD_CH_SET_FILE_LOAD);

    /* Register 2 frame slots backed by >1 TB PAs */
    {
        uint32_t cap = (fhd_layout.total_bytes + APPLE_ISP_PAGE_SIZE - 1u) & ~(APPLE_ISP_PAGE_SIZE - 1u);
        CHECK(apple_isp_register_frame_slot(&dev, 0u, frame0, 0x10060000000ULL, cap) == APPLE_ISP_OK);
        CHECK(apple_isp_register_frame_slot(&dev, 1u, frame1, 0x10070000000ULL, cap) == APPLE_ISP_OK);
        CHECK(apple_isp_register_frame_slot(&dev, 0u, frame0, 0x10060000000ULL, cap) == APPLE_ISP_ERR_BUSY);
        CHECK(apple_isp_register_frame_slot(&dev, APPLE_ISP_MAX_FRAME_BUFS, frame0,
                                            0x10080000000ULL, cap) == APPLE_ISP_ERR_BOUNDS);
    }

    /* Controls clamping + Center Stage allowed on M4 Max */
    apple_isp_controls_default(&ctrl);
    ctrl.exposure_us         = 999999u; /* Clamp to 33333 */
    ctrl.iso_gain            = 10u;     /* Clamp to 100 */
    ctrl.wb_temp_kelvin      = 12000u;  /* Clamp to 10000 */
    ctrl.wb_tint             = -500;    /* Clamp to -100 */
    ctrl.center_stage_enable = true;
    CHECK(apple_isp_cmd_set_controls(&dev, &ctrl) == APPLE_ISP_OK);
    CHECK(dev.controls.exposure_us == 33333u);
    CHECK(dev.controls.iso_gain == 100u);
    CHECK(dev.controls.wb_temp_kelvin == 10000u);
    CHECK(dev.controls.wb_tint == -100);
    CHECK(dev.controls.center_stage_enable == true);

    /* Verify Center Stage is forced false on non-Center-Stage M2 profile */
    {
        apple_isp_controls_t m2_ctrl = ctrl;
        const apple_isp_soc_profile_t *m2 = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
        CHECK(apple_isp_validate_controls(m2, &m2_ctrl) == APPLE_ISP_OK);
        CHECK(m2_ctrl.center_stage_enable == false);
    }

    /* Start 1920x1080@30 stream -> privacy LED MUST turn ON */
    CHECK(apple_isp_cmd_start_stream(&dev, 1920u, 1080u, 30u) == APPLE_ISP_OK);
    CHECK(dev.stream_state == APPLE_ISP_STREAM_STREAMING);
    CHECK(dev.privacy_led_active == true);

    /* Queue slot 0 & slot 1 into BUF_H2T */
    CHECK(apple_isp_cmd_queue_buffer(&dev, 0u) == APPLE_ISP_OK);
    CHECK(apple_isp_cmd_queue_buffer(&dev, 1u) == APPLE_ISP_OK);
    CHECK(apple_isp_cmd_queue_buffer(&dev, 0u) == APPLE_ISP_ERR_BUSY);
    CHECK(dev.ipc.chans[APPLE_ISP_CHAN_BUF_H2T].ring[0].arg0 == dev.slots[0].iova);
    CHECK(dev.ipc.chans[APPLE_ISP_CHAN_BUF_H2T].ring[0].arg1 == dev.slots[0].iova + fhd_layout.y_plane_bytes);

    /* Wrong direction IPC check */
    {
        apple_isp_chan_entry_t dummy;
        memset(&dummy, 0, sizeof(dummy));
        CHECK(apple_isp_ipc_send(&dev.ipc, APPLE_ISP_CHAN_BUF_T2H, &dummy) == APPLE_ISP_ERR_PROTO);
        CHECK(apple_isp_ipc_recv(&dev.ipc, APPLE_ISP_CHAN_BUF_H2T, &dummy) == APPLE_ISP_ERR_PROTO);
    }

    /* Simulate 80 completed frames in BUF_T2H (tests 64-entry ring wrap-around!) */
    for (uint32_t f = 0u; f < 80u; ++f) {
        uint32_t slot = f & 1u;
        uint32_t ring_idx = f & (APPLE_ISP_CHAN_DEFAULT_ENTRIES - 1u);
        apple_isp_chan_entry_t *t2h = &dev.ipc.chans[APPLE_ISP_CHAN_BUF_T2H].ring[ring_idx];
        memset(t2h, 0, sizeof(*t2h));
        t2h->opcode = CISP_CMD_CH_BUFFER_RETURN;
        t2h->arg0   = dev.slots[slot].iova;
        t2h->arg1   = (uint64_t)(f + 1u) * 33333333ULL;
        t2h->arg2   = (uint64_t)slot;
        t2h->aux2   = fhd_layout.total_bytes;
        t2h->flags  = APPLE_ISP_ENTRY_FLAG_VALID | APPLE_ISP_ENTRY_FLAG_ACK;

        CHECK(apple_isp_cmd_poll_frame(&dev, &done_slot, &meta) == APPLE_ISP_OK);
        CHECK(done_slot == slot);
        CHECK(meta.sequence == (uint64_t)(f + 1u));
        CHECK(meta.timestamp_ns == (uint64_t)(f + 1u) * 33333333ULL);
        CHECK(!dev.slots[slot].inflight);

        /* Re-queue buffer for next frame */
        CHECK(apple_isp_cmd_queue_buffer(&dev, slot) == APPLE_ISP_OK);
    }
    CHECK(dev.frames_completed == 80ULL);

    /* Corrupt firmware slot ID must be safely rejected */
    {
        uint32_t ring_idx = dev.ipc.chans[APPLE_ISP_CHAN_BUF_T2H].cursor;
        apple_isp_chan_entry_t *t2h = &dev.ipc.chans[APPLE_ISP_CHAN_BUF_T2H].ring[ring_idx];
        memset(t2h, 0, sizeof(*t2h));
        t2h->arg2  = 999ULL;
        t2h->flags = APPLE_ISP_ENTRY_FLAG_VALID;
        CHECK(apple_isp_cmd_poll_frame(&dev, &done_slot, &meta) == APPLE_ISP_ERR_PROTO);
        CHECK(dev.frames_dropped == 1ULL);
    }

    /* Stop stream -> privacy LED OFF, inflight reclaimed */
    CHECK(apple_isp_cmd_stop_stream(&dev) == APPLE_ISP_OK);
    CHECK(dev.stream_state == APPLE_ISP_STREAM_IDLE);
    CHECK(!dev.privacy_led_active);
    CHECK(!dev.slots[0].inflight && !dev.slots[1].inflight);

    /* Power down -> POWER_DOWN sent, privacy LED OFF, RTKit sleeping */
    CHECK(apple_isp_cmd_power_down(&dev) == APPLE_ISP_OK);
    CHECK(dev.stream_state == APPLE_ISP_STREAM_POWERED_OFF);
    CHECK(!dev.privacy_led_active);
    CHECK(dev.rtk.state == APPLE_ISP_RTKIT_SLEEPING);

    free(ipc_ring);
    free(frame0);
    free(frame1);
    mock_hw_cleanup(&hw);
    printf("[PASS] test_ipc_and_stream_lifecycle (7 channels, 80-frame wrap, controls, STOP/POWER_DOWN, privacy LED)\n");
}

/* ==========================================================================
 * Test 5: Zero-FPU NV12 -> YUY2 & NV12 -> BGRA32 Pixel Accuracy & Bounds
 * ========================================================================== */

static int abs_diff(uint8_t a, uint8_t b)
{
    return (a > b) ? (int)(a - b) : (int)(b - a);
}

static void test_color_converters_and_bounds(void)
{
    /* 4x2 padded NV12 -> YUY2 test */
    {
        uint8_t y_plane[2 * 6];
        uint8_t uv_plane[1 * 6];
        uint8_t yuy2[2 * 12]; /* dst_stride = 12 (> 4*2 = 8) */
        memset(y_plane, 0xAA, sizeof(y_plane));
        memset(uv_plane, 0xBB, sizeof(uv_plane));
        memset(yuy2, 0x55, sizeof(yuy2));

        /* Row 0 Y: 10, 20, 30, 40; Row 1 Y: 50, 60, 70, 80 */
        y_plane[0] = 10u; y_plane[1] = 20u; y_plane[2] = 30u; y_plane[3] = 40u;
        y_plane[6] = 50u; y_plane[7] = 60u; y_plane[8] = 70u; y_plane[9] = 80u;
        /* UV row 0: (U0=100,V0=200), (U1=110,V1=210) */
        uv_plane[0] = 100u; uv_plane[1] = 200u; uv_plane[2] = 110u; uv_plane[3] = 210u;

        CHECK(apple_isp_nv12_to_yuy2(y_plane, uv_plane, 6u, 6u, 4u, 2u,
                                     yuy2, 12u, sizeof(yuy2)) == APPLE_ISP_OK);
        /* Row 0: [10,100,20,200, 30,110,40,210] */
        CHECK(yuy2[0] == 10u && yuy2[1] == 100u && yuy2[2] == 20u && yuy2[3] == 200u);
        CHECK(yuy2[4] == 30u && yuy2[5] == 110u && yuy2[6] == 40u && yuy2[7] == 210u);
        /* Row 1 shares UV row 0: [50,100,60,200, 70,110,80,210] */
        CHECK(yuy2[12] == 50u && yuy2[13] == 100u && yuy2[14] == 60u && yuy2[15] == 200u);
        CHECK(yuy2[16] == 70u && yuy2[17] == 110u && yuy2[18] == 80u && yuy2[19] == 210u);
        /* Padding bytes untouched */
        CHECK(yuy2[8] == 0x55u && yuy2[20] == 0x55u);
    }

    /* BT.601 NV12 -> BGRA32 primary color accuracy checks */
    {
        typedef struct color_vec {
            uint8_t y, u, v;
            uint8_t exp_r, exp_g, exp_b;
        } color_vec_t;

        const color_vec_t vecs[] = {
            { 16u,  128u, 128u,   0u,   0u,   0u }, /* Pure Black */
            { 235u, 128u, 128u, 255u, 255u, 255u }, /* Pure White */
            { 81u,  90u,  240u, 255u,   0u,   0u }, /* Pure Red */
            { 145u, 54u,  34u,    0u, 255u,   0u }, /* Pure Green */
            { 41u,  240u, 110u,   0u,   0u, 255u }, /* Pure Blue */
            { 126u, 128u, 128u, 128u, 128u, 128u }  /* Mid Gray */
        };

        for (size_t i = 0u; i < sizeof(vecs) / sizeof(vecs[0]); ++i) {
            uint8_t y[4]  = { vecs[i].y, vecs[i].y, vecs[i].y, vecs[i].y };
            uint8_t uv[2] = { vecs[i].u, vecs[i].v };
            uint8_t bgra[16];

            CHECK(apple_isp_nv12_to_bgra32(y, uv, 2u, 2u, 2u, 2u,
                                           bgra, 8u, sizeof(bgra)) == APPLE_ISP_OK);
            for (size_t px = 0u; px < 4u; ++px) {
                uint8_t b = bgra[px * 4u + 0u];
                uint8_t g = bgra[px * 4u + 1u];
                uint8_t r = bgra[px * 4u + 2u];
                uint8_t a = bgra[px * 4u + 3u];
                CHECK(a == 0xFFu);
                CHECK(abs_diff(r, vecs[i].exp_r) <= 3);
                CHECK(abs_diff(g, vecs[i].exp_g) <= 3);
                CHECK(abs_diff(b, vecs[i].exp_b) <= 3);
            }
        }
    }

    /* Full 1920x1080 NV12 -> YUY2 & NV12 -> BGRA32 stress test under ASan/UBSan */
    {
        apple_isp_frame_layout_t nv12_l, yuy2_l, bgra_l;
        uint8_t *nv12, *yuy2, *bgra;

        CHECK(apple_isp_calc_frame_layout(APPLE_ISP_FMT_NV12, 1920u, 1080u, &nv12_l) == APPLE_ISP_OK);
        CHECK(apple_isp_calc_frame_layout(APPLE_ISP_FMT_YUY2, 1920u, 1080u, &yuy2_l) == APPLE_ISP_OK);
        CHECK(apple_isp_calc_frame_layout(APPLE_ISP_FMT_BGRA32, 1920u, 1080u, &bgra_l) == APPLE_ISP_OK);

        nv12 = (uint8_t *)malloc(nv12_l.total_bytes);
        yuy2 = (uint8_t *)malloc(yuy2_l.total_bytes);
        bgra = (uint8_t *)malloc(bgra_l.total_bytes);
        CHECK(nv12 != NULL && yuy2 != NULL && bgra != NULL);

        memset(nv12, 126, nv12_l.y_plane_bytes);
        memset(nv12 + nv12_l.y_plane_bytes, 128, nv12_l.uv_plane_bytes);

        CHECK(apple_isp_nv12_to_yuy2(nv12, nv12 + nv12_l.y_plane_bytes,
                                     nv12_l.y_stride, nv12_l.uv_stride,
                                     1920u, 1080u,
                                     yuy2, yuy2_l.y_stride, yuy2_l.total_bytes) == APPLE_ISP_OK);
        CHECK(apple_isp_nv12_to_bgra32(nv12, nv12 + nv12_l.y_plane_bytes,
                                       nv12_l.y_stride, nv12_l.uv_stride,
                                       1920u, 1080u,
                                       bgra, bgra_l.y_stride, bgra_l.total_bytes) == APPLE_ISP_OK);
        CHECK(bgra[bgra_l.total_bytes - 1u] == 0xFFu);

        free(nv12);
        free(yuy2);
        free(bgra);
    }

    /* Bounds & error rejection tests */
    {
        uint8_t y[4] = { 16u, 16u, 16u, 16u };
        uint8_t uv[2] = { 128u, 128u };
        uint8_t out[16];

        CHECK(apple_isp_nv12_to_yuy2(NULL, uv, 2u, 2u, 2u, 2u, out, 4u, sizeof(out)) == APPLE_ISP_ERR_ARG);
        CHECK(apple_isp_nv12_to_yuy2(y, uv, 2u, 2u, 3u, 2u, out, 6u, sizeof(out)) == APPLE_ISP_ERR_ARG);
        CHECK(apple_isp_nv12_to_yuy2(y, uv, 1u, 2u, 2u, 2u, out, 4u, sizeof(out)) == APPLE_ISP_ERR_BOUNDS);
        CHECK(apple_isp_nv12_to_yuy2(y, uv, 2u, 2u, 2u, 2u, out, 4u, 7u) == APPLE_ISP_ERR_BOUNDS);
        CHECK(apple_isp_nv12_to_bgra32(y, uv, 2u, 2u, 2u, 2u, out, 4u, sizeof(out)) == APPLE_ISP_ERR_BOUNDS);
        CHECK(apple_isp_nv12_to_bgra32(y, uv, 2u, 2u, 2u, 2u, out, 8u, 15u) == APPLE_ISP_ERR_BOUNDS);
    }

    printf("[PASS] test_color_converters_and_bounds (NV12->YUY2, NV12->BGRA32 BT.601, 1080p full-frame, bounds)\n");
}

/* ==========================================================================
 * Test 6: ISP Firmware & Per-Sensor Calibration Loader (IM4P/Mach-O/Raw/TLV)
 * ========================================================================== */

static void wr_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static void wr_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static size_t build_test_setfile(uint8_t *out,
                                 size_t out_cap,
                                 uint32_t soc_id,
                                 uint32_t width,
                                 uint32_t height,
                                 const char *board_id,
                                 bool include_unknown_tlv)
{
    uint8_t *tlv = out + sizeof(apple_isp_setfile_hdr_t);
    size_t pos = 0u;
    uint32_t tlv_count = 0u;
    uint32_t crc;
    uint8_t sha[APPLE_ISP_SHA256_BYTES];

    CHECK(out_cap >= 512u);
    memset(out, 0, out_cap);

    /* TLV 1: SNSR (32 bytes) */
    wr_u32_le(tlv + pos + 0u, APPLE_ISP_TLV_SENSOR_INFO);
    wr_u32_le(tlv + pos + 4u, 32u);
    pos += 8u;
    wr_u32_le(tlv + pos + 0u, width);
    wr_u32_le(tlv + pos + 4u, height);
    wr_u32_le(tlv + pos + 8u, 30u);
    wr_u32_le(tlv + pos + 12u, 10u);
    wr_u32_le(tlv + pos + 16u, 1u); /* GRBG */
    memcpy(tlv + pos + 20u, board_id, strlen(board_id));
    pos += 32u;
    tlv_count++;

    /* TLV 2: LSC0 (24 bytes) */
    wr_u32_le(tlv + pos + 0u, APPLE_ISP_TLV_LENS_SHADING);
    wr_u32_le(tlv + pos + 4u, 24u);
    pos += 8u;
    wr_u16_le(tlv + pos + 0u, 17u);
    wr_u16_le(tlv + pos + 2u, 13u);
    wr_u16_le(tlv + pos + 4u, 128u);
    wr_u16_le(tlv + pos + 6u, 128u);
    wr_u16_le(tlv + pos + 8u, 310u);
    wr_u16_le(tlv + pos + 10u, 315u);
    wr_u16_le(tlv + pos + 12u, 308u);
    wr_u16_le(tlv + pos + 14u, 320u);
    wr_u16_le(tlv + pos + 16u, 256u);
    wr_u16_le(tlv + pos + 18u, 12u);
    wr_u16_le(tlv + pos + 20u, 4u);
    wr_u16_le(tlv + pos + 22u, 1u);
    pos += 24u;
    tlv_count++;

    /* TLV 3: AWB0 (32 bytes) */
    wr_u32_le(tlv + pos + 0u, APPLE_ISP_TLV_AWB_CAL);
    wr_u32_le(tlv + pos + 4u, 32u);
    pos += 8u;
    wr_u16_le(tlv + pos + 0u, 6144u); /* 1.5x R */
    wr_u16_le(tlv + pos + 2u, 4096u); /* 1.0x Gr */
    wr_u16_le(tlv + pos + 4u, 4096u); /* 1.0x Gb */
    wr_u16_le(tlv + pos + 6u, 5734u); /* 1.4x B */
    wr_u32_le(tlv + pos + 8u, 5200u);
    wr_u16_le(tlv + pos + 12u, 1120u);
    wr_u16_le(tlv + pos + 20u, 1024u);
    wr_u16_le(tlv + pos + 28u, 1080u);
    pos += 32u;
    tlv_count++;

    /* TLV 4: BLK0 (20 bytes) */
    wr_u32_le(tlv + pos + 0u, APPLE_ISP_TLV_BLACK_LEVEL);
    wr_u32_le(tlv + pos + 4u, 20u);
    pos += 8u;
    wr_u32_le(tlv + pos + 0u, 64u);
    wr_u32_le(tlv + pos + 4u, 65u);
    wr_u32_le(tlv + pos + 8u, 65u);
    wr_u32_le(tlv + pos + 12u, 63u);
    wr_u32_le(tlv + pos + 16u, 1023u);
    pos += 20u;
    tlv_count++;

    if (include_unknown_tlv) {
        wr_u32_le(tlv + pos + 0u, 0x58595A30u); /* "0ZYX" unknown vendor tag */
        wr_u32_le(tlv + pos + 4u, 8u);
        pos += 8u;
        wr_u32_le(tlv + pos + 0u, 0x11223344u);
        wr_u32_le(tlv + pos + 4u, 0x55667788u);
        pos += 8u;
        tlv_count++;
    }

    crc = apple_isp_crc32(tlv, pos);
    apple_isp_sha256(tlv, pos, sha);

    wr_u32_le(out + 0u, APPLE_ISP_SETFILE_MAGIC);
    wr_u32_le(out + 4u, APPLE_ISP_SETFILE_VERSION);
    wr_u32_le(out + 8u, soc_id);
    wr_u32_le(out + 12u, (uint32_t)sizeof(apple_isp_setfile_hdr_t));
    wr_u32_le(out + 16u, (uint32_t)pos);
    wr_u32_le(out + 20u, tlv_count);
    wr_u32_le(out + 24u, APPLE_ISP_SETFILE_FLAG_CRC32 | APPLE_ISP_SETFILE_FLAG_SHA256);
    wr_u32_le(out + 28u, crc);
    memcpy(out + 32u, sha, APPLE_ISP_SHA256_BYTES);

    return sizeof(apple_isp_setfile_hdr_t) + pos;
}

static void test_isp_firmware_and_calibration(void)
{
    const apple_isp_soc_profile_t *m2  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    const apple_isp_soc_profile_t *m4m = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6041);
    apple_isp_fw_info_t fw_info;
    apple_isp_fw_diag_t diag;

    /* 1. Verify IEEE 802.3 CRC32 & FIPS 180-4 SHA-256 standard test vectors */
    {
        static const uint8_t crc_vec[] = "123456789";
        static const uint8_t sha_abc[] = "abc";
        static const uint8_t exp_sha_empty[32] = {
            0xE3u, 0xB0u, 0xC4u, 0x42u, 0x98u, 0xFCu, 0x1Cu, 0x14u,
            0x9Au, 0xFBu, 0xF4u, 0xC8u, 0x99u, 0x6Fu, 0xB9u, 0x24u,
            0x27u, 0xAEu, 0x41u, 0xE4u, 0x64u, 0x9Bu, 0x93u, 0x4Cu,
            0xA4u, 0x95u, 0x99u, 0x1Bu, 0x78u, 0x52u, 0xB8u, 0x55u
        };
        static const uint8_t exp_sha_abc[32] = {
            0xBAu, 0x78u, 0x16u, 0xBFu, 0x8Fu, 0x01u, 0xCFu, 0xEAu,
            0x41u, 0x41u, 0x40u, 0xDEu, 0x5Du, 0xAEu, 0x22u, 0x23u,
            0xB0u, 0x03u, 0x61u, 0xA3u, 0x96u, 0x17u, 0x7Au, 0x9Cu,
            0xB4u, 0x10u, 0xFFu, 0x61u, 0xF2u, 0x00u, 0x15u, 0xADu
        };
        uint8_t digest[32];

        CHECK(apple_isp_crc32(crc_vec, 9u) == 0xCBF43926u);
        apple_isp_sha256((const uint8_t *)"", 0u, digest);
        CHECK(memcmp(digest, exp_sha_empty, 32u) == 0);
        apple_isp_sha256(sha_abc, 3u, digest);
        CHECK(memcmp(digest, exp_sha_abc, 32u) == 0);
    }

    /* 2. Filename helpers */
    CHECK(strcmp(apple_isp_fw_filename(), "isp-fw.bin") == 0);
    CHECK(strcmp(apple_isp_setfile_filename(APPLE_ISP_SOC_T8112), "isp-setfile-j413.bin") == 0);
    CHECK(strcmp(apple_isp_setfile_filename(APPLE_ISP_SOC_T6041), "isp-setfile-j616.bin") == 0);

    /* 3. Valid Apple IM4P DER firmware container */
    {
        static const uint8_t im4p_blob[] = {
            0x30u, 0x2Cu,                               /* SEQUENCE len=44 */
            0x16u, 0x04u, 'I', 'M', '4', 'P',           /* IA5String "IM4P" */
            0x16u, 0x04u, 'i', 's', 'p', 'f',           /* IA5String "ispf" */
            0x16u, 0x0Cu, 'A', 'p', 'p', 'l', 'e', 'I', 'S', 'P', '-', 'H', '1', '4',
            0x04u, 0x10u,                               /* OCTET STRING len=16 */
            0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u,
            0x90u, 0xA0u, 0xB0u, 0xC0u, 0xD0u, 0xE0u, 0xF0u, 0x01u
        };
        CHECK(apple_isp_fw_parse_firmware(im4p_blob, sizeof(im4p_blob),
                                          APPLE_ISP_SOC_T8112, &fw_info) == APPLE_ISP_OK);
        CHECK(fw_info.format == APPLE_ISP_FW_FMT_IM4P);
        CHECK(strcmp(fw_info.im4p_type, "ispf") == 0);
        CHECK(strcmp(fw_info.im4p_desc, "AppleISP-H14") == 0);
        CHECK(fw_info.payload_size == 16u);
        CHECK(fw_info.payload_offset == sizeof(im4p_blob) - 16u);
    }

    /* 4. Valid 64-bit ARM64 Mach-O ISP firmware */
    {
        uint8_t macho[128];
        memset(macho, 0, sizeof(macho));
        wr_u32_le(macho + 0u, APPLE_ISP_MACHO64_MAGIC);
        wr_u32_le(macho + 4u, APPLE_ISP_MACHO_CPU_ARM64);
        wr_u32_le(macho + 16u, 1u);  /* ncmds = 1 */
        wr_u32_le(macho + 20u, 32u); /* sizeofcmds = 32 */
        wr_u32_le(macho + 32u, 0x19u); /* LC_SEGMENT_64 */
        wr_u32_le(macho + 36u, 32u);   /* cmdsize = 32 */
        CHECK(apple_isp_fw_parse_firmware(macho, sizeof(macho),
                                          APPLE_ISP_SOC_T6041, &fw_info) == APPLE_ISP_OK);
        CHECK(fw_info.format == APPLE_ISP_FW_FMT_MACHO64);
        CHECK(fw_info.payload_size == sizeof(macho));

        /* Truncated Mach-O load command rejected */
        wr_u32_le(macho + 36u, 200u);
        CHECK(apple_isp_fw_parse_firmware(macho, sizeof(macho),
                                          APPLE_ISP_SOC_T6041, &fw_info) == APPLE_ISP_ERR_BOUNDS);
    }

    /* 5. Raw AISF firmware + CISP TLV setfile (M2 j413 & M4 Max j616) + Graceful fallback */
    {
        uint8_t raw_fw[64 + 64];
        uint8_t cal_j413[512];
        uint8_t cal_j616[512];
        size_t cal_j413_len;
        size_t cal_j616_len;
        uint8_t sha[APPLE_ISP_SHA256_BYTES];

        memset(raw_fw, 0, sizeof(raw_fw));
        for (size_t i = 0u; i < 64u; ++i) {
            raw_fw[64u + i] = (uint8_t)(i ^ 0x5Au);
        }
        apple_isp_sha256(raw_fw + 64u, 64u, sha);
        wr_u32_le(raw_fw + 0u, APPLE_ISP_RAW_FW_MAGIC);
        wr_u32_le(raw_fw + 4u, APPLE_ISP_RAW_FW_VERSION);
        wr_u32_le(raw_fw + 8u, 0u); /* universal */
        wr_u32_le(raw_fw + 12u, (uint32_t)APPLE_ISP_GEN_H14);
        wr_u32_le(raw_fw + 16u, (uint32_t)sizeof(apple_isp_raw_fw_hdr_t));
        wr_u32_le(raw_fw + 20u, 64u);
        wr_u32_le(raw_fw + 24u, APPLE_ISP_RAW_FW_FLAG_CRC32 | APPLE_ISP_RAW_FW_FLAG_SHA256);
        wr_u32_le(raw_fw + 28u, apple_isp_crc32(raw_fw + 64u, 64u));
        memcpy(raw_fw + 32u, sha, APPLE_ISP_SHA256_BYTES);

        cal_j413_len = build_test_setfile(cal_j413, sizeof(cal_j413),
                                          APPLE_ISP_SOC_T8112, 1920u, 1080u, "j413", true);
        cal_j616_len = build_test_setfile(cal_j616, sizeof(cal_j616),
                                          APPLE_ISP_SOC_T6041, 4032u, 3024u, "j616", false);

        /* Case A: Missing both blobs -> graceful APPLE_ISP_FW_MISSING + safe fallback cal */
        CHECK(apple_isp_fw_evaluate(m2, NULL, 0u, NULL, 0u, &diag) == APPLE_ISP_FW_MISSING);
        CHECK(diag.state == APPLE_ISP_FW_MISSING && !diag.fw_present && !diag.cal_present);
        CHECK(diag.cal.awb.gain_r_q12 == 4096u && diag.cal.native_width == 1920u);
        CHECK(strcmp(apple_isp_fw_state_name(diag.state), "FW_MISSING") == 0);

        /* Case B: Valid firmware + missing setfile -> graceful APPLE_ISP_FW_LOADED_NO_CAL */
        CHECK(apple_isp_fw_evaluate(m2, raw_fw, sizeof(raw_fw), NULL, 0u, &diag)
              == APPLE_ISP_FW_LOADED_NO_CAL);
        CHECK(diag.fw_valid && !diag.cal_valid);
        CHECK(diag.fw_info.format == APPLE_ISP_FW_FMT_RAW);
        CHECK(strcmp(apple_isp_fw_state_name(diag.state), "FW_LOADED_NO_CAL") == 0);

        /* Case C: Valid firmware + valid j413 setfile -> APPLE_ISP_FW_READY */
        CHECK(apple_isp_fw_evaluate(m2, raw_fw, sizeof(raw_fw), cal_j413, cal_j413_len, &diag)
              == APPLE_ISP_FW_READY);
        CHECK(diag.fw_valid && diag.cal_valid);
        CHECK(diag.cal.native_width == 1920u && diag.cal.native_height == 1080u);
        CHECK(strcmp(diag.cal.board_id, "j413") == 0);
        CHECK(diag.cal.tlv_count == 5u && diag.cal.unknown_tlv_count == 1u);
        CHECK(diag.cal.lens_shading.present && diag.cal.lens_shading.grid_width == 17u);
        CHECK(diag.cal.awb.present && diag.cal.awb.gain_r_q12 == 6144u);
        CHECK(diag.cal.black_level.present && diag.cal.black_level.offset_r == 64u);

        /* Case D: Valid M4 Max j616 setfile -> APPLE_ISP_FW_READY (12MP native sensor) */
        CHECK(apple_isp_fw_evaluate(m4m, raw_fw, sizeof(raw_fw), cal_j616, cal_j616_len, &diag)
              == APPLE_ISP_FW_READY);
        CHECK(diag.cal.native_width == 4032u && diag.cal.native_height == 3024u);
        CHECK(strcmp(diag.cal.board_id, "j616") == 0);

        /* Case E: Wrong SoC setfile (j413 on M4 Max) -> graceful APPLE_ISP_FW_LOADED_NO_CAL */
        CHECK(apple_isp_fw_evaluate(m4m, raw_fw, sizeof(raw_fw), cal_j413, cal_j413_len, &diag)
              == APPLE_ISP_FW_LOADED_NO_CAL);
        CHECK(diag.cal_status == APPLE_ISP_ERR_UNSUPPORTED);

        /* Case F: Corrupted setfile byte (CRC/SHA mismatch) -> graceful LOADED_NO_CAL */
        cal_j413[sizeof(apple_isp_setfile_hdr_t) + 12u] ^= 0xFFu;
        CHECK(apple_isp_fw_evaluate(m2, raw_fw, sizeof(raw_fw), cal_j413, cal_j413_len, &diag)
              == APPLE_ISP_FW_LOADED_NO_CAL);
        CHECK(diag.cal_status == APPLE_ISP_ERR_PROTO);

        /* Case G: Corrupted firmware byte -> graceful APPLE_ISP_FW_INVALID */
        raw_fw[80u] ^= 0x01u;
        CHECK(apple_isp_fw_evaluate(m4m, raw_fw, sizeof(raw_fw), cal_j616, cal_j616_len, &diag)
              == APPLE_ISP_FW_INVALID);
        CHECK(!diag.fw_valid && diag.fw_status == APPLE_ISP_ERR_PROTO);
    }

    printf("[PASS] test_isp_firmware_and_calibration (CRC32/SHA-256, IM4P/Mach-O/Raw, j413/j616 TLV, fallback)\n");
}

/* ==========================================================================
 * Test 7: 4-Slot Circular Frame Capture Queue, Wrap-Around & Drop Counters
 * ========================================================================== */

static void test_circular_frame_queue(void)
{
    apple_isp_frame_queue_t q;
    apple_isp_frame_meta_t meta;
    apple_isp_queued_frame_t out;
    bool dropped = false;
    uint64_t prev_pts = 0ULL;

    apple_isp_frame_queue_init(&q, 30u);
    CHECK(apple_isp_frame_queue_count(&q) == 0u);
    CHECK(apple_isp_frame_queue_pop(&q, &out) == APPLE_ISP_EMPTY);

    /* Push 4 frames (fills 4-slot queue cleanly with 0 drops) */
    for (uint32_t i = 0u; i < APPLE_ISP_CAPTURE_QUEUE_SLOTS; ++i) {
        memset(&meta, 0, sizeof(meta));
        meta.sequence     = (uint64_t)(i + 1u);
        meta.timestamp_ns = (uint64_t)(i + 1u) * 33333300ULL;
        meta.width        = 1280u;
        meta.height       = 720u;
        meta.format       = APPLE_ISP_FMT_NV12;
        CHECK(apple_isp_frame_queue_push(&q, i, &meta, &dropped) == APPLE_ISP_OK);
        CHECK(!dropped);
    }
    CHECK(apple_isp_frame_queue_count(&q) == 4u);
    CHECK(q.overrun_drops == 0ULL && q.total_dropped == 0ULL);

    /* Push 6 more frames without popping -> oldest 6 evicted cleanly */
    for (uint32_t i = 4u; i < 10u; ++i) {
        memset(&meta, 0, sizeof(meta));
        meta.sequence     = (uint64_t)(i + 1u);
        meta.timestamp_ns = 0ULL; /* Force monotonic 100ns PTS fallback */
        CHECK(apple_isp_frame_queue_push(&q, i & 3u, &meta, &dropped) == APPLE_ISP_OK);
        CHECK(dropped);
    }
    CHECK(apple_isp_frame_queue_count(&q) == 4u);
    CHECK(q.total_pushed == 10ULL);
    CHECK(q.overrun_drops == 6ULL);
    CHECK(q.total_dropped == 6ULL);

    /* Pop remaining 4 frames -> must be sequences 7, 8, 9, 10 with strictly increasing 100ns PTS */
    for (uint32_t expected_seq = 7u; expected_seq <= 10u; ++expected_seq) {
        CHECK(apple_isp_frame_queue_pop(&q, &out) == APPLE_ISP_OK);
        CHECK(out.valid && out.sequence == (uint64_t)expected_seq);
        CHECK(out.pts_100ns > prev_pts);
        CHECK(out.meta.timestamp_100ns == out.pts_100ns);
        prev_pts = out.pts_100ns;
    }
    CHECK(apple_isp_frame_queue_count(&q) == 0u);
    CHECK(apple_isp_frame_queue_pop(&q, &out) == APPLE_ISP_EMPTY);

    /* Error drop accounting */
    apple_isp_frame_queue_record_error_drop(&q);
    CHECK(q.error_drops == 1ULL && q.total_dropped == 7ULL);

    /* Verify uint32_t producer/consumer index wrap-around across UINT32_MAX -> 0 */
    apple_isp_frame_queue_reset(&q, 30u);
    q.prod_idx = 0xFFFFFFFEu;
    q.cons_idx = 0xFFFFFFFEu;
    for (uint32_t i = 0u; i < 20u; ++i) {
        memset(&meta, 0, sizeof(meta));
        meta.sequence     = (uint64_t)(100u + i);
        meta.timestamp_ns = (uint64_t)(100u + i) * 33333300ULL;
        CHECK(apple_isp_frame_queue_push(&q, i & 3u, &meta, &dropped) == APPLE_ISP_OK);
        CHECK(!dropped);
        CHECK(apple_isp_frame_queue_count(&q) == 1u);
        CHECK(apple_isp_frame_queue_pop(&q, &out) == APPLE_ISP_OK);
        CHECK(out.sequence == (uint64_t)(100u + i));
        CHECK(out.pts_100ns > prev_pts);
        prev_pts = out.pts_100ns;
    }
    CHECK(q.prod_idx == 18u && q.cons_idx == 18u);

    printf("[PASS] test_circular_frame_queue (4-slot zero-tear FIFO, overrun eviction, uint32 wrap, 100ns PTS)\n");
}

/* ==========================================================================
 * Test 8: Multi-Format 3-Mode Windows Camera Negotiation (1080p/720p NV12/YUY2)
 * ========================================================================== */

static void test_video_mode_negotiation(void)
{
    const apple_isp_soc_profile_t *m1  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8103);
    const apple_isp_soc_profile_t *m2  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    const apple_isp_soc_profile_t *m4m = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6041);
    apple_isp_video_mode_t modes[APPLE_ISP_MAX_VIDEO_MODES];
    apple_isp_video_mode_t sel;
    size_t count;

    /* M2 & M4 Max expose all 3 standard Windows camera modes */
    count = apple_isp_enum_video_modes(m2, modes, APPLE_ISP_MAX_VIDEO_MODES);
    CHECK(count == 3u);
    CHECK(modes[0].width == 1920u && modes[0].height == 1080u && modes[0].fps == 30u &&
          modes[0].format == APPLE_ISP_FMT_NV12 && modes[0].fourcc == APPLE_ISP_FOURCC_NV12 &&
          !modes[0].requires_sw_convert && modes[0].avg_time_per_frame_100ns == 333333ULL);
    CHECK(modes[1].width == 1280u && modes[1].height == 720u && modes[1].fps == 30u &&
          modes[1].format == APPLE_ISP_FMT_NV12 && !modes[1].requires_sw_convert);
    CHECK(modes[2].width == 1280u && modes[2].height == 720u && modes[2].fps == 30u &&
          modes[2].format == APPLE_ISP_FMT_YUY2 && modes[2].fourcc == APPLE_ISP_FOURCC_YUY2 &&
          modes[2].requires_sw_convert && modes[2].stride_bytes == 2560u &&
          modes[2].frame_bytes == 1280u * 720u * 2u);

    CHECK(apple_isp_enum_video_modes(m4m, modes, APPLE_ISP_MAX_VIDEO_MODES) == 3u);

    /* M1 (720p max sensor) exposes 2 modes (720p NV12 + 720p YUY2) and rejects 1080p */
    count = apple_isp_enum_video_modes(m1, modes, APPLE_ISP_MAX_VIDEO_MODES);
    CHECK(count == 2u);
    CHECK(modes[0].width == 1280u && modes[0].format == APPLE_ISP_FMT_NV12);
    CHECK(modes[1].width == 1280u && modes[1].format == APPLE_ISP_FMT_YUY2);
    CHECK(apple_isp_negotiate_video_mode(m1, 1920u, 1080u, 30u, APPLE_ISP_FMT_NV12, &sel)
          == APPLE_ISP_ERR_UNSUPPORTED);

    /* Explicit negotiation for all 3 modes on M2 */
    CHECK(apple_isp_negotiate_video_mode(m2, 1920u, 1080u, 30u, APPLE_ISP_FMT_NV12, &sel) == APPLE_ISP_OK);
    CHECK(sel.mode_index == 0u && sel.frame_bytes == 1920u * 1080u * 3u / 2u);
    CHECK(apple_isp_negotiate_video_mode(m2, 1280u, 720u, 30u, APPLE_ISP_FMT_NV12, &sel) == APPLE_ISP_OK);
    CHECK(sel.mode_index == 1u && sel.frame_bytes == 1280u * 720u * 3u / 2u);
    CHECK(apple_isp_negotiate_video_mode(m2, 1280u, 720u, 30u, APPLE_ISP_FMT_YUY2, &sel) == APPLE_ISP_OK);
    CHECK(sel.mode_index == 2u && sel.requires_sw_convert);

    /* Unsupported mode rejected (e.g., 1080p YUY2 or 60fps) */
    CHECK(apple_isp_negotiate_video_mode(m2, 1920u, 1080u, 30u, APPLE_ISP_FMT_YUY2, &sel)
          == APPLE_ISP_ERR_UNSUPPORTED);
    CHECK(apple_isp_negotiate_video_mode(m2, 1280u, 720u, 60u, APPLE_ISP_FMT_NV12, &sel)
          == APPLE_ISP_ERR_UNSUPPORTED);

    /* End-to-end device format negotiation -> start stream (0,0,0) -> queue -> NV12->YUY2 */
    {
        mock_isp_hw_t hw;
        apple_isp_mmio_ops_t mmio;
        apple_isp_rtkit_alloc_ops_t alloc_ops;
        apple_isp_dev_t dev;
        uint64_t ptes[1024];
        uint8_t *ipc_ring = (uint8_t *)calloc(1u, APPLE_ISP_IPC_TOTAL_RING_BYTES);
        uint8_t *nv12_buf = (uint8_t *)calloc(1u, 1280u * 720u * 3u / 2u + APPLE_ISP_PAGE_SIZE);
        uint8_t *yuy2_out = (uint8_t *)calloc(1u, 1280u * 720u * 2u);
        apple_isp_queued_frame_t qf;
        apple_isp_frame_meta_t meta;
        uint32_t done_slot = 0u;

        CHECK(ipc_ring != NULL && nv12_buf != NULL && yuy2_out != NULL);
        memset(&hw, 0, sizeof(hw));
        hw.dart_type     = APPLE_ISP_DART_T8110;
        hw.mbox_offset   = m2->asc_mbox_offset;
        hw.auto_rtkit_fw = true;
        hw.next_dma_pa   = 0x00840000000ULL;
        mmio = mock_make_mmio(&hw);
        alloc_ops.ctx       = &hw;
        alloc_ops.alloc_dma = mock_alloc_dma;
        alloc_ops.free_dma  = mock_free_dma;

        CHECK(apple_isp_dev_init(&dev, m2, &mmio, &alloc_ops, ptes, 1024u,
                                 0x00810000000ULL, ipc_ring, 0x00820000000ULL,
                                 APPLE_ISP_IPC_TOTAL_RING_BYTES) == APPLE_ISP_OK);
        CHECK(apple_isp_dev_boot(&dev, false) == APPLE_ISP_OK);

        /* Select 720p@30 YUY2 mode */
        CHECK(apple_isp_dev_set_format(&dev, 1280u, 720u, 30u, APPLE_ISP_FMT_YUY2, &sel) == APPLE_ISP_OK);
        CHECK(sel.format == APPLE_ISP_FMT_YUY2 && sel.requires_sw_convert);

        /* Register frame slot & start stream using negotiated format (0,0,0) */
        {
            uint32_t cap = ((1280u * 720u * 3u / 2u) + APPLE_ISP_PAGE_SIZE - 1u) & ~(APPLE_ISP_PAGE_SIZE - 1u);
            CHECK(apple_isp_register_frame_slot(&dev, 0u, nv12_buf, 0x00860000000ULL, cap) == APPLE_ISP_OK);
        }
        CHECK(apple_isp_cmd_start_stream(&dev, 0u, 0u, 0u) == APPLE_ISP_OK);
        CHECK(dev.active_width == 1280u && dev.active_height == 720u && dev.active_fps == 30u);

        /* Cannot change format while streaming */
        CHECK(apple_isp_dev_set_format(&dev, 1920u, 1080u, 30u, APPLE_ISP_FMT_NV12, &sel) == APPLE_ISP_ERR_BUSY);

        /* Fill NV12 pattern and simulate completed ISP frame -> dequeue -> convert to YUY2 */
        memset(nv12_buf, 120, 1280u * 720u);
        memset(nv12_buf + (1280u * 720u), 128, 1280u * 360u);
        CHECK(apple_isp_cmd_queue_buffer(&dev, 0u) == APPLE_ISP_OK);
        {
            apple_isp_chan_entry_t *t2h = &dev.ipc.chans[APPLE_ISP_CHAN_BUF_T2H].ring[0];
            memset(t2h, 0, sizeof(*t2h));
            t2h->opcode = CISP_CMD_CH_BUFFER_RETURN;
            t2h->arg0   = dev.slots[0].iova;
            t2h->arg1   = 33333300ULL;
            t2h->arg2   = 0ULL;
            t2h->aux2   = 1280u * 720u * 3u / 2u;
            t2h->flags  = APPLE_ISP_ENTRY_FLAG_VALID | APPLE_ISP_ENTRY_FLAG_ACK;
        }
        CHECK(apple_isp_cmd_poll_frame(&dev, &done_slot, &meta) == APPLE_ISP_OK);
        CHECK(apple_isp_dequeue_frame(&dev, &qf) == APPLE_ISP_OK);
        CHECK(qf.slot_id == 0u && qf.pts_100ns == 333333ULL);
        CHECK(apple_isp_nv12_to_yuy2(nv12_buf, nv12_buf + (1280u * 720u),
                                     qf.meta.y_stride, qf.meta.uv_stride,
                                     qf.meta.width, qf.meta.height,
                                     yuy2_out, sel.stride_bytes, sel.frame_bytes) == APPLE_ISP_OK);
        CHECK(yuy2_out[0] == 120u && yuy2_out[1] == 128u && yuy2_out[2] == 120u && yuy2_out[3] == 128u);

        CHECK(apple_isp_cmd_stop_stream(&dev) == APPLE_ISP_OK);
        CHECK(apple_isp_dev_set_format(&dev, 1920u, 1080u, 30u, APPLE_ISP_FMT_NV12, &sel) == APPLE_ISP_OK);

        free(ipc_ring);
        free(nv12_buf);
        free(yuy2_out);
        mock_hw_cleanup(&hw);
    }

    printf("[PASS] test_video_mode_negotiation (1080p NV12, 720p NV12, 720p YUY2 + M1 720p gating)\n");
}

/* ==========================================================================
 * Test 9: Ring-0 Firmware/TLV Parser Security Fuzzing & RTKit/PTS Safety
 * ========================================================================== */

static uint32_t fuzz_xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void test_parser_security_fuzz_and_rtkit_safety(void)
{
    const apple_isp_soc_profile_t *m2 = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    apple_isp_fw_info_t info;
    apple_isp_sensor_cal_t cal;
    apple_isp_fw_diag_t diag;

    /* 1. 0..16 byte malformed/truncated blobs across all container magic prefixes */
    {
        static const uint8_t seeds[][16] = {
            { 0x30u, 0x80u, 0x16u, 0x04u, 'I', 'M', '4', 'P', 0, 0, 0, 0, 0, 0, 0, 0 },
            { 0x30u, 0x81u, 0xFFu, 0x16u, 0x04u, 'I', 'M', '4', 'P', 0, 0, 0, 0, 0, 0, 0 },
            { 0x30u, 0x84u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
            { 0x30u, 0x85u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
            { 0xCFu, 0xFAu, 0xEDu, 0xFEu, 0x0Cu, 0x00u, 0x00u, 0x01u, 0, 0, 0, 0, 0, 0, 0, 0 },
            { 'A', 'I', 'S', 'F', 1u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
            { 'C', 'I', 'S', 'P', 1u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }
        };
        for (size_t s = 0u; s < (sizeof(seeds) / sizeof(seeds[0])); ++s) {
            for (size_t len = 0u; len <= 16u; ++len) {
                CHECK(apple_isp_fw_parse_firmware(seeds[s], len, APPLE_ISP_SOC_T8112, &info) != APPLE_ISP_OK);
                CHECK(apple_isp_fw_parse_setfile(seeds[s], len, APPLE_ISP_SOC_T8112, &cal, NULL, NULL) != APPLE_ISP_OK);
            }
        }
    }

    /* 2. Integrity bypass prevention: flags==0 + crc==0 AND stripped FLAG_SHA256 MUST fail! */
    {
        uint8_t raw_fw[64 + 32];
        memset(raw_fw, 0, sizeof(raw_fw));
        for (size_t i = 0u; i < 32u; ++i) {
            raw_fw[64u + i] = (uint8_t)(i + 1u);
        }
        wr_u32_le(raw_fw + 0u, APPLE_ISP_RAW_FW_MAGIC);
        wr_u32_le(raw_fw + 4u, APPLE_ISP_RAW_FW_VERSION);
        wr_u32_le(raw_fw + 8u, (uint32_t)APPLE_ISP_SOC_T8112);
        wr_u32_le(raw_fw + 12u, (uint32_t)APPLE_ISP_GEN_H14);
        wr_u32_le(raw_fw + 16u, (uint32_t)sizeof(apple_isp_raw_fw_hdr_t));
        wr_u32_le(raw_fw + 20u, 32u);
        wr_u32_le(raw_fw + 24u, 0u); /* Attempt integrity bypass: flags == 0, crc == 0 */
        wr_u32_le(raw_fw + 28u, 0u);
        CHECK(apple_isp_fw_parse_firmware(raw_fw, sizeof(raw_fw), APPLE_ISP_SOC_T8112, &info)
              == APPLE_ISP_ERR_PROTO);

        /* Valid CRC32 + stripped FLAG_SHA256 + bad non-zero SHA-256 -> MUST fail! */
        wr_u32_le(raw_fw + 24u, APPLE_ISP_RAW_FW_FLAG_CRC32);
        wr_u32_le(raw_fw + 28u, apple_isp_crc32(raw_fw + 64u, 32u));
        raw_fw[32u] = 0xDEu;
        CHECK(apple_isp_fw_parse_firmware(raw_fw, sizeof(raw_fw), APPLE_ISP_SOC_T8112, &info)
              == APPLE_ISP_ERR_PROTO);

        /* Same integrity bypass check on CISP setfile */
        uint8_t sf[512];
        size_t sf_len = build_test_setfile(sf, sizeof(sf), APPLE_ISP_SOC_T8112, 1920u, 1080u, "j413", false);
        wr_u32_le(sf + 24u, 0u);
        wr_u32_le(sf + 28u, 0u);
        memset(sf + 32u, 0, APPLE_ISP_SHA256_BYTES);
        CHECK(apple_isp_fw_parse_setfile(sf, sf_len, APPLE_ISP_SOC_T8112, &cal, NULL, NULL)
              == APPLE_ISP_ERR_PROTO);
    }

    /* 3. CISP TLV adversarial cases: 0-len TLV flood (>256), rec_len=0xFFFFFFFF overflow, bad SNSR dims */
    {
        /* 3a. 300 zero-length unknown TLVs -> must hit APPLE_ISP_TLV_MAX_RECORDS cleanly */
        uint8_t flood[64 + (300 * 8)];
        memset(flood, 0, sizeof(flood));
        for (uint32_t i = 0u; i < 300u; ++i) {
            wr_u32_le(flood + 64u + ((size_t)i * 8u), 0x5A5A5A5Au);
            wr_u32_le(flood + 64u + ((size_t)i * 8u) + 4u, 0u);
        }
        uint32_t tlv_bytes = 300u * 8u;
        wr_u32_le(flood + 0u, APPLE_ISP_SETFILE_MAGIC);
        wr_u32_le(flood + 4u, APPLE_ISP_SETFILE_VERSION);
        wr_u32_le(flood + 8u, (uint32_t)APPLE_ISP_SOC_T8112);
        wr_u32_le(flood + 12u, (uint32_t)sizeof(apple_isp_setfile_hdr_t));
        wr_u32_le(flood + 16u, tlv_bytes);
        wr_u32_le(flood + 20u, 300u);
        wr_u32_le(flood + 24u, APPLE_ISP_SETFILE_FLAG_CRC32);
        wr_u32_le(flood + 28u, apple_isp_crc32(flood + 64u, tlv_bytes));
        CHECK(apple_isp_fw_parse_setfile(flood, sizeof(flood), APPLE_ISP_SOC_T8112, &cal, NULL, NULL)
              == APPLE_ISP_ERR_BOUNDS);

        /* 3b. rec_len = 0xFFFFFFFF (offset + len overflow attack) */
        uint8_t ovf[64 + 16];
        memset(ovf, 0, sizeof(ovf));
        wr_u32_le(ovf + 64u, APPLE_ISP_TLV_SENSOR_INFO);
        wr_u32_le(ovf + 68u, 0xFFFFFFFFu);
        wr_u32_le(ovf + 0u, APPLE_ISP_SETFILE_MAGIC);
        wr_u32_le(ovf + 4u, APPLE_ISP_SETFILE_VERSION);
        wr_u32_le(ovf + 8u, (uint32_t)APPLE_ISP_SOC_T8112);
        wr_u32_le(ovf + 12u, (uint32_t)sizeof(apple_isp_setfile_hdr_t));
        wr_u32_le(ovf + 16u, 16u);
        wr_u32_le(ovf + 20u, 1u);
        wr_u32_le(ovf + 24u, APPLE_ISP_SETFILE_FLAG_CRC32);
        wr_u32_le(ovf + 28u, apple_isp_crc32(ovf + 64u, 16u));
        CHECK(apple_isp_fw_parse_setfile(ovf, sizeof(ovf), APPLE_ISP_SOC_T8112, &cal, NULL, NULL)
              == APPLE_ISP_ERR_BOUNDS);

        /* 3c. Oversized / odd SNSR dimensions rejected */
        uint8_t bad_snsr[512];
        size_t bad_len = build_test_setfile(bad_snsr, sizeof(bad_snsr), APPLE_ISP_SOC_T8112,
                                            32768u, 1080u, "j413", false);
        CHECK(apple_isp_fw_parse_setfile(bad_snsr, bad_len, APPLE_ISP_SOC_T8112, &cal, NULL, NULL)
              == APPLE_ISP_ERR_PROTO);
        bad_len = build_test_setfile(bad_snsr, sizeof(bad_snsr), APPLE_ISP_SOC_T8112,
                                     1921u, 1080u, "j413", false);
        CHECK(apple_isp_fw_parse_setfile(bad_snsr, bad_len, APPLE_ISP_SOC_T8112, &cal, NULL, NULL)
              == APPLE_ISP_ERR_PROTO);
    }

    /* 4. Deterministic PRNG fuzz corpus (2500 mutated blobs) under ASan+UBSan */
    {
        uint32_t rng = 0xC0FFEE42u;
        uint8_t base_sf[512];
        size_t base_sf_len = build_test_setfile(base_sf, sizeof(base_sf), APPLE_ISP_SOC_T8112,
                                                1920u, 1080u, "j413", true);
        uint8_t fuzz_buf[512];

        for (uint32_t iter = 0u; iter < 2500u; ++iter) {
            size_t flen = (size_t)(fuzz_xorshift32(&rng) % sizeof(fuzz_buf));
            if ((iter & 3u) == 0u && flen > 0u) {
                /* Mutate a valid setfile seed */
                size_t copy_n = (flen < base_sf_len) ? flen : base_sf_len;
                memcpy(fuzz_buf, base_sf, copy_n);
                if (flen > copy_n) {
                    memset(fuzz_buf + copy_n, 0, flen - copy_n);
                }
                uint32_t flips = 1u + (fuzz_xorshift32(&rng) % 6u);
                for (uint32_t k = 0u; k < flips; ++k) {
                    size_t idx = (size_t)(fuzz_xorshift32(&rng) % flen);
                    fuzz_buf[idx] ^= (uint8_t)(fuzz_xorshift32(&rng) & 0xFFu);
                }
            } else {
                for (size_t j = 0u; j < flen; ++j) {
                    fuzz_buf[j] = (uint8_t)(fuzz_xorshift32(&rng) & 0xFFu);
                }
                if (flen >= 4u && (iter & 7u) == 1u) {
                    fuzz_buf[0] = 0x30u; /* IM4P SEQUENCE prefix */
                } else if (flen >= 4u && (iter & 7u) == 2u) {
                    wr_u32_le(fuzz_buf, APPLE_ISP_MACHO64_MAGIC);
                } else if (flen >= 4u && (iter & 7u) == 3u) {
                    wr_u32_le(fuzz_buf, APPLE_ISP_RAW_FW_MAGIC);
                }
            }

            (void)apple_isp_fw_parse_firmware(fuzz_buf, flen, APPLE_ISP_SOC_T8112, &info);
            (void)apple_isp_fw_parse_setfile(fuzz_buf, flen, APPLE_ISP_SOC_T8112, &cal, NULL, NULL);
            (void)apple_isp_fw_evaluate(m2, fuzz_buf, flen, fuzz_buf, flen, &diag);
        }
    }

    /* 5. Duplicate RTKit BUF_REQUEST frees prior driver-owned DMA buffer (zero leak!) */
    {
        mock_isp_hw_t hw;
        apple_isp_dart_t dart;
        apple_isp_rtkit_t rtk;
        uint64_t ptes[1024];
        apple_isp_mmio_ops_t mmio;
        apple_isp_rtkit_alloc_ops_t alloc = { &hw, mock_alloc_dma, mock_free_dma };

        memset(&hw, 0, sizeof(hw));
        hw.dart_type   = APPLE_ISP_DART_T8110;
        hw.mbox_offset = m2->asc_mbox_offset;
        hw.next_dma_pa = 0x00840000000ULL;
        mmio = mock_make_mmio(&hw);
        CHECK(apple_isp_dart_init(&dart, m2, &mmio, ptes, 1024u, 0x00850000000ULL) == APPLE_ISP_OK);
        CHECK(apple_isp_rtkit_init(&rtk, m2, &mmio, &dart, &alloc, NULL, NULL) == APPLE_ISP_OK);

        /* Push two consecutive BUF_REQUEST messages on SYSLOG endpoint (each requesting 1 page, fw_iova=0) */
        uint64_t buf_req = apple_isp_rtkit_pack_type(APPLE_ISP_RTKIT_MSG_BUF_REQUEST) |
                           (1ULL << APPLE_ISP_RTKIT_BUF_PAGES_SHIFT);
        mock_i2a_push(&hw, APPLE_ISP_RTKIT_EP_SYSLOG, buf_req);
        mock_i2a_push(&hw, APPLE_ISP_RTKIT_EP_SYSLOG, buf_req);
        uint32_t processed = 0u;
        CHECK(apple_isp_rtkit_poll(&rtk, 4u, &processed) == APPLE_ISP_OK);
        CHECK(processed == 2u);
        /* First allocation MUST have been freed when overwritten by second BUF_REQUEST */
        CHECK(hw.dma_alloc_count == 2u && hw.dma_allocs[0] == NULL && hw.dma_allocs[1] != NULL);
        CHECK(apple_isp_rtkit_shutdown(&rtk) == APPLE_ISP_OK);
        CHECK(hw.dma_allocs[1] == NULL);
        mock_hw_cleanup(&hw);
    }

    /* 6. Circular frame queue UINT64_MAX PTS saturation (zero wraparound) */
    {
        apple_isp_frame_queue_t q;
        apple_isp_frame_meta_t meta;
        apple_isp_queued_frame_t out;
        apple_isp_frame_queue_init(&q, 30u);
        memset(&meta, 0, sizeof(meta));
        meta.sequence        = 1u;
        meta.timestamp_100ns = UINT64_MAX - 10ULL;
        CHECK(apple_isp_frame_queue_push(&q, 0u, &meta, NULL) == APPLE_ISP_OK);
        meta.sequence        = 2u;
        meta.timestamp_100ns = 0ULL; /* Triggers fallback increment near UINT64_MAX */
        CHECK(apple_isp_frame_queue_push(&q, 1u, &meta, NULL) == APPLE_ISP_OK);
        CHECK(apple_isp_frame_queue_pop(&q, &out) == APPLE_ISP_OK);
        CHECK(out.pts_100ns == UINT64_MAX - 10ULL);
        CHECK(apple_isp_frame_queue_pop(&q, &out) == APPLE_ISP_OK);
        CHECK(out.pts_100ns == UINT64_MAX);
    }

    printf("[PASS] test_parser_security_fuzz_and_rtkit_safety (2500 fuzz blobs, integrity bypass, TLV DoS/overflow, RTKit leak, PTS)\n");
}

typedef struct mock_dart_probe_ctx {
    uint32_t regs[8][4]; /* PARAMS1..PARAMS4 per BAR */
} mock_dart_probe_ctx_t;

static uint32_t mock_dart_probe32(void *ctx, uint32_t bar_idx, uint32_t offset)
{
    const mock_dart_probe_ctx_t *p = (const mock_dart_probe_ctx_t *)ctx;
    if (p == NULL || bar_idx >= 8u || (offset & 3u) != 0u || (offset / 4u) >= 4u) {
        return 0xFFFFFFFFu;
    }
    return p->regs[bar_idx][offset / 4u];
}

static void test_dart_isp_bar_safety(void)
{
    const apple_isp_soc_profile_t *m2  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    const apple_isp_soc_profile_t *m4m = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6041);
    const apple_isp_soc_profile_t *m1  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8103);
    uint32_t found = 99u;
    mock_dart_probe_ctx_t probe;

    CHECK(m2 != NULL && m4m != NULL && m1 != NULL);

    /* 1. Critical P0 regression: 4-BAR M2 layout ending at 0x23C300000 (NO dart-isp).
     *    Must REFUSE to select BAR3 (MmioCount - 1) and return APPLE_ISP_ERR_NO_HW! */
    {
        apple_isp_mmio_desc_t bars4[4] = {
            { 0x22A000000ULL, 0x04000000ULL }, /* BAR0: ISP main */
            { 0x23B700000ULL, 0x00018000ULL }, /* BAR1: PMGR/aux */
            { 0x23B800000ULL, 0x00010000ULL }, /* BAR2: unrelated */
            { 0x23C300000ULL, 0x00004000ULL }  /* BAR3: wrong peripheral! */
        };
        memset(&probe, 0, sizeof(probe));
        /* Simulate non-DART registers at 0x23C300000 */
        probe.regs[3][0] = 0xDEADBEEFu;
        probe.regs[3][1] = 0x12345678u;
        probe.regs[3][2] = 0x00000000u;
        probe.regs[3][3] = 0xFFFFFFFFu;
        CHECK(apple_isp_find_dart_bar(m2, bars4, 4u, mock_dart_probe32, &probe, &found) == APPLE_ISP_ERR_NO_HW);
        CHECK(apple_isp_find_dart_bar(m2, bars4, 4u, NULL, NULL, &found) == APPLE_ISP_ERR_NO_HW);
    }

    /* 2. 2-BAR layout with non-DART 0x4000 BAR1: must NOT blindly assume BAR1 is DART */
    {
        apple_isp_mmio_desc_t bars2[2] = {
            { 0x22A000000ULL, 0x04000000ULL },
            { 0x23C300000ULL, 0x00004000ULL }
        };
        memset(&probe, 0, sizeof(probe));
        CHECK(apple_isp_find_dart_bar(m2, bars2, 2u, mock_dart_probe32, &probe, &found) == APPLE_ISP_ERR_NO_HW);
    }

    /* 3. Standard M2 5-BAR layout with dart-isp 0x4000 BAR at 0x22C4A8000 (index 4) */
    {
        apple_isp_mmio_desc_t bars5[5] = {
            { 0x22A000000ULL, 0x04000000ULL },
            { 0x23B700000ULL, 0x00018000ULL },
            { 0x23B800000ULL, 0x00010000ULL },
            { 0x23C300000ULL, 0x00004000ULL },
            { 0x22C4A8000ULL, 0x00004000ULL }
        };
        found = 99u;
        CHECK(apple_isp_find_dart_bar(m2, bars5, 5u, NULL, NULL, &found) == APPLE_ISP_OK);
        CHECK(found == 4u);
    }

    /* 4. Reject undersized or oversized BAR even at known dart-isp PA */
    {
        apple_isp_mmio_desc_t bad_size[2] = {
            { 0x22A000000ULL, 0x04000000ULL },
            { 0x22C4A8000ULL, 0x00001000ULL } /* Too small for T8110 TCR/TTBR */
        };
        CHECK(apple_isp_find_dart_bar(m2, bad_size, 2u, NULL, NULL, &found) == APPLE_ISP_ERR_NO_HW);
    }

    /* 5. M4 Max (0x5828C0000, size 0xC000) match even with generic profile */
    {
        apple_isp_mmio_desc_t m4_bars[3] = {
            { 0x580000000ULL, 0x03FF0000ULL },
            { 0x502280000ULL, 0x0000402CULL },
            { 0x5828C0000ULL, 0x0000C000ULL }
        };
        found = 99u;
        CHECK(apple_isp_find_dart_bar(m2, m4_bars, 3u, NULL, NULL, &found) == APPLE_ISP_OK);
        CHECK(found == 2u);
    }

    /* 6. Validated read-only T8110 DART register signature discovery on relocated PA */
    {
        apple_isp_mmio_desc_t reloc_bars[5] = {
            { 0x22A000000ULL, 0x04000000ULL },
            { 0x23B700000ULL, 0x00018000ULL },
            { 0x23B800000ULL, 0x00010000ULL },
            { 0x23C300000ULL, 0x00004000ULL },
            { 0x22C4B0000ULL, 0x00004000ULL } /* Relocated T8110 DART at index 4 */
        };
        memset(&probe, 0, sizeof(probe));
        /* T8110 signature: PARAMS1 page_shift=2 (16K), PARAMS2 bypass=1,
         * PARAMS3 pa=36, va=36, ver_maj=2, ver_min=0, PARAMS4 num_sids=256 */
        probe.regs[4][0] = (2u << 24) | 0x10u;
        probe.regs[4][1] = 0x1u;
        probe.regs[4][2] = (36u << 24) | (36u << 16) | (2u << 8) | 0u;
        probe.regs[4][3] = 256u;

        found = 99u;
        CHECK(apple_isp_find_dart_bar(m2, reloc_bars, 5u, mock_dart_probe32, &probe, &found) == APPLE_ISP_OK);
        CHECK(found == 4u);
    }

    /* 7. Signature validator unit checks (T8110 & T8020) */
    CHECK(apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                            (2u << 24), 1u,
                                            (42u << 24) | (40u << 16) | (3u << 8), 256u));
    CHECK(apple_isp_dart_validate_signature(APPLE_ISP_DART_T8020,
                                            (2u << 24), 1u, 0u, 0u));
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110, 0u, 0u, 0u, 0u));
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                             0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu));
    /* Wrong page shift (4K instead of 16K) */
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                             (0u << 24) | 1u, 1u,
                                             (36u << 24) | (36u << 16) | (2u << 8), 256u));
    /* Invalid num_sids = 0 */
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                             (2u << 24), 1u,
                                             (36u << 24) | (36u << 16) | (2u << 8), 0u));

    /* 8. Raw Apple macOS J413 sensor setfile (19 21 01 06 1a 56 ...) populates T8112 1080p + j413 */
    {
        uint8_t raw_j413[2048];
        apple_isp_sensor_cal_t raw_cal;
        memset(raw_j413, 0, sizeof(raw_j413));
        raw_j413[0] = 0x19u;
        raw_j413[1] = 0x21u;
        raw_j413[2] = 0x01u;
        raw_j413[3] = 0x06u;
        raw_j413[4] = 0x1Au;
        raw_j413[5] = 0x56u;
        CHECK(apple_isp_fw_parse_setfile(raw_j413, sizeof(raw_j413), APPLE_ISP_SOC_T8112,
                                         &raw_cal, NULL, NULL) == APPLE_ISP_OK);
        CHECK(raw_cal.valid);
        CHECK(raw_cal.soc_id == (uint32_t)APPLE_ISP_SOC_T8112);
        CHECK(raw_cal.native_width == 1920u && raw_cal.native_height == 1080u && raw_cal.max_fps == 30u);
        CHECK(strcmp(raw_cal.board_id, "j413") == 0);
    }

    printf("[PASS] test_dart_isp_bar_safety (rejects 0x23C300000 fallback, validates BAR4/T8110 sig)\n");
}

static void test_el2_preboot_warm_attach_and_asahi_cisp(void)
{
    const apple_isp_soc_profile_t *t8112 = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    CHECK(t8112 != NULL);

    /* 1. Verify upstream Asahi Linux apple-isp register offsets & CISP command opcodes */
    CHECK(APPLE_ISP_COPROC_CONTROL == 0x01400044u);
    CHECK(APPLE_ISP_ASC_CPU_CONTROL == 0x01400044u);
    CHECK(APPLE_ISP_COPROC_STATUS == 0x01400048u);
    CHECK(APPLE_ISP_ASC_VERSION == 0x01800000u);
    CHECK(APPLE_ISP_VER_T8112 == 0x000C1090u);
    CHECK(apple_isp_profile_pmgr_offset(APPLE_ISP_SOC_T8112) == APPLE_ISP_PMGR_T8103_OFF);
    CHECK(apple_isp_profile_pmgr_offset(APPLE_ISP_SOC_T6020) == APPLE_ISP_PMGR_T6020_OFF);
    CHECK(CISP_CMD_START == 0x0000u);
    CHECK(CISP_CMD_POWER_DOWN == 0x0010u);
    CHECK(CISP_CMD_SET_ISP_PMU_BASE == 0x0011u);
    CHECK(CISP_CMD_CH_START == 0x0100u);
    CHECK(CISP_CMD_CH_STOP == 0x0101u);
    CHECK(CISP_CMD_CH_BUFFER_RETURN == 0x0104u);
    CHECK(CISP_CMD_CH_INFO_GET == 0x010Du);
    CHECK(CISP_CMD_CH_SET_FILE_LOAD == 0x0111u);
    CHECK(CISP_CMD_CH_OUTPUT_CONFIG_SET == 0x0B01u);
    CHECK(CISP_CMD_SET_DSID_CLR_REG_BASE == 0x3205u);

    /* Build a realistic raw Apple J413 sensor setfile (isp-setfile-j413.bin: 19 21 01 06 1A 56) */
    uint8_t raw_j413[2048];
    memset(raw_j413, 0, sizeof(raw_j413));
    raw_j413[0] = 0x19u;
    raw_j413[1] = 0x21u;
    raw_j413[2] = 0x01u;
    raw_j413[3] = 0x06u;
    raw_j413[4] = 0x1Au;
    raw_j413[5] = 0x56u;

    /* 2. Case A: EL2/iBoot pre-booted ISP ASC running + j413 setfile -> FW_READY & warm-attach! */
    {
        mock_isp_hw_t hw;
        apple_isp_mmio_ops_t mmio;
        apple_isp_hw_probe_t probe;
        apple_isp_fw_diag_t diag;
        apple_isp_dev_t dev;
        uint64_t pte_table[2048];
        uint8_t ipc_ring[APPLE_ISP_IPC_TOTAL_RING_BYTES];
        uint8_t frame_buf[64u * 1024u];

        memset(&hw, 0, sizeof(hw));
        hw.dart_type      = APPLE_ISP_DART_T8110;
        hw.mbox_offset    = t8112->asc_mbox_offset;
        hw.pmgr_isp_reg   = (APPLE_ISP_PMGR_PS_ACTIVE << APPLE_ISP_PMGR_PS_ACTUAL_SHIFT) |
                            APPLE_ISP_PMGR_PS_ACTIVE;
        hw.asc_version    = APPLE_ISP_VER_T8112;
        hw.asc_cpu_ctrl   = APPLE_ISP_ASC_CPU_CONTROL_START;
        hw.asc_cpu_status = 0u;
        mmio = mock_make_mmio(&hw);

        CHECK(apple_isp_hw_probe_state(t8112, &mmio, true, &probe) == APPLE_ISP_OK);
        CHECK(probe.pmgr_checked && probe.pmgr_was_active && !probe.pmgr_enabled_for_probe);
        CHECK(probe.version_valid && probe.asc_version == APPLE_ISP_VER_T8112);
        CHECK(probe.warm_running);

        /* Disk isp-fw.bin absent, j413 setfile present -> evaluate returns FW_MISSING first */
        CHECK(apple_isp_fw_evaluate(t8112, NULL, 0u, raw_j413, sizeof(raw_j413), &diag) ==
              APPLE_ISP_FW_MISSING);
        CHECK(diag.cal_present && diag.cal_valid);

        /* Apply EL2/iBoot preboot probe -> upgrades cleanly to FW_READY! */
        CHECK(apple_isp_fw_apply_preboot_probe(t8112, &probe, &diag) == APPLE_ISP_FW_READY);
        CHECK(diag.fw_present && diag.fw_valid && diag.fw_status == APPLE_ISP_OK);
        CHECK(diag.fw_info.format == APPLE_ISP_FW_FMT_PREBOOT);
        CHECK(diag.fw_info.payload_crc32 == APPLE_ISP_VER_T8112);

        /* Warm-attach + push setfile + start stream + stop stream */
        CHECK(apple_isp_dev_init(&dev, t8112, &mmio, NULL, pte_table, 2048u, 0x810000000ULL,
                                 ipc_ring, 0x811000000ULL, sizeof(ipc_ring)) == APPLE_ISP_OK);
        CHECK(apple_isp_register_frame_slot(&dev, 0u, frame_buf, 0x812000000ULL,
                                            sizeof(frame_buf)) == APPLE_ISP_OK);
        CHECK(apple_isp_dev_boot(&dev, true) == APPLE_ISP_OK);
        CHECK(dev.rtk.attached_warm && dev.rtk.state == APPLE_ISP_RTKIT_BOOTED);
        CHECK(apple_isp_cmd_set_file_load(&dev, 0x813000000ULL, sizeof(raw_j413)) == APPLE_ISP_OK);
        CHECK(dev.setfile_loaded);
        CHECK(apple_isp_cmd_start_stream(&dev, 1920u, 1080u, 30u) == APPLE_ISP_OK);
        CHECK(dev.stream_state == APPLE_ISP_STREAM_STREAMING && dev.privacy_led_active);
        CHECK(apple_isp_cmd_stop_stream(&dev) == APPLE_ISP_OK);
        CHECK(!dev.privacy_led_active);
    }

    /* 3. Case B: m1n1 gated PMGR (0x4018 = PWRGATE, parent ON) + halted ASC -> safe probe & restore */
    {
        mock_isp_hw_t hw;
        apple_isp_mmio_ops_t mmio;
        apple_isp_hw_probe_t probe;
        apple_isp_fw_diag_t diag;

        memset(&hw, 0, sizeof(hw));
        hw.pmgr_isp_reg   = APPLE_ISP_PMGR_PS_PWRGATE;
        hw.asc_version    = APPLE_ISP_VER_T8112;
        hw.asc_cpu_ctrl   = 0u; /* ASC not booted yet */
        hw.asc_cpu_status = APPLE_ISP_COPROC_IN_WFI;
        mmio = mock_make_mmio(&hw);

        CHECK(apple_isp_hw_probe_state(t8112, &mmio, true, &probe) == APPLE_ISP_OK);
        CHECK(probe.pmgr_checked && !probe.pmgr_was_active && probe.pmgr_enabled_for_probe);
        CHECK(probe.version_valid && probe.asc_version == APPLE_ISP_VER_T8112);
        CHECK(!probe.warm_running);
        /* Verify PMGR was cleanly restored back to PWRGATE */
        CHECK(((hw.pmgr_isp_reg & APPLE_ISP_PMGR_PS_ACTUAL_MASK) >> APPLE_ISP_PMGR_PS_ACTUAL_SHIFT) ==
              APPLE_ISP_PMGR_PS_PWRGATE);

        CHECK(apple_isp_fw_evaluate(t8112, NULL, 0u, raw_j413, sizeof(raw_j413), &diag) ==
              APPLE_ISP_FW_MISSING);
        CHECK(apple_isp_fw_apply_preboot_probe(t8112, &probe, &diag) == APPLE_ISP_FW_MISSING);
        CHECK(!diag.fw_present && !diag.fw_valid && diag.fw_status == APPLE_ISP_ERR_STATE);
        CHECK(diag.fw_info.payload_crc32 == APPLE_ISP_VER_T8112);
        CHECK(diag.cal_valid);
    }

    /* 4. Case C: SError safety — PMGR_PARENT_OFF or missing AUX PMGR must NEVER read BAR0 */
    {
        mock_isp_hw_t hw;
        apple_isp_mmio_ops_t mmio;
        apple_isp_hw_probe_t probe;

        memset(&hw, 0, sizeof(hw));
        hw.pmgr_isp_reg = APPLE_ISP_PMGR_PARENT_OFF;
        mmio = mock_make_mmio(&hw);

        CHECK(apple_isp_hw_probe_state(t8112, &mmio, true, &probe) == APPLE_ISP_ERR_STATE);
        CHECK(probe.pmgr_parent_off && !probe.warm_running && hw.bar0_reads == 0u);

        CHECK(apple_isp_hw_probe_state(t8112, &mmio, false, &probe) == APPLE_ISP_ERR_NO_HW);
        CHECK(!probe.warm_running && hw.bar0_reads == 0u);
    }

    /* 5. Case D: Dead all-ones (0xFFFFFFFF) BAR0 must NEVER false-positive warm_running or cold boot */
    {
        mock_isp_hw_t hw;
        apple_isp_mmio_ops_t mmio;
        apple_isp_hw_probe_t probe;
        apple_isp_dev_t dev;
        uint64_t pte_table[256];
        uint8_t ipc_ring[APPLE_ISP_IPC_TOTAL_RING_BYTES];

        memset(&hw, 0, sizeof(hw));
        hw.dart_type          = APPLE_ISP_DART_T8110;
        hw.mbox_offset        = t8112->asc_mbox_offset;
        hw.pmgr_isp_reg       = (APPLE_ISP_PMGR_PS_ACTIVE << APPLE_ISP_PMGR_PS_ACTUAL_SHIFT) |
                                APPLE_ISP_PMGR_PS_ACTIVE;
        hw.asc_version        = 0xFFFFFFFFu;
        hw.asc_cpu_ctrl       = 0xFFFFFFFFu;
        hw.mbox_dead_all_ones = true;
        mmio = mock_make_mmio(&hw);

        CHECK(apple_isp_hw_probe_state(t8112, &mmio, true, &probe) == APPLE_ISP_OK);
        CHECK(!probe.version_valid && !probe.warm_running);

        CHECK(apple_isp_dev_init(&dev, t8112, &mmio, NULL, pte_table, 256u, 0x810000000ULL,
                                 ipc_ring, 0x811000000ULL, sizeof(ipc_ring)) == APPLE_ISP_OK);
        CHECK(apple_isp_rtkit_attach_running(&dev.rtk) == APPLE_ISP_ERR_NO_HW);
        CHECK(apple_isp_dev_boot(&dev, true) == APPLE_ISP_ERR_NO_HW);
        CHECK(apple_isp_rtkit_send(&dev.rtk, APPLE_ISP_RTKIT_EP_CISP, 0x1234ULL) ==
              APPLE_ISP_ERR_NO_HW);
    }

    printf("[PASS] test_el2_preboot_warm_attach_and_asahi_cisp (PMGR SError gate, warm-attach, Asahi opcodes, 0xFFFFFFFF guard)\n");
}

int main(void)
{
    test_soc_profiles();
    test_dart_64bit_iova();
    test_rtkit_v12_and_warm_attach();
    test_ipc_and_stream_lifecycle();
    test_color_converters_and_bounds();
    test_isp_firmware_and_calibration();
    test_circular_frame_queue();
    test_video_mode_negotiation();
    test_parser_security_fuzz_and_rtkit_safety();
    test_dart_isp_bar_safety();
    test_el2_preboot_warm_attach_and_asahi_cisp();
    printf("[ALL PASS] AppleCamera ISP unit test suite: 11/11 suites passed\n");
    return 0;
}
