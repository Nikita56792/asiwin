/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_isp_core.h - Freestanding Multi-SoC Apple Camera ISP Core
 *
 * Covers:
 *   1. Multi-SoC Apple ISP hardware profile table:
 *      T8103 (M1 720p), T8112 (M2 Air 1080p - live ADT), T6020/T6021 (M2 Pro/Max 1080p),
 *      T8132 (M4 12MP Center Stage), T6041 (M4 Max 12MP Center Stage - live IODT).
 *   2. DART-ISP 16 KiB stream DMA allocator & 64-bit PA IOVA mapper
 *      (64-bit safe above 32 GiB and above 1 TB DRAM).
 *   3. ASC / RTKit v12 ISP coprocessor mailbox client (cold boot + warm attach,
 *      MGMT / CRASHLOG / SYSLOG / DEBUG / IOREPORT / OSLOG / CISP endpoints).
 *   4. Apple ISP IPC channel ring-buffer protocol (Asahi Linux apple-isp model:
 *      TERMINAL, IO, DEBUG, BUF_H2T, BUF_T2H, SHAREDMALLOC, IO_T2H with 64-byte entries).
 *   5. Video frame pipeline (1280x720@30, 1920x1080@30 NV12), AE/AWB controls,
 *      hardware privacy indicator tracking, and zero-FPU NV12->YUY2 / NV12->BGRA32 converters.
 *
 * Freestanding C11: zero libc dependencies, zero floating-point operations.
 */

#ifndef APPLE_ISP_CORE_H_
#define APPLE_ISP_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Common Status Codes & Constants
 * ========================================================================== */

typedef enum apple_isp_status {
    APPLE_ISP_OK              = 0,
    APPLE_ISP_EMPTY           = 1,
    APPLE_ISP_ERR_ARG         = -1,
    APPLE_ISP_ERR_UNSUPPORTED = -2,
    APPLE_ISP_ERR_NOMEM       = -3,
    APPLE_ISP_ERR_TIMEOUT     = -4,
    APPLE_ISP_ERR_PROTO       = -5,
    APPLE_ISP_ERR_STATE       = -6,
    APPLE_ISP_ERR_BOUNDS      = -7,
    APPLE_ISP_ERR_BUSY        = -8,
    APPLE_ISP_ERR_CRASHED     = -9,
    APPLE_ISP_ERR_NO_HW       = -10
} apple_isp_status_t;

/* 16 KiB Apple Silicon IOMMU / DART page geometry */
#define APPLE_ISP_PAGE_SHIFT           14u
#define APPLE_ISP_PAGE_SIZE            (1u << APPLE_ISP_PAGE_SHIFT) /* 16384 */
#define APPLE_ISP_PAGE_MASK            ((uint64_t)APPLE_ISP_PAGE_SIZE - 1ULL)

/* Bounded poll limits (never infinite spin) */
#define APPLE_ISP_DART_TLB_MAX_POLLS   10000u
#define APPLE_ISP_MBOX_MAX_POLLS       10000u
#define APPLE_ISP_PMGR_MAX_POLLS       10000u
#define APPLE_ISP_RTKIT_BOOT_MAX_STEPS 256u
#define APPLE_ISP_IPC_MAX_DRAIN        64u

/* Video resolution & frame pipeline limits */
#define APPLE_ISP_MIN_WIDTH            64u
#define APPLE_ISP_MIN_HEIGHT           64u
#define APPLE_ISP_HD720_WIDTH          1280u
#define APPLE_ISP_HD720_HEIGHT         720u
#define APPLE_ISP_FHD1080_WIDTH        1920u
#define APPLE_ISP_FHD1080_HEIGHT       1080u
#define APPLE_ISP_QHD1440_WIDTH        2560u
#define APPLE_ISP_QHD1440_HEIGHT       1440u
#define APPLE_ISP_MP12_WIDTH           4032u
#define APPLE_ISP_MP12_HEIGHT          3024u
#define APPLE_ISP_DEFAULT_FPS          30u
#define APPLE_ISP_MAX_FRAME_BUFS       8u

/* MMIO register bank selectors */
#define APPLE_ISP_BANK_ISP             0u
#define APPLE_ISP_BANK_ASC             1u
#define APPLE_ISP_BANK_DART            2u
#define APPLE_ISP_BANK_AUX             3u
#define APPLE_ISP_BANK_CISP_MBOX       4u
#define APPLE_ISP_BANK_DART1           5u
#define APPLE_ISP_BANK_DART2           6u

typedef struct apple_isp_mmio_ops {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t bank, uint32_t offset);
    void (*write32)(void *ctx, uint32_t bank, uint32_t offset, uint32_t val);
    uint64_t (*read64)(void *ctx, uint32_t bank, uint32_t offset);
    void (*write64)(void *ctx, uint32_t bank, uint32_t offset, uint64_t val);
    void (*udelay)(void *ctx, uint32_t us);
} apple_isp_mmio_ops_t;

/* ==========================================================================
 * 1. Multi-SoC Apple ISP Hardware Profile Table
 * ========================================================================== */

typedef enum apple_isp_soc_id {
    APPLE_ISP_SOC_UNKNOWN = 0,
    APPLE_ISP_SOC_T8103   = 0x8103u, /* Apple M1 (720p FaceTime HD) */
    APPLE_ISP_SOC_T8112   = 0x8112u, /* Apple M2 Air (1080p FaceTime HD) */
    APPLE_ISP_SOC_T6020   = 0x6020u, /* Apple M2 Pro (1080p FaceTime HD) */
    APPLE_ISP_SOC_T6021   = 0x6021u, /* Apple M2 Max (1080p FaceTime HD) */
    APPLE_ISP_SOC_T8132   = 0x8132u, /* Apple M4 (12MP Center Stage) */
    APPLE_ISP_SOC_T6040   = 0x6040u, /* Apple M4 Pro (12MP Center Stage) */
    APPLE_ISP_SOC_T6041   = 0x6041u  /* Apple M4 Max (12MP Center Stage) */
} apple_isp_soc_id_t;

typedef enum apple_isp_fw_gen {
    APPLE_ISP_GEN_H13 = 13u, /* M1 */
    APPLE_ISP_GEN_H14 = 14u, /* M2 / M2 Pro / M2 Max */
    APPLE_ISP_GEN_H16 = 16u  /* M4 / M4 Max */
} apple_isp_fw_gen_t;

typedef enum apple_isp_dart_type {
    APPLE_ISP_DART_T8020 = 1u, /* M1 DART (tcr=0x100, ttbr=0x200, 16-32 SIDs) */
    APPLE_ISP_DART_T8110 = 2u  /* M2/M4 DART (tcr=0x1000, ttbr=0x1400, 256 SIDs) */
} apple_isp_dart_type_t;

