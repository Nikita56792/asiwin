/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * AsiWin Wave 13 — Apple M4 FEAT_NV2 Per-vCPU vEL2 & VNCR_EL2 State Machine
 *
 * Implements ARMv8.4-A FEAT_NV2 nested virtualization control for running
 * Microsoft's ARM64 hypervisor (hvax64.exe — Hyper-V / VBS / HVCI / WSL2) as
 * L1 vEL2 under AsiWin's L0 bare-metal EL2 hypervisor on Apple Silicon M2/M4:
 *   - Exact ARMv8.4 FEAT_NV2 VNCR_EL2 (nvMem) memory layout offsets
 *   - Effective host HCR_EL2 computation (HCR_NV | HCR_NV2, plus HCR_NV1 iff
 *     vHCR_EL2.E2H == 0) and TID3 ID_AA64MMFR2_EL1.NV = 0b0010 synthesis
 *   - nv2_handle_eret() (L1 vEL2 -> L2 vEL1/vEL0 switch + L1 self-ERET)
 *   - nv2_inject_exception_to_l1() (L2 -> L1 virtual exception injection)
 *   - nv2_handle_vncr_fault() (ESR_ISS_DABORT_VNCR BIT(13) backing fault)
 *   - Apple M4 WFI -> WFE coexistence with vHCR_EL2.TWI routing
 *   - Canonical read-only HVC HV_WIN_HVC_NV2_CTRL (0xC6000043)
 *
 * Freestanding EL2 C11: integer-only (no FPU/FP), fixed static state, no libc strings.
 */

#ifndef HV_WIN_NV2_STATE_H
#define HV_WIN_NV2_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hv_win_nv2_gic_timer.h"
#include "hv_win_nv2_s2.h"

/* ============================================================================
 * Canonical HVC 0xC6000043 (HV_WIN_HVC_NV2_CTRL) Opcodes, Status & Caps
 * ============================================================================ */

#define HV_WIN_NV2_OP_QUERY_CAPS        0ULL
#define HV_WIN_NV2_OP_QUERY_STATUS      1ULL
#define HV_WIN_NV2_OP_QUERY_STATS       2ULL

#define HV_WIN_NV2_STATUS_OK            0ULL
#define HV_WIN_NV2_STATUS_INVALID_ARG   1ULL
#define HV_WIN_NV2_STATUS_DENIED        2ULL
#define HV_WIN_NV2_STATUS_NOT_ENABLED   3ULL

#define HV_WIN_NV2_CAP_FEAT_NV2         (1ULL << 0)
#define HV_WIN_NV2_CAP_SHADOW_S2_4K_16K (1ULL << 1)
#define HV_WIN_NV2_CAP_HW_ICH_LR_MUX    (1ULL << 2)
#define HV_WIN_NV2_CAP_NESTED_TIMER     (1ULL << 3)
#define HV_WIN_NV2_CAP_VMID0_UAT_SAFE   (1ULL << 4)
#define HV_WIN_NV2_CAP_WX_SUBPAGE_SPLIT (1ULL << 5)
#define HV_WIN_NV2_CAP_VBS_HVCI         (1ULL << 6)
#define HV_WIN_NV2_CAP_M4_WFI_WFE_SAFE  (1ULL << 7)

/* ============================================================================
 * ARMv8.4-A HCR_EL2, ESR_EL2, SPSR_EL2, ID_AA64MMFR2_EL1 Bit Definitions
 * ============================================================================ */

