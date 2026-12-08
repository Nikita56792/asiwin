/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Multi-Generation Apple AGX GPU Hardware Profile, OPP Frequency/Voltage Tables
 * & Capability Manifest
 *
 * Covers G13G (M1 T8103), G14G/G14S/G14C (M2/Pro/Max T8112/T6020/T6021),
 * G16G (M4 T8132), G16S (M4 Pro T6040), and G16X (M4 Max T6041).
 *
 * Freestanding C11 (requires only <stdint.h>, <stdbool.h>, <stddef.h>).
 */

#ifndef APPLE_AGX_HW_PROFILE_H_
#define APPLE_AGX_HW_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_MAX_PERF_STATES   16u
#define AGX_EL2_PLAT_AGX0_SPI 714u /* EL2 virtual GIC platform SPI for M2 T8112 AGX0 */

typedef enum agx_gen {
    AGX_GEN_G13 = 13u,
    AGX_GEN_G14 = 14u,
    AGX_GEN_G15 = 15u,
    AGX_GEN_G16 = 16u
} agx_gen_t;

typedef enum agx_variant {
    AGX_VARIANT_G = 'G',
    AGX_VARIANT_S = 'S',
    AGX_VARIANT_C = 'C',
    AGX_VARIANT_D = 'D',
    AGX_VARIANT_X = 'X'
} agx_variant_t;

typedef enum agx_profile_id {
    AGX_PROFILE_G13G_T8103 = 0u,
    AGX_PROFILE_G14G_T8112 = 1u,
    AGX_PROFILE_G14S_T6020 = 2u,
    AGX_PROFILE_G14C_T6021 = 3u,
    AGX_PROFILE_G16G_T8132 = 4u,
    AGX_PROFILE_G16X_T6041 = 5u,
    AGX_PROFILE_G16S_T6040 = 6u,
    AGX_PROFILE_COUNT      = 7u
} agx_profile_id_t;

typedef enum agx_fw_schema {
    AGX_FW_SCHEMA_V13_5 = 0x1305u, /* G13/G14 macOS 13.5+ / Asahi compatible */
    AGX_FW_SCHEMA_V14_X = 0x1400u, /* G14/G15 macOS 14+ */
    AGX_FW_SCHEMA_V15_X = 0x1500u  /* G16G/G16S/G16X macOS 15+ ascwrap-v6 */
} agx_fw_schema_t;

/* Hardware & WDDM capability flags */
#define AGX_CAP_SUPPORTS_64KB_PAGES   (1u << 0)
#define AGX_CAP_MULTI_CLUSTER         (1u << 1)
#define AGX_CAP_64BIT_ATOMICS         (1u << 2) /* Required for D3D12 SM 6.6 */
#define AGX_CAP_SM_6_6                (1u << 3)
#define AGX_CAP_DYNAMIC_CACHING       (1u << 4) /* G15/G16 dynamic register file */
#define AGX_CAP_HW_RAYTRACING         (1u << 5)
#define AGX_CAP_MESH_SHADERS          (1u << 6)
#define AGX_CAP_UAT_42BIT_PA          (1u << 7) /* 42-bit UAT physical output */
#define AGX_CAP_ASCWRAP_V6            (1u << 8) /* iop,ascwrap-v6 mailbox */
#define AGX_CAP_G13X_COHERENCY_QUIRK  (1u << 9)
#define AGX_CAP_UAT_LARGE_PAGES       (1u << 10) /* 2 MiB contiguous + 32 MiB L2 block */
#define AGX_CAP_COHERENT_UNIFIED_MEM  (1u << 11) /* _CCA=1 zero-copy CPU+GPU coherency */
#define AGX_CAP_PROMOTION_120HZ       (1u << 12) /* 24-120 Hz ProMotion VRR panel */
#define AGX_CAP_HDR10_PQ              (1u << 13) /* HDR10 ST.2084 PQ / 10-bit wide color */
#define AGX_CAP_EXTERNAL_DCP          (1u << 14) /* External DP/HDMI via DCPext pipe(s) */
#define AGX_CAP_DP_AUDIO_INFOFRAME    (1u << 15) /* DCPext DP/HDMI CTA-861 audio infoframes */

#define AGX_HW_MAX_EXT_DISPLAY_PIPES  4u

#define AGX_DCP_AUDIO_INFOFRAME_SIZE  14u  /* 3B CTA-861 header + 1B checksum + 10B payload */
#define AGX_DCP_AUDIO_INFOFRAME_TYPE  0x84u
#define AGX_DCP_AUDIO_INFOFRAME_VER   0x01u
#define AGX_DCP_AUDIO_INFOFRAME_LEN   0x0Au

typedef struct agx_mmio_window {
    uint64_t base;
    uint64_t size;
} agx_mmio_window_t;

