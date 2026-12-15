/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * AsiWin Wave 13 — Apple M4 FEAT_NV2 Nested Shadow Stage-2 MMU (S2_L0_L2)
 *
 * Composes L1 guest hypervisor (hvax64.exe) 4 KiB Stage-2 tables (L2-IPA -> L1-IPA)
 * with L0 Apple Silicon 16 KiB hardware Stage-2 tables (L1-IPA -> Host-PA), while:
 *   1. Strictly reserving VMID 0 forever for Apple AGX GPU UAT TLBI (hv_win_vmid.c),
 *      VMID 1 for L1 vEL2 (hvax64.exe), and allocating VMID 2..63 via LRU for L2
 *      shadow Stage-2 roots (VTL0 / VTL1 / WSL2).
 *   2. Enforcing L0 Hard Security Exclusions (EL2 RAM, ASIWIN_EL2_VAULT,
 *      sart_base/asc_base, PMGR0/PMGR1, USB Port 0 tether) so even a compromised
 *      L1 hypervisor can never map excluded host pages into L2.
 *   3. Solving the 16 KiB host vs 4 KiB guest W^X sub-page split (VBS / HVCI)
 *      via per-4K permission tracking and deterministic fault-and-flip demotion
 *      guaranteeing !(hw_W && hw_X) at all times.
 *   4. Providing save/restore bracketing for AGX UAT TLBI (0xC6000011..13) that
 *      restores the exact currently active L1 or L2 shadow VTTBR_EL2.
 *
 * Freestanding EL2 C11: integer-only (no FPU/FP), fixed static pools, no libc strings.
 */

#ifndef HV_WIN_NV2_S2_H
#define HV_WIN_NV2_S2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ============================================================================
 * Canonical AsiWin Wave 13 ABI Constants (must match specs/platform_abi.json)
 * ============================================================================ */

#ifndef HV_WIN_HVC_VMID_QUERY
#define HV_WIN_HVC_VMID_QUERY       0xC6000010ULL
#endif
#ifndef HV_WIN_HVC_UAT_TLBI_ASID
#define HV_WIN_HVC_UAT_TLBI_ASID    0xC6000011ULL
#endif
#ifndef HV_WIN_HVC_UAT_TLBI_VA
#define HV_WIN_HVC_UAT_TLBI_VA      0xC6000012ULL
#endif
#ifndef HV_WIN_HVC_UAT_TLBI_ALL
#define HV_WIN_HVC_UAT_TLBI_ALL     0xC6000013ULL
#endif
#ifndef HV_WIN_HVC_NV2_CTRL
#define HV_WIN_HVC_NV2_CTRL         0xC6000043ULL
#endif

#ifndef HV_WIN_FLAG_NV2_NESTED
#define HV_WIN_FLAG_NV2_NESTED      (1ULL << 29)
#endif
#ifndef HV_WIN_FLAG_NV2_VBS
#define HV_WIN_FLAG_NV2_VBS         (1ULL << 30)
#endif

/* ============================================================================
 * VMID Partitioning Invariant (NEVER VIOLATE)
 *   VMID 0     : Apple AGX GPU UAT TLBI ONLY (strictly reserved forever)
 *   VMID 1     : L1 vEL2 guest hypervisor (hvax64.exe / Windows host)
 *   VMID 2..63 : L2 guest shadow Stage-2 roots (VTL0 / VTL1 / WSL2)
 * ============================================================================ */

#define NV2_VMID_GPU_UAT            0u
#define NV2_VMID_L1_GUEST           1u
#define NV2_VMID_L2_MIN             2u
#define NV2_VMID_L2_MAX             63u
#define NV2_L2_VMID_SLOTS           (NV2_VMID_L2_MAX - NV2_VMID_L2_MIN + 1u) /* 62 */

#define NV2_VTTBR_VMID_SHIFT        48u
#define NV2_VTTBR_VMID_MASK         (0xFFFFULL << NV2_VTTBR_VMID_SHIFT)
#define NV2_VTTBR_BADDR_MASK        0x0000FFFFFFFFFFFFULL

/* ============================================================================
 * Granules, Stage-2 Descriptor Encoding & Normalized Permissions
 * ============================================================================ */

