/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon SPMI Controller (Gen1-3 / optional Gen4) & ACE3 (usbc,sn201202x,spmi)
 * USB-C Power Delivery Core Transport
 *
 * Pure freestanding C11 implementation (zero libc / zero Windows headers / zero FPU ops).
 */

#include "apple_spmi_ace3.h"

/* ==========================================================================
 * Freestanding Memory & Endian Helpers
 * ========================================================================== */

static void spmi_zero_bytes(void *ptr, size_t len)
{
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0u; i < len; i++) {
        p[i] = 0u;
    }
}

static uint16_t spmi_rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t spmi_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t spmi_rd_le64(const uint8_t *p)
{
    return (uint64_t)spmi_rd_le32(p) | ((uint64_t)spmi_rd_le32(p + 4) << 32);
}

static uint32_t spmi_mmio_r32(const apple_spmi_ctrl_t *ctrl, uint32_t off)
{
    return ctrl->mmio.read32(ctrl->mmio.ctx, off);
}

static void spmi_mmio_w32(const apple_spmi_ctrl_t *ctrl, uint32_t off, uint32_t val)
{
    ctrl->mmio.write32(ctrl->mmio.ctx, off, val);
}

static void spmi_udelay(const apple_spmi_ctrl_t *ctrl, uint32_t usec)
{
    if (ctrl->mmio.udelay != NULL) {
        ctrl->mmio.udelay(ctrl->mmio.ctx, usec);
    }
}

static apple_spmi_status_t spmi_fail(apple_spmi_ctrl_t *ctrl, apple_spmi_status_t err)
{
    if (ctrl != NULL) {
        ctrl->error_count++;
        ctrl->last_error = err;
    }
    return err;
}

/* ==========================================================================
 * Known M4 SPMI Bases, Live Mac16,5 HPM Topology & Transport Selector
 * ========================================================================== */

static const apple_ace3_hpm_desc_t g_t604x_hpm_table[APPLE_ACE3_T604X_HPM_COUNT] = {
    { 0u, APPLE_ACE3_SID_HPM0, 0u, 0u, false }, /* nub-spmi-a0: hpm0@C (rid=0, USB-C Port 0) */
    { 0u, APPLE_ACE3_SID_HPM1, 1u, 1u, false }, /* nub-spmi-a0: hpm1@A (rid=1, USB-C Port 1) */
    { 0u, APPLE_ACE3_SID_HPM5, 3u, 5u, true  }, /* nub-spmi-a0: hpm5@8 (rid=5, MagSafe 3) */
    { 1u, APPLE_ACE3_SID_HPM2, 2u, 2u, false }  /* nub-spmi-a1: hpm2@C (rid=2, USB-C Port 2) */
};

/* Live Mac16,13 (T8132) HPM topology: ONLY nub-spmi-a0 is populated (2 USB-C + MagSafe 3);
 * nub-spmi-a1 has NO hpm2@0x0C slave and must not be probed. */
static const apple_ace3_hpm_desc_t g_t8132_hpm_table[APPLE_ACE3_T8132_HPM_COUNT] = {
    { 0u, APPLE_ACE3_SID_HPM0, 0u, 0u, false }, /* nub-spmi-a0: hpm0@C (rid=0, USB-C Port 0) */
    { 0u, APPLE_ACE3_SID_HPM1, 1u, 1u, false }, /* nub-spmi-a0: hpm1@A (rid=1, USB-C Port 1) */
    { 0u, APPLE_ACE3_SID_HPM5, 2u, 5u, true  }  /* nub-spmi-a0: hpm5@8 (rid=5, MagSafe 3) */
};

bool apple_spmi_is_known_mmio_base(uint64_t phys_base, apple_spmi_gen_t *out_gen)
{
    if (phys_base == APPLE_SPMI_T6041_NUB_A0_BASE ||
        phys_base == APPLE_SPMI_T6041_NUB_A1_BASE ||
        phys_base == APPLE_SPMI_T8132_NUB_A0_BASE ||
        phys_base == APPLE_SPMI_T8132_NUB_A1_BASE) {
        /* Live Mac16,5 IODT reports "gen" = <03000000> (gen=3: 0x000/0x004/0x008, BIT(24)),
         * matching upstream Linux drivers/spmi/spmi-apple-controller.c. */
        if (out_gen != NULL) {
            *out_gen = APPLE_SPMI_GEN3;
        }
        return true;
    }
    return false;
}

