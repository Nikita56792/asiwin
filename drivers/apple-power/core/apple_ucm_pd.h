/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple CD3217 / ACE (TPS6598x-derived) USB-C Power Delivery over I2C Core
 *
 * Pure freestanding C11 (zero libc / zero Windows headers).
 * Supports:
 *   - Plug/unplug & CC1/CC2 orientation detection
 *   - USB PD 3.0 SPR (5V–20V) & USB PD 3.1 EPR (28V/5A 140W Fixed + EPR AVS) decode
 *   - USB Host (DFP) / Device (UFP) Data Role Swap & Power Role Swap
 *   - USB4 / Thunderbolt / DisplayPort Alt-Mode PHY mux state notifications
 *   - Synthesized TCPCI register translation for Windows UcmTcpciCx
 */

#ifndef APPLE_UCM_PD_H_
#define APPLE_UCM_PD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_atc_phy.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Apple CD3217 / ACE3 HPM Logical Register Addresses (I2C & SPMI)
 * ========================================================================== */
#define APPLE_PD_REG_VID                  0x00u /* 4 bytes: Vendor ID */
#define APPLE_PD_REG_MODE                 0x03u /* 4 bytes: "APP ", "PTCH", "BOOT", "DBMa" */
#define APPLE_PD_REG_CMD1                 0x08u /* 4 bytes: HPM FourCC command */
#define APPLE_PD_REG_DATA1                0x09u /* 64 bytes: command data/result */
#define APPLE_PD_REG_VERSION              0x0Fu /* 4 bytes: firmware version */
#define APPLE_PD_REG_INT_EVENT1           0x14u /* 8 bytes: pending interrupt mask */
#define APPLE_PD_REG_INT_MASK1            0x16u /* 8 bytes: interrupt enable mask */
#define APPLE_PD_REG_INT_CLEAR1           0x18u /* 8 bytes: interrupt W1C clear */
#define APPLE_PD_REG_STATUS               0x1Au /* 8 bytes: plug, CC, roles, VBUS */
#define APPLE_PD_REG_USB4_STATUS          0x24u /* 4 bytes: ACE3 USB4/TBT status */
#define APPLE_PD_REG_ACTIVE_CONTRACT_PDO  0x34u /* 4 bytes: negotiated PD 3.0/3.1 PDO */
#define APPLE_PD_REG_ACTIVE_CONTRACT_RDO  0x35u /* 4 bytes: negotiated PD RDO */
#define APPLE_PD_REG_POWER_STATUS         0x3Fu /* 2 bytes: power role & Type-C current */
#define APPLE_PD_REG_PD_STATUS            0x40u /* 4 bytes: PD port/policy status */
#define APPLE_PD_REG_DP_STATUS            0x58u /* 4 bytes: ACE3 / TPS6598x DP status */
#define APPLE_PD_REG_DATA_STATUS          0x5Fu /* 5 bytes: USB2/USB3/DP/USB4/TBT mux */

/* INT_EVENT1 bits (TPS6598x / Apple CD3217 / ACE) */
#define APPLE_PD_INT_PLUG_EVENT           (1ULL << 3)
#define APPLE_PD_INT_PR_SWAP_COMPLETE     (1ULL << 4)
#define APPLE_PD_INT_DR_SWAP_COMPLETE     (1ULL << 5)
#define APPLE_PD_INT_NEW_CONTRACT_CONSUMER (1ULL << 12)
#define APPLE_PD_INT_NEW_CONTRACT_PROVIDER (1ULL << 13)
#define APPLE_PD_INT_POWER_STATUS_UPDATE  (1ULL << 24)
#define APPLE_PD_INT_DATA_STATUS_UPDATE   (1ULL << 25)
#define APPLE_PD_INT_CMD1_COMPLETE        (1ULL << 30)
#define APPLE_PD_INT_OVERCURRENT          (1ULL << 34)

/* STATUS register (0x1A) bit definitions */
#define APPLE_PD_STATUS_PLUG_PRESENT      (1ULL << 0)
#define APPLE_PD_STATUS_PLUG_UPSIDE_DOWN  (1ULL << 4) /* 0=CC1 normal, 1=CC2 flipped */
#define APPLE_PD_STATUS_PORT_ROLE_SOURCE  (1ULL << 5) /* 0=Sink, 1=Source */
#define APPLE_PD_STATUS_DATA_ROLE_DFP     (1ULL << 6) /* 0=UFP(Device), 1=DFP(Host) */
#define APPLE_PD_STATUS_VBUS_SHIFT        20u
#define APPLE_PD_STATUS_VBUS_MASK         (0x3ULL << APPLE_PD_STATUS_VBUS_SHIFT)

