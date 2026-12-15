/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Multi-SoC CPU Cluster DVFS & Windows PoFx PEP Core Engine
 *
 * Pure freestanding C11 (zero libc / zero Windows headers).
 * Supports:
 *   - T6041 (M4 Max, Mac16,5): 3 clusters (4E + 6P + 6P), up to 2890 / 4512 MHz
 *   - T6040 (M4 Pro):          3 clusters (4E + 5P + 5P), up to 2890 / 4512 MHz
 *   - T8132 (M4):              2 clusters (6E + 4P),      up to 2808 / 4104 MHz
 *   - T8112 (M2, Air J413):    2 clusters (4E + 4P),      up to 2424 / 3492 MHz (fanless)
 *   - T6020 / T6021 (M2 Pro/Max): 3 clusters (E0 + P0 + P1), up to 2424 / 3504 MHz
 *   - T8103 (M1):              2 clusters (4E + 4P),      up to 2064 / 3204 MHz
 *
 * Register layout verified against Asahi m1n1 src/cpufreq.c, Linux apple-soc-cpufreq,
 * and live T8112/T6041 IODT manifests.
 */

#ifndef APPLE_DVFS_PEP_H_
#define APPLE_DVFS_PEP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Supported Apple Silicon SoC Identifiers (matching Apple IODT / m1n1 soc.h)
 * ========================================================================== */
typedef enum {
    APPLE_SOC_UNKNOWN = 0,
    APPLE_SOC_T8103   = 0x8103u, /* M1 (2 clusters: 4E + 4P) */
    APPLE_SOC_T8112   = 0x8112u, /* M2 / MacBook Air J413 (2 clusters: 4E + 4P, fanless) */
    APPLE_SOC_T6020   = 0x6020u, /* M2 Pro (3 clusters: E0 + P0 + P1) */
    APPLE_SOC_T6021   = 0x6021u, /* M2 Max (3 clusters: E0 + P0 + P1) */
    APPLE_SOC_T8132   = 0x8132u, /* M4 (2 clusters: E0 + P0) */
    APPLE_SOC_T6040   = 0x6040u, /* M4 Pro (3 clusters: E0 + P0 + P1) */
    APPLE_SOC_T6041   = 0x6041u  /* M4 Max / Mac16,5 (3 clusters: 4E + 6P + 6P, dual fans) */
} apple_soc_id_t;

/* ==========================================================================
 * Hardware Register Definitions (from m1n1/src/cpufreq.c & T6041 IODT)
 * ========================================================================== */
#define APPLE_CLUSTER_PSTATE_OFF              0x20020ULL
#define APPLE_CLUSTER_STATUS_OFF              0x20050ULL
#define APPLE_CLUSTER_APSC_SNOOZE_OFF         0x200F8ULL
#define APPLE_CLUSTER_MISC_INIT_OFF           0x440F8ULL

/* Expanded 0x80000 cluster MMIO span P-state table & APSC shadow registers (m1n1 cpufreq.c) */
#define APPLE_CLUSTER_T8103_PS_TABLE_OFF      0x70000ULL
#define APPLE_CLUSTER_T8103_PS_STRIDE         0x20ULL
#define APPLE_CLUSTER_T8103_APSC_LO_OFF       0x70210ULL
#define APPLE_CLUSTER_T8103_APSC_HI_OFF       0x70218ULL

#define APPLE_CLUSTER_T8112_PS_TABLE_OFF      0x78000ULL
#define APPLE_CLUSTER_T8112_PS_STRIDE         0x40ULL
#define APPLE_CLUSTER_T8112_APSC_LO_OFF       0x7FFE8ULL
#define APPLE_CLUSTER_T8112_APSC_HI_OFF       0x7FFF0ULL

#define APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL   (1ULL << 42)
#define APPLE_CLUSTER_PSTATE_BUSY             (1ULL << 31)
#define APPLE_CLUSTER_PSTATE_SET              (1ULL << 25)
#define APPLE_CLUSTER_PSTATE_M2_APSC_DIS      (1ULL << 23)
#define APPLE_CLUSTER_PSTATE_M1_APSC_DIS      (1ULL << 22)
#define APPLE_CLUSTER_PSTATE_DESIRED2_SHIFT   12u
#define APPLE_CLUSTER_PSTATE_DESIRED2_MASK    (0xFULL << APPLE_CLUSTER_PSTATE_DESIRED2_SHIFT)
#define APPLE_CLUSTER_PSTATE_APSC_BUSY        (1ULL << 7)
#define APPLE_CLUSTER_PSTATE_DESIRED1_SHIFT   0u
#define APPLE_CLUSTER_PSTATE_DESIRED1_MASK    (0x1FULL << APPLE_CLUSTER_PSTATE_DESIRED1_SHIFT)