bool apple_spmi_is_aux_mmio_base(uint64_t phys_base)
{
    return (phys_base == APPLE_SPMI_T6041_NUB_A0_AUX1_BASE ||
            phys_base == APPLE_SPMI_T6041_NUB_A0_AUX2_BASE ||
            phys_base == APPLE_SPMI_T6041_NUB_A1_AUX1_BASE ||
            phys_base == APPLE_SPMI_T6041_NUB_A1_AUX2_BASE ||
            phys_base == APPLE_SPMI_T8132_NUB_A0_AUX1_BASE ||
            phys_base == APPLE_SPMI_T8132_NUB_A0_AUX2_BASE ||
            phys_base == APPLE_SPMI_T8132_NUB_A1_AUX1_BASE ||
            phys_base == APPLE_SPMI_T8132_NUB_A1_AUX2_BASE);
}

const apple_ace3_hpm_desc_t *apple_ace3_get_t604x_hpm_table(size_t *out_count)
{
    if (out_count != NULL) {
        *out_count = APPLE_ACE3_T604X_HPM_COUNT;
    }
    return g_t604x_hpm_table;
}

const apple_ace3_hpm_desc_t *apple_ace3_get_t8132_hpm_table(size_t *out_count)
{
    if (out_count != NULL) {
        *out_count = APPLE_ACE3_T8132_HPM_COUNT;
    }
    return g_t8132_hpm_table;
}

const apple_ace3_hpm_desc_t *apple_ace3_get_hpm_table(apple_soc_id_t soc_id, size_t *out_count)
{
    if (soc_id == APPLE_SOC_T8132) {
        return apple_ace3_get_t8132_hpm_table(out_count);
    }
    return apple_ace3_get_t604x_hpm_table(out_count);
}

apple_ucm_transport_t apple_ucm_select_transport(apple_soc_id_t soc_id,
                                                 bool has_spmi_bar,
                                                 bool has_spb_i2c,
                                                 bool has_pasemi_i2c_bar)
{
    (void)soc_id;
    if (has_spmi_bar) {
        return APPLE_UCM_TRANSPORT_SPMI_ACE3;
    }
    if (has_spb_i2c) {
        return APPLE_UCM_TRANSPORT_SPB_I2C;
    }
    if (has_pasemi_i2c_bar) {
        return APPLE_UCM_TRANSPORT_PASEMI_I2C;
    }
    return APPLE_UCM_TRANSPORT_NONE;
}

/* ==========================================================================
 * Apple SPMI Controller Initialization & Raw FIFO Transaction Engine
 * ========================================================================== */

apple_spmi_status_t apple_spmi_init(apple_spmi_ctrl_t *ctrl,
                                    apple_spmi_gen_t gen,
                                    const apple_spmi_mmio_ops_t *mmio)
{
    if (ctrl == NULL || mmio == NULL || mmio->read32 == NULL || mmio->write32 == NULL) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }
    if (gen != APPLE_SPMI_GEN1 && gen != APPLE_SPMI_GEN3 && gen != APPLE_SPMI_GEN4) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }

    uint64_t min_size = (gen == APPLE_SPMI_GEN4)
                            ? (uint64_t)APPLE_SPMI_GEN4_MIN_MMIO_SIZE
                            : (uint64_t)APPLE_SPMI_GEN1_MIN_MMIO_SIZE;
    if (mmio->region_size != NULL && mmio->region_size(mmio->ctx) < min_size) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }

    spmi_zero_bytes(ctrl, sizeof(*ctrl));
    ctrl->gen  = gen;
    ctrl->mmio = *mmio;

    if (gen == APPLE_SPMI_GEN4) {
        ctrl->status_off    = APPLE_SPMI_GEN4_STATUS_REG;
        ctrl->cmd_off       = APPLE_SPMI_GEN4_CMD_REG;
        ctrl->rsp_off       = APPLE_SPMI_GEN4_RSP_REG;
        ctrl->rx_empty_mask = APPLE_SPMI_GEN4_STAT_RX_EMPTY;
        ctrl->tx_empty_mask = APPLE_SPMI_GEN4_STAT_TX_EMPTY;
    } else {
        /* Gen 1-3 (including live M4 Mac16,5 gen=3): 0x000/0x004/0x008, RX_EMPTY=BIT(24) */
        ctrl->status_off    = APPLE_SPMI_STATUS_REG;
        ctrl->cmd_off       = APPLE_SPMI_CMD_REG;
        ctrl->rsp_off       = APPLE_SPMI_RSP_REG;
        ctrl->rx_empty_mask = APPLE_SPMI_STAT_RX_EMPTY;
        ctrl->tx_empty_mask = APPLE_SPMI_STAT_TX_EMPTY;
    }

    /* Fail-closed dead-bus check on initial STATUS read */
    uint32_t st = spmi_mmio_r32(ctrl, ctrl->status_off);
    if (st == 0xFFFFFFFFu) {
        return spmi_fail(ctrl, APPLE_SPMI_ERR_BUS_FAULT);
    }

    ctrl->initialized = true;
    return APPLE_SPMI_OK;
}

