/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Audio DMA Controller (ADMAC) — Freestanding C11 Core Implementation
 */

#include "apple_admac.h"

static uint32_t admac_chan_base(const apple_admac_t *admac,
                                apple_admac_dir_t dir,
                                uint32_t ch) {
    return apple_admac_chan_base_for_soc(admac ? admac->soc : (apple_audio_soc_t)0, dir, ch);
}

static apple_admac_chan_t *admac_get_chan(apple_admac_t *admac,
                                          apple_admac_dir_t dir,
                                          uint32_t ch) {
    if (!admac || ch >= admac->num_channels) {
        return NULL;
    }
    return (dir == ADMAC_DIR_TX) ? &admac->tx[ch] : &admac->rx[ch];
}

static const apple_admac_chan_t *admac_get_chan_const(const apple_admac_t *admac,
                                                      apple_admac_dir_t dir,
                                                      uint32_t ch) {
    if (!admac || ch >= admac->num_channels) {
        return NULL;
    }
    return (dir == ADMAC_DIR_TX) ? &admac->tx[ch] : &admac->rx[ch];
}

static void admac_reset_hw_rings(const apple_admac_t *admac,
                                 apple_admac_dir_t dir,
                                 uint32_t ch) {
    uint32_t base = admac_chan_base(admac, dir, ch);
    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_CTL, ADMAC_CHAN_CTL_RESET_RINGS);
    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_CTL, 0U);
}

