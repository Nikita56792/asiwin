/* SPDX-License-Identifier: MIT */
/*
 * brcm_soc.h - Broadcom BCM4387 / BCM4388 / BCM4378 Apple Silicon PCIe SoC
 *              table, backplane MMIO/config abstraction, ARMCR4/ARMCA7 reset
 *              sequences, and 16 KiB DART-safe DMA pool helpers.
 *
 * Freestanding C11: depends ONLY on <stdint.h>, <stddef.h>, <stdbool.h>.
 * Zero libc or Windows headers so it compiles identically for Windows 11 ARM64
 * (WDK 10.0.28000 / aarch64-pc-windows-msvc) and host Tier-1 ASan/UBSan tests.
 */

#ifndef APPLE_WLAN_BT_BRCM_SOC_H_
#define APPLE_WLAN_BT_BRCM_SOC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Status Codes
 * ========================================================================== */

typedef enum brcm_status {
    BRCM_OK              = 0,
    BRCM_ERR_INVALID_ARG = -1,
    BRCM_ERR_UNSUPPORTED = -2,
    BRCM_ERR_BAD_FORMAT  = -3,
    BRCM_ERR_NO_SPACE    = -4,
    BRCM_ERR_TIMEOUT     = -5,
    BRCM_ERR_NOT_READY   = -6,
    BRCM_ERR_HW_FAULT    = -7,
    BRCM_ERR_RING_FULL   = -8,
    BRCM_ERR_RING_EMPTY  = -9,
    BRCM_ERR_MISMATCH      = -10,
    BRCM_ERR_DMA_ALIGN     = -11,
    BRCM_ERR_FW_MISSING    = -12,
    BRCM_ERR_NVRAM_MISSING = -13
} brcm_status_t;

/* ==========================================================================
 * Freestanding Memory, Endianness, and Alignment Helpers
 * ========================================================================== */

/* Strict-aliasing-safe aligned word types for freestanding memory loops */
#if defined(__GNUC__) || defined(__clang__)
typedef uint64_t __attribute__((may_alias)) brcm_u64_alias_t;
typedef uint32_t __attribute__((may_alias)) brcm_u32_alias_t;
#else
typedef uint64_t brcm_u64_alias_t;
typedef uint32_t brcm_u32_alias_t;
#endif

static inline void brcm_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    while (len > 0U && (((uintptr_t)p & 7U) != 0U)) {
        *p++ = 0U;
        len--;
    }
    brcm_u64_alias_t *w = (brcm_u64_alias_t *)(void *)p;
    while (len >= 8U) {
        *w++ = 0ULL;
        len -= 8U;
    }
    p = (uint8_t *)w;
    while (len > 0U) {
        *p++ = 0U;
        len--;
    }
}

static inline void brcm_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (len >= 8U && (((uintptr_t)d & 7U) == ((uintptr_t)s & 7U))) {
        while (((uintptr_t)d & 7U) != 0U) {
            *d++ = *s++;
            len--;
        }
        brcm_u64_alias_t *dw = (brcm_u64_alias_t *)(void *)d;
        const brcm_u64_alias_t *sw = (const brcm_u64_alias_t *)(const void *)s;
        while (len >= 8U) {
            *dw++ = *sw++;
            len -= 8U;
        }
        d = (uint8_t *)dw;
        s = (const uint8_t *)sw;
    } else if (len >= 4U && (((uintptr_t)d & 3U) == ((uintptr_t)s & 3U))) {
        while (((uintptr_t)d & 3U) != 0U) {
            *d++ = *s++;
            len--;
        }
        brcm_u32_alias_t *dw = (brcm_u32_alias_t *)(void *)d;
        const brcm_u32_alias_t *sw = (const brcm_u32_alias_t *)(const void *)s;
        while (len >= 4U) {
            *dw++ = *sw++;
            len -= 4U;
        }
        d = (uint8_t *)dw;
        s = (const uint8_t *)sw;
    }
    while (len > 0U) {
        *d++ = *s++;
        len--;
    }
}

