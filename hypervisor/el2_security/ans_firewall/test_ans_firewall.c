/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * test_ans_firewall.c - Unit tests for hv_win_ans_firewall (Wave 12 Phase 1)
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hv_win_ans_firewall.h"

static int g_tests_run = 0;
static int g_tests_passed = 0;
static int g_assertions = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        g_assertions++;                                                                         \
        if (!(cond)) {                                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                     \
            exit(1);                                                                            \
        }                                                                                       \
    } while (0)

#define RUN_TEST(fn)                                                                            \
    do {                                                                                        \
        g_tests_run++;                                                                          \
        fn();                                                                                   \
        g_tests_passed++;                                                                       \
        printf("[PASS] %s\n", #fn);                                                             \
    } while (0)

/* ==========================================================================
 * Mock Disk GPT Builder & Mock Guest RAM / Hardware Capture
 * ========================================================================== */

#define TEST_PHYS_BASE     0x10000000000ULL
#define TEST_GUEST_BASE    0x10010000000ULL /* 256 MiB reserved for EL2 [0x10000000000..0x10010000000) */
#define TEST_GUEST_SIZE    (16ULL * 1024ULL * 1024ULL) /* 16 MiB mock guest RAM */
#define TEST_TOTAL_LBAS    (256ULL * 1024ULL) /* 1 GiB @ 4Kn */

/* Partition layout on 4Kn disk (262144 LBAs) */
#define PART_ISC_FIRST     100ULL
#define PART_ISC_LAST      2000ULL
#define PART_APFS_FIRST    2048ULL
#define PART_APFS_LAST     100000ULL
#define PART_RECOV_FIRST   100001ULL
#define PART_RECOV_LAST    110000ULL
#define PART_VAULT_FIRST   110001ULL
#define PART_VAULT_LAST    (110001ULL + 16384ULL - 1ULL) /* 64 MiB */
#define PART_WINESP_FIRST  130000ULL
#define PART_WINESP_LAST   139000ULL
#define PART_WIN11_FIRST   140000ULL
#define PART_WIN11_LAST    200000ULL
#define PART_GAMES_FIRST   200001ULL
#define PART_GAMES_LAST    250000ULL

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_le64(uint8_t *p, uint64_t v)
{
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void add_gpt_entry(uint8_t *entries, uint32_t slot,
                          const uint8_t type_guid[16], uint8_t unique_seed,
                          uint64_t first_lba, uint64_t last_lba, const char *name)
{
    uint8_t *e = entries + ((size_t)slot * ANS_FW_GPT_ENTRY_SIZE);
    memset(e, 0, ANS_FW_GPT_ENTRY_SIZE);
    memcpy(e, type_guid, 16u);
    for (uint32_t i = 0; i < 16u; i++) {
        e[16u + i] = (uint8_t)(unique_seed + i);
    }
    wr_le64(e + 32u, first_lba);
    wr_le64(e + 40u, last_lba);
    for (size_t i = 0; name[i] != '\0' && i < 36u; i++) {
        wr_le16(e + 56u + i * 2u, (uint16_t)(uint8_t)name[i]);
    }
}

static void build_test_gpt(uint8_t pmbr[4096], uint8_t hdr[4096],
                           uint8_t entries[128 * 128], uint64_t total_lbas)
{
    memset(pmbr, 0, 4096);
    pmbr[510] = 0x55u;
    pmbr[511] = 0xAAu;
    pmbr[446 + 4] = 0xEEu; /* GPT protective MBR */

    memset(entries, 0, 128 * 128);
    add_gpt_entry(entries, 0, ANS_FW_GUID_APPLE_APFS_ISC, 0x10u,
                  PART_ISC_FIRST, PART_ISC_LAST, "iSCPreboot");
    add_gpt_entry(entries, 1, ANS_FW_GUID_APPLE_APFS, 0x20u,
                  PART_APFS_FIRST, PART_APFS_LAST, "Macintosh HD");
    add_gpt_entry(entries, 2, ANS_FW_GUID_APPLE_APFS_RECOVERY, 0x30u,
                  PART_RECOV_FIRST, PART_RECOV_LAST, "RecoveryOS");
    add_gpt_entry(entries, 3, ANS_FW_GUID_ASIWIN_EL2_VAULT, 0x40u,
                  PART_VAULT_FIRST, PART_VAULT_LAST, "ASIWIN_EL2_VAULT");
    add_gpt_entry(entries, 4, ANS_FW_GUID_EFI_SYSTEM, 0x50u,
                  PART_WINESP_FIRST, PART_WINESP_LAST, "WINESP");
    add_gpt_entry(entries, 5, ANS_FW_GUID_MS_BASIC_DATA, 0x60u,
                  PART_WIN11_FIRST, PART_WIN11_LAST, "WIN11");
    add_gpt_entry(entries, 6, ANS_FW_GUID_MS_BASIC_DATA, 0x70u,
                  PART_GAMES_FIRST, PART_GAMES_LAST, "WIN_GAMES");

    memset(hdr, 0, 4096);
    wr_le64(hdr + 0u, ANS_FW_GPT_SIGNATURE);
    wr_le32(hdr + 8u, ANS_FW_GPT_REVISION_1_0);
    wr_le32(hdr + 12u, ANS_FW_GPT_HEADER_SIZE);
    wr_le64(hdr + 24u, 1ULL);
    wr_le64(hdr + 32u, total_lbas - 1ULL);
    wr_le64(hdr + 40u, 34ULL);
    wr_le64(hdr + 48u, total_lbas - 34ULL);
    wr_le64(hdr + 72u, 2ULL);
    wr_le32(hdr + 80u, 128u);
    wr_le32(hdr + 84u, 128u);
    uint32_t ecrc = ans_fw_crc32(entries, 128u * 128u);
    wr_le32(hdr + 88u, ecrc);
    wr_le32(hdr + 16u, 0u);
    uint32_t hcrc = ans_fw_crc32(hdr, ANS_FW_GPT_HEADER_SIZE);
    wr_le32(hdr + 16u, hcrc);
}

typedef struct mock_env {
    uint8_t            *guest_ram;
    uint64_t            guest_base;
    uint64_t            guest_size;

    /* Captured shadow HW submission */
    uint32_t            hw_submit_count;
    uint32_t            last_hw_qid;
    uint32_t            last_hw_tag;
    ans_fw_nvme_sqe_t   last_hw_sqe;
    ans_fw_nvmmu_tcb_t  last_hw_tcb;
    uint64_t            last_hw_dsm_pa;
    ans_fw_dsm_range_t  last_hw_dsm[ANS_FW_DSM_MAX_RANGES];
    uint32_t            last_hw_dsm_count;
    uint64_t            last_hw_prp_pa;
    uint64_t            last_hw_prp_list[ANS_FW_PRP_MAX_ENTRIES];
    uint32_t            last_hw_prp_entries;

    /* Captured synthesized CQE */
    uint32_t            synth_cqe_count;
    ans_fw_nvme_cqe_t   last_synth_cqe;

    /* Captured MMIO pass-through writes */
    uint32_t            mmio_write_count;
    uint32_t            last_mmio_off;
    uint64_t            last_mmio_val;

    /* TOCTOU race attack hook */
    bool                toctou_mutate_sqe;
    bool                toctou_mutate_dsm;
    bool                toctou_mutate_prp;
    uint64_t            toctou_sqe_gpa;
    uint64_t            toctou_dsm_gpa;
    uint64_t            toctou_prp_gpa;
} mock_env_t;

static uint8_t g_mock_guest_ram[TEST_GUEST_SIZE];

static bool mock_read_guest(void *ctx, uint64_t gpa, void *dst, size_t len)
{
    mock_env_t *e = (mock_env_t *)ctx;
    if (gpa < e->guest_base || (gpa - e->guest_base) + len > e->guest_size) {
        return false;
    }
    memcpy(dst, &e->guest_ram[gpa - e->guest_base], len);
    return true;
}

static bool mock_write_guest(void *ctx, uint64_t gpa, const void *src, size_t len)
{
    mock_env_t *e = (mock_env_t *)ctx;
    if (gpa < e->guest_base || (gpa - e->guest_base) + len > e->guest_size) {
        return false;
    }
    memcpy(&e->guest_ram[gpa - e->guest_base], src, len);
    return true;
}

static void mock_post_validate_toctou(void *ctx, uint32_t qid, uint32_t tag)
{
    (void)qid;
    (void)tag;
    mock_env_t *e = (mock_env_t *)ctx;
    if (e->toctou_mutate_sqe) {
        /* Hostile guest mutates SQE in guest RAM to target APFS & EL2 RAM AFTER validation! */
        ans_fw_nvme_sqe_t evil;
        memset(&evil, 0, sizeof(evil));
        evil.opcode = ANS_FW_IO_WRITE;
        evil.nsid = 1u;
        evil.prp1 = TEST_PHYS_BASE + 0x4000ULL; /* EL2 RAM! */
        evil.cdw10 = (uint32_t)PART_APFS_FIRST;
        evil.cdw12 = 0u;
        mock_write_guest(e, e->toctou_sqe_gpa, &evil, sizeof(evil));
    }
    if (e->toctou_mutate_dsm) {
        /* Hostile guest mutates DSM range buffer in guest RAM to TRIM macOS APFS! */
        ans_fw_dsm_range_t evil_dsm;
        evil_dsm.cattr = 0u;
        evil_dsm.nlb = 500u;
        evil_dsm.slba = PART_APFS_FIRST;
        mock_write_guest(e, e->toctou_dsm_gpa, &evil_dsm, sizeof(evil_dsm));
    }
    if (e->toctou_mutate_prp) {
        /* Hostile guest mutates PRP list in guest RAM to point at EL2 RAM! */
        uint64_t evil_pa = TEST_PHYS_BASE + 0x8000ULL;
        mock_write_guest(e, e->toctou_prp_gpa, &evil_pa, sizeof(evil_pa));
    }
}

static bool mock_hw_emit(void *ctx, uint32_t qid, uint32_t tag,
                         const ans_fw_nvme_sqe_t *shadow_sqe,
                         const ans_fw_nvmmu_tcb_t *shadow_tcb,
                         uint64_t shadow_dsm_pa,
                         const ans_fw_dsm_range_t *shadow_dsm,
                         uint32_t shadow_dsm_count,
                         uint64_t shadow_prp_list_pa,
                         const uint64_t *shadow_prp_list,
                         uint32_t shadow_prp_entries)
{
    mock_env_t *e = (mock_env_t *)ctx;
    e->hw_submit_count++;
    e->last_hw_qid = qid;
    e->last_hw_tag = tag;
    e->last_hw_sqe = *shadow_sqe;
    e->last_hw_tcb = *shadow_tcb;
    e->last_hw_dsm_pa = shadow_dsm_pa;
    e->last_hw_dsm_count = shadow_dsm_count;
    if (shadow_dsm && shadow_dsm_count > 0u) {
        memcpy(e->last_hw_dsm, shadow_dsm, shadow_dsm_count * sizeof(ans_fw_dsm_range_t));
    }
    e->last_hw_prp_pa = shadow_prp_list_pa;
    e->last_hw_prp_entries = shadow_prp_entries;
    if (shadow_prp_list && shadow_prp_entries > 0u) {
        memcpy(e->last_hw_prp_list, shadow_prp_list, shadow_prp_entries * sizeof(uint64_t));
    }
    return true;
}

static void mock_emit_cqe(void *ctx, uint32_t qid, const ans_fw_nvme_cqe_t *cqe)
{
    (void)qid;
    mock_env_t *e = (mock_env_t *)ctx;
    e->synth_cqe_count++;
    e->last_synth_cqe = *cqe;
}

static bool mock_mmio_write(void *ctx, uint32_t off, uint32_t width, uint64_t val)
{
    (void)width;
    mock_env_t *e = (mock_env_t *)ctx;
    e->mmio_write_count++;
    e->last_mmio_off = off;
    e->last_mmio_val = val;
    return true;
}

static bool mock_mmio_read(void *ctx, uint32_t off, uint32_t width, uint64_t *val)
{
    (void)ctx;
    (void)width;
    if (off == ANS_FW_REG_BOOT_STATUS) {
        *val = 0xDE71CE55u;
    } else {
        *val = 0x12345678u;
    }
    return true;
}

static const ans_fw_ops_t g_mock_ops = {
    .read_guest_mem = mock_read_guest,
    .write_guest_mem = mock_write_guest,
    .post_validate_hook = mock_post_validate_toctou,
    .hw_emit_shadow = mock_hw_emit,
    .emit_synth_cqe = mock_emit_cqe,
    .hw_mmio_read = mock_mmio_read,
    .hw_mmio_write = mock_mmio_write,
};

static void setup_firewall(ans_fw_state_t *fw, mock_env_t *env)
{
    uint8_t pmbr[4096];
    uint8_t hdr[4096];
    uint8_t entries[128 * 128];
    build_test_gpt(pmbr, hdr, entries, TEST_TOTAL_LBAS);

    ans_fw_gpt_allow_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.allow_winesp_by_name = true;
    cfg.allow_win11_by_name = true;
    cfg.extra_rule_count = 1u;
    cfg.extra_rules[0].match_by_name = true;
    memcpy(cfg.extra_rules[0].name_ascii, "WIN_GAMES", 10u);

    ans_fw_policy_t pol;
    CHECK(ans_fw_policy_init_from_gpt(&pol, pmbr, hdr, entries, sizeof(entries),
                                      ANS_FW_LBA_SIZE_4K, TEST_TOTAL_LBAS, &cfg));
    CHECK(pol.sealed);
    CHECK(pol.vault_found);
    CHECK(pol.vault_first_lba == PART_VAULT_FIRST);
    CHECK(pol.vault_last_lba == PART_VAULT_LAST);
    CHECK(pol.allowed_count == 3u); /* WINESP, WIN11, WIN_GAMES */
    CHECK(pol.protected_count == 4u); /* ISC, APFS, Recovery, VAULT */

    CHECK(ans_fw_state_init(fw, &pol, TEST_PHYS_BASE, TEST_GUEST_BASE, TEST_GUEST_SIZE));
    CHECK(ans_fw_configure_shadow_queue(fw, ANS_FW_QID_ADMIN,
                                        TEST_PHYS_BASE + 0x100000ULL,
                                        TEST_PHYS_BASE + 0x110000ULL,
                                        TEST_PHYS_BASE + 0x120000ULL,
                                        TEST_PHYS_BASE + 0x160000ULL));
    CHECK(ans_fw_configure_shadow_queue(fw, ANS_FW_QID_IO,
                                        TEST_PHYS_BASE + 0x200000ULL,
                                        TEST_PHYS_BASE + 0x210000ULL,
                                        TEST_PHYS_BASE + 0x220000ULL,
                                        TEST_PHYS_BASE + 0x260000ULL));

    memset(env, 0, sizeof(*env));
    memset(g_mock_guest_ram, 0, sizeof(g_mock_guest_ram));
    env->guest_ram = g_mock_guest_ram;
    env->guest_base = TEST_GUEST_BASE;
    env->guest_size = TEST_GUEST_SIZE;

    /* Program guest SQ & TCB bases via trapped MMIO */
    uint64_t val = TEST_GUEST_BASE + 0x10000ULL;
    CHECK(ans_fw_trap_mmio_page(fw, ANS_FW_REG_ASQ, true, 8u, &val, &g_mock_ops, env, NULL) ==
          ANS_FW_MMIO_HANDLED);
    val = TEST_GUEST_BASE + 0x20000ULL;
    CHECK(ans_fw_trap_mmio_page(fw, ANS_FW_REG_IOQ_CMDS, true, 8u, &val, &g_mock_ops, env, NULL) ==
          ANS_FW_MMIO_HANDLED);
    val = TEST_GUEST_BASE + 0x30000ULL;
    CHECK(ans_fw_trap_mmio_page(fw, ANS_FW_REG_NVMMU_ASQ_BASE, true, 8u, &val, &g_mock_ops, env, NULL) ==
          ANS_FW_MMIO_HANDLED);
    val = TEST_GUEST_BASE + 0x40000ULL;
    CHECK(ans_fw_trap_mmio_page(fw, ANS_FW_REG_NVMMU_IOSQ_BASE, true, 8u, &val, &g_mock_ops, env, NULL) ==
          ANS_FW_MMIO_HANDLED);
}

static void write_guest_sqe_and_tcb(mock_env_t *env, ans_fw_state_t *fw,
                                    uint32_t qid, uint32_t tag,
                                    const ans_fw_nvme_sqe_t *sqe)
{
    uint64_t sqe_pa = fw->q[qid].guest_sq_pa + (uint64_t)tag * sizeof(ans_fw_nvme_sqe_t);
    uint64_t tcb_pa = fw->q[qid].guest_tcb_pa + (uint64_t)tag * sizeof(ans_fw_nvmmu_tcb_t);
    ans_fw_nvmmu_tcb_t tcb;
    memset(&tcb, 0, sizeof(tcb));
    tcb.opcode = sqe->opcode;
    tcb.slot_id = (uint8_t)tag;
    tcb.prp1 = sqe->prp1;
    tcb.prp2 = sqe->prp2;
    CHECK(mock_write_guest(env, sqe_pa, sqe, sizeof(*sqe)));
    CHECK(mock_write_guest(env, tcb_pa, &tcb, sizeof(tcb)));
}

/* ==========================================================================
 * Tests
 * ========================================================================== */

static void test_crc32_and_guids(void)
{
    /* Standard IEEE CRC-32 test vector */
    CHECK(ans_fw_crc32("123456789", 9u) == 0xCBF43926u);

    /* Canonical ASIWIN_EL2_VAULT raw GUID bytes */
    const uint8_t expected_vault[16] = {
        0x00, 0x12, 0x1E, 0xA5, 0x07, 0xBA, 0x7D, 0x4F,
        0x8C, 0x2A, 0xE1, 0x27, 0xA0, 0x17, 0x00, 0x01
    };
    CHECK(memcmp(ANS_FW_GUID_ASIWIN_EL2_VAULT, expected_vault, 16u) == 0);

    CHECK(ans_fw_guid_is_protected(ANS_FW_GUID_APPLE_APFS));
    CHECK(ans_fw_guid_is_protected(ANS_FW_GUID_APPLE_APFS_ISC));
    CHECK(ans_fw_guid_is_protected(ANS_FW_GUID_APPLE_APFS_RECOVERY));
    CHECK(ans_fw_guid_is_protected(ANS_FW_GUID_APPLE_BOOT));
    CHECK(ans_fw_guid_is_protected(ANS_FW_GUID_APPLE_HFS));
    CHECK(ans_fw_guid_is_protected(ANS_FW_GUID_ASIWIN_EL2_VAULT));
    CHECK(!ans_fw_guid_is_protected(ANS_FW_GUID_EFI_SYSTEM));
    CHECK(!ans_fw_guid_is_protected(ANS_FW_GUID_MS_BASIC_DATA));
}

static void test_gpt_parsing_and_virtual_view(void)
{
    ans_fw_state_t fw;
    mock_env_t env;
    setup_firewall(&fw, &env);

    /* Verify virtualized Primary GPT Header CRC & zeroed protected entries */
    uint8_t lba1[4096], lba2[4096], bak_hdr[4096], bak_ent[4096];
    CHECK(ans_fw_read_virtual_gpt_lba(&fw.policy, 1ULL, lba1, sizeof(lba1)));
    CHECK(ans_fw_read_virtual_gpt_lba(&fw.policy, 2ULL, lba2, sizeof(lba2)));
    CHECK(ans_fw_read_virtual_gpt_lba(&fw.policy, TEST_TOTAL_LBAS - 1ULL, bak_hdr, sizeof(bak_hdr)));
    CHECK(ans_fw_read_virtual_gpt_lba(&fw.policy, fw.policy.backup_entries_lba, bak_ent, sizeof(bak_ent)));

    /* Allowed Windows partitions (WINESP, WIN11, WIN_GAMES) MUST be compacted contiguously
     * into virtual slots 0..2 so EDK2 PartitionDxe & Windows partmgr assign identical numbers,
     * and all trailing slots 3..7 (plus every protected Apple/VAULT entry) MUST be all-zero! */
    CHECK(memcmp(&lba2[0u * 128u], ANS_FW_GUID_EFI_SYSTEM, 16u) == 0);
    CHECK(memcmp(&lba2[1u * 128u], ANS_FW_GUID_MS_BASIC_DATA, 16u) == 0);
    CHECK(memcmp(&lba2[2u * 128u], ANS_FW_GUID_MS_BASIC_DATA, 16u) == 0);
    CHECK(memcmp(&bak_ent[0u * 128u], ANS_FW_GUID_EFI_SYSTEM, 16u) == 0);
    CHECK(memcmp(&bak_ent[1u * 128u], ANS_FW_GUID_MS_BASIC_DATA, 16u) == 0);
    CHECK(memcmp(&bak_ent[2u * 128u], ANS_FW_GUID_MS_BASIC_DATA, 16u) == 0);
    for (uint32_t s = 3u; s < 8u; s++) {
        for (uint32_t b = 0; b < 128u; b++) {
            CHECK(lba2[s * 128u + b] == 0u);
            CHECK(bak_ent[s * 128u + b] == 0u);
        }
    }

    /* Validate recalculated header CRC on Primary & Backup virtual GPT headers */
    uint32_t pri_stored = rd_le32(lba1 + 16u);
    uint8_t tmp[4096];
    memcpy(tmp, lba1, 4096u);
    wr_le32(tmp + 16u, 0u);
    CHECK(ans_fw_crc32(tmp, ANS_FW_GPT_HEADER_SIZE) == pri_stored);

    uint32_t bak_stored = rd_le32(bak_hdr + 16u);
    memcpy(tmp, bak_hdr, 4096u);
    wr_le32(tmp + 16u, 0u);
    CHECK(ans_fw_crc32(tmp, ANS_FW_GPT_HEADER_SIZE) == bak_stored);

    /* Corrupted GPT header CRC must fail parsing */
    uint8_t pmbr[4096], hdr[4096], entries[128 * 128];
    build_test_gpt(pmbr, hdr, entries, TEST_TOTAL_LBAS);
    hdr[20] ^= 0x01u;
    ans_fw_policy_t bad_pol;
    CHECK(!ans_fw_policy_init_from_gpt(&bad_pol, pmbr, hdr, entries, sizeof(entries),
                                       ANS_FW_LBA_SIZE_4K, TEST_TOTAL_LBAS, NULL));

    /* Forged overlapping WIN11 entry overlapping APFS must be rejected */
    build_test_gpt(pmbr, hdr, entries, TEST_TOTAL_LBAS);
    add_gpt_entry(entries, 5, ANS_FW_GUID_MS_BASIC_DATA, 0x60u,
                  PART_APFS_LAST - 10ULL, PART_WIN11_LAST, "WIN11");
    wr_le32(hdr + 88u, ans_fw_crc32(entries, sizeof(entries)));
    wr_le32(hdr + 16u, 0u);
    wr_le32(hdr + 16u, ans_fw_crc32(hdr, ANS_FW_GPT_HEADER_SIZE));
    ans_fw_gpt_allow_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.allow_win11_by_name = true;
    CHECK(!ans_fw_policy_init_from_gpt(&bad_pol, pmbr, hdr, entries, sizeof(entries),
                                       ANS_FW_LBA_SIZE_4K, TEST_TOTAL_LBAS, &cfg));
}

static void test_admin_opcode_firewall(void)
{
    ans_fw_state_t fw;
    mock_env_t env;
    setup_firewall(&fw, &env);

    const uint8_t blocked_ops[] = {
        0x0Du, 0x10u, 0x11u, 0x14u, 0x15u, 0x80u, 0x81u, 0x82u, 0x84u, 0xC0u, 0xFEu, 0xFFu
    };
    for (size_t i = 0; i < sizeof(blocked_ops); i++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = blocked_ops[i];
        sqe.nsid = 1u;
        sqe.prp1 = TEST_GUEST_BASE + 0x100000ULL;
        write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_ADMIN, (uint32_t)i, &sqe);

        ans_fw_verdict_t v = ans_fw_shadow_submit(&fw, ANS_FW_QID_ADMIN, (uint32_t)i,
                                                  &g_mock_ops, &env);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        CHECK(v.nvme_sc == ANS_FW_NVME_SC_ACCESS_DENIED || v.nvme_sc == ANS_FW_NVME_SC_INVALID_FIELD);
        CHECK(env.hw_submit_count == 0u);
    }

    /* Safe Identify Controller must succeed */
    ans_fw_nvme_sqe_t id_sqe;
    memset(&id_sqe, 0, sizeof(id_sqe));
    id_sqe.opcode = ANS_FW_ADMIN_IDENTIFY;
    id_sqe.cdw10 = 0x01u; /* CNS = Controller */
    id_sqe.prp1 = TEST_GUEST_BASE + 0x100000ULL;
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_ADMIN, 20u, &id_sqe);
    ans_fw_verdict_t v = ans_fw_shadow_submit(&fw, ANS_FW_QID_ADMIN, 20u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_ALLOW);
    CHECK(env.hw_submit_count == 1u);

    /* Identify targeting EL2 RAM must be blocked */
    id_sqe.prp1 = TEST_PHYS_BASE + 0x1000ULL;
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_ADMIN, 21u, &id_sqe);
    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_ADMIN, 21u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_BLOCK);
    CHECK(v.reason == ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM);
}

