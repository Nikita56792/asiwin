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
#include "apple_isp_cisp.h"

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
    const apple_isp_soc_profile_t *m4p  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6040);
    const apple_isp_soc_profile_t *m4m  = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T6041);

    CHECK(apple_isp_profile_count() == 7u);
    CHECK(m1 != NULL && m2 != NULL && m2p != NULL && m2m != NULL && m4 != NULL && m4p != NULL && m4m != NULL);
    CHECK(apple_isp_profile_at(7u) == NULL);
    CHECK(apple_isp_find_profile_by_chip_id(0xDEADu) == NULL);

    /* Real M2 Air (T8112) ADT hardware addresses */
    CHECK(m2->isp_base == 0x22A000000ULL);
    CHECK(m2->isp_size == 0x4000000u);
    CHECK(m2->dart_base == 0x22C4A8000ULL);
    CHECK(m2->dart_size == 0x4000u);
    CHECK(m2->dart_type == APPLE_ISP_DART_T8110);
    CHECK(m2->isp_irqs[0] == 269u && m2->isp_irqs[3] == 272u && m2->dart_irq == 274u);
    CHECK(m2->max_width == 1920u && m2->max_height == 1080u && !m2->has_center_stage);

    /* Real M4 Max (T6041) IODT & M4 (T8132 Mac16,13) live silicon hardware addresses */
    CHECK(m4->isp_base == 0x48C000000ULL);
    CHECK(m4->isp_size == 0x3FF0000u);
    CHECK(m4->aux_pmgr_base == 0x380700000ULL && m4->aux_pmgr_size == 0x18000u);
    CHECK(m4->dart_base == 0x48E8C0000ULL && m4->dart_size == 0xC000u);
    CHECK(m4->isp_irqs[0] == 369u && m4->isp_irqs[3] == 372u && m4->dart_irq == 387u);
    CHECK(m4->iova_base == 0x10000000000ULL && m4->iova_size == 0xE0000000ULL);
    CHECK(m4->max_width == 4032u && m4->max_height == 3024u);
    CHECK(m4->sensor_mp == 12u && m4->has_center_stage);

    CHECK(m4m->isp_base == 0x580000000ULL);
    CHECK(m4m->isp_size == 0x3FF0000u);
    CHECK(m4m->dart_base == 0x5828C0000ULL);
    CHECK(m4m->dart_size == 0xC000u);
    CHECK(m4m->dart_type == APPLE_ISP_DART_T8110);
    CHECK(m4m->isp_irqs[0] == 646u && m4m->isp_irqs[3] == 649u && m4m->dart_irq == 664u);
    CHECK(m4m->dram_base == 0x10000000000ULL); /* 1 TB */
    CHECK(m4m->max_width == 4032u && m4m->max_height == 3024u);
    CHECK(m4m->sensor_mp == 12u && m4m->has_center_stage);

    /* M1 720p vs M2 1080p vs M4 12MP/1440p mode gating */
    CHECK(apple_isp_profile_supports_mode(m1, 1280u, 720u, 30u));
    CHECK(!apple_isp_profile_supports_mode(m1, 1920u, 1080u, 30u));
    CHECK(apple_isp_profile_supports_mode(m2, 1280u, 720u, 30u));
    CHECK(apple_isp_profile_supports_mode(m2, 1920u, 1080u, 30u));
    CHECK(!apple_isp_profile_supports_mode(m2, 2560u, 1440u, 30u));
    CHECK(!apple_isp_profile_supports_mode(m2, 4032u, 3024u, 30u));
    CHECK(apple_isp_profile_supports_mode(m4m, 1920u, 1080u, 30u));
    CHECK(apple_isp_profile_supports_mode(m4m, 2560u, 1440u, 30u));
    CHECK(apple_isp_profile_supports_mode(m4m, 4032u, 3024u, 30u));
    CHECK(apple_isp_profile_supports_mode(m4, 4032u, 3024u, 30u));
    CHECK(!apple_isp_profile_supports_mode(m4m, 1920u, 1080u, 60u));
    CHECK(!apple_isp_profile_supports_mode(m4m, 640u, 480u, 30u));

    /* ACPI HID & physical base lookup */
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC08103") == m1);
    CHECK(apple_isp_find_profile_by_hid("acpi\\apc08112") == m2);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC06020") == m2p);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC06021") == m2m);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC08132") == m4);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC06040") == m4p);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APC06041") == m4m);
    CHECK(apple_isp_find_profile_by_hid("ACPI\\APPL000B") == m2);
    CHECK(apple_isp_find_profile_by_base(0x580000000ULL, 0x5828C0000ULL, 0xC000u) == m4m);
    CHECK(apple_isp_find_profile_by_base(0x48C000000ULL, 0x48E8C0000ULL, 0xC000u) == m4);
    CHECK(apple_isp_find_profile_by_base(0x22A000000ULL, 0x22C4A8000ULL, 0x4000u) == m2);

    printf("[PASS] test_soc_profiles (7 SoCs: T8103/T8112/T6020/T6021/T8132/T6040/T6041)\n");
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

    /* PTE round-trip above 32 GiB, above 1 TB, and up to 44-bit DART2 max (16 TB) */
    {
        const uint64_t test_pas[] = {
            0x000080004000ULL, /* > 32 GiB (M1/M2 DRAM) */
            0x00088765C000ULL, /* > 34 GiB */
            0x010000000000ULL, /* Exact 1 TB (M4 Max DRAM base) */
            0x0108ABCD4000ULL, /* > 1 TB + 34 GiB */
            0x03FF12348000ULL, /* ~4 TB (42-bit max range) */
            0x0FFF5678C000ULL  /* 44-bit DART2 hardware OAS (~16 TB) */
        };
        for (size_t i = 0u; i < sizeof(test_pas) / sizeof(test_pas[0]); ++i) {
            uint64_t pte_8110 = apple_isp_dart_encode_pte(APPLE_ISP_DART_T8110,
                                                          test_pas[i], APPLE_DART_PROT_RW);
            uint64_t dec_8110 = apple_isp_dart_decode_pte(APPLE_ISP_DART_T8110, pte_8110);
            CHECK(dec_8110 == test_pas[i]);
            /* Verify bit-exact Apple DART2 silicon format (m1n1/Linux io-pgtable-dart.c) */
            CHECK((pte_8110 & 0xFULL) == APPLE_DART_T8110_PTE_VALID);
            CHECK(((pte_8110 >> 40u) & 0xFFFULL) == 0xFFFULL);
            CHECK(((pte_8110 & APPLE_DART_T8110_PTE_PADDR_MASK) << 4u) == test_pas[i]);

            uint64_t pte_ro = apple_isp_dart_encode_pte(APPLE_ISP_DART_T8110,
                                                        test_pas[i], APPLE_DART_PROT_READ);
            CHECK((pte_ro & APPLE_DART_T8110_PTE_NO_WRITE) != 0ULL);
            CHECK((pte_ro & APPLE_DART_T8110_PTE_NO_READ) == 0ULL);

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

    count = apple_isp_enum_video_modes(m4m, modes, APPLE_ISP_MAX_VIDEO_MODES);
    CHECK(count == 5u);
    CHECK(modes[3].width == 2560u && modes[3].height == 1440u && modes[3].fps == 30u &&
          modes[3].format == APPLE_ISP_FMT_NV12 &&
          modes[3].frame_bytes == 2560u * 1440u * 3u / 2u);
    CHECK(modes[4].width == 4032u && modes[4].height == 3024u && modes[4].fps == 30u &&
          modes[4].format == APPLE_ISP_FMT_NV12 &&
          modes[4].frame_bytes == 4032u * 3024u * 3u / 2u);
    CHECK(apple_isp_negotiate_video_mode(m4m, 4032u, 3024u, 30u, APPLE_ISP_FMT_NV12, &sel) == APPLE_ISP_OK);
    CHECK(sel.frame_bytes == 4032u * 3024u * 3u / 2u);
    CHECK(apple_isp_negotiate_video_mode(m4m, 2560u, 1440u, 30u, APPLE_ISP_FMT_NV12, &sel) == APPLE_ISP_OK);
    CHECK(sel.frame_bytes == 2560u * 1440u * 3u / 2u);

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
        /* T8110 signature: PARAMS1 LOG2_PGSZ=14 (16K, live silicon 0x9E313020), PARAMS2 bypass=1,
         * PARAMS3 pa=36, va=36, ver_maj=2, ver_min=0, PARAMS4 num_sids=256 */
        probe.regs[4][0] = (14u << 24) | 0x10u;
        probe.regs[4][1] = 0x1u;
        probe.regs[4][2] = (36u << 24) | (36u << 16) | (2u << 8) | 0u;
        probe.regs[4][3] = 256u;

        found = 99u;
        CHECK(apple_isp_find_dart_bar(m2, reloc_bars, 5u, mock_dart_probe32, &probe, &found) == APPLE_ISP_OK);
        CHECK(found == 4u);
    }

    /* 7. Signature validator unit checks (T8110 & T8020) */
    CHECK(apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                            0x9E313020u, 0x2011007Fu,
                                            (42u << 24) | (41u << 16) | (2u << 8), 256u));
    CHECK(apple_isp_dart_validate_signature(APPLE_ISP_DART_T8020,
                                            (14u << 24), 0x2011007Fu, 0u, 0u));
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                             (2u << 24), 1u,
                                             (42u << 24) | (41u << 16) | (2u << 8), 256u));
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110, 0u, 0u, 0u, 0u));
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                             0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu));
    /* Wrong page shift (4K instead of 16K) */
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                             (12u << 24) | 1u, 1u,
                                             (36u << 24) | (36u << 16) | (2u << 8), 256u));
    /* Invalid num_sids = 0 */
    CHECK(!apple_isp_dart_validate_signature(APPLE_ISP_DART_T8110,
                                             (14u << 24), 1u,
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

/* ==========================================================================
 * Test 12-14: Real T8112 Multi-DART2 + ASC7 CISP Firmware Mock + Fail-Closed
 * ========================================================================== */

typedef struct cisp_mock_alloc {
    bool     in_use;
    void    *ptr;
    uint64_t pa;
    size_t   size;
} cisp_mock_alloc_t;

typedef struct cisp_mock_hw {
    /* 3 T8110 DARTs (dart0, dart1, dart2) */
    uint32_t dart_protect[3];
    uint32_t dart_enable[3];
    uint32_t dart_tcr[3];
    uint32_t dart_ttbr[3];
    uint32_t dart_tlb_flushes[3];

    /* PMGR 14 T8112 domains (index by offset: 0x358, 0x438, 0x4000..0x4060) */
    uint32_t pmgr_rmx1;
    uint32_t pmgr_isp_sys;
    uint32_t pmgr_sub[16];
    uint32_t pmgr_set1_reset_seen;
    uint32_t pmgr_set2_reset_seen;

    /* Coprocessor + CISP MBOX/GPIO/MBOX2 */
    uint32_t asc_version;
    uint32_t coproc_control;
    uint32_t coproc_status;
    uint32_t gpio[8];
    uint32_t gpio_clock_en;
    uint32_t mbox_irq_status;
    uint32_t mbox_irq_enable;
    uint32_t mbox2_doorbell_count;
    uint32_t mbox2_ack_count;
    bool     dead_all_ones;
    bool     stall_stage1;
    bool     stall_stage2;
    bool     stall_stage3;

    /* Reactive mock firmware state */
    apple_isp_cisp_t *cisp_ref;
    uint64_t          next_pa;
    uint64_t          clock_us;
    uint32_t          active_allocs;
    cisp_mock_alloc_t allocs[256];

    /* Captured bootargs & command audit */
    apple_isp_cisp_bootargs_t captured_bootargs;
    bool     bootargs_ok;
    uint32_t cmds_seen[64];
    uint32_t cmd_count;
    uint64_t seen_pmu_base;
    uint64_t seen_dsid_base;
    uint32_t seen_out_w;
    uint32_t seen_out_h;
    uint32_t seen_setfile_sz;
    uint32_t seen_buflist_count;
    uint32_t ch_started;
    uint32_t ch_stopped;
    uint32_t ch_buf_returned;
    bool     sm_sent_log_and_misc;
    bool     tm_sent_hello;
    uint32_t log_cb_hits;
    uint32_t frame_cb_hits;
    uint32_t unpowered_asc_reads;
    uint64_t last_submitted_frame_iovas[8];
    uint32_t last_submitted_frame_count;
    bool     is_m4;
    uint64_t seen_clock_scratch;
    uint64_t seen_bw_scratch;
    uint32_t seen_crop_x;
    uint32_t seen_crop_y;
    uint32_t seen_crop_w;
    uint32_t seen_crop_h;
    uint32_t crop_cmds_seen;
    uint32_t prop_writes_seen;
    uint32_t last_prop_id;
    int32_t  last_prop_val;
    uint32_t sync_for_device_hits;
    uint32_t sync_for_cpu_hits;
    void    *last_sync_dev_ptr;
    size_t   last_sync_dev_sz;
    void    *last_sync_cpu_ptr;
    size_t   last_sync_cpu_sz;
    uint32_t dart_tlb_timeout_mask;
    uint32_t freed_live_ttbr_hits;
} cisp_mock_hw_t;

static bool cisp_mock_alloc_dma(void *vctx, size_t size, void **virt_out, uint64_t *pa_out)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    void *p;
    if (size == 0u) {
        return false;
    }
    p = calloc(1u, size);
    if (p == NULL) {
        return false;
    }
    for (size_t i = 0u; i < 256u; ++i) {
        if (!m->allocs[i].in_use) {
            m->allocs[i].in_use = true;
            m->allocs[i].ptr    = p;
            m->allocs[i].pa     = m->next_pa;
            m->allocs[i].size   = size;
            m->next_pa += ((uint64_t)size + APPLE_ISP_PAGE_SIZE - 1ULL) & ~APPLE_ISP_PAGE_MASK;
            m->active_allocs++;
            *virt_out = p;
            *pa_out   = m->allocs[i].pa;
            return true;
        }
    }
    free(p);
    return false;
}

static void cisp_mock_free_dma(void *vctx, void *virt, uint64_t pa, size_t size)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    (void)size;
    for (uint32_t d = 0u; d < 3u; ++d) {
        if ((m->dart_ttbr[d] & APPLE_DART_T8110_TTBR_VALID) != 0u) {
            uint64_t ttbr_pa = ((uint64_t)((m->dart_ttbr[d] >> APPLE_DART_T8110_TTBR_ADDR_SHIFT) &
                                           0x0FFFFFFFu)) << APPLE_ISP_PAGE_SHIFT;
            if (ttbr_pa == pa) {
                m->freed_live_ttbr_hits++;
            }
        }
    }
    for (size_t i = 0u; i < 256u; ++i) {
        if (m->allocs[i].in_use && m->allocs[i].ptr == virt) {
            free(m->allocs[i].ptr);
            memset(&m->allocs[i], 0, sizeof(m->allocs[i]));
            m->active_allocs--;
            return;
        }
    }
    CHECK(false); /* Double-free or unknown pointer! */
}

