/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_avd.h - Freestanding C11 Apple Video Decoder (AVD) Core Engine
 *
 * Implements:
 *   1. Reusable DART-T8110 / DART-T8020 16 KiB IOMMU & Multi-SID IOVA Mapper
 *      (SID 0: AVD DMA, SID 1: PIODMA, SID 2: ADS/cmdbuf; 64-bit PA safe).
 *   2. Apple AVD register definitions (`piodma`, `code`, `sram`, `mbox`, `ctrl`)
 *      aligned with live Mac14,2 T8112 ADT & upstream Asahi Linux `apple-avd`.
 *   3. Strict bounds-checked Annex-B / RBSP bitstream parsers for:
 *      - H.264 / AVC (SPS, PPS, Slice Header)
 *      - HEVC / H.265 (VPS/SPS/PPS NAL scanner + SPS profile_tier_level & CTB)
 *      - VP9 (Uncompressed keyframe/inter header, Profile 0 & Profile 2)
 *   4. AVD CM3 instruction stream builders (`cm3_h264`, `cm3_h265`, `cm3_vp9`).
 *   5. Submission ring, monotonic 64-bit fence tracker, IRQ handler, and
 *      watchdog timeout self-healing recovery.
 *
 * Freestanding C11: zero libc, zero FPU, zero bare static-assert keywords.
 */

#ifndef APPLE_AVD_H_
#define APPLE_AVD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_media_soc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. Reusable Apple DART-T8110 / DART-T8020 16 KiB IOMMU Mapper
 * ========================================================================== */

#define AMED_DART_PAGE_SHIFT           14u
#define AMED_DART_PAGE_SIZE            (1u << AMED_DART_PAGE_SHIFT) /* 16384 */
#define AMED_DART_PAGE_MASK            ((uint64_t)AMED_DART_PAGE_SIZE - 1ULL)
#define AMED_DART_MAX_PA_BITS          44u /* 16 TB architectural T8110 PA[43:14] ceiling */
#define AMED_DART_TLB_POLL_MAX         10000u
#define AMED_DART_MAX_MAPPINGS         128u

/* Shared DART identification registers */
#define AMED_DART_PARAMS1              0x0000u
#define AMED_DART_PARAMS2              0x0004u
#define AMED_DART_T8110_PARAMS3        0x0008u
#define AMED_DART_T8110_PARAMS4        0x000Cu
#define AMED_DART_PARAMS1_PS_SHIFT     24u
#define AMED_DART_PARAMS1_PS_MASK      (0xFu << 24)
#define AMED_DART_PARAMS1_16K_PS       2u /* (4096 << 2) == 16384 */
#define AMED_DART_T8110_P3_PA_SHIFT    0u
#define AMED_DART_T8110_P3_VA_SHIFT    8u
#define AMED_DART_T8110_P3_MAJ_SHIFT   16u
#define AMED_DART_T8110_P4_SIDS_MASK   0x1FFu

/* DART-T8020 registers (M1) */
#define AMED_DART_T8020_TLB_OP         0x0020u
#define AMED_DART_T8020_TLB_OP_FLUSH   (1u << 20)
#define AMED_DART_T8020_TLB_OP_BUSY    (1u << 2)
#define AMED_DART_T8020_TLB_SIDMASK    0x0034u
#define AMED_DART_T8020_TCR_BASE       0x0100u
#define AMED_DART_T8020_TCR_XLAT_EN    (1u << 7)
#define AMED_DART_T8020_TTBR_BASE      0x0200u
#define AMED_DART_T8020_TTBR_STRIDE    16u
#define AMED_DART_T8020_TTBR_VALID     (1u << 31)