/* POWER_STATUS register (0x3F) bit definitions */
#define APPLE_PD_PWR_CONNECTION           (1u << 0)
#define APPLE_PD_PWR_IS_SOURCE            (1u << 1)
#define APPLE_PD_PWR_TYPEC_CUR_SHIFT      2u
#define APPLE_PD_PWR_TYPEC_CUR_MASK       (0x3u << APPLE_PD_PWR_TYPEC_CUR_SHIFT)

/* DATA_STATUS register (0x5F) bit definitions */
#define APPLE_PD_DATA_CONNECTION          (1ULL << 0)
#define APPLE_PD_DATA_ORIENTATION_FLIP    (1ULL << 1)
#define APPLE_PD_DATA_USB2                (1ULL << 4)
#define APPLE_PD_DATA_USB3                (1ULL << 5)
#define APPLE_PD_DATA_USB3_GEN2           (1ULL << 6)
#define APPLE_PD_DATA_USB_DATA_ROLE_DEV   (1ULL << 7) /* 0=Host(DFP), 1=Device(UFP) */
#define APPLE_PD_DATA_DP_CONNECTION       (1ULL << 8)
#define APPLE_PD_DATA_DP_SOURCE           (1ULL << 9)
#define APPLE_PD_DATA_DP_PIN_SHIFT        10u
#define APPLE_PD_DATA_DP_PIN_MASK         (0x3ULL << APPLE_PD_DATA_DP_PIN_SHIFT)
#define APPLE_PD_DATA_DP_HPD_IRQ          (1ULL << 14)
#define APPLE_PD_DATA_DP_HPD_LEVEL        (1ULL << 15)
#define APPLE_PD_DATA_TBT_CONNECTION      (1ULL << 16)
#define APPLE_PD_DATA_USB4_CONNECTION     (1ULL << 23)

/* DP Pin Assignment sub-values in DATA_STATUS[11:10] */
#define APPLE_PD_DP_PIN_C_4LANE           1u
#define APPLE_PD_DP_PIN_D_2LANE           2u
#define APPLE_PD_DP_PIN_E_4LANE           3u

/* VESA DisplayPort Alt-Mode Structured VDM (SVID 0xFF01) Definitions */
#define APPLE_PD_SVID_DISPLAYPORT         0xFF01u
#define APPLE_PD_VDM_SVID_SHIFT           16u
#define APPLE_PD_VDM_STRUCTURED           (1u << 15)
#define APPLE_PD_VDM_CMD_TYPE_SHIFT       6u
#define APPLE_PD_VDM_CMD_TYPE_MASK        (0x3u << APPLE_PD_VDM_CMD_TYPE_SHIFT)
#define APPLE_PD_VDM_CMD_MASK             0x1Fu

#define APPLE_PD_VDM_CMD_ENTER_MODE       0x04u
#define APPLE_PD_VDM_CMD_EXIT_MODE        0x05u
#define APPLE_PD_VDM_CMD_ATTENTION        0x06u
#define APPLE_PD_VDM_CMD_DP_STATUS        0x10u
#define APPLE_PD_VDM_CMD_DP_CONFIGURE     0x11u

/* DP Status VDO bits (VESA DP Alt-Mode on USB Type-C Spec) */
#define APPLE_PD_DP_STATUS_ENABLED        (1u << 2)
#define APPLE_PD_DP_STATUS_HPD_STATE      (1u << 7)
#define APPLE_PD_DP_STATUS_IRQ_HPD        (1u << 8)

/* DP Configure VDO fields */
#define APPLE_PD_DP_CFG_SELECT_MASK       0x03u
#define APPLE_PD_DP_CFG_SELECT_USB        0x00u
#define APPLE_PD_DP_CFG_SELECT_DP_UFP_D   0x02u
#define APPLE_PD_DP_CFG_PIN_SHIFT         8u
#define APPLE_PD_DP_CFG_PIN_MASK          (0xFFu << APPLE_PD_DP_CFG_PIN_SHIFT)

