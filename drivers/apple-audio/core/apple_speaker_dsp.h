/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Mandatory Real-Time Speaker Protection DSP (Freestanding C11)
 *
 * CRITICAL HARDWARE SAFETY MODULE:
 *   MacBook Pro (Mac16,5 / T6041, 6 speakers) and MacBook Air (J413 / T8112,
 *   4 speakers) use high-voltage smart amplifiers driving miniature acoustic
 *   transducers with tiny voice coils. Without real-time protection, DC offset,
 *   bass sent to tweeters, peak clipping, or sustained thermal overload will
 *   permanently destroy the speakers within milliseconds.
 *
 * 100% Fixed-Point Integer Math (Q28/Q30/Q31, 64-bit accumulators):
 *   - Zero float / double / libm dependencies
 *   - Safe to execute at Windows Kernel DISPATCH_LEVEL / DPC without FPU traps
 *
 * Per-channel 4-stage protection chain:
 *   1. DC-offset fault detector + 4th-order Butterworth (BW4, -24 dB/oct)
 *      sub-sonic woofer HPF (95 Hz J715/J415 15" Air, 80 Hz J413/T8132 13" Air,
 *      65 Hz MacBook Pro) + 4th-order Linkwitz-Riley (LR4, -24 dB/oct, 0 deg
 *      in-phase) complementary crossover (2200 Hz J715/J415, 2100 Hz others) +
 *      per-channel acoustic calibration trim + smooth master volume/mute ramp +
 *      split-band (<240 Hz Air / <120 Hz Pro) peak-held woofer excursion guard
 *   2. 16-sample lookahead ramped-attack + 20 ms peak-held brickwall limiter
 *      (strict hard ceiling per woofer / tweeter — zero overshoots guaranteed)
 *   3. Continuous RMS thermal power & voice-coil temperature estimator with
 *      attack/release envelope + smoothly slewed progressive soft thermal gain
 *   4. Hard safety trip latch (SPEAKER_TRIP_OVER_TEMP | SPEAKER_TRIP_DC_FAULT |
 *      SPEAKER_TRIP_AMP_FAULT) that ramps output to 0 and commands immediate
 *      emergency hardware mute on all SN012776 speaker amplifiers.
 */

#ifndef APPLE_SPEAKER_DSP_H_
#define APPLE_SPEAKER_DSP_H_

#include "apple_audio_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed-point scale constants */
#define APPLE_DSP_Q24_ONE          (1 << 24)  /* 16777216 (1.0x in Q24) */
#define APPLE_DSP_Q24_MAX_GAIN     (1 << 28)  /* 268435456 (16.0x / +24.08 dB max Q24 gain) */
#define APPLE_DSP_Q28_ONE          (1 << 28)  /* 268435456 */
#define APPLE_DSP_Q30_ONE          (1 << 30)  /* 1073741824 */
#define APPLE_DSP_Q31_MAX          2147483647 /* +0.9999999995 (0 dBFS) */
#define APPLE_AOP_DMIC_PREAMP_SHIFT 4U        /* +24.08 dB (16x) digital preamp makeup for AOP PDM mics */

#define APPLE_DSP_MAX_CHANNELS        APPLE_AUDIO_MAX_SPEAKERS
#define APPLE_DSP_LOOKAHEAD_LEN       16U        /* 16 samples = 0.33 ms @ 48 kHz */
#define APPLE_DSP_TRIP_RAMP_LEN       32U        /* 32 samples = 0.67 ms zero-ramp on trip */
#define APPLE_DSP_AMBIENT_TEMP_MC     25000      /* 25.0 deg C ambient */
#define APPLE_DSP_DEFAULT_SAFE_GAIN   536870912  /* 0.50x (-6 dB) safe initial speaker gain */
#define APPLE_DSP_DC_EMA_SHIFT_48K    12U        /* alpha = 1/4096 (fc = 1.86 Hz @ 48 kHz) */
#define APPLE_DSP_DC_EMA_SHIFT_96K    13U        /* alpha = 1/8192 (fc = 1.86 Hz @ 96 kHz) */