/* Per-pipe Apple Display / DCP / DART hardware MMIO & IRQ descriptor */
typedef struct agx_dcp_pipe_hw {
    agx_mmio_window_t disp;         /* disp0 / dispextN reg[0] */
    agx_mmio_window_t dcp;          /* dcp / dcpextN ASC mailbox reg[0] */
    agx_mmio_window_t dart_disp;    /* dart-disp0 / dart-dispextN reg[0] */
    agx_mmio_window_t dart_dcp;     /* dart-dcp / dart-dcpextN reg[0] */
    uint32_t          dcp_irq_recv; /* Primary recv-not-empty AIC IRQ (0 if unverified) */
    bool              present;
} agx_dcp_pipe_hw_t;

typedef struct agx_display_hw_info {
    agx_dcp_pipe_hw_t internal;
    uint32_t          ext_pipe_count;
    agx_dcp_pipe_hw_t ext[AGX_HW_MAX_EXT_DISPLAY_PIPES];
} agx_display_hw_info_t;

/* CTA-861 Audio InfoFrame packet for DCPext DP/HDMI audio bridge */
typedef struct agx_dcp_audio_infoframe {
    uint8_t  packet[AGX_DCP_AUDIO_INFOFRAME_SIZE];
    uint32_t sample_rate_hz;
    uint8_t  channels;
    uint8_t  bits_per_sample;
    uint8_t  channel_allocation;
    bool     valid;
} agx_dcp_audio_infoframe_t;

typedef struct agx_dcp_audio_state {
    bool                      sink_audio_capable;
    bool                      jack_connected;
    bool                      stream_active;
    uint32_t                  infoframe_updates;
    agx_dcp_audio_infoframe_t last_infoframe;
} agx_dcp_audio_state_t;

/* Optional callback hooks for AppleAudio HDMI/DP ACX jack & infoframe sync */
typedef struct agx_dcp_audio_hooks {
    void *ctx;
    bool (*on_audio_infoframe)(void *ctx,
                               uint32_t target_id,
                               const agx_dcp_audio_infoframe_t *infoframe,
                               bool jack_connected);
} agx_dcp_audio_hooks_t;

typedef enum agx_ext_dp_connector {
    AGX_EXT_CONN_NONE       = 0u,
    AGX_EXT_CONN_DP_ALTMODE = 1u, /* USB-C DisplayPort Alt-Mode (ATC-PHY + DCPext) */
    AGX_EXT_CONN_HDMI       = 2u, /* Native HDMI 2.0/2.1 or DP-to-HDMI active sink */
    AGX_EXT_CONN_DP_DIRECT  = 3u  /* Direct DisplayPort output */
} agx_ext_dp_connector_t;

typedef enum agx_ext_dp_link_rate {
    AGX_DP_RATE_NONE = 0u,
    AGX_DP_RATE_RBR  = 1620u, /* 1.62 Gbps/lane */
    AGX_DP_RATE_HBR  = 2700u, /* 2.70 Gbps/lane */
    AGX_DP_RATE_HBR2 = 5400u, /* 5.40 Gbps/lane */
    AGX_DP_RATE_HBR3 = 8100u  /* 8.10 Gbps/lane */
} agx_ext_dp_link_rate_t;

/* External DP/HDMI HPD & link training state tracked per external DCPext pipe */
typedef struct agx_ext_dp_hpd_state {
    uint32_t               target_id;
    uint32_t               dcpext_index;
    agx_ext_dp_connector_t connector;
    bool                   hpd_high;
    bool                   link_trained;
    uint8_t                lane_count;      /* 1, 2, or 4 */
    uint32_t               link_rate_mbps;  /* RBR/HBR/HBR2/HBR3 */
    bool                   audio_capable;
    bool                   hdr10_capable;
    bool                   vrr_capable;
    uint32_t               min_vrr_hz;
    uint32_t               max_vrr_hz;
    bool                   edid_valid;
    uint32_t               hpd_irq_count;
    uint64_t               hpd_epoch;
} agx_ext_dp_hpd_state_t;

typedef struct agx_irq_range {
    uint32_t first_irq;
    uint32_t last_irq;
    uint32_t sgx_irq_count;
    uint32_t asc_irq_count;
} agx_irq_range_t;

/* Per-P-state Operating Performance Point (OPP) entry */
typedef struct agx_opp_entry {
    uint32_t freq_mhz;     /* GPU core clock in MHz */
    uint32_t volt_mv;      /* Core rail voltage in mV */
    uint32_t sram_volt_mv; /* SRAM rail voltage in mV */
    uint32_t power_mw;     /* Reference full-load power draw in mW */
} agx_opp_entry_t;

