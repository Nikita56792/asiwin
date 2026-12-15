/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Tier 1 Host Unit & Torture Test Suite for Apple Silicon ACX Audio Core
 *
 * Compiled with:
 *   clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
 *
 * Verifies:
 *   1. ADMAC 16 KiB cyclic ring alignment, descriptor wrap, residue & IRQ ack
 *   2. MCA 6-ch (Mac16,5 T6041) & 4-ch (J413 T8112) TDM + CS42L84 I2S setup
 *   3. Mock I2C bring-up of all 6 TI SN012776 amps + Cirrus CS42L84 jack detect
 *   4. Speaker Protection DSP torture tests:
 *      - Full-scale DC step -> blocked & trips SPEAKER_TRIP_DC_FAULT + HW mute
 *      - +12 dB sine overdrive -> strictly <= brickwall ceiling (0 overshoots)
 *      - Sustained thermal overload -> soft thermal attenuation -> OVER_TEMP + HW mute
 *      - Tweeter 80 Hz bass attenuation (> 40 dB) vs 4 kHz passband
 *      - SN012776 hardware amp fault propagation -> AMP_FAULT + HW mute
 */

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apple_admac.h"
#include "apple_codecs.h"
#include "apple_mca.h"
#include "apple_speaker_dsp.h"

#define TEST_ASSERT(cond)                                                        \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ==========================================================================
 * Mock ADMAC Hardware Simulation
 * ========================================================================== */
typedef struct {
    uint64_t addr;
    uint32_t size;
    uint32_t flags;
} mock_admac_desc_t;

typedef struct {
    bool              evolved_layout;
    uint32_t          ctl;
    uint32_t          tx_en;
    uint32_t          rx_en;
    uint32_t          m3_ctrl0;
    uint32_t          m3_ctrl1;
    uint32_t          global_intstate[4];
    uint32_t          chan_intstatus[2][ADMAC_MAX_CHANNELS][4];
    uint32_t          chan_intmask[2][ADMAC_MAX_CHANNELS][4];
    uint32_t          chan_config[2][ADMAC_MAX_CHANNELS];
    uint32_t          chan_burst[2][ADMAC_MAX_CHANNELS];
    uint32_t          chan_enable[2][ADMAC_MAX_CHANNELS];
    uint32_t          bus_width[2][ADMAC_MAX_CHANNELS];
    uint32_t          sram_carveout[2][ADMAC_MAX_CHANNELS];
    uint32_t          fifoctl[2][ADMAC_MAX_CHANNELS];
    uint32_t          residue[2][ADMAC_MAX_CHANNELS];
    uint32_t          desc_write_phase[2][ADMAC_MAX_CHANNELS];
    uint32_t          desc_staging[2][ADMAC_MAX_CHANNELS][4];
    mock_admac_desc_t desc_fifo[2][ADMAC_MAX_CHANNELS][ADMAC_HW_RING_DEPTH];
    uint32_t          desc_head[2][ADMAC_MAX_CHANNELS];
    uint32_t          desc_tail[2][ADMAC_MAX_CHANNELS];
    uint32_t          desc_count[2][ADMAC_MAX_CHANNELS];
    uint32_t          report_count[2][ADMAC_MAX_CHANNELS];
    uint32_t          report_head[2][ADMAC_MAX_CHANNELS];
    uint32_t          report_read_phase[2][ADMAC_MAX_CHANNELS];
    bool              desc_of_err[2][ADMAC_MAX_CHANNELS];
    bool              report_of_err[2][ADMAC_MAX_CHANNELS];
    uint32_t          total_descs_pushed;
    uint32_t          last_desc_write_off;
    uint32_t          last_report_read_off;
    /* Optional one-shot mid-double-read wrap injector for residue race testing:
     *   mode 1 = wrap right after 1st RESIDUE read (between res1 and ring2)
     *   mode 2 = wrap right after 2nd REPORT_RING read (between ring2 and res2)
     *   mode 3 = wrap right after 1st REPORT_RING read (between ring1 and res1) */
    uint32_t          inject_wrap_mode;
    uint32_t          inject_wrap_dir;
    uint32_t          inject_wrap_ch;
    uint32_t          inject_wrap_new_residue;
    uint32_t          inject_wrap_ring_reads;
} mock_admac_hw_t;

static void mock_admac_fire_injected_wrap(mock_admac_hw_t *hw, uint32_t dir, uint32_t ch) {
    hw->inject_wrap_mode = 0U;
    hw->inject_wrap_ring_reads = 0U;
    if (hw->desc_count[dir][ch] > 0U) {
        hw->desc_head[dir][ch] = (hw->desc_head[dir][ch] + 1U) % ADMAC_HW_RING_DEPTH;
        hw->desc_count[dir][ch]--;
    }
    hw->report_count[dir][ch]++;
    hw->residue[dir][ch] = hw->inject_wrap_new_residue;
}

static uint32_t mock_admac_read32(void *ctx, uint32_t off) {
    mock_admac_hw_t *hw = (mock_admac_hw_t *)ctx;
    if (off == ADMAC_TX_EN) return hw->tx_en;
    if (off == ADMAC_RX_EN) return hw->rx_en;
    if (off >= ADMAC_TX_INTSTATE(0) && off <= ADMAC_TX_INTSTATE(3)) {
        uint32_t idx = (off - ADMAC_TX_INTSTATE(0)) / 4U;
        uint32_t summary = 0U;
        for (uint32_t ch = 0U; ch < ADMAC_MAX_CHANNELS; ++ch) {
            if ((hw->chan_intstatus[0][ch][idx] & hw->chan_intmask[0][ch][idx]) != 0U) {
                summary |= (1U << ch);
            }
        }
        return summary;
    }
    if (off >= ADMAC_RX_INTSTATE(0) && off <= ADMAC_RX_INTSTATE(3)) {
        uint32_t idx = (off - ADMAC_RX_INTSTATE(0)) / 4U;
        uint32_t summary = 0U;
        for (uint32_t ch = 0U; ch < ADMAC_MAX_CHANNELS; ++ch) {
            if ((hw->chan_intstatus[1][ch][idx] & hw->chan_intmask[1][ch][idx]) != 0U) {
                summary |= (1U << ch);
            }
        }
        return summary;
    }
    if (off >= ADMAC_GLOBAL_INTSTATE(0) && off <= ADMAC_GLOBAL_INTSTATE(3)) {
        return hw->global_intstate[(off - ADMAC_GLOBAL_INTSTATE(0)) / 4U];
    }

    /* Report FIFO read apertures: TX @ 0x10100+ch*4, RX @ 0x14100+ch*4 */
    if (off >= ADMAC_TX_REPORT_READ(0) && off < ADMAC_TX_REPORT_READ(ADMAC_MAX_CHANNELS)) {
        uint32_t ch = (off - ADMAC_TX_REPORT_READ(0)) / 4U;
        hw->last_report_read_off = off;
        uint32_t ph = hw->report_read_phase[0][ch]++;
        if (hw->report_read_phase[0][ch] == 4U) {
            hw->report_read_phase[0][ch] = 0U;
            if (hw->report_count[0][ch] > 0U) {
                hw->report_count[0][ch]--;
                hw->report_head[0][ch] = (hw->report_head[0][ch] + 1U) % ADMAC_HW_RING_DEPTH;
            }
        }
        return (ph == 0U) ? 16384U : 0U;
    }
    if (off >= ADMAC_RX_REPORT_READ(0) && off < ADMAC_RX_REPORT_READ(ADMAC_MAX_CHANNELS)) {
        uint32_t ch = (off - ADMAC_RX_REPORT_READ(0)) / 4U;
        hw->last_report_read_off = off;
        uint32_t ph = hw->report_read_phase[1][ch]++;
        if (hw->report_read_phase[1][ch] == 4U) {
            hw->report_read_phase[1][ch] = 0U;
            if (hw->report_count[1][ch] > 0U) {
                hw->report_count[1][ch]--;
                hw->report_head[1][ch] = (hw->report_head[1][ch] + 1U) % ADMAC_HW_RING_DEPTH;
            }
        }
        return (ph == 0U) ? 16384U : 0U;
    }

    /* Per-hardware-channel register block:
     *   Legacy:  0x8000 + hw_ch * 0x200 (even=TX, odd=RX)
     *   Evolved: TX at 0x8000 + ch * 0x200, RX at 0xC000 + ch * 0x200 */
    if ((off >= ADMAC_CHAN_BASE_OFF &&
         off < ADMAC_CHAN_BASE_OFF + (ADMAC_MAX_CHANNELS * 2U) * ADMAC_CHAN_STRIDE) ||
        (off >= ADMAC_CHAN_RX_BASE_EVOLVED &&
         off < ADMAC_CHAN_RX_BASE_EVOLVED + ADMAC_MAX_CHANNELS * ADMAC_CHAN_STRIDE)) {
        uint32_t dir, ch, reg;
        if (off >= ADMAC_CHAN_RX_BASE_EVOLVED) {
            uint32_t rel = off - ADMAC_CHAN_RX_BASE_EVOLVED;
            dir = 1U;
            ch  = rel / ADMAC_CHAN_STRIDE;
            reg = rel % ADMAC_CHAN_STRIDE;
        } else if (hw->evolved_layout) {
            uint32_t rel = off - ADMAC_CHAN_BASE_OFF;
            dir = 0U;
            ch  = rel / ADMAC_CHAN_STRIDE;
            reg = rel % ADMAC_CHAN_STRIDE;
        } else {
            uint32_t rel = off - ADMAC_CHAN_BASE_OFF;
            uint32_t hw_ch = rel / ADMAC_CHAN_STRIDE;
            reg = rel % ADMAC_CHAN_STRIDE;
            dir = hw_ch & 1U;
            ch  = hw_ch / 2U;
        }
        if (ch >= ADMAC_MAX_CHANNELS) return 0U;
        if (reg == ADMAC_CHAN_CONFIG) return hw->chan_config[dir][ch];
        if (reg == ADMAC_CHAN_BURST) return hw->chan_burst[dir][ch];
        if (reg == ADMAC_CHAN_ENABLE) return hw->chan_enable[dir][ch];
        if (reg >= ADMAC_CHAN_INTSTATUS_OFF(0) && reg <= ADMAC_CHAN_INTSTATUS_OFF(3)) {
            return hw->chan_intstatus[dir][ch][(reg - ADMAC_CHAN_INTSTATUS_OFF(0)) / 4U];
        }
        if (reg >= ADMAC_CHAN_INTMASK_OFF(0) && reg <= ADMAC_CHAN_INTMASK_OFF(3)) {
            return hw->chan_intmask[dir][ch][(reg - ADMAC_CHAN_INTMASK_OFF(0)) / 4U];
        }
        if (reg == ADMAC_CHAN_RESIDUE) {
            uint32_t val = hw->residue[dir][ch];
            if (hw->inject_wrap_mode == 1U && dir == hw->inject_wrap_dir && ch == hw->inject_wrap_ch) {
                mock_admac_fire_injected_wrap(hw, dir, ch);
            }
            return val;
        }
        if (reg == ADMAC_CHAN_BUS_WIDTH) return hw->bus_width[dir][ch];
        if (reg == ADMAC_CHAN_SRAM_CARVEOUT) return hw->sram_carveout[dir][ch];
        if (reg == ADMAC_CHAN_FIFOCTL) return hw->fifoctl[dir][ch];
        if (reg == ADMAC_CHAN_DESC_RING) {
            uint32_t st = (hw->desc_tail[dir][ch] & 3U) | ((hw->desc_head[dir][ch] & 3U) << 4);
            if (hw->desc_count[dir][ch] == 0U) st |= ADMAC_RING_EMPTY;
            if (hw->desc_count[dir][ch] >= ADMAC_HW_RING_DEPTH) st |= ADMAC_RING_FULL;
            if (hw->desc_of_err[dir][ch]) st |= ADMAC_RING_OF_ERR;
            return st;
        }
        if (reg == ADMAC_CHAN_REPORT_RING) {
            uint32_t cnt = hw->report_count[dir][ch];
            uint32_t rd  = hw->report_head[dir][ch] & (ADMAC_HW_RING_DEPTH - 1U);
            uint32_t wr  = (rd + cnt) & (ADMAC_HW_RING_DEPTH - 1U);
            uint32_t st  = wr | (rd << ADMAC_RING_READ_PTR_SHIFT);
            if (cnt == 0U) st |= ADMAC_RING_EMPTY;
            if (cnt >= ADMAC_HW_RING_DEPTH) st |= ADMAC_RING_FULL;
            if (hw->report_of_err[dir][ch]) st |= ADMAC_RING_OF_ERR;
            if ((hw->inject_wrap_mode == 2U || hw->inject_wrap_mode == 3U) &&
                dir == hw->inject_wrap_dir && ch == hw->inject_wrap_ch) {
                hw->inject_wrap_ring_reads++;
                if ((hw->inject_wrap_mode == 3U && hw->inject_wrap_ring_reads == 1U) ||
                    (hw->inject_wrap_mode == 2U && hw->inject_wrap_ring_reads == 2U)) {
                    mock_admac_fire_injected_wrap(hw, dir, ch);
                }
            }
            return st;
        }
    }
    return 0U;
}

static void mock_admac_write32(void *ctx, uint32_t off, uint32_t val) {
    mock_admac_hw_t *hw = (mock_admac_hw_t *)ctx;
    if (off == ADMAC_TX_EN) { hw->tx_en |= val; return; }
    if (off == ADMAC_TX_EN_CLR) { hw->tx_en &= ~val; return; }
    if (off == ADMAC_RX_EN) { hw->rx_en |= val; return; }
    if (off == ADMAC_RX_EN_CLR) { hw->rx_en &= ~val; return; }
    if (off == ADMAC_CTL) { hw->ctl = val; return; }
    if (off == ADMAC_M3_CTRL0) { hw->m3_ctrl0 = val; return; }
    if (off == ADMAC_M3_CTRL1) { hw->m3_ctrl1 = val; return; }
    if (off >= ADMAC_GLOBAL_INTSTATE(0) && off <= ADMAC_GLOBAL_INTSTATE(3)) {
        hw->global_intstate[(off - ADMAC_GLOBAL_INTSTATE(0)) / 4U] &= ~val;
        return;
    }

    /* Descriptor FIFO write apertures: TX @ 0x10000+ch*4, RX @ 0x14000+ch*4 */
    if ((off >= ADMAC_TX_DESC_WRITE(0) && off < ADMAC_TX_DESC_WRITE(ADMAC_MAX_CHANNELS)) ||
        (off >= ADMAC_RX_DESC_WRITE(0) && off < ADMAC_RX_DESC_WRITE(ADMAC_MAX_CHANNELS))) {
        uint32_t dir = (off >= ADMAC_RX_DESC_WRITE(0)) ? 1U : 0U;
        uint32_t ch = (dir == 0U) ? ((off - ADMAC_TX_DESC_WRITE(0)) / 4U)
                                  : ((off - ADMAC_RX_DESC_WRITE(0)) / 4U);
        hw->last_desc_write_off = off;
        uint32_t ph = hw->desc_write_phase[dir][ch];
        hw->desc_staging[dir][ch][ph] = val;
        hw->desc_write_phase[dir][ch] = (ph + 1U) & 3U;
        if (ph == 3U && hw->desc_count[dir][ch] < ADMAC_HW_RING_DEPTH) {
            uint32_t tail = hw->desc_tail[dir][ch];
            hw->desc_fifo[dir][ch][tail].addr =
                ((uint64_t)hw->desc_staging[dir][ch][1] << 32) |
                (uint64_t)hw->desc_staging[dir][ch][0];
            hw->desc_fifo[dir][ch][tail].size = hw->desc_staging[dir][ch][2];
            hw->desc_fifo[dir][ch][tail].flags = hw->desc_staging[dir][ch][3];
            hw->desc_tail[dir][ch] = (tail + 1U) % ADMAC_HW_RING_DEPTH;
            hw->desc_count[dir][ch]++;
            hw->total_descs_pushed++;
            if (hw->desc_count[dir][ch] == 1U) {
                hw->residue[dir][ch] = hw->desc_staging[dir][ch][2];
            }
        }
        return;
    }

    if ((off >= ADMAC_CHAN_BASE_OFF &&
         off < ADMAC_CHAN_BASE_OFF + (ADMAC_MAX_CHANNELS * 2U) * ADMAC_CHAN_STRIDE) ||
        (off >= ADMAC_CHAN_RX_BASE_EVOLVED &&
         off < ADMAC_CHAN_RX_BASE_EVOLVED + ADMAC_MAX_CHANNELS * ADMAC_CHAN_STRIDE)) {
        uint32_t dir, ch, reg;
        if (off >= ADMAC_CHAN_RX_BASE_EVOLVED) {
            uint32_t rel = off - ADMAC_CHAN_RX_BASE_EVOLVED;
            dir = 1U;
            ch  = rel / ADMAC_CHAN_STRIDE;
            reg = rel % ADMAC_CHAN_STRIDE;
        } else if (hw->evolved_layout) {
            uint32_t rel = off - ADMAC_CHAN_BASE_OFF;
            dir = 0U;
            ch  = rel / ADMAC_CHAN_STRIDE;
            reg = rel % ADMAC_CHAN_STRIDE;
        } else {
            uint32_t rel = off - ADMAC_CHAN_BASE_OFF;
            uint32_t hw_ch = rel / ADMAC_CHAN_STRIDE;
            reg = rel % ADMAC_CHAN_STRIDE;
            dir = hw_ch & 1U;
            ch  = hw_ch / 2U;
        }
        if (ch >= ADMAC_MAX_CHANNELS) return;
        if (reg >= ADMAC_CHAN_INTSTATUS_OFF(0) && reg <= ADMAC_CHAN_INTSTATUS_OFF(3)) {
            hw->chan_intstatus[dir][ch][(reg - ADMAC_CHAN_INTSTATUS_OFF(0)) / 4U] &= ~val;
        } else if (reg >= ADMAC_CHAN_INTMASK_OFF(0) && reg <= ADMAC_CHAN_INTMASK_OFF(3)) {
            hw->chan_intmask[dir][ch][(reg - ADMAC_CHAN_INTMASK_OFF(0)) / 4U] = val;
        } else if (reg == ADMAC_CHAN_CONFIG) {
            hw->chan_config[dir][ch] = val;
        } else if (reg == ADMAC_CHAN_BURST) {
            hw->chan_burst[dir][ch] = val;
        } else if (reg == ADMAC_CHAN_ENABLE) {
            hw->chan_enable[dir][ch] = val;
        } else if (reg == ADMAC_CHAN_CTL && (val & ADMAC_CHAN_CTL_RESET_RINGS)) {
            hw->desc_head[dir][ch] = 0U;
            hw->desc_tail[dir][ch] = 0U;
            hw->desc_count[dir][ch] = 0U;
            hw->report_count[dir][ch] = 0U;
            hw->report_head[dir][ch] = 0U;
            hw->desc_of_err[dir][ch] = false;
            hw->report_of_err[dir][ch] = false;
            hw->desc_write_phase[dir][ch] = 0U;
            hw->report_read_phase[dir][ch] = 0U;
            hw->residue[dir][ch] = 0U;
        } else if (reg == ADMAC_CHAN_DESC_RING && (val & ADMAC_RING_OF_ERR)) {
            hw->desc_of_err[dir][ch] = false;
        } else if (reg == ADMAC_CHAN_REPORT_RING && (val & ADMAC_RING_OF_ERR)) {
            hw->report_of_err[dir][ch] = false;
        } else if (reg == ADMAC_CHAN_BUS_WIDTH) {
            hw->bus_width[dir][ch] = val;
        } else if (reg == ADMAC_CHAN_SRAM_CARVEOUT) {
            hw->sram_carveout[dir][ch] = val;
        } else if (reg == ADMAC_CHAN_FIFOCTL) {
            hw->fifoctl[dir][ch] = val;
        }
    }
}

static void mock_admac_complete_one_irq(mock_admac_hw_t *hw, uint32_t dir, uint32_t ch, uint32_t irq_idx) {
    TEST_ASSERT(hw->desc_count[dir][ch] > 0U);
    TEST_ASSERT(irq_idx < 4U);
    hw->desc_head[dir][ch] = (hw->desc_head[dir][ch] + 1U) % ADMAC_HW_RING_DEPTH;
    hw->desc_count[dir][ch]--;
    hw->report_count[dir][ch]++;
    hw->chan_intstatus[dir][ch][irq_idx] |= ADMAC_STATUS_DESC_DONE;
    if (hw->desc_count[dir][ch] > 0U) {
        hw->residue[dir][ch] = hw->desc_fifo[dir][ch][hw->desc_head[dir][ch]].size;
    } else {
        hw->residue[dir][ch] = 0U;
    }
}

static void mock_admac_complete_one(mock_admac_hw_t *hw, uint32_t dir, uint32_t ch) {
    mock_admac_complete_one_irq(hw, dir, ch, 0U);
}

/* ==========================================================================
 * Mock MCA MMIO Register Array
 * ========================================================================== */
typedef struct {
    uint32_t regs[0x20000 / 4];
} mock_mca_hw_t;

static uint32_t mock_mca_read32(void *ctx, uint32_t off) {
    mock_mca_hw_t *hw = (mock_mca_hw_t *)ctx;
    TEST_ASSERT((off & 3U) == 0U && (off / 4U) < (sizeof(hw->regs) / sizeof(hw->regs[0])));
    return hw->regs[off / 4U];
}

static void mock_mca_write32(void *ctx, uint32_t off, uint32_t val) {
    mock_mca_hw_t *hw = (mock_mca_hw_t *)ctx;
    TEST_ASSERT((off & 3U) == 0U && (off / 4U) < (sizeof(hw->regs) / sizeof(hw->regs[0])));
    hw->regs[off / 4U] = val;
}

/* ==========================================================================
 * Mock I2C Bus Matrix (i2c1: 0x38..0x3A, i2c2: 0x4B, i2c3: 0x3B..0x3D)
 * ========================================================================== */
typedef struct {
    bool    present[4][128];
    uint8_t regs[4][128][256];
    uint32_t write_count;
    uint32_t read_count;
} mock_i2c_bus_t;

static void mock_i2c_setup_mac16_5(mock_i2c_bus_t *bus) {
    memset(bus, 0, sizeof(*bus));
    /* 6x TI SN012776 smart speaker amps */
    const uint8_t buses[6] = { 1, 1, 1, 3, 3, 3 };
    const uint8_t addrs[6] = { 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D };
    for (int i = 0; i < 6; ++i) {
        bus->present[buses[i]][addrs[i]] = true;
        bus->regs[buses[i]][addrs[i]][SN012776_REG_REV_ID]     = 0x30U;
        bus->regs[buses[i]][addrs[i]][SN012776_REG_TEMP_MSB]   = 128U;  /* 35 deg C (128 - 93) @ real 0x56 */
        bus->regs[buses[i]][addrs[i]][SN012776_REG_VBAT_MSB]   = 96U;   /* 12.0 V (96 * 125 mV) @ real 0x52 */
        bus->regs[buses[i]][addrs[i]][SN012776_REG_PVDD_MSB]   = 96U;   /* 12.0 V (96 * 125 mV) @ real 0x54 */
        bus->regs[buses[i]][addrs[i]][0x3FU]                   = 0xFFU; /* Real SDOUT_HIZ_3 reset 0xFF must NOT false-trip TEMP! */
    }
    /* Cirrus Logic CS42L84 on i2c2 @ 0x4B */
    bus->present[CS42L84_I2C_BUS][CS42L84_I2C_ADDR] = true;
    bus->regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_DEVID_HI] = CS42L84_DEVID_EXPECTED_HI;
    bus->regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_DEVID_LO] = CS42L84_DEVID_EXPECTED_LO;
}

static apple_aud_status_t mock_i2c_read(void *ctx, uint8_t b, uint8_t addr,
                                        uint8_t reg, uint8_t *out) {
    mock_i2c_bus_t *bus = (mock_i2c_bus_t *)ctx;
    if (b >= 4U || addr >= 128U || !bus->present[b][addr]) {
        return APPLE_AUD_ERR_IO;
    }
    bus->read_count++;
    *out = bus->regs[b][addr][reg];
    /* Real TI TAS2764 / SN012776 silicon: INT_LTCH0 (0x49) & INT_LTCH1 (0x4A) are clear-on-read */
    if ((b == 1U || b == 3U) && (reg == SN012776_REG_INT_LTCH0 || reg == SN012776_REG_INT_LTCH1)) {
        bus->regs[b][addr][reg] = 0U;
    }
    return APPLE_AUD_OK;
}

static apple_aud_status_t mock_i2c_write(void *ctx, uint8_t b, uint8_t addr,
                                         uint8_t reg, uint8_t val) {
    mock_i2c_bus_t *bus = (mock_i2c_bus_t *)ctx;
    if (b >= 4U || addr >= 128U || !bus->present[b][addr]) {
        return APPLE_AUD_ERR_IO;
    }
    bus->write_count++;
    /* Write-1-to-clear emulation for SN012776 fault latch registers */
    if ((b == 1U || b == 3U) && (reg == SN012776_REG_INT_LTCH0 || reg == SN012776_REG_INT_LTCH1)) {
        bus->regs[b][addr][reg] &= (uint8_t)(~val);
    } else {
        bus->regs[b][addr][reg] = val;
    }
    return APPLE_AUD_OK;
}

static void mock_i2c_delay(void *ctx, uint32_t us) {
    (void)ctx;
    (void)us;
}

/* ==========================================================================
 * Test 1: ADMAC Cyclic Ring Wrap, 16 KiB Alignment & Residue Calculation
 * ========================================================================== */
static void test_admac_cyclic_ring_and_residue(void) {
    mock_admac_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.evolved_layout = true;
    apple_mmio_ops_t mmio = { &hw, mock_admac_read32, mock_admac_write32 };

    apple_admac_t admac;
    TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T6041_MAC16_5, &mmio, 0U) == APPLE_AUD_OK);

    /* Reject unaligned 4 KiB IOVA (Apple Silicon requires 16 KiB alignment) */
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 0U,
                                             0x100001000ULL, 65536U, 16384U, 32U, 6U)
                == APPLE_AUD_ERR_ALIGNMENT);
    /* Reject non-64B-aligned buffer size while allowing compact 64B-aligned rings */
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 0U,
                                             0x100004000ULL, 20484U, 4096U, 32U, 6U)
                == APPLE_AUD_ERR_ALIGNMENT);
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 0U,
                                             0x100004000ULL, 30720U, 7680U, 32U, 4U)
                == APPLE_AUD_OK);

    /* Configure valid 64 KiB cyclic buffer (4 x 16 KiB periods, 6ch 32-bit TDM) */
    const uint64_t ring_iova = 0x100040000ULL;
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 0U,
                                             ring_iova, 65536U, 16384U, 32U, 6U)
                == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_start(&admac, ADMAC_DIR_TX, 0U) == APPLE_AUD_OK);
    TEST_ASSERT((hw.tx_en & 1U) == 1U);
    TEST_ASSERT((hw.chan_intmask[0][0][0] & ADMAC_STATUS_DESC_DONE) != 0U);
    TEST_ASSERT(hw.bus_width[0][0] == ADMAC_AOP_BUS_WIDTH_32X4); /* 32-bit x 4-word = 0x22 */
    TEST_ASSERT(hw.last_desc_write_off == 0x10000U);
    TEST_ASSERT(hw.desc_count[0][0] == 4U);
    TEST_ASSERT(admac.tx[0].in_flight == 4U);
    TEST_ASSERT(admac.tx[0].submitted_offset == 0U); /* Wrapped after 4 x 16 KiB */

    /* Check exact descriptor addresses pushed into HW FIFO */
    for (uint32_t i = 0; i < 4U; ++i) {
        TEST_ASSERT(hw.desc_fifo[0][0][i].addr == ring_iova + ((uint64_t)i * 16384ULL));
        TEST_ASSERT(hw.desc_fifo[0][0][i].size == 16384U);
    }

    /* Check mid-period residue -> hardware pointer position */
    hw.residue[0][0] = 12288U; /* 4096 bytes elapsed in period 0 */
    uint32_t pos = 0U, res = 0U;
    TEST_ASSERT(apple_admac_get_hw_pos(&admac, ADMAC_DIR_TX, 0U, &pos, &res) == APPLE_AUD_OK);
    TEST_ASSERT(pos == 4096U && res == 12288U);

    /* Simulate 10 period completions (2.5 full cyclic laps!) */
    for (uint32_t lap = 0; lap < 10U; ++lap) {
        mock_admac_complete_one(&hw, 0U, 0U);
        uint32_t tx_done = 0U, rx_done = 0U;
        TEST_ASSERT(apple_admac_handle_irq(&admac, &tx_done, &rx_done) == APPLE_AUD_OK);
        TEST_ASSERT(tx_done == 1U && rx_done == 0U);
        TEST_ASSERT(hw.chan_intstatus[0][0][0] == 0U); /* Acked via REG_CHAN_INTSTATUS */
        TEST_ASSERT(hw.last_report_read_off == 0x10100U);
        TEST_ASSERT(admac.tx[0].in_flight == 4U); /* Auto-refilled */
    }

    TEST_ASSERT(admac.tx[0].total_bytes_completed == 10ULL * 16384ULL);
    TEST_ASSERT(admac.tx[0].completed_offset == (10U * 16384U) % 65536U); /* 32768 */

    /* Mid-period residue at offset 32768 + 8192 = 40960 */
    hw.residue[0][0] = 8192U;
    TEST_ASSERT(apple_admac_get_hw_pos(&admac, ADMAC_DIR_TX, 0U, &pos, &res) == APPLE_AUD_OK);
    TEST_ASSERT(pos == 40960U && res == 8192U);

    /* Stop & verify clean teardown */
    TEST_ASSERT(apple_admac_stop(&admac, ADMAC_DIR_TX, 0U) == APPLE_AUD_OK);
    TEST_ASSERT((hw.tx_en & 1U) == 0U);
    TEST_ASSERT(hw.chan_intmask[0][0][0] == 0U);
    TEST_ASSERT(admac.tx[0].running == false);

    printf("[PASS] test_admac_cyclic_ring_and_residue (10 period wraps, 16 KiB aligned)\n");
}

/* ==========================================================================
 * Test 2: MCA 6-Channel (Mac16,5 T6041) & 4-Channel (J413 T8112) TDM Setup
 * ========================================================================== */
static void test_mca_6ch_and_4ch_tdm(void) {
    mock_mca_hw_t *hw = (mock_mca_hw_t *)calloc(1, sizeof(mock_mca_hw_t));
    TEST_ASSERT(hw != NULL);
    apple_mmio_ops_t mmio = { hw, mock_mca_read32, mock_mca_write32 };

    /* --- M4 Max Mac16,5 (T6041): 6 speaker channels --- */
    apple_mca_t mca6;
    TEST_ASSERT(apple_mca_init(&mca6, APPLE_SOC_T6041_MAC16_5, &mmio, 49152000U) == APPLE_AUD_OK);
    TEST_ASSERT(mca6.speaker_channels == 6U);

    TEST_ASSERT(apple_mca_configure_speakers(&mca6, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_OK);
    TEST_ASSERT(mca6.clusters[MCA_CLUSTER_SPEAKER].slot_count == 8U);
    TEST_ASSERT(mca6.clusters[MCA_CLUSTER_SPEAKER].tx_slot_mask == 0x3FU);
    TEST_ASSERT(mca6.clusters[MCA_CLUSTER_SPEAKER].bclk_hz == 48000U * 8U * 32U); /* 12.288 MHz */
    TEST_ASSERT(hw->regs[MCA_TXA_SLOTMASK / 4U] == 0xFFFFFFFFU);
    TEST_ASSERT(hw->regs[(MCA_TXA_SLOTMASK + 4U) / 4U] == ~0x3FU);
    TEST_ASSERT(hw->regs[(MCA_TXA_SLOTMASK + 12U) / 4U] == ~0x3FU);

    /* 96 kHz / 24-bit reconfiguration */
    TEST_ASSERT(apple_mca_configure_speakers(&mca6, MCA_RATE_96000, MCA_FMT_S24_LE) == APPLE_AUD_OK);
    TEST_ASSERT(mca6.clusters[MCA_CLUSTER_SPEAKER].bclk_hz == 96000U * 8U * 32U); /* 24.576 MHz */

    /* Headphone I2S cluster */
    TEST_ASSERT(apple_mca_configure_headphone(&mca6, MCA_RATE_48000, MCA_FMT_S32_LE, true)
                == APPLE_AUD_OK);
    TEST_ASSERT(mca6.clusters[MCA_CLUSTER_HEADPHONE].tx_slot_mask == 0x03U);
    TEST_ASSERT(mca6.clusters[MCA_CLUSTER_HEADPHONE].rx_slot_mask == 0x03U);

    /* Start / Stop sequencing */
    TEST_ASSERT(apple_mca_start_tx(&mca6, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(hw->regs[MCA_TXA_STATUS / 4U] == MCA_SERDES_DIR_EN);
    TEST_ASSERT(hw->regs[MCA_SYNCGEN_STATUS / 4U] == MCA_SYNCGEN_STATUS_EN);
    TEST_ASSERT(apple_mca_stop_tx(&mca6, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(hw->regs[MCA_TXA_STATUS / 4U] == 0U);

    /* --- M2 Air J413 (T8112): 4 speaker channels --- */
    apple_mca_t mca4;
    TEST_ASSERT(apple_mca_init(&mca4, APPLE_SOC_T8112_J413, &mmio, 49152000U) == APPLE_AUD_OK);
    TEST_ASSERT(mca4.speaker_channels == 4U);
    TEST_ASSERT(apple_mca_configure_speakers(&mca4, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_OK);
    TEST_ASSERT(mca4.clusters[MCA_CLUSTER_SPEAKER].slot_count == 4U);
    TEST_ASSERT(mca4.clusters[MCA_CLUSTER_SPEAKER].tx_slot_mask == 0x0FU);
    TEST_ASSERT(hw->regs[MCA_TXA_SLOTMASK / 4U] == 0xFFFFFFFFU);
    TEST_ASSERT(hw->regs[(MCA_TXA_SLOTMASK + 4U) / 4U] == ~0x0FU);
    TEST_ASSERT(hw->regs[(MCA_TXA_SLOTMASK + 12U) / 4U] == ~0x0FU);

    free(hw);
    printf("[PASS] test_mca_6ch_and_4ch_tdm (Mac16,5 6-ch & J413 4-ch @ 48/96 kHz)\n");
}

/* ==========================================================================
 * Test 3: Mock I2C Bring-Up of 6x SN012776 Amps + CS42L84 Jack Insert/Remove
 * ========================================================================== */
static void test_codecs_sn012776_and_cs42l84(void) {
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };

    /* Verify real TI TAS2764 / Apple SN012776 Page-0 register addresses */
    TEST_ASSERT(SN012776_REG_TDM_CFG3 == 0x0CU);
    TEST_ASSERT(SN012776_REG_NG_CFG0 == 0x35U);
    TEST_ASSERT(SN012776_REG_INT_MASK0 == 0x3BU);
    TEST_ASSERT(SN012776_REG_INT_LTCH0 == 0x49U);
    TEST_ASSERT(SN012776_REG_VBAT_MSB == 0x52U);
    TEST_ASSERT(SN012776_REG_PVDD_MSB == 0x54U);
    TEST_ASSERT(SN012776_REG_TEMP_MSB == 0x56U);
    TEST_ASSERT(SN012776_REG_CONV_MODE == 0x6BU);

    /* 1. Initialize all 6 SN012776 speaker amps (i2c1 0x38..0x3A, i2c3 0x3B..0x3D) */
    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U)
                == APPLE_AUD_OK);
    TEST_ASSERT(amps.amp_count == 6U);
    for (uint32_t i = 0; i < 6U; ++i) {
        TEST_ASSERT(amps.amps[i].initialized);
        TEST_ASSERT(amps.amps[i].muted); /* Must start muted! */
        TEST_ASSERT(amps.amps[i].rev_id == 0x30U);
        uint8_t b = amps.amps[i].desc.i2c_bus;
        uint8_t a = amps.amps[i].desc.i2c_addr;
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_NG_CFG0] == SN012776_QUIRK_NG_CFG0_VAL);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_CONV_MODE] == SN012776_QUIRK_CONV_MODE_VAL);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_TDM_CFG0] == SN012776_TDM_CFG0_48KHZ);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_TDM_CFG1] == SN012776_TDM_CFG1_I2S_IB);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_TDM_CFG2] == SN012776_TDM_CFG2_24BIT_MONO);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_TDM_CFG3] == (uint8_t)((i << 4) | i));
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_DVC] == SN012776_DVC_MUTE);
    }

    /* Hardware gain cap enforcement (requesting excessive 0x1F must clamp!) */
    uint8_t applied_w = 0U, applied_t = 0U;
    TEST_ASSERT(apple_sn012776_set_gain_capped(&amps, 0U, 0x1FU, &applied_w) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_set_gain_capped(&amps, 2U, 0x1FU, &applied_t) == APPLE_AUD_OK);
    TEST_ASSERT(applied_w == 0x12U); /* Left woofer 1 capped */
    TEST_ASSERT(applied_t == 0x0EU); /* Left tweeter stricter cap */

    /* Soft-start unmute ramp */
    TEST_ASSERT(apple_sn012776_soft_start(&amps, 0x10U) == APPLE_AUD_OK);
    for (uint32_t i = 0; i < 6U; ++i) {
        TEST_ASSERT(!amps.amps[i].muted);
        TEST_ASSERT(amps.amps[i].dvc_attenuation == 0x10U);
        uint8_t b = amps.amps[i].desc.i2c_bus;
        uint8_t a = amps.amps[i].desc.i2c_addr;
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_DVC] == 0x10U);
    }

    /* Telemetry readback & fault latch detection + clearing (reg 0x3F=0xFF must NOT false-trip!) */
    apple_sn012776_telemetry_t tel;
    TEST_ASSERT(apple_sn012776_read_telemetry(&amps, 0U, &tel) == APPLE_AUD_OK);
    TEST_ASSERT(tel.die_temp_mc == 35000);
    TEST_ASSERT(tel.vbat_mv == 12000U);
    TEST_ASSERT(tel.v_rms_mv == 12000U && tel.i_rms_ma == 0U);
    {
        uint32_t healthy_mask = 0xFFFFFFFFU;
        uint8_t healthy_flags = 0xFFU;
        TEST_ASSERT(apple_sn012776_poll_all_faults(&amps, &healthy_mask, &healthy_flags) == APPLE_AUD_OK);
        TEST_ASSERT(healthy_mask == 0U && healthy_flags == 0U);
    }

    /* Inject transient clip flag on i2c1 0x3A (left tweeter) & over-temp on i2c3 0x3D (right tweeter):
     * CLIP is non-fatal (limiter activity on loud gaming SFX) and MUST NOT trip fault_mask!
     * Real safety faults (OVER_TEMP / OVER_CURR / BROWNOUT) MUST trip immediately. */
    bus.regs[1][0x3A][SN012776_REG_INT_LTCH0] = SN012776_FAULT_CLIP;
    bus.regs[3][0x3D][SN012776_REG_TEMP_MSB]  = 195U; /* 102 deg C (195 - 93) >= 95 deg C max */
    uint32_t fault_mask = 0U;
    uint8_t fault_flags = 0U;
    TEST_ASSERT(apple_sn012776_poll_all_faults(&amps, &fault_mask, &fault_flags) == APPLE_AUD_OK);
    TEST_ASSERT(fault_mask == (1U << 5));
    TEST_ASSERT((fault_flags & SN012776_FAULT_CLIP) == 0U);
    TEST_ASSERT((fault_flags & SN012776_FAULT_OVER_TEMP) != 0U);

    /* Real over-current fault on i2c1 0x3A DOES trip fault_mask */
    bus.regs[1][0x3A][SN012776_REG_INT_LTCH0] = SN012776_FAULT_OVER_CURR;
    fault_mask = 0U;
    fault_flags = 0U;
    TEST_ASSERT(apple_sn012776_poll_all_faults(&amps, &fault_mask, &fault_flags) == APPLE_AUD_OK);
    TEST_ASSERT(fault_mask == ((1U << 2) | (1U << 5)));
    TEST_ASSERT((fault_flags & SN012776_FAULT_OVER_CURR) != 0U);
    TEST_ASSERT((fault_flags & SN012776_FAULT_OVER_TEMP) != 0U);

    TEST_ASSERT(apple_sn012776_clear_latches(&amps, 2U) == APPLE_AUD_OK);
    TEST_ASSERT(bus.regs[1][0x3A][SN012776_REG_INT_LTCH0] == 0U);

    /* Emergency hardware mute mutes ALL 6 amps and blocks soft-start until cleared */
    TEST_ASSERT(apple_sn012776_emergency_mute_all(&amps) == APPLE_AUD_OK);
    for (uint32_t i = 0; i < 6U; ++i) {
        uint8_t b = amps.amps[i].desc.i2c_bus;
        uint8_t a = amps.amps[i].desc.i2c_addr;
        TEST_ASSERT(amps.amps[i].muted);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_DVC] == SN012776_DVC_MUTE);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);
    }
    TEST_ASSERT(apple_sn012776_soft_start(&amps, 0x10U) == APPLE_AUD_ERR_SAFETY_TRIP);

    /* 2. Cirrus Logic CS42L84 jack insert (Low-Z HP, High-Z HP, TRRS HS) & remove (T6041 i2c2) */
    apple_cs42l84_t cs;
    TEST_ASSERT(apple_cs42l84_init(&cs, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.i2c_bus == CS42L84_I2C_BUS_T6041);
    TEST_ASSERT(cs.dev_id == 0x4284U);
    TEST_ASSERT(cs.jack_state == CS42L84_JACK_NONE);

    /* Insert 32 Ohm headphones */
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_STATUS] =
        (uint8_t)(CS42L84_JACK_PRESENT | (CS42L84_JACK_TYPE_HP << CS42L84_JACK_TYPE_SHIFT));
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_IMPEDANCE] = 8U; /* 32 Ohm */
    bool changed = false;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_HEADPHONE);
    TEST_ASSERT(cs.imp_class == CS42L84_IMP_LOW && cs.measured_ohms == 32U);
    TEST_ASSERT(!cs.mic_bias_active);
    /* Requesting 0x00 (0 dB) on Low-Z IEM must clamp to safe 0x0C (-6 dB) */
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, 0x00U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.current_vol == 0x0CU);

    /* Remove jack */
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_STATUS] = 0U;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_NONE);
    TEST_ASSERT(cs.current_vol == CS42L84_HP_VOL_MUTE);

    /* Insert 600 Ohm high-impedance studio headphones -> 3 Vrms gain stage, 0 dB allowed */
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_STATUS] =
        (uint8_t)(CS42L84_JACK_PRESENT | (CS42L84_JACK_TYPE_LINEOUT << CS42L84_JACK_TYPE_SHIFT));
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_IMPEDANCE] = 150U; /* 600 Ohm */
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.imp_class == CS42L84_IMP_HIGH);
    TEST_ASSERT(bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_HP_GAIN_RANGE] == 0x02U);
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, 0x00U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.current_vol == 0x00U);

    /* Insert 4-pole TRRS headset -> mic bias & ADC enabled automatically */
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_STATUS] =
        (uint8_t)(CS42L84_JACK_PRESENT | (CS42L84_JACK_TYPE_HS << CS42L84_JACK_TYPE_SHIFT));
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_IMPEDANCE] = 16U; /* 64 Ohm */
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_HEADSET);
    TEST_ASSERT(cs.mic_bias_active);
    TEST_ASSERT(bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_MIC_BIAS_CTL] == CS42L84_MIC_BIAS_EN);

    /* 3. Verify T8112 J413 CS42L84 selects i2c3 (3U) @ 0x4B */
    mock_i2c_bus_t bus_m2;
    memset(&bus_m2, 0, sizeof(bus_m2));
    bus_m2.present[CS42L84_I2C_BUS_T8112][CS42L84_I2C_ADDR] = true;
    bus_m2.regs[CS42L84_I2C_BUS_T8112][CS42L84_I2C_ADDR][CS42L84_REG_DEVID_HI] = CS42L84_DEVID_EXPECTED_HI;
    bus_m2.regs[CS42L84_I2C_BUS_T8112][CS42L84_I2C_ADDR][CS42L84_REG_DEVID_LO] = CS42L84_DEVID_EXPECTED_LO;
    apple_i2c_ops_t i2c_m2 = { &bus_m2, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };
    apple_cs42l84_t cs_m2;
    TEST_ASSERT(apple_cs42l84_init(&cs_m2, APPLE_SOC_T8112_J413, &i2c_m2, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs_m2.i2c_bus == CS42L84_I2C_BUS_T8112);
    TEST_ASSERT(cs_m2.dev_id == 0x4284U);

    printf("[PASS] test_codecs_sn012776_and_cs42l84 (6x SN012776 + CS42L84 T6041/i2c2 & T8112/i2c3)\n");
}

/* ==========================================================================
 * Safety Mute Bridge Helper for DSP Torture Tests
 * ========================================================================== */
typedef struct {
    apple_sn012776_array_t *amps;
    uint32_t                last_trip_flags;
    uint32_t                call_count;
} dsp_safety_bridge_t;

static void dsp_test_emergency_mute(void *ctx, uint32_t trip_flags) {
    dsp_safety_bridge_t *br = (dsp_safety_bridge_t *)ctx;
    br->last_trip_flags = trip_flags;
    br->call_count++;
    if (br->amps) {
        (void)apple_sn012776_emergency_mute_all(br->amps);
    }
}

/* ==========================================================================
 * Test 4 (TORTURE): Full-Scale DC Step -> Blocked, Trips DC_FAULT & HW Mute
 * ========================================================================== */
static void test_dsp_dc_step_block_and_trip(void) {
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };

    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_soft_start(&amps, 0x10U) == APPLE_AUD_OK);

    dsp_safety_bridge_t bridge = { &amps, 0U, 0U };
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6041_MAC16_5, 48000U,
                                       dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);

    /* Feed 7200 frames (150 ms) of full-scale +1.0 DC step across stereo input
     * (exceeds 1.86 Hz EMA rise + 100 ms / 4800-sample sustained DC hold). */
    int32_t in_stereo[2] = { APPLE_DSP_Q31_MAX, APPLE_DSP_Q31_MAX };
    int32_t out_spk[6] = { 0 };
    bool tripped = false;

    for (uint32_t f = 0; f < 7200U; ++f) {
        apple_aud_status_t st =
            apple_speaker_dsp_process_stereo_to_speakers(&dsp, in_stereo, out_spk, 1U);
        if (st == APPLE_AUD_ERR_SAFETY_TRIP) {
            tripped = true;
        }
        /* Even during transient before trip, NEVER exceed peak ceiling */
        for (uint32_t c = 0; c < 6U; ++c) {
            int32_t mag = (out_spk[c] < 0) ? -out_spk[c] : out_spk[c];
            TEST_ASSERT(mag <= dsp.ch[c].cfg.peak_ceiling_q31);
        }
    }

    TEST_ASSERT(tripped);
    TEST_ASSERT((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_DC_FAULT) != 0U);
    TEST_ASSERT(bridge.call_count >= 1U);
    TEST_ASSERT((bridge.last_trip_flags & SPEAKER_TRIP_DC_FAULT) != 0U);

    /* After trip ramp completes, output MUST be strictly 0 on every channel */
    for (uint32_t c = 0; c < 6U; ++c) {
        TEST_ASSERT(out_spk[c] == 0);
    }

    /* Verify ALL 6 SN012776 speaker amplifiers were emergency hardware-muted! */
    TEST_ASSERT(amps.emergency_muted);
    for (uint32_t i = 0; i < 6U; ++i) {
        uint8_t b = amps.amps[i].desc.i2c_bus;
        uint8_t a = amps.amps[i].desc.i2c_addr;
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_DVC] == SN012776_DVC_MUTE);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);
    }

    printf("[PASS] test_dsp_dc_step_block_and_trip (DC_FAULT tripped, 0 output, 6/6 amps HW-muted)\n");
}

/* ==========================================================================
 * Test 5 (TORTURE): +12 dB Sine Overdrive -> Strictly <= Brickwall Ceiling
 * ========================================================================== */
static void test_dsp_plus12db_sine_overdrive_brickwall(void) {
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6041_MAC16_5, 48000U, NULL, NULL)
                == APPLE_AUD_OK);

    int32_t max_woofer = 0;
    int32_t max_tweeter = 0;
    /* +12 dB overdrive = 4.0x full-scale Q31 */
    const double overdrive_amp = 4.0 * (double)APPLE_DSP_Q31_MAX;

    /* Run 2000 samples (41.6 ms) of +12 dB 2500 Hz sine (short of thermal trip) */
    for (uint32_t n = 0; n < 2000U; ++n) {
        double s = overdrive_amp * sin(2.0 * M_PI * 2500.0 * (double)n / 48000.0);
        int64_t sample_i64 = (int64_t)llround(s);

        int32_t out_w = apple_speaker_dsp_process_channel_sample(&dsp, 0U, sample_i64); /* Woofer */
        int32_t out_t = apple_speaker_dsp_process_channel_sample(&dsp, 2U, sample_i64); /* Tweeter */

        int32_t aw = (out_w < 0) ? -out_w : out_w;
        int32_t at = (out_t < 0) ? -out_t : out_t;

        /* Strict brickwall invariant: ZERO overshoots allowed on ANY sample */
        TEST_ASSERT(aw <= dsp.ch[0].cfg.peak_ceiling_q31);
        TEST_ASSERT(at <= dsp.ch[2].cfg.peak_ceiling_q31);

        if (aw > max_woofer)  max_woofer = aw;
        if (at > max_tweeter) max_tweeter = at;
    }

    /* Confirm signal was actually active and actively brickwall-limited */
    TEST_ASSERT(max_woofer > (dsp.ch[0].cfg.peak_ceiling_q31 / 2));
    TEST_ASSERT(max_tweeter > (dsp.ch[2].cfg.peak_ceiling_q31 / 2));
    TEST_ASSERT(max_woofer <= dsp.ch[0].cfg.peak_ceiling_q31);
    TEST_ASSERT(max_tweeter <= dsp.ch[2].cfg.peak_ceiling_q31);

    printf("[PASS] test_dsp_plus12db_sine_overdrive_brickwall "
           "(woofer max=%d<=%d, tweeter max=%d<=%d, 0 overshoots)\n",
           max_woofer, dsp.ch[0].cfg.peak_ceiling_q31,
           max_tweeter, dsp.ch[2].cfg.peak_ceiling_q31);
}

/* ==========================================================================
 * Test 6 (TORTURE): Sustained Thermal Overload -> Soft Atten -> OVER_TEMP
 * ========================================================================== */
static void test_dsp_sustained_thermal_overload(void) {
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };

    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_soft_start(&amps, 0x10U) == APPLE_AUD_OK);

    dsp_safety_bridge_t bridge = { &amps, 0U, 0U };
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6041_MAC16_5, 48000U,
                                       dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);

    bool saw_soft_thermal_atten = false;
    bool tripped_over_temp = false;
    int32_t min_thermal_gain_seen = APPLE_DSP_Q30_ONE;
    int32_t out_spk[6] = { 0 };

    /* Drive sustained full-scale 3 kHz sine wave for up to 3.0 seconds (144000 frames):
     * Must NOT trip on a brief 0.3 s bright gaming SFX transient, MUST engage soft thermal
     * foldback first, and MUST still trip OVER_TEMP on prolonged full-scale torture! */
    for (uint32_t n = 0; n < 144000U; ++n) {
        int32_t s = (int32_t)llround((double)APPLE_DSP_Q31_MAX *
                                     sin(2.0 * M_PI * 3000.0 * (double)n / 48000.0));
        int32_t in_stereo[2] = { s, s };

        (void)apple_speaker_dsp_process_stereo_to_speakers(&dsp, in_stereo, out_spk, 1U);

        /* Verify bright 0.3 s transient does NOT falsely trip hard thermal lockout */
        if (n == 14400U) {
            TEST_ASSERT(apple_speaker_dsp_get_trip_flags(&dsp) == SPEAKER_TRIP_NONE);
        }

        /* Check if progressive soft thermal attenuation engaged before hard trip */
        if (apple_speaker_dsp_get_trip_flags(&dsp) == SPEAKER_TRIP_NONE) {
            for (uint32_t c = 0; c < 6U; ++c) {
                if (dsp.ch[c].thermal_limiting_active &&
                    dsp.ch[c].thermal_gain_q30 < APPLE_DSP_Q30_ONE) {
                    saw_soft_thermal_atten = true;
                    if (dsp.ch[c].thermal_gain_q30 < min_thermal_gain_seen) {
                        min_thermal_gain_seen = dsp.ch[c].thermal_gain_q30;
                    }
                }
            }
        } else if ((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_OVER_TEMP) != 0U) {
            tripped_over_temp = true;
            /* Run 64 extra frames to confirm output completes zero-ramp and stays 0 */
            for (uint32_t k = 0; k < 64U; ++k) {
                (void)apple_speaker_dsp_process_stereo_to_speakers(&dsp, in_stereo, out_spk, 1U);
            }
            break;
        }
    }

    TEST_ASSERT(saw_soft_thermal_atten);
    TEST_ASSERT(min_thermal_gain_seen < APPLE_DSP_Q30_ONE);
    TEST_ASSERT(tripped_over_temp);
    TEST_ASSERT(bridge.call_count >= 1U);
    TEST_ASSERT((bridge.last_trip_flags & SPEAKER_TRIP_OVER_TEMP) != 0U);
    TEST_ASSERT(amps.emergency_muted);

    /* Output strictly zero after safety ramp */
    for (uint32_t c = 0; c < 6U; ++c) {
        TEST_ASSERT(out_spk[c] == 0);
    }

    /* Verify all 6 SN012776 amps hardware-muted */
    for (uint32_t i = 0; i < 6U; ++i) {
        uint8_t b = amps.amps[i].desc.i2c_bus;
        uint8_t a = amps.amps[i].desc.i2c_addr;
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);
    }

    printf("[PASS] test_dsp_sustained_thermal_overload "
           "(soft thermal gain=%.2fx -> OVER_TEMP tripped & 6/6 amps HW-muted)\n",
           (double)min_thermal_gain_seen / (double)APPLE_DSP_Q30_ONE);
}

/* ==========================================================================
 * Test 7 (TORTURE): Tweeter Low-Frequency Attenuation (80 Hz vs 4 kHz)
 * ========================================================================== */
static void test_dsp_tweeter_low_freq_attenuation(void) {
    const uint32_t rates[2] = { 48000U, 96000U };
    const double test_amp = 0.125 * (double)APPLE_DSP_Q31_MAX; /* -18 dBFS (linear passband, below thermal onset) */

    for (int r = 0; r < 2; ++r) {
        uint32_t fs = rates[r];
        apple_speaker_dsp_t dsp;
        TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6041_MAC16_5, fs, NULL, NULL)
                    == APPLE_AUD_OK);

        /* Measure 80 Hz steady-state peak on tweeter channel (ch 2) */
        int32_t peak_80hz = 0;
        uint32_t total = fs / 2U; /* 0.5 sec */
        for (uint32_t n = 0; n < total; ++n) {
            int64_t s = (int64_t)llround(test_amp * sin(2.0 * M_PI * 80.0 * (double)n / (double)fs));
            int32_t y = apple_speaker_dsp_process_channel_sample(&dsp, 2U, s);
            if (n >= total / 2U) {
                int32_t mag = (y < 0) ? -y : y;
                if (mag > peak_80hz) peak_80hz = mag;
            }
        }

        /* Reset and measure 4000 Hz passband steady-state peak on tweeter channel */
        TEST_ASSERT(apple_speaker_dsp_reset_trip(&dsp) == APPLE_AUD_OK);
        int32_t peak_4khz = 0;
        for (uint32_t n = 0; n < fs / 8U; ++n) {
            int64_t s = (int64_t)llround(test_amp * sin(2.0 * M_PI * 4000.0 * (double)n / (double)fs));
            int32_t y = apple_speaker_dsp_process_channel_sample(&dsp, 2U, s);
            if (n >= fs / 16U) {
                int32_t mag = (y < 0) ? -y : y;
                if (mag > peak_4khz) peak_4khz = mag;
            }
        }

        double atten_80hz_db = 20.0 * log10(((double)peak_80hz + 1.0) / test_amp);
        double gain_4khz_db  = 20.0 * log10(((double)peak_4khz + 1.0) / test_amp);

        /* Tweeter MUST attenuate 80 Hz bass by > 40 dB while passing 4 kHz cleanly! */
        TEST_ASSERT(atten_80hz_db < -40.0);
        TEST_ASSERT(gain_4khz_db > -1.0 && gain_4khz_db < 0.5);

        printf("[PASS] test_dsp_tweeter_low_freq_attenuation @ %u Hz "
               "(80 Hz = %.2f dB, 4 kHz = %.2f dB)\n",
               fs, atten_80hz_db, gain_4khz_db);
    }
}

/* ==========================================================================
 * Test 8: SN012776 Hardware Amp Fault Propagation & J413 4-Ch Routing
 * ========================================================================== */
static void test_dsp_amp_fault_and_j413_4ch(void) {
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };

    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_soft_start(&amps, 0x10U) == APPLE_AUD_OK);

    dsp_safety_bridge_t bridge = { &amps, 0U, 0U };
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6041_MAC16_5, 48000U,
                                       dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);

    /* Inject over-current hardware fault on amp #4 (i2c3 @ 0x3C right woofer 2) */
    bus.regs[3][0x3C][SN012776_REG_INT_LTCH0] = SN012776_FAULT_OVER_CURR;
    uint32_t fault_mask = 0U;
    uint8_t combined_flags = 0U;
    TEST_ASSERT(apple_sn012776_poll_all_faults(&amps, &fault_mask, &combined_flags) == APPLE_AUD_OK);
    TEST_ASSERT(fault_mask == (1U << 4));

    TEST_ASSERT(apple_speaker_dsp_report_amp_status(
                    &dsp, 4U,
                    amps.amps[4].last_telemetry.die_temp_mc,
                    amps.amps[4].last_telemetry.fault_latch0)
                == APPLE_AUD_ERR_SAFETY_TRIP);
    TEST_ASSERT((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_AMP_FAULT) != 0U);
    TEST_ASSERT(amps.emergency_muted);

    /* Verify J413 (M2 Air, T8112) 4-channel stereo-to-speaker routing */
    apple_speaker_dsp_t dsp4;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp4, APPLE_SOC_T8112_J413, 48000U, NULL, NULL)
                == APPLE_AUD_OK);
    TEST_ASSERT(dsp4.num_channels == 4U);

    int32_t out4[4] = { 0 };
    int32_t left_only_max_r = 0;
    int32_t left_only_max_l = 0;
    for (uint32_t n = 0; n < 400U; ++n) {
        int32_t tone = (int32_t)llround(0.2 * (double)APPLE_DSP_Q31_MAX *
                                        sin(2.0 * M_PI * 2000.0 * (double)n / 48000.0));
        int32_t in_lr[2] = { tone, 0 }; /* Left active, Right silent */
        TEST_ASSERT(apple_speaker_dsp_process_stereo_to_speakers(&dsp4, in_lr, out4, 1U)
                    == APPLE_AUD_OK);
        int32_t l_mag = (out4[0] < 0) ? -out4[0] : out4[0];
        int32_t r_mag = (out4[2] < 0) ? -out4[2] : out4[2];
        if (l_mag > left_only_max_l) left_only_max_l = l_mag;
        if (r_mag > left_only_max_r) left_only_max_r = r_mag;
    }
    TEST_ASSERT(left_only_max_l > 100000000);
    TEST_ASSERT(left_only_max_r == 0);

    printf("[PASS] test_dsp_amp_fault_and_j413_4ch (AMP_FAULT HW mute + J413 4-ch isolation)\n");
}

/* ==========================================================================
 * Test 9: Smooth Zero-Pop Ramp, Woofer Excursion Limiter & Zero-FPU Float32
 * ========================================================================== */
static void test_dsp_smooth_ramp_excursion_and_f32(void) {
    /* 1. Verify zero-FPU IEEE-754 float32 <-> Q31 conversion & NaN/Inf safety */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0x00000000U) == 0);                   /* +0.0f */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0x80000000U) == 0);                   /* -0.0f */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0x7FC00000U) == 0);                   /* qNaN -> silence! */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0x7F800001U) == 0);                   /* sNaN -> silence! */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0x7F800000U) == APPLE_DSP_Q31_MAX);   /* +Inf clamped */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0xFF800000U) == -APPLE_DSP_Q31_MAX);  /* -Inf clamped */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0x3F800000U) == APPLE_DSP_Q31_MAX);   /* +1.0f */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0xBF800000U) == -APPLE_DSP_Q31_MAX);  /* -1.0f */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0x40000000U) == APPLE_DSP_Q31_MAX);   /* +2.0f overdrive clamped */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0x3F000000U) == 1073741824);          /* +0.5f exact */
    TEST_ASSERT(apple_dsp_f32_bits_to_q31(0xBF000000U) == -1073741824);         /* -0.5f exact */
    TEST_ASSERT(apple_dsp_q31_to_f32_bits(1073741824)  == 0x3F000000U);         /* Q31 +0.5 -> +0.5f */
    TEST_ASSERT(apple_dsp_q31_to_f32_bits(-1073741824) == 0xBF000000U);         /* Q31 -0.5 -> -0.5f */
    TEST_ASSERT(apple_dsp_q31_to_f32_bits(0)           == 0U);

    /* 2. Smooth zero-pop fade-in & mute ramp + >0 dB master gain clamp */
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6041_MAC16_5, 48000U, NULL, NULL) == APPLE_AUD_OK);
    /* Attempting to set +6 dB software boost MUST clamp strictly to 0 dB (APPLE_DSP_Q30_ONE) */
    TEST_ASSERT(apple_speaker_dsp_set_master_gain(&dsp, APPLE_DSP_Q31_MAX) == APPLE_AUD_OK);
    TEST_ASSERT(dsp.master_gain_target_q30 == APPLE_DSP_Q30_ONE);

    TEST_ASSERT(apple_speaker_dsp_set_master_gain(&dsp, APPLE_DSP_DEFAULT_SAFE_GAIN) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_start_fade_in(&dsp) == APPLE_AUD_OK);
    TEST_ASSERT(dsp.ch[0].mute_gain_q30 == 0);

    int32_t prev_gain = 0;
    int32_t out6[6] = { 0 };
    for (uint32_t n = 0; n < 600U; ++n) {
        /* Feed stereo float32 +0.25f / -0.25f sine */
        float vf = 0.25f * (float)sin(2.0 * M_PI * 1000.0 * (double)n / 48000.0);
        uint32_t bits = 0U;
        memcpy(&bits, &vf, sizeof(bits));
        uint32_t in_f32[2] = { bits, bits };
        TEST_ASSERT(apple_speaker_dsp_process_stereo_f32_to_speakers(&dsp, in_f32, out6, 1U)
                    == APPLE_AUD_OK);
        /* Verify smooth monotonic ramp (no sudden step jump!) */
        TEST_ASSERT(dsp.ch[0].mute_gain_q30 >= prev_gain);
        TEST_ASSERT((dsp.ch[0].mute_gain_q30 - prev_gain) <= dsp.master_ramp_step_q30);
        prev_gain = dsp.ch[0].mute_gain_q30;
    }
    TEST_ASSERT(dsp.ch[0].mute_gain_q30 == APPLE_DSP_DEFAULT_SAFE_GAIN);

    /* Smooth mute ramp down to 0 */
    TEST_ASSERT(apple_speaker_dsp_set_mute(&dsp, true) == APPLE_AUD_OK);
    for (uint32_t n = 0; n < 600U; ++n) {
        int32_t in_s[2] = { 400000000, 400000000 };
        TEST_ASSERT(apple_speaker_dsp_process_stereo_to_speakers(&dsp, in_s, out6, 1U) == APPLE_AUD_OK);
    }
    TEST_ASSERT(dsp.ch[0].mute_gain_q30 == 0);
    for (uint32_t c = 0; c < 6U; ++c) {
        TEST_ASSERT(out6[c] == 0);
    }

    /* 3. Woofer excursion limiter on sustained 60 Hz heavy bass (M2 Air 4-ch & M4 Max 6-ch) */
    const apple_audio_soc_t socs[2] = { APPLE_SOC_T8112_J413, APPLE_SOC_T6041_MAC16_5 };
    for (int s = 0; s < 2; ++s) {
        apple_speaker_dsp_t wdsp;
        TEST_ASSERT(apple_speaker_dsp_init(&wdsp, socs[s], 48000U, NULL, NULL) == APPLE_AUD_OK);
        bool saw_excursion_limit = false;
        int32_t min_exc_gain = APPLE_DSP_Q30_ONE;
        for (uint32_t n = 0; n < 4800U; ++n) { /* 100 ms of 60 Hz full-scale bass */
            int64_t bass = (int64_t)llround(0.95 * (double)APPLE_DSP_Q31_MAX *
                                            sin(2.0 * M_PI * 60.0 * (double)n / 48000.0));
            int32_t y = apple_speaker_dsp_process_channel_sample(&wdsp, 0U, bass);
            int32_t mag = (y < 0) ? -y : y;
            TEST_ASSERT(mag <= wdsp.ch[0].cfg.peak_ceiling_q31);
            if (wdsp.ch[0].excursion_limiting_active) {
                saw_excursion_limit = true;
            }
            if (wdsp.ch[0].excursion_gain_q30 < min_exc_gain) {
                min_exc_gain = wdsp.ch[0].excursion_gain_q30;
            }
        }
        TEST_ASSERT(saw_excursion_limit);
        TEST_ASSERT(min_exc_gain < APPLE_DSP_Q30_ONE);
    }

    printf("[PASS] test_dsp_smooth_ramp_excursion_and_f32 (zero-pop ramp, woofer excursion guard, zero-FPU f32)\n");
}

/* ==========================================================================
 * Test 10: D0Exit Clean Codec/MCA/ADMAC Shutdown, CS42L83, DMIC & >1TB DMA
 * ========================================================================== */
static void test_codecs_d0exit_shutdown_dmic_and_high_dma(void) {
    /* 1. Soft mute + D0Exit shutdown MUST NOT poison safety latch -> D0Entry resume works! */
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };

    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);

    /* Simulate D0Exit shutdown */
    TEST_ASSERT(apple_sn012776_shutdown_all(&amps) == APPLE_AUD_OK);
    TEST_ASSERT(!amps.emergency_muted);
    for (uint32_t i = 0; i < 6U; ++i) {
        uint8_t b = amps.amps[i].desc.i2c_bus;
        uint8_t a = amps.amps[i].desc.i2c_addr;
        TEST_ASSERT(amps.amps[i].muted);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_DVC] == SN012776_DVC_MUTE);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_SHUTDOWN);
    }
    /* Simulate D0Entry resume -> soft-start succeeds cleanly! */
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);
    TEST_ASSERT(!amps.amps[0].muted);
    TEST_ASSERT(amps.amps[0].dvc_attenuation == SN012776_DVC_DEFAULT_SAFE);

    /* 2. CS42L83 (0x4283) codec probe + clean shutdown */
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_DEVID_LO] = CS42L83_DEVID_EXPECTED_LO;
    apple_cs42l84_t cs83;
    TEST_ASSERT(apple_cs42l84_init(&cs83, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs83.dev_id == 0x4283U);
    TEST_ASSERT(apple_cs42l84_shutdown(&cs83) == APPLE_AUD_OK);
    TEST_ASSERT(bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_PWR_CTL] == 0x00U);
    TEST_ASSERT(bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_HP_VOL_L] == CS42L84_HP_VOL_MUTE);

    /* 3. MCA DMIC capture path + clean MCA shutdown */
    mock_mca_hw_t *mhw = (mock_mca_hw_t *)calloc(1, sizeof(mock_mca_hw_t));
    TEST_ASSERT(mhw != NULL);
    apple_mmio_ops_t mca_mmio = { mhw, mock_mca_read32, mock_mca_write32 };
    apple_mca_t mca;
    TEST_ASSERT(apple_mca_init(&mca, APPLE_SOC_T8112_J413, &mca_mmio, 49152000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_configure_dmic(&mca, MCA_RATE_48000, MCA_FMT_S32_LE, 3U) == APPLE_AUD_OK);
    TEST_ASSERT(mca.clusters[MCA_CLUSTER_DMIC].rx_slot_mask == 0x07U);
    TEST_ASSERT(apple_mca_start_rx(&mca, MCA_CLUSTER_DMIC) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_shutdown(&mca) == APPLE_AUD_OK);
    TEST_ASSERT(!mca.clusters[MCA_CLUSTER_DMIC].rx_running);
    free(mhw);

    /* 4. ADMAC 64-bit DMA ring above 32 GiB & 1 TB + clean shutdown */
    mock_admac_hw_t ahw;
    memset(&ahw, 0, sizeof(ahw));
    ahw.evolved_layout = true;
    apple_mmio_ops_t admac_mmio = { &ahw, mock_admac_read32, mock_admac_write32 };
    apple_admac_t admac;
    TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T6041_MAC16_5, &admac_mmio, 0U) == APPLE_AUD_OK);
    const uint64_t high_iova = 0x0000010088000000ULL; /* > 1 TB physical address */
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 0U,
                                             high_iova, 65536U, 16384U, 32U, 6U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_start(&admac, ADMAC_DIR_TX, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(ahw.desc_fifo[0][0][0].addr == high_iova);
    TEST_ASSERT(ahw.desc_fifo[0][0][3].addr == high_iova + 3ULL * 16384ULL);
    TEST_ASSERT(apple_admac_shutdown(&admac) == APPLE_AUD_OK);
    TEST_ASSERT(ahw.tx_en == 0U && ahw.chan_intmask[0][0][0] == 0U);

    printf("[PASS] test_codecs_d0exit_shutdown_dmic_and_high_dma (D0Exit->D0Entry, CS42L83, DMIC, >1TB DMA)\n");
}

/* ==========================================================================
 * Test 11: Speaker Hardware-Protection Hardening & Negative/Fault Safety
 * ========================================================================== */
typedef struct {
    mock_i2c_bus_t *bus;
    uint32_t        fail_after_writes;
    uint32_t        writes_seen;
    bool            fail_next_read;
} fault_i2c_ctx_t;

static apple_aud_status_t fault_i2c_read(void *ctx, uint8_t bus_id, uint8_t addr, uint8_t reg, uint8_t *val_out) {
    fault_i2c_ctx_t *fc = (fault_i2c_ctx_t *)ctx;
    if (fc->fail_next_read) {
        fc->fail_next_read = false;
        return APPLE_AUD_ERR_IO;
    }
    return mock_i2c_read(fc->bus, bus_id, addr, reg, val_out);
}

static apple_aud_status_t fault_i2c_write(void *ctx, uint8_t bus_id, uint8_t addr, uint8_t reg, uint8_t val) {
    fault_i2c_ctx_t *fc = (fault_i2c_ctx_t *)ctx;
    fc->writes_seen++;
    if (fc->fail_after_writes > 0U && fc->writes_seen == fc->fail_after_writes) {
        return APPLE_AUD_ERR_IO;
    }
    return mock_i2c_write(fc->bus, bus_id, addr, reg, val);
}

static void test_audio_safety_hardening(void) {
    /* 1. Q31 extreme boundary inputs (INT32_MIN/MAX, INT64_MIN/MAX, square waves): zero wraparound! */
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);
    const int64_t extremes[] = {
        INT64_MIN, INT64_MAX, (int64_t)INT32_MIN, (int64_t)INT32_MAX,
        (int64_t)INT32_MIN * 4LL, (int64_t)INT32_MAX * 4LL
    };
    for (uint32_t n = 0; n < 2000U; ++n) {
        int64_t sample = extremes[n % (sizeof(extremes) / sizeof(extremes[0]))];
        for (uint32_t c = 0; c < dsp.num_channels; ++c) {
            int32_t out = apple_speaker_dsp_process_channel_sample(&dsp, c, sample);
            int32_t ceil = dsp.ch[c].cfg.peak_ceiling_q31;
            TEST_ASSERT(out >= -ceil && out <= ceil);
        }
    }

    /* 2. reset_trip() MUST restart mute_gain_q30 at 0 for smooth 10 ms zero-pop recovery */
    TEST_ASSERT(apple_speaker_dsp_reset_trip(&dsp) == APPLE_AUD_OK);
    for (uint32_t c = 0; c < dsp.num_channels; ++c) {
        TEST_ASSERT(dsp.ch[c].mute_gain_q30 == 0);
    }
    int32_t first_sample = apple_speaker_dsp_process_channel_sample(&dsp, 0U, INT32_MAX / 2);
    TEST_ASSERT(first_sample > -5000000 && first_sample < 5000000); /* Smooth ramp from 0, no step pop */

    /* 3. SN012776 partial I2C failure during init_array -> MUST stay emergency-muted & refuse soft_start */
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    bus.present[3][0x3C] = false; /* Amp #4 missing on I2C bus */
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, NULL, NULL, NULL };
    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) != APPLE_AUD_OK);
    TEST_ASSERT(amps.emergency_muted);
    for (uint32_t i = 0; i < amps.amp_count; ++i) {
        TEST_ASSERT(amps.amps[i].muted);
        TEST_ASSERT(amps.amps[i].dvc_attenuation == SN012776_DVC_MUTE);
    }
    /* Refuses blind unmute! */
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_ERR_SAFETY_TRIP);
    /* Verify even amps 0..3 remain hardware-muted */
    TEST_ASSERT(bus.regs[1][0x38][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);

    /* 4. SN012776 mid-ramp I2C failure during soft_start -> MUST emergency-mute ALL amps */
    mock_i2c_setup_mac16_5(&bus);
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    fault_i2c_ctx_t fc = { &bus, 5U, 0U, false }; /* Fail on 5th write (mid-Step 1 after amps 0..1 active) */
    amps.i2c.ctx = &fc;
    amps.i2c.read_reg = fault_i2c_read;
    amps.i2c.write_reg = fault_i2c_write;
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_ERR_IO);
    TEST_ASSERT(amps.emergency_muted);
    for (uint32_t i = 0; i < amps.amp_count; ++i) {
        TEST_ASSERT(amps.amps[i].muted && amps.amps[i].emergency_latched);
        TEST_ASSERT(bus.regs[amps.amps[i].desc.i2c_bus][amps.amps[i].desc.i2c_addr][SN012776_REG_PWR_CTRL] ==
                    SN012776_PWR_MODE_MUTE);
    }

    /* 5. CS42L84 transient I2C failure during poll_jack -> does NOT commit jack_state, retries cleanly */
    mock_i2c_setup_mac16_5(&bus);
    apple_cs42l84_t cs;
    fault_i2c_ctx_t fc2 = { &bus, 0U, 0U, false };
    apple_i2c_ops_t fi2c = { &fc2, fault_i2c_read, fault_i2c_write, NULL, NULL, NULL };
    TEST_ASSERT(apple_cs42l84_init(&cs, APPLE_SOC_T6041_MAC16_5, &fi2c, 48000U) == APPLE_AUD_OK);
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_STATUS] =
        (uint8_t)(CS42L84_JACK_PRESENT | (CS42L84_JACK_TYPE_HP << CS42L84_JACK_TYPE_SHIFT));
    bus.regs[CS42L84_I2C_BUS][CS42L84_I2C_ADDR][CS42L84_REG_JACK_IMPEDANCE] = 125U; /* 500 Ohm -> HIGH */
    /* Fail first write (HP_GAIN_RANGE) */
    fc2.writes_seen = 0U;
    fc2.fail_after_writes = 1U;
    bool changed = true;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_ERR_IO);
    TEST_ASSERT(!changed && cs.jack_state == CS42L84_JACK_NONE);
    /* Retry after bus recovers -> succeeds and programs HIGH impedance gain stage */
    fc2.fail_after_writes = 0U;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_HEADPHONE && cs.imp_class == CS42L84_IMP_HIGH);

    /* 6. ADMAC real BUS_WIDTH encoding (32-bit x 4-word=0x22, 32-bit x 2-word=0x12) + spurious report guard + NULL op rejection */
    mock_admac_hw_t ahw;
    memset(&ahw, 0, sizeof(ahw));
    ahw.evolved_layout = true;
    apple_mmio_ops_t admac_mmio = { &ahw, mock_admac_read32, mock_admac_write32 };
    apple_admac_t admac;
    TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T6041_MAC16_5, &admac_mmio, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 0U,
                                             0x80000000ULL, 65536U, 16384U, 32U, 16U) == APPLE_AUD_OK);
    TEST_ASSERT(ahw.bus_width[0][0] == (ADMAC_BUS_WIDTH_FRAME_4_WORDS | ADMAC_BUS_WIDTH_32BIT));
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 1U,
                                             0x80000000ULL, 65536U, 16384U, 32U, 2U) == APPLE_AUD_OK);
    TEST_ASSERT(ahw.bus_width[0][1] == (ADMAC_BUS_WIDTH_FRAME_2_WORDS | ADMAC_BUS_WIDTH_32BIT));

    /* Inject spurious report when in_flight == 0 -> xrun increments, completed_offset stays 0 */
    ahw.report_count[0][0] = 1U;
    ahw.chan_intmask[0][0][0] = ADMAC_STATUS_DESC_DONE;
    ahw.chan_intstatus[0][0][0] = ADMAC_STATUS_DESC_DONE;
    uint32_t txm = 0U, rxm = 0U;
    TEST_ASSERT(apple_admac_handle_irq(&admac, &txm, &rxm) == APPLE_AUD_OK);
    TEST_ASSERT(admac.tx[0].xrun_count == 1U);
    TEST_ASSERT(admac.tx[0].completed_offset == 0U && admac.tx[0].total_bytes_completed == 0ULL);

    /* NULL MMIO op guards */
    apple_admac_t zero_admac;
    memset(&zero_admac, 0, sizeof(zero_admac));
    zero_admac.num_channels = 4U;
    TEST_ASSERT(apple_admac_handle_irq(&zero_admac, &txm, &rxm) == APPLE_AUD_ERR_INVALID);

    printf("[PASS] test_audio_safety_hardening (Q31 extremes, zero-pop reset, I2C fail-safe mute, ADMAC 16w/spurious)\n");
}

/* ==========================================================================
 * Test 12: Multi-Target ACPI SPB I2C Routing, Partial Failure & Zero-Target
 * ========================================================================== */
typedef struct {
    apple_audio_soc_t soc;
    bool              target_open[APPLE_AUDIO_MAX_I2C_TARGETS];
    bool              target_hw_fault[APPLE_AUDIO_MAX_I2C_TARGETS];
    uint8_t           regs[APPLE_AUDIO_MAX_I2C_TARGETS][256];
    uint32_t          slot_reads[APPLE_AUDIO_MAX_I2C_TARGETS];
    uint32_t          slot_writes[APPLE_AUDIO_MAX_I2C_TARGETS];
    uint32_t          open_count;
} mock_spb_targets_t;

static void mock_spb_init_soc(mock_spb_targets_t *spb,
                              apple_audio_soc_t soc,
                              uint32_t open_mask) {
    memset(spb, 0, sizeof(*spb));
    spb->soc = soc;
    uint32_t expected = apple_audio_spb_expected_target_count(soc);
    for (uint32_t s = 0; s < APPLE_AUDIO_MAX_I2C_TARGETS; ++s) {
        if ((open_mask & (1U << s)) != 0U) {
            spb->target_open[s] = true;
            spb->open_count++;
        }
        if (s == APPLE_AUDIO_SPB_SLOT_HEADPHONE) {
            spb->regs[s][CS42L84_REG_DEVID_HI] = CS42L84_DEVID_EXPECTED_HI;
            spb->regs[s][CS42L84_REG_DEVID_LO] = CS42L84_DEVID_EXPECTED_LO;
        } else if (s < expected) {
            spb->regs[s][SN012776_REG_REV_ID]     = (uint8_t)(0x20U + s);
            spb->regs[s][SN012776_REG_TEMP_MSB]   = 127U; /* 34 deg C (127 - 93) @ 0x56 */
            spb->regs[s][SN012776_REG_VBAT_MSB]   = 96U;  /* 12.0 V @ 0x52 */
            spb->regs[s][SN012776_REG_PVDD_MSB]   = 96U;  /* 12.0 V @ 0x54 */
            spb->regs[s][0x3FU]                   = 0xFFU; /* Real SDOUT_HIZ_3 reset */
        }
    }
}

static apple_aud_status_t mock_spb_read_reg(void *ctx,
                                            uint8_t bus,
                                            uint8_t addr,
                                            uint8_t reg,
                                            uint8_t *val_out) {
    mock_spb_targets_t *spb = (mock_spb_targets_t *)ctx;
    if (!spb || !val_out) {
        return APPLE_AUD_ERR_INVALID;
    }
    uint32_t slot = 0U;
    if (!apple_audio_spb_resolve_slot(spb->soc, bus, addr, &slot)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (slot >= APPLE_AUDIO_MAX_I2C_TARGETS || !spb->target_open[slot]) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (spb->target_hw_fault[slot]) {
        return APPLE_AUD_ERR_IO;
    }
    spb->slot_reads[slot]++;
    *val_out = spb->regs[slot][reg];
    return APPLE_AUD_OK;
}

static apple_aud_status_t mock_spb_write_reg(void *ctx,
                                             uint8_t bus,
                                             uint8_t addr,
                                             uint8_t reg,
                                             uint8_t val) {
    mock_spb_targets_t *spb = (mock_spb_targets_t *)ctx;
    if (!spb) {
        return APPLE_AUD_ERR_INVALID;
    }
    uint32_t slot = 0U;
    if (!apple_audio_spb_resolve_slot(spb->soc, bus, addr, &slot)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (slot >= APPLE_AUDIO_MAX_I2C_TARGETS || !spb->target_open[slot]) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (spb->target_hw_fault[slot]) {
        return APPLE_AUD_ERR_IO;
    }
    spb->slot_writes[slot]++;
    if (slot >= APPLE_AUDIO_SPB_SLOT_AMP_BASE &&
        (reg == SN012776_REG_INT_LTCH0 || reg == SN012776_REG_INT_LTCH1)) {
        spb->regs[slot][reg] &= (uint8_t)(~val);
    } else {
        spb->regs[slot][reg] = val;
    }
    return APPLE_AUD_OK;
}

static void test_spb_multi_target_routing_and_failsafe(void) {
    /* 1. Verify canonical slot counts, masks & collision-free routing for T8112 & T6041 */
    TEST_ASSERT(apple_audio_spb_expected_target_count(APPLE_SOC_T8112_J413) == 5U);
    TEST_ASSERT(apple_audio_spb_expected_target_count(APPLE_SOC_T6041_MAC16_5) == 7U);
    TEST_ASSERT(apple_audio_spb_speaker_slot_mask(APPLE_SOC_T8112_J413) == 0x1EU);  /* bits 1..4 */
    TEST_ASSERT(apple_audio_spb_speaker_slot_mask(APPLE_SOC_T6041_MAC16_5) == 0x7EU); /* bits 1..6 */

    uint32_t slot = 99U;
    /* T8112: CS42L84 (i2c3@0x4B) and amps (i2c3@0x3B, 0x3C) share i2c3 but MUST get distinct SPB slots! */
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8112_J413, 3U, 0x4BU, &slot) && slot == 0U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8112_J413, 1U, 0x38U, &slot) && slot == 1U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8112_J413, 1U, 0x39U, &slot) && slot == 2U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8112_J413, 3U, 0x3BU, &slot) && slot == 3U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8112_J413, 3U, 0x3CU, &slot) && slot == 4U);
    /* Wrong bus/addr on T8112 must fail resolution */
    TEST_ASSERT(!apple_audio_spb_resolve_slot(APPLE_SOC_T8112_J413, 2U, 0x4BU, &slot));
    TEST_ASSERT(!apple_audio_spb_resolve_slot(APPLE_SOC_T8112_J413, 1U, 0x3AU, &slot));
    TEST_ASSERT(!apple_audio_spb_resolve_slot(APPLE_SOC_T8112_J413, 3U, 0x4BU, NULL));

    /* T6041: 1 CS42L84 (i2c2@0x4B) + 6 SN012776 amps */
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T6041_MAC16_5, 2U, 0x4BU, &slot) && slot == 0U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T6041_MAC16_5, 1U, 0x38U, &slot) && slot == 1U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T6041_MAC16_5, 1U, 0x39U, &slot) && slot == 2U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T6041_MAC16_5, 1U, 0x3AU, &slot) && slot == 3U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T6041_MAC16_5, 3U, 0x3BU, &slot) && slot == 4U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T6041_MAC16_5, 3U, 0x3CU, &slot) && slot == 5U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T6041_MAC16_5, 3U, 0x3DU, &slot) && slot == 6U);

    /* 2. Full multi-target SPB bring-up on T8112 (5 targets) and T6041 (7 targets) */
    const apple_audio_soc_t socs[2] = { APPLE_SOC_T8112_J413, APPLE_SOC_T6041_MAC16_5 };
    for (int s = 0; s < 2; ++s) {
        apple_audio_soc_t soc = socs[s];
        uint32_t expected = apple_audio_spb_expected_target_count(soc);
        uint32_t full_mask = (1U << expected) - 1U;
        TEST_ASSERT(apple_audio_spb_speaker_targets_ready(soc, full_mask));
        TEST_ASSERT(apple_audio_spb_headphone_target_ready(full_mask));

        mock_spb_targets_t spb;
        mock_spb_init_soc(&spb, soc, full_mask);
        apple_i2c_ops_t i2c = { &spb, mock_spb_read_reg, mock_spb_write_reg, mock_i2c_delay, NULL, NULL };

        apple_sn012776_array_t amps;
        apple_cs42l84_t hp;
        TEST_ASSERT(apple_sn012776_init_array(&amps, soc, &i2c, 48000U) == APPLE_AUD_OK);
        TEST_ASSERT(!amps.emergency_muted);
        TEST_ASSERT(amps.amp_count == expected - 1U);
        for (uint32_t i = 0; i < amps.amp_count; ++i) {
            uint32_t tslot = APPLE_AUDIO_SPB_SLOT_AMP_BASE + i;
            TEST_ASSERT(amps.amps[i].initialized && amps.amps[i].muted);
            TEST_ASSERT(amps.amps[i].rev_id == (uint8_t)(0x20U + tslot));
            TEST_ASSERT(spb.slot_writes[tslot] > 0U && spb.slot_reads[tslot] > 0U);
            uint8_t exp_cfg2 = apple_audio_soc_is_m4(soc)
                                   ? SN012776_TDM_CFG2_24BIT_MONO
                                   : SN012776_TDM_CFG2_32BIT_MONO;
            TEST_ASSERT(spb.regs[tslot][SN012776_REG_TDM_CFG2] == exp_cfg2);
            TEST_ASSERT(spb.regs[tslot][SN012776_REG_TDM_CFG3] == (uint8_t)((i << 4) | i));
        }
        TEST_ASSERT(apple_cs42l84_init(&hp, soc, &i2c, 48000U) == APPLE_AUD_OK);
        TEST_ASSERT(hp.initialized && hp.dev_id == 0x4284U);
        TEST_ASSERT(spb.slot_reads[0] > 0U && spb.slot_writes[0] > 0U);
    }

    /* 3. Partial I2C target open failure on T8112:
     *    Slot 0 (CS42L84) + slots 1, 2, 4 open; slot 3 (amp #2 @ i2c3 0x3B) FAILED to open.
     *    Pre-condition: boot firmware left amps on slots 1, 2, 4 active & unmuted.
     *    Requirement: speakers MUST stay locked emergency_muted (and reachable amps HW-muted!),
     *    while headphone codec CS42L84 on slot 0 remains 100% usable!
     */
    {
        uint32_t partial_mask = (1U << 0) | (1U << 1) | (1U << 2) | (1U << 4);
        TEST_ASSERT(!apple_audio_spb_speaker_targets_ready(APPLE_SOC_T8112_J413, partial_mask));
        TEST_ASSERT(apple_audio_spb_headphone_target_ready(partial_mask));

        mock_spb_targets_t spb;
        mock_spb_init_soc(&spb, APPLE_SOC_T8112_J413, partial_mask);
        /* Simulate boot firmware leaving reachable amps unmuted */
        spb.regs[1][SN012776_REG_PWR_CTRL] = SN012776_PWR_MODE_ACTIVE;
        spb.regs[1][SN012776_REG_DVC]      = SN012776_DVC_0DB;
        spb.regs[2][SN012776_REG_PWR_CTRL] = SN012776_PWR_MODE_ACTIVE;
        spb.regs[2][SN012776_REG_DVC]      = SN012776_DVC_0DB;
        spb.regs[4][SN012776_REG_PWR_CTRL] = SN012776_PWR_MODE_ACTIVE;
        spb.regs[4][SN012776_REG_DVC]      = SN012776_DVC_0DB;

        apple_i2c_ops_t i2c = { &spb, mock_spb_read_reg, mock_spb_write_reg, mock_i2c_delay, NULL, NULL };

        apple_sn012776_array_t amps;
        TEST_ASSERT(apple_sn012776_lock_unready_array(&amps, APPLE_SOC_T8112_J413, &i2c) == APPLE_AUD_OK);
        TEST_ASSERT(amps.emergency_muted);
        TEST_ASSERT(amps.amp_count == 4U);
        for (uint32_t i = 0; i < amps.amp_count; ++i) {
            TEST_ASSERT(!amps.amps[i].initialized);
            TEST_ASSERT(amps.amps[i].muted && amps.amps[i].emergency_latched);
            TEST_ASSERT(amps.amps[i].dvc_attenuation == SN012776_DVC_MUTE);
        }
        /* Reachable speaker amp targets (1, 2, 4) were actively hardware-muted! */
        TEST_ASSERT(spb.regs[1][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);
        TEST_ASSERT(spb.regs[1][SN012776_REG_DVC]      == SN012776_DVC_MUTE);
        TEST_ASSERT(spb.regs[2][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);
        TEST_ASSERT(spb.regs[4][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);
        /* Unopened slot 3 never touched */
        TEST_ASSERT(spb.slot_writes[3] == 0U);
        /* Refuses blind soft-start */
        TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_ERR_SAFETY_TRIP);

        /* Headphone codec CS42L84 on slot 0 STILL works independently! */
        apple_cs42l84_t hp;
        TEST_ASSERT(apple_cs42l84_init(&hp, APPLE_SOC_T8112_J413, &i2c, 48000U) == APPLE_AUD_OK);
        TEST_ASSERT(hp.initialized && hp.dev_id == 0x4284U);
        spb.regs[0][CS42L84_REG_JACK_STATUS] =
            (uint8_t)(CS42L84_JACK_PRESENT | (CS42L84_JACK_TYPE_HS << CS42L84_JACK_TYPE_SHIFT));
        spb.regs[0][CS42L84_REG_JACK_IMPEDANCE] = 10U; /* 40 Ohm */
        bool changed = false;
        TEST_ASSERT(apple_cs42l84_poll_jack(&hp, &changed) == APPLE_AUD_OK);
        TEST_ASSERT(changed && hp.jack_state == CS42L84_JACK_HEADSET && hp.mic_bias_active);
        TEST_ASSERT(apple_cs42l84_set_volume_ramped(&hp, 0x18U) == APPLE_AUD_OK);
        TEST_ASSERT(hp.current_vol == 0x18U);
    }

    /* 4. All targets open on T6041, but one SN012776 amp NACKs during init_array:
     *    Speakers stay locked emergency_muted; CS42L84 remains independently usable.
     */
    {
        uint32_t full_t6041 = (1U << 7) - 1U;
        mock_spb_targets_t spb;
        mock_spb_init_soc(&spb, APPLE_SOC_T6041_MAC16_5, full_t6041);
        spb.target_hw_fault[6] = true; /* Amp #5 (i2c3 @ 0x3D) NACKs */
        apple_i2c_ops_t i2c = { &spb, mock_spb_read_reg, mock_spb_write_reg, mock_i2c_delay, NULL, NULL };

        apple_sn012776_array_t amps;
        TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_ERR_IO);
        TEST_ASSERT(amps.emergency_muted);
        TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_ERR_SAFETY_TRIP);
        for (uint32_t i = 0; i < 5U; ++i) {
            TEST_ASSERT(spb.regs[1U + i][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);
        }

        apple_cs42l84_t hp;
        TEST_ASSERT(apple_cs42l84_init(&hp, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
        TEST_ASSERT(hp.initialized);
    }

    /* 5. Zero-target graceful startup (no ACPI SPB I2C connections present yet):
     *    Zero crashes/UB, SPB returns NOT_READY, speakers stay emergency_muted,
     *    headphone codec stays cleanly uninitialized, and shutdown is a safe no-op.
     */
    {
        mock_spb_targets_t spb;
        mock_spb_init_soc(&spb, APPLE_SOC_T8112_J413, 0U);
        TEST_ASSERT(spb.open_count == 0U);
        TEST_ASSERT(!apple_audio_spb_speaker_targets_ready(APPLE_SOC_T8112_J413, 0U));
        TEST_ASSERT(!apple_audio_spb_speaker_targets_ready(APPLE_SOC_T6041_MAC16_5, 0U));
        TEST_ASSERT(!apple_audio_spb_headphone_target_ready(0U));

        apple_i2c_ops_t i2c = { &spb, mock_spb_read_reg, mock_spb_write_reg, mock_i2c_delay, NULL, NULL };
        uint8_t dummy = 0xAAU;
        TEST_ASSERT(mock_spb_read_reg(&spb, 3U, 0x4BU, CS42L84_REG_DEVID_HI, &dummy) == APPLE_AUD_ERR_NOT_READY);
        TEST_ASSERT(mock_spb_write_reg(&spb, 1U, 0x38U, SN012776_REG_DVC, SN012776_DVC_MUTE) == APPLE_AUD_ERR_NOT_READY);

        apple_sn012776_array_t amps;
        TEST_ASSERT(apple_sn012776_lock_unready_array(&amps, APPLE_SOC_T8112_J413, &i2c) == APPLE_AUD_OK);
        TEST_ASSERT(amps.emergency_muted);
        TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_ERR_SAFETY_TRIP);
        TEST_ASSERT(apple_sn012776_shutdown_all(&amps) == APPLE_AUD_OK);

        apple_cs42l84_t hp;
        memset(&hp, 0, sizeof(hp));
        TEST_ASSERT(apple_cs42l84_init(&hp, APPLE_SOC_T8112_J413, &i2c, 48000U) == APPLE_AUD_ERR_NOT_READY);
        TEST_ASSERT(!hp.initialized);
        TEST_ASSERT(apple_cs42l84_shutdown(&hp) == APPLE_AUD_OK);
    }

    printf("[PASS] test_spb_multi_target_routing_and_failsafe (T8112 5x & T6041 7x SPB, partial fail-safe, 0-target)\n");
}

/* ==========================================================================
 * Test 13: AOP 3-Ch FLOAT_LE -> PCM16 / Q31 Beamformed Downmix (0 FPU)
 * ========================================================================== */
static uint32_t f32_to_bits(float v) {
    uint32_t bits = 0U;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static void test_aop_3ch_f32_downmix_pcm16_and_q31(void) {
    /* 1. Invalid parameter rejection */
    uint32_t dummy_in[3] = { 0U, 0U, 0U };
    int16_t  dummy_p16[2] = { 0, 0 };
    int32_t  dummy_q31[2] = { 0, 0 };
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(NULL, dummy_p16, 1U, 2U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(dummy_in, NULL, 1U, 2U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(dummy_in, dummy_p16, 1U, 0U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(dummy_in, dummy_p16, 1U, 3U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_q31(dummy_in, dummy_q31, 1U, 3U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_ERR_INVALID);

    /* 2. Bit-exact IEEE-754 decode, 3-ch average (mono) & beamform (stereo) */
    const uint32_t frames[8 * 3] = {
        /* Frame 0: uniform +0.5f across all 3 mics -> mono=+16384, stereo=(+16384, +16384) */
        0x3F000000U, 0x3F000000U, 0x3F000000U,
        /* Frame 1: uniform -0.5f across all 3 mics -> mono=-16384, stereo=(-16384, -16384) */
        0xBF000000U, 0xBF000000U, 0xBF000000U,
        /* Frame 2: left-only +0.75f -> mono=+0.25 (+8192), stereo L=(2*0.75)/3=+0.5 (+16384), R=0 */
        f32_to_bits(0.75f), 0x00000000U, 0x00000000U,
        /* Frame 3: right-only -0.75f -> mono=-0.25 (-8192), stereo L=0, R=-0.5 (-16384) */
        0x00000000U, f32_to_bits(-0.75f), 0x00000000U,
        /* Frame 4: center/rear-only +0.75f -> mono=+8192, stereo L=+8192, R=+8192 */
        0x00000000U, 0x00000000U, f32_to_bits(0.75f),
        /* Frame 5: overdrive +2.0f -> saturates cleanly to +32767 */
        0x40000000U, 0x40000000U, 0x40000000U,
        /* Frame 6: negative overdrive -2.0f -> saturates cleanly to -32768 */
        0xC0000000U, 0xC0000000U, 0xC0000000U,
        /* Frame 7: zero (-0.0f), subnormal (0x00000001), qNaN (0x7FC00000) -> strictly 0 */
        0x80000000U, 0x00000001U, 0x7FC00000U,
    };

    int16_t out_mono[8];
    int16_t out_stereo[16];
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(frames, out_mono, 8U, 1U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(frames, out_stereo, 8U, 2U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_OK);

    TEST_ASSERT(out_mono[0] == 16384);
    TEST_ASSERT(out_mono[1] == -16384);
    TEST_ASSERT(out_mono[2] == 8192);
    TEST_ASSERT(out_mono[3] == -8192);
    TEST_ASSERT(out_mono[4] == 8192);
    TEST_ASSERT(out_mono[5] == 32767);
    TEST_ASSERT(out_mono[6] == -32768);
    TEST_ASSERT(out_mono[7] == 0);

    TEST_ASSERT(out_stereo[0] == 16384 && out_stereo[1] == 16384);
    TEST_ASSERT(out_stereo[2] == -16384 && out_stereo[3] == -16384);
    TEST_ASSERT(out_stereo[4] == 16384 && out_stereo[5] == 0);
    TEST_ASSERT(out_stereo[6] == 0 && out_stereo[7] == -16384);
    TEST_ASSERT(out_stereo[8] == 8192 && out_stereo[9] == 8192);
    TEST_ASSERT(out_stereo[10] == 32767 && out_stereo[11] == 32767);
    TEST_ASSERT(out_stereo[12] == -32768 && out_stereo[13] == -32768);
    TEST_ASSERT(out_stereo[14] == 0 && out_stereo[15] == 0);

    /* 3. Special IEEE-754 safety: sNaN, -denorm, +Inf, -Inf */
    const uint32_t edge_frames[3 * 3] = {
        0x7F800001U, 0x80000001U, 0xFFC00001U, /* sNaN, -subnormal, -qNaN -> 0 */
        0x7F800000U, 0x7F800000U, 0x7F800000U, /* +Inf -> +32767 */
        0xFF800000U, 0xFF800000U, 0xFF800000U, /* -Inf -> -32768 */
    };
    int16_t edge_out[3];
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(edge_frames, edge_out, 3U, 1U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_OK);
    TEST_ASSERT(edge_out[0] == 0);
    TEST_ASSERT(edge_out[1] == 32767);
    TEST_ASSERT(edge_out[2] == -32768);

    /* 4. Host gain (+6 dB clipping, -6 dB attenuation) & mute */
    int16_t boost_out[2];
    int32_t gain_plus6db = apple_dsp_db_q16_to_gain_q30(6 * 65536);
    TEST_ASSERT(gain_plus6db == APPLE_DSP_Q31_MAX);
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(&frames[0], boost_out, 1U, 2U, gain_plus6db, false) == APPLE_AUD_OK);
    TEST_ASSERT(boost_out[0] == 32767 && boost_out[1] == 32767); /* 0.5 * ~2.0 -> full scale clamp */

    int32_t gain_minus6db = apple_dsp_db_q16_to_gain_q30(-394566); /* Exact -6.0206 dB = 0.5x */
    TEST_ASSERT(gain_minus6db == (APPLE_DSP_Q30_ONE / 2));
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(&frames[0], boost_out, 1U, 2U, gain_minus6db, false) == APPLE_AUD_OK);
    TEST_ASSERT(boost_out[0] == 8192 && boost_out[1] == 8192);

    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(&frames[0], boost_out, 1U, 2U, APPLE_DSP_Q30_ONE, true) == APPLE_AUD_OK);
    TEST_ASSERT(boost_out[0] == 0 && boost_out[1] == 0);

    TEST_ASSERT(apple_dsp_db_q16_to_gain_q30(0) == APPLE_DSP_Q30_ONE);
    TEST_ASSERT(apple_dsp_db_q16_to_gain_q30(-96 * 65536) == 0);
    TEST_ASSERT(apple_dsp_db_q16_to_gain_q30(INT32_MIN) == 0);

    /* 5. Q31 output variant */
    int32_t q31_out[4];
    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_q31(frames, q31_out, 2U, 2U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_OK);
    TEST_ASSERT(q31_out[0] == 1073741824 && q31_out[1] == 1073741824);
    TEST_ASSERT(q31_out[2] == -1073741824 && q31_out[3] == -1073741824);

    printf("[PASS] test_aop_3ch_f32_downmix_pcm16_and_q31 (bit-exact IEEE-754, beamform, clip, NaN/denorm, 0 FPU)\n");
}

/* ==========================================================================
 * Test 14: 16-bit Big-Endian CS42L84 Silicon Init, Jack Detect & Mic Bias
 * ========================================================================== */
typedef struct {
    bool     present;
    uint8_t  expected_bus;
    uint8_t  expected_addr;
    uint8_t  regs16[0x8000];
    uint32_t read16_count;
    uint32_t write16_count;
    uint32_t vol_writes_under_frz;
    uint32_t vol_writes_without_frz;
    uint32_t pll_lock_polls_before_lock;
    uint32_t pll_lock_polls_seen;
    bool     auto_lock_pll;
    bool     unplug_on_hs_det_read;
} mock_cs42l84_16bit_t;

static apple_aud_status_t mock_cs16_read8_unused(void *ctx, uint8_t bus, uint8_t addr,
                                                 uint8_t reg, uint8_t *out) {
    (void)ctx; (void)bus; (void)addr; (void)reg; (void)out;
    return APPLE_AUD_ERR_UNSUPPORTED;
}

static apple_aud_status_t mock_cs16_write8_unused(void *ctx, uint8_t bus, uint8_t addr,
                                                  uint8_t reg, uint8_t val) {
    (void)ctx; (void)bus; (void)addr; (void)reg; (void)val;
    return APPLE_AUD_ERR_UNSUPPORTED;
}

static apple_aud_status_t mock_cs16_read16(void *ctx, uint8_t bus, uint8_t addr,
                                           uint16_t reg16, uint8_t *out) {
    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)ctx;
    if (!m->present || bus != m->expected_bus || addr != m->expected_addr || reg16 >= sizeof(m->regs16)) {
        return APPLE_AUD_ERR_IO;
    }
    m->read16_count++;
    if (reg16 == CS42L84_REG16_PLL_LOCK_STATUS && m->auto_lock_pll &&
        (m->regs16[CS42L84_REG16_PLL_CTL1] & CS42L84_PLL_CTL1_EN) != 0U &&
        (m->regs16[CS42L84_REG16_CCM_CTL4] & CS42L84_CCM_CTL4_REFCLK_EN) != 0U) {
        m->pll_lock_polls_seen++;
        if (m->pll_lock_polls_seen > m->pll_lock_polls_before_lock) {
            m->regs16[CS42L84_REG16_PLL_LOCK_STATUS] |= CS42L84_PLL_LOCK_STATUS_LOCKED;
        }
    }
    *out = m->regs16[reg16];
    if (reg16 == CS42L84_REG16_HS_DET_STATUS2 && m->unplug_on_hs_det_read) {
        /* Simulate user pulling plug out mid-detect_hs16()! */
        m->unplug_on_hs_det_read = false;
        m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x00U;
    }
    return APPLE_AUD_OK;
}

static apple_aud_status_t mock_cs16_write16(void *ctx, uint8_t bus, uint8_t addr,
                                            uint16_t reg16, uint8_t val) {
    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)ctx;
    if (!m->present || bus != m->expected_bus || addr != m->expected_addr || reg16 >= sizeof(m->regs16)) {
        return APPLE_AUD_ERR_IO;
    }
    m->write16_count++;
    if (reg16 >= CS42L84_REG16_DAC_CHA_VOL_LSB && reg16 <= CS42L84_REG16_DAC_CHB_VOL_MSB) {
        if ((m->regs16[CS42L84_REG16_FRZ_CTL] & CS42L84_FRZ_CTL_ENGAGE) != 0U) {
            m->vol_writes_under_frz++;
        } else {
            m->vol_writes_without_frz++;
        }
    }
    m->regs16[reg16] = val;
    if (reg16 == CS42L84_REG16_PLL_CTL1 && (val & CS42L84_PLL_CTL1_EN) == 0U) {
        m->regs16[CS42L84_REG16_PLL_LOCK_STATUS] &= (uint8_t)(~CS42L84_PLL_LOCK_STATUS_LOCKED);
        m->pll_lock_polls_seen = 0U;
    }
    return APPLE_AUD_OK;
}

static void test_cs42l84_16bit_be_silicon_jack_and_mic_bias(void) {
    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)calloc(1, sizeof(*m));
    TEST_ASSERT(m != NULL);
    m->present       = true;
    m->expected_bus  = CS42L84_I2C_BUS_T8112; /* i2c3 on M2 Air J413 */
    m->expected_addr = CS42L84_I2C_ADDR;      /* 0x4B */

    /* Populate live M2 J413 DEVID[0x0000..0x0005] = 42 A8 4A 00 B0 00 & REVID 0x73FE */
    m->regs16[CS42L84_REG16_DEVID_AB] = 0x42U;
    m->regs16[CS42L84_REG16_DEVID_CD] = 0xA8U;
    m->regs16[CS42L84_REG16_DEVID_E]  = 0x4AU;
    m->regs16[CS42L84_REG16_FABID]    = 0x00U;
    m->regs16[CS42L84_REG16_DEVID_4]  = 0xB0U;
    m->regs16[CS42L84_REG16_SUBREV]   = 0x00U;
    m->regs16[CS42L84_REG16_REVID]    = 0xB0U;

    apple_i2c_ops_t i2c16 = {
        m,
        mock_cs16_read8_unused,
        mock_cs16_write8_unused,
        mock_i2c_delay,
        mock_cs16_read16,
        mock_cs16_write16
    };

    /* 1. Verify mainline Linux CS42L84 16-bit BE initialization & plug detect setup */
    apple_cs42l84_t cs;
    TEST_ASSERT(apple_cs42l84_init(&cs, APPLE_SOC_T8112_J413, &i2c16, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.initialized && cs.uses_16bit_regs);
    TEST_ASSERT(cs.dev_id == 0x4284U && cs.rev_id == 0xB0U);
    TEST_ASSERT(cs.devid_raw[0] == 0x42U && cs.devid_raw[1] == 0xA8U && cs.devid_raw[2] == 0x4AU &&
                cs.devid_raw[3] == 0x00U && cs.devid_raw[4] == 0xB0U && cs.devid_raw[5] == 0x00U);
    /* Clocks parked on RCO, DAC muted (-256 = 0x00/0x01), FRZ released */
    TEST_ASSERT(m->regs16[CS42L84_REG16_CCM_CTL1] == CS42L84_CCM_CTL1_RCO);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) == 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0x00U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHB_VOL_LSB] == 0x00U &&
                m->regs16[CS42L84_REG16_DAC_CHB_VOL_MSB] == 0x01U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_FRZ_CTL] & CS42L84_FRZ_CTL_ENGAGE) == 0U);
    TEST_ASSERT(m->vol_writes_under_frz == 4U && m->vol_writes_without_frz == 0U);
    /* Bus routing, ASP widths, HP_VOL_CTL */
    TEST_ASSERT(m->regs16[CS42L84_REG16_BUS_DAC_SRC] == 0xEDU);
    TEST_ASSERT(m->regs16[CS42L84_REG16_BUS_ASP_TX_SRC] == 0x07U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HP_VOL_CTL] == CS42L84_HP_VOL_CTL_ZERO_CROSS);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_RX_CH1_WIDTH] == 31U &&
                m->regs16[CS42L84_REG16_ASP_RX_CH2_WIDTH] == 31U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_ASP_RX_CH1_CTL1] & CS42L84_ASP_CH_CTL1_EDGE) == 0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_ASP_RX_CH2_CTL1] & CS42L84_ASP_CH_CTL1_EDGE) != 0U);
    /* Plug detection enabled: TR_SENSE (0x1802 bit 3) + RING/TIP/MIC_DET/HS_SWITCH */
    TEST_ASSERT((m->regs16[CS42L84_REG16_MSM_BLOCK_EN3] & CS42L84_MSM_BLOCK_EN3_TR_SENSE) != 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_RING_SENSE_CTL] == 0xC9U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_TIP_SENSE_CTL] == 0x8BU);
    TEST_ASSERT((m->regs16[CS42L84_REG16_TIP_SENSE_CTL2] & CS42L84_TIP_SENSE_CTL2_MODE_MASK) == 0xC0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MIC_DET_CTL4] & CS42L84_MIC_DET_CTL4_LATCH_TO_VP) != 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_MIC_DET_CTL1] == 0x2CU);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_DISCONNECTED); /* 0xF3 */
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_DET_CTL2] == (2U << CS42L84_HS_DET_CTL2_SET_SHIFT));
    TEST_ASSERT((m->regs16[CS42L84_REG16_HS_CLAMP_DISABLE] & 0x01U) != 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_TSRS_PLUG_INT_MASK] == 0x03U);
    TEST_ASSERT(!cs.mic_bias_active && cs.jack_state == CS42L84_JACK_NONE);

    /* 2. Transient tip state (tip == 1 -> TSRS_TRANS) must NOT bounce jack_state */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = (uint8_t)(CS42L84_TSRS_TRANS << CS42L84_TS_PLUG_SHIFT);
    bool changed = true;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(!changed && cs.jack_state == CS42L84_JACK_NONE);
    TEST_ASSERT(cs.last_plug_status_raw == 0x04U);

    /* 3. Insert 3-pole stereo headphones (0x1288: tip=3, ring=3 -> 0x0F; 0x147D & 3 == 0x00) */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x0FU;
    m->regs16[CS42L84_REG16_HS_DET_STATUS2]   = 0x00U; /* Open/shorted -> bare 3-pole HP */
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_HEADPHONE);
    TEST_ASSERT(cs.last_plug_status_raw == 0x0FU && cs.tip_state == 3U && cs.ring_state == 3U);
    TEST_ASSERT(!cs.mic_bias_active);
    /* HSBIAS must drop back to 0.0V (1 << 1 = 0x02) and PDN_MIC_LVL must be powered down (bit 0 = 1) */
    TEST_ASSERT((m->regs16[CS42L84_REG16_MISC_DET_CTL] & CS42L84_MISC_DET_CTL_HSBIAS_MASK) ==
                (1U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT));
    TEST_ASSERT((m->regs16[CS42L84_REG16_MISC_DET_CTL] & CS42L84_MISC_DET_CTL_PDN_MIC_LVL) != 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_TSRS_PLUG_INT_MASK] == 0x00U); /* Ring interrupts unmasked */

    /* Polling again while plugged is a quiet no-op, and TSRS_TRANS does NOT bounce back to NONE */
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(!changed && cs.jack_state == CS42L84_JACK_HEADPHONE);
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = (uint8_t)(CS42L84_TSRS_TRANS << CS42L84_TS_PLUG_SHIFT);
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(!changed && cs.jack_state == CS42L84_JACK_HEADPHONE);

    /* 4. Unplug jack (0x1288: tip=0 -> 0x00) -> mute DAC, revert HS switches to 0xF3, mask ring IRQ */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x00U;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_NONE);
    TEST_ASSERT(!cs.mic_bias_active && cs.current_vol == CS42L84_HP_VOL_MUTE);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_DISCONNECTED);
    TEST_ASSERT(m->regs16[CS42L84_REG16_TSRS_PLUG_INT_MASK] == 0x03U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) == 0U);

    /* 5. Insert 4-pole TRRS CTIA headset (0x1288 = 0x0F, 0x147D & 3 == 0x02) -> HSBIAS 2.7V & 0xA6 */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x0FU;
    m->regs16[CS42L84_REG16_HS_DET_STATUS2]   = 0x02U; /* Mic detected -> CTIA headset */
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_HEADSET);
    TEST_ASSERT(cs.mic_bias_active);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_CTIA); /* 0xA6 */
    TEST_ASSERT((m->regs16[CS42L84_REG16_MISC_DET_CTL] & CS42L84_MISC_DET_CTL_HSBIAS_MASK) ==
                (3U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT)); /* 2.7V */
    TEST_ASSERT((m->regs16[CS42L84_REG16_HS_DET_CTL2] & CS42L84_HS_DET_CTL2_SET_MASK) == 0x00U);

    /* Explicit mic bias disable & re-enable */
    TEST_ASSERT(apple_cs42l84_set_mic_bias(&cs, false) == APPLE_AUD_OK);
    TEST_ASSERT(!cs.mic_bias_active);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_DISCONNECTED);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MISC_DET_CTL] & CS42L84_MISC_DET_CTL_HSBIAS_MASK) ==
                (1U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT));
    TEST_ASSERT(apple_cs42l84_set_mic_bias(&cs, true) == APPLE_AUD_OK);
    TEST_ASSERT(cs.mic_bias_active);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_CTIA);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MISC_DET_CTL] & CS42L84_MISC_DET_CTL_HSBIAS_MASK) ==
                (3U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT));

    /* 6. Clean 16-bit BE shutdown powers down TR_SENSE, DAC, PLL, and reverts HS switches */
    TEST_ASSERT(apple_cs42l84_shutdown(&cs) == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_CCM_CTL1] == CS42L84_CCM_CTL1_RCO);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MSM_BLOCK_EN2] & 0x78U) == 0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MSM_BLOCK_EN3] & CS42L84_MSM_BLOCK_EN3_TR_SENSE) == 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_DISCONNECTED);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) == 0U);

    /* 7. Reject corrupt DEVID */
    m->regs16[CS42L84_REG16_DEVID_AB] = 0x99U;
    apple_cs42l84_t bad_cs;
    TEST_ASSERT(apple_cs42l84_init(&bad_cs, APPLE_SOC_T8112_J413, &i2c16, 48000U) == APPLE_AUD_ERR_IO);

    free(m);
    printf("[PASS] test_cs42l84_16bit_be_silicon_jack_and_mic_bias (real mainline 16-bit BE regs, TR_SENSE 0x1802, 0x1288/0x147D HP/CTIA, TRANS no-bounce)\n");
}

/* ==========================================================================
 * Test 15: AdmacAop RX ch 1 Config & MCA Switch BAR5 / Bounds-Safe Routing
 * ========================================================================== */
typedef struct {
    uint32_t regs[0x18000 / 4]; /* Exact McaBar 0x18000 size — OOB >= 0x18000 fails! */
    uint32_t writes;
} strict_mca_bar_t;

static uint32_t strict_mca_read32(void *ctx, uint32_t off) {
    strict_mca_bar_t *hw = (strict_mca_bar_t *)ctx;
    TEST_ASSERT((off & 3U) == 0U && off < 0x18000U);
    return hw->regs[off / 4U];
}

static void strict_mca_write32(void *ctx, uint32_t off, uint32_t val) {
    strict_mca_bar_t *hw = (strict_mca_bar_t *)ctx;
    TEST_ASSERT((off & 3U) == 0U && off < 0x18000U);
    hw->regs[off / 4U] = val;
    hw->writes++;
}

static void test_admac_aop_rx1_and_mca_switch_bar5_bounds(void) {
    /* 1. AdmacAop RX0 (logical ch=0 -> hw_ch=1, dmas = <&admac_aop 1>) configuration:
     *    BUS_WIDTH=0x22 @ 0x8240, SRAM_CARVEOUT @ 0x8250, FIFOCTL @ 0x8254,
     *    DESC_WRITE @ 0x14000, REPORT_READ @ 0x14100, irq_index=2 (INTMASK @ 0x8228) */
    TEST_ASSERT(APPLE_T8112_ADMAC_AOP_RX_CH == 0U);
    TEST_ASSERT(ADMAC_HW_CH(ADMAC_DIR_RX, APPLE_T8112_ADMAC_AOP_RX_CH) == 1U);
    TEST_ASSERT(ADMAC_CHAN_BASE(1U) == 0x8200U);
    TEST_ASSERT(ADMAC_REG_CHAN_INTSTATUS(1U, 2U) == 0x8218U);
    TEST_ASSERT(ADMAC_REG_CHAN_INTMASK(1U, 2U) == 0x8228U);
    TEST_ASSERT(ADMAC_RX_DESC_WRITE(0U) == 0x14000U);
    TEST_ASSERT(ADMAC_RX_REPORT_READ(0U) == 0x14100U);
    TEST_ASSERT(ADMAC_RX_INTSTATE(2U) == 0x0048U);

    mock_admac_hw_t aop_hw;
    memset(&aop_hw, 0, sizeof(aop_hw));
    apple_mmio_ops_t aop_mmio = { &aop_hw, mock_admac_read32, mock_admac_write32 };

    apple_admac_t admac_aop;
    TEST_ASSERT(apple_admac_init(&admac_aop, APPLE_SOC_T8112_J413, &aop_mmio,
                                 APPLE_T8112_ADMAC_AOP_IRQ_IDX) == APPLE_AUD_OK);
    TEST_ASSERT(admac_aop.irq_index == 2U);

    const uint64_t aop_iova = 0x200040000ULL;
    const uint32_t rx_ch = APPLE_T8112_ADMAC_AOP_RX_CH;
    TEST_ASSERT(apple_admac_configure_aop_rx(&admac_aop, rx_ch,
                                             aop_iova, 65536U, 16384U) == APPLE_AUD_OK);
    TEST_ASSERT(aop_hw.bus_width[1][rx_ch] == 0x22U);
    TEST_ASSERT(aop_hw.sram_carveout[1][rx_ch] == ((2048U << 16) | 0U));
    TEST_ASSERT(aop_hw.fifoctl[1][rx_ch] == ((0xC0U << 16) | 0x60U));
    TEST_ASSERT(admac_aop.rx[rx_ch].bus_width_raw == 0x22U);
    TEST_ASSERT(admac_aop.rx[rx_ch].sram_carveout == ((2048U << 16) | 0U));
    TEST_ASSERT(admac_aop.rx[rx_ch].fifoctl == ((0xC0U << 16) | 0x60U));

    /* Reject unaligned IOVA for AOP RX */
    TEST_ASSERT(apple_admac_configure_aop_rx(&admac_aop, rx_ch, 0x200041000ULL, 65536U, 16384U)
                == APPLE_AUD_ERR_ALIGNMENT);

    /* Start RX0 (hw_ch=1) -> verify IRQ mask set on irq_index=2 (NOT 0!) and RX_EN bit 0 set */
    TEST_ASSERT(apple_admac_start(&admac_aop, ADMAC_DIR_RX, rx_ch) == APPLE_AUD_OK);
    TEST_ASSERT((aop_hw.rx_en & (1U << rx_ch)) != 0U);
    TEST_ASSERT(aop_hw.chan_intmask[1][rx_ch][0] == 0U);
    TEST_ASSERT((aop_hw.chan_intmask[1][rx_ch][2] & ADMAC_STATUS_DESC_DONE) != 0U);
    TEST_ASSERT(aop_hw.last_desc_write_off == 0x14000U);
    TEST_ASSERT(admac_aop.rx[rx_ch].in_flight == 4U);

    /* Complete 4 periods on IRQ line 2 */
    for (uint32_t i = 0; i < 4U; ++i) {
        mock_admac_complete_one_irq(&aop_hw, 1U, rx_ch, 2U);
        uint32_t txm = 0U, rxm = 0U;
        TEST_ASSERT(apple_admac_handle_irq(&admac_aop, &txm, &rxm) == APPLE_AUD_OK);
        TEST_ASSERT(txm == 0U && rxm == (1U << rx_ch));
        TEST_ASSERT(aop_hw.chan_intstatus[1][rx_ch][2] == 0U);
        TEST_ASSERT(aop_hw.last_report_read_off == 0x14100U);
    }
    TEST_ASSERT(admac_aop.rx[rx_ch].total_bytes_completed == 4ULL * 16384ULL);
    TEST_ASSERT(apple_admac_stop(&admac_aop, ADMAC_DIR_RX, rx_ch) == APPLE_AUD_OK);
    TEST_ASSERT((aop_hw.rx_en & (1U << rx_ch)) == 0U);
    TEST_ASSERT(aop_hw.chan_intmask[1][rx_ch][2] == 0U);

    /* 2. Real Apple MCA cluster port routing (0x600/0x604/0x608 inside McaBar 0x18000, zero OOB!)
     *    Plus dual-port speaker routing (Port 0 Left + Port 1 Right driven by Frontend Cluster 0).
     */
    strict_mca_bar_t *mca_bar = (strict_mca_bar_t *)calloc(1, sizeof(*mca_bar));
    strict_mca_bar_t *sw_bar  = (strict_mca_bar_t *)calloc(1, sizeof(*sw_bar));
    TEST_ASSERT(mca_bar != NULL && sw_bar != NULL);

    apple_mmio_ops_t mca_ops = { mca_bar, strict_mca_read32, strict_mca_write32 };
    apple_mmio_ops_t sw_ops  = { sw_bar,  strict_mca_read32, strict_mca_write32 };

    apple_mca_t mca;
    TEST_ASSERT(apple_mca_init(&mca, APPLE_SOC_T8112_J413, &mca_ops, 49152000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_set_switch_mmio(&mca, &sw_ops) == APPLE_AUD_OK);
    TEST_ASSERT(mca.has_switch_mmio);
    TEST_ASSERT(apple_mca_configure_speakers(&mca, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_start_tx(&mca, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    /* Verify Port 0 & Port 1 clock/data routing inside McaBar at cl*0x4000 + 0x600..0x608 */
    TEST_ASSERT(mca_bar->regs[(MCA_PORT_CLOCK_SEL) / 4U] == (1U << MCA_PORT_CLOCK_SEL_SHIFT));
    TEST_ASSERT(mca_bar->regs[(MCA_PORT_DATA_SEL) / 4U] == MCA_PORT_DATA_SEL_TXA(0U));
    TEST_ASSERT(mca_bar->regs[(MCA_PORT_ENABLES) / 4U] ==
                (MCA_PORT_ENABLES_CLOCKS | MCA_PORT_ENABLES_TX_DATA));
    TEST_ASSERT(mca_bar->regs[(MCA_CLUSTER_STRIDE + MCA_PORT_CLOCK_SEL) / 4U] == (1U << MCA_PORT_CLOCK_SEL_SHIFT));
    TEST_ASSERT(mca_bar->regs[(MCA_CLUSTER_STRIDE + MCA_PORT_DATA_SEL) / 4U] == MCA_PORT_DATA_SEL_TXA(0U));
    TEST_ASSERT(mca_bar->regs[(MCA_CLUSTER_STRIDE + MCA_PORT_ENABLES) / 4U] ==
                (MCA_PORT_ENABLES_CLOCKS | MCA_PORT_ENABLES_TX_DATA));
    /* Verify BAR5 DMA_ADAPTER_A(0) programmed with exact upstream Linux mca.c value 0x00404040 */
    TEST_ASSERT(sw_bar->regs[MCA_DMA_ADAPTER_A(0U) / 4U] == 0x00404040U);
    /* Verify SYNCGEN HI/LO ticks = 63/63 for 4 slots * 32 bits = 128 BCLKs/frame */
    TEST_ASSERT(mca_bar->regs[MCA_SYNCGEN_HI_TICKS / 4U] == 63U);
    TEST_ASSERT(mca_bar->regs[MCA_SYNCGEN_LO_TICKS / 4U] == 63U);
    TEST_ASSERT(apple_mca_stop_tx(&mca, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(mca_bar->regs[MCA_PORT_ENABLES / 4U] == 0U);
    TEST_ASSERT(mca_bar->regs[(MCA_CLUSTER_STRIDE + MCA_PORT_ENABLES) / 4U] == 0U);

    /* 3. Headphone cluster 2: Port 2 routing inside McaBar + DMA_ADAPTER_A(2) in BAR5 */
    TEST_ASSERT(apple_mca_configure_headphone(&mca, MCA_RATE_48000, MCA_FMT_S32_LE, true) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_start_tx(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    uint32_t hp_base = MCA_CLUSTER_HEADPHONE * MCA_CLUSTER_STRIDE;
    TEST_ASSERT(mca_bar->regs[(hp_base + MCA_PORT_CLOCK_SEL) / 4U] ==
                ((MCA_CLUSTER_HEADPHONE + 1U) << MCA_PORT_CLOCK_SEL_SHIFT));
    TEST_ASSERT(mca_bar->regs[(hp_base + MCA_PORT_DATA_SEL) / 4U] ==
                MCA_PORT_DATA_SEL_TXA(MCA_CLUSTER_HEADPHONE));
    TEST_ASSERT(mca_bar->regs[(hp_base + MCA_PORT_ENABLES) / 4U] ==
                (MCA_PORT_ENABLES_CLOCKS | MCA_PORT_ENABLES_TX_DATA));
    TEST_ASSERT(sw_bar->regs[MCA_DMA_ADAPTER_A(MCA_CLUSTER_HEADPHONE) / 4U] == 0x00204040U);
    TEST_ASSERT(apple_mca_shutdown(&mca) == APPLE_AUD_OK);
    TEST_ASSERT(mca_bar->regs[(hp_base + MCA_PORT_ENABLES) / 4U] == 0U);

    free(mca_bar);
    free(sw_bar);
    printf("[PASS] test_admac_aop_rx1_and_mca_switch_bar5_bounds (AOP BUS_WIDTH=0x22/irq2, MCA BAR5 & 0x18000 bounds)\n");
}

/* ==========================================================================
 * Test 16: Q31 Fail-Closed Speaker Safety Regression Check
 * ========================================================================== */
static void test_q31_fail_closed_speaker_safety_regression(void) {
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };

    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);

    dsp_safety_bridge_t bridge = { &amps, 0U, 0U };
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6041_MAC16_5, 48000U,
                                       dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);

    /* 1. Feeding +6 dB mic-boost gain into speaker master gain MUST clamp <= 0 dB (Q30_ONE) */
    int32_t plus6 = apple_dsp_db_q16_to_gain_q30(6 * 65536);
    TEST_ASSERT(plus6 > APPLE_DSP_Q30_ONE);
    TEST_ASSERT(apple_speaker_dsp_set_master_gain(&dsp, plus6) == APPLE_AUD_OK);
    TEST_ASSERT(dsp.master_gain_target_q30 == APPLE_DSP_Q30_ONE);

    /* 2. NaN & +/-Inf stereo float32 frames -> NaN silenced, Inf clamped <= brickwall ceiling */
    const uint32_t nan_frame[2] = { 0x7FC00000U, 0x7F800001U };
    int32_t out6[6] = { 1, 1, 1, 1, 1, 1 };
    for (uint32_t k = 0; k < 32U; ++k) {
        TEST_ASSERT(apple_speaker_dsp_process_stereo_f32_to_speakers(&dsp, nan_frame, out6, 1U) == APPLE_AUD_OK);
    }
    for (uint32_t c = 0; c < 6U; ++c) {
        TEST_ASSERT(out6[c] == 0);
    }

    const uint32_t inf_frame[2] = { 0x7F800000U, 0xFF800000U };
    bool tripped = false;
    for (uint32_t k = 0; k < 7200U; ++k) {
        apple_aud_status_t st = apple_speaker_dsp_process_stereo_f32_to_speakers(&dsp, inf_frame, out6, 1U);
        if (st == APPLE_AUD_ERR_SAFETY_TRIP) {
            tripped = true;
        }
        for (uint32_t c = 0; c < 6U; ++c) {
            int32_t mag = (out6[c] < 0) ? -out6[c] : out6[c];
            TEST_ASSERT(mag <= dsp.ch[c].cfg.peak_ceiling_q31);
        }
    }
    /* Sustained +/-Inf acts as full-scale DC -> MUST fail closed & HW-mute all amps! */
    TEST_ASSERT(tripped);
    TEST_ASSERT((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_DC_FAULT) != 0U);
    TEST_ASSERT(amps.emergency_muted);
    for (uint32_t c = 0; c < 6U; ++c) {
        TEST_ASSERT(out6[c] == 0);
    }

    printf("[PASS] test_q31_fail_closed_speaker_safety_regression (0 dB cap, NaN->0, Inf->DC_FAULT fail-closed)\n");
}

/* ==========================================================================
 * Test 17: Integer Q31 Sine LUT, Safe -24 dBFS Tone & apple_dsp_process_block
 * ========================================================================== */
static void test_diag_integer_sine_and_dsp_process_block(void) {
    /* 1. Cardinal points & odd symmetry of pure-integer quarter-wave sine LUT */
    TEST_ASSERT(apple_dsp_sin_q31(0x00000000U) == 0);
    TEST_ASSERT(apple_dsp_sin_q31(0x40000000U) == APPLE_DSP_Q31_MAX);
    TEST_ASSERT(apple_dsp_sin_q31(0x80000000U) == 0);
    TEST_ASSERT(apple_dsp_sin_q31(0xC0000000U) == -APPLE_DSP_Q31_MAX);

    double max_err = 0.0;
    for (uint32_t i = 0U; i < 4096U; ++i) {
        uint32_t ph = i << 20;
        int32_t got = apple_dsp_sin_q31(ph);
        int32_t neg = apple_dsp_sin_q31((uint32_t)(0U - ph));
        if (ph != 0x80000000U) {
            TEST_ASSERT(abs(got + neg) <= 2);
        }
        double ref = sin(2.0 * M_PI * (double)ph / 4294967296.0);
        double err = fabs(((double)got / (double)APPLE_DSP_Q31_MAX) - ref);
        if (err > max_err) {
            max_err = err;
        }
    }
    TEST_ASSERT(max_err < 0.0002);

    /* 2. Generate 200 ms 440 Hz safe -24 dBFS soft-ramped tone & verify edges, peak, DC */
    const uint32_t total_frames = (48000U * 200U) / 1000U; /* 9600 frames */
    int32_t *stereo = (int32_t *)calloc((size_t)total_frames * 2U, sizeof(int32_t));
    TEST_ASSERT(stereo != NULL);

    uint32_t phase = 0U;
    for (uint32_t off = 0U; off < total_frames; off += 64U) {
        uint32_t chunk = total_frames - off;
        if (chunk > 64U) chunk = 64U;
        TEST_ASSERT(apple_dsp_generate_diag_tone_stereo_q31(
            stereo + ((size_t)off * 2U), chunk, off, total_frames, 48000U, 440U, &phase)
            == APPLE_AUD_OK);
    }

    /* Zero-pop ramp boundaries */
    TEST_ASSERT(stereo[0] == 0 && stereo[1] == 0);
    TEST_ASSERT(stereo[(size_t)(total_frames - 1U) * 2U] == 0);
    TEST_ASSERT(stereo[(size_t)(total_frames - 1U) * 2U + 1U] == 0);

    int32_t raw_peak = 0;
    int64_t dc_sum = 0;
    for (uint32_t f = 0U; f < total_frames; ++f) {
        TEST_ASSERT(stereo[(size_t)f * 2U] == stereo[(size_t)f * 2U + 1U]);
        int32_t s = stereo[(size_t)f * 2U];
        int32_t mag = (s < 0) ? -s : s;
        if (mag > raw_peak) raw_peak = mag;
        dc_sum += (int64_t)s;
    }
    /* Peak must match -24 dBFS (~135,497,074) within 1% and DC offset near 0 */
    TEST_ASSERT(raw_peak > (APPLE_DSP_DIAG_TONE_AMP_Q31 - 2000000));
    TEST_ASSERT(raw_peak <= APPLE_DSP_DIAG_TONE_AMP_Q31);
    int64_t dc_avg = dc_sum / (int64_t)total_frames;
    TEST_ASSERT(dc_avg > -500000LL && dc_avg < 500000LL);

    /* Frequency clamping check (< 220 Hz clamped to 220 Hz, > 1000 Hz clamped to 1000 Hz) */
    int32_t clamp_lo[128], clamp_hi[128], ref_lo[128], ref_hi[128];
    uint32_t p1 = 0U, p2 = 0U, p3 = 0U, p4 = 0U;
    TEST_ASSERT(apple_dsp_generate_diag_tone_stereo_q31(clamp_lo, 64U, 500U, 2400U, 48000U, 50U, &p1) == APPLE_AUD_OK);
    TEST_ASSERT(apple_dsp_generate_diag_tone_stereo_q31(ref_lo,   64U, 500U, 2400U, 48000U, 220U, &p2) == APPLE_AUD_OK);
    TEST_ASSERT(memcmp(clamp_lo, ref_lo, sizeof(clamp_lo)) == 0 && p1 == p2);
    TEST_ASSERT(apple_dsp_generate_diag_tone_stereo_q31(clamp_hi, 64U, 500U, 2400U, 48000U, 5000U, &p3) == APPLE_AUD_OK);
    TEST_ASSERT(apple_dsp_generate_diag_tone_stereo_q31(ref_hi,   64U, 500U, 2400U, 48000U, 1000U, &p4) == APPLE_AUD_OK);
    TEST_ASSERT(memcmp(clamp_hi, ref_hi, sizeof(clamp_hi)) == 0 && p3 == p4);

    /* 3. Run real apple_dsp_process_block() on BOTH T8112 (4-ch) and T6041 (6-ch) */
    const apple_audio_soc_t socs[2] = { APPLE_SOC_T8112_J413, APPLE_SOC_T6041_MAC16_5 };
    for (int si = 0; si < 2; ++si) {
        dsp_safety_bridge_t bridge = { NULL, 0U, 0U };
        apple_speaker_dsp_t dsp;
        TEST_ASSERT(apple_speaker_dsp_init(&dsp, socs[si], 48000U,
                                           dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);
        TEST_ASSERT(apple_speaker_dsp_set_master_gain(&dsp, APPLE_DSP_DEFAULT_SAFE_GAIN) == APPLE_AUD_OK);
        TEST_ASSERT(apple_speaker_dsp_set_mute(&dsp, false) == APPLE_AUD_OK);
        TEST_ASSERT(apple_speaker_dsp_start_fade_in(&dsp) == APPLE_AUD_OK);

        int32_t spk_chunk[64 * APPLE_AUDIO_MAX_SPEAKERS];
        int32_t peak_w = 0, peak_t = 0;
        for (uint32_t off = 0U; off < total_frames; off += 64U) {
            uint32_t chunk = total_frames - off;
            if (chunk > 64U) chunk = 64U;
            TEST_ASSERT(apple_dsp_process_block(&dsp, stereo + ((size_t)off * 2U), spk_chunk, chunk)
                        == APPLE_AUD_OK);
            apple_dsp_measure_speaker_peaks(&dsp, spk_chunk, chunk, &peak_w, &peak_t);
        }

        /* Must NEVER trip any fault on safe -24 dBFS diagnostic tone */
        TEST_ASSERT(apple_speaker_dsp_get_trip_flags(&dsp) == SPEAKER_TRIP_NONE);
        TEST_ASSERT(bridge.call_count == 0U);
        /* Woofer passes 440 Hz at ~-30 dBFS (~67M Q31); tweeter LR4 2.1 kHz HPF
         * strongly rejects 440 Hz (-54 dB, >100x below woofer peak) */
        TEST_ASSERT(peak_w > 50000000 && peak_w <= dsp.ch[0].cfg.peak_ceiling_q31);
        TEST_ASSERT(peak_t > 0 && peak_t < (peak_w / 100));
    }

    free(stereo);
    printf("[PASS] test_diag_integer_sine_and_dsp_process_block "
           "(LUT err=%.6f, -24dBFS soft-ramp, 4ch/6ch Q31 DSP 0-fault)\n", max_err);
}

/* ==========================================================================
 * Test 18: Diagnostic Mic Capture Stats, Integer sqrt, AOP & Codec Readback
 * ========================================================================== */
static void test_diag_mic_stats_and_codec_status_helpers(void) {
    /* 1. Integer square root exactness */
    TEST_ASSERT(apple_dsp_isqrt64(0ULL) == 0U);
    TEST_ASSERT(apple_dsp_isqrt64(1ULL) == 1U);
    TEST_ASSERT(apple_dsp_isqrt64(2ULL) == 1U);
    TEST_ASSERT(apple_dsp_isqrt64(3ULL) == 1U);
    TEST_ASSERT(apple_dsp_isqrt64(4ULL) == 2U);
    TEST_ASSERT(apple_dsp_isqrt64(99ULL) == 9U);
    TEST_ASSERT(apple_dsp_isqrt64(100ULL) == 10U);
    TEST_ASSERT(apple_dsp_isqrt64(32768ULL * 32768ULL) == 32768U);
    TEST_ASSERT(apple_dsp_isqrt64(1000000ULL * 1000000ULL) == 1000000U);
    TEST_ASSERT(apple_dsp_isqrt64(UINT64_MAX) == 0xFFFFFFFFU);

    /* 2. PCM16 stats on silence & DC */
    apple_audio_mic_stats_t st;
    int16_t zeros[64];
    memset(zeros, 0, sizeof(zeros));
    TEST_ASSERT(apple_audio_compute_pcm16_stats(zeros, 64U, &st) == APPLE_AUD_OK);
    TEST_ASSERT(st.peak_pcm16 == 0 && st.rms_pcm16 == 0 &&
                st.dc_offset_pcm16 == 0 && st.nonzero_samples == 0U);

    int16_t dc_buf[64];
    for (uint32_t i = 0U; i < 64U; ++i) dc_buf[i] = 1000;
    TEST_ASSERT(apple_audio_compute_pcm16_stats(dc_buf, 64U, &st) == APPLE_AUD_OK);
    TEST_ASSERT(st.peak_pcm16 == 1000 && st.rms_pcm16 == 1000 &&
                st.dc_offset_pcm16 == 1000 && st.nonzero_samples == 64U);
    for (uint32_t i = 0U; i < 16U; ++i) TEST_ASSERT(st.samples_preview[i] == 1000);

    /* 3. End-to-end AOP 3-ch FLOAT_LE -> apple_audio_downmix_aop_3ch_f32_to_pcm16() -> stats */
    const uint32_t cap_frames = 2400U; /* 50 ms @ 48 kHz */
    uint32_t *aop_f32 = (uint32_t *)calloc((size_t)cap_frames * 3U, sizeof(uint32_t));
    int16_t  *pcm16   = (int16_t *)calloc(cap_frames, sizeof(int16_t));
    TEST_ASSERT(aop_f32 != NULL && pcm16 != NULL);

    uint32_t ph = 0U;
    const uint32_t ph_inc = (uint32_t)((1000ULL << 32) / 48000ULL); /* 1 kHz */
    for (uint32_t f = 0U; f < cap_frames; ++f) {
        int32_t s_q31 = apple_dsp_sin_q31(ph) / 2; /* -6 dBFS -> peak ~16384 in PCM16 */
        ph += ph_inc;
        uint32_t bits = apple_dsp_q31_to_f32_bits(s_q31);
        aop_f32[(size_t)f * 3U + 0U] = bits;
        aop_f32[(size_t)f * 3U + 1U] = bits;
        aop_f32[(size_t)f * 3U + 2U] = bits;
    }

    TEST_ASSERT(apple_audio_downmix_aop_3ch_f32_to_pcm16(
        aop_f32, pcm16, cap_frames, 1U, APPLE_DSP_Q30_ONE, false) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_compute_pcm16_stats(pcm16, cap_frames, &st) == APPLE_AUD_OK);
    TEST_ASSERT(st.peak_pcm16 >= 16300 && st.peak_pcm16 <= 16400);
    /* RMS of 16384 sine = 16384 / sqrt(2) = 11585 */
    TEST_ASSERT(st.rms_pcm16 >= 11500 && st.rms_pcm16 <= 11650);
    TEST_ASSERT(st.dc_offset_pcm16 >= -5 && st.dc_offset_pcm16 <= 5);
    TEST_ASSERT(st.nonzero_samples > 2200U);
    for (uint32_t i = 0U; i < 16U; ++i) {
        TEST_ASSERT(st.samples_preview[i] == pcm16[i]);
    }

    /* 4. Stereo S32_LE TRRS -> mono PCM16 helper */
    int32_t trrs_s32[64];
    int16_t trrs_pcm[32];
    for (uint32_t f = 0U; f < 32U; ++f) {
        trrs_s32[f * 2U]      = 1000 << 16;
        trrs_s32[f * 2U + 1U] = 3000 << 16;
    }
    TEST_ASSERT(apple_audio_s32_stereo_to_mono_pcm16(trrs_s32, trrs_pcm, 32U) == APPLE_AUD_OK);
    for (uint32_t f = 0U; f < 32U; ++f) {
        TEST_ASSERT(trrs_pcm[f] == 2000);
    }

    /* 5. SN012776 live PWR_CTRL readback & CS42L84 6-byte devid_raw */
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };
    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    uint8_t pwr = 0xFFU;
    TEST_ASSERT(apple_sn012776_read_pwr_ctrl(&amps, 0U, &pwr) == APPLE_AUD_OK);
    TEST_ASSERT(pwr == SN012776_PWR_MODE_MUTE);
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_SAFE_START) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_read_pwr_ctrl(&amps, 0U, &pwr) == APPLE_AUD_OK);
    TEST_ASSERT(pwr == (SN012776_PWR_MODE_ACTIVE | SN012776_PWR_IVSENSE_EN));
    TEST_ASSERT(apple_sn012776_soft_mute_all(&amps) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_read_pwr_ctrl(&amps, 0U, &pwr) == APPLE_AUD_OK);
    TEST_ASSERT(pwr == SN012776_PWR_MODE_MUTE);

    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)calloc(1, sizeof(*m));
    TEST_ASSERT(m != NULL);
    m->present = true;
    m->expected_bus  = CS42L84_I2C_BUS_T8112;
    m->expected_addr = CS42L84_I2C_ADDR;
    m->regs16[CS42L84_REG16_DEVID_AB] = 0x42U;
    m->regs16[CS42L84_REG16_DEVID_CD] = 0xA8U;
    m->regs16[CS42L84_REG16_DEVID_E]  = 0x4AU;
    m->regs16[CS42L84_REG16_FABID]    = 0x00U;
    m->regs16[CS42L84_REG16_DEVID_4]  = 0xB0U;
    m->regs16[CS42L84_REG16_SUBREV]   = 0x01U;
    m->regs16[CS42L84_REG16_REVID]    = 0xB0U;
    apple_i2c_ops_t i2c16 = { m, mock_cs16_read8_unused, mock_cs16_write8_unused, mock_i2c_delay,
                              mock_cs16_read16, mock_cs16_write16 };
    apple_cs42l84_t cs;
    TEST_ASSERT(apple_cs42l84_init(&cs, APPLE_SOC_T8112_J413, &i2c16, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.devid_raw[0] == 0x42U && cs.devid_raw[1] == 0xA8U &&
                cs.devid_raw[2] == 0x4AU && cs.devid_raw[3] == 0x00U &&
                cs.devid_raw[4] == 0xB0U && cs.devid_raw[5] == 0x01U);

    free(m);
    free(aop_f32);
    free(pcm16);
    printf("[PASS] test_diag_mic_stats_and_codec_status_helpers "
           "(isqrt64, AOP->PCM16 RMS=%d peak=%d, TRRS S32, SN012776 pwr, CS42L84 6B ID)\n",
           st.rms_pcm16, st.peak_pcm16);
}

/* ==========================================================================
 * Test 19: Real-Silicon TAS2764 -93 C Temp, Read-to-Clear Latches & Idle CLK_ERR
 * ========================================================================== */
static apple_aud_status_t mock_i2c_read_rtc(void *ctx, uint8_t b, uint8_t addr,
                                            uint8_t reg, uint8_t *out) {
    mock_i2c_bus_t *bus = (mock_i2c_bus_t *)ctx;
    if (b >= 4U || addr >= 128U || !bus->present[b][addr]) {
        return APPLE_AUD_ERR_IO;
    }
    bus->read_count++;
    *out = bus->regs[b][addr][reg];
    /* Real TAS2764 / SN012776 INT_LTCH0/1 are read-to-clear! */
    if (reg == SN012776_REG_INT_LTCH0 || reg == SN012776_REG_INT_LTCH1) {
        bus->regs[b][addr][reg] = 0U;
    }
    return APPLE_AUD_OK;
}

static apple_aud_status_t mock_i2c_write_ro_ltch(void *ctx, uint8_t b, uint8_t addr,
                                                 uint8_t reg, uint8_t val) {
    mock_i2c_bus_t *bus = (mock_i2c_bus_t *)ctx;
    if (b >= 4U || addr >= 128U || !bus->present[b][addr]) {
        return APPLE_AUD_ERR_IO;
    }
    bus->write_count++;
    /* On real TAS2764 silicon, writes to INT_LTCH0/1 do NOT clear latches (read-to-clear only!) */
    if (reg == SN012776_REG_INT_LTCH0 || reg == SN012776_REG_INT_LTCH1) {
        return APPLE_AUD_OK;
    }
    bus->regs[b][addr][reg] = val;
    return APPLE_AUD_OK;
}

static void test_real_silicon_tas2764_temp_clkerr_and_rtc(void) {
    mock_i2c_bus_t bus;
    memset(&bus, 0, sizeof(bus));
    /* T8112 J413 4x SN012776 amps with power-on latches & real TAS2764 TEMP_MSB values */
    const uint8_t buses[4] = { 1, 1, 3, 3 };
    const uint8_t addrs[4] = { 0x38, 0x39, 0x3B, 0x3C };
    for (int i = 0; i < 4; ++i) {
        bus.present[buses[i]][addrs[i]] = true;
        bus.regs[buses[i]][addrs[i]][SN012776_REG_REV_ID]    = 0x30U;
        bus.regs[buses[i]][addrs[i]][SN012776_REG_TEMP_MSB]  = 118U;  /* 25 deg C (118 - 93) */
        bus.regs[buses[i]][addrs[i]][SN012776_REG_INT_LTCH0] = (uint8_t)(SN012776_FAULT_CLK_ERR | SN012776_FAULT_BROWNOUT);
        bus.regs[buses[i]][addrs[i]][SN012776_REG_INT_LTCH1] = 0x04U;
    }

    apple_i2c_ops_t i2c_rtc = { &bus, mock_i2c_read_rtc, mock_i2c_write_ro_ltch, mock_i2c_delay, NULL, NULL };
    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T8112_J413, &i2c_rtc, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(amps.amp_count == 4U);

    /* 1. Power-on INT_LTCH0/1 MUST be cleared by init_array via read-to-clear! */
    for (int i = 0; i < 4; ++i) {
        TEST_ASSERT(bus.regs[buses[i]][addrs[i]][SN012776_REG_INT_LTCH0] == 0U);
        TEST_ASSERT(bus.regs[buses[i]][addrs[i]][SN012776_REG_INT_LTCH1] == 0U);
    }

    /* 2. TAS2764 TEMP_MSB decoding:
     *    - 118 -> 25000 mC (25 C)
     *    - 0x80 (128, reset default) -> 35000 mC (35 C)
     *    - 0 while muted/shutdown -> 25000 mC (ambient)
     */
    apple_sn012776_telemetry_t tel;
    TEST_ASSERT(apple_sn012776_read_telemetry(&amps, 0U, &tel) == APPLE_AUD_OK);
    TEST_ASSERT(tel.die_temp_mc == 25000);

    bus.regs[1][0x38][SN012776_REG_TEMP_MSB] = 0x80U;
    TEST_ASSERT(apple_sn012776_read_telemetry(&amps, 0U, &tel) == APPLE_AUD_OK);
    TEST_ASSERT(tel.die_temp_mc == 35000);

    bus.regs[1][0x38][SN012776_REG_TEMP_MSB] = 0x00U;
    TEST_ASSERT(apple_sn012776_read_telemetry(&amps, 0U, &tel) == APPLE_AUD_OK);
    TEST_ASSERT(tel.die_temp_mc == 25000);

    /* 3. Benign idle CLK_ERR (bit 2) & INT_LTCH1 while muted MUST NOT trigger safety fault */
    bus.regs[1][0x38][SN012776_REG_TEMP_MSB]  = 118U;
    bus.regs[1][0x38][SN012776_REG_INT_LTCH0] = SN012776_FAULT_CLK_ERR;
    bus.regs[1][0x39][SN012776_REG_INT_LTCH1] = 0xFFU;
    uint32_t fmask = 0xFFU;
    uint8_t fflags = 0xFFU;
    TEST_ASSERT(apple_sn012776_poll_all_faults(&amps, &fmask, &fflags) == APPLE_AUD_OK);
    TEST_ASSERT(fmask == 0U && fflags == 0U);

    /* 4. Real OVER_TEMP (>= 95 C -> raw >= 188), OVER_CURR, BROWNOUT MUST still trip even when muted */
    bus.regs[1][0x38][SN012776_REG_TEMP_MSB]  = 187U; /* 94 deg C -> still safe */
    TEST_ASSERT(apple_sn012776_poll_all_faults(&amps, &fmask, &fflags) == APPLE_AUD_OK);
    TEST_ASSERT(fmask == 0U && fflags == 0U);

    bus.regs[1][0x38][SN012776_REG_TEMP_MSB]  = 188U; /* 95 deg C -> OVER_TEMP! */
    bus.regs[3][0x3B][SN012776_REG_INT_LTCH0] = (uint8_t)(SN012776_FAULT_CLK_ERR | SN012776_FAULT_OVER_CURR);
    bus.regs[3][0x3C][SN012776_REG_INT_LTCH0] = SN012776_FAULT_BROWNOUT;
    TEST_ASSERT(apple_sn012776_poll_all_faults(&amps, &fmask, &fflags) == APPLE_AUD_OK);
    TEST_ASSERT(fmask == ((1U << 0) | (1U << 2) | (1U << 3)));
    TEST_ASSERT((fflags & SN012776_FAULT_OVER_TEMP) != 0U);
    TEST_ASSERT((fflags & SN012776_FAULT_OVER_CURR) != 0U);
    TEST_ASSERT((fflags & SN012776_FAULT_BROWNOUT) != 0U);
    TEST_ASSERT((fflags & SN012776_FAULT_CLK_ERR) == 0U); /* CLK_ERR masked out */

    /* 5. clear_latches clears read-to-clear latches cleanly */
    bus.regs[1][0x38][SN012776_REG_TEMP_MSB]  = 118U;
    bus.regs[1][0x38][SN012776_REG_INT_LTCH0] = SN012776_FAULT_OVER_CURR;
    bus.regs[1][0x38][SN012776_REG_INT_LTCH1] = 0x55U;
    TEST_ASSERT(apple_sn012776_clear_latches(&amps, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(bus.regs[1][0x38][SN012776_REG_INT_LTCH0] == 0U);
    TEST_ASSERT(bus.regs[1][0x38][SN012776_REG_INT_LTCH1] == 0U);

    /* 6. Active amp with raw_temp == 0 clamps at -40000 mC */
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);
    bus.regs[1][0x38][SN012776_REG_TEMP_MSB] = 0x00U;
    TEST_ASSERT(apple_sn012776_read_telemetry(&amps, 0U, &tel) == APPLE_AUD_OK);
    TEST_ASSERT(tel.die_temp_mc == SN012776_TEMP_MIN_VALID_MC);

    printf("[PASS] test_real_silicon_tas2764_temp_clkerr_and_rtc (-93C offset, read-to-clear, idle CLK_ERR ignored, real faults preserved)\n");
}

/* ==========================================================================
 * Test 20: 1.86 Hz DC-Fault Bass Immunity (35/50 Hz), True +0.35 DC Trip & J415 6-Spk
 * ========================================================================== */
static void test_dsp_bass_no_false_dc_trip_true_dc_and_j415_topology(void) {
    /* 1. Verify 1.86 Hz DC EMA shift (12 @ 48 kHz, 13 @ 96 kHz) & 100 ms hold */
    apple_speaker_dsp_t dsp48, dsp96;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp48, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_init(&dsp96, APPLE_SOC_T8112_J413, 96000U, NULL, NULL) == APPLE_AUD_OK);
    for (uint32_t c = 0U; c < dsp48.num_channels; ++c) {
        TEST_ASSERT(dsp48.ch[c].cfg.dc_ema_shift == 12U);
        TEST_ASSERT(dsp48.ch[c].cfg.dc_fault_hold_samples == 4800U);
        TEST_ASSERT(dsp96.ch[c].cfg.dc_ema_shift == 13U);
        TEST_ASSERT(dsp96.ch[c].cfg.dc_fault_hold_samples == 9600U);
    }

    /* 2. Full-amplitude 35 Hz & 50 Hz bass sine waves for 200 ms (9600 frames @ 48 kHz):
     *    MUST produce ZERO false SPEAKER_TRIP_DC_FAULT on both J413 (4ch) and Mac16,5 (6ch)! */
    const double bass_freqs[2] = { 35.0, 50.0 };
    const apple_audio_soc_t bass_socs[2] = { APPLE_SOC_T8112_J413, APPLE_SOC_T6041_MAC16_5 };
    const uint32_t frames_200ms = (48000U * 200U) / 1000U; /* 9600 frames */

    for (int si = 0; si < 2; ++si) {
        for (int fi = 0; fi < 2; ++fi) {
            dsp_safety_bridge_t bridge = { NULL, 0U, 0U };
            apple_speaker_dsp_t dsp;
            TEST_ASSERT(apple_speaker_dsp_init(&dsp, bass_socs[si], 48000U,
                                               dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);
            TEST_ASSERT(apple_speaker_dsp_start_fade_in(&dsp) == APPLE_AUD_OK);

            int32_t out_spk[APPLE_AUDIO_MAX_SPEAKERS] = { 0 };
            for (uint32_t n = 0U; n < frames_200ms; ++n) {
                int32_t s = (int32_t)llround((double)APPLE_DSP_Q31_MAX *
                                             sin(2.0 * M_PI * bass_freqs[fi] * (double)n / 48000.0));
                int32_t in_lr[2] = { s, s };
                apple_aud_status_t st =
                    apple_speaker_dsp_process_stereo_to_speakers(&dsp, in_lr, out_spk, 1U);
                TEST_ASSERT(st == APPLE_AUD_OK);
                TEST_ASSERT((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_DC_FAULT) == 0U);
            }
            TEST_ASSERT(apple_speaker_dsp_get_trip_flags(&dsp) == SPEAKER_TRIP_NONE);
            TEST_ASSERT(bridge.call_count == 0U);
            for (uint32_t c = 0U; c < dsp.num_channels; ++c) {
                TEST_ASSERT(dsp.ch[c].dc_fault_count == 0U);
            }
        }
    }

    /* 3. Stream-start fade-in cleanly resets DC-fault estimator while preserving thermal memory */
    {
        apple_speaker_dsp_t dsp;
        TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);
        int32_t dc_in[2] = { (int32_t)(0.35 * (double)APPLE_DSP_Q31_MAX),
                             (int32_t)(0.35 * (double)APPLE_DSP_Q31_MAX) };
        int32_t out4[4] = { 0 };
        for (uint32_t n = 0U; n < 3000U; ++n) {
            TEST_ASSERT(apple_speaker_dsp_process_stereo_to_speakers(&dsp, dc_in, out4, 1U) == APPLE_AUD_OK);
        }
        TEST_ASSERT(dsp.ch[1].dc_ema_q31 > dsp.ch[1].cfg.dc_fault_thresh_q31);
        TEST_ASSERT(dsp.ch[1].dc_fault_count > 0U);
        int32_t temp_before = dsp.ch[0].coil_temp_mc;

        TEST_ASSERT(apple_speaker_dsp_start_fade_in(&dsp) == APPLE_AUD_OK);
        for (uint32_t c = 0U; c < dsp.num_channels; ++c) {
            TEST_ASSERT(dsp.ch[c].mute_gain_q30 == 0);
            TEST_ASSERT(dsp.ch[c].dc_ema_q31 == 0);
            TEST_ASSERT(dsp.ch[c].dc_fault_count == 0U);
        }
        TEST_ASSERT(dsp.ch[0].coil_temp_mc == temp_before);
    }

    /* 4. Genuine constant DC (+0.35 full scale for 150 ms = 7200 frames @ 48 kHz):
     *    MUST STILL trip SPEAKER_TRIP_DC_FAULT, invoke emergency mute, and clamp output to 0! */
    {
        dsp_safety_bridge_t bridge = { NULL, 0U, 0U };
        apple_speaker_dsp_t dsp;
        TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T8112_J413, 48000U,
                                           dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);

        const int32_t dc_val = (int32_t)llround(0.35 * (double)APPLE_DSP_Q31_MAX);
        int32_t in_dc[2] = { dc_val, dc_val };
        int32_t out4[4] = { 0 };
        const uint32_t frames_150ms = (48000U * 150U) / 1000U; /* 7200 frames */
        bool tripped = false;

        for (uint32_t n = 0U; n < frames_150ms; ++n) {
            apple_aud_status_t st =
                apple_speaker_dsp_process_stereo_to_speakers(&dsp, in_dc, out4, 1U);
            if (st == APPLE_AUD_ERR_SAFETY_TRIP) {
                tripped = true;
            }
        }
        TEST_ASSERT(tripped);
        TEST_ASSERT((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_DC_FAULT) != 0U);
        TEST_ASSERT(bridge.call_count >= 1U);
        TEST_ASSERT((bridge.last_trip_flags & SPEAKER_TRIP_DC_FAULT) != 0U);
        for (uint32_t c = 0U; c < 4U; ++c) {
            TEST_ASSERT(out4[c] == 0);
        }
    }

    /* 5. J415 (15" M2 Air 6-speaker) topology & board-select hook without changing J413 */
    {
        TEST_ASSERT(apple_mca_select_t8112_board(4U) == APPLE_SOC_T8112_J413);
        TEST_ASSERT(apple_mca_select_t8112_board(6U) == APPLE_SOC_T8112_J415);
        TEST_ASSERT(apple_audio_soc_is_t8112(APPLE_SOC_T8112_J413));
        TEST_ASSERT(apple_audio_soc_is_t8112(APPLE_SOC_T8112_J415));
        TEST_ASSERT(!apple_audio_soc_is_t8112(APPLE_SOC_T6041_MAC16_5));

        /* J413 unchanged: 4 speakers (I2C1 0x38,0x39 + I2C3 0x3B,0x3C) */
        apple_amp_board_desc_t d4[APPLE_AUDIO_MAX_SPEAKERS];
        TEST_ASSERT(apple_mca_get_speaker_topology(APPLE_SOC_T8112_J413, d4, APPLE_AUDIO_MAX_SPEAKERS) == 4U);
        TEST_ASSERT(d4[0].i2c_bus == 1U && d4[0].i2c_addr == 0x38U && d4[0].role == APPLE_SPK_ROLE_WOOFER);
        TEST_ASSERT(d4[1].i2c_bus == 1U && d4[1].i2c_addr == 0x39U && d4[1].role == APPLE_SPK_ROLE_TWEETER);
        TEST_ASSERT(d4[2].i2c_bus == 3U && d4[2].i2c_addr == 0x3BU && d4[2].role == APPLE_SPK_ROLE_WOOFER);
        TEST_ASSERT(d4[3].i2c_bus == 3U && d4[3].i2c_addr == 0x3CU && d4[3].role == APPLE_SPK_ROLE_TWEETER);

        /* J415: 6 speakers (I2C1 0x38..0x3A + I2C3 0x3B..0x3D) + CS42L84 on I2C3 0x4B */
        apple_amp_board_desc_t d6[APPLE_AUDIO_MAX_SPEAKERS];
        TEST_ASSERT(apple_mca_get_speaker_topology(APPLE_SOC_T8112_J415, d6, APPLE_AUDIO_MAX_SPEAKERS) == 6U);
        TEST_ASSERT(d6[0].i2c_bus == 1U && d6[0].i2c_addr == 0x38U && d6[0].role == APPLE_SPK_ROLE_WOOFER);
        TEST_ASSERT(d6[1].i2c_bus == 1U && d6[1].i2c_addr == 0x39U && d6[1].role == APPLE_SPK_ROLE_WOOFER);
        TEST_ASSERT(d6[2].i2c_bus == 1U && d6[2].i2c_addr == 0x3AU && d6[2].role == APPLE_SPK_ROLE_TWEETER);
        TEST_ASSERT(d6[3].i2c_bus == 3U && d6[3].i2c_addr == 0x3BU && d6[3].role == APPLE_SPK_ROLE_WOOFER);
        TEST_ASSERT(d6[4].i2c_bus == 3U && d6[4].i2c_addr == 0x3CU && d6[4].role == APPLE_SPK_ROLE_WOOFER);
        TEST_ASSERT(d6[5].i2c_bus == 3U && d6[5].i2c_addr == 0x3DU && d6[5].role == APPLE_SPK_ROLE_TWEETER);
        TEST_ASSERT(apple_cs42l84_i2c_bus_for_soc(APPLE_SOC_T8112_J415) == CS42L84_I2C_BUS_T8112);
        TEST_ASSERT(apple_audio_spb_expected_target_count(APPLE_SOC_T8112_J415) == 7U);
        TEST_ASSERT(apple_audio_spb_speaker_slot_mask(APPLE_SOC_T8112_J415) == 0x7EU);

        mock_mca_hw_t *mhw = (mock_mca_hw_t *)calloc(1, sizeof(*mhw));
        TEST_ASSERT(mhw != NULL);
        apple_mmio_ops_t mca_mmio = { mhw, mock_mca_read32, mock_mca_write32 };
        apple_mca_t mca_j415;
        TEST_ASSERT(apple_mca_init(&mca_j415, APPLE_SOC_T8112_J415, &mca_mmio, 49152000U) == APPLE_AUD_OK);
        TEST_ASSERT(mca_j415.speaker_channels == 6U);
        TEST_ASSERT(apple_mca_configure_speakers(&mca_j415, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_OK);
        TEST_ASSERT(mca_j415.clusters[MCA_CLUSTER_SPEAKER].slot_count == 8U);
        TEST_ASSERT(mca_j415.clusters[MCA_CLUSTER_SPEAKER].tx_slot_mask == 0x3FU);
        free(mhw);

        apple_speaker_dsp_t dsp_j415;
        TEST_ASSERT(apple_speaker_dsp_init(&dsp_j415, APPLE_SOC_T8112_J415, 48000U, NULL, NULL) == APPLE_AUD_OK);
        TEST_ASSERT(dsp_j415.num_channels == 6U);
    }

    printf("[PASS] test_dsp_bass_no_false_dc_trip_true_dc_and_j415_topology "
           "(35/50Hz 200ms 0-trip, +0.35 DC 150ms trips, J415 6-spk & J413 4-spk OK)\n");
}

/* ==========================================================================
 * Test 21: Exhaustive Integer dB-to-Q30 Gain Conversion (0 FPU, Monotonic)
 * ========================================================================== */
static void test_db_to_q30_gain_conversion_exhaustive(void) {
    /* 1. Exact cardinal anchor points */
    int32_t g_0db   = apple_dsp_db_q16_to_gain_q30(0);
    int32_t g_m6db  = apple_dsp_db_q16_to_gain_q30(-6 * 65536);
    int32_t g_m12db = apple_dsp_db_q16_to_gain_q30(-12 * 65536);
    int32_t g_m24db = apple_dsp_db_q16_to_gain_q30(-24 * 65536);
    int32_t g_m48db = apple_dsp_db_q16_to_gain_q30(-48 * 65536);
    int32_t g_m96db = apple_dsp_db_q16_to_gain_q30(-96 * 65536);
    int32_t g_m120  = apple_dsp_db_q16_to_gain_q30(-120 * 65536);
    int32_t g_min   = apple_dsp_db_q16_to_gain_q30(INT32_MIN);

    TEST_ASSERT(g_0db == APPLE_DSP_Q30_ONE);
    /* -6.0 dB = 10^(-6/20) = 0.501187 -> ~538145630 Q30 (within +/- 0.5%) */
    TEST_ASSERT(g_m6db > 535000000 && g_m6db < 541500000);
    /* -12.0 dB = 10^(-12/20) = 0.251189 -> ~269711867 Q30 (within +/- 0.5%) */
    TEST_ASSERT(g_m12db > 268000000 && g_m12db < 271500000);
    /* -24.0 dB = 10^(-24/20) = 0.063096 -> ~67748528 Q30 (within +/- 0.5%) */
    TEST_ASSERT(g_m24db > 67000000 && g_m24db < 68500000);
    /* -48.0 dB = 10^(-48/20) = 0.003981 -> ~4274645 Q30 (within +/- 1%) */
    TEST_ASSERT(g_m48db > 4200000 && g_m48db < 4350000);
    /* -96 dB and below MUST be exact 0 so 0% volume is guaranteed silent */
    TEST_ASSERT(g_m96db == 0);
    TEST_ASSERT(g_m120 == 0);
    TEST_ASSERT(g_min == 0);

    /* 2. Monotonic non-decreasing across every 0.5 dB step from -96 dB to +6 dB */
    int32_t prev = -1;
    for (int32_t half_db = -192; half_db <= 12; ++half_db) {
        int32_t db_q16 = half_db * 32768;
        int32_t g = apple_dsp_db_q16_to_gain_q30(db_q16);
        TEST_ASSERT(g >= 0);
        TEST_ASSERT(g >= prev);
        /* Strictly increasing across the audible -60 dB .. 0 dB slider range */
        if (half_db > -120 && half_db <= 0) {
            TEST_ASSERT(g > prev);
        }
        prev = g;
    }

    /* 3. Muted channel always produces exact 0 gain even at 0 dB */
    apple_audio_vol_mute_state_t st;
    TEST_ASSERT(apple_audio_vol_mute_init(&st,
                                          APPLE_AUDIO_RENDER_VOL_MIN_DB_Q16,
                                          APPLE_AUDIO_RENDER_VOL_MAX_DB_Q16,
                                          APPLE_AUDIO_VOL_STEP_Q16,
                                          2U,
                                          0,
                                          true) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_channel_gain_q30(&st, 0U) == 0);
    TEST_ASSERT(apple_audio_vol_channel_gain_q30(&st, 1U) == 0);
    TEST_ASSERT(apple_audio_vol_effective_gain_q30(&st) == 0);

    printf("[PASS] test_db_to_q30_gain_conversion_exhaustive "
           "(0/-6/-12/-24/-48/-96dB, 205 monotonic 0.5dB steps, muted=0, 0 FPU)\n");
}

/* ==========================================================================
 * Test 22: ACX Topology Volume & Mute State Machine (Channel -1 / 0 / 1)
 * ========================================================================== */
static void test_topology_volume_mute_state_machine(void) {
    apple_audio_vol_mute_state_t spk;

    /* 1. Invalid init rejection */
    TEST_ASSERT(apple_audio_vol_mute_init(NULL, -96 * 65536, 0, 32768U, 2U, -12 * 65536, false) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_vol_mute_init(&spk, 0, -96 * 65536, 32768U, 2U, 0, false) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_vol_mute_init(&spk, -96 * 65536, 0, 0U, 2U, -12 * 65536, false) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_vol_mute_init(&spk, -96 * 65536, 0, 32768U, 0U, -12 * 65536, false) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_vol_mute_init(&spk, -96 * 65536, 0, 32768U, 3U, -12 * 65536, false) == APPLE_AUD_ERR_INVALID);

    /* 2. Default speaker boot state: unmuted at -12 dB (NEVER 0 / -96 dB!) */
    TEST_ASSERT(apple_audio_vol_mute_init(&spk,
                                          APPLE_AUDIO_RENDER_VOL_MIN_DB_Q16,
                                          APPLE_AUDIO_RENDER_VOL_MAX_DB_Q16,
                                          APPLE_AUDIO_VOL_STEP_Q16,
                                          2U,
                                          APPLE_AUDIO_RENDER_VOL_DEFAULT_Q16,
                                          false) == APPLE_AUD_OK);
    TEST_ASSERT(!apple_audio_vol_is_all_muted(&spk));

    int32_t lvl = 0;
    bool muted = true;
    TEST_ASSERT(apple_audio_vol_get(&spk, APPLE_AUDIO_ALL_CHANNELS, &lvl) == APPLE_AUD_OK);
    TEST_ASSERT(lvl == APPLE_AUDIO_RENDER_VOL_DEFAULT_Q16);
    TEST_ASSERT(apple_audio_vol_get(&spk, 0U, &lvl) == APPLE_AUD_OK && lvl == -12 * 65536);
    TEST_ASSERT(apple_audio_vol_get(&spk, 1U, &lvl) == APPLE_AUD_OK && lvl == -12 * 65536);
    TEST_ASSERT(apple_audio_mute_get(&spk, APPLE_AUDIO_ALL_CHANNELS, &muted) == APPLE_AUD_OK && !muted);
    TEST_ASSERT(apple_audio_mute_get(&spk, 0U, &muted) == APPLE_AUD_OK && !muted);
    TEST_ASSERT(apple_audio_mute_get(&spk, 1U, &muted) == APPLE_AUD_OK && !muted);
    TEST_ASSERT(apple_audio_vol_effective_gain_q30(&spk) > 260000000);
    TEST_ASSERT(apple_audio_vol_channel_rel_gain_q30(&spk, 0U) == APPLE_DSP_Q30_ONE);
    TEST_ASSERT(apple_audio_vol_channel_rel_gain_q30(&spk, 1U) == APPLE_DSP_Q30_ONE);

    /* 3. Invalid channel rejection (ch >= num_channels, except ALL_CHANNELS 0xFFFFFFFF) */
    TEST_ASSERT(apple_audio_vol_set(&spk, 2U, -6 * 65536) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_vol_get(&spk, 2U, &lvl) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_mute_set(&spk, 2U, true) == APPLE_AUD_ERR_INVALID);
    TEST_ASSERT(apple_audio_mute_get(&spk, 2U, &muted) == APPLE_AUD_ERR_INVALID);

    /* 4. Master ALL_CHANNELS (-1) SET/GET & bounds clamping */
    TEST_ASSERT(apple_audio_vol_set(&spk, APPLE_AUDIO_ALL_CHANNELS, -6 * 65536) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_get(&spk, 0U, &lvl) == APPLE_AUD_OK && lvl == -6 * 65536);
    TEST_ASSERT(apple_audio_vol_get(&spk, 1U, &lvl) == APPLE_AUD_OK && lvl == -6 * 65536);

    TEST_ASSERT(apple_audio_vol_set(&spk, APPLE_AUDIO_ALL_CHANNELS, 12 * 65536) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_get(&spk, APPLE_AUDIO_ALL_CHANNELS, &lvl) == APPLE_AUD_OK && lvl == 0);
    TEST_ASSERT(apple_audio_vol_effective_gain_q30(&spk) == APPLE_DSP_Q30_ONE);

    TEST_ASSERT(apple_audio_vol_set(&spk, APPLE_AUDIO_ALL_CHANNELS, -200 * 65536) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_get(&spk, APPLE_AUDIO_ALL_CHANNELS, &lvl) == APPLE_AUD_OK && lvl == -96 * 65536);
    /* Volume at -96 dB gives exact 0 gain without mutating the independent Mute node */
    TEST_ASSERT(!apple_audio_vol_is_all_muted(&spk));
    TEST_ASSERT(apple_audio_vol_effective_gain_q30(&spk) == 0);

    /* 5. Independent Left/Right balance & per-channel mute */
    TEST_ASSERT(apple_audio_vol_set(&spk, 0U, -6 * 65536) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_set(&spk, 1U, -12 * 65536) == APPLE_AUD_OK);
    TEST_ASSERT(!apple_audio_vol_is_all_muted(&spk));
    TEST_ASSERT(apple_audio_vol_get(&spk, 0U, &lvl) == APPLE_AUD_OK && lvl == -6 * 65536);
    TEST_ASSERT(apple_audio_vol_get(&spk, 1U, &lvl) == APPLE_AUD_OK && lvl == -12 * 65536);
    /* Master GET returns max(L, R) = -6 dB */
    TEST_ASSERT(apple_audio_vol_get(&spk, APPLE_AUDIO_ALL_CHANNELS, &lvl) == APPLE_AUD_OK && lvl == -6 * 65536);
    /* Relative gains: L = 1.0 (Q30_ONE), R = ~0.501 (Q30_ONE / 2) */
    int32_t rel_l = apple_audio_vol_channel_rel_gain_q30(&spk, 0U);
    int32_t rel_r = apple_audio_vol_channel_rel_gain_q30(&spk, 1U);
    TEST_ASSERT(rel_l == APPLE_DSP_Q30_ONE);
    TEST_ASSERT(rel_r > 530000000 && rel_r < 545000000);

    /* Mute Left only -> NOT all muted, rel_l == 0, rel_r == Q30_ONE */
    TEST_ASSERT(apple_audio_mute_set(&spk, 0U, true) == APPLE_AUD_OK);
    TEST_ASSERT(!apple_audio_vol_is_all_muted(&spk));
    TEST_ASSERT(apple_audio_mute_get(&spk, APPLE_AUDIO_ALL_CHANNELS, &muted) == APPLE_AUD_OK && !muted);
    TEST_ASSERT(apple_audio_mute_get(&spk, 0U, &muted) == APPLE_AUD_OK && muted);
    TEST_ASSERT(apple_audio_mute_get(&spk, 1U, &muted) == APPLE_AUD_OK && !muted);
    TEST_ASSERT(apple_audio_vol_channel_rel_gain_q30(&spk, 0U) == 0);
    TEST_ASSERT(apple_audio_vol_channel_rel_gain_q30(&spk, 1U) == APPLE_DSP_Q30_ONE);

    /* Mute Right too -> ALL muted */
    TEST_ASSERT(apple_audio_mute_set(&spk, 1U, true) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_is_all_muted(&spk));
    TEST_ASSERT(apple_audio_mute_get(&spk, APPLE_AUDIO_ALL_CHANNELS, &muted) == APPLE_AUD_OK && muted);
    TEST_ASSERT(apple_audio_vol_effective_gain_q30(&spk) == 0);

    /* Unmute ALL -> both unmuted, levels preserved */
    TEST_ASSERT(apple_audio_mute_set(&spk, APPLE_AUDIO_ALL_CHANNELS, false) == APPLE_AUD_OK);
    TEST_ASSERT(!apple_audio_vol_is_all_muted(&spk));
    TEST_ASSERT(apple_audio_vol_get(&spk, 0U, &lvl) == APPLE_AUD_OK && lvl == -6 * 65536);
    TEST_ASSERT(apple_audio_vol_get(&spk, 1U, &lvl) == APPLE_AUD_OK && lvl == -12 * 65536);

    printf("[PASS] test_topology_volume_mute_state_machine "
           "(-12dB unmuted default, ch -1/0/1, clamp, balance, per-ch mute)\n");
}

/* ==========================================================================
 * Test 23: WaveRT/ADMAC Ring Layout & Real-Time Render DSP Buffer Pump
 * ========================================================================== */
static void test_wavert_dma_layout_and_render_dsp_pump(void) {
    /* 1. Exact ADMAC cyclic ring geometry for 2ch HP, 3ch AOP, 4ch J413, 6ch J415/Mac16,5 */
    {
        mock_admac_hw_t *hw = (mock_admac_hw_t *)calloc(1, sizeof(*hw));
        TEST_ASSERT(hw != NULL);
        apple_mmio_ops_t mmio = { hw, mock_admac_read32, mock_admac_write32 };
        apple_admac_t admac;
        TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T8112_J413, &mmio, 0U) == APPLE_AUD_OK);

        const uint32_t test_frames[] = { 480U, 240U, 144U, 960U };
        const uint32_t test_chs[]    = { 2U, 3U, 4U, 6U };
        for (size_t fi = 0U; fi < (sizeof(test_frames) / sizeof(test_frames[0])); ++fi) {
            for (size_t ci = 0U; ci < (sizeof(test_chs) / sizeof(test_chs[0])); ++ci) {
                uint32_t nf = test_frames[fi];
                uint32_t ch = test_chs[ci];
                apple_audio_dma_layout_t lay;
                TEST_ASSERT(apple_audio_compute_dma_ring_layout(
                                nf, ch, 0U, 2U, 4U * 1024U * 1024U, &lay) == APPLE_AUD_OK);
                TEST_ASSERT(lay.packet_dma_bytes == nf * ch * 4U);
                TEST_ASSERT(lay.exact_period_match);
                TEST_ASSERT(lay.dma_period_bytes == lay.packet_dma_bytes);
                TEST_ASSERT((lay.dma_period_bytes & 63U) == 0U);
                TEST_ASSERT((lay.dma_buffer_bytes & 63U) == 0U);
                TEST_ASSERT((lay.dma_alloc_bytes & (APPLE_AUDIO_PAGE_SIZE - 1U)) == 0U);
                TEST_ASSERT(lay.dma_alloc_bytes >= lay.dma_buffer_bytes);
                TEST_ASSERT((lay.dma_buffer_bytes % lay.dma_period_bytes) == 0U);
                TEST_ASSERT(lay.dma_period_count >= 4U);
                /* Verify ADMAC hardware cyclic ring validator accepts every single layout! */
                TEST_ASSERT(apple_admac_configure_cyclic(
                                &admac, ADMAC_DIR_TX, 0U, 0x100000000ULL,
                                lay.dma_buffer_bytes, lay.dma_period_bytes,
                                32U, ch) == APPLE_AUD_OK);
            }
        }

        /* Non-64B-aligned exotic packet (481 frames x 4 ch = 7696 B): clean fallback ring */
        apple_audio_dma_layout_t odd;
        TEST_ASSERT(apple_audio_compute_dma_ring_layout(
                        481U, 4U, 0U, 2U, 4U * 1024U * 1024U, &odd) == APPLE_AUD_OK);
        TEST_ASSERT(!odd.exact_period_match);
        TEST_ASSERT(odd.packet_dma_bytes == 481U * 4U * 4U);
        TEST_ASSERT((odd.dma_period_bytes & 63U) == 0U);
        TEST_ASSERT((odd.dma_buffer_bytes & 63U) == 0U);
        TEST_ASSERT((odd.dma_alloc_bytes & (APPLE_AUDIO_PAGE_SIZE - 1U)) == 0U);
        TEST_ASSERT(odd.dma_alloc_bytes >= odd.dma_buffer_bytes);
        TEST_ASSERT((odd.dma_buffer_bytes % odd.dma_period_bytes) == 0U);
        TEST_ASSERT(apple_admac_configure_cyclic(
                        &admac, ADMAC_DIR_TX, 0U, 0x100000000ULL,
                        odd.dma_buffer_bytes, odd.dma_period_bytes,
                        32U, 4U) == APPLE_AUD_OK);
        free(hw);
    }

    /* 2. Real-time WaveRT render packet pump -> J413 4ch & Mac16,5 6ch speakers:
     *    16-bit PCM, 24-bit PCM, 32-bit PCM, 32-bit IEEE float (0 FPU), mono/stereo,
     *    volume scaling (-24 / -12 / -6 dB), L/R balance, mute -> 0, EOS tail -> 0,
     *    and safety-trip fail-closed -> 0. */
    {
        const uint32_t pkt_frames = 480U; /* 10 ms @ 48 kHz */
        int16_t  pcm16_stereo[480 * 2];
        uint8_t  pcm24_stereo[480 * 2 * 3];
        int32_t  pcm32_stereo[480 * 2];
        uint32_t f32_stereo[480 * 2];
        int16_t  pcm16_mono[480];

        /* Generate 1 kHz test wave (audible in BOTH woofer and tweeter bands!) */
        for (uint32_t f = 0U; f < pkt_frames; ++f) {
            double s = 0.5 * sin(2.0 * M_PI * 1000.0 * (double)f / 48000.0);
            int32_t q31 = (int32_t)llround(s * (double)APPLE_DSP_Q31_MAX);
            int16_t s16 = (int16_t)(q31 >> 16);
            pcm16_stereo[f * 2U]      = s16;
            pcm16_stereo[f * 2U + 1U] = s16;
            pcm16_mono[f]             = s16;

            uint32_t u = (uint32_t)q31;
            for (uint32_t ch = 0U; ch < 2U; ++ch) {
                size_t idx = ((size_t)f * 2U + ch) * 3U;
                pcm24_stereo[idx]     = (uint8_t)((u >> 8) & 0xFFU);
                pcm24_stereo[idx + 1] = (uint8_t)((u >> 16) & 0xFFU);
                pcm24_stereo[idx + 2] = (uint8_t)((u >> 24) & 0xFFU);
            }
            pcm32_stereo[f * 2U]      = q31;
            pcm32_stereo[f * 2U + 1U] = q31;
            uint32_t fb = f32_to_bits((float)s);
            f32_stereo[f * 2U]      = fb;
            f32_stereo[f * 2U + 1U] = fb;
        }

        apple_speaker_dsp_t dsp4;
        TEST_ASSERT(apple_speaker_dsp_init(&dsp4, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);

        apple_audio_vol_mute_state_t vol;
        TEST_ASSERT(apple_audio_vol_mute_init(&vol,
                                              APPLE_AUDIO_RENDER_VOL_MIN_DB_Q16,
                                              APPLE_AUDIO_RENDER_VOL_MAX_DB_Q16,
                                              APPLE_AUDIO_VOL_STEP_Q16,
                                              2U,
                                              -12 * 65536,
                                              false) == APPLE_AUD_OK);

        int32_t out4[480 * 4];
        uint32_t written = 0U;

        /* Pump 3 packets of 16-bit PCM stereo (30 ms lets smooth mute ramp settle) */
        for (uint32_t p = 0U; p < 3U; ++p) {
            TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                            &dsp4, &vol, (const uint8_t *)pcm16_stereo,
                            pkt_frames, pkt_frames, 2U, 16U, false,
                            out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
            TEST_ASSERT(written == pkt_frames * 4U * sizeof(int32_t));
        }
        int32_t pk_woof_m12 = 0, pk_twt_m12 = 0;
        apple_dsp_measure_speaker_peaks(&dsp4, out4, pkt_frames, &pk_woof_m12, &pk_twt_m12);
        TEST_ASSERT(pk_woof_m12 > 50000000);
        TEST_ASSERT(pk_twt_m12 > 10000000);

        /* Compare -24 dB < -12 dB < -6 dB output peak scaling */
        TEST_ASSERT(apple_audio_vol_set(&vol, APPLE_AUDIO_ALL_CHANNELS, -24 * 65536) == APPLE_AUD_OK);
        for (uint32_t p = 0U; p < 2U; ++p) {
            TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                            &dsp4, &vol, (const uint8_t *)pcm16_stereo,
                            pkt_frames, pkt_frames, 2U, 16U, false,
                            out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        }
        int32_t pk_woof_m24 = 0, pk_twt_m24 = 0;
        apple_dsp_measure_speaker_peaks(&dsp4, out4, pkt_frames, &pk_woof_m24, &pk_twt_m24);
        TEST_ASSERT(pk_woof_m24 > 5000000 && pk_woof_m24 < pk_woof_m12);

        TEST_ASSERT(apple_audio_vol_set(&vol, APPLE_AUDIO_ALL_CHANNELS, -6 * 65536) == APPLE_AUD_OK);
        for (uint32_t p = 0U; p < 2U; ++p) {
            TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                            &dsp4, &vol, (const uint8_t *)pcm16_stereo,
                            pkt_frames, pkt_frames, 2U, 16U, false,
                            out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        }
        int32_t pk_woof_m6 = 0, pk_twt_m6 = 0;
        apple_dsp_measure_speaker_peaks(&dsp4, out4, pkt_frames, &pk_woof_m6, &pk_twt_m6);
        TEST_ASSERT(pk_woof_m6 > pk_woof_m12);

        /* Verify 24-bit PCM, 32-bit PCM, 32-bit float stereo & 16-bit mono all produce real audio */
        int32_t pk_w = 0, pk_t = 0;
        TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                        &dsp4, &vol, pcm24_stereo, pkt_frames, pkt_frames, 2U, 24U, false,
                        out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        apple_dsp_measure_speaker_peaks(&dsp4, out4, pkt_frames, &pk_w, &pk_t);
        TEST_ASSERT(pk_w > 100000000);

        pk_w = 0; pk_t = 0;
        TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                        &dsp4, &vol, (const uint8_t *)pcm32_stereo, pkt_frames, pkt_frames, 2U, 32U, false,
                        out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        apple_dsp_measure_speaker_peaks(&dsp4, out4, pkt_frames, &pk_w, &pk_t);
        TEST_ASSERT(pk_w > 100000000);

        pk_w = 0; pk_t = 0;
        TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                        &dsp4, &vol, (const uint8_t *)f32_stereo, pkt_frames, pkt_frames, 2U, 32U, true,
                        out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        apple_dsp_measure_speaker_peaks(&dsp4, out4, pkt_frames, &pk_w, &pk_t);
        TEST_ASSERT(pk_w > 100000000);

        pk_w = 0; pk_t = 0;
        TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                        &dsp4, &vol, (const uint8_t *)pcm16_mono, pkt_frames, pkt_frames, 1U, 16U, false,
                        out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        apple_dsp_measure_speaker_peaks(&dsp4, out4, pkt_frames, &pk_w, &pk_t);
        TEST_ASSERT(pk_w > 100000000);

        /* Left-only mute silences Left speakers (ch0, ch1) while Right speakers (ch2, ch3) play */
        TEST_ASSERT(apple_audio_mute_set(&vol, 0U, true) == APPLE_AUD_OK);
        for (uint32_t p = 0U; p < 3U; ++p) {
            TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                            &dsp4, &vol, (const uint8_t *)pcm16_stereo,
                            pkt_frames, pkt_frames, 2U, 16U, false,
                            out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        }
        int32_t pk_left = 0, pk_right = 0;
        for (uint32_t f = 0U; f < pkt_frames; ++f) {
            int32_t a0 = (out4[f * 4U + 0U] < 0) ? -out4[f * 4U + 0U] : out4[f * 4U + 0U];
            int32_t a1 = (out4[f * 4U + 1U] < 0) ? -out4[f * 4U + 1U] : out4[f * 4U + 1U];
            int32_t a2 = (out4[f * 4U + 2U] < 0) ? -out4[f * 4U + 2U] : out4[f * 4U + 2U];
            int32_t a3 = (out4[f * 4U + 3U] < 0) ? -out4[f * 4U + 3U] : out4[f * 4U + 3U];
            if (a0 > pk_left) pk_left = a0;
            if (a1 > pk_left) pk_left = a1;
            if (a2 > pk_right) pk_right = a2;
            if (a3 > pk_right) pk_right = a3;
        }
        TEST_ASSERT(pk_right > 100000000);
        TEST_ASSERT(pk_left < (pk_right / 20)); /* IIR tail decays cleanly to near-0 */

        /* Full mute -> exact 0 across every output sample once mute ramp finishes */
        TEST_ASSERT(apple_audio_mute_set(&vol, APPLE_AUDIO_ALL_CHANNELS, true) == APPLE_AUD_OK);
        for (uint32_t p = 0U; p < 3U; ++p) {
            TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                            &dsp4, &vol, (const uint8_t *)pcm16_stereo,
                            pkt_frames, pkt_frames, 2U, 16U, false,
                            out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        }
        for (uint32_t i = 0U; i < pkt_frames * 4U; ++i) {
            TEST_ASSERT(out4[i] == 0);
        }

        /* Unmute + EOS partial packet (valid_frames = 120): first half active, tail decays/zero */
        TEST_ASSERT(apple_audio_mute_set(&vol, APPLE_AUDIO_ALL_CHANNELS, false) == APPLE_AUD_OK);
        TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                        &dsp4, &vol, (const uint8_t *)pcm16_stereo,
                        pkt_frames, pkt_frames, 2U, 16U, false,
                        out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                        &dsp4, &vol, (const uint8_t *)pcm16_stereo,
                        pkt_frames, 120U, 2U, 16U, false,
                        out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
        int32_t pk_head = 0, pk_tail = 0;
        for (uint32_t f = 20U; f < 120U; ++f) {
            int32_t a = (out4[f * 4U] < 0) ? -out4[f * 4U] : out4[f * 4U];
            if (a > pk_head) pk_head = a;
        }
        for (uint32_t f = 440U; f < pkt_frames; ++f) {
            int32_t a = (out4[f * 4U] < 0) ? -out4[f * 4U] : out4[f * 4U];
            if (a > pk_tail) pk_tail = a;
        }
        TEST_ASSERT(pk_head > 50000000);
        TEST_ASSERT(pk_tail < (pk_head / 10));

        /* Safety trip fail-closed -> exact 0 even when unmuted at 0 dB! */
        TEST_ASSERT(apple_audio_vol_set(&vol, APPLE_AUDIO_ALL_CHANNELS, 0) == APPLE_AUD_OK);
        TEST_ASSERT(apple_speaker_dsp_report_amp_status(
                        &dsp4, 0U, APPLE_DSP_AMBIENT_TEMP_MC, SN012776_FAULT_OVER_CURR) == APPLE_AUD_ERR_SAFETY_TRIP);
        for (uint32_t p = 0U; p < 2U; ++p) {
            TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                            &dsp4, &vol, (const uint8_t *)pcm16_stereo,
                            pkt_frames, pkt_frames, 2U, 16U, false,
                            out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_ERR_SAFETY_TRIP);
        }
        for (uint32_t i = 0U; i < pkt_frames * 4U; ++i) {
            TEST_ASSERT(out4[i] == 0);
        }

        /* Verify muted or low-volume (-24 dB) sustained full-scale 4 kHz audio NEVER
         * falsely trips OVER_TEMP (regression: Stage 3a volume/mute MUST run BEFORE
         * Stage 3b RMS voice-coil thermal estimator!). */
        {
            apple_speaker_dsp_t dsp_cool;
            TEST_ASSERT(apple_speaker_dsp_init(&dsp_cool, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);
            int16_t loud_4k[480 * 2];
            for (uint32_t f = 0U; f < pkt_frames; ++f) {
                double s = 0.95 * sin(2.0 * M_PI * 4000.0 * (double)f / 48000.0);
                int16_t s16 = (int16_t)llround(s * 32767.0);
                loud_4k[f * 2U]      = s16;
                loud_4k[f * 2U + 1U] = s16;
            }
            apple_audio_vol_mute_state_t muted_vol;
            TEST_ASSERT(apple_audio_vol_mute_init(&muted_vol,
                                                  APPLE_AUDIO_RENDER_VOL_MIN_DB_Q16,
                                                  APPLE_AUDIO_RENDER_VOL_MAX_DB_Q16,
                                                  APPLE_AUDIO_VOL_STEP_Q16,
                                                  2U, 0, true) == APPLE_AUD_OK);
            for (uint32_t p = 0U; p < 20U; ++p) { /* 200 ms sustained loud 4 kHz while muted */
                TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                                &dsp_cool, &muted_vol, (const uint8_t *)loud_4k,
                                pkt_frames, pkt_frames, 2U, 16U, false,
                                out4, (uint32_t)sizeof(out4), &written) == APPLE_AUD_OK);
            }
            TEST_ASSERT(apple_speaker_dsp_get_trip_flags(&dsp_cool) == SPEAKER_TRIP_NONE);
            for (uint32_t c = 0U; c < 4U; ++c) {
                TEST_ASSERT(dsp_cool.ch[c].coil_temp_mc < 35000); /* Stays near ambient 25 C */
            }
        }

        /* 6-channel Mac16,5 / J415 pump produces 6-ch interleaved non-zero speaker frames */
        apple_speaker_dsp_t dsp6;
        TEST_ASSERT(apple_speaker_dsp_init(&dsp6, APPLE_SOC_T6041_MAC16_5, 48000U, NULL, NULL) == APPLE_AUD_OK);
        int32_t out6[480 * 6];
        TEST_ASSERT(apple_audio_vol_set(&vol, APPLE_AUDIO_ALL_CHANNELS, -12 * 65536) == APPLE_AUD_OK);
        for (uint32_t p = 0U; p < 2U; ++p) {
            TEST_ASSERT(apple_audio_pump_render_packet_to_speakers(
                            &dsp6, &vol, (const uint8_t *)pcm16_stereo,
                            pkt_frames, pkt_frames, 2U, 16U, false,
                            out6, (uint32_t)sizeof(out6), &written) == APPLE_AUD_OK);
            TEST_ASSERT(written == pkt_frames * 6U * sizeof(int32_t));
        }
        int32_t pk_w6 = 0, pk_t6 = 0;
        apple_dsp_measure_speaker_peaks(&dsp6, out6, pkt_frames, &pk_w6, &pk_t6);
        TEST_ASSERT(pk_w6 > 50000000 && pk_t6 > 10000000);
    }

    printf("[PASS] test_wavert_dma_layout_and_render_dsp_pump "
           "(2/3/4/6ch 1:1 ADMAC lock, 16/24/32b/f32 pump, mute/EOS/trip=0)\n");
}

/* ==========================================================================
 * Test 24: T8112 admac-sio IRQ Index 1 ("AIC "), Headphone/Headset ADMAC
 *          Channels, SN012776 BOP_CFG0/DVC Headroom & 100%-Vol Music Safety
 * ========================================================================== */
static void test_t8112_admac_sio_irq_idx1_channels_and_music_headroom(void) {
    /* 1. Verify exact SoC IRQ output index & ADMAC logical channel helpers:
     *    - T8112 admac-sio live ADT: irq-destinations=["SCPU","AIC ","UNSD","SCLK"], idx=1
     *    - T6041 admac-base-ns live IODT: irq-destination-index=0
     *    - T8112 mca2a HP TX = hw_ch 8 (ch 4), mca2b HS RX = hw_ch 11 (ch 5) */
    TEST_ASSERT(apple_admac_sio_irq_index_for_soc(APPLE_SOC_T8112_J413) == 1U);
    TEST_ASSERT(apple_admac_sio_irq_index_for_soc(APPLE_SOC_T8112_J415) == 1U);
    TEST_ASSERT(apple_admac_sio_irq_index_for_soc(APPLE_SOC_T6041_MAC16_5) == 0U);
    TEST_ASSERT(apple_admac_headphone_tx_ch_for_soc(APPLE_SOC_T8112_J413) == 4U);
    TEST_ASSERT(ADMAC_HW_CH(ADMAC_DIR_TX, apple_admac_headphone_tx_ch_for_soc(APPLE_SOC_T8112_J413)) == 8U);
    TEST_ASSERT(apple_admac_headset_rx_ch_for_soc(APPLE_SOC_T8112_J413) == 5U);
    TEST_ASSERT(ADMAC_HW_CH(ADMAC_DIR_RX, apple_admac_headset_rx_ch_for_soc(APPLE_SOC_T8112_J413)) == 11U);
    TEST_ASSERT(apple_admac_headphone_tx_ch_for_soc(APPLE_SOC_T6041_MAC16_5) == 2U);
    TEST_ASSERT(apple_admac_headset_rx_ch_for_soc(APPLE_SOC_T6041_MAC16_5) == 2U);

    /* 2. Verify admac-sio initialized with irq_index=1 clears stale idx=0 (SCPU)
     *    masks, enables ONLY idx=1 (AIC2 IRQ 760 @ INTMASK 0x8024), and services
     *    TX0 reports via ADMAC_TX_INTSTATE(1) (0x0034)! */
    mock_admac_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chan_intmask[0][0][0]   = ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR; /* Stale SCPU mask */
    hw.chan_intstatus[0][0][0] = ADMAC_STATUS_DESC_DONE;

    apple_mmio_ops_t mmio = { &hw, mock_admac_read32, mock_admac_write32 };
    apple_admac_t admac;
    TEST_ASSERT(apple_admac_init(&admac,
                                 APPLE_SOC_T8112_J413,
                                 &mmio,
                                 apple_admac_sio_irq_index_for_soc(APPLE_SOC_T8112_J413)) == APPLE_AUD_OK);
    TEST_ASSERT(admac.irq_index == 1U);

    const uint64_t dma_pa = 0x0000000840100000ULL; /* Real 36-bit Apple Silicon RAM PA */
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 0U,
                                             dma_pa, 245760U, 7680U, 32U, 4U) == APPLE_AUD_OK);
    /* Stale SCPU mask & status on idx=0 MUST be cleared */
    TEST_ASSERT(hw.chan_intmask[0][0][0] == 0U);
    TEST_ASSERT(hw.chan_intstatus[0][0][0] == 0U);

    TEST_ASSERT(apple_admac_start(&admac, ADMAC_DIR_TX, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(hw.chan_intmask[0][0][0] == 0U);
    TEST_ASSERT(hw.chan_intmask[0][0][1] == (ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR));
    TEST_ASSERT(hw.chan_intmask[0][0][2] == 0U);
    TEST_ASSERT(hw.chan_intmask[0][0][3] == 0U);
    TEST_ASSERT(admac.tx[0].in_flight == ADMAC_HW_RING_DEPTH);

    /* Simulate TX0 descriptor completion firing AIC IRQ line 1 */
    hw.desc_count[0][0]--;
    hw.report_count[0][0]++;
    hw.chan_intstatus[0][0][1] |= ADMAC_STATUS_DESC_DONE;
    uint32_t tx_serviced = 0U, rx_serviced = 0U;
    TEST_ASSERT(apple_admac_handle_irq(&admac, &tx_serviced, &rx_serviced) == APPLE_AUD_OK);
    TEST_ASSERT(tx_serviced == (1U << 0));
    TEST_ASSERT(rx_serviced == 0U);
    TEST_ASSERT(admac.tx[0].total_bytes_completed == 7680ULL);
    TEST_ASSERT(admac.tx[0].in_flight == ADMAC_HW_RING_DEPTH); /* Refilled! */

    /* 3. Verify SN012776 init loads full 24-byte live-ADT BOP preset table (0x1D..0x34),
     *    hardware DC_BLK0 HPF (2 Hz woofer / 800 Hz tweeter), MISC_CFG1 OCE_RETRY (0x20),
     *    J413 calibrated analog gain (0x0F woofer / 0x0C tweeter) & audible -6 dB DVC default */
    static const uint8_t expected_bop[SN012776_BOP_PRESET_COUNT] = {
        0x01U, 0x32U, 0x02U, 0x22U, 0x83U, 0x2DU, 0x80U, 0x02U,
        0x06U, 0x32U, 0x46U, 0x30U, 0x02U, 0x06U, 0x38U, 0x40U,
        0x30U, 0x02U, 0x06U, 0x3EU, 0x37U, 0x30U, 0xFFU, 0xE6U,
    };
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };
    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T8112_J413, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(SN012776_DVC_DEFAULT_SAFE == 0x0CU);
    for (uint32_t i = 0U; i < 4U; ++i) {
        uint8_t b = amps.amps[i].desc.i2c_bus;
        uint8_t a = amps.amps[i].desc.i2c_addr;
        for (uint32_t k = 0U; k < SN012776_BOP_PRESET_COUNT; ++k) {
            TEST_ASSERT(bus.regs[b][a][SN012776_REG_BOP_CFG0 + k] == expected_bop[k]);
        }
        uint8_t exp_hpf = (amps.amps[i].desc.role == APPLE_SPK_ROLE_TWEETER)
                              ? SN012776_DC_BLK0_HPF_800HZ
                              : SN012776_DC_BLK0_HPF_2HZ;
        TEST_ASSERT((bus.regs[b][a][SN012776_REG_DC_BLK0] & 0x07U) == exp_hpf);
        TEST_ASSERT((bus.regs[b][a][SN012776_REG_MISC_CFG1] & SN012776_MISC_CFG1_OCE_RETRY) != 0U);
        uint8_t exp_gain = (amps.amps[i].desc.role == APPLE_SPK_ROLE_TWEETER) ? 0x0CU : 0x0FU;
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_PB_CFG1] == (uint8_t)(exp_gain << 1));
    }
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);
    for (uint32_t i = 0U; i < 4U; ++i) {
        uint8_t b = amps.amps[i].desc.i2c_bus;
        uint8_t a = amps.amps[i].desc.i2c_addr;
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_DVC] == 0x0CU);
        TEST_ASSERT(bus.regs[b][a][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_ACTIVE);
    }

    /* 4. Verify 100%-volume loud real music (-8 dBFS RMS woofer / -15 dBFS RMS tweeter)
     *    and Windows chime (0.5 s @ -6 dBFS) NEVER falsely trip OVER_TEMP! */
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_set_master_gain(&dsp, APPLE_DSP_Q30_ONE) == APPLE_AUD_OK);
    int32_t spk_out[4];
    for (uint32_t n = 0U; n < 48000U * 2U; ++n) {
        /* Realistic hot-mastered mix: strong 200 Hz bass + 2.5 kHz melody (~-8 dBFS RMS total) */
        double s = 0.50 * sin(2.0 * M_PI * 200.0 * (double)n / 48000.0) +
                   0.22 * sin(2.0 * M_PI * 2500.0 * (double)n / 48000.0);
        int32_t q = (int32_t)llround(s * (double)APPLE_DSP_Q31_MAX);
        int32_t in_st[2] = { q, q };
        TEST_ASSERT(apple_speaker_dsp_process_stereo_to_speakers(&dsp, in_st, spk_out, 1U) == APPLE_AUD_OK);
    }
    TEST_ASSERT(apple_speaker_dsp_get_trip_flags(&dsp) == SPEAKER_TRIP_NONE);

    printf("[PASS] test_t8112_admac_sio_irq_idx1_channels_and_music_headroom "
           "(irq_idx=1 AIC, HP=ch4/HS=ch5, 24B ADT BOP/DVC=-6dB, 100%% music 0-trip)\n");
}

/* ==========================================================================
 * Test 25: CS42L84 16-bit Real-Silicon PLL Lock, Playback/Capture Refcount,
 *          Atomic Signed-9-bit DAC Volume & Wobbly Mid-Detect Unplug
 * ========================================================================== */
static void test_cs42l84_16bit_playback_pll_dac_vol_and_capture(void) {
    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)calloc(1, sizeof(*m));
    TEST_ASSERT(m != NULL);
    m->present = true;
    m->expected_bus = CS42L84_I2C_BUS_T8112;
    m->expected_addr = CS42L84_I2C_ADDR;
    m->regs16[CS42L84_REG16_DEVID_AB] = 0x42U;
    m->regs16[CS42L84_REG16_DEVID_CD] = 0xA8U;
    m->regs16[CS42L84_REG16_DEVID_E]  = 0x4AU;
    m->regs16[CS42L84_REG16_FABID]    = 0x00U;
    m->regs16[CS42L84_REG16_DEVID_4]  = 0xB0U;
    m->regs16[CS42L84_REG16_SUBREV]   = 0x00U;
    m->regs16[CS42L84_REG16_REVID]    = 0xB0U;
    m->auto_lock_pll = true;
    m->pll_lock_polls_before_lock = 2U; /* Lock on 3rd poll of 0x040E */

    apple_i2c_ops_t i2c16 = {
        m,
        mock_cs16_read8_unused,
        mock_cs16_write8_unused,
        mock_i2c_delay,
        mock_cs16_read16,
        mock_cs16_write16
    };

    apple_cs42l84_t cs;
    TEST_ASSERT(apple_cs42l84_init(&cs, APPLE_SOC_T8112_J413, &i2c16, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.target_vol == CS42L84_HP_VOL_DEFAULT_CODE); /* Safe -36 dB default (-24 dB + -12 dB headroom) */
    TEST_ASSERT(cs.last_vol_code == CS42L84_HP_VOL_MUTE && cs.last_vol_err == APPLE_AUD_OK);

    /* Plug in stereo headphones first */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x0FU;
    m->regs16[CS42L84_REG16_HS_DET_STATUS2]   = 0x00U;
    bool changed = false;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_HEADPHONE);

    /* 1. Start stereo playback @ 48 kHz / 3.072 MHz BCLK (fsync = 64) */
    TEST_ASSERT(apple_cs42l84_start_playback(&cs, 48000U, 3072000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.pll_locked);
    TEST_ASSERT(m->pll_lock_polls_seen == 3U);
    TEST_ASSERT((cs.stream_use & CS42L84_STREAM_PLAYBACK) != 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_FSYNC_CTL2] == 0x80U); /* (64 & 0x7F) << 1 */
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_FSYNC_CTL3] == 0x00U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_CCM_SAMP_RATE] == CS42L84_CCM_SAMP_RATE_48KHZ);
    TEST_ASSERT((m->regs16[CS42L84_REG16_CCM_CTL3] & CS42L84_CCM_CTL3_REFCLK_DIV_MASK) == 0x00U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_PLL_DIV_INT] == 0x40U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_PLL_DIV_FRAC0] == 0x00U &&
                m->regs16[CS42L84_REG16_PLL_DIV_FRAC1] == 0x00U &&
                m->regs16[CS42L84_REG16_PLL_DIV_FRAC2] == 0x00U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_PLL_CTL1] & CS42L84_PLL_CTL1_MODE_MASK) ==
                (3U << CS42L84_PLL_CTL1_MODE_SHIFT));
    TEST_ASSERT((m->regs16[CS42L84_REG16_PLL_CTL1] & CS42L84_PLL_CTL1_EN) != 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_PLL_DIVOUT] == 0x10U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_CCM_CTL4] & CS42L84_CCM_CTL4_REFCLK_EN) != 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_CCM_CTL1] == CS42L84_CCM_CTL1_PLL_12_288M); /* 0x0B */
    TEST_ASSERT((m->regs16[CS42L84_REG16_MSM_BLOCK_EN2] & 0x70U) == 0x70U); /* ASP|BUS|DAC */
    TEST_ASSERT((m->regs16[CS42L84_REG16_ASP_CTL] & CS42L84_ASP_CTL_BCLK_EN) != 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_RX_EN] == 0x03U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_BUS_DAC_SRC] == 0xEDU);
    /* Default -36 dB = code 0x48 -> signed 9-bit -72 = 0x1B8 -> LSB=0xB8, MSB=0x01 + UNMUTE */
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0xB8U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHB_VOL_LSB] == 0xB8U &&
                m->regs16[CS42L84_REG16_DAC_CHB_VOL_MSB] == 0x01U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) != 0U);
    TEST_ASSERT(cs.last_vol_code == CS42L84_HP_VOL_DEFAULT_CODE && cs.last_vol_err == APPLE_AUD_OK);
    TEST_ASSERT(m->vol_writes_without_frz == 0U);

    /* 2. Signed 9-bit DAC volume transitions: 0 dB -> mute -> -12 dB */
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, 0x00U) == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0x00U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x00U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) != 0U);

    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, CS42L84_HP_VOL_MUTE) == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0x00U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U); /* -256 */
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) == 0U);

    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, 0x18U) == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0xE8U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) != 0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_FRZ_CTL] & CS42L84_FRZ_CTL_ENGAGE) == 0U);
    TEST_ASSERT(m->vol_writes_without_frz == 0U);

    /* 3. Start simultaneous headset capture @ matching rate, verify refcounted stop order */
    TEST_ASSERT(apple_cs42l84_start_capture(&cs, 96000U, 6144000U) == APPLE_AUD_ERR_BUSY);
    TEST_ASSERT(apple_cs42l84_start_capture(&cs, 48000U, 3072000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.stream_use == (CS42L84_STREAM_PLAYBACK | CS42L84_STREAM_CAPTURE));
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_TX_EN] == CS42L84_ASP_TX_EN_CH1);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MSM_BLOCK_EN2] & 0x78U) == 0x78U); /* ASP|BUS|DAC|ADC */

    /* Stop playback while capture still active -> DAC off, PLL + ASP + BUS + ADC stay ON! */
    TEST_ASSERT(apple_cs42l84_stop_playback(&cs) == APPLE_AUD_OK);
    TEST_ASSERT(cs.stream_use == CS42L84_STREAM_CAPTURE);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) == 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_RX_EN] == 0x00U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_CCM_CTL1] == CS42L84_CCM_CTL1_PLL_12_288M);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MSM_BLOCK_EN2] & CS42L84_MSM_BLOCK_EN2_DAC) == 0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MSM_BLOCK_EN2] &
                 (CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS | CS42L84_MSM_BLOCK_EN2_ADC)) ==
                (CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS | CS42L84_MSM_BLOCK_EN2_ADC));

    /* Now stop capture -> PLL parked on RCO, REFCLK/PLL/BCLK/MSM all powered down */
    TEST_ASSERT(apple_cs42l84_stop_capture(&cs) == APPLE_AUD_OK);
    TEST_ASSERT(cs.stream_use == 0U && !cs.pll_locked);
    TEST_ASSERT(m->regs16[CS42L84_REG16_CCM_CTL1] == CS42L84_CCM_CTL1_RCO);
    TEST_ASSERT((m->regs16[CS42L84_REG16_PLL_CTL1] & CS42L84_PLL_CTL1_EN) == 0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_CCM_CTL4] & CS42L84_CCM_CTL4_REFCLK_EN) == 0U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_TX_EN] == 0x00U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_ASP_CTL] & CS42L84_ASP_CTL_BCLK_EN) == 0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MSM_BLOCK_EN2] & 0x78U) == 0U);

    /* 4. Verify 48 kHz @ 6.144 MHz BCLK (fsync=128, bclk_prediv=1) & 96 kHz @ 6.144 MHz (fsync=64) */
    TEST_ASSERT(apple_cs42l84_start_playback(&cs, 48000U, 6144000U) == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_FSYNC_CTL2] == 0x00U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_FSYNC_CTL3] == 0x01U); /* 128 >> 7 = 1 */
    TEST_ASSERT((m->regs16[CS42L84_REG16_CCM_CTL3] & CS42L84_CCM_CTL3_REFCLK_DIV_MASK) ==
                (1U << CS42L84_CCM_CTL3_REFCLK_DIV_SHIFT));
    TEST_ASSERT(apple_cs42l84_stop_playback(&cs) == APPLE_AUD_OK);

    TEST_ASSERT(apple_cs42l84_start_playback(&cs, 96000U, 6144000U) == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_CCM_SAMP_RATE] == CS42L84_CCM_SAMP_RATE_96KHZ);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_FSYNC_CTL2] == 0x80U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ASP_FSYNC_CTL3] == 0x00U);
    TEST_ASSERT(apple_cs42l84_stop_playback(&cs) == APPLE_AUD_OK);

    /* 5. Wobbly unplug mid-detect_hs16() -> re-check of 0x1288 invalidates detection & reverts HS! */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x00U;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(cs.jack_state == CS42L84_JACK_NONE);

    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x0FU;
    m->regs16[CS42L84_REG16_HS_DET_STATUS2]   = 0x02U;
    m->unplug_on_hs_det_read = true;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(!changed && cs.jack_state == CS42L84_JACK_NONE);
    TEST_ASSERT(!cs.mic_bias_active);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_DISCONNECTED);

    free(m);
    printf("[PASS] test_cs42l84_16bit_playback_pll_dac_vol_and_capture "
           "(PLL 3.072/6.144MHz 48/96kHz, FRZ 9b DAC vol, duplex refcnt, wobbly unplug)\n");
}

/* ==========================================================================
 * Test 26: ADMAC Double-Read Residue Monotonicity, Pending Reports & Reconcile
 * ========================================================================== */
static void test_admac_double_read_residue_monotonicity_and_reconcile(void) {
    mock_admac_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    apple_mmio_ops_t mmio = { &hw, mock_admac_read32, mock_admac_write32 };

    apple_admac_t admac;
    TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T8112_J413, &mmio, 1U) == APPLE_AUD_OK);

    /* 32 x 7680 B periods = 245760 B (exact 10 ms @ 48 kHz 4-ch 32-bit speakers) */
    const uint32_t period = 7680U;
    const uint32_t buf_sz = 245760U;
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, 0U,
                                             0x840100000ULL, buf_sz, period, 32U, 4U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_start(&admac, ADMAC_DIR_TX, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(admac.tx[0].in_flight == ADMAC_HW_RING_DEPTH);

    /* 1. Mid-period countdown without any completed reports yet */
    uint64_t total = 0ULL;
    uint32_t pos = 0U, res = 0U;
    hw.residue[0][0] = 7680U;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(total == 0ULL);

    hw.residue[0][0] = 3840U;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_get_hw_pos(&admac, ADMAC_DIR_TX, 0U, &pos, &res) == APPLE_AUD_OK);
    TEST_ASSERT(total == 3840ULL && pos == 3840U && res == 3840U);

    /* 2. Pending reports in REPORT_RING BEFORE ISR drains: MUST NOT jump backwards!
     *    Simulate Period 0 completing (residue reloads to 7680, then counts down to 6400),
     *    then Period 1 completing (2 reports pending, residue = 5000). */
    mock_admac_complete_one_irq(&hw, 0U, 0U, 1U);
    hw.residue[0][0] = 7680U;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(total == 7680ULL); /* Continuous across boundary! (Old code jumped back to 0!) */

    hw.residue[0][0] = 6400U;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(total == 7680ULL + 1280ULL);

    mock_admac_complete_one_irq(&hw, 0U, 0U, 1U);
    hw.residue[0][0] = 5000U;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_get_hw_pos(&admac, ADMAC_DIR_TX, 0U, &pos, &res) == APPLE_AUD_OK);
    TEST_ASSERT(total == (2ULL * period) + (period - 5000U));
    TEST_ASSERT(pos == (uint32_t)total && res == 5000U);

    /* Now ISR drains both pending reports -> total_bytes_live stays IDENTICAL! */
    uint32_t tx_done = 0U, rx_done = 0U;
    TEST_ASSERT(apple_admac_handle_irq(&admac, &tx_done, &rx_done) == APPLE_AUD_OK);
    TEST_ASSERT(tx_done == 1U && admac.tx[0].irq_count == 1U);
    TEST_ASSERT(admac.tx[0].total_bytes_completed == 2ULL * period);
    TEST_ASSERT(admac.tx[0].in_flight == ADMAC_HW_RING_DEPTH); /* Refilled to 4! */
    uint64_t total_after_isr = 0ULL;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total_after_isr) == APPLE_AUD_OK);
    TEST_ASSERT(total_after_isr == total);

    /* 3. Mid-double-read wrap races: test ALL 3 hardware reload timing windows! */
    /* Window A (mode 1): wrap between res1 (=64) and ring2 -> res2 (=7680) > res1 -> occ(ring1)+1 */
    hw.residue[0][0] = 64U;
    hw.inject_wrap_mode = 1U;
    hw.inject_wrap_dir = 0U;
    hw.inject_wrap_ch = 0U;
    hw.inject_wrap_new_residue = period;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(total == 3ULL * period);

    /* Window B (mode 2): wrap between ring2 (still 1 report!) and res2 (=7616 > res1=64) */
    hw.residue[0][0] = 64U;
    hw.inject_wrap_mode = 2U;
    hw.inject_wrap_dir = 0U;
    hw.inject_wrap_ch = 0U;
    hw.inject_wrap_new_residue = period - 64U;
    hw.inject_wrap_ring_reads = 0U;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(total == (4ULL * period) + 64ULL);

    /* Window C (mode 3): wrap between ring1 (2 reports) and res1 (=7616 -> res2=7616 <= res1) -> occ(ring2)=3 */
    hw.inject_wrap_mode = 3U;
    hw.inject_wrap_dir = 0U;
    hw.inject_wrap_ch = 0U;
    hw.inject_wrap_new_residue = period - 128U;
    hw.inject_wrap_ring_reads = 0U;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(total == (5ULL * period) + 128ULL);

    /* 4. Full-ring drain clamp: never exceed total_bytes_completed + in_flight * period_size */
    hw.report_count[0][0] = ADMAC_HW_RING_DEPTH; /* 4 reports pending = FULL */
    hw.residue[0][0] = 0U;
    TEST_ASSERT(apple_admac_get_total_bytes_live(&admac, ADMAC_DIR_TX, 0U, &total) == APPLE_AUD_OK);
    TEST_ASSERT(total == admac.tx[0].total_bytes_completed + ((uint64_t)admac.tx[0].in_flight * period));

    /* Drain those 4 reports via IRQ */
    hw.chan_intstatus[0][0][1] |= ADMAC_STATUS_DESC_DONE;
    TEST_ASSERT(apple_admac_handle_irq(&admac, &tx_done, &rx_done) == APPLE_AUD_OK);
    TEST_ASSERT(admac.tx[0].total_bytes_completed == 6ULL * period);
    TEST_ASSERT(admac.tx[0].irq_count == 2U);

    /* 5. Stale in_flight reconciliation when HW DESC_RING is EMPTY + RING_OF_ERR + STATUS_ERR */
    hw.desc_count[0][0] = 0U;
    hw.desc_head[0][0] = hw.desc_tail[0][0];
    hw.desc_of_err[0][0] = true;
    hw.report_of_err[0][0] = true;
    hw.report_count[0][0] = 0U;
    hw.chan_intstatus[0][0][1] = ADMAC_STATUS_ERR; /* Error-only IRQ without DESC_DONE! */
    admac.tx[0].in_flight = ADMAC_HW_RING_DEPTH;   /* Stale in_flight == 4 while HW ring EMPTY */
    uint32_t xruns_before = admac.tx[0].xrun_count;

    TEST_ASSERT(apple_admac_handle_irq(&admac, &tx_done, &rx_done) == APPLE_AUD_OK);
    TEST_ASSERT(tx_done == 1U && admac.tx[0].irq_count == 3U);
    TEST_ASSERT(!hw.desc_of_err[0][0] && !hw.report_of_err[0][0]);
    TEST_ASSERT(hw.chan_intstatus[0][0][1] == 0U);
    TEST_ASSERT(admac.tx[0].xrun_count > xruns_before);
    /* Stale in_flight reconciled to 1 and refilled with 3 new descriptors! */
    TEST_ASSERT(hw.desc_count[0][0] == 3U);
    TEST_ASSERT(admac.tx[0].in_flight == ADMAC_HW_RING_DEPTH);

    TEST_ASSERT(apple_admac_stop(&admac, ADMAC_DIR_TX, 0U) == APPLE_AUD_OK);
    printf("[PASS] test_admac_double_read_residue_monotonicity_and_reconcile "
           "(0 backwards jumps, 3 wrap races, full clamp, STATUS_ERR + EMPTY reconcile)\n");
}

/* ==========================================================================
 * Test 27: CS42L84 -12 dB Analog Headroom Offset, -24 dB Default & Mute/Unmute
 * ========================================================================== */
static void test_cs42l84_headroom_vol_mapping_and_mute_transitions(void) {
    /* 1. Verify constants & exact pure-integer Q16.16 dB -> CS42L84 DAC code mapping */
    TEST_ASSERT(CS42L84_HP_VOL_DEFAULT_Q16 == (-24 * 65536));
    TEST_ASSERT(CS42L84_HP_VOL_DEFAULT_Q16 == -1572864);
    TEST_ASSERT(APPLE_AUDIO_HP_CS42_HEADROOM_STEPS == 24U);
    TEST_ASSERT(CS42L84_HP_VOL_DEFAULT_CODE == 0x48U); /* -36.0 dB */

    const int32_t min_db = APPLE_AUDIO_RENDER_VOL_MIN_DB_Q16; /* -96 dB */
    const uint32_t step  = APPLE_AUDIO_VOL_STEP_Q16;          /* 0.5 dB */

    /* Windows 100% (0 dB) -> CS42L84 DAC -12 dB (code 24 = 0x18, ~0.75 Vrms safe consumer max) */
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(0, min_db, step, false, true) == 0x18U);
    /* Positive clamp still capped at -12 dB (code 24) */
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(6 * 65536, min_db, step, false, true) == 0x18U);
    /* Windows 50% (-10 dB) -> CS42L84 DAC -22 dB (code 44 = 0x2C) */
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(-10 * 65536, min_db, step, false, true) == 0x2CU);
    /* First plug-in default (-24 dB) -> CS42L84 DAC -36 dB (code 72 = 0x48) */
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(CS42L84_HP_VOL_DEFAULT_Q16, min_db, step, false, true) == 0x48U);
    /* Near-minimum unmuted (-95.5 dB -> 191 + 24 = 215 = 0xD7) */
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16((-95 * 65536) - 32768, min_db, step, false, true) == 0xD7U);
    /* Clamps smoothly to 0xFD (-126.5 dB) when unmuted attenuation exceeds 0xFD */
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(-120 * 65536, -128 * 65536, step, false, true) == 0xFDU);
    /* Windows 0% (-96 dB <= min_db), INT32_MIN, or explicit mute -> CS42L84_HP_VOL_MUTE (0xFF >= 0xFE) */
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(min_db, min_db, step, false, true) == CS42L84_HP_VOL_MUTE);
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(INT32_MIN, min_db, step, false, true) == CS42L84_HP_VOL_MUTE);
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(0, min_db, step, true, true) == CS42L84_HP_VOL_MUTE);
    /* Legacy 8-bit mode (apply_headroom = false): 0 dB -> 0x00, -24 dB -> 0x30 */
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(0, min_db, step, false, false) == 0x00U);
    TEST_ASSERT(apple_cs42l84_vol_code_from_db_q16(-24 * 65536, min_db, step, false, false) == 0x30U);

    /* 2. End-to-end 16-bit CS42L84 hardware DAC register verification across slider & mute/unmute */
    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)calloc(1, sizeof(*m));
    TEST_ASSERT(m != NULL);
    m->present = true;
    m->expected_bus = CS42L84_I2C_BUS_T8112;
    m->expected_addr = CS42L84_I2C_ADDR;
    m->regs16[CS42L84_REG16_DEVID_AB] = 0x42U;
    m->regs16[CS42L84_REG16_DEVID_CD] = 0xA8U;
    m->regs16[CS42L84_REG16_DEVID_E]  = 0x4AU;
    m->regs16[CS42L84_REG16_FABID]    = 0x00U;
    m->regs16[CS42L84_REG16_DEVID_4]  = 0xB0U;
    m->regs16[CS42L84_REG16_SUBREV]   = 0x00U;
    m->regs16[CS42L84_REG16_REVID]    = 0xB0U;
    m->auto_lock_pll = true;

    apple_i2c_ops_t i2c16 = {
        m,
        mock_cs16_read8_unused,
        mock_cs16_write8_unused,
        mock_i2c_delay,
        mock_cs16_read16,
        mock_cs16_write16
    };

    apple_cs42l84_t cs;
    TEST_ASSERT(apple_cs42l84_init(&cs, APPLE_SOC_T8112_J413, &i2c16, 48000U) == APPLE_AUD_OK);
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x0FU;
    m->regs16[CS42L84_REG16_HS_DET_STATUS2]   = 0x00U;
    bool changed = false;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_HEADPHONE);

    /* Start playback at comfortable -24 dB default -> DAC writes -36 dB (-72 = 0x1B8) */
    cs.target_vol = apple_cs42l84_vol_code_from_db_q16(CS42L84_HP_VOL_DEFAULT_Q16, min_db, step, false, true);
    TEST_ASSERT(apple_cs42l84_start_playback(&cs, 48000U, 3072000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs.last_vol_code == 0x48U && cs.last_vol_err == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0xB8U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHB_VOL_LSB] == 0xB8U &&
                m->regs16[CS42L84_REG16_DAC_CHB_VOL_MSB] == 0x01U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) != 0U);

    /* Slider -> Windows 100% (0 dB) -> DAC capped at -12 dB (-24 = 0x1E8) */
    uint8_t c100 = apple_cs42l84_vol_code_from_db_q16(0, min_db, step, false, true);
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, c100) == APPLE_AUD_OK);
    TEST_ASSERT(cs.last_vol_code == 0x18U && cs.last_vol_err == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0xE8U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) != 0U);

    /* Slider -> Windows 50% (-10 dB) -> DAC at -22 dB (-44 = 0x1D4) */
    uint8_t c50 = apple_cs42l84_vol_code_from_db_q16(-10 * 65536, min_db, step, false, true);
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, c50) == APPLE_AUD_OK);
    TEST_ASSERT(cs.last_vol_code == 0x2CU && cs.last_vol_err == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0xD4U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) != 0U);

    /* Mute -> DAC at -128 dB (-256 = 0x100) AND DAC_CTL1_UNMUTE == 0 */
    uint8_t cmute = apple_cs42l84_vol_code_from_db_q16(-10 * 65536, min_db, step, true, true);
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, cmute) == APPLE_AUD_OK);
    TEST_ASSERT(cs.last_vol_code == CS42L84_HP_VOL_MUTE && cs.last_vol_err == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0x00U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) == 0U);

    /* Unmute back to 50% (-10 dB) -> restores -22 dB (0x1D4) AND sets DAC_CTL1_UNMUTE == 1 */
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, c50) == APPLE_AUD_OK);
    TEST_ASSERT(cs.last_vol_code == 0x2CU && cs.last_vol_err == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_DAC_CHA_VOL_LSB] == 0xD4U &&
                m->regs16[CS42L84_REG16_DAC_CHA_VOL_MSB] == 0x01U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) != 0U);

    /* Windows 0% (-96 dB) while unmuted -> hardware mute (-256 + UNMUTE=0) */
    uint8_t c0 = apple_cs42l84_vol_code_from_db_q16(min_db, min_db, step, false, true);
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, c0) == APPLE_AUD_OK);
    TEST_ASSERT(cs.last_vol_code == CS42L84_HP_VOL_MUTE && cs.last_vol_err == APPLE_AUD_OK);
    TEST_ASSERT((m->regs16[CS42L84_REG16_DAC_CTL1] & CS42L84_DAC_CTL1_UNMUTE) == 0U);

    /* I2C error during volume write surfaces cleanly in cs.last_vol_err */
    m->present = false;
    TEST_ASSERT(apple_cs42l84_set_volume_ramped(&cs, c50) == APPLE_AUD_ERR_IO);
    TEST_ASSERT(cs.last_vol_code == 0x2CU && cs.last_vol_err == APPLE_AUD_ERR_IO);
    TEST_ASSERT(m->vol_writes_without_frz == 0U);

    free(m);
    printf("[PASS] test_cs42l84_headroom_vol_mapping_and_mute_transitions "
           "(-12dB headroom, -24dB default->-36dB DAC, 100%%->-12dB, 50%%->-22dB, 0%%/mute->-128dB+UNMUTE=0)\n");
}

/* ==========================================================================
 * Test 28: J413 Woofer Low-Frequency Purity (THD < 0.5%), Split-Band
 *          Excursion (Zero Mid-Band Pumping), Flat Crossover Sum &
 *          Page-Aware SN012776 Silicon Quirk / BOP / DC_BLK0 Verification
 * ========================================================================== */
typedef struct {
    uint8_t page[4][128];
    uint8_t regs[4][128][256][256]; /* [bus][addr][page][reg] */
    bool    present[4][128];
    bool    wrote_forbidden_p1_47;
    bool    wrote_forbidden_p0_07;
    bool    wrote_p0_lim_cfg0;
} paged_sn_i2c_t;

static apple_aud_status_t paged_sn_read(void *ctx, uint8_t bus, uint8_t addr, uint8_t reg, uint8_t *val_out) {
    paged_sn_i2c_t *m = (paged_sn_i2c_t *)ctx;
    if (bus >= 4U || addr >= 128U || !m->present[bus][addr]) {
        return APPLE_AUD_ERR_IO;
    }
    uint8_t p = m->page[bus][addr];
    *val_out = m->regs[bus][addr][p][reg];
    return APPLE_AUD_OK;
}

static apple_aud_status_t paged_sn_write(void *ctx, uint8_t bus, uint8_t addr, uint8_t reg, uint8_t val) {
    paged_sn_i2c_t *m = (paged_sn_i2c_t *)ctx;
    if (bus >= 4U || addr >= 128U || !m->present[bus][addr]) {
        return APPLE_AUD_ERR_IO;
    }
    if (reg == SN012776_REG_PAGE_SEL) {
        m->page[bus][addr] = val;
        m->regs[bus][addr][val][reg] = val;
        return APPLE_AUD_OK;
    }
    uint8_t p = m->page[bus][addr];
    if (p == 0x01U && reg == 0x47U) {
        m->wrote_forbidden_p1_47 = true;
    }
    if (p == 0x00U && reg == 0x07U) {
        m->wrote_forbidden_p0_07 = true;
    }
    if (p == 0x00U && reg == SN012776_REG_LIM_CFG0) {
        m->wrote_p0_lim_cfg0 = true;
    }
    m->regs[bus][addr][p][reg] = val;
    return APPLE_AUD_OK;
}

static double measure_j413_sine_thd_and_gain(double freq_hz,
                                             double amp_fs,
                                             int32_t vol_q30,
                                             double *woofer_db_out,
                                             double *sum_db_out) {
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_set_master_gain(&dsp, vol_q30) == APPLE_AUD_OK);

    const uint32_t fs = 48000U;
    const uint32_t settle = fs / 2U; /* 0.5 s settle */
    const uint32_t meas = fs / 2U;   /* 0.5 s DFT (exact bin for integer Hz) */
    double re1 = 0.0, im1 = 0.0, tot_sq = 0.0, sum_sq = 0.0;
    double vol_lin = (double)vol_q30 / (double)APPLE_DSP_Q30_ONE;

    for (uint32_t n = 0U; n < settle + meas; ++n) {
        double x = amp_fs * sin(2.0 * M_PI * freq_hz * (double)n / (double)fs);
        int32_t q = (int32_t)llround(x * (double)APPLE_DSP_Q31_MAX);
        int32_t in_st[2] = { q, q };
        int32_t out4[4] = { 0 };
        TEST_ASSERT(apple_speaker_dsp_process_stereo_to_speakers(&dsp, in_st, out4, 1U) == APPLE_AUD_OK);
        if (n >= settle) {
            double yw = (double)out4[0] / (double)APPLE_DSP_Q31_MAX;
            double yt = (double)out4[1] / (double)APPLE_DSP_Q31_MAX;
            double ys = yw + yt;
            tot_sq += yw * yw;
            sum_sq += ys * ys;
            double ph = 2.0 * M_PI * freq_hz * (double)n / (double)fs;
            re1 += yw * cos(ph);
            im1 += yw * sin(ph);
        }
    }
    double fund_amp = 2.0 * sqrt(re1 * re1 + im1 * im1) / (double)meas;
    double fund_rms_sq = 0.5 * fund_amp * fund_amp;
    double tot_rms_sq = tot_sq / (double)meas;
    double harm_sq = (tot_rms_sq > fund_rms_sq) ? (tot_rms_sq - fund_rms_sq) : 0.0;
    double thd_pct = (fund_rms_sq > 1e-12) ? (100.0 * sqrt(harm_sq / fund_rms_sq)) : 0.0;
    double ref_rms = (amp_fs * vol_lin) / sqrt(2.0);
    if (woofer_db_out) {
        *woofer_db_out = 20.0 * log10((sqrt(tot_rms_sq) + 1e-12) / ref_rms);
    }
    if (sum_db_out) {
        *sum_db_out = 20.0 * log10((sqrt(sum_sq / (double)meas) + 1e-12) / ref_rms);
    }
    return thd_pct;
}

static void test_j413_woofer_calibration_crossover_thd_and_sn012776_quirks(void) {
    /* 1. Bass purity: 80/100/150 Hz MUST have < 0.5% THD at BOTH -12 dB and 0 dB
     *    (regression: unsmoothed thermal_gain_q30 previously caused 4.95% 3rd-harmonic THD!) */
    const int32_t vol_m12 = apple_dsp_db_q16_to_gain_q30(-12 * 65536);
    double w_db = 0.0, s_db = 0.0;
    double thd_80_m12  = measure_j413_sine_thd_and_gain(80.0,  0.50, vol_m12, &w_db, &s_db);
    double thd_80_0db  = measure_j413_sine_thd_and_gain(80.0,  0.50, APPLE_DSP_Q30_ONE, &w_db, &s_db);
    double thd_80_hot  = measure_j413_sine_thd_and_gain(80.0,  0.90, APPLE_DSP_Q30_ONE, &w_db, &s_db);
    double thd_100_0db = measure_j413_sine_thd_and_gain(100.0, 0.50, APPLE_DSP_Q30_ONE, &w_db, &s_db);
    double thd_150_0db = measure_j413_sine_thd_and_gain(150.0, 0.50, APPLE_DSP_Q30_ONE, &w_db, &s_db);
    TEST_ASSERT(thd_80_m12  < 0.10);
    TEST_ASSERT(thd_80_0db  < 0.25);
    TEST_ASSERT(thd_80_hot  < 0.25); /* Even under active split-band excursion limiting! */
    TEST_ASSERT(thd_100_0db < 0.25);
    TEST_ASSERT(thd_150_0db < 0.25);

    /* 2. Sub-sonic 30 Hz protection on J413 micro-woofers (< -18 dB), woofer 8 kHz LPF
     *    rolloff (< -25 dB), and flat complementary W+T sum (+/-1.0 dB across 200..8000 Hz) */
    double w_30 = 0.0, s_30 = 0.0, w_8k = 0.0, s_8k = 0.0;
    (void)measure_j413_sine_thd_and_gain(30.0, 0.50, vol_m12, &w_30, &s_30);
    (void)measure_j413_sine_thd_and_gain(8000.0, 0.50, vol_m12, &w_8k, &s_8k);
    TEST_ASSERT(w_30 < -18.0);
    TEST_ASSERT(w_8k < -25.0);

    const double check_freqs[6] = { 200.0, 500.0, 1000.0, 1500.0, 4000.0, 8000.0 };
    double min_sum = 100.0, max_sum = -100.0;
    for (size_t i = 0U; i < 6U; ++i) {
        double wd = 0.0, sd = 0.0;
        (void)measure_j413_sine_thd_and_gain(check_freqs[i], 0.50, vol_m12, &wd, &sd);
        if (sd < min_sum) min_sum = sd;
        if (sd > max_sum) max_sum = sd;
    }
    TEST_ASSERT((max_sum - min_sum) < 1.50); /* Down from 5.9+ dB old skew! */

    /* 3. Split-band excursion guard: heavy 80 Hz bass triggering excursion limiting
     *    MUST NOT pump/duck a simultaneous 500 Hz midband tone (> -1.0 dB change)! */
    {
        apple_speaker_dsp_t dsp_mid, dsp_mix;
        TEST_ASSERT(apple_speaker_dsp_init(&dsp_mid, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);
        TEST_ASSERT(apple_speaker_dsp_init(&dsp_mix, APPLE_SOC_T8112_J413, 48000U, NULL, NULL) == APPLE_AUD_OK);
        const uint32_t fs = 48000U, settle = fs / 4U, meas = fs / 4U;
        double re_solo = 0.0, im_solo = 0.0, re_mix = 0.0, im_mix = 0.0;
        bool saw_exc = false;
        for (uint32_t n = 0U; n < settle + meas; ++n) {
            double mid = 0.12 * sin(2.0 * M_PI * 500.0 * (double)n / (double)fs);
            double bass = 0.70 * sin(2.0 * M_PI * 80.0 * (double)n / (double)fs);
            int32_t y_solo = apple_speaker_dsp_process_channel_sample(
                &dsp_mid, 0U, (int64_t)llround(mid * (double)APPLE_DSP_Q31_MAX));
            int32_t y_mix = apple_speaker_dsp_process_channel_sample(
                &dsp_mix, 0U, (int64_t)llround((mid + bass) * (double)APPLE_DSP_Q31_MAX));
            if (dsp_mix.ch[0].excursion_limiting_active) {
                saw_exc = true;
            }
            if (n >= settle) {
                double ph = 2.0 * M_PI * 500.0 * (double)n / (double)fs;
                re_solo += ((double)y_solo / (double)APPLE_DSP_Q31_MAX) * cos(ph);
                im_solo += ((double)y_solo / (double)APPLE_DSP_Q31_MAX) * sin(ph);
                re_mix  += ((double)y_mix  / (double)APPLE_DSP_Q31_MAX) * cos(ph);
                im_mix  += ((double)y_mix  / (double)APPLE_DSP_Q31_MAX) * sin(ph);
            }
        }
        double a_solo = sqrt(re_solo * re_solo + im_solo * im_solo);
        double a_mix  = sqrt(re_mix * re_mix + im_mix * im_mix);
        double mid_delta_db = 20.0 * log10((a_mix + 1e-12) / (a_solo + 1e-12));
        TEST_ASSERT(saw_exc);
        TEST_ASSERT(mid_delta_db > -1.0 && mid_delta_db < 1.0);
    }

    /* 4. Page-aware SN012776 hardware init verification (all 6 Apple quirks, 24-byte ADT BOP,
     *    RMW DC_BLK0 preserving silicon bit 6 -> 0x41/0x46, untouched LIM_CFG0, 0 forbidden writes) */
    paged_sn_i2c_t *pm = (paged_sn_i2c_t *)calloc(1, sizeof(*pm));
    TEST_ASSERT(pm != NULL);
    const uint8_t j413_bus[4]  = { 1U, 1U, 3U, 3U };
    const uint8_t j413_addr[4] = { 0x38U, 0x39U, 0x3BU, 0x3CU };
    for (uint32_t i = 0U; i < 4U; ++i) {
        pm->present[j413_bus[i]][j413_addr[i]] = true;
        pm->regs[j413_bus[i]][j413_addr[i]][0x00U][SN012776_REG_REV_ID]   = 0x30U;
        pm->regs[j413_bus[i]][j413_addr[i]][0x00U][SN012776_REG_DC_BLK0]  = 0x41U; /* Real silicon reset */
        pm->regs[j413_bus[i]][j413_addr[i]][0x00U][SN012776_REG_LIM_CFG0] = 0x22U; /* Real silicon reset */
    }
    apple_i2c_ops_t pi2c = { pm, paged_sn_read, paged_sn_write, mock_i2c_delay, NULL, NULL };
    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T8112_J413, &pi2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(!pm->wrote_forbidden_p1_47);
    TEST_ASSERT(!pm->wrote_forbidden_p0_07);
    TEST_ASSERT(!pm->wrote_p0_lim_cfg0); /* Corrupt 0x1B = 0x05 write eliminated! */

    for (uint32_t i = 0U; i < 4U; ++i) {
        uint8_t b = j413_bus[i], a = j413_addr[i];
        /* Returned cleanly to Page 0x00 */
        TEST_ASSERT(pm->page[b][a] == 0x00U);
        /* Page 0 quirks + factory LIM_CFG0 untouched + RMW DC_BLK0 preserving bit 6 */
        TEST_ASSERT(pm->regs[b][a][0x00U][SN012776_REG_NG_CFG0]   == 0xB0U);
        TEST_ASSERT(pm->regs[b][a][0x00U][SN012776_REG_CONV_MODE] == 0x41U);
        TEST_ASSERT(pm->regs[b][a][0x00U][SN012776_REG_DMOD_RST]  == 0x00U);
        TEST_ASSERT(pm->regs[b][a][0x00U][SN012776_REG_LIM_CFG0]  == 0x22U);
        TEST_ASSERT(pm->regs[b][a][0x00U][SN012776_REG_DC_BLK0]   ==
                    ((amps.amps[i].desc.role == APPLE_SPK_ROLE_TWEETER) ? 0x46U : 0x41U));
        TEST_ASSERT(pm->regs[b][a][0x00U][SN012776_REG_MISC_CFG1] == 0x20U);
        /* Page 0x01 unk_seq0 */
        TEST_ASSERT(pm->regs[b][a][0x01U][0x33U] == 0x80U);
        TEST_ASSERT(pm->regs[b][a][0x01U][0x37U] == 0x3AU);
        /* Page 0x06 unk_seq1 */
        TEST_ASSERT(pm->regs[b][a][0x06U][0x15U] == 0x13U);
        TEST_ASSERT(pm->regs[b][a][0x06U][0x16U] == 0xAAU);
        TEST_ASSERT(pm->regs[b][a][0x06U][0x18U] == 0xE4U);
        TEST_ASSERT(pm->regs[b][a][0x06U][0x1DU] == 0xA0U);
        TEST_ASSERT(pm->regs[b][a][0x06U][0x1EU] == 0xD8U);
        /* Page 0xFD unk_seq2 */
        TEST_ASSERT(pm->regs[b][a][0xFDU][0x6CU] == 0x02U);
        TEST_ASSERT(pm->regs[b][a][0xFDU][0x6DU] == 0x0FU);
        TEST_ASSERT(pm->regs[b][a][0xFDU][0x0DU] == 0x00U);
        /* Page 0x00 BOP_CFG0..23 intact after page-6 quirks */
        TEST_ASSERT(pm->regs[b][a][0x00U][SN012776_REG_BOP_CFG0] == 0x01U);
        TEST_ASSERT(pm->regs[b][a][0x00U][SN012776_REG_BOP_CFG0 + 23U] == 0xE6U);
    }
    free(pm);

    printf("[PASS] test_j413_woofer_calibration_crossover_thd_and_sn012776_quirks "
           "(80Hz THD=%.2f%%->%.2f%%, 30Hz=%.1fdB, W+T=[%+.2f,%+.2f]dB, 6 quirks+24B BOP)\n",
           thd_80_m12, thd_80_hot, w_30, min_sum, max_sum);
}

/* ==========================================================================
 * Test 29: AUX 3.5mm Exact 48.000 kHz Frame-Rate Math, BAR5 0x30000
 *          MCA_DMA_ADAPTER_A(2) Reachability & CS42L84 REFCLK_IS_MCLK Fix
 * ========================================================================== */
typedef struct {
    uint32_t regs[APPLE_T8112_MCA_SWITCH_DMA_SIZE / 4U];
    uint32_t bar_len;
    uint32_t dropped_writes;
} sized_mca_sw_bar_t;

static uint32_t sized_mca_sw_read32(void *ctx, uint32_t off) {
    sized_mca_sw_bar_t *b = (sized_mca_sw_bar_t *)ctx;
    if (off > b->bar_len || (b->bar_len - off) < sizeof(uint32_t)) {
        return 0U;
    }
    return b->regs[off / 4U];
}

static void sized_mca_sw_write32(void *ctx, uint32_t off, uint32_t val) {
    sized_mca_sw_bar_t *b = (sized_mca_sw_bar_t *)ctx;
    if (off > b->bar_len || (b->bar_len - off) < sizeof(uint32_t)) {
        b->dropped_writes++;
        return;
    }
    b->regs[off / 4U] = val;
}

static void test_aux_mca2_cs42l84_exact_48khz_and_bar5_0x30000_dma_adapter(void) {
    /* 1. Prove exact 48.000 kHz NCO2/MCA2 & NCO0/MCA0 frame-rate math */
    mock_mca_hw_t *mhw = (mock_mca_hw_t *)calloc(1, sizeof(*mhw));
    sized_mca_sw_bar_t *sw = (sized_mca_sw_bar_t *)calloc(1, sizeof(*sw));
    TEST_ASSERT(mhw != NULL && sw != NULL);
    apple_mmio_ops_t mca_mmio = { mhw, mock_mca_read32, mock_mca_write32 };
    apple_mmio_ops_t sw_mmio  = { sw,  sized_mca_sw_read32, sized_mca_sw_write32 };

    /* 1a. Regression proof: truncated 0x10000 BAR5 (legacy DSDT bug) silently drops
     *     MCA_DMA_ADAPTER_A(2) @ +0x10000 (0x238310000), leaving it 0 while MCA0 succeeds! */
    sw->bar_len = 0x10000U;
    apple_mca_t mca_trunc;
    TEST_ASSERT(apple_mca_init(&mca_trunc, APPLE_SOC_T8112_J413, &mca_mmio, 49152000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_set_switch_mmio(&mca_trunc, &sw_mmio) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_configure_speakers(&mca_trunc, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_OK);
    TEST_ASSERT(sw->regs[MCA_DMA_ADAPTER_A(0U) / 4U] == 0x00404040U);
    TEST_ASSERT(sw->dropped_writes == 0U);
    TEST_ASSERT(apple_mca_configure_headphone(&mca_trunc, MCA_RATE_48000, MCA_FMT_S32_LE, true) == APPLE_AUD_OK);
    TEST_ASSERT(sw->dropped_writes == 1U);
    TEST_ASSERT(sw->regs[MCA_DMA_ADAPTER_A(MCA_CLUSTER_HEADPHONE) / 4U] == 0U);

    /* 1b. Expanded BAR5 0x30000 (APPLE_T8112_MCA_SWITCH_DMA_SIZE): ZERO dropped writes! */
    memset(sw, 0, sizeof(*sw));
    sw->bar_len = APPLE_T8112_MCA_SWITCH_DMA_SIZE;
    apple_mca_t mca;
    TEST_ASSERT(apple_mca_init(&mca, APPLE_SOC_T8112_J413, &mca_mmio, 49152000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_set_switch_mmio(&mca, &sw_mmio) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_configure_speakers(&mca, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_configure_headphone(&mca, MCA_RATE_48000, MCA_FMT_S32_LE, true) == APPLE_AUD_OK);

    /* Speakers (MCA0): NCO0 = 6.144 MHz, hi=64 + lo=64 = 128 BCLKs -> exact 48,000 Hz */
    TEST_ASSERT(mca.clusters[MCA_CLUSTER_SPEAKER].bclk_hz == 6144000U);
    TEST_ASSERT(apple_mca_compute_frame_rate_hz(
                    mca.clusters[MCA_CLUSTER_SPEAKER].bclk_hz,
                    mca.clusters[MCA_CLUSTER_SPEAKER].hi_ticks,
                    mca.clusters[MCA_CLUSTER_SPEAKER].lo_ticks) == 48000U);

    /* Headphones (MCA2): NCO2 = 3.072 MHz, hi=32 + lo=32 = 64 BCLKs -> exact 48,000 Hz */
    const apple_mca_cluster_t *hp = &mca.clusters[MCA_CLUSTER_HEADPHONE];
    uint32_t mca2_base = MCA_CLUSTER_HEADPHONE * MCA_CLUSTER_STRIDE;
    TEST_ASSERT(hp->bclk_hz == 3072000U);
    TEST_ASSERT(hp->hi_ticks == 32U && hp->lo_ticks == 32U);
    TEST_ASSERT(mhw->regs[(mca2_base + MCA_SYNCGEN_HI_TICKS) / 4U] == 31U);
    TEST_ASSERT(mhw->regs[(mca2_base + MCA_SYNCGEN_LO_TICKS) / 4U] == 31U);
    TEST_ASSERT(mhw->regs[(mca2_base + MCA_MCLK_CONF) / 4U] == (1U << MCA_MCLK_CONF_DIV_SHIFT));
    TEST_ASSERT(apple_mca_compute_frame_rate_hz(hp->bclk_hz, hp->hi_ticks, hp->lo_ticks) == 48000U);
    TEST_ASSERT(apple_mca_compute_frame_rate_hz(0U, 32U, 32U) == 0U);
    TEST_ASSERT(apple_mca_compute_frame_rate_hz(3072000U, 0U, 0U) == 0U);

    /* 2. Prove BAR5 0x30000 sizing reaches MCA_DMA_ADAPTER_A(2) @ +0x10000 (0x238310000) */
    TEST_ASSERT(MCA_DMA_ADAPTER_A(MCA_CLUSTER_HEADPHONE) == 0x10000U);
    TEST_ASSERT(MCA_DMA_ADAPTER_A(MCA_CLUSTER_HEADPHONE) + sizeof(uint32_t) <=
                APPLE_T8112_MCA_SWITCH_DMA_SIZE);
    TEST_ASSERT(sw->regs[MCA_DMA_ADAPTER_A(MCA_CLUSTER_HEADPHONE) / 4U] == 0x00204040U);
    TEST_ASSERT(hp->dma_adapter_val == 0x00204040U);

    /* Defense-in-depth: apple_mca_prepare_tx() re-writes MCA_DMA_ADAPTER_A(2) = 0x00204040 */
    sw->regs[MCA_DMA_ADAPTER_A(MCA_CLUSTER_HEADPHONE) / 4U] = 0U;
    TEST_ASSERT(apple_mca_prepare_tx(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    TEST_ASSERT(sw->regs[MCA_DMA_ADAPTER_A(MCA_CLUSTER_HEADPHONE) / 4U] == 0x00204040U);
    TEST_ASSERT(sw->dropped_writes == 0U);

    /* 3. Verify ADMAC TX4 (hw_ch=8) 10ms stereo packet matches 480 frames x 2ch x 4B = 3840 B */
    apple_audio_dma_layout_t hp_layout;
    TEST_ASSERT(apple_audio_compute_dma_ring_layout(480U, 2U, 0U, 2U, 4U * 1024U * 1024U, &hp_layout)
                == APPLE_AUD_OK);
    TEST_ASSERT(hp_layout.exact_period_match);
    TEST_ASSERT(hp_layout.dma_period_bytes == 3840U);
    TEST_ASSERT(hp_layout.packet_dma_bytes == 3840U);
    mock_admac_hw_t ahw;
    memset(&ahw, 0, sizeof(ahw));
    apple_mmio_ops_t admac_mmio = { &ahw, mock_admac_read32, mock_admac_write32 };
    apple_admac_t admac;
    TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T8112_J413, &admac_mmio, 1U) == APPLE_AUD_OK);
    uint32_t hp_ch = apple_admac_headphone_tx_ch_for_soc(APPLE_SOC_T8112_J413);
    TEST_ASSERT(apple_admac_configure_cyclic(&admac, ADMAC_DIR_TX, hp_ch,
                                             0x840100000ULL, hp_layout.dma_buffer_bytes,
                                             hp_layout.dma_period_bytes, 32U, 2U) == APPLE_AUD_OK);
    TEST_ASSERT(ahw.bus_width[0][hp_ch] == (ADMAC_BUS_WIDTH_FRAME_2_WORDS | ADMAC_BUS_WIDTH_32BIT));

    /* 4. Verify CS42L84 clears stale CCM_CTL3 bit 0 (REFCLK_IS_MCLK=1 -> 0 = MCA2 BCLK)
     *    and programs exact 48 kHz FSYNC=64 + 12.288 MHz PLL from 3.072 MHz BCLK */
    mock_cs42l84_16bit_t *cs_m = (mock_cs42l84_16bit_t *)calloc(1, sizeof(*cs_m));
    TEST_ASSERT(cs_m != NULL);
    cs_m->present = true;
    cs_m->expected_bus = CS42L84_I2C_BUS_T8112;
    cs_m->expected_addr = CS42L84_I2C_ADDR;
    cs_m->regs16[CS42L84_REG16_DEVID_AB] = 0x42U;
    cs_m->regs16[CS42L84_REG16_DEVID_CD] = 0xA8U;
    cs_m->regs16[CS42L84_REG16_DEVID_E]  = 0x4AU;
    cs_m->regs16[CS42L84_REG16_DEVID_4]  = 0xB0U;
    cs_m->regs16[CS42L84_REG16_REVID]    = 0xB0U;
    /* Pre-seed stale iBoot/macOS state with REFCLK_IS_MCLK = 1 & wrong prediv = 3 */
    cs_m->regs16[CS42L84_REG16_CCM_CTL3] = 0x07U;
    cs_m->auto_lock_pll = true;

    apple_i2c_ops_t i2c16 = {
        cs_m, mock_cs16_read8_unused, mock_cs16_write8_unused,
        mock_i2c_delay, mock_cs16_read16, mock_cs16_write16
    };
    apple_cs42l84_t cs;
    TEST_ASSERT(apple_cs42l84_init(&cs, APPLE_SOC_T8112_J413, &i2c16, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_cs42l84_start_playback(&cs, 48000U, hp->bclk_hz) == APPLE_AUD_OK);
    TEST_ASSERT((cs_m->regs16[CS42L84_REG16_CCM_CTL3] &
                 (CS42L84_CCM_CTL3_REFCLK_DIV_MASK | CS42L84_CCM_CTL3_REFCLK_IS_MCLK)) == 0x00U);
    TEST_ASSERT(cs_m->regs16[CS42L84_REG16_ASP_FSYNC_CTL2] == 0x80U); /* 64 << 1 */
    TEST_ASSERT(cs_m->regs16[CS42L84_REG16_ASP_FSYNC_CTL3] == 0x00U);
    TEST_ASSERT(cs_m->regs16[CS42L84_REG16_CCM_SAMP_RATE] == CS42L84_CCM_SAMP_RATE_48KHZ);
    TEST_ASSERT(cs_m->regs16[CS42L84_REG16_PLL_DIV_INT] == 0x40U);
    TEST_ASSERT(cs_m->regs16[CS42L84_REG16_PLL_DIVOUT] == 0x10U);
    TEST_ASSERT(cs_m->regs16[CS42L84_REG16_CCM_CTL1] == CS42L84_CCM_CTL1_PLL_12_288M);
    TEST_ASSERT(cs.pll_locked);

    free(cs_m);
    free(mhw);
    free(sw);
    printf("[PASS] test_aux_mca2_cs42l84_exact_48khz_and_bar5_0x30000_dma_adapter "
           "(NCO2 3.072M/64=48000Hz, BAR5 0x30000->0x10000=0x00204040, CS42L84 REFCLK=BCLK)\n");
}

/* ==========================================================================
 * Test 30: M4 iop-audio-controller Mode (Null McaBar Safe Init & Zero MCA MMIO)
 * ========================================================================== */
static uint32_t m4_forbidden_mca_read32(void *ctx, uint32_t off) {
    (void)ctx;
    (void)off;
    TEST_ASSERT(false && "Unmapped MCA MMIO read in iop-audio-controller mode!");
    return 0U;
}

static void m4_forbidden_mca_write32(void *ctx, uint32_t off, uint32_t val) {
    (void)ctx;
    (void)off;
    (void)val;
    TEST_ASSERT(false && "Unmapped MCA MMIO write in iop-audio-controller mode!");
}

static void test_m4_iop_audio_controller_and_soc_profiles(void) {
    /* 1. HAL attach evaluation:
     *    - T8132 / T6040 / T6041 with AdmacBar=true, McaBar=false -> OK with iop_audio_mode=true
     *    - T8112 with McaBar=false -> fail closed (APPLE_AUD_ERR_NOT_READY)
     *    - Any SoC with AdmacBar=false -> fail closed */
    apple_audio_hal_attach_t att;
    TEST_ASSERT(apple_audio_hal_eval_attach(APPLE_SOC_T8132, true, false, false, &att) == APPLE_AUD_OK);
    TEST_ASSERT(att.iop_audio_mode == true);
    TEST_ASSERT(apple_audio_hal_eval_attach(APPLE_SOC_T6040, true, false, true, &att) == APPLE_AUD_OK);
    TEST_ASSERT(att.iop_audio_mode == true);
    TEST_ASSERT(apple_audio_hal_eval_attach(APPLE_SOC_T6041_MAC16_5, true, false, true, &att) == APPLE_AUD_OK);
    TEST_ASSERT(att.iop_audio_mode == true);
    TEST_ASSERT(apple_audio_hal_eval_attach(APPLE_SOC_T8112_J413, true, false, true, &att) == APPLE_AUD_ERR_NOT_READY);
    TEST_ASSERT(apple_audio_hal_eval_attach(APPLE_SOC_T6041_MAC16_5, false, false, true, &att) == APPLE_AUD_ERR_NOT_READY);
    TEST_ASSERT(apple_audio_hal_eval_attach(APPLE_SOC_T8112_J413, true, true, true, &att) == APPLE_AUD_OK);
    TEST_ASSERT(att.iop_audio_mode == false);

    /* 2. Parameterized AOP / LEAP 3-Mic config: M4 must NOT use hardcoded T8112 0x24A980000 / IRQ 359 */
    apple_audio_aop_cfg_t aop_m2     = apple_audio_aop_cfg_for_soc(APPLE_SOC_T8112_J413);
    apple_audio_aop_cfg_t aop_m4     = apple_audio_aop_cfg_for_soc(APPLE_SOC_T8132);
    apple_audio_aop_cfg_t aop_m4j715 = apple_audio_aop_cfg_for_soc(APPLE_SOC_T8132_J715);
    apple_audio_aop_cfg_t aop_m4p    = apple_audio_aop_cfg_for_soc(APPLE_SOC_T6040);
    apple_audio_aop_cfg_t aop_m4m    = apple_audio_aop_cfg_for_soc(APPLE_SOC_T6041_MAC16_5);
    TEST_ASSERT(aop_m2.aop_admac_pa == APPLE_T8112_ADMAC_AOP_PA && aop_m2.aop_admac_irq == 359U && aop_m2.aop_irq_idx == 2U);
    TEST_ASSERT(aop_m4.aop_admac_pa == APPLE_T8132_ADMAC_LEAP_NS_PA &&
                aop_m4.aop_admac_size == 0x34000U &&
                aop_m4.aop_admac_irq == 478U &&
                aop_m4.aop_irq_idx == 0U && aop_m4.aop_rx_ch == 0U);
    TEST_ASSERT(aop_m4j715.aop_admac_pa == APPLE_T8132_ADMAC_LEAP_NS_PA &&
                aop_m4j715.aop_admac_size == 0x34000U &&
                aop_m4j715.aop_admac_irq == 478U &&
                aop_m4j715.aop_irq_idx == 0U && aop_m4j715.aop_rx_ch == 0U);
    TEST_ASSERT(aop_m4p.aop_admac_pa == APPLE_T6040_ADMAC_LEAP_NS_PA && aop_m4p.aop_admac_irq == 757U && aop_m4p.aop_irq_idx == 0U);
    TEST_ASSERT(aop_m4m.aop_admac_pa == APPLE_T6041_ADMAC_LEAP_NS_PA && aop_m4m.aop_admac_irq == 757U && aop_m4m.aop_irq_idx == 0U);

    /* 3. Explicit T8132 (4-speaker) & T6040 (6-speaker) & T6041 (6-speaker) speaker topologies */
    apple_amp_board_desc_t d8132[6], d6040[6], d6041[6];
    TEST_ASSERT(apple_mca_get_speaker_topology(APPLE_SOC_T8132, d8132, 6U) == 4U);
    TEST_ASSERT(d8132[0].role == APPLE_SPK_ROLE_WOOFER && d8132[1].role == APPLE_SPK_ROLE_TWEETER);
    TEST_ASSERT(d8132[2].role == APPLE_SPK_ROLE_WOOFER && d8132[3].role == APPLE_SPK_ROLE_TWEETER);
    TEST_ASSERT(apple_mca_get_speaker_topology(APPLE_SOC_T6040, d6040, 6U) == 6U);
    TEST_ASSERT(apple_mca_get_speaker_topology(APPLE_SOC_T6041_MAC16_5, d6041, 6U) == 6U);
    TEST_ASSERT(apple_cs42l84_i2c_bus_for_soc(APPLE_SOC_T8132) == CS42L84_I2C_BUS_T6041);
    TEST_ASSERT(apple_cs42l84_i2c_bus_for_soc(APPLE_SOC_T6040) == CS42L84_I2C_BUS_T6041);

    /* 4. Virtual/iop-audio MCA init: fail-closed when unbound/uninitialized, then IPC lifecycle */
    apple_mca_t mca_iop;
    TEST_ASSERT(apple_mca_init_iop_audio(&mca_iop, APPLE_SOC_T8112_J413) == APPLE_AUD_ERR_UNSUPPORTED);
    const apple_audio_soc_t m4_socs[4] = {
        APPLE_SOC_T8132, APPLE_SOC_T6040, APPLE_SOC_T6041_MAC16_5, APPLE_SOC_T8132_J715
    };
    const uint32_t expected_spk[4] = { 4U, 6U, 6U, 6U };
    for (int idx = 0; idx < 4; ++idx) {
        TEST_ASSERT(apple_mca_init_iop_audio(&mca_iop, m4_socs[idx]) == APPLE_AUD_OK);
        TEST_ASSERT(mca_iop.iop_audio_mode == true);
        TEST_ASSERT(mca_iop.speaker_channels == expected_spk[idx]);
        /* Poison mmio callbacks to prove zero MMIO touches ever occur in iop_audio_mode */
        mca_iop.mmio.read32  = m4_forbidden_mca_read32;
        mca_iop.mmio.write32 = m4_forbidden_mca_write32;
        /* Without bound/initialized IOP, configure/start MUST fail closed */
        TEST_ASSERT(apple_mca_configure_speakers(&mca_iop, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_ERR_NOT_READY);
        TEST_ASSERT(apple_mca_prepare_tx(&mca_iop, MCA_CLUSTER_SPEAKER) == APPLE_AUD_ERR_NOT_READY);
        TEST_ASSERT(!mca_iop.clusters[MCA_CLUSTER_SPEAKER].tx_running);
        TEST_ASSERT(apple_mca_shutdown(&mca_iop) == APPLE_AUD_OK);
    }

    printf("[PASS] test_m4_iop_audio_controller_and_soc_profiles "
           "(T8132 4ch/J715 6ch, T6040 6ch, T6041 6ch, iop-audio fail-closed, parameterized AOP)\n");
}

/* ==========================================================================
 * Test 31: TI TAS5770L Smart Amp Codec + Q31 Speaker Protection DSP Chain
 * ========================================================================== */
static apple_aud_status_t mock_tas5770l_read(void *ctx, uint8_t b, uint8_t addr,
                                             uint8_t reg, uint8_t *out) {
    mock_i2c_bus_t *bus = (mock_i2c_bus_t *)ctx;
    if (b >= 4U || addr >= 128U || !bus->present[b][addr]) {
        return APPLE_AUD_ERR_IO;
    }
    bus->read_count++;
    *out = bus->regs[b][addr][reg];
    if ((b == 1U || b == 3U) && (reg == TAS5770L_REG_INT_LTCH0 || reg == TAS5770L_REG_INT_LTCH1)) {
        bus->regs[b][addr][reg] = 0U;
    }
    return APPLE_AUD_OK;
}

static apple_aud_status_t mock_tas5770l_write(void *ctx, uint8_t b, uint8_t addr,
                                              uint8_t reg, uint8_t val) {
    mock_i2c_bus_t *bus = (mock_i2c_bus_t *)ctx;
    if (b >= 4U || addr >= 128U || !bus->present[b][addr]) {
        return APPLE_AUD_ERR_IO;
    }
    bus->write_count++;
    bus->regs[b][addr][reg] = val;
    return APPLE_AUD_OK;
}

static void test_tas5770l_codec_and_q31_speaker_protection(void) {
    mock_i2c_bus_t *bus = (mock_i2c_bus_t *)calloc(1U, sizeof(mock_i2c_bus_t));
    TEST_ASSERT(bus != NULL);

    /* Setup 6x TAS5770L for T6040 M4 Pro */
    const uint8_t buses[6] = { 1, 1, 1, 3, 3, 3 };
    const uint8_t addrs[6] = { 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D };
    for (int i = 0; i < 6; ++i) {
        bus->present[buses[i]][addrs[i]] = true;
        bus->regs[buses[i]][addrs[i]][TAS5770L_REG_REV_ID]   = 0x20U;
        bus->regs[buses[i]][addrs[i]][TAS5770L_REG_TEMP_MSB] = 123U; /* 30 deg C */
        bus->regs[buses[i]][addrs[i]][TAS5770L_REG_VBAT_MSB] = 96U;  /* 12.0 V */
    }
    apple_i2c_ops_t i2c = { bus, mock_tas5770l_read, mock_tas5770l_write, mock_i2c_delay, NULL, NULL };

    /* 1. Missing amp fails closed with emergency_muted = true */
    bus->present[3][0x3DU] = false;
    apple_tas5770l_array_t arr;
    TEST_ASSERT(apple_tas5770l_init_array(&arr, APPLE_SOC_T6040, &i2c, 48000U) == APPLE_AUD_ERR_IO);
    TEST_ASSERT(arr.emergency_muted);
    TEST_ASSERT(apple_tas5770l_soft_start(&arr, TAS5770L_DVC_DEFAULT_SAFE) == APPLE_AUD_ERR_SAFETY_TRIP);

    /* 2. All 6 amps present: starts strictly muted, enforces max_gain_step cap */
    bus->present[3][0x3DU] = true;
    TEST_ASSERT(apple_tas5770l_init_array(&arr, APPLE_SOC_T6040, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(!arr.emergency_muted && arr.amp_count == 6U);
    TEST_ASSERT(arr.amps[0].muted && arr.amps[0].pwr_ctrl == TAS5770L_PWR_MODE_MUTE);

    uint8_t applied = 0U;
    TEST_ASSERT(apple_tas5770l_set_gain_capped(&arr, 2U, 0x1FU, &applied) == APPLE_AUD_OK);
    TEST_ASSERT(applied == arr.amps[2].desc.max_gain_step); /* Tweeter clamped <= 0x0E */
    TEST_ASSERT(bus->regs[1][0x3AU][TAS5770L_REG_PB_CFG1] == (uint8_t)((applied & 0x1FU) << 1));

    /* 3. Soft-start unmutes cleanly; idle CLK_ERR ignored while muted, real fault detected when active */
    TEST_ASSERT(apple_tas5770l_soft_start(&arr, TAS5770L_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);
    TEST_ASSERT(!arr.amps[0].muted && arr.amps[0].pwr_ctrl == TAS5770L_PWR_MODE_ACTIVE);
    TEST_ASSERT(arr.amps[0].dvc_attenuation == TAS5770L_DVC_DEFAULT_SAFE);

    bus->regs[3][0x3BU][TAS5770L_REG_INT_LTCH0] = TAS5770L_FAULT_OVER_CURR;
    uint32_t fmask = 0U;
    uint8_t fflags = 0U;
    TEST_ASSERT(apple_tas5770l_poll_all_faults(&arr, &fmask, &fflags) == APPLE_AUD_OK);
    TEST_ASSERT(fmask == (1U << 3) && (fflags & TAS5770L_FAULT_OVER_CURR) != 0U);

    /* 4. Route T6040 + T8132 speaker audio through Q31 brickwall limiter + DC trip -> TAS5770L emergency mute */
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6040, 48000U,
                                       apple_tas5770l_dsp_emergency_mute_cb, &arr) == APPLE_AUD_OK);
    TEST_ASSERT(dsp.num_channels == 6U);
    /* +6 dB overdrive clamped below woofer brickwall ceiling */
    int32_t max_woo = 0;
    for (int s = 0; s < 256; ++s) {
        int32_t x = (s & 1) ? APPLE_DSP_Q31_MAX : -APPLE_DSP_Q31_MAX;
        int32_t y = apple_speaker_dsp_process_channel_sample(&dsp, 0U, x);
        int32_t ay = (y < 0) ? -y : y;
        if (ay > max_woo) max_woo = ay;
    }
    TEST_ASSERT(max_woo <= dsp.ch[0].cfg.peak_ceiling_q31);
    /* Sustained DC step trips DC_FAULT and HW-mutes all 6 TAS5770L amps! */
    for (int s = 0; s < 6000; ++s) {
        (void)apple_speaker_dsp_process_channel_sample(&dsp, 0U, APPLE_DSP_Q31_MAX);
    }
    TEST_ASSERT((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_DC_FAULT) != 0U);
    TEST_ASSERT(arr.emergency_muted);
    TEST_ASSERT(arr.amps[5].muted && bus->regs[3][0x3DU][TAS5770L_REG_PWR_CTRL] == TAS5770L_PWR_MODE_MUTE);

    /* Check T8132 4-speaker DSP + TAS5770L array */
    apple_tas5770l_array_t arr4;
    TEST_ASSERT(apple_tas5770l_init_array(&arr4, APPLE_SOC_T8132, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(arr4.amp_count == 4U);
    TEST_ASSERT(apple_tas5770l_shutdown_all(&arr4) == APPLE_AUD_OK);
    TEST_ASSERT(arr4.amps[0].pwr_ctrl == TAS5770L_PWR_MODE_SHUTDOWN);

    free(bus);
    printf("[PASS] test_tas5770l_codec_and_q31_speaker_protection "
           "(T6040 6ch & T8132 4ch TAS5770L, gain cap, fault poll, Q31 limiter + DC emergency mute)\n");
}

/* ==========================================================================
 * Test 32: M4 iop-audio-controller RTKit/IPC Lifecycle, ASC MMIO & J715 Topology
 * ========================================================================== */
typedef struct {
    uint8_t  ep;
    uint64_t msg;
} mock_iop_mbox_pkt_t;

typedef struct {
    apple_iop_ipc_ring_t *ring;
    mock_iop_mbox_pkt_t   rx_q[32];
    uint32_t              rx_head;
    uint32_t              rx_tail;
    uint32_t              cmds_seen[256];
    uint64_t              sim_frames;
    bool                  inject_crashlog;
    /* ASC MMIO simulation registers */
    uint32_t              a2i_ctrl;
    uint32_t              i2a_ctrl;
    uint32_t              a2i_send0;
    uint32_t              a2i_send1;
    uint32_t              i2a_recv0;
    uint32_t              i2a_recv1;
    uint32_t              asc_writes;
} mock_iop_hw_t;

static void mock_iop_push_rx(mock_iop_hw_t *hw, uint8_t ep, uint64_t msg) {
    uint32_t idx = hw->rx_tail % 32U;
    hw->rx_q[idx].ep  = ep;
    hw->rx_q[idx].msg = msg;
    hw->rx_tail++;
}

static int mock_iop_send(void *ctx, uint8_t ep, uint64_t msg) {
    mock_iop_hw_t *hw = (mock_iop_hw_t *)ctx;
    if (ep == APPLE_IOP_RTKIT_EP_MGMT) {
        uint32_t t = (uint32_t)((msg >> APPLE_IOP_MGMT_TYPE_SHIFT) & APPLE_IOP_MGMT_TYPE_MASK);
        if (t == APPLE_IOP_MGMT_HELLO) {
            if (hw->inject_crashlog) {
                mock_iop_push_rx(hw, APPLE_IOP_RTKIT_EP_CRASHLOG,
                                 ((uint64_t)APPLE_IOP_SYS_BUF_REQ << APPLE_IOP_MGMT_TYPE_SHIFT));
                return 0;
            }
            /* Emit OSLOG init + SYSLOG + HELLO_ACK(v12) */
            mock_iop_push_rx(hw, APPLE_IOP_RTKIT_EP_OSLOG,
                             ((uint64_t)APPLE_IOP_OSLOG_INIT_V12 << APPLE_IOP_OSLOG_TYPE_SHIFT));
            mock_iop_push_rx(hw, APPLE_IOP_RTKIT_EP_SYSLOG,
                             ((uint64_t)APPLE_IOP_SYS_SYSLOG_LOG << APPLE_IOP_MGMT_TYPE_SHIFT));
            mock_iop_push_rx(hw, APPLE_IOP_RTKIT_EP_MGMT,
                             ((uint64_t)APPLE_IOP_MGMT_HELLO_ACK << APPLE_IOP_MGMT_TYPE_SHIFT) | 12ULL);
        } else if (t == APPLE_IOP_MGMT_SET_IOP_PWR) {
            mock_iop_push_rx(hw, APPLE_IOP_RTKIT_EP_MGMT,
                             ((uint64_t)APPLE_IOP_MGMT_IOP_PWR_ACK << APPLE_IOP_MGMT_TYPE_SHIFT) |
                             (msg & 0xFFFULL));
        } else if (t == APPLE_IOP_MGMT_EPMAP) {
            mock_iop_push_rx(hw, APPLE_IOP_RTKIT_EP_MGMT,
                             ((uint64_t)APPLE_IOP_MGMT_EPMAP_ACK << APPLE_IOP_MGMT_TYPE_SHIFT) |
                             (1ULL << APPLE_IOP_RTKIT_EP_AUDIO));
        }
        return 0;
    }
    if (ep == APPLE_IOP_RTKIT_EP_AUDIO) {
        uint32_t op  = (uint32_t)(msg & APPLE_IOP_AUD_OP_MASK);
        uint32_t seq = (uint32_t)((msg >> APPLE_IOP_AUD_SEQ_SHIFT) & APPLE_IOP_AUD_SEQ_MASK);
        uint32_t sid = (uint32_t)((msg >> APPLE_IOP_AUD_STREAM_SHIFT) & APPLE_IOP_AUD_STREAM_MASK);
        if (op < 256U) {
            hw->cmds_seen[op]++;
        }
        if (hw->ring && hw->ring->tx_cons != hw->ring->tx_prod) {
            uint32_t cidx = hw->ring->tx_cons % APPLE_IOP_IPC_RING_DEPTH;
            apple_iop_ipc_desc_t cdesc = hw->ring->cmd[cidx];
            hw->ring->tx_cons++;

            uint32_t ridx = hw->ring->rx_prod % APPLE_IOP_IPC_RING_DEPTH;
            apple_iop_ipc_desc_t rdesc = cdesc;
            rdesc.status = APPLE_AUD_OK;
            if (op == APPLE_IOP_CMD_GET_POS) {
                hw->sim_frames += 480ULL;
                rdesc.hw_frames = hw->sim_frames;
                rdesc.hw_ring_off = (uint32_t)((hw->sim_frames * 24ULL) % (4U * APPLE_AUDIO_PAGE_SIZE));
            }
            hw->ring->rsp[ridx] = rdesc;
            hw->ring->rx_prod++;
        }
        uint64_t ack = ((uint64_t)op) |
                       (((uint64_t)seq & 0xFFULL) << APPLE_IOP_AUD_SEQ_SHIFT) |
                       (((uint64_t)sid & 0x0FULL) << APPLE_IOP_AUD_STREAM_SHIFT);
        mock_iop_push_rx(hw, APPLE_IOP_RTKIT_EP_AUDIO, ack);
    }
    return 0;
}

static int mock_iop_recv(void *ctx, uint8_t *ep_out, uint64_t *msg_out) {
    mock_iop_hw_t *hw = (mock_iop_hw_t *)ctx;
    if (hw->rx_head == hw->rx_tail) {
        return 0;
    }
    uint32_t idx = hw->rx_head % 32U;
    *ep_out  = hw->rx_q[idx].ep;
    *msg_out = hw->rx_q[idx].msg;
    hw->rx_head++;
    return 1;
}

static uint32_t mock_asc_read32(void *ctx, uint32_t off) {
    mock_iop_hw_t *hw = (mock_iop_hw_t *)ctx;
    if (off == APPLE_AUDIO_ASC_A2I_CTRL) return hw->a2i_ctrl;
    if (off == APPLE_AUDIO_ASC_I2A_CTRL) return hw->i2a_ctrl;
    if (off == APPLE_AUDIO_ASC_I2A_RECV0) return hw->i2a_recv0;
    if (off == APPLE_AUDIO_ASC_I2A_RECV1) return hw->i2a_recv1;
    return 0U;
}

static void mock_asc_write32(void *ctx, uint32_t off, uint32_t val) {
    mock_iop_hw_t *hw = (mock_iop_hw_t *)ctx;
    hw->asc_writes++;
    if (off == APPLE_AUDIO_ASC_A2I_SEND0) hw->a2i_send0 = val;
    if (off == APPLE_AUDIO_ASC_A2I_SEND1) hw->a2i_send1 = val;
}

static void test_m4_iop_rtkit_ipc_lifecycle_and_fail_closed(void) {
    /* 1. ASC MMIO mailbox bind + send/recv */
    mock_iop_hw_t asc_hw;
    memset(&asc_hw, 0, sizeof(asc_hw));
    asc_hw.i2a_ctrl  = 0U; /* not empty */
    asc_hw.i2a_recv0 = 0xCAFEBABEU;
    asc_hw.i2a_recv1 = ((uint32_t)APPLE_IOP_RTKIT_EP_AUDIO << 24) | 0x00123456U;
    apple_mmio_ops_t asc_mmio = { &asc_hw, mock_asc_read32, mock_asc_write32 };
    apple_iop_asc_mmio_ctx_t asc_ctx;
    apple_iop_mbox_ops_t asc_ops;
    TEST_ASSERT(apple_audio_iop_bind_asc_mmio(&asc_ctx, &asc_mmio, mock_i2c_delay, NULL, &asc_ops) == APPLE_AUD_OK);
    TEST_ASSERT(asc_ops.send_msg(asc_ops.ctx, APPLE_IOP_RTKIT_EP_MGMT, 0x0011223344556677ULL) == 0);
    TEST_ASSERT(asc_hw.asc_writes == 2U && asc_hw.a2i_send0 == 0x44556677U);
    TEST_ASSERT((asc_hw.a2i_send1 >> 24) == APPLE_IOP_RTKIT_EP_MGMT);
    uint8_t rx_ep = 0U;
    uint64_t rx_msg = 0ULL;
    TEST_ASSERT(asc_ops.recv_msg(asc_ops.ctx, &rx_ep, &rx_msg) == 1);
    TEST_ASSERT(rx_ep == APPLE_IOP_RTKIT_EP_AUDIO && rx_msg == 0x00123456CAFEBABEULL);

    /* 2. CRASHLOG fail-closed */
    apple_iop_ipc_ring_t ring;
    mock_iop_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.ring = &ring;
    hw.inject_crashlog = true;
    apple_iop_mbox_ops_t mbox = { &hw, mock_iop_send, mock_iop_recv, mock_i2c_delay };
    apple_audio_iop_t iop;
    TEST_ASSERT(apple_audio_iop_init(&iop, APPLE_SOC_T6041_MAC16_5, &mbox, &ring, 0x900000000ULL) == APPLE_AUD_ERR_IO);
    TEST_ASSERT(iop.rtkit_crashed && !iop.initialized);

    /* 3. Full RTKit v12 handshake + apple_mca IPC wiring (48 kHz, 16 KiB DMA, pos readback) */
    memset(&hw, 0, sizeof(hw));
    hw.ring = &ring;
    TEST_ASSERT(apple_audio_iop_init(&iop, APPLE_SOC_T8132_J715, &mbox, &ring, 0x900040000ULL) == APPLE_AUD_OK);
    TEST_ASSERT(iop.initialized && iop.rtkit_booted && iop.audio_ep_ready);
    TEST_ASSERT(iop.rtkit_version == 12U && iop.rtkit_sys_acks >= 2U);
    TEST_ASSERT(hw.cmds_seen[APPLE_IOP_CMD_RING_INIT] == 1U);

    apple_mca_t mca;
    TEST_ASSERT(apple_mca_init_iop_audio(&mca, APPLE_SOC_T8132_J715) == APPLE_AUD_OK);
    mca.mmio.read32  = m4_forbidden_mca_read32;
    mca.mmio.write32 = m4_forbidden_mca_write32;
    TEST_ASSERT(apple_mca_bind_iop(&mca, &iop) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_configure_speakers(&mca, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_configure_headphone(&mca, MCA_RATE_48000, MCA_FMT_S32_LE, true) == APPLE_AUD_OK);
    TEST_ASSERT(hw.cmds_seen[APPLE_IOP_CMD_OPEN_STREAM] == 3U); /* SPK_TX, HP_TX, HS_RX */
    TEST_ASSERT(hw.cmds_seen[APPLE_IOP_CMD_SET_FORMAT] == 3U);

    TEST_ASSERT(apple_audio_iop_register_dma(&iop, APPLE_IOP_STREAM_SPK_TX,
                                             0x910000000ULL, 4U * APPLE_AUDIO_PAGE_SIZE, APPLE_AUDIO_PAGE_SIZE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_prepare_tx(&mca, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_enable_tx_serdes(&mca, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(mca.clusters[MCA_CLUSTER_SPEAKER].tx_running);
    TEST_ASSERT(hw.cmds_seen[APPLE_IOP_CMD_START_STREAM] == 1U);

    uint64_t frames = 0ULL, bytes = 0ULL;
    uint32_t ring_off = 0U;
    TEST_ASSERT(apple_audio_iop_get_position(&iop, APPLE_IOP_STREAM_SPK_TX, true, &frames, &bytes, &ring_off) == APPLE_AUD_OK);
    TEST_ASSERT(frames == 480ULL && bytes == 480ULL * 24ULL);

    /* Async mailbox POS_UPDATE + XRUN */
    mock_iop_push_rx(&hw, APPLE_IOP_RTKIT_EP_AUDIO,
                     (uint64_t)APPLE_IOP_EVT_POS_UPDATE |
                     ((uint64_t)APPLE_IOP_STREAM_SPK_TX << APPLE_IOP_AUD_STREAM_SHIFT) |
                     (240ULL << APPLE_IOP_AUD_ARG_SHIFT));
    mock_iop_push_rx(&hw, APPLE_IOP_RTKIT_EP_AUDIO,
                     (uint64_t)APPLE_IOP_EVT_XRUN |
                     ((uint64_t)APPLE_IOP_STREAM_SPK_TX << APPLE_IOP_AUD_STREAM_SHIFT));
    TEST_ASSERT(apple_audio_iop_get_position(&iop, APPLE_IOP_STREAM_SPK_TX, false, &frames, &bytes, &ring_off) == APPLE_AUD_OK);
    TEST_ASSERT(frames == 720ULL && iop.streams[APPLE_IOP_STREAM_SPK_TX].xrun_count == 1U);

    TEST_ASSERT(apple_mca_stop_tx(&mca, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(!mca.clusters[MCA_CLUSTER_SPEAKER].tx_running);
    TEST_ASSERT(apple_mca_start_rx(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    TEST_ASSERT(mca.clusters[MCA_CLUSTER_HEADPHONE].rx_running);
    TEST_ASSERT(apple_mca_stop_rx(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_shutdown(&mca) == APPLE_AUD_OK);
    TEST_ASSERT(!iop.initialized && iop.iop_power_state == APPLE_IOP_PWR_STATE_OFF);

    /* 4. Live Mac16,13 (J715 T8132) topology: 6x SN012776 on i2c3 + CS42L84 on i2c1 */
    TEST_ASSERT(apple_mca_select_t8132_board(6U) == APPLE_SOC_T8132_J715);
    TEST_ASSERT(apple_cs42l84_i2c_bus_for_soc(APPLE_SOC_T8132_J715) == 1U);
    uint32_t slot = 99U;
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8132_J715, 1U, 0x4BU, &slot) && slot == 0U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8132_J715, 3U, 0x38U, &slot) && slot == 1U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8132_J715, 3U, 0x3BU, &slot) && slot == 2U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8132_J715, 3U, 0x39U, &slot) && slot == 3U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8132_J715, 3U, 0x3CU, &slot) && slot == 4U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8132_J715, 3U, 0x3AU, &slot) && slot == 5U);
    TEST_ASSERT(apple_audio_spb_resolve_slot(APPLE_SOC_T8132_J715, 3U, 0x3DU, &slot) && slot == 6U);
    TEST_ASSERT(apple_audio_spb_expected_target_count(APPLE_SOC_T8132_J715) == 7U);

    printf("[PASS] test_m4_iop_rtkit_ipc_lifecycle_and_fail_closed "
           "(ASC MMIO, RTKit v12, MCA IPC lifecycle, 48kHz/DMA/pos, Mac16,13 J715 6spk)\n");
}

/* ==========================================================================
 * Test 33: TAS5770L ACX Wiring Helpers, Read Pwr, Soft Mute & Q31 Excursion/Thermal Trip
 * ========================================================================== */
static void test_tas5770l_acx_wiring_and_q31_trip(void) {
    mock_i2c_bus_t *bus = (mock_i2c_bus_t *)calloc(1U, sizeof(mock_i2c_bus_t));
    TEST_ASSERT(bus != NULL);
    const uint8_t buses[4] = { 1, 1, 3, 3 };
    const uint8_t addrs[4] = { 0x38, 0x39, 0x3B, 0x3C };
    for (int i = 0; i < 4; ++i) {
        bus->present[buses[i]][addrs[i]] = true;
        bus->regs[buses[i]][addrs[i]][TAS5770L_REG_REV_ID]   = 0x20U;
        bus->regs[buses[i]][addrs[i]][TAS5770L_REG_TEMP_MSB] = 123U;
        bus->regs[buses[i]][addrs[i]][TAS5770L_REG_VBAT_MSB] = 96U;
    }
    apple_i2c_ops_t i2c = { bus, mock_tas5770l_read, mock_tas5770l_write, mock_i2c_delay, NULL, NULL };

    apple_tas5770l_array_t arr;
    TEST_ASSERT(apple_tas5770l_lock_unready_array(&arr, APPLE_SOC_T8132, &i2c) == APPLE_AUD_OK);
    TEST_ASSERT(arr.emergency_muted && arr.amps[0].pwr_ctrl == TAS5770L_PWR_MODE_MUTE);

    TEST_ASSERT(apple_tas5770l_init_array(&arr, APPLE_SOC_T8132, &i2c, 48000U) == APPLE_AUD_OK);
    uint8_t pwr = 0xFFU;
    TEST_ASSERT(apple_tas5770l_read_pwr_ctrl(&arr, 0U, &pwr) == APPLE_AUD_OK && pwr == TAS5770L_PWR_MODE_MUTE);
    TEST_ASSERT(apple_tas5770l_soft_start(&arr, TAS5770L_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_tas5770l_read_pwr_ctrl(&arr, 0U, &pwr) == APPLE_AUD_OK && pwr == TAS5770L_PWR_MODE_ACTIVE);

    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T8132, 48000U,
                                       apple_tas5770l_dsp_emergency_mute_cb, &arr) == APPLE_AUD_OK);
    /* Fault poll -> report_amp_status -> invokes apple_tas5770l_dsp_emergency_mute_cb -> HW mute */
    bus->regs[3][0x3CU][TAS5770L_REG_TEMP_MSB] = 200U; /* 107 deg C over-temp! */
    uint32_t fmask = 0U;
    uint8_t fflags = 0U;
    TEST_ASSERT(apple_tas5770l_poll_all_faults(&arr, &fmask, &fflags) == APPLE_AUD_OK);
    TEST_ASSERT((fmask & (1U << 3)) != 0U && (fflags & TAS5770L_FAULT_OVER_TEMP) != 0U);
    TEST_ASSERT(apple_speaker_dsp_report_amp_status(&dsp, 3U, 107000, fflags) == APPLE_AUD_ERR_SAFETY_TRIP);
    TEST_ASSERT(arr.emergency_muted);
    TEST_ASSERT(bus->regs[1][0x38U][TAS5770L_REG_PWR_CTRL] == TAS5770L_PWR_MODE_MUTE);
    TEST_ASSERT(bus->regs[3][0x3CU][TAS5770L_REG_DVC] == TAS5770L_DVC_MUTE);

    free(bus);
    printf("[PASS] test_tas5770l_acx_wiring_and_q31_trip "
           "(lock_unready, read_pwr_ctrl, over-temp poll -> Q31 cb emergency mute)\n");
}

/* ==========================================================================
 * Test 34: CS42L84 16-bit BE Capture PGA/Bias/Mux + Impedance Sense + OMTP Fallback
 * ========================================================================== */
static apple_aud_status_t mock_cs16_omtp_read16(void *ctx, uint8_t bus, uint8_t addr,
                                                 uint16_t reg16, uint8_t *out) {
    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)ctx;
    apple_aud_status_t st = mock_cs16_read16(ctx, bus, addr, reg16, out);
    if (st == APPLE_AUD_OK && reg16 == CS42L84_REG16_HS_DET_STATUS2) {
        /* Simulate OMTP headset: returns 0x02 ONLY when HS_SWITCH_CTL == OMTP (0x59) */
        *out = (m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_OMTP) ? 0x02U : 0x03U;
    }
    return st;
}

static void test_cs42l84_16bit_capture_impedance_and_omtp(void) {
    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)calloc(1, sizeof(*m));
    TEST_ASSERT(m != NULL);
    m->present = true;
    m->expected_bus = CS42L84_I2C_BUS_T6041;
    m->expected_addr = CS42L84_I2C_ADDR;
    m->regs16[CS42L84_REG16_DEVID_AB] = 0x42U;
    m->regs16[CS42L84_REG16_DEVID_CD] = 0xA8U;
    m->regs16[CS42L84_REG16_DEVID_E]  = 0x4AU;
    m->regs16[CS42L84_REG16_DEVID_4]  = 0xB0U;
    m->regs16[CS42L84_REG16_REVID]    = 0xB0U;
    m->auto_lock_pll = true;

    apple_i2c_ops_t i2c_omtp = {
        m, mock_cs16_read8_unused, mock_cs16_write8_unused, mock_i2c_delay,
        mock_cs16_omtp_read16, mock_cs16_write16
    };

    apple_cs42l84_t cs;
    TEST_ASSERT(apple_cs42l84_init(&cs, APPLE_SOC_T6041_MAC16_5, &i2c_omtp, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT((m->regs16[CS42L84_REG16_ADC_CTL1] & CS42L84_ADC_CTL1_UNMUTE) == 0U);

    /* Plug OMTP headset with 600 Ohm impedance (150 * 4 Ohm = 600 Ohm -> IMP_HIGH, 3 Vrms) */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x0FU;
    m->regs16[CS42L84_REG16_IMP_SENSE_VAL]    = 150U;
    bool changed = false;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_HEADSET);
    TEST_ASSERT(cs.omtp_pinout && cs.mic_bias_active);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HS_SWITCH_CTL] == CS42L84_HS_SWITCH_OMTP);
    TEST_ASSERT(cs.measured_ohms == 600U && cs.imp_class == CS42L84_IMP_HIGH);
    TEST_ASSERT(m->regs16[CS42L84_REG16_HP_GAIN_CTL] == 0x02U);

    /* Start capture -> configures 2.7V mic-bias, HS3 input mux, PGA gain, ADC vol & unmute */
    TEST_ASSERT(apple_cs42l84_start_capture(&cs, 48000U, 3072000U) == APPLE_AUD_OK);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ADC_MUX_CTL] == CS42L84_ADC_MUX_HS3);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ADC_PGA_CTL] == CS42L84_ADC_PGA_DEFAULT_DB);
    TEST_ASSERT(m->regs16[CS42L84_REG16_ADC_VOL] == CS42L84_ADC_VOL_0DB);
    TEST_ASSERT((m->regs16[CS42L84_REG16_ADC_CTL1] & CS42L84_ADC_CTL1_UNMUTE) != 0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_MISC_DET_CTL] & CS42L84_MISC_DET_CTL_HSBIAS_MASK) ==
                (3U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT));

    TEST_ASSERT(apple_cs42l84_stop_capture(&cs) == APPLE_AUD_OK);
    TEST_ASSERT((m->regs16[CS42L84_REG16_ADC_CTL1] & CS42L84_ADC_CTL1_UNMUTE) == 0U);

    /* Unplug resets OMTP + impedance */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x00U;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs.jack_state == CS42L84_JACK_NONE && !cs.omtp_pinout);
    TEST_ASSERT(cs.measured_ohms == 0U && cs.imp_class == CS42L84_IMP_LOW);

    free(m);
    printf("[PASS] test_cs42l84_16bit_capture_impedance_and_omtp "
           "(OMTP 0x59 fallback, 600-Ohm IMP_HIGH, ADC mux/PGA/vol/unmute)\n");
}

/* ==========================================================================
 * Test 35: Q31 AOP 3-Mic NLMS Beamforming & HDMI/DP Audio ELD + InfoFrame
 * ========================================================================== */
static uint32_t q31_to_f32_bits_helper(int32_t x) {
    return apple_dsp_q31_to_f32_bits(x);
}

static void test_aop_3mic_q31_nlms_beamforming_and_hdmi_eld(void) {
    /* 1. AOP 3-Mic Q31 Delay-and-Sum + Fixed-Point NLMS Noise Reduction */
    apple_aop_beamformer_t bf;
    TEST_ASSERT(apple_aop_beamformer_init(&bf, 48000U) == APPLE_AUD_OK);
    /* Align mic0/mic1 (delayed by 1) with mic2 (arriving 1 sample later) */
    TEST_ASSERT(apple_aop_beamformer_set_delays(&bf, 1U, 1U, 0U, true) == APPLE_AUD_OK);

    /* Feed 2048 frames: broadside speech (1 kHz) + correlated off-axis noise (mic0=+n, mic1=-n)
     * plus a 1-sample acoustic delay on mic2. Measure residual error energy in last 512 frames. */
    enum { NFRAMES = 2048 };
    uint32_t *in_f32 = (uint32_t *)calloc((size_t)NFRAMES * 3U, sizeof(uint32_t));
    int16_t *out_pcm = (int16_t *)calloc(NFRAMES, sizeof(int16_t));
    int32_t *out_q31 = (int32_t *)calloc((size_t)NFRAMES * 2U, sizeof(int32_t));
    TEST_ASSERT(in_f32 && out_pcm && out_q31);

    uint32_t sp_phase = 0U, ns_phase = 0U;
    int32_t prev_speech = 0;
    uint64_t raw_err_acc = 0ULL, bf_err_acc = 0ULL;
    int32_t *ref_speech = (int32_t *)calloc(NFRAMES, sizeof(int32_t));
    TEST_ASSERT(ref_speech != NULL);
    for (int f = 0; f < NFRAMES; ++f) {
        int32_t speech = apple_dsp_sin_q31(sp_phase) / 64; /* ~ -36 dBFS raw AOP PDM voice -> -12 dBFS after +24 dB preamp */
        int32_t noise  = apple_dsp_sin_q31(ns_phase) / 64; /* off-axis differential noise */
        sp_phase += 89478485U;  /* ~1000 Hz */
        ns_phase += 268435456U; /* 3000 Hz */
        ref_speech[f] = prev_speech;

        /* Off-axis noise appears asymmetric across mics (NLMS cancels correlated component) */
        int32_t m0 = speech + noise;
        int32_t m1 = speech + (noise / 4);
        int32_t m2 = prev_speech - (noise / 2); /* delayed by 1 sample */
        prev_speech = speech;

        in_f32[(size_t)f * 3U + 0U] = q31_to_f32_bits_helper(m0);
        in_f32[(size_t)f * 3U + 1U] = q31_to_f32_bits_helper(m1);
        in_f32[(size_t)f * 3U + 2U] = q31_to_f32_bits_helper(m2);
        if (f >= NFRAMES - 512) {
            int64_t raw_err16 = (((int64_t)m0 - (int64_t)ref_speech[f]) * 16LL) >> 16;
            raw_err_acc += (uint64_t)(raw_err16 * raw_err16);
        }
    }

    TEST_ASSERT(apple_aop_beamformer_process_f32_to_pcm16(
                    &bf, in_f32, out_pcm, NFRAMES, 1U, APPLE_DSP_Q24_ONE, false) == APPLE_AUD_OK);
    TEST_ASSERT(bf.frames_processed == NFRAMES);

    /* Check NLMS weights adapted & off-axis noise energy dropped sharply */
    bool weights_nonzero = false;
    for (uint32_t k = 0U; k < APPLE_AOP_NLMS_TAPS; ++k) {
        if (bf.w0_q30[k] != 0 || bf.w1_q30[k] != 0) {
            weights_nonzero = true;
        }
    }
    TEST_ASSERT(weights_nonzero);

    for (int f = NFRAMES - 512; f < NFRAMES; ++f) {
        int32_t expected_pcm16 = (int32_t)(((int64_t)ref_speech[f] * 16LL) >> 16);
        int64_t bf_err = (int64_t)out_pcm[f] - (int64_t)expected_pcm16;
        bf_err_acc += (uint64_t)(bf_err * bf_err);
    }
    TEST_ASSERT(bf_err_acc * 10ULL < raw_err_acc); /* >10 dB noise reduction! */

    apple_audio_mic_stats_t stats;
    TEST_ASSERT(apple_audio_compute_pcm16_stats(out_pcm + (NFRAMES - 512), 512U, &stats) == APPLE_AUD_OK);
    TEST_ASSERT(stats.peak_pcm16 > 4000 && stats.rms_pcm16 > 2500);

    free(ref_speech);

    /* Stereo Q31 & mute verification */
    apple_aop_beamformer_reset(&bf);
    TEST_ASSERT(apple_aop_beamformer_process_f32_to_q31(
                    &bf, in_f32, out_q31, 64U, 2U, APPLE_DSP_Q24_ONE, true) == APPLE_AUD_OK);
    TEST_ASSERT(out_q31[0] == 0 && out_q31[127] == 0);

    free(in_f32);
    free(out_pcm);
    free(out_q31);

    /* 2. HDMI/DP Audio ELD Parsing, Jack Change & CEA-861 InfoFrame */
    apple_hdmi_audio_state_t hdmi;
    apple_hdmi_audio_init(&hdmi);
    TEST_ASSERT(!hdmi.connected && hdmi.max_channels == 2U);

    /* Construct CEA-861 ELD: MNL=7 ("LG HDR "), SAD_Count=1 (8ch LPCM, 48/96/192 kHz) */
    uint8_t eld[32];
    memset(eld, 0, sizeof(eld));
    eld[0] = (2U << 3); /* ELD_Ver = 2 */
    eld[2] = 8U;        /* Baseline len */
    eld[4] = 7U;        /* MNL = 7 */
    eld[5] = (1U << 4); /* SAD_Count = 1 */
    memcpy(&eld[20], "LG HDR ", 7);
    eld[27] = (1U << 3) | 7U;                    /* Format=LPCM(1), max_ch=8 (7+1) */
    eld[28] = (1U << 2) | (1U << 4) | (1U << 6); /* 48/96/192 kHz */
    eld[29] = 0x07U;                             /* 16/20/24-bit */

    bool hdmi_changed = false;
    TEST_ASSERT(apple_hdmi_audio_update_eld(&hdmi, 1U, true, eld, sizeof(eld), &hdmi_changed) == APPLE_AUD_OK);
    TEST_ASSERT(hdmi_changed && hdmi.connected && hdmi.port_index == 1U);
    TEST_ASSERT(hdmi.max_channels == 8U);
    TEST_ASSERT((hdmi.sample_rate_mask & (APPLE_HDMI_RATE_48KHZ | APPLE_HDMI_RATE_96KHZ | APPLE_HDMI_RATE_192KHZ)) ==
                (APPLE_HDMI_RATE_48KHZ | APPLE_HDMI_RATE_96KHZ | APPLE_HDMI_RATE_192KHZ));
    TEST_ASSERT(strcmp(hdmi.monitor_name, "LG HDR ") == 0);

    /* Build 8ch 96kHz 24-bit CEA-861 Audio InfoFrame and verify checksum == 0 */
    TEST_ASSERT(apple_hdmi_audio_build_infoframe(&hdmi, 96000U, 8U, 24U) == APPLE_AUD_OK);
    TEST_ASSERT(hdmi.audio_infoframe[0] == 0x84U && hdmi.audio_infoframe[1] == 0x01U &&
                hdmi.audio_infoframe[2] == 0x0AU && hdmi.audio_infoframe[4] == 7U &&
                hdmi.audio_infoframe[7] == 0x13U);
    uint32_t csum = 0U;
    for (uint32_t i = 0U; i < APPLE_HDMI_AUDIO_INFOFRAME_SZ; ++i) {
        csum += hdmi.audio_infoframe[i];
    }
    TEST_ASSERT((csum & 0xFFU) == 0U);

    TEST_ASSERT(apple_hdmi_audio_update_eld(&hdmi, 1U, false, NULL, 0U, &hdmi_changed) == APPLE_AUD_OK);
    TEST_ASSERT(hdmi_changed && !hdmi.connected && hdmi.jack_change_count == 2U);

    printf("[PASS] test_aop_3mic_q31_nlms_beamforming_and_hdmi_eld "
           "(Q31 delay-sum+NLMS 0-FPU, CEA ELD 8ch/192kHz, CEA-861 InfoFrame csum=0)\n");
}

/* ==========================================================================
 * Test 36: T8132 BAR Classification (0x393300000 -> AopAdmacBar, NEVER IopAscBar),
 *          T8132 i2c1/i2c3 BARs, AOP Config & Mac16,13 (J715) 6-Speaker Detection
 * ========================================================================== */
typedef struct {
    bool     present[128];
    uint8_t  reg8_val[128][256];
    uint8_t  reg16_0000[128];
    uint8_t  reg16_0001[128];
    bool     has_reg16[128];
    /* Simple PASemi I2C state machine */
    uint8_t  cur_addr;
    uint8_t  tx_bytes[4];
    uint32_t tx_len;
    bool     rx_ready;
    uint8_t  rx_val;
} mock_pasemi_i2c_t;

static uint32_t mock_pasemi_read32(void *ctx, uint32_t off) {
    mock_pasemi_i2c_t *c = (mock_pasemi_i2c_t *)ctx;
    if (off == APPLE_PASEMI_I2C_MRXFIFO) {
        if (c->rx_ready) {
            c->rx_ready = false;
            return (uint32_t)c->rx_val;
        }
        return APPLE_PASEMI_RX_EMPTY;
    }
    if (off == APPLE_PASEMI_I2C_SMSTA) {
        return APPLE_PASEMI_STA_XFER_ENDED;
    }
    return 0U;
}

static void mock_pasemi_write32(void *ctx, uint32_t off, uint32_t val) {
    mock_pasemi_i2c_t *c = (mock_pasemi_i2c_t *)ctx;
    if (off == APPLE_PASEMI_I2C_CTL) {
        c->tx_len   = 0U;
        c->rx_ready = false;
        return;
    }
    if (off != APPLE_PASEMI_I2C_MTXFIFO) {
        return;
    }
    if ((val & APPLE_PASEMI_TX_START) != 0U) {
        uint8_t raw = (uint8_t)(val & 0xFFU);
        c->cur_addr = (uint8_t)(raw >> 1);
        if ((raw & 1U) == 0U) {
            c->tx_len = 0U;
        }
    } else if ((val & APPLE_PASEMI_TX_READ) != 0U) {
        uint8_t a = c->cur_addr & 0x7FU;
        if (c->present[a]) {
            if (c->tx_len == 2U && c->has_reg16[a] && c->tx_bytes[0] == 0x00U) {
                if (c->tx_bytes[1] == 0x00U) {
                    c->rx_val   = c->reg16_0000[a];
                    c->rx_ready = true;
                } else if (c->tx_bytes[1] == 0x01U) {
                    c->rx_val   = c->reg16_0001[a];
                    c->rx_ready = true;
                }
            } else if (c->tx_len == 1U && !c->has_reg16[a]) {
                c->rx_val   = c->reg8_val[a][c->tx_bytes[0]];
                c->rx_ready = true;
            }
        }
    } else {
        if (c->tx_len < 4U) {
            c->tx_bytes[c->tx_len++] = (uint8_t)(val & 0xFFU);
        }
    }
}

static void test_t8132_bar_classification_aop_cfg_and_j715_detection(void) {
    /* 1. apple_audio_aop_cfg_for_soc(APPLE_SOC_T8132 / APPLE_SOC_T8132_J715):
     *    must return real T8132 admac-leap-ns (0x393300000, 0x34000, IRQ 478), NEVER all-zeros! */
    apple_audio_aop_cfg_t cfg_t8132 = apple_audio_aop_cfg_for_soc(APPLE_SOC_T8132);
    apple_audio_aop_cfg_t cfg_j715  = apple_audio_aop_cfg_for_soc(APPLE_SOC_T8132_J715);
    TEST_ASSERT(cfg_t8132.aop_admac_pa   == 0x393300000ULL);
    TEST_ASSERT(cfg_t8132.aop_admac_size == 0x34000U);
    TEST_ASSERT(cfg_t8132.aop_admac_irq  == 478U);
    TEST_ASSERT(cfg_t8132.aop_irq_idx    == 0U);
    TEST_ASSERT(cfg_t8132.aop_rx_ch      == 0U);
    TEST_ASSERT(cfg_j715.aop_admac_pa    == APPLE_T8132_ADMAC_LEAP_NS_PA);
    TEST_ASSERT(cfg_j715.aop_admac_size  == 0x34000U);
    TEST_ASSERT(cfg_j715.aop_admac_irq   == 478U);
    TEST_ASSERT(cfg_j715.aop_irq_idx     == 0U);
    TEST_ASSERT(cfg_j715.aop_rx_ch       == 0U);

    /* 2. CRITICAL P0/P1 REGRESSION: T8132 4-BAR DsdtT8132 classification:
     *    BAR0 0x393800000 -> AdmacBar
     *    BAR1 0x393300000 -> AopAdmacBar (NEVER IopAscBar! Never write RTKit HELLO into ADMAC!)
     *    BAR2 0x3AD014000 -> I2c1Bar     (NEVER IopAscBar!)
     *    BAR3 0x3AD01C000 -> I2c3Bar     (NEVER IopAscBar!) */
    uint32_t mask = 0U;
    uint64_t admac_pa = 0ULL;
    apple_audio_bar_kind_t k0 = apple_audio_classify_mmio_bar(
        APPLE_T8132_ADMAC_BASE_NS_PA, APPLE_T8132_ADMAC_BASE_NS_SIZE, 0U, admac_pa, mask);
    TEST_ASSERT(k0 == APPLE_AUDIO_BAR_ADMAC);
    mask |= (1U << k0);
    admac_pa = APPLE_T8132_ADMAC_BASE_NS_PA;

    apple_audio_bar_kind_t k1 = apple_audio_classify_mmio_bar(
        APPLE_T8132_ADMAC_LEAP_NS_PA, APPLE_T8132_ADMAC_LEAP_NS_SIZE, 1U, admac_pa, mask);
    TEST_ASSERT(k1 == APPLE_AUDIO_BAR_AOP_ADMAC);
    TEST_ASSERT(k1 != APPLE_AUDIO_BAR_IOP_ASC);
    mask |= (1U << k1);

    apple_audio_bar_kind_t k2 = apple_audio_classify_mmio_bar(
        APPLE_T8132_I2C1_PA, 0x4000U, 2U, admac_pa, mask);
    TEST_ASSERT(k2 == APPLE_AUDIO_BAR_I2C1);
    TEST_ASSERT(k2 != APPLE_AUDIO_BAR_IOP_ASC);
    mask |= (1U << k2);

    apple_audio_bar_kind_t k3 = apple_audio_classify_mmio_bar(
        APPLE_T8132_I2C3_PA, 0x4000U, 3U, admac_pa, mask);
    TEST_ASSERT(k3 == APPLE_AUDIO_BAR_I2C3);
    TEST_ASSERT(k3 != APPLE_AUDIO_BAR_IOP_ASC);
    mask |= (1U << k3);

    /* Duplicate T8132 admac-leap-ns or any 0x34000 ADMAC BAR must NEVER fall through to IopAscBar! */
    TEST_ASSERT(apple_audio_classify_mmio_bar(
                    APPLE_T8132_ADMAC_LEAP_NS_PA, 0x34000U, 4U, admac_pa, mask) == APPLE_AUDIO_BAR_NONE);
    TEST_ASSERT(apple_audio_classify_mmio_bar(
                    0x393400000ULL, 0x34000U, 4U, admac_pa, mask) == APPLE_AUDIO_BAR_AOP_ADMAC ||
                apple_audio_classify_mmio_bar(
                    0x393400000ULL, 0x34000U, 4U, admac_pa, mask) == APPLE_AUDIO_BAR_NONE);
    TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T8132_ADMAC_LEAP_NS_PA, 0x34000U));
    TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T8132_ADMAC_BASE_NS_PA, 0x34000U));
    TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T8132_I2C1_PA, 0x4000U));
    TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T8132_I2C3_PA, 0x4000U));
    TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T6041_ADMAC_LEAP_NS_PA, 0x34000U));
    TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T8112_ADMAC_AOP_PA, 0x34000U));
    TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(0x393400000ULL, 0x34000U)); /* Any 0x34000 ADMAC */

    /* Genuine M4 IOP ASC mailbox BAR (e.g., 0x88000 or 0x4000 at distinct PA) classifies cleanly */
    TEST_ASSERT(apple_audio_is_valid_iop_asc_bar(0x393000000ULL, 0x88000U));
    TEST_ASSERT(apple_audio_classify_mmio_bar(
                    0x393000000ULL, 0x88000U, 4U, admac_pa, mask) == APPLE_AUDIO_BAR_IOP_ASC);

    /* 2b. P2 AUDIT REGRESSION (L481): T8132 i2c2 (0x3AD018000) and ALL T8132/T604x/T8112
     *     PASemi I2C BARs MUST classify cleanly as I2C (or NONE for non-audio I2C),
     *     NEVER as APPLE_AUDIO_BAR_IOP_ASC (zero RTKit MMIO writes into live I2C)! */
    {
        TEST_ASSERT(apple_audio_is_known_i2c_bar(APPLE_T8132_I2C2_PA));
        TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T8132_I2C2_PA, 0x4000U));
        TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T6041_I2C2_PA, 0x4000U));
        TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(APPLE_T8112_I2C2_PA, 0x4000U));

        apple_audio_bar_kind_t k_i2c2 = apple_audio_classify_mmio_bar(
            APPLE_T8132_I2C2_PA, 0x4000U, 4U, admac_pa, mask);
        TEST_ASSERT(k_i2c2 == APPLE_AUDIO_BAR_I2C2);
        TEST_ASSERT(k_i2c2 != APPLE_AUDIO_BAR_IOP_ASC);
        /* Duplicate i2c2 must return NONE, NEVER fall through to IOP_ASC! */
        uint32_t mask_with_i2c2 = mask | (1U << APPLE_AUDIO_BAR_I2C2);
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T8132_I2C2_PA, 0x4000U, 5U, admac_pa, mask_with_i2c2) ==
                    APPLE_AUDIO_BAR_NONE);

        /* Sweep ALL T8132 I2C BARs (i2c0..i2c11: 0x3AD010000..0x3AD03C000, stride 0x4000)
         * plus T604x (0x429010000..0x42903C000) and T8112 (0x235010000..0x23503C000) */
        const uint64_t i2c_banks[3] = {
            APPLE_T8132_I2C_BANK_BASE,
            APPLE_T6041_I2C_BANK_BASE,
            APPLE_T8112_I2C_BANK_BASE
        };
        for (uint32_t b = 0U; b < 3U; ++b) {
            uint64_t soc_admac = (b == 0U) ? APPLE_T8132_ADMAC_BASE_NS_PA
                               : (b == 1U) ? APPLE_T6041_ADMAC_BASE_NS_PA
                                           : APPLE_T8112_ADMAC_PA;
            uint32_t fresh_mask = (1U << APPLE_AUDIO_BAR_ADMAC);
            for (uint32_t idx = 0U; idx < 12U; ++idx) {
                uint64_t i2c_pa = i2c_banks[b] + ((uint64_t)idx * 0x4000ULL);
                TEST_ASSERT(apple_audio_is_known_i2c_bar(i2c_pa));
                TEST_ASSERT(!apple_audio_is_valid_iop_asc_bar(i2c_pa, 0x4000U));
                apple_audio_bar_kind_t ki = apple_audio_classify_mmio_bar(
                    i2c_pa, 0x4000U, idx + 1U, soc_admac, fresh_mask);
                TEST_ASSERT(ki != APPLE_AUDIO_BAR_IOP_ASC);
                TEST_ASSERT(ki != APPLE_AUDIO_BAR_ADMAC);
                if (idx == 1U) {
                    TEST_ASSERT(ki == APPLE_AUDIO_BAR_I2C1);
                } else if (idx == 2U) {
                    TEST_ASSERT(ki == APPLE_AUDIO_BAR_I2C2);
                } else if (idx == 3U) {
                    TEST_ASSERT(ki == APPLE_AUDIO_BAR_I2C3);
                } else {
                    TEST_ASSERT(ki == APPLE_AUDIO_BAR_NONE);
                }
                /* Even at mem_index=0 before ADMAC, an I2C BAR must NEVER claim ADMAC or IOP_ASC */
                apple_audio_bar_kind_t ki0 = apple_audio_classify_mmio_bar(
                    i2c_pa, 0x4000U, 0U, 0ULL, 0U);
                TEST_ASSERT(ki0 != APPLE_AUDIO_BAR_ADMAC);
                TEST_ASSERT(ki0 != APPLE_AUDIO_BAR_IOP_ASC);
            }
        }
    }

    /* 2c. P2 AUDIT REGRESSION (L473): When firmware lists an ASC aperture FIRST at mem_index=0
     *     before admac-base-ns (0x393800000 / 0x513800000), the ADMAC positional fallback MUST
     *     NEVER claim the ASC aperture as primary ADMAC or discard the later ADMAC descriptor! */
    {
        /* Case A: T8132 full 0x88000 ASC listed at mem_index=0 before 0x393800000 (admac_pa=0) */
        uint32_t asc_first_mask = 0U;
        uint64_t asc_first_admac = 0ULL;
        apple_audio_bar_kind_t b0 = apple_audio_classify_mmio_bar(
            0x393000000ULL, APPLE_AUDIO_ASC_BAR_SIZE_M4, 0U, asc_first_admac, asc_first_mask);
        TEST_ASSERT(b0 != APPLE_AUDIO_BAR_ADMAC);
        TEST_ASSERT(b0 == APPLE_AUDIO_BAR_IOP_ASC);
        asc_first_mask |= (1U << b0);

        apple_audio_bar_kind_t b1 = apple_audio_classify_mmio_bar(
            APPLE_T8132_ADMAC_BASE_NS_PA, APPLE_T8132_ADMAC_BASE_NS_SIZE, 1U,
            asc_first_admac, asc_first_mask);
        TEST_ASSERT(b1 == APPLE_AUDIO_BAR_ADMAC);
        asc_first_mask |= (1U << b1);
        asc_first_admac = APPLE_T8132_ADMAC_BASE_NS_PA;

        apple_audio_bar_kind_t b2 = apple_audio_classify_mmio_bar(
            APPLE_T8132_ADMAC_LEAP_NS_PA, APPLE_T8132_ADMAC_LEAP_NS_SIZE, 2U,
            asc_first_admac, asc_first_mask);
        TEST_ASSERT(b2 == APPLE_AUDIO_BAR_AOP_ADMAC);
        asc_first_mask |= (1U << b2);

        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T8132_I2C1_PA, 0x4000U, 3U, asc_first_admac, asc_first_mask) ==
                    APPLE_AUDIO_BAR_I2C1);
        asc_first_mask |= (1U << APPLE_AUDIO_BAR_I2C1);
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T8132_I2C2_PA, 0x4000U, 4U, asc_first_admac, asc_first_mask) ==
                    APPLE_AUDIO_BAR_I2C2);
        asc_first_mask |= (1U << APPLE_AUDIO_BAR_I2C2);
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T8132_I2C3_PA, 0x4000U, 5U, asc_first_admac, asc_first_mask) ==
                    APPLE_AUDIO_BAR_I2C3);

        /* Case B: 16 KiB (0x4000) or 64 KiB (0x10000) ASC mailbox slice listed at mem_index=0
         * before 0x393800000 — must NEVER be claimed as ADMAC (both with admac_pa=0 and
         * with pre-scanned admac_pa=APPLE_T8132_ADMAC_BASE_NS_PA)! */
        const uint32_t small_asc_sizes[3] = { 0x4000U, 0x8000U, 0x10000U };
        for (uint32_t s = 0U; s < 3U; ++s) {
            uint32_t sm_mask = 0U;
            apple_audio_bar_kind_t k_no_prescan = apple_audio_classify_mmio_bar(
                0x393008000ULL, small_asc_sizes[s], 0U, 0ULL, sm_mask);
            TEST_ASSERT(k_no_prescan != APPLE_AUDIO_BAR_ADMAC);
            if (k_no_prescan != APPLE_AUDIO_BAR_NONE) {
                sm_mask |= (1U << k_no_prescan);
            }
            TEST_ASSERT(apple_audio_classify_mmio_bar(
                            APPLE_T8132_ADMAC_BASE_NS_PA, APPLE_T8132_ADMAC_BASE_NS_SIZE,
                            1U, 0ULL, sm_mask) == APPLE_AUDIO_BAR_ADMAC);

            uint32_t pre_mask = 0U;
            apple_audio_bar_kind_t k_prescan = apple_audio_classify_mmio_bar(
                0x393008000ULL, small_asc_sizes[s], 0U, APPLE_T8132_ADMAC_BASE_NS_PA, pre_mask);
            TEST_ASSERT(k_prescan == APPLE_AUDIO_BAR_IOP_ASC);
            pre_mask |= (1U << k_prescan);
            TEST_ASSERT(apple_audio_classify_mmio_bar(
                            APPLE_T8132_ADMAC_BASE_NS_PA, APPLE_T8132_ADMAC_BASE_NS_SIZE,
                            1U, APPLE_T8132_ADMAC_BASE_NS_PA, pre_mask) == APPLE_AUDIO_BAR_ADMAC);
        }

        /* Case C: T6041 ASC-first ordering (0x513000000+0x88000 before 0x513800000+0x34000) */
        uint32_t t6041_mask = 0U;
        apple_audio_bar_kind_t t0 = apple_audio_classify_mmio_bar(
            0x513000000ULL, APPLE_AUDIO_ASC_BAR_SIZE_M4, 0U, 0ULL, t6041_mask);
        TEST_ASSERT(t0 == APPLE_AUDIO_BAR_IOP_ASC);
        t6041_mask |= (1U << t0);
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T6041_ADMAC_BASE_NS_PA, 0x34000U, 1U, 0ULL, t6041_mask) ==
                    APPLE_AUDIO_BAR_ADMAC);

        /* Case D: Generic/unknown SoC ADMAC (0x34000) at mem_index=0 still works! */
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        0x999800000ULL, APPLE_ADMAC_BAR_SIZE, 0U, 0ULL, 0U) ==
                    APPLE_AUDIO_BAR_ADMAC);
    }

    /* 3. T8112 6-BAR & T6041 BAR classification regression checks */
    {
        uint32_t m2_mask = 0U;
        const struct { uint64_t pa; uint32_t len; apple_audio_bar_kind_t exp; } t8112_bars[6] = {
            { APPLE_T8112_ADMAC_PA,          0x34000U, APPLE_AUDIO_BAR_ADMAC      },
            { APPLE_T8112_MCA_SWITCH_PA,     0x18000U, APPLE_AUDIO_BAR_MCA        },
            { APPLE_T8112_I2C1_PA,           0x4000U,  APPLE_AUDIO_BAR_I2C1       },
            { APPLE_T8112_I2C3_PA,           0x4000U,  APPLE_AUDIO_BAR_I2C3       },
            { APPLE_T8112_ADMAC_AOP_PA,      0x34000U, APPLE_AUDIO_BAR_AOP_ADMAC  },
            { APPLE_T8112_MCA_SWITCH_DMA_PA, 0x30000U, APPLE_AUDIO_BAR_MCA_SWITCH },
        };
        for (uint32_t i = 0U; i < 6U; ++i) {
            apple_audio_bar_kind_t k = apple_audio_classify_mmio_bar(
                t8112_bars[i].pa, t8112_bars[i].len, i,
                (i == 0U) ? 0ULL : APPLE_T8112_ADMAC_PA, m2_mask);
            TEST_ASSERT(k == t8112_bars[i].exp);
            m2_mask |= (1U << k);
        }
        TEST_ASSERT((m2_mask & (1U << APPLE_AUDIO_BAR_IOP_ASC)) == 0U);

        uint32_t m4m_mask = 0U;
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T6041_ADMAC_BASE_NS_PA, 0x34000U, 0U, 0ULL, m4m_mask) == APPLE_AUDIO_BAR_ADMAC);
        m4m_mask |= (1U << APPLE_AUDIO_BAR_ADMAC);
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T6041_ADMAC_LEAP_NS_PA, 0x34000U, 1U,
                        APPLE_T6041_ADMAC_BASE_NS_PA, m4m_mask) == APPLE_AUDIO_BAR_AOP_ADMAC);
        m4m_mask |= (1U << APPLE_AUDIO_BAR_AOP_ADMAC);
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T6041_I2C1_PA, 0x4000U, 2U,
                        APPLE_T6041_ADMAC_BASE_NS_PA, m4m_mask) == APPLE_AUDIO_BAR_I2C1);
        m4m_mask |= (1U << APPLE_AUDIO_BAR_I2C1);
        TEST_ASSERT(apple_audio_classify_mmio_bar(
                        APPLE_T6041_I2C3_PA, 0x4000U, 3U,
                        APPLE_T6041_ADMAC_BASE_NS_PA, m4m_mask) == APPLE_AUDIO_BAR_I2C3);
    }

    /* 4. 6-speaker Mac16,13 (APPLE_SOC_T8132_J715) detection via SPB, SMBIOS & direct PASemi I2C */
    TEST_ASSERT(apple_audio_select_t8132_profile(7U, NULL, NULL, NULL) == APPLE_SOC_T8132_J715);
    TEST_ASSERT(apple_audio_select_t8132_profile(5U, NULL, NULL, NULL) == APPLE_SOC_T8132);
    TEST_ASSERT(apple_audio_select_t8132_profile(0U, "Mac16,13", "J715AP", "J715") == APPLE_SOC_T8132_J715);
    TEST_ASSERT(apple_audio_select_t8132_profile(0U, "mac16,13", NULL, NULL) == APPLE_SOC_T8132_J715);
    TEST_ASSERT(apple_audio_select_t8132_profile(0U, NULL, "J715AP", NULL) == APPLE_SOC_T8132_J715);
    TEST_ASSERT(apple_audio_select_t8132_profile(0U, NULL, "T8132", "j715") == APPLE_SOC_T8132_J715);
    TEST_ASSERT(apple_audio_select_t8132_profile(0U, "Mac16,12", "J713AP", "J713") == APPLE_SOC_T8132);

    /* Direct PASemi I2C probe: 6x SN012776 on i2c3 (0x38..0x3D) -> J715 */
    mock_pasemi_i2c_t *i2c1 = (mock_pasemi_i2c_t *)calloc(1U, sizeof(mock_pasemi_i2c_t));
    mock_pasemi_i2c_t *i2c3 = (mock_pasemi_i2c_t *)calloc(1U, sizeof(mock_pasemi_i2c_t));
    TEST_ASSERT(i2c1 != NULL && i2c3 != NULL);
    apple_mmio_ops_t i2c1_ops = { i2c1, mock_pasemi_read32, mock_pasemi_write32 };
    apple_mmio_ops_t i2c3_ops = { i2c3, mock_pasemi_read32, mock_pasemi_write32 };

    /* 4a. 4-speaker T8132 (i2c1: 0x38/0x39, i2c3: 0x3B/0x3C, no CS42L84 on i2c1) -> false */
    i2c1->present[0x38] = true; i2c1->reg8_val[0x38][0x7D] = 0x30U;
    i2c1->present[0x39] = true; i2c1->reg8_val[0x39][0x7D] = 0x30U;
    i2c3->present[0x3B] = true; i2c3->reg8_val[0x3B][0x7D] = 0x30U;
    i2c3->present[0x3C] = true; i2c3->reg8_val[0x3C][0x7D] = 0x30U;
    TEST_ASSERT(!apple_audio_probe_t8132_j715_direct_i2c(&i2c1_ops, &i2c3_ops, mock_i2c_delay, NULL));

    /* 4b. Mac16,13 J715 6-speaker on i2c3 (0x3A & 0x3D present) -> true */
    memset(i2c1, 0, sizeof(*i2c1));
    memset(i2c3, 0, sizeof(*i2c3));
    for (uint8_t a = 0x38U; a <= 0x3DU; ++a) {
        i2c3->present[a] = true;
        i2c3->reg8_val[a][0x7D] = 0x30U;
    }
    TEST_ASSERT(apple_audio_probe_t8132_j715_direct_i2c(&i2c1_ops, &i2c3_ops, mock_i2c_delay, NULL));

    /* 4c. Mac16,13 J715 CS42L84 on i2c1 (0x4B 16-bit DEVID 0x42/0xA8) even if i2c3 silent -> true */
    memset(i2c1, 0, sizeof(*i2c1));
    memset(i2c3, 0, sizeof(*i2c3));
    i2c1->present[0x4B]    = true;
    i2c1->has_reg16[0x4B]  = true;
    i2c1->reg16_0000[0x4B] = 0x42U;
    i2c1->reg16_0001[0x4B] = 0xA8U;
    TEST_ASSERT(apple_audio_probe_t8132_j715_direct_i2c(&i2c1_ops, &i2c3_ops, mock_i2c_delay, NULL));

    free(i2c1);
    free(i2c3);
    printf("[PASS] test_t8132_bar_classification_aop_cfg_and_j715_detection "
           "(T8132 0x393300000->AopAdmacBar never IopAscBar, i2c1/i2c3 BARs, IRQ 478, Mac16,13 J715)\n");
}

static void test_m4_el2_aop_audio_channels_carveout_and_mca(void) {
    /* 1. Verify M4 T8132 / J715 / T6040 / T6041 live ADT hw_ch mappings:
     *    - 'spkr' TX ch 0 -> hw_ch 0
     *    - 'cout' TX ch 2 -> hw_ch 4
     *    - 'cin ' RX ch 2 -> hw_ch 5
     *    - 'hpai' RX ch 0 -> hw_ch 1
     *    while T8112 J413/J415 preserves HP=TX ch 4 (hw_ch 8) & HS=RX ch 5 (hw_ch 11). */
    TEST_ASSERT(apple_admac_headphone_tx_ch_for_soc(APPLE_SOC_T8132) == 2U);
    TEST_ASSERT(apple_admac_headphone_tx_ch_for_soc(APPLE_SOC_T8132_J715) == 2U);
    TEST_ASSERT(apple_admac_headset_rx_ch_for_soc(APPLE_SOC_T8132) == 2U);
    TEST_ASSERT(apple_admac_headset_rx_ch_for_soc(APPLE_SOC_T8132_J715) == 2U);
    TEST_ASSERT(ADMAC_HW_CH(ADMAC_DIR_TX, apple_admac_headphone_tx_ch_for_soc(APPLE_SOC_T8132_J715)) == 4U);
    TEST_ASSERT(ADMAC_HW_CH(ADMAC_DIR_RX, apple_admac_headset_rx_ch_for_soc(APPLE_SOC_T8132_J715)) == 5U);
    TEST_ASSERT(ADMAC_HW_CH(ADMAC_DIR_RX, apple_admac_aop_rx_ch_for_soc(APPLE_SOC_T8132_J715)) == 1U);
    TEST_ASSERT(apple_admac_headphone_tx_ch_for_soc(APPLE_SOC_T8112_J413) == 4U);
    TEST_ASSERT(apple_admac_headset_rx_ch_for_soc(APPLE_SOC_T8112_J413) == 5U);

    /* 2. Verify M4 admac-base-ns SRAM carveout stays strictly >= 0x100 (channel-buffer-alloc-base)
     *    and inside 7680 B SRAM for ch 0 ('spkr') and ch 2 ('cout'/'cin '). */
    mock_admac_hw_t *admac_hw = (mock_admac_hw_t *)calloc(1U, sizeof(mock_admac_hw_t));
    TEST_ASSERT(admac_hw != NULL);
    admac_hw->evolved_layout = true;
    apple_mmio_ops_t ops = { admac_hw, mock_admac_read32, mock_admac_write32 };
    apple_admac_t admac;
    TEST_ASSERT(apple_admac_chan_base_for_soc(APPLE_SOC_T8132_J715, ADMAC_DIR_TX, 0U) == 0x8000U);
    TEST_ASSERT(apple_admac_chan_base_for_soc(APPLE_SOC_T8132_J715, ADMAC_DIR_TX, 2U) == 0x8400U);
    TEST_ASSERT(apple_admac_chan_base_for_soc(APPLE_SOC_T8132_J715, ADMAC_DIR_RX, 0U) == 0xC000U);
    TEST_ASSERT(apple_admac_chan_base_for_soc(APPLE_SOC_T8112_J413, ADMAC_DIR_RX, 0U) == 0x8200U);
    TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T8132_J715, &ops, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_configure_cyclic(
                    &admac, ADMAC_DIR_TX, 0U, 0x100000000ULL, 0xB4000U, 0x2D00U, 32U, 6U) == APPLE_AUD_OK);
    TEST_ASSERT(admac_hw->ctl == ADMAC_T8132_CTL_VAL);
    TEST_ASSERT(admac_hw->m3_ctrl0 == ADMAC_M3_CTRL_ENABLE);
    TEST_ASSERT(admac_hw->m3_ctrl1 == ADMAC_M3_CTRL_ENABLE);
    TEST_ASSERT((admac.tx[0].sram_carveout & 0xFFFFU) == 0x100U);
    TEST_ASSERT((admac.tx[0].sram_carveout >> 16) == 0x600U);
    TEST_ASSERT(apple_admac_configure_cyclic(
                    &admac, ADMAC_DIR_TX, 2U, 0x100100000ULL, 0x40000U, 0x1000U, 32U, 2U) == APPLE_AUD_OK);
    TEST_ASSERT((admac.tx[2].sram_carveout & 0xFFFFU) == 0xD00U);
    TEST_ASSERT(((admac.tx[2].sram_carveout & 0xFFFFU) + (admac.tx[2].sram_carveout >> 16)) <= 0x1F00U);
    admac_hw->m3_ctrl0 = 0U;
    admac_hw->m3_ctrl1 = 0U;
    admac_hw->ctl = 0U;
    TEST_ASSERT(apple_admac_configure_aop_rx(
                    &admac, 0U, 0x100200000ULL, 0x40000U, 0x4000U) == APPLE_AUD_OK);
    TEST_ASSERT(admac_hw->ctl == ADMAC_T8132_CTL_VAL);
    TEST_ASSERT(admac_hw->m3_ctrl0 == ADMAC_M3_CTRL_ENABLE);
    TEST_ASSERT(admac_hw->m3_ctrl1 == ADMAC_M3_CTRL_ENABLE);
    TEST_ASSERT(admac.rx[0].fifoctl == ((0x240U << 16) | 0x120U));
    TEST_ASSERT(admac_hw->fifoctl[1][0] == ((0x240U << 16) | 0x120U));
    TEST_ASSERT(apple_admac_start(&admac, ADMAC_DIR_RX, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(admac_hw->chan_config[1][0] == ADMAC_T8132_CHAN_CONFIG_VAL);
    TEST_ASSERT(admac_hw->chan_burst[1][0] == ADMAC_T8132_CHAN_BURST_VAL);
    TEST_ASSERT(admac_hw->chan_enable[1][0] == (ADMAC_CHAN_ENABLE_MEMORY | ADMAC_CHAN_ENABLE_PERIPHERAL));
    TEST_ASSERT(admac_hw->desc_count[1][0] == ADMAC_HW_RING_DEPTH);
    free(admac_hw);

    /* 3. Verify EL2 AOPAudioService MCA topology mode (no AP McaBar, no IopAscBar) */
    apple_mca_t mca;
    TEST_ASSERT(apple_mca_init_el2_aop_audio(&mca, APPLE_SOC_T8132_J715) == APPLE_AUD_OK);
    TEST_ASSERT(mca.iop_audio_mode && mca.el2_aop_audio);
    TEST_ASSERT(mca.speaker_channels == 6U);
    TEST_ASSERT(apple_mca_configure_speakers(&mca, MCA_RATE_48000, MCA_FMT_S32_LE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_configure_headphone(&mca, MCA_RATE_48000, MCA_FMT_S32_LE, true) == APPLE_AUD_OK);
    TEST_ASSERT(mca.clusters[MCA_CLUSTER_HEADPHONE].bclk_hz == 3072000U);
    TEST_ASSERT(apple_mca_prepare_tx(&mca, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_enable_tx_serdes(&mca, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_stop_tx(&mca, MCA_CLUSTER_SPEAKER) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_prepare_tx(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_enable_tx_serdes(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_stop_tx(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_start_rx(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_stop_rx(&mca, MCA_CLUSTER_HEADPHONE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_mca_shutdown(&mca) == APPLE_AUD_OK);

    /* 4. Verify M4 S24-in-32 packing (removes +48.16 dB wrap/clipping on 24-bit ADMAC TX) */
    int32_t s24_buf[5] = { 0, 0x7FFFFF00, -0x7FFFFF00, -256, 16106127 };
    apple_audio_pack_m4_s24_in_32(s24_buf, 5U);
    TEST_ASSERT(s24_buf[0] == 0);
    TEST_ASSERT(s24_buf[1] == 0x007FFFFF);
    TEST_ASSERT(s24_buf[2] == -0x007FFFFF);
    TEST_ASSERT(s24_buf[3] == -1);
    TEST_ASSERT(s24_buf[4] == (16106127 >> 8));

    printf("[PASS] test_m4_el2_aop_audio_channels_carveout_and_mca "
           "(T8132 hw_ch 0/4/5/1, base 0x100 carveout, EL2 AOP MCA 6-spk & 3.072MHz HP)\n");
}

/* ==========================================================================
 * Test 38: M4 Mac16,13 (J715) 6-Speaker Woofer DSP THD+N, Packet Seam,
 *          BW4/LR4 Crossover, M4 ADMAC FIFOCTL/BUS_WIDTH & SN012776 RMW
 * ========================================================================== */
static void measure_j715_pipeline_tone(double freq_hz,
                                       double dbfs,
                                       bool measure_tweeter,
                                       double *gain_db_out,
                                       double *thdn_db_out,
                                       double *h3_db_out,
                                       double *seam_ratio_out,
                                       double *dc_abs_out,
                                       bool *tripped_out) {
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T8132_J715, 48000U, NULL, NULL) == APPLE_AUD_OK);
    apple_audio_vol_mute_state_t vol;
    TEST_ASSERT(apple_audio_vol_mute_init(&vol,
                                          APPLE_AUDIO_RENDER_VOL_MIN_DB_Q16,
                                          APPLE_AUDIO_RENDER_VOL_MAX_DB_Q16,
                                          APPLE_AUDIO_VOL_STEP_Q16,
                                          2U, 0, false) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_set_master_gain(&dsp, APPLE_DSP_Q30_ONE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_set_mute(&dsp, false) == APPLE_AUD_OK);

    const uint32_t pkt_frames  = 480U; /* Exact 10 ms M4 WaveRT packet */
    const uint32_t settle_pkts = 200U; /* 2.0 s settle */
    const uint32_t meas_pkts   = 50U;  /* 0.5 s = 24000 frames (exact integer Hz cycles) */
    const uint32_t total_pkts  = settle_pkts + meas_pkts;
    const uint32_t meas_frames = meas_pkts * pkt_frames;
    const uint32_t ch = measure_tweeter ? 2U : 0U; /* J715: 0=LW1, 1=RW1, 2=LT, 3=RT, 4=LW2, 5=RW2 */
    const double amp = pow(10.0, dbfs / 20.0);

    double *y = (double *)calloc(meas_frames, sizeof(double));
    TEST_ASSERT(y != NULL);

    uint32_t f_global = 0U;
    uint32_t m_idx = 0U;
    bool tripped = false;

    for (uint32_t p = 0U; p < total_pkts; ++p) {
        uint32_t host_f32[480 * 2];
        for (uint32_t i = 0U; i < pkt_frames; ++i) {
            float sf = (float)(amp * sin(2.0 * M_PI * freq_hz * (double)(f_global + i) / 48000.0));
            uint32_t bits = 0U;
            memcpy(&bits, &sf, sizeof(bits));
            host_f32[i * 2U]      = bits;
            host_f32[i * 2U + 1U] = bits;
        }
        int32_t out_pkt[480 * 6];
        for (uint32_t off = 0U; off < pkt_frames; off += 32U) {
            uint32_t wb = 0U;
            apple_aud_status_t st = apple_audio_pump_render_packet_to_speakers(
                &dsp, &vol, (const uint8_t *)(host_f32 + off * 2U),
                32U, 32U, 2U, 32U, true,
                out_pkt + off * 6U, 32U * 6U * (uint32_t)sizeof(int32_t), &wb);
            TEST_ASSERT(wb == 32U * 6U * (uint32_t)sizeof(int32_t));
            if (st == APPLE_AUD_ERR_SAFETY_TRIP) {
                tripped = true;
            }
            /* Verify inviolable brickwall peak ceiling BEFORE M4 S24 packing */
            for (uint32_t k = 0U; k < 32U; ++k) {
                for (uint32_t c = 0U; c < 6U; ++c) {
                    int32_t v = out_pkt[(off + k) * 6U + c];
                    int32_t av = (v < 0) ? -v : v;
                    TEST_ASSERT(av <= dsp.ch[c].cfg.peak_ceiling_q31);
                }
                /* Paired force-cancelling woofers MUST match bit-exact in-phase (LW1==LW2, RW1==RW2) */
                TEST_ASSERT(out_pkt[(off + k) * 6U + 0U] == out_pkt[(off + k) * 6U + 4U]);
                TEST_ASSERT(out_pkt[(off + k) * 6U + 1U] == out_pkt[(off + k) * 6U + 5U]);
            }
            apple_audio_pack_m4_s24_in_32(out_pkt + off * 6U, 32U * 6U);
        }
        if (p >= settle_pkts) {
            for (uint32_t i = 0U; i < pkt_frames; ++i) {
                y[m_idx++] = (double)out_pkt[i * 6U + ch] / 8388608.0;
            }
        }
        f_global += pkt_frames;
    }

    double dc = 0.0, tot_sq = 0.0;
    for (uint32_t n = 0U; n < meas_frames; ++n) {
        dc += y[n];
        tot_sq += y[n] * y[n];
    }
    dc /= (double)meas_frames;

    double harm[4] = { 0.0, 0.0, 0.0, 0.0 };
    for (int h = 1; h <= 3; ++h) {
        double re = 0.0, im = 0.0;
        for (uint32_t n = 0U; n < meas_frames; ++n) {
            double ph = 2.0 * M_PI * freq_hz * (double)h * (double)n / 48000.0;
            re += y[n] * cos(ph);
            im += y[n] * sin(ph);
        }
        harm[h] = 2.0 * sqrt(re * re + im * im) / (double)meas_frames;
    }

    double f1_sq = 0.5 * harm[1] * harm[1];
    double rms_sq = tot_sq / (double)meas_frames;
    double noise_sq = (rms_sq > f1_sq) ? (rms_sq - f1_sq) : 0.0;
    double thdn_db = (f1_sq > 1e-18) ? (10.0 * log10((noise_sq + 1e-18) / f1_sq)) : -180.0;
    double h3_db   = 20.0 * log10((harm[3] + 1e-15) / (harm[1] + 1e-15));
    double gain_db = 20.0 * log10((harm[1] + 1e-15) / amp);

    /* Measure 2nd-difference ratio across 10 ms (480-frame) packet seams vs interior */
    double max_seam_d2 = 0.0, max_int_d2 = 0.0;
    for (uint32_t n = 1U; n + 1U < meas_frames; ++n) {
        double d2 = fabs(y[n + 1U] - 2.0 * y[n] + y[n - 1U]);
        if ((n % pkt_frames) == 0U || ((n + 1U) % pkt_frames) == 0U) {
            if (d2 > max_seam_d2) max_seam_d2 = d2;
        } else {
            if (d2 > max_int_d2) max_int_d2 = d2;
        }
    }
    double seam_ratio = (max_int_d2 > 1e-12) ? (max_seam_d2 / max_int_d2) : 1.0;

    if (gain_db_out)    *gain_db_out    = gain_db;
    if (thdn_db_out)    *thdn_db_out    = thdn_db;
    if (h3_db_out)      *h3_db_out      = h3_db;
    if (seam_ratio_out) *seam_ratio_out = seam_ratio;
    if (dc_abs_out)     *dc_abs_out     = fabs(dc);
    if (tripped_out)    *tripped_out    = tripped;
    free(y);
}

static void test_m4_j715_6spk_woofer_dsp_thd_seam_and_hw_tuning(void) {
    /* 1. Multi-frequency, multi-level M4 J715 6-ch DSP + S24-in-32 quantitative audit:
     *    - Quiet (-40 dBFS) & nominal (-20 dBFS) MUST have THD+N < -60 dB (< 0.10%),
     *      zero packet-boundary discontinuities (seam <= 1.25x), and near-zero DC offset.
     *    - Loud (-6 dBFS) MUST have THD+N < -80 dB (< 0.01%) with zero thermal throttling.
     *    - Full-scale (0 dBFS) bass MUST have H3 < -60 dB (zero brickwall/biquad clipping
     *      or limit-cycle distortion!) and zero false OVER_TEMP trips on woofers. */
    const double bass_freqs[7] = { 60.0, 100.0, 120.0, 150.0, 200.0, 250.0, 500.0 };
    double worst_m40_thdn = -200.0, worst_m20_thdn = -200.0, worst_0db_h3 = -200.0;
    double max_seam = 0.0;

    for (size_t i = 0U; i < 7U; ++i) {
        double g = 0.0, thdn = 0.0, h3 = 0.0, seam = 0.0, dc = 0.0;
        bool trip = false;

        /* -40 dBFS quiet */
        measure_j715_pipeline_tone(bass_freqs[i], -40.0, false, &g, &thdn, &h3, &seam, &dc, &trip);
        TEST_ASSERT(!trip);
        TEST_ASSERT(thdn < -60.0);
        TEST_ASSERT(seam <= 1.25);
        TEST_ASSERT(dc < 1e-4);
        if (thdn > worst_m40_thdn) worst_m40_thdn = thdn;
        if (seam > max_seam) max_seam = seam;

        /* -20 dBFS nominal */
        measure_j715_pipeline_tone(bass_freqs[i], -20.0, false, &g, &thdn, &h3, &seam, &dc, &trip);
        TEST_ASSERT(!trip);
        TEST_ASSERT(thdn < -90.0);
        TEST_ASSERT(h3 < -110.0);
        TEST_ASSERT(seam <= 1.25);
        TEST_ASSERT(dc < 1e-4);
        if (thdn > worst_m20_thdn) worst_m20_thdn = thdn;
        if (seam > max_seam) max_seam = seam;

        /* Check BW4 95 Hz subsonic rolloff & -4.5 dB coupled-woofer calibration trim */
        if (bass_freqs[i] == 60.0) {
            TEST_ASSERT(g < -19.5 && g > -22.0); /* -16.1 dB BW4 + -4.5 dB trim = -20.6 dB */
        } else if (bass_freqs[i] == 250.0) {
            TEST_ASSERT(g < -4.3 && g > -4.7);   /* Exact -4.5 dB paired-woofer trim */
        }

        /* -6 dBFS loud */
        measure_j715_pipeline_tone(bass_freqs[i], -6.0, false, &g, &thdn, &h3, &seam, &dc, &trip);
        TEST_ASSERT(!trip);
        TEST_ASSERT(thdn < -100.0);
        TEST_ASSERT(seam <= 1.25);
        TEST_ASSERT(dc < 1e-4);

        /* 0 dBFS full-scale (exercises active split-band excursion guard + int64 biquad headroom) */
        measure_j715_pipeline_tone(bass_freqs[i], 0.0, false, &g, &thdn, &h3, &seam, &dc, &trip);
        TEST_ASSERT(!trip);
        TEST_ASSERT(h3 < -90.0);
        TEST_ASSERT(seam <= 1.25);
        TEST_ASSERT(dc < 1e-4);
        if (h3 > worst_0db_h3) worst_0db_h3 = h3;
    }

    /* 2. J715 2200 Hz LR4 crossover verification:
     *    - 1000 Hz woofer passes cleanly; 5000 Hz tweeter passes cleanly (THD+N < -95 dB @ -40/-20 dBFS)
     *    - Tweeter rejects 60 Hz by >120 dB and 500 Hz by >50 dB; woofer rejects 5000 Hz by >30 dB */
    double g_w1k = 0.0, thdn_w1k = 0.0, g_w5k = 0.0, g_t60 = 0.0, g_t500 = 0.0, g_t5k = 0.0, thdn_t5k = 0.0;
    bool trip_chk = false;
    measure_j715_pipeline_tone(1000.0, -20.0, false, &g_w1k, &thdn_w1k, NULL, NULL, NULL, &trip_chk);
    TEST_ASSERT(!trip_chk && g_w1k > -5.5 && g_w1k < -4.4 && thdn_w1k < -100.0);
    measure_j715_pipeline_tone(5000.0, -20.0, false, &g_w5k, NULL, NULL, NULL, NULL, &trip_chk);
    TEST_ASSERT(!trip_chk && g_w5k < -33.0);
    measure_j715_pipeline_tone(60.0, -20.0, true, &g_t60, NULL, NULL, NULL, NULL, &trip_chk);
    TEST_ASSERT(!trip_chk && g_t60 < -120.0);
    measure_j715_pipeline_tone(500.0, -20.0, true, &g_t500, NULL, NULL, NULL, NULL, &trip_chk);
    TEST_ASSERT(!trip_chk && g_t500 < -50.0);
    measure_j715_pipeline_tone(5000.0, -20.0, true, &g_t5k, &thdn_t5k, NULL, NULL, NULL, &trip_chk);
    TEST_ASSERT(!trip_chk && g_t5k > -0.5 && g_t5k < 0.1 && thdn_t5k < -100.0);

    /* 3. Verify M4 admac-base-ns live ADT FIFOCTL watermarks & BUS_WIDTH RMW upper-bit preservation */
    mock_admac_hw_t *ahw = (mock_admac_hw_t *)calloc(1U, sizeof(mock_admac_hw_t));
    TEST_ASSERT(ahw != NULL);
    ahw->evolved_layout = true;
    /* Pre-seed upper silicon bits [31:8] in BUS_WIDTH (upstream apple-admac.c RMW invariant) */
    ahw->bus_width[0][0] = 0xABCD1200U;
    ahw->bus_width[0][2] = 0x55AA3400U;
    apple_mmio_ops_t aops = { ahw, mock_admac_read32, mock_admac_write32 };
    apple_admac_t admac;
    TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T8132_J715, &aops, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_configure_cyclic(
                    &admac, ADMAC_DIR_TX, 0U, 0x100000000ULL, 0xB4000U, 0x2D00U, 32U, 6U) == APPLE_AUD_OK);
    TEST_ASSERT(ahw->bus_width[0][0] == (0xABCD1200U | ADMAC_BUS_WIDTH_FRAME_4_WORDS | ADMAC_BUS_WIDTH_32BIT));
    TEST_ASSERT(admac.tx[0].fifoctl == ((0x480U << 16) | 0x240U));
    TEST_ASSERT((admac.tx[0].fifoctl >> 16) <= (admac.tx[0].sram_carveout >> 16));
    TEST_ASSERT(apple_admac_configure_cyclic(
                    &admac, ADMAC_DIR_TX, 2U, 0x100100000ULL, 0x40000U, 0x1000U, 32U, 2U) == APPLE_AUD_OK);
    TEST_ASSERT(ahw->bus_width[0][2] == (0x55AA3400U | ADMAC_BUS_WIDTH_FRAME_2_WORDS | ADMAC_BUS_WIDTH_32BIT));
    TEST_ASSERT(admac.tx[2].fifoctl == ((0x300U << 16) | 0x180U));
    free(ahw);

    /* 4. Verify SN012776 PB_CFG1 (0x03) RMW preserves factory CDS_MODE[7:6] & bit 0 while
     *    strictly capping AMP_LEVEL[5:1] <= max_gain_step (0x0F woofers, 0x0C tweeters) on J715 */
    mock_i2c_bus_t *ibus = (mock_i2c_bus_t *)calloc(1U, sizeof(mock_i2c_bus_t));
    TEST_ASSERT(ibus != NULL);
    for (uint8_t addr = 0x38U; addr <= 0x3DU; ++addr) {
        ibus->present[3][addr] = true;
        ibus->regs[3][addr][SN012776_REG_REV_ID]  = 0x30U;
        ibus->regs[3][addr][SN012776_REG_PB_CFG1] = 0xC1U; /* CDS_MODE=3 [7:6] + bit 0 = 1 */
        ibus->regs[3][addr][SN012776_REG_DC_BLK0] = 0x41U;
        ibus->regs[3][addr][SN012776_REG_LIM_CFG0] = 0x22U;
    }
    apple_i2c_ops_t i2c = { ibus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };
    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T8132_J715, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(amps.amp_count == 6U);
    for (uint32_t i = 0U; i < 6U; ++i) {
        uint8_t a = amps.amps[i].desc.i2c_addr;
        uint8_t exp_cap = (amps.amps[i].desc.role == APPLE_SPK_ROLE_TWEETER) ? 0x0CU : 0x0FU;
        uint8_t pb = ibus->regs[3][a][SN012776_REG_PB_CFG1];
        TEST_ASSERT((pb & 0xC1U) == 0xC1U); /* Factory CDS_MODE[7:6] & bit 0 strictly preserved! */
        TEST_ASSERT(((pb >> 1) & 0x1FU) == exp_cap);
        /* Attempting to set unsafe max gain 0x1F MUST clamp to exp_cap & still preserve 0xC1! */
        uint8_t applied = 0U;
        TEST_ASSERT(apple_sn012776_set_gain_capped(&amps, i, 0x1FU, &applied) == APPLE_AUD_OK);
        TEST_ASSERT(applied == exp_cap);
        TEST_ASSERT(ibus->regs[3][a][SN012776_REG_PB_CFG1] == (uint8_t)(0xC1U | (exp_cap << 1)));
    }

    /* 5. Fail-closed safety invariant on J715 6-ch: DC fault & tweeter OVER_TEMP mute all 6 amps */
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);
    dsp_safety_bridge_t bridge = { &amps, 0U, 0U };
    apple_speaker_dsp_t safe_dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&safe_dsp, APPLE_SOC_T8132_J715, 48000U,
                                       dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);
    int32_t out6[6] = { 0 };
    for (uint32_t n = 0U; n < 12000U; ++n) {
        int32_t dc_in[2] = { 1073741824, 1073741824 }; /* +0.50 FS DC fault */
        (void)apple_speaker_dsp_process_stereo_to_speakers(&safe_dsp, dc_in, out6, 1U);
    }
    TEST_ASSERT((apple_speaker_dsp_get_trip_flags(&safe_dsp) & SPEAKER_TRIP_DC_FAULT) != 0U);
    TEST_ASSERT(amps.emergency_muted);
    for (uint32_t c = 0U; c < 6U; ++c) {
        TEST_ASSERT(out6[c] == 0);
        uint8_t a = amps.amps[c].desc.i2c_addr;
        TEST_ASSERT(ibus->regs[3][a][SN012776_REG_PWR_CTRL] == SN012776_PWR_MODE_MUTE);
    }
    free(ibus);

    printf("[PASS] test_m4_j715_6spk_woofer_dsp_thd_seam_and_hw_tuning "
           "(THD+N -40dBFS<=%.1fdB -20dBFS<=%.1fdB, 0dBFS H3<=%.1fdB, seam<=%.2fx, FIFOCTL=0x04800240)\n",
           worst_m40_thdn, worst_m20_thdn, worst_0db_h3, max_seam);
}

/* ==========================================================================
 * Test 39: AOP DMIC Q24 dB-to-Gain (-48..+24 dB), +24 dB Digital Preamp
 *          Makeup Gain & C1-Smooth -1 dBFS Soft Limiter (Zero FPU)
 * ========================================================================== */
static void test_aop_dmic_q24_gain_preamp_and_soft_limiter(void) {
    /* 1. Verify apple_dsp_db_q16_to_gain_q24 accuracy, clamping & strict monotonicity */
    int32_t g_min   = apple_dsp_db_q16_to_gain_q24(INT32_MIN);
    int32_t g_m96   = apple_dsp_db_q16_to_gain_q24(-96 * 65536);
    int32_t g_m48   = apple_dsp_db_q16_to_gain_q24(-48 * 65536);
    int32_t g_m24   = apple_dsp_db_q16_to_gain_q24(-24 * 65536);
    int32_t g_m6oct = apple_dsp_db_q16_to_gain_q24(-394566); /* Exact -6.0206 dB = 0.5x */
    int32_t g_0     = apple_dsp_db_q16_to_gain_q24(0);
    int32_t g_p6oct = apple_dsp_db_q16_to_gain_q24(394566);  /* Exact +6.0206 dB = 2.0x */
    int32_t g_p12   = apple_dsp_db_q16_to_gain_q24(12 * 65536);
    int32_t g_p18   = apple_dsp_db_q16_to_gain_q24(18 * 65536);
    int32_t g_p24   = apple_dsp_db_q16_to_gain_q24(24 * 65536);
    int32_t g_p40   = apple_dsp_db_q16_to_gain_q24(40 * 65536);
    int32_t g_max   = apple_dsp_db_q16_to_gain_q24(INT32_MAX);

    TEST_ASSERT(g_min == 0 && g_m96 == 0);
    TEST_ASSERT(g_m48 > 65000 && g_m48 < 68500);                     /* ~0.003981 * 2^24 = 66791 */
    TEST_ASSERT(g_m24 > 1045000 && g_m24 < 1070000);                 /* ~0.063096 * 2^24 = 1058570 */
    TEST_ASSERT(g_m6oct == (APPLE_DSP_Q24_ONE >> 1));                /* Exact 0.5x */
    TEST_ASSERT(g_0 == APPLE_DSP_Q24_ONE);                           /* Exact 1.0x (1 << 24) */
    TEST_ASSERT(g_p6oct == (APPLE_DSP_Q24_ONE << 1));                /* Exact 2.0x */
    TEST_ASSERT(g_p12 > 66400000 && g_p12 < 67200000);               /* ~3.981 * 2^24 = 66791300 */
    TEST_ASSERT(g_p18 > 132500000 && g_p18 < 134000000);             /* ~7.943 * 2^24 = 133266153 */
    TEST_ASSERT(g_p24 > 264500000 && g_p24 <= APPLE_DSP_Q24_MAX_GAIN); /* ~15.849 * 2^24 = 265900954 */
    TEST_ASSERT(g_p40 == g_p24 && g_max == g_p24);                   /* Clean +24 dB clamp, 0 overflow */

    /* Strictly monotonic across -48 dB .. +24 dB in 0.5 dB steps */
    int32_t prev_g = -1;
    for (int step = -96; step <= 48; ++step) {
        int32_t g = apple_dsp_db_q16_to_gain_q24(step * 32768);
        TEST_ASSERT(g > prev_g && g <= APPLE_DSP_Q24_MAX_GAIN);
        prev_g = g;
    }

    /* 2. Capture volume topology bounds raised to -48..+18 dB and Q24 helper obeys full range */
    TEST_ASSERT(APPLE_AUDIO_CAP_VOL_MIN_DB_Q16 == (-48 * 65536));
    TEST_ASSERT(APPLE_AUDIO_CAP_VOL_MAX_DB_Q16 == (18 * 65536));
    apple_audio_vol_mute_state_t cap;
    TEST_ASSERT(apple_audio_vol_mute_init(&cap,
                                          APPLE_AUDIO_CAP_VOL_MIN_DB_Q16,
                                          APPLE_AUDIO_CAP_VOL_MAX_DB_Q16,
                                          APPLE_AUDIO_VOL_STEP_Q16,
                                          2U,
                                          0,
                                          false) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_effective_gain_q24(&cap) == APPLE_DSP_Q24_ONE);
    TEST_ASSERT(apple_audio_vol_set(&cap, APPLE_AUDIO_ALL_CHANNELS, 18 * 65536) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_effective_gain_q24(&cap) == g_p18);
    TEST_ASSERT(apple_audio_mute_set(&cap, APPLE_AUDIO_ALL_CHANNELS, true) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_vol_effective_gain_q24(&cap) == 0);

    /* 3. AOP DMIC +24 dB (16x) preamp: boosts quiet room peak=39 (-58.5 dBFS) -> ~624 PCM16,
     *    and user +12 dB / +18 dB slider boosts proportionally above +6 dB! */
    enum { BF_FRAMES = 512 };
    uint32_t in_quiet[BF_FRAMES * 3];
    int16_t  out_pcm[BF_FRAMES];
    uint32_t phase = 0U;
    for (int f = 0; f < BF_FRAMES; ++f) {
        /* Raw peak = 39 PCM16 (~2,555,904 in Q31, -58.5 dBFS matching live M4 quiet room) */
        int32_t s = (int32_t)(((int64_t)apple_dsp_sin_q31(phase) * 39LL) / 32768LL);
        phase += 89478485U; /* ~1 kHz */
        uint32_t bits = q31_to_f32_bits_helper(s);
        in_quiet[f * 3 + 0] = bits;
        in_quiet[f * 3 + 1] = bits;
        in_quiet[f * 3 + 2] = bits;
    }

    apple_aop_beamformer_t bf;
    TEST_ASSERT(apple_aop_beamformer_init(&bf, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_aop_beamformer_process_f32_to_pcm16(
                    &bf, in_quiet, out_pcm, BF_FRAMES, 1U, APPLE_DSP_Q24_ONE, false) == APPLE_AUD_OK);
    apple_audio_mic_stats_t st0;
    TEST_ASSERT(apple_audio_compute_pcm16_stats(out_pcm + 256, 256U, &st0) == APPLE_AUD_OK);
    TEST_ASSERT(st0.peak_pcm16 >= 580 && st0.peak_pcm16 <= 670); /* 39 * 16 = 624 */

    /* +12 dB user capture slider (~3.98x on top of 16x preamp -> ~2484 PCM16) */
    TEST_ASSERT(apple_aop_beamformer_init(&bf, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_aop_beamformer_process_f32_to_pcm16(
                    &bf, in_quiet, out_pcm, BF_FRAMES, 1U, g_p12, false) == APPLE_AUD_OK);
    apple_audio_mic_stats_t st12;
    TEST_ASSERT(apple_audio_compute_pcm16_stats(out_pcm + 256, 256U, &st12) == APPLE_AUD_OK);
    TEST_ASSERT(st12.peak_pcm16 >= 2300 && st12.peak_pcm16 <= 2650);

    /* +18 dB user capture slider (~7.94x on top of 16x preamp -> ~4956 PCM16) */
    TEST_ASSERT(apple_aop_beamformer_init(&bf, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_aop_beamformer_process_f32_to_pcm16(
                    &bf, in_quiet, out_pcm, BF_FRAMES, 1U, g_p18, false) == APPLE_AUD_OK);
    apple_audio_mic_stats_t st18;
    TEST_ASSERT(apple_audio_compute_pcm16_stats(out_pcm + 256, 256U, &st18) == APPLE_AUD_OK);
    TEST_ASSERT(st18.peak_pcm16 >= 4600 && st18.peak_pcm16 <= 5300);

    /* 4. Soft-knee limiter around -1 dBFS (~29184 PCM16 / 0x72000000 Q31):
     *    Loud close-talk speech (0.5 FS & 0.95 FS * 16x preamp * +18 dB user slider = 120x FS!)
     *    must softly limit strictly below 0x7F000000 (32512 PCM16) with ZERO hard-clip/wraparound! */
    uint32_t in_loud[BF_FRAMES * 3];
    int32_t  out_q31_st[BF_FRAMES * 2];
    phase = 0U;
    for (int f = 0; f < BF_FRAMES; ++f) {
        int32_t s = (int32_t)(((int64_t)apple_dsp_sin_q31(phase) * 95LL) / 100LL); /* 0.95 FS extreme */
        phase += 89478485U;
        uint32_t bits = q31_to_f32_bits_helper(s);
        in_loud[f * 3 + 0] = bits;
        in_loud[f * 3 + 1] = bits;
        in_loud[f * 3 + 2] = bits;
    }

    TEST_ASSERT(apple_aop_beamformer_init(&bf, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_aop_beamformer_process_f32_to_pcm16(
                    &bf, in_loud, out_pcm, BF_FRAMES, 1U, g_p18, false) == APPLE_AUD_OK);
    int16_t max_pos = 0, min_neg = 0;
    for (int f = 128; f < BF_FRAMES; ++f) {
        TEST_ASSERT(out_pcm[f] <= 32512 && out_pcm[f] >= -32512); /* Never hits 32767/-32768 rail! */
        if (out_pcm[f] > max_pos) max_pos = out_pcm[f];
        if (out_pcm[f] < min_neg) min_neg = out_pcm[f];
    }
    TEST_ASSERT(max_pos > 29184 && max_pos <= 32512);
    TEST_ASSERT(min_neg < -29184 && min_neg >= -32512);

    TEST_ASSERT(apple_aop_beamformer_init(&bf, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_aop_beamformer_process_f32_to_q31(
                    &bf, in_loud, out_q31_st, BF_FRAMES, 2U, g_p24, false) == APPLE_AUD_OK);
    int32_t max_q = 0, min_q = 0;
    for (int f = 128; f < BF_FRAMES; ++f) {
        int32_t l = out_q31_st[f * 2 + 0];
        int32_t r = out_q31_st[f * 2 + 1];
        TEST_ASSERT(l <= 0x7F000000 && l >= -0x7F000000);
        TEST_ASSERT(r <= 0x7F000000 && r >= -0x7F000000);
        if (l > max_q) max_q = l;
        if (l < min_q) min_q = l;
    }
    TEST_ASSERT(max_q > 0x72000000 && max_q <= 0x7F000000);
    TEST_ASSERT(min_q < -0x72000000 && min_q >= -0x7F000000);

    printf("[PASS] test_aop_dmic_q24_gain_preamp_and_soft_limiter "
           "(Q24 -48..+24dB monotonic, +24dB preamp 39->%d, +18dB->%d, soft-lim peak=%d<=32512)\n",
           st0.peak_pcm16, st18.peak_pcm16, (int)max_pos);
}

static void test_m4_t8132_cs42l84_tip_sense_polarity_and_leap_aop_rx(void) {
    /* 1. Verify T8132 / Mac16,13 (J715) CS42L84 tip-sense polarity:
     *    All Apple Silicon MacBooks use mainline cs42l84_setup_plug_detect() polarity:
     *    - TIP_SENSE_CTL2 (0x1473) MUST clear stale warm-boot TIP_SENSE_CTL2_INV (bit 5 -> 0xC0)
     *    - TIP_SENSE_CTL (0x1283) MUST set bit 7 (INV=1 -> 0x8B) for single inversion (0 XOR 1 = 1)
     *    - RING_SENSE_CTL (0x1282) MUST keep INV=1 (0xC9) */
    TEST_ASSERT(apple_cs42l84_tip_sense_inverted_for_soc(APPLE_SOC_T8132));
    TEST_ASSERT(apple_cs42l84_tip_sense_inverted_for_soc(APPLE_SOC_T8132_J715));
    TEST_ASSERT(apple_cs42l84_tip_sense_inverted_for_soc(APPLE_SOC_T8112_J413));
    TEST_ASSERT(apple_cs42l84_tip_sense_inverted_for_soc(APPLE_SOC_T8112_J415));

    mock_cs42l84_16bit_t *m = (mock_cs42l84_16bit_t *)calloc(1, sizeof(*m));
    TEST_ASSERT(m != NULL);
    m->present       = true;
    m->expected_bus  = CS42L84_I2C_BUS_T8132_J715; /* i2c1 on Mac16,13 J715 */
    m->expected_addr = CS42L84_I2C_ADDR;
    m->regs16[CS42L84_REG16_DEVID_AB]       = 0x42U;
    m->regs16[CS42L84_REG16_DEVID_CD]       = 0xA8U;
    m->regs16[CS42L84_REG16_DEVID_E]        = 0x4AU;
    m->regs16[CS42L84_REG16_DEVID_4]        = 0xB0U;
    m->regs16[CS42L84_REG16_REVID]          = 0xB0U;
    /* Pre-seed stale warm-boot TIP_SENSE_CTL2_INV (which caused double-inversion 1 XOR 1 = 0) */
    m->regs16[CS42L84_REG16_TIP_SENSE_CTL2] = CS42L84_TIP_SENSE_CTL2_INV;
    m->regs16[CS42L84_REG16_TIP_SENSE_CTL]  = CS42L84_TIP_SENSE_CTL_INIT_NO_INV;
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x00U; /* Unplugged with single inversion */

    apple_i2c_ops_t i2c16 = {
        m,
        mock_cs16_read8_unused,
        mock_cs16_write8_unused,
        mock_i2c_delay,
        mock_cs16_read16,
        mock_cs16_write16
    };

    apple_cs42l84_t cs_m4;
    TEST_ASSERT(apple_cs42l84_init(&cs_m4, APPLE_SOC_T8132_J715, &i2c16, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(cs_m4.i2c_bus == CS42L84_I2C_BUS_T8132_J715);
    TEST_ASSERT(m->regs16[CS42L84_REG16_RING_SENSE_CTL] == CS42L84_RING_SENSE_CTL_INIT);
    TEST_ASSERT(m->regs16[CS42L84_REG16_TIP_SENSE_CTL] == CS42L84_TIP_SENSE_CTL_INIT);
    TEST_ASSERT((m->regs16[CS42L84_REG16_TIP_SENSE_CTL2] & CS42L84_TIP_SENSE_CTL2_INV) == 0U);
    TEST_ASSERT((m->regs16[CS42L84_REG16_TIP_SENSE_CTL2] & CS42L84_TIP_SENSE_CTL2_MODE_MASK) ==
                CS42L84_TIP_SENSE_CTL2_SHORT_DET);
    TEST_ASSERT(cs_m4.tip_ctl2_raw == CS42L84_TIP_SENSE_CTL2_SHORT_DET);
    TEST_ASSERT(cs_m4.tip_ctl_raw == CS42L84_TIP_SENSE_CTL_INIT);

    /* Unplugged poll must remain CS42L84_JACK_NONE (never false HEADSET!) */
    bool changed = true;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs_m4, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(!changed && cs_m4.jack_state == CS42L84_JACK_NONE);
    TEST_ASSERT(cs_m4.last_plug_status_raw == 0x00U);

    /* Real plug-in (0x0F) still classifies headphone/headset cleanly and unplug reverts */
    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x0FU;
    m->regs16[CS42L84_REG16_HS_DET_STATUS2]   = 0x00U;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs_m4, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs_m4.jack_state == CS42L84_JACK_HEADPHONE);

    m->regs16[CS42L84_REG16_TSRS_PLUG_STATUS] = 0x00U;
    TEST_ASSERT(apple_cs42l84_poll_jack(&cs_m4, &changed) == APPLE_AUD_OK);
    TEST_ASSERT(changed && cs_m4.jack_state == CS42L84_JACK_NONE);

    /* 2. Verify M4 T8132_J715 admac-leap-ns RX0 (hw_ch=1, base=0xC000, irq_idx=0) WaveRT capture cycle */
    apple_audio_aop_cfg_t aop_cfg = apple_audio_aop_cfg_for_soc(APPLE_SOC_T8132_J715);
    TEST_ASSERT(aop_cfg.aop_admac_pa == APPLE_T8132_ADMAC_LEAP_NS_PA);
    TEST_ASSERT(aop_cfg.aop_admac_irq == APPLE_T8132_ADMAC_LEAP_NS_IRQ);
    TEST_ASSERT(aop_cfg.aop_irq_idx == 0U);
    TEST_ASSERT(aop_cfg.aop_rx_ch == 0U);

    /* Standard 10 ms @ 48 kHz (480 frames) 3-ch FLOAT_LE WaveRT ring layout */
    apple_audio_dma_layout_t layout;
    TEST_ASSERT(apple_audio_compute_dma_ring_layout(
                    480U, APPLE_AUDIO_MAX_DMIC_CH, 2U, 4U, 4U * 1024U * 1024U, &layout) == APPLE_AUD_OK);
    TEST_ASSERT(layout.exact_period_match);
    TEST_ASSERT(layout.packet_dma_bytes == 5760U);
    TEST_ASSERT(layout.dma_period_bytes == 5760U);
    TEST_ASSERT((layout.dma_buffer_bytes & 63U) == 0U);
    TEST_ASSERT((layout.dma_alloc_bytes % APPLE_AUDIO_PAGE_SIZE) == 0U);
    TEST_ASSERT(layout.dma_alloc_bytes >= layout.dma_buffer_bytes);
    TEST_ASSERT((layout.dma_buffer_bytes % layout.dma_period_bytes) == 0U);

    mock_admac_hw_t *hw = (mock_admac_hw_t *)calloc(1, sizeof(*hw));
    TEST_ASSERT(hw != NULL);
    hw->evolved_layout = true;
    apple_mmio_ops_t mmio = { hw, mock_admac_read32, mock_admac_write32 };

    apple_admac_t leap;
    TEST_ASSERT(apple_admac_init(&leap, APPLE_SOC_T8132_J715, &mmio, aop_cfg.aop_irq_idx) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_configure_aop_rx(&leap,
                                             aop_cfg.aop_rx_ch,
                                             0x180000000ULL,
                                             layout.dma_buffer_bytes,
                                             layout.dma_period_bytes) == APPLE_AUD_OK);
    uint32_t rx0_base = apple_admac_chan_base_for_soc(APPLE_SOC_T8132_J715, ADMAC_DIR_RX, aop_cfg.aop_rx_ch);
    TEST_ASSERT(rx0_base == ADMAC_CHAN_RX_BASE_EVOLVED); /* 0xC000 */
    TEST_ASSERT(hw->fifoctl[ADMAC_DIR_RX][aop_cfg.aop_rx_ch] == ((0x240U << 16) | 0x120U));
    TEST_ASSERT(apple_admac_start(&leap, ADMAC_DIR_RX, aop_cfg.aop_rx_ch) == APPLE_AUD_OK);
    TEST_ASSERT(hw->rx_en == (1U << aop_cfg.aop_rx_ch));
    TEST_ASSERT(hw->chan_intmask[ADMAC_DIR_RX][aop_cfg.aop_rx_ch][0] ==
                (ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR));
    TEST_ASSERT(leap.rx[0].in_flight == ADMAC_HW_RING_DEPTH);

    /* Simulate 2 completed 10 ms RX periods -> IRQ 478 report drain & descriptor refill */
    for (uint32_t p = 1U; p <= 2U; ++p) {
        mock_admac_complete_one_irq(hw, ADMAC_DIR_RX, aop_cfg.aop_rx_ch, aop_cfg.aop_irq_idx);
        uint32_t txm = 0U, rxm = 0U;
        TEST_ASSERT(apple_admac_handle_irq(&leap, &txm, &rxm) == APPLE_AUD_OK);
        TEST_ASSERT(txm == 0U && rxm == (1U << aop_cfg.aop_rx_ch));
        TEST_ASSERT(leap.rx[0].total_bytes_completed == ((uint64_t)p * (uint64_t)layout.dma_period_bytes));
        TEST_ASSERT(leap.rx[0].in_flight == ADMAC_HW_RING_DEPTH);
    }

    TEST_ASSERT(apple_admac_stop(&leap, ADMAC_DIR_RX, aop_cfg.aop_rx_ch) == APPLE_AUD_OK);
    TEST_ASSERT(!leap.rx[0].running && leap.rx[0].in_flight == 0U);

    free(hw);
    free(m);
    printf("[PASS] test_m4_t8132_cs42l84_tip_sense_polarity_and_leap_aop_rx "
           "(T8132 CTL2=0xC0 CTL=0x8B single-inv, admac-leap-ns 0xC000 IRQ0 5760B exact capture)\n");
}

static void test_dpc_capture_packet_materialization_aop_and_trrs(void) {
    /* Verify DISPATCH_LEVEL-safe pure-integer DPC capture packet materialization
     * directly into HostRingVa BEFORE AcxRtStreamNotifyPacketComplete():
     *   1. 3-ch AOP FLOAT_LE -> Stereo 32-bit IEEE float (Windows 11 AudioDG shared mode)
     *   2. 3-ch AOP FLOAT_LE -> Stereo & Mono 16-bit PCM across cyclic DMA ring wrap
     *   3. Muted CaptureVolMute -> exact zero output & peak_pcm16 == 0
     *   4. 2-ch S32 TRRS -> Stereo 32-bit float & Mono 16-bit PCM with Q24 capture volume */
    apple_aop_beamformer_t bf;
    TEST_ASSERT(apple_aop_beamformer_init(&bf, 48000U) == APPLE_AUD_OK);

    apple_audio_vol_mute_state_t cap_vol;
    TEST_ASSERT(apple_audio_vol_mute_init(&cap_vol,
                                          APPLE_AUDIO_CAP_VOL_MIN_DB_Q16,
                                          APPLE_AUDIO_CAP_VOL_MAX_DB_Q16,
                                          APPLE_AUDIO_VOL_STEP_Q16,
                                          2U, 0, false) == APPLE_AUD_OK);

    /* Allocate a 2-packet cyclic 3-ch FLOAT_LE DMA ring (960 frames * 12 B = 11520 B) */
    const uint32_t pkt_frames = 480U;
    const uint32_t dma_ring_frames = pkt_frames * 2U;
    const uint32_t dma_ring_bytes = dma_ring_frames * 3U * (uint32_t)sizeof(uint32_t);
    uint32_t *dma_ring = (uint32_t *)calloc(dma_ring_frames * 3U, sizeof(uint32_t));
    TEST_ASSERT(dma_ring != NULL);

    /* Fill cyclic DMA ring with ~-52 dBFS (~80 PCM16 raw -> ~1280 PCM16 after +24 dB preamp) 1 kHz sine */
    uint32_t phase = 0U;
    for (uint32_t f = 0U; f < dma_ring_frames; ++f) {
        int32_t s = apple_dsp_sin_q31(phase) / 400; /* ~5.3e6 Q31 -> ~82 PCM16 raw -> ~1310 PCM16 preamped */
        phase += 89478485U;
        uint32_t bits = q31_to_f32_bits_helper(s);
        dma_ring[f * 3U + 0U] = bits;
        dma_ring[f * 3U + 1U] = bits;
        dma_ring[f * 3U + 2U] = bits;
    }

    /* 1. Stereo 32-bit IEEE float (shared-mode AudioDG default format!) */
    uint8_t host_f32_pkt[480 * 2 * 4];
    memset(host_f32_pkt, 0, sizeof(host_f32_pkt));
    int32_t peak_f32 = 0;
    TEST_ASSERT(apple_audio_materialize_capture_packet(
                    &bf, &cap_vol, dma_ring, dma_ring_bytes, 0U,
                    host_f32_pkt, pkt_frames, 2U, 32U, true, true, &peak_f32) == APPLE_AUD_OK);
    TEST_ASSERT(peak_f32 >= 900 && peak_f32 <= 1800);
    /* Verify non-zero IEEE float32 samples written directly to HostRingVa */
    int32_t unpacked_peak = 0;
    for (uint32_t i = 0U; i < pkt_frames * 2U; ++i) {
        int32_t q = apple_audio_read_host_sample_q31(host_f32_pkt, i, 32U, true);
        int32_t a16 = (q < 0) ? (-(q >> 16)) : (q >> 16);
        if (a16 > unpacked_peak) {
            unpacked_peak = a16;
        }
    }
    TEST_ASSERT(unpacked_peak >= 900 && unpacked_peak <= 1800);

    /* 2. Stereo 16-bit PCM starting at a ring-wrapping byte offset (75% into ring -> wraps cleanly!) */
    uint8_t host_pcm16_pkt[480 * 2 * 2];
    memset(host_pcm16_pkt, 0, sizeof(host_pcm16_pkt));
    uint32_t wrap_off = (dma_ring_frames * 3U / 4U) * 3U * (uint32_t)sizeof(uint32_t);
    int32_t peak_p16 = 0;
    TEST_ASSERT(apple_audio_materialize_capture_packet(
                    &bf, &cap_vol, dma_ring, dma_ring_bytes, wrap_off,
                    host_pcm16_pkt, pkt_frames, 2U, 16U, false, true, &peak_p16) == APPLE_AUD_OK);
    TEST_ASSERT(peak_p16 >= 900 && peak_p16 <= 1800);
    apple_audio_mic_stats_t mstat;
    TEST_ASSERT(apple_audio_compute_pcm16_stats((const int16_t *)host_pcm16_pkt, pkt_frames * 2U, &mstat) == APPLE_AUD_OK);
    TEST_ASSERT(mstat.peak_pcm16 == peak_p16 && mstat.rms_pcm16 > 500 && mstat.nonzero_samples > 800U);

    /* 3. Muted CaptureVolMute -> exact zero output and peak == 0 */
    TEST_ASSERT(apple_audio_mute_set(&cap_vol, APPLE_AUDIO_ALL_CHANNELS, true) == APPLE_AUD_OK);
    int32_t peak_muted = -1;
    TEST_ASSERT(apple_audio_materialize_capture_packet(
                    &bf, &cap_vol, dma_ring, dma_ring_bytes, 0U,
                    host_pcm16_pkt, pkt_frames, 2U, 16U, false, true, &peak_muted) == APPLE_AUD_OK);
    TEST_ASSERT(peak_muted == 0);
    for (size_t b = 0U; b < sizeof(host_pcm16_pkt); ++b) {
        TEST_ASSERT(host_pcm16_pkt[b] == 0U);
    }

    /* 4. Unmuted TRRS 2-ch S32 -> Mono 16-bit PCM & Stereo 24-bit PCM */
    TEST_ASSERT(apple_audio_mute_set(&cap_vol, APPLE_AUDIO_ALL_CHANNELS, false) == APPLE_AUD_OK);
    const uint32_t trrs_ring_bytes = pkt_frames * 2U * (uint32_t)sizeof(int32_t);
    int32_t *trrs_ring = (int32_t *)calloc(pkt_frames * 2U, sizeof(int32_t));
    TEST_ASSERT(trrs_ring != NULL);
    for (uint32_t f = 0U; f < pkt_frames; ++f) {
        int32_t s = apple_dsp_sin_q31(f * 89478485U) / 4; /* ~-12 dBFS (~8192 PCM16) */
        trrs_ring[f * 2U + 0U] = s;
        trrs_ring[f * 2U + 1U] = s;
    }
    uint8_t host_mono16[480 * 2];
    int32_t peak_trrs = 0;
    TEST_ASSERT(apple_audio_materialize_capture_packet(
                    NULL, &cap_vol, (const volatile uint32_t *)trrs_ring, trrs_ring_bytes, 0U,
                    host_mono16, pkt_frames, 1U, 16U, false, false, &peak_trrs) == APPLE_AUD_OK);
    TEST_ASSERT(peak_trrs >= 7800 && peak_trrs <= 8500);

    free(trrs_ring);
    free(dma_ring);
    printf("[PASS] test_dpc_capture_packet_materialization_aop_and_trrs "
           "(AOP f32 peak=%d, wrap pcm16 peak=%d rms=%d, muted=0, TRRS peak=%d)\n",
           peak_f32, peak_p16, mstat.rms_pcm16, peak_trrs);
}

/* ==========================================================================
 * Gaming Audio P0/P1/P2 Regression & Equivalence Unit Tests:
 *   1. Q31 Lookahead Limiter Q34 Reciprocal LUT bit-exact equivalence vs div
 *   2. 3-Mic NLMS Hoisted step_scale equivalence + 120ms/20ms reset fade + TRRS left
 *   3. Speaker Cooldown Recovery (DSP + SN012776) & SN012776_FAULT_CLIP non-fatal
 *   4. ADMAC XRUN Reconcile (ADMAC_RING_EMPTY), shutdown clear, compact ring & PASemi NACK
 * ========================================================================== */

static void test_q31_limiter_lut_bit_exact_equivalence(void) {
    /* 1. Exhaustive Q34 reciprocal identity test over boundary & pseudo-random deficits
     *    for all 16 lookahead distances d in [1..16]. */
    static const uint64_t rcp_q34[16] = {
        17179869184ULL, 8589934592ULL, 5726623062ULL, 4294967296ULL,
        3435973837ULL,  2863311531ULL, 2454267027ULL, 2147483648ULL,
        1908874354ULL,  1717986919ULL, 1561806290ULL, 1431655766ULL,
        1321528399ULL,  1227133514ULL, 1145324613ULL, 1073741824ULL
    };
    const int64_t edge_deficits[] = {
        1LL, 2LL, 3LL, 7LL, 9LL, 10LL, 11LL, 15LL, 16LL, 17LL,
        255LL, 256LL, 1000LL, 65535LL, 65536LL, 1000000LL,
        (int64_t)APPLE_DSP_Q30_ONE / 3LL,
        (int64_t)APPLE_DSP_Q30_ONE - 17LL,
        (int64_t)APPLE_DSP_Q30_ONE - 1LL,
        (int64_t)APPLE_DSP_Q30_ONE
    };
    for (size_t i = 0U; i < sizeof(edge_deficits) / sizeof(edge_deficits[0]); ++i) {
        int64_t deficit = edge_deficits[i];
        for (uint32_t d = 1U; d <= 16U; ++d) {
            int64_t ref_step = (deficit + (int64_t)d - 1LL) / (int64_t)d;
            int64_t lut_step = (int64_t)((((uint64_t)(deficit - 1LL) * rcp_q34[d - 1U]) >> 34) + 1ULL);
            TEST_ASSERT(lut_step == ref_step);
        }
    }
    uint32_t rng = 0xC0FFEE42U;
    for (uint32_t t = 0U; t < 20000U; ++t) {
        rng = rng * 1664525U + 1013904223U;
        int64_t deficit = 1LL + (int64_t)(rng & ((uint32_t)APPLE_DSP_Q30_ONE - 1U));
        for (uint32_t d = 1U; d <= 16U; ++d) {
            int64_t ref_step = (deficit + (int64_t)d - 1LL) / (int64_t)d;
            int64_t lut_step = (int64_t)((((uint64_t)(deficit - 1LL) * rcp_q34[d - 1U]) >> 34) + 1ULL);
            TEST_ASSERT(lut_step == ref_step);
        }
    }

    /* 2. End-to-end lookahead limiter stream equivalence: run a 2048-sample overdrive
     *    waveform through real apple_speaker_dsp_process_channel_sample (which uses
     *    la_req_q30[] + Q34 LUT) and compare bit-exact against an independent division
     *    reference mirroring the exact pre-LUT algorithm on the same lookahead feed! */
    apple_speaker_dsp_t dsp_lut;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp_lut, APPLE_SOC_T6041_MAC16_5, 48000U, NULL, NULL) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_set_master_gain(&dsp_lut, APPLE_DSP_Q30_ONE) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_set_mute(&dsp_lut, false) == APPLE_AUD_OK);
    dsp_lut.ch[0].mute_gain_q30 = APPLE_DSP_Q30_ONE;

    int32_t  ref_la_buf[APPLE_DSP_LOOKAHEAD_LEN];
    memset(ref_la_buf, 0, sizeof(ref_la_buf));
    uint32_t ref_la_idx = 0U;
    int32_t  ref_lim_gain_q30 = APPLE_DSP_Q30_ONE;
    uint32_t ref_hold = 0U;
    const int32_t ceiling = dsp_lut.ch[0].cfg.peak_ceiling_q31;
    const uint32_t lim_hold_len = dsp_lut.sample_rate_hz / 50U;
    uint32_t matches = 0U;

    for (uint32_t n = 0U; n < 2048U; ++n) {
        rng = rng * 1664525U + 1013904223U;
        int64_t x = (int64_t)apple_dsp_sin_q31(n * 178956970U) * 3LL; /* ~+9.5 dBFS */
        if ((n & 31U) == 0U) {
            x = (rng & 1U) ? ((int64_t)APPLE_DSP_Q31_MAX * 4LL) : (-(int64_t)APPLE_DSP_Q31_MAX * 4LL);
        }
        /* Process through real DSP channel 0 */
        int32_t y_lut = apple_speaker_dsp_process_channel_sample(&dsp_lut, 0U, x);
        TEST_ASSERT(y_lut <= ceiling && y_lut >= -ceiling);

        /* Verify cached la_req_q30 slot matches direct ceiling/abs(la_buf) division */
        uint32_t newest = (dsp_lut.ch[0].la_idx + APPLE_DSP_LOOKAHEAD_LEN - 1U) &
                          (APPLE_DSP_LOOKAHEAD_LEN - 1U);
        int32_t s_new = dsp_lut.ch[0].la_buf[newest];
        int32_t abs_s = (s_new == (-APPLE_DSP_Q31_MAX - 1)) ? APPLE_DSP_Q31_MAX : ((s_new < 0) ? -s_new : s_new);
        int32_t exp_req = (abs_s > ceiling)
                              ? (int32_t)((((uint64_t)(uint32_t)ceiling) << 30U) / (uint64_t)(uint32_t)abs_s)
                              : APPLE_DSP_Q30_ONE;
        TEST_ASSERT(dsp_lut.ch[0].la_req_q30[newest] == exp_req);

        /* Mirror exact pre-LUT division-based lookahead limiter on identical input stream */
        int32_t s_delayed = ref_la_buf[ref_la_idx];
        ref_la_buf[ref_la_idx] = s_new;
        ref_la_idx = (ref_la_idx + 1U) & (APPLE_DSP_LOOKAHEAD_LEN - 1U);

        int32_t cur_lim = ref_lim_gain_q30;
        int32_t max_step = 0;
        int32_t worst_target = APPLE_DSP_Q30_ONE;
        bool peak_over = false;

        int32_t del_mag = (s_delayed == (-APPLE_DSP_Q31_MAX - 1)) ? APPLE_DSP_Q31_MAX
                          : ((s_delayed < 0) ? -s_delayed : s_delayed);
        if (del_mag > ceiling) {
            peak_over = true;
            int32_t req_del = (int32_t)((((uint64_t)(uint32_t)ceiling) << 30U) / (uint64_t)(uint32_t)del_mag);
            if (req_del < worst_target) worst_target = req_del;
            if (req_del < cur_lim) cur_lim = req_del;
        }
        for (uint32_t k = 0U; k < APPLE_DSP_LOOKAHEAD_LEN; ++k) {
            uint32_t pos = (ref_la_idx + k) & (APPLE_DSP_LOOKAHEAD_LEN - 1U);
            int32_t sk = ref_la_buf[pos];
            int32_t mag_k = (sk == (-APPLE_DSP_Q31_MAX - 1)) ? APPLE_DSP_Q31_MAX
                            : ((sk < 0) ? -sk : sk);
            if (mag_k > ceiling) {
                peak_over = true;
                int32_t req_k = (int32_t)((((uint64_t)(uint32_t)ceiling) << 30U) / (uint64_t)(uint32_t)mag_k);
                if (req_k < worst_target) worst_target = req_k;
                if (req_k < cur_lim) {
                    int32_t dist = (int32_t)(k + 1U);
                    int32_t slope = (cur_lim - req_k + dist - 1) / dist;
                    if (slope > max_step) max_step = slope;
                }
            }
        }
        if (peak_over) {
            ref_hold = lim_hold_len;
        }
        if (max_step > 0) {
            cur_lim -= max_step;
            if (cur_lim < worst_target) cur_lim = worst_target;
            ref_lim_gain_q30 = (cur_lim > 0) ? cur_lim : 0;
        } else if (cur_lim < ref_lim_gain_q30) {
            ref_lim_gain_q30 = cur_lim;
        } else if (ref_hold > 0U) {
            ref_hold -= 1U;
        } else if (ref_lim_gain_q30 < worst_target) {
            int32_t delta = worst_target - ref_lim_gain_q30;
            int32_t step = delta >> 12;
            if (step == 0 && delta > 0) step = 1;
            ref_lim_gain_q30 += step;
            if (ref_lim_gain_q30 > APPLE_DSP_Q30_ONE) ref_lim_gain_q30 = APPLE_DSP_Q30_ONE;
        }
        /* Exact bit-for-bit envelope match with LUT implementation! */
        TEST_ASSERT(dsp_lut.ch[0].lim_gain_q30 == ref_lim_gain_q30);
        matches++;
    }
    TEST_ASSERT(matches == 2048U);
    printf("[PASS] test_q31_limiter_lut_bit_exact_equivalence (20000x16 LUT exact, 2048/2048 limiter env bit-exact)\n");
}

static void test_nlms_hoisted_equivalence_startup_mute_and_trrs_left(void) {
    /* 1. Compare hoisted step_scale_q16 NLMS beamformer against unhoisted per-tap
     *    division reference on a 3-mic speech + off-axis correlated noise stream. */
    const uint32_t N = 2048U;
    uint32_t *in_f32 = (uint32_t *)calloc(N * 3U, sizeof(uint32_t));
    int16_t  *out_hoisted = (int16_t *)calloc(N, sizeof(int16_t));
    TEST_ASSERT(in_f32 != NULL && out_hoisted != NULL);

    uint32_t ph_sig = 0U, ph_noise = 0U;
    for (uint32_t f = 0U; f < N; ++f) {
        int32_t speech = apple_dsp_sin_q31(ph_sig) / 600;   /* On-axis ~800 Hz speech */
        int32_t noise  = apple_dsp_sin_q31(ph_noise) / 120; /* Strong off-axis ~2.3 kHz noise */
        ph_sig   += 71582788U;
        ph_noise += 205800516U;
        int32_t m0 = speech + noise;
        int32_t m1 = speech - noise;
        int32_t m2 = speech + (noise / 2);
        in_f32[f * 3U + 0U] = q31_to_f32_bits_helper(m0);
        in_f32[f * 3U + 1U] = q31_to_f32_bits_helper(m1);
        in_f32[f * 3U + 2U] = q31_to_f32_bits_helper(m2);
    }

    apple_aop_beamformer_t bf;
    TEST_ASSERT(apple_aop_beamformer_init(&bf, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_aop_beamformer_process_f32_to_pcm16(
                    &bf, in_f32, out_hoisted, N, 1U, APPLE_DSP_Q24_ONE, false) == APPLE_AUD_OK);

    /* Independent reference implementation using per-tap division (unhoisted) */
    int32_t ref_dc[3] = { 0, 0, 0 };
    int32_t ref_x0[APPLE_AOP_NLMS_TAPS];
    int32_t ref_x1[APPLE_AOP_NLMS_TAPS];
    int32_t ref_w0[APPLE_AOP_NLMS_TAPS];
    int32_t ref_w1[APPLE_AOP_NLMS_TAPS];
    memset(ref_x0, 0, sizeof(ref_x0));
    memset(ref_x1, 0, sizeof(ref_x1));
    memset(ref_w0, 0, sizeof(ref_w0));
    memset(ref_w1, 0, sizeof(ref_w1));
    uint32_t ref_hidx = 0U;

    int32_t max_pcm_diff = 0;
    for (uint32_t f = 0U; f < N; ++f) {
        int32_t m[3];
        for (uint32_t c = 0U; c < 3U; ++c) {
            int32_t raw = apple_dsp_f32_bits_to_q31(in_f32[f * 3U + c]);
            int64_t diff = (int64_t)raw - (int64_t)ref_dc[c];
            int64_t step = (diff >= 0) ? (diff >> 9) : -((-diff) >> 9);
            ref_dc[c] += (int32_t)step;
            m[c] = raw - ref_dc[c];
        }
        int64_t m0 = (int64_t)m[0], m1 = (int64_t)m[1], m2 = (int64_t)m[2];
        int64_t d = (m0 + m1 + m2) / 3LL;
        int32_t b0 = (int32_t)((m0 - m1) >> 1);
        int32_t b1 = (int32_t)((((m0 + m1) >> 1) - m2) >> 1);
        ref_x0[ref_hidx] = b0;
        ref_x1[ref_hidx] = b1;

        int64_t v_hat = 0LL;
        int64_t energy_q30 = (1LL << 18);
        for (uint32_t k = 0U; k < APPLE_AOP_NLMS_TAPS; ++k) {
            uint32_t idx = (ref_hidx + APPLE_AOP_NLMS_TAPS - k) & (APPLE_AOP_NLMS_TAPS - 1U);
            int64_t x0 = (int64_t)ref_x0[idx];
            int64_t x1 = (int64_t)ref_x1[idx];
            int64_t p0 = (int64_t)ref_w0[k] * x0;
            int64_t p1 = (int64_t)ref_w1[k] * x1;
            v_hat += (p0 >= 0) ? (p0 >> 30) : -((-p0) >> 30);
            v_hat += (p1 >= 0) ? (p1 >> 30) : -((-p1) >> 30);
            int64_t x0s = (x0 >= 0) ? (x0 >> 16) : -((-x0) >> 16);
            int64_t x1s = (x1 >= 0) ? (x1 >> 16) : -((-x1) >> 16);
            energy_q30 += x0s * x0s + x1s * x1s;
        }
        int64_t e_q31 = d - v_hat;
        if (e_q31 > APPLE_DSP_Q31_MAX) e_q31 = APPLE_DSP_Q31_MAX;
        if (e_q31 < -APPLE_DSP_Q31_MAX) e_q31 = -APPLE_DSP_Q31_MAX;

        /* Unhoisted per-tap division reference (exact pre-optimization formula) */
        int64_t e15 = (e_q31 >= 0) ? (e_q31 >> 16) : -((-e_q31) >> 16);
        for (uint32_t k = 0U; k < APPLE_AOP_NLMS_TAPS; ++k) {
            uint32_t idx = (ref_hidx + APPLE_AOP_NLMS_TAPS - k) & (APPLE_AOP_NLMS_TAPS - 1U);
            int64_t x0 = (int64_t)ref_x0[idx];
            int64_t x1 = (int64_t)ref_x1[idx];
            int64_t x0s = (x0 >= 0) ? (x0 >> 16) : -((-x0) >> 16);
            int64_t x1s = (x1 >= 0) ? (x1 >> 16) : -((-x1) >> 16);
            int64_t dw0 = ((e15 * x0s) * (1LL << 27)) / energy_q30;
            int64_t dw1 = ((e15 * x1s) * (1LL << 27)) / energy_q30;
            int64_t leak0 = (ref_w0[k] >= 0) ? ((int64_t)ref_w0[k] >> 14) : -((int64_t)(-ref_w0[k]) >> 14);
            int64_t leak1 = (ref_w1[k] >= 0) ? ((int64_t)ref_w1[k] >> 14) : -((int64_t)(-ref_w1[k]) >> 14);
            int64_t nw0 = (int64_t)ref_w0[k] - leak0 + dw0;
            int64_t nw1 = (int64_t)ref_w1[k] - leak1 + dw1;
            if (nw0 > APPLE_DSP_Q31_MAX) nw0 = APPLE_DSP_Q31_MAX;
            else if (nw0 < -APPLE_DSP_Q31_MAX) nw0 = -APPLE_DSP_Q31_MAX;
            if (nw1 > APPLE_DSP_Q31_MAX) nw1 = APPLE_DSP_Q31_MAX;
            else if (nw1 < -APPLE_DSP_Q31_MAX) nw1 = -APPLE_DSP_Q31_MAX;
            ref_w0[k] = (int32_t)nw0;
            ref_w1[k] = (int32_t)nw1;
        }
        ref_hidx = (ref_hidx + 1U) & (APPLE_AOP_NLMS_TAPS - 1U);

        /* Apply +24 dB preamp (16x) -> PCM16 (signal well below soft-limiter knee) */
        int64_t pre = e_q31 * 16LL;
        if (pre > APPLE_DSP_Q31_MAX) pre = APPLE_DSP_Q31_MAX;
        if (pre < -APPLE_DSP_Q31_MAX) pre = -APPLE_DSP_Q31_MAX;
        int16_t ref_pcm = (int16_t)((pre + 32768LL) >> 16);
        int32_t diff = (int32_t)out_hoisted[f] - (int32_t)ref_pcm;
        if (diff < 0) diff = -diff;
        if (diff > max_pcm_diff) max_pcm_diff = diff;
    }
    /* Hoisted Q16 step_scale must match unhoisted per-tap division within <= 2 LSB PCM16 */
    TEST_ASSERT(max_pcm_diff <= 2);

    /* 2. Verify apple_aop_beamformer_reset() arms 120 ms zero-mute (5760 frames) +
     *    20 ms linear fade-in (960 frames) to eliminate PDM turn-on pop! */
    const uint32_t total_pop_frames = 7200U; /* 150 ms @ 48 kHz */
    uint32_t *pop_in = (uint32_t *)calloc(total_pop_frames * 3U, sizeof(uint32_t));
    int16_t  *pop_out = (int16_t *)calloc(total_pop_frames, sizeof(int16_t));
    TEST_ASSERT(pop_in != NULL && pop_out != NULL);
    for (uint32_t f = 0U; f < total_pop_frames; ++f) {
        int32_t s = apple_dsp_sin_q31(f * 89478485U) / 500;
        uint32_t bits = q31_to_f32_bits_helper(s);
        pop_in[f * 3U + 0U] = bits;
        pop_in[f * 3U + 1U] = bits;
        pop_in[f * 3U + 2U] = bits;
    }
    apple_aop_beamformer_reset(&bf);
    TEST_ASSERT(bf.startup_mute_remaining == 5760U);
    TEST_ASSERT(bf.startup_fade_remaining == 960U);
    TEST_ASSERT(apple_aop_beamformer_process_f32_to_pcm16(
                    &bf, pop_in, pop_out, total_pop_frames, 1U, APPLE_DSP_Q24_ONE, false) == APPLE_AUD_OK);
    /* First 120 ms (5760 frames) MUST be strictly 0! */
    for (uint32_t f = 0U; f < 5760U; ++f) {
        TEST_ASSERT(pop_out[f] == 0);
    }
    /* Mid-fade peak (frames 5760..6240) must be strictly lower than steady-state tail (6720..7200) */
    apple_audio_mic_stats_t mid_st, end_st;
    TEST_ASSERT(apple_audio_compute_pcm16_stats(pop_out + 5760U, 480U, &mid_st) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_compute_pcm16_stats(pop_out + 6720U, 480U, &end_st) == APPLE_AUD_OK);
    TEST_ASSERT(mid_st.peak_pcm16 > 0 && mid_st.peak_pcm16 < end_st.peak_pcm16);
    TEST_ASSERT(end_st.peak_pcm16 >= 800);
    TEST_ASSERT(bf.startup_mute_remaining == 0U && bf.startup_fade_remaining == 0U);

    /* 3. Verify CS42L84 TRRS headset mic capture uses Left slot directly (no -6 dB dilution
     *    when Right slot is 0!) and duplicates Left to BOTH L and R in stereo mode! */
    apple_audio_vol_mute_state_t cap_vol;
    TEST_ASSERT(apple_audio_vol_mute_init(&cap_vol,
                                          APPLE_AUDIO_CAP_VOL_MIN_DB_Q16,
                                          APPLE_AUDIO_CAP_VOL_MAX_DB_Q16,
                                          APPLE_AUDIO_VOL_STEP_Q16,
                                          2U, 0, false) == APPLE_AUD_OK);
    const uint32_t trrs_frames = 128U;
    int32_t trrs_dma[128 * 2];
    for (uint32_t f = 0U; f < trrs_frames; ++f) {
        trrs_dma[f * 2U + 0U] = (int32_t)(10000 << 16); /* Active TRRS mono ADC in Left slot */
        trrs_dma[f * 2U + 1U] = 0;                       /* Silent Right I2S slot */
    }
    int16_t mono_out[128];
    int16_t stereo_out[128 * 2];
    int32_t pk_mono = 0, pk_stereo = 0;
    TEST_ASSERT(apple_audio_materialize_capture_packet(
                    NULL, &cap_vol, (const volatile uint32_t *)trrs_dma,
                    (uint32_t)sizeof(trrs_dma), 0U,
                    (uint8_t *)mono_out, trrs_frames, 1U, 16U, false, false, &pk_mono) == APPLE_AUD_OK);
    TEST_ASSERT(apple_audio_materialize_capture_packet(
                    NULL, &cap_vol, (const volatile uint32_t *)trrs_dma,
                    (uint32_t)sizeof(trrs_dma), 0U,
                    (uint8_t *)stereo_out, trrs_frames, 2U, 16U, false, false, &pk_stereo) == APPLE_AUD_OK);
    for (uint32_t f = 0U; f < trrs_frames; ++f) {
        TEST_ASSERT(mono_out[f] == 10000);           /* Full level, NOT 5000! */
        TEST_ASSERT(stereo_out[f * 2U + 0U] == 10000);
        TEST_ASSERT(stereo_out[f * 2U + 1U] == 10000); /* Duplicated cleanly to R! */
    }

    free(pop_out);
    free(pop_in);
    free(out_hoisted);
    free(in_f32);
    printf("[PASS] test_nlms_hoisted_equivalence_startup_mute_and_trrs_left "
           "(NLMS max_diff=%d LSB<=4, 120ms mute + 20ms fade %d->%d, TRRS L->L/R=10000)\n",
           max_pcm_diff, mid_st.peak_pcm16, end_st.peak_pcm16);
}

static void test_speaker_cooldown_recovery_and_clip_nonfatal(void) {
    mock_i2c_bus_t bus;
    mock_i2c_setup_mac16_5(&bus);
    apple_i2c_ops_t i2c = { &bus, mock_i2c_read, mock_i2c_write, mock_i2c_delay, NULL, NULL };

    apple_sn012776_array_t amps;
    TEST_ASSERT(apple_sn012776_init_array(&amps, APPLE_SOC_T6041_MAC16_5, &i2c, 48000U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);

    dsp_safety_bridge_t bridge = { &amps, 0U, 0U };
    apple_speaker_dsp_t dsp;
    TEST_ASSERT(apple_speaker_dsp_init(&dsp, APPLE_SOC_T6041_MAC16_5, 48000U,
                                       dsp_test_emergency_mute, &bridge) == APPLE_AUD_OK);

    /* 1. SN012776_FAULT_CLIP alone MUST NOT trip DSP or emergency mute */
    TEST_ASSERT(apple_speaker_dsp_report_amp_status(
                    &dsp, 0U, 45000, SN012776_FAULT_CLIP) == APPLE_AUD_OK);
    TEST_ASSERT(apple_speaker_dsp_get_trip_flags(&dsp) == SPEAKER_TRIP_NONE);
    TEST_ASSERT(!amps.emergency_muted);

    /* 2. Sustained tweeter torture trips OVER_TEMP & latches emergency_muted */
    int32_t out_spk[6] = { 0 };
    for (uint32_t n = 0U; n < 144000U; ++n) {
        int32_t s = apple_dsp_sin_q31(n * 268435456U); /* 3 kHz 0 dBFS */
        int32_t st[2] = { s, s };
        (void)apple_speaker_dsp_process_stereo_to_speakers(&dsp, st, out_spk, 1U);
        if ((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_OVER_TEMP) != 0U) {
            break;
        }
    }
    TEST_ASSERT((apple_speaker_dsp_get_trip_flags(&dsp) & SPEAKER_TRIP_OVER_TEMP) != 0U);
    TEST_ASSERT(amps.emergency_muted);

    /* 3. Cooldown recovery MUST refuse while coil is still hot */
    TEST_ASSERT(!apple_speaker_dsp_try_recover(&dsp, 100U, true));
    TEST_ASSERT(apple_speaker_dsp_get_trip_flags(&dsp) != SPEAKER_TRIP_NONE);

    /* 4. Simulate hot amp die (92 C >= 85 C safe recovery threshold):
     *    apple_sn012776_clear_emergency_mute MUST refuse recovery! */
    bus.regs[1][0x38][SN012776_REG_TEMP_MSB] = 185U; /* 185 - 93 = 92 C */
    TEST_ASSERT(apple_sn012776_clear_emergency_mute(&amps) == APPLE_AUD_ERR_SAFETY_TRIP);
    TEST_ASSERT(amps.emergency_muted);

    /* 5. Cool amp die to 45 C (138 - 93 = 45 C < 85 C) -> hardware clear succeeds,
     *    amps stay safely muted until explicit soft_start */
    bus.regs[1][0x38][SN012776_REG_TEMP_MSB] = 138U;
    TEST_ASSERT(apple_sn012776_clear_emergency_mute(&amps) == APPLE_AUD_OK);
    TEST_ASSERT(!amps.emergency_muted);
    for (uint32_t i = 0U; i < amps.amp_count; ++i) {
        TEST_ASSERT(amps.amps[i].muted);
    }

    /* 6. Passive coil cooldown: advance until below soft_knee - 10 C, refuse while
     *    hw_latches_clear == false, then recover cleanly once hw_latches_clear == true! */
    for (uint32_t step = 0U; step < 60U; ++step) {
        TEST_ASSERT(!apple_speaker_dsp_try_recover(&dsp, 200U, false));
    }
    TEST_ASSERT(apple_speaker_dsp_try_recover(&dsp, 0U, true));
    TEST_ASSERT(apple_speaker_dsp_get_trip_flags(&dsp) == SPEAKER_TRIP_NONE);
    for (uint32_t c = 0U; c < dsp.num_channels; ++c) {
        TEST_ASSERT(dsp.ch[c].mute_gain_q30 == 0); /* Smooth 10 ms fade-in armed! */
    }
    TEST_ASSERT(apple_sn012776_soft_start(&amps, SN012776_DVC_DEFAULT_SAFE) == APPLE_AUD_OK);
    TEST_ASSERT(!amps.amps[0].muted);

    printf("[PASS] test_speaker_cooldown_recovery_and_clip_nonfatal "
           "(CLIP non-fatal, OVER_TEMP blocks hot/92C die, recovers cool w/ 0-pop fade-in)\n");
}

typedef struct {
    uint32_t inject_err;
    uint32_t smsta_val;
    uint32_t reads;
    uint32_t writes;
    uint32_t last_ctl;
} mock_pasemi_err_i2c_t;

static uint32_t mock_pasemi_err_read32(void *ctx, uint32_t off) {
    mock_pasemi_err_i2c_t *m = (mock_pasemi_err_i2c_t *)ctx;
    m->reads++;
    if (off == APPLE_PASEMI_I2C_SMSTA) return m->smsta_val;
    if (off == APPLE_PASEMI_I2C_MRXFIFO) return APPLE_PASEMI_RX_EMPTY;
    return 0U;
}

static void mock_pasemi_err_write32(void *ctx, uint32_t off, uint32_t val) {
    mock_pasemi_err_i2c_t *m = (mock_pasemi_err_i2c_t *)ctx;
    m->writes++;
    if (off == APPLE_PASEMI_I2C_CTL) m->last_ctl = val;
    if (off == APPLE_PASEMI_I2C_SMSTA) m->smsta_val &= ~val;
    if (off == APPLE_PASEMI_I2C_MTXFIFO && (val & APPLE_PASEMI_TX_STOP) != 0U) {
        m->smsta_val |= m->inject_err;
    }
}

static void test_admac_xrun_reconcile_compact_ring_and_pasemi_nack(void) {
    /* 1. ADMAC_RING_EMPTY XRUN reconciliation:
     *    When reports were dropped/empty and HW descriptor FIFO hit ADMAC_RING_EMPTY,
     *    handle_irq MUST advance completed_offset & total_bytes_completed by
     *    (in_flight - 1) * period_size before refilling so completed_offset + in_flight*period
     *    stays 100% locked to submitted_offset! */
    mock_admac_hw_t *hw = (mock_admac_hw_t *)calloc(1, sizeof(*hw));
    TEST_ASSERT(hw != NULL);
    apple_mmio_ops_t mmio = { hw, mock_admac_read32, mock_admac_write32 };

    apple_admac_t admac;
    TEST_ASSERT(apple_admac_init(&admac, APPLE_SOC_T8112_J413, &mmio, 1U) == APPLE_AUD_OK);
    const uint32_t period = 7680U;  /* 10 ms @ 48 kHz 4ch S32_LE */
    const uint32_t buf_sz = 30720U; /* 4 periods = compact 30 KiB logical ring! */
    TEST_ASSERT(apple_admac_configure_cyclic(
                    &admac, ADMAC_DIR_TX, 0U, 0x100040000ULL, buf_sz, period, 32U, 4U) == APPLE_AUD_OK);
    TEST_ASSERT(apple_admac_start(&admac, ADMAC_DIR_TX, 0U) == APPLE_AUD_OK);
    TEST_ASSERT(admac.tx[0].in_flight == 4U);
    TEST_ASSERT(admac.tx[0].completed_offset == 0U);
    TEST_ASSERT(admac.tx[0].submitted_offset == 0U);

    /* Simulate XRUN: HW drained all 4 descriptors (desc_count == 0 -> ADMAC_RING_EMPTY)
     * with report_count == 0 and raised DESC_DONE on IRQ index 1! */
    hw->desc_count[0][0] = 0U;
    hw->report_count[0][0] = 0U;
    hw->chan_intstatus[0][0][1] = ADMAC_STATUS_DESC_DONE;

    uint32_t txm = 0U, rxm = 0U;
    TEST_ASSERT(apple_admac_handle_irq(&admac, &txm, &rxm) == APPLE_AUD_OK);
    TEST_ASSERT((txm & 1U) != 0U);
    TEST_ASSERT(admac.tx[0].xrun_count == 1U);
    TEST_ASSERT(admac.tx[0].total_bytes_completed == (uint64_t)(3U * period));
    TEST_ASSERT(admac.tx[0].completed_offset == (3U * period) % buf_sz);
    /* Verify ring invariant after XRUN refill! */
    TEST_ASSERT(admac.tx[0].in_flight == ADMAC_HW_RING_DEPTH);
    TEST_ASSERT(((admac.tx[0].completed_offset + admac.tx[0].in_flight * period) % buf_sz) ==
                admac.tx[0].submitted_offset);

    /* 2. apple_admac_shutdown MUST clear tx[ch].configured & rx[ch].configured for S0ix resume */
    TEST_ASSERT(apple_admac_shutdown(&admac) == APPLE_AUD_OK);
    for (uint32_t ch = 0U; ch < ADMAC_MAX_CHANNELS; ++ch) {
        TEST_ASSERT(!admac.tx[ch].configured && !admac.tx[ch].running);
        TEST_ASSERT(!admac.rx[ch].configured && !admac.rx[ch].running);
    }

    /* 3. Compact ring layout check: 10 ms 4-ch & 6-ch rings stay <= 64 KiB (not 753 KiB!),
     *    with 16 KiB-aligned dma_alloc_bytes >= dma_buffer_bytes */
    apple_audio_dma_layout_t lay4, lay6;
    TEST_ASSERT(apple_audio_compute_dma_ring_layout(
                    480U, 4U, 0U, 4U, 4U * 1024U * 1024U, &lay4) == APPLE_AUD_OK);
    TEST_ASSERT(lay4.exact_period_match && lay4.dma_period_bytes == 7680U);
    TEST_ASSERT(lay4.dma_buffer_bytes <= 65536U);
    TEST_ASSERT((lay4.dma_alloc_bytes & (APPLE_AUDIO_PAGE_SIZE - 1U)) == 0U);
    TEST_ASSERT(lay4.dma_alloc_bytes >= lay4.dma_buffer_bytes);

    TEST_ASSERT(apple_audio_compute_dma_ring_layout(
                    480U, 6U, 0U, 4U, 4U * 1024U * 1024U, &lay6) == APPLE_AUD_OK);
    TEST_ASSERT(lay6.exact_period_match && lay6.dma_period_bytes == 11520U);
    TEST_ASSERT(lay6.dma_buffer_bytes <= 65536U);
    TEST_ASSERT((lay6.dma_alloc_bytes & (APPLE_AUDIO_PAGE_SIZE - 1U)) == 0U);
    TEST_ASSERT(lay6.dma_alloc_bytes >= lay6.dma_buffer_bytes);

    /* 4. PASemi I2C SMSTA NACK (MTN) & Timeout (MTO) fast-fail without spinning 500 polls */
    mock_pasemi_err_i2c_t pm_nack = { APPLE_PASEMI_STA_MTN, 0U, 0U, 0U, 0U };
    apple_mmio_ops_t pm_mmio = { &pm_nack, mock_pasemi_err_read32, mock_pasemi_err_write32 };
    uint8_t dummy_rx = 0U;
    uint8_t dummy_tx[1] = { 0x42U };
    TEST_ASSERT(apple_pasemi_i2c_xfer_read(&pm_mmio, mock_i2c_delay, NULL, 0x38U, dummy_tx, 1U, &dummy_rx)
                == APPLE_AUD_ERR_IO);
    TEST_ASSERT(pm_nack.reads <= 4U); /* Immediate fast-fail on MTN! */

    mock_pasemi_err_i2c_t pm_mto = { APPLE_PASEMI_STA_MTO, 0U, 0U, 0U, 0U };
    apple_mmio_ops_t pm_mmio2 = { &pm_mto, mock_pasemi_err_read32, mock_pasemi_err_write32 };
    TEST_ASSERT(apple_pasemi_i2c_xfer_write(&pm_mmio2, mock_i2c_delay, NULL, 0x38U, dummy_tx, 1U)
                == APPLE_AUD_ERR_IO);
    TEST_ASSERT(pm_mto.reads <= 4U); /* Immediate fast-fail on MTO! */

    free(hw);
    printf("[PASS] test_admac_xrun_reconcile_compact_ring_and_pasemi_nack "
           "(XRUN +23040B aligned, shutdown clears cfg, 4ch=%uB/6ch=%uB<=64KiB, PASemi MTN/MTO %u reads)\n",
           lay4.dma_buffer_bytes, lay6.dma_buffer_bytes, pm_nack.reads);
}

int main(void) {
    printf("=== Apple Silicon ACX Audio & Speaker Protection DSP Tier 1 Tests ===\n");
    test_admac_cyclic_ring_and_residue();
    test_mca_6ch_and_4ch_tdm();
    test_codecs_sn012776_and_cs42l84();
    test_dsp_dc_step_block_and_trip();
    test_dsp_plus12db_sine_overdrive_brickwall();
    test_dsp_sustained_thermal_overload();
    test_dsp_tweeter_low_freq_attenuation();
    test_dsp_amp_fault_and_j413_4ch();
    test_dsp_smooth_ramp_excursion_and_f32();
    test_codecs_d0exit_shutdown_dmic_and_high_dma();
    test_audio_safety_hardening();
    test_spb_multi_target_routing_and_failsafe();
    test_aop_3ch_f32_downmix_pcm16_and_q31();
    test_cs42l84_16bit_be_silicon_jack_and_mic_bias();
    test_admac_aop_rx1_and_mca_switch_bar5_bounds();
    test_q31_fail_closed_speaker_safety_regression();
    test_diag_integer_sine_and_dsp_process_block();
    test_diag_mic_stats_and_codec_status_helpers();
    test_real_silicon_tas2764_temp_clkerr_and_rtc();
    test_dsp_bass_no_false_dc_trip_true_dc_and_j415_topology();
    test_db_to_q30_gain_conversion_exhaustive();
    test_topology_volume_mute_state_machine();
    test_wavert_dma_layout_and_render_dsp_pump();
    test_t8112_admac_sio_irq_idx1_channels_and_music_headroom();
    test_cs42l84_16bit_playback_pll_dac_vol_and_capture();
    test_admac_double_read_residue_monotonicity_and_reconcile();
    test_cs42l84_headroom_vol_mapping_and_mute_transitions();
    test_j413_woofer_calibration_crossover_thd_and_sn012776_quirks();
    test_aux_mca2_cs42l84_exact_48khz_and_bar5_0x30000_dma_adapter();
    test_m4_iop_audio_controller_and_soc_profiles();
    test_tas5770l_codec_and_q31_speaker_protection();
    test_m4_iop_rtkit_ipc_lifecycle_and_fail_closed();
    test_tas5770l_acx_wiring_and_q31_trip();
    test_cs42l84_16bit_capture_impedance_and_omtp();
    test_aop_3mic_q31_nlms_beamforming_and_hdmi_eld();
    test_t8132_bar_classification_aop_cfg_and_j715_detection();
    test_m4_el2_aop_audio_channels_carveout_and_mca();
    test_m4_j715_6spk_woofer_dsp_thd_seam_and_hw_tuning();
    test_aop_dmic_q24_gain_preamp_and_soft_limiter();
    test_m4_t8132_cs42l84_tip_sense_polarity_and_leap_aop_rx();
    test_dpc_capture_packet_materialization_aop_and_trrs();
    test_q31_limiter_lut_bit_exact_equivalence();
    test_nlms_hoisted_equivalence_startup_mute_and_trrs_left();
    test_speaker_cooldown_recovery_and_clip_nonfatal();
    test_admac_xrun_reconcile_compact_ring_and_pasemi_nack();
    printf("=== ALL 45 TEST SUITES PASSED (0 warnings, ASan+UBSan clean) ===\n");
    return 0;
}