static apple_spmi_status_t spmi_wait_rx_ready(apple_spmi_ctrl_t *ctrl)
{
    for (uint32_t iter = 0u; iter < APPLE_SPMI_POLL_MAX_ITERS; iter++) {
        uint32_t st = spmi_mmio_r32(ctrl, ctrl->status_off);
        if (st == 0xFFFFFFFFu) {
            return APPLE_SPMI_ERR_BUS_FAULT;
        }
        if ((st & ctrl->rx_empty_mask) == 0u) {
            return APPLE_SPMI_OK;
        }
        spmi_udelay(ctrl, APPLE_SPMI_POLL_STEP_US);
    }
    return APPLE_SPMI_ERR_TIMEOUT;
}

static apple_spmi_status_t spmi_raw_xfer(apple_spmi_ctrl_t *ctrl,
                                         uint8_t sid,
                                         uint32_t cmd_word,
                                         const uint8_t *tx_buf,
                                         size_t tx_len,
                                         uint8_t *rx_buf,
                                         size_t rx_len)
{
    if (ctrl == NULL || !ctrl->initialized) {
        return APPLE_SPMI_ERR_NOT_INIT;
    }
    if (sid > APPLE_ACE3_MAX_SID ||
        tx_len > APPLE_SPMI_EXT_MAX_BYTES ||
        rx_len > APPLE_SPMI_EXT_MAX_BYTES) {
        return spmi_fail(ctrl, APPLE_SPMI_ERR_INVALID_ARG);
    }
    if ((tx_len > 0u && tx_buf == NULL) || (rx_len > 0u && rx_buf == NULL)) {
        return spmi_fail(ctrl, APPLE_SPMI_ERR_INVALID_ARG);
    }

    uint8_t expected_opc = (uint8_t)(cmd_word & APPLE_SPMI_CMD_OPCODE_MASK);

    /* 1. Ensure TX FIFO is empty (bounded wait; never spin forever) */
    bool tx_ready = false;
    for (uint32_t iter = 0u; iter < APPLE_SPMI_POLL_MAX_ITERS; iter++) {
        uint32_t st = spmi_mmio_r32(ctrl, ctrl->status_off);
        if (st == 0xFFFFFFFFu) {
            return spmi_fail(ctrl, APPLE_SPMI_ERR_BUS_FAULT);
        }
        if ((st & ctrl->tx_empty_mask) != 0u) {
            tx_ready = true;
            break;
        }
        spmi_udelay(ctrl, APPLE_SPMI_POLL_STEP_US);
    }
    if (!tx_ready) {
        return spmi_fail(ctrl, APPLE_SPMI_ERR_TX_BUSY);
    }

    /* 2. Bounded drain of any stale RX FIFO words before issuing command */
    for (uint32_t d = 0u; d < APPLE_SPMI_RX_DRAIN_LIMIT; d++) {
        uint32_t st = spmi_mmio_r32(ctrl, ctrl->status_off);
        if (st == 0xFFFFFFFFu) {
            return spmi_fail(ctrl, APPLE_SPMI_ERR_BUS_FAULT);
        }
        if ((st & ctrl->rx_empty_mask) != 0u) {
            break;
        }
        (void)spmi_mmio_r32(ctrl, ctrl->rsp_off);
    }
    if ((spmi_mmio_r32(ctrl, ctrl->status_off) & ctrl->rx_empty_mask) == 0u) {
        return spmi_fail(ctrl, APPLE_SPMI_ERR_BUS_FAULT);
    }

    /* 3. Push SPMI command header word + little-endian 32-bit payload words */
    spmi_mmio_w32(ctrl, ctrl->cmd_off, cmd_word);

    for (size_t i = 0u; i < tx_len;) {
        uint32_t data_word = 0u;
        for (uint32_t b = 0u; b < 4u && i < tx_len; b++, i++) {
            data_word |= ((uint32_t)tx_buf[i]) << (b * 8u);
        }
        spmi_mmio_w32(ctrl, ctrl->cmd_off, data_word);
    }
    ctrl->tx_count++;

    /* 4. Wait for response header word & validate echoed opcode + SID */
    apple_spmi_status_t wait_st = spmi_wait_rx_ready(ctrl);
    if (wait_st != APPLE_SPMI_OK) {
        return spmi_fail(ctrl, wait_st);
    }
    uint32_t rsp_hdr = spmi_mmio_r32(ctrl, ctrl->rsp_off);
    if (rsp_hdr == 0xFFFFFFFFu) {
        return spmi_fail(ctrl, APPLE_SPMI_ERR_BUS_FAULT);
    }

    uint8_t rsp_opc = (uint8_t)(rsp_hdr & APPLE_SPMI_RSP_OPCODE_MASK);
    uint8_t rsp_sid = (uint8_t)((rsp_hdr & APPLE_SPMI_RSP_SID_MASK) >> APPLE_SPMI_RSP_SID_SHIFT);
    if (rsp_opc != expected_opc || rsp_sid != sid) {
        return spmi_fail(ctrl, APPLE_SPMI_ERR_PROTO);
    }

    /* 5. Read response payload words (if rx_len > 0) into a staging buffer first
     *    so rx_buf is NEVER partially corrupted on short reply or parity/NACK failure. */
    uint8_t tmp_rx[APPLE_SPMI_EXT_MAX_BYTES];
    spmi_zero_bytes(tmp_rx, sizeof(tmp_rx));

    for (size_t i = 0u; i < rx_len;) {
        uint32_t st = spmi_mmio_r32(ctrl, ctrl->status_off);
        if (st == 0xFFFFFFFFu) {
            return spmi_fail(ctrl, APPLE_SPMI_ERR_BUS_FAULT);
        }
        if ((st & ctrl->rx_empty_mask) != 0u) {
            return spmi_fail(ctrl, APPLE_SPMI_ERR_SHORT_RSP);
        }
        uint32_t word = spmi_mmio_r32(ctrl, ctrl->rsp_off);
        for (uint32_t b = 0u; b < 4u && i < rx_len; b++, i++) {
            tmp_rx[i] = (uint8_t)((word >> (b * 8u)) & 0xFFu);
        }
    }

    /* 6. Verify per-byte read frame parity mask OR write/command ACK bit (fail-closed!) */
    uint32_t parity_bits = (rsp_hdr & APPLE_SPMI_RSP_PARITY_MASK) >> APPLE_SPMI_RSP_PARITY_SHIFT;
    if (rx_len > 0u) {
        uint32_t expected_parity = (rx_len >= 16u) ? 0xFFFFu : ((1u << (uint32_t)rx_len) - 1u);
        if (parity_bits != expected_parity) {
            return spmi_fail(ctrl, APPLE_SPMI_ERR_PARITY);
        }
        for (size_t i = 0u; i < rx_len; i++) {
            rx_buf[i] = tmp_rx[i];
        }
    } else {
        if ((rsp_hdr & APPLE_SPMI_RSP_ACK) == 0u) {
            return spmi_fail(ctrl, APPLE_SPMI_ERR_NACK);
        }
    }

    ctrl->rx_count++;
    ctrl->last_error = APPLE_SPMI_OK;
    return APPLE_SPMI_OK;
}