#define NV2_HOST_PAGE_SHIFT         14u
#define NV2_HOST_PAGE_SIZE          (1ULL << NV2_HOST_PAGE_SHIFT) /* 16 KiB */
#define NV2_HOST_PAGE_MASK          (~(NV2_HOST_PAGE_SIZE - 1ULL))

#define NV2_GUEST_PAGE_SHIFT        12u
#define NV2_GUEST_PAGE_SIZE         (1ULL << NV2_GUEST_PAGE_SHIFT) /* 4 KiB */
#define NV2_GUEST_PAGE_MASK         (~(NV2_GUEST_PAGE_SIZE - 1ULL))

#define NV2_SUBPAGES_PER_HOST_PAGE  4u /* 16 KiB / 4 KiB */
#define NV2_UAT_PAGE_SIZE           NV2_HOST_PAGE_SIZE
#define NV2_UAT_MAX_VA_PAGES        4096u

/* Apple M4 42-bit physical address mask (0x100_0000_0000 DRAM base) */
#define NV2_M4_PA_BITS              42u
#define NV2_M4_PA_MASK              ((1ULL << NV2_M4_PA_BITS) - 1ULL)

/* ARMv8 Stage-2 descriptor fields */
#define NV2_S2_DESC_VALID           (1ULL << 0)
#define NV2_S2_DESC_TABLE_OR_PAGE   (1ULL << 1)
#define NV2_S2_DESC_TYPE_MASK       3ULL
#define NV2_S2_DESC_TYPE_BLOCK      1ULL
#define NV2_S2_DESC_TYPE_TABLE      3ULL
#define NV2_S2_DESC_TYPE_PAGE       3ULL

#define NV2_S2_MEMATTR_SHIFT        2u
#define NV2_S2_MEMATTR_MASK         (0xFULL << NV2_S2_MEMATTR_SHIFT)
#define NV2_S2_S2AP_SHIFT           6u
#define NV2_S2_S2AP_MASK            (3ULL << NV2_S2_S2AP_SHIFT)
#define NV2_S2_S2AP_NONE            (0ULL << NV2_S2_S2AP_SHIFT)
#define NV2_S2_S2AP_RO              (1ULL << NV2_S2_S2AP_SHIFT)
#define NV2_S2_S2AP_WO              (2ULL << NV2_S2_S2AP_SHIFT)
#define NV2_S2_S2AP_RW              (3ULL << NV2_S2_S2AP_SHIFT)
#define NV2_S2_SH_SHIFT             8u
#define NV2_S2_SH_INNER             (3ULL << NV2_S2_SH_SHIFT)
#define NV2_S2_AF                   (1ULL << 10)
/* ARMv8 Stage-2 XN[1:0] at bits [54:53] (bit 54 = XN / EL0+EL1 no-exec) */
#define NV2_S2_XN_SHIFT             53u
#define NV2_S2_XN_MASK              (3ULL << NV2_S2_XN_SHIFT)
#define NV2_S2_XN_EXEC_ALL          (0ULL << NV2_S2_XN_SHIFT)
#define NV2_S2_XN_EXEC_EL0_ONLY     (1ULL << NV2_S2_XN_SHIFT)
#define NV2_S2_XN_NONE              (2ULL << NV2_S2_XN_SHIFT)
#define NV2_S2_XN_EXEC_EL1_ONLY     (3ULL << NV2_S2_XN_SHIFT)

#define NV2_S2_OA_MASK_4K           0x0000FFFFFFFFF000ULL
#define NV2_S2_OA_MASK_16K          0x0000FFFFFFFFC000ULL

/* VTCR_EL2 fields */
#define NV2_VTCR_T0SZ_MASK          0x3FULL
#define NV2_VTCR_SL0_SHIFT          6u
#define NV2_VTCR_SL0_MASK           (3ULL << NV2_VTCR_SL0_SHIFT)
#define NV2_VTCR_TG0_SHIFT          14u
#define NV2_VTCR_TG0_MASK           (3ULL << NV2_VTCR_TG0_SHIFT)
#define NV2_VTCR_TG0_4K             (0ULL << NV2_VTCR_TG0_SHIFT)
#define NV2_VTCR_TG0_64K            (1ULL << NV2_VTCR_TG0_SHIFT)
#define NV2_VTCR_TG0_16K            (2ULL << NV2_VTCR_TG0_SHIFT)

