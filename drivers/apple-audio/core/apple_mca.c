/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Multi-Channel Audio (MCA) Cluster & TDM Serializer/Deserializer
 */

#include "apple_mca.h"

/* Default audio NCO master clock (1024 * 48 kHz = 49.152 MHz) */
#define MCA_DEFAULT_MCLK_HZ 49152000U

/* Static speaker topologies matching hardware/t6041_mac16_5.json and J413 ADT */
static const apple_amp_board_desc_t g_mac16_5_speakers[6] = {
    /* i2c1 @ 0x429014000: Left channel (dual woofers + tweeter) */
    { 1U, 0x38U, 0U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x12U },
    { 1U, 0x39U, 1U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x12U },
    { 1U, 0x3AU, 2U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_LEFT,  0x0EU },
    /* i2c3 @ 0x42901C000: Right channel (dual woofers + tweeter) */
    { 3U, 0x3BU, 3U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x12U },
    { 3U, 0x3CU, 4U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x12U },
    { 3U, 0x3DU, 5U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_RIGHT, 0x0EU },
};

static const apple_amp_board_desc_t g_j413_speakers[4] = {
    /* M2 MacBook Air 13" J413 (T8112): 4 speakers (L woofer/tweeter + R woofer/tweeter).
     * Live Mac14,2 ADT `speaker-config` specifies max analog gain 0x0F (+18.5 dBV);
     * tweeters keep conservative 0x0C (+17.0 dBV) analog headroom margin. */
    { 1U, 0x38U, 0U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x0FU },
    { 1U, 0x39U, 1U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_LEFT,  0x0CU },
    { 3U, 0x3BU, 2U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x0FU },
    { 3U, 0x3CU, 3U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_RIGHT, 0x0CU },
};

static const apple_amp_board_desc_t g_j415_speakers[6] = {
    /* M2 MacBook Air 15" J415 (T8112 / Mac14,15): 6 speakers (2L woofers + L tweeter, 2R woofers + R tweeter) */
    { 1U, 0x38U, 0U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x0FU },
    { 1U, 0x39U, 1U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x0FU },
    { 1U, 0x3AU, 2U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_LEFT,  0x0CU },
    { 3U, 0x3BU, 3U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x0FU },
    { 3U, 0x3CU, 4U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x0FU },
    { 3U, 0x3DU, 5U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_RIGHT, 0x0CU },
};

static const apple_amp_board_desc_t g_t8132_speakers[4] = {
    /* M4 (T8132) Air 13": 4 speakers (L woofer/tweeter + R woofer/tweeter) */
    { 1U, 0x38U, 0U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x12U },
    { 1U, 0x39U, 1U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_LEFT,  0x0EU },
    { 3U, 0x3BU, 2U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x12U },
    { 3U, 0x3CU, 3U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_RIGHT, 0x0EU },
};

static const apple_amp_board_desc_t g_t8132_j715_speakers[6] = {
    /* M4 (T8132 Mac16,13 J715AP) Air 15": 6x SN012776 on i2c3 (0x38..0x3D),
     * verified against live Mac16,13 ADT /arm-io/i2c3/audio-speaker speaker-config
     * (rx_slot 0..5 = L_W1, R_W1, L_TW, R_TW, L_W2, R_W2; amp_gain = 0x0F). */
    { 3U, 0x38U, 0U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x0FU },
    { 3U, 0x3BU, 1U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x0FU },
    { 3U, 0x39U, 2U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_LEFT,  0x0CU },
    { 3U, 0x3CU, 3U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_RIGHT, 0x0CU },
    { 3U, 0x3AU, 4U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x0FU },
    { 3U, 0x3DU, 5U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x0FU },
};

static const apple_amp_board_desc_t g_t6040_speakers[6] = {
    /* M4 Pro (T6040) MacBook Pro: 6 speakers (2L woofers + L tweeter, 2R woofers + R tweeter) */
    { 1U, 0x38U, 0U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x12U },
    { 1U, 0x39U, 1U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_LEFT,  0x12U },
    { 1U, 0x3AU, 2U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_LEFT,  0x0EU },
    { 3U, 0x3BU, 3U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x12U },
    { 3U, 0x3CU, 4U, APPLE_SPK_ROLE_WOOFER,  APPLE_SPK_SIDE_RIGHT, 0x12U },
    { 3U, 0x3DU, 5U, APPLE_SPK_ROLE_TWEETER, APPLE_SPK_SIDE_RIGHT, 0x0EU },
};

static uint32_t mca_cluster_base(uint32_t cluster_id) {
    return cluster_id * MCA_CLUSTER_STRIDE;
}