/* DART-T8110 registers (M2 / M4 — verified against live T8112 dart-avd/ave/jpeg) */
#define AMED_DART_T8110_ERROR          0x0100u
#define AMED_DART_T8110_ERROR_ADDR_LO  0x0170u
#define AMED_DART_T8110_ERROR_ADDR_HI  0x0174u
#define AMED_DART_T8110_TLB_OP         0x0080u
#define AMED_DART_T8110_TLB_FLUSH_ALL  (0u << 8)
#define AMED_DART_T8110_TLB_FLUSH_SID  (1u << 8)
#define AMED_DART_T8110_TLB_BUSY       (1u << 31)
#define AMED_DART_T8110_TLB_SID_MASK   0x00FFu
#define AMED_DART_T8110_PROTECT        0x0200u
#define AMED_DART_T8110_ENABLE_STREAMS 0x0C00u
#define AMED_DART_T8110_TCR_BASE       0x1000u
#define AMED_DART_T8110_TCR_XLAT_EN    (1u << 0)
#define AMED_DART_T8110_TTBR_BASE      0x1400u
#define AMED_DART_T8110_TTBR_VALID     (1u << 0)
#define AMED_DART_T8110_TTBR_SHIFT     2u

/* DART PTE flags (exact hardware T8020 DART1 & T8110 DART2 encodings) */
#define AMED_DART_PTE_VALID            0x3ULL /* T8020 VALID | SP_DIS */
#define AMED_DART_PROT_READ            (1u << 0)
#define AMED_DART_PROT_WRITE           (1u << 1)
#define AMED_DART_PROT_RW              (AMED_DART_PROT_READ | AMED_DART_PROT_WRITE)
#define AMED_DART_T8020_NO_WRITE       (1ULL << 7)
#define AMED_DART_T8020_NO_READ        (1ULL << 8)
#define AMED_DART_T8110_PTE_VALID      (1ULL << 0)
#define AMED_DART_T8110_PTE_NO_CACHE   (1ULL << 1)
#define AMED_DART_T8110_NO_WRITE       (1ULL << 2)
#define AMED_DART_T8110_NO_READ        (1ULL << 3)
#define AMED_DART_T8110_PADDR_SHIFT    4u
#define AMED_DART_T8110_PADDR_MASK     0x000000FFFFFFFC00ULL /* PA[43:14] in bits [39:10] */
#define AMED_DART_T8110_SUBPAGE_FULL   (0xFFFULL << 40)

typedef struct apple_media_dart_mapping {
    bool     in_use;
    uint32_t sid;
    uint64_t iova;
    uint64_t pa_first;
    uint64_t size;
    uint32_t page_count;
    uint32_t prot;
    bool     contiguous;
} apple_media_dart_mapping_t;

typedef struct apple_media_dart {
    apple_media_mmio_ops_t     mmio;
    uint32_t                   mmio_bank;
    apple_media_dart_ver_t     version;
    uint32_t                   sid_count;
    uint32_t                   enabled_sid_mask;
    uint32_t                   pa_bits;
    uint64_t                   iova_base;
    uint64_t                   iova_limit;
    uint64_t                  *pte_table;
    size_t                     pte_count;
    uint64_t                   l1_table_pa;
    bool                       initialized;
    apple_media_dart_mapping_t mappings[AMED_DART_MAX_MAPPINGS];
    uint32_t                   active_mappings;
    uint64_t                   mapped_bytes;
    uint64_t                   tlb_flushes;
} apple_media_dart_t;

bool apple_media_dart_validate_signature(apple_media_dart_ver_t ver,
                                         uint32_t p1, uint32_t p2,
                                         uint32_t p3, uint32_t p4);
uint64_t apple_media_dart_encode_pte(apple_media_dart_ver_t ver, uint64_t pa, uint32_t prot);
uint64_t apple_media_dart_decode_pte(apple_media_dart_ver_t ver, uint64_t pte);
uint32_t apple_media_dart_encode_ttbr(apple_media_dart_ver_t ver, uint64_t l1_pa);

apple_media_status_t apple_media_dart_init(apple_media_dart_t *dart,
                                           const apple_media_dart_desc_t *desc,
                                           const apple_media_mmio_ops_t *mmio,
                                           uint32_t mmio_bank,
                                           uint64_t *pte_table,
                                           size_t pte_count,
                                           uint64_t l1_table_pa);
apple_media_status_t apple_media_dart_enable_sid(apple_media_dart_t *dart, uint32_t sid);
apple_media_status_t apple_media_dart_flush_tlb(apple_media_dart_t *dart, uint32_t sid);
apple_media_status_t apple_media_dart_map(apple_media_dart_t *dart,
                                          uint32_t sid,
                                          uint64_t pa,
                                          uint64_t size,
                                          uint32_t prot,
                                          uint64_t *iova_out);
