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

    /* DART registers & fault injection */
    bool     dart_tlb_hang;
    uint32_t dart_tcr[4][32];
    uint32_t dart_ttbr[4][32];
    uint32_t dart_enable_streams[4];
    uint32_t dart_tlb_ops[4];

    /* AVD registers & FIFO capture */
    uint32_t avd_code_words_written;
    uint32_t avd_fifo_words_written;
    uint32_t avd_last_doorbell_fence_lo;
    uint32_t avd_mbox_irq_stat;
    uint32_t avd_mbox_flag_stat;
    uint32_t avd_mbox_rx_msg0;
    uint32_t avd_mbox_rx_msg1;
    uint32_t avd_piodma_irq_stat;
    uint32_t avd_ctrl_status;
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
    default:                         return 0u;
    }
}

static uint32_t mock_r32(void *ctx, uint32_t bank, uint32_t off)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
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
        bank == APPLE_MEDIA_BANK_DART_AJP0 || bank == APPLE_MEDIA_BANK_DART_AJP1) {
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
        return 0u;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_MBOX) {
        if (off == AVD_REG_MBOX_IRQ_STAT)  return hw->avd_mbox_irq_stat;
        if (off == AVD_REG_MBOX_FLAG_STAT) return hw->avd_mbox_flag_stat;
        if (off == AVD_REG_MBOX_RX_MSG0)   return hw->avd_mbox_rx_msg0;
        if (off == AVD_REG_MBOX_RX_MSG1)   return hw->avd_mbox_rx_msg1;
        return 0u;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_PIODMA) {
        if (off == AVD_REG_PIODMA_IRQ_STAT) return hw->avd_piodma_irq_stat;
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
        bank == APPLE_MEDIA_BANK_DART_AJP0 || bank == APPLE_MEDIA_BANK_DART_AJP1) {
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
        }
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_MBOX) {
        if (off == AVD_REG_MBOX_TX_MSG0)   hw->avd_last_doorbell_fence_lo = val;
        if (off == AVD_REG_MBOX_IRQ_CLEAR) hw->avd_mbox_irq_stat &= ~val;
        if (off == AVD_REG_MBOX_FLAG_CLEAR) hw->avd_mbox_flag_stat &= ~val;
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AVD_PIODMA && off == AVD_REG_PIODMA_IRQ_STAT) {
        hw->avd_piodma_irq_stat &= ~val;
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
        return;
    }
    if (bank == APPLE_MEDIA_BANK_AJP1) {
        if (off == AJP_REG_DOORBELL) hw->ajp_doorbells[1]++;
        if (off == AJP_REG_IRQ_STAT) hw->ajp_irq_stat[1] &= ~val;
        return;
    }
}

static void mock_udelay(void *ctx, uint32_t us)
{
    (void)ctx;
    (void)us;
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

    CHECK(m4_base->avd.avd_version == 6u && m4_base->hw_av1_decode);
    CHECK(m4_base->pmgr_base == 0x0380700000ULL && m4_base->ave.engine_count == 1u);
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

    /* Signature validation */
    CHECK(apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                              (2u << 24u), 0x1u,
                                              (42u << 0u) | (36u << 8u) | (2u << 16u), 16u));
    CHECK(!apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8110,
                                               (0u << 24u), 0x1u, 0x0002242Au, 16u)); /* 4K rejected */
    CHECK(apple_media_dart_validate_signature(APPLE_MEDIA_DART_T8020, (2u << 24u), 0x1u, 0u, 0u));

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

    amed_mft_sample_meta_t meta = { 100000ULL, 333333ULL, 0u, true, false, false };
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
    CHECK(dec_reg->d3d11_aware == false);
    CHECK(strcmp(dec_reg->friendly_name, AMED_MFT_DECODER_NAME) == 0);
    CHECK(strcmp(dec_reg->hardware_url, AMED_MFT_DECODER_HW_URL) == 0);
    CHECK(dec_reg->input_type_count == 5u);
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[0], &AMED_MF_SUBTYPE_H264));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[1], &AMED_MF_SUBTYPE_H264_ES));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[2], &AMED_MF_SUBTYPE_HEVC));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[3], &AMED_MF_SUBTYPE_HEVC_ES));
    CHECK(amed_guid_equal(&dec_reg->input_subtypes[4], &AMED_MF_SUBTYPE_VP90));
    CHECK(dec_reg->output_type_count == 2u);
    CHECK(amed_guid_equal(&dec_reg->output_subtypes[0], &AMED_MF_SUBTYPE_NV12));
    CHECK(amed_guid_equal(&dec_reg->output_subtypes[1], &AMED_MF_SUBTYPE_P010));

    CHECK(amed_guid_equal(&enc_reg->clsid, &AMED_CLSID_VIDEO_ENCODER_MFT));
    CHECK(amed_guid_equal(&enc_reg->category, &AMED_MFT_CATEGORY_VIDEO_ENCODER));
    CHECK(enc_reg->enum_flags == AMED_MFT_ENUM_FLAG_SYNCMFT);
    CHECK(enc_reg->is_async == false);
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
}

