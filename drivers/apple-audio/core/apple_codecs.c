/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Audio Codecs & Smart Speaker Amplifiers — Core Implementation
 */

#include "apple_codecs.h"
#include "apple_mca.h"

/* ==========================================================================
 * TI SN012776 / TAS2764 Smart Speaker Amp Array
 * ========================================================================== */

/* Exact live Mac14,2 (J413) ADT `bop-config` & upstream Linux tas2764.c
 * `sn012776_bop_presets[]` (24 bytes @ Page 0, 0x1D..0x34). */
static const uint8_t g_sn012776_bop_presets[SN012776_BOP_PRESET_COUNT] = {
    0x01U, 0x32U, 0x02U, 0x22U, 0x83U, 0x2DU, 0x80U, 0x02U,
    0x06U, 0x32U, 0x46U, 0x30U, 0x02U, 0x06U, 0x38U, 0x40U,
    0x30U, 0x02U, 0x06U, 0x3EU, 0x37U, 0x30U, 0xFFU, 0xE6U,
};

typedef struct {
    uint8_t page;
    uint8_t reg;
    uint8_t val;
} sn012776_paged_write_t;

/* Exact upstream Linux tas2764-quirks.h ENABLED_APPLE_QUIRKS (0x3F: indices 0..5):
 *   0: noise_gate_dis, 1: dmod_rst, 2: conv_vbat_pvdd_mode,
 *   3: unk_seq0 (page 0x01), 4: unk_seq1 (page 0x06), 5: unk_seq2 (page 0xFD).
 * Deliberately EXCLUDES bit 6 (p1:0x47 thermal_th1_dis) and bit 7 (p0:0x07 shutdown_dance)
 * so hardware thermal protection backstop always stays active! */
static const sn012776_paged_write_t g_sn012776_apple_quirks[] = {
    { 0x00U, SN012776_REG_NG_CFG0,   SN012776_QUIRK_NG_CFG0_VAL   }, /* 0x35 = 0xB0 */
    { 0x00U, SN012776_REG_DMOD_RST,  0x00U                        }, /* 0x76 = 0x00 */
    { 0x00U, SN012776_REG_CONV_MODE, SN012776_QUIRK_CONV_MODE_VAL }, /* 0x6B = 0x41 */
    { 0x01U, 0x33U,                  0x80U                        }, /* unk_seq0 */
    { 0x01U, 0x37U,                  0x3AU                        },
    { 0x06U, 0x14U,                  0x00U                        }, /* unk_seq1 */
    { 0x06U, 0x15U,                  0x13U                        },
    { 0x06U, 0x16U,                  0x52U                        },
    { 0x06U, 0x17U,                  0x00U                        },
    { 0x06U, 0x18U,                  0xE4U                        },
    { 0x06U, 0x19U,                  0x0CU                        },
    { 0x06U, 0x16U,                  0xAAU                        }, /* verbatim upstream */
    { 0x06U, 0x1BU,                  0x00U                        },
    { 0x06U, 0x1CU,                  0x12U                        },
    { 0x06U, 0x1DU,                  0xA0U                        },
    { 0x06U, 0x1EU,                  0xD8U                        },
    { 0x06U, 0x1FU,                  0x00U                        },
    { 0xFDU, 0x0DU,                  0x0DU                        }, /* unk_seq2 */
    { 0xFDU, 0x6CU,                  0x02U                        },
    { 0xFDU, 0x6DU,                  0x0FU                        },
    { 0xFDU, 0x0DU,                  0x00U                        },
};

static apple_aud_status_t sn_write(const apple_sn012776_array_t *arr,
                                   const apple_sn012776_amp_t *amp,
                                   uint8_t reg,
                                   uint8_t val) {
    return arr->i2c.write_reg(arr->i2c.ctx, amp->desc.i2c_bus, amp->desc.i2c_addr, reg, val);
}

static apple_aud_status_t sn_read(const apple_sn012776_array_t *arr,
                                  const apple_sn012776_amp_t *amp,
                                  uint8_t reg,
                                  uint8_t *val_out) {
    return arr->i2c.read_reg(arr->i2c.ctx, amp->desc.i2c_bus, amp->desc.i2c_addr, reg, val_out);
}

static apple_aud_status_t sn_update_bits(const apple_sn012776_array_t *arr,
                                         const apple_sn012776_amp_t *amp,
                                         uint8_t reg,
                                         uint8_t mask,
                                         uint8_t val) {
    uint8_t cur = 0U;
    apple_aud_status_t st = sn_read(arr, amp, reg, &cur);
    if (st != APPLE_AUD_OK) {
        return st;
    }
    uint8_t next = (uint8_t)((cur & (uint8_t)(~mask)) | (val & mask));
    return sn_write(arr, amp, reg, next);
}

apple_aud_status_t apple_sn012776_init_array(apple_sn012776_array_t *arr,
                                             apple_audio_soc_t soc,
                                             const apple_i2c_ops_t *i2c,
                                             uint32_t sample_rate_hz) {
    if (!arr || !i2c || !i2c->read_reg || !i2c->write_reg) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (sample_rate_hz != 48000U && sample_rate_hz != 96000U) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    apple_aud_memzero(arr, sizeof(*arr));
    arr->soc = soc;
    arr->i2c = *i2c;
    /* Safety invariant: remain emergency-muted until ALL amps finish init cleanly */
    arr->emergency_muted = true;

    apple_amp_board_desc_t descs[APPLE_AUDIO_MAX_SPEAKERS];
    arr->amp_count = apple_mca_get_speaker_topology(soc, descs, APPLE_AUDIO_MAX_SPEAKERS);

    /* Pre-populate descriptors and fail-safe muted state across ALL amps before
     * any I2C transaction so partial failure leaves every amp slot accounted for.
     */
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        arr->amps[i].desc = descs[i];
        arr->amps[i].pwr_ctrl = SN012776_PWR_MODE_MUTE;
        arr->amps[i].dvc_attenuation = SN012776_DVC_MUTE;
        arr->amps[i].muted = true;
        arr->amps[i].emergency_latched = true;
        arr->amps[i].initialized = false;
    }

    uint8_t rate_code = (sample_rate_hz == 96000U)
                            ? SN012776_TDM_CFG0_96KHZ
                            : SN012776_TDM_CFG0_48KHZ;

    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_sn012776_amp_t *amp = &arr->amps[i];

        /* Select Book 0, Page 0 */
        apple_aud_status_t st = sn_write(arr, amp, SN012776_REG_BOOK_SEL, 0x00U);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_PAGE_SEL, 0x00U);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }

        /* Software reset */
        st = sn_write(arr, amp, SN012776_REG_SW_RESET, 0x01U);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        if (arr->i2c.delay_us) {
            arr->i2c.delay_us(arr->i2c.ctx, 2000U);
        }

        /* Read revision ID (0x7D; 0x30 on real M2 J413 SN012776 silicon) */
        st = sn_read(arr, amp, SN012776_REG_REV_ID, &amp->rev_id);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }

        /* Safety clamps FIRST after SW_RESET (reset leaves CHNL_0 at +21 dBV & DVC at 0 dB):
         * keep amp strictly MUTED (BOP_SRC=1) with DVC muted and board-capped analog gain! */
        st = sn_write(arr, amp, SN012776_REG_PWR_CTRL, SN012776_PWR_MODE_MUTE);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_DVC, SN012776_DVC_MUTE);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        amp->gain_step = amp->desc.max_gain_step;
        uint8_t pb_cfg1 = (uint8_t)((amp->gain_step & 0x1FU) << 1);
        /* Read-modify-write PB_CFG1 (0x03) AMP_LEVEL[5:1] (mask 0x3E) so factory
         * CDS_MODE[7:6] and bit 0 are preserved instead of clobbered. */
        st = sn_update_bits(arr, amp, SN012776_REG_PB_CFG1, 0x3EU, pb_cfg1);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }

        /* Apply ALL 6 upstream Apple SN012776 hardware quirks (ENABLED_APPLE_QUIRKS = 0x3F:
         * pages 0x00, 0x01, 0x06, 0xFD), then return cleanly to Page 0x00 BEFORE writing
         * Page 0 BOP_CFG0..23 and TDM registers. */
        uint8_t cur_page = 0x00U;
        size_t quirk_count = sizeof(g_sn012776_apple_quirks) / sizeof(g_sn012776_apple_quirks[0]);
        for (size_t q = 0U; q < quirk_count; ++q) {
            if (g_sn012776_apple_quirks[q].page != cur_page) {
                st = sn_write(arr, amp, SN012776_REG_PAGE_SEL, g_sn012776_apple_quirks[q].page);
                if (st != APPLE_AUD_OK) {
                    goto fail_safe_mute;
                }
                cur_page = g_sn012776_apple_quirks[q].page;
            }
            st = sn_write(arr, amp, g_sn012776_apple_quirks[q].reg, g_sn012776_apple_quirks[q].val);
            if (st != APPLE_AUD_OK) {
                goto fail_safe_mute;
            }
        }
        if (cur_page != 0x00U) {
            st = sn_write(arr, amp, SN012776_REG_PAGE_SEL, 0x00U);
            if (st != APPLE_AUD_OK) {
                goto fail_safe_mute;
            }
        }

        /* Hardware DC-block / tweeter protection HPF & transient over-current retry
         * (upstream Linux macaudio.c: 800 Hz HW HPF on tweeters, 2 Hz DC-block on woofers).
         * Read-modify-write preserves silicon factory bits (e.g. DC_BLK0 bit 6 = 0x40 ->
         * 0x41 on woofers matching live Mac14,2 ADT amp-dcblocker-config, 0x46 on tweeters). */
        uint8_t dc_blk0 = (amp->desc.role == APPLE_SPK_ROLE_TWEETER)
                              ? SN012776_DC_BLK0_HPF_800HZ
                              : SN012776_DC_BLK0_HPF_2HZ;
        st = sn_update_bits(arr, amp, SN012776_REG_DC_BLK0, 0x07U, dc_blk0);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_update_bits(arr, amp, SN012776_REG_MISC_CFG1,
                            SN012776_MISC_CFG1_OCE_RETRY,
                            SN012776_MISC_CFG1_OCE_RETRY);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }

        /* Configure real TI TAS2764 TDM_CFG0..4 (Page 0: 0x08, 0x09, 0x0A, 0x0C, 0x0D):
         *   - TDM_CFG0 (0x08): 48 kHz (0x08) or 96 kHz (0x0A), low-to-high FSYNC (IB_IF)
         *   - TDM_CFG1 (0x09): 1-BCLK RX offset + falling BCLK edge (0x03, matches MCA IB_IF)
         *   - TDM_CFG2 (0x0A): SCFG=Mono-L (0x10) | RXW=32-bit (0x0C) | RXS=32-bit (0x02) = 0x1E
         *   - TDM_CFG3 (0x0C): RX_SLOT_R [7:4] = slot, RX_SLOT_L [3:0] = slot
         *   - TDM_CFG4 (0x0D): TX_EDGE = rising (0x00)
         */
        uint8_t slot = (uint8_t)(amp->desc.tdm_slot & 0x0FU);
        uint8_t tdm_cfg3 = (uint8_t)((slot << 4) | slot);
        st = sn_write(arr, amp, SN012776_REG_TDM_CFG0, rate_code);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_TDM_CFG1, SN012776_TDM_CFG1_I2S_IB);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        uint8_t tdm_cfg2 = apple_audio_soc_is_m4(soc)
                               ? SN012776_TDM_CFG2_24BIT_MONO
                               : SN012776_TDM_CFG2_32BIT_MONO;
        st = sn_write(arr, amp, SN012776_REG_TDM_CFG2, tdm_cfg2);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_TDM_CFG3, tdm_cfg3);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_TDM_CFG4, 0x00U);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }

        /* Keep IV-sense SDOUT TX disabled (0x00) to avoid multi-amp SDOUT bus contention.
         * Leave LIM_CFG0 (0x1B) at its clean SW_RESET factory default (upstream tas2764.c
         * NEVER writes 0x05 to 0x1B — forcing LIM_EN=1 with default threshold caused bass
         * transient pumping/distortion!), and load Apple's full 24-byte BOP preset table
         * (0x1D..0x34) verified verbatim against live Mac14,2 ADT `bop-config`. */
        st = sn_write(arr, amp, SN012776_REG_TDM_CFG5, 0x00U);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_TDM_CFG6, 0x00U);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        for (uint32_t b_idx = 0U; b_idx < SN012776_BOP_PRESET_COUNT; ++b_idx) {
            st = sn_write(arr, amp, (uint8_t)(SN012776_REG_BOP_CFG0 + b_idx),
                          g_sn012776_bop_presets[b_idx]);
            if (st != APPLE_AUD_OK) {
                goto fail_safe_mute;
            }
        }

        /* Unmask critical safety fault interrupts (real addresses 0x3B / 0x3C) */
        st = sn_write(arr, amp, SN012776_REG_INT_MASK0, 0x00U);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_INT_MASK1, 0x00U);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }

        /* Clear any power-on fault latches (clear-on-read at 0x49/0x4A + IRQZ_CLR in 0x5C) */
        uint8_t ltch_clr = 0U;
        st = sn_read(arr, amp, SN012776_REG_INT_LTCH0, &ltch_clr);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_read(arr, amp, SN012776_REG_INT_LTCH1, &ltch_clr);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_INT_CLK_CFG,
                      (uint8_t)(SN012776_INT_CLK_CFG_DEFAULT | SN012776_INT_CLK_CFG_IRQZ_CLR));
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }
        st = sn_write(arr, amp, SN012776_REG_INT_CLK_CFG, SN012776_INT_CLK_CFG_DEFAULT);
        if (st != APPLE_AUD_OK) {
            goto fail_safe_mute;
        }

        amp->pwr_ctrl = SN012776_PWR_MODE_MUTE;
        amp->dvc_attenuation = SN012776_DVC_MUTE;
        amp->muted = true;
        amp->emergency_latched = false;
        amp->initialized = true;
        continue;

    fail_safe_mute:
        /* I2C failure failsafe: keep array emergency-muted & best-effort mute all amps */
        (void)apple_sn012776_emergency_mute_all(arr);
        return st;
    }

    arr->emergency_muted = false;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_sn012776_soft_start(apple_sn012776_array_t *arr,
                                             uint8_t target_dvc_atten) {
    if (!arr || arr->amp_count == 0U || !arr->i2c.write_reg) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (arr->emergency_muted) {
        /* Refuse to unmute while safety emergency latch is engaged */
        return APPLE_AUD_ERR_SAFETY_TRIP;
    }

    /* Validate ALL amps are initialized BEFORE unmuting any amp */
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        if (!arr->amps[i].initialized || arr->amps[i].emergency_latched) {
            return APPLE_AUD_ERR_NOT_READY;
        }
    }

    if (target_dvc_atten > SN012776_DVC_MUTE) {
        target_dvc_atten = SN012776_DVC_MUTE;
    }

    /* Step 1: Clear stale idle latches, set initial soft-start attenuation (-24 dB) & activate */
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_sn012776_amp_t *amp = &arr->amps[i];
        if (arr->i2c.read_reg) {
            uint8_t ltch_clr = 0U;
            (void)sn_read(arr, amp, SN012776_REG_INT_LTCH0, &ltch_clr);
            (void)sn_read(arr, amp, SN012776_REG_INT_LTCH1, &ltch_clr);
        }
        uint8_t start_dvc = (target_dvc_atten > SN012776_DVC_SAFE_START)
                                ? target_dvc_atten
                                : SN012776_DVC_SAFE_START;
        apple_aud_status_t st = sn_write(arr, amp, SN012776_REG_DVC, start_dvc);
        if (st != APPLE_AUD_OK) {
            (void)apple_sn012776_emergency_mute_all(arr);
            return st;
        }
        uint8_t active_pwr = (uint8_t)(SN012776_PWR_MODE_ACTIVE | SN012776_PWR_IVSENSE_EN);
        st = sn_write(arr, amp, SN012776_REG_PWR_CTRL, active_pwr);
        if (st != APPLE_AUD_OK) {
            (void)apple_sn012776_emergency_mute_all(arr);
            return st;
        }
        amp->pwr_ctrl = active_pwr;
        amp->dvc_attenuation = start_dvc;
        amp->muted = false;
    }

    /* Step 2: Ramp DVC smoothly in 2 dB (4-code) increments to target attenuation (zero pop) */
    for (uint32_t step = 0; step < 64U; ++step) {
        bool any_ramping = false;
        for (uint32_t i = 0; i < arr->amp_count; ++i) {
            apple_sn012776_amp_t *amp = &arr->amps[i];
            if (amp->dvc_attenuation > target_dvc_atten) {
                uint8_t diff = (uint8_t)(amp->dvc_attenuation - target_dvc_atten);
                uint8_t next = (diff > 4U)
                                   ? (uint8_t)(amp->dvc_attenuation - 4U)
                                   : target_dvc_atten;
                apple_aud_status_t st = sn_write(arr, amp, SN012776_REG_DVC, next);
                if (st != APPLE_AUD_OK) {
                    (void)apple_sn012776_emergency_mute_all(arr);
                    return st;
                }
                amp->dvc_attenuation = next;
                if (next > target_dvc_atten) {
                    any_ramping = true;
                }
            }
        }
        if (arr->i2c.delay_us && any_ramping) {
            arr->i2c.delay_us(arr->i2c.ctx, 500U);
        }
        if (!any_ramping) {
            break;
        }
    }

    return APPLE_AUD_OK;
}