apple_media_status_t apple_media_dart_map_sg(apple_media_dart_t *dart,
                                             uint32_t sid,
                                             const uint64_t *page_pas,
                                             uint32_t page_count,
                                             uint32_t prot,
                                             uint64_t *iova_out);
apple_media_status_t apple_media_dart_unmap(apple_media_dart_t *dart, uint64_t iova);
apple_media_status_t apple_media_dart_translate(const apple_media_dart_t *dart,
                                                uint32_t sid,
                                                uint64_t iova,
                                                uint64_t *pa_out);

/* ==========================================================================
 * 2. Apple AVD Hardware Registers (`piodma`, `code`, `sram`, `mbox`, `ctrl`)
 * ========================================================================== */

/* PIODMA bank (+0x1070000) */
#define AVD_REG_PIODMA_CTRL            0x0000u
#define AVD_REG_PIODMA_STATUS          0x0004u
#define AVD_REG_PIODMA_IRQ_STAT        0x0008u
#define AVD_REG_PIODMA_IRQ_MASK        0x000Cu
#define AVD_REG_PIODMA_RING_LO         0x0010u
#define AVD_REG_PIODMA_RING_HI         0x0014u
#define AVD_REG_PIODMA_RING_LEN        0x0018u
#define AVD_REG_PIODMA_DOORBELL        0x001Cu
#define AVD_PIODMA_CTRL_ENABLE         (1u << 0)
#define AVD_PIODMA_CTRL_RESET          (1u << 1)
#define AVD_PIODMA_IRQ_DONE            (1u << 0)
#define AVD_PIODMA_IRQ_ERR             (1u << 1)

/* CM3 Mailbox bank (`mbox`: +0x10A0000 on T8112 / +0x1098000 on T8103) */
#define AVD_REG_MBOX_CTRL              0x0000u
#define AVD_REG_MBOX_IRQ_STAT          0x0004u
#define AVD_REG_MBOX_IRQ_CLEAR         0x0008u
#define AVD_REG_MBOX_IRQ_MASK          0x000Cu
#define AVD_REG_MBOX_TX_MSG0           0x0010u
#define AVD_REG_MBOX_TX_MSG1           0x0014u
#define AVD_REG_MBOX_DOORBELL          0x0018u
#define AVD_REG_MBOX_RX_MSG0           0x0020u
#define AVD_REG_MBOX_RX_MSG1           0x0024u
#define AVD_REG_MBOX_FLAG_STAT         0x0030u
#define AVD_REG_MBOX_FLAG_CLEAR        0x0034u

#define AVD_MBOX_CTRL_CM3_START        (1u << 0)
#define AVD_MBOX_CTRL_CM3_RESET        (1u << 1)
#define AVD_MBOX_IRQ_MBOX0             (1u << 0)
#define AVD_MBOX_IRQ_MBOX1             (1u << 1)
#define AVD_MBOX_IRQ_MBOX2             (1u << 2)
#define AVD_MBOX_IRQ_MBOX3             (1u << 3)
#define AVD_MBOX_IRQ_FLAG0             (1u << 4)
#define AVD_MBOX_IRQ_FLAG1             (1u << 5)
#define AVD_MBOX_IRQ_ALL               0x0000003Fu
#define AVD_MBOX_FLAG_DECODE_DONE      (1u << 0)
#define AVD_MBOX_FLAG_DECODE_ERR       (1u << 1)

/* AVD Main Control bank (`ctrl`: +0x1100000) */
#define AVD_REG_CTRL_CMD_FIFO          0x0000u /* Single-register sequential command pipe */
#define AVD_REG_CTRL_STATUS            0x0004u
#define AVD_REG_CTRL_RESET             0x0008u
#define AVD_REG_CTRL_VERSION           0x000Cu
#define AVD_REG_CTRL_FIFO_LEVEL        0x0010u
#define AVD_REG_CTRL_IRQ_STAT          0x0014u
#define AVD_REG_CTRL_IRQ_CLEAR         0x0018u