typedef struct apple_isp_soc_profile {
    apple_isp_soc_id_t    soc_id;
    apple_isp_fw_gen_t    fw_gen;
    const char           *soc_name;
    const char           *marketing_name;
    const char           *acpi_hid;
    const char           *sensor_desc;

    /* Physical MMIO bases from real ADT / IODT manifests */
    uint64_t              isp_base;
    uint32_t              isp_size;
    uint32_t              asc_mbox_offset; /* Offset of ASC mailbox within ASC bank */
    uint64_t              aux_pmgr_base;
    uint32_t              aux_pmgr_size;
    uint64_t              dart_base;
    uint32_t              dart_size;
    apple_isp_dart_type_t dart_type;
    uint32_t              dart_sid_count;
    uint32_t              dart_default_sid;

    /* Interrupts (AIC/AIC2/AIC3 numbers from ADT/IODT) */
    uint32_t              isp_irqs[4];
    uint32_t              dart_irq;

    /* Memory / DMA architecture */
    uint32_t              pa_bits;       /* 36 (M1/M2) or 42 (M2 Pro/Max, M4/Max) */
    uint64_t              dram_base;     /* 0x800000000 (32 GiB) or 0x10000000000 (1 TB) */
    uint64_t              iova_base;     /* ISP firmware IOVA window start */
    uint64_t              iova_size;     /* ISP firmware IOVA window size */

    /* Camera sensor capabilities */
    uint32_t              max_width;
    uint32_t              max_height;
    uint32_t              max_fps;
    uint32_t              sensor_mp;
    bool                  has_center_stage;
} apple_isp_soc_profile_t;

size_t apple_isp_profile_count(void);
const apple_isp_soc_profile_t *apple_isp_profile_at(size_t index);
const apple_isp_soc_profile_t *apple_isp_find_profile_by_chip_id(uint32_t chip_id);
const apple_isp_soc_profile_t *apple_isp_find_profile_by_hid(const char *hid);
const apple_isp_soc_profile_t *apple_isp_find_profile_by_base(uint64_t isp_base,
                                                              uint64_t dart_base,
                                                              uint32_t dart_size);
bool apple_isp_profile_supports_mode(const apple_isp_soc_profile_t *prof,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t fps);

/* ==========================================================================
 * 2. DART-ISP 16 KiB Stream DMA Allocator & 64-bit IOVA Mapper
 * ========================================================================== */

/* DART capability / identification registers (read-only) */
#define APPLE_DART_PARAMS1                 0x0000u
#define APPLE_DART_PARAMS1_PAGE_SHIFT_MASK 0x0F000000u
#define APPLE_DART_PARAMS1_PAGE_SHIFT_POS  24u
#define APPLE_DART_PARAMS1_16K_PAGE_SHIFT  14u /* LOG2_PGSZ: (1u << 14) == 16 KiB (verified vs dart8110.py & apple-dart.c) */
#define APPLE_DART_PARAMS2                 0x0004u
/* T8110 PARAMS3 (0x08): PA_WIDTH=[29:24], VA_WIDTH=[21:16], VER_MAJ=[15:8], VER_MIN=[7:0] */
#define APPLE_DART_T8110_PARAMS3           0x0008u
#define APPLE_DART_T8110_PARAMS4           0x000Cu
#define APPLE_DART_T8110_PARAMS3_PA_SHIFT  24u
#define APPLE_DART_T8110_PARAMS3_PA_MASK   0x3Fu
#define APPLE_DART_T8110_PARAMS3_VA_SHIFT  16u
#define APPLE_DART_T8110_PARAMS3_VA_MASK   0x3Fu
#define APPLE_DART_T8110_PARAMS3_MAJ_SHIFT 8u
#define APPLE_DART_T8110_PARAMS3_MAJ_MASK  0xFFu
#define APPLE_DART_T8110_PARAMS3_MIN_SHIFT 0u
#define APPLE_DART_T8110_PARAMS3_MIN_MASK  0xFFu
#define APPLE_DART_T8110_PARAMS4_SIDS_MASK 0x1FFu

#define APPLE_DART_BAR_MIN_SIZE            0x00004000u
#define APPLE_DART_BAR_MAX_SIZE            0x00010000u

/* DART-T8020 registers */
#define APPLE_DART_T8020_TLB_OP            0x0020u
#define APPLE_DART_T8020_TLB_OP_FLUSH      (1u << 20)
#define APPLE_DART_T8020_TLB_OP_BUSY       (1u << 2)
#define APPLE_DART_T8020_TLB_SIDMASK       0x0034u
#define APPLE_DART_T8020_TCR_BASE          0x0100u
#define APPLE_DART_T8020_TCR_TRANSLATE_EN  (1u << 7)
#define APPLE_DART_T8020_TTBR_BASE         0x0200u
#define APPLE_DART_T8020_TTBR_STRIDE       16u
#define APPLE_DART_T8020_TTBR_VALID        (1u << 31)

/* DART-T8110 registers (M2 / M2 Pro/Max / M4 / M4 Max — matches m1n1 dart.c) */
#define APPLE_DART_T8110_TLB_OP            0x0080u
#define APPLE_DART_T8110_TLB_OP_FLUSH_ALL  (0u << 8)
#define APPLE_DART_T8110_TLB_OP_FLUSH_SID  (1u << 8)
#define APPLE_DART_T8110_TLB_OP_BUSY       (1u << 31)
#define APPLE_DART_T8110_TLB_SID_MASK      0x00FFu
#define APPLE_DART_T8110_PROTECT           0x0200u
#define APPLE_DART_T8110_PROTECT_TTBR_TCR  (1u << 0)
#define APPLE_DART_T8110_ENABLE_STREAMS    0x0C00u
#define APPLE_DART_T8110_DISABLE_STREAMS   0x0C20u
#define APPLE_DART_T8110_TCR_BASE          0x1000u
#define APPLE_DART_T8110_TCR_TRANSLATE_EN  (1u << 0)
#define APPLE_DART_T8110_TCR_BYPASS_DART   (1u << 1)
#define APPLE_DART_T8110_TCR_BYPASS_DAPF   (1u << 2)
#define APPLE_DART_T8110_TCR_FOUR_LEVEL    (1u << 3) /* 41/42-bit IAS: TTBR->L0->L1->L2 */
#define APPLE_DART_T8110_TTBR_BASE         0x1400u
#define APPLE_DART_T8110_TTBR_VALID        (1u << 0)
#define APPLE_DART_T8110_TTBR_ADDR_SHIFT   2u
#define APPLE_DART_T8110_TTBR_MAX_PA_BITS  42u /* TTBR bits [29:2] hold 28-bit PFN << 14 = 42-bit PA */
#define APPLE_DART_T8110_TTBR_MAX_PA       (1ULL << APPLE_DART_T8110_TTBR_MAX_PA_BITS)

