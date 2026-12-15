/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Mandatory Real-Time Speaker Protection DSP — Core Implementation
 *
 * 100% pure freestanding integer / fixed-point C11 (zero float, zero libm).
 */

#include "apple_speaker_dsp.h"
#include "apple_codecs.h"
#include "apple_mca.h"

/* ==========================================================================
 * Exact Precomputed Q28 4th-Order Sub-Sonic (BW4) & Crossover (LR4) Biquads
 *   - All HPF biquads enforce exact DC null: b0 + b1 + b2 == 0.
 *   - All LPF biquads enforce exact unity DC gain: b0 + b1 + b2 == Q28 + a1 + a2.
 *   - Woofer Sub-Sonic HPF (4th-order Butterworth, -24 dB/oct):
 *       Stage 1 uses Q = 0.541196 (max gain 1.0000 -> zero intermediate clipping!)
 *       followed by Stage 2 Q = 1.306563 (combined passband maximally flat 0 dB):
 *       * MacBook Air 15" 6-spk (J715/J415): 95 Hz BW4 (-40 dB @ 30 Hz, -16 dB @ 60 Hz)
 *       * MacBook Air 13" 4-spk (J413/T8132): 80 Hz BW4 (-34 dB @ 30 Hz, -10 dB @ 60 Hz)
 *       * MacBook Pro 6-spk (T6040/T6041):    65 Hz BW4 (-27 dB @ 30 Hz, -4.6 dB @ 60 Hz)
 *   - Complementary Crossover (4th-order Linkwitz-Riley, -24 dB/oct, 0 deg phase):
 *       Cascades two identical 2nd-order Butterworth (Q = 0.7071) stages on both
 *       woofer LPF and tweeter HPF -> strictly in-phase (no polarity inversion),
 *       W + T sum flat within +/-0.01 dB, and >113 dB tweeter bass rejection @ 80 Hz:
 *       * MacBook Air 15" (J715/J415): 2200 Hz LR4
 *       * MacBook Air 13" & Pro:       2100 Hz LR4
 * ========================================================================== */
static inline bool dsp_soc_is_air_15_6spk(apple_audio_soc_t soc) {
    return (soc == APPLE_SOC_T8132_J715 || soc == APPLE_SOC_T8112_J415);
}

static inline bool dsp_soc_is_air_13_4spk(apple_audio_soc_t soc) {
    return (soc == APPLE_SOC_T8112_J413 || soc == APPLE_SOC_T8132);
}

static bool dsp_load_hpf_coeffs(apple_dsp_biquad_t *bq1,
                                apple_dsp_biquad_t *bq2,
                                apple_audio_soc_t soc,
                                apple_spk_role_t role,
                                uint32_t sample_rate_hz) {
    apple_aud_memzero(bq1, sizeof(*bq1));
    apple_aud_memzero(bq2, sizeof(*bq2));

    if (role == APPLE_SPK_ROLE_TWEETER) {
        if (dsp_soc_is_air_15_6spk(soc)) {
            if (sample_rate_hz == 96000U) {
                /* 15" Air tweeter LR4 HPF: fc = 2200 Hz @ 96 kHz (2x BW2 Q = 0.7071) */
                bq1->b0_q28 =  242446727;
                bq1->b1_q28 = -484893454;
                bq1->b2_q28 =  242446727;
                bq1->a1_q28 = -482371417;
                bq1->a2_q28 =  218980035;
            } else {
                /* 15" Air tweeter LR4 HPF: fc = 2200 Hz @ 48 kHz (2x BW2 Q = 0.7071) */
                bq1->b0_q28 =  218938996;
                bq1->b1_q28 = -437877992;
                bq1->b2_q28 =  218938996;
                bq1->a1_q28 = -428672484;
                bq1->a2_q28 =  178648045;
            }
        } else {
            if (sample_rate_hz == 96000U) {
                /* 13" Air & Pro tweeter LR4 HPF: fc = 2100 Hz @ 96 kHz (2x BW2 Q = 0.7071) */
                bq1->b0_q28 =  243571877;
                bq1->b1_q28 = -487143754;
                bq1->b2_q28 =  243571877;
                bq1->a1_q28 = -484835828;
                bq1->a2_q28 =  221016224;
            } else {
                /* 13" Air & Pro tweeter LR4 HPF: fc = 2100 Hz @ 48 kHz (2x BW2 Q = 0.7071) */
                bq1->b0_q28 =  220981645;
                bq1->b1_q28 = -441963290;
                bq1->b2_q28 =  220981645;
                bq1->a1_q28 = -433507857;
                bq1->a2_q28 =  181983265;
            }
        }
        *bq2 = *bq1;
        return true;
    }

    if (dsp_soc_is_air_15_6spk(soc)) {
        if (sample_rate_hz == 96000U) {
            /* J715/J415 15" MacBook Air woofer sub-sonic HPF: 95 Hz BW4 @ 96 kHz */
            bq1->b0_q28 =  266899683; /* Stage 1: Q = 0.5412 (<= 0 dB everywhere) */
            bq1->b1_q28 = -533799366;
            bq1->b2_q28 =  266899683;
            bq1->a1_q28 = -533794206;
            bq1->a2_q28 =  265369068;

            bq2->b0_q28 =  267795666; /* Stage 2: Q = 1.3066 */
            bq2->b1_q28 = -535591332;
            bq2->b2_q28 =  267795666;
            bq2->a1_q28 = -535586156;
            bq2->a2_q28 =  267161053;
        } else {
            /* J715/J415 15" MacBook Air woofer sub-sonic HPF: 95 Hz BW4 @ 48 kHz */
            bq1->b0_q28 =  265376281; /* Stage 1: Q = 0.5412 (<= 0 dB everywhere) */
            bq1->b1_q28 = -530752562;
            bq1->b2_q28 =  265376281;
            bq1->a1_q28 = -530732043;
            bq1->a2_q28 =  262337626;

            bq2->b0_q28 =  267153767; /* Stage 2: Q = 1.3066 */
            bq2->b1_q28 = -534307534;
            bq2->b2_q28 =  267153767;
            bq2->a1_q28 = -534286877;
            bq2->a2_q28 =  265892735;
        }
        return true;
    }

    if (dsp_soc_is_air_13_4spk(soc)) {
        if (sample_rate_hz == 96000U) {
            /* J413/T8132 13" MacBook Air woofer sub-sonic HPF: 80 Hz BW4 @ 96 kHz */
            bq1->b0_q28 =  267141347; /* Stage 1: Q = 0.5412 */
            bq1->b1_q28 = -534282694;
            bq1->b2_q28 =  267141347;
            bq1->a1_q28 = -534279031;
            bq1->a2_q28 =  265850899;

            bq2->b0_q28 =  267896827; /* Stage 2: Q = 1.3066 */
            bq2->b1_q28 = -535793654;
            bq2->b2_q28 =  267896827;
            bq2->a1_q28 = -535789981;
            bq2->a2_q28 =  267361870;
        } else {
            /* J413/T8132 13" MacBook Air woofer sub-sonic HPF: 80 Hz BW4 @ 48 kHz */
            bq1->b0_q28 =  265856028; /* Stage 1: Q = 0.5412 */
            bq1->b1_q28 = -531712056;
            bq1->b2_q28 =  265856028;
            bq1->a1_q28 = -531697479;
            bq1->a2_q28 =  263291178;

            bq2->b0_q28 =  267356697; /* Stage 2: Q = 1.3066 */
            bq2->b1_q28 = -534713394;
            bq2->b2_q28 =  267356697;
            bq2->a1_q28 = -534698735;
            bq2->a2_q28 =  266292598;
        }
        return true;
    }

    if (sample_rate_hz == 96000U) {
        /* 6-speaker MacBook Pro woofer sub-sonic HPF: 65 Hz BW4 @ 96 kHz */
        bq1->b0_q28 =  267383320; /* Stage 1: Q = 0.5412 */
        bq1->b1_q28 = -534766640;
        bq1->b2_q28 =  267383320;
        bq1->a1_q28 = -534764220;
        bq1->a2_q28 =  266333603;

        bq2->b0_q28 =  267997935; /* Stage 2: Q = 1.3066 */
        bq2->b1_q28 = -535995870;
        bq2->b2_q28 =  267997935;
        bq2->a1_q28 = -535993444;
        bq2->a2_q28 =  267562839;
    } else {
        /* 6-speaker MacBook Pro woofer sub-sonic HPF: 65 Hz BW4 @ 48 kHz */
        bq1->b0_q28 =  266336998; /* Stage 1: Q = 0.5412 */
        bq1->b1_q28 = -532673996;
        bq1->b2_q28 =  266336998;
        bq1->a1_q28 = -532664356;
        bq1->a2_q28 =  264248181;

        bq2->b0_q28 =  267559420; /* Stage 2: Q = 1.3066 */
        bq2->b1_q28 = -535118840;
        bq2->b2_q28 =  267559420;
        bq2->a1_q28 = -535109155;
        bq2->a2_q28 =  266693069;
    }
    return true;
}

static bool dsp_load_lpf_coeffs(apple_dsp_biquad_t *bq1,
                                apple_dsp_biquad_t *bq2,
                                apple_audio_soc_t soc,
                                apple_spk_role_t role,
                                uint32_t sample_rate_hz) {
    apple_aud_memzero(bq1, sizeof(*bq1));
    apple_aud_memzero(bq2, sizeof(*bq2));

    if (role == APPLE_SPK_ROLE_TWEETER) {
        return false;
    }

    if (dsp_soc_is_air_15_6spk(soc)) {
        if (sample_rate_hz == 96000U) {
            /* 15" Air woofer LR4 LPF: fc = 2200 Hz @ 96 kHz (2x BW2 Q = 0.7071, unity DC) */
            bq1->b0_q28 =    1261019;
            bq1->b1_q28 =    2522036;
            bq1->b2_q28 =    1261019;
            bq1->a1_q28 = -482371417;
            bq1->a2_q28 =  218980035;
        } else {
            /* 15" Air woofer LR4 LPF: fc = 2200 Hz @ 48 kHz (2x BW2 Q = 0.7071, unity DC) */
            bq1->b0_q28 =    4602754;
            bq1->b1_q28 =    9205509;
            bq1->b2_q28 =    4602754;
            bq1->a1_q28 = -428672484;
            bq1->a2_q28 =  178648045;
        }
    } else {
        if (sample_rate_hz == 96000U) {
            /* 13" Air & Pro woofer LR4 LPF: fc = 2100 Hz @ 96 kHz (2x BW2 Q = 0.7071, unity DC) */
            bq1->b0_q28 =    1153963;
            bq1->b1_q28 =    2307926;
            bq1->b2_q28 =    1153963;
            bq1->a1_q28 = -484835828;
            bq1->a2_q28 =  221016224;
        } else {
            /* 13" Air & Pro woofer LR4 LPF: fc = 2100 Hz @ 48 kHz (2x BW2 Q = 0.7071, unity DC) */
            bq1->b0_q28 =    4227716;
            bq1->b1_q28 =    8455432;
            bq1->b2_q28 =    4227716;
            bq1->a1_q28 = -433507857;
            bq1->a2_q28 =  181983265;
        }
    }
    *bq2 = *bq1;
    return true;
}

static inline int32_t dsp_sat_i32(int64_t v) {
    if (v > (int64_t)APPLE_DSP_Q31_MAX) {
        return APPLE_DSP_Q31_MAX;
    }
    if (v < -(int64_t)APPLE_DSP_Q31_MAX) {
        return -APPLE_DSP_Q31_MAX;
    }
    return (int32_t)v;
}

static inline int32_t dsp_abs_i32(int32_t v) {
    if (v == (-APPLE_DSP_Q31_MAX - 1)) {
        return APPLE_DSP_Q31_MAX;
    }
    return (v < 0) ? -v : v;
}

static inline int32_t dsp_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Arithmetic right shift for signed 64-bit values (portable C11, UBSan-clean) */
static inline int64_t dsp_asr64(int64_t v, unsigned int shift) {
    if (shift == 0U) {
        return v;
    }
    if (shift >= 63U) {
        return (v < 0) ? -1 : 0;
    }
    if (v >= 0) {
        return (int64_t)((uint64_t)v >> shift);
    }
    uint64_t mag = (uint64_t)(-(v + 1)) + 1ULL;
    return -(int64_t)(mag >> shift);
}

static inline int32_t dsp_asr32(int32_t v, unsigned int shift) {
    return (int32_t)dsp_asr64((int64_t)v, shift);
}

static void dsp_trigger_trip(apple_speaker_dsp_t *dsp, uint32_t reason_flag) {
    uint32_t prev = dsp->trip_flags;
    dsp->trip_flags |= reason_flag;

    if (prev == SPEAKER_TRIP_NONE) {
        dsp->trip_ramp_remaining = APPLE_DSP_TRIP_RAMP_LEN;
    }

    if (!dsp->emergency_mute_sent || (dsp->trip_flags != prev)) {
        dsp->emergency_mute_sent = true;
        dsp->emergency_mute_count += 1U;
        if (dsp->emergency_mute_cb) {
            dsp->emergency_mute_cb(dsp->emergency_mute_ctx, dsp->trip_flags);
        }
    }
}

/* Round-to-nearest arithmetic right shift (eliminates truncation bias on low-level bass) */
static inline int64_t dsp_asr64_round(int64_t v, unsigned int shift) {
    if (shift == 0U || shift >= 62U) {
        return dsp_asr64(v, shift);
    }
    int64_t half = (int64_t)(1ULL << (shift - 1U));
    if (v >= 0) {
        if (v <= (INT64_MAX - half)) {
            v += half;
        }
    } else {
        if (v >= (INT64_MIN + half)) {
            v -= half;
        }
    }
    return dsp_asr64(v, shift);
}

/* Saturate intermediate biquad signals to +/-2.0 FS (+6.02 dB headroom):
 *   - Prevents internal IIR feedback clipping & limit-cycle lockup on 0 dBFS
 *     filter step/transient overshoots (up to ~1.35x FS on square/bass edges).
 *   - Strictly bounded so |b1*x| + |a1*y| + |z2| <= 6.90e18 < INT64_MAX (UBSan-safe). */
static inline int64_t dsp_sat_headroom_i64(int64_t v) {
    const int64_t lim = 2LL * (int64_t)APPLE_DSP_Q31_MAX;
    if (v > lim) {
        return lim;
    }
    if (v < -lim) {
        return -lim;
    }
    return v;
}

/* Transposed Direct Form II biquad with 64-bit Q59 state & +6 dB headroom (zero feedback clipping) */
static int64_t dsp_biquad_step_i64(apple_dsp_biquad_t *bq, int64_t x) {
    int64_t x_clamped = dsp_sat_headroom_i64(x);
    int64_t acc = (int64_t)bq->b0_q28 * x_clamped + bq->z1_q59;
    int64_t y = dsp_sat_headroom_i64(dsp_asr64_round(acc, 28U));

    bq->z1_q59 = (int64_t)bq->b1_q28 * x_clamped
               - (int64_t)bq->a1_q28 * y
               + bq->z2_q59;
    bq->z2_q59 = (int64_t)bq->b2_q28 * x_clamped
               - (int64_t)bq->a2_q28 * y;

    return y;
}

