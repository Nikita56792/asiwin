/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon ATC-PHY USB-C Crossbar & DisplayPort 1.4 Alt-Mode Core Engine
 *
 * Pure freestanding C11 (zero libc / zero Windows headers).
 * Supports multi-SoC Apple Type-C PHY crossbar & DisplayPort 1.4 Alt-Mode:
 *   - T8103 (M1):         atc-phy0 @ 0x383000000, atc-phy1 @ 0x503000000
 *   - T8112 (M2 Air):     atc-phy0 @ 0x383000000, atc-phy1 @ 0x503000000
 *   - T6020/T6021 (M2 P/M): atc-phy0..2 @ 0x383/0x503/0x683000000
 *   - T8132 (M4):         atc-phy0 @ 0x403000000, atc-phy1 @ 0x40B000000 (Mac16,13 live IODT)
 *   - T6040 (M4 Pro):     atc-phy0..2 @ 0x383/0x38B/0x393000000
 *   - T6041 (M4 Max):     atc-phy0..3 @ 0x383/0x38B/0x393/0x39B000000
 *
 * Modes:
 *   - APPLE_ATC_MODE_OFF                : Disconnected / low-power clamp
 *   - APPLE_ATC_MODE_USB3_ONLY          : 4 lanes USB 3.2 Gen 2
 *   - APPLE_ATC_MODE_DP_4LANE           : Pin Assignment C / E (4-lane DP 1.4 HBR2/HBR3,
 *                                         up to 4K@120Hz native / 6K@60Hz DSC + USB 2.0)
 *   - APPLE_ATC_MODE_USB3_AND_DP_2LANE  : Pin Assignment D (2-lane DP 1.4 4K@60Hz +
 *                                         2-lane USB 3.2 SuperSpeed concurrently)
 */

#ifndef APPLE_ATC_PHY_H_
#define APPLE_ATC_PHY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_dvfs_pep.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Multi-SoC ATC-PHY MMIO Base Addresses & Constants
 * ========================================================================== */
#define APPLE_ATC_MAX_PORTS              4u
#define APPLE_ATC_MMIO_DEFAULT_SIZE      0x40000ULL
#define APPLE_ATC_T8132_CORE_MMIO_SIZE   0x58000ULL
#define APPLE_ATC_MMIO_MIN_SIZE          0x20200ULL
#define APPLE_ATC_POLL_MAX_ITERS         250u  /* 250 * 10 us = 2.5 ms bounded max */
#define APPLE_ATC_POLL_STEP_US           10u
#define APPLE_DP_ALTMODE_STATUS_VERSION  1u

/* Core ATC-PHY physical bases */
#define APPLE_ATC_T8103_PHY0_BASE        0x383000000ULL
#define APPLE_ATC_T8103_PHY1_BASE        0x503000000ULL

#define APPLE_ATC_T8112_PHY0_BASE        0x383000000ULL
#define APPLE_ATC_T8112_PHY1_BASE        0x503000000ULL

#define APPLE_ATC_T602X_PHY0_BASE        0x383000000ULL
#define APPLE_ATC_T602X_PHY1_BASE        0x503000000ULL
#define APPLE_ATC_T602X_PHY2_BASE        0x683000000ULL

#define APPLE_ATC_T8132_PHY0_BASE        0x403000000ULL /* Live Mac16,13 atc-phy0 core */
#define APPLE_ATC_T8132_PHY1_BASE        0x40B000000ULL /* Live Mac16,13 atc-phy1 core */

#define APPLE_ATC_T6041_PHY0_BASE        0x383000000ULL
#define APPLE_ATC_T6041_PHY1_BASE        0x38B000000ULL
#define APPLE_ATC_T6041_PHY2_BASE        0x393000000ULL
#define APPLE_ATC_T6041_PHY3_BASE        0x39B000000ULL