apple_aud_status_t apple_admac_init(apple_admac_t *admac,
                                    apple_audio_soc_t soc,
                                    const apple_mmio_ops_t *mmio,
                                    uint32_t irq_index) {
    if (!admac || !mmio || !mmio->read32 || !mmio->write32 || irq_index >= 4U) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_aud_memzero(admac, sizeof(*admac));
    admac->soc = soc;
    admac->mmio = *mmio;
    admac->irq_index = irq_index;
    admac->num_channels = ADMAC_MAX_CHANNELS;

    /* Disable all TX/RX channels globally. Per-channel INTMASK/INTSTATUS registers are
     * configured per-channel on configure/start/stop so controllers with fewer hardware
     * channels (e.g. admac-aop-audio) never touch unimplemented high channel blocks.
     */
    admac->mmio.write32(admac->mmio.ctx, ADMAC_TX_EN_CLR, 0xFFFFFFFFU);
    admac->mmio.write32(admac->mmio.ctx, ADMAC_RX_EN_CLR, 0xFFFFFFFFU);

    for (uint32_t i = 0; i < admac->num_channels; ++i) {
        admac->tx[i].ch_index = i;
        admac->tx[i].dir = ADMAC_DIR_TX;
        admac->rx[i].ch_index = i;
        admac->rx[i].dir = ADMAC_DIR_RX;
    }

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_admac_configure_cyclic(apple_admac_t *admac,
                                                apple_admac_dir_t dir,
                                                uint32_t ch,
                                                uint64_t buf_iova,
                                                uint32_t buf_size,
                                                uint32_t period_size,
                                                uint32_t word_bits,
                                                uint32_t frame_words) {
    apple_admac_chan_t *c = admac_get_chan(admac, dir, ch);
    if (!c || !admac->mmio.read32 || !admac->mmio.write32) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (!admac || !admac->mmio.read32 || !admac->mmio.write32) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (c->running) {
        return APPLE_AUD_ERR_BUSY;
    }

    /* Enforce strict 16 KiB base IOVA alignment for Apple Silicon ADMAC / DART.
     * The logical cyclic ring size only needs 64-byte burst alignment and an exact
     * multiple of period_size (the backing contiguous DMA allocation stays 16 KiB-aligned
     * so we avoid forcing 753 KiB lcm(period, 16 KiB) rings on 480-frame packets). */
    if (buf_iova == 0ULL || (buf_iova & (APPLE_AUDIO_PAGE_SIZE - 1U)) != 0ULL) {
        return APPLE_AUD_ERR_ALIGNMENT;
    }
    if (buf_size == 0U || (buf_size & 63U) != 0U) {
        return APPLE_AUD_ERR_ALIGNMENT;
    }
    if (buf_iova > (UINT64_MAX - (uint64_t)buf_size)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (period_size == 0U || period_size > buf_size || (buf_size % period_size) != 0U) {
        return APPLE_AUD_ERR_INVALID;
    }
    if ((period_size & 63U) != 0U) {
        /* 64-byte burst alignment per descriptor */
        return APPLE_AUD_ERR_ALIGNMENT;
    }
    if ((word_bits != 16U && word_bits != 32U) || frame_words == 0U || frame_words > 16U) {
        return APPLE_AUD_ERR_INVALID;
    }

    if (apple_audio_soc_is_m4(admac->soc)) {
        admac->mmio.write32(admac->mmio.ctx, ADMAC_CTL, ADMAC_T8132_CTL_VAL);
        admac->mmio.write32(admac->mmio.ctx, ADMAC_M3_CTRL0, ADMAC_M3_CTRL_ENABLE);
        admac->mmio.write32(admac->mmio.ctx, ADMAC_M3_CTRL1, ADMAC_M3_CTRL_ENABLE);
    }

    admac_reset_hw_rings(admac, dir, ch);

    uint32_t base = admac_chan_base(admac, dir, ch);
    /* Mask & clear ALL 4 IRQ output lines (SCPU/ACPU/AIC/SCLK) so no stale iBoot/macOS
     * interrupt routing survives on other IRQ destinations before start enables admac->irq_index. */
    for (uint32_t idx = 0U; idx < 4U; ++idx) {
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_INTMASK_OFF(idx), 0U);
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_INTSTATUS_OFF(idx),
                            ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR);
    }

    uint32_t bus_width_bits = (word_bits == 32U) ? ADMAC_BUS_WIDTH_32BIT : ADMAC_BUS_WIDTH_16BIT;
    if (frame_words >= 4U) {
        bus_width_bits |= ADMAC_BUS_WIDTH_FRAME_4_WORDS;
    } else if (frame_words >= 2U) {
        bus_width_bits |= ADMAC_BUS_WIDTH_FRAME_2_WORDS;
    }
    /* Read-modify-write BUS_WIDTH preserving upper silicon bits [31:8] (upstream apple-admac.c) */
    uint32_t bus_width_prev = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_BUS_WIDTH);
    uint32_t bus_width = (bus_width_prev & ~(ADMAC_BUS_WIDTH_WORD_MASK | ADMAC_BUS_WIDTH_FRAME_MASK)) |
                         bus_width_bits;

    uint32_t word_bytes = word_bits / 8U;
    uint32_t carveout;
    uint32_t fifoctl;
    if (apple_audio_soc_is_m4(admac->soc)) {
        /* Live M4 Mac16,13 ADT: admac-base-ns reserves [0x000..0x100) (channel-buffer-alloc-base=0x100)
         * out of 7680 B SRAM. Use 0x600 B (1536 B >= 0x480 speaker carveout) per logical channel
         * cleanly above 0x100, and program live ADT FIFO watermarks:
         *   - 6-ch speakers ('spkr'): limit=0x480 (1152 B = 48 frames = 1.0 ms), thresh=0x240 (0.5 ms)
         *   - 2/4-ch streams ('cout'/'cin '/4-spk): limit=0x300 (768 B), thresh=0x180 (384 B)
         * Eliminates 4-frame (83 us) FIFO starvation on 6-ch M4 speaker TX without exceeding 0x600! */
        uint32_t base_off = 0x100U + ((ch % 4U) * 0x600U);
        carveout = ((0x600U << 16) | (base_off & 0xFFFFU));
        if (frame_words >= 6U) {
            fifoctl = (0x480U << 16) | 0x240U;
        } else if (frame_words >= 2U) {
            fifoctl = (0x300U << 16) | 0x180U;
        } else {
            fifoctl = (((0x30U * word_bytes) << 16) | (0x18U * word_bytes));
        }
    } else {
        carveout = ((2048U << 16) | ((ch * 2048U) & 0xFFFFU));
        fifoctl  = (((0x30U * word_bytes) << 16) | (0x18U * word_bytes));
    }

    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_BUS_WIDTH, bus_width);
    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_SRAM_CARVEOUT, carveout);
    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_FIFOCTL, fifoctl);

    c->buf_iova = buf_iova;
    c->buf_size = buf_size;
    c->period_size = period_size;
    c->word_bits = word_bits;
    c->frame_words = frame_words;
    c->bus_width_raw = bus_width;
    c->sram_carveout = carveout;
    c->fifoctl = fifoctl;
    c->submitted_offset = 0U;
    c->completed_offset = 0U;
    c->active_desc_size = period_size;
    c->in_flight = 0U;
    c->next_desc_id = 1U;
    c->total_bytes_completed = 0ULL;
    c->xrun_count = 0U;
    c->irq_count = 0U;
    c->configured = true;

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_admac_configure_aop_rx(apple_admac_t *admac,
                                                uint32_t ch,
                                                uint64_t buf_iova,
                                                uint32_t buf_size,
                                                uint32_t period_size) {
    apple_admac_chan_t *c = admac_get_chan(admac, ADMAC_DIR_RX, ch);
    if (!c || !admac->mmio.read32 || !admac->mmio.write32) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (c->running) {
        return APPLE_AUD_ERR_BUSY;
    }

    /* Enforce strict 16 KiB base IOVA alignment for Apple Silicon ADMAC / DART;
     * logical ring size requires 64-byte alignment and exact multiple of period_size. */
    if (buf_iova == 0ULL || (buf_iova & (APPLE_AUDIO_PAGE_SIZE - 1U)) != 0ULL) {
        return APPLE_AUD_ERR_ALIGNMENT;
    }
    if (buf_size == 0U || (buf_size & 63U) != 0U) {
        return APPLE_AUD_ERR_ALIGNMENT;
    }
    if (buf_iova > (UINT64_MAX - (uint64_t)buf_size)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (period_size == 0U || period_size > buf_size || (buf_size % period_size) != 0U) {
        return APPLE_AUD_ERR_INVALID;
    }
    if ((period_size & 63U) != 0U) {
        return APPLE_AUD_ERR_ALIGNMENT;
    }

    if (apple_audio_soc_is_m4(admac->soc)) {
        admac->mmio.write32(admac->mmio.ctx, ADMAC_CTL, ADMAC_T8132_CTL_VAL);
        admac->mmio.write32(admac->mmio.ctx, ADMAC_M3_CTRL0, ADMAC_M3_CTRL_ENABLE);
        admac->mmio.write32(admac->mmio.ctx, ADMAC_M3_CTRL1, ADMAC_M3_CTRL_ENABLE);
    }

    admac_reset_hw_rings(admac, ADMAC_DIR_RX, ch);

    uint32_t base = admac_chan_base(admac, ADMAC_DIR_RX, ch);
    for (uint32_t idx = 0U; idx < 4U; ++idx) {
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_INTMASK_OFF(idx), 0U);
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_INTSTATUS_OFF(idx),
                            ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR);
    }

    /* Program exact admac-aop-audio / M4 admac-leap-ns RX0 (hw_ch=1) parameters:
     *   BUS_WIDTH     = RMW preserving upper silicon bits [31:8], low byte 0x22 (32-bit x 4-word)
     *   SRAM_CARVEOUT = (2048 << 16) | 0
     *   FIFOCTL       = M4 live Mac16,13 ADT audio-hp (0x240 << 16) | 0x120; M2 (0xC0 << 16) | 0x60
     */
    uint32_t bw_prev = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_BUS_WIDTH);
    uint32_t bw_val = (bw_prev & ~(ADMAC_BUS_WIDTH_WORD_MASK | ADMAC_BUS_WIDTH_FRAME_MASK)) |
                      ADMAC_AOP_BUS_WIDTH_32X4;
    uint32_t fifoctl = apple_audio_soc_is_m4(admac->soc)
                           ? ((0x240U << 16) | 0x120U)
                           : ADMAC_AOP_FIFOCTL;
    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_BUS_WIDTH, bw_val);
    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_SRAM_CARVEOUT, ADMAC_AOP_SRAM_CARVEOUT);
    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_FIFOCTL, fifoctl);

    c->buf_iova = buf_iova;
    c->buf_size = buf_size;
    c->period_size = period_size;
    c->word_bits = 32U;
    c->frame_words = 4U;
    c->bus_width_raw = bw_val;
    c->sram_carveout = ADMAC_AOP_SRAM_CARVEOUT;
    c->fifoctl = fifoctl;
    c->submitted_offset = 0U;
    c->completed_offset = 0U;
    c->active_desc_size = period_size;
    c->in_flight = 0U;
    c->next_desc_id = 1U;
    c->total_bytes_completed = 0ULL;
    c->xrun_count = 0U;
    c->irq_count = 0U;
    c->configured = true;

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_admac_submit_next(apple_admac_t *admac,
                                           apple_admac_dir_t dir,
                                           uint32_t ch) {
    apple_admac_chan_t *c = admac_get_chan(admac, dir, ch);
    if (!c || !c->configured || !admac->mmio.read32 || !admac->mmio.write32) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    uint32_t base = admac_chan_base(admac, dir, ch);
    uint32_t ring_stat = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_DESC_RING);
    if ((ring_stat & ADMAC_RING_FULL) != 0U || c->in_flight >= ADMAC_HW_RING_DEPTH) {
        return APPLE_AUD_ERR_FULL;
    }

    uint64_t desc_addr = c->buf_iova + (uint64_t)c->submitted_offset;
    uint32_t desc_len = c->period_size;
    uint32_t flags = ADMAC_DESC_FLAG_NOTIFY | (uint32_t)(c->next_desc_id & ADMAC_DESC_FLAG_ID_MASK);
    uint32_t write_reg = (dir == ADMAC_DIR_TX) ? ADMAC_TX_DESC_WRITE(ch) : ADMAC_RX_DESC_WRITE(ch);

    /* Standard Apple ADMAC 4-word descriptor push: addr_lo, addr_hi, size, flags */
    admac->mmio.write32(admac->mmio.ctx, write_reg, (uint32_t)(desc_addr & 0xFFFFFFFFULL));
    admac->mmio.write32(admac->mmio.ctx, write_reg, (uint32_t)(desc_addr >> 32));
    admac->mmio.write32(admac->mmio.ctx, write_reg, desc_len);
    admac->mmio.write32(admac->mmio.ctx, write_reg, flags);

    c->submitted_offset += desc_len;
    if (c->submitted_offset >= c->buf_size) {
        c->submitted_offset -= c->buf_size;
    }
    c->in_flight += 1U;
    c->next_desc_id = (uint16_t)(c->next_desc_id + 1U);
    if (c->next_desc_id == 0U) {
        c->next_desc_id = 1U;
    }

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_admac_set_irq_mask(apple_admac_t *admac,
                                            apple_admac_dir_t dir,
                                            uint32_t ch,
                                            bool enable) {
    if (!admac || ch >= admac->num_channels || !admac->mmio.write32) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t base = admac_chan_base(admac, dir, ch);
    uint32_t val = enable ? (ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR) : 0U;
    admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_INTMASK_OFF(admac->irq_index), val);
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_admac_start(apple_admac_t *admac,
                                     apple_admac_dir_t dir,
                                     uint32_t ch) {
    apple_admac_chan_t *c = admac_get_chan(admac, dir, ch);
    if (!c || !c->configured || !admac->mmio.read32 || !admac->mmio.write32) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (c->running) {
        return APPLE_AUD_OK;
    }

    uint32_t base = admac_chan_base(admac, dir, ch);
    if (apple_audio_soc_is_m4(admac->soc)) {
        /* T8132/M4 split-channel ADMAC requires per-channel CONFIG, BURST, and
         * MEMORY|PERIPHERAL enable before descriptor push and START. */
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_CONFIG, ADMAC_T8132_CHAN_CONFIG_VAL);
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_BURST, ADMAC_T8132_CHAN_BURST_VAL);
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_ENABLE,
                            ADMAC_CHAN_ENABLE_MEMORY | ADMAC_CHAN_ENABLE_PERIPHERAL);
    }

    uint32_t num_periods = c->buf_size / c->period_size;
    uint32_t target_fill = (num_periods < ADMAC_HW_RING_DEPTH) ? num_periods : ADMAC_HW_RING_DEPTH;

    /* Match real Apple ADMAC bring-up sequence (Asahi drivers/dma/apple-admac.c):
     *   1. Push initial descriptor into DESC_WRITE(hw_ch)
     *   2. Clear & unmask per-channel INTSTATUS/INTMASK(hw_ch, irq_index)
     *   3. Enable channel via REG_TX_START / REG_RX_START (bit 1 << ch)
     *   4. Fill remaining hardware descriptor FIFO slots (up to 4)
     */
    if (c->in_flight == 0U && target_fill > 0U) {
        apple_aud_status_t st = apple_admac_submit_next(admac, dir, ch);
        if (st != APPLE_AUD_OK) {
            return st;
        }
    }

    admac->mmio.write32(admac->mmio.ctx,
                        base + ADMAC_CHAN_INTSTATUS_OFF(admac->irq_index),
                        ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR);
    (void)apple_admac_set_irq_mask(admac, dir, ch, true);

    uint32_t en_reg = (dir == ADMAC_DIR_TX) ? ADMAC_TX_EN : ADMAC_RX_EN;
    admac->mmio.write32(admac->mmio.ctx, en_reg, (1U << ch));
    c->running = true;

    while (c->in_flight < target_fill) {
        apple_aud_status_t st = apple_admac_submit_next(admac, dir, ch);
        if (st != APPLE_AUD_OK) {
            break;
        }
    }

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_admac_stop(apple_admac_t *admac,
                                    apple_admac_dir_t dir,
                                    uint32_t ch) {
    apple_admac_chan_t *c = admac_get_chan(admac, dir, ch);
    if (!c || !admac->mmio.read32 || !admac->mmio.write32) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t base = admac_chan_base(admac, dir, ch);
    uint32_t clr_reg = (dir == ADMAC_DIR_TX) ? ADMAC_TX_EN_CLR : ADMAC_RX_EN_CLR;
    admac->mmio.write32(admac->mmio.ctx, clr_reg, (1U << ch));
    (void)apple_admac_set_irq_mask(admac, dir, ch, false);
    admac->mmio.write32(admac->mmio.ctx,
                        base + ADMAC_CHAN_INTSTATUS_OFF(admac->irq_index),
                        ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR);
    admac_reset_hw_rings(admac, dir, ch);

    c->running = false;
    c->in_flight = 0U;
    c->submitted_offset = 0U;
    c->completed_offset = 0U;

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_admac_shutdown(apple_admac_t *admac) {
    if (!admac || !admac->mmio.write32) {
        return APPLE_AUD_ERR_INVALID;
    }

    /* Disable all TX/RX channels globally */
    admac->mmio.write32(admac->mmio.ctx, ADMAC_TX_EN_CLR, 0xFFFFFFFFU);
    admac->mmio.write32(admac->mmio.ctx, ADMAC_RX_EN_CLR, 0xFFFFFFFFU);

    for (uint32_t ch = 0; ch < admac->num_channels; ++ch) {
        if (admac->tx[ch].configured) {
            uint32_t tx_base = admac_chan_base(admac, ADMAC_DIR_TX, ch);
            for (uint32_t idx = 0; idx < 4U; ++idx) {
                admac->mmio.write32(admac->mmio.ctx, tx_base + ADMAC_CHAN_INTMASK_OFF(idx), 0U);
                admac->mmio.write32(admac->mmio.ctx, tx_base + ADMAC_CHAN_INTSTATUS_OFF(idx),
                                    ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR);
            }
            admac_reset_hw_rings(admac, ADMAC_DIR_TX, ch);
        }
        if (admac->rx[ch].configured) {
            uint32_t rx_base = admac_chan_base(admac, ADMAC_DIR_RX, ch);
            for (uint32_t idx = 0; idx < 4U; ++idx) {
                admac->mmio.write32(admac->mmio.ctx, rx_base + ADMAC_CHAN_INTMASK_OFF(idx), 0U);
                admac->mmio.write32(admac->mmio.ctx, rx_base + ADMAC_CHAN_INTSTATUS_OFF(idx),
                                    ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR);
            }
            admac_reset_hw_rings(admac, ADMAC_DIR_RX, ch);
        }
        admac->tx[ch].configured = false;
        admac->tx[ch].running = false;
        admac->tx[ch].in_flight = 0U;
        admac->tx[ch].submitted_offset = 0U;
        admac->tx[ch].completed_offset = 0U;
        admac->rx[ch].configured = false;
        admac->rx[ch].running = false;
        admac->rx[ch].in_flight = 0U;
        admac->rx[ch].submitted_offset = 0U;
        admac->rx[ch].completed_offset = 0U;
    }

    return APPLE_AUD_OK;
}

static uint32_t admac_drain_reports(apple_admac_t *admac,
                                    apple_admac_dir_t dir,
                                    uint32_t ch) {
    apple_admac_chan_t *c = admac_get_chan(admac, dir, ch);
    if (!c || !c->configured) {
        return 0U;
    }

    uint32_t base = admac_chan_base(admac, dir, ch);
    uint32_t read_reg = (dir == ADMAC_DIR_TX) ? ADMAC_TX_REPORT_READ(ch) : ADMAC_RX_REPORT_READ(ch);
    uint32_t drained = 0U;

    /* Drain all completed reports (bounded to avoid infinite loop on faulty HW) */
    for (uint32_t guard = 0; guard < (ADMAC_HW_RING_DEPTH * 2U); ++guard) {
        uint32_t rpt_stat = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_REPORT_RING);
        if ((rpt_stat & ADMAC_RING_EMPTY) != 0U) {
            break;
        }

        uint32_t w0_count = admac->mmio.read32(admac->mmio.ctx, read_reg);
        uint32_t w1_unk   = admac->mmio.read32(admac->mmio.ctx, read_reg);
        uint32_t w2_flags = admac->mmio.read32(admac->mmio.ctx, read_reg);
        uint32_t w3_unk   = admac->mmio.read32(admac->mmio.ctx, read_reg);
        (void)w0_count;
        (void)w1_unk;
        (void)w2_flags;
        (void)w3_unk;

        if (c->in_flight == 0U) {
            /* Spurious report with nothing in flight: count as xrun and do not advance ring */
            c->xrun_count += 1U;
            continue;
        }
        c->in_flight -= 1U;
        c->completed_offset += c->period_size;
        if (c->completed_offset >= c->buf_size) {
            c->completed_offset -= c->buf_size;
        }
        c->total_bytes_completed += (uint64_t)c->period_size;
        drained += 1U;
    }

    /* Check for ring overflow/underflow error & reconcile stale in_flight if HW ring emptied */
    uint32_t desc_stat = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_DESC_RING);
    if ((desc_stat & ADMAC_RING_OF_ERR) != 0U) {
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_DESC_RING, ADMAC_RING_OF_ERR);
        c->xrun_count += 1U;
    }

    /* Refill cyclic descriptors while channel is running */
    if (c->running) {
        /* If HW DESC_RING is EMPTY, at most 1 descriptor can still be executing in HW.
         * Reconciling stale in_flight > 1 guarantees submit_next can never deadlock,
         * and advancing completed_offset / total_bytes_completed by the dropped periods
         * preserves the exact ring invariant:
         *   (completed_offset + in_flight * period_size) % buf_size == submitted_offset. */
        if ((desc_stat & ADMAC_RING_EMPTY) != 0U && c->in_flight > 1U) {
            uint32_t dropped = c->in_flight - 1U;
            uint64_t advance_bytes = (uint64_t)dropped * (uint64_t)c->period_size;
            c->completed_offset = (uint32_t)(((uint64_t)c->completed_offset + advance_bytes) %
                                             (uint64_t)c->buf_size);
            c->total_bytes_completed += advance_bytes;
            c->in_flight = 1U;
            c->xrun_count += 1U;
        }
        uint32_t num_periods = c->buf_size / c->period_size;
        uint32_t target_fill = (num_periods < ADMAC_HW_RING_DEPTH) ? num_periods : ADMAC_HW_RING_DEPTH;
        for (uint32_t refill = 0U; refill < ADMAC_HW_RING_DEPTH && c->in_flight < target_fill; ++refill) {
            if (apple_admac_submit_next(admac, dir, ch) != APPLE_AUD_OK) {
                break;
            }
        }
    }

    return drained;
}

