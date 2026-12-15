/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ave.h - Freestanding C11 Apple Video Encoder (AVE2) & JPEG (AJP) Core
 *
 * Implements:
 *   1. Apple AVE2 (H.264 / HEVC hardware encoder) Phase-1 control plane:
 *      - 7-domain PMGR DAG (`RMX1 -> VENC_SYS -> VENC_DMA -> PIPE4/5 -> ME0/1`)
 *      - DART-AVE (`dart,t8110` @ 0x0267030000, SID 0)
 *      - Pre-loaded firmware segment verification (`__TEXT;__DATA`) &
 *        ASC/AKF RTKit-class mailbox handshake (`reg[2] @ 0x0267050000`)
 *      - Strict NV12 / P010 64-byte stride & plane bounds validator
 *      - Integer-only (zero FPU) CBR / VBR / CQP rate-control parameter packer
 *      - Submission ring, 64-bit fence tracker, IRQ completion, watchdog reset
 *   2. Apple AJP (`jpeg0` + `jpeg1`, hw-type `e0008`) Dual Hardware JPEG Decoder:
 *      - PMGR `CMX -> JPG`, dual `dart-jpeg0/1` SID 0
 *      - Strict JPEG SOI/SOF0/SOS header parser & subsampling validator
 *      - Dual-unit round-robin dispatch & IRQ completion
 *
 * Freestanding C11: zero libc, zero FPU, zero bare static-assert keywords.
 */

#ifndef APPLE_AVE_H_
#define APPLE_AVE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_avd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. AVE2 ASC/AKF Mailbox & Core Hardware Registers
 * ========================================================================== */

/* ASC/AKF Mailbox block (`reg[2]` = 0x0267050000 on T8112) */
#define AVE_MBOX_CPU_CTRL           0x0044u
#define AVE_MBOX_CPU_CTRL_RUN       (1u << 4)
#define AVE_MBOX_A2I_CTRL           0x0800u
#define AVE_MBOX_I2A_CTRL           0x0804u
#define AVE_MBOX_A2I_SEND0          0x0808u
#define AVE_MBOX_A2I_SEND1          0x080Cu
#define AVE_MBOX_I2A_RECV0          0x0810u
#define AVE_MBOX_I2A_RECV1          0x0814u
#define AVE_MBOX_IRQ_STAT           0x0818u
#define AVE_MBOX_IRQ_CLEAR          0x081Cu

#define AVE_MBOX_FIFO_FULL          (1u << 16)
#define AVE_MBOX_FIFO_EMPTY         (1u << 17)

/* RTKit-class AVE2 management & encoder endpoint IDs & opcodes */
#define AVE_RTKIT_EP_MGMT           0x00u
#define AVE_RTKIT_EP_CRASHLOG       0x01u
#define AVE_RTKIT_EP_ENCODER        0x20u

#define AVE_RTKIT_MSG_HELLO         0x01u
#define AVE_RTKIT_MSG_HELLO_ACK     0x02u
#define AVE_RTKIT_MSG_EP_START      0x05u
#define AVE_RTKIT_MSG_EP_ACK        0x06u
#define AVE_RTKIT_MSG_ENC_SUBMIT    0x10u
#define AVE_RTKIT_MSG_ENC_DONE      0x11u
#define AVE_RTKIT_MSG_ENC_ERR       0x12u

/* AVE2 Core register offsets (`reg[0]` = 0x0267100000 on T8112) */
#define AVE_CORE_REG_VERSION        0x0000u
#define AVE_CORE_REG_STATUS         0x0004u
#define AVE_CORE_REG_SOFT_RESET     0x0008u
#define AVE_CORE_STATUS_READY       (1u << 0)
#define AVE_CORE_STATUS_BUSY        (1u << 1)
#define AVE_CORE_STATUS_FAULT       (1u << 2)

#define APPLE_AVE_RING_DEPTH        16u
#define APPLE_AVE_WATCHDOG_MS       2500u
#define APPLE_AVE_MAX_CONSEC_RESETS 5u
#define APPLE_AVE_POLL_MAX          10000u

