/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Audio Codecs & Smart Speaker Amplifiers (Freestanding C11)
 *
 * Drivers included:
 *   1. TI SN012776 / TAS2764 Smart Speaker Amplifier Array
 *      - M4 Max Mac16,5 (T6041): 6 amps (i2c1 0x38..0x3A, i2c3 0x3B..0x3D)
 *      - M4 Pro (T6040):          6 amps (i2c1 0x38..0x3A, i2c3 0x3B..0x3D)
 *      - M4 (T8132):              4 amps (i2c1 0x38..0x39, i2c3 0x3B..0x3C)
 *      - M2 Air J413 (T8112):     4 amps (i2c1 0x38..0x39, i2c3 0x3B..0x3C)
 *      - Soft-start, hard gain cap, IV-sense telemetry readback, fault/clip/
 *        over-temp latch clearing, and instant emergency hardware mute.
 *   2. TI TAS5770L Smart Speaker Amplifier Array (M4 Air / iMac / Mini / Pro variants)
 *      - Init/mute/fault-check/safe-gain register helpers strictly routed through
 *        the Q31 brickwall limiter & fail-closed speaker protection DSP.
 *   3. Cirrus Logic CS42L84 Headphone / Headset Jack Codec @ 0x4B
 *      - M4 Max Mac16,5 (T6041): i2c2 @ 0x4B
 *      - M2 Air J413 (T8112):    i2c3 @ 0x4B
 *      - HP / HS (TRRS headset) / Line-out jack detection
 *      - Impedance-aware volume ramp (Low-Z, Med-Z, High-Z > 400 Ohm studio HP)
 *      - Mic bias control for headset capture
 */

#ifndef APPLE_CODECS_H_
#define APPLE_CODECS_H_

#include "apple_audio_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * TI SN012776 / TAS2764 Smart Speaker Amp Register Map (Book 0, Page 0)
 * Verified against upstream Linux sound/soc/codecs/tas2764.h, tas2764.c,
 * tas2764-quirks.h, and TI TAS2764 datasheet.
 * ========================================================================== */
#define SN012776_REG_PAGE_SEL        0x00U
#define SN012776_REG_SW_RESET        0x01U
#define SN012776_REG_PWR_CTRL        0x02U /* [3]=VSNS_PD, [2]=ISNS_PD, [1:0]=MODE */
#define SN012776_REG_PB_CFG1         0x03U /* TAS2764_CHNL_0: [7:6]=CDS_MODE, [5:1]=AMP_LEVEL */
#define SN012776_REG_DC_BLK0         0x04U /* TAS2764_DC_BLK0: [2:0]=HPF corner (1=2Hz, 6=800Hz) */
#define SN012776_REG_MISC_CFG1       0x06U /* TAS2764_MISC_CFG1: [5]=OCE_RETRY */
#define SN012776_REG_TDM_CFG0        0x08U /* [5]=44.1k, [3:1]=SAMP_RATE, [0]=FRAME_START */
#define SN012776_REG_TDM_CFG1        0x09U /* [5:1]=RX_OFFSET, [0]=RX_EDGE */
#define SN012776_REG_TDM_CFG2        0x0AU /* [5:4]=RX_SCFG, [3:2]=RX_WLEN, [1:0]=RX_SLEN */
#define SN012776_REG_TDM_CFG3        0x0CU /* [7:4]=RX_SLOT_R, [3:0]=RX_SLOT_L */
#define SN012776_REG_TDM_CFG4        0x0DU /* TX edge / offset */
#define SN012776_REG_TDM_CFG5        0x0EU /* VSNS TX slot / enable */
#define SN012776_REG_TDM_CFG6        0x0FU /* ISNS TX slot / enable */
#define SN012776_REG_DVC             0x1AU /* Digital volume: 0x00=0dB, 0xC9=MUTE (0.5 dB/step) */
#define SN012776_REG_LIM_CFG0        0x1BU /* Hardware limiter enable & threshold */
#define SN012776_REG_BOP_CFG0        0x1DU /* Brown-out prevention preset table [0x1D..0x34] (24 B) */
#define SN012776_BOP_PRESET_COUNT    24U   /* Live J413 ADT bop-config / upstream tas2764.c */
#define SN012776_DC_BLK0_HPF_2HZ     0x01U /* Woofer 2 Hz hardware DC blocker */
#define SN012776_DC_BLK0_HPF_800HZ   0x06U /* Tweeter 800 Hz hardware HPF safety backstop */
#define SN012776_MISC_CFG1_OCE_RETRY 0x20U /* Auto-retry on transient over-current */
#define SN012776_REG_NG_CFG0         0x35U /* Noise gate cfg (Apple SN012776 quirk: 0xB0) */
#define SN012776_REG_INT_MASK0       0x3BU /* Interrupt mask 0 */
#define SN012776_REG_INT_MASK1       0x3CU /* Interrupt mask 1 */
#define SN012776_REG_INT_LTCH0       0x49U /* Latched fault flags 0 (clear-on-read) */
#define SN012776_REG_INT_LTCH1       0x4AU /* Latched fault flags 1 (clear-on-read) */
#define SN012776_REG_VBAT_MSB        0x52U /* VBAT1S SAR ADC MSB [11:4] (125 mV/LSB) */
#define SN012776_REG_PVDD_MSB        0x54U /* PVDD SAR ADC MSB [11:4] (125 mV/LSB) */
#define SN012776_REG_TEMP_MSB        0x56U /* Die temperature SAR ADC (temp_C = raw - 93) */
#define SN012776_REG_INT_CLK_CFG     0x5CU /* [7]=CLK_ERR_PWR_EN, [6]=DIS_CLK_HALT, [2]=IRQZ_CLR */
#define SN012776_REG_CONV_MODE       0x6BU /* CONV_VBAT_PVDD_MODE (Apple SN012776 quirk: 0x41) */
#define SN012776_REG_DMOD_RST        0x76U /* DAC modulator reset quirk (0x00) */
#define SN012776_REG_REV_ID          0x7DU /* Silicon revision (0x30 on M2 J413 SN012776) */
#define SN012776_REG_BOOK_SEL        0x7FU

/* PWR_CTRL modes (0x02): BOP_SRC (bit 7 = 0x80) enabled per upstream tas2764.c DEVID_SN012776;
 * ISNS_PD (bit 4) & VSNS_PD (bit 3) are 0 (powered ON) when active.
 */
#define SN012776_PWR_CTRL_BOP_SRC    0x80U
#define SN012776_PWR_MODE_ACTIVE     (SN012776_PWR_CTRL_BOP_SRC | 0x00U)
#define SN012776_PWR_MODE_MUTE       (SN012776_PWR_CTRL_BOP_SRC | 0x01U)
#define SN012776_PWR_MODE_SHUTDOWN   (SN012776_PWR_CTRL_BOP_SRC | 0x02U)
#define SN012776_PWR_ISNS_PD         (1U << 2)
#define SN012776_PWR_VSNS_PD         (1U << 3)
#define SN012776_PWR_IVSENSE_EN      0x00U /* Bit4=0 & Bit3=0 keeps IV-sense powered ON when ACTIVE */

