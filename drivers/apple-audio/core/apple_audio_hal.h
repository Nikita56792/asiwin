/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Multi-SoC Audio HAL & Topology Definitions
 *
 * Pure freestanding C11 header (zero libc, libm, or Windows headers).
 * Covers:
 *   - M4 Max Mac16,5 (T6041): 6x TI SN012776 speakers (i2c1 0x38..0x3A,
 *     i2c3 0x3B..0x3D) + Cirrus Logic CS42L84 headphone/mic codec (i2c2 0x4B),
 *     iop-audio-controller: admac-base-ns @ 0x513800000 (IRQ 754),
 *     admac-leap-ns @ 0x513300000 (IRQ 757).
 *   - M4 Pro (T6040): 6x TI SN012776/TAS5770L speakers + CS42L84 (i2c2 0x4B),
 *     iop-audio-controller: admac-base-ns @ 0x513800000 (IRQ 754),
 *     admac-leap-ns @ 0x513300000 (IRQ 757).
 *   - M4 (T8132): 4x TI SN012776/TAS5770L speakers (Air 13") or 6x SN012776 on
 *     i2c3 + CS42L84 on i2c1 (Mac16,13 J715 Air 15"), iop-audio-controller:
 *     admac-base-ns @ 0x393800000 (IRQ 475), admac-leap-ns @ 0x393300000 (IRQ 478),
 *     i2c1 @ 0x3AD014000, i2c3 @ 0x3AD01C000 (no AP mca-switch).
 *   - M2 Air J413 (T8112): 4x TI SN012776/TAS2764 speakers (i2c1 0x38..0x39,
 *     i2c3 0x3B..0x3C) + Cirrus Logic CS42L84 headphone/mic codec (i2c3 0x4B),
 *     admac-sio @ 0x238200000 (IRQ 760).
 */

#ifndef APPLE_AUDIO_HAL_H_
#define APPLE_AUDIO_HAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Freestanding Status Codes
 * ========================================================================== */
typedef enum {
    APPLE_AUD_OK               = 0,
    APPLE_AUD_ERR_INVALID      = -1,
    APPLE_AUD_ERR_ALIGNMENT    = -2,
    APPLE_AUD_ERR_BUSY         = -3,
    APPLE_AUD_ERR_FULL         = -4,
    APPLE_AUD_ERR_EMPTY        = -5,
    APPLE_AUD_ERR_IO           = -6,
    APPLE_AUD_ERR_TIMEOUT      = -7,
    APPLE_AUD_ERR_UNSUPPORTED  = -8,
    APPLE_AUD_ERR_SAFETY_TRIP  = -9,
    APPLE_AUD_ERR_NOT_READY    = -10
} apple_aud_status_t;

/* ==========================================================================
 * Supported Apple Silicon SoC Audio Profiles
 * ========================================================================== */
typedef enum {
    APPLE_SOC_T6041_MAC16_5 = 0, /* M4 Max MacBook Pro 16" (6 speakers + CS42L84) */
    APPLE_SOC_T8112_J413    = 1, /* M2 MacBook Air 13" (4 speakers + CS42L84) */
    APPLE_SOC_T8112_J415    = 2, /* M2 MacBook Air 15" (6 speakers + CS42L84) */
    APPLE_SOC_T8132         = 3, /* M4 (T8132) Air 13" (4 speakers + CS42L84, iop-audio-controller) */
    APPLE_SOC_T6040         = 4, /* M4 Pro (T6040) MBP (6 speakers + CS42L84, iop-audio-controller) */
    APPLE_SOC_T8132_J715    = 5  /* M4 (T8132 Mac16,13 J715) Air 15" (6x SN012776 i2c3 + CS42L84 i2c1) */
} apple_audio_soc_t;

static inline bool apple_audio_soc_is_t8112(apple_audio_soc_t soc) {
    return (soc == APPLE_SOC_T8112_J413 || soc == APPLE_SOC_T8112_J415);
}

static inline bool apple_audio_soc_is_m4(apple_audio_soc_t soc) {
    return (soc == APPLE_SOC_T8132 ||
            soc == APPLE_SOC_T8132_J715 ||
            soc == APPLE_SOC_T6040 ||
            soc == APPLE_SOC_T6041_MAC16_5);
}

/* Pack Q31 speaker PCM samples for M4 EL2 AOP ADMAC TX (admac-base-ns).
 * Live Mac16,13 ADT /arm-io/iop-audio-controller/audio-speaker/audio-speaker
 * specifies tx_bits=24 (0x18) in tx_slot_bits=32 (0x20), expecting signed
 * 24-bit PCM right-aligned in bits [23:0] (sign-extended in [31:24]).
 * Writing raw Q31 [31:0] adds +48.16 dB and wraps/clips at ~8-13% volume. */
static inline void apple_audio_pack_m4_s24_in_32(int32_t *samples, uint32_t sample_count) {
    if (!samples) {
        return;
    }
    for (uint32_t i = 0U; i < sample_count; ++i) {
        int32_t v = samples[i];
        samples[i] = (v < 0)
                         ? (int32_t)(~((~(uint32_t)v) >> 8U))
                         : (int32_t)((uint32_t)v >> 8U);
    }
}

static inline bool apple_audio_soc_uses_iop_audio(apple_audio_soc_t soc) {
    return apple_audio_soc_is_m4(soc);
}

static inline uint32_t apple_audio_soc_speaker_count(apple_audio_soc_t soc) {
    return (soc == APPLE_SOC_T8112_J413 || soc == APPLE_SOC_T8132) ? 4U : 6U;
}

/* Hardware constants from hardware/t6041_mac16_5.h & T8112 ADT */
#define APPLE_T6041_ADMAC_BASE_NS_PA   0x513800000ULL
#define APPLE_T6041_ADMAC_BASE_NS_SIZE 0x34000ULL
#define APPLE_T6041_ADMAC_BASE_NS_IRQ  754U
#define APPLE_T6041_ADMAC_LEAP_NS_PA   0x513300000ULL
#define APPLE_T6041_ADMAC_LEAP_NS_SIZE 0x34000ULL
#define APPLE_T6041_ADMAC_LEAP_NS_IRQ  757U

#define APPLE_T8112_ADMAC_PA           0x238200000ULL
#define APPLE_T8112_ADMAC_SIZE         0x34000ULL
#define APPLE_T8112_ADMAC_IRQ          760U /* admac-sio AIC2 IRQ (live T8112 ADT) */
#define APPLE_T8112_ADMAC_SIO_IRQ_IDX  1U   /* Live T8112 ADT irq-destinations=["SCPU","AIC ","UNSD","SCLK"], index=1 */
#define APPLE_T8112_ADMAC_SPK_TX_CH    0U   /* mca0a dma=0x28 - offset 0x28 = hw_ch 0 -> TX ch 0 */
#define APPLE_T8112_ADMAC_HP_TX_CH     4U   /* mca2a dma=0x30 - offset 0x28 = hw_ch 8 -> TX ch 4 */
#define APPLE_T8112_ADMAC_HS_RX_CH     5U   /* mca2b dma=0x33 - offset 0x28 = hw_ch 11 -> RX ch 5 */

static inline uint32_t apple_admac_sio_irq_index_for_soc(apple_audio_soc_t soc) {
    /* T8112 admac-sio routes "AIC " on IRQ output index 1 (index 0 is SCPU);
     * T6041 admac-base-ns routes "AIC " on IRQ output index 0 (live Mac16,5 IODT). */
    return apple_audio_soc_is_t8112(soc) ? APPLE_T8112_ADMAC_SIO_IRQ_IDX : 0U;
}

static inline uint32_t apple_admac_headphone_tx_ch_for_soc(apple_audio_soc_t soc) {
    /* T8112: mca2a hw_ch 8 -> logical TX ch 4.
     * M4 (T8132/T6040/T6041): live ADT audio-codec-output ('cout') uses admac-base-ns
     * hw_ch 4 -> logical TX ch 2 (ADMAC_HW_CH(TX, 2) == 4). */
    return apple_audio_soc_is_t8112(soc) ? APPLE_T8112_ADMAC_HP_TX_CH : 2U;
}

static inline uint32_t apple_admac_headset_rx_ch_for_soc(apple_audio_soc_t soc) {
    /* T8112: mca2b hw_ch 11 -> logical RX ch 5.
     * M4 (T8132/T6040/T6041): live ADT audio-codec-input ('cin ') uses admac-base-ns
     * hw_ch 5 -> logical RX ch 2 (ADMAC_HW_CH(RX, 2) == 5). */
    return apple_audio_soc_is_t8112(soc) ? APPLE_T8112_ADMAC_HS_RX_CH : 2U;
}

#define APPLE_T6040_ADMAC_BASE_NS_PA   0x513800000ULL
#define APPLE_T6040_ADMAC_BASE_NS_SIZE 0x34000ULL
#define APPLE_T6040_ADMAC_BASE_NS_IRQ  754U
#define APPLE_T6040_ADMAC_LEAP_NS_PA   0x513300000ULL
#define APPLE_T6040_ADMAC_LEAP_NS_SIZE 0x34000ULL
#define APPLE_T6040_ADMAC_LEAP_NS_IRQ  757U

#define APPLE_T8132_ADMAC_BASE_NS_PA   0x393800000ULL
#define APPLE_T8132_ADMAC_BASE_NS_SIZE 0x34000U
#define APPLE_T8132_ADMAC_BASE_NS_IRQ  475U
#define APPLE_T8132_ADMAC_LEAP_NS_PA   0x393300000ULL
#define APPLE_T8132_ADMAC_LEAP_NS_SIZE 0x34000U
#define APPLE_T8132_ADMAC_LEAP_NS_IRQ  478U

#define APPLE_ADMAC_BAR_SIZE           0x34000U
#define APPLE_AUDIO_ASC_BAR_SIZE_M4    0x88000U
#define APPLE_AUDIO_ASC_BAR_SIZE_M2    0x6C000U

/* Direct Apple PASemi I2C controller MMIO bases (optional AUD0 _CRS BARs).
 * On T8112, T8132, and T6040/T6041, i2c0..i2c11 occupy +0x10000..+0x3FFFF
 * (stride 0x4000) in the SIO peripheral bank, immediately before pwm0 (+0x40000). */
#define APPLE_T8112_I2C_BANK_BASE      0x235010000ULL
#define APPLE_T8112_I2C_BANK_END       0x235040000ULL
#define APPLE_T8112_I2C0_PA            0x235010000ULL
#define APPLE_T8112_I2C1_PA            0x235014000ULL
#define APPLE_T8112_I2C2_PA            0x235018000ULL
#define APPLE_T8112_I2C3_PA            0x23501C000ULL

#define APPLE_T8132_I2C_BANK_BASE      0x3AD010000ULL
#define APPLE_T8132_I2C_BANK_END       0x3AD040000ULL
#define APPLE_T8132_I2C0_PA            0x3AD010000ULL
#define APPLE_T8132_I2C1_PA            0x3AD014000ULL
#define APPLE_T8132_I2C2_PA            0x3AD018000ULL
#define APPLE_T8132_I2C3_PA            0x3AD01C000ULL

#define APPLE_T6041_I2C_BANK_BASE      0x429010000ULL
#define APPLE_T6041_I2C_BANK_END       0x429040000ULL
#define APPLE_T6041_I2C0_PA            0x429010000ULL
#define APPLE_T6041_I2C1_PA            0x429014000ULL
#define APPLE_T6041_I2C2_PA            0x429018000ULL
#define APPLE_T6041_I2C3_PA            0x42901C000ULL

#define APPLE_T8112_ADMAC_AOP_PA       0x24A980000ULL
#define APPLE_T8112_ADMAC_AOP_SIZE     0x34000ULL
#define APPLE_T8112_ADMAC_AOP_IRQ      359U /* admac-aop-audio AIC2 IRQ (3-mic array) */
#define APPLE_T8112_ADMAC_AOP_IRQ_IDX  2U   /* AP-visible IRQ output line on admac-aop-audio */
#define APPLE_T8112_ADMAC_AOP_RX_CH    0U   /* Logical RX ch 0 -> hw_ch = 1 (dmas = <&admac_aop 1>) */

/* Parameterized AOP / LEAP 3-Mic & secondary ADMAC descriptor */
typedef struct {
    uint64_t aop_admac_pa;   /* admac-aop-audio (T8112) or admac-leap-ns (T8132/T6040/T6041); 0 if absent */
    uint32_t aop_admac_size; /* MMIO aperture length (0x34000) */
    uint32_t aop_admac_irq;  /* AIC2/AIC3 IRQ (359 on T8112, 478 on T8132, 757 on T6040/T6041) */
    uint32_t aop_irq_idx;    /* ADMAC output IRQ line index (2 on T8112, 0 on T8132/T6040/T6041) */
    uint32_t aop_rx_ch;      /* Logical RX channel (0 -> hw_ch 1) */
} apple_audio_aop_cfg_t;

static inline apple_audio_aop_cfg_t apple_audio_aop_cfg_for_soc(apple_audio_soc_t soc) {
    apple_audio_aop_cfg_t cfg;
    if (apple_audio_soc_is_t8112(soc)) {
        cfg.aop_admac_pa   = APPLE_T8112_ADMAC_AOP_PA;
        cfg.aop_admac_size = APPLE_T8112_ADMAC_AOP_SIZE;
        cfg.aop_admac_irq  = APPLE_T8112_ADMAC_AOP_IRQ;
        cfg.aop_irq_idx    = APPLE_T8112_ADMAC_AOP_IRQ_IDX;
        cfg.aop_rx_ch      = APPLE_T8112_ADMAC_AOP_RX_CH;
    } else if (soc == APPLE_SOC_T6040 || soc == APPLE_SOC_T6041_MAC16_5) {
        cfg.aop_admac_pa   = APPLE_T6041_ADMAC_LEAP_NS_PA;
        cfg.aop_admac_size = APPLE_T6041_ADMAC_LEAP_NS_SIZE;
        cfg.aop_admac_irq  = APPLE_T6041_ADMAC_LEAP_NS_IRQ;
        cfg.aop_irq_idx    = 0U;
        cfg.aop_rx_ch      = 0U;
    } else if (soc == APPLE_SOC_T8132 || soc == APPLE_SOC_T8132_J715) {
        cfg.aop_admac_pa   = APPLE_T8132_ADMAC_LEAP_NS_PA;
        cfg.aop_admac_size = APPLE_T8132_ADMAC_LEAP_NS_SIZE;
        cfg.aop_admac_irq  = APPLE_T8132_ADMAC_LEAP_NS_IRQ;
        cfg.aop_irq_idx    = 0U;
        cfg.aop_rx_ch      = 0U; /* Live Mac16,13 J715 ADT: audio-hp ('hpai') hw_ch 1 -> logical RX ch 0 */
    } else {
        cfg.aop_admac_pa   = 0ULL;
        cfg.aop_admac_size = 0U;
        cfg.aop_admac_irq  = 0U;
        cfg.aop_irq_idx    = 0U;
        cfg.aop_rx_ch      = 0U;
    }
    return cfg;
}

static inline uint32_t apple_admac_aop_irq_index_for_soc(apple_audio_soc_t soc) {
    return apple_audio_aop_cfg_for_soc(soc).aop_irq_idx;
}

static inline uint32_t apple_admac_aop_rx_ch_for_soc(apple_audio_soc_t soc) {
    return apple_audio_aop_cfg_for_soc(soc).aop_rx_ch;
}

/* HAL hardware-attach descriptor for McaBar vs M4 iop-audio-controller decoupling */
typedef struct {
    apple_audio_soc_t soc;
    bool              has_admac_bar;
    bool              has_mca_bar;
    bool              has_aop_or_leap_bar;
    bool              iop_audio_mode;
} apple_audio_hal_attach_t;

static inline apple_aud_status_t apple_audio_hal_eval_attach(apple_audio_soc_t soc,
                                                             bool has_admac_bar,
                                                             bool has_mca_bar,
                                                             bool has_aop_or_leap_bar,
                                                             apple_audio_hal_attach_t *out) {
    if (!out) {
        return APPLE_AUD_ERR_INVALID;
    }
    out->soc                 = soc;
    out->has_admac_bar       = has_admac_bar;
    out->has_mca_bar         = has_mca_bar;
    out->has_aop_or_leap_bar = has_aop_or_leap_bar;
    out->iop_audio_mode      = false;

    if (!has_admac_bar) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (!has_mca_bar) {
        if (!apple_audio_soc_uses_iop_audio(soc)) {
            return APPLE_AUD_ERR_NOT_READY;
        }
        out->iop_audio_mode = true;
    }
    return APPLE_AUD_OK;
}

#define APPLE_T8112_MCA_SWITCH_PA      0x238400000ULL
#define APPLE_T8112_MCA_SWITCH_SIZE    0x18000ULL
#define APPLE_T8112_MCA_SWITCH_DMA_PA  0x238300000ULL
#define APPLE_T8112_MCA_SWITCH_DMA_SIZE 0x30000ULL

/* EL2 hypervisor sensor / AOP audio power control page */
#define APPLE_EL2_SENSOR_CTRL_PA       0xF4008000ULL
#define APPLE_EL2_SENSOR_CTRL_SIZE     0x1000U
#define APPLE_EL2_SENSOR_MAGIC_MASK    0xFFFF0000U
#define APPLE_EL2_SENSOR_MAGIC_VAL     0x424C0000U
#define APPLE_EL2_AOP_MIC_CTRL_OFF     0x30U /* Write 1 -> power AOP 'hpai' ('pw1'->'pwrd'); 0 -> 'idle' */
#define APPLE_EL2_AOP_STATUS_OFF       0x34U /* Read AOP status (bit 0 = ready, bit 1 = mic_active) */
#define APPLE_EL2_CAP_AOP_AUDIO        (1U << 11) /* SENR +0x0C MAGIC_CAPS: M4 AOPAudioService live */
#define APPLE_EL2_AOP_AUDIO_CTRL_OFF   0x5CU /* R/W: W [3:0]=spkr/cout/cin/hpai; R req|rdy<<4|act<<8 */
#define APPLE_EL2_AOP_AUDIO_STATUS_OFF 0x60U /* RO:  rdy[3:0]|act[7:4]|admac_live[11:8] */
#define APPLE_EL2_AOP_AUD_BIT_SPKR     (1U << 0) /* 'spkr' — Speakers TX (admac-base-ns hw_ch 0) */
#define APPLE_EL2_AOP_AUD_BIT_COUT     (1U << 1) /* 'cout' — Headphone TX (admac-base-ns hw_ch 4) */
#define APPLE_EL2_AOP_AUD_BIT_CIN      (1U << 2) /* 'cin ' — Headset Mic RX (admac-base-ns hw_ch 5) */
#define APPLE_EL2_AOP_AUD_BIT_HPAI     (1U << 3) /* 'hpai' — Built-in 3-mic RX (admac-leap-ns hw_ch 1) */
#define APPLE_EL2_AOP_AUD_BASE_MASK    (APPLE_EL2_AOP_AUD_BIT_SPKR | APPLE_EL2_AOP_AUD_BIT_COUT | APPLE_EL2_AOP_AUD_BIT_CIN)
#define APPLE_EL2_AOP_ADMAC_BASE_LIVE  (1U << 0) /* Stage-2 admac-base-ns mapped LIVE */
#define APPLE_EL2_AOP_ADMAC_LEAP_LIVE  (1U << 1) /* Stage-2 admac-leap-ns mapped LIVE */

#define APPLE_AUDIO_PAGE_SIZE          16384U /* 16 KiB Apple Silicon page/DMA alignment */
#define APPLE_AUDIO_MAX_SPEAKERS       6U
#define APPLE_AUDIO_MAX_DMIC_CH        3U
#define APPLE_AUDIO_REF_CLOCK_HZ       24000000U

/* Speaker transducer roles & stereo side assignment */
typedef enum {
    APPLE_SPK_ROLE_WOOFER  = 0,
    APPLE_SPK_ROLE_TWEETER = 1
} apple_spk_role_t;

typedef enum {
    APPLE_SPK_SIDE_LEFT  = 0,
    APPLE_SPK_SIDE_RIGHT = 1
} apple_spk_side_t;

/* Static descriptor of a speaker smart amplifier on I2C + TDM */
typedef struct {
    uint8_t          i2c_bus;       /* 1 = i2c1, 3 = i2c3 */
    uint8_t          i2c_addr;      /* 7-bit address (0x38..0x3D) */
    uint8_t          tdm_slot;      /* MCA TDM slot index (0..5) */
    apple_spk_role_t role;          /* Woofer or Tweeter */
    apple_spk_side_t side;          /* Left or Right */
    uint8_t          max_gain_step; /* Hardware gain cap in TAS2764 PB_CFG1 [5:1] */
} apple_amp_board_desc_t;

/* ==========================================================================
 * Freestanding Platform Callbacks (MMIO & I2C)
 * ========================================================================== */
typedef struct {
    void     *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t offset, uint32_t value);
} apple_mmio_ops_t;

typedef struct {
    void               *ctx;
    apple_aud_status_t (*read_reg)(void *ctx, uint8_t bus, uint8_t addr,
                                   uint8_t reg, uint8_t *val_out);
    apple_aud_status_t (*write_reg)(void *ctx, uint8_t bus, uint8_t addr,
                                    uint8_t reg, uint8_t val);
    void               (*delay_us)(void *ctx, uint32_t us);
    /* Optional 16-bit big-endian register addressing (real Cirrus Logic CS42L84 silicon @ 0x4B) */
    apple_aud_status_t (*read_reg16)(void *ctx, uint8_t bus, uint8_t addr,
                                     uint16_t reg16, uint8_t *val_out);
    apple_aud_status_t (*write_reg16)(void *ctx, uint8_t bus, uint8_t addr,
                                      uint16_t reg16, uint8_t val);
} apple_i2c_ops_t;

/* ==========================================================================
 * Apple PASemi / S5L I2C Controller MMIO Registers & Freestanding Helpers
 * (Verified live on T8112 M2 Air: i2c1 @ 0x235014000, i2c3 @ 0x23501C000)
 * ========================================================================== */
#define APPLE_PASEMI_I2C_MTXFIFO       0x00U
#define APPLE_PASEMI_I2C_MRXFIFO       0x04U
#define APPLE_PASEMI_I2C_SMSTA         0x14U
#define APPLE_PASEMI_I2C_CTL           0x1CU

#define APPLE_PASEMI_TX_START          (1U << 8)
#define APPLE_PASEMI_TX_STOP           (1U << 9)
#define APPLE_PASEMI_TX_READ           (1U << 10)
#define APPLE_PASEMI_RX_EMPTY          (1U << 8)
#define APPLE_PASEMI_STA_MTN           (1U << 21) /* Master TX NACK */
#define APPLE_PASEMI_STA_MTA           (1U << 22) /* Master Arbitration Lost */
#define APPLE_PASEMI_STA_MTO           (1U << 23) /* Master Timeout */
#define APPLE_PASEMI_STA_XFER_ENDED    (1U << 27)
#define APPLE_PASEMI_STA_ERR_MASK      (APPLE_PASEMI_STA_MTN | APPLE_PASEMI_STA_MTO)
#define APPLE_PASEMI_CTL_CLEAR_TX      (1U << 9)
#define APPLE_PASEMI_CTL_CLEAR_RX      (1U << 10)

static inline apple_aud_status_t apple_pasemi_i2c_xfer_read(
    const apple_mmio_ops_t *mmio,
    void (*delay_us)(void *ctx, uint32_t us),
    void *delay_ctx,
    uint8_t addr,
    const uint8_t *reg_bytes,
    size_t reg_len,
    uint8_t *val_out) {
    if (!mmio || !mmio->read32 || !mmio->write32 || !reg_bytes || reg_len == 0U || !val_out) {
        return APPLE_AUD_ERR_INVALID;
    }
    uint32_t ctl = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_CTL);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_CTL,
                  ctl | APPLE_PASEMI_CTL_CLEAR_TX | APPLE_PASEMI_CTL_CLEAR_RX);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, 0xFFFFFFFFU);

    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO,
                  APPLE_PASEMI_TX_START | ((uint32_t)addr << 1));
    for (size_t i = 0U; i < reg_len; ++i) {
        mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO, (uint32_t)reg_bytes[i]);
    }
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO,
                  APPLE_PASEMI_TX_START | ((uint32_t)addr << 1) | 1U);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO,
                  APPLE_PASEMI_TX_READ | APPLE_PASEMI_TX_STOP | 1U);

    for (uint32_t spin = 0U; spin < 500U; ++spin) {
        uint32_t rx = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_MRXFIFO);
        if ((rx & APPLE_PASEMI_RX_EMPTY) == 0U) {
            *val_out = (uint8_t)(rx & 0xFFU);
            return APPLE_AUD_OK;
        }
        uint32_t sta = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA);
        if ((sta & APPLE_PASEMI_STA_ERR_MASK) != 0U) {
            mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, sta);
            mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_CTL,
                          ctl | APPLE_PASEMI_CTL_CLEAR_TX | APPLE_PASEMI_CTL_CLEAR_RX);
            return APPLE_AUD_ERR_IO;
        }
        if (delay_us) {
            delay_us(delay_ctx, 10U);
        }
    }
    return APPLE_AUD_ERR_TIMEOUT;
}

