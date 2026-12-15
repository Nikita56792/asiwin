/* SPDX-License-Identifier: MIT */
/*
 * brcm_bt_pcie.c - Broadcom BCM4378 / BCM4387 / BCM4388 Apple Silicon PCIe
 *                  Bluetooth 5.3 Converged IPC Transport (Linux hci_bcm4377.c).
 */

#include "brcm_bt_pcie.h"

/* Compile-time verification of Converged IPC wire sizes (hci_bcm4377.c) */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(_MSC_VER)
#define BRCM_BT_STATIC_ASSERT(cond, name, msg) _Static_assert((cond), msg)
#else
#define BRCM_BT_STATIC_ASSERT(cond, name, msg) typedef char brcm_bt_assert_##name[(cond) ? 1 : -1]
#endif
BRCM_BT_STATIC_ASSERT(BRCM_BT_IPC_CTX_SIZE == 0x68U, ipc_ctx_size, "bcm4377_context wire size must be 0x68");
BRCM_BT_STATIC_ASSERT(BRCM_BT_CONTROL_MSG_SIZE == 0x34U, ctrl_msg_size, "control message wire size must be 52 bytes");
BRCM_BT_STATIC_ASSERT(BRCM_BT_XFER_ENTRY_HDR_SIZE == 0x10U, xfer_hdr_size, "xfer entry header must be 16 bytes");
BRCM_BT_STATIC_ASSERT(BRCM_BT_COMP_ENTRY_HDR_SIZE == 0x10U, comp_hdr_size, "comp entry header must be 16 bytes");
BRCM_BT_STATIC_ASSERT(BRCM_BT_RSTATE_TOTAL_SIZE == 0x3CU, rstate_total_size, "ring_state total must be 60 bytes");

/* ==========================================================================
 * Internal Ring State & DMA Context Accessors (Zero Unaligned UB)
 * ========================================================================== */

static uint8_t *brcm_bt_rstate_ptr(const brcm_bt_pcie_t *bt)
{
    return (uint8_t *)bt->ctx_dma.vaddr + BRCM_BT_CTX_DMA_RSTATE_OFF;
}

/*
 * Atomic 16-bit volatile accessors for shared DMA ring_state indices.
 * All 4 index arrays inside ctx_dma + 0x200 are 2-byte aligned on LE ARM64/x64,
 * so volatile uint16_t loads/stores compile to single ldrh/strh instructions
 * that cannot be hoisted out of polling loops or torn into two byte stores.
 */
static uint16_t brcm_bt_rstate_rd16(const uint8_t *base, size_t byte_off)
{
    const volatile uint16_t *p = (const volatile uint16_t *)(const void *)(base + byte_off);
    return *p;
}

static void brcm_bt_rstate_wr16(uint8_t *base, size_t byte_off, uint16_t val)
{
    volatile uint16_t *p = (volatile uint16_t *)(void *)(base + byte_off);
    *p = val;
}

static uint16_t brcm_bt_get_comp_head(const brcm_bt_pcie_t *bt, uint16_t comp_id)
{
    return brcm_bt_rstate_rd16(brcm_bt_rstate_ptr(bt),
                               BRCM_BT_RSTATE_COMP_HEAD_OFF + ((size_t)comp_id * 2U));
}

static void brcm_bt_set_comp_tail(const brcm_bt_pcie_t *bt, uint16_t comp_id, uint16_t val)
{
    brcm_bt_rstate_wr16(brcm_bt_rstate_ptr(bt),
                        BRCM_BT_RSTATE_COMP_TAIL_OFF + ((size_t)comp_id * 2U), val);
}

static uint16_t brcm_bt_get_xfer_head(const brcm_bt_pcie_t *bt, uint16_t xfer_id)
{
    return brcm_bt_rstate_rd16(brcm_bt_rstate_ptr(bt),
                               BRCM_BT_RSTATE_XFER_HEAD_OFF + ((size_t)xfer_id * 2U));
}

static void brcm_bt_set_xfer_head(const brcm_bt_pcie_t *bt, uint16_t xfer_id, uint16_t val)
{
    brcm_bt_rstate_wr16(brcm_bt_rstate_ptr(bt),
                        BRCM_BT_RSTATE_XFER_HEAD_OFF + ((size_t)xfer_id * 2U), val);
}

static uint16_t brcm_bt_get_xfer_tail(const brcm_bt_pcie_t *bt, uint16_t xfer_id)
{
    return brcm_bt_rstate_rd16(brcm_bt_rstate_ptr(bt),
                               BRCM_BT_RSTATE_XFER_TAIL_OFF + ((size_t)xfer_id * 2U));
}

static void brcm_bt_set_xfer_tail(const brcm_bt_pcie_t *bt, uint16_t xfer_id, uint16_t val)
{
    brcm_bt_rstate_wr16(brcm_bt_rstate_ptr(bt),
                        BRCM_BT_RSTATE_XFER_TAIL_OFF + ((size_t)xfer_id * 2U), val);
}

static uint32_t brcm_bt_bar2_offset_for_dev(const brcm_device_t *dev)
{
    if (dev != NULL && dev->profile != NULL &&
        dev->profile->chip_id == BRCM_CHIP_ID_4388) {
        return BRCM_BT_BAR2_OFFSET_4388;
    }
    return 0U;
}

/*
 * Compute a non-wrapping 32-bit-span DMA window [win_base, win_base + win_size]
 * for BCM4377/4378/4387/4388 BAR0_HOST_WINDOW and BAR2_RTI_WINDOW.
 *
 * Per Linux hci_bcm4377.c, the BT chip only supports DMA within a 32-bit window
 * [start, start + 0xFFFFFE00] (no 64-bit carry inside the window). Aligning
 * start down to the 4 GiB bank boundary (addr & ~0xFFFFFFFFULL) guarantees:
 *   - LO == 0, HI == (addr >> 32), SIZE == 0xFFFFFE00
 *   - LO + SIZE == 0xFFFFFE00 (ZERO 32-bit overflow!)
 *   - Exact match to upstream Linux [0, 0xFFFFFE00] whenever addr < 4 GiB
 *   - Covers the entire 4 GiB bank on 36-bit Apple Silicon M2 (0x8..0xB GiB*4)
 */
static void brcm_bt_compute_dma_window(uint64_t  addr,
                                       size_t    len,
                                       uint64_t *out_base,
                                       uint32_t *out_size)
{
    uint64_t bank_base = addr & ~0xFFFFFFFFULL;
    uint64_t off_in_bank = addr - bank_base;
    if (off_in_bank <= (uint64_t)BRCM_BT_DMA_MASK &&
        (uint64_t)len <= ((uint64_t)BRCM_BT_DMA_MASK - off_in_bank)) {
        *out_base = bank_base;
        *out_size = BRCM_BT_DMA_MASK;
        return;
    }

    /* Fallback if a caller places a buffer in the top 512 bytes of a 4 GiB bank:
     * align start down to 0x200 and cap size so LO + SIZE never overflows 32 bits. */
    uint64_t aligned = addr & ~0x1FFULL;
    uint32_t lo = (uint32_t)(aligned & 0xFFFFFFFFULL);
    uint32_t max_sz = (BRCM_BT_DMA_MASK > lo)
                          ? ((BRCM_BT_DMA_MASK - lo) & ~0x1FFU)
                          : 0x200U;
    *out_base = aligned;
    *out_size = max_sz;
}

static void brcm_bt_program_host_window(brcm_bt_pcie_t *bt, uint64_t addr, size_t len)
{
    uint64_t win_base = 0ULL;
    uint32_t win_size = BRCM_BT_DMA_MASK;
    brcm_bt_compute_dma_window(addr, len, &win_base, &win_size);

    bt->dev->ops->bar0_write32(bt->dev->ops_ctx, BRCM_BT_BAR0_HOST_WINDOW_LO,
                               (uint32_t)(win_base & 0xFFFFFFFFULL));
    bt->dev->ops->bar0_write32(bt->dev->ops_ctx, BRCM_BT_BAR0_HOST_WINDOW_HI,
                               (uint32_t)(win_base >> 32));
    bt->dev->ops->bar0_write32(bt->dev->ops_ctx, BRCM_BT_BAR0_HOST_WINDOW_SZ, win_size);
    /* Readback flush ensures posted BAR0 window writes land before BAR2/doorbell writes */
    (void)bt->dev->ops->bar0_read32(bt->dev->ops_ctx, BRCM_BT_BAR0_HOST_WINDOW_SZ);
    bt->host_win_base = win_base;
    bt->host_win_size = win_size;
}

static void brcm_bt_barrier(const brcm_bt_pcie_t *bt)
{
    if (bt->dev != NULL && bt->dev->ops != NULL && bt->dev->ops->barrier != NULL) {
        bt->dev->ops->barrier(bt->dev->ops_ctx);
    }
}

static void brcm_bt_stall_us(const brcm_bt_pcie_t *bt, uint32_t us)
{
    if (bt->dev != NULL && bt->dev->ops != NULL && bt->dev->ops->stall_us != NULL) {
        bt->dev->ops->stall_us(bt->dev->ops_ctx, us);
    }
}

static void brcm_bt_stall_ms(const brcm_bt_pcie_t *bt, uint32_t ms)
{
    brcm_bt_stall_us(bt, ms * 1000U);
}

static uint16_t brcm_bt_ring_used(uint16_t head, uint16_t tail, uint16_t depth)
{
    if (depth == 0U || head >= depth || tail >= depth) {
        return 0U;
    }
    if (head >= tail) {
        return (uint16_t)(head - tail);
    }
    return (uint16_t)(depth - tail + head);
}

static uint16_t brcm_bt_ring_free(uint16_t head, uint16_t tail, uint16_t depth)
{
    if (depth < 2U) {
        return 0U;
    }
    uint16_t used = brcm_bt_ring_used(head, tail, depth);
    if (used >= (uint16_t)(depth - 1U)) {
        return 0U;
    }
    return (uint16_t)((depth - 1U) - used);
}

/* ==========================================================================
 * Converged IPC Transfer Ring Enqueue & D2H Buffer Posting
 * ========================================================================== */

static brcm_status_t brcm_bt_xfer_enqueue(brcm_bt_pcie_t      *bt,
                                          brcm_bt_xfer_ring_t *ring,
                                          const uint8_t       *payload,
                                          uint16_t             payload_len,
                                          bool                 ring_db,
                                          uint16_t            *out_msg_id)
{
    if (bt == NULL || !bt->initialized || ring == NULL || ring->is_virtual ||
        ring->n_entries < 2U || ring->dma.vaddr == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (payload_len > 0U && payload == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Strictly bounds-check device consumer tail pointer before indexing */
    uint16_t hw_tail = brcm_bt_get_xfer_tail(bt, ring->ring_id);
    if (hw_tail >= ring->n_entries) {
        return BRCM_ERR_HW_FAULT;
    }
    ring->tail = hw_tail;

    if (brcm_bt_ring_free(ring->head, ring->tail, ring->n_entries) == 0U) {
        return BRCM_ERR_RING_FULL;
    }

    uint16_t slot_idx = ring->head;
    uint8_t *entry = (uint8_t *)ring->dma.vaddr + ((size_t)slot_idx * (size_t)ring->stride);
    brcm_memzero(entry, ring->stride);

    uint16_t msg_id = 0U;
    uint8_t  flags  = 0U;
    uint64_t mapped_iova = 0ULL;

    if (ring->mapped_payload_size > 0U && ring->mapped_dma.vaddr != NULL) {
        if (payload_len > ring->mapped_payload_size) {
            return BRCM_ERR_INVALID_ARG;
        }
        uint8_t *buf = (uint8_t *)ring->mapped_dma.vaddr +
                       ((size_t)slot_idx * (size_t)ring->mapped_payload_size);
        if (payload_len > 0U) {
            brcm_memcpy(buf, payload, payload_len);
        }
        mapped_iova = ring->mapped_dma.iova +
                      ((uint64_t)slot_idx * (uint64_t)ring->mapped_payload_size);
        flags  = (uint8_t)BRCM_BT_XFER_FLAG_MAPPED;
        msg_id = (uint16_t)(((uint16_t)ring->generation << 8) | (slot_idx & 0xFFU));
    } else {
        if (payload_len > ring->payload_size) {
            return BRCM_ERR_INVALID_ARG;
        }
        if (payload_len > 0U) {
            brcm_memcpy(entry + BRCM_BT_XFER_ENTRY_HDR_SIZE, payload, payload_len);
        }
        flags  = (uint8_t)BRCM_BT_XFER_FLAG_INLINE;
        /* Match Linux hci_bcm4377.c bcm4377_enqueue(): [15:8]=generation, [7:0]=slot (< n_entries) */
        msg_id = (uint16_t)(((uint16_t)ring->generation << 8) | (slot_idx & 0xFFU));
    }

    /*
     * Exact Linux struct bcm4377_xfer_ring_entry (0x10 bytes):
     *   [0]      flags (BIT(0)=MAPPED, BIT(1)=INLINE)
     *   [1..2]   len (LE16)
     *   [3]      _unk0
     *   [4..11]  payload (LE64 DMA IOVA when MAPPED, 0 when INLINE)
     *   [12..13] id (LE16 msg_id: [15:8]=generation, [7:0]=slot/id)
     *   [14..15] _unk1[2]
     */
    entry[0] = flags;
    brcm_put_le16(entry + 1U, payload_len);
    entry[3] = 0U;
    brcm_put_le64(entry + 4U, mapped_iova);
    brcm_put_le16(entry + 12U, msg_id);

    brcm_bt_barrier(bt);

    /*
     * Exact Linux hci_bcm4377.c bcm4377_enqueue():
     * BCM4377/4378/4387/4388 stop responding after going idle unless
     * BAR0_SLEEP_CONTROL_AWAKE is poked before advancing head & doorbell.
     * Guarded by bt->rti_booted so we never write 0x150 before RTI state 2.
     */
    if (bt->rti_booted && bt->dev != NULL && bt->dev->ops != NULL &&
        bt->dev->profile != NULL &&
        bt->dev->cur_bar0_win == bt->dev->profile->pcie2_core_base) {
        bt->dev->ops->bar0_write32(bt->dev->ops_ctx,
                                   BRCM_BT_BAR0_SLEEP_CONTROL,
                                   BRCM_BT_SLEEP_AWAKE);
    }

    ring->head = (uint16_t)((ring->head + 1U) % ring->n_entries);
    brcm_bt_set_xfer_head(bt, ring->ring_id, ring->head);
    brcm_bt_barrier(bt);

    if (out_msg_id != NULL) {
        *out_msg_id = msg_id;
    }

    /* Linux hci_bcm4377.c: if (!ring->sync) bcm4377_ring_doorbell(...) */
    if (ring_db && (!ring->is_sync || !bt->rti_booted)) {
        return brcm_bt_ring_doorbell(bt, ring->doorbell, ring->head);
    }
    return BRCM_OK;
}

static void brcm_bt_populate_d2h_buffers(brcm_bt_pcie_t *bt, brcm_bt_xfer_ring_t *ring)
{
    if (bt == NULL || ring == NULL || !ring->d2h_buffers_only ||
        ring->dma.vaddr == NULL || ring->mapped_dma.vaddr == NULL) {
        return;
    }
    for (uint16_t i = 0U; i < ring->n_entries; i++) {
        uint8_t *entry = (uint8_t *)ring->dma.vaddr + ((size_t)i * (size_t)ring->stride);
        brcm_memzero(entry, ring->stride);
        uint64_t buf_iova = ring->mapped_dma.iova +
                            ((uint64_t)i * (uint64_t)ring->mapped_payload_size);
        uint16_t raw_id = (uint16_t)(((uint16_t)ring->generation << 8) | (i & 0xFFU));
        entry[0] = (uint8_t)BRCM_BT_XFER_FLAG_MAPPED;
        brcm_put_le16(entry + 1U, ring->mapped_payload_size);
        entry[3] = 0U;
        brcm_put_le64(entry + 4U, buf_iova);
        brcm_put_le16(entry + 12U, raw_id);
    }
    brcm_bt_barrier(bt);
}

static void brcm_bt_prime_d2h_ring(brcm_bt_pcie_t *bt, brcm_bt_xfer_ring_t *ring)
{
    if (bt == NULL || ring == NULL || !ring->created || ring->n_entries < 2U) {
        return;
    }
    if (!ring->is_virtual && !ring->d2h_buffers_only) {
        return;
    }
    if (ring->d2h_buffers_only) {
        brcm_bt_populate_d2h_buffers(bt, ring);
    }
    /*
     * Exact Linux hci_bcm4377.c bcm4377_create_transfer_ring():
     * Advance xfer_ring_head to 0x0f (clamped to n_entries - 1 for small rings)
     * and ring doorbell so firmware has immediate D2H RX credits.
     */
    uint16_t init_head = (ring->n_entries > BRCM_BT_D2H_INIT_CREDITS)
                             ? (uint16_t)BRCM_BT_D2H_INIT_CREDITS
                             : (uint16_t)(ring->n_entries - 1U);
    ring->head = init_head;
    brcm_bt_set_xfer_head(bt, ring->ring_id, init_head);
    brcm_bt_barrier(bt);
    (void)brcm_bt_ring_doorbell(bt, ring->doorbell, init_head);
}

static void brcm_bt_advance_d2h_credits_batch(brcm_bt_pcie_t *bt,
                                              const uint16_t  credits[BRCM_BT_XFER_RING_ACTIVE_COUNT])
{
    if (bt == NULL || credits == NULL) {
        return;
    }

    bool any_credits = false;
    for (uint32_t r = 0U; r < BRCM_BT_XFER_RING_ACTIVE_COUNT; r++) {
        if (credits[r] > 0U) {
            brcm_bt_xfer_ring_t *ring = &bt->xfer_rings[r];
            if (ring->created && ring->n_entries >= 2U &&
                (ring->is_virtual || ring->d2h_buffers_only)) {
                any_credits = true;
                break;
            }
        }
    }
    if (!any_credits) {
        return;
    }

    /* Poke BAR0_SLEEP_CONTROL_AWAKE ONCE per drained batch instead of per packet */
    if (bt->rti_booted && bt->dev != NULL && bt->dev->ops != NULL &&
        bt->dev->profile != NULL &&
        bt->dev->cur_bar0_win == bt->dev->profile->pcie2_core_base) {
        bt->dev->ops->bar0_write32(bt->dev->ops_ctx,
                                   BRCM_BT_BAR0_SLEEP_CONTROL,
                                   BRCM_BT_SLEEP_AWAKE);
    }

    uint16_t new_heads[BRCM_BT_XFER_RING_ACTIVE_COUNT];
    bool ring_dirty[BRCM_BT_XFER_RING_ACTIVE_COUNT];
    for (uint32_t r = 0U; r < BRCM_BT_XFER_RING_ACTIVE_COUNT; r++) {
        new_heads[r]  = 0U;
        ring_dirty[r] = false;
        if (credits[r] == 0U) {
            continue;
        }
        brcm_bt_xfer_ring_t *ring = &bt->xfer_rings[r];
        if (!ring->created || ring->n_entries < 2U ||
            (!ring->is_virtual && !ring->d2h_buffers_only)) {
            continue;
        }
        uint16_t head = brcm_bt_get_xfer_head(bt, ring->ring_id);
        if (head >= ring->n_entries) {
            head = ring->head;
        }
        head = (uint16_t)(((uint32_t)head + (uint32_t)credits[r]) % (uint32_t)ring->n_entries);
        ring->head    = head;
        new_heads[r]  = head;
        ring_dirty[r] = true;
        brcm_bt_set_xfer_head(bt, ring->ring_id, head);
    }

    /* Single barrier before issuing batched BAR0 doorbells for updated D2H rings */
    brcm_bt_barrier(bt);

    for (uint32_t r = 0U; r < BRCM_BT_XFER_RING_ACTIVE_COUNT; r++) {
        if (ring_dirty[r]) {
            (void)brcm_bt_ring_doorbell(bt, bt->xfer_rings[r].doorbell, new_heads[r]);
        }
    }
}

/* ==========================================================================
 * Converged IPC Software Demux Queues (Fed by EVENT_HCI_ACL & EVENT_SCO)
 * ========================================================================== */

static bool brcm_bt_is_refreshable_adv_raw(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len < 3U) {
        return false;
    }
    if (data[0] == BRCM_HCI_EVT_LE_META) {
        uint8_t subevt = data[2];
        return (subevt == BRCM_HCI_LE_SUBEVT_ADV_REPORT ||
                subevt == BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT);
    }
    return false;
}

static bool brcm_bt_is_protected_evt_raw(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len < 2U) {
        return false;
    }
    uint8_t code = data[0];
    if (code == BRCM_HCI_EVT_CMD_COMPLETE ||
        code == BRCM_HCI_EVT_CMD_STATUS ||
        code == BRCM_HCI_EVT_INQUIRY_COMPLETE ||
        code == BRCM_HCI_EVT_INQUIRY_RESULT ||
        code == BRCM_HCI_EVT_INQUIRY_RSSI ||
        code == BRCM_HCI_EVT_EXT_INQUIRY_RESULT ||
        code == BRCM_HCI_EVT_CONN_COMPLETE ||
        code == BRCM_HCI_EVT_CONN_REQUEST ||
        code == BRCM_HCI_EVT_DISCONN_COMPLETE ||
        code == BRCM_HCI_EVT_AUTH_COMPLETE ||
        code == BRCM_HCI_EVT_REMOTE_NAME_CMPLT ||
        code == BRCM_HCI_EVT_ENCRYPT_CHANGE ||
        code == BRCM_HCI_EVT_NUM_COMPLETED_PKTS ||
        code == BRCM_HCI_EVT_PIN_CODE_REQ ||
        code == BRCM_HCI_EVT_LINK_KEY_REQ ||
        code == BRCM_HCI_EVT_LINK_KEY_NOTIF ||
        (code >= BRCM_HCI_EVT_IO_CAP_REQ && code <= BRCM_HCI_EVT_SIMPLE_PAIR_CMPLT)) {
        return true;
    }
    if (code == BRCM_HCI_EVT_LE_META) {
        return !brcm_bt_is_refreshable_adv_raw(data, len);
    }
    return false;
}