static void admac_handle_chan_err(apple_admac_t *admac,
                                  apple_admac_dir_t dir,
                                  uint32_t ch) {
    uint32_t base = admac_chan_base(admac, dir, ch);
    apple_admac_chan_t *c = admac_get_chan(admac, dir, ch);

    uint32_t desc_ring = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_DESC_RING);
    if ((desc_ring & ADMAC_RING_OF_ERR) != 0U) {
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_DESC_RING, ADMAC_RING_OF_ERR);
    }
    uint32_t rpt_ring = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_REPORT_RING);
    if ((rpt_ring & ADMAC_RING_OF_ERR) != 0U) {
        admac->mmio.write32(admac->mmio.ctx, base + ADMAC_CHAN_REPORT_RING, ADMAC_RING_OF_ERR);
    }
    admac->mmio.write32(admac->mmio.ctx,
                        base + ADMAC_CHAN_INTSTATUS_OFF(admac->irq_index),
                        ADMAC_STATUS_ERR);
    if (c) {
        c->xrun_count += 1U;
    }
}

apple_aud_status_t apple_admac_handle_irq(apple_admac_t *admac,
                                          uint32_t *tx_serviced_mask,
                                          uint32_t *rx_serviced_mask) {
    if (!admac || !admac->mmio.read32 || !admac->mmio.write32) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t tx_pending = admac->mmio.read32(admac->mmio.ctx, ADMAC_TX_INTSTATE(admac->irq_index));
    uint32_t rx_pending = admac->mmio.read32(admac->mmio.ctx, ADMAC_RX_INTSTATE(admac->irq_index));
    uint32_t global_pending = admac->mmio.read32(admac->mmio.ctx, ADMAC_GLOBAL_INTSTATE(admac->irq_index));
    uint32_t tx_done = 0U;
    uint32_t rx_done = 0U;

    for (uint32_t ch = 0; ch < admac->num_channels; ++ch) {
        if ((tx_pending & (1U << ch)) != 0U) {
            uint32_t base = admac_chan_base(admac, ADMAC_DIR_TX, ch);
            uint32_t cause = admac->mmio.read32(
                admac->mmio.ctx, base + ADMAC_CHAN_INTSTATUS_OFF(admac->irq_index));
            admac->tx[ch].irq_count += 1U;
            if ((cause & ADMAC_STATUS_ERR) != 0U) {
                admac_handle_chan_err(admac, ADMAC_DIR_TX, ch);
            }
            if ((cause & (ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR)) != 0U || cause == 0U) {
                /* Clear DESC_DONE BEFORE draining REPORT_RING (matches Linux apple-admac.c) */
                admac->mmio.write32(admac->mmio.ctx,
                                    base + ADMAC_CHAN_INTSTATUS_OFF(admac->irq_index),
                                    ADMAC_STATUS_DESC_DONE);
                (void)admac_drain_reports(admac, ADMAC_DIR_TX, ch);
            }
            tx_done |= (1U << ch);
        }
        if ((rx_pending & (1U << ch)) != 0U) {
            uint32_t base = admac_chan_base(admac, ADMAC_DIR_RX, ch);
            uint32_t cause = admac->mmio.read32(
                admac->mmio.ctx, base + ADMAC_CHAN_INTSTATUS_OFF(admac->irq_index));
            admac->rx[ch].irq_count += 1U;
            if ((cause & ADMAC_STATUS_ERR) != 0U) {
                admac_handle_chan_err(admac, ADMAC_DIR_RX, ch);
            }
            if ((cause & (ADMAC_STATUS_DESC_DONE | ADMAC_STATUS_ERR)) != 0U || cause == 0U) {
                admac->mmio.write32(admac->mmio.ctx,
                                    base + ADMAC_CHAN_INTSTATUS_OFF(admac->irq_index),
                                    ADMAC_STATUS_DESC_DONE);
                (void)admac_drain_reports(admac, ADMAC_DIR_RX, ch);
            }
            rx_done |= (1U << ch);
        }
    }

    if (global_pending != 0U) {
        admac->mmio.write32(admac->mmio.ctx, ADMAC_GLOBAL_INTSTATE(admac->irq_index), 0xFFFFFFFFU);
    }

    if (tx_serviced_mask) {
        *tx_serviced_mask = tx_done;
    }
    if (rx_serviced_mask) {
        *rx_serviced_mask = rx_done;
    }

    return APPLE_AUD_OK;
}

