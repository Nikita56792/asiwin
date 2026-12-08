/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple CD3217 / ACE (TPS6598x-derived) USB-C Power Delivery over I2C Core
 *
 * Pure freestanding C11 implementation (zero libc / zero Windows headers).
 */

#include "apple_ucm_pd.h"

/* ==========================================================================
 * Freestanding Little-Endian Helpers
 * ========================================================================== */

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_le64(uint8_t *p, uint64_t v)
{
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static void zero_bytes(void *ptr, size_t len)
{
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0u; i < len; i++) {
        p[i] = 0u;
    }
}

/* ==========================================================================
 * Event Ring Queue
 * ========================================================================== */

static void pd_push_event(apple_ucm_pd_port_t *port,
                          apple_ucm_event_kind_t kind,
                          uint16_t alert_bits)
{
    if (port->evt_count >= APPLE_UCM_EVENT_QUEUE_CAP) {
        /* Drop oldest event to preserve freshest hardware state */
        port->evt_head = (port->evt_head + 1u) % APPLE_UCM_EVENT_QUEUE_CAP;
        port->evt_count--;
    }

    apple_ucm_event_t *e = &port->events[port->evt_tail];
    zero_bytes(e, sizeof(*e));
    e->kind             = kind;
    e->port_index       = port->port_index;
    e->cc_orientation   = port->cc_orientation;
    e->power_role       = port->power_role;
    e->data_role        = port->data_role;
    e->mux_mode         = port->mux_mode;
    e->contract         = port->contract;
    e->tcpci_alert_bits = alert_bits;

    port->evt_tail = (port->evt_tail + 1u) % APPLE_UCM_EVENT_QUEUE_CAP;
    port->evt_count++;
    port->tcpci.alert |= alert_bits;
}

bool apple_ucm_pd_pop_event(apple_ucm_pd_port_t *port, apple_ucm_event_t *out_evt)
{
    if (port == NULL || out_evt == NULL || port->evt_count == 0u) {
        return false;
    }
    *out_evt = port->events[port->evt_head];
    port->evt_head = (port->evt_head + 1u) % APPLE_UCM_EVENT_QUEUE_CAP;
    port->evt_count--;
    if (port->evt_count == 0u) {
        port->tcpci.alert = 0u;
    }
    return true;
}

/* ==========================================================================
 * USB PD 3.0 SPR & USB PD 3.1 EPR Contract Decoder
 * ========================================================================== */

apple_pd_status_t apple_pd_decode_contract(uint32_t raw_pdo,
                                           uint32_t raw_rdo,
                                           apple_pd_contract_t *out_contract)
{
    if (out_contract == NULL) {
        return APPLE_PD_ERR_INVALID_ARG;
    }
    zero_bytes(out_contract, sizeof(*out_contract));
    out_contract->raw_pdo = raw_pdo;
    out_contract->raw_rdo = raw_rdo;

    if (raw_pdo == 0u) {
        return APPLE_PD_OK;
    }

    uint32_t pdo_type = (raw_pdo >> 30) & 0x3u;
    uint8_t obj_pos = (uint8_t)((raw_rdo >> 28) & 0x0Fu);
    out_contract->object_pos = obj_pos;

    if (pdo_type == 0u) {
        /* Fixed Supply PDO (USB PD 3.0 SPR 5V-20V & USB PD 3.1 EPR 28V/36V/48V) */
        uint32_t v_mv = ((raw_pdo >> 10) & 0x3FFu) * 50u;
        uint32_t max_c_ma = (raw_pdo & 0x3FFu) * 10u;
        uint32_t op_c_ma = max_c_ma;
        if (raw_rdo != 0u) {
            uint32_t rdo_op = ((raw_rdo >> 10) & 0x3FFu) * 10u;
            if (rdo_op > 0u && rdo_op <= max_c_ma) {
                op_c_ma = rdo_op;
            }
        }
        bool epr_flag = (((raw_pdo >> 23) & 1u) != 0u) || (v_mv > 20000u) || (obj_pos >= 8u);
        out_contract->kind           = APPLE_PDO_KIND_FIXED;
        out_contract->is_epr         = epr_flag;
        out_contract->voltage_mv     = v_mv;
        out_contract->min_voltage_mv = v_mv;
        out_contract->current_ma     = op_c_ma;
        out_contract->power_mw       = (uint32_t)(((uint64_t)v_mv * (uint64_t)op_c_ma) / 1000ULL);
        out_contract->valid          = (v_mv >= 5000u);
        return out_contract->valid ? APPLE_PD_OK : APPLE_PD_ERR_BAD_PDO;
    }

    if (pdo_type == 3u) {
        /* Augmented PDO (APDO): SPR PPS (subtype 0) or EPR AVS (subtype 1) */
        uint32_t subtype = (raw_pdo >> 28) & 0x3u;
        if (subtype == 1u) {
            /* USB PD 3.1 EPR AVS (Adjustable Voltage Supply, 15V..28V/36V/48V) */
            uint32_t max_v_mv = ((raw_pdo >> 17) & 0x1FFu) * 100u;
            uint32_t min_v_mv = ((raw_pdo >> 8) & 0xFFu) * 100u;
            uint32_t pdp_w    = raw_pdo & 0xFFu;
            uint32_t req_v_mv = max_v_mv;
            uint32_t req_c_ma = (max_v_mv > 0u) ? ((pdp_w * 1000000u) / max_v_mv) : 0u;

            if (raw_rdo != 0u) {
                /* EPR AVS RDO: Output Voltage in 25mV units [20:9], Op Current in 50mA units [6:0] */
                uint32_t rdo_v = ((raw_rdo >> 9) & 0xFFFu) * 25u;
                uint32_t rdo_c = (raw_rdo & 0x7Fu) * 50u;
                if (rdo_v >= min_v_mv && rdo_v <= max_v_mv) {
                    req_v_mv = rdo_v;
                }
                if (rdo_c > 0u) {
                    req_c_ma = rdo_c;
                }
            }
            uint32_t pwr_mw = (uint32_t)(((uint64_t)req_v_mv * (uint64_t)req_c_ma) / 1000ULL);
            if (pdp_w > 0u && pwr_mw > pdp_w * 1000u) {
                pwr_mw = pdp_w * 1000u;
            }

            out_contract->kind           = APPLE_PDO_KIND_EPR_AVS;
            out_contract->is_epr         = true;
            out_contract->voltage_mv     = req_v_mv;
            out_contract->min_voltage_mv = min_v_mv;
            out_contract->current_ma     = req_c_ma;
            out_contract->power_mw       = pwr_mw;
            out_contract->valid          = (req_v_mv >= 15000u);
            return out_contract->valid ? APPLE_PD_OK : APPLE_PD_ERR_BAD_PDO;
        }

        if (subtype == 0u) {
            /* SPR PPS */
            uint32_t max_v_mv = ((raw_pdo >> 17) & 0xFFu) * 100u;
            uint32_t min_v_mv = ((raw_pdo >> 8) & 0xFFu) * 100u;
            uint32_t max_c_ma = (raw_pdo & 0x7Fu) * 50u;
            uint32_t req_v_mv = max_v_mv;
            uint32_t req_c_ma = max_c_ma;
            if (raw_rdo != 0u) {
                uint32_t rdo_v = ((raw_rdo >> 9) & 0x7FFu) * 20u;
                uint32_t rdo_c = (raw_rdo & 0x7Fu) * 50u;
                if (rdo_v >= min_v_mv && rdo_v <= max_v_mv) {
                    req_v_mv = rdo_v;
                }
                if (rdo_c > 0u && rdo_c <= max_c_ma) {
                    req_c_ma = rdo_c;
                }
            }
            out_contract->kind           = APPLE_PDO_KIND_SPR_PPS;
            out_contract->is_epr         = false;
            out_contract->voltage_mv     = req_v_mv;
            out_contract->min_voltage_mv = min_v_mv;
            out_contract->current_ma     = req_c_ma;
            out_contract->power_mw       = (uint32_t)(((uint64_t)req_v_mv * (uint64_t)req_c_ma) / 1000ULL);
            out_contract->valid          = (req_v_mv >= 3300u);
            return out_contract->valid ? APPLE_PD_OK : APPLE_PD_ERR_BAD_PDO;
        }
    }

    return APPLE_PD_ERR_BAD_PDO;
}