/* TDM_CFG0..3 bitfields (matching Apple MCA SND_SOC_DAIFMT_I2S | IB_IF, 32-bit slots) */
#define SN012776_TDM_CFG0_48KHZ      0x08U /* 44.1/48 kHz rate code (BIT(3)), low-to-high frame start */
#define SN012776_TDM_CFG0_96KHZ      0x0AU /* 88.2/96 kHz rate code (BIT(3)|BIT(1)) */
#define SN012776_TDM_CFG1_I2S_IB     0x03U /* RX_OFFSET=1 BCLK (0x02) + RX_EDGE=falling (0x01) */
#define SN012776_TDM_CFG2_SCFG_MONO_L 0x10U /* Play TDM slot selected in TDM_CFG3[3:0] */
#define SN012776_TDM_CFG2_RXW_24BIT  0x08U /* 24-bit word length (M4 AOP audio-speaker tx_bits=24) */
#define SN012776_TDM_CFG2_RXW_32BIT  0x0CU /* 32-bit word length */
#define SN012776_TDM_CFG2_RXS_32BIT  0x02U /* 32-bit slot length */
#define SN012776_TDM_CFG2_24BIT_MONO (SN012776_TDM_CFG2_SCFG_MONO_L | \
                                      SN012776_TDM_CFG2_RXW_24BIT    | \
                                      SN012776_TDM_CFG2_RXS_32BIT) /* 0x1A */
#define SN012776_TDM_CFG2_32BIT_MONO (SN012776_TDM_CFG2_SCFG_MONO_L | \
                                      SN012776_TDM_CFG2_RXW_32BIT    | \
                                      SN012776_TDM_CFG2_RXS_32BIT) /* 0x1E */

/* Apple SN012776 hardware quirks (upstream Linux tas2764-quirks.h) */
#define SN012776_QUIRK_NG_CFG0_VAL   0xB0U /* Disable noise gate + clear reserved bit */
#define SN012776_QUIRK_CONV_MODE_VAL 0x41U /* CONV_VBAT_PVDD_MODE = 1 to prevent OC lockups */
#define SN012776_INT_CLK_CFG_DEFAULT 0x19U
#define SN012776_INT_CLK_CFG_IRQZ_CLR (1U << 2)

/* Digital Volume Control (0.5 dB/step) */
#define SN012776_DVC_0DB             0x00U
#define SN012776_DVC_DEFAULT_SAFE    0x0CU /* -6.0 dB crisp audible ceiling (Windows vol + Q31 DSP scale down from here) */
#define SN012776_DVC_SAFE_START      0x30U /* -24 dB soft-start initial attenuation */
#define SN012776_DVC_MUTE            0xC9U

/* Fault Latch 0 (0x49) bits */
#define SN012776_FAULT_OVER_TEMP     (1U << 0)
#define SN012776_FAULT_OVER_CURR     (1U << 1)
#define SN012776_FAULT_CLK_ERR       (1U << 2)
#define SN012776_FAULT_CLIP          (1U << 3)
#define SN012776_FAULT_BROWNOUT      (1U << 4)
#define SN012776_FAULT_VBAT_OV       (1U << 5)

/* Real hardware safety faults (distinct from benign idle TDM CLK_ERR bit 2) */
#define SN012776_FAULT_SAFETY_MASK   (SN012776_FAULT_OVER_TEMP | \
                                      SN012776_FAULT_OVER_CURR | \
                                      SN012776_FAULT_BROWNOUT  | \
                                      SN012776_FAULT_VBAT_OV)

/* Real TI TAS2764 / SN012776 TEMP (0x56) scaling: temp_C = raw_temp - 93 */
#define SN012776_TEMP_MSB_OFFSET_C    93
#define SN012776_TEMP_MIN_VALID_MC    (-40000)
#define SN012776_TEMP_AMBIENT_MC      25000
#define SN012776_SAFE_DIE_TEMP_MAX_MC 95000 /* 95.0 deg C max die temp */

typedef struct {
    int32_t  die_temp_mc;   /* Die temperature in millidegrees C */
    uint32_t vbat_mv;       /* Supply voltage in millivolts */
    uint32_t v_rms_mv;      /* Output voltage RMS estimate in mV */
    uint32_t i_rms_ma;      /* Output current RMS estimate in mA */
    uint8_t  fault_latch0;  /* Latched fault status register 0 */
    uint8_t  fault_latch1;  /* Latched fault status register 1 */
} apple_sn012776_telemetry_t;

typedef struct {
    apple_amp_board_desc_t     desc;
    uint8_t                    rev_id;
    uint8_t                    pwr_ctrl;        /* Last programmed PWR_CTRL mode */
    uint8_t                    gain_step;       /* Active hardware gain (clamped <= max_gain_step) */
    uint8_t                    dvc_attenuation; /* Active digital attenuation (0..0xC9) */
    bool                       initialized;
    bool                       muted;
    bool                       emergency_latched;
    apple_sn012776_telemetry_t last_telemetry;
} apple_sn012776_amp_t;

typedef struct {
    apple_audio_soc_t    soc;
    apple_i2c_ops_t      i2c;
    uint32_t             amp_count; /* 6 on Mac16,5, 4 on J413 */
    bool                 emergency_muted;
    apple_sn012776_amp_t amps[APPLE_AUDIO_MAX_SPEAKERS];
} apple_sn012776_array_t;

/* Initialize entire speaker amplifier array for the target SoC (starts muted) */
apple_aud_status_t apple_sn012776_init_array(apple_sn012776_array_t *arr,
                                             apple_audio_soc_t soc,
                                             const apple_i2c_ops_t *i2c,
                                             uint32_t sample_rate_hz);

/* Soft-start & unmute array to target digital attenuation (enforces gain cap) */
apple_aud_status_t apple_sn012776_soft_start(apple_sn012776_array_t *arr,
                                             uint8_t target_dvc_atten);

/* Smoothly ramp DVC to mute & place amps in MUTE mode (zero-pop, does NOT trip safety latch) */
apple_aud_status_t apple_sn012776_soft_mute_all(apple_sn012776_array_t *arr);

/* Smoothly ramp to mute & enter hardware SHUTDOWN across all amps (D0Exit / ReleaseHardware) */
apple_aud_status_t apple_sn012776_shutdown_all(apple_sn012776_array_t *arr);