/* HPM CMD1 FourCC codes (little-endian wire order for I2C register) */
#define APPLE_PD_MODE_APP                 0x20505041u /* "APP " */
#define APPLE_PD_MODE_DBMA                0x614D4244u /* "DBMa" (m1n1 KIS debug tether) */
#define APPLE_PD_CMD_DATA_ROLE_SWAP       0x72445753u /* "SWDr" */
#define APPLE_PD_CMD_POWER_ROLE_SWAP      0x72505753u /* "SWPr" */
#define APPLE_PD_CMD_HARD_RESET           0x54535248u /* "HRST" */
#define APPLE_PD_CMD_GET_SOURCE_CAPS      0x43725347u /* "GSrC" */
#define APPLE_PD_CMD_SEND_VDM             0x734D4456u /* "VDMs" */
#define APPLE_PD_VDM_MAX_VDOS             6u

/* ==========================================================================
 * Enumerations & State Types
 * ========================================================================== */
typedef enum {
    APPLE_PD_OK              = 0,
    APPLE_PD_ERR_INVALID_ARG = -1,
    APPLE_PD_ERR_NOT_INIT    = -2,
    APPLE_PD_ERR_I2C         = -3,
    APPLE_PD_ERR_CMD_FAIL    = -4,
    APPLE_PD_ERR_NO_PLUG     = -5,
    APPLE_PD_ERR_BAD_PDO     = -6
} apple_pd_status_t;

typedef enum {
    APPLE_CC_NONE        = 0,
    APPLE_CC_CC1_NORMAL  = 1,
    APPLE_CC_CC2_FLIPPED = 2
} apple_cc_orientation_t;

typedef enum {
    APPLE_PD_POWER_NONE   = 0,
    APPLE_PD_POWER_SINK   = 1,
    APPLE_PD_POWER_SOURCE = 2
} apple_pd_power_role_t;

typedef enum {
    APPLE_PD_DATA_NONE       = 0,
    APPLE_PD_DATA_UFP_DEVICE = 1,
    APPLE_PD_DATA_DFP_HOST   = 2
} apple_pd_data_role_t;

typedef enum {
    APPLE_MUX_DISCONNECTED  = 0,
    APPLE_MUX_USB_ONLY      = 1, /* USB 2.0 / USB 3.x */
    APPLE_MUX_DP_4LANE      = 2, /* DisplayPort Alt-Mode 4-lane (Pin C/E) */
    APPLE_MUX_USB3_DP_2LANE = 3, /* USB 3.x + DisplayPort 2-lane (Pin D) */
    APPLE_MUX_USB4_TBT      = 4  /* USB4 / Thunderbolt 4/5 tunneled mode */
} apple_typec_mux_mode_t;

typedef enum {
    APPLE_PDO_KIND_FIXED     = 0,
    APPLE_PDO_KIND_BATTERY   = 1,
    APPLE_PDO_KIND_VARIABLE  = 2,
    APPLE_PDO_KIND_SPR_PPS   = 3,
    APPLE_PDO_KIND_EPR_AVS   = 4
} apple_pdo_kind_t;

typedef struct {
    bool             valid;
    apple_pdo_kind_t kind;
    bool             is_epr;          /* True for USB PD 3.1 EPR (>20V / up to 28V-48V) */
    uint32_t         raw_pdo;
    uint32_t         raw_rdo;
    uint32_t         voltage_mv;      /* Negotiated VBUS voltage (5000..28000+ mV) */
    uint32_t         min_voltage_mv;  /* For PPS/AVS range */
    uint32_t         current_ma;      /* Negotiated current in mA */
    uint32_t         power_mw;        /* Computed contract power in mW (e.g. 140000 for 140W) */
    uint8_t          object_pos;      /* RDO object position 1..13 */
} apple_pd_contract_t;

/* Synthesized TCPCI-compatible registers for Windows UcmTcpciCx IOCTLs */
typedef struct {
    uint8_t  cc_status;       /* TCPCI CC_STATUS (0x1D) */
    uint8_t  power_status;    /* TCPCI POWER_STATUS (0x1E) */
    uint8_t  fault_status;    /* TCPCI FAULT_STATUS (0x1F) */
    uint8_t  tcpc_control;    /* TCPCI TCPC_CONTROL (0x19) — Bit 0 = Plug Orientation */
    uint8_t  role_control;    /* TCPCI ROLE_CONTROL (0x1A) */
    uint8_t  power_control;   /* TCPCI POWER_CONTROL (0x1C) */
    uint16_t alert;           /* TCPCI ALERT (0x10) bitmask */
} apple_tcpci_regs_t;