/* ==========================================================================
 * Synthesized TCPCI Register Translation (for Windows UcmTcpciCx)
 * ========================================================================== */

static void pd_sync_tcpci_regs(apple_ucm_pd_port_t *port, uint16_t power_status_hw)
{
    uint8_t cc_status = 0u;
    uint8_t pwr_status = 0u;
    uint8_t tcpc_ctrl = 0u;
    uint8_t role_ctrl = 0x4Au; /* Default DRP Rd/Rp */
    uint8_t pwr_ctrl = 0u;

    if (port->connected) {
        /* TCPCI CC_STATUS: Bit 4 = ConnectResult (1=Rd/Sink, 0=Rp/Source) */
        if (port->power_role == APPLE_PD_POWER_SINK) {
            cc_status |= (1u << 4);
            /* Active CC line reports Rp 3.0A (0x3) or Rp default (0x1) */
            uint8_t rp = (port->contract.current_ma >= 3000u) ? 0x3u : 0x1u;
            if (port->cc_orientation == APPLE_CC_CC2_FLIPPED) {
                cc_status |= (uint8_t)(rp << 2);
                tcpc_ctrl |= 0x01u; /* Plug Orientation = CC2 */
            } else {
                cc_status |= rp;
            }
            pwr_status |= (1u << 2); /* VBUS_PRESENT */
            pwr_status |= (1u << 0); /* SINKING_VBUS */
            role_ctrl = 0x0Au;       /* Sink Rd/Rd */
        } else {
            /* Sourcing: active CC line sees Rd (0x2) */
            if (port->cc_orientation == APPLE_CC_CC2_FLIPPED) {
                cc_status |= (uint8_t)(0x2u << 2);
                tcpc_ctrl |= 0x01u;
            } else {
                cc_status |= 0x2u;
            }
            pwr_status |= (1u << 2); /* VBUS_PRESENT */
            pwr_status |= (1u << 4); /* SOURCING_VBUS */
            if (port->contract.voltage_mv > 5500u) {
                pwr_status |= (1u << 5); /* SOURCING_HIGH_VOLTAGE */
            }
            role_ctrl = 0x05u;       /* Source Rp/Rp */
        }
        if ((power_status_hw & APPLE_PD_PWR_CONNECTION) != 0u) {
            pwr_status |= (1u << 3); /* VBUS_PRESENT_DETECTION_ENABLED */
        }
    }

    port->tcpci.cc_status    = cc_status;
    port->tcpci.power_status = pwr_status;
    port->tcpci.fault_status = port->overcurrent_fault ? 0x08u : 0x00u; /* VBUS_OC */
    port->tcpci.tcpc_control = tcpc_ctrl;
    port->tcpci.role_control = role_ctrl;
    port->tcpci.power_control = pwr_ctrl;
}

static apple_typec_mux_mode_t decode_mux_mode(bool connected, uint64_t data_status)
{
    if (!connected || (data_status & APPLE_PD_DATA_CONNECTION) == 0ULL) {
        return APPLE_MUX_DISCONNECTED;
    }
    if ((data_status & (APPLE_PD_DATA_USB4_CONNECTION | APPLE_PD_DATA_TBT_CONNECTION)) != 0ULL) {
        return APPLE_MUX_USB4_TBT;
    }
    if ((data_status & APPLE_PD_DATA_DP_CONNECTION) != 0ULL) {
        uint32_t pin = (uint32_t)((data_status & APPLE_PD_DATA_DP_PIN_MASK) >>
                                  APPLE_PD_DATA_DP_PIN_SHIFT);
        if (pin == APPLE_PD_DP_PIN_D_2LANE || (data_status & APPLE_PD_DATA_USB3) != 0ULL) {
            return APPLE_MUX_USB3_DP_2LANE;
        }
        return APPLE_MUX_DP_4LANE;
    }
    if ((data_status & (APPLE_PD_DATA_USB2 | APPLE_PD_DATA_USB3)) != 0ULL) {
        return APPLE_MUX_USB_ONLY;
    }
    return APPLE_MUX_USB_ONLY;
}

static apple_dp_pin_assignment_t decode_dp_pin_assignment(apple_typec_mux_mode_t mux_mode,
                                                        uint64_t data_status)
{
    if (mux_mode == APPLE_MUX_USB3_DP_2LANE) {
        return APPLE_DP_PIN_D;
    }
    if (mux_mode == APPLE_MUX_DP_4LANE) {
        uint32_t pin = (uint32_t)((data_status & APPLE_PD_DATA_DP_PIN_MASK) >>
                                  APPLE_PD_DATA_DP_PIN_SHIFT);
        if (pin == APPLE_PD_DP_PIN_E_4LANE) {
            return APPLE_DP_PIN_E;
        }
        return APPLE_DP_PIN_C;
    }
    return APPLE_DP_PIN_NONE;
}