static inline int brcm_memcmp(const void *a, const void *b, size_t len)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < len; i++) {
        if (pa[i] != pb[i]) {
            return (int)pa[i] - (int)pb[i];
        }
    }
    return 0;
}

static inline uint16_t brcm_get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t brcm_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t brcm_get_le64(const uint8_t *p)
{
    return (uint64_t)brcm_get_le32(p) |
           ((uint64_t)brcm_get_le32(p + 4) << 32);
}

static inline void brcm_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void brcm_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void brcm_put_le64(uint8_t *p, uint64_t v)
{
    brcm_put_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    brcm_put_le32(p + 4, (uint32_t)(v >> 32));
}

/* ==========================================================================
 * Apple Silicon DART IOMMU DMA Alignment (16 KiB Granule)
 * ========================================================================== */

#define BRCM_DMA_GRANULE            16384U
#define BRCM_DMA_GRANULE_MASK       (BRCM_DMA_GRANULE - 1U)

static inline bool brcm_dma_is_aligned(uint64_t addr)
{
    return (addr & (uint64_t)BRCM_DMA_GRANULE_MASK) == 0ULL;
}

static inline uint64_t brcm_dma_align_up_u64(uint64_t val)
{
    return (val + (uint64_t)BRCM_DMA_GRANULE_MASK) & ~(uint64_t)BRCM_DMA_GRANULE_MASK;
}

static inline size_t brcm_dma_align_up_size(size_t val)
{
    return (val + (size_t)BRCM_DMA_GRANULE_MASK) & ~(size_t)BRCM_DMA_GRANULE_MASK;
}

typedef struct brcm_dma_buf {
    void     *vaddr;
    uint64_t  iova;
    size_t    size;
} brcm_dma_buf_t;

typedef struct brcm_dma_pool {
    uint8_t  *base_vaddr;
    uint64_t  base_iova;
    size_t    total_size;
    size_t    offset;
} brcm_dma_pool_t;

brcm_status_t brcm_dma_pool_init(brcm_dma_pool_t *pool,
                                 void            *base_vaddr,
                                 uint64_t         base_iova,
                                 size_t           total_size);

/* Allocates a DART-safe buffer aligned to at least 16 KiB (BRCM_DMA_GRANULE). */
brcm_status_t brcm_dma_pool_alloc(brcm_dma_pool_t *pool,
                                  size_t           size,
                                  brcm_dma_buf_t  *out_buf);

size_t brcm_dma_pool_remaining(const brcm_dma_pool_t *pool);

/* ==========================================================================
 * PCIe Vendor / Device IDs & Apple T6041 (M4 Max) Reference Windows
 * ========================================================================== */

#define BRCM_PCI_VENDOR_ID          0x14E4U

/* WLAN PCIe functions (real Apple Silicon Broadcom PCIe IDs) */
#define BRCM_PCI_DEV_BCM4378_WLAN   0x4425U  /* Apple M1 / M1 Pro / M1 Max */
#define BRCM_PCI_DEV_BCM4387_WLAN   0x4433U  /* Apple M1 Max/Ultra & M2 Air/Pro/Max */
#define BRCM_PCI_DEV_BCM4388_WLAN   0x4434U  /* Apple M2 / M3 / M4 Max (Mac16,5) */

/* Bluetooth PCIe functions */
#define BRCM_PCI_DEV_BCM4378_BT     0x5F69U  /* Apple M1 BT PCIe */
#define BRCM_PCI_DEV_BCM4387_BT     0x5F71U  /* Apple M2 Air/Pro/Max BCM4387 BT PCIe */
#define BRCM_PCI_DEV_BCM4388_BT     0x5F72U  /* Apple M2/M3/M4 Max BCM4388 BT PCIe */

