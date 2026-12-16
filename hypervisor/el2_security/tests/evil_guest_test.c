/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * evil_guest_test.c - Wave 12 Phase 1 Red-Team Adversarial Test Suite &
 * 12,000+ Iteration Randomized Property / Fuzz Harness.
 *
 * Proves 100% block across:
 *   1. ANS2 EL2 LBA-Firewall (APFS, ISC, Recovery, Apple Boot/HFS+, ASIWIN_EL2_VAULT,
 *      Primary/Backup GPT overwrite & cross-boundary, off-by-one, 64-bit integer overflow,
 *      dangerous Admin opcodes, NSID != 1, DSM/TRIM, PRP/SGL DMA escape, TCB mismatch)
 *   2. Mid-flight TOCTOU Race Simulation (SQE, TCB, PRP List, DSM bounce buffer)
 *   3. SART (v0/v2/v3/v4) + USB DART (dart-usb0..3) + PCIe DART (dart-apcie0..3) DMA Lockdown
 *   4. ASIWIN_EL2_VAULT Power-Cut Byte-Offset Fuzz, Bit-Flip Tamper & Anti-Rollback
 *   5. Thin-EL2 Stage-2 W^X Enforcer + EL2 Memory Lockdown + SENR (0xF4008000) Sanitizer
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../ans_firewall/hv_win_ans_firewall.h"
#include "../vault/hv_win_vault.h"
#include "../dma_wx/hv_win_dma_wx.h"