static apple_pd_status_t pd_sync_atc_phy_internal(apple_ucm_pd_port_t *port)
{
    if (port == NULL || port->atc_phy == NULL || !port->atc_phy->initialized) {
        return APPLE_PD_OK;
    }

    apple_atc_config_t cfg;
    zero_bytes(&cfg, sizeof(cfg));
    cfg.orientation = (port->cc_orientation == APPLE_CC_CC2_FLIPPED)
                          ? APPLE_ATC_ORIENT_FLIPPED
                          : APPLE_ATC_ORIENT_NORMAL;
    cfg.link_rate   = APPLE_DP_LINK_RATE_NONE; /* Use port max (DP 1.4 HBR3) */

    if (!port->connected || port->mux_mode == APPLE_MUX_DISCONNECTED) {
        cfg.mode           = APPLE_ATC_MODE_OFF;
        cfg.pin_assignment = APPLE_DP_PIN_NONE;
        cfg.enable_aux     = false;
    } else if (port->mux_mode == APPLE_MUX_DP_4LANE) {
        cfg.mode           = APPLE_ATC_MODE_DP_4LANE;
        cfg.pin_assignment = (port->dp_pin_assignment == APPLE_DP_PIN_E)
                                 ? APPLE_DP_PIN_E
                                 : APPLE_DP_PIN_C;
        cfg.enable_aux     = true;
    } else if (port->mux_mode == APPLE_MUX_USB3_DP_2LANE) {
        cfg.mode           = APPLE_ATC_MODE_USB3_AND_DP_2LANE;
        cfg.pin_assignment = APPLE_DP_PIN_D;
        cfg.enable_aux     = true;
    } else {
        /* USB_ONLY or USB4_TBT fallback: configure SuperSpeed lanes, disable DP AUX */
        cfg.mode           = APPLE_ATC_MODE_USB3_ONLY;
        cfg.pin_assignment = APPLE_DP_PIN_NONE;
        cfg.enable_aux     = false;
    }

    apple_atc_status_t atc_st = apple_atc_phy_configure(port->atc_phy, &cfg);
    if (atc_st != APPLE_ATC_OK) {
        return APPLE_PD_ERR_CMD_FAIL;
    }

    if (cfg.mode == APPLE_ATC_MODE_DP_4LANE || cfg.mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE) {
        apple_dp_hpd_event_t hpd_evt = APPLE_DP_HPD_LOW;
        if (port->dp_hpd_irq_pending) {
            hpd_evt = APPLE_DP_HPD_IRQ;
            port->dp_hpd_irq_pending = false;
            port->dp_hpd_high = true;
        } else if (port->dp_hpd_high) {
            hpd_evt = APPLE_DP_HPD_HIGH;
        }
        if (apple_atc_phy_set_hpd(port->atc_phy, hpd_evt) != APPLE_ATC_OK) {
            return APPLE_PD_ERR_CMD_FAIL;
        }
    }

    return APPLE_PD_OK;
}

static apple_pd_status_t pd_refresh_state(apple_ucm_pd_port_t *port, bool emit_events)
{
    uint8_t status_buf[8] = { 0 };
    uint8_t pwr_buf[2]    = { 0 };
    uint8_t data_buf[8]   = { 0 };
    uint8_t pdo_buf[4]    = { 0 };
    uint8_t rdo_buf[4]    = { 0 };

    /*
     * Apple TI CD3217 reports 4 bytes for STATUS (0x1A) and 4..5 bytes for
     * DATA_STATUS (0x5F), whereas TPS6598x/ACE report 5..8 bytes. All decoded
     * fields live within the lower 4 bytes, so request 4 bytes for full
     * cross-generation compatibility.
     */
    if (port->ops.read_reg(port->ops.ctx, port->i2c_addr,
                           APPLE_PD_REG_STATUS, status_buf, 4u) != 0) {
        port->i2c_error_count++;
        return APPLE_PD_ERR_I2C;
    }
    if (port->ops.read_reg(port->ops.ctx, port->i2c_addr,
                           APPLE_PD_REG_POWER_STATUS, pwr_buf, sizeof(pwr_buf)) != 0) {
        port->i2c_error_count++;
        return APPLE_PD_ERR_I2C;
    }
    if (port->ops.read_reg(port->ops.ctx, port->i2c_addr,
                           APPLE_PD_REG_DATA_STATUS, data_buf, 4u) != 0) {
        port->i2c_error_count++;
        return APPLE_PD_ERR_I2C;
    }

    uint64_t status_reg = rd_le64(status_buf);
    uint16_t pwr_reg    = rd_le16(pwr_buf);
    uint64_t data_reg   = rd_le64(data_buf);

    port->status_raw      = (uint32_t)(status_reg & 0xFFFFFFFFULL);
    port->data_status_raw = (uint32_t)(data_reg & 0xFFFFFFFFULL);

    bool prev_connected           = port->connected;
    apple_pd_power_role_t prev_pr = port->power_role;
    apple_pd_data_role_t  prev_dr = port->data_role;
    apple_typec_mux_mode_t prev_mux = port->mux_mode;
    uint32_t prev_pdo             = port->contract.raw_pdo;
    uint32_t prev_rdo             = port->contract.raw_rdo;

    bool now_connected = ((status_reg & APPLE_PD_STATUS_PLUG_PRESENT) != 0ULL);
    port->connected = now_connected;

    if (!now_connected) {
        port->cc_orientation     = APPLE_CC_NONE;
        port->power_role         = APPLE_PD_POWER_NONE;
        port->data_role          = APPLE_PD_DATA_NONE;
        port->mux_mode           = APPLE_MUX_DISCONNECTED;
        port->dp_pin_assignment  = APPLE_DP_PIN_NONE;
        port->dp_hpd_high        = false;
        port->dp_hpd_irq_pending = false;
        port->dp_status_vdo      = 0u;
        port->dp_config_vdo      = 0u;
        zero_bytes(&port->contract, sizeof(port->contract));
        pd_sync_tcpci_regs(port, pwr_reg);
        (void)pd_sync_atc_phy_internal(port);

        if (emit_events && prev_connected) {
            pd_push_event(port, APPLE_UCM_EVT_DETACH,
                          APPLE_TCPCI_ALERT_CC_STATUS | APPLE_TCPCI_ALERT_POWER_STATUS);
        }
        return APPLE_PD_OK;
    }

    /* Plugged in: decode CC orientation, power role, data role, mux mode */
    port->cc_orientation = ((status_reg & APPLE_PD_STATUS_PLUG_UPSIDE_DOWN) != 0ULL)
                               ? APPLE_CC_CC2_FLIPPED
                               : APPLE_CC_CC1_NORMAL;
    port->power_role = ((status_reg & APPLE_PD_STATUS_PORT_ROLE_SOURCE) != 0ULL)
                           ? APPLE_PD_POWER_SOURCE
                           : APPLE_PD_POWER_SINK;
    port->data_role  = ((status_reg & APPLE_PD_STATUS_DATA_ROLE_DFP) != 0ULL)
                           ? APPLE_PD_DATA_DFP_HOST
                           : APPLE_PD_DATA_UFP_DEVICE;
    port->mux_mode   = decode_mux_mode(true, data_reg);
    port->dp_pin_assignment = decode_dp_pin_assignment(port->mux_mode, data_reg);
    if (port->mux_mode == APPLE_MUX_DP_4LANE || port->mux_mode == APPLE_MUX_USB3_DP_2LANE) {
        port->dp_hpd_high        = ((data_reg & APPLE_PD_DATA_DP_HPD_LEVEL) != 0ULL);
        port->dp_hpd_irq_pending = ((data_reg & APPLE_PD_DATA_DP_HPD_IRQ) != 0ULL);
        if (port->dp_hpd_irq_pending) {
            port->dp_hpd_high = true;
        }
    } else {
        port->dp_hpd_high        = false;
        port->dp_hpd_irq_pending = false;
    }

    /* Read active PD contract PDO & RDO */
    if (port->ops.read_reg(port->ops.ctx, port->i2c_addr,
                           APPLE_PD_REG_ACTIVE_CONTRACT_PDO, pdo_buf, sizeof(pdo_buf)) == 0 &&
        port->ops.read_reg(port->ops.ctx, port->i2c_addr,
                           APPLE_PD_REG_ACTIVE_CONTRACT_RDO, rdo_buf, sizeof(rdo_buf)) == 0) {
        uint32_t raw_pdo = rd_le32(pdo_buf);
        uint32_t raw_rdo = rd_le32(rdo_buf);
        if (raw_pdo != 0u) {
            (void)apple_pd_decode_contract(raw_pdo, raw_rdo, &port->contract);
        } else {
            zero_bytes(&port->contract, sizeof(port->contract));
        }
    }

    pd_sync_tcpci_regs(port, pwr_reg);
    (void)pd_sync_atc_phy_internal(port);

    if (emit_events) {
        if (!prev_connected) {
            pd_push_event(port, APPLE_UCM_EVT_ATTACH,
                          APPLE_TCPCI_ALERT_CC_STATUS | APPLE_TCPCI_ALERT_POWER_STATUS);
        }
        if (port->contract.valid &&
            (port->contract.raw_pdo != prev_pdo || port->contract.raw_rdo != prev_rdo)) {
            pd_push_event(port, APPLE_UCM_EVT_PD_CONTRACT,
                          APPLE_TCPCI_ALERT_POWER_STATUS | APPLE_TCPCI_ALERT_RX_STATUS);
        }
        if (prev_connected && port->data_role != prev_dr) {
            pd_push_event(port, APPLE_UCM_EVT_DATA_ROLE_SWAP,
                          APPLE_TCPCI_ALERT_RX_STATUS);
        }
        if (prev_connected && port->power_role != prev_pr) {
            pd_push_event(port, APPLE_UCM_EVT_POWER_ROLE_SWAP,
                          APPLE_TCPCI_ALERT_POWER_STATUS);
        }
        if (port->mux_mode != prev_mux) {
            pd_push_event(port, APPLE_UCM_EVT_MUX_CHANGE,
                          APPLE_TCPCI_ALERT_VENDOR_MUX);
        }
    }

    return APPLE_PD_OK;
}

