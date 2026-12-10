/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Audio DMA Controller (ADMAC) — Freestanding C11 Core Driver
 *
 * Supports Apple Silicon ADMAC (`admac,t604x` / `admac,t8112`):
 *   - 16 KiB-aligned cyclic PCM ring buffers (DMA-safe on Apple 16 KiB pages)
 *   - TX_DESC_RING / RX_DESC_RING hardware descriptor submission (4-slot FIFO)
 *   - Hardware pointer & residue tracking across wrap boundaries
 *   - Interrupt mask / status / acknowledge & report ring draining
 */

#ifndef APPLE_ADMAC_H_
#define APPLE_ADMAC_H_

#include "apple_audio_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * ADMAC Register Offsets (Real Apple Silicon ADMAC hardware layout)
 *
 * Hardware channel numbering (matches Asahi Linux drivers/dma/apple-admac.c):
 *   - Even hw_ch = TX (0, 2, 4, ...)
 *   - Odd  hw_ch = RX (1, 3, 5, ...)
 *   - Logical ch (0..11) + dir -> hw_ch = (dir == TX) ? (ch * 2) : (ch * 2 + 1)
 *   - Specifically, admac-aop-audio hw_ch 1 (dmas = <&admac_aop 1>) is
 *     dir = ADMAC_DIR_RX, ch = 0 (RX0).
 * ========================================================================== */
#define ADMAC_TX_EN                 0x0000U /* REG_TX_START: bit (1 << ch) */
#define ADMAC_TX_EN_CLR             0x0004U /* REG_TX_STOP:  bit (1 << ch) */
#define ADMAC_RX_EN                 0x0008U /* REG_RX_START: bit (1 << ch) */
#define ADMAC_RX_EN_CLR             0x000CU /* REG_RX_STOP:  bit (1 << ch) */
#define ADMAC_CTL                   0x0010U /* Global controller CTL (T8132/M4: 0x18080001) */
#define ADMAC_T8132_CTL_VAL         0x18080001U

/* M3/M4 (t8122/t603x/t8132/t604x) ADMAC DMA fabric enable registers (required before
 * descriptor submission on admac-base-ns and admac-leap-ns, matching Asahi apple-admac). */
#define ADMAC_M3_CTRL0              0x0028U
#define ADMAC_M3_CTRL1              0x002CU
#define ADMAC_M3_CTRL_ENABLE        0x00200000U

/* Per-IRQ-output interrupt summary registers (idx = 0..3) */
#define ADMAC_TX_INTSTATE(idx)      (0x0030U + ((idx) * 4U))
#define ADMAC_RX_INTSTATE(idx)      (0x0040U + ((idx) * 4U))
#define ADMAC_GLOBAL_INTSTATE(idx)  (0x0050U + ((idx) * 4U))
#define ADMAC_TX_SRAM_SIZE          0x0094U
#define ADMAC_RX_SRAM_SIZE          0x0098U

/* Per-hardware-channel control block:
 *   Legacy (M1/M2/M3): interleaved TX/RX at 0x8000 + hw_ch * 0x200
 *     TX0 (hw_ch=0) -> 0x8000, RX0 (hw_ch=1) -> 0x8200, TX1 (hw_ch=2) -> 0x8400, ...
 *   Evolved (M4 / T8132 / T604x): separate TX (0x8000 + ch*0x200) and RX (0xC000 + ch*0x200) banks
 *     TX0 -> 0x8000, TX1 -> 0x8200, TX2 -> 0x8400, ...
 *     RX0 -> 0xC000, RX1 -> 0xC200, RX2 -> 0xC400, ...
 */
#define ADMAC_HW_CH(dir, ch)        (((dir) == ADMAC_DIR_TX) ? ((ch) * 2U) : (((ch) * 2U) + 1U))
#define ADMAC_CHAN_BASE_OFF         0x8000U
#define ADMAC_CHAN_RX_BASE_EVOLVED  0xC000U
#define ADMAC_CHAN_STRIDE           0x0200U
#define ADMAC_CHAN_BASE(hw_ch)      (ADMAC_CHAN_BASE_OFF + ((hw_ch) * ADMAC_CHAN_STRIDE))
#define ADMAC_CHAN_BASE_EVOLVED(hw_ch) \
    ((((hw_ch) & 1U) ? ADMAC_CHAN_RX_BASE_EVOLVED : ADMAC_CHAN_BASE_OFF) + (((hw_ch) / 2U) * ADMAC_CHAN_STRIDE))