#define APPLE_CLUSTER_APSC_SNOOZE_EN          (1ULL << 40)

/* Cluster MMIO physical base addresses */
#define APPLE_CLUSTER_E0_BASE                 0x210E00000ULL
#define APPLE_CLUSTER_P0_BASE                 0x211E00000ULL
#define APPLE_CLUSTER_P1_BASE                 0x212E00000ULL

/* T6041 PMGR physical bases (from hardware/t6041_mac16_5.h) */
#define APPLE_T6041_PMGR_BASE                 0x502280000ULL
#define APPLE_T6041_PMGR1_BASE                0x502800000ULL

#define APPLE_DVFS_MAX_CLUSTERS               4u
#define APPLE_DVFS_MAX_CORES_PER_CLUSTER      8u
#define APPLE_DVFS_MAX_CPUS                   32u
#define APPLE_DVFS_MAX_PSTATES                20u
#define APPLE_DVFS_SWITCH_TIMEOUT_US          2000u

/* Utilization-driven governor parameters (50 ms tick) */
#define APPLE_DVFS_GOVERNOR_TICK_MS           50u
#define APPLE_DVFS_GOV_TURBO_LOAD_PCT         50u   /* >= 50% cluster util -> instant 100% turbo */
#define APPLE_DVFS_GOV_LOW_LOAD_PCT           15u   /* < 15% cluster util -> decay toward P1 */
#define APPLE_DVFS_GOV_IDLE_HOLD_MS           150u  /* >= 150 ms low load -> step down to P1 */
#define APPLE_PEP_CPU_HINT_AUTO               0xFFFFFFFFu

/* Thermal protection guardrail thresholds (deci-Celsius, 0.1 C units) */
#define APPLE_DVFS_THERMAL_SOFT_DC            950   /*  95.0 C: active-cooled soft step-down */
#define APPLE_DVFS_THERMAL_HARD_DC            1050  /* 105.0 C: active-cooled hard guard floor */
#define APPLE_DVFS_FANLESS_M2_START_DC        850   /*  85.0 C: M1/M2 fanless onset (100%) */
#define APPLE_DVFS_FANLESS_M2_MID_DC          950   /*  95.0 C: M1/M2 fanless 75% */
#define APPLE_DVFS_FANLESS_M2_HIGH_DC         1020  /* 102.0 C: M1/M2 fanless 45% */
#define APPLE_DVFS_FANLESS_HARD_DC            1060  /* 106.0 C: M1/M2 fanless 30% floor */
#define APPLE_DVFS_FANLESS_M4_START_DC        940   /*  94.0 C: M4 fanless onset (100%) */
#define APPLE_DVFS_FANLESS_M4_MID_DC          1020  /* 102.0 C: M4 fanless 75% */
#define APPLE_DVFS_FANLESS_M4_HIGH_DC         1080  /* 108.0 C: M4 fanless 50% */
#define APPLE_DVFS_FANLESS_M4_HARD_DC         1120  /* 112.0 C: M4 fanless 35% floor */
#define APPLE_DVFS_FANLESS_HYST_DC            30    /*   3.0 C: fanless recovery deadband */
#define APPLE_DVFS_THERMAL_HYST_DC            50    /*   5.0 C: active-cooled hysteresis band */
#define APPLE_DVFS_FANLESS_SENSOR_LOSS_PCT    70u   /* Safe 70% balanced clock on fanless SMC loss */

/* Unified EL2 SENR page (0xF4008000) thermal-ceiling & standby-floor handoff.
 * Placed at +0x68/+0x6C/+0x70 (first free aligned DWORDs after DCP_CTRL @ +0x64;
 * older m1n1 returns 0 on read and ignores writes for 100% backward compatibility). */