static void cisp_mock_barrier(void *vctx)
{
    (void)vctx;
}

static void cisp_mock_sync_for_device(void *vctx, void *virt, size_t size)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    if (m != NULL && virt != NULL && size > 0u) {
        m->sync_for_device_hits++;
        m->last_sync_dev_ptr = virt;
        m->last_sync_dev_sz  = size;
    }
}

static void cisp_mock_sync_for_cpu(void *vctx, void *virt, size_t size)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    if (m != NULL && virt != NULL && size > 0u) {
        m->sync_for_cpu_hits++;
        m->last_sync_cpu_ptr = virt;
        m->last_sync_cpu_sz  = size;
    }
}

static uint64_t cisp_mock_time_us(void *vctx)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    m->clock_us += 33333ULL;
    return m->clock_us;
}

static void cisp_mock_on_log(void *vctx, const char *msg, size_t len)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    if (msg != NULL && len > 0u) {
        m->log_cb_hits++;
    }
}

static void cisp_mock_on_frame(void *vctx, uint32_t slot, uint32_t seq,
                               uint64_t ts, bool err)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    (void)slot;
    (void)seq;
    (void)ts;
    if (!err) {
        m->frame_cb_hits++;
    }
}

static void *cisp_mock_iova_to_host(cisp_mock_hw_t *m, uint64_t iova)
{
    uint64_t pa = 0ULL;
    if (m->cisp_ref == NULL ||
        apple_isp_mdart_walk(&m->cisp_ref->mdart, iova, &pa) != APPLE_ISP_OK) {
        return NULL;
    }
    for (size_t i = 0u; i < 256u; ++i) {
        if (m->allocs[i].in_use && pa >= m->allocs[i].pa &&
            pa < m->allocs[i].pa + m->allocs[i].size) {
            return ((uint8_t *)m->allocs[i].ptr) + (size_t)(pa - m->allocs[i].pa);
        }
    }
    return NULL;
}

static void cisp_mock_push_t2h(apple_isp_cisp_chan_t *ch, uint32_t slot,
                               uint64_t a0, uint64_t a1, uint64_t a2)
{
    apple_isp_cisp_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.arg0 = a0;
    msg.arg1 = a1;
    msg.arg2 = a2;
    memcpy(ch->virt + ((size_t)slot * ISP_CISP_IPC_MSG_SIZE), &msg, sizeof(msg));
}

static void cisp_mock_handle_doorbell(cisp_mock_hw_t *m, uint32_t doorbell)
{
    apple_isp_cisp_t *cisp = m->cisp_ref;
    if (cisp == NULL || !cisp->ipc_surf.allocated) {
        return;
    }

    /* Check IO command channel */
    if (cisp->idx_io >= 0 && (doorbell & cisp->chans[cisp->idx_io].doorbell) != 0u) {
        apple_isp_cisp_chan_t *io = &cisp->chans[cisp->idx_io];
        apple_isp_cisp_msg_t req;
        uint8_t *cmd_buf;
        uint64_t opcode_raw = 0ULL;
        uint32_t op;

        memcpy(&req, io->virt + ((size_t)io->cursor * ISP_CISP_IPC_MSG_SIZE), sizeof(req));
        if ((req.arg0 & ISP_CISP_IPC_FLAG_ACK) == 0ULL) {
            cmd_buf = (uint8_t *)cisp_mock_iova_to_host(m, req.arg0);
            CHECK(cmd_buf != NULL);
            memcpy(&opcode_raw, cmd_buf, sizeof(opcode_raw));
            op = (uint32_t)(opcode_raw >> 32u);
            if (m->cmd_count < 64u) {
                m->cmds_seen[m->cmd_count++] = op;
            }

            if (op == CISP_OP_SET_ISP_PMU_BASE) {
                cisp_cmd_set_pmu_base_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                m->seen_pmu_base = a.pmu_base;
            } else if (op == CISP_OP_SET_DSID_CLR_REG_BASE) {
                cisp_cmd_set_dsid_base_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                m->seen_dsid_base = a.dsid_clr_base;
            } else if (op == CISP_OP_PMP_CTRL_SET) {
                cisp_cmd_pmp_ctrl_set_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                m->seen_clock_scratch = a.clock_scratch;
                m->seen_bw_scratch    = a.bandwidth_scratch;
            } else if (op == CISP_OP_START && !m->sm_sent_log_and_misc) {
                /* Simulate real T8112 FW issuing SHAREDMALLOC("LOG" & "MISC" 0xC000) during START */
                apple_isp_cisp_chan_t *sm = &cisp->chans[cisp->idx_sm];
                cisp_mock_push_t2h(sm, 0u, 0ULL, 0x4000ULL, 0x4C4F47ULL);           /* "LOG" */
                cisp_mock_push_t2h(sm, 1u, 0ULL, ISP_CISP_BT_SURF_SIZE, 0x4D495343ULL); /* "MISC" */
                m->sm_sent_log_and_misc = true;
            } else if (op == CISP_OP_CONFIG_GET) {
                cisp_cmd_config_get_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                a.timestamp_freq = 24000000u;
                a.num_channels   = 1u;
                memcpy(cmd_buf, &a, sizeof(a));
            } else if (op == CISP_OP_CH_INFO_GET) {
                cisp_cmd_ch_info_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                a.version        = ISP_CISP_SENSOR_IMX558;
                a.num_presets    = 2u;
                a.timestamp_freq = 24000000u;
                memcpy(a.module_sn, "J413IMX558TEST001\0\0\0", 20u);
                memcpy(cmd_buf, &a, sizeof(a));
            } else if (op == CISP_OP_CH_SET_FILE_LOAD) {
                cisp_cmd_ch_set_file_load64_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                m->seen_setfile_sz = a.size;
            } else if (op == CISP_OP_CH_OUTPUT_CONFIG_SET ||
                       op == CISP_OP_CH_OUTPUT_CONFIG_SCL1_SET) {
                cisp_cmd_ch_output_config_set_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                m->seen_out_w = a.width;
                m->seen_out_h = a.height;
            } else if (op == CISP_OP_CH_CROP_SET || op == CISP_OP_CH_CROP_SCL1_SET) {
                cisp_cmd_ch_crop_set_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                m->seen_crop_x = a.x1;
                m->seen_crop_y = a.y1;
                m->seen_crop_w = a.x2;
                m->seen_crop_h = a.y2;
                m->crop_cmds_seen++;
            } else if (op == CISP_OP_CH_PROPERTY_WRITE) {
                cisp_cmd_ch_property_t a;
                memcpy(&a, cmd_buf, sizeof(a));
                m->prop_writes_seen++;
                m->last_prop_id  = a.prop_id;
                m->last_prop_val = a.value;
            } else if (op == CISP_OP_CH_START) {
                m->ch_started++;
                /* Emit a TERMINAL log message using allocated log_surf */
                if (!m->tm_sent_hello && cisp->log_surf != NULL && cisp->idx_tm >= 0) {
                    const char *hello = "ISPASC: IMX558 stream online\n";
                    memcpy(cisp->log_surf->virt, hello, strlen(hello));
                    cisp_mock_push_t2h(&cisp->chans[cisp->idx_tm], 0u,
                                       cisp->log_surf->iova, strlen(hello), 0ULL);
                    m->tm_sent_hello = true;
                }
            } else if (op == CISP_OP_CH_STOP) {
                m->ch_stopped++;
            } else if (op == CISP_OP_CH_BUFFER_RETURN) {
                m->ch_buf_returned++;
            } else if (op == CISP_OP_SUSPEND) {
                m->gpio[0] = ISP_CISP_BOOT_MAGIC_FW_READY;
            }

            /* ACK the IO command */
            req.arg0 |= ISP_CISP_IPC_FLAG_ACK;
            memcpy(io->virt + ((size_t)io->cursor * ISP_CISP_IPC_MSG_SIZE), &req, sizeof(req));
            m->mbox_irq_status |= io->doorbell;
        }
    }

    /* Check BUF_H2T submission channel */
    if (cisp->idx_bh >= 0 && (doorbell & cisp->chans[cisp->idx_bh].doorbell) != 0u) {
        apple_isp_cisp_chan_t *bh = &cisp->chans[cisp->idx_bh];
        apple_isp_cisp_msg_t req;
        uint8_t *bl_raw;
        apple_isp_cisp_buflist_hdr_t hdr;

        memcpy(&req, bh->virt + ((size_t)bh->cursor * ISP_CISP_IPC_MSG_SIZE), sizeof(req));
        if ((req.arg0 & ISP_CISP_IPC_FLAG_ACK) == 0ULL) {
            bl_raw = (uint8_t *)cisp_mock_iova_to_host(m, req.arg0);
            CHECK(bl_raw != NULL);
            memcpy(&hdr, bl_raw, sizeof(hdr));
            m->seen_buflist_count = (uint32_t)hdr.num_buffers;
            m->last_submitted_frame_count = 0u;
            for (uint64_t i = 0ULL; i < hdr.num_buffers; ++i) {
                apple_isp_cisp_buflist_entry_t ent;
                memcpy(&ent, bl_raw + sizeof(hdr) + ((size_t)i * sizeof(ent)), sizeof(ent));
                if ((ent.pool_type == CISP_POOL_RENDERED ||
                     ent.pool_type == CISP_POOL_RENDERED_SCL1) &&
                    m->last_submitted_frame_count < 8u) {
                    m->last_submitted_frame_iovas[m->last_submitted_frame_count++] = ent.iovas[0];
                }
            }
            req.arg0 |= ISP_CISP_IPC_FLAG_ACK;
            memcpy(bh->virt + ((size_t)bh->cursor * ISP_CISP_IPC_MSG_SIZE), &req, sizeof(req));
            m->mbox_irq_status |= bh->doorbell;
        }
    }
}

