/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Multi-Channel Audio (MCA) Cluster & TDM Serializer/Deserializer
 *
 * Freestanding C11 core driver supporting:
 *   - Sample rates: 48 kHz and 96 kHz
 *   - Formats: 24-bit (in 32-bit container) and 32-bit PCM
 *   - Multi-SoC TDM speaker & I2S headphone/mic routing:
 *       * M4 Max Mac16,5 (T6041): 6-ch TDM speaker array (2L woofers + L tweeter,
 *         2R woofers + R tweeter) + 2-ch I2S TX/RX for CS42L84
 *       * M2 Air J413 (T8112): 4-ch TDM speaker array (L woofer + L tweeter,
 *         R woofer + R tweeter) + 2-ch I2S TX/RX for CS42L84
 *       * M2 Air J415 (T8112): 6-ch TDM speaker array (2L woofers + L tweeter,
 *         2R woofers + R tweeter) + 2-ch I2S TX/RX for CS42L84
 */

#ifndef APPLE_MCA_H_
#define APPLE_MCA_H_

#include "apple_audio_hal.h"
#include "apple_audio_iop.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Apple MCA Register Map (Verified against upstream Linux sound/soc/apple/mca.c)
 *   - Cluster BAR (BAR1 @ 0x238400000, size 0x18000): 6 clusters, stride 0x4000
 *   - DMA Adapter BAR (BAR5 @ 0x238300000, size 0x30000): 6 adapters, stride 0x8000
 * ========================================================================== */
#define MCA_CLUSTER_STRIDE             0x4000U
#define MCA_MAX_CLUSTERS               6U

/* Cluster-relative clock & syncgen registers (inside McaBar @ 0x238400000) */
#define MCA_STATUS                     0x0000U
#define MCA_STATUS_MCLK_EN             (1U << 0)

#define MCA_MCLK_CONF                  0x0004U
#define MCA_MCLK_CONF_DIV_SHIFT        8U
#define MCA_MCLK_CONF_DIV_MASK         (0x0FU << MCA_MCLK_CONF_DIV_SHIFT)

#define MCA_SYNCGEN_STATUS             0x0100U
#define MCA_SYNCGEN_STATUS_EN          (1U << 0)

#define MCA_SYNCGEN_MCLK_SEL           0x0104U
#define MCA_SYNCGEN_HI_TICKS           0x0108U /* REG_SYNCGEN_HI_PERIOD (BCLKs - 1) */
#define MCA_SYNCGEN_LO_TICKS           0x010CU /* REG_SYNCGEN_LO_PERIOD (BCLKs - 1) */

/* Cluster-relative SERDES blocks:
 *   RXA @ +0x0200, TXA @ +0x0300, RXB @ +0x0400, TXB @ +0x0500
 */
#define MCA_CLUSTER_RXA_OFF            0x0200U
#define MCA_CLUSTER_TXA_OFF            0x0300U

#define MCA_SERDES_STATUS_EN           (1U << 0)
#define MCA_SERDES_STATUS_RST          (1U << 1)
#define MCA_SERDES_DIR_EN              MCA_SERDES_STATUS_EN
#define MCA_SERDES_DIR_RST             MCA_SERDES_STATUS_RST

/* SERDES_CONF bitfields (real Apple Silicon MCA hardware layout) */
#define MCA_SERDES_CONF_NCHANS_MASK    0x0000000FU
#define MCA_SERDES_CONF_WIDTH_MASK     0x000001F0U
#define MCA_SERDES_CONF_WIDTH_16BIT    0x00000040U
#define MCA_SERDES_CONF_WIDTH_24BIT    0x000000C0U
#define MCA_SERDES_CONF_WIDTH_32BIT    0x00000100U
#define MCA_SERDES_CONF_BCLK_POL       (1U << 10) /* 0x0400 */
#define MCA_SERDES_CONF_LSB_FIRST      (1U << 11) /* 0x0800 */
#define MCA_SERDES_CONF_UNK1           (1U << 12) /* 0x1000 */
#define MCA_SERDES_CONF_UNK2           (1U << 13) /* 0x2000 */
#define MCA_SERDES_CONF_UNK3           (1U << 14) /* 0x4000 */
#define MCA_SERDES_CONF_SYNC_SEL_SHIFT 16U        /* GENMASK(18, 16) = fe_cl + 1 */
#define MCA_SERDES_CONF_SYNC_SEL_MASK  (0x07U << MCA_SERDES_CONF_SYNC_SEL_SHIFT)