#define APPLE_EL2_SENR_MMIO_PA                     0xF4008000ULL
#define APPLE_EL2_SENR_MMIO_SIZE                   0x1000u
#define APPLE_EL2_SENR_SCAP_OFF                    0x0Cu
#define APPLE_EL2_SENR_MAGIC_MASK                  0xFFFF0000u
#define APPLE_EL2_SENR_MAGIC_VAL                   0x424C0000u
#define APPLE_EL2_SENR_THERM_CAP_PCT_OFF           0x68u /* RW DWORD: 0..100 thermal ceiling % */
#define APPLE_EL2_SENR_STANDBY_FLOOR_OFF           0x6Cu /* RW DWORD: 0/1 standby P1 floor clamp */
#define APPLE_EL2_SENR_CAPS_OFF                    0x70u /* RO DWORD: bit 0 = EL2 owns thermal+standby */
#define APPLE_EL2_SENR_CAP_CPPC_OWNS_THERM_STANDBY (1u << 0)

/* ==========================================================================
 * Status Codes & Thermal Guard State
 * ========================================================================== */
typedef enum {
    APPLE_DVFS_OK              = 0,
    APPLE_DVFS_ERR_INVALID_ARG = -1,
    APPLE_DVFS_ERR_UNSUPPORTED = -2,
    APPLE_DVFS_ERR_TIMEOUT     = -3,
    APPLE_DVFS_ERR_RANGE       = -4,
    APPLE_DVFS_ERR_NOT_INIT    = -5,
    APPLE_DVFS_ERR_HW_FAULT    = -6
} apple_dvfs_status_t;

typedef enum {
    APPLE_DVFS_THERMAL_NORMAL        = 0,
    APPLE_DVFS_THERMAL_SOFT_THROTTLE = 1, /* >= 95.0 C */
    APPLE_DVFS_THERMAL_HARD_GUARD    = 2  /* >= 105.0 C or sensor loss */
} apple_dvfs_thermal_zone_t;

/* ==========================================================================
 * CPU C-States (Windows PoFx Processor Idle States -> ARM64 WFI / Deep Idle)
 * ========================================================================== */
typedef enum {
    APPLE_CSTATE_C0_ACTIVE    = 0, /* Running */
    APPLE_CSTATE_C1_WFI       = 1, /* Core clock-gated WFI (1 us latency) */
    APPLE_CSTATE_C2_RETENTION = 2, /* Core retention / APSC snooze (25 us latency) */
    APPLE_CSTATE_C3_POWERDOWN = 3  /* Cluster deep power-down / rail sleep (150 us latency) */
} apple_cstate_t;

typedef struct {
    apple_cstate_t state;
    uint32_t       latency_100ns;    /* Exit latency in Windows 100ns units */
    uint32_t       residency_100ns;  /* Minimum break-even residency in 100ns units */
    bool           cluster_coordinated;
} apple_cstate_desc_t;

/* ==========================================================================
 * Cluster Static Topology & DVFS OPP Profile
 * ========================================================================== */
typedef struct {
    const char *name;
    uint64_t    mmio_base;
    uint32_t    core_count;
    bool        is_pcluster;
    uint32_t    min_pstate;
    uint32_t    max_pstate;
    uint32_t    apsc_pstate;
    uint32_t    default_pstate;  /* Target boot P-state (100% native turbo) */
    uint32_t    min_freq_mhz;
    uint32_t    max_freq_mhz;
    uint32_t    opp_count;       /* Number of populated OPP entries (index 0 -> min_pstate) */
    uint32_t    opp_freq_mhz[APPLE_DVFS_MAX_PSTATES];
} apple_cluster_desc_t;

typedef struct {
    apple_soc_id_t       soc_id;
    const char          *soc_name;
    uint32_t             cluster_count;
    uint32_t             total_cores;
    bool                 uses_desired2;     /* M1/T8103 writes DESIRED2 + DESIRED1 */
    bool                 uses_m2_apsc_bit;  /* M2/M3/M4 use BIT(23); M1 uses BIT(22) */
    bool                 skip_misc_440f8;      /* T6040/T6041/T8132 SError on 0x440f8 write */
    bool                 preserve_fw_ctrl_bits;/* T8132/T604x: never clear BIT(23) or set BIT(42) */
    bool                 step_up_only;         /* Ramp up +1 P-state at a time; jump directly down (M4+) */
    uint32_t             boot_cpu_idx;         /* ACPI _UID of BSP (Win CPU 0): 6 on T8132, 0 elsewhere */
    bool                 has_active_cooling;
    uint32_t             default_fan_count;
    apple_cluster_desc_t clusters[APPLE_DVFS_MAX_CLUSTERS];
} apple_soc_dvfs_profile_t;