#define ADMAC_CHAN_CTL              0x0000U
#define ADMAC_CHAN_CTL_RESET_RINGS  (1U << 0)
#define ADMAC_CHAN_CONFIG           0x0004U
#define ADMAC_CHAN_BURST            0x0030U
#define ADMAC_CHAN_ENABLE           0x00A0U
#define ADMAC_CHAN_ENABLE_MEMORY    (1U << 0)
#define ADMAC_CHAN_ENABLE_PERIPHERAL (1U << 1)
#define ADMAC_T8132_CHAN_CONFIG_VAL 0x029B0000U
#define ADMAC_T8132_CHAN_BURST_VAL  0x00000302U

/* Per-channel interrupt status & mask (indexed by IRQ output idx = 0..3) */
#define ADMAC_CHAN_INTSTATUS_OFF(idx)        (0x0010U + ((idx) * 4U))
#define ADMAC_CHAN_INTMASK_OFF(idx)          (0x0020U + ((idx) * 4U))
#define ADMAC_REG_CHAN_INTSTATUS(hw_ch, idx) (ADMAC_CHAN_BASE(hw_ch) + ADMAC_CHAN_INTSTATUS_OFF(idx))
#define ADMAC_REG_CHAN_INTMASK(hw_ch, idx)   (ADMAC_CHAN_BASE(hw_ch) + ADMAC_CHAN_INTMASK_OFF(idx))

#define ADMAC_STATUS_DESC_DONE      (1U << 0)
#define ADMAC_STATUS_ERR            (1U << 6)

#define ADMAC_CHAN_BUS_WIDTH        0x0040U
#define ADMAC_CHAN_SRAM_CARVEOUT    0x0050U /* [31:16]=size_bytes, [15:0]=offset_bytes */
#define ADMAC_CHAN_FIFOCTL          0x0054U /* [31:16]=limit, [15:0]=threshold */
#define ADMAC_CHAN_RESIDUE          0x0064U
#define ADMAC_CHAN_DESC_RING        0x0070U
#define ADMAC_CHAN_REPORT_RING      0x0074U

/* Ring status bits in ADMAC_CHAN_DESC_RING / ADMAC_CHAN_REPORT_RING */
#define ADMAC_RING_WRITE_PTR_MASK   0x0003U
#define ADMAC_RING_READ_PTR_SHIFT   4U
#define ADMAC_RING_READ_PTR_MASK    (0x0003U << ADMAC_RING_READ_PTR_SHIFT)
#define ADMAC_RING_EMPTY            (1U << 8)
#define ADMAC_RING_FULL             (1U << 9)
#define ADMAC_RING_OF_ERR           (1U << 10)

/* Descriptor FIFO write & Report FIFO read apertures (4x 32-bit words each):
 *   REG_DESC_WRITE(hw_ch)  = 0x10000 + (hw_ch / 2) * 4 + (hw_ch & 1) * 0x4000
 *   REG_REPORT_READ(hw_ch) = 0x10100 + (hw_ch / 2) * 4 + (hw_ch & 1) * 0x4000
 *   TX0 (hw_ch=0): DESC=0x10000, REPORT=0x10100
 *   RX0 (hw_ch=1): DESC=0x14000, REPORT=0x14100
 */
#define ADMAC_DESC_WRITE(hw_ch)     (0x10000U + (((hw_ch) / 2U) * 4U) + (((hw_ch) & 1U) * 0x4000U))
#define ADMAC_REPORT_READ(hw_ch)    (0x10100U + (((hw_ch) / 2U) * 4U) + (((hw_ch) & 1U) * 0x4000U))
#define ADMAC_TX_DESC_WRITE(ch)     ADMAC_DESC_WRITE(ADMAC_HW_CH(ADMAC_DIR_TX, (ch)))
#define ADMAC_RX_DESC_WRITE(ch)     ADMAC_DESC_WRITE(ADMAC_HW_CH(ADMAC_DIR_RX, (ch)))
#define ADMAC_TX_REPORT_READ(ch)    ADMAC_REPORT_READ(ADMAC_HW_CH(ADMAC_DIR_TX, (ch)))
#define ADMAC_RX_REPORT_READ(ch)    ADMAC_REPORT_READ(ADMAC_HW_CH(ADMAC_DIR_RX, (ch)))

