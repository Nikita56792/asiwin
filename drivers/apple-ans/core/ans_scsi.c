/* SPDX-License-Identifier: MIT */
/*
 * ans_scsi.c - Portable freestanding SPC-4 / SBC-3 / NVMe-to-SCSI translation
 * helpers for AppleAns.
 */

#include "ans_scsi.h"

static size_t scsi_strlen(const char *s, size_t max_len)
{
    if (!s) {
        return 0;
    }
    size_t n = 0;
    while (n < max_len && s[n] != '\0') {
        n++;
    }
    return n;
}

static void scsi_copy_padded(uint8_t *dst, size_t dst_len, const char *src, const char *fallback)
{
    const char *use = (src && src[0] != '\0') ? src : fallback;
    size_t slen = scsi_strlen(use, dst_len);
    for (size_t i = 0; i < dst_len; i++) {
        dst[i] = (i < slen) ? (uint8_t)use[i] : (uint8_t)' ';
    }
}

static size_t scsi_format_u32_dec(uint32_t v, char *dst, size_t cap)
{
    char tmp[12];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && n < sizeof(tmp));

    size_t out_n = (n < cap) ? n : cap;
    for (size_t i = 0; i < out_n; i++) {
        dst[i] = tmp[n - 1u - i];
    }
    return out_n;
}

void ans_scsi_build_inquiry_std(const ans_ns_info_t *ns, uint8_t out[ANS_SCSI_INQUIRY_STD_LEN])
{
    ans_memzero(out, ANS_SCSI_INQUIRY_STD_LEN);
    out[0] = 0x00u; /* Direct-access block device, peripheral qualifier 0 */
    out[1] = 0x00u; /* Non-removable */
    out[2] = 0x06u; /* SPC-4 */
    out[3] = 0x02u; /* Response data format 2 */
    out[4] = 31u;   /* Additional length (36 - 5) */
    out[7] = 0x02u; /* CmdQue */

    scsi_copy_padded(out + 8,  8u,  "APPLE", "APPLE");
    scsi_copy_padded(out + 16, 16u, ns ? ns->model : NULL,    "ANS2 NVMe SSD");
    scsi_copy_padded(out + 32, 4u,  ns ? ns->firmware : NULL, "1.0");
}