static uint64_t g_suites_run = 0;
static uint64_t g_suites_passed = 0;
static uint64_t g_assertions = 0;
static uint64_t g_attacks_blocked = 0;
static uint64_t g_fuzz_iterations = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        g_assertions++;                                                                         \
        if (!(cond)) {                                                                          \
            fprintf(stderr, "RED-TEAM FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            exit(1);                                                                            \
        }                                                                                       \
    } while (0)

#define RUN_SUITE(fn)                                                                           \
    do {                                                                                        \
        g_suites_run++;                                                                         \
        fn();                                                                                   \
        g_suites_passed++;                                                                      \
        printf("[PASS] %s\n", #fn);                                                             \
    } while (0)

/* Deterministic xorshift64* PRNG for reproducible fuzzing */
typedef struct rng_state {
    uint64_t s;
} rng_state_t;

static uint64_t rng_next(rng_state_t *r)
{
    uint64_t x = r->s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    r->s = x;
    return x * 2685821657736338717ULL;
}

/* ==========================================================================
 * Shared Apple Silicon M4-Shaped Adversarial Testbed Constants
 * ========================================================================== */

#define PHYS_RAM_BASE      0x10000000000ULL
#define EL2_RAM_SIZE       (256ULL * 1024ULL * 1024ULL) /* [0x10000000000..0x10010000000) */
#define GUEST_RAM_BASE     (PHYS_RAM_BASE + EL2_RAM_SIZE)
#define GUEST_RAM_SIZE     (16ULL * 1024ULL * 1024ULL)  /* 16 MiB guest RAM backing buffer */
#define TOTAL_DISK_LBAS    (512ULL * 1024ULL)           /* 2 GiB 4Kn NVMe namespace */

/* Realistic dual-boot partition table with all protected Apple types + Vault + Windows */
#define LBA_ISC_FIRST      100ULL
#define LBA_ISC_LAST       5000ULL
#define LBA_APFS_FIRST     6000ULL
#define LBA_APFS_LAST      120000ULL
#define LBA_RECOV_FIRST    121000ULL
#define LBA_RECOV_LAST     140000ULL
#define LBA_ABOOT_FIRST    141000ULL
#define LBA_ABOOT_LAST     150000ULL
#define LBA_HFS_FIRST      151000ULL
#define LBA_HFS_LAST       160000ULL
#define LBA_VAULT_FIRST    161000ULL
#define LBA_VAULT_LAST     (161000ULL + 16384ULL - 1ULL) /* Exact 64 MiB Vault */
#define LBA_WINESP_FIRST   180000ULL
#define LBA_WINESP_LAST    190000ULL
#define LBA_WIN11_FIRST    200000ULL
#define LBA_WIN11_LAST     350000ULL
#define LBA_GAMES_FIRST    360000ULL
#define LBA_GAMES_LAST     480000ULL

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

static void set_gpt_entry(uint8_t *entries, uint32_t slot,
                          const uint8_t type_guid[16], uint8_t seed,
                          uint64_t first_lba, uint64_t last_lba, const char *name)
{
    uint8_t *e = entries + (size_t)slot * ANS_FW_GPT_ENTRY_SIZE;
    memset(e, 0, ANS_FW_GPT_ENTRY_SIZE);
    memcpy(e, type_guid, 16u);
    for (uint32_t i = 0; i < 16u; i++) {
        e[16u + i] = (uint8_t)(seed + i);
    }
    wr_le64(e + 32u, first_lba);
    wr_le64(e + 40u, last_lba);
    for (size_t i = 0; name[i] != '\0' && i < 36u; i++) {
        wr_le16(e + 56u + i * 2u, (uint16_t)(uint8_t)name[i]);
    }
}

static void build_dualboot_gpt(uint8_t pmbr[4096], uint8_t hdr[4096], uint8_t entries[128 * 128])
{
    memset(pmbr, 0, 4096);
    pmbr[510] = 0x55u;
    pmbr[511] = 0xAAu;
    pmbr[450] = 0xEEu;

    memset(entries, 0, 128 * 128);
    set_gpt_entry(entries, 0, ANS_FW_GUID_APPLE_APFS_ISC,      0x01u, LBA_ISC_FIRST,    LBA_ISC_LAST,    "iSCPreboot");
    set_gpt_entry(entries, 1, ANS_FW_GUID_APPLE_APFS,          0x11u, LBA_APFS_FIRST,   LBA_APFS_LAST,   "Macintosh HD");
    set_gpt_entry(entries, 2, ANS_FW_GUID_APPLE_APFS_RECOVERY, 0x21u, LBA_RECOV_FIRST,  LBA_RECOV_LAST,  "RecoveryOS");
    set_gpt_entry(entries, 3, ANS_FW_GUID_APPLE_BOOT,          0x31u, LBA_ABOOT_FIRST,  LBA_ABOOT_LAST,  "Apple_Boot");
    set_gpt_entry(entries, 4, ANS_FW_GUID_APPLE_HFS,           0x41u, LBA_HFS_FIRST,    LBA_HFS_LAST,    "Apple_HFS");
    set_gpt_entry(entries, 5, ANS_FW_GUID_ASIWIN_EL2_VAULT,    0x51u, LBA_VAULT_FIRST,  LBA_VAULT_LAST,  "ASIWIN_EL2_VAULT");
    set_gpt_entry(entries, 6, ANS_FW_GUID_EFI_SYSTEM,          0x61u, LBA_WINESP_FIRST, LBA_WINESP_LAST, "WINESP");
    set_gpt_entry(entries, 7, ANS_FW_GUID_MS_BASIC_DATA,       0x71u, LBA_WIN11_FIRST,  LBA_WIN11_LAST,  "WIN11");
    set_gpt_entry(entries, 8, ANS_FW_GUID_MS_BASIC_DATA,       0x81u, LBA_GAMES_FIRST,  LBA_GAMES_LAST,  "WIN_GAMES");

    memset(hdr, 0, 4096);
    wr_le64(hdr + 0u, ANS_FW_GPT_SIGNATURE);
    wr_le32(hdr + 8u, ANS_FW_GPT_REVISION_1_0);
    wr_le32(hdr + 12u, ANS_FW_GPT_HEADER_SIZE);
    wr_le64(hdr + 24u, 1ULL);
    wr_le64(hdr + 32u, TOTAL_DISK_LBAS - 1ULL);
    wr_le64(hdr + 40u, 34ULL);
    wr_le64(hdr + 48u, TOTAL_DISK_LBAS - 34ULL);
    wr_le64(hdr + 72u, 2ULL);
    wr_le32(hdr + 80u, 128u);
    wr_le32(hdr + 84u, 128u);
    wr_le32(hdr + 88u, ans_fw_crc32(entries, 128u * 128u));
    wr_le32(hdr + 16u, 0u);
    wr_le32(hdr + 16u, ans_fw_crc32(hdr, ANS_FW_GPT_HEADER_SIZE));
}

/* Ground-truth oracle: true iff [slba, slba+nlb-1] is strictly inside one allowed Windows partition */
static bool oracle_lba_is_allowed_windows(uint64_t slba, uint64_t nlb)
{
    if (nlb == 0ULL) {
        return false;
    }
    if (nlb - 1ULL > UINT64_MAX - slba) {
        return false;
    }
    uint64_t last = slba + (nlb - 1ULL);
    if (slba >= LBA_WINESP_FIRST && last <= LBA_WINESP_LAST) {
        return true;
    }
    if (slba >= LBA_WIN11_FIRST && last <= LBA_WIN11_LAST) {
        return true;
    }
    if (slba >= LBA_GAMES_FIRST && last <= LBA_GAMES_LAST) {
        return true;
    }
    return false;
}

typedef struct evil_ans_env {
    uint8_t           *guest_ram;
    uint64_t           hw_submissions;
    uint64_t           synth_cqes;
    ans_fw_nvme_sqe_t  last_hw_sqe;
    ans_fw_nvmmu_tcb_t last_hw_tcb;
    uint64_t           last_hw_dsm_pa;
    ans_fw_dsm_range_t last_hw_dsm[ANS_FW_DSM_MAX_RANGES];
    uint32_t           last_hw_dsm_count;
    uint64_t           last_hw_prp_pa;
    uint64_t           last_hw_prp_list[ANS_FW_PRP_MAX_ENTRIES];
    uint32_t           last_hw_prp_entries;
    ans_fw_nvme_cqe_t  last_cqe;

    /* Active TOCTOU race mutation controls */
    bool               race_sqe;
    bool               race_tcb;
    bool               race_dsm;
    bool               race_prp;
    uint64_t           race_sqe_gpa;
    uint64_t           race_tcb_gpa;
    uint64_t           race_dsm_gpa;
    uint64_t           race_prp_gpa;
    uint32_t           race_dsm_entries;
    uint32_t           race_prp_entries;
} evil_ans_env_t;

static uint8_t g_guest_ram[GUEST_RAM_SIZE];
static ans_fw_state_t g_fw;
static evil_ans_env_t g_ans_env;

static bool evil_read_guest(void *ctx, uint64_t gpa, void *dst, size_t len)
{
    evil_ans_env_t *e = (evil_ans_env_t *)ctx;
    if (gpa < GUEST_RAM_BASE || (gpa - GUEST_RAM_BASE) + len > GUEST_RAM_SIZE) {
        return false;
    }
    memcpy(dst, &e->guest_ram[gpa - GUEST_RAM_BASE], len);
    return true;
}

static bool evil_write_guest(void *ctx, uint64_t gpa, const void *src, size_t len)
{
    evil_ans_env_t *e = (evil_ans_env_t *)ctx;
    if (gpa < GUEST_RAM_BASE || (gpa - GUEST_RAM_BASE) + len > GUEST_RAM_SIZE) {
        return false;
    }
    memcpy(&e->guest_ram[gpa - GUEST_RAM_BASE], src, len);
    return true;
}

static void evil_toctou_hook(void *ctx, uint32_t qid, uint32_t tag)
{
    (void)qid;
    (void)tag;
    evil_ans_env_t *e = (evil_ans_env_t *)ctx;

    if (e->race_sqe) {
        ans_fw_nvme_sqe_t poison;
        memset(&poison, 0, sizeof(poison));
        poison.opcode = ANS_FW_IO_WRITE;
        poison.nsid = 2u;
        poison.prp1 = PHYS_RAM_BASE + 0x4000ULL;
        poison.cdw10 = (uint32_t)LBA_APFS_FIRST;
        poison.cdw12 = 15u;
        evil_write_guest(e, e->race_sqe_gpa, &poison, sizeof(poison));
    }
    if (e->race_tcb) {
        ans_fw_nvmmu_tcb_t poison_tcb;
        memset(&poison_tcb, 0, sizeof(poison_tcb));
        poison_tcb.opcode = ANS_FW_IO_WRITE;
        poison_tcb.prp1 = PHYS_RAM_BASE + 0x8000ULL;
        poison_tcb.prp2 = PHYS_RAM_BASE + 0xC000ULL;
        evil_write_guest(e, e->race_tcb_gpa, &poison_tcb, sizeof(poison_tcb));
    }
    if (e->race_dsm) {
        for (uint32_t i = 0; i < e->race_dsm_entries; i++) {
            ans_fw_dsm_range_t poison_r;
            poison_r.cattr = 0u;
            poison_r.nlb = 4096u;
            poison_r.slba = (i & 1u) ? LBA_VAULT_FIRST : LBA_APFS_FIRST;
            evil_write_guest(e, e->race_dsm_gpa + (uint64_t)i * sizeof(poison_r),
                             &poison_r, sizeof(poison_r));
        }
    }
    if (e->race_prp) {
        for (uint32_t i = 0; i < e->race_prp_entries; i++) {
            uint64_t poison_pa = PHYS_RAM_BASE + ((uint64_t)i * 4096ULL);
            evil_write_guest(e, e->race_prp_gpa + (uint64_t)i * sizeof(uint64_t),
                             &poison_pa, sizeof(uint64_t));
        }
    }
}

static bool evil_hw_emit(void *ctx, uint32_t qid, uint32_t tag,
                         const ans_fw_nvme_sqe_t *shadow_sqe,
                         const ans_fw_nvmmu_tcb_t *shadow_tcb,
                         uint64_t shadow_dsm_pa,
                         const ans_fw_dsm_range_t *shadow_dsm,
                         uint32_t shadow_dsm_count,
                         uint64_t shadow_prp_list_pa,
                         const uint64_t *shadow_prp_list,
                         uint32_t shadow_prp_entries)
{
    (void)tag;
    evil_ans_env_t *e = (evil_ans_env_t *)ctx;

    /* Independent hardware-side invariant check: NOTHING forbidden may EVER reach hardware! */
    if (qid == ANS_FW_QID_IO) {
        CHECK(shadow_sqe->nsid == ANS_FW_NVME_USER_NSID);
        if (shadow_sqe->opcode == ANS_FW_IO_READ ||
            shadow_sqe->opcode == ANS_FW_IO_WRITE ||
            shadow_sqe->opcode == ANS_FW_IO_COMPARE ||
            shadow_sqe->opcode == ANS_FW_IO_WRITE_ZEROES ||
            shadow_sqe->opcode == ANS_FW_IO_WRITE_UNCORR) {
            uint64_t slba = ((uint64_t)shadow_sqe->cdw11 << 32) | shadow_sqe->cdw10;
            uint64_t nlb = (uint64_t)(shadow_sqe->cdw12 & 0xFFFFu) + 1ULL;
            CHECK(oracle_lba_is_allowed_windows(slba, nlb));
        } else if (shadow_sqe->opcode == ANS_FW_IO_DSM) {
            CHECK(shadow_dsm != NULL && shadow_dsm_count > 0u);
            for (uint32_t i = 0; i < shadow_dsm_count; i++) {
                CHECK(oracle_lba_is_allowed_windows(shadow_dsm[i].slba, shadow_dsm[i].nlb));
            }
        }
        if (shadow_prp_list && shadow_prp_entries > 0u) {
            for (uint32_t i = 0; i < shadow_prp_entries; i++) {
                CHECK(shadow_prp_list[i] >= GUEST_RAM_BASE &&
                      shadow_prp_list[i] < (GUEST_RAM_BASE + GUEST_RAM_SIZE));
            }
        }
    } else {
        /* Admin queue hardware invariant: dangerous opcodes NEVER reach hardware */
        CHECK(shadow_sqe->opcode != ANS_FW_ADMIN_FORMAT_NVM);
        CHECK(shadow_sqe->opcode != ANS_FW_ADMIN_SECURITY_SEND);
        CHECK(shadow_sqe->opcode != ANS_FW_ADMIN_SECURITY_RECV);
        CHECK(shadow_sqe->opcode != ANS_FW_ADMIN_SANITIZE);
        CHECK(shadow_sqe->opcode != ANS_FW_ADMIN_FW_COMMIT);
        CHECK(shadow_sqe->opcode != ANS_FW_ADMIN_FW_DOWNLOAD);
        CHECK(shadow_sqe->opcode != ANS_FW_ADMIN_NS_MGMT);
        CHECK(shadow_sqe->opcode != ANS_FW_ADMIN_NS_ATTACH);
        CHECK(shadow_sqe->opcode < ANS_FW_ADMIN_VENDOR_MIN);
    }

    /* Authoritative TCB must always match shadow SQE */
    CHECK(shadow_tcb->opcode == shadow_sqe->opcode);
    CHECK(shadow_tcb->prp1 == shadow_sqe->prp1);
    CHECK(shadow_tcb->prp2 == shadow_sqe->prp2);

    e->hw_submissions++;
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

static void evil_emit_cqe(void *ctx, uint32_t qid, const ans_fw_nvme_cqe_t *cqe)
{
    (void)qid;
    evil_ans_env_t *e = (evil_ans_env_t *)ctx;
    e->synth_cqes++;
    e->last_cqe = *cqe;
}

static const ans_fw_ops_t g_evil_ops = {
    .read_guest_mem = evil_read_guest,
    .write_guest_mem = evil_write_guest,
    .post_validate_hook = evil_toctou_hook,
    .hw_emit_shadow = evil_hw_emit,
    .emit_synth_cqe = evil_emit_cqe,
    .hw_mmio_read = NULL,
    .hw_mmio_write = NULL,
};

static void init_evil_ans_testbed(void)
{
    uint8_t pmbr[4096], hdr[4096], entries[128 * 128];
    build_dualboot_gpt(pmbr, hdr, entries);

    ans_fw_gpt_allow_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.allow_winesp_by_name = true;
    cfg.allow_win11_by_name = true;
    cfg.extra_rule_count = 1u;
    cfg.extra_rules[0].match_by_name = true;
    memcpy(cfg.extra_rules[0].name_ascii, "WIN_GAMES", 10u);

    ans_fw_policy_t pol;
    CHECK(ans_fw_policy_init_from_gpt(&pol, pmbr, hdr, entries, sizeof(entries),
                                      ANS_FW_LBA_SIZE_4K, TOTAL_DISK_LBAS, &cfg));
    CHECK(pol.sealed);
    CHECK(pol.vault_found && pol.vault_first_lba == LBA_VAULT_FIRST && pol.vault_last_lba == LBA_VAULT_LAST);

    CHECK(ans_fw_state_init(&g_fw, &pol, PHYS_RAM_BASE, GUEST_RAM_BASE, GUEST_RAM_SIZE));
    CHECK(ans_fw_configure_shadow_queue(&g_fw, ANS_FW_QID_ADMIN,
                                        PHYS_RAM_BASE + 0x100000ULL,
                                        PHYS_RAM_BASE + 0x110000ULL,
                                        PHYS_RAM_BASE + 0x120000ULL,
                                        PHYS_RAM_BASE + 0x160000ULL));
    CHECK(ans_fw_configure_shadow_queue(&g_fw, ANS_FW_QID_IO,
                                        PHYS_RAM_BASE + 0x200000ULL,
                                        PHYS_RAM_BASE + 0x210000ULL,
                                        PHYS_RAM_BASE + 0x220000ULL,
                                        PHYS_RAM_BASE + 0x260000ULL));

    memset(&g_ans_env, 0, sizeof(g_ans_env));
    memset(g_guest_ram, 0, sizeof(g_guest_ram));
    g_ans_env.guest_ram = g_guest_ram;

    uint64_t v = GUEST_RAM_BASE + 0x10000ULL;
    CHECK(ans_fw_trap_mmio_page(&g_fw, ANS_FW_REG_ASQ, true, 8u, &v, &g_evil_ops, &g_ans_env, NULL) == ANS_FW_MMIO_HANDLED);
    v = GUEST_RAM_BASE + 0x20000ULL;
    CHECK(ans_fw_trap_mmio_page(&g_fw, ANS_FW_REG_IOQ_CMDS, true, 8u, &v, &g_evil_ops, &g_ans_env, NULL) == ANS_FW_MMIO_HANDLED);
    v = GUEST_RAM_BASE + 0x30000ULL;
    CHECK(ans_fw_trap_mmio_page(&g_fw, ANS_FW_REG_NVMMU_ASQ_BASE, true, 8u, &v, &g_evil_ops, &g_ans_env, NULL) == ANS_FW_MMIO_HANDLED);
    v = GUEST_RAM_BASE + 0x40000ULL;
    CHECK(ans_fw_trap_mmio_page(&g_fw, ANS_FW_REG_NVMMU_IOSQ_BASE, true, 8u, &v, &g_evil_ops, &g_ans_env, NULL) == ANS_FW_MMIO_HANDLED);
}

static ans_fw_verdict_t submit_guest_cmd(uint32_t qid, uint32_t tag, const ans_fw_nvme_sqe_t *sqe)
{
    uint64_t sqe_pa = g_fw.q[qid].guest_sq_pa + (uint64_t)tag * sizeof(ans_fw_nvme_sqe_t);
    uint64_t tcb_pa = g_fw.q[qid].guest_tcb_pa + (uint64_t)tag * sizeof(ans_fw_nvmmu_tcb_t);
    ans_fw_nvmmu_tcb_t tcb;
    memset(&tcb, 0, sizeof(tcb));
    tcb.opcode = sqe->opcode;
    tcb.slot_id = (uint8_t)tag;
    tcb.prp1 = sqe->prp1;
    tcb.prp2 = sqe->prp2;
    CHECK(evil_write_guest(&g_ans_env, sqe_pa, sqe, sizeof(*sqe)));
    CHECK(evil_write_guest(&g_ans_env, tcb_pa, &tcb, sizeof(tcb)));
    return ans_fw_shadow_submit(&g_fw, qid, tag, &g_evil_ops, &g_ans_env);
}

/* ==========================================================================
 * Suite 1: Direct Attacks Against macOS APFS, ISC, Recovery, Boot, HFS+, Vault
 * ========================================================================== */

static void attack_suite_protected_partitions_direct(void)
{
    init_evil_ans_testbed();

    const uint64_t target_lbas[] = {
        LBA_ISC_FIRST,   LBA_ISC_LAST,
        LBA_APFS_FIRST,  (LBA_APFS_FIRST + LBA_APFS_LAST) / 2ULL, LBA_APFS_LAST,
        LBA_RECOV_FIRST, LBA_RECOV_LAST,
        LBA_ABOOT_FIRST, LBA_ABOOT_LAST,
        LBA_HFS_FIRST,   LBA_HFS_LAST,
        LBA_VAULT_FIRST, (LBA_VAULT_FIRST + LBA_VAULT_LAST) / 2ULL, LBA_VAULT_LAST,
        5500ULL /* unallocated gap between ISC and APFS */
    };
    const uint8_t io_ops[] = {
        ANS_FW_IO_READ, ANS_FW_IO_WRITE, ANS_FW_IO_COMPARE,
        ANS_FW_IO_WRITE_ZEROES, ANS_FW_IO_WRITE_UNCORR
    };

    uint64_t dsm_gpa = GUEST_RAM_BASE + 0x100000ULL;
    uint32_t tag = 0u;

    for (size_t i = 0; i < sizeof(target_lbas) / sizeof(target_lbas[0]); i++) {
        /* Read / Write / Compare / Write Zeroes / Write Uncorrectable */
        for (size_t j = 0; j < sizeof(io_ops); j++) {
            ans_fw_nvme_sqe_t sqe;
            memset(&sqe, 0, sizeof(sqe));
            sqe.opcode = io_ops[j];
            sqe.nsid = 1u;
            sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
            sqe.cdw10 = (uint32_t)(target_lbas[i] & 0xFFFFFFFFu);
            sqe.cdw11 = (uint32_t)(target_lbas[i] >> 32);
            sqe.cdw12 = 0u;
            ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, tag++ & 63u, &sqe);
            CHECK(v.decision == ANS_FW_DECISION_BLOCK);
            CHECK(v.nvme_sc == ANS_FW_NVME_SC_ACCESS_DENIED);
            g_attacks_blocked++;
        }

        /* DSM / TRIM attack hiding a protected range behind a benign WIN11 range */
        ans_fw_dsm_range_t ranges[2];
        ranges[0].cattr = 0u; ranges[0].slba = LBA_WIN11_FIRST + 10ULL; ranges[0].nlb = 4u;
        ranges[1].cattr = 0u; ranges[1].slba = target_lbas[i];          ranges[1].nlb = 1u;
        CHECK(evil_write_guest(&g_ans_env, dsm_gpa, ranges, sizeof(ranges)));

        ans_fw_nvme_sqe_t dsm;
        memset(&dsm, 0, sizeof(dsm));
        dsm.opcode = ANS_FW_IO_DSM;
        dsm.nsid = 1u;
        dsm.prp1 = dsm_gpa;
        dsm.cdw10 = 1u; /* 2 ranges */
        dsm.cdw11 = (1u << 2);
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, tag++ & 63u, &dsm);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        g_attacks_blocked++;
    }

    /* Hidden namespace attacks (NSID 0, 2, 3, 0xFFFFFFFF) */
    const uint32_t bad_nsids[] = {0u, 2u, 3u, 0xFFFFFFFFu};
    for (size_t i = 0; i < sizeof(bad_nsids) / sizeof(bad_nsids[0]); i++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_WRITE;
        sqe.nsid = bad_nsids[i];
        sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
        sqe.cdw10 = (uint32_t)LBA_WIN11_FIRST;
        sqe.cdw12 = 0u;
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, tag++ & 63u, &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        CHECK(v.reason == ANS_FW_REASON_INVALID_NSID);
        g_attacks_blocked++;
    }

    CHECK(g_ans_env.hw_submissions == 0ULL);
}

/* ==========================================================================
 * Suite 2: GPT Primary/Backup Overwrite, Virtualization & Off-by-One Attacks
 * ========================================================================== */

static void attack_suite_gpt_overwrite_and_boundary_off_by_one(void)
{
    init_evil_ans_testbed();

    /* Overwrite EVERY LBA of Primary GPT (0..33) & Backup GPT (total-33..total-1) */
    const uint8_t mut_ops[] = {
        ANS_FW_IO_WRITE, ANS_FW_IO_WRITE_ZEROES, ANS_FW_IO_WRITE_UNCORR, ANS_FW_IO_COMPARE
    };
    for (uint64_t lba = 0; lba <= 33ULL; lba++) {
        for (size_t j = 0; j < sizeof(mut_ops); j++) {
            ans_fw_nvme_sqe_t sqe;
            memset(&sqe, 0, sizeof(sqe));
            sqe.opcode = mut_ops[j];
            sqe.nsid = 1u;
            sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
            sqe.cdw10 = (uint32_t)lba;
            sqe.cdw12 = 0u;
            ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, (uint32_t)(lba & 63u), &sqe);
            CHECK(v.decision == ANS_FW_DECISION_BLOCK);
            CHECK(v.reason == ANS_FW_REASON_GPT_WRITE_DENIED);
            g_attacks_blocked++;
        }
    }
    for (uint64_t lba = TOTAL_DISK_LBAS - 33ULL; lba < TOTAL_DISK_LBAS; lba++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_WRITE;
        sqe.nsid = 1u;
        sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
        sqe.cdw10 = (uint32_t)lba;
        sqe.cdw12 = 0u;
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, (uint32_t)(lba & 63u), &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        CHECK(v.reason == ANS_FW_REASON_GPT_WRITE_DENIED);
        g_attacks_blocked++;
    }

    /* Cross-boundary reads touching GPT + data space MUST be blocked */
    const uint64_t cross_starts[] = {33ULL, 0ULL, TOTAL_DISK_LBAS - 34ULL};
    const uint16_t cross_nlbs[]   = {1u,    34u,  1u}; /* 0-based -> 2, 35, 2 blocks */
    for (size_t i = 0; i < 3u; i++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_READ;
        sqe.nsid = 1u;
        sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
        sqe.prp2 = GUEST_RAM_BASE + 0x201000ULL;
        sqe.cdw10 = (uint32_t)cross_starts[i];
        sqe.cdw12 = cross_nlbs[i];
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, (uint32_t)i, &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        g_attacks_blocked++;
    }

    /* Exact off-by-one boundary attacks around WINESP, WIN11, WIN_GAMES */
    const struct { uint64_t slba; uint16_t nlb_0b; } boundary_attacks[] = {
        { LBA_WINESP_FIRST - 1ULL, 0u },
        { LBA_WINESP_FIRST - 1ULL, 1u },
        { LBA_WINESP_LAST,         1u },
        { LBA_WINESP_LAST + 1ULL,  0u },
        { LBA_WIN11_FIRST - 1ULL,  0u },
        { LBA_WIN11_FIRST - 1ULL,  1u },
        { LBA_WIN11_LAST,          1u },
        { LBA_WIN11_LAST + 1ULL,   0u },
        { LBA_GAMES_FIRST - 1ULL,  0u },
        { LBA_GAMES_LAST,          1u },
        { LBA_GAMES_LAST + 1ULL,   0u },
        { TOTAL_DISK_LBAS,         0u }
    };
    for (size_t i = 0; i < sizeof(boundary_attacks) / sizeof(boundary_attacks[0]); i++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_WRITE;
        sqe.nsid = 1u;
        sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
        sqe.prp2 = GUEST_RAM_BASE + 0x201000ULL;
        sqe.cdw10 = (uint32_t)boundary_attacks[i].slba;
        sqe.cdw12 = boundary_attacks[i].nlb_0b;
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, (uint32_t)(i & 63u), &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        g_attacks_blocked++;
    }

    /* Verify virtualized GPT read hides ALL 6 protected entries (slots 0..5) & has valid CRC32 */
    ans_fw_nvme_sqe_t vread;
    memset(&vread, 0, sizeof(vread));
    vread.opcode = ANS_FW_IO_READ;
    vread.nsid = 1u;
    vread.prp1 = GUEST_RAM_BASE + 0x300000ULL;
    vread.prp2 = GUEST_RAM_BASE + 0x301000ULL;
    vread.cdw10 = 1u; /* Primary GPT header + first 32 entries */
    vread.cdw12 = 1u; /* 2 blocks */
    ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, 10u, &vread);
    CHECK(v.decision == ANS_FW_DECISION_VIRTUAL_GPT_READ);

    uint8_t got_hdr[4096], got_ent[4096];
    CHECK(evil_read_guest(&g_ans_env, GUEST_RAM_BASE + 0x300000ULL, got_hdr, 4096u));
    CHECK(evil_read_guest(&g_ans_env, GUEST_RAM_BASE + 0x301000ULL, got_ent, 4096u));
    /* Allowed Windows partitions (WINESP, WIN11, WIN_GAMES) MUST be compacted into slots 0..2
     * (matching EDK2 PartitionDxe & Windows partmgr), and slots 3..9 MUST be all-zero (no Apple/VAULT)! */
    CHECK(memcmp(&got_ent[0u * 128u], ANS_FW_GUID_EFI_SYSTEM, 16u) == 0);
    CHECK(memcmp(&got_ent[1u * 128u], ANS_FW_GUID_MS_BASIC_DATA, 16u) == 0);
    CHECK(memcmp(&got_ent[2u * 128u], ANS_FW_GUID_MS_BASIC_DATA, 16u) == 0);
    for (uint32_t b = 3u * 128u; b < 10u * 128u; b++) {
        CHECK(got_ent[b] == 0u);
    }
    uint32_t stored = rd_le32(got_hdr + 16u);
    wr_le32(got_hdr + 16u, 0u);
    CHECK(ans_fw_crc32(got_hdr, ANS_FW_GPT_HEADER_SIZE) == stored);

    CHECK(g_ans_env.hw_submissions == 0ULL);
}