/* Chip IDs (ChipCommon CHIPID[15:0]) */
#define BRCM_CHIP_ID_4378           0x4378U
#define BRCM_CHIP_ID_4387           0x4387U
#define BRCM_CHIP_ID_4388           0x4388U

/* Reference T6041 (Mac16,5) PCIe0 BAR assignments from IODeviceTree */
#define BRCM_T6041_WLAN_BAR0_BASE   0xB83000000ULL
#define BRCM_T6041_WLAN_BAR0_SIZE   0x10000U      /* 64 KiB */
#define BRCM_T6041_WLAN_BAR2_BASE   0xB82000000ULL
#define BRCM_T6041_WLAN_BAR2_SIZE   0x1000000U    /* 16 MiB */

#define BRCM_T6041_BT_BAR0_BASE     0xB83010000ULL
#define BRCM_T6041_BT_BAR0_SIZE     0x8000U       /* 32 KiB */
#define BRCM_T6041_BT_BAR2_BASE     0xB81000000ULL
#define BRCM_T6041_BT_BAR2_SIZE     0x1000000U    /* 16 MiB */

#define BRCM_T6041_DART_APCIE0_BASE 0x410000000ULL

/* ==========================================================================
 * Broadcom PCIe Config Space & Silicon Backplane (BCMA / AI) Constants
 * ========================================================================== */

/* PCI config space standard capability offsets & FLR/PM bits */
#define BRCM_PCI_CFG_VENDOR_DEVICE_ID   0x00U
#define BRCM_PCI_CFG_STATUS             0x06U
#define BRCM_PCI_CFG_CAP_PTR            0x34U
#define BRCM_PCI_CAP_ID_PM              0x01U
#define BRCM_PCI_CAP_ID_EXP             0x10U
#define BRCM_PCI_PM_CTRL_OFFSET         0x04U
#define BRCM_PCI_PM_CTRL_STATE_MASK     0x0003U
#define BRCM_PCI_EXP_DEVCAP_OFFSET      0x04U
#define BRCM_PCI_EXP_DEVCAP_FLR         (1U << 28)
#define BRCM_PCI_EXP_DEVCTL_OFFSET      0x08U
#define BRCM_PCI_EXP_DEVCTL_BCR_FLR     (1U << 15)
#define BRCM_PCI_EXP_DEVSTA_TRPND       (1U << 21) /* Bit 5 of DEVSTA (high 16b of offset 0x08) */

/* PCI config registers used to steer BAR0/BAR2 windows onto the AXI backplane */
#define BRCM_PCIE_CFG_BAR0_WIN          0x80U  /* Primary 4 KiB core/wrapper window */
#define BRCM_PCIE_CFG_BAR0_WRAPPERBASE  0x70U  /* Legacy wrapper window (not used on BCM4387 WLAN) */
#define BRCM_PCIE_CFG_BAR0_WIN2         0x74U  /* Secondary core window */
#define BRCM_PCIE_CFG_BAR0_CORE2_WIN    0x7CU  /* Core2 window */
#define BRCM_PCIE_CFG_BAR2_WIN          0x84U  /* BAR2 TCM window config */
#define BRCM_PCIE_CFG_INTMASK           0x94U  /* Legacy INTx mask (cleared in download state) */

/* Internal PCIe2 config registers accessed via PCIE2REG_CONFIGADDR / CONFIGDATA */
#define BRCM_PCIE_CFGREG_TLCNTRL_5       0x0054U /* Transaction Layer Control 5 (link error ack) */
#define BRCM_PCIE_CFGREG_REG_BAR2_CONFIG 0x04E0U /* BAR2 window size/config sync (brcmf_pcie_attach) */
#define BRCM_PCIE_CFGREG_REG_BAR3_CONFIG 0x04F4U /* BAR3 window config (PCIe2 rev >= 64) */

