/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Windows 11 ARM64 Modern Standby (S0ix / DRIPS) &
 * Lid-Closed Ultra-Low-Power Sleep Core Engine
 *
 * Pure freestanding C11 (zero libc, zero FPU/FP regs, zero Windows headers,
 * zero bare _Static_assert — MSVC-safe compile-time asserts only).
 *
 * Implements:
 *   - EL2 SMCCC64 hypercall ABI: HV_WIN_HVC_SLEEP_CTRL (0xC6000037)
 *       OP 0: GET_CAPS          (query EL2 sleep/wake capabilities bitmask)
 *       OP 1: ENTER_STANDBY     (arg1=level 1..3, arg2=wake_mask)
 *       OP 2: EXIT_STANDBY      (restore display/shadow-FB, return wake+residency)
 *       OP 3: QUERY_STATUS      (live lid, level, wake_reason, deep-idle residency)
 *       OP 4: SET_DISPLAY_POWER (0=blank+BL off+pause FB, 1=unblank+restore)
 *       OP 5: PULSE_PWRBTN      (inject HV_WIN_BL_EVT_PWRBTN + GED0 SPI 716 -> Notify PWRB 0x80)
 *   - Deterministic sleep state machine:
 *       ACTIVE -> DISPLAY_OFF -> STANDBY_LIGHT -> STANDBY_DRIPS -> WAKING -> ACTIVE
 *   - Debounced lid edge detection (SMC MSLD + instant 0x7203/0x7201 + OS LIDSWITCH)
 *   - Automatic keyboard backlight fade-off & restore
 *   - CPU cluster DVFS P1 floor clamp during standby & immediate boost restore on wake
 *   - Integer-only SMC battery power-drain telemetry (entry/exit mAh, avg mW)
 *   - Graceful SMCCC_NOT_SUPPORTED (~0ULL) fallback when running on older m1n1 EL2
 */

#ifndef APPLE_SLEEP_CORE_H_
#define APPLE_SLEEP_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * EL2 SMCCC64 Hypercall ABI: HV_WIN_HVC_SLEEP_CTRL (0xC6000037)
 * ========================================================================== */
#define HV_WIN_HVC_SLEEP_CTRL                   0xC6000037ULL
#define APPLE_SLEEP_HVC_FID                     HV_WIN_HVC_SLEEP_CTRL

/* Standard ARM SMCCC64 negative error sentinel */
#define APPLE_SLEEP_SMCCC_NOT_SUPPORTED         0xFFFFFFFFFFFFFFFFULL
#define APPLE_SLEEP_SMCCC_ERR_BIT               (1ULL << 63)

/* HV_WIN_HVC_SLEEP_CTRL operation codes (passed in X1) */
#define APPLE_SLEEP_OP_GET_CAPS                 0u
#define APPLE_SLEEP_OP_ENTER_STANDBY            1u
#define APPLE_SLEEP_OP_EXIT_STANDBY             2u
#define APPLE_SLEEP_OP_QUERY_STATUS             3u
#define APPLE_SLEEP_OP_SET_DISPLAY_POWER        4u
#define APPLE_SLEEP_OP_PULSE_PWRBTN             5u
#define APPLE_SLEEP_HVC_OP_PULSE_PWRBTN         5u

/* Flags passed in X2 for APPLE_SLEEP_OP_EXIT_STANDBY */
#define APPLE_SLEEP_EXIT_FLAG_KEEP_DARK         (1u << 0)  /* Dark-wake: exit standby without unblanking display */

