/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * hv_win_ans_firewall.h - Wave 12 Phase 1 TOCTOU-Safe Apple ANS2 EL2 LBA-Firewall,
 * Shadow Queue / Shadow DSM Engine, SART Guest-RAM Clamp Planner & 3-Page MMIO Trap.
 *
 * Freestanding C11: zero libc/heap/FPU dependencies, drop-in ready for
 * m1n1-m4-wt-dcp/src/hv/.
 */

#ifndef HV_WIN_ANS_FIREWALL_H_
#define HV_WIN_ANS_FIREWALL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Canonical ABI Constants (specs/platform_abi.json)
 * ========================================================================== */

#define ANS_FW_LBA_SIZE_4K             4096u
#define ANS_FW_LBA_SIZE_512            512u
#define ANS_FW_GPT_META_LBAS           34ULL  /* Primary LBA 0..33, Backup total-33..total-1 */
#define ANS_FW_GPT_MAX_ENTRIES         128u
#define ANS_FW_GPT_ENTRY_SIZE          128u
#define ANS_FW_GPT_HEADER_SIZE         92u
#define ANS_FW_GPT_SIGNATURE           0x5452415020494645ULL /* "EFI PART" */
#define ANS_FW_GPT_REVISION_1_0        0x00010000u

#define ANS_FW_VAULT_PARTITION_BYTES   (64ULL * 1024ULL * 1024ULL) /* 64 MiB */
#define ANS_FW_VAULT_MAGIC_STR         "ASIVAULT"

#define ANS_FW_MAX_ALLOWED_RANGES      16u
#define ANS_FW_MAX_PROTECTED_RANGES    32u
#define ANS_FW_MAX_EXTRA_ALLOW_RULES   8u

/* Queue geometry (matches Apple ANS2 Linear SQ & NVMMU hardware) */
#define ANS_FW_NUM_QUEUES              2u     /* 0 = Admin, 1 = I/O */
#define ANS_FW_QID_ADMIN               0u
#define ANS_FW_QID_IO                  1u
#define ANS_FW_QUEUE_DEPTH             64u
#define ANS_FW_PRP_PAGE_SIZE           4096u
#define ANS_FW_PRP_PAGE_MASK           (ANS_FW_PRP_PAGE_SIZE - 1ULL)
#define ANS_FW_PRP_MAX_ENTRIES         512u   /* 4096 / 8 */
#define ANS_FW_DSM_MAX_RANGES          256u   /* 256 * 16 = 4096 */
#define ANS_FW_STAGE2_PAGE_SIZE        16384ULL
#define ANS_FW_STAGE2_PAGE_MASK        (ANS_FW_STAGE2_PAGE_SIZE - 1ULL)

/* NVMe namespace & opcodes */
#define ANS_FW_NVME_USER_NSID          1u

/* NVMe Admin Opcodes */
#define ANS_FW_ADMIN_DELETE_SQ         0x00u
#define ANS_FW_ADMIN_CREATE_SQ         0x01u
#define ANS_FW_ADMIN_GET_LOG_PAGE      0x02u
#define ANS_FW_ADMIN_DELETE_CQ         0x04u
#define ANS_FW_ADMIN_CREATE_CQ         0x05u
#define ANS_FW_ADMIN_IDENTIFY          0x06u
#define ANS_FW_ADMIN_ABORT             0x08u
#define ANS_FW_ADMIN_SET_FEATURES      0x09u
#define ANS_FW_ADMIN_GET_FEATURES      0x0Au
#define ANS_FW_ADMIN_ASYNC_EVENT       0x0Cu
#define ANS_FW_ADMIN_NS_MGMT           0x0Du  /* BLOCKED */
#define ANS_FW_ADMIN_FW_COMMIT         0x10u  /* BLOCKED */
#define ANS_FW_ADMIN_FW_DOWNLOAD       0x11u  /* BLOCKED */
#define ANS_FW_ADMIN_DEV_SELFTEST      0x14u  /* BLOCKED */
#define ANS_FW_ADMIN_NS_ATTACH         0x15u  /* BLOCKED */
#define ANS_FW_ADMIN_KEEP_ALIVE        0x18u
#define ANS_FW_ADMIN_FORMAT_NVM        0x80u  /* BLOCKED */
#define ANS_FW_ADMIN_SECURITY_SEND     0x81u  /* BLOCKED */
#define ANS_FW_ADMIN_SECURITY_RECV     0x82u  /* BLOCKED */
#define ANS_FW_ADMIN_SANITIZE          0x84u  /* BLOCKED */
#define ANS_FW_ADMIN_VENDOR_MIN        0xC0u  /* BLOCKED (>= 0xC0) */