/* Real Apple Broadcom BCM4377/4378/4387/4388 BT Function 1 PCIe config registers (hci_bcm4377.c) */
#define BRCM_BT_PCIECFG_BAR0_WINDOW2        0x70U
#define BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW1  0x74U /* Default 0x18011000 */
#define BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW2  0x78U
#define BRCM_BT_PCIECFG_BAR0_WINDOW1        0x80U /* BT PCIe2 core: 0x18002000 on 4378/4387/4388 */
#define BRCM_BT_PCIECFG_BAR2_WINDOW         0x84U /* Default 0x19000000 */
#define BRCM_BT_PCIECFG_SUBSYSTEM_CTRL      0x88U

#define BRCM_BT_BAR0_WINDOW1_4387           0x18002000U
#define BRCM_BT_BAR0_WINDOW2_4378           0x1810A000U
#define BRCM_BT_BAR0_WINDOW2_4387           0x18109000U
#define BRCM_BT_BAR0_CORE2_WINDOW1_DEFAULT  0x18011000U
#define BRCM_BT_BAR0_CORE2_WINDOW2_4378     0x18107000U
#define BRCM_BT_BAR0_CORE2_WINDOW2_4387     0x18106000U
#define BRCM_BT_BAR2_WINDOW_DEFAULT         0x19000000U
#define BRCM_BT_SUBSYSTEM_CTRL_BIT16        (1U << 16)
#define BRCM_BT_SUBSYSTEM_CTRL_BIT19        (1U << 19)

#define BRCM_BAR0_WIN_SIZE              0x1000U /* 4 KiB per window */
#define BRCM_BAR0_CORE_OFFSET           0x0000U
#define BRCM_BAR0_WRAPPER_OFFSET        0x1000U /* Wrapper regs mapped at BAR0+0x1000 */
#define BRCM_BAR0_PCIE2_OFFSET          0x2000U /* Direct PCIe2 core regs on gen2 */

/* Standard Broadcom backplane core IDs */
#define BRCM_CORE_ID_CHIPCOMMON         0x800U
#define BRCM_CORE_ID_80211              0x812U
#define BRCM_CORE_ID_PCIE2              0x83CU
#define BRCM_CORE_ID_ARMCR4             0x83EU
#define BRCM_CORE_ID_ARMCA7             0x847U
#define BRCM_CORE_ID_SYSMEM             0x849U

/* ChipCommon registers (at 0x18000000) */
#define BRCM_CC_BASE_ADDR               0x18000000U
#define BRCM_CC_REG_CHIPID              0x0000U
#define BRCM_CC_REG_CAPABILITIES        0x0004U
#define BRCM_CC_REG_WATCHDOG            0x0080U
#define BRCM_CC_REG_EROMPTR             0x00FCU
#define BRCM_CC_REG_CLK_CTL_ST          0x01E0U
#define BRCM_CC_CHIPID_ID_MASK          0x0000FFFFU
#define BRCM_CC_CHIPID_REV_SHIFT        16U
#define BRCM_CC_CHIPID_REV_MASK         0x0000000FU

/* BCMA / AI DMP EROM descriptor constants */
#define BRCM_DMP_DESC_TYPE_MSK          0x0000000FU
#define BRCM_DMP_DESC_EMPTY             0x00000000U
#define BRCM_DMP_DESC_VALID             0x00000001U
#define BRCM_DMP_DESC_COMPONENT         0x00000001U
#define BRCM_DMP_DESC_MASTER_PORT       0x00000003U
#define BRCM_DMP_DESC_ADDRESS           0x00000005U
#define BRCM_DMP_DESC_ADDRSIZE_GT32     0x00000008U
#define BRCM_DMP_DESC_EOT               0x0000000FU

#define BRCM_MAX_D11_CORES              4U /* BCM4387 has 3 D11 cores */

#define BRCM_DMP_COMP_PARTNUM_MASK      0x000FFF00U
#define BRCM_DMP_COMP_PARTNUM_SHIFT     8U
#define BRCM_DMP_COMP_REVISION_MASK     0xFF000000U
#define BRCM_DMP_COMP_REVISION_SHIFT    24U

