/* SPDX-License-Identifier: MIT */
/*
 * apple_pcie_dart_hvc.h - Apple Silicon EL2 SMCCC64 PCIe DART HVC interface
 *                         for Broadcom WLAN (BCM4387/4388/4378) and Bluetooth
 *                         PCIe DMA translation on Apple Silicon (M1/M2/M3/M4).
 *
 * On Apple M2 (T8112), dart-apcie0 has BYPASS_SUPPORT=0 and 32-bit IOVA VA
 * (PARAMS2=0x30110002, PARAMS3=0x24200101), so guest 36-bit physical addresses
 * (> 4 GiB) MUST be mapped into 32-bit DART IOVAs via EL2 m1n1 page tables.
 */

#ifndef APPLE_PCIE_DART_HVC_H_
#define APPLE_PCIE_DART_HVC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * EL2 m1n1 SMCCC64 PCIe DART Hypercall Contract (HVC #0, 64-bit return in X0)
 * ========================================================================== */

/* (x1=guest_pa, x2=size_bytes, x3=0) -> x0=iova (32-bit [0x01000000..0x7DFFFFFF]
 * with low 14-bit offset preserved when translating, or guest_pa if bypassing;
 * 0 or (uint64_t)-1 on error/unsupported). */
#define WEL2_PCIE_DART_MAP              0xC6000020ULL

/* (x1=iova, x2=size_bytes, x3=0) -> x0=0 on success. */
#define WEL2_PCIE_DART_UNMAP            0xC6000021ULL

/* (x1=selector, x2=0, x3=0) -> x0:
 *   sel=0: (mode << 32) | err_reg  (mode: 1=bypass, 2=translated_32bit)
 *   sel=1: err_addr64
 *   sel=2: (regions << 32) | mapped_bytes
 *   sel=3: (tcr0 << 32) | ttbr0 */
#define WEL2_PCIE_DART_INFO             0xC6000022ULL

#define APPLE_PCIE_DART_INFO_MODE_ERR   0ULL
#define APPLE_PCIE_DART_INFO_ERR_ADDR   1ULL
#define APPLE_PCIE_DART_INFO_STATS      2ULL
#define APPLE_PCIE_DART_INFO_TCR_TTBR   3ULL

#define APPLE_PCIE_DART_MODE_UNKNOWN    0U
#define APPLE_PCIE_DART_MODE_BYPASS     1U
#define APPLE_PCIE_DART_MODE_TRANSLATED 2U

typedef struct apple_pcie_dart_info {
    bool     supported;
    uint32_t mode;          /* 0=unknown/unsupported, 1=bypass, 2=translated_32bit */
    uint32_t err_reg;       /* sel=0 low 32 bits */
    uint64_t err_addr;      /* sel=1 */
    uint32_t regions;       /* sel=2 high 32 bits */
    uint32_t mapped_bytes;  /* sel=2 low 32 bits */
    uint64_t tcr_ttbr;      /* sel=3 raw: (tcr0 << 32) | ttbr0 */
    uint32_t tcr0;          /* sel=3 high 32 bits */
    uint32_t ttbr0;         /* sel=3 low 32 bits */
} apple_pcie_dart_info_t;

/* Optional HVC transport override (used by Tier 1 host unit tests). */
typedef uint64_t (*apple_pcie_dart_hvc_fn_t)(uint64_t fid,
                                             uint64_t arg1,
                                             uint64_t arg2,
                                             uint64_t arg3);

void apple_pcie_dart_set_hvc_fn(apple_pcie_dart_hvc_fn_t fn);

/*
 * Map a contiguous guest physical DMA region into PCIe DART IOVA space.
 *
 * If EL2 DART HVC is unsupported or returns an error (0 / -1), gracefully falls
 * back to returning guest_pa with *out_mapped = false so bypass/legacy hosts
 * continue working unmodified.
 *
 * When EL2 returns a valid IOVA, sets *out_mapped = true and returns that IOVA.
 */
uint64_t apple_pcie_dart_map(uint64_t guest_pa, size_t size_bytes, bool *out_mapped);

/*
 * Unmap a previously DART-mapped IOVA range. Returns true if EL2 returned 0.
 */
bool apple_pcie_dart_unmap(uint64_t iova, size_t size_bytes);

/*
 * Query EL2 PCIe DART telemetry (mode, error register, fault address, stats,
 * TCR0/TTBR0). Returns true if EL2 supports WEL2_PCIE_DART_INFO.
 */
bool apple_pcie_dart_query_info(apple_pcie_dart_info_t *out_info);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_PCIE_DART_HVC_H_ */
