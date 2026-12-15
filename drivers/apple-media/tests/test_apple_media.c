/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_apple_media.c - Exhaustive Host Test Suite for AppleMedia Phase-1 Core
 *
 * Compiled with -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../include/apple_media_ioctl.h"
#include "../core/apple_media_soc.h"
#include "../core/apple_avd.h"
#include "../core/apple_ave.h"
#include "../core/apple_apr.h"
#include "../mft/apple_media_mft_core.h"
#include "../mft/apple_media_mft_com.h"

static uint32_t g_tests_run    = 0u;
static uint32_t g_tests_failed = 0u;

#define CHECK(cond) do {                                                        \
    g_tests_run++;                                                              \
    if (!(cond)) {                                                              \
        fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
        g_tests_failed++;                                                       \
    }                                                                           \
} while (0)

/* ==========================================================================
 * Bitstream Writer Helper (for constructing exact ITU-T H.264 / HEVC / VP9 vectors)
 * ========================================================================== */

typedef struct test_bw {
    uint8_t  buf[256];
    size_t   byte_len;
    uint8_t  cur;
    uint8_t  bits_used;
    uint8_t  zero_count;
    bool     rbsp_escape;
} test_bw_t;

static void bw_init(test_bw_t *bw, bool rbsp_escape)
{
    memset(bw, 0, sizeof(*bw));
    bw->rbsp_escape = rbsp_escape;
}

static void bw_emit_byte(test_bw_t *bw, uint8_t b)
{
    if (bw->rbsp_escape && bw->zero_count >= 2u && b <= 0x03u) {
        bw->buf[bw->byte_len++] = 0x03u;
        bw->zero_count = 0u;
    }
    bw->buf[bw->byte_len++] = b;
    if (b == 0x00u) {
        bw->zero_count++;
    } else {
        bw->zero_count = 0u;
    }
}

static void bw_write_bits(test_bw_t *bw, uint32_t val, uint32_t n)
{
    for (uint32_t i = n; i > 0u; --i) {
        uint8_t bit = (uint8_t)((val >> (i - 1u)) & 1u);
        bw->cur = (uint8_t)((bw->cur << 1u) | bit);
        bw->bits_used++;
        if (bw->bits_used == 8u) {
            bw_emit_byte(bw, bw->cur);
            bw->cur       = 0u;
            bw->bits_used = 0u;
        }
    }
}

static void bw_write_ue(test_bw_t *bw, uint32_t val)
{
    uint32_t code = val + 1u;
    uint32_t bits = 0u;
    uint32_t tmp  = code;
    while (tmp > 1u) {
        tmp >>= 1u;
        bits++;
    }
    bw_write_bits(bw, 0u, bits);
    bw_write_bits(bw, code, bits + 1u);
}

static void bw_write_se(test_bw_t *bw, int32_t val)
{
    uint32_t code = (val <= 0) ? (uint32_t)(-2 * val) : (uint32_t)(2 * val - 1);
    bw_write_ue(bw, code);
}

static void bw_finish_rbsp(test_bw_t *bw)
{
    bw_write_bits(bw, 1u, 1u);
    while (bw->bits_used != 0u) {
        bw_write_bits(bw, 0u, 1u);
    }
}

static void bw_flush_zero(test_bw_t *bw)
{
    if (bw->bits_used != 0u) {
        bw_write_bits(bw, 0u, 8u - bw->bits_used);
    }
}

/* ==========================================================================
 * Mock MMIO Hardware Harness (Simulates PMGR, DART, AVD, AVE2, AJP0/1)
 * ========================================================================== */

#define MOCK_PMGR_MAX_LOG 32u

typedef struct mock_hw {
    /* PMGR power state registers (indexed by bank 14/15/16 + offset) */
    uint32_t pmgr_regs[0x1000u / 4u];
    uint32_t pmgr_venc_regs[0x1000u / 4u];
    uint32_t pmgr_sys_regs[0x1000u / 4u];
    uint32_t pmgr_order_log[MOCK_PMGR_MAX_LOG];
    uint32_t pmgr_order_count;

    /* DART registers & fault injection (0=AVD, 1=AVE, 2=AJP0, 3=AJP1, 4=APR0) */
    bool     dart_tlb_hang;
    uint32_t dart_params1[5];
    uint32_t dart_params2[5];
    uint32_t dart_params3[5];
    uint32_t dart_params4[5];
    uint32_t dart_protect[5];
    uint32_t dart_t8020_config[5];
    uint32_t dart_tcr[5][32];
    uint32_t dart_ttbr[5][32];
    uint32_t dart_enable_streams[5];
    uint32_t dart_tlb_ops[5];
    bool     bank_unmapped[32];

    /* AVD registers & FIFO capture */
    bool     dead_mmio_sentinel;
    uint32_t avd_code_words_written;
    uint32_t avd_fifo_words_written;
    uint32_t avd_last_doorbell_fence_lo;
    uint32_t avd_mbox_irq_stat;
    uint32_t avd_mbox_irq_mask;
    uint32_t avd_mbox_flag_stat;
    uint32_t avd_mbox_rx_msg0;
    uint32_t avd_mbox_rx_msg1;
    uint32_t avd_piodma_irq_stat;
    uint32_t avd_piodma_irq_mask;
    uint32_t avd_ctrl_status;
    uint32_t avd_ctrl_irq_stat;
    uint32_t avd_soft_resets;

    /* AVE2 ASC/AKF mailbox FIFO */
    uint32_t ave_sram_writes;
    uint32_t ave_rx_q0[16];
    uint32_t ave_rx_q1[16];
    uint32_t ave_rx_head;
    uint32_t ave_rx_tail;
    uint32_t ave_rx_count;
    uint32_t ave_irq_stat;
    uint32_t ave_soft_resets;

    /* AJP0 & AJP1 */
    uint32_t ajp_doorbells[2];
    uint32_t ajp_irq_stat[2];
    uint32_t ajp_irq_mask[2];

    /* APR0 (Apple ProRes) */
    uint32_t apr_doorbells;
    uint32_t apr_irq_stat;
    uint32_t apr_irq_mask;
    uint32_t apr_out_bytes;
    uint32_t apr_last_mode;
} mock_hw_t;

static void mock_ave_push_rx(mock_hw_t *hw, uint8_t ep, uint8_t op, uint32_t w0)
{
    uint32_t w1 = ((uint32_t)ep << 24u) | ((uint32_t)op << 16u);
    if (hw->ave_rx_count < 16u) {
        hw->ave_rx_q0[hw->ave_rx_head] = w0;
        hw->ave_rx_q1[hw->ave_rx_head] = w1;
        hw->ave_rx_head = (hw->ave_rx_head + 1u) % 16u;
        hw->ave_rx_count++;
        hw->ave_irq_stat |= 1u;
    }
}

static uint32_t mock_dart_idx(uint32_t bank)
{
    switch (bank) {
    case APPLE_MEDIA_BANK_DART_AVD:  return 0u;
    case APPLE_MEDIA_BANK_DART_AVE:  return 1u;
    case APPLE_MEDIA_BANK_DART_AJP0: return 2u;
    case APPLE_MEDIA_BANK_DART_AJP1: return 3u;
    case APPLE_MEDIA_BANK_DART_APR0: return 4u;
    default:                         return 0u;
    }
}

static uint32_t mock_r32(void *ctx, uint32_t bank, uint32_t off)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
    if (hw->dead_mmio_sentinel) {
        return 0xFFFFFFFFu;
    }
    if (bank == APPLE_MEDIA_BANK_PMGR && off < sizeof(hw->pmgr_regs)) {
        return hw->pmgr_regs[off / 4u];
    }
    if (bank == APPLE_MEDIA_BANK_PMGR_VENC && off < sizeof(hw->pmgr_venc_regs)) {
        return hw->pmgr_venc_regs[off / 4u];
    }
    if (bank == APPLE_MEDIA_BANK_PMGR_SYS && off < sizeof(hw->pmgr_sys_regs)) {
        return hw->pmgr_sys_regs[off / 4u];
    }
    if (bank == APPLE_MEDIA_BANK_DART_AVD || bank == APPLE_MEDIA_BANK_DART_AVE ||
        bank == APPLE_MEDIA_BANK_DART_AJP0 || bank == APPLE_MEDIA_BANK_DART_AJP1 ||
        bank == APPLE_MEDIA_BANK_DART_APR0) {
        uint32_t di = mock_dart_idx(bank);
        if (off == AMED_DART_PARAMS1)        return hw->dart_params1[di];
        if (off == AMED_DART_PARAMS2)        return hw->dart_params2[di];
        if (off == AMED_DART_T8110_PARAMS3)  return hw->dart_params3[di];
        if (off == AMED_DART_T8110_PARAMS4)  return hw->dart_params4[di];
        if (off == AMED_DART_T8110_PROTECT)  return hw->dart_protect[di];
        if (off == AMED_DART_T8020_CONFIG)   return hw->dart_t8020_config[di];
        if (off == AMED_DART_T8110_TLB_OP) {
            return hw->dart_tlb_hang ? AMED_DART_T8110_TLB_BUSY : 0u;
        }
        if (off == AMED_DART_T8020_TLB_OP) {
            return hw->dart_tlb_hang ? AMED_DART_T8020_TLB_OP_BUSY : 0u;
        }
        return 0u;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_CTRL) {
        if (off == AVD_REG_CTRL_STATUS) {
            return hw->avd_ctrl_status;
        }
        if (off == AVD_REG_CTRL_IRQ_STAT) {
            return hw->avd_ctrl_irq_stat;
        }
        return 0u;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_MBOX) {
        if (off == AVD_REG_MBOX_IRQ_STAT)  return hw->avd_mbox_irq_stat;
        if (off == AVD_REG_MBOX_IRQ_MASK)  return hw->avd_mbox_irq_mask;
        if (off == AVD_REG_MBOX_FLAG_STAT) return hw->avd_mbox_flag_stat;
        if (off == AVD_REG_MBOX_RX_MSG0)   return hw->avd_mbox_rx_msg0;
        if (off == AVD_REG_MBOX_RX_MSG1)   return hw->avd_mbox_rx_msg1;
        return 0u;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_PIODMA) {
        if (off == AVD_REG_PIODMA_IRQ_STAT) return hw->avd_piodma_irq_stat;
        if (off == AVD_REG_PIODMA_IRQ_MASK) return hw->avd_piodma_irq_mask;
        return 0u;
    }
    if (bank == APPLE_MEDIA_BANK_AVE_MBOX) {
        if (off == AVE_MBOX_A2I_CTRL) return 0u; /* Never full */
        if (off == AVE_MBOX_I2A_CTRL) return (hw->ave_rx_count == 0u) ? AVE_MBOX_FIFO_EMPTY : 0u;
        if (off == AVE_MBOX_IRQ_STAT) return hw->ave_irq_stat;
        if (off == AVE_MBOX_I2A_RECV0) {
            return (hw->ave_rx_count > 0u) ? hw->ave_rx_q0[hw->ave_rx_tail] : 0u;
        }
        if (off == AVE_MBOX_I2A_RECV1) {
            if (hw->ave_rx_count > 0u) {
                uint32_t v = hw->ave_rx_q1[hw->ave_rx_tail];
                hw->ave_rx_tail = (hw->ave_rx_tail + 1u) % 16u;
                hw->ave_rx_count--;
                return v;
            }
            return 0u;
        }
    }
    if (bank == APPLE_MEDIA_BANK_AJP0 && off == AJP_REG_IRQ_STAT) return hw->ajp_irq_stat[0];
    if (bank == APPLE_MEDIA_BANK_AJP1 && off == AJP_REG_IRQ_STAT) return hw->ajp_irq_stat[1];
    if (bank == APPLE_MEDIA_BANK_APR0) {
        if (off == APR_REG_IRQ_STAT)  return hw->apr_irq_stat;
        if (off == APR_REG_OUT_BYTES) return hw->apr_out_bytes;
        return 0u;
    }
    return 0u;
}

static void mock_w32(void *ctx, uint32_t bank, uint32_t off, uint32_t val)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
    if (bank == APPLE_MEDIA_BANK_PMGR && off < sizeof(hw->pmgr_regs)) {
        /* Immediately reflect target power state in actual bits [7:4] */
        uint32_t target = val & APPLE_PMGR_PS_TARGET_MASK;
        hw->pmgr_regs[off / 4u] = (val & ~APPLE_PMGR_PS_ACTUAL_MASK) | (target << APPLE_PMGR_PS_ACTUAL_SHIFT);
        if (hw->pmgr_order_count < MOCK_PMGR_MAX_LOG && (val & APPLE_PMGR_PS_RESET) == 0u) {
            hw->pmgr_order_log[hw->pmgr_order_count++] = (bank << 16u) | off;
        }
        return;
    }
    if (bank == APPLE_MEDIA_BANK_PMGR_VENC && off < sizeof(hw->pmgr_venc_regs)) {
        uint32_t target = val & APPLE_PMGR_PS_TARGET_MASK;
        hw->pmgr_venc_regs[off / 4u] = (val & ~APPLE_PMGR_PS_ACTUAL_MASK) | (target << APPLE_PMGR_PS_ACTUAL_SHIFT);
        if (hw->pmgr_order_count < MOCK_PMGR_MAX_LOG && (val & APPLE_PMGR_PS_RESET) == 0u) {
            hw->pmgr_order_log[hw->pmgr_order_count++] = (bank << 16u) | off;
        }
        return;
    }
    if (bank == APPLE_MEDIA_BANK_PMGR_SYS && off < sizeof(hw->pmgr_sys_regs)) {
        uint32_t target = val & APPLE_PMGR_PS_TARGET_MASK;
        hw->pmgr_sys_regs[off / 4u] = (val & ~APPLE_PMGR_PS_ACTUAL_MASK) | (target << APPLE_PMGR_PS_ACTUAL_SHIFT);
        if (hw->pmgr_order_count < MOCK_PMGR_MAX_LOG && (val & APPLE_PMGR_PS_RESET) == 0u) {
            hw->pmgr_order_log[hw->pmgr_order_count++] = (bank << 16u) | off;
        }
        return;
    }
    if (bank == APPLE_MEDIA_BANK_DART_AVD || bank == APPLE_MEDIA_BANK_DART_AVE ||
        bank == APPLE_MEDIA_BANK_DART_AJP0 || bank == APPLE_MEDIA_BANK_DART_AJP1 ||
        bank == APPLE_MEDIA_BANK_DART_APR0) {
        uint32_t di = mock_dart_idx(bank);
        if (off == AMED_DART_T8110_ENABLE_STREAMS) {
            hw->dart_enable_streams[di] = val;
        } else if (off >= AMED_DART_T8110_TCR_BASE && off < (AMED_DART_T8110_TCR_BASE + 128u)) {
            hw->dart_tcr[di][(off - AMED_DART_T8110_TCR_BASE) / 4u] = val;
        } else if (off >= AMED_DART_T8110_TTBR_BASE && off < (AMED_DART_T8110_TTBR_BASE + 128u)) {
            hw->dart_ttbr[di][(off - AMED_DART_T8110_TTBR_BASE) / 4u] = val;
        } else if (off == AMED_DART_T8110_TLB_OP || off == AMED_DART_T8020_TLB_OP) {
            hw->dart_tlb_ops[di]++;
        }
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_CODE) {
        hw->avd_code_words_written++;
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_CTRL) {
        if (off == AVD_REG_CTRL_CMD_FIFO) {
            hw->avd_fifo_words_written++;
        } else if (off == AVD_REG_CTRL_RESET && (val & AVD_CTRL_RESET_SOFT) != 0u) {
            hw->avd_soft_resets++;
        } else if (off == AVD_REG_CTRL_IRQ_CLEAR) {
            hw->avd_ctrl_irq_stat &= ~val;
        }
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_MBOX) {
        if (off == AVD_REG_MBOX_TX_MSG0)   hw->avd_last_doorbell_fence_lo = val;
        if (off == AVD_REG_MBOX_IRQ_MASK)  hw->avd_mbox_irq_mask = val;
        if (off == AVD_REG_MBOX_IRQ_CLEAR) hw->avd_mbox_irq_stat &= ~val;
        if (off == AVD_REG_MBOX_FLAG_CLEAR) hw->avd_mbox_flag_stat &= ~val;
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_PIODMA) {
        if (off == AVD_REG_PIODMA_IRQ_STAT) {
            hw->avd_piodma_irq_stat &= ~val;
        } else if (off == AVD_REG_PIODMA_IRQ_MASK) {
            hw->avd_piodma_irq_mask = val;
        }
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVE_SRAM) {
        hw->ave_sram_writes++;
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVE_CORE && off == AVE_CORE_REG_SOFT_RESET && val != 0u) {
        hw->ave_soft_resets++;
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVE_MBOX) {
        if (off == AVE_MBOX_IRQ_CLEAR) {
            hw->ave_irq_stat &= ~val;
        } else if (off == AVE_MBOX_A2I_SEND1) {
            /* Auto-respond to RTKit HELLO & EP_START handshakes */
            uint8_t ep = (uint8_t)((val >> 24u) & 0xFFu);
            uint8_t op = (uint8_t)((val >> 16u) & 0xFFu);
            if (ep == AVE_RTKIT_EP_MGMT && op == AVE_RTKIT_MSG_HELLO) {
                mock_ave_push_rx(hw, AVE_RTKIT_EP_MGMT, AVE_RTKIT_MSG_HELLO_ACK, 0x000Cu);
            } else if (ep == AVE_RTKIT_EP_MGMT && op == AVE_RTKIT_MSG_EP_START) {
                mock_ave_push_rx(hw, AVE_RTKIT_EP_MGMT, AVE_RTKIT_MSG_EP_ACK, AVE_RTKIT_EP_ENCODER);
            }
        }
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AJP0) {
        if (off == AJP_REG_DOORBELL) hw->ajp_doorbells[0]++;
        if (off == AJP_REG_IRQ_STAT) hw->ajp_irq_stat[0] &= ~val;
        if (off == AJP_REG_IRQ_MASK) hw->ajp_irq_mask[0] = val;
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AJP1) {
        if (off == AJP_REG_DOORBELL) hw->ajp_doorbells[1]++;
        if (off == AJP_REG_IRQ_STAT) hw->ajp_irq_stat[1] &= ~val;
        if (off == AJP_REG_IRQ_MASK) hw->ajp_irq_mask[1] = val;
        return;
    }
    if (bank == APPLE_MEDIA_BANK_APR0) {
        if (off == APR_REG_MODE)     hw->apr_last_mode = val;
        if (off == APR_REG_DOORBELL) hw->apr_doorbells++;
        if (off == APR_REG_IRQ_STAT) hw->apr_irq_stat &= ~val;
        if (off == APR_REG_IRQ_MASK) hw->apr_irq_mask = val;
        return;
    }
}

static void mock_udelay(void *ctx, uint32_t us)
{
    (void)ctx;
    (void)us;
}

static bool mock_is_bank_mapped(void *ctx, uint32_t bank)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
    if (hw == NULL || bank >= 32u) {
        return false;
    }
    return !hw->bank_unmapped[bank];
}

static apple_media_mmio_ops_t mock_make_ops(mock_hw_t *hw)
{
    apple_media_mmio_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx     = hw;
    ops.read32  = mock_r32;
    ops.write32 = mock_w32;
    ops.udelay  = mock_udelay;
    return ops;
}

/* ==========================================================================
 * Test 1: Live-ADT T8112 / T6041 / T8103 Topology & Honest Capability Truth
 * ========================================================================== */

static void test_soc_profiles_and_ioctl_abi(void)
{
    const apple_media_soc_profile_t *m2 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);
    const apple_media_soc_profile_t *m4 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T6041);
    const apple_media_soc_profile_t *m1 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8103);

    CHECK(m2 != NULL && m4 != NULL && m1 != NULL);
    CHECK(apple_media_soc_find_by_hid("ACPI\\APM08112") == m2);
    CHECK(apple_media_soc_find_by_hid("ACPI\\APPL000E") == m2);
    CHECK(apple_media_soc_find_by_hid("ACPI\\APM06041") == m4);
    CHECK(apple_media_soc_find_by_hid("ACPI\\APM08103") == m1);

    /* Exact live-ADT Mac14,2 T8112 hardware addresses & IRQs */
    CHECK(m2->avd.aperture_base == 0x0268000000ULL);
    CHECK(m2->avd.aperture_size == 0x01404000u);
    CHECK(m2->avd.aperture_base + m2->avd.piodma_off == 0x0269070000ULL);
    CHECK(m2->avd.aperture_base + m2->avd.ctrl_off   == 0x0269100000ULL);
    CHECK(m2->avd.dart.phys_base == 0x0269010000ULL);
    CHECK(m2->avd.dart.irq_aic == 674u);
    CHECK(m2->avd.dart.active_sid_count == 3u);
    CHECK(m2->avd.irqs_aic[0] == 667u && m2->avd.irqs_aic[1] == 668u);
    CHECK(m2->avd.pmgr[0].ps_phys == 0x023B700368ULL); /* MMX */
    CHECK(m2->avd.pmgr[1].ps_phys == 0x023B700448ULL); /* AVD_SYS */

    CHECK(m2->ave.regs[0].phys_base == 0x0267100000ULL);
    CHECK(m2->ave.regs[1].phys_base == 0x0267800000ULL);
    CHECK(m2->ave.regs[2].phys_base == 0x0267050000ULL);
    CHECK(m2->ave.dart.phys_base    == 0x0267030000ULL);
    CHECK(m2->ave.dart.cpudart_base == 0x0267040000ULL);
    CHECK(m2->ave.dart.irq_aic      == 689u);
    CHECK(m2->ave.firmware_preloaded == true);
    CHECK(m2->ave.pmgr_count == 7u);

    CHECK(m2->ajp.unit_count == 2u);
    CHECK(m2->ajp.units[0].phys_base == 0x0265000000ULL && m2->ajp.units[0].irq_aic == 725u);
    CHECK(m2->ajp.units[1].phys_base == 0x0265008000ULL && m2->ajp.units[1].irq_aic == 728u);
    CHECK(m2->apr.present == true && m2->apr.reg0_base == 0x027D000000ULL);
    CHECK(m2->msr.present == true && m2->msr.reg0_base == 0x0263000000ULL);

    /* Honest M2 vs M4 Max vs M1 capability truth */
    CHECK(apple_media_soc_supports_codec(m2, APPLE_MEDIA_CODEC_H264,   APPLE_MEDIA_DIR_DECODE));
    CHECK(apple_media_soc_supports_codec(m2, APPLE_MEDIA_CODEC_HEVC,   APPLE_MEDIA_DIR_DECODE));
    CHECK(apple_media_soc_supports_codec(m2, APPLE_MEDIA_CODEC_VP9,    APPLE_MEDIA_DIR_DECODE));
    CHECK(apple_media_soc_supports_codec(m2, APPLE_MEDIA_CODEC_JPEG,   APPLE_MEDIA_DIR_DECODE));
    CHECK(apple_media_soc_supports_codec(m2, APPLE_MEDIA_CODEC_PRORES, APPLE_MEDIA_DIR_DECODE));
    CHECK(apple_media_soc_supports_codec(m2, APPLE_MEDIA_CODEC_H264,   APPLE_MEDIA_DIR_ENCODE));
    CHECK(apple_media_soc_supports_codec(m2, APPLE_MEDIA_CODEC_HEVC,   APPLE_MEDIA_DIR_ENCODE));
    CHECK(!apple_media_soc_supports_codec(m2, APPLE_MEDIA_CODEC_AV1,   APPLE_MEDIA_DIR_DECODE)); /* M2 has NO HW AV1! */

    CHECK(apple_media_soc_supports_codec(m4, APPLE_MEDIA_CODEC_AV1,    APPLE_MEDIA_DIR_DECODE)); /* M4 Max HAS HW AV1! */
    CHECK(m4->ave.engine_count == 2u && m4->apr.engine_count == 2u);
    CHECK(!apple_media_soc_supports_codec(m1, APPLE_MEDIA_CODEC_PRORES, APPLE_MEDIA_DIR_DECODE)); /* M1 base has NO ProRes */
    CHECK(!apple_media_soc_supports_codec(m1, APPLE_MEDIA_CODEC_AV1,    APPLE_MEDIA_DIR_DECODE));

    /* Dynamic M4 (T8132), M4 Pro (T6040), M4 Max (T6041) HID dispatch & multi-SZ precedence */
    const apple_media_soc_profile_t *m4_base = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8132);
    const apple_media_soc_profile_t *m4_pro  = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T6040);
    CHECK(m4_base != NULL && m4_pro != NULL);
    CHECK(apple_media_soc_find_by_hid("ACPI\\APM08132") == m4_base);
    CHECK(apple_media_soc_find_by_hid("acpi\\apm06040") == m4_pro);
    CHECK(apple_media_soc_find_by_hid("ACPI\\APPL000E ACPI\\APM08132") == m4_base);
    CHECK(apple_media_soc_find_by_hid("ACPI\\APPL000E ACPI\\APM06040") == m4_pro);
    CHECK(apple_media_soc_find_by_hid("ACPI\\APPL000E ACPI\\APM06041") == m4);
    CHECK(apple_media_soc_find_by_hid("ACPI\\UNKNOWN0") == NULL);

    CHECK(m4_base->avd.avd_version == 4u && m4_base->hw_av1_decode);
    CHECK(m4_base->pmgr_base == 0x0380700000ULL && m4_base->ave.engine_count == 1u);
    /* Live Mac16,13 (T8132 Apple M4) binary ADT verified AVD, AVE, AJP0/1, APR & MSR */
    CHECK(m4_base->avd.aperture_base == 0x03A0000000ULL && m4_base->avd.aperture_size == 0x01404000u);
    CHECK(m4_base->avd.reset_id == 0x09Du && m4_base->avd.irq_count == 2u);
    CHECK(m4_base->avd.irqs_aic[0] == 948u && m4_base->avd.irqs_aic[1] == 949u);
    CHECK(m4_base->avd.dart.phys_base == 0x03A1020000ULL && m4_base->avd.dart.size == 0x00020000u);
    CHECK(m4_base->avd.dart.dart_id == 22u && m4_base->avd.dart.irq_aic == 955u);
    CHECK(m4_base->avd.dart.vm_base == 0x010000000000ULL && m4_base->avd.dart.vm_size == 0x030000000000ULL);
    CHECK(m4_base->avd.pmgr_count == 1u && m4_base->avd.pmgr[0].ps_phys == 0x0380700580ULL);

    CHECK(m4_base->ave.reg_count == 5u);
    CHECK(m4_base->ave.regs[0].phys_base == 0x0421100000ULL && m4_base->ave.regs[0].size == 0x0045C000u);
    CHECK(m4_base->ave.regs[1].phys_base == 0x0421800000ULL && m4_base->ave.regs[1].size == 0x00800000u);
    CHECK(m4_base->ave.regs[2].phys_base == 0x0421050000ULL && m4_base->ave.regs[2].size == 0x00004000u);
    CHECK(m4_base->ave.regs[4].phys_base == 0x0420000000ULL && m4_base->ave.regs[4].size == 0x01000000u);
    CHECK(m4_base->ave.irq_count == 5u && m4_base->ave.irqs_aic[0] == 970u &&
          m4_base->ave.irqs_aic[1] == 964u && m4_base->ave.irqs_aic[2] == 963u &&
          m4_base->ave.irqs_aic[3] == 966u && m4_base->ave.irqs_aic[4] == 965u);
    CHECK(m4_base->ave.dart.phys_base == 0x0421080000ULL && m4_base->ave.dart.cpudart_base == 0x04210A0000ULL);
    CHECK(m4_base->ave.dart.dart_id == 21u && m4_base->ave.dart.irq_aic == 967u);
    CHECK(m4_base->ave.dart.vm_base == 0x010000000000ULL && m4_base->ave.dart.vm_size == 0x030000000000ULL);
    CHECK(m4_base->ave.pmgr_count == 6u && m4_base->ave.pmgr[0].ps_phys == 0x0380700308ULL);

    CHECK(m4_base->ajp.units[0].phys_base == 0x03A5000000ULL && m4_base->ajp.units[0].size == 0x00004000u);
    CHECK(m4_base->ajp.units[0].irq_aic == 1019u && m4_base->ajp.units[0].dart.phys_base == 0x03A5020000ULL);
    CHECK(m4_base->ajp.units[0].dart.size == 0x0000C000u && m4_base->ajp.units[0].dart.irq_aic == 1020u);
    CHECK(m4_base->ajp.units[0].dart.dart_id == 19u && m4_base->ajp.units[0].dart.vm_base == 0x010000000000ULL);
    CHECK(m4_base->ajp.units[1].phys_base == 0x03A5060000ULL && m4_base->ajp.units[1].size == 0x00004000u);
    CHECK(m4_base->ajp.units[1].irq_aic == 1022u && m4_base->ajp.units[1].dart.phys_base == 0x03A5080000ULL);
    CHECK(m4_base->ajp.units[1].dart.size == 0x0000C000u && m4_base->ajp.units[1].dart.irq_aic == 1023u);
    CHECK(m4_base->ajp.units[1].dart.dart_id == 20u && m4_base->ajp.units[1].dart.vm_base == 0x010000000000ULL);

    CHECK(m4_base->apr.reg0_base == 0x0281000000ULL && m4_base->apr.reg1_base == 0x0280000000ULL);
    CHECK(m4_base->apr.irq_count == 2u && m4_base->apr.irqs_aic[0] == 1147u && m4_base->apr.irqs_aic[1] == 1184u);
    CHECK(m4_base->apr.dart.phys_base == 0x0281020000ULL && m4_base->apr.dart.irq_aic == 1146u);
    CHECK(m4_base->apr.dart.dart_id == 23u && m4_base->apr.dart.active_sids[0] == 1u);
    CHECK(m4_base->apr.dart.vm_base == 0x010000000000ULL && m4_base->apr.dart.vm_size == 0x030000000000ULL);

    CHECK(m4_base->msr.reg0_base == 0x0505000000ULL && m4_base->msr.reg0_size == 0x00038000u);
    CHECK(m4_base->msr.reg1_base == 0x0505210000ULL && m4_base->msr.reg1_size == 0x00004000u);
    CHECK(m4_base->msr.reg2_base == 0x0505204000ULL && m4_base->msr.reg2_size == 0x00004000u);
    CHECK(m4_base->msr.reg3_base == 0x0504000000ULL && m4_base->msr.reg3_size == 0x00008000u);
    CHECK(m4_base->msr.hw_version == 20u && m4_base->msr.irq_count == 2u);
    CHECK(m4_base->msr.irqs_aic[0] == 1040u && m4_base->msr.irqs_aic[1] == 1042u);
    CHECK(m4_base->msr.dart.phys_base == 0x0505260000ULL && m4_base->msr.dart.size == 0x00020000u);
    CHECK(m4_base->msr.dart.irq_aic == 1041u && m4_base->msr.dart.dart_id == 18u);
    CHECK(m4_base->msr.dart.vm_base == 0x010000000000ULL && m4_base->msr.dart.vm_size == 0x030000000000ULL);
    CHECK(m4_pro->avd.avd_version == 6u && m4_pro->hw_av1_decode);
    CHECK(m4_pro->ave.engine_count == 1u && m4_pro->apr.engine_count == 1u && m4_pro->msr.engine_count == 1u);
    CHECK(m4_pro->pmgr_base == 0x0502800000ULL && m4_pro->pmgr_sys_base == 0x0508300000ULL);
    CHECK(apple_media_soc_supports_codec(m4_base, APPLE_MEDIA_CODEC_AV1, APPLE_MEDIA_DIR_DECODE));
    CHECK(apple_media_soc_supports_codec(m4_pro,  APPLE_MEDIA_CODEC_AV1, APPLE_MEDIA_DIR_DECODE));

    /* T6041 live IODT ave1@85100000, apr1@85000000, scaler1@87000000 & real PMGR domains */
    CHECK(m4->ave.engine_count == 2u && m4->ave.reg1_count == 5u);
    CHECK(m4->ave.regs1[0].phys_base == 0x0285100000ULL && m4->ave.regs1[1].phys_base == 0x0285800000ULL);
    CHECK(m4->ave.dart1.phys_base == 0x02850A0000ULL && m4->ave.dart1.irq_aic == 1473u);
    CHECK(m4->ave.pmgr_count == 8u && m4->ave.pmgr1_count == 8u);
    CHECK(m4->ave.pmgr[2].ps_phys == 0x0502800278ULL && m4->ave.pmgr[3].ps_phys == 0x0502808000ULL);
    CHECK(m4->ave.pmgr1[2].ps_phys == 0x05028002A0ULL && m4->ave.pmgr1[7].ps_phys == 0x05028002C8ULL);
    CHECK(m4->avd.pmgr_count == 3u && m4->avd.pmgr[0].ps_phys == 0x0502800110ULL && m4->avd.pmgr[2].ps_phys == 0x0502800170ULL);
    CHECK(m4->ajp.pmgr_count == 3u && m4->ajp.pmgr[2].ps_phys == 0x05083003A0ULL);
    CHECK(m4->apr.engine_count == 2u && m4->apr.apr1_reg0_base == 0x0585000000ULL && m4->apr.dart1.phys_base == 0x0585020000ULL);
    CHECK(m4->apr.pmgr_count == 3u && m4->apr.pmgr1_count == 3u);
    CHECK(m4->msr.engine_count == 2u && m4->msr.msr1_reg0_base == 0x0587000000ULL && m4->msr.dart1.phys_base == 0x0587260000ULL);
    CHECK(m4->msr.pmgr_count == 4u && m4->msr.pmgr1_count == 4u);

    /* IOCTL magic & ABI constants */
    CHECK(APPLE_MEDIA_IOCTL_MAGIC == 0x414D4544u);
    CHECK(APPLE_MEDIA_ABI_VERSION == 1u);
    CHECK(IOCTL_APPLE_MEDIA_QUERY_CAPS != IOCTL_APPLE_MEDIA_SUBMIT_DECODE);
    CHECK(IOCTL_APPLE_MEDIA_WRITE_BUFFER != IOCTL_APPLE_MEDIA_READ_BUFFER);
    CHECK(IOCTL_APPLE_MEDIA_SUBMIT_JPEG != IOCTL_APPLE_MEDIA_SUBMIT_PRORES);
}