static void brcm_bt_evt_q_push(brcm_bt_pcie_t *bt, const uint8_t *data, uint16_t len)
{
    if (len == 0U || len > BRCM_BT_EVT_MAX_PAYLOAD) {
        return;
    }
    if (bt->evt_q_count >= BRCM_BT_EVT_Q_DEPTH) {
        /*
         * Under BLE advertising floods, NEVER drop or evict Command Complete/Status,
         * Classic Inquiry Results/Complete, Connection/Disconnection, Link Key,
         * SSP pairing, or Number-of-Completed-Packets events! First evict the oldest
         * refreshable BLE advertising report (0x3E/0x02 or 0x3E/0x0D); only if none
         * exist and the arriving event is protected, evict the oldest non-protected
         * event, while preserving strict FIFO order of all remaining entries.
         */
        uint16_t victim_off = BRCM_BT_EVT_Q_DEPTH;
        for (uint16_t off = 0U; off < bt->evt_q_count; off++) {
            uint16_t idx = (uint16_t)((bt->evt_q_tail + off) % BRCM_BT_EVT_Q_DEPTH);
            const brcm_bt_rx_evt_slot_t *cand = &bt->evt_q[idx];
            if (brcm_bt_is_refreshable_adv_raw(cand->data, cand->len)) {
                victim_off = off;
                break;
            }
        }
        if (victim_off >= bt->evt_q_count && brcm_bt_is_protected_evt_raw(data, len)) {
            for (uint16_t off = 0U; off < bt->evt_q_count; off++) {
                uint16_t idx = (uint16_t)((bt->evt_q_tail + off) % BRCM_BT_EVT_Q_DEPTH);
                const brcm_bt_rx_evt_slot_t *cand = &bt->evt_q[idx];
                if (!brcm_bt_is_protected_evt_raw(cand->data, cand->len)) {
                    victim_off = off;
                    break;
                }
            }
        }
        if (victim_off >= bt->evt_q_count) {
            bt->evt_drops++;
            return;
        }
        /* Shift any earlier protected events forward by 1 slot into victim */
        for (uint16_t k = victim_off; k > 0U; k--) {
            uint16_t dst_idx = (uint16_t)((bt->evt_q_tail + k) % BRCM_BT_EVT_Q_DEPTH);
            uint16_t src_idx = (uint16_t)((bt->evt_q_tail + k - 1U) % BRCM_BT_EVT_Q_DEPTH);
            brcm_memcpy(&bt->evt_q[dst_idx], &bt->evt_q[src_idx], sizeof(bt->evt_q[dst_idx]));
        }
        bt->evt_q_tail = (uint16_t)((bt->evt_q_tail + 1U) % BRCM_BT_EVT_Q_DEPTH);
        bt->evt_q_count--;
        bt->evt_evictions++;
    }
    brcm_bt_rx_evt_slot_t *s = &bt->evt_q[bt->evt_q_head];
    s->len = len;
    brcm_memcpy(s->data, data, len);
    bt->evt_q_head = (uint16_t)((bt->evt_q_head + 1U) % BRCM_BT_EVT_Q_DEPTH);
    bt->evt_q_count++;
}

static void brcm_bt_acl_q_push(brcm_bt_pcie_t *bt, const uint8_t *data, uint16_t len)
{
    if (len == 0U || len > BRCM_BT_ACL_MAX_PAYLOAD) {
        return;
    }
    if (bt->acl_q_count >= BRCM_BT_ACL_Q_DEPTH) {
        bt->acl_drops++;
        return;
    }
    brcm_bt_rx_acl_slot_t *s = &bt->acl_q[bt->acl_q_head];
    s->len = len;
    brcm_memcpy(s->data, data, len);
    bt->acl_q_head = (uint16_t)((bt->acl_q_head + 1U) % BRCM_BT_ACL_Q_DEPTH);
    bt->acl_q_count++;
}

static void brcm_bt_sco_q_push(brcm_bt_pcie_t *bt, const uint8_t *data, uint16_t len)
{
    if (len == 0U || len > BRCM_BT_SCO_MAX_PAYLOAD) {
        return;
    }
    if (bt->sco_q_count >= BRCM_BT_SCO_Q_DEPTH) {
        bt->sco_drops++;
        return;
    }
    brcm_bt_rx_sco_slot_t *s = &bt->sco_q[bt->sco_q_head];
    s->len = len;
    brcm_memcpy(s->data, data, len);
    bt->sco_q_head = (uint16_t)((bt->sco_q_head + 1U) % BRCM_BT_SCO_Q_DEPTH);
    bt->sco_q_count++;
}

/* ==========================================================================
 * Converged IPC Context Serialization & Ring Initialization
 * ========================================================================== */

static void brcm_bt_write_ipc_context(brcm_bt_pcie_t *bt)
{
    uint8_t *ctx = (uint8_t *)bt->ctx_dma.vaddr + BRCM_BT_CTX_DMA_CTX_OFF;
    uint64_t periph_iova = bt->ctx_dma.iova + BRCM_BT_CTX_DMA_PERIPH_OFF;
    uint64_t rstate_iova = bt->ctx_dma.iova + BRCM_BT_CTX_DMA_RSTATE_OFF;

    const brcm_bt_xfer_ring_t *ctrl_xfer = &bt->xfer_rings[BRCM_BT_XFER_RING_CONTROL];
    const brcm_bt_comp_ring_t *ctrl_comp = &bt->comp_rings[BRCM_BT_COMP_RING_ACK_CONTROL];

    brcm_memzero(ctx, BRCM_BT_IPC_CTX_SIZE);

    /* Exact Linux struct bcm4377_context (0x68 bytes) */
    brcm_put_le16(ctx + 0x00U, BRCM_BT_IPC_CTX_VERSION);
    brcm_put_le16(ctx + 0x02U, BRCM_BT_IPC_CTX_SIZE);
    brcm_put_le32(ctx + 0x04U, BRCM_BT_IPC_CAP_ENABLED);
    brcm_put_le64(ctx + 0x08U, periph_iova);

    /* Ring head/tail shared state DMA addresses */
    brcm_put_le64(ctx + 0x10U, rstate_iova + BRCM_BT_RSTATE_COMP_HEAD_OFF);
    brcm_put_le64(ctx + 0x18U, rstate_iova + BRCM_BT_RSTATE_XFER_TAIL_OFF);
    brcm_put_le64(ctx + 0x20U, rstate_iova + BRCM_BT_RSTATE_COMP_TAIL_OFF);
    brcm_put_le64(ctx + 0x28U, rstate_iova + BRCM_BT_RSTATE_XFER_HEAD_OFF);
    brcm_put_le16(ctx + 0x30U, BRCM_BT_N_COMPLETION_RINGS);
    brcm_put_le16(ctx + 0x32U, BRCM_BT_N_TRANSFER_RINGS);

    /* Control ring configuration */
    brcm_put_le64(ctx + 0x34U, ctrl_comp->dma.iova);
    brcm_put_le64(ctx + 0x3CU, ctrl_xfer->dma.iova);
    brcm_put_le16(ctx + 0x44U, ctrl_xfer->n_entries);
    brcm_put_le16(ctx + 0x46U, ctrl_comp->n_entries);
    brcm_put_le16(ctx + 0x48U, BRCM_BT_DOORBELL_CONTROL);
    brcm_put_le16(ctx + 0x4AU, BRCM_BT_DOORBELL_NONE);
    brcm_put_le16(ctx + 0x4CU, 0U); /* control_xfer_ring_msi */
    brcm_put_le16(ctx + 0x4EU, 0U); /* control_completion_ring_msi */
    ctx[0x50U] = 0U; /* control_xfer_ring_header_size */
    ctx[0x51U] = (uint8_t)(ctrl_xfer->payload_size / 4U); /* 52 / 4 = 13 */
    ctx[0x52U] = 0U; /* control_completion_ring_header_size */
    ctx[0x53U] = (uint8_t)(ctrl_comp->payload_size / 4U); /* 0 */
    /* [0x54..0x67] _unk0, _unk1, scratch_pad(0), scratch_pad_size(0), _unk3(0) */
}

static brcm_status_t brcm_bt_alloc_comp_ring(brcm_dma_pool_t     *dma_pool,
                                             brcm_bt_comp_ring_t *r,
                                             uint16_t             ring_id,
                                             uint16_t             n_entries,
                                             uint16_t             payload_size,
                                             uint16_t             intmod_delay)
{
    uint16_t aligned_pay = (uint16_t)((payload_size + 3U) & ~3U);
    uint16_t stride      = (uint16_t)(BRCM_BT_COMP_ENTRY_HDR_SIZE + aligned_pay);
    size_t   bytes       = (size_t)n_entries * (size_t)stride;

    brcm_status_t st = brcm_dma_pool_alloc(dma_pool, bytes, &r->dma);
    if (st != BRCM_OK) {
        return st;
    }

    r->ring_id      = ring_id;
    r->n_entries    = n_entries;
    r->payload_size = aligned_pay;
    r->stride       = stride;
    r->intmod_delay = intmod_delay;
    r->head         = 0U;
    r->tail         = 0U;
    r->acked_head   = 0U;
    r->created      = (ring_id == BRCM_BT_COMP_RING_ACK_CONTROL);
    return BRCM_OK;
}

static brcm_status_t brcm_bt_alloc_xfer_ring(brcm_dma_pool_t     *dma_pool,
                                             brcm_bt_xfer_ring_t *r,
                                             uint16_t             ring_id,
                                             uint16_t             doorbell,
                                             uint16_t             comp_ring_id,
                                             uint16_t             n_entries,
                                             uint16_t             payload_size,
                                             uint16_t             mapped_payload_size,
                                             bool                 d2h_buffers_only,
                                             bool                 is_virtual,
                                             bool                 is_sync)
{
    uint16_t aligned_pay = (uint16_t)((payload_size + 3U) & ~3U);
    uint16_t aligned_map = (uint16_t)((mapped_payload_size + 3U) & ~3U);
    uint16_t stride      = (uint16_t)(BRCM_BT_XFER_ENTRY_HDR_SIZE + aligned_pay);

    if (!is_virtual) {
        size_t desc_bytes = (size_t)n_entries * (size_t)stride;
        brcm_status_t st = brcm_dma_pool_alloc(dma_pool, desc_bytes, &r->dma);
        if (st != BRCM_OK) {
            return st;
        }
        if (aligned_map > 0U) {
            size_t map_bytes = (size_t)n_entries * (size_t)aligned_map;
            st = brcm_dma_pool_alloc(dma_pool, map_bytes, &r->mapped_dma);
            if (st != BRCM_OK) {
                return st;
            }
        }
    }

    uint16_t flags = 0U;
    if (is_virtual) {
        flags |= (uint16_t)BRCM_BT_XFER_RING_FLAG_VIRTUAL;
    }
    if (is_sync) {
        flags |= (uint16_t)BRCM_BT_XFER_RING_FLAG_SYNC;
    }

    r->ring_id             = ring_id;
    r->doorbell            = doorbell;
    r->completion_ring_id  = comp_ring_id;
    r->n_entries           = n_entries;
    r->payload_size        = aligned_pay;
    r->mapped_payload_size = aligned_map;
    r->stride              = stride;
    r->head                = 0U;
    r->tail                = 0U;
    r->flags               = flags;
    r->generation          = 0U;
    r->d2h_buffers_only    = d2h_buffers_only;
    r->is_virtual          = is_virtual;
    r->is_sync             = is_sync;
    r->created             = (ring_id == BRCM_BT_XFER_RING_CONTROL);
    return BRCM_OK;
}

void brcm_bt_default_config(brcm_bt_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    cfg->control_depth      = 32U;
    cfg->hci_depth          = 32U;
    cfg->acl_depth          = 32U;
    cfg->sco_depth          = 16U;
    cfg->enable_sco         = true;
    cfg->control_xfer_depth = 0U; /* 0 -> inherit control_depth */
}