/* ==========================================================================
 * Freestanding MMIO Abstraction (Injectable for Windows Kernel / Host Tests)
 * ========================================================================== */
typedef struct {
    uint64_t (*read64)(void *ctx, uint32_t cluster_idx, uint64_t offset);
    void     (*write64)(void *ctx, uint32_t cluster_idx, uint64_t offset, uint64_t val);
    void     (*udelay)(void *ctx, uint32_t usec);
    void     *ctx;
    /* Optional: returns mapped MMIO aperture length for cluster_idx (0 = unmapped).
     * When NULL, assumes legacy full aperture (for unit tests). */
    uint64_t (*region_size)(void *ctx, uint32_t cluster_idx);
} apple_dvfs_mmio_ops_t;

typedef struct {
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t offset, uint32_t val);
    void     *ctx;
} apple_dvfs_senr_ops_t;

/* ==========================================================================
 * Per-Cluster Runtime State
 * ========================================================================== */
typedef struct {
    apple_cluster_desc_t desc;
    uint32_t             requested_perf_pct;   /* Last OS PoFx/governor requested perf (0..100) */
    uint32_t             thermal_ceiling_pct;  /* Thermal throttle ceiling (0..100, default 100) */
    uint32_t             effective_perf_pct;   /* min(requested, thermal_ceiling) */
    uint32_t             target_pstate;        /* Desired P-state when active */
    uint32_t             current_pstate;       /* Last programmed hardware P-state */
    uint32_t             active_core_mask;     /* Bitmask of cores currently in C0 */
    apple_cstate_t       core_cstates[APPLE_DVFS_MAX_CORES_PER_CLUSTER];
    apple_cstate_t       cluster_cstate;       /* Coordinated cluster C-state */
    bool                 in_deep_idle;         /* True when parked at apsc_pstate */
    bool                 mmio_available;       /* False if cluster MMIO bank is absent/unmapped */
    bool                 extended_mmio_ready;  /* True if expanded 0x80000 MMIO span is mapped */
    bool                 warm_attached;        /* True if APSC was already enabled by bootloader */
    uint32_t             last_load_pct;        /* Last observed utilization for governor */
    uint32_t             low_load_ms;          /* Consecutive ms spent below LOW_LOAD_PCT */
    uint64_t             transition_count;
    /* PR #90 / PR #118 hardening: dominated-OPP skip mask, per-core SW_ANY votes, fail-stop latch */
    uint32_t             skip_state_mask;      /* Bitmask (1u << pstate) of dominated OPPs to skip */
    uint32_t             core_desired_perf_pct[APPLE_DVFS_MAX_CORES_PER_CLUSTER];
    uint32_t             core_desired_mask;    /* Bitmask of cores with active SW_ANY perf votes */
    bool                 adt_opp_applied;      /* True once live ADT voltage-states OPP table applied */
    bool                 faulted;              /* Per-cluster fail-stop latch on BUSY timeout / readback error */
    uint32_t             pre_clamp_pstate;     /* Saved HW P-state before EL1 thermal clamp (older m1n1 recovery) */
    bool                 thermal_clamped;      /* True while EL1 clamped CLUSTER_PSTATE under EL2 CPPC */
    uint32_t             pre_standby_pstate;   /* Saved HW P-state before standby floor (older m1n1 recovery) */
    uint32_t             pre_standby_perf_pct; /* Saved perf % before standby floor (legacy EL1 mode) */
    bool                 standby_clamped;      /* True while standby P1 floor is active on this cluster */
} apple_cluster_state_t;

/* ==========================================================================
 * 64-Bit PEPHANDLE -> Logical CPU Context Table (No Pointer Truncation!)
 * ========================================================================== */
typedef struct {
    uint64_t handle;       /* Full 64-bit PEPHANDLE (never truncated to 32-bit!) */
    uint32_t cpu_index;    /* Logical CPU index 0..N-1 */
    uint32_t cluster_idx;  /* Resolved cluster index */
    uint32_t core_idx;     /* Resolved core index within cluster */
    bool     in_use;
} apple_pep_proc_entry_t;

typedef struct {
    apple_pep_proc_entry_t entries[APPLE_DVFS_MAX_CPUS];
    uint32_t               count;
    uint32_t               total_cpus;
} apple_pep_proc_table_t;

/* ==========================================================================
 * Per-CPU Utilization Delta Tracker (Windows NT 100ns Idle/Kernel/User)
 * ========================================================================== */