static void mca_port_write32(const apple_mca_t *mca,
                             uint32_t port_id,
                             uint32_t reg,
                             uint32_t val) {
    if (port_id < MCA_MAX_CLUSTERS) {
        uint32_t off = mca_cluster_base(port_id) + reg;
        mca->mmio.write32(mca->mmio.ctx, off, val);
    }
}

static void mca_dma_adapter_write32(const apple_mca_t *mca,
                                    uint32_t cluster_id,
                                    uint32_t val) {
    if (mca->has_switch_mmio && mca->switch_mmio.write32 && cluster_id < MCA_MAX_CLUSTERS) {
        mca->switch_mmio.write32(mca->switch_mmio.ctx, MCA_DMA_ADAPTER_A(cluster_id), val);
    }
}

static uint32_t mca_popcount32(uint32_t x) {
    uint32_t n = 0U;
    while (x != 0U) {
        n += (x & 1U);
        x >>= 1;
    }
    return n;
}

apple_audio_soc_t apple_mca_select_t8112_board(uint32_t speaker_count) {
    return (speaker_count >= 6U) ? APPLE_SOC_T8112_J415 : APPLE_SOC_T8112_J413;
}

apple_audio_soc_t apple_mca_select_t8132_board(uint32_t speaker_count) {
    return (speaker_count >= 6U) ? APPLE_SOC_T8132_J715 : APPLE_SOC_T8132;
}

uint32_t apple_mca_compute_frame_rate_hz(uint32_t bclk_hz,
                                         uint32_t hi_ticks,
                                         uint32_t lo_ticks) {
    uint64_t total_bclks = (uint64_t)hi_ticks + (uint64_t)lo_ticks;
    if (bclk_hz == 0U || total_bclks == 0ULL) {
        return 0U;
    }
    return (uint32_t)((uint64_t)bclk_hz / total_bclks);
}

uint32_t apple_mca_get_speaker_topology(apple_audio_soc_t soc,
                                        apple_amp_board_desc_t *out_descs,
                                        uint32_t max_descs) {
    const apple_amp_board_desc_t *src;
    uint32_t count;

    if (soc == APPLE_SOC_T6041_MAC16_5) {
        src   = g_mac16_5_speakers;
        count = 6U;
    } else if (soc == APPLE_SOC_T6040) {
        src   = g_t6040_speakers;
        count = 6U;
    } else if (soc == APPLE_SOC_T8112_J415) {
        src   = g_j415_speakers;
        count = 6U;
    } else if (soc == APPLE_SOC_T8132_J715) {
        src   = g_t8132_j715_speakers;
        count = 6U;
    } else if (soc == APPLE_SOC_T8132) {
        src   = g_t8132_speakers;
        count = 4U;
    } else {
        /* Default & verified M2 Air 13" J413: I2C1 0x38,0x39 + I2C3 0x3B,0x3C */
        src   = g_j413_speakers;
        count = 4U;
    }

    if (out_descs && max_descs > 0U) {
        uint32_t to_copy = (count < max_descs) ? count : max_descs;
        for (uint32_t i = 0; i < to_copy; ++i) {
            out_descs[i] = src[i];
        }
    }
    return count;
}