bool ans_scsi_build_inquiry_vpd(const ans_ns_info_t *ns, uint8_t page_code,
                                uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (!ns || !out || !out_len || out_cap < 8u) {
        return false;
    }
    *out_len = 0;

    switch (page_code) {
    case 0x00u: { /* Supported VPD Pages (ascending order per SPC-4) */
        static const uint8_t pages[] = { 0x00u, 0x80u, 0x83u, 0xb0u, 0xb1u, 0xb2u };
        size_t total = 4u + sizeof(pages);
        if (out_cap < total) {
            return false;
        }
        ans_memzero(out, total);
        out[0] = 0x00u;
        out[1] = 0x00u;
        ans_put_be16(out + 2, (uint16_t)sizeof(pages));
        ans_memcpy(out + 4, pages, sizeof(pages));
        *out_len = total;
        return true;
    }

    case 0x80u: { /* Unit Serial Number */
        const char *serial = (ns->serial[0] != '\0') ? ns->serial : "APPLE-ANS2-00000001";
        size_t slen = scsi_strlen(serial, 20u);
        size_t total = 4u + slen;
        if (out_cap < total) {
            return false;
        }
        ans_memzero(out, total);
        out[0] = 0x00u;
        out[1] = 0x80u;
        ans_put_be16(out + 2, (uint16_t)slen);
        ans_memcpy(out + 4, serial, slen);
        *out_len = total;
        return true;
    }

    case 0x83u: { /* Device Identification (T10 Vendor ID + optional NGUID/EUI-64) */
        const char *serial = (ns->serial[0] != '\0') ? ns->serial : "APPLE-ANS2-00000001";
        size_t slen = scsi_strlen(serial, 20u);

        char ns_suffix[16];
        ns_suffix[0] = '_';
        ns_suffix[1] = 'N';
        ns_suffix[2] = 'S';
        uint32_t nsid = (ns->nsid != 0u) ? ns->nsid : 1u;
        size_t suf_len = 3u + scsi_format_u32_dec(nsid, ns_suffix + 3, sizeof(ns_suffix) - 3u);

        size_t t10_payload = 8u + slen + suf_len;
        size_t t10_desc_len = 4u + t10_payload;

        size_t bin_desc_len = 0u;
        if (ns->has_nguid) {
            bin_desc_len = 4u + 16u;
        } else if (ns->has_eui64) {
            bin_desc_len = 4u + 8u;
        }

        size_t page_len = t10_desc_len + bin_desc_len;
        size_t total = 4u + page_len;
        if (out_cap < total) {
            return false;
        }

        ans_memzero(out, total);
        out[0] = 0x00u;
        out[1] = 0x83u;
        ans_put_be16(out + 2, (uint16_t)page_len);

        /* Descriptor 1: T10 Vendor ID Based (Code Set = ASCII, Association = LU, Type = 1) */
        uint8_t *d = out + 4;
        d[0] = 0x02u; /* Code Set = 2 (ASCII) */
        d[1] = 0x01u; /* Association = 0 (Logical Unit), Designator Type = 1 (T10 Vendor ID) */
        d[2] = 0x00u;
        d[3] = (uint8_t)t10_payload;
        scsi_copy_padded(d + 4, 8u, "APPLE", "APPLE");
        ans_memcpy(d + 12, serial, slen);
        ans_memcpy(d + 12 + slen, ns_suffix, suf_len);
        d += t10_desc_len;

        /* Descriptor 2: Binary EUI-64 (16-byte NGUID or 8-byte EUI-64) if present */
        if (ns->has_nguid) {
            d[0] = 0x01u; /* Code Set = 1 (Binary) */
            d[1] = 0x02u; /* Association = 0 (LU), Designator Type = 2 (EUI-64 16B) */
            d[2] = 0x00u;
            d[3] = 16u;
            ans_memcpy(d + 4, ns->nguid, 16u);
        } else if (ns->has_eui64) {
            d[0] = 0x01u; /* Code Set = 1 (Binary) */
            d[1] = 0x02u; /* Association = 0 (LU), Designator Type = 2 (EUI-64 8B) */
            d[2] = 0x00u;
            d[3] = 8u;
            ans_memcpy(d + 4, ns->eui64, 8u);
        }

        *out_len = total;
        return true;
    }

    case 0xb0u: { /* Block Limits (SBC-3) */
        const size_t total = 64u;
        if (out_cap < total) {
            return false;
        }
        ans_memzero(out, total);
        uint32_t blk_sz = (ns->block_size != 0u) ? ns->block_size : ANS_PRP_PAGE_SIZE;
        uint32_t max_xfer = (ns->max_transfer_bytes != 0u && ns->max_transfer_bytes <= ANS_MAX_TRANSFER)
                                ? ns->max_transfer_bytes
                                : ANS_MAX_TRANSFER;
        uint32_t max_blocks = max_xfer / blk_sz;
        if (max_blocks == 0u) {
            max_blocks = 1u;
        }

        out[0] = 0x00u;
        out[1] = 0xb0u;
        ans_put_be16(out + 2, 60u);
        ans_put_be16(out + 6, 1u);           /* Optimal transfer length granularity */
        ans_put_be32(out + 8, max_blocks);   /* Maximum transfer length */
        ans_put_be32(out + 12, max_blocks);  /* Optimal transfer length */
        if (ns->dsm_supported) {
            ans_put_be32(out + 20, 0xffffffffu);             /* Maximum UNMAP LBA count */
            ans_put_be32(out + 24, ANS_NVME_DSM_MAX_RANGES); /* Max UNMAP descriptors (256) */
            ans_put_be32(out + 28, 1u);                      /* Optimal UNMAP granularity */
        }
        *out_len = total;
        return true;
    }

    case 0xb1u: { /* Block Device Characteristics (SBC-3) */
        const size_t total = 64u;
        if (out_cap < total) {
            return false;
        }
        ans_memzero(out, total);
        out[0] = 0x00u;
        out[1] = 0xb1u;
        ans_put_be16(out + 2, 60u);
        ans_put_be16(out + 4, 0x0001u); /* Medium Rotation Rate = 0x0001: Non-rotating SSD */
        *out_len = total;
        return true;
    }

    case 0xb2u: { /* Logical Block Provisioning (SBC-3) */
        const size_t total = 8u;
        if (out_cap < total) {
            return false;
        }
        ans_memzero(out, total);
        out[0] = 0x00u;
        out[1] = 0xb2u;
        ans_put_be16(out + 2, 4u);
        out[4] = 0x00u; /* Threshold exponent */
        out[5] = ns->dsm_supported ? 0x80u : 0x00u; /* LBPU = 1 if UNMAP supported */
        out[6] = ns->dsm_supported ? 0x02u : 0x00u; /* Provisioning type */
        *out_len = total;
        return true;
    }

    default:
        return false;
    }
}