/* Hard safety trip bitmask flags */
#define SPEAKER_TRIP_NONE          0U
#define SPEAKER_TRIP_OVER_TEMP     (1U << 0)  /* Voice-coil or amp die over-temp */
#define SPEAKER_TRIP_DC_FAULT      (1U << 1)  /* Sustained DC offset on PCM stream */
#define SPEAKER_TRIP_AMP_FAULT     (1U << 2)  /* SN012776 hardware fault latch */

/* Emergency hardware mute callback invoked immediately on ANY safety trip */
typedef void (*apple_dsp_emergency_mute_fn)(void *ctx, uint32_t trip_flags);

/* 2nd-order biquad HPF (Transposed Direct Form II, Q28 coeffs, 64-bit state) */
typedef struct {
    int32_t b0_q28;
    int32_t b1_q28;
    int32_t b2_q28;
    int32_t a1_q28;
    int32_t a2_q28;
    int64_t z1_q59;
    int64_t z2_q59;
} apple_dsp_biquad_t;

/* Per-channel configurable safety profile */
typedef struct {
    apple_spk_role_t role;
    apple_spk_side_t side;
    int32_t          peak_ceiling_q31;       /* Strict brickwall peak ceiling */
    int32_t          dc_fault_thresh_q31;    /* Sustained raw DC offset threshold */
    uint32_t         dc_ema_shift;           /* 1-pole DC estimator LPF shift (12 @ 48 kHz -> 1.86 Hz) */
    uint32_t         dc_fault_hold_samples;  /* Consecutive samples above DC thresh to trip (100 ms) */
    uint32_t         thermal_attack_shift;   /* Power envelope attack shift (smaller = faster) */
    uint32_t         thermal_release_shift;  /* Power envelope release shift */
    int32_t          thermal_rth_mc;         /* Millidegrees C rise at Q30 full power (1.0) */
    int32_t          thermal_soft_start_mc;  /* Soft thermal attenuation onset (e.g. 75000 mC) */
    int32_t          thermal_hard_trip_mc;   /* Hard thermal trip threshold (e.g. 105000 mC) */
    int32_t          thermal_min_gain_q30;   /* Soft attenuation floor (e.g. 0.60 in Q30) */
    uint32_t         excursion_lpf_shift;    /* 1-pole bass LPF shift for woofer excursion guard */
    int32_t          excursion_limit_q31;    /* Bass displacement threshold (0 = disabled, tweeters) */
    int32_t          excursion_min_gain_q30; /* Excursion limiter floor in Q30 */
    int32_t          channel_trim_q30;       /* Static acoustic balance trim (strictly <= Q30_ONE) */
} apple_dsp_chan_cfg_t;

/* Per-channel runtime protection state */
typedef struct {
    apple_dsp_chan_cfg_t cfg;
    apple_dsp_biquad_t   hpf;
    apple_dsp_biquad_t   hpf2;
    bool                 has_hpf2;
    apple_dsp_biquad_t   lpf;
    apple_dsp_biquad_t   lpf2;
    bool                 has_lpf;
    bool                 has_lpf2;

    /* Smooth zero-pop mute/unmute & master gain ramp state */
    int32_t              mute_gain_q30;

    /* DC offset estimator & fault counter */
    int32_t              dc_ema_q31;
    uint32_t             dc_fault_count;

    /* Woofer low-frequency excursion estimator & limiter */
    int32_t              excursion_lpf_q31;
    int32_t              excursion_env_q31;
    uint32_t             excursion_hold_samples;
    int32_t              excursion_gain_q30;
    bool                 excursion_limiting_active;

    /* Lookahead brickwall limiter */
    int32_t              la_buf[APPLE_DSP_LOOKAHEAD_LEN];
    int32_t              la_req_q30[APPLE_DSP_LOOKAHEAD_LEN];
    uint32_t             la_idx;
    int32_t              lim_gain_q30;
    uint32_t             lim_hold_samples;
    int32_t              peak_observed_q31;

    /* RMS thermal power estimator & soft attenuation */
    int32_t              rms_power_q30;
    int32_t              coil_temp_mc;
    int32_t              thermal_gain_q30;
    int32_t              peak_temp_mc;
    bool                 thermal_limiting_active;
} apple_dsp_chan_t;