apple_aud_status_t apple_mca_init(apple_mca_t *mca,
                                  apple_audio_soc_t soc,
                                  const apple_mmio_ops_t *mmio,
                                  uint32_t mclk_parent_hz) {
    if (!mca || !mmio || !mmio->read32 || !mmio->write32) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_aud_memzero(mca, sizeof(*mca));
    mca->soc = soc;
    mca->mmio = *mmio;
    mca->mclk_parent_hz = (mclk_parent_hz != 0U) ? mclk_parent_hz : MCA_DEFAULT_MCLK_HZ;
    mca->speaker_channels = apple_mca_get_speaker_topology(soc, NULL, 0U);

    for (uint32_t i = 0; i < MCA_MAX_CLUSTERS; ++i) {
        uint32_t base = mca_cluster_base(i);
        mca->clusters[i].cluster_id = i;
        mca->clusters[i].port_id = i;
        /* Put each cluster in clean stopped state */
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_STATUS, MCA_SERDES_STATUS_RST);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_STATUS, MCA_SERDES_STATUS_RST);
        mca_port_write32(mca, i, MCA_PORT_ENABLES, 0U);
        mca_port_write32(mca, i, MCA_PORT_CLOCK_SEL, 0U);
        mca_port_write32(mca, i, MCA_PORT_DATA_SEL, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_SYNCGEN_STATUS, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_STATUS, 0U);
    }

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_mca_init_iop_audio(apple_mca_t *mca,
                                            apple_audio_soc_t soc) {
    if (!mca) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (!apple_audio_soc_uses_iop_audio(soc)) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    apple_aud_memzero(mca, sizeof(*mca));
    mca->soc              = soc;
    mca->iop_audio_mode   = true;
    mca->el2_aop_audio    = false;
    mca->iop              = NULL;
    mca->mclk_parent_hz   = MCA_DEFAULT_MCLK_HZ;
    mca->speaker_channels = apple_mca_get_speaker_topology(soc, NULL, 0U);
    for (uint32_t i = 0; i < MCA_MAX_CLUSTERS; ++i) {
        mca->clusters[i].cluster_id = i;
        mca->clusters[i].port_id    = i;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_mca_init_el2_aop_audio(apple_mca_t *mca,
                                                apple_audio_soc_t soc) {
    apple_aud_status_t st = apple_mca_init_iop_audio(mca, soc);
    if (st == APPLE_AUD_OK) {
        mca->el2_aop_audio = true;
    }
    return st;
}

apple_aud_status_t apple_mca_bind_iop(apple_mca_t *mca,
                                      apple_audio_iop_t *iop) {
    if (!mca) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (!mca->iop_audio_mode) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }
    mca->iop = iop;
    return APPLE_AUD_OK;
}

static apple_aud_status_t mca_iop_stream_for_cluster(uint32_t cluster_id,
                                                     apple_iop_dir_t dir,
                                                     uint32_t *stream_id_out) {
    if (!stream_id_out) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (cluster_id == MCA_CLUSTER_SPEAKER && dir == APPLE_IOP_DIR_TX) {
        *stream_id_out = APPLE_IOP_STREAM_SPK_TX;
        return APPLE_AUD_OK;
    }
    if (cluster_id == MCA_CLUSTER_HEADPHONE && dir == APPLE_IOP_DIR_TX) {
        *stream_id_out = APPLE_IOP_STREAM_HP_TX;
        return APPLE_AUD_OK;
    }
    if (cluster_id == MCA_CLUSTER_HEADPHONE && dir == APPLE_IOP_DIR_RX) {
        *stream_id_out = APPLE_IOP_STREAM_HS_RX;
        return APPLE_AUD_OK;
    }
    if (cluster_id == MCA_CLUSTER_DMIC && dir == APPLE_IOP_DIR_RX) {
        *stream_id_out = APPLE_IOP_STREAM_DMIC_RX;
        return APPLE_AUD_OK;
    }
    return APPLE_AUD_ERR_UNSUPPORTED;
}

static apple_aud_status_t mca_iop_open_and_config(apple_mca_t *mca,
                                                  uint32_t stream_id,
                                                  apple_iop_dir_t dir,
                                                  uint32_t rate_hz,
                                                  uint32_t bits_per_sample,
                                                  uint32_t channels,
                                                  uint32_t slot_mask) {
    if (!mca || !mca->iop || !mca->iop->initialized || stream_id >= APPLE_IOP_MAX_STREAMS) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    apple_iop_stream_t *s = &mca->iop->streams[stream_id];
    if (s->state == APPLE_IOP_STREAM_CLOSED) {
        apple_aud_status_t st = apple_audio_iop_open_stream(mca->iop, stream_id, dir);
        if (st != APPLE_AUD_OK) {
            return st;
        }
    }
    if (s->state == APPLE_IOP_STREAM_RUNNING) {
        return APPLE_AUD_ERR_BUSY;
    }
    return apple_audio_iop_set_format(
        mca->iop, stream_id, rate_hz, bits_per_sample, channels, slot_mask);
}

apple_aud_status_t apple_mca_set_switch_mmio(apple_mca_t *mca,
                                             const apple_mmio_ops_t *switch_mmio) {
    if (!mca) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (mca->iop_audio_mode || !switch_mmio || !switch_mmio->write32) {
        apple_aud_memzero(&mca->switch_mmio, sizeof(mca->switch_mmio));
        mca->has_switch_mmio = false;
        return APPLE_AUD_OK;
    }
    mca->switch_mmio = *switch_mmio;
    mca->has_switch_mmio = true;
    return APPLE_AUD_OK;
}

static apple_aud_status_t mca_configure_cluster_internal(apple_mca_t *mca,
                                                         uint32_t cluster_id,
                                                         apple_mca_mode_t mode,
                                                         apple_mca_rate_t rate,
                                                         apple_mca_fmt_t fmt,
                                                         uint32_t slot_count,
                                                         uint32_t tx_slot_mask,
                                                         uint32_t rx_slot_mask) {
    if (!mca || (!mca->iop_audio_mode && !mca->mmio.write32) || cluster_id >= MCA_MAX_CLUSTERS) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (rate != MCA_RATE_48000 && rate != MCA_RATE_96000) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }
    if (fmt != MCA_FMT_S24_LE && fmt != MCA_FMT_S32_LE) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }
    if (slot_count == 0U || slot_count > 16U) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_mca_cluster_t *cl = &mca->clusters[cluster_id];
    if (cl->tx_running || cl->rx_running) {
        return APPLE_AUD_ERR_BUSY;
    }

    const uint32_t slot_width = 32U; /* 24-bit and 32-bit both carried in 32-bit TDM/I2S slots */
    const uint32_t bclk_hz = (uint32_t)rate * slot_count * slot_width;
    if (bclk_hz == 0U || bclk_hz > mca->mclk_parent_hz) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    /* Compute BCLK divider (REG_MCLK_CONF [11:8]) and FSYNC half-periods in BCLKs:
     *   - Total BCLKs per audio frame = slot_count * slot_width (e.g. 4*32 = 128 on J413)
     *   - On Apple Silicon (T8112/T6041), EL2 programs NCO0/NCO2 directly to bclk_hz
     *     (6.144 MHz for 48 kHz 4-ch speakers, 3.072 MHz for 48 kHz stereo HP), matching
     *     upstream Linux mca.c:740 `FIELD_PREP(MCLK_CONF_DIV, 0x1)`.
     */
    uint32_t mclk_div = 1U;
    uint32_t total_bclks = slot_count * slot_width;
    uint32_t hi_ticks = total_bclks / 2U;
    uint32_t lo_ticks = total_bclks - hi_ticks;

    uint32_t tx_nch = mca_popcount32(tx_slot_mask);
    if (tx_nch == 0U) {
        tx_nch = mca_popcount32(rx_slot_mask);
    }
    if (tx_nch == 0U) {
        tx_nch = 1U;
    } else if (tx_nch > 4U) {
        tx_nch = 4U;
    }
    uint32_t pad_bits = (fmt == MCA_FMT_S24_LE) ? 8U : 0U;
    uint32_t dma_adapter_val =
        ((tx_nch & 0x07U) << MCA_DMA_ADAPTER_NCHANS_SHIFT) |
        (2U << MCA_DMA_ADAPTER_RX_NCHANS_SHIFT) |
        (2U << MCA_DMA_ADAPTER_TX_NCHANS_SHIFT) |
        ((pad_bits & 0x1FU) << MCA_DMA_ADAPTER_RX_MSB_PAD_SHIFT) |
        (pad_bits & MCA_DMA_ADAPTER_TX_LSB_PAD_MASK);

    if (!mca->iop_audio_mode) {
        uint32_t base = mca_cluster_base(cluster_id);

        /* 1. Gate MCLK & SYNCGEN BEFORE touching REG_MCLK_CONF (writing MCLK_CONF while
         *    STATUS_MCLK_EN=1 triggers an asynchronous SError on Apple M2 silicon!).
         */
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_STATUS, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_STATUS, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_SYNCGEN_STATUS, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_STATUS, 0U);

        /* 2. Program MCLK divider (1 << 8) and SYNCGEN FSYNC high/low period (in BCLKs) */
        mca->mmio.write32(mca->mmio.ctx, base + MCA_MCLK_CONF,
                          (mclk_div << MCA_MCLK_CONF_DIV_SHIFT) & MCA_MCLK_CONF_DIV_MASK);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_SYNCGEN_MCLK_SEL, cluster_id + 1U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_SYNCGEN_HI_TICKS, hi_ticks - 1U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_SYNCGEN_LO_TICKS, lo_ticks - 1U);

        /* 3. Program TXA & RXA SERDES_CONF matching upstream Linux sound/soc/apple/mca.c
         *    for SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_IB_IF (BCLK_POL=0, BITSTART=1,
         *    mandatory UNK1|UNK2|UNK3, SYNC_SEL = cluster_id + 1).
         */
        uint32_t width_bits = (fmt == MCA_FMT_S24_LE)
                                  ? MCA_SERDES_CONF_WIDTH_24BIT
                                  : MCA_SERDES_CONF_WIDTH_32BIT;
        uint32_t serdes_conf = ((slot_count - 1U) & MCA_SERDES_CONF_NCHANS_MASK) |
                               width_bits |
                               MCA_SERDES_CONF_UNK1 |
                               MCA_SERDES_CONF_UNK2 |
                               MCA_SERDES_CONF_UNK3 |
                               (((cluster_id + 1U) & 0x07U) << MCA_SERDES_CONF_SYNC_SEL_SHIFT);

        /* 4. Program TXA (+0x300) and RXA (+0x200) SERDES registers */
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_CONF, serdes_conf);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_BITSTART, 1U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_SLOTMASK + 0x00U, 0xFFFFFFFFU);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_SLOTMASK + 0x04U, ~tx_slot_mask);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_SLOTMASK + 0x08U, 0xFFFFFFFFU);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_SLOTMASK + 0x0CU, ~tx_slot_mask);

        mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_CONF, serdes_conf);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_BITSTART, 1U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_SLOTMASK + 0x00U, 0xFFFFFFFFU);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_SLOTMASK + 0x04U, ~rx_slot_mask);

        /* 5. Program dedicated BAR5 DMA Adapter (0x238300000 + cl * 0x8000) */
        mca_dma_adapter_write32(mca, cluster_id, dma_adapter_val);

        /* 6. Route per-cluster port clock & data muxes */
        uint32_t clk_sel = ((cluster_id + 1U) & 0x0FU) << MCA_PORT_CLOCK_SEL_SHIFT;
        uint32_t dat_sel = MCA_PORT_DATA_SEL_TXA(cluster_id);
        mca_port_write32(mca, cl->port_id, MCA_PORT_CLOCK_SEL, clk_sel);
        mca_port_write32(mca, cl->port_id, MCA_PORT_DATA_SEL, dat_sel);
        if (mode == MCA_MODE_TDM_SPEAKER && !mca->clusters[1U].rx_running) {
            mca_port_write32(mca, 1U, MCA_PORT_CLOCK_SEL, clk_sel);
            mca_port_write32(mca, 1U, MCA_PORT_DATA_SEL, dat_sel);
        }

        /* Release SERDES resets (keep EN=0 until start_tx / start_rx) */
        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_STATUS, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_STATUS, 0U);
    } else if (!mca->el2_aop_audio) {
        /* M4 iop-audio-controller IPC path: fail closed if RTKit/IPC is uninitialized */
        if (!mca->iop || !mca->iop->initialized) {
            return APPLE_AUD_ERR_NOT_READY;
        }
        if (tx_slot_mask != 0U) {
            uint32_t sid = 0U;
            apple_aud_status_t st = mca_iop_stream_for_cluster(cluster_id, APPLE_IOP_DIR_TX, &sid);
            if (st != APPLE_AUD_OK) {
                return st;
            }
            uint32_t nch = mca_popcount32(tx_slot_mask);
            st = mca_iop_open_and_config(
                mca, sid, APPLE_IOP_DIR_TX, (uint32_t)rate, (uint32_t)fmt, nch, tx_slot_mask);
            if (st != APPLE_AUD_OK) {
                return st;
            }
        }
        if (rx_slot_mask != 0U && mode != MCA_MODE_TDM_SPEAKER) {
            uint32_t sid = 0U;
            apple_aud_status_t st = mca_iop_stream_for_cluster(cluster_id, APPLE_IOP_DIR_RX, &sid);
            if (st != APPLE_AUD_OK) {
                return st;
            }
            uint32_t nch = mca_popcount32(rx_slot_mask);
            st = mca_iop_open_and_config(
                mca, sid, APPLE_IOP_DIR_RX, (uint32_t)rate, (uint32_t)fmt, nch, rx_slot_mask);
            if (st != APPLE_AUD_OK) {
                return st;
            }
        }
    }

    cl->mode = mode;
    cl->sample_rate = rate;
    cl->sample_fmt = fmt;
    cl->slot_count = slot_count;
    cl->slot_width = slot_width;
    cl->tx_slot_mask = tx_slot_mask;
    cl->rx_slot_mask = rx_slot_mask;
    cl->bclk_hz = bclk_hz;
    cl->hi_ticks = hi_ticks;
    cl->lo_ticks = lo_ticks;
    cl->dma_adapter_val = dma_adapter_val;
    cl->configured = true;

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_mca_configure_speakers(apple_mca_t *mca,
                                                apple_mca_rate_t rate,
                                                apple_mca_fmt_t fmt) {
    if (!mca) {
        return APPLE_AUD_ERR_INVALID;
    }

    /*
     * Mac16,5 (T6041) & J415 (T8112 15"): 6 speaker amps on 8-slot TDM frame (active slots 0..5 = 0x3F)
     * J413    (T8112 13"):                4 speaker amps on 4-slot TDM frame (active slots 0..3 = 0x0F)
     */
    uint32_t spk_ch     = (mca->speaker_channels > 0U)
                              ? mca->speaker_channels
                              : apple_mca_get_speaker_topology(mca->soc, NULL, 0U);
    uint32_t slot_count = (spk_ch > 4U) ? 8U : 4U;
    uint32_t tx_mask    = (spk_ch > 4U) ? 0x3FU : 0x0FU;
    /* RX slots carry IV-sense feedback from speaker amps */
    uint32_t rx_mask    = tx_mask;

    return mca_configure_cluster_internal(mca,
                                          MCA_CLUSTER_SPEAKER,
                                          MCA_MODE_TDM_SPEAKER,
                                          rate,
                                          fmt,
                                          slot_count,
                                          tx_mask,
                                          rx_mask);
}