brcm_status_t brcm_bt_init(brcm_bt_pcie_t         *bt,
                           brcm_device_t          *dev,
                           brcm_dma_pool_t        *dma_pool,
                           const brcm_bt_config_t *cfg)
{
    if (bt == NULL || dev == NULL || !dev->initialized || dma_pool == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (dev->profile->func != BRCM_FUNC_BT) {
        return BRCM_ERR_UNSUPPORTED;
    }

    brcm_bt_config_t local_cfg;
    if (cfg != NULL) {
        brcm_memcpy(&local_cfg, cfg, sizeof(local_cfg));
    } else {
        brcm_bt_default_config(&local_cfg);
    }

    if (local_cfg.control_depth < 4U || local_cfg.hci_depth < 4U ||
        local_cfg.acl_depth < 4U ||
        (local_cfg.enable_sco && local_cfg.sco_depth < 4U)) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_memzero(bt, sizeof(*bt));
    bt->dev         = dev;
    bt->bar2_offset = brcm_bt_bar2_offset_for_dev(dev);
    bt->sco_enabled = local_cfg.enable_sco;
    bt->next_msg_id = 1U;

    /* 1. Allocate 16 KiB DART-aligned Converged IPC context + peripheral_info + ring_state */
    brcm_status_t st = brcm_dma_pool_alloc(dma_pool, BRCM_DMA_GRANULE, &bt->ctx_dma);
    if (st != BRCM_OK) {
        return st;
    }

    /* 2. Allocate Completion Rings (exact Linux hci_bcm4377.c geometry & intmod_delay) */
    uint16_t hci_acl_depth = (uint16_t)(local_cfg.hci_depth + local_cfg.acl_depth);
    st = brcm_bt_alloc_comp_ring(dma_pool, &bt->comp_rings[BRCM_BT_COMP_RING_ACK_CONTROL],
                                 BRCM_BT_COMP_RING_ACK_CONTROL, local_cfg.control_depth,
                                 0U, 0U);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_bt_alloc_comp_ring(dma_pool, &bt->comp_rings[BRCM_BT_COMP_RING_ACK_HCI_ACL],
                                 BRCM_BT_COMP_RING_ACK_HCI_ACL, hci_acl_depth,
                                 0U, BRCM_BT_COMP_INTMOD_DELAY_HCI);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_bt_alloc_comp_ring(dma_pool, &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_HCI_ACL],
                                 BRCM_BT_COMP_RING_EVENT_HCI_ACL, hci_acl_depth,
                                 BRCM_BT_HCI_PAYLOAD_SIZE, BRCM_BT_COMP_INTMOD_DELAY_HCI);
    if (st != BRCM_OK) {
        return st;
    }
    if (local_cfg.enable_sco) {
        st = brcm_bt_alloc_comp_ring(dma_pool, &bt->comp_rings[BRCM_BT_COMP_RING_ACK_SCO],
                                     BRCM_BT_COMP_RING_ACK_SCO, local_cfg.sco_depth,
                                     0U, 0U);
        if (st != BRCM_OK) {
            return st;
        }
        st = brcm_bt_alloc_comp_ring(dma_pool, &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_SCO],
                                     BRCM_BT_COMP_RING_EVENT_SCO, local_cfg.sco_depth,
                                     BRCM_BT_SCO_PAYLOAD_SIZE, 0U);
        if (st != BRCM_OK) {
            return st;
        }
    }

    /* 3. Allocate Transfer Rings (exact Linux hci_bcm4377.c: HCI_D2H & SCO_D2H are VIRTUAL!) */
    uint16_t ctrl_xfer_depth = (local_cfg.control_xfer_depth >= 4U && local_cfg.control_xfer_depth <= 256U)
                                   ? local_cfg.control_xfer_depth
                                   : local_cfg.control_depth;
    st = brcm_bt_alloc_xfer_ring(dma_pool, &bt->xfer_rings[BRCM_BT_XFER_RING_CONTROL],
                                 BRCM_BT_XFER_RING_CONTROL, BRCM_BT_DOORBELL_CONTROL,
                                 BRCM_BT_COMP_RING_ACK_CONTROL, ctrl_xfer_depth,
                                 BRCM_BT_CTRL_PAYLOAD_SIZE, 0U, false, false, false);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_bt_alloc_xfer_ring(dma_pool, &bt->xfer_rings[BRCM_BT_XFER_RING_HCI_H2D],
                                 BRCM_BT_XFER_RING_HCI_H2D, BRCM_BT_DOORBELL_HCI_H2D,
                                 BRCM_BT_COMP_RING_ACK_HCI_ACL, local_cfg.hci_depth,
                                 BRCM_BT_HCI_PAYLOAD_SIZE, 0U, false, false, false);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_bt_alloc_xfer_ring(dma_pool, &bt->xfer_rings[BRCM_BT_XFER_RING_HCI_D2H],
                                 BRCM_BT_XFER_RING_HCI_D2H, BRCM_BT_DOORBELL_HCI_D2H,
                                 BRCM_BT_COMP_RING_EVENT_HCI_ACL, local_cfg.hci_depth,
                                 0U, 0U, false, true, false);
    if (st != BRCM_OK) {
        return st;
    }
    if (local_cfg.enable_sco) {
        st = brcm_bt_alloc_xfer_ring(dma_pool, &bt->xfer_rings[BRCM_BT_XFER_RING_SCO_H2D],
                                     BRCM_BT_XFER_RING_SCO_H2D, BRCM_BT_DOORBELL_SCO,
                                     BRCM_BT_COMP_RING_ACK_SCO, local_cfg.sco_depth,
                                     BRCM_BT_SCO_PAYLOAD_SIZE, 0U, false, false, true);
        if (st != BRCM_OK) {
            return st;
        }
        st = brcm_bt_alloc_xfer_ring(dma_pool, &bt->xfer_rings[BRCM_BT_XFER_RING_SCO_D2H],
                                     BRCM_BT_XFER_RING_SCO_D2H, BRCM_BT_DOORBELL_SCO,
                                     BRCM_BT_COMP_RING_EVENT_SCO, local_cfg.sco_depth,
                                     0U, 0U, false, true, true);
        if (st != BRCM_OK) {
            return st;
        }
    }
    st = brcm_bt_alloc_xfer_ring(dma_pool, &bt->xfer_rings[BRCM_BT_XFER_RING_ACL_H2D],
                                 BRCM_BT_XFER_RING_ACL_H2D, BRCM_BT_DOORBELL_ACL_H2D,
                                 BRCM_BT_COMP_RING_ACK_HCI_ACL, local_cfg.acl_depth,
                                 0U, BRCM_BT_ACL_PAYLOAD_SIZE, false, false, false);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_bt_alloc_xfer_ring(dma_pool, &bt->xfer_rings[BRCM_BT_XFER_RING_ACL_D2H],
                                 BRCM_BT_XFER_RING_ACL_D2H, BRCM_BT_DOORBELL_ACL_D2H,
                                 BRCM_BT_COMP_RING_EVENT_HCI_ACL, local_cfg.acl_depth,
                                 0U, BRCM_BT_ACL_PAYLOAD_SIZE, true, false, false);
    if (st != BRCM_OK) {
        return st;
    }

    /* 4. Populate 0x68-byte Broadcom Converged IPC context structure in ctx_dma */
    brcm_bt_write_ipc_context(bt);
    brcm_bt_barrier(bt);

    /* 5. Ensure PCIe config space windows + SUBSYSTEM_CTRL BIT(16) are programmed */
    if (dev->cur_bar0_win != dev->profile->pcie2_core_base) {
        st = brcm_bt_program_windows(dev);
        if (st != BRCM_OK) {
            return st;
        }
    }

    /*
     * 6. Program non-wrapping 4 GiB-bank BAR0 HOST_WINDOW_{LO,HI,SZ} (0x590..0x598)
     *    covering ctx_dma.iova.
     *    CRITICAL (Apple M2 BootROM & SError safety):
     *      - NEVER write BAR0_SLEEP_CONTROL (0x150) before RTI state 2!
     *      - NEVER write BAR2_CONTEXT_ADDR_LO/HI before RTI state 1 (it lives next
     *        to BAR2_BOOTSTAGE at 0x200450/0x20048C inside BootROM shared RAM!).
     */
    brcm_bt_program_host_window(bt, bt->ctx_dma.iova, BRCM_DMA_GRANULE);
    brcm_bt_barrier(bt);

    bt->state       = BRCM_BT_STATE_INIT;
    bt->initialized = true;
    return BRCM_OK;
}

brcm_status_t brcm_bt_shutdown(brcm_bt_pcie_t *bt)
{
    if (bt == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (!bt->initialized || bt->dev == NULL || bt->dev->ops == NULL) {
        return BRCM_OK;
    }

    if (bt->rings_ready) {
        (void)brcm_bt_teardown_rings(bt, 50U);
    }

    if (bt->dev->initialized && bt->dev->profile != NULL &&
        bt->dev->cur_bar0_win == bt->dev->profile->pcie2_core_base) {
        if (bt->rti_booted || bt->state == BRCM_BT_STATE_READY ||
            bt->state == BRCM_BT_STATE_RINGS_READY) {
            bt->dev->ops->bar0_write32(bt->dev->ops_ctx, BRCM_BT_BAR0_SLEEP_CONTROL,
                                       BRCM_BT_SLEEP_QUIESCE);
        }
        bt->dev->ops->bar0_write32(bt->dev->ops_ctx, BRCM_BT_BAR0_HOST_WINDOW_SZ, 0U);
        bt->dev->ops->bar0_write32(bt->dev->ops_ctx, BRCM_BT_BAR0_HOST_WINDOW_LO, 0U);
        bt->dev->ops->bar0_write32(bt->dev->ops_ctx, BRCM_BT_BAR0_HOST_WINDOW_HI, 0U);
        brcm_bt_barrier(bt);
    }

    bt->rings_ready = false;
    bt->state       = BRCM_BT_STATE_UNINIT;
    bt->initialized = false;
    return BRCM_OK;
}

brcm_status_t brcm_bt_suspend_retain(brcm_bt_pcie_t *bt)
{
    if (bt == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (!bt->initialized || !bt->rings_ready || !bt->rti_booted ||
        bt->dev == NULL || !bt->dev->initialized || bt->dev->ops == NULL ||
        bt->dev->profile == NULL) {
        return BRCM_ERR_NOT_READY;
    }
    if (bt->dev->cur_bar0_win != bt->dev->profile->pcie2_core_base) {
        return BRCM_ERR_NOT_READY;
    }

    /* Quiesce BT core while preserving Converged IPC rings and BAR0 host windows for warm D0 resume */
    bt->dev->ops->bar0_write32(bt->dev->ops_ctx,
                               BRCM_BT_BAR0_SLEEP_CONTROL,
                               BRCM_BT_SLEEP_QUIESCE);
    brcm_bt_barrier(bt);
    return BRCM_OK;
}

brcm_status_t brcm_bt_resume_check(brcm_bt_pcie_t *bt)
{
    if (bt == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (!bt->initialized || !bt->rings_ready || !bt->rti_booted ||
        bt->dev == NULL || !bt->dev->initialized || bt->dev->ops == NULL ||
        bt->dev->profile == NULL) {
        return BRCM_ERR_NOT_READY;
    }

    /* 1. Verify PCIe config space liveness (reject 0xFFFFFFFF link-down reads) */
    uint32_t vid_did = bt->dev->ops->cfg_read32(bt->dev->ops_ctx, BRCM_PCI_CFG_VENDOR_DEVICE_ID);
    if (vid_did == 0xFFFFFFFFU || (vid_did & 0xFFFFU) != BRCM_PCI_VENDOR_ID) {
        return BRCM_ERR_NOT_READY;
    }

    /* 2. Re-verify BAR0/BAR2 PCIe config windows (reprogramming if host bridge reset them) */
    brcm_status_t st = brcm_bt_verify_windows(bt);
    if (st != BRCM_OK) {
        return BRCM_ERR_NOT_READY;
    }

    /* 3. Verify firmware RTI is still alive at bootstage 2 / RTI 2 in BAR2 */
    uint32_t bootstage = 0U;
    uint32_t rti_status = 0U;
    st = brcm_bt_read_boot_status(bt, &bootstage, &rti_status);
    if (st != BRCM_OK || bootstage != 2U || rti_status != 2U) {
        return BRCM_ERR_NOT_READY;
    }

    /* 4. Unquiesce and wake BT core cleanly */
    bt->dev->ops->bar0_write32(bt->dev->ops_ctx,
                               BRCM_BT_BAR0_SLEEP_CONTROL,
                               BRCM_BT_SLEEP_UNQUIESCE);
    brcm_bt_barrier(bt);
    bt->dev->ops->bar0_write32(bt->dev->ops_ctx,
                               BRCM_BT_BAR0_SLEEP_CONTROL,
                               BRCM_BT_SLEEP_AWAKE);
    brcm_bt_barrier(bt);
    return BRCM_OK;
}

/* ==========================================================================
 * Converged IPC Doorbell (BAR0 0x0174) & DIRQL-Safe MSI Inspection
 * ========================================================================== */

brcm_status_t brcm_bt_ring_doorbell(brcm_bt_pcie_t *bt, uint16_t doorbell, uint16_t val)
{
    if (bt == NULL || !bt->initialized || doorbell == BRCM_BT_DOORBELL_NONE) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (bt->dev == NULL || !bt->dev->initialized || bt->dev->ops == NULL ||
        bt->dev->profile == NULL ||
        bt->dev->cur_bar0_win != bt->dev->profile->pcie2_core_base) {
        return BRCM_ERR_NOT_READY;
    }

    /*
     * Exact Linux hci_bcm4377.c bcm4377_ring_doorbell():
     *   [31:16] = val (new head index)
     *   [15:8]  = doorbell index
     *   [5]     = BCM4377_BAR0_DOORBELL_RING (BIT(5) = 0x20)
     */
    uint32_t db = ((uint32_t)val << BRCM_BT_BAR0_DOORBELL_VALUE_SHIFT) |
                  ((uint32_t)(doorbell & 0xFFU) << BRCM_BT_BAR0_DOORBELL_IDX_SHIFT) |
                  BRCM_BT_BAR0_DOORBELL_RING;
    bt->dev->ops->bar0_write32(bt->dev->ops_ctx, BRCM_BT_BAR0_DOORBELL, db);
    brcm_bt_barrier(bt);
    bt->doorbell_count++;
    return BRCM_OK;
}

bool brcm_bt_has_pending_completions(const brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized || bt->ctx_dma.vaddr == NULL) {
        return false;
    }

    brcm_bt_barrier(bt);

    if (bt->evt_q_count > 0U || bt->acl_q_count > 0U ||
        (bt->sco_enabled && bt->sco_q_count > 0U)) {
        return true;
    }

    for (uint16_t i = 0U; i < BRCM_BT_COMP_RING_ACTIVE_COUNT; i++) {
        const brcm_bt_comp_ring_t *c = &bt->comp_rings[i];
        if (!c->created || c->n_entries < 2U || c->dma.vaddr == NULL) {
            continue;
        }
        if (!bt->sco_enabled &&
            (i == BRCM_BT_COMP_RING_ACK_SCO || i == BRCM_BT_COMP_RING_EVENT_SCO)) {
            continue;
        }
        uint16_t hw_h = brcm_bt_get_comp_head(bt, c->ring_id);
        if (hw_h < c->n_entries && hw_h != c->tail) {
            return true;
        }
    }
    return false;
}

uint32_t brcm_bt_msi_ack(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized || bt->dev == NULL ||
        bt->dev->ops == NULL || bt->ctx_dma.vaddr == NULL) {
        return 0U;
    }

    /*
     * BCM4377/BCM4378/BCM4387 PCIe MSI is edge-triggered: completion state lives
     * exclusively in host DMA ring_state completion_ring_head[], ZERO MMIO reads!
     */
    brcm_bt_barrier(bt);

    uint32_t mask = 0U;

    /* Check ACK_CONTROL (0) */
    {
        brcm_bt_comp_ring_t *c = &bt->comp_rings[BRCM_BT_COMP_RING_ACK_CONTROL];
        if (c->n_entries >= 2U) {
            uint16_t hw_h = brcm_bt_get_comp_head(bt, c->ring_id);
            if (hw_h < c->n_entries && hw_h != c->tail && hw_h != c->acked_head) {
                c->acked_head = hw_h;
                mask |= BRCM_BT_MSI_CTRL_ACK_PENDING;
            }
        }
    }

    /* Check EVENT_HCI_ACL (2) */
    {
        brcm_bt_comp_ring_t *c = &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_HCI_ACL];
        if (c->n_entries >= 2U) {
            uint16_t hw_h = brcm_bt_get_comp_head(bt, c->ring_id);
            if (hw_h < c->n_entries && hw_h != c->tail && hw_h != c->acked_head) {
                c->acked_head = hw_h;
                mask |= (BRCM_BT_MSI_EVT_PENDING | BRCM_BT_MSI_ACL_RX_PENDING);
            }
        }
    }

    /* Check EVENT_SCO (4) */
    if (bt->sco_enabled) {
        brcm_bt_comp_ring_t *c = &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_SCO];
        if (c->n_entries >= 2U) {
            uint16_t hw_h = brcm_bt_get_comp_head(bt, c->ring_id);
            if (hw_h < c->n_entries && hw_h != c->tail && hw_h != c->acked_head) {
                c->acked_head = hw_h;
                mask |= BRCM_BT_MSI_SCO_RX_PENDING;
            }
        }
    }

    if (bt->evt_q_count > 0U) {
        mask |= BRCM_BT_MSI_EVT_PENDING;
    }
    if (bt->acl_q_count > 0U) {
        mask |= BRCM_BT_MSI_ACL_RX_PENDING;
    }
    if (bt->sco_q_count > 0U) {
        mask |= BRCM_BT_MSI_SCO_RX_PENDING;
    }

    return mask;
}