/* Top-level Speaker Protection DSP engine */
typedef struct {
    apple_audio_soc_t           soc;
    uint32_t                    sample_rate_hz;
    uint32_t                    num_channels;
    apple_dsp_chan_t            ch[APPLE_DSP_MAX_CHANNELS];

    /* Smooth master gain & zero-pop mute ramp controls */
    int32_t                     master_gain_target_q30;
    int32_t                     master_ramp_step_q30;
    bool                        soft_muted;

    /* Hard safety trip state */
    uint32_t                    trip_flags;
    uint32_t                    trip_ramp_remaining;
    bool                        emergency_mute_sent;
    uint32_t                    emergency_mute_count;

    /* Callback wired to apple_sn012776_emergency_mute_all() */
    apple_dsp_emergency_mute_fn emergency_mute_cb;
    void                       *emergency_mute_ctx;

    uint64_t                    frames_processed;
} apple_speaker_dsp_t;

/* Initialize DSP engine for target SoC (Mac16,5 = 6ch, J413 = 4ch) & sample rate */
apple_aud_status_t apple_speaker_dsp_init(apple_speaker_dsp_t *dsp,
                                          apple_audio_soc_t soc,
                                          uint32_t sample_rate_hz,
                                          apple_dsp_emergency_mute_fn mute_cb,
                                          void *mute_ctx);

/* Reset filter/envelope states and clear a latched safety trip after fault cleared */
apple_aud_status_t apple_speaker_dsp_reset_trip(apple_speaker_dsp_t *dsp);

/* Cooldown auto-recovery: optionally advances passive thermal/DC cooldown by
 * `elapsed_ms` (when no audio frames are flowing) and clears the latched trip
 * ONLY once every channel's modeled coil temp cools strictly below
 * (thermal_soft_start_mc - 10000 mC) (soft_knee - 10 deg C), DC fault state
 * settles, and `hw_latches_clear` is true. Restarts mute_gain_q30 at 0 for a
 * clean 10 ms fade-in. Returns true if recovered (or already untripped).
 */
bool apple_speaker_dsp_try_recover(apple_speaker_dsp_t *dsp,
                                   uint32_t elapsed_ms,
                                   bool hw_latches_clear);

/* Set target master gain in Q30 (strictly clamped to [0, APPLE_DSP_Q30_ONE]; smoothly ramped) */
apple_aud_status_t apple_speaker_dsp_set_master_gain(apple_speaker_dsp_t *dsp,
                                                     int32_t gain_q30);

/* Smoothly ramp speaker output to silence (muted=true) or back to master gain (muted=false) */
apple_aud_status_t apple_speaker_dsp_set_mute(apple_speaker_dsp_t *dsp, bool muted);

/* Reset current ramp gain to 0 and clear DC-fault estimator state so stream start / D0 wake fades in cleanly */
apple_aud_status_t apple_speaker_dsp_start_fade_in(apple_speaker_dsp_t *dsp);

/* Pure-integer (zero-FPU / DISPATCH_LEVEL-safe) IEEE-754 float32 <-> Q31 PCM converters */
int32_t  apple_dsp_f32_bits_to_q31(uint32_t f32_bits);
uint32_t apple_dsp_q31_to_f32_bits(int32_t q31);

/* Pure-integer (zero-FPU) ACX Q16.16 dB volume (1/65536 dB) -> Q30 linear gain converter.
 *   - db_q16 <= -96 dB -> 0
 *   - db_q16 == 0 dB   -> APPLE_DSP_Q30_ONE (1.0x)
 *   - db_q16 > 0 dB    -> mic boost clamped to +6 dB (<= APPLE_DSP_Q31_MAX)
 */
int32_t  apple_dsp_db_q16_to_gain_q30(int32_t db_q16);

/* Pure-integer (zero-FPU) ACX Q16.16 dB volume (1/65536 dB) -> Q24 linear gain converter.
 * Supports full capture slider boost range without int32_t overflow:
 *   - db_q16 <= -96 dB -> 0
 *   - db_q16 == 0 dB   -> APPLE_DSP_Q24_ONE (1 << 24 = 1.0x)
 *   - db_q16 > 0 dB    -> clamped to +24 dB (<= APPLE_DSP_Q24_MAX_GAIN = 1 << 28 = 16.0x)
 */