bool ans_scsi_build_mode_sense(const ans_ns_info_t *ns, bool is_ms10, bool dbd,
                               uint8_t pc, uint8_t page_code, uint8_t subpage,
                               uint8_t *out, size_t out_cap, size_t *out_len,
                               ans_scsi_sense_t *sense_out)
{
    if (!ns || !out || !out_len) {
        return false;
    }
    *out_len = 0;

    if (pc == 3u) {
        if (sense_out) {
            sense_out->key  = ANS_SENSE_ILLEGAL_REQUEST;
            sense_out->asc  = 0x39u; /* Saving parameters not supported */
            sense_out->ascq = 0x00u;
        }
        return false;
    }
    if (subpage != 0x00u && subpage != 0xffu) {
        if (sense_out) {
            sense_out->key  = ANS_SENSE_ILLEGAL_REQUEST;
            sense_out->asc  = 0x24u; /* Invalid field in CDB */
            sense_out->ascq = 0x00u;
        }
        return false;
    }

    bool include_cache = (page_code == 0x08u || page_code == 0x3fu);
    bool include_ie    = (page_code == 0x1cu || page_code == 0x3fu);
    if (!include_cache && !include_ie) {
        if (sense_out) {
            sense_out->key  = ANS_SENSE_ILLEGAL_REQUEST;
            sense_out->asc  = 0x24u; /* Invalid field in CDB */
            sense_out->ascq = 0x00u;
        }
        return false;
    }

    size_t hdr_len  = is_ms10 ? 8u : 4u;
    size_t desc_len = dbd ? 0u : 8u;
    size_t pages_len = (include_cache ? 20u : 0u) + (include_ie ? 12u : 0u);
    size_t total = hdr_len + desc_len + pages_len;

    if (out_cap < total) {
        if (sense_out) {
            sense_out->key  = ANS_SENSE_HARDWARE_ERROR;
            sense_out->asc  = 0x44u; /* Internal target failure (buffer too small) */
            sense_out->ascq = 0x00u;
        }
        return false;
    }

    ans_memzero(out, total);
    if (is_ms10) {
        ans_put_be16(out + 0, (uint16_t)(total - 2u));
        out[3] = 0x10u; /* DPOFUA = 1 (FUA supported) */
        ans_put_be16(out + 6, (uint16_t)desc_len);
    } else {
        out[0] = (uint8_t)(total - 1u);
        out[2] = 0x10u; /* DPOFUA = 1 (FUA supported) */
        out[3] = (uint8_t)desc_len;
    }

    uint8_t *p = out + hdr_len;
    if (desc_len != 0u) {
        uint32_t blk_cnt = (ns->blocks > 0xffffffULL) ? 0xffffffu : (uint32_t)ns->blocks;
        uint32_t blk_sz  = (ns->block_size != 0u) ? ns->block_size : ANS_PRP_PAGE_SIZE;
        p[1] = (uint8_t)((blk_cnt >> 16) & 0xffu);
        p[2] = (uint8_t)((blk_cnt >> 8) & 0xffu);
        p[3] = (uint8_t)(blk_cnt & 0xffu);
        p[5] = (uint8_t)((blk_sz >> 16) & 0xffu);
        p[6] = (uint8_t)((blk_sz >> 8) & 0xffu);
        p[7] = (uint8_t)(blk_sz & 0xffu);
        p += desc_len;
    }

    if (include_cache) {
        p[0] = 0x08u; /* Caching Mode Page */
        p[1] = 18u;   /* Page length */
        if (pc != 1u && ns->write_cache_enabled) {
            p[2] = 0x04u; /* WCE = 1 */
        }
        p += 20u;
    }

    if (include_ie) {
        p[0] = 0x1cu; /* Informational Exceptions Control */
        p[1] = 10u;   /* Page length */
        p += 12u;
    }

    *out_len = total;
    return true;
}