/* EL2 Sleep Capabilities bitmask (returned by APPLE_SLEEP_OP_GET_CAPS) */
#define APPLE_SLEEP_CAP_DEEP_WFI_RETENTION      (1u << 0)  /* CYC_OVRD deep-WFI core retention */
#define APPLE_SLEEP_CAP_DISPLAY_BLANK           (1u << 1)  /* Hardware DCP/backlight blank/unblank */
#define APPLE_SLEEP_CAP_FB_BLIT_PAUSE           (1u << 2)  /* 60 FPS shadow-FB blitter pause */
#define APPLE_SLEEP_CAP_SMC_LID_WAKE            (1u << 3)  /* SMC lid-open wake injection */
#define APPLE_SLEEP_CAP_PWRBTN_WAKE             (1u << 4)  /* Power button wake injection */
#define APPLE_SLEEP_CAP_KB_WAKE                 (1u << 5)  /* Keyboard/trackpad wake injection */
#define APPLE_SLEEP_CAP_PMGR_IDLE_GATING        (1u << 6)  /* Non-essential PMGR domain idle gating */
#define APPLE_SLEEP_CAP_GED_IRQ_716             (1u << 7)  /* Virtual ACPI GED0 SPI 716 injection */
#define APPLE_SLEEP_CAP_TETHERED_USB0_SAFE      (1u << 8)  /* USB-C Port 0 preserved in tethered mode */
#define APPLE_SLEEP_CAP_USB_WAKE                (1u << 9)  /* USB-C xHCI remote-wake IRQ armed */
#define APPLE_SLEEP_CAP_WOWLAN_WAKE             (1u << 10) /* Wi-Fi WoWLAN wake IRQ armed */
#define APPLE_SLEEP_CAP_M4_DCP_SLEEP            (1u << 11) /* M4 DCP hardware panel sleep */

/* Standby depth levels (passed in X2 for APPLE_SLEEP_OP_ENTER_STANDBY) */
#define APPLE_SLEEP_LEVEL_NONE                  0u
#define APPLE_SLEEP_LEVEL_DISPLAY_OFF           1u
#define APPLE_SLEEP_LEVEL_LIGHT_STANDBY         2u
#define APPLE_SLEEP_LEVEL_DEEP_DRIPS            3u

/* Wake source / reason bitmask (passed in X3 for ENTER_STANDBY, returned on EXIT/QUERY) */
#define APPLE_SLEEP_WAKE_NONE                   0u
#define APPLE_SLEEP_WAKE_LID_OPEN               (1u << 0)
#define APPLE_SLEEP_WAKE_PWRBTN                 (1u << 1)
#define APPLE_SLEEP_WAKE_KEYBOARD               (1u << 2)
#define APPLE_SLEEP_WAKE_AC_PLUG                (1u << 3)
#define APPLE_SLEEP_WAKE_DISPLAY_ON             (1u << 4)
#define APPLE_SLEEP_WAKE_OS_EPOCH_EXIT          (1u << 5)
#define APPLE_SLEEP_WAKE_HOST_REQUEST           (1u << 6)
#define APPLE_SLEEP_WAKE_EL2_IRQ                (1u << 7)
#define APPLE_SLEEP_WAKE_USB_XHCI               (1u << 8)
#define APPLE_SLEEP_WAKE_WOWLAN                 (1u << 9)

#define APPLE_SLEEP_WAKE_DEFAULT_MASK \
    (APPLE_SLEEP_WAKE_LID_OPEN | APPLE_SLEEP_WAKE_PWRBTN | \
     APPLE_SLEEP_WAKE_KEYBOARD | APPLE_SLEEP_WAKE_AC_PLUG | \
     APPLE_SLEEP_WAKE_USB_XHCI | APPLE_SLEEP_WAKE_WOWLAN)

/*
 * Packed 64-bit SMCCC64 X0 return encoding (bit 63 == 0 guarantees zero
 * collision with SMCCC negative error codes such as -1 = 0xFFFFFFFFFFFFFFFF):
 *
 * EXIT_STANDBY return:
 *   [15:0]  = wake_reason bitmask (APPLE_SLEEP_WAKE_*)
 *   [62:16] = EL2 standby residency in microseconds (47-bit, up to ~4.46 years)
 *   [63]    = 0 (success)
 *
 * QUERY_STATUS return:
 *   [0]     = live lid_closed (0 = open, 1 = closed; SMC MSLD polarity)
 *   [3:1]   = current EL2 standby level (APPLE_SLEEP_LEVEL_*)
 *   [15:4]  = last/active wake_reason bitmask (12 bits, APPLE_SLEEP_WAKE_*)
 *   [62:16] = cumulative EL2 deep-idle residency in microseconds (47-bit)
 *   [63]    = 0 (success)
 */