/* RXA SERDES unit (+0x0200) */
#define MCA_RXA_STATUS                 (MCA_CLUSTER_RXA_OFF + 0x00U) /* 0x0200 */
#define MCA_RXA_CONF                   (MCA_CLUSTER_RXA_OFF + 0x08U) /* 0x0208 */
#define MCA_RXA_BITSTART               (MCA_CLUSTER_RXA_OFF + 0x0CU) /* 0x020C */
#define MCA_RXA_SLOTMASK               (MCA_CLUSTER_RXA_OFF + 0x10U) /* 0x0210 */

/* TXA SERDES unit (+0x0300) */
#define MCA_TXA_STATUS                 (MCA_CLUSTER_TXA_OFF + 0x00U) /* 0x0300 */
#define MCA_TXA_CONF                   (MCA_CLUSTER_TXA_OFF + 0x04U) /* 0x0304 */
#define MCA_TXA_BITSTART               (MCA_CLUSTER_TXA_OFF + 0x08U) /* 0x0308 */
#define MCA_TXA_SLOTMASK               (MCA_CLUSTER_TXA_OFF + 0x0CU) /* 0x030C */

/* Per-cluster Port Routing Registers (INSIDE McaBar @ cl * 0x4000 + 0x0600) */
#define MCA_PORT_ENABLES               0x0600U
#define MCA_PORT_ENABLES_CLOCKS        (3U << 1) /* GENMASK(2, 1) = 0x06 */
#define MCA_PORT_ENABLES_TX_DATA       (1U << 3) /* BIT(3) = 0x08 */
#define MCA_PORT_ENABLES_RX_DATA       (1U << 4) /* BIT(4) = 0x10 */
#define MCA_PORT_CLOCK_SEL             0x0604U   /* GENMASK(11, 8) = (fe_cl + 1) << 8 */
#define MCA_PORT_CLOCK_SEL_SHIFT       8U
#define MCA_PORT_DATA_SEL              0x0608U   /* PORT_DATA_SEL_TXA(fe_cl) = 1 << (fe_cl * 2) */
#define MCA_PORT_DATA_SEL_TXA(cl)      (1U << ((cl) * 2U))

/* Dedicated MCA DMA Adapter BAR (BAR5 @ 0x238300000, stride 0x8000 per cluster)
 * Exact upstream Linux sound/soc/apple/mca.c layout:
 *   - [4:0]   TX_LSB_PAD  (32 - width: 0 for 32-bit, 8 for 24-bit)
 *   - [6:5]   TX_NCHANS   (0x2 per upstream Linux mca.c)
 *   - [12:8]  RX_MSB_PAD  (32 - width)
 *   - [14:13] RX_NCHANS   (0x2 per upstream Linux mca.c)
 *   - [22:20] NCHANS      (min(channels, 4) -> 4 for 4-ch J413 speakers = 0x00404040)
 */
#define MCA_DMA_ADAPTER_STRIDE          0x8000U
#define MCA_DMA_ADAPTER_A(cl)           ((cl) * MCA_DMA_ADAPTER_STRIDE)
#define MCA_DMA_ADAPTER_TX_LSB_PAD_MASK 0x0000001FU
#define MCA_DMA_ADAPTER_TX_NCHANS_SHIFT 5U  /* GENMASK(6, 5) = 0x2 */
#define MCA_DMA_ADAPTER_RX_MSB_PAD_SHIFT 8U /* GENMASK(12, 8) */
#define MCA_DMA_ADAPTER_RX_NCHANS_SHIFT 13U /* GENMASK(14, 13) = 0x2 */
#define MCA_DMA_ADAPTER_NCHANS_SHIFT    20U /* GENMASK(22, 20) = min(ch, 4) */

