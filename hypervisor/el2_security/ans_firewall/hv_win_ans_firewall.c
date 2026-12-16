/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_ans_firewall.c - Wave 12 Phase 1 TOCTOU-Safe Apple ANS2 EL2 LBA-Firewall,
 * Shadow Queue / Shadow DSM Engine, SART Guest-RAM Clamp Planner & 3-Page MMIO Trap.
 *
 * Freestanding C11: zero libc, zero heap, zero FPU, zero banned string calls.
 */

#include "hv_win_ans_firewall.h"

/* ==========================================================================
 * Canonical GPT Type GUIDs (Little-Endian Raw GPT Bytes)
 * ========================================================================== */

/* ASIWIN_EL2_VAULT: A51E1200-BA07-4F7D-8C2A-E127A0170001 */
const uint8_t ANS_FW_GUID_ASIWIN_EL2_VAULT[16] = {
    0x00u, 0x12u, 0x1Eu, 0xA5u,
    0x07u, 0xBAu,
    0x7Du, 0x4Fu,
    0x8Cu, 0x2Au,
    0xE1u, 0x27u, 0xA0u, 0x17u, 0x00u, 0x01u
};

/* Apple APFS: 7C3457EF-0000-11AA-AA11-00306543ECAC */
const uint8_t ANS_FW_GUID_APPLE_APFS[16] = {
    0xEFu, 0x57u, 0x34u, 0x7Cu,
    0x00u, 0x00u,
    0xAAu, 0x11u,
    0xAAu, 0x11u,
    0x00u, 0x30u, 0x65u, 0x43u, 0xECu, 0xACu
};

/* Apple APFS ISC: 69646961-6700-11AA-AA11-00306543ECAC */
const uint8_t ANS_FW_GUID_APPLE_APFS_ISC[16] = {
    0x61u, 0x69u, 0x64u, 0x69u,
    0x00u, 0x67u,
    0xAAu, 0x11u,
    0xAAu, 0x11u,
    0x00u, 0x30u, 0x65u, 0x43u, 0xECu, 0xACu
};

/* Apple APFS Recovery: 52637672-7900-11AA-AA11-00306543ECAC */
const uint8_t ANS_FW_GUID_APPLE_APFS_RECOVERY[16] = {
    0x72u, 0x76u, 0x63u, 0x52u,
    0x00u, 0x79u,
    0xAAu, 0x11u,
    0xAAu, 0x11u,
    0x00u, 0x30u, 0x65u, 0x43u, 0xECu, 0xACu
};

/* Apple Boot: 426F6F74-0000-11AA-AA11-00306543ECAC */
const uint8_t ANS_FW_GUID_APPLE_BOOT[16] = {
    0x74u, 0x6Fu, 0x6Fu, 0x42u,
    0x00u, 0x00u,
    0xAAu, 0x11u,
    0xAAu, 0x11u,
    0x00u, 0x30u, 0x65u, 0x43u, 0xECu, 0xACu
};

/* Apple HFS+: 48465300-0000-11AA-AA11-00306543ECAC */
const uint8_t ANS_FW_GUID_APPLE_HFS[16] = {
    0x00u, 0x53u, 0x46u, 0x48u,
    0x00u, 0x00u,
    0xAAu, 0x11u,
    0xAAu, 0x11u,
    0x00u, 0x30u, 0x65u, 0x43u, 0xECu, 0xACu
};

/* EFI System Partition: C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
const uint8_t ANS_FW_GUID_EFI_SYSTEM[16] = {
    0x28u, 0x73u, 0x2Au, 0xC1u,
    0x1Fu, 0xF8u,
    0xD2u, 0x11u,
    0xBAu, 0x4Bu,
    0x00u, 0xA0u, 0xC9u, 0x3Eu, 0xC9u, 0x3Bu
};

/* Microsoft Basic Data: EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 */
const uint8_t ANS_FW_GUID_MS_BASIC_DATA[16] = {
    0xA2u, 0xA0u, 0xD0u, 0xEBu,
    0xE5u, 0xB9u,
    0x33u, 0x44u,
    0x87u, 0xC0u,
    0x68u, 0xB6u, 0xB7u, 0x26u, 0x99u, 0xC7u
};

/* Microsoft Reserved Partition (MSR): E3C9E316-0B5C-4DB8-817D-F92DF00215AE */
const uint8_t ANS_FW_GUID_MS_RESERVED[16] = {
    0x16u, 0xE3u, 0xC9u, 0xE3u,
    0x5Cu, 0x0Bu,
    0xB8u, 0x4Du,
    0x81u, 0x7Du,
    0xF9u, 0x2Du, 0xF0u, 0x02u, 0x15u, 0xAEu
};

/* Windows Recovery Environment (WinRE): DE94BBA4-06D1-4D40-A16A-BFD50179D6AC */
const uint8_t ANS_FW_GUID_MS_RECOVERY[16] = {
    0xA4u, 0xBBu, 0x94u, 0xDEu,
    0xD1u, 0x06u,
    0x40u, 0x4Du,
    0xA1u, 0x6Au,
    0xBFu, 0xD5u, 0x01u, 0x79u, 0xD6u, 0xACu
};

/* ==========================================================================
 * Freestanding Memory, Endian & Overflow-Safe Arithmetic Helpers
 * ========================================================================== */

static void fw_memset(void *dst, uint8_t val, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < len; i++) {
        p[i] = val;
    }
}

static void fw_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

static bool fw_memeq(const void *a, const void *b, size_t len)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(pa[i] ^ pb[i]);
    }
    return diff == 0u;
}

static bool fw_mem_is_zero(const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    uint8_t acc = 0u;
    for (size_t i = 0; i < len; i++) {
        acc |= p[i];
    }
    return acc == 0u;
}

static uint16_t fw_rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t fw_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t fw_rd_le64(const uint8_t *p)
{
    return (uint64_t)fw_rd_le32(p) | ((uint64_t)fw_rd_le32(p + 4) << 32);
}

static void fw_wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void fw_wr_le64(uint8_t *p, uint64_t v)
{
    fw_wr_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    fw_wr_le32(p + 4, (uint32_t)(v >> 32));
}

static inline bool fw_u64_add_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
#if defined(__clang__) || defined(__GNUC__)
    return __builtin_add_overflow(a, b, out);
#else
    if (b > UINT64_MAX - a) {
        return true;
    }
    *out = a + b;
    return false;
#endif
}

static inline bool fw_u64_mul_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
#if defined(__clang__) || defined(__GNUC__)
    return __builtin_mul_overflow(a, b, out);
#else
    if (a != 0ULL && b > UINT64_MAX / a) {
        return true;
    }
    *out = a * b;
    return false;
#endif
}

static bool fw_ranges_overlap(uint64_t a_first, uint64_t a_last,
                              uint64_t b_first, uint64_t b_last)
{
    return (a_first <= b_last) && (b_first <= a_last);
}

static char fw_ascii_upper(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - ('a' - 'A'));
    }
    return c;
}

/* Case-insensitive match of GPT UTF-16LE partition name (36 code units) vs ASCII string */
static bool fw_gpt_name_matches_ascii(const uint8_t utf16_name[72], const char *ascii)
{
    if (!ascii || ascii[0] == '\0') {
        return false;
    }
    size_t idx = 0;
    while (idx < 36u && ascii[idx] != '\0') {
        uint16_t ch = fw_rd_le16(&utf16_name[idx * 2u]);
        if (ch == 0u || ch > 0x7Fu) {
            return false;
        }
        if (fw_ascii_upper((char)ch) != fw_ascii_upper(ascii[idx])) {
            return false;
        }
        idx++;
    }
    if (idx < 36u) {
        if (fw_rd_le16(&utf16_name[idx * 2u]) != 0u) {
            return false;
        }
    }
    return ascii[idx] == '\0';
}

/* ==========================================================================
 * Self-Contained IEEE 802.3 CRC-32
 * ========================================================================== */

