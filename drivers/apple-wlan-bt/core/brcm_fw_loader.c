/* SPDX-License-Identifier: MIT */
/*
 * brcm_fw_loader.c - Broadcom FullMAC firmware, TRX header, Apple NVRAM,
 *                    CLM/TxCap parser, BAR2 TCM uploader, and shared-info
 *                    boot handshake.
 */

#include "brcm_fw_loader.h"

/* ==========================================================================
 * Internal Helpers (CRC32, BAR2 block transfer, TCM bounds checking)
 * ========================================================================== */

static uint32_t brcm_crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (uint32_t bit = 0; bit < 8U; bit++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

static void brcm_tcm_write(brcm_device_t *dev, uint32_t bar2_off, const uint8_t *src, size_t len)
{
    if (dev->ops->bar2_write_block != NULL) {
        dev->ops->bar2_write_block(dev->ops_ctx, bar2_off, src, len);
        return;
    }

    size_t pos = 0U;
    while (pos + 4U <= len) {
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + (uint32_t)pos,
                               brcm_get_le32(src + pos));
        pos += 4U;
    }
    if (pos < len) {
        uint8_t tail[4] = {0, 0, 0, 0};
        for (size_t i = 0; i < (len - pos); i++) {
            tail[i] = src[pos + i];
        }
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + (uint32_t)pos,
                               brcm_get_le32(tail));
    }
}

static void brcm_tcm_read(brcm_device_t *dev, uint32_t bar2_off, uint8_t *dst, size_t len)
{
    if (dev->ops->bar2_read_block != NULL) {
        dev->ops->bar2_read_block(dev->ops_ctx, bar2_off, dst, len);
        return;
    }

    size_t pos = 0U;
    while (pos + 4U <= len) {
        uint32_t v = dev->ops->bar2_read32(dev->ops_ctx, bar2_off + (uint32_t)pos);
        brcm_put_le32(dst + pos, v);
        pos += 4U;
    }
    if (pos < len) {
        uint8_t tail[4];
        uint32_t v = dev->ops->bar2_read32(dev->ops_ctx, bar2_off + (uint32_t)pos);
        brcm_put_le32(tail, v);
        for (size_t i = 0; i < (len - pos); i++) {
            dst[pos + i] = tail[i];
        }
    }
}

static bool brcm_tcm_addr_valid(const brcm_device_t *dev,
                                uint32_t             tcm_addr,
                                uint32_t             access_len,
                                uint32_t            *out_bar2_off)
{
    if (dev == NULL || access_len == 0U || access_len > dev->tcm_size) {
        return false;
    }
    if (tcm_addr < dev->tcm_base) {
        return false;
    }
    uint32_t rel = tcm_addr - dev->tcm_base;
    if (rel > (dev->tcm_size - access_len)) {
        return false;
    }
    if (tcm_addr > dev->bar2_size || access_len > (dev->bar2_size - tcm_addr)) {
        return false;
    }
    if (out_bar2_off != NULL) {
        /* Linux brcmf_pcie_read_tcm32: BAR2 maps backplane TCM from 0x0 directly! */
        *out_bar2_off = tcm_addr;
    }
    return true;
}