#define NV2_HCR_VM                  (1ULL << 0)
#define NV2_HCR_SWIO                (1ULL << 1)
#define NV2_HCR_FMO                 (1ULL << 3)
#define NV2_HCR_IMO                 (1ULL << 4)
#define NV2_HCR_AMO                 (1ULL << 5)
#define NV2_HCR_VF                  (1ULL << 6)
#define NV2_HCR_VI                  (1ULL << 7)
#define NV2_HCR_VSE                 (1ULL << 8)
#define NV2_HCR_TWI                 (1ULL << 13)
#define NV2_HCR_TWE                 (1ULL << 14)
#define NV2_HCR_TID3                (1ULL << 18)
#define NV2_HCR_TSC                 (1ULL << 19)
#define NV2_HCR_TACR                (1ULL << 21)
#define NV2_HCR_TSW                 (1ULL << 22)
#define NV2_HCR_TPC                 (1ULL << 23)
#define NV2_HCR_TPU                 (1ULL << 24)
#define NV2_HCR_TTLB                (1ULL << 25)
#define NV2_HCR_TVM                 (1ULL << 26)
#define NV2_HCR_TGE                 (1ULL << 27)
#define NV2_HCR_HCD                 (1ULL << 29)
#define NV2_HCR_TRVM                (1ULL << 30)
#define NV2_HCR_RW                  (1ULL << 31)
#define NV2_HCR_E2H                 (1ULL << 34)
#define NV2_HCR_TEA                 (1ULL << 37)
#define NV2_HCR_APK                 (1ULL << 40)
#define NV2_HCR_API                 (1ULL << 41)
#define NV2_HCR_NV                  (1ULL << 42)
#define NV2_HCR_NV1                 (1ULL << 43)
#define NV2_HCR_AT                  (1ULL << 44)
#define NV2_HCR_NV2                 (1ULL << 45)

/* Base L0 HCR_EL2 matching m1n1-m4-wt-dcp hv.c:482-488 */
#define NV2_L0_BASE_HCR_EL2                                                                        \
    (NV2_HCR_API | NV2_HCR_APK | NV2_HCR_TEA | NV2_HCR_E2H | NV2_HCR_RW | NV2_HCR_AMO |           \
     NV2_HCR_VM | NV2_HCR_IMO | NV2_HCR_FMO | NV2_HCR_TSC | NV2_HCR_TID3)

/* ID_AA64MMFR2_EL1.NV field [27:24] */
#define NV2_ID_AA64MMFR2_NV_SHIFT   24u
#define NV2_ID_AA64MMFR2_NV_MASK    (0xFULL << NV2_ID_AA64MMFR2_NV_SHIFT)
#define NV2_ID_AA64MMFR2_NV_FEAT_NV2 (2ULL << NV2_ID_AA64MMFR2_NV_SHIFT) /* 0b0010 */

/* ID_AA64PFR0_EL1.EL2 field [11:8] */
#define NV2_ID_AA64PFR0_EL2_SHIFT   8u
#define NV2_ID_AA64PFR0_EL2_MASK    (0xFULL << NV2_ID_AA64PFR0_EL2_SHIFT)
#define NV2_ID_AA64PFR0_EL2_AARCH64 (1ULL << NV2_ID_AA64PFR0_EL2_SHIFT)

/* ESR_EL2 Exception Classes & ISS flags */
#define NV2_ESR_EC_SHIFT            26u
#define NV2_ESR_EC_MASK             (0x3FULL << NV2_ESR_EC_SHIFT)
#define NV2_ESR_IL                  (1ULL << 25)
#define NV2_ESR_ISS_MASK            0x01FFFFFFULL

#define NV2_ESR_EC_WFX              0x01ULL
#define NV2_ESR_EC_HVC64            0x16ULL
#define NV2_ESR_EC_SMC64            0x17ULL
#define NV2_ESR_EC_SYS64            0x18ULL
#define NV2_ESR_EC_ERET             0x1AULL
#define NV2_ESR_EC_IABT_LOWER       0x20ULL
#define NV2_ESR_EC_DABT_LOWER       0x24ULL

#define NV2_ESR_ISS_WFX_WFE         (1ULL << 0) /* 0 = WFI, 1 = WFE */
#define NV2_ESR_ISS_DABORT_VNCR     (1ULL << 13) /* FEAT_NV2 VNCR backing fault */