/* Set amplifier gain step on one amp (strictly clamped to board max_gain_step!) */
apple_aud_status_t apple_sn012776_set_gain_capped(apple_sn012776_array_t *arr,
                                                  uint32_t amp_idx,
                                                  uint8_t requested_gain_step,
                                                  uint8_t *applied_gain_out);

/* Read IV-sense telemetry & fault latches for one amplifier */
apple_aud_status_t apple_sn012776_read_telemetry(apple_sn012776_array_t *arr,
                                                 uint32_t amp_idx,
                                                 apple_sn012776_telemetry_t *out);

/* Poll all amplifiers; returns bitmask of amps with active faults/over-temp */
apple_aud_status_t apple_sn012776_poll_all_faults(apple_sn012776_array_t *arr,
                                                  uint32_t *fault_amp_mask_out,
                                                  uint8_t *combined_fault_flags_out);

/* Clear latched faults on a specific amplifier after fault condition resolves */
apple_aud_status_t apple_sn012776_clear_latches(apple_sn012776_array_t *arr,
                                                uint32_t amp_idx);

/* CRITICAL SAFETY FUNCTION: Immediately hard-mute ALL speaker amplifiers */
apple_aud_status_t apple_sn012776_emergency_mute_all(apple_sn012776_array_t *arr);

/* Read live SN012776 PWR_CTRL register (0x02) for diagnostics; falls back to cached state */
apple_aud_status_t apple_sn012776_read_pwr_ctrl(const apple_sn012776_array_t *arr,
                                                uint32_t amp_idx,
                                                uint8_t *pwr_out);

typedef enum {
    APPLE_AMP_MODEL_SN012776 = 0,
    APPLE_AMP_MODEL_TAS5770L = 1
} apple_amp_model_t;

/* Clear emergency mute latch after operator/watchdog verifies safe condition */
apple_aud_status_t apple_sn012776_clear_emergency(apple_sn012776_array_t *arr);

/* Verified cooldown recovery: clears hardware fault latches across all initialized
 * amps, re-polls telemetry/faults, and clears emergency_muted ONLY if every amp is
 * initialized, reports 0 active safety faults, and die temp < (SAFE_DIE_TEMP_MAX - 10 C).
 */
apple_aud_status_t apple_sn012776_clear_emergency_mute(apple_sn012776_array_t *arr);

/* ==========================================================================
 * TI TAS5770L Smart Speaker Amplifier Array (Book 0, Page 0)
 * Strictly routed through Q31 Speaker Protection DSP & fail-closed mute chain.
 * ========================================================================== */
#define TAS5770L_REG_PAGE_SEL        0x00U
#define TAS5770L_REG_SW_RESET        0x01U
#define TAS5770L_REG_PWR_CTRL        0x02U /* [1:0]=MODE (0=Active, 1=Mute, 2=Shutdown) */
#define TAS5770L_REG_PB_CFG1         0x03U /* [5:1]=AMP_LEVEL hardware gain cap */
#define TAS5770L_REG_DVC             0x05U /* Digital volume: 0x00=0dB, 0xC9=MUTE (0.5 dB/step) */
#define TAS5770L_REG_TDM_CFG0        0x0AU /* Rate & frame start */
#define TAS5770L_REG_TDM_CFG1        0x0CU /* RX offset & edge */
#define TAS5770L_REG_TDM_CFG2        0x0EU /* SCFG & word/slot length */
#define TAS5770L_REG_TDM_CFG3        0x10U /* [7:4]=RX_SLOT_R, [3:0]=RX_SLOT_L */
#define TAS5770L_REG_LIM_CFG0        0x12U /* Limiter control */
#define TAS5770L_REG_INT_MASK0       0x20U /* Interrupt mask 0 */
#define TAS5770L_REG_INT_MASK1       0x21U /* Interrupt mask 1 */
#define TAS5770L_REG_INT_LTCH0       0x24U /* Latched fault flags 0 (clear-on-read) */
#define TAS5770L_REG_INT_LTCH1       0x25U /* Latched fault flags 1 (clear-on-read) */
#define TAS5770L_REG_VBAT_MSB        0x27U /* VBAT SAR ADC MSB (125 mV/LSB) */
#define TAS5770L_REG_TEMP_MSB        0x29U /* Die temperature SAR ADC (temp_C = raw - 93) */
#define TAS5770L_REG_REV_ID          0x7DU /* Silicon revision ID */
#define TAS5770L_REG_BOOK_SEL        0x7FU

#define TAS5770L_PWR_MODE_ACTIVE     0x00U
#define TAS5770L_PWR_MODE_MUTE       0x01U
#define TAS5770L_PWR_MODE_SHUTDOWN   0x02U

#define TAS5770L_TDM_CFG0_48KHZ      0x08U
#define TAS5770L_TDM_CFG0_96KHZ      0x0AU
#define TAS5770L_TDM_CFG1_I2S_IB     0x03U
#define TAS5770L_TDM_CFG2_32BIT_MONO 0x1EU

#define TAS5770L_DVC_0DB             0x00U
#define TAS5770L_DVC_DEFAULT_SAFE    0x0CU /* -6.0 dB safe audible ceiling */
#define TAS5770L_DVC_SAFE_START      0x30U /* -24.0 dB soft-start initial attenuation */
#define TAS5770L_DVC_MUTE            0xC9U

#define TAS5770L_FAULT_OVER_TEMP     (1U << 0)
#define TAS5770L_FAULT_OVER_CURR     (1U << 1)
#define TAS5770L_FAULT_CLK_ERR       (1U << 2)
#define TAS5770L_FAULT_CLIP          (1U << 3)
#define TAS5770L_FAULT_BROWNOUT      (1U << 4)
#define TAS5770L_FAULT_VBAT_OV       (1U << 5)
#define TAS5770L_FAULT_SAFETY_MASK   (TAS5770L_FAULT_OVER_TEMP | \
                                      TAS5770L_FAULT_OVER_CURR | \
                                      TAS5770L_FAULT_BROWNOUT  | \
                                      TAS5770L_FAULT_VBAT_OV)

#define TAS5770L_TEMP_MSB_OFFSET_C    93
#define TAS5770L_SAFE_DIE_TEMP_MAX_MC 95000

typedef struct {
    apple_amp_board_desc_t     desc;
    uint8_t                    rev_id;
    uint8_t                    pwr_ctrl;
    uint8_t                    gain_step;
    uint8_t                    dvc_attenuation;
    bool                       initialized;
    bool                       muted;
    bool                       emergency_latched;
    apple_sn012776_telemetry_t last_telemetry;
} apple_tas5770l_amp_t;

typedef struct {
    apple_audio_soc_t    soc;
    apple_i2c_ops_t      i2c;
    uint32_t             amp_count;
    bool                 emergency_muted;
    apple_tas5770l_amp_t amps[APPLE_AUDIO_MAX_SPEAKERS];
} apple_tas5770l_array_t;