void ans_scsi_build_read_cap10(const ans_ns_info_t *ns, uint8_t out[ANS_SCSI_READ_CAP10_LEN])
{
    ans_memzero(out, ANS_SCSI_READ_CAP10_LEN);
    uint64_t last = (ns && ns->blocks > 0ULL) ? (ns->blocks - 1ULL) : 0ULL;
    uint32_t cap32 = (last > 0xffffffffULL) ? 0xffffffffu : (uint32_t)last;
    uint32_t blk_sz = (ns && ns->block_size != 0u) ? ns->block_size : ANS_PRP_PAGE_SIZE;
    ans_put_be32(out + 0, cap32);
    ans_put_be32(out + 4, blk_sz);
}

void ans_scsi_build_read_cap16(const ans_ns_info_t *ns, uint8_t out[ANS_SCSI_READ_CAP16_LEN])
{
    ans_memzero(out, ANS_SCSI_READ_CAP16_LEN);
    uint64_t last = (ns && ns->blocks > 0ULL) ? (ns->blocks - 1ULL) : 0ULL;
    uint32_t blk_sz = (ns && ns->block_size != 0u) ? ns->block_size : ANS_PRP_PAGE_SIZE;
    ans_put_be64(out + 0, last);
    ans_put_be32(out + 8, blk_sz);
    if (ns && ns->dsm_supported) {
        out[14] = 0x80u; /* LBPME = 1: Logical Block Provisioning Management Enabled */
    }
}

bool ans_scsi_build_report_luns(uint8_t select_report, uint8_t *out, size_t out_cap,
                                size_t *out_len)
{
    if (!out || !out_len || out_cap < 8u) {
        return false;
    }
    if (select_report > 2u) {
        return false;
    }
    if (select_report == 1u) {
        /* Well-known LUNs only: none supported */
        ans_memzero(out, 8u);
        *out_len = 8u;
        return true;
    }
    if (out_cap < 16u) {
        return false;
    }
    ans_memzero(out, 16u);
    out[3] = 8u; /* 1 LUN (LUN 0) */
    *out_len = 16u;
    return true;
}

bool ans_scsi_parse_unmap(const ans_ns_info_t *ns,
                          const uint8_t *param, size_t param_len,
                          ans_nvme_dsm_range_t *ranges_out, uint32_t max_ranges,
                          uint32_t *num_ranges_out,
                          ans_scsi_sense_t *sense_out)
{
    if (!ns || !num_ranges_out) {
        return false;
    }
    *num_ranges_out = 0;

    if (!ns->dsm_supported) {
        if (sense_out) {
            sense_out->key  = ANS_SENSE_ILLEGAL_REQUEST;
            sense_out->asc  = 0x20u; /* Invalid command opcode */
            sense_out->ascq = 0x00u;
        }
        return false;
    }

    if (param_len == 0u) {
        return true; /* Valid SBC-3 no-op */
    }

    if (!param || param_len < 8u || !ranges_out) {
        if (sense_out) {
            sense_out->key  = ANS_SENSE_ILLEGAL_REQUEST;
            sense_out->asc  = 0x1au; /* Parameter list length error */
            sense_out->ascq = 0x00u;
        }
        return false;
    }

    uint16_t data_len   = ans_get_be16(param + 0);
    uint16_t desc_bytes = ans_get_be16(param + 2);
    if ((desc_bytes & 0x0fu) != 0u ||
        (size_t)desc_bytes > param_len - 8u ||
        (desc_bytes > 0u && (uint32_t)data_len < 6u + (uint32_t)desc_bytes)) {
        if (sense_out) {
            sense_out->key  = ANS_SENSE_ILLEGAL_REQUEST;
            sense_out->asc  = 0x26u; /* Invalid field in parameter list */
            sense_out->ascq = 0x00u;
        }
        return false;
    }

    uint32_t desc_count = (uint32_t)desc_bytes / 16u;
    if (desc_count > max_ranges || desc_count > ANS_NVME_DSM_MAX_RANGES) {
        if (sense_out) {
            sense_out->key  = ANS_SENSE_ILLEGAL_REQUEST;
            sense_out->asc  = 0x26u; /* Exceeds Maximum Unmap Block Descriptor Count */
            sense_out->ascq = 0x00u;
        }
        return false;
    }

    uint32_t valid = 0u;
    for (uint32_t i = 0u; i < desc_count; i++) {
        const uint8_t *d = param + 8u + (size_t)i * 16u;
        uint64_t slba = ans_get_be64(d + 0);
        uint32_t nlb  = ans_get_be32(d + 8);

        if (nlb == 0u) {
            continue; /* SBC-3: 0-block descriptor is a no-op */
        }
        if (slba >= ns->blocks || (uint64_t)nlb > ns->blocks - slba) {
            if (sense_out) {
                sense_out->key  = ANS_SENSE_ILLEGAL_REQUEST;
                sense_out->asc  = 0x21u; /* Logical block address out of range */
                sense_out->ascq = 0x00u;
            }
            return false;
        }

        uint8_t *dst = (uint8_t *)&ranges_out[valid];
        ans_put_le32(dst + 0, 0u);   /* Context Attributes */
        ans_put_le32(dst + 4, nlb);  /* Length in logical blocks (1-based) */
        ans_put_le64(dst + 8, slba); /* Starting LBA */
        valid++;
    }

    *num_ranges_out = valid;
    return true;
}