static void test_io_lba_bounds_and_virtual_gpt_read(void)
{
    ans_fw_state_t fw;
    mock_env_t env;
    setup_firewall(&fw, &env);

    /* Allowed read/write inside WIN11 */
    ans_fw_nvme_sqe_t sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_WRITE;
    sqe.nsid = 1u;
    sqe.prp1 = TEST_GUEST_BASE + 0x200000ULL;
    sqe.cdw10 = (uint32_t)PART_WIN11_FIRST;
    sqe.cdw12 = 0u; /* 1 block */
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 1u, &sqe);
    ans_fw_verdict_t v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 1u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_ALLOW);
    CHECK(env.hw_submit_count == 1u);

    /* Off-by-one before WIN11 start & past WIN11 end */
    sqe.cdw10 = (uint32_t)(PART_WIN11_FIRST - 1ULL);
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 2u, &sqe);
    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 2u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_BLOCK);

    sqe.cdw10 = (uint32_t)PART_WIN11_LAST;
    sqe.cdw12 = 1u; /* 2 blocks -> crosses into WIN_GAMES */
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 3u, &sqe);
    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 3u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_BLOCK);

    /* Integer overflow LBA attack */
    sqe.cdw10 = 0xFFFFFFFEu;
    sqe.cdw11 = 0xFFFFFFFFu;
    sqe.cdw12 = 9u; /* 10 blocks -> wraps uint64 */
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 4u, &sqe);
    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 4u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_BLOCK);
    CHECK(v.reason == ANS_FW_REASON_LBA_OVERFLOW);

    /* Virtualized Primary GPT read (LBA 1..2 -> 2 blocks) fills sanitized guest RAM */
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_READ;
    sqe.nsid = 1u;
    sqe.prp1 = TEST_GUEST_BASE + 0x300000ULL;
    sqe.prp2 = TEST_GUEST_BASE + 0x301000ULL;
    sqe.cdw10 = 1u;
    sqe.cdw12 = 1u; /* 2 blocks */
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 5u, &sqe);
    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 5u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_VIRTUAL_GPT_READ);
    CHECK(env.hw_submit_count == 1u); /* Did NOT ring HW doorbell! */
    /* Verify guest received compacted virtualized GPT header & zeroed Apple/VAULT entries */
    uint8_t got_hdr[4096], got_ent[4096];
    CHECK(mock_read_guest(&env, TEST_GUEST_BASE + 0x300000ULL, got_hdr, 4096u));
    CHECK(mock_read_guest(&env, TEST_GUEST_BASE + 0x301000ULL, got_ent, 4096u));
    CHECK(memcmp(got_hdr, "EFI PART", 8u) == 0);
    CHECK(memcmp(&got_ent[0u * 128u], ANS_FW_GUID_EFI_SYSTEM, 16u) == 0);
    CHECK(memcmp(&got_ent[1u * 128u], ANS_FW_GUID_MS_BASIC_DATA, 16u) == 0);
    CHECK(memcmp(&got_ent[2u * 128u], ANS_FW_GUID_MS_BASIC_DATA, 16u) == 0);
    for (uint32_t b = 3u * 128u; b < 8u * 128u; b++) {
        CHECK(got_ent[b] == 0u);
    }

    /* Write to Primary GPT & Backup GPT must be blocked */
    sqe.opcode = ANS_FW_IO_WRITE;
    sqe.cdw10 = 1u;
    sqe.cdw12 = 0u;
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 6u, &sqe);
    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 6u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_BLOCK);
    CHECK(v.reason == ANS_FW_REASON_GPT_WRITE_DENIED);

    sqe.cdw10 = (uint32_t)(TEST_TOTAL_LBAS - 1ULL);
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 7u, &sqe);
    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 7u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_BLOCK);
    CHECK(v.reason == ANS_FW_REASON_GPT_WRITE_DENIED);
}