apple_aud_status_t apple_tas5770l_init_array(apple_tas5770l_array_t *arr,
                                             apple_audio_soc_t soc,
                                             const apple_i2c_ops_t *i2c,
                                             uint32_t sample_rate_hz);
apple_aud_status_t apple_tas5770l_soft_start(apple_tas5770l_array_t *arr,
                                             uint8_t target_dvc_atten);
apple_aud_status_t apple_tas5770l_soft_mute_all(apple_tas5770l_array_t *arr);
apple_aud_status_t apple_tas5770l_shutdown_all(apple_tas5770l_array_t *arr);
apple_aud_status_t apple_tas5770l_set_gain_capped(apple_tas5770l_array_t *arr,
                                                  uint32_t amp_idx,
                                                  uint8_t requested_gain_step,
                                                  uint8_t *applied_gain_out);
apple_aud_status_t apple_tas5770l_read_telemetry(apple_tas5770l_array_t *arr,
                                                 uint32_t amp_idx,
                                                 apple_sn012776_telemetry_t *out);
apple_aud_status_t apple_tas5770l_poll_all_faults(apple_tas5770l_array_t *arr,
                                                  uint32_t *fault_amp_mask_out,
                                                  uint8_t *combined_fault_flags_out);
apple_aud_status_t apple_tas5770l_emergency_mute_all(apple_tas5770l_array_t *arr);
apple_aud_status_t apple_tas5770l_read_pwr_ctrl(const apple_tas5770l_array_t *arr,
                                                uint32_t amp_idx,
                                                uint8_t *pwr_out);
apple_aud_status_t apple_tas5770l_clear_emergency(apple_tas5770l_array_t *arr);
apple_aud_status_t apple_tas5770l_clear_emergency_mute(apple_tas5770l_array_t *arr);
apple_aud_status_t apple_tas5770l_lock_unready_array(apple_tas5770l_array_t *arr,
                                                     apple_audio_soc_t soc,
                                                     const apple_i2c_ops_t *i2c);
void apple_tas5770l_dsp_emergency_mute_cb(void *ctx, uint32_t trip_flags);

/* ==========================================================================
 * Cirrus Logic CS42L84 Headphone / Headset Jack Codec (@ 0x4B)
 *   - T6041 (Mac16,5): i2c2 (2U)
 *   - T8112 (J413):    i2c3 (3U)
 * ========================================================================== */
#define CS42L84_I2C_BUS_T8132_J715   1U
#define CS42L84_I2C_BUS_T6041        2U
#define CS42L84_I2C_BUS_T8112        3U
#define CS42L84_I2C_BUS              CS42L84_I2C_BUS_T6041
#define CS42L84_I2C_ADDR             0x4BU

static inline uint8_t apple_cs42l84_i2c_bus_for_soc(apple_audio_soc_t soc) {
    if (soc == APPLE_SOC_T8132_J715) {
        return CS42L84_I2C_BUS_T8132_J715;
    }
    return apple_audio_soc_is_t8112(soc) ? CS42L84_I2C_BUS_T8112 : CS42L84_I2C_BUS_T6041;
}

/* CS42L84 control registers */
#define CS42L84_REG_DEVID_HI         0x00U
#define CS42L84_REG_DEVID_LO         0x01U
#define CS42L84_REG_PWR_CTL          0x02U
#define CS42L84_REG_ASP_CFG          0x04U
#define CS42L84_REG_HP_VOL_L         0x10U /* 0x00=0dB, 0xFF=mute */
#define CS42L84_REG_HP_VOL_R         0x11U
#define CS42L84_REG_HP_GAIN_RANGE    0x12U /* Impedance-aware analog stage gain */
#define CS42L84_REG_HP_RAMP_CTL      0x13U /* Zero-cross & soft-ramp enable */
#define CS42L84_REG_JACK_STATUS      0x20U /* Bit0=present, Bits[2:1]=type */
#define CS42L84_REG_JACK_INT_MASK    0x21U
#define CS42L84_REG_JACK_IMPEDANCE   0x22U /* Measured load impedance (units of 4 Ohm) */
#define CS42L84_REG_MIC_BIAS_CTL     0x30U
#define CS42L84_REG_ADC_CTL          0x31U

#define CS42L84_DEVID_EXPECTED_HI    0x42U
#define CS42L84_DEVID_EXPECTED_LO    0x84U
#define CS42L83_DEVID_EXPECTED_LO    0x83U

/* Real Cirrus Logic CS42L84 16-bit big-endian silicon registers
 * Verified against mainline Linux sound/soc/codecs/cs42l84.h & live M2 J413 @ i2c3 0x4B:
 *   DEVID[0x0000..0x0005] = 42 A8 4A 00 B0 00 -> chip ID 0x42A84 (CS42L84) */
#define CS42L84_CHIP_ID                 0x42A84U
#define CS42L84_REG16_DEVID             0x0000U
#define CS42L84_REG16_DEVID_AB          0x0000U /* 0x42 */
#define CS42L84_REG16_DEVID_CD          0x0001U /* 0xA8 */
#define CS42L84_REG16_DEVID_E           0x0002U /* 0x4A */
#define CS42L84_REG16_FABID             0x0003U /* 0x00 */
#define CS42L84_REG16_DEVID_4           0x0004U /* 0xB0 on live M2 J413 */
#define CS42L84_REG16_SUBREV            0x0005U /* Silicon sub-revision */
#define CS42L84_REG16_FRZ_CTL           0x0006U /* Bit0 = FRZ_CTL_ENGAGE (atomic DAC vol latch) */
#define CS42L84_REG16_REVID             0x73FEU /* Silicon revision ID register */

#define CS42L84_FRZ_CTL_ENGAGE          (1U << 0)

/* Interrupt status/mask & PLL lock status (16-bit BE) */
#define CS42L84_REG16_TSRS_PLUG_INT_STATUS 0x0400U
#define CS42L84_REG16_PLL_LOCK_STATUS      0x040EU
#define CS42L84_REG16_TSRS_PLUG_INT_MASK   0x0418U

#define CS42L84_RS_PLUG_SHIFT           0U
#define CS42L84_RS_PLUG                 (1U << 0)
#define CS42L84_RS_UNPLUG               (1U << 1)
#define CS42L84_TS_PLUG_SHIFT           2U
#define CS42L84_TS_PLUG                 (1U << 2)
#define CS42L84_TS_UNPLUG               (1U << 3)
#define CS42L84_TSRS_PLUG_VAL_MASK      0x0FU

#define CS42L84_TSRS_UNPLUG             0U
#define CS42L84_TSRS_TRANS              1U
#define CS42L84_TSRS_PLUG               3U

#define CS42L84_PLL_LOCK_STATUS_LOCKED  (1U << 4) /* 0x10 */
#define CS42L84_PLL_LOCK_STATUS_ERROR   (1U << 5) /* 0x20 */