/* Cluster roles */
#define MCA_CLUSTER_SPEAKER            0U
#define MCA_CLUSTER_DMIC               1U
#define MCA_CLUSTER_HEADPHONE          2U

typedef enum {
    MCA_RATE_48000 = 48000U,
    MCA_RATE_96000 = 96000U
} apple_mca_rate_t;

typedef enum {
    MCA_FMT_S24_LE = 24U,
    MCA_FMT_S32_LE = 32U
} apple_mca_fmt_t;

typedef enum {
    MCA_MODE_TDM_SPEAKER   = 0,
    MCA_MODE_I2S_HEADPHONE = 1,
    MCA_MODE_PDM_DMIC      = 2
} apple_mca_mode_t;

typedef struct {
    uint32_t         cluster_id;
    uint32_t         port_id;
    apple_mca_mode_t mode;
    apple_mca_rate_t sample_rate;
    apple_mca_fmt_t  sample_fmt;
    uint32_t         slot_count;    /* Total TDM/I2S frame slots (e.g. 2, 4, 6, 8) */
    uint32_t         slot_width;    /* Bits per slot (always 32 for 24/32-bit PCM) */
    uint32_t         tx_slot_mask;  /* Active TX slot bitmask (0x3F for 6ch, 0x0F for 4ch, 0x03 for I2S) */
    uint32_t         rx_slot_mask;  /* Active RX slot bitmask (0x03 for headset mic / IV-sense) */
    uint32_t         bclk_hz;       /* Computed bit clock frequency */
    uint32_t         hi_ticks;      /* Computed SYNCGEN HI ticks */
    uint32_t         lo_ticks;      /* Computed SYNCGEN LO ticks */
    uint32_t         dma_adapter_val; /* Cached BAR5 DMA adapter register value */
    bool             configured;
    bool             tx_running;
    bool             rx_running;
} apple_mca_cluster_t;

typedef struct {
    apple_audio_soc_t   soc;
    apple_mmio_ops_t    mmio;           /* Cluster control BAR (0x238400000, 0x18000) */
    apple_mmio_ops_t    switch_mmio;    /* Optional dedicated MCA switch/DMA BAR5 (0x238300000) */
    bool                has_switch_mmio;
    bool                iop_audio_mode; /* M4 iop-audio-controller: no AP mca-switch MMIO BAR */
    bool                el2_aop_audio;  /* M4 EL2 AOPAudioService owns TDM/I2S clocks (+0x5C) */
    apple_audio_iop_t   *iop;           /* RTKit/IPC backend when iop_audio_mode is active */
    uint32_t            mclk_parent_hz; /* NCO / reference parent clock (e.g. 49152000 Hz) */
    uint32_t            speaker_channels; /* 6 for Mac16,5/T6040, 4 for J413/T8132 */
    apple_mca_cluster_t clusters[MCA_MAX_CLUSTERS];
} apple_mca_t;

/* Initialize MCA controller for target SoC (Mac16,5 6-ch or J413 4-ch) */
apple_aud_status_t apple_mca_init(apple_mca_t *mca,
                                  apple_audio_soc_t soc,
                                  const apple_mmio_ops_t *mmio,
                                  uint32_t mclk_parent_hz);

/* Initialize virtual/topology MCA state for M4 iop-audio-controller mode (no McaBar MMIO) */
apple_aud_status_t apple_mca_init_iop_audio(apple_mca_t *mca,
                                            apple_audio_soc_t soc);

/* Initialize virtual/topology MCA state for M4 EL2 AOPAudioService mode (AOP owns TDM clocks) */
apple_aud_status_t apple_mca_init_el2_aop_audio(apple_mca_t *mca,
                                                apple_audio_soc_t soc);

/* Bind RTKit/IPC client for M4 iop-audio-controller stream open/format/start/stop */
apple_aud_status_t apple_mca_bind_iop(apple_mca_t *mca,
                                      apple_audio_iop_t *iop);