/* Companion LPDPTX / Pipehandler physical bases (from IODT manifests) */
#define APPLE_ATC_T8112_LPDPTX0_BASE     0x382A90000ULL
#define APPLE_ATC_T8112_LPDPTX1_BASE     0x502A90000ULL
#define APPLE_ATC_T602X_LPDPTX2_BASE     0x682A90000ULL
#define APPLE_ATC_T8132_LPDPTX0_BASE     0x402A90000ULL /* Live Mac16,13 atc-phy0 LPDPTX */
#define APPLE_ATC_T8132_LPDPTX1_BASE     0x40AA90000ULL /* Live Mac16,13 atc-phy1 LPDPTX */
#define APPLE_ATC_T6041_LPDPTX0_BASE     0x382A90000ULL
#define APPLE_ATC_T6041_LPDPTX1_BASE     0x38AA90000ULL
#define APPLE_ATC_T6041_LPDPTX2_BASE     0x392A90000ULL
#define APPLE_ATC_T6041_LPDPTX3_BASE     0x39AA90000ULL

/* ==========================================================================
 * Real Apple Silicon ATC-PHY ACIOPHY / Pipehandler Register Map (+0x20000)
 * ========================================================================== */
#define APPLE_ATC_REG_ACIOPHY_BASE         0x20000u /* ACIOPHY aperture inside core BAR */
#define APPLE_ATC_REG_POWER_CTRL           0x20000u
#define APPLE_ATC_REG_POWER_STATUS         0x20004u
#define APPLE_ATC_REG_CROSSBAR             0x20008u /* ACIOPHY_CROSSBAR */
#define APPLE_ATC_REG_ACIOPHY_CROSSBAR     APPLE_ATC_REG_CROSSBAR
#define APPLE_ATC_REG_PIPEHANDLER_MUX_CTRL 0x2000Cu /* PIPEHANDLER_MUX_CTRL */
#define APPLE_ATC_REG_LANE_MODE            0x20048u /* ACIOPHY_LANE_MODE */
#define APPLE_ATC_REG_LANE_SWAP            0x20050u /* CC1/CC2 polarity & lane swap */
#define APPLE_ATC_REG_DP_AUX_CTRL          0x20100u /* DisplayPort AUX / SBU1-SBU2 mux */
#define APPLE_ATC_REG_DP_HPD_CTRL          0x20104u /* DisplayPort HPD level & IRQ pulse */
#define APPLE_ATC_REG_DP_LINK_CFG          0x20108u /* DP lanes, link rate & pin assignment */
#define APPLE_ATC_REG_PIPE_STATUS          0x20110u /* Crossbar & pipe lock status */

/* PIPEHANDLER_MUX_CTRL (0x2000C) values (matching Apple Silicon pipehandler) */
#define APPLE_ATC_PIPEHANDLER_MUX_OFF      0x00u
#define APPLE_ATC_PIPEHANDLER_MUX_USB3     0x08u
#define APPLE_ATC_PIPEHANDLER_MUX_DP       0x10u
#define APPLE_ATC_PIPEHANDLER_MUX_USB4     0x11u
#define APPLE_ATC_PIPEHANDLER_MUX_USB3_DP  0x18u
#define APPLE_ATC_PIPEHANDLER_MUX_DUMMY    0x22u

/* POWER_CTRL (0x0000) bits */
#define APPLE_ATC_PWR_PHY_EN             (1u << 0)
#define APPLE_ATC_PWR_PLL_EN             (1u << 1)
#define APPLE_ATC_PWR_RESET_N            (1u << 2)
#define APPLE_ATC_PWR_CLAMP_EN           (1u << 3)

/* POWER_STATUS (0x0004) bits */
#define APPLE_ATC_PWR_STAT_PLL_LOCK      (1u << 0)
#define APPLE_ATC_PWR_STAT_PHY_READY     (1u << 1)

/* LANE_MODE (0x0048) 3-bit per-lane encoding (4 lanes: bits [2:0], [5:3], [8:6], [11:9]) */
#define APPLE_ATC_LANE_MODE_OFF          0x0u
#define APPLE_ATC_LANE_MODE_USB3         0x1u
#define APPLE_ATC_LANE_MODE_DP           0x2u
#define APPLE_ATC_LANE_MODE_SHIFT(lane)  ((lane) * 3u)
#define APPLE_ATC_LANE_MODE_MASK(lane)   (0x7u << APPLE_ATC_LANE_MODE_SHIFT(lane))