/* Normalized permission bits */
#define NV2_PERM_NONE               0x00u
#define NV2_PERM_R                  (1u << 0)
#define NV2_PERM_W                  (1u << 1)
#define NV2_PERM_PX                 (1u << 2) /* EL1 execute */
#define NV2_PERM_UX                 (1u << 3) /* EL0 execute */
#define NV2_PERM_X                  (NV2_PERM_PX | NV2_PERM_UX)
#define NV2_PERM_RO                 (NV2_PERM_R)
#define NV2_PERM_RW                 (NV2_PERM_R | NV2_PERM_W)
#define NV2_PERM_RX                 (NV2_PERM_R | NV2_PERM_X)
#define NV2_PERM_RWX                (NV2_PERM_R | NV2_PERM_W | NV2_PERM_X)

/* Fixed freestanding pool sizes (zero dynamic heap allocation) */
#define NV2_S2_MAX_EXCLUSIONS       32u
#define NV2_S2_SHADOW_PTE_POOL_CAP  1024u
#define NV2_S2_SHADOW_ROOT_PA_BASE  0x0000010100000000ULL /* 16 KiB aligned pool base */

/* ============================================================================
 * L0 Hard Security Exclusions
 * ============================================================================ */

enum nv2_excl_kind {
    NV2_EXCL_NONE = 0,
    NV2_EXCL_EL2_RAM = 1,
    NV2_EXCL_EL2_VAULT = 2,
    NV2_EXCL_SART_ASC = 3,
    NV2_EXCL_PMGR = 4,
    NV2_EXCL_USB_TETHER = 5,
    NV2_EXCL_DART = 6,
    NV2_EXCL_GENERIC = 7
};

struct nv2_s2_exclusion {
    uint64_t host_pa_start; /* inclusive */
    uint64_t host_pa_end;   /* exclusive */
    enum nv2_excl_kind kind;
    bool active;
};

/* ============================================================================
 * L2 Access Classification & Fault Handling Results
 * ============================================================================ */

enum nv2_access_kind {
    NV2_ACCESS_READ = 0,
    NV2_ACCESS_WRITE = 1,
    NV2_ACCESS_EXEC_EL1 = 2,
    NV2_ACCESS_EXEC_EL0 = 3
};

enum nv2_s2_fault_action {
    NV2_S2_FAULT_RESOLVED = 0,          /* Shadow 16K PTE installed; resume L2 */
    NV2_S2_FAULT_RESOLVED_STEP = 1,     /* W^X sub-page flip; resume L2 with 1-insn SS demotion */
    NV2_S2_FAULT_INJECT_L1_TRANS = 2,   /* L1 S2 translation fault -> inject to L1 vEL2 */
    NV2_S2_FAULT_INJECT_L1_PERM = 3,    /* L1 S2 permission / W^X violation -> inject to L1 vEL2 */
    NV2_S2_FAULT_INJECT_L1_ADDR = 4,    /* L2 IPA out of VTCR range / bad walk -> inject to L1 */
    NV2_S2_FAULT_L0_BLOCKED = 5,        /* Blocked by L0 hard security exclusion or L0 S2 */
    NV2_S2_FAULT_NO_MEMORY = 6          /* Fixed shadow PTE pool exhausted (after eviction attempt) */
};

enum nv2_subpage_mode {
    NV2_SUBMODE_UNIFORM = 0,     /* All 4 sub-pages identical & contiguous */
    NV2_SUBMODE_DEMOTED_NONE = 1,/* Split frame resting at NONE (some sub-pages unmapped) */
    NV2_SUBMODE_DEMOTED_RO = 2,  /* Split frame resting at R-only (W=0, X=0) */
    NV2_SUBMODE_ACTIVE_W = 3,    /* Single-step active write flip (W=1, X=0) */
    NV2_SUBMODE_ACTIVE_X = 4,    /* Single-step active exec flip (W=0, X=1) */
    NV2_SUBMODE_ACTIVE_R = 5     /* Single-step active read flip (for partial-unmapped frame) */
};

/* ============================================================================
 * Shadow 16 KiB PTE Entry (tracks 4 x 4 KiB guest sub-pages!)
 * ============================================================================ */