static uint32_t cisp_mock_r32(void *vctx, uint32_t bank, uint32_t off)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    if (m->dead_all_ones) {
        return 0xFFFFFFFFu;
    }
    if (bank == APPLE_ISP_BANK_ISP) {
        if (off == ISP_CISP_COPROC_ASC_VERSION) {
            if (m->is_m4) {
                uint32_t m4_ps = (m->pmgr_sub[0] & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
                if (m4_ps != ISP_CISP_PMGR_PS_ACTIVE) {
                    m->unpowered_asc_reads++;
                    return 0xFFFFFFFFu;
                }
                return m->asc_version;
            }
            /* Enforce live T8112 silicon rule: reading 0x22B800000 while ps_rmx1,
             * ps_isp_sys, or ps_isp_fe (0x4018 == pmgr_sub[3]) is power-gated causes
             * a hardware Synchronous External Abort (ESR_EL2=0x92000010)! */
            uint32_t rmx_ps = (m->pmgr_rmx1 & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
            uint32_t sys_ps = (m->pmgr_isp_sys & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
            uint32_t fe_ps  = (m->pmgr_sub[3] & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
            if (rmx_ps != ISP_CISP_PMGR_PS_ACTIVE ||
                sys_ps != ISP_CISP_PMGR_PS_ACTIVE ||
                fe_ps  != ISP_CISP_PMGR_PS_ACTIVE) {
                m->unpowered_asc_reads++;
                return 0xFFFFFFFFu;
            }
            return m->asc_version;
        }
        if (off == ISP_CISP_COPROC_STATUS)      return m->coproc_status;
        if (off == ISP_CISP_COPROC_CONTROL)     return m->coproc_control;
        return 0u;
    }
    if (bank == APPLE_ISP_BANK_AUX) {
        if (off == ISP_CISP_PMGR_T8112_RMX1)    return m->pmgr_rmx1;
        if (off == ISP_CISP_PMGR_T8112_ISP_SYS) return m->pmgr_isp_sys;
        if (off >= 0x4000u && off <= 0x4060u && ((off - 0x4000u) % 8u) == 0u) {
            return m->pmgr_sub[(off - 0x4000u) / 8u];
        }
        return 0u;
    }
    if (bank == APPLE_ISP_BANK_CISP_MBOX) {
        if (off == ISP_CISP_MBOX_IRQ_INTERRUPT) return m->mbox_irq_status;
        if (off == ISP_CISP_MBOX_IRQ_ENABLE || off == ISP_CISP_MBOX_IRQ_ENABLE_M3) {
            return m->mbox_irq_enable;
        }
        if (off >= ISP_CISP_GPIO_0 && off <= ISP_CISP_GPIO_7) {
            return m->gpio[(off - ISP_CISP_GPIO_0) / 4u];
        }
        if (off == ISP_CISP_GPIO_CLOCK_EN) return m->gpio_clock_en;
        return 0u;
    }
    if (bank == APPLE_ISP_BANK_DART || bank == APPLE_ISP_BANK_DART1 || bank == APPLE_ISP_BANK_DART2) {
        uint32_t d = (bank == APPLE_ISP_BANK_DART) ? 0u : (bank == APPLE_ISP_BANK_DART1 ? 1u : 2u);
        if (off == APPLE_DART_T8110_PROTECT) return m->dart_protect[d];
        if (off == APPLE_DART_T8110_TLB_OP) {
            return ((m->dart_tlb_timeout_mask & (1u << d)) != 0u) ? APPLE_DART_T8110_TLB_OP_BUSY : 0u;
        }
        return 0u;
    }
    return 0u;
}

static void cisp_mock_w32(void *vctx, uint32_t bank, uint32_t off, uint32_t val)
{
    cisp_mock_hw_t *m = (cisp_mock_hw_t *)vctx;
    if (m->dead_all_ones) {
        return;
    }
    if (bank == APPLE_ISP_BANK_AUX) {
        uint32_t target = val & ISP_CISP_PMGR_PS_TARGET_MASK;
        uint32_t next = (val & ~ISP_CISP_PMGR_PS_ACTUAL_MASK) |
                        (target << ISP_CISP_PMGR_PS_ACTUAL_SHIFT);
        if (off == ISP_CISP_PMGR_T8112_RMX1) {
            m->pmgr_rmx1 = next;
        } else if (off == ISP_CISP_PMGR_T8112_ISP_SYS) {
            m->pmgr_isp_sys = next;
        } else if (off >= 0x4000u && off <= 0x4060u && ((off - 0x4000u) % 8u) == 0u) {
            uint32_t idx = (off - 0x4000u) / 8u;
            if (idx == 1u && (val & ISP_CISP_PMGR_RESET) != 0u) m->pmgr_set1_reset_seen++;
            if (idx == 2u && (val & ISP_CISP_PMGR_RESET) != 0u) m->pmgr_set2_reset_seen++;
            m->pmgr_sub[idx] = next;
        }
        return;
    }
    if (bank == APPLE_ISP_BANK_DART || bank == APPLE_ISP_BANK_DART1 || bank == APPLE_ISP_BANK_DART2) {
        uint32_t d = (bank == APPLE_ISP_BANK_DART) ? 0u : (bank == APPLE_ISP_BANK_DART1 ? 1u : 2u);
        if (off == APPLE_DART_T8110_ENABLE_STREAMS)  m->dart_enable[d] |= val;
        if (off == APPLE_DART_T8110_DISABLE_STREAMS) m->dart_enable[d] &= ~val;
        if (off == APPLE_DART_T8110_TCR_BASE)        m->dart_tcr[d] = val;
        if (off == APPLE_DART_T8110_TTBR_BASE)       m->dart_ttbr[d] = val;
        if (off == APPLE_DART_T8110_TLB_OP)          m->dart_tlb_flushes[d]++;
        return;
    }
    if (bank == APPLE_ISP_BANK_ISP) {
        if (off == ISP_CISP_COPROC_CONTROL) {
            m->coproc_control = val;
            if (val == 0x10u && !m->stall_stage1) {
                /* Stage 1 FW ready: advertise 7 IPC channels, args_offset=0x100, extra=0x20000 */
                m->gpio[0] = 7u;
                m->gpio[1] = 0x100u;
                m->gpio[3] = 0x20000u;
                m->gpio[7] = ISP_CISP_BOOT_MAGIC_FW_READY;
            }
        }
        return;
    }
    if (bank == APPLE_ISP_BANK_CISP_MBOX) {
        if (off == ISP_CISP_MBOX_IRQ_ENABLE || off == ISP_CISP_MBOX_IRQ_ENABLE_M3) {
            m->mbox_irq_enable = val;
        } else if (off == ISP_CISP_GPIO_CLOCK_EN) {
            m->gpio_clock_en = val;
        } else if (off == ISP_CISP_MBOX2_IRQ_ACK) {
            m->mbox_irq_status &= ~val;
            m->mbox2_ack_count++;
        } else if (off == ISP_CISP_MBOX2_IRQ_DOORBELL) {
            m->mbox2_doorbell_count++;
            cisp_mock_handle_doorbell(m, val);
        } else if (off >= ISP_CISP_GPIO_0 && off <= ISP_CISP_GPIO_7) {
            uint32_t idx = (off - ISP_CISP_GPIO_0) / 4u;
            m->gpio[idx] = val;

            /* Stage 2 handshake: host wrote 0xF7FBDFF9 to GPIO_7 */
            if (idx == 7u && val == ISP_CISP_BOOT_MAGIC_HOST_GO && !m->stall_stage2 &&
                m->cisp_ref != NULL) {
                uint64_t args_iova = (uint64_t)m->gpio[0] | ((uint64_t)m->gpio[1] << 32u);
                uint8_t *args_p = (uint8_t *)cisp_mock_iova_to_host(m, args_iova);
                CHECK(args_p != NULL);
                memcpy(&m->captured_bootargs, args_p, sizeof(m->captured_bootargs));
                m->bootargs_ok = ((m->captured_bootargs.platform_id == 14u ||
                                   m->captured_bootargs.platform_id == ISP_CISP_PLATFORM_ID_T8132 ||
                                   m->captured_bootargs.platform_id == ISP_CISP_PLATFORM_ID_T6041) &&
                                  m->captured_bootargs.ipc_size == ISP_CISP_IPC_SURF_SIZE);

                /* Populate 7 isp_chan_desc entries at ipc_surf + 0x4000, rings at +0x5000.. */
                {
                    static const char *const names[7] = {
                        "TERMINAL", "IO", "DEBUG", "BUF_H2T", "BUF_T2H", "SHAREDMALLOC", "IO_T2H"
                    };
                    static const uint32_t types[7] = {
                        ISP_CISP_IPC_CHAN_REPORT, ISP_CISP_IPC_CHAN_CMD, ISP_CISP_IPC_CHAN_REPORT,
                        ISP_CISP_IPC_CHAN_CMD, ISP_CISP_IPC_CHAN_REPORT, ISP_CISP_IPC_CHAN_REPLY,
                        ISP_CISP_IPC_CHAN_REPORT
                    };
                    uint64_t tbl_iova = m->cisp_ref->ipc_surf.iova + 0x4000ULL;
                    uint8_t *tbl_p    = ((uint8_t *)m->cisp_ref->ipc_surf.virt) + 0x4000u;

                    for (uint32_t c = 0u; c < 7u; ++c) {
                        apple_isp_cisp_chan_desc_t d;
                        uint64_t ring_off = 0x5000ULL + ((uint64_t)c * 0x1000ULL);
                        memset(&d, 0, sizeof(d));
                        memcpy(d.name, names[c], strlen(names[c]) + 1u);
                        d.type = types[c];
                        d.src  = c;
                        d.num  = 16u;
                        d.iova = m->cisp_ref->ipc_surf.iova + ring_off;
                        memcpy(tbl_p + ((size_t)c * sizeof(d)), &d, sizeof(d));

                        /* Pre-mark T2H report/reply rings with ACK so rx_done=true initially */
                        if (d.type != ISP_CISP_IPC_CHAN_CMD) {
                            uint8_t *rp = ((uint8_t *)m->cisp_ref->ipc_surf.virt) + (size_t)ring_off;
                            for (uint32_t s = 0u; s < d.num; ++s) {
                                apple_isp_cisp_msg_t init_m;
                                memset(&init_m, 0, sizeof(init_m));
                                init_m.arg0 = ISP_CISP_IPC_FLAG_ACK;
                                memcpy(rp + ((size_t)s * ISP_CISP_IPC_MSG_SIZE), &init_m, sizeof(init_m));
                            }
                        }
                    }
                    m->gpio[0] = (uint32_t)(tbl_iova & 0xFFFFFFFFULL);
                    m->gpio[1] = (uint32_t)(tbl_iova >> 32u);
                    m->gpio[7] = ISP_CISP_BOOT_MAGIC_FW_READY;
                }
            }

            /* Stage 3 handshake: host wrote 0x08042006 to GPIO_3 */
            if (idx == 3u && val == ISP_CISP_BOOT_MAGIC_FW_READY && !m->stall_stage3) {
                m->gpio[3] = 0u;
            }
        }
    }
}

static void cisp_mock_udelay(void *vctx, uint32_t us)
{
    (void)vctx;
    (void)us;
}

static apple_isp_el2_cam_info_t cisp_make_live_m2_el2_info(void)
{
    apple_isp_el2_cam_info_t info;
    memset(&info, 0, sizeof(info));
    info.magic       = APPLE_ISP_EL2_CAM_INFO_MAGIC;
    info.version     = APPLE_ISP_EL2_CAM_INFO_VER;
    info.flags       = APPLE_ISP_EL2_FLAG_FW_LOADED | APPLE_ISP_EL2_FLAG_DAPF_INIT;
    info.platform_id = 14u; /* Mac14,2 J413 sensor-type = 0xe */
    /* Live M2 ADT /arm-io/isp segment-ranges + m1n1 cached heap */
    info.seg0_phys   = 0x000800A04000ULL;
    info.seg0_iova   = 0x000000000000ULL;
    info.seg0_size   = 0x000000A6C000ULL;
    info.seg1_phys   = 0x000801A94000ULL;
    info.seg1_iova   = 0x000000A6C000ULL;
    info.seg1_size   = 0x000000430000ULL;
    info.heap_phys   = 0x000BDE404000ULL;
    info.heap_iova   = 0x000000E9C000ULL;
    info.heap_size   = 0x000000164000ULL;
    info.heap_top    = 0x000001000000ULL;
    info.vm_size     = ISP_CISP_DEFAULT_VM_SIZE;
    info.dart_count  = 3u;
    return info;
}

static void test_cisp_mdart2_three_darts(void)
{
    cisp_mock_hw_t m;
    apple_isp_mmio_ops_t mmio;
    apple_isp_cisp_dma_ops_t dma;
    apple_isp_mdart_t mdart;
    apple_isp_el2_cam_info_t info = cisp_make_live_m2_el2_info();
    uint64_t iova_a = 0ULL, iova_b = 0ULL, iova_c = 0ULL, pa = 0ULL;

    memset(&m, 0, sizeof(m));
    m.next_pa = 0x000810000000ULL;
    m.dart_protect[1] = APPLE_DART_T8110_PROTECT_TTBR_TCR; /* Lock DART1 TTBR/TCR */

    memset(&mmio, 0, sizeof(mmio));
    mmio.ctx     = &m;
    mmio.read32  = cisp_mock_r32;
    mmio.write32 = cisp_mock_w32;
    mmio.udelay  = cisp_mock_udelay;

    memset(&dma, 0, sizeof(dma));
    dma.ctx       = &m;
    dma.alloc_dma = cisp_mock_alloc_dma;
    dma.free_dma  = cisp_mock_free_dma;
    dma.wmb       = cisp_mock_barrier;
    dma.rmb       = cisp_mock_barrier;

    CHECK(apple_isp_el2_cam_info_valid(&info));
    CHECK(apple_isp_mdart_init(&mdart, &mmio, &dma, APPLE_ISP_MDART_MASK_ALL_T8112,
                               0u, info.heap_top, info.vm_size) == APPLE_ISP_OK);

    /* Map fixed M2 firmware segments __TEXT, __DATA, Heap */
    CHECK(apple_isp_mdart_map_fixed(&mdart, info.seg0_iova, info.seg0_phys,
                                    info.seg0_size, APPLE_DART_PROT_RW) == APPLE_ISP_OK);
    CHECK(apple_isp_mdart_map_fixed(&mdart, info.seg1_iova, info.seg1_phys,
                                    info.seg1_size, APPLE_DART_PROT_RW) == APPLE_ISP_OK);
    CHECK(apple_isp_mdart_map_fixed(&mdart, info.heap_iova, info.heap_phys,
                                    info.heap_size, APPLE_DART_PROT_RW) == APPLE_ISP_OK);

    /* Fail-closed when ANY bank has PROTECT_TTBR_TCR locked (cannot install dynamic root) */
    CHECK(apple_isp_mdart_activate(&mdart) == APPLE_ISP_ERR_STATE);
    CHECK(!mdart.activated);
    CHECK(mdart.locked_mask == APPLE_ISP_MDART_MASK_DART1);
    CHECK(m.dart_enable[0] == 0u && m.dart_enable[1] == 0u && m.dart_enable[2] == 0u);
    CHECK(m.dart_tcr[0] == 0u && m.dart_tcr[1] == 0u && m.dart_tcr[2] == 0u);
    CHECK(m.dart_ttbr[0] == 0u && m.dart_ttbr[1] == 0u && m.dart_ttbr[2] == 0u);
    CHECK(m.dart_tlb_flushes[0] == 0u && m.dart_tlb_flushes[1] == 0u && m.dart_tlb_flushes[2] == 0u);

    /* Unlock DART1 and activate all 3 banks cleanly */
    m.dart_protect[1] = 0u;
    CHECK(apple_isp_mdart_activate(&mdart) == APPLE_ISP_OK);
    CHECK(mdart.activated && mdart.locked_mask == 0u);
    CHECK(m.dart_enable[0] == 1u && m.dart_enable[1] == 1u && m.dart_enable[2] == 1u);
    CHECK(m.dart_tcr[0] == APPLE_DART_T8110_TCR_TRANSLATE_EN);
    CHECK(m.dart_tcr[1] == APPLE_DART_T8110_TCR_TRANSLATE_EN);
    CHECK(m.dart_tcr[2] == APPLE_DART_T8110_TCR_TRANSLATE_EN);
    CHECK(m.dart_tlb_flushes[0] == 1u && m.dart_tlb_flushes[1] == 1u && m.dart_tlb_flushes[2] == 1u);

    /* Walk fixed firmware segments via real 2-level L1->L2 page tables */
    CHECK(apple_isp_mdart_walk(&mdart, 0x000000001234ULL, &pa) == APPLE_ISP_OK &&
          pa == info.seg0_phys + 0x1234ULL);
    CHECK(apple_isp_mdart_walk(&mdart, info.seg1_iova + 0x4000ULL, &pa) == APPLE_ISP_OK &&
          pa == info.seg1_phys + 0x4000ULL);
    CHECK(apple_isp_mdart_walk(&mdart, info.heap_iova + 0x160000ULL, &pa) == APPLE_ISP_OK &&
          pa == info.heap_phys + 0x160000ULL);

    /* Dynamic bottom-up allocation crossing the 32 MiB L2 boundary (spawns L2[1]!) */
    CHECK(apple_isp_mdart_map_alloc(&mdart, 0x000C10000000ULL, 18u * 1024u * 1024u,
                                    APPLE_DART_PROT_RW, &iova_a) == APPLE_ISP_OK);
    CHECK(iova_a == info.heap_top);
    CHECK(mdart.l2_count == 2u); /* L2[0] (0..32M) + L2[1] (32M..64M) */
    CHECK(apple_isp_mdart_walk(&mdart, 0x02000000ULL + 0x234ULL, &pa) == APPLE_ISP_OK &&
          pa == 0x000C10000000ULL + (0x02000000ULL - info.heap_top) + 0x234ULL);

    /* Test unmap & bottom-up slot reuse */
    CHECK(apple_isp_mdart_map_alloc(&mdart, 0x010012340000ULL, 0x40000ULL,
                                    APPLE_DART_PROT_RW, &iova_b) == APPLE_ISP_OK);
    CHECK(apple_isp_mdart_unmap(&mdart, iova_a) == APPLE_ISP_OK);
    CHECK(apple_isp_mdart_walk(&mdart, iova_a, &pa) == APPLE_ISP_ERR_BOUNDS);
    CHECK(apple_isp_mdart_map_alloc(&mdart, 0x0FFF12340000ULL, 0x80000ULL,
                                    APPLE_DART_PROT_RW, &iova_c) == APPLE_ISP_OK);
    CHECK(iova_c == info.heap_top);
    CHECK(apple_isp_mdart_walk(&mdart, iova_c + 0x4000ULL, &pa) == APPLE_ISP_OK &&
          pa == 0x0FFF12344000ULL);

    apple_isp_mdart_destroy(&mdart);
    CHECK(m.active_allocs == 0u);
    CHECK(m.freed_live_ttbr_hits == 0u);
    CHECK(m.dart_ttbr[0] == 0u && m.dart_ttbr[1] == 0u && m.dart_ttbr[2] == 0u);
    CHECK(m.dart_tcr[0] == 0u && m.dart_tcr[1] == 0u && m.dart_tcr[2] == 0u);
    CHECK(m.dart_enable[0] == 0u && m.dart_enable[1] == 0u && m.dart_enable[2] == 0u);
    printf("[PASS] test_cisp_mdart2_three_darts (3x T8110 DARTs, 2-level L1->L2 walk, fail-closed PROTECT lock, 44-bit PA)\n");
}

static void test_cisp_t8112_full_live_mock_stream(void)
{
    cisp_mock_hw_t m;
    apple_isp_mmio_ops_t mmio;
    apple_isp_cisp_dma_ops_t dma;
    apple_isp_cisp_t cisp;
    apple_isp_el2_cam_info_t info = cisp_make_live_m2_el2_info();
    uint8_t *fake_setfile;
    uint8_t *yuy2_out;

    memset(&m, 0, sizeof(m));
    m.asc_version   = 0x000C1090u;
    m.coproc_status = ISP_CISP_COPROC_IN_WFI;
    m.next_pa       = 0x000820000000ULL;
    m.cisp_ref      = &cisp;

    memset(&mmio, 0, sizeof(mmio));
    mmio.ctx     = &m;
    mmio.read32  = cisp_mock_r32;
    mmio.write32 = cisp_mock_w32;
    mmio.udelay  = cisp_mock_udelay;

    memset(&dma, 0, sizeof(dma));
    dma.ctx       = &m;
    dma.alloc_dma = cisp_mock_alloc_dma;
    dma.free_dma  = cisp_mock_free_dma;
    dma.wmb       = cisp_mock_barrier;
    dma.rmb       = cisp_mock_barrier;
    dma.time_us   = cisp_mock_time_us;
    dma.on_frame  = cisp_mock_on_frame;
    dma.on_log    = cisp_mock_on_log;

    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8112, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) == APPLE_ISP_OK);
    CHECK(cisp.stage == APPLE_ISP_STAGE_DART_READY);
    CHECK(m.unpowered_asc_reads == 0u);
    CHECK(cisp.asc_version == 0x000C1090u);
    /* Verify ps_isp_fe (0x4018 == pmgr_sub[3]) was restored back to PWRGATE after probe */
    CHECK(((m.pmgr_sub[3] & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT) == 0u);

    /* Attach valid J413 IMX558 calibration setfile (BE magic 0x19210106, size 0xAD40) */
    fake_setfile = (uint8_t *)calloc(1u, ISP_CISP_SETFILE_J413_SIZE);
    CHECK(fake_setfile != NULL);
    fake_setfile[0] = 0x19u;
    fake_setfile[1] = 0x21u;
    fake_setfile[2] = 0x01u;
    fake_setfile[3] = 0x06u;
    CHECK(apple_isp_cisp_set_calibration(&cisp, fake_setfile, ISP_CISP_SETFILE_J413_SIZE) ==
          APPLE_ISP_OK);

    /* Full boot + IMX558 detection + 1920x1080 capture start */
    CHECK(apple_isp_cisp_start_streaming(&cisp, 1920u, 1080u, 4u) == APPLE_ISP_OK);
    CHECK(cisp.stage == APPLE_ISP_STAGE_STREAMING);
    CHECK(cisp.fw_booted && cisp.streaming && cisp.pds_active);
    CHECK(m.bootargs_ok);
    CHECK(m.captured_bootargs.shared_base == cisp.el2_info.heap_top);
    CHECK(m.captured_bootargs.shared_size == 0x0F000000ULL);
    CHECK(m.captured_bootargs.unk_iova1 != 0u); /* M2 <4 GiB IOVA populates 32-bit field */
    CHECK(m.seen_pmu_base == 0x23B704000ULL);
    CHECK(m.seen_dsid_base == 0x200F14000ULL);
    CHECK(cisp.sensor_version == ISP_CISP_SENSOR_IMX558);
    CHECK(strcmp(cisp.module_sn, "J413IMX558TEST001") == 0);
    CHECK(cisp.setfile_loaded && m.seen_setfile_sz == ISP_CISP_SETFILE_J413_SIZE);
    CHECK(m.seen_out_w == 1920u && m.seen_out_h == 1080u);
    CHECK(cisp.log_surf != NULL && cisp.bt_surf != NULL);
    CHECK(m.seen_buflist_count == ISP_CISP_META_BUF_COUNT + 4u);
    CHECK(m.last_submitted_frame_count == 4u);
    CHECK(m.ch_started == 1u);

    /* Simulate 3 live 1920x1080 NV12 hardware frames delivered via IRQ + BUF_T2H */
    for (uint32_t f = 0u; f < 3u; ++f) {
        uint64_t frame_iova = m.last_submitted_frame_iovas[f];
        uint8_t *frame_p    = (uint8_t *)cisp_mock_iova_to_host(&m, frame_iova);
        uint8_t *bt_p       = (uint8_t *)cisp.bt_surf->virt;
        apple_isp_cisp_buflist_hdr_t hdr;
        apple_isp_cisp_buflist_entry_t ent[2];
        int32_t slot_idx;
        uint32_t seq = 0u;
        uint64_t ts  = 0ULL;
        bool err     = true;

        CHECK(frame_p != NULL && bt_p != NULL);
        /* Paint distinct NV12 Y/UV pattern for frame f */
        memset(frame_p, (int)(0x40u + f * 0x20u), 1920u * 1080u);
        memset(frame_p + (1920u * 1080u), 0x80, 1920u * 540u);

        memset(&hdr, 0, sizeof(hdr));
        memset(ent, 0, sizeof(ent));
        hdr.type        = 1ULL;
        hdr.num_buffers = 2ULL;
        ent[0].pool_type  = CISP_POOL_META;
        ent[0].num_planes = 1u;
        ent[0].iovas[0]   = cisp.meta_surfs[f].iova;
        ent[1].pool_type  = CISP_POOL_RENDERED;
        ent[1].num_planes = 2u;
        ent[1].iovas[0]   = frame_iova;
        memcpy(bt_p, &hdr, sizeof(hdr));
        memcpy(bt_p + sizeof(hdr), ent, sizeof(ent));

        cisp_mock_push_t2h(&cisp.chans[cisp.idx_bt], f,
                           cisp.bt_surf->iova,
                           sizeof(hdr) + sizeof(ent),
                           ISP_CISP_BUFEXC_FLAG_RENDER);
        m.mbox_irq_status = cisp.chans[cisp.idx_bt].doorbell;

        CHECK(apple_isp_cisp_isr(&cisp));
        CHECK(m.mbox_irq_status == 0u);
        CHECK(apple_isp_cisp_service_t2h(&cisp) == APPLE_ISP_OK);

        slot_idx = apple_isp_cisp_pop_completed_frame(&cisp, &seq, &ts, &err);
        CHECK(slot_idx == (int32_t)f && seq == (f + 1u) && ts > 0ULL && !err);
        CHECK(((uint8_t *)cisp.slots[slot_idx].surf.virt)[0] == (uint8_t)(0x40u + f * 0x20u));
        CHECK(!cisp.meta_surfs[f].submitted);

        CHECK(apple_isp_cisp_requeue_frame(&cisp, (uint32_t)slot_idx) == APPLE_ISP_OK);
        CHECK(apple_isp_cisp_submit_buffers(&cisp) == APPLE_ISP_OK);
    }

    CHECK(cisp.frames_captured == 3u && m.frame_cb_hits == 3u && m.log_cb_hits == 1u);
    CHECK(cisp.irq_count == 3u && m.mbox2_ack_count == 3u);

    /* Verify NV12 -> YUY2 zero-FPU conversion on a captured 1280x720 slot */
    CHECK(apple_isp_cisp_stop_streaming(&cisp) == APPLE_ISP_OK);
    CHECK(m.ch_stopped == 1u && m.ch_buf_returned == 1u);
    CHECK(apple_isp_cisp_start_streaming(&cisp, 1280u, 720u, 2u) == APPLE_ISP_OK);
    CHECK(m.seen_out_w == 1280u && m.seen_out_h == 720u);

    yuy2_out = (uint8_t *)calloc(1u, 1280u * 720u * 2u);
    CHECK(yuy2_out != NULL);
    memset(cisp.slots[0].surf.virt, 0x60, 1280u * 720u);
    memset(((uint8_t *)cisp.slots[0].surf.virt) + (1280u * 720u), 0x80, 1280u * 360u);
    CHECK(apple_isp_nv12_to_yuy2((const uint8_t *)cisp.slots[0].surf.virt,
                                 ((const uint8_t *)cisp.slots[0].surf.virt) + (1280u * 720u),
                                 1280u, 1280u, 1280u, 720u,
                                 yuy2_out, 1280u * 2u, 1280u * 720u * 2u) == APPLE_ISP_OK);
    CHECK(yuy2_out[0] == 0x60u && yuy2_out[1] == 0x80u &&
          yuy2_out[2] == 0x60u && yuy2_out[3] == 0x80u);
    free(yuy2_out);

    /* Clean shutdown + full PMGR subdomain power-down + zero DMA leaks */
    CHECK(apple_isp_cisp_shutdown(&cisp) == APPLE_ISP_OK);
    CHECK(!cisp.fw_booted && !cisp.pds_active);
    CHECK(m.gpio[1] == ISP_CISP_BOOT_MAGIC_SHUTDOWN);
    CHECK(m.pmgr_set1_reset_seen >= 1u && m.pmgr_set2_reset_seen >= 1u);

    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);
    free(fake_setfile);
    printf("[PASS] test_cisp_t8112_full_live_mock_stream (14-domain PMGR, 3-stage boot, SHAREDMALLOC, IMX558, setfile, 1080p/720p BUF_T2H, shutdown)\n");
}

static void test_cisp_fail_closed_negative_paths(void)
{
    cisp_mock_hw_t m;
    apple_isp_mmio_ops_t mmio;
    apple_isp_cisp_dma_ops_t dma;
    apple_isp_cisp_t cisp;
    apple_isp_el2_cam_info_t info = cisp_make_live_m2_el2_info();

    memset(&mmio, 0, sizeof(mmio));
    mmio.ctx     = &m;
    mmio.read32  = cisp_mock_r32;
    mmio.write32 = cisp_mock_w32;
    mmio.udelay  = cisp_mock_udelay;

    memset(&dma, 0, sizeof(dma));
    dma.ctx       = &m;
    dma.alloc_dma = cisp_mock_alloc_dma;
    dma.free_dma  = cisp_mock_free_dma;
    dma.wmb       = cisp_mock_barrier;
    dma.rmb       = cisp_mock_barrier;

    /* 1. Missing CISP mbox BAR (exact live unpatched M2 ACPI state!) */
    memset(&m, 0, sizeof(m));
    m.asc_version = 0x000C1090u;
    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8112, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_DART0, true, false, &info) == APPLE_ISP_OK);
    CHECK(cisp.stage == APPLE_ISP_STAGE_NO_MBOX_BAR);
    /* Must NOT touch ISP_CISP_COPROC_ASC_VERSION (0x22B800000) before ps_isp_sys power-on */
    CHECK(cisp.asc_version == 0u);
    CHECK(apple_isp_cisp_start_streaming(&cisp, 1920u, 1080u, 4u) == APPLE_ISP_ERR_NO_HW);
    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);

    /* 2. Present mbox BAR, missing EL2 FW segment handoff */
    memset(&m, 0, sizeof(m));
    m.asc_version = 0x000C1090u;
    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8112, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_ALL_T8112, true, true, NULL) == APPLE_ISP_OK);
    CHECK(cisp.stage == APPLE_ISP_STAGE_NO_FW_SEGMENTS);
    CHECK(apple_isp_cisp_boot(&cisp) == APPLE_ISP_ERR_NO_HW);
    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);

    /* 3. Corrupt EL2 info magic rejected */
    {
        apple_isp_el2_cam_info_t bad = info;
        bad.magic = 0xDEADBEEFu;
        CHECK(!apple_isp_el2_cam_info_valid(&bad));
    }

    /* 4. Stage 1 boot timeout (bounded poll, zero hang, zero leak) */
    memset(&m, 0, sizeof(m));
    m.asc_version   = 0x000C1090u;
    m.coproc_status = ISP_CISP_COPROC_IN_WFI;
    m.next_pa       = 0x000830000000ULL;
    m.stall_stage1  = true;
    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8112, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) == APPLE_ISP_OK);
    cisp.boot_poll_limit = 5u;
    CHECK(apple_isp_cisp_boot(&cisp) == APPLE_ISP_ERR_TIMEOUT);
    CHECK(cisp.stage == APPLE_ISP_STAGE_BOOT_STAGE1_TIMEOUT);
    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);

    /* 5. Dead all-ones MMIO (0xFFFFFFFF) during init & ISR */
    memset(&m, 0, sizeof(m));
    m.dead_all_ones = true;
    m.next_pa       = 0x000840000000ULL;
    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8112, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) ==
          APPLE_ISP_ERR_NO_HW);
    CHECK(!apple_isp_cisp_isr(&cisp));
    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);

    /* 6. Corrupt BUF_T2H length / overflow rejected cleanly */
    memset(&m, 0, sizeof(m));
    m.asc_version   = 0x000C1090u;
    m.coproc_status = ISP_CISP_COPROC_IN_WFI;
    m.next_pa       = 0x000850000000ULL;
    m.cisp_ref      = &cisp;
    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8112, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) == APPLE_ISP_OK);
    CHECK(apple_isp_cisp_boot(&cisp) == APPLE_ISP_OK);
    /* Inject bogus BUF_T2H message with arg1 < header size */
    cisp_mock_push_t2h(&cisp.chans[cisp.idx_bt], 0u, cisp.bt_surf->iova, 4ULL,
                       ISP_CISP_BUFEXC_FLAG_RENDER);
    CHECK(apple_isp_cisp_service_t2h(&cisp) == APPLE_ISP_ERR_PROTO);
    /* Inject bogus BUF_T2H with out-of-bounds iova */
    cisp_mock_push_t2h(&cisp.chans[cisp.idx_bt], 0u, 0x99990000ULL, 0x80ULL,
                       ISP_CISP_BUFEXC_FLAG_RENDER);
    CHECK(apple_isp_cisp_service_t2h(&cisp) == APPLE_ISP_ERR_BOUNDS);
    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);

    printf("[PASS] test_cisp_fail_closed_negative_paths (no mbox BAR, no EL2 FW, Stage 1 timeout, 0xFFFFFFFF dead MMIO, corrupt BUF_T2H)\n");
}