/* SPSR_EL2 mode encodings (AArch64 M[4]=0) & control flags */
#define NV2_SPSR_M_MASK             0x1FULL
#define NV2_SPSR_M_AARCH32          (1ULL << 4)
#define NV2_SPSR_M_EL0T             0x00ULL
#define NV2_SPSR_M_EL1T             0x04ULL
#define NV2_SPSR_M_EL1H             0x05ULL
#define NV2_SPSR_M_EL2T             0x08ULL
#define NV2_SPSR_M_EL2H             0x09ULL

#define NV2_SPSR_F                  (1ULL << 6)
#define NV2_SPSR_I                  (1ULL << 7)
#define NV2_SPSR_A                  (1ULL << 8)
#define NV2_SPSR_D                  (1ULL << 9)
#define NV2_SPSR_DAIF_MASK          (NV2_SPSR_D | NV2_SPSR_A | NV2_SPSR_I | NV2_SPSR_F)
#define NV2_SPSR_IL                 (1ULL << 20)
#define NV2_SPSR_SS                 (1ULL << 21)

/* ARMv8 AArch64 Exception Vector Table Offsets */
#define NV2_VEC_CUR_SP0_SYNC        0x000ULL
#define NV2_VEC_CUR_SP0_IRQ         0x080ULL
#define NV2_VEC_CUR_SP0_FIQ         0x100ULL
#define NV2_VEC_CUR_SP0_SERR        0x180ULL
#define NV2_VEC_CUR_SPX_SYNC        0x200ULL
#define NV2_VEC_CUR_SPX_IRQ         0x280ULL
#define NV2_VEC_CUR_SPX_FIQ         0x300ULL
#define NV2_VEC_CUR_SPX_SERR        0x380ULL
#define NV2_VEC_LOWER64_SYNC        0x400ULL
#define NV2_VEC_LOWER64_IRQ         0x480ULL
#define NV2_VEC_LOWER64_FIQ         0x500ULL
#define NV2_VEC_LOWER64_SERR        0x580ULL

/* ============================================================================
 * ARMv8.4-A FEAT_NV2 VNCR_EL2 (nvMem) Backing Memory Layout
 *   - 4 KiB VNCR window (512 x uint64_t), backed inside 16 KiB-aligned nvMem[0x800]
 *   - [0x000..0x7FF]: Architectural ARMv8.4 FEAT_NV2 VNCR_EL2 offsets
 *   - [0x800..0x8F8]: Non-colliding L0 shadow/save slots for EL2 registers that
 *                     hardware aliases through physical *_EL1 while L1 runs
 * ============================================================================ */

#define NV2_VNCR_SIZE               4096u
#define NV2_VNCR_WORDS              (NV2_VNCR_SIZE / 8u) /* 512 uint64_t slots */
#define NV2_NVMEM_WORDS             0x800u               /* 16 KiB matching m1n1 nvMem */
#define NV2_MAX_CPUS                16u

/* Architectural EL2-only VNCR_EL2 offsets (0x000..0x0F8) */
#define NV2_VNCR_OFF_VTTBR_EL2      0x020u
#define NV2_VNCR_OFF_VSTTBR_EL2     0x030u
#define NV2_VNCR_OFF_VTCR_EL2       0x040u
#define NV2_VNCR_OFF_VSTCR_EL2      0x048u
#define NV2_VNCR_OFF_VMPIDR_EL2     0x050u
#define NV2_VNCR_OFF_VPIDR_EL2      0x058u
#define NV2_VNCR_OFF_CNTVOFF_EL2    0x060u
#define NV2_VNCR_OFF_CNTHCTL_EL2    0x068u
#define NV2_VNCR_OFF_HPFAR_EL2      0x070u
#define NV2_VNCR_OFF_HCR_EL2        0x078u /* Trapped on HW; mirrored here by L0 */
#define NV2_VNCR_OFF_TPIDR_EL2      0x090u
#define NV2_VNCR_OFF_VNCR_EL2       0x0B0u

