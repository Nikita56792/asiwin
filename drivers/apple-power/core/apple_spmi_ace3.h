/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon SPMI Controller (Gen1-3 / optional Gen4) & ACE3 (usbc,sn201202x,spmi)
 * USB-C Power Delivery Core Transport
 *
 * Pure freestanding C11 (zero libc / zero Windows headers / zero FPU ops).
 * Verified against upstream Linux drivers/spmi/spmi-apple-controller.c,
 * Asahi m1n1 src/spmi.c + src/tps6598x.c, and live Mac16,5 (T6041) IODT:
 *   - nub-spmi-a0 @ 0x509188000 (gen=3, 0x4000): hpm0@0xC (rid=0), hpm1@0xA (rid=1), hpm5@0x8 (rid=5)
 *   - nub-spmi-a1 @ 0x509198000 (gen=3, 0x4000): hpm2@0xC (rid=2)
 *   - Gen1-3 FIFO regs (M1/M2/M3/M4): STATUS +0x000 (RX_EMPTY=BIT(24)), CMD +0x004, RSP +0x008
 *   - Optional Gen4 FIFO regs:        STATUS +0x200 (RX_EMPTY=BIT(30)), CMD +0x210, RSP +0x220
 *   - Extended Register Read/Write Long opcodes: 0x38 (1..8B) / 0x30 (1..8B)
 *   - ACE3 logical register window: SELECT 0x0000 (bit7 trigger), SIZE 0x001F,
 *     DATA 0x0020..0x005F mapping TPS6598x/HPM INT_EVENT1, STATUS, POWER_STATUS,
 *     PD_STATUS, DATA_STATUS, DP_STATUS, USB4_STATUS, PDO/RDO, CMD1/DATA1.
 */

#ifndef APPLE_SPMI_ACE3_H_
#define APPLE_SPMI_ACE3_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_dvfs_pep.h"
#include "apple_ucm_pd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Live M4-Family Apple SPMI Bus Physical Bases & ACE3 HPM Slave IDs
 * (from hardware/t6041_mac16_5.json & hardware/mac16_5_iodt_summary.txt)
 * ========================================================================== */
#define APPLE_SPMI_T6041_NUB_A0_BASE      0x509188000ULL /* nub-spmi-a0 (gen=3: hpm0@C, hpm1@A, hpm5@8) */
#define APPLE_SPMI_T6041_NUB_A1_BASE      0x509198000ULL /* nub-spmi-a1 (gen=3: hpm2@C) */
#define APPLE_SPMI_T6041_NUB_A0_AUX1_BASE 0x509184000ULL /* nub-spmi-a0 reg[1] aux */
#define APPLE_SPMI_T6041_NUB_A0_AUX2_BASE 0x509180000ULL /* nub-spmi-a0 reg[2] aux */
#define APPLE_SPMI_T6041_NUB_A1_AUX1_BASE 0x509194000ULL /* nub-spmi-a1 reg[1] aux */
#define APPLE_SPMI_T6041_NUB_A1_AUX2_BASE 0x509190000ULL /* nub-spmi-a1 reg[2] aux */
#define APPLE_SPMI_T6040_NUB_A0_BASE      0x509188000ULL
#define APPLE_SPMI_T6040_NUB_A1_BASE      0x509198000ULL
#define APPLE_SPMI_T8132_NUB_A0_BASE      0x388908000ULL /* Live Mac16,13 M4 Donan nub-spmi-a0 */
#define APPLE_SPMI_T8132_NUB_A1_BASE      0x388A08000ULL /* Live Mac16,13 M4 Donan nub-spmi-a1 */
#define APPLE_SPMI_T8132_NUB_A0_AUX1_BASE 0x388904000ULL /* Live Mac16,13 nub-spmi-a0 reg[1] aux */
#define APPLE_SPMI_T8132_NUB_A0_AUX2_BASE 0x388900000ULL /* Live Mac16,13 nub-spmi-a0 reg[2] aux */
#define APPLE_SPMI_T8132_NUB_A1_AUX1_BASE 0x388A04000ULL /* Live Mac16,13 nub-spmi-a1 reg[1] aux */
#define APPLE_SPMI_T8132_NUB_A1_AUX2_BASE 0x388A00000ULL /* Live Mac16,13 nub-spmi-a1 reg[2] aux */
#define APPLE_SPMI_MMIO_DEFAULT_SIZE      0x4000u