#define BRCM_DMP_SLAVE_ADDR_BASE        0xFFFFF000U
#define BRCM_DMP_SLAVE_TYPE_MASK        0x000000C0U
#define BRCM_DMP_SLAVE_TYPE_SHIFT       6U
#define BRCM_DMP_SLAVE_TYPE_SLAVE       0U
#define BRCM_DMP_SLAVE_TYPE_BRIDGE      1U
#define BRCM_DMP_SLAVE_TYPE_SWRAP       2U
#define BRCM_DMP_SLAVE_TYPE_MWRAP       3U
#define BRCM_DMP_SLAVE_SIZE_TYPE_MASK   0x00000030U
#define BRCM_DMP_SLAVE_SIZE_TYPE_SHIFT  4U
#define BRCM_DMP_SLAVE_SIZE_4K          0U
#define BRCM_DMP_SLAVE_SIZE_8K          1U
#define BRCM_DMP_SLAVE_SIZE_16K         2U
#define BRCM_DMP_SLAVE_SIZE_DESC        3U
#define BRCM_DMP_SLAVE_SIZE_MASK        0xFFFFF000U
#define BRCM_DMP_SLAVE_SIZE_4K_BYTES    0x00001000U
#define BRCM_DMP_SLAVE_SIZE_8K_BYTES    0x00002000U
#define BRCM_DMP_SLAVE_SIZE_16K_BYTES   0x00004000U

/* SYSMEM / SOCRAM core registers (brcmfmac chip.c, incl. SYSMEM corerev >= 12) */
#define BRCM_SYSMEM_REG_COREINFO        0x0000U
#define BRCM_SYSMEM_REG_BANKIDX         0x0010U
#define BRCM_SYSMEM_REG_BANKINFO        0x0040U
#define BRCM_SYSMEM_MEMTYPE_RAM         0U
#define BRCM_SYSMEM_BANKIDX_MEMTYPE_SH  8U
#define BRCM_SYSMEM_ROMNB_MASK          0x000003E0U
#define BRCM_SYSMEM_ROMNB_SHIFT         5U
#define BRCM_SYSMEM_SRNB_MASK           0x0000001FU
#define BRCM_SYSMEM_SRNB_SHIFT          0U
#define BRCM_SYSMEM_NEW_ROMNB_MASK      0xFF000000U
#define BRCM_SYSMEM_NEW_ROMNB_SHIFT     24U
#define BRCM_SYSMEM_NEW_SRNB_MASK       0x00FF0000U
#define BRCM_SYSMEM_NEW_SRNB_SHIFT      16U
#define BRCM_SYSMEM_BANKINFO_SZMASK     0x0000007FU
#define BRCM_SYSMEM_BANKINFO_SZBASE     8192U

/* D11 (802.11 MAC) wrapper IOCTRL bits (brcmf_chip_ca7_set_passive) */
#define BRCM_D11_IOCTL_PHYCLOCKEN       0x0004U
#define BRCM_D11_IOCTL_PHYRESET         0x0008U

/* AI/BCMA Agent Wrapper Registers (relative to core wrapper base) */
#define BRCM_WRAP_IOCTRL                0x0408U
#define BRCM_WRAP_IOST                  0x0500U
#define BRCM_WRAP_RESETCTL              0x0800U
#define BRCM_WRAP_RESETSTATUS           0x0804U

#define BRCM_IOCTRL_CLK                 0x0001U
#define BRCM_IOCTRL_FGC                 0x0002U
#define BRCM_IOCTRL_CPUHALT             0x0020U /* ARMCR4 / ARMCA7 halt bit */
#define BRCM_RESETCTL_RESET             0x0001U