/* UcmTcpciCx Alert Flags */
#define APPLE_TCPCI_ALERT_CC_STATUS       0x0001u
#define APPLE_TCPCI_ALERT_POWER_STATUS    0x0002u
#define APPLE_TCPCI_ALERT_RX_STATUS       0x0004u
#define APPLE_TCPCI_ALERT_FAULT           0x0200u
#define APPLE_TCPCI_ALERT_VENDOR_MUX      0x8000u

/* Event types queued for Windows UcmTcpciCx / USB-DRD / ATC-PHY consumers */
typedef enum {
    APPLE_UCM_EVT_NONE            = 0,
    APPLE_UCM_EVT_ATTACH          = 1,
    APPLE_UCM_EVT_DETACH          = 2,
    APPLE_UCM_EVT_PD_CONTRACT     = 3,
    APPLE_UCM_EVT_DATA_ROLE_SWAP  = 4,
    APPLE_UCM_EVT_POWER_ROLE_SWAP = 5,
    APPLE_UCM_EVT_MUX_CHANGE      = 6,
    APPLE_UCM_EVT_FAULT           = 7
} apple_ucm_event_kind_t;

typedef struct {
    apple_ucm_event_kind_t kind;
    uint8_t                port_index;
    apple_cc_orientation_t cc_orientation;
    apple_pd_power_role_t  power_role;
    apple_pd_data_role_t   data_role;
    apple_typec_mux_mode_t mux_mode;
    apple_pd_contract_t    contract;
    uint16_t               tcpci_alert_bits;
} apple_ucm_event_t;

#define APPLE_UCM_EVENT_QUEUE_CAP 16u

/* Freestanding I2C Transport Abstraction */
typedef struct {
    int  (*read_reg)(void *ctx, uint8_t i2c_addr, uint8_t reg, uint8_t *buf, size_t len);
    int  (*write_reg)(void *ctx, uint8_t i2c_addr, uint8_t reg, const uint8_t *buf, size_t len);
    void *ctx;
    /* Optional microsecond delay hook for bounded HPM command polling (nullable). */
    void (*udelay)(void *ctx, uint32_t usec);
} apple_pd_i2c_ops_t;

/* Direct Apple PASemi / S5L I2C Controller MMIO Registers (i2c0 @ 0x235010000) */
#define APPLE_PASEMI_I2C_MTXFIFO       0x00u
#define APPLE_PASEMI_I2C_MRXFIFO       0x04u
#define APPLE_PASEMI_I2C_SMSTA         0x14u
#define APPLE_PASEMI_I2C_IMASK         0x18u
#define APPLE_PASEMI_I2C_CTL           0x1Cu
#define APPLE_PASEMI_I2C_MIN_SIZE      0x20u

#define APPLE_PASEMI_I2C_TX_START      (1u << 8)
#define APPLE_PASEMI_I2C_TX_STOP       (1u << 9)
#define APPLE_PASEMI_I2C_TX_READ       (1u << 10)
#define APPLE_PASEMI_I2C_RX_EMPTY      (1u << 8)
#define APPLE_PASEMI_I2C_STA_MTN       (1u << 21) /* Master TX NACK */
#define APPLE_PASEMI_I2C_STA_MTA       (1u << 22) /* Master Arbitration Lost */
#define APPLE_PASEMI_I2C_STA_MTO       (1u << 23) /* Master Timeout */
#define APPLE_PASEMI_I2C_STA_XEN       (1u << 27) /* Transfer Ended */
#define APPLE_PASEMI_I2C_CTL_CLK_400K  0x05u      /* Default 24 MHz -> ~400 kHz divider */
#define APPLE_PASEMI_I2C_CTL_UJM       (1u << 8)  /* Auto-unjam state machine */
#define APPLE_PASEMI_I2C_CTL_MTR       (1u << 9)  /* Clear TX FIFO */
#define APPLE_PASEMI_I2C_CTL_MRR       (1u << 10) /* Clear RX FIFO */
#define APPLE_PASEMI_I2C_CTL_ENABLE    (1u << 11) /* Apple PASemi controller enable */

/* Real TI CD3217 PD Controller 7-bit I2C addresses on Apple Silicon i2c0 */
#define APPLE_CD3217_ADDR_PORT0        0x38u
#define APPLE_CD3217_ADDR_PORT1        0x3Fu
#define APPLE_CD3217_ADDR_PORT2        0x3Au
#define APPLE_CD3217_MAX_CONTROLLERS   3u
#define APPLE_UCM_MAX_CONTROLLERS      4u /* Up to 4 HPMs (M4 ACE3 hpm0/1/2/5 or M1/M2 CD3217) */