/* DART 16 KiB multi-level page-table geometry (L0 -> L1 -> L2) */
#define APPLE_DART_ENTRIES_PER_TABLE       2048u /* 16 KiB / 8 bytes */
#define APPLE_DART_L0_SHIFT                36u   /* IOVA bits [46:36] -> 11-bit L0 index */
#define APPLE_DART_L1_SHIFT                25u   /* IOVA bits [35:25] -> 11-bit L1 index */
#define APPLE_DART_L2_SHIFT                14u   /* IOVA bits [24:14] -> 11-bit L2 index */
#define APPLE_DART_INDEX_MASK              0x7FFu
#define APPLE_DART_L1_SPAN_BYTES           (1ULL << APPLE_DART_L0_SHIFT) /* 64 GiB per L0 entry */
#define APPLE_DART_L2_SPAN_BYTES           ((uint64_t)APPLE_DART_ENTRIES_PER_TABLE * APPLE_ISP_PAGE_SIZE)
#define APPLE_DART_MIN_2LEVEL_ENTRIES      (2u * APPLE_DART_ENTRIES_PER_TABLE) /* L1 + >=1 L2 */
#define APPLE_DART_MIN_3LEVEL_ENTRIES      (3u * APPLE_DART_ENTRIES_PER_TABLE) /* L0 + L1 + >=1 L2 */
#define APPLE_ISP_DART_T8132_MAX_VA_BITS   41u /* T8132 dart-isp 41-bit IOVA ceiling */
#define APPLE_ISP_DART_T8132_MAX_IOVA      (1ULL << APPLE_ISP_DART_T8132_MAX_VA_BITS)

/* DART PTE flags & masks (verified against m1n1 src/dart.c & Linux io-pgtable-dart.c) */
#define APPLE_DART_PTE_VALID               0x3ULL  /* T8020: VALID (bit 0) | DISABLE_SP (bit 1) */
#define APPLE_DART_PROT_READ               (1u << 0)
#define APPLE_DART_PROT_WRITE              (1u << 1)
#define APPLE_DART_PROT_RW                 (APPLE_DART_PROT_READ | APPLE_DART_PROT_WRITE)

#define APPLE_DART_T8020_PTE_NO_WRITE      (1ULL << 7)
#define APPLE_DART_T8020_PTE_NO_READ       (1ULL << 8)

/* Real Apple DART2 (T6000 / T8110 / T8112 / T6020 / T8132 / T6041) PTE format:
 *   bit  0       = VALID (1)
 *   bit  1       = NO_CACHE (0 = cacheable)
 *   bit  2       = NO_WRITE
 *   bit  3       = NO_READ
 *   bits [39:10] = PA[43:14] (PA >> 4, covering up to 44-bit PA = 16 TB)
 *   bits [51:40] = SUBPAGE_END (0xFFF = full 16 KiB page)
 *   bits [63:52] = SUBPAGE_START (0x000)
 */
#define APPLE_DART_T8110_PTE_VALID         (1ULL << 0)
#define APPLE_DART_T8110_PTE_NO_CACHE      (1ULL << 1)
#define APPLE_DART_T8110_PTE_NO_WRITE      (1ULL << 2)
#define APPLE_DART_T8110_PTE_NO_READ       (1ULL << 3)
#define APPLE_DART_T8110_PTE_PADDR_SHIFT   4u
#define APPLE_DART_T8110_PTE_PADDR_MASK    0x000000FFFFFFFC00ULL /* bits [39:10] */
#define APPLE_DART_T8110_SUBPAGE_END_FULL  (0xFFFULL << 40)

#define APPLE_ISP_DART_MAX_MAPPINGS        64u
#define APPLE_ISP_DART_MAX_PA_BITS         44u /* DART2 hardware OAS = 44-bit (16 TB) */

typedef struct apple_isp_dart_mapping {
    bool     in_use;
    uint32_t sid;
    uint64_t iova;
    uint64_t pa_first;    /* First page PA (exact PA for contiguous mappings) */
    uint64_t size;        /* Page-aligned byte length */
    uint32_t page_count;
    uint32_t prot;
    bool     contiguous;
} apple_isp_dart_mapping_t;

typedef struct apple_isp_dart {
    apple_isp_mmio_ops_t     mmio;
    apple_isp_dart_type_t    type;
    uint32_t                 sid_count;
    uint32_t                 active_sid;
    uint32_t                 pa_bits;
    uint64_t                 iova_base;
    uint64_t                 iova_limit;
    bool                     initialized;
    bool                     stream_enabled;

    /* Caller-provided page-table backing (multi-level L0->L1->L2 / L1->L2 or legacy flat) */
    uint64_t                *pte_table;
    size_t                   pte_count;
    bool                     four_level;     /* True for >=64 GiB T8110 3-level walk */
    bool                     paged_mode;     /* True when real L0->L1->L2 or L1->L2 tables active */
    uint32_t                 l0_index;       /* Fixed L0 index covering iova_base */
    uint32_t                 l1_base_index;  /* First L1 index backed by l2_tables[0] */
    uint32_t                 l2_table_count; /* Number of contiguous 16 KiB L2 tables */
    uint64_t                *l0_table;       /* 16 KiB L0 root table VA (NULL when !four_level) */
    uint64_t                 l0_table_pa;    /* 16 KiB L0 root table PA (0 when !four_level) */
    uint64_t                *l1_table;       /* 16 KiB L1 table VA (NULL when !paged_mode) */
    uint64_t                 l1_table_pa;    /* L1 table PA (or legacy flat root PA) */
    uint64_t                *l2_tables;      /* Contiguous l2_table_count * 2048 leaf PTEs */
    uint64_t                 l2_tables_pa;   /* Physical base of l2_tables[0] */

    apple_isp_dart_mapping_t mappings[APPLE_ISP_DART_MAX_MAPPINGS];
    uint32_t                 active_mappings;
    uint64_t                 mapped_bytes;
    uint64_t                 tlb_flushes;
} apple_isp_dart_t;

typedef struct apple_isp_mmio_desc {
    uint64_t phys_base;
    uint64_t length;
} apple_isp_mmio_desc_t;

typedef uint32_t (*apple_isp_bar_probe32_fn)(void *ctx, uint32_t bar_idx, uint32_t offset);

bool apple_isp_dart_validate_signature(apple_isp_dart_type_t expected_type,
                                       uint32_t params1,
                                       uint32_t params2,
                                       uint32_t params3,
                                       uint32_t params4);

apple_isp_status_t apple_isp_find_dart_bar(const apple_isp_soc_profile_t *prof,
                                           const apple_isp_mmio_desc_t   *bars,
                                           uint32_t                       bar_count,
                                           apple_isp_bar_probe32_fn       probe32,
                                           void                          *probe_ctx,
                                           uint32_t                      *out_bar_idx);

uint64_t apple_isp_dart_encode_pte(apple_isp_dart_type_t type,
                                   uint64_t pa,
                                   uint32_t prot);
uint64_t apple_isp_dart_decode_pte(apple_isp_dart_type_t type, uint64_t pte);
uint32_t apple_isp_dart_encode_ttbr(apple_isp_dart_type_t type, uint64_t l1_pa);

apple_isp_status_t apple_isp_dart_init(apple_isp_dart_t *dart,
                                       const apple_isp_soc_profile_t *prof,
                                       const apple_isp_mmio_ops_t *mmio,
                                       uint64_t *pte_table,
                                       size_t pte_count,
                                       uint64_t l1_table_pa);
apple_isp_status_t apple_isp_dart_enable_stream(apple_isp_dart_t *dart, uint32_t sid);
apple_isp_status_t apple_isp_dart_flush_tlb(apple_isp_dart_t *dart, uint32_t sid);
apple_isp_status_t apple_isp_dart_map(apple_isp_dart_t *dart,
                                      uint64_t pa,
                                      uint64_t size,
                                      uint32_t prot,
                                      uint64_t *iova_out);