/* ACE3 (usbc,sn201202x,spmi) 4-bit SPMI Slave IDs on live Mac16,5 (T6041) */
#define APPLE_ACE3_SID_HPM0               0x0Cu /* nub-spmi-a0 hpm0@C, rid=0 (USB-C Port 0 / tether) */
#define APPLE_ACE3_SID_HPM1               0x0Au /* nub-spmi-a0 hpm1@A, rid=1 (USB-C Port 1) */
#define APPLE_ACE3_SID_HPM5               0x08u /* nub-spmi-a0 hpm5@8, rid=5 (MagSafe 3 / non-contiguous rid!) */
#define APPLE_ACE3_SID_HPM2               0x0Cu /* nub-spmi-a1 hpm2@C, rid=2 (USB-C Port 2) */
#define APPLE_ACE3_MAX_SID                0x0Fu
#define APPLE_ACE3_NUB_A0_HPM_COUNT       3u
#define APPLE_ACE3_T8132_HPM_COUNT        3u
#define APPLE_ACE3_T604X_HPM_COUNT        4u
#define APPLE_ACE3_MAX_PORTS              4u

/* ==========================================================================
 * Apple SPMI Controller Register Offsets & Bitfields (spmi-apple-controller.c)
 * ========================================================================== */
/* Gen 1-3 (M1/M2/M3 and live M4 Mac16,5 gen=3: standard spmi-apple-controller layout) */
#define APPLE_SPMI_STATUS_REG             0x000u
#define APPLE_SPMI_CMD_REG                0x004u
#define APPLE_SPMI_RSP_REG                0x008u
#define APPLE_SPMI_GEN1_STATUS_REG        APPLE_SPMI_STATUS_REG
#define APPLE_SPMI_GEN1_CMD_REG           APPLE_SPMI_CMD_REG
#define APPLE_SPMI_GEN1_RSP_REG           APPLE_SPMI_RSP_REG
#define APPLE_SPMI_GEN1_MIN_MMIO_SIZE     0x010u

#define APPLE_SPMI_STAT_RX_EMPTY          (1u << 24)
#define APPLE_SPMI_STAT_RX_CNT_SHIFT      16u
#define APPLE_SPMI_STAT_RX_CNT_MASK       (0xFFu << APPLE_SPMI_STAT_RX_CNT_SHIFT)
#define APPLE_SPMI_STAT_TX_EMPTY          (1u << 8)
#define APPLE_SPMI_STAT_TX_CNT_MASK       0xFFu
#define APPLE_SPMI_GEN1_STAT_RX_EMPTY     APPLE_SPMI_STAT_RX_EMPTY
#define APPLE_SPMI_GEN1_STAT_TX_EMPTY     APPLE_SPMI_STAT_TX_EMPTY

/* Optional Gen 4+ FIFO layout (only used when explicitly detected/requested) */
#define APPLE_SPMI_GEN4_STATUS_REG        0x200u
#define APPLE_SPMI_GEN4_CMD_REG           0x210u
#define APPLE_SPMI_GEN4_RSP_REG           0x220u
#define APPLE_SPMI_GEN4_MIN_MMIO_SIZE     0x224u

#define APPLE_SPMI_GEN4_STAT_RX_EMPTY     (1u << 30)
#define APPLE_SPMI_GEN4_STAT_RX_CNT_SHIFT 16u
#define APPLE_SPMI_GEN4_STAT_RX_CNT_MASK  (0xFFu << APPLE_SPMI_GEN4_STAT_RX_CNT_SHIFT)
#define APPLE_SPMI_GEN4_STAT_TX_EMPTY     (1u << 14)
#define APPLE_SPMI_GEN4_STAT_TX_CNT_MASK  0xFFu

/* Shared SPMI CMD / RSP FIFO Header Word Layout */
#define APPLE_SPMI_CMD_OPCODE_MASK        0x000000FFu
#define APPLE_SPMI_CMD_SID_SHIFT          8u
#define APPLE_SPMI_CMD_SID_MASK           (0x7Fu << APPLE_SPMI_CMD_SID_SHIFT)
#define APPLE_SPMI_CMD_FINAL              (1u << 15)
#define APPLE_SPMI_CMD_ADDR_SHIFT         16u
#define APPLE_SPMI_CMD_ADDR_MASK          (0xFFFFu << APPLE_SPMI_CMD_ADDR_SHIFT)

