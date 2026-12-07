/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_isp_fw.h - Freestanding Apple ISP Firmware & Sensor Calibration Loader
 *
 * Parses and validates:
 *   1. Apple ISP firmware blobs (isp-fw.bin):
 *        - Apple IM4P (ASN.1 DER SEQUENCE "IM4P")
 *        - 64-bit ARM64 Mach-O (MH_MAGIC_64 = 0xFEEDFACF)
 *        - Raw Apple ISP firmware container ("AISF")
 *   2. Per-sensor CISP calibration / setfile TLV blobs:
 *        - isp-setfile-j413.bin (Apple M2 Air / T8112)
 *        - isp-setfile-j616.bin (Apple M4 Max / T6041)
 *        - isp-setfile-j313.bin / j414 / j416 / j613 (other Apple Silicon Macs)
 *      Extracts sensor resolution, lens shading, AWB calibration gains, and
 *      black-level offsets from CISP TLV records.
 *   3. Integrity verification: freestanding IEEE 802.3 CRC32 and FIPS 180-4 SHA-256.
 *   4. Graceful non-fatal diagnostic state machine (missing/corrupt blobs NEVER fault).
 *
 * Freestanding C11: zero libc dependencies, zero floating-point operations.
 */

#ifndef APPLE_ISP_FW_H_
#define APPLE_ISP_FW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_isp_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Firmware / Calibration Limits & Constants
 * ========================================================================== */

#define APPLE_ISP_FW_MAX_BYTES         (16u * 1024u * 1024u) /* 16 MiB cap */
#define APPLE_ISP_SETFILE_MAX_BYTES    (4u * 1024u * 1024u)  /* 4 MiB cap */
#define APPLE_ISP_SHA256_BYTES         32u

/* Container Magic Numbers (Little-Endian) */
#define APPLE_ISP_MACHO64_MAGIC        0xFEEDFACFu
#define APPLE_ISP_MACHO_CPU_ARM64      0x0100000Cu
#define APPLE_ISP_MACHO_CPU_ARM64_32   0x0200000Cu

#define APPLE_ISP_RAW_FW_MAGIC         0x46534941u /* "AISF" */
#define APPLE_ISP_RAW_FW_VERSION       1u
#define APPLE_ISP_RAW_FW_FLAG_SHA256   (1u << 0)
#define APPLE_ISP_RAW_FW_FLAG_CRC32    (1u << 1)

#define APPLE_ISP_SETFILE_MAGIC        0x50534943u /* "CISP" */
#define APPLE_ISP_SETFILE_VERSION      1u
#define APPLE_ISP_SETFILE_FLAG_SHA256  (1u << 0)
#define APPLE_ISP_SETFILE_FLAG_CRC32   (1u << 1)

/* CISP Calibration TLV Tags (Little-Endian FourCC) */
#define APPLE_ISP_TLV_SENSOR_INFO      0x52534E53u /* "SNSR" */
#define APPLE_ISP_TLV_LENS_SHADING     0x3043534Cu /* "LSC0" */
#define APPLE_ISP_TLV_AWB_CAL          0x30425741u /* "AWB0" */
#define APPLE_ISP_TLV_BLACK_LEVEL      0x304B4C42u /* "BLK0" */

#define APPLE_ISP_TLV_MAX_RECORDS      256u

/* ==========================================================================
 * On-Disk Binary Headers (Fixed 64-byte Headers)
 * ========================================================================== */

typedef struct apple_isp_raw_fw_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t soc_id;
    uint32_t fw_gen;
    uint32_t header_size;
    uint32_t payload_size;
    uint32_t flags;
    uint32_t payload_crc32;
    uint8_t  payload_sha256[APPLE_ISP_SHA256_BYTES];
} apple_isp_raw_fw_hdr_t;