#define AVD_CTRL_STATUS_IDLE           (1u << 0)
#define AVD_CTRL_STATUS_BUSY           (1u << 1)
#define AVD_CTRL_STATUS_FIFO_FULL      (1u << 2)
#define AVD_CTRL_STATUS_FAULT          (1u << 3)
#define AVD_CTRL_RESET_SOFT            (1u << 0)

/* AVD SID assignments (matching live T8112 dart-avd mappers) */
#define AVD_DART_SID_MAIN              0u /* mapper-avd */
#define AVD_DART_SID_PIODMA            1u /* mapper-avd-piodma */
#define AVD_DART_SID_ADSBUF            2u /* mapper-avd-adsbuf */

/* ==========================================================================
 * 3. Bitstream Parser Types (H.264 / HEVC / VP9)
 * ========================================================================== */

#define AVD_MAX_NAL_UNITS              64u
#define AVD_CM3_MAX_INST_WORDS         128u
#define AVD_CM3_INST_MAGIC             0x41564431u /* "AVD1" */
#define AVD_CM3_INST_COMMIT_SENTINEL   0xEE00FFFFu

/* H.264 NAL unit types (ITU-T H.264 Table 7-1) */
#define AVD_H264_NAL_SLICE             1u
#define AVD_H264_NAL_IDR_SLICE         5u
#define AVD_H264_NAL_SEI               6u
#define AVD_H264_NAL_SPS               7u
#define AVD_H264_NAL_PPS               8u
#define AVD_H264_NAL_AUD               9u

/* HEVC NAL unit types (ITU-T H.265 Table 7-1) */
#define AVD_HEVC_NAL_TRAIL_N           0u
#define AVD_HEVC_NAL_TRAIL_R           1u
#define AVD_HEVC_NAL_IDR_W_RADL        19u
#define AVD_HEVC_NAL_IDR_N_LP          20u
#define AVD_HEVC_NAL_CRA_NUT           21u
#define AVD_HEVC_NAL_VPS               32u
#define AVD_HEVC_NAL_SPS               33u
#define AVD_HEVC_NAL_PPS               34u

typedef struct avd_nal_span {
    uint32_t offset;       /* Offset of NAL header byte (after start code) */
    uint32_t length;       /* Length of NAL unit bytes */
    uint8_t  nal_type;     /* H.264 nal_unit_type or HEVC nal_unit_type */
    uint8_t  nal_ref_idc;  /* H.264 nal_ref_idc or HEVC temporal_id */
    uint8_t  reserved[2];
} avd_nal_span_t;

typedef struct avd_h264_sps {
    bool     valid;
    uint8_t  profile_idc;
    uint8_t  constraint_flags;
    uint8_t  level_idc;
    uint8_t  sps_id;
    uint8_t  chroma_format_idc;
    uint8_t  bit_depth_luma;
    uint8_t  bit_depth_chroma;
    uint8_t  log2_max_frame_num;
    uint8_t  poc_type;
    uint8_t  log2_max_poc_lsb;
    uint8_t  max_num_ref_frames;
    uint8_t  frame_mbs_only;
    uint8_t  direct_8x8_inference;
    uint32_t mb_width;
    uint32_t mb_height;
    uint32_t width;        /* Cropped display width */
    uint32_t height;       /* Cropped display height */
} avd_h264_sps_t;

typedef struct avd_h264_pps {
    bool     valid;
    uint8_t  pps_id;
    uint8_t  sps_id;
    uint8_t  cabac_flag;
    uint8_t  bottom_field_pic_order_flag;
    uint8_t  num_ref_idx_l0_active;
    uint8_t  num_ref_idx_l1_active;
    uint8_t  weighted_pred_flag;
    uint8_t  weighted_bipred_idc;
    int8_t   pic_init_qp;
    int8_t   chroma_qp_index_offset;
    uint8_t  deblocking_filter_ctrl;
    uint8_t  constrained_intra_pred;
    uint8_t  transform_8x8_mode;
} avd_h264_pps_t;