/* ==========================================================================
 * Test 2: DART-T8110 Multi-SID 16 KiB Mapping, >1 TB PA Safety & Rollback
 * ========================================================================== */

static void test_dart_t8110_and_t8020(void)
{
    mock_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    apple_media_mmio_ops_t ops = mock_make_ops(&hw);
    const apple_media_soc_profile_t *m2 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);

    /* Signature validation: PARAMS1[27:24] = LOG2_PGSZ (14 = 16 KiB, real silicon 0x9ED83020);
     * PARAMS3: PA=[29:24], VA=[21:16], MAJ=[15:8], MIN=[7:0]; PARAMS4[8:0] = NUM_SIDS */
    CHECK(apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                              0x9ED83020u, 0x30110002u,
                                              (42u << 24u) | (42u << 16u) | (2u << 8u) | 0u, 0x00100010u));
    CHECK(apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                              (14u << 24u), 0x1u,
                                              (36u << 24u) | (36u << 16u) | (1u << 8u) | 1u, 16u));
    CHECK(apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                              0x9ED83020u, 0x30110002u,
                                              (42u << 24u) | (41u << 16u) | (2u << 8u) | 0u, 1u)); /* dart-jpeg0 1 SID */
    CHECK(!apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                               (2u << 24u), 0x1u,
                                               (42u << 24u) | (41u << 16u) | (2u << 8u) | 0u, 16u)); /* Wrong PS=2 rejected */
    CHECK(!apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                               (12u << 24u), 0x1u,
                                               (42u << 24u) | (41u << 16u) | (2u << 8u) | 0u, 16u)); /* 4 KiB PS=12 rejected */
    CHECK(!apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                               (14u << 24u), 0x1u,
                                               (42u << 0u) | (36u << 8u) | (2u << 16u), 16u)); /* Legacy inverted layout rejected */
    CHECK(!apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                               (0u << 24u), 0x1u,
                                               (42u << 24u) | (41u << 16u) | (2u << 8u), 16u)); /* Zero PS rejected */
    CHECK(apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8020, (14u << 24u), 0x30110001u, 0u, 0u));
    CHECK(!apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8020, (12u << 24u), 0x1u, 0u, 0u));

    uint64_t ptes[1024];
    apple_media_dart_t dart;
    CHECK(apple_media_dart_init(&dart, &m2->avd.dart, &ops, APPLE_MEDIA_BANK_DART_AVD,
                                ptes, 1024u, 0x0000001000004000ULL) == APPLE_MEDIA_OK);
    CHECK(apple_media_dart_enable_sid(&dart, AVD_DART_SID_MAIN) == APPLE_MEDIA_OK);
    CHECK(apple_media_dart_enable_sid(&dart, AVD_DART_SID_PIODMA) == APPLE_MEDIA_OK);
    CHECK(apple_media_dart_enable_sid(&dart, AVD_DART_SID_ADSBUF) == APPLE_MEDIA_OK);
    CHECK(hw.dart_enable_streams[0] == 0x7u); /* SIDs 0, 1, 2 enabled */

    /* Map 64 KiB buffer at PA > 32 GiB (0x10_0000_4000) and > 1 TB (0x120_4000_0000) */
    uint64_t iova_a = 0ULL, iova_b = 0ULL, xlat = 0ULL;
    CHECK(apple_media_dart_map(&dart, AVD_DART_SID_MAIN, 0x0000001000004000ULL,
                               65536u, AMED_DART_PROT_RW, &iova_a) == APPLE_MEDIA_OK);
    CHECK(apple_media_dart_translate(&dart, AVD_DART_SID_MAIN, iova_a + 0x1234ULL, &xlat) == APPLE_MEDIA_OK);
    CHECK(xlat == 0x0000001000005234ULL);
    /* Wrong SID must NOT translate! */
    CHECK(apple_media_dart_translate(&dart, AVD_DART_SID_ADSBUF, iova_a, &xlat) == APPLE_MEDIA_ERR_INVALID_HANDLE);

    /* Scatter-gather > 1 TB PA */
    uint64_t sg_pas[3] = {
        0x0000012040000000ULL,
        0x0000012040010000ULL,
        0x0000012040024000ULL
    };
    CHECK(apple_media_dart_map_sg(&dart, AVD_DART_SID_ADSBUF, sg_pas, 3u,
                                  AMED_DART_PROT_READ, &iova_b) == APPLE_MEDIA_OK);
    CHECK(iova_b >= iova_a + 65536ULL + AMED_DART_PAGE_SIZE); /* Guard page present */
    CHECK(apple_media_dart_translate(&dart, AVD_DART_SID_ADSBUF, iova_b + (2ULL * 16384ULL) + 0x40ULL, &xlat) == APPLE_MEDIA_OK);
    CHECK(xlat == 0x0000012040024040ULL);

    /* Unmap & verify stale IOVA fails */
    CHECK(apple_media_dart_unmap(&dart, iova_a) == APPLE_MEDIA_OK);
    CHECK(apple_media_dart_translate(&dart, AVD_DART_SID_MAIN, iova_a, &xlat) == APPLE_MEDIA_ERR_INVALID_HANDLE);

    /* Rollback on TLB flush timeout */
    hw.dart_tlb_hang = true;
    uint64_t iova_fail = 0ULL;
    uint32_t before_cnt = dart.active_mappings;
    CHECK(apple_media_dart_map(&dart, AVD_DART_SID_MAIN, 0x0000001000100000ULL,
                               16384u, AMED_DART_PROT_RW, &iova_fail) == APPLE_MEDIA_ERR_TIMEOUT);
    CHECK(dart.active_mappings == before_cnt);
    CHECK(hw.dart_tcr[0][AVD_DART_SID_MAIN] == AMED_DART_T8110_TCR_XLAT_EN);

    /* M4 (T8132 Mac16,13) 41-bit IOVA (vm_base=0x10000000000): authentic 3-level TTBR->L0->L1->L2 walk */
    {
        const apple_media_soc_profile_t *m4_base = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8132);
        mock_hw_t hw4;
        apple_media_mmio_ops_t ops4;
        uint64_t small_flat[256];
        const size_t pt_entries = 4u * AMED_DART_ENTRIES_PER_TABLE; /* L0 + L1 + 2xL2 (64 MiB) */
        const uint64_t root_pa  = 0x0000010000004000ULL;
        const uint64_t map_pa   = 0x0000012040000000ULL;
        const uint64_t map_sz   = 36ULL * 1024ULL * 1024ULL; /* Crosses L1[0] -> L1[1] inside L0[16] */
        uint64_t *pt_mem = (uint64_t *)calloc(pt_entries, sizeof(uint64_t));
        apple_media_dart_t dart4;
        uint64_t m4_iova = 0ULL, m4_pa = 0ULL;
        CHECK(m4_base != NULL && pt_mem != NULL);
        memset(&hw4, 0, sizeof(hw4));
        ops4 = mock_make_ops(&hw4);

        /* Fail-closed checks: flat buffer, NULL buffer, and >=42-bit root PA rejected */
        CHECK(apple_media_dart_init(&dart4, &m4_base->avd.dart, &ops4, APPLE_MEDIA_BANK_DART_AVD,
                                    small_flat, 256u, root_pa) == APPLE_MEDIA_ERR_NO_MEMORY);
        CHECK(apple_media_dart_init(&dart4, &m4_base->avd.dart, &ops4, APPLE_MEDIA_BANK_DART_AVD,
                                    NULL, 0u, root_pa) == APPLE_MEDIA_ERR_INVALID_ARG);
        CHECK(apple_media_dart_init(&dart4, &m4_base->avd.dart, &ops4, APPLE_MEDIA_BANK_DART_AVD,
                                    pt_mem, pt_entries, (1ULL << 42u)) == APPLE_MEDIA_ERR_OUT_OF_RANGE);
        CHECK(apple_media_dart_encode_ttbr(APPLE_MEDIA_DART_T8110, (1ULL << 42u)) == 0u);

        /* Real 3-level T8132 initialization & SID 0 activation */
        CHECK(apple_media_dart_init(&dart4, &m4_base->avd.dart, &ops4, APPLE_MEDIA_BANK_DART_AVD,
                                    pt_mem, pt_entries, root_pa) == APPLE_MEDIA_OK);
        CHECK(dart4.four_level && dart4.paged_mode);
        CHECK(dart4.iova_base == 0x010000000000ULL);
        CHECK(dart4.l0_index == 16u && dart4.l1_base_index == 0u && dart4.l2_table_count == 2u);
        CHECK(dart4.l0_table_pa == root_pa);
        CHECK(dart4.l1_table_pa == root_pa + 0x4000ULL);
        CHECK(dart4.l2_tables_pa == root_pa + 0x8000ULL);
        CHECK(apple_media_dart_enable_sid(&dart4, AVD_DART_SID_MAIN) == APPLE_MEDIA_OK);
        CHECK(hw4.dart_tcr[0][AVD_DART_SID_MAIN] ==
              (AMED_DART_T8110_TCR_XLAT_EN | AMED_DART_T8110_TCR_FOUR_LEVEL));
        CHECK(hw4.dart_ttbr[0][AVD_DART_SID_MAIN] ==
              apple_media_dart_encode_ttbr(APPLE_MEDIA_DART_T8110, root_pa));

        CHECK(apple_media_dart_map(&dart4, AVD_DART_SID_MAIN, map_pa,
                                   map_sz, AMED_DART_PROT_RW, &m4_iova) == APPLE_MEDIA_OK);
        CHECK(m4_iova == 0x010000000000ULL);

        /* Independent raw hardware DART-T8110 walk from MMIO TTBR -> L0[16] -> L1 -> L2 -> PA */
        {
            const uint64_t test_offsets[2] = { 0x000000004120ULL, (34ULL * 1024ULL * 1024ULL) + 0x1234ULL };
            const uint32_t exp_l1[2]       = { 0u, 1u };
            uint32_t hw_ttbr = hw4.dart_ttbr[0][AVD_DART_SID_MAIN];
            CHECK((hw_ttbr & AMED_DART_T8110_TTBR_VALID) != 0u);
            uint64_t walk_l0_pa = ((uint64_t)((hw_ttbr >> AMED_DART_T8110_TTBR_SHIFT) & 0x0FFFFFFFu))
                                  << AMED_DART_PAGE_SHIFT;
            CHECK(walk_l0_pa == root_pa);

            for (size_t k = 0u; k < 2u; ++k) {
                uint64_t test_iova = m4_iova + test_offsets[k];
                uint32_t l0_idx = (uint32_t)((test_iova >> 36u) & 0x7FFu);
                uint32_t l1_idx = (uint32_t)((test_iova >> 25u) & 0x7FFu);
                uint32_t l2_idx = (uint32_t)((test_iova >> 14u) & 0x7FFu);
                CHECK(l0_idx == 16u && l1_idx == exp_l1[k]);

                const uint64_t *l0_va = pt_mem + ((walk_l0_pa - root_pa) / sizeof(uint64_t));
                uint64_t l0e = l0_va[l0_idx];
                CHECK((l0e & AMED_DART_T8110_PTE_VALID) != 0ULL);
                uint64_t walk_l1_pa = (l0e & AMED_DART_T8110_PADDR_MASK) << AMED_DART_T8110_PADDR_SHIFT;
                CHECK(walk_l1_pa == root_pa + 0x4000ULL);

                const uint64_t *l1_va = pt_mem + ((walk_l1_pa - root_pa) / sizeof(uint64_t));
                uint64_t l1e = l1_va[l1_idx];
                CHECK((l1e & AMED_DART_T8110_PTE_VALID) != 0ULL);
                uint64_t walk_l2_pa = (l1e & AMED_DART_T8110_PADDR_MASK) << AMED_DART_T8110_PADDR_SHIFT;
                CHECK(walk_l2_pa == root_pa + 0x8000ULL + ((uint64_t)exp_l1[k] * 0x4000ULL));

                const uint64_t *l2_va = pt_mem + ((walk_l2_pa - root_pa) / sizeof(uint64_t));
                uint64_t l2e = l2_va[l2_idx];
                CHECK((l2e & AMED_DART_T8110_PTE_VALID) != 0ULL);
                CHECK((l2e & AMED_DART_T8110_SUBPAGE_FULL) == AMED_DART_T8110_SUBPAGE_FULL);
                uint64_t leaf_pa = (l2e & AMED_DART_T8110_PADDR_MASK) << AMED_DART_T8110_PADDR_SHIFT;
                uint64_t walked_pa = leaf_pa | (test_iova & AMED_DART_PAGE_MASK);
                CHECK(walked_pa == map_pa + test_offsets[k]);

                CHECK(apple_media_dart_translate(&dart4, AVD_DART_SID_MAIN, test_iova, &m4_pa) == APPLE_MEDIA_OK);
                CHECK(m4_pa == walked_pa);
            }

            /* Prove apple_media_dart_translate actually walks L0 (clearing L0[16] faults!) */
            uint64_t saved_l0e = pt_mem[16u];
            pt_mem[16u] = 0ULL;
            CHECK(apple_media_dart_translate(&dart4, AVD_DART_SID_MAIN, m4_iova + 0x4120ULL, &m4_pa) ==
                  APPLE_MEDIA_ERR_HW_FAULT);
            pt_mem[16u] = saved_l0e;
        }

        CHECK(apple_media_dart_unmap(&dart4, m4_iova) == APPLE_MEDIA_OK);
        CHECK(dart4.active_mappings == 0u && dart4.mapped_bytes == 0ULL);
        CHECK(dart4.l1_table[0] == 0ULL && dart4.l1_table[1] == 0ULL);
        free(pt_mem);
    }
}

/* ==========================================================================
 * Helpers to Construct Exact H.264 / HEVC / VP9 / JPEG Test Bitstreams
 * ========================================================================== */

static size_t build_h264_sps_1080p(uint8_t *out, uint32_t mb_w, uint32_t mb_h, uint32_t crop_bottom_units)
{
    test_bw_t bw;
    bw_init(&bw, true);
    out[0] = 0x67u; /* nal_ref_idc=3, nal_type=7 (SPS) */
    bw_write_bits(&bw, 100u, 8u); /* profile_idc = High (100) */
    bw_write_bits(&bw, 0x00u, 8u);
    bw_write_bits(&bw, 41u, 8u);  /* level 4.1 */
    bw_write_ue(&bw, 0u);         /* sps_id = 0 */
    bw_write_ue(&bw, 1u);         /* chroma_format_idc = 1 (4:2:0) */
    bw_write_ue(&bw, 0u);         /* bit_depth_luma_minus8 = 0 */
    bw_write_ue(&bw, 0u);         /* bit_depth_chroma_minus8 = 0 */
    bw_write_bits(&bw, 0u, 1u);   /* qpprime_y_zero_transform_bypass = 0 */
    bw_write_bits(&bw, 0u, 1u);   /* seq_scaling_matrix_present = 0 */
    bw_write_ue(&bw, 0u);         /* log2_max_frame_num_minus4 = 0 -> 4 */
    bw_write_ue(&bw, 0u);         /* pic_order_cnt_type = 0 */
    bw_write_ue(&bw, 2u);         /* log2_max_pic_order_cnt_lsb_minus4 = 2 -> 6 */
    bw_write_ue(&bw, 4u);         /* max_num_ref_frames = 4 */
    bw_write_bits(&bw, 0u, 1u);   /* gaps_in_frame_num = 0 */
    bw_write_ue(&bw, mb_w - 1u);  /* pic_width_in_mbs_minus1 */
    bw_write_ue(&bw, mb_h - 1u);  /* pic_height_in_map_units_minus1 */
    bw_write_bits(&bw, 1u, 1u);   /* frame_mbs_only_flag = 1 */
    bw_write_bits(&bw, 1u, 1u);   /* direct_8x8_inference_flag = 1 */
    if (crop_bottom_units > 0u) {
        bw_write_bits(&bw, 1u, 1u); /* frame_cropping_flag = 1 */
        bw_write_ue(&bw, 0u);
        bw_write_ue(&bw, 0u);
        bw_write_ue(&bw, 0u);
        bw_write_ue(&bw, crop_bottom_units); /* 4 * 2 = 8px cropped -> 1088 - 8 = 1080! */
    } else {
        bw_write_bits(&bw, 0u, 1u);
    }
    bw_write_bits(&bw, 0u, 1u); /* vui_parameters_present = 0 */
    bw_finish_rbsp(&bw);
    memcpy(out + 1u, bw.buf, bw.byte_len);
    return 1u + bw.byte_len;
}

static size_t build_h264_pps(uint8_t *out)
{
    test_bw_t bw;
    bw_init(&bw, true);
    out[0] = 0x68u; /* nal_ref_idc=3, nal_type=8 (PPS) */
    bw_write_ue(&bw, 0u);       /* pps_id = 0 */
    bw_write_ue(&bw, 0u);       /* sps_id = 0 */
    bw_write_bits(&bw, 1u, 1u); /* entropy_coding_mode_flag = CABAC */
    bw_write_bits(&bw, 0u, 1u); /* bottom_field_pic_order = 0 */
    bw_write_ue(&bw, 0u);       /* num_slice_groups_minus1 = 0 */
    bw_write_ue(&bw, 2u);       /* num_ref_idx_l0_default_active_minus1 = 2 -> 3 */
    bw_write_ue(&bw, 0u);       /* num_ref_idx_l1_default_active_minus1 = 0 -> 1 */
    bw_write_bits(&bw, 1u, 1u); /* weighted_pred_flag = 1 */
    bw_write_bits(&bw, 2u, 2u); /* weighted_bipred_idc = 2 */
    bw_write_se(&bw, -4);       /* pic_init_qp_minus26 = -4 -> QP=22 */
    bw_write_se(&bw, 0);        /* pic_init_qs_minus26 = 0 */
    bw_write_se(&bw, -2);       /* chroma_qp_index_offset = -2 */
    bw_write_bits(&bw, 1u, 1u); /* deblocking_filter_control_present = 1 */
    bw_write_bits(&bw, 0u, 1u); /* constrained_intra_pred = 0 */
    bw_write_bits(&bw, 0u, 1u); /* redundant_pic_cnt_present = 0 */
    bw_write_bits(&bw, 1u, 1u); /* transform_8x8_mode_flag = 1 */
    bw_finish_rbsp(&bw);
    memcpy(out + 1u, bw.buf, bw.byte_len);
    return 1u + bw.byte_len;
}

static size_t build_h264_idr_slice(uint8_t *out)
{
    test_bw_t bw;
    bw_init(&bw, true);
    out[0] = 0x65u; /* nal_ref_idc=3, nal_type=5 (IDR) */
    bw_write_ue(&bw, 0u);       /* first_mb_in_slice = 0 */
    bw_write_ue(&bw, 7u);       /* slice_type = 7 (All-I -> normalized 2) */
    bw_write_ue(&bw, 0u);       /* pps_id = 0 */
    bw_write_bits(&bw, 0u, 4u); /* frame_num = 0 (4 bits) */
    bw_write_ue(&bw, 1u);       /* idr_pic_id = 1 */
    bw_write_bits(&bw, 0u, 6u); /* pic_order_cnt_lsb = 0 (6 bits) */
    bw_finish_rbsp(&bw);
    memcpy(out + 1u, bw.buf, bw.byte_len);
    return 1u + bw.byte_len;
}

static size_t build_hevc_sps_4k_main10(uint8_t *out)
{
    test_bw_t bw;
    bw_init(&bw, true);
    out[0] = (uint8_t)(AVD_HEVC_NAL_SPS << 1u); /* type=33 */
    out[1] = 0x01u; /* temporal_id_plus1 = 1 */
    bw_write_bits(&bw, 0u, 4u);   /* vps_id = 0 */
    bw_write_bits(&bw, 0u, 3u);   /* max_sub_layers_minus1 = 0 */
    bw_write_bits(&bw, 1u, 1u);   /* temporal_id_nesting_flag */
    /* profile_tier_level */
    bw_write_bits(&bw, 0u, 2u);   /* profile_space */
    bw_write_bits(&bw, 0u, 1u);   /* tier_flag */
    bw_write_bits(&bw, 2u, 5u);   /* general_profile_idc = 2 (Main 10!) */
    bw_write_bits(&bw, 0x20000000u, 32u); /* compatibility flags */
    bw_write_bits(&bw, 0u, 24u);  /* constraint flags hi */
    bw_write_bits(&bw, 0u, 24u);  /* constraint flags lo */
    bw_write_bits(&bw, 153u, 8u); /* level 5.1 (153) */
    bw_write_ue(&bw, 0u);         /* sps_id = 0 */
    bw_write_ue(&bw, 1u);         /* chroma_format_idc = 1 (4:2:0) */
    bw_write_ue(&bw, 3840u);      /* pic_width_in_luma_samples */
    bw_write_ue(&bw, 2160u);      /* pic_height_in_luma_samples */
    bw_write_bits(&bw, 0u, 1u);   /* conformance_window_flag = 0 */
    bw_write_ue(&bw, 2u);         /* bit_depth_luma_minus8 = 2 -> 10-bit! */
    bw_write_ue(&bw, 2u);         /* bit_depth_chroma_minus8 = 2 -> 10-bit! */
    bw_write_ue(&bw, 4u);         /* log2_max_pic_order_cnt_lsb_minus4 = 4 -> 8 */
    bw_write_bits(&bw, 0u, 1u);   /* sub_layer_ordering_info_present = 0 */
    bw_write_ue(&bw, 4u);         /* max_dec_pic_buffering_minus1 */
    bw_write_ue(&bw, 2u);         /* max_num_reorder_pics */
    bw_write_ue(&bw, 0u);         /* max_latency_increase_plus1 */
    bw_write_ue(&bw, 0u);         /* log2_min_luma_cb_size_minus3 = 0 (8) */
    bw_write_ue(&bw, 3u);         /* log2_diff_max_min = 3 -> CTB = 64! */
    bw_finish_rbsp(&bw);
    memcpy(out + 2u, bw.buf, bw.byte_len);
    return 2u + bw.byte_len;
}

static size_t build_vp9_keyframe(uint8_t *out, uint8_t profile, uint32_t w, uint32_t h)
{
    test_bw_t bw;
    bw_init(&bw, false);
    bw_write_bits(&bw, 2u, 2u);              /* frame_marker = 2 */
    bw_write_bits(&bw, profile & 1u, 1u);    /* profile_low_bit */
    bw_write_bits(&bw, (profile >> 1u) & 1u, 1u); /* profile_high_bit */
    if (profile == 3u) {
        bw_write_bits(&bw, 0u, 1u);
    }
    bw_write_bits(&bw, 0u, 1u);              /* show_existing_frame = 0 */
    bw_write_bits(&bw, 0u, 1u);              /* frame_type = KEY_FRAME (0) */
    bw_write_bits(&bw, 1u, 1u);              /* show_frame = 1 */
    bw_write_bits(&bw, 0u, 1u);              /* error_resilient_mode = 0 */
    bw_write_bits(&bw, 0x49u, 8u);           /* VP9 sync code */
    bw_write_bits(&bw, 0x83u, 8u);
    bw_write_bits(&bw, 0x42u, 8u);
    if (profile >= 2u) {
        bw_write_bits(&bw, 0u, 1u);          /* ten_or_twelve_bit = 0 (10-bit) */
    }
    bw_write_bits(&bw, 2u, 3u);              /* color_space = BT.709 */
    bw_write_bits(&bw, 0u, 1u);              /* color_range = studio */
    bw_write_bits(&bw, w - 1u, 16u);         /* width_minus_1 */
    bw_write_bits(&bw, h - 1u, 16u);         /* height_minus_1 */
    bw_write_bits(&bw, 0u, 1u);              /* render_and_frame_size_different = 0 */
    bw_flush_zero(&bw);
    memcpy(out, bw.buf, bw.byte_len);
    return bw.byte_len;
}

/* ==========================================================================
 * Test 3: AVD Bitstream Parsers, CM3 Instruction Builders, Ring & Watchdog
 * ========================================================================== */

static void test_avd_engine_and_parsers(void)
{
    mock_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    apple_media_mmio_ops_t ops = mock_make_ops(&hw);
    const apple_media_soc_profile_t *m2 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);

    /* Construct full H.264 Annex-B AU: [00 00 00 01] SPS [00 00 01] PPS [00 00 00 01] IDR */
    uint8_t sps_nal[128], pps_nal[64], idr_nal[64], au[384];
    size_t sps_len = build_h264_sps_1080p(sps_nal, 120u, 68u, 4u); /* 1920x1088 cropped by 8 -> 1920x1080 */
    size_t pps_len = build_h264_pps(pps_nal);
    size_t idr_len = build_h264_idr_slice(idr_nal);

    size_t off = 0u;
    au[off++] = 0u; au[off++] = 0u; au[off++] = 0u; au[off++] = 1u;
    memcpy(au + off, sps_nal, sps_len); off += sps_len;
    au[off++] = 0u; au[off++] = 0u; au[off++] = 1u;
    memcpy(au + off, pps_nal, pps_len); off += pps_len;
    au[off++] = 0u; au[off++] = 0u; au[off++] = 0u; au[off++] = 1u;
    memcpy(au + off, idr_nal, idr_len); off += idr_len;

    avd_nal_span_t nals[8];
    uint32_t ncnt = 0u;
    CHECK(apple_avd_scan_annexb(au, off, false, nals, 8u, &ncnt) == APPLE_MEDIA_OK);
    CHECK(ncnt == 3u);
    CHECK(nals[0].nal_type == AVD_H264_NAL_SPS);
    CHECK(nals[1].nal_type == AVD_H264_NAL_PPS);
    CHECK(nals[2].nal_type == AVD_H264_NAL_IDR_SLICE);

    avd_h264_sps_t sps;
    avd_h264_pps_t pps;
    avd_h264_slice_hdr_t sl;
    CHECK(apple_avd_parse_h264_sps(au + nals[0].offset, nals[0].length, &sps) == APPLE_MEDIA_OK);
    CHECK(sps.valid && sps.profile_idc == 100u && sps.level_idc == 41u);
    CHECK(sps.width == 1920u && sps.height == 1080u && sps.bit_depth_luma == 8u);

    CHECK(apple_avd_parse_h264_pps(au + nals[1].offset, nals[1].length, sps.chroma_format_idc, &pps) == APPLE_MEDIA_OK);
    CHECK(pps.valid && pps.cabac_flag == 1u && pps.pic_init_qp == 22 && pps.transform_8x8_mode == 1u);

    CHECK(apple_avd_parse_h264_slice_hdr(au + nals[2].offset, nals[2].length, &sps, &pps, &sl) == APPLE_MEDIA_OK);
    CHECK(sl.valid && sl.is_idr && sl.slice_type == 2u && sl.idr_pic_id == 1u);

    /* Build H.264 cm3 instruction stream */
    avd_decode_job_io_t io;
    memset(&io, 0, sizeof(io));
    io.bitstream_iova   = 0x00010000ULL;
    io.bitstream_len    = (uint32_t)off;
    io.output_stride    = 1920u; /* 1920 % 64 == 0 */
    io.output_y_iova    = 0x00100000ULL;
    io.output_uv_iova   = 0x00300000ULL;
    io.ads_scratch_iova = 0x00500000ULL;
    io.ref_count        = 1u;
    io.ref_iovas[0]     = 0x00600000ULL;

    avd_cm3_inst_stream_t inst_h264;
    CHECK(apple_avd_build_cm3_h264_inst(&sps, &pps, &sl, &io, &inst_h264) == APPLE_MEDIA_OK);
    CHECK(inst_h264.word_count >= 18u);
    CHECK(inst_h264.words[0] == AVD_CM3_INST_MAGIC);
    CHECK(inst_h264.words[inst_h264.word_count - 1u] == AVD_CM3_INST_COMMIT_SENTINEL);

    /* Misaligned stride rejected */
    io.output_stride = 1924u;
    CHECK(apple_avd_build_cm3_h264_inst(&sps, &pps, &sl, &io, &inst_h264) == APPLE_MEDIA_ERR_MISALIGNED);
    io.output_stride = 1920u;

    /* HEVC Main 10 4K SPS -> cm3_h265 P010 */
    uint8_t hevc_sps_nal[128];
    size_t hevc_sps_len = build_hevc_sps_4k_main10(hevc_sps_nal);
    avd_hevc_sps_t hsps;
    CHECK(apple_avd_parse_hevc_sps(hevc_sps_nal, hevc_sps_len, &hsps) == APPLE_MEDIA_OK);
    CHECK(hsps.valid && hsps.general_profile_idc == 2u && hsps.bit_depth_luma == 10u);
    CHECK(hsps.width == 3840u && hsps.height == 2160u && hsps.ctb_size == 64u);

    io.output_stride = 7680u; /* 3840 * 2 (P010), 64B aligned */
    io.output_p010   = true;
    avd_cm3_inst_stream_t inst_hevc;
    CHECK(apple_avd_build_cm3_h265_inst(&hsps, &io, &inst_hevc) == APPLE_MEDIA_OK);
    CHECK(inst_hevc.codec == APPLE_MEDIA_CODEC_HEVC && inst_hevc.word_count >= 16u);

    /* VP9 Profile 0 (720p) & Profile 2 (4K 10-bit) */
    uint8_t vp9_p0[32], vp9_p2[32];
    size_t vp9_p0_len = build_vp9_keyframe(vp9_p0, 0u, 1280u, 720u);
    size_t vp9_p2_len = build_vp9_keyframe(vp9_p2, 2u, 3840u, 2160u);
    avd_vp9_frame_hdr_t vh0, vh2;
    CHECK(apple_avd_parse_vp9_hdr(vp9_p0, vp9_p0_len, &vh0) == APPLE_MEDIA_OK);
    CHECK(vh0.valid && vh0.is_keyframe && vh0.profile == 0u && vh0.bit_depth == 8u &&
          vh0.width == 1280u && vh0.height == 720u);
    CHECK(apple_avd_parse_vp9_hdr(vp9_p2, vp9_p2_len, &vh2) == APPLE_MEDIA_OK);
    CHECK(vh2.valid && vh2.is_keyframe && vh2.profile == 2u && vh2.bit_depth == 10u &&
          vh2.width == 3840u && vh2.height == 2160u);

    avd_cm3_inst_stream_t inst_vp9;
    CHECK(apple_avd_build_cm3_vp9_inst(&vh2, &io, &inst_vp9) == APPLE_MEDIA_OK);
    CHECK(inst_vp9.codec == APPLE_MEDIA_CODEC_VP9);

    /* Malformed/truncated bitstream fuzz rejection */
    uint8_t junk[8] = { 0x67u, 0xFFu, 0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u };
    CHECK(apple_avd_parse_h264_sps(junk, sizeof(junk), &sps) == APPLE_MEDIA_ERR_BITSTREAM);
    CHECK(apple_avd_parse_vp9_hdr(junk, sizeof(junk), &vh0) == APPLE_MEDIA_ERR_BITSTREAM);

    /* Full AVD engine power-on, CM3 firmware load, 40-frame ring wrap, IRQ & watchdog recovery */
    uint64_t ptes[512];
    apple_avd_engine_t avd;
    CHECK(apple_avd_init(&avd, m2, &ops, ptes, 512u, 0x0000001000200000ULL) == APPLE_MEDIA_OK);
    CHECK(apple_avd_power_on(&avd) == APPLE_MEDIA_OK);
    /* Verify parent-first PMGR order: MMX (0x0368) then AVD_SYS (0x0448) */
    CHECK(hw.pmgr_order_count == 2u);
    CHECK(hw.pmgr_order_log[0] == ((APPLE_MEDIA_BANK_PMGR << 16u) | 0x0368u));
    CHECK(hw.pmgr_order_log[1] == ((APPLE_MEDIA_BANK_PMGR << 16u) | 0x0448u));

    /* Oversized CM3 firmware rejected; valid firmware transitions state to READY */
    uint32_t cm3_fw[16] = { 0x2000C000u, 0x00000101u, 0xBF00BF00u };
    CHECK(apple_avd_load_cm3_firmware(&avd, cm3_fw, 100000u) == APPLE_MEDIA_ERR_OUT_OF_RANGE);
    CHECK(apple_avd_load_cm3_firmware(&avd, cm3_fw, 16u) == APPLE_MEDIA_OK);
    CHECK(avd.state == APPLE_AVD_STATE_READY && hw.avd_code_words_written == 16u);

    /* Submit 40 frames through 32-slot ring (verifies wrap-around & fence signaling) */
    for (uint32_t f = 0u; f < 40u; ++f) {
        uint64_t fence = 0ULL;
        uint32_t done  = 0u;
        bool signaled  = false;
        CHECK(apple_avd_submit(&avd, 1u, &inst_h264, 1000ULL + f, &fence) == APPLE_MEDIA_OK);
        CHECK(fence == (uint64_t)(f + 1u));
        hw.avd_mbox_flag_stat = AVD_MBOX_FLAG_DECODE_DONE;
        hw.avd_mbox_rx_msg0   = (uint32_t)fence;
        hw.avd_mbox_rx_msg1   = 0u;
        CHECK(apple_avd_handle_irq(&avd, &done) == APPLE_MEDIA_OK);
        CHECK(done == 1u);
        CHECK(apple_avd_check_fence(&avd, fence, &signaled) == APPLE_MEDIA_OK && signaled);
    }
    CHECK(avd.frames_submitted == 40ULL && avd.frames_completed == 40ULL && avd.in_flight == 0u);

    /* Reject AV1 on M2 T8112 cleanly */
    avd_cm3_inst_stream_t bogus_av1 = inst_h264;
    bogus_av1.codec = APPLE_MEDIA_CODEC_AV1;
    uint64_t av1_fence = 0ULL;
    CHECK(apple_avd_submit(&avd, 1u, &bogus_av1, 2000ULL, &av1_fence) == APPLE_MEDIA_ERR_UNSUPPORTED);

    /* Watchdog timeout self-healing recovery */
    uint64_t stuck_fence = 0ULL;
    CHECK(apple_avd_submit(&avd, 1u, &inst_h264, 5000ULL, &stuck_fence) == APPLE_MEDIA_OK);
    CHECK(apple_avd_watchdog_check(&avd, 6000ULL) == APPLE_MEDIA_OK); /* < 2000ms */
    CHECK(apple_avd_watchdog_check(&avd, 7000ULL) == APPLE_MEDIA_ERR_TIMEOUT);
    {
        bool timed_out_sig = false;
        CHECK(apple_avd_check_fence(&avd, stuck_fence, &timed_out_sig) == APPLE_MEDIA_ERR_HW_FAULT && timed_out_sig);
    }
    CHECK(avd.watchdog_resets == 1ULL && avd.in_flight == 0u && avd.state == APPLE_AVD_STATE_READY);
    CHECK(hw.avd_soft_resets >= 1u);

    CHECK(apple_avd_power_off(&avd) == APPLE_MEDIA_OK);
}