static apple_pd_status_t pd_send_hpm_cmd(apple_ucm_pd_port_t *port, uint32_t cmd_fourcc)
{
    uint8_t cmd_bytes[4];
    wr_le32(cmd_bytes, cmd_fourcc);

    if (port->ops.write_reg(port->ops.ctx, port->i2c_addr,
                            APPLE_PD_REG_CMD1, cmd_bytes, sizeof(cmd_bytes)) != 0) {
        return APPLE_PD_ERR_I2C;
    }

    /* Poll CMD1 until hardware clears it to 0x00000000 ("!CMD" = rejected) */
    for (uint32_t i = 0u; i < 16u; i++) {
        uint8_t rb[4] = { 0 };
        if (port->ops.read_reg(port->ops.ctx, port->i2c_addr,
                               APPLE_PD_REG_CMD1, rb, sizeof(rb)) != 0) {
            return APPLE_PD_ERR_I2C;
        }
        uint32_t v = rd_le32(rb);
        if (v == 0u) {
            return APPLE_PD_OK;
        }
        if (v == 0x444D4321u) { /* "!CMD" */
            return APPLE_PD_ERR_CMD_FAIL;
        }
        if (port->ops.udelay != NULL) {
            port->ops.udelay(port->ops.ctx, 1000u);
        }
    }
    return APPLE_PD_ERR_CMD_FAIL;
}

/* ==========================================================================
 * Public API Implementation
 * ========================================================================== */

apple_pd_status_t apple_ucm_pd_init_disconnected(apple_ucm_pd_port_t *port,
                                                 uint8_t port_index,
                                                 uint8_t i2c_addr)
{
    if (port == NULL) {
        return APPLE_PD_ERR_INVALID_ARG;
    }
    zero_bytes(port, sizeof(*port));
    port->port_index     = port_index;
    port->i2c_addr       = i2c_addr;
    port->stub_mode      = true;
    port->connected      = false;
    port->cc_orientation = APPLE_CC_NONE;
    port->power_role     = APPLE_PD_POWER_NONE;
    port->data_role      = APPLE_PD_DATA_NONE;
    port->mux_mode       = APPLE_MUX_DISCONNECTED;
    pd_sync_tcpci_regs(port, 0u);
    port->initialized    = true;
    return APPLE_PD_OK;
}

apple_pd_status_t apple_ucm_pd_init(apple_ucm_pd_port_t *port,
                                    uint8_t port_index,
                                    uint8_t i2c_addr,
                                    const apple_pd_i2c_ops_t *ops)
{
    if (port == NULL || ops == NULL || ops->read_reg == NULL || ops->write_reg == NULL) {
        return APPLE_PD_ERR_INVALID_ARG;
    }

    zero_bytes(port, sizeof(*port));
    port->port_index = port_index;
    port->i2c_addr   = i2c_addr;
    port->ops        = *ops;

    /* Best-effort read of controller operating mode ("APP ", "PTCH", "BOOT") */
    uint8_t mode_buf[4] = { 0u, 0u, 0u, 0u };
    if (port->ops.read_reg(port->ops.ctx, port->i2c_addr,
                           APPLE_PD_REG_MODE, mode_buf, sizeof(mode_buf)) == 0) {
        port->mode_fourcc = rd_le32(mode_buf);
    }

    /* Unmask key CD3217 / ACE interrupts unless port is in m1n1 "DBMa" debug tether mode
     * (m1n1 explicitly disables IRQs on the KIS tether port). Try 8-byte TPS6598x mask
     * first, then 9-byte Apple CD3217/CD3218 mask; treat write failure as non-fatal so
     * live read-only status/DP polling still attaches cleanly. */
    if (port->mode_fourcc != APPLE_PD_MODE_DBMA) {
        uint64_t mask = APPLE_PD_INT_PLUG_EVENT |
                        APPLE_PD_INT_PR_SWAP_COMPLETE |
                        APPLE_PD_INT_DR_SWAP_COMPLETE |
                        APPLE_PD_INT_NEW_CONTRACT_CONSUMER |
                        APPLE_PD_INT_NEW_CONTRACT_PROVIDER |
                        APPLE_PD_INT_POWER_STATUS_UPDATE |
                        APPLE_PD_INT_DATA_STATUS_UPDATE |
                        APPLE_PD_INT_OVERCURRENT;
        uint8_t mask_buf[9] = { 0u };
        wr_le64(mask_buf, mask);
        if (port->ops.write_reg(port->ops.ctx, port->i2c_addr,
                                APPLE_PD_REG_INT_MASK1, mask_buf, 8u) != 0) {
            (void)port->ops.write_reg(port->ops.ctx, port->i2c_addr,
                                      APPLE_PD_REG_INT_MASK1, mask_buf, 9u);
        }
    }

    apple_pd_status_t st = pd_refresh_state(port, false);
    if (st != APPLE_PD_OK) {
        return st;
    }

    port->initialized = true;
    return APPLE_PD_OK;
}