/* ==========================================================================
 * Public MIPI SPMI Command Wrappers (using exact apple_spmi_pack_cmd)
 * ========================================================================== */

apple_spmi_status_t apple_spmi_ext_read_long(apple_spmi_ctrl_t *ctrl,
                                             uint8_t sid,
                                             uint16_t reg,
                                             uint8_t *buf,
                                             size_t len)
{
    if (len == 0u || len > APPLE_SPMI_EXT_LONG_MAX_BYTES || buf == NULL) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }
    uint32_t cmd = apple_spmi_pack_cmd(APPLE_SPMI_OPC_EXT_READL, sid, reg, (uint8_t)len);
    return spmi_raw_xfer(ctrl, sid, cmd, NULL, 0u, buf, len);
}

apple_spmi_status_t apple_spmi_ext_write_long(apple_spmi_ctrl_t *ctrl,
                                              uint8_t sid,
                                              uint16_t reg,
                                              const uint8_t *buf,
                                              size_t len)
{
    if (len == 0u || len > APPLE_SPMI_EXT_LONG_MAX_BYTES || buf == NULL) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }
    uint32_t cmd = apple_spmi_pack_cmd(APPLE_SPMI_OPC_EXT_WRITEL, sid, reg, (uint8_t)len);
    return spmi_raw_xfer(ctrl, sid, cmd, buf, len, NULL, 0u);
}