static apple_aud_status_t sn012776_ramp_to_mute_and_mode(apple_sn012776_array_t *arr,
                                                         uint8_t target_pwr_mode) {
    if (!arr) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (arr->amp_count == 0U || !arr->i2c.write_reg) {
        return APPLE_AUD_OK;
    }

    apple_aud_status_t first_err = APPLE_AUD_OK;

    /* Smoothly ramp digital attenuation down to mute (increasing DVC code) to prevent pops */
    for (uint32_t step = 0; step < 32U; ++step) {
        bool any_ramping = false;
        for (uint32_t i = 0; i < arr->amp_count; ++i) {
            apple_sn012776_amp_t *amp = &arr->amps[i];
            if (!amp->initialized || amp->dvc_attenuation >= SN012776_DVC_MUTE) {
                continue;
            }
            uint8_t rem = (uint8_t)(SN012776_DVC_MUTE - amp->dvc_attenuation);
            uint8_t next = (rem > 8U)
                               ? (uint8_t)(amp->dvc_attenuation + 8U)
                               : SN012776_DVC_MUTE;
            apple_aud_status_t st = sn_write(arr, amp, SN012776_REG_DVC, next);
            if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) {
                first_err = st;
            }
            amp->dvc_attenuation = next;
            if (next < SN012776_DVC_MUTE) {
                any_ramping = true;
            }
        }
        if (arr->i2c.delay_us && any_ramping) {
            arr->i2c.delay_us(arr->i2c.ctx, 250U);
        }
        if (!any_ramping) {
            break;
        }
    }

    /* Finalize DVC mute & transition output stage to requested power mode */
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_sn012776_amp_t *amp = &arr->amps[i];
        amp->muted = true;
        amp->pwr_ctrl = target_pwr_mode;
        amp->dvc_attenuation = SN012776_DVC_MUTE;
        if (!amp->initialized) {
            continue;
        }
        apple_aud_status_t st1 = sn_write(arr, amp, SN012776_REG_DVC, SN012776_DVC_MUTE);
        apple_aud_status_t st2 = sn_write(arr, amp, SN012776_REG_PWR_CTRL, target_pwr_mode);
        if (first_err == APPLE_AUD_OK) {
            first_err = (st1 != APPLE_AUD_OK) ? st1 : st2;
        }
    }

    return first_err;
}

apple_aud_status_t apple_sn012776_soft_mute_all(apple_sn012776_array_t *arr) {
    return sn012776_ramp_to_mute_and_mode(arr, SN012776_PWR_MODE_MUTE);
}

apple_aud_status_t apple_sn012776_shutdown_all(apple_sn012776_array_t *arr) {
    return sn012776_ramp_to_mute_and_mode(arr, SN012776_PWR_MODE_SHUTDOWN);
}