/* NVMe I/O Opcodes */
#define ANS_FW_IO_FLUSH                0x00u
#define ANS_FW_IO_WRITE                0x01u
#define ANS_FW_IO_READ                 0x02u
#define ANS_FW_IO_WRITE_UNCORR         0x04u
#define ANS_FW_IO_COMPARE              0x05u
#define ANS_FW_IO_WRITE_ZEROES         0x08u
#define ANS_FW_IO_DSM                  0x09u
#define ANS_FW_IO_VENDOR_MIN           0x80u

/* NVMe Generic / Command-Specific Status Codes (SC) */
#define ANS_FW_NVME_SC_SUCCESS         0x00u
#define ANS_FW_NVME_SC_INVALID_OPCODE  0x01u
#define ANS_FW_NVME_SC_INVALID_FIELD   0x02u
#define ANS_FW_NVME_SC_ACCESS_DENIED   0x81u

/* NVMe CQE Status Field helpers (status occupies bits [31:17] of CQE.tail) */
#define ANS_FW_NVME_SCT_GENERIC        0x0u
#define ANS_FW_NVME_SCT_CMD_SPEC       0x1u
#define ANS_FW_NVME_STATUS_DNR         (1u << 14)

/* ANS2 NVMe Trapped 16 KiB MMIO Page Offsets */
#define ANS_FW_MMIO_PAGE_CTRL          0x00000u /* [0x00000..0x03FFF] CAP/CC/CSTS/AQA/ASQ/ACQ/DB */
#define ANS_FW_MMIO_PAGE_DOORBELL      0x24000u /* [0x24000..0x27FFF] Linear SQ Ctrl + Doorbells */
#define ANS_FW_MMIO_PAGE_NVMMU         0x28000u /* [0x28000..0x2BFFF] NVMMU Base/Inval/Stat */
#define ANS_FW_MMIO_PAGE_SIZE          0x04000u /* 16 KiB */

/* Key ANS2 MMIO Register Offsets */
#define ANS_FW_REG_CAP                 0x00000u
#define ANS_FW_REG_INTMS               0x0000Cu
#define ANS_FW_REG_INTMC               0x00010u
#define ANS_FW_REG_CC                  0x00014u
#define ANS_FW_REG_CSTS                0x0001Cu
#define ANS_FW_REG_AQA                 0x00024u
#define ANS_FW_REG_ASQ                 0x00028u
#define ANS_FW_REG_ACQ                 0x00030u
#define ANS_FW_REG_DB_ACQ              0x01004u
#define ANS_FW_REG_DB_IOCQ             0x0100Cu
#define ANS_FW_REG_IOQ_CMDS            0x01200u
#define ANS_FW_REG_IOQ_CQES            0x01208u
#define ANS_FW_REG_MAX_PEND            0x01210u
#define ANS_FW_REG_BOOT_STATUS         0x01300u
#define ANS_FW_REG_UNKNOWN_CTRL        0x24008u
#define ANS_FW_REG_PRP_NULL_CHECK_BIT  (1u << 11)
#define ANS_FW_REG_LINEAR_SQ_CTRL      0x24908u
#define ANS_FW_REG_DB_LINEAR_ASQ       0x2490Cu
#define ANS_FW_REG_DB_LINEAR_IOSQ      0x24910u
#define ANS_FW_REG_NVMMU_NUM           0x28100u
#define ANS_FW_REG_NVMMU_ASQ_BASE      0x28108u
#define ANS_FW_REG_NVMMU_IOSQ_BASE     0x28110u
#define ANS_FW_REG_NVMMU_TCB_INVAL     0x28118u
#define ANS_FW_REG_NVMMU_TCB_STAT      0x28120u
#define ANS_FW_REG_NVMMU_TCB_STAT_ALT  0x29120u