int32_t  apple_dsp_db_q16_to_gain_q24(int32_t db_q16);

/* Pure-integer (zero-FPU) Apple AOP 3-mic FLOAT_LE beamformed downmix + host gain/mute:
 *   - Input:  num_frames * 3 IEEE-754 float32 bit patterns (12 bytes/frame from admac-aop-audio RX ch 1)
 *   - Mono   (out_channels == 1): (mic0 + mic1 + mic2) / 3
 *   - Stereo (out_channels == 2): L = (2*mic0 + mic2) / 3, R = (2*mic1 + mic2) / 3
 *   - NaN / subnormal / +-0 -> 0; +/-Inf and >1.0 clip cleanly via saturating integer math.
 */
apple_aud_status_t apple_audio_downmix_aop_3ch_f32_to_pcm16(
    const uint32_t *in_3ch_f32_bits,
    int16_t *out_pcm16,
    uint32_t num_frames,
    uint32_t out_channels,
    int32_t gain_q30,
    bool muted);

apple_aud_status_t apple_audio_downmix_aop_3ch_f32_to_q31(
    const uint32_t *in_3ch_f32_bits,
    int32_t *out_q31,
    uint32_t num_frames,
    uint32_t out_channels,
    int32_t gain_q30,
    bool muted);

/* Pure-integer (0 FPU) Apple AOP 3-mic Delay-and-Sum + Fixed-Point GSC NLMS Beamformer */
#define APPLE_AOP_MAX_DELAY  8U
#define APPLE_AOP_NLMS_TAPS  16U

typedef struct {
    uint32_t sample_rate_hz;
    uint32_t delay_samples[APPLE_AUDIO_MAX_DMIC_CH];
    int32_t  delay_line[APPLE_AUDIO_MAX_DMIC_CH][APPLE_AOP_MAX_DELAY];
    uint32_t delay_idx;
    int32_t  dc_ema_q31[APPLE_AUDIO_MAX_DMIC_CH];
    int32_t  xref0_hist[APPLE_AOP_NLMS_TAPS];
    int32_t  xref1_hist[APPLE_AOP_NLMS_TAPS];
    int32_t  w0_q30[APPLE_AOP_NLMS_TAPS];
    int32_t  w1_q30[APPLE_AOP_NLMS_TAPS];
    uint32_t hist_idx;
    bool     nlms_enabled;
    uint32_t startup_mute_remaining; /* 120 ms PDM turn-on zero-mute window (armed by reset) */
    uint32_t startup_fade_remaining; /*  20 ms linear fade-in after mute window */
    int32_t  startup_fade_gain_q30;  /* Current fade-in gain [0 .. APPLE_DSP_Q30_ONE] */
    int32_t  startup_fade_step_q30;  /* Per-sample linear fade-in step in Q30 */
    uint64_t frames_processed;
} apple_aop_beamformer_t;

apple_aud_status_t apple_aop_beamformer_init(apple_aop_beamformer_t *bf,
                                             uint32_t sample_rate_hz);
void apple_aop_beamformer_reset(apple_aop_beamformer_t *bf);
apple_aud_status_t apple_aop_beamformer_set_delays(apple_aop_beamformer_t *bf,
                                                   uint32_t d0,
                                                   uint32_t d1,
                                                   uint32_t d2,
                                                   bool nlms_enabled);
apple_aud_status_t apple_aop_beamformer_process_f32_to_pcm16(
    apple_aop_beamformer_t *bf,
    const uint32_t *in_3ch_f32_bits,
    int16_t *out_pcm16,
    uint32_t num_frames,
    uint32_t out_channels,
    int32_t gain_q24,
    bool muted);
apple_aud_status_t apple_aop_beamformer_process_f32_to_q31(
    apple_aop_beamformer_t *bf,
    const uint32_t *in_3ch_f32_bits,
    int32_t *out_q31,
    uint32_t num_frames,
    uint32_t out_channels,
    int32_t gain_q24,
    bool muted);