/* CROSSBAR (0x004C) fields (matching Asahi phy-apple-atc.c ACIOPHY_CROSSBAR) */
#define APPLE_ATC_CROSSBAR_PROTO_MASK         0x1Fu
#define APPLE_ATC_CROSSBAR_PROTO_OFF          0x00u
#define APPLE_ATC_CROSSBAR_PROTO_USB3         0x01u
#define APPLE_ATC_CROSSBAR_PROTO_USB3_DP      0x10u
#define APPLE_ATC_CROSSBAR_PROTO_DP           0x14u
#define APPLE_ATC_CROSSBAR_DP_BOTH_LANES      (1u << 5)
#define APPLE_ATC_CROSSBAR_DP_SINGLE_PINSWAP  (1u << 6)
#define APPLE_ATC_CROSSBAR_ORIENT_FLIP        (1u << 7)

/* LANE_SWAP (0x0050) bits */
#define APPLE_ATC_LANE_SWAP_FLIP         (1u << 0)
#define APPLE_ATC_LANE_SWAP_USB3_SWAP    (1u << 1)
#define APPLE_ATC_LANE_SWAP_DP_SWAP      (1u << 2)

/* DP_AUX_CTRL (0x0100) bits */
#define APPLE_ATC_AUX_EN                 (1u << 0)
#define APPLE_ATC_AUX_SBU_SWAP           (1u << 1) /* SBU1/SBU2 swap on CC2 flip */
#define APPLE_ATC_AUX_WAKE_EN            (1u << 2)

/* DP_HPD_CTRL (0x0104) bits */
#define APPLE_ATC_HPD_OVERRIDE_EN        (1u << 0)
#define APPLE_ATC_HPD_HIGH               (1u << 1)
#define APPLE_ATC_HPD_IRQ_PULSE          (1u << 2)

/* DP_LINK_CFG (0x0108) fields */
#define APPLE_ATC_DP_CFG_LANES_SHIFT     0u
#define APPLE_ATC_DP_CFG_LANES_MASK      (0x7u << APPLE_ATC_DP_CFG_LANES_SHIFT)
#define APPLE_ATC_DP_CFG_RATE_SHIFT      4u
#define APPLE_ATC_DP_CFG_RATE_MASK       (0xFu << APPLE_ATC_DP_CFG_RATE_SHIFT)
#define APPLE_ATC_DP_CFG_PIN_SHIFT       8u
#define APPLE_ATC_DP_CFG_PIN_MASK        (0xFFu << APPLE_ATC_DP_CFG_PIN_SHIFT)
#define APPLE_ATC_DP_CFG_ENABLE          (1u << 31)

#define APPLE_ATC_DP_RATE_CODE_RBR       1u /* 1.62 Gbps/lane */
#define APPLE_ATC_DP_RATE_CODE_HBR       2u /* 2.70 Gbps/lane */
#define APPLE_ATC_DP_RATE_CODE_HBR2      3u /* 5.40 Gbps/lane */
#define APPLE_ATC_DP_RATE_CODE_HBR3      4u /* 8.10 Gbps/lane */

/* PIPE_STATUS (0x0110) bits */
#define APPLE_ATC_PIPE_STAT_MUX_LOCKED   (1u << 0)
#define APPLE_ATC_PIPE_STAT_DP_READY     (1u << 1)
#define APPLE_ATC_PIPE_STAT_USB3_READY   (1u << 2)

/* ==========================================================================
 * Enumerations & ABI-Safe Data Structures
 * ========================================================================== */

typedef enum {
    APPLE_ATC_OK               = 0,
    APPLE_ATC_ERR_INVALID_ARG  = -1,
    APPLE_ATC_ERR_UNSUPPORTED  = -2,
    APPLE_ATC_ERR_NOT_INIT     = -3,
    APPLE_ATC_ERR_TIMEOUT      = -4,
    APPLE_ATC_ERR_INVALID_MODE = -5
} apple_atc_status_t;