/* Bind optional dedicated MCA switch/DMA BAR (BAR5 @ 0x238300000) so port routing
 * registers write directly to the hardware switch aperture instead of fallback offset.
 */
apple_aud_status_t apple_mca_set_switch_mmio(apple_mca_t *mca,
                                             const apple_mmio_ops_t *switch_mmio);

/* Configure speaker TDM cluster automatically for the active SoC topology:
 *   - T6041 Mac16,5 -> 6 active slots (mask 0x3F: L-W1, L-W2, L-TW, R-W1, R-W2, R-TW)
 *   - T8112 J413    -> 4 active slots (mask 0x0F: L-W, L-TW, R-W, R-TW)
 */
apple_aud_status_t apple_mca_configure_speakers(apple_mca_t *mca,
                                                apple_mca_rate_t rate,
                                                apple_mca_fmt_t fmt);

/* Configure stereo I2S cluster for Cirrus Logic CS42L84/CS42L83 headphone/mic codec */
apple_aud_status_t apple_mca_configure_headphone(apple_mca_t *mca,
                                                 apple_mca_rate_t rate,
                                                 apple_mca_fmt_t fmt,
                                                 bool enable_rx_mic);

/* Configure built-in MacBook digital microphone array (DMIC) capture cluster */
apple_aud_status_t apple_mca_configure_dmic(apple_mca_t *mca,
                                            apple_mca_rate_t rate,
                                            apple_mca_fmt_t fmt,
                                            uint32_t num_mics);

/* Start / stop TX or RX stream on an MCA cluster.
 * For exact real-silicon ADMAC synchronization (upstream mca_fe_early_trigger +
 * mca_fe_trigger), call:
 *   1. apple_mca_prepare_tx()        (clocks + port muxes + SERDES SYNC_SEL 0->7->RST->0->cl+1)
 *   2. apple_admac_start()           (arm DMA descriptors & start ADMAC TX)
 *   3. apple_mca_enable_tx_serdes()  (enable TXA SERDES_STATUS_EN)
 * apple_mca_start_tx() runs steps 1 + 3 combined for standalone callers.
 */
apple_aud_status_t apple_mca_prepare_tx(apple_mca_t *mca, uint32_t cluster_id);
apple_aud_status_t apple_mca_enable_tx_serdes(apple_mca_t *mca, uint32_t cluster_id);
apple_aud_status_t apple_mca_start_tx(apple_mca_t *mca, uint32_t cluster_id);
apple_aud_status_t apple_mca_stop_tx(apple_mca_t *mca, uint32_t cluster_id);
apple_aud_status_t apple_mca_start_rx(apple_mca_t *mca, uint32_t cluster_id);
apple_aud_status_t apple_mca_stop_rx(apple_mca_t *mca, uint32_t cluster_id);

/* Cleanly stop all clusters, gate clocks, and reset SERDES (D0Exit/ReleaseHardware) */
apple_aud_status_t apple_mca_shutdown(apple_mca_t *mca);

/* Query speaker TDM slot-to-role mapping for the configured SoC */
uint32_t apple_mca_get_speaker_topology(apple_audio_soc_t soc,
                                        apple_amp_board_desc_t *out_descs,
                                        uint32_t max_descs);

/* Select T8112 MacBook Air board profile by speaker count (4 -> J413 13", 6 -> J415 15") */
apple_audio_soc_t apple_mca_select_t8112_board(uint32_t speaker_count);

/* Select T8132 M4 MacBook Air board profile by speaker count (4 -> 13", 6 -> Mac16,13 J715 15") */
apple_audio_soc_t apple_mca_select_t8132_board(uint32_t speaker_count);

/* Pure-integer frame-rate calculator: returns exact LRCK/FSYNC Hz = bclk_hz / (hi_ticks + lo_ticks) */
uint32_t apple_mca_compute_frame_rate_hz(uint32_t bclk_hz,
                                         uint32_t hi_ticks,
                                         uint32_t lo_ticks);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_MCA_H_ */