/* Route stereo IEEE-754 float32 (passed as uint32_t bit patterns, zero FPU!) into all
 * SoC speaker channels through the mandatory per-channel protection DSP chain.
 */
apple_aud_status_t apple_speaker_dsp_process_stereo_f32_to_speakers(
    apple_speaker_dsp_t *dsp,
    const uint32_t *in_stereo_f32_bits,
    int32_t *out_speakers,
    uint32_t num_frames);

/* Process one single channel sample (accepts int64_t pre-gain input so overdrive
 * beyond Q31 full scale is handled cleanly by the brickwall limiter).
 */
int32_t apple_speaker_dsp_process_channel_sample(apple_speaker_dsp_t *dsp,
                                                 uint32_t ch_idx,
                                                 int64_t sample_in_q31);

/* Process interleaved multi-channel PCM frame buffer in-place or src -> dst.
 * Buffer layout: num_frames * dsp->num_channels int32_t Q31 samples.
 */
apple_aud_status_t apple_speaker_dsp_process_interleaved(apple_speaker_dsp_t *dsp,
                                                         const int32_t *in_pcm,
                                                         int32_t *out_pcm,
                                                         uint32_t num_frames);

/* Route stereo L/R Q31 PCM into all SoC speaker channels (6ch Mac16,5 or 4ch J413)
 * through the mandatory per-channel protection DSP chain.
 * in_stereo: num_frames * 2 int32_t samples
 * out_speakers: num_frames * dsp->num_channels int32_t samples
 */
apple_aud_status_t apple_speaker_dsp_process_stereo_to_speakers(apple_speaker_dsp_t *dsp,
                                                                const int32_t *in_stereo,
                                                                int32_t *out_speakers,
                                                                uint32_t num_frames);

/* Feed hardware amp telemetry / fault status from SN012776 into the DSP safety trip
 * supervisor. Immediately trips SPEAKER_TRIP_AMP_FAULT or SPEAKER_TRIP_OVER_TEMP
 * and commands emergency hardware mute if any amp reports a critical fault.
 */
apple_aud_status_t apple_speaker_dsp_report_amp_status(apple_speaker_dsp_t *dsp,
                                                       uint32_t amp_idx,
                                                       int32_t amp_die_temp_mc,
                                                       uint8_t amp_fault_flags);

/* Query active safety trip bitmask (0 = healthy) */
uint32_t apple_speaker_dsp_get_trip_flags(const apple_speaker_dsp_t *dsp);

/* ==========================================================================
 * Pure-Integer (0 FPU) WinPE Diagnostic Tone & Microphone Capture Helpers
 * ========================================================================== */
#define APPLE_DSP_DIAG_TONE_MIN_MS      50U
#define APPLE_DSP_DIAG_TONE_MAX_MS      500U
#define APPLE_DSP_DIAG_TONE_MIN_HZ      220U
#define APPLE_DSP_DIAG_TONE_MAX_HZ      1000U
#define APPLE_DSP_DIAG_TONE_AMP_Q31     135497074 /* -24.0 dBFS in Q31 */
#define APPLE_DSP_DIAG_MIC_PREVIEW_LEN  16U

typedef struct {
    int32_t  peak_pcm16;
    int32_t  rms_pcm16;
    int32_t  dc_offset_pcm16;
    uint32_t nonzero_samples;
    int16_t  samples_preview[APPLE_DSP_DIAG_MIC_PREVIEW_LEN];
} apple_audio_mic_stats_t;

/* Real Q31 speaker protection block processor (stereo Q31 -> SoC speakers Q31) */
apple_aud_status_t apple_dsp_process_block(apple_speaker_dsp_t *dsp,
                                           const int32_t *in_stereo_q31,
                                           int32_t *out_speakers_q31,
                                           uint32_t num_frames);

/* Pure-integer Q31 sine wave lookup with linear interpolation (0 FPU).
 * phase_u32 spans [0, 2^32) -> [0, 2*pi). Output spans [-APPLE_DSP_Q31_MAX, +APPLE_DSP_Q31_MAX].
 */
int32_t apple_dsp_sin_q31(uint32_t phase_u32);