/* ==========================================================================
 * Test 4: AVE2 Encoder Control Plane (PMGR DAG, Stride, RC, RTKit, Watchdog)
 * ========================================================================== */

static void test_ave_and_ajp_engines(void)
{
    mock_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    apple_media_mmio_ops_t ops = mock_make_ops(&hw);
    const apple_media_soc_profile_t *m2 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);

    /* Surface layout & strict 64B stride validator */
    uint32_t stride = 0u, uv_off = 0u;
    uint64_t total = 0ULL;
    CHECK(apple_ave_calc_surface_layout(1920u, 1080u, APPLE_MEDIA_PIXFMT_NV12,
                                        &stride, &uv_off, &total) == APPLE_MEDIA_OK);
    CHECK(stride == 1920u && uv_off == (1920u * 1080u) && (total & AMED_DART_PAGE_MASK) == 0ULL);

    ave_surface_desc_t surf;
    memset(&surf, 0, sizeof(surf));
    surf.pixfmt      = APPLE_MEDIA_PIXFMT_NV12;
    surf.width       = 1920u;
    surf.height      = 1080u;
    surf.stride      = stride;
    surf.y_offset    = 0u;
    surf.uv_offset   = uv_off;
    surf.iova_base   = 0x0800100000ULL;
    surf.buffer_size = total;
    CHECK(apple_ave_validate_surface(m2, &surf) == APPLE_MEDIA_OK);

    /* Reject misaligned stride, overlapping UV, undersized buffer, non-16K IOVA */
    surf.stride = 1922u;
    CHECK(apple_ave_validate_surface(m2, &surf) == APPLE_MEDIA_ERR_MISALIGNED);
    surf.stride = stride;
    surf.uv_offset = uv_off - 64u;
    CHECK(apple_ave_validate_surface(m2, &surf) == APPLE_MEDIA_ERR_MISALIGNED);
    surf.uv_offset = uv_off;
    surf.buffer_size = total - 16384u;
    CHECK(apple_ave_validate_surface(m2, &surf) == APPLE_MEDIA_ERR_BUFFER_TOO_SMALL);
    surf.buffer_size = total;

    /* Pack CBR / VBR / CQP rate-control packets */
    ave_rc_params_t rc;
    memset(&rc, 0, sizeof(rc));
    rc.codec              = APPLE_MEDIA_CODEC_H264;
    rc.rc_mode            = APPLE_MEDIA_RC_CBR;
    rc.width              = 1920u;
    rc.height             = 1080u;
    rc.fps_num            = 60000u;
    rc.fps_den            = 1001u;
    rc.target_bitrate_bps = 12000000u;
    rc.qp_init            = 24u;
    rc.qp_min             = 14u;
    rc.qp_max             = 44u;
    rc.gop_length         = 120u;
    rc.b_frame_count      = 0u;
    rc.profile_idc        = 100u;
    rc.level_idc          = 42u;
    rc.cabac_enable       = true;
    rc.low_latency        = true;
    rc.force_idr          = true;

    ave_enc_cmd_packet_t cmd;
    CHECK(apple_ave_pack_enc_cmd(m2, &surf, &rc, 0x0800800000ULL, 1048576u, &cmd) == APPLE_MEDIA_OK);
    CHECK(cmd.magic == AVE_CMD_MAGIC);
    CHECK(cmd.vbv_buffer_bits == 6000000u);  /* Low-latency 0.5s VBV */
    CHECK(cmd.vbv_init_bits == 4500000u);    /* Exact 75% integer HRD fullness */
    CHECK((cmd.gop_fps_pack >> 16u) == 60u); /* Rounded 60000/1001 == 60 */

    /* H.264 + P010 must be rejected; HEVC + P010 must succeed */
    surf.pixfmt = APPLE_MEDIA_PIXFMT_P010;
    CHECK(apple_ave_calc_surface_layout(1920u, 1080u, APPLE_MEDIA_PIXFMT_P010,
                                        &surf.stride, &surf.uv_offset, &surf.buffer_size) == APPLE_MEDIA_OK);
    CHECK(apple_ave_pack_enc_cmd(m2, &surf, &rc, 0x0800800000ULL, 1048576u, &cmd) == APPLE_MEDIA_ERR_UNSUPPORTED);
    rc.codec = APPLE_MEDIA_CODEC_HEVC;
    rc.rc_mode = APPLE_MEDIA_RC_VBR;
    rc.max_bitrate_bps = 18000000u;
    CHECK(apple_ave_pack_enc_cmd(m2, &surf, &rc, 0x0800800000ULL, 1048576u, &cmd) == APPLE_MEDIA_OK);
    CHECK(cmd.max_bitrate_bps == 18000000u);

    /* AVE2 boot sequence: requires verified pre-loaded __TEXT;__DATA segments */
    uint64_t ave_ptes[512];
    apple_ave_engine_t ave;
    CHECK(apple_ave_init(&ave, m2, &ops, ave_ptes, 512u, 0x0000001000300000ULL) == APPLE_MEDIA_OK);
    CHECK(apple_ave_power_on_and_boot(&ave) == APPLE_MEDIA_ERR_STATE); /* Missing preloaded FW */

    ave_fw_segment_t text_seg = { 0x00000008008E0000ULL, 0x0000000800000000ULL, 0x000D0000ULL };
    ave_fw_segment_t data_seg = { 0x00000008018F4000ULL, 0x00000008000D0000ULL, 0x00128000ULL };
    CHECK(apple_ave_set_preloaded_fw(&ave, &text_seg, &data_seg) == APPLE_MEDIA_OK);
    CHECK(apple_ave_power_on_and_boot(&ave) == APPLE_MEDIA_OK);
    CHECK(ave.state == APPLE_AVE_STATE_READY);
    /* Verify 7-domain PMGR parent-first DAG order */
    CHECK(hw.pmgr_order_count == 7u);
    CHECK(hw.pmgr_order_log[0] == ((APPLE_MEDIA_BANK_PMGR << 16u) | 0x0358u));      /* RMX1 */
    CHECK(hw.pmgr_order_log[1] == ((APPLE_MEDIA_BANK_PMGR << 16u) | 0x0440u));      /* VENC_SYS */
    CHECK(hw.pmgr_order_log[2] == ((APPLE_MEDIA_BANK_PMGR_VENC << 16u) | 0x0000u)); /* VENC_DMA */
    CHECK(hw.pmgr_order_log[6] == ((APPLE_MEDIA_BANK_PMGR_VENC << 16u) | 0x0020u)); /* VENC_ME1 */

    /* Submit encode + simulate RTKit ENC_DONE completion IRQ */
    uint64_t enc_fence = 0ULL;
    CHECK(apple_ave_submit_encode(&ave, 1u, &cmd, 1000ULL, &enc_fence) == APPLE_MEDIA_OK);
    CHECK(enc_fence == 1ULL && hw.ave_sram_writes == (sizeof(cmd) / 4u));
    mock_ave_push_rx(&hw, AVE_RTKIT_EP_ENCODER, AVE_RTKIT_MSG_ENC_DONE, 48120u);
    uint32_t ave_done = 0u;
    CHECK(apple_ave_handle_irq(&ave, &ave_done) == APPLE_MEDIA_OK && ave_done == 1u);
    bool enc_sig = false;
    uint32_t enc_bytes = 0u;
    CHECK(apple_ave_check_fence(&ave, enc_fence, &enc_sig, &enc_bytes) == APPLE_MEDIA_OK);
    CHECK(enc_sig && enc_bytes == 48120u);

    /* AVE watchdog timeout reset */
    CHECK(apple_ave_submit_encode(&ave, 1u, &cmd, 2000ULL, &enc_fence) == APPLE_MEDIA_OK);
    CHECK(apple_ave_watchdog_check(&ave, 4500ULL) == APPLE_MEDIA_ERR_TIMEOUT);
    {
        bool ave_timed_out_sig = false;
        uint32_t ave_timed_out_bytes = 99u;
        CHECK(apple_ave_check_fence(&ave, enc_fence, &ave_timed_out_sig, &ave_timed_out_bytes) == APPLE_MEDIA_ERR_HW_FAULT);
        CHECK(ave_timed_out_sig && ave_timed_out_bytes == 0u);
    }
    CHECK(ave.watchdog_resets == 1ULL && hw.ave_soft_resets == 1u && ave.in_flight == 0u);
    CHECK(apple_ave_power_off(&ave) == APPLE_MEDIA_OK);

    /* AJP Dual JPEG Decoder (`jpeg0` + `jpeg1`) */
    /* Minimal valid Baseline SOF0 640x480 4:2:0 JPEG header + SOS */
    const uint8_t jpeg_420[] = {
        0xFFu, 0xD8u,                               /* SOI */
        0xFFu, 0xC0u, 0x00u, 0x11u,                 /* SOF0 len=17 */
        0x08u, 0x01u, 0xE0u, 0x02u, 0x80u, 0x03u,   /* 8-bit, 480x640, 3 comps */
        0x01u, 0x22u, 0x00u,                        /* Y: 2x2 */
        0x02u, 0x11u, 0x01u,                        /* Cb: 1x1 */
        0x03u, 0x11u, 0x01u,                        /* Cr: 1x1 */
        0xFFu, 0xDAu, 0x00u, 0x0Cu,                 /* SOS len=12 */
        0x03u, 0x01u, 0x00u, 0x02u, 0x11u, 0x03u, 0x11u, 0x00u, 0x3Fu, 0x00u,
        0x00u, 0xFFu, 0xD9u
    };
    ajp_jpeg_hdr_t jhdr;
    CHECK(apple_ajp_parse_jpeg_hdr(jpeg_420, sizeof(jpeg_420), &jhdr) == APPLE_MEDIA_OK);
    CHECK(jhdr.valid && jhdr.width == 640u && jhdr.height == 480u &&
          jhdr.subsampling == AJP_SUBSAMPLE_420);

    /* Progressive SOF2 rejected cleanly */
    uint8_t jpeg_prog[sizeof(jpeg_420)];
    memcpy(jpeg_prog, jpeg_420, sizeof(jpeg_420));
    jpeg_prog[3] = 0xC2u;
    CHECK(apple_ajp_parse_jpeg_hdr(jpeg_prog, sizeof(jpeg_prog), &jhdr) == APPLE_MEDIA_ERR_UNSUPPORTED);

    uint64_t jpte0[64], jpte1[64];
    apple_ajp_engine_t ajp;
    CHECK(apple_ajp_init(&ajp, m2, &ops, jpte0, 64u, 0x1000400000ULL,
                         jpte1, 64u, 0x1000440000ULL) == APPLE_MEDIA_OK);
    CHECK(apple_ajp_power_on(&ajp) == APPLE_MEDIA_OK);
    uint32_t u0 = 99u, u1 = 99u, u2 = 99u;
    uint64_t jf0 = 0ULL, jf1 = 0ULL, jf2 = 0ULL;
    CHECK(apple_ajp_parse_jpeg_hdr(jpeg_420, sizeof(jpeg_420), &jhdr) == APPLE_MEDIA_OK);
    CHECK(apple_ajp_submit_decode(&ajp, &jhdr, 0x10000ULL, sizeof(jpeg_420),
                                  0x20000ULL, 0x70000ULL, 640u, &u0, &jf0) == APPLE_MEDIA_OK);
    CHECK(apple_ajp_submit_decode(&ajp, &jhdr, 0x14000ULL, sizeof(jpeg_420),
                                  0x90000ULL, 0xE0000ULL, 640u, &u1, &jf1) == APPLE_MEDIA_OK);
    CHECK(u0 == 0u && u1 == 1u); /* Round-robin jpeg0 -> jpeg1 */
    CHECK(apple_ajp_submit_decode(&ajp, &jhdr, 0x18000ULL, sizeof(jpeg_420),
                                  0x100000ULL, 0x150000ULL, 640u, &u2, &jf2) == APPLE_MEDIA_ERR_BUSY);

    bool jdone = false;
    hw.ajp_irq_stat[0] = AJP_IRQ_DONE;
    CHECK(apple_ajp_handle_irq(&ajp, 0u, &jdone) == APPLE_MEDIA_OK && jdone);
    CHECK(ajp.total_completed == 1ULL);
    CHECK(apple_ajp_power_off(&ajp) == APPLE_MEDIA_OK);
}

/* ==========================================================================
 * Test 5: Portable MFT Core State Machine (Decoder + Encoder + SW Fallback)
 * ========================================================================== */

static apple_media_status_t mock_mft_hw_proc(void *ctx,
                                             amed_mft_role_t role,
                                             const amed_mft_media_type_t *in_type,
                                             const amed_mft_media_type_t *out_type,
                                             const uint8_t *in_data,
                                             uint32_t in_len,
                                             uint8_t *out_data,
                                             uint32_t out_cap,
                                             uint32_t *out_written,
                                             bool *out_clean_point)
{
    uint32_t *calls = (uint32_t *)ctx;
    (void)role; (void)in_type; (void)out_type; (void)in_data;
    if (out_cap < 32u) {
        return APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
    }
    memset(out_data, 0xA5, 32u);
    *out_written     = (in_len < 32u) ? in_len : 32u;
    *out_clean_point = true;
    (*calls)++;
    return APPLE_MEDIA_OK;
}

static apple_media_status_t mock_mft_sw_fallback(void *ctx,
                                                 amed_mft_role_t role,
                                                 const amed_mft_media_type_t *in_type,
                                                 const amed_mft_media_type_t *out_type,
                                                 const uint8_t *in_data,
                                                 uint32_t in_len,
                                                 uint8_t *out_data,
                                                 uint32_t out_cap,
                                                 uint32_t *out_written,
                                                 bool *out_clean_point)
{
    (void)ctx; (void)role; (void)in_type; (void)out_type; (void)in_data; (void)in_len;
    if (out_cap < 16u) {
        return APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
    }
    memset(out_data, 0x5A, 16u);
    *out_written     = 16u;
    *out_clean_point = true;
    return APPLE_MEDIA_OK;
}

static void test_mft_core_state_machine(void)
{
    const apple_media_soc_profile_t *m2 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);
    uint32_t hw_calls = 0u;
    amed_mft_backend_ops_t bops = { &hw_calls, mock_mft_hw_proc, mock_mft_sw_fallback };

    /* 1. Decoder MFT without SW fallback on M2: enumerates H.264, HEVC, VP9 (NOT AV1) */
    amed_mft_ctx_t dec;
    CHECK(apple_mft_init(&dec, m2, AMED_MFT_ROLE_DECODER, &bops, false) == AMED_MFT_OK);
    amed_mft_media_type_t mt;
    CHECK(apple_mft_get_input_available_type(&dec, 0u, &mt) == AMED_MFT_OK && mt.codec == APPLE_MEDIA_CODEC_H264);
    CHECK(apple_mft_get_input_available_type(&dec, 1u, &mt) == AMED_MFT_OK && mt.codec == APPLE_MEDIA_CODEC_HEVC);
    CHECK(apple_mft_get_input_available_type(&dec, 2u, &mt) == AMED_MFT_OK && mt.codec == APPLE_MEDIA_CODEC_VP9);
    CHECK(apple_mft_get_input_available_type(&dec, 3u, &mt) == AMED_MFT_NO_MORE_TYPES);

    /* Configure H.264 AVCC (4-byte length-prefixed) 1280x720 -> NV12 */
    amed_mft_media_type_t in_t, out_t;
    memset(&in_t, 0, sizeof(in_t));
    in_t.codec                = APPLE_MEDIA_CODEC_H264;
    in_t.width                = 1280u;
    in_t.height               = 720u;
    in_t.fps_num              = 30u;
    in_t.fps_den              = 1u;
    in_t.avcc_length_prefixed = true;
    CHECK(apple_mft_set_input_type(&dec, &in_t) == AMED_MFT_OK);

    CHECK(apple_mft_get_output_available_type(&dec, 0u, &out_t) == AMED_MFT_OK);
    CHECK(out_t.pixfmt == APPLE_MEDIA_PIXFMT_NV12 && out_t.default_stride == 1280u);
    CHECK(apple_mft_set_output_type(&dec, &out_t) == AMED_MFT_OK);
    CHECK(apple_mft_process_message(&dec, AMED_MFT_MSG_SET_D3D_MANAGER, 1u) == AMED_MFT_OK);
    CHECK(dec.d3d_zero_copy_enabled == true);

    /* Feed AVCC-framed 1920x1080 SPS -> must trigger dynamic MF_E_TRANSFORM_STREAM_CHANGE! */
    uint8_t sps_1080[128], avcc_pkt[160];
    size_t slen = build_h264_sps_1080p(sps_1080, 120u, 68u, 4u);
    avcc_pkt[0] = 0u; avcc_pkt[1] = 0u; avcc_pkt[2] = 0u; avcc_pkt[3] = (uint8_t)slen;
    memcpy(avcc_pkt + 4u, sps_1080, slen);

    amed_mft_sample_meta_t meta = { 100000ULL, 333333ULL, 0u, true, false, false, true };
    CHECK(apple_mft_process_input(&dec, avcc_pkt, (uint32_t)(4u + slen), &meta) == AMED_MFT_OK);
    CHECK(dec.pending_stream_change == true && dec.input_type.width == 1920u && dec.input_type.height == 1080u);

    uint8_t out_buf[64];
    amed_mft_sample_meta_t out_meta;
    CHECK(apple_mft_process_output(&dec, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_STREAM_CHANGE);

    /* Re-negotiate 1920x1080 NV12 output & decode */
    CHECK(apple_mft_get_output_available_type(&dec, 0u, &out_t) == AMED_MFT_OK);
    CHECK(out_t.width == 1920u && out_t.height == 1080u && out_t.default_stride == 1920u);
    CHECK(apple_mft_set_output_type(&dec, &out_t) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&dec, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_OK);
    CHECK(out_meta.pts_100ns == 100000ULL && !out_meta.used_sw_fallback && dec.hw_frames_processed == 1ULL);

    /* Drain & Flush behavior */
    CHECK(apple_mft_process_message(&dec, AMED_MFT_MSG_COMMAND_DRAIN, 0u) == AMED_MFT_OK);
    CHECK(apple_mft_process_input(&dec, avcc_pkt, (uint32_t)(4u + slen), &meta) == AMED_MFT_NOT_ACCEPTING);
    CHECK(apple_mft_process_output(&dec, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_NEED_MORE_INPUT);
    CHECK(apple_mft_process_message(&dec, AMED_MFT_MSG_COMMAND_FLUSH, 0u) == AMED_MFT_OK);
    CHECK(dec.pending_discontinuity == true);

    /* 2. Decoder MFT WITH SW fallback enabled: AV1 on M2 cleanly routes to CPU fallback! */
    amed_mft_ctx_t dec_av1;
    CHECK(apple_mft_init(&dec_av1, m2, AMED_MFT_ROLE_DECODER, &bops, true) == AMED_MFT_OK);
    CHECK(apple_mft_get_input_available_type(&dec_av1, 3u, &mt) == AMED_MFT_OK && mt.codec == APPLE_MEDIA_CODEC_AV1);
    in_t.codec                = APPLE_MEDIA_CODEC_AV1;
    in_t.avcc_length_prefixed = false;
    CHECK(apple_mft_set_input_type(&dec_av1, &in_t) == AMED_MFT_OK);
    CHECK(apple_mft_get_output_available_type(&dec_av1, 0u, &out_t) == AMED_MFT_OK);
    CHECK(apple_mft_set_output_type(&dec_av1, &out_t) == AMED_MFT_OK);
    uint8_t dummy_av1[16] = { 0x12u, 0x00u, 0x0Au, 0x0Au };
    CHECK(apple_mft_process_input(&dec_av1, dummy_av1, sizeof(dummy_av1), &meta) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&dec_av1, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_OK);
    CHECK(out_meta.used_sw_fallback == true && dec_av1.sw_fallback_frames == 1ULL);

    /* 3. Encoder MFT: NV12 -> H.264 / HEVC, and P010 -> HEVC (P010 -> H.264 rejected) */
    amed_mft_ctx_t enc;
    CHECK(apple_mft_init(&enc, m2, AMED_MFT_ROLE_ENCODER, &bops, false) == AMED_MFT_OK);
    amed_mft_media_type_t ein, eout;
    memset(&ein, 0, sizeof(ein));
    ein.pixfmt  = APPLE_MEDIA_PIXFMT_P010;
    ein.width   = 1920u;
    ein.height  = 1080u;
    ein.fps_num = 60u;
    ein.fps_den = 1u;
    CHECK(apple_mft_set_input_type(&enc, &ein) == AMED_MFT_OK);

    memset(&eout, 0, sizeof(eout));
    eout.codec  = APPLE_MEDIA_CODEC_H264;
    eout.width  = 1920u;
    eout.height = 1080u;
    CHECK(apple_mft_set_output_type(&enc, &eout) == AMED_MFT_INVALID_TYPE); /* H.264 cannot take P010 */
    eout.codec = APPLE_MEDIA_CODEC_HEVC;
    CHECK(apple_mft_set_output_type(&enc, &eout) == AMED_MFT_OK);
    uint8_t fake_yuv[64] = { 0x80u };
    CHECK(apple_mft_process_input(&enc, fake_yuv, sizeof(fake_yuv), &meta) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&enc, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_OK);
    CHECK(enc.hw_frames_processed == 1ULL && !out_meta.used_sw_fallback);
}

/* ==========================================================================
 * Test 6: COM MFT GUIDs, Registration Contract, Subtype & HRESULT Mapping
 * ========================================================================== */

static void test_mft_com_guids_and_registration(void)
{
    /* Exact GUID identity & distinctness */
    CHECK(AMED_GUID_DEVINTERFACE_APPLE_MEDIA.data1 == 0xA4E1D210u);
    CHECK(AMED_CLSID_VIDEO_DECODER_MFT.data1       == 0xA4E1D211u);
    CHECK(AMED_CLSID_VIDEO_ENCODER_MFT.data1       == 0xA4E1D212u);
    CHECK(!amed_guid_equal(&AMED_CLSID_VIDEO_DECODER_MFT, &AMED_CLSID_VIDEO_ENCODER_MFT));
    CHECK(!amed_guid_equal(&AMED_CLSID_VIDEO_DECODER_MFT, &AMED_GUID_DEVINTERFACE_APPLE_MEDIA));
    CHECK(amed_guid_equal(&AMED_CLSID_VIDEO_DECODER_MFT, &AMED_CLSID_VIDEO_DECODER_MFT));
    CHECK(!amed_guid_equal(NULL, &AMED_CLSID_VIDEO_DECODER_MFT));

    /* Registration descriptors (Sync MFT contract + HW URL + media types) */
    const amed_mft_reg_descriptor_t *dec_reg = amed_mft_get_reg_descriptor(AMED_MFT_ROLE_DECODER);
    const amed_mft_reg_descriptor_t *enc_reg = amed_mft_get_reg_descriptor(AMED_MFT_ROLE_ENCODER);
    CHECK(dec_reg != NULL && enc_reg != NULL);
    CHECK(amed_mft_get_reg_descriptor((amed_mft_role_t)99u) == NULL);

    CHECK(amed_guid_equal(&dec_reg->clsid, &AMED_CLSID_VIDEO_DECODER_MFT));
    CHECK(amed_guid_equal(&dec_reg->category, &AMED_MFT_CATEGORY_VIDEO_DECODER));
    CHECK(dec_reg->enum_flags == AMED_MFT_ENUM_FLAG_SYNCMFT);
    CHECK(dec_reg->is_async == false);
    CHECK(dec_reg->supports_dynamic_format_change == true);
    CHECK(dec_reg->d3d11_aware == true);
    CHECK(strcmp(dec_reg->friendly_name, AMED_MFT_DECODER_NAME) == 0);
    CHECK(strcmp(dec_reg->hardware_url, AMED_MFT_DECODER_HW_URL) == 0);
    CHECK(dec_reg->input_type_count == 6u);
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[0], &AMED_MF_SUBTYPE_H264));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[1], &AMED_MF_SUBTYPE_H264_ES));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[2], &AMED_MF_SUBTYPE_HEVC));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[3], &AMED_MF_SUBTYPE_HEVC_ES));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[4], &AMED_MF_SUBTYPE_VP90));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[5], &AMED_MF_SUBTYPE_AV1));
    CHECK(dec_reg->output_type_count == 2u);
    CHECK(amed_guid_equal(&dec_reg->output_subtypes[0], &AMED_MF_SUBTYPE_NV12));
    CHECK(amed_guid_equal(&dec_reg->output_subtypes[1], &AMED_MF_SUBTYPE_P010));

    CHECK(amed_guid_equal(&enc_reg->clsid, &AMED_CLSID_VIDEO_ENCODER_MFT));
    CHECK(amed_guid_equal(&enc_reg->category, &AMED_MFT_CATEGORY_VIDEO_ENCODER));
    CHECK(enc_reg->enum_flags == AMED_MFT_ENUM_FLAG_SYNCMFT);
    CHECK(enc_reg->is_async == false);
    CHECK(enc_reg->d3d11_aware == true);
    CHECK(AMED_IID_IMFDXGIDeviceManager.data1 == 0xEB533D5Du);
    CHECK(strcmp(enc_reg->friendly_name, AMED_MFT_ENCODER_NAME) == 0);
    CHECK(strcmp(enc_reg->hardware_url, AMED_MFT_ENCODER_HW_URL) == 0);
    CHECK(enc_reg->input_type_count == 2u);
    CHECK(amed_guid_equal(&enc_reg->input_subtypes[0], &AMED_MF_SUBTYPE_NV12));
    CHECK(amed_guid_equal(&enc_reg->input_subtypes[1], &AMED_MF_SUBTYPE_P010));
    CHECK(enc_reg->output_type_count == 2u);
    CHECK(amed_guid_equal(&enc_reg->output_subtypes[0], &AMED_MF_SUBTYPE_H264));
    CHECK(amed_guid_equal(&enc_reg->output_subtypes[1], &AMED_MF_SUBTYPE_HEVC));

    /* MF Subtype <-> AppleMedia Codec & PixFmt round-trips */
    bool is_es = false;
    amed_guid_t g;
    CHECK(amed_mf_subtype_to_codec(&AMED_MF_SUBTYPE_H264, &is_es) == APPLE_MEDIA_CODEC_H264 && !is_es);
    CHECK(amed_mf_subtype_to_codec(&AMED_MF_SUBTYPE_H264_ES, &is_es) == APPLE_MEDIA_CODEC_H264 && is_es);
    CHECK(amed_mf_subtype_to_codec(&AMED_MF_SUBTYPE_HEVC, &is_es) == APPLE_MEDIA_CODEC_HEVC && !is_es);
    CHECK(amed_mf_subtype_to_codec(&AMED_MF_SUBTYPE_H265, &is_es) == APPLE_MEDIA_CODEC_HEVC && !is_es);
    CHECK(amed_mf_subtype_to_codec(&AMED_MF_SUBTYPE_HEVC_ES, &is_es) == APPLE_MEDIA_CODEC_HEVC && is_es);
    CHECK(amed_mf_subtype_to_codec(&AMED_MF_SUBTYPE_VP90, &is_es) == APPLE_MEDIA_CODEC_VP9 && !is_es);
    CHECK(amed_mf_subtype_to_codec(&AMED_MF_SUBTYPE_AV1, &is_es) == APPLE_MEDIA_CODEC_AV1 && !is_es);
    CHECK(amed_mf_subtype_to_codec(&AMED_MF_SUBTYPE_NV12, &is_es) == APPLE_MEDIA_CODEC_NONE);
    CHECK(amed_mf_subtype_to_codec(NULL, &is_es) == APPLE_MEDIA_CODEC_NONE);

    CHECK(amed_codec_to_mf_subtype(APPLE_MEDIA_CODEC_H264, &g) && amed_guid_equal(&g, &AMED_MF_SUBTYPE_H264));
    CHECK(amed_codec_to_mf_subtype(APPLE_MEDIA_CODEC_HEVC, &g) && amed_guid_equal(&g, &AMED_MF_SUBTYPE_HEVC));
    CHECK(amed_codec_to_mf_subtype(APPLE_MEDIA_CODEC_VP9, &g)  && amed_guid_equal(&g, &AMED_MF_SUBTYPE_VP90));
    CHECK(amed_codec_to_mf_subtype(APPLE_MEDIA_CODEC_AV1, &g)  && amed_guid_equal(&g, &AMED_MF_SUBTYPE_AV1));
    CHECK(!amed_codec_to_mf_subtype(APPLE_MEDIA_CODEC_NONE, &g));

    CHECK(amed_mf_subtype_to_pixfmt(&AMED_MF_SUBTYPE_NV12) == APPLE_MEDIA_PIXFMT_NV12);
    CHECK(amed_mf_subtype_to_pixfmt(&AMED_MF_SUBTYPE_P010) == APPLE_MEDIA_PIXFMT_P010);
    CHECK(amed_mf_subtype_to_pixfmt(&AMED_MF_SUBTYPE_YUY2) == APPLE_MEDIA_PIXFMT_YUY2);
    CHECK(amed_mf_subtype_to_pixfmt(&AMED_MF_SUBTYPE_H264) == APPLE_MEDIA_PIXFMT_NONE);

    CHECK(amed_pixfmt_to_mf_subtype(APPLE_MEDIA_PIXFMT_NV12, &g) && amed_guid_equal(&g, &AMED_MF_SUBTYPE_NV12));
    CHECK(amed_pixfmt_to_mf_subtype(APPLE_MEDIA_PIXFMT_P010, &g) && amed_guid_equal(&g, &AMED_MF_SUBTYPE_P010));
    CHECK(amed_pixfmt_to_mf_subtype(APPLE_MEDIA_PIXFMT_YUY2, &g) && amed_guid_equal(&g, &AMED_MF_SUBTYPE_YUY2));
    CHECK(!amed_pixfmt_to_mf_subtype(APPLE_MEDIA_PIXFMT_NONE, &g));

    /* All 10 status -> Media Foundation HRESULT mappings */
    CHECK(amed_mft_status_to_hresult(AMED_MFT_OK) == AMED_HR_S_OK);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_NEED_MORE_INPUT) == AMED_HR_MF_E_TRANSFORM_NEED_MORE_INPUT);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_STREAM_CHANGE) == AMED_HR_MF_E_TRANSFORM_STREAM_CHANGE);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_NOT_ACCEPTING) == AMED_HR_MF_E_NOTACCEPTING);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_NO_MORE_TYPES) == AMED_HR_MF_E_NO_MORE_TYPES);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_INVALID_TYPE) == AMED_HR_MF_E_INVALIDMEDIATYPE);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_BAD_PARAM) == AMED_HR_E_INVALIDARG);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_BAD_STATE) == AMED_HR_MF_E_TRANSFORM_TYPE_NOT_SET);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_BUFFER_TOO_SMALL) == AMED_HR_MF_E_BUFFERTOOSMALL);
    CHECK(amed_mft_status_to_hresult(AMED_MFT_HW_ERROR) == AMED_HR_E_FAIL);
}