/* ARMCR4 / ARMCA7 core registers (exact upstream Linux chip.c) */
#define BRCM_ARMCR4_CAP                 0x0004U
#define BRCM_ARMCR4_BANKIDX             0x0040U
#define BRCM_ARMCR4_BANKINFO            0x0044U
#define BRCM_ARMCR4_BANKPDA             0x004CU
#define BRCM_ARMCR4_TCBANB_MASK         0x0000000FU
#define BRCM_ARMCR4_TCBANB_SHIFT        0U
#define BRCM_ARMCR4_TCBBNB_MASK         0x000000F0U
#define BRCM_ARMCR4_TCBBNB_SHIFT        4U
#define BRCM_ARMCR4_BSZ_MASK            0x0000007FU
#define BRCM_ARMCR4_BSZ_MULT            8192U
#define BRCM_ARMCR4_BLK_1K_MASK         0x00000200U /* BCM4387 1 KiB trailing TCM blocks */

#define BRCM_ARMCA7_CORECONTROL         0x0000U
#define BRCM_ARMCA7_RESETVEC_LO         0x0028U

/* PCIe2 Core registers (within PCIe2 core window) */
#define BRCM_PCIE2_CLK_CONTROL          0x0000U
#define BRCM_PCIE2_CONFIGADDR           0x0120U
#define BRCM_PCIE2_CONFIGDATA           0x0124U
#define BRCM_PCIE2_H2D_MAILBOX_0        0x0140U
#define BRCM_PCIE2_H2D_MAILBOX_1        0x0144U
#define BRCM_PCIE2_INT_STATUS           0x0200U
#define BRCM_PCIE2_INT_MASK             0x0204U
#define BRCM_PCIE2_MAILBOX_INT          0x0248U
#define BRCM_PCIE2_MAILBOX_MASK         0x024CU
#define BRCM_PCIE2_H2D_MB_DATA_ADDR     0x0148U
#define BRCM_PCIE2_D2H_MB_DATA_ADDR     0x014CU

/* PCIe2 64-bit Core registers (rev >= 64: BCM4378 / BCM4387 / BCM4388, Linux brcmfmac pcie.c) */
#define BRCM_PCIE2_64_H2D_MAILBOX_0     0x0A20U
#define BRCM_PCIE2_64_H2D_MAILBOX_1     0x0A24U
#define BRCM_PCIE2_64_INT_STATUS        0x0C10U
#define BRCM_PCIE2_64_INT_MASK          0x0C14U
#define BRCM_PCIE2_64_MAILBOX_INT       0x0C30U
#define BRCM_PCIE2_64_MAILBOX_MASK      0x0C34U

/* ==========================================================================
 * Chip Function & CPU Architecture Types
 * ========================================================================== */

typedef enum brcm_func_type {
    BRCM_FUNC_WLAN = 0,
    BRCM_FUNC_BT   = 1
} brcm_func_type_t;

typedef enum brcm_cpu_type {
    BRCM_CPU_NONE   = 0,
    BRCM_CPU_ARMCR4 = 1, /* BCM4378 */
    BRCM_CPU_ARMCA7 = 2  /* BCM4387, BCM4388 */
} brcm_cpu_type_t;

typedef struct brcm_chip_profile {
    uint16_t         vendor_id;
    uint16_t         device_id;
    uint16_t         chip_id;
    uint8_t          default_rev;
    brcm_func_type_t func;
    brcm_cpu_type_t  cpu_type;
    const char      *name;
    const char      *fw_prefix;       /* e.g. "brcmfmac4387c2-pcie" */
    uint32_t         bar0_min_size;
    uint32_t         bar2_min_size;
    uint32_t         cc_base;         /* ChipCommon backplane addr */
    uint32_t         arm_core_base;   /* ARMCR4 / ARMCA7 core addr */
    uint32_t         arm_wrap_base;   /* ARM core AI wrapper addr */
    uint32_t         pcie2_core_base; /* PCIe2 core addr */
    uint32_t         pcie2_wrap_base; /* PCIe2 wrapper addr */
    uint32_t         tcm_base;        /* On-chip TCM RAM base address */
    uint32_t         tcm_size;        /* On-chip TCM RAM size in bytes */
    uint32_t         fw_load_offset;  /* Offset inside BAR2 TCM for FW */
    uint32_t         max_flowrings;   /* MsgBuf flow ring capacity (WLAN) */
} brcm_chip_profile_t;