apple_pd_status_t apple_ucm_pd_handle_irq(apple_ucm_pd_port_t *port)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (port->stub_mode || port->ops.read_reg == NULL || port->ops.write_reg == NULL) {
        return APPLE_PD_OK;
    }

    /* Port in m1n1 "DBMa" KIS debug tether mode MUST stay strictly read-only
     * (ZERO I2C writes: never touch INT_MASK1, INT_CLEAR1, or CMD1!). Refresh
     * live plug/role status read-only instead so tether state stays current. */
    if (port->mode_fourcc == APPLE_PD_MODE_DBMA) {
        return pd_refresh_state(port, true);
    }

    uint8_t evt_buf[8] = { 0 };
    if (port->ops.read_reg(port->ops.ctx, port->i2c_addr,
                           APPLE_PD_REG_INT_EVENT1, evt_buf, sizeof(evt_buf)) != 0) {
        return APPLE_PD_ERR_I2C;
    }

    uint64_t pending = rd_le64(evt_buf);
    if (pending == 0ULL) {
        return APPLE_PD_OK;
    }

    /* Acknowledge pending interrupts via INT_CLEAR1 (8-byte TPS6598x or 9-byte CD3217) */
    uint8_t clr_buf[9] = { 0u };
    for (size_t i = 0u; i < 8u; i++) {
        clr_buf[i] = evt_buf[i];
    }
    if (port->ops.write_reg(port->ops.ctx, port->i2c_addr,
                            APPLE_PD_REG_INT_CLEAR1, clr_buf, 8u) != 0) {
        if (port->ops.write_reg(port->ops.ctx, port->i2c_addr,
                                APPLE_PD_REG_INT_CLEAR1, clr_buf, 9u) != 0) {
            return APPLE_PD_ERR_I2C;
        }
    }

    if ((pending & APPLE_PD_INT_OVERCURRENT) != 0ULL) {
        port->overcurrent_fault = true;
        pd_sync_tcpci_regs(port, 0u);
        pd_push_event(port, APPLE_UCM_EVT_FAULT, APPLE_TCPCI_ALERT_FAULT);
    } else {
        port->overcurrent_fault = false;
    }

    return pd_refresh_state(port, true);
}

apple_pd_status_t apple_ucm_pd_poll(apple_ucm_pd_port_t *port)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (port->stub_mode || port->ops.read_reg == NULL) {
        return APPLE_PD_OK;
    }
    return pd_refresh_state(port, true);
}

bool apple_ucm_is_host_attach(uint32_t status_raw, uint32_t data_status_raw)
{
    if ((status_raw & (uint32_t)APPLE_PD_STATUS_PLUG_PRESENT) == 0u) {
        return false;
    }
    if ((status_raw & ((uint32_t)APPLE_PD_STATUS_PORT_ROLE_SOURCE |
                       (uint32_t)APPLE_PD_STATUS_DATA_ROLE_DFP)) != 0u) {
        return true;
    }
    uint32_t usb_data_bits = (uint32_t)(APPLE_PD_DATA_CONNECTION |
                                        APPLE_PD_DATA_USB2 |
                                        APPLE_PD_DATA_USB3);
    if ((data_status_raw & usb_data_bits) != 0u &&
        (data_status_raw & (uint32_t)APPLE_PD_DATA_USB_DATA_ROLE_DEV) == 0u) {
        return true;
    }
    return false;
}

void apple_ucm_hotplug_init(apple_ucm_hotplug_state_t *hp)
{
    if (hp == NULL) {
        return;
    }
    zero_bytes(hp, sizeof(*hp));
}

void apple_ucm_hotplug_update(apple_ucm_hotplug_state_t *hp,
                              uint32_t status_raw,
                              uint32_t data_status_raw,
                              uint64_t now_ms)
{
    if (hp == NULL) {
        return;
    }

    bool plug_present = ((status_raw & (uint32_t)APPLE_PD_STATUS_PLUG_PRESENT) != 0u);
    bool host_attach  = apple_ucm_is_host_attach(status_raw, data_status_raw);

    if (!hp->initial_snapshot_done) {
        hp->initial_snapshot_done = true;
        hp->prev_plug_present     = plug_present;
        hp->prev_host_connected   = host_attach;
        hp->awaiting_reconnect    = !plug_present;
        hp->debounce_active       = false;
        hp->recycle_pending       = false;
        hp->debounce_start_ms     = 0ULL;
        hp->last_change_tick_ms   = now_ms;
        return;
    }

    if (!plug_present) {
        if (hp->prev_plug_present || hp->prev_host_connected) {
            hp->disconnect_count++;
            hp->last_change_tick_ms = now_ms;
        }
        hp->awaiting_reconnect  = true;
        hp->debounce_active     = false;
        hp->recycle_pending     = false;
        hp->debounce_start_ms   = 0ULL;
        hp->prev_plug_present   = false;
        hp->prev_host_connected = false;
        return;
    }

    /* Plug is present (STATUS bit 0 == 1). */
    if (!hp->prev_plug_present) {
        hp->last_change_tick_ms = now_ms;
    }

    if (!host_attach) {
        /* Pure power-only charger or non-host role: cancel any active debounce. */
        hp->debounce_active   = false;
        hp->debounce_start_ms = 0ULL;
    } else if (hp->awaiting_reconnect) {
        if (!hp->debounce_active) {
            hp->debounce_active     = true;
            hp->debounce_start_ms   = now_ms;
            hp->last_change_tick_ms = now_ms;
        } else if (now_ms < hp->debounce_start_ms) {
            hp->debounce_start_ms = now_ms;
        } else if ((now_ms - hp->debounce_start_ms) >= (uint64_t)APPLE_CD321X_DEBOUNCE_MS) {
            hp->debounce_active     = false;
            hp->awaiting_reconnect  = false;
            hp->debounce_start_ms   = 0ULL;
            hp->connect_gen++;
            hp->recycle_pending     = true;
            hp->last_change_tick_ms = now_ms;
        }
    }

    hp->prev_plug_present   = true;
    hp->prev_host_connected = host_attach;
}

void apple_ucm_hotplug_ack_recycle(apple_ucm_hotplug_state_t *hp)
{
    if (hp == NULL) {
        return;
    }
    hp->recycle_pending = false;
    hp->recycle_ok_count++;
}