/* ==========================================================================
 * Test 15: M4 (T8132/T6040/T6041) CISP HW Tables, PMGR Power-Gate Guard & Multi-DART BARs
 * ========================================================================== */

typedef struct m4_pmgr_guard_ctx {
    uint32_t pmgr_regs[16];     /* 0x4000..0x4078 stride 8 */
    bool     force_stuck_off;
    bool     force_parent_off;
    uint32_t unpowered_asc_reads;
    uint32_t asc_version;
} m4_pmgr_guard_ctx_t;

static uint32_t m4_pmgr_guard_r32(void *vctx, uint32_t bank, uint32_t off)
{
    m4_pmgr_guard_ctx_t *m = (m4_pmgr_guard_ctx_t *)vctx;
    if (bank == APPLE_ISP_BANK_AUX && off >= 0x4000u && off < 0x4080u && ((off - 0x4000u) % 8u) == 0u) {
        uint32_t idx = (off - 0x4000u) / 8u;
        uint32_t val = m->pmgr_regs[idx];
        if (m->force_parent_off) {
            val |= ISP_CISP_PMGR_PARENT_OFF;
        }
        return val;
    }
    if (bank == APPLE_ISP_BANK_ISP && off == ISP_CISP_COPROC_ASC_VERSION) {
        uint32_t actual = (m->pmgr_regs[0] & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
        if (m->force_parent_off || actual != ISP_CISP_PMGR_PS_ACTIVE) {
            m->unpowered_asc_reads++;
            return 0xFFFFFFFFu;
        }
        return m->asc_version;
    }
    if (bank == APPLE_ISP_BANK_DART || bank == APPLE_ISP_BANK_DART1 || bank == APPLE_ISP_BANK_DART2) {
        if (off == APPLE_DART_T8110_PROTECT || off == APPLE_DART_T8110_TLB_OP) {
            return 0u;
        }
    }
    return 0u;
}

static void m4_pmgr_guard_w32(void *vctx, uint32_t bank, uint32_t off, uint32_t val)
{
    m4_pmgr_guard_ctx_t *m = (m4_pmgr_guard_ctx_t *)vctx;
    if (bank == APPLE_ISP_BANK_AUX && off >= 0x4000u && off < 0x4080u && ((off - 0x4000u) % 8u) == 0u) {
        uint32_t idx = (off - 0x4000u) / 8u;
        if (m->force_stuck_off) {
            m->pmgr_regs[idx] = val & ~ISP_CISP_PMGR_PS_ACTUAL_MASK; /* Never reaches 0xF */
        } else {
            uint32_t target = val & ISP_CISP_PMGR_PS_TARGET_MASK;
            m->pmgr_regs[idx] = (val & ~ISP_CISP_PMGR_PS_ACTUAL_MASK) |
                                (target << ISP_CISP_PMGR_PS_ACTUAL_SHIFT);
        }
    }
}

static void test_m4_cisp_hw_pmgr_guard_and_multi_dart_bars(void)
{
    /* 1. Verify T8132 / T6040 / T6041 CISP HW tables do NOT fall through to T8112 */
    const apple_isp_cisp_hw_t *hw_m2   = apple_isp_cisp_get_hw(APPLE_ISP_SOC_T8112);
    const apple_isp_cisp_hw_t *hw_m4   = apple_isp_cisp_get_hw(APPLE_ISP_SOC_T8132);
    const apple_isp_cisp_hw_t *hw_m4p  = apple_isp_cisp_get_hw(APPLE_ISP_SOC_T6040);
    const apple_isp_cisp_hw_t *hw_m4m  = apple_isp_cisp_get_hw(APPLE_ISP_SOC_T6041);

    CHECK(hw_m4 != hw_m2 && hw_m4p != hw_m2 && hw_m4m != hw_m2);
    CHECK(hw_m4->soc_id == APPLE_ISP_SOC_T8132 && hw_m4->isp_base == 0x48C000000ULL);
    CHECK(hw_m4->aux_pmgr_base == 0x380700000ULL && hw_m4->pmu_base == 0x380704000ULL);
    CHECK(hw_m4->dart0_base == 0x48E8C0000ULL && hw_m4->dart1_base == 0x48E8E0000ULL &&
          hw_m4->dart2_base == 0x48E900000ULL);
    CHECK(hw_m4->dsid_count == 1u && hw_m4->dsid_clr_base0 == 0x48E914000ULL &&
          hw_m4->dsid_clr_range0 == 0x1000u);
    CHECK(hw_m4->clock_scratch == 0x380720000ULL && hw_m4->bandwidth_scratch == 0x380720008ULL);
    CHECK(hw_m4->default_platform_id == ISP_CISP_PLATFORM_ID_T8132);

    CHECK(hw_m4p->soc_id == APPLE_ISP_SOC_T6040 && hw_m4p->isp_base == 0x580000000ULL);
    CHECK(hw_m4p->aux_pmgr_base == 0x502280000ULL && hw_m4p->pmu_base == 0x502284000ULL);
    CHECK(hw_m4p->dart0_base == 0x5828C0000ULL && hw_m4p->dart1_base == 0x5828E0000ULL &&
          hw_m4p->dart2_base == 0x582900000ULL);
    CHECK(hw_m4p->dsid_count == 1u && hw_m4p->dsid_clr_base0 == 0x582914000ULL &&
          hw_m4p->dsid_clr_range0 == 0x1000u);
    CHECK(hw_m4p->clock_scratch == 0x5022A0000ULL && hw_m4p->bandwidth_scratch == 0x5022A0008ULL);

    CHECK(hw_m4m->soc_id == APPLE_ISP_SOC_T6041 && hw_m4m->isp_base == 0x580000000ULL);
    CHECK(hw_m4m->aux_pmgr_base == 0x502280000ULL && hw_m4m->pmu_base == 0x502284000ULL);
    CHECK(hw_m4m->dart0_base == 0x5828C0000ULL && hw_m4m->dart1_base == 0x5828E0000ULL &&
          hw_m4m->dart2_base == 0x582900000ULL);
    CHECK(hw_m4m->dsid_count == 1u && hw_m4m->dsid_clr_base0 == 0x582914000ULL &&
          hw_m4m->dsid_clr_range0 == 0x1000u);
    CHECK(hw_m4m->clock_scratch == 0x5022A0000ULL && hw_m4m->bandwidth_scratch == 0x5022A0008ULL);
    CHECK(hw_m4m->default_platform_id == ISP_CISP_PLATFORM_ID_T6041);

    /* 2. PMGR offset lookup for M4 SoCs */
    CHECK(apple_isp_profile_pmgr_offset(APPLE_ISP_SOC_T8132) == APPLE_ISP_PMGR_M4_OFF);
    CHECK(apple_isp_profile_pmgr_offset(APPLE_ISP_SOC_T6040) == APPLE_ISP_PMGR_M4_OFF);
    CHECK(apple_isp_profile_pmgr_offset(APPLE_ISP_SOC_T6041) == APPLE_ISP_PMGR_M4_OFF);

    /* 3. Strict fail-closed PMGR power-gate guard (must NEVER read ISP_ASC_VERSION
     *    if PS_ACTUAL != 0xF or PARENT_OFF != 0 -> zero ESR=0x92000010 aborts!) */
    {
        cisp_mock_hw_t dma_ctx;
        m4_pmgr_guard_ctx_t pm;
        apple_isp_mmio_ops_t mmio;
        apple_isp_cisp_dma_ops_t dma;
        apple_isp_cisp_t cisp;
        apple_isp_el2_cam_info_t info = cisp_make_live_m2_el2_info();

        memset(&dma_ctx, 0, sizeof(dma_ctx));
        dma_ctx.next_pa = 0x000860000000ULL;
        memset(&dma, 0, sizeof(dma));
        dma.ctx       = &dma_ctx;
        dma.alloc_dma = cisp_mock_alloc_dma;
        dma.free_dma  = cisp_mock_free_dma;
        dma.wmb       = cisp_mock_barrier;
        dma.rmb       = cisp_mock_barrier;

        memset(&mmio, 0, sizeof(mmio));
        mmio.ctx     = &pm;
        mmio.read32  = m4_pmgr_guard_r32;
        mmio.write32 = m4_pmgr_guard_w32;
        mmio.udelay  = cisp_mock_udelay;

        /* Case A: PARENT_OFF set on T6041 -> fail closed, 0 unpowered ASC_VERSION reads */
        memset(&pm, 0, sizeof(pm));
        pm.force_parent_off = true;
        pm.asc_version      = 0x00101001u;
        CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T6041, &mmio, &dma,
                                  APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) == APPLE_ISP_ERR_STATE);
        CHECK(cisp.stage == APPLE_ISP_STAGE_PMGR_FAILED);
        CHECK(pm.unpowered_asc_reads == 0u);
        CHECK(cisp.asc_version == 0u);
        apple_isp_cisp_destroy(&cisp);

        /* Case B: Stuck power-gated (PS_ACTUAL never reaches 0xF) -> fail closed, 0 ASC reads */
        memset(&pm, 0, sizeof(pm));
        pm.force_stuck_off = true;
        pm.asc_version     = 0x00101001u;
        CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8132, &mmio, &dma,
                                  APPLE_ISP_MDART_MASK_DART0, true, true, &info) == APPLE_ISP_ERR_TIMEOUT);
        CHECK(cisp.stage == APPLE_ISP_STAGE_PMGR_FAILED);
        CHECK(pm.unpowered_asc_reads == 0u);
        CHECK(cisp.asc_version == 0u);
        apple_isp_cisp_destroy(&cisp);

        /* Case C: Healthy T6040 PMGR transitions to PS_ACTUAL == 0xF -> skips unsafe M4
         *         ASC_VERSION (+0x1800000) read cleanly and powers all 6 M4 ISP subdomains */
        memset(&pm, 0, sizeof(pm));
        pm.asc_version = 0x00101001u;
        CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T6040, &mmio, &dma,
                                  APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) == APPLE_ISP_OK);
        CHECK(pm.unpowered_asc_reads == 0u);
        CHECK(cisp.asc_version == 0u);
        CHECK(apple_isp_cisp_pmgr_power_subdomains(&cisp, true) == APPLE_ISP_OK);
        CHECK(cisp.pds_active);
        for (uint32_t d = 0u; d < ISP_CISP_PMGR_M4_SUBDOMAIN_COUNT; ++d) {
            uint32_t ps = (pm.pmgr_regs[d] & ISP_CISP_PMGR_PS_ACTUAL_MASK) >> ISP_CISP_PMGR_PS_ACTUAL_SHIFT;
            CHECK(ps == ISP_CISP_PMGR_PS_ACTIVE);
        }
        CHECK(apple_isp_cisp_pmgr_power_subdomains(&cisp, false) == APPLE_ISP_OK);
        CHECK(!cisp.pds_active);
        /* Verify BAR1 bounds guard rejects undersized BAR1 (never reads/writes past aux_bar_size) */
        CHECK(apple_isp_cisp_set_aux_bar_size(&cisp, 0x4004ULL) == APPLE_ISP_OK);
        CHECK(apple_isp_cisp_pmgr_power_subdomains(&cisp, true) == APPLE_ISP_ERR_BOUNDS);
        CHECK(apple_isp_cisp_set_aux_bar_size(&cisp, 0x4000ULL) == APPLE_ISP_OK);
        CHECK(apple_isp_cisp_pmgr_power_sys(&cisp, true) == APPLE_ISP_ERR_BOUNDS);
        {
            const apple_isp_soc_profile_t *m4p_prof = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8132);
            apple_isp_soc_profile_t small_bar1_prof;
            apple_isp_hw_probe_t probe_out;
            CHECK(m4p_prof != NULL);
            small_bar1_prof = *m4p_prof;
            small_bar1_prof.aux_pmgr_size = 0x4000u; /* < 0x4004 needed for M4 PMGR 0x4000 */
            pm.unpowered_asc_reads = 0u;
            CHECK(apple_isp_hw_probe_state(&small_bar1_prof, &mmio, true, &probe_out) == APPLE_ISP_ERR_BOUNDS);
            CHECK(!probe_out.pmgr_checked && pm.unpowered_asc_reads == 0u);
        }
        apple_isp_cisp_destroy(&cisp);
        CHECK(dma_ctx.active_allocs == 0u);
    }

    /* 4. Multi-DART BAR classifier for M4 Max/Pro (T6041/T6040) & M4 (T8132) */
    {
        apple_isp_mmio_desc_t t6041_bars[6] = {
            { 0x580000000ULL, 0x03FF0000ULL }, /* isp0 */
            { 0x502280000ULL, 0x0000402CULL }, /* aux_pmgr */
            { 0x582920000ULL, 0x00004000ULL }, /* M4 MBOX */
            { 0x5828C0000ULL, 0x0000C000ULL }, /* dart-isp0[0] */
            { 0x5828E0000ULL, 0x0000C000ULL }, /* dart-isp0[1] */
            { 0x582900000ULL, 0x0000C000ULL }  /* dart-isp0[2] */
        };
        apple_isp_bar_map_result_t res;
        apple_isp_cisp_classify_bars(t6041_bars, 6u, &res);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_ISP] == 0);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_AUX] == 1);
        CHECK(res.aux_size == 0x0000402CULL);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_CISP_MBOX] == 2);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_DART] == 3);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_DART1] == 4);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_DART2] == 5);
        CHECK(res.has_pmgr && res.has_mbox);
        CHECK(res.dart_mask == APPLE_ISP_MDART_MASK_ALL_T8112);
        CHECK(res.isp_base == 0x580000000ULL && res.dart0_base == 0x5828C0000ULL);
    }
    {
        apple_isp_mmio_desc_t t8132_bars[6] = {
            { 0x48C000000ULL, 0x03FF0000ULL }, /* isp (Mac16,13 live) */
            { 0x380700000ULL, 0x00018000ULL }, /* aux_pmgr */
            { 0x48E920000ULL, 0x00004000ULL }, /* M4 MBOX */
            { 0x48E8C0000ULL, 0x0000C000ULL }, /* dart-isp[0] */
            { 0x48E8E0000ULL, 0x0000C000ULL }, /* dart-isp[1] */
            { 0x48E900000ULL, 0x0000C000ULL }  /* dart-isp[2] */
        };
        apple_isp_bar_map_result_t res;
        apple_isp_cisp_classify_bars(t8132_bars, 6u, &res);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_ISP] == 0);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_AUX] == 1);
        CHECK(res.aux_size == 0x00018000ULL);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_CISP_MBOX] == 2);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_DART] == 3);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_DART1] == 4);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_DART2] == 5);
        CHECK(res.has_pmgr && res.has_mbox);
        CHECK(res.dart_mask == APPLE_ISP_MDART_MASK_ALL_T8112);
        CHECK(res.isp_base == 0x48C000000ULL && res.dart0_base == 0x48E8C0000ULL);

        /* Reject undersized BAR1 (< 0x4004) in classifier */
        t8132_bars[1].length = 0x00004000ULL;
        apple_isp_cisp_classify_bars(t8132_bars, 6u, &res);
        CHECK(res.bank_bar_idx[APPLE_ISP_BANK_AUX] == -1 && !res.has_pmgr);
    }

    printf("[PASS] test_m4_cisp_hw_pmgr_guard_and_multi_dart_bars "
           "(T8132/T6040/T6041 CISP HW, fail-closed PMGR PS_ACTUAL==0xF, multi-DART BARs)\n");
}

