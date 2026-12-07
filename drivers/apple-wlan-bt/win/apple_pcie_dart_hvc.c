/* SPDX-License-Identifier: MIT */
/*
 * apple_pcie_dart_hvc.c - Shared Apple Silicon EL2 SMCCC64 PCIe DART HVC
 *                         wrapper for AppleWlanBt (Wi-Fi + Bluetooth).
 *
 * Freestanding C11 (zero libc, zero FPU/NEON) so it compiles cleanly under
 * both WDK ARM64 /W4 /WX /analyze and Tier 1 host ASan/UBSan + msvc-check.
 */

#include "apple_pcie_dart_hvc.h"

#if defined(_MSC_VER) && defined(_M_ARM64) && !defined(APPLE_PCIE_DART_HOST_TEST)
extern uint64_t ApplePcieDartHvcCall(uint64_t Fid,
                                     uint64_t Arg1,
                                     uint64_t Arg2,
                                     uint64_t Arg3);
#elif defined(__aarch64__) && !defined(_MSC_VER) && !defined(APPLE_PCIE_DART_HOST_TEST)
static uint64_t ApplePcieDartHvcCall(uint64_t Fid,
                                     uint64_t Arg1,
                                     uint64_t Arg2,
                                     uint64_t Arg3)
{
    register uint64_t x0 __asm__("x0") = Fid;
    register uint64_t x1 __asm__("x1") = Arg1;
    register uint64_t x2 __asm__("x2") = Arg2;
    register uint64_t x3 __asm__("x3") = Arg3;
    __asm__ volatile("dmb sy\n\t"
                     "hvc #0\n\t"
                     "dmb sy"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "memory");
    return x0;
}
#else
static uint64_t ApplePcieDartHvcCall(uint64_t Fid,
                                     uint64_t Arg1,
                                     uint64_t Arg2,
                                     uint64_t Arg3)
{
    (void)Fid;
    (void)Arg1;
    (void)Arg2;
    (void)Arg3;
    return ~0ULL;
}
#endif

static apple_pcie_dart_hvc_fn_t g_dart_hvc_override = NULL;

void apple_pcie_dart_set_hvc_fn(apple_pcie_dart_hvc_fn_t fn)
{
    g_dart_hvc_override = fn;
}

static uint64_t apple_pcie_dart_invoke(uint64_t fid,
                                       uint64_t arg1,
                                       uint64_t arg2,
                                       uint64_t arg3)
{
    apple_pcie_dart_hvc_fn_t fn = g_dart_hvc_override;
    if (fn != NULL) {
        return fn(fid, arg1, arg2, arg3);
    }
    return ApplePcieDartHvcCall(fid, arg1, arg2, arg3);
}

static bool apple_pcie_dart_is_smccc_err(uint64_t val)
{
    /* Catch SMCCC32 UNKNOWN (0xFFFFFFFF) and SMCCC64 negative errors (-1..-4096). */
    return (val == 0xFFFFFFFFULL || val >= 0xFFFFFFFFFFFFF000ULL);
}

uint64_t apple_pcie_dart_map(uint64_t guest_pa, size_t size_bytes, bool *out_mapped)
{
    if (out_mapped != NULL) {
        *out_mapped = false;
    }
    if (guest_pa == 0ULL || size_bytes == 0U) {
        return guest_pa;
    }

    uint64_t ret = apple_pcie_dart_invoke(WEL2_PCIE_DART_MAP,
                                          guest_pa,
                                          (uint64_t)size_bytes,
                                          0ULL);
    if (ret == 0ULL || apple_pcie_dart_is_smccc_err(ret)) {
        /* EL2 DART HVC unsupported or mapping failed: gracefully fall back to guest_pa */
        return guest_pa;
    }

    if (out_mapped != NULL) {
        *out_mapped = true;
    }
    return ret;
}

bool apple_pcie_dart_unmap(uint64_t iova, size_t size_bytes)
{
    if (iova == 0ULL || size_bytes == 0U) {
        return false;
    }
    uint64_t ret = apple_pcie_dart_invoke(WEL2_PCIE_DART_UNMAP,
                                          iova,
                                          (uint64_t)size_bytes,
                                          0ULL);
    return (ret == 0ULL);
}

bool apple_pcie_dart_query_info(apple_pcie_dart_info_t *out_info)
{
    if (out_info == NULL) {
        return false;
    }

    out_info->supported    = false;
    out_info->mode         = APPLE_PCIE_DART_MODE_UNKNOWN;
    out_info->err_reg      = 0U;
    out_info->err_addr     = 0ULL;
    out_info->regions      = 0U;
    out_info->mapped_bytes = 0U;
    out_info->tcr_ttbr     = 0ULL;
    out_info->tcr0         = 0U;
    out_info->ttbr0        = 0U;

    uint64_t s0 = apple_pcie_dart_invoke(WEL2_PCIE_DART_INFO,
                                         APPLE_PCIE_DART_INFO_MODE_ERR,
                                         0ULL,
                                         0ULL);
    if (apple_pcie_dart_is_smccc_err(s0)) {
        return false;
    }

    out_info->supported = true;
    out_info->mode      = (uint32_t)(s0 >> 32);
    out_info->err_reg   = (uint32_t)(s0 & 0xFFFFFFFFULL);

    uint64_t s1 = apple_pcie_dart_invoke(WEL2_PCIE_DART_INFO,
                                         APPLE_PCIE_DART_INFO_ERR_ADDR,
                                         0ULL,
                                         0ULL);
    if (!apple_pcie_dart_is_smccc_err(s1)) {
        out_info->err_addr = s1;
    }

    uint64_t s2 = apple_pcie_dart_invoke(WEL2_PCIE_DART_INFO,
                                         APPLE_PCIE_DART_INFO_STATS,
                                         0ULL,
                                         0ULL);
    if (!apple_pcie_dart_is_smccc_err(s2)) {
        out_info->regions      = (uint32_t)(s2 >> 32);
        out_info->mapped_bytes = (uint32_t)(s2 & 0xFFFFFFFFULL);
    }

    uint64_t s3 = apple_pcie_dart_invoke(WEL2_PCIE_DART_INFO,
                                         APPLE_PCIE_DART_INFO_TCR_TTBR,
                                         0ULL,
                                         0ULL);
    if (!apple_pcie_dart_is_smccc_err(s3)) {
        out_info->tcr_ttbr = s3;
        out_info->tcr0     = (uint32_t)(s3 >> 32);
        out_info->ttbr0    = (uint32_t)(s3 & 0xFFFFFFFFULL);
    }

    return true;
}