/* Architectural EL1 redirected VNCR_EL2 offsets (0x100..0x270) */
#define NV2_VNCR_OFF_AFSR0_EL1      0x100u
#define NV2_VNCR_OFF_CONTEXTIDR_EL1 0x108u
#define NV2_VNCR_OFF_SCTLR_EL1      0x110u
#define NV2_VNCR_OFF_TCR_EL1        0x120u
#define NV2_VNCR_OFF_AFSR1_EL1      0x128u
#define NV2_VNCR_OFF_AMAIR_EL1      0x130u
#define NV2_VNCR_OFF_ESR_EL1        0x138u
#define NV2_VNCR_OFF_MAIR_EL1       0x140u
#define NV2_VNCR_OFF_CNTKCTL_EL1    0x148u
#define NV2_VNCR_OFF_CPACR_EL1      0x150u
#define NV2_VNCR_OFF_SPSR_EL1       0x160u
#define NV2_VNCR_OFF_TTBR0_EL1      0x200u
#define NV2_VNCR_OFF_TTBR1_EL1      0x210u
#define NV2_VNCR_OFF_FAR_EL1        0x220u
#define NV2_VNCR_OFF_ELR_EL1        0x230u
#define NV2_VNCR_OFF_SP_EL1         0x240u
#define NV2_VNCR_OFF_VBAR_EL1       0x250u
#define NV2_VNCR_OFF_TPIDR_EL1      0x260u

/* L0 vEL2 save/shadow slots (0x800..0x8F8, disjoint from 0x000..0x7FF) */
#define NV2_VNCR_OFF_VBAR_EL2       0x800u
#define NV2_VNCR_OFF_ELR_EL2        0x808u
#define NV2_VNCR_OFF_SPSR_EL2       0x810u
#define NV2_VNCR_OFF_ESR_EL2        0x818u
#define NV2_VNCR_OFF_FAR_EL2        0x820u
#define NV2_VNCR_OFF_SCTLR_EL2      0x828u
#define NV2_VNCR_OFF_TTBR0_EL2      0x830u
#define NV2_VNCR_OFF_TTBR1_EL2      0x838u
#define NV2_VNCR_OFF_TCR_EL2        0x840u
#define NV2_VNCR_OFF_MAIR_EL2       0x848u
#define NV2_VNCR_OFF_SP_EL2         0x850u

/* System register encodings for trapped EL2 control registers */
#define NV2_SYS_HCR_EL2             NV2_SYSREG_ENC(3, 4, 1, 1, 0)
#define NV2_SYS_ID_AA64PFR0_EL1     NV2_SYSREG_ENC(3, 0, 0, 4, 0)
#define NV2_SYS_ID_AA64MMFR2_EL1    NV2_SYSREG_ENC(3, 0, 0, 7, 2)

/* ============================================================================
 * vCPU Modes, Exception Types & Handler Result Enums
 * ============================================================================ */

enum nv2_exec_mode {
    NV2_MODE_DISABLED = 0,
    NV2_MODE_L1 = 1, /* Running L1 guest hypervisor (hvax64.exe) at physical EL1 */
    NV2_MODE_L2 = 2  /* Running L2 guest (VTL0 / VTL1 / WSL2) at physical EL1/EL0 */
};

enum nv2_exc_type {
    NV2_EXC_SYNC = 0,
    NV2_EXC_IRQ = 1,
    NV2_EXC_FIQ = 2,
    NV2_EXC_SERROR = 3
};

enum nv2_eret_result {
    NV2_ERET_ENTERED_L2 = 0,   /* Switched L1 vEL2 -> L2 vEL1/vEL0 */
    NV2_ERET_STAY_L1 = 1,      /* L1 vEL2 self-ERET (EL2t / EL2h) */
    NV2_ERET_ILLEGAL_SPSR = 2, /* AArch32 or reserved/EL3 target mode */
    NV2_ERET_NOT_IN_L1 = 3,    /* ERET handler invoked when not in L1 */
    NV2_ERET_S2_FAILED = 4     /* Shadow Stage-2 root allocation failed */
};

