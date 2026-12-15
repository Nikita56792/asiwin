/** @file
  AsiWinBlackboxCore.c: Freestanding C11 implementation of ASIBB01\0 RAMOOPS
  crash record validation, AsiWinLastCrashInfo formatting, and strict
  \EFI\ASIWIN\boot.cfg parsing.

  Zero heap allocations, zero libc calls, zero unaligned typed reads.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "AsiWinBlackboxCore.h"

static const uint8_t  kBlackboxMagic[ASI_BLACKBOX_MAGIC_SIZE] = {
  'A', 'S', 'I', 'B', 'B', '0', '1', '\0'
};

/* IEEE 802.3 reflected CRC-32 nibble table (poly 0xEDB88320, 64 bytes ROM). */
static const uint32_t  kBbCrc32Table[16] = {
  0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
  0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
  0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
  0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
};

static uint32_t
bb_read_le32 (
  const uint8_t  *p
  )
{
  return ((uint32_t)p[0]) |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t
bb_read_le64 (
  const uint8_t  *p
  )
{
  return ((uint64_t)bb_read_le32 (p)) |
         ((uint64_t)bb_read_le32 (p + 4u) << 32);
}

static void
bb_write_le32 (
  uint8_t   *p,
  uint32_t  v
  )
{
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void
bb_write_le64 (
  uint8_t   *p,
  uint64_t  v
  )
{
  bb_write_le32 (p, (uint32_t)(v & 0xFFFFFFFFu));
  bb_write_le32 (p + 4u, (uint32_t)(v >> 32));
}

static void
bb_zero_bytes (
  uint8_t  *dst,
  size_t   len
  )
{
  size_t  i;

  for (i = 0u; i < len; i++) {
    dst[i] = 0u;
  }
}

static void
bb_copy_bytes (
  uint8_t        *dst,
  const uint8_t  *src,
  size_t         len
  )
{
  size_t  i;

  for (i = 0u; i < len; i++) {
    dst[i] = src[i];
  }
}

static int
bb_cmp_bytes (
  const uint8_t  *a,
  const uint8_t  *b,
  size_t         len
  )
{
  size_t  i;

  for (i = 0u; i < len; i++) {
    if (a[i] != b[i]) {
      return (a[i] < b[i]) ? -1 : 1;
    }
  }

  return 0;
}

static uint32_t
bb_calc_header_crc (
  const uint8_t  *hdr
  )
{
  uint8_t  tmp[ASI_BLACKBOX_HEADER_SIZE];

  bb_copy_bytes (tmp, hdr, ASI_BLACKBOX_HEADER_SIZE);
  bb_write_le32 (tmp + 0x18u, 0u);
  return asi_blackbox_crc32 (tmp, ASI_BLACKBOX_HEADER_SIZE);
}

uint32_t
asi_blackbox_crc32 (
  const uint8_t  *data,
  size_t         len
  )
{
  uint32_t  crc;
  size_t    i;

  crc = 0xFFFFFFFFu;
  if (data == NULL) {
    return 0u;
  }

  for (i = 0u; i < len; i++) {
    uint8_t  b;

    b   = data[i];
    crc = (crc >> 4) ^ kBbCrc32Table[(crc ^ (uint32_t)(b & 0x0Fu)) & 0x0Fu];
    crc = (crc >> 4) ^ kBbCrc32Table[(crc ^ (uint32_t)(b >> 4)) & 0x0Fu];
  }

  return crc ^ 0xFFFFFFFFu;
}

asi_bb_status_t
asi_blackbox_encode (
  const asi_blackbox_header_t  *hdr_fields,
  const uint8_t                *payload,
  size_t                       payload_len,
  uint8_t                      *out_buf,
  size_t                       out_cap,
  size_t                       *out_len
  )
{
  size_t    total_len;
  uint32_t  payload_crc;
  uint32_t  hdr_crc;

  if ((hdr_fields == NULL) || (out_buf == NULL) || (out_len == NULL)) {
    return ASI_BB_ERR_INVALID_ARG;
  }

  if ((payload_len > 0u) && (payload == NULL)) {
    return ASI_BB_ERR_INVALID_ARG;
  }

  if (payload_len > ASI_BLACKBOX_MAX_PAYLOAD_SIZE) {
    return ASI_BB_ERR_TOO_LARGE;
  }

  if (hdr_fields->active_slot > (uint32_t)ASI_BOOT_SLOT_B) {
    return ASI_BB_ERR_BAD_SLOT;
  }

  total_len = (size_t)ASI_BLACKBOX_HEADER_SIZE + payload_len;
  if (out_cap < total_len) {
    return ASI_BB_ERR_TOO_LARGE;
  }

  bb_zero_bytes (out_buf, ASI_BLACKBOX_HEADER_SIZE);
  if (payload_len > 0u) {
    bb_copy_bytes (out_buf + ASI_BLACKBOX_HEADER_SIZE, payload, payload_len);
  }

  payload_crc = (payload_len > 0u)
                  ? asi_blackbox_crc32 (out_buf + ASI_BLACKBOX_HEADER_SIZE, payload_len)
                  : 0u;

  bb_copy_bytes (out_buf, kBlackboxMagic, ASI_BLACKBOX_MAGIC_SIZE);
  bb_write_le32 (out_buf + 0x08u, ASI_BLACKBOX_VERSION);
  bb_write_le32 (out_buf + 0x0Cu, ASI_BLACKBOX_HEADER_SIZE);
  bb_write_le32 (out_buf + 0x10u, (uint32_t)payload_len);
  bb_write_le32 (out_buf + 0x14u, payload_crc);
  bb_write_le32 (out_buf + 0x18u, 0u);
  bb_write_le32 (out_buf + 0x1Cu, hdr_fields->crash_reason);
  bb_write_le64 (out_buf + 0x20u, hdr_fields->boot_seq);
  bb_write_le64 (out_buf + 0x28u, hdr_fields->timestamp_ticks);
  bb_write_le32 (out_buf + 0x30u, hdr_fields->active_slot);
  bb_write_le32 (out_buf + 0x34u, hdr_fields->boot_attempts);
  bb_write_le32 (out_buf + 0x38u, hdr_fields->flags);
  bb_write_le32 (out_buf + 0x3Cu, 0u);

  hdr_crc = bb_calc_header_crc (out_buf);
  bb_write_le32 (out_buf + 0x18u, hdr_crc);

  *out_len = total_len;
  return ASI_BB_OK;
}

static uint32_t
bb_crc32_zero_field (
  const uint8_t  *data,
  size_t         len,
  size_t         zero_off,
  size_t         zero_len
  )
{
  uint32_t  crc;
  size_t    i;

  crc = 0xFFFFFFFFu;
  if (data == NULL) {
    return 0u;
  }

  for (i = 0u; i < len; i++) {
    uint8_t  b;

    b   = ((i >= zero_off) && (i < (zero_off + zero_len))) ? 0u : data[i];
    crc = (crc >> 4) ^ kBbCrc32Table[(crc ^ (uint32_t)(b & 0x0Fu)) & 0x0Fu];
    crc = (crc >> 4) ^ kBbCrc32Table[(crc ^ (uint32_t)(b >> 4)) & 0x0Fu];
  }

  return crc ^ 0xFFFFFFFFu;
}

asi_bb_status_t
asi_blackbox_validate (
  const uint8_t          *buf,
  size_t                 buf_len,
  asi_blackbox_header_t  *out_hdr
  )
{
  uint32_t  version;
  uint32_t  hdr_size;

  if (buf == NULL) {
    return ASI_BB_ERR_INVALID_ARG;
  }

  if (buf_len < ASI_BLACKBOX_HEADER_SIZE) {
    return ASI_BB_ERR_TRUNCATED;
  }

  if (buf_len > ASI_BLACKBOX_MAX_RECORD_SIZE) {
    return ASI_BB_ERR_TOO_LARGE;
  }

  if (bb_cmp_bytes (buf, kBlackboxMagic, ASI_BLACKBOX_MAGIC_SIZE) != 0) {
    return ASI_BB_ERR_BAD_MAGIC;
  }

  version  = bb_read_le32 (buf + 0x08u);
  hdr_size = bb_read_le32 (buf + 0x0Cu);
  if (version != ASI_BLACKBOX_VERSION) {
    return ASI_BB_ERR_BAD_VERSION;
  }

  /* Path A: Full EL2 hv_blackbox_hdr_t record (header_size == 392 == 0x188). */
  if (hdr_size == ASI_BLACKBOX_EL2_HEADER_SIZE) {
    uint32_t  stored_crc;
    uint32_t  calc_crc;
    uint32_t  valid_crash;
    uint32_t  trace_count;
    uint32_t  log_len;

    if (buf_len < ASI_BLACKBOX_EL2_HEADER_SIZE) {
      return ASI_BB_ERR_TRUNCATED;
    }

    stored_crc = bb_read_le32 (buf + 0x10u);
    calc_crc   = bb_crc32_zero_field (buf, buf_len, 0x10u, 4u);
    if (stored_crc != calc_crc) {
      return ASI_BB_ERR_BAD_CRC;
    }

    valid_crash = bb_read_le32 (buf + 0x14u);
    if (valid_crash != 1u) {
      return ASI_BB_ERR_BAD_VERSION;
    }

    trace_count = bb_read_le32 (buf + 0x16Cu);
    log_len     = bb_read_le32 (buf + 0x174u);

    if (out_hdr != NULL) {
      bb_zero_bytes ((uint8_t *)out_hdr, sizeof (*out_hdr));
      out_hdr->version            = version;
      out_hdr->header_size        = hdr_size;
      out_hdr->payload_size       = (uint32_t)(buf_len - ASI_BLACKBOX_EL2_HEADER_SIZE);
      out_hdr->payload_crc32      = stored_crc;
      out_hdr->header_crc32       = stored_crc;
      out_hdr->boot_seq           = bb_read_le64 (buf + 0x18u);
      out_hdr->timestamp_ticks    = bb_read_le64 (buf + 0x20u);
      out_hdr->crash_reason       = bb_read_le32 (buf + 0x28u);
      out_hdr->crashing_cpu       = bb_read_le32 (buf + 0x2Cu);
      out_hdr->elr_el2            = bb_read_le64 (buf + 0x38u);
      out_hdr->esr_el2            = bb_read_le64 (buf + 0x40u);
      out_hdr->far_el2            = bb_read_le64 (buf + 0x48u);
      out_hdr->trace_count        = trace_count;
      out_hdr->log_len            = log_len;
      out_hdr->flags              = ASI_BLACKBOX_FLAG_SANITIZED;
      out_hdr->is_el2_full_record = true;
    }

    return ASI_BB_OK;
  }

  /* Path B: Compact 64-byte ASIBB01 envelope (dual CRC-32). */
  if (hdr_size != ASI_BLACKBOX_HEADER_SIZE) {
    return ASI_BB_ERR_BAD_VERSION;
  }

  {
    uint32_t  payload_size;
    uint32_t  stored_pcrc;
    uint32_t  stored_hcrc;
    uint32_t  calc_hcrc;
    uint32_t  calc_pcrc;
    uint32_t  active_slot;

    stored_hcrc = bb_read_le32 (buf + 0x18u);
    calc_hcrc   = bb_calc_header_crc (buf);
    if (stored_hcrc != calc_hcrc) {
      return ASI_BB_ERR_BAD_CRC;
    }

    payload_size = bb_read_le32 (buf + 0x10u);
    stored_pcrc  = bb_read_le32 (buf + 0x14u);
    if ((size_t)payload_size != (buf_len - ASI_BLACKBOX_HEADER_SIZE)) {
      return ASI_BB_ERR_TRUNCATED;
    }

    calc_pcrc = (payload_size > 0u)
                  ? asi_blackbox_crc32 (buf + ASI_BLACKBOX_HEADER_SIZE, payload_size)
                  : 0u;
    if (calc_pcrc != stored_pcrc) {
      return ASI_BB_ERR_BAD_CRC;
    }

    active_slot = bb_read_le32 (buf + 0x30u);
    if (active_slot > (uint32_t)ASI_BOOT_SLOT_B) {
      return ASI_BB_ERR_BAD_SLOT;
    }

    if (out_hdr != NULL) {
      bb_zero_bytes ((uint8_t *)out_hdr, sizeof (*out_hdr));
      out_hdr->version         = version;
      out_hdr->header_size     = hdr_size;
      out_hdr->payload_size    = payload_size;
      out_hdr->payload_crc32   = stored_pcrc;
      out_hdr->header_crc32    = stored_hcrc;
      out_hdr->crash_reason    = bb_read_le32 (buf + 0x1Cu);
      out_hdr->boot_seq        = bb_read_le64 (buf + 0x20u);
      out_hdr->timestamp_ticks = bb_read_le64 (buf + 0x28u);
      out_hdr->active_slot     = active_slot;
      out_hdr->boot_attempts   = bb_read_le32 (buf + 0x34u);
      out_hdr->flags           = bb_read_le32 (buf + 0x38u);
    }
  }

  return ASI_BB_OK;
}

/* -------------------------------------------------------------------------- */
/* Freestanding ASCII Formatting Helpers (zero libc / printf dependencies)    */
/* -------------------------------------------------------------------------- */

typedef struct {
  char    *buf;
  size_t  cap;
  size_t  pos;
  bool    overflow;
} bb_fmt_t;

static void
bb_fmt_str (
  bb_fmt_t    *f,
  const char  *s
  )
{
  while (*s != '\0') {
    if (f->pos + 1u >= f->cap) {
      f->overflow = true;
      return;
    }

    f->buf[f->pos++] = *s++;
  }
}

static void
bb_fmt_u64_dec (
  bb_fmt_t  *f,
  uint64_t  v
  )
{
  char    rev[24];
  size_t  n;

  n = 0u;
  if (v == 0u) {
    rev[n++] = '0';
  } else {
    while (v != 0u) {
      rev[n++] = (char)('0' + (v % 10u));
      v       /= 10u;
    }
  }

  while (n > 0u) {
    if (f->pos + 1u >= f->cap) {
      f->overflow = true;
      return;
    }

    f->buf[f->pos++] = rev[--n];
  }
}

static void
bb_fmt_hex (
  bb_fmt_t  *f,
  uint64_t  v,
  size_t    digits
  )
{
  static const char  kHex[] = "0123456789abcdef";
  size_t             i;

  bb_fmt_str (f, "0x");
  for (i = 0u; i < digits; i++) {
    unsigned int  shift = (unsigned int)((digits - 1u - i) * 4u);

    if (f->pos + 1u >= f->cap) {
      f->overflow = true;
      return;
    }

    f->buf[f->pos++] = kHex[(v >> shift) & 0xFu];
  }
}

size_t
asi_blackbox_format_crash_info (
  const asi_blackbox_header_t  *hdr,
  bool                         persisted_to_esp,
  char                         *out_buf,
  size_t                       out_cap
  )
{
  bb_fmt_t  f;

  if ((hdr == NULL) || (out_buf == NULL) || (out_cap < 2u)) {
    return 0u;
  }

  f.buf      = out_buf;
  f.cap      = out_cap;
  f.pos      = 0u;
  f.overflow = false;

  bb_fmt_str (&f, "magic=ASIBB01\nversion=");
  bb_fmt_u64_dec (&f, hdr->version);
  bb_fmt_str (&f, "\nreason=");
  bb_fmt_hex (&f, hdr->crash_reason, 8u);
  bb_fmt_str (&f, "\nboot_seq=");
  bb_fmt_u64_dec (&f, hdr->boot_seq);
  bb_fmt_str (&f, "\ntimestamp_ticks=");
  bb_fmt_u64_dec (&f, hdr->timestamp_ticks);
  bb_fmt_str (&f, "\nactive_slot=");
  bb_fmt_str (&f, (hdr->active_slot == (uint32_t)ASI_BOOT_SLOT_B) ? "B" : "A");
  bb_fmt_str (&f, "\nboot_attempts=");
  bb_fmt_u64_dec (&f, hdr->boot_attempts);
  bb_fmt_str (&f, "\nflags=");
  bb_fmt_hex (&f, hdr->flags, 8u);
  bb_fmt_str (&f, "\npayload_size=");
  bb_fmt_u64_dec (&f, hdr->payload_size);
  bb_fmt_str (&f, "\npayload_crc32=");
  bb_fmt_hex (&f, hdr->payload_crc32, 8u);
  if (hdr->is_el2_full_record) {
    bb_fmt_str (&f, "\ncrashing_cpu=");
    bb_fmt_u64_dec (&f, hdr->crashing_cpu);
    bb_fmt_str (&f, "\nelr_el2=");
    bb_fmt_hex (&f, hdr->elr_el2, 16u);
    bb_fmt_str (&f, "\nesr_el2=");
    bb_fmt_hex (&f, hdr->esr_el2, 16u);
    bb_fmt_str (&f, "\nfar_el2=");
    bb_fmt_hex (&f, hdr->far_el2, 16u);
    bb_fmt_str (&f, "\ntrace_count=");
    bb_fmt_u64_dec (&f, hdr->trace_count);
    bb_fmt_str (&f, "\nlog_len=");
    bb_fmt_u64_dec (&f, hdr->log_len);
  }

  bb_fmt_str (&f, "\npersisted=");
  bb_fmt_str (&f, persisted_to_esp ? "1" : "0");
  bb_fmt_str (&f, "\nesp_path=\\EFI\\ASIWIN\\last_crash.bin\n");

  if (f.overflow) {
    out_buf[0] = '\0';
    return 0u;
  }

  out_buf[f.pos] = '\0';
  return f.pos;
}

/* -------------------------------------------------------------------------- */
/* Strict \EFI\ASIWIN\boot.cfg Parser                                         */
/* -------------------------------------------------------------------------- */

static bool
bb_is_space (
  char  c
  )
{
  return (c == ' ') || (c == '\t') || (c == '\r');
}

static bool
bb_slice_eq (
  const char  *s,
  size_t      len,
  const char  *lit
  )
{
  size_t  i;

  for (i = 0u; i < len; i++) {
    if ((lit[i] == '\0') || (s[i] != lit[i])) {
      return false;
    }
  }

  return (lit[len] == '\0');
}

static bool
bb_parse_u64 (
  const char  *s,
  size_t      len,
  uint64_t    *out_val
  )
{
  uint64_t  val;
  size_t    i;

  if ((s == NULL) || (len == 0u) || (out_val == NULL)) {
    return false;
  }

  val = 0u;
  if ((len >= 2u) && (s[0] == '0') && ((s[1] == 'x') || (s[1] == 'X'))) {
    if ((len == 2u) || ((len - 2u) > 16u)) {
      return false;
    }

    for (i = 2u; i < len; i++) {
      uint64_t  d;
      char      c = s[i];

      if ((c >= '0') && (c <= '9')) {
        d = (uint64_t)(c - '0');
      } else if ((c >= 'a') && (c <= 'f')) {
        d = (uint64_t)(c - 'a' + 10);
      } else if ((c >= 'A') && (c <= 'F')) {
        d = (uint64_t)(c - 'A' + 10);
      } else {
        return false;
      }

      val = (val << 4) | d;
    }

    *out_val = val;
    return true;
  }

  for (i = 0u; i < len; i++) {
    uint64_t  d;
    char      c = s[i];

    if ((c < '0') || (c > '9')) {
      return false;
    }

    d = (uint64_t)(c - '0');
    if (val > ((UINT64_MAX - d) / 10u)) {
      return false;
    }

    val = val * 10u + d;
  }

  *out_val = val;
  return true;
}

static bool
bb_parse_bool01 (
  const char  *s,
  size_t      len,
  bool        *out_val
  )
{
  if (bb_slice_eq (s, len, "0") || bb_slice_eq (s, len, "false")) {
    *out_val = false;
    return true;
  }

  if (bb_slice_eq (s, len, "1") || bb_slice_eq (s, len, "true")) {
    *out_val = true;
    return true;
  }

  return false;
}

static void
bb_copy_str_bounded (
  char        *dst,
  size_t      dst_cap,
  const char  *src,
  size_t      src_len
  )
{
  size_t  n;
  size_t  i;

  if (dst_cap == 0u) {
    return;
  }

  n = (src_len < (dst_cap - 1u)) ? src_len : (dst_cap - 1u);
  for (i = 0u; i < n; i++) {
    dst[i] = src[i];
  }

  dst[n] = '\0';
}

asi_bb_status_t
asi_boot_cfg_parse (
  const char      *text,
  size_t          text_len,
  asi_boot_cfg_t  *out_cfg
  )
{
  size_t   pos;
  bool     has_profile;
  bool     has_slot;
  bool     has_win_flags;

  if ((text == NULL) || (out_cfg == NULL)) {
    return ASI_BB_ERR_INVALID_ARG;
  }

  if (text_len > ASI_BOOT_CFG_MAX_FILE_SIZE) {
    return ASI_BB_ERR_TOO_LARGE;
  }

  bb_zero_bytes ((uint8_t *)out_cfg, sizeof (*out_cfg));
  out_cfg->schema_version = ASI_BOOT_CFG_SUPPORTED_SCHEMA;
  out_cfg->max_attempts   = ASI_BOOT_CFG_DEFAULT_MAX_ATTEMPTS;

  /* Reject embedded NUL bytes anywhere inside boot.cfg. */
  for (pos = 0u; pos < text_len; pos++) {
    if (text[pos] == '\0') {
      return ASI_BB_ERR_SYNTAX;
    }
  }

  has_profile   = false;
  has_slot      = false;
  has_win_flags = false;

  pos = 0u;
  while (pos < text_len) {
    size_t  line_start;
    size_t  line_end;
    size_t  trim_start;
    size_t  trim_end;
    size_t  eq_pos;
    size_t  k_start, k_end;
    size_t  v_start, v_end;

    line_start = pos;
    while ((pos < text_len) && (text[pos] != '\n')) {
      pos++;
    }

    line_end = pos;
    if ((pos < text_len) && (text[pos] == '\n')) {
      pos++;
    }

    trim_start = line_start;
    while ((trim_start < line_end) && bb_is_space (text[trim_start])) {
      trim_start++;
    }

    trim_end = line_end;
    while ((trim_end > trim_start) && bb_is_space (text[trim_end - 1u])) {
      trim_end--;
    }

    if ((trim_start == trim_end) || (text[trim_start] == '#')) {
      continue;
    }

    /* Locate '=' delimiter. */
    eq_pos = trim_start;
    while ((eq_pos < trim_end) && (text[eq_pos] != '=')) {
      eq_pos++;
    }

    if (eq_pos == trim_end) {
      return ASI_BB_ERR_SYNTAX;
    }

    k_start = trim_start;
    k_end   = eq_pos;
    while ((k_end > k_start) && bb_is_space (text[k_end - 1u])) {
      k_end--;
    }

    v_start = eq_pos + 1u;
    while ((v_start < trim_end) && bb_is_space (text[v_start])) {
      v_start++;
    }

    v_end = trim_end;

    if (k_start == k_end) {
      return ASI_BB_ERR_SYNTAX;
    }

    {
      const char  *k     = text + k_start;
      size_t      k_len  = k_end - k_start;
      const char  *v     = text + v_start;
      size_t      v_len  = v_end - v_start;
      uint64_t    u64val = 0u;
      bool        bval   = false;

      if (bb_slice_eq (k, k_len, "schema")) {
        if (!bb_parse_u64 (v, v_len, &u64val) || (u64val != ASI_BOOT_CFG_SUPPORTED_SCHEMA)) {
          return ASI_BB_ERR_INVALID_SCHEMA;
        }

        out_cfg->schema_version = (uint32_t)u64val;
      } else if (bb_slice_eq (k, k_len, "profile")) {
        if (bb_slice_eq (v, v_len, "gaming_wx")) {
          out_cfg->profile = ASI_BOOT_PROFILE_GAMING_WX;
        } else if (bb_slice_eq (v, v_len, "security_nv2")) {
          out_cfg->profile = ASI_BOOT_PROFILE_SECURITY_NV2;
        } else {
          return ASI_BB_ERR_INVALID_PROFILE;
        }

        has_profile = true;
      } else if (bb_slice_eq (k, k_len, "active_slot")) {
        if (bb_slice_eq (v, v_len, "A") || bb_slice_eq (v, v_len, "a")) {
          out_cfg->active_slot = ASI_BOOT_SLOT_A;
        } else if (bb_slice_eq (v, v_len, "B") || bb_slice_eq (v, v_len, "b")) {
          out_cfg->active_slot = ASI_BOOT_SLOT_B;
        } else {
          return ASI_BB_ERR_INVALID_SLOT;
        }

        has_slot = true;
      } else if (bb_slice_eq (k, k_len, "win_flags")) {
        if (!bb_parse_u64 (v, v_len, &u64val) || (u64val == 0u)) {
          return ASI_BB_ERR_INVALID_FLAGS;
        }

        out_cfg->win_flags = u64val;
        has_win_flags      = true;
      } else if (bb_slice_eq (k, k_len, "el2_wx")) {
        if (!bb_parse_bool01 (v, v_len, &bval)) {
          return ASI_BB_ERR_INVALID_BOOL;
        }

        out_cfg->has_el2_wx = true;
        out_cfg->el2_wx     = bval;
      } else if (bb_slice_eq (k, k_len, "feat_nv2")) {
        if (!bb_parse_bool01 (v, v_len, &bval)) {
          return ASI_BB_ERR_INVALID_BOOL;
        }

        out_cfg->has_feat_nv2 = true;
        out_cfg->feat_nv2     = bval;
      } else if (bb_slice_eq (k, k_len, "max_attempts")) {
        if (!bb_parse_u64 (v, v_len, &u64val) ||
            (u64val < 1u) ||
            (u64val > ASI_BOOT_CFG_MAX_ATTEMPTS_LIMIT))
        {
          return ASI_BB_ERR_INVALID_RANGE;
        }

        out_cfg->max_attempts = (uint32_t)u64val;
      } else if (bb_slice_eq (k, k_len, "whql_signed")) {
        if (!bb_parse_bool01 (v, v_len, &bval)) {
          return ASI_BB_ERR_INVALID_BOOL;
        }

        out_cfg->whql_signed = bval;
      } else if (bb_slice_eq (k, k_len, "vault_guid")) {
        bb_copy_str_bounded (out_cfg->vault_guid, sizeof (out_cfg->vault_guid), v, v_len);
      } else if (bb_slice_eq (k, k_len, "soc_id")) {
        bb_copy_str_bounded (out_cfg->soc_id, sizeof (out_cfg->soc_id), v, v_len);
      } else if (bb_slice_eq (k, k_len, "board_id")) {
        bb_copy_str_bounded (out_cfg->board_id, sizeof (out_cfg->board_id), v, v_len);
      } else if (bb_slice_eq (k, k_len, "boot_bin")) {
        bb_copy_str_bounded (out_cfg->boot_bin, sizeof (out_cfg->boot_bin), v, v_len);
      }
    }
  }

  if (!has_profile || !has_slot || !has_win_flags) {
    return ASI_BB_ERR_MISSING_FIELD;
  }

  /* Cross-validate profile <-> win_flags <-> feat_nv2 coherence. */
  if (out_cfg->profile == ASI_BOOT_PROFILE_GAMING_WX) {
    if (((out_cfg->win_flags & (ASI_WIN_FLAG_BIT_NV2_NESTED | ASI_WIN_FLAG_BIT_NV2_VBS)) != 0u) ||
        (out_cfg->has_feat_nv2 && out_cfg->feat_nv2))
    {
      return ASI_BB_ERR_PROFILE_FLAG_MISMATCH;
    }

    if (!out_cfg->has_feat_nv2) {
      out_cfg->feat_nv2 = false;
    }

    if (!out_cfg->has_el2_wx) {
      out_cfg->el2_wx = ((out_cfg->win_flags & ASI_WIN_FLAG_BIT_THIN_EL2_WX) != 0u);
    }
  } else if (out_cfg->profile == ASI_BOOT_PROFILE_SECURITY_NV2) {
    if (((out_cfg->win_flags & ASI_WIN_FLAG_BIT_NV2_NESTED) == 0u) ||
        (out_cfg->has_feat_nv2 && !out_cfg->feat_nv2))
    {
      return ASI_BB_ERR_PROFILE_FLAG_MISMATCH;
    }

    if (!out_cfg->has_feat_nv2) {
      out_cfg->feat_nv2 = true;
    }

    if (!out_cfg->has_el2_wx) {
      out_cfg->el2_wx = ((out_cfg->win_flags & ASI_WIN_FLAG_BIT_THIN_EL2_WX) != 0u);
    }
  }

  return ASI_BB_OK;
}

size_t
asi_boot_cfg_format_summary (
  const asi_boot_cfg_t  *cfg,
  char                  *out_buf,
  size_t                out_cap
  )
{
  bb_fmt_t  f;

  if ((cfg == NULL) || (out_buf == NULL) || (out_cap < 2u)) {
    return 0u;
  }

  f.buf      = out_buf;
  f.cap      = out_cap;
  f.pos      = 0u;
  f.overflow = false;

  bb_fmt_str (&f, "schema=");
  bb_fmt_u64_dec (&f, cfg->schema_version);
  bb_fmt_str (&f, "\nprofile=");
  bb_fmt_str (
    &f,
    (cfg->profile == ASI_BOOT_PROFILE_SECURITY_NV2) ? "security_nv2" : "gaming_wx"
    );
  bb_fmt_str (&f, "\nactive_slot=");
  bb_fmt_str (&f, (cfg->active_slot == ASI_BOOT_SLOT_B) ? "B" : "A");
  bb_fmt_str (&f, "\nwin_flags=");
  bb_fmt_hex (&f, cfg->win_flags, 16u);
  bb_fmt_str (&f, "\nel2_wx=");
  bb_fmt_str (&f, cfg->el2_wx ? "1" : "0");
  bb_fmt_str (&f, "\nfeat_nv2=");
  bb_fmt_str (&f, cfg->feat_nv2 ? "1" : "0");
  bb_fmt_str (&f, "\nmax_attempts=");
  bb_fmt_u64_dec (&f, cfg->max_attempts);
  bb_fmt_str (&f, "\n");

  if (f.overflow) {
    out_buf[0] = '\0';
    return 0u;
  }

  out_buf[f.pos] = '\0';
  return f.pos;
}