/* Pure-integer -24 dBFS soft-ramped stereo sine wave generator (0 FPU).
 * Clamps freq_hz to [220..1000] Hz, applies 10 ms linear fade-in & fade-out,
 * writes chunk_frames * 2 Q31 samples, and advances *phase_io.
 */
apple_aud_status_t apple_dsp_generate_diag_tone_stereo_q31(
    int32_t *out_stereo_q31,
    uint32_t chunk_frames,
    uint32_t frame_offset,
    uint32_t total_frames,
    uint32_t sample_rate_hz,
    uint32_t freq_hz,
    uint32_t *phase_io);

/* Accumulate peak |Q31| amplitudes separately across woofer and tweeter channels */
void apple_dsp_measure_speaker_peaks(const apple_speaker_dsp_t *dsp,
                                     const int32_t *spk_pcm_q31,
                                     uint32_t num_frames,
                                     int32_t *peak_woofer_io,
                                     int32_t *peak_tweeter_io);

/* Pure-integer 64-bit floor square root (0 FPU, 0 libc) */
uint32_t apple_dsp_isqrt64(uint64_t x);

/* Convert stereo 32-bit Q31 capture frames (e.g. CS42L84 TRRS) to mono PCM16 (0 FPU) */
apple_aud_status_t apple_audio_s32_stereo_to_mono_pcm16(
    const int32_t *in_stereo_q31,
    int16_t *out_mono_pcm16,
    uint32_t num_frames);

/* Compute peak, RMS, DC offset, nonzero count, and 16-sample preview over PCM16 buffer (0 FPU) */
apple_aud_status_t apple_audio_compute_pcm16_stats(
    const int16_t *samples,
    uint32_t sample_count,
    apple_audio_mic_stats_t *stats_out);

/* ==========================================================================
 * Pure-Integer ACX Topology Volume/Mute State Machine, WaveRT/ADMAC Ring
 * Layout Calculator & Render DSP Packet Pump (0 FPU, Freestanding C11)
 * ========================================================================== */
#define APPLE_AUDIO_ALL_CHANNELS           0xFFFFFFFFU
#define APPLE_AUDIO_MAX_VOL_CHANNELS       2U
#define APPLE_AUDIO_RENDER_VOL_MIN_DB_Q16  (-96 * 65536) /* -96.0 dB (exact 0 gain) */
#define APPLE_AUDIO_RENDER_VOL_MAX_DB_Q16  0             /*   0.0 dB (unity Q30) */
#define APPLE_AUDIO_RENDER_VOL_DEFAULT_Q16 (-12 * 65536) /* -12.0 dB safe audible default */
#define APPLE_AUDIO_HP_VOL_DEFAULT_Q16     (-18 * 65536) /* -18.0 dB safe headphone default */
#define APPLE_AUDIO_CAP_VOL_MIN_DB_Q16     (-48 * 65536) /* -48.0 dB */
#define APPLE_AUDIO_CAP_VOL_MAX_DB_Q16     (18 * 65536)  /* +18.0 dB */
#define APPLE_AUDIO_VOL_STEP_Q16           32768U        /*   0.5 dB */

typedef struct {
    int32_t  min_db_q16;
    int32_t  max_db_q16;
    uint32_t step_db_q16;
    uint32_t num_channels;
    int32_t  level_db_q16[APPLE_AUDIO_MAX_VOL_CHANNELS];
    bool     muted[APPLE_AUDIO_MAX_VOL_CHANNELS];
} apple_audio_vol_mute_state_t;

/* Initialize topology volume/mute state machine with safe bounds & unmuted default */
apple_aud_status_t apple_audio_vol_mute_init(apple_audio_vol_mute_state_t *st,
                                             int32_t min_db_q16,
                                             int32_t max_db_q16,
                                             uint32_t step_db_q16,
                                             uint32_t num_channels,
                                             int32_t default_db_q16,
                                             bool default_muted);

/* Assign / retrieve volume level (1/65536 dB Q16.16) for channel 0..N-1 or ALL_CHANNELS */
apple_aud_status_t apple_audio_vol_set(apple_audio_vol_mute_state_t *st,
                                       uint32_t channel,
                                       int32_t db_q16);
apple_aud_status_t apple_audio_vol_get(const apple_audio_vol_mute_state_t *st,
                                       uint32_t channel,
                                       int32_t *db_q16_out);