static inline apple_aud_status_t apple_pasemi_i2c_xfer_write(
    const apple_mmio_ops_t *mmio,
    void (*delay_us)(void *ctx, uint32_t us),
    void *delay_ctx,
    uint8_t addr,
    const uint8_t *payload,
    size_t payload_len) {
    if (!mmio || !mmio->read32 || !mmio->write32 || !payload || payload_len == 0U) {
        return APPLE_AUD_ERR_INVALID;
    }
    uint32_t ctl = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_CTL);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_CTL,
                  ctl | APPLE_PASEMI_CTL_CLEAR_TX | APPLE_PASEMI_CTL_CLEAR_RX);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, 0xFFFFFFFFU);

    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO,
                  APPLE_PASEMI_TX_START | ((uint32_t)addr << 1));
    for (size_t i = 0U; i < payload_len; ++i) {
        uint32_t w = (uint32_t)payload[i];
        if (i + 1U == payload_len) {
            w |= APPLE_PASEMI_TX_STOP;
        }
        mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO, w);
    }

    for (uint32_t spin = 0U; spin < 500U; ++spin) {
        uint32_t sta = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA);
        if ((sta & APPLE_PASEMI_STA_ERR_MASK) != 0U) {
            mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, sta);
            mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_CTL,
                          ctl | APPLE_PASEMI_CTL_CLEAR_TX | APPLE_PASEMI_CTL_CLEAR_RX);
            return APPLE_AUD_ERR_IO;
        }
        if ((sta & APPLE_PASEMI_STA_XFER_ENDED) != 0U) {
            return APPLE_AUD_OK;
        }
        if (delay_us) {
            delay_us(delay_ctx, 10U);
        }
    }
    return APPLE_AUD_ERR_TIMEOUT;
}