typedef struct {
    uint64_t idle_100ns;
    uint64_t kernel_100ns; /* Includes idle_100ns per Windows SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION */
    uint64_t user_100ns;
} apple_cpu_time_sample_t;

typedef struct {
    apple_cpu_time_sample_t prev[APPLE_DVFS_MAX_CPUS];
    uint32_t                cpu_count;
    bool                    has_prev;
} apple_dvfs_util_tracker_t;

/* ==========================================================================
 * DVFS / PEP Controller Instance
 * ========================================================================== */
typedef struct {
    apple_soc_dvfs_profile_t  profile;
    apple_dvfs_mmio_ops_t     ops;
    apple_cluster_state_t     clusters[APPLE_DVFS_MAX_CLUSTERS];
    uint32_t                  global_thermal_ceiling_pct;
    apple_dvfs_thermal_zone_t thermal_zone;
    int32_t                   last_temp_dc;
    int32_t                   fanless_effective_peak_dc;
    bool                      fanless_throttling;
    bool                      el2_cppc_coexist;         /* Attached passively under EL2 CPPC v3 */
    bool                      el2_owns_thermal_standby; /* EL2 SENR_CAPS bit 0 advertised */
    apple_dvfs_senr_ops_t     senr_ops;                 /* Optional 0xF4008000 SENR page ops */
    bool                      standby_floor_active;
    bool                      initialized;
} apple_dvfs_pep_t;

/* ==========================================================================
 * Public API
 * ========================================================================== */

/* Query static SoC DVFS profile (returns NULL if unsupported). */
const apple_soc_dvfs_profile_t *apple_dvfs_get_soc_profile(apple_soc_id_t soc_id);

/* Detect SoC ID from ARM64 MIDR PartNum, mapped cluster count, and active CPU count. */
apple_soc_id_t apple_dvfs_detect_soc(uint32_t midr_part,
                                     uint32_t cluster_count,
                                     uint32_t cpu_count);

/* Initialize the multi-SoC DVFS engine and program default (native turbo) cluster P-states. */
apple_dvfs_status_t apple_dvfs_init(apple_dvfs_pep_t *pep,
                                    apple_soc_id_t soc_id,
                                    const apple_dvfs_mmio_ops_t *ops);

/* Passively attach to clusters without writing CLUSTER_PSTATE (for EL2 CPPC v3 coexistence). */
apple_dvfs_status_t apple_dvfs_init_passive(apple_dvfs_pep_t *pep,
                                            apple_soc_id_t soc_id,
                                            const apple_dvfs_mmio_ops_t *ops);

/* Bind EL2 SENR MMIO page (0xF4008000) and probe SENR_CAPS bit 0 (+0x70).
 * Returns true iff EL2 CPPC owns thermal ceiling (+0x68) & standby floor (+0x6C). */
bool apple_dvfs_bind_el2_senr(apple_dvfs_pep_t *pep,
                              const apple_dvfs_senr_ops_t *senr_ops);

/* Query whether EL2 CPPC owns thermal ceiling & standby floor (zero EL1 CLUSTER_PSTATE writes). */
bool apple_dvfs_el2_owns_thermal_standby(const apple_dvfs_pep_t *pep);

/* Enter or exit Modern Standby P1 floor (uses EL2 SENR +0x6C when owned, else clean HW restore). */
apple_dvfs_status_t apple_dvfs_set_standby_floor(apple_dvfs_pep_t *pep, bool clamp_floor);

/* Pure mapping helpers: Windows PoFx 0..100% <-> hardware P-state & exact OPP MHz. */
uint32_t apple_dvfs_perf_pct_to_pstate(const apple_cluster_desc_t *desc, uint32_t perf_pct);
uint32_t apple_dvfs_pstate_to_perf_pct(const apple_cluster_desc_t *desc, uint32_t pstate);
uint32_t apple_dvfs_pstate_to_freq_mhz(const apple_cluster_desc_t *desc, uint32_t pstate);
uint32_t apple_dvfs_mhz_to_pstate(const apple_cluster_desc_t *desc,
                                  uint32_t skip_state_mask,
                                  uint32_t freq_mhz);

/* PR #90: Plan next hardware P-state step (+1 skipping skip_state_mask when step_up_only, direct jump down). */
bool apple_dvfs_plan_next_step(const apple_dvfs_pep_t *pep,
                               uint32_t cluster_idx,
                               uint32_t current_pstate,
                               uint32_t target_pstate,
                               uint32_t *out_next_pstate);