typedef struct apple_isp_setfile_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t soc_id;
    uint32_t header_size;
    uint32_t tlv_bytes;
    uint32_t tlv_count;
    uint32_t flags;
    uint32_t payload_crc32;
    uint8_t  payload_sha256[APPLE_ISP_SHA256_BYTES];
} apple_isp_setfile_hdr_t;

typedef struct apple_isp_tlv_hdr {
    uint32_t tag;
    uint32_t length;
} apple_isp_tlv_hdr_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(_MSC_VER)
_Static_assert(sizeof(apple_isp_raw_fw_hdr_t) == 64u,
               "apple_isp_raw_fw_hdr_t must be 64 bytes");
_Static_assert(sizeof(apple_isp_setfile_hdr_t) == 64u,
               "apple_isp_setfile_hdr_t must be 64 bytes");
_Static_assert(sizeof(apple_isp_tlv_hdr_t) == 8u,
               "apple_isp_tlv_hdr_t must be 8 bytes");
#else
typedef char apple_isp_raw_fw_hdr_size_assert[
    (sizeof(apple_isp_raw_fw_hdr_t) == 64u) ? 1 : -1];
typedef char apple_isp_setfile_hdr_size_assert[
    (sizeof(apple_isp_setfile_hdr_t) == 64u) ? 1 : -1];
typedef char apple_isp_tlv_hdr_size_assert[
    (sizeof(apple_isp_tlv_hdr_t) == 8u) ? 1 : -1];
#endif

/* ==========================================================================
 * Diagnostic States, Firmware Metadata & Sensor Calibration
 * ========================================================================== */

typedef enum apple_isp_fw_state {
    APPLE_ISP_FW_MISSING       = 0u, /* Firmware blob missing (non-fatal) */
    APPLE_ISP_FW_INVALID       = 1u, /* Firmware blob corrupt / bad hash (non-fatal) */
    APPLE_ISP_FW_LOADED_NO_CAL = 2u, /* Firmware valid, setfile/cal missing or invalid */
    APPLE_ISP_FW_READY         = 3u  /* Firmware + per-sensor calibration validated */
} apple_isp_fw_state_t;

typedef enum apple_isp_fw_format {
    APPLE_ISP_FW_FMT_NONE    = 0u,
    APPLE_ISP_FW_FMT_IM4P    = 1u,
    APPLE_ISP_FW_FMT_MACHO64 = 2u,
    APPLE_ISP_FW_FMT_RAW     = 3u,
    APPLE_ISP_FW_FMT_PREBOOT = 4u /* Pre-loaded & booted in RAM by iBoot/EL2 */
} apple_isp_fw_format_t;

typedef struct apple_isp_fw_info {
    apple_isp_fw_format_t format;
    uint32_t              total_size;
    uint32_t              payload_offset;
    uint32_t              payload_size;
    uint32_t              soc_id;
    uint32_t              fw_gen;
    uint32_t              payload_crc32;
    uint8_t               payload_sha256[APPLE_ISP_SHA256_BYTES];
    char                  im4p_type[8];
    char                  im4p_desc[32];
} apple_isp_fw_info_t;

typedef struct apple_isp_lens_shading {
    bool     present;
    uint16_t grid_width;
    uint16_t grid_height;
    uint16_t center_x_q8;        /* Optical center X (fixed-point Q8.8) */
    uint16_t center_y_q8;        /* Optical center Y (fixed-point Q8.8) */
    uint16_t corner_gain_q8[4];  /* TL, TR, BL, BR gains in Q8.8 (256 = 1.0x) */
    uint16_t radial_poly_q8[4];  /* Radial falloff polynomial coefficients in Q8.8 */
} apple_isp_lens_shading_t;

typedef struct apple_isp_awb_cal {
    bool     present;
    uint16_t gain_r_q12;         /* Red channel gain in Q4.12 (4096 = 1.0x) */
    uint16_t gain_gr_q12;        /* Green-Red channel gain in Q4.12 */
    uint16_t gain_gb_q12;        /* Green-Blue channel gain in Q4.12 */
    uint16_t gain_b_q12;         /* Blue channel gain in Q4.12 */
    uint32_t ref_temp_kelvin;    /* Reference illuminant temperature (K) */
    int16_t  ccm_q10[9];         /* 3x3 Color Correction Matrix in Q6.10 (1024 = 1.0) */
} apple_isp_awb_cal_t;