#define APPLE_SLEEP_EXIT_WAKE_MASK              0xFFFFULL
#define APPLE_SLEEP_EXIT_RES_SHIFT              16u
#define APPLE_SLEEP_EXIT_RES_MASK               0x7FFFFFFFFFFFULL

#define APPLE_SLEEP_EXIT_PACK(wake_mask, res_us) \
    (((uint64_t)(wake_mask) & APPLE_SLEEP_EXIT_WAKE_MASK) | \
     (((uint64_t)(res_us) & APPLE_SLEEP_EXIT_RES_MASK) << APPLE_SLEEP_EXIT_RES_SHIFT))

#define APPLE_SLEEP_STATUS_LID_BIT              (1ULL << 0)
#define APPLE_SLEEP_STATUS_LEVEL_SHIFT          1u
#define APPLE_SLEEP_STATUS_LEVEL_MASK           0x7ULL
#define APPLE_SLEEP_STATUS_WAKE_SHIFT           4u
#define APPLE_SLEEP_STATUS_WAKE_MASK            0xFFFULL
#define APPLE_SLEEP_STATUS_RES_SHIFT            16u
#define APPLE_SLEEP_STATUS_RES_MASK             0x7FFFFFFFFFFFULL

#define APPLE_SLEEP_STATUS_PACK(lid_closed, level, wake_mask, res_us) \
    (((lid_closed) ? APPLE_SLEEP_STATUS_LID_BIT : 0ULL) | \
     (((uint64_t)(level) & APPLE_SLEEP_STATUS_LEVEL_MASK) << APPLE_SLEEP_STATUS_LEVEL_SHIFT) | \
     (((uint64_t)(wake_mask) & APPLE_SLEEP_STATUS_WAKE_MASK) << APPLE_SLEEP_STATUS_WAKE_SHIFT) | \
     (((uint64_t)(res_us) & APPLE_SLEEP_STATUS_RES_MASK) << APPLE_SLEEP_STATUS_RES_SHIFT))

/* SMC async lid notification prefixes:
 *   0x7203xxxx = real Apple Silicon SMC_EV_LID (low byte 1=closed, 0=open)
 *   0x720100xx = legacy lid notification (subtype 0x00 only; 0x720106xx is BTN_TOUCHID) */
#define APPLE_SLEEP_SMC_NOTE_LID_PREFIX         0x7201u
#define APPLE_SLEEP_SMC_NOTE_LID_EVENT_PREFIX   0x7203u

/* Defaults */
#define APPLE_SLEEP_DEFAULT_LID_DEBOUNCE_MS     150u
#define APPLE_SLEEP_DEFAULT_SLEEP_FADE_MS       150u
#define APPLE_SLEEP_DEFAULT_WAKE_FADE_MS        300u
#define APPLE_SLEEP_DEFAULT_VOLTAGE_MV          11400u /* Nominal 3S Apple laptop pack voltage */
#define APPLE_SLEEP_DEFAULT_DISPLAY_PCT         80u

/* Policy flags (configurable via IOCTL_APPLE_POWER_SET_SLEEP_POLICY) */
#define APPLE_SLEEP_POLICY_LID_STANDBY_EN       (1u << 0) /* Legacy/opt-in: force immediate STANDBY_DRIPS on lid close (bypasses OS policy) */
#define APPLE_SLEEP_POLICY_EPOCH_STANDBY_EN     (1u << 1) /* OS Low-Power Epoch enters standby (DEEP_DRIPS when lid closed) */
#define APPLE_SLEEP_POLICY_DISPLAY_BLANK_EN     (1u << 2) /* Blank display + BL off on standby */
#define APPLE_SLEEP_POLICY_DVFS_CLAMP_EN        (1u << 3) /* Clamp CPU DVFS to P1 in standby */
#define APPLE_SLEEP_POLICY_KBD_BL_OFF_EN        (1u << 4) /* Fade kbd backlight to 0 on lid close / standby */
#define APPLE_SLEEP_POLICY_DEEP_ON_EPOCH        (1u << 5) /* Use DEEP_DRIPS on OS epoch even lid open */
#define APPLE_SLEEP_POLICY_WAKE_ON_AC_PLUG      (1u << 6) /* Wake on AC adapter plug edge */