apple_aud_status_t apple_sn012776_set_gain_capped(apple_sn012776_array_t *arr,
                                                  uint32_t amp_idx,
                                                  uint8_t requested_gain_step,
                                                  uint8_t *applied_gain_out) {
    if (!arr || amp_idx >= arr->amp_count) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_sn012776_amp_t *amp = &arr->amps[amp_idx];
    if (!amp->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    /* Hardware-safety gain clamp: NEVER allow software to exceed speaker amp max_gain_step */
    uint8_t clamped = (requested_gain_step > amp->desc.max_gain_step)
                          ? amp->desc.max_gain_step
                          : requested_gain_step;
    uint8_t pb_cfg1 = (uint8_t)((clamped & 0x1FU) << 1);
    apple_aud_status_t st = sn_update_bits(arr, amp, SN012776_REG_PB_CFG1, 0x3EU, pb_cfg1);
    if (st != APPLE_AUD_OK) {
        return st;
    }

    amp->gain_step = clamped;
    if (applied_gain_out) {
        *applied_gain_out = clamped;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_sn012776_read_telemetry(apple_sn012776_array_t *arr,
                                                 uint32_t amp_idx,
                                                 apple_sn012776_telemetry_t *out) {
    if (!arr || amp_idx >= arr->amp_count) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_sn012776_amp_t *amp = &arr->amps[amp_idx];
    if (!amp->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    uint8_t raw_temp = 0U, raw_vbat = 0U, raw_pvdd = 0U;
    uint8_t ltch0 = 0U, ltch1 = 0U;
    apple_aud_status_t st;

    st = sn_read(arr, amp, SN012776_REG_TEMP_MSB, &raw_temp);
    if (st != APPLE_AUD_OK) return st;
    st = sn_read(arr, amp, SN012776_REG_VBAT_MSB, &raw_vbat);
    if (st != APPLE_AUD_OK) return st;
    st = sn_read(arr, amp, SN012776_REG_PVDD_MSB, &raw_pvdd);
    if (st != APPLE_AUD_OK) return st;
    st = sn_read(arr, amp, SN012776_REG_INT_LTCH0, &ltch0);
    if (st != APPLE_AUD_OK) return st;
    st = sn_read(arr, amp, SN012776_REG_INT_LTCH1, &ltch1);
    if (st != APPLE_AUD_OK) return st;

    /* Real TI TAS2764 / SN012776 SAR ADC scaling (Book 0 Page 0):
     *   TEMP     (0x56): 1 deg C/LSB with -93 deg C offset (temp_C = raw_temp - 93).
     *     e.g. 25 deg C -> 118, 35 deg C -> 128, 95 deg C -> 188.
     *     If raw_temp == 0 or 0xFF while amp is muted/shutdown (SAR ADC off), report
     *     ambient 25 deg C; when ACTIVE, decode raw_temp verbatim so real over-temp
     *     always trips fail-closed!
     *   VBAT_MSB (0x52): VBAT1S_CNV[11:4] -> V = (raw << 4)/128 = raw * 125 mV.
     *   PVDD_MSB (0x54): PVDD_CNV[11:4]   -> V = (raw << 4)/128 = raw * 125 mV.
     */
    bool amp_active = ((amp->pwr_ctrl & 0x03U) == (SN012776_PWR_MODE_ACTIVE & 0x03U)) && !amp->muted;
    int32_t die_temp_mc;
    if ((raw_temp == 0U || raw_temp == 0xFFU) && !amp_active) {
        die_temp_mc = SN012776_TEMP_AMBIENT_MC;
    } else {
        die_temp_mc = ((int32_t)raw_temp - SN012776_TEMP_MSB_OFFSET_C) * 1000;
        if (die_temp_mc < SN012776_TEMP_MIN_VALID_MC) {
            die_temp_mc = SN012776_TEMP_MIN_VALID_MC;
        }
    }

    apple_sn012776_telemetry_t t;
    t.die_temp_mc  = die_temp_mc;
    t.vbat_mv      = (uint32_t)raw_vbat * 125U;
    t.v_rms_mv     = (uint32_t)raw_pvdd * 125U;
    t.i_rms_ma     = 0U;
    t.fault_latch0 = ltch0;
    t.fault_latch1 = ltch1;

    amp->last_telemetry = t;
    if (out) {
        *out = t;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_sn012776_poll_all_faults(apple_sn012776_array_t *arr,
                                                  uint32_t *fault_amp_mask_out,
                                                  uint8_t *combined_fault_flags_out) {
    if (!arr || arr->amp_count == 0U) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t amp_mask = 0U;
    uint8_t combined = 0U;

    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_sn012776_telemetry_t tel;
        apple_aud_status_t st = apple_sn012776_read_telemetry(arr, i, &tel);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        /* Distinguish real hardware safety faults (OVER_TEMP | OVER_CURR | BROWNOUT | VBAT_OV)
         * from benign idle TDM CLK_ERR (bit 2) and non-fatal transient peak CLIP (bit 3).
         * Transient clipping is handled by the Q31 limiter/soft foldback and must NEVER
         * permanently hard-mute speakers!
         */
        uint8_t mask = (uint8_t)SN012776_FAULT_SAFETY_MASK;
        uint8_t flags = (uint8_t)(tel.fault_latch0 & mask);
        if (tel.die_temp_mc >= SN012776_SAFE_DIE_TEMP_MAX_MC) {
            flags |= SN012776_FAULT_OVER_TEMP;
        }
        if (flags != 0U) {
            amp_mask |= (1U << i);
            combined |= flags;
        }
    }

    if (fault_amp_mask_out) {
        *fault_amp_mask_out = amp_mask;
    }
    if (combined_fault_flags_out) {
        *combined_fault_flags_out = combined;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_sn012776_clear_latches(apple_sn012776_array_t *arr,
                                                uint32_t amp_idx) {
    if (!arr || amp_idx >= arr->amp_count) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_sn012776_amp_t *amp = &arr->amps[amp_idx];
    if (!amp->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    /* On real TAS2764 / SN012776 silicon, INT_LTCH0 (0x49) & INT_LTCH1 (0x4A) are
     * clear-on-read; pulse IRQZ_CLR in INT_CLK_CFG (0x5C) to de-assert IRQZ.
     */
    apple_aud_status_t st = APPLE_AUD_OK;
    if (arr->i2c.read_reg) {
        uint8_t ltch_clr = 0U;
        st = sn_read(arr, amp, SN012776_REG_INT_LTCH0, &ltch_clr);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        st = sn_read(arr, amp, SN012776_REG_INT_LTCH1, &ltch_clr);
        if (st != APPLE_AUD_OK) {
            return st;
        }
    }
    st = sn_write(arr, amp, SN012776_REG_INT_CLK_CFG,
                  (uint8_t)(SN012776_INT_CLK_CFG_DEFAULT | SN012776_INT_CLK_CFG_IRQZ_CLR));
    if (st != APPLE_AUD_OK) {
        return st;
    }
    st = sn_write(arr, amp, SN012776_REG_INT_CLK_CFG, SN012776_INT_CLK_CFG_DEFAULT);
    if (st != APPLE_AUD_OK) {
        return st;
    }
    amp->last_telemetry.fault_latch0 = 0U;
    amp->last_telemetry.fault_latch1 = 0U;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_sn012776_emergency_mute_all(apple_sn012776_array_t *arr) {
    if (!arr) {
        return APPLE_AUD_ERR_INVALID;
    }

    arr->emergency_muted = true;
    apple_aud_status_t first_err = APPLE_AUD_OK;

    /* Always attempt to mute EVERY amp even if one I2C transaction fails */
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_sn012776_amp_t *amp = &arr->amps[i];
        amp->muted = true;
        amp->emergency_latched = true;
        amp->pwr_ctrl = SN012776_PWR_MODE_MUTE;
        amp->dvc_attenuation = SN012776_DVC_MUTE;

        if (!arr->i2c.write_reg || !amp->initialized) {
            continue;
        }
        apple_aud_status_t st1 = sn_write(arr, amp, SN012776_REG_DVC, SN012776_DVC_MUTE);
        apple_aud_status_t st2 = sn_write(arr, amp, SN012776_REG_PWR_CTRL, SN012776_PWR_MODE_MUTE);
        if (first_err == APPLE_AUD_OK) {
            first_err = (st1 != APPLE_AUD_OK) ? st1 : st2;
        }
    }

    return first_err;
}

apple_aud_status_t apple_sn012776_read_pwr_ctrl(const apple_sn012776_array_t *arr,
                                                uint32_t amp_idx,
                                                uint8_t *pwr_out) {
    if (!arr || !pwr_out || amp_idx >= arr->amp_count) {
        return APPLE_AUD_ERR_INVALID;
    }
    const apple_sn012776_amp_t *amp = &arr->amps[amp_idx];
    if (!amp->initialized) {
        *pwr_out = 0xFFU;
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (arr->i2c.read_reg) {
        uint8_t raw = 0U;
        apple_aud_status_t st = sn_read(arr, amp, SN012776_REG_PWR_CTRL, &raw);
        if (st == APPLE_AUD_OK) {
            *pwr_out = raw;
            return APPLE_AUD_OK;
        }
    }
    *pwr_out = amp->pwr_ctrl;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_sn012776_clear_emergency(apple_sn012776_array_t *arr) {
    if (!arr) {
        return APPLE_AUD_ERR_INVALID;
    }
    arr->emergency_muted = false;
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        arr->amps[i].emergency_latched = false;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_sn012776_clear_emergency_mute(apple_sn012776_array_t *arr) {
    if (!arr || arr->amp_count == 0U || !arr->i2c.read_reg || !arr->i2c.write_reg) {
        return APPLE_AUD_ERR_INVALID;
    }
    /* Never clear emergency mute if ANY amp is uninitialized (fail-closed invariant) */
    for (uint32_t i = 0U; i < arr->amp_count; ++i) {
        if (!arr->amps[i].initialized) {
            arr->emergency_muted = true;
            return APPLE_AUD_ERR_NOT_READY;
        }
    }
    /* Clear historical fault latches on every amp, then re-read live status & die temp */
    for (uint32_t i = 0U; i < arr->amp_count; ++i) {
        apple_aud_status_t st = apple_sn012776_clear_latches(arr, i);
        if (st != APPLE_AUD_OK) {
            return st;
        }
    }
    const int32_t cool_die_limit_mc = SN012776_SAFE_DIE_TEMP_MAX_MC - 10000; /* 85.0 C hysteresis */
    uint32_t fault_mask = 0U;
    uint8_t combined_flags = 0U;
    apple_aud_status_t poll_st = apple_sn012776_poll_all_faults(arr, &fault_mask, &combined_flags);
    if (poll_st != APPLE_AUD_OK) {
        return poll_st;
    }
    if (fault_mask != 0U) {
        arr->emergency_muted = true;
        return APPLE_AUD_ERR_SAFETY_TRIP;
    }
    for (uint32_t i = 0U; i < arr->amp_count; ++i) {
        if (arr->amps[i].last_telemetry.die_temp_mc >= cool_die_limit_mc) {
            arr->emergency_muted = true;
            return APPLE_AUD_ERR_SAFETY_TRIP;
        }
    }
    /* Keep amps safely muted (DVC=MUTE, PWR=MUTE) until soft_start ramps back up */
    arr->emergency_muted = false;
    for (uint32_t i = 0U; i < arr->amp_count; ++i) {
        arr->amps[i].emergency_latched = false;
    }
    return APPLE_AUD_OK;
}

/* ==========================================================================
 * TI TAS5770L Smart Speaker Amplifier Array
 * ========================================================================== */

static apple_aud_status_t tas5770l_write(const apple_tas5770l_array_t *arr,
                                         const apple_tas5770l_amp_t *amp,
                                         uint8_t reg,
                                         uint8_t val) {
    return arr->i2c.write_reg(arr->i2c.ctx, amp->desc.i2c_bus, amp->desc.i2c_addr, reg, val);
}

static apple_aud_status_t tas5770l_read(const apple_tas5770l_array_t *arr,
                                        const apple_tas5770l_amp_t *amp,
                                        uint8_t reg,
                                        uint8_t *val_out) {
    return arr->i2c.read_reg(arr->i2c.ctx, amp->desc.i2c_bus, amp->desc.i2c_addr, reg, val_out);
}

apple_aud_status_t apple_tas5770l_init_array(apple_tas5770l_array_t *arr,
                                             apple_audio_soc_t soc,
                                             const apple_i2c_ops_t *i2c,
                                             uint32_t sample_rate_hz) {
    if (!arr || !i2c || !i2c->read_reg || !i2c->write_reg) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (sample_rate_hz != 48000U && sample_rate_hz != 96000U) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    apple_aud_memzero(arr, sizeof(*arr));
    arr->soc = soc;
    arr->i2c = *i2c;
    arr->emergency_muted = true;

    apple_amp_board_desc_t descs[APPLE_AUDIO_MAX_SPEAKERS];
    arr->amp_count = apple_mca_get_speaker_topology(soc, descs, APPLE_AUDIO_MAX_SPEAKERS);

    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        arr->amps[i].desc              = descs[i];
        arr->amps[i].pwr_ctrl          = TAS5770L_PWR_MODE_MUTE;
        arr->amps[i].dvc_attenuation   = TAS5770L_DVC_MUTE;
        arr->amps[i].muted             = true;
        arr->amps[i].emergency_latched = true;
        arr->amps[i].initialized       = false;
    }

    uint8_t rate_code = (sample_rate_hz == 96000U)
                            ? TAS5770L_TDM_CFG0_96KHZ
                            : TAS5770L_TDM_CFG0_48KHZ;

    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_tas5770l_amp_t *amp = &arr->amps[i];

        apple_aud_status_t st = tas5770l_write(arr, amp, TAS5770L_REG_BOOK_SEL, 0x00U);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;
        st = tas5770l_write(arr, amp, TAS5770L_REG_PAGE_SEL, 0x00U);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;

        st = tas5770l_write(arr, amp, TAS5770L_REG_SW_RESET, 0x01U);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;
        if (arr->i2c.delay_us) {
            arr->i2c.delay_us(arr->i2c.ctx, 2000U);
        }

        st = tas5770l_read(arr, amp, TAS5770L_REG_REV_ID, &amp->rev_id);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;

        /* Safety clamps FIRST after SW_RESET: mute + max gain cap */
        st = tas5770l_write(arr, amp, TAS5770L_REG_PWR_CTRL, TAS5770L_PWR_MODE_MUTE);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;
        st = tas5770l_write(arr, amp, TAS5770L_REG_DVC, TAS5770L_DVC_MUTE);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;

        amp->gain_step = amp->desc.max_gain_step;
        uint8_t pb_cfg1 = (uint8_t)((amp->gain_step & 0x1FU) << 1);
        st = tas5770l_write(arr, amp, TAS5770L_REG_PB_CFG1, pb_cfg1);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;

        uint8_t slot = (uint8_t)(amp->desc.tdm_slot & 0x0FU);
        uint8_t tdm_cfg3 = (uint8_t)((slot << 4) | slot);
        st = tas5770l_write(arr, amp, TAS5770L_REG_TDM_CFG0, rate_code);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;
        st = tas5770l_write(arr, amp, TAS5770L_REG_TDM_CFG1, TAS5770L_TDM_CFG1_I2S_IB);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;
        st = tas5770l_write(arr, amp, TAS5770L_REG_TDM_CFG2, TAS5770L_TDM_CFG2_32BIT_MONO);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;
        st = tas5770l_write(arr, amp, TAS5770L_REG_TDM_CFG3, tdm_cfg3);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;

        st = tas5770l_write(arr, amp, TAS5770L_REG_INT_MASK0, 0x00U);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;
        st = tas5770l_write(arr, amp, TAS5770L_REG_INT_MASK1, 0x00U);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;

        uint8_t ltch_clr = 0U;
        st = tas5770l_read(arr, amp, TAS5770L_REG_INT_LTCH0, &ltch_clr);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;
        st = tas5770l_read(arr, amp, TAS5770L_REG_INT_LTCH1, &ltch_clr);
        if (st != APPLE_AUD_OK) goto fail_safe_mute;

        amp->pwr_ctrl          = TAS5770L_PWR_MODE_MUTE;
        amp->dvc_attenuation   = TAS5770L_DVC_MUTE;
        amp->muted             = true;
        amp->emergency_latched = false;
        amp->initialized       = true;
        continue;

    fail_safe_mute:
        (void)apple_tas5770l_emergency_mute_all(arr);
        return st;
    }

    arr->emergency_muted = false;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_tas5770l_soft_start(apple_tas5770l_array_t *arr,
                                             uint8_t target_dvc_atten) {
    if (!arr || arr->amp_count == 0U || !arr->i2c.write_reg) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (arr->emergency_muted) {
        return APPLE_AUD_ERR_SAFETY_TRIP;
    }
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        if (!arr->amps[i].initialized || arr->amps[i].emergency_latched) {
            return APPLE_AUD_ERR_NOT_READY;
        }
    }
    if (target_dvc_atten > TAS5770L_DVC_MUTE) {
        target_dvc_atten = TAS5770L_DVC_MUTE;
    }

    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_tas5770l_amp_t *amp = &arr->amps[i];
        if (arr->i2c.read_reg) {
            uint8_t ltch_clr = 0U;
            (void)tas5770l_read(arr, amp, TAS5770L_REG_INT_LTCH0, &ltch_clr);
            (void)tas5770l_read(arr, amp, TAS5770L_REG_INT_LTCH1, &ltch_clr);
        }
        uint8_t start_dvc = (target_dvc_atten > TAS5770L_DVC_SAFE_START)
                                ? target_dvc_atten
                                : TAS5770L_DVC_SAFE_START;
        apple_aud_status_t st = tas5770l_write(arr, amp, TAS5770L_REG_DVC, start_dvc);
        if (st != APPLE_AUD_OK) {
            (void)apple_tas5770l_emergency_mute_all(arr);
            return st;
        }
        st = tas5770l_write(arr, amp, TAS5770L_REG_PWR_CTRL, TAS5770L_PWR_MODE_ACTIVE);
        if (st != APPLE_AUD_OK) {
            (void)apple_tas5770l_emergency_mute_all(arr);
            return st;
        }
        amp->pwr_ctrl        = TAS5770L_PWR_MODE_ACTIVE;
        amp->dvc_attenuation = start_dvc;
        amp->muted           = false;
    }

    for (uint32_t step = 0; step < 64U; ++step) {
        bool any_ramping = false;
        for (uint32_t i = 0; i < arr->amp_count; ++i) {
            apple_tas5770l_amp_t *amp = &arr->amps[i];
            if (amp->dvc_attenuation > target_dvc_atten) {
                uint8_t diff = (uint8_t)(amp->dvc_attenuation - target_dvc_atten);
                uint8_t next = (diff > 4U)
                                   ? (uint8_t)(amp->dvc_attenuation - 4U)
                                   : target_dvc_atten;
                apple_aud_status_t st = tas5770l_write(arr, amp, TAS5770L_REG_DVC, next);
                if (st != APPLE_AUD_OK) {
                    (void)apple_tas5770l_emergency_mute_all(arr);
                    return st;
                }
                amp->dvc_attenuation = next;
                if (next > target_dvc_atten) {
                    any_ramping = true;
                }
            }
        }
        if (arr->i2c.delay_us && any_ramping) {
            arr->i2c.delay_us(arr->i2c.ctx, 500U);
        }
        if (!any_ramping) {
            break;
        }
    }

    return APPLE_AUD_OK;
}

static apple_aud_status_t tas5770l_ramp_to_mute_and_mode(apple_tas5770l_array_t *arr,
                                                         uint8_t target_pwr_mode) {
    if (!arr) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (arr->amp_count == 0U || !arr->i2c.write_reg) {
        return APPLE_AUD_OK;
    }
    apple_aud_status_t first_err = APPLE_AUD_OK;

    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_tas5770l_amp_t *amp = &arr->amps[i];
        amp->muted           = true;
        amp->pwr_ctrl        = target_pwr_mode;
        amp->dvc_attenuation = TAS5770L_DVC_MUTE;
        if (!amp->initialized) {
            continue;
        }
        apple_aud_status_t st1 = tas5770l_write(arr, amp, TAS5770L_REG_DVC, TAS5770L_DVC_MUTE);
        apple_aud_status_t st2 = tas5770l_write(arr, amp, TAS5770L_REG_PWR_CTRL, target_pwr_mode);
        if (first_err == APPLE_AUD_OK) {
            first_err = (st1 != APPLE_AUD_OK) ? st1 : st2;
        }
    }
    return first_err;
}

apple_aud_status_t apple_tas5770l_soft_mute_all(apple_tas5770l_array_t *arr) {
    return tas5770l_ramp_to_mute_and_mode(arr, TAS5770L_PWR_MODE_MUTE);
}

apple_aud_status_t apple_tas5770l_shutdown_all(apple_tas5770l_array_t *arr) {
    return tas5770l_ramp_to_mute_and_mode(arr, TAS5770L_PWR_MODE_SHUTDOWN);
}

apple_aud_status_t apple_tas5770l_set_gain_capped(apple_tas5770l_array_t *arr,
                                                  uint32_t amp_idx,
                                                  uint8_t requested_gain_step,
                                                  uint8_t *applied_gain_out) {
    if (!arr || amp_idx >= arr->amp_count) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_tas5770l_amp_t *amp = &arr->amps[amp_idx];
    if (!amp->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    uint8_t clamped = (requested_gain_step > amp->desc.max_gain_step)
                          ? amp->desc.max_gain_step
                          : requested_gain_step;
    uint8_t pb_cfg1 = (uint8_t)((clamped & 0x1FU) << 1);
    apple_aud_status_t st = tas5770l_write(arr, amp, TAS5770L_REG_PB_CFG1, pb_cfg1);
    if (st != APPLE_AUD_OK) {
        return st;
    }
    amp->gain_step = clamped;
    if (applied_gain_out) {
        *applied_gain_out = clamped;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_tas5770l_read_telemetry(apple_tas5770l_array_t *arr,
                                                 uint32_t amp_idx,
                                                 apple_sn012776_telemetry_t *out) {
    if (!arr || amp_idx >= arr->amp_count) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_tas5770l_amp_t *amp = &arr->amps[amp_idx];
    if (!amp->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    uint8_t raw_temp = 0U, raw_vbat = 0U, ltch0 = 0U, ltch1 = 0U;
    apple_aud_status_t st;
    st = tas5770l_read(arr, amp, TAS5770L_REG_TEMP_MSB, &raw_temp);
    if (st != APPLE_AUD_OK) return st;
    st = tas5770l_read(arr, amp, TAS5770L_REG_VBAT_MSB, &raw_vbat);
    if (st != APPLE_AUD_OK) return st;
    st = tas5770l_read(arr, amp, TAS5770L_REG_INT_LTCH0, &ltch0);
    if (st != APPLE_AUD_OK) return st;
    st = tas5770l_read(arr, amp, TAS5770L_REG_INT_LTCH1, &ltch1);
    if (st != APPLE_AUD_OK) return st;

    bool amp_active = ((amp->pwr_ctrl & 0x03U) == TAS5770L_PWR_MODE_ACTIVE) && !amp->muted;
    int32_t die_temp_mc;
    if ((raw_temp == 0U || raw_temp == 0xFFU) && !amp_active) {
        die_temp_mc = SN012776_TEMP_AMBIENT_MC;
    } else {
        die_temp_mc = ((int32_t)raw_temp - TAS5770L_TEMP_MSB_OFFSET_C) * 1000;
        if (die_temp_mc < SN012776_TEMP_MIN_VALID_MC) {
            die_temp_mc = SN012776_TEMP_MIN_VALID_MC;
        }
    }

    apple_sn012776_telemetry_t t;
    t.die_temp_mc  = die_temp_mc;
    t.vbat_mv      = (uint32_t)raw_vbat * 125U;
    t.v_rms_mv     = 0U;
    t.i_rms_ma     = 0U;
    t.fault_latch0 = ltch0;
    t.fault_latch1 = ltch1;
    amp->last_telemetry = t;
    if (out) {
        *out = t;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_tas5770l_poll_all_faults(apple_tas5770l_array_t *arr,
                                                  uint32_t *fault_amp_mask_out,
                                                  uint8_t *combined_fault_flags_out) {
    if (!arr || arr->amp_count == 0U) {
        return APPLE_AUD_ERR_INVALID;
    }
    uint32_t amp_mask = 0U;
    uint8_t combined = 0U;
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_sn012776_telemetry_t tel;
        apple_aud_status_t st = apple_tas5770l_read_telemetry(arr, i, &tel);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        uint8_t mask = (uint8_t)TAS5770L_FAULT_SAFETY_MASK;
        uint8_t flags = (uint8_t)(tel.fault_latch0 & mask);
        if (tel.die_temp_mc >= TAS5770L_SAFE_DIE_TEMP_MAX_MC) {
            flags |= TAS5770L_FAULT_OVER_TEMP;
        }
        if (flags != 0U) {
            amp_mask |= (1U << i);
            combined |= flags;
        }
    }
    if (fault_amp_mask_out) *fault_amp_mask_out = amp_mask;
    if (combined_fault_flags_out) *combined_fault_flags_out = combined;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_tas5770l_emergency_mute_all(apple_tas5770l_array_t *arr) {
    if (!arr) {
        return APPLE_AUD_ERR_INVALID;
    }
    arr->emergency_muted = true;
    apple_aud_status_t first_err = APPLE_AUD_OK;
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_tas5770l_amp_t *amp = &arr->amps[i];
        amp->muted             = true;
        amp->emergency_latched = true;
        amp->pwr_ctrl          = TAS5770L_PWR_MODE_MUTE;
        amp->dvc_attenuation   = TAS5770L_DVC_MUTE;
        if (!arr->i2c.write_reg || !amp->initialized) {
            continue;
        }
        apple_aud_status_t st1 = tas5770l_write(arr, amp, TAS5770L_REG_DVC, TAS5770L_DVC_MUTE);
        apple_aud_status_t st2 = tas5770l_write(arr, amp, TAS5770L_REG_PWR_CTRL, TAS5770L_PWR_MODE_MUTE);
        if (first_err == APPLE_AUD_OK) {
            first_err = (st1 != APPLE_AUD_OK) ? st1 : st2;
        }
    }
    return first_err;
}

apple_aud_status_t apple_tas5770l_read_pwr_ctrl(const apple_tas5770l_array_t *arr,
                                                uint32_t amp_idx,
                                                uint8_t *pwr_out) {
    if (!arr || !pwr_out || amp_idx >= arr->amp_count) {
        return APPLE_AUD_ERR_INVALID;
    }
    const apple_tas5770l_amp_t *amp = &arr->amps[amp_idx];
    if (!amp->initialized) {
        *pwr_out = TAS5770L_PWR_MODE_MUTE;
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (arr->i2c.read_reg) {
        uint8_t val = 0U;
        if (tas5770l_read(arr, amp, TAS5770L_REG_PWR_CTRL, &val) == APPLE_AUD_OK) {
            *pwr_out = val;
            return APPLE_AUD_OK;
        }
    }
    *pwr_out = amp->pwr_ctrl;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_tas5770l_clear_emergency(apple_tas5770l_array_t *arr) {
    if (!arr) {
        return APPLE_AUD_ERR_INVALID;
    }
    arr->emergency_muted = false;
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        arr->amps[i].emergency_latched = false;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_tas5770l_clear_emergency_mute(apple_tas5770l_array_t *arr) {
    if (!arr || arr->amp_count == 0U || !arr->i2c.read_reg || !arr->i2c.write_reg) {
        return APPLE_AUD_ERR_INVALID;
    }
    for (uint32_t i = 0U; i < arr->amp_count; ++i) {
        if (!arr->amps[i].initialized) {
            arr->emergency_muted = true;
            return APPLE_AUD_ERR_NOT_READY;
        }
    }
    for (uint32_t i = 0U; i < arr->amp_count; ++i) {
        uint8_t clr = 0U;
        apple_aud_status_t st = tas5770l_read(arr, &arr->amps[i], TAS5770L_REG_INT_LTCH0, &clr);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        st = tas5770l_read(arr, &arr->amps[i], TAS5770L_REG_INT_LTCH1, &clr);
        if (st != APPLE_AUD_OK) {
            return st;
        }
    }
    const int32_t cool_die_limit_mc = TAS5770L_SAFE_DIE_TEMP_MAX_MC - 10000;
    uint32_t fault_mask = 0U;
    uint8_t combined_flags = 0U;
    apple_aud_status_t poll_st = apple_tas5770l_poll_all_faults(arr, &fault_mask, &combined_flags);
    if (poll_st != APPLE_AUD_OK) {
        return poll_st;
    }
    if (fault_mask != 0U) {
        arr->emergency_muted = true;
        return APPLE_AUD_ERR_SAFETY_TRIP;
    }
    for (uint32_t i = 0U; i < arr->amp_count; ++i) {
        if (arr->amps[i].last_telemetry.die_temp_mc >= cool_die_limit_mc) {
            arr->emergency_muted = true;
            return APPLE_AUD_ERR_SAFETY_TRIP;
        }
    }
    arr->emergency_muted = false;
    for (uint32_t i = 0U; i < arr->amp_count; ++i) {
        arr->amps[i].emergency_latched = false;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_tas5770l_lock_unready_array(apple_tas5770l_array_t *arr,
                                                     apple_audio_soc_t soc,
                                                     const apple_i2c_ops_t *i2c) {
    if (!arr) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_aud_memzero(arr, sizeof(*arr));
    arr->soc = soc;
    if (i2c) {
        arr->i2c = *i2c;
    }
    arr->emergency_muted = true;
    apple_amp_board_desc_t descs[APPLE_AUDIO_MAX_SPEAKERS];
    arr->amp_count = apple_mca_get_speaker_topology(soc, descs, APPLE_AUDIO_MAX_SPEAKERS);
    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_tas5770l_amp_t *amp = &arr->amps[i];
        amp->desc              = descs[i];
        amp->pwr_ctrl          = TAS5770L_PWR_MODE_MUTE;
        amp->dvc_attenuation   = TAS5770L_DVC_MUTE;
        amp->muted             = true;
        amp->emergency_latched = true;
        amp->initialized       = false;
        if (arr->i2c.write_reg) {
            (void)tas5770l_write(arr, amp, TAS5770L_REG_DVC, TAS5770L_DVC_MUTE);
            (void)tas5770l_write(arr, amp, TAS5770L_REG_PWR_CTRL, TAS5770L_PWR_MODE_MUTE);
        }
    }
    return APPLE_AUD_OK;
}

void apple_tas5770l_dsp_emergency_mute_cb(void *ctx, uint32_t trip_flags) {
    (void)trip_flags;
    apple_tas5770l_array_t *arr = (apple_tas5770l_array_t *)ctx;
    if (arr) {
        (void)apple_tas5770l_emergency_mute_all(arr);
    }
}

/* ==========================================================================
 * Cirrus Logic CS42L84 Headphone / Headset Codec (i2c2 @ 0x4B)
 * ========================================================================== */

static apple_aud_status_t cs_write(const apple_cs42l84_t *c, uint8_t reg, uint8_t val) {
    return c->i2c.write_reg(c->i2c.ctx, c->i2c_bus, c->i2c_addr, reg, val);
}

static apple_aud_status_t cs_read(const apple_cs42l84_t *c, uint8_t reg, uint8_t *val_out) {
    return c->i2c.read_reg(c->i2c.ctx, c->i2c_bus, c->i2c_addr, reg, val_out);
}

static apple_aud_status_t cs_read16(const apple_cs42l84_t *c, uint16_t reg16, uint8_t *val_out) {
    if (!c->i2c.read_reg16) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }
    return c->i2c.read_reg16(c->i2c.ctx, c->i2c_bus, c->i2c_addr, reg16, val_out);
}

static apple_aud_status_t cs_write16(const apple_cs42l84_t *c, uint16_t reg16, uint8_t val) {
    if (!c->i2c.write_reg16) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }
    return c->i2c.write_reg16(c->i2c.ctx, c->i2c_bus, c->i2c_addr, reg16, val);
}

static apple_aud_status_t cs_update_bits16(const apple_cs42l84_t *c,
                                           uint16_t reg16,
                                           uint8_t mask,
                                           uint8_t val) {
    uint8_t cur = 0U;
    apple_aud_status_t st = cs_read16(c, reg16, &cur);
    if (st != APPLE_AUD_OK) {
        return st;
    }
    uint8_t next = (uint8_t)((cur & (uint8_t)(~mask)) | (val & mask));
    return cs_write16(c, reg16, next);
}

typedef struct {
    uint32_t bclk_hz;
    uint8_t  mclk_src_sel; /* 1 = PLL, 0 = direct BCLK */
    uint8_t  bclk_prediv;
    uint8_t  pll_div_int;
    uint32_t pll_div_frac;
    uint8_t  pll_mode;
    uint8_t  pll_divout;
    uint8_t  pll_mclk_f;
} cs42l84_pll_params_t;

/* Exact mainline Linux sound/soc/codecs/cs42l84.c pll_ratio_table */
static const cs42l84_pll_params_t g_cs42l84_pll_table[] = {
    {  2822400U, 1U, 0U, 0x40U, 0x000000U, 0x03U, 0x10U, CS42L84_CCM_CTL1_MCLK_F_12_288M },
    {  3072000U, 1U, 0U, 0x40U, 0x000000U, 0x03U, 0x10U, CS42L84_CCM_CTL1_MCLK_F_12_288M },
    {  5644800U, 1U, 0U, 0x40U, 0x000000U, 0x03U, 0x10U, CS42L84_CCM_CTL1_MCLK_F_12_288M },
    {  6144000U, 1U, 1U, 0x40U, 0x000000U, 0x03U, 0x10U, CS42L84_CCM_CTL1_MCLK_F_12_288M },
    { 11289600U, 0U, 0U, 0x00U, 0x000000U, 0x00U, 0x00U, CS42L84_CCM_CTL1_MCLK_F_12_288M },
    { 12288000U, 0U, 0U, 0x00U, 0x000000U, 0x00U, 0x00U, CS42L84_CCM_CTL1_MCLK_F_12_288M },
    { 24576000U, 1U, 3U, 0x40U, 0x000000U, 0x03U, 0x10U, CS42L84_CCM_CTL1_MCLK_F_12_288M },
};

static const cs42l84_pll_params_t *cs42l84_find_pll_params(uint32_t bclk_hz) {
    size_t count = sizeof(g_cs42l84_pll_table) / sizeof(g_cs42l84_pll_table[0]);
    for (size_t i = 0U; i < count; ++i) {
        if (g_cs42l84_pll_table[i].bclk_hz == bclk_hz) {
            return &g_cs42l84_pll_table[i];
        }
    }
    return NULL;
}

static uint8_t cs42l84_samp_rate_code(uint32_t sample_rate_hz) {
    switch (sample_rate_hz) {
        case 44100U:  return CS42L84_CCM_SAMP_RATE_44K1HZ;
        case 48000U:  return CS42L84_CCM_SAMP_RATE_48KHZ;
        case 88200U:  return CS42L84_CCM_SAMP_RATE_88K2HZ;
        case 96000U:  return CS42L84_CCM_SAMP_RATE_96KHZ;
        case 176400U: return CS42L84_CCM_SAMP_RATE_176K4HZ;
        case 192000U: return CS42L84_CCM_SAMP_RATE_192KHZ;
        default:      return 0xFFU;
    }
}

/* Atomic signed 9-bit CS42L84 DAC volume write bracketed by FRZ_CTL (0x0006) bit 0.
 * Attenuation code: 0x00 = 0 dB, 0x18 = -12 dB, 0x48 = -36 dB, >= 0xFE = -128 dB (mute). */
static apple_aud_status_t cs42l84_write_dac_vol16(apple_cs42l84_t *codec, uint8_t code) {
    int32_t vol = (code >= CS42L84_HP_VOL_MUTE_16BIT) ? -256 : -(int32_t)code;
    if (vol < -256) {
        vol = -256;
    }
    if (vol > 0) {
        vol = 0;
    }
    uint8_t lsb = (uint8_t)((uint32_t)vol & 0xFFU);
    uint8_t msb = (uint8_t)(((uint32_t)vol >> 8) & 0x01U);

    apple_aud_status_t st = cs_update_bits16(
        codec, CS42L84_REG16_FRZ_CTL, CS42L84_FRZ_CTL_ENGAGE, CS42L84_FRZ_CTL_ENGAGE);
    if (st != APPLE_AUD_OK) {
        goto bail;
    }
    st = cs_write16(codec, CS42L84_REG16_DAC_CHA_VOL_LSB, lsb);
    if (st != APPLE_AUD_OK) {
        goto bail;
    }
    st = cs_write16(codec, CS42L84_REG16_DAC_CHA_VOL_MSB, msb);
    if (st != APPLE_AUD_OK) {
        goto bail;
    }
    st = cs_write16(codec, CS42L84_REG16_DAC_CHB_VOL_LSB, lsb);
    if (st != APPLE_AUD_OK) {
        goto bail;
    }
    st = cs_write16(codec, CS42L84_REG16_DAC_CHB_VOL_MSB, msb);

bail:
    {
        apple_aud_status_t st_rel = cs_update_bits16(
            codec, CS42L84_REG16_FRZ_CTL, CS42L84_FRZ_CTL_ENGAGE, 0x00U);
        if (st == APPLE_AUD_OK) {
            st = st_rel;
        }
    }
    codec->last_vol_code = code;
    codec->last_vol_err  = st;
    if (st == APPLE_AUD_OK) {
        codec->current_vol = code;
    }
    return st;
}

uint8_t apple_cs42l84_vol_code_from_db_q16(int32_t db_q16,
                                           int32_t min_db_q16,
                                           uint32_t step_db_q16,
                                           bool muted,
                                           bool apply_headroom) {
    if (muted || db_q16 <= min_db_q16) {
        return CS42L84_HP_VOL_MUTE;
    }
    uint32_t headroom = apply_headroom ? APPLE_AUDIO_HP_CS42_HEADROOM_STEPS : 0U;
    uint32_t step = (step_db_q16 != 0U) ? step_db_q16 : 32768U;
    uint32_t code = headroom;
    if (db_q16 < 0) {
        uint64_t neg_db = (uint64_t)(-(int64_t)db_q16);
        uint64_t steps  = (neg_db + ((uint64_t)step / 2ULL)) / (uint64_t)step;
        if (steps > 0xFFULL) {
            steps = 0xFFULL;
        }
        code = headroom + (uint32_t)steps;
    }
    if (code < headroom) {
        code = headroom;
    }
    if (code >= CS42L84_HP_VOL_MUTE_16BIT) {
        code = 0xFDU;
    }
    return (uint8_t)code;
}

static apple_aud_status_t cs42l84_revert_hs16(const apple_cs42l84_t *codec) {
    /* Power down HSBIAS (0.0V = 1) & clear detect mode */
    apple_aud_status_t st = cs_update_bits16(
        codec,
        CS42L84_REG16_MISC_DET_CTL,
        (uint8_t)(CS42L84_MISC_DET_CTL_HSBIAS_MASK | CS42L84_MISC_DET_CTL_MODE_MASK),
        (uint8_t)(1U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT));
    if (st != APPLE_AUD_OK) return st;

    /* Disconnect HSBIAS switches (0xF3) */
    st = cs_write16(codec, CS42L84_REG16_HS_SWITCH_CTL, CS42L84_HS_SWITCH_DISCONNECTED);
    if (st != APPLE_AUD_OK) return st;

    /* HS_DET_CTL2 SET = 2 */
    st = cs_update_bits16(
        codec,
        CS42L84_REG16_HS_DET_CTL2,
        CS42L84_HS_DET_CTL2_SET_MASK,
        (uint8_t)(2U << CS42L84_HS_DET_CTL2_SET_SHIFT));
    return st;
}

static apple_aud_status_t cs42l84_probe_hs_pinout16(const apple_cs42l84_t *codec,
                                                  uint8_t hs_switch_val,
                                                  uint8_t *hs_reg_out) {
    apple_aud_status_t st = cs_update_bits16(
        codec, CS42L84_REG16_MISC_DET_CTL, CS42L84_MISC_DET_CTL_PDN_MIC_LVL, 0x00U);
    if (st != APPLE_AUD_OK) return st;

    st = cs_write16(codec, CS42L84_REG16_HS_SWITCH_CTL, hs_switch_val);
    if (st != APPLE_AUD_OK) return st;

    st = cs_update_bits16(codec, CS42L84_REG16_HS_DET_CTL2, CS42L84_HS_DET_CTL2_SET_MASK, 0x00U);
    if (st != APPLE_AUD_OK) return st;

    st = cs_update_bits16(
        codec,
        CS42L84_REG16_MISC_DET_CTL,
        CS42L84_MISC_DET_CTL_MODE_MASK,
        (uint8_t)(3U << CS42L84_MISC_DET_CTL_MODE_SHIFT));
    if (st != APPLE_AUD_OK) return st;

    if (codec->i2c.delay_us) {
        codec->i2c.delay_us(codec->i2c.ctx, 50000U);
    }

    st = cs_read16(codec, CS42L84_REG16_HS_DET_STATUS2, hs_reg_out);
    if (st != APPLE_AUD_OK) return st;

    st = cs_update_bits16(
        codec,
        CS42L84_REG16_MISC_DET_CTL,
        CS42L84_MISC_DET_CTL_PDN_MIC_LVL,
        CS42L84_MISC_DET_CTL_PDN_MIC_LVL);
    return st;
}

static apple_aud_status_t cs42l84_detect_hs16(const apple_cs42l84_t *codec,
                                              apple_cs42l84_jack_state_t *type_out,
                                              bool *mic_bias_out,
                                              bool *omtp_out) {
    *omtp_out = false;

    /* 1. Power up HSBIAS (2.7V = 3, DETECT_MODE = 0) & mic level detector (PDN = 0) */
    apple_aud_status_t st = cs_update_bits16(
        codec,
        CS42L84_REG16_MISC_DET_CTL,
        (uint8_t)(CS42L84_MISC_DET_CTL_HSBIAS_MASK | CS42L84_MISC_DET_CTL_MODE_MASK),
        (uint8_t)(3U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT));
    if (st != APPLE_AUD_OK) return st;

    if (codec->i2c.delay_us) {
        codec->i2c.delay_us(codec->i2c.ctx, 50000U);
    }

    /* 2. Probe CTIA wiring (0xA6: HS3=GND, HS4=MIC) first */
    uint8_t hs_reg = 0U;
    st = cs42l84_probe_hs_pinout16(codec, CS42L84_HS_SWITCH_CTIA, &hs_reg);
    if (st != APPLE_AUD_OK) return st;

    if ((hs_reg & 0x03U) == 0x02U) {
        *type_out = CS42L84_JACK_HEADSET;
        *mic_bias_out = true;
        *omtp_out = false;
        return APPLE_AUD_OK;
    }

    /* 3. OMTP pinout fallback (0x59: HS4=GND, HS3=MIC) when CTIA probe sees open/shorted */
    uint8_t hs_reg_omtp = 0U;
    st = cs42l84_probe_hs_pinout16(codec, CS42L84_HS_SWITCH_OMTP, &hs_reg_omtp);
    if (st != APPLE_AUD_OK) return st;

    if ((hs_reg_omtp & 0x03U) == 0x02U) {
        *type_out = CS42L84_JACK_HEADSET;
        *mic_bias_out = true;
        *omtp_out = true;
        return APPLE_AUD_OK;
    }

    /* 4. Open/shorted on both pinouts -> bare 3-pole headphones, restore CTIA & drop HSBIAS to 0.0V */
    st = cs_write16(codec, CS42L84_REG16_HS_SWITCH_CTL, CS42L84_HS_SWITCH_CTIA);
    if (st != APPLE_AUD_OK) return st;
    st = cs_update_bits16(
        codec,
        CS42L84_REG16_MISC_DET_CTL,
        CS42L84_MISC_DET_CTL_HSBIAS_MASK,
        (uint8_t)(1U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT));
    if (st != APPLE_AUD_OK) return st;
    *type_out = CS42L84_JACK_HEADPHONE;
    *mic_bias_out = false;
    *omtp_out = false;
    return APPLE_AUD_OK;
}

static apple_aud_status_t cs42l84_config_clocks_and_pll16(apple_cs42l84_t *codec,
                                                          uint32_t sample_rate_hz,
                                                          uint32_t bclk_hz,
                                                          const cs42l84_pll_params_t **params_out) {
    uint8_t rate_code = cs42l84_samp_rate_code(sample_rate_hz);
    if (rate_code == 0xFFU) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    const cs42l84_pll_params_t *p = cs42l84_find_pll_params(bclk_hz);
    if (!p) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    uint32_t fsync = bclk_hz / sample_rate_hz;
    if ((fsync * sample_rate_hz) != bclk_hz || (fsync & 1U) != 0U || fsync > 0x0FFFU) {
        return APPLE_AUD_ERR_INVALID;
    }

    /* Program ASP FSYNC period in BCLKs */
    apple_aud_status_t st = cs_update_bits16(
        codec,
        CS42L84_REG16_ASP_FSYNC_CTL2,
        CS42L84_ASP_FSYNC_CTL2_LO_MASK,
        (uint8_t)((fsync & 0x7FU) << 1));
    if (st != APPLE_AUD_OK) return st;

    st = cs_update_bits16(
        codec,
        CS42L84_REG16_ASP_FSYNC_CTL3,
        CS42L84_ASP_FSYNC_CTL3_HI_MASK,
        (uint8_t)((fsync >> 7) & 0x1FU));
    if (st != APPLE_AUD_OK) return st;

    st = cs_write16(codec, CS42L84_REG16_CCM_SAMP_RATE, rate_code);
    if (st != APPLE_AUD_OK) return st;

    /* Program fractional-N PLL parameters with PLL_EN = 0 */
    st = cs_update_bits16(codec, CS42L84_REG16_PLL_CTL1, CS42L84_PLL_CTL1_EN, 0x00U);
    if (st != APPLE_AUD_OK) return st;

    if (p->mclk_src_sel != 0U) {
        /* Explicitly clear bit 0 (REFCLK_IS_MCLK = 0 -> BCLK from MCA2) alongside REFCLK_DIV[2:1]
         * so stale iBoot/macOS state can never clock the PLL off an unconnected MCLK pin. */
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_CCM_CTL3,
            (uint8_t)(CS42L84_CCM_CTL3_REFCLK_DIV_MASK | CS42L84_CCM_CTL3_REFCLK_IS_MCLK),
            (uint8_t)(p->bclk_prediv << CS42L84_CCM_CTL3_REFCLK_DIV_SHIFT));
        if (st != APPLE_AUD_OK) return st;

        st = cs_write16(codec, CS42L84_REG16_PLL_DIV_INT, p->pll_div_int);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_PLL_DIV_FRAC0, (uint8_t)(p->pll_div_frac & 0xFFU));
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_PLL_DIV_FRAC1, (uint8_t)((p->pll_div_frac >> 8) & 0xFFU));
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_PLL_DIV_FRAC2, (uint8_t)((p->pll_div_frac >> 16) & 0xFFU));
        if (st != APPLE_AUD_OK) return st;

        st = cs_update_bits16(
            codec,
            CS42L84_REG16_PLL_CTL1,
            CS42L84_PLL_CTL1_MODE_MASK,
            (uint8_t)(p->pll_mode << CS42L84_PLL_CTL1_MODE_SHIFT));
        if (st != APPLE_AUD_OK) return st;

        st = cs_write16(codec, CS42L84_REG16_PLL_DIVOUT, p->pll_divout);
        if (st != APPLE_AUD_OK) return st;
    }

    *params_out = p;
    return APPLE_AUD_OK;
}

static apple_aud_status_t cs42l84_enable_pll_and_switch16(apple_cs42l84_t *codec,
                                                          const cs42l84_pll_params_t *p) {
    /* Enable REFCLK first (requires active BCLK from MCA2 and DAC/ADC DAPM block ON) */
    apple_aud_status_t st = cs_update_bits16(
        codec, CS42L84_REG16_CCM_CTL4, CS42L84_CCM_CTL4_REFCLK_EN, CS42L84_CCM_CTL4_REFCLK_EN);
    if (st != APPLE_AUD_OK) return st;

    if (p->mclk_src_sel != 0U) {
        st = cs_update_bits16(codec, CS42L84_REG16_PLL_CTL1, CS42L84_PLL_CTL1_EN, CS42L84_PLL_CTL1_EN);
        if (st != APPLE_AUD_OK) return st;

        /* Poll PLL_LOCK_STATUS (0x040E) bit 4 up to 5 ms (20 x 250 us) */
        bool locked = false;
        for (uint32_t poll = 0U; poll < 20U; ++poll) {
            uint8_t pstat = 0U;
            st = cs_read16(codec, CS42L84_REG16_PLL_LOCK_STATUS, &pstat);
            if (st != APPLE_AUD_OK) return st;
            if ((pstat & CS42L84_PLL_LOCK_STATUS_LOCKED) != 0U) {
                locked = true;
                break;
            }
            if (codec->i2c.delay_us) {
                codec->i2c.delay_us(codec->i2c.ctx, 250U);
            }
        }
        codec->pll_locked = locked;

        uint8_t ccm_val = (uint8_t)(CS42L84_CCM_CTL1_MCLK_SRC_PLL |
                                    (p->pll_mclk_f << CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT));
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_CCM_CTL1,
            (uint8_t)(CS42L84_CCM_CTL1_MCLK_SRC_MASK | CS42L84_CCM_CTL1_MCLK_FREQ_MASK),
            ccm_val);
        if (st != APPLE_AUD_OK) return st;
    } else {
        codec->pll_locked = true;
        uint8_t ccm_val = (uint8_t)(CS42L84_CCM_CTL1_MCLK_SRC_BCLK |
                                    (p->pll_mclk_f << CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT));
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_CCM_CTL1,
            (uint8_t)(CS42L84_CCM_CTL1_MCLK_SRC_MASK | CS42L84_CCM_CTL1_MCLK_FREQ_MASK),
            ccm_val);
        if (st != APPLE_AUD_OK) return st;
    }

    if (codec->i2c.delay_us) {
        codec->i2c.delay_us(codec->i2c.ctx, 250U);
    }
    return APPLE_AUD_OK;
}

static apple_aud_status_t cs42l84_disable_pll16(apple_cs42l84_t *codec) {
    /* Must disconnect PLL (switch CCM_CTL1 back to RCO) BEFORE stopping PLL */
    apple_aud_status_t st1 = cs_write16(codec, CS42L84_REG16_CCM_CTL1, CS42L84_CCM_CTL1_RCO);
    if (codec->i2c.delay_us) {
        codec->i2c.delay_us(codec->i2c.ctx, 250U);
    }
    apple_aud_status_t st2 = cs_update_bits16(codec, CS42L84_REG16_PLL_CTL1, CS42L84_PLL_CTL1_EN, 0x00U);
    apple_aud_status_t st3 = cs_update_bits16(codec, CS42L84_REG16_CCM_CTL4, CS42L84_CCM_CTL4_REFCLK_EN, 0x00U);
    codec->pll_locked = false;
    if (st1 != APPLE_AUD_OK) return st1;
    if (st2 != APPLE_AUD_OK) return st2;
    return st3;
}

static uint8_t cs42l84_min_safe_vol_for_impedance(apple_cs42l84_imp_class_t imp) {
    /* Lower byte code = louder (0x00 = 0 dB, 0xFF = mute).
     * Low-Z IEMs get a conservative -6 dB ceiling (0x0C) to prevent sudden acoustic shock;
     * High-Z studio headphones (>400 Ohm) unlock full 0 dB headroom (0x00).
     */
    switch (imp) {
        case CS42L84_IMP_LOW:  return 0x0CU;
        case CS42L84_IMP_MED:  return 0x04U;
        case CS42L84_IMP_HIGH: return 0x00U;
        default:               return 0x0CU;
    }
}

apple_aud_status_t apple_cs42l84_init(apple_cs42l84_t *codec,
                                      apple_audio_soc_t soc,
                                      const apple_i2c_ops_t *i2c,
                                      uint32_t sample_rate_hz) {
    if (!codec || !i2c || !i2c->read_reg || !i2c->write_reg) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (sample_rate_hz != 48000U && sample_rate_hz != 96000U) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    apple_aud_memzero(codec, sizeof(*codec));
    codec->soc = soc;
    codec->i2c = *i2c;
    codec->i2c_bus = apple_cs42l84_i2c_bus_for_soc(soc);
    codec->i2c_addr = CS42L84_I2C_ADDR;

    apple_aud_status_t st;
    if (codec->i2c.read_reg16 != NULL && codec->i2c.write_reg16 != NULL) {
        /* Real Cirrus Logic CS42L84 16-bit big-endian silicon (verified on M2 J413 @ i2c3 0x4B:
         * DEVID[0x0000..0x0005] = 42 A8 4A 00 B0 00 -> chip ID 0x42A84, REVID @ 0x73FE). */
        uint8_t d0 = 0U, d1 = 0U, d2 = 0U, fab = 0U, d4 = 0U, subrev = 0U;
        st = cs_read16(codec, CS42L84_REG16_DEVID_AB, &d0);
        if (st != APPLE_AUD_OK) return st;
        st = cs_read16(codec, CS42L84_REG16_DEVID_CD, &d1);
        if (st != APPLE_AUD_OK) return st;
        st = cs_read16(codec, CS42L84_REG16_DEVID_E, &d2);
        if (st != APPLE_AUD_OK) return st;
        st = cs_read16(codec, CS42L84_REG16_FABID, &fab);
        if (st != APPLE_AUD_OK) return st;
        st = cs_read16(codec, CS42L84_REG16_DEVID_4, &d4);
        if (st != APPLE_AUD_OK) return st;
        st = cs_read16(codec, CS42L84_REG16_SUBREV, &subrev);
        if (st != APPLE_AUD_OK) return st;

        if (d0 != 0x42U || (d1 != 0xA8U && d1 != 0xA4U) || ((d2 & 0xF0U) != 0x40U && (d2 & 0xF0U) != 0x30U)) {
            return APPLE_AUD_ERR_IO;
        }
        uint8_t rev73fe = 0U;
        apple_aud_status_t rev_st = cs_read16(codec, CS42L84_REG16_REVID, &rev73fe);

        codec->dev_id = (uint16_t)((((uint16_t)d0) << 8) | (((uint16_t)(d1 & 0x0FU)) << 4) | ((uint16_t)(d2 >> 4)));
        codec->rev_id = (rev_st == APPLE_AUD_OK && rev73fe != 0U) ? rev73fe : d4;
        codec->devid_raw[0] = d0;
        codec->devid_raw[1] = d1;
        codec->devid_raw[2] = d2;
        codec->devid_raw[3] = fab;
        codec->devid_raw[4] = d4;
        codec->devid_raw[5] = subrev;
        codec->uses_16bit_regs = true;

        /* 1. Park clocks safely on RCO, ensure DAC/ADC muted & ASP/MSM audio blocks idle */
        st = cs_update_bits16(codec, CS42L84_REG16_DAC_CTL1, CS42L84_DAC_CTL1_UNMUTE, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_ADC_CTL1, CS42L84_ADC_CTL1_UNMUTE, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_CCM_CTL1, CS42L84_CCM_CTL1_RCO);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_PLL_CTL1, CS42L84_PLL_CTL1_EN, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_CCM_CTL4, CS42L84_CCM_CTL4_REFCLK_EN, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_ASP_RX_EN, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_ASP_TX_EN, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_ASP_CTL,
            (uint8_t)(CS42L84_ASP_CTL_BCLK_EN | CS42L84_ASP_CTL_TDM_MODE),
            0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_MSM_BLOCK_EN2,
            (uint8_t)(CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS |
                      CS42L84_MSM_BLOCK_EN2_DAC | CS42L84_MSM_BLOCK_EN2_ADC),
            0x00U);
        if (st != APPLE_AUD_OK) return st;

        /* 2. Exact mainline Linux cs42l84_component_probe() I2S slot, vol ctl & bus routing */
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_HP_VOL_CTL,
            (uint8_t)(CS42L84_HP_VOL_CTL_SOFT | CS42L84_HP_VOL_CTL_ZERO_CROSS),
            CS42L84_HP_VOL_CTL_ZERO_CROSS);
        if (st != APPLE_AUD_OK) return st;

        st = cs_update_bits16(codec, CS42L84_REG16_ASP_RX_CH1_CTL1,
                              (uint8_t)(CS42L84_ASP_CH_CTL1_EDGE | CS42L84_ASP_CH_CTL1_SLOT_LSB), 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_ASP_RX_CH1_CTL2, CS42L84_ASP_CH_CTL2_SLOT_MSB, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_ASP_RX_CH1_WIDTH, 31U);
        if (st != APPLE_AUD_OK) return st;

        st = cs_update_bits16(codec, CS42L84_REG16_ASP_RX_CH2_CTL1,
                              (uint8_t)(CS42L84_ASP_CH_CTL1_EDGE | CS42L84_ASP_CH_CTL1_SLOT_LSB),
                              CS42L84_ASP_CH_CTL1_EDGE);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_ASP_RX_CH2_CTL2, CS42L84_ASP_CH_CTL2_SLOT_MSB, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_ASP_RX_CH2_WIDTH, 31U);
        if (st != APPLE_AUD_OK) return st;

        st = cs_update_bits16(codec, CS42L84_REG16_ASP_TX_CH1_CTL1,
                              (uint8_t)(CS42L84_ASP_CH_CTL1_EDGE | CS42L84_ASP_CH_CTL1_SLOT_LSB), 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_ASP_TX_CH1_CTL2, CS42L84_ASP_CH_CTL2_SLOT_MSB, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_ASP_TX_CH1_WIDTH, 31U);
        if (st != APPLE_AUD_OK) return st;

        st = cs_update_bits16(codec, CS42L84_REG16_ASP_TX_CH2_CTL1,
                              (uint8_t)(CS42L84_ASP_CH_CTL1_EDGE | CS42L84_ASP_CH_CTL1_SLOT_LSB),
                              CS42L84_ASP_CH_CTL1_EDGE);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_ASP_TX_CH2_CTL2, CS42L84_ASP_CH_CTL2_SLOT_MSB, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_ASP_TX_CH2_WIDTH, 31U);
        if (st != APPLE_AUD_OK) return st;

        st = cs_write16(codec, CS42L84_REG16_BUS_DAC_SRC, CS42L84_BUS_DAC_SRC_ASP_RX);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_BUS_ASP_TX_SRC, CS42L84_BUS_ASP_TX_SRC_ADC);
        if (st != APPLE_AUD_OK) return st;

        st = cs42l84_write_dac_vol16(codec, CS42L84_HP_VOL_MUTE);
        if (st != APPLE_AUD_OK) return st;

        /* 3. Exact mainline Linux cs42l84_setup_plug_detect() (enables TR_SENSE 0x1802 bit 3!).
         * Park TR_SENSE=0 first so any stale warm-boot/prior-driver debounce state resets cleanly
         * before programming per-SoC tip/ring sense polarity (T8132/J715 ADT has ringsense-inverted=1
         * with NO tipsense-inverted, while T8112 uses TIP_SENSE_CTL_INV=1). Also explicitly clear
         * TIP_SENSE_CTL2_INV (0x1473 bit 5) so warm-boot state never double-inverts tip polarity. */
        st = cs_update_bits16(codec, CS42L84_REG16_MSM_BLOCK_EN3,
                              CS42L84_MSM_BLOCK_EN3_TR_SENSE, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_MIC_DET_CTL4,
                              CS42L84_MIC_DET_CTL4_LATCH_TO_VP, CS42L84_MIC_DET_CTL4_LATCH_TO_VP);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_TIP_SENSE_CTL2,
            (uint8_t)(CS42L84_TIP_SENSE_CTL2_MODE_MASK | CS42L84_TIP_SENSE_CTL2_INV),
            CS42L84_TIP_SENSE_CTL2_SHORT_DET);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_RING_SENSE_CTL,
            (uint8_t)(CS42L84_RING_SENSE_CTL_INV | CS42L84_RING_SENSE_CTL_UNK1 |
                      CS42L84_RING_SENSE_CTL_FALL_MASK | CS42L84_RING_SENSE_CTL_RISE_MASK),
            CS42L84_RING_SENSE_CTL_INIT);
        if (st != APPLE_AUD_OK) return st;
        uint8_t tip_ctl_init = apple_cs42l84_tip_sense_inverted_for_soc(soc)
                                   ? CS42L84_TIP_SENSE_CTL_INIT
                                   : CS42L84_TIP_SENSE_CTL_INIT_NO_INV;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_TIP_SENSE_CTL,
            (uint8_t)(CS42L84_TIP_SENSE_CTL_INV |
                      CS42L84_TIP_SENSE_CTL_FALL_MASK | CS42L84_TIP_SENSE_CTL_RISE_MASK),
            tip_ctl_init);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_MSM_BLOCK_EN3,
                              CS42L84_MSM_BLOCK_EN3_TR_SENSE, CS42L84_MSM_BLOCK_EN3_TR_SENSE);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_MIC_DET_CTL1,
                              CS42L84_MIC_DET_CTL1_LVL_MASK, CS42L84_MIC_DET_CTL1_LVL_1V9);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write16(codec, CS42L84_REG16_HS_SWITCH_CTL, CS42L84_HS_SWITCH_DISCONNECTED);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_HS_DET_CTL2,
            (uint8_t)(CS42L84_HS_DET_CTL2_SET_MASK | CS42L84_HS_DET_CTL2_CTL_MASK),
            (uint8_t)(2U << CS42L84_HS_DET_CTL2_SET_SHIFT));
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(codec, CS42L84_REG16_HS_CLAMP_DISABLE, 0x01U, 0x01U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_TSRS_PLUG_INT_MASK,
            CS42L84_TSRS_PLUG_VAL_MASK,
            (uint8_t)(CS42L84_RS_PLUG | CS42L84_RS_UNPLUG));
        if (st != APPLE_AUD_OK) return st;

        /* Snapshot TIP_SENSE_CTL2 (0x1473), TIP_SENSE_CTL (0x1283), and initial TSRS_PLUG_STATUS
         * (0x1288) after brief TR_SENSE settle delay; leave jack_state=NONE so the first
         * apple_cs42l84_poll_jack() reports changed=true if already plugged! */
        if (codec->i2c.delay_us) {
            codec->i2c.delay_us(codec->i2c.ctx, 2000U);
        }
        uint8_t ctl2_rb = 0U, ctl_rb = 0U, init_plug = 0U;
        if (cs_read16(codec, CS42L84_REG16_TIP_SENSE_CTL2, &ctl2_rb) == APPLE_AUD_OK) {
            codec->tip_ctl2_raw = ctl2_rb;
        }
        if (cs_read16(codec, CS42L84_REG16_TIP_SENSE_CTL, &ctl_rb) == APPLE_AUD_OK) {
            codec->tip_ctl_raw = ctl_rb;
        }
        if (cs_read16(codec, CS42L84_REG16_TSRS_PLUG_STATUS, &init_plug) == APPLE_AUD_OK) {
            codec->last_plug_status_raw = init_plug;
        }
        codec->target_vol = CS42L84_HP_VOL_DEFAULT_CODE; /* Safe -36 dB default (-24 dB + -12 dB headroom) */
        codec->active_sample_rate_hz = sample_rate_hz;
    } else {
        uint8_t id_hi = 0U, id_lo = 0U;
        st = cs_read(codec, CS42L84_REG_DEVID_HI, &id_hi);
        if (st != APPLE_AUD_OK) return st;
        st = cs_read(codec, CS42L84_REG_DEVID_LO, &id_lo);
        if (st != APPLE_AUD_OK) return st;

        codec->dev_id = (uint16_t)(((uint16_t)id_hi << 8) | (uint16_t)id_lo);
        codec->devid_raw[0] = id_hi;
        codec->devid_raw[1] = id_lo;
        codec->devid_raw[2] = 0U;
        codec->devid_raw[3] = 0U;
        codec->devid_raw[4] = 0U;
        codec->devid_raw[5] = 0U;
        if (id_hi != CS42L84_DEVID_EXPECTED_HI ||
            (id_lo != CS42L84_DEVID_EXPECTED_LO && id_lo != CS42L83_DEVID_EXPECTED_LO)) {
            return APPLE_AUD_ERR_IO;
        }

        /* Mute outputs, enable soft zero-cross ramp, configure ASP I2S rate */
        st = cs_write(codec, CS42L84_REG_HP_VOL_L, CS42L84_HP_VOL_MUTE);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write(codec, CS42L84_REG_HP_VOL_R, CS42L84_HP_VOL_MUTE);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write(codec, CS42L84_REG_HP_RAMP_CTL, CS42L84_HP_RAMP_SOFT_EN);
        if (st != APPLE_AUD_OK) return st;

        uint8_t asp_cfg = (sample_rate_hz == 96000U) ? 0x12U : 0x02U; /* I2S 24/32-bit */
        st = cs_write(codec, CS42L84_REG_ASP_CFG, asp_cfg);
        if (st != APPLE_AUD_OK) return st;

        /* Power PLL + jack sense; keep HP output & mic bias off until jack inserted */
        st = cs_write(codec, CS42L84_REG_PWR_CTL,
                      (uint8_t)(CS42L84_PWR_PLL_EN | CS42L84_PWR_JACK_SENSE_EN));
        if (st != APPLE_AUD_OK) return st;
        st = cs_write(codec, CS42L84_REG_MIC_BIAS_CTL, 0x00U);
        if (st != APPLE_AUD_OK) return st;
        st = cs_write(codec, CS42L84_REG_JACK_INT_MASK, 0x00U); /* Unmask jack IRQ */
        if (st != APPLE_AUD_OK) return st;
        codec->target_vol    = 0x24U; /* Default comfortable listening level (-18 dB) */
        codec->last_vol_code = CS42L84_HP_VOL_MUTE;
        codec->last_vol_err  = APPLE_AUD_OK;
    }

    codec->current_vol = CS42L84_HP_VOL_MUTE;
    codec->jack_state = CS42L84_JACK_NONE;
    codec->tip_state = CS42L84_TSRS_UNPLUG;
    codec->ring_state = CS42L84_TSRS_UNPLUG;
    codec->stream_use = 0U;
    codec->pll_locked = false;
    codec->imp_class = CS42L84_IMP_LOW;
    codec->mic_bias_active = false;
    codec->omtp_pinout = false;
    codec->adc_pga_gain = CS42L84_ADC_PGA_DEFAULT_DB;
    codec->adc_vol = CS42L84_ADC_VOL_0DB;
    codec->initialized = true;

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_cs42l84_start_playback(apple_cs42l84_t *codec,
                                                uint32_t sample_rate_hz,
                                                uint32_t bclk_hz) {
    if (!codec || !codec->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (!codec->uses_16bit_regs) {
        codec->stream_use |= CS42L84_STREAM_PLAYBACK;
        return APPLE_AUD_OK;
    }

    if (sample_rate_hz == 0U) {
        sample_rate_hz = 48000U;
    }
    if (bclk_hz == 0U) {
        bclk_hz = sample_rate_hz * 64U; /* Standard stereo 32-bit I2S: 3.072 MHz @ 48 kHz */
    }

    const cs42l84_pll_params_t *pll_params = NULL;
    apple_aud_status_t st;
    bool need_pll_start = (codec->stream_use == 0U);

    if (need_pll_start) {
        st = cs42l84_config_clocks_and_pll16(codec, sample_rate_hz, bclk_hz, &pll_params);
        if (st != APPLE_AUD_OK) {
            return st;
        }
    } else if (codec->active_bclk_hz != bclk_hz || codec->active_sample_rate_hz != sample_rate_hz) {
        return APPLE_AUD_ERR_BUSY;
    }

    /* Program ASP RX 32-bit widths & power DAPM playback blocks BEFORE starting PLL */
    st = cs_write16(codec, CS42L84_REG16_ASP_RX_CH1_WIDTH, 31U);
    if (st != APPLE_AUD_OK) return st;
    st = cs_write16(codec, CS42L84_REG16_ASP_RX_CH2_WIDTH, 31U);
    if (st != APPLE_AUD_OK) return st;
    st = cs_write16(codec, CS42L84_REG16_BUS_DAC_SRC, CS42L84_BUS_DAC_SRC_ASP_RX);
    if (st != APPLE_AUD_OK) return st;

    st = cs_update_bits16(
        codec,
        CS42L84_REG16_MSM_BLOCK_EN2,
        (uint8_t)(CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS | CS42L84_MSM_BLOCK_EN2_DAC),
        (uint8_t)(CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS | CS42L84_MSM_BLOCK_EN2_DAC));
    if (st != APPLE_AUD_OK) return st;

    st = cs_update_bits16(codec, CS42L84_REG16_ASP_CTL, CS42L84_ASP_CTL_BCLK_EN, CS42L84_ASP_CTL_BCLK_EN);
    if (st != APPLE_AUD_OK) return st;

    st = cs_write16(
        codec,
        CS42L84_REG16_ASP_RX_EN,
        (uint8_t)(CS42L84_ASP_RX_EN_CH1 | CS42L84_ASP_RX_EN_CH2));
    if (st != APPLE_AUD_OK) return st;

    if (need_pll_start) {
        st = cs42l84_enable_pll_and_switch16(codec, pll_params);
        if (st != APPLE_AUD_OK) return st;
        codec->active_sample_rate_hz = sample_rate_hz;
        codec->active_bclk_hz = bclk_hz;
    }

    codec->stream_use |= CS42L84_STREAM_PLAYBACK;

    /* Apply target DAC volume (-36 dB default unless user adjusted) and unmute DAC */
    uint8_t vol_code = codec->target_vol;
    st = cs42l84_write_dac_vol16(codec, vol_code);
    if (st != APPLE_AUD_OK) return st;

    if (vol_code < CS42L84_HP_VOL_MUTE_16BIT) {
        st = cs_update_bits16(codec, CS42L84_REG16_DAC_CTL1,
                              CS42L84_DAC_CTL1_UNMUTE, CS42L84_DAC_CTL1_UNMUTE);
    } else {
        st = cs_update_bits16(codec, CS42L84_REG16_DAC_CTL1,
                              CS42L84_DAC_CTL1_UNMUTE, 0x00U);
    }
    codec->last_vol_err = st;
    return st;
}

apple_aud_status_t apple_cs42l84_stop_playback(apple_cs42l84_t *codec) {
    if (!codec || !codec->initialized) {
        return APPLE_AUD_OK;
    }
    if (!codec->uses_16bit_regs) {
        codec->stream_use &= (uint8_t)(0xFFU & ~CS42L84_STREAM_PLAYBACK);
        return APPLE_AUD_OK;
    }

    apple_aud_status_t first_err = APPLE_AUD_OK;
    apple_aud_status_t st = cs_update_bits16(
        codec, CS42L84_REG16_DAC_CTL1, CS42L84_DAC_CTL1_UNMUTE, 0x00U);
    if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

    codec->stream_use &= (uint8_t)(0xFFU & ~CS42L84_STREAM_PLAYBACK);

    if (codec->stream_use == 0U) {
        st = cs42l84_disable_pll16(codec);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
    }

    st = cs_write16(codec, CS42L84_REG16_ASP_RX_EN, 0x00U);
    if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

    if (codec->stream_use == 0U) {
        st = cs_update_bits16(codec, CS42L84_REG16_ASP_CTL, CS42L84_ASP_CTL_BCLK_EN, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_MSM_BLOCK_EN2,
            (uint8_t)(CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS | CS42L84_MSM_BLOCK_EN2_DAC),
            0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
    } else {
        /* Capture still active: only power down DAC, keep ASP/BUS/ADC running */
        st = cs_update_bits16(codec, CS42L84_REG16_MSM_BLOCK_EN2, CS42L84_MSM_BLOCK_EN2_DAC, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
    }

    return first_err;
}

apple_aud_status_t apple_cs42l84_start_capture(apple_cs42l84_t *codec,
                                               uint32_t sample_rate_hz,
                                               uint32_t bclk_hz) {
    if (!codec || !codec->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (!codec->uses_16bit_regs) {
        codec->stream_use |= CS42L84_STREAM_CAPTURE;
        return APPLE_AUD_OK;
    }

    if (sample_rate_hz == 0U) {
        sample_rate_hz = 48000U;
    }
    if (bclk_hz == 0U) {
        bclk_hz = sample_rate_hz * 64U;
    }

    const cs42l84_pll_params_t *pll_params = NULL;
    apple_aud_status_t st;
    bool need_pll_start = (codec->stream_use == 0U);

    if (need_pll_start) {
        st = cs42l84_config_clocks_and_pll16(codec, sample_rate_hz, bclk_hz, &pll_params);
        if (st != APPLE_AUD_OK) {
            return st;
        }
    } else if (codec->active_bclk_hz != bclk_hz || codec->active_sample_rate_hz != sample_rate_hz) {
        return APPLE_AUD_ERR_BUSY;
    }

    /* Ensure headset mic-bias voltage (2.7V) & CTIA/OMTP HS switch are configured */
    st = apple_cs42l84_set_mic_bias(codec, true);
    if (st != APPLE_AUD_OK) return st;

    /* Configure analog input mux (CTIA=HS4 vs OMTP=HS3), ADC PGA gain, ADC volume & unmute */
    uint8_t mux_val = codec->omtp_pinout ? CS42L84_ADC_MUX_HS3 : CS42L84_ADC_MUX_HS4;
    st = cs_write16(codec, CS42L84_REG16_ADC_MUX_CTL, mux_val);
    if (st != APPLE_AUD_OK) return st;
    st = cs_write16(codec, CS42L84_REG16_ADC_PGA_CTL, (uint8_t)(codec->adc_pga_gain & 0x1FU));
    if (st != APPLE_AUD_OK) return st;
    st = cs_write16(codec, CS42L84_REG16_ADC_VOL, codec->adc_vol);
    if (st != APPLE_AUD_OK) return st;

    st = cs_write16(codec, CS42L84_REG16_ASP_TX_CH1_WIDTH, 31U);
    if (st != APPLE_AUD_OK) return st;
    st = cs_write16(codec, CS42L84_REG16_ASP_TX_CH2_WIDTH, 31U);
    if (st != APPLE_AUD_OK) return st;
    st = cs_write16(codec, CS42L84_REG16_BUS_ASP_TX_SRC, CS42L84_BUS_ASP_TX_SRC_ADC);
    if (st != APPLE_AUD_OK) return st;

    st = cs_update_bits16(codec, CS42L84_REG16_ADC_CTL4, CS42L84_ADC_CTL4_HPF_EN, CS42L84_ADC_CTL4_HPF_EN);
    if (st != APPLE_AUD_OK) return st;
    st = cs_update_bits16(codec, CS42L84_REG16_ADC_CTL1, CS42L84_ADC_CTL1_UNMUTE, CS42L84_ADC_CTL1_UNMUTE);
    if (st != APPLE_AUD_OK) return st;

    /* Power DAPM capture blocks BEFORE starting PLL */
    st = cs_update_bits16(
        codec,
        CS42L84_REG16_MSM_BLOCK_EN2,
        (uint8_t)(CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS | CS42L84_MSM_BLOCK_EN2_ADC),
        (uint8_t)(CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS | CS42L84_MSM_BLOCK_EN2_ADC));
    if (st != APPLE_AUD_OK) return st;

    st = cs_update_bits16(codec, CS42L84_REG16_ASP_CTL, CS42L84_ASP_CTL_BCLK_EN, CS42L84_ASP_CTL_BCLK_EN);
    if (st != APPLE_AUD_OK) return st;

    st = cs_write16(codec, CS42L84_REG16_ASP_TX_EN, CS42L84_ASP_TX_EN_CH1);
    if (st != APPLE_AUD_OK) return st;

    if (need_pll_start) {
        st = cs42l84_enable_pll_and_switch16(codec, pll_params);
        if (st != APPLE_AUD_OK) return st;
        codec->active_sample_rate_hz = sample_rate_hz;
        codec->active_bclk_hz = bclk_hz;
    }

    codec->stream_use |= CS42L84_STREAM_CAPTURE;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_cs42l84_stop_capture(apple_cs42l84_t *codec) {
    if (!codec || !codec->initialized) {
        return APPLE_AUD_OK;
    }
    if (!codec->uses_16bit_regs) {
        codec->stream_use &= (uint8_t)(0xFFU & ~CS42L84_STREAM_CAPTURE);
        return APPLE_AUD_OK;
    }

    apple_aud_status_t first_err = APPLE_AUD_OK;
    codec->stream_use &= (uint8_t)(0xFFU & ~CS42L84_STREAM_CAPTURE);

    apple_aud_status_t st_adc = cs_update_bits16(
        codec, CS42L84_REG16_ADC_CTL1, CS42L84_ADC_CTL1_UNMUTE, 0x00U);
    if (st_adc != APPLE_AUD_OK) first_err = st_adc;

    if (codec->stream_use == 0U) {
        apple_aud_status_t st_pll = cs42l84_disable_pll16(codec);
        if (st_pll != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st_pll;
    }

    apple_aud_status_t st = cs_write16(codec, CS42L84_REG16_ASP_TX_EN, 0x00U);
    if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

    if (codec->stream_use == 0U) {
        st = cs_update_bits16(codec, CS42L84_REG16_ASP_CTL, CS42L84_ASP_CTL_BCLK_EN, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_MSM_BLOCK_EN2,
            (uint8_t)(CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS | CS42L84_MSM_BLOCK_EN2_ADC),
            0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
    } else {
        /* Playback still active: only power down ADC */
        st = cs_update_bits16(codec, CS42L84_REG16_MSM_BLOCK_EN2, CS42L84_MSM_BLOCK_EN2_ADC, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
    }

    return first_err;
}

apple_aud_status_t apple_cs42l84_set_mic_bias(apple_cs42l84_t *codec, bool enable) {
    if (!codec || !codec->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (codec->uses_16bit_regs) {
        apple_aud_status_t st;
        if (enable) {
            /* Enable 2.7V HSBIAS (MISC_DET_CTL[2:1]=3) & CTIA/OMTP HS switch (SET=0) */
            st = cs_update_bits16(
                codec,
                CS42L84_REG16_MISC_DET_CTL,
                CS42L84_MISC_DET_CTL_HSBIAS_MASK,
                (uint8_t)(3U << CS42L84_MISC_DET_CTL_HSBIAS_SHIFT));
            if (st != APPLE_AUD_OK) return st;
            st = cs_write16(codec,
                            CS42L84_REG16_HS_SWITCH_CTL,
                            codec->omtp_pinout ? CS42L84_HS_SWITCH_OMTP : CS42L84_HS_SWITCH_CTIA);
            if (st != APPLE_AUD_OK) return st;
            st = cs_update_bits16(codec, CS42L84_REG16_HS_DET_CTL2, CS42L84_HS_DET_CTL2_SET_MASK, 0x00U);
            if (st != APPLE_AUD_OK) return st;
        } else {
            /* Drop HSBIAS to 0.0V & disconnect HS switch (0xF3, SET=2) */
            st = cs42l84_revert_hs16(codec);
            if (st != APPLE_AUD_OK) return st;
        }
        codec->mic_bias_active = enable;
        return APPLE_AUD_OK;
    }

    apple_aud_status_t st = cs_write(codec, CS42L84_REG_MIC_BIAS_CTL,
                                     enable ? CS42L84_MIC_BIAS_EN : 0x00U);
    if (st != APPLE_AUD_OK) return st;
    st = cs_write(codec, CS42L84_REG_ADC_CTL, enable ? 0x01U : 0x00U);
    if (st != APPLE_AUD_OK) return st;

    uint8_t pwr = (uint8_t)(CS42L84_PWR_PLL_EN | CS42L84_PWR_JACK_SENSE_EN);
    if (codec->jack_state != CS42L84_JACK_NONE) {
        pwr |= CS42L84_PWR_HP_EN;
    }
    if (enable) {
        pwr |= CS42L84_PWR_ADC_EN;
    }
    st = cs_write(codec, CS42L84_REG_PWR_CTL, pwr);
    if (st != APPLE_AUD_OK) return st;

    codec->mic_bias_active = enable;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_cs42l84_set_volume_ramped(apple_cs42l84_t *codec,
                                                   uint8_t target_vol) {
    if (!codec || !codec->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    if (codec->uses_16bit_regs) {
        codec->target_vol = target_vol;
        if (target_vol >= CS42L84_HP_VOL_MUTE_16BIT) {
            /* Mute request: always write -256 & clear DAC_CTL1_UNMUTE */
            apple_aud_status_t st = cs42l84_write_dac_vol16(codec, CS42L84_HP_VOL_MUTE);
            if (st != APPLE_AUD_OK) return st;
            st = cs_update_bits16(codec, CS42L84_REG16_DAC_CTL1, CS42L84_DAC_CTL1_UNMUTE, 0x00U);
            codec->last_vol_err = st;
            return st;
        }
        if (codec->jack_state == CS42L84_JACK_NONE &&
            (codec->stream_use & CS42L84_STREAM_PLAYBACK) == 0U) {
            /* Remember requested level while unplugged/idle; stay muted until playback */
            return APPLE_AUD_OK;
        }
        apple_aud_status_t st = cs42l84_write_dac_vol16(codec, target_vol);
        if (st != APPLE_AUD_OK) return st;
        if ((codec->stream_use & CS42L84_STREAM_PLAYBACK) != 0U) {
            st = cs_update_bits16(codec, CS42L84_REG16_DAC_CTL1,
                                  CS42L84_DAC_CTL1_UNMUTE, CS42L84_DAC_CTL1_UNMUTE);
            codec->last_vol_err = st;
        }
        return st;
    }

    uint8_t min_safe = cs42l84_min_safe_vol_for_impedance(codec->imp_class);
    uint8_t effective = (target_vol < min_safe) ? min_safe : target_vol;
    codec->target_vol = effective;

    if (codec->jack_state == CS42L84_JACK_NONE) {
        /* Keep muted when no jack is plugged in */
        return APPLE_AUD_OK;
    }

    /* Ramp smoothly in <= 16-code steps to prevent audible pops */
    for (uint32_t iter = 0; iter < 20U; ++iter) {
        if (codec->current_vol == effective) {
            break;
        }
        uint8_t next;
        if (codec->current_vol > effective) {
            uint8_t diff = (uint8_t)(codec->current_vol - effective);
            next = (diff > 16U) ? (uint8_t)(codec->current_vol - 16U) : effective;
        } else {
            uint8_t diff = (uint8_t)(effective - codec->current_vol);
            next = (diff > 16U) ? (uint8_t)(codec->current_vol + 16U) : effective;
        }

        apple_aud_status_t st = cs_write(codec, CS42L84_REG_HP_VOL_L, next);
        codec->last_vol_code = next;
        codec->last_vol_err  = st;
        if (st != APPLE_AUD_OK) return st;
        st = cs_write(codec, CS42L84_REG_HP_VOL_R, next);
        codec->last_vol_err  = st;
        if (st != APPLE_AUD_OK) return st;
        codec->current_vol = next;

        if (codec->i2c.delay_us && next != effective) {
            codec->i2c.delay_us(codec->i2c.ctx, 500U);
        }
    }

    return APPLE_AUD_OK;
}

static void cs42l84_classify_impedance(uint8_t imp_raw,
                                       uint32_t *ohms_out,
                                       apple_cs42l84_imp_class_t *class_out,
                                       uint8_t *gain_stage_out) {
    uint32_t measured_ohms = (uint32_t)imp_raw * 4U;
    apple_cs42l84_imp_class_t imp_class;
    uint8_t gain_stage;
    if (measured_ohms > 400U) {
        imp_class = CS42L84_IMP_HIGH;
        gain_stage = 0x02U; /* 3 Vrms high-impedance studio mode */
    } else if (measured_ohms >= 150U) {
        imp_class = CS42L84_IMP_MED;
        gain_stage = 0x01U; /* 2 Vrms medium-impedance mode */
    } else {
        imp_class = CS42L84_IMP_LOW;
        gain_stage = 0x00U; /* 1.25 Vrms low-impedance safe mode */
    }
    *ohms_out = measured_ohms;
    *class_out = imp_class;
    *gain_stage_out = gain_stage;
}

apple_aud_status_t apple_cs42l84_poll_jack(apple_cs42l84_t *codec,
                                           bool *changed_out) {
    if (!codec || !codec->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (changed_out) {
        *changed_out = false;
    }

    if (codec->uses_16bit_regs) {
        /* Clear sticky plug interrupt status (best-effort) & read real 0x1288 TSRS_PLUG_STATUS */
        uint8_t sticky = 0U;
        (void)cs_read16(codec, CS42L84_REG16_TSRS_PLUG_INT_STATUS, &sticky);

        uint8_t jstat = 0U;
        apple_aud_status_t st = cs_read16(codec, CS42L84_REG16_TSRS_PLUG_STATUS, &jstat);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        codec->last_plug_status_raw = jstat;

        uint8_t tip = (uint8_t)((jstat & (CS42L84_TS_PLUG | CS42L84_TS_UNPLUG)) >> CS42L84_TS_PLUG_SHIFT);
        uint8_t ring = (uint8_t)((jstat & (CS42L84_RS_PLUG | CS42L84_RS_UNPLUG)) >> CS42L84_RS_PLUG_SHIFT);

        if (tip == CS42L84_TSRS_PLUG) {
            bool need_detect = (codec->jack_state == CS42L84_JACK_NONE) ||
                               (ring == CS42L84_TSRS_PLUG && codec->ring_state != CS42L84_TSRS_PLUG);
            if (!need_detect) {
                codec->tip_state = tip;
                codec->ring_state = ring;
                return APPLE_AUD_OK;
            }

            apple_cs42l84_jack_state_t detected = CS42L84_JACK_NONE;
            bool mic_active = false;
            bool omtp_active = false;
            st = cs42l84_detect_hs16(codec, &detected, &mic_active, &omtp_active);
            if (st != APPLE_AUD_OK) {
                return st;
            }

            /* Re-check 0x1288 to invalidate detection if plug was removed mid-detect */
            uint8_t jstat2 = 0U;
            st = cs_read16(codec, CS42L84_REG16_TSRS_PLUG_STATUS, &jstat2);
            if (st != APPLE_AUD_OK) {
                return st;
            }
            codec->last_plug_status_raw = jstat2;
            uint8_t tip2 = (uint8_t)((jstat2 & (CS42L84_TS_PLUG | CS42L84_TS_UNPLUG)) >> CS42L84_TS_PLUG_SHIFT);
            uint8_t ring2 = (uint8_t)((jstat2 & (CS42L84_RS_PLUG | CS42L84_RS_UNPLUG)) >> CS42L84_RS_PLUG_SHIFT);

            if (tip2 != CS42L84_TSRS_PLUG) {
                if (codec->jack_state != CS42L84_JACK_NONE) {
                    (void)cs_update_bits16(codec, CS42L84_REG16_DAC_CTL1, CS42L84_DAC_CTL1_UNMUTE, 0x00U);
                    (void)cs42l84_write_dac_vol16(codec, CS42L84_HP_VOL_MUTE);
                    if ((codec->stream_use & CS42L84_STREAM_PLAYBACK) != 0U) {
                        (void)apple_cs42l84_stop_playback(codec);
                    }
                    if ((codec->stream_use & CS42L84_STREAM_CAPTURE) != 0U) {
                        (void)apple_cs42l84_stop_capture(codec);
                    }
                    (void)cs_update_bits16(codec, CS42L84_REG16_TSRS_PLUG_INT_MASK,
                                           CS42L84_TSRS_PLUG_VAL_MASK,
                                           (uint8_t)(CS42L84_RS_PLUG | CS42L84_RS_UNPLUG));
                }
                (void)cs42l84_revert_hs16(codec);
                detected = CS42L84_JACK_NONE;
                mic_active = false;
                omtp_active = false;
                tip2 = CS42L84_TSRS_UNPLUG;
                ring2 = CS42L84_TSRS_UNPLUG;
            } else {
                /* Unmask ring sense interrupts while plugged */
                (void)cs_update_bits16(codec, CS42L84_REG16_TSRS_PLUG_INT_MASK,
                                       CS42L84_TSRS_PLUG_VAL_MASK, 0x00U);

                /* Measure headphone load impedance (4 Ohm/LSB) & select analog output stage */
                uint8_t imp_raw16 = 0U;
                (void)cs_write16(codec, CS42L84_REG16_IMP_SENSE_CTL, 0x01U);
                if (cs_read16(codec, CS42L84_REG16_IMP_SENSE_VAL, &imp_raw16) == APPLE_AUD_OK) {
                    uint32_t ohms16 = 0U;
                    apple_cs42l84_imp_class_t cls16 = CS42L84_IMP_LOW;
                    uint8_t gain16 = 0U;
                    cs42l84_classify_impedance(imp_raw16, &ohms16, &cls16, &gain16);
                    codec->measured_ohms = ohms16;
                    codec->imp_class = cls16;
                    (void)cs_write16(codec, CS42L84_REG16_HP_GAIN_CTL, gain16);
                }
            }

            bool changed = (detected != codec->jack_state);
            codec->jack_state = detected;
            codec->tip_state = tip2;
            codec->ring_state = ring2;
            codec->mic_bias_active = mic_active;
            codec->omtp_pinout = omtp_active;
            if (detected != CS42L84_JACK_NONE && codec->target_vol < 0xFEU) {
                (void)cs42l84_write_dac_vol16(codec, codec->target_vol);
            }
            if (changed_out) {
                *changed_out = changed;
            }
            return APPLE_AUD_OK;
        }

        if (tip == CS42L84_TSRS_UNPLUG) {
            if (codec->jack_state == CS42L84_JACK_NONE) {
                codec->tip_state = CS42L84_TSRS_UNPLUG;
                codec->ring_state = CS42L84_TSRS_UNPLUG;
                return APPLE_AUD_OK;
            }

            /* Transitioning from plugged -> unplugged: mute DAC, stop blocks, revert HS */
            (void)cs_update_bits16(codec, CS42L84_REG16_DAC_CTL1, CS42L84_DAC_CTL1_UNMUTE, 0x00U);
            (void)cs42l84_write_dac_vol16(codec, CS42L84_HP_VOL_MUTE);
            if ((codec->stream_use & CS42L84_STREAM_PLAYBACK) != 0U) {
                (void)apple_cs42l84_stop_playback(codec);
            }
            if ((codec->stream_use & CS42L84_STREAM_CAPTURE) != 0U) {
                (void)apple_cs42l84_stop_capture(codec);
            }
            st = cs42l84_revert_hs16(codec);
            if (st != APPLE_AUD_OK) {
                return st;
            }
            /* Mask ring sense interrupts while unplugged */
            (void)cs_update_bits16(codec, CS42L84_REG16_TSRS_PLUG_INT_MASK,
                                   CS42L84_TSRS_PLUG_VAL_MASK,
                                   (uint8_t)(CS42L84_RS_PLUG | CS42L84_RS_UNPLUG));

            codec->jack_state = CS42L84_JACK_NONE;
            codec->tip_state = CS42L84_TSRS_UNPLUG;
            codec->ring_state = CS42L84_TSRS_UNPLUG;
            codec->mic_bias_active = false;
            codec->omtp_pinout = false;
            codec->current_vol = CS42L84_HP_VOL_MUTE;
            codec->measured_ohms = 0U;
            codec->imp_class = CS42L84_IMP_LOW;
            if (changed_out) {
                *changed_out = true;
            }
            return APPLE_AUD_OK;
        }

        /* CS42L84_TSRS_TRANS (1) or intermediate state: do NOT bounce jack_state! */
        return APPLE_AUD_OK;
    }

    uint8_t jstat = 0U;
    apple_aud_status_t st = cs_read(codec, CS42L84_REG_JACK_STATUS, &jstat);
    if (st != APPLE_AUD_OK) {
        return st;
    }

    apple_cs42l84_jack_state_t new_state = CS42L84_JACK_NONE;
    if ((jstat & CS42L84_JACK_PRESENT) != 0U) {
        uint8_t jtype = (uint8_t)((jstat & CS42L84_JACK_TYPE_MASK) >> CS42L84_JACK_TYPE_SHIFT);
        if (jtype == CS42L84_JACK_TYPE_HS) {
            new_state = CS42L84_JACK_HEADSET;
        } else if (jtype == CS42L84_JACK_TYPE_LINEOUT) {
            new_state = CS42L84_JACK_LINEOUT;
        } else {
            new_state = CS42L84_JACK_HEADPHONE;
        }
    }

    bool changed = (new_state != codec->jack_state);
    if (changed_out) {
        *changed_out = changed;
    }
    if (!changed) {
        return APPLE_AUD_OK;
    }

    if (new_state == CS42L84_JACK_NONE) {
        /* Jack removed: immediately mute HP output and disable mic bias */
        st = cs_write(codec, CS42L84_REG_HP_VOL_L, CS42L84_HP_VOL_MUTE);
        if (st != APPLE_AUD_OK) {
            if (changed_out) *changed_out = false;
            return st;
        }
        st = cs_write(codec, CS42L84_REG_HP_VOL_R, CS42L84_HP_VOL_MUTE);
        if (st != APPLE_AUD_OK) {
            if (changed_out) *changed_out = false;
            return st;
        }
        apple_cs42l84_jack_state_t prev_jack = codec->jack_state;
        codec->jack_state = CS42L84_JACK_NONE;
        st = apple_cs42l84_set_mic_bias(codec, false);
        if (st != APPLE_AUD_OK) {
            codec->jack_state = prev_jack;
            if (changed_out) *changed_out = false;
            return st;
        }
        codec->current_vol = CS42L84_HP_VOL_MUTE;
        codec->measured_ohms = 0U;
        codec->imp_class = CS42L84_IMP_LOW;
        return APPLE_AUD_OK;
    }

    /* Jack inserted (8-bit legacy path): read impedance sense register (4 Ohm/LSB) */
    uint8_t imp_raw = 0U;
    st = cs_read(codec, CS42L84_REG_JACK_IMPEDANCE, &imp_raw);
    if (st != APPLE_AUD_OK) {
        if (changed_out) *changed_out = false;
        return st;
    }

    uint32_t measured_ohms = 0U;
    apple_cs42l84_imp_class_t imp_class = CS42L84_IMP_LOW;
    uint8_t gain_stage = 0x00U;
    cs42l84_classify_impedance(imp_raw, &measured_ohms, &imp_class, &gain_stage);

    st = cs_write(codec, CS42L84_REG_HP_GAIN_RANGE, gain_stage);
    if (st != APPLE_AUD_OK) {
        if (changed_out) *changed_out = false;
        return st;
    }

    /* Enable mic bias automatically for 4-pole TRRS headsets */
    st = apple_cs42l84_set_mic_bias(codec, (new_state == CS42L84_JACK_HEADSET));
    if (st != APPLE_AUD_OK) {
        if (changed_out) *changed_out = false;
        return st;
    }

    /* Ramp up smoothly from MUTE to safe target volume */
    st = apple_cs42l84_set_volume_ramped(codec, codec->target_vol);
    if (st != APPLE_AUD_OK) {
        if (changed_out) *changed_out = false;
        return st;
    }

    /* Commit state only after all I2C configuration steps succeed so transient errors retry */
    codec->measured_ohms = measured_ohms;
    codec->imp_class = imp_class;
    codec->jack_state = new_state;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_cs42l84_shutdown(apple_cs42l84_t *codec) {
    if (!codec) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (!codec->initialized || !codec->i2c.write_reg) {
        return APPLE_AUD_OK;
    }

    if (codec->uses_16bit_regs) {
        apple_aud_status_t first_err = APPLE_AUD_OK;
        apple_aud_status_t st;

        st = cs_update_bits16(codec, CS42L84_REG16_DAC_CTL1, CS42L84_DAC_CTL1_UNMUTE, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

        st = cs42l84_write_dac_vol16(codec, CS42L84_HP_VOL_MUTE);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

        st = cs42l84_disable_pll16(codec);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

        st = cs_write16(codec, CS42L84_REG16_ASP_RX_EN, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
        st = cs_write16(codec, CS42L84_REG16_ASP_TX_EN, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
        st = cs_update_bits16(codec, CS42L84_REG16_ASP_CTL, CS42L84_ASP_CTL_BCLK_EN, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;
        st = cs_update_bits16(
            codec,
            CS42L84_REG16_MSM_BLOCK_EN2,
            (uint8_t)(CS42L84_MSM_BLOCK_EN2_ASP | CS42L84_MSM_BLOCK_EN2_BUS |
                      CS42L84_MSM_BLOCK_EN2_DAC | CS42L84_MSM_BLOCK_EN2_ADC),
            0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

        st = cs42l84_revert_hs16(codec);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

        st = cs_update_bits16(codec, CS42L84_REG16_MSM_BLOCK_EN3, CS42L84_MSM_BLOCK_EN3_TR_SENSE, 0x00U);
        if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) first_err = st;

        codec->stream_use = 0U;
        codec->pll_locked = false;
        codec->current_vol = CS42L84_HP_VOL_MUTE;
        codec->mic_bias_active = false;
        return first_err;
    }

    /* Smoothly ramp headphone volume down to mute to prevent pop on sleep/unload */
    if (codec->jack_state != CS42L84_JACK_NONE && codec->current_vol != CS42L84_HP_VOL_MUTE) {
        uint8_t saved_target = codec->target_vol;
        (void)apple_cs42l84_set_volume_ramped(codec, CS42L84_HP_VOL_MUTE);
        codec->target_vol = saved_target;
    }

    apple_aud_status_t st1 = cs_write(codec, CS42L84_REG_HP_VOL_L, CS42L84_HP_VOL_MUTE);
    apple_aud_status_t st2 = cs_write(codec, CS42L84_REG_HP_VOL_R, CS42L84_HP_VOL_MUTE);
    apple_aud_status_t st3 = cs_write(codec, CS42L84_REG_MIC_BIAS_CTL, 0x00U);
    apple_aud_status_t st4 = cs_write(codec, CS42L84_REG_ADC_CTL, 0x00U);
    apple_aud_status_t st5 = cs_write(codec, CS42L84_REG_PWR_CTL, 0x00U);

    codec->current_vol = CS42L84_HP_VOL_MUTE;
    codec->mic_bias_active = false;

    if (st1 != APPLE_AUD_OK) return st1;
    if (st2 != APPLE_AUD_OK) return st2;
    if (st3 != APPLE_AUD_OK) return st3;
    if (st4 != APPLE_AUD_OK) return st4;
    return st5;
}

/* ==========================================================================
 * Multi-Target ACPI SPB I2C Target Slot Routing
 * ========================================================================== */

bool apple_audio_spb_resolve_slot(apple_audio_soc_t soc,
                                  uint8_t bus,
                                  uint8_t addr,
                                  uint32_t *slot_out) {
    if (!slot_out) {
        return false;
    }

    if (addr == CS42L84_I2C_ADDR && bus == apple_cs42l84_i2c_bus_for_soc(soc)) {
        *slot_out = APPLE_AUDIO_SPB_SLOT_HEADPHONE;
        return true;
    }

    apple_amp_board_desc_t descs[APPLE_AUDIO_MAX_SPEAKERS];
    uint32_t amp_count = apple_mca_get_speaker_topology(soc, descs, APPLE_AUDIO_MAX_SPEAKERS);
    for (uint32_t i = 0; i < amp_count; ++i) {
        if (descs[i].i2c_bus == bus && descs[i].i2c_addr == addr) {
            uint32_t slot = APPLE_AUDIO_SPB_SLOT_AMP_BASE + i;
            if (slot < APPLE_AUDIO_MAX_I2C_TARGETS) {
                *slot_out = slot;
                return true;
            }
        }
    }

    return false;
}

uint32_t apple_audio_spb_expected_target_count(apple_audio_soc_t soc) {
    uint32_t amp_count = apple_mca_get_speaker_topology(soc, NULL, 0U);
    return APPLE_AUDIO_SPB_SLOT_AMP_BASE + amp_count;
}

uint32_t apple_audio_spb_speaker_slot_mask(apple_audio_soc_t soc) {
    uint32_t amp_count = apple_mca_get_speaker_topology(soc, NULL, 0U);
    uint32_t mask = 0U;
    for (uint32_t i = 0; i < amp_count; ++i) {
        uint32_t slot = APPLE_AUDIO_SPB_SLOT_AMP_BASE + i;
        if (slot < APPLE_AUDIO_MAX_I2C_TARGETS) {
            mask |= (1U << slot);
        }
    }
    return mask;
}

bool apple_audio_spb_speaker_targets_ready(apple_audio_soc_t soc,
                                           uint32_t open_slot_mask) {
    uint32_t req = apple_audio_spb_speaker_slot_mask(soc);
    return (req != 0U) && ((open_slot_mask & req) == req);
}

bool apple_audio_spb_headphone_target_ready(uint32_t open_slot_mask) {
    return (open_slot_mask & (1U << APPLE_AUDIO_SPB_SLOT_HEADPHONE)) != 0U;
}

apple_aud_status_t apple_sn012776_lock_unready_array(apple_sn012776_array_t *arr,
                                                     apple_audio_soc_t soc,
                                                     const apple_i2c_ops_t *i2c) {
    if (!arr) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_aud_memzero(arr, sizeof(*arr));
    arr->soc = soc;
    if (i2c) {
        arr->i2c = *i2c;
    }
    arr->emergency_muted = true;

    apple_amp_board_desc_t descs[APPLE_AUDIO_MAX_SPEAKERS];
    arr->amp_count = apple_mca_get_speaker_topology(soc, descs, APPLE_AUDIO_MAX_SPEAKERS);

    for (uint32_t i = 0; i < arr->amp_count; ++i) {
        apple_sn012776_amp_t *amp = &arr->amps[i];
        amp->desc = descs[i];
        amp->pwr_ctrl = SN012776_PWR_MODE_MUTE;
        amp->dvc_attenuation = SN012776_DVC_MUTE;
        amp->muted = true;
        amp->emergency_latched = true;
        amp->initialized = false;

        /* Best-effort hardware mute on any reachable speaker amp target */
        if (arr->i2c.write_reg) {
            (void)sn_write(arr, amp, SN012776_REG_DVC, SN012776_DVC_MUTE);
            (void)sn_write(arr, amp, SN012776_REG_PWR_CTRL, SN012776_PWR_MODE_MUTE);
        }
    }

    return APPLE_AUD_OK;
}