/* Active PD controller physical bus transport */
typedef enum {
    APPLE_UCM_TRANSPORT_NONE       = 0,
    APPLE_UCM_TRANSPORT_SPB_I2C    = 1, /* Windows SPB I2C target (M1/M2 CD3217) */
    APPLE_UCM_TRANSPORT_PASEMI_I2C = 2, /* Direct Apple PASemi I2C MMIO (M1/M2 CD3217) */
    APPLE_UCM_TRANSPORT_SPMI_ACE3  = 3  /* Apple SPMI Gen3/Gen4 MMIO (M4 ACE3 sn201202x) */
} apple_ucm_transport_t;

/* M2 (T8112) CD3217 hot-plug reconnect debounce delay (Linux tipd/core.c) */
#define APPLE_CD321X_DEBOUNCE_MS       500u

/* Per-Port USB-C Host Hot-Plug & M2 500 ms Debounce State Tracker */
typedef struct {
    bool     initial_snapshot_done;
    bool     prev_plug_present;
    bool     prev_host_connected;
    bool     awaiting_reconnect;
    bool     debounce_active;
    bool     recycle_pending;
    uint64_t debounce_start_ms;
    uint64_t last_change_tick_ms;
    uint32_t connect_gen;
    uint32_t disconnect_count;
    uint32_t recycle_ok_count;
} apple_ucm_hotplug_state_t;

typedef struct {
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t offset, uint32_t val);
    void     (*udelay)(void *ctx, uint32_t usec);
    void      *ctx;
} apple_pasemi_i2c_mmio_ops_t;

/* Per-Port Type-C PD Controller State */
typedef struct {
    uint8_t                port_index;
    uint8_t                i2c_addr;
    apple_pd_i2c_ops_t     ops;
    bool                   initialized;
    bool                   stub_mode;        /* True when initialized without I2C transport */
    uint32_t               mode_fourcc;      /* Raw MODE register (0x03), e.g. "APP " */
    bool                   connected;
    apple_cc_orientation_t cc_orientation;
    apple_pd_power_role_t  power_role;
    apple_pd_data_role_t   data_role;
    apple_typec_mux_mode_t mux_mode;
    apple_pd_contract_t    contract;
    apple_tcpci_regs_t     tcpci;
    bool                   overcurrent_fault;

    /* DisplayPort 1.4 Alt-Mode & Attached Apple ATC-PHY Crossbar State */
    apple_atc_phy_t          *atc_phy;
    apple_dp_pin_assignment_t dp_pin_assignment;
    bool                      dp_hpd_high;
    bool                      dp_hpd_irq_pending;
    uint32_t                  dp_status_vdo;
    uint32_t                  dp_config_vdo;

    /* Raw CD3217 telemetry & per-port USB host hot-plug debounce state */
    uint32_t                  status_raw;
    uint32_t                  data_status_raw;
    uint32_t                  i2c_error_count;
    apple_ucm_hotplug_state_t hotplug;

    /* Ring buffer of pending UcmTcpciCx / mux events */
    apple_ucm_event_t      events[APPLE_UCM_EVENT_QUEUE_CAP];
    uint32_t               evt_head;
    uint32_t               evt_tail;
    uint32_t               evt_count;
} apple_ucm_pd_port_t;

/* ==========================================================================
 * Public API
 * ========================================================================== */

/* Pure USB PD 3.0 / 3.1 EPR PDO + RDO decoder. */
apple_pd_status_t apple_pd_decode_contract(uint32_t raw_pdo,
                                           uint32_t raw_rdo,
                                           apple_pd_contract_t *out_contract);

/* Initialize a CD3217 / ACE Type-C port controller over I2C and read initial state. */
apple_pd_status_t apple_ucm_pd_init(apple_ucm_pd_port_t *port,
                                    uint8_t port_index,
                                    uint8_t i2c_addr,
                                    const apple_pd_i2c_ops_t *ops);

/* Initialize a port into a clean disconnected stub state (when UCM0 lacks SPB I2C). */
apple_pd_status_t apple_ucm_pd_init_disconnected(apple_ucm_pd_port_t *port,
                                                 uint8_t port_index,
                                                 uint8_t i2c_addr);

/* Process HPM interrupt (reads INT_EVENT1, clears it, updates state, queues UCM events). */
apple_pd_status_t apple_ucm_pd_handle_irq(apple_ucm_pd_port_t *port);