uint32_t ans_fw_crc32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)p[i];
        for (uint32_t bit = 0; bit < 8u; bit++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

/* ==========================================================================
 * Protected GUID Check & GPT Policy Parsing
 * ========================================================================== */

bool ans_fw_guid_is_protected(const uint8_t type_guid[16])
{
    if (!type_guid) {
        return true;
    }
    if (fw_memeq(type_guid, ANS_FW_GUID_APPLE_APFS, 16u)) {
        return true;
    }
    if (fw_memeq(type_guid, ANS_FW_GUID_APPLE_APFS_ISC, 16u)) {
        return true;
    }
    if (fw_memeq(type_guid, ANS_FW_GUID_APPLE_APFS_RECOVERY, 16u)) {
        return true;
    }
    if (fw_memeq(type_guid, ANS_FW_GUID_APPLE_BOOT, 16u)) {
        return true;
    }
    if (fw_memeq(type_guid, ANS_FW_GUID_APPLE_HFS, 16u)) {
        return true;
    }
    if (fw_memeq(type_guid, ANS_FW_GUID_ASIWIN_EL2_VAULT, 16u)) {
        return true;
    }
    return false;
}

static ans_fw_part_kind_t fw_classify_allowed_entry(const uint8_t *entry,
                                                    uint32_t slot,
                                                    const ans_fw_gpt_allow_config_t *cfg)
{
    const uint8_t *type_guid = entry;
    const uint8_t *unique_guid = entry + 16u;
    const uint8_t *utf16_name = entry + 56u;

    /* Protected GUIDs are NEVER allowed under any configuration */
    if (ans_fw_guid_is_protected(type_guid)) {
        return ANS_FW_PART_NONE;
    }

    if (!cfg) {
        return ANS_FW_PART_NONE;
    }

    /* Verified Windows ESP only (never macOS ISC or protected Apple partitions) */
    if (fw_memeq(type_guid, ANS_FW_GUID_EFI_SYSTEM, 16u)) {
        if (cfg->has_win_esp_guid && fw_memeq(unique_guid, cfg->win_esp_unique_guid, 16u)) {
            return ANS_FW_PART_WINESP;
        }
        if (cfg->has_win_esp_slot && slot == cfg->win_esp_slot) {
            return ANS_FW_PART_WINESP;
        }
        if (cfg->allow_winesp_by_name && fw_gpt_name_matches_ascii(utf16_name, "WINESP")) {
            return ANS_FW_PART_WINESP;
        }
        if (cfg->allow_ms_basic_and_esp_by_type) {
            return ANS_FW_PART_WINESP;
        }
        return ANS_FW_PART_NONE;
    }

    /* Microsoft Basic Data: WIN11 or explicitly registered WIN_GAMES / ASIWIN_TMP */
    if (fw_memeq(type_guid, ANS_FW_GUID_MS_BASIC_DATA, 16u)) {
        if (cfg->has_win11_guid && fw_memeq(unique_guid, cfg->win11_unique_guid, 16u)) {
            return ANS_FW_PART_WIN11;
        }
        if (cfg->allow_win11_by_name && fw_gpt_name_matches_ascii(utf16_name, "WIN11")) {
            return ANS_FW_PART_WIN11;
        }
        uint32_t nrules = cfg->extra_rule_count;
        if (nrules > ANS_FW_MAX_EXTRA_ALLOW_RULES) {
            nrules = ANS_FW_MAX_EXTRA_ALLOW_RULES;
        }
        for (uint32_t i = 0; i < nrules; i++) {
            const ans_fw_extra_allow_rule_t *r = &cfg->extra_rules[i];
            if (r->match_by_guid && fw_memeq(unique_guid, r->unique_guid, 16u)) {
                return ANS_FW_PART_EXTRA_ALLOW;
            }
            if (r->match_by_name && fw_gpt_name_matches_ascii(utf16_name, r->name_ascii)) {
                return ANS_FW_PART_EXTRA_ALLOW;
            }
        }
        if (cfg->allow_ms_basic_and_esp_by_type) {
            return ANS_FW_PART_WIN11;
        }
        return ANS_FW_PART_NONE;
    }

    /* Microsoft Reserved (MSR) & Windows Recovery Environment (WinRE) by Type GUID */
    if (cfg->allow_ms_basic_and_esp_by_type &&
        (fw_memeq(type_guid, ANS_FW_GUID_MS_RESERVED, 16u) ||
         fw_memeq(type_guid, ANS_FW_GUID_MS_RECOVERY, 16u))) {
        return ANS_FW_PART_EXTRA_ALLOW;
    }

    return ANS_FW_PART_NONE;
}

bool ans_fw_policy_init_from_gpt(ans_fw_policy_t *policy,
                                 const uint8_t *pmbr_lba0,
                                 const uint8_t *primary_hdr_lba1,
                                 const uint8_t *entries_buf,
                                 size_t entries_buf_len,
                                 uint32_t lba_size,
                                 uint64_t total_lbas,
                                 const ans_fw_gpt_allow_config_t *allow_cfg)
{
    if (!policy || !pmbr_lba0 || !primary_hdr_lba1 || !entries_buf) {
        return false;
    }
    if (lba_size != ANS_FW_LBA_SIZE_4K && lba_size != ANS_FW_LBA_SIZE_512) {
        return false;
    }
    if (total_lbas < (2ULL * ANS_FW_GPT_META_LBAS + 1ULL)) {
        return false;
    }

    fw_memset(policy, 0, sizeof(*policy));

    /* Validate Primary GPT Header */
    uint64_t sig = fw_rd_le64(primary_hdr_lba1 + 0u);
    uint32_t rev = fw_rd_le32(primary_hdr_lba1 + 8u);
    uint32_t hdr_size = fw_rd_le32(primary_hdr_lba1 + 12u);
    uint32_t stored_hdr_crc = fw_rd_le32(primary_hdr_lba1 + 16u);
    uint64_t my_lba = fw_rd_le64(primary_hdr_lba1 + 24u);
    uint64_t alt_lba = fw_rd_le64(primary_hdr_lba1 + 32u);
    uint64_t first_usable = fw_rd_le64(primary_hdr_lba1 + 40u);
    uint64_t last_usable = fw_rd_le64(primary_hdr_lba1 + 48u);
    uint64_t entries_lba = fw_rd_le64(primary_hdr_lba1 + 72u);
    uint32_t num_entries = fw_rd_le32(primary_hdr_lba1 + 80u);
    uint32_t entry_size = fw_rd_le32(primary_hdr_lba1 + 84u);
    uint32_t stored_entries_crc = fw_rd_le32(primary_hdr_lba1 + 88u);

    if (sig != ANS_FW_GPT_SIGNATURE || rev != ANS_FW_GPT_REVISION_1_0) {
        return false;
    }
    if (hdr_size < ANS_FW_GPT_HEADER_SIZE || hdr_size > lba_size) {
        return false;
    }
    if (my_lba != 1ULL || alt_lba != (total_lbas - 1ULL)) {
        return false;
    }
    if (entries_lba != 2ULL) {
        return false;
    }
    if (num_entries == 0u || num_entries > ANS_FW_GPT_MAX_ENTRIES) {
        return false;
    }
    if (entry_size != ANS_FW_GPT_ENTRY_SIZE) {
        return false;
    }

    size_t table_bytes = (size_t)num_entries * (size_t)entry_size;
    if (entries_buf_len < table_bytes) {
        return false;
    }

    uint64_t entries_lbas = (table_bytes + (size_t)lba_size - 1u) / (size_t)lba_size;
    if (first_usable < (2ULL + entries_lbas) || first_usable > last_usable ||
        last_usable >= (total_lbas - 1ULL - entries_lbas)) {
        return false;
    }

    /* Verify Primary GPT Header CRC-32 */
    uint8_t hdr_copy[ANS_FW_LBA_SIZE_4K];
    fw_memset(hdr_copy, 0, sizeof(hdr_copy));
    fw_memcpy(hdr_copy, primary_hdr_lba1, lba_size);
    fw_wr_le32(hdr_copy + 16u, 0u);
    if (ans_fw_crc32(hdr_copy, hdr_size) != stored_hdr_crc) {
        return false;
    }

    /* Verify Partition Entry Array CRC-32 */
    if (ans_fw_crc32(entries_buf, table_bytes) != stored_entries_crc) {
        return false;
    }

    /* Derive exact Primary/Backup GPT metadata zones from GPT header geometry:
     * on 512B disks (or 4Kn disks with first_usable=34, last_usable=total-34),
     * zones cover [0..33] and [total-33..total-1]; on real macOS 4Kn SSDs
     * (first_usable=6, last_usable=total-6), zones cover [0..5] and [total-5..total-1]
     * without falsely colliding with valid Windows partitions ending at last_usable. */
    uint64_t min_pri_end = 1ULL + entries_lbas;
    uint64_t max_bak_start = (total_lbas - 1ULL) - entries_lbas;
    uint64_t pri_end = (first_usable > 0ULL && (first_usable - 1ULL) >= min_pri_end)
                           ? (first_usable - 1ULL)
                           : min_pri_end;
    uint64_t bak_start = (last_usable + 1ULL <= max_bak_start)
                             ? (last_usable + 1ULL)
                             : max_bak_start;
    if (pri_end > ANS_FW_GPT_META_LBAS - 1ULL) {
        pri_end = ANS_FW_GPT_META_LBAS - 1ULL;
    }
    if (bak_start < total_lbas - (ANS_FW_GPT_META_LBAS - 1ULL)) {
        bak_start = total_lbas - (ANS_FW_GPT_META_LBAS - 1ULL);
    }

    policy->lba_size = lba_size;
    policy->total_lbas = total_lbas;
    policy->primary_gpt_end_lba = pri_end;
    policy->backup_gpt_start_lba = bak_start;
    policy->gpt_num_entries = num_entries;
    policy->gpt_entry_size = entry_size;
    policy->gpt_entries_lba = 2ULL;
    policy->backup_entries_lba = (total_lbas - 1ULL) - entries_lbas;

    /* Pass 1: Record all protected ranges (including ASIWIN_EL2_VAULT and unlisted entries) */
    for (uint32_t i = 0; i < num_entries; i++) {
        const uint8_t *e = entries_buf + ((size_t)i * entry_size);
        if (fw_mem_is_zero(e, 16u)) {
            continue;
        }
        uint64_t p_first = fw_rd_le64(e + 32u);
        uint64_t p_last = fw_rd_le64(e + 40u);
        if (p_first > p_last || p_first < first_usable || p_last > last_usable) {
            return false; /* Malformed GPT entry */
        }

        bool is_vault = fw_memeq(e, ANS_FW_GUID_ASIWIN_EL2_VAULT, 16u);
        bool is_prot = ans_fw_guid_is_protected(e);
        ans_fw_part_kind_t allow_kind = fw_classify_allowed_entry(e, i, allow_cfg);

        if (is_vault) {
            policy->vault_found = true;
            policy->vault_first_lba = p_first;
            policy->vault_last_lba = p_last;
        }

        if (is_prot || allow_kind == ANS_FW_PART_NONE) {
            if (policy->protected_count >= ANS_FW_MAX_PROTECTED_RANGES) {
                return false;
            }
            ans_fw_lba_range_t *pr = &policy->protected_ranges[policy->protected_count++];
            pr->first_lba = p_first;
            pr->last_lba = p_last;
            pr->gpt_slot = i;
            pr->kind = is_vault ? ANS_FW_PART_VAULT : ANS_FW_PART_PROTECTED;
            fw_memcpy(pr->type_guid, e, 16u);
            fw_memcpy(pr->unique_guid, e + 16u, 16u);
        }
    }

    /* Pass 2: Populate allow-list & sanitized virtual GPT entries (strictly disjoint) */
    bool have_win11 = false;
    for (uint32_t i = 0; i < num_entries; i++) {
        const uint8_t *e = entries_buf + ((size_t)i * entry_size);
        if (fw_mem_is_zero(e, 16u)) {
            continue;
        }
        ans_fw_part_kind_t kind = fw_classify_allowed_entry(e, i, allow_cfg);
        if (kind == ANS_FW_PART_NONE) {
            continue; /* Remains zeroed in policy->virt_entries */
        }
        if (kind == ANS_FW_PART_WIN11) {
            if (have_win11) {
                kind = ANS_FW_PART_EXTRA_ALLOW;
            } else {
                have_win11 = true;
            }
        }

        uint64_t p_first = fw_rd_le64(e + 32u);
        uint64_t p_last = fw_rd_le64(e + 40u);

        /* Must never overlap Primary/Backup GPT metadata zones */
        if (p_first <= policy->primary_gpt_end_lba || p_last >= policy->backup_gpt_start_lba) {
            return false;
        }

        /* Must never overlap any protected partition (prevents forged aliasing GPT entries) */
        for (uint32_t j = 0; j < policy->protected_count; j++) {
            if (fw_ranges_overlap(p_first, p_last,
                                  policy->protected_ranges[j].first_lba,
                                  policy->protected_ranges[j].last_lba)) {
                return false;
            }
        }

        /* Must never overlap another allowed partition */
        for (uint32_t j = 0; j < policy->allowed_count; j++) {
            if (fw_ranges_overlap(p_first, p_last,
                                  policy->allowed[j].first_lba,
                                  policy->allowed[j].last_lba)) {
                return false;
            }
        }

        if (policy->allowed_count >= ANS_FW_MAX_ALLOWED_RANGES) {
            return false;
        }

        ans_fw_lba_range_t *ar = &policy->allowed[policy->allowed_count++];
        ar->first_lba = p_first;
        ar->last_lba = p_last;
        ar->gpt_slot = i;
        ar->kind = kind;
        fw_memcpy(ar->type_guid, e, 16u);
        fw_memcpy(ar->unique_guid, e + 16u, 16u);

        /* Expose ONLY allowed entries compacted into contiguous virtual GPT slots 0..N-1
         * (no leading/interior zero gaps!). This ensures EDK2 PartitionDxe (which assigns
         * PartitionNumber = slot_index + 1) and Windows partmgr.sys (which numbers only
         * non-empty GPT entries sequentially 1..N) compute identical PartitionNumbers for
         * winload.efi -> ntoskrnl ARC boot path matching (eliminating 0x7B BSOD), while
         * leaking zero information about hidden Apple/Vault partition slots. */
        uint32_t virt_slot = policy->allowed_count - 1u;
        fw_memcpy(&policy->virt_entries[(size_t)virt_slot * entry_size], e, entry_size);
    }

    /* Build sanitized virtualized PMBR, Primary GPT Header & Backup GPT Header */
    fw_memcpy(policy->virt_pmbr, pmbr_lba0, lba_size);

    uint32_t virt_entries_crc = ans_fw_crc32(policy->virt_entries, table_bytes);

    fw_memcpy(policy->virt_primary_hdr, primary_hdr_lba1, lba_size);
    fw_wr_le32(policy->virt_primary_hdr + 88u, virt_entries_crc);
    fw_wr_le32(policy->virt_primary_hdr + 16u, 0u);
    uint32_t virt_pri_crc = ans_fw_crc32(policy->virt_primary_hdr, hdr_size);
    fw_wr_le32(policy->virt_primary_hdr + 16u, virt_pri_crc);

    fw_memcpy(policy->virt_backup_hdr, policy->virt_primary_hdr, lba_size);
    fw_wr_le64(policy->virt_backup_hdr + 24u, total_lbas - 1ULL);
    fw_wr_le64(policy->virt_backup_hdr + 32u, 1ULL);
    fw_wr_le64(policy->virt_backup_hdr + 72u, policy->backup_entries_lba);
    fw_wr_le32(policy->virt_backup_hdr + 88u, virt_entries_crc);
    fw_wr_le32(policy->virt_backup_hdr + 16u, 0u);
    uint32_t virt_bak_crc = ans_fw_crc32(policy->virt_backup_hdr, hdr_size);
    fw_wr_le32(policy->virt_backup_hdr + 16u, virt_bak_crc);

    policy->sealed = true;
    return true;
}

bool ans_fw_read_virtual_gpt_lba(const ans_fw_policy_t *policy,
                                 uint64_t lba,
                                 uint8_t *out_buf,
                                 uint32_t buf_len)
{
    if (!policy || !policy->sealed || !out_buf || buf_len < policy->lba_size) {
        return false;
    }

    uint32_t lba_sz = policy->lba_size;
    size_t table_bytes = (size_t)policy->gpt_num_entries * (size_t)policy->gpt_entry_size;
    uint64_t entries_lbas = (table_bytes + (size_t)lba_sz - 1u) / (size_t)lba_sz;

    fw_memset(out_buf, 0, lba_sz);

    if (lba == 0ULL) {
        fw_memcpy(out_buf, policy->virt_pmbr, lba_sz);
        return true;
    }
    if (lba == 1ULL) {
        fw_memcpy(out_buf, policy->virt_primary_hdr, lba_sz);
        return true;
    }
    if (lba >= policy->gpt_entries_lba && lba < (policy->gpt_entries_lba + entries_lbas)) {
        size_t off = (size_t)(lba - policy->gpt_entries_lba) * (size_t)lba_sz;
        size_t rem = (off < table_bytes) ? (table_bytes - off) : 0u;
        size_t copy_n = rem < lba_sz ? rem : lba_sz;
        if (copy_n > 0u) {
            fw_memcpy(out_buf, &policy->virt_entries[off], copy_n);
        }
        return true;
    }
    if (lba <= policy->primary_gpt_end_lba) {
        /* Padding LBAs inside Primary GPT zone (e.g. LBA 6..33 on 4Kn) return zeros */
        return true;
    }

    if (lba == (policy->total_lbas - 1ULL)) {
        fw_memcpy(out_buf, policy->virt_backup_hdr, lba_sz);
        return true;
    }
    if (lba >= policy->backup_entries_lba && lba < (policy->backup_entries_lba + entries_lbas)) {
        size_t off = (size_t)(lba - policy->backup_entries_lba) * (size_t)lba_sz;
        size_t rem = (off < table_bytes) ? (table_bytes - off) : 0u;
        size_t copy_n = rem < lba_sz ? rem : lba_sz;
        if (copy_n > 0u) {
            fw_memcpy(out_buf, &policy->virt_entries[off], copy_n);
        }
        return true;
    }
    if (lba >= policy->backup_gpt_start_lba && lba < policy->total_lbas) {
        /* Padding LBAs inside Backup GPT zone return zeros */
        return true;
    }

    return false;
}

/* ==========================================================================
 * Firewall State Initialization & Guest PA Validation
 * ========================================================================== */

bool ans_fw_state_init(ans_fw_state_t *fw,
                       const ans_fw_policy_t *sealed_policy,
                       uint64_t phys_ram_base,
                       uint64_t guest_ram_base,
                       uint64_t guest_ram_size)
{
    if (!fw || !sealed_policy || !sealed_policy->sealed) {
        return false;
    }
    if (guest_ram_size == 0ULL || guest_ram_base < phys_ram_base) {
        return false;
    }
    if ((guest_ram_base & ANS_FW_PRP_PAGE_MASK) != 0ULL ||
        (guest_ram_size & ANS_FW_PRP_PAGE_MASK) != 0ULL) {
        return false;
    }
    uint64_t guest_end = 0ULL;
    if (fw_u64_add_overflow(guest_ram_base, guest_ram_size, &guest_end)) {
        return false;
    }

    fw_memset(fw, 0, sizeof(*fw));
    fw_memcpy(&fw->policy, sealed_policy, sizeof(fw->policy));
    fw->phys_ram_base = phys_ram_base;
    fw->guest_ram_base = guest_ram_base;
    fw->guest_ram_size = guest_ram_size;
    fw->q[ANS_FW_QID_ADMIN].cq_phase = 1u;
    fw->q[ANS_FW_QID_IO].cq_phase = 1u;
    fw->initialized = true;
    return true;
}

bool ans_fw_configure_shadow_queue(ans_fw_state_t *fw,
                                   uint32_t qid,
                                   uint64_t shadow_sq_pa,
                                   uint64_t shadow_tcb_pa,
                                   uint64_t shadow_prp_base_pa,
                                   uint64_t shadow_dsm_base_pa)
{
    if (!fw || !fw->initialized || qid >= ANS_FW_NUM_QUEUES) {
        return false;
    }
    if ((shadow_sq_pa & ANS_FW_PRP_PAGE_MASK) != 0ULL ||
        (shadow_tcb_pa & ANS_FW_PRP_PAGE_MASK) != 0ULL ||
        (shadow_prp_base_pa & ANS_FW_PRP_PAGE_MASK) != 0ULL ||
        (shadow_dsm_base_pa & ANS_FW_PRP_PAGE_MASK) != 0ULL) {
        return false;
    }
    /* EL2 shadow buffers must NOT reside inside guest RAM! */
    if (ans_fw_guest_pa_valid(fw, shadow_sq_pa, ANS_FW_QUEUE_DEPTH * sizeof(ans_fw_nvme_sqe_t)) ||
        ans_fw_guest_pa_valid(fw, shadow_tcb_pa, ANS_FW_QUEUE_DEPTH * sizeof(ans_fw_nvmmu_tcb_t))) {
        return false;
    }

    fw->q[qid].shadow_sq_pa = shadow_sq_pa;
    fw->q[qid].shadow_tcb_pa = shadow_tcb_pa;
    fw->q[qid].shadow_prp_base_pa = shadow_prp_base_pa;
    fw->q[qid].shadow_dsm_base_pa = shadow_dsm_base_pa;
    return true;
}

bool ans_fw_set_low_ram(ans_fw_state_t *fw, uint64_t low_ram_base, uint64_t low_ram_size)
{
    if (!fw || !fw->initialized) {
        return false;
    }
    if (low_ram_size == 0ULL) {
        fw->low_ram_base = 0ULL;
        fw->low_ram_size = 0ULL;
        return true;
    }
    if (low_ram_base < fw->phys_ram_base ||
        (low_ram_base & ANS_FW_PRP_PAGE_MASK) != 0ULL ||
        (low_ram_size & ANS_FW_PRP_PAGE_MASK) != 0ULL) {
        return false;
    }
    uint64_t low_end = 0ULL;
    if (fw_u64_add_overflow(low_ram_base, low_ram_size, &low_end)) {
        return false;
    }
    for (uint32_t qid = 0u; qid < ANS_FW_NUM_QUEUES; qid++) {
        if (fw->q[qid].shadow_sq_pa != 0ULL &&
            fw_ranges_overlap(low_ram_base, low_end - 1ULL,
                              fw->q[qid].shadow_sq_pa,
                              fw->q[qid].shadow_sq_pa +
                                  ANS_FW_QUEUE_DEPTH * sizeof(ans_fw_nvme_sqe_t) - 1ULL)) {
            return false;
        }
        if (fw->q[qid].shadow_tcb_pa != 0ULL &&
            fw_ranges_overlap(low_ram_base, low_end - 1ULL,
                              fw->q[qid].shadow_tcb_pa,
                              fw->q[qid].shadow_tcb_pa +
                                  ANS_FW_QUEUE_DEPTH * sizeof(ans_fw_nvmmu_tcb_t) - 1ULL)) {
            return false;
        }
    }
    fw->low_ram_base = low_ram_base;
    fw->low_ram_size = low_ram_size;
    return true;
}

void ans_fw_set_hw_mode(ans_fw_state_t *fw, bool enable_hw_real_mode)
{
    if (!fw || !fw->initialized) {
        return;
    }
    fw->hw_nvmmu_real_mode = enable_hw_real_mode;
}

bool ans_fw_guest_pa_valid(const ans_fw_state_t *fw, uint64_t gpa, uint64_t len)
{
    if (!fw || !fw->initialized || len == 0ULL) {
        return false;
    }
    uint64_t end = 0ULL;
    if (fw_u64_add_overflow(gpa, len, &end)) {
        return false;
    }
    uint64_t guest_end = fw->guest_ram_base + fw->guest_ram_size;
    if ((gpa >= fw->guest_ram_base) && (end <= guest_end)) {
        return true;
    }
    if (fw->low_ram_size > 0ULL) {
        uint64_t low_end = fw->low_ram_base + fw->low_ram_size;
        if ((gpa >= fw->low_ram_base) && (end <= low_end)) {
            return true;
        }
    }
    return false;
}

/* ==========================================================================
 * CQE Builder & LBA Range Policy Checks
 * ========================================================================== */

ans_fw_nvme_cqe_t ans_fw_make_cqe(uint16_t tag, uint8_t phase, uint8_t sct, uint8_t sc, bool dnr)
{
    ans_fw_nvme_cqe_t cqe;
    fw_memset(&cqe, 0, sizeof(cqe));
    uint16_t status = (uint16_t)(((uint16_t)sc) | (((uint16_t)(sct & 0x7u)) << 8));
    if (dnr && sc != ANS_FW_NVME_SC_SUCCESS) {
        status |= ANS_FW_NVME_STATUS_DNR;
    }
    cqe.tail = (uint32_t)tag |
               (((uint32_t)(phase & 1u)) << 16) |
               (((uint32_t)(status & 0x7FFFu)) << 17);
    return cqe;
}

static bool fw_range_inside_allowed_part(const ans_fw_policy_t *p,
                                         uint64_t first_lba,
                                         uint64_t last_lba)
{
    for (uint32_t i = 0; i < p->allowed_count; i++) {
        if (first_lba >= p->allowed[i].first_lba && last_lba <= p->allowed[i].last_lba) {
            return true;
        }
    }
    return false;
}

static bool fw_range_inside_primary_gpt(const ans_fw_policy_t *p,
                                        uint64_t first_lba,
                                        uint64_t last_lba)
{
    return (last_lba <= p->primary_gpt_end_lba) && (first_lba <= last_lba);
}

static bool fw_range_inside_backup_gpt(const ans_fw_policy_t *p,
                                       uint64_t first_lba,
                                       uint64_t last_lba)
{
    return (first_lba >= p->backup_gpt_start_lba) &&
           (last_lba < p->total_lbas) &&
           (first_lba <= last_lba);
}

static bool fw_range_touches_gpt(const ans_fw_policy_t *p,
                                 uint64_t first_lba,
                                 uint64_t last_lba)
{
    if (fw_ranges_overlap(first_lba, last_lba, 0ULL, p->primary_gpt_end_lba)) {
        return true;
    }
    if (fw_ranges_overlap(first_lba, last_lba, p->backup_gpt_start_lba, p->total_lbas - 1ULL)) {
        return true;
    }
    return false;
}

static ans_fw_verdict_t fw_make_verdict(ans_fw_decision_t dec,
                                        ans_fw_block_reason_t reason,
                                        uint8_t sc)
{
    ans_fw_verdict_t v;
    v.decision = dec;
    v.reason = reason;
    v.nvme_sc = sc;
    v.nvme_sct = ANS_FW_NVME_SCT_GENERIC;
    return v;
}

/* ==========================================================================
 * Admin & I/O SQE Validation (Pure Logic on Shadow Copy)
 * ========================================================================== */

static bool fw_admin_feature_allowed(uint8_t fid)
{
    switch (fid) {
    case 0x01u: /* Arbitration */
    case 0x02u: /* Power Management */
    case 0x06u: /* Volatile Write Cache */
    case 0x07u: /* Number of Queues */
    case 0x08u: /* Interrupt Coalescing */
    case 0x09u: /* Interrupt Vector Configuration */
    case 0x0Au: /* Write Atomicity Normal */
    case 0x0Bu: /* Async Event Configuration */
        return true;
    default:
        return false;
    }
}

static ans_fw_verdict_t fw_validate_admin_sqe(const ans_fw_state_t *fw,
                                              const ans_fw_nvme_sqe_t *sqe)
{
    uint8_t op = sqe->opcode;

    /* Explicitly blocked dangerous & vendor Admin opcodes */
    if (op >= ANS_FW_ADMIN_VENDOR_MIN) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_ADMIN_OPCODE_BLOCKED,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    }
    switch (op) {
    case ANS_FW_ADMIN_FORMAT_NVM:
    case ANS_FW_ADMIN_SECURITY_SEND:
    case ANS_FW_ADMIN_SECURITY_RECV:
    case ANS_FW_ADMIN_SANITIZE:
    case ANS_FW_ADMIN_FW_COMMIT:
    case ANS_FW_ADMIN_FW_DOWNLOAD:
    case ANS_FW_ADMIN_NS_MGMT:
    case ANS_FW_ADMIN_NS_ATTACH:
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_ADMIN_OPCODE_BLOCKED,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    case ANS_FW_ADMIN_DEV_SELFTEST:
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_ADMIN_OPCODE_BLOCKED,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    default:
        break;
    }

    /* Strict allow-list for safe Admin opcodes */
    switch (op) {
    case ANS_FW_ADMIN_DELETE_SQ:
    case ANS_FW_ADMIN_DELETE_CQ:
    case ANS_FW_ADMIN_ABORT:
    case ANS_FW_ADMIN_ASYNC_EVENT:
    case ANS_FW_ADMIN_KEEP_ALIVE:
        if ((sqe->prp1 != 0ULL && !ans_fw_guest_pa_valid(fw, sqe->prp1, 4ULL)) ||
            (sqe->prp2 != 0ULL && !ans_fw_guest_pa_valid(fw, sqe->prp2, 4ULL))) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);

    case ANS_FW_ADMIN_CREATE_SQ:
    case ANS_FW_ADMIN_CREATE_CQ: {
        uint64_t qentries = (uint64_t)((sqe->cdw10 >> 16) & 0xFFFFu) + 1ULL;
        uint64_t esz = (op == ANS_FW_ADMIN_CREATE_SQ) ? 64ULL : 16ULL;
        uint64_t qbytes = 0ULL;
        if (fw_u64_mul_overflow(qentries, esz, &qbytes)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if ((sqe->prp1 & ANS_FW_PRP_PAGE_MASK) != 0ULL) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if (!ans_fw_guest_pa_valid(fw, sqe->prp1, qbytes)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    case ANS_FW_ADMIN_IDENTIFY: {
        uint8_t cns = (uint8_t)(sqe->cdw10 & 0xFFu);
        if (cns == 0x00u || cns == 0x03u) {
            if (sqe->nsid != ANS_FW_NVME_USER_NSID) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_INVALID_NSID,
                                       ANS_FW_NVME_SC_ACCESS_DENIED);
            }
        } else if (cns != 0x01u && cns != 0x02u) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_ADMIN_CNS_BLOCKED,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if ((sqe->prp1 & 3ULL) != 0ULL) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if (!ans_fw_guest_pa_valid(fw, sqe->prp1, ANS_FW_PRP_PAGE_SIZE)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    case ANS_FW_ADMIN_GET_LOG_PAGE: {
        uint64_t numdl = (uint64_t)((sqe->cdw10 >> 16) & 0xFFFFu);
        uint64_t numdu = (uint64_t)(sqe->cdw11 & 0xFFFFu);
        uint64_t dwords = ((numdu << 16) | numdl) + 1ULL;
        uint64_t bytes = 0ULL;
        if (dwords > 1024ULL || fw_u64_mul_overflow(dwords, 4ULL, &bytes)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if ((sqe->prp1 & 3ULL) != 0ULL) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if (!ans_fw_guest_pa_valid(fw, sqe->prp1, bytes)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    case ANS_FW_ADMIN_SET_FEATURES: {
        uint8_t fid = (uint8_t)(sqe->cdw10 & 0xFFu);
        if (!fw_admin_feature_allowed(fid)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_ADMIN_FEATURE_BLOCKED,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        if (sqe->prp1 != 0ULL && !ans_fw_guest_pa_valid(fw, sqe->prp1, ANS_FW_PRP_PAGE_SIZE)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    case ANS_FW_ADMIN_GET_FEATURES: {
        uint8_t fid = (uint8_t)(sqe->cdw10 & 0xFFu);
        if (!fw_admin_feature_allowed(fid)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_ADMIN_FEATURE_BLOCKED,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if (sqe->prp1 != 0ULL && !ans_fw_guest_pa_valid(fw, sqe->prp1, ANS_FW_PRP_PAGE_SIZE)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    default:
        /* Default-deny all unlisted Admin opcodes */
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_ADMIN_OPCODE_BLOCKED,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }
}

static ans_fw_verdict_t fw_validate_io_lba_span(const ans_fw_policy_t *p,
                                                uint64_t slba,
                                                uint64_t nlb_1based,
                                                bool is_read_only)
{
    if (nlb_1based == 0ULL) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_LBA_OVERFLOW,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    uint64_t last_lba = 0ULL;
    if (fw_u64_add_overflow(slba, nlb_1based - 1ULL, &last_lba)) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_LBA_OVERFLOW,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }
    if (last_lba >= p->total_lbas) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_LBA_OUT_OF_DISK,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    /* Check GPT Primary / Backup metadata regions */
    if (fw_range_touches_gpt(p, slba, last_lba)) {
        if (!is_read_only) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GPT_WRITE_DENIED,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        if (fw_range_inside_primary_gpt(p, slba, last_lba) ||
            fw_range_inside_backup_gpt(p, slba, last_lba)) {
            return fw_make_verdict(ANS_FW_DECISION_VIRTUAL_GPT_READ, ANS_FW_REASON_NONE,
                                   ANS_FW_NVME_SC_SUCCESS);
        }
        /* Read crosses GPT boundary into data/protected space */
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GPT_CROSS_BOUNDARY,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    }

    /* Must be strictly inside a single allow-listed partition */
    if (fw_range_inside_allowed_part(p, slba, last_lba)) {
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE,
                               ANS_FW_NVME_SC_SUCCESS);
    }

    return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_LBA_PROTECTED_OR_UNLISTED,
                           ANS_FW_NVME_SC_ACCESS_DENIED);
}

ans_fw_verdict_t ans_fw_validate_sqe(const ans_fw_state_t *fw,
                                     uint32_t qid,
                                     const ans_fw_nvme_sqe_t *sqe,
                                     const ans_fw_dsm_range_t *shadow_dsm,
                                     uint32_t shadow_dsm_count)
{
    if (!fw || !fw->initialized || !fw->policy.sealed) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_UNSEALED_POLICY,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    }
    if (!sqe || qid >= ANS_FW_NUM_QUEUES) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_INVALID_QID_OR_TAG,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    /* Validate metadata pointer if set */
    if (sqe->metadata != 0ULL) {
        if ((sqe->metadata & 3ULL) != 0ULL ||
            !ans_fw_guest_pa_valid(fw, sqe->metadata, ANS_FW_PRP_PAGE_SIZE)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
    }

    if (qid == ANS_FW_QID_ADMIN) {
        return fw_validate_admin_sqe(fw, sqe);
    }

    /* I/O Queue: enforce NSID == 1 (protects hidden macOS/firmware namespaces NN > 1) */
    if (sqe->nsid != ANS_FW_NVME_USER_NSID) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_INVALID_NSID,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    }

    uint8_t op = sqe->opcode;
    if (op >= ANS_FW_IO_VENDOR_MIN) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_IO_OPCODE_BLOCKED,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    }

    if (op == ANS_FW_IO_FLUSH) {
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    if (op == ANS_FW_IO_READ || op == ANS_FW_IO_WRITE || op == ANS_FW_IO_COMPARE ||
        op == ANS_FW_IO_WRITE_ZEROES || op == ANS_FW_IO_WRITE_UNCORR) {
        uint64_t slba = ((uint64_t)sqe->cdw11 << 32) | (uint64_t)sqe->cdw10;
        /* NVMe CDW12[15:0] is 0-based NLB -> nlb_1based in [1..65536] */
        uint64_t nlb_1based = (uint64_t)(sqe->cdw12 & 0xFFFFu) + 1ULL;
        bool is_read_only = (op == ANS_FW_IO_READ);
        return fw_validate_io_lba_span(&fw->policy, slba, nlb_1based, is_read_only);
    }

    if (op == ANS_FW_IO_DSM) {
        uint32_t nr = (sqe->cdw10 & 0xFFu) + 1u;
        if (!shadow_dsm || shadow_dsm_count < nr || nr > ANS_FW_DSM_MAX_RANGES) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DSM_INVALID_RANGE,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        for (uint32_t i = 0; i < nr; i++) {
            uint64_t dsm_slba = shadow_dsm[i].slba;
            uint64_t dsm_nlb = (uint64_t)shadow_dsm[i].nlb;
            if (dsm_nlb == 0ULL) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DSM_INVALID_RANGE,
                                       ANS_FW_NVME_SC_INVALID_FIELD);
            }
            ans_fw_verdict_t rv = fw_validate_io_lba_span(&fw->policy, dsm_slba, dsm_nlb, false);
            if (rv.decision != ANS_FW_DECISION_ALLOW) {
                if (rv.reason != ANS_FW_REASON_LBA_OVERFLOW &&
                    rv.reason != ANS_FW_REASON_GPT_WRITE_DENIED) {
                    rv.reason = ANS_FW_REASON_DSM_INVALID_RANGE;
                }
                return rv;
            }
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_IO_OPCODE_BLOCKED,
                           ANS_FW_NVME_SC_INVALID_FIELD);
}

/* ==========================================================================
 * PRP / SGL DMA Validation & EL2 Shadow PRP List / Scatter Transfer Helpers
 * ========================================================================== */

typedef struct fw_dma_span {
    uint64_t gpa;
    uint32_t len;
} fw_dma_span_t;

static ans_fw_verdict_t fw_validate_and_shadow_prp_or_sgl(ans_fw_state_t *fw,
                                                          uint32_t qid,
                                                          uint32_t tag,
                                                          ans_fw_nvme_sqe_t *shadow_sqe,
                                                          uint64_t transfer_bytes,
                                                          const ans_fw_ops_t *ops,
                                                          void *ops_ctx,
                                                          bool *used_shadow_prp_out,
                                                          uint32_t *prp_entries_out,
                                                          fw_dma_span_t *spans_out,
                                                          uint32_t max_spans,
                                                          uint32_t *span_count_out)
{
    *used_shadow_prp_out = false;
    *prp_entries_out = 0u;
    if (span_count_out) {
        *span_count_out = 0u;
    }

    if (transfer_bytes == 0ULL) {
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    uint8_t psdt = (uint8_t)((shadow_sqe->flags >> 6) & 0x3u);

    /* SGL Mode (PSDT == 1 or 2) */
    if (psdt == 1u || psdt == 2u) {
        ans_fw_sgl_desc_t root;
        root.addr = shadow_sqe->prp1;
        root.len = (uint32_t)(shadow_sqe->prp2 & 0xFFFFFFFFu);
        root.rsvd[0] = (uint8_t)((shadow_sqe->prp2 >> 32) & 0xFFu);
        root.rsvd[1] = (uint8_t)((shadow_sqe->prp2 >> 40) & 0xFFu);
        root.rsvd[2] = (uint8_t)((shadow_sqe->prp2 >> 48) & 0xFFu);
        root.type_sub = (uint8_t)((shadow_sqe->prp2 >> 56) & 0xFFu);

        uint8_t sgl_type = (uint8_t)(root.type_sub >> 4);
        uint8_t sgl_sub = (uint8_t)(root.type_sub & 0xFu);

        if (sgl_type == 0x0u && sgl_sub == 0x0u) {
            /* Direct SGL Data Block */
            if (root.len == 0u || (uint64_t)root.len < transfer_bytes) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_SGL_INVALID,
                                       ANS_FW_NVME_SC_INVALID_FIELD);
            }
            if (!ans_fw_guest_pa_valid(fw, root.addr, (uint64_t)root.len)) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                       ANS_FW_NVME_SC_ACCESS_DENIED);
            }
            if (spans_out && span_count_out && max_spans >= 1u) {
                spans_out[0].gpa = root.addr;
                spans_out[0].len = (uint32_t)transfer_bytes;
                *span_count_out = 1u;
            }
            return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE,
                                   ANS_FW_NVME_SC_SUCCESS);
        }

        if ((sgl_type == 0x2u || sgl_type == 0x3u) && sgl_sub == 0x0u) {
            /* SGL Segment / Last Segment */
            if (root.len == 0u || (root.len % 16u) != 0u || root.len > ANS_FW_PRP_PAGE_SIZE) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_SGL_INVALID,
                                       ANS_FW_NVME_SC_INVALID_FIELD);
            }
            if ((root.addr & 7ULL) != 0ULL) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                                       ANS_FW_NVME_SC_INVALID_FIELD);
            }
            if (!ans_fw_guest_pa_valid(fw, root.addr, (uint64_t)root.len)) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                       ANS_FW_NVME_SC_ACCESS_DENIED);
            }
            if (!ops || !ops->read_guest_mem) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GUEST_MEM_FAULT,
                                       ANS_FW_NVME_SC_INVALID_FIELD);
            }

            /* Snapshot SGL segment into EL2-private shadow page */
            ans_fw_sgl_desc_t seg[ANS_FW_PRP_PAGE_SIZE / 16u];
            uint32_t count = root.len / 16u;
            if (!ops->read_guest_mem(ops_ctx, root.addr, seg, root.len)) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GUEST_MEM_FAULT,
                                       ANS_FW_NVME_SC_INVALID_FIELD);
            }

            uint64_t total_len = 0ULL;
            uint32_t sc = 0u;
            for (uint32_t i = 0; i < count; i++) {
                uint8_t etype = (uint8_t)(seg[i].type_sub >> 4);
                uint8_t esub = (uint8_t)(seg[i].type_sub & 0xFu);
                if (etype != 0x0u || esub != 0x0u || seg[i].len == 0u) {
                    return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_SGL_INVALID,
                                           ANS_FW_NVME_SC_INVALID_FIELD);
                }
                if (!ans_fw_guest_pa_valid(fw, seg[i].addr, (uint64_t)seg[i].len)) {
                    return fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                           ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                           ANS_FW_NVME_SC_ACCESS_DENIED);
                }
                if (fw_u64_add_overflow(total_len, (uint64_t)seg[i].len, &total_len)) {
                    return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_SGL_INVALID,
                                           ANS_FW_NVME_SC_INVALID_FIELD);
                }
                if (spans_out && span_count_out && sc < max_spans) {
                    spans_out[sc].gpa = seg[i].addr;
                    spans_out[sc].len = seg[i].len;
                    sc++;
                }
            }
            if (total_len < transfer_bytes) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_SGL_INVALID,
                                       ANS_FW_NVME_SC_INVALID_FIELD);
            }
            if (span_count_out) {
                *span_count_out = sc;
            }
            return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE,
                                   ANS_FW_NVME_SC_SUCCESS);
        }

        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_SGL_INVALID,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    if (psdt != 0u) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_SGL_INVALID,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    /* PRP Mode (PSDT == 0) */
    uint64_t prp1 = shadow_sqe->prp1;
    uint64_t prp2 = shadow_sqe->prp2;

    if (prp1 == 0ULL || (prp1 & 3ULL) != 0ULL) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    uint64_t first_off = prp1 & ANS_FW_PRP_PAGE_MASK;
    uint64_t first_max = ANS_FW_PRP_PAGE_SIZE - first_off;
    uint64_t first_len = (transfer_bytes < first_max) ? transfer_bytes : first_max;

    if (!ans_fw_guest_pa_valid(fw, prp1, first_len)) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    }

    uint32_t sc = 0u;
    if (spans_out && span_count_out && sc < max_spans) {
        spans_out[sc].gpa = prp1;
        spans_out[sc].len = (uint32_t)first_len;
        sc++;
    }

    uint64_t remaining = transfer_bytes - first_len;
    if (remaining == 0ULL) {
        if (span_count_out) {
            *span_count_out = sc;
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    if (remaining <= ANS_FW_PRP_PAGE_SIZE) {
        /* PRP2 is a direct 4 KiB-aligned second data page */
        if (prp2 == 0ULL || (prp2 & ANS_FW_PRP_PAGE_MASK) != 0ULL) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if (!ans_fw_guest_pa_valid(fw, prp2, remaining)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        if (spans_out && span_count_out && sc < max_spans) {
            spans_out[sc].gpa = prp2;
            spans_out[sc].len = (uint32_t)remaining;
            sc++;
        }
        if (span_count_out) {
            *span_count_out = sc;
        }
        return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
    }

    /* PRP2 points to a PRP List page: copy into EL2 shadow PRP list & validate every entry */
    uint64_t num_list_pages = (remaining + ANS_FW_PRP_PAGE_SIZE - 1ULL) / ANS_FW_PRP_PAGE_SIZE;
    if (num_list_pages > ANS_FW_PRP_MAX_ENTRIES) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }
    if (prp2 == 0ULL || (prp2 & 7ULL) != 0ULL) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }
    uint64_t list_bytes = num_list_pages * sizeof(uint64_t);
    /* PRP list entries must not cross a 4 KiB page boundary */
    if ((prp2 & ANS_FW_PRP_PAGE_MASK) + list_bytes > ANS_FW_PRP_PAGE_SIZE) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }
    if (!ans_fw_guest_pa_valid(fw, prp2, list_bytes)) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    }
    if (!ops || !ops->read_guest_mem) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GUEST_MEM_FAULT,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    uint64_t *shadow_list = fw->shadow_prp_list[qid][tag];
    fw_memset(shadow_list, 0, ANS_FW_PRP_MAX_ENTRIES * sizeof(uint64_t));
    if (!ops->read_guest_mem(ops_ctx, prp2, shadow_list, (size_t)list_bytes)) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GUEST_MEM_FAULT,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    uint64_t left = remaining;
    for (uint32_t i = 0; i < (uint32_t)num_list_pages; i++) {
        uint64_t page_pa = shadow_list[i];
        uint64_t chunk = (left < ANS_FW_PRP_PAGE_SIZE) ? left : ANS_FW_PRP_PAGE_SIZE;
        if (page_pa == 0ULL || (page_pa & ANS_FW_PRP_PAGE_MASK) != 0ULL) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_MISALIGNED,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
        if (!ans_fw_guest_pa_valid(fw, page_pa, chunk)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                   ANS_FW_NVME_SC_ACCESS_DENIED);
        }
        if (spans_out && span_count_out && sc < max_spans) {
            spans_out[sc].gpa = page_pa;
            spans_out[sc].len = (uint32_t)chunk;
            sc++;
        }
        left -= chunk;
    }

    /* Rewrite shadow SQE PRP2 to EL2-private shadow PRP list PA (TOCTOU-proof!) */
    if (fw->q[qid].shadow_prp_base_pa != 0ULL) {
        shadow_sqe->prp2 = fw->q[qid].shadow_prp_base_pa + ((uint64_t)tag * ANS_FW_PRP_PAGE_SIZE);
    }
    *used_shadow_prp_out = true;
    *prp_entries_out = (uint32_t)num_list_pages;
    if (span_count_out) {
        *span_count_out = sc;
    }
    return fw_make_verdict(ANS_FW_DECISION_ALLOW, ANS_FW_REASON_NONE, ANS_FW_NVME_SC_SUCCESS);
}

