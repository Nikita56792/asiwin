/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_isp_fw.c - Freestanding Apple ISP Firmware & Sensor Calibration Loader
 *
 * Zero libc dependencies, zero floating-point operations, strict bounds checks.
 */

#include "apple_isp_fw.h"

/* ==========================================================================
 * Freestanding Internal Helpers (Zero libc)
 * ========================================================================== */

static void fw_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static void fw_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < len; ++i) {
        d[i] = s[i];
    }
}

static bool fw_memeq(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0u;
    for (size_t i = 0u; i < len; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

static bool fw_is_all_zero(const uint8_t *p, size_t len)
{
    uint8_t acc = 0u;
    for (size_t i = 0u; i < len; ++i) {
        acc |= p[i];
    }
    return acc == 0u;
}

static void fw_copy_ascii(char *dst, size_t dst_cap, const uint8_t *src, size_t src_len)
{
    size_t i = 0u;
    if (dst == NULL || dst_cap == 0u) {
        return;
    }
    if (src != NULL) {
        while ((i + 1u) < dst_cap && i < src_len && src[i] != 0u) {
            uint8_t ch = src[i];
            dst[i] = (ch >= 0x20u && ch <= 0x7Eu) ? (char)ch : '?';
            i++;
        }
    }
    dst[i] = '\0';
}

static uint16_t fw_rd_u16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static int16_t fw_rd_i16_le(const uint8_t *p)
{
    return (int16_t)fw_rd_u16_le(p);
}

static uint32_t fw_rd_u32_le(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static uint32_t fw_rd_u32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24u) |
           ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u) |
           ((uint32_t)p[3]);
}

