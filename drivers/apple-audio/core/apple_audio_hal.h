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
 *   - M4 (T8132): 4x TI SN012776/TAS5770L speakers + CS42L84 (i2c2 0x4B),
 *     iop-audio-controller (no AP mca-switch).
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
    return apple_audio_soc_is_t8112(soc) ? APPLE_T8112_ADMAC_HP_TX_CH : 2U;
}

static inline uint32_t apple_admac_headset_rx_ch_for_soc(apple_audio_soc_t soc) {
    return apple_audio_soc_is_t8112(soc) ? APPLE_T8112_ADMAC_HS_RX_CH : 2U;
}

#define APPLE_T6040_ADMAC_BASE_NS_PA   0x513800000ULL
#define APPLE_T6040_ADMAC_BASE_NS_SIZE 0x34000ULL
#define APPLE_T6040_ADMAC_BASE_NS_IRQ  754U
#define APPLE_T6040_ADMAC_LEAP_NS_PA   0x513300000ULL
#define APPLE_T6040_ADMAC_LEAP_NS_SIZE 0x34000ULL
#define APPLE_T6040_ADMAC_LEAP_NS_IRQ  757U

#define APPLE_T8112_ADMAC_AOP_PA       0x24A980000ULL
#define APPLE_T8112_ADMAC_AOP_SIZE     0x34000ULL
#define APPLE_T8112_ADMAC_AOP_IRQ      359U /* admac-aop-audio AIC2 IRQ (3-mic array) */
#define APPLE_T8112_ADMAC_AOP_IRQ_IDX  2U   /* AP-visible IRQ output line on admac-aop-audio */
#define APPLE_T8112_ADMAC_AOP_RX_CH    0U   /* Logical RX ch 0 -> hw_ch = 1 (dmas = <&admac_aop 1>) */

/* Parameterized AOP / LEAP 3-Mic & secondary ADMAC descriptor */
typedef struct {
    uint64_t aop_admac_pa;   /* admac-aop-audio (T8112) or admac-leap-ns (T6040/T6041); 0 if absent */
    uint32_t aop_admac_size; /* MMIO aperture length (0x34000) */
    uint32_t aop_admac_irq;  /* AIC2/AIC3 IRQ (359 on T8112, 757 on T6040/T6041, 0 if via iop-audio) */
    uint32_t aop_irq_idx;    /* ADMAC output IRQ line index (2 on T8112, 0 on T6040/T6041) */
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
    } else {
        /* T8132 uses iop-audio-controller lp-mic-device; never hardcode T8112 0x24A980000/359 */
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
#define APPLE_PASEMI_STA_XFER_ENDED    (1U << 27)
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