apple_isp_status_t apple_isp_dart_map_sg(apple_isp_dart_t *dart,
                                         const uint64_t *page_pas,
                                         uint32_t page_count,
                                         uint32_t prot,
                                         uint64_t *iova_out);
apple_isp_status_t apple_isp_dart_unmap(apple_isp_dart_t *dart, uint64_t iova);
apple_isp_status_t apple_isp_dart_translate(const apple_isp_dart_t *dart,
                                            uint64_t iova,
                                            uint64_t *pa_out);

/* ==========================================================================
 * 3. ASC / CISP Coprocessor Control, PMGR & Mailbox Registers
 *    Verified against upstream Asahi Linux drivers/media/platform/apple/isp/
 *    (isp-regs.h, isp-fw.c, t8112.dtsi) and m1n1 src/isp.c.
 * ========================================================================== */

/* ISP Coprocessor Fabric & Core Control (within BAR0 coproc aperture) */
#define APPLE_ISP_COPROC_FABRIC_0          0x00000738u
#define APPLE_ISP_COPROC_FABRIC_1          0x00000798u
#define APPLE_ISP_COPROC_FABRIC_2          0x000007F8u
#define APPLE_ISP_COPROC_FABRIC_3          0x00000858u
#define APPLE_ISP_COPROC_EDPRCR            0x01010310u
#define APPLE_ISP_COPROC_RVBAR             0x01050000u
#define APPLE_ISP_COPROC_CONTROL           0x01400044u /* ISP_COPROC_CONTROL */
#define APPLE_ISP_COPROC_STATUS            0x01400048u /* ISP_COPROC_STATUS */
#define APPLE_ISP_COPROC_IN_WFI            0x00000003u
#define APPLE_ISP_COPROC_IRQ_MASK_0        0x01400A00u
#define APPLE_ISP_ASC_VERSION              0x01800000u /* m1n1 ISP_ASC_VERSION */

/* Known ISP_ASC_VERSION hardware signatures (m1n1 src/isp.c) */
#define APPLE_ISP_VER_T8103                0x000B0090u
#define APPLE_ISP_VER_T6000                0x000B3091u
#define APPLE_ISP_VER_T8112                0x000C1090u
#define APPLE_ISP_VER_T6020                0x000C3091u
#define APPLE_ISP_VER_T8122                0x000F1001u

/* Real Asahi apple-isp CISP mailbox / GPIO / doorbell block (T8112: 0x22C4C4000) */
#define APPLE_ISP_CISP_MBOX_PHYS_T8112     0x22C4C4000ULL
#define APPLE_ISP_CISP_MBOX_BAR0_OFFSET    0x024C4000u
#define APPLE_ISP_CISP_GPIO_OFF            0x000001B0u
#define APPLE_ISP_CISP_MBOX2_OFF           0x00000430u
#define APPLE_ISP_MBOX_IRQ_INTERRUPT       0x00000000u
#define APPLE_ISP_MBOX_IRQ_ENABLE          0x00000004u
#define APPLE_ISP_MBOX_IRQ_ENABLE_T6031    0x00000008u
#define APPLE_ISP_MBOX2_IRQ_DOORBELL       0x00000000u
#define APPLE_ISP_MBOX2_IRQ_ACK            0x0000000Cu
#define APPLE_ISP_GPIO_0                   0x00000000u
#define APPLE_ISP_GPIO_1                   0x00000004u
#define APPLE_ISP_GPIO_2                   0x00000008u
#define APPLE_ISP_GPIO_3                   0x0000000Cu
#define APPLE_ISP_GPIO_4                   0x00000010u
#define APPLE_ISP_GPIO_5                   0x00000014u
#define APPLE_ISP_GPIO_6                   0x00000018u
#define APPLE_ISP_GPIO_7                   0x0000001Cu
#define APPLE_ISP_GPIO_CLOCK_EN            0x00000020u
#define APPLE_ISP_GPIO_MAGIC_READY         0x08042006u
#define APPLE_ISP_GPIO_MAGIC_ACK           0xF7FBDFF9u

/* PMGR power-state offsets within BAR1 aux_pmgr_base (m1n1 src/isp.c & pmgr.c) */
#define APPLE_ISP_PMGR_T8103_OFF           0x00004018u /* T8103 / T8112 / T8122 */
#define APPLE_ISP_PMGR_T6020_OFF           0x00004008u /* T6020 / T6021 */
#define APPLE_ISP_PMGR_M4_OFF              0x00004000u /* T8132 / T6040 / T6041 */
#define APPLE_ISP_PMGR_PS_TARGET_MASK      0x0000000Fu
#define APPLE_ISP_PMGR_PS_ACTUAL_SHIFT     4u
#define APPLE_ISP_PMGR_PS_ACTUAL_MASK      0x000000F0u
#define APPLE_ISP_PMGR_WAS_PWRGATED        (1u << 8)
#define APPLE_ISP_PMGR_WAS_CLKGATED        (1u << 9)
#define APPLE_ISP_PMGR_PARENT_OFF          (1u << 11)
#define APPLE_ISP_PMGR_AUTO_ENABLE         (1u << 28)
#define APPLE_ISP_PMGR_PS_PWRGATE          0x0u
#define APPLE_ISP_PMGR_PS_ACTIVE           0xFu

/* ASC CPU Control register (matches Asahi ISP_COPROC_CONTROL @ BAR0 + 0x1400044) */
#define APPLE_ISP_ASC_CPU_CONTROL          APPLE_ISP_COPROC_CONTROL
#define APPLE_ISP_ASC_CPU_CONTROL_START    0x0010u

/* Generic ASC / RTKit v12 mailbox register offsets (relative to mbox_offset) */
#define APPLE_ISP_MBOX_A2I_CONTROL         0x0110u
#define APPLE_ISP_MBOX_I2A_CONTROL         0x0114u
#define APPLE_ISP_MBOX_A2I_SEND0           0x0800u
#define APPLE_ISP_MBOX_A2I_SEND1           0x0808u
#define APPLE_ISP_MBOX_I2A_RECV0           0x0830u
#define APPLE_ISP_MBOX_I2A_RECV1           0x0838u
#define APPLE_ISP_MBOX_CTRL_FULL           (1u << 16)
#define APPLE_ISP_MBOX_CTRL_EMPTY          (1u << 17)

typedef struct apple_isp_hw_probe {
    bool     pmgr_checked;
    bool     pmgr_was_active;
    bool     pmgr_parent_off;
    bool     pmgr_enabled_for_probe;
    uint32_t pmgr_reg_before;
    uint32_t pmgr_reg_after;
    uint32_t asc_version;      /* BAR0 + 0x01800000 (0x000C1090 on T8112) */
    uint32_t coproc_control;   /* BAR0 + 0x01400044 (bit 4 = START) */
    uint32_t coproc_status;    /* BAR0 + 0x01400048 (bits [1:0] = WFI) */
    bool     version_valid;
    bool     warm_running;
} apple_isp_hw_probe_t;

uint32_t apple_isp_profile_pmgr_offset(apple_isp_soc_id_t soc_id);
apple_isp_status_t apple_isp_hw_probe_state(const apple_isp_soc_profile_t *prof,
                                            const apple_isp_mmio_ops_t *mmio,
                                            bool has_aux_pmgr,
                                            apple_isp_hw_probe_t *probe_out);