/* ==========================================================================
 * Test 16: CISP Controls (CameraControl + VideoProcAmp), PTZ Crop & Cache Coherency
 * ========================================================================== */

static void test_cisp_controls_ptz_center_stage_and_cache_coherency(void)
{
    cisp_mock_hw_t m;
    apple_isp_mmio_ops_t mmio;
    apple_isp_cisp_dma_ops_t dma;
    apple_isp_cisp_t cisp;
    apple_isp_el2_cam_info_t info = cisp_make_live_m2_el2_info();
    apple_isp_cisp_controls_t ctrl;
    apple_isp_cisp_controls_t got;
    apple_isp_cisp_preset_t preset;

    /* 1. Exposure EV -> us conversion & control bounds validation on M2 vs M4 */
    CHECK(apple_isp_cisp_exposure_ev_to_us(-6) == 15625);
    CHECK(apple_isp_cisp_exposure_ev_to_us(-1) == 33333);
    CHECK(apple_isp_cisp_exposure_ev_to_us(-13) == 122);
    CHECK(apple_isp_cisp_exposure_ev_to_us(-99) == 122);

    memset(&m, 0, sizeof(m));
    m.is_m4         = true;
    m.asc_version   = 0x00101001u;
    m.coproc_status = ISP_CISP_COPROC_IN_WFI;
    m.next_pa       = 0x010020000000ULL;
    m.cisp_ref      = &cisp;
    info.platform_id = ISP_CISP_PLATFORM_ID_T6041;

    memset(&mmio, 0, sizeof(mmio));
    mmio.ctx     = &m;
    mmio.read32  = cisp_mock_r32;
    mmio.write32 = cisp_mock_w32;
    mmio.udelay  = cisp_mock_udelay;

    memset(&dma, 0, sizeof(dma));
    dma.ctx             = &m;
    dma.alloc_dma       = cisp_mock_alloc_dma;
    dma.free_dma        = cisp_mock_free_dma;
    dma.wmb             = cisp_mock_barrier;
    dma.rmb             = cisp_mock_barrier;
    dma.time_us         = cisp_mock_time_us;
    dma.on_frame        = cisp_mock_on_frame;
    dma.sync_for_device = cisp_mock_sync_for_device;
    dma.sync_for_cpu    = cisp_mock_sync_for_cpu;

    /* Verify M2 gates Center Stage OFF while M4 permits Center Stage ON */
    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8112, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_DART0, false, false, NULL) == APPLE_ISP_OK);
    CHECK(!cisp.has_center_stage);
    apple_isp_cisp_controls_default(&ctrl);
    ctrl.center_stage_enable = true;
    ctrl.brightness          = 999;
    ctrl.contrast            = -50;
    ctrl.white_balance       = 99999;
    ctrl.gain                = 5;
    ctrl.zoom                = 900;
    ctrl.pan                 = -200;
    ctrl.tilt                = 200;
    ctrl.backlight_comp      = 7;
    CHECK(apple_isp_cisp_set_controls(&cisp, &ctrl) == APPLE_ISP_OK);
    CHECK(apple_isp_cisp_get_controls(&cisp, &got) == APPLE_ISP_OK);
    CHECK(!got.center_stage_enable);
    CHECK(got.brightness == 100 && got.contrast == 0 && got.white_balance == 10000);
    CHECK(got.gain == 100 && got.zoom == 400 && got.pan == -45 && got.tilt == 45 &&
          got.backlight_comp == 1);
    apple_isp_cisp_destroy(&cisp);

    /* 2. Full M4 (T6041) live mock stream with CameraControl/VideoProcAmp + dynamic PTZ crop */
    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T6041, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) == APPLE_ISP_OK);
    CHECK(cisp.has_center_stage);
    CHECK(apple_isp_cisp_start_streaming(&cisp, 2560u, 1440u, 2u) == APPLE_ISP_OK);
    CHECK(m.seen_dsid_base == 0x582914000ULL);
    CHECK(m.seen_clock_scratch == 0x5022A0000ULL);
    CHECK(m.seen_bw_scratch == 0x5022A0008ULL);
    CHECK(m.seen_out_w == 2560u && m.seen_out_h == 1440u);
    CHECK(m.prop_writes_seen >= 11u);
    CHECK(m.sync_for_device_hits > 0u);

    /* Apply Center Stage ON + Zoom 200% + Pan +45 + Tilt -45 + VideoProcAmp updates */
    apple_isp_cisp_controls_default(&ctrl);
    ctrl.auto_exposure       = false;
    ctrl.exposure_ev         = -8;
    ctrl.exposure_us         = (uint32_t)apple_isp_cisp_exposure_ev_to_us(-8);
    ctrl.zoom                = 200;
    ctrl.pan                 = 45;
    ctrl.tilt                = -45;
    ctrl.focus               = 128;
    ctrl.auto_focus          = true;
    ctrl.center_stage_enable = true;
    ctrl.brightness          = 25;
    ctrl.contrast            = 140;
    ctrl.auto_white_balance  = false;
    ctrl.white_balance       = 4200;
    ctrl.gain                = 800;
    ctrl.backlight_comp      = 1;

    uint32_t prev_crop_cmds = m.crop_cmds_seen;
    uint32_t prev_prop_writes = m.prop_writes_seen;
    CHECK(apple_isp_cisp_set_controls(&cisp, &ctrl) == APPLE_ISP_OK);
    CHECK(cisp.control_updates == 1u);
    CHECK(m.prop_writes_seen >= prev_prop_writes + 11u);
    CHECK(m.crop_cmds_seen == prev_crop_cmds + 1u);
    /* Center Stage 2560x1440 @ 200% zoom -> 1280x720 crop at bottom-right/top-right pan/tilt */
    CHECK(m.seen_crop_w == 1280u && m.seen_crop_h == 720u);
    CHECK(m.seen_crop_x == (4032u - 1280u) && m.seen_crop_y == 0u);
    CHECK((m.seen_crop_x + m.seen_crop_w) <= 4032u);
    CHECK((m.seen_crop_y + m.seen_crop_h) <= 3024u);

    /* Verify M4 preset & PTZ helper invariants directly */
    CHECK(apple_isp_cisp_get_m4_preset(1920u, 1080u, true, &preset));
    CHECK(preset.crop_w == 2560u && preset.crop_h == 1440u &&
          preset.crop_x == 736u && preset.crop_y == 792u);

    /* Simulate RX frame completion and verify sync_for_cpu cache coherency callback */
    {
        uint64_t frame_iova = m.last_submitted_frame_iovas[0];
        uint8_t *frame_p    = (uint8_t *)cisp_mock_iova_to_host(&m, frame_iova);
        uint8_t *bt_p       = (uint8_t *)cisp.bt_surf->virt;
        apple_isp_cisp_buflist_hdr_t hdr;
        apple_isp_cisp_buflist_entry_t ent;
        uint32_t prev_cpu_syncs = m.sync_for_cpu_hits;
        int32_t slot_idx;

        CHECK(frame_p != NULL && bt_p != NULL);
        memset(frame_p, 0x5Au, 2560u * 1440u);
        memset(&hdr, 0, sizeof(hdr));
        memset(&ent, 0, sizeof(ent));
        hdr.type        = 1ULL;
        hdr.num_buffers = 1ULL;
        ent.pool_type   = CISP_POOL_RENDERED_SCL1;
        ent.num_planes  = 2u;
        ent.iovas[0]    = frame_iova;
        memcpy(bt_p, &hdr, sizeof(hdr));
        memcpy(bt_p + sizeof(hdr), &ent, sizeof(ent));

        cisp_mock_push_t2h(&cisp.chans[cisp.idx_bt], 0u,
                           cisp.bt_surf->iova, sizeof(hdr) + sizeof(ent),
                           ISP_CISP_BUFEXC_FLAG_RENDER);
        CHECK(apple_isp_cisp_service_t2h(&cisp) == APPLE_ISP_OK);
        CHECK(m.sync_for_cpu_hits > prev_cpu_syncs);

        slot_idx = apple_isp_cisp_pop_completed_frame(&cisp, NULL, NULL, NULL);
        CHECK(slot_idx == 0);
        CHECK(m.last_sync_cpu_ptr == cisp.slots[0].surf.virt);
        CHECK(m.last_sync_cpu_sz == (size_t)cisp.slots[0].surf.size);
    }

    CHECK(apple_isp_cisp_shutdown(&cisp) == APPLE_ISP_OK);
    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);
    CHECK(m.freed_live_ttbr_hits == 0u);
    printf("[PASS] test_cisp_controls_ptz_center_stage_and_cache_coherency "
           "(CameraControl + VideoProcAmp, PTZ crop, Center Stage, sync_for_device/cpu)\n");
}