/* PR #90: Verify CLUSTER_PSTATE readback (BUSY clear, DESIRED1 matches, no control-bit corruption). */
bool apple_dvfs_verify_pstate_readback(const apple_dvfs_pep_t *pep,
                                       uint64_t before_reg,
                                       uint64_t after_reg,
                                       uint32_t expected_pstate);

/*
 * PR #90: Validate and apply live ADT /arm-io/pmgr voltage-states*-sram [freq, mv] pairs.
 * Accepts either Hz (> 10 MHz raw) or kHz (<= 10 MHz raw), caps max_pstate to live ADT length,
 * computes dominated-OPP skip_state_mask, trims dominated tail states, and clamps active state.
 */
apple_dvfs_status_t apple_dvfs_apply_adt_opp_pairs(apple_dvfs_pep_t *pep,
                                                   uint32_t cluster_idx,
                                                   const uint32_t *raw_pairs,
                                                   uint32_t pair_count);

/* Low-level hardware P-state write + CLUSTER_PSTATE_BUSY poll (bounded timeout). */
apple_dvfs_status_t apple_dvfs_set_pstate_raw(apple_dvfs_pep_t *pep,
                                              uint32_t cluster_idx,
                                              uint32_t pstate);

/* Read back current hardware P-state from CLUSTER_PSTATE register (or software cache if unmapped). */
apple_dvfs_status_t apple_dvfs_read_pstate_raw(const apple_dvfs_pep_t *pep,
                                               uint32_t cluster_idx,
                                               uint32_t *out_pstate);

/* Windows PoFx cluster-wide perf setter (0..100% scale; overrides per-core SW_ANY votes). */
apple_dvfs_status_t apple_dvfs_set_cluster_perf_pct(apple_dvfs_pep_t *pep,
                                                    uint32_t cluster_idx,
                                                    uint32_t perf_pct);

/*
 * PR #118: Per-core SW_ANY active-sibling P-state aggregation (PEP_NOTIFY_PPM_PERF_SET).
 * Records the calling core's desired perf, marks it active (C0), and programs the cluster
 * to max(desired) across all active (!idle) voting siblings so an idle/low-load sibling
 * can never drag down a saturated sibling during single-thread or DWM/game bursts.
 */
apple_dvfs_status_t apple_dvfs_set_core_perf_pct(apple_dvfs_pep_t *pep,
                                                 uint32_t cluster_idx,
                                                 uint32_t core_idx,
                                                 uint32_t perf_pct);

apple_dvfs_status_t apple_dvfs_set_cpu_perf_pct(apple_dvfs_pep_t *pep,
                                                uint32_t cpu_index,
                                                uint32_t perf_pct);

apple_dvfs_status_t apple_dvfs_set_core_perf_mhz(apple_dvfs_pep_t *pep,
                                                 uint32_t cluster_idx,
                                                 uint32_t core_idx,
                                                 uint32_t freq_mhz);

uint32_t apple_dvfs_get_cluster_sw_any_perf_pct(const apple_dvfs_pep_t *pep,
                                                uint32_t cluster_idx);

/* Boost all clusters to 100% native turbo (still respects active thermal ceilings). */
apple_dvfs_status_t apple_dvfs_boost_all_turbo(apple_dvfs_pep_t *pep);

/* Dynamic utilization-driven governor step for one cluster (default 50 ms tick). */
apple_dvfs_status_t apple_dvfs_governor_step(apple_dvfs_pep_t *pep,
                                             uint32_t cluster_idx,
                                             uint32_t load_pct);

/* Dynamic utilization-driven governor tick with explicit elapsed milliseconds (dt_ms). */
apple_dvfs_status_t apple_dvfs_governor_tick(apple_dvfs_pep_t *pep,
                                             uint32_t cluster_idx,
                                             uint32_t load_pct,
                                             uint32_t dt_ms);

/* Reset per-CPU cumulative time sample tracker before first 50 ms governor tick. */
void apple_dvfs_util_tracker_init(apple_dvfs_util_tracker_t *tracker);

/*
 * Compute per-CPU busy percentages from Windows-format cumulative counters,
 * aggregate peak load per cluster, and drive apple_dvfs_governor_tick().
 * First call primes baseline counters without modifying cluster P-states.
 */