/* ==========================================================================
 * Test 7: Frozen "AMED" IOCTL Builders & Reply Validator
 * ========================================================================== */

static void test_mft_ioctl_marshalling_and_validation(void)
{
    apple_media_query_caps_t qc;
    amed_ioctl_build_query_caps(&qc);
    CHECK(qc.hdr.magic == APPLE_MEDIA_IOCTL_MAGIC);
    CHECK(qc.hdr.abi_version == APPLE_MEDIA_ABI_VERSION);
    CHECK(qc.hdr.struct_size == sizeof(qc));
    CHECK(qc.hdr.reserved == 0u);
    CHECK(amed_ioctl_validate_reply(&qc.hdr, (uint32_t)sizeof(qc), (uint32_t)sizeof(qc)) == APPLE_MEDIA_OK);

    /* Reply validator fault cases */
    CHECK(amed_ioctl_validate_reply(&qc.hdr, (uint32_t)sizeof(qc) - 4u, (uint32_t)sizeof(qc)) == APPLE_MEDIA_ERR_BUFFER_TOO_SMALL);
    qc.hdr.magic = 0xDEADBEEFu;
    CHECK(amed_ioctl_validate_reply(&qc.hdr, (uint32_t)sizeof(qc), (uint32_t)sizeof(qc)) == APPLE_MEDIA_ERR_BAD_MAGIC);
    qc.hdr.magic = APPLE_MEDIA_IOCTL_MAGIC;
    qc.hdr.abi_version = 99u;
    CHECK(amed_ioctl_validate_reply(&qc.hdr, (uint32_t)sizeof(qc), (uint32_t)sizeof(qc)) == APPLE_MEDIA_ERR_BAD_VERSION);
    qc.hdr.abi_version = APPLE_MEDIA_ABI_VERSION;
    qc.hdr.struct_size = 16u;
    CHECK(amed_ioctl_validate_reply(&qc.hdr, (uint32_t)sizeof(qc), (uint32_t)sizeof(qc)) == APPLE_MEDIA_ERR_INVALID_ARG);
    qc.hdr.struct_size = (uint32_t)sizeof(qc);
    qc.hdr.status = (int32_t)APPLE_MEDIA_ERR_NO_HW;
    CHECK(amed_ioctl_validate_reply(&qc.hdr, (uint32_t)sizeof(qc), (uint32_t)sizeof(qc)) == APPLE_MEDIA_ERR_NO_HW);

    /* ALLOC_BUFFER 16 KiB DART alignment & flag masking */
    apple_media_alloc_buffer_t ab;
    amed_ioctl_build_alloc_buffer(&ab, 7u, APPLE_MEDIA_BUF_BITSTREAM | 0xFF00u, 100u);
    CHECK(ab.hdr.struct_size == sizeof(ab));
    CHECK(ab.session_handle == 7u);
    CHECK(ab.usage_flags == APPLE_MEDIA_BUF_BITSTREAM);
    CHECK(ab.size_bytes == APPLE_MEDIA_PAGE_SIZE);

    amed_ioctl_build_alloc_buffer(&ab, 7u, APPLE_MEDIA_BUF_SURFACE, 0ULL);
    CHECK(ab.size_bytes == APPLE_MEDIA_PAGE_SIZE);

    /* WAIT_FENCE clamps excessive timeout to APPLE_MEDIA_MAX_WAIT_TIMEOUT_MS */
    apple_media_wait_fence_t wf;
    amed_ioctl_build_wait_fence(&wf, 7u, 42ULL, 999999u);
    CHECK(wf.hdr.struct_size == sizeof(wf));
    CHECK(wf.session_handle == 7u && wf.fence_value == 42ULL);
    CHECK(wf.timeout_ms == APPLE_MEDIA_MAX_WAIT_TIMEOUT_MS);

    /* SUBMIT_DECODE automatically sets OUTPUT_P010 for P010 surfaces */
    amed_mft_media_type_t out_p010;
    memset(&out_p010, 0, sizeof(out_p010));
    out_p010.pixfmt         = APPLE_MEDIA_PIXFMT_P010;
    out_p010.width          = 3840u;
    out_p010.height         = 2160u;
    out_p010.default_stride = 7680u;
    out_p010.uv_offset      = 7680u * 2160u;

    apple_media_submit_decode_t sd;
    amed_ioctl_build_submit_decode(&sd, 7u, 11u, 1024u, 12u, &out_p010,
                                   APPLE_MEDIA_DEC_FLAG_KEYFRAME, 500000ULL);
    CHECK(sd.hdr.struct_size == sizeof(sd));
    CHECK(sd.bitstream_buf_handle == 11u && sd.output_buf_handle == 12u);
    CHECK(sd.output_stride == 7680u && sd.output_uv_offset == (7680u * 2160u));
    CHECK((sd.decode_flags & APPLE_MEDIA_DEC_FLAG_KEYFRAME) != 0u);
    CHECK((sd.decode_flags & APPLE_MEDIA_DEC_FLAG_OUTPUT_P010) != 0u);
    CHECK(sd.pts_100ns == 500000ULL);

    /* SUBMIT_ENCODE VBR peak calculation & QP/GOP sanitization */
    amed_mft_media_type_t ein, eout;
    memset(&ein, 0, sizeof(ein));
    memset(&eout, 0, sizeof(eout));
    ein.pixfmt         = APPLE_MEDIA_PIXFMT_NV12;
    ein.width          = 1920u;
    ein.height         = 1080u;
    ein.default_stride = 1920u;
    ein.uv_offset      = 1920u * 1080u;
    eout.codec         = APPLE_MEDIA_CODEC_HEVC;
    eout.bitrate_bps   = 10000000u;

    apple_media_submit_encode_t se;
    amed_ioctl_build_submit_encode(&se, 9u, 21u, &ein, 22u, 524288u, &eout,
                                   APPLE_MEDIA_ENC_FLAG_FORCE_IDR | APPLE_MEDIA_ENC_FLAG_CABAC,
                                   APPLE_MEDIA_RC_VBR, 99u, 0u, 900000ULL);
    CHECK(se.hdr.struct_size == sizeof(se));
    CHECK(se.target_bitrate_bps == 10000000u);
    CHECK(se.max_bitrate_bps == 15000000u); /* 1.5x VBR peak */
    CHECK(se.qp_value == 24u);              /* Out-of-range 99 clamped to default 24 */
    CHECK(se.gop_length == 60u);            /* 0 clamped to default 60 */
    CHECK(se.pts_100ns == 900000ULL);

    /* WRITE_BUFFER / READ_BUFFER / SUBMIT_JPEG / SUBMIT_PRORES packet builders */
    apple_media_buffer_xfer_t xw, xr;
    amed_ioctl_build_write_buffer(&xw, 7u, 11u, 64ULL, 512u);
    CHECK(xw.hdr.magic == APPLE_MEDIA_IOCTL_MAGIC && xw.hdr.struct_size == sizeof(xw));
    CHECK(xw.session_handle == 7u && xw.buf_handle == 11u && xw.offset == 64ULL && xw.length == 512u);

    amed_ioctl_build_read_buffer(&xr, 7u, 12u, 128ULL, 256u);
    CHECK(xr.hdr.magic == APPLE_MEDIA_IOCTL_MAGIC && xr.hdr.struct_size == sizeof(xr));
    CHECK(xr.session_handle == 7u && xr.buf_handle == 12u && xr.offset == 128ULL && xr.length == 256u);

    apple_media_submit_jpeg_t sj;
    amed_ioctl_build_submit_jpeg(&sj, 8u, 3u, 0u, 100u, 4u, 0u, 640u * 480u, 640u);
    CHECK(sj.hdr.struct_size == sizeof(sj) && sj.bitstream_length == 100u && sj.output_stride == 640u);

    apple_media_submit_prores_t sp;
    amed_ioctl_build_submit_prores(&sp, 9u, APPLE_MEDIA_DIR_DECODE, 5u, 0u, 200u, 6u, 0u, 0u, 1920u, APR_PROFILE_422_HQ);
    CHECK(sp.hdr.struct_size == sizeof(sp) && sp.direction == APPLE_MEDIA_DIR_DECODE && sp.profile == APR_PROFILE_422_HQ);

    /* CREATE_SESSION routes JPEG -> AJP and ProRes -> APR automatically */
    apple_media_create_session_t cs;
    amed_mft_media_type_t jin = { 0 }, jout = { 0 };
    jin.codec = APPLE_MEDIA_CODEC_JPEG; jin.width = 640u; jin.height = 480u;
    jout.pixfmt = APPLE_MEDIA_PIXFMT_NV12; jout.width = 640u; jout.height = 480u;
    amed_ioctl_build_create_session(&cs, AMED_MFT_ROLE_DECODER, &jin, &jout);
    CHECK(cs.engine == (uint32_t)APPLE_MEDIA_ENGINE_AJP);

    jin.codec = APPLE_MEDIA_CODEC_PRORES;
    amed_ioctl_build_create_session(&cs, AMED_MFT_ROLE_DECODER, &jin, &jout);
    CHECK(cs.engine == (uint32_t)APPLE_MEDIA_ENGINE_APR);
}

/* ==========================================================================
 * Test 8: End-to-End COM MFT Core <-> Mock `\\.\AppleMedia` KMDF IOCTL Driver
 * ========================================================================== */

typedef struct mock_kmdf_buf {
    bool     in_use;
    uint32_t session_handle;
    uint32_t usage_flags;
    uint64_t actual_size;
    uint8_t *data;
} mock_kmdf_buf_t;

typedef struct mock_kmdf_session {
    bool                    in_use;
    uint32_t                handle;
    apple_media_engine_t    engine;
    apple_media_codec_t     codec;
    apple_media_direction_t direction;
} mock_kmdf_session_t;

typedef struct mock_kmdf_ioctl_dev {
    apple_media_soc_id_t soc_id;
    bool     hw_ready;
    bool     hang_fence;
    uint32_t polls_until_signal;
    uint32_t wait_polls_seen;
    uint32_t next_session;
    uint32_t active_sessions;
    uint32_t active_buffers;
    uint64_t next_fence;
    uint64_t avd_submitted;
    uint64_t avd_completed;
    uint64_t ave_submitted;
    uint64_t ave_completed;
    uint64_t write_ioctls;
    uint64_t read_ioctls;
    uint32_t last_decode_flags;
    uint32_t last_encode_flags;
    uint32_t last_encode_rc_mode;
    uint32_t last_alloc_flags;
    uint32_t last_written_len;
    uint8_t  last_written_head[16];
    uint32_t mock_encoded_bytes;
    uint32_t mock_decoded_bytes;
    mock_kmdf_session_t sessions[APPLE_MEDIA_MAX_SESSIONS];
    mock_kmdf_buf_t     bufs[APPLE_MEDIA_MAX_BUFFERS];
} mock_kmdf_ioctl_dev_t;

static void mock_kmdf_cleanup(mock_kmdf_ioctl_dev_t *d)
{
    for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
        if (d->bufs[i].data != NULL) {
            free(d->bufs[i].data);
            d->bufs[i].data = NULL;
        }
        d->bufs[i].in_use = false;
    }
}

static mock_kmdf_buf_t *mock_kmdf_find_buf(mock_kmdf_ioctl_dev_t *d,
                                           uint32_t session_handle,
                                           uint32_t buf_handle)
{
    if (buf_handle == 0u || buf_handle >= APPLE_MEDIA_MAX_BUFFERS) {
        return NULL;
    }
    if (d->bufs[buf_handle].in_use &&
        d->bufs[buf_handle].session_handle == session_handle &&
        d->bufs[buf_handle].data != NULL) {
        return &d->bufs[buf_handle];
    }
    return NULL;
}