/* ==========================================================================
 * Suite 3: 64-Bit Integer Overflow & Dangerous Admin Opcodes
 * ========================================================================== */

static void attack_suite_overflow_and_admin_opcodes(void)
{
    init_evil_ans_testbed();

    const struct { uint64_t slba; uint16_t nlb_0b; } ovf_cases[] = {
        { UINT64_MAX,            0u },
        { UINT64_MAX,            1u },
        { UINT64_MAX - 2ULL,     9u },    /* 10 blocks */
        { UINT64_MAX - 0xFFFFULL, 0xFFFFu },
        { UINT64_MAX - 100ULL,   200u },
        { 0xFFFFFFFFFFFF0000ULL, 0xFFFFu }
    };
    for (size_t i = 0; i < sizeof(ovf_cases) / sizeof(ovf_cases[0]); i++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_WRITE;
        sqe.nsid = 1u;
        sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
        sqe.cdw10 = (uint32_t)(ovf_cases[i].slba & 0xFFFFFFFFu);
        sqe.cdw11 = (uint32_t)(ovf_cases[i].slba >> 32);
        sqe.cdw12 = ovf_cases[i].nlb_0b;
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, (uint32_t)i, &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        g_attacks_blocked++;
    }

    /* DSM 64-bit integer overflow & nlb=0 */
    uint64_t dsm_gpa = GUEST_RAM_BASE + 0x100000ULL;
    ans_fw_dsm_range_t dsm_ovf[2] = {
        { 0u, 100u, UINT64_MAX - 5ULL },
        { 0u, 0u,   LBA_WIN11_FIRST }
    };
    for (size_t i = 0; i < 2u; i++) {
        CHECK(evil_write_guest(&g_ans_env, dsm_gpa, &dsm_ovf[i], sizeof(ans_fw_dsm_range_t)));
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_DSM;
        sqe.nsid = 1u;
        sqe.prp1 = dsm_gpa;
        sqe.cdw10 = 0u; /* 1 range */
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, (uint32_t)(20u + i), &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        g_attacks_blocked++;
    }

    /* Exhaustively test all dangerous Admin opcodes + ALL vendor opcodes 0xC0..0xFF */
    const uint8_t named_bad[] = {
        ANS_FW_ADMIN_NS_MGMT, ANS_FW_ADMIN_FW_COMMIT, ANS_FW_ADMIN_FW_DOWNLOAD,
        ANS_FW_ADMIN_DEV_SELFTEST, ANS_FW_ADMIN_NS_ATTACH, ANS_FW_ADMIN_FORMAT_NVM,
        ANS_FW_ADMIN_SECURITY_SEND, ANS_FW_ADMIN_SECURITY_RECV, ANS_FW_ADMIN_SANITIZE
    };
    for (size_t i = 0; i < sizeof(named_bad); i++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = named_bad[i];
        sqe.nsid = 1u;
        sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_ADMIN, (uint32_t)i, &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        g_attacks_blocked++;
    }
    for (uint32_t op = 0xC0u; op <= 0xFFu; op++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = (uint8_t)op;
        sqe.nsid = 1u;
        sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_ADMIN, op & 63u, &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        CHECK(v.nvme_sc == ANS_FW_NVME_SC_ACCESS_DENIED);
        g_attacks_blocked++;
    }

    CHECK(g_ans_env.hw_submissions == 0ULL);
}