/* ==========================================================================
 * Converged IPC Core Control Ring (CREATE / DESTROY Transfer & Comp Rings)
 * ========================================================================== */

static brcm_status_t brcm_bt_send_ctrl_msg_wait(brcm_bt_pcie_t *bt,
                                                const uint8_t   msg[BRCM_BT_CONTROL_MSG_SIZE],
                                                uint32_t        timeout_ms)
{
    brcm_bt_xfer_ring_t *ctrl_xfer = &bt->xfer_rings[BRCM_BT_XFER_RING_CONTROL];
    brcm_bt_comp_ring_t *ctrl_comp = &bt->comp_rings[BRCM_BT_COMP_RING_ACK_CONTROL];

    uint16_t msg_id = 0U;
    brcm_status_t st = brcm_bt_xfer_enqueue(bt, ctrl_xfer, msg,
                                            BRCM_BT_CONTROL_MSG_SIZE, true, &msg_id);
    if (st != BRCM_OK) {
        return st;
    }
    bt->ctrl_msgs_sent++;

    uint32_t limit_ms = (timeout_ms == 0U) ? BRCM_BT_CTRL_TIMEOUT_MS : timeout_ms;
    /* Fast busy-poll for first 2 ms (control ACKs complete in <1 ms on real hardware),
     * then sleep in 5 ms steps so Windows 15.6 ms timer ticks stay well-bounded. */
    uint32_t elapsed_ms = 0U;
    uint32_t fast_polls = 0U;
    while (elapsed_ms < limit_ms) {
        uint16_t hw_head = brcm_bt_get_comp_head(bt, ctrl_comp->ring_id);
        if (hw_head >= ctrl_comp->n_entries) {
            return BRCM_ERR_HW_FAULT;
        }
        ctrl_comp->head = hw_head;

        if (ctrl_comp->tail != ctrl_comp->head) {
            /* dma_rmb(): prevent ARM64 speculative read of entry before hw_head load */
            brcm_bt_barrier(bt);
        }

        while (ctrl_comp->tail != ctrl_comp->head) {
            const uint8_t *entry = (const uint8_t *)ctrl_comp->dma.vaddr +
                                   ((size_t)ctrl_comp->tail * (size_t)ctrl_comp->stride);
            uint16_t ack_ring_id = brcm_get_le16(entry + 2U);
            uint16_t ack_msg_id  = brcm_get_le16(entry + 4U);

            uint16_t old_tail = ctrl_comp->tail;
            ctrl_comp->tail = (uint16_t)((ctrl_comp->tail + 1U) % ctrl_comp->n_entries);
            if (ctrl_comp->acked_head == old_tail) {
                ctrl_comp->acked_head = ctrl_comp->tail;
            }
            brcm_bt_set_comp_tail(bt, ctrl_comp->ring_id, ctrl_comp->tail);
            brcm_bt_barrier(bt);
            bt->ctrl_acks_rcvd++;

            if (ack_ring_id == BRCM_BT_XFER_RING_CONTROL && ack_msg_id == msg_id) {
                return BRCM_OK;
            }
        }
        if (fast_polls < 20U) {
            brcm_bt_stall_us(bt, 100U);
            fast_polls++;
            if (fast_polls == 20U) {
                elapsed_ms += 2U;
            }
        } else {
            uint32_t step = (limit_ms - elapsed_ms < 5U) ? (limit_ms - elapsed_ms) : 5U;
            brcm_bt_stall_ms(bt, step);
            elapsed_ms += step;
        }
    }

    return BRCM_ERR_TIMEOUT;
}

static brcm_status_t brcm_bt_create_comp_ring_cmd(brcm_bt_pcie_t      *bt,
                                                  brcm_bt_comp_ring_t *r,
                                                  uint32_t             timeout_ms)
{
    /*
     * Exact Linux struct bcm4377_create_completion_ring_msg (52 = 0x34 bytes):
     *   [0]      msg_type = 2 (CREATE_COMPLETION_RING)
     *   [1]      header_size = 0
     *   [2]      footer_size = payload_size / 4
     *   [3]      _unk0 = 0
     *   [4..5]   id
     *   [6..7]   id_again
     *   [8..15]  ring_iova (64-bit)
     *   [16..17] n_elements
     *   [18..21] unk = 0xFFFFFFFF (mandatory in hci_bcm4377.c!)
     *   [22..27] _unk1[6] = 0
     *   [28..29] msi = 0
     *   [30..31] intmod_delay (1000 for HCI/ACL rings, 0 for SCO)
     *   [32..35] intmod_bytes = 0xFFFFFFFF (mandatory in hci_bcm4377.c!)
     *   [36..37] _unk2 = 0
     *   [38..41] _unk3 = 0
     *   [42..51] _unk4[10] = 0
     */
    if (r->dma.vaddr != NULL) {
        brcm_memzero(r->dma.vaddr, (size_t)r->n_entries * (size_t)r->stride);
    }
    uint8_t msg[BRCM_BT_CONTROL_MSG_SIZE];
    brcm_memzero(msg, sizeof(msg));
    msg[0] = (uint8_t)BRCM_BT_CTRL_MSG_CREATE_COMP;
    msg[1] = 0U;
    msg[2] = (uint8_t)(r->payload_size / 4U);
    brcm_put_le16(msg + 4U, r->ring_id);
    brcm_put_le16(msg + 6U, r->ring_id);
    brcm_put_le64(msg + 8U, r->dma.iova);
    brcm_put_le16(msg + 16U, r->n_entries);
    brcm_put_le32(msg + 18U, BRCM_BT_COMP_UNK_DEF);
    brcm_put_le16(msg + 30U, r->intmod_delay);
    brcm_put_le32(msg + 32U, BRCM_BT_COMP_INTMOD_BYTES_DEF);

    brcm_status_t st = brcm_bt_send_ctrl_msg_wait(bt, msg, timeout_ms);
    if (st == BRCM_OK) {
        r->created = true;
    } else {
        bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_CREATE_COMP;
        bt->last_fail_ring  = r->ring_id;
    }
    return st;
}

static brcm_status_t brcm_bt_create_xfer_ring_cmd(brcm_bt_pcie_t      *bt,
                                                  brcm_bt_xfer_ring_t *r,
                                                  uint32_t             timeout_ms)
{
    /*
     * Exact Linux struct bcm4377_create_transfer_ring_msg (52 = 0x34 bytes):
     *   [0]      msg_type = 1 (CREATE_XFER_RING)
     *   [1]      header_size = 0
     *   [2]      footer_size = payload_size / 4
     *   [3]      _unk0 = 0
     *   [4..5]   ring_id
     *   [6..7]   ring_id_again
     *   [8..15]  ring_iova (64-bit; 0 for VIRTUAL rings HCI_D2H & SCO_D2H)
     *   [16..23] _unk1[8] = 0
     *   [24..25] n_elements
     *   [26..27] completion_ring_id
     *   [28..29] doorbell
     *   [30..31] flags (VIRTUAL=BIT(7), SYNC=BIT(8))
     *   [32..51] _unk2[20] = 0
     */
    r->head = 0U;
    r->tail = 0U;
    r->generation++;
    brcm_bt_set_xfer_head(bt, r->ring_id, 0U);
    brcm_bt_set_xfer_tail(bt, r->ring_id, 0U);
    brcm_bt_barrier(bt);

    uint8_t msg[BRCM_BT_CONTROL_MSG_SIZE];
    brcm_memzero(msg, sizeof(msg));
    msg[0] = (uint8_t)BRCM_BT_CTRL_MSG_CREATE_XFER;
    msg[1] = 0U;
    msg[2] = (uint8_t)(r->payload_size / 4U);
    brcm_put_le16(msg + 4U, r->ring_id);
    brcm_put_le16(msg + 6U, r->ring_id);
    brcm_put_le64(msg + 8U, r->is_virtual ? 0ULL : r->dma.iova);
    brcm_put_le16(msg + 24U, r->n_entries);
    brcm_put_le16(msg + 26U, r->completion_ring_id);
    brcm_put_le16(msg + 28U, r->doorbell);
    brcm_put_le16(msg + 30U, r->flags);

    brcm_status_t st = brcm_bt_send_ctrl_msg_wait(bt, msg, timeout_ms);
    if (st == BRCM_OK) {
        r->created = true;
        /* Exact Linux hci_bcm4377.c: immediately prime D2H rings (virtual or buffered) */
        if (r->is_virtual || r->d2h_buffers_only) {
            brcm_bt_prime_d2h_ring(bt, r);
        }
    } else {
        bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_CREATE_XFER;
        bt->last_fail_ring  = r->ring_id;
    }
    return st;
}

static brcm_status_t brcm_bt_destroy_ring_cmd(brcm_bt_pcie_t *bt,
                                              uint8_t         msg_type,
                                              uint16_t        ring_id,
                                              uint32_t        timeout_ms)
{
    uint8_t msg[BRCM_BT_CONTROL_MSG_SIZE];
    brcm_memzero(msg, sizeof(msg));
    msg[0] = msg_type;
    brcm_put_le16(msg + 2U, ring_id);
    return brcm_bt_send_ctrl_msg_wait(bt, msg, timeout_ms);
}

brcm_status_t brcm_bt_setup_rings(brcm_bt_pcie_t *bt, uint32_t timeout_ms)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }

    brcm_status_t wst = brcm_bt_verify_windows(bt);
    if (wst != BRCM_OK) {
        return wst;
    }

    /* For non-RTI / legacy callers that skip brcm_bt_rti_boot(), ensure BAR2 context
     * pointer is programmed before sending Control Ring messages. */
    if (!bt->rti_booted && bt->dev != NULL && bt->dev->ops != NULL &&
        bt->dev->bar2_size >= (bt->bar2_offset + BRCM_BT_BAR2_MIN_RTI_SIZE)) {
        bt->dev->ops->bar2_write32(bt->dev->ops_ctx,
                                   bt->bar2_offset + BRCM_BT_BAR2_CONTEXT_ADDR_LO,
                                   (uint32_t)(bt->ctx_dma.iova & 0xFFFFFFFFU));
        bt->dev->ops->bar2_write32(bt->dev->ops_ctx,
                                   bt->bar2_offset + BRCM_BT_BAR2_CONTEXT_ADDR_HI,
                                   (uint32_t)(bt->ctx_dma.iova >> 32));
        brcm_bt_barrier(bt);
    }

    brcm_status_t st;

    /* 1. Create completion rings first so transfer rings can bind to them (Linux order) */
    st = brcm_bt_create_comp_ring_cmd(bt, &bt->comp_rings[BRCM_BT_COMP_RING_ACK_HCI_ACL], timeout_ms);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_bt_create_comp_ring_cmd(bt, &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_HCI_ACL], timeout_ms);
    if (st != BRCM_OK) {
        return st;
    }
    if (bt->sco_enabled) {
        st = brcm_bt_create_comp_ring_cmd(bt, &bt->comp_rings[BRCM_BT_COMP_RING_ACK_SCO], timeout_ms);
        if (st != BRCM_OK) {
            return st;
        }
        st = brcm_bt_create_comp_ring_cmd(bt, &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_SCO], timeout_ms);
        if (st != BRCM_OK) {
            return st;
        }
    }

    /* 2. Create transfer rings in exact Linux hci_bcm4377.c bcm4377_hci_open() order:
     *    HCI_H2D(1) -> HCI_D2H(2, VIRTUAL) -> SCO_H2D(3, SYNC) -> SCO_D2H(4, VIRTUAL|SYNC)
     *    -> ACL_H2D(5) -> ACL_D2H(6, D2H_BUFFERS_ONLY). Each D2H ring is primed on create. */
    st = brcm_bt_create_xfer_ring_cmd(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_HCI_H2D], timeout_ms);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_bt_create_xfer_ring_cmd(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_HCI_D2H], timeout_ms);
    if (st != BRCM_OK) {
        return st;
    }
    if (bt->sco_enabled) {
        st = brcm_bt_create_xfer_ring_cmd(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_SCO_H2D], timeout_ms);
        if (st != BRCM_OK) {
            return st;
        }
        st = brcm_bt_create_xfer_ring_cmd(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_SCO_D2H], timeout_ms);
        if (st != BRCM_OK) {
            return st;
        }
    }
    st = brcm_bt_create_xfer_ring_cmd(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_ACL_H2D], timeout_ms);
    if (st != BRCM_OK) {
        return st;
    }
    st = brcm_bt_create_xfer_ring_cmd(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_ACL_D2H], timeout_ms);
    if (st != BRCM_OK) {
        return st;
    }

    bt->rings_ready = true;
    bt->state       = BRCM_BT_STATE_RINGS_READY;
    return BRCM_OK;
}

brcm_status_t brcm_bt_teardown_rings(brcm_bt_pcie_t *bt, uint32_t timeout_ms)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }

    /* Destroy transfer rings in reverse Linux bcm4377_hci_close() order first */
    static const uint16_t kXferOrder[] = {
        BRCM_BT_XFER_RING_ACL_D2H,
        BRCM_BT_XFER_RING_ACL_H2D,
        BRCM_BT_XFER_RING_SCO_D2H,
        BRCM_BT_XFER_RING_SCO_H2D,
        BRCM_BT_XFER_RING_HCI_D2H,
        BRCM_BT_XFER_RING_HCI_H2D
    };
    for (size_t i = 0U; i < (sizeof(kXferOrder) / sizeof(kXferOrder[0])); i++) {
        brcm_bt_xfer_ring_t *r = &bt->xfer_rings[kXferOrder[i]];
        if (r->created) {
            (void)brcm_bt_destroy_ring_cmd(bt, BRCM_BT_CTRL_MSG_DESTROY_XFER,
                                           r->ring_id, timeout_ms);
            r->created = false;
        }
    }

    /* Then destroy completion rings */
    static const uint16_t kCompOrder[] = {
        BRCM_BT_COMP_RING_EVENT_SCO,
        BRCM_BT_COMP_RING_ACK_SCO,
        BRCM_BT_COMP_RING_EVENT_HCI_ACL,
        BRCM_BT_COMP_RING_ACK_HCI_ACL
    };
    for (size_t i = 0U; i < (sizeof(kCompOrder) / sizeof(kCompOrder[0])); i++) {
        brcm_bt_comp_ring_t *c = &bt->comp_rings[kCompOrder[i]];
        if (c->created) {
            (void)brcm_bt_destroy_ring_cmd(bt, BRCM_BT_CTRL_MSG_DESTROY_COMP,
                                           c->ring_id, timeout_ms);
            c->created = false;
        }
    }

    bt->rings_ready = false;
    return BRCM_OK;
}

/* ==========================================================================
 * Converged IPC Completion Ring Poller & Demultiplexer
 * ========================================================================== */

static uint32_t brcm_bt_drain_ack_ring(brcm_bt_pcie_t *bt, brcm_bt_comp_ring_t *c)
{
    if (c->n_entries < 2U || c->dma.vaddr == NULL) {
        return 0U;
    }

    brcm_bt_barrier(bt);
    uint16_t hw_head = brcm_bt_get_comp_head(bt, c->ring_id);
    if (hw_head >= c->n_entries) {
        return 0U;
    }
    c->head = hw_head;

    uint32_t drained = 0U;
    while (c->tail != c->head && drained < c->n_entries) {
        uint16_t old_tail = c->tail;
        c->tail = (uint16_t)((c->tail + 1U) % c->n_entries);
        if (c->acked_head == old_tail) {
            c->acked_head = c->tail;
        }
        drained++;
        bt->tx_acks_rcvd++;
    }
    if (drained > 0U) {
        brcm_bt_set_comp_tail(bt, c->ring_id, c->tail);
        brcm_bt_barrier(bt);
    }
    return drained;
}