/* Default policy omits APPLE_SLEEP_POLICY_LID_STANDBY_EN so SMC 0x7203 / lid close
 * updates LIDC=1 (GED0 -> LID0), records lid telemetry, and fades kbd BL off while
 * letting Windows' GUID_CONSOLE_DISPLAY_STATE / GUID_LOW_POWER_EPOCH drive
 * OP_ENTER_STANDBY(DEEP_DRIPS) cleanly (honoring Windows "Do Nothing on lid close"). */
#define APPLE_SLEEP_POLICY_DEFAULT_FLAGS \
    (APPLE_SLEEP_POLICY_EPOCH_STANDBY_EN | \
     APPLE_SLEEP_POLICY_DISPLAY_BLANK_EN | \
     APPLE_SLEEP_POLICY_DVFS_CLAMP_EN | \
     APPLE_SLEEP_POLICY_KBD_BL_OFF_EN | \
     APPLE_SLEEP_POLICY_WAKE_ON_AC_PLUG)

/* Windows GUID_CONSOLE_DISPLAY_STATE values */
#define APPLE_DISPLAY_STATE_OFF                 0u
#define APPLE_DISPLAY_STATE_ON                  1u
#define APPLE_DISPLAY_STATE_DIMMED              2u

/* ==========================================================================
 * Status Codes & Sleep State Machine
 * ========================================================================== */
typedef enum {
    APPLE_SLEEP_OK              = 0,
    APPLE_SLEEP_ERR_INVALID_ARG = -1,
    APPLE_SLEEP_ERR_NOT_INIT    = -2,
    APPLE_SLEEP_ERR_REENTRANT   = -3,
    APPLE_SLEEP_ERR_POLICY_OFF  = -4
} apple_sleep_status_t;

typedef enum {
    APPLE_SLEEP_STATE_ACTIVE        = 0,
    APPLE_SLEEP_STATE_DISPLAY_OFF   = 1,
    APPLE_SLEEP_STATE_STANDBY_LIGHT = 2,
    APPLE_SLEEP_STATE_STANDBY_DRIPS = 3,
    APPLE_SLEEP_STATE_WAKING        = 4
} apple_sleep_state_t;

/* ==========================================================================
 * Battery Snapshot, Policy, EL2 Status, and Platform Callbacks
 * ========================================================================== */
typedef struct {
    uint32_t remaining_mah;  /* Remaining charge in mAh (0 if unavailable) */
    uint32_t remaining_mwh;  /* Remaining energy in mWh (optional fallback if mAh == 0) */
    uint32_t voltage_mv;     /* Pack voltage in mV */
    int32_t  current_ma;     /* Signed battery current in mA (< 0 discharging) */
    int32_t  rate_mw;        /* Signed instantaneous power in mW (< 0 discharging) */
    bool     ac_online;      /* True if AC power is connected */
    bool     valid;          /* True if sample came from live SMC telemetry */
} apple_sleep_batt_sample_t;

typedef struct {
    uint32_t flags;          /* Bitmask of APPLE_SLEEP_POLICY_* */
    uint32_t wake_mask;      /* Bitmask of APPLE_SLEEP_WAKE_* */
    uint32_t lid_debounce_ms;/* Debounce window for polled MSLD (default 150 ms) */
    uint16_t sleep_fade_ms;  /* Keyboard backlight fade-off duration in ms */
    uint16_t wake_fade_ms;   /* Keyboard backlight fade-on duration in ms */
} apple_sleep_policy_t;

typedef struct {
    bool     valid;
    bool     lid_closed;
    uint32_t standby_level;
    uint32_t wake_reason;
    uint64_t deep_idle_residency_us;
} apple_sleep_el2_status_t;

/*
 * Injectable platform operations (bridged to ARM64 HVC, BlMmio, SMC, and PEP
 * in Windows KMDF, and mocked in Tier 1 host unit tests).
 */