static void dsp_init_channel_defaults(apple_dsp_chan_t *ch,
                                      apple_audio_soc_t soc,
                                      apple_spk_role_t role,
                                      apple_spk_side_t side,
                                      uint32_t sample_rate_hz) {
    apple_aud_memzero(ch, sizeof(*ch));

    ch->cfg.role = role;
    ch->cfg.side = side;

    if (role == APPLE_SPK_ROLE_TWEETER) {
        /* Tweeter: strict -9 dBFS peak ceiling (~0.354 full scale) and fast
         * micro-coil thermal rise so sustained overdrive triggers soft
         * attenuation at 75 deg C and hard trip at 105 deg C.
         */
        ch->cfg.peak_ceiling_q31      = 760217600;  /* ~0.354 * INT32_MAX (-9.0 dBFS) */
        ch->cfg.dc_fault_thresh_q31   = 322122547;  /* ~0.15 full-scale DC */
        ch->cfg.dc_ema_shift          = (sample_rate_hz == 96000U)
                                            ? APPLE_DSP_DC_EMA_SHIFT_96K
                                            : APPLE_DSP_DC_EMA_SHIFT_48K; /* 12 @ 48k -> fc = 1.86 Hz */
        ch->cfg.dc_fault_hold_samples = (sample_rate_hz / 10U); /* 100 ms sustained DC (4800 @ 48 kHz) */
        /* Symmetric true-RMS voice-coil thermal integrator (~1.37 s tau @ 48/96 kHz,
         * ~450,000 mC full-scale rise after -9 dBFS limiter ceiling: 0.354^2 * 3,600,000
         * = 451,138 mC, matching woofer's 0.707^2 * 900,000 = 450,000 mC).
         * Bright game SFX smoothly engages progressive soft foldback (75 C -> 0.60x)
         * instead of tripping in 0.3 s, while sustained continuous full-scale overdrive
         * still hard-trips OVER_TEMP (105 C) cleanly (~1.15 s) and protects the coil. */
        ch->cfg.thermal_attack_shift  = (sample_rate_hz == 96000U) ? 17U : 16U;
        ch->cfg.thermal_release_shift = (sample_rate_hz == 96000U) ? 17U : 16U;
        ch->cfg.thermal_rth_mc        = 3600000;    /* ~450,000 mC after -9 dBFS ceiling (0.1253x pwr) */
        ch->cfg.thermal_soft_start_mc  = 75000;      /* 75.0 deg C soft attenuation start */
        ch->cfg.thermal_hard_trip_mc   = 105000;     /* 105.0 deg C hard safety trip */
        ch->cfg.thermal_min_gain_q30   = 644245094;  /* 0.60x (-4.4 dB soft floor) */
        ch->cfg.excursion_lpf_shift    = 0U;         /* Tweeters rely on LR4 2.1/2.2 kHz crossover HPF */
        ch->cfg.excursion_limit_q31    = 0;
        ch->cfg.excursion_min_gain_q30 = APPLE_DSP_Q30_ONE;
        ch->cfg.channel_trim_q30       = APPLE_DSP_Q30_ONE;
    } else {
        /* Woofer: -3 dBFS peak ceiling (~0.707 full scale), BW4 sub-sonic HPF,
         * and split-band low-frequency cone excursion guard to prevent mechanical bottoming.
         */
        ch->cfg.peak_ceiling_q31       = 1518500250; /* ~0.7071 * INT32_MAX (-3.0 dBFS) */
        ch->cfg.dc_fault_thresh_q31    = 429496729;  /* ~0.20 full-scale DC */
        ch->cfg.dc_ema_shift           = (sample_rate_hz == 96000U)
                                             ? APPLE_DSP_DC_EMA_SHIFT_96K
                                             : APPLE_DSP_DC_EMA_SHIFT_48K; /* 12 @ 48k -> fc = 1.86 Hz */
        ch->cfg.dc_fault_hold_samples  = (sample_rate_hz / 10U); /* 100 ms sustained DC (4800 @ 48 kHz) */
        /* Symmetric true-RMS woofer thermal integrator (~683 ms tau @ 48/96 kHz):
         * allows continuous loud music at 100% volume with smooth soft thermal foldback
         * while still hard-tripping on sustained full-scale continuous overdrive (< 0.90 s). */
        ch->cfg.thermal_attack_shift   = (sample_rate_hz == 96000U) ? 16U : 15U;
        ch->cfg.thermal_release_shift  = (sample_rate_hz == 96000U) ? 16U : 15U;
        ch->cfg.thermal_rth_mc         = 900000;     /* At ceiling sine (0.25 pwr) & 0.6x floor -> ~106 C > 105 C */
        ch->cfg.thermal_soft_start_mc  = 75000;      /* 75.0 deg C soft attenuation start */
        ch->cfg.thermal_hard_trip_mc   = 105000;     /* 105.0 deg C hard safety trip */
        ch->cfg.thermal_min_gain_q30   = 644245094;  /* 0.60x (-4.4 dB soft floor) */
        if (dsp_soc_is_air_15_6spk(soc)) {
            /* J715 (M4) & J415 (M2) 15" MacBook Air 6-speaker chassis uses 2 in-phase
             * force-cancelling micro-woofers per side (+6.0 dB coupled acoustic sum plus
             * +1.5 dB 0x0F/0x0C amp gain offset). Apply a static -4.5 dB per-woofer
             * calibration trim (0.5957x Q30) so paired woofers stay tonally balanced at
             * EVERY volume while cutting cone excursion 40% and voice-coil heat 65%,
             * backed by the <240 Hz Air split-band excursion guard. */
            ch->cfg.excursion_lpf_shift    = (sample_rate_hz == 96000U) ? 6U : 5U; /* ~240 Hz split-band */
            ch->cfg.excursion_limit_q31    = 558345748; /* 0.26 full-scale (-11.7 dBFS) bass limit */
            ch->cfg.excursion_min_gain_q30 = 322122547; /* 0.30x (-10.5 dB bass excursion floor) */
            ch->cfg.channel_trim_q30       = 639568452; /* -4.5 dB per woofer (2x coupled -> balanced) */
        } else if (dsp_soc_is_air_13_4spk(soc)) {
            /* J413/T8132 13" MacBook Air hinge micro-woofers have small Xmax (~0.35 mm):
             * guard low-frequency excursion across <240 Hz with a tighter 0.25 FS (-12 dBFS)
             * ceiling so heavy bass never mechanically knocks/bottoms out the voice coil! */
            ch->cfg.excursion_lpf_shift    = (sample_rate_hz == 96000U) ? 6U : 5U; /* ~240 Hz split-band */
            ch->cfg.excursion_limit_q31    = 536870912; /* 0.25 full-scale (-12 dBFS) bass limit */
            ch->cfg.excursion_min_gain_q30 = 322122547; /* 0.30x (-10.5 dB bass excursion floor) */
            ch->cfg.channel_trim_q30       = APPLE_DSP_Q30_ONE;
        } else {
            ch->cfg.excursion_lpf_shift    = (sample_rate_hz == 96000U) ? 7U : 6U; /* ~120 Hz split-band */
            ch->cfg.excursion_limit_q31    = 751619276; /* 0.35 full-scale sustained bass limit */
            ch->cfg.excursion_min_gain_q30 = 429496730; /* 0.40x (-8 dB excursion floor) */
            ch->cfg.channel_trim_q30       = APPLE_DSP_Q30_ONE;
        }
    }

    ch->has_hpf2           = dsp_load_hpf_coeffs(&ch->hpf, &ch->hpf2, soc, role, sample_rate_hz);
    ch->has_lpf            = dsp_load_lpf_coeffs(&ch->lpf, &ch->lpf2, soc, role, sample_rate_hz);
    ch->has_lpf2           = ch->has_lpf;
    ch->mute_gain_q30      = APPLE_DSP_Q30_ONE;
    ch->excursion_gain_q30 = APPLE_DSP_Q30_ONE;
    for (uint32_t k = 0U; k < APPLE_DSP_LOOKAHEAD_LEN; ++k) {
        ch->la_req_q30[k] = APPLE_DSP_Q30_ONE;
    }
    ch->lim_gain_q30       = APPLE_DSP_Q30_ONE;
    ch->thermal_gain_q30   = APPLE_DSP_Q30_ONE;
    ch->coil_temp_mc       = APPLE_DSP_AMBIENT_TEMP_MC;
    ch->peak_temp_mc       = APPLE_DSP_AMBIENT_TEMP_MC;
}