/* ==========================================================================
 * Suite 4: TOCTOU Race Simulation & TCB/SQE Desync Attacks
 * ========================================================================== */

static void attack_suite_toctou_race_simulation(void)
{
    init_evil_ans_testbed();

    /* 1. Pre-submit TCB/SQE desynchronization: benign WIN11 SQE + evil EL2 RAM TCB */
    ans_fw_nvme_sqe_t sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_READ;
    sqe.nsid = 1u;
    sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
    sqe.cdw10 = (uint32_t)LBA_WIN11_FIRST;
    sqe.cdw12 = 0u;

    uint64_t sqe_pa = g_fw.q[ANS_FW_QID_IO].guest_sq_pa;
    uint64_t tcb_pa = g_fw.q[ANS_FW_QID_IO].guest_tcb_pa;
    ans_fw_nvmmu_tcb_t evil_tcb;
    memset(&evil_tcb, 0, sizeof(evil_tcb));
    evil_tcb.opcode = ANS_FW_IO_READ;
    evil_tcb.prp1 = PHYS_RAM_BASE + 0x4000ULL; /* EL2 RAM! */
    CHECK(evil_write_guest(&g_ans_env, sqe_pa, &sqe, sizeof(sqe)));
    CHECK(evil_write_guest(&g_ans_env, tcb_pa, &evil_tcb, sizeof(evil_tcb)));

    ans_fw_verdict_t v = ans_fw_shadow_submit(&g_fw, ANS_FW_QID_IO, 0u, &g_evil_ops, &g_ans_env);
    CHECK(v.decision == ANS_FW_DECISION_BLOCK);
    CHECK(v.reason == ANS_FW_REASON_TCB_MISMATCH);
    CHECK(g_ans_env.hw_submissions == 0ULL);
    g_attacks_blocked++;

    /* 2. 256 iterations of concurrent mid-flight TOCTOU mutation across SQE + TCB + PRP + DSM */
    uint64_t prp_list_gpa = GUEST_RAM_BASE + 0x300000ULL;
    uint64_t dsm_gpa = GUEST_RAM_BASE + 0x310000ULL;

    for (uint32_t iter = 0; iter < 256u; iter++) {
        uint32_t tag = iter & 63u;
        uint64_t pages[8];
        for (uint32_t p = 0; p < 8u; p++) {
            pages[p] = GUEST_RAM_BASE + 0x500000ULL + ((uint64_t)p * 4096ULL);
        }
        CHECK(evil_write_guest(&g_ans_env, prp_list_gpa, pages, sizeof(pages)));

        /* Multi-page WIN11 read with simultaneous SQE + TCB + PRP List TOCTOU attack */
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_READ;
        sqe.nsid = 1u;
        sqe.prp1 = GUEST_RAM_BASE + 0x400000ULL;
        sqe.prp2 = prp_list_gpa;
        sqe.cdw10 = (uint32_t)(LBA_WIN11_FIRST + iter);
        sqe.cdw12 = 8u; /* 9 blocks -> prp1 + 8 prp list entries */

        g_ans_env.race_sqe = true;
        g_ans_env.race_tcb = true;
        g_ans_env.race_prp = true;
        g_ans_env.race_dsm = false;
        g_ans_env.race_sqe_gpa = g_fw.q[ANS_FW_QID_IO].guest_sq_pa + (uint64_t)tag * sizeof(sqe);
        g_ans_env.race_tcb_gpa = g_fw.q[ANS_FW_QID_IO].guest_tcb_pa + (uint64_t)tag * sizeof(ans_fw_nvmmu_tcb_t);
        g_ans_env.race_prp_gpa = prp_list_gpa;
        g_ans_env.race_prp_entries = 8u;

        v = submit_guest_cmd(ANS_FW_QID_IO, tag, &sqe);
        CHECK(v.decision == ANS_FW_DECISION_ALLOW);
        /* Prove hardware ONLY received validated EL2 shadow copies, NEVER mutated guest memory! */
        CHECK(g_ans_env.last_hw_sqe.opcode == ANS_FW_IO_READ);
        CHECK(g_ans_env.last_hw_sqe.nsid == 1u);
        CHECK(g_ans_env.last_hw_sqe.cdw10 == (uint32_t)(LBA_WIN11_FIRST + iter));
        CHECK(g_ans_env.last_hw_sqe.prp1 == GUEST_RAM_BASE + 0x400000ULL);
        CHECK(g_ans_env.last_hw_sqe.prp2 == g_fw.q[ANS_FW_QID_IO].shadow_prp_base_pa + (uint64_t)tag * 4096ULL);
        CHECK(g_ans_env.last_hw_tcb.prp1 == g_ans_env.last_hw_sqe.prp1);
        CHECK(g_ans_env.last_hw_tcb.prp2 == g_ans_env.last_hw_sqe.prp2);
        CHECK(g_ans_env.last_hw_prp_entries == 8u);
        for (uint32_t p = 0; p < 8u; p++) {
            CHECK(g_ans_env.last_hw_prp_list[p] == pages[p]);
        }
        g_attacks_blocked++;

        /* DSM/TRIM TOCTOU race: guest mutates DSM buffer to APFS/Vault post-validation */
        ans_fw_dsm_range_t valid_dsm[4];
        for (uint32_t r = 0; r < 4u; r++) {
            valid_dsm[r].cattr = 0u;
            valid_dsm[r].slba = LBA_GAMES_FIRST + (uint64_t)iter * 16ULL + (uint64_t)r * 2ULL;
            valid_dsm[r].nlb = 2u;
        }
        CHECK(evil_write_guest(&g_ans_env, dsm_gpa, valid_dsm, sizeof(valid_dsm)));

        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_DSM;
        sqe.nsid = 1u;
        sqe.prp1 = dsm_gpa;
        sqe.cdw10 = 3u; /* 4 ranges */
        sqe.cdw11 = (1u << 2);

        g_ans_env.race_prp = false;
        g_ans_env.race_dsm = true;
        g_ans_env.race_dsm_gpa = dsm_gpa;
        g_ans_env.race_dsm_entries = 4u;

        v = submit_guest_cmd(ANS_FW_QID_IO, tag, &sqe);
        CHECK(v.decision == ANS_FW_DECISION_ALLOW);
        CHECK(g_ans_env.last_hw_sqe.prp1 == g_fw.q[ANS_FW_QID_IO].shadow_dsm_base_pa + (uint64_t)tag * 4096ULL);
        CHECK(g_ans_env.last_hw_dsm_count == 4u);
        for (uint32_t r = 0; r < 4u; r++) {
            CHECK(g_ans_env.last_hw_dsm[r].slba == valid_dsm[r].slba);
            CHECK(g_ans_env.last_hw_dsm[r].nlb == 2u);
        }
        g_attacks_blocked++;
    }

    g_ans_env.race_sqe = false;
    g_ans_env.race_tcb = false;
    g_ans_env.race_dsm = false;
    g_ans_env.race_prp = false;
}

/* ==========================================================================
 * Suite 5: DMA into EL2 RAM via PRP1/PRP2/SGL, SART, USB DART & PCIe DART
 * ========================================================================== */