/* ==========================================================================
 * Test 8: End-to-End COM MFT Core <-> Mock `\\.\AppleMedia` KMDF IOCTL Driver
 * ========================================================================== */

typedef struct mock_kmdf_ioctl_dev {
    apple_media_soc_id_t soc_id;
    bool     hw_ready;
    bool     hang_fence;
    uint32_t polls_until_signal;
    uint32_t wait_polls_seen;
    uint32_t next_session;
    uint32_t next_buf;
    uint32_t active_sessions;
    uint32_t active_buffers;
    uint64_t next_fence;
    uint64_t avd_submitted;
    uint64_t avd_completed;
    uint64_t ave_submitted;
    uint64_t ave_completed;
    uint32_t last_decode_flags;
    uint32_t last_encode_flags;
    uint32_t last_encode_rc_mode;
    uint32_t mock_encoded_bytes;
    uint32_t mock_decoded_bytes;
} mock_kmdf_ioctl_dev_t;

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
    if (hdr->magic != APPLE_MEDIA_IOCTL_MAGIC || hdr->abi_version != APPLE_MEDIA_ABI_VERSION ||
        hdr->struct_size != buf_size || hdr->reserved != 0u) {
        hdr->status = (int32_t)APPLE_MEDIA_ERR_INVALID_ARG;
        *out_bytes  = buf_size;
        return true;
    }

    switch (code) {
    case IOCTL_APPLE_MEDIA_QUERY_CAPS: {
        apple_media_query_caps_t *r = (apple_media_query_caps_t *)buf;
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
        r->hw_ready_mask     = d->hw_ready ? 0x7u : 0u;
        r->hdr.status        = (int32_t)APPLE_MEDIA_OK;
        *out_bytes           = sizeof(*r);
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
            r->session_handle        = ++d->next_session;
            r->recommended_stride    = stride;
            r->recommended_surf_size = surf_sz;
            d->active_sessions++;
        }
        r->hdr.status = (int32_t)st;
        *out_bytes    = sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_DESTROY_SESSION: {
        apple_media_destroy_session_t *r = (apple_media_destroy_session_t *)buf;
        if (r->session_handle == 0u || d->active_sessions == 0u) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else {
            d->active_sessions--;
            r->hdr.status = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_ALLOC_BUFFER: {
        apple_media_alloc_buffer_t *r = (apple_media_alloc_buffer_t *)buf;
        uint64_t aligned = (r->size_bytes + AMED_DART_PAGE_MASK) & ~AMED_DART_PAGE_MASK;
        r->buf_handle  = ++d->next_buf;
        r->dart_sid    = 0u;
        r->actual_size = aligned;
        r->device_iova = 0x00100000ULL + ((uint64_t)r->buf_handle << 20u);
        d->active_buffers++;
        r->hdr.status  = (int32_t)APPLE_MEDIA_OK;
        *out_bytes     = sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_FREE_BUFFER: {
        apple_media_free_buffer_t *r = (apple_media_free_buffer_t *)buf;
        if (r->buf_handle == 0u || d->active_buffers == 0u) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_INVALID_HANDLE;
        } else {
            d->active_buffers--;
            r->hdr.status = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_SUBMIT_DECODE: {
        apple_media_submit_decode_t *r = (apple_media_submit_decode_t *)buf;
        if (!d->hw_ready) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_NO_HW;
        } else {
            d->last_decode_flags = r->decode_flags;
            d->wait_polls_seen   = 0u;
            r->out_fence_value   = ++d->next_fence;
            d->avd_submitted++;
            r->hdr.status        = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = sizeof(*r);
        return true;
    }
    case IOCTL_APPLE_MEDIA_SUBMIT_ENCODE: {
        apple_media_submit_encode_t *r = (apple_media_submit_encode_t *)buf;
        if (!d->hw_ready) {
            r->hdr.status = (int32_t)APPLE_MEDIA_ERR_NO_HW;
        } else {
            d->last_encode_flags   = r->encode_flags;
            d->last_encode_rc_mode = r->rc_mode;
            d->wait_polls_seen     = 0u;
            r->out_fence_value     = ++d->next_fence;
            r->out_encoded_bytes   = d->mock_encoded_bytes;
            r->out_picture_type    = ((r->encode_flags & APPLE_MEDIA_ENC_FLAG_FORCE_IDR) != 0u) ? 1u : 2u;
            d->ave_submitted++;
            r->hdr.status          = (int32_t)APPLE_MEDIA_OK;
        }
        *out_bytes = sizeof(*r);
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
        *out_bytes    = sizeof(*r);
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
        *out_bytes              = sizeof(*r);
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

    amed_mft_sample_meta_t in_meta = { 200000ULL, 166667ULL, 0u, true, false, false };
    amed_mft_sample_meta_t out_meta;
    CHECK(apple_mft_process_input(&dec_mft, avcc_pkt, (uint32_t)(4u + slen), &in_meta) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&dec_mft, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_STREAM_CHANGE);

    CHECK(apple_mft_get_output_available_type(&dec_mft, 0u, &out_t) == AMED_MFT_OK);
    CHECK(out_t.width == 1920u && out_t.height == 1080u);
    CHECK(apple_mft_set_output_type(&dec_mft, &out_t) == AMED_MFT_OK);

    dec_hw.active_pts_100ns   = in_meta.pts_100ns;
    dec_hw.active_clean_point = true;
    CHECK(apple_mft_process_output(&dec_mft, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_OK);
    CHECK(out_meta.payload_len == 64u && out_meta.clean_point && !out_meta.used_sw_fallback);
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
    enc_hw.active_clean_point = true;
    CHECK(apple_mft_process_input(&enc_mft, raw_yuv, sizeof(raw_yuv), &in_meta) == AMED_MFT_OK);
    CHECK(apple_mft_process_output(&enc_mft, out_buf, sizeof(out_buf), &out_meta) == AMED_MFT_OK);
    CHECK(out_meta.payload_len == 48u && out_meta.clean_point);
    CHECK((kdev.last_encode_flags & APPLE_MEDIA_ENC_FLAG_FORCE_IDR) != 0u);
    CHECK((kdev.last_encode_flags & APPLE_MEDIA_ENC_FLAG_LOW_LATENCY) != 0u);
    CHECK(kdev.last_encode_rc_mode == (uint32_t)APPLE_MEDIA_RC_VBR);
    CHECK(kdev.ave_submitted == 1ULL && kdev.ave_completed == 1ULL);
    amed_hw_client_close_session(&enc_hw);
    CHECK(kdev.active_sessions == 0u && kdev.active_buffers == 0u);

    /* 3. Dynamic M4 Max (T6041) capability probe enables native HW AV1 decode */
    kdev.soc_id = APPLE_MEDIA_SOC_T6041;
    amed_hw_client_t m4_hw;
    amed_hw_client_init(&m4_hw, mock_kmdf_ioctl, &kdev);
    CHECK(amed_hw_client_query_caps(&m4_hw) == APPLE_MEDIA_OK);
    CHECK(m4_hw.soc != NULL && m4_hw.soc->soc_id == APPLE_MEDIA_SOC_T6041 && m4_hw.soc->hw_av1_decode);

    /* 4. Disconnected transport (before Wave 32 ACPI/EL2 lands) fails gracefully with NO_HW */
    amed_hw_client_t offline_hw;
    amed_hw_client_init(&offline_hw, NULL, NULL);
    CHECK(!offline_hw.connected);
    CHECK(amed_hw_client_query_caps(&offline_hw) == APPLE_MEDIA_ERR_NO_HW);
    CHECK(amed_hw_client_ensure_session(&offline_hw, AMED_MFT_ROLE_DECODER, &in_t, &out_t) == APPLE_MEDIA_ERR_NO_HW);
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
    /* M4 / M4 Pro / M4 Max (avd_version == 6) succeed */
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

int main(void)
{
    printf("=== AppleMedia (AVD / AVE2 / AJP / COM MFT) Phase-2 Test Suite ===\n");
    test_soc_profiles_and_ioctl_abi();
    test_dart_t8110_and_t8020();
    test_avd_engine_and_parsers();
    test_ave_and_ajp_engines();
    test_mft_core_state_machine();
    test_mft_com_guids_and_registration();
    test_mft_ioctl_marshalling_and_validation();
    test_mft_com_ioctl_end_to_end();
    test_av1_obu_parser_and_avd_v6();

    if (g_tests_failed == 0u) {
        printf("[PASS] All %u checks passed (0 failures)\n", g_tests_run);
        return 0;
    }
    fprintf(stderr, "[FAIL] %u / %u checks failed\n", g_tests_failed, g_tests_run);
    return 1;
}