/* Per-SoC ASC/AGX firmware power & frequency specification */
typedef struct agx_power_spec {
    uint32_t        min_pstate;          /* Lowest active P-state (typically 1) */
    uint32_t        boot_pstate;         /* Intermediate firmware boot P-state (~60%) */
    uint32_t        nominal_pstate;      /* Sustained nominal P-state */
    uint32_t        max_pstate;          /* P-max turbo state (perf_state_count - 1) */
    uint32_t        min_freq_mhz;
    uint32_t        boot_freq_mhz;
    uint32_t        nominal_freq_mhz;
    uint32_t        turbo_freq_mhz;
    uint32_t        avg_power_target_mw; /* Sustained firmware power target (mW) */
    uint32_t        max_power_mw;        /* Peak turbo power ceiling (mW) */
    uint32_t        ppm_kp_q16;          /* Power controller proportional gain (Q16.16) */
    uint32_t        ppm_ki_q16;          /* Power controller integral gain (Q16.16) */
    uint32_t        idle_to_off_ms;      /* Idle timeout before GPU clock/power gate */
    uint32_t        boost_hold_ms;       /* Hysteresis hold window after burst load */
    uint32_t        thermal_throttle_mc; /* Soft throttle die temperature (millideg C) */
    uint32_t        thermal_critical_mc; /* Hard guardrail die temperature (millideg C) */
    uint32_t        memory_bandwidth_gbps; /* Unified LPDDR5/5X peak bandwidth */
    uint32_t        opp_count;           /* Number of valid entries in opp_table[] */
    agx_opp_entry_t opp_table[AGX_MAX_PERF_STATES];
} agx_power_spec_t;

typedef struct agx_hw_profile {
    agx_profile_id_t  id;
    uint32_t          chip_id;
    const char       *soc_name;
    const char       *arch_name;
    const char       *marketing_name;
    const char       *acpi_hwid;
    const char       *acpi_hwid_alt;      /* Secondary ACPI HWID (e.g. ACPI\APG0xxxx) */
    agx_gen_t         generation;
    agx_variant_t     variant;
    agx_fw_schema_t   fw_schema;
    uint32_t          max_gpu_cores;
    uint32_t          num_clusters;
    uint32_t          cores_per_cluster;
    uint32_t          wave_size;
    uint32_t          lanes_per_core;
    uint32_t          uat_va_bits;
    uint32_t          uat_pa_bits;
    uint32_t          uat_page_size;
    uint32_t          uat_context_count;
    uint32_t          wddm_sm_major;
    uint32_t          wddm_sm_minor;
    uint32_t          perf_state_count;
    uint32_t          core_mask_reg_offset;
    uint64_t          rtkit_private_vm_base;
    uint64_t          rtkit_private_vm_size;
    agx_mmio_window_t     sgx;
    agx_mmio_window_t     sgx_aux;
    agx_mmio_window_t     gfx_asc;
    agx_mmio_window_t     gfx_asc_aux;
    agx_irq_range_t       irqs;
    uint32_t              capabilities;
    agx_power_spec_t      power;
    agx_display_hw_info_t display;
} agx_hw_profile_t;

/* Profile lookup, SoC detection & validation */
uint32_t agx_hw_profile_count(void);
const agx_hw_profile_t *agx_hw_profile_by_id(agx_profile_id_t id);
const agx_hw_profile_t *agx_hw_profile_by_chip_id(uint32_t chip_id);
const agx_hw_profile_t *agx_hw_profile_by_hwid(const char *hwid);
const agx_hw_profile_t *agx_hw_profile_by_irq(uint32_t irq);
const agx_hw_profile_t *agx_hw_profile_match_hwid(const char *hwid,
                                                  bool *out_is_generic);
const agx_hw_profile_t *agx_hw_profile_detect(
    const char *const *hwids,
    uint32_t hwid_count,
    const uint32_t *irqs,
    uint32_t irq_count,
    const uint64_t *mmio_bases,
    const uint64_t *mmio_sizes,
    uint32_t mmio_count);
bool agx_hw_profile_validate(const agx_hw_profile_t *profile);
bool agx_hw_profile_has_cap(const agx_hw_profile_t *profile, uint32_t cap);
bool agx_hw_profile_mmio_contains(const agx_hw_profile_t *profile,
                                  uint64_t phys_addr, uint64_t size);
bool agx_hw_profile_display_mmio_contains(const agx_hw_profile_t *profile,
                                          uint64_t phys_addr, uint64_t size);
const agx_dcp_pipe_hw_t *agx_hw_profile_get_dcp_pipe(
    const agx_hw_profile_t *profile, uint32_t target_id);
bool agx_hw_profile_irq_in_range(const agx_hw_profile_t *profile, uint32_t irq);

/* CTA-861 DCP Audio InfoFrame builder/validator & DP link bandwidth helper (pure integer) */
bool agx_dcp_audio_build_infoframe(uint32_t sample_rate_hz,
                                   uint8_t channels,
                                   uint8_t bits_per_sample,
                                   uint8_t channel_alloc,
                                   agx_dcp_audio_infoframe_t *out_frame);
bool agx_dcp_audio_validate_infoframe(const agx_dcp_audio_infoframe_t *frame);
uint32_t agx_ext_dp_calc_max_pixel_clock_khz(uint8_t lane_count,
                                             uint32_t link_rate_mbps,
                                             uint8_t bpc);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_HW_PROFILE_H_ */