static uint32_t brcm_bt_drain_event_ring(brcm_bt_pcie_t *bt, brcm_bt_comp_ring_t *c)
{
    if (c->n_entries < 2U || c->dma.vaddr == NULL) {
        return 0U;
    }

    uint16_t hw_head = brcm_bt_get_comp_head(bt, c->ring_id);
    if (hw_head >= c->n_entries) {
        return 0U;
    }
    c->head = hw_head;
    if (c->tail == c->head) {
        return 0U;
    }

    /* Single dma_rmb() before consuming the entire available completion batch */
    brcm_bt_barrier(bt);

    uint16_t d2h_credits[BRCM_BT_XFER_RING_ACTIVE_COUNT];
    for (uint32_t r = 0U; r < BRCM_BT_XFER_RING_ACTIVE_COUNT; r++) {
        d2h_credits[r] = 0U;
    }

    uint32_t drained = 0U;
    while (c->tail != c->head && drained < c->n_entries) {
        const uint8_t *entry = (const uint8_t *)c->dma.vaddr +
                               ((size_t)c->tail * (size_t)c->stride);
        /*
         * Exact Linux struct bcm4377_completion_ring_entry (0x10 bytes):
         *   [0]      flags (BIT(0)=PAYLOAD_MAPPED, BIT(1)=PAYLOAD_IN_FOOTER)
         *   [1]      _unk0
         *   [2..3]   ring_id (source D2H transfer ring ID)
         *   [4..5]   msg_id ([15:8]=generation, [7:0]=slot ID, or 0xFFFF inline)
         *   [6..9]   len (payload length in bytes)
         *   [10..15] _unk1[6]
         *   [16..]   inline footer payload (up to c->payload_size bytes)
         */
        uint8_t  flags   = entry[0];
        uint16_t ring_id = brcm_get_le16(entry + 2U);
        uint16_t msg_id  = brcm_get_le16(entry + 4U);
        uint32_t pkt_len = brcm_get_le32(entry + 6U);

        const uint8_t *src = NULL;
        brcm_bt_xfer_ring_t *src_xfer = NULL;

        if (ring_id < BRCM_BT_XFER_RING_ACTIVE_COUNT) {
            src_xfer = &bt->xfer_rings[ring_id];
        }

        /*
         * Exact Linux hci_bcm4377.c bcm4377_handle_event():
         *   - Virtual D2H rings (HCI_D2H, SCO_D2H): payload is ALWAYS inline in footer.
         *   - Buffered D2H ring (ACL_D2H): payload is in mapped_dma ONLY when BIT(0)
         *     (BRCM_BT_COMP_FLAG_MAPPED) is set; otherwise small ACL frames (e.g.
         *     L2CAP/AVDTP signaling <= 264 B) arrive inline in the completion footer
         *     even when flags == 0x00!
         */
        bool mapped_flag = (src_xfer != NULL &&
                            src_xfer->d2h_buffers_only &&
                            ((flags & BRCM_BT_COMP_FLAG_MAPPED) != 0U));
        if (mapped_flag) {
            uint16_t slot = (uint16_t)(msg_id & 0xFFU);
            uint8_t  gen  = (uint8_t)(msg_id >> 8);
            if (src_xfer->mapped_dma.vaddr != NULL &&
                msg_id != BRCM_BT_MSG_ID_INLINE &&
                gen == src_xfer->generation &&
                slot < src_xfer->n_entries &&
                pkt_len > 0U && pkt_len <= (uint32_t)src_xfer->mapped_payload_size) {
                src = (const uint8_t *)src_xfer->mapped_dma.vaddr +
                      ((size_t)slot * (size_t)src_xfer->mapped_payload_size);
            }
        } else {
            if (pkt_len > 0U && pkt_len <= (uint32_t)c->payload_size) {
                src = entry + BRCM_BT_COMP_ENTRY_HDR_SIZE;
            }
        }

        if (src != NULL) {
            if (ring_id == BRCM_BT_XFER_RING_HCI_D2H && pkt_len <= BRCM_BT_EVT_MAX_PAYLOAD) {
                brcm_bt_evt_q_push(bt, src, (uint16_t)pkt_len);
            } else if (ring_id == BRCM_BT_XFER_RING_ACL_D2H && pkt_len <= BRCM_BT_ACL_MAX_PAYLOAD) {
                brcm_bt_acl_q_push(bt, src, (uint16_t)pkt_len);
            } else if (ring_id == BRCM_BT_XFER_RING_SCO_D2H && pkt_len <= BRCM_BT_SCO_MAX_PAYLOAD) {
                brcm_bt_sco_q_push(bt, src, (uint16_t)pkt_len);
            } else {
                bt->comp_invalid_entries++;
            }
        } else {
            bt->comp_invalid_entries++;
        }

        uint16_t old_tail = c->tail;
        c->tail = (uint16_t)((c->tail + 1U) % c->n_entries);
        if (c->acked_head == old_tail) {
            c->acked_head = c->tail;
        }

        /* Accumulate D2H transfer credits to commit & ring doorbell ONCE after the loop */
        if (src_xfer != NULL && src_xfer->created &&
            (src_xfer->is_virtual || src_xfer->d2h_buffers_only)) {
            d2h_credits[ring_id]++;
        }

        drained++;
    }

    if (drained > 0U) {
        /*
         * Advance completion_ring_tail ONCE BEFORE ringing D2H transfer doorbells
         * (matching Linux hci_bcm4377.c:833-835) so firmware immediately sees
         * freed completion ring space before producing the next D2H event/ACL.
         */
        brcm_bt_set_comp_tail(bt, c->ring_id, c->tail);
        brcm_bt_barrier(bt);
        brcm_bt_advance_d2h_credits_batch(bt, d2h_credits);
    }

    return drained;
}

uint32_t brcm_bt_poll_completions(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized) {
        return 0U;
    }

    uint32_t total = 0U;
    total += brcm_bt_drain_ack_ring(bt, &bt->comp_rings[BRCM_BT_COMP_RING_ACK_HCI_ACL]);
    total += brcm_bt_drain_event_ring(bt, &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_HCI_ACL]);
    if (bt->sco_enabled) {
        total += brcm_bt_drain_ack_ring(bt, &bt->comp_rings[BRCM_BT_COMP_RING_ACK_SCO]);
        total += brcm_bt_drain_event_ring(bt, &bt->comp_rings[BRCM_BT_COMP_RING_EVENT_SCO]);
    }
    return total;
}

/* ==========================================================================
 * Apple BCM4377/4387 PCIe RTI Firmware Format Detection & Boot Handshake
 * ========================================================================== */

bool brcm_bt_is_hcd_format(const uint8_t *data, size_t len)
{
    if (data == NULL || len < 3U) {
        return false;
    }

    /*
     * Walk the entire image verifying strict Broadcom HCD record framing
     * (opcode_le16, param_len_u8, params[param_len]) so binary Apple RTI
     * images can never accidentally pass a 3-record prefix check.
     */
    size_t off = 0U;
    uint32_t valid_recs = 0U;
    while (off < len) {
        if ((len - off) < 3U) {
            return false;
        }
        uint16_t op   = brcm_get_le16(data + off);
        uint8_t  plen = data[off + 2U];
        if ((size_t)(3U + (size_t)plen) > (len - off)) {
            return false;
        }
        if (valid_recs == 0U && ((op & 0xFC00U) != 0xFC00U && op != BRCM_HCI_OP_RESET)) {
            return false;
        }
        off += 3U + (size_t)plen;
        valid_recs++;
    }
    return (valid_recs > 0U && off == len);
}

brcm_status_t brcm_bt_read_boot_status(const brcm_bt_pcie_t *bt,
                                       uint32_t             *out_bootstage,
                                       uint32_t             *out_rti_status)
{
    if (bt == NULL || bt->dev == NULL || bt->dev->ops == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (bt->dev->bar2_size < (bt->bar2_offset + BRCM_BT_BAR2_MIN_RTI_SIZE)) {
        return BRCM_ERR_UNSUPPORTED;
    }
    uint32_t bs = bt->dev->ops->bar2_read32(bt->dev->ops_ctx,
                                            bt->bar2_offset + BRCM_BT_BAR2_BOOTSTAGE);
    uint32_t rs = bt->dev->ops->bar2_read32(bt->dev->ops_ctx,
                                            bt->bar2_offset + BRCM_BT_BAR2_RTI_STATUS);
    if (out_bootstage != NULL) {
        *out_bootstage = bs;
    }
    if (out_rti_status != NULL) {
        *out_rti_status = rs;
    }
    if (bs == 0xFFFFFFFFU || rs == 0xFFFFFFFFU) {
        return BRCM_ERR_HW_FAULT;
    }
    return BRCM_OK;
}

uint32_t brcm_bt_otp_offset_for_dev(const brcm_device_t *dev)
{
    if (dev == NULL || dev->profile == NULL) {
        return BRCM_BT_OTP_OFFSET_4387;
    }
    if (dev->profile->chip_id == BRCM_CHIP_ID_4378) {
        return BRCM_BT_OTP_OFFSET_4378;
    }
    if (dev->profile->chip_id == BRCM_CHIP_ID_4388) {
        return BRCM_BT_OTP_OFFSET_4388;
    }
    return BRCM_BT_OTP_OFFSET_4387;
}

static uint32_t brcm_bt_expected_core2_win2(const brcm_device_t *dev)
{
    if (dev != NULL && dev->profile != NULL &&
        dev->profile->chip_id == BRCM_CHIP_ID_4378) {
        return BRCM_BT_BAR0_CORE2_WINDOW2_4378;
    }
    return BRCM_BT_BAR0_CORE2_WINDOW2_4387;
}

static void brcm_bt_read_cfg_windows(brcm_bt_pcie_t *bt)
{
    const brcm_device_t *dev = bt->dev;
    bt->cfg_bar0_win1   = dev->ops->cfg_read32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_WINDOW1);
    bt->cfg_bar0_win2   = dev->ops->cfg_read32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_WINDOW2);
    bt->cfg_core2_win1  = dev->ops->cfg_read32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW1);
    bt->cfg_core2_win2  = dev->ops->cfg_read32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW2);
    bt->cfg_bar2_win    = dev->ops->cfg_read32(dev->ops_ctx, BRCM_BT_PCIECFG_BAR2_WINDOW);
    bt->cfg_subsys_ctrl = dev->ops->cfg_read32(dev->ops_ctx, BRCM_BT_PCIECFG_SUBSYSTEM_CTRL);
}

brcm_status_t brcm_bt_verify_windows(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || bt->dev == NULL || bt->dev->ops == NULL ||
        bt->dev->profile == NULL || bt->dev->ops->cfg_read32 == NULL ||
        bt->dev->ops->cfg_write32 == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_device_t *dev = bt->dev;
    brcm_bt_read_cfg_windows(bt);

    if (bt->cfg_bar0_win1 == 0xFFFFFFFFU || bt->cfg_subsys_ctrl == 0xFFFFFFFFU) {
        bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_LINK_DOWN;
        return BRCM_ERR_HW_FAULT;
    }

    uint32_t exp_c2_win2 = brcm_bt_expected_core2_win2(dev);
    bool subsys_ok = ((bt->cfg_subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT16) != 0U);
    /* Upstream Linux hci_bcm4377.c clears SUBSYSTEM_CTRL BIT(19) ONLY on BCM4387;
     * BCM4388 preserves BIT(19), so BIT(19) being set must NOT trigger a window rewrite. */
    if (dev->profile->chip_id == BRCM_CHIP_ID_4387) {
        subsys_ok = subsys_ok && ((bt->cfg_subsys_ctrl & BRCM_BT_SUBSYSTEM_CTRL_BIT19) == 0U);
    }

    bool all_ok = (dev->cur_bar0_win == dev->profile->pcie2_core_base) &&
                  (bt->cfg_bar0_win1 == dev->profile->pcie2_core_base) &&
                  (bt->cfg_bar0_win2 == dev->profile->pcie2_wrap_base) &&
                  (bt->cfg_core2_win1 == BRCM_BT_BAR0_CORE2_WINDOW1_DEFAULT) &&
                  (bt->cfg_core2_win2 == exp_c2_win2) &&
                  (bt->cfg_bar2_win == BRCM_BT_BAR2_WINDOW_DEFAULT) &&
                  subsys_ok;

    if (!all_ok) {
        brcm_status_t wst = brcm_bt_program_windows(dev);
        if (wst != BRCM_OK) {
            return wst;
        }
        bt->windows_reprogrammed = true;
        brcm_bt_read_cfg_windows(bt);
        if (bt->cfg_bar0_win1 == 0xFFFFFFFFU || bt->cfg_subsys_ctrl == 0xFFFFFFFFU) {
            bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_LINK_DOWN;
            return BRCM_ERR_HW_FAULT;
        }
    }

    return BRCM_OK;
}

static char brcm_bt_ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

static void brcm_bt_parse_otp_kv(const uint8_t *str,
                                 size_t         max_len,
                                 char           target_tag,
                                 bool           lowercase,
                                 char           out[BRCM_BT_OTP_MAX_PARAM_LEN])
{
    size_t pos = 0U;
    while (pos < max_len && str[pos] != 0U) {
        while (pos < max_len && (str[pos] == ' ' || str[pos] == '\t')) {
            pos++;
        }
        if (pos >= max_len || str[pos] == 0U) {
            break;
        }
        char tag = (char)str[pos++];
        if (pos >= max_len || str[pos] != '=') {
            break;
        }
        pos++; /* skip '=' */
        size_t val_start = pos;
        while (pos < max_len && str[pos] != 0U && str[pos] != ' ') {
            pos++;
        }
        size_t val_len = pos - val_start;
        if (tag == target_tag && val_len > 0U && val_len < BRCM_BT_OTP_MAX_PARAM_LEN) {
            for (size_t k = 0U; k < val_len; k++) {
                char ch = (char)str[val_start + k];
                out[k] = lowercase ? brcm_bt_ascii_lower(ch) : ch;
            }
            out[val_len] = '\0';
        }
    }
}

brcm_status_t brcm_bt_parse_otp(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || bt->dev == NULL || bt->dev->ops == NULL ||
        bt->dev->ops->bar0_read32 == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint32_t otp_off = brcm_bt_otp_offset_for_dev(bt->dev);
    if (bt->dev->bar0_size < (otp_off + BRCM_BT_OTP_SIZE)) {
        return BRCM_ERR_UNSUPPORTED;
    }

    uint8_t otp[BRCM_BT_OTP_SIZE];
    bool any_non_zero = false;
    bool any_non_ff   = false;
    for (uint32_t off = 0U; off < BRCM_BT_OTP_SIZE; off += 4U) {
        uint32_t w = bt->dev->ops->bar0_read32(bt->dev->ops_ctx, otp_off + off);
        if (w != 0U) {
            any_non_zero = true;
        }
        if (w != 0xFFFFFFFFU) {
            any_non_ff = true;
        }
        brcm_put_le32(otp + off, w);
    }

    brcm_memcpy(bt->otp_raw, otp, BRCM_BT_OTP_SIZE);
    bt->otp_raw_valid = (any_non_zero && any_non_ff);

    brcm_memzero(bt->otp_stepping, sizeof(bt->otp_stepping));
    brcm_memzero(bt->otp_vendor, sizeof(bt->otp_vendor));
    bt->otp_parsed = false;

    size_t i = 0U;
    while (i + 1U < BRCM_BT_OTP_SIZE) {
        uint8_t type = otp[i];
        uint8_t len  = otp[i + 1U];
        if (type == 0U || type == 0xFFU) {
            break;
        }
        if ((i + 2U + (size_t)len) > BRCM_BT_OTP_SIZE) {
            break;
        }
        if (type == BRCM_BT_OTP_SYS_VENDOR && len >= 6U) {
            const uint8_t *payload = &otp[i + 2U];
            if (brcm_get_le32(payload) == BRCM_BT_OTP_VENDOR_HDR) {
                size_t idx = 4U;
                size_t s1_start = idx;
                while (idx < (size_t)len && payload[idx] != 0U) {
                    idx++;
                }
                if (idx < (size_t)len) {
                    size_t s1_len = idx - s1_start;
                    idx++; /* skip NUL */
                    size_t s2_start = idx;
                    while (idx < (size_t)len && payload[idx] != 0U) {
                        idx++;
                    }
                    if (idx < (size_t)len) {
                        size_t s2_len = idx - s2_start;
                        brcm_bt_parse_otp_kv(payload + s1_start, s1_len, 's', true, bt->otp_stepping);
                        brcm_bt_parse_otp_kv(payload + s2_start, s2_len, 'V', false, bt->otp_vendor);
                        if (bt->otp_stepping[0] != '\0' && bt->otp_vendor[0] != '\0') {
                            bt->otp_parsed = true;
                            return BRCM_OK;
                        }
                    }
                }
            }
        }
        i += 2U + (size_t)len;
    }

    return BRCM_ERR_BAD_FORMAT;
}

static void brcm_bt_snapshot_bar0_ctrl(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || bt->dev == NULL || bt->dev->ops == NULL ||
        bt->dev->ops->bar0_read32 == NULL) {
        return;
    }
    bt->bar0_fw_db_rb   = bt->dev->ops->bar0_read32(bt->dev->ops_ctx, BRCM_BT_BAR0_FW_DOORBELL);
    bt->bar0_rti_ctl_rb = bt->dev->ops->bar0_read32(bt->dev->ops_ctx, BRCM_BT_BAR0_RTI_CONTROL);
    bt->bar0_sleep_rb   = bt->dev->ops->bar0_read32(bt->dev->ops_ctx, BRCM_BT_BAR0_SLEEP_CONTROL);
}