/* SART constants (matching Apple SART v0/v2/v3/v4) */
#define ANS_FW_SART_MAX_ENTRIES        16u
#define ANS_FW_SART_PAGE_SHIFT         12u
#define ANS_FW_SART_PAGE_SIZE          4096ULL
#define ANS_FW_SART0_MAX_PAGES         ((1ULL << 19) - 1ULL)
#define ANS_FW_SART2_MAX_PAGES         ((1ULL << 24) - 1ULL)
#define ANS_FW_SART3_MAX_PAGES         ((1ULL << 30) - 1ULL)
#define ANS_FW_SART4_MAX_PAGES         ((1ULL << 30) - 1ULL)
#define ANS_FW_SART0_FLAGS_ALLOW       0x0Fu
#define ANS_FW_SART_FLAGS_ALLOW        0xFFu

/* NVMMU TCB DMA flags */
#define ANS_FW_DMA_NONE                0u
#define ANS_FW_DMA_FROM_DEVICE         1u
#define ANS_FW_DMA_TO_DEVICE           2u

/* ==========================================================================
 * Canonical GPT Type GUIDs (Little-Endian Raw GPT Wire Format)
 * ========================================================================== */

extern const uint8_t ANS_FW_GUID_ASIWIN_EL2_VAULT[16];
extern const uint8_t ANS_FW_GUID_APPLE_APFS[16];
extern const uint8_t ANS_FW_GUID_APPLE_APFS_ISC[16];
extern const uint8_t ANS_FW_GUID_APPLE_APFS_RECOVERY[16];
extern const uint8_t ANS_FW_GUID_APPLE_BOOT[16];
extern const uint8_t ANS_FW_GUID_APPLE_HFS[16];
extern const uint8_t ANS_FW_GUID_EFI_SYSTEM[16];
extern const uint8_t ANS_FW_GUID_MS_BASIC_DATA[16];
extern const uint8_t ANS_FW_GUID_MS_RESERVED[16];
extern const uint8_t ANS_FW_GUID_MS_RECOVERY[16];

/* ==========================================================================
 * NVMe & ANS2 Wire Structures (Compile-Time Size Verified)
 * ========================================================================== */

typedef struct ans_fw_nvme_sqe {
    uint8_t  opcode;
    uint8_t  flags;
    uint8_t  tag;
    uint8_t  rsvd;
    uint32_t nsid;
    uint32_t cdw2;
    uint32_t cdw3;
    uint64_t metadata;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} ans_fw_nvme_sqe_t;

typedef struct ans_fw_nvme_cqe {
    uint32_t result;
    uint32_t result_hi;
    uint32_t sq_head_id;
    uint32_t tail; /* [15:0] tag, [16] phase, [31:17] status */
} ans_fw_nvme_cqe_t;

typedef struct ans_fw_nvmmu_tcb {
    uint8_t  opcode;
    uint8_t  dma_flags;
    uint8_t  slot_id;
    uint8_t  unk0;
    uint32_t length;
    uint64_t unk1[2];
    uint64_t prp1;
    uint64_t prp2;
    uint64_t unk2[2];
    uint64_t aes_iv;
    uint64_t aes_unk[8];
} ans_fw_nvmmu_tcb_t;

typedef struct ans_fw_dsm_range {
    uint32_t cattr;
    uint32_t nlb;  /* 1-based logical block count */
    uint64_t slba;
} ans_fw_dsm_range_t;

typedef struct ans_fw_sgl_desc {
    uint64_t addr;
    uint32_t len;
    uint8_t  rsvd[3];
    uint8_t  type_sub; /* [7:4] SGL Descriptor Type, [3:0] Sub Type */
} ans_fw_sgl_desc_t;

_Static_assert(sizeof(ans_fw_nvme_sqe_t)  == 64u,  "ans_fw_nvme_sqe_t must be 64 bytes");
_Static_assert(sizeof(ans_fw_nvme_cqe_t)  == 16u,  "ans_fw_nvme_cqe_t must be 16 bytes");
_Static_assert(sizeof(ans_fw_nvmmu_tcb_t) == 128u, "ans_fw_nvmmu_tcb_t must be 128 bytes");
_Static_assert(sizeof(ans_fw_dsm_range_t) == 16u,  "ans_fw_dsm_range_t must be 16 bytes");
_Static_assert(sizeof(ans_fw_sgl_desc_t)  == 16u,  "ans_fw_sgl_desc_t must be 16 bytes");