/* Actively poll live HPM STATUS/POWER_STATUS/DATA_STATUS/PDO/RDO (for GPIO-IRQ-less polling). */
apple_pd_status_t apple_ucm_pd_poll(apple_ucm_pd_port_t *port);

/* Poll live HPM registers and advance per-port M2 500 ms hot-plug debounce state tracker. */
apple_pd_status_t apple_ucm_pd_poll_with_time(apple_ucm_pd_port_t *port, uint64_t now_ms);

/* Pure CD3217 host-attach classifier (ignores pure power-only chargers & device-role attaches). */
bool apple_ucm_is_host_attach(uint32_t status_raw, uint32_t data_status_raw);

/* Per-port M2 500 ms hot-plug debounce tracker helpers (freestanding & unit-testable). */
void apple_ucm_hotplug_init(apple_ucm_hotplug_state_t *hp);
void apple_ucm_hotplug_update(apple_ucm_hotplug_state_t *hp,
                              uint32_t status_raw,
                              uint32_t data_status_raw,
                              uint64_t now_ms);
void apple_ucm_hotplug_ack_recycle(apple_ucm_hotplug_state_t *hp);

/* Issue USB Host/Device Data Role Swap (SWDr) or Power Role Swap (SWPr). */
apple_pd_status_t apple_ucm_pd_request_data_role_swap(apple_ucm_pd_port_t *port,
                                                      apple_pd_data_role_t target_role);

apple_pd_status_t apple_ucm_pd_request_power_role_swap(apple_ucm_pd_port_t *port,
                                                       apple_pd_power_role_t target_role);

/* Issue PD Hard Reset (HRST). */
apple_pd_status_t apple_ucm_pd_hard_reset(apple_ucm_pd_port_t *port);

/* Pop next queued UcmTcpciCx / mux event (returns false if empty). */
bool apple_ucm_pd_pop_event(apple_ucm_pd_port_t *port, apple_ucm_event_t *out_evt);

/* Snapshot synthesized TCPCI registers for UcmTcpciCx GET_STATUS / GET_CONTROL. */
apple_pd_status_t apple_ucm_pd_get_tcpci_regs(const apple_ucm_pd_port_t *port,
                                              apple_tcpci_regs_t *out_regs);

/* Attach an Apple ATC-PHY instance to this UCM-PD port and sync initial mux state. */
apple_pd_status_t apple_ucm_pd_attach_atc_phy(apple_ucm_pd_port_t *port,
                                              apple_atc_phy_t *phy);

/* Synchronize current UCM-PD mux / orientation / DP pin assignment / HPD to ATC-PHY. */
apple_pd_status_t apple_ucm_pd_sync_atc_phy(apple_ucm_pd_port_t *port);

/* Process VESA DP Alt-Mode Structured VDM (SVID 0xFF01) & drive ATC-PHY crossbar. */
apple_pd_status_t apple_ucm_pd_handle_dp_vdm(apple_ucm_pd_port_t *port,
                                             uint32_t vdm_header,
                                             uint32_t vdo);

/* Transmit a USB PD Structured/Unstructured VDM via HPM DATA1 + "VDMs" (blocked on DBMa). */
apple_pd_status_t apple_ucm_pd_tx_vdm(apple_ucm_pd_port_t *port,
                                      uint32_t vdm_header,
                                      const uint32_t *vdos,
                                      uint8_t vdo_count);

/* Query current DisplayPort Alt-Mode status snapshot (for IOCTL_APPLE_POWER_GET_DP_ALTMODE). */
apple_pd_status_t apple_ucm_pd_get_dp_altmode_status(const apple_ucm_pd_port_t *port,
                                                     apple_power_dp_altmode_status_t *out_status);

/* Freestanding direct Apple PASemi I2C MMIO transfers for TI CD3217 (length-prefixed SMBus). */
int apple_pasemi_i2c_cd3217_read_reg(const apple_pasemi_i2c_mmio_ops_t *mmio,
                                     uint8_t i2c_addr,
                                     uint8_t reg,
                                     uint8_t *buf,
                                     size_t len);

int apple_pasemi_i2c_cd3217_write_reg(const apple_pasemi_i2c_mmio_ops_t *mmio,
                                      uint8_t i2c_addr,
                                      uint8_t reg,
                                      const uint8_t *buf,
                                      size_t len);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_UCM_PD_H_ */
