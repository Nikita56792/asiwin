/* SPDX-License-Identifier: MIT */
/*
 * ans_sart.h - Apple SART (System Address Resolution Table) v0/v2/v3/v4 driver.
 *
 * The SART is a 16-entry physical address allow-list controlling which DRAM
 * windows the ANS coprocessor (RTKit firmware) is permitted to access.
 *   - SARTv2: Apple M1 (T8103)
 *   - SARTv3: Apple M2 (T8112/T602x) and Apple M4 series (T8132/T6040/T6041)
 *   - SARTv4: Reserved/future Apple SoCs (+0x60/+0xc0 layout)
 *
 * Freestanding C11: zero Windows/libc dependencies.
 */

#ifndef APPLE_ANS_SART_H_
#define APPLE_ANS_SART_H_

#include "ans_soc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ANS_SART_MAX_ENTRIES          16u
#define ANS_SART_PAGE_SHIFT           12u
#define ANS_SART_PAGE_SIZE            (1ULL << ANS_SART_PAGE_SHIFT)
#define ANS_SART_PAGE_MASK            (ANS_SART_PAGE_SIZE - 1ULL)

/* SARTv0 register offsets & fields */
#define ANS_SART0_CONFIG_OFFSET       0x00u
#define ANS_SART0_PADDR_OFFSET        0x40u
#define ANS_SART0_FLAGS_SHIFT         24u
#define ANS_SART0_FLAGS_MASK          0x1fu
#define ANS_SART0_SIZE_MAX_PAGES      ((1ULL << 19) - 1ULL)
#define ANS_SART0_FLAGS_ALLOW         0x0fu

/* SARTv2 register offsets & fields (M1 T8103) */
#define ANS_SART2_CONFIG_OFFSET       0x00u
#define ANS_SART2_PADDR_OFFSET        0x40u
#define ANS_SART2_FLAGS_SHIFT         24u
#define ANS_SART2_FLAGS_MASK          0xffu
#define ANS_SART2_SIZE_MAX_PAGES      ((1ULL << 24) - 1ULL)
#define ANS_SART2_FLAGS_ALLOW         0xffu

/* SARTv3 register offsets & fields (M2 T8112/T602x, M4 T8132/T6040/T6041) */
#define ANS_SART3_CONFIG_OFFSET       0x00u
#define ANS_SART3_PADDR_OFFSET        0x40u
#define ANS_SART3_SIZE_OFFSET         0x80u
#define ANS_SART3_SIZE_MAX_PAGES      ((1ULL << 30) - 1ULL)
#define ANS_SART3_FLAGS_ALLOW         0xffu

/* SARTv4 register offsets & fields (reserved +0x60/+0xc0 layout) */
#define ANS_SART4_CONFIG_OFFSET       0x00u
#define ANS_SART4_PADDR_OFFSET        0x60u
#define ANS_SART4_SIZE_OFFSET         0xc0u
#define ANS_SART4_SIZE_MAX_PAGES      ((1ULL << 30) - 1ULL)
#define ANS_SART4_FLAGS_ALLOW         0xffu

typedef struct ans_sart_entry {
    uint8_t  flags;
    uint64_t paddr;
    uint64_t size;
} ans_sart_entry_t;

typedef struct ans_sart {
    const ans_mmio_ops_t *ops;
    void                 *ctx;
    uint32_t              version;
    uint32_t              protected_mask; /* Boot-chain owned slots never modified */
    uint8_t               flags_allow;
    uint32_t              config_offset;
    uint32_t              paddr_offset;
    uint32_t              size_offset;    /* Unused for v0/v2 */
    bool                  initialized;
} ans_sart_t;

/*
 * Initialize SART controller state for the given hardware version (0, 2, 3, or 4).
 * Scans all 16 entries and marks any already-active (flags != 0) boot-chain slots
 * in sart->protected_mask so they are never overwritten or removed.
 */
bool ans_sart_init(ans_sart_t *sart, const ans_mmio_ops_t *ops, void *ctx, uint32_t version);

/* Read back a single SART entry [0..15] */
bool ans_sart_get_entry(const ans_sart_t *sart, uint32_t index, ans_sart_entry_t *out);

/* Write a single SART entry [0..15] with full alignment and range validation */
bool ans_sart_set_entry(ans_sart_t *sart, uint32_t index, uint8_t flags,
                        uint64_t paddr, uint64_t size);

/* Allocate the first free unprotected slot and allow-list [paddr, paddr + size) */
bool ans_sart_add_allowed(ans_sart_t *sart, uint64_t paddr, uint64_t size);

/* Remove a previously added unprotected region matching exact (paddr, size) */
bool ans_sart_remove_allowed(ans_sart_t *sart, uint64_t paddr, uint64_t size);

/* Return true if slot index was already owned by the boot chain during init */
static inline bool ans_sart_is_protected(const ans_sart_t *sart, uint32_t index)
{
    if (!sart || index >= ANS_SART_MAX_ENTRIES) {
        return false;
    }
    return (sart->protected_mask & (1u << index)) != 0;
}

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANS_SART_H_ */