static void fw_account_block(ans_fw_state_t *fw, ans_fw_block_reason_t reason)
{
    fw->stats.blocked_total++;
    switch (reason) {
    case ANS_FW_REASON_ADMIN_OPCODE_BLOCKED:
    case ANS_FW_REASON_ADMIN_FEATURE_BLOCKED:
    case ANS_FW_REASON_ADMIN_CNS_BLOCKED:
        fw->stats.blocked_admin++;
        break;
    case ANS_FW_REASON_LBA_PROTECTED_OR_UNLISTED:
    case ANS_FW_REASON_LBA_OUT_OF_DISK:
    case ANS_FW_REASON_GPT_CROSS_BOUNDARY:
        fw->stats.blocked_lba++;
        break;
    case ANS_FW_REASON_GPT_WRITE_DENIED:
        fw->stats.blocked_gpt_write++;
        break;
    case ANS_FW_REASON_LBA_OVERFLOW:
        fw->stats.blocked_overflow++;
        break;
    case ANS_FW_REASON_DSM_INVALID_RANGE:
        fw->stats.blocked_dsm++;
        break;
    case ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM:
    case ANS_FW_REASON_DMA_MISALIGNED:
    case ANS_FW_REASON_SGL_INVALID:
        fw->stats.blocked_dma++;
        break;
    case ANS_FW_REASON_INVALID_NSID:
        fw->stats.blocked_nsid++;
        break;
    case ANS_FW_REASON_TCB_MISMATCH:
        fw->stats.blocked_tcb_mismatch++;
        break;
    default:
        break;
    }
}