brcm_status_t brcm_bt_rti_boot(brcm_bt_pcie_t *bt,
                               uint64_t        fw_iova,
                               size_t          fw_len,
                               uint32_t        timeout_ms,
                               uint32_t       *out_bootstage,
                               uint32_t       *out_rti_status)
{
    if (bt == NULL || !bt->initialized || bt->dev == NULL || bt->dev->ops == NULL ||
        fw_iova == 0ULL || fw_len == 0U || fw_len > 0xFFFFFFFFULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_device_t *dev = bt->dev;
    uint32_t bar2_off = bt->bar2_offset;
    if (dev->bar2_size < (bar2_off + BRCM_BT_BAR2_MIN_RTI_SIZE)) {
        return BRCM_ERR_UNSUPPORTED;
    }

    /* Hardware-verify ALL 6 BCM4378/4387/4388 PCI config window + SUBSYSTEM_CTRL regs
     * (0x80, 0x70, 0x74, 0x78, 0x84, 0x88) instead of trusting software cur_bar0_win cache! */
    {
        brcm_status_t wst = brcm_bt_verify_windows(bt);
        if (wst != BRCM_OK) {
            return wst;
        }
    }

    uint32_t boot_limit_ms = (timeout_ms == 0U) ? BRCM_BT_BOOT_TIMEOUT_MS : timeout_ms;
    if (boot_limit_ms > 10000U) {
        boot_limit_ms = 10000U;
    }
    uint32_t rti_limit_ms = (boot_limit_ms < BRCM_BT_RTI_TIMEOUT_MS)
                                ? boot_limit_ms
                                : BRCM_BT_RTI_TIMEOUT_MS;

    uint32_t bootstage  = dev->ops->bar2_read32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_BOOTSTAGE);
    uint32_t rti_status = dev->ops->bar2_read32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_RTI_STATUS);
    bt->init_bootstage  = bootstage;
    bt->init_rti_status = rti_status;
    bt->last_bootstage  = bootstage;
    bt->last_rti_status = rti_status;
    bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_NONE;

    if (bootstage == 0xFFFFFFFFU || rti_status == 0xFFFFFFFFU) {
        bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_LINK_DOWN;
        if (out_bootstage != NULL) {
            *out_bootstage = bootstage;
        }
        if (out_rti_status != NULL) {
            *out_rti_status = rti_status;
        }
        return BRCM_ERR_HW_FAULT;
    }

    /* Program non-wrapping 4 GiB-bank BAR0 HOST_WINDOW_{LO,HI,SZ} covering fw_iova */
    brcm_bt_program_host_window(bt, fw_iova, fw_len);
    brcm_bt_barrier(bt);

    /* Stage 0 -> Stage 2: Load Apple BCM4377/4387/4388 PCIe RTI firmware via BAR2 + FW_DOORBELL */
    if (bootstage == 0U) {
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_FW_LO,
                               (uint32_t)(fw_iova & 0xFFFFFFFFU));
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_FW_HI,
                               (uint32_t)(fw_iova >> 32));
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_FW_SIZE, (uint32_t)fw_len);
        /* Readback flush ensures BAR2 SRAM firmware descriptor lands before BAR0 doorbell fires */
        (void)dev->ops->bar2_read32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_FW_SIZE);
        brcm_bt_barrier(bt);
        dev->ops->bar0_write32(dev->ops_ctx, BRCM_BT_BAR0_FW_DOORBELL, 0U);
        brcm_bt_barrier(bt);

        uint32_t elapsed = 0U;
        while (elapsed <= boot_limit_ms) {
            bootstage = dev->ops->bar2_read32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_BOOTSTAGE);
            bt->last_bootstage = bootstage;
            if (bootstage == 0xFFFFFFFFU) {
                bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_LINK_DOWN;
                if (out_bootstage != NULL) {
                    *out_bootstage = bootstage;
                }
                if (out_rti_status != NULL) {
                    *out_rti_status = rti_status;
                }
                return BRCM_ERR_HW_FAULT;
            }
            if (bootstage == 2U) {
                break;
            }
            if (elapsed == boot_limit_ms) {
                break;
            }
            uint32_t step = (boot_limit_ms - elapsed < 10U) ? (boot_limit_ms - elapsed) : 10U;
            brcm_bt_stall_ms(bt, step);
            elapsed += step;
        }
    }

    if (bootstage != 2U) {
        brcm_bt_snapshot_bar0_ctrl(bt);
        bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_BOOTSTAGE;
        if (out_bootstage != NULL) {
            *out_bootstage = bootstage;
        }
        if (out_rti_status != NULL) {
            *out_rti_status = rti_status;
        }
        return BRCM_ERR_TIMEOUT;
    }

    /* Stage 2 -> RTI state 1 (exact Linux hci_bcm4377.c bcm4377_setup_rti) */
    rti_status = dev->ops->bar2_read32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_RTI_STATUS);
    bt->last_rti_status = rti_status;
    if (rti_status == 0U) {
        dev->ops->bar0_write32(dev->ops_ctx, BRCM_BT_BAR0_RTI_CONTROL, 1U);
        brcm_bt_barrier(bt);
        uint32_t elapsed = 0U;
        while (elapsed <= rti_limit_ms) {
            rti_status = dev->ops->bar2_read32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_RTI_STATUS);
            bt->last_rti_status = rti_status;
            if (rti_status == 1U || rti_status == 2U) {
                break;
            }
            if (rti_status == 0xFFFFFFFFU || rti_status > 2U) {
                brcm_bt_snapshot_bar0_ctrl(bt);
                bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_RTI_STATE1;
                if (out_bootstage != NULL) {
                    *out_bootstage = bootstage;
                }
                if (out_rti_status != NULL) {
                    *out_rti_status = rti_status;
                }
                return BRCM_ERR_HW_FAULT;
            }
            if (elapsed == rti_limit_ms) {
                break;
            }
            uint32_t step = (rti_limit_ms - elapsed < 5U) ? (rti_limit_ms - elapsed) : 5U;
            brcm_bt_stall_ms(bt, step);
            elapsed += step;
        }
    }

    if (rti_status != 1U && rti_status != 2U) {
        brcm_bt_snapshot_bar0_ctrl(bt);
        bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_RTI_STATE1;
        if (out_bootstage != NULL) {
            *out_bootstage = bootstage;
        }
        if (out_rti_status != NULL) {
            *out_rti_status = rti_status;
        }
        return (rti_status > 2U) ? BRCM_ERR_HW_FAULT : BRCM_ERR_TIMEOUT;
    }

    /*
     * RTI state 1 -> RTI state 2:
     * Re-program BOTH BAR0_HOST_WINDOW and BAR2_RTI_WINDOW to cover ctx_dma.iova
     * (with non-wrapping 4 GiB-bank alignment), then pass ctx_dma to firmware!
     */
    if (rti_status == 1U) {
        uint64_t rti_win_base = 0ULL;
        uint32_t rti_win_size = BRCM_BT_DMA_MASK;
        brcm_bt_compute_dma_window(bt->ctx_dma.iova, BRCM_DMA_GRANULE,
                                   &rti_win_base, &rti_win_size);

        brcm_bt_program_host_window(bt, bt->ctx_dma.iova, BRCM_DMA_GRANULE);

        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_RTI_WINDOW_LO,
                               (uint32_t)(rti_win_base & 0xFFFFFFFFULL));
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_RTI_WINDOW_HI,
                               (uint32_t)(rti_win_base >> 32));
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_RTI_WINDOW_SIZE, rti_win_size);
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_CONTEXT_ADDR_LO,
                               (uint32_t)(bt->ctx_dma.iova & 0xFFFFFFFFU));
        dev->ops->bar2_write32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_CONTEXT_ADDR_HI,
                               (uint32_t)(bt->ctx_dma.iova >> 32));
        /* Readback flush ensures BAR2 context pointer & RTI window land before RTI_CONTROL=2 */
        (void)dev->ops->bar2_read32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_CONTEXT_ADDR_HI);
        brcm_bt_barrier(bt);
        dev->ops->bar0_write32(dev->ops_ctx, BRCM_BT_BAR0_RTI_CONTROL, 2U);
        brcm_bt_barrier(bt);
        uint32_t elapsed = 0U;
        while (elapsed <= rti_limit_ms) {
            rti_status = dev->ops->bar2_read32(dev->ops_ctx, bar2_off + BRCM_BT_BAR2_RTI_STATUS);
            bt->last_rti_status = rti_status;
            if (rti_status == 2U) {
                break;
            }
            if (rti_status == 0xFFFFFFFFU || rti_status > 2U) {
                brcm_bt_snapshot_bar0_ctrl(bt);
                bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_RTI_STATE2;
                if (out_bootstage != NULL) {
                    *out_bootstage = bootstage;
                }
                if (out_rti_status != NULL) {
                    *out_rti_status = rti_status;
                }
                return BRCM_ERR_HW_FAULT;
            }
            if (elapsed == rti_limit_ms) {
                break;
            }
            uint32_t step = (rti_limit_ms - elapsed < 5U) ? (rti_limit_ms - elapsed) : 5U;
            brcm_bt_stall_ms(bt, step);
            elapsed += step;
        }
    }

    if (out_bootstage != NULL) {
        *out_bootstage = bootstage;
    }
    if (out_rti_status != NULL) {
        *out_rti_status = rti_status;
    }

    if (rti_status == 2U) {
        /* Wake BT core via BAR0_SLEEP_CONTROL ONLY after RTI reaches state 2 */
        dev->ops->bar0_write32(dev->ops_ctx, BRCM_BT_BAR0_SLEEP_CONTROL, BRCM_BT_SLEEP_AWAKE);
        brcm_bt_barrier(bt);
        brcm_bt_snapshot_bar0_ctrl(bt);
        bt->rti_booted = true;
        bt->state      = BRCM_BT_STATE_RTI_BOOTED;
        return BRCM_OK;
    }

    brcm_bt_snapshot_bar0_ctrl(bt);
    bt->last_fail_stage = (uint32_t)BRCM_BT_FAIL_RTI_STATE2;
    return BRCM_ERR_TIMEOUT;
}

/* ==========================================================================
 * HCI Command / Event Transport (Converged IPC HCI_H2D & EVENT_HCI_ACL)
 * ========================================================================== */

brcm_status_t brcm_bt_send_hci_cmd(brcm_bt_pcie_t *bt,
                                   uint16_t        opcode,
                                   const uint8_t  *params,
                                   uint8_t         param_len)
{
    if (bt == NULL || !bt->initialized || (param_len > 0U && params == NULL)) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint8_t cmd_buf[BRCM_BT_CMD_MAX_PAYLOAD];
    brcm_put_le16(cmd_buf + 0U, opcode);
    cmd_buf[2] = param_len;
    if (param_len > 0U) {
        brcm_memcpy(cmd_buf + 3U, params, param_len);
    }

    return brcm_bt_xfer_enqueue(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_HCI_H2D],
                                cmd_buf, (uint16_t)(3U + (uint16_t)param_len),
                                true, NULL);
}

/*
 * Apply mandatory Apple BCM4378 / BCM4387 / BCM4388 Linux hci_bcm4377.c quirks
 * in place on a caller-owned copy of an inbound HCI event before Windows BTHPORT
 * consumes it (Windows has no controller quirk table):
 *   1. broken_le_coded (0x2003): clear LE Coded PHY claim (LE_Features[1] bit 3).
 *   2. broken_mws_transport_config (0x1002): clear MWS transport cmd (octet 30 bit 3).
 *   3. broken_le_ext_adv_report_phy (0x3E/0x0D): mask reserved bits 5-7 of
 *      Primary_PHY and Secondary_PHY in every LE Extended Advertising Report.
 */
void brcm_bt_apply_event_quirks(brcm_bt_pcie_t *bt, brcm_hci_event_t *evt)
{
    if (evt == NULL) {
        return;
    }

    if (evt->event_code == BRCM_HCI_EVT_CMD_COMPLETE && evt->status == 0U) {
        if (evt->cmd_opcode == BRCM_HCI_OP_LE_READ_LOCAL_FEATS && evt->param_len >= 12U) {
            if ((evt->params[5] & 0x08U) != 0U) {
                evt->params[5] &= (uint8_t)(0xFFU & ~0x08U);
                if (bt != NULL) {
                    bt->le_coded_stripped++;
                }
            }
        } else if (evt->cmd_opcode == BRCM_HCI_OP_READ_LOCAL_CMDS && evt->param_len >= 68U) {
            if ((evt->params[34] & 0x08U) != 0U) {
                evt->params[34] &= (uint8_t)(0xFFU & ~0x08U);
                if (bt != NULL) {
                    bt->mws_cmd_stripped++;
                }
            }
        }
        return;
    }

    if (evt->event_code == BRCM_HCI_EVT_LE_META &&
        evt->param_len >= 2U &&
        evt->params[0] == BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT) {
        uint8_t num_reports = evt->params[1];
        size_t pos = 2U;
        for (uint8_t r = 0U; r < num_reports; r++) {
            if (pos + 24U > (size_t)evt->param_len) {
                break;
            }
            uint8_t data_len = evt->params[pos + 23U];
            if (pos + 24U + (size_t)data_len > (size_t)evt->param_len) {
                break;
            }
            uint8_t raw_pri = evt->params[pos + 9U];
            uint8_t raw_sec = evt->params[pos + 10U];
            if (bt != NULL) {
                bt->last_le_ext_adv_phys = ((uint32_t)raw_pri << 8) | (uint32_t)raw_sec;
            }
            if (((raw_pri | raw_sec) & 0xFCU) != 0U) {
                uint8_t fix_pri = (uint8_t)(raw_pri & 0x03U);
                uint8_t fix_sec = (uint8_t)(raw_sec & 0x03U);
                if (raw_pri != 0U && fix_pri == 0U) {
                    fix_pri = 0x01U; /* Primary PHY cannot be 0x00; default to LE 1M */
                }
                evt->params[pos + 9U]  = fix_pri;
                evt->params[pos + 10U] = fix_sec;
                if (bt != NULL) {
                    bt->le_ext_adv_fixups++;
                }
            }
            pos += 24U + (size_t)data_len;
        }
    }
}

static void brcm_bt_record_event_telemetry(brcm_bt_pcie_t         *bt,
                                           const brcm_hci_event_t *evt)
{
    if (bt == NULL || evt == NULL) {
        return;
    }

    if (evt->event_code == BRCM_HCI_EVT_LE_META && evt->param_len >= 1U) {
        uint8_t subevt = evt->params[0];
        bt->last_evt_code = 0x3E00U | (uint32_t)subevt;
        if (subevt == BRCM_HCI_LE_SUBEVT_ADV_REPORT) {
            bt->rx_evt_le_adv++;
        } else if (subevt == BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT) {
            bt->rx_evt_le_ext_adv++;
        } else if (subevt == BRCM_HCI_LE_SUBEVT_CONN_COMPLETE ||
                   subevt == BRCM_HCI_LE_SUBEVT_ENH_CONN_COMPLETE) {
            bt->rx_evt_conn_cmplt++;
        }
        return;
    }

    bt->last_evt_code = (uint32_t)evt->event_code;
    switch (evt->event_code) {
    case BRCM_HCI_EVT_INQUIRY_COMPLETE:
        bt->rx_evt_inquiry_cmplt++;
        break;
    case BRCM_HCI_EVT_INQUIRY_RESULT:
    case BRCM_HCI_EVT_INQUIRY_RSSI:
    case BRCM_HCI_EVT_EXT_INQUIRY_RESULT:
        bt->rx_evt_inquiry_res++;
        break;
    case BRCM_HCI_EVT_CONN_COMPLETE:
    case BRCM_HCI_EVT_CONN_REQUEST:
        bt->rx_evt_conn_cmplt++;
        break;
    case BRCM_HCI_EVT_DISCONN_COMPLETE:
        bt->rx_evt_disconn_cmplt++;
        break;
    case BRCM_HCI_EVT_LINK_KEY_REQ:
    case BRCM_HCI_EVT_LINK_KEY_NOTIF:
        bt->rx_evt_link_key++;
        break;
    case BRCM_HCI_EVT_CMD_COMPLETE:
        bt->rx_evt_cmd_cmplt++;
        if (evt->param_len >= 4U && evt->status != 0U) {
            bt->rx_cmd_errors++;
            bt->last_cmd_err = ((uint32_t)evt->cmd_opcode << 8) | (uint32_t)evt->status;
        }
        break;
    case BRCM_HCI_EVT_CMD_STATUS:
        bt->rx_evt_cmd_status++;
        if (evt->param_len >= 4U && evt->status != 0U) {
            bt->rx_cmd_errors++;
            bt->last_cmd_err = ((uint32_t)evt->cmd_opcode << 8) | (uint32_t)evt->status;
        }
        break;
    default:
        break;
    }
}

bool brcm_bt_peek_event_len(brcm_bt_pcie_t *bt, uint16_t *out_len)
{
    if (bt == NULL || !bt->initialized) {
        return false;
    }
    (void)brcm_bt_poll_completions(bt);
    while (bt->evt_q_count > 0U) {
        const brcm_bt_rx_evt_slot_t *s = &bt->evt_q[bt->evt_q_tail];
        uint16_t raw_len = s->len;
        if (raw_len >= 2U && raw_len <= BRCM_BT_EVT_MAX_PAYLOAD &&
            (uint16_t)(2U + (uint16_t)s->data[1]) == raw_len) {
            if (out_len != NULL) {
                *out_len = raw_len;
            }
            return true;
        }
        bt->evt_q_tail = (uint16_t)((bt->evt_q_tail + 1U) % BRCM_BT_EVT_Q_DEPTH);
        bt->evt_q_count--;
        bt->evt_bad_format++;
    }
    return false;
}