/* ==========================================================================
 * Test 17: M4 12MP Still Pin Mode (4032x3024 NV12) & Preset Gating
 * ========================================================================== */

static void test_m4_12mp_still_and_center_stage_cisp_stream(void)
{
    cisp_mock_hw_t m;
    apple_isp_mmio_ops_t mmio;
    apple_isp_cisp_dma_ops_t dma;
    apple_isp_cisp_t cisp;
    apple_isp_el2_cam_info_t info = cisp_make_live_m2_el2_info();
    apple_isp_cisp_preset_t preset;

    /* 1. Preset matrix: J413 rejects 1440p/12MP; M4 accepts 720p/1080p/1440p/12MP */
    CHECK(!apple_isp_cisp_get_preset(APPLE_ISP_SOC_T8112, 4032u, 3024u, false, &preset));
    CHECK(!apple_isp_cisp_get_preset(APPLE_ISP_SOC_T8112, 2560u, 1440u, false, &preset));
    CHECK(apple_isp_cisp_get_preset(APPLE_ISP_SOC_T8112, 1920u, 1080u, false, &preset));
    CHECK(apple_isp_cisp_get_preset(APPLE_ISP_SOC_T8132, 4032u, 3024u, false, &preset));
    CHECK(preset.total_size == 4032u * 3024u * 3u / 2u);
    CHECK(preset.strides[0] == 4032u && preset.strides[1] == 4032u);

    /* 2. Live mock T8132 (Mac16,13) 12MP Still capture (4032x3024 NV12) */
    memset(&m, 0, sizeof(m));
    m.is_m4         = true;
    m.asc_version   = 0x00101001u;
    m.coproc_status = ISP_CISP_COPROC_IN_WFI;
    m.next_pa       = 0x010030000000ULL;
    m.cisp_ref      = &cisp;
    info.platform_id = ISP_CISP_PLATFORM_ID_T6041;

    memset(&mmio, 0, sizeof(mmio));
    mmio.ctx     = &m;
    mmio.read32  = cisp_mock_r32;
    mmio.write32 = cisp_mock_w32;
    mmio.udelay  = cisp_mock_udelay;

    memset(&dma, 0, sizeof(dma));
    dma.ctx             = &m;
    dma.alloc_dma       = cisp_mock_alloc_dma;
    dma.free_dma        = cisp_mock_free_dma;
    dma.wmb             = cisp_mock_barrier;
    dma.rmb             = cisp_mock_barrier;
    dma.time_us         = cisp_mock_time_us;
    dma.on_frame        = cisp_mock_on_frame;
    dma.sync_for_device = cisp_mock_sync_for_device;
    dma.sync_for_cpu    = cisp_mock_sync_for_cpu;

    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8132, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) == APPLE_ISP_OK);
    CHECK(apple_isp_cisp_start_streaming(&cisp, 4032u, 3024u, 1u) == APPLE_ISP_OK);
    CHECK(cisp.active_preset.total_size == 4032u * 3024u * 3u / 2u);
    CHECK(m.seen_dsid_base == 0x48E914000ULL);
    CHECK(m.seen_clock_scratch == 0x380720000ULL);
    CHECK(m.seen_bw_scratch == 0x380720008ULL);
    CHECK(m.seen_out_w == 4032u && m.seen_out_h == 3024u);
    CHECK(m.last_submitted_frame_count == 1u);
    CHECK(apple_isp_cisp_configure_capture(&cisp, 640u, 480u) == APPLE_ISP_ERR_UNSUPPORTED);

    /* Reap 1x 12MP NV12 Still frame */
    {
        uint64_t frame_iova = m.last_submitted_frame_iovas[0];
        uint8_t *frame_p    = (uint8_t *)cisp_mock_iova_to_host(&m, frame_iova);
        uint8_t *bt_p       = (uint8_t *)cisp.bt_surf->virt;
        apple_isp_cisp_buflist_hdr_t hdr;
        apple_isp_cisp_buflist_entry_t ent;
        int32_t slot_idx;
        uint32_t seq = 0u;

        CHECK(frame_p != NULL && bt_p != NULL);
        frame_p[0] = 0xABu;
        frame_p[4032u * 3024u] = 0xCDu;
        memset(&hdr, 0, sizeof(hdr));
        memset(&ent, 0, sizeof(ent));
        hdr.type        = 1ULL;
        hdr.num_buffers = 1ULL;
        ent.pool_type   = CISP_POOL_RENDERED_SCL1;
        ent.num_planes  = 2u;
        ent.iovas[0]    = frame_iova;
        memcpy(bt_p, &hdr, sizeof(hdr));
        memcpy(bt_p + sizeof(hdr), &ent, sizeof(ent));

        cisp_mock_push_t2h(&cisp.chans[cisp.idx_bt], 0u,
                           cisp.bt_surf->iova, sizeof(hdr) + sizeof(ent),
                           ISP_CISP_BUFEXC_FLAG_RENDER);
        CHECK(apple_isp_cisp_service_t2h(&cisp) == APPLE_ISP_OK);
        slot_idx = apple_isp_cisp_pop_completed_frame(&cisp, &seq, NULL, NULL);
        CHECK(slot_idx == 0 && seq == 1u);
        CHECK(((uint8_t *)cisp.slots[0].surf.virt)[0] == 0xABu);
        CHECK(((uint8_t *)cisp.slots[0].surf.virt)[4032u * 3024u] == 0xCDu);
    }

    CHECK(apple_isp_cisp_shutdown(&cisp) == APPLE_ISP_OK);
    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);
    CHECK(m.freed_live_ttbr_hits == 0u);
    printf("[PASS] test_m4_12mp_still_and_center_stage_cisp_stream "
           "(T8132 Mac16,13 live MMIO, 4032x3024 NV12 Still capture, dsid/pmp scratch)\n");
}