typedef struct {
    /* Optional EL2 SMCCC64 HVC call: X0=fid, X1=op, X2=arg1, X3=arg2 -> X0.
     * Return APPLE_SLEEP_SMCCC_NOT_SUPPORTED (~0ULL) if unsupported by EL2. */
    uint64_t (*hvc_call)(void *ctx, uint64_t fid, uint64_t op, uint64_t arg1, uint64_t arg2);

    /* Optional keyboard backlight suspend/resume (fade to 0 / restore saved level). */
    void (*set_kbd_backlight_suspend)(void *ctx, bool suspend, uint16_t fade_ms);

    /* Optional CPU DVFS P1 floor clamp (true = clamp P1 + pause governor, false = restore). */
    void (*set_dvfs_standby_floor)(void *ctx, bool clamp_floor);

    /* Optional BlMmio display brightness fallback when EL2 HVC display blank is unsupported.
     * get_display_bl returns current brightness (0..100, or negative if unavailable). */
    int32_t (*get_display_bl)(void *ctx);
    void    (*set_display_bl)(void *ctx, uint32_t pct);

    void *ctx;
} apple_sleep_platform_ops_t;

/* ==========================================================================
 * Live Sleep / Modern Standby Telemetry Snapshot (Integer-Only)
 * ========================================================================== */
typedef struct {
    uint32_t state;                  /* apple_sleep_state_t */
    uint32_t standby_level;          /* Current APPLE_SLEEP_LEVEL_* */
    uint32_t el2_caps;               /* Capabilities bitmask from EL2 GET_CAPS */
    uint32_t policy_flags;           /* Active APPLE_SLEEP_POLICY_* */
    uint32_t wake_mask;              /* Active APPLE_SLEEP_WAKE_* */
    uint32_t last_wake_reason;       /* APPLE_SLEEP_WAKE_* of most recent wake */
    uint32_t drips_enter_count;      /* Number of STANDBY_DRIPS entries */
    uint32_t light_standby_count;    /* Number of STANDBY_LIGHT entries */
    uint32_t lid_close_count;        /* Number of debounced lid-close edges */
    uint32_t lid_open_count;         /* Number of debounced lid-open edges */
    uint32_t entry_batt_mah;         /* Battery mAh at start of current/last standby */
    uint32_t exit_batt_mah;          /* Battery mAh at end of last standby */
    uint32_t standby_avg_mw;         /* Average discharge power during last standby (mW) */
    uint32_t active_avg_mw;          /* Smoothed active-mode discharge power (mW) */
    uint64_t standby_duration_ms;    /* Duration of last completed standby (ms) */
    uint64_t total_standby_ms;       /* Cumulative standby duration (ms) */
    uint64_t last_el2_residency_us;  /* EL2 deep-idle residency of last standby (us) */
    uint64_t total_el2_residency_us; /* Cumulative EL2 deep-idle residency (us) */
    bool     lid_closed;             /* Current debounced lid state (true = closed) */
    bool     display_off;            /* True if display is currently blanked/off */
    bool     low_power_epoch;        /* True if OS Modern Standby low-power epoch active */
    bool     dvfs_clamped;           /* True if CPU clusters are clamped to P1 floor */
    bool     kbd_bl_suspended;       /* True if keyboard backlight is suspended */
    bool     el2_supported;          /* True if EL2 answered GET_CAPS without NOT_SUPPORTED */
    bool     el2_fallback_active;    /* True if last standby fell back from SMCCC_NOT_SUPPORTED */
    bool     ac_online;              /* Last observed AC online state */
} apple_sleep_telemetry_t;

/* ==========================================================================
 * Core Sleep Engine Instance
 * ========================================================================== */