/* ==========================================================================
 * GPT Policy & Virtualized Guest GPT View
 * ========================================================================== */

typedef enum ans_fw_part_kind {
    ANS_FW_PART_NONE         = 0,
    ANS_FW_PART_WINESP       = 1,
    ANS_FW_PART_WIN11        = 2,
    ANS_FW_PART_EXTRA_ALLOW  = 3,
    ANS_FW_PART_PROTECTED    = 4,
    ANS_FW_PART_VAULT        = 5
} ans_fw_part_kind_t;

typedef struct ans_fw_lba_range {
    uint64_t          first_lba;
    uint64_t          last_lba; /* inclusive */
    uint32_t          gpt_slot;
    ans_fw_part_kind_t kind;
    uint8_t           type_guid[16];
    uint8_t           unique_guid[16];
} ans_fw_lba_range_t;

typedef struct ans_fw_extra_allow_rule {
    bool    match_by_guid;
    uint8_t unique_guid[16];
    bool    match_by_name;
    char    name_ascii[36];
} ans_fw_extra_allow_rule_t;

typedef struct ans_fw_gpt_allow_config {
    bool                      has_win_esp_guid;
    uint8_t                   win_esp_unique_guid[16];
    bool                      has_win_esp_slot;
    uint32_t                  win_esp_slot;
    bool                      allow_winesp_by_name; /* UTF-16LE "WINESP" */
    bool                      has_win11_guid;
    uint8_t                   win11_unique_guid[16];
    bool                      allow_win11_by_name;  /* UTF-16LE "WIN11" */
    bool                      allow_ms_basic_and_esp_by_type; /* Allow EFI System, MS Basic Data, MSR, WinRE by Type GUID (never Apple/Vault!) */
    uint32_t                  extra_rule_count;
    ans_fw_extra_allow_rule_t extra_rules[ANS_FW_MAX_EXTRA_ALLOW_RULES];
} ans_fw_gpt_allow_config_t;

typedef struct ans_fw_policy {
    bool               sealed;
    uint32_t           lba_size;
    uint64_t           total_lbas;
    uint64_t           primary_gpt_end_lba;   /* inclusive, >= 33 */
    uint64_t           backup_gpt_start_lba;  /* inclusive, <= total_lbas - 33 */
    uint32_t           gpt_num_entries;
    uint32_t           gpt_entry_size;
    uint64_t           gpt_entries_lba;
    uint64_t           backup_entries_lba;

    uint32_t           allowed_count;
    ans_fw_lba_range_t allowed[ANS_FW_MAX_ALLOWED_RANGES];

    uint32_t           protected_count;
    ans_fw_lba_range_t protected_ranges[ANS_FW_MAX_PROTECTED_RANGES];

    bool               vault_found;
    uint64_t           vault_first_lba;
    uint64_t           vault_last_lba;

    /* Sanitized virtualized guest GPT view (macOS / Vault / unlisted zeroed) */
    uint8_t            virt_pmbr[ANS_FW_LBA_SIZE_4K];
    uint8_t            virt_primary_hdr[ANS_FW_LBA_SIZE_4K];
    uint8_t            virt_backup_hdr[ANS_FW_LBA_SIZE_4K];
    uint8_t            virt_entries[ANS_FW_GPT_MAX_ENTRIES * ANS_FW_GPT_ENTRY_SIZE];
} ans_fw_policy_t;

/* ==========================================================================
 * Firewall Decision, Audit Stats, Shadow Queue & MMIO Trap Structures
 * ========================================================================== */

typedef enum ans_fw_decision {
    ANS_FW_DECISION_ALLOW            = 0,
    ANS_FW_DECISION_VIRTUAL_GPT_READ = 1,
    ANS_FW_DECISION_BLOCK            = 2
} ans_fw_decision_t;