/* ==========================================================================
 * Test 18: Live Mac16,13 (T8132) 41-bit IOVA Validation & 3-Level DART-T8110
 * ========================================================================== */

static apple_isp_el2_cam_info_t cisp_make_live_m4_el2_info(void)
{
    apple_isp_el2_cam_info_t info;
    memset(&info, 0, sizeof(info));
    info.magic       = APPLE_ISP_EL2_CAM_INFO_MAGIC;
    info.version     = APPLE_ISP_EL2_CAM_INFO_VER;
    info.flags       = APPLE_ISP_EL2_FLAG_FW_LOADED | APPLE_ISP_EL2_FLAG_DAPF_INIT;
    info.platform_id = ISP_CISP_PLATFORM_ID_T8132; /* Mac16,13 sensor-type = 0x18 */
    /* Live Mac16,13 ADT /arm-io/isp segment-ranges + dart-isp 41-bit vm-base/vm-size */
    info.seg0_phys   = 0x010000D30000ULL;
    info.seg0_iova   = 0x010000000000ULL;
    info.seg0_size   = 0x000000CA4000ULL;
    info.seg1_phys   = 0x010001F40000ULL;
    info.seg1_iova   = 0x010000CA4000ULL;
    info.seg1_size   = 0x000000748000ULL;
    info.heap_phys   = 0x010004000000ULL;
    info.heap_iova   = 0x0100013EC000ULL;
    info.heap_size   = 0x000000214000ULL;
    info.heap_top    = 0x010002000000ULL;
    info.vm_size     = 0x0000E0000000ULL; /* 3.5 GiB live dart-isp vm-size */
    info.dart_count  = 3u;
    return info;
}