apple_pd_status_t apple_ucm_pd_poll_with_time(apple_ucm_pd_port_t *port, uint64_t now_ms)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (port->stub_mode || port->ops.read_reg == NULL) {
        return APPLE_PD_OK;
    }
    apple_pd_status_t st = pd_refresh_state(port, true);
    if (st == APPLE_PD_OK) {
        apple_ucm_hotplug_update(&port->hotplug, port->status_raw, port->data_status_raw, now_ms);
        if (port->mode_fourcc == APPLE_PD_MODE_DBMA) {
            /* Never request xHCI recycle on m1n1 KIS debug tether port. */
            port->hotplug.recycle_pending = false;
        }
    }
    return st;
}

apple_pd_status_t apple_ucm_pd_request_data_role_swap(apple_ucm_pd_port_t *port,
                                                      apple_pd_data_role_t target_role)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (!port->connected) {
        return APPLE_PD_ERR_NO_PLUG;
    }
    if (target_role != APPLE_PD_DATA_DFP_HOST && target_role != APPLE_PD_DATA_UFP_DEVICE) {
        return APPLE_PD_ERR_INVALID_ARG;
    }
    if (port->data_role == target_role) {
        return APPLE_PD_OK;
    }
    if (port->mode_fourcc == APPLE_PD_MODE_DBMA) {
        return APPLE_PD_ERR_CMD_FAIL;
    }

    apple_pd_status_t st = pd_send_hpm_cmd(port, APPLE_PD_CMD_DATA_ROLE_SWAP);
    if (st != APPLE_PD_OK) {
        return st;
    }
    return pd_refresh_state(port, true);
}

apple_pd_status_t apple_ucm_pd_request_power_role_swap(apple_ucm_pd_port_t *port,
                                                       apple_pd_power_role_t target_role)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (!port->connected) {
        return APPLE_PD_ERR_NO_PLUG;
    }
    if (target_role != APPLE_PD_POWER_SOURCE && target_role != APPLE_PD_POWER_SINK) {
        return APPLE_PD_ERR_INVALID_ARG;
    }
    if (port->power_role == target_role) {
        return APPLE_PD_OK;
    }
    if (port->mode_fourcc == APPLE_PD_MODE_DBMA) {
        return APPLE_PD_ERR_CMD_FAIL;
    }

    apple_pd_status_t st = pd_send_hpm_cmd(port, APPLE_PD_CMD_POWER_ROLE_SWAP);
    if (st != APPLE_PD_OK) {
        return st;
    }
    return pd_refresh_state(port, true);
}

apple_pd_status_t apple_ucm_pd_hard_reset(apple_ucm_pd_port_t *port)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (port->stub_mode || port->ops.read_reg == NULL || port->ops.write_reg == NULL) {
        return APPLE_PD_ERR_I2C;
    }
    if (port->mode_fourcc == APPLE_PD_MODE_DBMA) {
        return APPLE_PD_ERR_CMD_FAIL;
    }
    apple_pd_status_t st = pd_send_hpm_cmd(port, APPLE_PD_CMD_HARD_RESET);
    if (st != APPLE_PD_OK) {
        return st;
    }
    return pd_refresh_state(port, true);
}

apple_pd_status_t apple_ucm_pd_get_tcpci_regs(const apple_ucm_pd_port_t *port,
                                              apple_tcpci_regs_t *out_regs)
{
    if (port == NULL || !port->initialized || out_regs == NULL) {
        return APPLE_PD_ERR_INVALID_ARG;
    }
    *out_regs = port->tcpci;
    return APPLE_PD_OK;
}

apple_pd_status_t apple_ucm_pd_attach_atc_phy(apple_ucm_pd_port_t *port,
                                              apple_atc_phy_t *phy)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (phy != NULL && !phy->initialized) {
        return APPLE_PD_ERR_INVALID_ARG;
    }
    port->atc_phy = phy;
    if (phy == NULL) {
        return APPLE_PD_OK;
    }
    return pd_sync_atc_phy_internal(port);
}

apple_pd_status_t apple_ucm_pd_sync_atc_phy(apple_ucm_pd_port_t *port)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    return pd_sync_atc_phy_internal(port);
}

apple_pd_status_t apple_ucm_pd_handle_dp_vdm(apple_ucm_pd_port_t *port,
                                             uint32_t vdm_header,
                                             uint32_t vdo)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (!port->connected) {
        return APPLE_PD_ERR_NO_PLUG;
    }

    uint32_t svid = (vdm_header >> APPLE_PD_VDM_SVID_SHIFT) & 0xFFFFu;
    if (svid != APPLE_PD_SVID_DISPLAYPORT || (vdm_header & APPLE_PD_VDM_STRUCTURED) == 0u) {
        return APPLE_PD_ERR_INVALID_ARG;
    }

    uint32_t cmd = vdm_header & APPLE_PD_VDM_CMD_MASK;
    apple_typec_mux_mode_t prev_mux = port->mux_mode;

    if (cmd == APPLE_PD_VDM_CMD_DP_CONFIGURE) {
        uint32_t sel = vdo & APPLE_PD_DP_CFG_SELECT_MASK;
        uint32_t pin = (vdo & APPLE_PD_DP_CFG_PIN_MASK) >> APPLE_PD_DP_CFG_PIN_SHIFT;

        if (sel == 3u) {
            /* VESA DP Alt-Mode select value 0b11 is Reserved */
            return APPLE_PD_ERR_INVALID_ARG;
        }
        if (sel == APPLE_PD_DP_CFG_SELECT_USB || pin == (uint32_t)APPLE_DP_PIN_NONE) {
            port->dp_config_vdo      = vdo;
            port->mux_mode           = APPLE_MUX_USB_ONLY;
            port->dp_pin_assignment  = APPLE_DP_PIN_NONE;
            port->dp_hpd_high        = false;
            port->dp_hpd_irq_pending = false;
        } else if (pin == (uint32_t)APPLE_DP_PIN_D) {
            port->dp_config_vdo     = vdo;
            port->mux_mode          = APPLE_MUX_USB3_DP_2LANE;
            port->dp_pin_assignment = APPLE_DP_PIN_D;
        } else if (pin == (uint32_t)APPLE_DP_PIN_E) {
            port->dp_config_vdo     = vdo;
            port->mux_mode          = APPLE_MUX_DP_4LANE;
            port->dp_pin_assignment = APPLE_DP_PIN_E;
        } else if (pin == (uint32_t)APPLE_DP_PIN_C) {
            port->dp_config_vdo     = vdo;
            port->mux_mode          = APPLE_MUX_DP_4LANE;
            port->dp_pin_assignment = APPLE_DP_PIN_C;
        } else {
            return APPLE_PD_ERR_INVALID_ARG;
        }
    } else if (cmd == APPLE_PD_VDM_CMD_DP_STATUS || cmd == APPLE_PD_VDM_CMD_ATTENTION) {
        port->dp_status_vdo      = vdo;
        port->dp_hpd_high        = ((vdo & APPLE_PD_DP_STATUS_HPD_STATE) != 0u);
        port->dp_hpd_irq_pending = ((vdo & APPLE_PD_DP_STATUS_IRQ_HPD) != 0u);
        if (port->dp_hpd_irq_pending) {
            port->dp_hpd_high = true;
        }
    } else if (cmd == APPLE_PD_VDM_CMD_EXIT_MODE) {
        port->mux_mode           = APPLE_MUX_USB_ONLY;
        port->dp_pin_assignment  = APPLE_DP_PIN_NONE;
        port->dp_hpd_high        = false;
        port->dp_hpd_irq_pending = false;
        port->dp_status_vdo      = 0u;
        port->dp_config_vdo      = 0u;
    } else if (cmd == APPLE_PD_VDM_CMD_ENTER_MODE) {
        /* Mode entered; await DP_STATUS / DP_CONFIGURE VDM before switching lanes */
        return APPLE_PD_OK;
    } else {
        return APPLE_PD_ERR_INVALID_ARG;
    }

    apple_pd_status_t sync_st = pd_sync_atc_phy_internal(port);
    if (port->mux_mode != prev_mux) {
        pd_push_event(port, APPLE_UCM_EVT_MUX_CHANGE, APPLE_TCPCI_ALERT_VENDOR_MUX);
    }
    return sync_st;
}