static bool mock_kmdf_ioctl(void *ctx,
                            uint32_t code,
                            void *buf,
                            uint32_t buf_size,
                            uint32_t *out_bytes)
{
    mock_kmdf_ioctl_dev_t *d = (mock_kmdf_ioctl_dev_t *)ctx;
    apple_media_ioctl_hdr_t *hdr = (apple_media_ioctl_hdr_t *)buf;
    const apple_media_soc_profile_t *prof = apple_media_soc_find_by_id(d->soc_id);

    if (hdr == NULL || buf_size < sizeof(*hdr) || prof == NULL) {
        return false;
    }
    if (hdr->magic != APPLE_MEDIA_IOCTL_MAGIC) {
        hdr->status = (int32_t)APPLE_MEDIA_ERR_BAD_MAGIC;
        *out_bytes  = (uint32_t)sizeof(*hdr);
        return true;
    }
    if (hdr->abi_version != APPLE_MEDIA_ABI_VERSION) {
        hdr->status = (int32_t)APPLE_MEDIA_ERR_BAD_VERSION;
        *out_bytes  = (uint32_t)sizeof(*hdr);
        return true;
    }
    if (hdr->struct_size > buf_size || hdr->reserved != 0u) {
        hdr->status = (int32_t)APPLE_MEDIA_ERR_INVALID_ARG;
        *out_bytes  = (uint32_t)sizeof(*hdr);
        return true;
    }

    switch (code) {
    case IOCTL_APPLE_MEDIA_QUERY_CAPS: {
        apple_media_query_caps_t *r = (apple_media_query_caps_t *)buf;
        if (hdr->struct_size != sizeof(*r)) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_INVALID_ARG;
            *out_bytes    = (uint32_t)sizeof(*hdr);
            return true;
        }
        r->soc_id            = (uint32_t)prof->soc_id;
        r->avd_version       = prof->avd.avd_version;
        r->cap_flags         = prof->cap_flags;
        r->max_decode_width  = prof->max_decode_width;
        r->max_decode_height = prof->max_decode_height;
        r->max_encode_width  = prof->max_encode_width;
        r->max_encode_height = prof->max_encode_height;
        r->avd_engine_count  = 1u;
        r->ave_engine_count  = prof->ave.engine_count;
        r->ajp_engine_count  = prof->ajp.unit_count;
        r->apr_engine_count  = prof->apr.engine_count;
        r->dart_page_size    = APPLE_MEDIA_PAGE_SIZE;
        r->stride_alignment  = APPLE_MEDIA_STRIDE_ALIGN;
        r->hw_ready_mask     = d->hw_ready ? 0xFu : 0u;
        r->hdr.status        = (int32_t)APPLE_MEDIA_OK;
        *out_bytes           = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_CREATE_SESSION: {
        apple_media_create_session_t *r = (apple_media_create_session_t *)buf;
        uint32_t stride = 0u, uv_off = 0u;
        uint64_t surf_sz = 0ULL;
        apple_media_status_t st = apple_ave_calc_surface_layout(r->width, r->height,
                                                                (apple_media_pixfmt_t)r->pixfmt,
                                                                &stride, &uv_off, &surf_sz);
        if (!apple_media_soc_supports_codec(prof, (apple_media_codec_t)r->codec,
                                            (apple_media_direction_t)r->direction)) {
            st = APPLE_MEDIA_ERR_UNSUPPORTED;
        }
        if (st == APPLE_MEDIA_OK) {
            st = APPLE_MEDIA_ERR_NO_MEMORY;
            for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_SESSIONS; ++i) {
                if (!d->sessions[i].in_use) {
                    d->sessions[i].in_use    = true;
                    d->sessions[i].handle    = ++d->next_session;
                    d->sessions[i].engine    = (apple_media_engine_t)r->engine;
                    d->sessions[i].codec     = (apple_media_codec_t)r->codec;
                    d->sessions[i].direction = (apple_media_direction_t)r->direction;
                    r->session_handle        = d->sessions[i].handle;
                    r->recommended_stride    = stride;
                    r->recommended_surf_size = surf_sz;
                    d->active_sessions++;
                    st = APPLE_MEDIA_OK;
                    break;
                }
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_DESTROY_SESSION: {
        apple_media_destroy_session_t *r = (apple_media_destroy_session_t *)buf;
        apple_media_status_t st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_SESSIONS; ++i) {
            if (d->sessions[i].in_use && d->sessions[i].handle == r->session_handle) {
                d->sessions[i].in_use = false;
                if (d->active_sessions > 0u) {
                    d->active_sessions--;
                }
                st = APPLE_MEDIA_OK;
                break;
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_ALLOC_BUFFER: {
        apple_media_alloc_buffer_t *r = (apple_media_alloc_buffer_t *)buf;
        uint64_t aligned = (r->size_bytes + AMED_DART_PAGE_MASK) & ~AMED_DART_PAGE_MASK;
        apple_media_status_t st = APPLE_MEDIA_ERR_NO_MEMORY;
        if (r->size_bytes == 0ULL || aligned < r->size_bytes ||
            aligned > (64ULL * 1024ULL * 1024ULL) ||
            (r->usage_flags & ~APPLE_MEDIA_BUF_FLAGS_MASK) != 0u) {
            st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else {
            for (uint32_t i = 1u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
                if (!d->bufs[i].in_use) {
                    /* Cap host mock allocation to 1 MiB for fast ASan tests while preserving actual_size */
                    size_t alloc_cap = (aligned > (1024ULL * 1024ULL)) ? (1024u * 1024u) : (size_t)aligned;
                    uint8_t *mem = (uint8_t *)calloc(1u, alloc_cap);
                    if (mem == NULL) {
                        st = APPLE_MEDIA_ERR_NO_MEMORY;
                        break;
                    }
                    d->bufs[i].in_use         = true;
                    d->bufs[i].session_handle = r->session_handle;
                    d->bufs[i].usage_flags    = r->usage_flags;
                    d->bufs[i].actual_size    = (uint64_t)alloc_cap;
                    d->bufs[i].data           = mem;
                    r->buf_handle             = i;
                    r->dart_sid               = 0u;
                    r->actual_size            = (uint64_t)alloc_cap;
                    r->device_iova            = 0x00100000ULL + ((uint64_t)i << 20u);
                    d->last_alloc_flags       = r->usage_flags;
                    d->active_buffers++;
                    st = APPLE_MEDIA_OK;
                    break;
                }
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_FREE_BUFFER: {
        apple_media_free_buffer_t *r = (apple_media_free_buffer_t *)buf;
        mock_kmdf_buf_t *b = mock_kmdf_find_buf(d, r->session_handle, r->buf_handle);
        if (b == NULL) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else {
            free(b->data);
            memset(b, 0, sizeof(*b));
            if (d->active_buffers > 0u) {
                d->active_buffers--;
            }
            r->hdr.status = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_WRITE_BUFFER: {
        apple_media_buffer_xfer_t *r = (apple_media_buffer_xfer_t *)buf;
        apple_media_status_t st;
        r->bytes_transferred = 0u;
        if (r->hdr.struct_size != sizeof(*r)) {
            st = APPLE_MEDIA_ERR_INVALID_ARG;
        } else if (r->length == 0u || r->length > APPLE_MEDIA_MAX_XFER_BYTES ||
                   (buf_size - (uint32_t)sizeof(*r)) < r->length) {
            st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else {
            mock_kmdf_buf_t *b = mock_kmdf_find_buf(d, r->session_handle, r->buf_handle);
            if (b == NULL) {
                st = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (r->offset > b->actual_size ||
                       (uint64_t)r->length > (b->actual_size - r->offset)) {
                st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else {
                const uint8_t *src = (const uint8_t *)buf + sizeof(*r);
                memcpy(b->data + r->offset, src, r->length);
                r->bytes_transferred = r->length;
                d->write_ioctls++;
                d->last_written_len = r->length;
                {
                    uint32_t n = (r->length < sizeof(d->last_written_head))
                                 ? r->length : (uint32_t)sizeof(d->last_written_head);
                    memcpy(d->last_written_head, src, n);
                }
                st = APPLE_MEDIA_OK;
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_READ_BUFFER: {
        apple_media_buffer_xfer_t *r = (apple_media_buffer_xfer_t *)buf;
        apple_media_status_t st;
        r->bytes_transferred = 0u;
        if (r->hdr.struct_size != sizeof(*r)) {
            st = APPLE_MEDIA_ERR_INVALID_ARG;
        } else if (r->length == 0u || r->length > APPLE_MEDIA_MAX_XFER_BYTES) {
            st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else if ((buf_size - (uint32_t)sizeof(*r)) < r->length) {
            st = APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
        } else {
            mock_kmdf_buf_t *b = mock_kmdf_find_buf(d, r->session_handle, r->buf_handle);
            if (b == NULL) {
                st = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (r->offset > b->actual_size ||
                       (uint64_t)r->length > (b->actual_size - r->offset)) {
                st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else {
                uint8_t *dst = (uint8_t *)buf + sizeof(*r);
                memcpy(dst, b->data + r->offset, r->length);
                r->bytes_transferred = r->length;
                d->read_ioctls++;
                st = APPLE_MEDIA_OK;
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (st == APPLE_MEDIA_OK) ? ((uint32_t)sizeof(*r) + r->length) : (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_SUBMIT_DECODE: {
        apple_media_submit_decode_t *r = (apple_media_submit_decode_t *)buf;
        mock_kmdf_buf_t *bs  = mock_kmdf_find_buf(d, r->session_handle, r->bitstream_buf_handle);
        mock_kmdf_buf_t *out = mock_kmdf_find_buf(d, r->session_handle, r->output_buf_handle);
        if (!d->hw_ready) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_NO_HW;
        } else if (bs == NULL || out == NULL) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else if (r->bitstream_length == 0u ||
                   (uint64_t)r->bitstream_offset > bs->actual_size ||
                   (uint64_t)r->bitstream_length > (bs->actual_size - (uint64_t)r->bitstream_offset)) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else {
            /* Synthesize deterministic decoded output from uploaded bitstream bytes */
            uint32_t produce = (d->mock_decoded_bytes <= out->actual_size)
                               ? d->mock_decoded_bytes : (uint32_t)out->actual_size;
            for (uint32_t i = 0u; i < produce; ++i) {
                out->data[i] = (uint8_t)(bs->data[r->bitstream_offset + (i % r->bitstream_length)] ^ 0x5Au);
            }
            d->last_decode_flags = r->decode_flags;
            d->wait_polls_seen   = 0u;
            r->out_fence_value   = ++d->next_fence;
            d->avd_submitted++;
            r->hdr.status        = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_SUBMIT_ENCODE: {
        apple_media_submit_encode_t *r = (apple_media_submit_encode_t *)buf;
        mock_kmdf_buf_t *inb  = mock_kmdf_find_buf(d, r->session_handle, r->input_buf_handle);
        mock_kmdf_buf_t *outb = mock_kmdf_find_buf(d, r->session_handle, r->output_buf_handle);
        if (!d->hw_ready) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_NO_HW;
        } else if (inb == NULL || outb == NULL) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else if ((uint64_t)r->output_max_bytes > outb->actual_size) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else {
            uint32_t produce = (d->mock_encoded_bytes <= outb->actual_size)
                               ? d->mock_encoded_bytes : (uint32_t)outb->actual_size;
            for (uint32_t i = 0u; i < produce; ++i) {
                outb->data[i] = (uint8_t)(inb->data[i % (uint32_t)inb->actual_size] ^ 0x3Cu);
            }
            d->last_encode_flags   = r->encode_flags;
            d->last_encode_rc_mode = r->rc_mode;
            d->wait_polls_seen     = 0u;
            r->out_fence_value     = ++d->next_fence;
            r->out_encoded_bytes   = d->mock_encoded_bytes;
            r->out_picture_type    = ((r->encode_flags & APPLE_MEDIA_ENC_FLAG_FORCE_IDR) != 0u) ? 1u : 2u;
            d->ave_submitted++;
            r->hdr.status          = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_WAIT_FENCE: {
        apple_media_wait_fence_t *r = (apple_media_wait_fence_t *)buf;
        d->wait_polls_seen++;
        if (d->hang_fence || d->wait_polls_seen < d->polls_until_signal) {
            r->signaled        = 0u;
            r->completed_fence = (d->next_fence > 0u) ? (d->next_fence - 1u) : 0u;
            r->output_bytes    = 0u;
        } else {
            r->signaled        = 1u;
            r->completed_fence = r->fence_value;
            if (d->ave_submitted > d->ave_completed) {
                d->ave_completed++;
                r->output_bytes = d->mock_encoded_bytes;
            } else {
                d->avd_completed++;
                r->output_bytes = d->mock_decoded_bytes;
            }
        }
        r->hdr.status = (int32_t)APPLE_MEDIA_OK;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_GET_STATS: {
        apple_media_stats_t *r = (apple_media_stats_t *)buf;
        r->avd_frames_submitted = d->avd_submitted;
        r->avd_frames_completed = d->avd_completed;
        r->ave_frames_submitted = d->ave_submitted;
        r->ave_frames_completed = d->ave_completed;
        r->active_sessions      = d->active_sessions;
        r->active_buffers       = d->active_buffers;
        r->hdr.status           = (int32_t)APPLE_MEDIA_OK;
        *out_bytes              = (uint32_t)sizeof(*r);
        return true;
    }
    default:
        return false;
    }
}

static void test_mft_com_ioctl_end_to_end(void)
{
    mock_kmdf_ioctl_dev_t kdev;
    memset(&kdev, 0, sizeof(kdev));
    kdev.soc_id             = APPLE_MEDIA_SOC_T8112;
    kdev.hw_ready           = true;
    kdev.polls_until_signal = 3u; /* Exercise bounded async WAIT_FENCE polling */
    kdev.mock_decoded_bytes = 64u;
    kdev.mock_encoded_bytes = 48u;

    /* 1. Decoder MFT wired to mock \\.\AppleMedia transport */
    amed_hw_client_t dec_hw;
    amed_hw_client_init(&dec_hw, mock_kmdf_ioctl, &kdev);
    CHECK(amed_hw_client_query_caps(&dec_hw) == APPLE_MEDIA_OK);
    CHECK(dec_hw.caps_valid && dec_hw.caps.soc_id == (uint32_t)APPLE_MEDIA_SOC_T8112);
    CHECK(dec_hw.soc != NULL && dec_hw.soc->soc_id == APPLE_MEDIA_SOC_T8112);
    CHECK(!dec_hw.soc->hw_av1_decode);

    amed_mft_backend_ops_t dec_ops = { &dec_hw, amed_hw_client_process_frame, NULL };
    amed_mft_ctx_t dec_mft;
    CHECK(apple_mft_init(&dec_mft, dec_hw.soc, AMED_MFT_ROLE_DECODER, &dec_ops, false) == AMED_MFT_OK);

    amed_mft_media_type_t in_t, out_t;
    memset(&in_t, 0, sizeof(in_t));
    in_t.codec                = APPLE_MEDIA_CODEC_H264;
    in_t.width                = 1280u;
    in_t.height               = 720u;
    in_t.fps_num              = 60u;
    in_t.fps_den              = 1u;
    in_t.avcc_length_prefixed = true;
    CHECK(apple_mft_set_input_type(&dec_mft, &in_t) == AMED_MFT_OK);
    CHECK(apple_mft_get_output_available_type(&dec_mft, 0u, &out_t) == AMED_MFT_OK);
    CHECK(apple_mft_set_output_type(&dec_mft, &out_t) == AMED_MFT_OK);

    /* Feed AVCC 1080p SPS -> dynamic stream change -> renegotiate -> decode over IOCTL */
    uint8_t sps_1080[128], avcc_pkt[160], out_buf[128];
    size_t slen = build_h264_sps_1080p(sps_1080, 120u, 68u, 4u);
    avcc_pkt[0] = 0u; avcc_pkt[1] = 0u; avcc_pkt[2] = 0u; avcc_pkt[3] = (uint8_t)slen;
    memcpy(avcc_pkt + 4u, sps_1080, slen);

    amed_mft_sample_meta_t in_meta = { 200000ULL, 166667ULL, 0u, true, false, false, true };
    amed_mft_sample_meta_t out_meta;
    CHECK(apple_mft_process_input(&dec_mft, avcc_pkt, (uint32_t)(4u + slen), &in_meta) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&dec_mft, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_STREAM_CHANGE);

    CHECK(apple_mft_get_output_available_type(&dec_mft, 0u, &out_t) == AMED_MFT_OK);
    CHECK(out_t.width == 1920u && out_t.height == 1080u);
    CHECK(apple_mft_set_output_type(&dec_mft, &out_t) == AMED_MFT_OK);

    dec_hw.active_pts_100ns   = in_meta.pts_100ns;
    dec_hw.active_clean_point = true;
    memset(out_buf, 0, sizeof(out_buf));
    CHECK(apple_mft_process_output(&dec_mft, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_OK);
    CHECK(out_meta.payload_len == 64u && out_meta.clean_point && !out_meta.used_sw_fallback);
    /* Verify WRITE_BUFFER uploaded Annex-B 00 00 00 01 + SPS and READ_BUFFER returned XOR'd output */
    CHECK(kdev.write_ioctls == 1ULL && kdev.read_ioctls == 1ULL);
    CHECK(dec_hw.bytes_uploaded == (uint64_t)(4u + slen) && dec_hw.bytes_downloaded == 64ULL);
    CHECK(kdev.last_written_head[0] == 0x00u && kdev.last_written_head[1] == 0x00u &&
          kdev.last_written_head[2] == 0x00u && kdev.last_written_head[3] == 0x01u &&
          kdev.last_written_head[4] == sps_1080[0]);
    CHECK(out_buf[0] == (uint8_t)(0x00u ^ 0x5Au) && out_buf[3] == (uint8_t)(0x01u ^ 0x5Au) &&
          out_buf[4] == (uint8_t)(sps_1080[0] ^ 0x5Au));
    CHECK(kdev.wait_polls_seen == 3u);
    CHECK(kdev.active_sessions == 1u && kdev.active_buffers == 2u);
    CHECK((kdev.last_decode_flags & APPLE_MEDIA_DEC_FLAG_KEYFRAME) != 0u);
    CHECK((kdev.last_decode_flags & APPLE_MEDIA_DEC_FLAG_OUTPUT_P010) == 0u);

    /* Mid-stream transition to 4K HEVC Main 10 P010 -> auto-recreates session & frees old buffers */
    uint32_t old_sess = dec_hw.session_handle;
    uint8_t hevc_sps[128], hevc_au[140];
    size_t hslen = build_hevc_sps_4k_main10(hevc_sps);
    hevc_au[0] = 0u; hevc_au[1] = 0u; hevc_au[2] = 0u; hevc_au[3] = 1u;
    memcpy(hevc_au + 4u, hevc_sps, hslen);

    in_t.codec                = APPLE_MEDIA_CODEC_HEVC;
    in_t.width                = 3840u;
    in_t.height               = 2160u;
    in_t.is_10bit             = true;
    in_t.avcc_length_prefixed = false;
    CHECK(apple_mft_set_input_type(&dec_mft, &in_t) == AMED_MFT_OK);
    CHECK(apple_mft_get_output_available_type(&dec_mft, 0u, &out_t) == AMED_MFT_OK);
    CHECK(out_t.pixfmt == APPLE_MEDIA_PIXFMT_P010 && out_t.default_stride == 7680u);
    CHECK(apple_mft_set_output_type(&dec_mft, &out_t) == AMED_MFT_OK);
    CHECK(apple_mft_process_input(&dec_mft, hevc_au, (uint32_t)(4u + hslen), &in_meta) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&dec_mft, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_OK);
    CHECK(dec_hw.session_handle != old_sess);
    CHECK(kdev.active_sessions == 1u && kdev.active_buffers == 2u); /* Zero leaked old handles! */
    CHECK((kdev.last_decode_flags & APPLE_MEDIA_DEC_FLAG_OUTPUT_P010) != 0u);

    /* Fault injection: hardware fence timeout returns AMED_MFT_HW_ERROR cleanly */
    kdev.hang_fence = true;
    CHECK(apple_mft_process_input(&dec_mft, hevc_au, (uint32_t)(4u + hslen), &in_meta) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&dec_mft, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_HW_ERROR);
    kdev.hang_fence = false;
    CHECK(apple_mft_process_message(&dec_mft, AMED_MFT_MSG_COMMAND_FLUSH, 0u) == AMED_MFT_OK);

    /* GET_STATS reflects AVD frames & live handles; close_session zeroes leaks */
    apple_media_stats_t stats;
    CHECK(amed_hw_client_get_stats(&dec_hw, &stats) == APPLE_MEDIA_OK);
    CHECK(stats.avd_frames_submitted == 3ULL && stats.avd_frames_completed == 2ULL);
    CHECK(stats.active_sessions == 1u && stats.active_buffers == 2u);
    amed_hw_client_close_session(&dec_hw);
    CHECK(kdev.active_sessions == 0u && kdev.active_buffers == 0u);

    /* 2. Encoder MFT (P010 -> HEVC VBR low-latency) over IOCTL transport */
    amed_hw_client_t enc_hw;
    amed_hw_client_init(&enc_hw, mock_kmdf_ioctl, &kdev);
    enc_hw.enc_rc_mode     = (uint32_t)APPLE_MEDIA_RC_VBR;
    enc_hw.enc_low_latency = true;
    CHECK(amed_hw_client_query_caps(&enc_hw) == APPLE_MEDIA_OK);

    amed_mft_backend_ops_t enc_ops = { &enc_hw, amed_hw_client_process_frame, NULL };
    amed_mft_ctx_t enc_mft;
    CHECK(apple_mft_init(&enc_mft, enc_hw.soc, AMED_MFT_ROLE_ENCODER, &enc_ops, false) == AMED_MFT_OK);

    amed_mft_media_type_t ein, eout;
    memset(&ein, 0, sizeof(ein));
    memset(&eout, 0, sizeof(eout));
    ein.pixfmt  = APPLE_MEDIA_PIXFMT_P010;
    ein.width   = 1920u;
    ein.height  = 1080u;
    ein.fps_num = 60u;
    ein.fps_den = 1u;
    CHECK(apple_mft_set_input_type(&enc_mft, &ein) == AMED_MFT_OK);

    eout.codec       = APPLE_MEDIA_CODEC_HEVC;
    eout.width       = 1920u;
    eout.height      = 1080u;
    eout.bitrate_bps = 12000000u;
    CHECK(apple_mft_set_output_type(&enc_mft, &eout) == AMED_MFT_OK);

    uint8_t raw_yuv[64];
    memset(raw_yuv, 0x80, sizeof(raw_yuv));
    memset(out_buf, 0, sizeof(out_buf));
    enc_hw.active_clean_point = true;
    CHECK(apple_mft_process_input(&enc_mft, raw_yuv, sizeof(raw_yuv), &in_meta) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&enc_mft, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_OK);
    CHECK(out_meta.payload_len == 48u && out_meta.clean_point);
    CHECK(enc_hw.bytes_uploaded == 64ULL && enc_hw.bytes_downloaded == 48ULL);
    CHECK(out_buf[0] == (uint8_t)(0x80u ^ 0x3Cu) && out_buf[47] == (uint8_t)(0x80u ^ 0x3Cu));
    CHECK((kdev.last_encode_flags & APPLE_MEDIA_ENC_FLAG_FORCE_IDR) != 0u);
    CHECK((kdev.last_encode_flags & APPLE_MEDIA_ENC_FLAG_LOW_LATENCY) != 0u);
    CHECK(kdev.last_encode_rc_mode == (uint32_t)APPLE_MEDIA_RC_VBR);
    CHECK(kdev.ave_submitted == 1ULL && kdev.ave_completed == 1ULL);
    amed_hw_client_close_session(&enc_hw);
    CHECK(kdev.active_sessions == 0u && kdev.active_buffers == 0u);

    /* 3. Dynamic M4 Max (T6041) capability probe + D3D11 Manager (`MF_SA_D3D11_AWARE`) */
    kdev.soc_id = APPLE_MEDIA_SOC_T6041;
    amed_hw_client_t m4_hw;
    amed_hw_client_init(&m4_hw, mock_kmdf_ioctl, &kdev);
    CHECK(amed_hw_client_query_caps(&m4_hw) == APPLE_MEDIA_OK);
    CHECK(m4_hw.soc != NULL && m4_hw.soc->soc_id == APPLE_MEDIA_SOC_T6041 && m4_hw.soc->hw_av1_decode);
    CHECK(amed_hw_client_is_d3d11_aware(&m4_hw));
    CHECK(amed_hw_client_set_d3d_manager(&m4_hw, (uintptr_t)0x12345678u) == APPLE_MEDIA_OK);
    CHECK(m4_hw.d3d11_manager_bound && m4_hw.d3d11_manager_token == (uintptr_t)0x12345678u);
    CHECK(amed_hw_client_ensure_session(&m4_hw, AMED_MFT_ROLE_DECODER, &in_t, &out_t) == APPLE_MEDIA_OK);
    CHECK((m4_hw.last_alloc_out_flags & APPLE_MEDIA_BUF_SHARED_GPU) != 0u);
    /* Detaching D3D11 manager closes & renegotiates system-memory buffers cleanly */
    CHECK(amed_hw_client_set_d3d_manager(&m4_hw, 0u) == APPLE_MEDIA_OK);
    CHECK(!m4_hw.d3d11_manager_bound && !m4_hw.session_open);
    CHECK(amed_hw_client_ensure_session(&m4_hw, AMED_MFT_ROLE_DECODER, &in_t, &out_t) == APPLE_MEDIA_OK);
    CHECK((m4_hw.last_alloc_out_flags & APPLE_MEDIA_BUF_SHARED_GPU) == 0u);
    amed_hw_client_close_session(&m4_hw);
    CHECK(kdev.active_sessions == 0u && kdev.active_buffers == 0u);

    /* 4. Disconnected transport (before Wave 32 ACPI/EL2 lands) fails gracefully with NO_HW */
    amed_hw_client_t offline_hw;
    amed_hw_client_init(&offline_hw, NULL, NULL);
    CHECK(!offline_hw.connected);
    CHECK(amed_hw_client_query_caps(&offline_hw) == APPLE_MEDIA_ERR_NO_HW);
    CHECK(amed_hw_client_ensure_session(&offline_hw, AMED_MFT_ROLE_DECODER, &in_t, &out_t) == APPLE_MEDIA_ERR_NO_HW);
    mock_kmdf_cleanup(&kdev);
}

/* ==========================================================================
 * Test 9: AV1 OBU Parser, Fuzz/Malformed Negative Vectors & AVD v6 CM3 Decode
 * ========================================================================== */

static size_t emit_obu_with_size(uint8_t *out, uint8_t obu_type, const uint8_t *payload, size_t plen)
{
    size_t pos = 0u;
    out[pos++] = (uint8_t)(((obu_type & 0x0Fu) << 3u) | 0x02u); /* has_size_field = 1 */
    if (plen < 128u) {
        out[pos++] = (uint8_t)plen;
    } else {
        out[pos++] = (uint8_t)((plen & 0x7Fu) | 0x80u);
        out[pos++] = (uint8_t)(plen >> 7u);
    }
    if (plen > 0u && payload != NULL) {
        memcpy(out + pos, payload, plen);
        pos += plen;
    }
    return pos;
}

static size_t build_av1_seq_hdr_payload(uint8_t *out, uint8_t profile, bool high_bd,
                                        uint32_t w, uint32_t h, bool use_128_sb)
{
    test_bw_t bw;
    bw_init(&bw, false);
    bw_write_bits(&bw, profile, 3u);     /* seq_profile */
    bw_write_bits(&bw, 0u, 1u);          /* still_picture = 0 */
    bw_write_bits(&bw, 0u, 1u);          /* reduced_still_picture_header = 0 */
    bw_write_bits(&bw, 0u, 1u);          /* timing_info_present_flag = 0 */
    bw_write_bits(&bw, 0u, 1u);          /* initial_display_delay_present_flag = 0 */
    bw_write_bits(&bw, 0u, 5u);          /* operating_points_cnt_minus_1 = 0 */
    bw_write_bits(&bw, 0u, 12u);         /* operating_point_idc[0] = 0 */
    bw_write_bits(&bw, 8u, 5u);          /* seq_level_idx[0] = 8 (4.0) */
    bw_write_bits(&bw, 0u, 1u);          /* seq_tier[0] = 0 */
    bw_write_bits(&bw, 11u, 4u);         /* frame_width_bits_minus_1 = 11 -> 12 bits */
    bw_write_bits(&bw, 11u, 4u);         /* frame_height_bits_minus_1 = 11 -> 12 bits */
    bw_write_bits(&bw, w - 1u, 12u);     /* max_frame_width_minus_1 */
    bw_write_bits(&bw, h - 1u, 12u);     /* max_frame_height_minus_1 */
    bw_write_bits(&bw, 0u, 1u);          /* frame_id_numbers_present_flag = 0 */
    bw_write_bits(&bw, use_128_sb ? 1u : 0u, 1u); /* use_128x128_superblock */
    bw_write_bits(&bw, 1u, 1u);          /* enable_filter_intra */
    bw_write_bits(&bw, 1u, 1u);          /* enable_intra_edge_filter */
    bw_write_bits(&bw, 1u, 1u);          /* enable_interintra_compound */
    bw_write_bits(&bw, 1u, 1u);          /* enable_masked_compound */
    bw_write_bits(&bw, 1u, 1u);          /* enable_warped_motion */
    bw_write_bits(&bw, 1u, 1u);          /* enable_dual_filter */
    bw_write_bits(&bw, 1u, 1u);          /* enable_order_hint */
    bw_write_bits(&bw, 0u, 1u);          /* enable_jnt_comp */
    bw_write_bits(&bw, 1u, 1u);          /* enable_ref_frame_mvs */
    bw_write_bits(&bw, 1u, 1u);          /* seq_choose_screen_content_tools = 1 -> 2 */
    bw_write_bits(&bw, 1u, 1u);          /* seq_choose_integer_mv = 1 -> 2 */
    bw_write_bits(&bw, 6u, 3u);          /* order_hint_bits_minus_1 = 6 -> 7 bits */
    bw_write_bits(&bw, 0u, 1u);          /* enable_superres = 0 */
    bw_write_bits(&bw, 1u, 1u);          /* enable_cdef = 1 */
    bw_write_bits(&bw, 1u, 1u);          /* enable_restoration = 1 */
    /* color_config */
    bw_write_bits(&bw, high_bd ? 1u : 0u, 1u); /* high_bitdepth */
    if (profile == 2u && high_bd) {
        bw_write_bits(&bw, 0u, 1u);      /* twelve_bit = 0 */
    }
    if (profile != 1u) {
        bw_write_bits(&bw, 0u, 1u);      /* mono_chrome = 0 */
    }
    bw_write_bits(&bw, 0u, 1u);          /* color_description_present_flag = 0 */
    bw_write_bits(&bw, 0u, 1u);          /* color_range = 0 */
    if (profile == 0u) {
        bw_write_bits(&bw, 0u, 2u);      /* chroma_sample_position = 0 */
    }
    bw_write_bits(&bw, 0u, 1u);          /* separate_uv_delta_q = 0 */
    bw_write_bits(&bw, 0u, 1u);          /* film_grain_params_present = 0 */
    bw_flush_zero(&bw);
    memcpy(out, bw.buf, bw.byte_len);
    return bw.byte_len;
}

static size_t build_av1_keyframe_hdr_payload(uint8_t *out, uint32_t w, uint32_t h,
                                             bool override_size, uint32_t inc_cols, uint32_t inc_rows)
{
    test_bw_t bw;
    bw_init(&bw, false);
    bw_write_bits(&bw, 0u, 1u);          /* show_existing_frame = 0 */
    bw_write_bits(&bw, AVD_AV1_FRAME_KEY, 2u); /* frame_type = KEY_FRAME */
    bw_write_bits(&bw, 1u, 1u);          /* show_frame = 1 */
    /* error_resilient_mode implied = 1 for KEY + show_frame */
    bw_write_bits(&bw, 0u, 1u);          /* disable_cdf_update = 0 */
    bw_write_bits(&bw, 0u, 1u);          /* allow_screen_content_tools = 0 */
    bw_write_bits(&bw, override_size ? 1u : 0u, 1u); /* frame_size_override_flag */
    bw_write_bits(&bw, 0u, 7u);          /* order_hint (7 bits) */
    if (override_size) {
        bw_write_bits(&bw, w - 1u, 12u);
        bw_write_bits(&bw, h - 1u, 12u);
    }
    bw_write_bits(&bw, 0u, 1u);          /* render_and_frame_size_different = 0 */
    bw_write_bits(&bw, 0u, 1u);          /* disable_frame_end_update_cdf = 0 */
    /* tile_info(): uniform_tile_spacing_flag = 1 */
    bw_write_bits(&bw, 1u, 1u);
    for (uint32_t i = 0u; i < inc_cols; ++i) {
        bw_write_bits(&bw, 1u, 1u);
    }
    bw_write_bits(&bw, 0u, 1u);
    for (uint32_t i = 0u; i < inc_rows; ++i) {
        bw_write_bits(&bw, 1u, 1u);
    }
    bw_write_bits(&bw, 0u, 1u);
    if ((inc_cols + inc_rows) > 0u) {
        bw_write_bits(&bw, 0u, inc_cols + inc_rows); /* context_update_tile_id */
        bw_write_bits(&bw, 1u, 2u); /* tile_size_bytes_minus_1 = 1 -> 2 bytes */
    }
    bw_flush_zero(&bw);
    memcpy(out, bw.buf, bw.byte_len);
    return bw.byte_len;
}

static void test_av1_obu_parser_and_avd_v6(void)
{
    const apple_media_soc_profile_t *m2     = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);
    const apple_media_soc_profile_t *m4     = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8132);
    const apple_media_soc_profile_t *m4pro  = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T6040);
    const apple_media_soc_profile_t *m4max  = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T6041);

    /* 1. LEB128 decoder: valid & malformed vectors */
    {
        size_t n = 0u;
        uint64_t v = 0ULL;
        const uint8_t leb1[] = { 0x05u };
        const uint8_t leb2[] = { 0x80u, 0x02u }; /* 256 */
        const uint8_t leb_trunc[] = { 0x80u, 0x80u };
        const uint8_t leb_8nonterm[] = { 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u };
        const uint8_t leb_ovf[] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x1Fu }; /* > UINT32_MAX */

        CHECK(apple_avd_decode_leb128(leb1, sizeof(leb1), &n, &v) == APPLE_MEDIA_OK && n == 1u && v == 5ULL);
        CHECK(apple_avd_decode_leb128(leb2, sizeof(leb2), &n, &v) == APPLE_MEDIA_OK && n == 2u && v == 256ULL);
        CHECK(apple_avd_decode_leb128(leb_trunc, sizeof(leb_trunc), &n, &v) == APPLE_MEDIA_ERR_BITSTREAM);
        CHECK(apple_avd_decode_leb128(leb_8nonterm, sizeof(leb_8nonterm), &n, &v) == APPLE_MEDIA_ERR_BITSTREAM);
        CHECK(apple_avd_decode_leb128(leb_ovf, sizeof(leb_ovf), &n, &v) == APPLE_MEDIA_ERR_BITSTREAM);
    }

    /* 2. Build valid 1080p 8-bit OBU stream: TD + SEQ_HDR + FRAME (header + tile_group) */
    uint8_t seq_pay[64], fh_pay[64], frame_pay[96], stream_1080p[256];
    size_t seq_len = build_av1_seq_hdr_payload(seq_pay, 0u, false, 1920u, 1080u, false);
    size_t fh_len  = build_av1_keyframe_hdr_payload(fh_pay, 1920u, 1080u, false, 1u, 1u); /* 2x2 tiles */
    memcpy(frame_pay, fh_pay, fh_len);
    /* Append tile_group header (tile_start_and_end_present=1, tg_start=0, tg_end=3 in 2+2 bits -> 0b1_00_11 = 0x98) + 4 dummy bytes */
    frame_pay[fh_len]     = 0x98u;
    frame_pay[fh_len + 1] = 0xAAu;
    frame_pay[fh_len + 2] = 0xBBu;
    frame_pay[fh_len + 3] = 0xCCu;
    size_t frame_len = fh_len + 4u;

    size_t spos = 0u;
    spos += emit_obu_with_size(stream_1080p + spos, AVD_AV1_OBU_TEMPORAL_DELIMITER, NULL, 0u);
    spos += emit_obu_with_size(stream_1080p + spos, AVD_AV1_OBU_SEQUENCE_HEADER, seq_pay, seq_len);
    spos += emit_obu_with_size(stream_1080p + spos, AVD_AV1_OBU_FRAME, frame_pay, frame_len);

    avd_obu_span_t obus[8];
    uint32_t obu_cnt = 0u;
    CHECK(apple_avd_scan_av1_obus(stream_1080p, spos, obus, 8u, &obu_cnt) == APPLE_MEDIA_OK);
    CHECK(obu_cnt == 3u);
    CHECK(obus[0].obu_type == AVD_AV1_OBU_TEMPORAL_DELIMITER && obus[0].payload_length == 0u);
    CHECK(obus[1].obu_type == AVD_AV1_OBU_SEQUENCE_HEADER);
    CHECK(obus[2].obu_type == AVD_AV1_OBU_FRAME);

    avd_av1_seq_hdr_t av1_seq;
    CHECK(apple_avd_parse_av1_seq_hdr(stream_1080p + obus[1].payload_offset,
                                      obus[1].payload_length, &av1_seq) == APPLE_MEDIA_OK);
    CHECK(av1_seq.valid && av1_seq.seq_profile == 0u && av1_seq.bit_depth == 8u);
    CHECK(av1_seq.max_width == 1920u && av1_seq.max_height == 1080u);
    CHECK(!av1_seq.subsampling_x || (av1_seq.subsampling_x && av1_seq.subsampling_y));

    avd_av1_frame_hdr_t av1_fh;
    CHECK(apple_avd_parse_av1_frame_hdr(stream_1080p + obus[2].payload_offset,
                                        obus[2].payload_length, &av1_seq, &av1_fh) == APPLE_MEDIA_OK);
    CHECK(av1_fh.valid && av1_fh.is_keyframe && av1_fh.intra_only && av1_fh.show_frame);
    CHECK(av1_fh.width == 1920u && av1_fh.height == 1080u);
    CHECK(av1_fh.tile_cols == 2u && av1_fh.tile_rows == 2u);
    CHECK(av1_fh.header_bytes_consumed == (uint32_t)fh_len);

    avd_av1_tile_group_t av1_tg;
    CHECK(apple_avd_parse_av1_tile_group(
              stream_1080p + obus[2].payload_offset + av1_fh.header_bytes_consumed,
              obus[2].payload_length - av1_fh.header_bytes_consumed,
              &av1_fh, &av1_tg) == APPLE_MEDIA_OK);
    CHECK(av1_tg.valid && av1_tg.num_tiles == 4u && av1_tg.tg_start == 0u && av1_tg.tg_end == 3u);
    CHECK(av1_tg.payload_length == 3u);

    /* 3. Build 4K 10-bit AV1 sequence + overridden frame header & AVD v6 CM3 descriptor */
    uint8_t seq4k_pay[64], fh4k_pay[64];
    size_t seq4k_len = build_av1_seq_hdr_payload(seq4k_pay, 0u, true, 3840u, 2160u, true);
    size_t fh4k_len  = build_av1_keyframe_hdr_payload(fh4k_pay, 2560u, 1440u, true, 0u, 0u);
    avd_av1_seq_hdr_t seq4k;
    avd_av1_frame_hdr_t fh4k;
    CHECK(apple_avd_parse_av1_seq_hdr(seq4k_pay, seq4k_len, &seq4k) == APPLE_MEDIA_OK);
    CHECK(seq4k.bit_depth == 10u && seq4k.use_128x128_superblock && seq4k.max_width == 3840u);
    CHECK(apple_avd_parse_av1_frame_hdr(fh4k_pay, fh4k_len, &seq4k, &fh4k) == APPLE_MEDIA_OK);
    CHECK(fh4k.width == 2560u && fh4k.height == 1440u);

    avd_decode_job_io_t io;
    memset(&io, 0, sizeof(io));
    io.bitstream_iova   = 0x00020000ULL;
    io.bitstream_len    = (uint32_t)spos;
    io.output_stride    = 5120u; /* 2560 * 2 (P010), 64B aligned */
    io.output_y_iova    = 0x00200000ULL;
    io.output_uv_iova   = 0x00A00000ULL;
    io.ads_scratch_iova = 0x01000000ULL;
    io.output_p010      = true;

    avd_cm3_inst_stream_t av1_inst;
    /* M2 (avd_version == 4, hw_av1_decode == false) MUST reject AV1 CM3 build */
    CHECK(apple_avd_build_cm3_av1_inst(m2, &seq4k, &fh4k, &io, &av1_inst) == APPLE_MEDIA_ERR_UNSUPPORTED);
    /* M4 (avd_version == 4 + hw_av1_decode) / M4 Pro / M4 Max (avd_version == 6) succeed */
    CHECK(apple_avd_build_cm3_av1_inst(m4,    &seq4k, &fh4k, &io, &av1_inst) == APPLE_MEDIA_OK);
    CHECK(apple_avd_build_cm3_av1_inst(m4pro, &seq4k, &fh4k, &io, &av1_inst) == APPLE_MEDIA_OK);
    CHECK(apple_avd_build_cm3_av1_inst(m4max, &seq4k, &fh4k, &io, &av1_inst) == APPLE_MEDIA_OK);
    CHECK(av1_inst.codec == APPLE_MEDIA_CODEC_AV1);
    CHECK(av1_inst.words[0] == AVD_CM3_INST_MAGIC);
    CHECK(av1_inst.words[2] == AVD_CM3_V6_AV1_CMD_TAG);
    CHECK(av1_inst.words[av1_inst.word_count - 1u] == AVD_CM3_INST_COMMIT_SENTINEL);

    /* Submit AV1 CM3 descriptor through live T6041 AVD v6 engine (with real T6041 PMGR DAG!) */
    mock_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    apple_media_mmio_ops_t ops = mock_make_ops(&hw);
    uint64_t ptes[512];
    apple_avd_engine_t avd6;
    CHECK(apple_avd_init(&avd6, m4max, &ops, ptes, 512u, 0x0000010000200000ULL) == APPLE_MEDIA_OK);
    CHECK(apple_avd_power_on(&avd6) == APPLE_MEDIA_OK);
    /* Verify real T6041 AVD PMGR DAG order: AFI (0x0110) -> FAB0_SOC (0x0168) -> AVD_SYS (0x0170) */
    CHECK(hw.pmgr_order_count == 3u);
    CHECK(hw.pmgr_order_log[0] == ((APPLE_MEDIA_BANK_PMGR << 16u) | 0x0110u));
    CHECK(hw.pmgr_order_log[1] == ((APPLE_MEDIA_BANK_PMGR << 16u) | 0x0168u));
    CHECK(hw.pmgr_order_log[2] == ((APPLE_MEDIA_BANK_PMGR << 16u) | 0x0170u));

    uint32_t fw6[8] = { 0x2000C000u, 0x00000101u, 0xBF00BF00u };
    CHECK(apple_avd_load_cm3_firmware(&avd6, fw6, 8u) == APPLE_MEDIA_OK);
    uint64_t av1_fence = 0ULL;
    CHECK(apple_avd_submit(&avd6, 1u, &av1_inst, 100ULL, &av1_fence) == APPLE_MEDIA_OK);
    hw.avd_mbox_flag_stat = AVD_MBOX_FLAG_DECODE_DONE;
    hw.avd_mbox_rx_msg0   = (uint32_t)av1_fence;
    uint32_t done = 0u;
    CHECK(apple_avd_handle_irq(&avd6, &done) == APPLE_MEDIA_OK && done == 1u);

    /* 4. Fuzz / malformed AV1 OBU negative tests */
    {
        /* Forbidden bit = 1 */
        const uint8_t bad_forbidden[] = { 0x8Au, 0x01u, 0x00u };
        CHECK(apple_avd_scan_av1_obus(bad_forbidden, sizeof(bad_forbidden), obus, 8u, &obu_cnt) == APPLE_MEDIA_ERR_BITSTREAM);

        /* Reserved obu_type = 0 */
        const uint8_t bad_type0[] = { 0x02u, 0x01u, 0x00u };
        CHECK(apple_avd_scan_av1_obus(bad_type0, sizeof(bad_type0), obus, 8u, &obu_cnt) == APPLE_MEDIA_ERR_BITSTREAM);

        /* Truncated extension header */
        const uint8_t trunc_ext[] = { 0x0Eu };
        CHECK(apple_avd_scan_av1_obus(trunc_ext, sizeof(trunc_ext), obus, 8u, &obu_cnt) == APPLE_MEDIA_ERR_BITSTREAM);

        /* OBU size larger than remaining buffer */
        const uint8_t oversize_obu[] = { 0x0Au, 0x7Fu, 0x00u, 0x00u };
        CHECK(apple_avd_scan_av1_obus(oversize_obu, sizeof(oversize_obu), obus, 8u, &obu_cnt) == APPLE_MEDIA_ERR_BITSTREAM);

        /* Every prefix truncation of seq_hdr & frame_hdr must fail cleanly without OOB */
        avd_av1_seq_hdr_t bad_seq;
        for (size_t trunc = 0u; trunc < seq_len; ++trunc) {
            CHECK(apple_avd_parse_av1_seq_hdr(seq_pay, trunc, &bad_seq) == APPLE_MEDIA_ERR_BITSTREAM);
        }
        avd_av1_frame_hdr_t bad_fh;
        for (size_t trunc = 0u; trunc < fh_len; ++trunc) {
            CHECK(apple_avd_parse_av1_frame_hdr(fh_pay, trunc, &av1_seq, &bad_fh) == APPLE_MEDIA_ERR_BITSTREAM);
        }

        /* Invalid seq_profile = 3 */
        uint8_t bad_prof[16];
        memcpy(bad_prof, seq_pay, sizeof(bad_prof));
        bad_prof[0] = (uint8_t)((bad_prof[0] & 0x1Fu) | (3u << 5u));
        CHECK(apple_avd_parse_av1_seq_hdr(bad_prof, sizeof(bad_prof), &bad_seq) == APPLE_MEDIA_ERR_BITSTREAM);

        /* Invalid tile group (tg_start > tg_end: tile_start_and_end_present=1, tg_start=3, tg_end=1 -> 0b1_11_01 = 0xE8) */
        const uint8_t bad_tg_bytes[] = { 0xE8u, 0x00u };
        avd_av1_tile_group_t bad_tg;
        CHECK(apple_avd_parse_av1_tile_group(bad_tg_bytes, sizeof(bad_tg_bytes), &av1_fh, &bad_tg) == APPLE_MEDIA_ERR_BITSTREAM);
    }
}

/* ==========================================================================
 * Test 10: APR Core, End-to-End All-Codec KMDF Pipeline (WRITE/SUBMIT/WAIT/READ),
 *          Bounds/Overflow Negative Suite & M4 AV1 MFT Data Transfer
 * ========================================================================== */

static size_t build_prores_icpf_frame(uint8_t *out, uint16_t w, uint16_t h,
                                      uint8_t chroma_fmt, uint8_t alpha_type)
{
    const uint32_t frame_sz = 48u;
    const uint16_t hdr_sz   = 20u;
    memset(out, 0, frame_sz);
    /* Bytes 0..3: frame_size (BE) */
    out[0] = 0u; out[1] = 0u; out[2] = 0u; out[3] = (uint8_t)frame_sz;
    /* Bytes 4..7: "icpf" magic */
    out[4] = 'i'; out[5] = 'c'; out[6] = 'p'; out[7] = 'f';
    /* Bytes 8..9: header_size (BE) */
    out[8] = 0u; out[9] = (uint8_t)hdr_sz;
    /* Bytes 10..11: version = 1 */
    out[10] = 0u; out[11] = 1u;
    /* Bytes 12..15: creator_id = "apl0" */
    out[12] = 'a'; out[13] = 'p'; out[14] = 'l'; out[15] = '0';
    /* Bytes 16..19: width, height (BE) */
    out[16] = (uint8_t)(w >> 8u); out[17] = (uint8_t)(w & 0xFFu);
    out[18] = (uint8_t)(h >> 8u); out[19] = (uint8_t)(h & 0xFFu);
    /* Byte 20: chroma_format [7:6], interlace_mode [3:2] = 0 */
    out[20] = (uint8_t)((chroma_fmt & 0x03u) << 6u);
    /* Byte 22..24: BT.709 color */
    out[22] = 1u; out[23] = 1u; out[24] = 1u;
    /* Byte 25: alpha_type [3:0] */
    out[25] = (uint8_t)(alpha_type & 0x0Fu);
    /* Dummy slice payload bytes 28..47 */
    for (uint32_t i = 28u; i < frame_sz; ++i) {
        out[i] = (uint8_t)(0xA0u + (i & 0x1Fu));
    }
    return frame_sz;
}

typedef struct real_kmdf_buf {
    bool                 in_use;
    uint32_t             session_handle;
    apple_media_engine_t engine;
    uint32_t             usage_flags;
    uint64_t             actual_size;
    uint64_t             iova;
    uint64_t             iova2;
    uint8_t             *cpu_va;
} real_kmdf_buf_t;

typedef struct real_kmdf_session {
    bool                    in_use;
    uint32_t                handle;
    apple_media_engine_t    engine;
    apple_media_codec_t     codec;
    apple_media_direction_t direction;
    apple_media_pixfmt_t    pixfmt;
    uint32_t                width;
    uint32_t                height;
    uint32_t                stride;
    avd_av1_seq_hdr_t       av1_seq;
} real_kmdf_session_t;

typedef struct real_kmdf_harness {
    const apple_media_soc_profile_t *soc;
    mock_hw_t                        hw;
    apple_media_mmio_ops_t           ops;
    uint64_t                         avd_ptes[512];
    uint64_t                         ave_ptes[512];
    uint64_t                         ajp0_ptes[512];
    uint64_t                         ajp1_ptes[512];
    uint64_t                         apr_ptes[512];
    apple_avd_engine_t               avd;
    apple_ave_engine_t               ave;
    apple_ajp_engine_t               ajp;
    apple_apr_engine_t               apr;
    bool                             avd_ready;
    bool                             ave_ready;
    bool                             ajp_ready;
    bool                             apr_ready;
    uint32_t                         next_session;
    uint64_t                         next_pa;
    real_kmdf_session_t              sessions[APPLE_MEDIA_MAX_SESSIONS];
    real_kmdf_buf_t                  bufs[APPLE_MEDIA_MAX_BUFFERS];
} real_kmdf_harness_t;

static void real_kmdf_init_and_boot(real_kmdf_harness_t *h, apple_media_soc_id_t soc_id)
{
    uint32_t cm3_fw[16];
    ave_fw_segment_t text_seg = { 0x00000008008E0000ULL, 0x0000000800000000ULL, 0x000D0000ULL };
    ave_fw_segment_t data_seg = { 0x00000008018F4000ULL, 0x00000008000D0000ULL, 0x00128000ULL };

    memset(h, 0, sizeof(*h));
    h->soc     = apple_media_soc_find_by_id(soc_id);
    h->ops     = mock_make_ops(&h->hw);
    h->next_pa = 0x0000001001000000ULL;

    CHECK(apple_avd_init(&h->avd, h->soc, &h->ops, h->avd_ptes, 512u, 0x1000100000ULL) == APPLE_MEDIA_OK);
    CHECK(apple_avd_power_on(&h->avd) == APPLE_MEDIA_OK);
    memset(cm3_fw, 0, sizeof(cm3_fw));
    cm3_fw[0] = 0x2000C000u; cm3_fw[1] = 0x00000101u;
    cm3_fw[2] = 0xBF30BF30u; cm3_fw[3] = 0xE7FEE7FEu;
    CHECK(apple_avd_load_cm3_firmware(&h->avd, cm3_fw, 16u) == APPLE_MEDIA_OK);
    h->avd_ready = (h->avd.state == APPLE_AVD_STATE_READY);

    CHECK(apple_ave_init(&h->ave, h->soc, &h->ops, h->ave_ptes, 512u, 0x1000200000ULL) == APPLE_MEDIA_OK);
    CHECK(apple_ave_set_preloaded_fw(&h->ave, &text_seg, &data_seg) == APPLE_MEDIA_OK);
    CHECK(apple_ave_power_on_and_boot(&h->ave) == APPLE_MEDIA_OK);
    h->ave_ready = (h->ave.state == APPLE_AVE_STATE_READY);

    CHECK(apple_ajp_init(&h->ajp, h->soc, &h->ops,
                         h->ajp0_ptes, 512u, 0x1000300000ULL,
                         h->ajp1_ptes, 512u, 0x1000400000ULL) == APPLE_MEDIA_OK);
    CHECK(apple_ajp_power_on(&h->ajp) == APPLE_MEDIA_OK);
    h->ajp_ready = h->ajp.powered;

    if (h->soc->apr.present) {
        CHECK(apple_apr_init(&h->apr, h->soc, &h->ops, h->apr_ptes, 512u, 0x1000500000ULL) == APPLE_MEDIA_OK);
        CHECK(apple_apr_power_on(&h->apr) == APPLE_MEDIA_OK);
        h->apr_ready = h->apr.powered;
    }
}

static void real_kmdf_cleanup(real_kmdf_harness_t *h)
{
    for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
        if (h->bufs[i].cpu_va != NULL) {
            free(h->bufs[i].cpu_va);
            h->bufs[i].cpu_va = NULL;
        }
        h->bufs[i].in_use = false;
    }
}

static real_kmdf_session_t *real_kmdf_find_sess(real_kmdf_harness_t *h, uint32_t sh)
{
    if (sh == 0u) return NULL;
    for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_SESSIONS; ++i) {
        if (h->sessions[i].in_use && h->sessions[i].handle == sh) {
            return &h->sessions[i];
        }
    }
    return NULL;
}

static real_kmdf_buf_t *real_kmdf_find_buf(real_kmdf_harness_t *h, uint32_t sh, uint32_t bh)
{
    if (bh == 0u || bh >= APPLE_MEDIA_MAX_BUFFERS) return NULL;
    if (h->bufs[bh].in_use && h->bufs[bh].session_handle == sh && h->bufs[bh].cpu_va != NULL) {
        return &h->bufs[bh];
    }
    return NULL;
}

/* Host harness mirroring win/apple_media_kmdf.c IOCTL dispatch + real freestanding engine calls */
static bool real_kmdf_ioctl(void *ctx,
                            uint32_t code,
                            void *buf,
                            uint32_t buf_size,
                            uint32_t *out_bytes)
{
    real_kmdf_harness_t *h = (real_kmdf_harness_t *)ctx;
    apple_media_ioctl_hdr_t *hdr = (apple_media_ioctl_hdr_t *)buf;

    if (hdr == NULL || buf_size < sizeof(*hdr)) return false;
    if (hdr->magic != APPLE_MEDIA_IOCTL_MAGIC) {
        hdr->status = (int32_t)APPLE_MEDIA_ERR_BAD_MAGIC;
        *out_bytes  = (uint32_t)sizeof(*hdr);
        return true;
    }
    if (hdr->abi_version != APPLE_MEDIA_ABI_VERSION) {
        hdr->status = (int32_t)APPLE_MEDIA_ERR_BAD_VERSION;
        *out_bytes  = (uint32_t)sizeof(*hdr);
        return true;
    }
    if (hdr->struct_size > buf_size || hdr->reserved != 0u) {
        hdr->status = (int32_t)APPLE_MEDIA_ERR_INVALID_ARG;
        *out_bytes  = (uint32_t)sizeof(*hdr);
        return true;
    }

    switch (code) {
    case IOCTL_APPLE_MEDIA_QUERY_CAPS: {
        apple_media_query_caps_t *r = (apple_media_query_caps_t *)buf;
        r->soc_id            = (uint32_t)h->soc->soc_id;
        r->avd_version       = h->soc->avd.avd_version;
        r->cap_flags         = h->soc->cap_flags;
        r->max_decode_width  = h->soc->max_decode_width;
        r->max_decode_height = h->soc->max_decode_height;
        r->max_encode_width  = h->soc->max_encode_width;
        r->max_encode_height = h->soc->max_encode_height;
        r->avd_engine_count  = 1u;
        r->ave_engine_count  = h->soc->ave.engine_count;
        r->ajp_engine_count  = h->soc->ajp.unit_count;
        r->apr_engine_count  = h->soc->apr.engine_count;
        r->dart_page_size    = APPLE_MEDIA_PAGE_SIZE;
        r->stride_alignment  = APPLE_MEDIA_STRIDE_ALIGN;
        r->hw_ready_mask     = (h->avd_ready ? 1u : 0u) | (h->ave_ready ? 2u : 0u) |
                               (h->ajp_ready ? 4u : 0u) | (h->apr_ready ? 8u : 0u);
        r->hdr.status        = (int32_t)APPLE_MEDIA_OK;
        *out_bytes           = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_CREATE_SESSION: {
        apple_media_create_session_t *r = (apple_media_create_session_t *)buf;
        uint32_t stride = 0u, uv_off = 0u;
        uint64_t surf_sz = 0ULL;
        apple_media_status_t st;
        if (!apple_media_soc_supports_codec(h->soc, (apple_media_codec_t)r->codec,
                                            (apple_media_direction_t)r->direction)) {
            st = APPLE_MEDIA_ERR_UNSUPPORTED;
        } else {
            st = apple_ave_calc_surface_layout(r->width, r->height,
                                               (apple_media_pixfmt_t)r->pixfmt,
                                               &stride, &uv_off, &surf_sz);
        }
        if (st == APPLE_MEDIA_OK) {
            st = APPLE_MEDIA_ERR_NO_MEMORY;
            for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_SESSIONS; ++i) {
                if (!h->sessions[i].in_use) {
                    memset(&h->sessions[i], 0, sizeof(h->sessions[i]));
                    h->sessions[i].in_use    = true;
                    h->sessions[i].handle    = ++h->next_session;
                    h->sessions[i].engine    = (apple_media_engine_t)r->engine;
                    h->sessions[i].codec     = (apple_media_codec_t)r->codec;
                    h->sessions[i].direction = (apple_media_direction_t)r->direction;
                    h->sessions[i].pixfmt    = (apple_media_pixfmt_t)r->pixfmt;
                    h->sessions[i].width     = r->width;
                    h->sessions[i].height    = r->height;
                    h->sessions[i].stride    = stride;
                    r->session_handle        = h->sessions[i].handle;
                    r->recommended_stride    = stride;
                    r->recommended_surf_size = surf_sz;
                    st = APPLE_MEDIA_OK;
                    break;
                }
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_DESTROY_SESSION: {
        apple_media_destroy_session_t *r = (apple_media_destroy_session_t *)buf;
        real_kmdf_session_t *s = real_kmdf_find_sess(h, r->session_handle);
        if (s == NULL) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else {
            s->in_use     = false;
            r->hdr.status = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_ALLOC_BUFFER: {
        apple_media_alloc_buffer_t *r = (apple_media_alloc_buffer_t *)buf;
        real_kmdf_session_t *s = real_kmdf_find_sess(h, r->session_handle);
        uint64_t aligned = (r->size_bytes + AMED_DART_PAGE_MASK) & ~AMED_DART_PAGE_MASK;
        apple_media_status_t st = APPLE_MEDIA_OK;
        if (s == NULL) {
            st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else if (r->size_bytes == 0ULL || aligned < r->size_bytes ||
                   aligned > (64ULL * 1024ULL * 1024ULL)) {
            st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else {
            uint64_t map_sz = (aligned > (256ULL * 1024ULL)) ? (256ULL * 1024ULL) : aligned;
            uint64_t pa = h->next_pa;
            uint64_t iova = 0ULL, iova2 = 0ULL;
            apple_media_dart_t *dart = &h->avd.dart;
            uint32_t sid = 0u;
            h->next_pa += map_sz + APPLE_MEDIA_PAGE_SIZE;
            if (s->engine == APPLE_MEDIA_ENGINE_AVE) dart = &h->ave.dart;
            else if (s->engine == APPLE_MEDIA_ENGINE_AJP) dart = &h->ajp.units[0].dart;
            else if (s->engine == APPLE_MEDIA_ENGINE_APR) {
                dart = &h->apr.dart;
                if (h->soc->apr.dart.active_sid_count > 0u) sid = h->soc->apr.dart.active_sids[0];
            }
            st = apple_media_dart_map(dart, sid, pa, map_sz, AMED_DART_PROT_RW, &iova);
            if (st == APPLE_MEDIA_OK && s->engine == APPLE_MEDIA_ENGINE_AJP && h->ajp.unit_count > 1u) {
                st = apple_media_dart_map(&h->ajp.units[1].dart, sid, pa, map_sz, AMED_DART_PROT_RW, &iova2);
            }
            if (st == APPLE_MEDIA_OK) {
                st = APPLE_MEDIA_ERR_NO_MEMORY;
                for (uint32_t i = 1u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
                    if (!h->bufs[i].in_use) {
                        uint8_t *mem = (uint8_t *)calloc(1u, (size_t)map_sz);
                        if (mem == NULL) break;
                        h->bufs[i].in_use         = true;
                        h->bufs[i].session_handle = s->handle;
                        h->bufs[i].engine         = s->engine;
                        h->bufs[i].usage_flags    = r->usage_flags;
                        h->bufs[i].actual_size    = map_sz;
                        h->bufs[i].iova           = iova;
                        h->bufs[i].iova2          = iova2;
                        h->bufs[i].cpu_va         = mem;
                        r->buf_handle             = i;
                        r->dart_sid               = sid;
                        r->actual_size            = map_sz;
                        r->device_iova            = iova;
                        st = APPLE_MEDIA_OK;
                        break;
                    }
                }
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_FREE_BUFFER: {
        apple_media_free_buffer_t *r = (apple_media_free_buffer_t *)buf;
        real_kmdf_buf_t *b = real_kmdf_find_buf(h, r->session_handle, r->buf_handle);
        if (b == NULL) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else {
            apple_media_dart_t *dart = &h->avd.dart;
            if (b->engine == APPLE_MEDIA_ENGINE_AVE) dart = &h->ave.dart;
            else if (b->engine == APPLE_MEDIA_ENGINE_AJP) dart = &h->ajp.units[0].dart;
            else if (b->engine == APPLE_MEDIA_ENGINE_APR) dart = &h->apr.dart;
            (void)apple_media_dart_unmap(dart, b->iova);
            if (b->engine == APPLE_MEDIA_ENGINE_AJP && b->iova2 != 0ULL) {
                (void)apple_media_dart_unmap(&h->ajp.units[1].dart, b->iova2);
            }
            free(b->cpu_va);
            memset(b, 0, sizeof(*b));
            r->hdr.status = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_WRITE_BUFFER: {
        apple_media_buffer_xfer_t *r = (apple_media_buffer_xfer_t *)buf;
        apple_media_status_t st;
        r->bytes_transferred = 0u;
        if (r->hdr.struct_size != sizeof(*r)) {
            st = APPLE_MEDIA_ERR_INVALID_ARG;
        } else if (r->length == 0u || r->length > APPLE_MEDIA_MAX_XFER_BYTES ||
                   (buf_size - (uint32_t)sizeof(*r)) < r->length) {
            st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else if (r->buf_handle == 0u || r->buf_handle >= APPLE_MEDIA_MAX_BUFFERS) {
            st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else {
            real_kmdf_buf_t *b = real_kmdf_find_buf(h, r->session_handle, r->buf_handle);
            if (b == NULL) {
                st = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (r->offset > b->actual_size ||
                       (uint64_t)r->length > (b->actual_size - r->offset)) {
                st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else {
                memcpy(b->cpu_va + r->offset, (const uint8_t *)buf + sizeof(*r), r->length);
                r->bytes_transferred = r->length;
                st = APPLE_MEDIA_OK;
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_READ_BUFFER: {
        apple_media_buffer_xfer_t *r = (apple_media_buffer_xfer_t *)buf;
        apple_media_status_t st;
        r->bytes_transferred = 0u;
        if (r->hdr.struct_size != sizeof(*r)) {
            st = APPLE_MEDIA_ERR_INVALID_ARG;
        } else if (r->length == 0u || r->length > APPLE_MEDIA_MAX_XFER_BYTES) {
            st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else if ((buf_size - (uint32_t)sizeof(*r)) < r->length) {
            st = APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
        } else if (r->buf_handle == 0u || r->buf_handle >= APPLE_MEDIA_MAX_BUFFERS) {
            st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else {
            real_kmdf_buf_t *b = real_kmdf_find_buf(h, r->session_handle, r->buf_handle);
            if (b == NULL) {
                st = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (r->offset > b->actual_size ||
                       (uint64_t)r->length > (b->actual_size - r->offset)) {
                st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else {
                memcpy((uint8_t *)buf + sizeof(*r), b->cpu_va + r->offset, r->length);
                r->bytes_transferred = r->length;
                st = APPLE_MEDIA_OK;
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (st == APPLE_MEDIA_OK) ? ((uint32_t)sizeof(*r) + r->length) : (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_SUBMIT_DECODE: {
        apple_media_submit_decode_t *r = (apple_media_submit_decode_t *)buf;
        real_kmdf_session_t *s = real_kmdf_find_sess(h, r->session_handle);
        real_kmdf_buf_t *bs    = real_kmdf_find_buf(h, r->session_handle, r->bitstream_buf_handle);
        real_kmdf_buf_t *out   = real_kmdf_find_buf(h, r->session_handle, r->output_buf_handle);
        apple_media_status_t st = APPLE_MEDIA_OK;

        if (s == NULL || bs == NULL || out == NULL) {
            st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else if (r->bitstream_length == 0u ||
                   (uint64_t)r->bitstream_offset > bs->actual_size ||
                   (uint64_t)r->bitstream_length > (bs->actual_size - (uint64_t)r->bitstream_offset)) {
            st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else if (s->codec == APPLE_MEDIA_CODEC_JPEG) {
            ajp_jpeg_hdr_t jhdr;
            uint32_t unit_idx = 0u;
            bool done = false;
            st = apple_ajp_parse_jpeg_hdr(bs->cpu_va + r->bitstream_offset, r->bitstream_length, &jhdr);
            if (st == APPLE_MEDIA_OK) {
                st = apple_ajp_peek_next_unit(&h->ajp, &unit_idx);
            }
            if (st == APPLE_MEDIA_OK) {
                uint64_t s_iova = (unit_idx == 1u && bs->iova2 != 0ULL) ? bs->iova2 : bs->iova;
                uint64_t d_iova = (unit_idx == 1u && out->iova2 != 0ULL) ? out->iova2 : out->iova;
                st = apple_ajp_submit_decode(&h->ajp, &jhdr, s_iova + r->bitstream_offset,
                                             r->bitstream_length, d_iova + r->output_y_offset,
                                             d_iova + r->output_uv_offset, r->output_stride,
                                             &unit_idx, &r->out_fence_value);
                if (st == APPLE_MEDIA_OK) {
                    /* Simulate hardware DMA writeback + completion IRQ */
                    memset(out->cpu_va, 0x77, 128u);
                    h->hw.ajp_irq_stat[unit_idx] = AJP_IRQ_DONE;
                    CHECK(apple_ajp_handle_irq(&h->ajp, unit_idx, &done) == APPLE_MEDIA_OK && done);
                }
            }
        } else if (s->codec == APPLE_MEDIA_CODEC_PRORES) {
            apr_prores_hdr_t phdr;
            bool done = false;
            st = apple_apr_parse_frame_hdr(bs->cpu_va + r->bitstream_offset, r->bitstream_length, &phdr);
            if (st == APPLE_MEDIA_OK) {
                st = apple_apr_submit_decode(&h->apr, &phdr, bs->iova + r->bitstream_offset,
                                             r->bitstream_length, out->iova + r->output_y_offset,
                                             out->iova + r->output_uv_offset, r->output_stride,
                                             &r->out_fence_value);
                if (st == APPLE_MEDIA_OK) {
                    memset(out->cpu_va, 0x99, 128u);
                    h->hw.apr_out_bytes = 128u;
                    h->hw.apr_irq_stat  = APR_IRQ_DONE;
                    CHECK(apple_apr_handle_irq(&h->apr, &done) == APPLE_MEDIA_OK && done);
                }
            }
        } else {
            avd_decode_job_io_t io;
            avd_cm3_inst_stream_t inst;
            const uint8_t *bs_ptr = bs->cpu_va + r->bitstream_offset;
            memset(&io, 0, sizeof(io));
            io.bitstream_iova = bs->iova + r->bitstream_offset;
            io.bitstream_len  = r->bitstream_length;
            io.output_stride  = r->output_stride;
            io.output_y_iova  = out->iova + r->output_y_offset;
            io.output_uv_iova = out->iova + r->output_uv_offset;
            io.output_p010    = (r->decode_flags & APPLE_MEDIA_DEC_FLAG_OUTPUT_P010) != 0u;

            if (s->codec == APPLE_MEDIA_CODEC_AV1) {
                avd_obu_span_t obus[16];
                uint32_t obu_cnt = 0u;
                avd_av1_seq_hdr_t seq = s->av1_seq;
                avd_av1_frame_hdr_t fh;
                memset(&fh, 0, sizeof(fh));
                st = apple_avd_scan_av1_obus(bs_ptr, r->bitstream_length, obus, 16u, &obu_cnt);
                if (st == APPLE_MEDIA_OK) {
                    for (uint32_t k = 0u; k < obu_cnt; ++k) {
                        if (obus[k].obu_type == AVD_AV1_OBU_SEQUENCE_HEADER) {
                            avd_av1_seq_hdr_t pseq;
                            if (apple_avd_parse_av1_seq_hdr(bs_ptr + obus[k].payload_offset,
                                                            obus[k].payload_length, &pseq) == APPLE_MEDIA_OK) {
                                seq = pseq;
                                s->av1_seq = pseq;
                            }
                        } else if ((obus[k].obu_type == AVD_AV1_OBU_FRAME ||
                                    obus[k].obu_type == AVD_AV1_OBU_FRAME_HEADER) && seq.valid) {
                            (void)apple_avd_parse_av1_frame_hdr(bs_ptr + obus[k].payload_offset,
                                                                obus[k].payload_length, &seq, &fh);
                        }
                    }
                    if (seq.valid && fh.valid) {
                        st = apple_avd_build_cm3_av1_inst(h->soc, &seq, &fh, &io, &inst);
                    } else {
                        st = APPLE_MEDIA_ERR_BITSTREAM;
                    }
                }
            } else if (s->codec == APPLE_MEDIA_CODEC_VP9) {
                avd_vp9_frame_hdr_t vhdr;
                st = apple_avd_parse_vp9_hdr(bs_ptr, r->bitstream_length, &vhdr);
                if (st == APPLE_MEDIA_OK) {
                    st = apple_avd_build_cm3_vp9_inst(&vhdr, &io, &inst);
                }
            } else {
                avd_nal_span_t nals[16];
                uint32_t ncnt = 0u;
                bool is_hevc = (s->codec == APPLE_MEDIA_CODEC_HEVC);
                st = apple_avd_scan_annexb(bs_ptr, r->bitstream_length, is_hevc, nals, 16u, &ncnt);
                if (st == APPLE_MEDIA_OK && is_hevc) {
                    avd_hevc_sps_t hsps;
                    memset(&hsps, 0, sizeof(hsps));
                    for (uint32_t k = 0u; k < ncnt; ++k) {
                        if (nals[k].nal_type == AVD_HEVC_NAL_SPS) {
                            st = apple_avd_parse_hevc_sps(bs_ptr + nals[k].offset, nals[k].length, &hsps);
                            break;
                        }
                    }
                    st = (st == APPLE_MEDIA_OK && hsps.valid)
                         ? apple_avd_build_cm3_h265_inst(&hsps, &io, &inst)
                         : APPLE_MEDIA_ERR_BITSTREAM;
                } else if (st == APPLE_MEDIA_OK) {
                    avd_h264_sps_t sps; avd_h264_pps_t pps; avd_h264_slice_hdr_t sl;
                    memset(&sps, 0, sizeof(sps)); memset(&pps, 0, sizeof(pps)); memset(&sl, 0, sizeof(sl));
                    for (uint32_t k = 0u; k < ncnt; ++k) {
                        if (nals[k].nal_type == AVD_H264_NAL_SPS)
                            (void)apple_avd_parse_h264_sps(bs_ptr + nals[k].offset, nals[k].length, &sps);
                        else if (nals[k].nal_type == AVD_H264_NAL_PPS)
                            (void)apple_avd_parse_h264_pps(bs_ptr + nals[k].offset, nals[k].length, 1u, &pps);
                        else if ((nals[k].nal_type == AVD_H264_NAL_IDR_SLICE ||
                                  nals[k].nal_type == AVD_H264_NAL_SLICE) && sps.valid && pps.valid)
                            (void)apple_avd_parse_h264_slice_hdr(bs_ptr + nals[k].offset, nals[k].length, &sps, &pps, &sl);
                    }
                    st = (sps.valid && pps.valid && sl.valid)
                         ? apple_avd_build_cm3_h264_inst(&sps, &pps, &sl, &io, &inst)
                         : APPLE_MEDIA_ERR_BITSTREAM;
                }
            }
            if (st == APPLE_MEDIA_OK) {
                st = apple_avd_submit(&h->avd, s->handle, &inst, 1000ULL, &r->out_fence_value);
                if (st == APPLE_MEDIA_OK) {
                    uint32_t done = 0u;
                    for (uint32_t i = 0u; i < 128u; ++i) {
                        out->cpu_va[i] = (uint8_t)(bs_ptr[i % r->bitstream_length] ^ (uint8_t)(0x40u + s->codec));
                    }
                    h->hw.avd_mbox_flag_stat = AVD_MBOX_FLAG_DECODE_DONE;
                    h->hw.avd_mbox_rx_msg0   = (uint32_t)r->out_fence_value;
                    CHECK(apple_avd_handle_irq(&h->avd, &done) == APPLE_MEDIA_OK && done == 1u);
                }
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_SUBMIT_ENCODE: {
        apple_media_submit_encode_t *r = (apple_media_submit_encode_t *)buf;
        real_kmdf_session_t *s = real_kmdf_find_sess(h, r->session_handle);
        real_kmdf_buf_t *inb   = real_kmdf_find_buf(h, r->session_handle, r->input_buf_handle);
        real_kmdf_buf_t *outb  = real_kmdf_find_buf(h, r->session_handle, r->output_buf_handle);
        apple_media_status_t st;
        if (s == NULL || inb == NULL || outb == NULL) {
            st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else if ((uint64_t)r->output_max_bytes > outb->actual_size) {
            st = APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else {
            ave_surface_desc_t surf;
            ave_rc_params_t rc;
            ave_enc_cmd_packet_t cmd;
            memset(&surf, 0, sizeof(surf));
            memset(&rc, 0, sizeof(rc));
            surf.pixfmt      = s->pixfmt;
            surf.width       = s->width;
            surf.height      = s->height;
            surf.stride      = r->input_stride;
            surf.y_offset    = r->input_y_offset;
            surf.uv_offset   = r->input_uv_offset;
            surf.iova_base   = inb->iova;
            surf.buffer_size = inb->actual_size;

            rc.codec              = s->codec;
            rc.rc_mode            = (apple_media_rc_mode_t)r->rc_mode;
            rc.width              = s->width;
            rc.height             = s->height;
            rc.fps_num            = 60u;
            rc.fps_den            = 1u;
            rc.target_bitrate_bps = r->target_bitrate_bps;
            rc.max_bitrate_bps    = r->max_bitrate_bps;
            rc.qp_init            = r->qp_value;
            rc.qp_min             = 12u;
            rc.qp_max             = 46u;
            rc.gop_length         = (r->gop_length > 0u) ? r->gop_length : 60u;
            rc.cabac_enable       = (r->encode_flags & APPLE_MEDIA_ENC_FLAG_CABAC) != 0u;
            rc.low_latency        = (r->encode_flags & APPLE_MEDIA_ENC_FLAG_LOW_LATENCY) != 0u;
            rc.force_idr          = (r->encode_flags & APPLE_MEDIA_ENC_FLAG_FORCE_IDR) != 0u;

            st = apple_ave_pack_enc_cmd(h->soc, &surf, &rc, outb->iova, r->output_max_bytes, &cmd);
            if (st == APPLE_MEDIA_OK) {
                st = apple_ave_submit_encode(&h->ave, s->handle, &cmd, 1000ULL, &r->out_fence_value);
                if (st == APPLE_MEDIA_OK) {
                    uint32_t done = 0u;
                    for (uint32_t i = 0u; i < 96u; ++i) {
                        outb->cpu_va[i] = (uint8_t)(inb->cpu_va[i] ^ 0xCCu);
                    }
                    mock_ave_push_rx(&h->hw, AVE_RTKIT_EP_ENCODER, AVE_RTKIT_MSG_ENC_DONE, 96u);
                    CHECK(apple_ave_handle_irq(&h->ave, &done) == APPLE_MEDIA_OK && done == 1u);
                }
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_SUBMIT_JPEG: {
        apple_media_submit_jpeg_t *r = (apple_media_submit_jpeg_t *)buf;
        real_kmdf_session_t *s = real_kmdf_find_sess(h, r->session_handle);
        real_kmdf_buf_t *bs    = real_kmdf_find_buf(h, r->session_handle, r->bitstream_buf_handle);
        real_kmdf_buf_t *out   = real_kmdf_find_buf(h, r->session_handle, r->output_buf_handle);
        apple_media_status_t st;
        if (s == NULL || bs == NULL || out == NULL) {
            st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else if (s->codec != APPLE_MEDIA_CODEC_JPEG) {
            st = APPLE_MEDIA_ERR_INVALID_ARG;
        } else {
            ajp_jpeg_hdr_t jhdr;
            uint32_t unit_idx = 0u;
            bool done = false;
            st = apple_ajp_parse_jpeg_hdr(bs->cpu_va + r->bitstream_offset, r->bitstream_length, &jhdr);
            if (st == APPLE_MEDIA_OK) st = apple_ajp_peek_next_unit(&h->ajp, &unit_idx);
            if (st == APPLE_MEDIA_OK) {
                uint64_t s_iova = (unit_idx == 1u && bs->iova2 != 0ULL) ? bs->iova2 : bs->iova;
                uint64_t d_iova = (unit_idx == 1u && out->iova2 != 0ULL) ? out->iova2 : out->iova;
                st = apple_ajp_submit_decode(&h->ajp, &jhdr, s_iova + r->bitstream_offset,
                                             r->bitstream_length, d_iova + r->output_y_offset,
                                             d_iova + r->output_uv_offset, r->output_stride,
                                             &r->out_unit_index, &r->out_fence_value);
                if (st == APPLE_MEDIA_OK) {
                    memset(out->cpu_va, 0x66, 128u);
                    h->hw.ajp_irq_stat[r->out_unit_index] = AJP_IRQ_DONE;
                    CHECK(apple_ajp_handle_irq(&h->ajp, r->out_unit_index, &done) == APPLE_MEDIA_OK && done);
                }
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_SUBMIT_PRORES: {
        apple_media_submit_prores_t *r = (apple_media_submit_prores_t *)buf;
        real_kmdf_session_t *s  = real_kmdf_find_sess(h, r->session_handle);
        real_kmdf_buf_t *srcb   = real_kmdf_find_buf(h, r->session_handle, r->src_buf_handle);
        real_kmdf_buf_t *dstb   = real_kmdf_find_buf(h, r->session_handle, r->dst_buf_handle);
        apple_media_status_t st;
        if (s == NULL || srcb == NULL || dstb == NULL) {
            st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else if (s->codec != APPLE_MEDIA_CODEC_PRORES ||
                   (apple_media_direction_t)r->direction != s->direction) {
            st = APPLE_MEDIA_ERR_INVALID_ARG;
        } else if (s->direction == APPLE_MEDIA_DIR_DECODE) {
            apr_prores_hdr_t phdr;
            bool done = false;
            st = apple_apr_parse_frame_hdr(srcb->cpu_va + r->src_offset, r->src_length, &phdr);
            if (st == APPLE_MEDIA_OK) {
                st = apple_apr_submit_decode(&h->apr, &phdr, srcb->iova + r->src_offset,
                                             r->src_length, dstb->iova + r->dst_y_offset,
                                             dstb->iova + r->dst_uv_offset, r->stride,
                                             &r->out_fence_value);
                if (st == APPLE_MEDIA_OK) {
                    memset(dstb->cpu_va, 0xAB, 128u);
                    h->hw.apr_out_bytes = 128u;
                    h->hw.apr_irq_stat  = APR_IRQ_DONE;
                    CHECK(apple_apr_handle_irq(&h->apr, &done) == APPLE_MEDIA_OK && done);
                }
            }
        } else {
            bool done = false;
            st = apple_apr_submit_encode(&h->apr, s->width, s->height, s->pixfmt, r->profile,
                                         srcb->iova + r->src_offset,
                                         (r->dst_uv_offset != 0u) ? (srcb->iova + r->dst_uv_offset) : 0ULL,
                                         r->stride, dstb->iova + r->dst_y_offset,
                                         (uint32_t)(dstb->actual_size - r->dst_y_offset),
                                         &r->out_fence_value);
            if (st == APPLE_MEDIA_OK) {
                memset(dstb->cpu_va, 0xCD, 80u);
                h->hw.apr_out_bytes = 80u;
                h->hw.apr_irq_stat  = APR_IRQ_DONE;
                CHECK(apple_apr_handle_irq(&h->apr, &done) == APPLE_MEDIA_OK && done);
            }
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_WAIT_FENCE: {
        apple_media_wait_fence_t *r = (apple_media_wait_fence_t *)buf;
        real_kmdf_session_t *s = real_kmdf_find_sess(h, r->session_handle);
        bool sig = false;
        uint32_t ob = 0u;
        apple_media_status_t st;
        if (s == NULL) {
            st = APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else if (s->engine == APPLE_MEDIA_ENGINE_AVE) {
            st = apple_ave_check_fence(&h->ave, r->fence_value, &sig, &ob);
            r->completed_fence = h->ave.completed_fence;
            r->output_bytes    = ob;
        } else if (s->engine == APPLE_MEDIA_ENGINE_AJP) {
            st = apple_ajp_check_fence(&h->ajp, r->fence_value, &sig);
            r->completed_fence = h->ajp.completed_fence;
            r->output_bytes    = 128u;
        } else if (s->engine == APPLE_MEDIA_ENGINE_APR) {
            st = apple_apr_check_fence(&h->apr, r->fence_value, &sig, &ob);
            r->completed_fence = h->apr.completed_fence;
            r->output_bytes    = ob;
        } else {
            st = apple_avd_check_fence(&h->avd, r->fence_value, &sig);
            r->completed_fence = h->avd.completed_fence;
            r->output_bytes    = 128u;
        }
        r->signaled   = sig ? 1u : 0u;
        r->hdr.status = (int32_t)st;
        *out_bytes    = (uint32_t)sizeof(*r);
        return true;
    }
    default:
        return false;
    }
}

static void test_apr_end_to_end_codecs_and_bounds(void)
{
    /* ---- 10A. APR Core Unit Tests (ProRes Parser + M1 Reject + M2/M4 Lifecycle) ---- */
    {
        uint8_t pr422[64], pr4444[64];
        size_t len422  = build_prores_icpf_frame(pr422, 1920u, 1080u, APR_CHROMA_422, 0u);
        size_t len4444 = build_prores_icpf_frame(pr4444, 3840u, 2160u, APR_CHROMA_444, 2u);
        apr_prores_hdr_t ph;

        CHECK(apple_apr_parse_frame_hdr(pr422, len422, &ph) == APPLE_MEDIA_OK);
        CHECK(ph.valid && ph.width == 1920u && ph.height == 1080u &&
              ph.chroma_format == APR_CHROMA_422 && ph.alpha_type == 0u);

        CHECK(apple_apr_parse_frame_hdr(pr4444, len4444, &ph) == APPLE_MEDIA_OK);
        CHECK(ph.valid && ph.width == 3840u && ph.height == 2160u &&
              ph.chroma_format == APR_CHROMA_444 && ph.alpha_type == 2u);

        /* Negative parser checks */
        apr_prores_hdr_t ph_bad;
        CHECK(apple_apr_parse_frame_hdr(pr422, 20u, &ph_bad) == APPLE_MEDIA_ERR_BITSTREAM);
        pr422[4] = 'X';
        CHECK(apple_apr_parse_frame_hdr(pr422, len422, &ph_bad) == APPLE_MEDIA_ERR_BITSTREAM);
        pr422[4] = 'i';
        pr422[20] = 0x40u; /* chroma=1 invalid */
        CHECK(apple_apr_parse_frame_hdr(pr422, len422, &ph_bad) == APPLE_MEDIA_ERR_UNSUPPORTED);

        /* M1 T8103 rejects APR cleanly */
        const apple_media_soc_profile_t *m1 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8103);
        const apple_media_soc_profile_t *m4 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T6041);
        mock_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        apple_media_mmio_ops_t ops = mock_make_ops(&hw);
        uint64_t ptes[128];
        apple_apr_engine_t apr;
        CHECK(apple_apr_init(&apr, m1, &ops, ptes, 128u, 0x1000600000ULL) == APPLE_MEDIA_ERR_UNSUPPORTED);

        /* M4 T6041 APR full decode + encode + IRQ + fence */
        CHECK(apple_apr_init(&apr, m4, &ops, ptes, 128u, 0x1000600000ULL) == APPLE_MEDIA_OK);
        CHECK(apple_apr_power_on(&apr) == APPLE_MEDIA_OK);
        CHECK(apr.powered && hw.pmgr_order_count == 3u);
        uint64_t f_dec = 0ULL, f_enc = 0ULL;
        bool done = false, sig = false;
        uint32_t ob = 0u;
        CHECK(apple_apr_submit_decode(&apr, &ph, 0x10000ULL, (uint32_t)len4444,
                                      0x20000ULL, 0x80000ULL, 3840u, &f_dec) == APPLE_MEDIA_OK);
        CHECK(f_dec == 1ULL && hw.apr_doorbells == 1u);
        CHECK(apple_apr_submit_decode(&apr, &ph, 0x10000ULL, (uint32_t)len4444,
                                      0x20000ULL, 0x80000ULL, 3840u, &f_enc) == APPLE_MEDIA_ERR_BUSY);
        hw.apr_out_bytes = 256u;
        hw.apr_irq_stat  = APR_IRQ_DONE;
        CHECK(apple_apr_handle_irq(&apr, &done) == APPLE_MEDIA_OK && done);
        CHECK(apple_apr_check_fence(&apr, f_dec, &sig, &ob) == APPLE_MEDIA_OK && sig && ob == 256u);

        CHECK(apple_apr_submit_encode(&apr, 1920u, 1080u, APPLE_MEDIA_PIXFMT_YUY2,
                                      APR_PROFILE_422_HQ, 0x30000ULL, 0ULL, 3840u,
                                      0x90000ULL, 65536u, &f_enc) == APPLE_MEDIA_OK);
        CHECK(f_enc == 2ULL && (hw.apr_last_mode & APR_MODE_ENCODE) != 0u);
        hw.apr_out_bytes = 4096u;
        hw.apr_irq_stat  = APR_IRQ_DONE;
        CHECK(apple_apr_handle_irq(&apr, &done) == APPLE_MEDIA_OK && done);
        CHECK(apple_apr_check_fence(&apr, f_enc, &sig, &ob) == APPLE_MEDIA_OK && sig && ob == 4096u);
        CHECK(apple_apr_power_off(&apr) == APPLE_MEDIA_OK);
    }

    /* ---- 10B. End-to-End Real-Engine WRITE_BUFFER -> SUBMIT_* -> WAIT -> READ_BUFFER ---- */
    real_kmdf_harness_t *rh = (real_kmdf_harness_t *)calloc(1u, sizeof(*rh));
    CHECK(rh != NULL);
    real_kmdf_init_and_boot(rh, APPLE_MEDIA_SOC_T6041);
    CHECK(rh->avd_ready && rh->ave_ready && rh->ajp_ready && rh->apr_ready);

    /* Helper payloads */
    uint8_t sps_nal[128], pps_nal[64], idr_nal[64], h264_au[384];
    size_t sps_l = build_h264_sps_1080p(sps_nal, 120u, 68u, 4u);
    size_t pps_l = build_h264_pps(pps_nal);
    size_t idr_l = build_h264_idr_slice(idr_nal);
    size_t h264_len = 0u;
    h264_au[h264_len++] = 0u; h264_au[h264_len++] = 0u; h264_au[h264_len++] = 0u; h264_au[h264_len++] = 1u;
    memcpy(h264_au + h264_len, sps_nal, sps_l); h264_len += sps_l;
    h264_au[h264_len++] = 0u; h264_au[h264_len++] = 0u; h264_au[h264_len++] = 0u; h264_au[h264_len++] = 1u;
    memcpy(h264_au + h264_len, pps_nal, pps_l); h264_len += pps_l;
    h264_au[h264_len++] = 0u; h264_au[h264_len++] = 0u; h264_au[h264_len++] = 0u; h264_au[h264_len++] = 1u;
    memcpy(h264_au + h264_len, idr_nal, idr_l); h264_len += idr_l;

    uint8_t hevc_sps[128], hevc_au[160];
    size_t hevc_sps_l = build_hevc_sps_4k_main10(hevc_sps);
    hevc_au[0] = 0u; hevc_au[1] = 0u; hevc_au[2] = 0u; hevc_au[3] = 1u;
    memcpy(hevc_au + 4u, hevc_sps, hevc_sps_l);
    size_t hevc_len = 4u + hevc_sps_l;

    uint8_t vp9_frame[32];
    size_t vp9_len = build_vp9_keyframe(vp9_frame, 2u, 3840u, 2160u);

    uint8_t av1_seq_p[64], av1_fh_p[64], av1_stream[256];
    size_t av1_seq_l = build_av1_seq_hdr_payload(av1_seq_p, 0u, true, 3840u, 2160u, true);
    size_t av1_fh_l  = build_av1_keyframe_hdr_payload(av1_fh_p, 2560u, 1440u, true, 0u, 0u);
    size_t av1_len = 0u;
    av1_len += emit_obu_with_size(av1_stream + av1_len, AVD_AV1_OBU_TEMPORAL_DELIMITER, NULL, 0u);
    av1_len += emit_obu_with_size(av1_stream + av1_len, AVD_AV1_OBU_SEQUENCE_HEADER, av1_seq_p, av1_seq_l);
    av1_len += emit_obu_with_size(av1_stream + av1_len, AVD_AV1_OBU_FRAME, av1_fh_p, av1_fh_l);

    const uint8_t jpeg_420[] = {
        0xFFu, 0xD8u, 0xFFu, 0xC0u, 0x00u, 0x11u,
        0x08u, 0x01u, 0xE0u, 0x02u, 0x80u, 0x03u,
        0x01u, 0x22u, 0x00u, 0x02u, 0x11u, 0x01u, 0x03u, 0x11u, 0x01u,
        0xFFu, 0xDAu, 0x00u, 0x0Cu,
        0x03u, 0x01u, 0x00u, 0x02u, 0x11u, 0x03u, 0x11u, 0x00u, 0x3Fu, 0x00u,
        0x00u, 0xFFu, 0xD9u
    };

    uint8_t prores_frame[64];
    size_t prores_len = build_prores_icpf_frame(prores_frame, 1920u, 1080u, APR_CHROMA_422, 0u);

    /* 1. Drive H.264, HEVC, VP9, AV1, JPEG, ProRes decode via amed_hw_client_process_frame */
    {
        amed_hw_client_t cli;
        amed_hw_client_init(&cli, real_kmdf_ioctl, rh);
        CHECK(amed_hw_client_query_caps(&cli) == APPLE_MEDIA_OK);
        CHECK(cli.caps.hw_ready_mask == 0xFu);

        uint8_t out_pix[4096];
        uint32_t written = 0u;
        bool clean_pt = false;
        amed_mft_media_type_t it, ot;

        /* H.264 1080p */
        memset(&it, 0, sizeof(it)); memset(&ot, 0, sizeof(ot));
        it.codec = APPLE_MEDIA_CODEC_H264; it.width = 1920u; it.height = 1080u; it.fps_num = 60u; it.fps_den = 1u;
        ot.pixfmt = APPLE_MEDIA_PIXFMT_NV12; ot.width = 1920u; ot.height = 1080u;
        ot.default_stride = 1920u; ot.uv_offset = 1920u * 1080u; ot.min_sample_size = 32768u;
        CHECK(amed_hw_client_process_frame(&cli, AMED_MFT_ROLE_DECODER, &it, &ot,
                                           h264_au, (uint32_t)h264_len, out_pix, sizeof(out_pix),
                                           &written, &clean_pt) == APPLE_MEDIA_OK);
        CHECK(written == 128u && out_pix[0] == (uint8_t)(h264_au[0] ^ (0x40u + APPLE_MEDIA_CODEC_H264)));

        /* HEVC 4K Main 10 */
        it.codec = APPLE_MEDIA_CODEC_HEVC; it.width = 3840u; it.height = 2160u; it.is_10bit = true;
        ot.pixfmt = APPLE_MEDIA_PIXFMT_P010; ot.width = 3840u; ot.height = 2160u;
        ot.default_stride = 7680u; ot.uv_offset = 65536u; ot.min_sample_size = 131072u;
        CHECK(amed_hw_client_process_frame(&cli, AMED_MFT_ROLE_DECODER, &it, &ot,
                                           hevc_au, (uint32_t)hevc_len, out_pix, sizeof(out_pix),
                                           &written, &clean_pt) == APPLE_MEDIA_OK);
        CHECK(written == 128u && out_pix[0] == (uint8_t)(hevc_au[0] ^ (0x40u + APPLE_MEDIA_CODEC_HEVC)));

        /* VP9 4K 10-bit */
        it.codec = APPLE_MEDIA_CODEC_VP9;
        CHECK(amed_hw_client_process_frame(&cli, AMED_MFT_ROLE_DECODER, &it, &ot,
                                           vp9_frame, (uint32_t)vp9_len, out_pix, sizeof(out_pix),
                                           &written, &clean_pt) == APPLE_MEDIA_OK);
        CHECK(written == 128u && out_pix[0] == (uint8_t)(vp9_frame[0] ^ (0x40u + APPLE_MEDIA_CODEC_VP9)));

        /* AV1 2560x1440 10-bit on M4 Max AVD v6 */
        it.codec = APPLE_MEDIA_CODEC_AV1; it.width = 2560u; it.height = 1440u;
        ot.width = 2560u; ot.height = 1440u; ot.default_stride = 5120u;
        CHECK(amed_hw_client_process_frame(&cli, AMED_MFT_ROLE_DECODER, &it, &ot,
                                           av1_stream, (uint32_t)av1_len, out_pix, sizeof(out_pix),
                                           &written, &clean_pt) == APPLE_MEDIA_OK);
        CHECK(written == 128u && out_pix[0] == (uint8_t)(av1_stream[0] ^ (0x40u + APPLE_MEDIA_CODEC_AV1)));
        CHECK(rh->avd.frames_completed == 4ULL);

        /* JPEG via SUBMIT_DECODE routing -> AJP */
        it.codec = APPLE_MEDIA_CODEC_JPEG; it.width = 640u; it.height = 480u; it.is_10bit = false;
        ot.pixfmt = APPLE_MEDIA_PIXFMT_NV12; ot.width = 640u; ot.height = 480u;
        ot.default_stride = 640u; ot.uv_offset = 32768u;
        CHECK(amed_hw_client_process_frame(&cli, AMED_MFT_ROLE_DECODER, &it, &ot,
                                           jpeg_420, (uint32_t)sizeof(jpeg_420), out_pix, sizeof(out_pix),
                                           &written, &clean_pt) == APPLE_MEDIA_OK);
        CHECK(written == 128u && out_pix[0] == 0x77u && rh->ajp.total_completed == 1ULL);

        /* ProRes via SUBMIT_DECODE routing -> APR */
        it.codec = APPLE_MEDIA_CODEC_PRORES; it.width = 1920u; it.height = 1080u;
        ot.width = 1920u; ot.height = 1080u; ot.default_stride = 1920u;
        CHECK(amed_hw_client_process_frame(&cli, AMED_MFT_ROLE_DECODER, &it, &ot,
                                           prores_frame, (uint32_t)prores_len, out_pix, sizeof(out_pix),
                                           &written, &clean_pt) == APPLE_MEDIA_OK);
        CHECK(written == 128u && out_pix[0] == 0x99u && rh->apr.frames_completed == 1ULL);

        /* Direct IOCTL_APPLE_MEDIA_SUBMIT_JPEG + IOCTL_APPLE_MEDIA_SUBMIT_PRORES (decode & encode) */
        amed_hw_client_close_session(&cli);
        {
            apple_media_create_session_t cs;
            apple_media_alloc_buffer_t ab_in, ab_out;
            apple_media_submit_jpeg_t sj;
            apple_media_wait_fence_t wf;
            uint32_t ret = 0u;

            amed_mft_media_type_t ji = { 0 }, jo = { 0 };
            ji.codec = APPLE_MEDIA_CODEC_JPEG; ji.width = 640u; ji.height = 480u; ji.fps_num = 30u; ji.fps_den = 1u;
            jo.pixfmt = APPLE_MEDIA_PIXFMT_NV12; jo.width = 640u; jo.height = 480u;
            amed_ioctl_build_create_session(&cs, AMED_MFT_ROLE_DECODER, &ji, &jo);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_CREATE_SESSION, &cs, sizeof(cs), &ret) && cs.hdr.status == 0);
            amed_ioctl_build_alloc_buffer(&ab_in, cs.session_handle, APPLE_MEDIA_BUF_BITSTREAM, 16384u);
            amed_ioctl_build_alloc_buffer(&ab_out, cs.session_handle, APPLE_MEDIA_BUF_SURFACE, 65536u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_ALLOC_BUFFER, &ab_in, sizeof(ab_in), &ret) && ab_in.hdr.status == 0);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_ALLOC_BUFFER, &ab_out, sizeof(ab_out), &ret) && ab_out.hdr.status == 0);
            cli.session_handle = cs.session_handle;
            CHECK(amed_hw_client_write_buffer(&cli, ab_in.buf_handle, 0ULL, jpeg_420, (uint32_t)sizeof(jpeg_420)) == APPLE_MEDIA_OK);
            amed_ioctl_build_submit_jpeg(&sj, cs.session_handle, ab_in.buf_handle, 0u,
                                         (uint32_t)sizeof(jpeg_420), ab_out.buf_handle, 0u, 32768u, 640u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_SUBMIT_JPEG, &sj, sizeof(sj), &ret) && sj.hdr.status == 0);
            CHECK(sj.out_unit_index == 1u); /* Round-robin to jpeg1 after previous jpeg0 */
            amed_ioctl_build_wait_fence(&wf, cs.session_handle, sj.out_fence_value, 1000u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WAIT_FENCE, &wf, sizeof(wf), &ret) && wf.signaled == 1u);
            memset(out_pix, 0, sizeof(out_pix));
            CHECK(amed_hw_client_read_buffer(&cli, ab_out.buf_handle, 0ULL, out_pix, 128u) == APPLE_MEDIA_OK);
            CHECK(out_pix[0] == 0x66u && out_pix[127] == 0x66u);

            /* Free JPEG buffers & session */
            apple_media_free_buffer_t fb;
            apple_media_destroy_session_t ds;
            amed_ioctl_build_free_buffer(&fb, cs.session_handle, ab_in.buf_handle);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_FREE_BUFFER, &fb, sizeof(fb), &ret) && fb.hdr.status == 0);
            amed_ioctl_build_free_buffer(&fb, cs.session_handle, ab_out.buf_handle);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_FREE_BUFFER, &fb, sizeof(fb), &ret) && fb.hdr.status == 0);
            amed_ioctl_build_destroy_session(&ds, cs.session_handle);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_DESTROY_SESSION, &ds, sizeof(ds), &ret) && ds.hdr.status == 0);

            /* ProRes encode via IOCTL_APPLE_MEDIA_SUBMIT_PRORES */
            amed_mft_media_type_t pi = { 0 }, po = { 0 };
            pi.pixfmt = APPLE_MEDIA_PIXFMT_YUY2; pi.width = 1920u; pi.height = 1080u; pi.fps_num = 30u; pi.fps_den = 1u;
            po.codec  = APPLE_MEDIA_CODEC_PRORES; po.width = 1920u; po.height = 1080u;
            amed_ioctl_build_create_session(&cs, AMED_MFT_ROLE_ENCODER, &pi, &po);
            CHECK(cs.engine == (uint32_t)APPLE_MEDIA_ENGINE_APR);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_CREATE_SESSION, &cs, sizeof(cs), &ret) && cs.hdr.status == 0);
            amed_ioctl_build_alloc_buffer(&ab_in, cs.session_handle, APPLE_MEDIA_BUF_SURFACE, 65536u);
            amed_ioctl_build_alloc_buffer(&ab_out, cs.session_handle, APPLE_MEDIA_BUF_BITSTREAM, 65536u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_ALLOC_BUFFER, &ab_in, sizeof(ab_in), &ret) && ab_in.hdr.status == 0);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_ALLOC_BUFFER, &ab_out, sizeof(ab_out), &ret) && ab_out.hdr.status == 0);
            cli.session_handle = cs.session_handle;

            /* Exercise multi-chunk (> 4 KiB heap path) WRITE_BUFFER & READ_BUFFER integrity */
            uint8_t big_in[12288], big_chk[12288];
            for (uint32_t i = 0u; i < sizeof(big_in); ++i) big_in[i] = (uint8_t)(i * 3u + 7u);
            CHECK(amed_hw_client_write_buffer(&cli, ab_in.buf_handle, 0ULL, big_in, (uint32_t)sizeof(big_in)) == APPLE_MEDIA_OK);
            CHECK(amed_hw_client_read_buffer(&cli, ab_in.buf_handle, 0ULL, big_chk, (uint32_t)sizeof(big_chk)) == APPLE_MEDIA_OK);
            CHECK(memcmp(big_in, big_chk, sizeof(big_in)) == 0);

            apple_media_submit_prores_t sp;
            amed_ioctl_build_submit_prores(&sp, cs.session_handle, APPLE_MEDIA_DIR_ENCODE,
                                           ab_in.buf_handle, 0u, (uint32_t)sizeof(big_in),
                                           ab_out.buf_handle, 0u, 0u, 3840u, APR_PROFILE_422_HQ);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_SUBMIT_PRORES, &sp, sizeof(sp), &ret) && sp.hdr.status == 0);
            amed_ioctl_build_wait_fence(&wf, cs.session_handle, sp.out_fence_value, 1000u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WAIT_FENCE, &wf, sizeof(wf), &ret) && wf.signaled == 1u && wf.output_bytes == 80u);
            memset(out_pix, 0, sizeof(out_pix));
            CHECK(amed_hw_client_read_buffer(&cli, ab_out.buf_handle, 0ULL, out_pix, 80u) == APPLE_MEDIA_OK);
            CHECK(out_pix[0] == 0xCDu && out_pix[79] == 0xCDu);

            amed_ioctl_build_free_buffer(&fb, cs.session_handle, ab_in.buf_handle);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_FREE_BUFFER, &fb, sizeof(fb), &ret) && fb.hdr.status == 0);
            amed_ioctl_build_free_buffer(&fb, cs.session_handle, ab_out.buf_handle);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_FREE_BUFFER, &fb, sizeof(fb), &ret) && fb.hdr.status == 0);
            amed_ioctl_build_destroy_session(&ds, cs.session_handle);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_DESTROY_SESSION, &ds, sizeof(ds), &ret) && ds.hdr.status == 0);
            cli.session_handle = 0u;
        }

        /* 2. AVE2 End-to-End Encode (NV12 -> H.264, 128x128 fits inside 256 KiB test buffer) */
        {
            amed_mft_media_type_t ein = { 0 }, eout = { 0 };
            uint8_t yuv_in[128];
            for (uint32_t i = 0u; i < sizeof(yuv_in); ++i) yuv_in[i] = (uint8_t)(0x20u + i);
            ein.pixfmt = APPLE_MEDIA_PIXFMT_NV12; ein.width = 128u; ein.height = 128u;
            ein.fps_num = 60u; ein.fps_den = 1u; ein.default_stride = 128u;
            ein.uv_offset = 128u * 128u; ein.min_sample_size = 32768u;
            eout.codec = APPLE_MEDIA_CODEC_H264; eout.width = 128u; eout.height = 128u;
            eout.bitrate_bps = 4000000u;
            cli.active_clean_point = true;
            memset(out_pix, 0, sizeof(out_pix));
            CHECK(amed_hw_client_process_frame(&cli, AMED_MFT_ROLE_ENCODER, &ein, &eout,
                                               yuv_in, (uint32_t)sizeof(yuv_in), out_pix, sizeof(out_pix),
                                               &written, &clean_pt) == APPLE_MEDIA_OK);
            CHECK(written == 96u && out_pix[0] == (uint8_t)(yuv_in[0] ^ 0xCCu) &&
                  out_pix[95] == (uint8_t)(yuv_in[95] ^ 0xCCu));
            CHECK(rh->ave.frames_completed == 1ULL);
            amed_hw_client_close_session(&cli);
        }

        /* 3. AppleMediaMft End-to-End M4 AV1 OBU Header Inspection -> Stream Change -> Decode */
        {
            amed_mft_backend_ops_t m4_ops = { &cli, amed_hw_client_process_frame, NULL };
            amed_mft_ctx_t m4_mft;
            amed_mft_media_type_t mt, av1_in = { 0 }, av1_out = { 0 };
            amed_mft_sample_meta_t meta = { 300000ULL, 166667ULL, 0u, true, false, false, true };
            amed_mft_sample_meta_t ometa;

            CHECK(apple_mft_init(&m4_mft, rh->soc, AMED_MFT_ROLE_DECODER, &m4_ops, false) == AMED_MFT_OK);
            CHECK(apple_mft_get_input_available_type(&m4_mft, 3u, &mt) == AMED_MFT_OK &&
                  mt.codec == APPLE_MEDIA_CODEC_AV1);

            av1_in.codec = APPLE_MEDIA_CODEC_AV1; av1_in.width = 1280u; av1_in.height = 720u;
            av1_in.fps_num = 60u; av1_in.fps_den = 1u;
            CHECK(apple_mft_set_input_type(&m4_mft, &av1_in) == AMED_MFT_OK);
            CHECK(apple_mft_get_output_available_type(&m4_mft, 0u, &av1_out) == AMED_MFT_OK);
            CHECK(apple_mft_set_output_type(&m4_mft, &av1_out) == AMED_MFT_OK);

            /* Feed 2560x1440 10-bit AV1 OBU -> triggers AMED_MFT_STREAM_CHANGE automatically! */
            CHECK(apple_mft_process_input(&m4_mft, av1_stream, (uint32_t)av1_len, &meta) == AMED_MFT_OK);
            CHECK(m4_mft.pending_stream_change && m4_mft.cached_av1_seq_hdr.valid);
            CHECK(m4_mft.input_type.width == 2560u && m4_mft.input_type.height == 1440u && m4_mft.input_type.is_10bit);
            CHECK(apple_mft_process_output(&m4_mft, out_pix, sizeof(out_pix), &ometa) == AMED_MFT_STREAM_CHANGE);

            /* Renegotiate P010 2560x1440 -> decode end-to-end with WRITE_BUFFER + READ_BUFFER */
            CHECK(apple_mft_get_output_available_type(&m4_mft, 0u, &av1_out) == AMED_MFT_OK);
            CHECK(av1_out.pixfmt == APPLE_MEDIA_PIXFMT_P010 && av1_out.default_stride == 5120u);
            CHECK(apple_mft_set_output_type(&m4_mft, &av1_out) == AMED_MFT_OK);
            memset(out_pix, 0, sizeof(out_pix));
            CHECK(apple_mft_process_output(&m4_mft, out_pix, sizeof(out_pix), &ometa) == AMED_MFT_OK);
            CHECK(ometa.payload_len == 128u && !ometa.used_sw_fallback && m4_mft.hw_frames_processed == 1ULL);
            CHECK(out_pix[0] == (uint8_t)(av1_stream[0] ^ (0x40u + APPLE_MEDIA_CODEC_AV1)));
            amed_hw_client_close_session(&cli);
        }

        /* ---- 10C. Bounds, Overflow & Security Negative Tests for WRITE_BUFFER / READ_BUFFER ---- */
        {
            apple_media_create_session_t cs1, cs2;
            apple_media_alloc_buffer_t ab1;
            uint8_t pkt[sizeof(apple_media_buffer_xfer_t) + 64u];
            apple_media_buffer_xfer_t *x = (apple_media_buffer_xfer_t *)(void *)pkt;
            uint32_t ret = 0u;

            amed_mft_media_type_t ti = { 0 }, to = { 0 };
            ti.codec = APPLE_MEDIA_CODEC_H264; ti.width = 1920u; ti.height = 1080u; ti.fps_num = 30u; ti.fps_den = 1u;
            to.pixfmt = APPLE_MEDIA_PIXFMT_NV12; to.width = 1920u; to.height = 1080u;
            amed_ioctl_build_create_session(&cs1, AMED_MFT_ROLE_DECODER, &ti, &to);
            amed_ioctl_build_create_session(&cs2, AMED_MFT_ROLE_DECODER, &ti, &to);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_CREATE_SESSION, &cs1, sizeof(cs1), &ret) && cs1.hdr.status == 0);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_CREATE_SESSION, &cs2, sizeof(cs2), &ret) && cs2.hdr.status == 0);

            amed_ioctl_build_alloc_buffer(&ab1, cs1.session_handle, APPLE_MEDIA_BUF_BITSTREAM, 16384u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_ALLOC_BUFFER, &ab1, sizeof(ab1), &ret) && ab1.hdr.status == 0);

            /* 1. Invalid buf_handle = 0 & >= APPLE_MEDIA_MAX_BUFFERS */
            amed_ioctl_build_write_buffer(x, cs1.session_handle, 0u, 0ULL, 16u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WRITE_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE);

            amed_ioctl_build_write_buffer(x, cs1.session_handle, APPLE_MEDIA_MAX_BUFFERS, 0ULL, 16u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WRITE_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE);

            /* 2. Cross-session handle isolation */
            amed_ioctl_build_write_buffer(x, cs2.session_handle, ab1.buf_handle, 0ULL, 16u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WRITE_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE);

            amed_ioctl_build_read_buffer(x, cs2.session_handle, ab1.buf_handle, 0ULL, 16u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_READ_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE);

            /* 3. Zero length & length > APPLE_MEDIA_MAX_XFER_BYTES */
            amed_ioctl_build_write_buffer(x, cs1.session_handle, ab1.buf_handle, 0ULL, 0u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WRITE_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE);

            amed_ioctl_build_read_buffer(x, cs1.session_handle, ab1.buf_handle, 0ULL, APPLE_MEDIA_MAX_XFER_BYTES + 1u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_READ_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE);

            /* 4. Out-of-bounds offset and 64-bit integer wraparound (offset + len overflows u64!) */
            amed_ioctl_build_write_buffer(x, cs1.session_handle, ab1.buf_handle, ab1.actual_size, 1u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WRITE_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE);

            amed_ioctl_build_write_buffer(x, cs1.session_handle, ab1.buf_handle, ab1.actual_size - 8ULL, 16u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WRITE_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE);

            amed_ioctl_build_write_buffer(x, cs1.session_handle, ab1.buf_handle, UINT64_MAX - 7ULL, 16u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WRITE_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE);

            amed_ioctl_build_read_buffer(x, cs1.session_handle, ab1.buf_handle, UINT64_MAX - 3ULL, 16u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_READ_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE);

            /* Client-side overflow guard */
            cli.session_handle = cs1.session_handle;
            CHECK(amed_hw_client_write_buffer(&cli, ab1.buf_handle, UINT64_MAX - 4ULL, pkt, 16u) == APPLE_MEDIA_ERR_OUT_OF_RANGE);
            CHECK(amed_hw_client_read_buffer(&cli, ab1.buf_handle, UINT64_MAX - 4ULL, pkt, 16u) == APPLE_MEDIA_ERR_OUT_OF_RANGE);

            /* 5. Truncated IOCTL buffer on WRITE_BUFFER (OUT_OF_RANGE) and READ_BUFFER (BUFFER_TOO_SMALL) */
            amed_ioctl_build_write_buffer(x, cs1.session_handle, ab1.buf_handle, 0ULL, 64u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_WRITE_BUFFER, pkt, (uint32_t)sizeof(*x) + 32u, &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_OUT_OF_RANGE);

            amed_ioctl_build_read_buffer(x, cs1.session_handle, ab1.buf_handle, 0ULL, 64u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_READ_BUFFER, pkt, (uint32_t)sizeof(*x) + 32u, &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_BUFFER_TOO_SMALL);

            /* 6. Stale buffer handle rejected after FREE_BUFFER */
            apple_media_free_buffer_t fb;
            amed_ioctl_build_free_buffer(&fb, cs1.session_handle, ab1.buf_handle);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_FREE_BUFFER, &fb, sizeof(fb), &ret) && fb.hdr.status == 0);
            amed_ioctl_build_read_buffer(x, cs1.session_handle, ab1.buf_handle, 0ULL, 16u);
            CHECK(real_kmdf_ioctl(rh, IOCTL_APPLE_MEDIA_READ_BUFFER, pkt, sizeof(pkt), &ret));
            CHECK(x->hdr.status == (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE);
            cli.session_handle = 0u;
        }
    }

    /* 4. Verify M2 (T8112) gracefully rejects AV1 CREATE_SESSION / SUBMIT_DECODE */
    {
        real_kmdf_harness_t *rh_m2 = (real_kmdf_harness_t *)calloc(1u, sizeof(*rh_m2));
        CHECK(rh_m2 != NULL);
        real_kmdf_init_and_boot(rh_m2, APPLE_MEDIA_SOC_T8112);
        apple_media_create_session_t cs;
        amed_mft_media_type_t ti = { 0 }, to = { 0 };
        uint32_t ret = 0u;
        ti.codec = APPLE_MEDIA_CODEC_AV1; ti.width = 1920u; ti.height = 1080u; ti.fps_num = 30u; ti.fps_den = 1u;
        to.pixfmt = APPLE_MEDIA_PIXFMT_NV12; to.width = 1920u; to.height = 1080u;
        amed_ioctl_build_create_session(&cs, AMED_MFT_ROLE_DECODER, &ti, &to);
        CHECK(real_kmdf_ioctl(rh_m2, IOCTL_APPLE_MEDIA_CREATE_SESSION, &cs, sizeof(cs), &ret));
        CHECK(cs.hdr.status == (int32_t)APPLE_MEDIA_ERR_UNSUPPORTED);
        real_kmdf_cleanup(rh_m2);
        free(rh_m2);
    }

    real_kmdf_cleanup(rh);
    free(rh);
}

/* ==========================================================================
 * Test 11: Level-Triggered GIC SPI Storm Prevention (DIRQL Ack+Mask -> DPC)
 * ========================================================================== */

static void test_level_triggered_irq_ack_and_mask_storm_guard(void)
{
    real_kmdf_harness_t *rh = (real_kmdf_harness_t *)calloc(1u, sizeof(*rh));
    uint64_t fence = 0ULL;
    uint32_t completed = 0u;
    bool sig = false;
    bool jdone = false;
    bool pdone = false;
    uint32_t out_bytes = 0u;

    CHECK(rh != NULL);
    real_kmdf_init_and_boot(rh, APPLE_MEDIA_SOC_T6041);

    /* Spurious (0) and dead-bus (0xFFFFFFFF) IRQs must NOT be claimed */
    CHECK(!apple_avd_ack_and_mask_irq(&rh->avd));
    CHECK(!apple_ave_ack_irq(&rh->ave));
    CHECK(!apple_ajp_ack_and_mask_irq(&rh->ajp, 0u));
    CHECK(!apple_apr_ack_and_mask_irq(&rh->apr));

    rh->hw.dead_mmio_sentinel = true;
    CHECK(!apple_avd_ack_and_mask_irq(&rh->avd));
    CHECK(!apple_ave_ack_irq(&rh->ave));
    CHECK(!apple_ajp_ack_and_mask_irq(&rh->ajp, 0u));
    CHECK(!apple_apr_ack_and_mask_irq(&rh->apr));
    rh->hw.dead_mmio_sentinel = false;

    /* 1. AVD (SPI 719): ISR masks & clears MBOX/FLAG/PIODMA/CTRL before DPC runs */
    {
        avd_decode_job_io_t io;
        avd_h264_sps_t sps;
        avd_h264_pps_t pps;
        avd_h264_slice_hdr_t sl;
        avd_cm3_inst_stream_t inst;
        memset(&io, 0, sizeof(io));
        memset(&sps, 0, sizeof(sps));
        memset(&pps, 0, sizeof(pps));
        memset(&sl, 0, sizeof(sl));
        sps.valid = true; sps.width = 1920u; sps.height = 1080u;
        sps.mb_width = 120u; sps.mb_height = 68u;
        pps.valid = true; sl.valid = true;
        io.bitstream_iova = 0x10000ULL; io.bitstream_len = 256u;
        io.output_stride = 1920u; io.output_y_iova = 0x20000ULL; io.output_uv_iova = 0x420000ULL;
        CHECK(apple_avd_build_cm3_h264_inst(&sps, &pps, &sl, &io, &inst) == APPLE_MEDIA_OK);
        CHECK(apple_avd_submit(&rh->avd, 1u, &inst, 100ULL, &fence) == APPLE_MEDIA_OK);

        CHECK(rh->hw.avd_mbox_irq_mask == AVD_MBOX_IRQ_ALL);
        CHECK(rh->hw.avd_piodma_irq_mask == (AVD_PIODMA_IRQ_DONE | AVD_PIODMA_IRQ_ERR));

        rh->hw.avd_mbox_irq_stat   = AVD_MBOX_IRQ_MBOX0;
        rh->hw.avd_mbox_flag_stat  = AVD_MBOX_FLAG_DECODE_DONE;
        rh->hw.avd_piodma_irq_stat = AVD_PIODMA_IRQ_DONE;
        rh->hw.avd_ctrl_irq_stat   = 1u;
        rh->hw.avd_mbox_rx_msg0    = (uint32_t)fence;
        rh->hw.avd_mbox_rx_msg1    = 0u;

        /* First ISR claims, masks BOTH MBOX and PIODMA, clears ALL status regs, latches pending bits */
        CHECK(apple_avd_ack_and_mask_irq(&rh->avd));
        CHECK(rh->hw.avd_mbox_irq_mask == 0u && rh->hw.avd_piodma_irq_mask == 0u);
        CHECK(rh->hw.avd_mbox_irq_stat == 0u && rh->hw.avd_mbox_flag_stat == 0u);
        CHECK(rh->hw.avd_piodma_irq_stat == 0u && rh->hw.avd_ctrl_irq_stat == 0u);
        CHECK(rh->avd.irqs_serviced == 0ULL && rh->avd.frames_completed == 0ULL);

        /* Second ISR poll before DPC MUST return FALSE -> impossible to storm level SPI */
        CHECK(!apple_avd_ack_and_mask_irq(&rh->avd));

        /* DPC drains latched state, retires frame, and re-unmasks AVD interrupts */
        completed = 0u;
        CHECK(apple_avd_handle_irq(&rh->avd, &completed) == APPLE_MEDIA_OK && completed == 1u);
        CHECK(rh->avd.irqs_serviced == 1ULL && rh->avd.frames_completed == 1ULL);
        CHECK(apple_avd_check_fence(&rh->avd, fence, &sig) == APPLE_MEDIA_OK && sig);
        CHECK(rh->hw.avd_mbox_irq_mask == AVD_MBOX_IRQ_ALL);
        CHECK(rh->hw.avd_piodma_irq_mask == (AVD_PIODMA_IRQ_DONE | AVD_PIODMA_IRQ_ERR));
    }

    /* 2. AVE (SPI 720): ISR clears IRQ_CLEAR AND drains I2A RX FIFO into pending queue */
    {
        ave_surface_desc_t surf;
        ave_rc_params_t rc;
        ave_enc_cmd_packet_t cmd;
        memset(&surf, 0, sizeof(surf));
        memset(&rc, 0, sizeof(rc));
        surf.pixfmt = APPLE_MEDIA_PIXFMT_NV12; surf.width = 128u; surf.height = 128u;
        surf.stride = 128u; surf.y_offset = 0u; surf.uv_offset = 128u * 128u;
        surf.iova_base = 0x100000ULL; surf.buffer_size = 65536ULL;
        rc.codec = APPLE_MEDIA_CODEC_H264; rc.rc_mode = APPLE_MEDIA_RC_CQP;
        rc.width = 128u; rc.height = 128u; rc.fps_num = 30u; rc.fps_den = 1u;
        rc.qp_init = 24u; rc.qp_min = 12u; rc.qp_max = 46u; rc.gop_length = 30u;
        CHECK(apple_ave_pack_enc_cmd(rh->soc, &surf, &rc, 0x200000ULL, 16384u, &cmd) == APPLE_MEDIA_OK);
        CHECK(apple_ave_submit_encode(&rh->ave, 1u, &cmd, 200ULL, &fence) == APPLE_MEDIA_OK);

        mock_ave_push_rx(&rh->hw, AVE_RTKIT_EP_ENCODER, AVE_RTKIT_MSG_ENC_DONE, 4096u);
        CHECK(rh->hw.ave_irq_stat == 1u && rh->hw.ave_rx_count == 1u);
        CHECK(apple_ave_ack_irq(&rh->ave));
        CHECK(rh->hw.ave_irq_stat == 0u && rh->hw.ave_rx_count == 0u);
        CHECK(!apple_ave_ack_irq(&rh->ave));

        completed = 0u;
        CHECK(apple_ave_handle_irq(&rh->ave, &completed) == APPLE_MEDIA_OK && completed == 1u);
        CHECK(rh->ave.irqs_serviced == 1ULL && rh->ave.frames_completed == 1ULL);
        CHECK(apple_ave_check_fence(&rh->ave, fence, &sig, &out_bytes) == APPLE_MEDIA_OK &&
              sig && out_bytes == 4096u);
    }

    /* 3. AJP & APR (SPI 721): ISR masks & W1C-clears before DPC, then DPC finishes & unmasks */
    {
        ajp_jpeg_hdr_t jhdr;
        apr_prores_hdr_t phdr;
        uint32_t u = 0u;
        memset(&jhdr, 0, sizeof(jhdr));
        jhdr.valid = true; jhdr.width = 640u; jhdr.height = 480u; jhdr.subsampling = AJP_SUBSAMPLE_420;
        CHECK(apple_ajp_submit_decode(&rh->ajp, &jhdr, 0x10000ULL, 512u, 0x20000ULL, 0x70000ULL,
                                      640u, &u, &fence) == APPLE_MEDIA_OK);
        rh->hw.ajp_irq_stat[u] = AJP_IRQ_DONE;
        CHECK(apple_ajp_ack_and_mask_irq(&rh->ajp, u));
        CHECK(rh->hw.ajp_irq_stat[u] == 0u && rh->hw.ajp_irq_mask[u] == 0u);
        CHECK(!apple_ajp_ack_and_mask_irq(&rh->ajp, u));
        CHECK(apple_ajp_handle_irq(&rh->ajp, u, &jdone) == APPLE_MEDIA_OK && jdone);
        CHECK(rh->hw.ajp_irq_mask[u] == (AJP_IRQ_DONE | AJP_IRQ_ERR));

        memset(&phdr, 0, sizeof(phdr));
        phdr.valid = true; phdr.width = 1920u; phdr.height = 1080u; phdr.chroma_format = APR_CHROMA_422;
        CHECK(apple_apr_submit_decode(&rh->apr, &phdr, 0x10000ULL, 1024u, 0x20000ULL, 0ULL,
                                      1920u, &fence) == APPLE_MEDIA_OK);
        rh->hw.apr_out_bytes = 2048u;
        rh->hw.apr_irq_stat  = APR_IRQ_DONE;
        CHECK(apple_apr_ack_and_mask_irq(&rh->apr));
        CHECK(rh->hw.apr_irq_stat == 0u && rh->hw.apr_irq_mask == 0u);
        CHECK(!apple_apr_ack_and_mask_irq(&rh->apr));
        CHECK(apple_apr_handle_irq(&rh->apr, &pdone) == APPLE_MEDIA_OK && pdone);
        CHECK(rh->hw.apr_irq_mask == (APR_IRQ_DONE | APR_IRQ_ERR));
        CHECK(rh->apr.last_out_bytes == 2048u);
    }

    real_kmdf_cleanup(rh);
    free(rh);
    printf("[PASS] test_level_triggered_irq_ack_and_mask_storm_guard "
           "(DIRQL ack+mask deasserts AVD/AVE/AJP/APR level SPIs pre-DPC + 0xFFFFFFFF guard)\n");
}

/* ==========================================================================
 * Test 12: M4 (T8132 Mac16,13) Bring-Up Fixes (EL2 PMGR, DART Probe, Split AVD)
 * ========================================================================== */

static void test_m4_t8132_bringup_fixes_and_fail_closed(void)
{
    const apple_media_soc_profile_t *m4 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8132);
    const apple_media_soc_profile_t *m1 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8103);
    const size_t pt_entries = 6u * AMED_DART_ENTRIES_PER_TABLE; /* 96 KiB (matches KMDF) */
    uint64_t *avd_pt  = (uint64_t *)calloc(pt_entries, sizeof(uint64_t));
    uint64_t *ave_pt  = (uint64_t *)calloc(pt_entries, sizeof(uint64_t));
    uint64_t *ajp0_pt = (uint64_t *)calloc(pt_entries, sizeof(uint64_t));
    uint64_t *ajp1_pt = (uint64_t *)calloc(pt_entries, sizeof(uint64_t));
    uint64_t *apr_pt  = (uint64_t *)calloc(pt_entries, sizeof(uint64_t));
    mock_hw_t hw;
    apple_media_mmio_ops_t ops;

    CHECK(m4 != NULL && m1 != NULL && avd_pt && ave_pt && ajp0_pt && ajp1_pt && apr_pt);
    memset(&hw, 0, sizeof(hw));
    ops = mock_make_ops(&hw);
    ops.is_bank_mapped = mock_is_bank_mapped;

    /* 1. Verify live Mac16,13 ADT dart-jpeg0/1 sid_count == 1 & split AVD BAR containment */
    CHECK(m4->ajp.units[0].dart.sid_count == 1u);
    CHECK(m4->ajp.units[1].dart.sid_count == 1u);
    {
        /* Exact ACPI MED0 T8132 split BARs around DART-AVD (0x3A1020000+0x20000) */
        const uint64_t bar2_start = 0x03A1040000ULL;
        const uint64_t bar2_end   = bar2_start + 0x003C4000ULL;
        CHECK(m4->avd.aperture_base + m4->avd.piodma_off >= bar2_start &&
              m4->avd.aperture_base + m4->avd.piodma_off + m4->avd.piodma_size <= bar2_end);
        CHECK(m4->avd.aperture_base + m4->avd.code_off >= bar2_start &&
              m4->avd.aperture_base + m4->avd.code_off + m4->avd.code_size <= bar2_end);
        CHECK(m4->avd.aperture_base + m4->avd.sram_off >= bar2_start &&
              m4->avd.aperture_base + m4->avd.sram_off + m4->avd.sram_size <= bar2_end);
        CHECK(m4->avd.aperture_base + m4->avd.mbox_off >= bar2_start &&
              m4->avd.aperture_base + m4->avd.mbox_off + m4->avd.mbox_size <= bar2_end);
        CHECK(m4->avd.aperture_base + m4->avd.ctrl_off >= bar2_start &&
              m4->avd.aperture_base + m4->avd.ctrl_off + m4->avd.ctrl_size <= bar2_end);
    }

    /* 2. EL2-managed PMGR: unmapped PMGR/PMGR_VENC banks succeed immediately without timeout */
    hw.bank_unmapped[APPLE_MEDIA_BANK_PMGR]      = true;
    hw.bank_unmapped[APPLE_MEDIA_BANK_PMGR_VENC] = true;
    CHECK(apple_media_pmgr_power_chain(&ops, m4->avd.pmgr, m4->avd.pmgr_count, true) == APPLE_MEDIA_OK);
    CHECK(apple_media_pmgr_power_chain(&ops, m4->ave.pmgr, m4->ave.pmgr_count, true) == APPLE_MEDIA_OK);
    CHECK(apple_media_pmgr_power_chain(&ops, m4->ajp.pmgr, m4->ajp.pmgr_count, true) == APPLE_MEDIA_OK);
    CHECK(apple_media_pmgr_reset_domain(&ops, &m4->avd.pmgr[0]) == APPLE_MEDIA_OK);
    CHECK(hw.pmgr_order_count == 0u);

    /* Mapped dead PMGR (0xFFFFFFFF) fails fast with APPLE_MEDIA_ERR_NO_HW */
    hw.bank_unmapped[APPLE_MEDIA_BANK_PMGR] = false;
    hw.dead_mmio_sentinel = true;
    CHECK(apple_media_pmgr_set_domain(&ops, &m4->avd.pmgr[0], true) == APPLE_MEDIA_ERR_NO_HW);
    CHECK(apple_media_pmgr_reset_domain(&ops, &m4->avd.pmgr[0]) == APPLE_MEDIA_ERR_NO_HW);
    hw.dead_mmio_sentinel = false;
    hw.bank_unmapped[APPLE_MEDIA_BANK_PMGR] = true;

    /* 3. apple_media_dart_probe_hw fail-closed validation on M4 T8132 3-level DARTs */
    {
        apple_media_dart_t d4;
        const uint64_t root_pa = 0x0000010000040000ULL; /* Live M4 1 TiB DRAM PA (< 42-bit) */
        CHECK(apple_media_dart_init(&d4, &m4->avd.dart, &ops, APPLE_MEDIA_BANK_DART_AVD,
                                    avd_pt, pt_entries, root_pa) == APPLE_MEDIA_OK);

        /* Unpowered (all-zero) DART rejected */
        CHECK(apple_media_dart_probe_hw(&d4) == APPLE_MEDIA_ERR_NO_HW);

        /* Populate real M4 T8132 DART-T8110 signature (LOG2_PGSZ=14, PA=42, VA=42, MAJ=2, 16 SIDs) */
        hw.dart_params1[0] = 0x9ED83020u;
        hw.dart_params2[0] = 0x30110002u;
        hw.dart_params3[0] = (42u << 24u) | (42u << 16u) | (2u << 8u) | 0u;
        hw.dart_params4[0] = 0x00100010u;
        hw.dart_protect[0] = 0u;

        /* Unmapped bank rejected */
        hw.bank_unmapped[APPLE_MEDIA_BANK_DART_AVD] = true;
        CHECK(apple_media_dart_probe_hw(&d4) == APPLE_MEDIA_ERR_NO_HW);
        hw.bank_unmapped[APPLE_MEDIA_BANK_DART_AVD] = false;

        /* Dead 0xFFFFFFFF bus rejected */
        hw.dead_mmio_sentinel = true;
        CHECK(apple_media_dart_probe_hw(&d4) == APPLE_MEDIA_ERR_NO_HW);
        hw.dead_mmio_sentinel = false;

        /* Locked PROTECT_TTBR_TCR rejected with ERR_STATE */
        hw.dart_protect[0] = AMED_DART_T8110_PROTECT_TTBR;
        CHECK(apple_media_dart_probe_hw(&d4) == APPLE_MEDIA_ERR_STATE);
        hw.dart_protect[0] = 0u;

        /* 36-bit VA_WIDTH cannot reach 1 TiB 3-level vm_base -> ERR_OUT_OF_RANGE */
        hw.dart_params3[0] = (42u << 24u) | (36u << 16u) | (2u << 8u) | 0u;
        CHECK(apple_media_dart_probe_hw(&d4) == APPLE_MEDIA_ERR_OUT_OF_RANGE);

        /* 36-bit PA_WIDTH cannot hold 1 TiB DRAM root table PA -> ERR_OUT_OF_RANGE */
        hw.dart_params3[0] = (36u << 24u) | (42u << 16u) | (2u << 8u) | 0u;
        CHECK(apple_media_dart_probe_hw(&d4) == APPLE_MEDIA_ERR_OUT_OF_RANGE);

        /* Valid M4 T8132 signature passes & clamps pa_bits to hardware 42 */
        hw.dart_params3[0] = (42u << 24u) | (42u << 16u) | (2u << 8u) | 0u;
        CHECK(apple_media_dart_probe_hw(&d4) == APPLE_MEDIA_OK);
        CHECK(d4.pa_bits == 42u && d4.sid_count == 16u && d4.four_level);

        /* T8020 CONFIG_LOCK fail-closed check */
        apple_media_dart_t d1;
        uint64_t m1_pt[64];
        hw.dart_params1[0] = (14u << 24u);
        hw.dart_params2[0] = 0x30110001u;
        hw.dart_t8020_config[0] = AMED_DART_T8020_CONFIG_LOCK;
        CHECK(apple_media_dart_init(&d1, &m1->avd.dart, &ops, APPLE_MEDIA_BANK_DART_AVD,
                                    m1_pt, 64u, 0x0000000800100000ULL) == APPLE_MEDIA_OK);
        CHECK(apple_media_dart_probe_hw(&d1) == APPLE_MEDIA_ERR_STATE);
        hw.dart_t8020_config[0] = 0u;
        CHECK(apple_media_dart_probe_hw(&d1) == APPLE_MEDIA_OK);
    }

    /* 4. Full M4 T8132 bring-up with EL2-managed PMGR + live DART signatures */
    for (uint32_t d = 0u; d < 5u; ++d) {
        hw.dart_params1[d] = 0x9ED83020u;
        hw.dart_params2[d] = 0x30110002u;
        hw.dart_params3[d] = (42u << 24u) | (42u << 16u) | (2u << 8u) | 0u;
        hw.dart_params4[d] = (d == 2u || d == 3u) ? 0x00010001u : 0x00100010u; /* jpeg0/1: 1 SID */
        hw.dart_protect[d] = 0u;
    }

    {
        apple_avd_engine_t avd;
        apple_ave_engine_t ave;
        apple_ajp_engine_t ajp;
        apple_apr_engine_t apr;
        uint32_t cm3_fw[16] = { 0x2000C000u, 0x00000101u, 0xBF30BF30u, 0xE7FEE7FEu };

        CHECK(apple_avd_init(&avd, m4, &ops, avd_pt, pt_entries, 0x0000010000040000ULL) == APPLE_MEDIA_OK);
        CHECK(apple_media_dart_probe_hw(&avd.dart) == APPLE_MEDIA_OK);
        CHECK(apple_avd_power_on(&avd) == APPLE_MEDIA_OK);
        CHECK(hw.dart_tcr[0][0] == (AMED_DART_T8110_TCR_XLAT_EN | AMED_DART_T8110_TCR_FOUR_LEVEL));
        CHECK(hw.dart_tcr[0][1] == (AMED_DART_T8110_TCR_XLAT_EN | AMED_DART_T8110_TCR_FOUR_LEVEL));
        CHECK(hw.dart_tcr[0][2] == (AMED_DART_T8110_TCR_XLAT_EN | AMED_DART_T8110_TCR_FOUR_LEVEL));
        CHECK(hw.dart_enable_streams[0] == 0x7u);
        CHECK(apple_avd_load_cm3_firmware(&avd, cm3_fw, 16u) == APPLE_MEDIA_OK);
        CHECK(avd.state == APPLE_AVD_STATE_READY);

        /* AVE2 fails closed cleanly when preloaded DRAM FW segments are not provided */
        CHECK(apple_ave_init(&ave, m4, &ops, ave_pt, pt_entries, 0x0000010000080000ULL) == APPLE_MEDIA_OK);
        CHECK(apple_media_dart_probe_hw(&ave.dart) == APPLE_MEDIA_OK);
        CHECK(!ave.fw_verified);
        CHECK(apple_ave_power_on_and_boot(&ave) == APPLE_MEDIA_ERR_STATE);
        CHECK(ave.state == APPLE_AVE_STATE_OFF);

        /* AJP0/1 (dart-jpeg0/1 with sid_count == 1) probe & power on cleanly */
        CHECK(apple_ajp_init(&ajp, m4, &ops,
                             ajp0_pt, pt_entries, 0x00000100000C0000ULL,
                             ajp1_pt, pt_entries, 0x0000010000100000ULL) == APPLE_MEDIA_OK);
        CHECK(apple_media_dart_probe_hw(&ajp.units[0].dart) == APPLE_MEDIA_OK);
        CHECK(apple_media_dart_probe_hw(&ajp.units[1].dart) == APPLE_MEDIA_OK);
        CHECK(ajp.units[0].dart.sid_count == 1u && ajp.units[1].dart.sid_count == 1u);
        CHECK(apple_media_dart_enable_sid(&ajp.units[0].dart, 1u) == APPLE_MEDIA_ERR_OUT_OF_RANGE);
        CHECK(apple_ajp_power_on(&ajp) == APPLE_MEDIA_OK && ajp.powered);
        CHECK(hw.dart_tcr[2][0] == (AMED_DART_T8110_TCR_XLAT_EN | AMED_DART_T8110_TCR_FOUR_LEVEL));
        CHECK(hw.dart_tcr[3][0] == (AMED_DART_T8110_TCR_XLAT_EN | AMED_DART_T8110_TCR_FOUR_LEVEL));

        /* 5. Dead-bus 0xFFFFFFFF fast-fail across DART TLB, AVD, AVE, AJP, APR */
        CHECK(apple_apr_init(&apr, m4, &ops, apr_pt, pt_entries, 0x0000010000140000ULL) == APPLE_MEDIA_OK);
        hw.dead_mmio_sentinel = true;
        CHECK(apple_media_dart_flush_tlb(&avd.dart, 0u) == APPLE_MEDIA_ERR_NO_HW);
        CHECK(apple_avd_power_on(&avd) == APPLE_MEDIA_ERR_NO_HW);
        CHECK(apple_ajp_power_on(&ajp) == APPLE_MEDIA_ERR_NO_HW);
        CHECK(apple_apr_power_on(&apr) == APPLE_MEDIA_ERR_NO_HW);
        {
            avd_cm3_inst_stream_t inst;
            uint64_t fence = 0ULL;
            memset(&inst, 0, sizeof(inst));
            inst.codec      = APPLE_MEDIA_CODEC_H264;
            inst.word_count = 2u;
            inst.words[0]   = AVD_CM3_INST_MAGIC;
            inst.words[1]   = AVD_CM3_INST_COMMIT_SENTINEL;
            CHECK(apple_avd_submit(&avd, 1u, &inst, 100ULL, &fence) == APPLE_MEDIA_ERR_NO_HW);
        }
        {
            ave_fw_segment_t tseg = { 0x0000010000B88000ULL, 0x0000010000000000ULL, 0x00148000ULL };
            ave_fw_segment_t dseg = { 0x0000010001CD8000ULL, 0x0000010000148000ULL, 0x0012C000ULL };
            CHECK(apple_ave_set_preloaded_fw(&ave, &tseg, &dseg) == APPLE_MEDIA_OK);
            CHECK(apple_ave_power_on_and_boot(&ave) == APPLE_MEDIA_ERR_NO_HW);
        }
        hw.dead_mmio_sentinel = false;
    }

    free(avd_pt);
    free(ave_pt);
    free(ajp0_pt);
    free(ajp1_pt);
    free(apr_pt);
    printf("[PASS] test_m4_t8132_bringup_fixes_and_fail_closed "
           "(M4 split AVD BARs, EL2 PMGR, DART LOG2_PGSZ=14 probe, 1-SID JPEG, dead-bus guards)\n");
}

static apple_media_status_t always_fail_hw_cb(void *ctx, amed_mft_role_t role,
                                              const amed_mft_media_type_t *in_t,
                                              const amed_mft_media_type_t *out_t,
                                              const uint8_t *in_d, uint32_t in_l,
                                              uint8_t *out_d, uint32_t out_c,
                                              uint32_t *out_w, bool *out_cp)
{
    (void)ctx; (void)role; (void)in_t; (void)out_t;
    (void)in_d; (void)in_l; (void)out_d; (void)out_c;
    (void)out_w; (void)out_cp;
    return APPLE_MEDIA_ERR_BITSTREAM;
}

static void test_wave11_mft_poison_eviction_and_padded_stride(void)
{
    const apple_media_soc_profile_t *m4 = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8132);
    amed_mft_ctx_t dec;
    amed_mft_backend_ops_t ops;
    amed_mft_media_type_t in_t, out_t;
    amed_mft_sample_meta_t in_meta = { 0ULL, 333333ULL, 0u, true, false, false, false };
    amed_mft_sample_meta_t out_meta;
    uint8_t dummy[16] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x41u, 0x9Au };
    uint8_t out_buf[64];

    memset(&ops, 0, sizeof(ops));
    ops.hw_process = always_fail_hw_cb;
    CHECK(apple_mft_init(&dec, m4, AMED_MFT_ROLE_DECODER, &ops, false) == AMED_MFT_OK);

    memset(&in_t, 0, sizeof(in_t));
    in_t.codec = APPLE_MEDIA_CODEC_H264;
    in_t.width = 1280u;
    in_t.height = 720u;
    in_t.fps_num = 30u;
    in_t.fps_den = 1u;
    CHECK(apple_mft_set_input_type(&dec, &in_t) == AMED_MFT_OK);

    memset(&out_t, 0, sizeof(out_t));
    out_t.pixfmt = APPLE_MEDIA_PIXFMT_NV12;
    out_t.width = 1280u;
    out_t.height = 720u;
    out_t.default_stride = 1536u; /* Padded 64B-aligned caller stride */
    CHECK(apple_mft_set_output_type(&dec, &out_t) == AMED_MFT_OK);
    CHECK(dec.output_type.default_stride == 1536u);
    CHECK(dec.output_type.min_sample_size == (uint64_t)1536u * 720u * 3u / 2u);

    /* Failed HW frame must evict poisoned slot so queue never deadlocks */
    CHECK(apple_mft_process_input(&dec, dummy, sizeof(dummy), &in_meta) == AMED_MFT_OK);
    CHECK(dec.q_count == 1u);
    CHECK(apple_mft_process_output(&dec, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_HW_ERROR);
    CHECK(dec.q_count == 0u);
    CHECK(apple_mft_process_output(&dec, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_NEED_MORE_INPUT);
    printf("[PASS] test_wave11_mft_poison_eviction_and_padded_stride\n");
}

int main(void)
{
    printf("=== AppleMedia (AVD / AVE2 / AJP / APR / COM MFT) M3 End-to-End Test Suite ===\n");
    test_soc_profiles_and_ioctl_abi();
    test_dart_t8110_and_t8020();
    test_avd_engine_and_parsers();
    test_ave_and_ajp_engines();
    test_mft_core_state_machine();
    test_mft_com_guids_and_registration();
    test_mft_ioctl_marshalling_and_validation();
    test_mft_com_ioctl_end_to_end();
    test_av1_obu_parser_and_avd_v6();
    test_apr_end_to_end_codecs_and_bounds();
    test_level_triggered_irq_ack_and_mask_storm_guard();
    test_m4_t8132_bringup_fixes_and_fail_closed();
    test_wave11_mft_poison_eviction_and_padded_stride();

    if (g_tests_failed == 0u) {
        printf("[PASS] All %u checks passed (0 failures)\n", g_tests_run);
        return 0;
    }
    fprintf(stderr, "[FAIL] %u / %u checks failed\n", g_tests_failed, g_tests_run);
    return 1;
}