#define APPLE_SPMI_RSP_OPCODE_MASK        0x000000FFu
#define APPLE_SPMI_RSP_SID_SHIFT          8u
#define APPLE_SPMI_RSP_SID_MASK           (0x7Fu << APPLE_SPMI_RSP_SID_SHIFT)
#define APPLE_SPMI_RSP_ACK                (1u << 15)
#define APPLE_SPMI_RSP_PARITY_SHIFT       16u
#define APPLE_SPMI_RSP_PARITY_MASK        (0xFFFFu << APPLE_SPMI_RSP_PARITY_SHIFT)

/* MIPI SPMI v2.0 Command Opcodes */
#define APPLE_SPMI_OPC_EXT_WRITE          0x00u /* Extended Register Write (8-bit addr, 1..16B) */
#define APPLE_SPMI_OPC_RESET              0x10u
#define APPLE_SPMI_OPC_SLEEP              0x11u
#define APPLE_SPMI_OPC_SHUTDOWN           0x12u
#define APPLE_SPMI_OPC_WAKEUP             0x13u
#define APPLE_SPMI_OPC_EXT_READ           0x20u /* Extended Register Read (8-bit addr, 1..16B) */
#define APPLE_SPMI_OPC_EXT_WRITEL         0x30u /* Extended Register Write Long (16-bit addr, 1..8B) */
#define APPLE_SPMI_OPC_EXT_READL          0x38u /* Extended Register Read Long (16-bit addr, 1..8B) */
#define APPLE_SPMI_OPC_REG0_WRITE         0x80u /* Register 0 Write (7-bit payload in [6:0]) */

#define APPLE_SPMI_EXT_MAX_BYTES          16u
#define APPLE_SPMI_EXT_LONG_MAX_BYTES     8u
#define APPLE_SPMI_POLL_MAX_ITERS         500u
#define APPLE_SPMI_POLL_STEP_US           10u
#define APPLE_SPMI_RX_DRAIN_LIMIT         32u

/* Exact upstream Linux spmi-apple-controller.c command header packer:
 *   bits [7:0]   = opc | (len - 1)   (byte count encoded in low bits of opc)
 *   bits [14:8]  = sid               (4-bit SPMI Slave ID)
 *   bit  [15]    = 1                 (CMD_FINAL / active)
 *   bits [31:16] = saddr             (8-bit or 16-bit slave register address)
 */
static inline uint32_t apple_spmi_pack_cmd(uint8_t opc,
                                           uint8_t sid,
                                           uint16_t saddr,
                                           uint8_t len)
{
    uint32_t bc = (len > 0u) ? (uint32_t)(len - 1u) : 0u;
    return (uint32_t)opc |
           ((uint32_t)(sid & 0x0Fu) << APPLE_SPMI_CMD_SID_SHIFT) |
           ((uint32_t)saddr << APPLE_SPMI_CMD_ADDR_SHIFT) |
           bc |
           APPLE_SPMI_CMD_FINAL;
}

/* ==========================================================================
 * ACE3 (usbc,sn201202x,spmi) Indirect Register Bridge & Logical Map
 * ========================================================================== */
#define APPLE_ACE3_SPMI_REG_SELECT        0x0000u /* Logical 7-bit HPM reg selector */
#define APPLE_ACE3_SPMI_REG_SIZE          0x001Fu /* Logical register byte size */
#define APPLE_ACE3_SPMI_REG_DATA          0x0020u /* Logical register payload window (64B) */
#define APPLE_ACE3_SELECT_TRIGGER         0x80u   /* Bit 7 triggers selection; clears when ready */
#define APPLE_ACE3_SELECT_POLL_MAX        64u     /* Bounded selection poll ceiling */
#define APPLE_ACE3_MAX_REG_LEN            64u

/* Logical ACE3 / TPS6598x HPM registers */
#define APPLE_ACE3_REG_VID                APPLE_PD_REG_VID
#define APPLE_ACE3_REG_MODE               APPLE_PD_REG_MODE
#define APPLE_ACE3_REG_CMD1               APPLE_PD_REG_CMD1
#define APPLE_ACE3_REG_DATA1              APPLE_PD_REG_DATA1
#define APPLE_ACE3_REG_VERSION            APPLE_PD_REG_VERSION
#define APPLE_ACE3_REG_INT_EVENT1         APPLE_PD_REG_INT_EVENT1
#define APPLE_ACE3_REG_INT_MASK1          APPLE_PD_REG_INT_MASK1
#define APPLE_ACE3_REG_INT_CLEAR1         APPLE_PD_REG_INT_CLEAR1
#define APPLE_ACE3_REG_STATUS             APPLE_PD_REG_STATUS
#define APPLE_ACE3_REG_USB4_STATUS        APPLE_PD_REG_USB4_STATUS
#define APPLE_ACE3_REG_POWER_STATUS       APPLE_PD_REG_POWER_STATUS
#define APPLE_ACE3_REG_PD_STATUS          APPLE_PD_REG_PD_STATUS
#define APPLE_ACE3_REG_DP_STATUS          APPLE_PD_REG_DP_STATUS
#define APPLE_ACE3_REG_DATA_STATUS        APPLE_PD_REG_DATA_STATUS