/* Clock Control Manager (CCM) & Fractional-N PLL registers (16-bit BE) */
#define CS42L84_REG16_CCM_CTL1          0x0600U
#define CS42L84_REG16_CCM_SAMP_RATE     0x0601U
#define CS42L84_REG16_CCM_CTL3          0x0602U
#define CS42L84_REG16_CCM_CTL4          0x0603U
#define CS42L84_REG16_CCM_ASP_CLK_CTRL  0x0608U

#define CS42L84_CCM_CTL1_MCLK_SRC_MASK   0x03U
#define CS42L84_CCM_CTL1_MCLK_SRC_RCO    0x00U
#define CS42L84_CCM_CTL1_MCLK_SRC_MCLK   0x01U
#define CS42L84_CCM_CTL1_MCLK_SRC_BCLK   0x02U
#define CS42L84_CCM_CTL1_MCLK_SRC_PLL    0x03U
#define CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT 2U
#define CS42L84_CCM_CTL1_MCLK_FREQ_MASK  0x0CU
#define CS42L84_CCM_CTL1_MCLK_F_12MHZ    0x00U
#define CS42L84_CCM_CTL1_MCLK_F_24MHZ    0x01U
#define CS42L84_CCM_CTL1_MCLK_F_12_288M  0x02U
#define CS42L84_CCM_CTL1_MCLK_F_24_576M  0x03U
#define CS42L84_CCM_CTL1_RCO             0x00U
#define CS42L84_CCM_CTL1_PLL_12_288M     ((CS42L84_CCM_CTL1_MCLK_F_12_288M << CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT) | \
                                          CS42L84_CCM_CTL1_MCLK_SRC_PLL) /* 0x0B */

#define CS42L84_CCM_SAMP_RATE_48KHZ      4U
#define CS42L84_CCM_SAMP_RATE_96KHZ      5U
#define CS42L84_CCM_SAMP_RATE_192KHZ     6U
#define CS42L84_CCM_SAMP_RATE_44K1HZ     12U
#define CS42L84_CCM_SAMP_RATE_88K2HZ     13U
#define CS42L84_CCM_SAMP_RATE_176K4HZ    14U

#define CS42L84_CCM_CTL3_REFCLK_IS_MCLK   (1U << 0) /* 0 = BCLK (MCA2), 1 = MCLK pin */
#define CS42L84_CCM_CTL3_REFCLK_DIV_SHIFT 1U
#define CS42L84_CCM_CTL3_REFCLK_DIV_MASK  0x06U
#define CS42L84_CCM_CTL4_REFCLK_EN        (1U << 0)

#define CS42L84_REG16_PLL_CTL1          0x0800U
#define CS42L84_REG16_PLL_DIV_FRAC0     0x0804U
#define CS42L84_REG16_PLL_DIV_FRAC1     0x0805U
#define CS42L84_REG16_PLL_DIV_FRAC2     0x0806U
#define CS42L84_REG16_PLL_DIV_INT       0x0807U
#define CS42L84_REG16_PLL_DIVOUT        0x0808U

#define CS42L84_PLL_CTL1_EN             (1U << 0)
#define CS42L84_PLL_CTL1_MODE_SHIFT     1U
#define CS42L84_PLL_CTL1_MODE_MASK      0x06U

/* Tip/Ring plug sense, debounce & headset classification registers (16-bit BE) */
#define CS42L84_REG16_RING_SENSE_CTL    0x1282U
#define CS42L84_REG16_TIP_SENSE_CTL     0x1283U
#define CS42L84_REG16_TSRS_PLUG_STATUS  0x1288U

#define CS42L84_RING_SENSE_CTL_INV        (1U << 7)
#define CS42L84_RING_SENSE_CTL_UNK1       (1U << 6)
#define CS42L84_RING_SENSE_CTL_FALL_SHIFT 3U
#define CS42L84_RING_SENSE_CTL_FALL_MASK  0x38U
#define CS42L84_RING_SENSE_CTL_RISE_MASK  0x07U
#define CS42L84_TIP_SENSE_CTL_INV         (1U << 7)
#define CS42L84_TIP_SENSE_CTL_FALL_SHIFT  3U
#define CS42L84_TIP_SENSE_CTL_FALL_MASK   0x38U
#define CS42L84_TIP_SENSE_CTL_RISE_MASK   0x07U
#define CS42L84_DEBOUNCE_125MS            1U
#define CS42L84_DEBOUNCE_500MS            3U
#define CS42L84_RING_SENSE_CTL_INIT       0xC9U /* INV | UNK1 | FALL=125ms(1) | RISE=125ms(1) */
#define CS42L84_TIP_SENSE_CTL_INIT        0x8BU /* INV | FALL=125ms(1) | RISE=500ms(3) (T8112/M2) */
#define CS42L84_TIP_SENSE_CTL_INIT_NO_INV 0x0BU /* NO INV | FALL=125ms(1) | RISE=500ms(3) (T8132/M4 live ADT) */

static inline bool apple_cs42l84_tip_sense_inverted_for_soc(apple_audio_soc_t soc) {
    /* All Apple Silicon MacBooks (M2 J413/J415, M3 J613/J615/J514/J516, M4 J715/Mac16,5)
     * use mainline Linux cs42l84_setup_plug_detect() polarity: TIP_SENSE_CTL2_INV=0 (0x1473=0xC0)
     * and TIP_SENSE_CTL_INV=1 (0x1283=0x8B) for single tip inversion (0 XOR 1 = 1).
     * Previously, 1.0.0.30 left warm-boot TIP_SENSE_CTL2_INV=1 with TIP_SENSE_CTL_INV=1 (double
     * inversion 1 XOR 1 = 0) and 1.0.0.31 cleared both (0 XOR 0 = 0), so both read 0x0C unplugged. */
    (void)soc;
    return true;
}

#define CS42L84_REG16_TIP_SENSE_CTL2    0x1473U
#define CS42L84_REG16_MISC_DET_CTL      0x1474U
#define CS42L84_REG16_MIC_DET_CTL1      0x1475U
#define CS42L84_REG16_MIC_DET_CTL4      0x1477U
#define CS42L84_REG16_HS_DET_STATUS2    0x147DU

#define CS42L84_TIP_SENSE_CTL2_MODE_SHIFT 6U
#define CS42L84_TIP_SENSE_CTL2_MODE_MASK  0xC0U
#define CS42L84_TIP_SENSE_CTL2_SHORT_DET  (3U << CS42L84_TIP_SENSE_CTL2_MODE_SHIFT) /* 0xC0 */
#define CS42L84_TIP_SENSE_CTL2_INV        (1U << 5)