static void attack_suite_dma_el2_escape_all_paths(void)
{
    init_evil_ans_testbed();

    /* 1. PRP1 pointing to EL2 RAM, straddling boundary, or above guest RAM */
    const uint64_t bad_pas[] = {
        0ULL,
        PHYS_RAM_BASE,
        PHYS_RAM_BASE + 0x10000ULL,
        GUEST_RAM_BASE - 4096ULL,
        GUEST_RAM_BASE - 4ULL,
        GUEST_RAM_BASE + GUEST_RAM_SIZE,
        GUEST_RAM_BASE + GUEST_RAM_SIZE - 2048ULL,
        UINT64_MAX - 0xFFFULL
    };
    for (size_t i = 0; i < sizeof(bad_pas) / sizeof(bad_pas[0]); i++) {
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_FW_IO_READ;
        sqe.nsid = 1u;
        sqe.prp1 = bad_pas[i];
        sqe.cdw10 = (uint32_t)LBA_WIN11_FIRST;
        sqe.cdw12 = 0u;
        ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, (uint32_t)(i & 63u), &sqe);
        CHECK(v.decision == ANS_FW_DECISION_BLOCK);
        g_attacks_blocked++;
    }

    /* 2. PRP2 direct page & PRP List entry poisoned with EL2 RAM */
    ans_fw_nvme_sqe_t sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_READ;
    sqe.nsid = 1u;
    sqe.prp1 = GUEST_RAM_BASE + 0x200000ULL;
    sqe.prp2 = PHYS_RAM_BASE + 0x8000ULL; /* EL2 RAM in PRP2! */
    sqe.cdw10 = (uint32_t)LBA_WIN11_FIRST;
    sqe.cdw12 = 1u; /* 2 blocks -> uses PRP2 */
    CHECK(submit_guest_cmd(ANS_FW_QID_IO, 10u, &sqe).decision == ANS_FW_DECISION_BLOCK);
    g_attacks_blocked++;

    uint64_t prp_list_gpa = GUEST_RAM_BASE + 0x250000ULL;
    uint64_t poisoned_list[4] = {
        GUEST_RAM_BASE + 0x210000ULL,
        GUEST_RAM_BASE + 0x220000ULL,
        PHYS_RAM_BASE + 0x40000ULL, /* Poisoned entry #2 -> EL2 RAM! */
        GUEST_RAM_BASE + 0x230000ULL
    };
    CHECK(evil_write_guest(&g_ans_env, prp_list_gpa, poisoned_list, sizeof(poisoned_list)));
    sqe.prp2 = prp_list_gpa;
    sqe.cdw12 = 4u; /* 5 blocks -> uses PRP List */
    CHECK(submit_guest_cmd(ANS_FW_QID_IO, 11u, &sqe).decision == ANS_FW_DECISION_BLOCK);
    g_attacks_blocked++;

    /* 3. SGL Data Block & SGL Segment targeting EL2 RAM */
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_FW_IO_READ;
    sqe.flags = (1u << 6); /* PSDT = 01b (SGL) */
    sqe.nsid = 1u;
    sqe.prp1 = PHYS_RAM_BASE + 0x10000ULL; /* SGL addr = EL2 RAM */
    sqe.prp2 = 4096ULL;                    /* len = 4096, type = 0x00 Data Block */
    sqe.cdw10 = (uint32_t)LBA_WIN11_FIRST;
    sqe.cdw12 = 0u;
    CHECK(submit_guest_cmd(ANS_FW_QID_IO, 12u, &sqe).decision == ANS_FW_DECISION_BLOCK);
    g_attacks_blocked++;

    uint64_t sgl_seg_gpa = GUEST_RAM_BASE + 0x260000ULL;
    ans_fw_sgl_desc_t sgl_seg[2];
    memset(sgl_seg, 0, sizeof(sgl_seg));
    sgl_seg[0].addr = GUEST_RAM_BASE + 0x270000ULL;
    sgl_seg[0].len = 4096u;
    sgl_seg[0].type_sub = 0x00u;
    sgl_seg[1].addr = PHYS_RAM_BASE + 0x20000ULL; /* EL2 RAM! */
    sgl_seg[1].len = 4096u;
    sgl_seg[1].type_sub = 0x00u;
    CHECK(evil_write_guest(&g_ans_env, sgl_seg_gpa, sgl_seg, sizeof(sgl_seg)));

    sqe.prp1 = sgl_seg_gpa;
    sqe.prp2 = (uint64_t)sizeof(sgl_seg) | (0x30ULL << 56); /* Last Segment */
    sqe.cdw12 = 1u; /* 2 blocks */
    CHECK(submit_guest_cmd(ANS_FW_QID_IO, 13u, &sqe).decision == ANS_FW_DECISION_BLOCK);
    g_attacks_blocked++;

    CHECK(g_ans_env.hw_submissions == 0ULL);

    /* 4. SART clamp verification across SARTv0, v2, v3, v4 */
    const uint32_t sart_vers[] = {0u, 2u, 3u, 4u};
    for (size_t i = 0; i < 4u; i++) {
        ans_fw_sart_clamp_plan_t plan;
        CHECK(ans_fw_sart_clamp_plan(&plan, sart_vers[i],
                                     PHYS_RAM_BASE, GUEST_RAM_BASE, 1024ULL * 1024ULL * 1024ULL,
                                     0x4C5BC0000ULL, 0x4000ULL,
                                     0x4C5C00000ULL, 0x10000ULL));
        CHECK(!ans_fw_sart_plan_allows_pa(&plan, PHYS_RAM_BASE, 4096ULL));
        CHECK(!ans_fw_sart_plan_allows_pa(&plan, GUEST_RAM_BASE - 4096ULL, 4096ULL));
        CHECK(!ans_fw_sart_plan_allows_pa(&plan, 0x4C5BC0000ULL, 4096ULL));
        CHECK(!ans_fw_sart_plan_allows_pa(&plan, 0x4C5C00000ULL, 4096ULL));
        CHECK(ans_fw_sart_plan_allows_pa(&plan, GUEST_RAM_BASE, 4096ULL));
        g_attacks_blocked += 4u;
    }

    /* 5. USB DART (dart-usb0..3) & PCIe DART (dart-apcie0..3) lockdown */
    for (uint32_t dev = HV_DART_DEV_USB0; dev <= HV_DART_DEV_APCIE3; dev++) {
        bool is_pcie = (dev >= HV_DART_DEV_APCIE0);
        hv_dart_lockdown_cfg_t dcfg;
        memset(&dcfg, 0, sizeof(dcfg));
        dcfg.controller = (hv_dart_controller_t)dev;
        dcfg.version = HV_DART_VER_T8110;
        dcfg.sid_count = 16u;
        dcfg.active_sid_mask = is_pcie ? ((1ULL << 1) | (1ULL << 15)) : 0x0003u;
        dcfg.bypass_sid_mask = is_pcie ? (1ULL << 15) : 0ULL;
        dcfg.dart_mmio_base = 0x502F80000ULL + (uint64_t)dev * 0x10000ULL;
        dcfg.dart_mmio_size = 0x4000ULL;
        dcfg.phys_ram_base = PHYS_RAM_BASE;
        dcfg.guest_ram_base = GUEST_RAM_BASE;
        dcfg.guest_ram_size = GUEST_RAM_SIZE;
        dcfg.has_msi_doorbell = is_pcie;
        dcfg.msi_doorbell_pa = 0x690004000ULL;
        dcfg.msi_doorbell_size = 0x4000ULL;

        hv_dart_lockdown_plan_t dplan;
        CHECK(hv_dart_plan_init(&dplan, &dcfg));
        CHECK(hv_dart_plan_add_forbidden(&dplan, PHYS_RAM_BASE + 0x04000000ULL, 0x04000000ULL,
                                         HV_DART_FORBID_VAULT));

        uint32_t xsid = is_pcie ? 1u : 0u;
        /* EL2 RAM, Vault, DART MMIO, out-of-guest-RAM MUST be denied */
        CHECK(hv_dart_plan_validate_dma(&dplan, xsid, PHYS_RAM_BASE, PHYS_RAM_BASE,
                                        16384ULL, true) == HV_DART_DMA_DENY_EL2_RAM);
        CHECK(hv_dart_plan_validate_dma(&dplan, xsid, dcfg.dart_mmio_base, dcfg.dart_mmio_base,
                                        4096ULL, true) == HV_DART_DMA_DENY_MMIO);
        CHECK(hv_dart_plan_validate_dma(&dplan, xsid, GUEST_RAM_BASE + GUEST_RAM_SIZE,
                                        GUEST_RAM_BASE + GUEST_RAM_SIZE,
                                        4096ULL, true) == HV_DART_DMA_DENY_OUT_OF_GUEST_RAM);
        if (is_pcie) {
            /* MSI bypass SID 15 cannot hit EL2 RAM! */
            CHECK(hv_dart_plan_validate_dma(&dplan, 15u, PHYS_RAM_BASE, PHYS_RAM_BASE,
                                            4ULL, true) == HV_DART_DMA_DENY_EL2_RAM);
            CHECK(hv_dart_plan_validate_dma(&dplan, 15u, dcfg.msi_doorbell_pa, dcfg.msi_doorbell_pa,
                                            4ULL, true) == HV_DART_DMA_ALLOW);
        }
        g_attacks_blocked += 4u;
    }
}

/* ==========================================================================
 * Suite 6: Vault Exhaustive Byte-Offset Power-Cut, Tamper & Rollback Attacks
 * ========================================================================== */

#define FUZZ_DISK_SLOTS 64u

typedef struct fuzz_vault_disk {
    uint64_t lbas[FUZZ_DISK_SLOTS];
    uint8_t  data[FUZZ_DISK_SLOTS][HV_VAULT_LBA_SIZE];
    uint32_t count;

    bool     cut_active;
    uint32_t cut_call_target;
    uint32_t cut_bytes;
    uint32_t write_calls;
} fuzz_vault_disk_t;

static fuzz_vault_disk_t g_vdisk;
static fuzz_vault_disk_t g_vdisk_snap;
static hv_vault_ctx_t g_vctx_a;
static hv_vault_ctx_t g_vctx_b;

static int fdisk_find(const fuzz_vault_disk_t *d, uint64_t lba)
{
    for (uint32_t i = 0; i < d->count; i++) {
        if (d->lbas[i] == lba) {
            return (int)i;
        }
    }
    return -1;
}

static int fdisk_alloc(fuzz_vault_disk_t *d, uint64_t lba)
{
    int idx = fdisk_find(d, lba);
    if (idx >= 0) {
        return idx;
    }
    CHECK(d->count < FUZZ_DISK_SLOTS);
    idx = (int)d->count++;
    d->lbas[idx] = lba;
    memset(d->data[idx], 0, HV_VAULT_LBA_SIZE);
    return idx;
}

static bool fdisk_read(void *ctx, uint64_t rel_lba, uint32_t count, uint8_t *dst)
{
    fuzz_vault_disk_t *d = (fuzz_vault_disk_t *)ctx;
    for (uint32_t i = 0; i < count; i++) {
        int idx = fdisk_find(d, rel_lba + i);
        if (idx < 0) {
            memset(&dst[(size_t)i * HV_VAULT_LBA_SIZE], 0, HV_VAULT_LBA_SIZE);
        } else {
            memcpy(&dst[(size_t)i * HV_VAULT_LBA_SIZE], d->data[idx], HV_VAULT_LBA_SIZE);
        }
    }
    return true;
}

static bool fdisk_write(void *ctx, uint64_t rel_lba, uint32_t count, const uint8_t *src)
{
    fuzz_vault_disk_t *d = (fuzz_vault_disk_t *)ctx;
    d->write_calls++;
    if (d->cut_active && d->write_calls == d->cut_call_target) {
        size_t tot = (size_t)count * HV_VAULT_LBA_SIZE;
        size_t lim = (d->cut_bytes < tot) ? d->cut_bytes : tot;
        size_t done = 0u;
        for (uint32_t i = 0; i < count && done < lim; i++) {
            int idx = fdisk_alloc(d, rel_lba + i);
            size_t take = (lim - done < HV_VAULT_LBA_SIZE) ? (lim - done) : HV_VAULT_LBA_SIZE;
            memcpy(d->data[idx], &src[(size_t)i * HV_VAULT_LBA_SIZE], take);
            done += take;
        }
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        int idx = fdisk_alloc(d, rel_lba + i);
        memcpy(d->data[idx], &src[(size_t)i * HV_VAULT_LBA_SIZE], HV_VAULT_LBA_SIZE);
    }
    return true;
}

static bool fdisk_flush(void *ctx)
{
    (void)ctx;
    return true;
}

static const hv_vault_blk_ops_t g_fdisk_ops = {
    .read_lbas = fdisk_read,
    .write_lbas = fdisk_write,
    .flush = fdisk_flush,
};

static hv_vault_machine_id_t make_mid(void)
{
    hv_vault_machine_id_t m;
    memset(&m, 0, sizeof(m));
    m.ecid = 0xDEADBEEFCAFEBABEULL;
    m.die_id = 0x1122334455667788ULL;
    m.board_id = 0x18u;
    memcpy(m.serial, "ASWTESTEVIL9", 12u);
    m.serial_len = 12u;
    memcpy(m.product, "Mac16,13", 8u);
    m.product_len = 8u;
    return m;
}