ans_scsi_sense_t ans_scsi_nvme_status_to_sense(uint16_t nvme_status)
{
    uint8_t sc  = (uint8_t)(nvme_status & 0xffu);
    uint8_t sct = (uint8_t)((nvme_status >> 8) & 0x7u);

    ans_scsi_sense_t s;
    if (sct == 0u && sc == 0u) {
        s.key = ANS_SENSE_NO_SENSE; s.asc = 0x00u; s.ascq = 0x00u;
        return s;
    }

    if (sct == 0u) {
        switch (sc) {
        case 0x01u: /* Invalid Command Opcode */
            s.key = ANS_SENSE_ILLEGAL_REQUEST; s.asc = 0x20u; s.ascq = 0x00u; return s;
        case 0x02u: /* Invalid Field in Command */
            s.key = ANS_SENSE_ILLEGAL_REQUEST; s.asc = 0x24u; s.ascq = 0x00u; return s;
        case 0x07u: /* Command Aborted due to SQ Deletion */
        case 0x08u: /* Command Aborted due to Failed Fused Command */
            s.key = ANS_SENSE_ABORTED_COMMAND; s.asc = 0x00u; s.ascq = 0x00u; return s;
        case 0x80u: /* LBA Out of Range */
            s.key = ANS_SENSE_ILLEGAL_REQUEST; s.asc = 0x21u; s.ascq = 0x00u; return s;
        case 0x81u: /* Capacity Exceeded */
            s.key = ANS_SENSE_MEDIUM_ERROR; s.asc = 0x00u; s.ascq = 0x00u; return s;
        case 0x82u: /* Namespace Not Ready */
            s.key = ANS_SENSE_NOT_READY; s.asc = 0x04u; s.ascq = 0x01u; return s;
        default:
            break;
        }
    } else if (sct == 1u) {
        if (sc == 0x82u) { /* Attempted Write to Read Only Range */
            s.key = ANS_SENSE_DATA_PROTECT; s.asc = 0x27u; s.ascq = 0x00u; return s;
        }
    } else if (sct == 2u) {
        switch (sc) {
        case 0x80u: /* Write Fault */
            s.key = ANS_SENSE_MEDIUM_ERROR; s.asc = 0x0cu; s.ascq = 0x00u; return s;
        case 0x81u: /* Unrecovered Read Error */
            s.key = ANS_SENSE_MEDIUM_ERROR; s.asc = 0x11u; s.ascq = 0x00u; return s;
        case 0x82u: /* End-to-end Guard Check Error */
            s.key = ANS_SENSE_MEDIUM_ERROR; s.asc = 0x10u; s.ascq = 0x01u; return s;
        default:
            break;
        }
    }

    s.key = ANS_SENSE_HARDWARE_ERROR; s.asc = 0x44u; s.ascq = 0x00u;
    return s;
}