static void fw_wr_u32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24u) & 0xFFu);
    p[1] = (uint8_t)((v >> 16u) & 0xFFu);
    p[2] = (uint8_t)((v >> 8u) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

/* ==========================================================================
 * 1. Integrity Primitives: IEEE 802.3 CRC32 & FIPS 180-4 SHA-256
 * ========================================================================== */

uint32_t apple_isp_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;

    if (data == NULL || len == 0u) {
        return 0u;
    }

    for (size_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (uint32_t bit = 0u; bit < 8u; ++bit) {
            uint32_t mask = ((crc & 1u) != 0u) ? 0xFFFFFFFFu : 0u;
            crc = (crc >> 1u) ^ (0xEDB88320u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint32_t sha256_rotr(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static const uint32_t g_sha256_k[64] = {
    0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u,
    0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
    0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u,
    0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
    0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu,
    0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
    0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u,
    0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
    0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u,
    0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
    0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u,
    0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
    0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u,
    0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
    0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u,
    0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u
};

static void sha256_compress(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;

    for (uint32_t i = 0u; i < 16u; ++i) {
        w[i] = fw_rd_u32_be(block + ((size_t)i * 4u));
    }
    for (uint32_t i = 16u; i < 64u; ++i) {
        uint32_t s0 = sha256_rotr(w[i - 15u], 7u) ^ sha256_rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        uint32_t s1 = sha256_rotr(w[i - 2u], 17u) ^ sha256_rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    a = state[0];
    b = state[1];
    c = state[2];
    d = state[3];
    e = state[4];
    f = state[5];
    g = state[6];
    h = state[7];

    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t s1 = sha256_rotr(e, 6u) ^ sha256_rotr(e, 11u) ^ sha256_rotr(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + s1 + ch + g_sha256_k[i] + w[i];
        uint32_t s0 = sha256_rotr(a, 2u) ^ sha256_rotr(a, 13u) ^ sha256_rotr(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

void apple_isp_sha256(const uint8_t *data, size_t len, uint8_t digest_out[APPLE_ISP_SHA256_BYTES])
{
    uint32_t state[8] = {
        0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
        0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u
    };
    uint8_t tail[64];
    size_t offset = 0u;
    size_t rem;
    uint64_t bit_len;

    if (digest_out == NULL) {
        return;
    }
    if (data == NULL) {
        len = 0u;
    }

    while (len - offset >= 64u) {
        sha256_compress(state, data + offset);
        offset += 64u;
    }

    rem = len - offset;
    fw_memzero(tail, sizeof(tail));
    if (rem > 0u) {
        fw_memcpy(tail, data + offset, rem);
    }
    tail[rem] = 0x80u;

    if (rem >= 56u) {
        sha256_compress(state, tail);
        fw_memzero(tail, sizeof(tail));
    }

    bit_len = (uint64_t)len * 8ULL;
    fw_wr_u32_be(tail + 56u, (uint32_t)(bit_len >> 32u));
    fw_wr_u32_be(tail + 60u, (uint32_t)(bit_len & 0xFFFFFFFFULL));
    sha256_compress(state, tail);

    for (uint32_t i = 0u; i < 8u; ++i) {
        fw_wr_u32_be(digest_out + ((size_t)i * 4u), state[i]);
    }
}

/* ==========================================================================
 * 2. Naming & Default Calibration Helpers
 * ========================================================================== */

const char *apple_isp_fw_filename(void)
{
    return "isp-fw.bin";
}

const char *apple_isp_setfile_filename(apple_isp_soc_id_t soc_id)
{
    switch (soc_id) {
    case APPLE_ISP_SOC_T8103:
        return "isp-setfile-j313.bin";
    case APPLE_ISP_SOC_T8112:
        return "isp-setfile-j413.bin";
    case APPLE_ISP_SOC_T6020:
        return "isp-setfile-j414.bin";
    case APPLE_ISP_SOC_T6021:
        return "isp-setfile-j416.bin";
    case APPLE_ISP_SOC_T8132:
        return "isp-setfile-j613.bin";
    case APPLE_ISP_SOC_T6040:
        return "isp-setfile-j614.bin";
    case APPLE_ISP_SOC_T6041:
        return "isp-setfile-j616.bin";
    default:
        return "isp-setfile-generic.bin";
    }
}

static const char *fw_board_id_for_soc(apple_isp_soc_id_t soc_id)
{
    switch (soc_id) {
    case APPLE_ISP_SOC_T8103:
        return "j313";
    case APPLE_ISP_SOC_T8112:
        return "j413";
    case APPLE_ISP_SOC_T6020:
        return "j414";
    case APPLE_ISP_SOC_T6021:
        return "j416";
    case APPLE_ISP_SOC_T8132:
        return "j613";
    case APPLE_ISP_SOC_T6040:
        return "j614";
    case APPLE_ISP_SOC_T6041:
        return "j616";
    default:
        return "";
    }
}

const char *apple_isp_fw_state_name(apple_isp_fw_state_t state)
{
    switch (state) {
    case APPLE_ISP_FW_MISSING:
        return "FW_MISSING";
    case APPLE_ISP_FW_INVALID:
        return "FW_INVALID";
    case APPLE_ISP_FW_LOADED_NO_CAL:
        return "FW_LOADED_NO_CAL";
    case APPLE_ISP_FW_READY:
        return "FW_READY";
    default:
        return "FW_UNKNOWN";
    }
}

void apple_isp_sensor_cal_default(const apple_isp_soc_profile_t *prof,
                                  apple_isp_sensor_cal_t *cal_out)
{
    if (cal_out == NULL) {
        return;
    }

    fw_memzero(cal_out, sizeof(*cal_out));
    cal_out->valid = false;
    cal_out->has_sensor_info = false;
    if (prof != NULL) {
        cal_out->soc_id        = (uint32_t)prof->soc_id;
        cal_out->native_width  = prof->max_width;
        cal_out->native_height = prof->max_height;
        cal_out->max_fps       = prof->max_fps;
    } else {
        cal_out->native_width  = APPLE_ISP_HD720_WIDTH;
        cal_out->native_height = APPLE_ISP_HD720_HEIGHT;
        cal_out->max_fps       = APPLE_ISP_DEFAULT_FPS;
    }
    cal_out->bit_depth   = 10u;
    cal_out->bayer_order = 0u; /* RGGB default */

    /* Neutral unity lens shading (256 = 1.0 in Q8.8) */
    cal_out->lens_shading.present           = false;
    cal_out->lens_shading.grid_width        = 1u;
    cal_out->lens_shading.grid_height       = 1u;
    cal_out->lens_shading.center_x_q8       = 128u;
    cal_out->lens_shading.center_y_q8       = 128u;
    cal_out->lens_shading.corner_gain_q8[0] = 256u;
    cal_out->lens_shading.corner_gain_q8[1] = 256u;
    cal_out->lens_shading.corner_gain_q8[2] = 256u;
    cal_out->lens_shading.corner_gain_q8[3] = 256u;
    cal_out->lens_shading.radial_poly_q8[0] = 256u;

    /* Neutral unity AWB gains (4096 = 1.0 in Q4.12) & identity 3x3 CCM (1024 = 1.0 in Q6.10) */
    cal_out->awb.present         = false;
    cal_out->awb.gain_r_q12      = 4096u;
    cal_out->awb.gain_gr_q12     = 4096u;
    cal_out->awb.gain_gb_q12     = 4096u;
    cal_out->awb.gain_b_q12      = 4096u;
    cal_out->awb.ref_temp_kelvin = 5500u;
    cal_out->awb.ccm_q10[0]      = 1024;
    cal_out->awb.ccm_q10[4]      = 1024;
    cal_out->awb.ccm_q10[8]      = 1024;

    /* Neutral zero black-level offset */
    cal_out->black_level.present      = false;
    cal_out->black_level.pedestal_max = 1023u;
}

/* ==========================================================================
 * 3. Apple ISP Firmware Container Parsers (IM4P / Mach-O 64 / Raw AISF)
 * ========================================================================== */

static bool der_read_tlv(const uint8_t *buf,
                         size_t limit,
                         size_t *cursor,
                         uint8_t *tag_out,
                         size_t *val_off_out,
                         size_t *val_len_out)
{
    size_t pos;
    uint8_t tag;
    uint8_t len_byte;
    size_t val_len = 0u;

    if (buf == NULL || cursor == NULL || tag_out == NULL ||
        val_off_out == NULL || val_len_out == NULL) {
        return false;
    }
    pos = *cursor;
    if (pos > limit || (limit - pos) < 2u) {
        return false;
    }

    tag = buf[pos++];
    len_byte = buf[pos++];

    if ((len_byte & 0x80u) == 0u) {
        val_len = (size_t)len_byte;
    } else {
        uint8_t num_octets = (uint8_t)(len_byte & 0x7Fu);
        if (num_octets == 0u || num_octets > 4u || (limit - pos) < (size_t)num_octets) {
            return false;
        }
        for (uint8_t i = 0u; i < num_octets; ++i) {
            val_len = (val_len << 8u) | (size_t)buf[pos++];
        }
    }

    if (val_len > (limit - pos)) {
        return false;
    }

    *tag_out     = tag;
    *val_off_out = pos;
    *val_len_out = val_len;
    *cursor      = pos + val_len;
    return true;
}

static apple_isp_status_t fw_parse_im4p(const uint8_t *data,
                                        size_t len,
                                        apple_isp_fw_info_t *info_out)
{
    size_t cursor = 0u;
    uint8_t tag = 0u;
    size_t seq_off = 0u;
    size_t seq_len = 0u;
    size_t seq_end;
    size_t inner;

    uint8_t elem_tag = 0u;
    size_t elem_off = 0u;
    size_t elem_len = 0u;

    /* Outer ASN.1 SEQUENCE (0x30) */
    if (!der_read_tlv(data, len, &cursor, &tag, &seq_off, &seq_len) || tag != 0x30u) {
        return APPLE_ISP_ERR_PROTO;
    }
    seq_end = seq_off + seq_len;
    inner = seq_off;

    /* Element 1: IA5String "IM4P" (tag 0x16) */
    if (!der_read_tlv(data, seq_end, &inner, &elem_tag, &elem_off, &elem_len) ||
        elem_tag != 0x16u || elem_len != 4u) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (data[elem_off + 0u] != (uint8_t)'I' ||
        data[elem_off + 1u] != (uint8_t)'M' ||
        data[elem_off + 2u] != (uint8_t)'4' ||
        data[elem_off + 3u] != (uint8_t)'P') {
        return APPLE_ISP_ERR_PROTO;
    }

    /* Element 2: IA5String 4-byte payload type (e.g. "ispf", "cisp", "ispc") */
    if (!der_read_tlv(data, seq_end, &inner, &elem_tag, &elem_off, &elem_len) ||
        elem_tag != 0x16u || elem_len != 4u) {
        return APPLE_ISP_ERR_PROTO;
    }
    fw_copy_ascii(info_out->im4p_type, sizeof(info_out->im4p_type), data + elem_off, elem_len);

    /* Element 3: IA5String description */
    if (!der_read_tlv(data, seq_end, &inner, &elem_tag, &elem_off, &elem_len) ||
        elem_tag != 0x16u) {
        return APPLE_ISP_ERR_PROTO;
    }
    fw_copy_ascii(info_out->im4p_desc, sizeof(info_out->im4p_desc), data + elem_off, elem_len);

    /* Element 4: OCTET STRING payload (tag 0x04) */
    if (!der_read_tlv(data, seq_end, &inner, &elem_tag, &elem_off, &elem_len) ||
        elem_tag != 0x04u || elem_len == 0u) {
        return APPLE_ISP_ERR_PROTO;
    }

    info_out->format         = APPLE_ISP_FW_FMT_IM4P;
    info_out->total_size     = (uint32_t)len;
    info_out->payload_offset = (uint32_t)elem_off;
    info_out->payload_size   = (uint32_t)elem_len;
    info_out->payload_crc32  = apple_isp_crc32(data + elem_off, elem_len);
    apple_isp_sha256(data + elem_off, elem_len, info_out->payload_sha256);
    return APPLE_ISP_OK;
}

static apple_isp_status_t fw_parse_macho64(const uint8_t *data,
                                           size_t len,
                                           apple_isp_fw_info_t *info_out)
{
    uint32_t magic;
    uint32_t cputype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    size_t cmd_off;
    size_t cmds_end;

    if (len < 32u) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    magic      = fw_rd_u32_le(data + 0u);
    cputype    = fw_rd_u32_le(data + 4u);
    ncmds      = fw_rd_u32_le(data + 16u);
    sizeofcmds = fw_rd_u32_le(data + 20u);

    if (magic != APPLE_ISP_MACHO64_MAGIC) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (cputype != APPLE_ISP_MACHO_CPU_ARM64 && cputype != APPLE_ISP_MACHO_CPU_ARM64_32) {
        return APPLE_ISP_ERR_UNSUPPORTED;
    }
    if (ncmds == 0u || ncmds > 4096u) {
        return APPLE_ISP_ERR_PROTO;
    }
    if ((size_t)sizeofcmds > (len - 32u)) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    cmd_off  = 32u;
    cmds_end = 32u + (size_t)sizeofcmds;
    for (uint32_t i = 0u; i < ncmds; ++i) {
        uint32_t cmdsize;
        if (cmd_off > cmds_end || (cmds_end - cmd_off) < 8u) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        cmdsize = fw_rd_u32_le(data + cmd_off + 4u);
        if (cmdsize < 8u || (size_t)cmdsize > (cmds_end - cmd_off)) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        cmd_off += (size_t)cmdsize;
    }

    info_out->format         = APPLE_ISP_FW_FMT_MACHO64;
    info_out->total_size     = (uint32_t)len;
    info_out->payload_offset = 0u;
    info_out->payload_size   = (uint32_t)len;
    info_out->payload_crc32  = apple_isp_crc32(data, len);
    apple_isp_sha256(data, len, info_out->payload_sha256);
    return APPLE_ISP_OK;
}

static apple_isp_status_t fw_parse_raw(const uint8_t *data,
                                       size_t len,
                                       apple_isp_soc_id_t expected_soc,
                                       apple_isp_fw_info_t *info_out)
{
    uint32_t magic;
    uint32_t version;
    uint32_t soc_id;
    uint32_t fw_gen;
    uint32_t header_size;
    uint32_t payload_size;
    uint32_t flags;
    uint32_t expected_crc32;
    uint32_t actual_crc32;
    uint8_t  actual_sha256[APPLE_ISP_SHA256_BYTES];
    const uint8_t *payload;

    if (len < sizeof(apple_isp_raw_fw_hdr_t)) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    magic          = fw_rd_u32_le(data + 0u);
    version        = fw_rd_u32_le(data + 4u);
    soc_id         = fw_rd_u32_le(data + 8u);
    fw_gen         = fw_rd_u32_le(data + 12u);
    header_size    = fw_rd_u32_le(data + 16u);
    payload_size   = fw_rd_u32_le(data + 20u);
    flags          = fw_rd_u32_le(data + 24u);
    expected_crc32 = fw_rd_u32_le(data + 28u);

    if (magic != APPLE_ISP_RAW_FW_MAGIC || version != APPLE_ISP_RAW_FW_VERSION) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (header_size != (uint32_t)sizeof(apple_isp_raw_fw_hdr_t)) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (payload_size == 0u || (size_t)payload_size > (len - (size_t)header_size)) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (soc_id != 0u && expected_soc != APPLE_ISP_SOC_UNKNOWN &&
        soc_id != (uint32_t)expected_soc) {
        return APPLE_ISP_ERR_UNSUPPORTED;
    }

    payload = data + (size_t)header_size;
    actual_crc32 = apple_isp_crc32(payload, (size_t)payload_size);
    apple_isp_sha256(payload, (size_t)payload_size, actual_sha256);

    /* Mandatory integrity check: reject blobs that clear BOTH CRC32 & SHA-256 flags,
     * and always verify SHA-256 if the flag is set OR a non-zero header digest is present.
     */
    if ((flags & (APPLE_ISP_RAW_FW_FLAG_CRC32 | APPLE_ISP_RAW_FW_FLAG_SHA256)) == 0u) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (((flags & APPLE_ISP_RAW_FW_FLAG_CRC32) != 0u || expected_crc32 != 0u) &&
        actual_crc32 != expected_crc32) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (((flags & APPLE_ISP_RAW_FW_FLAG_SHA256) != 0u ||
         !fw_is_all_zero(data + 32u, APPLE_ISP_SHA256_BYTES)) &&
        !fw_memeq(actual_sha256, data + 32u, APPLE_ISP_SHA256_BYTES)) {
        return APPLE_ISP_ERR_PROTO;
    }

    info_out->format         = APPLE_ISP_FW_FMT_RAW;
    info_out->total_size     = (uint32_t)len;
    info_out->payload_offset = header_size;
    info_out->payload_size   = payload_size;
    info_out->soc_id         = soc_id;
    info_out->fw_gen         = fw_gen;
    info_out->payload_crc32  = actual_crc32;
    fw_memcpy(info_out->payload_sha256, actual_sha256, APPLE_ISP_SHA256_BYTES);
    return APPLE_ISP_OK;
}

apple_isp_status_t apple_isp_fw_parse_firmware(const uint8_t *data,
                                               size_t len,
                                               apple_isp_soc_id_t expected_soc,
                                               apple_isp_fw_info_t *info_out)
{
    uint32_t magic;

    if (info_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    fw_memzero(info_out, sizeof(*info_out));

    if (data == NULL || len < 4u || len > APPLE_ISP_FW_MAX_BYTES) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    /* Detect container format: IM4P DER SEQUENCE (0x30), Mach-O 64, or Raw AISF */
    if (data[0] == 0x30u) {
        return fw_parse_im4p(data, len, info_out);
    }

    magic = fw_rd_u32_le(data);
    if (magic == APPLE_ISP_MACHO64_MAGIC) {
        return fw_parse_macho64(data, len, info_out);
    }
    if (magic == APPLE_ISP_RAW_FW_MAGIC) {
        return fw_parse_raw(data, len, expected_soc, info_out);
    }

    return APPLE_ISP_ERR_PROTO;
}

/* ==========================================================================
 * 4. Per-Sensor CISP Setfile / Calibration TLV Parser
 * ========================================================================== */

apple_isp_status_t apple_isp_fw_parse_setfile(const uint8_t *data,
                                              size_t len,
                                              apple_isp_soc_id_t expected_soc,
                                              apple_isp_sensor_cal_t *cal_out,
                                              uint32_t *crc32_out,
                                              uint8_t sha256_out[APPLE_ISP_SHA256_BYTES])
{
    uint32_t magic;
    uint32_t version;
    uint32_t soc_id;
    uint32_t header_size;
    uint32_t tlv_bytes;
    uint32_t expected_tlv_count;
    uint32_t flags;
    uint32_t expected_crc32;
    uint32_t actual_crc32;
    uint8_t  actual_sha256[APPLE_ISP_SHA256_BYTES];
    const uint8_t *tlv_base;
    size_t pos = 0u;
    uint32_t parsed_records = 0u;
    apple_isp_sensor_cal_t cal;

    if (cal_out == NULL) {
        return APPLE_ISP_ERR_ARG;
    }
    if (data == NULL || len < sizeof(apple_isp_setfile_hdr_t) ||
        len > APPLE_ISP_SETFILE_MAX_BYTES) {
        return APPLE_ISP_ERR_BOUNDS;
    }

    magic              = fw_rd_u32_le(data + 0u);
    version            = fw_rd_u32_le(data + 4u);
    soc_id             = fw_rd_u32_le(data + 8u);
    header_size        = fw_rd_u32_le(data + 12u);
    tlv_bytes          = fw_rd_u32_le(data + 16u);
    expected_tlv_count = fw_rd_u32_le(data + 20u);
    flags              = fw_rd_u32_le(data + 24u);
    expected_crc32     = fw_rd_u32_le(data + 28u);

    if (magic != APPLE_ISP_SETFILE_MAGIC || version != APPLE_ISP_SETFILE_VERSION) {
        /* Also accept genuine raw Apple macOS CISP sensor setfiles (e.g. J413 isp_1921_01XX.dat:
         * 4-byte non-zero sensor/module ID followed by Apple CISP tag 0x1A 0x56 at offset +4). */
        if (len >= 1024u && magic != 0u && data[4] == 0x1Au && data[5] == 0x56u) {
            const apple_isp_soc_profile_t *prof =
                (expected_soc != APPLE_ISP_SOC_UNKNOWN)
                    ? apple_isp_find_profile_by_chip_id((uint32_t)expected_soc)
                    : NULL;
            const char *board_id = fw_board_id_for_soc(expected_soc);
            actual_crc32 = apple_isp_crc32(data, len);
            apple_isp_sha256(data, len, actual_sha256);
            if (crc32_out != NULL) {
                *crc32_out = actual_crc32;
            }
            if (sha256_out != NULL) {
                fw_memcpy(sha256_out, actual_sha256, APPLE_ISP_SHA256_BYTES);
            }
            apple_isp_sensor_cal_default(prof, &cal);
            cal.soc_id = (expected_soc != APPLE_ISP_SOC_UNKNOWN) ? (uint32_t)expected_soc : 0u;
            fw_copy_ascii(cal.board_id, sizeof(cal.board_id), (const uint8_t *)board_id, 15u);
            cal.valid  = true;
            fw_memcpy(cal_out, &cal, sizeof(cal));
            return APPLE_ISP_OK;
        }
        return APPLE_ISP_ERR_PROTO;
    }
    if (header_size != (uint32_t)sizeof(apple_isp_setfile_hdr_t)) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (tlv_bytes == 0u || (size_t)tlv_bytes > (len - (size_t)header_size)) {
        return APPLE_ISP_ERR_BOUNDS;
    }
    if (soc_id != 0u && expected_soc != APPLE_ISP_SOC_UNKNOWN &&
        soc_id != (uint32_t)expected_soc) {
        return APPLE_ISP_ERR_UNSUPPORTED;
    }

    tlv_base = data + (size_t)header_size;
    actual_crc32 = apple_isp_crc32(tlv_base, (size_t)tlv_bytes);
    apple_isp_sha256(tlv_base, (size_t)tlv_bytes, actual_sha256);

    if (crc32_out != NULL) {
        *crc32_out = actual_crc32;
    }
    if (sha256_out != NULL) {
        fw_memcpy(sha256_out, actual_sha256, APPLE_ISP_SHA256_BYTES);
    }

    /* Mandatory integrity check: reject setfiles that clear BOTH CRC32 & SHA-256 flags,
     * and always verify SHA-256 if the flag is set OR a non-zero header digest is present.
     */
    if ((flags & (APPLE_ISP_SETFILE_FLAG_CRC32 | APPLE_ISP_SETFILE_FLAG_SHA256)) == 0u) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (((flags & APPLE_ISP_SETFILE_FLAG_CRC32) != 0u || expected_crc32 != 0u) &&
        actual_crc32 != expected_crc32) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (((flags & APPLE_ISP_SETFILE_FLAG_SHA256) != 0u ||
         !fw_is_all_zero(data + 32u, APPLE_ISP_SHA256_BYTES)) &&
        !fw_memeq(actual_sha256, data + 32u, APPLE_ISP_SHA256_BYTES)) {
        return APPLE_ISP_ERR_PROTO;
    }

    apple_isp_sensor_cal_default(NULL, &cal);
    cal.soc_id = soc_id;

    while (pos < (size_t)tlv_bytes) {
        uint32_t rec_tag;
        uint32_t rec_len;
        const uint8_t *val;

        if (parsed_records >= APPLE_ISP_TLV_MAX_RECORDS) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        if ((size_t)tlv_bytes - pos < sizeof(apple_isp_tlv_hdr_t)) {
            return APPLE_ISP_ERR_BOUNDS;
        }

        rec_tag = fw_rd_u32_le(tlv_base + pos);
        rec_len = fw_rd_u32_le(tlv_base + pos + 4u);
        pos += sizeof(apple_isp_tlv_hdr_t);

        if ((size_t)rec_len > ((size_t)tlv_bytes - pos)) {
            return APPLE_ISP_ERR_BOUNDS;
        }
        val = tlv_base + pos;
        pos += (size_t)rec_len;
        parsed_records++;

        switch (rec_tag) {
        case APPLE_ISP_TLV_SENSOR_INFO:
            if (rec_len < 32u) {
                return APPLE_ISP_ERR_BOUNDS;
            }
            cal.native_width  = fw_rd_u32_le(val + 0u);
            cal.native_height = fw_rd_u32_le(val + 4u);
            cal.max_fps       = fw_rd_u32_le(val + 8u);
            cal.bit_depth     = fw_rd_u32_le(val + 12u);
            cal.bayer_order   = fw_rd_u32_le(val + 16u);
            fw_copy_ascii(cal.board_id, sizeof(cal.board_id), val + 20u, 12u);
            if (cal.native_width < APPLE_ISP_MIN_WIDTH ||
                cal.native_width > 16384u ||
                (cal.native_width & 1u) != 0u ||
                cal.native_height < APPLE_ISP_MIN_HEIGHT ||
                cal.native_height > 16384u ||
                (cal.native_height & 1u) != 0u ||
                cal.max_fps == 0u || cal.max_fps > 240u ||
                cal.bit_depth < 8u || cal.bit_depth > 16u ||
                cal.bayer_order > 3u) {
                return APPLE_ISP_ERR_PROTO;
            }
            cal.has_sensor_info = true;
            break;

        case APPLE_ISP_TLV_LENS_SHADING:
            if (rec_len < 24u) {
                return APPLE_ISP_ERR_BOUNDS;
            }
            cal.lens_shading.grid_width        = fw_rd_u16_le(val + 0u);
            cal.lens_shading.grid_height       = fw_rd_u16_le(val + 2u);
            cal.lens_shading.center_x_q8       = fw_rd_u16_le(val + 4u);
            cal.lens_shading.center_y_q8       = fw_rd_u16_le(val + 6u);
            cal.lens_shading.corner_gain_q8[0] = fw_rd_u16_le(val + 8u);
            cal.lens_shading.corner_gain_q8[1] = fw_rd_u16_le(val + 10u);
            cal.lens_shading.corner_gain_q8[2] = fw_rd_u16_le(val + 12u);
            cal.lens_shading.corner_gain_q8[3] = fw_rd_u16_le(val + 14u);
            cal.lens_shading.radial_poly_q8[0] = fw_rd_u16_le(val + 16u);
            cal.lens_shading.radial_poly_q8[1] = fw_rd_u16_le(val + 18u);
            cal.lens_shading.radial_poly_q8[2] = fw_rd_u16_le(val + 20u);
            cal.lens_shading.radial_poly_q8[3] = fw_rd_u16_le(val + 22u);
            if (cal.lens_shading.grid_width == 0u || cal.lens_shading.grid_height == 0u) {
                return APPLE_ISP_ERR_PROTO;
            }
            cal.lens_shading.present = true;
            break;

        case APPLE_ISP_TLV_AWB_CAL:
            if (rec_len < 32u) {
                return APPLE_ISP_ERR_BOUNDS;
            }
            cal.awb.gain_r_q12      = fw_rd_u16_le(val + 0u);
            cal.awb.gain_gr_q12     = fw_rd_u16_le(val + 2u);
            cal.awb.gain_gb_q12     = fw_rd_u16_le(val + 4u);
            cal.awb.gain_b_q12      = fw_rd_u16_le(val + 6u);
            cal.awb.ref_temp_kelvin = fw_rd_u32_le(val + 8u);
            for (uint32_t m = 0u; m < 9u; ++m) {
                cal.awb.ccm_q10[m] = fw_rd_i16_le(val + 12u + ((size_t)m * 2u));
            }
            if (cal.awb.gain_r_q12 == 0u || cal.awb.gain_gr_q12 == 0u ||
                cal.awb.gain_gb_q12 == 0u || cal.awb.gain_b_q12 == 0u) {
                return APPLE_ISP_ERR_PROTO;
            }
            cal.awb.present = true;
            break;

        case APPLE_ISP_TLV_BLACK_LEVEL:
            if (rec_len < 20u) {
                return APPLE_ISP_ERR_BOUNDS;
            }
            cal.black_level.offset_r     = fw_rd_u32_le(val + 0u);
            cal.black_level.offset_gr    = fw_rd_u32_le(val + 4u);
            cal.black_level.offset_gb    = fw_rd_u32_le(val + 8u);
            cal.black_level.offset_b     = fw_rd_u32_le(val + 12u);
            cal.black_level.pedestal_max = fw_rd_u32_le(val + 16u);
            if (cal.black_level.pedestal_max == 0u ||
                cal.black_level.offset_r > cal.black_level.pedestal_max ||
                cal.black_level.offset_gr > cal.black_level.pedestal_max ||
                cal.black_level.offset_gb > cal.black_level.pedestal_max ||
                cal.black_level.offset_b > cal.black_level.pedestal_max) {
                return APPLE_ISP_ERR_PROTO;
            }
            cal.black_level.present = true;
            break;

        default:
            /* Unknown vendor TLV: safely skipped */
            cal.unknown_tlv_count++;
            break;
        }
    }

    if (expected_tlv_count != 0u && parsed_records != expected_tlv_count) {
        return APPLE_ISP_ERR_PROTO;
    }
    if (!cal.has_sensor_info) {
        return APPLE_ISP_ERR_PROTO;
    }

    cal.tlv_count = parsed_records;
    cal.valid     = true;
    fw_memcpy(cal_out, &cal, sizeof(cal));
    return APPLE_ISP_OK;
}

/* ==========================================================================
 * 5. Graceful Non-Fatal Evaluator
 * ========================================================================== */

apple_isp_fw_state_t apple_isp_fw_evaluate(const apple_isp_soc_profile_t *prof,
                                           const uint8_t *fw_data,
                                           size_t fw_len,
                                           const uint8_t *cal_data,
                                           size_t cal_len,
                                           apple_isp_fw_diag_t *diag_out)
{
    apple_isp_fw_diag_t diag;
    apple_isp_soc_id_t expected_soc = (prof != NULL) ? prof->soc_id : APPLE_ISP_SOC_UNKNOWN;

    fw_memzero(&diag, sizeof(diag));
    apple_isp_sensor_cal_default(prof, &diag.cal);
    diag.fw_status  = APPLE_ISP_ERR_NO_HW;
    diag.cal_status = APPLE_ISP_ERR_NO_HW;

    /* 1. Evaluate ISP firmware blob (non-fatal if absent or invalid) */
    if (fw_data != NULL && fw_len > 0u) {
        diag.fw_present = true;
        diag.fw_status  = apple_isp_fw_parse_firmware(fw_data, fw_len, expected_soc, &diag.fw_info);
        diag.fw_valid   = (diag.fw_status == APPLE_ISP_OK);
    }

    /* 2. Evaluate per-sensor calibration setfile blob (non-fatal if absent or invalid) */
    if (cal_data != NULL && cal_len > 0u) {
        apple_isp_sensor_cal_t parsed_cal;
        diag.cal_present = true;
        diag.cal_size    = (cal_len <= UINT32_MAX) ? (uint32_t)cal_len : UINT32_MAX;
        diag.cal_status  = apple_isp_fw_parse_setfile(cal_data, cal_len, expected_soc,
                                                      &parsed_cal, &diag.cal_crc32, diag.cal_sha256);
        if (diag.cal_status == APPLE_ISP_OK) {
            diag.cal_valid = true;
            fw_memcpy(&diag.cal, &parsed_cal, sizeof(parsed_cal));
        }
    }

    /* 3. Compute overall non-fatal diagnostic state */
    if (!diag.fw_present) {
        diag.state = APPLE_ISP_FW_MISSING;
    } else if (!diag.fw_valid) {
        diag.state = APPLE_ISP_FW_INVALID;
    } else if (!diag.cal_valid) {
        diag.state = APPLE_ISP_FW_LOADED_NO_CAL;
    } else {
        diag.state = APPLE_ISP_FW_READY;
    }

    if (diag_out != NULL) {
        fw_memcpy(diag_out, &diag, sizeof(diag));
    }
    return diag.state;
}

apple_isp_fw_state_t apple_isp_fw_apply_preboot_probe(const apple_isp_soc_profile_t *prof,
                                                      const apple_isp_hw_probe_t *probe,
                                                      apple_isp_fw_diag_t *diag)
{
    if (diag == NULL) {
        return APPLE_ISP_FW_MISSING;
    }

    /* If a firmware blob was already staged on disk, keep its evaluation intact */
    if (diag->fw_present) {
        return diag->state;
    }

    if (probe == NULL) {
        return diag->state;
    }

    if (prof != NULL) {
        diag->fw_info.soc_id = (uint32_t)prof->soc_id;
        diag->fw_info.fw_gen = (uint32_t)prof->fw_gen;
    }
    /* Surface live silicon probe telemetry through GET_FW_DIAG without changing ABI */
    diag->fw_info.payload_crc32  = probe->asc_version;
    diag->fw_info.payload_offset = probe->coproc_control;
    diag->fw_info.payload_size   = probe->coproc_status;

    if (probe->warm_running) {
        diag->fw_present     = true;
        diag->fw_valid       = true;
        diag->fw_status      = APPLE_ISP_OK;
        diag->fw_info.format = APPLE_ISP_FW_FMT_PREBOOT;
        diag->state          = diag->cal_valid ? APPLE_ISP_FW_READY : APPLE_ISP_FW_LOADED_NO_CAL;
    } else {
        diag->fw_present = false;
        diag->fw_valid   = false;
        diag->fw_status  = probe->version_valid ? APPLE_ISP_ERR_STATE : APPLE_ISP_ERR_NO_HW;
        diag->state      = APPLE_ISP_FW_MISSING;
    }

    return diag->state;
}