typedef enum {
    APPLE_ATC_MODE_OFF               = 0, /* Disconnected / low-power */
    APPLE_ATC_MODE_USB3_ONLY         = 1, /* 4 lanes USB 3.2 Gen 2 */
    APPLE_ATC_MODE_DP_4LANE          = 2, /* Pin Assignment C / E: 4 lanes DP 1.4 + USB 2.0 */
    APPLE_ATC_MODE_USB3_AND_DP_2LANE = 3  /* Pin Assignment D: 2 lanes DP 1.4 + 2 lanes USB 3.2 */
} apple_atc_mode_t;

typedef enum {
    APPLE_ATC_ORIENT_NORMAL  = 0, /* CC1 normal */
    APPLE_ATC_ORIENT_FLIPPED = 1  /* CC2 flipped (swaps SS/DP lanes + SBU1/SBU2 AUX) */
} apple_atc_orientation_t;

/* VESA DisplayPort Alt-Mode on USB Type-C Pin Assignment bitmasks */
typedef enum {
    APPLE_DP_PIN_NONE = 0x00u,
    APPLE_DP_PIN_C    = 0x04u, /* 4-lane DisplayPort (USB-C receptacle / dock) */
    APPLE_DP_PIN_D    = 0x08u, /* 2-lane DisplayPort + 2-lane USB 3.2 SuperSpeed */
    APPLE_DP_PIN_E    = 0x10u  /* 4-lane DisplayPort (USB-C to DP plug cable) */
} apple_dp_pin_assignment_t;

/* DisplayPort 1.4 per-lane symbol link rate in Mbps */
typedef enum {
    APPLE_DP_LINK_RATE_NONE = 0u,
    APPLE_DP_LINK_RATE_RBR  = 1620u, /* 1.62 Gbps/lane */
    APPLE_DP_LINK_RATE_HBR  = 2700u, /* 2.70 Gbps/lane */
    APPLE_DP_LINK_RATE_HBR2 = 5400u, /* 5.40 Gbps/lane */
    APPLE_DP_LINK_RATE_HBR3 = 8100u  /* 8.10 Gbps/lane */
} apple_dp_link_rate_t;

typedef enum {
    APPLE_DP_HPD_LOW  = 0, /* Sink disconnected / HPD deasserted */
    APPLE_DP_HPD_HIGH = 1, /* Sink connected / HPD asserted */
    APPLE_DP_HPD_IRQ  = 2  /* Short HPD IRQ pulse (while HPD stays asserted) */
} apple_dp_hpd_event_t;

/* Per-Port Static Hardware Descriptor */
typedef struct {
    uint8_t              port_index;
    uint64_t             core_mmio_base;
    uint64_t             core_mmio_size;
    uint64_t             lpdptx_mmio_base;
    apple_dp_link_rate_t max_dp_link_rate;
    bool                 supports_dsc;
} apple_atc_port_desc_t;

/* Per-SoC ATC-PHY Profile */
typedef struct {
    apple_soc_id_t        soc_id;
    const char           *soc_name;
    uint8_t               port_count;
    apple_atc_port_desc_t ports[APPLE_ATC_MAX_PORTS];
} apple_soc_atc_profile_t;

/* Freestanding MMIO Abstraction (Injectable for Windows Kernel / Host Tests) */
typedef struct {
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t offset, uint32_t val);
    void     (*udelay)(void *ctx, uint32_t usec);
    /* Optional: returns mapped MMIO aperture length (0 = unmapped -> software fallback). */
    uint64_t (*region_size)(void *ctx);
    void     *ctx;
} apple_atc_mmio_ops_t;

/* Crossbar & DisplayPort Alt-Mode Configuration Request */
typedef struct {
    apple_atc_mode_t          mode;
    apple_atc_orientation_t   orientation;
    apple_dp_pin_assignment_t pin_assignment; /* Optional: inferred from mode if NONE */
    apple_dp_link_rate_t      link_rate;      /* Optional: defaults to port max if NONE */
    bool                      enable_aux;     /* Auto-enabled for DP modes if true */
} apple_atc_config_t;