struct nv2_shadow_pte {
    bool in_use;
    uint16_t root_slot;             /* Index 0..NV2_L2_VMID_SLOTS-1 */
    uint64_t l2_ipa_16k;            /* 16 KiB aligned L2 IPA */
    uint64_t host_pa_16k;           /* 16 KiB aligned Host PA */
    uint64_t hw_pte;                /* Exact hardware 16 KiB Stage-2 descriptor */
    uint64_t last_used_seq;         /* LRU sequence for fixed pool reclamation */
    uint8_t sub_perm[NV2_SUBPAGES_PER_HOST_PAGE]; /* Composed L1&L0 perm per 4K sub-page */
    uint8_t hw_perm;                /* Currently programmed HW 16K perm (NEVER W&X on split!) */
    uint8_t active_subpage;         /* Sub-page (0..3) that triggered current flip */
    enum nv2_subpage_mode mode;     /* Uniform vs fault-and-flip sub-page state */
    bool wx_split;                  /* True iff frame mixes W and X across 4K sub-pages */
    bool needs_step_demote;         /* True iff L0 must demote on next single-step exit */
};

/* ============================================================================
 * Per-L2-Root VMID LRU Slot (strictly VMID 2..63)
 * ============================================================================ */

struct nv2_s2_root {
    bool valid;
    bool pinned;
    uint16_t hw_vmid;               /* ALWAYS in [2..63], NEVER 0 or 1 */
    uint64_t l1_vttbr;              /* L1's guest VTTBR_EL2 (key) */
    uint64_t l1_vtcr;               /* L1's guest VTCR_EL2 */
    uint64_t shadow_root_pa;        /* 16 KiB aligned HW S2 root PA for this slot */
    uint64_t shadow_vttbr;          /* ((u64)hw_vmid << 48) | shadow_root_pa */
    uint64_t last_used_seq;         /* LRU timestamp */
    uint32_t generation;            /* Incremented on eviction/reuse */
    uint32_t mapped_entries;        /* Count of resident shadow 16K entries */
};

/* ============================================================================
 * AGX UAT TLBI Operations & Status Codes (matching hv_win_vmid.h ABI)
 * ============================================================================ */

#define NV2_UAT_STATUS_OK           0ULL
#define NV2_UAT_STATUS_INVALID_ARG  1ULL
#define NV2_UAT_STATUS_NOT_ACTIVE   2ULL

enum nv2_uat_tlbi_op {
    NV2_UAT_TLBI_ASID = 1, /* 0xC6000011 */
    NV2_UAT_TLBI_VA = 2,   /* 0xC6000012 */
    NV2_UAT_TLBI_ALL = 3   /* 0xC6000013 */
};

/* ============================================================================
 * Hardware / L0 Stage-2 Callbacks (bare-metal EL2 ops or host test mocks)
 * ============================================================================ */

struct nv2_s2_hw_ops {
    void *ctx;

    /* Read 64-bit value from L1's IPA space (must go through L0 S2 & exclusions) */
    bool (*read_l1_ipa_u64)(void *ctx, uint64_t l1_ipa, uint64_t *out_val);

    /* Resolve L1 IPA (16 KiB aligned) via L0's own 16 KiB Stage-2 table */
    bool (*resolve_l0_s2)(void *ctx, uint64_t l1_ipa_16k,
                          uint64_t *out_host_pa_16k, uint8_t *out_l0_perm);

    /* Hardware VTTBR_EL2 accessors */
    uint64_t (*hw_read_vttbr)(void *ctx);
    void (*hw_write_vttbr)(void *ctx, uint64_t vttbr);

    /* Optional hook to mirror hardware 16 KiB shadow PTE writes into L0 tables */
    void (*hw_install_s2_pte)(void *ctx, uint16_t hw_vmid, uint64_t l2_ipa_16k,
                              uint64_t hw_pte);

    /* Stage-2 TLBI hooks (called under target VTTBR_EL2) */
    void (*hw_tlbi_ipas2e1is)(void *ctx, uint64_t ipa_16k);
    void (*hw_tlbi_vmalls12e1is)(void *ctx);

    /* AGX UAT Stage-1 TLBI hooks (ALWAYS called under VMID 0) */
    void (*hw_tlbi_aside1os)(void *ctx, uint64_t operand);
    void (*hw_tlbi_vae1os)(void *ctx, uint64_t operand);
    void (*hw_tlbi_vmalle1os)(void *ctx);
};