typedef struct avd_h264_slice_hdr {
    bool     valid;
    bool     is_idr;
    uint32_t first_mb_in_slice;
    uint8_t  slice_type;   /* Normalized 0=P, 1=B, 2=I, 3=SP, 4=SI */
    uint8_t  pps_id;
    uint16_t frame_num;
    uint16_t idr_pic_id;
    uint16_t poc_lsb;
    int8_t   slice_qp_delta;
    uint8_t  nal_ref_idc;
} avd_h264_slice_hdr_t;

typedef struct avd_hevc_sps {
    bool     valid;
    uint8_t  vps_id;
    uint8_t  sps_id;
    uint8_t  max_sub_layers;
    uint8_t  general_profile_idc; /* 1 = Main, 2 = Main 10 */
    uint8_t  general_tier_flag;
    uint8_t  general_level_idc;
    uint8_t  chroma_format_idc;
    uint8_t  bit_depth_luma;      /* 8 or 10 */
    uint8_t  bit_depth_chroma;    /* 8 or 10 */
    uint8_t  log2_max_poc_lsb;
    uint8_t  ctb_size;            /* 16, 32, or 64 */
    uint32_t coded_width;
    uint32_t coded_height;
    uint32_t width;               /* Conformance-cropped width */
    uint32_t height;              /* Conformance-cropped height */
} avd_hevc_sps_t;

typedef struct avd_vp9_frame_hdr {
    bool     valid;
    uint8_t  profile;             /* 0 = 8-bit 4:2:0, 2 = 10/12-bit 4:2:0 */
    uint8_t  bit_depth;           /* 8, 10, or 12 */
    uint8_t  color_space;
    bool     show_existing_frame;
    uint8_t  frame_to_show_idx;
    bool     is_keyframe;
    bool     show_frame;
    bool     error_resilient;
    bool     intra_only;
    uint32_t width;
    uint32_t height;
    uint8_t  tile_cols_log2;
    uint8_t  tile_rows_log2;
} avd_vp9_frame_hdr_t;

/* Built AVD CM3 command-stream buffer (ready for single-register CTRL or ADS DMA) */
typedef struct avd_cm3_inst_stream {
    apple_media_codec_t codec;
    uint32_t            word_count;
    uint32_t            checksum;
    uint32_t            words[AVD_CM3_MAX_INST_WORDS];
} avd_cm3_inst_stream_t;

typedef struct avd_decode_job_io {
    uint64_t bitstream_iova;
    uint32_t bitstream_len;
    uint32_t output_stride;
    uint64_t output_y_iova;
    uint64_t output_uv_iova;
    uint64_t ads_scratch_iova;
    uint32_t ref_count;
    uint64_t ref_iovas[APPLE_MEDIA_MAX_DPB_REFS];
    bool     output_p010;
    uint16_t tile_cols;
    uint16_t tile_rows;
} avd_decode_job_io_t;

/* Bitstream parser & CM3 instruction builder APIs */
apple_media_status_t apple_avd_scan_annexb(const uint8_t *buf,
                                           size_t len,
                                           bool is_hevc,
                                           avd_nal_span_t *out_nals,
                                           uint32_t max_nals,
                                           uint32_t *out_count);
apple_media_status_t apple_avd_parse_h264_sps(const uint8_t *nal,
                                              size_t nal_len,
                                              avd_h264_sps_t *out_sps);
apple_media_status_t apple_avd_parse_h264_pps(const uint8_t *nal,
                                              size_t nal_len,
                                              uint8_t sps_chroma_format,
                                              avd_h264_pps_t *out_pps);
apple_media_status_t apple_avd_parse_h264_slice_hdr(const uint8_t *nal,
                                                    size_t nal_len,
                                                    const avd_h264_sps_t *sps,
                                                    const avd_h264_pps_t *pps,
                                                    avd_h264_slice_hdr_t *out_slice);
apple_media_status_t apple_avd_parse_hevc_sps(const uint8_t *nal,
                                              size_t nal_len,
                                              avd_hevc_sps_t *out_sps);
apple_media_status_t apple_avd_parse_vp9_hdr(const uint8_t *frame,
                                             size_t frame_len,
                                             avd_vp9_frame_hdr_t *out_hdr);