static void test_m4_t8132_41bit_iova_and_3level_mdart(void)
{
    cisp_mock_hw_t m;
    apple_isp_mmio_ops_t mmio;
    apple_isp_cisp_dma_ops_t dma;
    apple_isp_mdart_t mdart;
    apple_isp_cisp_t cisp;
    apple_isp_el2_cam_info_t info = cisp_make_live_m4_el2_info();
    uint64_t iova_dyn = 0ULL;
    uint64_t pa = 0ULL;

    /* 1. Validate live 41-bit Mac16,13 EL2 cam info + fail-closed negative cases */
    CHECK(apple_isp_el2_cam_info_valid(&info));
    {
        apple_isp_el2_cam_info_t bad = info;
        bad.seg1_iova = 0x000000CA4000ULL; /* Below 41-bit vm_base */
        CHECK(!apple_isp_el2_cam_info_valid(&bad));

        bad = info;
        bad.heap_top = 0x0100E0000000ULL; /* Equal to vm_base + vm_size */
        CHECK(!apple_isp_el2_cam_info_valid(&bad));

        bad = info;
        bad.heap_iova = 0x0100DFE00000ULL;
        bad.heap_size = 0x000000400000ULL; /* Crosses vm_base + vm_size */
        bad.heap_top  = bad.heap_iova + bad.heap_size;
        CHECK(!apple_isp_el2_cam_info_valid(&bad));

        /* Strict 41-bit IOVA clamp (< 1ULL << 41 = 0x20000000000) */
        bad = info;
        bad.seg0_iova = (1ULL << 41u);
        bad.seg1_iova = (1ULL << 41u) + info.seg0_size;
        bad.heap_iova = (1ULL << 41u) + info.seg0_size + info.seg1_size;
        bad.heap_top  = (1ULL << 41u) + 0x02000000ULL;
        CHECK(!apple_isp_el2_cam_info_valid(&bad));
    }

    /* 2. 3-level (L0->L1->L2) Multi-DART-T8110 init, activate (TCR_FOUR_LEVEL), walk */
    memset(&m, 0, sizeof(m));
    m.next_pa = 0x010010000000ULL;

    memset(&mmio, 0, sizeof(mmio));
    mmio.ctx     = &m;
    mmio.read32  = cisp_mock_r32;
    mmio.write32 = cisp_mock_w32;
    mmio.udelay  = cisp_mock_udelay;

    memset(&dma, 0, sizeof(dma));
    dma.ctx       = &m;
    dma.alloc_dma = cisp_mock_alloc_dma;
    dma.free_dma  = cisp_mock_free_dma;
    dma.wmb       = cisp_mock_barrier;
    dma.rmb       = cisp_mock_barrier;

    /* 2a. Reject >=41-bit IOVA & >=42-bit L0 PA (TTBR encoding ceiling) */
    CHECK(apple_isp_dart_encode_ttbr(APPLE_ISP_DART_T8110, (1ULL << 42u)) == 0u);
    CHECK(apple_isp_mdart_init(&mdart, &mmio, &dma, APPLE_ISP_MDART_MASK_ALL_T8112,
                               0u, (1ULL << 41u) + 0x02000000ULL, info.vm_size) == APPLE_ISP_ERR_BOUNDS);
    m.next_pa = (1ULL << 42u); /* Bits 42..43 would be silently truncated by 42-bit TTBR! */
    CHECK(apple_isp_mdart_init(&mdart, &mmio, &dma, APPLE_ISP_MDART_MASK_ALL_T8112,
                               0u, info.heap_top, info.vm_size) == APPLE_ISP_ERR_BOUNDS);
    CHECK(m.active_allocs == 0u);
    m.next_pa = 0x010010000000ULL;

    CHECK(apple_isp_mdart_init(&mdart, &mmio, &dma, APPLE_ISP_MDART_MASK_ALL_T8112,
                               0u, info.heap_top, info.vm_size) == APPLE_ISP_OK);
    CHECK(mdart.four_level);
    CHECK(mdart.vm_base == 0x010000000000ULL);
    CHECK(mdart.l0_idx == 16u);
    CHECK(mdart.l0_virt != NULL && mdart.l0_pa != 0ULL && mdart.l0_pa < (1ULL << 42u));

    CHECK(apple_isp_mdart_map_fixed(&mdart, info.seg0_iova, info.seg0_phys,
                                    info.seg0_size, APPLE_DART_PROT_RW) == APPLE_ISP_OK);
    CHECK(apple_isp_mdart_map_fixed(&mdart, info.seg1_iova, info.seg1_phys,
                                    info.seg1_size, APPLE_DART_PROT_RW) == APPLE_ISP_OK);
    CHECK(apple_isp_mdart_map_fixed(&mdart, info.heap_iova, info.heap_phys,
                                    info.heap_size, APPLE_DART_PROT_RW) == APPLE_ISP_OK);

    /* 2b. Locked bank fails-closed in 3-level mode without claiming dynamic L0 activation succeeded */
    m.dart_protect[2] = APPLE_DART_T8110_PROTECT_TTBR_TCR;
    CHECK(apple_isp_mdart_activate(&mdart) == APPLE_ISP_ERR_STATE);
    CHECK(!mdart.activated && mdart.locked_mask == APPLE_ISP_MDART_MASK_DART2);
    CHECK(m.dart_ttbr[0] == 0u && m.dart_ttbr[1] == 0u && m.dart_ttbr[2] == 0u);
    m.dart_protect[2] = 0u;

    /* 2c. TLB flush timeout during activate rolls back TTBR/TCR & disables streams on all banks */
    m.dart_tlb_timeout_mask = APPLE_ISP_MDART_MASK_DART2;
    CHECK(apple_isp_mdart_activate(&mdart) == APPLE_ISP_ERR_TIMEOUT);
    CHECK(!mdart.activated && mdart.programmed_mask == 0u);
    CHECK(m.dart_ttbr[0] == 0u && m.dart_ttbr[1] == 0u && m.dart_ttbr[2] == 0u);
    CHECK(m.dart_tcr[0] == 0u && m.dart_tcr[1] == 0u && m.dart_tcr[2] == 0u);
    CHECK(m.dart_enable[0] == 0u && m.dart_enable[1] == 0u && m.dart_enable[2] == 0u);
    m.dart_tlb_timeout_mask = 0u;

    CHECK(apple_isp_mdart_activate(&mdart) == APPLE_ISP_OK);

    /* TTBR must point to L0 root PA, and TCR must enable 4-level (L0->L1->L2) walk */
    {
        uint32_t exp_ttbr = apple_isp_dart_encode_ttbr(APPLE_ISP_DART_T8110, mdart.l0_pa);
        uint32_t exp_tcr  = APPLE_DART_T8110_TCR_TRANSLATE_EN | APPLE_DART_T8110_TCR_FOUR_LEVEL;
        for (uint32_t d = 0u; d < 3u; ++d) {
            CHECK(m.dart_ttbr[d] == exp_ttbr);
            CHECK(m.dart_tcr[d] == exp_tcr);
        }
    }

    /* Walk 41-bit fixed segments through L0[16] -> L1 -> L2 */
    CHECK(apple_isp_mdart_walk(&mdart, info.seg0_iova + 0x1234ULL, &pa) == APPLE_ISP_OK &&
          pa == info.seg0_phys + 0x1234ULL);
    CHECK(apple_isp_mdart_walk(&mdart, info.seg1_iova + 0x8000ULL, &pa) == APPLE_ISP_OK &&
          pa == info.seg1_phys + 0x8000ULL);
    CHECK(apple_isp_mdart_walk(&mdart, 0x000000001234ULL, &pa) == APPLE_ISP_ERR_BOUNDS);

    /* Dynamic allocation above heap_top in 41-bit space crossing L2 boundary (L1[1] -> L1[2]) */
    CHECK(apple_isp_mdart_map_alloc(&mdart, 0x010020000000ULL, 36u * 1024u * 1024u,
                                    APPLE_DART_PROT_RW, &iova_dyn) == APPLE_ISP_OK);
    CHECK(iova_dyn == info.heap_top);
    CHECK(apple_isp_mdart_walk(&mdart, iova_dyn + (34ULL * 1024ULL * 1024ULL) + 0x567ULL, &pa) == APPLE_ISP_OK &&
          pa == 0x010020000000ULL + (34ULL * 1024ULL * 1024ULL) + 0x567ULL);
    CHECK(apple_isp_mdart_unmap(&mdart, iova_dyn) == APPLE_ISP_OK);
    CHECK(apple_isp_mdart_walk(&mdart, iova_dyn, &pa) == APPLE_ISP_ERR_BOUNDS);

    /* Destroy must clear TTBR/TCR & disable streams BEFORE freeing L0/L1/L2 */
    apple_isp_mdart_destroy(&mdart);
    CHECK(m.active_allocs == 0u);
    CHECK(m.freed_live_ttbr_hits == 0u);
    CHECK(m.dart_ttbr[0] == 0u && m.dart_ttbr[1] == 0u && m.dart_ttbr[2] == 0u);
    CHECK(m.dart_tcr[0] == 0u && m.dart_tcr[1] == 0u && m.dart_tcr[2] == 0u);
    CHECK(m.dart_enable[0] == 0u && m.dart_enable[1] == 0u && m.dart_enable[2] == 0u);

    /* 2d. Single-DART API (apple_isp_dart_*) on T8132: reject flat buffer & walk TTBR->L0->L1->L2 */
    {
        const apple_isp_soc_profile_t *t8132_prof = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8132);
        mock_isp_hw_t s_hw;
        apple_isp_mmio_ops_t s_mmio;
        apple_isp_dart_t s_dart;
        uint64_t flat_small[512];
        const size_t s_entries = 4u * APPLE_DART_ENTRIES_PER_TABLE; /* L0 + L1 + 2xL2 */
        const uint64_t s_root_pa = 0x010030000000ULL;
        const uint64_t s_buf_pa  = 0x010050000000ULL;
        uint64_t *s_pt = (uint64_t *)calloc(s_entries, sizeof(uint64_t));
        uint64_t s_iova = 0ULL, s_pa = 0ULL;
        CHECK(t8132_prof != NULL && s_pt != NULL);
        memset(&s_hw, 0, sizeof(s_hw));
        s_hw.dart_type = APPLE_ISP_DART_T8110;
        s_mmio = mock_make_mmio(&s_hw);

        /* Reject undersized flat buffer, NULL, and >=42-bit TTBR PA */
        CHECK(apple_isp_dart_init(&s_dart, t8132_prof, &s_mmio, flat_small, 512u, s_root_pa) == APPLE_ISP_ERR_NOMEM);
        CHECK(apple_isp_dart_init(&s_dart, t8132_prof, &s_mmio, NULL, 0u, s_root_pa) == APPLE_ISP_ERR_ARG);
        CHECK(apple_isp_dart_init(&s_dart, t8132_prof, &s_mmio, s_pt, s_entries, (1ULL << 42u)) == APPLE_ISP_ERR_BOUNDS);

        /* Real 3-level single-DART setup and independent TTBR -> L0[16] -> L1 -> L2 -> PA walk */
        CHECK(apple_isp_dart_init(&s_dart, t8132_prof, &s_mmio, s_pt, s_entries, s_root_pa) == APPLE_ISP_OK);
        CHECK(s_dart.four_level && s_dart.paged_mode && s_dart.l0_index == 16u);
        CHECK(apple_isp_dart_enable_stream(&s_dart, 0u) == APPLE_ISP_OK);
        CHECK(s_hw.dart_tcr[0] == (APPLE_DART_T8110_TCR_TRANSLATE_EN | APPLE_DART_T8110_TCR_FOUR_LEVEL));
        CHECK(s_hw.dart_ttbr[0] == apple_isp_dart_encode_ttbr(APPLE_ISP_DART_T8110, s_root_pa));

        CHECK(apple_isp_dart_map(&s_dart, s_buf_pa, 36ULL * 1024ULL * 1024ULL,
                                 APPLE_DART_PROT_RW, &s_iova) == APPLE_ISP_OK);
        CHECK(s_iova == 0x010000000000ULL);
        {
            uint64_t check_iova = s_iova + (34ULL * 1024ULL * 1024ULL) + 0x234ULL;
            uint64_t walk_l0_pa = ((uint64_t)((s_hw.dart_ttbr[0] >> APPLE_DART_T8110_TTBR_ADDR_SHIFT) &
                                              0x0FFFFFFFu)) << APPLE_ISP_PAGE_SHIFT;
            CHECK(walk_l0_pa == s_root_pa);
            uint64_t l0e = s_pt[(check_iova >> 36u) & 0x7FFu];
            CHECK((l0e & APPLE_DART_T8110_PTE_VALID) != 0ULL);
            uint64_t walk_l1_pa = (l0e & APPLE_DART_T8110_PTE_PADDR_MASK) << APPLE_DART_T8110_PTE_PADDR_SHIFT;
            CHECK(walk_l1_pa == s_root_pa + 0x4000ULL);
            uint64_t l1e = s_pt[((walk_l1_pa - s_root_pa) / sizeof(uint64_t)) + ((check_iova >> 25u) & 0x7FFu)];
            CHECK((l1e & APPLE_DART_T8110_PTE_VALID) != 0ULL);
            uint64_t walk_l2_pa = (l1e & APPLE_DART_T8110_PTE_PADDR_MASK) << APPLE_DART_T8110_PTE_PADDR_SHIFT;
            uint64_t l2e = s_pt[((walk_l2_pa - s_root_pa) / sizeof(uint64_t)) + ((check_iova >> 14u) & 0x7FFu)];
            uint64_t walked = apple_isp_dart_decode_pte(APPLE_ISP_DART_T8110, l2e) |
                              (check_iova & APPLE_ISP_PAGE_MASK);
            CHECK(walked == s_buf_pa + (34ULL * 1024ULL * 1024ULL) + 0x234ULL);
            CHECK(apple_isp_dart_translate(&s_dart, check_iova, &s_pa) == APPLE_ISP_OK && s_pa == walked);
        }
        CHECK(apple_isp_dart_unmap(&s_dart, s_iova) == APPLE_ISP_OK);
        CHECK(s_dart.l1_table[0] == 0ULL && s_dart.l1_table[1] == 0ULL);
        free(s_pt);
    }

    /* 3. End-to-end CISP init + boot + 12MP stream on T8132 with 41-bit IOVAs & sensor-type 0x18 */
    memset(&m, 0, sizeof(m));
    m.is_m4         = true;
    m.asc_version   = 0x00101001u;
    m.coproc_status = ISP_CISP_COPROC_IN_WFI;
    m.next_pa       = 0x010040000000ULL;
    m.cisp_ref      = &cisp;
    dma.time_us     = cisp_mock_time_us;
    dma.on_frame    = cisp_mock_on_frame;

    CHECK(apple_isp_cisp_init(&cisp, APPLE_ISP_SOC_T8132, &mmio, &dma,
                              APPLE_ISP_MDART_MASK_ALL_T8112, true, true, &info) == APPLE_ISP_OK);
    CHECK(cisp.platform_id == ISP_CISP_PLATFORM_ID_T8132);
    CHECK(cisp.aux_bar_size == 0x18000ULL);
    CHECK(cisp.mdart.four_level && cisp.ipc_surf.iova >= 0x010002000000ULL);
    CHECK(apple_isp_cisp_start_streaming(&cisp, 1920u, 1080u, 2u) == APPLE_ISP_OK);
    CHECK(m.bootargs_ok && m.captured_bootargs.platform_id == 0x18u);
    CHECK(m.captured_bootargs.ipc_iova == cisp.ipc_surf.iova);
    /* Verify full 41-bit M4 shared_base preservation (no 32-bit & 0xFFFFFFFF truncation)
     * and zeroed 32-bit unk_iova1 (never truncates >4 GiB args_iova via (uint32_t)) */
    CHECK(m.captured_bootargs.shared_base == 0x010002000000ULL);
    CHECK(m.captured_bootargs.shared_size == 0x00000E000000ULL);
    CHECK(m.captured_bootargs.unk_iova1 == 0u);
    CHECK(apple_isp_cisp_shutdown(&cisp) == APPLE_ISP_OK);
    apple_isp_cisp_destroy(&cisp);
    CHECK(m.active_allocs == 0u);
    CHECK(m.freed_live_ttbr_hits == 0u);

    printf("[PASS] test_m4_t8132_41bit_iova_and_3level_mdart "
           "(41-bit vm_base=0x10000000000, L0->L1->L2 TCR_FOUR_LEVEL, sensor-type=0x18)\n");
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
    test_cisp_mdart2_three_darts();
    test_cisp_t8112_full_live_mock_stream();
    test_cisp_fail_closed_negative_paths();
    test_m4_cisp_hw_pmgr_guard_and_multi_dart_bars();
    test_cisp_controls_ptz_center_stage_and_cache_coherency();
    test_m4_12mp_still_and_center_stage_cisp_stream();
    test_m4_t8132_41bit_iova_and_3level_mdart();
    printf("[ALL PASS] AppleCamera ISP unit test suite: 18/18 suites passed\n");
    return 0;
}