static uint32_t admac_ring_occupied(uint32_t ringval) {
    uint32_t wrslot = ringval & ADMAC_RING_WRITE_PTR_MASK;
    uint32_t rdslot = (ringval & ADMAC_RING_READ_PTR_MASK) >> ADMAC_RING_READ_PTR_SHIFT;
    if (wrslot != rdslot) {
        return (wrslot + ADMAC_HW_RING_DEPTH - rdslot) & (ADMAC_HW_RING_DEPTH - 1U);
    }
    if ((ringval & ADMAC_RING_FULL) != 0U) {
        return ADMAC_HW_RING_DEPTH;
    }
    return 0U;
}

static void admac_read_live_progress(const apple_admac_t *admac,
                                     const apple_admac_chan_t *c,
                                     uint64_t *live_delta_out,
                                     uint32_t *res2_out) {
    if (!c->running || c->in_flight == 0U || c->period_size == 0U) {
        *live_delta_out = 0ULL;
        *res2_out = 0U;
        return;
    }

    uint32_t base = admac_chan_base(admac, c->dir, c->ch_index);
    /* Exact mainline Apple ADMAC double-read residue protocol (drivers/dma/apple-admac.c):
     * reading REPORT_RING and RESIDUE twice detects descriptor reloads between reads so
     * position never jumps backwards by 1 period before the ISR drains REPORT_RING. */
    uint32_t ring1 = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_REPORT_RING);
    uint32_t res1  = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_RESIDUE);
    uint32_t ring2 = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_REPORT_RING);
    uint32_t res2  = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_RESIDUE);

    if (res1 > c->period_size) {
        res1 = c->period_size;
    }
    if (res2 > c->period_size) {
        res2 = c->period_size;
    }

    uint32_t nreports = (res2 > res1)
                            ? (admac_ring_occupied(ring1) + 1U)
                            : admac_ring_occupied(ring2);

    uint64_t live_delta = ((uint64_t)(nreports + 1U) * (uint64_t)c->period_size) - (uint64_t)res2;
    if (nreports == 0U && res2 == 0U) {
        uint32_t desc_stat = admac->mmio.read32(admac->mmio.ctx, base + ADMAC_CHAN_DESC_RING);
        if ((desc_stat & ADMAC_RING_EMPTY) != 0U &&
            (desc_stat & (ADMAC_RING_WRITE_PTR_MASK | ADMAC_RING_READ_PTR_MASK)) == 0U) {
            live_delta = 0ULL;
        }
    }
    uint64_t max_in_flight = (uint64_t)c->in_flight * (uint64_t)c->period_size;
    if (live_delta > max_in_flight) {
        live_delta = max_in_flight;
    }

    *live_delta_out = live_delta;
    *res2_out = res2;
}