static uint8_t fw_dma_flags_for_sqe(uint32_t qid, const ans_fw_nvme_sqe_t *sqe)
{
    if (qid == ANS_FW_QID_ADMIN) {
        switch (sqe->opcode) {
        case ANS_FW_ADMIN_IDENTIFY:
        case ANS_FW_ADMIN_GET_LOG_PAGE:
            return ANS_FW_DMA_FROM_DEVICE;
        case ANS_FW_ADMIN_GET_FEATURES:
            return (sqe->prp1 != 0ULL) ? ANS_FW_DMA_FROM_DEVICE : ANS_FW_DMA_NONE;
        case ANS_FW_ADMIN_SET_FEATURES:
        case ANS_FW_ADMIN_CREATE_SQ:
        case ANS_FW_ADMIN_CREATE_CQ:
            return (sqe->prp1 != 0ULL) ? ANS_FW_DMA_TO_DEVICE : ANS_FW_DMA_NONE;
        default:
            return ANS_FW_DMA_NONE;
        }
    }
    switch (sqe->opcode) {
    case ANS_FW_IO_READ:
        return ANS_FW_DMA_FROM_DEVICE;
    case ANS_FW_IO_WRITE:
    case ANS_FW_IO_COMPARE:
    case ANS_FW_IO_DSM:
        return ANS_FW_DMA_TO_DEVICE;
    default:
        return ANS_FW_DMA_NONE;
    }
}