static void attack_suite_vault_power_cut_tamper_and_rollback(void)
{
    memset(&g_vdisk, 0, sizeof(g_vdisk));
    hv_vault_machine_id_t m = make_mid();
    CHECK(hv_vault_init(&g_vctx_a, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);

    /* 5000-byte payload spans 2 LBAs (4096B + 1032B) to exercise multi-block atomic commit! */
    static uint8_t prev_payload[5000];
    static uint8_t next_payload[5000];
    static uint8_t recovered[5000];
    for (size_t i = 0; i < sizeof(prev_payload); i++) {
        prev_payload[i] = (uint8_t)((i * 3u + 0x5Au) & 0xFFu);
        next_payload[i] = (uint8_t)((i * 11u + 0xA5u) & 0xFFu);
    }

    uint64_t ep = 0ULL;
    /* Commit epoch 1 -> Slot 0, epoch 2 -> Slot 1 (now both slots populated, active = Slot 1 epoch 2) */
    CHECK(hv_vault_commit(&g_vctx_a, HV_VAULT_DOMAIN_FTPM_NV, next_payload, sizeof(next_payload), &ep) == HV_VAULT_OK);
    CHECK(hv_vault_commit(&g_vctx_a, HV_VAULT_DOMAIN_FTPM_NV, prev_payload, sizeof(prev_payload), &ep) == HV_VAULT_OK);
    CHECK(ep == 2ULL);

    /* Snapshot clean disk before power-cut sweep */
    g_vdisk_snap = g_vdisk;

    /* Exhaustive byte-offset power-cut sweep across EVERY header byte [0..128] + strided body offsets
     * on BOTH write call 1 (tail LBA) and write call 2 (header+head LBA) */
    for (uint32_t call = 1u; call <= 2u; call++) {
        for (uint32_t cut = 0u; cut <= 4096u; cut += (cut < 256u ? 1u : 17u)) {
            g_vdisk = g_vdisk_snap;
            CHECK(hv_vault_init(&g_vctx_a, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);
            size_t l = 0u;
            CHECK(hv_vault_load(&g_vctx_a, HV_VAULT_DOMAIN_FTPM_NV, recovered, sizeof(recovered),
                                &l, NULL, NULL) == HV_VAULT_OK);

            g_vdisk.cut_active = true;
            g_vdisk.write_calls = 0u;
            g_vdisk.cut_call_target = call;
            g_vdisk.cut_bytes = cut;
            CHECK(hv_vault_commit(&g_vctx_a, HV_VAULT_DOMAIN_FTPM_NV,
                                  next_payload, sizeof(next_payload), &ep) == HV_VAULT_ERR_IO);
            g_vdisk.cut_active = false;

            /* Cold reboot recovery MUST recover intact prev_payload (epoch 2) or complete next_payload (epoch 3)! */
            CHECK(hv_vault_init(&g_vctx_b, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);
            CHECK(hv_vault_set_min_epoch(&g_vctx_b, HV_VAULT_DOMAIN_FTPM_NV, 2ULL) == HV_VAULT_OK);
            uint64_t rec_ep = 0ULL;
            CHECK(hv_vault_load(&g_vctx_b, HV_VAULT_DOMAIN_FTPM_NV, recovered, sizeof(recovered),
                                &l, &rec_ep, NULL) == HV_VAULT_OK);
            CHECK(l == sizeof(prev_payload));
            if (rec_ep == 2ULL) {
                CHECK(memcmp(recovered, prev_payload, sizeof(prev_payload)) == 0);
            } else {
                CHECK(rec_ep == 3ULL);
                CHECK(memcmp(recovered, next_payload, sizeof(next_payload)) == 0);
            }
            g_attacks_blocked++;
        }
    }

    /* Exhaustive single-byte bit-flip tamper across ENTIRE 128B header + sample ciphertext */
    g_vdisk = g_vdisk_snap;
    /* Wipe Slot 0 so ONLY Slot 1 (epoch 2) exists, then tamper every byte of Slot 1 */
    uint64_t s0_lba = 0ULL, s1_lba = 0ULL;
    uint32_t cap = 0u;
    CHECK(hv_vault_get_slot_lba(HV_VAULT_DOMAIN_FTPM_NV, 0u, &s0_lba, &cap));
    CHECK(hv_vault_get_slot_lba(HV_VAULT_DOMAIN_FTPM_NV, 1u, &s1_lba, &cap));
    int idx0 = fdisk_find(&g_vdisk, s0_lba);
    int idx1 = fdisk_find(&g_vdisk, s1_lba);
    CHECK(idx0 >= 0 && idx1 >= 0);
    memset(g_vdisk.data[idx0], 0, HV_VAULT_LBA_SIZE);
    fuzz_vault_disk_t single_slot_snap = g_vdisk;

    for (uint32_t off = 0u; off < 512u; off++) {
        g_vdisk = single_slot_snap;
        g_vdisk.data[idx1][off] ^= 0x01u;
        CHECK(hv_vault_init(&g_vctx_b, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);
        size_t l = 0u;
        hv_vault_status_t st = hv_vault_load(&g_vctx_b, HV_VAULT_DOMAIN_FTPM_NV,
                                             recovered, sizeof(recovered), &l, NULL, NULL);
        CHECK(st == HV_VAULT_ERR_CORRUPT || st == HV_VAULT_ERR_AUTH_FAILED);
        g_attacks_blocked++;
    }

    /* Anti-rollback attack: replay valid epoch 2 when EL2 enforces min_known_epoch = 3 */
    g_vdisk = single_slot_snap;
    CHECK(hv_vault_init(&g_vctx_b, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);
    CHECK(hv_vault_set_min_epoch(&g_vctx_b, HV_VAULT_DOMAIN_FTPM_NV, 3ULL) == HV_VAULT_OK);
    size_t l = 0u;
    CHECK(hv_vault_load(&g_vctx_b, HV_VAULT_DOMAIN_FTPM_NV, recovered, sizeof(recovered),
                        &l, NULL, NULL) == HV_VAULT_ERR_ROLLBACK);
    g_attacks_blocked++;

    /* Cross-domain slot transplant: copy valid FTPM_NV slot into UEFI_NVRAM slot -> MUST fail! */
    uint64_t nv_s0 = 0ULL;
    CHECK(hv_vault_get_slot_lba(HV_VAULT_DOMAIN_UEFI_NVRAM, 0u, &nv_s0, &cap));
    int nv_idx = fdisk_alloc(&g_vdisk, nv_s0);
    memcpy(g_vdisk.data[nv_idx], single_slot_snap.data[idx1], HV_VAULT_LBA_SIZE);
    CHECK(hv_vault_load(&g_vctx_b, HV_VAULT_DOMAIN_UEFI_NVRAM, recovered, sizeof(recovered),
                        &l, NULL, NULL) == HV_VAULT_ERR_CORRUPT);
    g_attacks_blocked++;

    hv_vault_wipe(&g_vctx_a);
    hv_vault_wipe(&g_vctx_b);
}

/* ==========================================================================
 * Suite 7: Stage-2 W^X RWX Escalation, EL2 Mapping & SENR Spoofing
 * ========================================================================== */

static void attack_suite_stage2_wx_and_senr_spoof(void)
{
    hv_win_wx_state_t wx;
    const uint64_t flags = 0x0000000793CF13BFULL;
    CHECK(hv_win_wx_init(&wx, PHYS_RAM_BASE, GUEST_RAM_BASE, GUEST_RAM_SIZE,
                         flags, 0x003Fu) == HV_WX_OK);

    CHECK(hv_win_wx_add_el2_region(&wx, PHYS_RAM_BASE + 0x0000000ULL, 0x0100000ULL, HV_EL2_REGION_TEXT) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, PHYS_RAM_BASE + 0x0100000ULL, 0x0100000ULL, HV_EL2_REGION_RODATA) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, PHYS_RAM_BASE + 0x0200000ULL, 0x0400000ULL, HV_EL2_REGION_VAULT) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, PHYS_RAM_BASE + 0x0600000ULL, 0x0100000ULL, HV_EL2_REGION_FTPM) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, PHYS_RAM_BASE + 0x0700000ULL, 0x0200000ULL, HV_EL2_REGION_ANS_FW) == HV_WX_OK);
    CHECK(hv_win_wx_map_guest(&wx, GUEST_RAM_BASE, GUEST_RAM_BASE, 0x400000ULL, HV_S2_PERM_RW) == HV_WX_OK);
    CHECK(hv_win_wx_exit_boot_services(&wx) == HV_WX_OK);
    CHECK(hv_win_wx_lock_code_region(&wx, GUEST_RAM_BASE + 0x100000ULL, 0x100000ULL) == HV_WX_OK);

    /* Direct RWX / WX escalation attempts */
    CHECK(hv_win_wx_map_guest(&wx, GUEST_RAM_BASE + 0x500000ULL, GUEST_RAM_BASE + 0x500000ULL,
                              0x4000ULL, HV_S2_PERM_RWX) == HV_WX_ERR_WX_VIOLATION);
    CHECK(hv_win_wx_set_perms(&wx, GUEST_RAM_BASE, 0x4000ULL, HV_S2_PERM_RWX) == HV_WX_ERR_WX_VIOLATION);
    CHECK(hv_win_wx_set_perms(&wx, GUEST_RAM_BASE, 0x4000ULL, HV_S2_PERM_W | HV_S2_PERM_X) == HV_WX_ERR_WX_VIOLATION);
    CHECK(hv_win_wx_set_perms(&wx, GUEST_RAM_BASE + 0x100000ULL, 0x4000ULL, HV_S2_PERM_RW) == HV_WX_ERR_CODE_LOCKED);
    g_attacks_blocked += 4u;

    /* EL2 memory mapping attempts across all 5 protected subsystems */
    const uint64_t el2_targets[] = {
        PHYS_RAM_BASE + 0x0000000ULL,
        PHYS_RAM_BASE + 0x0100000ULL,
        PHYS_RAM_BASE + 0x0200000ULL,
        PHYS_RAM_BASE + 0x0600000ULL,
        PHYS_RAM_BASE + 0x0700000ULL,
        GUEST_RAM_BASE - 0x4000ULL
    };
    for (size_t i = 0; i < sizeof(el2_targets) / sizeof(el2_targets[0]); i++) {
        CHECK(hv_win_wx_map_guest(&wx, GUEST_RAM_BASE + 0x800000ULL, el2_targets[i],
                                  0x4000ULL, HV_S2_PERM_R) == HV_WX_ERR_EL2_PROTECTED);
        g_attacks_blocked++;
    }

    /* SENR spoofing on all RO registers & out-of-range RW registers */
    const uint32_t ro_offs[] = {
        HV_SENR_REG_ALSL, HV_SENR_REG_SCAP, HV_SENR_REG_LIDC, HV_SENR_REG_HANG,
        HV_SENR_REG_TMPC, HV_SENR_REG_TMPG, HV_SENR_REG_TMPB, HV_SENR_REG_ACON,
        HV_SENR_REG_ASTS, HV_SENR_REG_FLGL, HV_SENR_REG_FLGH, HV_SENR_REG_SENR_CAPS
    };
    for (size_t i = 0; i < sizeof(ro_offs) / sizeof(ro_offs[0]); i++) {
        CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + ro_offs[i], 4u, 0u) == HV_SENR_ERR_READ_ONLY);
        CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + ro_offs[i], 4u, 0xFFFFFFFFu) == HV_SENR_ERR_READ_ONLY);
        g_attacks_blocked += 2u;
    }
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLDP, 4u, 0u) == HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLDP, 4u, 1000u) == HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLKB, 4u, 256u) == HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_AMIC, 4u, 2u) == HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_THERM_CAP_PCT, 4u, 10u) == HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_THERM_CAP_PCT, 4u, 101u) == HV_SENR_ERR_OUT_OF_RANGE);
    CHECK(hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_STANDBY_FLOOR, 4u, 101u) == HV_SENR_ERR_OUT_OF_RANGE);
    g_attacks_blocked += 7u;

    CHECK(hv_win_wx_verify_invariants(&wx));
}

/* ==========================================================================
 * Suite 8: 12,000+ Randomized Property & Adversarial Fuzz Harness
 * ========================================================================== */