apple_spmi_status_t apple_spmi_ext_read(apple_spmi_ctrl_t *ctrl,
                                        uint8_t sid,
                                        uint8_t reg,
                                        uint8_t *buf,
                                        size_t len)
{
    if (len == 0u || len > APPLE_SPMI_EXT_MAX_BYTES || buf == NULL) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }
    uint32_t cmd = apple_spmi_pack_cmd(APPLE_SPMI_OPC_EXT_READ, sid, (uint16_t)reg, (uint8_t)len);
    return spmi_raw_xfer(ctrl, sid, cmd, NULL, 0u, buf, len);
}

apple_spmi_status_t apple_spmi_ext_write(apple_spmi_ctrl_t *ctrl,
                                         uint8_t sid,
                                         uint8_t reg,
                                         const uint8_t *buf,
                                         size_t len)
{
    if (len == 0u || len > APPLE_SPMI_EXT_MAX_BYTES || buf == NULL) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }
    uint32_t cmd = apple_spmi_pack_cmd(APPLE_SPMI_OPC_EXT_WRITE, sid, (uint16_t)reg, (uint8_t)len);
    return spmi_raw_xfer(ctrl, sid, cmd, buf, len, NULL, 0u);
}

apple_spmi_status_t apple_spmi_reg0_write(apple_spmi_ctrl_t *ctrl, uint8_t sid, uint8_t val7)
{
    if ((val7 & 0x80u) != 0u) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }
    uint8_t opc = (uint8_t)(APPLE_SPMI_OPC_REG0_WRITE | (val7 & 0x7Fu));
    uint16_t extra = (uint16_t)((uint16_t)val7 << 8);
    uint32_t cmd = apple_spmi_pack_cmd(opc, sid, extra, 0u);
    return spmi_raw_xfer(ctrl, sid, cmd, NULL, 0u, NULL, 0u);
}

apple_spmi_status_t apple_spmi_send_cmd(apple_spmi_ctrl_t *ctrl, uint8_t sid, uint8_t opcode)
{
    if (opcode != APPLE_SPMI_OPC_RESET &&
        opcode != APPLE_SPMI_OPC_SLEEP &&
        opcode != APPLE_SPMI_OPC_SHUTDOWN &&
        opcode != APPLE_SPMI_OPC_WAKEUP) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }
    uint32_t cmd = apple_spmi_pack_cmd(opcode, sid, 0u, 0u);
    return spmi_raw_xfer(ctrl, sid, cmd, NULL, 0u, NULL, 0u);
}

/* ==========================================================================
 * ACE3 (usbc,sn201202x,spmi) Logical Register Access over SPMI Ext Read/Write Long
 * ========================================================================== */