#define CS42L84_MISC_DET_CTL_MODE_SHIFT   3U
#define CS42L84_MISC_DET_CTL_MODE_MASK    0x18U
#define CS42L84_MISC_DET_CTL_HSBIAS_SHIFT 1U
#define CS42L84_MISC_DET_CTL_HSBIAS_MASK  0x06U
#define CS42L84_MISC_DET_CTL_PDN_MIC_LVL  (1U << 0)

#define CS42L84_MIC_DET_CTL1_LVL_MASK     0x3FU
#define CS42L84_MIC_DET_CTL1_LVL_1V9      0x2CU
#define CS42L84_MIC_DET_CTL4_LATCH_TO_VP  (1U << 1)

/* Main State Machine (MSM) block enables & HS switch / clamp controls (16-bit BE) */
#define CS42L84_REG16_MSM_BLOCK_EN1     0x1800U
#define CS42L84_REG16_MSM_BLOCK_EN2     0x1801U
#define CS42L84_REG16_MSM_BLOCK_EN3     0x1802U

#define CS42L84_MSM_BLOCK_EN2_ASP       (1U << 6) /* 0x40 */
#define CS42L84_MSM_BLOCK_EN2_BUS       (1U << 5) /* 0x20 */
#define CS42L84_MSM_BLOCK_EN2_DAC       (1U << 4) /* 0x10 */
#define CS42L84_MSM_BLOCK_EN2_ADC       (1U << 3) /* 0x08 */
#define CS42L84_MSM_BLOCK_EN3_TR_SENSE  (1U << 3) /* 0x08 */

#define CS42L84_REG16_HS_DET_CTL2       0x1811U
#define CS42L84_REG16_HS_SWITCH_CTL     0x1812U
#define CS42L84_REG16_HS_CLAMP_DISABLE  0x1813U
#define CS42L84_REG16_IMP_SENSE_CTL     0x1814U
#define CS42L84_REG16_IMP_SENSE_VAL     0x1815U /* 4 Ohm/LSB measured load impedance */

#define CS42L84_HS_DET_CTL2_CTL_SHIFT   6U
#define CS42L84_HS_DET_CTL2_CTL_MASK    0xC0U
#define CS42L84_HS_DET_CTL2_SET_SHIFT   4U
#define CS42L84_HS_DET_CTL2_SET_MASK    0x30U

#define CS42L84_HS_SWITCH_CTL_REF_HS3      (1U << 7)
#define CS42L84_HS_SWITCH_CTL_REF_HS4      (1U << 6)
#define CS42L84_HS_SWITCH_CTL_HSB_FILT_HS3 (1U << 5)
#define CS42L84_HS_SWITCH_CTL_HSB_FILT_HS4 (1U << 4)
#define CS42L84_HS_SWITCH_CTL_HSB_HS3      (1U << 3)
#define CS42L84_HS_SWITCH_CTL_HSB_HS4      (1U << 2)
#define CS42L84_HS_SWITCH_CTL_GNDHS_HS3    (1U << 1)
#define CS42L84_HS_SWITCH_CTL_GNDHS_HS4    (1U << 0)

/* Disconnected HSBIAS = 0xF3; CTIA headset wiring = 0xA6 (exact mainline linux cs42l84.c) */
#define CS42L84_HS_SWITCH_DISCONNECTED  (CS42L84_HS_SWITCH_CTL_REF_HS3      | \
                                         CS42L84_HS_SWITCH_CTL_REF_HS4      | \
                                         CS42L84_HS_SWITCH_CTL_HSB_FILT_HS3 | \
                                         CS42L84_HS_SWITCH_CTL_HSB_FILT_HS4 | \
                                         CS42L84_HS_SWITCH_CTL_GNDHS_HS3    | \
                                         CS42L84_HS_SWITCH_CTL_GNDHS_HS4)   /* 0xF3 */
#define CS42L84_HS_SWITCH_CTIA          (CS42L84_HS_SWITCH_CTL_REF_HS3      | \
                                         CS42L84_HS_SWITCH_CTL_HSB_FILT_HS3 | \
                                         CS42L84_HS_SWITCH_CTL_GNDHS_HS3    | \
                                         CS42L84_HS_SWITCH_CTL_HSB_HS4)     /* 0xA6 */
#define CS42L84_HS_SWITCH_OMTP          (CS42L84_HS_SWITCH_CTL_REF_HS4      | \
                                         CS42L84_HS_SWITCH_CTL_HSB_FILT_HS4 | \
                                         CS42L84_HS_SWITCH_CTL_GNDHS_HS4    | \
                                         CS42L84_HS_SWITCH_CTL_HSB_HS3)     /* 0x59 */

/* ADC, DAC & Headphone volume registers (16-bit BE) */
#define CS42L84_REG16_ADC_CTL1          0x2000U
#define CS42L84_ADC_CTL1_UNMUTE         (1U << 0)
#define CS42L84_REG16_ADC_VOL           0x2001U /* 0x00=0 dB digital ADC volume */
#define CS42L84_REG16_ADC_PGA_CTL       0x2002U /* [4:0]=ADC PGA gain (1 dB/step, 0x0C=+12 dB) */
#define CS42L84_REG16_ADC_CTL4          0x2003U
#define CS42L84_ADC_CTL4_HPF_EN         (1U << 0)
#define CS42L84_REG16_ADC_MUX_CTL       0x2004U /* Analog headset mic input mux (HS4=CTIA, HS3=OMTP) */
#define CS42L84_ADC_PGA_DEFAULT_DB      0x0CU
#define CS42L84_ADC_VOL_0DB             0x00U
#define CS42L84_ADC_MUX_HS4             0x01U   /* CTIA: Sleeve = HS4 */
#define CS42L84_ADC_MUX_HS3             0x02U   /* OMTP: Ring2  = HS3 */

#define CS42L84_REG16_DAC_CTL1          0x3000U
#define CS42L84_DAC_CTL1_UNMUTE         (1U << 0)
#define CS42L84_REG16_DAC_CTL2          0x3001U
#define CS42L84_REG16_DAC_CHA_VOL_LSB   0x3004U
#define CS42L84_REG16_DAC_CHA_VOL_MSB   0x3005U
#define CS42L84_REG16_DAC_CHB_VOL_LSB   0x3006U
#define CS42L84_REG16_DAC_CHB_VOL_MSB   0x3007U
#define CS42L84_REG16_HP_VOL_CTL        0x3020U
#define CS42L84_HP_VOL_CTL_SOFT         (1U << 0)
#define CS42L84_HP_VOL_CTL_ZERO_CROSS   (1U << 1)
#define CS42L84_REG16_HP_GAIN_CTL       0x3021U /* 0=1.25Vrms Low-Z, 1=2Vrms Med-Z, 2=3Vrms High-Z */