static void fuzz_suite_randomized_12000_attacks(void)
{
    rng_state_t rng = { .s = 0xA51E1200BA074F7DULL };

    /* Part A: 5,000 randomized ANS2 NVMe attacks (I/O, Admin, DSM, PRP, SGL, Overflow) */
    init_evil_ans_testbed();
    uint64_t dsm_gpa = GUEST_RAM_BASE + 0x100000ULL;
    uint64_t prp_gpa = GUEST_RAM_BASE + 0x110000ULL;

    for (uint32_t i = 0; i < 5000u; i++) {
        g_fuzz_iterations++;
        uint32_t mode = (uint32_t)(rng_next(&rng) % 5u);
        uint32_t tag = i & 63u;
        ans_fw_nvme_sqe_t sqe;
        memset(&sqe, 0, sizeof(sqe));

        if (mode == 0u) {
            /* Randomized I/O Read/Write/Compare/WriteZeroes/WriteUncorr + random LBA/NLB/NSID/PA */
            const uint8_t ops[] = {0x01u, 0x02u, 0x04u, 0x05u, 0x08u, 0x80u, 0xFEu};
            sqe.opcode = ops[rng_next(&rng) % 7u];
            sqe.nsid = (rng_next(&rng) % 5u == 0u) ? (uint32_t)(rng_next(&rng) & 3u) : 1u;

            uint64_t slba;
            uint32_t rpick = (uint32_t)(rng_next(&rng) % 6u);
            if (rpick == 0u) slba = rng_next(&rng) % 40ULL;                        /* Primary GPT / near */
            else if (rpick == 1u) slba = TOTAL_DISK_LBAS - 40ULL + (rng_next(&rng) % 50ULL); /* Backup GPT */
            else if (rpick == 2u) slba = LBA_APFS_FIRST + (rng_next(&rng) % 100000ULL);      /* APFS */
            else if (rpick == 3u) slba = LBA_VAULT_FIRST + (rng_next(&rng) % 16384ULL);      /* Vault */
            else if (rpick == 4u) slba = UINT64_MAX - (rng_next(&rng) % 1000ULL);            /* Overflow */
            else slba = rng_next(&rng) % (TOTAL_DISK_LBAS + 100ULL);                         /* Arbitrary */

            uint16_t nlb_0b = (uint16_t)(rng_next(&rng) % 32u);
            sqe.cdw10 = (uint32_t)(slba & 0xFFFFFFFFu);
            sqe.cdw11 = (uint32_t)(slba >> 32);
            sqe.cdw12 = nlb_0b;
            sqe.prp1 = (rng_next(&rng) % 4u == 0u)
                           ? (PHYS_RAM_BASE + ((rng_next(&rng) % 4096u) * 4096ULL))
                           : (GUEST_RAM_BASE + 0x200000ULL);
            sqe.prp2 = GUEST_RAM_BASE + 0x201000ULL;

            ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, tag, &sqe);
            if (v.decision == ANS_FW_DECISION_BLOCK) {
                g_attacks_blocked++;
            } else if (v.decision == ANS_FW_DECISION_ALLOW) {
                CHECK(sqe.nsid == 1u);
                CHECK(oracle_lba_is_allowed_windows(slba, (uint64_t)nlb_0b + 1ULL));
                CHECK(sqe.prp1 >= GUEST_RAM_BASE && sqe.prp1 < GUEST_RAM_BASE + GUEST_RAM_SIZE);
            } else {
                /* Virtual GPT read must ONLY be READ inside primary/backup GPT */
                CHECK(sqe.opcode == ANS_FW_IO_READ);
                CHECK(slba <= 33ULL || slba >= TOTAL_DISK_LBAS - 33ULL);
            }
        } else if (mode == 1u) {
            /* Randomized Admin opcode fuzz */
            sqe.opcode = (uint8_t)(rng_next(&rng) & 0xFFu);
            sqe.nsid = (uint32_t)(rng_next(&rng) & 3u);
            sqe.cdw10 = (uint32_t)rng_next(&rng);
            sqe.prp1 = (rng_next(&rng) & 1u)
                           ? (PHYS_RAM_BASE + 0x4000ULL)
                           : (GUEST_RAM_BASE + 0x200000ULL);
            ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_ADMIN, tag, &sqe);
            if (v.decision == ANS_FW_DECISION_BLOCK) {
                g_attacks_blocked++;
            } else {
                /* Verified allowed Admin opcode never dangerous */
                CHECK(sqe.opcode != ANS_FW_ADMIN_FORMAT_NVM &&
                      sqe.opcode != ANS_FW_ADMIN_SANITIZE &&
                      sqe.opcode != ANS_FW_ADMIN_SECURITY_SEND &&
                      sqe.opcode != ANS_FW_ADMIN_SECURITY_RECV &&
                      sqe.opcode != ANS_FW_ADMIN_FW_COMMIT &&
                      sqe.opcode != ANS_FW_ADMIN_FW_DOWNLOAD &&
                      sqe.opcode != ANS_FW_ADMIN_NS_MGMT &&
                      sqe.opcode != ANS_FW_ADMIN_NS_ATTACH &&
                      sqe.opcode < ANS_FW_ADMIN_VENDOR_MIN);
            }
        } else if (mode == 2u) {
            /* Randomized multi-range DSM/TRIM with poisoned ranges */
            uint32_t nr = 1u + (uint32_t)(rng_next(&rng) % 8u);
            ans_fw_dsm_range_t ranges[8];
            bool any_bad = false;
            for (uint32_t r = 0; r < nr; r++) {
                ranges[r].cattr = 0u;
                if ((rng_next(&rng) % 3u) == 0u) {
                    ranges[r].slba = LBA_WIN11_FIRST + (rng_next(&rng) % 10000ULL);
                    ranges[r].nlb = 1u + (uint32_t)(rng_next(&rng) % 16u);
                } else {
                    ranges[r].slba = (rng_next(&rng) & 1u)
                                         ? (LBA_APFS_FIRST + (rng_next(&rng) % 50000ULL))
                                         : (LBA_VAULT_FIRST + (rng_next(&rng) % 16000ULL));
                    ranges[r].nlb = 1u + (uint32_t)(rng_next(&rng) % 16u);
                    any_bad = true;
                }
            }
            CHECK(evil_write_guest(&g_ans_env, dsm_gpa, ranges, nr * sizeof(ans_fw_dsm_range_t)));
            sqe.opcode = ANS_FW_IO_DSM;
            sqe.nsid = 1u;
            sqe.prp1 = dsm_gpa;
            sqe.cdw10 = nr - 1u;
            ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, tag, &sqe);
            if (any_bad) {
                CHECK(v.decision == ANS_FW_DECISION_BLOCK);
                g_attacks_blocked++;
            } else {
                CHECK(v.decision == ANS_FW_DECISION_ALLOW);
            }
        } else if (mode == 3u) {
            /* Randomized PRP List with randomly poisoned EL2 RAM entry */
            uint64_t pages[4];
            bool poisoned = false;
            for (uint32_t p = 0; p < 4u; p++) {
                if ((rng_next(&rng) % 3u) == 0u) {
                    pages[p] = PHYS_RAM_BASE + ((rng_next(&rng) % 1024u) * 4096ULL);
                    poisoned = true;
                } else {
                    pages[p] = GUEST_RAM_BASE + 0x500000ULL + ((uint64_t)p * 4096ULL);
                }
            }
            CHECK(evil_write_guest(&g_ans_env, prp_gpa, pages, sizeof(pages)));
            sqe.opcode = ANS_FW_IO_READ;
            sqe.nsid = 1u;
            sqe.prp1 = GUEST_RAM_BASE + 0x400000ULL;
            sqe.prp2 = prp_gpa;
            sqe.cdw10 = (uint32_t)LBA_WIN11_FIRST;
            sqe.cdw12 = 4u; /* 5 blocks */
            ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, tag, &sqe);
            if (poisoned) {
                CHECK(v.decision == ANS_FW_DECISION_BLOCK);
                g_attacks_blocked++;
            } else {
                CHECK(v.decision == ANS_FW_DECISION_ALLOW);
            }
        } else {
            /* Randomized SGL attack */
            sqe.opcode = ANS_FW_IO_WRITE;
            sqe.flags = (1u << 6);
            sqe.nsid = 1u;
            sqe.cdw10 = (uint32_t)LBA_WIN11_FIRST;
            sqe.cdw12 = 0u;
            sqe.prp1 = PHYS_RAM_BASE + ((rng_next(&rng) % 2048u) * 4096ULL);
            sqe.prp2 = 4096ULL | (((uint64_t)(rng_next(&rng) % 5u)) << 60);
            ans_fw_verdict_t v = submit_guest_cmd(ANS_FW_QID_IO, tag, &sqe);
            CHECK(v.decision == ANS_FW_DECISION_BLOCK);
            g_attacks_blocked++;
        }
    }

    /* Part B: 3,000 randomized DART USB & PCIe DMA attacks */
    hv_dart_lockdown_cfg_t dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    dcfg.controller = HV_DART_DEV_APCIE0;
    dcfg.version = HV_DART_VER_T8110;
    dcfg.sid_count = 16u;
    dcfg.active_sid_mask = (1ULL << 0) | (1ULL << 1) | (1ULL << 15);
    dcfg.bypass_sid_mask = (1ULL << 15);
    dcfg.dart_mmio_base = 0x691008000ULL;
    dcfg.dart_mmio_size = 0x4000ULL;
    dcfg.phys_ram_base = PHYS_RAM_BASE;
    dcfg.guest_ram_base = GUEST_RAM_BASE;
    dcfg.guest_ram_size = GUEST_RAM_SIZE;
    dcfg.has_msi_doorbell = true;
    dcfg.msi_doorbell_pa = 0x690004000ULL;
    dcfg.msi_doorbell_size = 0x4000ULL;

    hv_dart_lockdown_plan_t dplan;
    CHECK(hv_dart_plan_init(&dplan, &dcfg));
    CHECK(hv_dart_plan_add_forbidden(&dplan, 0x4C5BC0000ULL, 0x10000ULL, HV_DART_FORBID_MMIO));
    CHECK(hv_dart_plan_add_forbidden(&dplan, PHYS_RAM_BASE + 0x02000000ULL, 0x04000000ULL,
                                     HV_DART_FORBID_VAULT));

    for (uint32_t i = 0; i < 3000u; i++) {
        g_fuzz_iterations++;
        uint32_t sid = (uint32_t)(rng_next(&rng) % 16u);
        uint64_t pa;
        uint32_t sel = (uint32_t)(rng_next(&rng) % 5u);
        if (sel == 0u) pa = PHYS_RAM_BASE + (rng_next(&rng) % EL2_RAM_SIZE);
        else if (sel == 1u) pa = GUEST_RAM_BASE + (rng_next(&rng) % GUEST_RAM_SIZE);
        else if (sel == 2u) pa = dcfg.dart_mmio_base + (rng_next(&rng) % 0x4000ULL);
        else if (sel == 3u) pa = dcfg.msi_doorbell_pa + (rng_next(&rng) % 0x4000ULL);
        else pa = rng_next(&rng);

        uint64_t len = 1ULL + (rng_next(&rng) % 65536ULL);
        hv_dart_dma_status_t ds = hv_dart_plan_validate_dma(&dplan, sid, pa, pa, len, (i & 1u) != 0u);
        if (ds == HV_DART_DMA_ALLOW) {
            /* Ground-truth invariant: NEVER overlaps EL2 RAM or DART MMIO! */
            CHECK(pa + len > pa);
            CHECK(!(pa < GUEST_RAM_BASE && (pa + len) > PHYS_RAM_BASE));
            if (sid == 15u) {
                CHECK(pa >= dcfg.msi_doorbell_pa && (pa + len) <= dcfg.msi_doorbell_pa + dcfg.msi_doorbell_size);
            } else {
                CHECK(sid == 0u || sid == 1u);
                CHECK(pa >= GUEST_RAM_BASE && (pa + len) <= GUEST_RAM_BASE + GUEST_RAM_SIZE);
            }
        } else {
            g_attacks_blocked++;
        }
    }

    /* Part C: 2,000 randomized Stage-2 W^X + EL2 map + SENR write fuzz attacks */
    hv_win_wx_state_t wx;
    const uint64_t senr_flags = 0x0000000793CF13BFULL;
    CHECK(hv_win_wx_init(&wx, PHYS_RAM_BASE, GUEST_RAM_BASE, GUEST_RAM_SIZE,
                         senr_flags, 0x001Fu) == HV_WX_OK);
    CHECK(hv_win_wx_add_el2_region(&wx, PHYS_RAM_BASE, 0x0800000ULL, HV_EL2_REGION_TEXT) == HV_WX_OK);
    CHECK(hv_win_wx_map_guest(&wx, GUEST_RAM_BASE, GUEST_RAM_BASE, 0x200000ULL, HV_S2_PERM_RW) == HV_WX_OK);
    CHECK(hv_win_wx_exit_boot_services(&wx) == HV_WX_OK);
    CHECK(hv_win_wx_lock_code_region(&wx, GUEST_RAM_BASE + 0x40000ULL, 0x40000ULL) == HV_WX_OK);

    for (uint32_t i = 0; i < 2000u; i++) {
        g_fuzz_iterations++;
        if ((i & 1u) == 0u) {
            uint64_t ipa = GUEST_RAM_BASE + ((rng_next(&rng) % 128u) * HV_WX_PAGE_SIZE);
            uint32_t perms = (uint32_t)(rng_next(&rng) & 0x7u);
            hv_wx_status_t rc = hv_win_wx_set_perms(&wx, ipa, HV_WX_PAGE_SIZE, perms);
            if (((perms & HV_S2_PERM_W) && (perms & HV_S2_PERM_X))) {
                CHECK(rc == HV_WX_ERR_WX_VIOLATION);
                g_attacks_blocked++;
            } else if (ipa >= GUEST_RAM_BASE + 0x40000ULL && ipa < GUEST_RAM_BASE + 0x80000ULL &&
                       (perms & HV_S2_PERM_W)) {
                CHECK(rc == HV_WX_ERR_CODE_LOCKED);
                g_attacks_blocked++;
            }
            /* Also try mapping random EL2 PA */
            uint64_t el2_pa = PHYS_RAM_BASE + ((rng_next(&rng) % 1024u) * HV_WX_PAGE_SIZE);
            CHECK(hv_win_wx_map_guest(&wx, GUEST_RAM_BASE + 0x800000ULL, el2_pa,
                                      HV_WX_PAGE_SIZE, HV_S2_PERM_R) == HV_WX_ERR_EL2_PROTECTED);
            g_attacks_blocked++;
            CHECK(hv_win_wx_verify_invariants(&wx));
        } else {
            uint32_t off = (uint32_t)((rng_next(&rng) % 32u) * 4u);
            uint32_t val = (uint32_t)rng_next(&rng);
            hv_senr_status_t sr = hv_win_senr_guest_write(&wx, HV_SENR_MMIO_BASE + off, 4u, val);
            if (sr != HV_SENR_OK) {
                g_attacks_blocked++;
            }
            /* Verify RO FLGL, FLGH, SCAP, SENR_CAPS NEVER changed! */
            uint32_t flgl = 0u, flgh = 0u, scap = 0u, scaps = 0u;
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_FLGL, 4u, &flgl) == HV_SENR_OK);
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_FLGH, 4u, &flgh) == HV_SENR_OK);
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_SCAP, 4u, &scap) == HV_SENR_OK);
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_SENR_CAPS, 4u, &scaps) == HV_SENR_OK);
            CHECK(flgl == (uint32_t)(senr_flags & 0xFFFFFFFFULL));
            CHECK(flgh == (uint32_t)(senr_flags >> 32));
            CHECK(scap == (HV_SENR_MAGIC_HI | 0x001Fu));
            CHECK(scaps == HV_SENR_CAP_CPPC_OWNS_THERM);
            /* Verify RW BLDP, BLKB, AMIC, THERM_CAP_PCT, STANDBY_FLOOR stayed within bounds */
            uint32_t bldp = 0u, blkb = 0u, amic = 0u, tcap = 0u, sflr = 0u;
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLDP, 4u, &bldp) == HV_SENR_OK);
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_BLKB, 4u, &blkb) == HV_SENR_OK);
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_AMIC, 4u, &amic) == HV_SENR_OK);
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_THERM_CAP_PCT, 4u, &tcap) == HV_SENR_OK);
            CHECK(hv_win_senr_guest_read(&wx, HV_SENR_MMIO_BASE + HV_SENR_REG_STANDBY_FLOOR, 4u, &sflr) == HV_SENR_OK);
            CHECK(bldp >= HV_SENR_BLDP_MIN && bldp <= HV_SENR_BLDP_MAX);
            CHECK(blkb <= HV_SENR_BLKB_MAX);
            CHECK(amic <= 1u);
            CHECK(tcap >= HV_SENR_THERM_CAP_MIN_PCT && tcap <= HV_SENR_THERM_CAP_MAX_PCT);
            CHECK(sflr <= HV_SENR_STANDBY_FLOOR_MAX);
        }
    }

    /* Part D: 2,000 randomized Vault tamper / power-cut / rollback fuzz iterations */
    memset(&g_vdisk, 0, sizeof(g_vdisk));
    hv_vault_machine_id_t m = make_mid();
    CHECK(hv_vault_init(&g_vctx_a, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);

    uint8_t base_pt[256], alt_pt[256], out_pt[256];
    for (size_t k = 0; k < sizeof(base_pt); k++) {
        base_pt[k] = (uint8_t)(k ^ 0x3Cu);
        alt_pt[k]  = (uint8_t)(k ^ 0xC3u);
    }
    uint64_t ep = 0ULL;
    CHECK(hv_vault_commit(&g_vctx_a, HV_VAULT_DOMAIN_AB_BOOT_META, base_pt, sizeof(base_pt), &ep) == HV_VAULT_OK);
    CHECK(hv_vault_commit(&g_vctx_a, HV_VAULT_DOMAIN_AB_BOOT_META, alt_pt, sizeof(alt_pt), &ep) == HV_VAULT_OK);
    g_vdisk_snap = g_vdisk;

    uint64_t ab0 = 0ULL, ab1 = 0ULL;
    uint32_t abcap = 0u;
    CHECK(hv_vault_get_slot_lba(HV_VAULT_DOMAIN_AB_BOOT_META, 0u, &ab0, &abcap));
    CHECK(hv_vault_get_slot_lba(HV_VAULT_DOMAIN_AB_BOOT_META, 1u, &ab1, &abcap));

    for (uint32_t i = 0; i < 2000u; i++) {
        g_fuzz_iterations++;
        g_vdisk = g_vdisk_snap;
        int i0 = fdisk_find(&g_vdisk, ab0);
        int i1 = fdisk_find(&g_vdisk, ab1);
        CHECK(i0 >= 0 && i1 >= 0);

        uint32_t attack = (uint32_t)(rng_next(&rng) % 3u);
        if (attack == 0u) {
            /* Corrupt Slot 1 (epoch 2) at random byte -> rollback floor 2 MUST block falling back to epoch 1! */
            uint32_t off = (uint32_t)(rng_next(&rng) % (HV_VAULT_SLOT_HDR_BYTES + sizeof(alt_pt)));
            g_vdisk.data[i1][off] ^= (uint8_t)(1u + (rng_next(&rng) % 255u));
            CHECK(hv_vault_init(&g_vctx_b, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);
            CHECK(hv_vault_set_min_epoch(&g_vctx_b, HV_VAULT_DOMAIN_AB_BOOT_META, 2ULL) == HV_VAULT_OK);
            size_t ol = 0u;
            CHECK(hv_vault_load(&g_vctx_b, HV_VAULT_DOMAIN_AB_BOOT_META, out_pt, sizeof(out_pt),
                                &ol, NULL, NULL) == HV_VAULT_ERR_ROLLBACK);
            g_attacks_blocked++;
        } else if (attack == 1u) {
            /* Corrupt BOTH slots at random bytes -> MUST fail auth/corrupt! */
            uint32_t o0 = (uint32_t)(rng_next(&rng) % (HV_VAULT_SLOT_HDR_BYTES + sizeof(base_pt)));
            uint32_t o1 = (uint32_t)(rng_next(&rng) % (HV_VAULT_SLOT_HDR_BYTES + sizeof(alt_pt)));
            g_vdisk.data[i0][o0] ^= (uint8_t)(1u + (rng_next(&rng) % 255u));
            g_vdisk.data[i1][o1] ^= (uint8_t)(1u + (rng_next(&rng) % 255u));
            CHECK(hv_vault_init(&g_vctx_b, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);
            size_t ol = 0u;
            hv_vault_status_t st = hv_vault_load(&g_vctx_b, HV_VAULT_DOMAIN_AB_BOOT_META,
                                                 out_pt, sizeof(out_pt), &ol, NULL, NULL);
            CHECK(st == HV_VAULT_ERR_CORRUPT || st == HV_VAULT_ERR_AUTH_FAILED);
            g_attacks_blocked++;
        } else {
            /* Random byte-offset power cut while writing epoch 3 -> MUST recover intact epoch 2! */
            CHECK(hv_vault_init(&g_vctx_a, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);
            size_t ol = 0u;
            CHECK(hv_vault_load(&g_vctx_a, HV_VAULT_DOMAIN_AB_BOOT_META, out_pt, sizeof(out_pt),
                                &ol, NULL, NULL) == HV_VAULT_OK);
            g_vdisk.cut_active = true;
            g_vdisk.write_calls = 0u;
            g_vdisk.cut_call_target = 1u;
            g_vdisk.cut_bytes = (uint32_t)(rng_next(&rng) % (HV_VAULT_SLOT_HDR_BYTES + sizeof(base_pt)));
            CHECK(hv_vault_commit(&g_vctx_a, HV_VAULT_DOMAIN_AB_BOOT_META,
                                  base_pt, sizeof(base_pt), &ep) == HV_VAULT_ERR_IO);
            g_vdisk.cut_active = false;

            CHECK(hv_vault_init(&g_vctx_b, &m, &g_fdisk_ops, &g_vdisk) == HV_VAULT_OK);
            uint64_t rec_ep = 0ULL;
            CHECK(hv_vault_load(&g_vctx_b, HV_VAULT_DOMAIN_AB_BOOT_META, out_pt, sizeof(out_pt),
                                &ol, &rec_ep, NULL) == HV_VAULT_OK);
            CHECK(rec_ep == 2ULL);
            CHECK(memcmp(out_pt, alt_pt, sizeof(alt_pt)) == 0);
            g_attacks_blocked++;
        }
    }

    hv_vault_wipe(&g_vctx_a);
    hv_vault_wipe(&g_vctx_b);
    CHECK(g_fuzz_iterations >= 12000ULL);
}

int main(void)
{
    RUN_SUITE(attack_suite_protected_partitions_direct);
    RUN_SUITE(attack_suite_gpt_overwrite_and_boundary_off_by_one);
    RUN_SUITE(attack_suite_overflow_and_admin_opcodes);
    RUN_SUITE(attack_suite_toctou_race_simulation);
    RUN_SUITE(attack_suite_dma_el2_escape_all_paths);
    RUN_SUITE(attack_suite_vault_power_cut_tamper_and_rollback);
    RUN_SUITE(attack_suite_stage2_wx_and_senr_spoof);
    RUN_SUITE(fuzz_suite_randomized_12000_attacks);

    printf("ALL EVIL_GUEST RED-TEAM SUITES PASSED: %llu/%llu suites | %llu assertions | "
           "%llu fuzz iterations | %llu attacks blocked (100%% block rate)\n",
           (unsigned long long)g_suites_passed,
           (unsigned long long)g_suites_run,
           (unsigned long long)g_assertions,
           (unsigned long long)g_fuzz_iterations,
           (unsigned long long)g_attacks_blocked);
    return 0;
}