/* Descriptor flags word (word 3 of 4-word descriptor) */
#define ADMAC_DESC_FLAG_NOTIFY      (1U << 16)
#define ADMAC_DESC_FLAG_ID_MASK     0xFFFFU

/* Real Apple Silicon ADMAC BUS_WIDTH register encoding:
 *   bits [3:0] = word size (0=8-bit, 1=16-bit, 2=32-bit)
 *   bits [7:4] = frame size (0=1 word, 0x10=2 words, 0x20=4 words)
 */
#define ADMAC_BUS_WIDTH_WORD_MASK      0x0000000FU
#define ADMAC_BUS_WIDTH_FRAME_MASK     0x000000F0U
#define ADMAC_BUS_WIDTH_8BIT           0x00000000U
#define ADMAC_BUS_WIDTH_16BIT          0x00000001U
#define ADMAC_BUS_WIDTH_32BIT          0x00000002U
#define ADMAC_BUS_WIDTH_FRAME_1_WORD   0x00000000U
#define ADMAC_BUS_WIDTH_FRAME_2_WORDS  0x00000010U
#define ADMAC_BUS_WIDTH_FRAME_4_WORDS  0x00000020U

/* Apple AOP 3-mic audio DMA presets (admac-aop-audio RX0 -> hw_ch 1) */
#define ADMAC_AOP_BUS_WIDTH_32X4    (ADMAC_BUS_WIDTH_FRAME_4_WORDS | ADMAC_BUS_WIDTH_32BIT) /* 0x22 */
#define ADMAC_AOP_SRAM_CARVEOUT     ((2048U << 16) | 0U)   /* 2048-byte carveout at offset 0 */
#define ADMAC_AOP_FIFOCTL           ((0xC0U << 16) | 0x60U)/* Watermark hi=0xC0, lo=0x60 */

#define ADMAC_MAX_CHANNELS          12U
#define ADMAC_HW_RING_DEPTH         4U

typedef enum {
    ADMAC_DIR_TX = 0,
    ADMAC_DIR_RX = 1
} apple_admac_dir_t;

static inline uint32_t apple_admac_chan_base_for_soc(apple_audio_soc_t soc,
                                                     apple_admac_dir_t dir,
                                                     uint32_t ch) {
    uint32_t hw_ch = ADMAC_HW_CH(dir, ch);
    return apple_audio_soc_is_m4(soc) ? ADMAC_CHAN_BASE_EVOLVED(hw_ch)
                                      : ADMAC_CHAN_BASE(hw_ch);
}

typedef struct {
    uint32_t          ch_index;       /* Hardware channel index (0..11) */
    apple_admac_dir_t dir;            /* TX (playback) or RX (capture) */
    uint64_t          buf_iova;       /* 16 KiB-aligned cyclic PCM DMA IOVA */
    uint32_t          buf_size;       /* Total cyclic buffer bytes (multiple of 16 KiB & period_size) */
    uint32_t          period_size;    /* Bytes per descriptor / interrupt period */
    uint32_t          word_bits;      /* 16 or 32 bits per sample slot */
    uint32_t          frame_words;    /* Words per TDM/I2S frame (e.g. 2, 4, 6) */
    uint32_t          bus_width_raw;  /* Programmed ADMAC_CHAN_BUS_WIDTH register value */
    uint32_t          sram_carveout;  /* Programmed ADMAC_CHAN_SRAM_CARVEOUT value (if set) */
    uint32_t          fifoctl;        /* Programmed ADMAC_CHAN_FIFOCTL value (if set) */

    /* Runtime state */
    bool              configured;
    bool              running;
    uint32_t          submitted_offset; /* Byte offset of next period to submit [0..buf_size) */
    uint32_t          completed_offset; /* Byte offset of last completed period [0..buf_size) */
    uint32_t          active_desc_size; /* Size of currently executing descriptor */
    uint32_t          in_flight;        /* Descriptors currently queued in HW (0..4) */
    uint16_t          next_desc_id;     /* Monotonic descriptor sequence tag */
    uint64_t          total_bytes_completed;
    uint32_t          xrun_count;
    uint32_t          irq_count;
} apple_admac_chan_t;