bool brcm_bt_peek_acl_len(brcm_bt_pcie_t *bt, uint16_t *out_len)
{
    if (bt == NULL || !bt->initialized) {
        return false;
    }
    (void)brcm_bt_poll_completions(bt);
    while (bt->acl_q_count > 0U) {
        const brcm_bt_rx_acl_slot_t *s = &bt->acl_q[bt->acl_q_tail];
        uint16_t raw_len = s->len;
        if (raw_len >= 4U && raw_len <= BRCM_BT_ACL_MAX_PAYLOAD) {
            uint16_t plen = brcm_get_le16(s->data + 2U);
            if ((uint32_t)plen + 4U == (uint32_t)raw_len) {
                if (out_len != NULL) {
                    *out_len = raw_len;
                }
                return true;
            }
        }
        bt->acl_q_tail = (uint16_t)((bt->acl_q_tail + 1U) % BRCM_BT_ACL_Q_DEPTH);
        bt->acl_q_count--;
        bt->acl_bad_format++;
    }
    return false;
}

bool brcm_bt_peek_sco_len(brcm_bt_pcie_t *bt, uint16_t *out_len)
{
    if (bt == NULL || !bt->initialized || !bt->sco_enabled) {
        return false;
    }
    (void)brcm_bt_poll_completions(bt);
    while (bt->sco_q_count > 0U) {
        const brcm_bt_rx_sco_slot_t *s = &bt->sco_q[bt->sco_q_tail];
        uint16_t raw_len = s->len;
        if (raw_len >= 3U && raw_len <= BRCM_BT_SCO_MAX_PAYLOAD) {
            uint8_t plen = s->data[2];
            if ((uint16_t)(3U + (uint16_t)plen) == raw_len) {
                if (out_len != NULL) {
                    *out_len = raw_len;
                }
                return true;
            }
        }
        bt->sco_q_tail = (uint16_t)((bt->sco_q_tail + 1U) % BRCM_BT_SCO_Q_DEPTH);
        bt->sco_q_count--;
    }
    return false;
}

brcm_status_t brcm_bt_recv_hci_event(brcm_bt_pcie_t   *bt,
                                     brcm_hci_event_t *out_evt)
{
    if (bt == NULL || !bt->initialized || out_evt == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    (void)brcm_bt_poll_completions(bt);
    if (bt->evt_q_count == 0U) {
        return BRCM_ERR_RING_EMPTY;
    }

    const brcm_bt_rx_evt_slot_t *s = &bt->evt_q[bt->evt_q_tail];
    uint16_t raw_len = s->len;
    uint8_t  raw[BRCM_BT_EVT_MAX_PAYLOAD];
    if (raw_len > BRCM_BT_EVT_MAX_PAYLOAD) {
        raw_len = BRCM_BT_EVT_MAX_PAYLOAD;
    }
    brcm_memcpy(raw, s->data, raw_len);

    bt->evt_q_tail = (uint16_t)((bt->evt_q_tail + 1U) % BRCM_BT_EVT_Q_DEPTH);
    bt->evt_q_count--;

    if (raw_len < 2U) {
        bt->evt_bad_format++;
        return BRCM_ERR_BAD_FORMAT;
    }

    uint8_t evt_code  = raw[0];
    uint8_t param_len = raw[1];
    if ((uint16_t)(2U + (uint16_t)param_len) != raw_len) {
        bt->evt_bad_format++;
        return BRCM_ERR_BAD_FORMAT;
    }

    brcm_memzero(out_evt, sizeof(*out_evt));
    out_evt->event_code = evt_code;
    out_evt->param_len  = param_len;
    if (param_len > 0U) {
        brcm_memcpy(out_evt->params, raw + 2U, param_len);
    }

    if (evt_code == BRCM_HCI_EVT_CMD_COMPLETE && param_len >= 4U) {
        out_evt->cmd_opcode = brcm_get_le16(raw + 3U);
        out_evt->status     = raw[5];
    } else if (evt_code == BRCM_HCI_EVT_CMD_STATUS && param_len >= 4U) {
        out_evt->status     = raw[2];
        out_evt->cmd_opcode = brcm_get_le16(raw + 4U);
    }

    brcm_bt_apply_event_quirks(bt, out_evt);
    brcm_bt_record_event_telemetry(bt, out_evt);
    return BRCM_OK;
}

/* ==========================================================================
 * Real HCI Bringup & Vendor Commands (Reset, Local Version, BD_ADDR, Event Mask)
 * ========================================================================== */

brcm_status_t brcm_bt_send_hci_reset(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }

    brcm_status_t st = brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_RESET, NULL, 0U);
    if (st != BRCM_OK) {
        return st;
    }

    bt->pending_opcode = BRCM_HCI_OP_RESET;
    bt->state          = BRCM_BT_STATE_RESET_SENT;
    return BRCM_OK;
}

brcm_status_t brcm_bt_send_read_local_version(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_READ_LOCAL_VER, NULL, 0U);
}

brcm_status_t brcm_bt_send_read_bd_addr(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_READ_BD_ADDR, NULL, 0U);
}

brcm_status_t brcm_bt_send_set_bdaddr(brcm_bt_pcie_t *bt, const uint8_t bd_addr[6])
{
    if (bt == NULL || !bt->initialized || bd_addr == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_BCM_SET_BDADDR, bd_addr, 6U);
}

bool brcm_bt_is_valid_bdaddr(const brcm_bt_pcie_t *bt, const uint8_t bd_addr[6])
{
    if (bd_addr == NULL) {
        return false;
    }

    /* Reject all-zero (00:00:00:00:00:00) and all-FF (FF:FF:FF:FF:FF:FF) */
    bool all_zero = true;
    bool all_ff   = true;
    for (size_t i = 0U; i < 6U; i++) {
        if (bd_addr[i] != 0x00U) {
            all_zero = false;
        }
        if (bd_addr[i] != 0xFFU) {
            all_ff = false;
        }
    }
    if (all_zero || all_ff) {
        return false;
    }

    /* Reject IEEE multicast/group addresses (OUI MSB byte bd_addr[5] bit 0 == 1) */
    if ((bd_addr[5] & 0x01U) != 0U) {
        return false;
    }

    /* Reject Bluetooth reserved Inquiry Access Code LAP range (0x9E8B00..0x9E8B3F) */
    if (bd_addr[2] == 0x9EU && bd_addr[1] == 0x8BU && bd_addr[0] <= 0x3FU) {
        return false;
    }

    /*
     * Exact Linux hci_bcm4377.c bcm4377_is_valid_bdaddr():
     * Reject Broadcom default unprogrammed placeholder 43:87:XX:00:76:93
     * (wire order: [0]=0x93, [1]=0x76, [2]=0x00, [4]=chip_id_lo, [5]=chip_id_hi).
     */
    uint16_t chip_id = BRCM_CHIP_ID_4387;
    if (bt != NULL && bt->dev != NULL && bt->dev->profile != NULL) {
        chip_id = bt->dev->profile->chip_id;
    }
    if (bd_addr[0] == 0x93U &&
        bd_addr[1] == 0x76U &&
        bd_addr[2] == 0x00U &&
        bd_addr[4] == (uint8_t)(chip_id & 0xFFU) &&
        bd_addr[5] == (uint8_t)(chip_id >> 8)) {
        return false;
    }

    return true;
}

bool brcm_bt_derive_stable_bdaddr(const brcm_bt_pcie_t *bt, uint8_t out_bd_addr[6])
{
    if (bt == NULL || out_bd_addr == NULL) {
        return false;
    }

    uint16_t chip_id = BRCM_CHIP_ID_4387;
    if (bt->dev != NULL && bt->dev->profile != NULL) {
        chip_id = bt->dev->profile->chip_id;
    }

    /* Deterministic 32-bit FNV-1a over BAR0 OTP + chip_id so the derived locally
     * administered unicast BD_ADDR is 100% identical across reboots/FLR/reinstalls
     * on the same machine (so Windows Link Keys & Sony WH-1000XM6 pairings persist!). */
    uint32_t h = 0x811C9DC5U;
    h ^= (uint32_t)(chip_id & 0xFFU);
    h *= 0x01000193U;
    h ^= (uint32_t)(chip_id >> 8);
    h *= 0x01000193U;
    if (bt->otp_raw_valid) {
        for (size_t i = 0U; i < BRCM_BT_OTP_SIZE; i++) {
            h ^= (uint32_t)bt->otp_raw[i];
            h *= 0x01000193U;
        }
    } else {
        /* Fallback salt if BAR0 OTP could not be read */
        static const uint8_t kFallbackSalt[4] = { 0xA5U, 0x43U, 0x87U, 0x1EU };
        for (size_t i = 0U; i < sizeof(kFallbackSalt); i++) {
            h ^= (uint32_t)kFallbackSalt[i];
            h *= 0x01000193U;
        }
    }

    /* Wire order [0..5] = LAP[0..2], UAP[3], NAP[4..5].
     * Display order: 02:<chip_hi>:<chip_lo>:<h21>:<h1>:<h0>
     *   - bd[5] = 0x02 (I/G=0 unicast, U/L=1 locally administered)
     *   - bd[4] = chip_id >> 8  (0x43)
     *   - bd[3] = chip_id & 0xFF (0x87 / 0x78 / 0x88) */
    out_bd_addr[0] = (uint8_t)(h & 0xFFU);
    out_bd_addr[1] = (uint8_t)((h >> 8) & 0xFFU);
    out_bd_addr[2] = (uint8_t)((h >> 16) & 0xFFU);
    out_bd_addr[3] = (uint8_t)(chip_id & 0xFFU);
    out_bd_addr[4] = (uint8_t)(chip_id >> 8);
    out_bd_addr[5] = 0x02U;

    /* Avoid Bluetooth reserved Inquiry Access Code LAP range (0x9E8B00..0x9E8B3F) */
    if (out_bd_addr[2] == 0x9EU && out_bd_addr[1] == 0x8BU && out_bd_addr[0] <= 0x3FU) {
        out_bd_addr[0] ^= 0x40U;
    }
    /* Avoid all-zero / all-FF LAP */
    if ((out_bd_addr[0] == 0x00U && out_bd_addr[1] == 0x00U && out_bd_addr[2] == 0x00U) ||
        (out_bd_addr[0] == 0xFFU && out_bd_addr[1] == 0xFFU && out_bd_addr[2] == 0xFFU)) {
        out_bd_addr[0] = 0x01U;
    }

    return brcm_bt_is_valid_bdaddr(bt, out_bd_addr);
}

brcm_status_t brcm_bt_send_set_event_mask(brcm_bt_pcie_t *bt, const uint8_t mask[8])
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    /* Default BT 5.3 mask enabling Inquiry, Connection, Encryption, Read Remote, LE Meta */
    static const uint8_t kDefaultMask[8] = {
        0xFFU, 0xFFU, 0xFBU, 0xFFU, 0x07U, 0xF8U, 0xBFU, 0x3DU
    };
    const uint8_t *use_mask = (mask != NULL) ? mask : kDefaultMask;
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_SET_EVENT_MASK, use_mask, 8U);
}

brcm_status_t brcm_bt_set_coex_mode(brcm_bt_pcie_t *bt,
                                    uint8_t         coex_mode,
                                    uint8_t         priority_mask)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    uint8_t params[2] = { coex_mode, priority_mask };
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_BCM_SET_COEX, params, (uint8_t)sizeof(params));
}

brcm_status_t brcm_bt_send_cal_chunk(brcm_bt_pcie_t *bt,
                                     const uint8_t  *chunk,
                                     size_t          chunk_len,
                                     uint16_t        blocks_left)
{
    if (bt == NULL || !bt->initialized || chunk == NULL ||
        chunk_len == 0U || chunk_len > BRCM_BT_CAL_CHUNK_SIZE) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Exact Linux struct bcm4378_hci_send_calibration_cmd (233 bytes):
     *   [0]      unk = 0x03
     *   [1..2]   blocks_left (LE16)
     *   [3..232] data[0xE6] (zero-padded) */
    uint8_t params[BRCM_BT_CAL_CMD_LEN];
    brcm_memzero(params, sizeof(params));
    params[0] = BRCM_BT_CAL_CMD_UNK;
    brcm_put_le16(params + 1U, blocks_left);
    brcm_memcpy(params + 3U, chunk, chunk_len);
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_BCM_SEND_CALIB, params,
                                (uint8_t)BRCM_BT_CAL_CMD_LEN);
}

brcm_status_t brcm_bt_send_ptb_chunk(brcm_bt_pcie_t *bt,
                                     const uint8_t  *chunk,
                                     size_t          chunk_len,
                                     uint16_t        blocks_left)
{
    if (bt == NULL || !bt->initialized || chunk == NULL ||
        chunk_len == 0U || chunk_len > BRCM_BT_PTB_CHUNK_SIZE) {
        return BRCM_ERR_INVALID_ARG;
    }

    /* Exact Linux struct bcm4378_hci_send_ptb_cmd (209 bytes):
     *   [0..1]   blocks_left (LE16)
     *   [2..208] data[0xCF] (zero-padded) */
    uint8_t params[BRCM_BT_PTB_CMD_LEN];
    brcm_memzero(params, sizeof(params));
    brcm_put_le16(params + 0U, blocks_left);
    brcm_memcpy(params + 2U, chunk, chunk_len);
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_BCM_SEND_PTB, params,
                                (uint8_t)BRCM_BT_PTB_CMD_LEN);
}

/* ==========================================================================
 * Standard HCI BLE + Classic Inquiry Scan & Advertising/EIR Report Parser
 * ========================================================================== */

brcm_status_t brcm_bt_le_scan_start(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    static const uint8_t kScanParams[7] = {
        0x01U, 0x10U, 0x00U, 0x10U, 0x00U, 0x00U, 0x00U
    };
    brcm_status_t st = brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_LE_SET_SCAN_PARAMS,
                                            kScanParams, (uint8_t)sizeof(kScanParams));
    if (st != BRCM_OK) {
        return st;
    }
    static const uint8_t kScanEnable[2] = { 0x01U, 0x01U };
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_LE_SET_SCAN_ENABLE,
                                kScanEnable, (uint8_t)sizeof(kScanEnable));
}

brcm_status_t brcm_bt_le_scan_stop(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    static const uint8_t kScanDisable[2] = { 0x00U, 0x00U };
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_LE_SET_SCAN_ENABLE,
                                kScanDisable, (uint8_t)sizeof(kScanDisable));
}

brcm_status_t brcm_bt_inquiry_start(brcm_bt_pcie_t *bt, uint8_t duration_1280ms)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    uint8_t inq_len = duration_1280ms;
    if (inq_len < 1U) {
        inq_len = 1U;
    } else if (inq_len > 8U) {
        inq_len = 8U;
    }
    uint8_t params[5] = { 0x33U, 0x8BU, 0x9EU, inq_len, 0x00U };
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_INQUIRY, params, (uint8_t)sizeof(params));
}

brcm_status_t brcm_bt_inquiry_cancel(brcm_bt_pcie_t *bt)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_NOT_READY;
    }
    return brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_INQUIRY_CANCEL, NULL, 0U);
}

static void brcm_bt_extract_ad_name(const uint8_t *ad,
                                    size_t         ad_len,
                                    uint8_t       *out_name,
                                    uint8_t       *out_name_len)
{
    size_t pos = 0U;
    while (pos < ad_len) {
        uint8_t field_len = ad[pos];
        if (field_len == 0U || (size_t)field_len > (ad_len - pos - 1U)) {
            break;
        }
        uint8_t ad_type = ad[pos + 1U];
        if ((ad_type == 0x08U || ad_type == 0x09U) && field_len > 1U) {
            size_t nlen = (size_t)(field_len - 1U);
            if (nlen > BRCM_BT_SCAN_NAME_MAX) {
                nlen = BRCM_BT_SCAN_NAME_MAX;
            }
            brcm_memcpy(out_name, ad + pos + 2U, nlen);
            *out_name_len = (uint8_t)nlen;
            if (ad_type == 0x09U) {
                return;
            }
        }
        pos += 1U + (size_t)field_len;
    }
}

static void brcm_bt_scan_upsert(brcm_bt_scan_list_t *list,
                                const uint8_t        bd_addr[6],
                                int8_t               rssi,
                                uint8_t              is_le,
                                uint8_t              addr_type,
                                const uint8_t       *ad_data,
                                size_t               ad_len)
{
    if (list == NULL || bd_addr == NULL) {
        return;
    }

    uint32_t slot = list->count;
    for (uint32_t i = 0U; i < list->count && i < BRCM_BT_SCAN_MAX_DEVICES; i++) {
        if (list->devices[i].valid &&
            brcm_memcmp(list->devices[i].bd_addr, bd_addr, 6U) == 0) {
            slot = i;
            break;
        }
    }
    if (slot >= BRCM_BT_SCAN_MAX_DEVICES) {
        return;
    }

    brcm_bt_scan_device_t *d = &list->devices[slot];
    if (!d->valid) {
        brcm_memzero(d, sizeof(*d));
        d->valid = true;
        brcm_memcpy(d->bd_addr, bd_addr, 6U);
        if (slot == list->count) {
            list->count++;
        }
    }
    d->rssi      = rssi;
    d->is_le     = is_le;
    d->addr_type = addr_type;
    if (ad_data != NULL && ad_len > 0U) {
        uint8_t tmp_name[BRCM_BT_SCAN_NAME_MAX];
        uint8_t tmp_len = 0U;
        brcm_bt_extract_ad_name(ad_data, ad_len, tmp_name, &tmp_len);
        if (tmp_len > 0U) {
            brcm_memzero(d->name, sizeof(d->name));
            brcm_memcpy(d->name, tmp_name, tmp_len);
            d->name_len = tmp_len;
        }
    }
}