apple_aud_status_t apple_speaker_dsp_init(apple_speaker_dsp_t *dsp,
                                          apple_audio_soc_t soc,
                                          uint32_t sample_rate_hz,
                                          apple_dsp_emergency_mute_fn mute_cb,
                                          void *mute_ctx) {
    if (!dsp) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (sample_rate_hz != 48000U && sample_rate_hz != 96000U) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    apple_aud_memzero(dsp, sizeof(*dsp));
    dsp->soc = soc;
    dsp->sample_rate_hz = sample_rate_hz;
    dsp->emergency_mute_cb = mute_cb;
    dsp->emergency_mute_ctx = mute_ctx;
    dsp->master_gain_target_q30 = APPLE_DSP_Q30_ONE;
    /* 10 ms smooth mute/unmute linear ramp (480 samples @ 48 kHz, 960 @ 96 kHz) */
    uint32_t ramp_samples = sample_rate_hz / 100U;
    dsp->master_ramp_step_q30 = (int32_t)(APPLE_DSP_Q30_ONE / (int32_t)ramp_samples);
    dsp->soft_muted = false;

    apple_amp_board_desc_t descs[APPLE_AUDIO_MAX_SPEAKERS];
    dsp->num_channels = apple_mca_get_speaker_topology(soc, descs, APPLE_AUDIO_MAX_SPEAKERS);

    for (uint32_t i = 0; i < dsp->num_channels; ++i) {
        dsp_init_channel_defaults(&dsp->ch[i], soc, descs[i].role, descs[i].side, sample_rate_hz);
    }

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_speaker_dsp_reset_trip(apple_speaker_dsp_t *dsp) {
    if (!dsp) {
        return APPLE_AUD_ERR_INVALID;
    }

    dsp->trip_flags = SPEAKER_TRIP_NONE;
    dsp->trip_ramp_remaining = 0U;
    dsp->emergency_mute_sent = false;

    for (uint32_t i = 0; i < dsp->num_channels; ++i) {
        apple_dsp_chan_t *c = &dsp->ch[i];
        c->hpf.z1_q59 = 0;
        c->hpf.z2_q59 = 0;
        c->hpf2.z1_q59 = 0;
        c->hpf2.z2_q59 = 0;
        c->lpf.z1_q59 = 0;
        c->lpf.z2_q59 = 0;
        c->lpf2.z1_q59 = 0;
        c->lpf2.z2_q59 = 0;
        c->dc_ema_q31 = 0;
        c->dc_fault_count = 0U;
        c->excursion_lpf_q31 = 0;
        c->excursion_env_q31 = 0;
        c->excursion_hold_samples = 0U;
        c->excursion_gain_q30 = APPLE_DSP_Q30_ONE;
        c->excursion_limiting_active = false;
        /* Always restart at 0 gain after trip reset so recovery uses smooth 10 ms fade-in */
        c->mute_gain_q30 = 0;
        apple_aud_memzero(c->la_buf, sizeof(c->la_buf));
        for (uint32_t k = 0U; k < APPLE_DSP_LOOKAHEAD_LEN; ++k) {
            c->la_req_q30[k] = APPLE_DSP_Q30_ONE;
        }
        c->la_idx = 0U;
        c->lim_gain_q30 = APPLE_DSP_Q30_ONE;
        c->lim_hold_samples = 0U;
        c->rms_power_q30 = 0;
        c->coil_temp_mc = APPLE_DSP_AMBIENT_TEMP_MC;
        c->thermal_gain_q30 = APPLE_DSP_Q30_ONE;
        c->thermal_limiting_active = false;
    }

    return APPLE_AUD_OK;
}

static int32_t dsp_decay_exp_i32(int32_t val, uint32_t samples, uint32_t shift) {
    if (val == 0 || samples == 0U || shift == 0U || shift >= 30U) {
        return val;
    }
    bool neg = (val < 0);
    uint64_t mag = neg ? ((val == (-APPLE_DSP_Q31_MAX - 1)) ? 0x80000000ULL : (uint64_t)(-val))
                       : (uint64_t)val;
    uint32_t tau = 1U << shift;
    /* Each full tau chunk decays by 1/e ~= 0.3678794 (395007549 / 2^30) */
    while (samples >= tau && mag > 0ULL) {
        mag = (mag * 395007549ULL) >> 30U;
        samples -= tau;
    }
    /* Sub-tau remainder: bounded <= 32 fixed-point Euler sub-steps (<= 0.3% error) */
    uint32_t sub_max = (tau >= 32U) ? (tau >> 5U) : 1U;
    while (samples > 0U && mag > 0ULL) {
        uint32_t step = (samples > sub_max) ? sub_max : samples;
        uint64_t dec = (mag * (uint64_t)step) >> shift;
        if (dec == 0ULL) {
            dec = 1ULL;
        }
        mag = (mag > dec) ? (mag - dec) : 0ULL;
        samples -= step;
    }
    if (mag > (uint64_t)APPLE_DSP_Q31_MAX) {
        mag = (uint64_t)APPLE_DSP_Q31_MAX;
    }
    return neg ? -(int32_t)mag : (int32_t)mag;
}

bool apple_speaker_dsp_try_recover(apple_speaker_dsp_t *dsp,
                                   uint32_t elapsed_ms,
                                   bool hw_latches_clear) {
    if (!dsp || dsp->num_channels == 0U) {
        return false;
    }
    if (dsp->trip_flags == SPEAKER_TRIP_NONE) {
        return true;
    }

    uint32_t rate = (dsp->sample_rate_hz != 0U) ? dsp->sample_rate_hz : 48000U;
    uint64_t cool_samples64 = ((uint64_t)elapsed_ms * (uint64_t)rate) / 1000ULL;
    uint32_t cool_samples = (cool_samples64 > 0x3FFFFFFFULL) ? 0x3FFFFFFFU : (uint32_t)cool_samples64;

    bool all_cool_and_clear = hw_latches_clear;
    for (uint32_t i = 0U; i < dsp->num_channels; ++i) {
        apple_dsp_chan_t *c = &dsp->ch[i];
        if (cool_samples > 0U) {
            c->rms_power_q30 = dsp_decay_exp_i32(
                c->rms_power_q30, cool_samples, c->cfg.thermal_release_shift);
            if (c->rms_power_q30 < 0) {
                c->rms_power_q30 = 0;
            }
            uint32_t dc_shift = (c->cfg.dc_ema_shift > 0U)
                                    ? c->cfg.dc_ema_shift
                                    : APPLE_DSP_DC_EMA_SHIFT_48K;
            c->dc_ema_q31 = dsp_decay_exp_i32(c->dc_ema_q31, cool_samples, dc_shift);
            if (dsp_abs_i32(c->dc_ema_q31) <= c->cfg.dc_fault_thresh_q31) {
                c->dc_fault_count = (c->dc_fault_count > cool_samples)
                                        ? (c->dc_fault_count - cool_samples)
                                        : 0U;
            }
        }

        int32_t temp_rise_mc = (int32_t)dsp_asr64(
            (int64_t)c->rms_power_q30 * (int64_t)c->cfg.thermal_rth_mc, 30U);
        c->coil_temp_mc = APPLE_DSP_AMBIENT_TEMP_MC + temp_rise_mc;

        /* Require 10 deg C thermal hysteresis below soft_knee (75 C - 10 C = 65 C) */
        int32_t recover_temp_mc = c->cfg.thermal_soft_start_mc - 10000;
        if (c->coil_temp_mc >= recover_temp_mc) {
            all_cool_and_clear = false;
        }
        if ((dsp->trip_flags & SPEAKER_TRIP_DC_FAULT) != 0U) {
            if (dsp_abs_i32(c->dc_ema_q31) >= (c->cfg.dc_fault_thresh_q31 / 2) ||
                c->dc_fault_count > 0U) {
                all_cool_and_clear = false;
            }
        }
    }

    if (!all_cool_and_clear) {
        return false;
    }

    /* Recover cleanly: clear trip latch & transient filter/limiter state, keep honest
     * modeled coil thermal memory, and start mute_gain_q30 at 0 for smooth 10 ms fade-in! */
    dsp->trip_flags          = SPEAKER_TRIP_NONE;
    dsp->trip_ramp_remaining = 0U;
    dsp->emergency_mute_sent = false;
    for (uint32_t i = 0U; i < dsp->num_channels; ++i) {
        apple_dsp_chan_t *c = &dsp->ch[i];
        c->hpf.z1_q59 = 0;
        c->hpf.z2_q59 = 0;
        c->hpf2.z1_q59 = 0;
        c->hpf2.z2_q59 = 0;
        c->lpf.z1_q59 = 0;
        c->lpf.z2_q59 = 0;
        c->lpf2.z1_q59 = 0;
        c->lpf2.z2_q59 = 0;
        c->dc_fault_count = 0U;
        c->excursion_lpf_q31 = 0;
        c->excursion_env_q31 = 0;
        c->excursion_hold_samples = 0U;
        c->excursion_gain_q30 = APPLE_DSP_Q30_ONE;
        c->excursion_limiting_active = false;
        c->mute_gain_q30 = 0;
        apple_aud_memzero(c->la_buf, sizeof(c->la_buf));
        for (uint32_t k = 0U; k < APPLE_DSP_LOOKAHEAD_LEN; ++k) {
            c->la_req_q30[k] = APPLE_DSP_Q30_ONE;
        }
        c->la_idx = 0U;
        c->lim_gain_q30 = APPLE_DSP_Q30_ONE;
        c->lim_hold_samples = 0U;
        c->thermal_gain_q30 = APPLE_DSP_Q30_ONE;
        c->thermal_limiting_active = false;
    }
    return true;
}

apple_aud_status_t apple_speaker_dsp_set_master_gain(apple_speaker_dsp_t *dsp,
                                                     int32_t gain_q30) {
    if (!dsp) {
        return APPLE_AUD_ERR_INVALID;
    }
    /* Strict safety cap: software gain may NEVER exceed 0 dB (APPLE_DSP_Q30_ONE) */
    dsp->master_gain_target_q30 = dsp_clamp_i32(gain_q30, 0, APPLE_DSP_Q30_ONE);
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_speaker_dsp_set_mute(apple_speaker_dsp_t *dsp, bool muted) {
    if (!dsp) {
        return APPLE_AUD_ERR_INVALID;
    }
    dsp->soft_muted = muted;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_speaker_dsp_start_fade_in(apple_speaker_dsp_t *dsp) {
    if (!dsp) {
        return APPLE_AUD_ERR_INVALID;
    }
    for (uint32_t i = 0; i < dsp->num_channels; ++i) {
        dsp->ch[i].mute_gain_q30          = 0;
        dsp->ch[i].dc_ema_q31             = 0;
        dsp->ch[i].dc_fault_count         = 0U;
        dsp->ch[i].excursion_hold_samples = 0U;
        dsp->ch[i].lim_hold_samples       = 0U;
    }
    return APPLE_AUD_OK;
}

int32_t apple_dsp_f32_bits_to_q31(uint32_t f32_bits) {
    uint32_t sign = f32_bits >> 31;
    uint32_t exp  = (f32_bits >> 23) & 0xFFU;
    uint32_t frac = f32_bits & 0x007FFFFFU;

    if (exp == 0xFFU) {
        if (frac != 0U) {
            /* NaN -> silence (hardware safety: never feed NaN into speakers) */
            return 0;
        }
        return sign ? -APPLE_DSP_Q31_MAX : APPLE_DSP_Q31_MAX;
    }
    if (exp == 0U) {
        /* Zero or subnormal -> silence */
        return 0;
    }

    int32_t e = (int32_t)exp - 127;
    if (e >= 0) {
        /* Magnitude >= 1.0 -> hard clamp to +/- Q31_MAX */
        return sign ? -APPLE_DSP_Q31_MAX : APPLE_DSP_Q31_MAX;
    }
    if (e < -31) {
        return 0;
    }

    uint32_t mant = 0x00800000U | frac;
    int32_t shift = e + 8; /* range [-23, +7] */
    uint32_t mag = (shift >= 0)
                       ? (mant << (uint32_t)shift)
                       : (mant >> (uint32_t)(-shift));
    if (mag > (uint32_t)APPLE_DSP_Q31_MAX) {
        mag = (uint32_t)APPLE_DSP_Q31_MAX;
    }
    return sign ? -(int32_t)mag : (int32_t)mag;
}

uint32_t apple_dsp_q31_to_f32_bits(int32_t q31) {
    if (q31 == 0) {
        return 0U;
    }

    uint32_t sign = (q31 < 0) ? 0x80000000U : 0U;
    uint32_t mag;
    if (q31 == (-APPLE_DSP_Q31_MAX - 1)) {
        mag = 0x80000000U;
    } else {
        mag = (uint32_t)((q31 < 0) ? -q31 : q31);
    }

    int32_t msb = 31;
    while (msb > 0 && ((mag & (1U << (uint32_t)msb)) == 0U)) {
        msb--;
    }

    uint32_t exp = (uint32_t)(msb + 96); /* msb - 31 + 127 */
    uint32_t frac = (msb > 23)
                        ? ((mag >> (uint32_t)(msb - 23)) & 0x007FFFFFU)
                        : ((mag << (uint32_t)(23 - msb)) & 0x007FFFFFU);
    return sign | (exp << 23) | frac;
}

/* Precomputed Q30 linear gain table for 0.0 dB .. -5.5 dB in 0.5 dB steps,
 * plus exact octave anchor at -6.0205999 dB (Q16.16 = 394566 -> 0.5x = 536870912U). */
static const uint32_t g_dsp_half_db_q30_lut[13] = {
    1073741824U, /*  0.0000 dB (1.0x) */
    1013672959U, /* -0.5000 dB */
     956965047U, /* -1.0000 dB */
     903429699U, /* -1.5000 dB */
     852889186U, /* -2.0000 dB */
     805176158U, /* -2.5000 dB */
     760132506U, /* -3.0000 dB */
     717609032U, /* -3.5000 dB */
     677465115U, /* -4.0000 dB */
     639568452U, /* -4.5000 dB */
     603794769U, /* -5.0000 dB */
     570027556U, /* -5.5000 dB */
     536870912U, /* -6.0206 dB (exact 0.5x) */
};

static uint32_t dsp_interp_atten_q30(uint32_t rem_q16) {
    uint32_t idx = rem_q16 / 32768U; /* 0..12 */
    if (idx >= 11U) {
        /* Final segment: 360448 (-5.5 dB) .. 394566 (-6.0206 dB), span = 34118 */
        uint32_t frac = (rem_q16 > 360448U) ? (rem_q16 - 360448U) : 0U;
        if (frac > 34118U) {
            frac = 34118U;
        }
        uint64_t diff = (uint64_t)(g_dsp_half_db_q30_lut[11] - g_dsp_half_db_q30_lut[12]);
        return g_dsp_half_db_q30_lut[11] - (uint32_t)((diff * (uint64_t)frac) / 34118ULL);
    }
    uint32_t frac = rem_q16 & 32767U;
    uint64_t diff = (uint64_t)(g_dsp_half_db_q30_lut[idx] - g_dsp_half_db_q30_lut[idx + 1U]);
    return g_dsp_half_db_q30_lut[idx] - (uint32_t)((diff * (uint64_t)frac) >> 15U);
}

int32_t apple_dsp_db_q16_to_gain_q30(int32_t db_q16) {
    if (db_q16 <= (-96 * 65536)) {
        return 0;
    }
    if (db_q16 == 0) {
        return APPLE_DSP_Q30_ONE;
    }
    if (db_q16 < 0) {
        /* 6.0205999 dB in Q16.16 = 394566 -> exact factor of 0.5 (1 bit right shift).
         * Linearly interpolate between adjacent 0.5 dB anchors for <0.01 dB error
         * and strict monotonicity across the entire Q16.16 dB slider range. */
        uint32_t atten_q16 = (uint32_t)(-db_q16);
        uint32_t octaves = atten_q16 / 394566U;
        if (octaves >= 30U) {
            return 0;
        }
        uint32_t rem_q16 = atten_q16 % 394566U;
        uint32_t interp_q30 = dsp_interp_atten_q30(rem_q16);
        return (int32_t)(interp_q30 >> octaves);
    }

    /* Positive boost (for mic capture): clamp to +6.0 dB (<= APPLE_DSP_Q31_MAX) */
    uint32_t boost_q16 = (uint32_t)db_q16;
    if (boost_q16 >= 393216U) {
        return APPLE_DSP_Q31_MAX;
    }
    uint32_t step = (boost_q16 + 16384U) / 32768U;
    if (step >= 12U) {
        return APPLE_DSP_Q31_MAX;
    }
    uint64_t gain64 = (((uint64_t)APPLE_DSP_Q30_ONE) << 30U) / (uint64_t)g_dsp_half_db_q30_lut[step];
    if (gain64 > (uint64_t)APPLE_DSP_Q31_MAX) {
        return APPLE_DSP_Q31_MAX;
    }
    return (int32_t)gain64;
}

int32_t apple_dsp_db_q16_to_gain_q24(int32_t db_q16) {
    if (db_q16 <= (-96 * 65536)) {
        return 0;
    }
    if (db_q16 == 0) {
        return APPLE_DSP_Q24_ONE;
    }
    if (db_q16 < 0) {
        uint32_t atten_q16 = (uint32_t)(-db_q16);
        uint32_t octaves = atten_q16 / 394566U;
        if (octaves >= 24U) {
            return 0;
        }
        uint32_t rem_q16 = atten_q16 % 394566U;
        uint64_t interp_q30 = (uint64_t)dsp_interp_atten_q30(rem_q16);
        uint32_t shift = 6U + octaves;
        return (int32_t)((interp_q30 + (1ULL << (shift - 1U))) >> shift);
    }

    /* Positive boost: strictly monotonic pure-integer Q24 up to +24.0 dB (<= 1 << 28) */
    uint32_t boost_q16 = (uint32_t)db_q16;
    const uint32_t max_boost_q16 = 24U * 65536U;
    if (boost_q16 > max_boost_q16) {
        boost_q16 = max_boost_q16;
    }
    uint32_t octaves = boost_q16 / 394566U;
    uint32_t rem_q16 = boost_q16 % 394566U;
    uint64_t gain64;
    if (rem_q16 == 0U) {
        gain64 = ((uint64_t)APPLE_DSP_Q24_ONE) << octaves;
    } else {
        uint32_t atten_rem = 394566U - rem_q16;
        uint64_t interp_q30 = (uint64_t)dsp_interp_atten_q30(atten_rem);
        gain64 = ((interp_q30 << (octaves + 1U)) + 32ULL) >> 6U;
    }
    if (gain64 > (uint64_t)APPLE_DSP_Q24_MAX_GAIN) {
        return APPLE_DSP_Q24_MAX_GAIN;
    }
    return (int32_t)gain64;
}

static inline int16_t dsp_q31_to_pcm16(int64_t q31_val) {
    if (q31_val >= (int64_t)APPLE_DSP_Q31_MAX) {
        return 32767;
    }
    if (q31_val <= -(int64_t)APPLE_DSP_Q31_MAX) {
        return -32768;
    }
    int64_t rounded;
    if (q31_val >= 0) {
        rounded = (int64_t)(((uint64_t)q31_val + 32768ULL) >> 16);
    } else {
        uint64_t mag = (uint64_t)(-q31_val);
        rounded = -(int64_t)((mag + 32768ULL) >> 16);
    }
    if (rounded > 32767LL) {
        return 32767;
    }
    if (rounded < -32768LL) {
        return -32768;
    }
    return (int16_t)rounded;
}

apple_aud_status_t apple_audio_downmix_aop_3ch_f32_to_pcm16(
    const uint32_t *in_3ch_f32_bits,
    int16_t *out_pcm16,
    uint32_t num_frames,
    uint32_t out_channels,
    int32_t gain_q30,
    bool muted) {
    if (!in_3ch_f32_bits || !out_pcm16 || (out_channels != 1U && out_channels != 2U)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (num_frames == 0U) {
        return APPLE_AUD_OK;
    }

    int32_t eff_gain = muted ? 0 : dsp_clamp_i32(gain_q30, 0, APPLE_DSP_Q31_MAX);
    if (eff_gain == 0) {
        size_t total = (size_t)num_frames * (size_t)out_channels;
        for (size_t i = 0; i < total; ++i) {
            out_pcm16[i] = 0;
        }
        return APPLE_AUD_OK;
    }

    for (uint32_t f = 0; f < num_frames; ++f) {
        size_t in_base = (size_t)f * 3U;
        int64_t m0 = (int64_t)apple_dsp_f32_bits_to_q31(in_3ch_f32_bits[in_base]);
        int64_t m1 = (int64_t)apple_dsp_f32_bits_to_q31(in_3ch_f32_bits[in_base + 1U]);
        int64_t m2 = (int64_t)apple_dsp_f32_bits_to_q31(in_3ch_f32_bits[in_base + 2U]);

        if (out_channels == 1U) {
            int64_t mono_q31 = (m0 + m1 + m2) / 3LL;
            int64_t scaled = dsp_asr64(mono_q31 * (int64_t)eff_gain, 30U);
            out_pcm16[f] = dsp_q31_to_pcm16(scaled);
        } else {
            int64_t left_q31  = (2LL * m0 + m2) / 3LL;
            int64_t right_q31 = (2LL * m1 + m2) / 3LL;
            size_t out_base = (size_t)f * 2U;
            out_pcm16[out_base]      = dsp_q31_to_pcm16(dsp_asr64(left_q31  * (int64_t)eff_gain, 30U));
            out_pcm16[out_base + 1U] = dsp_q31_to_pcm16(dsp_asr64(right_q31 * (int64_t)eff_gain, 30U));
        }
    }

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_downmix_aop_3ch_f32_to_q31(
    const uint32_t *in_3ch_f32_bits,
    int32_t *out_q31,
    uint32_t num_frames,
    uint32_t out_channels,
    int32_t gain_q30,
    bool muted) {
    if (!in_3ch_f32_bits || !out_q31 || (out_channels != 1U && out_channels != 2U)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (num_frames == 0U) {
        return APPLE_AUD_OK;
    }

    int32_t eff_gain = muted ? 0 : dsp_clamp_i32(gain_q30, 0, APPLE_DSP_Q31_MAX);
    if (eff_gain == 0) {
        size_t total = (size_t)num_frames * (size_t)out_channels;
        for (size_t i = 0; i < total; ++i) {
            out_q31[i] = 0;
        }
        return APPLE_AUD_OK;
    }

    for (uint32_t f = 0; f < num_frames; ++f) {
        size_t in_base = (size_t)f * 3U;
        int64_t m0 = (int64_t)apple_dsp_f32_bits_to_q31(in_3ch_f32_bits[in_base]);
        int64_t m1 = (int64_t)apple_dsp_f32_bits_to_q31(in_3ch_f32_bits[in_base + 1U]);
        int64_t m2 = (int64_t)apple_dsp_f32_bits_to_q31(in_3ch_f32_bits[in_base + 2U]);

        if (out_channels == 1U) {
            int64_t mono_q31 = (m0 + m1 + m2) / 3LL;
            out_q31[f] = dsp_sat_i32(dsp_asr64(mono_q31 * (int64_t)eff_gain, 30U));
        } else {
            int64_t left_q31  = (2LL * m0 + m2) / 3LL;
            int64_t right_q31 = (2LL * m1 + m2) / 3LL;
            size_t out_base = (size_t)f * 2U;
            out_q31[out_base]      = dsp_sat_i32(dsp_asr64(left_q31  * (int64_t)eff_gain, 30U));
            out_q31[out_base + 1U] = dsp_sat_i32(dsp_asr64(right_q31 * (int64_t)eff_gain, 30U));
        }
    }

    return APPLE_AUD_OK;
}

int32_t apple_speaker_dsp_process_channel_sample(apple_speaker_dsp_t *dsp,
                                                 uint32_t ch_idx,
                                                 int64_t sample_in_q31) {
    if (!dsp || ch_idx >= dsp->num_channels) {
        return 0;
    }

    apple_dsp_chan_t *c = &dsp->ch[ch_idx];

    /* ----------------------------------------------------------------------
     * Stage 1a: Raw Input DC-Fault Detector (before HPF removes the DC)
     *   1-pole EMA low-pass with alpha = 1/4096 (shift 12 @ 48 kHz, fc = 1.86 Hz)
     *   and 100 ms sustained hold rejects all audio bass (20..80 Hz) while
     *   reliably tripping on genuine DC offsets.
     * ---------------------------------------------------------------------- */
    int32_t x_sat = dsp_sat_i32(sample_in_q31);
    int64_t dc_diff = (int64_t)x_sat - (int64_t)c->dc_ema_q31;
    uint32_t dc_shift = (c->cfg.dc_ema_shift > 0U)
                            ? c->cfg.dc_ema_shift
                            : APPLE_DSP_DC_EMA_SHIFT_48K;
    c->dc_ema_q31 = dsp_sat_i32((int64_t)c->dc_ema_q31 + dsp_asr64(dc_diff, dc_shift));

    if (dsp_abs_i32(c->dc_ema_q31) > c->cfg.dc_fault_thresh_q31) {
        if (c->dc_fault_count < c->cfg.dc_fault_hold_samples) {
            c->dc_fault_count += 1U;
        }
        if (c->dc_fault_count >= c->cfg.dc_fault_hold_samples) {
            dsp_trigger_trip(dsp, SPEAKER_TRIP_DC_FAULT);
        }
    } else if (c->dc_fault_count > 0U) {
        c->dc_fault_count -= 1U;
    }

    /* ----------------------------------------------------------------------
     * Stage 1b: 4th-Order Sub-Sonic BW4 HPF & Complementary LR4 Crossover
     *   - Woofers: 65/80/95 Hz BW4 HPF (-24 dB/oct) + 2100/2200 Hz LR4 LPF
     *   - Tweeters: 2100/2200 Hz LR4 HPF (-24 dB/oct, 0 deg in-phase)
     *   - Executed in int64_t with +6 dB headroom so 0 dBFS transient overshoots
     *     NEVER clip inside the IIR feedback loop or trigger limit cycles.
     * ---------------------------------------------------------------------- */
    int64_t y_filt64 = dsp_biquad_step_i64(&c->hpf, (int64_t)x_sat);
    if (c->has_hpf2) {
        y_filt64 = dsp_biquad_step_i64(&c->hpf2, y_filt64);
    }
    if (c->has_lpf) {
        y_filt64 = dsp_biquad_step_i64(&c->lpf, y_filt64);
        if (c->has_lpf2) {
            y_filt64 = dsp_biquad_step_i64(&c->lpf2, y_filt64);
        }
    }

    /* ----------------------------------------------------------------------
     * Stage 1c: Smooth Zero-Pop Master Volume, Mute Ramp & Acoustic Trim
     *
     * MUST run BEFORE excursion guard, brickwall limiter, and voice-coil RMS
     * thermal estimator so normal/low Windows volume levels (-12..-40 dB) are
     * NEVER falsely compressed/pumped by the excursion limiter and NEVER
     * falsely heat the thermal model. Both master_gain_target_q30 and
     * channel_trim_q30 are strictly <= Q30_ONE (0 dB), preserving all
     * brickwall ceiling guarantees.
     * ---------------------------------------------------------------------- */
    int32_t eff_target_q30 = dsp->soft_muted ? 0 : dsp->master_gain_target_q30;
    if (c->mute_gain_q30 < eff_target_q30) {
        int32_t diff = eff_target_q30 - c->mute_gain_q30;
        c->mute_gain_q30 += (diff > dsp->master_ramp_step_q30) ? dsp->master_ramp_step_q30 : diff;
    } else if (c->mute_gain_q30 > eff_target_q30) {
        int32_t diff = c->mute_gain_q30 - eff_target_q30;
        c->mute_gain_q30 -= (diff > dsp->master_ramp_step_q30) ? dsp->master_ramp_step_q30 : diff;
    }
    int32_t combined_vol_q30 = c->mute_gain_q30;
    if (c->cfg.channel_trim_q30 > 0 && c->cfg.channel_trim_q30 < APPLE_DSP_Q30_ONE) {
        combined_vol_q30 = (int32_t)dsp_asr64_round(
            (int64_t)combined_vol_q30 * (int64_t)c->cfg.channel_trim_q30, 30U);
    }
    int32_t y_vol;
    if (combined_vol_q30 != APPLE_DSP_Q30_ONE) {
        y_vol = dsp_sat_i32(dsp_asr64_round(y_filt64 * (int64_t)combined_vol_q30, 30U));
    } else {
        y_vol = dsp_sat_i32(y_filt64);
    }

    /* ----------------------------------------------------------------------
     * Stage 1d: Split-Band Woofer Low-Frequency Excursion Guard
     *
     * Dynamically limits ONLY the low-frequency bass sub-band (y_lf: <240 Hz
     * on Air, <120 Hz on Pro) when cone displacement exceeds excursion_limit_q31,
     * keeping mid-band vocals and instruments (y_hf = y_vol - y_lf) 100%
     * unmodulated (zero pumping or bass-induced IMD). A 20 ms peak hold before
     * slow release eliminates 2*f envelope ripple and 3rd-harmonic THD on
     * steady bass notes.
     * ---------------------------------------------------------------------- */
    int32_t y_exc = y_vol;
    if (c->cfg.excursion_limit_q31 > 0) {
        int64_t lpf_diff = (int64_t)y_vol - (int64_t)c->excursion_lpf_q31;
        c->excursion_lpf_q31 = dsp_sat_i32(
            (int64_t)c->excursion_lpf_q31 + dsp_asr64_round(lpf_diff, c->cfg.excursion_lpf_shift));

        int32_t exc_mag = dsp_abs_i32(c->excursion_lpf_q31);
        uint32_t hold_len = dsp->sample_rate_hz / 50U; /* 20 ms peak hold (>1 full 60 Hz cycle) */
        uint32_t env_atk_shift = (dsp->sample_rate_hz == 96000U) ? 7U : 6U;
        uint32_t env_rel_shift = (dsp->sample_rate_hz == 96000U) ? 14U : 13U;
        int32_t hold_floor = c->excursion_env_q31 - dsp_asr32(c->excursion_env_q31, 7U);
        if (exc_mag > c->excursion_env_q31) {
            int32_t step = dsp_asr32(exc_mag - c->excursion_env_q31, env_atk_shift);
            c->excursion_env_q31 += (step > 0) ? step : 1;
            c->excursion_hold_samples = hold_len;
        } else if (exc_mag >= hold_floor && c->excursion_env_q31 > 0) {
            c->excursion_hold_samples = hold_len;
        } else if (c->excursion_hold_samples > 0U) {
            c->excursion_hold_samples -= 1U;
        } else if (exc_mag < c->excursion_env_q31) {
            int32_t step = dsp_asr32(c->excursion_env_q31 - exc_mag, env_rel_shift);
            c->excursion_env_q31 -= (step > 0) ? step : 1;
        }

        int32_t target_exc_q30 = APPLE_DSP_Q30_ONE;
        if (c->excursion_env_q31 > c->cfg.excursion_limit_q31) {
            uint64_t num = ((uint64_t)(uint32_t)c->cfg.excursion_limit_q31) << 30U;
            target_exc_q30 = (int32_t)(num / (uint64_t)(uint32_t)c->excursion_env_q31);
            target_exc_q30 = dsp_clamp_i32(
                target_exc_q30, c->cfg.excursion_min_gain_q30, APPLE_DSP_Q30_ONE);
            c->excursion_limiting_active = true;
        } else {
            c->excursion_limiting_active = false;
        }

        uint32_t gain_atk_shift = (dsp->sample_rate_hz == 96000U) ? 8U : 7U;
        uint32_t gain_rel_shift = (dsp->sample_rate_hz == 96000U) ? 14U : 13U;
        if (target_exc_q30 < c->excursion_gain_q30) {
            int32_t step = dsp_asr32(c->excursion_gain_q30 - target_exc_q30, gain_atk_shift);
            c->excursion_gain_q30 -= (step > 0) ? step : 1;
        } else if (target_exc_q30 > c->excursion_gain_q30) {
            int32_t step = dsp_asr32(target_exc_q30 - c->excursion_gain_q30, gain_rel_shift);
            c->excursion_gain_q30 += (step > 0) ? step : 1;
        }
        c->excursion_gain_q30 = dsp_clamp_i32(
            c->excursion_gain_q30, c->cfg.excursion_min_gain_q30, APPLE_DSP_Q30_ONE);

        if (c->excursion_gain_q30 < APPLE_DSP_Q30_ONE) {
            int64_t y_lf = (int64_t)c->excursion_lpf_q31;
            int64_t y_hf = (int64_t)y_vol - y_lf;
            int64_t y_lf_scaled = dsp_asr64_round(y_lf * (int64_t)c->excursion_gain_q30, 30U);
            y_exc = dsp_sat_i32(y_hf + y_lf_scaled);
        }
    }

    /* ----------------------------------------------------------------------
     * Stage 2: 16-Sample Lookahead Ramped-Attack + Peak-Held Brickwall Limiter
     *
     * Computes req_q30 ONCE on push into parallel ring la_req_q30[16] (<= 1 div
     * per sample instead of 16, and 0 divs below ceiling), and replaces / dist
     * (1..16) with a static 16-entry Q34 reciprocal LUT (0 loop divisions,
     * mathematically bit-exact with ceil(deficit / dist) for all deficit <= 2^30).
     * ---------------------------------------------------------------------- */
    static const uint64_t g_dsp_la_rcp_q34[APPLE_DSP_LOOKAHEAD_LEN] = {
        0x400000000ULL, /* ceil(2^34 /  1) */
        0x200000000ULL, /* ceil(2^34 /  2) */
        0x155555556ULL, /* ceil(2^34 /  3) */
        0x100000000ULL, /* ceil(2^34 /  4) */
        0x0CCCCCCCDULL, /* ceil(2^34 /  5) */
        0x0AAAAAAABULL, /* ceil(2^34 /  6) */
        0x092492493ULL, /* ceil(2^34 /  7) */
        0x080000000ULL, /* ceil(2^34 /  8) */
        0x071C71C72ULL, /* ceil(2^34 /  9) */
        0x066666667ULL, /* ceil(2^34 / 10) */
        0x05D1745D2ULL, /* ceil(2^34 / 11) */
        0x055555556ULL, /* ceil(2^34 / 12) */
        0x04EC4EC4FULL, /* ceil(2^34 / 13) */
        0x04924924AULL, /* ceil(2^34 / 14) */
        0x044444445ULL, /* ceil(2^34 / 15) */
        0x040000000ULL, /* ceil(2^34 / 16) */
    };

    int32_t s_delayed = c->la_buf[c->la_idx];
    int32_t req_delayed = c->la_req_q30[c->la_idx];
    int32_t y_mag = dsp_abs_i32(y_exc);
    int32_t req_in = APPLE_DSP_Q30_ONE;
    if (y_mag > c->cfg.peak_ceiling_q31) {
        uint64_t num = ((uint64_t)(uint32_t)c->cfg.peak_ceiling_q31) << 30U;
        req_in = (int32_t)(num / (uint64_t)(uint32_t)y_mag);
    }
    c->la_buf[c->la_idx] = y_exc;
    c->la_req_q30[c->la_idx] = req_in;
    c->la_idx = (c->la_idx + 1U) & (APPLE_DSP_LOOKAHEAD_LEN - 1U);

    uint32_t lim_hold_len = dsp->sample_rate_hz / 50U; /* 20 ms peak hold */
    int32_t cur_lim_q30 = c->lim_gain_q30;
    int32_t max_attack_step = 0;
    int32_t worst_target_q30 = APPLE_DSP_Q30_ONE;
    bool peak_over_ceiling = false;

    /* Immediate zero-overshoot check on exiting sample (distance = 0) */
    if (req_delayed < APPLE_DSP_Q30_ONE) {
        peak_over_ceiling = true;
        if (req_delayed < worst_target_q30) {
            worst_target_q30 = req_delayed;
        }
        if (req_delayed < cur_lim_q30) {
            cur_lim_q30 = req_delayed;
        }
    }

    /* Scan upcoming lookahead samples at exit distance d = 1..APPLE_DSP_LOOKAHEAD_LEN (0 divs!) */
    for (uint32_t k = 0U; k < APPLE_DSP_LOOKAHEAD_LEN; ++k) {
        uint32_t idx = (c->la_idx + k) & (APPLE_DSP_LOOKAHEAD_LEN - 1U);
        int32_t req_k = c->la_req_q30[idx];
        if (req_k < APPLE_DSP_Q30_ONE) {
            peak_over_ceiling = true;
            if (req_k < worst_target_q30) {
                worst_target_q30 = req_k;
            }
            if (req_k < cur_lim_q30) {
                uint64_t def_m1 = (uint64_t)(uint32_t)(cur_lim_q30 - req_k - 1);
                int32_t slope = (int32_t)(((def_m1 * g_dsp_la_rcp_q34[k]) >> 34U) + 1ULL);
                if (slope > max_attack_step) {
                    max_attack_step = slope;
                }
            }
        }
    }

    if (peak_over_ceiling) {
        c->lim_hold_samples = lim_hold_len;
    }

    if (max_attack_step > 0) {
        cur_lim_q30 -= max_attack_step;
        if (cur_lim_q30 < worst_target_q30) {
            cur_lim_q30 = worst_target_q30;
        }
        c->lim_gain_q30 = (cur_lim_q30 > 0) ? cur_lim_q30 : 0;
    } else if (cur_lim_q30 < c->lim_gain_q30) {
        c->lim_gain_q30 = cur_lim_q30;
    } else if (c->lim_hold_samples > 0U) {
        c->lim_hold_samples -= 1U;
    } else if (c->lim_gain_q30 < worst_target_q30) {
        uint32_t lim_rel_shift = (dsp->sample_rate_hz == 96000U) ? 13U : 12U;
        int32_t delta = worst_target_q30 - c->lim_gain_q30;
        int32_t step = dsp_asr32(delta, lim_rel_shift);
        if (step == 0 && delta > 0) {
            step = 1;
        }
        c->lim_gain_q30 += step;
        if (c->lim_gain_q30 > APPLE_DSP_Q30_ONE) {
            c->lim_gain_q30 = APPLE_DSP_Q30_ONE;
        }
    }

    int32_t s_lim = dsp_sat_i32(dsp_asr64_round((int64_t)s_delayed * (int64_t)c->lim_gain_q30, 30U));
    /* Hard brickwall safety clamp — guarantees ZERO overshoots ever */
    s_lim = dsp_clamp_i32(s_lim, -c->cfg.peak_ceiling_q31, c->cfg.peak_ceiling_q31);

    /* ----------------------------------------------------------------------
     * Stage 3: Continuous RMS Thermal Power Estimator + Smoothed Soft Gain
     * ---------------------------------------------------------------------- */
    /* Apply current soft thermal gain to produce actual voice-coil drive signal */
    int32_t s_out = dsp_sat_i32(dsp_asr64_round((int64_t)s_lim * (int64_t)c->thermal_gain_q30, 30U));

    /* Instantaneous drive power in Q30: (s_out^2) >> 32 -> [0 .. 2^30).
     * When a safety trip has muted the speaker (trip_ramp_remaining == 0), actual
     * voice-coil drive power is 0 so the thermal model cools down naturally! */
    int32_t p_inst_q30 = 0;
    if (dsp->trip_flags == SPEAKER_TRIP_NONE || dsp->trip_ramp_remaining > 0U) {
        int64_t sq = (int64_t)s_out * (int64_t)s_out;
        p_inst_q30 = (int32_t)((uint64_t)sq >> 32);
    }

    /* Attack/release envelope tracking voice-coil RMS power */
    if (p_inst_q30 > c->rms_power_q30) {
        int32_t diff = p_inst_q30 - c->rms_power_q30;
        int32_t step = dsp_asr32(diff, c->cfg.thermal_attack_shift);
        if (step == 0) {
            step = 1;
        }
        c->rms_power_q30 += step;
    } else if (p_inst_q30 < c->rms_power_q30) {
        int32_t diff = c->rms_power_q30 - p_inst_q30;
        int32_t step = dsp_asr32(diff, c->cfg.thermal_release_shift);
        if (step == 0) {
            step = 1;
        }
        c->rms_power_q30 -= step;
    }

    /* Voice-coil temperature estimate in millidegrees C */
    int32_t temp_rise_mc = (int32_t)dsp_asr64(
        (int64_t)c->rms_power_q30 * (int64_t)c->cfg.thermal_rth_mc, 30U);
    c->coil_temp_mc = APPLE_DSP_AMBIENT_TEMP_MC + temp_rise_mc;
    if (c->coil_temp_mc > c->peak_temp_mc) {
        c->peak_temp_mc = c->coil_temp_mc;
    }

    /* Progressive soft thermal attenuation above thermal_soft_start_mc,
     * smoothly slewed (~42 ms tau) so 2*f low-frequency power ripple NEVER
     * modulates bass waveforms into 3rd-harmonic distortion! */
    int32_t target_therm_q30 = APPLE_DSP_Q30_ONE;
    if (c->coil_temp_mc > c->cfg.thermal_soft_start_mc) {
        c->thermal_limiting_active = true;
        int32_t span = c->cfg.thermal_hard_trip_mc - c->cfg.thermal_soft_start_mc;
        int32_t excess = c->coil_temp_mc - c->cfg.thermal_soft_start_mc;
        if (excess > span) {
            excess = span;
        }
        int32_t max_red = APPLE_DSP_Q30_ONE - c->cfg.thermal_min_gain_q30;
        int32_t red = (span > 0)
                          ? (int32_t)(((int64_t)max_red * (int64_t)excess) / (int64_t)span)
                          : max_red;
        target_therm_q30 = APPLE_DSP_Q30_ONE - red;
    } else {
        c->thermal_limiting_active = false;
    }

    uint32_t therm_slew_shift = (dsp->sample_rate_hz == 96000U) ? 13U : 12U;
    if (target_therm_q30 < c->thermal_gain_q30) {
        int32_t step = dsp_asr32(c->thermal_gain_q30 - target_therm_q30, therm_slew_shift);
        c->thermal_gain_q30 -= (step > 0) ? step : 1;
    } else if (target_therm_q30 > c->thermal_gain_q30) {
        int32_t step = dsp_asr32(target_therm_q30 - c->thermal_gain_q30, therm_slew_shift);
        c->thermal_gain_q30 += (step > 0) ? step : 1;
    }
    c->thermal_gain_q30 = dsp_clamp_i32(
        c->thermal_gain_q30, c->cfg.thermal_min_gain_q30, APPLE_DSP_Q30_ONE);

    /* Hard thermal trip if voice-coil exceeds critical ceiling */
    if (c->coil_temp_mc >= c->cfg.thermal_hard_trip_mc) {
        dsp_trigger_trip(dsp, SPEAKER_TRIP_OVER_TEMP);
    }

    /* ----------------------------------------------------------------------
     * Stage 4: Hard Safety Trip Gate & Rapid Zero-Ramp
     * ---------------------------------------------------------------------- */
    if (dsp->trip_flags != SPEAKER_TRIP_NONE) {
        if (dsp->trip_ramp_remaining > 0U) {
            int64_t scaled = ((int64_t)s_out * (int64_t)(dsp->trip_ramp_remaining - 1U)) /
                             (int64_t)APPLE_DSP_TRIP_RAMP_LEN;
            s_out = dsp_sat_i32(scaled);
        } else {
            s_out = 0;
        }
    }

    /* Final inviolable brickwall ceiling clamp */
    s_out = dsp_clamp_i32(s_out, -c->cfg.peak_ceiling_q31, c->cfg.peak_ceiling_q31);
    int32_t out_mag = dsp_abs_i32(s_out);
    if (out_mag > c->peak_observed_q31) {
        c->peak_observed_q31 = out_mag;
    }

    return s_out;
}

apple_aud_status_t apple_speaker_dsp_process_interleaved(apple_speaker_dsp_t *dsp,
                                                         const int32_t *in_pcm,
                                                         int32_t *out_pcm,
                                                         uint32_t num_frames) {
    if (!dsp || !in_pcm || !out_pcm || dsp->num_channels == 0U) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t nch = dsp->num_channels;
    for (uint32_t f = 0; f < num_frames; ++f) {
        size_t base = (size_t)f * (size_t)nch;
        for (uint32_t c = 0; c < nch; ++c) {
            out_pcm[base + c] = apple_speaker_dsp_process_channel_sample(
                dsp, c, (int64_t)in_pcm[base + c]);
        }
        if (dsp->trip_flags != SPEAKER_TRIP_NONE && dsp->trip_ramp_remaining > 0U) {
            dsp->trip_ramp_remaining -= 1U;
        }
        dsp->frames_processed += 1ULL;
    }

    return (dsp->trip_flags != SPEAKER_TRIP_NONE) ? APPLE_AUD_ERR_SAFETY_TRIP : APPLE_AUD_OK;
}

apple_aud_status_t apple_speaker_dsp_process_stereo_to_speakers(apple_speaker_dsp_t *dsp,
                                                                const int32_t *in_stereo,
                                                                int32_t *out_speakers,
                                                                uint32_t num_frames) {
    if (!dsp || !in_stereo || !out_speakers || dsp->num_channels == 0U) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t nch = dsp->num_channels;
    for (uint32_t f = 0; f < num_frames; ++f) {
        size_t in_base = (size_t)f * 2U;
        int64_t left  = (int64_t)in_stereo[in_base];
        int64_t right = (int64_t)in_stereo[in_base + 1U];
        size_t out_base = (size_t)f * (size_t)nch;

        for (uint32_t c = 0; c < nch; ++c) {
            int64_t src = (dsp->ch[c].cfg.side == APPLE_SPK_SIDE_LEFT) ? left : right;
            out_speakers[out_base + c] = apple_speaker_dsp_process_channel_sample(dsp, c, src);
        }
        if (dsp->trip_flags != SPEAKER_TRIP_NONE && dsp->trip_ramp_remaining > 0U) {
            dsp->trip_ramp_remaining -= 1U;
        }
        dsp->frames_processed += 1ULL;
    }

    return (dsp->trip_flags != SPEAKER_TRIP_NONE) ? APPLE_AUD_ERR_SAFETY_TRIP : APPLE_AUD_OK;
}

apple_aud_status_t apple_speaker_dsp_process_stereo_f32_to_speakers(
    apple_speaker_dsp_t *dsp,
    const uint32_t *in_stereo_f32_bits,
    int32_t *out_speakers,
    uint32_t num_frames) {
    if (!dsp || !in_stereo_f32_bits || !out_speakers || dsp->num_channels == 0U) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t nch = dsp->num_channels;
    for (uint32_t f = 0; f < num_frames; ++f) {
        size_t in_base = (size_t)f * 2U;
        int64_t left  = (int64_t)apple_dsp_f32_bits_to_q31(in_stereo_f32_bits[in_base]);
        int64_t right = (int64_t)apple_dsp_f32_bits_to_q31(in_stereo_f32_bits[in_base + 1U]);
        size_t out_base = (size_t)f * (size_t)nch;

        for (uint32_t c = 0; c < nch; ++c) {
            int64_t src = (dsp->ch[c].cfg.side == APPLE_SPK_SIDE_LEFT) ? left : right;
            out_speakers[out_base + c] = apple_speaker_dsp_process_channel_sample(dsp, c, src);
        }
        if (dsp->trip_flags != SPEAKER_TRIP_NONE && dsp->trip_ramp_remaining > 0U) {
            dsp->trip_ramp_remaining -= 1U;
        }
        dsp->frames_processed += 1ULL;
    }

    return (dsp->trip_flags != SPEAKER_TRIP_NONE) ? APPLE_AUD_ERR_SAFETY_TRIP : APPLE_AUD_OK;
}

apple_aud_status_t apple_speaker_dsp_report_amp_status(apple_speaker_dsp_t *dsp,
                                                       uint32_t amp_idx,
                                                       int32_t amp_die_temp_mc,
                                                       uint8_t amp_fault_flags) {
    if (!dsp || amp_idx >= dsp->num_channels) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t new_trips = SPEAKER_TRIP_NONE;
    if (amp_die_temp_mc >= SN012776_SAFE_DIE_TEMP_MAX_MC ||
        (amp_fault_flags & SN012776_FAULT_OVER_TEMP) != 0U) {
        new_trips |= SPEAKER_TRIP_OVER_TEMP;
    }
    if ((amp_fault_flags & (SN012776_FAULT_OVER_CURR |
                            SN012776_FAULT_BROWNOUT |
                            SN012776_FAULT_VBAT_OV)) != 0U) {
        new_trips |= SPEAKER_TRIP_AMP_FAULT;
    }

    if (new_trips != SPEAKER_TRIP_NONE) {
        dsp_trigger_trip(dsp, new_trips);
        return APPLE_AUD_ERR_SAFETY_TRIP;
    }

    return APPLE_AUD_OK;
}

uint32_t apple_speaker_dsp_get_trip_flags(const apple_speaker_dsp_t *dsp) {
    return dsp ? dsp->trip_flags : SPEAKER_TRIP_NONE;
}

/* ==========================================================================
 * Pure-Integer (0 FPU) WinPE Diagnostic Tone & Microphone Capture Helpers
 * ========================================================================== */

/* 65-entry quarter-wave sine LUT: sin(i * pi / 128) * APPLE_DSP_Q31_MAX */
static const int32_t g_dsp_sin_q31_quarter_lut[65] = {
             0,   52701887,  105372028,  157978697,  210490206,
     262874923,  315101294,  367137860,  418953276,  470516330,
     521795963,  572761285,  623381597,  673626408,  723465451,
     772868706,  821806413,  870249095,  918167571,  965532978,
    1012316784, 1058490807, 1104027236, 1148898640, 1193077990,
    1236538675, 1279254515, 1321199780, 1362349204, 1402677999,
    1442161874, 1480777044, 1518500249, 1555308767, 1591180425,
    1626093615, 1660027308, 1692961061, 1724875039, 1755750016,
    1785567395, 1814309215, 1841958164, 1868497585, 1893911493,
    1918184580, 1941302224, 1963250500, 1984016188, 2003586778,
    2021950483, 2039096240, 2055013722, 2069693341, 2083126253,
    2095304369, 2106220351, 2115867625, 2124240379, 2131333571,
    2137142926, 2141664947, 2144896909, 2146836865, 2147483647,
};

apple_aud_status_t apple_dsp_process_block(apple_speaker_dsp_t *dsp,
                                           const int32_t *in_stereo_q31,
                                           int32_t *out_speakers_q31,
                                           uint32_t num_frames) {
    return apple_speaker_dsp_process_stereo_to_speakers(
        dsp, in_stereo_q31, out_speakers_q31, num_frames);
}

int32_t apple_dsp_sin_q31(uint32_t phase_u32) {
    uint32_t quad = phase_u32 >> 30;
    uint32_t q    = phase_u32 & 0x3FFFFFFFU;
    if ((quad & 1U) != 0U) {
        q = 0x40000000U - q;
    }

    int32_t mag;
    uint32_t idx = q >> 24; /* 0..64 */
    if (idx >= 64U) {
        mag = g_dsp_sin_q31_quarter_lut[64];
    } else {
        uint32_t frac = (q >> 8) & 0xFFFFU;
        int32_t y0 = g_dsp_sin_q31_quarter_lut[idx];
        int32_t y1 = g_dsp_sin_q31_quarter_lut[idx + 1U];
        int64_t delta = (int64_t)(y1 - y0) * (int64_t)frac;
        mag = y0 + (int32_t)(delta >> 16);
    }

    return (quad >= 2U) ? -mag : mag;
}

apple_aud_status_t apple_dsp_generate_diag_tone_stereo_q31(
    int32_t *out_stereo_q31,
    uint32_t chunk_frames,
    uint32_t frame_offset,
    uint32_t total_frames,
    uint32_t sample_rate_hz,
    uint32_t freq_hz,
    uint32_t *phase_io) {
    if (!out_stereo_q31 || !phase_io || sample_rate_hz == 0U || total_frames == 0U) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (chunk_frames == 0U) {
        return APPLE_AUD_OK;
    }

    if (freq_hz < APPLE_DSP_DIAG_TONE_MIN_HZ) {
        freq_hz = APPLE_DSP_DIAG_TONE_MIN_HZ;
    } else if (freq_hz > APPLE_DSP_DIAG_TONE_MAX_HZ) {
        freq_hz = APPLE_DSP_DIAG_TONE_MAX_HZ;
    }

    /* 10 ms linear fade-in / fade-out envelope (clamped to total_frames / 4) */
    uint32_t ramp_frames = sample_rate_hz / 100U;
    uint32_t max_ramp = total_frames / 4U;
    if (ramp_frames > max_ramp) {
        ramp_frames = max_ramp;
    }
    if (ramp_frames == 0U) {
        ramp_frames = 1U;
    }

    uint32_t phase = *phase_io;
    uint32_t phase_inc = (uint32_t)((((uint64_t)freq_hz) << 32) / (uint64_t)sample_rate_hz);

    for (uint32_t i = 0U; i < chunk_frames; ++i) {
        uint32_t f = frame_offset + i;
        int32_t env_q30 = APPLE_DSP_Q30_ONE;
        if (f >= total_frames) {
            env_q30 = 0;
        } else if (f < ramp_frames) {
            env_q30 = (int32_t)(((int64_t)APPLE_DSP_Q30_ONE * (int64_t)f) / (int64_t)ramp_frames);
        } else if (f >= (total_frames - ramp_frames)) {
            uint32_t rem = (total_frames - 1U) - f;
            env_q30 = (int32_t)(((int64_t)APPLE_DSP_Q30_ONE * (int64_t)rem) / (int64_t)ramp_frames);
        }

        int32_t s_unit = apple_dsp_sin_q31(phase);
        phase += phase_inc;

        /* Scale unit Q31 sine to safe -24 dBFS, then apply soft fade envelope */
        int64_t s_atten = dsp_asr64((int64_t)s_unit * (int64_t)APPLE_DSP_DIAG_TONE_AMP_Q31, 31U);
        int32_t sample  = dsp_sat_i32(dsp_asr64(s_atten * (int64_t)env_q30, 30U));

        out_stereo_q31[(size_t)i * 2U]      = sample;
        out_stereo_q31[(size_t)i * 2U + 1U] = sample;
    }

    *phase_io = phase;
    return APPLE_AUD_OK;
}

void apple_dsp_measure_speaker_peaks(const apple_speaker_dsp_t *dsp,
                                     const int32_t *spk_pcm_q31,
                                     uint32_t num_frames,
                                     int32_t *peak_woofer_io,
                                     int32_t *peak_tweeter_io) {
    if (!dsp || !spk_pcm_q31 || dsp->num_channels == 0U) {
        return;
    }
    int32_t peak_w = peak_woofer_io ? *peak_woofer_io : 0;
    int32_t peak_t = peak_tweeter_io ? *peak_tweeter_io : 0;
    uint32_t nch = dsp->num_channels;

    for (uint32_t f = 0U; f < num_frames; ++f) {
        size_t base = (size_t)f * (size_t)nch;
        for (uint32_t c = 0U; c < nch; ++c) {
            int32_t mag = dsp_abs_i32(spk_pcm_q31[base + c]);
            if (dsp->ch[c].cfg.role == APPLE_SPK_ROLE_TWEETER) {
                if (mag > peak_t) {
                    peak_t = mag;
                }
            } else {
                if (mag > peak_w) {
                    peak_w = mag;
                }
            }
        }
    }

    if (peak_woofer_io) {
        *peak_woofer_io = peak_w;
    }
    if (peak_tweeter_io) {
        *peak_tweeter_io = peak_t;
    }
}

uint32_t apple_dsp_isqrt64(uint64_t x) {
    uint64_t res = 0ULL;
    uint64_t bit = 1ULL << 62;

    while (bit > x) {
        bit >>= 2;
    }
    while (bit != 0ULL) {
        if (x >= (res + bit)) {
            x -= (res + bit);
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }

    return (res > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)res;
}

apple_aud_status_t apple_audio_s32_stereo_to_mono_pcm16(
    const int32_t *in_stereo_q31,
    int16_t *out_mono_pcm16,
    uint32_t num_frames) {
    if (!in_stereo_q31 || !out_mono_pcm16) {
        return APPLE_AUD_ERR_INVALID;
    }
    for (uint32_t f = 0U; f < num_frames; ++f) {
        size_t base = (size_t)f * 2U;
        int64_t mono_q31 = ((int64_t)in_stereo_q31[base] + (int64_t)in_stereo_q31[base + 1U]) / 2LL;
        out_mono_pcm16[f] = dsp_q31_to_pcm16(mono_q31);
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_compute_pcm16_stats(
    const int16_t *samples,
    uint32_t sample_count,
    apple_audio_mic_stats_t *stats_out) {
    if (!stats_out) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_aud_memzero(stats_out, sizeof(*stats_out));
    if (!samples || sample_count == 0U) {
        return APPLE_AUD_OK;
    }

    int32_t  peak = 0;
    int64_t  sum = 0;
    uint64_t sum_sq = 0ULL;
    uint32_t nonzero = 0U;

    for (uint32_t i = 0U; i < sample_count; ++i) {
        int32_t s = (int32_t)samples[i];
        int32_t mag = (s < 0) ? -s : s;
        if (mag > peak) {
            peak = mag;
        }
        if (s != 0) {
            nonzero++;
        }
        sum += (int64_t)s;
        sum_sq += (uint64_t)((int64_t)s * (int64_t)s);
        if (i < APPLE_DSP_DIAG_MIC_PREVIEW_LEN) {
            stats_out->samples_preview[i] = samples[i];
        }
    }

    stats_out->peak_pcm16      = peak;
    stats_out->dc_offset_pcm16 = (int32_t)(sum / (int64_t)sample_count);
    stats_out->rms_pcm16       = (int32_t)apple_dsp_isqrt64(sum_sq / (uint64_t)sample_count);
    stats_out->nonzero_samples = nonzero;
    return APPLE_AUD_OK;
}

/* ==========================================================================
 * Pure-Integer ACX Topology Volume/Mute State Machine, WaveRT/ADMAC Ring
 * Layout Calculator & Render DSP Packet Pump (0 FPU, Freestanding C11)
 * ========================================================================== */

apple_aud_status_t apple_audio_vol_mute_init(apple_audio_vol_mute_state_t *st,
                                             int32_t min_db_q16,
                                             int32_t max_db_q16,
                                             uint32_t step_db_q16,
                                             uint32_t num_channels,
                                             int32_t default_db_q16,
                                             bool default_muted) {
    if (!st || min_db_q16 >= max_db_q16 || step_db_q16 == 0U ||
        num_channels == 0U || num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_aud_memzero(st, sizeof(*st));
    st->min_db_q16   = min_db_q16;
    st->max_db_q16   = max_db_q16;
    st->step_db_q16  = step_db_q16;
    st->num_channels = num_channels;

    int32_t clamped = dsp_clamp_i32(default_db_q16, min_db_q16, max_db_q16);
    for (uint32_t c = 0U; c < APPLE_AUDIO_MAX_VOL_CHANNELS; ++c) {
        st->level_db_q16[c] = clamped;
        st->muted[c]        = default_muted;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_vol_set(apple_audio_vol_mute_state_t *st,
                                       uint32_t channel,
                                       int32_t db_q16) {
    if (!st || st->num_channels == 0U || st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return APPLE_AUD_ERR_INVALID;
    }

    int32_t clamped = dsp_clamp_i32(db_q16, st->min_db_q16, st->max_db_q16);
    if (channel == APPLE_AUDIO_ALL_CHANNELS) {
        for (uint32_t c = 0U; c < st->num_channels; ++c) {
            st->level_db_q16[c] = clamped;
        }
        return APPLE_AUD_OK;
    }
    if (channel >= st->num_channels) {
        return APPLE_AUD_ERR_INVALID;
    }
    st->level_db_q16[channel] = clamped;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_vol_get(const apple_audio_vol_mute_state_t *st,
                                       uint32_t channel,
                                       int32_t *db_q16_out) {
    if (!st || !db_q16_out || st->num_channels == 0U ||
        st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (channel == APPLE_AUDIO_ALL_CHANNELS) {
        int32_t max_lvl = st->level_db_q16[0];
        for (uint32_t c = 1U; c < st->num_channels; ++c) {
            if (st->level_db_q16[c] > max_lvl) {
                max_lvl = st->level_db_q16[c];
            }
        }
        *db_q16_out = max_lvl;
        return APPLE_AUD_OK;
    }
    if (channel >= st->num_channels) {
        return APPLE_AUD_ERR_INVALID;
    }
    *db_q16_out = st->level_db_q16[channel];
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_mute_set(apple_audio_vol_mute_state_t *st,
                                        uint32_t channel,
                                        bool muted) {
    if (!st || st->num_channels == 0U || st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (channel == APPLE_AUDIO_ALL_CHANNELS) {
        for (uint32_t c = 0U; c < st->num_channels; ++c) {
            st->muted[c] = muted;
        }
        return APPLE_AUD_OK;
    }
    if (channel >= st->num_channels) {
        return APPLE_AUD_ERR_INVALID;
    }
    st->muted[channel] = muted;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_mute_get(const apple_audio_vol_mute_state_t *st,
                                        uint32_t channel,
                                        bool *muted_out) {
    if (!st || !muted_out || st->num_channels == 0U ||
        st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (channel == APPLE_AUDIO_ALL_CHANNELS) {
        *muted_out = apple_audio_vol_is_all_muted(st);
        return APPLE_AUD_OK;
    }
    if (channel >= st->num_channels) {
        return APPLE_AUD_ERR_INVALID;
    }
    *muted_out = st->muted[channel];
    return APPLE_AUD_OK;
}

bool apple_audio_vol_is_all_muted(const apple_audio_vol_mute_state_t *st) {
    if (!st || st->num_channels == 0U || st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return true;
    }
    for (uint32_t c = 0U; c < st->num_channels; ++c) {
        if (!st->muted[c]) {
            return false;
        }
    }
    return true;
}

int32_t apple_audio_vol_channel_gain_q30(const apple_audio_vol_mute_state_t *st,
                                         uint32_t channel) {
    if (!st || st->num_channels == 0U || st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return 0;
    }
    uint32_t idx = (channel < st->num_channels) ? channel : 0U;
    if (st->muted[idx]) {
        return 0;
    }
    return apple_dsp_db_q16_to_gain_q30(st->level_db_q16[idx]);
}

int32_t apple_audio_vol_effective_gain_q30(const apple_audio_vol_mute_state_t *st) {
    if (!st || st->num_channels == 0U || st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return 0;
    }
    int32_t max_gain = 0;
    for (uint32_t c = 0U; c < st->num_channels; ++c) {
        int32_t g = apple_audio_vol_channel_gain_q30(st, c);
        if (g > max_gain) {
            max_gain = g;
        }
    }
    return max_gain;
}

int32_t apple_audio_vol_channel_gain_q24(const apple_audio_vol_mute_state_t *st,
                                         uint32_t channel) {
    if (!st || st->num_channels == 0U || st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return 0;
    }
    uint32_t idx = (channel < st->num_channels) ? channel : 0U;
    if (st->muted[idx]) {
        return 0;
    }
    return apple_dsp_db_q16_to_gain_q24(st->level_db_q16[idx]);
}

int32_t apple_audio_vol_effective_gain_q24(const apple_audio_vol_mute_state_t *st) {
    if (!st || st->num_channels == 0U || st->num_channels > APPLE_AUDIO_MAX_VOL_CHANNELS) {
        return 0;
    }
    int32_t max_gain = 0;
    for (uint32_t c = 0U; c < st->num_channels; ++c) {
        int32_t g = apple_audio_vol_channel_gain_q24(st, c);
        if (g > max_gain) {
            max_gain = g;
        }
    }
    return max_gain;
}

int32_t apple_audio_vol_channel_rel_gain_q30(const apple_audio_vol_mute_state_t *st,
                                             uint32_t channel) {
    int32_t eff = apple_audio_vol_effective_gain_q30(st);
    if (eff <= 0) {
        return 0;
    }
    int32_t ch_gain = apple_audio_vol_channel_gain_q30(st, channel);
    if (ch_gain <= 0) {
        return 0;
    }
    if (ch_gain >= eff) {
        return APPLE_DSP_Q30_ONE;
    }
    uint64_t rel = (((uint64_t)(uint32_t)ch_gain) << 30U) / (uint64_t)(uint32_t)eff;
    if (rel > (uint64_t)APPLE_DSP_Q30_ONE) {
        return APPLE_DSP_Q30_ONE;
    }
    return (int32_t)rel;
}

static uint64_t dsp_gcd64(uint64_t a, uint64_t b) {
    while (b != 0ULL) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

apple_aud_status_t apple_audio_compute_dma_ring_layout(
    uint32_t frames_per_packet,
    uint32_t dma_channels,
    uint32_t alt_dma_channels,
    uint32_t host_packet_count,
    uint32_t max_ring_bytes,
    apple_audio_dma_layout_t *out_layout) {
    if (!out_layout || frames_per_packet == 0U ||
        dma_channels == 0U || dma_channels > APPLE_AUDIO_MAX_SPEAKERS ||
        alt_dma_channels > APPLE_AUDIO_MAX_SPEAKERS ||
        host_packet_count == 0U || max_ring_bytes < (4U * APPLE_AUDIO_PAGE_SIZE)) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_aud_memzero(out_layout, sizeof(*out_layout));

    uint64_t pkt_bytes64 = (uint64_t)frames_per_packet * (uint64_t)dma_channels * (uint64_t)sizeof(int32_t);
    if (pkt_bytes64 == 0ULL || pkt_bytes64 > (uint64_t)max_ring_bytes) {
        return APPLE_AUD_ERR_INVALID;
    }
    uint32_t pkt_bytes = (uint32_t)pkt_bytes64;
    uint32_t min_periods = (host_packet_count > 4U) ? host_packet_count : 4U;

    /* Fast path: exact 1:1 ADMAC period == WaveRT packet DMA bytes (zero padding, zero drift).
     * Logical cyclic ring size only requires 64-byte burst alignment & an exact multiple of
     * period_size, while dma_alloc_bytes rounds up to 16 KiB for DART/page-table safety —
     * shrinking 10 ms 6-ch rings from 753 KiB down to 48 KiB! */
    if (pkt_bytes >= 64U && (pkt_bytes & 63U) == 0U) {
        uint64_t unit = (uint64_t)pkt_bytes;

        /* If a live-switch alternate channel width is requested (e.g. 3ch AOP <-> 2ch TRRS),
         * align logical ring size to lcm(pkt_bytes, alt_pkt_bytes) (e.g. 11520 B) when compact. */
        if (alt_dma_channels > 0U && alt_dma_channels != dma_channels) {
            uint64_t alt_pkt = (uint64_t)frames_per_packet * (uint64_t)alt_dma_channels * (uint64_t)sizeof(int32_t);
            if (alt_pkt >= 64ULL && (alt_pkt & 63ULL) == 0ULL && unit <= (uint64_t)max_ring_bytes) {
                uint64_t ga = dsp_gcd64(unit, alt_pkt);
                uint64_t comb = (unit / ga) * alt_pkt;
                if (comb >= unit && comb <= (uint64_t)max_ring_bytes) {
                    unit = comb;
                }
            }
        }

        if (unit > 0ULL && unit <= (uint64_t)max_ring_bytes) {
            uint64_t min_bytes = (uint64_t)pkt_bytes * (uint64_t)min_periods;
            uint64_t buf_bytes = unit;
            while (buf_bytes < min_bytes && (buf_bytes + unit) <= (uint64_t)max_ring_bytes) {
                buf_bytes += unit;
            }
            uint64_t alloc_bytes = (buf_bytes + ((uint64_t)APPLE_AUDIO_PAGE_SIZE - 1ULL)) &
                                   ~((uint64_t)APPLE_AUDIO_PAGE_SIZE - 1ULL);
            if (buf_bytes >= min_bytes &&
                alloc_bytes <= (uint64_t)max_ring_bytes &&
                (buf_bytes % (uint64_t)pkt_bytes) == 0ULL &&
                (buf_bytes & 63ULL) == 0ULL) {
                out_layout->dma_period_bytes   = pkt_bytes;
                out_layout->dma_buffer_bytes   = (uint32_t)buf_bytes;
                out_layout->dma_alloc_bytes    = (uint32_t)alloc_bytes;
                out_layout->dma_period_count   = (uint32_t)(buf_bytes / (uint64_t)pkt_bytes);
                out_layout->packet_dma_bytes   = pkt_bytes;
                out_layout->exact_period_match = true;
                return APPLE_AUD_OK;
            }
        }
    }

    /* Decoupled continuous cyclic ring fallback for exotic non-64B-aligned packet sizes:
     * 4x 10 ms periods (e.g. 30,720 B for 4-ch, 46,080 B for 6-ch) with 16 KiB-aligned
     * backing allocation -> compact DMA footprint & zero wrap drift.
     */
    uint32_t fallback_period = 480U * dma_channels * (uint32_t)sizeof(int32_t);
    uint32_t fallback_buf    = min_periods * fallback_period;
    while (fallback_buf < pkt_bytes && (fallback_buf + fallback_period) <= max_ring_bytes) {
        fallback_buf += fallback_period;
    }
    uint32_t fallback_alloc = (fallback_buf + (APPLE_AUDIO_PAGE_SIZE - 1U)) &
                              ~(APPLE_AUDIO_PAGE_SIZE - 1U);
    if (fallback_alloc > max_ring_bytes) {
        fallback_period = APPLE_AUDIO_PAGE_SIZE;
        fallback_buf    = 4U * APPLE_AUDIO_PAGE_SIZE;
        fallback_alloc  = fallback_buf;
    }
    if (fallback_alloc > max_ring_bytes ||
        fallback_period == 0U ||
        (fallback_period & 63U) != 0U ||
        (fallback_buf % fallback_period) != 0U ||
        (uint64_t)pkt_bytes > (uint64_t)fallback_buf) {
        return APPLE_AUD_ERR_INVALID;
    }

    out_layout->dma_period_bytes   = fallback_period;
    out_layout->dma_buffer_bytes   = fallback_buf;
    out_layout->dma_alloc_bytes    = fallback_alloc;
    out_layout->dma_period_count   = fallback_buf / fallback_period;
    out_layout->packet_dma_bytes   = pkt_bytes;
    out_layout->exact_period_match = false;
    return APPLE_AUD_OK;
}

int32_t apple_audio_read_host_sample_q31(const uint8_t *base,
                                         uint32_t sample_index,
                                         uint32_t bits_per_sample,
                                         bool is_float32) {
    if (!base) {
        return 0;
    }
    if (is_float32) {
        const uint8_t *p = base + ((size_t)sample_index * 4U);
        uint32_t bits = (uint32_t)p[0] |
                        ((uint32_t)p[1] << 8) |
                        ((uint32_t)p[2] << 16) |
                        ((uint32_t)p[3] << 24);
        return apple_dsp_f32_bits_to_q31(bits);
    }
    if (bits_per_sample == 16U) {
        const uint8_t *p = base + ((size_t)sample_index * 2U);
        uint16_t u16 = (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
        int16_t s16 = (int16_t)u16;
        return (int32_t)((uint32_t)(int32_t)s16 << 16);
    }
    if (bits_per_sample == 24U) {
        const uint8_t *p = base + ((size_t)sample_index * 3U);
        uint32_t u = ((uint32_t)p[0] << 8) |
                     ((uint32_t)p[1] << 16) |
                     ((uint32_t)p[2] << 24);
        return (int32_t)u;
    }
    const uint8_t *p = base + ((size_t)sample_index * 4U);
    uint32_t u32 = (uint32_t)p[0] |
                   ((uint32_t)p[1] << 8) |
                   ((uint32_t)p[2] << 16) |
                   ((uint32_t)p[3] << 24);
    return (int32_t)u32;
}

apple_aud_status_t apple_audio_pump_render_packet_to_speakers(
    apple_speaker_dsp_t *dsp,
    const apple_audio_vol_mute_state_t *vol_state,
    const uint8_t *host_pcm,
    uint32_t total_frames,
    uint32_t valid_frames,
    uint32_t host_channels,
    uint32_t bits_per_sample,
    bool is_float32,
    int32_t *out_speakers_q31,
    uint32_t out_capacity_bytes,
    uint32_t *out_bytes_written) {
    if (out_bytes_written) {
        *out_bytes_written = 0U;
    }
    if (!dsp || !host_pcm || !out_speakers_q31 ||
        dsp->num_channels == 0U || dsp->num_channels > APPLE_AUDIO_MAX_SPEAKERS ||
        (host_channels != 1U && host_channels != 2U) ||
        (bits_per_sample != 16U && bits_per_sample != 24U && bits_per_sample != 32U)) {
        return APPLE_AUD_ERR_INVALID;
    }

    uint32_t spk_ch = dsp->num_channels;
    uint64_t req_bytes64 = (uint64_t)total_frames * (uint64_t)spk_ch * (uint64_t)sizeof(int32_t);
    if (req_bytes64 > (uint64_t)out_capacity_bytes) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (total_frames == 0U) {
        return APPLE_AUD_OK;
    }
    if (valid_frames > total_frames) {
        valid_frames = total_frames;
    }

    int32_t rel_l_q30 = APPLE_DSP_Q30_ONE;
    int32_t rel_r_q30 = APPLE_DSP_Q30_ONE;
    if (vol_state != NULL) {
        int32_t eff_gain = apple_audio_vol_effective_gain_q30(vol_state);
        bool all_muted   = apple_audio_vol_is_all_muted(vol_state);
        (void)apple_speaker_dsp_set_master_gain(dsp, eff_gain);
        (void)apple_speaker_dsp_set_mute(dsp, all_muted);
        rel_l_q30 = apple_audio_vol_channel_rel_gain_q30(vol_state, 0U);
        rel_r_q30 = apple_audio_vol_channel_rel_gain_q30(vol_state, 1U);
    }

    int32_t stereo_chunk[32 * 2];
    uint32_t done = 0U;
    apple_aud_status_t ret = APPLE_AUD_OK;

    while (done < total_frames) {
        uint32_t chunk = total_frames - done;
        if (chunk > 32U) {
            chunk = 32U;
        }
        for (uint32_t f = 0U; f < chunk; ++f) {
            uint32_t abs_frame = done + f;
            int32_t l = 0;
            int32_t r = 0;
            if (abs_frame < valid_frames) {
                if (host_channels == 1U) {
                    int32_t m = apple_audio_read_host_sample_q31(
                        host_pcm, abs_frame, bits_per_sample, is_float32);
                    l = m;
                    r = m;
                } else {
                    l = apple_audio_read_host_sample_q31(
                        host_pcm, abs_frame * 2U, bits_per_sample, is_float32);
                    r = apple_audio_read_host_sample_q31(
                        host_pcm, (abs_frame * 2U) + 1U, bits_per_sample, is_float32);
                }
                if (rel_l_q30 != APPLE_DSP_Q30_ONE) {
                    l = dsp_sat_i32(dsp_asr64_round((int64_t)l * (int64_t)rel_l_q30, 30U));
                }
                if (rel_r_q30 != APPLE_DSP_Q30_ONE) {
                    r = dsp_sat_i32(dsp_asr64_round((int64_t)r * (int64_t)rel_r_q30, 30U));
                }
            }
            stereo_chunk[(size_t)f * 2U]      = l;
            stereo_chunk[(size_t)f * 2U + 1U] = r;
        }

        apple_aud_status_t st = apple_speaker_dsp_process_stereo_to_speakers(
            dsp,
            stereo_chunk,
            out_speakers_q31 + ((size_t)done * (size_t)spk_ch),
            chunk);
        if (st == APPLE_AUD_ERR_SAFETY_TRIP) {
            ret = APPLE_AUD_ERR_SAFETY_TRIP;
        }
        done += chunk;
    }

    if (out_bytes_written) {
        *out_bytes_written = (uint32_t)req_bytes64;
    }
    return ret;
}

/* ==========================================================================
 * Pure-Integer (0 FPU) Apple AOP 3-Mic Delay-and-Sum + Adaptive NLMS Beamformer
 * ========================================================================== */

void apple_aop_beamformer_reset(apple_aop_beamformer_t *bf) {
    if (!bf) {
        return;
    }
    apple_aud_memzero(bf->delay_line, sizeof(bf->delay_line));
    apple_aud_memzero(bf->dc_ema_q31, sizeof(bf->dc_ema_q31));
    apple_aud_memzero(bf->xref0_hist, sizeof(bf->xref0_hist));
    apple_aud_memzero(bf->xref1_hist, sizeof(bf->xref1_hist));
    apple_aud_memzero(bf->w0_q30, sizeof(bf->w0_q30));
    apple_aud_memzero(bf->w1_q30, sizeof(bf->w1_q30));
    bf->delay_idx        = 0U;
    bf->hist_idx         = 0U;
    bf->frames_processed = 0ULL;
    /* Arm 120 ms zero-mute + 20 ms linear fade-in to kill AOP PDM turn-on DC pop */
    uint32_t rate = (bf->sample_rate_hz != 0U) ? bf->sample_rate_hz : 48000U;
    uint32_t fade_samples = (rate * 20U) / 1000U;
    if (fade_samples == 0U) {
        fade_samples = 1U;
    }
    bf->startup_mute_remaining = (rate * 120U) / 1000U;
    bf->startup_fade_remaining = fade_samples;
    bf->startup_fade_gain_q30  = 0;
    bf->startup_fade_step_q30  = (int32_t)(APPLE_DSP_Q30_ONE / (int32_t)fade_samples);
}

apple_aud_status_t apple_aop_beamformer_init(apple_aop_beamformer_t *bf,
                                             uint32_t sample_rate_hz) {
    if (!bf) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_aud_memzero(bf, sizeof(*bf));
    bf->sample_rate_hz = (sample_rate_hz != 0U) ? sample_rate_hz : 48000U;
    bf->delay_samples[0] = 0U;
    bf->delay_samples[1] = 0U;
    bf->delay_samples[2] = 0U;
    bf->nlms_enabled   = true;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_aop_beamformer_set_delays(apple_aop_beamformer_t *bf,
                                                   uint32_t d0,
                                                   uint32_t d1,
                                                   uint32_t d2,
                                                   bool nlms_enabled) {
    if (!bf || d0 >= APPLE_AOP_MAX_DELAY || d1 >= APPLE_AOP_MAX_DELAY || d2 >= APPLE_AOP_MAX_DELAY) {
        return APPLE_AUD_ERR_INVALID;
    }
    bf->delay_samples[0] = d0;
    bf->delay_samples[1] = d1;
    bf->delay_samples[2] = d2;
    bf->nlms_enabled     = nlms_enabled;
    return APPLE_AUD_OK;
}

/* Pure-integer C1-smooth hyperbolic soft-knee limiter for AOP DMIC capture:
 *   - Bit-exact 1:1 linear pass-through for |x| <= knee (0x72000000 = -1.0 dBFS, ~29184 PCM16)
 *   - Smooth rational compression knee + (H * excess) / (H + excess) approaching
 *     ceiling 0x7F000000 (-0.07 dBFS, ~32512 PCM16) with continuous slope = 1 at knee.
 *   - Zero FPU, zero overflow, zero hard-clipping or integer wraparound on close speech.
 */
static inline int32_t dsp_soft_limit_q31(int64_t x_q31) {
    const uint64_t knee = 0x72000000ULL; /* ~ -1.0 dBFS (~29184 PCM16) */
    const uint64_t head = 0x0D000000ULL; /* ceiling = knee + head = 0x7F000000 (~32512 PCM16) */
    bool neg = (x_q31 < 0LL);
    uint64_t mag = neg ? ((x_q31 == INT64_MIN) ? (uint64_t)INT64_MAX : (uint64_t)(-x_q31))
                       : (uint64_t)x_q31;
    if (mag <= knee) {
        return neg ? -(int32_t)mag : (int32_t)mag;
    }
    uint64_t excess = mag - knee;
    if (excess > 0x00000007FFFFFFFFULL) {
        excess = 0x00000007FFFFFFFFULL;
    }
    uint64_t comp = (head * excess) / (head + excess);
    int32_t limited = (int32_t)(knee + comp);
    return neg ? -limited : limited;
}

static apple_aud_status_t aop_bf_process_internal(apple_aop_beamformer_t *bf,
                                                  const uint32_t *in_3ch_f32_bits,
                                                  int16_t *out_pcm16,
                                                  int32_t *out_q31,
                                                  uint32_t num_frames,
                                                  uint32_t out_channels,
                                                  int32_t gain_q24,
                                                  bool muted) {
    if (!bf || !in_3ch_f32_bits || (!out_pcm16 && !out_q31) ||
        (out_channels != 1U && out_channels != 2U)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (num_frames == 0U) {
        return APPLE_AUD_OK;
    }

    int32_t eff_gain_q24 = muted ? 0 : dsp_clamp_i32(gain_q24, 0, APPLE_DSP_Q24_MAX_GAIN);
    const int32_t w_limit = APPLE_DSP_Q31_MAX;
    /* Combined fixed +24 dB (16x) AOP DMIC digital preamp makeup gain and Q24 user volume:
     * (sample_q31 * 16 * eff_gain_q24) >> 24 == (sample_q31 * eff_gain_q24) >> (24 - 4).
     * Peak |sample_q31 * eff_gain_q24| <= 2^31 * 2^28 = 2^59 << INT64_MAX (zero overflow!). */
    const unsigned int gain_shift = 24U - APPLE_AOP_DMIC_PREAMP_SHIFT;

    for (uint32_t f = 0U; f < num_frames; ++f) {
        size_t in_base = (size_t)f * 3U;
        int32_t aligned[3];

        /* 1. Unpack IEEE-754 float32 bits -> Q31, remove DC via 1-pole EMA, apply steering delays */
        for (uint32_t ch = 0U; ch < 3U; ++ch) {
            int32_t raw_q31 = apple_dsp_f32_bits_to_q31(in_3ch_f32_bits[in_base + ch]);
            int64_t dc_diff = (int64_t)raw_q31 - (int64_t)bf->dc_ema_q31[ch];
            bf->dc_ema_q31[ch] = dsp_sat_i32((int64_t)bf->dc_ema_q31[ch] + dsp_asr64(dc_diff, 9U));
            int32_t hp_q31 = dsp_sat_i32((int64_t)raw_q31 - (int64_t)bf->dc_ema_q31[ch]);

            bf->delay_line[ch][bf->delay_idx] = hp_q31;
            uint32_t d = bf->delay_samples[ch];
            if (d >= APPLE_AOP_MAX_DELAY) {
                d = APPLE_AOP_MAX_DELAY - 1U;
            }
            uint32_t rd = (bf->delay_idx + APPLE_AOP_MAX_DELAY - d) % APPLE_AOP_MAX_DELAY;
            aligned[ch] = bf->delay_line[ch][rd];
        }
        bf->delay_idx = (bf->delay_idx + 1U) % APPLE_AOP_MAX_DELAY;

        /* During AOP PDM turn-on mute window (120 ms), allow DC-blocking EMA and
         * steering delay line to settle, skip NLMS adaptation so pop does not corrupt
         * filter weights, and output exact zero. */
        if (bf->startup_mute_remaining > 0U) {
            bf->startup_mute_remaining -= 1U;
            bf->frames_processed++;
            if (out_pcm16) {
                for (uint32_t c = 0U; c < out_channels; ++c) {
                    out_pcm16[((size_t)f * (size_t)out_channels) + c] = 0;
                }
            }
            if (out_q31) {
                for (uint32_t c = 0U; c < out_channels; ++c) {
                    out_q31[((size_t)f * (size_t)out_channels) + c] = 0;
                }
            }
            continue;
        }

        int64_t m0 = (int64_t)aligned[0];
        int64_t m1 = (int64_t)aligned[1];
        int64_t m2 = (int64_t)aligned[2];

        /* 2. Delay-and-sum broadside target + GSC differential spatial noise references */
        int64_t d_mono_q31 = (m0 + m1 + m2) / 3LL;
        int32_t xref0 = (int32_t)((m0 - m1) >> 1);
        int32_t xref1 = (int32_t)((((m0 + m1) >> 1) - m2) >> 1);

        int64_t v_hat_q31 = 0LL;
        if (bf->nlms_enabled) {
            bf->xref0_hist[bf->hist_idx] = xref0;
            bf->xref1_hist[bf->hist_idx] = xref1;

            int64_t energy_q30 = (1LL << 18); /* Regularization floor */
            for (uint32_t k = 0U; k < APPLE_AOP_NLMS_TAPS; ++k) {
                uint32_t idx = (bf->hist_idx + APPLE_AOP_NLMS_TAPS - k) & (APPLE_AOP_NLMS_TAPS - 1U);
                int64_t x0 = (int64_t)bf->xref0_hist[idx];
                int64_t x1 = (int64_t)bf->xref1_hist[idx];

                v_hat_q31 += dsp_asr64((int64_t)bf->w0_q30[k] * x0, 30U);
                v_hat_q31 += dsp_asr64((int64_t)bf->w1_q30[k] * x1, 30U);

                int64_t x0_15 = dsp_asr64(x0, 16U);
                int64_t x1_15 = dsp_asr64(x1, 16U);
                energy_q30 += (x0_15 * x0_15) + (x1_15 * x1_15);
            }

            int32_t e_mono_q31 = dsp_sat_i32(d_mono_q31 - v_hat_q31);
            int64_t e15 = dsp_asr64((int64_t)e_mono_q31, 16U);

            /* Hoist NLMS division outside 16-tap loop (1 div instead of 32 per frame!).
             * Retain 16 fractional bits: step_scale_q16 = (e15 * 2^43) / energy_q30;
             * |e15| <= 2^15 => |e15 * 2^43| <= 2^58 << INT64_MAX;
             * |step_scale_q16| <= 2^40 => |step_scale_q16 * x_15| <= 2^55 << INT64_MAX. */
            int64_t step_scale_q16 = (e15 * (1LL << 43)) / energy_q30;

            /* Fixed-point NLMS weight update (mu = 1/8, leaky decay) */
            for (uint32_t k = 0U; k < APPLE_AOP_NLMS_TAPS; ++k) {
                uint32_t idx = (bf->hist_idx + APPLE_AOP_NLMS_TAPS - k) & (APPLE_AOP_NLMS_TAPS - 1U);
                int64_t x0_15 = dsp_asr64((int64_t)bf->xref0_hist[idx], 16U);
                int64_t x1_15 = dsp_asr64((int64_t)bf->xref1_hist[idx], 16U);

                int64_t dw0 = dsp_asr64(step_scale_q16 * x0_15, 16U);
                int64_t dw1 = dsp_asr64(step_scale_q16 * x1_15, 16U);

                int64_t next_w0 = (int64_t)bf->w0_q30[k] - dsp_asr64((int64_t)bf->w0_q30[k], 14U) + dw0;
                int64_t next_w1 = (int64_t)bf->w1_q30[k] - dsp_asr64((int64_t)bf->w1_q30[k], 14U) + dw1;
                bf->w0_q30[k] = dsp_clamp_i32((int32_t)dsp_sat_i32(next_w0), -w_limit, w_limit);
                bf->w1_q30[k] = dsp_clamp_i32((int32_t)dsp_sat_i32(next_w1), -w_limit, w_limit);
            }

            bf->hist_idx = (bf->hist_idx + 1U) & (APPLE_AOP_NLMS_TAPS - 1U);
        }

        bf->frames_processed++;

        /* Linear 20 ms fade-in envelope after PDM turn-on mute window */
        int32_t fade_q30 = APPLE_DSP_Q30_ONE;
        if (bf->startup_fade_remaining > 0U) {
            fade_q30 = bf->startup_fade_gain_q30;
            int32_t next_fade = bf->startup_fade_gain_q30 + bf->startup_fade_step_q30;
            bf->startup_fade_gain_q30 = (next_fade > APPLE_DSP_Q30_ONE) ? APPLE_DSP_Q30_ONE : next_fade;
            bf->startup_fade_remaining -= 1U;
        }

        if (eff_gain_q24 == 0) {
            if (out_pcm16) {
                for (uint32_t c = 0U; c < out_channels; ++c) {
                    out_pcm16[((size_t)f * (size_t)out_channels) + c] = 0;
                }
            }
            if (out_q31) {
                for (uint32_t c = 0U; c < out_channels; ++c) {
                    out_q31[((size_t)f * (size_t)out_channels) + c] = 0;
                }
            }
            continue;
        }

        if (out_channels == 1U) {
            int32_t clean = dsp_sat_i32(d_mono_q31 - v_hat_q31);
            int64_t scaled = dsp_asr64_round((int64_t)clean * (int64_t)eff_gain_q24, gain_shift);
            int32_t limited = dsp_soft_limit_q31(scaled);
            if (fade_q30 < APPLE_DSP_Q30_ONE) {
                limited = (int32_t)dsp_asr64_round((int64_t)limited * (int64_t)fade_q30, 30U);
            }
            if (out_pcm16) {
                out_pcm16[f] = dsp_q31_to_pcm16((int64_t)limited);
            }
            if (out_q31) {
                out_q31[f] = limited;
            }
        } else {
            int32_t clean_l = dsp_sat_i32(((2LL * m0 + m2) / 3LL) - v_hat_q31);
            int32_t clean_r = dsp_sat_i32(((2LL * m1 + m2) / 3LL) - v_hat_q31);
            int64_t sl = dsp_asr64_round((int64_t)clean_l * (int64_t)eff_gain_q24, gain_shift);
            int64_t sr = dsp_asr64_round((int64_t)clean_r * (int64_t)eff_gain_q24, gain_shift);
            int32_t lim_l = dsp_soft_limit_q31(sl);
            int32_t lim_r = dsp_soft_limit_q31(sr);
            if (fade_q30 < APPLE_DSP_Q30_ONE) {
                lim_l = (int32_t)dsp_asr64_round((int64_t)lim_l * (int64_t)fade_q30, 30U);
                lim_r = (int32_t)dsp_asr64_round((int64_t)lim_r * (int64_t)fade_q30, 30U);
            }
            size_t out_base = (size_t)f * 2U;
            if (out_pcm16) {
                out_pcm16[out_base]      = dsp_q31_to_pcm16((int64_t)lim_l);
                out_pcm16[out_base + 1U] = dsp_q31_to_pcm16((int64_t)lim_r);
            }
            if (out_q31) {
                out_q31[out_base]      = lim_l;
                out_q31[out_base + 1U] = lim_r;
            }
        }
    }

    return APPLE_AUD_OK;
}

apple_aud_status_t apple_aop_beamformer_process_f32_to_pcm16(
    apple_aop_beamformer_t *bf,
    const uint32_t *in_3ch_f32_bits,
    int16_t *out_pcm16,
    uint32_t num_frames,
    uint32_t out_channels,
    int32_t gain_q24,
    bool muted) {
    if (!out_pcm16) {
        return APPLE_AUD_ERR_INVALID;
    }
    return aop_bf_process_internal(
        bf, in_3ch_f32_bits, out_pcm16, NULL, num_frames, out_channels, gain_q24, muted);
}

apple_aud_status_t apple_aop_beamformer_process_f32_to_q31(
    apple_aop_beamformer_t *bf,
    const uint32_t *in_3ch_f32_bits,
    int32_t *out_q31,
    uint32_t num_frames,
    uint32_t out_channels,
    int32_t gain_q24,
    bool muted) {
    if (!out_q31) {
        return APPLE_AUD_ERR_INVALID;
    }
    return aop_bf_process_internal(
        bf, in_3ch_f32_bits, NULL, out_q31, num_frames, out_channels, gain_q24, muted);
}

void apple_audio_write_host_sample_q31(uint8_t *base,
                                       uint32_t sample_index,
                                       int32_t sample_q31,
                                       uint32_t bits_per_sample,
                                       bool is_float32) {
    if (!base) {
        return;
    }
    if (is_float32) {
        uint32_t bits = apple_dsp_q31_to_f32_bits(sample_q31);
        uint8_t *p = base + ((size_t)sample_index * 4U);
        p[0] = (uint8_t)(bits & 0xFFU);
        p[1] = (uint8_t)((bits >> 8) & 0xFFU);
        p[2] = (uint8_t)((bits >> 16) & 0xFFU);
        p[3] = (uint8_t)((bits >> 24) & 0xFFU);
        return;
    }
    if (bits_per_sample == 16U) {
        int16_t v = dsp_q31_to_pcm16((int64_t)sample_q31);
        uint16_t u = (uint16_t)v;
        uint8_t *p = base + ((size_t)sample_index * 2U);
        p[0] = (uint8_t)(u & 0xFFU);
        p[1] = (uint8_t)((u >> 8) & 0xFFU);
        return;
    }
    if (bits_per_sample == 24U) {
        uint8_t *p = base + ((size_t)sample_index * 3U);
        uint32_t u = (uint32_t)sample_q31;
        p[0] = (uint8_t)((u >> 8) & 0xFFU);
        p[1] = (uint8_t)((u >> 16) & 0xFFU);
        p[2] = (uint8_t)((u >> 24) & 0xFFU);
        return;
    }
    uint32_t u = (uint32_t)sample_q31;
    uint8_t *p = base + ((size_t)sample_index * 4U);
    p[0] = (uint8_t)(u & 0xFFU);
    p[1] = (uint8_t)((u >> 8) & 0xFFU);
    p[2] = (uint8_t)((u >> 16) & 0xFFU);
    p[3] = (uint8_t)((u >> 24) & 0xFFU);
}

static inline int32_t dsp_apply_gain_q24_i32(int32_t sample_q31, int32_t gain_q24, bool muted) {
    if (muted || gain_q24 <= 0) {
        return 0;
    }
    int64_t prod = (int64_t)sample_q31 * (int64_t)gain_q24;
    int64_t scaled = dsp_asr64(prod, 24U);
    if (scaled > (int64_t)APPLE_DSP_Q31_MAX) {
        return APPLE_DSP_Q31_MAX;
    }
    if (scaled < -(int64_t)APPLE_DSP_Q31_MAX) {
        return -APPLE_DSP_Q31_MAX;
    }
    return (int32_t)scaled;
}

static inline int32_t dsp_abs_pcm16(int16_t s) {
    return (s == (int16_t)-32768) ? 32768 : ((s < 0) ? -(int32_t)s : (int32_t)s);
}

/* 64-bit burst staging read from non-cached cyclic DMA ring into L1 stack buffer:
 * halves non-cached bus transactions and removes per-word wrap branching. */
static void dsp_stage_dma_ring_words_u64(uint32_t *dst,
                                         const volatile uint32_t *ring_u32,
                                         uint32_t ring_words,
                                         uint32_t *word_off_io,
                                         uint32_t count_words) {
    uint32_t off = *word_off_io;
    uint32_t rem = count_words;
    uint32_t *out = dst;
    while (rem > 0U) {
        uint32_t span = ring_words - off;
        if (span > rem) {
            span = rem;
        }
        const volatile uint32_t *src = ring_u32 + off;
        uint32_t left = span;
        if (left > 0U && (((uintptr_t)src & 7U) != 0U)) {
            *out++ = *src++;
            left--;
        }
        const volatile uint64_t *src64 = (const volatile uint64_t *)(const volatile void *)src;
        while (left >= 2U) {
            uint64_t q = *src64++;
            out[0] = (uint32_t)(q & 0xFFFFFFFFULL);
            out[1] = (uint32_t)(q >> 32);
            out += 2;
            left -= 2U;
        }
        if (left > 0U) {
            const volatile uint32_t *tail = (const volatile uint32_t *)(const volatile void *)src64;
            *out++ = *tail;
        }
        off += span;
        if (off >= ring_words) {
            off = 0U;
        }
        rem -= span;
    }
    *word_off_io = off;
}

apple_aud_status_t apple_audio_materialize_capture_packet(
    apple_aop_beamformer_t *bf,
    const apple_audio_vol_mute_state_t *cap_vol,
    const volatile uint32_t *dma_ring_u32,
    uint32_t dma_ring_bytes,
    uint32_t dma_byte_offset,
    uint8_t *dst_host_packet,
    uint32_t num_frames,
    uint32_t host_channels,
    uint32_t bits_per_sample,
    bool is_float32,
    bool use_aop_3ch_f32,
    int32_t *peak_pcm16_out) {
    if (!dma_ring_u32 || !dst_host_packet || dma_ring_bytes < 4U || (dma_ring_bytes & 3U) != 0U ||
        (dma_byte_offset & 3U) != 0U || (host_channels != 1U && host_channels != 2U) ||
        (bits_per_sample != 16U && bits_per_sample != 24U && bits_per_sample != 32U)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (is_float32 && bits_per_sample != 32U) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (use_aop_3ch_f32 && !bf) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (peak_pcm16_out) {
        *peak_pcm16_out = 0;
    }
    if (num_frames == 0U) {
        return APPLE_AUD_OK;
    }

    uint32_t dma_ch = use_aop_3ch_f32 ? 3U : 2U;
    uint64_t req_in_bytes = (uint64_t)num_frames * (uint64_t)dma_ch * (uint64_t)sizeof(uint32_t);
    if (req_in_bytes > (uint64_t)dma_ring_bytes) {
        return APPLE_AUD_ERR_INVALID;
    }

    int32_t cap_gain_q24 = cap_vol ? apple_audio_vol_effective_gain_q24(cap_vol) : APPLE_DSP_Q24_ONE;
    bool cap_muted = cap_vol ? apple_audio_vol_is_all_muted(cap_vol) : false;

    uint32_t ring_words = dma_ring_bytes / 4U;
    uint32_t word_off = (dma_byte_offset % dma_ring_bytes) / 4U;
    int32_t max_peak16 = 0;

    if (use_aop_3ch_f32) {
        uint32_t aop_chunk[64 * 3]; /* 768 B L1 stack staging buffer */
        int32_t  q31_chunk[128];    /* 512 B stack */
        uint32_t done = 0U;
        while (done < num_frames) {
            uint32_t chunk = num_frames - done;
            if (chunk > 64U) {
                chunk = 64U;
            }
            dsp_stage_dma_ring_words_u64(aop_chunk, dma_ring_u32, ring_words, &word_off, chunk * 3U);
            if (bits_per_sample == 16U && !is_float32) {
                int16_t pcm_chunk[128]; /* 256 B stack (alignment-safe) */
                apple_aud_status_t st = apple_aop_beamformer_process_f32_to_pcm16(
                    bf, aop_chunk, pcm_chunk, chunk, host_channels, cap_gain_q24, cap_muted);
                if (st != APPLE_AUD_OK) {
                    return st;
                }
                uint32_t total_samples = chunk * host_channels;
                for (uint32_t s = 0U; s < total_samples; ++s) {
                    int16_t v = pcm_chunk[s];
                    int32_t a = dsp_abs_pcm16(v);
                    if (a > max_peak16) {
                        max_peak16 = a;
                    }
                    uint16_t u = (uint16_t)v;
                    uint8_t *p = dst_host_packet + (((size_t)(done * host_channels) + (size_t)s) * 2U);
                    p[0] = (uint8_t)(u & 0xFFU);
                    p[1] = (uint8_t)((u >> 8) & 0xFFU);
                }
            } else {
                apple_aud_status_t st = apple_aop_beamformer_process_f32_to_q31(
                    bf, aop_chunk, q31_chunk, chunk, host_channels, cap_gain_q24, cap_muted);
                if (st != APPLE_AUD_OK) {
                    return st;
                }
                uint32_t total_samples = chunk * host_channels;
                for (uint32_t s = 0U; s < total_samples; ++s) {
                    int32_t q = q31_chunk[s];
                    int32_t a = dsp_abs_pcm16(dsp_q31_to_pcm16((int64_t)q));
                    if (a > max_peak16) {
                        max_peak16 = a;
                    }
                    apple_audio_write_host_sample_q31(
                        dst_host_packet,
                        (done * host_channels) + s,
                        q,
                        bits_per_sample,
                        is_float32);
                }
            }
            done += chunk;
        }
    } else {
        uint32_t trrs_chunk[64 * 2]; /* 512 B L1 stack staging buffer */
        uint32_t done = 0U;
        while (done < num_frames) {
            uint32_t chunk = num_frames - done;
            if (chunk > 64U) {
                chunk = 64U;
            }
            dsp_stage_dma_ring_words_u64(trrs_chunk, dma_ring_u32, ring_words, &word_off, chunk * 2U);
            for (uint32_t f = 0U; f < chunk; ++f) {
                uint32_t abs_frame = done + f;
                /* CS42L84 TRRS headset ADC is mono on ASP TX CH1 (left slot `l`; right slot is 0).
                 * Use `l` directly for mono (no -6 dB loss) and duplicate `l` to both L/R for stereo. */
                int32_t mic = dsp_apply_gain_q24_i32((int32_t)trrs_chunk[f * 2U], cap_gain_q24, cap_muted);
                int32_t a = dsp_abs_pcm16(dsp_q31_to_pcm16((int64_t)mic));
                if (a > max_peak16) {
                    max_peak16 = a;
                }
                if (host_channels == 1U) {
                    apple_audio_write_host_sample_q31(
                        dst_host_packet, abs_frame, mic, bits_per_sample, is_float32);
                } else {
                    apple_audio_write_host_sample_q31(
                        dst_host_packet, abs_frame * 2U, mic, bits_per_sample, is_float32);
                    apple_audio_write_host_sample_q31(
                        dst_host_packet, abs_frame * 2U + 1U, mic, bits_per_sample, is_float32);
                }
            }
            done += chunk;
        }
    }

    if (peak_pcm16_out) {
        *peak_pcm16_out = max_peak16;
    }
    return APPLE_AUD_OK;
}