typedef struct {
    apple_sleep_platform_ops_t ops;
    apple_sleep_policy_t       policy;

    apple_sleep_state_t        state;
    uint32_t                   standby_level;
    uint32_t                   el2_caps;
    bool                       el2_supported;
    bool                       el2_standby_entered;
    bool                       el2_fallback_active;

    /* Lid debouncer state */
    bool                       lid_initialized;
    bool                       lid_raw_closed;
    bool                       lid_debounced_closed;
    bool                       lid_pending_change;
    uint64_t                   lid_pending_since_ms;

    /* OS power setting inputs */
    uint32_t                   console_display_state; /* APPLE_DISPLAY_STATE_* */
    bool                       low_power_epoch;

    /* Hardware actuator states (for idempotency & clean restore) */
    bool                       display_blanked;
    bool                       dvfs_clamped;
    bool                       kbd_bl_suspended;
    uint32_t                   saved_display_bl_pct;

    /* AC adapter edge tracking */
    bool                       ac_known;
    bool                       ac_online;

    /* Battery power-drain measurement */
    bool                       entry_batt_valid;
    bool                       entry_ac_online;
    uint32_t                   entry_batt_mah;
    uint32_t                   entry_batt_mwh;
    uint32_t                   entry_voltage_mv;
    uint64_t                   entry_time_ms;
    uint32_t                   exit_batt_mah;
    uint32_t                   exit_batt_mwh;
    uint32_t                   standby_avg_mw;
    uint64_t                   standby_sample_mw_sum;
    uint32_t                   standby_sample_count;
    uint32_t                   active_avg_mw;
    bool                       active_avg_valid;
    uint64_t                   standby_duration_ms;
    uint64_t                   total_standby_ms;

    /* Counters & wake telemetry */
    uint32_t                   last_wake_reason;
    uint32_t                   drips_enter_count;
    uint32_t                   light_standby_count;
    uint32_t                   lid_close_count;
    uint32_t                   lid_open_count;
    uint64_t                   last_el2_residency_us;
    uint64_t                   total_el2_residency_us;
    uint32_t                   pwrbtn_pulse_count;
    bool                       pwrbtn_hvc_unsupported;

    /* Re-entrancy protection */
    bool                       in_transition;
    bool                       pending_wake;
    uint32_t                   pending_wake_reason;
    uint64_t                   pending_wake_time_ms;

    bool                       initialized;
} apple_sleep_engine_t;

/* Compile-time sanity checks (MSVC-safe, zero bare _Static_assert) */
typedef char apple_sleep_assert_hvc_fid[
    (HV_WIN_HVC_SLEEP_CTRL == 0xC6000037ULL) ? 1 : -1];
typedef char apple_sleep_assert_smccc_ns[
    (APPLE_SLEEP_SMCCC_NOT_SUPPORTED == 0xFFFFFFFFFFFFFFFFULL) ? 1 : -1];
typedef char apple_sleep_assert_op_pwrbtn[
    (APPLE_SLEEP_HVC_OP_PULSE_PWRBTN == 5u) ? 1 : -1];
typedef char apple_sleep_assert_wake_usb[
    (APPLE_SLEEP_WAKE_USB_XHCI == (1u << 8)) ? 1 : -1];
typedef char apple_sleep_assert_wake_wowlan[
    (APPLE_SLEEP_WAKE_WOWLAN == (1u << 9)) ? 1 : -1];

/* ==========================================================================
 * Public API
 * ========================================================================== */

/* Populate default Modern Standby / lid-closed sleep policy. */
void apple_sleep_default_policy(apple_sleep_policy_t *out_policy);

/* Initialize engine, probe EL2 HV_WIN_HVC_SLEEP_CTRL capabilities (graceful fallback). */
apple_sleep_status_t apple_sleep_init(apple_sleep_engine_t *eng,
                                      const apple_sleep_platform_ops_t *ops,
                                      const apple_sleep_policy_t *policy);

/* Update runtime sleep policy flags / wake mask / debounce / fade timings. */
apple_sleep_status_t apple_sleep_set_policy(apple_sleep_engine_t *eng,
                                            const apple_sleep_policy_t *policy);

/* Check whether a 64-bit SMCCC64 HVC return value represents an error/NOT_SUPPORTED. */
bool apple_sleep_hvc_is_error(uint64_t ret);

/* Decode packed 64-bit EXIT_STANDBY / QUERY_STATUS return values. */
bool apple_sleep_decode_exit_ret(uint64_t ret,
                                 uint32_t *out_wake_reason,
                                 uint64_t *out_residency_us);

