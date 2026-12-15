/* SPDX-License-Identifier: MIT */
/*
 * brcm_msgbuf.c - Broadcom FullMAC PCIe MsgBuf common ring engine, doorbell
 *                 synchronization, IOCTL request/response matching, MSI
 *                 handling, and 802.11 / Ethernet packet framing.
 */

#include "brcm_msgbuf.h"

/* ==========================================================================
 * Internal TCM 16-bit Index Accessors (32-bit Aligned BAR2 Accesses)
 * ========================================================================== */

static uint16_t brcm_tcm_read16(brcm_device_t *dev, uint32_t bar2_off)
{
    uint32_t aligned = bar2_off & ~3U;
    uint32_t shift   = (bar2_off & 2U) * 8U;
    uint32_t word    = dev->ops->bar2_read32(dev->ops_ctx, aligned);
    return (uint16_t)((word >> shift) & 0xFFFFU);
}

static void brcm_tcm_write16(brcm_device_t *dev, uint32_t bar2_off, uint16_t val)
{
    uint32_t aligned = bar2_off & ~3U;
    uint32_t shift   = (bar2_off & 2U) * 8U;
    uint32_t word    = dev->ops->bar2_read32(dev->ops_ctx, aligned);
    word &= ~(0xFFFFU << shift);
    word |= ((uint32_t)val << shift);
    dev->ops->bar2_write32(dev->ops_ctx, aligned, word);
}

static brcm_status_t brcm_tcm_rel_off(const brcm_device_t *dev,
                                      uint32_t             tcm_addr,
                                      uint32_t             needed_bytes,
                                      uint32_t            *out_off)
{
    if (dev == NULL || tcm_addr < dev->tcm_base) {
        return BRCM_ERR_BAD_FORMAT;
    }
    uint32_t rel = tcm_addr - dev->tcm_base;
    if (needed_bytes > dev->tcm_size || rel > (dev->tcm_size - needed_bytes)) {
        return BRCM_ERR_BAD_FORMAT;
    }
    if (tcm_addr > dev->bar2_size || needed_bytes > (dev->bar2_size - tcm_addr)) {
        return BRCM_ERR_BAD_FORMAT;
    }
    /* Direct BAR2 offset matching Linux brcmf_pcie_read_tcm32(dev, tcm_addr) */
    *out_off = tcm_addr;
    return BRCM_OK;
}

static void brcm_msgbuf_barrier(const brcm_msgbuf_t *mb)
{
    if (mb->dev->ops->barrier != NULL) {
        mb->dev->ops->barrier(mb->dev->ops_ctx);
    }
}

static uint16_t brcm_ring_read_idx(const brcm_msgbuf_t *mb, uint32_t idx_off)
{
    if (mb->use_host_idx && mb->idxbuf_dma.vaddr != NULL) {
        const uint8_t *p = (const uint8_t *)mb->idxbuf_dma.vaddr + idx_off;
        if (mb->dma_idx_sz == 4U) {
            if ((idx_off & 3U) == 0U) {
                uint32_t v = *(const volatile uint32_t *)(const void *)p;
                return (uint16_t)(v & 0xFFFFU);
            }
            return (uint16_t)(brcm_get_le32(p) & 0xFFFFU);
        }
        if ((idx_off & 1U) == 0U) {
            return *(const volatile uint16_t *)(const void *)p;
        }
        return brcm_get_le16(p);
    }
    return brcm_tcm_read16(mb->dev, idx_off);
}

static void brcm_ring_write_idx(const brcm_msgbuf_t *mb, uint32_t idx_off, uint16_t val)
{
    if (mb->use_host_idx && mb->idxbuf_dma.vaddr != NULL) {
        uint8_t *p = (uint8_t *)mb->idxbuf_dma.vaddr + idx_off;
        if (mb->dma_idx_sz == 4U) {
            if ((idx_off & 3U) == 0U) {
                *(volatile uint32_t *)(void *)p = (uint32_t)val;
            } else {
                brcm_put_le32(p, (uint32_t)val);
            }
        } else {
            if ((idx_off & 1U) == 0U) {
                *(volatile uint16_t *)(void *)p = val;
            } else {
                brcm_put_le16(p, val);
            }
        }
        return;
    }
    brcm_tcm_write16(mb->dev, idx_off, val);
}

static brcm_status_t brcm_msgbuf_post_ctrl_buf_nobell(brcm_msgbuf_t *mb,
                                                      uint8_t        msgtype,
                                                      uint32_t       pktid,
                                                      uint64_t       buf_iova,
                                                      uint16_t       buf_len)
{
    /*
     * Exact Linux struct msgbuf_rx_ioctl_resp_or_event (40 bytes on H2D_CTRL_SUBMIT,
     * brcmfmac/msgbuf.c:116-122 & 1054):
     *   [0]      msgtype = 0x0B (IOCTLRESP_BUF_POST) or 0x0D (EVENT_BUF_POST)
     *   [1]      ifidx = 0
     *   [2..3]   flags/rsvd0 = 0
     *   [4..7]   request_id (pktid)
     *   [8..9]   host_buf_len
     *   [10..15] rsvd0[3]
     *   [16..23] host_buf_addr (64-bit IOVA)
     *   [24..39] rsvd1[4] (16 bytes)
     */
    uint8_t item[BRCM_RING_ITEM_H2D_CTRL];
    brcm_memzero(item, sizeof(item));
    item[0] = msgtype;
    brcm_put_le32(item + 4U, pktid);
    brcm_put_le16(item + 8U, buf_len);
    brcm_put_le64(item + 16U, buf_iova);
    return brcm_ring_push(mb, BRCM_RING_H2D_CTRL_SUBMIT, item);
}

/* ==========================================================================
 * Configuration & Ring Initialization
 * ========================================================================== */

void brcm_msgbuf_default_config(brcm_msgbuf_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    /* High-throughput Wi-Fi 6 / 6E (80/160 MHz AMPDU) ring depths */
    cfg->h2d_ctrl_depth   = 64U;
    cfg->h2d_rxpost_depth = 512U;
    cfg->h2d_txpost_depth = 512U;
    cfg->d2h_ctrl_depth   = 64U;
    cfg->d2h_tx_depth     = 512U;
    cfg->d2h_rx_depth     = 512U;
}

brcm_status_t brcm_msgbuf_init(brcm_msgbuf_t                 *mb,
                               brcm_device_t                 *dev,
                               const brcm_pcie_shared_info_t *shared,
                               brcm_dma_pool_t               *dma_pool,
                               const brcm_msgbuf_config_t    *cfg)
{
    if (mb == NULL || dev == NULL || !dev->initialized ||
        shared == NULL || dma_pool == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (dev->profile->func != BRCM_FUNC_WLAN) {
        return BRCM_ERR_UNSUPPORTED;
    }

    brcm_msgbuf_config_t local_cfg;
    if (cfg != NULL) {
        brcm_memcpy(&local_cfg, cfg, sizeof(local_cfg));
    } else {
        brcm_msgbuf_default_config(&local_cfg);
    }

    const bool is_v7 = (shared->version >= 7U);
    const uint16_t depths[BRCM_RING_COMMON_COUNT] = {
        local_cfg.h2d_ctrl_depth,   /* 0: H2D_CTRL_SUBMIT */
        local_cfg.h2d_rxpost_depth, /* 1: H2D_RXPOST */
        local_cfg.d2h_ctrl_depth,   /* 2: D2H_CTRL_COMPLETE */
        local_cfg.d2h_tx_depth,     /* 3: D2H_TX_COMPLETE */
        local_cfg.d2h_rx_depth,     /* 4: D2H_RX_COMPLETE */
        local_cfg.h2d_txpost_depth  /* 5: H2D_TXPOST (default flowring 0) */
    };
    const uint16_t item_sizes[BRCM_RING_COMMON_COUNT] = {
        BRCM_RING_ITEM_H2D_CTRL,
        BRCM_RING_ITEM_H2D_RXPOST,
        BRCM_RING_ITEM_D2H_CTRL_CMPLT,
        is_v7 ? BRCM_RING_ITEM_D2H_TX_CMPLT : BRCM_RING_ITEM_D2H_TX_CMPLT_V6,
        is_v7 ? BRCM_RING_ITEM_D2H_RX_CMPLT : BRCM_RING_ITEM_D2H_RX_CMPLT_V6,
        BRCM_RING_ITEM_H2D_TXPOST
    };
    const bool is_h2d[BRCM_RING_COMMON_COUNT] = {
        true, true, false, false, false, true
    };
    const uint16_t slot_idx[BRCM_RING_COMMON_COUNT] = {
        0U, 1U, 0U, 1U, 2U, 2U
    };

    for (uint32_t i = 0; i < BRCM_RING_COMMON_COUNT; i++) {
        if (depths[i] < 2U) {
            return BRCM_ERR_INVALID_ARG;
        }
    }

    uint32_t ringmem_off = 0U;
    uint32_t h2d_w_off   = 0U;
    uint32_t h2d_r_off   = 0U;
    uint32_t d2h_w_off   = 0U;
    uint32_t d2h_r_off   = 0U;
    uint32_t ringinfo_off = 0U;
    uint32_t shared_off   = 0U;

    const brcm_pcie_ring_info_t *ri = &shared->ring_info;
    bool want_host_idx = ((shared->flags & BRCM_PCIE_SHARED_DMA_INDEX) != 0U);

    if ((ri->ringmem_ptr & 3U) != 0U) {
        return BRCM_ERR_BAD_FORMAT;
    }

    brcm_status_t st;
    st = brcm_tcm_rel_off(dev, shared->tcm_addr, BRCM_PCIE_SHARED_INFO_WIRE_SIZE, &shared_off);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_tcm_rel_off(dev, shared->ring_info_ptr, BRCM_PCIE_RING_INFO_WIRE_SIZE, &ringinfo_off);
    if (st != BRCM_OK) {
        return st;
    }
    uint32_t hw_ring_count = dev->erom_probed ? BRCM_RING_COMMON_HW_COUNT : BRCM_RING_COMMON_COUNT;
    st = brcm_tcm_rel_off(dev, ri->ringmem_ptr,
                          hw_ring_count * BRCM_TCM_RINGMEM_DESC_SIZE,
                          &ringmem_off);
    if (st != BRCM_OK) {
        return st;
    }

    if (!want_host_idx) {
        if ((ri->h2d_w_idx_ptr & 1U) != 0U ||
            (ri->h2d_r_idx_ptr & 1U) != 0U ||
            (ri->d2h_w_idx_ptr & 1U) != 0U ||
            (ri->d2h_r_idx_ptr & 1U) != 0U) {
            return BRCM_ERR_BAD_FORMAT;
        }
        st = brcm_tcm_rel_off(dev, ri->h2d_w_idx_ptr, 12U, &h2d_w_off);
        if (st != BRCM_OK) {
            return st;
        }
        st = brcm_tcm_rel_off(dev, ri->h2d_r_idx_ptr, 12U, &h2d_r_off);
        if (st != BRCM_OK) {
            return st;
        }
        st = brcm_tcm_rel_off(dev, ri->d2h_w_idx_ptr, 12U, &d2h_w_off);
        if (st != BRCM_OK) {
            return st;
        }
        st = brcm_tcm_rel_off(dev, ri->d2h_r_idx_ptr, 12U, &d2h_r_off);
        if (st != BRCM_OK) {
            return st;
        }
    }

    brcm_memzero(mb, sizeof(*mb));
    mb->dev           = dev;
    brcm_memcpy(&mb->shared, shared, sizeof(mb->shared));
    mb->next_trans_id = 1U;
    mb->next_req_id   = 1U;

    /* 1. Configure host DMA ring index table if BRCM_PCIE_SHARED_DMA_INDEX is set (BCM4387 C2!) */
    uint32_t idx_stride = 4U; /* Linux pcie.c: sizeof(u32) in TCM mode */
    if (want_host_idx) {
        uint8_t idx_sz = ((shared->flags & BRCM_PCIE_SHARED_DMA_2B_IDX) != 0U) ? 2U : 4U;
        uint32_t max_sub = (ri->max_submissionrings >= 3U) ? (uint32_t)ri->max_submissionrings : 3U;
        uint32_t max_cmp = (ri->max_completionrings >= 3U) ? (uint32_t)ri->max_completionrings : 3U;
        if (max_sub > 516U || max_cmp > 64U) {
            return BRCM_ERR_BAD_FORMAT;
        }
        size_t idxbuf_bytes = (size_t)(max_sub + max_cmp) * (size_t)idx_sz * 2U;
        st = brcm_dma_pool_alloc(dma_pool, idxbuf_bytes, &mb->idxbuf_dma);
        if (st != BRCM_OK) {
            return st;
        }
        mb->use_host_idx = true;
        mb->dma_idx_sz   = idx_sz;
        idx_stride       = (uint32_t)idx_sz;

        h2d_w_off = 0U;
        h2d_r_off = h2d_w_off + (max_sub * idx_stride);
        d2h_w_off = h2d_r_off + (max_sub * idx_stride);
        d2h_r_off = d2h_w_off + (max_cmp * idx_stride);

        uint64_t a_h2d_w = mb->idxbuf_dma.iova + (uint64_t)h2d_w_off;
        uint64_t a_h2d_r = mb->idxbuf_dma.iova + (uint64_t)h2d_r_off;
        uint64_t a_d2h_w = mb->idxbuf_dma.iova + (uint64_t)d2h_w_off;
        uint64_t a_d2h_r = mb->idxbuf_dma.iova + (uint64_t)d2h_r_off;

        /* Write 64-bit host index DMA addresses back into ringinfo in BAR2 TCM */
        dev->ops->bar2_write32(dev->ops_ctx, ringinfo_off + 20U, (uint32_t)(a_h2d_w & 0xFFFFFFFFU));
        dev->ops->bar2_write32(dev->ops_ctx, ringinfo_off + 24U, (uint32_t)(a_h2d_w >> 32));
        dev->ops->bar2_write32(dev->ops_ctx, ringinfo_off + 28U, (uint32_t)(a_h2d_r & 0xFFFFFFFFU));
        dev->ops->bar2_write32(dev->ops_ctx, ringinfo_off + 32U, (uint32_t)(a_h2d_r >> 32));
        dev->ops->bar2_write32(dev->ops_ctx, ringinfo_off + 36U, (uint32_t)(a_d2h_w & 0xFFFFFFFFU));
        dev->ops->bar2_write32(dev->ops_ctx, ringinfo_off + 40U, (uint32_t)(a_d2h_w >> 32));
        dev->ops->bar2_write32(dev->ops_ctx, ringinfo_off + 44U, (uint32_t)(a_d2h_r & 0xFFFFFFFFU));
        dev->ops->bar2_write32(dev->ops_ctx, ringinfo_off + 48U, (uint32_t)(a_d2h_r >> 32));
    }
    mb->h2d_w_base_off = h2d_w_off;
    mb->h2d_r_base_off = h2d_r_off;
    mb->idx_stride     = idx_stride;

    /* 2. Allocate 16 KiB DART-aligned DMA memory for common rings (0..4 hardware + 5 TX) */
    for (uint32_t i = 0; i < BRCM_RING_COMMON_COUNT; i++) {
        brcm_ring_t *r = &mb->rings[i];
        size_t bytes = (size_t)depths[i] * (size_t)item_sizes[i];

        st = brcm_dma_pool_alloc(dma_pool, bytes, &r->dma);
        if (st != BRCM_OK) {
            return st;
        }

        r->id        = (brcm_ring_id_t)i;
        r->is_h2d    = is_h2d[i];
        r->slot_idx  = slot_idx[i];
        r->depth     = depths[i];
        r->item_size = item_sizes[i];
        r->w_ptr     = 0U;
        r->r_ptr     = 0U;

        if (r->is_h2d) {
            r->w_idx_off = h2d_w_off + (uint32_t)r->slot_idx * idx_stride;
            r->r_idx_off = h2d_r_off + (uint32_t)r->slot_idx * idx_stride;
        } else {
            r->w_idx_off = d2h_w_off + (uint32_t)r->slot_idx * idx_stride;
            r->r_idx_off = d2h_r_off + (uint32_t)r->slot_idx * idx_stride;
        }

        /* Reset ring indices to 0 */
        brcm_ring_write_idx(mb, r->w_idx_off, 0U);
        brcm_ring_write_idx(mb, r->r_idx_off, 0U);

        /*
         * Program TCM ring memory descriptor using exact Linux brcmf_pcie_alloc_dma_and_ring()
         * order & offsets (+8/+12 64-bit base_addr BEFORE +4 max_item / +6 len_items).
         * NEVER overwrite desc_off + 0..3: firmware initializes ring idx/type/flags there!
         */
        if (i < hw_ring_count) {
            uint32_t desc_off = ringmem_off + i * BRCM_TCM_RINGMEM_DESC_SIZE;
            uint32_t w4 = ((uint32_t)r->item_size << 16) | (uint32_t)r->depth;
            dev->ops->bar2_write32(dev->ops_ctx, desc_off + BRCM_RING_MEM_BASE_ADDR_OFF,
                                   (uint32_t)(r->dma.iova & 0xFFFFFFFFU));
            dev->ops->bar2_write32(dev->ops_ctx, desc_off + BRCM_RING_MEM_BASE_ADDR_OFF + 4U,
                                   (uint32_t)(r->dma.iova >> 32));
            dev->ops->bar2_write32(dev->ops_ctx, desc_off + BRCM_RING_MAX_ITEM_OFF, w4);
        }
    }

    /* 3. Allocate & publish D2H scratch (8 B) and ringupd (1024 B) DMA buffers in TCM shared info,
     *    writing 64-bit ADDR BEFORE LEN matching upstream Linux brcmf_pcie_init_scratchbuffers(). */
    st = brcm_dma_pool_alloc(dma_pool, BRCM_DMA_D2H_SCRATCH_BUF_LEN, &mb->scratch_dma);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_dma_pool_alloc(dma_pool, BRCM_DMA_D2H_RINGUPD_BUF_LEN, &mb->ringupd_dma);
    if (st != BRCM_OK) {
        return st;
    }
    dev->ops->bar2_write32(dev->ops_ctx, shared_off + BRCM_SHARED_DMA_SCRATCH_ADR_OFF,
                           (uint32_t)(mb->scratch_dma.iova & 0xFFFFFFFFU));
    dev->ops->bar2_write32(dev->ops_ctx, shared_off + BRCM_SHARED_DMA_SCRATCH_ADR_OFF + 4U,
                           (uint32_t)(mb->scratch_dma.iova >> 32));
    dev->ops->bar2_write32(dev->ops_ctx, shared_off + BRCM_SHARED_DMA_SCRATCH_LEN_OFF,
                           BRCM_DMA_D2H_SCRATCH_BUF_LEN);
    dev->ops->bar2_write32(dev->ops_ctx, shared_off + BRCM_SHARED_DMA_RINGUPD_ADR_OFF,
                           (uint32_t)(mb->ringupd_dma.iova & 0xFFFFFFFFU));
    dev->ops->bar2_write32(dev->ops_ctx, shared_off + BRCM_SHARED_DMA_RINGUPD_ADR_OFF + 4U,
                           (uint32_t)(mb->ringupd_dma.iova >> 32));
    dev->ops->bar2_write32(dev->ops_ctx, shared_off + BRCM_SHARED_DMA_RINGUPD_LEN_OFF,
                           BRCM_DMA_D2H_RINGUPD_BUF_LEN);

    /* 4. Allocate 16-slot DART-aligned IOCTL req, IOCTL resp, and WL event DMA buffer pools */
    st = brcm_dma_pool_alloc(dma_pool,
                             (size_t)BRCM_MSGBUF_MAX_PENDING_IOCTLS * BRCM_MSGBUF_MAX_IOCTL_BYTES,
                             &mb->ioctl_req_dma);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_dma_pool_alloc(dma_pool,
                             (size_t)BRCM_MSGBUF_IOCTLRESP_COUNT * BRCM_MSGBUF_MAX_IOCTL_BYTES,
                             &mb->ioctl_resp_dma);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_dma_pool_alloc(dma_pool,
                             (size_t)BRCM_MSGBUF_EVENT_BUF_COUNT * BRCM_MSGBUF_EVENT_BUF_BYTES,
                             &mb->event_pool_dma);
    if (st != BRCM_OK) {
        return st;
    }

    brcm_msgbuf_barrier(mb);
    mb->initialized = true;

    /*
     * 5. Clear any stale boot-complete MAILBOXINT BEFORE enabling MAILBOXMASK,
     *    then enable D2H mailbox interrupts and signal HostReady via H2D_MAILBOX_1
     *    WHILE all ring indices are 0, matching upstream Linux brcmf_pcie_buscore_reset()
     *    + brcmf_pcie_preinit() -> brcmf_proto_msgbuf_attach() order!
     *    Note: Upstream Linux brcmf_pcie_init_share_ram_info() does NOT write
     *    HOST_CAP (+84) or HOST_CAP2 (+112) in shared RAM, and brcmf_pcie_intr_enable()
     *    ONLY writes MAILBOXMASK (0xC34 / 0x4C) — NEVER PCIE2_64_INT_MASK (0xC14), which
     *    is firmware-owned! Leaves BAR0 parked on pcie2_core_base for DIRQL MSI ISR.
     */
    {
        uint32_t mask_reg = dev->pcie2_core_base + brcm_pcie2_mb_mask_off(dev);
        uint32_t int_reg  = dev->pcie2_core_base + brcm_pcie2_mb_int_off(dev);
        uint32_t d2h_mask = dev->pcie2_is_64 ? 0x0000FFFFU : BRCM_PCIE2_MB_INT_ALL_D2H;
        brcm_bp_write32(dev, mask_reg, 0U);
        uint32_t stale_int = brcm_bp_read32(dev, int_reg);
        if (stale_int != 0U && stale_int != 0xFFFFFFFFU) {
            brcm_bp_write32(dev, int_reg, stale_int);
        }
        brcm_bp_write32(dev, mask_reg, d2h_mask);
    }

    if ((shared->flags & BRCM_PCIE_SHARED_HOSTRDY_DB1) != 0U) {
        brcm_bp_write32(dev, dev->pcie2_core_base + brcm_pcie2_h2d_mb1_off(dev), 1U);
        brcm_msgbuf_barrier(mb);
    }

    /* 6. Pre-post IOCTL response & WL event buffers on H2D_CTRL_SUBMIT (Ring 0, 40-byte items)
     *    matching exact Linux brcmf_msgbuf_rxbuf_ctrl_post() AFTER HostReady, then ring DB0! */
    bool preposted_ctrl = false;
    uint32_t ctrl_depth_avail = (mb->rings[BRCM_RING_H2D_CTRL_SUBMIT].depth > 4U)
                                    ? (uint32_t)(mb->rings[BRCM_RING_H2D_CTRL_SUBMIT].depth - 2U)
                                    : 0U;
    if (ctrl_depth_avail >= (BRCM_MSGBUF_IOCTLRESP_COUNT + BRCM_MSGBUF_EVENT_BUF_COUNT) &&
        (dev->erom_probed || want_host_idx)) {
        for (uint32_t i = 0U; i < BRCM_MSGBUF_IOCTLRESP_COUNT; i++) {
            uint64_t iova = mb->ioctl_resp_dma.iova +
                            ((uint64_t)i * (uint64_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
            if (brcm_msgbuf_post_ctrl_buf_nobell(mb,
                                                 (uint8_t)BRCM_MSGTYPE_IOCTLRESP_BUF_POST,
                                                 BRCM_MSGBUF_IOCTLRESP_PKT_BASE + i,
                                                 iova,
                                                 (uint16_t)BRCM_MSGBUF_MAX_IOCTL_BYTES) != BRCM_OK) {
                mb->ioctlresp_repost_mask |= (1U << i);
            }
        }
        for (uint32_t i = 0U; i < BRCM_MSGBUF_EVENT_BUF_COUNT; i++) {
            uint64_t iova = mb->event_pool_dma.iova +
                            ((uint64_t)i * (uint64_t)BRCM_MSGBUF_EVENT_BUF_BYTES);
            if (brcm_msgbuf_post_ctrl_buf_nobell(mb,
                                                 (uint8_t)BRCM_MSGTYPE_EVENT_BUF_POST,
                                                 BRCM_MSGBUF_EVENT_PKT_BASE + i,
                                                 iova,
                                                 (uint16_t)BRCM_MSGBUF_EVENT_BUF_BYTES) != BRCM_OK) {
                mb->eventbuf_repost_mask |= (1U << i);
            }
        }
        preposted_ctrl = true;
    }

    /* 7. Ring H2D_MAILBOX_0 doorbell so firmware consumes pre-posted IOCTLRESP/EVENT buffers */
    if (preposted_ctrl) {
        (void)brcm_msgbuf_ring_doorbell(mb, 1U);
    }

    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_quiesce(brcm_msgbuf_t *mb)
{
    if (mb == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (!mb->initialized || mb->dev == NULL) {
        return BRCM_OK;
    }

    uint32_t mask_reg = mb->dev->pcie2_core_base + brcm_pcie2_mb_mask_off(mb->dev);
    uint32_t int_reg  = mb->dev->pcie2_core_base + brcm_pcie2_mb_int_off(mb->dev);
    brcm_bp_write32(mb->dev, mask_reg, 0U);
    uint32_t pending = brcm_bp_read32(mb->dev, int_reg);
    if (pending != 0U && pending != 0xFFFFFFFFU) {
        brcm_bp_write32(mb->dev, int_reg, pending);
    }

    for (uint32_t i = 0; i < BRCM_MSGBUF_MAX_FLOWRINGS; i++) {
        mb->flowrings[i].active = false;
    }
    for (uint32_t i = 0; i < BRCM_MSGBUF_MAX_PENDING_IOCTLS; i++) {
        mb->pending[i].active = false;
    }

    mb->initialized = false;
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_flowring_create(brcm_msgbuf_t   *mb,
                                          brcm_dma_pool_t *dma_pool,
                                          uint8_t          ifidx,
                                          const uint8_t    da[6],
                                          const uint8_t    sa[6],
                                          uint8_t          prio,
                                          uint16_t         depth,
                                          uint16_t        *out_flow_id)
{
    if (mb == NULL || !mb->initialized || dma_pool == NULL ||
        da == NULL || sa == NULL || depth < 2U) {
        return BRCM_ERR_INVALID_ARG;
    }

    int slot = -1;
    for (int i = 0; i < (int)BRCM_MSGBUF_MAX_FLOWRINGS; i++) {
        if (!mb->flowrings[i].active && !mb->flowrings[i].delete_pending) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        mb->last_msgbuf_err = (int32_t)BRCM_ERR_NO_SPACE;
        return BRCM_ERR_NO_SPACE;
    }

    uint16_t flow_id = (uint16_t)(BRCM_MSGBUF_FLOWRING_ID_BASE + (uint16_t)slot);
    if (mb->use_host_idx && mb->shared.ring_info.max_submissionrings > 0U &&
        flow_id >= mb->shared.ring_info.max_submissionrings) {
        mb->last_msgbuf_err = (int32_t)BRCM_ERR_NO_SPACE;
        return BRCM_ERR_NO_SPACE;
    }

    /* Check H2D control ring capacity before allocating from bump DMA pool */
    brcm_ring_t *ctrl = &mb->rings[BRCM_RING_H2D_CTRL_SUBMIT];
    uint16_t ctrl_hw_r = brcm_ring_read_idx(mb, ctrl->r_idx_off);
    if (ctrl_hw_r >= ctrl->depth) {
        return BRCM_ERR_HW_FAULT;
    }
    ctrl->r_ptr = ctrl_hw_r;
    if (brcm_ring_free(ctrl) == 0U) {
        return BRCM_ERR_RING_FULL;
    }

    brcm_dma_buf_t ring_dma;
    size_t bytes = (size_t)depth * (size_t)BRCM_RING_ITEM_H2D_TXPOST;
    brcm_status_t st;
    if (mb->flowrings[slot].dma.vaddr != NULL && mb->flowrings[slot].dma.size >= bytes) {
        ring_dma = mb->flowrings[slot].dma;
        brcm_memzero(ring_dma.vaddr, bytes);
    } else {
        st = brcm_dma_pool_alloc(dma_pool, bytes, &ring_dma);
        if (st != BRCM_OK) {
            return st;
        }
    }

    /*
     * Exact upstream Linux struct msgbuf_tx_flowring_create_req (40 bytes on H2D_CTRL_SUBMIT):
     *   [0]      msgtype = 0x03 (MSGBUF_TYPE_FLOW_RING_CREATE)
     *   [1]      ifidx
     *   [2]      flags = 0
     *   [3]      epoch = 0
     *   [4..7]   request_id
     *   [8..13]  da (6 bytes)
     *   [14..19] sa (6 bytes)
     *   [20]     tid (prio)
     *   [21]     if_flags = 0
     *   [22..23] flow_ring_id (LE16, >= 2)
     *   [24]     tc = 0
     *   [25]     priority (prio)
     *   [26..27] int_vector = 0
     *   [28..29] max_items (depth)
     *   [30..31] len_item (48 bytes)
     *   [32..39] flow_ring_addr (full 64-bit IOVA)
     */
    uint32_t req_id = ++mb->next_req_id;
    if (req_id == 0U) {
        req_id = ++mb->next_req_id;
    }

    uint32_t fr_w_off = mb->h2d_w_base_off + ((uint32_t)flow_id * mb->idx_stride);
    uint32_t fr_r_off = mb->h2d_r_base_off + ((uint32_t)flow_id * mb->idx_stride);
    brcm_ring_write_idx(mb, fr_w_off, 0U);
    brcm_ring_write_idx(mb, fr_r_off, 0U);

    uint8_t item[BRCM_RING_ITEM_H2D_CTRL];
    brcm_memzero(item, sizeof(item));
    item[0] = (uint8_t)BRCM_MSGTYPE_FLOW_RING_CREATE;
    item[1] = ifidx;
    brcm_put_le32(item + 4U, req_id);
    brcm_memcpy(item + 8U, da, 6U);
    brcm_memcpy(item + 14U, sa, 6U);
    item[20] = prio;
    item[21] = 0U;
    brcm_put_le16(item + 22U, flow_id);
    item[24] = 0U;
    item[25] = prio;
    brcm_put_le16(item + 26U, 0U);
    brcm_put_le16(item + 28U, depth);
    brcm_put_le16(item + 30U, BRCM_RING_ITEM_H2D_TXPOST);
    brcm_put_le64(item + 32U, ring_dma.iova);

    st = brcm_ring_push(mb, BRCM_RING_H2D_CTRL_SUBMIT, item);
    if (st != BRCM_OK) {
        return st;
    }

    brcm_flowring_t *fr = &mb->flowrings[slot];
    fr->active         = true;
    fr->created        = false;
    fr->delete_pending = false;
    fr->flow_id        = flow_id;
    fr->ifidx     = ifidx;
    fr->prio      = prio;
    brcm_memcpy(fr->da, da, 6U);
    brcm_memcpy(fr->sa, sa, 6U);
    fr->depth     = depth;
    fr->item_size = BRCM_RING_ITEM_H2D_TXPOST;
    fr->w_ptr     = 0U;
    fr->r_ptr     = 0U;
    fr->w_idx_off = fr_w_off;
    fr->r_idx_off = fr_r_off;
    fr->dma       = ring_dma;

    if (out_flow_id != NULL) {
        *out_flow_id = flow_id;
    }
    return brcm_msgbuf_ring_doorbell(mb, 1U);
}

brcm_status_t brcm_msgbuf_flowring_delete(brcm_msgbuf_t *mb, uint16_t flow_id)
{
    if (mb == NULL || !mb->initialized || flow_id < BRCM_MSGBUF_FLOWRING_ID_BASE) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint16_t slot = (uint16_t)(flow_id - BRCM_MSGBUF_FLOWRING_ID_BASE);
    if (slot >= BRCM_MSGBUF_MAX_FLOWRINGS || !mb->flowrings[slot].active ||
        mb->flowrings[slot].delete_pending) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Exact upstream Linux struct msgbuf_tx_flowring_delete_req (40 bytes):
     *   [0..7]   msg (msgtype=0x05, ifidx, request_id)
     *   [8..9]   flow_ring_id
     *   [10..11] reason
     */
    uint8_t item[BRCM_RING_ITEM_H2D_CTRL];
    brcm_memzero(item, sizeof(item));
    item[0] = (uint8_t)BRCM_MSGTYPE_FLOW_RING_DELETE;
    item[1] = mb->flowrings[slot].ifidx;
    brcm_put_le32(item + 4U, ++mb->next_req_id);
    brcm_put_le16(item + 8U, flow_id);
    brcm_put_le16(item + 10U, 0U);

    brcm_status_t st = brcm_ring_push(mb, BRCM_RING_H2D_CTRL_SUBMIT, item);
    if (st != BRCM_OK) {
        return st;
    }

    /* Keep active=true and mark delete_pending=true until firmware returns
     * FLOW_RING_DELETE_CMPLT (0x06) so the DMA ring buffer & indices are never
     * zeroed or reused while firmware is still tearing down the FlowRing! */
    mb->flowrings[slot].created        = false;
    mb->flowrings[slot].delete_pending = true;
    return brcm_msgbuf_ring_doorbell(mb, 1U);
}

bool brcm_msgbuf_flowring_is_created(const brcm_msgbuf_t *mb, uint16_t flow_id)
{
    if (mb == NULL || !mb->initialized || flow_id < BRCM_MSGBUF_FLOWRING_ID_BASE) {
        return false;
    }
    uint16_t slot = (uint16_t)(flow_id - BRCM_MSGBUF_FLOWRING_ID_BASE);
    if (slot >= BRCM_MSGBUF_MAX_FLOWRINGS) {
        return false;
    }
    return (mb->flowrings[slot].active &&
            mb->flowrings[slot].flow_id == flow_id &&
            mb->flowrings[slot].created &&
            !mb->flowrings[slot].delete_pending);
}

bool brcm_msgbuf_flowring_is_delete_pending(const brcm_msgbuf_t *mb, uint16_t flow_id)
{
    if (mb == NULL || !mb->initialized || flow_id < BRCM_MSGBUF_FLOWRING_ID_BASE) {
        return false;
    }
    uint16_t slot = (uint16_t)(flow_id - BRCM_MSGBUF_FLOWRING_ID_BASE);
    if (slot >= BRCM_MSGBUF_MAX_FLOWRINGS) {
        return false;
    }
    return (mb->flowrings[slot].active &&
            mb->flowrings[slot].flow_id == flow_id &&
            mb->flowrings[slot].delete_pending);
}

void brcm_msgbuf_flowring_force_clear(brcm_msgbuf_t *mb, uint16_t flow_id)
{
    if (mb == NULL || flow_id < BRCM_MSGBUF_FLOWRING_ID_BASE) {
        return;
    }
    uint16_t slot = (uint16_t)(flow_id - BRCM_MSGBUF_FLOWRING_ID_BASE);
    if (slot >= BRCM_MSGBUF_MAX_FLOWRINGS) {
        return;
    }
    mb->flowrings[slot].active         = false;
    mb->flowrings[slot].created        = false;
    mb->flowrings[slot].delete_pending = false;
}

/* ==========================================================================
 * Ring Queue Primitives (Wrap-Around Safe)
 * ========================================================================== */

uint16_t brcm_ring_used(const brcm_ring_t *ring)
{
    if (ring == NULL || ring->depth == 0U ||
        ring->w_ptr >= ring->depth || ring->r_ptr >= ring->depth) {
        return 0U;
    }
    if (ring->w_ptr >= ring->r_ptr) {
        return (uint16_t)(ring->w_ptr - ring->r_ptr);
    }
    return (uint16_t)(ring->depth - ring->r_ptr + ring->w_ptr);
}

uint16_t brcm_ring_free(const brcm_ring_t *ring)
{
    if (ring == NULL || ring->depth < 2U) {
        return 0U;
    }
    uint16_t used = brcm_ring_used(ring);
    if (used >= (uint16_t)(ring->depth - 1U)) {
        return 0U;
    }
    return (uint16_t)((ring->depth - 1U) - used);
}

brcm_status_t brcm_ring_push(brcm_msgbuf_t *mb, brcm_ring_id_t id, const uint8_t *item)
{
    if (mb == NULL || !mb->initialized || item == NULL ||
        (uint32_t)id >= BRCM_RING_COMMON_COUNT) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_ring_t *r = &mb->rings[id];
    if (!r->is_h2d || r->depth < 2U || r->w_ptr >= r->depth) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Refresh and strictly bounds-check consumer read pointer from host/TCM index */
    uint16_t hw_r = brcm_ring_read_idx(mb, r->r_idx_off);
    if (hw_r >= r->depth) {
        return BRCM_ERR_HW_FAULT;
    }
    r->r_ptr = hw_r;

    if (brcm_ring_free(r) == 0U) {
        return BRCM_ERR_RING_FULL;
    }

    uint8_t *slot = (uint8_t *)r->dma.vaddr + ((size_t)r->w_ptr * (size_t)r->item_size);
    brcm_memcpy(slot, item, r->item_size);

    brcm_msgbuf_barrier(mb);

    r->w_ptr = (uint16_t)((r->w_ptr + 1U) % r->depth);
    brcm_ring_write_idx(mb, r->w_idx_off, r->w_ptr);
    brcm_msgbuf_barrier(mb);
    return BRCM_OK;
}

brcm_status_t brcm_ring_pop(brcm_msgbuf_t *mb, brcm_ring_id_t id, uint8_t *out_item)
{
    if (mb == NULL || !mb->initialized || out_item == NULL ||
        (uint32_t)id >= BRCM_RING_COMMON_COUNT) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_ring_t *r = &mb->rings[id];
    if (r->is_h2d || r->depth < 2U || r->r_ptr >= r->depth) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Refresh and strictly bounds-check producer write pointer from host/TCM index */
    uint16_t hw_w = brcm_ring_read_idx(mb, r->w_idx_off);
    if (hw_w >= r->depth) {
        return BRCM_ERR_HW_FAULT;
    }
    r->w_ptr = hw_w;

    if (brcm_ring_used(r) == 0U) {
        return BRCM_ERR_RING_EMPTY;
    }

    brcm_msgbuf_barrier(mb);
    const uint8_t *slot = (const uint8_t *)r->dma.vaddr +
                          ((size_t)r->r_ptr * (size_t)r->item_size);
    brcm_memcpy(out_item, slot, r->item_size);

    r->r_ptr = (uint16_t)((r->r_ptr + 1U) % r->depth);
    brcm_ring_write_idx(mb, r->r_idx_off, r->r_ptr);
    brcm_msgbuf_barrier(mb);
    return BRCM_OK;
}

/* ==========================================================================
 * Doorbell & MSI Handling
 * ========================================================================== */

brcm_status_t brcm_msgbuf_ring_doorbell(brcm_msgbuf_t *mb, uint32_t db_value)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }

    brcm_bp_write32(mb->dev,
                    mb->dev->pcie2_core_base + brcm_pcie2_h2d_mb0_off(mb->dev),
                    db_value);
    mb->doorbell_count++;
    return BRCM_OK;
}

static uint32_t brcm_msgbuf_d2h_mask(const brcm_device_t *dev)
{
    return (dev != NULL && dev->pcie2_is_64) ? 0x0000FFFFU : BRCM_PCIE2_MB_INT_ALL_D2H;
}

uint32_t brcm_msgbuf_handle_msi(brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized || mb->dev == NULL || mb->dev->ops == NULL) {
        return 0U;
    }

    /*
     * DIRQL-safe: BAR0 window is parked on pcie2_core_base after brcm_msgbuf_init().
     * Never touch PCI config space from ISR if window was invalidated (FLR/D3/link-down).
     */
    uint32_t int_reg  = mb->dev->pcie2_core_base + brcm_pcie2_mb_int_off(mb->dev);
    uint32_t want_win = int_reg & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (mb->dev->cur_bar0_win != want_win) {
        return 0U;
    }

    uint32_t off    = int_reg & (BRCM_BAR0_WIN_SIZE - 1U);
    uint32_t status = mb->dev->ops->bar0_read32(mb->dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + off);
    if (status == 0U || status == 0xFFFFFFFFU) {
        return 0U;
    }

    /* Write-1-to-clear asserted mailbox interrupt bits */
    mb->dev->ops->bar0_write32(mb->dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + off, status);
    brcm_msgbuf_barrier(mb);
    return status;
}

void brcm_msgbuf_irq_disable(brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized || mb->dev == NULL || mb->dev->ops == NULL) {
        return;
    }

    uint32_t mask_reg = mb->dev->pcie2_core_base + brcm_pcie2_mb_mask_off(mb->dev);
    uint32_t want_win = mask_reg & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (mb->dev->cur_bar0_win != want_win) {
        return;
    }

    uint32_t off = mask_reg & (BRCM_BAR0_WIN_SIZE - 1U);
    mb->dev->ops->bar0_write32(mb->dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + off, 0U);
    brcm_msgbuf_barrier(mb);
}

void brcm_msgbuf_irq_enable(brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized || mb->dev == NULL || mb->dev->ops == NULL) {
        return;
    }

    uint32_t mask_reg = mb->dev->pcie2_core_base + brcm_pcie2_mb_mask_off(mb->dev);
    uint32_t want_win = mask_reg & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (mb->dev->cur_bar0_win != want_win) {
        return;
    }

    uint32_t off = mask_reg & (BRCM_BAR0_WIN_SIZE - 1U);
    mb->dev->ops->bar0_write32(mb->dev->ops_ctx,
                               BRCM_BAR0_CORE_OFFSET + off,
                               brcm_msgbuf_d2h_mask(mb->dev));
    brcm_msgbuf_barrier(mb);
}

uint32_t brcm_msgbuf_isr_ack_and_mask(brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized || mb->dev == NULL || mb->dev->ops == NULL) {
        return 0U;
    }

    /*
     * Matches upstream Linux brcmf_pcie_quick_check_isr() + W1C ack:
     * mask MAILBOXMASK = 0 and W1C-clear MAILBOXINT at DIRQL, then DPC drains
     * rings and re-enables MAILBOXMASK so any concurrent D2H doorbell produces a
     * fresh rising edge on (MAILBOXINT & MAILBOXMASK).
     */
    uint32_t int_reg  = mb->dev->pcie2_core_base + brcm_pcie2_mb_int_off(mb->dev);
    uint32_t mask_reg = mb->dev->pcie2_core_base + brcm_pcie2_mb_mask_off(mb->dev);
    uint32_t want_win = int_reg & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (mb->dev->cur_bar0_win != want_win ||
        (mask_reg & ~(BRCM_BAR0_WIN_SIZE - 1U)) != want_win) {
        return 0U;
    }

    uint32_t int_off  = int_reg & (BRCM_BAR0_WIN_SIZE - 1U);
    uint32_t mask_off = mask_reg & (BRCM_BAR0_WIN_SIZE - 1U);
    uint32_t status   = mb->dev->ops->bar0_read32(mb->dev->ops_ctx,
                                                  BRCM_BAR0_CORE_OFFSET + int_off);
    if (status == 0U || status == 0xFFFFFFFFU) {
        return 0U;
    }

    mb->dev->ops->bar0_write32(mb->dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + mask_off, 0U);
    mb->dev->ops->bar0_write32(mb->dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + int_off, status);
    brcm_msgbuf_barrier(mb);
    return status;
}

uint32_t brcm_msgbuf_ack_and_rearm_msi(brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized || mb->dev == NULL || mb->dev->ops == NULL) {
        return 0U;
    }

    uint32_t int_reg  = mb->dev->pcie2_core_base + brcm_pcie2_mb_int_off(mb->dev);
    uint32_t mask_reg = mb->dev->pcie2_core_base + brcm_pcie2_mb_mask_off(mb->dev);
    uint32_t want_win = int_reg & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (mb->dev->cur_bar0_win != want_win ||
        (mask_reg & ~(BRCM_BAR0_WIN_SIZE - 1U)) != want_win) {
        return 0U;
    }

    uint32_t int_off  = int_reg & (BRCM_BAR0_WIN_SIZE - 1U);
    uint32_t mask_off = mask_reg & (BRCM_BAR0_WIN_SIZE - 1U);

    /* Force 0 -> enabled edge: disable mask, W1C stale MAILBOXINT, then re-enable mask */
    mb->dev->ops->bar0_write32(mb->dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + mask_off, 0U);
    uint32_t cleared = mb->dev->ops->bar0_read32(mb->dev->ops_ctx,
                                                 BRCM_BAR0_CORE_OFFSET + int_off);
    if (cleared != 0U && cleared != 0xFFFFFFFFU) {
        mb->dev->ops->bar0_write32(mb->dev->ops_ctx, BRCM_BAR0_CORE_OFFSET + int_off, cleared);
    } else {
        cleared = 0U;
    }
    mb->dev->ops->bar0_write32(mb->dev->ops_ctx,
                               BRCM_BAR0_CORE_OFFSET + mask_off,
                               brcm_msgbuf_d2h_mask(mb->dev));
    brcm_msgbuf_barrier(mb);
    return cleared;
}

uint32_t brcm_msgbuf_read_mb_int(const brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized || mb->dev == NULL || mb->dev->ops == NULL) {
        return 0U;
    }
    uint32_t int_reg  = mb->dev->pcie2_core_base + brcm_pcie2_mb_int_off(mb->dev);
    uint32_t want_win = int_reg & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (mb->dev->cur_bar0_win != want_win) {
        return 0xFFFFFFFFU;
    }
    return mb->dev->ops->bar0_read32(mb->dev->ops_ctx,
                                     BRCM_BAR0_CORE_OFFSET + (int_reg & (BRCM_BAR0_WIN_SIZE - 1U)));
}

uint32_t brcm_msgbuf_read_mb_mask(const brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized || mb->dev == NULL || mb->dev->ops == NULL) {
        return 0U;
    }
    uint32_t mask_reg = mb->dev->pcie2_core_base + brcm_pcie2_mb_mask_off(mb->dev);
    uint32_t want_win = mask_reg & ~(BRCM_BAR0_WIN_SIZE - 1U);
    if (mb->dev->cur_bar0_win != want_win) {
        return 0xFFFFFFFFU;
    }
    return mb->dev->ops->bar0_read32(mb->dev->ops_ctx,
                                     BRCM_BAR0_CORE_OFFSET + (mask_reg & (BRCM_BAR0_WIN_SIZE - 1U)));
}

/* ==========================================================================
 * IOCTL Request / Response Engine
 * ========================================================================== */

static brcm_status_t brcm_msgbuf_ioctl_submit_parts_ex(brcm_msgbuf_t *mb,
                                                       uint8_t        ifidx,
                                                       uint32_t       cmd,
                                                       bool           is_set,
                                                       const void    *p1,
                                                       size_t         len1,
                                                       const void    *p2,
                                                       size_t         len2,
                                                       const void    *p3,
                                                       size_t         len3,
                                                       size_t         min_total_len,
                                                       uint16_t      *out_trans_id,
                                                       uint32_t      *out_req_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if ((len1 > 0U && p1 == NULL) ||
        (len2 > 0U && p2 == NULL) ||
        (len3 > 0U && p3 == NULL)) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (len1 > BRCM_MSGBUF_MAX_IOCTL_BYTES ||
        len2 > (BRCM_MSGBUF_MAX_IOCTL_BYTES - len1) ||
        len3 > (BRCM_MSGBUF_MAX_IOCTL_BYTES - len1 - len2) ||
        min_total_len > BRCM_MSGBUF_MAX_IOCTL_BYTES) {
        return BRCM_ERR_INVALID_ARG;
    }
    size_t copy_len = len1 + len2 + len3;
    size_t payload_len = (min_total_len > copy_len) ? min_total_len : copy_len;

    /* Reserve a pending IOCTL tracking slot */
    int slot = -1;
    for (int i = 0; i < (int)BRCM_MSGBUF_MAX_PENDING_IOCTLS; i++) {
        if (!mb->pending[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        mb->last_msgbuf_err = (int32_t)BRCM_ERR_NO_SPACE;
        return BRCM_ERR_NO_SPACE;
    }

    uint16_t trans_id = mb->next_trans_id++;
    if (mb->next_trans_id == 0U) {
        mb->next_trans_id = 1U;
    }
    uint32_t req_id = mb->next_req_id++;
    if (mb->next_req_id == 0U) {
        mb->next_req_id = 1U;
    }

    /* Stage IOCTL payload into slot's dedicated 4 KiB DMA buffer (pipelined-IOCTL safe!) */
    uint8_t *dst = (uint8_t *)mb->ioctl_req_dma.vaddr +
                   ((size_t)slot * (size_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
    uint64_t req_buf_iova = mb->ioctl_req_dma.iova +
                            ((uint64_t)slot * (uint64_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
    size_t off = 0U;
    if (len1 > 0U) {
        brcm_memcpy(dst + off, p1, len1);
        off += len1;
    }
    if (len2 > 0U) {
        brcm_memcpy(dst + off, p2, len2);
        off += len2;
    }
    if (len3 > 0U) {
        brcm_memcpy(dst + off, p3, len3);
        off += len3;
    }
    if (payload_len > off) {
        brcm_memzero(dst + off, payload_len - off);
    }

    /*
     * Exact Linux struct msgbuf_ioctl_req_hdr (40 bytes on H2D_CTRL_SUBMIT,
     * brcmfmac/msgbuf.c:454-465):
     *   [0]      msgtype = 0x09 (BRCM_MSGTYPE_IOCTLPTR_REQ)
     *   [1]      ifidx
     *   [2]      flags = 0 (cmd WLC_SET_VAR / WLC_GET_VAR encodes direction)
     *   [3]      rsvd0
     *   [4..7]   request_id
     *   [8..11]  cmd (WLC_*)
     *   [12..13] trans_id
     *   [14..15] input_buf_len
     *   [16..17] output_buf_len
     *   [18..23] rsvd0[3] (6 bytes)
     *   [24..31] req_buf_addr (64-bit IOVA)
     *   [32..39] rsvd1 (8 bytes)
     */
    /* Match upstream Linux brcmf_msgbuf_tx_ioctl(): output_buf_len = payload_len */
    uint16_t out_buf_len = (payload_len > 0U)
                               ? (uint16_t)payload_len
                               : (is_set ? 0U : (uint16_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
    uint8_t item[BRCM_RING_ITEM_H2D_CTRL];
    brcm_memzero(item, sizeof(item));
    item[0] = (uint8_t)BRCM_MSGTYPE_IOCTLPTR_REQ;
    item[1] = ifidx;
    item[2] = 0U;
    item[3] = 0U;
    brcm_put_le32(item + 4U, req_id);
    brcm_put_le32(item + 8U, cmd);
    brcm_put_le16(item + 12U, trans_id);
    brcm_put_le16(item + 14U, (uint16_t)payload_len);
    brcm_put_le16(item + 16U, out_buf_len);
    brcm_put_le64(item + 24U, req_buf_iova);

    brcm_status_t st = brcm_ring_push(mb, BRCM_RING_H2D_CTRL_SUBMIT, item);
    if (st != BRCM_OK) {
        mb->last_msgbuf_err = (int32_t)st;
        return st;
    }

    mb->pending[slot].active   = true;
    mb->pending[slot].trans_id = trans_id;
    mb->pending[slot].req_id   = req_id;
    mb->pending[slot].cmd      = cmd;
    mb->pending[slot].is_set   = is_set;
    brcm_memzero(mb->pending[slot].iovar_name, sizeof(mb->pending[slot].iovar_name));
    if ((cmd == BRCM_WLC_SET_VAR || cmd == BRCM_WLC_GET_VAR) && p1 != NULL && len1 > 0U) {
        const uint8_t *s1 = (const uint8_t *)p1;
        size_t n = 0U;
        while (n < (sizeof(mb->pending[slot].iovar_name) - 1U) && n < len1 && s1[n] != 0U) {
            mb->pending[slot].iovar_name[n] = (char)s1[n];
            n++;
        }
        mb->pending[slot].iovar_name[n] = '\0';
    }
    mb->last_ioctl_cmd = cmd;
    brcm_memcpy(mb->last_ioctl_iovar, mb->pending[slot].iovar_name, sizeof(mb->last_ioctl_iovar));
    mb->ioctl_sent_count++;

    if (out_trans_id != NULL) {
        *out_trans_id = trans_id;
    }
    if (out_req_id != NULL) {
        *out_req_id = req_id;
    }

    return brcm_msgbuf_ring_doorbell(mb, 1U);
}

static brcm_status_t brcm_msgbuf_ioctl_submit_parts(brcm_msgbuf_t *mb,
                                                    uint8_t        ifidx,
                                                    uint32_t       cmd,
                                                    bool           is_set,
                                                    const void    *p1,
                                                    size_t         len1,
                                                    const void    *p2,
                                                    size_t         len2,
                                                    const void    *p3,
                                                    size_t         len3,
                                                    uint16_t      *out_trans_id,
                                                    uint32_t      *out_req_id)
{
    return brcm_msgbuf_ioctl_submit_parts_ex(mb, ifidx, cmd, is_set,
                                             p1, len1, p2, len2, p3, len3,
                                             0U, out_trans_id, out_req_id);
}

brcm_status_t brcm_msgbuf_ioctl_submit(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint32_t       cmd,
                                       bool           is_set,
                                       const void    *payload,
                                       size_t         payload_len,
                                       uint16_t      *out_trans_id,
                                       uint32_t      *out_req_id)
{
    return brcm_msgbuf_ioctl_submit_parts(mb, ifidx, cmd, is_set,
                                          payload, payload_len,
                                          NULL, 0U,
                                          NULL, 0U,
                                          out_trans_id, out_req_id);
}

static void brcm_msgbuf_repost_ioctlresp_slot(brcm_msgbuf_t *mb, uint32_t slot)
{
    if (mb == NULL || !mb->initialized || slot >= BRCM_MSGBUF_IOCTLRESP_COUNT) {
        return;
    }
    uint64_t iova = mb->ioctl_resp_dma.iova +
                    ((uint64_t)slot * (uint64_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
    brcm_status_t st = brcm_msgbuf_post_ctrl_buf_nobell(mb,
                                                        (uint8_t)BRCM_MSGTYPE_IOCTLRESP_BUF_POST,
                                                        BRCM_MSGBUF_IOCTLRESP_PKT_BASE + slot,
                                                        iova,
                                                        (uint16_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
    if (st == BRCM_OK) {
        mb->ioctlresp_repost_mask &= ~(1U << slot);
        (void)brcm_msgbuf_ring_doorbell(mb, 1U);
    } else {
        mb->ioctlresp_repost_mask |= (1U << slot);
    }
}

static void brcm_msgbuf_repost_eventbuf_slot(brcm_msgbuf_t *mb, uint32_t slot)
{
    if (mb == NULL || !mb->initialized || slot >= BRCM_MSGBUF_EVENT_BUF_COUNT) {
        return;
    }
    uint64_t iova = mb->event_pool_dma.iova +
                    ((uint64_t)slot * (uint64_t)BRCM_MSGBUF_EVENT_BUF_BYTES);
    brcm_status_t st = brcm_msgbuf_post_ctrl_buf_nobell(mb,
                                                        (uint8_t)BRCM_MSGTYPE_EVENT_BUF_POST,
                                                        BRCM_MSGBUF_EVENT_PKT_BASE + slot,
                                                        iova,
                                                        (uint16_t)BRCM_MSGBUF_EVENT_BUF_BYTES);
    if (st == BRCM_OK) {
        mb->eventbuf_repost_mask &= ~(1U << slot);
        (void)brcm_msgbuf_ring_doorbell(mb, 1U);
    } else {
        mb->eventbuf_repost_mask |= (1U << slot);
    }
}

uint32_t brcm_msgbuf_repost_pending_ctrl_bufs(brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized) {
        return 0U;
    }
    if ((mb->ioctlresp_repost_mask | mb->eventbuf_repost_mask) == 0U) {
        return 0U;
    }

    uint32_t reposted = 0U;
    bool ctrl_full = false;

    for (uint32_t i = 0U; !ctrl_full && i < BRCM_MSGBUF_IOCTLRESP_COUNT; i++) {
        if ((mb->ioctlresp_repost_mask & (1U << i)) == 0U) {
            continue;
        }
        uint64_t iova = mb->ioctl_resp_dma.iova +
                        ((uint64_t)i * (uint64_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
        brcm_status_t st = brcm_msgbuf_post_ctrl_buf_nobell(mb,
                                                            (uint8_t)BRCM_MSGTYPE_IOCTLRESP_BUF_POST,
                                                            BRCM_MSGBUF_IOCTLRESP_PKT_BASE + i,
                                                            iova,
                                                            (uint16_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
        if (st == BRCM_OK) {
            mb->ioctlresp_repost_mask &= ~(1U << i);
            reposted++;
            mb->ctrl_repost_retries++;
        } else if (st == BRCM_ERR_RING_FULL) {
            ctrl_full = true;
        }
    }

    for (uint32_t i = 0U; !ctrl_full && i < BRCM_MSGBUF_EVENT_BUF_COUNT; i++) {
        if ((mb->eventbuf_repost_mask & (1U << i)) == 0U) {
            continue;
        }
        uint64_t iova = mb->event_pool_dma.iova +
                        ((uint64_t)i * (uint64_t)BRCM_MSGBUF_EVENT_BUF_BYTES);
        brcm_status_t st = brcm_msgbuf_post_ctrl_buf_nobell(mb,
                                                            (uint8_t)BRCM_MSGTYPE_EVENT_BUF_POST,
                                                            BRCM_MSGBUF_EVENT_PKT_BASE + i,
                                                            iova,
                                                            (uint16_t)BRCM_MSGBUF_EVENT_BUF_BYTES);
        if (st == BRCM_OK) {
            mb->eventbuf_repost_mask &= ~(1U << i);
            reposted++;
            mb->ctrl_repost_retries++;
        } else if (st == BRCM_ERR_RING_FULL) {
            ctrl_full = true;
        }
    }

    if (reposted > 0U) {
        (void)brcm_msgbuf_ring_doorbell(mb, 1U);
    }
    return reposted;
}

void brcm_rx_repost_tracker_init(brcm_rx_repost_tracker_t *tr)
{
    if (tr == NULL) {
        return;
    }
    brcm_memzero(tr, sizeof(*tr));
}

void brcm_rx_repost_tracker_mark(brcm_rx_repost_tracker_t *tr, uint32_t slot_idx)
{
    if (tr == NULL || slot_idx >= BRCM_RX_REPOST_MAX_SLOTS) {
        return;
    }
    uint32_t word = slot_idx >> 6;
    uint64_t bit  = 1ULL << (slot_idx & 63U);
    if ((tr->pending_mask[word] & bit) == 0ULL) {
        tr->pending_mask[word] |= bit;
        tr->pending_count++;
    }
}

uint32_t brcm_rx_repost_tracker_retry(brcm_rx_repost_tracker_t *tr,
                                      brcm_msgbuf_t            *mb,
                                      uint64_t                  rx_slab_iova,
                                      uint16_t                  rx_buf_bytes,
                                      bool                      commit_and_bell)
{
    if (tr == NULL || mb == NULL || !mb->initialized ||
        tr->pending_count == 0U || rx_slab_iova == 0ULL || rx_buf_bytes == 0U) {
        return 0U;
    }

    uint32_t reposted = 0U;
    bool ring_full = false;
    for (uint32_t w = 0U; !ring_full && w < BRCM_RX_REPOST_WORDS; w++) {
        uint64_t mask = tr->pending_mask[w];
        if (mask == 0ULL) {
            continue;
        }
        for (uint32_t b = 0U; b < 64U && mask != 0ULL; b++) {
            uint64_t bit = 1ULL << b;
            if ((mask & bit) == 0ULL) {
                continue;
            }
            uint32_t slot_idx = (w << 6) | b;
            uint64_t iova = rx_slab_iova + ((uint64_t)slot_idx * (uint64_t)rx_buf_bytes);
            brcm_status_t st = brcm_msgbuf_post_rx_buf_batch(mb,
                                                             slot_idx + 1U,
                                                             iova,
                                                             rx_buf_bytes);
            if (st == BRCM_OK) {
                tr->pending_mask[w] &= ~bit;
                mask &= ~bit;
                if (tr->pending_count > 0U) {
                    tr->pending_count--;
                }
                reposted++;
                tr->retry_ok_count++;
            } else if (st == BRCM_ERR_RING_FULL) {
                ring_full = true;
                break;
            }
        }
    }

    if (reposted > 0U && commit_and_bell) {
        (void)brcm_msgbuf_commit_rx_post(mb, true);
    }
    return reposted;
}

brcm_status_t brcm_msgbuf_ctrl_poll(brcm_msgbuf_t          *mb,
                                    brcm_ctrl_cmplt_kind_t *out_kind,
                                    brcm_ioctl_result_t    *out_ioctl,
                                    void                   *resp_buf,
                                    size_t                  resp_cap,
                                    uint8_t                *out_event_buf,
                                    size_t                  event_cap,
                                    size_t                 *out_event_len)
{
    if (mb == NULL || !mb->initialized || out_kind == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    *out_kind = BRCM_CTRL_CMPLT_NONE;
    if (out_event_len != NULL) {
        *out_event_len = 0U;
    }

    /* Retry any previously deferred IOCTLRESP / EVENT buffer reposts first */
    if ((mb->ioctlresp_repost_mask | mb->eventbuf_repost_mask) != 0U) {
        (void)brcm_msgbuf_repost_pending_ctrl_bufs(mb);
    }

    for (uint32_t iter = 0U; iter < 32U; iter++) {
        uint8_t item[BRCM_RING_ITEM_D2H_CTRL_CMPLT];
        brcm_status_t st = brcm_ring_pop(mb, BRCM_RING_D2H_CTRL_COMPLETE, item);
        if (st != BRCM_OK) {
            return st;
        }

        uint8_t msgtype = item[0];
        if (msgtype == (uint8_t)BRCM_MSGTYPE_IOCTL_CMPLT) {
            /*
             * Exact Linux struct msgbuf_ioctl_resp_hdr (24 bytes):
             *   [0]      msgtype = 0x0C
             *   [1]      ifidx
             *   [2..3]   flags / rsvd
             *   [4..7]   request_id (either posted IOCTLRESP pktid or req_id)
             *   [8..9]   status (int16_t)
             *   [10..11] flow_ring_id
             *   [12..13] resp_len
             *   [14..15] trans_id
             *   [16..19] cmd
             *   [20..23] rsvd0
             */
            uint32_t pkt_or_req_id = brcm_get_le32(item + 4U);
            int16_t  status        = (int16_t)brcm_get_le16(item + 8U);
            uint16_t resp_len      = brcm_get_le16(item + 12U);
            uint16_t trans_id      = brcm_get_le16(item + 14U);
            uint32_t resp_cmd      = brcm_get_le32(item + 16U);

            /* Resolve consumed IOCTLRESP DMA slot FIRST so it is ALWAYS reposted even on
             * unmatched/late trans_id or malformed resp_len (prevents permanent slot leak). */
            const uint8_t *src_resp = (const uint8_t *)mb->ioctl_resp_dma.vaddr;
            uint32_t repost_slot = 0xFFFFFFFFU;
            if (pkt_or_req_id >= BRCM_MSGBUF_IOCTLRESP_PKT_BASE &&
                pkt_or_req_id < (BRCM_MSGBUF_IOCTLRESP_PKT_BASE + BRCM_MSGBUF_IOCTLRESP_COUNT)) {
                repost_slot = pkt_or_req_id - BRCM_MSGBUF_IOCTLRESP_PKT_BASE;
                src_resp = (const uint8_t *)mb->ioctl_resp_dma.vaddr +
                           ((size_t)repost_slot * (size_t)BRCM_MSGBUF_MAX_IOCTL_BYTES);
            }

            /* Match pending IOCTL slot by trans_id (real firmware puts IOCTLRESP pktid in req_id!) */
            int matched = -1;
            for (int i = 0; i < (int)BRCM_MSGBUF_MAX_PENDING_IOCTLS; i++) {
                if (mb->pending[i].active && mb->pending[i].trans_id == trans_id) {
                    matched = i;
                    break;
                }
            }
            if (matched < 0) {
                brcm_msgbuf_repost_ioctlresp_slot(mb, repost_slot);
                return BRCM_ERR_MISMATCH;
            }
            uint32_t orig_req_id = mb->pending[matched].req_id;
            uint32_t orig_cmd    = (resp_cmd != 0U) ? resp_cmd : mb->pending[matched].cmd;
            char failed_iovar[24];
            brcm_memcpy(failed_iovar, mb->pending[matched].iovar_name, sizeof(failed_iovar));
            mb->pending[matched].active = false;

            if (resp_len > BRCM_MSGBUF_MAX_IOCTL_BYTES) {
                brcm_msgbuf_repost_ioctlresp_slot(mb, repost_slot);
                return BRCM_ERR_BAD_FORMAT;
            }
            if (resp_buf != NULL && resp_len > 0U && src_resp != NULL) {
                size_t copy_len = resp_len < resp_cap ? (size_t)resp_len : resp_cap;
                brcm_memcpy(resp_buf, src_resp, copy_len);
            }

            /* Repost consumed IOCTL response buffer back to H2D_CTRL_SUBMIT (tracked if FULL) */
            brcm_msgbuf_repost_ioctlresp_slot(mb, repost_slot);

            mb->ioctl_resp_count++;
            mb->last_ioctl_status = (int32_t)status;
            if (status != 0) {
                mb->last_failed_ioctl_cmd    = orig_cmd;
                mb->last_failed_ioctl_status = (int32_t)status;
                brcm_memcpy(mb->last_failed_iovar, failed_iovar, sizeof(mb->last_failed_iovar));
            }

            if (out_ioctl != NULL) {
                out_ioctl->trans_id = trans_id;
                out_ioctl->req_id   = orig_req_id;
                out_ioctl->status   = status;
                out_ioctl->resp_len = resp_len;
                out_ioctl->cmd      = orig_cmd;
            }
            *out_kind = BRCM_CTRL_CMPLT_IOCTL;
            return BRCM_OK;
        }

        if (msgtype == (uint8_t)BRCM_MSGTYPE_WL_EVENT) {
            /*
             * Exact Linux struct msgbuf_rx_event (24 bytes on D2H_CTRL_COMPLETE):
             *   [0..7]   msg (request_id = EVENT_BUF_POST pktid)
             *   [8..11]  compl_hdr
             *   [12..13] event_data_len
             *   [14..15] seqnum
             */
            uint32_t evt_pktid = brcm_get_le32(item + 4U);
            uint16_t evt_len   = brcm_get_le16(item + 12U);
            if (evt_pktid >= BRCM_MSGBUF_EVENT_PKT_BASE &&
                evt_pktid < (BRCM_MSGBUF_EVENT_PKT_BASE + BRCM_MSGBUF_EVENT_BUF_COUNT) &&
                mb->event_pool_dma.vaddr != NULL) {
                uint32_t slot_i = evt_pktid - BRCM_MSGBUF_EVENT_PKT_BASE;
                const uint8_t *src = (const uint8_t *)mb->event_pool_dma.vaddr +
                                     ((size_t)slot_i * (size_t)BRCM_MSGBUF_EVENT_BUF_BYTES);
                /* Match Linux brcmf_msgbuf_process_event(): pull rx_dataoffset before trim(buflen) */
                uint32_t rx_off = (uint32_t)mb->shared.rx_dataoffset;
                if (rx_off <= BRCM_MSGBUF_EVENT_BUF_BYTES &&
                    (uint32_t)evt_len <= (BRCM_MSGBUF_EVENT_BUF_BYTES - rx_off) &&
                    out_event_buf != NULL && event_cap > 0U) {
                    size_t copy_len = (evt_len < event_cap) ? (size_t)evt_len : event_cap;
                    brcm_memcpy(out_event_buf, src + rx_off, copy_len);
                    if (out_event_len != NULL) {
                        *out_event_len = copy_len;
                    }
                }
                /* Repost consumed event buffer back to H2D_CTRL_SUBMIT (tracked if FULL) */
                brcm_msgbuf_repost_eventbuf_slot(mb, slot_i);
                mb->event_rx_count++;
                *out_kind = BRCM_CTRL_CMPLT_EVENT;
                return BRCM_OK;
            }
            continue;
        }

        if (msgtype == (uint8_t)BRCM_MSGTYPE_FLOW_RING_CREATE_C) {
            int16_t  fr_st = (int16_t)brcm_get_le16(item + 8U);
            uint16_t fr_id = brcm_get_le16(item + 10U);
            if (fr_id >= BRCM_MSGBUF_FLOWRING_ID_BASE) {
                uint16_t slot = (uint16_t)(fr_id - BRCM_MSGBUF_FLOWRING_ID_BASE);
                if (slot < BRCM_MSGBUF_MAX_FLOWRINGS && mb->flowrings[slot].active &&
                    !mb->flowrings[slot].delete_pending) {
                    if (fr_st == 0) {
                        mb->flowrings[slot].created = true;
                        mb->flowring_create_ok++;
                    } else {
                        mb->flowrings[slot].active  = false;
                        mb->flowrings[slot].created = false;
                    }
                }
            }
            continue;
        }

        if (msgtype == (uint8_t)BRCM_MSGTYPE_FLOW_RING_DELETE_C) {
            int16_t  fr_st = (int16_t)brcm_get_le16(item + 8U);
            uint16_t fr_id = brcm_get_le16(item + 10U);
            if (fr_id >= BRCM_MSGBUF_FLOWRING_ID_BASE) {
                uint16_t slot = (uint16_t)(fr_id - BRCM_MSGBUF_FLOWRING_ID_BASE);
                if (slot < BRCM_MSGBUF_MAX_FLOWRINGS && mb->flowrings[slot].active) {
                    mb->flowrings[slot].active         = false;
                    mb->flowrings[slot].created        = false;
                    mb->flowrings[slot].delete_pending = false;
                    if (fr_st == 0) {
                        mb->flowring_delete_ok++;
                    }
                }
            }
            continue;
        }

        if (msgtype == (uint8_t)BRCM_MSGTYPE_GEN_STATUS ||
            msgtype == (uint8_t)BRCM_MSGTYPE_RING_STATUS ||
            msgtype == (uint8_t)BRCM_MSGTYPE_IOCTLPTR_REQ_ACK) {
            /* Benign control status/ack messages: skip and poll next D2H item */
            continue;
        }

        return BRCM_ERR_BAD_FORMAT;
    }

    return BRCM_ERR_RING_EMPTY;
}

brcm_status_t brcm_msgbuf_ioctl_poll_complete(brcm_msgbuf_t       *mb,
                                              brcm_ioctl_result_t *out_res,
                                              void                *resp_buf,
                                              size_t               resp_cap)
{
    if (mb == NULL || !mb->initialized || out_res == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    for (uint32_t iter = 0U; iter < 16U; iter++) {
        brcm_ctrl_cmplt_kind_t kind = BRCM_CTRL_CMPLT_NONE;
        brcm_status_t st = brcm_msgbuf_ctrl_poll(mb, &kind, out_res, resp_buf, resp_cap,
                                                 NULL, 0U, NULL);
        if (st != BRCM_OK) {
            return st;
        }
        if (kind == BRCM_CTRL_CMPLT_IOCTL) {
            return BRCM_OK;
        }
    }
    return BRCM_ERR_RING_EMPTY;
}

void brcm_msgbuf_ioctl_cancel(brcm_msgbuf_t *mb, uint16_t trans_id)
{
    if (mb == NULL || trans_id == 0U) {
        return;
    }
    for (uint32_t i = 0U; i < BRCM_MSGBUF_MAX_PENDING_IOCTLS; i++) {
        if (mb->pending[i].active && mb->pending[i].trans_id == trans_id) {
            mb->pending[i].active = false;
            return;
        }
    }
}

bool brcm_msgbuf_ioctl_is_pending(const brcm_msgbuf_t *mb, uint16_t trans_id)
{
    if (mb == NULL || trans_id == 0U) {
        return false;
    }
    for (uint32_t i = 0U; i < BRCM_MSGBUF_MAX_PENDING_IOCTLS; i++) {
        if (mb->pending[i].active && mb->pending[i].trans_id == trans_id) {
            return true;
        }
    }
    return false;
}

size_t brcm_msgbuf_read_console(const brcm_msgbuf_t *mb, char *out_buf, size_t out_cap)
{
    if (out_buf == NULL || out_cap == 0U) {
        return 0U;
    }
    out_buf[0] = '\0';
    if (mb == NULL || mb->dev == NULL || mb->dev->ops == NULL ||
        mb->dev->ops->bar2_read32 == NULL || mb->shared.console_addr == 0U) {
        return 0U;
    }

    uint32_t con_off = 0U;
    if (brcm_tcm_rel_off(mb->dev, mb->shared.console_addr, 20U, &con_off) != BRCM_OK) {
        return 0U;
    }

    /* Upstream Linux brcmfmac/pcie.c:846-879 console struct offsets (+8 buf_addr, +12 bufsize, +16 write_idx) */
    uint32_t buf_addr  = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, con_off + 8U);
    uint32_t bufsize   = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, con_off + 12U);
    uint32_t write_idx = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, con_off + 16U);

    if (bufsize == 0U || bufsize > 0x40000U || write_idx > bufsize) {
        return 0U;
    }

    uint32_t buf_off = 0U;
    if (brcm_tcm_rel_off(mb->dev, buf_addr, bufsize, &buf_off) != BRCM_OK) {
        return 0U;
    }

    size_t max_chars = out_cap - 1U;
    if (max_chars == 0U) {
        return 0U;
    }

    /* Determine chronological tail window ending at wr (handling circular wraparound). */
    uint32_t wr = (write_idx == bufsize) ? 0U : write_idx;
    uint32_t probe_rel = (wr == 0U) ? (bufsize - 1U) : wr;
    uint32_t probe_off = buf_off + probe_rel;
    uint32_t probe_word = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, probe_off & ~3U);
    uint8_t  probe_byte = (uint8_t)((probe_word >> ((probe_off & 3U) * 8U)) & 0xFFU);

    uint32_t to_read = 0U;
    uint32_t start = 0U;
    if (wr >= (uint32_t)max_chars) {
        to_read = (uint32_t)max_chars;
        start   = wr - to_read;
    } else if (probe_byte != 0U) {
        /* Circular console buffer wrapped past bufsize: read last min(max_chars, bufsize) bytes */
        to_read = (bufsize < (uint32_t)max_chars) ? bufsize : (uint32_t)max_chars;
        start   = (wr + bufsize - to_read) % bufsize;
    } else if (wr > 0U) {
        to_read = wr;
        start   = 0U;
    } else {
        return 0U;
    }

    size_t out_n = 0U;
    uint32_t cached_word_off = 0xFFFFFFFFU;
    uint32_t cached_word = 0U;
    for (uint32_t i = 0U; i < to_read && out_n < max_chars; i++) {
        uint32_t rel = start + i;
        if (rel >= bufsize) {
            rel -= bufsize;
        }
        uint32_t byte_off = buf_off + rel;
        uint32_t word_off = byte_off & ~3U;
        if (word_off != cached_word_off) {
            cached_word = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, word_off);
            cached_word_off = word_off;
        }
        uint8_t ch = (uint8_t)((cached_word >> ((byte_off & 3U) * 8U)) & 0xFFU);
        if (ch == 0U || ch == '\r') {
            continue;
        }
        if (ch == '\n' || ch == '\t' || (ch >= 0x20U && ch <= 0x7EU)) {
            out_buf[out_n++] = (char)ch;
        }
    }
    out_buf[out_n] = '\0';
    return out_n;
}

bool brcm_msgbuf_check_fw_trap(const brcm_msgbuf_t *mb,
                               brcm_fw_trap_info_t *out_info)
{
    if (out_info != NULL) {
        brcm_memzero(out_info, sizeof(*out_info));
    }
    if (mb == NULL || !mb->initialized || mb->dev == NULL || mb->dev->ops == NULL ||
        mb->dev->ops->bar2_read32 == NULL || mb->shared.tcm_addr == 0U) {
        return false;
    }

    uint32_t shared_off = 0U;
    if (brcm_tcm_rel_off(mb->dev, mb->shared.tcm_addr,
                         BRCM_PCIE_SHARED_INFO_WIRE_SIZE, &shared_off) != BRCM_OK) {
        return false;
    }

    uint32_t flags = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, shared_off + 0U);
    if (flags == 0xFFFFFFFFU) {
        /* PCIe link-down / unmapped BAR2 read — not a valid TCM trap state */
        return false;
    }
    uint32_t trap_addr   = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, shared_off + 4U);
    uint32_t assert_line = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, shared_off + 16U);

    uint32_t d2h_mb_data = 0U;
    if (mb->shared.d2h_mb_data_ptr != 0U) {
        uint32_t mb_off = 0U;
        if (brcm_tcm_rel_off(mb->dev, mb->shared.d2h_mb_data_ptr, 4U, &mb_off) == BRCM_OK) {
            uint32_t raw_mb = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, mb_off);
            if (raw_mb != 0xFFFFFFFFU) {
                d2h_mb_data = raw_mb;
            }
        }
    }

    bool flag_trap = ((flags & (BRCM_PCIE_SHARED_TRAP | BRCM_PCIE_SHARED_ASSERT)) != 0U);
    bool addr_trap = (trap_addr != 0U && trap_addr != 0xFFFFFFFFU);
    bool halt_trap = ((d2h_mb_data & BRCM_D2H_DEV_FWHALT) != 0U);
    bool trapped   = (flag_trap || addr_trap || halt_trap);

    if (out_info != NULL) {
        out_info->trapped      = trapped;
        out_info->shared_flags = flags;
        out_info->trap_addr    = (trap_addr == 0xFFFFFFFFU) ? 0U : trap_addr;
        out_info->assert_line  = (assert_line == 0xFFFFFFFFU) ? 0U : assert_line;
        out_info->d2h_mb_data  = d2h_mb_data;
    }
    return trapped;
}

void brcm_fw_trap_recovery_init(brcm_fw_trap_recovery_t *rec)
{
    if (rec == NULL) {
        return;
    }
    brcm_memzero(rec, sizeof(*rec));
}

bool brcm_fw_trap_recovery_allow(brcm_fw_trap_recovery_t *rec, uint64_t now_ms)
{
    if (rec == NULL) {
        return false;
    }
    rec->total_traps++;

    if (rec->has_recovered) {
        if (now_ms < rec->last_recovery_ms ||
            (now_ms - rec->last_recovery_ms) < (uint64_t)BRCM_FW_TRAP_RECOVERY_COOLDOWN_MS) {
            rec->throttled_count++;
            return false;
        }
        if (now_ms < rec->window_start_ms ||
            (now_ms - rec->window_start_ms) >= (uint64_t)BRCM_FW_TRAP_RECOVERY_WINDOW_MS) {
            rec->window_start_ms = now_ms;
            rec->window_count    = 0U;
        }
        if (rec->window_count >= BRCM_FW_TRAP_RECOVERY_MAX_IN_WINDOW) {
            rec->throttled_count++;
            return false;
        }
    } else {
        rec->window_start_ms = now_ms;
        rec->window_count    = 0U;
    }

    rec->has_recovered    = true;
    rec->last_recovery_ms = now_ms;
    rec->window_count++;
    rec->total_recoveries++;
    return true;
}

void brcm_msgbuf_get_ctrl_indices(const brcm_msgbuf_t *mb,
                                  uint16_t            *out_h2d_w,
                                  uint16_t            *out_h2d_r,
                                  uint16_t            *out_d2h_w,
                                  uint16_t            *out_d2h_r)
{
    if (out_h2d_w != NULL) {
        *out_h2d_w = 0U;
    }
    if (out_h2d_r != NULL) {
        *out_h2d_r = 0U;
    }
    if (out_d2h_w != NULL) {
        *out_d2h_w = 0U;
    }
    if (out_d2h_r != NULL) {
        *out_d2h_r = 0U;
    }
    if (mb == NULL || !mb->initialized) {
        return;
    }
    const brcm_ring_t *h2d = &mb->rings[BRCM_RING_H2D_CTRL_SUBMIT];
    const brcm_ring_t *d2h = &mb->rings[BRCM_RING_D2H_CTRL_COMPLETE];
    if (out_h2d_w != NULL) {
        *out_h2d_w = brcm_ring_read_idx(mb, h2d->w_idx_off);
    }
    if (out_h2d_r != NULL) {
        *out_h2d_r = brcm_ring_read_idx(mb, h2d->r_idx_off);
    }
    if (out_d2h_w != NULL) {
        *out_d2h_w = brcm_ring_read_idx(mb, d2h->w_idx_off);
    }
    if (out_d2h_r != NULL) {
        *out_d2h_r = brcm_ring_read_idx(mb, d2h->r_idx_off);
    }
}

brcm_status_t brcm_msgbuf_enable_events(brcm_msgbuf_t *mb,
                                        uint8_t        ifidx,
                                        uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    uint8_t mask[BRCM_EVENTING_MASK_LEN];
    brcm_memzero(mask, sizeof(mask));
    static const uint8_t kEvents[] = {
        BRCM_EV_SET_SSID,
        BRCM_EV_DEAUTH,
        BRCM_EV_DEAUTH_IND,
        BRCM_EV_ASSOC,
        BRCM_EV_ASSOC_IND,
        BRCM_EV_REASSOC_IND,
        BRCM_EV_DISASSOC_IND,
        BRCM_EV_LINK,
        BRCM_EV_ROAM,
        BRCM_EV_SCAN_COMPLETE,
        BRCM_EV_PSK_SUP,
        BRCM_EV_IF,
        BRCM_EV_PFN_NET_FOUND,
        BRCM_EV_ACTION_FRAME,
        BRCM_EV_ACTION_FRAME_COMPLETE,
        BRCM_EV_ESCAN_RESULT,
        BRCM_EV_ASSOC_REQ_IE,
        BRCM_EV_ASSOC_RESP_IE,
        BRCM_EV_EXT_AUTH_REQ,
        BRCM_EV_EXT_AUTH_FRAME_RX
    };
    for (size_t i = 0U; i < (sizeof(kEvents) / sizeof(kEvents[0])); i++) {
        uint8_t ev = kEvents[i];
        mask[ev >> 3] |= (uint8_t)(1U << (ev & 7U));
    }
    return brcm_msgbuf_iovar_set(mb, ifidx, "event_msgs", mask, sizeof(mask), out_trans_id);
}

brcm_status_t brcm_msgbuf_enable_events_ex(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           bool           use_ext,
                                           uint8_t        mask_len,
                                           uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if (mask_len < BRCM_EVENTING_MASK_LEN || mask_len > BRCM_EVENTING_MASK_MAX_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }
    /* Same event set as brcm_msgbuf_enable_events(), padded to mask_len bytes. */
    uint8_t buf[BRCM_EVENTMSGS_EXT_HDR_LEN + BRCM_EVENTING_MASK_MAX_LEN];
    brcm_memzero(buf, sizeof(buf));
    uint8_t *mask = use_ext ? (buf + BRCM_EVENTMSGS_EXT_HDR_LEN) : buf;
    static const uint8_t kEvents[] = {
        BRCM_EV_SET_SSID, BRCM_EV_DEAUTH, BRCM_EV_DEAUTH_IND, BRCM_EV_ASSOC,
        BRCM_EV_ASSOC_IND, BRCM_EV_REASSOC_IND, BRCM_EV_DISASSOC_IND, BRCM_EV_LINK,
        BRCM_EV_ROAM, BRCM_EV_SCAN_COMPLETE, BRCM_EV_PSK_SUP, BRCM_EV_IF,
        BRCM_EV_PFN_NET_FOUND, BRCM_EV_ACTION_FRAME, BRCM_EV_ACTION_FRAME_COMPLETE,
        BRCM_EV_ESCAN_RESULT, BRCM_EV_ASSOC_REQ_IE, BRCM_EV_ASSOC_RESP_IE,
        BRCM_EV_EXT_AUTH_REQ, BRCM_EV_EXT_AUTH_FRAME_RX
    };
    for (size_t i = 0U; i < (sizeof(kEvents) / sizeof(kEvents[0])); i++) {
        uint8_t ev = kEvents[i];
        mask[ev >> 3] |= (uint8_t)(1U << (ev & 7U));
    }
    if (!use_ext) {
        return brcm_msgbuf_iovar_set(mb, ifidx, "event_msgs", buf, mask_len, out_trans_id);
    }
    /* bcmdhd eventmsgs_ext_t { u8 ver=1; u8 command=SET_MASK(3); u8 len; u8 maxgetsize; u8 mask[len]; } */
    buf[0] = BRCM_EVENTMSGS_EXT_VER;
    buf[1] = BRCM_EVENTMSGS_EXT_CMD_SET_MASK;
    buf[2] = mask_len;
    buf[3] = 0U;
    return brcm_msgbuf_iovar_set(mb, ifidx, "event_msgs_ext", buf,
                                 (size_t)BRCM_EVENTMSGS_EXT_HDR_LEN + mask_len, out_trans_id);
}

/* ==========================================================================
 * High-Level 802.11 Control Commands over MsgBuf IOCTL
 * ========================================================================== */

static size_t brcm_cstr_len_bounded(const char *s, size_t max_len)
{
    size_t n = 0U;
    if (s == NULL) {
        return 0U;
    }
    while (n < max_len && s[n] != '\0') {
        n++;
    }
    return n;
}

brcm_status_t brcm_msgbuf_iovar_get(brcm_msgbuf_t *mb,
                                    uint8_t        ifidx,
                                    const char    *iovar_name,
                                    size_t         min_resp_bytes,
                                    uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized || iovar_name == NULL || iovar_name[0] == '\0') {
        return BRCM_ERR_INVALID_ARG;
    }
    size_t name_len = brcm_cstr_len_bounded(iovar_name, 63U);
    if (name_len == 0U || iovar_name[name_len] != '\0') {
        return BRCM_ERR_INVALID_ARG;
    }
    size_t name_with_nul = name_len + 1U;
    size_t total_len = (min_resp_bytes > name_with_nul) ? min_resp_bytes : name_with_nul;
    if (total_len > BRCM_MSGBUF_MAX_IOCTL_BYTES) {
        return BRCM_ERR_INVALID_ARG;
    }
    /* Zero-pad directly in slot's 4 KiB DMA buffer to support up to 4 KiB WLC_GET_VAR
     * responses (e.g. assoc_info / assoc_req_ies / assoc_resp_ies) with zero stack bloat. */
    return brcm_msgbuf_ioctl_submit_parts_ex(mb, ifidx, BRCM_WLC_GET_VAR, false,
                                             iovar_name, name_with_nul,
                                             NULL, 0U,
                                             NULL, 0U,
                                             total_len,
                                             out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_iovar_set(brcm_msgbuf_t *mb,
                                    uint8_t        ifidx,
                                    const char    *iovar_name,
                                    const void    *data,
                                    size_t         data_len,
                                    uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized || iovar_name == NULL || iovar_name[0] == '\0') {
        return BRCM_ERR_INVALID_ARG;
    }
    size_t name_len = brcm_cstr_len_bounded(iovar_name, 63U);
    if (name_len == 0U || iovar_name[name_len] != '\0') {
        return BRCM_ERR_INVALID_ARG;
    }
    size_t name_with_nul = name_len + 1U;
    if (data_len > (BRCM_MSGBUF_MAX_IOCTL_BYTES - name_with_nul)) {
        return BRCM_ERR_NO_SPACE;
    }
    return brcm_msgbuf_ioctl_submit_parts(mb, ifidx, BRCM_WLC_SET_VAR, true,
                                          iovar_name, name_with_nul,
                                          data, data_len,
                                          NULL, 0U,
                                          out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_iovar_set_u32(brcm_msgbuf_t *mb,
                                        uint8_t        ifidx,
                                        const char    *iovar_name,
                                        uint32_t       value,
                                        uint16_t      *out_trans_id)
{
    uint8_t val_le[4];
    brcm_put_le32(val_le, value);
    return brcm_msgbuf_iovar_set(mb, ifidx, iovar_name, val_le, sizeof(val_le), out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_get_scan_ver(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint16_t      *out_trans_id)
{
    /* Query Broadcom "scan_ver" IOVAR ({le16 version=1, le16 length>=6, le16 scan_ver_major}). */
    return brcm_msgbuf_iovar_get(mb, ifidx, "scan_ver", 16U, out_trans_id);
}

uint8_t brcm_msgbuf_parse_scan_ver(int16_t        fw_status,
                                   const uint8_t *resp_buf,
                                   size_t         resp_len)
{
    if (fw_status != 0 || resp_buf == NULL || resp_len < 2U) {
        return 0U;
    }
    uint16_t w0 = brcm_get_le16(resp_buf + 0U);
    if (resp_len >= 6U) {
        uint16_t hdr_len = brcm_get_le16(resp_buf + 2U);
        if (w0 == 1U && hdr_len >= 6U && hdr_len <= 16U) {
            uint16_t major = brcm_get_le16(resp_buf + 4U);
            return (major >= 1U && major <= 4U) ? (uint8_t)major : 0U;
        }
    }
    return (w0 >= 1U && w0 <= 4U) ? (uint8_t)w0 : 0U;
}

brcm_status_t brcm_msgbuf_cmd_get_join_ver(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint16_t      *out_trans_id)
{
    /* Query Broadcom "join_ver" IOVAR ({le16 version=1, le16 length=8, le16 join_ver_major, u8 pad[2]}
     * or legacy 4-byte {le16 major, le16 minor}; 16-byte response buffer avoids matching 6-byte MAC). */
    return brcm_msgbuf_iovar_get(mb, ifidx, "join_ver", 16U, out_trans_id);
}

uint8_t brcm_msgbuf_parse_join_ver(int16_t        fw_status,
                                   const uint8_t *resp_buf,
                                   size_t         resp_len)
{
    if (fw_status != 0 || resp_buf == NULL || resp_len < 2U) {
        return 0U;
    }
    /* Modern Broadcom versioned header: {le16 version=1, le16 length>=6, le16 join_ver_major, ...} */
    uint16_t w0 = brcm_get_le16(resp_buf + 0U);
    if (resp_len >= 6U) {
        uint16_t hdr_len = brcm_get_le16(resp_buf + 2U);
        if (w0 == 1U && hdr_len >= 6U && hdr_len <= 16U) {
            uint16_t major = brcm_get_le16(resp_buf + 4U);
            if (major == 2U) {
                return 2U;
            }
            return (major == 1U) ? 1U : 0U;
        }
    }
    /* Legacy {__le16 major; __le16 minor;} and __le32 version carry major in bytes [0..1]. */
    return (w0 == 1U) ? 1U : 0U;
}

bool brcm_msgbuf_join_err_is_ver_mismatch(int16_t fw_status)
{
    return (fw_status == BRCM_BCME_VERSION ||
            fw_status == BRCM_BCME_BADLEN ||
            fw_status == BRCM_BCME_BUFTOOSHORT);
}

size_t brcm_msgbuf_build_join_plan(uint8_t              negotiated_join_ver,
                                   bool                 has_chanspec,
                                   brcm_join_op_kind_t *out_ops,
                                   size_t               max_ops)
{
    if (out_ops == NULL || max_ops == 0U) {
        return 0U;
    }
    size_t n = 0U;
    if (negotiated_join_ver == 2U) {
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V2_ALLCH; }
        if (has_chanspec && n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V2_CH; }
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V1_ALLCH; }
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_SSID_V1; }
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V0_ALLCH; }
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_SSID_V0; }
    } else if (negotiated_join_ver == 1U) {
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V1_ALLCH; }
        if (has_chanspec && n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V1_CH; }
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_SSID_V1; }
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V0_ALLCH; }
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_SSID_V0; }
    } else {
        /* Default v0 firmware (e.g. Apple M2 BCM4387 20.96.31.0.8.7.148): try 70B v0
         * with chanspec_num=0 (all channels) FIRST, never blindly sending 78B v1. */
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V0_ALLCH; }
        if (has_chanspec && n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_EXT_V0_CH; }
        if (n < max_ops) { out_ops[n++] = BRCM_JOIN_OP_SSID_V0; }
    }
    return n;
}

brcm_status_t brcm_msgbuf_cmd_get_mac(brcm_msgbuf_t *mb,
                                      uint8_t        ifidx,
                                      uint16_t      *out_trans_id)
{
    static const uint8_t iovar[] = "cur_etheraddr";
    uint8_t buf[32];
    brcm_memzero(buf, sizeof(buf));
    brcm_memcpy(buf, iovar, sizeof(iovar)); /* includes NUL terminator */
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_GET_VAR, false,
                                    buf, sizeof(iovar) + 6U, out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_set_infra(brcm_msgbuf_t *mb,
                                        uint8_t        ifidx,
                                        bool           infra,
                                        uint16_t      *out_trans_id)
{
    uint8_t val_le[4];
    brcm_put_le32(val_le, infra ? 1U : 0U);
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_INFRA, true,
                                    val_le, sizeof(val_le), out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_set_auth(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint32_t       auth_mode,
                                       uint16_t      *out_trans_id)
{
    uint8_t val_le[4];
    brcm_put_le32(val_le, auth_mode);
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_AUTH, true,
                                    val_le, sizeof(val_le), out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_set_wsec(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint32_t       wsec,
                                       uint16_t      *out_trans_id)
{
    uint8_t val_le[4];
    brcm_put_le32(val_le, wsec);
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_WSEC, true,
                                    val_le, sizeof(val_le), out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_set_wpa_auth(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint32_t       wpa_auth,
                                           uint16_t      *out_trans_id)
{
    uint8_t val_le[4];
    brcm_put_le32(val_le, wpa_auth);
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_WPA_AUTH, true,
                                    val_le, sizeof(val_le), out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_set_wpaie(brcm_msgbuf_t *mb,
                                        uint8_t        ifidx,
                                        const uint8_t *ie,
                                        size_t         ie_len,
                                        uint16_t      *out_trans_id)
{
    if (ie_len > BRCM_WPAIE_MAX_BYTES || (ie_len > 0U && ie == NULL)) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_iovar_set(mb, ifidx, "wpaie", ie, ie_len, out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_set_wlc_up(brcm_msgbuf_t *mb,
                                         uint8_t        ifidx,
                                         uint16_t      *out_trans_id)
{
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_UP, true,
                                    NULL, 0U, out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_set_wlc_down(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint16_t      *out_trans_id)
{
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_DOWN, true,
                                    NULL, 0U, out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_set_pm(brcm_msgbuf_t *mb,
                                     uint8_t        ifidx,
                                     uint32_t       pm_mode,
                                     uint16_t      *out_trans_id)
{
    if (pm_mode > BRCM_PM_FAST) {
        return BRCM_ERR_INVALID_ARG;
    }
    uint8_t v[4];
    brcm_put_le32(v, pm_mode);
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_PM, true,
                                    v, sizeof(v), out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_set_bw_cap(brcm_msgbuf_t *mb,
                                         uint8_t        ifidx,
                                         uint32_t       band,
                                         uint32_t       bw_cap_mask,
                                         uint16_t      *out_trans_id)
{
    uint8_t body[8];
    brcm_put_le32(body + 0U, band);
    brcm_put_le32(body + 4U, bw_cap_mask);
    return brcm_msgbuf_iovar_set(mb, ifidx, "bw_cap", body, sizeof(body), out_trans_id);
}

static uint16_t brcm_encode_scan_chanspec(uint16_t ch)
{
    /* Pass through already-encoded Broadcom chanspecs; convert bare IEEE channel numbers
     * into D11AC 20 MHz chanspecs (brcmu_d11.h: BW_20=0x1000, BND_2G=0x0000, BND_5G=0xC000). */
    if (ch > 0xFFU || ch == 0U) {
        return ch;
    }
    if (ch <= 14U) {
        return (uint16_t)(0x1000U | ch);
    }
    return (uint16_t)(0xC000U | 0x1000U | ch);
}

void brcm_scan_apply_connected_limits(brcm_scan_params_t *params)
{
    if (params == NULL) {
        return;
    }
    /* Force split-channel connected scan timing so background scans return to
     * home channel every ~25-60 ms and never cause 200-600 ms latency spikes. */
    params->home_time_ms    = BRCM_CONNECTED_SCAN_HOME_TIME_MS;
    params->active_time_ms  = BRCM_CONNECTED_SCAN_ACTIVE_TIME_MS;
    params->passive_time_ms = BRCM_CONNECTED_SCAN_PASSIVE_TIME_MS;
    params->nprobes         = BRCM_CONNECTED_SCAN_NPROBES;
}

brcm_status_t brcm_msgbuf_escan_abort(brcm_msgbuf_t *mb,
                                      uint8_t        ifidx,
                                      uint16_t       sync_id,
                                      uint8_t        scan_ver,
                                      uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if (scan_ver < BRCM_ESCAN_REQ_VERSION_V1 || scan_ver > BRCM_ESCAN_REQ_VERSION_V4) {
        scan_ver = BRCM_ESCAN_REQ_VERSION_V2;
    }

    uint8_t payload[128];
    brcm_memzero(payload, sizeof(payload));
    size_t off = 0U;

    if (scan_ver >= BRCM_ESCAN_REQ_VERSION_V2) {
        uint32_t fixed_sz = (scan_ver == BRCM_ESCAN_REQ_VERSION_V4)
                                ? BRCM_SCAN_PARAMS_V4_FIXED_SIZE
                                : BRCM_SCAN_PARAMS_V2_FIXED_SIZE;
        brcm_put_le32(payload + 0U, (uint32_t)scan_ver);
        brcm_put_le16(payload + 4U, BRCM_WL_SCAN_ACTION_ABORT);
        brcm_put_le16(payload + 6U, sync_id);
        brcm_put_le16(payload + 8U, (uint16_t)scan_ver);
        brcm_put_le16(payload + 10U, (uint16_t)fixed_sz);
        for (size_t i = 0U; i < 6U; i++) {
            payload[48U + i] = 0xFFU;
        }
        payload[54] = 2U; /* DOT11_BSSTYPE_ANY */
        size_t t_off = (scan_ver == BRCM_ESCAN_REQ_VERSION_V4) ? 64U : 60U;
        brcm_put_le32(payload + t_off + 0U,  0xFFFFFFFFU);
        brcm_put_le32(payload + t_off + 4U,  0xFFFFFFFFU);
        brcm_put_le32(payload + t_off + 8U,  0xFFFFFFFFU);
        brcm_put_le32(payload + t_off + 12U, 0xFFFFFFFFU);
        brcm_put_le32(payload + t_off + 16U, 0U);
        off = 8U + (size_t)fixed_sz;
    } else {
        brcm_put_le32(payload + off, BRCM_ESCAN_REQ_VERSION_V1);
        off += 4U;
        brcm_put_le16(payload + off, BRCM_WL_SCAN_ACTION_ABORT);
        off += 2U;
        brcm_put_le16(payload + off, sync_id);
        off += 2U;
        off += 4U + BRCM_MSGBUF_MAX_SSID_LEN; /* zeroed SSID */
        for (size_t i = 0U; i < 6U; i++) {
            payload[off++] = 0xFFU;
        }
        payload[off++] = 2U;
        payload[off++] = 0U;
        brcm_put_le32(payload + off, 0xFFFFFFFFU); off += 4U;
        brcm_put_le32(payload + off, 0xFFFFFFFFU); off += 4U;
        brcm_put_le32(payload + off, 0xFFFFFFFFU); off += 4U;
        brcm_put_le32(payload + off, 0xFFFFFFFFU); off += 4U;
        brcm_put_le32(payload + off, 0U);          off += 4U;
    }

    return brcm_msgbuf_iovar_set(mb, ifidx, "escan", payload, off, out_trans_id);
}

brcm_status_t brcm_msgbuf_escan_start_ver(brcm_msgbuf_t            *mb,
                                          uint8_t                   ifidx,
                                          const brcm_scan_params_t *params,
                                          uint16_t                  sync_id,
                                          uint8_t                   scan_ver,
                                          uint16_t                 *out_trans_id)
{
    if (params == NULL || params->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN ||
        params->nchannels > 64U) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (scan_ver < BRCM_ESCAN_REQ_VERSION_V1 || scan_ver > BRCM_ESCAN_REQ_VERSION_V4) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint8_t payload[512];
    brcm_memzero(payload, sizeof(payload));

    uint32_t wire_nprobes = (params->nprobes > 0U)
                                ? (uint32_t)params->nprobes
                                : 0xFFFFFFFFU;
    uint32_t wire_active  = (params->active_time_ms > 0U)
                                ? (uint32_t)params->active_time_ms
                                : 0xFFFFFFFFU;
    uint32_t wire_passive = (params->passive_time_ms > 0U)
                                ? (uint32_t)params->passive_time_ms
                                : 0xFFFFFFFFU;
    uint32_t wire_home    = (params->home_time_ms > 0U)
                                ? (uint32_t)params->home_time_ms
                                : 0xFFFFFFFFU;

    size_t off = 0U;
    if (scan_ver >= BRCM_ESCAN_REQ_VERSION_V2) {
        /*
         * Versioned Broadcom escan_params_le + scan_params_v{2,3,4}_le:
         *   [0..3]   escan version (2, 3, or 4)
         *   [4..5]   action  = 1 (WL_ESCAN_ACTION_START)
         *   [6..7]   sync_id
         *   params_v{2,3,4}_le:
         *   [8..9]   version = 2, 3, or 4
         *   [10..11] length  = fixed_size + roundup(2 * nchannels, 4) + 36 * n_ssids
         *   [12..47] ssid_le (0; SSIDs passed in trailing array)
         *   [48..53] bssid = FF:FF:FF:FF:FF:FF
         *   [54]     bss_type = 2 (DOT11_BSSTYPE_ANY)
         *   [55]     pad (v2) or ssid_type (v3/v4, 0 = standard)
         *   [56..59] scan_type (0=active, 1=passive)
         *   v4 only: [60..63] scan_type_ext = 0
         *   nprobes, active_time, passive_time, home_time,
         *   channel_num = (n_ssids << 16) | nchannels,
         *   followed by 4B-aligned channel_list[] and n_ssids * ssid_le (36B each).
         */
        uint32_t n_channels = (uint32_t)params->nchannels;
        uint32_t n_ssids    = (params->scan_type == 0U) ? 1U : 0U;
        uint32_t ch_bytes   = (n_channels > 0U) ? (((n_channels * 2U) + 3U) & ~3U) : 0U;
        uint32_t fixed_sz   = (scan_ver == BRCM_ESCAN_REQ_VERSION_V4)
                                  ? BRCM_SCAN_PARAMS_V4_FIXED_SIZE
                                  : BRCM_SCAN_PARAMS_V2_FIXED_SIZE;
        uint32_t body_len   = fixed_sz + ch_bytes + (n_ssids * 36U);

        brcm_put_le32(payload + 0U, (uint32_t)scan_ver);
        brcm_put_le16(payload + 4U, BRCM_WL_SCAN_ACTION_START);
        brcm_put_le16(payload + 6U, sync_id);

        brcm_put_le16(payload + 8U, (uint16_t)scan_ver);
        brcm_put_le16(payload + 10U, (uint16_t)body_len);
        for (size_t i = 0U; i < 6U; i++) {
            payload[48U + i] = 0xFFU;
        }
        payload[54] = 2U; /* DOT11_BSSTYPE_ANY */
        payload[55] = 0U; /* pad (v2) / ssid_type (v3/v4) */
        brcm_put_le32(payload + 56U, (params->scan_type != 0U) ? 1U : 0U);

        size_t t_off = 60U;
        if (scan_ver == BRCM_ESCAN_REQ_VERSION_V4) {
            brcm_put_le32(payload + t_off, 0U); /* scan_type_ext = 0 */
            t_off += 4U;
        }
        brcm_put_le32(payload + t_off + 0U,  wire_nprobes);
        brcm_put_le32(payload + t_off + 4U,  wire_active);
        brcm_put_le32(payload + t_off + 8U,  wire_passive);
        brcm_put_le32(payload + t_off + 12U, wire_home);
        brcm_put_le32(payload + t_off + 16U, (n_ssids << 16) | (n_channels & 0xFFFFU));

        off = t_off + 20U;
        for (uint32_t i = 0U; i < n_channels; i++) {
            brcm_put_le16(payload + off + (i * 2U),
                          brcm_encode_scan_chanspec(params->channels[i]));
        }
        off += ch_bytes;

        if (n_ssids > 0U) {
            brcm_put_le32(payload + off, (uint32_t)params->ssid_len);
            if (params->ssid_len > 0U) {
                brcm_memcpy(payload + off + 4U, params->ssid, params->ssid_len);
            }
            off += 36U;
        }
    } else {
        /* Legacy v1 Broadcom wl_escan_params_t payload (pre-v2 firmwares): */
        brcm_put_le32(payload + off, BRCM_ESCAN_REQ_VERSION_V1);
        off += 4U;
        brcm_put_le16(payload + off, BRCM_WL_SCAN_ACTION_START);
        off += 2U;
        brcm_put_le16(payload + off, sync_id);
        off += 2U;
        brcm_put_le32(payload + off, (uint32_t)params->ssid_len);
        off += 4U;
        if (params->ssid_len > 0U) {
            brcm_memcpy(payload + off, params->ssid, params->ssid_len);
        }
        off += BRCM_MSGBUF_MAX_SSID_LEN;
        for (size_t i = 0U; i < 6U; i++) {
            payload[off++] = 0xFFU;
        }
        payload[off++] = 2U; /* DOT11_BSSTYPE_ANY */
        payload[off++] = params->scan_type;
        brcm_put_le32(payload + off, wire_nprobes);
        off += 4U;
        brcm_put_le32(payload + off, wire_active);
        off += 4U;
        brcm_put_le32(payload + off, wire_passive);
        off += 4U;
        brcm_put_le32(payload + off, wire_home);
        off += 4U;
        brcm_put_le32(payload + off, (uint32_t)params->nchannels);
        off += 4U;
        for (uint16_t i = 0U; i < params->nchannels; i++) {
            brcm_put_le16(payload + off, brcm_encode_scan_chanspec(params->channels[i]));
            off += 2U;
        }
    }

    return brcm_msgbuf_iovar_set(mb, ifidx, "escan", payload, off, out_trans_id);
}

brcm_status_t brcm_msgbuf_escan_start_ex(brcm_msgbuf_t            *mb,
                                         uint8_t                   ifidx,
                                         const brcm_scan_params_t *params,
                                         uint16_t                  sync_id,
                                         bool                      use_v2,
                                         uint16_t                 *out_trans_id)
{
    return brcm_msgbuf_escan_start_ver(mb,
                                       ifidx,
                                       params,
                                       sync_id,
                                       use_v2 ? BRCM_ESCAN_REQ_VERSION_V2
                                              : BRCM_ESCAN_REQ_VERSION_V1,
                                       out_trans_id);
}

brcm_status_t brcm_msgbuf_escan_start(brcm_msgbuf_t            *mb,
                                      uint8_t                   ifidx,
                                      const brcm_scan_params_t *params,
                                      uint16_t                  sync_id,
                                      uint16_t                 *out_trans_id)
{
    bool use_v2 = false;
    if (mb != NULL) {
        if (mb->shared.version >= BRCM_PCIE_SHARED_VERSION_7 ||
            (mb->dev != NULL &&
             (mb->dev->chip_id == BRCM_CHIP_ID_4387 ||
              mb->dev->chip_id == BRCM_CHIP_ID_4388))) {
            use_v2 = true;
        }
    }
    return brcm_msgbuf_escan_start_ex(mb, ifidx, params, sync_id, use_v2, out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_scan(brcm_msgbuf_t            *mb,
                                   uint8_t                   ifidx,
                                   const brcm_scan_params_t *params,
                                   uint16_t                 *out_trans_id)
{
    return brcm_msgbuf_escan_start(mb, ifidx, params, 1U, out_trans_id);
}

brcm_status_t brcm_msgbuf_set_security(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint32_t       wsec,
                                       uint32_t       wpa_auth,
                                       uint32_t       mfp,
                                       uint32_t       auth_mode)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }

    /* Host supplicant (Windows WiFiCx / nwifi.sys) performs the 4-way handshake and
     * installs PTK/GTK via WDI_SET_ADD_CIPHER_KEYS, so disable firmware supplicant. */
    (void)brcm_msgbuf_iovar_set_u32(mb, ifidx, "sup_wpa", 0U, NULL);
    brcm_status_t st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "wsec", wsec, NULL);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "wpa_auth", wpa_auth, NULL);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "mfp", mfp, NULL);
    if (st != BRCM_OK) {
        return st;
    }
    return brcm_msgbuf_iovar_set_u32(mb, ifidx, "auth", auth_mode, NULL);
}

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(_MSC_VER)
#define BRCM_MSGBUF_STATIC_ASSERT(cond, name, msg) _Static_assert((cond), msg)
#else
#define BRCM_MSGBUF_STATIC_ASSERT(cond, name, msg) \
    typedef char brcm_msgbuf_static_assert_##name[(cond) ? 1 : -1]
#endif

BRCM_MSGBUF_STATIC_ASSERT(BRCM_EXT_JOIN_V0_BODY_SIZE == (36U + 20U + 12U + 2U),
                          ext_join_v0_size,
                          "ext join v0 body size must be 70 bytes");
BRCM_MSGBUF_STATIC_ASSERT(BRCM_EXT_JOIN_V1_BODY_SIZE == (4U + 36U + 20U + 16U + 2U),
                          ext_join_v1_size,
                          "ext join v1 body size must be 78 bytes");
BRCM_MSGBUF_STATIC_ASSERT(BRCM_EXT_JOIN_V2_BODY_SIZE == (4U + 36U + 20U + 20U + 2U),
                          ext_join_v2_size,
                          "ext join v2 body size must be 82 bytes");
BRCM_MSGBUF_STATIC_ASSERT(BRCM_JOIN_SET_SSID_V0_SIZE == (36U + 12U),
                          set_ssid_v0_size,
                          "WLC_SET_SSID v0 size must be 48 bytes");
BRCM_MSGBUF_STATIC_ASSERT(BRCM_JOIN_SET_SSID_V1_SIZE == (36U + 16U),
                          set_ssid_v1_size,
                          "WLC_SET_SSID v1 size must be 52 bytes");

static size_t brcm_join_write_ssid_le(uint8_t *dst, const uint8_t *ssid, uint8_t ssid_len)
{
    brcm_put_le32(dst + 0U, (uint32_t)ssid_len);
    if (ssid_len > 0U) {
        brcm_memcpy(dst + 4U, ssid, ssid_len);
    }
    return 36U;
}

static size_t brcm_join_write_scan_le(uint8_t *dst)
{
    /* brcmf_join_scan_params_le (fwil_types.h:688-703):
     *   [0]      scan_type = 0
     *   [1..3]   pad[3] = 0
     *   [4..7]   nprobes = -1
     *   [8..11]  active_time = -1
     *   [12..15] passive_time = -1
     *   [16..19] home_time = -1
     */
    dst[0] = 0U;
    brcm_put_le32(dst + 4U, 0xFFFFFFFFU);
    brcm_put_le32(dst + 8U, 0xFFFFFFFFU);
    brcm_put_le32(dst + 12U, 0xFFFFFFFFU);
    brcm_put_le32(dst + 16U, 0xFFFFFFFFU);
    return 20U;
}

static void brcm_join_write_bssid(uint8_t *dst, const brcm_connect_params_t *params)
{
    bool non_zero_bssid = params->has_bssid;
    if (!non_zero_bssid) {
        for (size_t i = 0U; i < 6U; i++) {
            if (params->bssid[i] != 0U) {
                non_zero_bssid = true;
                break;
            }
        }
    }
    if (non_zero_bssid) {
        brcm_memcpy(dst, params->bssid, 6U);
    } else {
        /* Upstream brcmf_joinscan_set_bssid() uses FF:FF:FF:FF:FF:FF for "any BSS" */
        for (size_t i = 0U; i < 6U; i++) {
            dst[i] = 0xFFU;
        }
    }
}

static brcm_status_t brcm_msgbuf_cmd_ext_join_v1_ex(brcm_msgbuf_t               *mb,
                                                    const brcm_connect_params_t *params,
                                                    bool                         include_chanspec,
                                                    uint16_t                    *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if (params == NULL || params->ssid_len == 0U ||
        params->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact upstream Linux brcmf_ext_join_params_v1_le (78 bytes, WCC v1 firmware):
     *   [0..1]   __le16 version = 1
     *   [2..3]   __le16 pad = 0
     *   [4..39]  ssid_le (36B)
     *   [40..59] scan_le (20B)
     *   [60..61] assoc_v1_le.version = 1
     *   [62..63] assoc_v1_le.flags = 0
     *   [64..69] assoc_v1_le.bssid[6] (target or FF:FF:FF:FF:FF:FF)
     *   [70..71] assoc_v1_le.bssid_cnt = 0
     *   [72..75] assoc_v1_le.chanspec_num (0 or 1)
     *   [76..77] assoc_v1_le.chanspec_list[0]
     */
    uint8_t body[BRCM_EXT_JOIN_V1_BODY_SIZE];
    brcm_memzero(body, sizeof(body));
    brcm_put_le16(body + 0U, 1U);
    size_t off = 4U;
    off += brcm_join_write_ssid_le(body + off, params->ssid, params->ssid_len);
    off += brcm_join_write_scan_le(body + off);
    brcm_put_le16(body + off, 1U);
    off += 2U;
    brcm_put_le16(body + off, 0U);
    off += 2U;
    brcm_join_write_bssid(body + off, params);
    off += 6U;
    brcm_put_le16(body + off, 0U);
    off += 2U;
    if (include_chanspec && params->chanspec != 0U) {
        brcm_put_le32(body + off, 1U);
        off += 4U;
        brcm_put_le16(body + off, params->chanspec);
        off += 2U;
    } else {
        brcm_put_le32(body + off, 0U);
        off += 4U;
        brcm_put_le16(body + off, 0U);
        off += 2U;
    }
    if (off != sizeof(body)) {
        return BRCM_ERR_BAD_FORMAT;
    }
    return brcm_msgbuf_iovar_set(mb, params->ifidx, "join", body, sizeof(body), out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_ext_join_v1(brcm_msgbuf_t               *mb,
                                          const brcm_connect_params_t *params,
                                          uint16_t                    *out_trans_id)
{
    return brcm_msgbuf_cmd_ext_join_v1_ex(mb, params, true, out_trans_id);
}

static brcm_status_t brcm_msgbuf_cmd_ext_join_v0_ex(brcm_msgbuf_t               *mb,
                                                    const brcm_connect_params_t *params,
                                                    bool                         include_chanspec,
                                                    uint16_t                    *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if (params == NULL || params->ssid_len == 0U ||
        params->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact upstream Linux brcmf_ext_join_params_le (70 bytes, v0):
     *   [0..35]  ssid_le (36B)
     *   [36..55] scan_le (20B)
     *   [56..61] assoc_le.bssid[6] (target or FF:FF:FF:FF:FF:FF)
     *   [62..63] assoc_le.bssid_cnt = 0
     *   [64..67] assoc_le.chanspec_num (0 or 1)
     *   [68..69] assoc_le.chanspec_list[0]
     */
    uint8_t body[BRCM_EXT_JOIN_V0_BODY_SIZE];
    brcm_memzero(body, sizeof(body));
    size_t off = 0U;
    off += brcm_join_write_ssid_le(body + off, params->ssid, params->ssid_len);
    off += brcm_join_write_scan_le(body + off);
    brcm_join_write_bssid(body + off, params);
    off += 6U;
    brcm_put_le16(body + off, 0U);
    off += 2U;
    if (include_chanspec && params->chanspec != 0U) {
        brcm_put_le32(body + off, 1U);
        off += 4U;
        brcm_put_le16(body + off, params->chanspec);
        off += 2U;
    } else {
        brcm_put_le32(body + off, 0U);
        off += 4U;
        brcm_put_le16(body + off, 0U);
        off += 2U;
    }
    if (off != sizeof(body)) {
        return BRCM_ERR_BAD_FORMAT;
    }
    return brcm_msgbuf_iovar_set(mb, params->ifidx, "join", body, sizeof(body), out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_ext_join_v0(brcm_msgbuf_t               *mb,
                                          const brcm_connect_params_t *params,
                                          uint16_t                    *out_trans_id)
{
    return brcm_msgbuf_cmd_ext_join_v0_ex(mb, params, true, out_trans_id);
}

static brcm_status_t brcm_msgbuf_cmd_ext_join_v2_ex(brcm_msgbuf_t               *mb,
                                                    const brcm_connect_params_t *params,
                                                    bool                         include_chanspec,
                                                    uint16_t                    *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if (params == NULL || params->ssid_len == 0U ||
        params->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Extended join v2 (82 bytes, Wi-Fi 6E/7 ML-capable Broadcom firmware):
     *   [0..1]   __le16 version = 2
     *   [2..3]   __le16 pad = 0
     *   [4..39]  ssid_le (36B)
     *   [40..59] scan_v1_le (20B: scan_type=0, ml_scan_mode=0, pad[2]=0, nprobes/times=-1)
     *   [60..61] assoc_v2_le.version = 2
     *   [62..63] assoc_v2_le.flags = 0
     *   [64..69] assoc_v2_le.bssid[6] (target or FF:FF:FF:FF:FF:FF)
     *   [70..71] assoc_v2_le.bssid_cnt = 0
     *   [72..75] assoc_v2_le.ml_assoc_scan_params = 0
     *   [76..79] assoc_v2_le.chanspec_num (0 or 1)
     *   [80..81] assoc_v2_le.chanspec_list[0]
     */
    uint8_t body[BRCM_EXT_JOIN_V2_BODY_SIZE];
    brcm_memzero(body, sizeof(body));
    brcm_put_le16(body + 0U, 2U);
    size_t off = 4U;
    off += brcm_join_write_ssid_le(body + off, params->ssid, params->ssid_len);
    off += brcm_join_write_scan_le(body + off);
    brcm_put_le16(body + off, 2U);
    off += 2U;
    brcm_put_le16(body + off, 0U);
    off += 2U;
    brcm_join_write_bssid(body + off, params);
    off += 6U;
    brcm_put_le16(body + off, 0U);
    off += 2U;
    brcm_put_le32(body + off, 0U); /* ml_assoc_scan_params */
    off += 4U;
    if (include_chanspec && params->chanspec != 0U) {
        brcm_put_le32(body + off, 1U);
        off += 4U;
        brcm_put_le16(body + off, params->chanspec);
        off += 2U;
    } else {
        brcm_put_le32(body + off, 0U);
        off += 4U;
        brcm_put_le16(body + off, 0U);
        off += 2U;
    }
    if (off != sizeof(body)) {
        return BRCM_ERR_BAD_FORMAT;
    }
    return brcm_msgbuf_iovar_set(mb, params->ifidx, "join", body, sizeof(body), out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_join_op(brcm_msgbuf_t               *mb,
                                      const brcm_connect_params_t *params,
                                      brcm_join_op_kind_t          op_kind,
                                      uint16_t                    *out_trans_id)
{
    switch (op_kind) {
    case BRCM_JOIN_OP_EXT_V0_ALLCH:
        return brcm_msgbuf_cmd_ext_join_v0_ex(mb, params, false, out_trans_id);
    case BRCM_JOIN_OP_EXT_V0_CH:
        return brcm_msgbuf_cmd_ext_join_v0_ex(mb, params, true, out_trans_id);
    case BRCM_JOIN_OP_SSID_V0:
        return brcm_msgbuf_cmd_set_ssid_join(mb, params, false, out_trans_id);
    case BRCM_JOIN_OP_EXT_V1_ALLCH:
        return brcm_msgbuf_cmd_ext_join_v1_ex(mb, params, false, out_trans_id);
    case BRCM_JOIN_OP_EXT_V1_CH:
        return brcm_msgbuf_cmd_ext_join_v1_ex(mb, params, true, out_trans_id);
    case BRCM_JOIN_OP_SSID_V1:
        return brcm_msgbuf_cmd_set_ssid_join(mb, params, true, out_trans_id);
    case BRCM_JOIN_OP_EXT_V2_ALLCH:
        return brcm_msgbuf_cmd_ext_join_v2_ex(mb, params, false, out_trans_id);
    case BRCM_JOIN_OP_EXT_V2_CH:
        return brcm_msgbuf_cmd_ext_join_v2_ex(mb, params, true, out_trans_id);
    default:
        return BRCM_ERR_INVALID_ARG;
    }
}

brcm_status_t brcm_msgbuf_cmd_set_ssid_join(brcm_msgbuf_t               *mb,
                                            const brcm_connect_params_t *params,
                                            bool                         use_v1,
                                            uint16_t                    *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if (params == NULL || params->ssid_len == 0U ||
        params->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact upstream Linux brcmf_join_params{_v1} over direct WLC_SET_SSID (26):
     *   v1 (52B): ssid_le[36] + assoc_v1_le { version=1, flags=0, bssid[6], bssid_cnt=0, chanspec_num=0 }
     *   v0 (48B): ssid_le[36] + assoc_le    { bssid[6], bssid_cnt=0, chanspec_num=0 }
     */
    uint8_t body[BRCM_JOIN_SET_SSID_V1_SIZE];
    brcm_memzero(body, sizeof(body));
    size_t off = brcm_join_write_ssid_le(body, params->ssid, params->ssid_len);
    if (use_v1) {
        brcm_put_le16(body + off, 1U);
        off += 2U;
        brcm_put_le16(body + off, 0U);
        off += 2U;
    }
    brcm_join_write_bssid(body + off, params);
    off += 6U;
    brcm_put_le16(body + off, 0U); /* bssid_cnt = 0 */
    off += 2U;
    brcm_put_le32(body + off, 0U); /* chanspec_num = 0 */
    off += 4U;

    size_t expected = use_v1 ? BRCM_JOIN_SET_SSID_V1_SIZE : BRCM_JOIN_SET_SSID_V0_SIZE;
    if (off != expected) {
        return BRCM_ERR_BAD_FORMAT;
    }
    return brcm_msgbuf_ioctl_submit(mb, params->ifidx, BRCM_WLC_SET_SSID, true,
                                    body, expected, out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_disassoc_ex(brcm_msgbuf_t *mb,
                                          uint8_t        ifidx,
                                          const uint8_t  bssid[6],
                                          uint16_t       reason_code,
                                          uint16_t      *out_trans_id)
{
    /* struct brcmf_scb_val_le (12 bytes): __le32 val (reason) + u8 ea[6] + u8 pad[2] */
    uint8_t scb[BRCM_SCB_VAL_WIRE_SIZE];
    brcm_memzero(scb, sizeof(scb));
    brcm_put_le32(scb + 0U, (uint32_t)reason_code);
    if (bssid != NULL) {
        brcm_memcpy(scb + 4U, bssid, 6U);
    }
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_DISASSOC, true,
                                    scb, sizeof(scb), out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_join(brcm_msgbuf_t               *mb,
                               const brcm_connect_params_t *params,
                               uint16_t                    *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if (params == NULL || params->ssid_len == 0U ||
        params->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    if (params->configure_security || params->wsec != 0U ||
        params->wpa_auth != 0U || params->mfp != 0U || params->auth_type != 0U) {
        uint32_t wsec      = params->wsec;
        uint32_t wpa_auth  = params->wpa_auth;
        uint32_t mfp       = params->mfp;
        uint32_t auth_mode = params->auth_mode;

        if (!params->configure_security) {
            if (params->auth_type == 1U) {
                wsec      = BRCM_WSEC_AES;
                wpa_auth  = BRCM_WPA_AUTH_WPA2_PSK;
                mfp       = BRCM_MFP_CAPABLE;
                auth_mode = BRCM_AUTH_OPEN;
            } else if (params->auth_type == 2U) {
                wsec      = BRCM_WSEC_AES;
                wpa_auth  = BRCM_WPA_AUTH_SAE;
                mfp       = BRCM_MFP_REQUIRED;
                auth_mode = BRCM_AUTH_SAE;
            }
        }
        brcm_status_t sec_st = brcm_msgbuf_set_security(mb, params->ifidx,
                                                        wsec, wpa_auth, mfp, auth_mode);
        if (sec_st != BRCM_OK) {
            return sec_st;
        }
    }

    /*
     * Broadcom wl_extjoin_params_t for "join" IOVAR (64 bytes):
     *   [0..3]   ssid_len (LE32)
     *   [4..35]  ssid[32]
     *   [36]     scan.scan_type = 0
     *   [37..39] pad
     *   [40..43] scan.nprobes = -1 (default)
     *   [44..47] scan.active_time = -1 (default)
     *   [48..51] scan.passive_time = -1 (default)
     *   [52..55] scan.home_time = -1 (default)
     *   [56..61] assoc.bssid[6] (target BSSID or FF:FF:FF:FF:FF:FF wildcard)
     *   [62..63] pad
     *   [64..67] assoc.chanspec_num (0 or 1)
     *   [68..69] assoc.chanspec_list[0]
     */
    uint8_t join_buf[72];
    brcm_memzero(join_buf, sizeof(join_buf));
    brcm_put_le32(join_buf + 0U, (uint32_t)params->ssid_len);
    brcm_memcpy(join_buf + 4U, params->ssid, params->ssid_len);
    brcm_put_le32(join_buf + 40U, 0xFFFFFFFFU);
    brcm_put_le32(join_buf + 44U, 0xFFFFFFFFU);
    brcm_put_le32(join_buf + 48U, 0xFFFFFFFFU);
    brcm_put_le32(join_buf + 52U, 0xFFFFFFFFU);

    bool non_zero_bssid = params->has_bssid;
    if (!non_zero_bssid) {
        for (size_t i = 0U; i < 6U; i++) {
            if (params->bssid[i] != 0U) {
                non_zero_bssid = true;
                break;
            }
        }
    }
    if (non_zero_bssid) {
        brcm_memcpy(join_buf + 56U, params->bssid, 6U);
    } else {
        for (size_t i = 0U; i < 6U; i++) {
            join_buf[56U + i] = 0xFFU;
        }
    }

    size_t join_len = 68U;
    if (params->chanspec != 0U) {
        brcm_put_le32(join_buf + 64U, 1U);
        brcm_put_le16(join_buf + 68U, params->chanspec);
        join_len = 70U;
    }

    return brcm_msgbuf_iovar_set(mb, params->ifidx, "join", join_buf, join_len, out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_connect(brcm_msgbuf_t               *mb,
                                      const brcm_connect_params_t *params,
                                      uint16_t                    *out_trans_id)
{
    if (params == NULL || params->ssid_len == 0U ||
        params->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint8_t buf[48];
    brcm_memzero(buf, sizeof(buf));
    brcm_put_le32(buf + 0U, (uint32_t)params->ssid_len);
    brcm_memcpy(buf + 4U, params->ssid, params->ssid_len);
    brcm_memcpy(buf + 36U, params->bssid, 6U);
    brcm_put_le16(buf + 42U, params->auth_type);

    return brcm_msgbuf_ioctl_submit(mb, params->ifidx, BRCM_WLC_SET_SSID, true,
                                    buf, sizeof(buf), out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_cmd_disconnect(brcm_msgbuf_t *mb,
                                         uint8_t        ifidx,
                                         uint16_t      *out_trans_id)
{
    uint8_t zero[4] = {0, 0, 0, 0};
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_DISASSOC, true,
                                    zero, sizeof(zero), out_trans_id, NULL);
}

brcm_status_t brcm_msgbuf_set_wsec_key(brcm_msgbuf_t         *mb,
                                       uint8_t                ifidx,
                                       const brcm_wsec_key_t *key,
                                       uint16_t              *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    if (key == NULL || key->key_len > BRCM_WSEC_MAX_KEY_LEN || key->key_index > 5U) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Broadcom struct brcmf_wsec_key_le (164 bytes) */
    uint8_t wire[BRCM_WSEC_KEY_WIRE_SIZE];
    brcm_memzero(wire, sizeof(wire));

    brcm_put_le32(wire + 0U, key->key_index);
    if (!key->is_delete && key->key_len > 0U) {
        brcm_put_le32(wire + 4U, key->key_len);
        brcm_memcpy(wire + 8U, key->key_data, key->key_len);
        brcm_put_le32(wire + 112U, key->algo);
        brcm_put_le32(wire + 116U, key->flags);
        brcm_put_le32(wire + 132U, key->iv_initialized ? 1U : 0U);
        brcm_put_le32(wire + 140U, key->rxiv_hi);
        brcm_put_le16(wire + 144U, key->rxiv_lo);
    } else {
        brcm_put_le32(wire + 4U, 0U);
        brcm_put_le32(wire + 112U, BRCM_CRYPTO_ALGO_OFF);
    }
    if (key->is_pairwise) {
        brcm_memcpy(wire + 156U, key->peer_mac, 6U);
    }

    return brcm_msgbuf_iovar_set(mb, ifidx, "wsec_key", wire, sizeof(wire), out_trans_id);
}

brcm_status_t brcm_msgbuf_delete_wsec_key(brcm_msgbuf_t *mb,
                                          uint8_t        ifidx,
                                          uint32_t       key_index,
                                          const uint8_t  peer_mac[6],
                                          uint16_t      *out_trans_id)
{
    brcm_wsec_key_t del_key;
    brcm_memzero(&del_key, sizeof(del_key));
    del_key.key_index = key_index;
    del_key.is_delete = true;
    if (peer_mac != NULL) {
        bool non_zero = false;
        for (size_t i = 0U; i < 6U; i++) {
            if (peer_mac[i] != 0U) {
                non_zero = true;
                break;
            }
        }
        if (non_zero) {
            del_key.is_pairwise = true;
            brcm_memcpy(del_key.peer_mac, peer_mac, 6U);
        }
    }
    return brcm_msgbuf_set_wsec_key(mb, ifidx, &del_key, out_trans_id);
}

brcm_status_t brcm_msgbuf_set_radio_state(brcm_msgbuf_t *mb,
                                          uint8_t        ifidx,
                                          bool           radio_on,
                                          uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_NOT_READY;
    }

    if (radio_on) {
        brcm_status_t st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "mpc", 0U, NULL);
        if (st != BRCM_OK) {
            return st;
        }
        return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_UP, true,
                                        NULL, 0U, out_trans_id, NULL);
    }

    brcm_status_t st = brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_DOWN, true,
                                                NULL, 0U, out_trans_id, NULL);
    if (st != BRCM_OK) {
        return st;
    }
    return brcm_msgbuf_iovar_set_u32(mb, ifidx, "mpc", 1U, NULL);
}

static brcm_status_t brcm_msgbuf_set_iovar_u32(brcm_msgbuf_t *mb,
                                               uint8_t        ifidx,
                                               const char    *name,
                                               size_t         name_len_with_nul,
                                               uint32_t       value)
{
    if (name_len_with_nul + 4U > 64U) {
        return BRCM_ERR_INVALID_ARG;
    }
    uint8_t buf[64];
    brcm_memzero(buf, sizeof(buf));
    brcm_memcpy(buf, name, name_len_with_nul);
    brcm_put_le32(buf + name_len_with_nul, value);
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_VAR, true,
                                    buf, name_len_with_nul + 4U, NULL, NULL);
}

static brcm_status_t brcm_msgbuf_set_bw_cap(brcm_msgbuf_t *mb,
                                            uint8_t        ifidx,
                                            uint32_t       band,
                                            uint32_t       bw_cap_mask)
{
    static const char iovar[] = "bw_cap";
    uint8_t buf[32];
    brcm_memzero(buf, sizeof(buf));
    brcm_memcpy(buf, iovar, sizeof(iovar));
    brcm_put_le32(buf + sizeof(iovar), band);
    brcm_put_le32(buf + sizeof(iovar) + 4U, bw_cap_mask);
    return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_VAR, true,
                                    buf, sizeof(iovar) + 8U, NULL, NULL);
}

brcm_status_t brcm_msgbuf_cmd_configure_wifi6e(brcm_msgbuf_t            *mb,
                                               uint8_t                   ifidx,
                                               const brcm_wifi6e_caps_t *caps,
                                               uint32_t                 *out_cmds_submitted)
{
    if (mb == NULL || !mb->initialized || caps == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t submitted = 0U;
    brcm_status_t st;

    /* 1. Enable 802.11ax High Efficiency (HE) PHY/MAC */
    st = brcm_msgbuf_set_iovar_u32(mb, ifidx, "he", 3U, caps->enable_he ? 1U : 0U);
    if (st != BRCM_OK) {
        return st;
    }
    submitted++;

    /* 2. Configure 5 GHz channel width capability (up to 80/160 MHz) */
    if (caps->bw_cap_5g != 0U) {
        st = brcm_msgbuf_set_bw_cap(mb, ifidx, BRCM_BAND_5G, (uint32_t)caps->bw_cap_5g);
        if (st != BRCM_OK) {
            return st;
        }
        submitted++;
    }

    /* 3. Configure 6 GHz channel width capability (up to 160 MHz on BCM4387/4388) */
    if (caps->bw_cap_6g != 0U) {
        st = brcm_msgbuf_set_bw_cap(mb, ifidx, BRCM_BAND_6G, (uint32_t)caps->bw_cap_6g);
        if (st != BRCM_OK) {
            return st;
        }
        submitted++;
    }

    /* 4. Configure A-MPDU aggregation & Block-Ack window size (64..256 MPDUs) */
    st = brcm_msgbuf_set_iovar_u32(mb, ifidx, "ampdu", 6U, caps->ampdu_enable ? 1U : 0U);
    if (st != BRCM_OK) {
        return st;
    }
    submitted++;

    if (caps->ampdu_ba_wsize > 0U) {
        st = brcm_msgbuf_set_iovar_u32(mb, ifidx, "ampdu_ba_wsize", 15U,
                                       (uint32_t)caps->ampdu_ba_wsize);
        if (st != BRCM_OK) {
            return st;
        }
        submitted++;
    }

    /* 5. Configure A-MSDU aggregation inside A-MPDU for peak gigabit throughput */
    st = brcm_msgbuf_set_iovar_u32(mb, ifidx, "amsdu", 6U, caps->amsdu_enable ? 1U : 0U);
    if (st != BRCM_OK) {
        return st;
    }
    submitted++;

    if (out_cmds_submitted != NULL) {
        *out_cmds_submitted = submitted;
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_cmd_download_blob_chunk(brcm_msgbuf_t          *mb,
                                                  uint8_t                 ifidx,
                                                  const brcm_blob_desc_t *desc,
                                                  size_t                  offset,
                                                  size_t                  max_chunk_bytes,
                                                  size_t                 *out_next_offset,
                                                  uint16_t               *out_trans_id)
{
    if (mb == NULL || !mb->initialized || desc == NULL || max_chunk_bytes == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t capped_chunk = (max_chunk_bytes > BRCM_DLOAD_MAX_CHUNK_BYTES)
                              ? BRCM_DLOAD_MAX_CHUNK_BYTES
                              : max_chunk_bytes;
    brcm_dload_chunk_t chunk;
    uint8_t hdr_wire[BRCM_DLOAD_HDR_SIZE];
    brcm_status_t st = brcm_blob_next_chunk(desc, offset, capped_chunk, &chunk, hdr_wire);
    if (st != BRCM_OK) {
        return st;
    }

    if (desc->dload_type != BRCM_DLOAD_TYPE_CLM &&
        desc->dload_type != BRCM_DLOAD_TYPE_TXCAP) {
        return BRCM_ERR_UNSUPPORTED;
    }
    const char *iovar_name = (desc->dload_type == BRCM_DLOAD_TYPE_TXCAP) ? "txcapload" : "clmload";
    size_t iovar_len       = (desc->dload_type == BRCM_DLOAD_TYPE_TXCAP) ? 10U : 8U;
    size_t total_len       = iovar_len + BRCM_DLOAD_HDR_SIZE + chunk.data_len;
    if (total_len > BRCM_MSGBUF_MAX_IOCTL_BYTES) {
        return BRCM_ERR_NO_SPACE;
    }

    st = brcm_msgbuf_ioctl_submit_parts(mb, ifidx, BRCM_WLC_SET_VAR, true,
                                        iovar_name, iovar_len,
                                        hdr_wire, BRCM_DLOAD_HDR_SIZE,
                                        desc->data + chunk.data_offset, chunk.data_len,
                                        out_trans_id, NULL);
    if (st != BRCM_OK) {
        return st;
    }

    if (out_next_offset != NULL) {
        *out_next_offset = chunk.data_offset + chunk.data_len;
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_upload_blob(brcm_msgbuf_t          *mb,
                                      uint8_t                 ifidx,
                                      const brcm_blob_desc_t *desc,
                                      size_t                  chunk_bytes,
                                      uint32_t                poll_limit,
                                      uint32_t               *out_chunks_sent)
{
    if (mb == NULL || !mb->initialized || desc == NULL ||
        desc->data == NULL || desc->len == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t step = (chunk_bytes == 0U) ? BRCM_DLOAD_CHUNK_BYTES : chunk_bytes;
    if (step > BRCM_DLOAD_MAX_CHUNK_BYTES) {
        step = BRCM_DLOAD_MAX_CHUNK_BYTES;
    }

    size_t offset = 0U;
    uint32_t chunks = 0U;
    while (offset < desc->len) {
        size_t next_offset = offset;
        uint16_t trans_id = 0U;
        brcm_status_t st = brcm_msgbuf_cmd_download_blob_chunk(mb, ifidx, desc,
                                                               offset, step,
                                                               &next_offset, &trans_id);
        if (st != BRCM_OK) {
            if (out_chunks_sent != NULL) {
                *out_chunks_sent = chunks;
            }
            return st;
        }
        chunks++;

        if (poll_limit > 0U) {
            bool done = false;
            for (uint32_t p = 0U; p < poll_limit; p++) {
                brcm_ioctl_result_t res;
                brcm_status_t pst = brcm_msgbuf_ioctl_poll_complete(mb, &res, NULL, 0U);
                if (pst == BRCM_OK) {
                    if (res.trans_id == trans_id) {
                        if (res.status != 0) {
                            if (out_chunks_sent != NULL) {
                                *out_chunks_sent = chunks;
                            }
                            return BRCM_ERR_HW_FAULT;
                        }
                        done = true;
                        break;
                    }
                } else if (pst != BRCM_ERR_RING_EMPTY) {
                    if (out_chunks_sent != NULL) {
                        *out_chunks_sent = chunks;
                    }
                    return pst;
                }
                if (mb->dev != NULL && mb->dev->ops != NULL && mb->dev->ops->stall_us != NULL) {
                    mb->dev->ops->stall_us(mb->dev->ops_ctx, 100U);
                }
            }
            if (!done) {
                brcm_msgbuf_ioctl_cancel(mb, trans_id);
                mb->last_msgbuf_err = (int32_t)BRCM_ERR_TIMEOUT;
                if (out_chunks_sent != NULL) {
                    *out_chunks_sent = chunks;
                }
                return BRCM_ERR_TIMEOUT;
            }
        }

        if (next_offset <= offset) {
            return BRCM_ERR_BAD_FORMAT;
        }
        offset = next_offset;
    }

    if (out_chunks_sent != NULL) {
        *out_chunks_sent = chunks;
    }
    return BRCM_OK;
}

/* ==========================================================================
 * Broadcom FullMAC Async WL Events & Escan BSS Cache
 * ========================================================================== */

static uint16_t brcm_get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t brcm_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

brcm_status_t brcm_msgbuf_parse_wl_event(const uint8_t   *eth_frame,
                                         size_t           eth_len,
                                         brcm_wl_event_t *out_evt)
{
    /* Minimum frame: 14-byte Eth hdr + 10-byte BCM OUI hdr + 48-byte wl_event_msg = 72 bytes */
    const size_t min_len = 14U + 10U + 48U;
    if (eth_frame == NULL || out_evt == NULL || eth_len < min_len) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint16_t ethertype = brcm_get_be16(eth_frame + 12U);
    if (ethertype != BRCM_ETHERTYPE_BCM_EVENT) {
        return BRCM_ERR_BAD_FORMAT;
    }

    /* Broadcom vendor header at offset 14 (10 bytes):
     *   [14..15] subtype = 0x8001 (BCM_SUBTYPE_BCM_EVENT)
     *   [16..17] length
     *   [18]     version
     *   [19..21] OUI = 00:10:18
     *   [22..23] usr_subtype = 0x0001
     */
    if (eth_frame[19] != 0x00U || eth_frame[20] != 0x10U || eth_frame[21] != 0x18U) {
        return BRCM_ERR_BAD_FORMAT;
    }

    /* wl_event_msg_t (big-endian) at offset 24 (48 bytes):
     *   [24..25] version
     *   [26..27] flags
     *   [28..31] event_type
     *   [32..35] status
     *   [36..39] reason
     *   [40..43] auth_type
     *   [44..47] datalen
     *   [48..53] addr[6]
     *   [54..69] ifname[16]
     *   [70]     ifidx
     *   [71]     bsscfgidx
     */
    const uint8_t *ev = eth_frame + 24U;
    uint32_t datalen  = brcm_get_be32(ev + 20U);
    size_t   avail    = eth_len - min_len;
    if ((size_t)datalen > avail) {
        return BRCM_ERR_BAD_FORMAT;
    }

    brcm_memzero(out_evt, sizeof(*out_evt));
    out_evt->event_type  = brcm_get_be32(ev + 4U);
    out_evt->status      = brcm_get_be32(ev + 8U);
    out_evt->reason      = brcm_get_be32(ev + 12U);
    out_evt->auth_type   = brcm_get_be32(ev + 16U);
    out_evt->datalen     = datalen;
    brcm_memcpy(out_evt->addr, ev + 24U, 6U);
    out_evt->ifidx       = ev[46];
    out_evt->bsscfgidx   = ev[47];
    out_evt->payload     = (datalen > 0U) ? (eth_frame + min_len) : NULL;
    out_evt->payload_len = (size_t)datalen;
    return BRCM_OK;
}

void brcm_bss_cache_reset(brcm_bss_cache_t *cache, uint16_t sync_id)
{
    if (cache == NULL) {
        return;
    }
    brcm_memzero(cache, sizeof(*cache));
    cache->sync_id          = sync_id;
    cache->scan_in_progress = true;
    cache->scan_complete    = false;
}

static uint8_t brcm_chanspec_to_band(uint16_t chanspec)
{
    uint16_t band_bits = (uint16_t)((chanspec >> 14) & 0x3U);
    if (band_bits == 0U) {
        return (uint8_t)BRCM_BAND_2G;
    }
    if (band_bits == 3U) {
        return (uint8_t)BRCM_BAND_5G;
    }
    if (band_bits == 2U) {
        return (uint8_t)BRCM_BAND_6G;
    }
    return ((chanspec & 0xFFU) <= 14U) ? (uint8_t)BRCM_BAND_2G : (uint8_t)BRCM_BAND_5G;
}

brcm_status_t brcm_bss_cache_ingest_escan(brcm_bss_cache_t      *cache,
                                          const brcm_wl_event_t *evt)
{
    if (cache == NULL || evt == NULL || evt->event_type != BRCM_EV_ESCAN_RESULT) {
        return BRCM_ERR_INVALID_ARG;
    }

    if (evt->status == BRCM_E_STATUS_SUCCESS ||
        evt->status == BRCM_E_STATUS_ABORT ||
        evt->status == BRCM_E_STATUS_TIMEOUT) {
        cache->scan_in_progress = false;
        cache->scan_complete    = true;
        if (evt->payload == NULL || evt->payload_len < 12U) {
            return BRCM_OK;
        }
    }

    if (evt->payload == NULL || evt->payload_len < 12U) {
        return BRCM_ERR_BAD_FORMAT;
    }

    /* wl_escan_result_t header (12 bytes LE) */
    uint32_t buflen    = brcm_get_le32(evt->payload + 0U);
    uint16_t sync_id   = brcm_get_le16(evt->payload + 8U);
    uint16_t bss_count = brcm_get_le16(evt->payload + 10U);

    if (cache->sync_id != 0U && sync_id != 0U && sync_id != cache->sync_id) {
        return BRCM_OK; /* Stale escan result from an older scan */
    }

    size_t limit = evt->payload_len;
    if ((size_t)buflen > 0U && (size_t)buflen < limit) {
        limit = (size_t)buflen;
    }

    size_t pos = 12U;
    for (uint16_t i = 0U; i < bss_count; i++) {
        /* wl_bss_info_t minimum fixed fields through RSSI = 82 bytes */
        if (pos > limit || (limit - pos) < 82U) {
            break;
        }
        const uint8_t *bi = evt->payload + pos;
        uint32_t bi_len = brcm_get_le32(bi + 4U);
        if (bi_len < 82U || (size_t)bi_len > (limit - pos)) {
            break;
        }

        const uint8_t *bssid = bi + 8U;
        uint16_t beacon_period = brcm_get_le16(bi + 14U);
        uint16_t capability    = brcm_get_le16(bi + 16U);
        uint8_t  ssid_len      = bi[18];
        if (ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
            ssid_len = BRCM_MSGBUF_MAX_SSID_LEN;
        }
        uint16_t chanspec = brcm_get_le16(bi + 72U);
        int16_t  rssi     = (int16_t)brcm_get_le16(bi + 78U);

        /* Find existing entry by BSSID or allocate a free slot */
        uint32_t slot = cache->count;
        for (uint32_t k = 0U; k < cache->count && k < BRCM_MAX_SCAN_BSSS; k++) {
            if (cache->entries[k].valid &&
                brcm_memcmp(cache->entries[k].bssid, bssid, 6U) == 0) {
                slot = k;
                break;
            }
        }
        if (slot < BRCM_MAX_SCAN_BSSS) {
            brcm_bss_entry_t *e = &cache->entries[slot];
            brcm_memzero(e, sizeof(*e));
            e->valid         = true;
            brcm_memcpy(e->bssid, bssid, 6U);
            e->ssid_len      = ssid_len;
            if (ssid_len > 0U) {
                brcm_memcpy(e->ssid, bi + 19U, ssid_len);
            }
            e->beacon_period = beacon_period;
            e->capability    = capability;
            e->chanspec      = chanspec;
            e->channel       = (uint8_t)(chanspec & 0xFFU);
            if (e->channel == 0U && bi_len >= 89U && bi[88] != 0U) {
                e->channel = bi[88]; /* ctl_ch fallback */
            }
            e->band          = brcm_chanspec_to_band(chanspec);
            e->rssi          = rssi;

            /* Extract 802.11 IEs if wl_bss_info_t includes ie_offset (__le16 @ +116) / ie_length (__le32 @ +120).
             * Strictly trim on complete 802.11 IE boundaries so Windows nwifi.sys/wificx.sys never drops a BSS
             * because its trailing IE was cut mid-element. */
            if (bi_len >= 124U) {
                uint32_t ie_off = (uint32_t)brcm_get_le16(bi + 116U);
                uint32_t ie_len = brcm_get_le32(bi + 120U);
                if (ie_off <= bi_len && ie_len <= (bi_len - ie_off) && ie_len > 0U) {
                    const uint8_t *raw_ie = bi + ie_off;
                    size_t copy_ie = 0U;
                    while (copy_ie + 2U <= (size_t)ie_len) {
                        size_t elem_len = 2U + (size_t)raw_ie[copy_ie + 1U];
                        if (elem_len > ((size_t)ie_len - copy_ie)) {
                            break;
                        }
                        if (copy_ie + elem_len > BRCM_BSS_MAX_IE_BYTES) {
                            break;
                        }
                        copy_ie += elem_len;
                    }
                    if (copy_ie > 0U) {
                        brcm_memcpy(e->ie_data, raw_ie, copy_ie);
                        e->ie_len = (uint16_t)copy_ie;
                    }
                }
            }
            if (slot == cache->count) {
                cache->count++;
            }
        }

        pos += (size_t)bi_len;
    }

    return BRCM_OK;
}

/* ==========================================================================
 * Freestanding Windows WDI TLV Parsers & BSS Entry List Builder
 * ========================================================================== */

static bool brcm_wdi_next_tlv(const uint8_t  *buf,
                              size_t          len,
                              size_t         *pos,
                              uint16_t       *out_type,
                              const uint8_t **out_val,
                              uint16_t       *out_vlen)
{
    if (buf == NULL || pos == NULL || *pos > len ||
        (len - *pos) < BRCM_WDI_TLV_HDR_SIZE) {
        return false;
    }
    uint16_t t = brcm_get_le16(buf + *pos);
    uint16_t l = brcm_get_le16(buf + *pos + 2U);
    if ((size_t)l > (len - *pos - BRCM_WDI_TLV_HDR_SIZE)) {
        return false;
    }
    *out_type = t;
    *out_vlen = l;
    *out_val  = buf + *pos + BRCM_WDI_TLV_HDR_SIZE;
    *pos     += BRCM_WDI_TLV_HDR_SIZE + (size_t)l;
    return true;
}

static bool brcm_wdi_append_tlv(uint8_t       *dst,
                                size_t         cap,
                                size_t        *pos,
                                uint16_t       type,
                                const uint8_t *val,
                                uint16_t       vlen)
{
    if (dst == NULL || pos == NULL || *pos > cap) {
        return false;
    }
    size_t need = BRCM_WDI_TLV_HDR_SIZE + (size_t)vlen;
    if (need > (cap - *pos)) {
        return false;
    }
    brcm_put_le16(dst + *pos, type);
    brcm_put_le16(dst + *pos + 2U, vlen);
    if (vlen > 0U && val != NULL) {
        brcm_memcpy(dst + *pos + BRCM_WDI_TLV_HDR_SIZE, val, vlen);
    }
    *pos += need;
    return true;
}

static void brcm_wdi_append_scan_channels(const uint8_t      *val,
                                          size_t              len,
                                          uint32_t            band_id,
                                          brcm_scan_params_t *out_scan,
                                          bool               *out_full_scan)
{
    size_t count = len / 4U;
    for (size_t i = 0U; i < count; i++) {
        uint32_t ch = brcm_get_le32(val + (i * 4U));
        if (ch == 0U || ch > 255U) {
            continue;
        }
        if (out_scan->nchannels >= 64U) {
            *out_full_scan = true;
            return;
        }
        uint16_t encoded = (uint16_t)ch;
        if (band_id == BRCM_WDI_BAND_ID_2400 && ch <= 14U) {
            encoded = (uint16_t)(BRCM_CHSPEC_BAND_2G | BRCM_CHSPEC_BW_20 | ch);
        } else if (band_id == BRCM_WDI_BAND_ID_5000) {
            encoded = (uint16_t)(BRCM_CHSPEC_BAND_5G | BRCM_CHSPEC_BW_20 | ch);
        } else if (band_id == BRCM_WDI_BAND_ID_6000 && ch <= 233U) {
            encoded = (uint16_t)(BRCM_CHSPEC_BAND_6G | BRCM_CHSPEC_BW_20 | ch);
        }
        out_scan->channels[out_scan->nchannels++] = encoded;
    }
}

static void brcm_wdi_parse_band_channel(const uint8_t      *v,
                                        size_t              l,
                                        brcm_scan_params_t *out_scan,
                                        bool               *out_full_scan)
{
    /* WDI_TLV_BAND_CHANNEL (0x002C): 4-byte BandId followed by nested WDI_TLV_CHANNEL_LIST (0x0004),
     * or pure nested TLVs in synthetic callers. */
    uint32_t band_id = 0U;
    size_t inner = 0U;
    uint16_t it = 0U, il = 0U;
    const uint8_t *iv = NULL;

    if (l >= 8U) {
        uint32_t cand_band = brcm_get_le32(v);
        if (cand_band == BRCM_WDI_BAND_ID_2400 ||
            cand_band == BRCM_WDI_BAND_ID_5000 ||
            cand_band == BRCM_WDI_BAND_ID_6000) {
            band_id = cand_band;
            inner = 4U;
        }
    }
    while (brcm_wdi_next_tlv(v, l, &inner, &it, &iv, &il)) {
        if (it == BRCM_WDI_TLV_CHANNEL_LIST && il >= 4U) {
            brcm_wdi_append_scan_channels(iv, il, band_id, out_scan, out_full_scan);
        }
    }
}

brcm_status_t brcm_wdi_parse_scan_req(const uint8_t      *tlv_buf,
                                      size_t              tlv_len,
                                      brcm_scan_params_t *out_scan)
{
    if (out_scan == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_scan, sizeof(*out_scan));
    out_scan->scan_type      = 0U; /* active */
    out_scan->active_time_ms = 40U;

    if (tlv_buf == NULL || tlv_len == 0U) {
        return BRCM_OK;
    }

    bool saw_wildcard_ssid = false;
    uint32_t directed_ssid_count = 0U;
    bool want_full_channel_scan = false;

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_SSID) {
            if (l == 0U) {
                saw_wildcard_ssid = true;
            } else {
                directed_ssid_count++;
                if (directed_ssid_count == 1U) {
                    size_t slen = (l > BRCM_MSGBUF_MAX_SSID_LEN) ? BRCM_MSGBUF_MAX_SSID_LEN : (size_t)l;
                    brcm_memcpy(out_scan->ssid, v, slen);
                    out_scan->ssid_len = (uint8_t)slen;
                }
            }
        } else if (t == BRCM_WDI_TLV_SSID_LIST && l >= BRCM_WDI_TLV_HDR_SIZE) {
            size_t inner = 0U;
            uint16_t it = 0U, il = 0U;
            const uint8_t *iv = NULL;
            while (brcm_wdi_next_tlv(v, l, &inner, &it, &iv, &il)) {
                if (it == BRCM_WDI_TLV_SSID) {
                    if (il == 0U) {
                        saw_wildcard_ssid = true;
                    } else {
                        directed_ssid_count++;
                        if (directed_ssid_count == 1U) {
                            size_t slen = (il > BRCM_MSGBUF_MAX_SSID_LEN) ? BRCM_MSGBUF_MAX_SSID_LEN : (size_t)il;
                            brcm_memcpy(out_scan->ssid, iv, slen);
                            out_scan->ssid_len = (uint8_t)slen;
                        }
                    }
                }
            }
        } else if (t == BRCM_WDI_TLV_SCAN_MODE_PARAMETERS && l >= 4U) {
            uint32_t mode = brcm_get_le32(v);
            out_scan->scan_type = (mode == 2U) ? 1U : 0U; /* 2 = passive-only */
            if (l >= 16U) {
                uint32_t dwell = brcm_get_le32(v + 8U);
                if (dwell > 0U && dwell <= 1000U) {
                    out_scan->active_time_ms = (uint16_t)dwell;
                }
            }
        } else if (t == BRCM_WDI_TLV_CHANNEL_LIST && l >= 4U) {
            brcm_wdi_append_scan_channels(v, l, 0U, out_scan, &want_full_channel_scan);
        } else if (t == BRCM_WDI_TLV_BAND_CHANNEL && l >= BRCM_WDI_TLV_HDR_SIZE) {
            brcm_wdi_parse_band_channel(v, l, out_scan, &want_full_channel_scan);
        } else if (t == BRCM_WDI_TLV_BAND_CHANNEL_LIST && l >= BRCM_WDI_TLV_HDR_SIZE) {
            size_t inner = 0U;
            uint16_t it = 0U, il = 0U;
            const uint8_t *iv = NULL;
            while (brcm_wdi_next_tlv(v, l, &inner, &it, &iv, &il)) {
                if (it == BRCM_WDI_TLV_BAND_CHANNEL) {
                    brcm_wdi_parse_band_channel(iv, il, out_scan, &want_full_channel_scan);
                } else if (it == BRCM_WDI_TLV_CHANNEL_LIST && il >= 4U) {
                    brcm_wdi_append_scan_channels(iv, il, 0U, out_scan, &want_full_channel_scan);
                }
            }
        }
    }

    /* If Windows included a wildcard SSID (or multiple saved SSIDs), run a wildcard scan
     * so all nearby broadcast APs are returned instead of filtering to one saved SSID. */
    if (saw_wildcard_ssid || directed_ssid_count > 1U) {
        out_scan->ssid_len = 0U;
        brcm_memzero(out_scan->ssid, sizeof(out_scan->ssid));
    }

    /* Broadcom escan with nchannels==0 scans all regulatory channels natively via CLM. */
    if (want_full_channel_scan || out_scan->nchannels > 48U) {
        out_scan->nchannels = 0U;
    }

    return BRCM_OK;
}

static void brcm_wdi_apply_auth_algo(uint32_t algo, brcm_connect_params_t *out_conn)
{
    out_conn->configure_security = true;
    out_conn->wdi_auth_algo      = algo;
    switch (algo) {
    case BRCM_WDI_AUTH_OPEN:
        out_conn->auth_type = 0U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_DISABLED;
        out_conn->auth_mode = BRCM_AUTH_OPEN;
        out_conn->mfp       = BRCM_MFP_NONE;
        break;
    case BRCM_WDI_AUTH_SHARED_KEY:
        out_conn->auth_type = 0U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_DISABLED;
        out_conn->auth_mode = BRCM_AUTH_SHARED;
        out_conn->mfp       = BRCM_MFP_NONE;
        break;
    case BRCM_WDI_AUTH_WPA_PSK:
        out_conn->auth_type = 1U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_WPA_PSK;
        out_conn->auth_mode = BRCM_AUTH_OPEN;
        out_conn->mfp       = BRCM_MFP_NONE;
        break;
    case BRCM_WDI_AUTH_RSNA:
        /* Derive MFP strictly from RSNE RSN-capabilities and ConnectionSettings.MFPEnabled
         * (never force mfp=CAPABLE on legacy non-MFP WPA2 APs, and never downgrade MFP
         * if an earlier TLV already raised it). */
        out_conn->auth_type = 1U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_WPA2_UNSPECIFIED;
        out_conn->auth_mode = BRCM_AUTH_OPEN;
        break;
    case BRCM_WDI_AUTH_WPA3_ENT:
        out_conn->auth_type = 2U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_WPA2_UNSPECIFIED | BRCM_WPA_AUTH_WPA2_1X_SHA256;
        out_conn->auth_mode = BRCM_AUTH_OPEN;
        out_conn->mfp       = BRCM_MFP_REQUIRED;
        break;
    case BRCM_WDI_AUTH_WPA3_ENT_192:
        out_conn->auth_type = 2U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_WPA3_ENT_192;
        out_conn->auth_mode = BRCM_AUTH_OPEN;
        out_conn->mfp       = BRCM_MFP_REQUIRED;
        break;
    case BRCM_WDI_AUTH_RSNA_PSK:
        /* Plain WPA2-Personal: leave mfp at BRCM_MFP_NONE unless RSNE or MFPEnabled raises it */
        out_conn->auth_type = 1U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_WPA2_PSK;
        out_conn->auth_mode = BRCM_AUTH_OPEN;
        break;
    case BRCM_WDI_AUTH_WPA3_SAE:
        out_conn->auth_type = 2U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_SAE;
        out_conn->auth_mode = BRCM_AUTH_SAE;
        out_conn->mfp       = BRCM_MFP_REQUIRED;
        break;
    case BRCM_WDI_AUTH_OWE:
        /* Opportunistic Wireless Encryption (RFC 8110, AKM 00:0F:AC:18): distinct from WPA2-PSK! */
        out_conn->auth_type = 2U;
        out_conn->wpa_auth  = BRCM_WPA_AUTH_OWE;
        out_conn->auth_mode = BRCM_AUTH_OPEN;
        out_conn->mfp       = BRCM_MFP_REQUIRED;
        break;
    default:
        break;
    }
}

static uint32_t brcm_wdi_cipher_priority(uint32_t cipher)
{
    switch (cipher) {
    case BRCM_WDI_CIPHER_GCMP_256: return 6U;
    case BRCM_WDI_CIPHER_CCMP_256: return 5U;
    case BRCM_WDI_CIPHER_GCMP:     return 4U;
    case BRCM_WDI_CIPHER_CCMP:     return 3U;
    case BRCM_WDI_CIPHER_TKIP:     return 2U;
    case BRCM_WDI_CIPHER_WEP104:
    case BRCM_WDI_CIPHER_WEP40:    return 1U;
    default:                       return 0U;
    }
}

static void brcm_wdi_apply_cipher_algo(uint32_t cipher, brcm_connect_params_t *out_conn)
{
    out_conn->configure_security = true;
    switch (cipher) {
    case BRCM_WDI_CIPHER_NONE:
        break;
    case BRCM_WDI_CIPHER_WEP40:
    case BRCM_WDI_CIPHER_WEP104:
        out_conn->wsec |= BRCM_WSEC_WEP;
        break;
    case BRCM_WDI_CIPHER_TKIP:
        out_conn->wsec |= BRCM_WSEC_TKIP;
        break;
    case BRCM_WDI_CIPHER_CCMP:
    case BRCM_WDI_CIPHER_CCMP_256:
    case BRCM_WDI_CIPHER_GCMP:
    case BRCM_WDI_CIPHER_GCMP_256:
        out_conn->wsec |= BRCM_WSEC_AES;
        break;
    case BRCM_WDI_CIPHER_BIP:
    case BRCM_WDI_CIPHER_BIP_GMAC_128:
    case BRCM_WDI_CIPHER_BIP_GMAC_256:
    case BRCM_WDI_CIPHER_BIP_CMAC_256:
        out_conn->wdi_mcast_mgmt_cipher = cipher;
        return;
    default:
        break;
    }
    if (brcm_wdi_cipher_priority(cipher) > brcm_wdi_cipher_priority(out_conn->wdi_cipher_algo)) {
        out_conn->wdi_cipher_algo = cipher;
    }
}

static bool brcm_rsn_ie_parse_mfp_bip(const uint8_t *rsn_ie,
                                      size_t         rsn_len,
                                      uint8_t       *out_mfp,
                                      uint8_t        out_bip[4],
                                      bool          *out_has_bip)
{
    if (out_has_bip != NULL) {
        *out_has_bip = false;
    }
    if (rsn_ie == NULL || rsn_len < 2U || rsn_ie[0] != 48U) {
        return false;
    }
    size_t elem_len = 2U + (size_t)rsn_ie[1];
    if (elem_len > rsn_len) {
        return false;
    }
    /* Header(2) + Version(2) + GroupCipher(4) = 8 */
    size_t off = 8U;
    if (off + 2U > elem_len) {
        return false;
    }
    uint16_t pw_cnt = brcm_get_le16(rsn_ie + off);
    off += 2U;
    if ((size_t)pw_cnt > (elem_len - off) / 4U) {
        return false;
    }
    off += (size_t)pw_cnt * 4U;

    if (off + 2U > elem_len) {
        return false;
    }
    uint16_t akm_cnt = brcm_get_le16(rsn_ie + off);
    off += 2U;
    if ((size_t)akm_cnt > (elem_len - off) / 4U) {
        return false;
    }
    off += (size_t)akm_cnt * 4U;

    if (off + 2U > elem_len) {
        return false;
    }
    uint16_t rsn_cap = brcm_get_le16(rsn_ie + off);
    off += 2U;

    uint8_t mfp = (uint8_t)BRCM_MFP_NONE;
    if ((rsn_cap & 0x0040U) != 0U) {
        mfp = (uint8_t)BRCM_MFP_REQUIRED;
    } else if ((rsn_cap & 0x0080U) != 0U) {
        mfp = (uint8_t)BRCM_MFP_CAPABLE;
    }
    if (out_mfp != NULL) {
        *out_mfp = mfp;
    }

    if (out_bip != NULL && out_has_bip != NULL && (elem_len - off) >= 2U) {
        uint16_t pmkid_cnt = brcm_get_le16(rsn_ie + off);
        off += 2U;
        if ((size_t)pmkid_cnt <= (elem_len - off) / 16U) {
            off += (size_t)pmkid_cnt * 16U;
            if ((elem_len - off) >= 4U &&
                rsn_ie[off] == 0x00U && rsn_ie[off + 1U] == 0x0FU && rsn_ie[off + 2U] == 0xACU) {
                brcm_memcpy(out_bip, rsn_ie + off, 4U);
                *out_has_bip = true;
            }
        }
    }
    return true;
}

static bool brcm_ie_run_find_security_ie(const uint8_t  *ies,
                                         size_t          ies_len,
                                         const uint8_t **out_ie,
                                         size_t         *out_len)
{
    if (ies == NULL || ies_len < 2U || out_ie == NULL || out_len == NULL) {
        return false;
    }
    const uint8_t *wpa1_ie = NULL;
    size_t wpa1_len = 0U;
    size_t pos = 0U;
    while (pos + 2U <= ies_len) {
        uint8_t id  = ies[pos];
        uint8_t len = ies[pos + 1U];
        if ((size_t)len > (ies_len - pos - 2U)) {
            break;
        }
        size_t total = 2U + (size_t)len;
        if (id == 48U && total <= BRCM_WPAIE_MAX_BYTES) {
            *out_ie  = ies + pos;
            *out_len = total;
            return true;
        }
        if (id == 221U && len >= 4U &&
            ies[pos + 2U] == 0x00U && ies[pos + 3U] == 0x50U &&
            ies[pos + 4U] == 0xF2U && ies[pos + 5U] == 0x01U &&
            total <= BRCM_WPAIE_MAX_BYTES && wpa1_ie == NULL) {
            wpa1_ie  = ies + pos;
            wpa1_len = total;
        }
        pos += total;
    }
    if (wpa1_ie != NULL) {
        *out_ie  = wpa1_ie;
        *out_len = wpa1_len;
        return true;
    }
    return false;
}

static bool brcm_mac_is_valid_unicast_bssid(const uint8_t mac[6])
{
    bool non_zero = false;
    for (size_t i = 0U; i < 6U; i++) {
        if (mac[i] != 0U) {
            non_zero = true;
            break;
        }
    }
    /* Reject all-zero, broadcast FF:FF:FF:FF:FF:FF, and multicast MACs */
    return non_zero && ((mac[0] & 0x01U) == 0U);
}

static uint32_t brcm_wdi_auth_priority(uint32_t algo)
{
    /* SAEAuthenticationSupported = TRUE: prefer WPA3-Enterprise-192 / WPA3-SAE / WPA3-Ent / OWE
     * over WPA2 when an AP advertises multiple AKMs (e.g., WPA2/WPA3 transition mode). */
    switch (algo) {
    case BRCM_WDI_AUTH_WPA3_ENT_192: return 7U;
    case BRCM_WDI_AUTH_WPA3_SAE:     return 6U;
    case BRCM_WDI_AUTH_WPA3_ENT:     return 5U;
    case BRCM_WDI_AUTH_OWE:          return 4U;
    case BRCM_WDI_AUTH_RSNA_PSK:     return 3U;
    case BRCM_WDI_AUTH_RSNA:         return 2U;
    case BRCM_WDI_AUTH_WPA_PSK:      return 1U;
    default:                         return 0U;
    }
}

static void brcm_wdi_parse_connect_tlvs(const uint8_t         *buf,
                                        size_t                 len,
                                        brcm_connect_params_t *out_conn,
                                        int                    depth)
{
    if (depth > 4) {
        return;
    }
    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;

    while (brcm_wdi_next_tlv(buf, len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_CONNECT_PARAMETERS ||
            t == BRCM_WDI_TLV_SSID_LIST ||
            t == BRCM_WDI_TLV_CONNECT_BSS_ENTRY) {
            brcm_wdi_parse_connect_tlvs(v, l, out_conn, depth + 1);
        } else if (t == BRCM_WDI_TLV_SSID && l > 0U && l <= BRCM_MSGBUF_MAX_SSID_LEN) {
            brcm_memcpy(out_conn->ssid, v, l);
            out_conn->ssid_len = (uint8_t)l;
        } else if ((t == BRCM_WDI_TLV_BSSID || t == BRCM_WDI_TLV_ALLOWED_BSSIDS_LIST) && l >= 6U) {
            if (!out_conn->has_bssid) {
                for (size_t off = 0U; off + 6U <= (size_t)l; off += 6U) {
                    if (brcm_mac_is_valid_unicast_bssid(v + off)) {
                        brcm_memcpy(out_conn->bssid, v + off, 6U);
                        out_conn->has_bssid = true;
                        break;
                    }
                }
            }
        } else if (t == BRCM_WDI_TLV_BSS_ENTRY_CHANNEL_INFO && l >= 8U) {
            if (out_conn->chanspec == 0U) {
                uint32_t ch      = brcm_get_le32(v + 0U);
                uint32_t band_id = brcm_get_le32(v + 4U);
                if (ch > 0U && ch <= 255U) {
                    if (band_id == BRCM_WDI_BAND_ID_2400 && ch <= 14U) {
                        out_conn->chanspec = (uint16_t)(BRCM_CHSPEC_BAND_2G | BRCM_CHSPEC_BW_20 | ch);
                        out_conn->band     = (uint8_t)BRCM_BAND_2G;
                    } else if (band_id == BRCM_WDI_BAND_ID_5000) {
                        out_conn->chanspec = (uint16_t)(BRCM_CHSPEC_BAND_5G | BRCM_CHSPEC_BW_20 | ch);
                        out_conn->band     = (uint8_t)BRCM_BAND_5G;
                    } else if (band_id == BRCM_WDI_BAND_ID_6000 && ch <= 233U) {
                        out_conn->chanspec = (uint16_t)(BRCM_CHSPEC_BAND_6G | BRCM_CHSPEC_BW_20 | ch);
                        out_conn->band     = (uint8_t)BRCM_BAND_6G;
                    } else {
                        out_conn->chanspec = brcm_encode_scan_chanspec((uint16_t)ch);
                        out_conn->band     = brcm_chanspec_to_band(out_conn->chanspec);
                    }
                }
            }
        } else if (t == BRCM_WDI_TLV_AUTH_ALGO_LIST && l >= 4U) {
            /* Prefer WPA3 (Ent-192 > SAE > Ent > OWE) > WPA2 (RSNA_PSK > RSNA) > WPA_PSK > first */
            uint32_t best = brcm_get_le32(v);
            uint32_t best_prio = brcm_wdi_auth_priority(best);
            for (size_t off = 4U; off + 4U <= (size_t)l; off += 4U) {
                uint32_t a = brcm_get_le32(v + off);
                uint32_t prio = brcm_wdi_auth_priority(a);
                if (prio > best_prio) {
                    best = a;
                    best_prio = prio;
                }
            }
            brcm_wdi_apply_auth_algo(best, out_conn);
        } else if ((t == BRCM_WDI_TLV_UNICAST_CIPHER_ALGO_LIST ||
                    t == BRCM_WDI_TLV_MULTICAST_CIPHER_ALGO_LIST) && l >= 4U) {
            for (size_t off = 0U; off + 4U <= (size_t)l; off += 4U) {
                brcm_wdi_apply_cipher_algo(brcm_get_le32(v + off), out_conn);
            }
        } else if (t == BRCM_WDI_TLV_CONNECTION_SETTINGS && l >= 4U) {
            /* WDI_TLV_CONNECTION_SETTINGS (0x003F, WDK WiFiCxModel.xml):
             *   [0] RoamRequest (UINT8)
             *   [1] ExcludeUnencrypted (UINT8)
             *   [2] HiddenNetwork (UINT8)
             *   [3] MFPEnabled (UINT8)
             *   [4] HostFIPSModeEnabled (UINT8)
             *   [5..] AssocStatus / BssType / RoamTrigger (NOT MFP flags — never inspect v[6..7]!) */
            if (v[0] != 0U) {
                out_conn->is_roam = true;
            }
            if (v[3] != 0U && out_conn->mfp < BRCM_MFP_CAPABLE) {
                out_conn->mfp = BRCM_MFP_CAPABLE;
                out_conn->configure_security = true;
            }
        } else if ((t == BRCM_WDI_TLV_EXTRA_ASSOC_REQ_IES ||
                    t == BRCM_WDI_TLV_VENDOR_SPECIFIC_IE) && l >= 2U) {
            const uint8_t *sec_ie = NULL;
            size_t sec_ie_len = 0U;
            if (out_conn->wpaie_len == 0U &&
                brcm_ie_run_find_security_ie(v, l, &sec_ie, &sec_ie_len) &&
                sec_ie_len <= BRCM_WPAIE_MAX_BYTES) {
                brcm_memcpy(out_conn->wpaie, sec_ie, sec_ie_len);
                out_conn->wpaie_len = (uint16_t)sec_ie_len;
                uint8_t rsn_mfp = 0U;
                uint8_t bip[4];
                bool has_bip = false;
                if (brcm_rsn_ie_parse_mfp_bip(sec_ie, sec_ie_len, &rsn_mfp, bip, &has_bip)) {
                    out_conn->mfp_from_rsne = rsn_mfp;
                    if ((uint32_t)rsn_mfp > out_conn->mfp) {
                        out_conn->mfp = (uint32_t)rsn_mfp;
                    }
                    if (has_bip) {
                        brcm_memcpy(out_conn->bip_suite, bip, 4U);
                        out_conn->has_bip_suite = true;
                    }
                }
            }
        }
    }
}

brcm_status_t brcm_wdi_parse_connect_req(const uint8_t         *tlv_buf,
                                         size_t                 tlv_len,
                                         brcm_connect_params_t *out_conn)
{
    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE || out_conn == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_memzero(out_conn, sizeof(*out_conn));
    brcm_wdi_parse_connect_tlvs(tlv_buf, tlv_len, out_conn, 0);

    if (out_conn->ssid_len == 0U) {
        return BRCM_ERR_BAD_FORMAT;
    }
    /* Default to AES when WPA2/WPA3/OWE auth requested without explicit cipher TLV */
    if (out_conn->wsec == BRCM_WSEC_NONE &&
        (out_conn->wpa_auth == BRCM_WPA_AUTH_WPA2_PSK ||
         out_conn->wpa_auth == BRCM_WPA_AUTH_SAE ||
         out_conn->wpa_auth == BRCM_WPA_AUTH_OWE ||
         out_conn->wpa_auth == BRCM_WPA_AUTH_WPA2_UNSPECIFIED ||
         (out_conn->wpa_auth & BRCM_WPA_AUTH_WPA2_1X_SHA256) != 0U ||
         out_conn->wpa_auth == BRCM_WPA_AUTH_WPA3_ENT_192)) {
        out_conn->wsec = BRCM_WSEC_AES;
        if (out_conn->wdi_cipher_algo == BRCM_WDI_CIPHER_NONE) {
            out_conn->wdi_cipher_algo = (out_conn->wpa_auth == BRCM_WPA_AUTH_WPA3_ENT_192)
                                            ? BRCM_WDI_CIPHER_GCMP_256
                                            : BRCM_WDI_CIPHER_CCMP;
        }
    }
    if (out_conn->wdi_auth_algo == 0U) {
        out_conn->wdi_auth_algo = BRCM_WDI_AUTH_OPEN;
    }
    return BRCM_OK;
}

static uint32_t brcm_wdi_cipher_to_brcm_algo(uint32_t wdi_cipher)
{
    switch (wdi_cipher) {
    case BRCM_WDI_CIPHER_WEP40:        return BRCM_CRYPTO_ALGO_WEP1;
    case BRCM_WDI_CIPHER_WEP104:       return BRCM_CRYPTO_ALGO_WEP128;
    case BRCM_WDI_CIPHER_TKIP:         return BRCM_CRYPTO_ALGO_TKIP;
    case BRCM_WDI_CIPHER_CCMP:         return BRCM_CRYPTO_ALGO_AES_CCM;
    case BRCM_WDI_CIPHER_CCMP_256:     return BRCM_CRYPTO_ALGO_AES_CCM256;
    case BRCM_WDI_CIPHER_GCMP:         return BRCM_CRYPTO_ALGO_AES_GCM;
    case BRCM_WDI_CIPHER_GCMP_256:     return BRCM_CRYPTO_ALGO_AES_GCM256;
    case BRCM_WDI_CIPHER_BIP:          return BRCM_CRYPTO_ALGO_AES_CCM;
    case BRCM_WDI_CIPHER_BIP_GMAC_128: return BRCM_CRYPTO_ALGO_BIP_GMAC_128;
    case BRCM_WDI_CIPHER_BIP_GMAC_256: return BRCM_CRYPTO_ALGO_BIP_GMAC_256;
    case BRCM_WDI_CIPHER_BIP_CMAC_256: return BRCM_CRYPTO_ALGO_BIP_CMAC_256;
    default:                           return BRCM_CRYPTO_ALGO_OFF;
    }
}

static bool brcm_wdi_parse_one_key_container(const uint8_t   *buf,
                                             size_t           len,
                                             bool             is_delete,
                                             brcm_wsec_key_t *out_key)
{
    brcm_memzero(out_key, sizeof(*out_key));
    out_key->is_delete = is_delete;

    bool saw_key_field = false;
    bool saw_explicit_key_type = false;
    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;

    while (brcm_wdi_next_tlv(buf, len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO && l >= 12U) {
            /*
             * Exact WDK 10.0.28000 WDI_CIPHER_KEY_TYPE_STRUCT (0x004E, 13 bytes):
             *   [0..3]  CipherAlgorithm (WDI_CIPHER_ALGORITHM)
             *   [4..7]  Direction       (WDI_CIPHER_KEY_DIRECTION: 1=IN, 2=OUT, 3=BOTH)
             *   [8]     Static          (UINT8)
             *   [9..12] KeyType         (WDI_CIPHER_KEY_TYPE: 1=Pairwise, 2=Group, 3=IGTK)
             * Fallback to legacy 12-byte synthetic layout [0..3]=algo,[4..7]=type,[8..11]=dir.
             */
            uint32_t cipher_algo = brcm_get_le32(v + 0U);
            uint32_t key_dir     = 0U;
            uint32_t key_type    = 0U;
            if (l >= 13U) {
                key_dir  = brcm_get_le32(v + 4U);
                key_type = brcm_get_le32(v + 9U);
            } else {
                key_type = brcm_get_le32(v + 4U);
                key_dir  = brcm_get_le32(v + 8U);
            }

            out_key->algo        = brcm_wdi_cipher_to_brcm_algo(cipher_algo);
            out_key->is_pairwise = (key_type == BRCM_WDI_KEY_TYPE_PAIRWISE);
            saw_explicit_key_type = true;
            if (key_dir == BRCM_WDI_KEY_DIR_OUTBOUND ||
                key_dir == BRCM_WDI_KEY_DIR_BOTH ||
                key_type == BRCM_WDI_KEY_TYPE_GROUP ||
                key_type == BRCM_WDI_KEY_TYPE_IGTK) {
                out_key->flags |= BRCM_WSEC_PRIMARY_KEY;
            }
            if (!out_key->is_pairwise) {
                brcm_memzero(out_key->peer_mac, 6U);
            }
            saw_key_field = true;
        } else if (t == BRCM_WDI_TLV_CIPHER_KEY_ID && l >= 4U) {
            out_key->key_index = brcm_get_le32(v);
            saw_key_field = true;
        } else if (t == BRCM_WDI_TLV_CIPHER_KEY_RSC && l >= 6U) {
            /* Match Linux brcmfmac cfg80211.c:2603-2613 6-byte RSC -> rxiv_hi/lo */
            out_key->iv_initialized = true;
            out_key->rxiv_hi = ((uint32_t)v[5] << 24) | ((uint32_t)v[4] << 16) |
                               ((uint32_t)v[3] << 8)  | (uint32_t)v[2];
            out_key->rxiv_lo = (uint16_t)(((uint16_t)v[1] << 8) | (uint16_t)v[0]);
            saw_key_field = true;
        } else if ((t == BRCM_WDI_TLV_PEER_MAC_ADDRESS || t == BRCM_WDI_TLV_BSSID) && l >= 6U) {
            bool non_zero = false;
            for (size_t i = 0U; i < 6U; i++) {
                if (v[i] != 0U) {
                    non_zero = true;
                    break;
                }
            }
            bool is_unicast = non_zero && ((v[0] & 0x01U) == 0U);
            if (!saw_explicit_key_type) {
                if (is_unicast) {
                    brcm_memcpy(out_key->peer_mac, v, 6U);
                    out_key->is_pairwise = true;
                }
            } else if (out_key->is_pairwise && is_unicast) {
                brcm_memcpy(out_key->peer_mac, v, 6U);
            }
            saw_key_field = true;
        } else if ((t == BRCM_WDI_TLV_CIPHER_KEY_CCMP_KEY ||
                    t == BRCM_WDI_TLV_CIPHER_KEY_CCMP_256_KEY) &&
                   l > 0U && l <= BRCM_WSEC_MAX_KEY_LEN) {
            brcm_memcpy(out_key->key_data, v, l);
            out_key->key_len = (uint32_t)l;
            if (out_key->algo == BRCM_CRYPTO_ALGO_OFF) {
                out_key->algo = (l == 32U || t == BRCM_WDI_TLV_CIPHER_KEY_CCMP_256_KEY)
                                    ? BRCM_CRYPTO_ALGO_AES_CCM256
                                    : BRCM_CRYPTO_ALGO_AES_CCM;
            }
            saw_key_field = true;
        } else if ((t == BRCM_WDI_TLV_CIPHER_KEY_GCMP_KEY ||
                    t == BRCM_WDI_TLV_CIPHER_KEY_GCMP_256_KEY) &&
                   l > 0U && l <= BRCM_WSEC_MAX_KEY_LEN) {
            brcm_memcpy(out_key->key_data, v, l);
            out_key->key_len = (uint32_t)l;
            if (out_key->algo == BRCM_CRYPTO_ALGO_OFF) {
                out_key->algo = (l == 32U || t == BRCM_WDI_TLV_CIPHER_KEY_GCMP_256_KEY)
                                    ? BRCM_CRYPTO_ALGO_AES_GCM256
                                    : BRCM_CRYPTO_ALGO_AES_GCM;
            }
            saw_key_field = true;
        } else if (t == BRCM_WDI_TLV_CIPHER_KEY_TKIP_KEY && l > 0U && l <= BRCM_WSEC_MAX_KEY_LEN) {
            brcm_memcpy(out_key->key_data, v, l);
            out_key->key_len = (uint32_t)l;
            if (out_key->algo == BRCM_CRYPTO_ALGO_OFF) {
                out_key->algo = BRCM_CRYPTO_ALGO_TKIP;
            }
            saw_key_field = true;
        } else if (t == BRCM_WDI_TLV_CIPHER_KEY_TKIP_INFO && l >= BRCM_WDI_TLV_HDR_SIZE) {
            size_t ipos = 0U;
            uint16_t it = 0U, il = 0U;
            const uint8_t *iv = NULL;
            size_t tkip_key_len = 0U;
            size_t tkip_mic_len = 0U;
            uint8_t tkip_mic[16];
            brcm_memzero(tkip_mic, sizeof(tkip_mic));
            while (brcm_wdi_next_tlv(v, l, &ipos, &it, &iv, &il)) {
                if (it == BRCM_WDI_TLV_CIPHER_KEY_TKIP_KEY && il > 0U && il <= BRCM_WSEC_MAX_KEY_LEN) {
                    brcm_memcpy(out_key->key_data, iv, il);
                    tkip_key_len = (size_t)il;
                    if (out_key->algo == BRCM_CRYPTO_ALGO_OFF) {
                        out_key->algo = BRCM_CRYPTO_ALGO_TKIP;
                    }
                    saw_key_field = true;
                } else if (it == BRCM_WDI_TLV_CIPHER_KEY_TKIP_MIC && il > 0U && il <= sizeof(tkip_mic)) {
                    brcm_memcpy(tkip_mic, iv, il);
                    tkip_mic_len = (size_t)il;
                }
            }
            if (tkip_key_len > 0U) {
                if (tkip_key_len == 16U && tkip_mic_len > 0U &&
                    (tkip_key_len + tkip_mic_len) <= BRCM_WSEC_MAX_KEY_LEN) {
                    brcm_memcpy(out_key->key_data + 16U, tkip_mic, tkip_mic_len);
                    out_key->key_len = (uint32_t)(tkip_key_len + tkip_mic_len);
                } else {
                    out_key->key_len = (uint32_t)tkip_key_len;
                }
            }
        } else if ((t == BRCM_WDI_TLV_CIPHER_KEY_BIP_KEY ||
                    t == BRCM_WDI_TLV_CIPHER_KEY_BIP_GMAC_256_KEY) &&
                   l > 0U && l <= BRCM_WSEC_MAX_KEY_LEN) {
            /* Preserve explicit BIP-GMAC-128/256 algo if KEY_TYPE_INFO set it; otherwise infer
             * from TLV type (0x0165 -> BIP_GMAC_256, 0x0051 -> BIP-CMAC-128 via AES_CCM). */
            brcm_memcpy(out_key->key_data, v, l);
            out_key->key_len = (uint32_t)l;
            if (out_key->algo == BRCM_CRYPTO_ALGO_OFF) {
                out_key->algo = (t == BRCM_WDI_TLV_CIPHER_KEY_BIP_GMAC_256_KEY || l == 32U)
                                    ? BRCM_CRYPTO_ALGO_BIP_GMAC_256
                                    : BRCM_CRYPTO_ALGO_AES_CCM;
            }
            out_key->is_pairwise = false;
            out_key->flags      |= BRCM_WSEC_PRIMARY_KEY;
            brcm_memzero(out_key->peer_mac, 6U);
            saw_key_field = true;
        }
    }

    if (!saw_key_field || out_key->key_index > 5U) {
        return false;
    }
    if (!is_delete && out_key->key_len == 0U) {
        return false;
    }
    return true;
}

brcm_status_t brcm_wdi_parse_cipher_keys_req(const uint8_t   *tlv_buf,
                                             size_t           tlv_len,
                                             bool             is_delete,
                                             brcm_wsec_key_t *out_keys,
                                             size_t           max_keys,
                                             size_t          *out_count)
{
    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE ||
        out_keys == NULL || max_keys == 0U || out_count == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    *out_count = 0U;
    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    bool found_container = false;

    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_SET_CIPHER_KEY_INFO ||
            t == BRCM_WDI_TLV_DELETE_CIPHER_KEY_INFO) {
            found_container = true;
            if (*out_count < max_keys &&
                brcm_wdi_parse_one_key_container(v, l, is_delete, &out_keys[*out_count])) {
                (*out_count)++;
            }
        }
    }

    /* Also support flat un-wrapped key TLVs if caller omitted outer 0x52/0x53 container */
    if (!found_container && *out_count < max_keys) {
        if (brcm_wdi_parse_one_key_container(tlv_buf, tlv_len, is_delete, &out_keys[0])) {
            *out_count = 1U;
        }
    }

    return (*out_count > 0U) ? BRCM_OK : BRCM_ERR_BAD_FORMAT;
}

brcm_status_t brcm_wdi_parse_radio_state_req(const uint8_t *tlv_buf,
                                             size_t         tlv_len,
                                             bool          *out_radio_on)
{
    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE || out_radio_on == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if ((t == BRCM_WDI_TLV_SET_RADIO_STATE || t == 0x0049U) && l >= 1U) {
            *out_radio_on = (v[0] != 0U);
            return BRCM_OK;
        }
    }
    return BRCM_ERR_BAD_FORMAT;
}

brcm_status_t brcm_wdi_parse_power_state_req(const uint8_t *tlv_buf,
                                             size_t         tlv_len,
                                             uint32_t      *out_power_state)
{
    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE || out_power_state == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_POWER_STATE && l >= 4U) {
            *out_power_state = brcm_get_le32(v);
            return BRCM_OK;
        }
    }
    return BRCM_ERR_BAD_FORMAT;
}

static uint32_t brcm_rssi_to_link_quality(int16_t rssi)
{
    if (rssi <= -95) {
        return 0U;
    }
    if (rssi >= -40) {
        return 100U;
    }
    return (uint32_t)(((int32_t)(rssi + 95) * 100) / 55);
}

static uint32_t brcm_band_to_wdi_band_id(uint8_t band)
{
    if (band == (uint8_t)BRCM_BAND_5G) {
        return BRCM_WDI_BAND_ID_5000;
    }
    if (band == (uint8_t)BRCM_BAND_6G) {
        return BRCM_WDI_BAND_ID_6000;
    }
    return BRCM_WDI_BAND_ID_2400;
}

brcm_status_t brcm_wdi_build_bss_entry_list_range(const brcm_bss_cache_t *cache,
                                                  uint32_t                start_idx,
                                                  uint8_t                *out_buf,
                                                  size_t                  out_cap,
                                                  size_t                 *out_len,
                                                  uint32_t               *out_next_idx)
{
    if (cache == NULL || out_buf == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t limit = (cache->count < BRCM_MAX_SCAN_BSSS) ? cache->count : BRCM_MAX_SCAN_BSSS;
    size_t pos = 0U;
    uint32_t i = start_idx;
    for (; i < limit; i++) {
        const brcm_bss_entry_t *e = &cache->entries[i];
        if (!e->valid) {
            continue;
        }

        /* Reserve 4-byte outer WDI_TLV_BSS_ENTRY header */
        if (pos > out_cap || (out_cap - pos) < BRCM_WDI_TLV_HDR_SIZE) {
            break;
        }
        size_t entry_hdr_pos = pos;
        size_t inner_pos     = pos + BRCM_WDI_TLV_HDR_SIZE;

        /* 1. WDI_TLV_BSSID (6 bytes) */
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                 BRCM_WDI_TLV_BSSID, e->bssid, 6U)) {
            break;
        }

        /* 2. WDI_TLV_BSS_ENTRY_SIGNAL_INFO (INT32 rssi + UINT32 linkQuality) */
        uint8_t sig_val[8];
        brcm_put_le32(sig_val + 0U, (uint32_t)(int32_t)e->rssi);
        brcm_put_le32(sig_val + 4U, brcm_rssi_to_link_quality(e->rssi));
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                 BRCM_WDI_TLV_BSS_ENTRY_SIGNAL_INFO, sig_val, 8U)) {
            break;
        }

        /* 3. WDI_TLV_BSS_ENTRY_CHANNEL_INFO (UINT32 Channel + UINT32 BandId per WDK spec) */
        uint8_t ch_val[8];
        brcm_put_le32(ch_val + 0U, (uint32_t)e->channel);
        brcm_put_le32(ch_val + 4U, brcm_band_to_wdi_band_id(e->band));
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                 BRCM_WDI_TLV_BSS_ENTRY_CHANNEL_INFO, ch_val, 8U)) {
            break;
        }

        /*
         * 4. WDI_TLV_BEACON_FRAME (0x000A): 12-byte 802.11 Beacon fixed body
         *    (8B Timestamp + 2B BeaconInterval + 2B Capability) + IEs (written directly
         *    into out_buf to keep kernel stack usage tiny).
         */
        size_t ie_body_len = (e->ie_len > 0U && e->ie_len <= BRCM_BSS_MAX_IE_BYTES)
                                 ? (size_t)e->ie_len
                                 : (2U + (size_t)e->ssid_len);
        size_t b_len = 12U + ie_body_len;
        size_t b_tlv_need = BRCM_WDI_TLV_HDR_SIZE + b_len;
        if (b_len > 0xFFFFU || b_tlv_need > (out_cap - inner_pos)) {
            if (pos == 0U) {
                /* Entry exceeds entire output capacity: skip to avoid infinite loop */
                continue;
            }
            break;
        }
        brcm_put_le16(out_buf + inner_pos, BRCM_WDI_TLV_BEACON_FRAME);
        brcm_put_le16(out_buf + inner_pos + 2U, (uint16_t)b_len);
        uint8_t *bcn = out_buf + inner_pos + BRCM_WDI_TLV_HDR_SIZE;
        brcm_memzero(bcn, 12U);
        brcm_put_le16(bcn + 8U, (e->beacon_period != 0U) ? e->beacon_period : 100U);
        brcm_put_le16(bcn + 10U, e->capability);
        if (e->ie_len > 0U && e->ie_len <= BRCM_BSS_MAX_IE_BYTES) {
            brcm_memcpy(bcn + 12U, e->ie_data, e->ie_len);
        } else {
            bcn[12] = 0U;
            bcn[13] = e->ssid_len;
            if (e->ssid_len > 0U) {
                brcm_memcpy(bcn + 14U, e->ssid, e->ssid_len);
            }
        }
        inner_pos += b_tlv_need;

        /* Patch outer WDI_TLV_BSS_ENTRY header length */
        size_t body_len = inner_pos - (entry_hdr_pos + BRCM_WDI_TLV_HDR_SIZE);
        if (body_len > 0xFFFFU) {
            if (pos == 0U) {
                continue;
            }
            break;
        }
        brcm_put_le16(out_buf + entry_hdr_pos, BRCM_WDI_TLV_BSS_ENTRY);
        brcm_put_le16(out_buf + entry_hdr_pos + 2U, (uint16_t)body_len);
        pos = inner_pos;
    }

    *out_len = pos;
    if (out_next_idx != NULL) {
        *out_next_idx = i;
    }
    return BRCM_OK;
}

brcm_status_t brcm_wdi_build_bss_entry_list(const brcm_bss_cache_t *cache,
                                            uint8_t                *out_buf,
                                            size_t                  out_cap,
                                            size_t                 *out_len)
{
    return brcm_wdi_build_bss_entry_list_range(cache, 0U, out_buf, out_cap, out_len, NULL);
}

static bool brcm_find_rsn_group_cipher(const uint8_t *ies, size_t ies_len, uint8_t out_suite[4])
{
    if (ies == NULL || ies_len < 8U) {
        return false;
    }
    size_t pos = 0U;
    while (pos + 2U <= ies_len) {
        uint8_t id  = ies[pos];
        uint8_t len = ies[pos + 1U];
        if ((size_t)len > (ies_len - pos - 2U)) {
            break;
        }
        if (id == 48U && len >= 6U) {
            brcm_memcpy(out_suite, ies + pos + 4U, 4U);
            return true;
        }
        pos += 2U + (size_t)len;
    }
    return false;
}

static uint32_t brcm_rsn_suite_to_wdi_cipher(const uint8_t suite[4], uint32_t fallback)
{
    if (suite[0] == 0x00U && suite[1] == 0x0FU && suite[2] == 0xACU) {
        switch (suite[3]) {
        case 0x01U: return BRCM_WDI_CIPHER_WEP40;
        case 0x02U: return BRCM_WDI_CIPHER_TKIP;
        case 0x04U: return BRCM_WDI_CIPHER_CCMP;
        case 0x05U: return BRCM_WDI_CIPHER_WEP104;
        case 0x08U: return BRCM_WDI_CIPHER_GCMP;
        case 0x09U: return BRCM_WDI_CIPHER_GCMP_256;
        case 0x0AU: return BRCM_WDI_CIPHER_CCMP_256;
        default:    break;
        }
    }
    return fallback;
}

brcm_status_t brcm_msgbuf_parse_assoc_info(const uint8_t     *buf,
                                           size_t             len,
                                           brcm_assoc_info_t *out_info)
{
    if (out_info == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_info, sizeof(*out_info));
    if (buf == NULL || len < 8U) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t req_len  = brcm_get_le32(buf + 0U);
    uint32_t resp_len = brcm_get_le32(buf + 4U);
    if (req_len > BRCM_MSGBUF_MAX_IOCTL_BYTES && resp_len > BRCM_MSGBUF_MAX_IOCTL_BYTES) {
        return BRCM_ERR_BAD_FORMAT;
    }
    if (req_len > BRCM_MSGBUF_MAX_IOCTL_BYTES) {
        req_len = 0U;
    }
    if (resp_len > BRCM_MSGBUF_MAX_IOCTL_BYTES) {
        resp_len = 0U;
    }

    out_info->valid        = true;
    out_info->req_raw_len  = req_len;
    out_info->resp_raw_len = resp_len;
    if (len >= 12U) {
        out_info->flags = brcm_get_le32(buf + 8U);
    }
    if (len >= 16U) {
        out_info->req_cap    = brcm_get_le16(buf + 12U);
        out_info->req_listen = brcm_get_le16(buf + 14U);
    }
    if (len >= 28U) {
        out_info->resp_cap    = brcm_get_le16(buf + 22U);
        out_info->resp_status = brcm_get_le16(buf + 24U);
        out_info->resp_aid    = brcm_get_le16(buf + 26U);
    }
    return BRCM_OK;
}

size_t brcm_msgbuf_trim_assoc_ies(const uint8_t *buf,
                                  size_t         buf_len,
                                  size_t         hint_len,
                                  bool           is_resp)
{
    if (buf == NULL || buf_len < 2U) {
        return 0U;
    }
    size_t limit = buf_len;
    if (hint_len > 0U && hint_len < limit) {
        limit = hint_len;
    }
    if (limit > BRCM_BSS_MAX_IE_BYTES) {
        limit = BRCM_BSS_MAX_IE_BYTES;
    }

    size_t pos = 0U;
    while (pos + 2U <= limit) {
        uint8_t id   = buf[pos];
        uint8_t elen = buf[pos + 1U];
        /* Stop at trailing zero-padding (00 00): SSID tag 0 len 0 is never valid in AssocResp
         * and never appears after offset 0 in an AssocReq IE list. */
        if (id == 0U && elen == 0U && (is_resp || pos > 0U)) {
            break;
        }
        if ((size_t)elen > (limit - pos - 2U)) {
            break;
        }
        pos += 2U + (size_t)elen;
    }
    return pos;
}

brcm_status_t brcm_wdi_build_assoc_result_with_ies(const uint8_t             bssid[6],
                                                   const uint8_t            *ssid,
                                                   uint8_t                   ssid_len,
                                                   const uint8_t            *beacon_ies,
                                                   size_t                    beacon_ies_len,
                                                   uint16_t                  beacon_period,
                                                   uint16_t                  capability,
                                                   const brcm_wdi_assoc_ies_t *assoc_ies,
                                                   uint32_t                  assoc_status,
                                                   uint32_t                  status_code,
                                                   uint32_t                  auth_algo,
                                                   uint32_t                  cipher_algo,
                                                   uint32_t                  band_id,
                                                   uint32_t                  phy_type,
                                                   uint8_t                  *out_buf,
                                                   size_t                    out_cap,
                                                   size_t                   *out_len)
{
    if (bssid == NULL || out_buf == NULL || out_len == NULL ||
        (ssid_len > 0U && ssid == NULL) || ssid_len > BRCM_MSGBUF_MAX_SSID_LEN ||
        (beacon_ies_len > 0U && beacon_ies == NULL)) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (assoc_ies != NULL &&
        ((assoc_ies->assoc_req_ies_len > 0U && assoc_ies->assoc_req_ies == NULL) ||
         (assoc_ies->assoc_resp_ies_len > 0U && assoc_ies->assoc_resp_ies == NULL))) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (out_cap < BRCM_WDI_TLV_HDR_SIZE) {
        return BRCM_ERR_NO_SPACE;
    }

    size_t inner_pos = BRCM_WDI_TLV_HDR_SIZE;

    /* 1. WDI_TLV_BSSID (0x0002, 6 bytes) */
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                             BRCM_WDI_TLV_BSSID, bssid, 6U)) {
        return BRCM_ERR_NO_SPACE;
    }

    /* Inspect real AP Beacon RSN IE (if available) */
    bool beacon_has_rsn = false;
    uint8_t beacon_mfp  = (uint8_t)BRCM_MFP_NONE;
    uint8_t parsed_bip_suite[4] = { 0x00U, 0x0FU, 0xACU, 0x06U };
    bool    has_parsed_bip      = false;
    if (beacon_ies != NULL && beacon_ies_len > 0U) {
        const uint8_t *bcn_sec_ie = NULL;
        size_t bcn_sec_len = 0U;
        if (brcm_ie_run_find_security_ie(beacon_ies, beacon_ies_len, &bcn_sec_ie, &bcn_sec_len) &&
            bcn_sec_ie[0] == 48U) {
            beacon_has_rsn = true;
            uint8_t parsed_mfp = 0U;
            if (brcm_rsn_ie_parse_mfp_bip(bcn_sec_ie, bcn_sec_len, &parsed_mfp,
                                          parsed_bip_suite, &has_parsed_bip)) {
                beacon_mfp = parsed_mfp;
            }
        }
    }

    /* Inspect real over-the-air STA AssocReq IEs from BCM4387 (if available) */
    const uint8_t *real_req_ies  = NULL;
    size_t         real_req_len  = 0U;
    const uint8_t *real_resp_ies = NULL;
    size_t         real_resp_len = 0U;
    if (assoc_ies != NULL) {
        if (assoc_ies->assoc_req_ies != NULL && assoc_ies->assoc_req_ies_len > 0U) {
            real_req_len = brcm_msgbuf_trim_assoc_ies(assoc_ies->assoc_req_ies,
                                                      assoc_ies->assoc_req_ies_len,
                                                      assoc_ies->assoc_req_ies_len,
                                                      false);
            if (real_req_len > 0U) {
                real_req_ies = assoc_ies->assoc_req_ies;
            }
        }
        if (assoc_ies->assoc_resp_ies != NULL && assoc_ies->assoc_resp_ies_len > 0U) {
            real_resp_len = brcm_msgbuf_trim_assoc_ies(assoc_ies->assoc_resp_ies,
                                                       assoc_ies->assoc_resp_ies_len,
                                                       assoc_ies->assoc_resp_ies_len,
                                                       true);
            if (real_resp_len > 0U) {
                real_resp_ies = assoc_ies->assoc_resp_ies;
            }
        }
    }

    /*
     * Determine ACTUAL negotiated 802.11w MFP (never blindly trust AP Beacon MFPC=1 when
     * BCM4387 associated with mfp=0 — reporting BIP when firmware did not negotiate MFP
     * breaks nwifi.sys 4-way handshake M1/M3/IGTK validation!).
     */
    uint8_t effective_mfp = (uint8_t)BRCM_MFP_NONE;
    if (cipher_algo != BRCM_WDI_CIPHER_NONE) {
        if (real_req_ies != NULL && real_req_len > 0U) {
            const uint8_t *req_sec_ie = NULL;
            size_t req_sec_len = 0U;
            if (brcm_ie_run_find_security_ie(real_req_ies, real_req_len, &req_sec_ie, &req_sec_len) &&
                req_sec_ie[0] == 48U) {
                uint8_t req_mfp = (uint8_t)BRCM_MFP_NONE;
                uint8_t req_bip[4];
                bool    req_has_bip = false;
                if (brcm_rsn_ie_parse_mfp_bip(req_sec_ie, req_sec_len, &req_mfp, req_bip, &req_has_bip) &&
                    req_mfp != (uint8_t)BRCM_MFP_NONE &&
                    (!beacon_has_rsn || beacon_mfp != (uint8_t)BRCM_MFP_NONE)) {
                    effective_mfp = req_mfp;
                    if (req_has_bip) {
                        brcm_memcpy(parsed_bip_suite, req_bip, 4U);
                        has_parsed_bip = true;
                    }
                }
            }
        } else if (assoc_ies != NULL && assoc_ies->has_negotiated_mfp) {
            if (assoc_ies->negotiated_mfp != (uint8_t)BRCM_MFP_NONE &&
                (!beacon_has_rsn || beacon_mfp != (uint8_t)BRCM_MFP_NONE)) {
                effective_mfp = assoc_ies->negotiated_mfp;
            }
        } else {
            effective_mfp = beacon_mfp;
        }
    }

    /* Derive MulticastDataCipherAlgorithm from actual RSN group cipher suite if available */
    uint32_t mcast_data_cipher = cipher_algo;
    if (cipher_algo != BRCM_WDI_CIPHER_NONE) {
        uint8_t grp_suite[4];
        if ((real_req_ies != NULL && brcm_find_rsn_group_cipher(real_req_ies, real_req_len, grp_suite)) ||
            (beacon_ies != NULL && brcm_find_rsn_group_cipher(beacon_ies, beacon_ies_len, grp_suite))) {
            mcast_data_cipher = brcm_rsn_suite_to_wdi_cipher(grp_suite, cipher_algo);
        }
    }

    /*
     * 2. WDI_TLV_ASSOCIATION_RESULT_PARAMETERS (0x002D, 48 = 0x30 bytes exact
     *    per Microsoft WDK WiFiCx wifihaltestdata.h):
     *   [0..3]   AssociationStatus (0 = WDI_ASSOC_STATUS_SUCCESS)
     *   [4..7]   StatusCode (802.11 status code)
     *   [8]      ReAssociationRequest (0)
     *   [9..12]  AuthAlgorithm
     *   [13..16] UnicastCipherAlgorithm
     *   [17..20] MulticastDataCipherAlgorithm
     *   [21..24] MulticastMgmtCipherAlgorithm
     *   [25]     FourAddressSupported (0)
     *   [26]     PortAuthorized (1 for Open, 0 for RSNA/SAE until 4-way keys)
     *   [27]     WMMQoSEnabled (1)
     *   [28..31] DSInfo (0)
     *   [32..35] AssociationComebackTime (0)
     *   [36..39] BandId
     *   [40..43] IHVAssociationStatus (0)
     *   [44..47] DisableDataPathOffloadsScenario (0)
     */
    uint8_t params[48];
    brcm_memzero(params, sizeof(params));
    brcm_put_le32(params + 0U, assoc_status);
    brcm_put_le32(params + 4U, status_code);
    params[8] = 0U;
    brcm_put_le32(params + 9U, auth_algo);
    brcm_put_le32(params + 13U, cipher_algo);
    brcm_put_le32(params + 17U, mcast_data_cipher);
    uint32_t mcast_mgmt_cipher = 0U;
    if (cipher_algo != BRCM_WDI_CIPHER_NONE && effective_mfp != (uint8_t)BRCM_MFP_NONE) {
        if (has_parsed_bip && parsed_bip_suite[0] == 0x00U &&
            parsed_bip_suite[1] == 0x0FU && parsed_bip_suite[2] == 0xACU) {
            switch (parsed_bip_suite[3]) {
            case 0x0BU: mcast_mgmt_cipher = BRCM_WDI_CIPHER_BIP_GMAC_128; break;
            case 0x0CU: mcast_mgmt_cipher = BRCM_WDI_CIPHER_BIP_GMAC_256; break;
            case 0x0DU: mcast_mgmt_cipher = BRCM_WDI_CIPHER_BIP_CMAC_256; break;
            default:    mcast_mgmt_cipher = BRCM_WDI_CIPHER_BIP;          break;
            }
        } else if (auth_algo == BRCM_WDI_AUTH_WPA3_ENT_192 ||
                   cipher_algo == BRCM_WDI_CIPHER_GCMP_256 ||
                   cipher_algo == BRCM_WDI_CIPHER_CCMP_256) {
            mcast_mgmt_cipher = BRCM_WDI_CIPHER_BIP_GMAC_256;
        } else {
            mcast_mgmt_cipher = BRCM_WDI_CIPHER_BIP;
        }
    }
    brcm_put_le32(params + 21U, mcast_mgmt_cipher);
    params[25] = 0U;
    params[26] = (auth_algo == BRCM_WDI_AUTH_OPEN && cipher_algo == BRCM_WDI_CIPHER_NONE) ? 1U : 0U;
    params[27] = 1U; /* WMM QoS enabled */
    brcm_put_le32(params + 36U, (band_id != 0U) ? band_id : BRCM_WDI_BAND_ID_5000);
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                             BRCM_WDI_TLV_ASSOC_RESULT_PARAMETERS, params, sizeof(params))) {
        return BRCM_ERR_NO_SPACE;
    }

    uint16_t eff_cap = (capability != 0U)
                           ? capability
                           : ((auth_algo == BRCM_WDI_AUTH_OPEN && cipher_algo == BRCM_WDI_CIPHER_NONE)
                                  ? 0x0401U
                                  : 0x0411U);

    /*
     * 3. WDI_TLV_ASSOCIATION_REQUEST_FRAME (0x002E): Cap(2)+ListenInt(2)+IEs.
     *    CRITICAL for WPA2 4-way handshake: Windows nwifi.sys copies the RSN IE from this TLV
     *    verbatim into EAPOL M2 Key Data, and hostapd enforces byte-for-byte equality with
     *    the RSN IE BCM4387 transmitted over the air in the 802.11 Association Request!
     */
    uint16_t req_cap    = (assoc_ies != NULL && assoc_ies->req_cap != 0U) ? assoc_ies->req_cap : eff_cap;
    uint16_t req_listen = (assoc_ies != NULL && assoc_ies->req_listen != 0U) ? assoc_ies->req_listen : 0x000AU;
    if (real_req_ies != NULL && real_req_len > 0U) {
        size_t req_body_len = 4U + real_req_len;
        size_t req_tlv_need = BRCM_WDI_TLV_HDR_SIZE + req_body_len;
        if (req_body_len > 0xFFFFU || req_tlv_need > (out_cap - inner_pos)) {
            return BRCM_ERR_NO_SPACE;
        }
        brcm_put_le16(out_buf + inner_pos, BRCM_WDI_TLV_ASSOC_REQUEST_FRAME);
        brcm_put_le16(out_buf + inner_pos + 2U, (uint16_t)req_body_len);
        uint8_t *req_dst = out_buf + inner_pos + BRCM_WDI_TLV_HDR_SIZE;
        brcm_put_le16(req_dst + 0U, req_cap);
        brcm_put_le16(req_dst + 2U, req_listen);
        brcm_memcpy(req_dst + 4U, real_req_ies, real_req_len);
        inner_pos += req_tlv_need;
    } else {
        uint8_t req_frame[4U + 2U + BRCM_MSGBUF_MAX_SSID_LEN + 28U];
        brcm_put_le16(req_frame + 0U, req_cap);
        brcm_put_le16(req_frame + 2U, req_listen);
        req_frame[4] = 0U;
        req_frame[5] = ssid_len;
        if (ssid_len > 0U) {
            brcm_memcpy(req_frame + 6U, ssid, ssid_len);
        }
        size_t req_len = 6U + (size_t)ssid_len;
        if (auth_algo != BRCM_WDI_AUTH_OPEN && auth_algo != BRCM_WDI_AUTH_SHARED_KEY &&
            cipher_algo != BRCM_WDI_CIPHER_NONE) {
            uint8_t group_suite[4] = { 0x00U, 0x0FU, 0xACU, 0x04U };
            (void)brcm_find_rsn_group_cipher(beacon_ies, beacon_ies_len, group_suite);
            uint8_t pw_type = 0x04U;
            if (cipher_algo == BRCM_WDI_CIPHER_TKIP) {
                pw_type = 0x02U;
            } else if (cipher_algo == BRCM_WDI_CIPHER_GCMP) {
                pw_type = 0x08U;
            } else if (cipher_algo == BRCM_WDI_CIPHER_GCMP_256) {
                pw_type = 0x09U;
            } else if (cipher_algo == BRCM_WDI_CIPHER_CCMP_256) {
                pw_type = 0x0AU;
            }
            uint8_t akm_type = 0x02U;
            if (auth_algo == BRCM_WDI_AUTH_WPA3_SAE) {
                akm_type = 0x08U;
            } else if (auth_algo == BRCM_WDI_AUTH_OWE) {
                akm_type = 0x12U; /* 18 = OWE */
            } else if (auth_algo == BRCM_WDI_AUTH_WPA3_ENT_192) {
                akm_type = 0x0CU; /* 12 = Suite-B 192-bit SHA384 */
            } else if (auth_algo == BRCM_WDI_AUTH_WPA3_ENT) {
                akm_type = 0x05U; /* 5 = 802.1X SHA256 */
            } else if (auth_algo == BRCM_WDI_AUTH_RSNA) {
                akm_type = 0x01U;
            }
            uint16_t rsn_cap = (auth_algo == BRCM_WDI_AUTH_WPA3_SAE ||
                                auth_algo == BRCM_WDI_AUTH_OWE ||
                                auth_algo == BRCM_WDI_AUTH_WPA3_ENT ||
                                auth_algo == BRCM_WDI_AUTH_WPA3_ENT_192 ||
                                effective_mfp == (uint8_t)BRCM_MFP_REQUIRED)
                                   ? 0x00C0U
                                   : ((effective_mfp == (uint8_t)BRCM_MFP_CAPABLE) ? 0x0080U : 0x0000U);
            bool add_bip = (effective_mfp != (uint8_t)BRCM_MFP_NONE);
            uint8_t bip_type = 0x06U;
            if (mcast_mgmt_cipher == BRCM_WDI_CIPHER_BIP_GMAC_128) {
                bip_type = 0x0BU;
            } else if (mcast_mgmt_cipher == BRCM_WDI_CIPHER_BIP_GMAC_256) {
                bip_type = 0x0CU;
            } else if (mcast_mgmt_cipher == BRCM_WDI_CIPHER_BIP_CMAC_256) {
                bip_type = 0x0DU;
            }
            uint8_t *rsn = req_frame + req_len;
            rsn[0]  = 48U;   /* RSN IE tag */
            rsn[1]  = add_bip ? 26U : 20U;
            rsn[2]  = 0x01U; rsn[3]  = 0x00U; /* Version 1 */
            brcm_memcpy(rsn + 4U, group_suite, 4U);
            rsn[8]  = 0x01U; rsn[9]  = 0x00U; /* Pairwise count = 1 */
            rsn[10] = 0x00U; rsn[11] = 0x0FU; rsn[12] = 0xACU; rsn[13] = pw_type;
            rsn[14] = 0x01U; rsn[15] = 0x00U; /* AKM count = 1 */
            rsn[16] = 0x00U; rsn[17] = 0x0FU; rsn[18] = 0xACU; rsn[19] = akm_type;
            brcm_put_le16(rsn + 20U, rsn_cap);
            req_len += 22U;
            if (add_bip) {
                rsn[22] = 0x00U; rsn[23] = 0x00U; /* PMKID count = 0 */
                rsn[24] = 0x00U; rsn[25] = 0x0FU; rsn[26] = 0xACU; rsn[27] = bip_type;
                req_len += 6U;
            }
        }
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                 BRCM_WDI_TLV_ASSOC_REQUEST_FRAME,
                                 req_frame, (uint16_t)req_len)) {
            return BRCM_ERR_NO_SPACE;
        }
    }

    /* 4. WDI_TLV_ASSOCIATION_RESPONSE_FRAME (0x002F): Cap(2)+Status(2)+AID(2)[+real AssocResp IEs] */
    uint16_t resp_cap = (assoc_ies != NULL && assoc_ies->resp_cap != 0U) ? assoc_ies->resp_cap : eff_cap;
    uint16_t resp_aid = (assoc_ies != NULL && assoc_ies->resp_aid != 0U) ? assoc_ies->resp_aid : 0xC001U;
    size_t resp_body_len = 6U + real_resp_len;
    size_t resp_tlv_need = BRCM_WDI_TLV_HDR_SIZE + resp_body_len;
    if (resp_body_len > 0xFFFFU || resp_tlv_need > (out_cap - inner_pos)) {
        return BRCM_ERR_NO_SPACE;
    }
    brcm_put_le16(out_buf + inner_pos, BRCM_WDI_TLV_ASSOC_RESPONSE_FRAME);
    brcm_put_le16(out_buf + inner_pos + 2U, (uint16_t)resp_body_len);
    uint8_t *resp_dst = out_buf + inner_pos + BRCM_WDI_TLV_HDR_SIZE;
    brcm_put_le16(resp_dst + 0U, resp_cap);
    brcm_put_le16(resp_dst + 2U, (uint16_t)(status_code & 0xFFFFU));
    brcm_put_le16(resp_dst + 4U, resp_aid);
    if (real_resp_ies != NULL && real_resp_len > 0U) {
        brcm_memcpy(resp_dst + 6U, real_resp_ies, real_resp_len);
    }
    inner_pos += resp_tlv_need;

    /* 5. WDI_TLV_BEACON_PROBE_RESPONSE (0x0030): Timestamp(8)+Int(2)+Cap(2)+real AP Beacon IEs */
    size_t bcn_ie_len = (beacon_ies != NULL && beacon_ies_len > 0U && beacon_ies_len <= BRCM_BSS_MAX_IE_BYTES)
                            ? beacon_ies_len
                            : (2U + (size_t)ssid_len);
    size_t bcn_len = 12U + bcn_ie_len;
    size_t bcn_need = BRCM_WDI_TLV_HDR_SIZE + bcn_len;
    if (bcn_len > 0xFFFFU || bcn_need > (out_cap - inner_pos)) {
        return BRCM_ERR_NO_SPACE;
    }
    brcm_put_le16(out_buf + inner_pos, BRCM_WDI_TLV_BEACON_PROBE_RESPONSE);
    brcm_put_le16(out_buf + inner_pos + 2U, (uint16_t)bcn_len);
    uint8_t *bcn_dst = out_buf + inner_pos + BRCM_WDI_TLV_HDR_SIZE;
    brcm_memzero(bcn_dst, 12U);
    brcm_put_le16(bcn_dst + 8U, (beacon_period != 0U) ? beacon_period : 100U);
    brcm_put_le16(bcn_dst + 10U, eff_cap);
    if (beacon_ies != NULL && beacon_ies_len > 0U && beacon_ies_len <= BRCM_BSS_MAX_IE_BYTES) {
        brcm_memcpy(bcn_dst + 12U, beacon_ies, beacon_ies_len);
    } else {
        bcn_dst[12] = 0U;
        bcn_dst[13] = ssid_len;
        if (ssid_len > 0U) {
            brcm_memcpy(bcn_dst + 14U, ssid, ssid_len);
        }
    }
    inner_pos += bcn_need;

    /* 6. WDI_TLV_PHY_TYPE_LIST (0x0019, 4 bytes: default 802.11ax HE = 10 or VHT = 8) */
    uint8_t phy_val[4];
    brcm_put_le32(phy_val, (phy_type != 0U) ? phy_type : 10U);
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                             BRCM_WDI_TLV_PHY_TYPE_LIST, phy_val, sizeof(phy_val))) {
        return BRCM_ERR_NO_SPACE;
    }

    /* Patch outer WDI_TLV_ASSOCIATION_RESULT (0x0035) container header */
    size_t body_len = inner_pos - BRCM_WDI_TLV_HDR_SIZE;
    if (body_len > 0xFFFFU) {
        return BRCM_ERR_NO_SPACE;
    }
    brcm_put_le16(out_buf + 0U, BRCM_WDI_TLV_ASSOCIATION_RESULT);
    brcm_put_le16(out_buf + 2U, (uint16_t)body_len);
    *out_len = inner_pos;
    return BRCM_OK;
}

brcm_status_t brcm_wdi_build_assoc_result_ex(const uint8_t  bssid[6],
                                             const uint8_t *ssid,
                                             uint8_t        ssid_len,
                                             const uint8_t *beacon_ies,
                                             size_t         beacon_ies_len,
                                             uint16_t       beacon_period,
                                             uint16_t       capability,
                                             uint32_t       assoc_status,
                                             uint32_t       status_code,
                                             uint32_t       auth_algo,
                                             uint32_t       cipher_algo,
                                             uint32_t       band_id,
                                             uint32_t       phy_type,
                                             uint8_t       *out_buf,
                                             size_t         out_cap,
                                             size_t        *out_len)
{
    return brcm_wdi_build_assoc_result_with_ies(bssid,
                                                ssid,
                                                ssid_len,
                                                beacon_ies,
                                                beacon_ies_len,
                                                beacon_period,
                                                capability,
                                                NULL,
                                                assoc_status,
                                                status_code,
                                                auth_algo,
                                                cipher_algo,
                                                band_id,
                                                phy_type,
                                                out_buf,
                                                out_cap,
                                                out_len);
}

brcm_status_t brcm_wdi_build_assoc_result(const uint8_t  bssid[6],
                                          const uint8_t *ssid,
                                          uint8_t        ssid_len,
                                          uint32_t       assoc_status,
                                          uint32_t       status_code,
                                          uint32_t       auth_algo,
                                          uint32_t       cipher_algo,
                                          uint32_t       band_id,
                                          uint32_t       phy_type,
                                          uint8_t       *out_buf,
                                          size_t         out_cap,
                                          size_t        *out_len)
{
    return brcm_wdi_build_assoc_result_ex(bssid,
                                          ssid,
                                          ssid_len,
                                          NULL,
                                          0U,
                                          100U,
                                          0x0401U,
                                          assoc_status,
                                          status_code,
                                          auth_algo,
                                          cipher_algo,
                                          band_id,
                                          phy_type,
                                          out_buf,
                                          out_cap,
                                          out_len);
}

brcm_status_t brcm_wdi_build_link_state_change(const uint8_t peer_mac[6],
                                               uint32_t      tx_kbps,
                                               uint32_t      rx_kbps,
                                               uint32_t      link_quality,
                                               uint8_t      *out_buf,
                                               size_t        out_cap,
                                               size_t       *out_len)
{
    if (peer_mac == NULL || out_buf == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (link_quality > 100U) {
        link_quality = 100U;
    }

    /*
     * Exact WDK 10.0.28000 WDI_LINK_STATE_CHANGE_PARAMETERS_STRUCT (0x0056, 15 bytes):
     *   [0..5]   PeerMACAddress (6 bytes)
     *   [6..9]   TxLinkSpeed (kbps, LE32)
     *   [10..13] RxLinkSpeed (kbps, LE32)
     *   [14]     LinkQuality (0..100, UINT8)
     */
    uint8_t body[15];
    brcm_memcpy(body + 0U, peer_mac, 6U);
    brcm_put_le32(body + 6U, tx_kbps);
    brcm_put_le32(body + 10U, rx_kbps);
    body[14] = (uint8_t)link_quality;

    size_t pos = 0U;
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos,
                             BRCM_WDI_TLV_LINK_STATE_CHANGE_PARAMS, body, sizeof(body))) {
        return BRCM_ERR_NO_SPACE;
    }
    *out_len = pos;
    return BRCM_OK;
}

brcm_status_t brcm_wdi_build_link_state_change_ex(const uint8_t local_mac[6],
                                                  const uint8_t peer_mac[6],
                                                  uint32_t      tx_kbps,
                                                  uint32_t      rx_kbps,
                                                  uint32_t      link_quality,
                                                  uint32_t      channel,
                                                  uint32_t      band_id,
                                                  int32_t       rssi,
                                                  uint32_t      bandwidth_mhz,
                                                  uint8_t      *out_buf,
                                                  size_t        out_cap,
                                                  size_t       *out_len)
{
    if (local_mac == NULL || peer_mac == NULL || out_buf == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (link_quality > 100U) {
        link_quality = 100U;
    }

    size_t pos = 0U;
    uint8_t lsc_body[15];
    brcm_memcpy(lsc_body + 0U, peer_mac, 6U);
    brcm_put_le32(lsc_body + 6U, tx_kbps);
    brcm_put_le32(lsc_body + 10U, rx_kbps);
    lsc_body[14] = (uint8_t)link_quality;
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos,
                             BRCM_WDI_TLV_LINK_STATE_CHANGE_PARAMS, lsc_body, sizeof(lsc_body))) {
        return BRCM_ERR_NO_SPACE;
    }

    /*
     * Exact WDK 10.0.28000 (WDI 2.0.3+) mandatory WDI_TLV_LINK_INFO (0x0204, 40 bytes):
     *   [0..3]   UINT32 LinkID (0 for non-MLO STA)
     *   [4..9]   WDI_MAC_ADDRESS LocalLinkMACAddress
     *   [10..15] WDI_MAC_ADDRESS PeerLinkMACAddress
     *   [16..19] UINT32 ChannelNumber
     *   [20..23] UINT32 BandId
     *   [24..27] INT32  RSSI (dBm)
     *   [28..31] UINT32 Bandwidth (MHz)
     *   [32..35] UINT32 TxMCS
     *   [36..39] UINT32 RxMCS
     */
    uint32_t eff_band = (band_id != 0U) ? band_id : BRCM_WDI_BAND_ID_2400;
    uint32_t eff_ch   = channel;
    if (eff_ch == 0U) {
        if (eff_band == BRCM_WDI_BAND_ID_6000) {
            eff_ch = 5U; /* First 6 GHz UNII-5 PSC channel */
        } else if (eff_band == BRCM_WDI_BAND_ID_5000) {
            eff_ch = 36U;
        } else {
            eff_ch = 6U;
        }
    }
    uint32_t eff_bw = bandwidth_mhz;
    if (eff_bw == 0U) {
        if (eff_band == BRCM_WDI_BAND_ID_6000) {
            eff_bw = 160U;
        } else if (eff_band == BRCM_WDI_BAND_ID_5000) {
            eff_bw = 80U;
        } else {
            eff_bw = 20U;
        }
    }
    int32_t  eff_rssi = (rssi != 0) ? rssi : -55;

    uint8_t info_body[40];
    brcm_memzero(info_body, sizeof(info_body));
    brcm_put_le32(info_body + 0U, 0U);
    brcm_memcpy(info_body + 4U, local_mac, 6U);
    brcm_memcpy(info_body + 10U, peer_mac, 6U);
    brcm_put_le32(info_body + 16U, eff_ch);
    brcm_put_le32(info_body + 20U, eff_band);
    brcm_put_le32(info_body + 24U, (uint32_t)eff_rssi);
    brcm_put_le32(info_body + 28U, eff_bw);
    brcm_put_le32(info_body + 32U, 7U); /* TxMCS */
    brcm_put_le32(info_body + 36U, 7U); /* RxMCS */
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos,
                             BRCM_WDI_TLV_LINK_INFO, info_body, sizeof(info_body))) {
        return BRCM_ERR_NO_SPACE;
    }

    *out_len = pos;
    return BRCM_OK;
}

brcm_status_t brcm_wdi_build_disassociation(const uint8_t bssid[6],
                                            uint32_t      reason_code,
                                            bool          need_peer_cleanup,
                                            uint8_t      *out_buf,
                                            size_t        out_cap,
                                            size_t       *out_len)
{
    if (bssid == NULL || out_buf == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact Microsoft WDK WiFiCx wifihaltestdata.h disassociation indication:
     *   1. WDI_TLV_DISASSOC_IND_PARAMETERS (0x00BC, 10 bytes): BSSID(6) + Reason(4)
     *   2. WDI_TLV_NEED_PEER_CLEANUP (0x00B4, 1 byte): 0 or 1
     */
    uint8_t body[10];
    brcm_memcpy(body + 0U, bssid, 6U);
    brcm_put_le32(body + 6U, reason_code);

    uint8_t cleanup = need_peer_cleanup ? 1U : 0U;

    size_t pos = 0U;
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos,
                             BRCM_WDI_TLV_DISASSOC_IND_PARAMETERS, body, sizeof(body))) {
        return BRCM_ERR_NO_SPACE;
    }
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos,
                             BRCM_WDI_TLV_NEED_PEER_CLEANUP, &cleanup, 1U)) {
        return BRCM_ERR_NO_SPACE;
    }

    *out_len = pos;
    return BRCM_OK;
}

brcm_status_t brcm_wdi_build_radio_status(bool     hw_radio_on,
                                          bool     sw_radio_on,
                                          uint8_t *out_buf,
                                          size_t   out_cap,
                                          size_t  *out_len)
{
    if (out_buf == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* WDI_TLV_RADIO_STATE (0x00A1, 2 bytes): HardwareState(1) + SoftwareState(1) */
    uint8_t body[2];
    body[0] = hw_radio_on ? 1U : 0U;
    body[1] = sw_radio_on ? 1U : 0U;

    size_t pos = 0U;
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos,
                             BRCM_WDI_TLV_RADIO_STATE, body, sizeof(body))) {
        return BRCM_ERR_NO_SPACE;
    }
    *out_len = pos;
    return BRCM_OK;
}

/* ==========================================================================
 * Data Path: RX Buffer Post, TX Submit, TX/RX Completion Reaping
 * ========================================================================== */

static brcm_status_t brcm_ring_push_staged(brcm_msgbuf_t *mb,
                                           brcm_ring_id_t id,
                                           const uint8_t *item)
{
    if (mb == NULL || !mb->initialized || item == NULL ||
        (uint32_t)id >= BRCM_RING_COMMON_COUNT) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_ring_t *r = &mb->rings[id];
    if (!r->is_h2d || r->depth < 2U || r->w_ptr >= r->depth) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Refresh consumer r_ptr only when cached free space hits 0 */
    if (brcm_ring_free(r) == 0U) {
        uint16_t hw_r = brcm_ring_read_idx(mb, r->r_idx_off);
        if (hw_r >= r->depth) {
            return BRCM_ERR_HW_FAULT;
        }
        r->r_ptr = hw_r;
        if (brcm_ring_free(r) == 0U) {
            return BRCM_ERR_RING_FULL;
        }
    }

    uint8_t *slot = (uint8_t *)r->dma.vaddr + ((size_t)r->w_ptr * (size_t)r->item_size);
    brcm_memcpy(slot, item, r->item_size);
    r->w_ptr = (uint16_t)((r->w_ptr + 1U) % r->depth);
    return BRCM_OK;
}

static brcm_status_t brcm_ring_commit_wptr(brcm_msgbuf_t *mb,
                                           brcm_ring_id_t id,
                                           bool           ring_doorbell)
{
    if (mb == NULL || !mb->initialized || (uint32_t)id >= BRCM_RING_COMMON_COUNT) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_ring_t *r = &mb->rings[id];
    if (!r->is_h2d || r->depth < 2U || r->w_ptr >= r->depth) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_msgbuf_barrier(mb);
    brcm_ring_write_idx(mb, r->w_idx_off, r->w_ptr);
    brcm_msgbuf_barrier(mb);
    if (ring_doorbell) {
        return brcm_msgbuf_ring_doorbell(mb, 1U);
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_post_rx_buf_batch(brcm_msgbuf_t *mb,
                                            uint32_t       pktid,
                                            uint64_t       buf_iova,
                                            uint16_t       buf_len)
{
    if (mb == NULL || !mb->initialized || buf_iova == 0ULL || buf_len == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint8_t item[BRCM_RING_ITEM_H2D_RXPOST];
    brcm_memzero(item, sizeof(item));
    item[0] = (uint8_t)BRCM_MSGTYPE_RXBUF_POST;
    brcm_put_le32(item + 4U, pktid);
    brcm_put_le16(item + 10U, buf_len);
    brcm_put_le64(item + 24U, buf_iova);

    return brcm_ring_push_staged(mb, BRCM_RING_H2D_RXPOST, item);
}

brcm_status_t brcm_msgbuf_commit_rx_post(brcm_msgbuf_t *mb,
                                         bool           ring_doorbell)
{
    return brcm_ring_commit_wptr(mb, BRCM_RING_H2D_RXPOST, ring_doorbell);
}

brcm_status_t brcm_msgbuf_post_rx_buf_nobell(brcm_msgbuf_t *mb,
                                             uint32_t       pktid,
                                             uint64_t       buf_iova,
                                             uint16_t       buf_len)
{
    brcm_status_t st = brcm_msgbuf_post_rx_buf_batch(mb, pktid, buf_iova, buf_len);
    if (st != BRCM_OK) {
        return st;
    }
    return brcm_msgbuf_commit_rx_post(mb, false);
}

brcm_status_t brcm_msgbuf_post_rx_buf(brcm_msgbuf_t *mb,
                                      uint32_t       pktid,
                                      uint64_t       buf_iova,
                                      uint16_t       buf_len)
{
    brcm_status_t st = brcm_msgbuf_post_rx_buf_batch(mb, pktid, buf_iova, buf_len);
    if (st != BRCM_OK) {
        return st;
    }
    return brcm_msgbuf_commit_rx_post(mb, true);
}

brcm_status_t brcm_msgbuf_tx_submit_batch(brcm_msgbuf_t *mb,
                                          uint8_t        ifidx,
                                          uint32_t       pktid,
                                          uint16_t       flow_id,
                                          const uint8_t  eth_hdr[BRCM_MSGBUF_ETH_HDR_LEN],
                                          uint64_t       data_iova,
                                          uint16_t       data_len)
{
    if (mb == NULL || !mb->initialized || eth_hdr == NULL ||
        data_iova == 0ULL || data_len < BRCM_MSGBUF_ETH_HDR_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    /*
     * Exact upstream Linux struct msgbuf_tx_msghdr (48 bytes, brcmfmac/msgbuf.c):
     *   [0]      msgtype = 0x0F (MSGBUF_TYPE_TX_POST)
     *   [1]      ifidx
     *   [2]      flags = 0
     *   [3]      rsvd0 = 0
     *   [4..7]   request_id (pktid)
     *   [8..21]  txhdr[14] (inline 802.3 Ethernet header)
     *   [22]     flags = 0x01 (BRCMF_MSGBUF_PKT_FLAGS_FRAME_802_3)
     *   [23]     seg_cnt = 1
     *   [24..31] metadata_buf_addr = 0
     *   [32..39] data_buf_addr = data_iova + 14 (payload after inline Ethernet header)
     *   [40..41] metadata_buf_len = 0
     *   [42..43] data_len = data_len - 14
     *   [44..47] rsvd0 = 0
     */
    uint16_t payload_len = (uint16_t)(data_len - BRCM_MSGBUF_ETH_HDR_LEN);
    uint64_t payload_iova = data_iova + (uint64_t)BRCM_MSGBUF_ETH_HDR_LEN;
    uint8_t item[BRCM_RING_ITEM_H2D_TXPOST];
    brcm_memzero(item, sizeof(item));
    item[0]  = (uint8_t)BRCM_MSGTYPE_TX_POST;
    item[1]  = ifidx;
    brcm_put_le32(item + 4U, pktid);
    brcm_memcpy(item + 8U, eth_hdr, BRCM_MSGBUF_ETH_HDR_LEN);
    item[22] = 0x01U; /* FRAME_802_3 */
    item[23] = 1U;    /* seg_cnt = 1 */
    brcm_put_le64(item + 32U, payload_iova);
    brcm_put_le16(item + 42U, payload_len);

    if (flow_id >= BRCM_MSGBUF_FLOWRING_ID_BASE) {
        uint16_t slot = (uint16_t)(flow_id - BRCM_MSGBUF_FLOWRING_ID_BASE);
        if (slot < BRCM_MSGBUF_MAX_FLOWRINGS) {
            brcm_flowring_t *fr = &mb->flowrings[slot];
            if (fr->delete_pending) {
                return BRCM_ERR_NOT_READY;
            }
            if (fr->active && fr->flow_id == flow_id && fr->dma.vaddr != NULL && fr->depth >= 2U) {
                uint16_t next_w = (uint16_t)((fr->w_ptr + 1U) % fr->depth);
                if (next_w == fr->r_ptr) {
                    uint16_t hw_r = brcm_ring_read_idx(mb, fr->r_idx_off);
                    if (hw_r >= fr->depth) {
                        return BRCM_ERR_HW_FAULT;
                    }
                    fr->r_ptr = hw_r;
                    if (next_w == fr->r_ptr) {
                        return BRCM_ERR_RING_FULL;
                    }
                }
                uint8_t *dst = (uint8_t *)fr->dma.vaddr + ((size_t)fr->w_ptr * (size_t)fr->item_size);
                brcm_memcpy(dst, item, sizeof(item));
                fr->w_ptr = next_w;
                return BRCM_OK;
            }
        }
        if (mb->dev->erom_probed) {
            return BRCM_ERR_NOT_READY;
        }
    }

    return brcm_ring_push_staged(mb, BRCM_RING_H2D_TXPOST, item);
}

brcm_status_t brcm_msgbuf_commit_tx(brcm_msgbuf_t *mb,
                                    uint16_t       flow_id,
                                    bool           ring_doorbell)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_INVALID_ARG;
    }

    if (flow_id >= BRCM_MSGBUF_FLOWRING_ID_BASE) {
        uint16_t slot = (uint16_t)(flow_id - BRCM_MSGBUF_FLOWRING_ID_BASE);
        if (slot < BRCM_MSGBUF_MAX_FLOWRINGS) {
            brcm_flowring_t *fr = &mb->flowrings[slot];
            if (fr->active && fr->flow_id == flow_id && fr->dma.vaddr != NULL && fr->depth >= 2U) {
                brcm_msgbuf_barrier(mb);
                brcm_ring_write_idx(mb, fr->w_idx_off, fr->w_ptr);
                brcm_msgbuf_barrier(mb);
                if (ring_doorbell) {
                    return brcm_msgbuf_ring_doorbell(mb, 1U);
                }
                return BRCM_OK;
            }
        }
        if (mb->dev->erom_probed) {
            return BRCM_ERR_NOT_READY;
        }
    }

    return brcm_ring_commit_wptr(mb, BRCM_RING_H2D_TXPOST, ring_doorbell);
}

brcm_status_t brcm_msgbuf_tx_submit_nobell(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint32_t       pktid,
                                           uint16_t       flow_id,
                                           const uint8_t  eth_hdr[BRCM_MSGBUF_ETH_HDR_LEN],
                                           uint64_t       data_iova,
                                           uint16_t       data_len)
{
    brcm_status_t st = brcm_msgbuf_tx_submit_batch(mb, ifidx, pktid, flow_id,
                                                   eth_hdr, data_iova, data_len);
    if (st != BRCM_OK) {
        return st;
    }
    return brcm_msgbuf_commit_tx(mb, flow_id, false);
}

brcm_status_t brcm_msgbuf_tx_submit(brcm_msgbuf_t *mb,
                                    uint8_t        ifidx,
                                    uint32_t       pktid,
                                    uint16_t       flow_id,
                                    const uint8_t  eth_hdr[BRCM_MSGBUF_ETH_HDR_LEN],
                                    uint64_t       data_iova,
                                    uint16_t       data_len)
{
    brcm_status_t st = brcm_msgbuf_tx_submit_batch(mb, ifidx, pktid, flow_id,
                                                   eth_hdr, data_iova, data_len);
    if (st != BRCM_OK) {
        return st;
    }
    return brcm_msgbuf_commit_tx(mb, flow_id, true);
}

brcm_status_t brcm_msgbuf_tx_reap(brcm_msgbuf_t        *mb,
                                  brcm_tx_completion_t *out_cmplt)
{
    if (mb == NULL || !mb->initialized || out_cmplt == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint8_t item[BRCM_RING_ITEM_D2H_TX_CMPLT];
    brcm_status_t st = brcm_ring_pop(mb, BRCM_RING_D2H_TX_COMPLETE, item);
    if (st != BRCM_OK) {
        return st;
    }
    if (item[0] != (uint8_t)BRCM_MSGTYPE_TX_STATUS) {
        return BRCM_ERR_BAD_FORMAT;
    }

    out_cmplt->ifidx   = item[1];
    out_cmplt->pktid   = brcm_get_le32(item + 4U);
    out_cmplt->status  = brcm_get_le16(item + 8U);
    out_cmplt->flow_id = brcm_get_le16(item + 10U);
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_tx_reap_batch(brcm_msgbuf_t        *mb,
                                        brcm_tx_completion_t *out_cmplts,
                                        uint32_t              max_count,
                                        uint32_t             *out_count)
{
    if (out_count != NULL) {
        *out_count = 0U;
    }
    if (mb == NULL || !mb->initialized || out_cmplts == NULL || max_count == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_ring_t *r = &mb->rings[BRCM_RING_D2H_TX_COMPLETE];
    if (r->is_h2d || r->depth < 2U || r->r_ptr >= r->depth) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint16_t hw_w = brcm_ring_read_idx(mb, r->w_idx_off);
    if (hw_w >= r->depth) {
        return BRCM_ERR_HW_FAULT;
    }
    r->w_ptr = hw_w;

    uint16_t avail = brcm_ring_used(r);
    if (avail == 0U) {
        return BRCM_ERR_RING_EMPTY;
    }

    /* Single read barrier before consuming the entire completion burst */
    brcm_msgbuf_barrier(mb);

    uint32_t count = 0U;
    uint32_t popped = 0U;
    while (popped < (uint32_t)avail && count < max_count) {
        const uint8_t *slot = (const uint8_t *)r->dma.vaddr +
                              ((size_t)r->r_ptr * (size_t)r->item_size);
        r->r_ptr = (uint16_t)((r->r_ptr + 1U) % r->depth);
        popped++;
        if (slot[0] == (uint8_t)BRCM_MSGTYPE_TX_STATUS) {
            out_cmplts[count].ifidx   = slot[1];
            out_cmplts[count].pktid   = brcm_get_le32(slot + 4U);
            out_cmplts[count].status  = brcm_get_le16(slot + 8U);
            out_cmplts[count].flow_id = brcm_get_le16(slot + 10U);
            count++;
        }
    }

    /* Single r_ptr publish + barrier for the entire batch */
    brcm_ring_write_idx(mb, r->r_idx_off, r->r_ptr);
    brcm_msgbuf_barrier(mb);

    if (out_count != NULL) {
        *out_count = count;
    }
    return (count > 0U) ? BRCM_OK : BRCM_ERR_BAD_FORMAT;
}

brcm_status_t brcm_msgbuf_rx_reap(brcm_msgbuf_t        *mb,
                                  brcm_rx_completion_t *out_cmplt)
{
    if (mb == NULL || !mb->initialized || out_cmplt == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Exact Linux struct msgbuf_rx_complete (32B pre-v7, 40B v7+):
     *   [0..7]   msg (msgtype=0x12, ifidx, flags, rsvd, request_id/pktid)
     *   [8..11]  compl_hdr (status, flow_ring_id)
     *   [12..13] metadata_len
     *   [14..15] data_len
     *   [16..17] data_offset
     *   [18..19] flags
     */
    uint8_t item[BRCM_RING_ITEM_D2H_RX_CMPLT];
    brcm_memzero(item, sizeof(item));
    brcm_status_t st = brcm_ring_pop(mb, BRCM_RING_D2H_RX_COMPLETE, item);
    if (st != BRCM_OK) {
        return st;
    }
    if (item[0] != (uint8_t)BRCM_MSGTYPE_RX_CMPLT) {
        return BRCM_ERR_BAD_FORMAT;
    }

    uint16_t data_off = brcm_get_le16(item + 16U);
    if (data_off == 0U && mb->shared.rx_dataoffset != 0U) {
        data_off = mb->shared.rx_dataoffset;
    }

    out_cmplt->ifidx       = item[1];
    out_cmplt->pktid       = brcm_get_le32(item + 4U);
    out_cmplt->data_len    = brcm_get_le16(item + 14U);
    out_cmplt->data_offset = data_off;
    out_cmplt->flags       = brcm_get_le16(item + 18U);
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_rx_reap_batch(brcm_msgbuf_t        *mb,
                                        brcm_rx_completion_t *out_cmplts,
                                        uint32_t              max_count,
                                        uint32_t             *out_count)
{
    if (out_count != NULL) {
        *out_count = 0U;
    }
    if (mb == NULL || !mb->initialized || out_cmplts == NULL || max_count == 0U) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_ring_t *r = &mb->rings[BRCM_RING_D2H_RX_COMPLETE];
    if (r->is_h2d || r->depth < 2U || r->r_ptr >= r->depth) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint16_t hw_w = brcm_ring_read_idx(mb, r->w_idx_off);
    if (hw_w >= r->depth) {
        return BRCM_ERR_HW_FAULT;
    }
    r->w_ptr = hw_w;

    uint16_t avail = brcm_ring_used(r);
    if (avail == 0U) {
        return BRCM_ERR_RING_EMPTY;
    }

    /* Single read barrier before consuming the entire RX completion burst */
    brcm_msgbuf_barrier(mb);

    uint32_t count = 0U;
    uint32_t popped = 0U;
    while (popped < (uint32_t)avail && count < max_count) {
        const uint8_t *slot = (const uint8_t *)r->dma.vaddr +
                              ((size_t)r->r_ptr * (size_t)r->item_size);
        r->r_ptr = (uint16_t)((r->r_ptr + 1U) % r->depth);
        popped++;
        if (slot[0] == (uint8_t)BRCM_MSGTYPE_RX_CMPLT) {
            uint16_t data_off = brcm_get_le16(slot + 16U);
            if (data_off == 0U && mb->shared.rx_dataoffset != 0U) {
                data_off = mb->shared.rx_dataoffset;
            }
            out_cmplts[count].ifidx       = slot[1];
            out_cmplts[count].pktid       = brcm_get_le32(slot + 4U);
            out_cmplts[count].data_len    = brcm_get_le16(slot + 14U);
            out_cmplts[count].data_offset = data_off;
            out_cmplts[count].flags       = brcm_get_le16(slot + 18U);
            count++;
        }
    }

    /* Single r_ptr publish + barrier for the entire batch */
    brcm_ring_write_idx(mb, r->r_idx_off, r->r_ptr);
    brcm_msgbuf_barrier(mb);

    if (out_count != NULL) {
        *out_count = count;
    }
    return (count > 0U) ? BRCM_OK : BRCM_ERR_BAD_FORMAT;
}

bool brcm_msgbuf_ring_has_unread(const brcm_msgbuf_t *mb,
                                 brcm_ring_id_t       id)
{
    if (mb == NULL || !mb->initialized || (uint32_t)id >= BRCM_RING_COMMON_COUNT) {
        return false;
    }
    const brcm_ring_t *r = &mb->rings[id];
    if (r->is_h2d || r->depth < 2U || r->r_ptr >= r->depth) {
        return false;
    }
    uint16_t hw_w = brcm_ring_read_idx(mb, r->w_idx_off);
    return (hw_w < r->depth && hw_w != r->r_ptr);
}

/* ==========================================================================
 * Freestanding 802.3 Ethernet <-> 802.11 Data + LLC/SNAP Framing
 * ========================================================================== */

brcm_status_t brcm_msgbuf_plan_tx_frame(const uint8_t        *prefix,
                                        size_t                prefix_len,
                                        size_t                frame_len,
                                        brcm_tx_frame_plan_t *out_plan)
{
    if (prefix == NULL || out_plan == NULL || frame_len < BRCM_MSGBUF_ETH_HDR_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t required_prefix = (frame_len < BRCM_MSGBUF_TX_PREFIX_LEN)
                                 ? frame_len
                                 : BRCM_MSGBUF_TX_PREFIX_LEN;
    if (prefix_len < required_prefix) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_memzero(out_plan, sizeof(*out_plan));
    brcm_memcpy(out_plan->ethernet_header, prefix, BRCM_MSGBUF_ETH_HDR_LEN);
    out_plan->payload_offset  = BRCM_MSGBUF_ETH_HDR_LEN;
    out_plan->ethernet_length = frame_len;
    out_plan->kind            = BRCM_TX_FRAME_ETHERNET;

    if (frame_len < BRCM_MSGBUF_DOT11_HDR_LEN) {
        return BRCM_OK;
    }

    /* IEEE 802.11 Data frame: protocol version == 0 (bits 1:0) and type == 2 (bits 3:2 == 0x08).
     * Any other leading byte is treated as an Ethernet-II passthrough frame. */
    if ((prefix[0] & 0x03U) != 0U || (prefix[0] & 0x0CU) != 0x08U) {
        return BRCM_OK;
    }

    out_plan->frame_control = brcm_get_le16(prefix);
    bool to_ds   = ((prefix[1] & 0x01U) != 0U);
    bool from_ds = ((prefix[1] & 0x02U) != 0U);
    bool qos     = ((prefix[0] & 0x80U) != 0U); /* subtype & 0x08 */
    bool order   = ((prefix[1] & 0x80U) != 0U); /* HTC / Order */

    size_t hdr_len = BRCM_MSGBUF_DOT11_HDR_LEN;
    if (to_ds && from_ds) {
        hdr_len += 6U; /* Address 4 (WDS) */
    }
    if (qos) {
        hdr_len += 2U; /* QoS Control */
    }
    if (order) {
        hdr_len += 4U; /* HT Control (Order=1) */
    }

    if (frame_len < (hdr_len + BRCM_MSGBUF_LLC_SNAP_LEN) ||
        prefix_len < (hdr_len + BRCM_MSGBUF_LLC_SNAP_LEN)) {
        out_plan->kind = BRCM_TX_FRAME_INVALID_NATIVE_WIFI;
        return BRCM_OK;
    }

    /* Accept RFC 1042 (AA AA 03 00 00 00) and IEEE 802.1H bridge-tunnel (AA AA 03 00 00 F8) */
    const uint8_t *llc = prefix + hdr_len;
    bool llc_ok = (llc[0] == 0xAAU && llc[1] == 0xAAU && llc[2] == 0x03U &&
                   llc[3] == 0x00U && llc[4] == 0x00U &&
                   (llc[5] == 0x00U || llc[5] == 0xF8U));
    if (!llc_ok) {
        out_plan->kind = BRCM_TX_FRAME_INVALID_NATIVE_WIFI;
        return BRCM_OK;
    }

    if (to_ds && !from_ds) {
        /* STA -> AP: A1=BSSID, A2=SA, A3=DA */
        brcm_memcpy(out_plan->ethernet_header + 0U, prefix + 16U, 6U);
        brcm_memcpy(out_plan->ethernet_header + 6U, prefix + 10U, 6U);
    } else if (!to_ds && from_ds) {
        /* AP -> STA: A1=DA, A2=BSSID, A3=SA */
        brcm_memcpy(out_plan->ethernet_header + 0U, prefix + 4U, 6U);
        brcm_memcpy(out_plan->ethernet_header + 6U, prefix + 16U, 6U);
    } else if (to_ds && from_ds) {
        /* WDS 4-address: A1=RA, A2=TA, A3=DA, A4=SA */
        brcm_memcpy(out_plan->ethernet_header + 0U, prefix + 16U, 6U);
        brcm_memcpy(out_plan->ethernet_header + 6U, prefix + 24U, 6U);
    } else {
        /* IBSS / Direct: A1=DA, A2=SA, A3=BSSID */
        brcm_memcpy(out_plan->ethernet_header + 0U, prefix + 4U, 6U);
        brcm_memcpy(out_plan->ethernet_header + 6U, prefix + 10U, 6U);
    }

    out_plan->ethernet_header[12] = llc[6];
    out_plan->ethernet_header[13] = llc[7];
    out_plan->payload_offset      = hdr_len + BRCM_MSGBUF_LLC_SNAP_LEN;
    out_plan->ethernet_length     = BRCM_MSGBUF_ETH_HDR_LEN + (frame_len - out_plan->payload_offset);
    out_plan->kind                = BRCM_TX_FRAME_NATIVE_WIFI;
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_eth_to_dot11_rx(const uint8_t *eth_frame,
                                          size_t         eth_len,
                                          const uint8_t *bssid_opt,
                                          uint16_t       seq_num,
                                          uint8_t       *out_dot11,
                                          size_t         out_cap,
                                          size_t        *out_len)
{
    if (out_len != NULL) {
        *out_len = 0U;
    }
    if (eth_frame == NULL || out_dot11 == NULL || out_len == NULL ||
        eth_len < BRCM_MSGBUF_ETH_HDR_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t payload_len = eth_len - BRCM_MSGBUF_ETH_HDR_LEN;
    const size_t dot11_hdr_total = BRCM_MSGBUF_DOT11_HDR_LEN + BRCM_MSGBUF_LLC_SNAP_LEN;
    if (payload_len > (SIZE_MAX - dot11_hdr_total)) {
        return BRCM_ERR_INVALID_ARG;
    }
    size_t native_len = dot11_hdr_total + payload_len;
    if (native_len > out_cap) {
        return BRCM_ERR_NO_SPACE;
    }

    bool have_bssid = false;
    if (bssid_opt != NULL) {
        for (size_t i = 0U; i < 6U; i++) {
            if (bssid_opt[i] != 0U) {
                have_bssid = true;
                break;
            }
        }
    }

    /* From-DS 802.11 Data frame (AP -> STA): FC = 0x0208 (ver=0, type=Data, FromDS=1)
     *   A1 (+4)  = DA (eth[0..5])
     *   A2 (+10) = BSSID / TA (bssid_opt if non-zero, else SA fallback)
     *   A3 (+16) = SA (eth[6..11])
     *   SeqCtrl (+22) = (seq_num & 0x0FFF) << 4 */
    brcm_put_le16(out_dot11 + 0U, 0x0208U);
    brcm_put_le16(out_dot11 + 2U, 0x0000U);
    brcm_memcpy(out_dot11 + 4U, eth_frame + 0U, 6U);
    brcm_memcpy(out_dot11 + 10U, have_bssid ? bssid_opt : (eth_frame + 6U), 6U);
    brcm_memcpy(out_dot11 + 16U, eth_frame + 6U, 6U);
    brcm_put_le16(out_dot11 + 22U, (uint16_t)((seq_num & 0x0FFFU) << 4));

    /* RFC 1042 LLC/SNAP header + 2-byte big-endian EtherType */
    uint8_t *llc = out_dot11 + BRCM_MSGBUF_DOT11_HDR_LEN;
    llc[0] = 0xAAU;
    llc[1] = 0xAAU;
    llc[2] = 0x03U;
    llc[3] = 0x00U;
    llc[4] = 0x00U;
    llc[5] = 0x00U;
    llc[6] = eth_frame[12];
    llc[7] = eth_frame[13];

    if (payload_len > 0U) {
        brcm_memcpy(out_dot11 + dot11_hdr_total,
                    eth_frame + BRCM_MSGBUF_ETH_HDR_LEN,
                    payload_len);
    }

    *out_len = native_len;
    return BRCM_OK;
}

brcm_status_t brcm_eth_to_dot11(const uint8_t *eth_frame,
                                size_t         eth_len,
                                const uint8_t  bssid[6],
                                uint16_t       seq_num,
                                uint8_t       *out_dot11,
                                size_t         out_cap,
                                size_t        *out_len)
{
    if (eth_frame == NULL || bssid == NULL || out_dot11 == NULL || out_len == NULL ||
        eth_len < BRCM_MSGBUF_ETH_HDR_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    size_t payload_len = eth_len - BRCM_MSGBUF_ETH_HDR_LEN;
    if (payload_len > (SIZE_MAX - (BRCM_MSGBUF_DOT11_HDR_LEN + BRCM_MSGBUF_LLC_SNAP_LEN))) {
        return BRCM_ERR_INVALID_ARG;
    }
    size_t total_len   = BRCM_MSGBUF_DOT11_HDR_LEN + BRCM_MSGBUF_LLC_SNAP_LEN + payload_len;
    if (total_len > out_cap) {
        return BRCM_ERR_NO_SPACE;
    }

    /* 802.11 Data frame, ToDS=1 (STA -> AP): FC = 0x0108 (type=Data, ToDS) */
    brcm_put_le16(out_dot11 + 0U, 0x0108U);
    brcm_put_le16(out_dot11 + 2U, 0x0000U);              /* Duration */
    brcm_memcpy(out_dot11 + 4U, bssid, 6U);              /* Addr1: BSSID */
    brcm_memcpy(out_dot11 + 10U, eth_frame + 6U, 6U);    /* Addr2: SA */
    brcm_memcpy(out_dot11 + 16U, eth_frame + 0U, 6U);    /* Addr3: DA */
    brcm_put_le16(out_dot11 + 22U, (uint16_t)((seq_num & 0x0FFFU) << 4));

    /* RFC 1042 LLC/SNAP header + big-endian EtherType */
    uint8_t *llc = out_dot11 + BRCM_MSGBUF_DOT11_HDR_LEN;
    llc[0] = 0xAAU;
    llc[1] = 0xAAU;
    llc[2] = 0x03U;
    llc[3] = 0x00U;
    llc[4] = 0x00U;
    llc[5] = 0x00U;
    llc[6] = eth_frame[12];
    llc[7] = eth_frame[13];

    if (payload_len > 0U) {
        brcm_memcpy(llc + BRCM_MSGBUF_LLC_SNAP_LEN,
                    eth_frame + BRCM_MSGBUF_ETH_HDR_LEN,
                    payload_len);
    }

    *out_len = total_len;
    return BRCM_OK;
}

brcm_status_t brcm_dot11_to_eth(const uint8_t *dot11_frame,
                                size_t         dot11_len,
                                uint8_t       *out_eth,
                                size_t         out_cap,
                                size_t        *out_len)
{
    if (dot11_frame == NULL || out_eth == NULL || out_len == NULL ||
        dot11_len < (BRCM_MSGBUF_DOT11_HDR_LEN + BRCM_MSGBUF_LLC_SNAP_LEN)) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint16_t fc = brcm_get_le16(dot11_frame);
    if (((fc >> 2) & 0x03U) != 0x02U) {
        return BRCM_ERR_BAD_FORMAT; /* Not a Data frame */
    }

    const uint8_t *llc = dot11_frame + BRCM_MSGBUF_DOT11_HDR_LEN;
    if (llc[0] != 0xAAU || llc[1] != 0xAAU || llc[2] != 0x03U) {
        return BRCM_ERR_BAD_FORMAT; /* Not LLC/SNAP */
    }

    size_t payload_len = dot11_len - (BRCM_MSGBUF_DOT11_HDR_LEN + BRCM_MSGBUF_LLC_SNAP_LEN);
    size_t total_len   = BRCM_MSGBUF_ETH_HDR_LEN + payload_len;
    if (total_len > out_cap) {
        return BRCM_ERR_NO_SPACE;
    }

    bool to_ds   = (fc & 0x0100U) != 0U;
    bool from_ds = (fc & 0x0200U) != 0U;
    if (to_ds && from_ds) {
        return BRCM_ERR_UNSUPPORTED; /* 4-address WDS frames require 30-byte header */
    }

    const uint8_t *da = NULL;
    const uint8_t *sa = NULL;
    if (to_ds && !from_ds) {
        /* STA -> AP: Addr3=DA, Addr2=SA */
        da = dot11_frame + 16U;
        sa = dot11_frame + 10U;
    } else if (!to_ds && from_ds) {
        /* AP -> STA: Addr1=DA, Addr3=SA */
        da = dot11_frame + 4U;
        sa = dot11_frame + 16U;
    } else {
        /* IBSS: Addr1=DA, Addr2=SA */
        da = dot11_frame + 4U;
        sa = dot11_frame + 10U;
    }

    brcm_memcpy(out_eth + 0U, da, 6U);
    brcm_memcpy(out_eth + 6U, sa, 6U);
    out_eth[12] = llc[6];
    out_eth[13] = llc[7];

    if (payload_len > 0U) {
        brcm_memcpy(out_eth + BRCM_MSGBUF_ETH_HDR_LEN,
                    llc + BRCM_MSGBUF_LLC_SNAP_LEN,
                    payload_len);
    }

    *out_len = total_len;
    return BRCM_OK;
}

/* ==========================================================================
 * EAPOL (0x888E) Key-Info Inspection & Pre-Association RX Deferral Queue
 * ========================================================================== */

bool brcm_eapol_parse_eth_key_info(const uint8_t *eth_frame,
                                   size_t         eth_len,
                                   uint16_t      *out_key_info)
{
    if (out_key_info != NULL) {
        *out_key_info = 0U;
    }
    if (eth_frame == NULL || eth_len < BRCM_MSGBUF_ETH_HDR_LEN) {
        return false;
    }
    if (brcm_get_be16(eth_frame + 12U) != BRCM_ETHERTYPE_EAPOL) {
        return false;
    }
    /* Ethernet(14) + EAPOL hdr(4: ver, type, len[2]) + KeyDesc(1: type) + KeyInfo(2 BE) = 21B */
    if (out_key_info != NULL && eth_len >= 21U && eth_frame[15U] == 0x03U) {
        *out_key_info = brcm_get_be16(eth_frame + 19U);
    }
    return true;
}

void brcm_eapol_rx_queue_init(brcm_eapol_rx_queue_t *q)
{
    if (q == NULL) {
        return;
    }
    brcm_memzero(q, sizeof(*q));
}

void brcm_eapol_rx_queue_clear(brcm_eapol_rx_queue_t *q)
{
    if (q == NULL) {
        return;
    }
    q->head  = 0U;
    q->tail  = 0U;
    q->count = 0U;
}

bool brcm_eapol_rx_queue_push(brcm_eapol_rx_queue_t *q,
                              const uint8_t         *eth_frame,
                              size_t                 eth_len)
{
    if (q == NULL || eth_frame == NULL || eth_len < BRCM_MSGBUF_ETH_HDR_LEN ||
        eth_len > BRCM_EAPOL_RX_MAX_FRAME) {
        if (q != NULL) {
            q->dropped_overflow++;
        }
        return false;
    }
    if (q->count >= BRCM_EAPOL_RX_QUEUE_SLOTS) {
        q->dropped_overflow++;
        return false;
    }
    brcm_eapol_rx_slot_t *slot = &q->slots[q->tail];
    slot->len = (uint16_t)eth_len;
    brcm_memcpy(slot->data, eth_frame, eth_len);
    q->tail = (q->tail + 1U) % BRCM_EAPOL_RX_QUEUE_SLOTS;
    q->count++;
    q->buffered_total++;
    return true;
}

bool brcm_eapol_rx_queue_pop(brcm_eapol_rx_queue_t *q,
                             uint8_t               *out_buf,
                             size_t                 out_cap,
                             size_t                *out_len)
{
    if (out_len != NULL) {
        *out_len = 0U;
    }
    if (q == NULL || out_buf == NULL || out_len == NULL || q->count == 0U) {
        return false;
    }
    const brcm_eapol_rx_slot_t *slot = &q->slots[q->head];
    if ((size_t)slot->len > out_cap) {
        return false;
    }
    brcm_memcpy(out_buf, slot->data, slot->len);
    *out_len = (size_t)slot->len;
    q->head  = (q->head + 1U) % BRCM_EAPOL_RX_QUEUE_SLOTS;
    q->count--;
    return true;
}

/* ==========================================================================
 * Milestone M7: 6 GHz Chanspecs, WPA3-SAE Commit/Confirm, Roaming,
 *               SoftAP, Wi-Fi Direct (P2P), PNO, WoWLAN & S0ix Retention
 * ========================================================================== */

uint16_t brcm_chanspec_encode(uint32_t wdi_band_id, uint8_t channel, uint32_t bw_mhz)
{
    if (channel == 0U) {
        return 0U;
    }

    uint16_t band_bits = BRCM_CHSPEC_BAND_2G;
    if (wdi_band_id == BRCM_WDI_BAND_ID_6000) {
        if (channel > 233U) {
            return 0U;
        }
        band_bits = BRCM_CHSPEC_BAND_6G;
    } else if (wdi_band_id == BRCM_WDI_BAND_ID_5000) {
        band_bits = BRCM_CHSPEC_BAND_5G;
    } else if (wdi_band_id == BRCM_WDI_BAND_ID_2400) {
        if (channel > 14U) {
            return 0U;
        }
        band_bits = BRCM_CHSPEC_BAND_2G;
    } else {
        band_bits = (channel <= 14U) ? BRCM_CHSPEC_BAND_2G : BRCM_CHSPEC_BAND_5G;
    }

    uint16_t bw_bits = BRCM_CHSPEC_BW_20;
    if (bw_mhz >= 160U && band_bits != BRCM_CHSPEC_BAND_2G) {
        bw_bits = BRCM_CHSPEC_BW_160;
    } else if (bw_mhz >= 80U && band_bits != BRCM_CHSPEC_BAND_2G) {
        bw_bits = BRCM_CHSPEC_BW_80;
    } else if (bw_mhz >= 40U) {
        bw_bits = BRCM_CHSPEC_BW_40;
    }

    return (uint16_t)(band_bits | bw_bits | (uint16_t)channel);
}

uint32_t brcm_band_to_wdi_band(uint8_t band)
{
    return brcm_band_to_wdi_band_id(band);
}

uint32_t brcm_chanspec_to_wdi_band(uint16_t chanspec)
{
    return brcm_band_to_wdi_band_id(brcm_chanspec_to_band(chanspec));
}

/* --------------------------------------------------------------------------
 * WPA3-SAE Commit/Confirm, External Auth & Mgmt TX
 * -------------------------------------------------------------------------- */

brcm_status_t brcm_msgbuf_parse_ext_auth_req(const brcm_wl_event_t *evt,
                                             brcm_ext_auth_req_t   *out_req)
{
    if (evt == NULL || out_req == NULL || evt->event_type != BRCM_EV_EXT_AUTH_REQ) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_req, sizeof(*out_req));

    /* Broadcom wl_ext_auth_req_t payload:
     *   [0..1]   version (LE16)
     *   [2..3]   length (LE16)
     *   [4..5]   action (LE16: 0=start, 1=abort)
     *   [6..11]  bssid (6B)
     *   [12..15] ssid_len (LE32)
     *   [16..47] ssid (32B)
     *   [48..51] akm (LE32)
     *   [52..67] pmkid (16B, optional)
     */
    if (evt->payload == NULL || evt->payload_len < 12U) {
        brcm_memcpy(out_req->bssid, evt->addr, 6U);
        out_req->action = 0U;
        return BRCM_OK;
    }

    out_req->version = brcm_get_le16(evt->payload + 0U);
    out_req->action  = brcm_get_le16(evt->payload + 4U);
    brcm_memcpy(out_req->bssid, evt->payload + 6U, 6U);

    if (evt->payload_len >= 48U) {
        uint32_t slen = brcm_get_le32(evt->payload + 12U);
        if (slen > BRCM_MSGBUF_MAX_SSID_LEN) {
            slen = BRCM_MSGBUF_MAX_SSID_LEN;
        }
        out_req->ssid_len = (uint8_t)slen;
        if (slen > 0U) {
            brcm_memcpy(out_req->ssid, evt->payload + 16U, slen);
        }
    }
    if (evt->payload_len >= 52U) {
        out_req->akm = brcm_get_le32(evt->payload + 48U);
    }
    if (evt->payload_len >= 68U) {
        bool nz = false;
        for (size_t i = 0U; i < 16U; i++) {
            if (evt->payload[52U + i] != 0U) {
                nz = true;
                break;
            }
        }
        if (nz) {
            brcm_memcpy(out_req->pmkid, evt->payload + 52U, 16U);
            out_req->has_pmkid = true;
        }
    }
    return BRCM_OK;
}

static size_t brcm_sae_group_scalar_len(uint16_t group_id)
{
    switch (group_id) {
    case 19U: return 32U; /* NIST P-256 */
    case 20U: return 48U; /* NIST P-384 */
    case 21U: return 64U; /* NIST P-521 (66B clamped to max) */
    default:  return 32U;
    }
}

brcm_status_t brcm_msgbuf_parse_sae_auth_frame(const uint8_t         *frame,
                                               size_t                 frame_len,
                                               brcm_sae_auth_frame_t *out_sae)
{
    if (frame == NULL || frame_len < 6U || out_sae == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_sae, sizeof(*out_sae));

    /* Accept either raw auth body [alg(2), seq(2), status(2), ...] or full 802.11 mgmt frame
     * starting with FC=0x00B0 (24-byte MAC header + auth body). */
    size_t off = 0U;
    if (frame_len >= 30U && frame[0] == 0xB0U && (frame[1] & 0x0FU) == 0x00U) {
        off = 24U;
    }
    if (frame_len - off < 6U) {
        return BRCM_ERR_BAD_FORMAT;
    }

    out_sae->auth_alg    = brcm_get_le16(frame + off + 0U);
    out_sae->auth_seq    = brcm_get_le16(frame + off + 2U);
    out_sae->status_code = brcm_get_le16(frame + off + 4U);
    off += 6U;

    if (out_sae->auth_alg != 3U) {
        return BRCM_ERR_BAD_FORMAT;
    }

    size_t rem = frame_len - off;
    if (out_sae->auth_seq == 1U) {
        /* SAE Commit: group_id(2) + [anti-clogging token (if status==76)] + scalar + element */
        if (rem < 2U) {
            return BRCM_ERR_BAD_FORMAT;
        }
        out_sae->group_id = brcm_get_le16(frame + off);
        off += 2U;
        rem -= 2U;

        if (out_sae->status_code == 76U) {
            /* Anti-clogging token required: remaining bytes are the token */
            size_t tlen = (rem > BRCM_SAE_MAX_TOKEN_BYTES) ? BRCM_SAE_MAX_TOKEN_BYTES : rem;
            if (tlen > 0U) {
                brcm_memcpy(out_sae->token, frame + off, tlen);
                out_sae->token_len = (uint16_t)tlen;
            }
            return BRCM_OK;
        }

        size_t slen = brcm_sae_group_scalar_len(out_sae->group_id);
        size_t elen = slen * 2U;
        if (rem >= slen + elen && slen <= BRCM_SAE_MAX_SCALAR_BYTES &&
            elen <= BRCM_SAE_MAX_ELEMENT_BYTES) {
            /* If extra bytes precede scalar+element, treat leading bytes as token */
            size_t tok = rem - (slen + elen);
            if (tok > 0U && tok <= BRCM_SAE_MAX_TOKEN_BYTES) {
                brcm_memcpy(out_sae->token, frame + off, tok);
                out_sae->token_len = (uint16_t)tok;
                off += tok;
            }
            brcm_memcpy(out_sae->scalar, frame + off, slen);
            out_sae->scalar_len = (uint16_t)slen;
            off += slen;
            brcm_memcpy(out_sae->element, frame + off, elen);
            out_sae->element_len = (uint16_t)elen;
        }
        return BRCM_OK;
    }

    if (out_sae->auth_seq == 2U) {
        /* SAE Confirm: send_confirm(2) + confirm(32..64) */
        if (rem < 2U) {
            return BRCM_ERR_BAD_FORMAT;
        }
        out_sae->send_confirm = brcm_get_le16(frame + off);
        off += 2U;
        rem -= 2U;
        size_t clen = (rem > BRCM_SAE_MAX_CONFIRM_BYTES) ? BRCM_SAE_MAX_CONFIRM_BYTES : rem;
        if (clen > 0U) {
            brcm_memcpy(out_sae->confirm, frame + off, clen);
            out_sae->confirm_len = (uint16_t)clen;
        }
        return BRCM_OK;
    }

    return BRCM_ERR_BAD_FORMAT;
}

static void brcm_wdi_parse_sae_tlvs(const uint8_t         *buf,
                                    size_t                 len,
                                    brcm_wdi_sae_params_t *out_p,
                                    int                    depth)
{
    if (depth > 3) {
        return;
    }
    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;

    while (brcm_wdi_next_tlv(buf, len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_SAE_COMMIT_PARAMS || t == BRCM_WDI_TLV_SAE_CONFIRM_PARAMS) {
            if (t == BRCM_WDI_TLV_SAE_CONFIRM_PARAMS && out_p->request_type == 0U) {
                out_p->request_type = BRCM_WDI_SAE_REQ_CONFIRM;
            }
            brcm_wdi_parse_sae_tlvs(v, l, out_p, depth + 1);
        } else if (t == BRCM_WDI_TLV_BSSID && l >= 6U) {
            brcm_memcpy(out_p->bssid, v, 6U);
            out_p->has_bssid = true;
        } else if (t == BRCM_WDI_TLV_SAE_REQUEST_TYPE && l >= 4U) {
            out_p->request_type = brcm_get_le32(v);
        } else if (t == BRCM_WDI_TLV_SAE_STATUS && l >= 4U) {
            out_p->status_code = brcm_get_le32(v);
        } else if (t == BRCM_WDI_TLV_SAE_FINITE_CYCLIC_GROUP && l >= 2U) {
            out_p->group_id = brcm_get_le16(v);
        } else if (t == BRCM_WDI_TLV_SAE_SCALAR && l > 0U && l <= BRCM_SAE_MAX_SCALAR_BYTES) {
            brcm_memcpy(out_p->scalar, v, l);
            out_p->scalar_len = l;
        } else if (t == BRCM_WDI_TLV_SAE_ELEMENT && l > 0U && l <= BRCM_SAE_MAX_ELEMENT_BYTES) {
            brcm_memcpy(out_p->element, v, l);
            out_p->element_len = l;
        } else if (t == BRCM_WDI_TLV_SAE_ANTI_CLOGGING_TOKEN && l > 0U && l <= BRCM_SAE_MAX_TOKEN_BYTES) {
            brcm_memcpy(out_p->token, v, l);
            out_p->token_len = l;
        } else if (t == BRCM_WDI_TLV_SAE_SEND_CONFIRM && l >= 2U) {
            out_p->send_confirm = brcm_get_le16(v);
        } else if (t == BRCM_WDI_TLV_SAE_CONFIRM && l > 0U && l <= BRCM_SAE_MAX_CONFIRM_BYTES) {
            brcm_memcpy(out_p->confirm, v, l);
            out_p->confirm_len = l;
        }
    }
}

brcm_status_t brcm_wdi_parse_sae_auth_params(const uint8_t         *tlv_buf,
                                             size_t                 tlv_len,
                                             brcm_wdi_sae_params_t *out_params)
{
    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE || out_params == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_params, sizeof(*out_params));
    brcm_wdi_parse_sae_tlvs(tlv_buf, tlv_len, out_params, 0);

    if (!out_params->has_bssid && out_params->scalar_len == 0U &&
        out_params->confirm_len == 0U && out_params->request_type == 0U) {
        return BRCM_ERR_BAD_FORMAT;
    }
    return BRCM_OK;
}

brcm_status_t brcm_sae_build_auth_frame(const brcm_wdi_sae_params_t *params,
                                        uint8_t                     *out_frame,
                                        size_t                       out_cap,
                                        size_t                      *out_len)
{
    if (params == NULL || out_frame == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    *out_len = 0U;

    if (params->request_type == BRCM_WDI_SAE_REQ_COMMIT) {
        size_t need = 6U + 2U + (size_t)params->token_len +
                      (size_t)params->scalar_len + (size_t)params->element_len;
        if (params->scalar_len == 0U || params->element_len == 0U) {
            return BRCM_ERR_BAD_FORMAT;
        }
        if (need > out_cap) {
            return BRCM_ERR_NO_SPACE;
        }
        size_t pos = 0U;
        brcm_put_le16(out_frame + pos, 3U); /* IEEE 802.11 Auth Algorithm = SAE */
        pos += 2U;
        brcm_put_le16(out_frame + pos, 1U); /* Auth Transaction Seq = 1 (Commit) */
        pos += 2U;
        brcm_put_le16(out_frame + pos, (uint16_t)(params->status_code & 0xFFFFU));
        pos += 2U;
        brcm_put_le16(out_frame + pos, (params->group_id != 0U) ? params->group_id : 19U);
        pos += 2U;
        if (params->token_len > 0U) {
            brcm_memcpy(out_frame + pos, params->token, params->token_len);
            pos += params->token_len;
        }
        brcm_memcpy(out_frame + pos, params->scalar, params->scalar_len);
        pos += params->scalar_len;
        brcm_memcpy(out_frame + pos, params->element, params->element_len);
        pos += params->element_len;
        *out_len = pos;
        return BRCM_OK;
    }

    if (params->request_type == BRCM_WDI_SAE_REQ_CONFIRM) {
        size_t need = 6U + 2U + (size_t)params->confirm_len;
        if (params->confirm_len == 0U) {
            return BRCM_ERR_BAD_FORMAT;
        }
        if (need > out_cap) {
            return BRCM_ERR_NO_SPACE;
        }
        size_t pos = 0U;
        brcm_put_le16(out_frame + pos, 3U); /* SAE */
        pos += 2U;
        brcm_put_le16(out_frame + pos, 2U); /* Auth Transaction Seq = 2 (Confirm) */
        pos += 2U;
        brcm_put_le16(out_frame + pos, (uint16_t)(params->status_code & 0xFFFFU));
        pos += 2U;
        brcm_put_le16(out_frame + pos, params->send_confirm);
        pos += 2U;
        brcm_memcpy(out_frame + pos, params->confirm, params->confirm_len);
        pos += params->confirm_len;
        *out_len = pos;
        return BRCM_OK;
    }

    return BRCM_ERR_INVALID_ARG;
}

brcm_status_t brcm_wdi_build_sae_auth_params_needed(const uint8_t                bssid[6],
                                                    uint32_t                     ind_type,
                                                    const brcm_sae_auth_frame_t *rx_frame,
                                                    uint32_t                     sae_status,
                                                    uint8_t                     *out_buf,
                                                    size_t                       out_cap,
                                                    size_t                      *out_len)
{
    if (bssid == NULL || out_buf == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    *out_len = 0U;
    size_t pos = 0U;

    /* 1. WDI_TLV_BSSID (0x0002, 6 bytes) */
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos, BRCM_WDI_TLV_BSSID, bssid, 6U)) {
        return BRCM_ERR_NO_SPACE;
    }

    /* 2. WDI_TLV_SAE_INDICATION_TYPE (0x014B, 4 bytes) */
    uint8_t type_val[4];
    brcm_put_le32(type_val, ind_type);
    if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos,
                             BRCM_WDI_TLV_SAE_INDICATION_TYPE, type_val, sizeof(type_val))) {
        return BRCM_ERR_NO_SPACE;
    }

    if (ind_type == BRCM_WDI_SAE_IND_COMMIT_RESPONSE && rx_frame != NULL) {
        /* 3a. WDI_TLV_SAE_COMMIT_RESPONSE (0x014D) container */
        if (out_cap - pos < BRCM_WDI_TLV_HDR_SIZE) {
            return BRCM_ERR_NO_SPACE;
        }
        size_t hdr_pos   = pos;
        size_t inner_pos = pos + BRCM_WDI_TLV_HDR_SIZE;
        uint8_t st2[2];
        brcm_put_le16(st2, rx_frame->status_code);
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                 BRCM_WDI_TLV_SAE_STATUS, st2, sizeof(st2))) {
            return BRCM_ERR_NO_SPACE;
        }
        uint8_t grp2[2];
        brcm_put_le16(grp2, rx_frame->group_id);
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                 BRCM_WDI_TLV_SAE_FINITE_CYCLIC_GROUP, grp2, sizeof(grp2))) {
            return BRCM_ERR_NO_SPACE;
        }
        if (rx_frame->token_len > 0U) {
            if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                     BRCM_WDI_TLV_SAE_ANTI_CLOGGING_TOKEN,
                                     rx_frame->token, rx_frame->token_len)) {
                return BRCM_ERR_NO_SPACE;
            }
        }
        if (rx_frame->scalar_len > 0U) {
            if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                     BRCM_WDI_TLV_SAE_SCALAR,
                                     rx_frame->scalar, rx_frame->scalar_len)) {
                return BRCM_ERR_NO_SPACE;
            }
        }
        if (rx_frame->element_len > 0U) {
            if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                     BRCM_WDI_TLV_SAE_ELEMENT,
                                     rx_frame->element, rx_frame->element_len)) {
                return BRCM_ERR_NO_SPACE;
            }
        }
        size_t body_len = inner_pos - hdr_pos - BRCM_WDI_TLV_HDR_SIZE;
        brcm_put_le16(out_buf + hdr_pos + 0U, BRCM_WDI_TLV_SAE_COMMIT_RESPONSE);
        brcm_put_le16(out_buf + hdr_pos + 2U, (uint16_t)body_len);
        pos = inner_pos;
    } else if (ind_type == BRCM_WDI_SAE_IND_CONFIRM_RESPONSE && rx_frame != NULL) {
        /* 3b. WDI_TLV_SAE_CONFIRM_RESPONSE (0x014E) container */
        if (out_cap - pos < BRCM_WDI_TLV_HDR_SIZE) {
            return BRCM_ERR_NO_SPACE;
        }
        size_t hdr_pos   = pos;
        size_t inner_pos = pos + BRCM_WDI_TLV_HDR_SIZE;
        uint8_t st2[2];
        brcm_put_le16(st2, rx_frame->status_code);
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                 BRCM_WDI_TLV_SAE_STATUS, st2, sizeof(st2))) {
            return BRCM_ERR_NO_SPACE;
        }
        uint8_t sc2[2];
        brcm_put_le16(sc2, rx_frame->send_confirm);
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                 BRCM_WDI_TLV_SAE_SEND_CONFIRM, sc2, sizeof(sc2))) {
            return BRCM_ERR_NO_SPACE;
        }
        if (rx_frame->confirm_len > 0U) {
            if (!brcm_wdi_append_tlv(out_buf, out_cap, &inner_pos,
                                     BRCM_WDI_TLV_SAE_CONFIRM,
                                     rx_frame->confirm, rx_frame->confirm_len)) {
                return BRCM_ERR_NO_SPACE;
            }
        }
        size_t body_len = inner_pos - hdr_pos - BRCM_WDI_TLV_HDR_SIZE;
        brcm_put_le16(out_buf + hdr_pos + 0U, BRCM_WDI_TLV_SAE_CONFIRM_RESPONSE);
        brcm_put_le16(out_buf + hdr_pos + 2U, (uint16_t)body_len);
        pos = inner_pos;
    } else if (ind_type == BRCM_WDI_SAE_IND_ERROR) {
        /* 3c. WDI_TLV_SAE_STATUS (0x014C, 4 bytes) */
        uint8_t st4[4];
        brcm_put_le32(st4, sae_status);
        if (!brcm_wdi_append_tlv(out_buf, out_cap, &pos,
                                 BRCM_WDI_TLV_SAE_STATUS, st4, sizeof(st4))) {
            return BRCM_ERR_NO_SPACE;
        }
    }

    *out_len = pos;
    return BRCM_OK;
}

brcm_status_t brcm_wdi_build_sae_auth_status(const uint8_t bssid[6],
                                             uint32_t      sae_status,
                                             uint8_t      *out_buf,
                                             size_t        out_cap,
                                             size_t       *out_len)
{
    return brcm_wdi_build_sae_auth_params_needed(bssid,
                                                 BRCM_WDI_SAE_IND_ERROR,
                                                 NULL,
                                                 sae_status,
                                                 out_buf,
                                                 out_cap,
                                                 out_len);
}

brcm_status_t brcm_msgbuf_cmd_mgmt_tx(brcm_msgbuf_t *mb,
                                      uint8_t        ifidx,
                                      const uint8_t  bssid[6],
                                      uint16_t       chanspec,
                                      uint32_t       dwell_ms,
                                      const uint8_t *frame,
                                      size_t         frame_len,
                                      uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized || bssid == NULL ||
        frame == NULL || frame_len == 0U || frame_len > BRCM_ACTION_FRAME_MAX_BODY) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Clean-room Broadcom "mgmt_tx" iovar wire payload:
     *   [0..5]   peer BSSID / DA (6B)
     *   [6..7]   chanspec (LE16)
     *   [8..11]  dwell_ms (LE32)
     *   [12..15] frame_len (LE32)
     *   [16..]   raw management / auth / action frame bytes
     */
    uint8_t body[16U + BRCM_ACTION_FRAME_MAX_BODY];
    brcm_memcpy(body + 0U, bssid, 6U);
    brcm_put_le16(body + 6U, chanspec);
    brcm_put_le32(body + 8U, (dwell_ms != 0U) ? dwell_ms : 200U);
    brcm_put_le32(body + 12U, (uint32_t)frame_len);
    brcm_memcpy(body + 16U, frame, frame_len);

    return brcm_msgbuf_iovar_set(mb, ifidx, "mgmt_tx", body, 16U + frame_len, out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_ext_auth_status(brcm_msgbuf_t *mb,
                                              uint8_t        ifidx,
                                              const uint8_t  bssid[6],
                                              uint16_t       status_code,
                                              const uint8_t *pmkid_opt,
                                              uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized || bssid == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Broadcom "ext_auth_status" iovar wire layout:
     *   [0..1]   version = 1 (LE16)
     *   [2..3]   length = 32 (LE16)
     *   [4..5]   status_code (LE16: 0=success, non-zero=802.11 failure)
     *   [6..11]  bssid (6B)
     *   [12..15] reserved (0)
     *   [16..31] pmkid (16B, zero if absent)
     */
    uint8_t body[32];
    brcm_memzero(body, sizeof(body));
    brcm_put_le16(body + 0U, 1U);
    brcm_put_le16(body + 2U, (uint16_t)sizeof(body));
    brcm_put_le16(body + 4U, status_code);
    brcm_memcpy(body + 6U, bssid, 6U);
    if (pmkid_opt != NULL) {
        brcm_memcpy(body + 16U, pmkid_opt, 16U);
    }

    return brcm_msgbuf_iovar_set(mb, ifidx, "ext_auth_status", body, sizeof(body), out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_set_sae_password(brcm_msgbuf_t *mb,
                                               uint8_t        ifidx,
                                               const uint8_t *password,
                                               size_t         password_len,
                                               uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized || password == NULL ||
        password_len == 0U || password_len > BRCM_SAE_MAX_PASS_BYTES) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Broadcom "sae_password" iovar wire layout: len (LE16) + passphrase bytes */
    uint8_t body[2U + BRCM_SAE_MAX_PASS_BYTES];
    brcm_memzero(body, sizeof(body));
    brcm_put_le16(body + 0U, (uint16_t)password_len);
    brcm_memcpy(body + 2U, password, password_len);

    return brcm_msgbuf_iovar_set(mb, ifidx, "sae_password", body, 2U + password_len, out_trans_id);
}

/* --------------------------------------------------------------------------
 * Configurable Roaming Policy & WDI_TASK_ROAM Re-association
 * -------------------------------------------------------------------------- */

void brcm_roam_default_policy(brcm_roam_policy_t *policy)
{
    if (policy == NULL) {
        return;
    }
    /* Default autonomous firmware roaming OFF so Windows WlanSvc controls roaming
     * cleanly via WDI_TASK_ROAM without 100-500 ms unscheduled roam stalls. */
    policy->roam_off           = true;
    policy->roam_trigger_dbm   = -75;
    policy->roam_delta_db      = 10U;
    policy->roam_scan_period_s = 20U;
}

brcm_status_t brcm_msgbuf_cmd_set_roam_policy(brcm_msgbuf_t            *mb,
                                              uint8_t                   ifidx,
                                              const brcm_roam_policy_t *policy,
                                              uint32_t                 *out_cmds_submitted)
{
    if (mb == NULL || !mb->initialized || policy == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t submitted = 0U;
    uint16_t tid = 0U;
    brcm_status_t st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "roam_off",
                                                 policy->roam_off ? 1U : 0U, &tid);
    if (st != BRCM_OK) {
        if (out_cmds_submitted != NULL) {
            *out_cmds_submitted = submitted;
        }
        return st;
    }
    submitted++;

    if (!policy->roam_off) {
        uint8_t trig[8];
        brcm_put_le32(trig + 0U, (uint32_t)policy->roam_trigger_dbm);
        brcm_put_le32(trig + 4U, 0U); /* All bands */
        st = brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_ROAM_TRIGGER, true,
                                      trig, sizeof(trig), &tid, NULL);
        if (st == BRCM_OK) {
            submitted++;
        }

        uint8_t delta[8];
        brcm_put_le32(delta + 0U, (policy->roam_delta_db != 0U) ? policy->roam_delta_db : 10U);
        brcm_put_le32(delta + 4U, 0U);
        st = brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_ROAM_DELTA, true,
                                      delta, sizeof(delta), &tid, NULL);
        if (st == BRCM_OK) {
            submitted++;
        }
    }

    if (out_cmds_submitted != NULL) {
        *out_cmds_submitted = submitted;
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_cmd_reassoc(brcm_msgbuf_t               *mb,
                                      const brcm_connect_params_t *params,
                                      uint16_t                    *out_trans_id)
{
    if (mb == NULL || !mb->initialized || params == NULL ||
        params->ssid_len == 0U || params->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Broadcom "reassoc" iovar: same 70-byte wl_extjoin_params_t layout targeting the new BSSID
     * + chanspec without tearing down STA state first. */
    uint8_t body[BRCM_EXT_JOIN_V0_BODY_SIZE];
    brcm_memzero(body, sizeof(body));
    brcm_put_le32(body + 0U, (uint32_t)params->ssid_len);
    brcm_memcpy(body + 4U, params->ssid, params->ssid_len);
    body[36] = 0xFFU; /* scan_type default */
    brcm_put_le32(body + 40U, 0xFFFFFFFFU);
    brcm_put_le32(body + 44U, 0xFFFFFFFFU);
    brcm_put_le32(body + 48U, 0xFFFFFFFFU);
    brcm_put_le32(body + 52U, 0xFFFFFFFFU);
    if (params->has_bssid) {
        brcm_memcpy(body + 56U, params->bssid, 6U);
    } else {
        for (size_t i = 0U; i < 6U; i++) {
            body[56U + i] = 0xFFU;
        }
    }
    if (params->chanspec != 0U) {
        brcm_put_le32(body + 64U, 1U);
        brcm_put_le16(body + 68U, params->chanspec);
    } else {
        brcm_put_le32(body + 64U, 0U);
    }

    return brcm_msgbuf_iovar_set(mb, params->ifidx, "reassoc", body, sizeof(body), out_trans_id);
}

/* --------------------------------------------------------------------------
 * SoftAP / Hotspot / Wi-Fi Direct GO State Machine
 * -------------------------------------------------------------------------- */

brcm_status_t brcm_wdi_parse_start_ap_req(const uint8_t        *tlv_buf,
                                          size_t                tlv_len,
                                          brcm_softap_params_t *out_ap)
{
    if (out_ap == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_ap, sizeof(*out_ap));
    out_ap->beacon_period = 100U;
    out_ap->dtim_period   = 1U;
    out_ap->channel       = 6U;
    out_ap->band          = (uint8_t)BRCM_BAND_2G;
    out_ap->chanspec      = brcm_chanspec_encode(BRCM_WDI_BAND_ID_2400, 6U, 20U);
    out_ap->wdi_auth_algo = BRCM_WDI_AUTH_RSNA_PSK;
    out_ap->wsec          = BRCM_WSEC_AES;
    out_ap->wpa_auth      = BRCM_WPA_AUTH_WPA2_PSK;

    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE) {
        return BRCM_OK;
    }

    brcm_connect_params_t tmp_sec;
    brcm_memzero(&tmp_sec, sizeof(tmp_sec));
    bool saw_sec = false;

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_SSID && l > 0U && l <= BRCM_MSGBUF_MAX_SSID_LEN) {
            brcm_memcpy(out_ap->ssid, v, l);
            out_ap->ssid_len = (uint8_t)l;
        } else if (t == BRCM_WDI_TLV_START_AP_PARAMETERS && l >= 8U) {
            uint32_t bcn = brcm_get_le32(v + 0U);
            uint32_t dtim = brcm_get_le32(v + 4U);
            if (bcn >= 20U && bcn <= 1000U) {
                out_ap->beacon_period = bcn;
            }
            if (dtim >= 1U && dtim <= 255U) {
                out_ap->dtim_period = dtim;
            }
            if (l >= 9U) {
                out_ap->exclude_unencrypted = (v[8] != 0U);
            }
            if (l >= 10U) {
                out_ap->allow_11b = (v[9] != 0U);
            }
        } else if (t == BRCM_WDI_TLV_AUTH_ALGO_LIST && l >= 4U) {
            uint32_t best = brcm_get_le32(v);
            uint32_t best_prio = brcm_wdi_auth_priority(best);
            for (size_t off = 4U; off + 4U <= (size_t)l; off += 4U) {
                uint32_t a = brcm_get_le32(v + off);
                uint32_t prio = brcm_wdi_auth_priority(a);
                if (prio > best_prio) {
                    best = a;
                    best_prio = prio;
                }
            }
            brcm_wdi_apply_auth_algo(best, &tmp_sec);
            saw_sec = true;
        } else if ((t == BRCM_WDI_TLV_UNICAST_CIPHER_ALGO_LIST ||
                    t == BRCM_WDI_TLV_MULTICAST_CIPHER_ALGO_LIST) && l >= 4U) {
            for (size_t off = 0U; off + 4U <= (size_t)l; off += 4U) {
                brcm_wdi_apply_cipher_algo(brcm_get_le32(v + off), &tmp_sec);
            }
            saw_sec = true;
        } else if (t == BRCM_WDI_TLV_BSS_ENTRY_CHANNEL_INFO && l >= 8U) {
            uint32_t ch = brcm_get_le32(v + 0U);
            uint32_t band_id = brcm_get_le32(v + 4U);
            if (ch > 0U && ch <= 233U) {
                uint16_t cs = brcm_chanspec_encode(band_id, (uint8_t)ch, 20U);
                if (cs != 0U) {
                    out_ap->chanspec = cs;
                    out_ap->channel  = (uint8_t)ch;
                    out_ap->band     = brcm_chanspec_to_band(cs);
                }
            }
        } else if (t == BRCM_WDI_TLV_P2P_CHANNEL_NUMBER && l >= 4U) {
            uint32_t ch = brcm_get_le32(v + 0U);
            if (ch > 0U && ch <= 233U) {
                uint32_t band_id = (ch <= 14U) ? BRCM_WDI_BAND_ID_2400 : BRCM_WDI_BAND_ID_5000;
                uint16_t cs = brcm_chanspec_encode(band_id, (uint8_t)ch, 20U);
                if (cs != 0U) {
                    out_ap->chanspec = cs;
                    out_ap->channel  = (uint8_t)ch;
                    out_ap->band     = brcm_chanspec_to_band(cs);
                }
            }
        } else if (t == BRCM_WDI_TLV_BAND_CHANNEL && l >= 8U) {
            uint32_t band_id = brcm_get_le32(v + 0U);
            size_t inner = 4U;
            uint16_t it = 0U, il = 0U;
            const uint8_t *iv = NULL;
            while (brcm_wdi_next_tlv(v, l, &inner, &it, &iv, &il)) {
                if (it == BRCM_WDI_TLV_CHANNEL_LIST && il >= 4U) {
                    uint32_t ch = brcm_get_le32(iv);
                    if (ch > 0U && ch <= 233U) {
                        uint16_t cs = brcm_chanspec_encode(band_id, (uint8_t)ch, 20U);
                        if (cs != 0U) {
                            out_ap->chanspec = cs;
                            out_ap->channel  = (uint8_t)ch;
                            out_ap->band     = brcm_chanspec_to_band(cs);
                        }
                    }
                    break;
                }
            }
        }
    }

    if (saw_sec) {
        out_ap->wdi_auth_algo = tmp_sec.wdi_auth_algo;
        out_ap->wsec          = tmp_sec.wsec;
        out_ap->wpa_auth      = tmp_sec.wpa_auth;
        out_ap->mfp           = tmp_sec.mfp;
        if (out_ap->wsec == BRCM_WSEC_NONE && out_ap->wpa_auth != BRCM_WPA_AUTH_DISABLED) {
            out_ap->wsec = BRCM_WSEC_AES;
        }
    }
    return BRCM_OK;
}

brcm_status_t brcm_wdi_parse_ap_assoc_resp_req(const uint8_t        *tlv_buf,
                                               size_t                tlv_len,
                                               brcm_ap_assoc_resp_t *out_resp)
{
    if (out_resp == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_resp, sizeof(*out_resp));
    out_resp->capability = 0x0411U;
    out_resp->aid        = 0xC001U;

    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE) {
        return BRCM_OK;
    }

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if ((t == BRCM_WDI_TLV_PEER_MAC_ADDRESS || t == BRCM_WDI_TLV_BSSID) && l >= 6U) {
            brcm_memcpy(out_resp->peer_mac, v, 6U);
            out_resp->has_peer_mac = true;
        } else if (t == BRCM_WDI_TLV_ASSOC_RESPONSE_FRAME && l >= 6U) {
            out_resp->capability  = brcm_get_le16(v + 0U);
            out_resp->status_code = brcm_get_le16(v + 2U);
            out_resp->aid         = brcm_get_le16(v + 4U);
            if (l > 6U) {
                size_t ilen = (size_t)(l - 6U);
                if (ilen > sizeof(out_resp->ies)) {
                    ilen = sizeof(out_resp->ies);
                }
                brcm_memcpy(out_resp->ies, v + 6U, ilen);
                out_resp->ies_len = (uint16_t)ilen;
            }
        } else if (t == BRCM_WDI_TLV_VENDOR_SPECIFIC_IE && l > 0U && out_resp->ies_len == 0U) {
            size_t ilen = (l > sizeof(out_resp->ies)) ? sizeof(out_resp->ies) : (size_t)l;
            brcm_memcpy(out_resp->ies, v, ilen);
            out_resp->ies_len = (uint16_t)ilen;
        }
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_cmd_start_ap(brcm_msgbuf_t              *mb,
                                       uint8_t                     ifidx,
                                       const brcm_softap_params_t *ap,
                                       uint32_t                   *out_cmds_submitted)
{
    if (mb == NULL || !mb->initialized || ap == NULL ||
        ap->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t sent = 0U;
    uint16_t tid  = 0U;
    brcm_status_t st;

    /* 1. Switch interface to AP mode ("ap" = 1) */
    st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "ap", 1U, &tid);
    if (st != BRCM_OK) {
        goto done;
    }
    sent++;

    /* 2. Configure operating chanspec */
    uint16_t cs = (ap->chanspec != 0U)
                      ? ap->chanspec
                      : brcm_chanspec_encode(BRCM_WDI_BAND_ID_2400, 6U, 20U);
    st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "chanspec", (uint32_t)cs, &tid);
    if (st == BRCM_OK) {
        sent++;
    }

    /* 3. Configure beacon period & DTIM period */
    uint8_t u32_buf[4];
    brcm_put_le32(u32_buf, (ap->beacon_period != 0U) ? ap->beacon_period : 100U);
    st = brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_BCNPRD, true,
                                  u32_buf, sizeof(u32_buf), &tid, NULL);
    if (st == BRCM_OK) {
        sent++;
    }
    brcm_put_le32(u32_buf, (ap->dtim_period != 0U) ? ap->dtim_period : 1U);
    st = brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SET_DTIMPRD, true,
                                  u32_buf, sizeof(u32_buf), &tid, NULL);
    if (st == BRCM_OK) {
        sent++;
    }

    /* 4. Security (WSEC / WPA_AUTH / MFP) */
    if (brcm_msgbuf_cmd_set_wsec(mb, ifidx, ap->wsec, &tid) == BRCM_OK) {
        sent++;
    }
    if (brcm_msgbuf_cmd_set_wpa_auth(mb, ifidx, ap->wpa_auth, &tid) == BRCM_OK) {
        sent++;
    }
    if (brcm_msgbuf_iovar_set_u32(mb, ifidx, "mfp", ap->mfp, &tid) == BRCM_OK) {
        sent++;
    }

    /* 5. Commit SSID and activate BSS ("bss" = 1) */
    uint8_t ssid_body[4U + BRCM_MSGBUF_MAX_SSID_LEN];
    brcm_memzero(ssid_body, sizeof(ssid_body));
    brcm_put_le32(ssid_body + 0U, (uint32_t)ap->ssid_len);
    if (ap->ssid_len > 0U) {
        brcm_memcpy(ssid_body + 4U, ap->ssid, ap->ssid_len);
    }
    if (brcm_msgbuf_iovar_set(mb, ifidx, "ssid", ssid_body, sizeof(ssid_body), &tid) == BRCM_OK) {
        sent++;
    }
    st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "bss", 1U, &tid);
    if (st == BRCM_OK) {
        sent++;
    }

done:
    if (out_cmds_submitted != NULL) {
        *out_cmds_submitted = sent;
    }
    return (sent > 0U) ? BRCM_OK : st;
}

brcm_status_t brcm_msgbuf_cmd_stop_ap(brcm_msgbuf_t *mb,
                                      uint8_t        ifidx,
                                      uint32_t      *out_cmds_submitted)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t sent = 0U;
    uint16_t tid  = 0U;
    brcm_status_t st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "bss", 0U, &tid);
    if (st == BRCM_OK) {
        sent++;
    }
    if (brcm_msgbuf_iovar_set_u32(mb, ifidx, "ap", 0U, &tid) == BRCM_OK) {
        sent++;
    }
    if (brcm_msgbuf_cmd_set_infra(mb, ifidx, true, &tid) == BRCM_OK) {
        sent++;
    }

    if (out_cmds_submitted != NULL) {
        *out_cmds_submitted = sent;
    }
    return (sent > 0U) ? BRCM_OK : st;
}

brcm_status_t brcm_msgbuf_cmd_send_ap_assoc_resp(brcm_msgbuf_t              *mb,
                                                 uint8_t                     ifidx,
                                                 const brcm_ap_assoc_resp_t *resp,
                                                 uint16_t                   *out_trans_id)
{
    if (mb == NULL || !mb->initialized || resp == NULL || !resp->has_peer_mac) {
        return BRCM_ERR_INVALID_ARG;
    }

    if (resp->status_code != 0U) {
        /* Rejecting station: send SCB deauth with reason/status code */
        uint8_t scb[BRCM_SCB_VAL_WIRE_SIZE];
        brcm_memzero(scb, sizeof(scb));
        brcm_put_le32(scb + 0U, (uint32_t)resp->status_code);
        brcm_memcpy(scb + 4U, resp->peer_mac, 6U);
        return brcm_msgbuf_ioctl_submit(mb, ifidx, BRCM_WLC_SCB_DEAUTH_FOR_REASON, true,
                                        scb, sizeof(scb), out_trans_id, NULL);
    }

    /* Transmit 802.11 Association Response body over mgmt_tx */
    uint8_t body[6U + sizeof(resp->ies)];
    brcm_put_le16(body + 0U, (resp->capability != 0U) ? resp->capability : 0x0411U);
    brcm_put_le16(body + 2U, resp->status_code);
    brcm_put_le16(body + 4U, (resp->aid != 0U) ? resp->aid : 0xC001U);
    size_t ilen = (resp->ies_len <= sizeof(resp->ies)) ? (size_t)resp->ies_len : sizeof(resp->ies);
    if (ilen > 0U) {
        brcm_memcpy(body + 6U, resp->ies, ilen);
    }

    return brcm_msgbuf_cmd_mgmt_tx(mb, ifidx, resp->peer_mac, 0U, 100U,
                                   body, 6U + ilen, out_trans_id);
}

/* --------------------------------------------------------------------------
 * Wi-Fi Direct (P2P) Listen & Action Frame TX
 * -------------------------------------------------------------------------- */

brcm_status_t brcm_wdi_parse_p2p_listen_req(const uint8_t            *tlv_buf,
                                            size_t                    tlv_len,
                                            brcm_p2p_listen_params_t *out_listen)
{
    if (out_listen == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_listen, sizeof(*out_listen));
    out_listen->listen_state = 1U;
    out_listen->channel      = 6U; /* Default P2P social channel 6 */
    out_listen->band         = (uint8_t)BRCM_BAND_2G;
    out_listen->chanspec     = brcm_chanspec_encode(BRCM_WDI_BAND_ID_2400, 6U, 20U);
    out_listen->dwell_ms     = 200U;

    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE) {
        return BRCM_OK;
    }

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_P2P_LISTEN_STATE && l >= 1U) {
            out_listen->listen_state = (v[0] != 0U) ? 1U : 0U;
        } else if (t == BRCM_WDI_TLV_P2P_CHANNEL_NUMBER && l >= 4U) {
            uint32_t ch = brcm_get_le32(v);
            if (ch > 0U && ch <= 233U) {
                uint32_t band_id = (ch <= 14U) ? BRCM_WDI_BAND_ID_2400 : BRCM_WDI_BAND_ID_5000;
                uint16_t cs = brcm_chanspec_encode(band_id, (uint8_t)ch, 20U);
                if (cs != 0U) {
                    out_listen->chanspec = cs;
                    out_listen->channel  = (uint8_t)ch;
                    out_listen->band     = brcm_chanspec_to_band(cs);
                }
            }
        } else if (t == BRCM_WDI_TLV_SCAN_DWELL_TIME && l >= 4U) {
            uint32_t dwell = brcm_get_le32(v);
            if (dwell > 0U && dwell <= 5000U) {
                out_listen->dwell_ms = dwell;
            }
        }
    }
    return BRCM_OK;
}

brcm_status_t brcm_wdi_parse_action_frame_req(const uint8_t              *tlv_buf,
                                              size_t                      tlv_len,
                                              bool                        is_response,
                                              brcm_action_frame_params_t *out_af)
{
    if (out_af == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_af, sizeof(*out_af));
    out_af->is_response = is_response;
    out_af->dwell_ms    = 200U;

    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE) {
        return BRCM_OK;
    }

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_PEER_MAC_ADDRESS && l >= 6U) {
            brcm_memcpy(out_af->peer_mac, v, 6U);
            out_af->has_peer_mac = true;
        } else if (t == BRCM_WDI_TLV_BSSID && l >= 6U) {
            brcm_memcpy(out_af->bssid, v, 6U);
            out_af->has_bssid = true;
            if (!out_af->has_peer_mac) {
                brcm_memcpy(out_af->peer_mac, v, 6U);
                out_af->has_peer_mac = true;
            }
        } else if (t == BRCM_WDI_TLV_P2P_CHANNEL_NUMBER && l >= 4U) {
            uint32_t ch = brcm_get_le32(v);
            if (ch > 0U && ch <= 233U) {
                uint32_t band_id = (ch <= 14U) ? BRCM_WDI_BAND_ID_2400 : BRCM_WDI_BAND_ID_5000;
                out_af->chanspec = brcm_chanspec_encode(band_id, (uint8_t)ch, 20U);
            }
        } else if (t == BRCM_WDI_TLV_SEND_ACTION_FRAME_PARAMS && l >= 6U) {
            /* Action frame params: [0..5] PeerMAC, [6] DialogToken, [7..] optional payload */
            if (!out_af->has_peer_mac) {
                brcm_memcpy(out_af->peer_mac, v, 6U);
                out_af->has_peer_mac = true;
            }
            if (l >= 7U) {
                out_af->dialog_token = v[6];
            }
            if (l > 7U && out_af->body_len == 0U) {
                size_t blen = (size_t)(l - 7U);
                if (blen > BRCM_ACTION_FRAME_MAX_BODY) {
                    blen = BRCM_ACTION_FRAME_MAX_BODY;
                }
                brcm_memcpy(out_af->body, v + 7U, blen);
                out_af->body_len = (uint16_t)blen;
            }
        } else if (t == BRCM_WDI_TLV_VENDOR_SPECIFIC_IE && l > 0U) {
            size_t blen = (l > BRCM_ACTION_FRAME_MAX_BODY) ? BRCM_ACTION_FRAME_MAX_BODY : (size_t)l;
            brcm_memcpy(out_af->body, v, blen);
            out_af->body_len = (uint16_t)blen;
        }
    }

    if (out_af->body_len == 0U) {
        /* Synthesize minimal P2P Public Action header (Category=0x04, Action=0x09, Wi-Fi Alliance OUI) */
        out_af->body[0] = 0x04U; /* Public Action */
        out_af->body[1] = 0x09U; /* Vendor Specific */
        out_af->body[2] = 0x50U;
        out_af->body[3] = 0x6FU;
        out_af->body[4] = 0x9AU;
        out_af->body[5] = 0x09U; /* P2P OUI type */
        out_af->body[6] = out_af->is_response ? 0x01U : 0x00U;
        out_af->body[7] = out_af->dialog_token;
        out_af->body_len = 8U;
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_cmd_p2p_listen(brcm_msgbuf_t                  *mb,
                                         uint8_t                         ifidx,
                                         const brcm_p2p_listen_params_t *listen,
                                         uint32_t                       *out_cmds_submitted)
{
    if (mb == NULL || !mb->initialized || listen == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t sent = 0U;
    uint16_t tid  = 0U;
    brcm_status_t st;

    st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "p2p_disc",
                                   (listen->listen_state != 0U) ? 1U : 0U, &tid);
    if (st != BRCM_OK) {
        if (out_cmds_submitted != NULL) {
            *out_cmds_submitted = sent;
        }
        return st;
    }
    sent++;

    /* Broadcom "p2p_state" iovar: [0] state (0=SCAN, 1=LISTEN), [1] pad, [2..3] chanspec, [4..5] dwell_ms */
    uint8_t state_buf[8];
    brcm_memzero(state_buf, sizeof(state_buf));
    state_buf[0] = (listen->listen_state != 0U) ? 1U : 0U;
    brcm_put_le16(state_buf + 2U, (listen->chanspec != 0U)
                                      ? listen->chanspec
                                      : brcm_chanspec_encode(BRCM_WDI_BAND_ID_2400, 6U, 20U));
    brcm_put_le16(state_buf + 4U, (uint16_t)((listen->dwell_ms != 0U) ? listen->dwell_ms : 200U));
    if (brcm_msgbuf_iovar_set(mb, ifidx, "p2p_state", state_buf, sizeof(state_buf), &tid) == BRCM_OK) {
        sent++;
    }

    if (out_cmds_submitted != NULL) {
        *out_cmds_submitted = sent;
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_cmd_send_action_frame(brcm_msgbuf_t                    *mb,
                                                uint8_t                           ifidx,
                                                const brcm_action_frame_params_t *af,
                                                uint16_t                         *out_trans_id)
{
    if (mb == NULL || !mb->initialized || af == NULL ||
        af->body_len == 0U || af->body_len > BRCM_ACTION_FRAME_MAX_BODY) {
        return BRCM_ERR_INVALID_ARG;
    }
    const uint8_t *dst = af->has_peer_mac ? af->peer_mac : af->bssid;
    return brcm_msgbuf_cmd_mgmt_tx(mb, ifidx, dst, af->chanspec,
                                   (af->dwell_ms != 0U) ? af->dwell_ms : 200U,
                                   af->body, af->body_len, out_trans_id);
}

/* --------------------------------------------------------------------------
 * PNO (Preferred Network Offload / NLO), WoWLAN Patterns & S0ix Retention
 * -------------------------------------------------------------------------- */

brcm_status_t brcm_wdi_parse_pno_req(const uint8_t     *tlv_buf,
                                     size_t             tlv_len,
                                     brcm_pno_params_t *out_pno)
{
    if (out_pno == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_pno, sizeof(*out_pno));
    out_pno->fast_scan_period_s   = 30U;
    out_pno->fast_scan_iterations = 3U;
    out_pno->slow_scan_period_s   = 120U;
    out_pno->min_rssi_dbm         = -80;

    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE) {
        return BRCM_OK;
    }

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_NLO_CONFIG && l >= 12U) {
            uint32_t fast_p = brcm_get_le32(v + 0U);
            uint32_t fast_i = brcm_get_le32(v + 4U);
            uint32_t slow_p = brcm_get_le32(v + 8U);
            if (fast_p > 0U && fast_p <= 3600U) {
                out_pno->fast_scan_period_s = fast_p;
            }
            if (fast_i > 0U && fast_i <= 64U) {
                out_pno->fast_scan_iterations = fast_i;
            }
            if (slow_p > 0U && slow_p <= 7200U) {
                out_pno->slow_scan_period_s = slow_p;
            }
            out_pno->enabled = true;
        } else if (t == BRCM_WDI_TLV_SSID && l > 0U && l <= BRCM_MSGBUF_MAX_SSID_LEN) {
            if (out_pno->count < BRCM_PNO_MAX_NETWORKS) {
                brcm_pno_network_t *n = &out_pno->networks[out_pno->count++];
                brcm_memcpy(n->ssid, v, l);
                n->ssid_len = (uint8_t)l;
                out_pno->enabled = true;
            }
        } else if (t == BRCM_WDI_TLV_SSID_LIST && l >= BRCM_WDI_TLV_HDR_SIZE) {
            size_t ipos = 0U;
            uint16_t it = 0U, il = 0U;
            const uint8_t *iv = NULL;
            while (brcm_wdi_next_tlv(v, l, &ipos, &it, &iv, &il)) {
                if (it == BRCM_WDI_TLV_SSID && il > 0U && il <= BRCM_MSGBUF_MAX_SSID_LEN &&
                    out_pno->count < BRCM_PNO_MAX_NETWORKS) {
                    brcm_pno_network_t *n = &out_pno->networks[out_pno->count++];
                    brcm_memcpy(n->ssid, iv, il);
                    n->ssid_len = (uint8_t)il;
                    out_pno->enabled = true;
                }
            }
        }
    }
    return BRCM_OK;
}

brcm_status_t brcm_wdi_parse_wol_pattern_req(const uint8_t      *tlv_buf,
                                             size_t              tlv_len,
                                             brcm_wol_pattern_t *out_pat)
{
    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE || out_pat == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    brcm_memzero(out_pat, sizeof(*out_pat));

    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if (t == BRCM_WDI_TLV_WAKE_PACKET_MAGIC_PACKET && l >= 4U) {
            out_pat->kind       = BRCM_WOL_KIND_MAGIC;
            out_pat->pattern_id = brcm_get_le32(v);
            out_pat->active     = true;
            return BRCM_OK;
        }
        if (t == BRCM_WDI_TLV_WAKE_PACKET_IPV4_TCP_SYN && l >= 4U) {
            out_pat->kind       = BRCM_WOL_KIND_IPV4_TCP_SYN;
            out_pat->pattern_id = brcm_get_le32(v);
            out_pat->active     = true;
            return BRCM_OK;
        }
        if (t == BRCM_WDI_TLV_WAKE_PACKET_IPV6_TCP_SYN && l >= 4U) {
            out_pat->kind       = BRCM_WOL_KIND_IPV6_TCP_SYN;
            out_pat->pattern_id = brcm_get_le32(v);
            out_pat->active     = true;
            return BRCM_OK;
        }
        if (t == BRCM_WDI_TLV_WAKE_PACKET_EAPOL_REQ_ID && l >= 4U) {
            out_pat->kind       = BRCM_WOL_KIND_EAPOL_REQ_ID;
            out_pat->pattern_id = brcm_get_le32(v);
            out_pat->active     = true;
            return BRCM_OK;
        }
        if (t == BRCM_WDI_TLV_WAKE_PACKET_BITMAP_PATTERN && l >= 12U) {
            /* Bitmap pattern TLV: [0..3] PatternId, [4..5] Offset, [6..7] MaskLen, [8..9] PatLen,
             * [10..11] reserved, then mask[MaskLen] + pattern[PatLen] */
            out_pat->kind       = BRCM_WOL_KIND_BITMAP;
            out_pat->pattern_id = brcm_get_le32(v + 0U);
            out_pat->offset     = brcm_get_le16(v + 4U);
            uint16_t mlen       = brcm_get_le16(v + 6U);
            uint16_t plen       = brcm_get_le16(v + 8U);
            if (mlen > BRCM_WOL_MAX_MASK_BYTES) {
                mlen = BRCM_WOL_MAX_MASK_BYTES;
            }
            if (plen > BRCM_WOL_MAX_PATTERN_BYTES) {
                plen = BRCM_WOL_MAX_PATTERN_BYTES;
            }
            if ((size_t)12U + (size_t)mlen + (size_t)plen <= (size_t)l) {
                if (mlen > 0U) {
                    brcm_memcpy(out_pat->mask, v + 12U, mlen);
                    out_pat->mask_len = mlen;
                }
                if (plen > 0U) {
                    brcm_memcpy(out_pat->pattern, v + 12U + mlen, plen);
                    out_pat->pattern_len = plen;
                }
            }
            out_pat->active = true;
            return BRCM_OK;
        }
    }
    return BRCM_ERR_BAD_FORMAT;
}

brcm_status_t brcm_wdi_parse_wol_remove_req(const uint8_t *tlv_buf,
                                            size_t         tlv_len,
                                            uint32_t      *out_pattern_id)
{
    if (tlv_buf == NULL || tlv_len < BRCM_WDI_TLV_HDR_SIZE || out_pattern_id == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    size_t pos = 0U;
    uint16_t t = 0U;
    uint16_t l = 0U;
    const uint8_t *v = NULL;
    while (brcm_wdi_next_tlv(tlv_buf, tlv_len, &pos, &t, &v, &l)) {
        if ((t == BRCM_WDI_TLV_WAKE_PACKET_PATTERN_REMOVE ||
             t == BRCM_WDI_TLV_WAKE_PACKET_MAGIC_PACKET) && l >= 4U) {
            *out_pattern_id = brcm_get_le32(v);
            return BRCM_OK;
        }
    }
    return BRCM_ERR_BAD_FORMAT;
}

brcm_status_t brcm_msgbuf_cmd_pno_start(brcm_msgbuf_t           *mb,
                                        uint8_t                  ifidx,
                                        const brcm_pno_params_t *pno,
                                        uint32_t                *out_cmds_submitted)
{
    if (mb == NULL || !mb->initialized || pno == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t sent = 0U;
    uint16_t tid  = 0U;
    brcm_status_t st;

    /* 1. Clear prior PFN list */
    st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "pfn_clear", 0U, &tid);
    if (st != BRCM_OK) {
        if (out_cmds_submitted != NULL) {
            *out_cmds_submitted = sent;
        }
        return st;
    }
    sent++;

    /* 2. Configure PFN scan cadence ("pfn_set") */
    uint8_t cfg[20];
    brcm_memzero(cfg, sizeof(cfg));
    brcm_put_le32(cfg + 0U, 2U); /* version = 2 */
    brcm_put_le32(cfg + 4U, (pno->fast_scan_period_s != 0U) ? pno->fast_scan_period_s : 30U);
    brcm_put_le32(cfg + 8U, (pno->fast_scan_iterations != 0U) ? pno->fast_scan_iterations : 3U);
    brcm_put_le32(cfg + 12U, (pno->slow_scan_period_s != 0U) ? pno->slow_scan_period_s : 120U);
    brcm_put_le32(cfg + 16U, (uint32_t)pno->min_rssi_dbm);
    if (brcm_msgbuf_iovar_set(mb, ifidx, "pfn_set", cfg, sizeof(cfg), &tid) == BRCM_OK) {
        sent++;
    }

    /* 3. Add each preferred SSID ("pfn_add") */
    uint32_t lim = (pno->count <= BRCM_PNO_MAX_NETWORKS) ? pno->count : BRCM_PNO_MAX_NETWORKS;
    for (uint32_t i = 0U; i < lim; i++) {
        const brcm_pno_network_t *n = &pno->networks[i];
        if (n->ssid_len == 0U || n->ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
            continue;
        }
        uint8_t entry[40];
        brcm_memzero(entry, sizeof(entry));
        brcm_put_le32(entry + 0U, (uint32_t)n->ssid_len);
        brcm_memcpy(entry + 4U, n->ssid, n->ssid_len);
        brcm_put_le32(entry + 36U, n->hidden ? 1U : 0U);
        if (brcm_msgbuf_iovar_set(mb, ifidx, "pfn_add", entry, sizeof(entry), &tid) == BRCM_OK) {
            sent++;
        }
    }

    /* 4. Activate PFN engine ("pfn" = 1) */
    if (brcm_msgbuf_iovar_set_u32(mb, ifidx, "pfn", 1U, &tid) == BRCM_OK) {
        sent++;
    }

    if (out_cmds_submitted != NULL) {
        *out_cmds_submitted = sent;
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_cmd_pno_stop(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_iovar_set_u32(mb, ifidx, "pfn", 0U, out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_wowl_add_pattern(brcm_msgbuf_t            *mb,
                                               uint8_t                   ifidx,
                                               const brcm_wol_pattern_t *pat,
                                               uint16_t                 *out_trans_id)
{
    if (mb == NULL || !mb->initialized || pat == NULL || !pat->active) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (pat->mask_len > BRCM_WOL_MAX_MASK_BYTES ||
        pat->pattern_len > BRCM_WOL_MAX_PATTERN_BYTES) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Broadcom "wowl_pattern" add payload:
     *   "add\0" (4B) + id(LE32) + offset(LE32) + masksize(LE32) + patternsize(LE32) +
     *   mask[masksize] + pattern[patternsize] */
    uint8_t body[20U + BRCM_WOL_MAX_MASK_BYTES + BRCM_WOL_MAX_PATTERN_BYTES];
    brcm_memzero(body, sizeof(body));
    body[0] = 'a'; body[1] = 'd'; body[2] = 'd'; body[3] = '\0';
    brcm_put_le32(body + 4U, pat->pattern_id);
    brcm_put_le32(body + 8U, (uint32_t)pat->offset);
    brcm_put_le32(body + 12U, (uint32_t)pat->mask_len);
    brcm_put_le32(body + 16U, (uint32_t)pat->pattern_len);
    size_t pos = 20U;
    if (pat->mask_len > 0U) {
        brcm_memcpy(body + pos, pat->mask, pat->mask_len);
        pos += pat->mask_len;
    }
    if (pat->pattern_len > 0U) {
        brcm_memcpy(body + pos, pat->pattern, pat->pattern_len);
        pos += pat->pattern_len;
    }

    return brcm_msgbuf_iovar_set(mb, ifidx, "wowl_pattern", body, pos, out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_wowl_remove_pattern(brcm_msgbuf_t *mb,
                                                  uint8_t        ifidx,
                                                  uint32_t       pattern_id,
                                                  uint16_t      *out_trans_id)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_INVALID_ARG;
    }
    uint8_t body[8];
    body[0] = 'd'; body[1] = 'e'; body[2] = 'l'; body[3] = '\0';
    brcm_put_le32(body + 4U, pattern_id);
    return brcm_msgbuf_iovar_set(mb, ifidx, "wowl_pattern", body, sizeof(body), out_trans_id);
}

brcm_status_t brcm_msgbuf_cmd_wowl_configure(brcm_msgbuf_t *mb,
                                             uint8_t        ifidx,
                                             uint32_t       wowl_flags,
                                             uint32_t      *out_cmds_submitted)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_INVALID_ARG;
    }
    uint32_t sent = 0U;
    uint16_t tid  = 0U;
    brcm_status_t st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "wowl", wowl_flags, &tid);
    if (st != BRCM_OK) {
        if (out_cmds_submitted != NULL) {
            *out_cmds_submitted = sent;
        }
        return st;
    }
    sent++;
    if (wowl_flags != 0U) {
        if (brcm_msgbuf_iovar_set_u32(mb, ifidx, "wowl_activate", 1U, &tid) == BRCM_OK) {
            sent++;
        }
    }
    if (out_cmds_submitted != NULL) {
        *out_cmds_submitted = sent;
    }
    return BRCM_OK;
}

brcm_status_t brcm_msgbuf_cmd_wowl_clear(brcm_msgbuf_t *mb,
                                         uint8_t        ifidx,
                                         uint32_t      *out_cmds_submitted)
{
    if (mb == NULL || !mb->initialized) {
        return BRCM_ERR_INVALID_ARG;
    }
    uint32_t sent = 0U;
    uint16_t tid  = 0U;
    brcm_status_t st = brcm_msgbuf_iovar_set_u32(mb, ifidx, "wowl_clear", 1U, &tid);
    if (st == BRCM_OK) {
        sent++;
    }
    if (brcm_msgbuf_iovar_set_u32(mb, ifidx, "wowl", 0U, &tid) == BRCM_OK) {
        sent++;
    }
    if (out_cmds_submitted != NULL) {
        *out_cmds_submitted = sent;
    }
    return (sent > 0U) ? BRCM_OK : st;
}

bool brcm_msgbuf_check_s0ix_alive(const brcm_msgbuf_t *mb)
{
    if (mb == NULL || !mb->initialized || mb->dev == NULL ||
        !mb->dev->initialized || mb->dev->ops == NULL || mb->dev->profile == NULL) {
        return false;
    }

    /* 1. Check PCIe link liveness via config Vendor/Device ID */
    uint32_t vid_did = mb->dev->ops->cfg_read32(mb->dev->ops_ctx, BRCM_PCI_CFG_VENDOR_DEVICE_ID);
    if (vid_did == 0xFFFFFFFFU || (vid_did & 0xFFFFU) != BRCM_PCI_VENDOR_ID) {
        return false;
    }

    /* 2. Verify BAR2 shared-info header is readable and matches our live shared_addr */
    uint32_t shared_bar2 = 0U;
    if (mb->shared.tcm_addr == 0U ||
        brcm_tcm_rel_off(mb->dev, mb->shared.tcm_addr,
                         BRCM_PCIE_SHARED_INFO_WIRE_SIZE, &shared_bar2) != BRCM_OK) {
        return false;
    }
    uint32_t flags = mb->dev->ops->bar2_read32(mb->dev->ops_ctx, shared_bar2 + 0U);
    if (flags == 0xFFFFFFFFU || flags == 0U) {
        return false;
    }

    /* 3. Verify firmware has NOT trapped or asserted during Dx sleep */
    brcm_fw_trap_info_t trap;
    brcm_memzero(&trap, sizeof(trap));
    if (brcm_msgbuf_check_fw_trap(mb, &trap)) {
        return false;
    }

    return true;
}