apple_dvfs_status_t apple_dvfs_util_sample_and_govern(
    apple_dvfs_pep_t *pep,
    apple_dvfs_util_tracker_t *tracker,
    const apple_cpu_time_sample_t *samples,
    uint32_t sample_count,
    uint32_t dt_ms,
    uint32_t out_cluster_load_pct[APPLE_DVFS_MAX_CLUSTERS]);

/* Resolve logical CPU index 0..N-1 to (cluster_idx, core_idx). */
bool apple_dvfs_resolve_cpu_topology(const apple_dvfs_pep_t *pep,
                                     uint32_t cpu_index,
                                     uint32_t *out_cluster,
                                     uint32_t *out_core);

/* 64-bit PEPHANDLE -> CPU index lookup table (eliminates 64->32 pointer truncation). */
void apple_pep_proc_table_init(apple_pep_proc_table_t *table, const apple_dvfs_pep_t *pep);

bool apple_pep_proc_table_register(apple_pep_proc_table_t *table,
                                   const apple_dvfs_pep_t *pep,
                                   uint64_t handle,
                                   uint32_t cpu_index,
                                   uint32_t *out_cluster,
                                   uint32_t *out_core);

bool apple_pep_proc_table_lookup(const apple_pep_proc_table_t *table,
                                 uint64_t handle,
                                 uint32_t *out_cpu_index,
                                 uint32_t *out_cluster,
                                 uint32_t *out_core);

bool apple_pep_proc_table_bind_hint(apple_pep_proc_table_t *table,
                                    const apple_dvfs_pep_t *pep,
                                    uint64_t handle,
                                    uint32_t cpu_hint,
                                    uint32_t *out_cpu_index,
                                    uint32_t *out_cluster,
                                    uint32_t *out_core);

bool apple_pep_proc_table_unregister(apple_pep_proc_table_t *table, uint64_t handle);

/* Per-cluster or global thermal ceiling clamp (0..100%), immediately re-applying P-states. */
apple_dvfs_status_t apple_dvfs_set_cluster_thermal_ceiling(apple_dvfs_pep_t *pep,
                                                           uint32_t cluster_idx,
                                                           uint32_t ceiling_pct);

apple_dvfs_status_t apple_dvfs_set_global_thermal_ceiling(apple_dvfs_pep_t *pep,
                                                          uint32_t ceiling_pct);

/*
 * Downward-only thermal ceiling enforcement for EL2 CPPC v3 coexistence:
 *   - ceiling_pct >= 100%: zero MMIO accesses (leaves CLUSTER_PSTATE owned by EL2 CPPC v3).
 *   - ceiling_pct <  100%: clamps any cluster currently running above cap_pstate downward,
 *                          never boosting an idle cluster upward.
 */
apple_dvfs_status_t apple_dvfs_clamp_thermal_ceiling(apple_dvfs_pep_t *pep,
                                                     uint32_t ceiling_pct);

/* Two-tier thermal guardrail (>= 95 C soft throttle, >= 105 C hard guard, hysteresis). */
apple_dvfs_status_t apple_dvfs_apply_thermal_temp(apple_dvfs_pep_t *pep,
                                                  int32_t temp_deci_c,
                                                  bool sensor_failed);

/* Evaluate two-tier thermal guardrail hysteresis state and return ceiling_pct without MMIO writes. */
uint32_t apple_dvfs_eval_thermal_temp(apple_dvfs_pep_t *pep,
                                      int32_t temp_deci_c,
                                      bool sensor_failed);

/* WFI / Deep-Idle C-state coordination for Windows PoFx PEP. */
apple_cstate_t apple_dvfs_select_cstate(uint32_t latency_limit_100ns,
                                        uint32_t expected_residency_100ns);

apple_dvfs_status_t apple_dvfs_core_idle_enter(apple_dvfs_pep_t *pep,
                                               uint32_t cluster_idx,
                                               uint32_t core_idx,
                                               apple_cstate_t req_state,
                                               apple_cstate_t *out_granted);

apple_dvfs_status_t apple_dvfs_core_idle_exit(apple_dvfs_pep_t *pep,
                                              uint32_t cluster_idx,
                                              uint32_t core_idx);

/* Query C-state table descriptors (returns number of entries written). */
uint32_t apple_dvfs_get_cstate_table(apple_cstate_desc_t *out_table, uint32_t max_entries);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_DVFS_PEP_H_ */