typedef enum ans_fw_block_reason {
    ANS_FW_REASON_NONE = 0,
    ANS_FW_REASON_UNSEALED_POLICY,
    ANS_FW_REASON_INVALID_QID_OR_TAG,
    ANS_FW_REASON_ADMIN_OPCODE_BLOCKED,
    ANS_FW_REASON_ADMIN_FEATURE_BLOCKED,
    ANS_FW_REASON_ADMIN_CNS_BLOCKED,
    ANS_FW_REASON_IO_OPCODE_BLOCKED,
    ANS_FW_REASON_INVALID_NSID,
    ANS_FW_REASON_LBA_OVERFLOW,
    ANS_FW_REASON_LBA_OUT_OF_DISK,
    ANS_FW_REASON_LBA_PROTECTED_OR_UNLISTED,
    ANS_FW_REASON_GPT_WRITE_DENIED,
    ANS_FW_REASON_GPT_CROSS_BOUNDARY,
    ANS_FW_REASON_DSM_INVALID_RANGE,
    ANS_FW_REASON_DMA_OUT_OF_GUEST_RAM,
    ANS_FW_REASON_DMA_MISALIGNED,
    ANS_FW_REASON_SGL_INVALID,
    ANS_FW_REASON_TCB_MISMATCH,
    ANS_FW_REASON_GUEST_MEM_FAULT
} ans_fw_block_reason_t;

typedef struct ans_fw_verdict {
    ans_fw_decision_t     decision;
    ans_fw_block_reason_t reason;
    uint8_t               nvme_sc;   /* NVMe Status Code (0x00, 0x02, 0x81) */
    uint8_t               nvme_sct;  /* Status Code Type */
} ans_fw_verdict_t;

typedef struct ans_fw_stats {
    uint64_t submitted_hw;
    uint64_t virtual_gpt_reads;
    uint64_t blocked_total;
    uint64_t blocked_admin;
    uint64_t blocked_lba;
    uint64_t blocked_gpt_write;
    uint64_t blocked_overflow;
    uint64_t blocked_dsm;
    uint64_t blocked_dma;
    uint64_t blocked_nsid;
    uint64_t blocked_tcb_mismatch;
} ans_fw_stats_t;

/*
 * Abstract memory & hardware callbacks so EL2 core stays 100% freestanding
 * and host tests can inject deterministic TOCTOU races & inspect shadow HW writes.
 */
typedef struct ans_fw_ops {
    /* Read/write guest physical memory (must validate guest PA before calling!) */
    bool (*read_guest_mem)(void *ctx, uint64_t gpa, void *dst, size_t len);
    bool (*write_guest_mem)(void *ctx, uint64_t gpa, const void *src, size_t len);

    /* Optional hook invoked right AFTER EL2 validates shadow copies & BEFORE HW emit
     * (enables deterministic TOCTOU verification in tests; NULL on production EL2). */
    void (*post_validate_hook)(void *ctx, uint32_t qid, uint32_t tag);

    /* Emit validated shadow SQE + shadow TCB + hardware doorbell */
    bool (*hw_emit_shadow)(void *ctx, uint32_t qid, uint32_t tag,
                           const ans_fw_nvme_sqe_t *shadow_sqe,
                           const ans_fw_nvmmu_tcb_t *shadow_tcb,
                           uint64_t shadow_dsm_pa,
                           const ans_fw_dsm_range_t *shadow_dsm,
                           uint32_t shadow_dsm_count,
                           uint64_t shadow_prp_list_pa,
                           const uint64_t *shadow_prp_list,
                           uint32_t shadow_prp_entries);

    /* Deliver synthesized NVMe CQE (blocked command error or virtual GPT read completion) */
    void (*emit_synth_cqe)(void *ctx, uint32_t qid, const ans_fw_nvme_cqe_t *cqe);

    /* Pass-through hardware MMIO access for safe non-doorbell registers */
    bool (*hw_mmio_read)(void *ctx, uint32_t off, uint32_t width, uint64_t *val);
    bool (*hw_mmio_write)(void *ctx, uint32_t off, uint32_t width, uint64_t val);
} ans_fw_ops_t;