static void fw_build_authoritative_tcb(ans_fw_nvmmu_tcb_t *tcb,
                                       uint32_t qid,
                                       uint32_t tag,
                                       const ans_fw_nvme_sqe_t *shadow_sqe,
                                       bool hw_real_mode)
{
    fw_memset(tcb, 0, sizeof(*tcb));
    /* Real Apple ANS2 NVMMU hardware requires tcb->opcode == 0 for standard NVMe TCBs
     * (matching m1n1/src/nvme.c, AppleAnsDxe.c, ans_nvmmu.c & Linux drivers/nvme/host/apple.c). */
    tcb->opcode = hw_real_mode ? 0u : shadow_sqe->opcode;
    tcb->dma_flags = fw_dma_flags_for_sqe(qid, shadow_sqe);
    tcb->slot_id = (uint8_t)tag;
    if (hw_real_mode) {
        tcb->length = shadow_sqe->cdw12 & 0xFFFFu;
    } else if (qid == ANS_FW_QID_IO &&
               (shadow_sqe->opcode == ANS_FW_IO_READ ||
                shadow_sqe->opcode == ANS_FW_IO_WRITE ||
                shadow_sqe->opcode == ANS_FW_IO_COMPARE)) {
        tcb->length = shadow_sqe->cdw12 & 0xFFFFu;
    } else if (qid == ANS_FW_QID_IO && shadow_sqe->opcode == ANS_FW_IO_DSM) {
        tcb->length = shadow_sqe->cdw10 & 0xFFu;
    }
    tcb->prp1 = shadow_sqe->prp1;
    tcb->prp2 = shadow_sqe->prp2;
}

static bool fw_fulfill_virtual_gpt_read(const ans_fw_state_t *fw,
                                        uint64_t slba,
                                        uint64_t nlb_1based,
                                        const fw_dma_span_t *spans,
                                        uint32_t span_count,
                                        const ans_fw_ops_t *ops,
                                        void *ops_ctx)
{
    if (!ops || !ops->write_guest_mem) {
        return false;
    }

    uint32_t lba_sz = fw->policy.lba_size;
    uint8_t lba_buf[ANS_FW_LBA_SIZE_4K];
    uint32_t span_idx = 0u;
    uint32_t span_off = 0u;

    for (uint64_t i = 0; i < nlb_1based; i++) {
        if (!ans_fw_read_virtual_gpt_lba(&fw->policy, slba + i, lba_buf, lba_sz)) {
            return false;
        }
        uint32_t copied = 0u;
        while (copied < lba_sz) {
            if (span_idx >= span_count) {
                return false;
            }
            uint32_t avail = spans[span_idx].len - span_off;
            uint32_t need = lba_sz - copied;
            uint32_t chunk = (avail < need) ? avail : need;
            if (!ops->write_guest_mem(ops_ctx, spans[span_idx].gpa + span_off,
                                      &lba_buf[copied], chunk)) {
                return false;
            }
            copied += chunk;
            span_off += chunk;
            if (span_off == spans[span_idx].len) {
                span_idx++;
                span_off = 0u;
            }
        }
    }
    return true;
}

/* ==========================================================================
 * TOCTOU-Proof Shadow Submission Engine
 * ========================================================================== */

