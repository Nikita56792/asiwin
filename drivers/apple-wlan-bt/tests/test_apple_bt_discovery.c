/* SPDX-License-Identifier: MIT */
/*
 * test_apple_bt_discovery.c - Standalone ASan+UBSan Host Verification for
 *                             AppleBt BCM4387 Discovery, Classic Reconnect,
 *                             BD_ADDR Validation, Flood Eviction & Telemetry.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "brcm_bt_pcie.h"

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

typedef struct mock_bt_hw {
    uint32_t cfg[64];
    uint32_t bar0[0x1400];
    uint32_t bar2_bootstage;
    uint32_t bar2_rti_status;
    uint32_t last_doorbell;
    uint32_t doorbell_hits;
    uint16_t comp_tail_at_d2h_db;
    bool     saw_d2h_db;
    brcm_bt_pcie_t *bt_ref;
} mock_bt_hw_t;

static uint32_t mock_bar0_rd(void *ctx, uint32_t off)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    if ((off / 4U) < (sizeof(hw->bar0) / sizeof(hw->bar0[0]))) {
        return hw->bar0[off / 4U];
    }
    return 0U;
}

static void mock_bar0_wr(void *ctx, uint32_t off, uint32_t val)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    if ((off / 4U) < (sizeof(hw->bar0) / sizeof(hw->bar0[0]))) {
        hw->bar0[off / 4U] = val;
    }
    if (off == BRCM_BT_BAR0_DOORBELL) {
        hw->last_doorbell = val;
        hw->doorbell_hits++;
        uint16_t db_idx = (uint16_t)((val >> BRCM_BT_BAR0_DOORBELL_IDX_SHIFT) & 0xFFU);
        if (db_idx == BRCM_BT_DOORBELL_HCI_D2H && hw->bt_ref != NULL &&
            hw->bt_ref->ctx_dma.vaddr != NULL) {
            const uint8_t *rstate = (const uint8_t *)hw->bt_ref->ctx_dma.vaddr +
                                    BRCM_BT_CTX_DMA_RSTATE_OFF;
            hw->comp_tail_at_d2h_db = brcm_get_le16(
                rstate + BRCM_BT_RSTATE_COMP_TAIL_OFF +
                ((size_t)BRCM_BT_COMP_RING_EVENT_HCI_ACL * 2U));
            hw->saw_d2h_db = true;
        }
    }
}

static uint32_t mock_bar2_rd(void *ctx, uint32_t off)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    if (off == BRCM_BT_BAR2_BOOTSTAGE) {
        return hw->bar2_bootstage;
    }
    if (off == BRCM_BT_BAR2_RTI_STATUS) {
        return hw->bar2_rti_status;
    }
    return 0U;
}

static void mock_bar2_wr(void *ctx, uint32_t off, uint32_t val)
{
    (void)ctx;
    (void)off;
    (void)val;
}

static uint32_t mock_cfg_rd(void *ctx, uint32_t off)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    if ((off / 4U) < 64U) {
        return hw->cfg[off / 4U];
    }
    return 0U;
}

static void mock_cfg_wr(void *ctx, uint32_t off, uint32_t val)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    if ((off / 4U) < 64U) {
        hw->cfg[off / 4U] = val;
    }
}

static void mock_barrier(void *ctx) { (void)ctx; }
static void mock_stall_us(void *ctx, uint32_t us) { (void)ctx; (void)us; }

static void mock_deliver_d2h(brcm_bt_pcie_t *bt,
                             uint16_t        xfer_ring_id,
                             uint8_t         flags,
                             uint16_t        msg_id,
                             const uint8_t  *payload,
                             uint32_t        len)
{
    brcm_bt_comp_ring_t *c = &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_HCI_ACL];
    uint8_t *rstate = (uint8_t *)bt->ctx_dma.vaddr + BRCM_BT_CTX_DMA_RSTATE_OFF;
    uint16_t head = brcm_get_le16(rstate + BRCM_BT_RSTATE_COMP_HEAD_OFF +
                                  ((size_t)c->ring_id * 2U));
    uint8_t *entry = (uint8_t *)c->dma.vaddr + ((size_t)head * (size_t)c->stride);
    memset(entry, 0, c->stride);
    entry[0] = flags;
    brcm_put_le16(entry + 2U, xfer_ring_id);
    brcm_put_le16(entry + 4U, msg_id);
    brcm_put_le32(entry + 6U, len);
    if (payload != NULL && len > 0U && len <= c->payload_size) {
        memcpy(entry + BRCM_BT_COMP_ENTRY_HDR_SIZE, payload, len);
    }
    head = (uint16_t)((head + 1U) % c->n_entries);
    brcm_put_le16(rstate + BRCM_BT_RSTATE_COMP_HEAD_OFF +
                  ((size_t)c->ring_id * 2U), head);
}

static void setup_mock_bcm4387(mock_bt_hw_t    *hw,
                               brcm_bus_ops_t  *ops,
                               brcm_device_t   *dev,
                               brcm_dma_pool_t *pool,
                               uint8_t         *slab,
                               size_t           slab_len,
                               brcm_bt_pcie_t  *bt)
{
    memset(hw, 0, sizeof(*hw));
    memset(ops, 0, sizeof(*ops));
    hw->cfg[0] = ((uint32_t)BRCM_PCI_DEV_BCM4387_BT << 16) | BRCM_PCI_VENDOR_ID;
    hw->bar2_bootstage = 2U;
    hw->bar2_rti_status = 2U;

    ops->bar0_read32  = mock_bar0_rd;
    ops->bar0_write32 = mock_bar0_wr;
    ops->bar2_read32  = mock_bar2_rd;
    ops->bar2_write32 = mock_bar2_wr;
    ops->cfg_read32   = mock_cfg_rd;
    ops->cfg_write32  = mock_cfg_wr;
    ops->barrier      = mock_barrier;
    ops->stall_us     = mock_stall_us;

    CHECK(brcm_device_init(dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                           0x8000U, 0x400000U, ops, hw) == BRCM_OK);
    CHECK(brcm_dma_pool_init(pool, slab, 0x10000000ULL, slab_len) == BRCM_OK);

    brcm_bt_config_t cfg;
    brcm_bt_default_config(&cfg);
    CHECK(brcm_bt_init(bt, dev, pool, &cfg) == BRCM_OK);
    bt->rti_booted = true;
    bt->rings_ready = true;
    bt->state = BRCM_BT_STATE_READY;
    bt->comp_rings[BRCM_BT_COMP_RING_EVENT_HCI_ACL].created = true;
    bt->xfer_rings[BRCM_BT_XFER_RING_HCI_H2D].created = true;
    bt->xfer_rings[BRCM_BT_XFER_RING_HCI_D2H].created = true;
    bt->xfer_rings[BRCM_BT_XFER_RING_ACL_D2H].created = true;
    hw->bt_ref = bt;
}

static void test_bdaddr_validation_and_derivation(void)
{
    mock_bt_hw_t hw;
    brcm_bus_ops_t ops;
    brcm_device_t dev;
    brcm_dma_pool_t pool;
    brcm_bt_pcie_t bt;
    uint8_t *slab = (uint8_t *)aligned_alloc(BRCM_DMA_GRANULE, 2U * 1024U * 1024U);
    CHECK(slab != NULL);
    setup_mock_bcm4387(&hw, &ops, &dev, &pool, slab, 2U * 1024U * 1024U, &bt);

    /* Broadcom BCM4387 placeholder 43:87:C2:00:76:93 (wire: 93 76 00 C2 87 43) must be rejected */
    const uint8_t brcm_placeholder[6] = { 0x93U, 0x76U, 0x00U, 0xC2U, 0x87U, 0x43U };
    CHECK(!brcm_bt_is_valid_bdaddr(&bt, brcm_placeholder));

    /* All-zero, all-FF, multicast OUI MSB, and reserved Bluetooth IAC LAP must be rejected */
    const uint8_t zeros[6]     = { 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U };
    const uint8_t ffs[6]       = { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU };
    const uint8_t multicast[6] = { 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x03U };
    const uint8_t iac_lap[6]   = { 0x33U, 0x8BU, 0x9EU, 0x12U, 0x34U, 0x02U };
    CHECK(!brcm_bt_is_valid_bdaddr(&bt, zeros));
    CHECK(!brcm_bt_is_valid_bdaddr(&bt, ffs));
    CHECK(!brcm_bt_is_valid_bdaddr(&bt, multicast));
    CHECK(!brcm_bt_is_valid_bdaddr(&bt, iac_lap));

    /* Genuine Apple unicast BD_ADDR must be accepted */
    const uint8_t valid_apple[6] = { 0x12U, 0x34U, 0x56U, 0x78U, 0x9AU, 0xACU };
    CHECK(brcm_bt_is_valid_bdaddr(&bt, valid_apple));

    /* Populate BAR0 OTP at 0x413C with realistic BCM4387 SYS_VENDOR TLV & CIS bytes */
    uint8_t otp_bytes[BRCM_BT_OTP_SIZE];
    memset(otp_bytes, 0, sizeof(otp_bytes));
    const char s1[] = "s=C2";
    const char s2[] = "V=u";
    otp_bytes[0] = BRCM_BT_OTP_SYS_VENDOR;
    otp_bytes[1] = (uint8_t)(4U + sizeof(s1) + sizeof(s2));
    brcm_put_le32(otp_bytes + 2U, BRCM_BT_OTP_VENDOR_HDR);
    memcpy(otp_bytes + 6U, s1, sizeof(s1));
    memcpy(otp_bytes + 6U + sizeof(s1), s2, sizeof(s2));
    otp_bytes[40] = 0x5AU;
    otp_bytes[41] = 0xC3U;
    for (uint32_t off = 0U; off < BRCM_BT_OTP_SIZE; off += 4U) {
        hw.bar0[(BRCM_BT_OTP_OFFSET_4387 + off) / 4U] = brcm_get_le32(otp_bytes + off);
    }

    CHECK(brcm_bt_parse_otp(&bt) == BRCM_OK);
    CHECK(bt.otp_parsed);
    CHECK(bt.otp_raw_valid);
    CHECK(strcmp(bt.otp_stepping, "c2") == 0);
    CHECK(strcmp(bt.otp_vendor, "u") == 0);

    uint8_t derived1[6], derived2[6];
    CHECK(brcm_bt_derive_stable_bdaddr(&bt, derived1));
    CHECK(brcm_bt_derive_stable_bdaddr(&bt, derived2));
    CHECK(memcmp(derived1, derived2, 6U) == 0);
    CHECK((derived1[5] & 0x03U) == 0x02U); /* Unicast + Locally Administered */
    CHECK(brcm_bt_is_valid_bdaddr(&bt, derived1));

    /* Send 0xFC01 Set BD_ADDR and 0xFD97 Taurus Calibration chunk and check H2D wire format */
    CHECK(brcm_bt_send_set_bdaddr(&bt, derived1) == BRCM_OK);
    brcm_bt_xfer_ring_t *hci_h2d = &bt.xfer_rings[BRCM_BT_XFER_RING_HCI_H2D];
    const uint8_t *e0 = (const uint8_t *)hci_h2d->dma.vaddr;
    CHECK(brcm_get_le16(e0 + 1U) == 9U);
    CHECK(brcm_get_le16(e0 + BRCM_BT_XFER_ENTRY_HDR_SIZE) == BRCM_HCI_OP_BCM_SET_BDADDR);
    CHECK(e0[BRCM_BT_XFER_ENTRY_HDR_SIZE + 2U] == 6U);
    CHECK(memcmp(e0 + BRCM_BT_XFER_ENTRY_HDR_SIZE + 3U, derived1, 6U) == 0);

    uint8_t cal_data[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    CHECK(brcm_bt_send_cal_chunk(&bt, cal_data, sizeof(cal_data), 2U) == BRCM_OK);
    const uint8_t *e1 = (const uint8_t *)hci_h2d->dma.vaddr + hci_h2d->stride;
    CHECK(brcm_get_le16(e1 + 1U) == (uint16_t)(3U + BRCM_BT_CAL_CMD_LEN));
    CHECK(brcm_get_le16(e1 + BRCM_BT_XFER_ENTRY_HDR_SIZE) == BRCM_HCI_OP_BCM_SEND_CALIB);
    CHECK(e1[BRCM_BT_XFER_ENTRY_HDR_SIZE + 2U] == BRCM_BT_CAL_CMD_LEN);
    CHECK(e1[BRCM_BT_XFER_ENTRY_HDR_SIZE + 3U] == BRCM_BT_CAL_CMD_UNK);
    CHECK(brcm_get_le16(e1 + BRCM_BT_XFER_ENTRY_HDR_SIZE + 4U) == 2U);
    CHECK(memcmp(e1 + BRCM_BT_XFER_ENTRY_HDR_SIZE + 6U, cal_data, sizeof(cal_data)) == 0);
    CHECK(e1[BRCM_BT_XFER_ENTRY_HDR_SIZE + 6U + sizeof(cal_data)] == 0U);

    free(slab);
    printf("[PASS] test_bdaddr_validation_and_derivation\n");
}