typedef struct ans_fw_shadow_queue_addrs {
    uint64_t guest_sq_pa;
    uint64_t guest_cq_pa;
    uint64_t guest_tcb_pa;
    uint64_t shadow_sq_pa;
    uint64_t shadow_tcb_pa;
    uint64_t shadow_prp_base_pa; /* ANS_FW_QUEUE_DEPTH * 4096 bytes in EL2 RAM */
    uint64_t shadow_dsm_base_pa; /* ANS_FW_QUEUE_DEPTH * 4096 bytes in EL2 RAM */
    uint32_t pending_sq_lo;      /* Split 32-bit lo write latch for ASQ/IOQ_CMDS */
    uint32_t pending_cq_lo;      /* Split 32-bit lo write latch for ACQ/IOQ_CQES */
    uint32_t pending_tcb_lo;     /* Split 32-bit lo write latch for NVMMU_*_BASE */
    bool     has_pending_sq_lo;
    bool     has_pending_cq_lo;
    bool     has_pending_tcb_lo;
    uint8_t  cq_phase;
} ans_fw_shadow_queue_addrs_t;

#define ANS_FW_SHADOW_SQ_STRIDE        (ANS_FW_STAGE2_PAGE_SIZE / sizeof(ans_fw_nvme_sqe_t))  /* 256 (16 KiB) */
#define ANS_FW_SHADOW_TCB_STRIDE       (ANS_FW_STAGE2_PAGE_SIZE / sizeof(ans_fw_nvmmu_tcb_t)) /* 128 (16 KiB) */

typedef struct ans_fw_state {
    ans_fw_policy_t             policy;
    uint64_t                    phys_ram_base;
    uint64_t                    guest_ram_base;
    uint64_t                    guest_ram_size;
    uint64_t                    low_ram_base;
    uint64_t                    low_ram_size;

    ans_fw_shadow_queue_addrs_t q[ANS_FW_NUM_QUEUES];

    /* EL2-private 16 KiB-aligned shadow buffers (NEVER mapped into guest Stage-2!).
     * Each Admin/I/O SQ and NVMMU TCB queue sits on its own 16 KiB-aligned base
     * (ANS_QUEUE_ALIGN = 16384), matching Apple ANS2 silicon, m1n1/src/nvme.c & AppleAns.sys. */
    _Alignas(ANS_FW_STAGE2_PAGE_SIZE)
    ans_fw_nvme_sqe_t           shadow_sq[ANS_FW_NUM_QUEUES][ANS_FW_SHADOW_SQ_STRIDE];
    _Alignas(ANS_FW_STAGE2_PAGE_SIZE)
    ans_fw_nvmmu_tcb_t          shadow_tcb[ANS_FW_NUM_QUEUES][ANS_FW_SHADOW_TCB_STRIDE];
    _Alignas(ANS_FW_STAGE2_PAGE_SIZE)
    uint64_t                    shadow_prp_list[ANS_FW_NUM_QUEUES][ANS_FW_QUEUE_DEPTH][ANS_FW_PRP_MAX_ENTRIES];
    _Alignas(ANS_FW_STAGE2_PAGE_SIZE)
    ans_fw_dsm_range_t          shadow_dsm_buf[ANS_FW_QUEUE_DEPTH][ANS_FW_DSM_MAX_RANGES];

    /* Virtualized NVMe controller state for trapped MMIO */
    uint32_t                    ctrl_cc;
    uint32_t                    ctrl_aqa;
    uint32_t                    linear_sq_ctrl;

    ans_fw_stats_t              stats;
    bool                        hw_nvmmu_real_mode; /* Live Apple ANS2 silicon: tcb->opcode=0 & HW FLUSH for virtual GPT CQ sync */
    bool                        initialized;
} ans_fw_state_t;

_Static_assert((offsetof(ans_fw_state_t, shadow_sq[0][0]) & ANS_FW_STAGE2_PAGE_MASK) == 0u,
               "shadow_sq[0] must be 16 KiB aligned");
_Static_assert((offsetof(ans_fw_state_t, shadow_sq[1][0]) & ANS_FW_STAGE2_PAGE_MASK) == 0u,
               "shadow_sq[1] must be 16 KiB aligned");
_Static_assert((offsetof(ans_fw_state_t, shadow_tcb[0][0]) & ANS_FW_STAGE2_PAGE_MASK) == 0u,
               "shadow_tcb[0] must be 16 KiB aligned");