/* RTKit Endpoints */
#define APPLE_ISP_RTKIT_EP_MGMT            0x00u
#define APPLE_ISP_RTKIT_EP_CRASHLOG        0x01u
#define APPLE_ISP_RTKIT_EP_SYSLOG          0x02u
#define APPLE_ISP_RTKIT_EP_DEBUG           0x03u
#define APPLE_ISP_RTKIT_EP_IOREPORT        0x04u
#define APPLE_ISP_RTKIT_EP_OSLOG           0x08u
#define APPLE_ISP_RTKIT_EP_CISP            0x20u

#define APPLE_ISP_RTKIT_MIN_VERSION        11u
#define APPLE_ISP_RTKIT_MAX_VERSION        12u

/* RTKit Management Message Types (bits [59:52]) */
#define APPLE_ISP_RTKIT_MGMT_HELLO         0x01u
#define APPLE_ISP_RTKIT_MGMT_HELLO_ACK     0x02u
#define APPLE_ISP_RTKIT_MGMT_START_EP      0x05u
#define APPLE_ISP_RTKIT_MGMT_IOP_PWR_STATE 0x06u
#define APPLE_ISP_RTKIT_MGMT_IOP_PWR_ACK   0x07u
#define APPLE_ISP_RTKIT_MGMT_EPMAP         0x08u
#define APPLE_ISP_RTKIT_MGMT_EPMAP_REPLY   0x08u
#define APPLE_ISP_RTKIT_MGMT_AP_PWR_STATE  0x0Bu
#define APPLE_ISP_RTKIT_MGMT_AP_PWR_ACK    0x0Bu

/* RTKit System Endpoint Message Types (bits [59:52]) */
#define APPLE_ISP_RTKIT_MSG_BUF_REQUEST    0x01u
#define APPLE_ISP_RTKIT_MSG_SYSLOG_LOG     0x05u
#define APPLE_ISP_RTKIT_MSG_SYSLOG_INIT    0x08u
#define APPLE_ISP_RTKIT_MSG_IOREPORT_ACK8  0x08u
#define APPLE_ISP_RTKIT_MSG_IOREPORT_ACKC  0x0Cu
#define APPLE_ISP_RTKIT_MSG_OSLOG_INIT     0x10u
#define APPLE_ISP_RTKIT_MSG_OSLOG_ACK      0x30u

/* RTKit Power States */
#define APPLE_ISP_RTKIT_PWR_OFF            0x0000u
#define APPLE_ISP_RTKIT_PWR_SLEEP          0x0001u
#define APPLE_ISP_RTKIT_PWR_QUIESCED       0x0010u
#define APPLE_ISP_RTKIT_PWR_ON             0x0020u
#define APPLE_ISP_RTKIT_PWR_INIT           0x0220u

/* RTKit Bit-Field Helpers */
#define APPLE_ISP_RTKIT_TYPE_SHIFT         52u
#define APPLE_ISP_RTKIT_TYPE_MASK          0xFFULL
#define APPLE_ISP_RTKIT_PWR_MASK           0xFFFFULL
#define APPLE_ISP_RTKIT_EPMAP_DONE_BIT     (1ULL << 51)
#define APPLE_ISP_RTKIT_EPMAP_MORE_BIT     (1ULL << 0)
#define APPLE_ISP_RTKIT_EPMAP_BASE_SHIFT   32u
#define APPLE_ISP_RTKIT_START_EP_SHIFT     32u
#define APPLE_ISP_RTKIT_START_EP_FLAG      (1ULL << 1)
#define APPLE_ISP_RTKIT_BUF_PAGES_SHIFT    44u
#define APPLE_ISP_RTKIT_BUF_PAGES_MASK     0xFFULL
#define APPLE_ISP_RTKIT_BUF_IOVA_MASK      ((1ULL << 42) - 1ULL)

static inline uint32_t apple_isp_rtkit_msg_type(uint64_t msg)
{
    return (uint32_t)((msg >> APPLE_ISP_RTKIT_TYPE_SHIFT) & APPLE_ISP_RTKIT_TYPE_MASK);
}

static inline uint64_t apple_isp_rtkit_pack_type(uint32_t type)
{
    return ((uint64_t)(type & 0xFFu)) << APPLE_ISP_RTKIT_TYPE_SHIFT;
}

typedef enum apple_isp_rtkit_state {
    APPLE_ISP_RTKIT_RESET      = 0,
    APPLE_ISP_RTKIT_WAKING     = 1,
    APPLE_ISP_RTKIT_HELLO_DONE = 2,
    APPLE_ISP_RTKIT_EPMAP_DONE = 3,
    APPLE_ISP_RTKIT_BOOTED     = 4,
    APPLE_ISP_RTKIT_QUIESCED   = 5,
    APPLE_ISP_RTKIT_SLEEPING   = 6,
    APPLE_ISP_RTKIT_CRASHED    = 7
} apple_isp_rtkit_state_t;

typedef struct apple_isp_rtkit_alloc_ops {
    void *ctx;
    /* Allocate 16 KiB-aligned zeroed DMA buffer, returning host PA via *pa_out */
    void *(*alloc_dma)(void *ctx, uint64_t size, uint64_t *pa_out);
    void (*free_dma)(void *ctx, void *va, uint64_t pa, uint64_t size);
} apple_isp_rtkit_alloc_ops_t;

typedef void (*apple_isp_cisp_rx_fn)(void *ctx, uint64_t msg0, uint32_t msg1);

typedef struct apple_isp_rtkit_buf {
    void    *va;
    uint64_t pa;
    uint64_t iova;
    uint64_t size;
    bool     driver_owned;
} apple_isp_rtkit_buf_t;

typedef struct apple_isp_rtkit_stats {
    uint64_t tx_messages;
    uint64_t rx_messages;
    uint64_t cisp_rx_messages;
    uint64_t syslog_acks;
    uint64_t oslog_acks;
    uint64_t ioreport_acks;
    uint64_t buffer_requests;
    uint64_t crash_events;
} apple_isp_rtkit_stats_t;

typedef struct apple_isp_rtkit {
    apple_isp_mmio_ops_t        mmio;
    uint32_t                    mbox_offset;
    apple_isp_dart_t           *dart;
    apple_isp_rtkit_alloc_ops_t alloc_ops;
    apple_isp_cisp_rx_fn        cisp_cb;
    void                       *cisp_cb_ctx;

    apple_isp_rtkit_state_t     state;
    uint32_t                    version;
    uint64_t                    ep_bitmap;      /* Discovered endpoints 0..63 */
    uint64_t                    ep_started;     /* Started endpoints 0..63 */
    bool                        attached_warm;

    apple_isp_rtkit_buf_t       crashlog_buf;
    apple_isp_rtkit_buf_t       syslog_buf;
    apple_isp_rtkit_buf_t       ioreport_buf;
    apple_isp_rtkit_buf_t       oslog_buf;

    apple_isp_rtkit_stats_t     stats;
} apple_isp_rtkit_t;