apple_media_status_t apple_avd_build_cm3_h264_inst(const avd_h264_sps_t *sps,
                                                   const avd_h264_pps_t *pps,
                                                   const avd_h264_slice_hdr_t *slice,
                                                   const avd_decode_job_io_t *io,
                                                   avd_cm3_inst_stream_t *out_inst);
apple_media_status_t apple_avd_build_cm3_h265_inst(const avd_hevc_sps_t *sps,
                                                   const avd_decode_job_io_t *io,
                                                   avd_cm3_inst_stream_t *out_inst);
apple_media_status_t apple_avd_build_cm3_vp9_inst(const avd_vp9_frame_hdr_t *hdr,
                                                  const avd_decode_job_io_t *io,
                                                  avd_cm3_inst_stream_t *out_inst);

/* ==========================================================================
 * 4. AVD Submission Ring, Fence Tracker & Watchdog Recovery
 * ========================================================================== */

#define APPLE_AVD_RING_DEPTH           32u
#define APPLE_AVD_WATCHDOG_TIMEOUT_MS  2000u
#define APPLE_AVD_MAX_CONSEC_RESETS    5u
#define APPLE_AVD_CTRL_POLL_MAX        10000u

typedef enum apple_avd_state {
    APPLE_AVD_STATE_OFF        = 0u,
    APPLE_AVD_STATE_POWERED    = 1u,
    APPLE_AVD_STATE_READY      = 2u,
    APPLE_AVD_STATE_RECOVERING = 3u,
    APPLE_AVD_STATE_FAULTED    = 4u
} apple_avd_state_t;

typedef struct apple_avd_ring_entry {
    bool                active;
    bool                completed;
    bool                failed;
    uint32_t            session_id;
    apple_media_codec_t codec;
    uint64_t            fence;
    uint64_t            submit_time_ms;
    uint32_t            inst_words;
    uint32_t            inst_checksum;
} apple_avd_ring_entry_t;

typedef struct apple_avd_engine {
    const apple_media_soc_profile_t *soc;
    apple_media_mmio_ops_t           mmio;
    apple_media_dart_t               dart;
    apple_avd_state_t                state;
    bool                             cm3_fw_loaded;
    uint32_t                         cm3_fw_bytes;
    uint32_t                         head;
    uint32_t                         tail;
    uint32_t                         in_flight;
    uint64_t                         next_fence;
    uint64_t                         completed_fence;
    uint32_t                         consec_resets;
    uint64_t                         frames_submitted;
    uint64_t                         frames_completed;
    uint64_t                         watchdog_resets;
    uint64_t                         irqs_serviced;
    apple_avd_ring_entry_t           ring[APPLE_AVD_RING_DEPTH];
} apple_avd_engine_t;

apple_media_status_t apple_avd_init(apple_avd_engine_t *avd,
                                    const apple_media_soc_profile_t *soc,
                                    const apple_media_mmio_ops_t *mmio,
                                    uint64_t *dart_pte_table,
                                    size_t dart_pte_count,
                                    uint64_t dart_l1_pa);
apple_media_status_t apple_avd_power_on(apple_avd_engine_t *avd);
apple_media_status_t apple_avd_power_off(apple_avd_engine_t *avd);
apple_media_status_t apple_avd_load_cm3_firmware(apple_avd_engine_t *avd,
                                                 const uint32_t *fw_words,
                                                 uint32_t word_count);
apple_media_status_t apple_avd_submit(apple_avd_engine_t *avd,
                                      uint32_t session_id,
                                      const avd_cm3_inst_stream_t *inst,
                                      uint64_t now_ms,
                                      uint64_t *out_fence);
apple_media_status_t apple_avd_handle_irq(apple_avd_engine_t *avd, uint32_t *out_completed);
apple_media_status_t apple_avd_check_fence(const apple_avd_engine_t *avd,
                                           uint64_t fence,
                                           bool *out_signaled);
apple_media_status_t apple_avd_watchdog_check(apple_avd_engine_t *avd, uint64_t now_ms);
apple_media_status_t apple_avd_recover(apple_avd_engine_t *avd);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AVD_H_ */