apple_aud_status_t apple_mca_configure_headphone(apple_mca_t *mca,
                                                 apple_mca_rate_t rate,
                                                 apple_mca_fmt_t fmt,
                                                 bool enable_rx_mic) {
    if (!mca) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t tx_mask = 0x03U; /* Stereo L/R I2S */
    uint32_t rx_mask = enable_rx_mic ? 0x03U : 0x00U;

    return mca_configure_cluster_internal(mca,
                                          MCA_CLUSTER_HEADPHONE,
                                          MCA_MODE_I2S_HEADPHONE,
                                          rate,
                                          fmt,
                                          2U,
                                          tx_mask,
                                          rx_mask);
}

apple_aud_status_t apple_mca_configure_dmic(apple_mca_t *mca,
                                            apple_mca_rate_t rate,
                                            apple_mca_fmt_t fmt,
                                            uint32_t num_mics) {
    if (!mca || num_mics == 0U || num_mics > APPLE_AUDIO_MAX_DMIC_CH) {
        return APPLE_AUD_ERR_INVALID;
    }

    /* Built-in MacBook 3-mic / stereo DMIC array runs RX-only on cluster 1 */
    uint32_t slot_count = (num_mics <= 2U) ? 2U : 4U;
    uint32_t rx_mask    = (1U << num_mics) - 1U;
    return mca_configure_cluster_internal(mca,
                                          MCA_CLUSTER_DMIC,
                                          MCA_MODE_PDM_DMIC,
                                          rate,
                                          fmt,
                                          slot_count,
                                          0U,
                                          rx_mask);
}