/* Assign / retrieve mute state for channel 0..N-1 or ALL_CHANNELS */
apple_aud_status_t apple_audio_mute_set(apple_audio_vol_mute_state_t *st,
                                        uint32_t channel,
                                        bool muted);
apple_aud_status_t apple_audio_mute_get(const apple_audio_vol_mute_state_t *st,
                                        uint32_t channel,
                                        bool *muted_out);

/* Query mute/gain helpers (pure integer Q30 / Q24, 0 FPU) */
bool    apple_audio_vol_is_all_muted(const apple_audio_vol_mute_state_t *st);
int32_t apple_audio_vol_channel_gain_q30(const apple_audio_vol_mute_state_t *st,
                                         uint32_t channel);
int32_t apple_audio_vol_effective_gain_q30(const apple_audio_vol_mute_state_t *st);
int32_t apple_audio_vol_channel_gain_q24(const apple_audio_vol_mute_state_t *st,
                                         uint32_t channel);
int32_t apple_audio_vol_effective_gain_q24(const apple_audio_vol_mute_state_t *st);
int32_t apple_audio_vol_channel_rel_gain_q30(const apple_audio_vol_mute_state_t *st,
                                             uint32_t channel);

/* Exact ADMAC cyclic ring geometry matching host WaveRT packet boundaries */
typedef struct {
    uint32_t dma_period_bytes;     /* ADMAC descriptor period size (64B aligned) */
    uint32_t dma_buffer_bytes;     /* Logical cyclic DMA ring bytes (64B aligned & % period == 0) */
    uint32_t dma_alloc_bytes;      /* Backing physical allocation size (16 KiB-aligned >= dma_buffer_bytes) */
    uint32_t dma_period_count;     /* dma_buffer_bytes / dma_period_bytes (>= 4) */
    uint32_t packet_dma_bytes;     /* Exact DMA bytes per host RT packet (frames * dma_ch * 4) */
    bool     exact_period_match;   /* true iff dma_period_bytes == packet_dma_bytes (1:1 lock) */
} apple_audio_dma_layout_t;

apple_aud_status_t apple_audio_compute_dma_ring_layout(
    uint32_t frames_per_packet,
    uint32_t dma_channels,
    uint32_t alt_dma_channels,
    uint32_t host_packet_count,
    uint32_t max_ring_bytes,
    apple_audio_dma_layout_t *out_layout);

/* Pure-integer host PCM sample unpacker (16/24/32-bit PCM & 32-bit IEEE float -> Q31) */
int32_t apple_audio_read_host_sample_q31(const uint8_t *base,
                                         uint32_t sample_index,
                                         uint32_t bits_per_sample,
                                         bool is_float32);

/* Pure-integer WaveRT render packet pump:
 * Unpacks host PCM (with optional EOS valid_frames truncation -> tail zeroing),
 * applies per-channel stereo balance/mute, runs MANDATORY Q31 Speaker Protection DSP,
 * and writes interleaved SoC speaker Q31 frames (4ch J413 / 6ch J415 & Mac16,5).
 */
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
    uint32_t *out_bytes_written);

/* Pure-integer host PCM sample packer (Q31 -> 16/24/32-bit PCM or 32-bit IEEE float, 0 FPU) */
void apple_audio_write_host_sample_q31(uint8_t *base,
                                       uint32_t sample_index,
                                       int32_t sample_q31,
                                       uint32_t bits_per_sample,
                                       bool is_float32);

/* Pure-integer WaveRT capture packet materializer (DISPATCH_LEVEL DPC safe, 0 FPU):
 * Reads one completed capture packet from the cyclic non-cached ADMAC DMA ring
 * (`use_aop_3ch_f32 == true`: 3-ch IEEE-754 FLOAT_LE -> integer beamformer +24 dB preamp +
 * soft-knee limiter; `false`: 2-ch S32 TRRS headset mic), applies CaptureVolMute Q24 gain,
 * packs into the shared host RT ring (`dst_host_packet`), and optionally reports peak |PCM16|.
 */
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
    int32_t *peak_pcm16_out);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_SPEAKER_DSP_H_ */