static bool brcm_is_space(char c)
{
    return (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f');
}

/* ==========================================================================
 * Firmware & TRX Container Validation
 * ========================================================================== */

brcm_status_t brcm_fw_parse_image(const uint8_t   *raw_data,
                                  size_t           raw_len,
                                  brcm_fw_image_t *out_img)
{
    if (raw_data == NULL || out_img == NULL || raw_len < 16U) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_memzero(out_img, sizeof(*out_img));

    uint32_t first_word = brcm_get_le32(raw_data);
    if (first_word == BRCM_TRX_MAGIC) {
        if (raw_len <= BRCM_TRX_HEADER_SIZE) {
            return BRCM_ERR_BAD_FORMAT;
        }
        uint32_t trx_len     = brcm_get_le32(raw_data + 4U);
        uint16_t trx_flags   = brcm_get_le16(raw_data + 12U);
        uint16_t trx_version = brcm_get_le16(raw_data + 14U);
        uint32_t off0        = brcm_get_le32(raw_data + 16U);

        if (trx_len > raw_len || trx_len <= BRCM_TRX_HEADER_SIZE) {
            return BRCM_ERR_BAD_FORMAT;
        }
        if (off0 == 0U) {
            off0 = BRCM_TRX_HEADER_SIZE;
        }
        if (off0 < BRCM_TRX_HEADER_SIZE || off0 >= trx_len || (off0 & 3U) != 0U) {
            return BRCM_ERR_BAD_FORMAT;
        }

        size_t payload_len = (size_t)(trx_len - off0);
        if (payload_len < 4U) {
            return BRCM_ERR_BAD_FORMAT;
        }

        uint32_t reset_vec = brcm_get_le32(raw_data + off0);
        if (reset_vec == 0U || reset_vec == 0xFFFFFFFFU) {
            return BRCM_ERR_BAD_FORMAT;
        }

        out_img->payload        = raw_data + off0;
        out_img->payload_len    = payload_len;
        out_img->reset_vec_word = reset_vec;
        out_img->had_trx_header = true;
        out_img->trx_version    = trx_version;
        out_img->trx_flags      = trx_flags;
        return BRCM_OK;
    }

    /* Raw ARM firmware image: offset 0 must contain a valid non-zero reset vector */
    if (first_word == 0U || first_word == 0xFFFFFFFFU) {
        return BRCM_ERR_BAD_FORMAT;
    }

    out_img->payload        = raw_data;
    out_img->payload_len    = raw_len;
    out_img->reset_vec_word = first_word;
    out_img->had_trx_header = false;
    return BRCM_OK;
}

/* ==========================================================================
 * Apple / Asahi / Broadcom NVRAM Text -> Binary Blob Encoder
 * ========================================================================== */

brcm_status_t brcm_nvram_encode(const char *nvram_txt,
                                size_t      txt_len,
                                uint8_t    *out_buf,
                                size_t      out_cap,
                                size_t     *out_len,
                                uint32_t   *out_token)
{
    if (nvram_txt == NULL || out_buf == NULL || out_len == NULL || txt_len == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t write_pos = 0U;
    size_t i         = 0U;
    size_t entries   = 0U;

    while (i < txt_len) {
        /* Locate line boundaries */
        size_t line_start = i;
        while (i < txt_len && nvram_txt[i] != '\n' && nvram_txt[i] != '\0') {
            i++;
        }
        size_t line_end = i;
        if (i < txt_len && (nvram_txt[i] == '\n' || nvram_txt[i] == '\0')) {
            i++;
        }

        /* Trim leading whitespace */
        while (line_start < line_end && brcm_is_space(nvram_txt[line_start])) {
            line_start++;
        }

        /* Skip empty lines and full-line comments */
        if (line_start >= line_end || nvram_txt[line_start] == '#') {
            continue;
        }

        /* Strip inline '#' comments */
        size_t content_end = line_start;
        while (content_end < line_end && nvram_txt[content_end] != '#') {
            content_end++;
        }

        /* Trim trailing whitespace */
        while (content_end > line_start && brcm_is_space(nvram_txt[content_end - 1U])) {
            content_end--;
        }

        if (content_end <= line_start) {
            continue;
        }

        /* Validate key=value structure (key must be non-empty) */
        size_t eq_pos = content_end;
        for (size_t k = line_start; k < content_end; k++) {
            if (nvram_txt[k] == '=') {
                eq_pos = k;
                break;
            }
        }
        if (eq_pos == line_start || eq_pos >= content_end) {
            return BRCM_ERR_BAD_FORMAT;
        }

        size_t entry_len = content_end - line_start;
        /* Match Linux brcmf_nvram_handle_key: ignore RAW1=... entries */
        if ((eq_pos - line_start) == 4U &&
            nvram_txt[line_start + 0U] == 'R' &&
            nvram_txt[line_start + 1U] == 'A' &&
            nvram_txt[line_start + 2U] == 'W' &&
            nvram_txt[line_start + 3U] == '1') {
            continue;
        }
        /* Need room for entry + '\0' + extra terminator + padding + 4-byte token */
        if (entry_len + 1U > out_cap || write_pos > (out_cap - (entry_len + 1U))) {
            return BRCM_ERR_NO_SPACE;
        }

        for (size_t k = 0; k < entry_len; k++) {
            out_buf[write_pos++] = (uint8_t)nvram_txt[line_start + k];
        }
        out_buf[write_pos++] = 0U;
        entries++;
    }

    if (entries == 0U) {
        return BRCM_ERR_BAD_FORMAT;
    }

    /* Append terminating NUL so the list ends with "\0\0" */
    if (write_pos >= out_cap) {
        return BRCM_ERR_NO_SPACE;
    }
    out_buf[write_pos++] = 0U;

    /* Pad with zeroes up to a 4-byte boundary (overflow-safe) */
    size_t padded_len = (write_pos + 3U) & ~(size_t)3U;
    if (padded_len < write_pos || out_cap < 4U || padded_len > (out_cap - 4U)) {
        return BRCM_ERR_NO_SPACE;
    }
    while (write_pos < padded_len) {
        out_buf[write_pos++] = 0U;
    }

    /* Compute 32-bit word count and inverted length token */
    size_t nwords_sz = padded_len / 4U;
    if (nwords_sz == 0U || nwords_sz > 0xFFFFU) {
        return BRCM_ERR_NO_SPACE;
    }
    uint32_t nwords = (uint32_t)nwords_sz;
    uint32_t token  = (((~nwords) & 0xFFFFU) << 16) | (nwords & 0xFFFFU);

    brcm_put_le32(out_buf + write_pos, token);
    write_pos += 4U;

    *out_len = write_pos;
    if (out_token != NULL) {
        *out_token = token;
    }
    return BRCM_OK;
}

brcm_status_t brcm_nvram_verify_token(const uint8_t *blob,
                                      size_t         blob_len,
                                      uint32_t      *out_nwords)
{
    if (blob == NULL || blob_len < 8U || (blob_len & 3U) != 0U) {
        return BRCM_ERR_BAD_FORMAT;
    }

    uint32_t token      = brcm_get_le32(blob + blob_len - 4U);
    uint32_t lo_nwords  = token & 0xFFFFU;
    uint32_t hi_inv     = (token >> 16) & 0xFFFFU;
    size_t   expected_sz = (blob_len - 4U) / 4U;
    if (expected_sz == 0U || expected_sz > 0xFFFFU) {
        return BRCM_ERR_BAD_FORMAT;
    }
    uint32_t expected   = (uint32_t)expected_sz;

    if (((lo_nwords ^ hi_inv) & 0xFFFFU) != 0xFFFFU) {
        return BRCM_ERR_BAD_FORMAT;
    }
    if (lo_nwords != expected) {
        return BRCM_ERR_MISMATCH;
    }
    if (out_nwords != NULL) {
        *out_nwords = lo_nwords;
    }
    return BRCM_OK;
}

/* ==========================================================================
 * Apple CLM / TxCap Blob Validation & Download Chunking
 * ========================================================================== */

brcm_status_t brcm_blob_validate(const uint8_t    *data,
                                 size_t            len,
                                 uint16_t          dload_type,
                                 brcm_blob_desc_t *out_desc)
{
    if (data == NULL || out_desc == NULL || len == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (dload_type != BRCM_DLOAD_TYPE_CLM && dload_type != BRCM_DLOAD_TYPE_TXCAP) {
        return BRCM_ERR_UNSUPPORTED;
    }

    out_desc->data       = data;
    out_desc->len        = len;
    out_desc->dload_type = dload_type;
    out_desc->crc32      = brcm_crc32_ieee(data, len);
    return BRCM_OK;
}

brcm_status_t brcm_blob_next_chunk(const brcm_blob_desc_t *desc,
                                   size_t                  offset,
                                   size_t                  max_chunk_bytes,
                                   brcm_dload_chunk_t     *out_chunk,
                                   uint8_t                 hdr_wire[BRCM_DLOAD_HDR_SIZE])
{
    if (desc == NULL || desc->data == NULL || out_chunk == NULL ||
        hdr_wire == NULL || max_chunk_bytes == 0U || offset >= desc->len) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t remaining = desc->len - offset;
    size_t chunk_len = remaining < max_chunk_bytes ? remaining : max_chunk_bytes;

    uint16_t flags = (uint16_t)((BRCM_DLOAD_HANDLER_VER << 12) & 0xF000U);
    if (offset == 0U) {
        flags |= BRCM_DLOAD_FLAG_BEGIN;
    }
    if (offset + chunk_len >= desc->len) {
        flags |= BRCM_DLOAD_FLAG_END;
    }

    uint32_t chunk_crc = brcm_crc32_ieee(desc->data + offset, chunk_len);

    out_chunk->flag        = flags;
    out_chunk->dload_type  = desc->dload_type;
    out_chunk->len         = (uint32_t)chunk_len;
    out_chunk->crc         = chunk_crc;
    out_chunk->data_offset = offset;
    out_chunk->data_len    = chunk_len;

    brcm_put_le16(hdr_wire + 0U, out_chunk->flag);
    brcm_put_le16(hdr_wire + 2U, out_chunk->dload_type);
    brcm_put_le32(hdr_wire + 4U, out_chunk->len);
    brcm_put_le32(hdr_wire + 8U, out_chunk->crc);
    return BRCM_OK;
}

/* ==========================================================================
 * Shared-Info & Ring-Info Parser + TCM Upload & Boot Handshake
 * ========================================================================== */

brcm_status_t brcm_fw_read_shared_info(brcm_device_t           *dev,
                                       uint32_t                 shared_tcm_addr,
                                       brcm_pcie_shared_info_t *out_shared)
{
    if (dev == NULL || !dev->initialized || dev->profile == NULL || out_shared == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t bar2_off = 0U;
    if (!brcm_tcm_addr_valid(dev, shared_tcm_addr,
                             BRCM_PCIE_SHARED_INFO_WIRE_SIZE, &bar2_off)) {
        return BRCM_ERR_BAD_FORMAT;
    }

    uint8_t wire[BRCM_PCIE_SHARED_INFO_WIRE_SIZE];
    brcm_tcm_read(dev, bar2_off, wire, sizeof(wire));

    brcm_memzero(out_shared, sizeof(*out_shared));
    out_shared->tcm_addr         = shared_tcm_addr;
    out_shared->flags            = brcm_get_le32(wire + 0U);
    out_shared->version          = (uint8_t)(out_shared->flags & BRCM_PCIE_SHARED_VERSION_MASK);
    out_shared->trap_addr        = brcm_get_le32(wire + 4U);
    out_shared->assert_exp_addr  = brcm_get_le32(wire + 8U);
    out_shared->assert_file_addr = brcm_get_le32(wire + 12U);
    out_shared->assert_line      = brcm_get_le32(wire + 16U);
    out_shared->console_addr     = brcm_get_le32(wire + 20U);
    out_shared->msgtrace_addr    = brcm_get_le32(wire + 24U);
    out_shared->fwid             = brcm_get_le32(wire + 28U);
    out_shared->max_rxbufpost    = brcm_get_le16(wire + BRCM_SHARED_MAX_RXBUFPOST_OFF);
    out_shared->rx_dataoffset    = brcm_get_le16(wire + BRCM_SHARED_RX_DATAOFFSET_OFF);
    out_shared->h2d_mb_data_ptr  = brcm_get_le32(wire + BRCM_SHARED_HTOD_MB_DATA_OFF);
    out_shared->d2h_mb_data_ptr  = brcm_get_le32(wire + BRCM_SHARED_DTOH_MB_DATA_OFF);
    out_shared->ring_info_ptr    = brcm_get_le32(wire + BRCM_SHARED_RING_INFO_OFF);
    out_shared->dma_scratch_len  = brcm_get_le32(wire + BRCM_SHARED_DMA_SCRATCH_LEN_OFF);
    out_shared->dma_scratch_addr = brcm_get_le64(wire + BRCM_SHARED_DMA_SCRATCH_ADR_OFF);
    out_shared->dma_ringupd_len  = brcm_get_le32(wire + BRCM_SHARED_DMA_RINGUPD_LEN_OFF);
    out_shared->dma_ringupd_addr = brcm_get_le64(wire + BRCM_SHARED_DMA_RINGUPD_ADR_OFF);

    if (out_shared->version < BRCM_PCIE_SHARED_VERSION_MIN ||
        out_shared->version > BRCM_PCIE_SHARED_VERSION_MAX) {
        return BRCM_ERR_UNSUPPORTED;
    }

    /* Rev 7+ (Apple BCM4387 C2 / BCM4388) extended shared-info capability fields */
    if (out_shared->version >= BRCM_PCIE_SHARED_VERSION_7 &&
        brcm_tcm_addr_valid(dev, shared_tcm_addr, BRCM_PCIE_SHARED_INFO_V7_SIZE, NULL)) {
        out_shared->host_cap   = dev->ops->bar2_read32(dev->ops_ctx,
                                                       bar2_off + BRCM_SHARED_HOST_CAP_OFF);
        out_shared->device_cap = dev->ops->bar2_read32(dev->ops_ctx,
                                                       bar2_off + BRCM_SHARED_DEVICE_CAP_OFF);
    }

    uint32_t ring_bar2_off = 0U;
    if (!brcm_tcm_addr_valid(dev, out_shared->ring_info_ptr,
                             BRCM_PCIE_RING_INFO_WIRE_SIZE, &ring_bar2_off)) {
        return BRCM_ERR_BAD_FORMAT;
    }

    uint8_t rwire[BRCM_PCIE_RING_INFO_WIRE_SIZE];
    brcm_tcm_read(dev, ring_bar2_off, rwire, sizeof(rwire));

    brcm_pcie_ring_info_t *ri = &out_shared->ring_info;
    ri->ringmem_ptr         = brcm_get_le32(rwire + 0U);
    ri->h2d_w_idx_ptr       = brcm_get_le32(rwire + 4U);
    ri->h2d_r_idx_ptr       = brcm_get_le32(rwire + 8U);
    ri->d2h_w_idx_ptr       = brcm_get_le32(rwire + 12U);
    ri->d2h_r_idx_ptr       = brcm_get_le32(rwire + 16U);
    ri->h2d_w_idx_hostaddr  = brcm_get_le64(rwire + 20U);
    ri->h2d_r_idx_hostaddr  = brcm_get_le64(rwire + 28U);
    ri->d2h_w_idx_hostaddr  = brcm_get_le64(rwire + 36U);
    ri->d2h_r_idx_hostaddr  = brcm_get_le64(rwire + 44U);
    ri->max_flowrings       = brcm_get_le16(rwire + 52U);
    ri->max_submissionrings = brcm_get_le16(rwire + 54U);
    ri->max_completionrings = brcm_get_le16(rwire + 56U);
    ri->reserved            = brcm_get_le16(rwire + 58U);

    return BRCM_OK;
}

/*
 * Apple BCM4378/BCM4387/BCM4388 in-RAM firmware quirk patch:
 *
 * Root cause captured on MacBook Air M2 (Mac14,2, BCM4387 C2, hokkaido.bin
 * 20.96.31.0.8.7.148): when host supplicant mode (sup_wpa=0, required by Windows
 * WiFiCx/nwifi.sys) associates to a WPA2/WPA3 AP (wsec != 0), wlc_sup_deinit()
 * leaves SUP_BSSCFG_CUBBY(idsup, cfg) == NULL. During the 4-way handshake window
 * (associated==1, portopen==0), any beacon carrying a Country IE (Tag 7) invokes:
 *   wlc_recv_bcn_parse -> wlc_11d_parse_country_ie -> wlc_find_eapol_in_progress_bsscfg
 *   -> wlc_sup_is_eapol_timer_running(cfg) (hokkaido 0x007f487c, okinawa 0x007f1060).
 *
 * Unlike every other wlc_sup function, wlc_sup_is_eapol_timer_running dereferences
 * `sup->eapol_timer` at [r3, #0x30] WITHOUT checking `sup == NULL`, causing an
 * immediate ARM Data Abort at 0x00000030. The identical 38-byte Thumb-2 leaf
 * function exists across all Apple BCM4378/4387/4388 firmware binaries (varying
 * only in the two 12-bit struct offsets wlc->idsup and cfg->cubby) and begins
 * with 4 dead bytes (`cbnz r0, +0; udf #0xff` after `[r0]` was already loaded).
 *
 * Reclaiming those 4 dead bytes inserts NULL checks on both `idsup` and `sup`
 * plus the timer check in the exact same 38 bytes, using strictly 32-bit aligned
 * BAR2 TCM read-modify-write (safe on Apple Silicon APCIE Device-nGnRE).
 */
static bool brcm_match_sup_null_bug(const uint8_t *p)
{
    static const uint8_t kPrefix[8] = {
        0x03U, 0x68U, /* ldr   r3, [r0]             */
        0x00U, 0xB9U, /* cbnz  r0, +0 (dead code)   */
        0xFFU, 0xDEU, /* udf   #0xff  (dead code)   */
        0xD3U, 0xF8U  /* ldr.w r3, [r3, #idsup_off] */
    };
    static const uint8_t kSuffix[24] = {
        0xDBU, 0x69U,                   /* ldr   r3, [r3, #0x1c]       */
        0x19U, 0x0FU,                   /* lsrs  r1, r3, #0x1c         */
        0x23U, 0xF0U, 0x70U, 0x43U,     /* bic.w r3, r3, #0xf0000000   */
        0x52U, 0xF8U, 0x21U, 0x20U,     /* ldr.w r2, [r2, r1, lsl #2]  */
        0xD3U, 0x58U,                   /* ldr   r3, [r2, r3]          */
        0x18U, 0x6BU,                   /* ldr   r0, [r3, #0x30] <- #! */
        0x00U, 0x30U,                   /* adds  r0, #0                */
        0x18U, 0xBFU,                   /* it    ne                    */
        0x01U, 0x20U,                   /* movne r0, #1                */
        0x70U, 0x47U                    /* bx    lr                    */
    };

    for (size_t i = 0U; i < sizeof(kPrefix); i++) {
        if (p[i] != kPrefix[i]) {
            return false;
        }
    }
    if ((p[9] & 0xF0U) != 0x30U || p[10] != 0xD0U || p[11] != 0xF8U ||
        (p[13] & 0xF0U) != 0x20U) {
        return false;
    }
    for (size_t i = 0U; i < sizeof(kSuffix); i++) {
        if (p[14U + i] != kSuffix[i]) {
            return false;
        }
    }
    return true;
}

static bool brcm_tcm_write_bytes_aligned32(brcm_device_t *dev,
                                           uint32_t       bar2_off,
                                           const uint8_t *src,
                                           size_t         len)
{
    if (dev == NULL || dev->ops == NULL || dev->ops->bar2_read32 == NULL ||
        dev->ops->bar2_write32 == NULL || src == NULL || len == 0U) {
        return false;
    }
    uint32_t first_word = bar2_off & ~3U;
    uint32_t end_byte   = bar2_off + (uint32_t)len;
    if (end_byte < bar2_off) {
        return false;
    }
    uint32_t last_word = (end_byte + 3U) & ~3U;
    if (last_word < first_word || last_word > dev->bar2_size) {
        return false;
    }

    for (uint32_t woff = first_word; woff < last_word; woff += 4U) {
        uint8_t cur[4];
        bool full_word = (woff >= bar2_off) && ((woff + 4U) <= end_byte);
        if (!full_word) {
            brcm_put_le32(cur, dev->ops->bar2_read32(dev->ops_ctx, woff));
        }
        for (uint32_t lane = 0U; lane < 4U; lane++) {
            uint32_t baddr = woff + lane;
            if (baddr >= bar2_off && baddr < end_byte) {
                cur[lane] = src[baddr - bar2_off];
            }
        }
        dev->ops->bar2_write32(dev->ops_ctx, woff, brcm_get_le32(cur));
    }
    if (dev->ops->barrier != NULL) {
        dev->ops->barrier(dev->ops_ctx);
    }

    /* Read-back verify every patched byte via aligned 32-bit BAR2 reads */
    for (uint32_t woff = first_word; woff < last_word; woff += 4U) {
        uint8_t rb[4];
        brcm_put_le32(rb, dev->ops->bar2_read32(dev->ops_ctx, woff));
        for (uint32_t lane = 0U; lane < 4U; lane++) {
            uint32_t baddr = woff + lane;
            if (baddr >= bar2_off && baddr < end_byte) {
                if (rb[lane] != src[baddr - bar2_off]) {
                    return false;
                }
            }
        }
    }
    return true;
}

uint32_t brcm_fw_apply_quirk_patches(brcm_device_t *dev,
                                     uint32_t       fw_bar2_off,
                                     const uint8_t *payload,
                                     size_t         payload_len)
{
    if (dev == NULL || payload == NULL || payload_len < 38U) {
        return 0U;
    }

    /* Require a unique match in the firmware image before patching in TCM */
    size_t   match_off   = 0U;
    uint32_t match_count = 0U;
    for (size_t off = 0U; (off + 38U) <= payload_len; off += 2U) {
        if (payload[off] == 0x03U && payload[off + 1U] == 0x68U &&
            payload[off + 2U] == 0x00U && payload[off + 3U] == 0xB9U &&
            brcm_match_sup_null_bug(payload + off)) {
            match_off = off;
            match_count++;
            if (match_count > 1U) {
                return 0U;
            }
        }
    }
    if (match_count != 1U) {
        return 0U;
    }

    /*
     * Patched 38-byte Thumb-2 leaf function (verified with objdump --triple=thumbv7-none-eabi):
     *   00: ldr   r3, [r0]                  ; wlc = cfg->wlc
     *   02: ldr.w r3, [r3, #idsup_off]      ; idsup = wlc->idsup  (preserved verbatim)
     *   06: ldr.w r2, [r0, #cubby_off]      ; cfg->cubby          (preserved verbatim)
     *   0a: movs  r0, #0                    ; default return 0
     *   0c: cbz   r3, +0x14 (0x24)          ; if (!idsup) return 0
     *   0e: ldr   r3, [r3, #0x1c]           ; cfgh = idsup->cfgh
     *   10: lsrs  r1, r3, #0x1c             ; tier
     *   12: bic.w r3, r3, #0xf0000000       ; offset
     *   16: ldr.w r2, [r2, r1, lsl #2]      ; tier_ptr
     *   1a: ldr   r3, [r2, r3]              ; sup = SUP_BSSCFG_CUBBY(idsup, cfg)
     *   1c: cbz   r3, +0x04 (0x24)          ; if (!sup) return 0  <-- FIX!
     *   1e: ldr   r3, [r3, #0x30]           ; timer = sup->eapol_timer
     *   20: cbz   r3, +0x00 (0x24)          ; if (!timer) return 0
     *   22: movs  r0, #1                    ; return 1
     *   24: bx    lr
     */
    const uint8_t *orig = payload + match_off;
    uint8_t patched[38] = {
        0x03U, 0x68U,
        orig[6],  orig[7],  orig[8],  orig[9],
        orig[10], orig[11], orig[12], orig[13],
        0x00U, 0x20U,
        0x53U, 0xB1U,
        0xDBU, 0x69U,
        0x19U, 0x0FU,
        0x23U, 0xF0U, 0x70U, 0x43U,
        0x52U, 0xF8U, 0x21U, 0x20U,
        0xD3U, 0x58U,
        0x13U, 0xB1U,
        0x1BU, 0x6BU,
        0x03U, 0xB1U,
        0x01U, 0x20U,
        0x70U, 0x47U
    };

    if ((uint64_t)fw_bar2_off + (uint64_t)match_off > (uint64_t)0xFFFFFFFFU) {
        return 0U;
    }
    if (!brcm_tcm_write_bytes_aligned32(dev,
                                        fw_bar2_off + (uint32_t)match_off,
                                        patched,
                                        sizeof(patched))) {
        return 0U;
    }
    return BRCM_FW_QUIRK_SUP_NULL_CHECK;
}

#define BRCM_BL_HEAP_START_GAP   0x1000U
#define BRCM_BL_HEAP_SIZE        0x10000U
#define BRCM_RANDOM_SEED_MAGIC   0xFEEDC0DEU
#define BRCM_RANDOM_SEED_LENGTH  0x0100U
#define BRCM_FW_SIG_MAGIC        0xFEEDFE51U
#define BRCM_MEMMAP_MAGIC        0xFEEDFE53U
#define BRCM_VSTATUS_MAGIC       0xFEEDFE54U
#define BRCM_VSTATUS_SIZE        0x0028U
#define BRCM_END_MAGIC           0xFEED0E2DU
#define BRCM_FW_MEMMAP_WIRE_SIZE 88U

static void brcm_tcm_zero(brcm_device_t *dev, uint32_t bar2_off, size_t len)
{
    uint8_t zeros[256];
    brcm_memzero(zeros, sizeof(zeros));

    size_t pos = 0U;
    while (pos < len) {
        size_t chunk = len - pos;
        if (chunk > sizeof(zeros)) {
            chunk = sizeof(zeros);
        }
        brcm_tcm_write(dev, bar2_off + (uint32_t)pos, zeros, chunk);
        pos += chunk;
    }
}

static bool brcm_alloc_rtlv(brcm_device_t *dev,
                            uint32_t       min_bound,
                            uint32_t      *io_addr,
                            uint32_t       magic,
                            size_t         length)
{
    if (dev == NULL || io_addr == NULL || length > 0xFFF8U) {
        return false;
    }
    uint32_t aligned = (uint32_t)((length + 3U) & ~3U);
    if (aligned > 0xFFFFU || aligned > (UINT32_MAX - 8U)) {
        return false;
    }
    uint32_t total = aligned + 8U;
    if (*io_addr < total || *io_addr < min_bound || (*io_addr - total) < min_bound) {
        return false;
    }

    uint32_t start = *io_addr - total;
    uint32_t len_word = (magic == BRCM_RANDOM_SEED_MAGIC)
                            ? aligned
                            : (aligned | ((aligned ^ 0xFFFFU) << 16));
    uint8_t footer[8];
    brcm_put_le32(footer + 0U, len_word);
    brcm_put_le32(footer + 4U, magic);
    brcm_tcm_write(dev, *io_addr - 8U, footer, sizeof(footer));
    *io_addr = start;
    return true;
}

brcm_status_t brcm_fw_upload_and_boot_ex(brcm_device_t           *dev,
                                         const brcm_fw_image_t   *fw,
                                         const uint8_t           *nvram_blob,
                                         size_t                   nvram_len,
                                         const uint8_t           *sig_data,
                                         size_t                   sig_len,
                                         uint32_t                 poll_limit,
                                         brcm_pcie_shared_info_t *out_shared)
{
    if (dev == NULL || !dev->initialized || dev->profile == NULL ||
        fw == NULL || fw->payload == NULL || fw->payload_len == 0U ||
        nvram_blob == NULL || out_shared == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    if (dev->profile->func != BRCM_FUNC_WLAN) {
        return BRCM_ERR_UNSUPPORTED;
    }

    /* Validate NVRAM inverted length token before touching hardware */
    uint32_t nvram_words = 0U;
    brcm_status_t st = brcm_nvram_verify_token(nvram_blob, nvram_len, &nvram_words);
    if (st != BRCM_OK) {
        return st;
    }
    uint32_t nvram_token = brcm_get_le32(nvram_blob + nvram_len - 4U);

    /*
     * Upstream Linux brcmf_pcie_adjust_ramsize(): some firmwares carry a
     * "SMAR" (0x534D4152) marker at offset 0x6C followed by the active RAM size.
     */
    if (fw->payload_len >= 0x74U &&
        brcm_get_le32(fw->payload + 0x6CU) == 0x534D4152U) {
        uint32_t fw_ramsize = brcm_get_le32(fw->payload + 0x70U);
        if (fw_ramsize >= 0x00080000U && fw_ramsize <= 0x00400000U &&
            dev->tcm_base <= dev->bar2_size &&
            fw_ramsize <= (dev->bar2_size - dev->tcm_base)) {
            dev->tcm_size = fw_ramsize;
        }
    }

    /* Ensure firmware + NVRAM fit cleanly inside BAR2 TCM [tcm_base, tcm_base + tcm_size) */
    uint32_t tcm_base = dev->tcm_base;
    uint32_t tcm_size = dev->tcm_size;
    if (tcm_base > dev->bar2_size || tcm_size > (dev->bar2_size - tcm_base)) {
        return BRCM_ERR_NO_SPACE;
    }
    if (fw->payload_len > tcm_size || nvram_len > tcm_size ||
        dev->profile->fw_load_offset > tcm_size) {
        return BRCM_ERR_NO_SPACE;
    }
    uint32_t nvram_ram_off = tcm_size - (uint32_t)nvram_len;
    if ((uint64_t)dev->profile->fw_load_offset + (uint64_t)fw->payload_len >
        (uint64_t)nvram_ram_off) {
        return BRCM_ERR_NO_SPACE;
    }

    uint32_t fw_bar2_off    = tcm_base + dev->profile->fw_load_offset;
    uint32_t nvram_bar2_off = tcm_base + nvram_ram_off;
    uint32_t shared_ptr_off = tcm_base + tcm_size - 4U;

    /* 0. Ensure PCIe2 BAR2 window config (0x4E0) is synchronized before touching TCM */
    st = brcm_pcie_sync_bar2_config(dev);
    if (st != BRCM_OK) {
        return st;
    }

    /* 1. Halt the ARM core cleanly (matches brcmf_pcie_enter_download_state) */
    st = brcm_chip_reset_for_fw(dev);
    if (st != BRCM_OK) {
        return st;
    }

    /* Match Linux brcmf_pcie_enter_download_state: mask/clear PCIe2 mailbox interrupts,
     * clear legacy INTx PCI config mask (0x94 = 0), and ack TLCNTRL_5 link errors so
     * MSI delivery is never masked or collided with legacy INTx routing. */
    {
        uint32_t mb_mask_addr = dev->pcie2_core_base + brcm_pcie2_mb_mask_off(dev);
        uint32_t mb_int_addr  = dev->pcie2_core_base + brcm_pcie2_mb_int_off(dev);
        brcm_bp_write32(dev, mb_mask_addr, 0U);
        uint32_t stale = brcm_bp_read32(dev, mb_int_addr);
        if (stale != 0U && stale != 0xFFFFFFFFU) {
            brcm_bp_write32(dev, mb_int_addr, stale);
        }
        if (dev->ops->cfg_write32 != NULL) {
            dev->ops->cfg_write32(dev->ops_ctx, BRCM_PCIE_CFG_INTMASK, 0U);
        }
        brcm_bp_write32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGADDR,
                        BRCM_PCIE_CFGREG_TLCNTRL_5);
        brcm_bp_write32(dev, dev->pcie2_core_base + BRCM_PCIE2_CONFIGDATA, 0xFFFFFFFFU);
    }

    /* 2. Upload firmware binary into BAR2 + rambase (0x200000 on BCM4388C2, 0x740000 on BCM4387 C2) */
    brcm_tcm_write(dev, fw_bar2_off, fw->payload, fw->payload_len);
    if (dev->ops->barrier != NULL) {
        dev->ops->barrier(dev->ops_ctx);
    }
    /* Read-back verify first firmware word to catch unsynced/dead BAR2 TCM immediately */
    if (fw->payload_len >= 4U) {
        uint32_t expected_w0 = brcm_get_le32(fw->payload);
        uint32_t actual_w0   = dev->ops->bar2_read32(dev->ops_ctx, fw_bar2_off);
        if (actual_w0 != expected_w0) {
            return BRCM_ERR_HW_FAULT;
        }
    }

    /* 2b. Apply verified in-TCM firmware quirk patches (e.g. wlc_sup NULL check).
     * NEVER mutate firmware TCM bytes when an Apple secure-boot .sig signature is
     * present (BCM4388+ ROM verifies cryptographic signature over the FW image). */
    bool has_sig = (sig_data != NULL && sig_len > 0U);
    uint32_t applied_quirks = 0U;
    if (!has_sig) {
        applied_quirks = brcm_fw_apply_quirk_patches(dev,
                                                     fw_bar2_off,
                                                     fw->payload,
                                                     fw->payload_len);
    }

    /* 3. Clear RAM top-4 and upload NVRAM blob at BAR2 + rambase + ramsize - nvram_len */
    dev->ops->bar2_write32(dev->ops_ctx, shared_ptr_off, 0U);
    brcm_tcm_write(dev, nvram_bar2_off, nvram_blob, nvram_len);

    /*
     * 3b. Apple WCC_SEED chips (BCM4378/BCM4387/BCM4388, AsahiLinux brcmf_pcie_populate_footers):
     *   - Write 256-byte PRNG seed + rTLV footer { len=0x100, magic=0xFEEDC0DE } below NVRAM.
     *   - If an Apple .sig signature blob is present (BCM4388+ secure boot), append the
     *     SIG (0xFEEDFE51), VSTATUS (0xFEEDFE54), MEMMAP (0xFEEDFE53) and END (0xFEED0E2D)
     *     reverse-TLVs, zero unused TCM, and set skip_reset_vector = true so ROM boots it.
     */
    uint32_t footer_addr = nvram_bar2_off;
    if (dev->profile->chip_id == BRCM_CHIP_ID_4378 ||
        dev->profile->chip_id == BRCM_CHIP_ID_4387 ||
        dev->profile->chip_id == BRCM_CHIP_ID_4388) {
        uint32_t fw_end = fw_bar2_off + (uint32_t)fw->payload_len;
        uint32_t heap_start = (fw_end + BRCM_BL_HEAP_START_GAP + 3U) & ~3U;
        uint32_t heap_end = heap_start + BRCM_BL_HEAP_SIZE;
        uint32_t min_bound = has_sig ? heap_end : fw_end;

        if (nvram_ram_off >= (uint32_t)(dev->profile->fw_load_offset + fw->payload_len + 264U) &&
            footer_addr >= min_bound + 264U) {
            uint8_t seed_block[BRCM_RANDOM_SEED_LENGTH];
            uint32_t s = 0xA5C35A3CU ^ fw->reset_vec_word ^ nvram_token;
            for (uint32_t i = 0U; i < BRCM_RANDOM_SEED_LENGTH; i++) {
                s ^= s << 13;
                s ^= s >> 17;
                s ^= s << 5;
                seed_block[i] = (uint8_t)(s & 0xFFU);
            }
            if (brcm_alloc_rtlv(dev, min_bound, &footer_addr,
                                BRCM_RANDOM_SEED_MAGIC, BRCM_RANDOM_SEED_LENGTH)) {
                brcm_tcm_write(dev, footer_addr, seed_block, sizeof(seed_block));
            }
        }

        if (has_sig) {
            uint32_t sig_end = footer_addr;
            if (!brcm_alloc_rtlv(dev, min_bound, &footer_addr, BRCM_FW_SIG_MAGIC, sig_len)) {
                return BRCM_ERR_NO_SPACE;
            }
            uint32_t sig_start = footer_addr;
            size_t sig_aligned = (sig_len + 3U) & ~3U;
            brcm_tcm_write(dev, sig_start, sig_data, sig_len);
            if (sig_aligned > sig_len) {
                brcm_tcm_zero(dev, sig_start + (uint32_t)sig_len, sig_aligned - sig_len);
            }

            uint32_t vstatus_end = footer_addr;
            if (!brcm_alloc_rtlv(dev, min_bound, &footer_addr,
                                 BRCM_VSTATUS_MAGIC, BRCM_VSTATUS_SIZE)) {
                return BRCM_ERR_NO_SPACE;
            }
            uint32_t vstatus_start = footer_addr;
            brcm_tcm_zero(dev, vstatus_start, BRCM_VSTATUS_SIZE);

            if (!brcm_alloc_rtlv(dev, min_bound, &footer_addr,
                                 BRCM_MEMMAP_MAGIC, BRCM_FW_MEMMAP_WIRE_SIZE)) {
                return BRCM_ERR_NO_SPACE;
            }
            uint8_t memmap[BRCM_FW_MEMMAP_WIRE_SIZE];
            brcm_memzero(memmap, sizeof(memmap));
            /* Struct brcmf_fw_memmap regions (88B): vstatus@32, fw@40, sig@48, heap@56 */
            brcm_put_le32(memmap + 32U, vstatus_start);
            brcm_put_le32(memmap + 36U, vstatus_end);
            brcm_put_le32(memmap + 40U, fw_bar2_off);
            brcm_put_le32(memmap + 44U, fw_end);
            brcm_put_le32(memmap + 48U, sig_start);
            brcm_put_le32(memmap + 52U, sig_end);
            brcm_put_le32(memmap + 56U, heap_start);
            brcm_put_le32(memmap + 60U, heap_end);
            brcm_tcm_write(dev, footer_addr, memmap, sizeof(memmap));

            if (!brcm_alloc_rtlv(dev, min_bound, &footer_addr, BRCM_END_MAGIC, 0U)) {
                return BRCM_ERR_NO_SPACE;
            }

            if (footer_addr > fw_end) {
                brcm_tcm_zero(dev, fw_end, (size_t)(footer_addr - fw_end));
            }
            dev->skip_reset_vector = true;
        }
    }

    if (dev->ops->barrier != NULL) {
        dev->ops->barrier(dev->ops_ctx);
    }

    /* 4. Release ARM core (skips BAR2+0 write when skip_reset_vector / ROM-at-0 is active) */
    st = brcm_chip_start_fw(dev, fw->reset_vec_word);
    if (st != BRCM_OK) {
        return st;
    }

    /*
     * 5. Poll BAR2 + rambase + ramsize - 4 until firmware overwrites the NVRAM length
     *    token with a valid absolute TCM pointer to brcm_pcie_shared_info_t.
     */
    uint32_t shared_addr     = 0U;
    uint32_t max_polls       = (poll_limit == 0U) ? 5000U : poll_limit;
    uint32_t link_down_reads = 0U;

    for (uint32_t i = 0; i < max_polls; i++) {
        uint32_t val = dev->ops->bar2_read32(dev->ops_ctx, shared_ptr_off);
        if (val == 0xFFFFFFFFU) {
            if (++link_down_reads >= 8U) {
                return BRCM_ERR_HW_FAULT;
            }
        } else {
            link_down_reads = 0U;
            if (val != 0U && val != nvram_token &&
                brcm_tcm_addr_valid(dev, val, BRCM_PCIE_SHARED_INFO_WIRE_SIZE, NULL)) {
                shared_addr = val;
                break;
            }
        }
        if (dev->ops->stall_us != NULL) {
            dev->ops->stall_us(dev->ops_ctx, 1000U);
        }
    }

    if (shared_addr == 0U) {
        return BRCM_ERR_TIMEOUT;
    }

    /* 6. Parse shared-info and ring-info structures from BAR2 + shared_addr */
    st = brcm_fw_read_shared_info(dev, shared_addr, out_shared);
    if (st == BRCM_OK) {
        out_shared->quirk_patches = applied_quirks;
    }
    return st;
}

brcm_status_t brcm_fw_upload_and_boot(brcm_device_t           *dev,
                                      const brcm_fw_image_t   *fw,
                                      const uint8_t           *nvram_blob,
                                      size_t                   nvram_len,
                                      uint32_t                 poll_limit,
                                      brcm_pcie_shared_info_t *out_shared)
{
    return brcm_fw_upload_and_boot_ex(dev, fw, nvram_blob, nvram_len,
                                      NULL, 0U, poll_limit, out_shared);
}

const char *brcm_fw_chip_prefix(uint16_t chip_id)
{
    switch (chip_id) {
    case BRCM_CHIP_ID_4378: return "brcmfmac4378b1-pcie";
    case BRCM_CHIP_ID_4387: return "brcmfmac4387c2-pcie";
    case BRCM_CHIP_ID_4388: return "brcmfmac4388c2-pcie";
    default:                return "brcmfmac4387c2-pcie";
    }
}

/* ==========================================================================
 * Multi-Board BCM4388 (M4 + M3) Codename & Candidate Path Resolution
 * ========================================================================== */

static const char * const k_brcm_4388_codenames[BRCM_4388_CODENAME_COUNT] = {
    "hostomel",
    "kos",
    "bali",
    "bally",
    "kyiv",
    "kahului",
    "kaikoura"
};

static char brcm_ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

static size_t brcm_cstr_len(const char *s)
{
    size_t n = 0U;
    if (s == NULL) {
        return 0U;
    }
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static bool brcm_ascii_ieq(const char *a, const char *b)
{
    size_t i = 0U;
    if (a == NULL || b == NULL) {
        return false;
    }
    while (a[i] != '\0' && b[i] != '\0') {
        if (brcm_ascii_lower(a[i]) != brcm_ascii_lower(b[i])) {
            return false;
        }
        i++;
    }
    return a[i] == '\0' && b[i] == '\0';
}

static bool brcm_ascii_istarts_with(const char *s, const char *prefix)
{
    size_t i = 0U;
    if (s == NULL || prefix == NULL) {
        return false;
    }
    while (prefix[i] != '\0') {
        if (s[i] == '\0' || brcm_ascii_lower(s[i]) != brcm_ascii_lower(prefix[i])) {
            return false;
        }
        i++;
    }
    return true;
}

static void brcm_sanitize_codename(const char *raw,
                                   char        out[BRCM_CODENAME_MAX_LEN])
{
    size_t pos = 0U;
    size_t out_pos = 0U;

    out[0] = '\0';
    if (raw == NULL) {
        return;
    }

    while (raw[pos] == ' ' || raw[pos] == '\t') {
        pos++;
    }
    if (brcm_ascii_istarts_with(raw + pos, "apple,")) {
        pos += 6U;
    }

    while (raw[pos] != '\0' && out_pos + 1U < BRCM_CODENAME_MAX_LEN) {
        char c = brcm_ascii_lower(raw[pos]);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out[out_pos++] = c;
        } else {
            break;
        }
        pos++;
    }
    while (out_pos > 0U && out[out_pos - 1U] == '-') {
        out_pos--;
    }
    out[out_pos] = '\0';
}

static void brcm_append_codename_unique(
    const char *candidate,
    char        out_list[BRCM_MAX_CODENAME_CANDIDATES][BRCM_CODENAME_MAX_LEN],
    size_t     *io_count)
{
    char clean[BRCM_CODENAME_MAX_LEN];

    if (candidate == NULL || io_count == NULL || *io_count >= BRCM_MAX_CODENAME_CANDIDATES) {
        return;
    }
    brcm_sanitize_codename(candidate, clean);
    if (clean[0] == '\0') {
        return;
    }
    for (size_t i = 0U; i < *io_count; i++) {
        if (brcm_ascii_ieq(out_list[i], clean)) {
            return;
        }
    }
    brcm_memcpy(out_list[*io_count], clean, brcm_cstr_len(clean) + 1U);
    (*io_count)++;
}

static const char *brcm_4388_smbios_hint(const char *smbios_product,
                                         const char *smbios_sku)
{
    if (smbios_sku != NULL) {
        if (brcm_ascii_istarts_with(smbios_sku, "j616") ||
            brcm_ascii_istarts_with(smbios_sku, "j614") ||
            brcm_ascii_istarts_with(smbios_sku, "j514") ||
            brcm_ascii_istarts_with(smbios_sku, "j516")) {
            return "hostomel";
        }
        if (brcm_ascii_istarts_with(smbios_sku, "j604") ||
            brcm_ascii_istarts_with(smbios_sku, "j613") ||
            brcm_ascii_istarts_with(smbios_sku, "j713") ||
            brcm_ascii_istarts_with(smbios_sku, "j504") ||
            brcm_ascii_istarts_with(smbios_sku, "j513")) {
            return "bali";
        }
        if (brcm_ascii_istarts_with(smbios_sku, "j715")) {
            return "kos";
        }
        if (brcm_ascii_istarts_with(smbios_sku, "j615") ||
            brcm_ascii_istarts_with(smbios_sku, "j515")) {
            return "bally";
        }
        if (brcm_ascii_istarts_with(smbios_sku, "j623") ||
            brcm_ascii_istarts_with(smbios_sku, "j624") ||
            brcm_ascii_istarts_with(smbios_sku, "j433") ||
            brcm_ascii_istarts_with(smbios_sku, "j434")) {
            return "kyiv";
        }
        if (brcm_ascii_istarts_with(smbios_sku, "j773")) {
            return "kahului";
        }
        if (brcm_ascii_istarts_with(smbios_sku, "j575")) {
            return "kaikoura";
        }
    }

    if (smbios_product != NULL) {
        if (brcm_ascii_ieq(smbios_product, "Mac16,5") ||
            brcm_ascii_ieq(smbios_product, "Mac16,6") ||
            brcm_ascii_ieq(smbios_product, "Mac16,7") ||
            brcm_ascii_ieq(smbios_product, "Mac16,8") ||
            brcm_ascii_ieq(smbios_product, "Mac15,6") ||
            brcm_ascii_ieq(smbios_product, "Mac15,7") ||
            brcm_ascii_ieq(smbios_product, "Mac15,8") ||
            brcm_ascii_ieq(smbios_product, "Mac15,9") ||
            brcm_ascii_ieq(smbios_product, "Mac15,10") ||
            brcm_ascii_ieq(smbios_product, "Mac15,11")) {
            return "hostomel";
        }
        if (brcm_ascii_ieq(smbios_product, "Mac16,1") ||
            brcm_ascii_ieq(smbios_product, "Mac16,12") ||
            brcm_ascii_ieq(smbios_product, "Mac15,3") ||
            brcm_ascii_ieq(smbios_product, "Mac15,12")) {
            return "bali";
        }
        if (brcm_ascii_ieq(smbios_product, "Mac16,13")) {
            return "kos";
        }
        if (brcm_ascii_ieq(smbios_product, "Mac15,13")) {
            return "bally";
        }
        if (brcm_ascii_ieq(smbios_product, "Mac16,2") ||
            brcm_ascii_ieq(smbios_product, "Mac16,3") ||
            brcm_ascii_ieq(smbios_product, "Mac15,4") ||
            brcm_ascii_ieq(smbios_product, "Mac15,5")) {
            return "kyiv";
        }
        if (brcm_ascii_ieq(smbios_product, "Mac16,10") ||
            brcm_ascii_ieq(smbios_product, "Mac16,11")) {
            return "kahului";
        }
        if (brcm_ascii_ieq(smbios_product, "Mac16,9")) {
            return "kaikoura";
        }
    }
    return NULL;
}

const char * const *brcm_fw_4388_codename_list(size_t *out_count)
{
    if (out_count != NULL) {
        *out_count = BRCM_4388_CODENAME_COUNT;
    }
    return k_brcm_4388_codenames;
}

size_t brcm_fw_resolve_4388_codenames(
    const char *reg_codename,
    const char *smbios_product,
    const char *smbios_sku,
    const char *acpi_hint,
    char        out_list[BRCM_MAX_CODENAME_CANDIDATES][BRCM_CODENAME_MAX_LEN])
{
    size_t count = 0U;

    if (out_list == NULL) {
        return 0U;
    }
    brcm_memzero(out_list, BRCM_MAX_CODENAME_CANDIDATES * BRCM_CODENAME_MAX_LEN);

    /* 1. Explicit registry BoardCodename override */
    brcm_append_codename_unique(reg_codename, out_list, &count);

    /* 2. ACPI / DeviceTree hint */
    brcm_append_codename_unique(acpi_hint, out_list, &count);

    /* 3. SMBIOS model/SKU hint */
    brcm_append_codename_unique(brcm_4388_smbios_hint(smbios_product, smbios_sku),
                                out_list, &count);

    /* 4. M4 + M3 BCM4388 codename priority list */
    for (size_t i = 0U; i < BRCM_4388_CODENAME_COUNT; i++) {
        brcm_append_codename_unique(k_brcm_4388_codenames[i], out_list, &count);
    }

    return count;
}

static bool brcm_buf_append(char *buf, size_t cap, size_t *io_pos, const char *seg)
{
    size_t n = brcm_cstr_len(seg);
    if (*io_pos + n >= cap) {
        return false;
    }
    if (n > 0U) {
        brcm_memcpy(buf + *io_pos, seg, n);
        *io_pos += n;
    }
    buf[*io_pos] = '\0';
    return true;
}

static bool brcm_probe_fmt_1(
    const char           *p0,
    const char           *p1,
    const char           *p2,
    brcm_fw_path_probe_fn probe_fn,
    void                 *probe_ctx,
    char                 *out_matched,
    size_t                out_cap)
{
    char path[BRCM_FW_PATH_MAX_CHARS];
    size_t pos = 0U;
    path[0] = '\0';

    if (!brcm_buf_append(path, sizeof(path), &pos, p0) ||
        !brcm_buf_append(path, sizeof(path), &pos, p1) ||
        !brcm_buf_append(path, sizeof(path), &pos, p2)) {
        return false;
    }
    if (probe_fn(path, probe_ctx)) {
        if (out_matched != NULL && out_cap > 0U) {
            size_t copy_len = (pos < out_cap - 1U) ? pos : (out_cap - 1U);
            brcm_memcpy(out_matched, path, copy_len);
            out_matched[copy_len] = '\0';
        }
        return true;
    }
    return false;
}

static bool brcm_probe_fmt_5(
    const char           *p0,
    const char           *p1,
    const char           *p2,
    const char           *p3,
    const char           *p4,
    brcm_fw_path_probe_fn probe_fn,
    void                 *probe_ctx,
    char                 *out_matched,
    size_t                out_cap)
{
    char path[BRCM_FW_PATH_MAX_CHARS];
    size_t pos = 0U;
    path[0] = '\0';

    if (!brcm_buf_append(path, sizeof(path), &pos, p0) ||
        !brcm_buf_append(path, sizeof(path), &pos, p1) ||
        !brcm_buf_append(path, sizeof(path), &pos, p2) ||
        !brcm_buf_append(path, sizeof(path), &pos, p3) ||
        !brcm_buf_append(path, sizeof(path), &pos, p4)) {
        return false;
    }
    if (probe_fn(path, probe_ctx)) {
        if (out_matched != NULL && out_cap > 0U) {
            size_t copy_len = (pos < out_cap - 1U) ? pos : (out_cap - 1U);
            brcm_memcpy(out_matched, path, copy_len);
            out_matched[copy_len] = '\0';
        }
        return true;
    }
    return false;
}

static bool brcm_probe_4388_blob_for_codename(
    brcm_fw_blob_kind_t   kind,
    const char           *c,
    brcm_fw_path_probe_fn probe_fn,
    void                 *probe_ctx,
    char                 *out_matched,
    size_t                out_cap)
{
    switch (kind) {
    case BRCM_FW_BLOB_WLAN_FW:
        return brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,", c, ".bin", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,", c, ".trx", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".bin", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".trx", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleFirmware\\brcmfmac4388c2-pcie.apple,", c, ".trx", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\host-active-bcm4388c2-", c, "\\wifi\\C-4388__s-C2\\", c, ".trx", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\bcm4388-c2\\wifi\\C-4388__s-C2\\", c, "", "", ".trx", probe_fn, probe_ctx, out_matched, out_cap);

    case BRCM_FW_BLOB_WLAN_SIG:
        return brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,", c, ".sig", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".sig", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleFirmware\\brcmfmac4388c2-pcie.apple,", c, ".sig", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\host-active-bcm4388c2-", c, "\\wifi\\C-4388__s-C2\\", c, ".sig", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\bcm4388-c2\\wifi\\C-4388__s-C2\\", c, "", "", ".sig", probe_fn, probe_ctx, out_matched, out_cap);

    case BRCM_FW_BLOB_WLAN_NVRAM:
        return brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,", c, ".txt", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".txt", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleFirmware\\brcmfmac4388c2-pcie.apple,", c, ".txt", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\host-active-bcm4388c2-", c, "\\wifi\\C-4388__s-C2\\P-", c, "_M-WLMT_V-u__m-4.9.txt", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\bcm4388-c2\\wifi\\C-4388__s-C2\\P-", c, "", "", "_M-WLMT_V-u__m-4.9.txt", probe_fn, probe_ctx, out_matched, out_cap);

    case BRCM_FW_BLOB_WLAN_CLM:
        return brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,", c, ".clmb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,", c, ".clm_blob", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".clmb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".clm_blob", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleFirmware\\brcmfmac4388c2-pcie.apple,", c, ".clmb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\host-active-bcm4388c2-", c, "\\wifi\\C-4388__s-C2\\", c, ".clmb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\bcm4388-c2\\wifi\\C-4388__s-C2\\", c, "", "", ".clmb", probe_fn, probe_ctx, out_matched, out_cap);

    case BRCM_FW_BLOB_WLAN_TXCAP:
        return brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,", c, ".txcb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,", c, ".txcap_blob", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".txcb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".txcap_blob", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleFirmware\\brcmfmac4388c2-pcie.apple,", c, ".txcb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\host-active-bcm4388c2-", c, "\\wifi\\C-4388__s-C2\\", c, ".txcb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_5("AppleWlanBt\\firmware\\bcm4388-c2\\wifi\\C-4388__s-C2\\", c, "", "", ".txcb", probe_fn, probe_ctx, out_matched, out_cap);

    case BRCM_FW_BLOB_BT_FW:
        return brcm_probe_fmt_1("brcm\\brcmbt4388c2-apple,", c, "-u.bin", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-apple,", c, "-u.bin", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmbt4388c2-apple,", c, ".bin", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-apple,", c, ".bin", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".bin", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleFirmware\\brcmfmac4388c2-pcie.apple,", c, ".bin", probe_fn, probe_ctx, out_matched, out_cap);

    case BRCM_FW_BLOB_BT_PTB:
        return brcm_probe_fmt_1("brcm\\brcmbt4388c2-apple,", c, "-u.ptb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-apple,", c, "-u.ptb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmbt4388c2-apple,", c, ".ptb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-apple,", c, ".ptb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("brcm\\brcmfmac4388c2-pcie.apple,", c, ".ptb", probe_fn, probe_ctx, out_matched, out_cap) ||
               brcm_probe_fmt_1("AppleFirmware\\brcmfmac4388c2-pcie.apple,", c, ".ptb", probe_fn, probe_ctx, out_matched, out_cap);
    }
    return false;
}

bool brcm_fw_find_4388_candidate(
    brcm_fw_blob_kind_t   kind,
    const char           *reg_codename,
    const char           *smbios_product,
    const char           *smbios_sku,
    const char           *acpi_hint,
    brcm_fw_path_probe_fn probe_fn,
    void                 *probe_ctx,
    char                 *out_matched,
    size_t                out_cap)
{
    char codenames[BRCM_MAX_CODENAME_CANDIDATES][BRCM_CODENAME_MAX_LEN];
    size_t n_codes;

    if (out_matched != NULL && out_cap > 0U) {
        out_matched[0] = '\0';
    }
    if (probe_fn == NULL) {
        return false;
    }

    n_codes = brcm_fw_resolve_4388_codenames(reg_codename, smbios_product,
                                             smbios_sku, acpi_hint, codenames);

    /* Phase 1: Codename-specific extracted & native paths in priority order */
    for (size_t i = 0U; i < n_codes; i++) {
        const char *c = codenames[i];
        if (brcm_probe_4388_blob_for_codename(kind, c, probe_fn, probe_ctx,
                                              out_matched, out_cap)) {
            return true;
        }
        /* Match Apple M4 Mac16,13 / J715 module-instance "-X0" sibling immediately after "kos" */
        if (brcm_ascii_ieq(c, "kos") &&
            brcm_probe_4388_blob_for_codename(kind, "kos-X0", probe_fn, probe_ctx,
                                              out_matched, out_cap)) {
            return true;
        }
    }

    /* Phase 2: Generic brcmfmac4388c2-pcie.* / brcmbt4388c2-* fallbacks */
    static const char * const k_gen_wlan_fw[] = {
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.bin",
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.trx",
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388a2-pcie.bin",
        "brcm\\brcmfmac4388c2-pcie.bin",
        "brcm\\brcmfmac4388c2-pcie.trx",
        "brcm\\brcmfmac4388a2-pcie.bin",
        "AppleFirmware\\brcmfmac4388c2-pcie.trx"
    };
    static const char * const k_gen_wlan_sig[] = {
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.sig",
        "brcm\\brcmfmac4388c2-pcie.sig",
        "AppleFirmware\\brcmfmac4388c2-pcie.sig"
    };
    static const char * const k_gen_wlan_nvram[] = {
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.txt",
        "brcm\\brcmfmac4388c2-pcie.txt",
        "AppleFirmware\\brcmfmac4388c2-pcie.txt"
    };
    static const char * const k_gen_wlan_clm[] = {
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.clmb",
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.clm_blob",
        "brcm\\brcmfmac4388c2-pcie.clmb",
        "brcm\\brcmfmac4388c2-pcie.clm_blob",
        "AppleFirmware\\brcmfmac4388c2-pcie.clmb"
    };
    static const char * const k_gen_wlan_txcap[] = {
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.txcb",
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.txcap_blob",
        "brcm\\brcmfmac4388c2-pcie.txcb",
        "brcm\\brcmfmac4388c2-pcie.txcap_blob",
        "AppleFirmware\\brcmfmac4388c2-pcie.txcb"
    };
    static const char * const k_gen_bt_fw[] = {
        "brcm\\brcmbt4388c2-pcie.bin",
        "AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-pcie.bin",
        "brcm\\brcmbt4388c2-apple.bin",
        "AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-apple.bin",
        "brcm\\brcmfmac4388c2-pcie.hcd",
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.hcd",
        "AppleFirmware\\brcmfmac4388c2-pcie.hcd"
    };
    static const char * const k_gen_bt_ptb[] = {
        "brcm\\brcmbt4388c2-pcie.ptb",
        "AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-pcie.ptb",
        "brcm\\brcmbt4388c2-apple.ptb",
        "AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-apple.ptb",
        "brcm\\brcmfmac4388c2-pcie.ptb",
        "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.ptb",
        "AppleFirmware\\brcmfmac4388c2-pcie.ptb"
    };

    const char * const *gen = NULL;
    size_t gen_cnt = 0U;
    switch (kind) {
    case BRCM_FW_BLOB_WLAN_FW:
        gen = k_gen_wlan_fw;
        gen_cnt = sizeof(k_gen_wlan_fw) / sizeof(k_gen_wlan_fw[0]);
        break;
    case BRCM_FW_BLOB_WLAN_SIG:
        gen = k_gen_wlan_sig;
        gen_cnt = sizeof(k_gen_wlan_sig) / sizeof(k_gen_wlan_sig[0]);
        break;
    case BRCM_FW_BLOB_WLAN_NVRAM:
        gen = k_gen_wlan_nvram;
        gen_cnt = sizeof(k_gen_wlan_nvram) / sizeof(k_gen_wlan_nvram[0]);
        break;
    case BRCM_FW_BLOB_WLAN_CLM:
        gen = k_gen_wlan_clm;
        gen_cnt = sizeof(k_gen_wlan_clm) / sizeof(k_gen_wlan_clm[0]);
        break;
    case BRCM_FW_BLOB_WLAN_TXCAP:
        gen = k_gen_wlan_txcap;
        gen_cnt = sizeof(k_gen_wlan_txcap) / sizeof(k_gen_wlan_txcap[0]);
        break;
    case BRCM_FW_BLOB_BT_FW:
        gen = k_gen_bt_fw;
        gen_cnt = sizeof(k_gen_bt_fw) / sizeof(k_gen_bt_fw[0]);
        break;
    case BRCM_FW_BLOB_BT_PTB:
        gen = k_gen_bt_ptb;
        gen_cnt = sizeof(k_gen_bt_ptb) / sizeof(k_gen_bt_ptb[0]);
        break;
    }

    for (size_t i = 0U; i < gen_cnt; i++) {
        if (brcm_probe_fmt_1(gen[i], "", "", probe_fn, probe_ctx, out_matched, out_cap)) {
            return true;
        }
    }
    return false;
}

brcm_status_t brcm_fw_stage_and_boot(brcm_device_t           *dev,
                                     const brcm_fw_bundle_t  *bundle,
                                     uint32_t                 poll_limit,
                                     brcm_pcie_shared_info_t *out_shared,
                                     brcm_fw_boot_diag_t     *out_diag)
{
    if (out_diag != NULL) {
        brcm_memzero(out_diag, sizeof(*out_diag));
        out_diag->state = BRCM_FW_STATE_UNLOADED;
        if (dev != NULL) {
            out_diag->chip_id  = dev->chip_id;
            out_diag->chip_rev = dev->chip_rev;
        }
    }

    if (dev == NULL || !dev->initialized || out_shared == NULL) {
        if (out_diag != NULL) {
            out_diag->last_status = BRCM_ERR_INVALID_ARG;
        }
        return BRCM_ERR_INVALID_ARG;
    }

    /* Graceful check 1: firmware image missing */
    if (bundle == NULL || bundle->fw_data == NULL || bundle->fw_len == 0U) {
        if (out_diag != NULL) {
            out_diag->state       = BRCM_FW_STATE_MISSING_FW;
            out_diag->last_status = BRCM_ERR_FW_MISSING;
        }
        return BRCM_ERR_FW_MISSING;
    }

    /* Graceful check 2: NVRAM calibration text missing */
    if (bundle->nvram_txt == NULL || bundle->nvram_txt_len == 0U) {
        if (out_diag != NULL) {
            out_diag->state       = BRCM_FW_STATE_MISSING_NVRAM;
            out_diag->last_status = BRCM_ERR_NVRAM_MISSING;
        }
        return BRCM_ERR_NVRAM_MISSING;
    }

    if (bundle->nvram_scratch == NULL || bundle->nvram_scratch_cap < 16U) {
        if (out_diag != NULL) {
            out_diag->last_status = BRCM_ERR_INVALID_ARG;
        }
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_fw_image_t fw_img;
    brcm_status_t st = brcm_fw_parse_image(bundle->fw_data, bundle->fw_len, &fw_img);
    if (st != BRCM_OK) {
        if (out_diag != NULL) {
            out_diag->state       = BRCM_FW_STATE_BAD_IMAGE;
            out_diag->last_status = st;
        }
        return st;
    }

    size_t nv_len = 0U;
    uint32_t nv_token = 0U;
    st = brcm_nvram_encode(bundle->nvram_txt,
                           bundle->nvram_txt_len,
                           bundle->nvram_scratch,
                           bundle->nvram_scratch_cap,
                           &nv_len,
                           &nv_token);
    if (st != BRCM_OK) {
        if (out_diag != NULL) {
            out_diag->state       = BRCM_FW_STATE_BAD_IMAGE;
            out_diag->last_status = st;
        }
        return st;
    }

    st = brcm_fw_upload_and_boot_ex(dev, &fw_img, bundle->nvram_scratch, nv_len,
                                    bundle->sig_data, bundle->sig_len,
                                    poll_limit, out_shared);
    if (st != BRCM_OK) {
        if (out_diag != NULL) {
            out_diag->state       = (st == BRCM_ERR_TIMEOUT) ? BRCM_FW_STATE_BOOT_TIMEOUT
                                                             : BRCM_FW_STATE_BAD_IMAGE;
            out_diag->last_status = st;
        }
        return st;
    }

    bool clm_ok = false;
    bool txcap_ok = false;
    brcm_blob_desc_t clm_desc;
    brcm_blob_desc_t txcap_desc;
    brcm_memzero(&clm_desc, sizeof(clm_desc));
    brcm_memzero(&txcap_desc, sizeof(txcap_desc));

    /* Optional CLM (.clmb) & TxCap (.txcb) blobs: validate if staged, never fail boot */
    if (bundle->clm_data != NULL && bundle->clm_len > 0U) {
        if (brcm_blob_validate(bundle->clm_data, bundle->clm_len,
                               BRCM_DLOAD_TYPE_CLM, &clm_desc) == BRCM_OK) {
            clm_ok = true;
        }
    }
    if (bundle->txcap_data != NULL && bundle->txcap_len > 0U) {
        if (brcm_blob_validate(bundle->txcap_data, bundle->txcap_len,
                               BRCM_DLOAD_TYPE_TXCAP, &txcap_desc) == BRCM_OK) {
            txcap_ok = true;
        }
    }

    if (out_diag != NULL) {
        out_diag->fwid          = out_shared->fwid;
        out_diag->quirk_patches = out_shared->quirk_patches;
        out_diag->has_sig       = (bundle->sig_data != NULL && bundle->sig_len > 0U);
        out_diag->has_clm       = clm_ok;
        out_diag->has_txcap     = txcap_ok;
        out_diag->clm_desc      = clm_desc;
        out_diag->txcap_desc    = txcap_desc;
        out_diag->state         = clm_ok ? BRCM_FW_STATE_READY : BRCM_FW_STATE_READY_NO_CLM;
        out_diag->last_status   = BRCM_OK;
    }

    return BRCM_OK;
}