/* ============================================================================
 * Shadow Stage-2 Manager Context (fully static, zero heap)
 * ============================================================================ */

struct nv2_s2_stats {
    uint64_t l2_faults_total;
    uint64_t l2_faults_resolved;
    uint64_t l2_faults_injected_l1;
    uint64_t l0_exclusion_blocks;
    uint64_t wx_split_detected;
    uint64_t wx_flips_to_write;
    uint64_t wx_flips_to_exec;
    uint64_t wx_step_demotions;
    uint64_t wx_violations_blocked;
    uint64_t vmid_allocations;
    uint64_t vmid_lru_hits;
    uint64_t vmid_evictions;
    uint64_t pte_pool_evictions;
    uint64_t tlbi_ipas2_count;
    uint64_t tlbi_vmalls12_count;
    uint64_t agx_uat_tlbi_calls;
};

struct nv2_s2_context {
    struct nv2_s2_hw_ops ops;
    bool ops_set;

    uint64_t l1_vttbr_el2;      /* L1's own VMID 1 VTTBR_EL2 */
    uint64_t active_vttbr_el2;  /* Currently loaded HW VTTBR_EL2 (L1 or L2) */
    uint64_t uat_root_pa;       /* Base PA used when switching to VMID 0 */

    uint64_t lru_clock;         /* Monotonic LRU sequence counter */
    uint32_t active_l2_roots;   /* Count of valid L2 shadow roots */

    struct nv2_s2_exclusion exclusions[NV2_S2_MAX_EXCLUSIONS];
    uint32_t num_exclusions;

    struct nv2_s2_root roots[NV2_L2_VMID_SLOTS];
    struct nv2_shadow_pte pte_pool[NV2_S2_SHADOW_PTE_POOL_CAP];

    struct nv2_s2_stats stats;
};

/* Detailed outcome of handling an L2 Stage-2 fault */
struct nv2_s2_fault_result {
    enum nv2_s2_fault_action action;
    uint64_t fault_l2_ipa;
    uint64_t fault_l1_ipa;
    uint64_t resolved_host_pa;
    uint64_t hw_pte;
    uint64_t synthetic_esr_dfsc; /* DFSC/IFSC for L1 injection if action == INJECT_* */
    uint16_t hw_vmid;
    uint8_t hw_perm;
    uint8_t sub_index;
    bool wx_split;
    bool needs_single_step;
};

/* L1 4 KiB Stage-2 walk result */
struct nv2_l1_walk_result {
    bool valid;
    bool out_of_range;
    bool access_flag_fault;
    uint8_t level;              /* 1 (1G block), 2 (2M block), or 3 (4K page) */
    uint64_t l1_ipa_4k;         /* 4 KiB aligned L1 IPA */
    uint8_t perm;               /* Normalized NV2_PERM_* from L1 descriptor */
    uint8_t memattr;
};

/* ============================================================================
 * Public API
 * ============================================================================ */

static inline uint16_t nv2_vttbr_extract_vmid(uint64_t vttbr)
{
    return (uint16_t)((vttbr & NV2_VTTBR_VMID_MASK) >> NV2_VTTBR_VMID_SHIFT);
}

static inline uint64_t nv2_vttbr_extract_baddr(uint64_t vttbr)
{
    return vttbr & NV2_VTTBR_BADDR_MASK;
}

static inline uint64_t nv2_vttbr_encode(uint64_t baddr, uint16_t vmid)
{
    return (baddr & NV2_VTTBR_BADDR_MASK) |
           (((uint64_t)vmid << NV2_VTTBR_VMID_SHIFT) & NV2_VTTBR_VMID_MASK);
}

static inline bool nv2_vmid_is_valid_l2(uint16_t vmid)
{
    return (vmid >= NV2_VMID_L2_MIN) && (vmid <= NV2_VMID_L2_MAX);
}

/* Encode normalized permissions into a 16 KiB ARMv8 Stage-2 L3 page descriptor */
uint64_t nv2_s2_encode_hw_pte(uint64_t host_pa_16k, uint8_t perm, uint8_t memattr);

/* Decode ARMv8 Stage-2 descriptor permissions into normalized NV2_PERM_* */
uint8_t nv2_s2_decode_desc_perm(uint64_t desc);