static void test_flood_eviction_protects_classic_reconnect_and_inquiry(void)
{
    mock_bt_hw_t hw;
    brcm_bus_ops_t ops;
    brcm_device_t dev;
    brcm_dma_pool_t pool;
    brcm_bt_pcie_t bt;
    uint8_t *slab = (uint8_t *)aligned_alloc(BRCM_DMA_GRANULE, 2U * 1024U * 1024U);
    CHECK(slab != NULL);
    setup_mock_bcm4387(&hw, &ops, &dev, &pool, slab, 2U * 1024U * 1024U, &bt);

    /* Push critical Classic/Reconnect events interleaved with 150 BLE Advertising Reports */
    uint8_t inq_res[17];
    memset(inq_res, 0, sizeof(inq_res));
    inq_res[0] = BRCM_HCI_EVT_INQUIRY_RSSI;
    inq_res[1] = 15U;
    inq_res[2] = 1U;
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, inq_res, sizeof(inq_res));

    uint8_t conn_cmplt[13];
    memset(conn_cmplt, 0, sizeof(conn_cmplt));
    conn_cmplt[0] = BRCM_HCI_EVT_CONN_COMPLETE;
    conn_cmplt[1] = 11U;
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, conn_cmplt, sizeof(conn_cmplt));

    uint8_t link_key_req[8] = { BRCM_HCI_EVT_LINK_KEY_REQ, 6U, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF };
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, link_key_req, sizeof(link_key_req));

    uint8_t nocp[7] = { BRCM_HCI_EVT_NUM_COMPLETED_PKTS, 5U, 1U, 0x0CU, 0x00U, 0x01U, 0x00U };
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, nocp, sizeof(nocp));

    uint8_t inq_cmplt[3] = { BRCM_HCI_EVT_INQUIRY_COMPLETE, 1U, 0x00U };
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, inq_cmplt, sizeof(inq_cmplt));
    CHECK(brcm_bt_poll_completions(&bt) == 5U);

    /* Verify comp_ring_tail was published BEFORE D2H doorbell fired */
    CHECK(hw.saw_d2h_db);
    CHECK(hw.comp_tail_at_d2h_db == 5U);

    /* Flood 150 BLE Legacy Advertising Reports */
    uint8_t ble_adv[14];
    memset(ble_adv, 0, sizeof(ble_adv));
    ble_adv[0] = BRCM_HCI_EVT_LE_META;
    ble_adv[1] = 12U;
    ble_adv[2] = BRCM_HCI_LE_SUBEVT_ADV_REPORT;
    ble_adv[3] = 1U;
    for (uint32_t i = 0U; i < 150U; i++) {
        ble_adv[4] = (uint8_t)(i & 0xFFU);
        mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                         BRCM_BT_MSG_ID_INLINE, ble_adv, sizeof(ble_adv));
        if ((i % 16U) == 15U) {
            (void)brcm_bt_poll_completions(&bt);
        }
    }
    (void)brcm_bt_poll_completions(&bt);

    /* Tail Command Status (error status 0x0C) and Disconnection Complete must also survive */
    uint8_t cmd_st[6] = { BRCM_HCI_EVT_CMD_STATUS, 4U, 0x0CU, 1U, 0x01U, 0x04U };
    uint8_t disconn[6] = { BRCM_HCI_EVT_DISCONN_COMPLETE, 4U, 0x00U, 0x0CU, 0x00U, 0x13U };
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, cmd_st, sizeof(cmd_st));
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, disconn, sizeof(disconn));
    (void)brcm_bt_poll_completions(&bt);

    CHECK(bt.evt_drops == 0U);
    CHECK(bt.evt_evictions == (5U + 150U + 2U - BRCM_BT_EVT_Q_DEPTH));

    /* First 5 dequeued events MUST be our 5 early protected events in exact FIFO order! */
    brcm_hci_event_t evt;
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK && evt.event_code == BRCM_HCI_EVT_INQUIRY_RSSI);
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK && evt.event_code == BRCM_HCI_EVT_CONN_COMPLETE);
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK && evt.event_code == BRCM_HCI_EVT_LINK_KEY_REQ);
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK && evt.event_code == BRCM_HCI_EVT_NUM_COMPLETED_PKTS);
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK && evt.event_code == BRCM_HCI_EVT_INQUIRY_COMPLETE);

    /* Drain remaining BLE adv reports and verify the 2 tail events arrive at the end */
    uint32_t adv_seen = 0U;
    bool saw_cmd_st = false;
    bool saw_disconn = false;
    while (brcm_bt_process_event(&bt, &evt) == BRCM_OK) {
        if (evt.event_code == BRCM_HCI_EVT_LE_META && evt.params[0] == BRCM_HCI_LE_SUBEVT_ADV_REPORT) {
            adv_seen++;
        } else if (evt.event_code == BRCM_HCI_EVT_CMD_STATUS) {
            saw_cmd_st = true;
            CHECK(evt.cmd_opcode == BRCM_HCI_OP_INQUIRY);
            CHECK(evt.status == 0x0CU);
        } else if (evt.event_code == BRCM_HCI_EVT_DISCONN_COMPLETE) {
            saw_disconn = true;
        }
    }
    CHECK(adv_seen == (BRCM_BT_EVT_Q_DEPTH - 7U));
    CHECK(saw_cmd_st);
    CHECK(saw_disconn);

    /* Verify exact per-event telemetry counters */
    CHECK(bt.rx_evt_inquiry_res == 1U);
    CHECK(bt.rx_evt_inquiry_cmplt == 1U);
    CHECK(bt.rx_evt_conn_cmplt == 1U);
    CHECK(bt.rx_evt_disconn_cmplt == 1U);
    CHECK(bt.rx_evt_link_key == 1U);
    CHECK(bt.rx_evt_le_adv == adv_seen);
    CHECK(bt.rx_evt_cmd_status == 1U);
    CHECK(bt.rx_cmd_errors == 1U);
    CHECK(bt.last_cmd_err == (((uint32_t)BRCM_HCI_OP_INQUIRY << 8) | 0x0CU));
    CHECK(bt.last_evt_code == BRCM_HCI_EVT_DISCONN_COMPLETE);

    free(slab);
    printf("[PASS] test_flood_eviction_protects_classic_reconnect_and_inquiry\n");
}