ans_fw_verdict_t ans_fw_shadow_submit(ans_fw_state_t *fw,
                                      uint32_t qid,
                                      uint32_t tag,
                                      const ans_fw_ops_t *ops,
                                      void *ops_ctx)
{
    if (!fw || !fw->initialized || !fw->policy.sealed) {
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_UNSEALED_POLICY,
                               ANS_FW_NVME_SC_ACCESS_DENIED);
    }
    if (qid >= ANS_FW_NUM_QUEUES || tag >= ANS_FW_QUEUE_DEPTH) {
        fw_account_block(fw, ANS_FW_REASON_INVALID_QID_OR_TAG);
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_INVALID_QID_OR_TAG,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }
    if (!ops || !ops->read_guest_mem) {
        fw_account_block(fw, ANS_FW_REASON_GUEST_MEM_FAULT);
        return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GUEST_MEM_FAULT,
                               ANS_FW_NVME_SC_INVALID_FIELD);
    }

    uint64_t guest_sq_slot_pa = fw->q[qid].guest_sq_pa + ((uint64_t)tag * sizeof(ans_fw_nvme_sqe_t));
    if (!ans_fw_guest_pa_valid(fw, guest_sq_slot_pa, sizeof(ans_fw_nvme_sqe_t))) {
        ans_fw_verdict_t v = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                             ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                             ANS_FW_NVME_SC_ACCESS_DENIED);
        fw_account_block(fw, v.reason);
        if (ops->emit_synth_cqe) {
            ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                    v.nvme_sct, v.nvme_sc, true);
            ops->emit_synth_cqe(ops_ctx, qid, &cqe);
        }
        return v;
    }

    /* Step 1: Atomically snapshot guest SQE into EL2-private shadow slot */
    ans_fw_nvme_sqe_t *shadow_sqe = &fw->shadow_sq[qid][tag];
    fw_memset(shadow_sqe, 0, sizeof(*shadow_sqe));
    if (!ops->read_guest_mem(ops_ctx, guest_sq_slot_pa, shadow_sqe, sizeof(*shadow_sqe))) {
        ans_fw_verdict_t v = fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GUEST_MEM_FAULT,
                                             ANS_FW_NVME_SC_INVALID_FIELD);
        fw_account_block(fw, v.reason);
        if (ops->emit_synth_cqe) {
            ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                    v.nvme_sct, v.nvme_sc, true);
            ops->emit_synth_cqe(ops_ctx, qid, &cqe);
        }
        return v;
    }
    /* Force shadow tag to match the doorbell tag */
    shadow_sqe->tag = (uint8_t)tag;

    /* Step 1b: If guest TCB base is configured, snapshot & verify guest TCB against SQE
     * (blocks NVMMU TCB/SQE desynchronization attacks targeting EL2 RAM!) */
    if (fw->q[qid].guest_tcb_pa != 0ULL) {
        uint64_t guest_tcb_slot_pa = fw->q[qid].guest_tcb_pa +
                                     ((uint64_t)tag * sizeof(ans_fw_nvmmu_tcb_t));
        if (!ans_fw_guest_pa_valid(fw, guest_tcb_slot_pa, sizeof(ans_fw_nvmmu_tcb_t))) {
            ans_fw_verdict_t v = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                 ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                                 ANS_FW_NVME_SC_ACCESS_DENIED);
            fw_account_block(fw, v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        v.nvme_sct, v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return v;
        }
        ans_fw_nvmmu_tcb_t guest_tcb_snap;
        if (!ops->read_guest_mem(ops_ctx, guest_tcb_slot_pa, &guest_tcb_snap,
                                 sizeof(guest_tcb_snap))) {
            ans_fw_verdict_t v = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                 ANS_FW_REASON_GUEST_MEM_FAULT,
                                                 ANS_FW_NVME_SC_INVALID_FIELD);
            fw_account_block(fw, v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        v.nvme_sct, v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return v;
        }
        /* Reject if guest populated a mismatched TCB (e.g. pointing TCB PRP1 at EL2 RAM!).
         * Note: real Apple ANS2 drivers (AppleAnsDxe, AppleAns.sys, m1n1, Linux) always set
         * tcb.opcode == 0 for standard NVMe commands, while host tests mirror sqe.opcode. */
        if ((guest_tcb_snap.opcode != 0u && guest_tcb_snap.opcode != shadow_sqe->opcode) ||
            guest_tcb_snap.prp1 != shadow_sqe->prp1 ||
            guest_tcb_snap.prp2 != shadow_sqe->prp2) {
            ans_fw_verdict_t v = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                 ANS_FW_REASON_TCB_MISMATCH,
                                                 ANS_FW_NVME_SC_ACCESS_DENIED);
            fw_account_block(fw, v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        v.nvme_sct, v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return v;
        }
    }

    /* Step 2: If I/O DSM (TRIM), snapshot DSM range list into EL2 bounce buffer FIRST */
    const ans_fw_dsm_range_t *dsm_ptr = NULL;
    uint32_t dsm_count = 0u;
    uint64_t shadow_dsm_pa = 0ULL;

    if (qid == ANS_FW_QID_IO && shadow_sqe->opcode == ANS_FW_IO_DSM) {
        uint32_t nr = (shadow_sqe->cdw10 & 0xFFu) + 1u;
        uint64_t dsm_bytes = (uint64_t)nr * sizeof(ans_fw_dsm_range_t);
        if (nr > ANS_FW_DSM_MAX_RANGES || (shadow_sqe->prp1 & 3ULL) != 0ULL) {
            ans_fw_verdict_t v = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                 ANS_FW_REASON_DMA_MISALIGNED,
                                                 ANS_FW_NVME_SC_INVALID_FIELD);
            fw_account_block(fw, v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        v.nvme_sct, v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return v;
        }
        /* DSM list must fit within single 4 KiB page and reside strictly in guest RAM */
        if ((shadow_sqe->prp1 & ANS_FW_PRP_PAGE_MASK) + dsm_bytes > ANS_FW_PRP_PAGE_SIZE ||
            !ans_fw_guest_pa_valid(fw, shadow_sqe->prp1, dsm_bytes)) {
            ans_fw_verdict_t v = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                 ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                                 ANS_FW_NVME_SC_ACCESS_DENIED);
            fw_account_block(fw, v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        v.nvme_sct, v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return v;
        }
        fw_memset(fw->shadow_dsm_buf[tag], 0, sizeof(fw->shadow_dsm_buf[tag]));
        if (!ops->read_guest_mem(ops_ctx, shadow_sqe->prp1, fw->shadow_dsm_buf[tag],
                                 (size_t)dsm_bytes)) {
            ans_fw_verdict_t v = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                 ANS_FW_REASON_GUEST_MEM_FAULT,
                                                 ANS_FW_NVME_SC_INVALID_FIELD);
            fw_account_block(fw, v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        v.nvme_sct, v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return v;
        }
        dsm_ptr = fw->shadow_dsm_buf[tag];
        dsm_count = nr;
        if (fw->q[qid].shadow_dsm_base_pa != 0ULL) {
            shadow_dsm_pa = fw->q[qid].shadow_dsm_base_pa +
                            ((uint64_t)tag * ANS_FW_PRP_PAGE_SIZE);
        }
    }

    /* Step 3: Validate ONLY the EL2-private shadow SQE & shadow DSM bounce buffer */
    ans_fw_verdict_t v = ans_fw_validate_sqe(fw, qid, shadow_sqe, dsm_ptr, dsm_count);
    if (v.decision == ANS_FW_DECISION_BLOCK) {
        fw_account_block(fw, v.reason);
        if (ops->emit_synth_cqe) {
            ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                    v.nvme_sct, v.nvme_sc, true);
            ops->emit_synth_cqe(ops_ctx, qid, &cqe);
        }
        return v;
    }

    /* Step 4: Validate PRP1 / PRP2 / PRP List / SGL strictly inside guest RAM */
    bool used_shadow_prp = false;
    uint32_t shadow_prp_entries = 0u;
    fw_dma_span_t gpt_spans[64];
    uint32_t gpt_span_count = 0u;

    if (qid == ANS_FW_QID_IO &&
        (shadow_sqe->opcode == ANS_FW_IO_READ ||
         shadow_sqe->opcode == ANS_FW_IO_WRITE ||
         shadow_sqe->opcode == ANS_FW_IO_COMPARE)) {
        uint64_t nlb_1based = (uint64_t)(shadow_sqe->cdw12 & 0xFFFFu) + 1ULL;
        uint64_t xfer_bytes = 0ULL;
        if (fw_u64_mul_overflow(nlb_1based, (uint64_t)fw->policy.lba_size, &xfer_bytes)) {
            v = fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_LBA_OVERFLOW,
                                ANS_FW_NVME_SC_INVALID_FIELD);
            fw_account_block(fw, v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        v.nvme_sct, v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return v;
        }
        bool need_spans = (v.decision == ANS_FW_DECISION_VIRTUAL_GPT_READ);
        ans_fw_verdict_t dma_v = fw_validate_and_shadow_prp_or_sgl(
            fw, qid, tag, shadow_sqe, xfer_bytes, ops, ops_ctx,
            &used_shadow_prp, &shadow_prp_entries,
            need_spans ? gpt_spans : NULL, need_spans ? 64u : 0u,
            need_spans ? &gpt_span_count : NULL);
        if (dma_v.decision != ANS_FW_DECISION_ALLOW) {
            fw_account_block(fw, dma_v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        dma_v.nvme_sct, dma_v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return dma_v;
        }
    } else if (qid == ANS_FW_QID_IO &&
               (shadow_sqe->opcode == ANS_FW_IO_FLUSH ||
                shadow_sqe->opcode == ANS_FW_IO_WRITE_ZEROES ||
                shadow_sqe->opcode == ANS_FW_IO_WRITE_UNCORR)) {
        /* Defense-in-depth: block any EL2/OOB PA smuggled in no-data I/O SQE PRP fields,
         * and scrub PRP1/PRP2 to zero before hardware submission. */
        if ((shadow_sqe->prp1 != 0ULL && !ans_fw_guest_pa_valid(fw, shadow_sqe->prp1, 4ULL)) ||
            (shadow_sqe->prp2 != 0ULL && !ans_fw_guest_pa_valid(fw, shadow_sqe->prp2, 4ULL))) {
            ans_fw_verdict_t dma_v = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                     ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
                                                     ANS_FW_NVME_SC_ACCESS_DENIED);
            fw_account_block(fw, dma_v.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        dma_v.nvme_sct, dma_v.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return dma_v;
        }
        shadow_sqe->prp1 = 0ULL;
        shadow_sqe->prp2 = 0ULL;
    }

    /* For Admin Create I/O CQ, validate QID == 1 and record guest I/O CQ PA */
    if (qid == ANS_FW_QID_ADMIN && shadow_sqe->opcode == ANS_FW_ADMIN_CREATE_CQ) {
        uint16_t target_cqid = (uint16_t)(shadow_sqe->cdw10 & 0xFFFFu);
        if (target_cqid != ANS_FW_QID_IO) {
            ans_fw_verdict_t ev = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                  ANS_FW_REASON_INVALID_QID_OR_TAG,
                                                  ANS_FW_NVME_SC_INVALID_FIELD);
            fw_account_block(fw, ev.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        ev.nvme_sct, ev.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return ev;
        }
        fw->q[ANS_FW_QID_IO].guest_cq_pa = shadow_sqe->prp1;
    }

    /* For Admin Create I/O SQ, record guest I/O SQ PA and substitute EL2 shadow SQ PA */
    if (qid == ANS_FW_QID_ADMIN && shadow_sqe->opcode == ANS_FW_ADMIN_CREATE_SQ) {
        uint16_t target_sqid = (uint16_t)(shadow_sqe->cdw10 & 0xFFFFu);
        if (target_sqid != ANS_FW_QID_IO) {
            ans_fw_verdict_t ev = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                  ANS_FW_REASON_INVALID_QID_OR_TAG,
                                                  ANS_FW_NVME_SC_INVALID_FIELD);
            fw_account_block(fw, ev.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        ev.nvme_sct, ev.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return ev;
        }
        fw->q[ANS_FW_QID_IO].guest_sq_pa = shadow_sqe->prp1;
        if (fw->q[ANS_FW_QID_IO].shadow_sq_pa != 0ULL) {
            shadow_sqe->prp1 = fw->q[ANS_FW_QID_IO].shadow_sq_pa;
        }
    }

    /* For DSM, redirect shadow SQE PRP1 to the EL2-private shadow DSM bounce buffer PA */
    if (qid == ANS_FW_QID_IO && shadow_sqe->opcode == ANS_FW_IO_DSM && shadow_dsm_pa != 0ULL) {
        shadow_sqe->prp1 = shadow_dsm_pa;
        shadow_sqe->prp2 = 0ULL;
    }

    /* Step 5: Construct authoritative EL2 shadow TCB from validated shadow SQE */
    ans_fw_nvmmu_tcb_t *shadow_tcb = &fw->shadow_tcb[qid][tag];
    fw_build_authoritative_tcb(shadow_tcb, qid, tag, shadow_sqe, fw->hw_nvmmu_real_mode);

    /* Optional TOCTOU test hook: hostile guest may now mutate guest SQE/TCB/PRP/DSM RAM!
     * EL2 MUST NOT re-read any guest memory after this point! */
    if (ops->post_validate_hook) {
        ops->post_validate_hook(ops_ctx, qid, tag);
    }

    /* Step 6a: Virtualized read-only GPT read (never touches raw disk GPT!) */
    if (v.decision == ANS_FW_DECISION_VIRTUAL_GPT_READ) {
        uint64_t slba = ((uint64_t)shadow_sqe->cdw11 << 32) | (uint64_t)shadow_sqe->cdw10;
        uint64_t nlb_1based = (uint64_t)(shadow_sqe->cdw12 & 0xFFFFu) + 1ULL;
        if (!fw_fulfill_virtual_gpt_read(fw, slba, nlb_1based, gpt_spans, gpt_span_count,
                                         ops, ops_ctx)) {
            ans_fw_verdict_t ev = fw_make_verdict(ANS_FW_DECISION_BLOCK,
                                                  ANS_FW_REASON_GUEST_MEM_FAULT,
                                                  ANS_FW_NVME_SC_INVALID_FIELD);
            fw_account_block(fw, ev.reason);
            if (ops->emit_synth_cqe) {
                ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                        ev.nvme_sct, ev.nvme_sc, true);
                ops->emit_synth_cqe(ops_ctx, qid, &cqe);
            }
            return ev;
        }
        fw->stats.virtual_gpt_reads++;
        if (fw->hw_nvmmu_real_mode && ops->hw_emit_shadow) {
            /* Submit a real zero-DMA NVMe I/O FLUSH carrying the guest's exact 16-bit CID
             * (tag + rsvd) so ANS2 hardware emits the SUCCESS CQE at its exact internal CQ
             * tail + phase and fires the hardware IRQ (zero CQ tail desync on Apple silicon). */
            uint8_t saved_rsvd = shadow_sqe->rsvd;
            fw_memset(shadow_sqe, 0, sizeof(*shadow_sqe));
            shadow_sqe->opcode = ANS_FW_IO_FLUSH;
            shadow_sqe->tag = (uint8_t)tag;
            shadow_sqe->rsvd = saved_rsvd;
            shadow_sqe->nsid = ANS_FW_NVME_USER_NSID;
            fw_build_authoritative_tcb(shadow_tcb, qid, tag, shadow_sqe, true);
            if (!ops->hw_emit_shadow(ops_ctx, qid, tag, shadow_sqe, shadow_tcb,
                                     0ULL, NULL, 0u, 0ULL, NULL, 0u)) {
                return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GUEST_MEM_FAULT,
                                       ANS_FW_NVME_SC_INVALID_FIELD);
            }
            return v;
        }
        if (ops->emit_synth_cqe) {
            ans_fw_nvme_cqe_t cqe = ans_fw_make_cqe((uint16_t)tag, fw->q[qid].cq_phase,
                                                    ANS_FW_NVME_SCT_GENERIC,
                                                    ANS_FW_NVME_SC_SUCCESS, false);
            ops->emit_synth_cqe(ops_ctx, qid, &cqe);
        }
        return v;
    }

    /* Step 6b: Emit validated EL2 shadow SQE + shadow TCB + hardware doorbell */
    uint64_t shadow_prp_pa = 0ULL;
    if (used_shadow_prp && fw->q[qid].shadow_prp_base_pa != 0ULL) {
        shadow_prp_pa = fw->q[qid].shadow_prp_base_pa + ((uint64_t)tag * ANS_FW_PRP_PAGE_SIZE);
    }

    if (ops->hw_emit_shadow) {
        if (!ops->hw_emit_shadow(ops_ctx, qid, tag, shadow_sqe, shadow_tcb,
                                 shadow_dsm_pa, dsm_ptr, dsm_count,
                                 shadow_prp_pa,
                                 used_shadow_prp ? fw->shadow_prp_list[qid][tag] : NULL,
                                 shadow_prp_entries)) {
            return fw_make_verdict(ANS_FW_DECISION_BLOCK, ANS_FW_REASON_GUEST_MEM_FAULT,
                                   ANS_FW_NVME_SC_INVALID_FIELD);
        }
    }

    fw->stats.submitted_hw++;
    return v;
}