/* Internal audio bus source routing & ASP/I2S serial port registers (16-bit BE) */
#define CS42L84_REG16_BUS_ASP_TX_SRC    0x4000U
#define CS42L84_BUS_ASP_TX_SRC_ADC      0x07U /* ADC -> ASP TX CH1 */
#define CS42L84_REG16_BUS_DAC_SRC       0x4001U
#define CS42L84_BUS_DAC_SRC_ASP_RX      0xEDU /* DACA <- ASP_RX_CH1 (0xD), DACB <- ASP_RX_CH2 (0xE) */

#define CS42L84_REG16_ASP_CTL           0x5000U
#define CS42L84_ASP_CTL_BCLK_EN         (1U << 1)
#define CS42L84_ASP_CTL_TDM_MODE        (1U << 2)
#define CS42L84_REG16_ASP_FSYNC_CTL2    0x5010U
#define CS42L84_ASP_FSYNC_CTL2_LO_MASK  0xFEU
#define CS42L84_REG16_ASP_FSYNC_CTL3    0x5011U
#define CS42L84_ASP_FSYNC_CTL3_HI_MASK  0x1FU
#define CS42L84_REG16_ASP_DATA_CTL      0x5018U

#define CS42L84_REG16_ASP_RX_EN         0x5020U
#define CS42L84_ASP_RX_EN_CH1           (1U << 0)
#define CS42L84_ASP_RX_EN_CH2           (1U << 1)
#define CS42L84_REG16_ASP_TX_EN         0x5024U
#define CS42L84_ASP_TX_EN_CH1           (1U << 0)

#define CS42L84_REG16_ASP_RX_CH1_CTL1   0x5028U
#define CS42L84_REG16_ASP_RX_CH1_CTL2   0x5029U
#define CS42L84_REG16_ASP_RX_CH1_WIDTH  0x502AU
#define CS42L84_REG16_ASP_RX_CH2_CTL1   0x502CU
#define CS42L84_REG16_ASP_RX_CH2_CTL2   0x502DU
#define CS42L84_REG16_ASP_RX_CH2_WIDTH  0x502EU
#define CS42L84_REG16_ASP_TX_CH1_CTL1   0x5068U
#define CS42L84_REG16_ASP_TX_CH1_CTL2   0x5069U
#define CS42L84_REG16_ASP_TX_CH1_WIDTH  0x506AU
#define CS42L84_REG16_ASP_TX_CH2_CTL1   0x506CU
#define CS42L84_REG16_ASP_TX_CH2_CTL2   0x506DU
#define CS42L84_REG16_ASP_TX_CH2_WIDTH  0x506EU

#define CS42L84_ASP_CH_CTL1_EDGE        (1U << 0)
#define CS42L84_ASP_CH_CTL1_SLOT_LSB    0xFEU
#define CS42L84_ASP_CH_CTL2_SLOT_MSB    0x07U

/* Active stream usage bitmask on CS42L84 PLL / ASP clocks */
#define CS42L84_STREAM_PLAYBACK         (1U << 0)
#define CS42L84_STREAM_CAPTURE          (1U << 1)

#define CS42L84_PWR_HP_EN            (1U << 0)
#define CS42L84_PWR_ADC_EN           (1U << 1)
#define CS42L84_PWR_PLL_EN           (1U << 2)
#define CS42L84_PWR_JACK_SENSE_EN    (1U << 3)

#define CS42L84_JACK_PRESENT         (1U << 0)
#define CS42L84_JACK_TYPE_SHIFT      1U
#define CS42L84_JACK_TYPE_MASK       (0x3U << CS42L84_JACK_TYPE_SHIFT)
#define CS42L84_JACK_TYPE_HP         1U /* 3-pole stereo headphones */
#define CS42L84_JACK_TYPE_HS         2U /* 4-pole TRRS headset with mic */
#define CS42L84_JACK_TYPE_LINEOUT    3U /* High-impedance line-out */

#define CS42L84_HP_RAMP_SOFT_EN            0x03U
#define CS42L84_HP_VOL_MUTE                0xFFU
#define CS42L84_HP_VOL_MUTE_16BIT          0xFEU /* >= 0xFE -> -256 (-128 dB mute) on 16-bit CS42L84 */
#define APPLE_AUDIO_HP_CS42_HEADROOM_STEPS 24U   /* -12.0 dB (24 x 0.5 dB) CS42L84 3 Vrms analog headroom cap */
#define CS42L84_HP_VOL_DEFAULT_Q16         (-24 * 65536) /* -24.0 dB (-1572864) comfortable first-plug default */
#define CS42L84_HP_VOL_DEFAULT_CODE        0x48U /* -36.0 dB DAC code (-24 dB default + -12 dB headroom) */
#define CS42L84_MIC_BIAS_EN                0x05U /* 2.7V low-noise mic bias */

typedef enum {
    CS42L84_JACK_NONE      = 0,
    CS42L84_JACK_HEADPHONE = 1,
    CS42L84_JACK_HEADSET   = 2,
    CS42L84_JACK_LINEOUT   = 3
} apple_cs42l84_jack_state_t;

typedef enum {
    CS42L84_IMP_LOW  = 0, /* < 150 Ohm (standard IEM / consumer headphones) */
    CS42L84_IMP_MED  = 1, /* 150..400 Ohm (studio headphones) */
    CS42L84_IMP_HIGH = 2  /* > 400 Ohm (high-impedance audiophile / line-out, 3Vrms mode) */
} apple_cs42l84_imp_class_t;

typedef struct {
    apple_audio_soc_t          soc;
    apple_i2c_ops_t            i2c;
    uint8_t                    i2c_bus;
    uint8_t                    i2c_addr;
    uint16_t                   dev_id;
    uint8_t                    rev_id;
    uint8_t                    devid_raw[6];         /* Raw DEVID[0x0000..0x0005] bytes */
    bool                       uses_16bit_regs;
    bool                       initialized;
    apple_cs42l84_jack_state_t jack_state;
    apple_cs42l84_imp_class_t  imp_class;
    uint32_t                   measured_ohms;
    uint8_t                    current_vol;          /* Current L/R attenuation code (0=0dB, 0xFF=mute) */
    uint8_t                    target_vol;           /* Requested L/R attenuation code */
    uint8_t                    last_vol_code;        /* Last DAC attenuation code written/attempted */
    apple_aud_status_t         last_vol_err;         /* Status of last DAC volume/mute I2C write */
    bool                       mic_bias_active;
    bool                       omtp_pinout;          /* True if OMTP fallback (HS3 mic, HS4 GND) */
    uint8_t                    adc_pga_gain;         /* Configured ADC PGA gain step */
    uint8_t                    adc_vol;              /* Configured ADC digital volume code */
    uint8_t                    last_plug_status_raw; /* Last read TSRS_PLUG_STATUS (0x1288) */
    uint8_t                    tip_ctl_raw;          /* Readback of TIP_SENSE_CTL (0x1283) */
    uint8_t                    tip_ctl2_raw;         /* Readback of TIP_SENSE_CTL2 (0x1473) */
    uint8_t                    tip_state;            /* Last debounced 2-bit tip state (0/1/3) */
    uint8_t                    ring_state;           /* Last debounced 2-bit ring state (0/1/3) */
    uint8_t                    stream_use;           /* Bitmask: CS42L84_STREAM_PLAYBACK | CAPTURE */
    bool                       pll_locked;           /* True if PLL_LOCK_STATUS (0x040E) bit4 locked */
    uint32_t                   active_sample_rate_hz;
    uint32_t                   active_bclk_hz;
} apple_cs42l84_t;