static void test_toctou_sqe_dsm_prp_isolation(void)
{
    ans_fw_state_t fw;
    mock_env_t env;
    setup_firewall(&fw, &env);

    /* 1. TOCTOU on SQE: valid WIN11 read, guest mutates SQE to APFS write post-validation */
    ans_fw_nvme_sqe_t sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_READ;
    sqe.nsid = 1u;
    sqe.prp1 = TEST_GUEST_BASE + 0x400000ULL;
    sqe.cdw10 = (uint32_t)PART_WIN11_FIRST;
    sqe.cdw12 = 0u;
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 10u, &sqe);

    env.toctou_mutate_sqe = true;
    env.toctou_sqe_gpa = fw.q[ANS_FW_QID_IO].guest_sq_pa + 10ULL * sizeof(ans_fw_nvme_sqe_t);

    ans_fw_verdict_t v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 10u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_ALLOW);
    CHECK(env.last_hw_sqe.opcode == ANS_FW_IO_READ);
    CHECK(env.last_hw_sqe.cdw10 == (uint32_t)PART_WIN11_FIRST);
    CHECK(env.last_hw_sqe.prp1 == TEST_GUEST_BASE + 0x400000ULL);
    CHECK(env.last_hw_tcb.prp1 == TEST_GUEST_BASE + 0x400000ULL);
    env.toctou_mutate_sqe = false;

    /* 2. TOCTOU on DSM/TRIM bounce buffer */
    uint64_t dsm_gpa = TEST_GUEST_BASE + 0x410000ULL;
    ans_fw_dsm_range_t ranges[2];
    ranges[0].cattr = 0u;
    ranges[0].slba = PART_WIN11_FIRST + 10ULL;
    ranges[0].nlb = 8u;
    ranges[1].cattr = 0u;
    ranges[1].slba = PART_GAMES_FIRST + 20ULL;
    ranges[1].nlb = 16u;
    CHECK(mock_write_guest(&env, dsm_gpa, ranges, sizeof(ranges)));

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_DSM;
    sqe.nsid = 1u;
    sqe.prp1 = dsm_gpa;
    sqe.cdw10 = 1u; /* 2 ranges (0-based) */
    sqe.cdw11 = (1u << 2); /* Deallocate */
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 11u, &sqe);

    env.toctou_mutate_dsm = true;
    env.toctou_dsm_gpa = dsm_gpa;

    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 11u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_ALLOW);
    /* Hardware MUST receive EL2 shadow DSM PA & validated ranges, NOT mutated APFS range! */
    CHECK(env.last_hw_sqe.prp1 == fw.q[ANS_FW_QID_IO].shadow_dsm_base_pa + 11ULL * 4096ULL);
    CHECK(env.last_hw_tcb.prp1 == env.last_hw_sqe.prp1);
    CHECK(env.last_hw_dsm_count == 2u);
    CHECK(env.last_hw_dsm[0].slba == PART_WIN11_FIRST + 10ULL);
    CHECK(env.last_hw_dsm[1].slba == PART_GAMES_FIRST + 20ULL);
    env.toctou_mutate_dsm = false;

    /* 3. TOCTOU on PRP List page (4-block = 16 KiB transfer) */
    uint64_t prp_list_gpa = TEST_GUEST_BASE + 0x420000ULL;
    uint64_t prp_pages[3] = {
        TEST_GUEST_BASE + 0x501000ULL,
        TEST_GUEST_BASE + 0x502000ULL,
        TEST_GUEST_BASE + 0x503000ULL
    };
    CHECK(mock_write_guest(&env, prp_list_gpa, prp_pages, sizeof(prp_pages)));

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_READ;
    sqe.nsid = 1u;
    sqe.prp1 = TEST_GUEST_BASE + 0x500000ULL;
    sqe.prp2 = prp_list_gpa;
    sqe.cdw10 = (uint32_t)PART_WIN11_FIRST;
    sqe.cdw12 = 3u; /* 4 blocks = 16 KiB */
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 12u, &sqe);

    env.toctou_mutate_prp = true;
    env.toctou_prp_gpa = prp_list_gpa;

    v = ans_fw_shadow_submit(&fw, ANS_FW_QID_IO, 12u, &g_mock_ops, &env);
    CHECK(v.decision == ANS_FW_DECISION_ALLOW);
    CHECK(env.last_hw_sqe.prp2 == fw.q[ANS_FW_QID_IO].shadow_prp_base_pa + 12ULL * 4096ULL);
    CHECK(env.last_hw_prp_entries == 3u);
    CHECK(env.last_hw_prp_list[0] == TEST_GUEST_BASE + 0x501000ULL);
    env.toctou_mutate_prp = false;
}