typedef struct {
    apple_audio_soc_t  soc;
    apple_mmio_ops_t   mmio;
    uint32_t           irq_index;     /* Output IRQ line index (default 0) */
    uint32_t           num_channels;
    apple_admac_chan_t tx[ADMAC_MAX_CHANNELS];
    apple_admac_chan_t rx[ADMAC_MAX_CHANNELS];
} apple_admac_t;

/* Initialize controller state (resets masks, binds MMIO ops) */
apple_aud_status_t apple_admac_init(apple_admac_t *admac,
                                    apple_audio_soc_t soc,
                                    const apple_mmio_ops_t *mmio,
                                    uint32_t irq_index);

/* Configure a TX or RX cyclic PCM ring channel (enforces 16 KiB alignment) */
apple_aud_status_t apple_admac_configure_cyclic(apple_admac_t *admac,
                                                apple_admac_dir_t dir,
                                                uint32_t ch,
                                                uint64_t buf_iova,
                                                uint32_t buf_size,
                                                uint32_t period_size,
                                                uint32_t word_bits,
                                                uint32_t frame_words);

/* Configure admac-aop-audio RX channel (e.g. ch 1 for built-in 3-mic FLOAT_LE array)
 * with explicit BUS_WIDTH=0x22, SRAM_CARVEOUT=(2048<<16)|0, FIFOCTL=(0xC0<<16)|0x60.
 */
apple_aud_status_t apple_admac_configure_aop_rx(apple_admac_t *admac,
                                                uint32_t ch,
                                                uint64_t buf_iova,
                                                uint32_t buf_size,
                                                uint32_t period_size);

/* Submit next period descriptor from the cyclic buffer into HW DESC_RING */
apple_aud_status_t apple_admac_submit_next(apple_admac_t *admac,
                                           apple_admac_dir_t dir,
                                           uint32_t ch);

/* Prefill up to hardware FIFO depth (max 4 descriptors) and enable channel */
apple_aud_status_t apple_admac_start(apple_admac_t *admac,
                                     apple_admac_dir_t dir,
                                     uint32_t ch);

/* Stop channel DMA and reset rings */
apple_aud_status_t apple_admac_stop(apple_admac_t *admac,
                                    apple_admac_dir_t dir,
                                    uint32_t ch);

/* Cleanly stop all TX/RX channels, mask all IRQs, and reset all HW rings (D0Exit/ReleaseHardware) */
apple_aud_status_t apple_admac_shutdown(apple_admac_t *admac);

/* Mask or unmask channel interrupt on controller irq_index */
apple_aud_status_t apple_admac_set_irq_mask(apple_admac_t *admac,
                                            apple_admac_dir_t dir,
                                            uint32_t ch,
                                            bool enable);

/* Handle ADMAC IRQ: acknowledges pending TX/RX channels, drains report ring,
 * refills cyclic descriptors, and writes bitmasks of serviced channels.
 */
apple_aud_status_t apple_admac_handle_irq(apple_admac_t *admac,
                                          uint32_t *tx_serviced_mask,
                                          uint32_t *rx_serviced_mask);

/* Query live hardware DMA byte position in the cyclic buffer [0..buf_size)
 * and remaining residue in the current period [0..period_size], using the
 * double-read REPORT_RING/RESIDUE protocol to eliminate wrap backwards jumps.
 */
apple_aud_status_t apple_admac_get_hw_pos(const apple_admac_t *admac,
                                          apple_admac_dir_t dir,
                                          uint32_t ch,
                                          uint32_t *pos_bytes_out,
                                          uint32_t *residue_bytes_out);

/* Query live monotonic total bytes transferred by ADMAC channel (completed +
 * pending REPORT_RING reports + active period elapsed via double-read residue).
 */
apple_aud_status_t apple_admac_get_total_bytes_live(const apple_admac_t *admac,
                                                    apple_admac_dir_t dir,
                                                    uint32_t ch,
                                                    uint64_t *total_bytes_out);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ADMAC_H_ */