/* ==========================================================================
 * 2. AVE2 Surface Validation, Rate-Control Pack & Firmware Segment Manifest
 * ========================================================================== */

typedef struct ave_fw_segment {
    uint64_t phys_addr;
    uint64_t iova_addr;
    uint64_t size_bytes;
} ave_fw_segment_t;

typedef struct ave_surface_desc {
    apple_media_pixfmt_t pixfmt;     /* NV12 or P010 */
    uint32_t             width;
    uint32_t             height;
    uint32_t             stride;     /* Must be 64-byte aligned */
    uint32_t             y_offset;
    uint32_t             uv_offset;
    uint64_t             iova_base;  /* Must be 16 KiB aligned */
    uint64_t             buffer_size;
} ave_surface_desc_t;

typedef struct ave_rc_params {
    apple_media_codec_t   codec;            /* H264 or HEVC */
    apple_media_rc_mode_t rc_mode;          /* CQP / CBR / VBR */
    uint32_t              width;
    uint32_t              height;
    uint32_t              fps_num;
    uint32_t              fps_den;
    uint32_t              target_bitrate_bps;
    uint32_t              max_bitrate_bps;
    uint32_t              qp_init;          /* 0..51 */
    uint32_t              qp_min;           /* 0..51 */
    uint32_t              qp_max;           /* 0..51 */
    uint32_t              gop_length;       /* 1..600 */
    uint32_t              b_frame_count;    /* 0..2 */
    uint32_t              profile_idc;
    uint32_t              level_idc;
    bool                  cabac_enable;
    bool                  low_latency;
    bool                  force_idr;
} ave_rc_params_t;

/* Packed 64-byte hardware rate-control / encode command descriptor */
#define AVE_CMD_MAGIC               0x41564532u /* "AVE2" */

typedef struct ave_enc_cmd_packet {
    uint32_t magic;                /* AVE_CMD_MAGIC */
    uint32_t codec_flags;          /* [7:0]=codec, [15:8]=rc_mode, [23:16]=profile, [31:24]=level */
    uint32_t dims_wh;              /* [15:0]=width, [31:16]=height */
    uint32_t stride_pixfmt;        /* [15:0]=stride, [23:16]=pixfmt, [31:24]=flags */
    uint32_t target_bitrate_bps;
    uint32_t max_bitrate_bps;
    uint32_t vbv_buffer_bits;      /* HRD / VBV buffer size in bits */
    uint32_t vbv_init_bits;        /* Initial VBV occupancy (75% of VBV) */
    uint32_t qp_pack;              /* [7:0]=init, [15:8]=min, [23:16]=max, [31:24]=b_frames */
    uint32_t gop_fps_pack;         /* [15:0]=gop_len, [31:16]=fps_rounded */
    uint64_t src_y_iova;
    uint64_t src_uv_iova;
    uint64_t dst_bs_iova;
    uint32_t dst_bs_capacity;
    uint32_t checksum;
} ave_enc_cmd_packet_t;

AMED_STATIC_ASSERT(sizeof(ave_enc_cmd_packet_t) == 72u, ave_enc_cmd_packet_72b);

typedef enum apple_ave_state {
    APPLE_AVE_STATE_OFF        = 0u,
    APPLE_AVE_STATE_POWERED    = 1u,
    APPLE_AVE_STATE_FW_BOOTING = 2u,
    APPLE_AVE_STATE_READY      = 3u,
    APPLE_AVE_STATE_RECOVERING = 4u,
    APPLE_AVE_STATE_FAULTED    = 5u
} apple_ave_state_t;

typedef struct apple_ave_ring_entry {
    bool                active;
    bool                completed;
    bool                failed;
    uint32_t            session_id;
    apple_media_codec_t codec;
    uint64_t            fence;
    uint64_t            submit_time_ms;
    uint32_t            encoded_bytes;
    uint32_t            picture_type; /* 1=IDR, 2=P, 3=B */
} apple_ave_ring_entry_t;