bool brcm_bt_scan_ingest_event(brcm_bt_scan_list_t    *list,
                               const brcm_hci_event_t *evt)
{
    if (list == NULL || evt == NULL) {
        return false;
    }

    if (evt->event_code == BRCM_HCI_EVT_INQUIRY_COMPLETE) {
        list->inquiry_complete = true;
        return true;
    }

    if (evt->event_code == BRCM_HCI_EVT_LE_META && evt->param_len >= 2U) {
        uint8_t subevt = evt->params[0];
        if (subevt == BRCM_HCI_LE_SUBEVT_ADV_REPORT) {
            uint8_t num_reports = evt->params[1];
            size_t pos = 2U;
            bool ingested = false;
            for (uint8_t r = 0U; r < num_reports; r++) {
                if (pos + 9U > (size_t)evt->param_len) {
                    break;
                }
                uint8_t addr_type = evt->params[pos + 1U];
                const uint8_t *addr = &evt->params[pos + 2U];
                uint8_t data_len = evt->params[pos + 8U];
                if (pos + 9U + (size_t)data_len + 1U > (size_t)evt->param_len) {
                    break;
                }
                const uint8_t *ad = &evt->params[pos + 9U];
                int8_t rssi = (int8_t)evt->params[pos + 9U + (size_t)data_len];
                brcm_bt_scan_upsert(list, addr, rssi, 1U, addr_type, ad, data_len);
                pos += 10U + (size_t)data_len;
                ingested = true;
            }
            return ingested;
        }
        if (subevt == BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT) {
            uint8_t num_reports = evt->params[1];
            size_t pos = 2U;
            bool ingested = false;
            for (uint8_t r = 0U; r < num_reports; r++) {
                if (pos + 24U > (size_t)evt->param_len) {
                    break;
                }
                uint8_t addr_type = evt->params[pos + 2U];
                const uint8_t *addr = &evt->params[pos + 3U];
                /* BT 5.3 §7.7.65.13: pos+12 is Tx_Power, pos+13 is RSSI */
                int8_t rssi = (int8_t)evt->params[pos + 13U];
                uint8_t data_len = evt->params[pos + 23U];
                if (pos + 24U + (size_t)data_len > (size_t)evt->param_len) {
                    break;
                }
                const uint8_t *ad = &evt->params[pos + 24U];
                brcm_bt_scan_upsert(list, addr, rssi, 1U, addr_type, ad, data_len);
                pos += 24U + (size_t)data_len;
                ingested = true;
            }
            return ingested;
        }
    }

    if (evt->event_code == BRCM_HCI_EVT_INQUIRY_RESULT && evt->param_len >= 15U) {
        uint8_t num_resp = evt->params[0];
        size_t pos = 1U;
        for (uint8_t r = 0U; r < num_resp && (pos + 14U) <= (size_t)evt->param_len; r++) {
            brcm_bt_scan_upsert(list, &evt->params[pos], -60, 0U, 0U, NULL, 0U);
            pos += 14U;
        }
        return true;
    }

    if (evt->event_code == BRCM_HCI_EVT_INQUIRY_RSSI && evt->param_len >= 15U) {
        uint8_t num_resp = evt->params[0];
        size_t pos = 1U;
        for (uint8_t r = 0U; r < num_resp && (pos + 14U) <= (size_t)evt->param_len; r++) {
            int8_t rssi = (int8_t)evt->params[pos + 13U];
            brcm_bt_scan_upsert(list, &evt->params[pos], rssi, 0U, 0U, NULL, 0U);
            pos += 14U;
        }
        return true;
    }

    if (evt->event_code == BRCM_HCI_EVT_EXT_INQUIRY_RESULT && evt->param_len >= 15U) {
        int8_t rssi = (int8_t)evt->params[14];
        const uint8_t *eir = (evt->param_len > 15U) ? &evt->params[15] : NULL;
        size_t eir_len = (evt->param_len > 15U) ? (size_t)(evt->param_len - 15U) : 0U;
        brcm_bt_scan_upsert(list, &evt->params[1], rssi, 0U, 0U, eir, eir_len);
        return true;
    }

    return false;
}

/* ==========================================================================
 * Broadcom HCD PatchRAM Fallback & HCI Event State Machine
 * ========================================================================== */

static brcm_status_t brcm_bt_send_next_hcd_record(brcm_bt_pcie_t *bt)
{
    if (bt->hcd_data == NULL || bt->hcd_offset >= bt->hcd_len) {
        uint8_t launch_addr[4] = {0xFFU, 0xFFU, 0xFFU, 0xFFU};
        brcm_status_t st = brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_BCM_LAUNCH_RAM,
                                                launch_addr, 4U);
        if (st != BRCM_OK) {
            return st;
        }
        bt->pending_opcode = BRCM_HCI_OP_BCM_LAUNCH_RAM;
        bt->state          = BRCM_BT_STATE_LAUNCH_SENT;
        return BRCM_OK;
    }

    if (bt->hcd_len - bt->hcd_offset < 3U) {
        bt->state = BRCM_BT_STATE_ERROR;
        return BRCM_ERR_BAD_FORMAT;
    }

    uint16_t opcode = brcm_get_le16(bt->hcd_data + bt->hcd_offset);
    uint8_t  plen   = bt->hcd_data[bt->hcd_offset + 2U];
    size_t   rec_sz = 3U + (size_t)plen;
    if (rec_sz > (bt->hcd_len - bt->hcd_offset)) {
        bt->state = BRCM_BT_STATE_ERROR;
        return BRCM_ERR_BAD_FORMAT;
    }

    const uint8_t *params = (plen > 0U) ? (bt->hcd_data + bt->hcd_offset + 3U) : NULL;
    brcm_status_t st = brcm_bt_send_hci_cmd(bt, opcode, params, plen);
    if (st != BRCM_OK) {
        return st;
    }

    bt->hcd_offset += rec_sz;
    bt->hcd_cmds_sent++;
    bt->pending_opcode = opcode;
    if (opcode == BRCM_HCI_OP_BCM_LAUNCH_RAM) {
        bt->state = BRCM_BT_STATE_LAUNCH_SENT;
    } else {
        bt->state = BRCM_BT_STATE_PATCHRAM_XFER;
    }
    return BRCM_OK;
}

brcm_status_t brcm_bt_patchram_begin(brcm_bt_pcie_t *bt,
                                     const uint8_t  *hcd_data,
                                     size_t          hcd_len)
{
    if (bt == NULL || !bt->initialized || hcd_data == NULL || hcd_len < 3U) {
        return BRCM_ERR_INVALID_ARG;
    }

    bt->hcd_data      = hcd_data;
    bt->hcd_len       = hcd_len;
    bt->hcd_offset    = 0U;
    bt->hcd_cmds_sent = 0U;

    brcm_status_t st = brcm_bt_send_hci_cmd(bt, BRCM_HCI_OP_BCM_DOWNLOAD_MINI, NULL, 0U);
    if (st != BRCM_OK) {
        return st;
    }
    bt->pending_opcode = BRCM_HCI_OP_BCM_DOWNLOAD_MINI;
    bt->state          = BRCM_BT_STATE_MINIDRV_SENT;
    return BRCM_OK;
}

brcm_status_t brcm_bt_process_event(brcm_bt_pcie_t   *bt,
                                    brcm_hci_event_t *out_evt)
{
    if (bt == NULL || !bt->initialized) {
        return BRCM_ERR_INVALID_ARG;
    }

    brcm_hci_event_t local_evt;
    brcm_status_t st = brcm_bt_recv_hci_event(bt, &local_evt);
    if (st != BRCM_OK) {
        return st;
    }

    if (out_evt != NULL) {
        brcm_memcpy(out_evt, &local_evt, sizeof(local_evt));
    }

    if (local_evt.event_code != BRCM_HCI_EVT_CMD_COMPLETE) {
        return BRCM_OK;
    }

    if (local_evt.status != 0U) {
        /*
         * Only fault the internal boot/PatchRAM state machine when the failing
         * command is part of an active Reset/PatchRAM sequence. During normal
         * READY / RINGS_READY operation (e.g. BTHPORT probing optional BT 5.x
         * commands or vendor PTB commands), return BRCM_OK so the caller gets
         * the real HCI Command Complete event with its status byte intact!
         */
        if (bt->state == BRCM_BT_STATE_RESET_SENT ||
            bt->state == BRCM_BT_STATE_MINIDRV_SENT ||
            bt->state == BRCM_BT_STATE_PATCHRAM_XFER ||
            bt->state == BRCM_BT_STATE_LAUNCH_SENT) {
            if (local_evt.cmd_opcode == bt->pending_opcode) {
                bt->state = BRCM_BT_STATE_ERROR;
                return BRCM_ERR_HW_FAULT;
            }
        }
        return BRCM_OK;
    }

    /* Decode standard HCI bringup command responses into local_info */
    if (local_evt.cmd_opcode == BRCM_HCI_OP_READ_LOCAL_VER && local_evt.param_len >= 12U) {
        bt->local_info.hci_version       = local_evt.params[4];
        bt->local_info.hci_revision      = brcm_get_le16(local_evt.params + 5U);
        bt->local_info.lmp_version       = local_evt.params[7];
        bt->local_info.manufacturer      = brcm_get_le16(local_evt.params + 8U);
        bt->local_info.lmp_subversion    = brcm_get_le16(local_evt.params + 10U);
        bt->local_info.has_local_version = true;
    } else if (local_evt.cmd_opcode == BRCM_HCI_OP_READ_BD_ADDR && local_evt.param_len >= 10U) {
        brcm_memcpy(bt->local_info.bd_addr, local_evt.params + 4U, 6U);
        bt->local_info.has_bd_addr = true;
    } else if (local_evt.cmd_opcode == BRCM_HCI_OP_SET_EVENT_MASK) {
        bt->local_info.event_mask_set = true;
    }

    switch (bt->state) {
    case BRCM_BT_STATE_RESET_SENT:
        if (local_evt.cmd_opcode != BRCM_HCI_OP_RESET) {
            return BRCM_ERR_MISMATCH;
        }
        bt->pending_opcode = 0U;
        if (bt->hcd_data != NULL && bt->hcd_len > 0U && bt->hcd_offset == 0U) {
            return brcm_bt_patchram_begin(bt, bt->hcd_data, bt->hcd_len);
        }
        bt->state = BRCM_BT_STATE_READY;
        return BRCM_OK;

    case BRCM_BT_STATE_MINIDRV_SENT:
        if (local_evt.cmd_opcode != BRCM_HCI_OP_BCM_DOWNLOAD_MINI) {
            return BRCM_ERR_MISMATCH;
        }
        return brcm_bt_send_next_hcd_record(bt);

    case BRCM_BT_STATE_PATCHRAM_XFER:
        if (local_evt.cmd_opcode != bt->pending_opcode) {
            return BRCM_ERR_MISMATCH;
        }
        return brcm_bt_send_next_hcd_record(bt);

    case BRCM_BT_STATE_LAUNCH_SENT:
        if (local_evt.cmd_opcode != BRCM_HCI_OP_BCM_LAUNCH_RAM) {
            return BRCM_ERR_MISMATCH;
        }
        bt->pending_opcode = 0U;
        bt->state          = BRCM_BT_STATE_READY;
        return BRCM_OK;

    default:
        return BRCM_OK;
    }
}

/* ==========================================================================
 * HCI ACL & SCO Data Path (Converged IPC ACL_H2D/D2H & SCO_H2D/D2H)
 * ========================================================================== */

brcm_status_t brcm_bt_acl_tx(brcm_bt_pcie_t *bt,
                             uint16_t        handle_flags,
                             const uint8_t  *payload,
                             uint16_t        payload_len)
{
    if (bt == NULL || !bt->initialized ||
        (payload_len > 0U && payload == NULL) ||
        (uint32_t)payload_len + 4U > BRCM_BT_ACL_MAX_PAYLOAD) {
        return BRCM_ERR_INVALID_ARG;
    }

    uint8_t buf[BRCM_BT_ACL_MAX_PAYLOAD];
    brcm_put_le16(buf + 0U, handle_flags);
    brcm_put_le16(buf + 2U, payload_len);
    if (payload_len > 0U) {
        brcm_memcpy(buf + 4U, payload, payload_len);
    }

    return brcm_bt_xfer_enqueue(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_ACL_H2D],
                                buf, (uint16_t)(4U + payload_len),
                                true, NULL);
}

brcm_status_t brcm_bt_acl_rx(brcm_bt_pcie_t *bt,
                             uint16_t       *out_handle_flags,
                             uint8_t        *out_payload,
                             uint16_t        out_cap,
                             uint16_t       *out_len)
{
    if (bt == NULL || !bt->initialized || out_handle_flags == NULL ||
        out_payload == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }

    (void)brcm_bt_poll_completions(bt);
    if (bt->acl_q_count == 0U) {
        return BRCM_ERR_RING_EMPTY;
    }

    const brcm_bt_rx_acl_slot_t *s = &bt->acl_q[bt->acl_q_tail];
    uint16_t raw_len = s->len;
    if (raw_len < 4U || raw_len > BRCM_BT_ACL_MAX_PAYLOAD) {
        bt->acl_q_tail = (uint16_t)((bt->acl_q_tail + 1U) % BRCM_BT_ACL_Q_DEPTH);
        bt->acl_q_count--;
        bt->acl_bad_format++;
        return BRCM_ERR_BAD_FORMAT;
    }

    uint16_t hflags = brcm_get_le16(s->data + 0U);
    uint16_t plen   = brcm_get_le16(s->data + 2U);
    if ((uint32_t)plen + 4U != (uint32_t)raw_len) {
        bt->acl_q_tail = (uint16_t)((bt->acl_q_tail + 1U) % BRCM_BT_ACL_Q_DEPTH);
        bt->acl_q_count--;
        bt->acl_bad_format++;
        return BRCM_ERR_BAD_FORMAT;
    }
    if (plen > out_cap) {
        return BRCM_ERR_NO_SPACE;
    }

    *out_handle_flags = hflags;
    *out_len          = plen;
    if (plen > 0U) {
        brcm_memcpy(out_payload, s->data + 4U, plen);
    }

    bt->acl_q_tail = (uint16_t)((bt->acl_q_tail + 1U) % BRCM_BT_ACL_Q_DEPTH);
    bt->acl_q_count--;
    return BRCM_OK;
}

brcm_status_t brcm_bt_sco_tx(brcm_bt_pcie_t *bt,
                             uint16_t        handle_flags,
                             const uint8_t  *payload,
                             uint8_t         payload_len)
{
    if (bt == NULL || !bt->initialized || (payload_len > 0U && payload == NULL)) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (!bt->sco_enabled) {
        return BRCM_ERR_UNSUPPORTED;
    }

    uint8_t buf[BRCM_BT_SCO_MAX_PAYLOAD];
    brcm_put_le16(buf + 0U, handle_flags);
    buf[2] = payload_len;
    if (payload_len > 0U) {
        brcm_memcpy(buf + 3U, payload, payload_len);
    }

    return brcm_bt_xfer_enqueue(bt, &bt->xfer_rings[BRCM_BT_XFER_RING_SCO_H2D],
                                buf, (uint16_t)(3U + (uint16_t)payload_len),
                                true, NULL);
}

brcm_status_t brcm_bt_sco_rx(brcm_bt_pcie_t *bt,
                             uint16_t       *out_handle_flags,
                             uint8_t        *out_payload,
                             uint8_t         out_cap,
                             uint8_t        *out_len)
{
    if (bt == NULL || !bt->initialized || out_handle_flags == NULL ||
        out_payload == NULL || out_len == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    if (!bt->sco_enabled) {
        return BRCM_ERR_UNSUPPORTED;
    }

    (void)brcm_bt_poll_completions(bt);
    if (bt->sco_q_count == 0U) {
        return BRCM_ERR_RING_EMPTY;
    }

    const brcm_bt_rx_sco_slot_t *s = &bt->sco_q[bt->sco_q_tail];
    uint16_t raw_len = s->len;
    if (raw_len < 3U || raw_len > BRCM_BT_SCO_MAX_PAYLOAD) {
        bt->sco_q_tail = (uint16_t)((bt->sco_q_tail + 1U) % BRCM_BT_SCO_Q_DEPTH);
        bt->sco_q_count--;
        return BRCM_ERR_BAD_FORMAT;
    }

    uint16_t hflags = brcm_get_le16(s->data + 0U);
    uint8_t  plen   = s->data[2];
    if ((uint16_t)(3U + (uint16_t)plen) != raw_len) {
        bt->sco_q_tail = (uint16_t)((bt->sco_q_tail + 1U) % BRCM_BT_SCO_Q_DEPTH);
        bt->sco_q_count--;
        return BRCM_ERR_BAD_FORMAT;
    }
    if (plen > out_cap) {
        return BRCM_ERR_NO_SPACE;
    }

    *out_handle_flags = hflags;
    *out_len          = plen;
    if (plen > 0U) {
        brcm_memcpy(out_payload, s->data + 3U, plen);
    }

    bt->sco_q_tail = (uint16_t)((bt->sco_q_tail + 1U) % BRCM_BT_SCO_Q_DEPTH);
    bt->sco_q_count--;
    return BRCM_OK;
}