static void mca_update_clock_power(apple_mca_t *mca, apple_mca_cluster_t *cl) {
    uint32_t base = mca_cluster_base(cl->cluster_id);
    bool active = cl->tx_running || cl->rx_running;

    if (active) {
        mca->mmio.write32(mca->mmio.ctx, base + MCA_STATUS, MCA_STATUS_MCLK_EN);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_SYNCGEN_STATUS, MCA_SYNCGEN_STATUS_EN);

        uint32_t pen = MCA_PORT_ENABLES_CLOCKS;
        if (cl->tx_running) {
            pen |= MCA_PORT_ENABLES_TX_DATA;
        }
        if (cl->rx_running) {
            pen |= MCA_PORT_ENABLES_RX_DATA;
        }
        uint32_t clk_sel = ((cl->cluster_id + 1U) & 0x0FU) << MCA_PORT_CLOCK_SEL_SHIFT;
        uint32_t dat_sel = MCA_PORT_DATA_SEL_TXA(cl->cluster_id);
        mca_port_write32(mca, cl->port_id, MCA_PORT_CLOCK_SEL, clk_sel);
        mca_port_write32(mca, cl->port_id, MCA_PORT_DATA_SEL, dat_sel);
        mca_port_write32(mca, cl->port_id, MCA_PORT_ENABLES, pen);

        /* Dual-port speaker routing: drive Port 1 (Right speakers) alongside Port 0 (Left speakers) */
        if (cl->mode == MCA_MODE_TDM_SPEAKER && cl->tx_running && !mca->clusters[1U].rx_running) {
            mca_port_write32(mca, 1U, MCA_PORT_CLOCK_SEL, clk_sel);
            mca_port_write32(mca, 1U, MCA_PORT_DATA_SEL, dat_sel);
            mca_port_write32(mca, 1U, MCA_PORT_ENABLES,
                             MCA_PORT_ENABLES_CLOCKS | MCA_PORT_ENABLES_TX_DATA);
        }
    } else {
        mca_port_write32(mca, cl->port_id, MCA_PORT_ENABLES, 0U);
        if (cl->mode == MCA_MODE_TDM_SPEAKER && !mca->clusters[1U].rx_running) {
            mca_port_write32(mca, 1U, MCA_PORT_ENABLES, 0U);
        }
        mca->mmio.write32(mca->mmio.ctx, base + MCA_SYNCGEN_STATUS, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_STATUS, 0U);
    }
}