apple_aud_status_t apple_admac_get_total_bytes_live(const apple_admac_t *admac,
                                                    apple_admac_dir_t dir,
                                                    uint32_t ch,
                                                    uint64_t *total_bytes_out) {
    const apple_admac_chan_t *c = admac_get_chan_const(admac, dir, ch);
    if (!c || !c->configured || !admac->mmio.read32 || !total_bytes_out) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    uint64_t live_delta = 0ULL;
    uint32_t res2 = 0U;
    admac_read_live_progress(admac, c, &live_delta, &res2);
    *total_bytes_out = c->total_bytes_completed + live_delta;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_admac_get_hw_pos(const apple_admac_t *admac,
                                          apple_admac_dir_t dir,
                                          uint32_t ch,
                                          uint32_t *pos_bytes_out,
                                          uint32_t *residue_bytes_out) {
    const apple_admac_chan_t *c = admac_get_chan_const(admac, dir, ch);
    if (!c || !c->configured || !admac->mmio.read32) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    uint64_t live_delta = 0ULL;
    uint32_t hw_residue = 0U;
    admac_read_live_progress(admac, c, &live_delta, &hw_residue);

    uint64_t pos64 = (uint64_t)c->completed_offset + live_delta;
    if (pos64 >= (uint64_t)c->buf_size) {
        pos64 %= (uint64_t)c->buf_size;
    }
    uint32_t pos = (uint32_t)pos64;

    if (pos_bytes_out) {
        *pos_bytes_out = pos;
    }
    if (residue_bytes_out) {
        *residue_bytes_out = hw_residue;
    }

    return APPLE_AUD_OK;
}