/* ==========================================================================
 * Types & Status Codes
 * ========================================================================== */
typedef enum {
    APPLE_SPMI_OK              = 0,
    APPLE_SPMI_ERR_INVALID_ARG = -1,
    APPLE_SPMI_ERR_NOT_INIT    = -2,
    APPLE_SPMI_ERR_TX_BUSY     = -3,
    APPLE_SPMI_ERR_TIMEOUT     = -4,
    APPLE_SPMI_ERR_NACK        = -5,
    APPLE_SPMI_ERR_PARITY      = -6,
    APPLE_SPMI_ERR_PROTO       = -7,
    APPLE_SPMI_ERR_SHORT_RSP   = -8,
    APPLE_SPMI_ERR_BUS_FAULT   = -9
} apple_spmi_status_t;

typedef enum {
    APPLE_SPMI_GEN1 = 1, /* Legacy M1/M2: 0x000/0x004/0x008, RX_EMPTY=BIT(24) */
    APPLE_SPMI_GEN3 = 3, /* Live M4 Mac16,5 (gen=3): 0x000/0x004/0x008, RX_EMPTY=BIT(24) */
    APPLE_SPMI_GEN4 = 4  /* Optional Gen4+: 0x200/0x210/0x220, RX_EMPTY=BIT(30) */
} apple_spmi_gen_t;

typedef struct {
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t offset, uint32_t val);
    void     (*udelay)(void *ctx, uint32_t usec);
    /* Optional: returns mapped MMIO window size in bytes (0 = unmapped). */
    uint64_t (*region_size)(void *ctx);
    void     *ctx;
} apple_spmi_mmio_ops_t;

typedef struct {
    apple_spmi_gen_t      gen;
    apple_spmi_mmio_ops_t mmio;
    uint32_t              status_off;
    uint32_t              cmd_off;
    uint32_t              rsp_off;
    uint32_t              rx_empty_mask;
    uint32_t              tx_empty_mask;
    uint32_t              tx_count;
    uint32_t              rx_count;
    uint32_t              error_count;
    apple_spmi_status_t   last_error;
    bool                  initialized;
} apple_spmi_ctrl_t;

/* Live Mac16,5 (T6041/T6040) ACE3 HPM descriptor (preserving non-contiguous rid=0,1,2,5) */
typedef struct {
    uint8_t bus_index;    /* 0 = nub-spmi-a0, 1 = nub-spmi-a1 */
    uint8_t spmi_sid;     /* 4-bit SPMI Slave ID (0xC, 0xA, 0x8, 0xC) */
    uint8_t logical_port; /* Compact UCM port slot index (0..3) */
    uint8_t rid;          /* Live ADT rid (0, 1, 5 on a0; 2 on a1) */
    bool    is_magsafe;   /* True for hpm5@8 MagSafe 3 controller */
} apple_ace3_hpm_desc_t;

/* Polled ACE3 HPM status snapshot across INT_EVENT1, STATUS, POWER, DATA, DP */
typedef struct {
    uint8_t  sid;
    uint64_t int_event1;
    uint64_t status;
    uint16_t power_status;
    uint64_t data_status;
    uint32_t dp_status;
    bool     dp_status_valid;
} apple_ace3_snapshot_t;

/* ==========================================================================
 * Public API
 * ========================================================================== */

/* Identify known M4 nub-spmi-a0/a1 MMIO bases and return expected controller gen (GEN3). */
bool apple_spmi_is_known_mmio_base(uint64_t phys_base, apple_spmi_gen_t *out_gen);

/* Identify companion nub-spmi-a0/a1 aux BARs (reg[1]/reg[2]) so KMDF never misroutes them to PASemi I2C. */
bool apple_spmi_is_aux_mmio_base(uint64_t phys_base);