apple_isp_status_t apple_isp_rtkit_init(apple_isp_rtkit_t *rtk,
                                        const apple_isp_soc_profile_t *prof,
                                        const apple_isp_mmio_ops_t *mmio,
                                        apple_isp_dart_t *dart,
                                        const apple_isp_rtkit_alloc_ops_t *alloc_ops,
                                        apple_isp_cisp_rx_fn cisp_cb,
                                        void *cisp_cb_ctx);
apple_isp_status_t apple_isp_rtkit_send(apple_isp_rtkit_t *rtk,
                                        uint8_t ep,
                                        uint64_t msg0);
apple_isp_status_t apple_isp_rtkit_send_cisp(apple_isp_rtkit_t *rtk, uint64_t msg0);
apple_isp_status_t apple_isp_rtkit_recv(apple_isp_rtkit_t *rtk,
                                        uint64_t *msg0_out,
                                        uint32_t *msg1_out);
apple_isp_status_t apple_isp_rtkit_process_msg(apple_isp_rtkit_t *rtk,
                                               uint64_t msg0,
                                               uint32_t msg1);
apple_isp_status_t apple_isp_rtkit_poll(apple_isp_rtkit_t *rtk,
                                        uint32_t max_msgs,
                                        uint32_t *processed_out);
apple_isp_status_t apple_isp_rtkit_boot(apple_isp_rtkit_t *rtk);
apple_isp_status_t apple_isp_rtkit_attach_running(apple_isp_rtkit_t *rtk);
apple_isp_status_t apple_isp_rtkit_shutdown(apple_isp_rtkit_t *rtk);

/* ==========================================================================
 * 4. Apple ISP IPC Channel Ring-Buffer Protocol (Asahi apple-isp Model)
 * ========================================================================== */

typedef enum apple_isp_chan_id {
    APPLE_ISP_CHAN_TERMINAL     = 0u, /* T2H: firmware console/terminal */
    APPLE_ISP_CHAN_IO           = 1u, /* H2T: command channel */
    APPLE_ISP_CHAN_DEBUG        = 2u, /* T2H: firmware debug log */
    APPLE_ISP_CHAN_BUF_H2T      = 3u, /* H2T: capture surface submission */
    APPLE_ISP_CHAN_BUF_T2H      = 4u, /* T2H: completed frame return */
    APPLE_ISP_CHAN_SHAREDMALLOC = 5u, /* T2H: firmware shared heap requests */
    APPLE_ISP_CHAN_IO_T2H       = 6u, /* T2H: async command responses/events */
    APPLE_ISP_CHAN_COUNT        = 7u
} apple_isp_chan_id_t;

typedef enum apple_isp_chan_dir {
    APPLE_ISP_CHAN_DIR_T2H = 0u,
    APPLE_ISP_CHAN_DIR_H2T = 1u
} apple_isp_chan_dir_t;

/* CISP Command Opcodes (verified against upstream Asahi Linux apple-isp isp-cmd.h) */
#define CISP_CMD_START                     0x00000000u
#define CISP_CMD_STOP                      0x00000001u
#define CISP_CMD_CONFIG_GET                0x00000003u
#define CISP_CMD_PRINT_ENABLE              0x00000004u
#define CISP_CMD_POWER_DOWN                0x00000010u
#define CISP_CMD_SET_ISP_PMU_BASE          0x00000011u
#define CISP_CMD_PMP_CTRL_SET              0x0000001Cu
#define CISP_CMD_SUSPEND                   0x00000021u
#define CISP_CMD_FLICKER_SENSOR_SET        0x00000024u
#define CISP_CMD_CH_START                  0x00000100u
#define CISP_CMD_CH_STOP                   0x00000101u
#define CISP_CMD_CH_BUFFER_RETURN          0x00000104u
#define CISP_CMD_CH_CAMERA_CONFIG_GET      0x00000106u
#define CISP_CMD_CH_CAMERA_CONFIG_SELECT   0x00000107u
#define CISP_CMD_CH_INFO_GET               0x0000010Du
#define CISP_CMD_CH_BUFFER_RECYCLE_MODE_SET 0x0000010Eu
#define CISP_CMD_CH_BUFFER_RECYCLE_START   0x0000010Fu
#define CISP_CMD_CH_SET_FILE_LOAD          0x00000111u
#define CISP_CMD_CH_SIF_PIXEL_FORMAT_SET   0x00000115u
#define CISP_CMD_CH_BUFFER_POOL_CONFIG_SET 0x00000117u
#define CISP_CMD_CH_PROPERTY_WRITE         0x00000122u
#define CISP_CMD_CH_PROPERTY_READ          0x00000123u
#define CISP_CMD_CH_SET_CONTROLS           CISP_CMD_CH_PROPERTY_WRITE
#define CISP_CMD_CH_SBS_ENABLE             0x0000013Bu
#define CISP_CMD_CH_CROP_SET               0x00000801u
#define CISP_CMD_CH_OUTPUT_CONFIG_SET      0x00000B01u
#define CISP_CMD_CH_PREVIEW_STREAM_SET     0x00000B0Du
#define CISP_CMD_SET_DSID_CLR_REG_BASE2    0x00003204u
#define CISP_CMD_SET_DSID_CLR_REG_BASE     0x00003205u

/* Asahi apple-isp IPC message & buffer exchange flags */
#define CISP_IPC_FLAG_ACK                  0x00000001u
#define CISP_IPC_FLAG_TERMINAL_ACK         0x00000003u
#define CISP_IPC_BUFEXC_FLAG_RENDER        0x10000000u
#define CISP_IPC_BUFEXC_FLAG_COMMAND       0x30000000u
#define CISP_IPC_BUFEXC_FLAG_ACK           0x80000000u

/* CISP RTKit Doorbell Message Packing */
#define CISP_MBOX_CMD_SHIFT            32u
#define CISP_MBOX_CHAN_SHIFT           24u
#define CISP_MBOX_CHAN_MASK            0xFFu
#define CISP_MBOX_RING_IDX_MASK        0xFFFFu

/* Channel Entry Flags / Types */
#define APPLE_ISP_ENTRY_FLAG_VALID     (1u << 0)
#define APPLE_ISP_ENTRY_FLAG_ACK       (1u << 1)
#define APPLE_ISP_ENTRY_FLAG_ERROR     (1u << 2)

/* Fixed 64-byte ISP IPC channel ring entry (matches Asahi apple-isp 64B slot) */
typedef struct apple_isp_chan_entry {
    uint64_t arg0;        /* Primary IOVA / command arg0 */
    uint64_t arg1;        /* Secondary IOVA / metadata / size */
    uint64_t arg2;        /* Timestamp / buffer cookie / extra param */
    uint32_t opcode;      /* CISP_CMD_* */
    uint32_t seq;         /* Monotonic sequence number */
    uint32_t flags;       /* APPLE_ISP_ENTRY_FLAG_* */
    uint32_t status;      /* Firmware completion status (0 = OK) */
    uint32_t aux0;        /* Width/format or control word 0 */
    uint32_t aux1;        /* Height/fps or control word 1 */
    uint32_t aux2;        /* Payload bytes or control word 2 */
    uint32_t aux3;        /* Reserved / control word 3 */
    uint8_t  reserved[8]; /* Zero padding to exact 64 bytes */
} apple_isp_chan_entry_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(_MSC_VER)
_Static_assert(sizeof(apple_isp_chan_entry_t) == 64u,
               "apple_isp_chan_entry_t must be exactly 64 bytes");