static apple_spmi_status_t ace3_select_reg(apple_spmi_ctrl_t *ctrl, uint8_t sid, uint8_t reg)
{
    if ((reg & APPLE_ACE3_SELECT_TRIGGER) != 0u) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }

    /* Trigger logical register selection via MIPI SPMI Register 0 Write (0x80 | reg)
     * as verified on live M4 ACE3 silicon (m1n1/src/tps6598x.c). */
    apple_spmi_status_t st = apple_spmi_reg0_write(ctrl, sid, reg);
    if (st != APPLE_SPMI_OK) {
        return st;
    }

    /* Poll reg 0x0000 via SPMI Extended Register Read Long (0x38) until trigger bit clears. */
    uint8_t trig = (uint8_t)(reg | APPLE_ACE3_SELECT_TRIGGER);
    for (uint32_t poll = 0u; poll < APPLE_ACE3_SELECT_POLL_MAX; poll++) {
        uint8_t val = 0xFFu;
        st = apple_spmi_ext_read_long(ctrl, sid, APPLE_ACE3_SPMI_REG_SELECT, &val, 1u);
        if (st != APPLE_SPMI_OK) {
            return st;
        }
        if (val == reg) {
            return APPLE_SPMI_OK;
        }
        if (val != trig) {
            return spmi_fail(ctrl, APPLE_SPMI_ERR_PROTO);
        }
        spmi_udelay(ctrl, 100u);
    }

    return spmi_fail(ctrl, APPLE_SPMI_ERR_TIMEOUT);
}

apple_spmi_status_t apple_ace3_read_reg(apple_spmi_ctrl_t *ctrl,
                                        uint8_t sid,
                                        uint8_t reg,
                                        uint8_t *buf,
                                        size_t len)
{
    if (ctrl == NULL || !ctrl->initialized) {
        return APPLE_SPMI_ERR_NOT_INIT;
    }
    if (buf == NULL || len == 0u || len > APPLE_ACE3_MAX_REG_LEN) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }

    apple_spmi_status_t st = ace3_select_reg(ctrl, sid, reg);
    if (st != APPLE_SPMI_OK) {
        return st;
    }

    size_t offset = 0u;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > APPLE_SPMI_EXT_LONG_MAX_BYTES) {
            chunk = APPLE_SPMI_EXT_LONG_MAX_BYTES;
        }
        uint16_t spmi_addr = (uint16_t)(APPLE_ACE3_SPMI_REG_DATA + (uint16_t)offset);
        st = apple_spmi_ext_read_long(ctrl, sid, spmi_addr, buf + offset, chunk);
        if (st != APPLE_SPMI_OK) {
            return st;
        }
        offset += chunk;
    }
    return APPLE_SPMI_OK;
}

apple_spmi_status_t apple_ace3_write_reg(apple_spmi_ctrl_t *ctrl,
                                         uint8_t sid,
                                         uint8_t reg,
                                         const uint8_t *buf,
                                         size_t len)
{
    if (ctrl == NULL || !ctrl->initialized) {
        return APPLE_SPMI_ERR_NOT_INIT;
    }
    if (buf == NULL || len == 0u || len > APPLE_ACE3_MAX_REG_LEN) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }

    apple_spmi_status_t st = ace3_select_reg(ctrl, sid, reg);
    if (st != APPLE_SPMI_OK) {
        return st;
    }

    size_t offset = 0u;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > APPLE_SPMI_EXT_LONG_MAX_BYTES) {
            chunk = APPLE_SPMI_EXT_LONG_MAX_BYTES;
        }
        uint16_t spmi_addr = (uint16_t)(APPLE_ACE3_SPMI_REG_DATA + (uint16_t)offset);
        st = apple_spmi_ext_write_long(ctrl, sid, spmi_addr, buf + offset, chunk);
        if (st != APPLE_SPMI_OK) {
            return st;
        }
        offset += chunk;
    }
    return APPLE_SPMI_OK;
}