/* ==========================================================================
 * Freestanding ACPI _CRS MMIO BAR Classification & T8132 Board Detection
 * ========================================================================== */
typedef enum {
    APPLE_AUDIO_BAR_NONE       = 0,
    APPLE_AUDIO_BAR_ADMAC      = 1,
    APPLE_AUDIO_BAR_MCA        = 2,
    APPLE_AUDIO_BAR_I2C1       = 3,
    APPLE_AUDIO_BAR_I2C3       = 4,
    APPLE_AUDIO_BAR_AOP_ADMAC  = 5,
    APPLE_AUDIO_BAR_MCA_SWITCH = 6,
    APPLE_AUDIO_BAR_IOP_ASC    = 7,
    APPLE_AUDIO_BAR_I2C2       = 8
} apple_audio_bar_kind_t;

static inline bool apple_audio_is_known_i2c_bar(uint64_t pa) {
    return ((pa >= APPLE_T8112_I2C_BANK_BASE && pa < APPLE_T8112_I2C_BANK_END) ||
            (pa >= APPLE_T8132_I2C_BANK_BASE && pa < APPLE_T8132_I2C_BANK_END) ||
            (pa >= APPLE_T6041_I2C_BANK_BASE && pa < APPLE_T6041_I2C_BANK_END));
}

