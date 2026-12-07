/* SPDX-License-Identifier: MIT */
/*
 * ans_scsi.h - Portable freestanding SPC-4 / SBC-3 / NVMe-to-SCSI translation
 * helpers for AppleAns StorPort miniport and host unit tests.
 *
 * Freestanding C11: zero Windows/libc dependencies.
 */

#ifndef APPLE_ANS_SCSI_H_
#define APPLE_ANS_SCSI_H_

#include "ans_nvmmu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum serialized response buffer sizes */
#define ANS_SCSI_INQUIRY_STD_LEN     36u
#define ANS_SCSI_VPD_MAX_LEN         128u
#define ANS_SCSI_MODE_SENSE_MAX_LEN  64u
#define ANS_SCSI_READ_CAP10_LEN      8u
#define ANS_SCSI_READ_CAP16_LEN      32u
#define ANS_SCSI_REPORT_LUNS_MAX_LEN 16u

/* SCSI Sense Keys */
#define ANS_SENSE_NO_SENSE           0x00u
#define ANS_SENSE_NOT_READY          0x02u
#define ANS_SENSE_MEDIUM_ERROR       0x03u
#define ANS_SENSE_HARDWARE_ERROR     0x04u
#define ANS_SENSE_ILLEGAL_REQUEST    0x05u
#define ANS_SENSE_DATA_PROTECT       0x07u
#define ANS_SENSE_ABORTED_COMMAND    0x0bu

typedef struct ans_scsi_sense {
    uint8_t key;
    uint8_t asc;
    uint8_t ascq;
} ans_scsi_sense_t;

/* Big-endian wire helpers */
static inline uint16_t ans_get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t ans_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static inline uint64_t ans_get_be64(const uint8_t *p)
{
    return ((uint64_t)ans_get_be32(p) << 32) | (uint64_t)ans_get_be32(p + 4);
}

static inline void ans_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffu);
}

static inline void ans_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xffu);
}

static inline void ans_put_be64(uint8_t *p, uint64_t v)
{
    ans_put_be32(p, (uint32_t)(v >> 32));
    ans_put_be32(p + 4, (uint32_t)(v & 0xffffffffu));
}

/* Standard INQUIRY (EVPD=0) using real Apple model/firmware from Identify */
void ans_scsi_build_inquiry_std(const ans_ns_info_t *ns, uint8_t out[ANS_SCSI_INQUIRY_STD_LEN]);

/*
 * INQUIRY EVPD (Pages 0x00, 0x80, 0x83, 0xB0, 0xB1, 0xB2).
 * Returns true on supported page and sets *out_len; returns false on unknown page.
 */
bool ans_scsi_build_inquiry_vpd(const ans_ns_info_t *ns, uint8_t page_code,
                                uint8_t *out, size_t out_cap, size_t *out_len);

/*
 * MODE SENSE (6) / MODE SENSE (10) builder.
 * Supports Caching (0x08), Informational Exceptions (0x1C), and All Pages (0x3F),
 * with DPOFUA=1, optional 8-byte Block Descriptor (DBD), and PC=0/1/2.
 * Returns false and populates *sense_out on invalid page/subpage/PC.
 */
bool ans_scsi_build_mode_sense(const ans_ns_info_t *ns, bool is_ms10, bool dbd,
                               uint8_t pc, uint8_t page_code, uint8_t subpage,
                               uint8_t *out, size_t out_cap, size_t *out_len,
                               ans_scsi_sense_t *sense_out);

/* READ CAPACITY (10) & READ CAPACITY (16) (with LBPME=1 when DSM is supported) */
void ans_scsi_build_read_cap10(const ans_ns_info_t *ns, uint8_t out[ANS_SCSI_READ_CAP10_LEN]);
void ans_scsi_build_read_cap16(const ans_ns_info_t *ns, uint8_t out[ANS_SCSI_READ_CAP16_LEN]);

/* REPORT LUNS (1 LUN at LUN 0; honors SELECT REPORT 0/1/2) */
bool ans_scsi_build_report_luns(uint8_t select_report, uint8_t *out, size_t out_cap,
                                size_t *out_len);

/*
 * Parse SCSI UNMAP (0x42) parameter list into little-endian NVMe Dataset Management
 * (DSM) range definitions ready for DMA.
 * Returns true on valid list (*num_ranges_out may be 0 for valid no-op UNMAP).
 * Returns false and populates *sense_out on malformed list or LBA out of range.
 */
bool ans_scsi_parse_unmap(const ans_ns_info_t *ns,
                          const uint8_t *param, size_t param_len,
                          ans_nvme_dsm_range_t *ranges_out, uint32_t max_ranges,
                          uint32_t *num_ranges_out,
                          ans_scsi_sense_t *sense_out);

/* Map NVMe CQE status field (ans_cqe_status(cqe)) to SCSI Sense Key/ASC/ASCQ */
ans_scsi_sense_t ans_scsi_nvme_status_to_sense(uint16_t nvme_status);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANS_SCSI_H_ */