#else
typedef char apple_isp_chan_entry_size_assert[
    (sizeof(apple_isp_chan_entry_t) == 64u) ? 1 : -1];
#endif

#define APPLE_ISP_CHAN_DEFAULT_ENTRIES 64u
#define APPLE_ISP_IPC_RING_BYTES_PER_CH \
    (APPLE_ISP_CHAN_DEFAULT_ENTRIES * (uint32_t)sizeof(apple_isp_chan_entry_t))
#define APPLE_ISP_IPC_TOTAL_RING_BYTES \
    (APPLE_ISP_CHAN_COUNT * APPLE_ISP_IPC_RING_BYTES_PER_CH)

typedef struct apple_isp_chan {
    apple_isp_chan_id_t     id;
    apple_isp_chan_dir_t    dir;
    const char             *name;
    apple_isp_chan_entry_t *ring;
    uint64_t                ring_iova;
    uint32_t                num_entries; /* Power of 2 */
    uint32_t                cursor;      /* Next slot index (0 .. num_entries - 1) */
    uint32_t                seq;         /* Monotonic entry sequence */
    uint64_t                total_msgs;
} apple_isp_chan_t;

typedef struct apple_isp_ipc {
    apple_isp_rtkit_t *rtk;
    apple_isp_chan_t   chans[APPLE_ISP_CHAN_COUNT];
    uint64_t           ring_base_iova;
    bool               initialized;
} apple_isp_ipc_t;

const char *apple_isp_chan_name(apple_isp_chan_id_t id);
apple_isp_status_t apple_isp_ipc_init(apple_isp_ipc_t *ipc,
                                      apple_isp_rtkit_t *rtk,
                                      void *ring_mem_va,
                                      uint64_t ring_mem_iova,
                                      size_t ring_mem_bytes,
                                      uint32_t entries_per_chan);
apple_isp_status_t apple_isp_ipc_send(apple_isp_ipc_t *ipc,
                                      apple_isp_chan_id_t ch_id,
                                      const apple_isp_chan_entry_t *entry);
apple_isp_status_t apple_isp_ipc_recv(apple_isp_ipc_t *ipc,
                                      apple_isp_chan_id_t ch_id,
                                      apple_isp_chan_entry_t *entry_out);

/* ==========================================================================
 * 5. Video Frame Pipeline, AE/AWB Controls & Zero-FPU Color Conversion
 * ========================================================================== */

typedef enum apple_isp_pixel_format {
    APPLE_ISP_FMT_NV12   = 1u, /* 4:2:0 semi-planar Y + interleaved UV (native ISP) */
    APPLE_ISP_FMT_YUY2   = 2u, /* 4:2:2 packed Y0 U Y1 V */
    APPLE_ISP_FMT_BGRA32 = 3u  /* 32-bit B G R A (A = 0xFF) */
} apple_isp_pixel_format_t;

#define APPLE_ISP_FOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) | \
     ((uint32_t)(uint8_t)(b) << 8u) | \
     ((uint32_t)(uint8_t)(c) << 16u) | \
     ((uint32_t)(uint8_t)(d) << 24u))

#define APPLE_ISP_FOURCC_NV12          APPLE_ISP_FOURCC('N', 'V', '1', '2')
#define APPLE_ISP_FOURCC_YUY2          APPLE_ISP_FOURCC('Y', 'U', 'Y', '2')
#define APPLE_ISP_FOURCC_BGRA          APPLE_ISP_FOURCC('B', 'G', 'R', 'A')

#define APPLE_ISP_MAX_VIDEO_MODES      5u
#define APPLE_ISP_CAPTURE_QUEUE_SLOTS  4u
#define APPLE_ISP_CAPTURE_QUEUE_MASK   (APPLE_ISP_CAPTURE_QUEUE_SLOTS - 1u)
#define APPLE_ISP_100NS_PER_SEC        10000000ULL

typedef struct apple_isp_video_mode {
    uint32_t                 mode_index;
    uint32_t                 width;
    uint32_t                 height;
    uint32_t                 fps;
    apple_isp_pixel_format_t format;
    uint32_t                 fourcc;
    uint32_t                 bits_per_pixel;
    uint32_t                 stride_bytes;
    uint32_t                 frame_bytes;
    uint64_t                 avg_time_per_frame_100ns;
    bool                     requires_sw_convert;
} apple_isp_video_mode_t;

typedef struct apple_isp_frame_layout {
    apple_isp_pixel_format_t format;
    uint32_t                 width;
    uint32_t                 height;
    uint32_t                 y_stride;      /* Primary plane stride in bytes */
    uint32_t                 uv_stride;     /* Secondary UV plane stride (NV12 only) */
    uint32_t                 y_plane_bytes; /* Offset of UV plane for NV12 */
    uint32_t                 uv_plane_bytes;
    uint32_t                 total_bytes;
} apple_isp_frame_layout_t;

typedef struct apple_isp_controls {
    bool     ae_enable;
    uint32_t exposure_us;         /* Clamped [100 .. 33333] */
    uint32_t iso_gain;            /* Clamped [100 .. 6400] */
    bool     awb_enable;
    uint32_t wb_temp_kelvin;      /* Clamped [2500 .. 10000] */
    int32_t  wb_tint;             /* Clamped [-100 .. 100] */
    int32_t  brightness;          /* Clamped [-100 .. 100] */
    uint32_t contrast;            /* Clamped [0 .. 200], default 100 */
    uint32_t saturation;          /* Clamped [0 .. 200], default 100 */
    bool     center_stage_enable; /* Valid only on Center Stage SoCs (T8132/T6041) */
} apple_isp_controls_t;

#define APPLE_ISP_FRAME_FLAG_VALID     (1u << 0)
#define APPLE_ISP_FRAME_FLAG_KEYFRAME  (1u << 1)
#define APPLE_ISP_FRAME_FLAG_DROPPED   (1u << 2)

typedef struct apple_isp_frame_meta {
    uint64_t                 sequence;
    uint64_t                 timestamp_ns;
    uint64_t                 timestamp_100ns;
    uint32_t                 width;
    uint32_t                 height;
    apple_isp_pixel_format_t format;
    uint32_t                 y_stride;
    uint32_t                 uv_stride;
    uint32_t                 payload_bytes;
    uint32_t                 exposure_us;
    uint32_t                 iso_gain;
    uint32_t                 wb_temp_kelvin;
    uint32_t                 flags;
} apple_isp_frame_meta_t;

typedef struct apple_isp_queued_frame {
    bool                   valid;
    uint32_t               slot_id;
    uint64_t               sequence;
    uint64_t               pts_100ns;
    apple_isp_frame_meta_t meta;
} apple_isp_queued_frame_t;