static void mca_modify32(const apple_mca_t *mca, uint32_t off, uint32_t mask, uint32_t val) {
    uint32_t cur = mca->mmio.read32(mca->mmio.ctx, off);
    mca->mmio.write32(mca->mmio.ctx, off, (cur & ~mask) | (val & mask));
}

apple_aud_status_t apple_mca_prepare_tx(apple_mca_t *mca, uint32_t cluster_id) {
    if (!mca || (!mca->iop_audio_mode && (!mca->mmio.read32 || !mca->mmio.write32)) ||
        cluster_id >= MCA_MAX_CLUSTERS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_mca_cluster_t *cl = &mca->clusters[cluster_id];
    if (!cl->configured) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (mca->iop_audio_mode) {
        if (mca->el2_aop_audio) {
            cl->tx_running = true;
            return APPLE_AUD_OK;
        }
        if (!mca->iop || !mca->iop->initialized) {
            return APPLE_AUD_ERR_NOT_READY;
        }
        uint32_t sid = 0U;
        apple_aud_status_t st = mca_iop_stream_for_cluster(cluster_id, APPLE_IOP_DIR_TX, &sid);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        if (mca->iop->streams[sid].state < APPLE_IOP_STREAM_CONFIGURED) {
            uint32_t nch = mca_popcount32(cl->tx_slot_mask);
            if (nch == 0U) {
                nch = 2U;
            }
            st = mca_iop_open_and_config(
                mca, sid, APPLE_IOP_DIR_TX,
                (uint32_t)cl->sample_rate, (uint32_t)cl->sample_fmt, nch, cl->tx_slot_mask);
            if (st != APPLE_AUD_OK) {
                return st;
            }
        }
        return APPLE_AUD_OK;
    }

    uint32_t base = mca_cluster_base(cluster_id);
    if (cl->dma_adapter_val != 0U) {
        /* Defense-in-depth: re-assert BAR5 MCA_DMA_ADAPTER_A(cluster_id) before starting TX
         * so channel/word packing (e.g. 0x00204040 for MCA2 headphones) always matches ADMAC. */
        mca_dma_adapter_write32(mca, cluster_id, cl->dma_adapter_val);
    }
    cl->tx_running = true;
    mca_update_clock_power(mca, cl);

    /* Exact upstream Linux mca_fe_early_trigger() SERDES reset sequence:
     *   SYNC_SEL: 0 -> 7 -> SERDES_STATUS_RST -> settle -> 0 -> (cl + 1) -> settle
     * MUST execute BEFORE starting ADMAC and BEFORE enabling SERDES_STATUS_EN!
     */
    mca_modify32(mca, base + MCA_TXA_CONF, MCA_SERDES_CONF_SYNC_SEL_MASK, 0U);
    mca_modify32(mca, base + MCA_TXA_CONF, MCA_SERDES_CONF_SYNC_SEL_MASK,
                 (7U << MCA_SERDES_CONF_SYNC_SEL_SHIFT));
    mca_modify32(mca, base + MCA_TXA_STATUS,
                 MCA_SERDES_STATUS_EN | MCA_SERDES_STATUS_RST,
                 MCA_SERDES_STATUS_RST);
    for (uint32_t poll = 0U; poll < 512U; ++poll) {
        if ((mca->mmio.read32(mca->mmio.ctx, base + MCA_TXA_STATUS) & MCA_SERDES_STATUS_RST) == 0U) {
            break;
        }
    }
    mca_modify32(mca, base + MCA_TXA_CONF, MCA_SERDES_CONF_SYNC_SEL_MASK, 0U);
    mca_modify32(mca, base + MCA_TXA_CONF, MCA_SERDES_CONF_SYNC_SEL_MASK,
                 (((cluster_id + 1U) & 0x07U) << MCA_SERDES_CONF_SYNC_SEL_SHIFT));
    for (uint32_t settle = 0U; settle < 64U; ++settle) {
        (void)mca->mmio.read32(mca->mmio.ctx, base + MCA_TXA_STATUS);
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_mca_enable_tx_serdes(apple_mca_t *mca, uint32_t cluster_id) {
    if (!mca || (!mca->iop_audio_mode && !mca->mmio.write32) || cluster_id >= MCA_MAX_CLUSTERS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_mca_cluster_t *cl = &mca->clusters[cluster_id];
    if (!cl->configured) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (mca->iop_audio_mode) {
        if (mca->el2_aop_audio) {
            cl->tx_running = true;
            return APPLE_AUD_OK;
        }
        if (!mca->iop || !mca->iop->initialized) {
            return APPLE_AUD_ERR_NOT_READY;
        }
        uint32_t sid = 0U;
        apple_aud_status_t st = mca_iop_stream_for_cluster(cluster_id, APPLE_IOP_DIR_TX, &sid);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        st = apple_audio_iop_start_stream(mca->iop, sid);
        if (st == APPLE_AUD_OK) {
            cl->tx_running = true;
        }
        return st;
    }
    uint32_t base = mca_cluster_base(cluster_id);
    mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_STATUS, MCA_SERDES_DIR_EN);
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_mca_start_tx(apple_mca_t *mca, uint32_t cluster_id) {
    apple_aud_status_t st = apple_mca_prepare_tx(mca, cluster_id);
    if (st != APPLE_AUD_OK) {
        return st;
    }
    return apple_mca_enable_tx_serdes(mca, cluster_id);
}

apple_aud_status_t apple_mca_stop_tx(apple_mca_t *mca, uint32_t cluster_id) {
    if (!mca || (!mca->iop_audio_mode && !mca->mmio.write32) || cluster_id >= MCA_MAX_CLUSTERS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_mca_cluster_t *cl = &mca->clusters[cluster_id];
    if (mca->iop_audio_mode) {
        cl->tx_running = false;
        if (mca->el2_aop_audio) {
            return APPLE_AUD_OK;
        }
        if (!mca->iop || !mca->iop->initialized) {
            return APPLE_AUD_ERR_NOT_READY;
        }
        uint32_t sid = 0U;
        apple_aud_status_t st = mca_iop_stream_for_cluster(cluster_id, APPLE_IOP_DIR_TX, &sid);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        return apple_audio_iop_stop_stream(mca->iop, sid);
    }
    uint32_t base = mca_cluster_base(cluster_id);

    mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_STATUS, 0U);
    cl->tx_running = false;
    mca_update_clock_power(mca, cl);
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_mca_start_rx(apple_mca_t *mca, uint32_t cluster_id) {
    if (!mca || (!mca->iop_audio_mode && !mca->mmio.write32) || cluster_id >= MCA_MAX_CLUSTERS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_mca_cluster_t *cl = &mca->clusters[cluster_id];
    if (!cl->configured) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (mca->iop_audio_mode) {
        if (mca->el2_aop_audio) {
            cl->rx_running = true;
            return APPLE_AUD_OK;
        }
        if (!mca->iop || !mca->iop->initialized) {
            return APPLE_AUD_ERR_NOT_READY;
        }
        uint32_t sid = 0U;
        apple_aud_status_t st = mca_iop_stream_for_cluster(cluster_id, APPLE_IOP_DIR_RX, &sid);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        if (mca->iop->streams[sid].state < APPLE_IOP_STREAM_CONFIGURED) {
            uint32_t nch = mca_popcount32(cl->rx_slot_mask);
            if (nch == 0U) {
                nch = 2U;
            }
            st = mca_iop_open_and_config(
                mca, sid, APPLE_IOP_DIR_RX,
                (uint32_t)cl->sample_rate, (uint32_t)cl->sample_fmt, nch, cl->rx_slot_mask);
            if (st != APPLE_AUD_OK) {
                return st;
            }
        }
        st = apple_audio_iop_start_stream(mca->iop, sid);
        if (st == APPLE_AUD_OK) {
            cl->rx_running = true;
        }
        return st;
    }

    uint32_t base = mca_cluster_base(cluster_id);
    cl->rx_running = true;
    mca_update_clock_power(mca, cl);
    mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_STATUS, MCA_SERDES_DIR_EN);
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_mca_stop_rx(apple_mca_t *mca, uint32_t cluster_id) {
    if (!mca || (!mca->iop_audio_mode && !mca->mmio.write32) || cluster_id >= MCA_MAX_CLUSTERS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_mca_cluster_t *cl = &mca->clusters[cluster_id];
    if (mca->iop_audio_mode) {
        cl->rx_running = false;
        if (mca->el2_aop_audio) {
            return APPLE_AUD_OK;
        }
        if (!mca->iop || !mca->iop->initialized) {
            return APPLE_AUD_ERR_NOT_READY;
        }
        uint32_t sid = 0U;
        apple_aud_status_t st = mca_iop_stream_for_cluster(cluster_id, APPLE_IOP_DIR_RX, &sid);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        return apple_audio_iop_stop_stream(mca->iop, sid);
    }
    uint32_t base = mca_cluster_base(cluster_id);

    mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_STATUS, 0U);
    cl->rx_running = false;
    mca_update_clock_power(mca, cl);
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_mca_shutdown(apple_mca_t *mca) {
    if (!mca || (!mca->iop_audio_mode && !mca->mmio.write32)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (mca->iop_audio_mode) {
        for (uint32_t i = 0; i < MCA_MAX_CLUSTERS; ++i) {
            mca->clusters[i].tx_running = false;
            mca->clusters[i].rx_running = false;
        }
        if (mca->iop != NULL && mca->iop->initialized) {
            return apple_audio_iop_shutdown(mca->iop);
        }
        return APPLE_AUD_OK;
    }

    for (uint32_t i = 0; i < MCA_MAX_CLUSTERS; ++i) {
        apple_mca_cluster_t *cl = &mca->clusters[i];
        uint32_t base = mca_cluster_base(i);

        mca->mmio.write32(mca->mmio.ctx, base + MCA_TXA_STATUS, MCA_SERDES_STATUS_RST);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_RXA_STATUS, MCA_SERDES_STATUS_RST);
        mca_port_write32(mca, cl->port_id, MCA_PORT_ENABLES, 0U);
        mca_port_write32(mca, cl->port_id, MCA_PORT_CLOCK_SEL, 0U);
        mca_port_write32(mca, cl->port_id, MCA_PORT_DATA_SEL, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_SYNCGEN_STATUS, 0U);
        mca->mmio.write32(mca->mmio.ctx, base + MCA_STATUS, 0U);

        cl->tx_running = false;
        cl->rx_running = false;
    }

    return APPLE_AUD_OK;
}