/* Return live Mac16,5 (T604x) ACE3 HPM descriptor table (hpm0@C, hpm1@A, hpm5@8, hpm2@C). */
const apple_ace3_hpm_desc_t *apple_ace3_get_t604x_hpm_table(size_t *out_count);

/* Return live Mac16,13 (T8132) ACE3 HPM descriptor table (hpm0@C, hpm1@A, hpm5@8 on nub-spmi-a0). */
const apple_ace3_hpm_desc_t *apple_ace3_get_t8132_hpm_table(size_t *out_count);

/* Return SoC-specific ACE3 HPM descriptor table (T8132: 3 on a0; T6040/T6041: 4 on a0+a1). */
const apple_ace3_hpm_desc_t *apple_ace3_get_hpm_table(apple_soc_id_t soc_id, size_t *out_count);

/* Automatic transport selection: SPMI when M4 nub-spmi BAR is present, else SPB/PASemi I2C. */
apple_ucm_transport_t apple_ucm_select_transport(apple_soc_id_t soc_id,
                                                 bool has_spmi_bar,
                                                 bool has_spb_i2c,
                                                 bool has_pasemi_i2c_bar);

/* Initialize an Apple SPMI controller instance (GEN1/GEN3 or optional GEN4). */
apple_spmi_status_t apple_spmi_init(apple_spmi_ctrl_t *ctrl,
                                    apple_spmi_gen_t gen,
                                    const apple_spmi_mmio_ops_t *mmio);

/* MIPI SPMI Extended Register Read Long (opcode 0x38, 16-bit reg, 1..8 bytes). */
apple_spmi_status_t apple_spmi_ext_read_long(apple_spmi_ctrl_t *ctrl,
                                             uint8_t sid,
                                             uint16_t reg,
                                             uint8_t *buf,
                                             size_t len);

/* MIPI SPMI Extended Register Write Long (opcode 0x30, 16-bit reg, 1..8 bytes). */
apple_spmi_status_t apple_spmi_ext_write_long(apple_spmi_ctrl_t *ctrl,
                                              uint8_t sid,
                                              uint16_t reg,
                                              const uint8_t *buf,
                                              size_t len);

/* MIPI SPMI Extended Register Read (opcode 0x20, 8-bit reg, 1..16 bytes). */
apple_spmi_status_t apple_spmi_ext_read(apple_spmi_ctrl_t *ctrl,
                                        uint8_t sid,
                                        uint8_t reg,
                                        uint8_t *buf,
                                        size_t len);

/* MIPI SPMI Extended Register Write (opcode 0x00, 8-bit reg, 1..16 bytes). */
apple_spmi_status_t apple_spmi_ext_write(apple_spmi_ctrl_t *ctrl,
                                         uint8_t sid,
                                         uint8_t reg,
                                         const uint8_t *buf,
                                         size_t len);

/* MIPI SPMI Register 0 Write (opcode 0x80 | val7) and slave management commands. */
apple_spmi_status_t apple_spmi_reg0_write(apple_spmi_ctrl_t *ctrl, uint8_t sid, uint8_t val7);
apple_spmi_status_t apple_spmi_send_cmd(apple_spmi_ctrl_t *ctrl, uint8_t sid, uint8_t opcode);

/* ACE3 (usbc,sn201202x,spmi) logical register read/write over SPMI Ext Read/Write Long. */
apple_spmi_status_t apple_ace3_read_reg(apple_spmi_ctrl_t *ctrl,
                                        uint8_t sid,
                                        uint8_t reg,
                                        uint8_t *buf,
                                        size_t len);

apple_spmi_status_t apple_ace3_write_reg(apple_spmi_ctrl_t *ctrl,
                                         uint8_t sid,
                                         uint8_t reg,
                                         const uint8_t *buf,
                                         size_t len);

/* Poll ACE3 INT_EVENT1, STATUS, POWER_STATUS, DATA_STATUS, and DP_STATUS in one pass. */
apple_spmi_status_t apple_ace3_poll_snapshot(apple_spmi_ctrl_t *ctrl,
                                             uint8_t sid,
                                             apple_ace3_snapshot_t *out_snap);

/* Build drop-in apple_pd_i2c_ops_t callbacks backed by Apple SPMI ACE3 (pass sid as i2c_addr). */
apple_spmi_status_t apple_ace3_build_pd_ops(apple_spmi_ctrl_t *ctrl,
                                            apple_pd_i2c_ops_t *out_ops);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_SPMI_ACE3_H_ */