typedef struct apple_ave_engine {
    const apple_media_soc_profile_t *soc;
    apple_media_mmio_ops_t           mmio;
    apple_media_dart_t               dart;
    apple_ave_state_t                state;
    bool                             fw_verified;
    ave_fw_segment_t                 fw_text;
    ave_fw_segment_t                 fw_data;
    uint32_t                         head;
    uint32_t                         tail;
    uint32_t                         in_flight;
    uint64_t                         next_fence;
    uint64_t                         completed_fence;
    uint64_t                         last_failed_fence;
    uint32_t                         consec_resets;
    uint64_t                         frames_submitted;
    uint64_t                         frames_completed;
    uint64_t                         watchdog_resets;
    uint64_t                         irqs_serviced;
    uint32_t                         pending_irq_stat;
    uint32_t                         pending_rx_w0[APPLE_AVE_RING_DEPTH];
    uint32_t                         pending_rx_w1[APPLE_AVE_RING_DEPTH];
    uint32_t                         pending_rx_head;
    uint32_t                         pending_rx_tail;
    uint32_t                         pending_rx_count;
    apple_ave_ring_entry_t           ring[APPLE_AVE_RING_DEPTH];
} apple_ave_engine_t;

/* AVE2 public APIs */
uint32_t apple_ave_align_stride(uint32_t width, apple_media_pixfmt_t pixfmt);
apple_media_status_t apple_ave_calc_surface_layout(uint32_t width,
                                                   uint32_t height,
                                                   apple_media_pixfmt_t pixfmt,
                                                   uint32_t *out_stride,
                                                   uint32_t *out_uv_offset,
                                                   uint64_t *out_total_size);
apple_media_status_t apple_ave_validate_surface(const apple_media_soc_profile_t *soc,
                                                const ave_surface_desc_t *surf);
apple_media_status_t apple_ave_pack_enc_cmd(const apple_media_soc_profile_t *soc,
                                            const ave_surface_desc_t *surf,
                                            const ave_rc_params_t *rc,
                                            uint64_t dst_bs_iova,
                                            uint32_t dst_bs_capacity,
                                            ave_enc_cmd_packet_t *out_cmd);

apple_media_status_t apple_ave_init(apple_ave_engine_t *ave,
                                    const apple_media_soc_profile_t *soc,
                                    const apple_media_mmio_ops_t *mmio,
                                    uint64_t *dart_pte_table,
                                    size_t dart_pte_count,
                                    uint64_t dart_l1_pa);
apple_media_status_t apple_ave_set_preloaded_fw(apple_ave_engine_t *ave,
                                                const ave_fw_segment_t *text_seg,
                                                const ave_fw_segment_t *data_seg);
apple_media_status_t apple_ave_power_on_and_boot(apple_ave_engine_t *ave);
apple_media_status_t apple_ave_power_off(apple_ave_engine_t *ave);
apple_media_status_t apple_ave_submit_encode(apple_ave_engine_t *ave,
                                             uint32_t session_id,
                                             const ave_enc_cmd_packet_t *cmd,
                                             uint64_t now_ms,
                                             uint64_t *out_fence);
bool apple_ave_ack_irq(apple_ave_engine_t *ave);
apple_media_status_t apple_ave_handle_irq(apple_ave_engine_t *ave, uint32_t *out_completed);
apple_media_status_t apple_ave_check_fence(const apple_ave_engine_t *ave,
                                           uint64_t fence,
                                           bool *out_signaled,
                                           uint32_t *out_encoded_bytes);
apple_media_status_t apple_ave_watchdog_check(apple_ave_engine_t *ave, uint64_t now_ms);
apple_media_status_t apple_ave_recover(apple_ave_engine_t *ave);

/* ==========================================================================
 * 3. Apple AJP (`jpeg0` / `jpeg1`) Dual Hardware JPEG Decoder Control Plane
 * ========================================================================== */

/* AJP MMIO register map (`jpeg0` @ 0x0265000000, `jpeg1` @ 0x0265008000) */
#define AJP_REG_CTRL                0x0000u
#define AJP_REG_STATUS              0x0004u
#define AJP_REG_IRQ_STAT            0x0008u
#define AJP_REG_IRQ_MASK            0x000Cu
#define AJP_REG_SRC_IOVA_LO         0x0010u
#define AJP_REG_SRC_IOVA_HI         0x0014u
#define AJP_REG_SRC_LEN             0x0018u
#define AJP_REG_DST_Y_LO            0x0020u
#define AJP_REG_DST_Y_HI            0x0024u
#define AJP_REG_DST_UV_LO           0x0028u
#define AJP_REG_DST_UV_HI           0x002Cu
#define AJP_REG_DIMS_WH             0x0030u
#define AJP_REG_STRIDE_FMT          0x0034u
#define AJP_REG_DOORBELL            0x0038u