/* Computed DisplayPort 1.4 Link Bandwidth & Resolution Capabilities */
typedef struct {
    uint8_t  lane_count;          /* 0, 1, 2, or 4 */
    uint32_t link_rate_mbps;      /* Per-lane rate: 0, 1620, 2700, 5400, 8100 */
    uint32_t raw_bw_mbps;         /* lane_count * link_rate_mbps */
    uint32_t effective_bw_mbps;   /* 8b/10b payload bandwidth (80% of raw) */
    uint32_t max_pixel_clock_khz; /* Max 24bpp (8bpc RGB) pixel clock in kHz */
    uint32_t max_width;           /* Max native uncompressed width */
    uint32_t max_height;          /* Max native uncompressed height */
    uint32_t max_refresh_hz;      /* Max native uncompressed refresh rate */
    uint32_t dsc_max_width;       /* Max DP 1.4 DSC 1.2 width (e.g. 6016 for 6K@60Hz) */
    uint32_t dsc_max_height;      /* Max DP 1.4 DSC 1.2 height (e.g. 3384) */
    uint32_t dsc_max_refresh_hz;  /* Max DP 1.4 DSC 1.2 refresh rate (e.g. 60) */
    bool     supports_4k60;
    bool     supports_4k120;
    bool     supports_6k60_dsc;
} apple_dp_link_caps_t;

/*
 * Shared ABI Status Structure for IOCTL_APPLE_POWER_GET_DP_ALTMODE
 * Consumed by AppleAgx (external DisplayPort sink setup) and user-mode tools.
 */
typedef struct {
    uint32_t version;             /* APPLE_DP_ALTMODE_STATUS_VERSION (1) */
    uint8_t  port_index;          /* ATC-PHY / USB-C port index (0..3) */
    uint8_t  connected;           /* 1 if DP Alt-Mode active, 0 otherwise */
    uint8_t  pin_assignment;      /* apple_dp_pin_assignment_t (0, 0x04=C, 0x08=D, 0x10=E) */
    uint8_t  lane_count;          /* Active DisplayPort lanes (0, 2, or 4) */
    uint32_t link_rate_mbps;      /* Per-lane link rate in Mbps (0, 1620, 2700, 5400, 8100) */
    uint8_t  orientation_flipped; /* 0 = CC1 normal, 1 = CC2 flipped */
    uint8_t  hpd_high;            /* 1 = HPD asserted, 0 = HPD deasserted */
    uint8_t  aux_enabled;         /* 1 = DP AUX channel enabled */
    uint8_t  usb3_concurrent;     /* 1 = Pin D concurrent USB 3.2 SuperSpeed active */
    uint32_t max_width;           /* Max native horizontal resolution (e.g. 3840) */
    uint32_t max_height;          /* Max native vertical resolution (e.g. 2160) */
    uint32_t max_refresh_hz;      /* Max native refresh rate in Hz (e.g. 60, 120) */
    uint32_t max_pixel_clock_khz; /* Effective 24bpp pixel clock budget in kHz */
    uint32_t hpd_irq_count;       /* Cumulative HPD IRQ pulse count */
    uint32_t dsc_max_width;       /* Max DSC 1.2 width (e.g. 6016) */
    uint32_t dsc_max_height;      /* Max DSC 1.2 height (e.g. 3384) */
    uint32_t dsc_max_refresh_hz;  /* Max DSC 1.2 refresh rate (e.g. 60) */
} apple_power_dp_altmode_status_t;

/* Per-Port ATC-PHY Runtime State */
typedef struct {
    apple_soc_id_t            soc_id;
    apple_atc_port_desc_t     port_desc;
    apple_atc_mmio_ops_t      ops;
    bool                      initialized;
    bool                      mmio_available;
    bool                      mmio_protected; /* Tether / debug port guard: ZERO MMIO reads/writes */
    bool                      monitor_only;   /* Passive/monitor mode: ZERO MMIO writes */
    bool                      powered_on;
    apple_atc_mode_t          mode;
    apple_atc_orientation_t   orientation;
    apple_dp_pin_assignment_t pin_assignment;
    apple_dp_link_rate_t      link_rate;
    bool                      aux_enabled;
    bool                      hpd_high;
    uint32_t                  hpd_irq_count;
    uint32_t                  hpd_transitions;
    uint32_t                  reconfig_count;
    apple_dp_link_caps_t      dp_caps;
} apple_atc_phy_t;

/* ==========================================================================
 * Public API
 * ========================================================================== */