static void test_sart_clamp_plan_and_mmio_trap(void)
{
    ans_fw_sart_clamp_plan_t plan;
    uint64_t sart_mmio = 0x4C5BC0000ULL;
    uint64_t asc_mmio = 0x4C5C00000ULL;

    CHECK(ans_fw_sart_clamp_plan(&plan, 3u,
                                 TEST_PHYS_BASE,
                                 TEST_GUEST_BASE, 16ULL * 1024ULL * 1024ULL * 1024ULL,
                                 sart_mmio, 0x4000ULL,
                                 asc_mmio, 0x10000ULL));
    CHECK(plan.valid);
    CHECK(plan.entry_count >= 1u);
    CHECK(plan.el2_ram_excluded.base == TEST_PHYS_BASE);
    CHECK(plan.el2_ram_excluded.size == (TEST_GUEST_BASE - TEST_PHYS_BASE));
    CHECK(plan.sart_mmio_unmap.base == sart_mmio);
    CHECK(plan.asc_mmio_unmap.base == asc_mmio);

    /* EL2 RAM, SART MMIO, ASC MMIO must be denied; Guest RAM allowed */
    CHECK(!ans_fw_sart_plan_allows_pa(&plan, TEST_PHYS_BASE, 4096ULL));
    CHECK(!ans_fw_sart_plan_allows_pa(&plan, TEST_GUEST_BASE - 4096ULL, 8192ULL));
    CHECK(!ans_fw_sart_plan_allows_pa(&plan, sart_mmio, 4096ULL));
    CHECK(!ans_fw_sart_plan_allows_pa(&plan, asc_mmio, 4096ULL));
    CHECK(ans_fw_sart_plan_allows_pa(&plan, TEST_GUEST_BASE, 16384ULL));
    CHECK(ans_fw_sart_plan_allows_pa(&plan, TEST_GUEST_BASE + 0x10000000ULL, 1048576ULL));

    /* MMIO 3-page trap checks */
    ans_fw_state_t fw;
    mock_env_t env;
    setup_firewall(&fw, &env);

    /* Writing EL2 PA to ASQ or NVMMU_IOSQ_BASE must be rejected */
    uint64_t evil_pa = TEST_PHYS_BASE + 0x10000ULL;
    CHECK(ans_fw_trap_mmio_page(&fw, ANS_FW_REG_ASQ, true, 8u, &evil_pa, &g_mock_ops, &env, NULL) ==
          ANS_FW_MMIO_REJECTED);
    CHECK(ans_fw_trap_mmio_page(&fw, ANS_FW_REG_NVMMU_IOSQ_BASE, true, 8u, &evil_pa,
                                &g_mock_ops, &env, NULL) == ANS_FW_MMIO_REJECTED);

    /* Untrapped page offset returns ANS_FW_MMIO_UNTRAPPED */
    uint64_t dummy = 0ULL;
    CHECK(ans_fw_trap_mmio_page(&fw, 0x10000u, false, 4u, &dummy, &g_mock_ops, &env, NULL) ==
          ANS_FW_MMIO_UNTRAPPED);

    /* Doorbell write triggers shadow submit */
    ans_fw_nvme_sqe_t sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_WRITE;
    sqe.nsid = 1u;
    sqe.prp1 = TEST_GUEST_BASE + 0x200000ULL;
    sqe.cdw10 = (uint32_t)PART_VAULT_FIRST;
    sqe.cdw12 = 0u;
    write_guest_sqe_and_tcb(&env, &fw, ANS_FW_QID_IO, 7u, &sqe);

    uint64_t db_tag = 7u;
    ans_fw_verdict_t v;
    CHECK(ans_fw_trap_mmio_page(&fw, ANS_FW_REG_DB_LINEAR_IOSQ, true, 4u, &db_tag,
                                &g_mock_ops, &env, &v) == ANS_FW_MMIO_REJECTED);
    CHECK(v.decision == ANS_FW_DECISION_BLOCK);
    CHECK(v.nvme_sc == ANS_FW_NVME_SC_ACCESS_DENIED);
}

int main(void)
{
    RUN_TEST(test_crc32_and_guids);
    RUN_TEST(test_gpt_parsing_and_virtual_view);
    RUN_TEST(test_admin_opcode_firewall);
    RUN_TEST(test_io_lba_bounds_and_virtual_gpt_read);
    RUN_TEST(test_toctou_sqe_dsm_prp_isolation);
    RUN_TEST(test_sart_clamp_plan_and_mmio_trap);

    printf("ALL ANS2 FIREWALL TESTS PASSED: %d/%d tests (%d assertions)\n",
           g_tests_passed, g_tests_run, g_assertions);
    return 0;
}