#define AJP_CTRL_ENABLE             (1u << 0)
#define AJP_CTRL_RESET              (1u << 1)
#define AJP_IRQ_DONE                (1u << 0)
#define AJP_IRQ_ERR                 (1u << 1)

typedef enum ajp_subsampling {
    AJP_SUBSAMPLE_UNKNOWN = 0u,
    AJP_SUBSAMPLE_400     = 1u, /* Grayscale */
    AJP_SUBSAMPLE_420     = 2u, /* 2x2 Y, 1x1 Cb/Cr */
    AJP_SUBSAMPLE_422     = 3u, /* 2x1 Y, 1x1 Cb/Cr */
    AJP_SUBSAMPLE_444     = 4u  /* 1x1 Y, 1x1 Cb/Cr */
} ajp_subsampling_t;

typedef struct ajp_jpeg_hdr {
    bool              valid;
    bool              progressive;
    uint8_t           precision;
    uint8_t           num_components;
    ajp_subsampling_t subsampling;
    uint16_t          width;
    uint16_t          height;
    uint32_t          sos_offset;
} ajp_jpeg_hdr_t;

typedef struct apple_ajp_unit_state {
    apple_media_dart_t dart;
    uint32_t           reg_bank;
    uint32_t           dart_bank;
    bool               busy;
    uint32_t           pending_irq_stat;
    uint64_t           active_fence;
    uint64_t           frames_completed;
} apple_ajp_unit_state_t;

typedef struct apple_ajp_engine {
    const apple_media_soc_profile_t *soc;
    apple_media_mmio_ops_t           mmio;
    bool                             powered;
    uint32_t                         unit_count;
    uint32_t                         rr_cursor;
    uint64_t                         next_fence;
    uint64_t                         completed_fence;
    uint64_t                         total_completed;
    uint64_t                         irqs_serviced;
    apple_ajp_unit_state_t           units[2];
} apple_ajp_engine_t;

apple_media_status_t apple_ajp_parse_jpeg_hdr(const uint8_t *buf,
                                              size_t len,
                                              ajp_jpeg_hdr_t *out_hdr);
apple_media_status_t apple_ajp_init(apple_ajp_engine_t *ajp,
                                    const apple_media_soc_profile_t *soc,
                                    const apple_media_mmio_ops_t *mmio,
                                    uint64_t *pte0, size_t pte0_count, uint64_t l1_pa0,
                                    uint64_t *pte1, size_t pte1_count, uint64_t l1_pa1);
apple_media_status_t apple_ajp_power_on(apple_ajp_engine_t *ajp);
apple_media_status_t apple_ajp_power_off(apple_ajp_engine_t *ajp);
apple_media_status_t apple_ajp_submit_decode(apple_ajp_engine_t *ajp,
                                             const ajp_jpeg_hdr_t *hdr,
                                             uint64_t src_iova,
                                             uint32_t src_len,
                                             uint64_t dst_y_iova,
                                             uint64_t dst_uv_iova,
                                             uint32_t dst_stride,
                                             uint32_t *out_unit_idx,
                                             uint64_t *out_fence);
bool apple_ajp_ack_and_mask_irq(apple_ajp_engine_t *ajp, uint32_t unit_idx);
apple_media_status_t apple_ajp_handle_irq(apple_ajp_engine_t *ajp,
                                          uint32_t unit_idx,
                                          bool *out_completed);
apple_media_status_t apple_ajp_check_fence(const apple_ajp_engine_t *ajp,
                                           uint64_t fence,
                                           bool *out_signaled);
apple_media_status_t apple_ajp_peek_next_unit(const apple_ajp_engine_t *ajp,
                                              uint32_t *out_unit_idx);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AVE_H_ */