_Static_assert((offsetof(ans_fw_state_t, shadow_tcb[1][0]) & ANS_FW_STAGE2_PAGE_MASK) == 0u,
               "shadow_tcb[1] must be 16 KiB aligned");
_Static_assert((offsetof(ans_fw_state_t, shadow_prp_list) & ANS_FW_STAGE2_PAGE_MASK) == 0u,
               "shadow_prp_list must be 16 KiB aligned");
_Static_assert((offsetof(ans_fw_state_t, shadow_dsm_buf) & ANS_FW_STAGE2_PAGE_MASK) == 0u,
               "shadow_dsm_buf must be 16 KiB aligned");

/* ==========================================================================
 * SART Guest-RAM Clamp & Stage-2 Unmap Plan
 * ========================================================================== */

typedef struct ans_fw_sart_entry_plan {
    uint32_t slot;
    uint8_t  flags;
    uint64_t paddr;
    uint64_t size;
} ans_fw_sart_entry_plan_t;

typedef struct ans_fw_unmap_region {
    uint64_t base;
    uint64_t size;
} ans_fw_unmap_region_t;

typedef struct ans_fw_sart_clamp_plan {
    uint32_t                 sart_version;
    uint32_t                 entry_count;
    ans_fw_sart_entry_plan_t entries[ANS_FW_SART_MAX_ENTRIES];

    /* Excluded / unmapped from guest Stage-2 */
    ans_fw_unmap_region_t    el2_ram_excluded;
    ans_fw_unmap_region_t    sart_mmio_unmap;
    ans_fw_unmap_region_t    asc_mmio_unmap;
    bool                     valid;
} ans_fw_sart_clamp_plan_t;

/* ==========================================================================
 * MMIO Trap Result
 * ========================================================================== */

typedef enum ans_fw_mmio_result {
    ANS_FW_MMIO_HANDLED      = 0, /* Handled/emulated cleanly by EL2 */
    ANS_FW_MMIO_PASSTHROUGH  = 1, /* Safe register forwarded to HW */
    ANS_FW_MMIO_REJECTED     = 2, /* Malicious/out-of-bounds register write blocked */
    ANS_FW_MMIO_UNTRAPPED    = 3  /* Offset not inside the 3 trapped 16 KiB pages */
} ans_fw_mmio_result_t;

/* ==========================================================================
 * Public API
 * ========================================================================== */

/* Self-contained IEEE 802.3 CRC-32 */
uint32_t ans_fw_crc32(const void *data, size_t len);

/* Returns true if raw 16-byte GPT Type GUID is permanently protected */
bool ans_fw_guid_is_protected(const uint8_t type_guid[16]);

/*
 * Parse raw PMBR (LBA 0) + Primary GPT Header (LBA 1) + Partition Entry Array
 * with strict CRC-32 validation into an immutable ans_fw_policy_t and construct
 * the sanitized read-only virtualized guest GPT view.
 *
 * entries_buf must contain at least header.num_entries * header.entry_size bytes.
 */
bool ans_fw_policy_init_from_gpt(ans_fw_policy_t *policy,
                                 const uint8_t *pmbr_lba0,
                                 const uint8_t *primary_hdr_lba1,
                                 const uint8_t *entries_buf,
                                 size_t entries_buf_len,
                                 uint32_t lba_size,
                                 uint64_t total_lbas,
                                 const ans_fw_gpt_allow_config_t *allow_cfg);

/*
 * Read a single virtualized GPT LBA (Primary LBA 0..33 or Backup total-33..total-1).
 * Protected entries are guaranteed zeroed and header/entry CRCs are recalculated.
 */
bool ans_fw_read_virtual_gpt_lba(const ans_fw_policy_t *policy,
                                 uint64_t lba,
                                 uint8_t *out_buf,
                                 uint32_t buf_len);

/* Initialize EL2 firewall runtime state with sealed policy & guest RAM bounds */
bool ans_fw_state_init(ans_fw_state_t *fw,
                       const ans_fw_policy_t *sealed_policy,
                       uint64_t phys_ram_base,
                       uint64_t guest_ram_base,
                       uint64_t guest_ram_size);