/* ==========================================================================
 * SART Guest-RAM Clamp & Stage-2 Unmap Planner
 * ========================================================================== */

bool ans_fw_sart_clamp_plan(ans_fw_sart_clamp_plan_t *plan,
                            uint32_t sart_version,
                            uint64_t phys_ram_base,
                            uint64_t guest_ram_base,
                            uint64_t guest_ram_size,
                            uint64_t sart_mmio_base,
                            uint64_t sart_mmio_size,
                            uint64_t asc_mmio_base,
                            uint64_t asc_mmio_size)
{
    if (!plan) {
        return false;
    }
    fw_memset(plan, 0, sizeof(*plan));

    uint64_t max_pages = 0ULL;
    uint8_t allow_flags = 0u;
    switch (sart_version) {
    case 0u:
        max_pages = ANS_FW_SART0_MAX_PAGES;
        allow_flags = ANS_FW_SART0_FLAGS_ALLOW;
        break;
    case 2u:
        max_pages = ANS_FW_SART2_MAX_PAGES;
        allow_flags = ANS_FW_SART_FLAGS_ALLOW;
        break;
    case 3u:
        max_pages = ANS_FW_SART3_MAX_PAGES;
        allow_flags = ANS_FW_SART_FLAGS_ALLOW;
        break;
    case 4u:
        max_pages = ANS_FW_SART4_MAX_PAGES;
        allow_flags = ANS_FW_SART_FLAGS_ALLOW;
        break;
    default:
        return false;
    }

    if (guest_ram_size == 0ULL || guest_ram_base < phys_ram_base) {
        return false;
    }
    if ((phys_ram_base & (ANS_FW_SART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (guest_ram_base & (ANS_FW_SART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (guest_ram_size & (ANS_FW_SART_PAGE_SIZE - 1ULL)) != 0ULL) {
        return false;
    }
    if (sart_mmio_size == 0ULL || asc_mmio_size == 0ULL ||
        (sart_mmio_base & ANS_FW_STAGE2_PAGE_MASK) != 0ULL ||
        (asc_mmio_base & ANS_FW_STAGE2_PAGE_MASK) != 0ULL) {
        return false;
    }

    uint64_t guest_end = 0ULL;
    uint64_t sart_end = 0ULL;
    uint64_t asc_end = 0ULL;
    if (fw_u64_add_overflow(guest_ram_base, guest_ram_size, &guest_end) ||
        fw_u64_add_overflow(sart_mmio_base, sart_mmio_size, &sart_end) ||
        fw_u64_add_overflow(asc_mmio_base, asc_mmio_size, &asc_end)) {
        return false;
    }

    /* Guest RAM must not overlap SART or ASC MMIO */
    if (fw_ranges_overlap(guest_ram_base, guest_end - 1ULL, sart_mmio_base, sart_end - 1ULL) ||
        fw_ranges_overlap(guest_ram_base, guest_end - 1ULL, asc_mmio_base, asc_end - 1ULL)) {
        return false;
    }

    uint64_t max_chunk_bytes = max_pages << ANS_FW_SART_PAGE_SHIFT;
    uint64_t cursor = guest_ram_base;
    uint64_t remaining = guest_ram_size;
    uint32_t slot = 0u;

    while (remaining > 0ULL) {
        if (slot >= ANS_FW_SART_MAX_ENTRIES) {
            return false;
        }
        uint64_t chunk = (remaining < max_chunk_bytes) ? remaining : max_chunk_bytes;
        /* Invariant: every SART slot strictly excludes EL2 [phys_ram_base, guest_ram_base) */
        if (cursor < guest_ram_base) {
            return false;
        }
        plan->entries[slot].slot = slot;
        plan->entries[slot].flags = allow_flags;
        plan->entries[slot].paddr = cursor;
        plan->entries[slot].size = chunk;
        slot++;
        cursor += chunk;
        remaining -= chunk;
    }

    plan->sart_version = sart_version;
    plan->entry_count = slot;
    plan->el2_ram_excluded.base = phys_ram_base;
    plan->el2_ram_excluded.size = guest_ram_base - phys_ram_base;
    plan->sart_mmio_unmap.base = sart_mmio_base;
    plan->sart_mmio_unmap.size = sart_mmio_size;
    plan->asc_mmio_unmap.base = asc_mmio_base;
    plan->asc_mmio_unmap.size = asc_mmio_size;
    plan->valid = true;
    return true;
}

bool ans_fw_sart_plan_allows_pa(const ans_fw_sart_clamp_plan_t *plan,
                                uint64_t pa,
                                uint64_t len)
{
    if (!plan || !plan->valid || len == 0ULL) {
        return false;
    }
    uint64_t end = 0ULL;
    if (fw_u64_add_overflow(pa, len, &end)) {
        return false;
    }
    /* Hard reject any touch of excluded EL2 RAM or SART/ASC MMIO */
    if (plan->el2_ram_excluded.size > 0ULL &&
        fw_ranges_overlap(pa, end - 1ULL, plan->el2_ram_excluded.base,
                          plan->el2_ram_excluded.base + plan->el2_ram_excluded.size - 1ULL)) {
        return false;
    }
    if (fw_ranges_overlap(pa, end - 1ULL, plan->sart_mmio_unmap.base,
                          plan->sart_mmio_unmap.base + plan->sart_mmio_unmap.size - 1ULL) ||
        fw_ranges_overlap(pa, end - 1ULL, plan->asc_mmio_unmap.base,
                          plan->asc_mmio_unmap.base + plan->asc_mmio_unmap.size - 1ULL)) {
        return false;
    }

    /* Range [pa, end) may span contiguous SART entries */
    uint64_t cur = pa;
    while (cur < end) {
        bool advanced = false;
        for (uint32_t i = 0; i < plan->entry_count; i++) {
            uint64_t eb = plan->entries[i].paddr;
            uint64_t ee = eb + plan->entries[i].size;
            if (cur >= eb && cur < ee) {
                cur = (ee < end) ? ee : end;
                advanced = true;
                break;
            }
        }
        if (!advanced) {
            return false;
        }
    }
    return true;
}

/* ==========================================================================
 * 3-Page Trapped NVMe MMIO Handler (+0x00000, +0x24000, +0x28000)
 * ========================================================================== */

static bool fw_offset_in_trapped_pages(uint32_t offset, uint32_t width)
{
    if (width != 4u && width != 8u) {
        return false;
    }
    if ((offset & (width - 1u)) != 0u) {
        return false;
    }
    if (offset + width <= (ANS_FW_MMIO_PAGE_CTRL + ANS_FW_MMIO_PAGE_SIZE)) {
        return true;
    }
    if (offset >= ANS_FW_MMIO_PAGE_DOORBELL &&
        (offset + width) <= (ANS_FW_MMIO_PAGE_DOORBELL + ANS_FW_MMIO_PAGE_SIZE)) {
        return true;
    }
    if (offset >= ANS_FW_MMIO_PAGE_NVMMU &&
        (offset + width) <= (ANS_FW_MMIO_PAGE_NVMMU + ANS_FW_MMIO_PAGE_SIZE)) {
        return true;
    }
    return false;
}

/* Handle both 64-bit (width=8) and split 32-bit lo/hi (width=4 at base/base+4)
 * accesses to queue base PA registers (ASQ, ACQ, IOQ_CMDS, IOQ_CQES, NVMMU_*_BASE). */
static ans_fw_mmio_result_t fw_handle_64b_queue_reg(ans_fw_state_t *fw,
                                                    uint32_t base_off,
                                                    uint32_t offset,
                                                    bool is_write,
                                                    uint32_t width,
                                                    uint64_t *val,
                                                    uint64_t *guest_pa_slot,
                                                    uint32_t *pending_lo,
                                                    bool *has_pending_lo,
                                                    uint64_t hw_override_pa,
                                                    uint64_t min_bytes,
                                                    const ans_fw_ops_t *ops,
                                                    void *ops_ctx)
{
    bool is_hi = (offset == (base_off + 4u));
    if (is_hi && width != 4u) {
        return ANS_FW_MMIO_REJECTED;
    }

    if (!is_write) {
        if (width == 8u) {
            uint64_t cur = *guest_pa_slot;
            if (*has_pending_lo) {
                cur = (cur & 0xFFFFFFFF00000000ULL) | (uint64_t)*pending_lo;
            }
            *val = cur;
        } else if (is_hi) {
            *val = (uint32_t)(*guest_pa_slot >> 32);
        } else {
            *val = *has_pending_lo ? (uint64_t)*pending_lo
                                   : (uint32_t)(*guest_pa_slot & 0xFFFFFFFFu);
        }
        return ANS_FW_MMIO_HANDLED;
    }

    uint64_t gpa = 0ULL;
    if (width == 8u) {
        *has_pending_lo = false;
        gpa = *val;
    } else if (!is_hi) {
        /* 32-bit low half write: latch and defer validation + HW write until high half */
        *pending_lo = (uint32_t)(*val & 0xFFFFFFFFu);
        *has_pending_lo = true;
        return ANS_FW_MMIO_HANDLED;
    } else {
        /* 32-bit high half write: assemble complete 64-bit guest PA */
        uint32_t lo = *has_pending_lo ? *pending_lo : (uint32_t)(*guest_pa_slot & 0xFFFFFFFFu);
        *has_pending_lo = false;
        gpa = ((uint64_t)(uint32_t)(*val & 0xFFFFFFFFu) << 32) | (uint64_t)lo;
    }

    if ((gpa & ANS_FW_PRP_PAGE_MASK) != 0ULL || !ans_fw_guest_pa_valid(fw, gpa, min_bytes)) {
        fw_account_block(fw, ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM);
        return ANS_FW_MMIO_REJECTED;
    }

    *guest_pa_slot = gpa;
    uint64_t hw_pa = (hw_override_pa != 0ULL) ? hw_override_pa : gpa;
    if (ops && ops->hw_mmio_write) {
        ops->hw_mmio_write(ops_ctx, base_off, 8u, hw_pa);
    }
    return ANS_FW_MMIO_HANDLED;
}

ans_fw_mmio_result_t ans_fw_trap_mmio_page(ans_fw_state_t *fw,
                                           uint32_t offset,
                                           bool is_write,
                                           uint32_t width,
                                           uint64_t *val,
                                           const ans_fw_ops_t *ops,
                                           void *ops_ctx,
                                           ans_fw_verdict_t *last_verdict_out)
{
    if (!fw || !fw->initialized || !val) {
        return ANS_FW_MMIO_REJECTED;
    }
    if (!fw_offset_in_trapped_pages(offset, width)) {
        return ANS_FW_MMIO_UNTRAPPED;
    }

    /* ---------------- Page 1: +0x24000 Linear SQ & Doorbells ---------------- */
    if (offset >= ANS_FW_MMIO_PAGE_DOORBELL &&
        offset < (ANS_FW_MMIO_PAGE_DOORBELL + ANS_FW_MMIO_PAGE_SIZE)) {
        if (offset == ANS_FW_REG_DB_LINEAR_ASQ || offset == ANS_FW_REG_DB_LINEAR_IOSQ) {
            if (!is_write || width != 4u) {
                return ANS_FW_MMIO_REJECTED;
            }
            uint32_t qid = (offset == ANS_FW_REG_DB_LINEAR_ASQ) ? ANS_FW_QID_ADMIN : ANS_FW_QID_IO;
            uint32_t tag = (uint32_t)(*val & 0xFFFFFFFFu);
            if (tag >= ANS_FW_QUEUE_DEPTH) {
                fw_account_block(fw, ANS_FW_REASON_INVALID_QID_OR_TAG);
                return ANS_FW_MMIO_REJECTED;
            }
            ans_fw_verdict_t v = ans_fw_shadow_submit(fw, qid, tag, ops, ops_ctx);
            if (last_verdict_out) {
                *last_verdict_out = v;
            }
            return (v.decision == ANS_FW_DECISION_BLOCK) ? ANS_FW_MMIO_REJECTED : ANS_FW_MMIO_HANDLED;
        }
        if (offset == ANS_FW_REG_LINEAR_SQ_CTRL) {
            if (is_write) {
                fw->linear_sq_ctrl = (uint32_t)(*val & 0xFFFFFFFFu);
                if (ops && ops->hw_mmio_write) {
                    ops->hw_mmio_write(ops_ctx, offset, 4u, fw->linear_sq_ctrl);
                }
                return ANS_FW_MMIO_PASSTHROUGH;
            }
            if (ops && ops->hw_mmio_read) {
                ops->hw_mmio_read(ops_ctx, offset, width, val);
                fw->linear_sq_ctrl = (uint32_t)(*val & 0xFFFFFFFFu);
                return ANS_FW_MMIO_PASSTHROUGH;
            }
            *val = fw->linear_sq_ctrl;
            return ANS_FW_MMIO_HANDLED;
        }
        if (offset == ANS_FW_REG_UNKNOWN_CTRL && is_write) {
            /* Keep PRP null check quirk bit cleared (required by Apple ANS2 hardware) */
            uint64_t safe_val = (*val) & ~(uint64_t)ANS_FW_REG_PRP_NULL_CHECK_BIT;
            if (ops && ops->hw_mmio_write) {
                ops->hw_mmio_write(ops_ctx, offset, width, safe_val);
            }
            return ANS_FW_MMIO_HANDLED;
        }
        if (is_write) {
            /* Block writes to unknown doorbell / undocumented Linear-SQ regs */
            return ANS_FW_MMIO_REJECTED;
        }
        if (ops && ops->hw_mmio_read) {
            ops->hw_mmio_read(ops_ctx, offset, width, val);
        } else {
            *val = 0ULL;
        }
        return ANS_FW_MMIO_PASSTHROUGH;
    }

    /* ---------------- Page 2: +0x28000 NVMMU ---------------- */
    if (offset >= ANS_FW_MMIO_PAGE_NVMMU &&
        offset < (ANS_FW_MMIO_PAGE_NVMMU + ANS_FW_MMIO_PAGE_SIZE)) {
        if (offset == ANS_FW_REG_NVMMU_ASQ_BASE || offset == (ANS_FW_REG_NVMMU_ASQ_BASE + 4u) ||
            offset == ANS_FW_REG_NVMMU_IOSQ_BASE || offset == (ANS_FW_REG_NVMMU_IOSQ_BASE + 4u)) {
            bool is_admin = (offset == ANS_FW_REG_NVMMU_ASQ_BASE ||
                             offset == (ANS_FW_REG_NVMMU_ASQ_BASE + 4u));
            uint32_t qid = is_admin ? ANS_FW_QID_ADMIN : ANS_FW_QID_IO;
            uint32_t base_off = is_admin ? ANS_FW_REG_NVMMU_ASQ_BASE : ANS_FW_REG_NVMMU_IOSQ_BASE;
            return fw_handle_64b_queue_reg(
                fw, base_off, offset, is_write, width, val,
                &fw->q[qid].guest_tcb_pa, &fw->q[qid].pending_tcb_lo,
                &fw->q[qid].has_pending_tcb_lo, fw->q[qid].shadow_tcb_pa,
                ANS_FW_QUEUE_DEPTH * sizeof(ans_fw_nvmmu_tcb_t), ops, ops_ctx);
        }
        if (offset == ANS_FW_REG_NVMMU_TCB_INVAL) {
            if (!is_write || width != 4u || *val >= ANS_FW_QUEUE_DEPTH) {
                return ANS_FW_MMIO_REJECTED;
            }
            if (ops && ops->hw_mmio_write) {
                ops->hw_mmio_write(ops_ctx, offset, 4u, *val);
            }
            return ANS_FW_MMIO_PASSTHROUGH;
        }
        if (offset == ANS_FW_REG_NVMMU_NUM || offset == ANS_FW_REG_NVMMU_TCB_STAT ||
            offset == ANS_FW_REG_NVMMU_TCB_STAT_ALT) {
            if (is_write && offset == ANS_FW_REG_NVMMU_NUM) {
                if (ops && ops->hw_mmio_write) {
                    ops->hw_mmio_write(ops_ctx, offset, width, *val);
                }
                return ANS_FW_MMIO_PASSTHROUGH;
            }
            if (!is_write) {
                if (ops && ops->hw_mmio_read) {
                    ops->hw_mmio_read(ops_ctx, offset, width, val);
                } else {
                    *val = 0ULL;
                }
                return ANS_FW_MMIO_PASSTHROUGH;
            }
            return ANS_FW_MMIO_REJECTED;
        }
        if (is_write) {
            return ANS_FW_MMIO_REJECTED;
        }
        if (ops && ops->hw_mmio_read) {
            ops->hw_mmio_read(ops_ctx, offset, width, val);
        } else {
            *val = 0ULL;
        }
        return ANS_FW_MMIO_PASSTHROUGH;
    }

    /* ---------------- Page 0: +0x00000 NVMe Controller Regs ---------------- */
    if (offset == ANS_FW_REG_ASQ || offset == (ANS_FW_REG_ASQ + 4u) ||
        offset == ANS_FW_REG_IOQ_CMDS || offset == (ANS_FW_REG_IOQ_CMDS + 4u)) {
        bool is_admin = (offset == ANS_FW_REG_ASQ || offset == (ANS_FW_REG_ASQ + 4u));
        uint32_t qid = is_admin ? ANS_FW_QID_ADMIN : ANS_FW_QID_IO;
        uint32_t base_off = is_admin ? ANS_FW_REG_ASQ : ANS_FW_REG_IOQ_CMDS;
        return fw_handle_64b_queue_reg(
            fw, base_off, offset, is_write, width, val,
            &fw->q[qid].guest_sq_pa, &fw->q[qid].pending_sq_lo,
            &fw->q[qid].has_pending_sq_lo, fw->q[qid].shadow_sq_pa,
            ANS_FW_QUEUE_DEPTH * sizeof(ans_fw_nvme_sqe_t), ops, ops_ctx);
    }

    if (offset == ANS_FW_REG_ACQ || offset == (ANS_FW_REG_ACQ + 4u) ||
        offset == ANS_FW_REG_IOQ_CQES || offset == (ANS_FW_REG_IOQ_CQES + 4u)) {
        bool is_admin = (offset == ANS_FW_REG_ACQ || offset == (ANS_FW_REG_ACQ + 4u));
        uint32_t qid = is_admin ? ANS_FW_QID_ADMIN : ANS_FW_QID_IO;
        uint32_t base_off = is_admin ? ANS_FW_REG_ACQ : ANS_FW_REG_IOQ_CQES;
        return fw_handle_64b_queue_reg(
            fw, base_off, offset, is_write, width, val,
            &fw->q[qid].guest_cq_pa, &fw->q[qid].pending_cq_lo,
            &fw->q[qid].has_pending_cq_lo, 0ULL,
            ANS_FW_QUEUE_DEPTH * sizeof(ans_fw_nvme_cqe_t), ops, ops_ctx);
    }

    if (offset == ANS_FW_REG_CC) {
        if (is_write) {
            fw->ctrl_cc = (uint32_t)*val;
            if ((fw->ctrl_cc & 1u) == 0u) {
                for (uint32_t qid = 0u; qid < ANS_FW_NUM_QUEUES; qid++) {
                    fw->q[qid].has_pending_sq_lo = false;
                    fw->q[qid].has_pending_cq_lo = false;
                    fw->q[qid].has_pending_tcb_lo = false;
                    fw->q[qid].cq_phase = 1u;
                }
            }
            if (ops && ops->hw_mmio_write) {
                ops->hw_mmio_write(ops_ctx, offset, width, *val);
            }
            return ANS_FW_MMIO_PASSTHROUGH;
        }
        if (ops && ops->hw_mmio_read) {
            ops->hw_mmio_read(ops_ctx, offset, width, val);
            fw->ctrl_cc = (uint32_t)*val;
            return ANS_FW_MMIO_PASSTHROUGH;
        }
        *val = fw->ctrl_cc;
        return ANS_FW_MMIO_HANDLED;
    }

    if (offset == ANS_FW_REG_AQA) {
        if (is_write) {
            fw->ctrl_aqa = (uint32_t)*val;
            if (ops && ops->hw_mmio_write) {
                ops->hw_mmio_write(ops_ctx, offset, width, *val);
            }
            return ANS_FW_MMIO_PASSTHROUGH;
        }
        if (ops && ops->hw_mmio_read) {
            ops->hw_mmio_read(ops_ctx, offset, width, val);
            fw->ctrl_aqa = (uint32_t)*val;
            return ANS_FW_MMIO_PASSTHROUGH;
        }
        *val = fw->ctrl_aqa;
        return ANS_FW_MMIO_HANDLED;
    }

    /* Safe pass-through registers in Page 0 */
    if (!is_write || offset == ANS_FW_REG_INTMS || offset == ANS_FW_REG_INTMC ||
        offset == ANS_FW_REG_DB_ACQ || offset == ANS_FW_REG_DB_IOCQ ||
        offset == ANS_FW_REG_MAX_PEND) {
        if (is_write) {
            if (ops && ops->hw_mmio_write) {
                ops->hw_mmio_write(ops_ctx, offset, width, *val);
            }
        } else {
            if (ops && ops->hw_mmio_read) {
                ops->hw_mmio_read(ops_ctx, offset, width, val);
            } else {
                *val = 0ULL;
            }
        }
        return ANS_FW_MMIO_PASSTHROUGH;
    }

    return ANS_FW_MMIO_REJECTED;
}