/* Probe and initialize CS42L84 codec on SoC-specific I2C bus (i2c2 T6041, i2c3 T8112) @ 0x4B */
apple_aud_status_t apple_cs42l84_init(apple_cs42l84_t *codec,
                                      apple_audio_soc_t soc,
                                      const apple_i2c_ops_t *i2c,
                                      uint32_t sample_rate_hz);

/* Poll jack detect status; runs mainline CS42L84 tip/ring & CTIA headset classification
 * on 16-bit silicon (or impedance-aware ramp on 8-bit mocks).
 * Sets *changed_out = true if jack state transitioned.
 */
apple_aud_status_t apple_cs42l84_poll_jack(apple_cs42l84_t *codec,
                                           bool *changed_out);

/* Map ACX Q16.16 dB volume (min_db_q16 .. 0 dB) + mute flag -> CS42L84 attenuation code
 * (0.5 dB/step). When apply_headroom is true (real 16-bit CS42L84 3 Vrms headphone stage),
 * adds APPLE_AUDIO_HP_CS42_HEADROOM_STEPS (+24 = -12.0 dB) and clamps unmuted codes to
 * [24 .. 0xFD], returning CS42L84_HP_VOL_MUTE when muted or <= min_db_q16.
 */
uint8_t apple_cs42l84_vol_code_from_db_q16(int32_t db_q16,
                                           int32_t min_db_q16,
                                           uint32_t step_db_q16,
                                           bool muted,
                                           bool apply_headroom);

/* Smoothly ramp headphone volume (or apply atomic FRZ_CTL 9-bit DAC volume on 16-bit silicon) */
apple_aud_status_t apple_cs42l84_set_volume_ramped(apple_cs42l84_t *codec,
                                                   uint8_t target_vol);

/* Start / stop real CS42L84 DAC stereo playback (PLL lock + DAPM + ASP RX + DAC unmute).
 * MUST be called AFTER MCA2 BCLK is running (apple_mca_prepare_tx(MCA_CLUSTER_HEADPHONE))
 * and stop_playback MUST be called BEFORE stopping MCA2 BCLK!
 */
apple_aud_status_t apple_cs42l84_start_playback(apple_cs42l84_t *codec,
                                                uint32_t sample_rate_hz,
                                                uint32_t bclk_hz);
apple_aud_status_t apple_cs42l84_stop_playback(apple_cs42l84_t *codec);

/* Start / stop real CS42L84 ADC headset microphone capture (PLL lock + DAPM + ASP TX). */
apple_aud_status_t apple_cs42l84_start_capture(apple_cs42l84_t *codec,
                                               uint32_t sample_rate_hz,
                                               uint32_t bclk_hz);
apple_aud_status_t apple_cs42l84_stop_capture(apple_cs42l84_t *codec);

/* Explicitly enable/disable headset microphone bias and CTIA HS switch */
apple_aud_status_t apple_cs42l84_set_mic_bias(apple_cs42l84_t *codec,
                                              bool enable);

/* Smoothly ramp HP output to mute, stop PLL/DAC/ADC, revert HS bias, and power down codec */
apple_aud_status_t apple_cs42l84_shutdown(apple_cs42l84_t *codec);

/* ==========================================================================
 * Multi-Target ACPI SPB I2C Target Slot Routing (Freestanding C11)
 *
 * Windows ACPI `_CRS` exposes one `I2cSerialBusV2` connection descriptor per
 * I2C slave endpoint (controller + 7-bit slave address). Canonical slot layout:
 *   - Slot 0            : Cirrus Logic CS42L84/CS42L83 headphone codec (0x4B)
 *   - Slots 1..amp_count: TI SN012776 smart speaker amplifiers in exact SoC
 *                         topology order (`apple_mca_get_speaker_topology`):
 *       * T8112 J413    (5 targets): [0]=CS42L84 (i2c3@0x4B),
 *                                    [1..4]=SN012776 (i2c1@0x38,0x39; i2c3@0x3B,0x3C)
 *       * T6041 Mac16,5 (7 targets): [0]=CS42L84 (i2c2@0x4B),
 *                                    [1..6]=SN012776 (i2c1@0x38..0x3A; i2c3@0x3B..0x3D)
 * ========================================================================== */
#define APPLE_AUDIO_MAX_I2C_TARGETS     8U
#define APPLE_AUDIO_SPB_SLOT_HEADPHONE  0U
#define APPLE_AUDIO_SPB_SLOT_AMP_BASE   1U

/* Resolve (soc, i2c_bus, i2c_addr) -> canonical SPB target slot index.
 * Returns true if (bus, addr) matches CS42L84 or one of the SoC's SN012776 amps.
 */
bool apple_audio_spb_resolve_slot(apple_audio_soc_t soc,
                                  uint8_t bus,
                                  uint8_t addr,
                                  uint32_t *slot_out);

/* Return total expected SPB targets for the SoC (5 on T8112, 7 on T6041). */
uint32_t apple_audio_spb_expected_target_count(apple_audio_soc_t soc);

/* Return bitmask of all speaker-amp SPB target slots required for `soc`. */
uint32_t apple_audio_spb_speaker_slot_mask(apple_audio_soc_t soc);

/* Return true iff ALL required SN012776 speaker-amp SPB targets are open. */
bool apple_audio_spb_speaker_targets_ready(apple_audio_soc_t soc,
                                           uint32_t open_slot_mask);

/* Return true iff the CS42L84 headphone codec SPB target (slot 0) is open. */
bool apple_audio_spb_headphone_target_ready(uint32_t open_slot_mask);

/* Lock speaker amplifier array strictly in emergency-muted state when SPB
 * targets are absent or partially failed, while issuing best-effort hardware
 * mute writes to any speaker amp targets that DID open so boot firmware can
 * never leave a reachable woofer unmuted.
 */
apple_aud_status_t apple_sn012776_lock_unready_array(apple_sn012776_array_t *arr,
                                                     apple_audio_soc_t soc,
                                                     const apple_i2c_ops_t *i2c);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_CODECS_H_ */
