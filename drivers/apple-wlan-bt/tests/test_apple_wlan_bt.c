/* SPDX-License-Identifier: MIT */
/*
 * test_apple_wlan_bt.c - Tier 1 host ASan/UBSan unit tests for the freestanding
 *                        Broadcom BCM4387 / BCM4388 / BCM4378 WLAN + Bluetooth
 *                        PCIe driver core.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "brcm_bt_pcie.h"
#include "brcm_fw_loader.h"
#include "brcm_msgbuf.h"
#include "brcm_soc.h"
#include "apple_pcie_dart_hvc.h"

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                            \
        }                                                                       \
    } while (0)

/* ==========================================================================
 * Mock Broadcom PCIe WLAN Hardware Simulator
 * ========================================================================== */

#define MOCK_TCM_SIZE      0x00260000U /* Matches BCM4387 2.375 MiB TCM */
#define MOCK_IOVA_BASE     0x0000000100000000ULL

typedef struct mock_wlan_hw {
    uint16_t chip_id;
    uint8_t  chip_rev;
    uint32_t tcm_base;
    uint32_t tcm_size;

    uint32_t bar0_win;
    uint32_t wrap_win;

    /* Wrapper register state (ARM, D11 #1/#2/#3, SYSMEM accessed via BAR0_WIN 0x80) */
    uint32_t arm_ioctrl;
    uint32_t arm_resetctl;
    uint32_t arm_resetvec;
    uint32_t d11_ioctrl;
    uint32_t d11_resetctl;
    uint32_t d11_2_ioctrl;
    uint32_t d11_2_resetctl;
    uint32_t d11_3_ioctrl;
    uint32_t d11_3_resetctl;
    uint32_t sysmem_ioctrl;
    uint32_t sysmem_resetctl;
    uint32_t d11_wrap_base;
    uint32_t d11_wrap_base2;
    uint32_t d11_wrap_base3;
    uint32_t sysmem_wrap_base;
    uint32_t arm_wrap_base;
    bool     reject_legacy_wrap_win;
    uint32_t legacy_wrap_access_count;
    bool     enforce_tcm_arm_up;
    bool     reject_bar3_cfg_on_rev64;

    /* ARMCR4 TCM bank sizing registers (CAP, BANKIDX, BANKINFO per bank) */
    uint32_t armcr4_cap;
    uint32_t armcr4_bankidx;
    uint32_t armcr4_bankinfo[32];

    /* PCIe2 CONFIGADDR (0x120) / CONFIGDATA (0x124) -> 0x4E0 BAR2 & 0x4F4 BAR3 sync */
    uint32_t pcie2_cfg_addr;
    uint32_t pcie2_bar2_cfg;
    uint32_t pcie2_bar3_cfg;
    uint32_t bar2_cfg_sync_count;
    uint32_t bar3_cfg_sync_count;
    bool     corrupt_bar2_readback;

    /* PCIe2 mailbox registers */
    uint32_t h2d_mb0;
    uint32_t h2d_mb1;
    uint32_t mb_int_status;
    uint32_t mb_int_mask;
    uint32_t pcie2_int_mask;
    uint32_t bar2_resetvec;
    bool     reject_bar2_zero_writes;

    /* Optional BCMA EROM & SYSMEM mock for real BCM4387 C2 / BCM4388 C2 simulation */
    bool     enable_erom;
    uint32_t erom_base;
    uint32_t erom_words[64];
    size_t   erom_count;
    uint32_t sysmem_base;
    uint16_t sysmem_rev;
    uint32_t sysmem_rom_banks;
    uint32_t sysmem_bankidx;
    uint32_t sysmem_bank_count;
    uint32_t sysmem_bank_info;
    bool     use_sysmem_bankinfos;
    uint32_t sysmem_bankinfos[64];
    uint32_t pcie2_base;
    uint32_t arm_base;
    uint32_t shared_extra_flags;
    uint16_t shared_rx_dataoffset;
    bool     use_host_idx;
    uint8_t  host_idx_sz;
    uint32_t h2d_mb0_count;
    uint32_t h2d_mb1_count;
    uint16_t h2d_w_at_hostrdy;
    bool     hostrdy_before_db0;
    uint32_t ioctlresp_pktids[32];
    uint64_t ioctlresp_iovas[32];
    uint32_t ioctlresp_count;
    uint32_t event_pktids[32];
    uint64_t event_iovas[32];
    uint32_t event_count;

    /* Simulated BAR2 TCM RAM (mapped at BAR2 + tcm_base) */
    uint8_t *tcm;

    /* Simulated host DMA memory window (for firmware DMA reads/writes) */
    uint8_t *host_dma;
    uint64_t host_iova_base;
    size_t   host_dma_size;

    /* Boot handshake hook */
    bool     auto_boot_fw;
    uint32_t shared_tcm_addr;
    uint32_t ring_info_tcm_addr;
    uint32_t ringmem_tcm_addr;
    uint32_t h2d_w_idx_tcm_addr;
    uint32_t h2d_r_idx_tcm_addr;
    uint32_t d2h_w_idx_tcm_addr;
    uint32_t d2h_r_idx_tcm_addr;
    uint32_t seen_nvram_token;
    uint32_t seen_fw_first_word;

    /* MsgBuf firmware simulation state */
    bool     fw_running;
    bool     msgbuf_sim_enabled;
    uint32_t last_ioctl_cmd;
    uint32_t ioctl_count;
    uint32_t flowring_create_count;
    uint32_t flowring_delete_count;
    bool     defer_flowring_delete_cmplt;
    uint32_t cfg_intmask_writes;
    uint64_t last_flowring_iova;
    uint16_t flowring_id;
    uint16_t flowring_depth;
    uint16_t flowring_item_size;
    bool     flowring_active;
    bool     link_down;
    bool     stuck_trpnd;
    uint32_t flr_count;
    uint32_t pm_state;
    uint8_t  mock_mac[6];
    uint32_t rx_pktids[32];
    uint64_t last_rx_iova;
    uint64_t last_tx_iova;
    uint32_t rx_posted_count;

    /* Optional "join_ver" mock response config for Test 18 */
    bool     mock_join_ver_enabled;
    int16_t  mock_join_ver_status;
    uint16_t mock_join_ver_major;
    uint16_t mock_join_ver_minor;
    uint16_t mock_join_ver_resp_len;
} mock_wlan_hw_t;

static void *mock_iova_to_host(mock_wlan_hw_t *hw, uint64_t iova, size_t len)
{
    if (hw->host_dma == NULL || iova < hw->host_iova_base) {
        return NULL;
    }
    uint64_t off = iova - hw->host_iova_base;
    if (off + len > hw->host_dma_size) {
        return NULL;
    }
    return hw->host_dma + off;
}

static uint16_t mock_tcm_rd16(const mock_wlan_hw_t *hw, uint32_t tcm_addr)
{
    uint32_t off = tcm_addr - hw->tcm_base;
    return brcm_get_le16(hw->tcm + off);
}

static void mock_tcm_wr16(mock_wlan_hw_t *hw, uint32_t tcm_addr, uint16_t v)
{
    uint32_t off = tcm_addr - hw->tcm_base;
    brcm_put_le16(hw->tcm + off, v);
}

static uint16_t mock_wlan_rd_idx(mock_wlan_hw_t *hw, uint32_t tcm_base_addr,
                                 uint32_t ringinfo_host_off, uint32_t slot)
{
    if (hw->use_host_idx) {
        uint32_t sz = (hw->host_idx_sz == 4U) ? 4U : 2U;
        uint8_t *ri = hw->tcm + (hw->ring_info_tcm_addr - hw->tcm_base);
        uint64_t host_iova = brcm_get_le64(ri + ringinfo_host_off);
        uint8_t *p = (uint8_t *)mock_iova_to_host(hw, host_iova + (uint64_t)slot * sz, sz);
        CHECK(p != NULL);
        return (sz == 4U) ? (uint16_t)(brcm_get_le32(p) & 0xFFFFU) : brcm_get_le16(p);
    }
    return mock_tcm_rd16(hw, tcm_base_addr + slot * 4U);
}

static void mock_wlan_wr_idx(mock_wlan_hw_t *hw, uint32_t tcm_base_addr,
                             uint32_t ringinfo_host_off, uint32_t slot, uint16_t val)
{
    if (hw->use_host_idx) {
        uint32_t sz = (hw->host_idx_sz == 4U) ? 4U : 2U;
        uint8_t *ri = hw->tcm + (hw->ring_info_tcm_addr - hw->tcm_base);
        uint64_t host_iova = brcm_get_le64(ri + ringinfo_host_off);
        uint8_t *p = (uint8_t *)mock_iova_to_host(hw, host_iova + (uint64_t)slot * sz, sz);
        CHECK(p != NULL);
        if (sz == 4U) {
            brcm_put_le32(p, (uint32_t)val);
        } else {
            brcm_put_le16(p, val);
        }
        return;
    }
    mock_tcm_wr16(hw, tcm_base_addr + slot * 4U, val);
}

static void mock_wlan_populate_shared_info(mock_wlan_hw_t *hw)
{
    /* Record firmware vector & NVRAM token before overwriting TCM top-4 */
    hw->seen_fw_first_word = brcm_get_le32(hw->tcm);
    hw->seen_nvram_token   = brcm_get_le32(hw->tcm + hw->tcm_size - 4U);

    hw->shared_tcm_addr    = hw->tcm_base + 0x00100000U;
    hw->ring_info_tcm_addr = hw->tcm_base + 0x00100100U;
    hw->ringmem_tcm_addr   = hw->tcm_base + 0x00100200U;
    hw->h2d_w_idx_tcm_addr = hw->tcm_base + 0x00100400U;
    hw->h2d_r_idx_tcm_addr = hw->tcm_base + 0x00100440U;
    hw->d2h_w_idx_tcm_addr = hw->tcm_base + 0x00100480U;
    hw->d2h_r_idx_tcm_addr = hw->tcm_base + 0x001004C0U;

    uint32_t flags = 7U | BRCM_PCIE_SHARED_64BIT_ADDR | hw->shared_extra_flags;
    hw->use_host_idx = ((flags & BRCM_PCIE_SHARED_DMA_INDEX) != 0U);
    hw->host_idx_sz  = ((flags & BRCM_PCIE_SHARED_DMA_2B_IDX) != 0U) ? 2U : 4U;

    /* Exact upstream Linux brcmfmac/pcie.c shared RAM layout (76 bytes) */
    uint8_t *sh = hw->tcm + (hw->shared_tcm_addr - hw->tcm_base);
    brcm_put_le32(sh + 0U, flags);
    brcm_put_le32(sh + 4U, 0U);
    brcm_put_le32(sh + 8U, 0U);
    brcm_put_le32(sh + 12U, 0U);
    brcm_put_le32(sh + 16U, 0U);
    brcm_put_le32(sh + 20U, hw->tcm_base + 0x00101000U); /* console */
    brcm_put_le32(sh + 24U, 0U);
    brcm_put_le32(sh + 28U, 0x4387C201U);                /* fwid */
    brcm_put_le16(sh + BRCM_SHARED_MAX_RXBUFPOST_OFF, 256U);
    brcm_put_le16(sh + BRCM_SHARED_RX_DATAOFFSET_OFF, hw->shared_rx_dataoffset);
    brcm_put_le32(sh + BRCM_SHARED_HTOD_MB_DATA_OFF, hw->tcm_base + 0x00100500U);
    brcm_put_le32(sh + BRCM_SHARED_DTOH_MB_DATA_OFF, hw->tcm_base + 0x00100504U);
    brcm_put_le32(sh + BRCM_SHARED_RING_INFO_OFF, hw->ring_info_tcm_addr);
    brcm_put_le32(sh + BRCM_SHARED_DEVICE_CAP_OFF, 0x00010407U); /* rev 7 device_cap */

    uint8_t *ri = hw->tcm + (hw->ring_info_tcm_addr - hw->tcm_base);
    brcm_put_le32(ri + 0U, hw->ringmem_tcm_addr);
    brcm_put_le32(ri + 4U, hw->h2d_w_idx_tcm_addr);
    brcm_put_le32(ri + 8U, hw->h2d_r_idx_tcm_addr);
    brcm_put_le32(ri + 12U, hw->d2h_w_idx_tcm_addr);
    brcm_put_le32(ri + 16U, hw->d2h_r_idx_tcm_addr);
    brcm_put_le16(ri + 52U, 256U);
    brcm_put_le16(ri + 54U, 258U);
    brcm_put_le16(ri + 56U, 3U);

    /* Publish shared-info pointer at TCM top-4 (handshake complete) */
    brcm_put_le32(hw->tcm + hw->tcm_size - 4U, hw->shared_tcm_addr);
    hw->fw_running = true;
}

static void mock_wlan_push_d2h(mock_wlan_hw_t *hw, uint32_t d2h_slot, const uint8_t *item)
{
    uint32_t ring_idx = 2U + d2h_slot; /* Exact Linux D2H rings are 2,3,4 */
    uint8_t *desc = hw->tcm + (hw->ringmem_tcm_addr - hw->tcm_base) +
                    ring_idx * BRCM_TCM_RINGMEM_DESC_SIZE;
    uint16_t depth     = brcm_get_le16(desc + BRCM_RING_MAX_ITEM_OFF);
    uint16_t item_size = brcm_get_le16(desc + BRCM_RING_LEN_ITEMS_OFF);
    uint64_t iova      = (uint64_t)brcm_get_le32(desc + BRCM_RING_MEM_BASE_ADDR_OFF) |
                         ((uint64_t)brcm_get_le32(desc + BRCM_RING_MEM_BASE_ADDR_OFF + 4U) << 32);

    uint16_t w = mock_wlan_rd_idx(hw, hw->d2h_w_idx_tcm_addr, 36U, d2h_slot);
    uint8_t *ring_mem = (uint8_t *)mock_iova_to_host(hw, iova, (size_t)depth * item_size);
    CHECK(ring_mem != NULL);

    memcpy(ring_mem + (size_t)w * item_size, item, item_size);
    w = (uint16_t)((w + 1U) % depth);
    mock_wlan_wr_idx(hw, hw->d2h_w_idx_tcm_addr, 36U, d2h_slot, w);
    hw->mb_int_status |= (BRCM_PCIE2_MB_INT_D2H0_DB0 << d2h_slot);
}

static void mock_wlan_process_doorbell(mock_wlan_hw_t *hw)
{
    if (!hw->msgbuf_sim_enabled) {
        return;
    }

    /* Process H2D ring 1: RXPOST (data RX buffers ONLY; 32-byte items) */
    {
        uint8_t *desc = hw->tcm + (hw->ringmem_tcm_addr - hw->tcm_base) +
                        1U * BRCM_TCM_RINGMEM_DESC_SIZE;
        uint16_t depth     = brcm_get_le16(desc + BRCM_RING_MAX_ITEM_OFF);
        uint16_t item_size = brcm_get_le16(desc + BRCM_RING_LEN_ITEMS_OFF);
        uint64_t iova      = (uint64_t)brcm_get_le32(desc + BRCM_RING_MEM_BASE_ADDR_OFF) |
                             ((uint64_t)brcm_get_le32(desc + BRCM_RING_MEM_BASE_ADDR_OFF + 4U) << 32);

        uint16_t w = mock_wlan_rd_idx(hw, hw->h2d_w_idx_tcm_addr, 20U, 1U);
        uint16_t r = mock_wlan_rd_idx(hw, hw->h2d_r_idx_tcm_addr, 28U, 1U);
        uint8_t *ring_mem = (uint8_t *)mock_iova_to_host(hw, iova, (size_t)depth * item_size);
        CHECK(ring_mem != NULL);

        while (r != w) {
            const uint8_t *post = ring_mem + (size_t)r * item_size;
            CHECK(post[0] == BRCM_MSGTYPE_RXBUF_POST);
            uint32_t pktid = brcm_get_le32(post + 4U);
            hw->last_rx_iova = brcm_get_le64(post + 24U);
            if (hw->rx_posted_count < 32U) {
                hw->rx_pktids[hw->rx_posted_count++] = pktid;
            }
            r = (uint16_t)((r + 1U) % depth);
        }
        mock_wlan_wr_idx(hw, hw->h2d_r_idx_tcm_addr, 28U, 1U, r);
    }

    /* Process H2D ring 0: CTRL_SUBMIT (40-byte items: IOCTLRESP_BUF_POST, EVENT_BUF_POST,
     * FLOW_RING_CREATE/DELETE, and IOCTLPTR_REQ — matching Linux brcmfmac/msgbuf.c!) */
    {
        uint8_t *desc = hw->tcm + (hw->ringmem_tcm_addr - hw->tcm_base) +
                        0U * BRCM_TCM_RINGMEM_DESC_SIZE;
        uint16_t depth     = brcm_get_le16(desc + BRCM_RING_MAX_ITEM_OFF);
        uint16_t item_size = brcm_get_le16(desc + BRCM_RING_LEN_ITEMS_OFF);
        uint64_t iova      = (uint64_t)brcm_get_le32(desc + BRCM_RING_MEM_BASE_ADDR_OFF) |
                             ((uint64_t)brcm_get_le32(desc + BRCM_RING_MEM_BASE_ADDR_OFF + 4U) << 32);

        uint16_t w = mock_wlan_rd_idx(hw, hw->h2d_w_idx_tcm_addr, 20U, 0U);
        uint16_t r = mock_wlan_rd_idx(hw, hw->h2d_r_idx_tcm_addr, 28U, 0U);
        uint8_t *ring_mem = (uint8_t *)mock_iova_to_host(hw, iova, (size_t)depth * item_size);
        CHECK(ring_mem != NULL);
        CHECK(item_size == BRCM_RING_ITEM_H2D_CTRL);

        while (r != w) {
            const uint8_t *req = ring_mem + (size_t)r * item_size;
            if (req[0] == BRCM_MSGTYPE_IOCTLRESP_BUF_POST) {
                uint32_t pktid = brcm_get_le32(req + 4U);
                uint64_t biova = brcm_get_le64(req + 16U);
                if (hw->ioctlresp_count < 32U) {
                    hw->ioctlresp_pktids[hw->ioctlresp_count] = pktid;
                    hw->ioctlresp_iovas[hw->ioctlresp_count]  = biova;
                    hw->ioctlresp_count++;
                }
                r = (uint16_t)((r + 1U) % depth);
                continue;
            }
            if (req[0] == BRCM_MSGTYPE_EVENT_BUF_POST) {
                uint32_t pktid = brcm_get_le32(req + 4U);
                uint64_t biova = brcm_get_le64(req + 16U);
                if (hw->event_count < 32U) {
                    hw->event_pktids[hw->event_count] = pktid;
                    hw->event_iovas[hw->event_count]  = biova;
                    hw->event_count++;
                }
                r = (uint16_t)((r + 1U) % depth);
                continue;
            }
            if (req[0] == BRCM_MSGTYPE_FLOW_RING_CREATE) {
                hw->flowring_create_count++;
                hw->flowring_id        = brcm_get_le16(req + 22U);
                hw->flowring_depth     = brcm_get_le16(req + 28U);
                hw->flowring_item_size = brcm_get_le16(req + 30U);
                hw->last_flowring_iova = brcm_get_le64(req + 32U);
                hw->flowring_active    = true;
                uint8_t cmplt[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
                memset(cmplt, 0, sizeof(cmplt));
                cmplt[0] = BRCM_MSGTYPE_FLOW_RING_CREATE_C;
                cmplt[1] = req[1];
                brcm_put_le16(cmplt + 8U, 0U);
                brcm_put_le16(cmplt + 10U, hw->flowring_id);
                mock_wlan_push_d2h(hw, 0U, cmplt);
                r = (uint16_t)((r + 1U) % depth);
                continue;
            }
            if (req[0] == BRCM_MSGTYPE_FLOW_RING_DELETE) {
                uint16_t del_id = brcm_get_le16(req + 8U);
                hw->flowring_delete_count++;
                hw->flowring_active = false;
                if (!hw->defer_flowring_delete_cmplt) {
                    uint8_t cmplt[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
                    memset(cmplt, 0, sizeof(cmplt));
                    cmplt[0] = BRCM_MSGTYPE_FLOW_RING_DELETE_C;
                    cmplt[1] = req[1];
                    brcm_put_le16(cmplt + 8U, 0U);
                    brcm_put_le16(cmplt + 10U, del_id);
                    mock_wlan_push_d2h(hw, 0U, cmplt);
                }
                r = (uint16_t)((r + 1U) % depth);
                continue;
            }
            CHECK(req[0] == BRCM_MSGTYPE_IOCTLPTR_REQ);
            CHECK(req[2] == 0U); /* Linux brcmf_msgbuf_tx_ioctl always sets msg.flags = 0 */
            uint32_t req_id   = brcm_get_le32(req + 4U);
            uint32_t cmd      = brcm_get_le32(req + 8U);
            uint16_t trans_id = brcm_get_le16(req + 12U);
            uint64_t req_iova = brcm_get_le64(req + 24U);
            hw->last_ioctl_cmd = cmd;
            hw->ioctl_count++;

            const uint8_t *req_buf = (const uint8_t *)mock_iova_to_host(hw, req_iova, 64U);
            CHECK(req_buf != NULL);

            uint32_t cmplt_pktid = req_id;
            uint8_t *resp_buf = NULL;
            if (hw->ioctlresp_count > 0U) {
                cmplt_pktid = hw->ioctlresp_pktids[0];
                resp_buf = (uint8_t *)mock_iova_to_host(hw, hw->ioctlresp_iovas[0], 64U);
                memmove(&hw->ioctlresp_pktids[0], &hw->ioctlresp_pktids[1],
                        (hw->ioctlresp_count - 1U) * sizeof(uint32_t));
                memmove(&hw->ioctlresp_iovas[0], &hw->ioctlresp_iovas[1],
                        (hw->ioctlresp_count - 1U) * sizeof(uint64_t));
                hw->ioctlresp_count--;
            } else {
                /* Legacy mock fallback: ioctl_resp_dma sits immediately after 64 KiB ioctl_req_dma */
                uint64_t req_slot0 = req_iova & ~(64ULL * 1024ULL - 1ULL);
                resp_buf = (uint8_t *)mock_iova_to_host(hw, req_slot0 + 64ULL * 1024ULL, 64U);
            }

            uint16_t resp_len = 0U;
            int16_t  resp_status = 0;
            if (resp_buf != NULL) {
                if (cmd == BRCM_WLC_GET_VAR && memcmp(req_buf, "cur_etheraddr", 14U) == 0) {
                    memcpy(resp_buf, hw->mock_mac, 6U);
                    resp_len = 6U;
                } else if (hw->mock_join_ver_enabled &&
                           cmd == BRCM_WLC_GET_VAR &&
                           memcmp(req_buf, "join_ver", 9U) == 0) {
                    resp_status = hw->mock_join_ver_status;
                    memset(resp_buf, 0, 16U);
                    if (resp_status == 0) {
                        brcm_put_le16(resp_buf + 0U, hw->mock_join_ver_major);
                        brcm_put_le16(resp_buf + 2U, hw->mock_join_ver_minor);
                        resp_len = (hw->mock_join_ver_resp_len != 0U)
                                       ? hw->mock_join_ver_resp_len
                                       : 16U;
                    } else {
                        resp_len = 0U;
                    }
                } else {
                    brcm_put_le32(resp_buf, 0xCAFEBABEU);
                    resp_len = 4U;
                }
            }

            uint8_t cmplt[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
            memset(cmplt, 0, sizeof(cmplt));
            cmplt[0] = BRCM_MSGTYPE_IOCTL_CMPLT;
            cmplt[1] = req[1];
            brcm_put_le32(cmplt + 4U, cmplt_pktid);
            brcm_put_le16(cmplt + 8U, (uint16_t)resp_status);
            brcm_put_le16(cmplt + 12U, resp_len);
            brcm_put_le16(cmplt + 14U, trans_id);
            brcm_put_le32(cmplt + 16U, cmd);

            mock_wlan_push_d2h(hw, 0U, cmplt);
            r = (uint16_t)((r + 1U) % depth);
        }
        mock_wlan_wr_idx(hw, hw->h2d_r_idx_tcm_addr, 28U, 0U, r);
    }

    /* Process dynamic TX FlowRing (Linux brcmfmac/msgbuf.c exact 48B msgbuf_tx_msghdr) */
    if (hw->flowring_active && hw->flowring_depth >= 2U &&
        hw->flowring_item_size == BRCM_RING_ITEM_H2D_TXPOST && hw->last_flowring_iova != 0ULL) {
        uint16_t fid = hw->flowring_id;
        uint16_t w = mock_wlan_rd_idx(hw, hw->h2d_w_idx_tcm_addr, 20U, fid);
        uint16_t r = mock_wlan_rd_idx(hw, hw->h2d_r_idx_tcm_addr, 28U, fid);
        uint8_t *ring_mem = (uint8_t *)mock_iova_to_host(hw, hw->last_flowring_iova,
                                                         (size_t)hw->flowring_depth * hw->flowring_item_size);
        CHECK(ring_mem != NULL);
        while (r != w) {
            const uint8_t *tx = ring_mem + (size_t)r * hw->flowring_item_size;
            CHECK(tx[0] == BRCM_MSGTYPE_TX_POST);
            CHECK(tx[22] == 0x01U && tx[23] == 1U);
            uint8_t  ifidx       = tx[1];
            uint32_t pktid       = brcm_get_le32(tx + 4U);
            uint16_t payload_len = brcm_get_le16(tx + 42U);
            hw->last_tx_iova     = brcm_get_le64(tx + 32U);

            uint8_t txc[BRCM_RING_ITEM_D2H_TX_CMPLT];
            memset(txc, 0, sizeof(txc));
            txc[0] = BRCM_MSGTYPE_TX_STATUS;
            txc[1] = ifidx;
            brcm_put_le32(txc + 4U, pktid);
            brcm_put_le16(txc + 8U, 0U);
            brcm_put_le16(txc + 10U, fid);
            mock_wlan_push_d2h(hw, 1U, txc);

            if (hw->rx_posted_count > 0U) {
                uint32_t rx_pktid = hw->rx_pktids[0];
                memmove(&hw->rx_pktids[0], &hw->rx_pktids[1],
                        (hw->rx_posted_count - 1U) * sizeof(uint32_t));
                hw->rx_posted_count--;

                uint8_t rxc[BRCM_RING_ITEM_D2H_RX_CMPLT];
                memset(rxc, 0, sizeof(rxc));
                rxc[0] = BRCM_MSGTYPE_RX_CMPLT;
                rxc[1] = ifidx;
                brcm_put_le32(rxc + 4U, rx_pktid);
                brcm_put_le16(rxc + 14U, (uint16_t)(payload_len + BRCM_MSGBUF_ETH_HDR_LEN));
                brcm_put_le16(rxc + 16U, 0U);
                brcm_put_le16(rxc + 18U, 0x0001U);
                mock_wlan_push_d2h(hw, 2U, rxc);
            }
            r = (uint16_t)((r + 1U) % hw->flowring_depth);
        }
        mock_wlan_wr_idx(hw, hw->h2d_r_idx_tcm_addr, 28U, fid, r);
    }

    /* Process H2D ring 5: legacy TXPOST fallback (when no dynamic FlowRing active) */
    if (!hw->enable_erom && !hw->flowring_active) {
        uint8_t *desc = hw->tcm + (hw->ringmem_tcm_addr - hw->tcm_base) +
                        5U * BRCM_TCM_RINGMEM_DESC_SIZE;
        uint16_t depth     = brcm_get_le16(desc + BRCM_RING_MAX_ITEM_OFF);
        uint16_t item_size = brcm_get_le16(desc + BRCM_RING_LEN_ITEMS_OFF);
        uint64_t iova      = (uint64_t)brcm_get_le32(desc + BRCM_RING_MEM_BASE_ADDR_OFF) |
                             ((uint64_t)brcm_get_le32(desc + BRCM_RING_MEM_BASE_ADDR_OFF + 4U) << 32);

        if (depth >= 2U && item_size == BRCM_RING_ITEM_H2D_TXPOST && iova != 0ULL) {
            uint16_t w = mock_wlan_rd_idx(hw, hw->h2d_w_idx_tcm_addr, 20U, 2U);
            uint16_t r = mock_wlan_rd_idx(hw, hw->h2d_r_idx_tcm_addr, 28U, 2U);
            uint8_t *ring_mem = (uint8_t *)mock_iova_to_host(hw, iova, (size_t)depth * item_size);
            CHECK(ring_mem != NULL);

            while (r != w) {
                const uint8_t *tx = ring_mem + (size_t)r * item_size;
                CHECK(tx[0] == BRCM_MSGTYPE_TX_POST);
                CHECK(tx[22] == 0x01U && tx[23] == 1U);
                uint8_t  ifidx       = tx[1];
                uint32_t pktid       = brcm_get_le32(tx + 4U);
                uint16_t payload_len = brcm_get_le16(tx + 42U);
                hw->last_tx_iova     = brcm_get_le64(tx + 32U);

                uint8_t txc[BRCM_RING_ITEM_D2H_TX_CMPLT];
                memset(txc, 0, sizeof(txc));
                txc[0] = BRCM_MSGTYPE_TX_STATUS;
                txc[1] = ifidx;
                brcm_put_le32(txc + 4U, pktid);
                brcm_put_le16(txc + 8U, 0U); /* TX OK */
                brcm_put_le16(txc + 10U, 3U);
                mock_wlan_push_d2h(hw, 1U, txc);

                if (hw->rx_posted_count > 0U) {
                    uint32_t rx_pktid = hw->rx_pktids[0];
                    memmove(&hw->rx_pktids[0], &hw->rx_pktids[1],
                            (hw->rx_posted_count - 1U) * sizeof(uint32_t));
                    hw->rx_posted_count--;

                    uint8_t rxc[BRCM_RING_ITEM_D2H_RX_CMPLT];
                    memset(rxc, 0, sizeof(rxc));
                    rxc[0] = BRCM_MSGTYPE_RX_CMPLT;
                    rxc[1] = ifidx;
                    brcm_put_le32(rxc + 4U, rx_pktid);
                    brcm_put_le16(rxc + 14U, (uint16_t)(payload_len + BRCM_MSGBUF_ETH_HDR_LEN));
                    brcm_put_le16(rxc + 16U, 0U);
                    brcm_put_le16(rxc + 18U, 0x0001U);
                    mock_wlan_push_d2h(hw, 2U, rxc);
                }

                r = (uint16_t)((r + 1U) % depth);
            }
            mock_wlan_wr_idx(hw, hw->h2d_r_idx_tcm_addr, 28U, 2U, r);
        }
    }
}

static uint32_t mock_wlan_bar0_rd32(void *ctx, uint32_t offset)
{
    mock_wlan_hw_t *hw = (mock_wlan_hw_t *)ctx;
    if (hw->link_down) {
        return 0xFFFFFFFFU;
    }
    uint32_t pcie2_base = (hw->pcie2_base != 0U)
                              ? hw->pcie2_base
                              : ((hw->chip_id == BRCM_CHIP_ID_4388) ? 0x18001000U : 0x18003000U);
    uint32_t arm_base   = (hw->arm_base != 0U)
                              ? hw->arm_base
                              : ((hw->chip_id == BRCM_CHIP_ID_4388) ? 0x18020000U : 0x18002000U);
    uint32_t arm_wrap   = (hw->arm_wrap_base != 0U)
                              ? hw->arm_wrap_base
                              : ((hw->arm_base != 0U) ? (hw->arm_base + 0x00100000U)
                                                      : ((hw->chip_id == BRCM_CHIP_ID_4388) ? 0x18120000U : 0x18102000U));

    if (offset >= BRCM_BAR0_WRAPPER_OFFSET) {
        hw->legacy_wrap_access_count++;
        if (hw->reject_legacy_wrap_win) {
            fprintf(stderr, "BCM4387 C2 SIM: illegal legacy BAR0+0x%04X wrapper read!\n", offset);
            CHECK(false);
        }
        return 0xFFFFFFFFU;
    }

    uint32_t addr = hw->bar0_win + offset;
    if (addr == BRCM_CC_BASE_ADDR + BRCM_CC_REG_CHIPID) {
        return (uint32_t)hw->chip_id | ((uint32_t)hw->chip_rev << BRCM_CC_CHIPID_REV_SHIFT);
    }
    if (addr == BRCM_CC_BASE_ADDR + BRCM_CC_REG_EROMPTR) {
        return hw->enable_erom ? hw->erom_base : 0U;
    }
    if (hw->enable_erom && addr >= hw->erom_base &&
        addr < hw->erom_base + (uint32_t)(hw->erom_count * 4U)) {
        return hw->erom_words[(addr - hw->erom_base) / 4U];
    }
    if (hw->sysmem_base != 0U) {
        if (addr == hw->sysmem_base + BRCM_SYSMEM_REG_COREINFO) {
            if (hw->sysmem_rev >= 12U) {
                return (hw->sysmem_rom_banks << BRCM_SYSMEM_NEW_ROMNB_SHIFT) |
                       (hw->sysmem_bank_count << BRCM_SYSMEM_NEW_SRNB_SHIFT);
            }
            return (hw->sysmem_rom_banks << BRCM_SYSMEM_ROMNB_SHIFT) |
                   (hw->sysmem_bank_count << BRCM_SYSMEM_SRNB_SHIFT);
        }
        if (addr == hw->sysmem_base + BRCM_SYSMEM_REG_BANKINFO) {
            if (hw->use_sysmem_bankinfos && hw->sysmem_bankidx < 64U) {
                return hw->sysmem_bankinfos[hw->sysmem_bankidx];
            }
            return hw->sysmem_bank_info;
        }
    }
    if (addr == arm_base + BRCM_ARMCR4_CAP) {
        return hw->armcr4_cap;
    }
    if (addr == arm_base + BRCM_ARMCR4_BANKINFO) {
        return (hw->armcr4_bankidx < 32U) ? hw->armcr4_bankinfo[hw->armcr4_bankidx] : 0U;
    }
    if (addr == arm_base + BRCM_ARMCA7_RESETVEC_LO) {
        return hw->arm_resetvec;
    }
    if (addr == pcie2_base + BRCM_PCIE2_CONFIGADDR) {
        return hw->pcie2_cfg_addr;
    }
    if (addr == pcie2_base + BRCM_PCIE2_CONFIGDATA) {
        if (hw->pcie2_cfg_addr == BRCM_PCIE_CFGREG_REG_BAR2_CONFIG) {
            return (hw->pcie2_bar2_cfg != 0U) ? hw->pcie2_bar2_cfg : 0x00001800U;
        }
        if (hw->pcie2_cfg_addr == BRCM_PCIE_CFGREG_REG_BAR3_CONFIG) {
            if (hw->reject_bar3_cfg_on_rev64) {
                fprintf(stderr, "BCM4387 C2 SIM: illegal 0x4F4 BAR3_CONFIG read on PCIe2 rev >= 64!\n");
                CHECK(false);
            }
            return (hw->pcie2_bar3_cfg != 0U) ? hw->pcie2_bar3_cfg : 0x00002400U;
        }
        return 0U;
    }
    if (addr == pcie2_base + BRCM_PCIE2_MAILBOX_INT ||
        addr == pcie2_base + BRCM_PCIE2_64_MAILBOX_INT) {
        return hw->mb_int_status;
    }
    if (addr == pcie2_base + BRCM_PCIE2_MAILBOX_MASK ||
        addr == pcie2_base + BRCM_PCIE2_64_MAILBOX_MASK) {
        return hw->mb_int_mask;
    }

    /* AI/BCMA Wrapper registers mapped via primary BAR0_WIN (0x80) */
    if (hw->bar0_win == arm_wrap) {
        if (offset == BRCM_WRAP_IOCTRL)      return hw->arm_ioctrl;
        if (offset == BRCM_WRAP_RESETCTL)    return hw->arm_resetctl;
        if (offset == BRCM_WRAP_RESETSTATUS) return 0U;
    }
    if (hw->d11_wrap_base != 0U && hw->bar0_win == hw->d11_wrap_base) {
        if (offset == BRCM_WRAP_IOCTRL)      return hw->d11_ioctrl;
        if (offset == BRCM_WRAP_RESETCTL)    return hw->d11_resetctl;
        if (offset == BRCM_WRAP_RESETSTATUS) return 0U;
    }
    if (hw->d11_wrap_base2 != 0U && hw->bar0_win == hw->d11_wrap_base2) {
        if (offset == BRCM_WRAP_IOCTRL)      return hw->d11_2_ioctrl;
        if (offset == BRCM_WRAP_RESETCTL)    return hw->d11_2_resetctl;
        if (offset == BRCM_WRAP_RESETSTATUS) return 0U;
    }
    if (hw->d11_wrap_base3 != 0U && hw->bar0_win == hw->d11_wrap_base3) {
        if (offset == BRCM_WRAP_IOCTRL)      return hw->d11_3_ioctrl;
        if (offset == BRCM_WRAP_RESETCTL)    return hw->d11_3_resetctl;
        if (offset == BRCM_WRAP_RESETSTATUS) return 0U;
    }
    if (hw->sysmem_wrap_base != 0U && hw->bar0_win == hw->sysmem_wrap_base) {
        if (offset == BRCM_WRAP_IOCTRL)      return hw->sysmem_ioctrl;
        if (offset == BRCM_WRAP_RESETCTL)    return hw->sysmem_resetctl;
        if (offset == BRCM_WRAP_RESETSTATUS) return 0U;
    }
    return 0U;
}

static void mock_wlan_bar0_wr32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_wlan_hw_t *hw = (mock_wlan_hw_t *)ctx;
    uint32_t pcie2_base = (hw->pcie2_base != 0U)
                              ? hw->pcie2_base
                              : ((hw->chip_id == BRCM_CHIP_ID_4388) ? 0x18001000U : 0x18003000U);
    uint32_t arm_base   = (hw->arm_base != 0U)
                              ? hw->arm_base
                              : ((hw->chip_id == BRCM_CHIP_ID_4388) ? 0x18020000U : 0x18002000U);
    uint32_t arm_wrap   = (hw->arm_wrap_base != 0U)
                              ? hw->arm_wrap_base
                              : ((hw->arm_base != 0U) ? (hw->arm_base + 0x00100000U)
                                                      : ((hw->chip_id == BRCM_CHIP_ID_4388) ? 0x18120000U : 0x18102000U));

    if (offset >= BRCM_BAR0_WRAPPER_OFFSET) {
        hw->legacy_wrap_access_count++;
        if (hw->reject_legacy_wrap_win) {
            fprintf(stderr, "BCM4387 C2 SIM: illegal legacy BAR0+0x%04X wrapper write!\n", offset);
            CHECK(false);
        }
        return;
    }

    uint32_t addr = hw->bar0_win + offset;
    if (hw->sysmem_base != 0U && addr == hw->sysmem_base + BRCM_SYSMEM_REG_BANKIDX) {
        hw->sysmem_bankidx = val;
    } else if (addr == arm_base + BRCM_ARMCR4_BANKIDX) {
        hw->armcr4_bankidx = val;
    } else if (addr == arm_base + BRCM_ARMCA7_RESETVEC_LO) {
        hw->arm_resetvec = val;
    } else if (addr == pcie2_base + BRCM_PCIE2_CONFIGADDR) {
        hw->pcie2_cfg_addr = val;
    } else if (addr == pcie2_base + BRCM_PCIE2_CONFIGDATA) {
        if (hw->pcie2_cfg_addr == BRCM_PCIE_CFGREG_REG_BAR2_CONFIG) {
            hw->pcie2_bar2_cfg = val;
            hw->bar2_cfg_sync_count++;
        } else if (hw->pcie2_cfg_addr == BRCM_PCIE_CFGREG_REG_BAR3_CONFIG) {
            if (hw->reject_bar3_cfg_on_rev64) {
                fprintf(stderr, "BCM4387 C2 SIM: illegal 0x4F4 BAR3_CONFIG write on PCIe2 rev >= 64!\n");
                CHECK(false);
            }
            hw->pcie2_bar3_cfg = val;
            hw->bar3_cfg_sync_count++;
        }
    } else if (addr == pcie2_base + BRCM_PCIE2_H2D_MAILBOX_0 ||
               addr == pcie2_base + BRCM_PCIE2_64_H2D_MAILBOX_0) {
        hw->h2d_mb0 = val;
        hw->h2d_mb0_count++;
        mock_wlan_process_doorbell(hw);
    } else if (addr == pcie2_base + BRCM_PCIE2_H2D_MAILBOX_1 ||
               addr == pcie2_base + BRCM_PCIE2_64_H2D_MAILBOX_1) {
        hw->h2d_mb1 = val;
        hw->h2d_mb1_count++;
        if (hw->h2d_mb1_count == 1U) {
            hw->hostrdy_before_db0 = (hw->h2d_mb0_count == 0U);
            if (hw->msgbuf_sim_enabled && hw->host_dma != NULL) {
                hw->h2d_w_at_hostrdy = mock_wlan_rd_idx(hw, hw->h2d_w_idx_tcm_addr, 20U, 0U);
            }
        }
    } else if (addr == pcie2_base + BRCM_PCIE2_MAILBOX_INT ||
               addr == pcie2_base + BRCM_PCIE2_64_MAILBOX_INT) {
        hw->mb_int_status &= ~val; /* W1C */
    } else if (addr == pcie2_base + BRCM_PCIE2_MAILBOX_MASK ||
               addr == pcie2_base + BRCM_PCIE2_64_MAILBOX_MASK) {
        hw->mb_int_mask = val;
    } else if (addr == pcie2_base + BRCM_PCIE2_64_INT_MASK) {
        hw->pcie2_int_mask = val;
    } else if (hw->bar0_win == arm_wrap) {
        if (offset == BRCM_WRAP_IOCTRL) {
            hw->arm_ioctrl = val;
            /* Detect ARM boot release (CPUHALT cleared, CLK set, not in reset on ARM wrapper) */
            if (hw->auto_boot_fw && !hw->fw_running &&
                (hw->arm_resetctl & BRCM_RESETCTL_RESET) == 0U &&
                (hw->arm_ioctrl & BRCM_IOCTRL_CLK) != 0U &&
                (hw->arm_ioctrl & BRCM_IOCTRL_CPUHALT) == 0U &&
                (hw->arm_ioctrl & BRCM_IOCTRL_FGC) == 0U) {
                mock_wlan_populate_shared_info(hw);
            }
        } else if (offset == BRCM_WRAP_RESETCTL) {
            hw->arm_resetctl = val;
        }
    } else if (hw->d11_wrap_base != 0U && hw->bar0_win == hw->d11_wrap_base) {
        if (offset == BRCM_WRAP_IOCTRL)   hw->d11_ioctrl = val;
        if (offset == BRCM_WRAP_RESETCTL) hw->d11_resetctl = val;
    } else if (hw->d11_wrap_base2 != 0U && hw->bar0_win == hw->d11_wrap_base2) {
        if (offset == BRCM_WRAP_IOCTRL)   hw->d11_2_ioctrl = val;
        if (offset == BRCM_WRAP_RESETCTL) hw->d11_2_resetctl = val;
    } else if (hw->d11_wrap_base3 != 0U && hw->bar0_win == hw->d11_wrap_base3) {
        if (offset == BRCM_WRAP_IOCTRL)   hw->d11_3_ioctrl = val;
        if (offset == BRCM_WRAP_RESETCTL) hw->d11_3_resetctl = val;
    } else if (hw->sysmem_wrap_base != 0U && hw->bar0_win == hw->sysmem_wrap_base) {
        if (offset == BRCM_WRAP_IOCTRL)   hw->sysmem_ioctrl = val;
        if (offset == BRCM_WRAP_RESETCTL) hw->sysmem_resetctl = val;
    }
}

static void mock_wlan_check_tcm_accessible(const mock_wlan_hw_t *hw)
{
    if (hw->enforce_tcm_arm_up) {
        /* Real BCM4387 C2 ARMCR4 silicon guardrail: TCM sits inside ARMCR4!
         * Accessing BAR2 TCM while ARMCR4 is in reset (RESETCTL=1) or unclocked (CLK=0)
         * causes a PCIe Completion Timeout / Synchronous External Abort (FAR=BAR2+0x740000)! */
        if ((hw->arm_resetctl & BRCM_RESETCTL_RESET) != 0U ||
            (hw->arm_ioctrl & BRCM_IOCTRL_CLK) == 0U) {
            fprintf(stderr, "SError SIM: BAR2 TCM accessed while ARM in reset/unclocked (resetctl=0x%X ioctrl=0x%X)!\n",
                    hw->arm_resetctl, hw->arm_ioctrl);
            CHECK(false);
        }
    }
}

static uint32_t mock_wlan_bar2_rd32(void *ctx, uint32_t offset)
{
    mock_wlan_hw_t *hw = (mock_wlan_hw_t *)ctx;
    if (hw->link_down) {
        return 0xFFFFFFFFU;
    }
    mock_wlan_check_tcm_accessible(hw);
    if (offset == 0U) {
        return hw->bar2_resetvec;
    }
    CHECK(offset >= hw->tcm_base && (offset - hw->tcm_base) + 4U <= hw->tcm_size);
    if (hw->corrupt_bar2_readback) {
        return 0xDEAD0000U;
    }
    return brcm_get_le32(hw->tcm + (offset - hw->tcm_base));
}

static void mock_wlan_bar2_wr32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_wlan_hw_t *hw = (mock_wlan_hw_t *)ctx;
    mock_wlan_check_tcm_accessible(hw);
    if (offset == 0U) {
        if (hw->reject_bar2_zero_writes) {
            fprintf(stderr, "BCM4388C2 SIM: illegal BAR2+0 write onto 2 MiB BootROM!\n");
            CHECK(false);
        }
        hw->bar2_resetvec = val;
        return;
    }
    CHECK(offset >= hw->tcm_base && (offset - hw->tcm_base) + 4U <= hw->tcm_size);
    brcm_put_le32(hw->tcm + (offset - hw->tcm_base), val);
}

static void mock_wlan_bar2_rd_blk(void *ctx, uint32_t offset, void *dst, size_t len)
{
    mock_wlan_hw_t *hw = (mock_wlan_hw_t *)ctx;
    mock_wlan_check_tcm_accessible(hw);
    CHECK(offset >= hw->tcm_base && (offset - hw->tcm_base) + len <= hw->tcm_size);
    memcpy(dst, hw->tcm + (offset - hw->tcm_base), len);
}

static void mock_wlan_bar2_wr_blk(void *ctx, uint32_t offset, const void *src, size_t len)
{
    mock_wlan_hw_t *hw = (mock_wlan_hw_t *)ctx;
    mock_wlan_check_tcm_accessible(hw);
    CHECK(offset >= hw->tcm_base && (offset - hw->tcm_base) + len <= hw->tcm_size);
    memcpy(hw->tcm + (offset - hw->tcm_base), src, len);
}

static uint32_t mock_wlan_cfg_rd32(void *ctx, uint32_t offset)
{
    mock_wlan_hw_t *hw = (mock_wlan_hw_t *)ctx;
    if (hw->link_down) {
        return 0xFFFFFFFFU;
    }
    if (offset == BRCM_PCI_CFG_VENDOR_DEVICE_ID) {
        uint16_t did = (hw->chip_id == BRCM_CHIP_ID_4388) ? BRCM_PCI_DEV_BCM4388_WLAN
                       : ((hw->chip_id == BRCM_CHIP_ID_4378) ? BRCM_PCI_DEV_BCM4378_WLAN
                          : BRCM_PCI_DEV_BCM4387_WLAN);
        return (uint32_t)BRCM_PCI_VENDOR_ID | ((uint32_t)did << 16);
    }
    if (offset == BRCM_PCIE_CFG_BAR0_WIN) {
        return hw->bar0_win;
    }
    if (offset == BRCM_PCIE_CFG_BAR0_WRAPPERBASE) {
        return hw->wrap_win;
    }
    if (offset == BRCM_PCI_CFG_CAP_PTR) {
        return 0x48U; /* First capability at 0x48 (PM) */
    }
    if (offset == 0x48U) {
        return (0x58U << 8) | BRCM_PCI_CAP_ID_PM; /* PM cap -> next 0x58 (PCIe) */
    }
    if (offset == 0x4CU) {
        return hw->pm_state & BRCM_PCI_PM_CTRL_STATE_MASK;
    }
    if (offset == 0x58U) {
        return (0x00U << 8) | BRCM_PCI_CAP_ID_EXP; /* PCIe cap -> end */
    }
    if (offset == 0x5CU) {
        return BRCM_PCI_EXP_DEVCAP_FLR; /* FLR supported */
    }
    if (offset == 0x60U) {
        return hw->stuck_trpnd ? BRCM_PCI_EXP_DEVSTA_TRPND : 0U; /* DEVCTL / DEVSTA */
    }
    return 0U;
}

static void mock_wlan_cfg_wr32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_wlan_hw_t *hw = (mock_wlan_hw_t *)ctx;
    if (offset == BRCM_PCIE_CFG_BAR0_WIN) {
        hw->bar0_win = val;
    } else if (offset == BRCM_PCIE_CFG_BAR0_WRAPPERBASE) {
        hw->legacy_wrap_access_count++;
        if (hw->reject_legacy_wrap_win) {
            fprintf(stderr, "BCM4387 C2 SIM: illegal legacy PCI cfg 0x70 write!\n");
            CHECK(false);
        }
        hw->wrap_win = val;
    } else if (offset == BRCM_PCIE_CFG_INTMASK) {
        hw->cfg_intmask_writes++;
    } else if (offset == 0x4CU) {
        hw->pm_state = val & BRCM_PCI_PM_CTRL_STATE_MASK;
    } else if (offset == 0x60U && (val & BRCM_PCI_EXP_DEVCTL_BCR_FLR) != 0U) {
        hw->flr_count++;
    }
}

static void mock_barrier(void *ctx) { (void)ctx; }
static void mock_stall(void *ctx, uint32_t us) { (void)ctx; (void)us; }

static const brcm_bus_ops_t g_mock_wlan_ops = {
    .bar0_read32      = mock_wlan_bar0_rd32,
    .bar0_write32     = mock_wlan_bar0_wr32,
    .bar2_read32      = mock_wlan_bar2_rd32,
    .bar2_write32     = mock_wlan_bar2_wr32,
    .bar2_read_block  = mock_wlan_bar2_rd_blk,
    .bar2_write_block = mock_wlan_bar2_wr_blk,
    .cfg_read32       = mock_wlan_cfg_rd32,
    .cfg_write32      = mock_wlan_cfg_wr32,
    .barrier          = mock_barrier,
    .stall_us         = mock_stall
};

/* ==========================================================================
 * Mock Broadcom PCIe Bluetooth Hardware Simulator (Real Converged IPC)
 * ========================================================================== */

typedef struct mock_bt_comp_ring_sim {
    bool     created;
    uint64_t iova;
    uint16_t n_entries;
    uint16_t payload_size;
    uint16_t stride;
} mock_bt_comp_ring_sim_t;

typedef struct mock_bt_xfer_ring_sim {
    bool     created;
    uint64_t iova;
    uint16_t n_entries;
    uint16_t comp_ring_id;
    uint16_t doorbell;
    uint16_t payload_size;
    uint16_t stride;
    uint16_t flags;
    /* Posted D2H mapped RX buffer queue (FIFO of (msg_id, iova, len)) */
    uint16_t d2h_ids[64];
    uint64_t d2h_iovas[64];
    uint16_t d2h_lens[64];
    uint16_t d2h_head;
    uint16_t d2h_tail;
    uint16_t d2h_count;
} mock_bt_xfer_ring_sim_t;

typedef struct mock_bt_hw {
    /* PCIe config space state (real hci_bcm4377.c windows) */
    uint16_t vendor_id;
    uint16_t device_id;
    uint32_t bar0_win1;        /* cfg 0x80 */
    uint32_t bar0_win2;        /* cfg 0x70 */
    uint32_t bar0_core2_win1;  /* cfg 0x74 */
    uint32_t bar0_core2_win2;  /* cfg 0x78 */
    uint32_t bar2_win;         /* cfg 0x84 */
    uint32_t subsys_ctrl;      /* cfg 0x88 */

    /* Real hci_bcm4377.c BAR0 registers */
    uint32_t fw_doorbell;      /* 0x0140 */
    uint32_t rti_ctrl;         /* 0x0144 */
    uint32_t sleep_ctrl;       /* 0x0150 */
    uint32_t last_db;          /* 0x0174 */
    uint32_t host_win_lo;      /* 0x0590 */
    uint32_t host_win_hi;      /* 0x0594 */
    uint32_t host_win_sz;      /* 0x0598 */

    /* Real hci_bcm4377.c BAR2 RTI / Context registers */
    uint32_t bar2_ctx_lo;      /* 0x20048C */
    uint32_t bar2_ctx_hi;      /* 0x200450 */
    uint32_t bar2_bootstage;   /* 0x200454 */
    uint32_t bar2_rti_status;  /* 0x20045C */
    uint32_t bar2_fw_lo;       /* 0x200478 */
    uint32_t bar2_fw_hi;       /* 0x20047C */
    uint32_t bar2_fw_size;     /* 0x200480 */
    bool     rti_sim_enabled;

    uint32_t bar0_rd_count;
    uint32_t bar0_wr_count;

    uint8_t *host_dma;
    uint64_t host_iova_base;
    size_t   host_dma_size;

    /* Converged IPC firmware-side ring table */
    mock_bt_comp_ring_sim_t comp_rings[BRCM_BT_N_COMPLETION_RINGS];
    mock_bt_xfer_ring_sim_t xfer_rings[BRCM_BT_N_TRANSFER_RINGS];
    uint32_t create_comp_count;
    uint32_t create_xfer_count;
    uint32_t destroy_comp_count;
    uint32_t destroy_xfer_count;
    uint32_t doorbell_ring_bits_checked;

    uint32_t patchram_writes_seen;
    bool     launched;
    bool     link_down;
} mock_bt_hw_t;

static void *mock_bt_iova_to_host(mock_bt_hw_t *hw, uint64_t iova, size_t len)
{
    if (hw->host_dma == NULL || iova < hw->host_iova_base) {
        return NULL;
    }
    uint64_t off = iova - hw->host_iova_base;
    if (off + len > hw->host_dma_size) {
        return NULL;
    }
    return hw->host_dma + off;
}

static uint8_t *mock_bt_get_ctx(mock_bt_hw_t *hw)
{
    uint64_t ctx_iova = (uint64_t)hw->bar2_ctx_lo | ((uint64_t)hw->bar2_ctx_hi << 32);
    uint8_t *ctx = (uint8_t *)mock_bt_iova_to_host(hw, ctx_iova, BRCM_DMA_GRANULE);
    CHECK(ctx != NULL);
    /* Verify exact 0x68-byte Converged IPC context header (ZERO "BTPC" magic!) */
    CHECK(brcm_get_le16(ctx + 0x00U) == BRCM_BT_IPC_CTX_VERSION);
    CHECK(brcm_get_le16(ctx + 0x02U) == BRCM_BT_IPC_CTX_SIZE);
    CHECK(brcm_get_le32(ctx + 0x04U) == BRCM_BT_IPC_CAP_ENABLED);
    CHECK(brcm_get_le16(ctx + 0x30U) == BRCM_BT_N_COMPLETION_RINGS);
    CHECK(brcm_get_le16(ctx + 0x32U) == BRCM_BT_N_TRANSFER_RINGS);
    return ctx;
}

static uint16_t mock_bt_rstate_get_u16(mock_bt_hw_t *hw, uint8_t *ctx, uint32_t ctx_addr_off, uint16_t idx)
{
    uint64_t base_iova = brcm_get_le64(ctx + ctx_addr_off);
    uint8_t *p = (uint8_t *)mock_bt_iova_to_host(hw, base_iova + ((uint64_t)idx * 2U), 2U);
    CHECK(p != NULL);
    return brcm_get_le16(p);
}

static void mock_bt_rstate_set_u16(mock_bt_hw_t *hw, uint8_t *ctx, uint32_t ctx_addr_off, uint16_t idx, uint16_t val)
{
    uint64_t base_iova = brcm_get_le64(ctx + ctx_addr_off);
    uint8_t *p = (uint8_t *)mock_bt_iova_to_host(hw, base_iova + ((uint64_t)idx * 2U), 2U);
    CHECK(p != NULL);
    brcm_put_le16(p, val);
}

static void mock_bt_push_comp(mock_bt_hw_t *hw,
                              uint16_t      comp_id,
                              uint16_t      src_xfer_id,
                              uint16_t      msg_id,
                              uint8_t       flags,
                              const uint8_t *inline_data,
                              uint32_t      pkt_len)
{
    uint8_t *ctx = mock_bt_get_ctx(hw);
    uint64_t ring_iova = 0ULL;
    uint16_t n_entries = 0U;
    uint16_t payload_sz = 0U;
    uint16_t stride = 0U;

    if (comp_id == BRCM_BT_COMP_RING_ACK_CONTROL) {
        ring_iova  = brcm_get_le64(ctx + 0x34U);
        n_entries  = brcm_get_le16(ctx + 0x46U);
        payload_sz = (uint16_t)ctx[0x53U] * 4U;
        stride     = (uint16_t)(BRCM_BT_COMP_ENTRY_HDR_SIZE + payload_sz);
    } else {
        CHECK(comp_id < BRCM_BT_N_COMPLETION_RINGS && hw->comp_rings[comp_id].created);
        ring_iova  = hw->comp_rings[comp_id].iova;
        n_entries  = hw->comp_rings[comp_id].n_entries;
        payload_sz = hw->comp_rings[comp_id].payload_size;
        stride     = hw->comp_rings[comp_id].stride;
    }

    uint16_t head = mock_bt_rstate_get_u16(hw, ctx, 0x10U, comp_id);
    uint8_t *ring_mem = (uint8_t *)mock_bt_iova_to_host(hw, ring_iova, (size_t)n_entries * stride);
    CHECK(ring_mem != NULL);

    uint8_t *entry = ring_mem + ((size_t)head * (size_t)stride);
    memset(entry, 0, stride);
    entry[0] = flags;
    brcm_put_le16(entry + 2U, src_xfer_id);
    brcm_put_le16(entry + 4U, msg_id);
    brcm_put_le32(entry + 6U, pkt_len);
    if (inline_data != NULL && pkt_len > 0U && pkt_len <= payload_sz) {
        memcpy(entry + BRCM_BT_COMP_ENTRY_HDR_SIZE, inline_data, pkt_len);
    }

    head = (uint16_t)((head + 1U) % n_entries);
    mock_bt_rstate_set_u16(hw, ctx, 0x10U, comp_id, head);
}

/* Deliver a D2H HCI Event, ACL, or SCO packet via Converged IPC (mapped D2H buf or inline footer) */
static void mock_bt_deliver_d2h(mock_bt_hw_t *hw,
                                uint16_t      d2h_xfer_id,
                                const uint8_t *payload,
                                uint16_t      len)
{
    CHECK(d2h_xfer_id < BRCM_BT_N_TRANSFER_RINGS);
    mock_bt_xfer_ring_sim_t *dx = &hw->xfer_rings[d2h_xfer_id];
    CHECK(dx->created);
    uint16_t comp_id = dx->comp_ring_id;

    /* Prefer mapped D2H buffer when pre-posted (realistic ACL_D2H / HCI_D2H DMA path!) */
    if (dx->d2h_count > 0U && len <= dx->d2h_lens[dx->d2h_tail]) {
        uint16_t buf_id   = dx->d2h_ids[dx->d2h_tail];
        uint64_t buf_iova = dx->d2h_iovas[dx->d2h_tail];
        dx->d2h_tail = (uint16_t)((dx->d2h_tail + 1U) % 64U);
        dx->d2h_count--;
        if (len > 0U) {
            uint8_t *dst = (uint8_t *)mock_bt_iova_to_host(hw, buf_iova, len);
            CHECK(dst != NULL);
            memcpy(dst, payload, len);
        }
        mock_bt_push_comp(hw, comp_id, d2h_xfer_id, buf_id,
                          (uint8_t)BRCM_BT_COMP_FLAG_MAPPED, NULL, len);
    } else {
        /* Inline footer delivery on EVENT_HCI_ACL / EVENT_SCO */
        mock_bt_push_comp(hw, comp_id, d2h_xfer_id, BRCM_BT_MSG_ID_INLINE,
                          (uint8_t)BRCM_BT_COMP_FLAG_INLINE, payload, len);
    }
}

static void mock_bt_process_control_ring(mock_bt_hw_t *hw, uint8_t *ctx)
{
    uint64_t ring_iova = brcm_get_le64(ctx + 0x3CU);
    uint16_t n_entries = brcm_get_le16(ctx + 0x44U);
    uint16_t pay_sz    = (uint16_t)ctx[0x51U] * 4U;
    CHECK(pay_sz == BRCM_BT_CONTROL_MSG_SIZE);
    uint16_t stride    = (uint16_t)(BRCM_BT_XFER_ENTRY_HDR_SIZE + pay_sz);

    uint16_t head = mock_bt_rstate_get_u16(hw, ctx, 0x28U, BRCM_BT_XFER_RING_CONTROL);
    uint16_t tail = mock_bt_rstate_get_u16(hw, ctx, 0x18U, BRCM_BT_XFER_RING_CONTROL);
    uint8_t *ring_mem = (uint8_t *)mock_bt_iova_to_host(hw, ring_iova, (size_t)n_entries * stride);
    CHECK(ring_mem != NULL);

    while (tail != head) {
        const uint8_t *entry = ring_mem + ((size_t)tail * (size_t)stride);
        CHECK((entry[0] & BRCM_BT_XFER_FLAG_INLINE) != 0U);
        CHECK(brcm_get_le16(entry + 1U) == BRCM_BT_CONTROL_MSG_SIZE);
        uint16_t msg_id = brcm_get_le16(entry + 12U);
        const uint8_t *msg = entry + BRCM_BT_XFER_ENTRY_HDR_SIZE;
        uint8_t mtype = msg[0];

        if (mtype == BRCM_BT_CTRL_MSG_CREATE_COMP) {
            uint16_t cid = brcm_get_le16(msg + 4U);
            CHECK(cid == brcm_get_le16(msg + 6U) && cid < BRCM_BT_N_COMPLETION_RINGS);
            mock_bt_comp_ring_sim_t *c = &hw->comp_rings[cid];
            c->created      = true;
            c->iova         = brcm_get_le64(msg + 8U);
            c->n_entries    = brcm_get_le16(msg + 16U);
            c->payload_size = (uint16_t)msg[2] * 4U;
            c->stride       = (uint16_t)(BRCM_BT_COMP_ENTRY_HDR_SIZE + c->payload_size);
            hw->create_comp_count++;
        } else if (mtype == BRCM_BT_CTRL_MSG_CREATE_XFER) {
            uint16_t xid = brcm_get_le16(msg + 4U);
            CHECK(xid == brcm_get_le16(msg + 6U) && xid < BRCM_BT_N_TRANSFER_RINGS);
            mock_bt_xfer_ring_sim_t *x = &hw->xfer_rings[xid];
            memset(x, 0, sizeof(*x));
            x->created      = true;
            x->iova         = brcm_get_le64(msg + 8U);
            x->n_entries    = brcm_get_le16(msg + 24U);
            x->comp_ring_id = brcm_get_le16(msg + 26U);
            x->doorbell     = brcm_get_le16(msg + 28U);
            x->flags        = brcm_get_le16(msg + 30U);
            x->payload_size = (uint16_t)msg[2] * 4U;
            x->stride       = (uint16_t)(BRCM_BT_XFER_ENTRY_HDR_SIZE + x->payload_size);
            hw->create_xfer_count++;
        } else if (mtype == BRCM_BT_CTRL_MSG_DESTROY_XFER) {
            uint16_t xid = brcm_get_le16(msg + 2U);
            CHECK(xid < BRCM_BT_N_TRANSFER_RINGS);
            hw->xfer_rings[xid].created = false;
            hw->destroy_xfer_count++;
        } else if (mtype == BRCM_BT_CTRL_MSG_DESTROY_COMP) {
            uint16_t cid = brcm_get_le16(msg + 2U);
            CHECK(cid < BRCM_BT_N_COMPLETION_RINGS);
            hw->comp_rings[cid].created = false;
            hw->destroy_comp_count++;
        } else {
            CHECK(false);
        }

        tail = (uint16_t)((tail + 1U) % n_entries);
        mock_bt_rstate_set_u16(hw, ctx, 0x18U, BRCM_BT_XFER_RING_CONTROL, tail);
        mock_bt_push_comp(hw, BRCM_BT_COMP_RING_ACK_CONTROL,
                          BRCM_BT_XFER_RING_CONTROL, msg_id, 0U, NULL, 0U);
    }
}

static void mock_bt_process_xfer_ring(mock_bt_hw_t *hw, uint8_t *ctx, uint16_t xid)
{
    mock_bt_xfer_ring_sim_t *x = &hw->xfer_rings[xid];
    if (!x->created || x->n_entries < 2U) {
        return;
    }

    uint16_t head = mock_bt_rstate_get_u16(hw, ctx, 0x28U, xid);
    uint16_t tail = mock_bt_rstate_get_u16(hw, ctx, 0x18U, xid);
    if ((x->flags & BRCM_BT_XFER_RING_FLAG_VIRTUAL) != 0U) {
        /* Virtual D2H rings (HCI_D2H, SCO_D2H) have ring_iova == 0 and deliver
         * inline payloads directly on the completion ring; simply advance tail. */
        CHECK(x->iova == 0ULL);
        mock_bt_rstate_set_u16(hw, ctx, 0x18U, xid, head);
        return;
    }
    uint8_t *ring_mem = (uint8_t *)mock_bt_iova_to_host(hw, x->iova, (size_t)x->n_entries * x->stride);
    CHECK(ring_mem != NULL);

    while (tail != head) {
        const uint8_t *entry = ring_mem + ((size_t)tail * (size_t)x->stride);
        uint8_t  flags  = entry[0];
        uint16_t plen   = brcm_get_le16(entry + 1U);
        uint64_t piova  = brcm_get_le64(entry + 4U);
        uint16_t msg_id = brcm_get_le16(entry + 12U);

        /* D2H RX buffer posting rings (HCI_D2H, ACL_D2H, SCO_D2H) */
        if (xid == BRCM_BT_XFER_RING_HCI_D2H ||
            xid == BRCM_BT_XFER_RING_ACL_D2H ||
            xid == BRCM_BT_XFER_RING_SCO_D2H) {
            CHECK((flags & BRCM_BT_XFER_FLAG_MAPPED) != 0U && piova != 0ULL);
            if (x->d2h_count < 64U) {
                x->d2h_ids[x->d2h_head]   = msg_id;
                x->d2h_iovas[x->d2h_head] = piova;
                x->d2h_lens[x->d2h_head]  = plen;
                x->d2h_head = (uint16_t)((x->d2h_head + 1U) % 64U);
                x->d2h_count++;
            }
            tail = (uint16_t)((tail + 1U) % x->n_entries);
            mock_bt_rstate_set_u16(hw, ctx, 0x18U, xid, tail);
            continue;
        }

        const uint8_t *pay = NULL;
        if ((flags & BRCM_BT_XFER_FLAG_INLINE) != 0U) {
            pay = entry + BRCM_BT_XFER_ENTRY_HDR_SIZE;
        } else {
            CHECK((flags & BRCM_BT_XFER_FLAG_MAPPED) != 0U);
            pay = (const uint8_t *)mock_bt_iova_to_host(hw, piova, plen);
            CHECK(pay != NULL);
        }

        if (xid == BRCM_BT_XFER_RING_HCI_H2D) {
            CHECK(plen >= 3U);
            uint16_t opcode = brcm_get_le16(pay);
            if (opcode == BRCM_HCI_OP_BCM_WRITE_RAM) {
                hw->patchram_writes_seen++;
            } else if (opcode == BRCM_HCI_OP_BCM_LAUNCH_RAM) {
                hw->launched = true;
            }
            /* Ack H2D transfer on ACK_HCI_ACL */
            mock_bt_push_comp(hw, x->comp_ring_id, xid, msg_id, 0U, NULL, 0U);

            /* Emit realistic HCI Command Complete (0x0E) on EVENT_HCI_ACL */
            if (opcode == BRCM_HCI_OP_READ_LOCAL_VER) {
                uint8_t evt[14];
                evt[0] = BRCM_HCI_EVT_CMD_COMPLETE;
                evt[1] = 12U;
                evt[2] = 1U;
                brcm_put_le16(evt + 3U, opcode);
                evt[5] = 0U;          /* status OK */
                evt[6] = 0x0CU;       /* HCI Version = Bluetooth 5.3 */
                brcm_put_le16(evt + 7U, 0x00C2U);
                evt[9] = 0x0CU;       /* LMP Version = Bluetooth 5.3 */
                brcm_put_le16(evt + 10U, 0x000FU); /* Broadcom Corp */
                brcm_put_le16(evt + 12U, 0x4387U); /* LMP Subversion */
                mock_bt_deliver_d2h(hw, BRCM_BT_XFER_RING_HCI_D2H, evt, sizeof(evt));
            } else if (opcode == BRCM_HCI_OP_READ_BD_ADDR) {
                uint8_t evt[12];
                evt[0] = BRCM_HCI_EVT_CMD_COMPLETE;
                evt[1] = 10U;
                evt[2] = 1U;
                brcm_put_le16(evt + 3U, opcode);
                evt[5] = 0U;
                evt[6] = 0xC2U; evt[7] = 0x87U; evt[8] = 0x43U;
                evt[9] = 0x77U; evt[10] = 0x98U; evt[11] = 0x14U;
                mock_bt_deliver_d2h(hw, BRCM_BT_XFER_RING_HCI_D2H, evt, sizeof(evt));
            } else {
                uint8_t evt[6];
                evt[0] = BRCM_HCI_EVT_CMD_COMPLETE;
                evt[1] = 4U;
                evt[2] = 1U;
                brcm_put_le16(evt + 3U, opcode);
                evt[5] = 0U;
                mock_bt_deliver_d2h(hw, BRCM_BT_XFER_RING_HCI_D2H, evt, sizeof(evt));
            }
        } else if (xid == BRCM_BT_XFER_RING_ACL_H2D) {
            CHECK(plen >= 4U);
            mock_bt_push_comp(hw, x->comp_ring_id, xid, msg_id, 0U, NULL, 0U);
            mock_bt_deliver_d2h(hw, BRCM_BT_XFER_RING_ACL_D2H, pay, plen);
        } else if (xid == BRCM_BT_XFER_RING_SCO_H2D) {
            CHECK(plen >= 3U);
            mock_bt_push_comp(hw, x->comp_ring_id, xid, msg_id, 0U, NULL, 0U);
            mock_bt_deliver_d2h(hw, BRCM_BT_XFER_RING_SCO_D2H, pay, plen);
        }

        tail = (uint16_t)((tail + 1U) % x->n_entries);
        mock_bt_rstate_set_u16(hw, ctx, 0x18U, xid, tail);
    }
}

static void mock_bt_handle_doorbell(mock_bt_hw_t *hw, uint32_t db)
{
    hw->last_db = db;
    /* Enforce authentic Linux hci_bcm4377.c BAR0_DOORBELL BIT(5) format! */
    CHECK((db & BRCM_BT_BAR0_DOORBELL_RING) != 0U);
    hw->doorbell_ring_bits_checked++;

    uint16_t doorbell = (uint16_t)((db >> BRCM_BT_BAR0_DOORBELL_IDX_SHIFT) & 0xFFU);
    uint8_t *ctx = mock_bt_get_ctx(hw);

    if (doorbell == BRCM_BT_DOORBELL_CONTROL) {
        mock_bt_process_control_ring(hw, ctx);
        return;
    }

    for (uint16_t xid = 1U; xid < BRCM_BT_XFER_RING_ACTIVE_COUNT; xid++) {
        if (hw->xfer_rings[xid].created && hw->xfer_rings[xid].doorbell == doorbell) {
            mock_bt_process_xfer_ring(hw, ctx, xid);
        }
    }
}

static uint32_t mock_bt_bar0_rd32(void *ctx, uint32_t offset)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    hw->bar0_rd_count++;
    /* Real Apple Silicon BCM4387 guardrail: BAR0_WINDOW1 AND SUBSYSTEM_CTRL BIT(16)
     * must be programmed first, and ONLY decoded hci_bcm4377.c BAR0 offsets are permitted! */
    CHECK(hw->bar0_win1 == BRCM_BT_BAR0_WINDOW1_4387);
    CHECK((hw->subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);
    if (hw->link_down) {
        return 0xFFFFFFFFU;
    }
    switch (offset) {
    case BRCM_BT_BAR0_FW_DOORBELL:    return hw->fw_doorbell;
    case BRCM_BT_BAR0_RTI_CONTROL:    return hw->rti_ctrl;
    case BRCM_BT_BAR0_SLEEP_CONTROL:  return hw->sleep_ctrl;
    case BRCM_BT_BAR0_DOORBELL:       return hw->last_db;
    case BRCM_BT_BAR0_HOST_WINDOW_LO: return hw->host_win_lo;
    case BRCM_BT_BAR0_HOST_WINDOW_HI: return hw->host_win_hi;
    case BRCM_BT_BAR0_HOST_WINDOW_SZ: return hw->host_win_sz;
    default:
        fprintf(stderr, "SError SIM: illegal BT BAR0 read at undecoded offset 0x%04X!\n", offset);
        CHECK(false);
        return 0xFFFFFFFFU;
    }
}

static void mock_bt_bar0_wr32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    hw->bar0_wr_count++;
    /* Real Apple Silicon BCM4387 guardrail: BAR0_WINDOW1 AND SUBSYSTEM_CTRL BIT(16)
     * must be programmed first, and ONLY decoded hci_bcm4377.c BAR0 offsets are permitted! */
    CHECK(hw->bar0_win1 == BRCM_BT_BAR0_WINDOW1_4387);
    CHECK((hw->subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);
    CHECK((hw->subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);
    switch (offset) {
    case BRCM_BT_BAR0_FW_DOORBELL:
        hw->fw_doorbell = val;
        if (hw->rti_sim_enabled && hw->bar2_bootstage == 0U && hw->bar2_fw_size > 0U) {
            hw->bar2_bootstage = 2U;
        }
        break;
    case BRCM_BT_BAR0_RTI_CONTROL:
        hw->rti_ctrl = val;
        if (hw->rti_sim_enabled) {
            if (val == 1U && hw->bar2_rti_status == 0U) {
                hw->bar2_rti_status = 1U;
            } else if (val == 2U && hw->bar2_rti_status == 1U &&
                       (hw->bar2_ctx_lo != 0U || hw->bar2_ctx_hi != 0U)) {
                hw->bar2_rti_status = 2U;
            }
        }
        break;
    case BRCM_BT_BAR0_SLEEP_CONTROL:  hw->sleep_ctrl = val; break;
    case BRCM_BT_BAR0_DOORBELL:       mock_bt_handle_doorbell(hw, val); break;
    case BRCM_BT_BAR0_HOST_WINDOW_LO:
        /* Must be 16 MiB aligned window base (0 or aligned DART-bypass aperture base) */
        CHECK((val & 0x00FFFFFFU) == 0U);
        hw->host_win_lo = val;
        break;
    case BRCM_BT_BAR0_HOST_WINDOW_HI:
        hw->host_win_hi = val;
        break;
    case BRCM_BT_BAR0_HOST_WINDOW_SZ: hw->host_win_sz = val; break;
    default:
        fprintf(stderr, "SError SIM: illegal BT BAR0 write at undecoded offset 0x%04X!\n", offset);
        CHECK(false);
        break;
    }
}

static uint32_t mock_bt_cfg_rd32(void *ctx, uint32_t offset)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    if (hw->link_down) {
        return 0xFFFFFFFFU;
    }
    switch (offset) {
    case BRCM_PCI_CFG_VENDOR_DEVICE_ID:     return (uint32_t)hw->vendor_id | ((uint32_t)hw->device_id << 16);
    case BRCM_BT_PCIECFG_BAR0_WINDOW2:      return hw->bar0_win2;
    case BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW1:return hw->bar0_core2_win1;
    case BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW2:return hw->bar0_core2_win2;
    case BRCM_BT_PCIECFG_BAR0_WINDOW1:      return hw->bar0_win1;
    case BRCM_BT_PCIECFG_BAR2_WINDOW:       return hw->bar2_win;
    case BRCM_BT_PCIECFG_SUBSYSTEM_CTRL:    return hw->subsys_ctrl;
    default:                                return 0U;
    }
}

static void mock_bt_cfg_wr32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    switch (offset) {
    case BRCM_BT_PCIECFG_BAR0_WINDOW2:      hw->bar0_win2 = val; break;
    case BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW1:hw->bar0_core2_win1 = val; break;
    case BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW2:hw->bar0_core2_win2 = val; break;
    case BRCM_BT_PCIECFG_BAR0_WINDOW1:      hw->bar0_win1 = val; break;
    case BRCM_BT_PCIECFG_BAR2_WINDOW:       hw->bar2_win = val; break;
    case BRCM_BT_PCIECFG_SUBSYSTEM_CTRL:    hw->subsys_ctrl = val; break;
    default:                                break;
    }
}

static uint32_t mock_bt_bar2_rd32(void *ctx, uint32_t offset)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    if (hw->link_down) {
        return 0xFFFFFFFFU;
    }
    if (hw->device_id == BRCM_PCI_DEV_BCM4388_BT && offset >= BRCM_BT_BAR2_OFFSET_4388) {
        offset -= BRCM_BT_BAR2_OFFSET_4388;
    }
    switch (offset) {
    case BRCM_BT_BAR2_CONTEXT_ADDR_HI: return hw->bar2_ctx_hi;
    case BRCM_BT_BAR2_BOOTSTAGE:       return hw->bar2_bootstage;
    case BRCM_BT_BAR2_RTI_STATUS:      return hw->bar2_rti_status;
    case BRCM_BT_BAR2_FW_LO:           return hw->bar2_fw_lo;
    case BRCM_BT_BAR2_FW_HI:           return hw->bar2_fw_hi;
    case BRCM_BT_BAR2_FW_SIZE:         return hw->bar2_fw_size;
    case BRCM_BT_BAR2_CONTEXT_ADDR_LO: return hw->bar2_ctx_lo;
    default:                           return 0U;
    }
}

static void mock_bt_bar2_wr32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_bt_hw_t *hw = (mock_bt_hw_t *)ctx;
    if (hw->device_id == BRCM_PCI_DEV_BCM4388_BT && offset >= BRCM_BT_BAR2_OFFSET_4388) {
        offset -= BRCM_BT_BAR2_OFFSET_4388;
    }
    switch (offset) {
    case BRCM_BT_BAR2_CONTEXT_ADDR_HI: hw->bar2_ctx_hi = val; break;
    case BRCM_BT_BAR2_BOOTSTAGE:       hw->bar2_bootstage = val; break;
    case BRCM_BT_BAR2_RTI_STATUS:      hw->bar2_rti_status = val; break;
    case BRCM_BT_BAR2_FW_LO:           hw->bar2_fw_lo = val; break;
    case BRCM_BT_BAR2_FW_HI:           hw->bar2_fw_hi = val; break;
    case BRCM_BT_BAR2_FW_SIZE:         hw->bar2_fw_size = val; break;
    case BRCM_BT_BAR2_CONTEXT_ADDR_LO: hw->bar2_ctx_lo = val; break;
    default:                           break;
    }
}

static const brcm_bus_ops_t g_mock_bt_ops = {
    .bar0_read32  = mock_bt_bar0_rd32,
    .bar0_write32 = mock_bt_bar0_wr32,
    .bar2_read32  = mock_bt_bar2_rd32,
    .bar2_write32 = mock_bt_bar2_wr32,
    .cfg_read32   = mock_bt_cfg_rd32,
    .cfg_write32  = mock_bt_cfg_wr32,
    .barrier      = mock_barrier,
    .stall_us     = mock_stall
};

/* ==========================================================================
 * Helper: Allocate 16 KiB DART-Aligned Host Buffer
 * ========================================================================== */

static void *alloc_dart_aligned(size_t bytes)
{
    void *ptr = NULL;
    int rc = posix_memalign(&ptr, BRCM_DMA_GRANULE, bytes);
    CHECK(rc == 0 && ptr != NULL);
    memset(ptr, 0, bytes);
    return ptr;
}

/* ==========================================================================
 * Test 1: Chip Detection (BCM4387 / BCM4388 / BCM4378 / BT) & 16 KiB DART
 * ========================================================================== */

static void test_chip_detect_and_dart_alignment(void)
{
    printf("[TEST 1] BCM4387 / BCM4388 / BCM4378 chip detection, reset & 16 KiB DART...\n");

    const brcm_chip_profile_t *p4387 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN);
    const brcm_chip_profile_t *p4388 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN);
    const brcm_chip_profile_t *p4378 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4378_WLAN);
    const brcm_chip_profile_t *pbt   = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT);
    CHECK(p4387 != NULL && p4387->cpu_type == BRCM_CPU_ARMCR4 && p4387->bar0_min_size == 0x10000U);
    CHECK(p4388 != NULL && p4388->cpu_type == BRCM_CPU_ARMCA7);
    CHECK(p4378 != NULL && p4378->cpu_type == BRCM_CPU_ARMCR4 && p4378->bar0_min_size == 0x8000U);
    CHECK(pbt != NULL && pbt->func == BRCM_FUNC_BT && pbt->bar0_min_size == 0x8000U);
    CHECK(brcm_lookup_pci_device(0x1234U, 0x5678U) == NULL);

    /* Detect BCM4387 C2 & test ARMCR4 halt/boot (MUST stay out of reset + clocked so BAR2 TCM works!) */
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 7U;
    hw.tcm_base           = p4387->tcm_base;
    hw.tcm_size           = p4387->tcm_size;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.enforce_tcm_arm_up = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4387_WLAN, 0x4000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_ERR_INVALID_ARG);
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4387_WLAN, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev.chip_id == BRCM_CHIP_ID_4387 && dev.chip_rev == 7U && dev.cpu_type == BRCM_CPU_ARMCR4);
    CHECK(hw.bar0_win == BRCM_CC_BASE_ADDR);

    CHECK(brcm_chip_reset_for_fw(&dev) == BRCM_OK);
    CHECK((hw.arm_resetctl & BRCM_RESETCTL_RESET) == 0U);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CPUHALT) != 0U);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CLK) != 0U);
    CHECK(brcm_core_is_up(&dev, dev.arm_wrap_base));

    CHECK(brcm_chip_start_fw(&dev, 0xB432F362U) == BRCM_OK);
    CHECK(hw.bar2_resetvec == 0xB432F362U);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CPUHALT) == 0U);
    CHECK(brcm_core_is_up(&dev, dev.arm_wrap_base));

    /* Verify exact live Mac16,13 BCM4388C2 WLAN & BT profiles */
    CHECK(p4388->tcm_base == 0x00200000U && p4388->tcm_size == 0x002E0000U);
    CHECK(p4388->arm_core_base == 0x18020000U && p4388->arm_wrap_base == 0x18120000U);
    CHECK(p4388->pcie2_core_base == 0x18001000U && p4388->pcie2_wrap_base == 0x18101000U);
    const brcm_chip_profile_t *pbt4388 = brcm_lookup_pci_device(0x14E4U, BRCM_PCI_DEV_BCM4388_BT);
    CHECK(pbt4388 != NULL && strcmp(pbt4388->fw_prefix, "brcmbt4388c2-apple") == 0);

    /* Detect BCM4388 & test ARMCA7 halt/boot (0x00000000 is ROM on 4388 -> MUST NOT write BAR2+0!) */
    hw.chip_id                 = BRCM_CHIP_ID_4388;
    hw.chip_rev                = 2U;
    hw.tcm_base                = p4388->tcm_base;
    hw.tcm_size                = p4388->tcm_size;
    hw.arm_resetctl            = 0U;
    hw.arm_ioctrl              = 0U;
    hw.bar2_resetvec           = 0U;
    hw.reject_bar2_zero_writes = true;
    hw.tcm                     = (uint8_t *)realloc(hw.tcm, hw.tcm_size);
    CHECK(hw.tcm != NULL);
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4388_WLAN, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev.chip_id == BRCM_CHIP_ID_4388 && dev.cpu_type == BRCM_CPU_ARMCA7 && dev.skip_reset_vector);
    CHECK(brcm_chip_reset_for_fw(&dev) == BRCM_OK);
    CHECK((hw.arm_resetctl & BRCM_RESETCTL_RESET) == 0U);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CPUHALT) != 0U);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CLK) != 0U);
    CHECK(brcm_chip_start_fw(&dev, 0xB610F361U) == BRCM_OK);
    CHECK(hw.bar2_resetvec == 0U);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CPUHALT) == 0U);
    CHECK(brcm_core_is_up(&dev, dev.arm_wrap_base));
    hw.reject_bar2_zero_writes = false;

    /* Detect BCM4378 B1 & test ARMCR4 halt/boot */
    hw.chip_id  = BRCM_CHIP_ID_4378;
    hw.chip_rev = 3U;
    hw.tcm_base = p4378->tcm_base;
    hw.tcm_size = p4378->tcm_size;
    hw.arm_resetctl = 0U;
    hw.arm_ioctrl   = 0U;

    CHECK(brcm_device_init(&dev, 0x14E4U, 0x4425U, 0x8000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev.chip_id == BRCM_CHIP_ID_4378 && dev.chip_rev == 3U);

    CHECK(brcm_chip_reset_for_fw(&dev) == BRCM_OK);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CPUHALT) != 0U);
    CHECK((hw.arm_resetctl & BRCM_RESETCTL_RESET) == 0U);

    CHECK(brcm_chip_start_fw(&dev, 0xEA00001EU) == BRCM_OK);
    CHECK(hw.bar2_resetvec == 0xEA00001EU);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CPUHALT) == 0U);
    CHECK(brcm_core_is_up(&dev, dev.arm_wrap_base));

    free(hw.tcm);

    /* 16 KiB DART DMA pool invariants */
    uint8_t *slab = (uint8_t *)alloc_dart_aligned(64U * 1024U);
    brcm_dma_pool_t pool;

    /* Unaligned IOVA & sub-4KiB vaddr must fail; Windows ARM64 4 KiB-aligned VA
     * paired with 16 KiB DART-aligned IOVA must succeed. */
    CHECK(brcm_dma_pool_init(&pool, slab, MOCK_IOVA_BASE + 4096U, 64U * 1024U) == BRCM_ERR_DMA_ALIGN);
    CHECK(brcm_dma_pool_init(&pool, slab + 64U, MOCK_IOVA_BASE, 64U * 1024U) == BRCM_ERR_DMA_ALIGN);
    CHECK(brcm_dma_pool_init(&pool, slab + 4096U, MOCK_IOVA_BASE, 48U * 1024U) == BRCM_OK);
    CHECK(BRCM_WDI_BAND_ID_6000 == 5U);

    CHECK(brcm_dma_pool_init(&pool, slab, MOCK_IOVA_BASE, 64U * 1024U) == BRCM_OK);
    brcm_dma_buf_t b1, b2, b3;
    CHECK(brcm_dma_pool_alloc(&pool, 17U, &b1) == BRCM_OK);
    CHECK(brcm_dma_is_aligned(b1.iova) && b1.size == BRCM_DMA_GRANULE);
    CHECK(brcm_dma_pool_alloc(&pool, 20000U, &b2) == BRCM_OK);
    CHECK(brcm_dma_is_aligned(b2.iova) && b2.size == 2U * BRCM_DMA_GRANULE);
    CHECK(b2.iova == b1.iova + BRCM_DMA_GRANULE);
    CHECK(brcm_dma_pool_remaining(&pool) == BRCM_DMA_GRANULE);
    CHECK(brcm_dma_pool_alloc(&pool, 16385U, &b3) == BRCM_ERR_NO_SPACE);
    CHECK(brcm_dma_pool_alloc(&pool, 100U, &b3) == BRCM_OK);
    CHECK(brcm_dma_pool_remaining(&pool) == 0U);

    free(slab);
    printf("  [PASS] Chip table, ARMCA7/ARMCR4 reset, and 16 KiB DART pool verified.\n");
}

/* ==========================================================================
 * Test 2: NVRAM Encoder, TRX/Raw FW, CLM/TxCap & Mock TCM Upload Handshake
 * ========================================================================== */

static void test_nvram_and_fw_upload_handshake(void)
{
    printf("[TEST 2] NVRAM encoding, TRX parser, CLM/TxCap & TCM upload handshake...\n");

    static const char sample_nvram[] =
        "# Apple Mac16,5 (M4 Max) BCM4387 C2 NVRAM\r\n"
        "   \r\n"
        "  manfid=0x2d0   # inline comment\r\n"
        "prodid=0x08b2\n"
        "macaddr=a4:83:e7:16:05:44\r\n"
        "ccode=US\n"
        "regrev=0\n"
        "xtalfreq=37400\n"
        "# trailing comment\n";

    uint8_t nv_blob[512];
    size_t nv_len = 0U;
    uint32_t nv_token = 0U;
    CHECK(brcm_nvram_encode(sample_nvram, strlen(sample_nvram),
                            nv_blob, sizeof(nv_blob), &nv_len, &nv_token) == BRCM_OK);
    CHECK((nv_len & 3U) == 0U);
    CHECK(nv_len > 8U);

    uint32_t nwords = 0U;
    CHECK(brcm_nvram_verify_token(nv_blob, nv_len, &nwords) == BRCM_OK);
    CHECK(nwords == (uint32_t)((nv_len - 4U) / 4U));
    CHECK(nv_token == ((((~nwords) & 0xFFFFU) << 16) | (nwords & 0xFFFFU)));

    /* Verify exact null-separated strings & double-NUL end */
    CHECK(strcmp((const char *)nv_blob, "manfid=0x2d0") == 0);
    const char *p = (const char *)nv_blob;
    p += strlen(p) + 1U;
    CHECK(strcmp(p, "prodid=0x08b2") == 0);
    p += strlen(p) + 1U;
    CHECK(strcmp(p, "macaddr=a4:83:e7:16:05:44") == 0);

    /* Corrupted token & malformed NVRAM checks */
    nv_blob[nv_len - 1U] ^= 0xFFU;
    CHECK(brcm_nvram_verify_token(nv_blob, nv_len, NULL) == BRCM_ERR_BAD_FORMAT);
    nv_blob[nv_len - 1U] ^= 0xFFU;

    const char *bad_nv = "broken_line_without_equals\n";
    size_t tmp_len = 0;
    CHECK(brcm_nvram_encode(bad_nv, strlen(bad_nv), nv_blob, sizeof(nv_blob), &tmp_len, NULL)
          == BRCM_ERR_BAD_FORMAT);

    /* Re-encode clean NVRAM */
    CHECK(brcm_nvram_encode(sample_nvram, strlen(sample_nvram),
                            nv_blob, sizeof(nv_blob), &nv_len, &nv_token) == BRCM_OK);

    /* Build synthetic TRX container wrapping a 256-byte ARM firmware payload */
    uint8_t trx_buf[BRCM_TRX_HEADER_SIZE + 256U];
    memset(trx_buf, 0, sizeof(trx_buf));
    brcm_put_le32(trx_buf + 0U, BRCM_TRX_MAGIC);
    brcm_put_le32(trx_buf + 4U, (uint32_t)sizeof(trx_buf));
    brcm_put_le16(trx_buf + 12U, 0x0001U);
    brcm_put_le16(trx_buf + 14U, 0x0002U);
    brcm_put_le32(trx_buf + 16U, BRCM_TRX_HEADER_SIZE);
    brcm_put_le32(trx_buf + BRCM_TRX_HEADER_SIZE, 0xEA00003FU); /* ARM B instruction */
    for (size_t i = 4U; i < 256U; i++) {
        trx_buf[BRCM_TRX_HEADER_SIZE + i] = (uint8_t)(i ^ 0xA5U);
    }

    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(trx_buf, sizeof(trx_buf), &fw_img) == BRCM_OK);
    CHECK(fw_img.had_trx_header);
    CHECK(fw_img.payload_len == 256U);
    CHECK(fw_img.reset_vec_word == 0xEA00003FU);

    /* Validate CLM & TxCap chunking */
    uint8_t clm_raw[3000];
    for (size_t i = 0; i < sizeof(clm_raw); i++) {
        clm_raw[i] = (uint8_t)((i * 7U) & 0xFFU);
    }
    brcm_blob_desc_t clm_desc;
    CHECK(brcm_blob_validate(clm_raw, sizeof(clm_raw), BRCM_DLOAD_TYPE_CLM, &clm_desc) == BRCM_OK);
    CHECK(clm_desc.crc32 != 0U);

    size_t off = 0U;
    uint32_t chunk_cnt = 0U;
    while (off < clm_desc.len) {
        brcm_dload_chunk_t ch;
        uint8_t hdr[BRCM_DLOAD_HDR_SIZE];
        CHECK(brcm_blob_next_chunk(&clm_desc, off, BRCM_DLOAD_MAX_CHUNK_BYTES, &ch, hdr) == BRCM_OK);
        if (chunk_cnt == 0U) {
            CHECK((ch.flag & BRCM_DLOAD_FLAG_BEGIN) != 0U);
        }
        off += ch.data_len;
        if (off == clm_desc.len) {
            CHECK((ch.flag & BRCM_DLOAD_FLAG_END) != 0U);
        }
        chunk_cnt++;
    }
    CHECK(chunk_cnt == 3U);

    /* Full TCM upload & shared-info boot handshake on BCM4387 */
    const brcm_chip_profile_t *p4387 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN);
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id      = BRCM_CHIP_ID_4387;
    hw.chip_rev     = 5U;
    hw.tcm_base     = p4387->tcm_base;
    hw.tcm_size     = p4387->tcm_size;
    hw.tcm          = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.auto_boot_fw = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4387_WLAN, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);

    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 100U, &shared) == BRCM_OK);
    CHECK(hw.seen_fw_first_word == 0xEA00003FU);
    CHECK(hw.seen_nvram_token == nv_token);
    CHECK(shared.version == 7U);
    CHECK(shared.fwid == 0x4387C201U);
    CHECK(shared.max_rxbufpost == 256U);
    CHECK(shared.ring_info.ringmem_ptr == hw.ringmem_tcm_addr);
    CHECK(shared.ring_info.max_flowrings == 256U);

    free(hw.tcm);
    printf("  [PASS] NVRAM encoding, TRX/CLM parsing, TCM upload & shared-info handshake verified.\n");
}

/* ==========================================================================
 * Test 3: MsgBuf Rings, Wrap-Around, IOCTLs, 802.11 Framing, TX/RX & MSI
 * ========================================================================== */

static void test_msgbuf_rings_ioctls_tx_rx(void)
{
    printf("[TEST 3] MsgBuf ring wrap-around, IOCTLs, 802.11 framing, TX/RX & MSI...\n");

    const brcm_chip_profile_t *p4387 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN);
    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id        = BRCM_CHIP_ID_4387;
    hw.chip_rev       = 5U;
    hw.tcm_base       = p4387->tcm_base;
    hw.tcm_size       = p4387->tcm_size;
    hw.tcm            = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma       = dma_slab;
    hw.host_iova_base = MOCK_IOVA_BASE;
    hw.host_dma_size  = dma_bytes;
    hw.auto_boot_fw   = true;
    hw.mock_mac[0] = 0xA4U; hw.mock_mac[1] = 0x83U; hw.mock_mac[2] = 0xE7U;
    hw.mock_mac[3] = 0x16U; hw.mock_mac[4] = 0x05U; hw.mock_mac[5] = 0x44U;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4387_WLAN, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);

    /* Boot mock firmware */
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);

    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    const char *nv_txt = "macaddr=a4:83:e7:16:05:44\nccode=US\n";
    CHECK(brcm_nvram_encode(nv_txt, strlen(nv_txt), nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);

    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);

    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, MOCK_IOVA_BASE, dma_bytes) == BRCM_OK);

    /* Small ring depths (depth=8) to aggressively test wrap-around */
    brcm_msgbuf_config_t cfg = {
        .h2d_ctrl_depth   = 8U,
        .h2d_rxpost_depth = 8U,
        .h2d_txpost_depth = 8U,
        .d2h_ctrl_depth   = 8U,
        .d2h_tx_depth     = 8U,
        .d2h_rx_depth     = 8U
    };
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, &cfg) == BRCM_OK);
    CHECK(hw.mb_int_mask == BRCM_PCIE2_MB_INT_ALL_D2H);
    for (uint32_t i = 0; i < BRCM_RING_COMMON_COUNT; i++) {
        CHECK(brcm_dma_is_aligned(mb.rings[i].dma.iova));
    }
    CHECK(brcm_dma_is_aligned(mb.ioctl_req_dma.iova));
    CHECK(brcm_dma_is_aligned(mb.ioctl_resp_dma.iova));

    /* Test ring full behavior while firmware sim is paused */
    hw.msgbuf_sim_enabled = false;
    uint8_t dummy_item[BRCM_RING_ITEM_H2D_CTRL];
    memset(dummy_item, 0, sizeof(dummy_item));
    for (uint32_t i = 0; i < 7U; i++) {
        CHECK(brcm_ring_push(&mb, BRCM_RING_H2D_CTRL_SUBMIT, dummy_item) == BRCM_OK);
    }
    CHECK(brcm_ring_push(&mb, BRCM_RING_H2D_CTRL_SUBMIT, dummy_item) == BRCM_ERR_RING_FULL);
    /* Reset H2D ctrl ring indices before enabling live firmware sim */
    mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr = 0U;
    mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].r_ptr = 0U;
    mock_tcm_wr16(&hw, hw.h2d_w_idx_tcm_addr, 0U);
    mock_tcm_wr16(&hw, hw.h2d_r_idx_tcm_addr, 0U);

    hw.msgbuf_sim_enabled = true;

    /* 1. Get MAC via IOCTL + verify MSI ack */
    uint16_t tid = 0U;
    CHECK(brcm_msgbuf_cmd_get_mac(&mb, 0U, &tid) == BRCM_OK);
    uint32_t msi = brcm_msgbuf_handle_msi(&mb);
    CHECK((msi & BRCM_PCIE2_MB_INT_D2H0_DB0) != 0U);
    CHECK(brcm_msgbuf_handle_msi(&mb) == 0U); /* Cleared by W1C */

    brcm_ioctl_result_t res;
    uint8_t mac_out[6];
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &res, mac_out, sizeof(mac_out)) == BRCM_OK);
    CHECK(res.trans_id == tid && res.status == 0 && res.resp_len == 6U);
    CHECK(memcmp(mac_out, hw.mock_mac, 6U) == 0);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &res, NULL, 0U) == BRCM_ERR_RING_EMPTY);

    /* 2. 802.11 Scan, Connect, Disconnect + >3x ring wrap-around (24 IOCTLs on depth 8) */
    brcm_scan_params_t scan;
    memset(&scan, 0, sizeof(scan));
    memcpy(scan.ssid, "AppleLab6E", 10U);
    scan.ssid_len       = 10U;
    scan.active_time_ms = 40U;
    scan.nchannels      = 3U;
    scan.channels[0]    = 36U;
    scan.channels[1]    = 149U;
    scan.channels[2]    = 161U;
    CHECK(brcm_msgbuf_cmd_scan(&mb, 0U, &scan, &tid) == BRCM_OK);
    CHECK(hw.last_ioctl_cmd == BRCM_WLC_SET_VAR);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &res, NULL, 0U) == BRCM_OK);
    CHECK(res.trans_id == tid && res.status == 0);

    brcm_connect_params_t conn;
    memset(&conn, 0, sizeof(conn));
    memcpy(conn.ssid, "AppleLab6E", 10U);
    conn.ssid_len  = 10U;
    conn.auth_type = 2U; /* WPA3-SAE */
    CHECK(brcm_msgbuf_cmd_connect(&mb, &conn, &tid) == BRCM_OK);
    CHECK(hw.last_ioctl_cmd == BRCM_WLC_SET_SSID);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &res, NULL, 0U) == BRCM_OK);
    CHECK(res.trans_id == tid);

    CHECK(brcm_msgbuf_cmd_disconnect(&mb, 0U, &tid) == BRCM_OK);
    CHECK(hw.last_ioctl_cmd == BRCM_WLC_DISASSOC);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &res, NULL, 0U) == BRCM_OK);
    CHECK(res.trans_id == tid);

    for (uint32_t iter = 0; iter < 24U; iter++) {
        uint8_t p[4];
        brcm_put_le32(p, iter);
        uint32_t rid = 0U;
        CHECK(brcm_msgbuf_ioctl_submit(&mb, 0U, BRCM_WLC_UP, true, p, sizeof(p), &tid, &rid) == BRCM_OK);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &res, NULL, 0U) == BRCM_OK);
        CHECK(res.trans_id == tid && res.req_id == rid && res.status == 0);
    }

    /* 3. Ethernet <-> 802.11 Data + LLC/SNAP framing round-trip */
    uint8_t eth_in[64];
    uint8_t bssid[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    for (size_t i = 0; i < sizeof(eth_in); i++) {
        eth_in[i] = (uint8_t)(i + 1U);
    }
    eth_in[12] = 0x08U;
    eth_in[13] = 0x00U; /* IPv4 */

    uint8_t dot11[128];
    size_t dot11_len = 0U;
    CHECK(brcm_eth_to_dot11(eth_in, sizeof(eth_in), bssid, 42U,
                            dot11, sizeof(dot11), &dot11_len) == BRCM_OK);
    CHECK(dot11_len == (BRCM_MSGBUF_DOT11_HDR_LEN + BRCM_MSGBUF_LLC_SNAP_LEN +
                        sizeof(eth_in) - BRCM_MSGBUF_ETH_HDR_LEN));

    uint8_t eth_out[64];
    size_t eth_out_len = 0U;
    CHECK(brcm_dot11_to_eth(dot11, dot11_len, eth_out, sizeof(eth_out), &eth_out_len) == BRCM_OK);
    CHECK(eth_out_len == sizeof(eth_in));
    CHECK(memcmp(eth_in, eth_out, sizeof(eth_in)) == 0);

    /* 4. TX + RX data flow across > 3x ring wrap-around (25 frames on depth 8) */
    for (uint32_t pkt = 1U; pkt <= 25U; pkt++) {
        uint32_t rx_id = 1000U + pkt;
        uint32_t tx_id = 2000U + pkt;
        CHECK(brcm_msgbuf_post_rx_buf(&mb, rx_id, MOCK_IOVA_BASE + 0x40000ULL, 2048U) == BRCM_OK);
        CHECK(brcm_msgbuf_tx_submit(&mb, 0U, tx_id, 3U, eth_in,
                                    MOCK_IOVA_BASE + 0x50000ULL, (uint16_t)sizeof(eth_in)) == BRCM_OK);

        msi = brcm_msgbuf_handle_msi(&mb);
        CHECK(msi != 0U);

        brcm_tx_completion_t txc;
        CHECK(brcm_msgbuf_tx_reap(&mb, &txc) == BRCM_OK);
        CHECK(txc.pktid == tx_id && txc.status == 0U && txc.flow_id == 3U);

        brcm_rx_completion_t rxc;
        CHECK(brcm_msgbuf_rx_reap(&mb, &rxc) == BRCM_OK);
        CHECK(rxc.pktid == rx_id && rxc.data_len == sizeof(eth_in));
    }

    CHECK(mb.doorbell_count > 50U);

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] MsgBuf ring wrap-around, IOCTLs, 802.11 framing, TX/RX & MSI verified.\n");
}

/* ==========================================================================
 * Test 4: Bluetooth PCIe (14e4:5f72) HCI Reset, PatchRAM & ACL/SCO Loopback
 * ========================================================================== */

static void test_bluetooth_pcie_hci_and_patchram(void)
{
    printf("[TEST 4] Bluetooth PCIe HCI Reset, PatchRAM state machine & ACL/SCO...\n");

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_bt_hw_t bthw;
    memset(&bthw, 0, sizeof(bthw));
    bthw.vendor_id      = BRCM_PCI_VENDOR_ID;
    bthw.device_id      = BRCM_PCI_DEV_BCM4387_BT;
    bthw.subsys_ctrl    = BRCM_BT_SUBSYSTEM_CTRL_BIT19 | 0x1U;
    bthw.host_dma       = dma_slab;
    bthw.host_iova_base = MOCK_IOVA_BASE;
    bthw.host_dma_size  = dma_bytes;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                           BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                           &g_mock_bt_ops, &bthw) == BRCM_OK);
    CHECK(dev.profile->func == BRCM_FUNC_BT);
    /* Verify ZERO BAR0 reads/writes during brcm_device_init() and exact hci_bcm4377.c windows */
    CHECK(bthw.bar0_rd_count == 0U && bthw.bar0_wr_count == 0U);
    CHECK(bthw.bar0_win1 == BRCM_BT_BAR0_WINDOW1_4387);
    CHECK(bthw.bar0_win2 == BRCM_BT_BAR0_WINDOW2_4387);
    CHECK(bthw.bar0_core2_win1 == BRCM_BT_BAR0_CORE2_WINDOW1_DEFAULT);
    CHECK(bthw.bar0_core2_win2 == BRCM_BT_BAR0_CORE2_WINDOW2_4387);
    CHECK(bthw.bar2_win == BRCM_BT_BAR2_WINDOW_DEFAULT);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT19) == 0U);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);

    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, MOCK_IOVA_BASE, dma_bytes) == BRCM_OK);

    brcm_bt_config_t cfg = {
        .control_depth = 8U,
        .hci_depth     = 8U,
        .acl_depth     = 8U,
        .sco_depth     = 8U,
        .enable_sco    = true
    };
    brcm_bt_pcie_t bt;
    CHECK(brcm_bt_init(&bt, &dev, &pool, &cfg) == BRCM_OK);
    CHECK(brcm_dma_is_aligned(bt.ctx_dma.iova));
    for (uint32_t i = 0; i < BRCM_BT_XFER_RING_ACTIVE_COUNT; i++) {
        CHECK(brcm_dma_is_aligned(bt.xfer_rings[i].dma.iova));
    }
    for (uint32_t i = 0; i < BRCM_BT_COMP_RING_ACTIVE_COUNT; i++) {
        CHECK(brcm_dma_is_aligned(bt.comp_rings[i].dma.iova));
    }
    /* Verify ZERO premature BAR0_SLEEP_CONTROL (0x150) writes during brcm_bt_init()! */
    CHECK(bthw.sleep_ctrl == 0U);
    {
        uint64_t expected_win = bt.ctx_dma.iova & ~0xFFFFFFFFULL;
        CHECK(bthw.host_win_lo == (uint32_t)(expected_win & 0xFFFFFFFFULL));
        CHECK(bthw.host_win_hi == (uint32_t)(expected_win >> 32));
        CHECK(bthw.host_win_sz == BRCM_BT_DMA_MASK);
    }

    /* Setup Converged IPC rings via Control Ring CREATE_COMP / CREATE_XFER */
    CHECK(brcm_bt_setup_rings(&bt, 100U) == BRCM_OK);
    CHECK(bt.rings_ready && bthw.create_comp_count == 4U && bthw.create_xfer_count == 6U);

    /* 1. HCI Reset handshake (also verify brcm_bt_msi_ack does ZERO BAR0 MMIO!) */
    CHECK(brcm_bt_send_hci_reset(&bt) == BRCM_OK);
    CHECK(bt.state == BRCM_BT_STATE_RESET_SENT);
    {
        uint32_t rd_before = bthw.bar0_rd_count;
        uint32_t wr_before = bthw.bar0_wr_count;
        CHECK((brcm_bt_msi_ack(&bt) & BRCM_BT_MSI_EVT_PENDING) != 0U);
        CHECK(brcm_bt_msi_ack(&bt) == 0U);
        CHECK(bthw.bar0_rd_count == rd_before && bthw.bar0_wr_count == wr_before);
    }

    brcm_hci_event_t evt;
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK);
    CHECK(evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE && evt.cmd_opcode == BRCM_HCI_OP_RESET);
    CHECK(bt.state == BRCM_BT_STATE_READY);

    /* 2. Synthetic Broadcom .hcd PatchRAM image: 3x WRITE_RAM + 1x LAUNCH_RAM */
    uint8_t hcd[128];
    size_t hcd_pos = 0U;
    for (uint32_t rec = 0; rec < 3U; rec++) {
        brcm_put_le16(hcd + hcd_pos, BRCM_HCI_OP_BCM_WRITE_RAM);
        hcd[hcd_pos + 2U] = 8U; /* 4-byte addr + 4-byte patch data */
        brcm_put_le32(hcd + hcd_pos + 3U, 0x00210000U + rec * 4U);
        brcm_put_le32(hcd + hcd_pos + 7U, 0xD15EA5E0U + rec);
        hcd_pos += 11U;
    }
    brcm_put_le16(hcd + hcd_pos, BRCM_HCI_OP_BCM_LAUNCH_RAM);
    hcd[hcd_pos + 2U] = 4U;
    brcm_put_le32(hcd + hcd_pos + 3U, 0x00210000U);
    hcd_pos += 7U;

    CHECK(brcm_bt_patchram_begin(&bt, hcd, hcd_pos) == BRCM_OK);
    CHECK(bt.state == BRCM_BT_STATE_MINIDRV_SENT);

    uint32_t steps = 0U;
    while (bt.state != BRCM_BT_STATE_READY && steps < 16U) {
        CHECK((brcm_bt_msi_ack(&bt) & BRCM_BT_MSI_EVT_PENDING) != 0U);
        CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK);
        steps++;
    }
    CHECK(bt.state == BRCM_BT_STATE_READY);
    CHECK(bthw.patchram_writes_seen == 3U);
    CHECK(bthw.launched);
    CHECK(bt.hcd_cmds_sent == 4U);

    /* 3. ACL TX/RX loopback across > 2x ring wrap-around (20 packets on depth 8) */
    for (uint32_t i = 0; i < 20U; i++) {
        uint8_t tx_pay[32];
        for (size_t b = 0; b < sizeof(tx_pay); b++) {
            tx_pay[b] = (uint8_t)((i * 13U + b) & 0xFFU);
        }
        uint16_t hflags = (uint16_t)(0x2000U | (i + 1U)); /* PB=2, handle=i+1 */
        CHECK(brcm_bt_acl_tx(&bt, hflags, tx_pay, (uint16_t)sizeof(tx_pay)) == BRCM_OK);
        CHECK((brcm_bt_msi_ack(&bt) & BRCM_BT_MSI_ACL_RX_PENDING) != 0U);

        uint16_t rx_hflags = 0U;
        uint16_t rx_len = 0U;
        uint8_t  rx_pay[64];
        CHECK(brcm_bt_acl_rx(&bt, &rx_hflags, rx_pay, (uint16_t)sizeof(rx_pay), &rx_len) == BRCM_OK);
        CHECK(rx_hflags == hflags && rx_len == sizeof(tx_pay));
        CHECK(memcmp(tx_pay, rx_pay, sizeof(tx_pay)) == 0);
    }
    uint16_t tmp_h = 0, tmp_l = 0;
    uint8_t tmp_b[8];
    CHECK(brcm_bt_acl_rx(&bt, &tmp_h, tmp_b, sizeof(tmp_b), &tmp_l) == BRCM_ERR_RING_EMPTY);

    /* 4. SCO TX/RX audio loopback across ring wrap-around (12 packets on depth 8) */
    for (uint32_t i = 0; i < 12U; i++) {
        uint8_t sco_tx[24];
        for (size_t b = 0; b < sizeof(sco_tx); b++) {
            sco_tx[b] = (uint8_t)(0x80U ^ (i + b));
        }
        uint16_t sh = (uint16_t)(0x0040U + i);
        CHECK(brcm_bt_sco_tx(&bt, sh, sco_tx, (uint8_t)sizeof(sco_tx)) == BRCM_OK);
        CHECK((brcm_bt_msi_ack(&bt) & BRCM_BT_MSI_SCO_RX_PENDING) != 0U);

        uint16_t rx_sh = 0U;
        uint8_t  rx_sl = 0U;
        uint8_t  sco_rx[32];
        CHECK(brcm_bt_sco_rx(&bt, &rx_sh, sco_rx, (uint8_t)sizeof(sco_rx), &rx_sl) == BRCM_OK);
        CHECK(rx_sh == sh && rx_sl == sizeof(sco_tx));
        CHECK(memcmp(sco_tx, sco_rx, sizeof(sco_tx)) == 0);
    }

    free(dma_slab);
    printf("  [PASS] Bluetooth PCIe HCI Reset, PatchRAM download & ACL/SCO loopback verified.\n");
}

/* ==========================================================================
 * Test 5: 64-Bit DMA Above 32 GiB (0x880000000+) & Above 1 TB (0x10000000000+)
 * ========================================================================== */

static void test_64bit_dma_above_32gib_and_1tb(void)
{
    printf("[TEST 5] 64-bit DMA rings (>32 GiB & >1 TB) for WLAN MsgBuf, FlowRings & BT...\n");

    const uint64_t high_bases[2] = {
        0x0000000880000000ULL, /* 34 GiB: Apple Silicon M2/M4 RAM base */
        0x0000010000000000ULL  /* 1 TB: high 64-bit physical address */
    };

    const brcm_chip_profile_t *p4388 =
        brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN);
    CHECK(p4388 != NULL && p4388->chip_id == BRCM_CHIP_ID_4388);

    for (size_t b = 0; b < 2U; b++) {
        uint64_t iova_base = high_bases[b];
        const size_t dma_bytes = 512U * 1024U;
        uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

        /* Reject IOVA 0 & wraparound */
        brcm_dma_pool_t bad_pool;
        CHECK(brcm_dma_pool_init(&bad_pool, dma_slab, 0ULL, dma_bytes) == BRCM_ERR_INVALID_ARG);
        CHECK(brcm_dma_pool_init(&bad_pool, dma_slab, 0xFFFFFFFFFFFF0000ULL, dma_bytes)
              == BRCM_ERR_INVALID_ARG);

        mock_wlan_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        hw.chip_id        = BRCM_CHIP_ID_4388;
        hw.chip_rev       = 2U;
        hw.tcm_base       = p4388->tcm_base;
        hw.tcm_size       = p4388->tcm_size;
        hw.tcm            = (uint8_t *)calloc(1U, hw.tcm_size);
        hw.host_dma       = dma_slab;
        hw.host_iova_base = iova_base;
        hw.host_dma_size  = dma_bytes;
        hw.auto_boot_fw   = true;
        CHECK(hw.tcm != NULL);

        brcm_device_t dev;
        CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN,
                               0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);

        uint8_t raw_fw[64];
        memset(raw_fw, 0x55, sizeof(raw_fw));
        brcm_put_le32(raw_fw, 0xEA000008U);
        brcm_fw_image_t fw_img;
        CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);

        uint8_t nv_blob[128];
        size_t nv_len = 0U;
        const char *nv_txt = "macaddr=a4:83:e7:16:05:88\nccode=US\n";
        CHECK(brcm_nvram_encode(nv_txt, strlen(nv_txt), nv_blob, sizeof(nv_blob), &nv_len, NULL)
              == BRCM_OK);

        brcm_pcie_shared_info_t shared;
        CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);

        brcm_dma_pool_t pool;
        CHECK(brcm_dma_pool_init(&pool, dma_slab, iova_base, dma_bytes) == BRCM_OK);

        brcm_msgbuf_config_t cfg = { 8U, 8U, 8U, 8U, 8U, 8U };
        brcm_msgbuf_t mb;
        CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, &cfg) == BRCM_OK);
        hw.msgbuf_sim_enabled = true;

        /* Verify EVERY ring descriptor in TCM retains exact upper 32 bits */
        for (uint32_t i = 0; i < BRCM_RING_COMMON_COUNT; i++) {
            CHECK(mb.rings[i].dma.iova >= iova_base);
            CHECK((mb.rings[i].dma.iova >> 32) == (iova_base >> 32));
        }

        /* Create a 64-bit FlowRing and verify upper 32 bits in H2D_CTRL_SUBMIT */
        uint8_t da[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
        uint8_t sa[6] = {0xA4, 0x83, 0xE7, 0x16, 0x05, 0x88};
        uint16_t flow_id = 0U;
        CHECK(brcm_msgbuf_flowring_create(&mb, &pool, 0U, da, sa, 0U, 64U, &flow_id) == BRCM_OK);
        CHECK(flow_id == BRCM_MSGBUF_FLOWRING_ID_BASE);
        CHECK(hw.flowring_create_count == 1U);
        CHECK(hw.last_flowring_iova >= iova_base);
        CHECK((hw.last_flowring_iova >> 32) == (iova_base >> 32));

        /* Post RX + TX with >32 GiB / >1 TB data IOVAs using batched nobell + single doorbell */
        uint8_t eth[64];
        memset(eth, 0xAA, sizeof(eth));
        uint64_t rx_iova = iova_base + 0x40000ULL;
        uint64_t tx_iova = iova_base + 0x50000ULL;
        CHECK(brcm_msgbuf_post_rx_buf_nobell(&mb, 77U, rx_iova, 2048U) == BRCM_OK);
        CHECK(brcm_msgbuf_tx_submit_nobell(&mb, 0U, 88U, flow_id, eth, tx_iova, 64U) == BRCM_OK);
        CHECK(brcm_msgbuf_ring_doorbell(&mb, 1U) == BRCM_OK);
        CHECK(hw.last_rx_iova == rx_iova);
        CHECK(hw.last_tx_iova == (tx_iova + BRCM_MSGBUF_ETH_HDR_LEN));

        brcm_tx_completion_t txc;
        brcm_rx_completion_t rxc;
        CHECK(brcm_msgbuf_tx_reap(&mb, &txc) == BRCM_OK && txc.pktid == 88U && txc.flow_id == flow_id);
        CHECK(brcm_msgbuf_rx_reap(&mb, &rxc) == BRCM_OK && rxc.pktid == 77U);

        CHECK(brcm_msgbuf_flowring_delete(&mb, flow_id) == BRCM_OK);
        CHECK(brcm_msgbuf_quiesce(&mb) == BRCM_OK);
        CHECK(hw.mb_int_mask == 0U);

        /* Verify Bluetooth PCIe IPC context & rings at high 64-bit IOVA too */
        mock_bt_hw_t bthw;
        memset(&bthw, 0, sizeof(bthw));
        bthw.vendor_id      = BRCM_PCI_VENDOR_ID;
        bthw.device_id      = BRCM_PCI_DEV_BCM4388_BT;
        bthw.host_dma       = dma_slab;
        bthw.host_iova_base = iova_base;
        bthw.host_dma_size  = dma_bytes;

        brcm_device_t btdev;
        CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_BT,
                               BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                               &g_mock_bt_ops, &bthw) == BRCM_OK);
        brcm_dma_pool_t btpool;
        CHECK(brcm_dma_pool_init(&btpool, dma_slab, iova_base, dma_bytes) == BRCM_OK);
        brcm_bt_config_t btcfg = { 8U, 8U, 8U, 8U, true, 0U };
        brcm_bt_pcie_t bt;
        CHECK(brcm_bt_init(&bt, &btdev, &btpool, &btcfg) == BRCM_OK);
        {
            uint64_t expected_win = iova_base & ~0xFFFFFFFFULL;
            CHECK(bthw.host_win_lo == (uint32_t)(expected_win & 0xFFFFFFFFULL) &&
                  bthw.host_win_hi == (uint32_t)(expected_win >> 32) &&
                  bthw.host_win_sz == BRCM_BT_DMA_MASK);
        }
        /* Context address must NOT be written to BAR2 before BootROM/setup_rings */
        CHECK(bthw.bar2_ctx_hi == 0U);
        CHECK(bthw.sleep_ctrl == 0U);
        CHECK(brcm_bt_setup_rings(&bt, 100U) == BRCM_OK);
        CHECK(bthw.bar2_ctx_hi == (uint32_t)(iova_base >> 32));
        CHECK(brcm_bt_set_coex_mode(&bt, 1U, 0x0FU) == BRCM_OK);
        brcm_hci_event_t evt;
        CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK &&
              evt.cmd_opcode == BRCM_HCI_OP_BCM_SET_COEX);
        bt.state = BRCM_BT_STATE_READY;
        CHECK(brcm_bt_shutdown(&bt) == BRCM_OK);
        CHECK(bthw.destroy_xfer_count == 6U && bthw.destroy_comp_count == 4U);
        CHECK(bthw.sleep_ctrl == BRCM_BT_SLEEP_QUIESCE &&
              bthw.host_win_sz == 0U && bthw.host_win_lo == 0U && bthw.host_win_hi == 0U);

        free(hw.tcm);
        free(dma_slab);
    }

    printf("  [PASS] 64-bit DMA verified at 34 GiB (0x880000000) & 1 TB (0x10000000000) with 0 truncation.\n");
}

/* ==========================================================================
 * Test 6: All 6 PCIe IDs, Missing-FW Graceful Handling, Wi-Fi 6E & PCIe FLR
 * ========================================================================== */

static void test_missing_fw_graceful_wifi6e_flr_and_pci_ids(void)
{
    printf("[TEST 6] PCIe ID table, missing-FW graceful fallback, Wi-Fi 6E HE/160MHz & FLR...\n");

    /* 1. Verify exact Apple Silicon Broadcom PCIe ID -> Chip mapping */
    const brcm_chip_profile_t *w4378 = brcm_lookup_pci_device(0x14E4U, 0x4425U);
    const brcm_chip_profile_t *w4387 = brcm_lookup_pci_device(0x14E4U, 0x4433U);
    const brcm_chip_profile_t *w4388 = brcm_lookup_pci_device(0x14E4U, 0x4434U);
    const brcm_chip_profile_t *b4378 = brcm_lookup_pci_device(0x14E4U, 0x5F69U);
    const brcm_chip_profile_t *b4387 = brcm_lookup_pci_device(0x14E4U, 0x5F71U);
    const brcm_chip_profile_t *b4388 = brcm_lookup_pci_device(0x14E4U, 0x5F72U);

    CHECK(w4378 != NULL && w4378->chip_id == BRCM_CHIP_ID_4378 && w4378->cpu_type == BRCM_CPU_ARMCR4);
    CHECK(w4387 != NULL && w4387->chip_id == BRCM_CHIP_ID_4387 && w4387->cpu_type == BRCM_CPU_ARMCR4);
    CHECK(w4388 != NULL && w4388->chip_id == BRCM_CHIP_ID_4388 && w4388->cpu_type == BRCM_CPU_ARMCA7);
    CHECK(b4378 != NULL && b4378->chip_id == BRCM_CHIP_ID_4378 && b4378->func == BRCM_FUNC_BT);
    CHECK(b4387 != NULL && b4387->chip_id == BRCM_CHIP_ID_4387 && b4387->func == BRCM_FUNC_BT);
    CHECK(b4388 != NULL && b4388->chip_id == BRCM_CHIP_ID_4388 && b4388->func == BRCM_FUNC_BT);

    /* 2. Graceful missing-firmware & missing-NVRAM staging (NEVER crashes!) */
    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id        = BRCM_CHIP_ID_4387;
    hw.chip_rev       = 5U;
    hw.tcm_base       = w4387->tcm_base;
    hw.tcm_size       = w4387->tcm_size;
    hw.tcm            = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma       = dma_slab;
    hw.host_iova_base = 0x0000000880000000ULL;
    hw.host_dma_size  = dma_bytes;
    hw.auto_boot_fw   = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, 0x4433U, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);

    brcm_pcie_shared_info_t shared;
    brcm_fw_boot_diag_t diag;
    brcm_fw_bundle_t bundle;
    memset(&bundle, 0, sizeof(bundle));
    uint8_t nv_scratch[256];
    bundle.nvram_scratch     = nv_scratch;
    bundle.nvram_scratch_cap = sizeof(nv_scratch);

    /* Missing firmware blob -> clean BRCM_ERR_FW_MISSING + BRCM_FW_STATE_MISSING_FW */
    CHECK(brcm_fw_stage_and_boot(&dev, &bundle, 50U, &shared, &diag) == BRCM_ERR_FW_MISSING);
    CHECK(diag.state == BRCM_FW_STATE_MISSING_FW);

    /* Firmware present, NVRAM missing -> clean BRCM_ERR_NVRAM_MISSING */
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000010U);
    bundle.fw_data = raw_fw;
    bundle.fw_len  = sizeof(raw_fw);
    CHECK(brcm_fw_stage_and_boot(&dev, &bundle, 50U, &shared, &diag) == BRCM_ERR_NVRAM_MISSING);
    CHECK(diag.state == BRCM_FW_STATE_MISSING_NVRAM);

    /* Firmware + NVRAM + CLM + TxCap staged -> BRCM_FW_STATE_READY */
    const char *nv_txt = "macaddr=a4:83:e7:14:02:87\nccode=US\n";
    uint8_t clm_blob[2000];
    uint8_t txcap_blob[512];
    memset(clm_blob, 0x3C, sizeof(clm_blob));
    memset(txcap_blob, 0x5A, sizeof(txcap_blob));
    bundle.nvram_txt     = nv_txt;
    bundle.nvram_txt_len = strlen(nv_txt);
    bundle.clm_data      = clm_blob;
    bundle.clm_len       = sizeof(clm_blob);
    bundle.txcap_data    = txcap_blob;
    bundle.txcap_len     = sizeof(txcap_blob);

    CHECK(brcm_fw_stage_and_boot(&dev, &bundle, 50U, &shared, &diag) == BRCM_OK);
    CHECK(diag.state == BRCM_FW_STATE_READY && diag.has_clm && diag.has_txcap);

    /* 3. Wi-Fi 6 / 6E HE + 80/160 MHz + AMPDU + CLM/TxCap download over MsgBuf */
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_config_t cfg = { 16U, 16U, 16U, 16U, 16U, 16U };
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, &cfg) == BRCM_OK);
    hw.msgbuf_sim_enabled = true;

    brcm_wifi6e_caps_t w6 = {
        .enable_he      = true,
        .bw_cap_5g      = BRCM_BW_CAP_ALL_160MHZ,
        .bw_cap_6g      = BRCM_BW_CAP_ALL_160MHZ,
        .ampdu_enable   = true,
        .ampdu_ba_wsize = 64U,
        .amsdu_enable   = true
    };
    uint32_t cmds_sent = 0U;
    CHECK(brcm_msgbuf_cmd_configure_wifi6e(&mb, 0U, &w6, &cmds_sent) == BRCM_OK);
    CHECK(cmds_sent == 6U);
    for (uint32_t i = 0; i < cmds_sent; i++) {
        brcm_ioctl_result_t res;
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &res, NULL, 0U) == BRCM_OK);
        CHECK(res.status == 0);
    }

    /* Stream CLM blob chunks over MsgBuf */
    size_t off = 0U;
    uint32_t clm_chunks = 0U;
    while (off < diag.clm_desc.len) {
        size_t next_off = 0U;
        uint16_t tid = 0U;
        CHECK(brcm_msgbuf_cmd_download_blob_chunk(&mb, 0U, &diag.clm_desc, off,
                                                  BRCM_DLOAD_MAX_CHUNK_BYTES,
                                                  &next_off, &tid) == BRCM_OK);
        brcm_ioctl_result_t res;
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &res, NULL, 0U) == BRCM_OK);
        CHECK(res.trans_id == tid && res.status == 0);
        off = next_off;
        clm_chunks++;
    }
    CHECK(clm_chunks == 2U);

    /* 4. PCIe FLR & D3hot -> D0 power state transitions */
    CHECK(brcm_pcie_flr(&dev) == BRCM_OK);
    CHECK(hw.flr_count == 1U);
    CHECK(dev.cur_bar0_win == 0xFFFFFFFFU);
    CHECK(brcm_pcie_set_power_state(&dev, 3U) == BRCM_OK);
    CHECK(hw.pm_state == 3U);
    CHECK(brcm_pcie_set_power_state(&dev, 0U) == BRCM_OK);
    CHECK(hw.pm_state == 0U);

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] All 6 PCIe IDs, missing-FW graceful handling, Wi-Fi 6E & PCIe FLR verified.\n");
}

/* ==========================================================================
 * Test 7: Red-Team Negative & Fuzz Tests (Link-Down, Corrupted DMA Indices,
 *         Truncated/Mismatched/Poisoned HCI Packets, Malformed TRX/NVRAM)
 * ========================================================================== */

static void test_redteam_negative_and_fuzz(void)
{
    printf("[TEST 7] Red-team negative/fuzz: PCIe link-down, corrupt DMA indices & HCI parser...\n");

    const brcm_chip_profile_t *p4387 =
        brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN);
    CHECK(p4387 != NULL);

    /* 1. PCIe link-down (0xFFFFFFFF) fault handling on WLAN & BT init, reset, FLR, PM, MSI */
    {
        const size_t dma_bytes = 512U * 1024U;
        uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
        mock_wlan_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        hw.chip_id        = BRCM_CHIP_ID_4387;
        hw.chip_rev       = 5U;
        hw.tcm_base       = p4387->tcm_base;
        hw.tcm_size       = p4387->tcm_size;
        hw.tcm            = (uint8_t *)calloc(1U, hw.tcm_size);
        hw.host_dma       = dma_slab;
        hw.host_iova_base = 0x0000000880000000ULL;
        hw.host_dma_size  = dma_bytes;
        hw.auto_boot_fw   = true;
        CHECK(hw.tcm != NULL);

        /* Link down during init -> BRCM_ERR_HW_FAULT */
        hw.link_down = true;
        brcm_device_t dev;
        CHECK(brcm_device_init(&dev, 0x14E4U, 0x4433U, 0x10000U, 0x1000000U,
                               &g_mock_wlan_ops, &hw) == BRCM_ERR_HW_FAULT);
        CHECK(!dev.initialized);

        /* Bring link up, init, then simulate sudden link drop during core disable / FLR / PM */
        hw.link_down = false;
        CHECK(brcm_device_init(&dev, 0x14E4U, 0x4433U, 0x10000U, 0x1000000U,
                               &g_mock_wlan_ops, &hw) == BRCM_OK);

        /* Stuck DEVSTA_TRPND during FLR -> BRCM_ERR_TIMEOUT */
        hw.stuck_trpnd = true;
        CHECK(brcm_pcie_flr(&dev) == BRCM_ERR_TIMEOUT);
        CHECK(hw.flr_count == 0U);
        hw.stuck_trpnd = false;

        /* Sudden link drop during reset, FLR, PM -> BRCM_ERR_HW_FAULT (never false BRCM_OK!) */
        hw.link_down = true;
        CHECK(brcm_core_disable(&dev, dev.profile->arm_wrap_base, BRCM_IOCTRL_CPUHALT)
              == BRCM_ERR_HW_FAULT);
        CHECK(brcm_pcie_flr(&dev) == BRCM_ERR_UNSUPPORTED || brcm_pcie_flr(&dev) == BRCM_ERR_HW_FAULT);
        CHECK(brcm_pcie_set_power_state(&dev, 3U) == BRCM_ERR_UNSUPPORTED ||
              brcm_pcie_set_power_state(&dev, 3U) == BRCM_ERR_HW_FAULT);
        hw.link_down = false;

        /* Corrupted TRX / raw FW images must fail cleanly with BRCM_ERR_BAD_FORMAT */
        brcm_fw_image_t bad_img;
        uint8_t zero_fw[32];
        memset(zero_fw, 0, sizeof(zero_fw));
        CHECK(brcm_fw_parse_image(zero_fw, sizeof(zero_fw), &bad_img) == BRCM_ERR_BAD_FORMAT);
        uint8_t ff_fw[32];
        memset(ff_fw, 0xFF, sizeof(ff_fw));
        CHECK(brcm_fw_parse_image(ff_fw, sizeof(ff_fw), &bad_img) == BRCM_ERR_BAD_FORMAT);

        uint8_t bad_trx[BRCM_TRX_HEADER_SIZE + 16U];
        memset(bad_trx, 0, sizeof(bad_trx));
        brcm_put_le32(bad_trx + 0U, BRCM_TRX_MAGIC);
        brcm_put_le32(bad_trx + 4U, (uint32_t)(sizeof(bad_trx) + 100U)); /* trx_len > raw_len */
        CHECK(brcm_fw_parse_image(bad_trx, sizeof(bad_trx), &bad_img) == BRCM_ERR_BAD_FORMAT);
        brcm_put_le32(bad_trx + 4U, (uint32_t)sizeof(bad_trx));
        brcm_put_le32(bad_trx + 16U, BRCM_TRX_HEADER_SIZE + 1U); /* unaligned off0 */
        CHECK(brcm_fw_parse_image(bad_trx, sizeof(bad_trx), &bad_img) == BRCM_ERR_BAD_FORMAT);

        /* Boot with valid FW/NVRAM to test MsgBuf corrupt firmware DMA indices & link-down MSI */
        uint8_t raw_fw[64];
        memset(raw_fw, 0x44, sizeof(raw_fw));
        brcm_put_le32(raw_fw, 0xEA000010U);
        brcm_fw_image_t fw_img;
        CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);

        uint8_t nv_blob[128];
        size_t nv_len = 0U;
        const char *nv_txt = "macaddr=a4:83:e7:14:02:99\nccode=US\n";
        CHECK(brcm_nvram_encode(nv_txt, strlen(nv_txt), nv_blob, sizeof(nv_blob), &nv_len, NULL)
              == BRCM_OK);

        /* Graceful bad-image state via stage_and_boot */
        brcm_pcie_shared_info_t shared;
        brcm_fw_boot_diag_t diag;
        uint8_t nv_scratch[256];
        brcm_fw_bundle_t bad_bundle;
        memset(&bad_bundle, 0, sizeof(bad_bundle));
        bad_bundle.fw_data           = bad_trx;
        bad_bundle.fw_len            = sizeof(bad_trx);
        bad_bundle.nvram_txt         = nv_txt;
        bad_bundle.nvram_txt_len     = strlen(nv_txt);
        bad_bundle.nvram_scratch     = nv_scratch;
        bad_bundle.nvram_scratch_cap = sizeof(nv_scratch);
        CHECK(brcm_fw_stage_and_boot(&dev, &bad_bundle, 20U, &shared, &diag) == BRCM_ERR_BAD_FORMAT);
        CHECK(diag.state == BRCM_FW_STATE_BAD_IMAGE);

        CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);

        /* Misaligned TCM ring pointers must be rejected by brcm_msgbuf_init */
        brcm_pcie_shared_info_t bad_shared = shared;
        bad_shared.ring_info.h2d_w_idx_ptr |= 1U;
        brcm_dma_pool_t pool;
        CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
        brcm_msgbuf_config_t cfg = { 8U, 8U, 8U, 8U, 8U, 8U };
        brcm_msgbuf_t mb;
        CHECK(brcm_msgbuf_init(&mb, &dev, &bad_shared, &pool, &cfg) == BRCM_ERR_BAD_FORMAT);

        CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, &cfg) == BRCM_OK);

        /* Corrupted firmware H2D r_idx >= depth must fail with BRCM_ERR_HW_FAULT (never OOB!) */
        mock_tcm_wr16(&hw, hw.h2d_r_idx_tcm_addr + 0U, 0xFFFFU);
        uint8_t item40[BRCM_RING_ITEM_H2D_CTRL];
        memset(item40, 0, sizeof(item40));
        CHECK(brcm_ring_push(&mb, BRCM_RING_H2D_CTRL_SUBMIT, item40) == BRCM_ERR_HW_FAULT);
        mock_tcm_wr16(&hw, hw.h2d_r_idx_tcm_addr + 0U, 8U); /* == depth */
        CHECK(brcm_ring_push(&mb, BRCM_RING_H2D_CTRL_SUBMIT, item40) == BRCM_ERR_HW_FAULT);
        mock_tcm_wr16(&hw, hw.h2d_r_idx_tcm_addr + 0U, 0U);

        /* Corrupted firmware D2H w_idx >= depth must fail with BRCM_ERR_HW_FAULT */
        mock_tcm_wr16(&hw, hw.d2h_w_idx_tcm_addr + 0U, 0x1234U);
        uint8_t item24[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
        CHECK(brcm_ring_pop(&mb, BRCM_RING_D2H_CTRL_COMPLETE, item24) == BRCM_ERR_HW_FAULT);
        mock_tcm_wr16(&hw, hw.d2h_w_idx_tcm_addr + 0U, 0U);

        /* Link-down MSI read (0xFFFFFFFF) must return 0 (no ISR storm!) */
        hw.link_down = true;
        CHECK(brcm_msgbuf_handle_msi(&mb) == 0U);
        hw.link_down = false;

        /* Unparked BAR0 window (e.g. after FLR) must return 0 in DIRQL MSI handler */
        dev.cur_bar0_win = 0xFFFFFFFFU;
        hw.mb_int_status = BRCM_PCIE2_MB_INT_D2H0_DB0;
        CHECK(brcm_msgbuf_handle_msi(&mb) == 0U);
        hw.mb_int_status = 0U;

        /* 802.11 framing overflow & 4-address WDS rejection */
        uint8_t eth[64], dot11[128], bssid[6] = {1, 2, 3, 4, 5, 6};
        size_t out_l = 0U;
        memset(eth, 0, sizeof(eth));
        CHECK(brcm_eth_to_dot11(eth, SIZE_MAX, bssid, 1U, dot11, sizeof(dot11), &out_l)
              == BRCM_ERR_INVALID_ARG);
        memset(dot11, 0, sizeof(dot11));
        brcm_put_le16(dot11, 0x0308U); /* Data + ToDS + FromDS (4-addr WDS) */
        dot11[24] = 0xAAU; dot11[25] = 0xAAU; dot11[26] = 0x03U;
        CHECK(brcm_dot11_to_eth(dot11, 48U, eth, sizeof(eth), &out_l) == BRCM_ERR_UNSUPPORTED);

        free(hw.tcm);
        free(dma_slab);
    }

    /* 2. Bluetooth PCIe link-down, corrupt DMA indices & HCI packet parser fuzzing */
    {
        const size_t dma_bytes = 512U * 1024U;
        uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
        mock_bt_hw_t bthw;
        memset(&bthw, 0, sizeof(bthw));
        bthw.vendor_id      = BRCM_PCI_VENDOR_ID;
        bthw.device_id      = BRCM_PCI_DEV_BCM4387_BT;
        bthw.host_dma       = dma_slab;
        bthw.host_iova_base = 0x0000000880000000ULL;
        bthw.host_dma_size  = dma_bytes;

        /* BT init with link down -> BRCM_ERR_HW_FAULT via cfg_read32(0x00), ZERO BAR0 access */
        bthw.link_down = true;
        brcm_device_t btdev;
        CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                               BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                               &g_mock_bt_ops, &bthw) == BRCM_ERR_HW_FAULT);
        CHECK(bthw.bar0_rd_count == 0U && bthw.bar0_wr_count == 0U);
        bthw.link_down = false;

        /* BT init with mismatched PCI ID in cfg space -> BRCM_ERR_HW_FAULT */
        bthw.device_id = 0x9999U;
        CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                               BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                               &g_mock_bt_ops, &bthw) == BRCM_ERR_HW_FAULT);
        bthw.device_id = BRCM_PCI_DEV_BCM4387_BT;

        /* Verify BCM4378 BT (0x5F69) window programming too */
        {
            mock_bt_hw_t bt4378;
            memset(&bt4378, 0, sizeof(bt4378));
            bt4378.vendor_id = BRCM_PCI_VENDOR_ID;
            bt4378.device_id = BRCM_PCI_DEV_BCM4378_BT;
            brcm_device_t d4378;
            CHECK(brcm_device_init(&d4378, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4378_BT,
                                   BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                                   &g_mock_bt_ops, &bt4378) == BRCM_OK);
            CHECK(bt4378.bar0_rd_count == 0U && bt4378.bar0_wr_count == 0U);
            CHECK(bt4378.bar0_win1 == BRCM_BT_BAR0_WINDOW1_4387);
            CHECK(bt4378.bar0_win2 == BRCM_BT_BAR0_WINDOW2_4378);
            CHECK(bt4378.bar0_core2_win1 == BRCM_BT_BAR0_CORE2_WINDOW1_DEFAULT);
            CHECK(bt4378.bar2_win == BRCM_BT_BAR2_WINDOW_DEFAULT);
        }

        CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                               BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                               &g_mock_bt_ops, &bthw) == BRCM_OK);

        brcm_dma_pool_t btpool;
        CHECK(brcm_dma_pool_init(&btpool, dma_slab, bthw.host_iova_base, dma_bytes) == BRCM_OK);
        brcm_bt_config_t btcfg = { 8U, 8U, 8U, 8U, true, 0U };
        brcm_bt_pcie_t bt;
        CHECK(brcm_bt_init(&bt, &btdev, &btpool, &btcfg) == BRCM_OK);
        CHECK(brcm_bt_setup_rings(&bt, 100U) == BRCM_OK);

        /* Invalidated BAR0 window must block doorbell write safely without touching BAR0 */
        btdev.cur_bar0_win = 0xFFFFFFFFU;
        CHECK(brcm_bt_ring_doorbell(&bt, BRCM_BT_DOORBELL_HCI_H2D, 1U) == BRCM_ERR_NOT_READY);
        btdev.cur_bar0_win = btdev.profile->pcie2_core_base;

        /* Link-down BT MSI ack must return 0 with ZERO BAR0 access */
        bthw.link_down = true;
        {
            uint32_t rd_before = bthw.bar0_rd_count;
            uint32_t wr_before = bthw.bar0_wr_count;
            CHECK(brcm_bt_msi_ack(&bt) == 0U);
            CHECK(bthw.bar0_rd_count == rd_before && bthw.bar0_wr_count == wr_before);
        }
        bthw.link_down = false;

        /* Corrupted HCI_H2D xfer_ring_tail in shared ring_state -> BRCM_ERR_HW_FAULT */
        uint8_t *rstate = (uint8_t *)bt.ctx_dma.vaddr + BRCM_BT_CTX_DMA_RSTATE_OFF;
        uint8_t *hci_tail_ptr = rstate + BRCM_BT_RSTATE_XFER_TAIL_OFF +
                                (BRCM_BT_XFER_RING_HCI_H2D * 2U);
        uint16_t saved_tail = brcm_get_le16(hci_tail_ptr);
        brcm_put_le16(hci_tail_ptr, 0xFFFFU);
        CHECK(brcm_bt_send_hci_cmd(&bt, BRCM_HCI_OP_RESET, NULL, 0U) == BRCM_ERR_HW_FAULT);
        brcm_put_le16(hci_tail_ptr, saved_tail);

        /* Corrupted EVENT_HCI_ACL comp_ring_head >= depth -> safely ignored, no OOB */
        uint8_t *ev_head_ptr = rstate + BRCM_BT_RSTATE_COMP_HEAD_OFF +
                               (BRCM_BT_COMP_RING_EVENT_HCI_ACL * 2U);
        uint16_t saved_ev_head = brcm_get_le16(ev_head_ptr);
        brcm_put_le16(ev_head_ptr, 999U);
        brcm_hci_event_t evt;
        CHECK(brcm_bt_recv_hci_event(&bt, &evt) == BRCM_ERR_RING_EMPTY);
        brcm_put_le16(ev_head_ptr, saved_ev_head);

        /* HCI EVT negative cases: 1-byte truncated, truncated param_len, length mismatch */
        uint8_t dummy[16] = {0};
        dummy[0] = BRCM_HCI_EVT_CMD_COMPLETE;
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, dummy, 1U);
        CHECK(brcm_bt_recv_hci_event(&bt, &evt) == BRCM_ERR_BAD_FORMAT);

        dummy[0] = BRCM_HCI_EVT_CMD_COMPLETE;
        dummy[1] = 10U; /* claims 10 param bytes, only 2 provided */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, dummy, 4U);
        CHECK(brcm_bt_recv_hci_event(&bt, &evt) == BRCM_ERR_BAD_FORMAT);

        dummy[0] = BRCM_HCI_EVT_CMD_COMPLETE;
        dummy[1] = 2U; /* claims 2 param bytes, 6 provided (length mismatch) */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, dummy, 8U);
        CHECK(brcm_bt_recv_hci_event(&bt, &evt) == BRCM_ERR_BAD_FORMAT);

        /* Poisoned event followed by valid event: valid event must still be delivered! */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, dummy, 1U);
        uint8_t valid_evt[6] = { BRCM_HCI_EVT_CMD_COMPLETE, 4U, 1U, 0x03U, 0x0CU, 0x00U };
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, valid_evt, sizeof(valid_evt));
        CHECK(brcm_bt_recv_hci_event(&bt, &evt) == BRCM_ERR_BAD_FORMAT);
        CHECK(brcm_bt_recv_hci_event(&bt, &evt) == BRCM_OK);
        CHECK(evt.cmd_opcode == BRCM_HCI_OP_RESET && evt.status == 0U);

        /* HCI ACL negative cases: 3-byte truncated, truncated payload, mismatch, small out_cap */
        uint16_t hflags = 0U, acl_len = 0U;
        uint8_t acl_out[8];
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_ACL_D2H, dummy, 3U);
        CHECK(brcm_bt_acl_rx(&bt, &hflags, acl_out, sizeof(acl_out), &acl_len) == BRCM_ERR_BAD_FORMAT);

        brcm_put_le16(dummy + 0U, 0x2001U);
        brcm_put_le16(dummy + 2U, 20U); /* claims 20 bytes, only 4 provided */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_ACL_D2H, dummy, 8U);
        CHECK(brcm_bt_acl_rx(&bt, &hflags, acl_out, sizeof(acl_out), &acl_len) == BRCM_ERR_BAD_FORMAT);

        brcm_put_le16(dummy + 2U, 2U); /* claims 2 bytes, 8 provided (length mismatch) */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_ACL_D2H, dummy, 12U);
        CHECK(brcm_bt_acl_rx(&bt, &hflags, acl_out, sizeof(acl_out), &acl_len) == BRCM_ERR_BAD_FORMAT);

        brcm_put_le16(dummy + 2U, 10U); /* valid 10-byte ACL, but caller out_cap=4 */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_ACL_D2H, dummy, 14U);
        CHECK(brcm_bt_acl_rx(&bt, &hflags, acl_out, 4U, &acl_len) == BRCM_ERR_NO_SPACE);
        /* Retry with sufficient buffer succeeds */
        uint8_t acl_big[16];
        CHECK(brcm_bt_acl_rx(&bt, &hflags, acl_big, sizeof(acl_big), &acl_len) == BRCM_OK && acl_len == 10U);

        /* HCI SCO negative cases: 2-byte truncated, truncated payload, mismatch, small out_cap */
        uint8_t sco_len = 0U;
        uint8_t sco_out[8];
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_SCO_D2H, dummy, 2U);
        CHECK(brcm_bt_sco_rx(&bt, &hflags, sco_out, sizeof(sco_out), &sco_len) == BRCM_ERR_BAD_FORMAT);

        brcm_put_le16(dummy + 0U, 0x0041U);
        dummy[2] = 12U; /* claims 12 bytes, only 3 provided */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_SCO_D2H, dummy, 6U);
        CHECK(brcm_bt_sco_rx(&bt, &hflags, sco_out, sizeof(sco_out), &sco_len) == BRCM_ERR_BAD_FORMAT);

        dummy[2] = 2U; /* claims 2 bytes, 6 provided (length mismatch) */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_SCO_D2H, dummy, 9U);
        CHECK(brcm_bt_sco_rx(&bt, &hflags, sco_out, sizeof(sco_out), &sco_len) == BRCM_ERR_BAD_FORMAT);

        dummy[2] = 10U; /* valid 10-byte SCO, caller out_cap=4 */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_SCO_D2H, dummy, 13U);
        CHECK(brcm_bt_sco_rx(&bt, &hflags, sco_out, 4U, &sco_len) == BRCM_ERR_NO_SPACE);

        /* Truncated PatchRAM .hcd record -> BRCM_ERR_BAD_FORMAT & BRCM_BT_STATE_ERROR */
        uint8_t bad_hcd[5] = { 0x4CU, 0xFCU, 0x20U, 0x00U, 0x00U }; /* plen=32, only 2 bytes left */
        CHECK(brcm_bt_patchram_begin(&bt, bad_hcd, sizeof(bad_hcd)) == BRCM_OK);
        CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_ERR_BAD_FORMAT);
        CHECK(bt.state == BRCM_BT_STATE_ERROR);

        free(dma_slab);
    }

    printf("  [PASS] Red-team negative/fuzz tests verified (0 leaks, 0 OOB, 0 link-down hangs).\n");
}

/* ==========================================================================
 * Test 8: WDI TLV Connect/Scan/Cipher Keys/Radio Parsing & Real MsgBuf IOVARs
 * ========================================================================== */

static size_t test_append_wdi_tlv(uint8_t       *dst,
                                  size_t         cap,
                                  size_t         pos,
                                  uint16_t       type,
                                  const void    *val,
                                  uint16_t       len)
{
    CHECK(pos + 4U + len <= cap);
    brcm_put_le16(dst + pos + 0U, type);
    brcm_put_le16(dst + pos + 2U, len);
    if (len > 0U && val != NULL) {
        memcpy(dst + pos + 4U, val, len);
    }
    return pos + 4U + len;
}

static void test_wdi_tlv_connect_keys_and_radio(void)
{
    printf("[TEST 8] WDI TLV Connect (SSID/BSSID/WPA3-SAE), Cipher Keys (PTK/GTK) & Radio...\n");

    /* 1. Build a nested WDI_TLV_CONNECT_PARAMETERS (0x33) for pure WPA3-SAE + AES-CCMP */
    uint8_t inner[256];
    size_t ipos = 0U;
    const char *ssid = "AppleSilicon-6E";
    const uint8_t bssid[6] = { 0x02U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U };
    uint8_t auth_list[4];
    brcm_put_le32(auth_list + 0U, BRCM_WDI_AUTH_WPA3_SAE);
    uint8_t cipher_list[4];
    brcm_put_le32(cipher_list, BRCM_WDI_CIPHER_CCMP);

    ipos = test_append_wdi_tlv(inner, sizeof(inner), ipos, BRCM_WDI_TLV_SSID,
                               ssid, (uint16_t)strlen(ssid));
    ipos = test_append_wdi_tlv(inner, sizeof(inner), ipos, BRCM_WDI_TLV_BSSID, bssid, 6U);
    ipos = test_append_wdi_tlv(inner, sizeof(inner), ipos, BRCM_WDI_TLV_AUTH_ALGO_LIST, auth_list, 4U);
    ipos = test_append_wdi_tlv(inner, sizeof(inner), ipos, BRCM_WDI_TLV_UNICAST_CIPHER_ALGO_LIST, cipher_list, 4U);

    uint8_t outer[300];
    size_t opos = test_append_wdi_tlv(outer, sizeof(outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS,
                                      inner, (uint16_t)ipos);

    brcm_connect_params_t conn;
    CHECK(brcm_wdi_parse_connect_req(outer, opos, &conn) == BRCM_OK);
    CHECK(conn.ssid_len == strlen(ssid));
    CHECK(memcmp(conn.ssid, ssid, conn.ssid_len) == 0);
    CHECK(conn.has_bssid && memcmp(conn.bssid, bssid, 6U) == 0);
    CHECK(conn.auth_type == 2U); /* Pure WPA3-SAE when SAE is the sole listed auth algo */
    CHECK(conn.wsec == BRCM_WSEC_AES);
    CHECK(conn.wpa_auth == BRCM_WPA_AUTH_SAE);
    CHECK(conn.mfp == BRCM_MFP_REQUIRED);
    CHECK(conn.auth_mode == BRCM_AUTH_SAE);

    /* 2. Build a WPA2-PSK connect request */
    ipos = 0U;
    uint8_t wpa2_auth[4];
    brcm_put_le32(wpa2_auth, BRCM_WDI_AUTH_RSNA_PSK);
    ipos = test_append_wdi_tlv(inner, sizeof(inner), ipos, BRCM_WDI_TLV_SSID, "HomeWiFi", 8U);
    ipos = test_append_wdi_tlv(inner, sizeof(inner), ipos, BRCM_WDI_TLV_AUTH_ALGO_LIST, wpa2_auth, 4U);
    opos = test_append_wdi_tlv(outer, sizeof(outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS,
                               inner, (uint16_t)ipos);
    CHECK(brcm_wdi_parse_connect_req(outer, opos, &conn) == BRCM_OK);
    CHECK(conn.ssid_len == 8U && memcmp(conn.ssid, "HomeWiFi", 8U) == 0);
    CHECK(conn.wsec == BRCM_WSEC_AES && conn.wpa_auth == BRCM_WPA_AUTH_WPA2_PSK);
    CHECK(conn.mfp == BRCM_MFP_NONE && !conn.has_bssid);

    /* 3. Build WDI_SET_ADD_CIPHER_KEYS with 2 keys (PTK CCMP-128 + GTK CCMP-128) */
    uint8_t k1_inner[128], k2_inner[128], keys_buf[300];
    size_t k1p = 0U, k2p = 0U, kp = 0U;

    uint8_t ktype_ptk[12];
    brcm_put_le32(ktype_ptk + 0U, BRCM_WDI_CIPHER_CCMP);
    brcm_put_le32(ktype_ptk + 4U, BRCM_WDI_KEY_TYPE_PAIRWISE);
    brcm_put_le32(ktype_ptk + 8U, BRCM_WDI_KEY_DIR_BOTH);
    uint8_t kid0[4] = { 0, 0, 0, 0 };
    uint8_t ptk_bytes[16];
    for (size_t i = 0U; i < 16U; i++) {
        ptk_bytes[i] = (uint8_t)(0xA0U + i);
    }
    k1p = test_append_wdi_tlv(k1_inner, sizeof(k1_inner), k1p, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, ktype_ptk, 12U);
    k1p = test_append_wdi_tlv(k1_inner, sizeof(k1_inner), k1p, BRCM_WDI_TLV_CIPHER_KEY_ID, kid0, 4U);
    k1p = test_append_wdi_tlv(k1_inner, sizeof(k1_inner), k1p, BRCM_WDI_TLV_PEER_MAC_ADDRESS, bssid, 6U);
    k1p = test_append_wdi_tlv(k1_inner, sizeof(k1_inner), k1p, BRCM_WDI_TLV_CIPHER_KEY_CCMP_KEY, ptk_bytes, 16U);

    uint8_t ktype_gtk[12];
    brcm_put_le32(ktype_gtk + 0U, BRCM_WDI_CIPHER_CCMP);
    brcm_put_le32(ktype_gtk + 4U, BRCM_WDI_KEY_TYPE_GROUP);
    brcm_put_le32(ktype_gtk + 8U, BRCM_WDI_KEY_DIR_INBOUND);
    uint8_t kid1[4] = { 1, 0, 0, 0 };
    uint8_t gtk_bytes[16];
    for (size_t i = 0U; i < 16U; i++) {
        gtk_bytes[i] = (uint8_t)(0x50U + i);
    }
    k2p = test_append_wdi_tlv(k2_inner, sizeof(k2_inner), k2p, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, ktype_gtk, 12U);
    k2p = test_append_wdi_tlv(k2_inner, sizeof(k2_inner), k2p, BRCM_WDI_TLV_CIPHER_KEY_ID, kid1, 4U);
    k2p = test_append_wdi_tlv(k2_inner, sizeof(k2_inner), k2p, BRCM_WDI_TLV_CIPHER_KEY_CCMP_KEY, gtk_bytes, 16U);

    kp = test_append_wdi_tlv(keys_buf, sizeof(keys_buf), kp, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, k1_inner, (uint16_t)k1p);
    kp = test_append_wdi_tlv(keys_buf, sizeof(keys_buf), kp, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, k2_inner, (uint16_t)k2p);

    brcm_wsec_key_t parsed_keys[4];
    size_t key_cnt = 0U;
    CHECK(brcm_wdi_parse_cipher_keys_req(keys_buf, kp, false, parsed_keys, 4U, &key_cnt) == BRCM_OK);
    CHECK(key_cnt == 2U);
    CHECK(parsed_keys[0].is_pairwise && parsed_keys[0].key_index == 0U);
    CHECK(parsed_keys[0].key_len == 16U && parsed_keys[0].algo == BRCM_CRYPTO_ALGO_AES_CCM);
    CHECK((parsed_keys[0].flags & BRCM_WSEC_PRIMARY_KEY) != 0U);
    CHECK(memcmp(parsed_keys[0].peer_mac, bssid, 6U) == 0);
    CHECK(memcmp(parsed_keys[0].key_data, ptk_bytes, 16U) == 0);

    CHECK(!parsed_keys[1].is_pairwise && parsed_keys[1].key_index == 1U);
    CHECK(parsed_keys[1].key_len == 16U && parsed_keys[1].algo == BRCM_CRYPTO_ALGO_AES_CCM);
    CHECK(memcmp(parsed_keys[1].key_data, gtk_bytes, 16U) == 0);

    /* Delete key TLV parsing (no key material required) */
    uint8_t del_inner[64], del_buf[80];
    size_t dp = 0U;
    dp = test_append_wdi_tlv(del_inner, sizeof(del_inner), dp, BRCM_WDI_TLV_CIPHER_KEY_ID, kid0, 4U);
    dp = test_append_wdi_tlv(del_inner, sizeof(del_inner), dp, BRCM_WDI_TLV_PEER_MAC_ADDRESS, bssid, 6U);
    size_t dbp = test_append_wdi_tlv(del_buf, sizeof(del_buf), 0U, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, del_inner, (uint16_t)dp);
    key_cnt = 0U;
    CHECK(brcm_wdi_parse_cipher_keys_req(del_buf, dbp, true, parsed_keys, 4U, &key_cnt) == BRCM_OK);
    CHECK(key_cnt == 1U && parsed_keys[0].is_delete && parsed_keys[0].is_pairwise);

    /* 4. Radio state TLV parsing (OFF then ON) */
    uint8_t radio_tlv[16];
    uint8_t rval = 0U;
    size_t rlen = test_append_wdi_tlv(radio_tlv, sizeof(radio_tlv), 0U, BRCM_WDI_TLV_SET_RADIO_STATE, &rval, 1U);
    bool radio_on = true;
    CHECK(brcm_wdi_parse_radio_state_req(radio_tlv, rlen, &radio_on) == BRCM_OK);
    CHECK(!radio_on);
    rval = 1U;
    rlen = test_append_wdi_tlv(radio_tlv, sizeof(radio_tlv), 0U, BRCM_WDI_TLV_SET_RADIO_STATE, &rval, 1U);
    CHECK(brcm_wdi_parse_radio_state_req(radio_tlv, rlen, &radio_on) == BRCM_OK);
    CHECK(radio_on);

    /* 5. Wire-verify join, wsec_key, delete_wsec_key & radio toggle over live mock MsgBuf */
    const brcm_chip_profile_t *p4387 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN);
    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 5U;
    hw.tcm_base           = p4387->tcm_base;
    hw.tcm_size           = p4387->tcm_size;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = MOCK_IOVA_BASE;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.msgbuf_sim_enabled = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4387_WLAN, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    const char *nv_txt = "macaddr=a4:83:e7:16:05:44\nccode=US\n";
    CHECK(brcm_nvram_encode(nv_txt, strlen(nv_txt), nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, MOCK_IOVA_BASE, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    /* Re-parse WPA3-SAE connect TLV and submit brcm_msgbuf_join() */
    CHECK(brcm_wdi_parse_connect_req(outer, opos, &conn) == BRCM_OK);
    uint16_t tid = 0U;
    CHECK(brcm_msgbuf_join(&mb, &conn, &tid) == BRCM_OK);
    /* 6th pipelined IOCTL (slot 5) MUST be "join\0" + real SSID ("HomeWiFi") */
    const uint8_t *req_slot0 = (const uint8_t *)mb.ioctl_req_dma.vaddr;
    const uint8_t *req_join  = req_slot0 + (5U * BRCM_MSGBUF_MAX_IOCTL_BYTES);
    CHECK(strcmp((const char *)req_join, "join") == 0);
    CHECK(brcm_get_le32(req_join + 5U) == 8U);
    CHECK(memcmp(req_join + 9U, "HomeWiFi", 8U) == 0);
    /* Drain all 6 queued IOCTLs (sup_wpa=0, wsec, wpa_auth, mfp, auth, join) */
    brcm_ioctl_result_t ires;
    uint32_t drained = 0U;
    while (brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK) {
        CHECK(ires.status == 0);
        drained++;
    }
    CHECK(drained == 6U);

    /* Submit PTK via brcm_msgbuf_set_wsec_key and verify 164-byte brcmf_wsec_key_le wire format */
    CHECK(brcm_wdi_parse_cipher_keys_req(keys_buf, kp, false, parsed_keys, 4U, &key_cnt) == BRCM_OK);
    CHECK(brcm_msgbuf_set_wsec_key(&mb, 0U, &parsed_keys[0], &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "wsec_key") == 0);
    const uint8_t *kw = req_slot0 + 9U; /* after "wsec_key\0" */
    CHECK(brcm_get_le32(kw + 0U) == 0U);  /* index */
    CHECK(brcm_get_le32(kw + 4U) == 16U); /* len */
    CHECK(memcmp(kw + 8U, ptk_bytes, 16U) == 0);
    CHECK(brcm_get_le32(kw + 112U) == BRCM_CRYPTO_ALGO_AES_CCM);
    CHECK((brcm_get_le32(kw + 116U) & BRCM_WSEC_PRIMARY_KEY) != 0U);
    CHECK(memcmp(kw + 156U, bssid, 6U) == 0);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* Delete PTK via brcm_msgbuf_delete_wsec_key */
    CHECK(brcm_msgbuf_delete_wsec_key(&mb, 0U, 0U, bssid, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "wsec_key") == 0);
    CHECK(brcm_get_le32(kw + 4U) == 0U);
    CHECK(brcm_get_le32(kw + 112U) == BRCM_CRYPTO_ALGO_OFF);
    CHECK(memcmp(kw + 156U, bssid, 6U) == 0);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* Radio OFF (WLC_DOWN + mpc=1) then Radio ON (mpc=0 + WLC_UP) */
    CHECK(brcm_msgbuf_set_radio_state(&mb, 0U, false, &tid) == BRCM_OK);
    const uint8_t *req_slot1 = req_slot0 + BRCM_MSGBUF_MAX_IOCTL_BYTES;
    CHECK(strcmp((const char *)req_slot1, "mpc") == 0);
    CHECK(brcm_get_le32(req_slot1 + 4U) == 1U);
    drained = 0U;
    while (brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK) {
        drained++;
    }
    CHECK(drained == 2U);

    CHECK(brcm_msgbuf_set_radio_state(&mb, 0U, true, &tid) == BRCM_OK);
    drained = 0U;
    while (brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK) {
        drained++;
    }
    CHECK(drained == 2U);

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] WDI TLV Connect/Keys/Radio parsing & MsgBuf join/wsec_key/WLC_UP/DOWN verified.\n");
}

/* ==========================================================================
 * Test 9: CLM/TxCap 1024-byte Chunked Upload, Escan Events & WDI BSS List
 * ========================================================================== */

static void test_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFU);
    p[1] = (uint8_t)(v & 0xFFU);
}

static void test_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFU);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static void test_clm_upload_escan_events_and_wdi_bss_list(void)
{
    printf("[TEST 9] CLM/TxCap 1024B chunk upload, BRCM_EV_ESCAN_RESULT & WDI BSS list...\n");

    const brcm_chip_profile_t *p4387 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN);
    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 5U;
    hw.tcm_base           = p4387->tcm_base;
    hw.tcm_size           = p4387->tcm_size;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = MOCK_IOVA_BASE;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.msgbuf_sim_enabled = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4387_WLAN, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    const char *nv_txt = "macaddr=a4:83:e7:16:05:44\nccode=US\n";
    CHECK(brcm_nvram_encode(nv_txt, strlen(nv_txt), nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, MOCK_IOVA_BASE, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    /* 1. Multi-chunk 1024-byte CLM (.clmb) upload (2500 bytes -> 3 chunks: 1024 + 1024 + 452) */
    uint8_t clm_blob[2500];
    for (size_t i = 0U; i < sizeof(clm_blob); i++) {
        clm_blob[i] = (uint8_t)((i * 13U + 5U) & 0xFFU);
    }
    brcm_blob_desc_t clm_desc;
    CHECK(brcm_blob_validate(clm_blob, sizeof(clm_blob), BRCM_DLOAD_TYPE_CLM, &clm_desc) == BRCM_OK);

    /* Verify exact DL_BEGIN / middle / DL_END flags on 1024-byte chunks */
    brcm_dload_chunk_t c0, c1, c2;
    uint8_t h0[BRCM_DLOAD_HDR_SIZE], h1[BRCM_DLOAD_HDR_SIZE], h2[BRCM_DLOAD_HDR_SIZE];
    CHECK(brcm_blob_next_chunk(&clm_desc, 0U, BRCM_DLOAD_CHUNK_BYTES, &c0, h0) == BRCM_OK);
    CHECK(c0.data_len == 1024U && (c0.flag & BRCM_DLOAD_FLAG_BEGIN) != 0U && (c0.flag & BRCM_DLOAD_FLAG_END) == 0U);
    CHECK(brcm_blob_next_chunk(&clm_desc, 1024U, BRCM_DLOAD_CHUNK_BYTES, &c1, h1) == BRCM_OK);
    CHECK(c1.data_len == 1024U && (c1.flag & BRCM_DLOAD_FLAG_BEGIN) == 0U && (c1.flag & BRCM_DLOAD_FLAG_END) == 0U);
    CHECK(brcm_blob_next_chunk(&clm_desc, 2048U, BRCM_DLOAD_CHUNK_BYTES, &c2, h2) == BRCM_OK);
    CHECK(c2.data_len == 452U && (c2.flag & BRCM_DLOAD_FLAG_BEGIN) == 0U && (c2.flag & BRCM_DLOAD_FLAG_END) != 0U);

    uint32_t chunks_sent = 0U;
    CHECK(brcm_msgbuf_upload_blob(&mb, 0U, &clm_desc, BRCM_DLOAD_CHUNK_BYTES, 50U, &chunks_sent) == BRCM_OK);
    CHECK(chunks_sent == 3U);
    const uint8_t *req = (const uint8_t *)mb.ioctl_req_dma.vaddr;
    CHECK(strcmp((const char *)req, "clmload") == 0);
    /* Final chunk header at offset 8 ("clmload\0"): flag has DL_END, dload_type=CLM, len=452 */
    CHECK((brcm_get_le16(req + 8U) & BRCM_DLOAD_FLAG_END) != 0U);
    CHECK(brcm_get_le16(req + 10U) == BRCM_DLOAD_TYPE_CLM);
    CHECK(brcm_get_le32(req + 12U) == 452U);

    /* Single-chunk TxCap (.txcb) upload (512 bytes -> 1 chunk with BOTH DL_BEGIN | DL_END) */
    uint8_t txcap_blob[512];
    memset(txcap_blob, 0x3CU, sizeof(txcap_blob));
    brcm_blob_desc_t txcap_desc;
    CHECK(brcm_blob_validate(txcap_blob, sizeof(txcap_blob), BRCM_DLOAD_TYPE_TXCAP, &txcap_desc) == BRCM_OK);
    chunks_sent = 0U;
    CHECK(brcm_msgbuf_upload_blob(&mb, 0U, &txcap_desc, BRCM_DLOAD_CHUNK_BYTES, 50U, &chunks_sent) == BRCM_OK);
    CHECK(chunks_sent == 1U);
    CHECK(strcmp((const char *)req, "txcapload") == 0);
    CHECK((brcm_get_le16(req + 10U) & (BRCM_DLOAD_FLAG_BEGIN | BRCM_DLOAD_FLAG_END))
          == (BRCM_DLOAD_FLAG_BEGIN | BRCM_DLOAD_FLAG_END));

    /* 2. WDI_TASK_SCAN TLV parsing + brcm_msgbuf_escan_start */
    uint8_t scan_tlvs[64];
    size_t sp = 0U;
    uint8_t ch_list[8];
    brcm_put_le32(ch_list + 0U, 36U);
    brcm_put_le32(ch_list + 4U, 149U);
    sp = test_append_wdi_tlv(scan_tlvs, sizeof(scan_tlvs), sp, BRCM_WDI_TLV_SSID, "Lab5G", 5U);
    sp = test_append_wdi_tlv(scan_tlvs, sizeof(scan_tlvs), sp, BRCM_WDI_TLV_CHANNEL_LIST, ch_list, 8U);

    brcm_scan_params_t scan_p;
    CHECK(brcm_wdi_parse_scan_req(scan_tlvs, sp, &scan_p) == BRCM_OK);
    CHECK(scan_p.ssid_len == 5U && memcmp(scan_p.ssid, "Lab5G", 5U) == 0);
    CHECK(scan_p.nchannels == 2U && scan_p.channels[0] == 36U && scan_p.channels[1] == 149U);

    uint16_t tid = 0U;
    CHECK(brcm_msgbuf_escan_start(&mb, 0U, &scan_p, 7U, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req, "escan") == 0);
    CHECK(brcm_get_le16(req + 12U) == 7U); /* sync_id */
    brcm_ioctl_result_t ires;
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 3. Synthesize Broadcom 0x886C BRCM_EV_ESCAN_RESULT (PARTIAL + SUCCESS) & build WDI BSS list */
    uint8_t ev_frame[256];
    memset(ev_frame, 0, sizeof(ev_frame));
    test_put_be16(ev_frame + 12U, BRCM_ETHERTYPE_BCM_EVENT);
    test_put_be16(ev_frame + 14U, 0x8001U);
    ev_frame[19] = 0x00U; ev_frame[20] = 0x10U; ev_frame[21] = 0x18U; /* Broadcom OUI */
    test_put_be32(ev_frame + 28U, BRCM_EV_ESCAN_RESULT);
    test_put_be32(ev_frame + 32U, BRCM_E_STATUS_PARTIAL);

    /* wl_escan_result_t (12 bytes) + 1 wl_bss_info_t (124 + 7 = 131 bytes) */
    uint8_t *es = ev_frame + 72U;
    uint32_t bi_len = 124U + 7U;
    uint32_t es_len = 12U + bi_len;
    test_put_be32(ev_frame + 44U, es_len); /* datalen */
    brcm_put_le32(es + 0U, es_len);
    brcm_put_le32(es + 4U, 1U);  /* version */
    brcm_put_le16(es + 8U, 7U);  /* sync_id */
    brcm_put_le16(es + 10U, 1U); /* bss_count */

    uint8_t *bi = es + 12U;
    brcm_put_le32(bi + 0U, 109U);
    brcm_put_le32(bi + 4U, bi_len);
    bi[8] = 0xAAU; bi[9] = 0xBBU; bi[10] = 0xCCU; bi[11] = 0xDDU; bi[12] = 0xEEU; bi[13] = 0x01U;
    brcm_put_le16(bi + 14U, 100U);    /* beacon_period */
    brcm_put_le16(bi + 16U, 0x0411U); /* ESS + Privacy */
    bi[18] = 5U;
    memcpy(bi + 19U, "Lab5G", 5U);
    brcm_put_le16(bi + 72U, (uint16_t)((3U << 14) | 36U)); /* 5 GHz channel 36 */
    brcm_put_le16(bi + 78U, (uint16_t)(int16_t)-52);       /* RSSI -52 dBm */
    brcm_put_le32(bi + 116U, 124U);                        /* ie_offset */
    brcm_put_le32(bi + 120U, 7U);                          /* ie_length */
    bi[124] = 0U; bi[125] = 5U; memcpy(bi + 126U, "Lab5G", 5U);

    brcm_bss_cache_t cache;
    brcm_bss_cache_reset(&cache, 7U);
    brcm_wl_event_t wl_evt;
    CHECK(brcm_msgbuf_parse_wl_event(ev_frame, 72U + es_len, &wl_evt) == BRCM_OK);
    CHECK(wl_evt.event_type == BRCM_EV_ESCAN_RESULT && wl_evt.status == BRCM_E_STATUS_PARTIAL);
    CHECK(brcm_bss_cache_ingest_escan(&cache, &wl_evt) == BRCM_OK);
    CHECK(cache.count == 1U && !cache.scan_complete);
    CHECK(cache.entries[0].channel == 36U && cache.entries[0].band == BRCM_BAND_5G);
    CHECK(cache.entries[0].rssi == -52);

    /* Duplicate BSSID with updated RSSI (-48 dBm) + scan SUCCESS completion */
    test_put_be32(ev_frame + 32U, BRCM_E_STATUS_SUCCESS);
    brcm_put_le16(bi + 78U, (uint16_t)(int16_t)-48);
    CHECK(brcm_msgbuf_parse_wl_event(ev_frame, 72U + es_len, &wl_evt) == BRCM_OK);
    CHECK(brcm_bss_cache_ingest_escan(&cache, &wl_evt) == BRCM_OK);
    CHECK(cache.count == 1U && cache.scan_complete && !cache.scan_in_progress);
    CHECK(cache.entries[0].rssi == -48);

    /* Serialize WDI_INDICATION_BSS_ENTRY_LIST TLVs */
    uint8_t bss_ind[1024];
    size_t bss_ind_len = 0U;
    CHECK(brcm_wdi_build_bss_entry_list(&cache, bss_ind, sizeof(bss_ind), &bss_ind_len) == BRCM_OK);
    CHECK(bss_ind_len > 48U);
    CHECK(brcm_get_le16(bss_ind + 0U) == BRCM_WDI_TLV_BSS_ENTRY);
    CHECK((size_t)brcm_get_le16(bss_ind + 2U) + 4U == bss_ind_len);

    /* 4. Negative/fuzz checks on truncated & oversized WDI TLVs and malformed WL events */
    uint8_t bad_tlv[6] = { 0x3BU, 0x00U, 0xFFU, 0xFFU, 0x41U, 0x42U }; /* claims 65535B in 6B buf */
    brcm_connect_params_t bad_conn;
    CHECK(brcm_wdi_parse_connect_req(bad_tlv, sizeof(bad_tlv), &bad_conn) == BRCM_ERR_BAD_FORMAT);
    brcm_wsec_key_t bad_keys[2];
    size_t bad_cnt = 0U;
    CHECK(brcm_wdi_parse_cipher_keys_req(bad_tlv, sizeof(bad_tlv), false, bad_keys, 2U, &bad_cnt) == BRCM_ERR_BAD_FORMAT);
    CHECK(brcm_msgbuf_parse_wl_event(ev_frame, 40U, &wl_evt) == BRCM_ERR_INVALID_ARG);
    test_put_be32(ev_frame + 44U, 99999U); /* datalen > frame length */
    CHECK(brcm_msgbuf_parse_wl_event(ev_frame, 72U + es_len, &wl_evt) == BRCM_ERR_BAD_FORMAT);

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] CLM/TxCap 1024B chunks, BRCM_EV_ESCAN_RESULT & WDI BSS list verified.\n");
}

/* ==========================================================================
 * Test 10: Real BCM4387 C2 Silicon Path (EROM + SYSMEM + PCIe2-64 + DMA_INDEX
 *          + HOSTRDY_DB1 + WL_EVENT on CTRL_COMPLETE + BT RTI + BLE/Inquiry Scan)
 * ========================================================================== */

static void test_bcm4387_real_silicon_erom_pcie64_and_bt_rti_scan(void)
{
    printf("[TEST 10] Real BCM4387 C2 EROM/SYSMEM/PCIe2-64/DMA_INDEX & BT RTI/BLE Scan...\n");

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 7U; /* C2 */
    hw.tcm_base           = 0x00740000U;
    hw.tcm_size           = 0x00260000U; /* 19 banks * 128 KiB = 0x260000 */
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = 0x0000000A70000000ULL;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.enable_erom        = true;
    hw.erom_base          = 0x1810F000U;
    hw.arm_base           = 0x18007000U;
    hw.pcie2_base         = 0x18005000U;
    hw.sysmem_base        = 0x18008000U;
    hw.sysmem_bank_count  = 19U;
    hw.sysmem_bank_info   = 15U; /* (15+1)*8192 = 128 KiB per bank -> 19*128 KiB = 0x260000 */
    hw.shared_extra_flags = BRCM_PCIE_SHARED_DMA_INDEX |
                            BRCM_PCIE_SHARED_DMA_2B_IDX |
                            BRCM_PCIE_SHARED_HOSTRDY_DB1;
    hw.mock_mac[0] = 0x14U; hw.mock_mac[1] = 0x98U; hw.mock_mac[2] = 0x77U;
    hw.mock_mac[3] = 0x43U; hw.mock_mac[4] = 0x87U; hw.mock_mac[5] = 0xC2U;
    CHECK(hw.tcm != NULL);

    /* Synthesize real BCMA DMP EROM with ARMCA7(0x847), PCIe2(0x83C, rev=68), SYSMEM(0x849) */
    size_t ew = 0U;
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCA7 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18007000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18107000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18005000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18105000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    hw.erom_words[ew++] = (BRCM_CORE_ID_SYSMEM << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18008000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18108000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4387_WLAN, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev.erom_probed && dev.pcie2_is_64 && dev.pcie2_rev == 68U);
    CHECK(dev.arm_core_base == 0x18007000U && dev.arm_wrap_base == 0x18107000U);
    CHECK(dev.pcie2_core_base == 0x18005000U && dev.sysmem_core_base == 0x18008000U);
    CHECK(dev.tcm_base == 0x00740000U && dev.tcm_size == 0x00260000U);

    /* Boot raw BCM4387 firmware (starts with 61f3 10b6, no HDR0) */
    uint8_t raw_fw[128];
    memset(raw_fw, 0x77, sizeof(raw_fw));
    raw_fw[0] = 0x61U; raw_fw[1] = 0xF3U; raw_fw[2] = 0x10U; raw_fw[3] = 0xB6U;
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    CHECK(!fw_img.had_trx_header && fw_img.reset_vec_word == 0xB610F361U);

    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    const char *nv_txt = "macaddr=14:98:77:43:87:c2\nccode=US\n";
    CHECK(brcm_nvram_encode(nv_txt, strlen(nv_txt), nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);

    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    CHECK(hw.bar2_resetvec == 0xB610F361U);
    CHECK(hw.seen_fw_first_word == 0xB610F361U);

    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    hw.msgbuf_sim_enabled = true;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);
    CHECK(mb.use_host_idx && mb.dma_idx_sz == 2U);
    CHECK(hw.h2d_mb1 == 1U); /* HOSTRDY_DB1 fired on 0xA24 */
    CHECK(hw.pcie2_int_mask == 0U); /* Firmware-owned 0xC14 NEVER clobbered */
    CHECK(hw.mb_int_mask == 0x0000FFFFU); /* Only MAILBOXMASK (0xC34) written */
    CHECK(hw.ioctlresp_count == BRCM_MSGBUF_IOCTLRESP_COUNT);
    CHECK(hw.event_count == BRCM_MSGBUF_EVENT_BUF_COUNT);
    {
        uint16_t h2d_w = 0U, h2d_r = 0U, d2h_w = 0U, d2h_r = 0U;
        brcm_msgbuf_get_ctrl_indices(&mb, &h2d_w, &h2d_r, &d2h_w, &d2h_r);
        CHECK(h2d_w == (BRCM_MSGBUF_IOCTLRESP_COUNT + BRCM_MSGBUF_EVENT_BUF_COUNT));
        CHECK(h2d_r == h2d_w);
    }

    /* Enable events + query MAC over host-index MsgBuf + IOCTLRESP_BUF_POST */
    uint16_t tid = 0U;
    CHECK(brcm_msgbuf_enable_events(&mb, 0U, &tid) == BRCM_OK);
    brcm_ioctl_result_t ires;
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.trans_id == tid);

    CHECK(brcm_msgbuf_cmd_get_mac(&mb, 0U, &tid) == BRCM_OK);
    uint8_t mac_out[6];
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, mac_out, sizeof(mac_out)) == BRCM_OK);
    CHECK(ires.trans_id == tid && ires.resp_len == 6U && memcmp(mac_out, hw.mock_mac, 6U) == 0);

    /* Inject a WL_EVENT (0x0E) on D2H_CTRL_COMPLETE into pre-posted event buffer */
    CHECK(hw.event_count > 0U);
    uint8_t *ev_dma = (uint8_t *)mock_iova_to_host(&hw, hw.event_iovas[0], 128U);
    CHECK(ev_dma != NULL);
    memset(ev_dma, 0, 128U);
    test_put_be16(ev_dma + 12U, BRCM_ETHERTYPE_BCM_EVENT);
    test_put_be16(ev_dma + 14U, 0x8001U);
    ev_dma[19] = 0x00U; ev_dma[20] = 0x10U; ev_dma[21] = 0x18U;
    test_put_be32(ev_dma + 28U, BRCM_EV_SET_SSID);
    test_put_be32(ev_dma + 32U, BRCM_E_STATUS_SUCCESS);

    uint8_t d2h_ev[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
    memset(d2h_ev, 0, sizeof(d2h_ev));
    d2h_ev[0] = (uint8_t)BRCM_MSGTYPE_WL_EVENT;
    brcm_put_le32(d2h_ev + 4U, hw.event_pktids[0]);
    brcm_put_le16(d2h_ev + 12U, 72U);
    mock_wlan_push_d2h(&hw, 0U, d2h_ev);

    brcm_ctrl_cmplt_kind_t kind = BRCM_CTRL_CMPLT_NONE;
    uint8_t ev_copy[128];
    size_t ev_len = 0U;
    CHECK(brcm_msgbuf_ctrl_poll(&mb, &kind, &ires, NULL, 0U, ev_copy, sizeof(ev_copy), &ev_len) == BRCM_OK);
    CHECK(kind == BRCM_CTRL_CMPLT_EVENT && ev_len == 72U);
    brcm_wl_event_t parsed_ev;
    CHECK(brcm_msgbuf_parse_wl_event(ev_copy, ev_len, &parsed_ev) == BRCM_OK);
    CHECK(parsed_ev.event_type == BRCM_EV_SET_SSID && parsed_ev.status == BRCM_E_STATUS_SUCCESS);
    CHECK(mb.ioctl_sent_count == 2U && mb.ioctl_resp_count == 2U && mb.last_ioctl_status == 0);

    /* Verify brcm_msgbuf_ioctl_cancel() prevents pending slot leaks on timeout */
    hw.msgbuf_sim_enabled = false;
    uint16_t cancel_tid = 0U;
    CHECK(brcm_msgbuf_cmd_get_mac(&mb, 0U, &cancel_tid) == BRCM_OK && cancel_tid != 0U);
    brcm_msgbuf_ioctl_cancel(&mb, cancel_tid);
    for (uint32_t pi = 0U; pi < BRCM_MSGBUF_MAX_PENDING_IOCTLS; pi++) {
        CHECK(!mb.pending[pi].active);
    }

    /* Verify brcm_msgbuf_read_console() reads firmware log ring from BAR2 TCM */
    {
        uint32_t con_tcm = hw.tcm_base + 0x2000U;
        uint32_t log_tcm = hw.tcm_base + 0x2100U;
        const char *msg = "BCM4387C2 boot ok\n";
        uint32_t mlen = (uint32_t)strlen(msg);
        brcm_put_le32(hw.tcm + 0x2000U + 8U, log_tcm);
        brcm_put_le32(hw.tcm + 0x2000U + 12U, 256U);
        brcm_put_le32(hw.tcm + 0x2000U + 16U, mlen);
        memcpy(hw.tcm + 0x2100U, msg, mlen);
        mb.shared.console_addr = con_tcm;
        char con_out[64];
        size_t got_con = brcm_msgbuf_read_console(&mb, con_out, sizeof(con_out));
        CHECK(got_con == mlen && strcmp(con_out, msg) == 0);
    }

    free(hw.tcm);

    /* Real Apple BCM4387 BT RTI format detection, RTI boot handshake & BLE/Classic scan parser */
    {
        static const uint8_t kAppleRtiHeader[16] = {
            0x5CU, 0x45U, 0xBEU, 0x07U, 0x02U, 0x00U, 0x0AU, 0x04U,
            0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0x02U, 0x03U, 0x04U
        };
        static const uint8_t kHcdSample[7] = { 0x4CU, 0xFCU, 0x04U, 0x00U, 0x00U, 0x21U, 0x00U };
        CHECK(!brcm_bt_is_hcd_format(kAppleRtiHeader, sizeof(kAppleRtiHeader)));
        CHECK(brcm_bt_is_hcd_format(kHcdSample, sizeof(kHcdSample)));

        mock_bt_hw_t bthw;
        memset(&bthw, 0, sizeof(bthw));
        bthw.vendor_id       = BRCM_PCI_VENDOR_ID;
        bthw.device_id       = BRCM_PCI_DEV_BCM4387_BT;
        bthw.host_dma        = dma_slab;
        bthw.host_iova_base  = 0x0000000A70000000ULL;
        bthw.host_dma_size   = dma_bytes;
        bthw.rti_sim_enabled = true;

        brcm_device_t btdev;
        CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                               BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                               &g_mock_bt_ops, &bthw) == BRCM_OK);
        brcm_dma_pool_t btpool;
        CHECK(brcm_dma_pool_init(&btpool, dma_slab, bthw.host_iova_base, dma_bytes) == BRCM_OK);
        brcm_bt_pcie_t bt;
        CHECK(brcm_bt_init(&bt, &btdev, &btpool, NULL) == BRCM_OK);

        uint32_t bs = 0U, rs = 0U;
        CHECK(brcm_bt_rti_boot(&bt, bthw.host_iova_base + 0x40000ULL, 472U * 1024U, 100U, &bs, &rs)
              == BRCM_OK);
        CHECK(bs == 2U && rs == 2U && bt.rti_booted && bt.state == BRCM_BT_STATE_RTI_BOOTED);
        CHECK(bthw.sleep_ctrl == BRCM_BT_SLEEP_AWAKE);
        CHECK(bthw.host_win_hi == 0x0000000AU);
        CHECK(bthw.host_win_lo == 0x00000000U);
        CHECK(bthw.host_win_sz == BRCM_BT_DMA_MASK);
        CHECK(brcm_bt_setup_rings(&bt, 100U) == BRCM_OK);
        CHECK(bt.rings_ready && bt.state == BRCM_BT_STATE_RINGS_READY);

        /* Verify BLE LE Advertising Report & Classic Extended Inquiry Result parsing */
        CHECK(brcm_bt_le_scan_start(&bt) == BRCM_OK);
        CHECK(brcm_bt_inquiry_start(&bt, 3U) == BRCM_OK);

        brcm_bt_scan_list_t slist;
        memset(&slist, 0, sizeof(slist));

        brcm_hci_event_t adv;
        memset(&adv, 0, sizeof(adv));
        adv.event_code = BRCM_HCI_EVT_LE_META;
        uint8_t ad_payload[] = {
            BRCM_HCI_LE_SUBEVT_ADV_REPORT, 1U, /* subevent, num_reports */
            0x00U, 0x01U,                      /* evt_type, addr_type=random */
            0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, /* bd_addr */
            9U,                                /* data_len */
            8U, 0x09U, 'A', 'i', 'r', 'P', 'o', 'd', 's', /* Complete Local Name */
            (uint8_t)(int8_t)-58               /* rssi */
        };
        adv.param_len = (uint8_t)sizeof(ad_payload);
        memcpy(adv.params, ad_payload, sizeof(ad_payload));
        CHECK(brcm_bt_scan_ingest_event(&slist, &adv));
        CHECK(slist.count == 1U && slist.devices[0].is_le == 1U && slist.devices[0].rssi == -58);
        CHECK(slist.devices[0].name_len == 7U && memcmp(slist.devices[0].name, "AirPods", 7U) == 0);

        brcm_hci_event_t eir;
        memset(&eir, 0, sizeof(eir));
        eir.event_code = BRCM_HCI_EVT_EXT_INQUIRY_RESULT;
        uint8_t eir_payload[24];
        memset(eir_payload, 0, sizeof(eir_payload));
        eir_payload[0] = 1U;
        eir_payload[1] = 0xAAU; eir_payload[2] = 0xBBU; eir_payload[3] = 0xCCU;
        eir_payload[4] = 0xDDU; eir_payload[5] = 0xEEU; eir_payload[6] = 0xFFU;
        eir_payload[14] = (uint8_t)(int8_t)-64;
        eir_payload[15] = 5U; eir_payload[16] = 0x09U;
        eir_payload[17] = 'M'; eir_payload[18] = 'a'; eir_payload[19] = 'c'; eir_payload[20] = '2';
        eir.param_len = (uint8_t)sizeof(eir_payload);
        memcpy(eir.params, eir_payload, sizeof(eir_payload));
        CHECK(brcm_bt_scan_ingest_event(&slist, &eir));
        CHECK(slist.count == 2U && slist.devices[1].is_le == 0U && slist.devices[1].rssi == -64);
        CHECK(slist.devices[1].name_len == 4U && memcmp(slist.devices[1].name, "Mac2", 4U) == 0);

        CHECK(brcm_bt_le_scan_stop(&bt) == BRCM_OK);
        CHECK(brcm_bt_inquiry_cancel(&bt) == BRCM_OK);
    }

    free(dma_slab);
    printf("  [PASS] Real BCM4387 C2 EROM/SYSMEM/PCIe2-64/DMA_INDEX & BT RTI/BLE Scan verified.\n");
}

/* ==========================================================================
 * Test 11: BCM4387 C2 0x4E0/0x4F4 BAR2 Sync, Zero Legacy Wrapper Access,
 *          EROM MWRAP/SWRAP + Dual-D11 + SYSMEM Sizing & WDI Async Indications
 * ========================================================================== */

static void test_bcm4387_c2_bar0_bar2_sync_erom_mwrap_and_wdi_indications(void)
{
    printf("[TEST 11] BCM4387 C2 0x4E0/0x4F4 BAR2 sync, EROM MWRAP/dual-D11 & WDI indications...\n");

    const uint32_t expected_sysmem_size = 10U * 256U * 1024U; /* 0x00280000 (overrides 0x260000 default) */

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id                = BRCM_CHIP_ID_4387;
    hw.chip_rev               = 5U; /* Real Apple BCM4387 C2 rev 5 */
    hw.tcm_base               = 0x00740000U;
    hw.tcm_size               = expected_sysmem_size;
    hw.tcm                    = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.auto_boot_fw           = true;
    hw.enable_erom            = true;
    hw.reject_legacy_wrap_win = true; /* Enforce ZERO cfg 0x70 / BAR0+0x1000 accesses */
    hw.erom_base              = 0x1810F000U;
    hw.arm_base               = 0x18007000U;
    hw.arm_wrap_base          = 0x18107000U;
    hw.pcie2_base             = 0x18005000U;
    hw.sysmem_base            = 0x18008000U;
    hw.sysmem_wrap_base       = 0x18108000U;
    hw.d11_wrap_base          = 0x18101000U;
    hw.d11_wrap_base2         = 0x18102000U;
    hw.sysmem_bank_count      = 10U; /* 10 banks * ((31+1)*8192 = 256 KiB) = 0x280000 */
    hw.sysmem_bank_info       = 31U;
    hw.reject_bar3_cfg_on_rev64 = true; /* Enforce upstream pcie.c: NEVER touch 0x4F4 on rev >= 64! */
    hw.enforce_tcm_arm_up       = true; /* Enforce ARM out-of-reset + clocked on every BAR2 access */
    hw.pcie2_bar2_cfg           = 0x00001800U;
    hw.pcie2_bar3_cfg           = 0x00002400U;
    hw.d11_ioctrl             = BRCM_D11_IOCTL_PHYRESET;
    hw.d11_2_ioctrl           = BRCM_D11_IOCTL_PHYRESET;
    CHECK(hw.tcm != NULL);

    /*
     * Realistic BCM4387 C2 BCMA DMP EROM:
     *   - ARMCA7 with MASTER_PORT, decoy SWRAP (0x18199000) before real MWRAP (0x18107000)
     *   - PCIe2 rev 68 with MASTER_PORT + MWRAP
     *   - SYSMEM with a large SIZE_DESC memory window (0x00740000) BEFORE its 4K reg slave (0x18008000) + SWRAP
     *   - Dual-band RSDB 802.11 cores (D11 #1 & D11 #2)
     */
    size_t ew = 0U;
    /* ARMCA7 */
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCA7 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x00000000U | BRCM_DMP_DESC_MASTER_PORT;
    hw.erom_words[ew++] = 0x18007000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18199000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18107000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* PCIe2 rev 68 */
    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x00000000U | BRCM_DMP_DESC_MASTER_PORT;
    hw.erom_words[ew++] = 0x18005000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18105000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* SYSMEM: large SIZE_DESC TCM aperture first (must NOT clobber 4K reg base!) */
    hw.erom_words[ew++] = (BRCM_CORE_ID_SYSMEM << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x00740000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_DESC << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x00280000U; /* SIZE_DESC companion word */
    hw.erom_words[ew++] = 0x18008000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18108000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* D11 #1 (Main band) */
    hw.erom_words[ew++] = (BRCM_CORE_ID_80211 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (80U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18001000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18101000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* D11 #2 (RSDB auxiliary band) */
    hw.erom_words[ew++] = (BRCM_CORE_ID_80211 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (80U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18002000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18102000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev.erom_probed && dev.pcie2_is_64 && dev.pcie2_rev == 68U);
    CHECK(dev.arm_core_base == 0x18007000U && dev.arm_wrap_base == 0x18107000U);
    CHECK(dev.pcie2_core_base == 0x18005000U && dev.pcie2_wrap_base == 0x18105000U);
    CHECK(dev.sysmem_core_base == 0x18008000U && dev.sysmem_wrap_base == 0x18108000U);
    CHECK(dev.d11_core_base == 0x18001000U && dev.d11_wrap_base == 0x18101000U);
    CHECK(dev.d11_core_base2 == 0x18002000U && dev.d11_wrap_base2 == 0x18102000U);
    CHECK(dev.tcm_size == expected_sysmem_size);
    CHECK(dev.bar2_synced);
    CHECK(hw.bar2_cfg_sync_count >= 1U && hw.bar3_cfg_sync_count == 0U);
    CHECK(hw.legacy_wrap_access_count == 0U);

    /* Prepare BCM4387 C2 raw firmware & NVRAM */
    uint8_t raw_fw[128];
    memset(raw_fw, 0xA5, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xB610F361U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);

    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    uint32_t nv_token = 0U;
    const char *nv_txt = "macaddr=14:98:77:43:87:c2\nccode=US\nregrev=0\n";
    CHECK(brcm_nvram_encode(nv_txt, strlen(nv_txt), nv_blob, sizeof(nv_blob), &nv_len, &nv_token) == BRCM_OK);

    /* Unsynced/corrupted BAR2 readback MUST be caught immediately as BRCM_ERR_HW_FAULT */
    brcm_pcie_shared_info_t shared;
    hw.corrupt_bar2_readback = true;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 20U, &shared) == BRCM_ERR_HW_FAULT);

    /* Restore coherent BAR2 and verify full BCM4387 C2 boot sequence */
    hw.corrupt_bar2_readback = false;
    hw.fw_running = false;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    CHECK(hw.legacy_wrap_access_count == 0U);
    CHECK(hw.bar2_cfg_sync_count >= 2U);
    /* Both RSDB D11 cores must have PHYCLOCKEN set and PHYRESET cleared */
    CHECK((hw.d11_ioctrl & BRCM_D11_IOCTL_PHYCLOCKEN) != 0U && (hw.d11_ioctrl & BRCM_D11_IOCTL_PHYRESET) == 0U);
    CHECK((hw.d11_2_ioctrl & BRCM_D11_IOCTL_PHYCLOCKEN) != 0U && (hw.d11_2_ioctrl & BRCM_D11_IOCTL_PHYRESET) == 0U);
    /* SYSMEM core must be clocked & out of reset */
    CHECK((hw.sysmem_ioctrl & BRCM_IOCTRL_CLK) != 0U && (hw.sysmem_resetctl & BRCM_RESETCTL_RESET) == 0U);
    /* CA7 resetvec written to BAR2+0, CPUHALT cleared, rev 7 extended device_cap parsed */
    CHECK(hw.bar2_resetvec == 0xB610F361U);
    CHECK(hw.seen_nvram_token == nv_token);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CPUHALT) == 0U);
    CHECK(shared.version == 7U && shared.device_cap == 0x00010407U);

    /* Verify fixed WDI BSS Entry List wire layout (Beacon=0x000A 12B fixed body; Channel=[ch, band]) */
    brcm_bss_cache_t cache;
    brcm_bss_cache_reset(&cache, 1U);
    cache.count = 1U;
    cache.entries[0].valid = true;
    cache.entries[0].bssid[0] = 0x10U; cache.entries[0].bssid[1] = 0x20U;
    cache.entries[0].bssid[2] = 0x30U; cache.entries[0].bssid[3] = 0x40U;
    cache.entries[0].bssid[4] = 0x50U; cache.entries[0].bssid[5] = 0x60U;
    cache.entries[0].beacon_period = 100U;
    cache.entries[0].capability    = 0x0411U;
    cache.entries[0].channel       = 149U;
    cache.entries[0].band          = BRCM_BAND_5G;
    cache.entries[0].rssi          = -55;
    cache.entries[0].ie_len        = 6U;
    cache.entries[0].ie_data[0] = 0U; cache.entries[0].ie_data[1] = 4U;
    memcpy(cache.entries[0].ie_data + 2U, "Test", 4U);

    uint8_t bss_buf[512];
    size_t bss_len = 0U;
    CHECK(brcm_wdi_build_bss_entry_list(&cache, bss_buf, sizeof(bss_buf), &bss_len) == BRCM_OK);
    CHECK(brcm_get_le16(bss_buf) == BRCM_WDI_TLV_BSS_ENTRY);

    /* Walk inner TLVs of BSS_ENTRY */
    uint16_t outer_len = brcm_get_le16(bss_buf + 2U);
    CHECK((size_t)outer_len + 4U == bss_len);
    size_t pos = 4U;
    bool saw_bssid = false, saw_sig = false, saw_chan = false, saw_beacon = false;
    while (pos + 4U <= bss_len) {
        uint16_t tid = brcm_get_le16(bss_buf + pos);
        uint16_t tln = brcm_get_le16(bss_buf + pos + 2U);
        const uint8_t *tv = bss_buf + pos + 4U;
        CHECK(pos + 4U + tln <= bss_len);
        if (tid == BRCM_WDI_TLV_BSSID) {
            CHECK(tln == 6U && memcmp(tv, cache.entries[0].bssid, 6U) == 0);
            saw_bssid = true;
        } else if (tid == BRCM_WDI_TLV_BSS_ENTRY_SIGNAL_INFO) {
            CHECK(tln == 8U && (int32_t)brcm_get_le32(tv + 0U) == -55);
            saw_sig = true;
        } else if (tid == BRCM_WDI_TLV_BSS_ENTRY_CHANNEL_INFO) {
            /* WDK order: ChannelNumber first, BandId second */
            CHECK(tln == 8U && brcm_get_le32(tv + 0U) == 149U && brcm_get_le32(tv + 4U) == BRCM_WDI_BAND_ID_5000);
            saw_chan = true;
        } else if (tid == BRCM_WDI_TLV_BEACON_FRAME) {
            /* WDK WDI_TLV_BEACON_FRAME (0x000A): 12-byte fixed body + 6-byte IEs (NO 24B MAC header) */
            CHECK(tln == 18U);
            CHECK(brcm_get_le16(tv + 8U) == 100U && brcm_get_le16(tv + 10U) == 0x0411U);
            CHECK(memcmp(tv + 12U, cache.entries[0].ie_data, 6U) == 0);
            saw_beacon = true;
        }
        pos += 4U + tln;
    }
    CHECK(saw_bssid && saw_sig && saw_chan && saw_beacon);

    /* Verify all 4 new WDI async indication TLV builders */
    uint8_t ind_buf[256];
    size_t ind_len = 0U;
    static const uint8_t kBssid[6] = { 0xAAU, 0xBBU, 0xCCU, 0xDDU, 0xEEU, 0xFFU };

    CHECK(brcm_wdi_build_assoc_result(kBssid, (const uint8_t *)"AppleWiFi6", 10U,
                                      0U, 0U, BRCM_WDI_AUTH_RSNA_PSK, BRCM_WDI_CIPHER_CCMP,
                                      BRCM_WDI_BAND_ID_5000, 8U,
                                      ind_buf, sizeof(ind_buf), &ind_len) == BRCM_OK);
    CHECK(ind_len > 20U && brcm_get_le16(ind_buf) == BRCM_WDI_TLV_ASSOCIATION_RESULT);

    CHECK(brcm_wdi_build_link_state_change(kBssid, 1200000U, 1200000U, 95U,
                                           ind_buf, sizeof(ind_buf), &ind_len) == BRCM_OK);
    CHECK(ind_len == 4U + 15U && brcm_get_le16(ind_buf) == BRCM_WDI_TLV_LINK_STATE_CHANGE_PARAMS);
    CHECK(memcmp(ind_buf + 4U, kBssid, 6U) == 0);
    CHECK(brcm_get_le32(ind_buf + 10U) == 1200000U && ind_buf[18] == 95U);

    CHECK(brcm_wdi_build_disassociation(kBssid, 3U, true,
                                        ind_buf, sizeof(ind_buf), &ind_len) == BRCM_OK);
    CHECK(ind_len == (4U + 10U) + (4U + 1U));
    CHECK(brcm_get_le16(ind_buf) == BRCM_WDI_TLV_DISASSOC_IND_PARAMETERS);
    CHECK(brcm_get_le32(ind_buf + 10U) == 3U);
    CHECK(brcm_get_le16(ind_buf + 14U) == BRCM_WDI_TLV_NEED_PEER_CLEANUP && ind_buf[18] == 1U);

    CHECK(brcm_wdi_build_radio_status(true, false, ind_buf, sizeof(ind_buf), &ind_len) == BRCM_OK);
    CHECK(ind_len == 4U + 2U && brcm_get_le16(ind_buf) == BRCM_WDI_TLV_RADIO_STATE);
    CHECK(ind_buf[4] == 1U && ind_buf[5] == 0U); /* hw_on=1, sw_off=0 */

    free(hw.tcm);
    printf("  [PASS] BCM4387 C2 0x4E0/0x4F4 BAR2 sync, EROM MWRAP/dual-D11 & WDI indications verified.\n");
}

/* ==========================================================================
 * Test 12: BCM4387 BT 5.3 Full Converged IPC Handshake, HCI State Machine
 *          & Mapped-DMA ACL/SCO Multiplexed Round-Trip
 * ========================================================================== */

static void test_bt_converged_ipc_full_handshake_and_hci_bringup(void)
{
    printf("[TEST 12] BCM4387 BT 5.3 Converged IPC handshake, HCI bringup & ACL/SCO rings...\n");

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_bt_hw_t bthw;
    memset(&bthw, 0, sizeof(bthw));
    bthw.vendor_id       = BRCM_PCI_VENDOR_ID;
    bthw.device_id       = BRCM_PCI_DEV_BCM4387_BT;
    bthw.host_dma        = dma_slab;
    bthw.host_iova_base  = 0x0000000A80000000ULL;
    bthw.host_dma_size   = dma_bytes;
    bthw.rti_sim_enabled = true;

    brcm_device_t btdev;
    CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                           BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                           &g_mock_bt_ops, &bthw) == BRCM_OK);

    /* Verify exact BCM4387 PCIe config space windows from hci_bcm4377.c */
    CHECK(bthw.bar0_win1 == BRCM_BT_BAR0_WINDOW1_4387);
    CHECK(bthw.bar0_win2 == BRCM_BT_BAR0_WINDOW2_4387);
    CHECK(bthw.bar0_core2_win1 == BRCM_BT_BAR0_CORE2_WINDOW1_DEFAULT);
    CHECK(bthw.bar0_core2_win2 == BRCM_BT_BAR0_CORE2_WINDOW2_4387);
    CHECK(bthw.bar2_win == BRCM_BT_BAR2_WINDOW_DEFAULT);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT19) == 0U);

    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, bthw.host_iova_base, dma_bytes) == BRCM_OK);

    brcm_bt_config_t cfg;
    brcm_bt_default_config(&cfg);
    cfg.enable_sco = true;

    brcm_bt_pcie_t bt;
    CHECK(brcm_bt_init(&bt, &btdev, &pool, &cfg) == BRCM_OK);
    CHECK(bt.state == BRCM_BT_STATE_INIT);
    CHECK(brcm_dma_is_aligned(bt.ctx_dma.iova));

    /* Verify 0x68-byte Converged IPC context structure byte-for-byte (zero "BTPC" magic!) */
    const uint8_t *ctx_wire = (const uint8_t *)bt.ctx_dma.vaddr;
    CHECK(memcmp(ctx_wire, "BTPC", 4U) != 0);
    CHECK(brcm_get_le16(ctx_wire + 0x00U) == BRCM_BT_IPC_CTX_VERSION);
    CHECK(brcm_get_le16(ctx_wire + 0x02U) == BRCM_BT_IPC_CTX_SIZE);
    CHECK(brcm_get_le32(ctx_wire + 0x04U) == BRCM_BT_IPC_CAP_ENABLED);
    CHECK(brcm_get_le16(ctx_wire + 0x30U) == BRCM_BT_N_COMPLETION_RINGS);
    CHECK(brcm_get_le16(ctx_wire + 0x32U) == BRCM_BT_N_TRANSFER_RINGS);
    CHECK(brcm_get_le64(ctx_wire + 0x34U) == bt.comp_rings[BRCM_BT_COMP_RING_ACK_CONTROL].dma.iova);
    CHECK(brcm_get_le64(ctx_wire + 0x3CU) == bt.xfer_rings[BRCM_BT_XFER_RING_CONTROL].dma.iova);

    /* RTI boot handshake (0 -> 2, RTI status 0 -> 1 -> 2) */
    uint32_t bs = 0U, rs = 0U;
    CHECK(brcm_bt_rti_boot(&bt, bthw.host_iova_base + 0x60000ULL, 512U * 1024U, 100U, &bs, &rs) == BRCM_OK);
    CHECK(bs == 2U && rs == 2U && bt.rti_booted && bt.state == BRCM_BT_STATE_RTI_BOOTED);

    /* Control Ring setup: 4 completion rings (ACK/EVENT HCI_ACL + ACK/EVENT SCO) + 6 transfer rings */
    CHECK(brcm_bt_setup_rings(&bt, 100U) == BRCM_OK);
    CHECK(bt.rings_ready && bt.state == BRCM_BT_STATE_RINGS_READY);
    CHECK(bthw.create_comp_count == 4U);
    CHECK(bthw.create_xfer_count == 6U);
    CHECK(bthw.doorbell_ring_bits_checked >= 10U);
    CHECK((bthw.xfer_rings[BRCM_BT_XFER_RING_HCI_D2H].flags & BRCM_BT_XFER_RING_FLAG_VIRTUAL) != 0U);
    CHECK(bthw.xfer_rings[BRCM_BT_XFER_RING_HCI_D2H].iova == 0ULL);
    CHECK(bthw.xfer_rings[BRCM_BT_XFER_RING_ACL_D2H].d2h_count > 0U);
    CHECK((bthw.xfer_rings[BRCM_BT_XFER_RING_SCO_D2H].flags &
           (BRCM_BT_XFER_RING_FLAG_VIRTUAL | BRCM_BT_XFER_RING_FLAG_SYNC)) ==
          (BRCM_BT_XFER_RING_FLAG_VIRTUAL | BRCM_BT_XFER_RING_FLAG_SYNC));
    CHECK(bthw.xfer_rings[BRCM_BT_XFER_RING_SCO_D2H].iova == 0ULL);

    /* Full HCI bringup state machine: Reset -> Set Event Mask -> Read Local Version -> Read BD_ADDR */
    brcm_hci_event_t evt;
    CHECK(brcm_bt_send_hci_reset(&bt) == BRCM_OK);
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK);
    CHECK(evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE && evt.cmd_opcode == BRCM_HCI_OP_RESET && evt.status == 0U);
    CHECK(bt.state == BRCM_BT_STATE_READY);

    CHECK(brcm_bt_send_set_event_mask(&bt, NULL) == BRCM_OK);
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK);
    CHECK(evt.cmd_opcode == BRCM_HCI_OP_SET_EVENT_MASK && evt.status == 0U);
    CHECK(bt.local_info.event_mask_set);

    CHECK(brcm_bt_send_read_local_version(&bt) == BRCM_OK);
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK);
    CHECK(evt.cmd_opcode == BRCM_HCI_OP_READ_LOCAL_VER && evt.status == 0U);
    CHECK(bt.local_info.has_local_version);
    CHECK(bt.local_info.hci_version == 0x0CU && bt.local_info.manufacturer == 0x000FU);
    CHECK(bt.local_info.lmp_subversion == 0x4387U);

    CHECK(brcm_bt_send_read_bd_addr(&bt) == BRCM_OK);
    CHECK(brcm_bt_process_event(&bt, &evt) == BRCM_OK);
    CHECK(evt.cmd_opcode == BRCM_HCI_OP_READ_BD_ADDR && evt.status == 0U);
    CHECK(bt.local_info.has_bd_addr);
    static const uint8_t kExpectedBdAddr[6] = { 0xC2U, 0x87U, 0x43U, 0x77U, 0x98U, 0x14U };
    CHECK(memcmp(bt.local_info.bd_addr, kExpectedBdAddr, 6U) == 0);

    /* Interleaved HCI Command + 512-byte mapped-DMA ACL TX/RX + SCO TX/RX over shared EVENT_HCI_ACL */
    uint8_t acl_tx[512];
    for (size_t i = 0U; i < sizeof(acl_tx); i++) {
        acl_tx[i] = (uint8_t)((i * 29U + 7U) & 0xFFU);
    }
    uint16_t d2h_acl_before = bthw.xfer_rings[BRCM_BT_XFER_RING_ACL_D2H].d2h_count;
    CHECK(brcm_bt_send_read_bd_addr(&bt) == BRCM_OK);
    CHECK(brcm_bt_acl_tx(&bt, 0x2042U, acl_tx, (uint16_t)sizeof(acl_tx)) == BRCM_OK);

    /* Both HCI Event AND ACL packet share COMP_RING_EVENT_HCI_ACL; verify lossless demux! */
    CHECK(brcm_bt_poll_completions(&bt) >= 2U);
    CHECK(brcm_bt_recv_hci_event(&bt, &evt) == BRCM_OK);
    CHECK(evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE && evt.cmd_opcode == BRCM_HCI_OP_READ_BD_ADDR);

    uint16_t rx_handle = 0U, rx_len = 0U;
    uint8_t acl_rx[600];
    CHECK(brcm_bt_acl_rx(&bt, &rx_handle, acl_rx, (uint16_t)sizeof(acl_rx), &rx_len) == BRCM_OK);
    CHECK(rx_handle == 0x2042U && rx_len == sizeof(acl_tx) && memcmp(acl_rx, acl_tx, sizeof(acl_tx)) == 0);
    /* Consumed ACL_D2H DMA buffer must have been automatically reposted! */
    CHECK(bthw.xfer_rings[BRCM_BT_XFER_RING_ACL_D2H].d2h_count == d2h_acl_before);

    /* Verify SCO TX/RX round-trip */
    static const uint8_t kScoPayload[24] = {
        0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U,
        0x99U, 0xAAU, 0xBBU, 0xCCU, 0xDDU, 0xEEU, 0xFFU, 0x01U,
        0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x07U, 0x08U, 0x09U
    };
    CHECK(brcm_bt_sco_tx(&bt, 0x0012U, kScoPayload, (uint8_t)sizeof(kScoPayload)) == BRCM_OK);
    /* In RTI mode SCO_H2D is SYNC (hardware-polled without doorbell, per Linux hci_bcm4377.c) */
    mock_bt_process_xfer_ring(&bthw, mock_bt_get_ctx(&bthw), BRCM_BT_XFER_RING_SCO_H2D);
    uint16_t sco_handle = 0U;
    uint8_t sco_rx[64], sco_rx_len = 0U;
    CHECK(brcm_bt_sco_rx(&bt, &sco_handle, sco_rx, (uint8_t)sizeof(sco_rx), &sco_rx_len) == BRCM_OK);
    CHECK(sco_handle == 0x0012U && sco_rx_len == sizeof(kScoPayload) &&
          memcmp(sco_rx, kScoPayload, sizeof(kScoPayload)) == 0);

    /* DIRQL-safe MSI ack must perform zero MMIO reads/writes */
    uint32_t bar0_rd_before = bthw.bar0_rd_count;
    uint32_t bar0_wr_before = bthw.bar0_wr_count;
    (void)brcm_bt_msi_ack(&bt);
    CHECK(bthw.bar0_rd_count == bar0_rd_before && bthw.bar0_wr_count == bar0_wr_before);

    /* Clean ring teardown (DESTROY_XFER + DESTROY_COMP) & shutdown */
    CHECK(brcm_bt_teardown_rings(&bt, 100U) == BRCM_OK);
    CHECK(!bt.rings_ready);
    CHECK(bthw.destroy_xfer_count == 6U);
    CHECK(bthw.destroy_comp_count == 4U);
    CHECK(brcm_bt_shutdown(&bt) == BRCM_OK);
    CHECK(!bt.initialized && bt.state == BRCM_BT_STATE_UNINIT);

    free(dma_slab);
    printf("  [PASS] BCM4387 BT 5.3 Converged IPC handshake, HCI bringup & ACL/SCO rings verified.\n");
}

/* ==========================================================================
 * Test 13: Real Apple M2 BCM4387 C2 Hardware Regression Suite
 *          (ARMCR4 TCM 1K-block probe, ARM out-of-reset during BAR2 TCM,
 *           3x D11 coredisable-only, 0x4E0-only on rev>=64, invalid EROM
 *           descriptor skip, odd-length raw Apple FW, RAW1 NVRAM, SMAR,
 *           ringmem+0 & HOST_CAP preservation, 36-bit M2 16 GiB DMA)
 * ========================================================================== */

static void test_bcm4387_c2_m2_live_hw_regressions(void)
{
    printf("[TEST 13] Apple M2 BCM4387 C2 ARMCR4/1K-TCM/3xD11/0x4E0/36-bit DMA regressions...\n");

    /* 8 banks * 256 KiB (8K units) + 1 trailing bank * 64 KiB (1K units) = 0x210000 */
    const uint32_t expected_cr4_tcm_size = (8U * 256U * 1024U) + (64U * 1024U);
    const size_t   dma_bytes = 512U * 1024U;
    uint8_t       *dma_slab  = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id                  = BRCM_CHIP_ID_4387;
    hw.chip_rev                 = 7U; /* Real Apple M2 BCM4387 C2 rev 7 */
    hw.tcm_base                 = 0x00740000U;
    hw.tcm_size                 = expected_cr4_tcm_size;
    hw.tcm                      = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma                 = dma_slab;
    hw.host_iova_base           = 0x0000000BDE500000ULL; /* 36-bit M2 16 GiB RAM IOVA! */
    hw.host_dma_size            = dma_bytes;
    hw.auto_boot_fw             = true;
    hw.enable_erom              = true;
    hw.reject_legacy_wrap_win   = true;
    hw.enforce_tcm_arm_up       = true; /* Traps immediately if BAR2 TCM touched with ARM in reset! */
    hw.reject_bar3_cfg_on_rev64 = true; /* Traps immediately if 0x4F4 touched on PCIe2 rev >= 64! */
    hw.erom_base                = 0x1810F000U;
    hw.arm_base                 = 0x18002000U;
    hw.arm_wrap_base            = 0x18102000U;
    hw.pcie2_base               = 0x18003000U;
    hw.d11_wrap_base            = 0x18101000U;
    hw.d11_wrap_base2           = 0x18104000U;
    hw.d11_wrap_base3           = 0x18105000U;
    /* Cold-boot hardware state: ARMCR4 & all 3 D11 cores start held in reset */
    hw.arm_resetctl             = BRCM_RESETCTL_RESET;
    hw.d11_resetctl             = BRCM_RESETCTL_RESET;
    hw.d11_2_resetctl           = BRCM_RESETCTL_RESET;
    hw.d11_3_resetctl           = BRCM_RESETCTL_RESET;
    /* ARMCR4_CAP: 4 ATCM banks + 5 BTCM banks = 9 banks total */
    hw.armcr4_cap               = (5U << BRCM_ARMCR4_TCBBNB_SHIFT) | (4U << BRCM_ARMCR4_TCBANB_SHIFT);
    for (uint32_t b = 0U; b < 8U; b++) {
        hw.armcr4_bankinfo[b] = 31U; /* (31 + 1) * 8192 = 256 KiB */
    }
    hw.armcr4_bankinfo[8] = BRCM_ARMCR4_BLK_1K_MASK | 63U; /* (63 + 1) * 1024 = 64 KiB */
    hw.pcie2_bar2_cfg     = 0x00001800U;
    hw.pcie2_bar3_cfg     = 0x00002400U;
    hw.shared_extra_flags = BRCM_PCIE_SHARED_DMA_INDEX |
                            BRCM_PCIE_SHARED_DMA_2B_IDX |
                            BRCM_PCIE_SHARED_HOSTRDY_DB1 |
                            BRCM_PCIE_SHARED_DAR;
    CHECK(hw.tcm != NULL);

    /*
     * Realistic Apple BCM4387 C2 EROM with:
     *   - Invalid descriptors (VALID bit = 0: 0x00000004, 0x12340002) -> MUST skip, NOT abort!
     *   - ARMCR4 (0x83E) with MASTER_PORT, low TCM SIZE_DESC, decoy SWRAP, real MWRAP
     *   - PCIe2 (0x83C, rev 68) with MASTER_PORT + MWRAP
     *   - 3x D11 (0x812) cores
     */
    size_t ew = 0U;
    hw.erom_words[ew++] = 0x00000004U; /* Invalid descriptor (VALID=0) before first component */
    hw.erom_words[ew++] = BRCM_DMP_DESC_EMPTY;

    /* ARMCR4 (0x83E) */
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCR4 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (7U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = BRCM_DMP_DESC_MASTER_PORT;
    hw.erom_words[ew++] = 0x00740000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_DESC << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = expected_cr4_tcm_size;
    hw.erom_words[ew++] = 0x18002000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18199000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18102000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* Stray invalid descriptor between components */
    hw.erom_words[ew++] = 0x12340002U;

    /* PCIe2 rev 68 */
    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = BRCM_DMP_DESC_MASTER_PORT;
    hw.erom_words[ew++] = 0x18003000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18103000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* 3x D11 (802.11) cores matching real BCM4387 C2 */
    const uint32_t d11_bases[3] = { 0x18001000U, 0x18004000U, 0x18005000U };
    const uint32_t d11_wraps[3] = { 0x18101000U, 0x18104000U, 0x18105000U };
    for (uint32_t d = 0U; d < 3U; d++) {
        hw.erom_words[ew++] = (BRCM_CORE_ID_80211 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = (80U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = BRCM_DMP_DESC_MASTER_PORT;
        hw.erom_words[ew++] = d11_bases[d] | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                              (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
        hw.erom_words[ew++] = d11_wraps[d] | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                              (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    }
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev.erom_probed && dev.cpu_type == BRCM_CPU_ARMCR4);
    CHECK(dev.pcie2_is_64 && dev.pcie2_rev == 68U);
    CHECK(dev.arm_core_base == 0x18002000U && dev.arm_wrap_base == 0x18102000U);
    CHECK(dev.d11_core_count == 3U);
    CHECK(dev.d11_wrap_bases[0] == 0x18101000U &&
          dev.d11_wrap_bases[1] == 0x18104000U &&
          dev.d11_wrap_bases[2] == 0x18105000U);
    /* Exact 1K-block ARMCR4 TCM ramsize must override default 0x260000 */
    CHECK(dev.tcm_size == expected_cr4_tcm_size);
    /* Only 0x4E0 synced, ZERO 0x4F4 accesses on rev >= 64 */
    CHECK(hw.bar2_cfg_sync_count >= 1U && hw.bar3_cfg_sync_count == 0U);

    /* Real Apple BCM4387 raw Thumb-2 firmware header (62 f3 32 b4, odd length 129B, NO HDR0!) */
    uint8_t raw_apple_fw[129];
    memset(raw_apple_fw, 0x3C, sizeof(raw_apple_fw));
    raw_apple_fw[0] = 0x62U; raw_apple_fw[1] = 0xF3U;
    raw_apple_fw[2] = 0x32U; raw_apple_fw[3] = 0xB4U;
    raw_apple_fw[128] = 0x99U;

    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_apple_fw, sizeof(raw_apple_fw), &fw_img) == BRCM_OK);
    CHECK(!fw_img.had_trx_header);
    CHECK(fw_img.payload_len == 129U);
    CHECK(fw_img.reset_vec_word == 0xB432F362U);

    /* Apple NVRAM including RAW1=... entry (must be skipped cleanly per Linux firmware.c) */
    static const char apple_nv[] =
        "NVRAMRev=$Rev: 1050221 $\n"
        "RAW1=0xdeadbeef\n"
        "sromrev=11\n"
        "boardrev=0x1200\n"
        "ccode=XZ\n";
    uint8_t nv_blob[256];
    size_t nv_len = 0U;
    uint32_t nv_token = 0U;
    CHECK(brcm_nvram_encode(apple_nv, strlen(apple_nv), nv_blob, sizeof(nv_blob), &nv_len, &nv_token)
          == BRCM_OK);
    /* Verify RAW1 was stripped (portable byte scan, ISO C11) */
    bool found_raw1 = false;
    for (size_t k = 0U; k + 4U <= nv_len; k++) {
        if (memcmp(nv_blob + k, "RAW1", 4U) == 0) {
            found_raw1 = true;
            break;
        }
    }
    CHECK(!found_raw1);

    /* Upload & boot: enforce_tcm_arm_up proves BAR2+0x740000 is ONLY accessed with ARMCR4 up! */
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    CHECK(hw.bar2_resetvec == 0xB432F362U);
    CHECK(hw.seen_fw_first_word == 0xB432F362U);
    CHECK(hw.tcm[128] == 0x99U);
    CHECK(hw.bar3_cfg_sync_count == 0U);
    /* All 3 D11 cores MUST remain held in reset with PHYCLOCKEN|FGC|CLK (NEVER prematurely released!) */
    CHECK((hw.d11_resetctl & BRCM_RESETCTL_RESET) != 0U);
    CHECK((hw.d11_2_resetctl & BRCM_RESETCTL_RESET) != 0U);
    CHECK((hw.d11_3_resetctl & BRCM_RESETCTL_RESET) != 0U);
    CHECK((hw.d11_ioctrl & (BRCM_D11_IOCTL_PHYCLOCKEN | BRCM_IOCTRL_FGC | BRCM_IOCTRL_CLK)) ==
          (BRCM_D11_IOCTL_PHYCLOCKEN | BRCM_IOCTRL_FGC | BRCM_IOCTRL_CLK));
    CHECK((hw.d11_3_ioctrl & (BRCM_D11_IOCTL_PHYCLOCKEN | BRCM_IOCTRL_FGC | BRCM_IOCTRL_CLK)) ==
          (BRCM_D11_IOCTL_PHYCLOCKEN | BRCM_IOCTRL_FGC | BRCM_IOCTRL_CLK));
    /* ARMCR4 must be running (reset=0, CLK=1, CPUHALT=0) */
    CHECK((hw.arm_resetctl & BRCM_RESETCTL_RESET) == 0U);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CPUHALT) == 0U);
    CHECK((hw.arm_ioctrl & BRCM_IOCTRL_CLK) != 0U);

    /* Plant firmware metadata sentinels in ringmem[i]+0 and shared+84/+112 before brcm_msgbuf_init */
    for (uint32_t r = 0U; r < BRCM_RING_COMMON_HW_COUNT; r++) {
        uint8_t *desc = hw.tcm + (hw.ringmem_tcm_addr - hw.tcm_base) + r * BRCM_TCM_RINGMEM_DESC_SIZE;
        brcm_put_le32(desc + 0U, 0x01020000U | r);
    }
    uint8_t *sh_tcm = hw.tcm + (hw.shared_tcm_addr - hw.tcm_base);
    brcm_put_le32(sh_tcm + BRCM_SHARED_HOST_CAP_OFF, 0xCAFE1234U);
    brcm_put_le32(sh_tcm + BRCM_SHARED_HOST_CAP2_OFF, 0xBEEF5678U);

    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    hw.msgbuf_sim_enabled = true;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    /* Verify ringmem[i]+0 firmware metadata and shared+84/+112 were NOT clobbered */
    for (uint32_t r = 0U; r < BRCM_RING_COMMON_HW_COUNT; r++) {
        uint8_t *desc = hw.tcm + (hw.ringmem_tcm_addr - hw.tcm_base) + r * BRCM_TCM_RINGMEM_DESC_SIZE;
        CHECK(brcm_get_le32(desc + 0U) == (0x01020000U | r));
        uint64_t r_iova = (uint64_t)brcm_get_le32(desc + 8U) |
                          ((uint64_t)brcm_get_le32(desc + 12U) << 32);
        CHECK((r_iova >> 32) == 0x0000000BU); /* 36-bit M2 16 GiB RAM high bits preserved! */
    }
    CHECK(brcm_get_le32(sh_tcm + BRCM_SHARED_HOST_CAP_OFF) == 0xCAFE1234U);
    CHECK(brcm_get_le32(sh_tcm + BRCM_SHARED_HOST_CAP2_OFF) == 0xBEEF5678U);

    /* Verify 36-bit M2 RAM high address bits in scratch, ringupd, and ringinfo host idx pointers */
    CHECK(brcm_get_le32(sh_tcm + BRCM_SHARED_DMA_SCRATCH_ADR_OFF + 4U) == 0x0000000BU);
    CHECK(brcm_get_le32(sh_tcm + BRCM_SHARED_DMA_RINGUPD_ADR_OFF + 4U) == 0x0000000BU);
    uint8_t *ri_tcm = hw.tcm + (hw.ring_info_tcm_addr - hw.tcm_base);
    CHECK(brcm_get_le32(ri_tcm + 24U) == 0x0000000BU);
    CHECK(brcm_get_le32(ri_tcm + 32U) == 0x0000000BU);
    CHECK(brcm_get_le32(ri_tcm + 40U) == 0x0000000BU);
    CHECK(brcm_get_le32(ri_tcm + 48U) == 0x0000000BU);

    /* Verify SMAR (0x534D4152) firmware RAM size override works when present at payload+0x6C */
    brcm_put_le32(raw_apple_fw + 0x6CU, 0x534D4152U);
    brcm_put_le32(raw_apple_fw + 0x70U, 0x00200000U);
    hw.tcm_size   = 0x00200000U;
    hw.fw_running = false;
    CHECK(brcm_fw_parse_image(raw_apple_fw, sizeof(raw_apple_fw), &fw_img) == BRCM_OK);
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    CHECK(dev.tcm_size == 0x00200000U);

    /* Verify legacy PCIe2 rev <= 13 still syncs 0x4F4 while rev >= 64 never does */
    hw.reject_bar3_cfg_on_rev64 = false;
    dev.pcie2_rev               = 13U;
    dev.pcie2_is_64             = false;
    CHECK(brcm_pcie_sync_bar2_config(&dev) == BRCM_OK);
    CHECK(hw.bar3_cfg_sync_count == 1U);

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] Apple M2 BCM4387 C2 ARMCR4/1K-TCM/3xD11/0x4E0/36-bit DMA regressions verified.\n");
}

/* ==========================================================================
 * Test 14: M2 32-bit PCIe DART HVC (0xC6000020..22), HOSTRDY-before-DB0,
 *          4-byte DMA_INDEX (0x78818007), WL_EVENT rx_dataoffset, Console
 *          Circular Wraparound & BT 32-bit Host Window (lo=0, hi=0, sz=FFFFFE00)
 * ========================================================================== */

typedef struct mock_dart_el2_state {
    uint32_t mode;
    uint32_t next_iova;
    uint32_t regions;
    uint32_t mapped_bytes;
    uint32_t err_reg;
    uint64_t err_addr;
    uint32_t tcr0;
    uint32_t ttbr0;
    bool     fail_map;
    bool     unsupported;
} mock_dart_el2_state_t;

static mock_dart_el2_state_t g_mock_dart;

static uint64_t mock_dart_hvc_handler(uint64_t fid, uint64_t arg1, uint64_t arg2, uint64_t arg3)
{
    (void)arg3;
    if (g_mock_dart.unsupported) {
        return ~0ULL;
    }
    if (fid == WEL2_PCIE_DART_MAP) {
        if (g_mock_dart.fail_map || arg2 == 0ULL) {
            return 0ULL;
        }
        if (g_mock_dart.mode == APPLE_PCIE_DART_MODE_BYPASS) {
            return arg1;
        }
        uint64_t sub_off = arg1 & 0x3FFFULL;
        uint64_t aligned_sz = (arg2 + sub_off + 0x3FFFULL) & ~0x3FFFULL;
        uint64_t base_iova = (uint64_t)g_mock_dart.next_iova;
        g_mock_dart.next_iova += (uint32_t)aligned_sz;
        g_mock_dart.regions++;
        g_mock_dart.mapped_bytes += (uint32_t)aligned_sz;
        return base_iova + sub_off;
    }
    if (fid == WEL2_PCIE_DART_UNMAP) {
        if (g_mock_dart.mode == APPLE_PCIE_DART_MODE_TRANSLATED && g_mock_dart.regions > 0U) {
            uint64_t sub_off = arg1 & 0x3FFFULL;
            uint64_t aligned_sz = (arg2 + sub_off + 0x3FFFULL) & ~0x3FFFULL;
            g_mock_dart.regions--;
            if (g_mock_dart.mapped_bytes >= (uint32_t)aligned_sz) {
                g_mock_dart.mapped_bytes -= (uint32_t)aligned_sz;
            }
        }
        return 0ULL;
    }
    if (fid == WEL2_PCIE_DART_INFO) {
        switch (arg1) {
        case APPLE_PCIE_DART_INFO_MODE_ERR:
            return ((uint64_t)g_mock_dart.mode << 32) | (uint64_t)g_mock_dart.err_reg;
        case APPLE_PCIE_DART_INFO_ERR_ADDR:
            return g_mock_dart.err_addr;
        case APPLE_PCIE_DART_INFO_STATS:
            return ((uint64_t)g_mock_dart.regions << 32) | (uint64_t)g_mock_dart.mapped_bytes;
        case APPLE_PCIE_DART_INFO_TCR_TTBR:
            return ((uint64_t)g_mock_dart.tcr0 << 32) | (uint64_t)g_mock_dart.ttbr0;
        default:
            return ~0ULL;
        }
    }
    return ~0ULL;
}

static void test_m2_dart_hvc_hostrdy_order_rxoffset_console_wrap_and_bt_win(void)
{
    printf("[TEST 14] M2 PCIe DART HVC (0xC6000020..22), HOSTRDY order, console wrap & BT win...\n");

    /* 1. Unsupported / error fallback to raw PA */
    memset(&g_mock_dart, 0, sizeof(g_mock_dart));
    g_mock_dart.unsupported = true;
    apple_pcie_dart_set_hvc_fn(mock_dart_hvc_handler);

    bool mapped = true;
    uint64_t raw_pa = 0x0000000BD2650000ULL;
    CHECK(apple_pcie_dart_map(raw_pa, 512U * 1024U, &mapped) == raw_pa);
    CHECK(!mapped);
    apple_pcie_dart_info_t dinfo;
    CHECK(!apple_pcie_dart_query_info(&dinfo));
    CHECK(!dinfo.supported && dinfo.mode == APPLE_PCIE_DART_MODE_UNKNOWN);

    /* 2. Bypass mode (mode=1) */
    g_mock_dart.unsupported = false;
    g_mock_dart.mode        = APPLE_PCIE_DART_MODE_BYPASS;
    CHECK(apple_pcie_dart_map(raw_pa, 512U * 1024U, &mapped) == raw_pa);
    CHECK(mapped);
    CHECK(apple_pcie_dart_query_info(&dinfo) && dinfo.supported && dinfo.mode == APPLE_PCIE_DART_MODE_BYPASS);

    /* 3. Translated 32-bit mode (mode=2, exact Apple M2 dart-apcie0) */
    memset(&g_mock_dart, 0, sizeof(g_mock_dart));
    g_mock_dart.mode      = APPLE_PCIE_DART_MODE_TRANSLATED;
    g_mock_dart.next_iova = 0x01000000U;
    g_mock_dart.err_reg   = 0U;
    g_mock_dart.err_addr  = 0ULL;
    g_mock_dart.tcr0      = 0x00000080U;
    g_mock_dart.ttbr0     = 0x80012345U;

    /* Sub-16KiB offset preservation check */
    uint64_t sub_iova = apple_pcie_dart_map(0x0000000BD2651234ULL, 4096U, &mapped);
    CHECK(mapped && sub_iova < 0x100000000ULL && (sub_iova & 0x3FFFULL) == 0x1234ULL);
    CHECK(apple_pcie_dart_unmap(sub_iova, 4096U));

    /* Map 36-bit M2 WLAN DMA pool -> 32-bit DART IOVA */
    const size_t wlan_dma_bytes = 512U * 1024U;
    uint8_t *wlan_slab = (uint8_t *)alloc_dart_aligned(wlan_dma_bytes);
    uint64_t wlan_iova = apple_pcie_dart_map(0x0000000BD2650000ULL, wlan_dma_bytes, &mapped);
    CHECK(mapped && wlan_iova >= 0x01000000ULL && wlan_iova < 0xF0000000ULL);
    CHECK(brcm_dma_is_aligned(wlan_iova));

    /* Simulate exact live M2 BCM4387 C2 flags=0x78818007 (4-byte DMA_INDEX + HOSTRDY_DB1) */
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id              = BRCM_CHIP_ID_4387;
    hw.chip_rev             = 7U;
    hw.tcm_base             = 0x00740000U;
    hw.tcm_size             = 8U * 256U * 1024U; /* Matches 8 ARMCR4 banks * 256 KiB */
    hw.tcm                  = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma             = wlan_slab;
    hw.host_iova_base       = wlan_iova; /* 32-bit translated IOVA! */
    hw.host_dma_size        = wlan_dma_bytes;
    hw.auto_boot_fw         = true;
    hw.enable_erom          = true;
    hw.erom_base            = 0x1810F000U;
    hw.arm_base             = 0x18002000U;
    hw.arm_wrap_base        = 0x18102000U;
    hw.pcie2_base           = 0x18003000U;
    hw.d11_wrap_base        = 0x18101000U;
    hw.armcr4_cap           = (4U << BRCM_ARMCR4_TCBBNB_SHIFT) | (4U << BRCM_ARMCR4_TCBANB_SHIFT);
    for (uint32_t b = 0U; b < 8U; b++) {
        hw.armcr4_bankinfo[b] = 31U;
    }
    /* Exact live M2 flags 0x78818007 minus version/64bit: 4-byte DMA_INDEX (DMA_2B_IDX=0!) */
    hw.shared_extra_flags   = 0x78818000U;
    hw.shared_rx_dataoffset = 16U; /* Non-zero rx_dataoffset to verify WL_EVENT pull */
    hw.mock_mac[0] = 0xACU; hw.mock_mac[1] = 0xDEU; hw.mock_mac[2] = 0x48U;
    hw.mock_mac[3] = 0x00U; hw.mock_mac[4] = 0x11U; hw.mock_mac[5] = 0x22U;
    CHECK(hw.tcm != NULL);

    size_t ew = 0U;
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCR4 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (7U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = BRCM_DMP_DESC_MASTER_PORT;
    hw.erom_words[ew++] = 0x18002000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18102000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = BRCM_DMP_DESC_MASTER_PORT;
    hw.erom_words[ew++] = 0x18003000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18103000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xB432F362U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("boardrev=0x1200\n", 16U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);

    brcm_dma_pool_t wpool;
    CHECK(brcm_dma_pool_init(&wpool, wlan_slab, wlan_iova, wlan_dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    hw.msgbuf_sim_enabled = true;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &wpool, NULL) == BRCM_OK);

    /* Verify 4-byte host DMA indices + HOSTRDY_DB1 fired BEFORE DB0 while w_idx == 0 */
    CHECK(mb.use_host_idx && mb.dma_idx_sz == 4U);
    CHECK(hw.h2d_mb1_count == 1U && hw.h2d_mb0_count >= 1U);
    CHECK(hw.hostrdy_before_db0);
    CHECK(hw.h2d_w_at_hostrdy == 0U);
    CHECK(hw.ioctlresp_count == BRCM_MSGBUF_IOCTLRESP_COUNT);
    CHECK(hw.event_count == BRCM_MSGBUF_EVENT_BUF_COUNT);

    /* Verify ALL ringmem/scratch/ringupd/ringinfo DMA pointers are 32-bit (high 32 bits == 0) */
    uint8_t *sh_tcm = hw.tcm + (hw.shared_tcm_addr - hw.tcm_base);
    uint8_t *ri_tcm = hw.tcm + (hw.ring_info_tcm_addr - hw.tcm_base);
    CHECK(brcm_get_le32(sh_tcm + BRCM_SHARED_DMA_SCRATCH_ADR_OFF + 4U) == 0U);
    CHECK(brcm_get_le32(sh_tcm + BRCM_SHARED_DMA_RINGUPD_ADR_OFF + 4U) == 0U);
    CHECK(brcm_get_le32(ri_tcm + 24U) == 0U && brcm_get_le32(ri_tcm + 32U) == 0U);
    CHECK(brcm_get_le32(ri_tcm + 40U) == 0U && brcm_get_le32(ri_tcm + 48U) == 0U);
    for (uint32_t r = 0U; r < BRCM_RING_COMMON_HW_COUNT; r++) {
        uint8_t *desc = hw.tcm + (hw.ringmem_tcm_addr - hw.tcm_base) + r * BRCM_TCM_RINGMEM_DESC_SIZE;
        CHECK(brcm_get_le32(desc + 12U) == 0U);
        CHECK(brcm_get_le32(desc + 8U) >= 0x01000000U);
    }

    /* Verify IOCTL round-trip works over 4-byte host DMA indices + 32-bit DART IOVA */
    uint16_t tid = 0U;
    CHECK(brcm_msgbuf_cmd_get_mac(&mb, 0U, &tid) == BRCM_OK);
    brcm_ioctl_result_t ires;
    uint8_t mac_out[6];
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, mac_out, sizeof(mac_out)) == BRCM_OK);
    CHECK(ires.trans_id == tid && ires.resp_len == 6U && memcmp(mac_out, hw.mock_mac, 6U) == 0);

    /* Verify WL_EVENT skips shared.rx_dataoffset (16 bytes) before 0x886C Ethernet header */
    CHECK(hw.event_count > 0U);
    uint8_t *ev_dma = (uint8_t *)mock_iova_to_host(&hw, hw.event_iovas[0], 128U);
    CHECK(ev_dma != NULL);
    memset(ev_dma, 0xEE, 16U); /* Leading rx_dataoffset headroom */
    memset(ev_dma + 16U, 0, 112U);
    test_put_be16(ev_dma + 16U + 12U, BRCM_ETHERTYPE_BCM_EVENT);
    test_put_be16(ev_dma + 16U + 14U, 0x8001U);
    ev_dma[16U + 19U] = 0x00U; ev_dma[16U + 20U] = 0x10U; ev_dma[16U + 21U] = 0x18U;
    test_put_be32(ev_dma + 16U + 28U, BRCM_EV_LINK);
    test_put_be32(ev_dma + 16U + 32U, BRCM_E_STATUS_SUCCESS);

    uint8_t d2h_ev[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
    memset(d2h_ev, 0, sizeof(d2h_ev));
    d2h_ev[0] = (uint8_t)BRCM_MSGTYPE_WL_EVENT;
    brcm_put_le32(d2h_ev + 4U, hw.event_pktids[0]);
    brcm_put_le16(d2h_ev + 12U, 72U);
    mock_wlan_push_d2h(&hw, 0U, d2h_ev);

    brcm_ctrl_cmplt_kind_t kind = BRCM_CTRL_CMPLT_NONE;
    uint8_t ev_copy[128];
    size_t ev_len = 0U;
    CHECK(brcm_msgbuf_ctrl_poll(&mb, &kind, &ires, NULL, 0U, ev_copy, sizeof(ev_copy), &ev_len) == BRCM_OK);
    CHECK(kind == BRCM_CTRL_CMPLT_EVENT && ev_len == 72U);
    brcm_wl_event_t parsed_ev;
    CHECK(brcm_msgbuf_parse_wl_event(ev_copy, ev_len, &parsed_ev) == BRCM_OK);
    CHECK(parsed_ev.event_type == BRCM_EV_LINK && parsed_ev.status == BRCM_E_STATUS_SUCCESS);

    /* Verify brcm_msgbuf_read_console() circular buffer wraparound */
    {
        uint32_t con_tcm = hw.tcm_base + 0x2000U;
        uint32_t log_tcm = hw.tcm_base + 0x2100U;
        uint8_t *ring    = hw.tcm + 0x2100U;
        mb.shared.console_addr = con_tcm;

        /* Case A: Empty fresh buffer (write_idx=0, all zeros) -> 0 bytes */
        memset(ring, 0, 64U);
        brcm_put_le32(hw.tcm + 0x2000U + 8U, log_tcm);
        brcm_put_le32(hw.tcm + 0x2000U + 12U, 64U);
        brcm_put_le32(hw.tcm + 0x2000U + 16U, 0U);
        char out[128];
        CHECK(brcm_msgbuf_read_console(&mb, out, sizeof(out)) == 0U && out[0] == '\0');

        /* Case B: Wrapped buffer (bufsize=64, wr=10): [10..63] older + [0..9] newest */
        const char *older  = "OLDER_TAIL_LINE_0123456789abcdefghijklmnopqrstuvwxyzAB"; /* 54 chars */
        const char *newest = "NEW_HEAD!\n";                                           /* 10 chars */
        memcpy(ring + 10U, older, 54U);
        memcpy(ring + 0U, newest, 10U);
        brcm_put_le32(hw.tcm + 0x2000U + 16U, 10U);
        size_t got = brcm_msgbuf_read_console(&mb, out, sizeof(out));
        CHECK(got == 64U);
        CHECK(memcmp(out, older, 54U) == 0 && memcmp(out + 54U, newest, 10U) == 0);

        /* Case C: Exact wrap to wr=0 -> reads full 64-byte ring */
        brcm_put_le32(hw.tcm + 0x2000U + 16U, 0U);
        got = brcm_msgbuf_read_console(&mb, out, 20U); /* max_chars=19 -> last 19 bytes [45..63] */
        CHECK(got == 19U && memcmp(out, older + 35U, 19U) == 0);
    }

    /* 4. Bluetooth BCM4387 with 32-bit DART-mapped IOVA -> host_win lo=0, hi=0, sz=0xFFFFFE00 */
    const size_t bt_dma_bytes = 512U * 1024U;
    uint8_t *bt_slab = (uint8_t *)alloc_dart_aligned(bt_dma_bytes);
    uint64_t bt_iova = apple_pcie_dart_map(0x0000000BD3658000ULL, bt_dma_bytes, &mapped);
    CHECK(mapped && bt_iova >= 0x01000000ULL && bt_iova < 0xF0000000ULL);
    CHECK(brcm_dma_is_aligned(bt_iova));

    mock_bt_hw_t bthw;
    memset(&bthw, 0, sizeof(bthw));
    bthw.vendor_id       = BRCM_PCI_VENDOR_ID;
    bthw.device_id       = BRCM_PCI_DEV_BCM4387_BT;
    bthw.host_dma        = bt_slab;
    bthw.host_iova_base  = bt_iova;
    bthw.host_dma_size   = bt_dma_bytes;
    bthw.rti_sim_enabled = true;

    brcm_device_t btdev;
    CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                           BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                           &g_mock_bt_ops, &bthw) == BRCM_OK);
    brcm_dma_pool_t btpool;
    CHECK(brcm_dma_pool_init(&btpool, bt_slab, bt_iova, bt_dma_bytes) == BRCM_OK);
    brcm_bt_pcie_t bt;
    CHECK(brcm_bt_init(&bt, &btdev, &btpool, NULL) == BRCM_OK);
    CHECK((bt.ctx_dma.iova >> 32) == 0ULL);
    CHECK(bthw.host_win_lo == 0U && bthw.host_win_hi == 0U && bthw.host_win_sz == 0xFFFFFE00U);

    uint32_t bs = 0U, rs = 0U;
    uint64_t bt_fw_iova = bt_iova + 0x40000ULL;
    CHECK(brcm_bt_rti_boot(&bt, bt_fw_iova, 128U * 1024U, 100U, &bs, &rs) == BRCM_OK);
    CHECK(bs == 2U && rs == 2U && bt.rti_booted);
    CHECK(bthw.host_win_lo == 0U && bthw.host_win_hi == 0U && bthw.host_win_sz == 0xFFFFFE00U);
    CHECK(brcm_bt_setup_rings(&bt, 100U) == BRCM_OK);
    CHECK(bt.rings_ready);

    /* Query DART info and verify clean unmap leaves 0 active regions */
    CHECK(apple_pcie_dart_query_info(&dinfo));
    CHECK(dinfo.supported && dinfo.mode == APPLE_PCIE_DART_MODE_TRANSLATED);
    CHECK(dinfo.regions == 2U && dinfo.mapped_bytes == (uint32_t)(wlan_dma_bytes + bt_dma_bytes));
    CHECK(dinfo.tcr0 == 0x00000080U && dinfo.ttbr0 == 0x80012345U);
    CHECK(dinfo.tcr_ttbr == 0x0000008080012345ULL);

    CHECK(apple_pcie_dart_unmap(wlan_iova, wlan_dma_bytes));
    CHECK(apple_pcie_dart_unmap(bt_iova, bt_dma_bytes));
    CHECK(apple_pcie_dart_query_info(&dinfo) && dinfo.regions == 0U && dinfo.mapped_bytes == 0U);

    apple_pcie_dart_set_hvc_fn(NULL);
    free(hw.tcm);
    free(wlan_slab);
    free(bt_slab);
    printf("  [PASS] M2 DART HVC, HOSTRDY order, 4B DMA_INDEX, rx_dataoffset, console wrap & BT 32-bit win verified.\n");
}

/* ==========================================================================
 * Test 15: BCM4387 Live Scan (escan v2), 27B WCC event_msgs, Real MAC (20B),
 *          16-bit ie_offset & DIRQL-Safe MSI Mask/Clear/Rearm Lifecycle
 * ========================================================================== */

static void test_bcm4387_escan_v2_wcc_events_mac_and_msi_rearm(void)
{
    printf("[TEST 15] BCM4387 escan v2, 27B WCC event_msgs, 20B MAC, 16-bit ie_offset & MSI rearm...\n");

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    CHECK(dma_slab != NULL);

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 7U;
    hw.tcm_base           = 0x00740000U;
    hw.tcm_size           = 0x00260000U;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = 0x0000000001000000ULL;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.enable_erom        = true;
    hw.erom_base          = 0x1810F000U;
    hw.arm_base           = 0x18007000U;
    hw.pcie2_base         = 0x18005000U;
    hw.sysmem_base        = 0x18008000U;
    hw.sysmem_bank_count  = 19U;
    hw.sysmem_bank_info   = 15U;
    hw.shared_extra_flags = BRCM_PCIE_SHARED_DMA_INDEX |
                            BRCM_PCIE_SHARED_DMA_2B_IDX |
                            BRCM_PCIE_SHARED_HOSTRDY_DB1;
    hw.mock_mac[0] = 0x14U; hw.mock_mac[1] = 0x98U; hw.mock_mac[2] = 0x77U;
    hw.mock_mac[3] = 0xC2U; hw.mock_mac[4] = 0x43U; hw.mock_mac[5] = 0x87U;
    CHECK(hw.tcm != NULL);

    size_t ew = 0U;
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCA7 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18007000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18107000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18005000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18105000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_SYSMEM << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18008000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18108000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, BRCM_PCI_DEV_BCM4387_WLAN, 0x10000U, 0x1000000U,
                           &g_mock_wlan_ops, &hw) == BRCM_OK);

    uint8_t raw_fw[128];
    memset(raw_fw, 0x77, sizeof(raw_fw));
    raw_fw[0] = 0x61U; raw_fw[1] = 0xF3U; raw_fw[2] = 0x10U; raw_fw[3] = 0xB6U;
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);

    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("macaddr=14:98:77:c2:43:87\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);

    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);

    /* 1. Stale boot-complete MAILBOXINT (0xC30) MUST be W1C-cleared during brcm_msgbuf_init() */
    hw.mb_int_status = 0x00000001U; /* Firmware boot MSI latched before host init */
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    hw.msgbuf_sim_enabled = false; /* Keep control submit items intact for wire inspection first */
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);
    CHECK(hw.mb_int_status == 0U);
    CHECK(hw.mb_int_mask == 0x0000FFFFU);
    CHECK(hw.pcie2_int_mask == 0U); /* 0xC14 untouched */
    CHECK(BRCM_MSGBUF_EVENT_BUF_BYTES == 4096U);
    CHECK(brcm_msgbuf_read_mb_int(&mb) == 0U);
    CHECK(brcm_msgbuf_read_mb_mask(&mb) == 0x0000FFFFU);

    /* 2. DIRQL-safe Linux-style ISR ack+mask -> DPC irq_enable -> ack_and_rearm lifecycle */
    hw.mb_int_status = 0x00000005U;
    CHECK(brcm_msgbuf_read_mb_int(&mb) == 0x00000005U);
    CHECK(brcm_msgbuf_isr_ack_and_mask(&mb) == 0x00000005U);
    CHECK(hw.mb_int_status == 0U);
    CHECK(hw.mb_int_mask == 0U);
    brcm_msgbuf_irq_enable(&mb);
    CHECK(hw.mb_int_mask == 0x0000FFFFU);

    hw.mb_int_status = 0x00000003U;
    CHECK(brcm_msgbuf_ack_and_rearm_msi(&mb) == 0x00000003U);
    CHECK(hw.mb_int_status == 0U);
    CHECK(hw.mb_int_mask == 0x0000FFFFU);
    brcm_msgbuf_irq_disable(&mb);
    CHECK(hw.mb_int_mask == 0U);
    brcm_msgbuf_irq_enable(&mb);
    CHECK(hw.mb_int_mask == 0x0000FFFFU);

    /* Invalidated BAR0 window blocks DIRQL helpers safely without config writes */
    uint32_t saved_win = dev.cur_bar0_win;
    dev.cur_bar0_win = 0xFFFFFFFFU;
    hw.mb_int_status = 0x00000001U;
    CHECK(brcm_msgbuf_isr_ack_and_mask(&mb) == 0U);
    CHECK(brcm_msgbuf_ack_and_rearm_msi(&mb) == 0U);
    CHECK(brcm_msgbuf_read_mb_int(&mb) == 0xFFFFFFFFU);
    CHECK(brcm_msgbuf_read_mb_mask(&mb) == 0xFFFFFFFFU);
    dev.cur_bar0_win = saved_win;
    CHECK(brcm_msgbuf_ack_and_rearm_msi(&mb) == 0x00000001U);

    /* 3. Verify 27-byte WCC event_msgs mask (DIV_ROUND_UP(BRCMF_WCC_E_LAST=213, 8) = 27) */
    CHECK(BRCM_EVENTING_MASK_LEN == 27U);
    uint8_t *ctrl_ring = (uint8_t *)mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].dma.vaddr;
    uint16_t slot_before = mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr;
    uint16_t tid_ev = 0U;
    CHECK(brcm_msgbuf_enable_events(&mb, 0U, &tid_ev) == BRCM_OK);
    CHECK(brcm_msgbuf_ioctl_is_pending(&mb, tid_ev));
    {
        const uint8_t *item = ctrl_ring + ((size_t)slot_before * BRCM_RING_ITEM_H2D_CTRL);
        CHECK(item[0] == BRCM_MSGTYPE_IOCTLPTR_REQ);
        CHECK(brcm_get_le32(item + 8U) == BRCM_WLC_SET_VAR);
        CHECK(brcm_get_le16(item + 14U) == (11U + 27U)); /* "event_msgs\0" + 27B mask */
        CHECK(brcm_get_le16(item + 16U) == (11U + 27U)); /* output_buf_len == payload_len */
        uint64_t req_iova = brcm_get_le64(item + 24U);
        const uint8_t *req_buf = (const uint8_t *)mock_iova_to_host(&hw, req_iova, 64U);
        CHECK(req_buf != NULL);
        CHECK(memcmp(req_buf, "event_msgs", 11U) == 0);
        const uint8_t *mask = req_buf + 11U;
        CHECK((mask[BRCM_EV_ESCAN_RESULT >> 3] & (1U << (BRCM_EV_ESCAN_RESULT & 7U))) != 0U);
        CHECK((mask[BRCM_EV_IF >> 3] & (1U << (BRCM_EV_IF & 7U))) != 0U);
        CHECK((mask[BRCM_EV_SET_SSID >> 3] & (1U << (BRCM_EV_SET_SSID & 7U))) != 0U);
        CHECK((mask[BRCM_EV_LINK >> 3] & (1U << (BRCM_EV_LINK & 7U))) != 0U);
        CHECK((mask[BRCM_EV_SCAN_COMPLETE >> 3] & (1U << (BRCM_EV_SCAN_COMPLETE & 7U))) != 0U);
    }

    /* 4. Verify WLC_SET_INFRA (20) sends real IOCTL instead of "infra" iovar */
    slot_before = mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr;
    uint16_t tid_infra = 0U;
    CHECK(brcm_msgbuf_cmd_set_infra(&mb, 0U, true, &tid_infra) == BRCM_OK);
    {
        const uint8_t *item = ctrl_ring + ((size_t)slot_before * BRCM_RING_ITEM_H2D_CTRL);
        CHECK(brcm_get_le32(item + 8U) == BRCM_WLC_SET_INFRA);
        CHECK(brcm_get_le16(item + 14U) == 4U);
        CHECK(brcm_get_le16(item + 16U) == 4U);
        const uint8_t *req_buf = (const uint8_t *)mock_iova_to_host(&hw, brcm_get_le64(item + 24U), 4U);
        CHECK(req_buf != NULL && brcm_get_le32(req_buf) == 1U);
    }

    /* 5. Verify escan v2 (brcmf_scan_params_v2_le) for wildcard active scan on BCM4387 */
    brcm_scan_params_t scan_all;
    memset(&scan_all, 0, sizeof(scan_all));
    scan_all.scan_type      = 0U;
    scan_all.active_time_ms = 40U;
    slot_before = mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr;
    uint16_t tid_sc_all = 0U;
    CHECK(brcm_msgbuf_escan_start(&mb, 0U, &scan_all, 0x1234U, &tid_sc_all) == BRCM_OK);
    {
        const uint8_t *item = ctrl_ring + ((size_t)slot_before * BRCM_RING_ITEM_H2D_CTRL);
        CHECK(brcm_get_le32(item + 8U) == BRCM_WLC_SET_VAR);
        CHECK(brcm_get_le16(item + 14U) == (6U + 8U + 72U + 36U)); /* "escan\0" + 116B */
        const uint8_t *req_buf = (const uint8_t *)mock_iova_to_host(&hw, brcm_get_le64(item + 24U), 128U);
        CHECK(req_buf != NULL && memcmp(req_buf, "escan", 6U) == 0);
        const uint8_t *p = req_buf + 6U;
        CHECK(brcm_get_le32(p + 0U) == BRCM_ESCAN_REQ_VERSION_V2);
        CHECK(brcm_get_le16(p + 4U) == BRCM_WL_SCAN_ACTION_START);
        CHECK(brcm_get_le16(p + 6U) == 0x1234U);
        CHECK(brcm_get_le16(p + 8U) == BRCM_SCAN_PARAMS_VERSION_V2);
        CHECK(brcm_get_le16(p + 10U) == (72U + 36U)); /* length = 108 */
        CHECK(p[48] == 0xFFU && p[53] == 0xFFU && p[54] == 2U && p[55] == 0U);
        CHECK(brcm_get_le32(p + 56U) == 0U);          /* ACTIVE */
        CHECK(brcm_get_le32(p + 60U) == 0xFFFFFFFFU); /* nprobes = -1 */
        CHECK(brcm_get_le32(p + 64U) == 40U);         /* active_time = 40ms */
        CHECK(brcm_get_le32(p + 68U) == 0xFFFFFFFFU); /* passive_time = -1 */
        CHECK(brcm_get_le32(p + 72U) == 0xFFFFFFFFU); /* home_time = -1 */
        CHECK(brcm_get_le32(p + 76U) == 0x00010000U); /* 1 wildcard SSID, 0 channels */
        CHECK(brcm_get_le32(p + 80U) == 0U);          /* wildcard SSID_len = 0 */
    }

    /* 6. Verify escan v2 with odd channel count (3 channels -> 8B padded) + directed SSID + chanspecs */
    brcm_scan_params_t scan_ch;
    memset(&scan_ch, 0, sizeof(scan_ch));
    memcpy(scan_ch.ssid, "Corp6E", 6U);
    scan_ch.ssid_len    = 6U;
    scan_ch.nchannels   = 3U;
    scan_ch.channels[0] = 1U;
    scan_ch.channels[1] = 36U;
    scan_ch.channels[2] = 149U;
    slot_before = mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr;
    uint16_t tid_sc_ch = 0U;
    CHECK(brcm_msgbuf_escan_start(&mb, 0U, &scan_ch, 0x0055U, &tid_sc_ch) == BRCM_OK);
    {
        const uint8_t *item = ctrl_ring + ((size_t)slot_before * BRCM_RING_ITEM_H2D_CTRL);
        CHECK(brcm_get_le16(item + 14U) == (6U + 8U + 72U + 8U + 36U));
        const uint8_t *req_buf = (const uint8_t *)mock_iova_to_host(&hw, brcm_get_le64(item + 24U), 140U);
        const uint8_t *p = req_buf + 6U;
        CHECK(brcm_get_le16(p + 10U) == (72U + 8U + 36U)); /* length = 116 */
        CHECK(brcm_get_le32(p + 76U) == 0x00010003U);      /* 1 SSID, 3 channels */
        CHECK(brcm_get_le16(p + 80U) == 0x1001U);          /* 2G ch1 20MHz */
        CHECK(brcm_get_le16(p + 82U) == 0xD024U);          /* 5G ch36 20MHz */
        CHECK(brcm_get_le16(p + 84U) == 0xD095U);          /* 5G ch149 20MHz */
        CHECK(brcm_get_le16(p + 86U) == 0U);               /* 2B 4-byte alignment pad */
        CHECK(brcm_get_le32(p + 88U) == 6U);
        CHECK(memcmp(p + 92U, "Corp6E", 6U) == 0);
    }

    /* 7. Explicit v1 fallback encoding */
    slot_before = mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr;
    uint16_t tid_sc_v1 = 0U;
    CHECK(brcm_msgbuf_escan_start_ex(&mb, 0U, &scan_all, 0x0077U, false, &tid_sc_v1) == BRCM_OK);
    {
        const uint8_t *item = ctrl_ring + ((size_t)slot_before * BRCM_RING_ITEM_H2D_CTRL);
        const uint8_t *req_buf = (const uint8_t *)mock_iova_to_host(&hw, brcm_get_le64(item + 24U), 96U);
        const uint8_t *p = req_buf + 6U;
        CHECK(brcm_get_le32(p + 0U) == BRCM_ESCAN_REQ_VERSION_V1);
        CHECK(brcm_get_le16(p + 4U) == BRCM_WL_SCAN_ACTION_START);
        CHECK(brcm_get_le16(p + 6U) == 0x0077U);
    }

    /* 8. Real firmware 20-byte cur_etheraddr response + -37 (BCME_VERSION) failure diagnostics */
    slot_before = mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr;
    uint16_t tid_mac = 0U;
    CHECK(brcm_msgbuf_cmd_get_mac(&mb, 0U, &tid_mac) == BRCM_OK);
    {
        const uint8_t *item = ctrl_ring + ((size_t)slot_before * BRCM_RING_ITEM_H2D_CTRL);
        CHECK(brcm_get_le32(item + 8U) == BRCM_WLC_GET_VAR);
        CHECK(brcm_get_le16(item + 14U) == 20U);
        CHECK(brcm_get_le16(item + 16U) == 20U);
    }

    /* Inject D2H IOCTL completions: cur_etheraddr with resp_len=20U, and escan v1 with -37 */
    uint8_t *resp_slot0 = (uint8_t *)mb.ioctl_resp_dma.vaddr;
    memset(resp_slot0, 0xAA, 20U);
    memcpy(resp_slot0, hw.mock_mac, 6U);
    uint8_t cmplt[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
    memset(cmplt, 0, sizeof(cmplt));
    cmplt[0] = BRCM_MSGTYPE_IOCTL_CMPLT;
    brcm_put_le32(cmplt + 4U, BRCM_MSGBUF_IOCTLRESP_PKT_BASE);
    brcm_put_le16(cmplt + 8U, 0U);
    brcm_put_le16(cmplt + 12U, 20U); /* Real BCM4387 returns resp_len=20, NOT 6! */
    brcm_put_le16(cmplt + 14U, tid_mac);
    brcm_put_le32(cmplt + 16U, BRCM_WLC_GET_VAR);
    mock_wlan_push_d2h(&hw, 0U, cmplt);

    memset(cmplt, 0, sizeof(cmplt));
    cmplt[0] = BRCM_MSGTYPE_IOCTL_CMPLT;
    brcm_put_le32(cmplt + 4U, BRCM_MSGBUF_IOCTLRESP_PKT_BASE + 1U);
    brcm_put_le16(cmplt + 8U, (uint16_t)(int16_t)BRCM_BCME_VERSION);
    brcm_put_le16(cmplt + 12U, 0U);
    brcm_put_le16(cmplt + 14U, tid_sc_v1);
    brcm_put_le32(cmplt + 16U, BRCM_WLC_SET_VAR);
    mock_wlan_push_d2h(&hw, 0U, cmplt);

    uint8_t resp_out[64];
    brcm_ioctl_result_t ires;
    brcm_ctrl_cmplt_kind_t kind = BRCM_CTRL_CMPLT_NONE;
    CHECK(brcm_msgbuf_ctrl_poll(&mb, &kind, &ires, resp_out, sizeof(resp_out), NULL, 0U, NULL) == BRCM_OK);
    CHECK(kind == BRCM_CTRL_CMPLT_IOCTL && ires.trans_id == tid_mac);
    CHECK(ires.status == 0 && ires.resp_len == 20U && ires.cmd == BRCM_WLC_GET_VAR);
    CHECK(memcmp(resp_out, hw.mock_mac, 6U) == 0);
    CHECK(!brcm_msgbuf_ioctl_is_pending(&mb, tid_mac));

    CHECK(brcm_msgbuf_ctrl_poll(&mb, &kind, &ires, resp_out, sizeof(resp_out), NULL, 0U, NULL) == BRCM_OK);
    CHECK(kind == BRCM_CTRL_CMPLT_IOCTL && ires.trans_id == tid_sc_v1);
    CHECK(ires.status == BRCM_BCME_VERSION);
    CHECK(mb.last_failed_ioctl_status == BRCM_BCME_VERSION);
    CHECK(mb.last_failed_ioctl_cmd == BRCM_WLC_SET_VAR);
    CHECK(strcmp(mb.last_failed_iovar, "escan") == 0);

    /* 9. Verify 16-bit ie_offset parsing when padding bytes bi[118..119] are non-zero (0xBEEF) */
    uint8_t ev_frame[256];
    memset(ev_frame, 0, sizeof(ev_frame));
    test_put_be16(ev_frame + 12U, BRCM_ETHERTYPE_BCM_EVENT);
    test_put_be16(ev_frame + 14U, 0x8001U);
    ev_frame[19] = 0x00U; ev_frame[20] = 0x10U; ev_frame[21] = 0x18U;
    test_put_be32(ev_frame + 28U, BRCM_EV_ESCAN_RESULT);
    test_put_be32(ev_frame + 32U, BRCM_E_STATUS_PARTIAL);
    uint8_t *es = ev_frame + 72U;
    uint32_t bi_len = 124U + 8U;
    uint32_t es_len = 12U + bi_len;
    test_put_be32(ev_frame + 44U, es_len);
    brcm_put_le32(es + 0U, es_len);
    brcm_put_le32(es + 4U, 1U);
    brcm_put_le16(es + 8U, 0x1234U);
    brcm_put_le16(es + 10U, 1U);
    uint8_t *bi = es + 12U;
    brcm_put_le32(bi + 0U, 109U);
    brcm_put_le32(bi + 4U, bi_len);
    bi[8] = 0x10U; bi[9] = 0x20U; bi[10] = 0x30U; bi[11] = 0x40U; bi[12] = 0x50U; bi[13] = 0x60U;
    brcm_put_le16(bi + 16U, 0x0411U);
    bi[18] = 6U;
    memcpy(bi + 19U, "Corp6E", 6U);
    brcm_put_le16(bi + 72U, 0xC000U); /* chanspec low byte 0 -> exercises ctl_ch fallback! */
    brcm_put_le16(bi + 78U, (uint16_t)(int16_t)-44);
    bi[88] = 149U;                    /* ctl_ch = 149 */
    brcm_put_le16(bi + 116U, 124U);   /* __le16 ie_offset = 124 */
    brcm_put_le16(bi + 118U, 0xBEEFU);/* Non-zero 2-byte struct padding! */
    brcm_put_le32(bi + 120U, 8U);     /* __le32 ie_length = 8 */
    bi[124] = 0U; bi[125] = 6U; memcpy(bi + 126U, "Corp6E", 6U);

    brcm_bss_cache_t cache;
    brcm_bss_cache_reset(&cache, 0x1234U);
    brcm_wl_event_t wl_evt;
    CHECK(brcm_msgbuf_parse_wl_event(ev_frame, 72U + es_len, &wl_evt) == BRCM_OK);
    CHECK(brcm_bss_cache_ingest_escan(&cache, &wl_evt) == BRCM_OK);
    CHECK(cache.count == 1U);
    CHECK(cache.entries[0].channel == 149U && cache.entries[0].band == BRCM_BAND_5G);
    CHECK(cache.entries[0].ie_len == 8U && memcmp(cache.entries[0].ie_data + 2U, "Corp6E", 6U) == 0);

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] BCM4387 escan v2, 27B WCC event_msgs, 20B MAC, 16-bit ie_offset & MSI rearm verified.\n");
}

/* ==========================================================================
 * Test 16: 1.0.0.17 WDK 10.0.28000 Exact TLVs, IE Boundary Trimming (>256B),
 *          Chunked BSS Entry Lists, Real RSN AssocResult & Real FlowRing TX
 * ========================================================================== */

static void test_wdi_10017_ie_trim_chunked_bss_exact_tlvs_and_flowring_tx(void)
{
    printf("[TEST 16] 1.0.0.17: >256B IE boundary trim, chunked BSS, exact WDK TLVs & FlowRing TX...\n");

    /* 1. Verify modern 512-byte Wi-Fi 6 beacon IEs survive intact (no 256B truncation!)
     *    and oversized (>1024B) beacons trim strictly on complete IE boundaries! */
    uint8_t ev_frame[2048];
    memset(ev_frame, 0, sizeof(ev_frame));
    test_put_be16(ev_frame + 12U, BRCM_ETHERTYPE_BCM_EVENT);
    test_put_be16(ev_frame + 14U, 0x8001U);
    ev_frame[19] = 0x00U; ev_frame[20] = 0x10U; ev_frame[21] = 0x18U;
    test_put_be32(ev_frame + 28U, BRCM_EV_ESCAN_RESULT);
    test_put_be32(ev_frame + 32U, BRCM_E_STATUS_PARTIAL);

    /* Construct 1120 bytes of valid 802.11 IEs: SSID(10B) + RSN(22B) + 10 x 108B vendor IEs */
    uint8_t ie_blob[1200];
    size_t ie_pos = 0U;
    ie_blob[ie_pos++] = 0U; ie_blob[ie_pos++] = 8U;
    memcpy(ie_blob + ie_pos, "School5G", 8U); ie_pos += 8U;
    /* Standard WPA2-PSK CCMP RSN IE (tag 48, len 20) */
    static const uint8_t kRsn[22] = {
        48, 20, 0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04,
        0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04,
        0x01, 0x00, 0x00, 0x0F, 0xAC, 0x02, 0x80, 0x00
    };
    memcpy(ie_blob + ie_pos, kRsn, sizeof(kRsn)); ie_pos += sizeof(kRsn);
    for (uint32_t k = 0U; k < 10U; k++) {
        ie_blob[ie_pos++] = 221U;
        ie_blob[ie_pos++] = 106U;
        memset(ie_blob + ie_pos, (int)(0x30U + k), 106U);
        ie_pos += 106U;
    }
    CHECK(ie_pos == (10U + 22U + 10U * 108U)); /* 1112 bytes > 1024 */

    uint8_t *es = ev_frame + 72U;
    uint32_t bi_len = 124U + (uint32_t)ie_pos;
    uint32_t es_len = 12U + bi_len;
    test_put_be32(ev_frame + 44U, es_len);
    brcm_put_le32(es + 0U, es_len);
    brcm_put_le16(es + 8U, 0x42U);
    brcm_put_le16(es + 10U, 1U);
    uint8_t *bi = es + 12U;
    brcm_put_le32(bi + 0U, 109U);
    brcm_put_le32(bi + 4U, bi_len);
    bi[8] = 0xAAU; bi[9] = 0xBBU; bi[10] = 0xCCU; bi[11] = 0xDDU; bi[12] = 0xEEU; bi[13] = 0x01U;
    brcm_put_le16(bi + 14U, 100U);
    brcm_put_le16(bi + 16U, 0x0411U);
    bi[18] = 8U;
    memcpy(bi + 19U, "School5G", 8U);
    brcm_put_le16(bi + 72U, 0xD024U); /* 5 GHz Ch 36 */
    brcm_put_le16(bi + 78U, (uint16_t)(int16_t)-52);
    brcm_put_le16(bi + 116U, 124U);
    brcm_put_le32(bi + 120U, (uint32_t)ie_pos);
    memcpy(bi + 124U, ie_blob, ie_pos);

    brcm_bss_cache_t cache;
    brcm_bss_cache_reset(&cache, 0x42U);
    brcm_wl_event_t wl_evt;
    CHECK(brcm_msgbuf_parse_wl_event(ev_frame, 72U + es_len, &wl_evt) == BRCM_OK);
    CHECK(brcm_bss_cache_ingest_escan(&cache, &wl_evt) == BRCM_OK);
    CHECK(cache.count == 1U);
    /* 10 + 22 + 9*108 = 1004 <= 1024; 10th vendor IE (1004+108=1112 > 1024) cleanly dropped on IE boundary */
    CHECK(cache.entries[0].ie_len == 1004U);
    /* Verify every kept IE parses cleanly with zero trailing fragment */
    size_t chk = 0U;
    while (chk < cache.entries[0].ie_len) {
        CHECK(chk + 2U <= cache.entries[0].ie_len);
        chk += 2U + cache.entries[0].ie_data[chk + 1U];
    }
    CHECK(chk == cache.entries[0].ie_len);

    /* 2. Chunked BSS list serialization across 25 BSS entries with tight buffer */
    for (uint32_t n = 1U; n < 25U; n++) {
        cache.entries[n] = cache.entries[0];
        cache.entries[n].bssid[5] = (uint8_t)(n + 1U);
        cache.entries[n].ie_len   = 32U; /* SSID + RSN */
    }
    cache.count = 25U;
    uint8_t chunk_buf[1536];
    uint32_t start = 0U, total_emitted = 0U, chunks = 0U;
    while (start < cache.count) {
        size_t out_len = 0U;
        uint32_t next_idx = 0U;
        CHECK(brcm_wdi_build_bss_entry_list_range(&cache, start, chunk_buf, sizeof(chunk_buf),
                                                  &out_len, &next_idx) == BRCM_OK);
        CHECK(out_len > 0U && next_idx > start);
        total_emitted += (next_idx - start);
        start = next_idx;
        chunks++;
    }
    CHECK(total_emitted == 25U && chunks >= 2U);

    /* 3. Exact WDK 10.0.28000 CONNECT_BSS_ENTRY(0x34), CONNECTION_SETTINGS(0x3F),
     *    13-byte CIPHER_KEY_TYPE_INFO(0x4E), DELETE_CIPHER_KEY_INFO(0x53), GCMP(0x12F),
     *    and ASSOC_RESULT_EX with real AP RSN IE + STA AssocReq RSN IE */
    uint8_t bss_inner[64], conn_inner[192], conn_outer[256];
    size_t bp = 0U, cp = 0U;
    const uint8_t ap_bssid[6] = { 0x10, 0x22, 0x33, 0x44, 0x55, 0x66 };
    uint8_t ch_info[8];
    brcm_put_le32(ch_info + 0U, 36U);
    brcm_put_le32(ch_info + 4U, BRCM_WDI_BAND_ID_5000);
    bp = test_append_wdi_tlv(bss_inner, sizeof(bss_inner), bp, BRCM_WDI_TLV_BSSID, ap_bssid, 6U);
    bp = test_append_wdi_tlv(bss_inner, sizeof(bss_inner), bp, BRCM_WDI_TLV_BSS_ENTRY_CHANNEL_INFO, ch_info, 8U);

    uint8_t cset[4] = { 0, 1, 0, 1 }; /* MFPEnabled = 1 at offset 3 */
    uint8_t auth_wpa2[4];
    brcm_put_le32(auth_wpa2, BRCM_WDI_AUTH_RSNA_PSK);
    cp = test_append_wdi_tlv(conn_inner, sizeof(conn_inner), cp, BRCM_WDI_TLV_SSID, "School5G", 8U);
    cp = test_append_wdi_tlv(conn_inner, sizeof(conn_inner), cp, BRCM_WDI_TLV_AUTH_ALGO_LIST, auth_wpa2, 4U);
    cp = test_append_wdi_tlv(conn_inner, sizeof(conn_inner), cp, BRCM_WDI_TLV_CONNECTION_SETTINGS, cset, 4U);
    cp = test_append_wdi_tlv(conn_inner, sizeof(conn_inner), cp, BRCM_WDI_TLV_CONNECT_BSS_ENTRY, bss_inner, (uint16_t)bp);
    size_t co = test_append_wdi_tlv(conn_outer, sizeof(conn_outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS,
                                    conn_inner, (uint16_t)cp);
    brcm_connect_params_t cpar;
    CHECK(brcm_wdi_parse_connect_req(conn_outer, co, &cpar) == BRCM_OK);
    CHECK(cpar.has_bssid && memcmp(cpar.bssid, ap_bssid, 6U) == 0);
    CHECK(cpar.chanspec == 0xD024U); /* 5 GHz Ch 36 20 MHz */
    CHECK(cpar.mfp == BRCM_MFP_CAPABLE);

    /* 13-byte WDK WDI_CIPHER_KEY_TYPE_STRUCT + GCMP-256 key (0x0164) + DELETE container (0x0053) */
    uint8_t kt13[13];
    brcm_put_le32(kt13 + 0U, BRCM_WDI_CIPHER_GCMP_256);
    brcm_put_le32(kt13 + 4U, BRCM_WDI_KEY_DIR_BOTH);
    kt13[8] = 0U;
    brcm_put_le32(kt13 + 9U, BRCM_WDI_KEY_TYPE_PAIRWISE);
    uint8_t gcmp_key[32];
    memset(gcmp_key, 0x77, sizeof(gcmp_key));
    uint8_t ki[128], ko[160];
    size_t kip = 0U;
    kip = test_append_wdi_tlv(ki, sizeof(ki), kip, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, kt13, 13U);
    kip = test_append_wdi_tlv(ki, sizeof(ki), kip, BRCM_WDI_TLV_PEER_MAC_ADDRESS, ap_bssid, 6U);
    kip = test_append_wdi_tlv(ki, sizeof(ki), kip, BRCM_WDI_TLV_CIPHER_KEY_GCMP_256_KEY, gcmp_key, 32U);
    size_t kop = test_append_wdi_tlv(ko, sizeof(ko), 0U, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, ki, (uint16_t)kip);
    brcm_wsec_key_t kout[2];
    size_t kcnt = 0U;
    CHECK(brcm_wdi_parse_cipher_keys_req(ko, kop, false, kout, 2U, &kcnt) == BRCM_OK);
    CHECK(kcnt == 1U && kout[0].is_pairwise && kout[0].algo == BRCM_CRYPTO_ALGO_AES_GCM256);
    CHECK(kout[0].key_len == 32U && (kout[0].flags & BRCM_WSEC_PRIMARY_KEY) != 0U);

    uint8_t del_o[160];
    size_t del_p = test_append_wdi_tlv(del_o, sizeof(del_o), 0U, BRCM_WDI_TLV_DELETE_CIPHER_KEY_INFO, ki, (uint16_t)kip);
    CHECK(brcm_wdi_parse_cipher_keys_req(del_o, del_p, true, kout, 2U, &kcnt) == BRCM_OK);
    CHECK(kcnt == 1U && kout[0].is_delete);

    /* AssocResultEx embeds full AP beacon IEs (including RSN) & STA AssocReq RSN IE */
    uint8_t assoc_buf[2048];
    size_t assoc_len = 0U;
    CHECK(brcm_wdi_build_assoc_result_ex(ap_bssid, (const uint8_t *)"School5G", 8U,
                                         cache.entries[0].ie_data, 32U, 100U, 0x0411U,
                                         0U, 0U, BRCM_WDI_AUTH_RSNA_PSK, BRCM_WDI_CIPHER_CCMP,
                                         BRCM_WDI_BAND_ID_5000, 10U,
                                         assoc_buf, sizeof(assoc_buf), &assoc_len) == BRCM_OK);
    CHECK(assoc_len > 140U && brcm_get_le16(assoc_buf) == BRCM_WDI_TLV_ASSOCIATION_RESULT);

    /* 4. Real BCM4387 EROM + host-index mode: TX MUST go through dynamic FlowRing (flow_id=2) */
    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 7U;
    hw.tcm_base           = 0x00740000U;
    hw.tcm_size           = 0x00260000U;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = 0x0000000001000000ULL;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.enable_erom        = true;
    hw.erom_base          = 0x1810F000U;
    hw.arm_base           = 0x18007000U;
    hw.pcie2_base         = 0x18005000U;
    hw.sysmem_base        = 0x18008000U;
    hw.sysmem_bank_count  = 19U;
    hw.sysmem_bank_info   = 15U;
    hw.shared_extra_flags = BRCM_PCIE_SHARED_DMA_INDEX |
                            BRCM_PCIE_SHARED_DMA_2B_IDX |
                            BRCM_PCIE_SHARED_HOSTRDY_DB1;
    hw.msgbuf_sim_enabled = true;
    size_t ew = 0U;
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCA7 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18007000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18107000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18005000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18105000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_SYSMEM << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18008000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18108000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;
    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, 0x4433U, 0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev.erom_probed);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("macaddr=92:da:54:63:0e:78\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    /* Create FlowRing 2, reap FLOW_RING_CREATE_C -> created==true, submit TX over FlowRing 2 */
    uint8_t sta_mac[6] = { 0x92, 0xDA, 0x54, 0x63, 0x0E, 0x78 };
    uint16_t fid = 0U;
    CHECK(brcm_msgbuf_flowring_create(&mb, &pool, 0U, ap_bssid, sta_mac, 0U, 64U, &fid) == BRCM_OK);
    CHECK(fid == BRCM_MSGBUF_FLOWRING_ID_BASE);
    brcm_ctrl_cmplt_kind_t ckind = BRCM_CTRL_CMPLT_NONE;
    CHECK(brcm_msgbuf_ctrl_poll(&mb, &ckind, NULL, NULL, 0U, NULL, 0U, NULL) == BRCM_ERR_RING_EMPTY);
    CHECK(mb.flowrings[0].created);

    uint8_t eth_pkt[64];
    memset(eth_pkt, 0xEE, sizeof(eth_pkt));
    uint64_t tx_iova = hw.host_iova_base + 0x50000ULL;
    CHECK(brcm_msgbuf_tx_submit(&mb, 0U, 101U, fid, eth_pkt, tx_iova, sizeof(eth_pkt)) == BRCM_OK);
    CHECK(hw.last_tx_iova == (tx_iova + BRCM_MSGBUF_ETH_HDR_LEN));
    brcm_tx_completion_t txc;
    CHECK(brcm_msgbuf_tx_reap(&mb, &txc) == BRCM_OK && txc.pktid == 101U && txc.flow_id == fid);

    /* Delete -> await FLOW_RING_DELETE_C (0x06) -> recreate reuses DMA buffer (zero pool leak!) */
    uint64_t orig_fr_iova = mb.flowrings[0].dma.iova;
    CHECK(brcm_msgbuf_flowring_delete(&mb, fid) == BRCM_OK);
    CHECK(brcm_msgbuf_flowring_is_delete_pending(&mb, fid));
    CHECK(brcm_msgbuf_ctrl_poll(&mb, &ckind, NULL, NULL, 0U, NULL, 0U, NULL) == BRCM_ERR_RING_EMPTY);
    CHECK(!brcm_msgbuf_flowring_is_delete_pending(&mb, fid));
    CHECK(mb.flowring_delete_ok == 1U);
    uint16_t fid2 = 0U;
    CHECK(brcm_msgbuf_flowring_create(&mb, &pool, 0U, ap_bssid, sta_mac, 0U, 64U, &fid2) == BRCM_OK);
    CHECK(fid2 == fid && mb.flowrings[0].dma.iova == orig_fr_iova);

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] 1.0.0.17 IE boundary trim, chunked BSS, exact WDK TLVs & FlowRing TX verified.\n");
}

/* ==========================================================================
 * Test 17: 1.0.0.18 Serialized WCC Join v1/v0/WLC_SET_SSID, Direct WLC
 *          Security (20/22/134/165), wpaie, RSC/BIP Keys, FlowRing & LSC Ex
 * ========================================================================== */

static uint32_t test_count_pending_ioctls(const brcm_msgbuf_t *mb)
{
    uint32_t cnt = 0U;
    for (uint32_t i = 0U; i < BRCM_MSGBUF_MAX_PENDING_IOCTLS; i++) {
        if (mb->pending[i].active) {
            cnt++;
        }
    }
    return cnt;
}

static void test_wcc_10018_serialized_join_security_keys_and_lsc(void)
{
    printf("[TEST 17] 1.0.0.18: Serialized WCC join v1/v0/SET_SSID, WLC 20/22/134/165, keys & LSC Ex...\n");

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 7U;
    hw.tcm_base           = 0x00740000U;
    hw.tcm_size           = 0x00260000U;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = 0x0000000001000000ULL;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.enable_erom        = true;
    hw.erom_base          = 0x1810F000U;
    hw.arm_base           = 0x18007000U;
    hw.pcie2_base         = 0x18005000U;
    hw.sysmem_base        = 0x18008000U;
    hw.sysmem_bank_count  = 19U;
    hw.sysmem_bank_info   = 15U;
    hw.shared_extra_flags = BRCM_PCIE_SHARED_DMA_INDEX |
                            BRCM_PCIE_SHARED_DMA_2B_IDX |
                            BRCM_PCIE_SHARED_HOSTRDY_DB1;
    hw.msgbuf_sim_enabled = true;
    size_t ew = 0U;
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCA7 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18007000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18107000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18005000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18105000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_SYSMEM << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18008000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18108000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, 0x4433U, 0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("macaddr=92:da:54:63:0e:78\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    const uint8_t *req_slot0 = (const uint8_t *)mb.ioctl_req_dma.vaddr;
    const uint8_t *h2d_ctrl  = (const uint8_t *)mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].dma.vaddr;
    uint16_t tid = 0U;
    brcm_ioctl_result_t ires;

    /* Helper macro: inspect the last H2D_CTRL_SUBMIT IOCTLPTR_REQ item, verify strict
     * 1-IOCTL-in-flight invariant, drain completion, and verify 0 pending afterward. */
    #define LAST_H2D_ITEM() \
        (h2d_ctrl + (size_t)((mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr + \
                              mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].depth - 1U) % \
                             mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].depth) * BRCM_RING_ITEM_H2D_CTRL)

    /* 1. Verify event_msgs includes BRCM_EV_DEAUTH (bit 5) */
    CHECK(brcm_msgbuf_enable_events(&mb, 0U, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(strcmp((const char *)req_slot0, "event_msgs") == 0);
    CHECK((req_slot0[11U + (BRCM_EV_DEAUTH / 8U)] & (1U << (BRCM_EV_DEAUTH % 8U))) != 0U);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.trans_id == tid);
    CHECK(test_count_pending_ioctls(&mb) == 0U);

    /* 2. Direct WLC radio & bandwidth commands: WLC_UP(2), WLC_DOWN(3), bw_cap(5G) */
    CHECK(brcm_msgbuf_cmd_set_wlc_up(&mb, 0U, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_UP);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == 0U);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.cmd == BRCM_WLC_UP);
    CHECK(test_count_pending_ioctls(&mb) == 0U);

    CHECK(brcm_msgbuf_cmd_set_wlc_down(&mb, 0U, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_DOWN);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.cmd == BRCM_WLC_DOWN);
    CHECK(test_count_pending_ioctls(&mb) == 0U);

    CHECK(brcm_msgbuf_cmd_set_bw_cap(&mb, 0U, BRCM_BAND_5G, BRCM_BW_CAP_ALL_160MHZ, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_VAR);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == 15U); /* "bw_cap\0" (7) + band (4) + mask (4) */
    CHECK(strcmp((const char *)req_slot0, "bw_cap") == 0);
    CHECK(brcm_get_le32(req_slot0 + 7U) == BRCM_BAND_5G);
    CHECK(brcm_get_le32(req_slot0 + 11U) == BRCM_BW_CAP_ALL_160MHZ);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 0U);

    /* 3. Strict 1-by-1 direct WLC security commands: 20, 22, 134, 165 + wpaie + disassoc_ex */
    CHECK(brcm_msgbuf_cmd_set_infra(&mb, 0U, true, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_INFRA);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == 4U);
    CHECK(brcm_get_le32(req_slot0) == 1U);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.cmd == BRCM_WLC_SET_INFRA);

    CHECK(brcm_msgbuf_cmd_set_auth(&mb, 0U, BRCM_AUTH_OPEN, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_AUTH);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == 4U);
    CHECK(brcm_get_le32(req_slot0) == BRCM_AUTH_OPEN);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.cmd == BRCM_WLC_SET_AUTH);

    CHECK(brcm_msgbuf_cmd_set_wsec(&mb, 0U, BRCM_WSEC_AES, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_WSEC);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == 4U);
    CHECK(brcm_get_le32(req_slot0) == BRCM_WSEC_AES);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.cmd == BRCM_WLC_SET_WSEC);

    CHECK(brcm_msgbuf_cmd_set_wpa_auth(&mb, 0U, BRCM_WPA_AUTH_WPA2_PSK, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_WPA_AUTH);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == 4U);
    CHECK(brcm_get_le32(req_slot0) == BRCM_WPA_AUTH_WPA2_PSK);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.cmd == BRCM_WLC_SET_WPA_AUTH);

    /* "wpaie" clear (0B IE -> 6B "wpaie\0") and set (28B RSN IE with MFP-capable + BIP-CMAC-128) */
    CHECK(brcm_msgbuf_cmd_set_wpaie(&mb, 0U, NULL, 0U, &tid) == BRCM_OK);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == 6U);
    CHECK(strcmp((const char *)req_slot0, "wpaie") == 0);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    static const uint8_t kRsnMfpBip[28] = {
        48U, 26U,                   /* Element ID=RSN(48), Len=26 */
        0x01U, 0x00U,               /* RSN Version 1 */
        0x00U, 0x0FU, 0xACU, 0x04U, /* Group Data Cipher: CCMP */
        0x01U, 0x00U,               /* Pairwise Count: 1 */
        0x00U, 0x0FU, 0xACU, 0x04U, /* Pairwise Cipher: CCMP */
        0x01U, 0x00U,               /* AKM Count: 1 */
        0x00U, 0x0FU, 0xACU, 0x02U, /* AKM: PSK */
        0x80U, 0x00U,               /* RSN Caps: MFPC (bit 7) */
        0x00U, 0x00U,               /* PMKID Count: 0 */
        0x00U, 0x0FU, 0xACU, 0x06U  /* Group Mgmt Cipher: BIP-CMAC-128 */
    };
    CHECK(brcm_msgbuf_cmd_set_wpaie(&mb, 0U, kRsnMfpBip, sizeof(kRsnMfpBip), &tid) == BRCM_OK);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == (uint16_t)(6U + sizeof(kRsnMfpBip)));
    CHECK(strcmp((const char *)req_slot0, "wpaie") == 0);
    CHECK(memcmp(req_slot0 + 6U, kRsnMfpBip, sizeof(kRsnMfpBip)) == 0);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 4. Exact 78-byte WCC "join" v1 (brcmf_ext_join_params_v1_le) layout verification */
    const uint8_t school_bssid[6] = { 0xA8U, 0x6EU, 0x84U, 0x11U, 0x22U, 0x33U };
    brcm_connect_params_t join_p;
    memset(&join_p, 0, sizeof(join_p));
    join_p.ifidx     = 0U;
    join_p.ssid_len  = 7U;
    memcpy(join_p.ssid, "SchoolN", 7U);
    join_p.has_bssid = true;
    memcpy(join_p.bssid, school_bssid, 6U);
    join_p.chanspec  = 0xD024U; /* 5 GHz Ch 36 20 MHz */
    join_p.wsec      = BRCM_WSEC_AES;
    join_p.wpa_auth  = BRCM_WPA_AUTH_WPA2_PSK;
    join_p.mfp       = BRCM_MFP_CAPABLE;
    join_p.auth_mode = BRCM_AUTH_OPEN;

    CHECK(brcm_msgbuf_cmd_ext_join_v1(&mb, &join_p, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_VAR);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == (uint16_t)(5U + BRCM_EXT_JOIN_V1_BODY_SIZE));
    CHECK(strcmp((const char *)req_slot0, "join") == 0);
    {
        const uint8_t *b = req_slot0 + 5U; /* 78-byte brcmf_ext_join_params_v1_le */
        CHECK(brcm_get_le16(b + 0U) == 1U);          /* version = 1 */
        CHECK(brcm_get_le16(b + 2U) == 0U);          /* pad = 0 */
        CHECK(brcm_get_le32(b + 4U) == 7U);          /* ssid_le.SSID_len */
        CHECK(memcmp(b + 8U, "SchoolN", 7U) == 0);   /* ssid_le.SSID */
        CHECK(b[15] == 0U && b[39] == 0U);           /* zero-padded SSID tail */
        CHECK(b[40] == 0U && b[41] == 0U);           /* scan_le: scan_type=0, pad[0]=0 */
        CHECK(brcm_get_le16(b + 42U) == 0U);         /* scan_le.pad[1..2] = 0 */
        CHECK(brcm_get_le32(b + 44U) == 0xFFFFFFFFU);/* nprobes = -1 */
        CHECK(brcm_get_le32(b + 48U) == 0xFFFFFFFFU);/* active_time = -1 */
        CHECK(brcm_get_le32(b + 52U) == 0xFFFFFFFFU);/* passive_time = -1 */
        CHECK(brcm_get_le32(b + 56U) == 0xFFFFFFFFU);/* home_time = -1 */
        CHECK(brcm_get_le16(b + 60U) == 1U);         /* assoc_v1.version = 1 */
        CHECK(brcm_get_le16(b + 62U) == 0U);         /* assoc_v1.flags = 0 */
        CHECK(memcmp(b + 64U, school_bssid, 6U) == 0);/* assoc_v1.bssid */
        CHECK(brcm_get_le16(b + 70U) == 0U);         /* assoc_v1.bssid_cnt = 0 */
        CHECK(brcm_get_le32(b + 72U) == 1U);         /* assoc_v1.chanspec_num = 1 */
        CHECK(brcm_get_le16(b + 76U) == 0xD024U);    /* assoc_v1.chanspec_list[0] */
    }
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 0U);

    /* "join" v1 without BSSID or chanspec -> wildcard FF:FF:FF:FF:FF:FF and chanspec_num=0 */
    {
        brcm_connect_params_t wild_p = join_p;
        wild_p.has_bssid = false;
        memset(wild_p.bssid, 0, sizeof(wild_p.bssid));
        wild_p.chanspec  = 0U;
        CHECK(brcm_msgbuf_cmd_ext_join_v1(&mb, &wild_p, &tid) == BRCM_OK);
        const uint8_t *b = req_slot0 + 5U;
        for (size_t i = 0U; i < 6U; i++) {
            CHECK(b[64U + i] == 0xFFU);
        }
        CHECK(brcm_get_le32(b + 72U) == 0U);
        CHECK(brcm_get_le16(b + 76U) == 0U);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    }

    /* 5. Exact 70-byte "join" v0 fallback (brcmf_ext_join_params_le) */
    CHECK(brcm_msgbuf_cmd_ext_join_v0(&mb, &join_p, &tid) == BRCM_OK);
    CHECK(test_count_pending_ioctls(&mb) == 1U);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_VAR);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == (uint16_t)(5U + BRCM_EXT_JOIN_V0_BODY_SIZE));
    CHECK(strcmp((const char *)req_slot0, "join") == 0);
    {
        const uint8_t *b = req_slot0 + 5U; /* 70-byte v0 body */
        CHECK(brcm_get_le32(b + 0U) == 7U);
        CHECK(memcmp(b + 4U, "SchoolN", 7U) == 0);
        CHECK(b[36] == 0U && b[37] == 0U);
        CHECK(brcm_get_le16(b + 38U) == 0U);
        CHECK(brcm_get_le32(b + 40U) == 0xFFFFFFFFU);
        CHECK(memcmp(b + 56U, school_bssid, 6U) == 0);
        CHECK(brcm_get_le16(b + 62U) == 0U);
        CHECK(brcm_get_le32(b + 64U) == 1U);
        CHECK(brcm_get_le16(b + 68U) == 0xD024U);
    }
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 6. Exact direct WLC_SET_SSID (26) fallbacks: v1 (52B) and v0 (48B), chanspec_num=0 */
    CHECK(brcm_msgbuf_cmd_set_ssid_join(&mb, &join_p, true, &tid) == BRCM_OK);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_SSID);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == BRCM_JOIN_SET_SSID_V1_SIZE);
    CHECK(brcm_get_le32(req_slot0 + 0U) == 7U);
    CHECK(memcmp(req_slot0 + 4U, "SchoolN", 7U) == 0);
    CHECK(brcm_get_le16(req_slot0 + 36U) == 1U); /* assoc_v1.version */
    CHECK(brcm_get_le16(req_slot0 + 38U) == 0U); /* assoc_v1.flags */
    CHECK(memcmp(req_slot0 + 40U, school_bssid, 6U) == 0);
    CHECK(brcm_get_le16(req_slot0 + 46U) == 0U); /* bssid_cnt */
    CHECK(brcm_get_le32(req_slot0 + 48U) == 0U); /* chanspec_num = 0 (all channels) */
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    CHECK(brcm_msgbuf_cmd_set_ssid_join(&mb, &join_p, false, &tid) == BRCM_OK);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_SET_SSID);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == BRCM_JOIN_SET_SSID_V0_SIZE);
    CHECK(brcm_get_le32(req_slot0 + 0U) == 7U);
    CHECK(memcmp(req_slot0 + 4U, "SchoolN", 7U) == 0);
    CHECK(memcmp(req_slot0 + 36U, school_bssid, 6U) == 0);
    CHECK(brcm_get_le16(req_slot0 + 42U) == 0U); /* bssid_cnt */
    CHECK(brcm_get_le32(req_slot0 + 44U) == 0U); /* chanspec_num = 0 (all channels) */
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 7. Explicit 12-byte scb_val_t WLC_DISASSOC (52) */
    CHECK(brcm_msgbuf_cmd_disassoc_ex(&mb, 0U, school_bssid, 3U, &tid) == BRCM_OK);
    CHECK(brcm_get_le32(LAST_H2D_ITEM() + 8U) == BRCM_WLC_DISASSOC);
    CHECK(brcm_get_le16(LAST_H2D_ITEM() + 14U) == BRCM_SCB_VAL_WIRE_SIZE);
    CHECK(brcm_get_le32(req_slot0 + 0U) == 3U);
    CHECK(memcmp(req_slot0 + 4U, school_bssid, 6U) == 0);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    CHECK(mb.ioctl_sent_count == mb.ioctl_resp_count);

    /* 8. WDI Connect TLV 0x0040 RSN IE extraction -> wpaie + mfp_from_rsne + bip_suite */
    {
        uint8_t inner[128], outer[160];
        size_t p = 0U;
        uint8_t auth_wpa2[4];
        brcm_put_le32(auth_wpa2, BRCM_WDI_AUTH_RSNA_PSK);
        p = test_append_wdi_tlv(inner, sizeof(inner), p, BRCM_WDI_TLV_SSID, "SchoolN", 7U);
        p = test_append_wdi_tlv(inner, sizeof(inner), p, BRCM_WDI_TLV_AUTH_ALGO_LIST, auth_wpa2, 4U);
        p = test_append_wdi_tlv(inner, sizeof(inner), p, BRCM_WDI_TLV_EXTRA_ASSOC_REQ_IES,
                                kRsnMfpBip, (uint16_t)sizeof(kRsnMfpBip));
        size_t o = test_append_wdi_tlv(outer, sizeof(outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS,
                                       inner, (uint16_t)p);
        brcm_connect_params_t parsed;
        CHECK(brcm_wdi_parse_connect_req(outer, o, &parsed) == BRCM_OK);
        CHECK(parsed.wpaie_len == sizeof(kRsnMfpBip));
        CHECK(memcmp(parsed.wpaie, kRsnMfpBip, sizeof(kRsnMfpBip)) == 0);
        CHECK(parsed.mfp_from_rsne == BRCM_MFP_CAPABLE);
        CHECK(parsed.has_bip_suite);
        CHECK(parsed.bip_suite[0] == 0x00U && parsed.bip_suite[1] == 0x0FU &&
              parsed.bip_suite[2] == 0xACU && parsed.bip_suite[3] == 0x06U);
    }

    /* 9. WDI GTK (with non-zero PeerMac + 0x004F RSC) & BIP IGTK (0x0051 + RSC) parsing */
    {
        uint8_t gtk_kt[13], igtk_kt[13];
        brcm_put_le32(gtk_kt + 0U, BRCM_WDI_CIPHER_CCMP);
        brcm_put_le32(gtk_kt + 4U, BRCM_WDI_KEY_DIR_INBOUND);
        gtk_kt[8] = 0U;
        brcm_put_le32(gtk_kt + 9U, BRCM_WDI_KEY_TYPE_GROUP);

        brcm_put_le32(igtk_kt + 0U, BRCM_WDI_CIPHER_BIP);
        brcm_put_le32(igtk_kt + 4U, BRCM_WDI_KEY_DIR_INBOUND);
        igtk_kt[8] = 0U;
        brcm_put_le32(igtk_kt + 9U, BRCM_WDI_KEY_TYPE_IGTK);

        uint8_t key_idx1[4], key_idx4[4];
        brcm_put_le32(key_idx1, 1U);
        brcm_put_le32(key_idx4, 4U);
        uint8_t rsc6[6] = { 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U };
        uint8_t gtk_mat[16], igtk_mat[16];
        memset(gtk_mat, 0xA1, sizeof(gtk_mat));
        memset(igtk_mat, 0xB4, sizeof(igtk_mat));

        uint8_t c1[128], c2[128], outer[320];
        size_t p1 = 0U, p2 = 0U, po = 0U;
        p1 = test_append_wdi_tlv(c1, sizeof(c1), p1, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, gtk_kt, 13U);
        /* Even if Windows tags a GTK with the AP's PeerMac, GROUP key MUST stay non-pairwise + zero ea! */
        p1 = test_append_wdi_tlv(c1, sizeof(c1), p1, BRCM_WDI_TLV_PEER_MAC_ADDRESS, school_bssid, 6U);
        p1 = test_append_wdi_tlv(c1, sizeof(c1), p1, BRCM_WDI_TLV_CIPHER_KEY_ID, key_idx1, 4U);
        p1 = test_append_wdi_tlv(c1, sizeof(c1), p1, BRCM_WDI_TLV_CIPHER_KEY_RSC, rsc6, 6U);
        p1 = test_append_wdi_tlv(c1, sizeof(c1), p1, BRCM_WDI_TLV_CIPHER_KEY_CCMP_KEY, gtk_mat, 16U);

        p2 = test_append_wdi_tlv(c2, sizeof(c2), p2, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, igtk_kt, 13U);
        p2 = test_append_wdi_tlv(c2, sizeof(c2), p2, BRCM_WDI_TLV_CIPHER_KEY_ID, key_idx4, 4U);
        p2 = test_append_wdi_tlv(c2, sizeof(c2), p2, BRCM_WDI_TLV_CIPHER_KEY_RSC, rsc6, 6U);
        p2 = test_append_wdi_tlv(c2, sizeof(c2), p2, BRCM_WDI_TLV_CIPHER_KEY_BIP_KEY, igtk_mat, 16U);

        po = test_append_wdi_tlv(outer, sizeof(outer), po, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, c1, (uint16_t)p1);
        po = test_append_wdi_tlv(outer, sizeof(outer), po, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, c2, (uint16_t)p2);

        brcm_wsec_key_t kout[4];
        size_t kcnt = 0U;
        CHECK(brcm_wdi_parse_cipher_keys_req(outer, po, false, kout, 4U, &kcnt) == BRCM_OK);
        CHECK(kcnt == 2U);
        /* GTK checks */
        CHECK(!kout[0].is_pairwise && kout[0].key_index == 1U && kout[0].algo == BRCM_CRYPTO_ALGO_AES_CCM);
        CHECK((kout[0].flags & BRCM_WSEC_PRIMARY_KEY) != 0U);
        const uint8_t zero_mac[6] = { 0, 0, 0, 0, 0, 0 };
        CHECK(memcmp(kout[0].peer_mac, zero_mac, 6U) == 0);
        CHECK(kout[0].iv_initialized && kout[0].rxiv_lo == 0x2211U && kout[0].rxiv_hi == 0x66554433U);
        /* IGTK BIP checks */
        CHECK(!kout[1].is_pairwise && kout[1].key_index == 4U && kout[1].algo == BRCM_CRYPTO_ALGO_AES_CCM);
        CHECK(kout[1].key_len == 16U && memcmp(kout[1].key_data, igtk_mat, 16U) == 0);
        CHECK((kout[1].flags & BRCM_WSEC_PRIMARY_KEY) != 0U && kout[1].iv_initialized);
    }

    /* 10. brcm_msgbuf_flowring_is_created() lifecycle & brcm_wdi_build_link_state_change_ex() (63B) */
    {
        uint8_t sta_mac[6] = { 0x92U, 0xDAU, 0x54U, 0x63U, 0x0EU, 0x78U };
        uint16_t fid = 0U;
        CHECK(brcm_msgbuf_flowring_create(&mb, &pool, 0U, school_bssid, sta_mac, 0U, 64U, &fid) == BRCM_OK);
        CHECK(!brcm_msgbuf_flowring_is_created(&mb, fid));
        brcm_ctrl_cmplt_kind_t ckind = BRCM_CTRL_CMPLT_NONE;
        CHECK(brcm_msgbuf_ctrl_poll(&mb, &ckind, NULL, NULL, 0U, NULL, 0U, NULL) == BRCM_ERR_RING_EMPTY);
        CHECK(brcm_msgbuf_flowring_is_created(&mb, fid));
        CHECK(brcm_msgbuf_flowring_delete(&mb, fid) == BRCM_OK);
        CHECK(!brcm_msgbuf_flowring_is_created(&mb, fid));

        uint8_t lsc_buf[96];
        size_t lsc_len = 0U;
        CHECK(brcm_wdi_build_link_state_change_ex(sta_mac, school_bssid, 1201001U, 1201001U,
                                                 85U, 36U, BRCM_WDI_BAND_ID_5000, -52, 80U,
                                                 lsc_buf, sizeof(lsc_buf), &lsc_len) == BRCM_OK);
        CHECK(lsc_len == 63U); /* 19B (0x0056) + 44B (0x0204) */
        CHECK(brcm_get_le16(lsc_buf + 0U) == BRCM_WDI_TLV_LINK_STATE_CHANGE_PARAMS);
        CHECK(brcm_get_le16(lsc_buf + 2U) == 15U);
        CHECK(memcmp(lsc_buf + 4U, school_bssid, 6U) == 0);
        CHECK(brcm_get_le32(lsc_buf + 10U) == 1201001U);
        CHECK(lsc_buf[18] == 85U);
        CHECK(brcm_get_le16(lsc_buf + 19U) == BRCM_WDI_TLV_LINK_INFO);
        CHECK(brcm_get_le16(lsc_buf + 21U) == 40U);
        CHECK(brcm_get_le32(lsc_buf + 23U) == 0U); /* LinkID = 0 */
        CHECK(memcmp(lsc_buf + 27U, sta_mac, 6U) == 0);
        CHECK(memcmp(lsc_buf + 33U, school_bssid, 6U) == 0);
        CHECK(brcm_get_le32(lsc_buf + 39U) == 36U);
        CHECK(brcm_get_le32(lsc_buf + 43U) == BRCM_WDI_BAND_ID_5000);
        CHECK((int32_t)brcm_get_le32(lsc_buf + 47U) == -52);
        CHECK(brcm_get_le32(lsc_buf + 51U) == 80U);
    }

    #undef LAST_H2D_ITEM
    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] 1.0.0.18 WCC join v1/v0/SET_SSID, WLC 20/22/134/165, RSC/BIP keys & LSC Ex verified.\n");
}

/* ==========================================================================
 * Test 18: 1.0.0.19 join_ver Negotiation (0 / 1 / UNSUPPORTED), v0-First Join
 *          Order (chanspec=0), RSNA_PSK > WPA3_SAE Transition Preference,
 *          Broadcast BSSID Filtering, RX data_offset Fallback & WdiWorkItem Kick
 * ========================================================================== */

static void test_wcc_10019_join_ver_v0_first_auth_bssid_rxoff_and_work_kick(void)
{
    printf("[TEST 18] 1.0.0.19: join_ver negotiation, v0-first join, RSNA_PSK pref, RX offset & work kick...\n");

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id              = BRCM_CHIP_ID_4387;
    hw.chip_rev             = 7U;
    hw.tcm_base             = 0x00740000U;
    hw.tcm_size             = 0x00260000U;
    hw.tcm                  = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma             = dma_slab;
    hw.host_iova_base       = 0x0000000001000000ULL;
    hw.host_dma_size        = dma_bytes;
    hw.auto_boot_fw         = true;
    hw.enable_erom          = true;
    hw.erom_base            = 0x1810F000U;
    hw.arm_base             = 0x18007000U;
    hw.pcie2_base           = 0x18005000U;
    hw.sysmem_base          = 0x18008000U;
    hw.sysmem_bank_count    = 19U;
    hw.sysmem_bank_info     = 15U;
    hw.shared_rx_dataoffset = 64U; /* Real Apple M2 BCM4387 C2 non-zero rx_dataoffset */
    hw.shared_extra_flags   = BRCM_PCIE_SHARED_DMA_INDEX |
                              BRCM_PCIE_SHARED_DMA_2B_IDX |
                              BRCM_PCIE_SHARED_HOSTRDY_DB1;
    hw.msgbuf_sim_enabled   = true;
    hw.mock_join_ver_enabled = true;

    size_t ew = 0U;
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCA7 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18007000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18107000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18005000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18105000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = (BRCM_CORE_ID_SYSMEM << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18008000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18108000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, 0x14E4U, 0x4433U, 0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("macaddr=92:da:54:63:0e:78\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    const uint8_t *req_slot0 = (const uint8_t *)mb.ioctl_req_dma.vaddr;
    const uint8_t *h2d_ctrl  = (const uint8_t *)mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].dma.vaddr;
    uint16_t tid = 0U;
    brcm_ioctl_result_t ires;
    uint8_t resp[32];

    #define LAST_H2D_ITEM18() \
        (h2d_ctrl + (size_t)((mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr + \
                              mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].depth - 1U) % \
                             mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].depth) * BRCM_RING_ITEM_H2D_CTRL)

    /* 1a. "join_ver" negotiation: BCME_UNSUPPORTED (-23) -> default v0 (0U) */
    hw.mock_join_ver_status   = BRCM_BCME_UNSUPPORTED;
    hw.mock_join_ver_major    = 1U;
    hw.mock_join_ver_minor    = 0U;
    hw.mock_join_ver_resp_len = 0U;
    CHECK(brcm_msgbuf_cmd_get_join_ver(&mb, 0U, &tid) == BRCM_OK);
    CHECK(brcm_get_le32(LAST_H2D_ITEM18() + 8U) == BRCM_WLC_GET_VAR);
    CHECK(brcm_get_le16(LAST_H2D_ITEM18() + 14U) == 16U);
    CHECK(brcm_get_le16(LAST_H2D_ITEM18() + 16U) == 16U);
    CHECK(strcmp((const char *)req_slot0, "join_ver") == 0);
    memset(resp, 0xAA, sizeof(resp));
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, resp, sizeof(resp)) == BRCM_OK);
    CHECK(ires.trans_id == tid && ires.status == BRCM_BCME_UNSUPPORTED);
    CHECK(brcm_msgbuf_parse_join_ver(ires.status, resp, ires.resp_len) == 0U);

    /* 1b. "join_ver" returns {major=0, minor=1} -> v0 (0U) */
    hw.mock_join_ver_status   = 0;
    hw.mock_join_ver_major    = 0U;
    hw.mock_join_ver_minor    = 1U;
    hw.mock_join_ver_resp_len = 4U;
    CHECK(brcm_msgbuf_cmd_get_join_ver(&mb, 0U, &tid) == BRCM_OK);
    memset(resp, 0, sizeof(resp));
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, resp, sizeof(resp)) == BRCM_OK);
    CHECK(ires.status == 0 && ires.resp_len == 4U);
    CHECK(brcm_msgbuf_parse_join_ver(ires.status, resp, ires.resp_len) == 0U);

    /* 1c. "join_ver" returns {major=1, minor=0} (or u32=1) -> v1 (1U) */
    hw.mock_join_ver_status   = 0;
    hw.mock_join_ver_major    = 1U;
    hw.mock_join_ver_minor    = 0U;
    hw.mock_join_ver_resp_len = 16U;
    CHECK(brcm_msgbuf_cmd_get_join_ver(&mb, 0U, &tid) == BRCM_OK);
    memset(resp, 0, sizeof(resp));
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, resp, sizeof(resp)) == BRCM_OK);
    CHECK(ires.status == 0 && ires.resp_len == 16U);
    CHECK(brcm_msgbuf_parse_join_ver(ires.status, resp, ires.resp_len) == 1U);

    /* 1d. "join_ver" parser edge cases: major=1 minor=2 -> 1, major=2 -> 0, resp_len<2 -> 0 */
    {
        const uint8_t v1_2[4] = { 0x01U, 0x00U, 0x02U, 0x00U };
        const uint8_t v2_0[4] = { 0x02U, 0x00U, 0x00U, 0x00U };
        const uint8_t short1[1] = { 0x01U };
        CHECK(brcm_msgbuf_parse_join_ver(0, v1_2, sizeof(v1_2)) == 1U);
        CHECK(brcm_msgbuf_parse_join_ver(0, v2_0, sizeof(v2_0)) == 0U);
        CHECK(brcm_msgbuf_parse_join_ver(0, short1, sizeof(short1)) == 0U);
        CHECK(brcm_msgbuf_parse_join_ver(-1, v1_2, sizeof(v1_2)) == 0U);
        CHECK(brcm_msgbuf_parse_join_ver(0, NULL, 4U) == 0U);
    }

    /* 2. Join plan ordering & version-mismatch error gate */
    {
        brcm_join_op_kind_t plan[8];
        /* NegotiatedJoinVer == 0 with chanspec: v0(allch) -> v0(ch) -> SET_SSID v0 (NO v1!) */
        size_t n0 = brcm_msgbuf_build_join_plan(0U, true, plan, 8U);
        CHECK(n0 == 3U);
        CHECK(plan[0] == BRCM_JOIN_OP_EXT_V0_ALLCH);
        CHECK(plan[1] == BRCM_JOIN_OP_EXT_V0_CH);
        CHECK(plan[2] == BRCM_JOIN_OP_SSID_V0);

        /* NegotiatedJoinVer == 0 without chanspec: v0(allch) -> SET_SSID v0 */
        size_t n0_noch = brcm_msgbuf_build_join_plan(0U, false, plan, 8U);
        CHECK(n0_noch == 2U);
        CHECK(plan[0] == BRCM_JOIN_OP_EXT_V0_ALLCH);
        CHECK(plan[1] == BRCM_JOIN_OP_SSID_V0);

        /* NegotiatedJoinVer == 1 with chanspec: v1(allch) -> v1(ch) -> SET_SSID v1 -> v0(allch) -> SET_SSID v0 */
        size_t n1 = brcm_msgbuf_build_join_plan(1U, true, plan, 8U);
        CHECK(n1 == 5U);
        CHECK(plan[0] == BRCM_JOIN_OP_EXT_V1_ALLCH);
        CHECK(plan[1] == BRCM_JOIN_OP_EXT_V1_CH);
        CHECK(plan[2] == BRCM_JOIN_OP_SSID_V1);
        CHECK(plan[3] == BRCM_JOIN_OP_EXT_V0_ALLCH);
        CHECK(plan[4] == BRCM_JOIN_OP_SSID_V0);

        /* Only explicit version/length mismatch errors allow v0 -> v1 fallback */
        CHECK(brcm_msgbuf_join_err_is_ver_mismatch(BRCM_BCME_VERSION));
        CHECK(brcm_msgbuf_join_err_is_ver_mismatch(BRCM_BCME_BADLEN));
        CHECK(brcm_msgbuf_join_err_is_ver_mismatch(BRCM_BCME_BUFTOOSHORT));
        CHECK(!brcm_msgbuf_join_err_is_ver_mismatch(0));
        CHECK(!brcm_msgbuf_join_err_is_ver_mismatch(-1));
        CHECK(!brcm_msgbuf_join_err_is_ver_mismatch(BRCM_BCME_UNSUPPORTED));
    }

    /* 3. Verify BRCM_JOIN_OP_EXT_V0_ALLCH sends 70B v0 with chanspec_num=0 & exact BSSID */
    {
        const uint8_t m2_bssid[6] = { 0xACU, 0x15U, 0xA2U, 0x99U, 0x68U, 0x5FU };
        brcm_connect_params_t jp;
        memset(&jp, 0, sizeof(jp));
        jp.ssid_len  = 3U;
        memcpy(jp.ssid, "S25", 3U);
        jp.has_bssid = true;
        memcpy(jp.bssid, m2_bssid, 6U);
        jp.chanspec  = 0xD02CU; /* 5 GHz Ch 44 */

        CHECK(brcm_msgbuf_cmd_join_op(&mb, &jp, BRCM_JOIN_OP_EXT_V0_ALLCH, &tid) == BRCM_OK);
        CHECK(jp.chanspec == 0xD02CU); /* Input params must not be mutated */
        CHECK(brcm_get_le32(LAST_H2D_ITEM18() + 8U) == BRCM_WLC_SET_VAR);
        CHECK(brcm_get_le16(LAST_H2D_ITEM18() + 14U) == (uint16_t)(5U + BRCM_EXT_JOIN_V0_BODY_SIZE));
        CHECK(strcmp((const char *)req_slot0, "join") == 0);
        const uint8_t *body = req_slot0 + 5U;
        CHECK(brcm_get_le32(body + 0U) == 3U);
        CHECK(memcmp(body + 4U, "S25", 3U) == 0);
        CHECK(memcmp(body + 56U, m2_bssid, 6U) == 0);
        CHECK(brcm_get_le16(body + 62U) == 0U);
        CHECK(brcm_get_le32(body + 64U) == 0U); /* chanspec_num = 0 (all channels) */
        CHECK(brcm_get_le16(body + 68U) == 0U);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* Step 2 fallback with explicit chanspec sends chanspec_num = 1, chanspec = 0xD02C */
        CHECK(brcm_msgbuf_cmd_join_op(&mb, &jp, BRCM_JOIN_OP_EXT_V0_CH, &tid) == BRCM_OK);
        CHECK(brcm_get_le32(body + 64U) == 1U);
        CHECK(brcm_get_le16(body + 68U) == 0xD02CU);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    }

    /* 4. WDI_TLV_AUTH_ALGO_LIST: M7 enables SAEAuthenticationSupported = TRUE, so prefer
     *    WPA3-SAE over RSNA_PSK in BOTH orders on transition APs, and reject FF:FF:FF:FF:FF:FF
     *    in ALLOWED_BSSIDS_LIST so real BSS_ENTRY BSSID wins! */
    {
        const uint8_t bcast_bssid[6] = { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU };
        const uint8_t real_bssid[6]  = { 0xACU, 0x15U, 0xA2U, 0x99U, 0x68U, 0x5FU };

        for (int order = 0; order < 2; order++) {
            uint8_t auth_pair[8];
            if (order == 0) {
                brcm_put_le32(auth_pair + 0U, BRCM_WDI_AUTH_RSNA_PSK);
                brcm_put_le32(auth_pair + 4U, BRCM_WDI_AUTH_WPA3_SAE);
            } else {
                brcm_put_le32(auth_pair + 0U, BRCM_WDI_AUTH_WPA3_SAE);
                brcm_put_le32(auth_pair + 4U, BRCM_WDI_AUTH_RSNA_PSK);
            }
            uint8_t bss_in[32], conn_in[192], req_buf[256];
            size_t bp = test_append_wdi_tlv(bss_in, sizeof(bss_in), 0U,
                                            BRCM_WDI_TLV_BSSID, real_bssid, 6U);
            size_t cp = 0U;
            cp = test_append_wdi_tlv(conn_in, sizeof(conn_in), cp, BRCM_WDI_TLV_SSID, "SchoolN", 7U);
            cp = test_append_wdi_tlv(conn_in, sizeof(conn_in), cp,
                                     BRCM_WDI_TLV_ALLOWED_BSSIDS_LIST, bcast_bssid, 6U);
            cp = test_append_wdi_tlv(conn_in, sizeof(conn_in), cp,
                                     BRCM_WDI_TLV_AUTH_ALGO_LIST, auth_pair, sizeof(auth_pair));
            size_t rp = 0U;
            rp = test_append_wdi_tlv(req_buf, sizeof(req_buf), rp,
                                     BRCM_WDI_TLV_CONNECT_PARAMETERS, conn_in, (uint16_t)cp);
            rp = test_append_wdi_tlv(req_buf, sizeof(req_buf), rp,
                                     BRCM_WDI_TLV_CONNECT_BSS_ENTRY, bss_in, (uint16_t)bp);

            brcm_connect_params_t parsed;
            CHECK(brcm_wdi_parse_connect_req(req_buf, rp, &parsed) == BRCM_OK);
            CHECK(parsed.auth_type == 2U);
            CHECK(parsed.wpa_auth == BRCM_WPA_AUTH_SAE);
            CHECK(parsed.auth_mode == BRCM_AUTH_SAE);
            CHECK(parsed.wdi_auth_algo == BRCM_WDI_AUTH_WPA3_SAE);
            CHECK(parsed.mfp == BRCM_MFP_REQUIRED);
            CHECK(parsed.wsec == BRCM_WSEC_AES);
            CHECK(parsed.has_bssid && memcmp(parsed.bssid, real_bssid, 6U) == 0);
        }

        /* Broadcast BSSID alone leaves has_bssid=false so BssCache strongest-RSSI enriches it */
        uint8_t solo[64], solo_outer[96];
        size_t sp = 0U;
        sp = test_append_wdi_tlv(solo, sizeof(solo), sp, BRCM_WDI_TLV_SSID, "S25", 3U);
        sp = test_append_wdi_tlv(solo, sizeof(solo), sp, BRCM_WDI_TLV_BSSID, bcast_bssid, 6U);
        size_t so = test_append_wdi_tlv(solo_outer, sizeof(solo_outer), 0U,
                                        BRCM_WDI_TLV_CONNECT_PARAMETERS, solo, (uint16_t)sp);
        brcm_connect_params_t solo_conn;
        CHECK(brcm_wdi_parse_connect_req(solo_outer, so, &solo_conn) == BRCM_OK);
        CHECK(!solo_conn.has_bssid);
    }

    /* 5. RX completion data_offset == 0 falls back to shared.rx_dataoffset (64B on M2 BCM4387) */
    {
        uint8_t rxc_item[BRCM_RING_ITEM_D2H_RX_CMPLT];
        memset(rxc_item, 0, sizeof(rxc_item));
        rxc_item[0] = BRCM_MSGTYPE_RX_CMPLT;
        brcm_put_le32(rxc_item + 4U, 1U);
        brcm_put_le16(rxc_item + 14U, 128U);
        brcm_put_le16(rxc_item + 16U, 0U); /* firmware omitted per-pkt offset -> use shared.rx_dataoffset */
        mock_wlan_push_d2h(&hw, 2U, rxc_item);

        brcm_rx_completion_t rxc;
        CHECK(brcm_msgbuf_rx_reap(&mb, &rxc) == BRCM_OK);
        CHECK(rxc.data_offset == 64U && rxc.data_len == 128U);

        /* Explicit non-zero per-packet data_offset is preserved verbatim */
        brcm_put_le16(rxc_item + 16U, 32U);
        mock_wlan_push_d2h(&hw, 2U, rxc_item);
        CHECK(brcm_msgbuf_rx_reap(&mb, &rxc) == BRCM_OK);
        CHECK(rxc.data_offset == 32U);
    }

    /* 6. Async BRCM_EV_SET_SSID (status=0) over D2H_CTRL_COMPLETE (with rx_dataoffset=64)
     *    + verification that WatchdogTimer kicks WdiWorkItem on APPLE_WLAN_WORK_ASSOC_COMPLETE */
    {
        const uint8_t ap_mac[6] = { 0xACU, 0x15U, 0xA2U, 0x99U, 0x68U, 0x5FU };
        CHECK(hw.event_count > 0U);
        uint32_t evt_pktid = hw.event_pktids[0];
        uint8_t *evt_buf = (uint8_t *)mock_iova_to_host(&hw, hw.event_iovas[0], 256U);
        CHECK(evt_buf != NULL);
        memset(evt_buf, 0, 256U);
        uint8_t *eth = evt_buf + hw.shared_rx_dataoffset;
        test_put_be16(eth + 12U, BRCM_ETHERTYPE_BCM_EVENT);
        test_put_be16(eth + 14U, 0x8001U);
        eth[19] = 0x00U; eth[20] = 0x10U; eth[21] = 0x18U;
        test_put_be32(eth + 28U, BRCM_EV_SET_SSID);
        test_put_be32(eth + 32U, BRCM_E_STATUS_SUCCESS);
        memcpy(eth + 48U, ap_mac, 6U);

        uint8_t ev_item[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
        memset(ev_item, 0, sizeof(ev_item));
        ev_item[0] = BRCM_MSGTYPE_WL_EVENT;
        brcm_put_le32(ev_item + 4U, evt_pktid);
        brcm_put_le16(ev_item + 12U, 72U);
        mock_wlan_push_d2h(&hw, 0U, ev_item);

        brcm_ctrl_cmplt_kind_t ckind = BRCM_CTRL_CMPLT_NONE;
        uint8_t raw_evt[128];
        size_t raw_evt_len = 0U;
        CHECK(brcm_msgbuf_ctrl_poll(&mb, &ckind, NULL, NULL, 0U,
                                    raw_evt, sizeof(raw_evt), &raw_evt_len) == BRCM_OK);
        CHECK(ckind == BRCM_CTRL_CMPLT_EVENT && raw_evt_len == 72U);

        brcm_wl_event_t wl_evt;
        CHECK(brcm_msgbuf_parse_wl_event(raw_evt, raw_evt_len, &wl_evt) == BRCM_OK);
        CHECK(wl_evt.event_type == BRCM_EV_SET_SSID && wl_evt.status == BRCM_E_STATUS_SUCCESS);
        CHECK(memcmp(wl_evt.addr, ap_mac, 6U) == 0);

        /* Verify Windows driver WatchdogTimer kicks WdiWorkItem when APPLE_WLAN_WORK_ASSOC_COMPLETE
         * is enqueued during WlanDrainControlCompletionsLocked, and publishes new telemetry keys. */
        FILE *wf = fopen("win/apple_wlan_wificx.c", "rb");
        if (wf != NULL) {
            CHECK(fseek(wf, 0, SEEK_END) == 0);
            long fsz = ftell(wf);
            CHECK(fsz > 0 && fsz < 1024L * 1024L);
            rewind(wf);
            char *src = (char *)malloc((size_t)fsz + 1U);
            CHECK(src != NULL);
            size_t rd = fread(src, 1U, (size_t)fsz, wf);
            fclose(wf);
            src[rd] = '\0';

            const char *wd = strstr(src, "VOID AppleWlanEvtTaskWatchdogTimer(");
            CHECK(wd != NULL);
            const char *wd_end = strstr(wd, "VOID AppleWlanEvtWificxSendCommand(");
            CHECK(wd_end != NULL && wd_end > wd);
            const char *kick = strstr(wd, "WlanKickWorkItem(devCtx)");
            CHECK(kick != NULL && kick < wd_end);
            CHECK(strstr(src, "L\"WlanJoinVerNegotiated\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastAssocStatus\"") != NULL);
            CHECK(strstr(src, "APPLE_WLAN_WORK_ASSOC_COMPLETE") != NULL);
            free(src);
        }
    }

    #undef LAST_H2D_ITEM18
    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] 1.0.0.19 join_ver negotiation, v0-first join, RSNA_PSK pref, RX offset & work kick verified.\n");
}

/* ==========================================================================
 * Test 19: 1.0.0.20 Native-802.11 <-> Ethernet-II TX/RX Data Path,
 *          FlowRing Delete-Pending (0x06) Lifecycle, WPA2 MFP & MSI/DART Safety
 * ========================================================================== */

static void test_wcc_10020_native_80211_flowring_delete_wpa2_and_msi(void)
{
    printf("[TEST 19] 1.0.0.20 Native-802.11 TX/RX, FlowRing 0x06 lifecycle, WPA2 MFP & DART/MSI...\n");

    const uint8_t bssid[6] = { 0xACU, 0x15U, 0xA2U, 0x99U, 0x68U, 0x5FU };
    const uint8_t sta[6]   = { 0x92U, 0xDAU, 0x54U, 0x63U, 0x0EU, 0x78U };
    const uint8_t dst[6]   = { 0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U };
    const uint8_t payload[12] = { 0x02U, 0x03U, 0x00U, 0x75U, 0xDEU, 0xADU,
                                  0xBEU, 0xEFU, 0x11U, 0x22U, 0x33U, 0x44U };

    /* 1a. TX 802.11 To-DS Data (24B + 8B RFC 1042 LLC/SNAP): EAPOL 0x888E, IPv4 0x0800, ARP 0x0806 */
    {
        const uint16_t ethertypes[3] = { 0x888EU, 0x0800U, 0x0806U };
        for (size_t i = 0U; i < 3U; i++) {
            uint8_t frame[24U + 8U + sizeof(payload)];
            memset(frame, 0, sizeof(frame));
            frame[0] = 0x08U; /* ver=0, type=Data, subtype=0 */
            frame[1] = 0x01U; /* ToDS=1, FromDS=0 */
            memcpy(frame + 4U,  bssid, 6U); /* A1 = BSSID */
            memcpy(frame + 10U, sta,   6U); /* A2 = SA */
            memcpy(frame + 16U, dst,   6U); /* A3 = DA */
            frame[24] = 0xAAU; frame[25] = 0xAAU; frame[26] = 0x03U;
            frame[27] = 0x00U; frame[28] = 0x00U; frame[29] = 0x00U;
            frame[30] = (uint8_t)(ethertypes[i] >> 8);
            frame[31] = (uint8_t)(ethertypes[i] & 0xFFU);
            memcpy(frame + 32U, payload, sizeof(payload));

            brcm_tx_frame_plan_t plan;
            CHECK(brcm_msgbuf_plan_tx_frame(frame, sizeof(frame), sizeof(frame), &plan) == BRCM_OK);
            CHECK(plan.kind == BRCM_TX_FRAME_NATIVE_WIFI);
            CHECK(plan.frame_control == 0x0108U);
            CHECK(memcmp(plan.ethernet_header + 0U, dst, 6U) == 0);
            CHECK(memcmp(plan.ethernet_header + 6U, sta, 6U) == 0);
            CHECK(plan.ethernet_header[12] == (uint8_t)(ethertypes[i] >> 8));
            CHECK(plan.ethernet_header[13] == (uint8_t)(ethertypes[i] & 0xFFU));
            CHECK(plan.payload_offset == 32U);
            CHECK(plan.ethernet_length == BRCM_MSGBUF_ETH_HDR_LEN + sizeof(payload));
        }
    }

    /* 1b. TX QoS To-DS (26B + 8B = 34B) + bridge-tunnel OUI (00:00:F8) */
    {
        uint8_t frame[26U + 8U + 16U];
        memset(frame, 0, sizeof(frame));
        frame[0] = 0x88U; /* QoS Data (subtype 8) */
        frame[1] = 0x01U; /* ToDS=1 */
        memcpy(frame + 4U,  bssid, 6U);
        memcpy(frame + 10U, sta,   6U);
        memcpy(frame + 16U, dst,   6U);
        frame[26] = 0xAAU; frame[27] = 0xAAU; frame[28] = 0x03U;
        frame[29] = 0x00U; frame[30] = 0x00U; frame[31] = 0xF8U; /* IEEE 802.1H bridge-tunnel */
        frame[32] = 0x88U; frame[33] = 0x8EU;

        brcm_tx_frame_plan_t plan;
        CHECK(brcm_msgbuf_plan_tx_frame(frame, BRCM_MSGBUF_TX_PREFIX_LEN, sizeof(frame), &plan) == BRCM_OK);
        CHECK(plan.kind == BRCM_TX_FRAME_NATIVE_WIFI);
        CHECK(plan.payload_offset == 34U);
        CHECK(plan.ethernet_length == BRCM_MSGBUF_ETH_HDR_LEN + 16U);
        CHECK(memcmp(plan.ethernet_header + 0U, dst, 6U) == 0);
        CHECK(memcmp(plan.ethernet_header + 6U, sta, 6U) == 0);
        CHECK(plan.ethernet_header[12] == 0x88U && plan.ethernet_header[13] == 0x8EU);
    }

    /* 1c. TX WDS 4-address + QoS + HTC/Order (24 + 6 + 2 + 4 + 8 = 44B exact max prefix) */
    {
        uint8_t frame[44U + 20U];
        memset(frame, 0, sizeof(frame));
        frame[0] = 0x88U; /* QoS Data */
        frame[1] = 0x83U; /* ToDS=1, FromDS=1, Order/HTC=1 */
        memcpy(frame + 4U,  bssid, 6U); /* A1 = RA */
        memcpy(frame + 10U, bssid, 6U); /* A2 = TA */
        memcpy(frame + 16U, dst,   6U); /* A3 = DA */
        memcpy(frame + 24U, sta,   6U); /* A4 = SA */
        /* QoS Ctrl @ 30..31, HTC @ 32..35, LLC/SNAP @ 36..43 */
        frame[36] = 0xAAU; frame[37] = 0xAAU; frame[38] = 0x03U;
        frame[39] = 0x00U; frame[40] = 0x00U; frame[41] = 0x00U;
        frame[42] = 0x08U; frame[43] = 0x00U;

        brcm_tx_frame_plan_t plan;
        CHECK(brcm_msgbuf_plan_tx_frame(frame, BRCM_MSGBUF_TX_PREFIX_LEN, sizeof(frame), &plan) == BRCM_OK);
        CHECK(plan.kind == BRCM_TX_FRAME_NATIVE_WIFI);
        CHECK(plan.payload_offset == 44U);
        CHECK(plan.ethernet_length == BRCM_MSGBUF_ETH_HDR_LEN + 20U);
        CHECK(memcmp(plan.ethernet_header + 0U, dst, 6U) == 0);
        CHECK(memcmp(plan.ethernet_header + 6U, sta, 6U) == 0);
        CHECK(plan.ethernet_header[12] == 0x08U && plan.ethernet_header[13] == 0x00U);
    }

    /* 1d. TX Ethernet-II passthrough & malformed/truncated native Wi-Fi rejection */
    {
        uint8_t eth[60];
        memset(eth, 0x5A, sizeof(eth));
        memcpy(eth + 0U, dst, 6U); /* dst[0]=0x00 -> not 802.11 Data */
        memcpy(eth + 6U, sta, 6U);
        eth[12] = 0x08U; eth[13] = 0x06U;

        brcm_tx_frame_plan_t plan;
        CHECK(brcm_msgbuf_plan_tx_frame(eth, BRCM_MSGBUF_TX_PREFIX_LEN, sizeof(eth), &plan) == BRCM_OK);
        CHECK(plan.kind == BRCM_TX_FRAME_ETHERNET);
        CHECK(plan.payload_offset == BRCM_MSGBUF_ETH_HDR_LEN);
        CHECK(plan.ethernet_length == sizeof(eth));
        CHECK(memcmp(plan.ethernet_header, eth, BRCM_MSGBUF_ETH_HDR_LEN) == 0);

        /* Truncated 802.11 Data (28B < 32B) -> INVALID_NATIVE_WIFI */
        uint8_t trunc_d11[28];
        memset(trunc_d11, 0, sizeof(trunc_d11));
        trunc_d11[0] = 0x08U; trunc_d11[1] = 0x01U;
        CHECK(brcm_msgbuf_plan_tx_frame(trunc_d11, sizeof(trunc_d11), sizeof(trunc_d11), &plan) == BRCM_OK);
        CHECK(plan.kind == BRCM_TX_FRAME_INVALID_NATIVE_WIFI);

        /* 802.11 Data with corrupted LLC/SNAP -> INVALID_NATIVE_WIFI */
        uint8_t bad_llc[40];
        memset(bad_llc, 0, sizeof(bad_llc));
        bad_llc[0] = 0x08U; bad_llc[1] = 0x01U;
        bad_llc[24] = 0xFFU; bad_llc[25] = 0xFFU;
        CHECK(brcm_msgbuf_plan_tx_frame(bad_llc, sizeof(bad_llc), sizeof(bad_llc), &plan) == BRCM_OK);
        CHECK(plan.kind == BRCM_TX_FRAME_INVALID_NATIVE_WIFI);

        /* Too short (< 14B) or short prefix -> BRCM_ERR_INVALID_ARG */
        CHECK(brcm_msgbuf_plan_tx_frame(eth, 13U, 13U, &plan) == BRCM_ERR_INVALID_ARG);
        CHECK(brcm_msgbuf_plan_tx_frame(eth, 10U, 60U, &plan) == BRCM_ERR_INVALID_ARG);
    }

    /* 2. RX Ethernet-II -> From-DS 802.11 + RFC 1042 LLC/SNAP round-trip, seq wrap & capacity guard */
    {
        uint8_t eth_rx[BRCM_MSGBUF_ETH_HDR_LEN + sizeof(payload)];
        memcpy(eth_rx + 0U, sta, 6U); /* DA = our STA */
        memcpy(eth_rx + 6U, dst, 6U); /* SA = AP / gateway */
        eth_rx[12] = 0x88U; eth_rx[13] = 0x8EU; /* EAPOL M1 */
        memcpy(eth_rx + 14U, payload, sizeof(payload));

        uint8_t dot11_rx[128];
        size_t native_len = 0U;
        CHECK(brcm_msgbuf_eth_to_dot11_rx(eth_rx, sizeof(eth_rx), bssid, 0x0FFFU,
                                          dot11_rx, sizeof(dot11_rx), &native_len) == BRCM_OK);
        CHECK(native_len == sizeof(eth_rx) + 18U);
        CHECK(dot11_rx[0] == 0x08U && dot11_rx[1] == 0x02U); /* FC = 0x0208 (From-DS Data) */
        CHECK(memcmp(dot11_rx + 4U,  sta,   6U) == 0);       /* A1 = DA */
        CHECK(memcmp(dot11_rx + 10U, bssid, 6U) == 0);       /* A2 = ConnectedBssid */
        CHECK(memcmp(dot11_rx + 16U, dst,   6U) == 0);       /* A3 = SA */
        CHECK(brcm_get_le16(dot11_rx + 22U) == 0xFFF0U);     /* (0x0FFF << 4) */
        CHECK(dot11_rx[24] == 0xAAU && dot11_rx[25] == 0xAAU && dot11_rx[26] == 0x03U &&
              dot11_rx[27] == 0x00U && dot11_rx[28] == 0x00U && dot11_rx[29] == 0x00U);
        CHECK(dot11_rx[30] == 0x88U && dot11_rx[31] == 0x8EU);
        CHECK(memcmp(dot11_rx + 32U, payload, sizeof(payload)) == 0);

        /* Round-trip back through brcm_msgbuf_plan_tx_frame (From-DS branch) recovers exact Eth-II */
        brcm_tx_frame_plan_t rt;
        CHECK(brcm_msgbuf_plan_tx_frame(dot11_rx, BRCM_MSGBUF_TX_PREFIX_LEN, native_len, &rt) == BRCM_OK);
        CHECK(rt.kind == BRCM_TX_FRAME_NATIVE_WIFI);
        CHECK(memcmp(rt.ethernet_header, eth_rx, BRCM_MSGBUF_ETH_HDR_LEN) == 0);
        CHECK(rt.payload_offset == 32U && rt.ethernet_length == sizeof(eth_rx));
        CHECK(memcmp(dot11_rx + rt.payload_offset, payload, sizeof(payload)) == 0);

        /* Zero/NULL BSSID falls back to SA in A2, and sequence wraps modulo 4096 */
        const uint8_t zero_mac[6] = { 0 };
        CHECK(brcm_msgbuf_eth_to_dot11_rx(eth_rx, sizeof(eth_rx), zero_mac, 0x1000U,
                                          dot11_rx, sizeof(dot11_rx), &native_len) == BRCM_OK);
        CHECK(memcmp(dot11_rx + 10U, dst, 6U) == 0);
        CHECK(brcm_get_le16(dot11_rx + 22U) == 0x0000U);

        /* Capacity & short-frame guards */
        CHECK(brcm_msgbuf_eth_to_dot11_rx(eth_rx, sizeof(eth_rx), bssid, 1U,
                                          dot11_rx, sizeof(eth_rx) + 17U, &native_len) == BRCM_ERR_NO_SPACE);
        CHECK(brcm_msgbuf_eth_to_dot11_rx(eth_rx, 13U, bssid, 1U,
                                          dot11_rx, sizeof(dot11_rx), &native_len) == BRCM_ERR_INVALID_ARG);
    }

    /* 3. FlowRing delete-pending / FLOW_RING_DELETE_CMPLT (0x06) safety & no premature slot reuse */
    {
        mock_wlan_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        const size_t dma_bytes = 2U * 1024U * 1024U;
        uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
        hw.tcm_base             = 0x00740000U;
        hw.tcm_size             = 0x00260000U;
        hw.tcm                  = (uint8_t *)calloc(1U, hw.tcm_size);
        CHECK(dma_slab != NULL && hw.tcm != NULL);
        hw.chip_id              = 0x4387U;
        hw.chip_rev             = 5U;
        hw.host_dma             = dma_slab;
        hw.host_iova_base       = 0x0000000001000000ULL;
        hw.host_dma_size        = dma_bytes;
        hw.auto_boot_fw         = true;
        hw.enable_erom          = true;
        hw.erom_base            = 0x1810F000U;
        hw.arm_base             = 0x18007000U;
        hw.pcie2_base           = 0x18005000U;
        hw.sysmem_base          = 0x18008000U;
        hw.sysmem_bank_count    = 19U;
        hw.sysmem_bank_info     = 15U;
        hw.shared_rx_dataoffset = 64U;
        hw.shared_extra_flags   = BRCM_PCIE_SHARED_DMA_INDEX |
                                  BRCM_PCIE_SHARED_DMA_2B_IDX |
                                  BRCM_PCIE_SHARED_HOSTRDY_DB1;
        hw.msgbuf_sim_enabled   = true;
        hw.defer_flowring_delete_cmplt = true;

        size_t ew = 0U;
        hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCA7 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = 0x18007000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
        hw.erom_words[ew++] = 0x18107000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
        hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = (68U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = 0x18005000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
        hw.erom_words[ew++] = 0x18105000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
        hw.erom_words[ew++] = (BRCM_CORE_ID_SYSMEM << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = (1U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = 0x18008000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
        hw.erom_words[ew++] = 0x18108000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
        hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
        hw.erom_count = ew;

        brcm_device_t dev;
        CHECK(brcm_device_init(&dev, 0x14E4U, 0x4433U, 0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
        uint8_t raw_fw[64];
        memset(raw_fw, 0x55, sizeof(raw_fw));
        brcm_put_le32(raw_fw, 0xEA000008U);
        brcm_fw_image_t fw_img;
        CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
        uint8_t nv_blob[128];
        size_t nv_len = 0U;
        CHECK(brcm_nvram_encode("macaddr=92:da:54:63:0e:78\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
        brcm_pcie_shared_info_t shared;
        CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
        CHECK(hw.cfg_intmask_writes >= 1U); /* Legacy PCI cfg 0x94 cleared in download state */

        brcm_dma_pool_t pool;
        CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
        brcm_msgbuf_t mb;
        CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

        uint16_t fid1 = 0U;
        CHECK(brcm_msgbuf_flowring_create(&mb, &pool, 0U, bssid, sta, 0U, 64U, &fid1) == BRCM_OK);
        CHECK(fid1 == BRCM_MSGBUF_FLOWRING_ID_BASE);
        brcm_ctrl_cmplt_kind_t ckind = BRCM_CTRL_CMPLT_NONE;
        CHECK(brcm_msgbuf_ctrl_poll(&mb, &ckind, NULL, NULL, 0U, NULL, 0U, NULL) == BRCM_ERR_RING_EMPTY);
        CHECK(brcm_msgbuf_flowring_is_created(&mb, fid1));
        CHECK(mb.flowring_create_ok == 1U);
        uint64_t slot0_iova = mb.flowrings[0].dma.iova;

        /* Initiate delete while firmware has NOT yet returned FLOW_RING_DELETE_C (0x06) */
        CHECK(brcm_msgbuf_flowring_delete(&mb, fid1) == BRCM_OK);
        CHECK(brcm_msgbuf_flowring_is_delete_pending(&mb, fid1));
        CHECK(!brcm_msgbuf_flowring_is_created(&mb, fid1));
        CHECK(mb.flowrings[0].active); /* Still active until 0x06! */

        /* TX submit to deleting FlowRing MUST fail cleanly (never DMA a dying ring!) */
        uint8_t tx_eth[64];
        memset(tx_eth, 0x42, sizeof(tx_eth));
        CHECK(brcm_msgbuf_tx_submit_nobell(&mb, 0U, 1U, fid1, tx_eth,
                                           hw.host_iova_base + 0x50000ULL,
                                           sizeof(tx_eth)) == BRCM_ERR_NOT_READY);

        /* Creating a new FlowRing BEFORE 0x06 MUST allocate slot 1 (fid1 + 1), NOT reuse slot 0! */
        uint16_t fid2 = 0U;
        CHECK(brcm_msgbuf_flowring_create(&mb, &pool, 0U, bssid, sta, 0U, 64U, &fid2) == BRCM_OK);
        CHECK(fid2 == (uint16_t)(fid1 + 1U));
        CHECK(mb.flowrings[0].delete_pending && mb.flowrings[0].dma.iova == slot0_iova);

        /* Now deliver FLOW_RING_DELETE_C (0x06) for fid1 -> slot 0 clears cleanly */
        uint8_t del_c[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
        memset(del_c, 0, sizeof(del_c));
        del_c[0] = BRCM_MSGTYPE_FLOW_RING_DELETE_C;
        brcm_put_le16(del_c + 8U, 0U);
        brcm_put_le16(del_c + 10U, fid1);
        mock_wlan_push_d2h(&hw, 0U, del_c);
        CHECK(brcm_msgbuf_ctrl_poll(&mb, &ckind, NULL, NULL, 0U, NULL, 0U, NULL) == BRCM_ERR_RING_EMPTY);
        CHECK(!brcm_msgbuf_flowring_is_delete_pending(&mb, fid1));
        CHECK(!mb.flowrings[0].active);
        CHECK(mb.flowring_delete_ok == 1U);
        CHECK(mb.flowring_create_ok == 2U); /* fid2 create completion also processed */

        /* Next create safely reuses slot 0 & its original DMA IOVA */
        uint16_t fid3 = 0U;
        CHECK(brcm_msgbuf_flowring_create(&mb, &pool, 0U, bssid, sta, 0U, 64U, &fid3) == BRCM_OK);
        CHECK(fid3 == fid1 && mb.flowrings[0].dma.iova == slot0_iova);

        free(hw.tcm);
        free(dma_slab);
    }

    /* 4. WPA2 SchoolN WDI_TASK_CONNECT: 11-byte WDI_TLV_CONNECTION_SETTINGS with MFPEnabled=0
     *    and non-zero trailing fields v[6..7] MUST keep mfp=BRCM_MFP_NONE (not force MFP_REQUIRED!) */
    {
        uint8_t auth_wpa2[4], ciph_ccmp[4];
        brcm_put_le32(auth_wpa2, BRCM_WDI_AUTH_RSNA_PSK);
        brcm_put_le32(ciph_ccmp, BRCM_WDI_CIPHER_CCMP);
        /* Real Windows 11 11-byte WDI_TLV_CONNECTION_SETTINGS: MFPEnabled(v[3])=0, non-zero v[6..7] */
        const uint8_t win11_cset_nomfp[11] = { 0, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0 };
        /* Plain WPA2 RSNE with MFPC=0, MFPR=0 (rsn_cap = 0x0000) */
        const uint8_t rsne_nomfp[22] = {
            48, 20, 1, 0,
            0x00, 0x0F, 0xAC, 0x04,
            1, 0, 0x00, 0x0F, 0xAC, 0x04,
            1, 0, 0x00, 0x0F, 0xAC, 0x02,
            0x00, 0x00
        };
        uint8_t inner[160], outer[192];
        size_t ip = 0U;
        ip = test_append_wdi_tlv(inner, sizeof(inner), ip, BRCM_WDI_TLV_SSID, "SchoolN", 7U);
        ip = test_append_wdi_tlv(inner, sizeof(inner), ip, BRCM_WDI_TLV_CONNECTION_SETTINGS,
                                 win11_cset_nomfp, sizeof(win11_cset_nomfp));
        ip = test_append_wdi_tlv(inner, sizeof(inner), ip, BRCM_WDI_TLV_AUTH_ALGO_LIST, auth_wpa2, 4U);
        ip = test_append_wdi_tlv(inner, sizeof(inner), ip, BRCM_WDI_TLV_UNICAST_CIPHER_ALGO_LIST, ciph_ccmp, 4U);
        ip = test_append_wdi_tlv(inner, sizeof(inner), ip, BRCM_WDI_TLV_EXTRA_ASSOC_REQ_IES,
                                 rsne_nomfp, sizeof(rsne_nomfp));
        size_t op = test_append_wdi_tlv(outer, sizeof(outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS,
                                        inner, (uint16_t)ip);
        brcm_connect_params_t conn;
        CHECK(brcm_wdi_parse_connect_req(outer, op, &conn) == BRCM_OK);
        CHECK(conn.wsec == BRCM_WSEC_AES && conn.wpa_auth == BRCM_WPA_AUTH_WPA2_PSK);
        CHECK(conn.mfp == BRCM_MFP_NONE && conn.mfp_from_rsne == BRCM_MFP_NONE);

        /* MFPEnabled=1 before AUTH_ALGO_LIST MUST stay BRCM_MFP_CAPABLE (not clobbered by RSNA_PSK!) */
        const uint8_t win11_cset_mfp[11] = { 0, 1, 0, 1, 0, 0, 1, 1, 0, 0, 0 };
        ip = 0U;
        ip = test_append_wdi_tlv(inner, sizeof(inner), ip, BRCM_WDI_TLV_SSID, "SchoolMFP", 9U);
        ip = test_append_wdi_tlv(inner, sizeof(inner), ip, BRCM_WDI_TLV_CONNECTION_SETTINGS,
                                 win11_cset_mfp, sizeof(win11_cset_mfp));
        ip = test_append_wdi_tlv(inner, sizeof(inner), ip, BRCM_WDI_TLV_AUTH_ALGO_LIST, auth_wpa2, 4U);
        op = test_append_wdi_tlv(outer, sizeof(outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS,
                                 inner, (uint16_t)ip);
        CHECK(brcm_wdi_parse_connect_req(outer, op, &conn) == BRCM_OK);
        CHECK(conn.wsec == BRCM_WSEC_AES && conn.wpa_auth == BRCM_WPA_AUTH_WPA2_PSK);
        CHECK(conn.mfp == BRCM_MFP_CAPABLE);
    }

    /* 5. Static verification of win/apple_wlan_wificx.c & win/AppleWlanBt.inf invariants */
    {
        FILE *wf = fopen("win/apple_wlan_wificx.c", "rb");
        if (wf != NULL) {
            CHECK(fseek(wf, 0, SEEK_END) == 0);
            long fsz = ftell(wf);
            CHECK(fsz > 0 && fsz < 1024L * 1024L);
            rewind(wf);
            char *src = (char *)malloc((size_t)fsz + 1U);
            CHECK(src != NULL);
            size_t rd = fread(src, 1U, (size_t)fsz, wf);
            fclose(wf);
            src[rd] = '\0';

            CHECK(strstr(src, "NetAdapterSetReceiveFilterCapabilities") != NULL);
            CHECK(strstr(src, "NetPacketLayer2TypeIeee80211") != NULL);
            CHECK(strstr(src, "WlanTeardownTxFlowRingSyncPassive") != NULL);
            CHECK(strstr(src, "NetExtensionGetFragmentLogicalAddress") == NULL);
            CHECK(strstr(src, "L\"WlanTxSubmitted\"") != NULL);
            CHECK(strstr(src, "L\"WlanTxCompleted\"") != NULL);
            CHECK(strstr(src, "L\"WlanTxNative80211\"") != NULL);
            CHECK(strstr(src, "L\"WlanTxDropped\"") != NULL);
            CHECK(strstr(src, "L\"WlanRxDelivered\"") != NULL);
            CHECK(strstr(src, "L\"WlanRxNative80211\"") != NULL);
            CHECK(strstr(src, "L\"WlanFlowRingCreateOk\"") != NULL);
            CHECK(strstr(src, "L\"WlanFlowRingDeleteOk\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastConnectWsec\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastConnectWpaAuth\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastConnectMfp\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastConnectSsid\"") != NULL);
            free(src);
        }

        FILE *inff = fopen("win/AppleWlanBt.inf", "rb");
        if (inff != NULL) {
            CHECK(fseek(inff, 0, SEEK_END) == 0);
            long fsz = ftell(inff);
            CHECK(fsz > 0 && fsz < 65536L);
            rewind(inff);
            char *inf = (char *)malloc((size_t)fsz + 1U);
            CHECK(inf != NULL);
            size_t rd = fread(inf, 1U, (size_t)fsz, inff);
            fclose(inff);
            inf[rd] = '\0';
            CHECK(strstr(inf, "12/15/2026,1.0.0.36") != NULL);
            free(inf);
        }
    }

    printf("  [PASS] 1.0.0.20 Native-802.11 TX/RX, FlowRing 0x06 lifecycle, WPA2 MFP & DART/MSI verified.\n");
}

/* ==========================================================================
 * Test 20: AppleBt 1.0.0.19 - BCM4387/4388 Quirks, 128-Slot Evt/ACL Queues,
 *          Command-Reply Flood Protection, Footer ACL (flags==0), D2H Wake,
 *          Lock-Free Poll & Telemetry Verification
 * ========================================================================== */

static void test_bt_10019_quirks_evtq_overflow_footer_acl_and_resilience(void)
{
    printf("[TEST 20] AppleBt 1.0.0.19: BCM4387 quirks, evt_q flood protection, footer ACL & wake...\n");

    const size_t dma_bytes = 2U * 1024U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    CHECK(dma_slab != NULL);

    mock_bt_hw_t bthw;
    memset(&bthw, 0, sizeof(bthw));
    bthw.vendor_id      = BRCM_PCI_VENDOR_ID;
    bthw.device_id      = BRCM_PCI_DEV_BCM4387_BT;
    bthw.subsys_ctrl    = BRCM_BT_SUBSYSTEM_CTRL_BIT19 | 0x1U;
    bthw.host_dma       = dma_slab;
    bthw.host_iova_base = MOCK_IOVA_BASE;
    bthw.host_dma_size  = dma_bytes;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_BT,
                           BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                           &g_mock_bt_ops, &bthw) == BRCM_OK);

    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, MOCK_IOVA_BASE, dma_bytes) == BRCM_OK);

    brcm_bt_config_t cfg = {
        .control_depth      = 32U,
        .control_xfer_depth = 32U,
        .hci_depth          = 128U,
        .acl_depth          = 128U,
        .sco_depth          = 32U,
        .enable_sco         = true
    };
    brcm_bt_pcie_t *bt = (brcm_bt_pcie_t *)calloc(1U, sizeof(*bt));
    CHECK(bt != NULL);
    CHECK(brcm_bt_init(bt, &dev, &pool, &cfg) == BRCM_OK);
    CHECK(brcm_bt_setup_rings(bt, 100U) == BRCM_OK);
    CHECK(bt->rings_ready);
    bt->rti_booted = true;
    bt->state      = BRCM_BT_STATE_READY;

    /* 0. Lock-free pending completion check starts idle (false) */
    CHECK(!brcm_bt_has_pending_completions(bt));

    /* 1. Quirk #1: broken_le_coded on LE_Read_Local_Supported_Features (0x2003) */
    {
        uint8_t cc_feats[14];
        memset(cc_feats, 0, sizeof(cc_feats));
        cc_feats[0] = BRCM_HCI_EVT_CMD_COMPLETE;
        cc_feats[1] = 12U;
        cc_feats[2] = 1U;
        brcm_put_le16(cc_feats + 3U, BRCM_HCI_OP_LE_READ_LOCAL_FEATS);
        cc_feats[5] = 0x00U; /* status = success */
        cc_feats[6] = 0xFFU; /* LE_Features[0] */
        cc_feats[7] = 0x1FU; /* LE_Features[1]: bit 3 (0x08) = LE Coded PHY set */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, cc_feats, sizeof(cc_feats));

        /* Lock-free pending check sees EVENT_HCI_ACL without mutating hardware state */
        CHECK(brcm_bt_has_pending_completions(bt));
        bthw.sleep_ctrl = 0U;

        brcm_hci_event_t evt;
        CHECK(brcm_bt_process_event(bt, &evt) == BRCM_OK);
        CHECK(evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE);
        CHECK(evt.cmd_opcode == BRCM_HCI_OP_LE_READ_LOCAL_FEATS);
        CHECK(evt.status == 0x00U);
        CHECK(evt.params[4] == 0xFFU);
        CHECK(evt.params[5] == 0x17U); /* 0x1F & ~0x08 */
        CHECK(bt->le_coded_stripped == 1U);
        /* Also verify D2H credit return woke BAR0_SLEEP_CONTROL = AWAKE when rti_booted */
        CHECK(bthw.sleep_ctrl == BRCM_BT_SLEEP_AWAKE);

        /* Failed 0x2003 (status != 0) must pass through untouched */
        cc_feats[5] = 0x01U;
        cc_feats[7] = 0x1FU;
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, cc_feats, sizeof(cc_feats));
        CHECK(brcm_bt_process_event(bt, &evt) == BRCM_OK);
        CHECK(evt.status == 0x01U);
        CHECK(evt.params[5] == 0x1FU);
        CHECK(bt->le_coded_stripped == 1U);
    }

    /* 2. Quirk #2: broken_mws_transport_config on Read_Local_Supported_Commands (0x1002) */
    {
        uint8_t cc_cmds[70];
        memset(cc_cmds, 0xFF, sizeof(cc_cmds));
        cc_cmds[0] = BRCM_HCI_EVT_CMD_COMPLETE;
        cc_cmds[1] = 68U;
        cc_cmds[2] = 1U;
        brcm_put_le16(cc_cmds + 3U, BRCM_HCI_OP_READ_LOCAL_CMDS);
        cc_cmds[5] = 0x00U; /* status = success */
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, cc_cmds, sizeof(cc_cmds));

        brcm_hci_event_t evt;
        CHECK(brcm_bt_process_event(bt, &evt) == BRCM_OK);
        CHECK(evt.cmd_opcode == BRCM_HCI_OP_READ_LOCAL_CMDS);
        CHECK(evt.params[34] == 0xF7U); /* octet 30 bit 3 (0x08) cleared */
        CHECK(evt.params[33] == 0xFFU && evt.params[35] == 0xFFU);
        CHECK(bt->mws_cmd_stripped == 1U);
    }

    /* 3. Quirk #3: broken_le_ext_adv_report_phy on LE Meta (0x3E) subevent 0x0D */
    {
        /* Build 2 extended advertising reports (data_len = 4 and 2) with reserved PHY bits 5..7 set */
        uint8_t ext_adv[2U + 2U + (24U + 4U) + (24U + 2U)];
        memset(ext_adv, 0, sizeof(ext_adv));
        ext_adv[0] = BRCM_HCI_EVT_LE_META;
        ext_adv[1] = (uint8_t)(sizeof(ext_adv) - 2U);
        ext_adv[2] = BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT;
        ext_adv[3] = 2U; /* num_reports = 2 */

        /* Report 0 at raw offset 4 (params offset 2) */
        ext_adv[4U + 9U]  = 0xE1U; /* Primary_PHY = 0x01 | reserved 0xE0 */
        ext_adv[4U + 10U] = 0x82U; /* Secondary_PHY = 0x02 | reserved 0x80 */
        ext_adv[4U + 23U] = 4U;    /* data_len = 4 */

        /* Report 1 at raw offset 4 + 28 = 32 (params offset 30) */
        ext_adv[32U + 9U]  = 0x41U; /* Primary_PHY = 0x01 | reserved 0x40 */
        ext_adv[32U + 10U] = 0x00U; /* Secondary_PHY = 0x00 */
        ext_adv[32U + 23U] = 2U;    /* data_len = 2 */

        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, ext_adv, sizeof(ext_adv));

        brcm_hci_event_t evt;
        CHECK(brcm_bt_process_event(bt, &evt) == BRCM_OK);
        CHECK(evt.event_code == BRCM_HCI_EVT_LE_META);
        CHECK(evt.params[0] == BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT);
        CHECK(evt.params[2U + 9U] == 0x01U);
        CHECK(evt.params[2U + 10U] == 0x02U);
        CHECK(evt.params[30U + 9U] == 0x01U);
        CHECK(evt.params[30U + 10U] == 0x00U);
        CHECK(bt->le_ext_adv_fixups == 2U);

        /* Truncated malformed LE Extended Adv Report must bounds-stop safely */
        brcm_hci_event_t trunc_evt;
        memset(&trunc_evt, 0, sizeof(trunc_evt));
        trunc_evt.event_code = BRCM_HCI_EVT_LE_META;
        trunc_evt.param_len  = 20U; /* < 2 + 24 */
        trunc_evt.params[0]  = BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT;
        trunc_evt.params[1]  = 3U;
        brcm_bt_apply_event_quirks(bt, &trunc_evt);
        CHECK(bt->le_ext_adv_fixups == 2U);
    }

    /* 4. 128-slot evt_q overflow flood protection:
     *    1 early Command Complete + 145 LE Adv Reports + arriving Command Complete & Command Status
     *    must evict ONLY refreshable adv reports and preserve ALL command replies in FIFO order! */
    {
        uint8_t early_cc[6] = { BRCM_HCI_EVT_CMD_COMPLETE, 4U, 1U, 0x41U, 0x20U, 0x00U };
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, early_cc, sizeof(early_cc));

        uint8_t adv_evt[14];
        memset(adv_evt, 0, sizeof(adv_evt));
        adv_evt[0] = BRCM_HCI_EVT_LE_META;
        adv_evt[1] = 12U;
        adv_evt[2] = BRCM_HCI_LE_SUBEVT_ADV_REPORT;
        adv_evt[3] = 1U;
        for (uint32_t i = 0U; i < 145U; i++) {
            adv_evt[4] = (uint8_t)(i & 0xFFU);
            mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, adv_evt, sizeof(adv_evt));
            if ((i % 32U) == 31U) {
                (void)brcm_bt_poll_completions(bt);
            }
        }

        uint8_t tail_cc[6] = { BRCM_HCI_EVT_CMD_COMPLETE, 4U, 1U, 0x42U, 0x20U, 0x00U };
        uint8_t tail_cs[6] = { BRCM_HCI_EVT_CMD_STATUS, 4U, 0x00U, 1U, 0x01U, 0x04U };
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, tail_cc, sizeof(tail_cc));
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, tail_cs, sizeof(tail_cs));

        (void)brcm_bt_poll_completions(bt);
        CHECK(bt->evt_q_count == BRCM_BT_EVT_Q_DEPTH);
        CHECK(bt->evt_evictions == (1U + 145U + 2U) - BRCM_BT_EVT_Q_DEPTH);
        CHECK(bt->evt_drops == 0U);

        /* Drain all 128 events: early_cc MUST be first, tail_cc and tail_cs MUST be last two! */
        uint32_t seen_early_cc = 0U, seen_tail_cc = 0U, seen_tail_cs = 0U;
        uint32_t total_drained = 0U;
        brcm_hci_event_t evt;
        while (brcm_bt_process_event(bt, &evt) == BRCM_OK) {
            if (total_drained == 0U) {
                CHECK(evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE && evt.cmd_opcode == 0x2041U);
                seen_early_cc++;
            } else if (total_drained == BRCM_BT_EVT_Q_DEPTH - 2U) {
                CHECK(evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE && evt.cmd_opcode == 0x2042U);
                seen_tail_cc++;
            } else if (total_drained == BRCM_BT_EVT_Q_DEPTH - 1U) {
                CHECK(evt.event_code == BRCM_HCI_EVT_CMD_STATUS && evt.cmd_opcode == 0x0401U);
                seen_tail_cs++;
            }
            total_drained++;
        }
        CHECK(total_drained == BRCM_BT_EVT_Q_DEPTH);
        CHECK(seen_early_cc == 1U && seen_tail_cc == 1U && seen_tail_cs == 1U);
    }

    /* 5. Footer-delivered small ACL (flags == 0x00, msg_id != 0xFFFF):
     *    Poison mapped_dma[0] with 0xAA and push a 20-byte L2CAP Info Response in the
     *    completion footer with flags == 0x00 -> MUST decode from footer, NOT mapped_dma! */
    {
        brcm_bt_xfer_ring_t *acl_d2h = &bt->xfer_rings[BRCM_BT_XFER_RING_ACL_D2H];
        CHECK(acl_d2h->mapped_dma.vaddr != NULL);
        memset(acl_d2h->mapped_dma.vaddr, 0xAA, acl_d2h->mapped_payload_size);

        uint8_t l2cap_acl[20];
        brcm_put_le16(l2cap_acl + 0U, 0x200BU); /* handle=0x000B, PB=2 */
        brcm_put_le16(l2cap_acl + 2U, 16U);     /* 16-byte ACL payload */
        for (uint16_t b = 0U; b < 16U; b++) {
            l2cap_acl[4U + b] = (uint8_t)(0x30U + b);
        }

        uint16_t valid_msg_id = (uint16_t)(((uint16_t)acl_d2h->generation << 8) | 0x00U);
        mock_bt_push_comp(&bthw, BRCM_BT_COMP_RING_EVENT_HCI_ACL,
                          BRCM_BT_XFER_RING_ACL_D2H, valid_msg_id,
                          0x00U /* flags==0: PAYLOAD_MAPPED CLEAR -> footer! */,
                          l2cap_acl, (uint32_t)sizeof(l2cap_acl));

        uint16_t rx_hf = 0U, rx_len = 0U;
        uint8_t rx_buf[64];
        CHECK(brcm_bt_acl_rx(bt, &rx_hf, rx_buf, (uint16_t)sizeof(rx_buf), &rx_len) == BRCM_OK);
        CHECK(rx_hf == 0x200BU && rx_len == 16U);
        CHECK(memcmp(rx_buf, l2cap_acl + 4U, 16U) == 0);

        /* Also verify large 512-byte mapped ACL (flags == BRCM_BT_COMP_FLAG_MAPPED) works */
        uint8_t big_acl[516];
        brcm_put_le16(big_acl + 0U, 0x200CU);
        brcm_put_le16(big_acl + 2U, 512U);
        for (uint16_t b = 0U; b < 512U; b++) {
            big_acl[4U + b] = (uint8_t)((b * 7U + 3U) & 0xFFU);
        }
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_ACL_D2H, big_acl, (uint16_t)sizeof(big_acl));

        uint8_t big_rx[520];
        rx_hf = 0U;
        rx_len = 0U;
        CHECK(brcm_bt_acl_rx(bt, &rx_hf, big_rx, (uint16_t)sizeof(big_rx), &rx_len) == BRCM_OK);
        CHECK(rx_hf == 0x200CU && rx_len == 512U);
        CHECK(memcmp(big_rx, big_acl + 4U, 512U) == 0);

        /* MAPPED completion with wrong generation must fail closed (dropped, not read from footer) */
        uint16_t bad_gen_id = (uint16_t)(((uint16_t)(acl_d2h->generation + 1U) << 8) | 0x00U);
        mock_bt_push_comp(&bthw, BRCM_BT_COMP_RING_EVENT_HCI_ACL,
                          BRCM_BT_XFER_RING_ACL_D2H, bad_gen_id,
                          (uint8_t)BRCM_BT_COMP_FLAG_MAPPED,
                          l2cap_acl, (uint32_t)sizeof(l2cap_acl));
        CHECK(brcm_bt_acl_rx(bt, &rx_hf, rx_buf, (uint16_t)sizeof(rx_buf), &rx_len) == BRCM_ERR_RING_EMPTY);
    }

    /* 6. Source & INF hygiene checks for AppleBt 1.0.0.19 */
    {
        FILE *btf = fopen("win/apple_bt_pcie.c", "rb");
        if (btf != NULL) {
            CHECK(fseek(btf, 0, SEEK_END) == 0);
            long fsz = ftell(btf);
            CHECK(fsz > 0 && fsz < 1024L * 1024L);
            rewind(btf);
            char *src = (char *)malloc((size_t)fsz + 1U);
            CHECK(src != NULL);
            size_t rd = fread(src, 1U, (size_t)fsz, btf);
            fclose(btf);
            src[rd] = '\0';
            CHECK(strstr(src, "brcm_bt_has_pending_completions") != NULL);
            CHECK(strstr(src, "L\"DiagBthxReadAcl\"") != NULL);
            CHECK(strstr(src, "L\"DiagEvtDrops\"") != NULL);
            CHECK(strstr(src, "L\"DiagAclDrops\"") != NULL);
            CHECK(strstr(src, "L\"DiagLastWriteOpcode\"") != NULL);
            CHECK(strstr(src, "L\"DiagLastCompletedOpcode\"") != NULL);
            CHECK(strstr(src, "L\"DiagLeCodedStripped\"") != NULL);
            CHECK(strstr(src, "L\"DiagLeExtAdvFixups\"") != NULL);
            CHECK(strstr(src, "brcm_bt_msi_ack") == NULL); /* ISR no longer mutates ring at DIRQL */
            free(src);
        }

        FILE *inff = fopen("win_bt/AppleBt.inf", "rb");
        if (inff != NULL) {
            CHECK(fseek(inff, 0, SEEK_END) == 0);
            long fsz = ftell(inff);
            CHECK(fsz > 0 && fsz < 65536L);
            rewind(inff);
            char *inf = (char *)malloc((size_t)fsz + 1U);
            CHECK(inf != NULL);
            size_t rd = fread(inf, 1U, (size_t)fsz, inff);
            fclose(inff);
            inf[rd] = '\0';
            CHECK(strstr(inf, "12/15/2026,1.0.0.25") != NULL);
            free(inf);
        }
    }

    free(bt);
    free(dma_slab);
    printf("  [PASS] AppleBt 1.0.0.19 quirks, 128-slot flood protection, footer ACL & wake verified.\n");
}

/* ==========================================================================
 * Test 21: AppleWlanBt 1.0.0.21 - BCM4378/4387/4388 wlc_sup NULL-Check Quirk
 *          Patch (Aligned & 2B-Unaligned), Live Trap Detection, Recovery Rate
 *          Limiter, 2048B Wraparound Console & Last-IOCTL Diagnostics
 * ========================================================================== */

static void test_wcc_10021_fw_sup_quirk_trap_detect_recovery_and_console(void)
{
    printf("[TEST 21] 1.0.0.21: wlc_sup NULL quirk patch, trap detect, recovery limiter & 2KB console...\n");

    const brcm_chip_profile_t *p4387 =
        brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN);
    CHECK(p4387 != NULL);

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);
    CHECK(dma_slab != NULL);

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 5U;
    hw.tcm_base           = p4387->tcm_base;
    hw.tcm_size           = p4387->tcm_size;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = MOCK_IOVA_BASE;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.msgbuf_sim_enabled = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);

    /* Exact 38-byte wlc_sup_is_eapol_timer_running from real Apple BCM4387 hokkaido.bin @ 0xB487C */
    static const uint8_t kHokkaidoOrig[38] = {
        0x03U, 0x68U, 0x00U, 0xB9U, 0xFFU, 0xDEU, 0xD3U, 0xF8U,
        0xF8U, 0x33U, 0xD0U, 0xF8U, 0x00U, 0x23U, 0xDBU, 0x69U,
        0x19U, 0x0FU, 0x23U, 0xF0U, 0x70U, 0x43U, 0x52U, 0xF8U,
        0x21U, 0x20U, 0xD3U, 0x58U, 0x18U, 0x6BU, 0x00U, 0x30U,
        0x18U, 0xBFU, 0x01U, 0x20U, 0x70U, 0x47U
    };
    static const uint8_t kHokkaidoExpected[38] = {
        0x03U, 0x68U, 0xD3U, 0xF8U, 0xF8U, 0x33U, 0xD0U, 0xF8U,
        0x00U, 0x23U, 0x00U, 0x20U, 0x53U, 0xB1U, 0xDBU, 0x69U,
        0x19U, 0x0FU, 0x23U, 0xF0U, 0x70U, 0x43U, 0x52U, 0xF8U,
        0x21U, 0x20U, 0xD3U, 0x58U, 0x13U, 0xB1U, 0x1BU, 0x6BU,
        0x03U, 0xB1U, 0x01U, 0x20U, 0x70U, 0x47U
    };

    /* 1. 4-byte-aligned BCM4387 hokkaido quirk patch via full brcm_fw_stage_and_boot */
    uint8_t raw_fw[256];
    memset(raw_fw, 0xAA, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000010U);
    raw_fw[0x3FU] = 0x5AU;
    memcpy(raw_fw + 0x40U, kHokkaidoOrig, sizeof(kHokkaidoOrig));
    raw_fw[0x40U + 38U] = 0xA5U;
    raw_fw[0x40U + 39U] = 0x3CU;

    const char *nv_txt = "macaddr=a4:83:e7:21:00:21\nccode=US\n";
    uint8_t nv_scratch[256];
    brcm_fw_bundle_t bundle;
    memset(&bundle, 0, sizeof(bundle));
    bundle.fw_data           = raw_fw;
    bundle.fw_len            = sizeof(raw_fw);
    bundle.nvram_txt         = nv_txt;
    bundle.nvram_txt_len     = strlen(nv_txt);
    bundle.nvram_scratch     = nv_scratch;
    bundle.nvram_scratch_cap = sizeof(nv_scratch);

    brcm_pcie_shared_info_t shared;
    brcm_fw_boot_diag_t diag;
    CHECK(brcm_fw_stage_and_boot(&dev, &bundle, 50U, &shared, &diag) == BRCM_OK);
    CHECK(shared.quirk_patches == BRCM_FW_QUIRK_SUP_NULL_CHECK);
    CHECK(diag.quirk_patches == BRCM_FW_QUIRK_SUP_NULL_CHECK);

    /* Verify patched 38 bytes in BAR2 TCM + untouched neighbors */
    CHECK(hw.tcm[0x3FU] == 0x5AU);
    CHECK(memcmp(hw.tcm + 0x40U, kHokkaidoExpected, sizeof(kHokkaidoExpected)) == 0);
    CHECK(hw.tcm[0x40U + 38U] == 0xA5U && hw.tcm[0x40U + 39U] == 0x3CU);

    /* 2. 2-byte-aligned (non-4B-aligned) BCM4378B3 kyushu variant (idsup=0x3464, cubby=0x2304) */
    {
        uint8_t kyushu_fw[256];
        memset(kyushu_fw, 0xCC, sizeof(kyushu_fw));
        brcm_put_le32(kyushu_fw, 0xEA000010U);
        uint8_t kyushu_orig[38];
        memcpy(kyushu_orig, kHokkaidoOrig, sizeof(kyushu_orig));
        kyushu_orig[8]  = 0x64U; kyushu_orig[9]  = 0x34U; /* ldr.w r3, [r3, #0x464] */
        kyushu_orig[12] = 0x04U; kyushu_orig[13] = 0x23U; /* ldr.w r2, [r0, #0x304] */

        uint8_t kyushu_exp[38];
        memcpy(kyushu_exp, kHokkaidoExpected, sizeof(kyushu_exp));
        kyushu_exp[4] = 0x64U; kyushu_exp[5] = 0x34U;
        kyushu_exp[8] = 0x04U; kyushu_exp[9] = 0x23U;

        const size_t unaligned_off = 0x42U; /* 2-byte aligned, NOT 4-byte aligned! */
        kyushu_fw[0x40U] = 0x11U;
        kyushu_fw[0x41U] = 0x22U;
        memcpy(kyushu_fw + unaligned_off, kyushu_orig, sizeof(kyushu_orig));
        kyushu_fw[unaligned_off + 38U] = 0x33U;
        kyushu_fw[unaligned_off + 39U] = 0x44U;

        memcpy(hw.tcm + 0x1000U, kyushu_fw, sizeof(kyushu_fw));
        uint32_t q = brcm_fw_apply_quirk_patches(&dev, dev.tcm_base + 0x1000U,
                                                 kyushu_fw, sizeof(kyushu_fw));
        CHECK(q == BRCM_FW_QUIRK_SUP_NULL_CHECK);
        CHECK(hw.tcm[0x1040U] == 0x11U && hw.tcm[0x1041U] == 0x22U);
        CHECK(memcmp(hw.tcm + 0x1000U + unaligned_off, kyushu_exp, sizeof(kyushu_exp)) == 0);
        CHECK(hw.tcm[0x1000U + unaligned_off + 38U] == 0x33U);
        CHECK(hw.tcm[0x1000U + unaligned_off + 39U] == 0x44U);
    }

    /* 3. Negative safety: non-matching FW and duplicate-match FW must NOT be patched */
    {
        uint8_t plain_fw[128];
        memset(plain_fw, 0x77, sizeof(plain_fw));
        brcm_put_le32(plain_fw, 0xEA000010U);
        memcpy(hw.tcm + 0x2000U, plain_fw, sizeof(plain_fw));
        CHECK(brcm_fw_apply_quirk_patches(&dev, dev.tcm_base + 0x2000U,
                                          plain_fw, sizeof(plain_fw)) == 0U);
        CHECK(memcmp(hw.tcm + 0x2000U, plain_fw, sizeof(plain_fw)) == 0);

        uint8_t dup_fw[256];
        memset(dup_fw, 0x99, sizeof(dup_fw));
        memcpy(dup_fw + 0x20U, kHokkaidoOrig, sizeof(kHokkaidoOrig));
        memcpy(dup_fw + 0x80U, kHokkaidoOrig, sizeof(kHokkaidoOrig));
        memcpy(hw.tcm + 0x2200U, dup_fw, sizeof(dup_fw));
        CHECK(brcm_fw_apply_quirk_patches(&dev, dev.tcm_base + 0x2200U,
                                          dup_fw, sizeof(dup_fw)) == 0U);
        CHECK(memcmp(hw.tcm + 0x2200U, dup_fw, sizeof(dup_fw)) == 0);
    }

    /* 4. Live brcm_msgbuf_check_fw_trap() detection + PCIe link-down immunity */
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, MOCK_IOVA_BASE, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    uint32_t sh_rel = shared.tcm_addr - hw.tcm_base;
    uint32_t d2h_mb_rel = shared.d2h_mb_data_ptr - hw.tcm_base;
    brcm_fw_trap_info_t tinfo;

    /* Healthy firmware */
    CHECK(!brcm_msgbuf_check_fw_trap(&mb, &tinfo));
    CHECK(!tinfo.trapped);

    /* Case A: BRCM_PCIE_SHARED_TRAP (0x40) + trap_addr */
    uint32_t orig_flags = brcm_get_le32(hw.tcm + sh_rel + 0U);
    brcm_put_le32(hw.tcm + sh_rel + 0U, orig_flags | BRCM_PCIE_SHARED_TRAP);
    brcm_put_le32(hw.tcm + sh_rel + 4U, 0x0075DDA0U);
    CHECK(brcm_msgbuf_check_fw_trap(&mb, &tinfo));
    CHECK(tinfo.trapped && (tinfo.shared_flags & BRCM_PCIE_SHARED_TRAP) != 0U);
    CHECK(tinfo.trap_addr == 0x0075DDA0U);

    /* Case B: BRCM_PCIE_SHARED_ASSERT (0x20) + assert_line */
    brcm_put_le32(hw.tcm + sh_rel + 0U, orig_flags | BRCM_PCIE_SHARED_ASSERT);
    brcm_put_le32(hw.tcm + sh_rel + 4U, 0U);
    brcm_put_le32(hw.tcm + sh_rel + 16U, 4242U);
    CHECK(brcm_msgbuf_check_fw_trap(&mb, &tinfo));
    CHECK(tinfo.trapped && tinfo.assert_line == 4242U);

    /* Case C: BRCM_D2H_DEV_FWHALT (0x10000000) in d2h_mb_data_ptr */
    brcm_put_le32(hw.tcm + sh_rel + 0U, orig_flags);
    brcm_put_le32(hw.tcm + sh_rel + 16U, 0U);
    brcm_put_le32(hw.tcm + d2h_mb_rel, BRCM_D2H_DEV_FWHALT);
    CHECK(brcm_msgbuf_check_fw_trap(&mb, &tinfo));
    CHECK(tinfo.trapped && tinfo.d2h_mb_data == BRCM_D2H_DEV_FWHALT);
    brcm_put_le32(hw.tcm + d2h_mb_rel, 0U);
    CHECK(!brcm_msgbuf_check_fw_trap(&mb, &tinfo));

    /* Case D: PCIe link-down (0xFFFFFFFF BAR2 reads) must NOT falsely trigger trap */
    hw.link_down = true;
    CHECK(!brcm_msgbuf_check_fw_trap(&mb, &tinfo));
    CHECK(!tinfo.trapped);
    hw.link_down = false;

    /* 5. Freestanding trap-recovery rate limiter (cooldown + sliding 5-per-5min window) */
    {
        brcm_fw_trap_recovery_t rec;
        brcm_fw_trap_recovery_init(&rec);
        CHECK(brcm_fw_trap_recovery_allow(&rec, 10000ULL));
        CHECK(rec.total_traps == 1U && rec.total_recoveries == 1U && rec.throttled_count == 0U);

        /* Inside 5000ms cooldown -> denied */
        CHECK(!brcm_fw_trap_recovery_allow(&rec, 12000ULL));
        CHECK(rec.throttled_count == 1U);

        /* Clock regression -> denied */
        CHECK(!brcm_fw_trap_recovery_allow(&rec, 5000ULL));
        CHECK(rec.throttled_count == 2U);

        /* Recoveries #2..#5 spaced 10s apart -> allowed */
        CHECK(brcm_fw_trap_recovery_allow(&rec, 20000ULL));
        CHECK(brcm_fw_trap_recovery_allow(&rec, 30000ULL));
        CHECK(brcm_fw_trap_recovery_allow(&rec, 40000ULL));
        CHECK(brcm_fw_trap_recovery_allow(&rec, 50000ULL));
        CHECK(rec.window_count == BRCM_FW_TRAP_RECOVERY_MAX_IN_WINDOW);
        CHECK(rec.total_recoveries == 5U);

        /* 6th recovery within 300000ms window -> denied */
        CHECK(!brcm_fw_trap_recovery_allow(&rec, 60000ULL));
        CHECK(rec.throttled_count == 3U);

        /* After 300000ms window expires -> window resets and recovery allowed again */
        CHECK(brcm_fw_trap_recovery_allow(&rec, 320000ULL));
        CHECK(rec.window_count == 1U && rec.total_recoveries == 6U);
    }

    /* 6. 2048-byte circular wraparound console capture + last_ioctl_cmd/iovar tracking */
    {
        const uint32_t con_struct_rel = 0x3000U;
        const uint32_t con_buf_rel    = 0x4000U;
        const uint32_t con_buf_size   = 4096U;
        mb.shared.console_addr = hw.tcm_base + con_struct_rel;

        /* Build a ~1650-byte crash dump wrapping around the 4096B ring buffer */
        char dump[2400];
        int dn = snprintf(dump, sizeof(dump),
                          "000141.833 TRAP 4(75dda0): pc 007f4898, lr 007b2975, sp 0075ddf0\n"
                          "000141.833 r0=007a1000 r1=00000000 r2=007b0000 r3=00000000\n");
        CHECK(dn > 0 && dn < (int)sizeof(dump));
        for (int f = 0; f < 28; f++) {
            int added = snprintf(dump + dn, sizeof(dump) - (size_t)dn,
                                 "000141.835 sp+%03x %08x frame_%02d_diag_padding_line\n",
                                 f * 4, 0x007c8513U + (uint32_t)f, f);
            CHECK(added > 0 && (size_t)(dn + added) < sizeof(dump));
            dn += added;
        }
        {
            int added = snprintf(dump + dn, sizeof(dump) - (size_t)dn,
                                 "000141.836 initing the fatal buf block: 75dda0(795548)\n");
            CHECK(added > 0 && (size_t)(dn + added) < sizeof(dump));
            dn += added;
        }
        CHECK(dn > 1400 && dn < 2000);

        /* Fill ring with old filler, then write dump wrapped across boundary (start=3000) */
        memset(hw.tcm + con_buf_rel, 'X', con_buf_size);
        uint32_t pos = 3000U;
        for (int i = 0; i < dn; i++) {
            hw.tcm[con_buf_rel + pos] = (uint8_t)dump[i];
            pos = (pos + 1U) % con_buf_size;
        }
        brcm_put_le32(hw.tcm + con_struct_rel + 8U,  hw.tcm_base + con_buf_rel);
        brcm_put_le32(hw.tcm + con_struct_rel + 12U, con_buf_size);
        brcm_put_le32(hw.tcm + con_struct_rel + 16U, pos);

        char con2k[2048];
        size_t got = brcm_msgbuf_read_console(&mb, con2k, sizeof(con2k));
        CHECK(got >= (size_t)dn && got < sizeof(con2k));
        CHECK(strstr(con2k, "TRAP 4(75dda0): pc 007f4898") != NULL);
        CHECK(strstr(con2k, "initing the fatal buf block: 75dda0(795548)") != NULL);

        /* Verify last_ioctl_cmd / last_ioctl_iovar tracking */
        uint16_t tid = 0U;
        CHECK(brcm_msgbuf_iovar_set_u32(&mb, 0U, "sup_wpa", 0U, &tid) == BRCM_OK);
        CHECK(mb.last_ioctl_cmd == BRCM_WLC_SET_VAR);
        CHECK(strcmp(mb.last_ioctl_iovar, "sup_wpa") == 0);
        brcm_ioctl_result_t ires;
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_cmd_set_wsec(&mb, 0U, BRCM_WSEC_AES, &tid) == BRCM_OK);
        CHECK(mb.last_ioctl_cmd == BRCM_WLC_SET_WSEC);
        CHECK(mb.last_ioctl_iovar[0] == '\0');
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    }

    /* 7. Static source & INF verification for AppleWlanBt 1.0.0.21 */
    {
        FILE *wf = fopen("win/apple_wlan_wificx.c", "rb");
        if (wf != NULL) {
            CHECK(fseek(wf, 0, SEEK_END) == 0);
            long fsz = ftell(wf);
            CHECK(fsz > 0 && fsz < 1024L * 1024L);
            rewind(wf);
            char *src = (char *)malloc((size_t)fsz + 1U);
            CHECK(src != NULL);
            size_t rd = fread(src, 1U, (size_t)fsz, wf);
            fclose(wf);
            src[rd] = '\0';

            CHECK(strstr(src, "APPLE_WLAN_FW_CONSOLE_BYTES") != NULL);
            CHECK(strstr(src, "WlanRecoverFromFwTrapPassive") != NULL);
            CHECK(strstr(src, "brcm_msgbuf_check_fw_trap") != NULL);
            CHECK(strstr(src, "brcm_fw_trap_recovery_allow") != NULL);
            CHECK(strstr(src, "L\"WlanLastTrapConsole\"") != NULL);
            CHECK(strstr(src, "L\"WlanFwTrapCount\"") != NULL);
            CHECK(strstr(src, "L\"WlanFwRecoveryCount\"") != NULL);
            CHECK(strstr(src, "L\"WlanFwTrapAddr\"") != NULL);
            CHECK(strstr(src, "L\"WlanFwTrapFlags\"") != NULL);
            CHECK(strstr(src, "L\"WlanFwQuirkPatches\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastConnectStepName\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastIoctlCmd\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastIoctlIovar\"") != NULL);
            CHECK(strstr(src, "L\"WlanConnectWpaIeLen\"") != NULL);
            free(src);
        }

        FILE *inff = fopen("win/AppleWlanBt.inf", "rb");
        if (inff != NULL) {
            CHECK(fseek(inff, 0, SEEK_END) == 0);
            long fsz = ftell(inff);
            CHECK(fsz > 0 && fsz < 65536L);
            rewind(inff);
            char *inf = (char *)malloc((size_t)fsz + 1U);
            CHECK(inf != NULL);
            size_t rd = fread(inf, 1U, (size_t)fsz, inff);
            fclose(inff);
            inf[rd] = '\0';
            CHECK(strstr(inf, "12/15/2026,1.0.0.36") != NULL);
            free(inf);
        }
    }

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] 1.0.0.21 wlc_sup quirk patch, trap detect, recovery limiter & 2KB console verified.\n");
}

/* ==========================================================================
 * Test 22: AppleWlanBt 1.0.0.22 - WPA2 4-Way Handshake (EAPOL 0x888E),
 *          Real assoc_info/assoc_req_ies/assoc_resp_ies, Early M1 Deferral,
 *          Negotiated MFP/BIP Accuracy, TKIP MIC & Telemetry Verification
 * ========================================================================== */

static bool test_find_wdi_tlv(const uint8_t *buf, size_t len, uint16_t want_type,
                              const uint8_t **out_val, uint16_t *out_len)
{
    size_t pos = 0U;
    while (pos + 4U <= len) {
        uint16_t t = brcm_get_le16(buf + pos);
        uint16_t l = brcm_get_le16(buf + pos + 2U);
        pos += 4U;
        if ((size_t)l > (len - pos)) {
            return false;
        }
        if (t == want_type) {
            if (out_val != NULL) { *out_val = buf + pos; }
            if (out_len != NULL) { *out_len = l; }
            return true;
        }
        pos += (size_t)l;
    }
    return false;
}

static void test_wcc_10022_wpa2_eapol_assoc_ies_deferral_and_keys(void)
{
    printf("[TEST 22] 1.0.0.22: WPA2 EAPOL 4-way, real assoc_*_ies, M1 deferral, MFP/BIP & TKIP MIC...\n");

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 7U;
    hw.tcm_base           = 0x00740000U;
    hw.tcm_size           = 0x00260000U;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = MOCK_IOVA_BASE;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.msgbuf_sim_enabled = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("macaddr=56:b3:9f:e8:62:54\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    const uint8_t *req_slot0 = (const uint8_t *)mb.ioctl_req_dma.vaddr;
    const uint8_t *h2d_ctrl  = (const uint8_t *)mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].dma.vaddr;
    uint16_t tid = 0U;
    brcm_ioctl_result_t ires;

    /* 1. event_msgs enables BRCM_EV_ASSOC_REQ_IE (87) & BRCM_EV_ASSOC_RESP_IE (88) */
    CHECK(brcm_msgbuf_enable_events(&mb, 0U, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "event_msgs") == 0);
    CHECK((req_slot0[11U + (BRCM_EV_ASSOC_REQ_IE / 8U)] & (1U << (BRCM_EV_ASSOC_REQ_IE % 8U))) != 0U);
    CHECK((req_slot0[11U + (BRCM_EV_ASSOC_RESP_IE / 8U)] & (1U << (BRCM_EV_ASSOC_RESP_IE % 8U))) != 0U);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.trans_id == tid);

    /* 2. Large WLC_GET_VAR (> 64B, e.g. 512B/1024B for assoc_req_ies) works without stack bloat */
    CHECK(brcm_msgbuf_iovar_get(&mb, 0U, "assoc_req_ies", 1024U, &tid) == BRCM_OK);
    {
        uint16_t idx = (uint16_t)((mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].w_ptr +
                                   mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].depth - 1U) %
                                  mb.rings[BRCM_RING_H2D_CTRL_SUBMIT].depth);
        const uint8_t *it = h2d_ctrl + ((size_t)idx * BRCM_RING_ITEM_H2D_CTRL);
        CHECK(brcm_get_le32(it + 8U) == BRCM_WLC_GET_VAR);
        CHECK(brcm_get_le16(it + 14U) == 1024U);
        CHECK(brcm_get_le16(it + 16U) == 1024U);
        CHECK(strcmp((const char *)req_slot0, "assoc_req_ies") == 0);
        CHECK(req_slot0[14] == 0U && req_slot0[1023] == 0U);
    }
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK && ires.trans_id == tid);
    CHECK(brcm_msgbuf_iovar_get(&mb, 0U, "assoc_req_ies", BRCM_MSGBUF_MAX_IOCTL_BYTES + 1U, &tid) == BRCM_ERR_INVALID_ARG);

    /* 3. assoc_info parsing & IE chain trimming (handles +4/+6 wl_assoc_info padding & truncation) */
    {
        uint8_t raw_info[28];
        memset(raw_info, 0, sizeof(raw_info));
        brcm_put_le32(raw_info + 0U, 31U);     /* req_len (e.g. 27B IEs + 4B fixed hdr) */
        brcm_put_le32(raw_info + 4U, 16U);     /* resp_len (10B IEs + 6B fixed hdr) */
        brcm_put_le32(raw_info + 8U, 0U);      /* flags = Assoc */
        brcm_put_le16(raw_info + 12U, 0x1431U); /* req_cap */
        brcm_put_le16(raw_info + 14U, 0x0014U); /* req_listen */
        brcm_put_le16(raw_info + 22U, 0x1511U); /* resp_cap */
        brcm_put_le16(raw_info + 24U, 0x0000U); /* resp_status */
        brcm_put_le16(raw_info + 26U, 0xC007U); /* resp_aid */

        brcm_assoc_info_t info;
        CHECK(brcm_msgbuf_parse_assoc_info(raw_info, sizeof(raw_info), &info) == BRCM_OK);
        CHECK(info.valid && info.req_raw_len == 31U && info.resp_raw_len == 16U);
        CHECK(info.req_cap == 0x1431U && info.req_listen == 0x0014U);
        CHECK(info.resp_cap == 0x1511U && info.resp_aid == 0xC007U);

        /* AssocReq IEs: SSID("S25", 5B) + RSN(22B, cap=0x000C) = 27B followed by zero padding */
        uint8_t req_buf[64];
        memset(req_buf, 0, sizeof(req_buf));
        req_buf[0] = 0U; req_buf[1] = 3U; req_buf[2] = 'S'; req_buf[3] = '2'; req_buf[4] = '5';
        static const uint8_t kBcmRsnNoMfp[22] = {
            48U, 20U, 0x01U, 0x00U,
            0x00U, 0x0FU, 0xACU, 0x04U,
            0x01U, 0x00U, 0x00U, 0x0FU, 0xACU, 0x04U,
            0x01U, 0x00U, 0x00U, 0x0FU, 0xACU, 0x02U,
            0x0CU, 0x00U /* PTKSA Replay Counter=16, MFPC=0 (exact Broadcom firmware value!) */
        };
        memcpy(req_buf + 5U, kBcmRsnNoMfp, sizeof(kBcmRsnNoMfp));
        CHECK(brcm_msgbuf_trim_assoc_ies(req_buf, sizeof(req_buf), 31U, false) == 27U);
        CHECK(brcm_msgbuf_trim_assoc_ies(req_buf, sizeof(req_buf), 27U, false) == 27U);
        CHECK(brcm_msgbuf_trim_assoc_ies(req_buf, sizeof(req_buf), 64U, false) == 27U);
        /* Truncated final IE must be trimmed cleanly */
        CHECK(brcm_msgbuf_trim_assoc_ies(req_buf, sizeof(req_buf), 20U, false) == 5U);

        /* AssocResp IEs: Supported Rates (10B) followed by zero padding */
        uint8_t resp_buf[32];
        memset(resp_buf, 0, sizeof(resp_buf));
        resp_buf[0] = 1U; resp_buf[1] = 8U;
        resp_buf[2] = 0x82U; resp_buf[3] = 0x84U; resp_buf[4] = 0x8BU; resp_buf[5] = 0x96U;
        resp_buf[6] = 0x24U; resp_buf[7] = 0x30U; resp_buf[8] = 0x48U; resp_buf[9] = 0x6CU;
        CHECK(brcm_msgbuf_trim_assoc_ies(resp_buf, sizeof(resp_buf), 16U, true) == 10U);
        CHECK(brcm_msgbuf_trim_assoc_ies(resp_buf, sizeof(resp_buf), 32U, true) == 10U);
    }

    /* 4. Exact S25 scenario: brcm_wdi_build_assoc_result_with_ies embeds REAL AssocReq/AssocResp IEs
     *    and derives MulticastMgmtCipherAlgorithm strictly from negotiated AssocReq MFP (no false BIP!) */
    {
        const uint8_t s25_bssid[6] = { 0xEEU, 0xF9U, 0xF2U, 0x67U, 0x3AU, 0x40U };
        /* AP Beacon IEs: SSID "S25" + RSN with MFPC=1 (0x0080) */
        const uint8_t s25_beacon_ies[] = {
            0U, 3U, 'S', '2', '5',
            48U, 20U, 0x01U, 0x00U,
            0x00U, 0x0FU, 0xACU, 0x04U,
            0x01U, 0x00U, 0x00U, 0x0FU, 0xACU, 0x04U,
            0x01U, 0x00U, 0x00U, 0x0FU, 0xACU, 0x02U,
            0x80U, 0x00U /* Beacon advertises MFPC=1 */
        };
        /* Real BCM4387 AssocReq IEs with MFPC=0, PTKSA=16 (0x000C) */
        const uint8_t fw_req_ies_nomfp[] = {
            0U, 3U, 'S', '2', '5',
            48U, 20U, 0x01U, 0x00U,
            0x00U, 0x0FU, 0xACU, 0x04U,
            0x01U, 0x00U, 0x00U, 0x0FU, 0xACU, 0x04U,
            0x01U, 0x00U, 0x00U, 0x0FU, 0xACU, 0x02U,
            0x0CU, 0x00U /* Exact over-the-air Broadcom RSNE (MFPC=0) */
        };
        const uint8_t fw_resp_ies[] = {
            1U, 4U, 0x82U, 0x84U, 0x8BU, 0x96U
        };

        brcm_wdi_assoc_ies_t aies;
        memset(&aies, 0, sizeof(aies));
        aies.assoc_req_ies      = fw_req_ies_nomfp;
        aies.assoc_req_ies_len  = sizeof(fw_req_ies_nomfp);
        aies.assoc_resp_ies     = fw_resp_ies;
        aies.assoc_resp_ies_len = sizeof(fw_resp_ies);
        aies.req_cap            = 0x1431U;
        aies.req_listen         = 0x000AU;
        aies.resp_cap           = 0x1511U;
        aies.resp_aid           = 0xC003U;
        aies.negotiated_mfp     = BRCM_MFP_NONE;
        aies.has_negotiated_mfp = true;

        uint8_t out_buf[4096];
        size_t out_len = 0U;
        CHECK(brcm_wdi_build_assoc_result_with_ies(s25_bssid, (const uint8_t *)"S25", 3U,
                                                   s25_beacon_ies, sizeof(s25_beacon_ies),
                                                   100U, 0x1411U, &aies,
                                                   0U, 0U, BRCM_WDI_AUTH_RSNA_PSK,
                                                   BRCM_WDI_CIPHER_CCMP, BRCM_WDI_BAND_ID_5000, 10U,
                                                   out_buf, sizeof(out_buf), &out_len) == BRCM_OK);
        CHECK(brcm_get_le16(out_buf) == BRCM_WDI_TLV_ASSOCIATION_RESULT);
        const uint8_t *inner = out_buf + 4U;
        size_t inner_len = out_len - 4U;

        /* Case A: MulticastMgmtCipherAlgorithm MUST be 0 (NO false BIP!) & ReqFrame MUST match verbatim */
        const uint8_t *v = NULL;
        uint16_t vl = 0U;
        CHECK(test_find_wdi_tlv(inner, inner_len, BRCM_WDI_TLV_ASSOC_RESULT_PARAMETERS, &v, &vl));
        CHECK(vl == 48U);
        CHECK(brcm_get_le32(v + 13U) == BRCM_WDI_CIPHER_CCMP);
        CHECK(brcm_get_le32(v + 17U) == BRCM_WDI_CIPHER_CCMP);
        CHECK(brcm_get_le32(v + 21U) == 0U); /* NO false BIP! */
        CHECK(v[26] == 0U); /* PortAuthorized=0 for WPA2 until 4-way keys */

        CHECK(test_find_wdi_tlv(inner, inner_len, BRCM_WDI_TLV_ASSOC_REQUEST_FRAME, &v, &vl));
        CHECK(vl == (uint16_t)(4U + sizeof(fw_req_ies_nomfp)));
        CHECK(brcm_get_le16(v + 0U) == 0x1431U);
        CHECK(memcmp(v + 4U, fw_req_ies_nomfp, sizeof(fw_req_ies_nomfp)) == 0);

        CHECK(test_find_wdi_tlv(inner, inner_len, BRCM_WDI_TLV_ASSOC_RESPONSE_FRAME, &v, &vl));
        CHECK(vl == (uint16_t)(6U + sizeof(fw_resp_ies)));
        CHECK(brcm_get_le16(v + 0U) == 0x1511U && brcm_get_le16(v + 4U) == 0xC003U);
        CHECK(memcmp(v + 6U, fw_resp_ies, sizeof(fw_resp_ies)) == 0);

        /* Case B: Real AssocReq WITH MFPC=1 (0x008C) + BIP suite + mixed TKIP group cipher */
        const uint8_t fw_req_ies_mfp_tkipgrp[] = {
            0U, 3U, 'S', '2', '5',
            48U, 26U, 0x01U, 0x00U,
            0x00U, 0x0FU, 0xACU, 0x02U, /* Group Data = TKIP */
            0x01U, 0x00U, 0x00U, 0x0FU, 0xACU, 0x04U,
            0x01U, 0x00U, 0x00U, 0x0FU, 0xACU, 0x02U,
            0x8CU, 0x00U,               /* PTKSA=16 + MFPC=1 */
            0x00U, 0x00U,               /* PMKID count = 0 */
            0x00U, 0x0FU, 0xACU, 0x06U  /* BIP-CMAC-128 */
        };
        aies.assoc_req_ies     = fw_req_ies_mfp_tkipgrp;
        aies.assoc_req_ies_len = sizeof(fw_req_ies_mfp_tkipgrp);
        aies.negotiated_mfp    = BRCM_MFP_CAPABLE;
        CHECK(brcm_wdi_build_assoc_result_with_ies(s25_bssid, (const uint8_t *)"S25", 3U,
                                                   s25_beacon_ies, sizeof(s25_beacon_ies),
                                                   100U, 0x1411U, &aies,
                                                   0U, 0U, BRCM_WDI_AUTH_RSNA_PSK,
                                                   BRCM_WDI_CIPHER_CCMP, BRCM_WDI_BAND_ID_5000, 10U,
                                                   out_buf, sizeof(out_buf), &out_len) == BRCM_OK);
        inner = out_buf + 4U;
        inner_len = out_len - 4U;
        CHECK(test_find_wdi_tlv(inner, inner_len, BRCM_WDI_TLV_ASSOC_RESULT_PARAMETERS, &v, &vl));
        CHECK(brcm_get_le32(v + 13U) == BRCM_WDI_CIPHER_CCMP);
        CHECK(brcm_get_le32(v + 17U) == BRCM_WDI_CIPHER_TKIP); /* Mixed group cipher! */
        CHECK(brcm_get_le32(v + 21U) == BRCM_WDI_CIPHER_BIP);  /* Genuine negotiated BIP! */
        CHECK(test_find_wdi_tlv(inner, inner_len, BRCM_WDI_TLV_ASSOC_REQUEST_FRAME, &v, &vl));
        CHECK(vl == (uint16_t)(4U + sizeof(fw_req_ies_mfp_tkipgrp)));
        CHECK(memcmp(v + 4U, fw_req_ies_mfp_tkipgrp, sizeof(fw_req_ies_mfp_tkipgrp)) == 0);

        /* Case C: Fallback (no assoc_req_ies) with negotiated_mfp=0 MUST NOT emit BIP */
        memset(&aies, 0, sizeof(aies));
        aies.negotiated_mfp     = BRCM_MFP_NONE;
        aies.has_negotiated_mfp = true;
        CHECK(brcm_wdi_build_assoc_result_with_ies(s25_bssid, (const uint8_t *)"S25", 3U,
                                                   s25_beacon_ies, sizeof(s25_beacon_ies),
                                                   100U, 0x1411U, &aies,
                                                   0U, 0U, BRCM_WDI_AUTH_RSNA_PSK,
                                                   BRCM_WDI_CIPHER_CCMP, BRCM_WDI_BAND_ID_5000, 10U,
                                                   out_buf, sizeof(out_buf), &out_len) == BRCM_OK);
        inner = out_buf + 4U;
        inner_len = out_len - 4U;
        CHECK(test_find_wdi_tlv(inner, inner_len, BRCM_WDI_TLV_ASSOC_RESULT_PARAMETERS, &v, &vl));
        CHECK(brcm_get_le32(v + 21U) == 0U);
    }

    /* 5. EAPOL (0x888E) Key-Info parser & pre-association RX deferral FIFO (M1/M2/M3/M4) */
    {
        const uint8_t sta_mac[6] = { 0x56U, 0xB3U, 0x9FU, 0xE8U, 0x62U, 0x54U };
        const uint8_t ap_mac[6]  = { 0xEEU, 0xF9U, 0xF2U, 0x67U, 0x3AU, 0x40U };

        uint8_t m1_eth[113];
        memset(m1_eth, 0, sizeof(m1_eth));
        memcpy(m1_eth + 0U, sta_mac, 6U);
        memcpy(m1_eth + 6U, ap_mac, 6U);
        m1_eth[12] = 0x88U; m1_eth[13] = 0x8EU;
        m1_eth[14] = 0x02U; m1_eth[15] = 0x03U; /* EAPOL v2, Type=Key(3) */
        m1_eth[16] = 0x00U; m1_eth[17] = 0x5FU;
        m1_eth[18] = 0x02U;                     /* RSN Key Descriptor */
        m1_eth[19] = 0x00U; m1_eth[20] = 0x8AU; /* M1 Key Info = 0x008A */

        uint16_t ki = 0U;
        CHECK(brcm_eapol_parse_eth_key_info(m1_eth, sizeof(m1_eth), &ki) && ki == 0x008AU);

        uint8_t m3_eth[151];
        memcpy(m3_eth, m1_eth, sizeof(m1_eth));
        m3_eth[19] = 0x13U; m3_eth[20] = 0xCAU; /* M3 Key Info = 0x13CA */
        CHECK(brcm_eapol_parse_eth_key_info(m3_eth, sizeof(m3_eth), &ki) && ki == 0x13CAU);

        /* Non-EAPOL IPv4 frame must return false */
        uint8_t ipv4_eth[32];
        memset(ipv4_eth, 0, sizeof(ipv4_eth));
        ipv4_eth[12] = 0x08U; ipv4_eth[13] = 0x00U;
        CHECK(!brcm_eapol_parse_eth_key_info(ipv4_eth, sizeof(ipv4_eth), &ki) && ki == 0U);

        /* Pre-assoc deferral queue: buffer M1 + M3, test small pop cap, FIFO drain, overflow */
        brcm_eapol_rx_queue_t eq;
        brcm_eapol_rx_queue_init(&eq);
        CHECK(brcm_eapol_rx_queue_push(&eq, m1_eth, sizeof(m1_eth)));
        CHECK(brcm_eapol_rx_queue_push(&eq, m3_eth, sizeof(m3_eth)));
        CHECK(eq.count == 2U && eq.buffered_total == 2U && eq.dropped_overflow == 0U);

        uint8_t small_buf[16];
        size_t pop_len = 0U;
        CHECK(!brcm_eapol_rx_queue_pop(&eq, small_buf, sizeof(small_buf), &pop_len));
        CHECK(eq.count == 2U); /* Must NOT lose frame when caller buffer is too small */

        uint8_t pop_buf[BRCM_EAPOL_RX_MAX_FRAME];
        CHECK(brcm_eapol_rx_queue_pop(&eq, pop_buf, sizeof(pop_buf), &pop_len));
        CHECK(pop_len == sizeof(m1_eth) && memcmp(pop_buf, m1_eth, sizeof(m1_eth)) == 0);
        CHECK(brcm_eapol_rx_queue_pop(&eq, pop_buf, sizeof(pop_buf), &pop_len));
        CHECK(pop_len == sizeof(m3_eth) && memcmp(pop_buf, m3_eth, sizeof(m3_eth)) == 0);
        CHECK(eq.count == 0U);

        /* Fill to capacity (8 slots) + 9th push increments dropped_overflow */
        for (uint32_t i = 0U; i < BRCM_EAPOL_RX_QUEUE_SLOTS; i++) {
            CHECK(brcm_eapol_rx_queue_push(&eq, m1_eth, sizeof(m1_eth)));
        }
        CHECK(!brcm_eapol_rx_queue_push(&eq, m1_eth, sizeof(m1_eth)));
        CHECK(eq.dropped_overflow == 1U);
        brcm_eapol_rx_queue_clear(&eq);
        CHECK(eq.count == 0U);

        /* 6. End-to-end 802.11 <-> 802.3 EAPOL M1 RX & M2/M4 TX framing */
        uint8_t m1_dot11[256];
        size_t m1_dot11_len = 0U;
        CHECK(brcm_msgbuf_eth_to_dot11_rx(m1_eth, sizeof(m1_eth), ap_mac, 42U,
                                          m1_dot11, sizeof(m1_dot11), &m1_dot11_len) == BRCM_OK);
        CHECK(m1_dot11_len == (sizeof(m1_eth) - 14U + 24U + 8U));
        CHECK(brcm_get_le16(m1_dot11 + 0U) == 0x0208U); /* FromDS=1 Data */
        CHECK(memcmp(m1_dot11 + 4U, sta_mac, 6U) == 0);
        CHECK(memcmp(m1_dot11 + 10U, ap_mac, 6U) == 0);
        CHECK(memcmp(m1_dot11 + 16U, ap_mac, 6U) == 0);
        CHECK(m1_dot11[30] == 0x88U && m1_dot11[31] == 0x8EU);
        CHECK(m1_dot11[37] == 0x00U && m1_dot11[38] == 0x8AU);

        /* TX EAPOL M2 as QoS Data ToDS (0x0188, 26B hdr + 8B LLC + payload) */
        uint8_t m2_dot11[160];
        memset(m2_dot11, 0, sizeof(m2_dot11));
        m2_dot11[0] = 0x88U; m2_dot11[1] = 0x01U; /* QoS Data, ToDS=1 */
        memcpy(m2_dot11 + 4U, ap_mac, 6U);        /* A1 = BSSID */
        memcpy(m2_dot11 + 10U, sta_mac, 6U);      /* A2 = SA */
        memcpy(m2_dot11 + 16U, ap_mac, 6U);       /* A3 = DA */
        m2_dot11[26] = 0xAAU; m2_dot11[27] = 0xAAU; m2_dot11[28] = 0x03U;
        m2_dot11[29] = 0x00U; m2_dot11[30] = 0x00U; m2_dot11[31] = 0x00U;
        m2_dot11[32] = 0x88U; m2_dot11[33] = 0x8EU;
        m2_dot11[34] = 0x01U; m2_dot11[35] = 0x03U; /* EAPOL v1, Key */
        m2_dot11[38] = 0x02U; m2_dot11[39] = 0x01U; m2_dot11[40] = 0x0AU; /* M2 = 0x010A */

        brcm_tx_frame_plan_t txp;
        CHECK(brcm_msgbuf_plan_tx_frame(m2_dot11, BRCM_MSGBUF_TX_PREFIX_LEN,
                                        sizeof(m2_dot11), &txp) == BRCM_OK);
        CHECK(txp.kind == BRCM_TX_FRAME_NATIVE_WIFI);
        CHECK(txp.payload_offset == 34U);
        CHECK(txp.ethernet_length == (14U + sizeof(m2_dot11) - 34U));
        CHECK(memcmp(txp.ethernet_header + 0U, ap_mac, 6U) == 0);
        CHECK(memcmp(txp.ethernet_header + 6U, sta_mac, 6U) == 0);
        CHECK(txp.ethernet_header[12] == 0x88U && txp.ethernet_header[13] == 0x8EU);

        uint8_t m2_eth[160];
        memcpy(m2_eth, txp.ethernet_header, 14U);
        memcpy(m2_eth + 14U, m2_dot11 + txp.payload_offset, txp.ethernet_length - 14U);
        CHECK(brcm_eapol_parse_eth_key_info(m2_eth, txp.ethernet_length, &ki) && ki == 0x010AU);

        /* Protected=1 QoS Data ToDS (0x4188, e.g. M4/rekey) must also plan cleanly */
        m2_dot11[1] = 0x41U;
        m2_dot11[39] = 0x03U; m2_dot11[40] = 0x0AU; /* M4 = 0x030A */
        CHECK(brcm_msgbuf_plan_tx_frame(m2_dot11, BRCM_MSGBUF_TX_PREFIX_LEN,
                                        sizeof(m2_dot11), &txp) == BRCM_OK);
        CHECK(txp.kind == BRCM_TX_FRAME_NATIVE_WIFI);
        memcpy(m2_eth, txp.ethernet_header, 14U);
        memcpy(m2_eth + 14U, m2_dot11 + txp.payload_offset, txp.ethernet_length - 14U);
        CHECK(brcm_eapol_parse_eth_key_info(m2_eth, txp.ethernet_length, &ki) && ki == 0x030AU);
    }

    /* 7. WDI_SET_ADD_CIPHER_KEYS TKIP 32-byte key+MIC container (0x004B -> 0x0049 + 0x004A) */
    {
        uint8_t tkip_sub[64], kc[128], req_buf[160];
        uint8_t tk_key[16], tk_mic[16];
        memset(tk_key, 0xA1, sizeof(tk_key));
        memset(tk_mic, 0xB2, sizeof(tk_mic));
        size_t tp = 0U;
        tp = test_append_wdi_tlv(tkip_sub, sizeof(tkip_sub), tp, BRCM_WDI_TLV_CIPHER_KEY_TKIP_KEY, tk_key, 16U);
        tp = test_append_wdi_tlv(tkip_sub, sizeof(tkip_sub), tp, BRCM_WDI_TLV_CIPHER_KEY_TKIP_MIC, tk_mic, 16U);

        uint8_t kt13[13];
        memset(kt13, 0, sizeof(kt13));
        brcm_put_le32(kt13 + 0U, BRCM_WDI_CIPHER_TKIP);
        brcm_put_le32(kt13 + 4U, BRCM_WDI_KEY_DIR_INBOUND);
        brcm_put_le32(kt13 + 9U, BRCM_WDI_KEY_TYPE_GROUP);
        uint8_t kid[4];
        brcm_put_le32(kid, 1U);

        size_t kp = 0U;
        kp = test_append_wdi_tlv(kc, sizeof(kc), kp, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, kt13, 13U);
        kp = test_append_wdi_tlv(kc, sizeof(kc), kp, BRCM_WDI_TLV_CIPHER_KEY_ID, kid, 4U);
        kp = test_append_wdi_tlv(kc, sizeof(kc), kp, BRCM_WDI_TLV_CIPHER_KEY_TKIP_INFO, tkip_sub, (uint16_t)tp);
        size_t rp = test_append_wdi_tlv(req_buf, sizeof(req_buf), 0U, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, kc, (uint16_t)kp);

        brcm_wsec_key_t kout[2];
        size_t kcnt = 0U;
        CHECK(brcm_wdi_parse_cipher_keys_req(req_buf, rp, false, kout, 2U, &kcnt) == BRCM_OK);
        CHECK(kcnt == 1U && kout[0].algo == BRCM_CRYPTO_ALGO_TKIP && kout[0].key_index == 1U);
        CHECK(kout[0].key_len == 32U);
        CHECK(memcmp(kout[0].key_data + 0U, tk_key, 16U) == 0);
        CHECK(memcmp(kout[0].key_data + 16U, tk_mic, 16U) == 0);
    }

    /* 8. Static source & INF verification for AppleWlanBt 1.0.0.22 */
    {
        FILE *wf = fopen("win/apple_wlan_wificx.c", "rb");
        if (wf != NULL) {
            CHECK(fseek(wf, 0, SEEK_END) == 0);
            long fsz = ftell(wf);
            CHECK(fsz > 0 && fsz < 1024L * 1024L);
            rewind(wf);
            char *src = (char *)malloc((size_t)fsz + 1U);
            CHECK(src != NULL);
            size_t rd = fread(src, 1U, (size_t)fsz, wf);
            fclose(wf);
            src[rd] = '\0';

            CHECK(strstr(src, "WlanQueryAssocIesPassive") != NULL);
            CHECK(strstr(src, "brcm_wdi_build_assoc_result_with_ies") != NULL);
            CHECK(strstr(src, "\"assoc_info\"") != NULL);
            CHECK(strstr(src, "\"assoc_req_ies\"") != NULL);
            CHECK(strstr(src, "\"assoc_resp_ies\"") != NULL);
            CHECK(strstr(src, "\"eap_restrict\"") != NULL);
            CHECK(strstr(src, "BRCM_EV_ASSOC_REQ_IE") != NULL);
            CHECK(strstr(src, "BRCM_EV_ASSOC_RESP_IE") != NULL);
            CHECK(strstr(src, "AssocIndicated") != NULL);
            CHECK(strstr(src, "EapolRxHold") != NULL);
            CHECK(strstr(src, "L\"WlanEapolRxCount\"") != NULL);
            CHECK(strstr(src, "L\"WlanEapolTxCount\"") != NULL);
            CHECK(strstr(src, "L\"WlanEapolRxFirstKeyInfo\"") != NULL);
            CHECK(strstr(src, "L\"WlanEapolTxFirstKeyInfo\"") != NULL);
            CHECK(strstr(src, "L\"WlanEapolRxDroppedPreAssoc\"") != NULL);
            CHECK(strstr(src, "L\"WlanEapolRxBufferedPreAssoc\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastSecConnectSsid\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastSecWsec\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastSecWpaAuth\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastSecMfp\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastSecWpaIeLen\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastSecAssocReqIeLen\"") != NULL);
            CHECK(strstr(src, "L\"WlanLastSecAssocRespIeLen\"") != NULL);
            CHECK(strstr(src, "L\"WlanWsecKeyLastErr\"") != NULL);
            CHECK(strstr(src, "L\"WlanWsecKeyCountOk\"") != NULL);
            CHECK(strstr(src, "L\"WlanWsecKeyCountFail\"") != NULL);
            free(src);
        }

        FILE *inff = fopen("win/AppleWlanBt.inf", "rb");
        if (inff != NULL) {
            CHECK(fseek(inff, 0, SEEK_END) == 0);
            long fsz = ftell(inff);
            CHECK(fsz > 0 && fsz < 65536L);
            rewind(inff);
            char *inf = (char *)malloc((size_t)fsz + 1U);
            CHECK(inf != NULL);
            size_t rd = fread(inf, 1U, (size_t)fsz, inff);
            fclose(inff);
            inf[rd] = '\0';
            CHECK(strstr(inf, "12/15/2026,1.0.0.36") != NULL);
            free(inf);
        }

        FILE *btinff = fopen("win_bt/AppleBt.inf", "rb");
        if (btinff != NULL) {
            CHECK(fseek(btinff, 0, SEEK_END) == 0);
            long fsz = ftell(btinff);
            CHECK(fsz > 0 && fsz < 65536L);
            rewind(btinff);
            char *inf = (char *)malloc((size_t)fsz + 1U);
            CHECK(inf != NULL);
            size_t rd = fread(inf, 1U, (size_t)fsz, btinff);
            fclose(btinff);
            inf[rd] = '\0';
            CHECK(strstr(inf, "12/15/2026,1.0.0.25") != NULL);
            free(inf);
        }
    }

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] 1.0.0.22 WPA2 EAPOL 4-way, real assoc_*_ies, M1 deferral, MFP/BIP & TKIP MIC verified.\n");
}

/* ==========================================================================
 * Test 23: Multi-Board BCM4388 (M4+M3) Codename Resolution & Fallback
 * ========================================================================== */

typedef struct mock_4388_fs {
    const char * const *present_paths;
    size_t              count;
    size_t              probes;
} mock_4388_fs_t;

static bool mock_4388_probe(const char *rel_path, void *ctx)
{
    mock_4388_fs_t *fs = (mock_4388_fs_t *)ctx;
    fs->probes++;
    for (size_t i = 0U; i < fs->count; i++) {
        if (strcmp(rel_path, fs->present_paths[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void test_bcm4388_multi_board_codename_resolution(void)
{
    printf("[TEST 23] BCM4388 multi-board codename priority (registry -> ACPI -> SMBIOS -> fallback)...\n");

    /* 1. Verify priority list has all 7 M4+M3 BCM4388 codenames in exact order */
    size_t n_default = 0U;
    const char * const *def_list = brcm_fw_4388_codename_list(&n_default);
    CHECK(def_list != NULL && n_default == 7U);
    CHECK(strcmp(def_list[0], "hostomel") == 0);
    CHECK(strcmp(def_list[1], "kos")      == 0);
    CHECK(strcmp(def_list[2], "bali")     == 0);
    CHECK(strcmp(def_list[3], "bally")    == 0);
    CHECK(strcmp(def_list[4], "kyiv")     == 0);
    CHECK(strcmp(def_list[5], "kahului")  == 0);
    CHECK(strcmp(def_list[6], "kaikoura") == 0);
    CHECK(strcmp(brcm_fw_chip_prefix(BRCM_CHIP_ID_4388), "brcmfmac4388c2-pcie") == 0);

    /* 2. Registry BoardCodename overrides SMBIOS & ACPI hints (with "apple," strip & sanitization) */
    char resolved[BRCM_MAX_CODENAME_CANDIDATES][BRCM_CODENAME_MAX_LEN];
    size_t cnt = brcm_fw_resolve_4388_codenames("apple,Kaikoura", "Mac16,5", "J616c", "apple,bali", resolved);
    CHECK(cnt == 7U);
    CHECK(strcmp(resolved[0], "kaikoura") == 0);
    CHECK(strcmp(resolved[1], "bali")     == 0);
    CHECK(strcmp(resolved[2], "hostomel") == 0);
    CHECK(strcmp(resolved[3], "kos")      == 0);
    CHECK(strcmp(resolved[4], "bally")    == 0);
    CHECK(strcmp(resolved[5], "kyiv")     == 0);
    CHECK(strcmp(resolved[6], "kahului")  == 0);

    /* 3. SMBIOS hints: Mac16,13 / J715 prioritizes "kos" FIRST while keeping "bally" in fallback */
    cnt = brcm_fw_resolve_4388_codenames(NULL, "Mac16,13", "J715AP", NULL, resolved);
    CHECK(cnt == 7U && strcmp(resolved[0], "kos") == 0);
    bool has_bally_fallback = false;
    for (size_t k = 1U; k < cnt; k++) {
        if (strcmp(resolved[k], "bally") == 0) {
            has_bally_fallback = true;
            break;
        }
    }
    CHECK(has_bally_fallback);
    cnt = brcm_fw_resolve_4388_codenames(NULL, "Mac16,13", NULL, NULL, resolved);
    CHECK(cnt == 7U && strcmp(resolved[0], "kos") == 0);
    cnt = brcm_fw_resolve_4388_codenames(NULL, NULL, "J715", NULL, resolved);
    CHECK(cnt == 7U && strcmp(resolved[0], "kos") == 0);
    cnt = brcm_fw_resolve_4388_codenames(NULL, "Mac15,13", "J615AP", NULL, resolved);
    CHECK(cnt == 7U && strcmp(resolved[0], "bally") == 0);
    cnt = brcm_fw_resolve_4388_codenames(NULL, "Mac16,10", "J773g", NULL, resolved);
    CHECK(cnt == 7U && strcmp(resolved[0], "kahului") == 0);
    cnt = brcm_fw_resolve_4388_codenames(NULL, "Mac16,9", NULL, NULL, resolved);
    CHECK(cnt == 7U && strcmp(resolved[0], "kaikoura") == 0);
    cnt = brcm_fw_resolve_4388_codenames(NULL, "Mac16,3", "J624", NULL, resolved);
    CHECK(cnt == 7U && strcmp(resolved[0], "kyiv") == 0);

    /* 4. Custom BoardCodename not in the static 7-entry list is tried FIRST */
    cnt = brcm_fw_resolve_4388_codenames("mriya", "Mac16,5", NULL, NULL, resolved);
    CHECK(cnt == 8U && strcmp(resolved[0], "mriya") == 0 && strcmp(resolved[1], "hostomel") == 0);

    /* 4b. Mac16,13 / J715 prefers kos + kos-X0 (and .sig + BT kos-u) BEFORE bally / hostomel! */
    {
        static const char * const k_m4_air_files[] = {
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,hostomel.trx",
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kos.trx",
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kos.sig",
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,bally.txt",
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kos-X0.txt",
            "brcm\\brcmbt4388c2-apple,hostomel-u.bin",
            "brcm\\brcmbt4388c2-apple,kos-u.bin",
            "brcm\\brcmbt4388c2-apple,kos-u.ptb"
        };
        mock_4388_fs_t fs = { k_m4_air_files, sizeof(k_m4_air_files) / sizeof(k_m4_air_files[0]), 0U };
        char matched[BRCM_FW_PATH_MAX_CHARS];

        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_FW, NULL, "Mac16,13", "J715AP", NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_m4_air_files[1]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_SIG, NULL, "Mac16,13", "J715AP", NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_m4_air_files[2]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_NVRAM, NULL, "Mac16,13", "J715AP", NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_m4_air_files[4]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_BT_FW, NULL, "Mac16,13", "J715AP", NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_m4_air_files[6]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_BT_PTB, NULL, "Mac16,13", "J715AP", NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_m4_air_files[7]) == 0);
    }

    /* 5. Multi-board fallback finds non-hostomel/non-bali M4 blobs automatically (no code edit!) */
    {
        static const char * const k_files[] = {
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kahului.bin",
            "brcm\\brcmfmac4388c2-pcie.apple,kahului.txt",
            "brcm\\brcmfmac4388c2-pcie.apple,kahului.clm_blob",
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kahului.txcap_blob",
            "brcm\\brcmbt4388c2-apple,kahului-u.bin",
            "AppleWlanBt\\firmware\\brcm\\brcmbt4388c2-apple,kahului.ptb"
        };
        mock_4388_fs_t fs = { k_files, sizeof(k_files) / sizeof(k_files[0]), 0U };
        char matched[BRCM_FW_PATH_MAX_CHARS];

        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_FW, NULL, NULL, NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_files[0]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_NVRAM, NULL, NULL, NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_files[1]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_CLM, NULL, NULL, NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_files[2]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_TXCAP, NULL, NULL, NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_files[3]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_BT_FW, NULL, NULL, NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_files[4]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_BT_PTB, NULL, NULL, NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_files[5]) == 0);
    }

    /* 6. Generic brcmfmac4388c2-pcie.* & brcmbt4388c2-pcie.* fallback when no codename matches */
    {
        static const char * const k_gen_files[] = {
            "brcm\\brcmfmac4388c2-pcie.trx",
            "brcm\\brcmfmac4388c2-pcie.txt",
            "brcm\\brcmfmac4388c2-pcie.clmb",
            "brcm\\brcmfmac4388c2-pcie.txcb",
            "brcm\\brcmbt4388c2-pcie.bin",
            "brcm\\brcmfmac4388c2-pcie.ptb"
        };
        mock_4388_fs_t fs = { k_gen_files, sizeof(k_gen_files) / sizeof(k_gen_files[0]), 0U };
        char matched[BRCM_FW_PATH_MAX_CHARS];

        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_FW, NULL, "Mac16,9", NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_gen_files[0]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_NVRAM, NULL, "Mac16,9", NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_gen_files[1]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_BT_FW, NULL, "Mac16,9", NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_gen_files[4]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_BT_PTB, NULL, "Mac16,9", NULL, NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_gen_files[5]) == 0);
    }

    printf("  [PASS] Multi-board BCM4388 codename resolution & fallback verified.\n");
}

/* ==========================================================================
 * Test 24: Milestone M7 - Pure WPA3-SAE Commit/Confirm, OWE, WPA3-Enterprise,
 *          WPA3-Ent-192 & GCMP / GCMP-256 / CCMP-256 / BIP-GMAC Ciphers
 * ========================================================================== */

static void test_m7_wpa3_sae_owe_wpa3ent_and_modern_ciphers(void)
{
    printf("[TEST 24] M7 WPA3-SAE Commit/Confirm, OWE, WPA3-Ent-192 & GCMP-256/BIP-GMAC...\n");

    const size_t dma_bytes = 2U * 1024U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    const brcm_chip_profile_t *p4388 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN);
    CHECK(p4388 != NULL);
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id                 = BRCM_CHIP_ID_4388;
    hw.chip_rev                = 2U;
    hw.tcm_base                = p4388->tcm_base;
    hw.tcm_size                = p4388->tcm_size;
    hw.reject_bar2_zero_writes = true;
    hw.tcm                     = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = MOCK_IOVA_BASE;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.msgbuf_sim_enabled = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("macaddr=56:b3:9f:e8:62:54\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    const uint8_t *req_slot0 = (const uint8_t *)mb.ioctl_req_dma.vaddr;
    uint16_t tid = 0U;
    brcm_ioctl_result_t ires;

    /* 1. event_msgs enables EXT_AUTH_REQ(187), EXT_AUTH_FRAME_RX(188), ASSOC_IND(8),
     *    ACTION_FRAME(59), and PFN_NET_FOUND(55) */
    CHECK(brcm_msgbuf_enable_events(&mb, 0U, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "event_msgs") == 0);
    CHECK((req_slot0[11U + (BRCM_EV_EXT_AUTH_REQ / 8U)]      & (1U << (BRCM_EV_EXT_AUTH_REQ % 8U))) != 0U);
    CHECK((req_slot0[11U + (BRCM_EV_EXT_AUTH_FRAME_RX / 8U)] & (1U << (BRCM_EV_EXT_AUTH_FRAME_RX % 8U))) != 0U);
    CHECK((req_slot0[11U + (BRCM_EV_ASSOC_IND / 8U)]         & (1U << (BRCM_EV_ASSOC_IND % 8U))) != 0U);
    CHECK((req_slot0[11U + (BRCM_EV_ACTION_FRAME / 8U)]      & (1U << (BRCM_EV_ACTION_FRAME % 8U))) != 0U);
    CHECK((req_slot0[11U + (BRCM_EV_PFN_NET_FOUND / 8U)]     & (1U << (BRCM_EV_PFN_NET_FOUND % 8U))) != 0U);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 2. Full SAE Commit + Confirm round-trip:
     *    BRCM_EV_EXT_AUTH_REQ -> WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED ->
     *    WDI_SET_SAE_AUTH_PARAMS (Commit) -> mgmt_tx -> peer Commit RX ->
     *    WDI_SET_SAE_AUTH_PARAMS (Confirm) -> mgmt_tx -> ext_auth_status + sae_password */
    const uint8_t ap_bssid[6] = { 0xD4U, 0x3DU, 0x7EU, 0x11U, 0x22U, 0x33U };
    {
        uint8_t ext_payload[68];
        memset(ext_payload, 0, sizeof(ext_payload));
        brcm_put_le16(ext_payload + 0U, 1U);
        brcm_put_le16(ext_payload + 2U, 68U);
        brcm_put_le16(ext_payload + 4U, 0U); /* action = start */
        memcpy(ext_payload + 6U, ap_bssid, 6U);
        brcm_put_le32(ext_payload + 12U, 8U);
        memcpy(ext_payload + 16U, "WPA3Only", 8U);
        brcm_put_le32(ext_payload + 48U, 0x000FAC08U);

        brcm_wl_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.event_type  = BRCM_EV_EXT_AUTH_REQ;
        ev.payload     = ext_payload;
        ev.payload_len = sizeof(ext_payload);

        brcm_ext_auth_req_t req;
        CHECK(brcm_msgbuf_parse_ext_auth_req(&ev, &req) == BRCM_OK);
        CHECK(req.action == 0U && req.ssid_len == 8U && memcmp(req.bssid, ap_bssid, 6U) == 0);

        uint8_t ind_buf[512];
        size_t ind_len = 0U;
        CHECK(brcm_wdi_build_sae_auth_params_needed(req.bssid,
                                                    BRCM_WDI_SAE_IND_COMMIT_PARAMS_NEEDED,
                                                    NULL, 0U,
                                                    ind_buf, sizeof(ind_buf), &ind_len) == BRCM_OK);
        const uint8_t *v = NULL;
        uint16_t vl = 0U;
        CHECK(test_find_wdi_tlv(ind_buf, ind_len, BRCM_WDI_TLV_BSSID, &v, &vl) &&
              vl == 6U && memcmp(v, ap_bssid, 6U) == 0);
        CHECK(test_find_wdi_tlv(ind_buf, ind_len, BRCM_WDI_TLV_SAE_INDICATION_TYPE, &v, &vl) &&
              vl == 4U && brcm_get_le32(v) == BRCM_WDI_SAE_IND_COMMIT_PARAMS_NEEDED);

        /* Build WDI_SET_SAE_AUTH_PARAMS Commit request (group 19, 32B scalar, 64B element, 16B token) */
        uint8_t scalar[32], element[64], token[16];
        for (size_t i = 0U; i < sizeof(scalar); i++) {
            scalar[i] = (uint8_t)(0x10U + i);
        }
        for (size_t i = 0U; i < sizeof(element); i++) {
            element[i] = (uint8_t)(0x50U + i);
        }
        for (size_t i = 0U; i < sizeof(token); i++) {
            token[i] = (uint8_t)(0xA0U + i);
        }

        uint8_t c_inner[256], sae_set[320];
        size_t cp = 0U;
        uint8_t grp2[2];
        brcm_put_le16(grp2, 19U);
        cp = test_append_wdi_tlv(c_inner, sizeof(c_inner), cp, BRCM_WDI_TLV_SAE_FINITE_CYCLIC_GROUP, grp2, 2U);
        cp = test_append_wdi_tlv(c_inner, sizeof(c_inner), cp, BRCM_WDI_TLV_SAE_SCALAR, scalar, sizeof(scalar));
        cp = test_append_wdi_tlv(c_inner, sizeof(c_inner), cp, BRCM_WDI_TLV_SAE_ELEMENT, element, sizeof(element));
        cp = test_append_wdi_tlv(c_inner, sizeof(c_inner), cp, BRCM_WDI_TLV_SAE_ANTI_CLOGGING_TOKEN, token, sizeof(token));

        size_t sp = 0U;
        uint8_t req_type4[4];
        brcm_put_le32(req_type4, BRCM_WDI_SAE_REQ_COMMIT);
        sp = test_append_wdi_tlv(sae_set, sizeof(sae_set), sp, BRCM_WDI_TLV_BSSID, ap_bssid, 6U);
        sp = test_append_wdi_tlv(sae_set, sizeof(sae_set), sp, BRCM_WDI_TLV_SAE_REQUEST_TYPE, req_type4, 4U);
        sp = test_append_wdi_tlv(sae_set, sizeof(sae_set), sp, BRCM_WDI_TLV_SAE_COMMIT_PARAMS, c_inner, (uint16_t)cp);

        brcm_wdi_sae_params_t sae_p;
        CHECK(brcm_wdi_parse_sae_auth_params(sae_set, sp, &sae_p) == BRCM_OK);
        CHECK(sae_p.has_bssid && memcmp(sae_p.bssid, ap_bssid, 6U) == 0);
        CHECK(sae_p.request_type == BRCM_WDI_SAE_REQ_COMMIT && sae_p.group_id == 19U);
        CHECK(sae_p.scalar_len == 32U && sae_p.element_len == 64U && sae_p.token_len == 16U);

        uint8_t commit_frame[256];
        size_t commit_len = 0U;
        CHECK(brcm_sae_build_auth_frame(&sae_p, commit_frame, sizeof(commit_frame), &commit_len) == BRCM_OK);
        CHECK(commit_len == 6U + 2U + 16U + 32U + 64U);
        CHECK(brcm_get_le16(commit_frame + 0U) == 3U && brcm_get_le16(commit_frame + 2U) == 1U);

        /* Transmit SAE Commit via mgmt_tx iovar */
        uint16_t cs6g = brcm_chanspec_encode(BRCM_WDI_BAND_ID_6000, 37U, 20U);
        CHECK(brcm_msgbuf_cmd_mgmt_tx(&mb, 0U, ap_bssid, cs6g, 200U, commit_frame, commit_len, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "mgmt_tx") == 0);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* Parse peer Commit response & build WDI_TLV_SAE_COMMIT_RESPONSE (0x014D) */
        brcm_sae_auth_frame_t rx_commit;
        CHECK(brcm_msgbuf_parse_sae_auth_frame(commit_frame, commit_len, &rx_commit) == BRCM_OK);
        CHECK(rx_commit.auth_alg == 3U && rx_commit.auth_seq == 1U && rx_commit.group_id == 19U);
        CHECK(rx_commit.scalar_len == 32U && rx_commit.element_len == 64U && rx_commit.token_len == 16U);
        CHECK(brcm_wdi_build_sae_auth_params_needed(ap_bssid, BRCM_WDI_SAE_IND_COMMIT_RESPONSE,
                                                    &rx_commit, 0U,
                                                    ind_buf, sizeof(ind_buf), &ind_len) == BRCM_OK);
        CHECK(test_find_wdi_tlv(ind_buf, ind_len, BRCM_WDI_TLV_SAE_COMMIT_RESPONSE, &v, &vl) && vl > 96U);

        /* Build WDI_SET_SAE_AUTH_PARAMS Confirm request (send_confirm=1, 32B confirm) */
        uint8_t confirm_hash[32];
        for (size_t i = 0U; i < sizeof(confirm_hash); i++) {
            confirm_hash[i] = (uint8_t)(0xC0U ^ i);
        }
        uint8_t sc2[2];
        brcm_put_le16(sc2, 1U);
        cp = 0U;
        cp = test_append_wdi_tlv(c_inner, sizeof(c_inner), cp, BRCM_WDI_TLV_SAE_SEND_CONFIRM, sc2, 2U);
        cp = test_append_wdi_tlv(c_inner, sizeof(c_inner), cp, BRCM_WDI_TLV_SAE_CONFIRM, confirm_hash, 32U);
        sp = 0U;
        brcm_put_le32(req_type4, BRCM_WDI_SAE_REQ_CONFIRM);
        sp = test_append_wdi_tlv(sae_set, sizeof(sae_set), sp, BRCM_WDI_TLV_BSSID, ap_bssid, 6U);
        sp = test_append_wdi_tlv(sae_set, sizeof(sae_set), sp, BRCM_WDI_TLV_SAE_REQUEST_TYPE, req_type4, 4U);
        sp = test_append_wdi_tlv(sae_set, sizeof(sae_set), sp, BRCM_WDI_TLV_SAE_CONFIRM_PARAMS, c_inner, (uint16_t)cp);

        CHECK(brcm_wdi_parse_sae_auth_params(sae_set, sp, &sae_p) == BRCM_OK);
        CHECK(sae_p.request_type == BRCM_WDI_SAE_REQ_CONFIRM && sae_p.send_confirm == 1U && sae_p.confirm_len == 32U);

        uint8_t confirm_frame[64];
        size_t confirm_len = 0U;
        CHECK(brcm_sae_build_auth_frame(&sae_p, confirm_frame, sizeof(confirm_frame), &confirm_len) == BRCM_OK);
        CHECK(confirm_len == 6U + 2U + 32U && brcm_get_le16(confirm_frame + 2U) == 2U);

        brcm_sae_auth_frame_t rx_confirm;
        CHECK(brcm_msgbuf_parse_sae_auth_frame(confirm_frame, confirm_len, &rx_confirm) == BRCM_OK);
        CHECK(rx_confirm.auth_seq == 2U && rx_confirm.send_confirm == 1U && rx_confirm.confirm_len == 32U);
        CHECK(brcm_wdi_build_sae_auth_params_needed(ap_bssid, BRCM_WDI_SAE_IND_CONFIRM_RESPONSE,
                                                    &rx_confirm, 0U,
                                                    ind_buf, sizeof(ind_buf), &ind_len) == BRCM_OK);
        CHECK(test_find_wdi_tlv(ind_buf, ind_len, BRCM_WDI_TLV_SAE_CONFIRM_RESPONSE, &v, &vl) && vl >= 36U);

        /* ext_auth_status + sae_password + SAE auth status indication */
        const uint8_t pmkid[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
        CHECK(brcm_msgbuf_cmd_ext_auth_status(&mb, 0U, ap_bssid, 0U, pmkid, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "ext_auth_status") == 0);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_cmd_set_sae_password(&mb, 0U, (const uint8_t *)"TestWPA3Pass!", 13U, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "sae_password") == 0);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_wdi_build_sae_auth_status(ap_bssid, 15U, ind_buf, sizeof(ind_buf), &ind_len) == BRCM_OK);
        CHECK(test_find_wdi_tlv(ind_buf, ind_len, BRCM_WDI_TLV_SAE_STATUS, &v, &vl) &&
              vl == 4U && brcm_get_le32(v) == 15U);
    }

    /* 3. OWE, WPA3-Enterprise & WPA3-Enterprise 192-bit AKM + GCMP-256 / CCMP-256 / BIP-GMAC */
    {
        uint8_t buf[192], outer[224];
        uint8_t a4[4], c4[4];
        brcm_connect_params_t conn;

        /* OWE must map to BRCM_WPA_AUTH_OWE (NEVER WPA2_PSK!) */
        brcm_put_le32(a4, BRCM_WDI_AUTH_OWE);
        brcm_put_le32(c4, BRCM_WDI_CIPHER_GCMP);
        size_t p = 0U;
        p = test_append_wdi_tlv(buf, sizeof(buf), p, BRCM_WDI_TLV_SSID, "OpenEnhanced", 12U);
        p = test_append_wdi_tlv(buf, sizeof(buf), p, BRCM_WDI_TLV_AUTH_ALGO_LIST, a4, 4U);
        p = test_append_wdi_tlv(buf, sizeof(buf), p, BRCM_WDI_TLV_UNICAST_CIPHER_ALGO_LIST, c4, 4U);
        size_t op = test_append_wdi_tlv(outer, sizeof(outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS, buf, (uint16_t)p);
        CHECK(brcm_wdi_parse_connect_req(outer, op, &conn) == BRCM_OK);
        CHECK(conn.wpa_auth == BRCM_WPA_AUTH_OWE && conn.wpa_auth != BRCM_WPA_AUTH_WPA2_PSK);
        CHECK(conn.wdi_auth_algo == BRCM_WDI_AUTH_OWE && conn.wdi_cipher_algo == BRCM_WDI_CIPHER_GCMP);
        CHECK(conn.mfp == BRCM_MFP_REQUIRED && conn.wsec == BRCM_WSEC_AES);

        /* WPA3-Enterprise (SHA256) */
        brcm_put_le32(a4, BRCM_WDI_AUTH_WPA3_ENT);
        p = 0U;
        p = test_append_wdi_tlv(buf, sizeof(buf), p, BRCM_WDI_TLV_SSID, "CorpWPA3", 8U);
        p = test_append_wdi_tlv(buf, sizeof(buf), p, BRCM_WDI_TLV_AUTH_ALGO_LIST, a4, 4U);
        op = test_append_wdi_tlv(outer, sizeof(outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS, buf, (uint16_t)p);
        CHECK(brcm_wdi_parse_connect_req(outer, op, &conn) == BRCM_OK);
        CHECK((conn.wpa_auth & BRCM_WPA_AUTH_WPA2_1X_SHA256) != 0U);
        CHECK(conn.wdi_auth_algo == BRCM_WDI_AUTH_WPA3_ENT && conn.mfp == BRCM_MFP_REQUIRED);

        /* WPA3-Enterprise 192-bit + GCMP-256 */
        brcm_put_le32(a4, BRCM_WDI_AUTH_WPA3_ENT_192);
        brcm_put_le32(c4, BRCM_WDI_CIPHER_GCMP_256);
        p = 0U;
        p = test_append_wdi_tlv(buf, sizeof(buf), p, BRCM_WDI_TLV_SSID, "CNSA192", 7U);
        p = test_append_wdi_tlv(buf, sizeof(buf), p, BRCM_WDI_TLV_AUTH_ALGO_LIST, a4, 4U);
        p = test_append_wdi_tlv(buf, sizeof(buf), p, BRCM_WDI_TLV_UNICAST_CIPHER_ALGO_LIST, c4, 4U);
        op = test_append_wdi_tlv(outer, sizeof(outer), 0U, BRCM_WDI_TLV_CONNECT_PARAMETERS, buf, (uint16_t)p);
        CHECK(brcm_wdi_parse_connect_req(outer, op, &conn) == BRCM_OK);
        CHECK(conn.wpa_auth == BRCM_WPA_AUTH_WPA3_ENT_192 && conn.wdi_cipher_algo == BRCM_WDI_CIPHER_GCMP_256);

        /* Assoc result for WPA3-Ent-192 + GCMP-256 reports BIP-GMAC-256 & AKM 0x0C */
        uint8_t ar_buf[512];
        size_t ar_len = 0U;
        brcm_wdi_assoc_ies_t aies;
        memset(&aies, 0, sizeof(aies));
        aies.negotiated_mfp     = BRCM_MFP_REQUIRED;
        aies.has_negotiated_mfp = true;
        CHECK(brcm_wdi_build_assoc_result_with_ies(ap_bssid, (const uint8_t *)"CNSA192", 7U,
                                                   NULL, 0U, 100U, 0x0411U, &aies,
                                                   0U, 0U, BRCM_WDI_AUTH_WPA3_ENT_192,
                                                   BRCM_WDI_CIPHER_GCMP_256,
                                                   BRCM_WDI_BAND_ID_6000, 10U,
                                                   ar_buf, sizeof(ar_buf), &ar_len) == BRCM_OK);
        const uint8_t *v = NULL;
        uint16_t vl = 0U;
        CHECK(test_find_wdi_tlv(ar_buf + 4U, ar_len - 4U, BRCM_WDI_TLV_ASSOC_RESULT_PARAMETERS, &v, &vl));
        CHECK(brcm_get_le32(v + 9U)  == BRCM_WDI_AUTH_WPA3_ENT_192);
        CHECK(brcm_get_le32(v + 13U) == BRCM_WDI_CIPHER_GCMP_256);
        CHECK(brcm_get_le32(v + 21U) == BRCM_WDI_CIPHER_BIP_GMAC_256);
        CHECK(brcm_get_le32(v + 36U) == BRCM_WDI_BAND_ID_6000);
    }

    /* 4. Modern 256-bit & BIP-GMAC key container parsing (GCMP-256, CCMP-256, BIP-GMAC-128/256) */
    {
        uint8_t k32[32], k16[16];
        memset(k32, 0x5A, sizeof(k32));
        memset(k16, 0xA5, sizeof(k16));
        uint8_t ktype13[13], kid4[4], kinner[128], kouter[160];
        brcm_wsec_key_t parsed_k[2];
        size_t kcnt = 0U;

        /* BIP-GMAC-256 via 0x0165 */
        memset(ktype13, 0, sizeof(ktype13));
        brcm_put_le32(ktype13 + 0U, BRCM_WDI_CIPHER_BIP_GMAC_256);
        brcm_put_le32(ktype13 + 4U, BRCM_WDI_KEY_DIR_BOTH);
        brcm_put_le32(ktype13 + 9U, BRCM_WDI_KEY_TYPE_IGTK);
        brcm_put_le32(kid4, 4U);
        size_t kp = 0U;
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, ktype13, 13U);
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_ID, kid4, 4U);
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_BIP_GMAC_256_KEY, k32, 32U);
        size_t ko = test_append_wdi_tlv(kouter, sizeof(kouter), 0U, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, kinner, (uint16_t)kp);
        CHECK(brcm_wdi_parse_cipher_keys_req(kouter, ko, false, parsed_k, 2U, &kcnt) == BRCM_OK && kcnt == 1U);
        CHECK(parsed_k[0].algo == BRCM_CRYPTO_ALGO_BIP_GMAC_256 && parsed_k[0].key_len == 32U && !parsed_k[0].is_pairwise);

        /* BIP-GMAC-128 via 0x0051 with KEY_TYPE_INFO = BIP_GMAC_128 */
        brcm_put_le32(ktype13 + 0U, BRCM_WDI_CIPHER_BIP_GMAC_128);
        kp = 0U;
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, ktype13, 13U);
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_ID, kid4, 4U);
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_BIP_KEY, k16, 16U);
        ko = test_append_wdi_tlv(kouter, sizeof(kouter), 0U, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, kinner, (uint16_t)kp);
        CHECK(brcm_wdi_parse_cipher_keys_req(kouter, ko, false, parsed_k, 2U, &kcnt) == BRCM_OK && kcnt == 1U);
        CHECK(parsed_k[0].algo == BRCM_CRYPTO_ALGO_BIP_GMAC_128 && parsed_k[0].key_len == 16U);

        /* CCMP-256 via 0x0163 */
        brcm_put_le32(ktype13 + 0U, BRCM_WDI_CIPHER_CCMP_256);
        brcm_put_le32(ktype13 + 9U, BRCM_WDI_KEY_TYPE_PAIRWISE);
        brcm_put_le32(kid4, 0U);
        kp = 0U;
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO, ktype13, 13U);
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_ID, kid4, 4U);
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_PEER_MAC_ADDRESS, ap_bssid, 6U);
        kp = test_append_wdi_tlv(kinner, sizeof(kinner), kp, BRCM_WDI_TLV_CIPHER_KEY_CCMP_256_KEY, k32, 32U);
        ko = test_append_wdi_tlv(kouter, sizeof(kouter), 0U, BRCM_WDI_TLV_SET_CIPHER_KEY_INFO, kinner, (uint16_t)kp);
        CHECK(brcm_wdi_parse_cipher_keys_req(kouter, ko, false, parsed_k, 2U, &kcnt) == BRCM_OK && kcnt == 1U);
        CHECK(parsed_k[0].algo == BRCM_CRYPTO_ALGO_AES_CCM256 && parsed_k[0].key_len == 32U && parsed_k[0].is_pairwise);
    }

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] M7 WPA3-SAE Commit/Confirm, OWE, WPA3-Ent-192 & GCMP-256/CCMP-256/BIP-GMAC verified.\n");
}

/* ==========================================================================
 * Test 25: Milestone M7 - Wi-Fi 6E 6 GHz (WDI_BAND_ID_6000) Chanspecs & Reports
 * ========================================================================== */

static void test_m7_wifi6e_6ghz_band_chanspecs_and_indications(void)
{
    printf("[TEST 25] M7 Wi-Fi 6E 6 GHz (WDI_BAND_ID_6000) chanspecs, scan, connect & LSC...\n");

    /* 1. 6 GHz UNII-5..8 PSC & 160 MHz chanspec encode/decode round-trip */
    static const uint8_t k6gPsc[] = { 5U, 21U, 37U, 53U, 69U, 101U, 149U, 197U, 229U, 233U };
    for (size_t i = 0U; i < sizeof(k6gPsc); i++) {
        uint16_t cs20  = brcm_chanspec_encode(BRCM_WDI_BAND_ID_6000, k6gPsc[i], 20U);
        uint16_t cs160 = brcm_chanspec_encode(BRCM_WDI_BAND_ID_6000, k6gPsc[i], 160U);
        CHECK((cs20  & BRCM_CHSPEC_BAND_MASK) == BRCM_CHSPEC_BAND_6G);
        CHECK((cs20  & BRCM_CHSPEC_BW_MASK)   == BRCM_CHSPEC_BW_20);
        CHECK((cs20  & BRCM_CHSPEC_CH_MASK)   == k6gPsc[i]);
        CHECK((cs160 & BRCM_CHSPEC_BAND_MASK) == BRCM_CHSPEC_BAND_6G);
        CHECK((cs160 & BRCM_CHSPEC_BW_MASK)   == BRCM_CHSPEC_BW_160);
        CHECK(brcm_chanspec_to_wdi_band(cs20)  == BRCM_WDI_BAND_ID_6000);
        CHECK(brcm_chanspec_to_wdi_band(cs160) == BRCM_WDI_BAND_ID_6000);
    }
    CHECK(brcm_chanspec_to_wdi_band(brcm_chanspec_encode(BRCM_WDI_BAND_ID_2400, 6U, 20U))  == BRCM_WDI_BAND_ID_2400);
    CHECK(brcm_chanspec_to_wdi_band(brcm_chanspec_encode(BRCM_WDI_BAND_ID_5000, 36U, 80U)) == BRCM_WDI_BAND_ID_5000);
    CHECK(brcm_band_to_wdi_band(BRCM_BAND_6G) == BRCM_WDI_BAND_ID_6000);

    /* 2. Scan request with WDI_BAND_ID_6000 encodes BRCM_CHSPEC_BAND_6G channels explicitly */
    {
        uint8_t ch_list[12], bc_body[32], scan_tlvs[64];
        brcm_put_le32(ch_list + 0U, 5U);
        brcm_put_le32(ch_list + 4U, 37U);
        brcm_put_le32(ch_list + 8U, 229U);
        brcm_put_le32(bc_body + 0U, BRCM_WDI_BAND_ID_6000);
        size_t bcp = test_append_wdi_tlv(bc_body, sizeof(bc_body), 4U,
                                         BRCM_WDI_TLV_CHANNEL_LIST, ch_list, sizeof(ch_list));
        size_t sp  = test_append_wdi_tlv(scan_tlvs, sizeof(scan_tlvs), 0U,
                                         BRCM_WDI_TLV_BAND_CHANNEL, bc_body, (uint16_t)bcp);
        brcm_scan_params_t scan;
        CHECK(brcm_wdi_parse_scan_req(scan_tlvs, sp, &scan) == BRCM_OK);
        CHECK(scan.nchannels == 3U);
        CHECK(scan.channels[0] == (BRCM_CHSPEC_BAND_6G | BRCM_CHSPEC_BW_20 | 5U));
        CHECK(scan.channels[1] == (BRCM_CHSPEC_BAND_6G | BRCM_CHSPEC_BW_20 | 37U));
        CHECK(scan.channels[2] == (BRCM_CHSPEC_BAND_6G | BRCM_CHSPEC_BW_20 | 229U));
    }

    /* 3. Connect request on 6 GHz channel 5 (overlaps 2.4 GHz channel 5!) preserves 6G band & chanspec */
    {
        uint8_t ch_info[8], bss_in[32], conn_in[64], req_buf[128];
        brcm_put_le32(ch_info + 0U, 5U);
        brcm_put_le32(ch_info + 4U, BRCM_WDI_BAND_ID_6000);
        size_t bp = test_append_wdi_tlv(bss_in, sizeof(bss_in), 0U,
                                        BRCM_WDI_TLV_BSS_ENTRY_CHANNEL_INFO, ch_info, sizeof(ch_info));
        size_t cp = test_append_wdi_tlv(conn_in, sizeof(conn_in), 0U, BRCM_WDI_TLV_SSID, "WiFi6E", 6U);
        size_t rp = 0U;
        rp = test_append_wdi_tlv(req_buf, sizeof(req_buf), rp, BRCM_WDI_TLV_CONNECT_PARAMETERS, conn_in, (uint16_t)cp);
        rp = test_append_wdi_tlv(req_buf, sizeof(req_buf), rp, BRCM_WDI_TLV_CONNECT_BSS_ENTRY, bss_in, (uint16_t)bp);

        brcm_connect_params_t conn;
        CHECK(brcm_wdi_parse_connect_req(req_buf, rp, &conn) == BRCM_OK);
        CHECK(conn.chanspec == (BRCM_CHSPEC_BAND_6G | BRCM_CHSPEC_BW_20 | 5U));
        CHECK(conn.band == BRCM_BAND_6G);
    }

    /* 4. LinkStateChangeEx on WDI_BAND_ID_6000 defaults to PSC channel 5 and 160 MHz width */
    {
        const uint8_t local_mac[6] = { 0x56U, 0xB3U, 0x9FU, 0xE8U, 0x62U, 0x54U };
        const uint8_t peer_mac[6]  = { 0x02U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U };
        uint8_t lsc_buf[128];
        size_t lsc_len = 0U;
        CHECK(brcm_wdi_build_link_state_change_ex(local_mac, peer_mac,
                                                  2402000U, 2402000U, 95U,
                                                  0U, BRCM_WDI_BAND_ID_6000, -48, 0U,
                                                  lsc_buf, sizeof(lsc_buf), &lsc_len) == BRCM_OK);
        const uint8_t *v = NULL;
        uint16_t vl = 0U;
        CHECK(test_find_wdi_tlv(lsc_buf, lsc_len, BRCM_WDI_TLV_LINK_INFO, &v, &vl) && vl == 40U);
        CHECK(brcm_get_le32(v + 16U) == 5U);
        CHECK(brcm_get_le32(v + 20U) == BRCM_WDI_BAND_ID_6000);
        CHECK(brcm_get_le32(v + 28U) == 160U);
    }

    printf("  [PASS] M7 Wi-Fi 6E 6 GHz chanspecs, scan/connect parsing & LinkStateChangeEx verified.\n");
}

/* ==========================================================================
 * Test 26: Milestone M7 - Roaming, SoftAP, P2P, PNO, WoWLAN & S0ix Retention
 * ========================================================================== */

static void test_m7_roam_softap_p2p_pno_wowl_and_s0ix(void)
{
    printf("[TEST 26] M7 Roaming, SoftAP, P2P Listen/Action, PNO, WoWLAN & S0ix fallback...\n");

    const size_t dma_bytes = 2U * 1024U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4387;
    hw.chip_rev           = 7U;
    hw.tcm_base           = 0x00740000U;
    hw.tcm_size           = 0x00260000U;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = MOCK_IOVA_BASE;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.msgbuf_sim_enabled = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4387_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("macaddr=56:b3:9f:e8:62:54\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    const uint8_t *req_slot0 = (const uint8_t *)mb.ioctl_req_dma.vaddr;
    uint16_t tid = 0U;
    uint32_t cmds = 0U;
    brcm_ioctl_result_t ires;

    /* 1. Configurable Roaming Policy (default roam_off=true so Windows WDI_TASK_ROAM owns roaming) + reassoc */
    {
        brcm_roam_policy_t pol;
        brcm_roam_default_policy(&pol);
        CHECK(pol.roam_off && pol.roam_trigger_dbm == -75 && pol.roam_delta_db == 10U);
        CHECK(brcm_msgbuf_cmd_set_roam_policy(&mb, 0U, &pol, &cmds) == BRCM_OK && cmds == 1U);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        pol.roam_off = false;
        CHECK(brcm_msgbuf_cmd_set_roam_policy(&mb, 0U, &pol, &cmds) == BRCM_OK && cmds == 3U);
        for (uint32_t i = 0U; i < cmds; i++) {
            CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
        }

        brcm_connect_params_t roam;
        memset(&roam, 0, sizeof(roam));
        memcpy(roam.ssid, "RoamESS", 7U);
        roam.ssid_len = 7U;
        roam.has_bssid = true;
        roam.bssid[0] = 0x02U; roam.bssid[5] = 0x99U;
        roam.chanspec = brcm_chanspec_encode(BRCM_WDI_BAND_ID_5000, 149U, 20U);
        CHECK(brcm_msgbuf_cmd_reassoc(&mb, &roam, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "reassoc") == 0);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    }

    /* 2. SoftAP: START_AP, SEND_AP_ASSOCIATION_RESPONSE (accept + reject), STOP_AP */
    {
        uint8_t ap_tlvs[128], sp_body[16], ch_info[8], a4[4];
        memset(sp_body, 0, sizeof(sp_body));
        brcm_put_le32(sp_body + 0U, 100U); /* beacon_period */
        brcm_put_le32(sp_body + 4U, 2U);   /* dtim_period */
        sp_body[8] = 1U;
        brcm_put_le32(ch_info + 0U, 36U);
        brcm_put_le32(ch_info + 4U, BRCM_WDI_BAND_ID_5000);
        brcm_put_le32(a4, BRCM_WDI_AUTH_WPA3_SAE);
        size_t p = 0U;
        p = test_append_wdi_tlv(ap_tlvs, sizeof(ap_tlvs), p, BRCM_WDI_TLV_SSID, "AppleHotspot", 12U);
        p = test_append_wdi_tlv(ap_tlvs, sizeof(ap_tlvs), p, BRCM_WDI_TLV_START_AP_PARAMETERS, sp_body, sizeof(sp_body));
        p = test_append_wdi_tlv(ap_tlvs, sizeof(ap_tlvs), p, BRCM_WDI_TLV_BSS_ENTRY_CHANNEL_INFO, ch_info, sizeof(ch_info));
        p = test_append_wdi_tlv(ap_tlvs, sizeof(ap_tlvs), p, BRCM_WDI_TLV_AUTH_ALGO_LIST, a4, 4U);

        brcm_softap_params_t ap;
        CHECK(brcm_wdi_parse_start_ap_req(ap_tlvs, p, &ap) == BRCM_OK);
        CHECK(ap.ssid_len == 12U && ap.dtim_period == 2U && ap.channel == 36U && ap.band == BRCM_BAND_5G);
        CHECK(ap.wpa_auth == BRCM_WPA_AUTH_SAE && ap.wsec == BRCM_WSEC_AES);

        CHECK(brcm_msgbuf_cmd_start_ap(&mb, 0U, &ap, &cmds) == BRCM_OK && cmds >= 8U);
        for (uint32_t i = 0U; i < cmds; i++) {
            CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
        }

        const uint8_t sta_mac[6] = { 0xAAU, 0xBBU, 0xCCU, 0x01U, 0x02U, 0x03U };
        uint8_t ar_tlvs[64], ar_frame[8];
        brcm_put_le16(ar_frame + 0U, 0x0411U);
        brcm_put_le16(ar_frame + 2U, 0U);      /* accept */
        brcm_put_le16(ar_frame + 4U, 0xC002U); /* AID */
        ar_frame[6] = 0x01U; ar_frame[7] = 0x00U;
        p = 0U;
        p = test_append_wdi_tlv(ar_tlvs, sizeof(ar_tlvs), p, BRCM_WDI_TLV_PEER_MAC_ADDRESS, sta_mac, 6U);
        p = test_append_wdi_tlv(ar_tlvs, sizeof(ar_tlvs), p, BRCM_WDI_TLV_ASSOC_RESPONSE_FRAME, ar_frame, sizeof(ar_frame));
        brcm_ap_assoc_resp_t ap_resp;
        CHECK(brcm_wdi_parse_ap_assoc_resp_req(ar_tlvs, p, &ap_resp) == BRCM_OK);
        CHECK(ap_resp.has_peer_mac && ap_resp.status_code == 0U && ap_resp.aid == 0xC002U);
        CHECK(brcm_msgbuf_cmd_send_ap_assoc_resp(&mb, 0U, &ap_resp, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "mgmt_tx") == 0);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        ap_resp.status_code = 17U; /* reject -> SCB deauth */
        CHECK(brcm_msgbuf_cmd_send_ap_assoc_resp(&mb, 0U, &ap_resp, &tid) == BRCM_OK);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_cmd_stop_ap(&mb, 0U, &cmds) == BRCM_OK && cmds == 3U);
        for (uint32_t i = 0U; i < cmds; i++) {
            CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
        }
    }

    /* 3. Wi-Fi Direct (P2P) Listen + Action Frame TX */
    {
        uint8_t p2p_tlvs[64], st1 = 1U, ch4[4], dw4[4];
        brcm_put_le32(ch4, 11U);
        brcm_put_le32(dw4, 300U);
        size_t p = 0U;
        p = test_append_wdi_tlv(p2p_tlvs, sizeof(p2p_tlvs), p, BRCM_WDI_TLV_P2P_LISTEN_STATE, &st1, 1U);
        p = test_append_wdi_tlv(p2p_tlvs, sizeof(p2p_tlvs), p, BRCM_WDI_TLV_P2P_CHANNEL_NUMBER, ch4, 4U);
        p = test_append_wdi_tlv(p2p_tlvs, sizeof(p2p_tlvs), p, BRCM_WDI_TLV_SCAN_DWELL_TIME, dw4, 4U);

        brcm_p2p_listen_params_t listen;
        CHECK(brcm_wdi_parse_p2p_listen_req(p2p_tlvs, p, &listen) == BRCM_OK);
        CHECK(listen.listen_state == 1U && listen.channel == 11U && listen.dwell_ms == 300U);
        CHECK(brcm_msgbuf_cmd_p2p_listen(&mb, 0U, &listen, &cmds) == BRCM_OK && cmds == 2U);
        for (uint32_t i = 0U; i < cmds; i++) {
            CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
        }

        uint8_t af_tlvs[64], af_hdr[12];
        const uint8_t peer[6] = { 0x12U, 0x34U, 0x56U, 0x78U, 0x9AU, 0xBCU };
        memcpy(af_hdr, peer, 6U);
        af_hdr[6] = 7U; /* dialog_token */
        af_hdr[7] = 0x04U; af_hdr[8] = 0x09U; af_hdr[9] = 0x50U; af_hdr[10] = 0x6FU; af_hdr[11] = 0x9AU;
        p = 0U;
        p = test_append_wdi_tlv(af_tlvs, sizeof(af_tlvs), p, BRCM_WDI_TLV_SEND_ACTION_FRAME_PARAMS, af_hdr, sizeof(af_hdr));
        p = test_append_wdi_tlv(af_tlvs, sizeof(af_tlvs), p, BRCM_WDI_TLV_P2P_CHANNEL_NUMBER, ch4, 4U);

        brcm_action_frame_params_t af;
        CHECK(brcm_wdi_parse_action_frame_req(af_tlvs, p, false, &af) == BRCM_OK);
        CHECK(af.has_peer_mac && memcmp(af.peer_mac, peer, 6U) == 0 && af.dialog_token == 7U && af.body_len == 5U);
        CHECK(brcm_msgbuf_cmd_send_action_frame(&mb, 0U, &af, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "mgmt_tx") == 0);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    }

    /* 4. PNO, WoWLAN Patterns & S0ix Retention + PCIe Link-Drop Cold Fallback */
    {
        uint8_t pno_tlvs[96], nlo_cfg[12];
        brcm_put_le32(nlo_cfg + 0U, 20U);
        brcm_put_le32(nlo_cfg + 4U, 4U);
        brcm_put_le32(nlo_cfg + 8U, 90U);
        size_t p = 0U;
        p = test_append_wdi_tlv(pno_tlvs, sizeof(pno_tlvs), p, BRCM_WDI_TLV_NLO_CONFIG, nlo_cfg, sizeof(nlo_cfg));
        p = test_append_wdi_tlv(pno_tlvs, sizeof(pno_tlvs), p, BRCM_WDI_TLV_SSID, "HomeWiFi", 8U);
        p = test_append_wdi_tlv(pno_tlvs, sizeof(pno_tlvs), p, BRCM_WDI_TLV_SSID, "Office6E", 8U);

        brcm_pno_params_t pno;
        CHECK(brcm_wdi_parse_pno_req(pno_tlvs, p, &pno) == BRCM_OK);
        CHECK(pno.enabled && pno.count == 2U && pno.fast_scan_period_s == 20U && pno.slow_scan_period_s == 90U);
        CHECK(brcm_msgbuf_cmd_pno_start(&mb, 0U, &pno, &cmds) == BRCM_OK && cmds == 5U);
        for (uint32_t i = 0U; i < cmds; i++) {
            CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
        }
        CHECK(brcm_msgbuf_cmd_pno_stop(&mb, 0U, &tid) == BRCM_OK);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* WoWLAN bitmap pattern + remove + activate + clear */
        uint8_t wol_body[24], wol_tlv[48];
        memset(wol_body, 0, sizeof(wol_body));
        brcm_put_le32(wol_body + 0U, 42U); /* pattern_id */
        brcm_put_le16(wol_body + 4U, 14U); /* offset */
        brcm_put_le16(wol_body + 6U, 2U);  /* mask_len */
        brcm_put_le16(wol_body + 8U, 4U);  /* pattern_len */
        wol_body[12] = 0xFFU; wol_body[13] = 0x0FU;
        wol_body[14] = 0xDEU; wol_body[15] = 0xADU; wol_body[16] = 0xBEU; wol_body[17] = 0xEFU;
        p = test_append_wdi_tlv(wol_tlv, sizeof(wol_tlv), 0U,
                                BRCM_WDI_TLV_WAKE_PACKET_BITMAP_PATTERN, wol_body, 18U);
        brcm_wol_pattern_t pat;
        CHECK(brcm_wdi_parse_wol_pattern_req(wol_tlv, p, &pat) == BRCM_OK);
        CHECK(pat.active && pat.kind == BRCM_WOL_KIND_BITMAP && pat.pattern_id == 42U &&
              pat.offset == 14U && pat.mask_len == 2U && pat.pattern_len == 4U);
        CHECK(brcm_msgbuf_cmd_wowl_add_pattern(&mb, 0U, &pat, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "wowl_pattern") == 0);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        uint8_t rm_id[4], rm_tlv[16];
        brcm_put_le32(rm_id, 42U);
        p = test_append_wdi_tlv(rm_tlv, sizeof(rm_tlv), 0U, BRCM_WDI_TLV_WAKE_PACKET_PATTERN_REMOVE, rm_id, 4U);
        uint32_t parsed_rm = 0U;
        CHECK(brcm_wdi_parse_wol_remove_req(rm_tlv, p, &parsed_rm) == BRCM_OK && parsed_rm == 42U);
        CHECK(brcm_msgbuf_cmd_wowl_remove_pattern(&mb, 0U, parsed_rm, &tid) == BRCM_OK);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_cmd_wowl_configure(&mb, 0U, BRCM_WOWL_MAGIC_PKT | BRCM_WOWL_NET_PATTERN, &cmds) == BRCM_OK && cmds == 2U);
        for (uint32_t i = 0U; i < cmds; i++) {
            CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
        }
        CHECK(brcm_msgbuf_cmd_wowl_clear(&mb, 0U, &cmds) == BRCM_OK && cmds == 2U);
        for (uint32_t i = 0U; i < cmds; i++) {
            CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
        }

        /* S0ix alive check: true when PCIe link + BAR2 shared healthy, false on link drop */
        CHECK(brcm_msgbuf_check_s0ix_alive(&mb));
        hw.link_down = true;
        CHECK(!brcm_msgbuf_check_s0ix_alive(&mb));
        hw.link_down = false;
        CHECK(brcm_msgbuf_check_s0ix_alive(&mb));
    }

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] M7 Roaming, SoftAP, P2P, PNO, WoWLAN & S0ix link-drop fallback verified.\n");
}

/* ==========================================================================
 * Test 27: Milestone M7 - BT SCO RX (0x03), Warm D0 Retention & 4388c2 Cleanup
 * ========================================================================== */

static void test_m7_bt_sco_rx_0x03_s0ix_retention_and_4388c2(void)
{
    printf("[TEST 27] M7 BT SCO RX (0x03), warm D0 retention, 4388c2 prefix & Mac16,13 kos-X0...\n");

    /* 1. Verify BCM4388 default WLAN & BT prefixes are 4388c2 (NOT a2!) */
    const brcm_chip_profile_t *p4388 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN);
    const brcm_chip_profile_t *b4388 = brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_BT);
    CHECK(p4388 != NULL && b4388 != NULL);
    CHECK(strcmp(p4388->fw_prefix, "brcmfmac4388c2-pcie") == 0);
    CHECK(strcmp(b4388->fw_prefix, "brcmbt4388c2-apple") == 0);
    CHECK(BRCM_BT_BOOT_TIMEOUT_MS >= 5000U);

    /* 2. Verify live Mac16,13 / J715AP "kos" / "kos-X0" blobs are found automatically */
    {
        static const char * const k_kos_files[] = {
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kos.bin",
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kos-X0.txt",
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kos.clmb",
            "AppleWlanBt\\firmware\\brcm\\brcmfmac4388c2-pcie.apple,kos.txcb"
        };
        mock_4388_fs_t fs = { k_kos_files, sizeof(k_kos_files) / sizeof(k_kos_files[0]), 0U };
        char matched[BRCM_FW_PATH_MAX_CHARS];
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_FW, NULL, "Mac16,13", "J715AP", NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_kos_files[0]) == 0);
        CHECK(brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_NVRAM, NULL, "Mac16,13", "J715AP", NULL,
                                          mock_4388_probe, &fs, matched, sizeof(matched)));
        CHECK(strcmp(matched, k_kos_files[1]) == 0);
    }

    /* 3. BT Converged IPC SCO RX (0x03) + pending check + peek + warm suspend/resume */
    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_bt_hw_t bthw;
    memset(&bthw, 0, sizeof(bthw));
    bthw.vendor_id       = BRCM_PCI_VENDOR_ID;
    bthw.device_id       = BRCM_PCI_DEV_BCM4388_BT;
    bthw.subsys_ctrl     = BRCM_BT_SUBSYSTEM_CTRL_BIT19 | 0x1U;
    bthw.host_dma        = dma_slab;
    bthw.host_iova_base  = 0x0000000A80000000ULL;
    bthw.host_dma_size   = dma_bytes;
    bthw.rti_sim_enabled = true;

    brcm_device_t btdev;
    CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_BT,
                           BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                           &g_mock_bt_ops, &bthw) == BRCM_OK);
    /* Upstream Linux hci_bcm4377.c (commit 08c22b522620): only BCM4387 sets
     * clear_pciecfg_subsystem_ctrl_bit19; BCM4388 PRESERVES BIT(19) and sets BIT(16)! */
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT19) != 0U);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, bthw.host_iova_base, dma_bytes) == BRCM_OK);

    brcm_bt_config_t cfg;
    brcm_bt_default_config(&cfg);
    cfg.enable_sco = true;

    brcm_bt_pcie_t bt;
    CHECK(brcm_bt_init(&bt, &btdev, &pool, &cfg) == BRCM_OK);
    /* Verify brcm_bt_verify_windows preserves BIT(19) on BCM4388 without spurious reprogram */
    bt.windows_reprogrammed = false;
    CHECK(brcm_bt_verify_windows(&bt) == BRCM_OK);
    CHECK(!bt.windows_reprogrammed);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT19) != 0U);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);
    /* Verify brcm_bt_verify_windows DOES reprogram if BIT(16) is lost, while keeping BIT(19) */
    bthw.subsys_ctrl &= ~BRCM_BT_SUBSYSTEM_CTRL_BIT16;
    bt.windows_reprogrammed = false;
    CHECK(brcm_bt_verify_windows(&bt) == BRCM_OK);
    CHECK(bt.windows_reprogrammed);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT19) != 0U);
    CHECK((bthw.subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);
    uint32_t bs = 0U, rti = 0U;
    CHECK(brcm_bt_rti_boot(&bt, bthw.host_iova_base + 0x40000U, 4096U, 100U, &bs, &rti) == BRCM_OK);
    CHECK(bs == 2U && rti == 2U);
    CHECK(brcm_bt_setup_rings(&bt, 100U) == BRCM_OK);

    /* Inject D2H HFP/SCO audio packet directly into SCO_D2H ring */
    uint8_t sco_raw[3U + 48U];
    brcm_put_le16(sco_raw + 0U, 0x0042U); /* SCO connection handle */
    sco_raw[2] = 48U;
    for (uint8_t i = 0U; i < 48U; i++) {
        sco_raw[3U + i] = (uint8_t)(0x30U + i);
    }
    mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_SCO_D2H, sco_raw, (uint16_t)sizeof(sco_raw));

    /* Poll into sco_q, verify brcm_bt_has_pending_completions() & brcm_bt_peek_sco_len()! */
    CHECK(brcm_bt_poll_completions(&bt) >= 1U);
    CHECK(bt.sco_q_count == 1U);
    CHECK(brcm_bt_has_pending_completions(&bt));
    uint16_t peek_len = 0U;
    CHECK(brcm_bt_peek_sco_len(&bt, &peek_len) && peek_len == (3U + 48U));

    uint16_t rx_h = 0U;
    uint8_t  rx_len = 0U;
    uint8_t  rx_buf[64];
    CHECK(brcm_bt_sco_rx(&bt, &rx_h, rx_buf, sizeof(rx_buf), &rx_len) == BRCM_OK);
    CHECK(rx_h == 0x0042U && rx_len == 48U && memcmp(rx_buf, sco_raw + 3U, 48U) == 0);
    CHECK(!brcm_bt_peek_sco_len(&bt, &peek_len));

    /* Warm D0 retention: suspend_retain -> QUIESCE; resume_check -> OK + AWAKE */
    CHECK(brcm_bt_suspend_retain(&bt) == BRCM_OK);
    CHECK(bthw.sleep_ctrl == BRCM_BT_SLEEP_QUIESCE);
    CHECK(bt.rings_ready);
    CHECK(brcm_bt_resume_check(&bt) == BRCM_OK);
    CHECK(bthw.sleep_ctrl == BRCM_BT_SLEEP_AWAKE);

    /* PCIe link drop across Dx -> resume_check returns BRCM_ERR_NOT_READY (triggers cold reload) */
    bthw.link_down = true;
    CHECK(brcm_bt_resume_check(&bt) == BRCM_ERR_NOT_READY);
    bthw.link_down = false;

    /* Firmware RTI reset across Dx -> resume_check returns BRCM_ERR_NOT_READY */
    bthw.bar2_bootstage = 0U;
    CHECK(brcm_bt_resume_check(&bt) == BRCM_ERR_NOT_READY);
    bthw.bar2_bootstage = 2U;

    CHECK(brcm_bt_shutdown(&bt) == BRCM_OK);
    free(dma_slab);
    printf("  [PASS] M7 BT SCO RX (0x03), warm D0 retention, 4388c2 prefix & kos-X0 verified.\n");
}

/* ==========================================================================
 * Test 28: Milestone M7 - Windows WiFiCx / BTHX / INF / vcxproj Contract Audit
 * ========================================================================== */

static char *test_slurp_file(const char *rel_path)
{
    FILE *f = fopen(rel_path, "rb");
    if (f == NULL) {
        char alt[256];
        int n = snprintf(alt, sizeof(alt), "drivers/apple-wlan-bt/%s", rel_path);
        if (n > 0 && (size_t)n < sizeof(alt)) {
            f = fopen(alt, "rb");
        }
    }
    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || sz > 2 * 1024 * 1024L) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1U);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(buf, 1U, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    return buf;
}

static void test_m7_windows_source_and_packaging_contracts(void)
{
    printf("[TEST 28] M7 Windows WiFiCx/BTHX capabilities, handlers, INF & vcxproj contracts...\n");

    char *wlan_src = test_slurp_file("win/apple_wlan_wificx.c");
    CHECK(wlan_src != NULL);
    CHECK(strstr(wlan_src, "devCaps.SAEAuthenticationSupported  = FALSE;") != NULL);
    CHECK(strstr(wlan_src, "devCaps.ActionFramesSupported       = FALSE;") != NULL);
    CHECK(strstr(wlan_src, "DOT11_AUTH_ALGO_RSNA_PSK") != NULL);
    CHECK(strstr(wlan_src, "DOT11_CIPHER_ALGO_CCMP") != NULL);
    CHECK(strstr(wlan_src, "DOT11_CIPHER_ALGO_BIP") != NULL);
    CHECK(strstr(wlan_src, "WIFI_BAND_INFO bandList[2];") != NULL);
    CHECK(strstr(wlan_src, "AppleWlanEvtQueueStart") != NULL);
    CHECK(strstr(wlan_src, "AppleWlanEvtRxQueueCleanup") != NULL);
    CHECK(strstr(wlan_src, "EapolTxM4Count") != NULL);
    CHECK(strstr(wlan_src, "AddKeyWaitMs") != NULL);
    CHECK(strstr(wlan_src, "WifiDeviceSetWiFiDirectCapabilities") == NULL);
    CHECK(strstr(wlan_src, "brcm_pcie_flr(&devCtx->BrcmDev)") != NULL);
    CHECK(strstr(wlan_src, "WDI_SET_SAE_AUTH_PARAMS") != NULL);
    CHECK(strstr(wlan_src, "WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_ROAM") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_START_AP") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_STOP_AP") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_SEND_AP_ASSOC_RESP") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_P2P_LISTEN") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_SEND_ACTION_FRAME") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_PNO_START") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_WOL_ADD") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_SET_POWER_DX") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_SET_PM") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_ABORT_SCAN") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_WORK_ROAM_SYNC") != NULL);
    CHECK(strstr(wlan_src, "PowerSaveMode") != NULL);
    CHECK(strstr(wlan_src, "EnableDiagRegistry") != NULL);
    CHECK(strstr(wlan_src, "WlanSetFwReadySerialized") != NULL);
    CHECK(strstr(wlan_src, "APPLE_WLAN_BLOB_CHUNK_POLL_LIMIT") != NULL);
    CHECK(strstr(wlan_src, "BRCM_PCIE2_MB_INT_FN0") != NULL);
    CHECK(strstr(wlan_src, "brcm_msgbuf_check_s0ix_alive") != NULL);
    free(wlan_src);

    char *bt_src = test_slurp_file("win/apple_bt_pcie.c");
    CHECK(bt_src != NULL);
    CHECK(strstr(bt_src, "APPLE_BT_HCI_PKT_SCO_DATA") != NULL);
    CHECK(strstr(bt_src, "PendingScoReadQueue") != NULL);
    CHECK(strstr(bt_src, "PendingWriteQueue") != NULL);
    CHECK(strstr(bt_src, "brcm_bt_peek_event_len(") != NULL);
    CHECK(strstr(bt_src, "EnableDiagRegistry") != NULL);
    CHECK(strstr(bt_src, "BtTryCompleteOneScoRead") != NULL);
    CHECK(strstr(bt_src, "brcm_bt_sco_rx(") != NULL);
    CHECK(strstr(bt_src, "brcm_bt_suspend_retain(") != NULL);
    CHECK(strstr(bt_src, "brcm_bt_resume_check(") != NULL);
    free(bt_src);

    char *wlan_inf = test_slurp_file("win/AppleWlanBt.inf");
    CHECK(wlan_inf != NULL);
    CHECK(strstr(wlan_inf, "12/15/2026,1.0.0.36") != NULL);
    CHECK(strstr(wlan_inf, "PCI\\VEN_14E4&DEV_4434") != NULL);
    CHECK(strstr(wlan_inf, "PCI\\VEN_14E4&DEV_5F72") != NULL);
    free(wlan_inf);

    char *wlan_proj = test_slurp_file("win/AppleWlanBt.vcxproj");
    CHECK(wlan_proj != NULL);
    CHECK(strstr(wlan_proj, "<TimeStamp>1.0.0.36</TimeStamp>") != NULL);
    CHECK(strstr(wlan_proj, "/Qvec-") != NULL);
    free(wlan_proj);

    char *bt_inf = test_slurp_file("win_bt/AppleBt.inf");
    CHECK(bt_inf != NULL);
    CHECK(strstr(bt_inf, "12/15/2026,1.0.0.25") != NULL);
    CHECK(strstr(bt_inf, "PCI\\VEN_14E4&DEV_5F72") != NULL);
    free(bt_inf);

    char *bt_proj = test_slurp_file("win_bt/AppleBt.vcxproj");
    CHECK(bt_proj != NULL);
    CHECK(strstr(bt_proj, "<TimeStamp>1.0.0.25</TimeStamp>") != NULL);
    CHECK(strstr(bt_proj, "/Qvec-") != NULL);
    free(bt_proj);

    printf("  [PASS] M7 Windows WiFiCx/BTHX capabilities, handlers, INF & vcxproj contracts verified.\n");
}

/* ==========================================================================
 * Test 29: Live Mac16,13 (M4 Air) BCM4388C2 Silicon Bringup, SYSMEM Rev 12,
 *          EROM 0x00200000/0x002E0000, ARMCA7 ROM-at-0, .sig rTLV & BT 5s
 * ========================================================================== */

static void test_bcm4388_c2_live_silicon_m4_air_boot_and_erom(void)
{
    printf("[TEST 29] Live Mac16,13 BCM4388C2 EROM 0x200000+0x2E0000, SYSMEM r12, CA7 & .sig...\n");

    const size_t dma_bytes = 512U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    /* 1. Full live Mac16,13 BCM4388C2 EROM + SYSMEM rev 12 (nrb=4 ROM banks + 23*128K RAM = 0x2E0000) */
    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id                 = BRCM_CHIP_ID_4388;
    hw.chip_rev                = 4U; /* C2 */
    hw.tcm_base                = 0x00200000U;
    hw.tcm_size                = 0x002E0000U;
    hw.tcm                     = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma                = dma_slab;
    hw.host_iova_base          = 0x0000000880000000ULL;
    hw.host_dma_size           = dma_bytes;
    hw.auto_boot_fw            = true;
    hw.enable_erom             = true;
    hw.erom_base               = 0x18105000U;
    hw.arm_base                = 0x18020000U;
    hw.arm_wrap_base           = 0x18120000U;
    hw.pcie2_base              = 0x18001000U;
    hw.sysmem_base             = 0x18024000U;
    hw.sysmem_wrap_base        = 0x18124000U;
    hw.sysmem_rev              = 12U; /* 0x0c */
    hw.sysmem_rom_banks        = 4U;  /* 4 ROM banks skipped cleanly */
    hw.sysmem_bank_count       = 23U; /* 23 * 128 KiB = 0x002E0000 (2.875 MiB) */
    hw.use_sysmem_bankinfos    = true;
    for (uint32_t i = 0U; i < 4U; i++) {
        hw.sysmem_bankinfos[i] = 63U; /* 512 KiB ROM banks MUST be skipped */
    }
    for (uint32_t i = 0U; i < 23U; i++) {
        hw.sysmem_bankinfos[4U + i] = 15U; /* (15 + 1) * 8192 = 128 KiB */
    }
    hw.d11_wrap_base           = 0x18121000U;
    hw.d11_wrap_base2          = 0x18122000U;
    hw.d11_wrap_base3          = 0x18123000U;
    hw.d11_ioctrl              = BRCM_D11_IOCTL_PHYRESET;
    hw.d11_2_ioctrl            = BRCM_D11_IOCTL_PHYRESET;
    hw.d11_3_ioctrl            = BRCM_D11_IOCTL_PHYRESET;
    hw.reject_bar2_zero_writes = true;
    hw.reject_legacy_wrap_win  = true;
    hw.reject_bar3_cfg_on_rev64 = true;
    CHECK(hw.tcm != NULL);

    /* Exact Mac16,13 BCM4388C2 EROM cores from Run #19 silicon read */
    size_t ew = 0U;
    /* 0x800 ChipCommon (rev 0x4b) */
    hw.erom_words[ew++] = (BRCM_CORE_ID_CHIPCOMMON << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (0x4BU << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x18000000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18100000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* 0x83C PCIe2 (rev 0x4a = 74, 64-bit) */
    hw.erom_words[ew++] = (BRCM_CORE_ID_PCIE2 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (0x4AU << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = BRCM_DMP_DESC_MASTER_PORT;
    hw.erom_words[ew++] = 0x18001000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18101000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* 0x847 ARMCA7 (rev 0x0b) */
    hw.erom_words[ew++] = (BRCM_CORE_ID_ARMCA7 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (0x0BU << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = BRCM_DMP_DESC_MASTER_PORT;
    hw.erom_words[ew++] = 0x18020000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18120000U | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;

    /* 0x812 D11 x3 (rev 0x57) */
    const uint32_t d11_b[3] = { 0x18021000U, 0x18022000U, 0x18023000U };
    const uint32_t d11_w[3] = { 0x18121000U, 0x18122000U, 0x18123000U };
    for (uint32_t d = 0U; d < 3U; d++) {
        hw.erom_words[ew++] = (BRCM_CORE_ID_80211 << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = (0x57U << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
        hw.erom_words[ew++] = BRCM_DMP_DESC_MASTER_PORT;
        hw.erom_words[ew++] = d11_b[d] | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                              (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
        hw.erom_words[ew++] = d11_w[d] | (BRCM_DMP_SLAVE_TYPE_MWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                              (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    }

    /* 0x849 SYSMEM (rev 0x0c): 2 MiB ROM @ 0x0 + 2.875 MiB RAM @ 0x200000 + reg/wrap */
    hw.erom_words[ew++] = (BRCM_CORE_ID_SYSMEM << BRCM_DMP_COMP_PARTNUM_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = (0x0CU << BRCM_DMP_COMP_REVISION_SHIFT) | BRCM_DMP_DESC_COMPONENT;
    hw.erom_words[ew++] = 0x00000000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_DESC << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x00200000U; /* 2 MiB ROM */
    hw.erom_words[ew++] = 0x00200000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_DESC << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x002E0000U; /* 2.875 MiB RAM (TCM) */
    hw.erom_words[ew++] = 0x18024000U | (BRCM_DMP_SLAVE_TYPE_SLAVE << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = 0x18124000U | (BRCM_DMP_SLAVE_TYPE_SWRAP << BRCM_DMP_SLAVE_TYPE_SHIFT) |
                          (BRCM_DMP_SLAVE_SIZE_4K << BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT) | BRCM_DMP_DESC_ADDRESS;
    hw.erom_words[ew++] = BRCM_DMP_DESC_EOT;
    hw.erom_count = ew;

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev.erom_probed && dev.cpu_type == BRCM_CPU_ARMCA7);
    CHECK(dev.pcie2_core_base == 0x18001000U && dev.pcie2_wrap_base == 0x18101000U);
    CHECK(dev.pcie2_rev == 74U && dev.pcie2_is_64);
    CHECK(dev.arm_core_base == 0x18020000U && dev.arm_wrap_base == 0x18120000U);
    CHECK(dev.d11_core_count == 3U && dev.d11_core_bases[2] == 0x18023000U);
    CHECK(dev.sysmem_core_base == 0x18024000U && dev.sysmem_wrap_base == 0x18124000U);
    CHECK(dev.sysmem_rev == 12U && dev.sysmem_has_rom0 && dev.skip_reset_vector);
    CHECK(dev.tcm_base == 0x00200000U && dev.tcm_size == 0x002E0000U);

    /* 2. EROM aperture fallback: when SYSMEM BANKINFO probe returns 0, EROM RAM aperture still sets 0x200000 + 0x2E0000 */
    hw.sysmem_bank_count = 0U;
    brcm_device_t dev_fallback;
    CHECK(brcm_device_init(&dev_fallback, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    CHECK(dev_fallback.tcm_base == 0x00200000U && dev_fallback.tcm_size == 0x002E0000U);
    hw.sysmem_bank_count = 23U;

    /* 3. Raw kos.trx (starts with 0xb90af237) + 204-byte Apple .sig rTLV + memmap + skip BAR2+0 boot */
    uint8_t kos_fw[256];
    memset(kos_fw, 0xA5, sizeof(kos_fw));
    brcm_put_le32(kos_fw, 0xB90AF237U); /* Real Apple kos.trx first vector word */
    uint8_t kos_sig[204];
    for (size_t i = 0U; i < sizeof(kos_sig); i++) {
        kos_sig[i] = (uint8_t)((i * 3U + 7U) & 0xFFU);
    }
    const char *kos_nv = "boardrev=0x1100\nboardtype=0x09c5\nmacaddr=a4:83:e7:16:13:01\n";
    uint8_t nv_scratch[512];
    brcm_fw_bundle_t bundle;
    memset(&bundle, 0, sizeof(bundle));
    bundle.fw_data           = kos_fw;
    bundle.fw_len            = sizeof(kos_fw);
    bundle.nvram_txt         = kos_nv;
    bundle.nvram_txt_len     = strlen(kos_nv);
    bundle.sig_data          = kos_sig;
    bundle.sig_len           = sizeof(kos_sig);
    bundle.nvram_scratch     = nv_scratch;
    bundle.nvram_scratch_cap = sizeof(nv_scratch);

    /* Plant non-zero stale pattern in unused middle TCM to prove zeroing runs cleanly */
    memset(hw.tcm + sizeof(kos_fw), 0xCC, 512U);

    brcm_pcie_shared_info_t shared;
    brcm_fw_boot_diag_t diag;
    CHECK(brcm_fw_stage_and_boot(&dev, &bundle, 50U, &shared, &diag) == BRCM_OK);
    CHECK(diag.has_sig);
    CHECK(hw.bar2_resetvec == 0U); /* BootROM @ 0x0 MUST NEVER be written! */
    CHECK(hw.seen_fw_first_word == 0xB90AF237U);

    /* All 3 D11 cores MUST be disabled/held in reset with PHYCLOCKEN (Asahi commit ab89bd729c3e) */
    CHECK((hw.d11_resetctl & BRCM_RESETCTL_RESET) != 0U);
    CHECK((hw.d11_2_resetctl & BRCM_RESETCTL_RESET) != 0U);
    CHECK((hw.d11_3_resetctl & BRCM_RESETCTL_RESET) != 0U);
    CHECK((hw.d11_ioctrl & BRCM_D11_IOCTL_PHYCLOCKEN) != 0U &&
          (hw.d11_ioctrl & BRCM_D11_IOCTL_PHYRESET) == 0U);

    /* Verify exact reverse-TLV chain below NVRAM (PRNG seed -> SIG -> VSTATUS -> MEMMAP -> END) */
    size_t nv_bin_len = 0U;
    CHECK(brcm_nvram_encode(kos_nv, strlen(kos_nv), nv_scratch, sizeof(nv_scratch), &nv_bin_len, NULL) == BRCM_OK);
    uint32_t cursor = hw.tcm_size - (uint32_t)nv_bin_len;
    /* PRNG seed (256B + 8B footer) */
    CHECK(brcm_get_le32(hw.tcm + cursor - 4U) == 0xFEEDC0DEU);
    CHECK(brcm_get_le32(hw.tcm + cursor - 8U) == 0x0100U);
    cursor -= (0x100U + 8U);
    /* SIG (204B + 8B footer) */
    uint32_t exp_sig_end = hw.tcm_base + cursor;
    CHECK(brcm_get_le32(hw.tcm + cursor - 4U) == 0xFEEDFE51U);
    CHECK(brcm_get_le32(hw.tcm + cursor - 8U) == (204U | ((204U ^ 0xFFFFU) << 16)));
    cursor -= (204U + 8U);
    uint32_t exp_sig_start = hw.tcm_base + cursor;
    CHECK(memcmp(hw.tcm + cursor, kos_sig, sizeof(kos_sig)) == 0);
    /* VSTATUS (0x28B + 8B footer) */
    uint32_t exp_vs_end = hw.tcm_base + cursor;
    CHECK(brcm_get_le32(hw.tcm + cursor - 4U) == 0xFEEDFE54U);
    cursor -= (0x28U + 8U);
    uint32_t exp_vs_start = hw.tcm_base + cursor;
    /* MEMMAP (88B + 8B footer) */
    CHECK(brcm_get_le32(hw.tcm + cursor - 4U) == 0xFEEDFE53U);
    cursor -= (88U + 8U);
    CHECK(brcm_get_le32(hw.tcm + cursor + 32U) == exp_vs_start);
    CHECK(brcm_get_le32(hw.tcm + cursor + 36U) == exp_vs_end);
    CHECK(brcm_get_le32(hw.tcm + cursor + 40U) == hw.tcm_base);
    CHECK(brcm_get_le32(hw.tcm + cursor + 44U) == hw.tcm_base + (uint32_t)sizeof(kos_fw));
    CHECK(brcm_get_le32(hw.tcm + cursor + 48U) == exp_sig_start);
    CHECK(brcm_get_le32(hw.tcm + cursor + 52U) == exp_sig_end);
    uint32_t exp_heap_start = ((hw.tcm_base + (uint32_t)sizeof(kos_fw) + 0x1000U + 3U) & ~3U);
    CHECK(brcm_get_le32(hw.tcm + cursor + 56U) == exp_heap_start);
    CHECK(brcm_get_le32(hw.tcm + cursor + 60U) == exp_heap_start + 0x10000U);
    /* END marker (0B + 8B footer) */
    CHECK(brcm_get_le32(hw.tcm + cursor - 4U) == 0xFEED0E2DU);
    CHECK(brcm_get_le32(hw.tcm + cursor - 8U) == (0U | (0xFFFFU << 16)));
    /* Verify middle TCM stale bytes were zeroed */
    for (size_t z = sizeof(kos_fw); z < sizeof(kos_fw) + 128U; z++) {
        CHECK(hw.tcm[z] == 0U);
    }

    /* 4. Source contract checks for BCM4388 .sig staging & BT >= 5000 ms boot timeout */
    char *wlan_src = test_slurp_file("win/apple_wlan_wificx.c");
    CHECK(wlan_src != NULL);
    CHECK(strstr(wlan_src, "BRCM_FW_BLOB_WLAN_SIG") != NULL);
    CHECK(strstr(wlan_src, "bundle.sig_data") != NULL);
    free(wlan_src);

    char *bt_src = test_slurp_file("win/apple_bt_pcie.c");
    CHECK(bt_src != NULL);
    CHECK(strstr(bt_src, "DevCtx->DeviceId == BRCM_PCI_DEV_BCM4388_BT") != NULL);
    CHECK(strstr(bt_src, "BRCM_BT_BOOT_TIMEOUT_MS") != NULL);
    free(bt_src);

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] Live Mac16,13 BCM4388C2 EROM/SYSMEM r12/CA7/.sig/BT 5s timeout verified.\n");
}

static void test_bcm4388_scan_ver_v3_v4_and_join_ver_v2(void)
{
    printf("[TEST 30] BCM4388C2 scan_ver/escan v3/v4 & versioned join_ver/ext_join v2...\n");

    /* 1. scan_ver parser: modern 6B versioned header {ver=1, len=6, major=1..4} + legacy */
    {
        const uint8_t sv3[6] = { 0x01U, 0x00U, 0x06U, 0x00U, 0x03U, 0x00U };
        const uint8_t sv4[6] = { 0x01U, 0x00U, 0x06U, 0x00U, 0x04U, 0x00U };
        const uint8_t sv2[6] = { 0x01U, 0x00U, 0x06U, 0x00U, 0x02U, 0x00U };
        const uint8_t sv_raw3[4] = { 0x03U, 0x00U, 0x00U, 0x00U };
        const uint8_t sv_bad[6]  = { 0x01U, 0x00U, 0x06U, 0x00U, 0x09U, 0x00U };
        CHECK(brcm_msgbuf_parse_scan_ver(0, sv2, sizeof(sv2)) == 2U);
        CHECK(brcm_msgbuf_parse_scan_ver(0, sv3, sizeof(sv3)) == 3U);
        CHECK(brcm_msgbuf_parse_scan_ver(0, sv4, sizeof(sv4)) == 4U);
        CHECK(brcm_msgbuf_parse_scan_ver(0, sv_raw3, sizeof(sv_raw3)) == 3U);
        CHECK(brcm_msgbuf_parse_scan_ver(0, sv_bad, sizeof(sv_bad)) == 0U);
        CHECK(brcm_msgbuf_parse_scan_ver(BRCM_BCME_UNSUPPORTED, sv4, sizeof(sv4)) == 0U);
    }

    /* 2. join_ver parser: modern 8B {ver=1, len=8, major=0/1/2, pad[2]} */
    {
        const uint8_t jv0[8] = { 0x01U, 0x00U, 0x08U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U };
        const uint8_t jv1[8] = { 0x01U, 0x00U, 0x08U, 0x00U, 0x01U, 0x00U, 0x00U, 0x00U };
        const uint8_t jv2[8] = { 0x01U, 0x00U, 0x08U, 0x00U, 0x02U, 0x00U, 0x00U, 0x00U };
        CHECK(brcm_msgbuf_parse_join_ver(0, jv0, sizeof(jv0)) == 0U);
        CHECK(brcm_msgbuf_parse_join_ver(0, jv1, sizeof(jv1)) == 1U);
        CHECK(brcm_msgbuf_parse_join_ver(0, jv2, sizeof(jv2)) == 2U);

        brcm_join_op_kind_t plan[8];
        size_t n2 = brcm_msgbuf_build_join_plan(2U, true, plan, 8U);
        CHECK(n2 == 6U);
        CHECK(plan[0] == BRCM_JOIN_OP_EXT_V2_ALLCH);
        CHECK(plan[1] == BRCM_JOIN_OP_EXT_V2_CH);
        CHECK(plan[2] == BRCM_JOIN_OP_EXT_V1_ALLCH);
        CHECK(plan[3] == BRCM_JOIN_OP_SSID_V1);
        CHECK(plan[4] == BRCM_JOIN_OP_EXT_V0_ALLCH);
        CHECK(plan[5] == BRCM_JOIN_OP_SSID_V0);
    }

    /* 3. Wire layout verification for escan v3, escan v4 & ext_join v2 */
    const size_t dma_bytes = 2U * 1024U * 1024U;
    uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

    mock_wlan_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.chip_id            = BRCM_CHIP_ID_4388;
    hw.chip_rev           = 6U;
    hw.tcm_base           = 0x00200000U;
    hw.tcm_size           = 0x002E0000U;
    hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
    hw.host_dma           = dma_slab;
    hw.host_iova_base     = MOCK_IOVA_BASE;
    hw.host_dma_size      = dma_bytes;
    hw.auto_boot_fw       = true;
    hw.msgbuf_sim_enabled = true;
    CHECK(hw.tcm != NULL);

    brcm_device_t dev;
    CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN,
                           0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);
    uint8_t raw_fw[64];
    memset(raw_fw, 0x55, sizeof(raw_fw));
    brcm_put_le32(raw_fw, 0xEA000008U);
    brcm_fw_image_t fw_img;
    CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
    uint8_t nv_blob[128];
    size_t nv_len = 0U;
    CHECK(brcm_nvram_encode("macaddr=56:81:21:91:0a:11\n", 26U, nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
    brcm_pcie_shared_info_t shared;
    CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);
    brcm_dma_pool_t pool;
    CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
    brcm_msgbuf_t mb;
    CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

    const uint8_t *req_slot0 = (const uint8_t *)mb.ioctl_req_dma.vaddr;
    uint16_t tid = 0U;
    brcm_ioctl_result_t ires;

    /* 3a. scan_ver GET IOVAR */
    CHECK(brcm_msgbuf_cmd_get_scan_ver(&mb, 0U, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "scan_ver") == 0);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 3b. escan v3 (all regulatory channels, active -> 8 + 72 + 36 = 116B payload) */
    brcm_scan_params_t scan;
    memset(&scan, 0, sizeof(scan));
    scan.scan_type      = 0U;
    scan.active_time_ms = 40U;
    CHECK(brcm_msgbuf_escan_start_ver(&mb, 0U, &scan, 7U, BRCM_ESCAN_REQ_VERSION_V3, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "escan") == 0);
    {
        const uint8_t *p = req_slot0 + 6U;
        CHECK(brcm_get_le32(p + 0U) == 3U);
        CHECK(brcm_get_le16(p + 4U) == BRCM_WL_SCAN_ACTION_START);
        CHECK(brcm_get_le16(p + 6U) == 7U);
        CHECK(brcm_get_le16(p + 8U) == 3U);
        CHECK(brcm_get_le16(p + 10U) == 108U); /* 72 + 36 */
        CHECK(brcm_get_le32(p + 64U) == 40U);  /* active_time */
        CHECK(brcm_get_le32(p + 76U) == (1U << 16));
    }
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 3c. escan v4 (inserts scan_type_ext @ +60 -> 8 + 76 + 36 = 120B payload) */
    CHECK(brcm_msgbuf_escan_start_ver(&mb, 0U, &scan, 8U, BRCM_ESCAN_REQ_VERSION_V4, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "escan") == 0);
    {
        const uint8_t *p = req_slot0 + 6U;
        CHECK(brcm_get_le32(p + 0U) == 4U);
        CHECK(brcm_get_le16(p + 4U) == BRCM_WL_SCAN_ACTION_START);
        CHECK(brcm_get_le16(p + 6U) == 8U);
        CHECK(brcm_get_le16(p + 8U) == 4U);
        CHECK(brcm_get_le16(p + 10U) == 112U); /* 76 + 36 */
        CHECK(brcm_get_le32(p + 60U) == 0U);   /* scan_type_ext = 0 */
        CHECK(brcm_get_le32(p + 64U) == 0xFFFFFFFFU); /* nprobes = -1 */
        CHECK(brcm_get_le32(p + 68U) == 40U);  /* active_time */
        CHECK(brcm_get_le32(p + 80U) == (1U << 16));
    }
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 3d. ext_join v2 (82 bytes with ml_assoc_scan_params @ +72 and chanspec @ +80) */
    brcm_connect_params_t conn;
    memset(&conn, 0, sizeof(conn));
    memcpy(conn.ssid, "Wifi6E_M4", 9U);
    conn.ssid_len = 9U;
    conn.chanspec = brcm_chanspec_encode(BRCM_WDI_BAND_ID_6000, 37U, 20U);
    CHECK(brcm_msgbuf_cmd_join_op(&mb, &conn, BRCM_JOIN_OP_EXT_V2_CH, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "join") == 0);
    {
        const uint8_t *p = req_slot0 + 5U;
        CHECK(brcm_get_le16(p + 0U) == 2U);
        CHECK(brcm_get_le32(p + 4U) == 9U);
        CHECK(memcmp(p + 8U, "Wifi6E_M4", 9U) == 0);
        CHECK(brcm_get_le16(p + 60U) == 2U);   /* assoc_v2.version = 2 */
        CHECK(brcm_get_le32(p + 72U) == 0U);   /* ml_assoc_scan_params */
        CHECK(brcm_get_le32(p + 76U) == 1U);   /* chanspec_num = 1 */
        CHECK(brcm_get_le16(p + 80U) == conn.chanspec);
    }
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

    /* 3e. event_msgs_ext (bcmdhd eventmsgs_ext_t {ver=1, cmd=SET_MASK(3), len, maxget=0, mask}) */
    CHECK(brcm_msgbuf_enable_events_ex(&mb, 0U, true, 32U, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "event_msgs_ext") == 0);
    {
        const uint8_t *p = req_slot0 + 15U; /* "event_msgs_ext\0" */
        CHECK(p[0] == 1U && p[1] == 3U && p[2] == 32U && p[3] == 0U);
        CHECK((p[4 + (BRCM_EV_ESCAN_RESULT >> 3)] & (1U << (BRCM_EV_ESCAN_RESULT & 7U))) != 0U);
        CHECK((p[4 + (BRCM_EV_LINK >> 3)] & (1U << (BRCM_EV_LINK & 7U))) != 0U);
    }
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    CHECK(brcm_msgbuf_enable_events_ex(&mb, 0U, false, 27U, &tid) == BRCM_OK);
    CHECK(strcmp((const char *)req_slot0, "event_msgs") == 0);
    CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);
    CHECK(brcm_msgbuf_enable_events_ex(&mb, 0U, true, 65U, &tid) == BRCM_ERR_INVALID_ARG);

    /* 4. Source contract: RX queue handle survives EvtPacketQueueCancel (NetAdapterCx restart)
     *    and is cleared only by the queue object's EvtCleanupCallback. */
    {
        char *src = test_slurp_file("win/apple_wlan_wificx.c");
        CHECK(src != NULL);
        CHECK(strstr(src, "qAttrs.EvtCleanupCallback = AppleWlanEvtRxQueueCleanup;") != NULL);
        CHECK(strstr(src, "qCfg.EvtStart = AppleWlanEvtQueueStart;") != NULL);
        CHECK(strstr(src, "devCtx->RxQueueCancelled = TRUE;") != NULL);
        CHECK(strstr(src, "devCtx->RxQueue = WDF_NO_HANDLE;\n            }\n            WdfSpinLockRelease") == NULL);
        free(src);
    }

    free(hw.tcm);
    free(dma_slab);
    printf("  [PASS] BCM4388C2 scan_ver/escan v3/v4 & join_ver/ext_join v2 verified.\n");
}

/* ==========================================================================
 * Test 31: Online Gaming Latency, Stability & Kernel Safety P0/P1 Fixes
 * ========================================================================== */

static uint32_t g_test31_barrier_count = 0U;
static void test31_counting_barrier(void *ctx)
{
    (void)ctx;
    g_test31_barrier_count++;
}

static void test_gaming_latency_p0_p1_fixes(void)
{
    printf("[TEST 31] Gaming latency P0/P1: WLC_SET_PM, roam_off, split-scan, repost leaks, has_sig & BT batching...\n");

    /* 1. Aligned 64-bit brcm_memzero / brcm_memcpy stress across all alignments and lengths */
    {
        uint8_t src_buf[200];
        uint8_t dst_buf[200];
        for (size_t i = 0U; i < sizeof(src_buf); i++) {
            src_buf[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
        }
        for (size_t so = 0U; so < 8U; so++) {
            for (size_t doff = 0U; doff < 8U; doff++) {
                const size_t lens[] = { 0U, 1U, 2U, 3U, 4U, 7U, 8U, 9U, 15U, 16U, 31U, 64U, 129U, 137U };
                for (size_t li = 0U; li < sizeof(lens) / sizeof(lens[0]); li++) {
                    size_t len = lens[li];
                    memset(dst_buf, 0xCC, sizeof(dst_buf));
                    brcm_memcpy(dst_buf + 8U + doff, src_buf + 8U + so, len);
                    for (size_t k = 0U; k < 8U + doff; k++) {
                        CHECK(dst_buf[k] == 0xCCU);
                    }
                    CHECK(memcmp(dst_buf + 8U + doff, src_buf + 8U + so, len) == 0);
                    for (size_t k = 8U + doff + len; k < sizeof(dst_buf); k++) {
                        CHECK(dst_buf[k] == 0xCCU);
                    }

                    brcm_memzero(dst_buf + 8U + doff, len);
                    for (size_t k = 0U; k < 8U + doff; k++) {
                        CHECK(dst_buf[k] == 0xCCU);
                    }
                    for (size_t k = 0U; k < len; k++) {
                        CHECK(dst_buf[8U + doff + k] == 0U);
                    }
                    for (size_t k = 8U + doff + len; k < sizeof(dst_buf); k++) {
                        CHECK(dst_buf[k] == 0xCCU);
                    }
                }
            }
        }
    }

    /* 2. P0-1 WDI_SET_POWER_STATE TLV (0x0044) parser */
    {
        uint8_t ptlv[16];
        uint8_t ps_val[4];
        uint32_t out_ps = 0U;

        brcm_put_le32(ps_val, 1U); /* D0 */
        size_t p = test_append_wdi_tlv(ptlv, sizeof(ptlv), 0U, BRCM_WDI_TLV_POWER_STATE, ps_val, 4U);
        CHECK(brcm_wdi_parse_power_state_req(ptlv, p, &out_ps) == BRCM_OK && out_ps == 1U);

        brcm_put_le32(ps_val, 4U); /* D3 */
        p = test_append_wdi_tlv(ptlv, sizeof(ptlv), 0U, BRCM_WDI_TLV_POWER_STATE, ps_val, 4U);
        CHECK(brcm_wdi_parse_power_state_req(ptlv, p, &out_ps) == BRCM_OK && out_ps == 4U);

        CHECK(brcm_wdi_parse_power_state_req(ptlv, 2U, &out_ps) == BRCM_ERR_INVALID_ARG);
        {
            uint8_t other_tlv[8];
            size_t op = test_append_wdi_tlv(other_tlv, sizeof(other_tlv), 0U, 0x0099U, ps_val, 4U);
            CHECK(brcm_wdi_parse_power_state_req(other_tlv, op, &out_ps) == BRCM_ERR_BAD_FORMAT);
        }
        CHECK(brcm_wdi_parse_power_state_req(NULL, 0U, &out_ps) == BRCM_ERR_INVALID_ARG);
    }

    /* 3. WLAN MsgBuf tests: WLC_SET_PM, roam_off + BRCM_EV_ROAM, split-channel escan + abort,
     *    IOCTLRESP/EVENT_BUF/RXBUF leak prevention, and batched TX/RX barrier counts */
    {
        const size_t dma_bytes = 2U * 1024U * 1024U;
        uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

        mock_wlan_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        hw.chip_id            = BRCM_CHIP_ID_4388;
        hw.chip_rev           = 4U;
        hw.tcm_base           = 0x00200000U;
        hw.tcm_size           = 0x002E0000U;
        hw.tcm                = (uint8_t *)calloc(1U, hw.tcm_size);
        hw.host_dma           = dma_slab;
        hw.host_iova_base     = MOCK_IOVA_BASE;
        hw.host_dma_size      = dma_bytes;
        hw.auto_boot_fw       = true;
        hw.msgbuf_sim_enabled = true;
        CHECK(hw.tcm != NULL);

        brcm_bus_ops_t counting_ops = g_mock_wlan_ops;
        counting_ops.barrier = test31_counting_barrier;

        brcm_device_t dev;
        CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN,
                               0x10000U, 0x1000000U, &counting_ops, &hw) == BRCM_OK);

        uint8_t raw_fw[64];
        memset(raw_fw, 0x55, sizeof(raw_fw));
        brcm_put_le32(raw_fw, 0xEA000008U);
        brcm_fw_image_t fw_img;
        CHECK(brcm_fw_parse_image(raw_fw, sizeof(raw_fw), &fw_img) == BRCM_OK);
        uint8_t nv_blob[128];
        size_t nv_len = 0U;
        CHECK(brcm_nvram_encode("macaddr=56:81:21:91:0a:31\n", 26U,
                                nv_blob, sizeof(nv_blob), &nv_len, NULL) == BRCM_OK);
        brcm_pcie_shared_info_t shared;
        CHECK(brcm_fw_upload_and_boot(&dev, &fw_img, nv_blob, nv_len, 50U, &shared) == BRCM_OK);

        brcm_dma_pool_t pool;
        CHECK(brcm_dma_pool_init(&pool, dma_slab, hw.host_iova_base, dma_bytes) == BRCM_OK);
        brcm_msgbuf_t mb;
        CHECK(brcm_msgbuf_init(&mb, &dev, &shared, &pool, NULL) == BRCM_OK);

        const uint8_t *req_slot0 = (const uint8_t *)mb.ioctl_req_dma.vaddr;
        uint16_t tid = 0U;
        brcm_ioctl_result_t ires;

        /* 3a. P0-1: BRCM_WLC_SET_PM (86U) for PM_OFF(0), PM_MAX(1), PM_FAST(2) & invalid(3) */
        CHECK(BRCM_WLC_SET_PM == 86U);
        CHECK(brcm_msgbuf_cmd_set_pm(&mb, 0U, BRCM_PM_OFF, &tid) == BRCM_OK);
        CHECK(hw.last_ioctl_cmd == BRCM_WLC_SET_PM);
        CHECK(brcm_get_le32(req_slot0) == BRCM_PM_OFF);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_cmd_set_pm(&mb, 0U, BRCM_PM_FAST, &tid) == BRCM_OK);
        CHECK(hw.last_ioctl_cmd == BRCM_WLC_SET_PM);
        CHECK(brcm_get_le32(req_slot0) == BRCM_PM_FAST);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_cmd_set_pm(&mb, 0U, BRCM_PM_MAX, &tid) == BRCM_OK);
        CHECK(brcm_get_le32(req_slot0) == BRCM_PM_MAX);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_cmd_set_pm(&mb, 0U, 3U, &tid) == BRCM_ERR_INVALID_ARG);

        /* 3b. P0-2: BRCM_EV_ROAM (19U) enabled in BOTH event_msgs and event_msgs_ext */
        CHECK(BRCM_EV_ROAM == 19U);
        CHECK(brcm_msgbuf_enable_events(&mb, 0U, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "event_msgs") == 0);
        CHECK((req_slot0[11U + (BRCM_EV_ROAM >> 3)] & (1U << (BRCM_EV_ROAM & 7U))) != 0U);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_enable_events_ex(&mb, 0U, true, 32U, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "event_msgs_ext") == 0);
        CHECK((req_slot0[15U + 4U + (BRCM_EV_ROAM >> 3)] & (1U << (BRCM_EV_ROAM & 7U))) != 0U);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* 3c. P0-3: Split-channel connected scan limits across escan v1..v4 + escan abort */
        brcm_scan_params_t cscan;
        memset(&cscan, 0, sizeof(cscan));
        cscan.active_time_ms  = 500U;  /* Caller requested huge dwell -> must clamp to 25 ms */
        cscan.passive_time_ms = 1000U; /* Caller requested huge passive -> must clamp to 60 ms */
        cscan.home_time_ms    = 0U;    /* Unset (-1) -> must set to 60 ms */
        cscan.nprobes         = 4U;    /* Caller requested 4 -> must clamp to 1 */
        brcm_scan_apply_connected_limits(&cscan);
        CHECK(cscan.home_time_ms == 60U && cscan.active_time_ms == 25U &&
              cscan.passive_time_ms == 60U && cscan.nprobes == 1U);

        /* v1 */
        CHECK(brcm_msgbuf_escan_start_ver(&mb, 0U, &cscan, 11U, BRCM_ESCAN_REQ_VERSION_V1, &tid) == BRCM_OK);
        {
            const uint8_t *p = req_slot0 + 6U;
            CHECK(brcm_get_le32(p + 52U) == 1U);  /* nprobes */
            CHECK(brcm_get_le32(p + 56U) == 25U); /* active_time */
            CHECK(brcm_get_le32(p + 60U) == 60U); /* passive_time */
            CHECK(brcm_get_le32(p + 64U) == 60U); /* home_time */
        }
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* v2 */
        CHECK(brcm_msgbuf_escan_start_ver(&mb, 0U, &cscan, 12U, BRCM_ESCAN_REQ_VERSION_V2, &tid) == BRCM_OK);
        {
            const uint8_t *p = req_slot0 + 6U;
            CHECK(brcm_get_le32(p + 60U) == 1U);
            CHECK(brcm_get_le32(p + 64U) == 25U);
            CHECK(brcm_get_le32(p + 68U) == 60U);
            CHECK(brcm_get_le32(p + 72U) == 60U);
        }
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* v3 */
        CHECK(brcm_msgbuf_escan_start_ver(&mb, 0U, &cscan, 13U, BRCM_ESCAN_REQ_VERSION_V3, &tid) == BRCM_OK);
        {
            const uint8_t *p = req_slot0 + 6U;
            CHECK(brcm_get_le32(p + 60U) == 1U);
            CHECK(brcm_get_le32(p + 64U) == 25U);
            CHECK(brcm_get_le32(p + 68U) == 60U);
            CHECK(brcm_get_le32(p + 72U) == 60U);
        }
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* v4 */
        CHECK(brcm_msgbuf_escan_start_ver(&mb, 0U, &cscan, 14U, BRCM_ESCAN_REQ_VERSION_V4, &tid) == BRCM_OK);
        {
            const uint8_t *p = req_slot0 + 6U;
            CHECK(brcm_get_le32(p + 64U) == 1U);
            CHECK(brcm_get_le32(p + 68U) == 25U);
            CHECK(brcm_get_le32(p + 72U) == 60U);
            CHECK(brcm_get_le32(p + 76U) == 60U);
        }
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* escan abort across v2 and v4 */
        CHECK(brcm_msgbuf_escan_abort(&mb, 0U, 14U, BRCM_ESCAN_REQ_VERSION_V4, &tid) == BRCM_OK);
        CHECK(strcmp((const char *)req_slot0, "escan") == 0);
        CHECK(brcm_get_le32(req_slot0 + 6U + 0U) == 4U);
        CHECK(brcm_get_le16(req_slot0 + 6U + 4U) == BRCM_WL_SCAN_ACTION_ABORT);
        CHECK(brcm_get_le16(req_slot0 + 6U + 6U) == 14U);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        CHECK(brcm_msgbuf_escan_abort(&mb, 0U, 12U, BRCM_ESCAN_REQ_VERSION_V2, &tid) == BRCM_OK);
        CHECK(brcm_get_le32(req_slot0 + 6U + 0U) == 2U);
        CHECK(brcm_get_le16(req_slot0 + 6U + 4U) == BRCM_WL_SCAN_ACTION_ABORT);
        CHECK(brcm_get_le16(req_slot0 + 6U + 6U) == 12U);
        CHECK(brcm_msgbuf_ioctl_poll_complete(&mb, &ires, NULL, 0U) == BRCM_OK);

        /* 3d. P0-4: IOCTLRESP_BUF_POST leak prevention on matched < 0 AND resp_len > MAX */
        {
            uint32_t before_resp_cnt = hw.ioctlresp_count;
            uint8_t cmplt[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
            memset(cmplt, 0, sizeof(cmplt));
            cmplt[0] = BRCM_MSGTYPE_IOCTL_CMPLT;
            brcm_put_le32(cmplt + 4U, BRCM_MSGBUF_IOCTLRESP_PKT_BASE + 2U);
            brcm_put_le16(cmplt + 8U, 0U);
            brcm_put_le16(cmplt + 12U, 4U);
            brcm_put_le16(cmplt + 14U, 0xBEEFU); /* Unmatched trans_id! */
            brcm_put_le32(cmplt + 16U, BRCM_WLC_GET_VAR);
            mock_wlan_push_d2h(&hw, 0U, cmplt);

            brcm_ctrl_cmplt_kind_t kind = BRCM_CTRL_CMPLT_NONE;
            CHECK(brcm_msgbuf_ctrl_poll(&mb, &kind, &ires, NULL, 0U, NULL, 0U, NULL) == BRCM_ERR_MISMATCH);
            /* IOCTLRESP_BUF_POST MUST have been reposted (hw.ioctlresp_count incremented!) */
            CHECK(hw.ioctlresp_count == before_resp_cnt + 1U);
            CHECK(mb.ioctlresp_repost_mask == 0U);

            /* Now test oversized resp_len > BRCM_MSGBUF_MAX_IOCTL_BYTES with a matched trans_id */
            hw.msgbuf_sim_enabled = false; /* Manually inject completion */
            CHECK(brcm_msgbuf_cmd_set_pm(&mb, 0U, BRCM_PM_OFF, &tid) == BRCM_OK);
            hw.msgbuf_sim_enabled = true;
            /* Consume the submitted IOCTLPTR_REQ from mock H2D ring 0 without pushing mock reply */
            uint16_t h2d_w0 = mock_wlan_rd_idx(&hw, hw.h2d_w_idx_tcm_addr, 20U, 0U);
            mock_wlan_wr_idx(&hw, hw.h2d_r_idx_tcm_addr, 28U, 0U, h2d_w0);

            before_resp_cnt = hw.ioctlresp_count;
            memset(cmplt, 0, sizeof(cmplt));
            cmplt[0] = BRCM_MSGTYPE_IOCTL_CMPLT;
            brcm_put_le32(cmplt + 4U, BRCM_MSGBUF_IOCTLRESP_PKT_BASE + 3U);
            brcm_put_le16(cmplt + 8U, 0U);
            brcm_put_le16(cmplt + 12U, (uint16_t)(BRCM_MSGBUF_MAX_IOCTL_BYTES + 128U)); /* Oversized! */
            brcm_put_le16(cmplt + 14U, tid);
            brcm_put_le32(cmplt + 16U, BRCM_WLC_SET_PM);
            mock_wlan_push_d2h(&hw, 0U, cmplt);

            uint8_t dummy_out[16];
            CHECK(brcm_msgbuf_ctrl_poll(&mb, &kind, &ires, dummy_out, sizeof(dummy_out),
                                        NULL, 0U, NULL) == BRCM_ERR_BAD_FORMAT);
            /* Slot 3 MUST STILL have been reposted despite resp_len > MAX! */
            CHECK(hw.ioctlresp_count == before_resp_cnt + 1U);
            CHECK(mb.ioctlresp_repost_mask == 0U);
        }

        /* 3e. P0-4: RING_FULL deferred repost bitmask for BOTH IOCTLRESP_BUF_POST and EVENT_BUF_POST */
        {
            hw.msgbuf_sim_enabled = false; /* Freeze firmware consumer so H2D_CTRL_SUBMIT fills up */
            /* Advance H2D_CTRL_SUBMIT w_ptr until ring is completely full (depth - 1 slots) */
            brcm_ring_t *h2d0 = &mb.rings[BRCM_RING_H2D_CTRL_SUBMIT];
            uint16_t r0 = mock_wlan_rd_idx(&hw, hw.h2d_r_idx_tcm_addr, 28U, 0U);
            uint16_t full_w = (uint16_t)((r0 + h2d0->depth - 1U) % h2d0->depth);
            h2d0->w_ptr = full_w;
            mock_wlan_wr_idx(&hw, hw.h2d_w_idx_tcm_addr, 20U, 0U, full_w);

            /* Inject an unmatched IOCTL_CMPLT (slot 1) + an EVENT_CMPLT (slot 4) while ring is FULL */
            uint8_t cmplt[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
            memset(cmplt, 0, sizeof(cmplt));
            cmplt[0] = BRCM_MSGTYPE_IOCTL_CMPLT;
            brcm_put_le32(cmplt + 4U, BRCM_MSGBUF_IOCTLRESP_PKT_BASE + 1U);
            brcm_put_le16(cmplt + 12U, 4U);
            brcm_put_le16(cmplt + 14U, 0xDEADU);
            mock_wlan_push_d2h(&hw, 0U, cmplt);

            memset(cmplt, 0, sizeof(cmplt));
            cmplt[0] = BRCM_MSGTYPE_WL_EVENT;
            brcm_put_le32(cmplt + 4U, BRCM_MSGBUF_EVENT_PKT_BASE + 4U);
            brcm_put_le16(cmplt + 12U, 16U); /* event_data_len @ +12 */
            mock_wlan_push_d2h(&hw, 0U, cmplt);

            brcm_ctrl_cmplt_kind_t kind = BRCM_CTRL_CMPLT_NONE;
            uint8_t evt_out[64];
            size_t evt_len = 0U;
            CHECK(brcm_msgbuf_ctrl_poll(&mb, &kind, &ires, NULL, 0U, evt_out, sizeof(evt_out), &evt_len) == BRCM_ERR_MISMATCH);
            CHECK((mb.ioctlresp_repost_mask & (1U << 1U)) != 0U);

            CHECK(brcm_msgbuf_ctrl_poll(&mb, &kind, &ires, NULL, 0U, evt_out, sizeof(evt_out), &evt_len) == BRCM_OK);
            CHECK(kind == BRCM_CTRL_CMPLT_EVENT && evt_len == 16U);
            CHECK((mb.eventbuf_repost_mask & (1U << 4U)) != 0U);

            /* Now firmware drains H2D_CTRL_SUBMIT -> retry must repost BOTH slots cleanly! */
            mock_wlan_wr_idx(&hw, hw.h2d_r_idx_tcm_addr, 28U, 0U, full_w);
            hw.msgbuf_sim_enabled = true;
            hw.ioctlresp_count = 0U;
            hw.event_count     = 0U;
            uint32_t reposted = brcm_msgbuf_repost_pending_ctrl_bufs(&mb);
            CHECK(reposted == 2U);
            CHECK(mb.ioctlresp_repost_mask == 0U);
            CHECK(mb.eventbuf_repost_mask == 0U);
            CHECK(hw.ioctlresp_count == 1U && hw.ioctlresp_pktids[0] == BRCM_MSGBUF_IOCTLRESP_PKT_BASE + 1U);
            CHECK(hw.event_count == 1U && hw.event_pktids[0] == BRCM_MSGBUF_EVENT_PKT_BASE + 4U);
        }

        /* 3f. P0-4: RXBUF_POST tracker recovers overflow slots after H2D_RXPOST RING_FULL */
        {
            brcm_rx_repost_tracker_t trk;
            brcm_rx_repost_tracker_init(&trk);
            CHECK(trk.pending_count == 0U);

            const uint32_t slots[5] = { 0U, 63U, 64U, 255U, 511U };
            for (size_t i = 0U; i < 5U; i++) {
                brcm_rx_repost_tracker_mark(&trk, slots[i]);
            }
            /* Duplicate mark must not double-count */
            brcm_rx_repost_tracker_mark(&trk, 64U);
            CHECK(trk.pending_count == 5U);

            /* Leave room for only 2 items in H2D_RXPOST */
            hw.msgbuf_sim_enabled = false;
            brcm_ring_t *rxp = &mb.rings[BRCM_RING_H2D_RXPOST];
            uint16_t rx_r = mock_wlan_rd_idx(&hw, hw.h2d_r_idx_tcm_addr, 28U, 1U);
            uint16_t rx_w = (uint16_t)((rx_r + rxp->depth - 3U) % rxp->depth); /* 2 free slots */
            rxp->w_ptr = rx_w;
            mock_wlan_wr_idx(&hw, hw.h2d_w_idx_tcm_addr, 20U, 1U, rx_w);

            uint32_t r1 = brcm_rx_repost_tracker_retry(&trk, &mb, hw.host_iova_base + 0x100000ULL, 2048U, true);
            CHECK(r1 == 2U && trk.pending_count == 3U);

            /* Free all H2D_RXPOST slots and retry remaining 3 */
            mock_wlan_wr_idx(&hw, hw.h2d_r_idx_tcm_addr, 28U, 1U, rxp->w_ptr);
            hw.msgbuf_sim_enabled = true;
            hw.rx_posted_count = 0U;
            uint32_t r2 = brcm_rx_repost_tracker_retry(&trk, &mb, hw.host_iova_base + 0x100000ULL, 2048U, true);
            CHECK(r2 == 3U && trk.pending_count == 0U);
            CHECK(hw.rx_posted_count == 3U);
            CHECK(hw.rx_pktids[0] == 65U && hw.rx_pktids[1] == 256U && hw.rx_pktids[2] == 512U);
        }

        /* 3g. P1-9: Batched TX submit/reap & RX post/reap use O(1) barriers per burst */
        {
            hw.rx_posted_count = 0U; /* Disable mock TX->RX loopback for deterministic RX batch count */
            const uint8_t da[6] = { 0x10U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U };
            const uint8_t sa[6] = { 0x56U, 0x81U, 0x21U, 0x91U, 0x0AU, 0x31U };
            uint16_t flow_id = 0U;
            CHECK(brcm_msgbuf_flowring_create(&mb, &pool, 0U, da, sa, 0U, 64U, &flow_id) == BRCM_OK);
            brcm_ctrl_cmplt_kind_t ckind = BRCM_CTRL_CMPLT_NONE;
            (void)brcm_msgbuf_ctrl_poll(&mb, &ckind, NULL, NULL, 0U, NULL, 0U, NULL);
            CHECK(brcm_msgbuf_flowring_is_created(&mb, flow_id));

            uint8_t eth[64];
            memset(eth, 0xAB, sizeof(eth));
            memcpy(eth + 0U, da, 6U);
            memcpy(eth + 6U, sa, 6U);
            eth[12] = 0x08U; eth[13] = 0x00U;

            /* Submit 16 TX frames in a single batch -> ZERO barriers during submit_batch,
             * and only <= 2 barriers inside commit_tx (vs >= 32 unbatched)! */
            g_test31_barrier_count = 0U;
            for (uint32_t i = 0U; i < 16U; i++) {
                CHECK(brcm_msgbuf_tx_submit_batch(&mb, 0U, 100U + i, flow_id, eth,
                                                  hw.host_iova_base + 0x120000ULL + (uint64_t)i * 2048U,
                                                  (uint16_t)sizeof(eth)) == BRCM_OK);
            }
            CHECK(g_test31_barrier_count == 0U);
            CHECK(brcm_msgbuf_commit_tx(&mb, flow_id, true) == BRCM_OK);
            CHECK(g_test31_barrier_count >= 1U && g_test31_barrier_count <= 3U);

            /* Firmware echoed 16 TX completions into D2H_TX_COMPLETE */
            CHECK(brcm_msgbuf_ring_has_unread(&mb, BRCM_RING_D2H_TX_COMPLETE));
            brcm_tx_completion_t tx_batch[32];
            uint32_t tx_reaped = 0U;
            g_test31_barrier_count = 0U;
            CHECK(brcm_msgbuf_tx_reap_batch(&mb, tx_batch, 32U, &tx_reaped) == BRCM_OK);
            CHECK(tx_reaped == 16U);
            CHECK(g_test31_barrier_count <= 2U);
            for (uint32_t i = 0U; i < 16U; i++) {
                CHECK(tx_batch[i].pktid == 100U + i);
            }
            CHECK(!brcm_msgbuf_ring_has_unread(&mb, BRCM_RING_D2H_TX_COMPLETE));

            /* Inject 12 D2H RX completions and verify batched RX reap + batched RX repost */
            for (uint32_t i = 0U; i < 12U; i++) {
                uint8_t rxc[BRCM_RING_ITEM_D2H_RX_CMPLT];
                memset(rxc, 0, sizeof(rxc));
                rxc[0] = BRCM_MSGTYPE_RX_CMPLT;
                brcm_put_le32(rxc + 4U, 1U + i);
                brcm_put_le16(rxc + 14U, (uint16_t)(64U + i)); /* data_len @ +14 */
                brcm_put_le16(rxc + 16U, 0U);                  /* data_offset @ +16 */
                mock_wlan_push_d2h(&hw, 2U, rxc);
            }
            CHECK(brcm_msgbuf_ring_has_unread(&mb, BRCM_RING_D2H_RX_COMPLETE));
            brcm_rx_completion_t rx_batch[16];
            uint32_t rx_reaped = 0U;
            g_test31_barrier_count = 0U;
            CHECK(brcm_msgbuf_rx_reap_batch(&mb, rx_batch, 16U, &rx_reaped) == BRCM_OK);
            CHECK(rx_reaped == 12U && g_test31_barrier_count <= 2U);
            CHECK(!brcm_msgbuf_ring_has_unread(&mb, BRCM_RING_D2H_RX_COMPLETE));

            g_test31_barrier_count = 0U;
            for (uint32_t i = 0U; i < rx_reaped; i++) {
                CHECK(rx_batch[i].pktid == 1U + i && rx_batch[i].data_len == (uint16_t)(64U + i));
                CHECK(brcm_msgbuf_post_rx_buf_batch(&mb, rx_batch[i].pktid,
                                                    hw.host_iova_base + 0x100000ULL + (uint64_t)i * 2048U,
                                                    2048U) == BRCM_OK);
            }
            CHECK(g_test31_barrier_count == 0U);
            CHECK(brcm_msgbuf_commit_rx_post(&mb, true) == BRCM_OK);
            CHECK(g_test31_barrier_count >= 1U && g_test31_barrier_count <= 3U);
        }

        free(hw.tcm);
        free(dma_slab);
    }

    /* 4. P0-6: has_sig BCM4388 quirk guard (never patch TCM when Apple .sig is attached!) */
    {
        static const uint8_t kSupQuirkOrig[38] = {
            0x03U, 0x68U, 0x00U, 0xB9U, 0xFFU, 0xDEU, 0xD3U, 0xF8U,
            0xF8U, 0x33U, 0xD0U, 0xF8U, 0x00U, 0x23U, 0xDBU, 0x69U,
            0x19U, 0x0FU, 0x23U, 0xF0U, 0x70U, 0x43U, 0x52U, 0xF8U,
            0x21U, 0x20U, 0xD3U, 0x58U, 0x18U, 0x6BU, 0x00U, 0x30U,
            0x18U, 0xBFU, 0x01U, 0x20U, 0x70U, 0x47U
        };
        uint8_t fw_buf[256];
        memset(fw_buf, 0xA5, sizeof(fw_buf));
        brcm_put_le32(fw_buf, 0xB90AF237U);
        memcpy(fw_buf + 64U, kSupQuirkOrig, sizeof(kSupQuirkOrig));

        uint8_t sig_buf[204];
        memset(sig_buf, 0x5A, sizeof(sig_buf));
        const char *nv_txt = "boardrev=0x1100\nmacaddr=a4:83:e7:31:31:01\n";
        uint8_t nv_scratch[256];

        const brcm_chip_profile_t *p4388 =
            brcm_lookup_pci_device(BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN);
        CHECK(p4388 != NULL);

        mock_wlan_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        hw.chip_id      = BRCM_CHIP_ID_4388;
        hw.chip_rev     = 4U;
        hw.tcm_base     = p4388->tcm_base;
        hw.tcm_size     = p4388->tcm_size;
        hw.tcm          = (uint8_t *)calloc(1U, hw.tcm_size);
        hw.auto_boot_fw = true;
        CHECK(hw.tcm != NULL);

        brcm_device_t dev;
        CHECK(brcm_device_init(&dev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_WLAN,
                               0x10000U, 0x1000000U, &g_mock_wlan_ops, &hw) == BRCM_OK);

        brcm_fw_bundle_t bundle;
        memset(&bundle, 0, sizeof(bundle));
        bundle.fw_data           = fw_buf;
        bundle.fw_len            = sizeof(fw_buf);
        bundle.nvram_txt         = nv_txt;
        bundle.nvram_txt_len     = strlen(nv_txt);
        bundle.sig_data          = sig_buf;
        bundle.sig_len           = sizeof(sig_buf);
        bundle.nvram_scratch     = nv_scratch;
        bundle.nvram_scratch_cap = sizeof(nv_scratch);

        brcm_pcie_shared_info_t shared;
        brcm_fw_boot_diag_t diag;
        /* With .sig attached -> quirk_patches MUST be 0 and TCM bytes MUST match kSupQuirkOrig! */
        CHECK(brcm_fw_stage_and_boot(&dev, &bundle, 50U, &shared, &diag) == BRCM_OK);
        CHECK(diag.has_sig);
        CHECK(shared.quirk_patches == 0U && diag.quirk_patches == 0U);
        CHECK(memcmp(hw.tcm + 64U, kSupQuirkOrig, sizeof(kSupQuirkOrig)) == 0);

        /* Without .sig -> quirk patch IS applied cleanly */
        hw.fw_running = false;
        memset(hw.tcm, 0, hw.tcm_size);
        bundle.sig_data = NULL;
        bundle.sig_len  = 0U;
        CHECK(brcm_fw_stage_and_boot(&dev, &bundle, 50U, &shared, &diag) == BRCM_OK);
        CHECK(!diag.has_sig);
        CHECK((shared.quirk_patches & BRCM_FW_QUIRK_SUP_NULL_CHECK) != 0U);
        CHECK((diag.quirk_patches & BRCM_FW_QUIRK_SUP_NULL_CHECK) != 0U);
        CHECK(memcmp(hw.tcm + 64U, kSupQuirkOrig, sizeof(kSupQuirkOrig)) != 0);

        free(hw.tcm);
    }

    /* 5. P1-12: BT 250 us intmod, SCO depth 64 + sco_drops, peek-before-dequeue & batched doorbells */
    {
        CHECK(BRCM_BT_COMP_INTMOD_DELAY_HCI == 250U);
        CHECK(BRCM_BT_SCO_Q_DEPTH == 64U);

        const size_t dma_bytes = 512U * 1024U;
        uint8_t *dma_slab = (uint8_t *)alloc_dart_aligned(dma_bytes);

        mock_bt_hw_t bthw;
        memset(&bthw, 0, sizeof(bthw));
        bthw.vendor_id       = BRCM_PCI_VENDOR_ID;
        bthw.device_id       = BRCM_PCI_DEV_BCM4388_BT;
        bthw.subsys_ctrl     = BRCM_BT_SUBSYSTEM_CTRL_BIT19 | 0x1U;
        bthw.host_dma        = dma_slab;
        bthw.host_iova_base  = 0x0000000A80000000ULL;
        bthw.host_dma_size   = dma_bytes;
        bthw.rti_sim_enabled = true;

        brcm_device_t btdev;
        CHECK(brcm_device_init(&btdev, BRCM_PCI_VENDOR_ID, BRCM_PCI_DEV_BCM4388_BT,
                               BRCM_T6041_BT_BAR0_SIZE, BRCM_T6041_BT_BAR2_SIZE,
                               &g_mock_bt_ops, &bthw) == BRCM_OK);
        brcm_dma_pool_t pool;
        CHECK(brcm_dma_pool_init(&pool, dma_slab, bthw.host_iova_base, dma_bytes) == BRCM_OK);

        brcm_bt_config_t cfg;
        brcm_bt_default_config(&cfg);
        cfg.enable_sco = true;

        brcm_bt_pcie_t bt;
        CHECK(brcm_bt_init(&bt, &btdev, &pool, &cfg) == BRCM_OK);
        uint32_t bs = 0U, rti = 0U;
        CHECK(brcm_bt_rti_boot(&bt, bthw.host_iova_base + 0x40000U, 4096U, 100U, &bs, &rti) == BRCM_OK);
        CHECK(brcm_bt_setup_rings(&bt, 100U) == BRCM_OK);

        /* 5a. Inject a burst of 8 HCI events; polling once MUST ring doorbell only ONCE! */
        for (uint8_t i = 0U; i < 8U; i++) {
            uint8_t ev[6] = { 0x0EU, 0x04U, 0x01U, 0x03U, 0x0CU, i };
            mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_HCI_D2H, ev, (uint16_t)sizeof(ev));
        }
        uint32_t db_before = bt.doorbell_count;
        CHECK(brcm_bt_poll_completions(&bt) == 8U);
        CHECK(bt.evt_q_count == 8U);
        CHECK(bt.doorbell_count == db_before + 1U); /* Batched: 1 doorbell for all 8 events! */

        /* Peek length does NOT dequeue; undersized caller leaves event intact */
        uint16_t ev_peek = 0U;
        CHECK(brcm_bt_peek_event_len(&bt, &ev_peek) && ev_peek == 6U);
        CHECK(bt.evt_q_count == 8U);
        for (uint8_t i = 0U; i < 8U; i++) {
            brcm_hci_event_t ev_out;
            CHECK(brcm_bt_process_event(&bt, &ev_out) == BRCM_OK);
            CHECK(ev_out.event_code == 0x0EU && ev_out.param_len == 4U && ev_out.params[3] == i);
        }
        CHECK(bt.evt_q_count == 0U);

        /* 5b. Inject a burst of 8 ACL frames -> 1 batched doorbell & exact FIFO + peek */
        for (uint8_t i = 0U; i < 8U; i++) {
            uint8_t acl[12];
            brcm_put_le16(acl + 0U, (uint16_t)(0x0010U + i));
            brcm_put_le16(acl + 2U, 8U);
            memset(acl + 4U, (int)(0x40U + i), 8U);
            mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_ACL_D2H, acl, (uint16_t)sizeof(acl));
        }
        db_before = bt.doorbell_count;
        CHECK(brcm_bt_poll_completions(&bt) == 8U);
        CHECK(bt.acl_q_count == 8U);
        CHECK(bt.doorbell_count == db_before + 1U); /* Batched: 1 doorbell for all 8 ACLs! */
        uint16_t acl_peek = 0U;
        CHECK(brcm_bt_peek_acl_len(&bt, &acl_peek) && acl_peek == 12U);
        CHECK(bt.acl_q_count == 8U);
        for (uint8_t i = 0U; i < 8U; i++) {
            uint16_t h = 0U, alen = 0U;
            uint8_t abuf[16];
            CHECK(brcm_bt_acl_rx(&bt, &h, abuf, sizeof(abuf), &alen) == BRCM_OK);
            CHECK(h == (uint16_t)(0x0010U + i) && alen == 8U && abuf[0] == (uint8_t)(0x40U + i));
        }
        CHECK(bt.acl_q_count == 0U);

        /* 5c. Queue 64 SCO frames (0 drops), then 65th increments sco_drops == 1 */
        uint8_t sco_pkt[3U + 16U];
        brcm_put_le16(sco_pkt + 0U, 0x0055U);
        sco_pkt[2] = 16U;
        for (uint32_t i = 0U; i < BRCM_BT_SCO_Q_DEPTH; i++) {
            memset(sco_pkt + 3U, (int)(i & 0xFFU), 16U);
            mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_SCO_D2H, sco_pkt, (uint16_t)sizeof(sco_pkt));
            CHECK(brcm_bt_poll_completions(&bt) >= 1U);
        }
        CHECK(bt.sco_q_count == BRCM_BT_SCO_Q_DEPTH && bt.sco_drops == 0U);
        memset(sco_pkt + 3U, 0xEE, 16U);
        mock_bt_deliver_d2h(&bthw, BRCM_BT_XFER_RING_SCO_D2H, sco_pkt, (uint16_t)sizeof(sco_pkt));
        CHECK(brcm_bt_poll_completions(&bt) >= 1U);
        CHECK(bt.sco_q_count == BRCM_BT_SCO_Q_DEPTH && bt.sco_drops == 1U);

        /* Drain all 64 SCO packets and verify newest was dropped cleanly while oldest stayed FIFO */
        for (uint32_t i = 0U; i < BRCM_BT_SCO_Q_DEPTH; i++) {
            uint16_t sh = 0U;
            uint8_t slen = 0U;
            uint8_t sbuf[32];
            CHECK(brcm_bt_sco_rx(&bt, &sh, sbuf, sizeof(sbuf), &slen) == BRCM_OK);
            CHECK(sh == 0x0055U && slen == 16U && sbuf[0] == (uint8_t)(i & 0xFFU));
        }
        CHECK(bt.sco_q_count == 0U);

        CHECK(brcm_bt_shutdown(&bt) == BRCM_OK);
        free(dma_slab);
    }

    printf("  [PASS] Gaming latency P0/P1 fixes (PM, roam, split-scan, repost, has_sig, BT batch) verified.\n");
}

int main(void)
{
    printf("=== Apple Broadcom BCM4387/BCM4388/BCM4378 WLAN + BT PCIe Driver Core Tests ===\n");
    test_chip_detect_and_dart_alignment();
    test_nvram_and_fw_upload_handshake();
    test_msgbuf_rings_ioctls_tx_rx();
    test_bluetooth_pcie_hci_and_patchram();
    test_64bit_dma_above_32gib_and_1tb();
    test_missing_fw_graceful_wifi6e_flr_and_pci_ids();
    test_redteam_negative_and_fuzz();
    test_wdi_tlv_connect_keys_and_radio();
    test_clm_upload_escan_events_and_wdi_bss_list();
    test_bcm4387_real_silicon_erom_pcie64_and_bt_rti_scan();
    test_bcm4387_c2_bar0_bar2_sync_erom_mwrap_and_wdi_indications();
    test_bt_converged_ipc_full_handshake_and_hci_bringup();
    test_bcm4387_c2_m2_live_hw_regressions();
    test_m2_dart_hvc_hostrdy_order_rxoffset_console_wrap_and_bt_win();
    test_bcm4387_escan_v2_wcc_events_mac_and_msi_rearm();
    test_wdi_10017_ie_trim_chunked_bss_exact_tlvs_and_flowring_tx();
    test_wcc_10018_serialized_join_security_keys_and_lsc();
    test_wcc_10019_join_ver_v0_first_auth_bssid_rxoff_and_work_kick();
    test_wcc_10020_native_80211_flowring_delete_wpa2_and_msi();
    test_bt_10019_quirks_evtq_overflow_footer_acl_and_resilience();
    test_wcc_10021_fw_sup_quirk_trap_detect_recovery_and_console();
    test_wcc_10022_wpa2_eapol_assoc_ies_deferral_and_keys();
    test_bcm4388_multi_board_codename_resolution();
    test_m7_wpa3_sae_owe_wpa3ent_and_modern_ciphers();
    test_m7_wifi6e_6ghz_band_chanspecs_and_indications();
    test_m7_roam_softap_p2p_pno_wowl_and_s0ix();
    test_m7_bt_sco_rx_0x03_s0ix_retention_and_4388c2();
    test_m7_windows_source_and_packaging_contracts();
    test_bcm4388_c2_live_silicon_m4_air_boot_and_erom();
    test_bcm4388_scan_ver_v3_v4_and_join_ver_v2();
    test_gaming_latency_p0_p1_fixes();
    printf("=== ALL TESTS PASSED (31/31 suites, 0 errors) ===\n");
    return 0;
}