apple_pd_status_t apple_ucm_pd_tx_vdm(apple_ucm_pd_port_t *port,
                                      uint32_t vdm_header,
                                      const uint32_t *vdos,
                                      uint8_t vdo_count)
{
    if (port == NULL || !port->initialized) {
        return APPLE_PD_ERR_NOT_INIT;
    }
    if (!port->connected) {
        return APPLE_PD_ERR_NO_PLUG;
    }
    if (vdo_count > APPLE_PD_VDM_MAX_VDOS || (vdo_count > 0u && vdos == NULL)) {
        return APPLE_PD_ERR_INVALID_ARG;
    }
    if (port->stub_mode || port->ops.read_reg == NULL || port->ops.write_reg == NULL) {
        return APPLE_PD_ERR_I2C;
    }
    if (port->mode_fourcc == APPLE_PD_MODE_DBMA) {
        return APPLE_PD_ERR_CMD_FAIL;
    }

    /* TI TPS6598x / Apple HPM DATA1 (0x09): SOP+NumVDOs header byte + VDM header + VDOs */
    uint8_t data1[64];
    zero_bytes(data1, sizeof(data1));
    data1[0] = (uint8_t)((vdo_count & 0x07u) << 4); /* SOP (0) | NumVDOs [6:4] */
    wr_le32(&data1[1], vdm_header);
    for (uint8_t i = 0u; i < vdo_count; i++) {
        wr_le32(&data1[5u + ((size_t)i * 4u)], vdos[i]);
    }
    size_t tx_len = 5u + ((size_t)vdo_count * 4u);
    if (port->ops.write_reg(port->ops.ctx, port->i2c_addr,
                            APPLE_PD_REG_DATA1, data1, tx_len) != 0) {
        return APPLE_PD_ERR_I2C;
    }

    apple_pd_status_t st = pd_send_hpm_cmd(port, APPLE_PD_CMD_SEND_VDM);
    if (st != APPLE_PD_OK) {
        return st;
    }

    /* If this is a VESA DP Alt-Mode Structured VDM, update local DP/ATC-PHY state as well. */
    uint32_t svid = (vdm_header >> APPLE_PD_VDM_SVID_SHIFT) & 0xFFFFu;
    if (svid == APPLE_PD_SVID_DISPLAYPORT && (vdm_header & APPLE_PD_VDM_STRUCTURED) != 0u) {
        uint32_t vdo0 = (vdo_count > 0u) ? vdos[0] : 0u;
        (void)apple_ucm_pd_handle_dp_vdm(port, vdm_header, vdo0);
    }
    return APPLE_PD_OK;
}

apple_pd_status_t apple_ucm_pd_get_dp_altmode_status(const apple_ucm_pd_port_t *port,
                                                     apple_power_dp_altmode_status_t *out_status)
{
    if (port == NULL || !port->initialized || out_status == NULL) {
        return APPLE_PD_ERR_INVALID_ARG;
    }

    if (port->atc_phy != NULL && port->atc_phy->initialized) {
        if (apple_atc_phy_get_status(port->atc_phy, out_status) == APPLE_ATC_OK) {
            return APPLE_PD_OK;
        }
    }

    zero_bytes(out_status, sizeof(*out_status));
    out_status->version             = APPLE_DP_ALTMODE_STATUS_VERSION;
    out_status->port_index          = port->port_index;
    out_status->orientation_flipped = (port->cc_orientation == APPLE_CC_CC2_FLIPPED) ? 1u : 0u;

    bool dp_active = port->connected &&
                     (port->mux_mode == APPLE_MUX_DP_4LANE ||
                      port->mux_mode == APPLE_MUX_USB3_DP_2LANE);
    if (!dp_active) {
        return APPLE_PD_OK;
    }

    uint8_t lanes = (port->mux_mode == APPLE_MUX_DP_4LANE) ? 4u : 2u;
    apple_dp_link_caps_t caps;
    zero_bytes(&caps, sizeof(caps));
    (void)apple_atc_phy_calc_dp_caps(lanes, APPLE_DP_LINK_RATE_HBR3, true, &caps);

    out_status->connected           = 1u;
    out_status->pin_assignment      = (uint8_t)port->dp_pin_assignment;
    out_status->lane_count          = caps.lane_count;
    out_status->link_rate_mbps      = caps.link_rate_mbps;
    out_status->hpd_high            = port->dp_hpd_high ? 1u : 0u;
    out_status->aux_enabled         = 1u;
    out_status->usb3_concurrent     = (port->mux_mode == APPLE_MUX_USB3_DP_2LANE) ? 1u : 0u;
    out_status->max_width           = caps.max_width;
    out_status->max_height          = caps.max_height;
    out_status->max_refresh_hz      = caps.max_refresh_hz;
    out_status->max_pixel_clock_khz = caps.max_pixel_clock_khz;
    out_status->dsc_max_width       = caps.dsc_max_width;
    out_status->dsc_max_height      = caps.dsc_max_height;
    out_status->dsc_max_refresh_hz  = caps.dsc_max_refresh_hz;
    return APPLE_PD_OK;
}

/* ==========================================================================
 * Direct Apple PASemi I2C MMIO Fallback for TI CD3217 (Length-Prefixed SMBus)
 * ========================================================================== */

#define APPLE_PASEMI_I2C_POLL_MAX        120u  /* 50*10us fast + 70*500us yield = ~35 ms max */
#define APPLE_PASEMI_I2C_FAST_POLLS      50u
#define APPLE_PASEMI_I2C_STA_ERR_MASK \
    (APPLE_PASEMI_I2C_STA_MTN | APPLE_PASEMI_I2C_STA_MTA | APPLE_PASEMI_I2C_STA_MTO)