enum nv2_vncr_fault_result {
    NV2_VNCR_FAULT_RESOLVED = 0,
    NV2_VNCR_FAULT_NOT_VNCR = 1,
    NV2_VNCR_FAULT_BAD_ADDR = 2,
    NV2_VNCR_FAULT_MAP_FAILED = 3
};

enum nv2_wfi_action {
    NV2_WFI_EMULATED_WFE = 0,  /* Executed safe M4 WFE wakeup & advanced PC + 4 */
    NV2_WFI_INJECTED_TO_L1 = 1 /* L2 WFI trapped to L1 vVBAR_EL2 (vHCR_EL2.TWI==1) */
};

/* Snapshot of physical EL1 system register bank */
struct nv2_el1_reg_bank {
    uint64_t sctlr;
    uint64_t ttbr0;
    uint64_t ttbr1;
    uint64_t tcr;
    uint64_t mair;
    uint64_t vbar;
    uint64_t elr;
    uint64_t spsr;
    uint64_t esr;
    uint64_t far;
    uint64_t sp;
    uint64_t tpidr;
};

/* Hardware callbacks for vCPU world-switching, VNCR mapping & M4 WFE */
struct nv2_vcpu_hw_ops {
    void *ctx;
    void (*hw_read_el1_bank)(void *ctx, struct nv2_el1_reg_bank *out);
    void (*hw_write_el1_bank)(void *ctx, const struct nv2_el1_reg_bank *in);
    void (*hw_write_hcr_el2)(void *ctx, uint64_t hcr);
    void (*hw_write_vncr_el2)(void *ctx, uint64_t vncr_base);
    void (*hw_write_elr_el2)(void *ctx, uint64_t elr);
    void (*hw_write_spsr_el2)(void *ctx, uint64_t spsr);
    bool (*map_vncr_backing)(void *ctx, uint64_t vncr_base, uint32_t offset);
    void (*hw_safe_wfe)(void *ctx);
};

/* ============================================================================
 * Per-vCPU FEAT_NV2 State Structure (zero heap; caller/static allocated)
 * ============================================================================ */

struct nv2_vcpu_stats {
    uint64_t l1_to_l2_erets;
    uint64_t l1_self_erets;
    uint64_t illegal_erets;
    uint64_t l2_to_l1_exits;
    uint64_t injected_exceptions;
    uint64_t vncr_faults;
    uint64_t hcr_writes;
    uint64_t wfi_emulated_wfe;
    uint64_t wfi_injected_l1;
    uint64_t hvc_ctrl_queries;
};

struct hv_win_nv2_vcpu {
    uint32_t cpu_id;
    bool enabled;
    bool vbs_advertised;
    bool m4_wfi_trap; /* M4 locked silicon: keep HCR_EL2.TWI=1 */
    uint64_t win_flags;

    enum nv2_exec_mode mode;
    uint16_t active_l2_vmid; /* 2..63 while in NV2_MODE_L2, else 1 */
    uint64_t host_hcr_el2;   /* Last computed effective physical HCR_EL2 */
    uint64_t vncr_base_va;   /* Backing base address programmed into VNCR_EL2 */

    /* Physical EL2 resume state set by ERET / injection / WFI handlers */
    uint64_t next_elr_el2;
    uint64_t next_spsr_el2;

    /* 16 KiB-aligned backing page (matching m1n1 nvMem[MAX_CPUS][0x800]) */
    uint64_t *nv_mem; /* Points to caller/static buffer of >= NV2_VNCR_WORDS u64s */

    /* Saved L1 vEL2 execution bank (live in physical *_EL1 while L1 runs) */
    struct nv2_el1_reg_bank l1_el2_bank;