apple_spmi_status_t apple_ace3_poll_snapshot(apple_spmi_ctrl_t *ctrl,
                                             uint8_t sid,
                                             apple_ace3_snapshot_t *out_snap)
{
    if (ctrl == NULL || !ctrl->initialized) {
        return APPLE_SPMI_ERR_NOT_INIT;
    }
    if (out_snap == NULL || sid > APPLE_ACE3_MAX_SID) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }

    spmi_zero_bytes(out_snap, sizeof(*out_snap));
    out_snap->sid = sid;

    uint8_t int_buf[8]  = { 0u };
    uint8_t st_buf[8]   = { 0u };
    uint8_t pwr_buf[2]  = { 0u };
    uint8_t data_buf[8] = { 0u };
    uint8_t dp_buf[4]   = { 0u };

    apple_spmi_status_t st = apple_ace3_read_reg(ctrl, sid, APPLE_PD_REG_INT_EVENT1, int_buf, sizeof(int_buf));
    if (st != APPLE_SPMI_OK) {
        return st;
    }
    st = apple_ace3_read_reg(ctrl, sid, APPLE_PD_REG_STATUS, st_buf, 4u);
    if (st != APPLE_SPMI_OK) {
        return st;
    }
    st = apple_ace3_read_reg(ctrl, sid, APPLE_PD_REG_POWER_STATUS, pwr_buf, sizeof(pwr_buf));
    if (st != APPLE_SPMI_OK) {
        return st;
    }
    st = apple_ace3_read_reg(ctrl, sid, APPLE_PD_REG_DATA_STATUS, data_buf, 4u);
    if (st != APPLE_SPMI_OK) {
        return st;
    }

    out_snap->int_event1   = spmi_rd_le64(int_buf);
    out_snap->status       = spmi_rd_le64(st_buf);
    out_snap->power_status = spmi_rd_le16(pwr_buf);
    out_snap->data_status  = spmi_rd_le64(data_buf);

    /* DP_STATUS (0x58) is optional on non-DP firmware builds; capture best-effort */
    if (apple_ace3_read_reg(ctrl, sid, APPLE_ACE3_REG_DP_STATUS, dp_buf, sizeof(dp_buf)) == APPLE_SPMI_OK) {
        out_snap->dp_status       = spmi_rd_le32(dp_buf);
        out_snap->dp_status_valid = true;
    }

    return APPLE_SPMI_OK;
}

/* ==========================================================================
 * Bridge Callbacks into apple_ucm_pd.c (apple_pd_i2c_ops_t)
 * ========================================================================== */

static int ace3_pd_read_reg_cb(void *ctx, uint8_t sid, uint8_t reg, uint8_t *buf, size_t len)
{
    apple_spmi_ctrl_t *ctrl = (apple_spmi_ctrl_t *)ctx;
    return (apple_ace3_read_reg(ctrl, sid, reg, buf, len) == APPLE_SPMI_OK) ? 0 : -1;
}

static int ace3_pd_write_reg_cb(void *ctx, uint8_t sid, uint8_t reg, const uint8_t *buf, size_t len)
{
    apple_spmi_ctrl_t *ctrl = (apple_spmi_ctrl_t *)ctx;
    return (apple_ace3_write_reg(ctrl, sid, reg, buf, len) == APPLE_SPMI_OK) ? 0 : -1;
}

static void ace3_pd_udelay_cb(void *ctx, uint32_t usec)
{
    apple_spmi_ctrl_t *ctrl = (apple_spmi_ctrl_t *)ctx;
    if (ctrl != NULL && ctrl->mmio.udelay != NULL) {
        ctrl->mmio.udelay(ctrl->mmio.ctx, usec);
    }
}

apple_spmi_status_t apple_ace3_build_pd_ops(apple_spmi_ctrl_t *ctrl,
                                            apple_pd_i2c_ops_t *out_ops)
{
    if (ctrl == NULL || !ctrl->initialized || out_ops == NULL) {
        return APPLE_SPMI_ERR_INVALID_ARG;
    }
    spmi_zero_bytes(out_ops, sizeof(*out_ops));
    out_ops->read_reg  = ace3_pd_read_reg_cb;
    out_ops->write_reg = ace3_pd_write_reg_cb;
    out_ops->udelay    = ace3_pd_udelay_cb;
    out_ops->ctx       = ctrl;
    return APPLE_SPMI_OK;
}