static void pasemi_i2c_prepare_xfer(const apple_pasemi_i2c_mmio_ops_t *mmio)
{
    /* Keep controller interrupts masked for polled MMIO transfers (prevents level IRQ storms). */
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_IMASK, 0u);

    /*
     * Never assert CTL_UJM (bus auto-unjam) on healthy transfers — pulsing UJM
     * disrupts live i2c0 transactions with CD3217 (0x38/0x3F/0x3A) and causes
     * spurious NACKs. Bus unjam is reserved exclusively for pasemi_i2c_recover_bus()
     * on actual transfer timeout or bus-hang errors.
     */
    uint32_t ctl = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_CTL);
    if ((ctl & 0xFFu) == 0u) {
        ctl |= APPLE_PASEMI_I2C_CTL_CLK_400K;
    }
    ctl = (ctl & ~APPLE_PASEMI_I2C_CTL_UJM) | APPLE_PASEMI_I2C_CTL_ENABLE;
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_CTL,
                  ctl | APPLE_PASEMI_I2C_CTL_MTR | APPLE_PASEMI_I2C_CTL_MRR);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, 0xFFFFFFFFu);
}

static void pasemi_i2c_recover_bus(const apple_pasemi_i2c_mmio_ops_t *mmio)
{
    uint32_t ctl = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_CTL);
    if ((ctl & 0xFFu) == 0u) {
        ctl |= APPLE_PASEMI_I2C_CTL_CLK_400K;
    }
    ctl = (ctl & ~APPLE_PASEMI_I2C_CTL_UJM) | APPLE_PASEMI_I2C_CTL_ENABLE;
    /* Trigger hardware auto-unjam and flush FIFOs only after timeout or bus hang. */
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_CTL,
                  ctl | APPLE_PASEMI_I2C_CTL_UJM | APPLE_PASEMI_I2C_CTL_MTR | APPLE_PASEMI_I2C_CTL_MRR);
    if (mmio->udelay != NULL) {
        mmio->udelay(mmio->ctx, 500u);
    }
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_CTL, ctl);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, 0xFFFFFFFFu);
}

int apple_pasemi_i2c_cd3217_read_reg(const apple_pasemi_i2c_mmio_ops_t *mmio,
                                     uint8_t i2c_addr,
                                     uint8_t reg,
                                     uint8_t *buf,
                                     size_t len)
{
    if (mmio == NULL || mmio->read32 == NULL || mmio->write32 == NULL ||
        buf == NULL || len == 0u || len > 64u) {
        return -1;
    }

    pasemi_i2c_prepare_xfer(mmio);

    uint32_t read_count = (uint32_t)(len + 1u);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO,
                  APPLE_PASEMI_I2C_TX_START | ((uint32_t)i2c_addr << 1));
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO, (uint32_t)reg);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO,
                  APPLE_PASEMI_I2C_TX_START | ((uint32_t)i2c_addr << 1) | 1u);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO,
                  APPLE_PASEMI_I2C_TX_READ | APPLE_PASEMI_I2C_TX_STOP | (read_count & 0xFFu));

    uint8_t rx_buf[65];
    zero_bytes(rx_buf, sizeof(rx_buf));

    for (uint32_t i = 0u; i < read_count; i++) {
        bool got_byte = false;
        for (uint32_t spin = 0u; spin < APPLE_PASEMI_I2C_POLL_MAX; spin++) {
            uint32_t rx = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_MRXFIFO);
            if ((rx & APPLE_PASEMI_I2C_RX_EMPTY) == 0u) {
                rx_buf[i] = (uint8_t)(rx & 0xFFu);
                got_byte = true;
                break;
            }
            uint32_t sta = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA);
            if ((sta & APPLE_PASEMI_I2C_STA_ERR_MASK) != 0u) {
                mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, sta);
                if ((sta & (APPLE_PASEMI_I2C_STA_MTO | APPLE_PASEMI_I2C_STA_MTA)) != 0u) {
                    pasemi_i2c_recover_bus(mmio);
                }
                return -1;
            }
            if (mmio->udelay != NULL) {
                mmio->udelay(mmio->ctx, (spin < APPLE_PASEMI_I2C_FAST_POLLS) ? 10u : 500u);
            }
        }
        if (!got_byte) {
            pasemi_i2c_recover_bus(mmio);
            return -1;
        }
    }

    for (uint32_t spin = 0u; spin < 200u; spin++) {
        uint32_t sta = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA);
        if ((sta & APPLE_PASEMI_I2C_STA_XEN) != 0u) {
            mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, sta);
            break;
        }
        if (mmio->udelay != NULL) {
            mmio->udelay(mmio->ctx, 5u);
        }
    }

    /* CD3217 / TPS6598x SMBus block read: byte 0 is payload length (1..64) */
    if (rx_buf[0] == 0u || rx_buf[0] > 64u || (size_t)rx_buf[0] < len) {
        return -1;
    }
    for (size_t i = 0u; i < len; i++) {
        buf[i] = rx_buf[1u + i];
    }
    return 0;
}

int apple_pasemi_i2c_cd3217_write_reg(const apple_pasemi_i2c_mmio_ops_t *mmio,
                                      uint8_t i2c_addr,
                                      uint8_t reg,
                                      const uint8_t *buf,
                                      size_t len)
{
    if (mmio == NULL || mmio->read32 == NULL || mmio->write32 == NULL ||
        buf == NULL || len == 0u || len > 64u) {
        return -1;
    }

    pasemi_i2c_prepare_xfer(mmio);

    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO,
                  APPLE_PASEMI_I2C_TX_START | ((uint32_t)i2c_addr << 1));
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO, (uint32_t)reg);
    mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO, (uint32_t)(len & 0xFFu));

    for (size_t i = 0u; i < len; i++) {
        if (i > 0u && (i % 12u) == 0u && mmio->udelay != NULL) {
            mmio->udelay(mmio->ctx, 250u);
        }
        uint32_t w = (uint32_t)buf[i];
        if (i + 1u == len) {
            w |= APPLE_PASEMI_I2C_TX_STOP;
        }
        mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_MTXFIFO, w);
    }

    for (uint32_t spin = 0u; spin < APPLE_PASEMI_I2C_POLL_MAX; spin++) {
        uint32_t sta = mmio->read32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA);
        if ((sta & APPLE_PASEMI_I2C_STA_ERR_MASK) != 0u) {
            mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, sta);
            if ((sta & (APPLE_PASEMI_I2C_STA_MTO | APPLE_PASEMI_I2C_STA_MTA)) != 0u) {
                pasemi_i2c_recover_bus(mmio);
            }
            return -1;
        }
        if ((sta & APPLE_PASEMI_I2C_STA_XEN) != 0u) {
            mmio->write32(mmio->ctx, APPLE_PASEMI_I2C_SMSTA, sta);
            return 0;
        }
        if (mmio->udelay != NULL) {
            mmio->udelay(mmio->ctx, (spin < APPLE_PASEMI_I2C_FAST_POLLS) ? 10u : 500u);
        }
    }
    pasemi_i2c_recover_bus(mmio);
    return -1;
}