/* Query static multi-SoC ATC-PHY profile (returns NULL if unsupported). */
const apple_soc_atc_profile_t *apple_atc_phy_get_soc_profile(apple_soc_id_t soc_id);

/* Returns true if phys_base matches a known Apple Silicon ATC-PHY MMIO base. */
bool apple_atc_phy_is_known_mmio_base(uint64_t phys_base);

/*
 * Resolve port index (0..port_count-1) and whether phys_base is the core ATC-PHY BAR
 * (true) vs companion LPDPTX/pipehandler BAR (false) for the given SoC.
 * Returns false if phys_base is unrecognized for soc_id.
 */
bool apple_atc_phy_resolve_port_by_mmio_base(apple_soc_id_t soc_id,
                                             uint64_t phys_base,
                                             uint8_t *out_port_index,
                                             bool *out_is_core_bar);

/* Pure DisplayPort 1.4 link-rate & bandwidth capability calculator. */
apple_atc_status_t apple_atc_phy_calc_dp_caps(uint8_t lane_count,
                                              apple_dp_link_rate_t link_rate,
                                              bool dsc_capable,
                                              apple_dp_link_caps_t *out_caps);

/*
 * Initialize an ATC-PHY port controller.
 * If ops == NULL (or ops->read32/write32 == NULL, or region_size < APPLE_ATC_MMIO_MIN_SIZE),
 * initializes safely in software-tracking fallback mode (zero MMIO accesses).
 */
apple_atc_status_t apple_atc_phy_init(apple_atc_phy_t *phy,
                                      apple_soc_id_t soc_id,
                                      uint8_t port_index,
                                      const apple_atc_mmio_ops_t *ops);

/*
 * Initialize an ATC-PHY port in tether-protected mode (e.g. Port 0 debug/tether PHY):
 * tracks software state identically but guarantees ZERO MMIO reads/writes during init,
 * configure, HPD, and power_down even if ops were supplied.
 */
apple_atc_status_t apple_atc_phy_init_protected(apple_atc_phy_t *phy,
                                                apple_soc_id_t soc_id,
                                                uint8_t port_index,
                                                const apple_atc_mmio_ops_t *ops);

/*
 * Initialize a non-Port-0 ATC-PHY port in monitor-only mode: permits passive state
 * tracking (and optional reads) while gating ALL real MMIO writes safely behind
 * !monitor_only until explicitly enabled.
 */
apple_atc_status_t apple_atc_phy_init_monitor_only(apple_atc_phy_t *phy,
                                                   apple_soc_id_t soc_id,
                                                   uint8_t port_index,
                                                   const apple_atc_mmio_ops_t *ops);

/* Dynamically toggle tether/MMIO protection on an initialized ATC-PHY instance. */
apple_atc_status_t apple_atc_phy_set_protected(apple_atc_phy_t *phy,
                                               bool protected_port);

/* Toggle monitor-only write gating on an initialized ATC-PHY instance (false -> allow MMIO writes if !mmio_protected). */
apple_atc_status_t apple_atc_phy_set_monitor_only(apple_atc_phy_t *phy,
                                                  bool monitor_only);

/* Configure crossbar mux mode, CC1/CC2 orientation, DP pin assignment, link rate & AUX. */
apple_atc_status_t apple_atc_phy_configure(apple_atc_phy_t *phy,
                                           const apple_atc_config_t *cfg);

/* Update DisplayPort Hot-Plug Detect state (deassert / assert / IRQ pulse). */
apple_atc_status_t apple_atc_phy_set_hpd(apple_atc_phy_t *phy,
                                         apple_dp_hpd_event_t hpd_event);

/* Cleanly power down crossbar, AUX, HPD, lanes, and PLL (disconnect / D3 sleep). */
apple_atc_status_t apple_atc_phy_power_down(apple_atc_phy_t *phy);

/* Populate ABI-safe DisplayPort Alt-Mode status snapshot for AppleAgx / IOCTLs. */
apple_atc_status_t apple_atc_phy_get_status(const apple_atc_phy_t *phy,
                                            apple_power_dp_altmode_status_t *out_status);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ATC_PHY_H_ */