/* Register optional Tier-3 LowRAM guest window [low_ram_base, low_ram_base + low_ram_size) */
bool ans_fw_set_low_ram(ans_fw_state_t *fw, uint64_t low_ram_base, uint64_t low_ram_size);

/* Enable live Apple ANS2 NVMMU hardware mode (tcb->opcode=0, HW FLUSH CQ sync for virtual GPT reads) */
void ans_fw_set_hw_mode(ans_fw_state_t *fw, bool enable_hw_real_mode);

/* Configure EL2 shadow physical addresses for Admin (qid=0) or I/O (qid=1) queue */
bool ans_fw_configure_shadow_queue(ans_fw_state_t *fw,
                                   uint32_t qid,
                                   uint64_t shadow_sq_pa,
                                   uint64_t shadow_tcb_pa,
                                   uint64_t shadow_prp_base_pa,
                                   uint64_t shadow_dsm_base_pa);

/* Validate that [gpa, gpa + len) lies strictly inside [guest_ram_base, guest_ram_base + size) */
bool ans_fw_guest_pa_valid(const ans_fw_state_t *fw, uint64_t gpa, uint64_t len);

/*
 * Pure validation helper for a shadow SQE (and optional already-copied DSM ranges).
 * Used internally by ans_fw_shadow_submit() and directly testable.
 */
ans_fw_verdict_t ans_fw_validate_sqe(const ans_fw_state_t *fw,
                                     uint32_t qid,
                                     const ans_fw_nvme_sqe_t *sqe,
                                     const ans_fw_dsm_range_t *shadow_dsm,
                                     uint32_t shadow_dsm_count);

/*
 * TOCTOU-proof submission path:
 * 1. Snapshots guest SQE (+ optional guest TCB) into EL2-private shadow buffers.
 * 2. Snapshots guest PRP list / SGL / DSM range buffer into EL2-private shadow buffers.
 * 3. Validates ONLY the EL2-private shadow copies (NEVER re-reads guest memory!).
 * 4. Authoritatively constructs EL2 shadow TCB and emits hardware shadow doorbell,
 *    OR fulfills virtual GPT read, OR synthesizes an NVMe error CQE.
 */
ans_fw_verdict_t ans_fw_shadow_submit(ans_fw_state_t *fw,
                                      uint32_t qid,
                                      uint32_t tag,
                                      const ans_fw_ops_t *ops,
                                      void *ops_ctx);

/*
 * Compute SART allow-region plan strictly covering [guest_ram_base, guest_ram_base + size)
 * while excluding EL2 [phys_ram_base, guest_ram_base) and marking SART + ASC MMIO unmapped.
 */
bool ans_fw_sart_clamp_plan(ans_fw_sart_clamp_plan_t *plan,
                            uint32_t sart_version,
                            uint64_t phys_ram_base,
                            uint64_t guest_ram_base,
                            uint64_t guest_ram_size,
                            uint64_t sart_mmio_base,
                            uint64_t sart_mmio_size,
                            uint64_t asc_mmio_base,
                            uint64_t asc_mmio_size);

/* Check whether a DMA PA range [pa, pa + len) is allowed by a SART clamp plan */
bool ans_fw_sart_plan_allows_pa(const ans_fw_sart_clamp_plan_t *plan,
                                uint64_t pa,
                                uint64_t len);

/*
 * Model and handle guest accesses to the 3 trapped 16 KiB pages of nvme_base:
 *   +0x00000 (NVMe control/queue base),
 *   +0x24000 (Linear SQ ctrl + doorbells +0x2490C/+0x24910),
 *   +0x28000 (NVMMU base/inval/stat).
 */
ans_fw_mmio_result_t ans_fw_trap_mmio_page(ans_fw_state_t *fw,
                                           uint32_t offset,
                                           bool is_write,
                                           uint32_t width,
                                           uint64_t *val,
                                           const ans_fw_ops_t *ops,
                                           void *ops_ctx,
                                           ans_fw_verdict_t *last_verdict_out);

/* Build NVMe CQE helper */
ans_fw_nvme_cqe_t ans_fw_make_cqe(uint16_t tag, uint8_t phase, uint8_t sct, uint8_t sc, bool dnr);

#ifdef __cplusplus
}
#endif

#endif /* HV_WIN_ANS_FIREWALL_H_ */