bool apple_sleep_decode_status_ret(uint64_t ret,
                                   apple_sleep_el2_status_t *out_status);

/* Query live EL2 sleep status via APPLE_SLEEP_OP_QUERY_STATUS (safe if unsupported). */
bool apple_sleep_query_el2_status(apple_sleep_engine_t *eng,
                                  apple_sleep_el2_status_t *out_status);

/* Polled lid sensor update (SMC MSLD polarity: true=closed, false=open) with debounce. */
apple_sleep_status_t apple_sleep_on_lid_poll(apple_sleep_engine_t *eng,
                                             bool raw_lid_closed,
                                             uint64_t now_ms,
                                             const apple_sleep_batt_sample_t *batt);

/* Immediate hardware SMC 0x7203xxxx / legacy 0x720100xx async lid notification. */
apple_sleep_status_t apple_sleep_on_smc_lid_event(apple_sleep_engine_t *eng,
                                                  uint32_t notification_code,
                                                  uint64_t now_ms,
                                                  const apple_sleep_batt_sample_t *batt);

/* Pulse Windows ACPI PWRB via EL2 HV_WIN_HVC_SLEEP_CTRL OP 5 (tolerates SMCCC_NOT_SUPPORTED). */
apple_sleep_status_t apple_sleep_pulse_pwrbtn(apple_sleep_engine_t *eng);

/* Windows GUID_LIDSWITCH_STATE_CHANGE (ACPI _LID polarity: true=open, false=closed). */
apple_sleep_status_t apple_sleep_on_os_lid_change(apple_sleep_engine_t *eng,
                                                  bool os_lid_open,
                                                  uint64_t now_ms,
                                                  const apple_sleep_batt_sample_t *batt);

/* Windows GUID_CONSOLE_DISPLAY_STATE (0=Off, 1=On, 2=Dimmed). */
apple_sleep_status_t apple_sleep_on_display_state(apple_sleep_engine_t *eng,
                                                  uint32_t display_state,
                                                  uint64_t now_ms,
                                                  const apple_sleep_batt_sample_t *batt);

/* Windows GUID_LOW_POWER_EPOCH / PEP_DPM_LOW_POWER_EPOCH (Modern Standby DRIPS epoch). */
apple_sleep_status_t apple_sleep_on_low_power_epoch(apple_sleep_engine_t *eng,
                                                    bool entering_low_power,
                                                    uint64_t now_ms,
                                                    const apple_sleep_batt_sample_t *batt);

/* AC adapter online/offline edge (triggers wake on 0->1 when WAKE_AC_PLUG enabled). */
apple_sleep_status_t apple_sleep_on_ac_change(apple_sleep_engine_t *eng,
                                              bool ac_online,
                                              uint64_t now_ms,
                                              const apple_sleep_batt_sample_t *batt);

/* Explicit wake trigger (power button, keyboard, host request, or D0Entry resume). */
apple_sleep_status_t apple_sleep_trigger_wake(apple_sleep_engine_t *eng,
                                              uint32_t wake_reason,
                                              uint64_t now_ms,
                                              const apple_sleep_batt_sample_t *batt);

/* Record a live SMC battery power sample (tracks active_avg_mw & standby fallback avg). */
void apple_sleep_record_power_sample(apple_sleep_engine_t *eng,
                                     const apple_sleep_batt_sample_t *batt);

/* Return true when engine is in STANDBY_LIGHT or STANDBY_DRIPS (timers should back off). */
bool apple_sleep_is_in_standby(const apple_sleep_engine_t *eng);

/* Export full telemetry snapshot. */
void apple_sleep_get_telemetry(const apple_sleep_engine_t *eng,
                               apple_sleep_telemetry_t *out_telem);

/* Pure helper: compute average discharge power in mW using 64-bit integer math. */
uint32_t apple_sleep_compute_avg_mw(uint32_t entry_mah,
                                    uint32_t exit_mah,
                                    uint32_t entry_mwh,
                                    uint32_t exit_mwh,
                                    uint32_t entry_mv,
                                    uint32_t exit_mv,
                                    uint64_t duration_ms);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_SLEEP_CORE_H_ */