/* Initialize / reset shadow Stage-2 manager */
void nv2_s2_init(struct nv2_s2_context *s2, const struct nv2_s2_hw_ops *ops,
                 uint64_t l1_root_pa, uint64_t uat_root_pa);

/* Register an L0 hard security exclusion range [host_pa_start, host_pa_end) */
int nv2_s2_add_exclusion(struct nv2_s2_context *s2, uint64_t host_pa_start,
                         uint64_t host_pa_end, enum nv2_excl_kind kind);

/* Returns true if ANY byte of [pa, pa + size) overlaps an L0 exclusion */
bool nv2_s2_is_host_pa_excluded(const struct nv2_s2_context *s2,
                                uint64_t host_pa, uint64_t size);

/* Allocate or lookup an L2 shadow Stage-2 root (strictly VMID 2..63, LRU) */
struct nv2_s2_root *nv2_s2_get_or_alloc_root(struct nv2_s2_context *s2,
                                             uint64_t l1_vttbr,
                                             uint64_t l1_vtcr);

/* Lookup an existing L2 shadow Stage-2 root without allocating */
struct nv2_s2_root *nv2_s2_find_root(struct nv2_s2_context *s2,
                                     uint64_t l1_vttbr);

/* Walk L1's 4 KiB Stage-2 table for a single L2 IPA */
void nv2_s2_walk_l1(const struct nv2_s2_context *s2,
                    uint64_t l1_vttbr, uint64_t l1_vtcr,
                    uint64_t l2_ipa, struct nv2_l1_walk_result *out);

/* Handle an L2 Stage-2 fault (builds/updates shadow 16K PTE, enforces W^X & L0 exclusions) */
void nv2_s2_handle_fault(struct nv2_s2_context *s2,
                         uint64_t l1_vttbr, uint64_t l1_vtcr,
                         bool l1_s2_enabled,
                         uint64_t fault_l2_ipa,
                         enum nv2_access_kind access,
                         struct nv2_s2_fault_result *out);

/* Demote any active single-step W^X split 16 KiB PTE back to safe resting state */
uint32_t nv2_s2_complete_single_step(struct nv2_s2_context *s2,
                                     uint64_t l1_vttbr,
                                     uint64_t fault_l2_ipa);

/* Lookup resident shadow 16 KiB PTE for inspection/testing */
const struct nv2_shadow_pte *nv2_s2_lookup_pte(const struct nv2_s2_context *s2,
                                               uint64_t l1_vttbr,
                                               uint64_t l2_ipa_16k);

/* Shadow Stage-2 TLBI emulation for L1 TLBI IPAS2* and TLBI VMALLS12* */
uint32_t nv2_s2_tlbi_ipas2(struct nv2_s2_context *s2, uint64_t l1_vttbr,
                           uint64_t l2_ipa);
uint32_t nv2_s2_tlbi_vmalls12(struct nv2_s2_context *s2, uint64_t l1_vttbr,
                              bool all_l2_roots);

/* Record currently active hardware VTTBR_EL2 (L1 VMID 1 or L2 VMID 2..63) */
int nv2_s2_set_active_vttbr(struct nv2_s2_context *s2, uint64_t vttbr);

/*
 * CRITICAL INVARIANT: AGX GPU UAT TLBI bracket (0xC6000011..13).
 * Saves the CURRENTLY ACTIVE L1 or L2 shadow VTTBR_EL2 (NOT hardcoded VMID 1!),
 * switches temporarily to VMID 0, performs the requested UAT TLBI, and restores
 * the exact saved VTTBR_EL2.
 */
uint64_t nv2_vmid_save_restore_for_agx_tlbi(struct nv2_s2_context *s2,
                                            enum nv2_uat_tlbi_op op,
                                            uint64_t asid,
                                            uint64_t va_start,
                                            uint64_t page_count,
                                            uint64_t *out_flushed);

/* Convenience HVC dispatcher for 0xC6000011..13 using active L1/L2 save/restore */
bool nv2_s2_dispatch_agx_uat_hvc(struct nv2_s2_context *s2,
                                 uint64_t *x0, uint64_t *x1,
                                 uint64_t *x2, uint64_t *x3);

#endif /* HV_WIN_NV2_S2_H */