static void test_ext_adv_phy_fixup_rssi_and_peek(void)
{
    mock_bt_hw_t hw;
    brcm_bus_ops_t ops;
    brcm_device_t dev;
    brcm_dma_pool_t pool;
    brcm_bt_pcie_t bt;
    uint8_t *slab = (uint8_t *)aligned_alloc(BRCM_DMA_GRANULE, 2U * 1024U * 1024U);
    CHECK(slab != NULL);
    setup_mock_bcm4387(&hw, &ops, &dev, &pool, slab, 2U * 1024U * 1024U, &bt);

    /* Deliver 1 malformed event + 1 LE Ext Adv Report (with bits 2..7 set on PHY, Tx_Power=+127, RSSI=-58) */
    uint8_t bad_evt[4] = { 0x0EU, 0x09U, 0x01U, 0x00U };
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, bad_evt, sizeof(bad_evt));

    /* Also deliver 1 invalid completion ring entry (pkt_len=0 -> src==NULL) */
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, NULL, 0U);

    uint8_t ext_adv[2U + 2U + 24U + 8U];
    memset(ext_adv, 0, sizeof(ext_adv));
    ext_adv[0] = BRCM_HCI_EVT_LE_META;
    ext_adv[1] = (uint8_t)(sizeof(ext_adv) - 2U);
    ext_adv[2] = BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT;
    ext_adv[3] = 1U;
    /* BD_ADDR = 11:22:33:44:55:66 at params[2+3..2+8] => raw[7..12] */
    ext_adv[4U + 2U] = 0x01U; /* random addr */
    ext_adv[4U + 3U] = 0x66U;
    ext_adv[4U + 4U] = 0x55U;
    ext_adv[4U + 5U] = 0x44U;
    ext_adv[4U + 6U] = 0x33U;
    ext_adv[4U + 7U] = 0x22U;
    ext_adv[4U + 8U] = 0x11U;
    ext_adv[4U + 9U] = 0x85U;  /* Primary_PHY = 0x01 | rogue bit 2 + bit 7 */
    ext_adv[4U + 10U] = 0x12U; /* Secondary_PHY = 0x02 | rogue bit 4 */
    ext_adv[4U + 12U] = 0x7FU; /* Tx_Power = +127 dBm (unavailable) */
    ext_adv[4U + 13U] = (uint8_t)(int8_t)-58; /* RSSI = -58 dBm */
    ext_adv[4U + 23U] = 8U;    /* AD data_len */
    /* Complete Local Name "XM6-LE" */
    ext_adv[4U + 24U + 0U] = 7U;
    ext_adv[4U + 24U + 1U] = 0x09U;
    memcpy(&ext_adv[4U + 24U + 2U], "XM6-LE", 6U);

    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_COMP_FLAG_INLINE,
                     BRCM_BT_MSG_ID_INLINE, ext_adv, sizeof(ext_adv));

    /* brcm_bt_peek_event_len must discard bad_evt, count it, and peek ext_adv length */
    uint16_t peek_len = 0U;
    CHECK(brcm_bt_peek_event_len(&bt, &peek_len));
    CHECK(peek_len == sizeof(ext_adv));
    CHECK(bt.evt_bad_format == 1U);
    CHECK(bt.comp_invalid_entries == 1U);

    brcm_hci_event_t evt;
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK);
    CHECK(evt.event_code == BRCM_HCI_EVT_LE_META);
    CHECK(evt.params[0] == BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT);
    CHECK(evt.params[2U + 9U] == 0x01U);
    CHECK(evt.params[2U + 10U] == 0x02U);
    CHECK(bt.le_ext_adv_fixups == 1U);
    CHECK(bt.last_le_ext_adv_phys == 0x8512U);
    CHECK(bt.rx_evt_le_ext_adv == 1U);
    CHECK(bt.last_evt_code == 0x3E0DU);

    /* Verify brcm_bt_scan_ingest_event reads RSSI (-58) at pos+13, NOT Tx_Power (+127) at pos+12 */
    brcm_bt_scan_list_t scan;
    memset(&scan, 0, sizeof(scan));
    CHECK(brcm_bt_scan_ingest_event(&scan, &evt));
    CHECK(scan.count == 1U);
    CHECK(scan.devices[0].rssi == -58);
    CHECK(scan.devices[0].name_len == 6U);
    CHECK(memcmp(scan.devices[0].name, "XM6-LE", 6U) == 0);

    /* Verify brcm_bt_peek_acl_len discards malformed ACL frame and peeks valid inline ACL */
    uint8_t bad_acl[5] = { 0x0CU, 0x20U, 0x08U, 0x00U, 0xAAU };
    uint8_t good_acl[8] = { 0x0CU, 0x20U, 0x04U, 0x00U, 0xDE, 0xAD, 0xBE, 0xEF };
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_ACL_D2H, 0x00U, BRCM_BT_MSG_ID_INLINE,
                     bad_acl, sizeof(bad_acl));
    mock_deliver_d2h(&bt, BRCM_BT_XFER_RING_ACL_D2H, 0x00U, BRCM_BT_MSG_ID_INLINE,
                     good_acl, sizeof(good_acl));
    uint16_t acl_peek_len = 0U;
    CHECK(brcm_bt_peek_acl_len(&bt, &acl_peek_len));
    CHECK(acl_peek_len == sizeof(good_acl));
    CHECK(bt.acl_bad_format == 1U);

    uint16_t hflags = 0U, out_len = 0U;
    uint8_t out_pay[16];
    CHECK(brcm_bt_acl_rx(&bt, &hflags, out_pay, sizeof(out_pay), &out_len) == BRCM_OK);
    CHECK(hflags == 0x200CU);
    CHECK(out_len == 4U);
    CHECK(memcmp(out_pay, good_acl + 4U, 4U) == 0);

    free(slab);
    printf("[PASS] test_ext_adv_phy_fixup_rssi_and_peek\n");
}

int main(void)
{
    test_bdaddr_validation_and_derivation();
    test_flood_eviction_protects_classic_reconnect_and_inquiry();
    test_ext_adv_phy_fixup_rssi_and_peek();
    printf("[ALL PASS] AppleBt discovery, reconnect, BD_ADDR, flood & telemetry tests succeeded!\n");
    return 0;
}