static inline bool apple_audio_is_known_non_iop_bar(uint64_t pa) {
    return (pa == APPLE_T8112_ADMAC_PA ||
            pa == APPLE_T8112_ADMAC_AOP_PA ||
            pa == APPLE_T8112_MCA_SWITCH_PA ||
            pa == APPLE_T8112_MCA_SWITCH_DMA_PA ||
            pa == APPLE_T8132_ADMAC_BASE_NS_PA ||
            pa == APPLE_T8132_ADMAC_LEAP_NS_PA ||
            pa == APPLE_T6041_ADMAC_BASE_NS_PA ||
            pa == APPLE_T6041_ADMAC_LEAP_NS_PA ||
            apple_audio_is_known_i2c_bar(pa));
}

static inline bool apple_audio_is_valid_iop_asc_bar(uint64_t pa, uint32_t length) {
    if (pa == 0ULL ||
        length < 0x4000U ||
        length == 0x18000U ||
        length == APPLE_T8112_MCA_SWITCH_DMA_SIZE ||
        length == APPLE_ADMAC_BAR_SIZE) {
        return false;
    }
    return !apple_audio_is_known_non_iop_bar(pa);
}

/* Classify an ACPI _CRS memory descriptor across T8112, T8132, T6040, T6041.
 * CRITICAL SAFETY INVARIANTS:
 *   1. admac-leap-ns (T8132 0x393300000 / T604x 0x513300000) and ALL PASemi I2C
 *      BARs (including i2c2 @ 0x3AD018000 / 0x429018000 / 0x235018000 and i2c0..i2c11)
 *      MUST NEVER fall through to APPLE_AUDIO_BAR_IOP_ASC, preventing RTKit HELLO
 *      writes into live ADMAC DMA or I2C control registers!
 *   2. An ASC/mailbox aperture listed before admac-base-ns MUST NEVER be claimed
 *      by the primary ADMAC positional fallback, which would discard the later
 *      0x393800000 / 0x513800000 ADMAC descriptor and write ADMAC MMIO into ASC! */