    /* Linked subsystems */
    struct nv2_s2_context *s2;
    struct nv2_gic_state *gic;
    struct nv2_timer_state *timer;
    struct nv2_vcpu_hw_ops ops;
    bool ops_set;

    struct nv2_vcpu_stats stats;
};

/* ============================================================================
 * Public API
 * ============================================================================ */

/* Initialize per-vCPU FEAT_NV2 state machine */
int nv2_vcpu_init(struct hv_win_nv2_vcpu *vcpu,
                  uint32_t cpu_id,
                  uint64_t win_flags,
                  bool m4_wfi_trap,
                  uint64_t *nv_mem_buf,
                  uint64_t vncr_base_va,
                  struct nv2_s2_context *s2,
                  struct nv2_gic_state *gic,
                  struct nv2_timer_state *timer,
                  const struct nv2_vcpu_hw_ops *ops);

/* VNCR_EL2 (nvMem) 64-bit register accessors */
bool nv2_vncr_offset_is_valid(uint32_t offset);
uint64_t nv2_vncr_read64(const struct hv_win_nv2_vcpu *vcpu, uint32_t offset);
bool nv2_vncr_write64(struct hv_win_nv2_vcpu *vcpu, uint32_t offset, uint64_t val);

/* Effective host HCR_EL2 computation (NV|NV2 + NV1 iff vHCR_EL2.E2H == 0) */
uint64_t nv2_compute_host_hcr_el2(const struct hv_win_nv2_vcpu *vcpu);

/* TID3 ID register synthesis (ID_AA64MMFR2_EL1.NV = 0b0010 for L1, 0 for L2) */
uint64_t nv2_synthesize_id_aa64mmfr2_el1(const struct hv_win_nv2_vcpu *vcpu,
                                         uint64_t hw_id_aa64mmfr2);
uint64_t nv2_synthesize_id_aa64pfr0_el1(const struct hv_win_nv2_vcpu *vcpu,
                                        uint64_t hw_id_aa64pfr0);

/* Trapped HCR_EL2 MRS/MSR emulation (updates vHCR_EL2 & host HCR_EL2.NV1) */
bool nv2_handle_hcr_el2_access(struct hv_win_nv2_vcpu *vcpu, bool is_write, uint64_t *val);

/* L1 vEL2 -> L2 vEL1/vEL0 world switch on trapped ERET (EC = 0x1A) */
enum nv2_eret_result nv2_handle_eret(struct hv_win_nv2_vcpu *vcpu);

/* Inject L2 trap / Stage-2 fault / IRQ / Maintenance IRQ into L1 vVBAR_EL2 */
bool nv2_inject_exception_to_l1(struct hv_win_nv2_vcpu *vcpu,
                                enum nv2_exc_type exc_type,
                                uint64_t esr,
                                uint64_t guest_pc,
                                uint64_t guest_pstate,
                                uint64_t far,
                                uint64_t fault_ipa);

/* Handle Data Abort with ESR_ISS_DABORT_VNCR (BIT(13)) */
enum nv2_vncr_fault_result nv2_handle_vncr_fault(struct hv_win_nv2_vcpu *vcpu,
                                                 uint64_t esr,
                                                 uint64_t far,
                                                 uint32_t *out_offset);

/* Apple M4 WFI -> WFE coexistence with vHCR_EL2.TWI routing */
enum nv2_wfi_action nv2_handle_wfi(struct hv_win_nv2_vcpu *vcpu,
                                   uint64_t guest_pc,
                                   uint64_t guest_pstate);

/* Canonical read-only HVC 0xC6000043 (HV_WIN_HVC_NV2_CTRL) dispatcher */
bool hv_win_nv2_handle_hvc(struct hv_win_nv2_vcpu *vcpu,
                           uint64_t *x0, uint64_t *x1,
                           uint64_t *x2, uint64_t *x3);

#endif /* HV_WIN_NV2_STATE_H */
