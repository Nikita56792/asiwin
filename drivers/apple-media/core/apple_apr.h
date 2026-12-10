/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_apr.h - Freestanding C11 Apple ProRes Accelerator (APR) Core
 *
 * Implements:
 *   1. Clean-room SMPTE RDD 36 / Apple ProRes (`icpf`) frame header parser
 *      supporting ProRes 422 (Proxy/LT/422/HQ) and ProRes 4444/XQ.
 *   2. APR hardware lifecycle (`PMGR -> DART-T8110 -> APR CTRL`) across M2 & M4.
 *   3. Decode & encode submission state machine, 64-bit fence tracker, and IRQ
 *      completion handler (cleanly rejected on M1 T8103 where APR is absent).
 *
 * Freestanding C11: zero libc, zero FPU, zero bare static-assert keywords.
 */

#ifndef APPLE_APR_H_
#define APPLE_APR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_ave.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ProRes `icpf` frame container magic */
#define APR_FRAME_MAGIC            0x69637066u /* "icpf" big-endian */

/* ProRes chroma format codes */
#define APR_CHROMA_422             2u
#define APR_CHROMA_444             3u

/* ProRes profile selectors */
#define APR_PROFILE_422_PROXY      0u
#define APR_PROFILE_422_LT         1u
#define APR_PROFILE_422            2u
#define APR_PROFILE_422_HQ         3u
#define APR_PROFILE_4444           4u
#define APR_PROFILE_4444_XQ        5u

/* APR hardware MMIO registers (`apr0` @ 0x027D000000 on T8112, 0x0301000000 on T6041) */
#define APR_REG_CTRL               0x0000u
#define APR_REG_STATUS             0x0004u
#define APR_REG_IRQ_STAT           0x0008u
#define APR_REG_IRQ_MASK           0x000Cu
#define APR_REG_MODE               0x0010u
#define APR_REG_DIMS_WH            0x0014u
#define APR_REG_SRC_IOVA_LO        0x0020u
#define APR_REG_SRC_IOVA_HI        0x0024u
#define APR_REG_SRC_LEN            0x0028u
#define APR_REG_DST_Y_LO           0x0030u
#define APR_REG_DST_Y_HI           0x0034u
#define APR_REG_DST_UV_LO          0x0038u
#define APR_REG_DST_UV_HI          0x003Cu
#define APR_REG_STRIDE             0x0040u
#define APR_REG_DOORBELL           0x0044u
#define APR_REG_OUT_BYTES          0x0048u

#define APR_CTRL_ENABLE            (1u << 0)
#define APR_CTRL_RESET             (1u << 1)
#define APR_IRQ_DONE               (1u << 0)
#define APR_IRQ_ERR                (1u << 1)
#define APR_MODE_ENCODE            (1u << 0)
#define APR_MODE_CHROMA_444        (1u << 1)
#define APR_MODE_ALPHA             (1u << 2)
#define APR_MODE_PROFILE_SHIFT     8u

typedef struct apr_prores_hdr {
    bool     valid;
    uint32_t frame_size;
    uint16_t header_size;
    uint16_t version;
    uint32_t creator_id;
    uint16_t width;
    uint16_t height;
    uint8_t  chroma_format;   /* 2 = 4:2:2, 3 = 4:4:4 */
    uint8_t  interlace_mode;  /* 0 = progressive, 1 = TFF, 2 = BFF */
    uint8_t  alpha_type;      /* 0 = none, 1 = 8-bit, 2 = 16-bit */
    uint8_t  color_primaries;
    uint8_t  transfer_char;
    uint8_t  matrix_coeffs;
} apr_prores_hdr_t;

typedef struct apple_apr_engine {
    const apple_media_soc_profile_t *soc;
    apple_media_mmio_ops_t           mmio;
    apple_media_dart_t               dart;
    bool                             powered;
    bool                             busy;
    uint32_t                         pending_irq_stat;
    uint64_t                         next_fence;
    uint64_t                         active_fence;
    uint64_t                         completed_fence;
    uint32_t                         last_out_bytes;
    uint64_t                         frames_submitted;
    uint64_t                         frames_completed;
    uint64_t                         irqs_serviced;
} apple_apr_engine_t;

apple_media_status_t apple_apr_parse_frame_hdr(const uint8_t *buf,
                                               size_t len,
                                               apr_prores_hdr_t *out_hdr);
apple_media_status_t apple_apr_init(apple_apr_engine_t *apr,
                                    const apple_media_soc_profile_t *soc,
                                    const apple_media_mmio_ops_t *mmio,
                                    uint64_t *pte_table,
                                    size_t pte_count,
                                    uint64_t l1_pa);
apple_media_status_t apple_apr_power_on(apple_apr_engine_t *apr);
apple_media_status_t apple_apr_power_off(apple_apr_engine_t *apr);
apple_media_status_t apple_apr_submit_decode(apple_apr_engine_t *apr,
                                             const apr_prores_hdr_t *hdr,
                                             uint64_t src_iova,
                                             uint32_t src_len,
                                             uint64_t dst_y_iova,
                                             uint64_t dst_uv_iova,
                                             uint32_t dst_stride,
                                             uint64_t *out_fence);
apple_media_status_t apple_apr_submit_encode(apple_apr_engine_t *apr,
                                             uint32_t width,
                                             uint32_t height,
                                             apple_media_pixfmt_t pixfmt,
                                             uint32_t profile,
                                             uint64_t src_y_iova,
                                             uint64_t src_uv_iova,
                                             uint32_t src_stride,
                                             uint64_t dst_iova,
                                             uint32_t dst_max_bytes,
                                             uint64_t *out_fence);
bool apple_apr_ack_and_mask_irq(apple_apr_engine_t *apr);
apple_media_status_t apple_apr_handle_irq(apple_apr_engine_t *apr, bool *out_completed);
apple_media_status_t apple_apr_check_fence(const apple_apr_engine_t *apr,
                                           uint64_t fence,
                                           bool *out_signaled,
                                           uint32_t *out_bytes);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_APR_H_ */