static inline apple_audio_bar_kind_t apple_audio_classify_mmio_bar(
    uint64_t pa,
    uint32_t length,
    uint32_t mem_index,
    uint64_t admac_pa,
    uint32_t assigned_mask) {
    if (length == 0U) {
        return APPLE_AUDIO_BAR_NONE;
    }

    /* 1. Exact physical-address classification (order-independent across DSDTs) */
    if (pa == APPLE_T8112_ADMAC_AOP_PA ||
        pa == APPLE_T8132_ADMAC_LEAP_NS_PA ||
        pa == APPLE_T6041_ADMAC_LEAP_NS_PA) {
        return ((assigned_mask & (1U << APPLE_AUDIO_BAR_AOP_ADMAC)) == 0U)
                   ? APPLE_AUDIO_BAR_AOP_ADMAC
                   : APPLE_AUDIO_BAR_NONE;
    }
    if (pa == APPLE_T8112_ADMAC_PA ||
        pa == APPLE_T8132_ADMAC_BASE_NS_PA ||
        pa == APPLE_T6041_ADMAC_BASE_NS_PA) {
        return ((assigned_mask & (1U << APPLE_AUDIO_BAR_ADMAC)) == 0U)
                   ? APPLE_AUDIO_BAR_ADMAC
                   : APPLE_AUDIO_BAR_NONE;
    }
    if (pa == APPLE_T8112_MCA_SWITCH_DMA_PA) {
        return ((assigned_mask & (1U << APPLE_AUDIO_BAR_MCA_SWITCH)) == 0U)
                   ? APPLE_AUDIO_BAR_MCA_SWITCH
                   : APPLE_AUDIO_BAR_NONE;
    }
    if (pa == APPLE_T8112_MCA_SWITCH_PA) {
        return ((assigned_mask & (1U << APPLE_AUDIO_BAR_MCA)) == 0U)
                   ? APPLE_AUDIO_BAR_MCA
                   : APPLE_AUDIO_BAR_NONE;
    }
    if (pa == APPLE_T8112_I2C1_PA ||
        pa == APPLE_T8132_I2C1_PA ||
        pa == APPLE_T6041_I2C1_PA) {
        return ((assigned_mask & (1U << APPLE_AUDIO_BAR_I2C1)) == 0U)
                   ? APPLE_AUDIO_BAR_I2C1
                   : APPLE_AUDIO_BAR_NONE;
    }
    if (pa == APPLE_T8112_I2C2_PA ||
        pa == APPLE_T8132_I2C2_PA ||
        pa == APPLE_T6041_I2C2_PA) {
        return ((assigned_mask & (1U << APPLE_AUDIO_BAR_I2C2)) == 0U)
                   ? APPLE_AUDIO_BAR_I2C2
                   : APPLE_AUDIO_BAR_NONE;
    }
    if (pa == APPLE_T8112_I2C3_PA ||
        pa == APPLE_T8132_I2C3_PA ||
        pa == APPLE_T6041_I2C3_PA) {
        return ((assigned_mask & (1U << APPLE_AUDIO_BAR_I2C3)) == 0U)
                   ? APPLE_AUDIO_BAR_I2C3
                   : APPLE_AUDIO_BAR_NONE;
    }
    if (apple_audio_is_known_i2c_bar(pa)) {
        /* Any other PASemi I2C bus (i2c0, i2c4..i2c11) is explicitly I2C, never ASC/ADMAC. */
        return APPLE_AUDIO_BAR_NONE;
    }

    /* 2. Primary ADMAC positional slot (generic/unknown SoC only).
     *    Apple Silicon ADMAC apertures are strictly 0x34000 bytes; an ASC/mailbox
     *    aperture (0x88000 / 0x6C000 / 0x4000 / 0x10000) can NEVER match here. */
    if (mem_index == 0U &&
        length == APPLE_ADMAC_BAR_SIZE &&
        !apple_audio_is_valid_iop_asc_bar(pa, length) &&
        (assigned_mask & (1U << APPLE_AUDIO_BAR_ADMAC)) == 0U) {
        return APPLE_AUDIO_BAR_ADMAC;
    }

    /* 3. M4 iop-audio-controller ASC mailbox MMIO BAR (order-independent & gated):
     *    - A full M4 ASC aperture (0x88000 bytes) classifies as IOP_ASC even when
     *      firmware lists it before admac-base-ns (never on T8112).
     *    - A smaller valid mailbox slice (>= 0x4000, non-I2C/ADMAC/MCA) requires
     *      a known M4 primary ADMAC PA (T8132 0x393800000 or T604x 0x513800000). */
    if (apple_audio_is_valid_iop_asc_bar(pa, length) &&
        (assigned_mask & (1U << APPLE_AUDIO_BAR_IOP_ASC)) == 0U &&
        ((length == APPLE_AUDIO_ASC_BAR_SIZE_M4 && admac_pa != APPLE_T8112_ADMAC_PA) ||
         admac_pa == APPLE_T8132_ADMAC_BASE_NS_PA ||
         admac_pa == APPLE_T6041_ADMAC_BASE_NS_PA)) {
        return APPLE_AUDIO_BAR_IOP_ASC;
    }

    /* 4. Legacy positional fallbacks (size-gated so ASC/ADMAC BARs never cross-bind) */
    if (mem_index == 1U &&
        length == APPLE_T8112_MCA_SWITCH_SIZE &&
        (assigned_mask & (1U << APPLE_AUDIO_BAR_MCA)) == 0U) {
        return APPLE_AUDIO_BAR_MCA;
    }
    if (mem_index == 2U &&
        length == 0x4000U &&
        (assigned_mask & (1U << APPLE_AUDIO_BAR_I2C1)) == 0U) {
        return APPLE_AUDIO_BAR_I2C1;
    }
    if (mem_index == 3U &&
        length == 0x4000U &&
        (assigned_mask & (1U << APPLE_AUDIO_BAR_I2C3)) == 0U) {
        return APPLE_AUDIO_BAR_I2C3;
    }
    if (mem_index == 4U &&
        length == APPLE_ADMAC_BAR_SIZE &&
        (assigned_mask & (1U << APPLE_AUDIO_BAR_AOP_ADMAC)) == 0U) {
        return APPLE_AUDIO_BAR_AOP_ADMAC;
    }
    if (mem_index == 5U &&
        (length == APPLE_T8112_MCA_SWITCH_DMA_SIZE || length == 0x10000U) &&
        (assigned_mask & (1U << APPLE_AUDIO_BAR_MCA_SWITCH)) == 0U) {
        return APPLE_AUDIO_BAR_MCA_SWITCH;
    }
    if (mem_index == 6U &&
        apple_audio_is_valid_iop_asc_bar(pa, length) &&
        (assigned_mask & (1U << APPLE_AUDIO_BAR_IOP_ASC)) == 0U) {
        return APPLE_AUDIO_BAR_IOP_ASC;
    }
    return APPLE_AUDIO_BAR_NONE;
}