typedef struct apple_isp_frame_queue {
    apple_isp_queued_frame_t entries[APPLE_ISP_CAPTURE_QUEUE_SLOTS];
    uint32_t                 prod_idx;             /* Monotonic producer index */
    uint32_t                 cons_idx;             /* Monotonic consumer index */
    uint64_t                 frame_duration_100ns; /* 333333 for 30 fps */
    uint64_t                 last_pts_100ns;       /* Monotonic 100ns PTS watermark */
    uint64_t                 total_pushed;
    uint64_t                 total_popped;
    uint64_t                 overrun_drops;        /* Oldest frame evicted when full */
    uint64_t                 error_drops;          /* Hardware/protocol error frames */
    uint64_t                 total_dropped;        /* overrun_drops + error_drops */
} apple_isp_frame_queue_t;

typedef struct apple_isp_frame_slot {
    bool     registered;
    bool     inflight;
    uint32_t slot_id;
    void    *va;
    uint64_t pa;
    uint64_t iova;
    uint32_t capacity_bytes;
    apple_isp_frame_meta_t meta;
} apple_isp_frame_slot_t;

typedef enum apple_isp_stream_state {
    APPLE_ISP_STREAM_POWERED_OFF = 0u,
    APPLE_ISP_STREAM_IDLE        = 1u,
    APPLE_ISP_STREAM_STREAMING   = 2u,
    APPLE_ISP_STREAM_ERROR       = 3u
} apple_isp_stream_state_t;

typedef struct apple_isp_dev {
    const apple_isp_soc_profile_t *profile;
    apple_isp_dart_t               dart;
    apple_isp_rtkit_t              rtk;
    apple_isp_ipc_t                ipc;

    apple_isp_stream_state_t       stream_state;
    bool                           privacy_led_active;
    bool                           setfile_loaded;
    uint64_t                       setfile_iova;
    uint32_t                       setfile_size;

    uint32_t                       active_width;
    uint32_t                       active_height;
    uint32_t                       active_fps;
    apple_isp_frame_layout_t       active_layout;
    apple_isp_video_mode_t         negotiated_mode;
    apple_isp_controls_t           controls;

    apple_isp_frame_slot_t         slots[APPLE_ISP_MAX_FRAME_BUFS];
    apple_isp_frame_queue_t        capture_queue;
    uint32_t                       registered_slots;
    uint64_t                       frames_queued;
    uint64_t                       frames_completed;
    uint64_t                       frames_dropped;
    uint64_t                       last_timestamp_ns;
    uint32_t                       latest_slot;
    bool                           has_latest_frame;
} apple_isp_dev_t;

/* Control defaults, layout & multi-format negotiation */
void apple_isp_controls_default(apple_isp_controls_t *ctrl);
apple_isp_status_t apple_isp_validate_controls(const apple_isp_soc_profile_t *prof,
                                               apple_isp_controls_t *ctrl);
apple_isp_status_t apple_isp_calc_frame_layout(apple_isp_pixel_format_t format,
                                               uint32_t width,
                                               uint32_t height,
                                               apple_isp_frame_layout_t *out);
size_t apple_isp_enum_video_modes(const apple_isp_soc_profile_t *prof,
                                  apple_isp_video_mode_t *modes_out,
                                  size_t max_modes);
apple_isp_status_t apple_isp_negotiate_video_mode(const apple_isp_soc_profile_t *prof,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t fps,
                                                  apple_isp_pixel_format_t format,
                                                  apple_isp_video_mode_t *selected_out);
apple_isp_status_t apple_isp_dev_set_format(apple_isp_dev_t *dev,
                                            uint32_t width,
                                            uint32_t height,
                                            uint32_t fps,
                                            apple_isp_pixel_format_t format,
                                            apple_isp_video_mode_t *applied_out);

/* 4-slot zero-tear circular frame capture queue */
void apple_isp_frame_queue_init(apple_isp_frame_queue_t *q, uint32_t fps);
void apple_isp_frame_queue_reset(apple_isp_frame_queue_t *q, uint32_t fps);
uint32_t apple_isp_frame_queue_count(const apple_isp_frame_queue_t *q);
apple_isp_status_t apple_isp_frame_queue_push(apple_isp_frame_queue_t *q,
                                              uint32_t slot_id,
                                              const apple_isp_frame_meta_t *meta,
                                              bool *dropped_oldest_out);
apple_isp_status_t apple_isp_frame_queue_pop(apple_isp_frame_queue_t *q,
                                             apple_isp_queued_frame_t *out);
void apple_isp_frame_queue_record_error_drop(apple_isp_frame_queue_t *q);
apple_isp_status_t apple_isp_dequeue_frame(apple_isp_dev_t *dev,
                                           apple_isp_queued_frame_t *frame_out);

/* High-level ISP controller lifecycle & CISP commands */
apple_isp_status_t apple_isp_dev_init(apple_isp_dev_t *dev,
                                      const apple_isp_soc_profile_t *prof,
                                      const apple_isp_mmio_ops_t *mmio,
                                      const apple_isp_rtkit_alloc_ops_t *alloc_ops,
                                      uint64_t *dart_pte_table,
                                      size_t dart_pte_count,
                                      uint64_t dart_l1_pa,
                                      void *ipc_ring_va,
                                      uint64_t ipc_ring_pa,
                                      size_t ipc_ring_bytes);
apple_isp_status_t apple_isp_dev_boot(apple_isp_dev_t *dev, bool prefer_warm_attach);
apple_isp_status_t apple_isp_cmd_set_file_load(apple_isp_dev_t *dev,
                                               uint64_t setfile_pa,
                                               uint32_t setfile_size);
apple_isp_status_t apple_isp_register_frame_slot(apple_isp_dev_t *dev,
                                                 uint32_t slot_id,
                                                 void *va,
                                                 uint64_t pa,
                                                 uint32_t capacity_bytes);
apple_isp_status_t apple_isp_cmd_start_stream(apple_isp_dev_t *dev,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t fps);
apple_isp_status_t apple_isp_cmd_queue_buffer(apple_isp_dev_t *dev, uint32_t slot_id);
apple_isp_status_t apple_isp_cmd_poll_frame(apple_isp_dev_t *dev,
                                            uint32_t *completed_slot_out,
                                            apple_isp_frame_meta_t *meta_out);
apple_isp_status_t apple_isp_cmd_set_controls(apple_isp_dev_t *dev,
                                              const apple_isp_controls_t *ctrl);
apple_isp_status_t apple_isp_cmd_stop_stream(apple_isp_dev_t *dev);
apple_isp_status_t apple_isp_cmd_power_down(apple_isp_dev_t *dev);

/* Fast kernel-safe integer color converters (zero FPU, strict bounds checks) */
apple_isp_status_t apple_isp_nv12_to_yuy2(const uint8_t *y_plane,
                                          const uint8_t *uv_plane,
                                          uint32_t y_stride,
                                          uint32_t uv_stride,
                                          uint32_t width,
                                          uint32_t height,
                                          uint8_t *dst,
                                          uint32_t dst_stride,
                                          size_t dst_size);

apple_isp_status_t apple_isp_nv12_to_bgra32(const uint8_t *y_plane,
                                            const uint8_t *uv_plane,
                                            uint32_t y_stride,
                                            uint32_t uv_stride,
                                            uint32_t width,
                                            uint32_t height,
                                            uint8_t *dst,
                                            uint32_t dst_stride,
                                            size_t dst_size);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ISP_CORE_H_ */