typedef struct apple_isp_black_level {
    bool     present;
    uint32_t offset_r;
    uint32_t offset_gr;
    uint32_t offset_gb;
    uint32_t offset_b;
    uint32_t pedestal_max;
} apple_isp_black_level_t;

typedef struct apple_isp_sensor_cal {
    bool                     valid;
    bool                     has_sensor_info;
    uint32_t                 soc_id;
    uint32_t                 native_width;
    uint32_t                 native_height;
    uint32_t                 max_fps;
    uint32_t                 bit_depth;
    uint32_t                 bayer_order;
    uint32_t                 tlv_count;
    uint32_t                 unknown_tlv_count;
    char                     board_id[16];
    apple_isp_lens_shading_t lens_shading;
    apple_isp_awb_cal_t      awb;
    apple_isp_black_level_t  black_level;
} apple_isp_sensor_cal_t;

typedef struct apple_isp_fw_diag {
    apple_isp_fw_state_t   state;
    bool                   fw_present;
    bool                   fw_valid;
    apple_isp_status_t     fw_status;
    apple_isp_fw_info_t    fw_info;

    bool                   cal_present;
    bool                   cal_valid;
    apple_isp_status_t     cal_status;
    uint32_t               cal_size;
    uint32_t               cal_crc32;
    uint8_t                cal_sha256[APPLE_ISP_SHA256_BYTES];
    apple_isp_sensor_cal_t cal;
} apple_isp_fw_diag_t;

/* ==========================================================================
 * Public Freestanding API
 * ========================================================================== */

/* Integrity primitives (zero libc, zero FPU) */
uint32_t apple_isp_crc32(const uint8_t *data, size_t len);
void apple_isp_sha256(const uint8_t *data, size_t len, uint8_t digest_out[APPLE_ISP_SHA256_BYTES]);

/* Firmware / setfile naming helpers */
const char *apple_isp_fw_filename(void);
const char *apple_isp_setfile_filename(apple_isp_soc_id_t soc_id);
const char *apple_isp_fw_state_name(apple_isp_fw_state_t state);

/* Default safe neutral calibration (used when setfile is absent/invalid) */
void apple_isp_sensor_cal_default(const apple_isp_soc_profile_t *prof,
                                  apple_isp_sensor_cal_t *cal_out);

/* Individual blob parsers/validators */
apple_isp_status_t apple_isp_fw_parse_firmware(const uint8_t *data,
                                               size_t len,
                                               apple_isp_soc_id_t expected_soc,
                                               apple_isp_fw_info_t *info_out);

apple_isp_status_t apple_isp_fw_parse_setfile(const uint8_t *data,
                                              size_t len,
                                              apple_isp_soc_id_t expected_soc,
                                              apple_isp_sensor_cal_t *cal_out,
                                              uint32_t *crc32_out,
                                              uint8_t sha256_out[APPLE_ISP_SHA256_BYTES]);

/* Full graceful non-fatal evaluator (never faults on NULL / empty / corrupt blobs) */
apple_isp_fw_state_t apple_isp_fw_evaluate(const apple_isp_soc_profile_t *prof,
                                           const uint8_t *fw_data,
                                           size_t fw_len,
                                           const uint8_t *cal_data,
                                           size_t cal_len,
                                           apple_isp_fw_diag_t *diag_out);

/* Apply live EL2/iBoot hardware probe state when disk isp-fw.bin is absent */
apple_isp_fw_state_t apple_isp_fw_apply_preboot_probe(const apple_isp_soc_profile_t *prof,
                                                      const apple_isp_hw_probe_t *probe,
                                                      apple_isp_fw_diag_t *diag);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ISP_FW_H_ */