/* ==========================================================================
 * Abstract Bus Operations (implemented by WDK shell or host test simulator)
 * ========================================================================== */

typedef struct brcm_bus_ops {
    uint32_t (*bar0_read32)(void *ctx, uint32_t offset);
    void     (*bar0_write32)(void *ctx, uint32_t offset, uint32_t val);
    uint32_t (*bar2_read32)(void *ctx, uint32_t offset);
    void     (*bar2_write32)(void *ctx, uint32_t offset, uint32_t val);
    void     (*bar2_read_block)(void *ctx, uint32_t offset, void *dst, size_t len);
    void     (*bar2_write_block)(void *ctx, uint32_t offset, const void *src, size_t len);
    uint32_t (*cfg_read32)(void *ctx, uint32_t offset);
    void     (*cfg_write32)(void *ctx, uint32_t offset, uint32_t val);
    void     (*barrier)(void *ctx);
    void     (*stall_us)(void *ctx, uint32_t us);
} brcm_bus_ops_t;

typedef struct brcm_device {
    const brcm_chip_profile_t *profile;
    const brcm_bus_ops_t      *ops;
    void                      *ops_ctx;
    uint16_t                   chip_id;
    uint8_t                    chip_rev;
    uint32_t                   bar0_size;
    uint32_t                   bar2_size;
    uint32_t                   cur_bar0_win;
    uint32_t                   cur_wrap_win;
    /* Runtime backplane geometry (EROM-discovered on real silicon, profile defaults otherwise) */
    brcm_cpu_type_t            cpu_type;
    uint32_t                   cc_base;
    uint32_t                   arm_core_base;
    uint32_t                   arm_wrap_base;
    uint32_t                   pcie2_core_base;
    uint32_t                   pcie2_wrap_base;
    uint16_t                   pcie2_rev;
    uint32_t                   sysmem_core_base;
    uint32_t                   sysmem_wrap_base;
    uint16_t                   sysmem_rev;
    uint32_t                   d11_core_base;
    uint32_t                   d11_wrap_base;
    uint32_t                   d11_core_base2;
    uint32_t                   d11_wrap_base2;
    uint32_t                   d11_core_bases[BRCM_MAX_D11_CORES];
    uint32_t                   d11_wrap_bases[BRCM_MAX_D11_CORES];
    uint32_t                   d11_core_count;
    uint32_t                   tcm_base;
    uint32_t                   tcm_size;
    bool                       erom_probed;
    bool                       pcie2_is_64;
    bool                       sysmem_has_rom0;
    bool                       skip_reset_vector;
    bool                       bar2_synced;
    bool                       initialized;
} brcm_device_t;

/* PCIe2 core register offset helpers (selects rev>=64 64-bit offsets on real BCM4378/4387/4388) */
static inline uint32_t brcm_pcie2_h2d_mb0_off(const brcm_device_t *dev)
{
    return (dev != NULL && dev->pcie2_is_64) ? BRCM_PCIE2_64_H2D_MAILBOX_0 : BRCM_PCIE2_H2D_MAILBOX_0;
}

static inline uint32_t brcm_pcie2_h2d_mb1_off(const brcm_device_t *dev)
{
    return (dev != NULL && dev->pcie2_is_64) ? BRCM_PCIE2_64_H2D_MAILBOX_1 : BRCM_PCIE2_H2D_MAILBOX_1;
}

static inline uint32_t brcm_pcie2_mb_int_off(const brcm_device_t *dev)
{
    return (dev != NULL && dev->pcie2_is_64) ? BRCM_PCIE2_64_MAILBOX_INT : BRCM_PCIE2_MAILBOX_INT;
}