static inline bool apple_audio_ascii_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    for (size_t i = 0U; haystack[i] != '\0'; ++i) {
        size_t j = 0U;
        while (needle[j] != '\0' && haystack[i + j] != '\0') {
            char a = haystack[i + j];
            char b = needle[j];
            if (a >= 'a' && a <= 'z') a = (char)(a - ('a' - 'A'));
            if (b >= 'a' && b <= 'z') b = (char)(b - ('a' - 'A'));
            if (a != b) {
                break;
            }
            j++;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

/* Select 6-speaker Mac16,13 (J715) vs 4-speaker T8132 from SPB count & SMBIOS strings. */
static inline apple_audio_soc_t apple_audio_select_t8132_profile(
    uint32_t spb_i2c_count,
    const char *smbios_product,
    const char *smbios_board,
    const char *smbios_sku) {
    if (spb_i2c_count >= 7U ||
        apple_audio_ascii_contains_ci(smbios_product, "Mac16,13") ||
        apple_audio_ascii_contains_ci(smbios_board, "J715") ||
        apple_audio_ascii_contains_ci(smbios_sku, "J715")) {
        return APPLE_SOC_T8132_J715;
    }
    return APPLE_SOC_T8132;
}

/* Read-only direct PASemi I2C probe to detect 6-speaker Mac16,13 (J715) when
 * DsdtT8132 provides direct i2c1/i2c3 BARs instead of SPB connections:
 *   - J715 places 6x SN012776 on i2c3 (0x38..0x3D, notably 0x3A & 0x3D absent on 4-spk)
 *     and CS42L84 (0x4B) uniquely on i2c1. */
static inline bool apple_audio_probe_t8132_j715_direct_i2c(
    const apple_mmio_ops_t *i2c1_mmio,
    const apple_mmio_ops_t *i2c3_mmio,
    void (*delay_us)(void *ctx, uint32_t us),
    void *delay_ctx) {
    if (i2c3_mmio && i2c3_mmio->read32 && i2c3_mmio->write32) {
        const uint8_t rev_reg = 0x7DU;
        uint8_t rev_3a = 0U;
        uint8_t rev_3d = 0U;
        if (apple_pasemi_i2c_xfer_read(i2c3_mmio, delay_us, delay_ctx,
                                       0x3AU, &rev_reg, 1U, &rev_3a) == APPLE_AUD_OK &&
            rev_3a != 0x00U && rev_3a != 0xFFU &&
            apple_pasemi_i2c_xfer_read(i2c3_mmio, delay_us, delay_ctx,
                                       0x3DU, &rev_reg, 1U, &rev_3d) == APPLE_AUD_OK &&
            rev_3d != 0x00U && rev_3d != 0xFFU) {
            return true;
        }
    }
    if (i2c1_mmio && i2c1_mmio->read32 && i2c1_mmio->write32) {
        const uint8_t reg16_ab[2] = { 0x00U, 0x00U };
        const uint8_t reg16_cd[2] = { 0x00U, 0x01U };
        uint8_t ab = 0U;
        uint8_t cd = 0U;
        if (apple_pasemi_i2c_xfer_read(i2c1_mmio, delay_us, delay_ctx,
                                       0x4BU, reg16_ab, 2U, &ab) == APPLE_AUD_OK &&
            ab == 0x42U &&
            apple_pasemi_i2c_xfer_read(i2c1_mmio, delay_us, delay_ctx,
                                       0x4BU, reg16_cd, 2U, &cd) == APPLE_AUD_OK &&
            cd == 0xA8U) {
            return true;
        }
        const uint8_t reg8_hi = 0x00U;
        const uint8_t reg8_lo = 0x01U;
        uint8_t hi = 0U;
        uint8_t lo = 0U;
        if (apple_pasemi_i2c_xfer_read(i2c1_mmio, delay_us, delay_ctx,
                                       0x4BU, &reg8_hi, 1U, &hi) == APPLE_AUD_OK &&
            hi == 0x42U &&
            apple_pasemi_i2c_xfer_read(i2c1_mmio, delay_us, delay_ctx,
                                       0x4BU, &reg8_lo, 1U, &lo) == APPLE_AUD_OK &&
            (lo == 0x84U || lo == 0x83U)) {
            return true;
        }
    }
    return false;
}

/* ==========================================================================
 * Inline Freestanding Memory Helper (avoids libc memset dependency)
 * ========================================================================== */
static inline void apple_aud_memzero(void *dst, size_t len) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AUDIO_HAL_H_ */