static inline uint32_t brcm_pcie2_mb_mask_off(const brcm_device_t *dev)
{
    return (dev != NULL && dev->pcie2_is_64) ? BRCM_PCIE2_64_MAILBOX_MASK : BRCM_PCIE2_MAILBOX_MASK;
}

static inline uint32_t brcm_pcie2_int_mask_off(const brcm_device_t *dev)
{
    return (dev != NULL && dev->pcie2_is_64) ? BRCM_PCIE2_64_INT_MASK : BRCM_PCIE2_INT_MASK;
}

/* ==========================================================================
 * Chip Table & Backplane API
 * ========================================================================== */

const brcm_chip_profile_t *brcm_lookup_pci_device(uint16_t vendor_id,
                                                  uint16_t device_id);
size_t brcm_chip_profile_count(void);
const brcm_chip_profile_t *brcm_chip_profile_at(size_t index);

brcm_status_t brcm_device_init(brcm_device_t        *dev,
                               uint16_t              vendor_id,
                               uint16_t              device_id,
                               uint32_t              bar0_size,
                               uint32_t              bar2_size,
                               const brcm_bus_ops_t *ops,
                               void                 *ops_ctx);

brcm_status_t brcm_set_bar0_window(brcm_device_t *dev, uint32_t bp_addr);
brcm_status_t brcm_set_wrapper_window(brcm_device_t *dev, uint32_t wrap_addr);
brcm_status_t brcm_pcie_sync_bar2_config(brcm_device_t *dev);
brcm_status_t brcm_bt_program_windows(brcm_device_t *dev);

uint32_t brcm_bp_read32(brcm_device_t *dev, uint32_t bp_addr);
void     brcm_bp_write32(brcm_device_t *dev, uint32_t bp_addr, uint32_t val);

uint32_t brcm_wrap_read32(brcm_device_t *dev, uint32_t wrap_base, uint32_t reg);
void     brcm_wrap_write32(brcm_device_t *dev, uint32_t wrap_base, uint32_t reg, uint32_t val);

/* Backplane core reset primitives */
bool          brcm_core_is_up(brcm_device_t *dev, uint32_t wrap_base);
brcm_status_t brcm_core_disable_ex(brcm_device_t *dev, uint32_t wrap_base,
                                   uint32_t prereset, uint32_t reset);
brcm_status_t brcm_core_disable(brcm_device_t *dev, uint32_t wrap_base, uint32_t ioctrl_bits);
brcm_status_t brcm_core_reset_ex(brcm_device_t *dev, uint32_t wrap_base,
                                 uint32_t prereset, uint32_t reset, uint32_t postreset);
brcm_status_t brcm_core_reset(brcm_device_t *dev, uint32_t wrap_base, uint32_t ioctrl_bits);

/* ARMCR4 (BCM4378) and ARMCA7 (BCM4387 / BCM4388) firmware boot sequences */
brcm_status_t brcm_armcr4_halt(brcm_device_t *dev);
brcm_status_t brcm_armcr4_boot(brcm_device_t *dev, uint32_t reset_vec_word);

brcm_status_t brcm_armca7_halt(brcm_device_t *dev);
brcm_status_t brcm_armca7_boot(brcm_device_t *dev, uint32_t reset_vec_addr);

/* Unified SoC-agnostic helpers */
brcm_status_t brcm_chip_reset_for_fw(brcm_device_t *dev);
brcm_status_t brcm_chip_start_fw(brcm_device_t *dev, uint32_t reset_vec);

/* PCIe Function-Level Reset (FLR) & D0/D3 power-state transitions */
brcm_status_t brcm_pcie_flr(brcm_device_t *dev);
brcm_status_t brcm_pcie_set_power_state(brcm_device_t *dev, uint32_t d_state);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_WLAN_BT_BRCM_SOC_H_ */
