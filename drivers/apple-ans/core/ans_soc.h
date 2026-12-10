/* SPDX-License-Identifier: MIT */
/*
 * ans_soc.h - Multi-SoC Apple ANS2 hardware profiles, MMIO bus abstraction,
 * and Guest IPA -> Host PA DMA address translation.
 *
 * Freestanding C11: depends only on <stdint.h>, <stddef.h>, <stdbool.h>.
 * Zero Windows or host libc dependencies so it compiles identically inside
 * the Windows 11 ARM64 StorPort miniport and on macOS/Linux host test runners.
 */

#ifndef APPLE_ANS_SOC_H_
#define APPLE_ANS_SOC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Freestanding Memory & Endianness Helpers
 * ========================================================================== */

static inline void ans_memzero(void *dst, size_t len)
{
    uintptr_t addr = (uintptr_t)dst;
    volatile uint8_t *p = (volatile uint8_t *)dst;

    if (len >= 8u && (addr & 7u) == 0u) {
        volatile uint64_t *q = (volatile uint64_t *)dst;
        size_t words = len >> 3;
        for (size_t i = 0; i < words; i++) {
            q[i] = 0ULL;
        }
        p += words << 3;
        len &= 7u;
    }

    for (size_t i = 0; i < len; i++) {
        p[i] = 0u;
    }
}

static inline void ans_memcpy(void *dst, const void *src, size_t len)
{
    uintptr_t d_addr = (uintptr_t)dst;
    uintptr_t s_addr = (uintptr_t)src;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    if (len >= 8u && ((d_addr | s_addr) & 7u) == 0u) {
        volatile uint64_t *dq = (volatile uint64_t *)dst;
        const uint64_t *sq = (const uint64_t *)src;
        size_t words = len >> 3;
        for (size_t i = 0; i < words; i++) {
            dq[i] = sq[i];
        }
        d += words << 3;
        s += words << 3;
        len &= 7u;
    }

    for (size_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

static inline uint16_t ans_get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t ans_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t ans_get_le64(const uint8_t *p)
{
    return (uint64_t)ans_get_le32(p) | ((uint64_t)ans_get_le32(p + 4) << 32);
}

static inline void ans_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void ans_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void ans_put_le64(uint8_t *p, uint64_t v)
{
    ans_put_le32(p, (uint32_t)(v & 0xffffffffu));
    ans_put_le32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t ans_ctz64(uint64_t x)
{
    if (x == 0ULL) {
        return 64u;
    }
#if defined(__clang__) || defined(__GNUC__)
    return (uint32_t)__builtin_ctzll(x);
#else
    static const uint8_t debruijn64[64] = {
         0,  1,  2, 53,  3,  7, 54, 27,  4, 38, 41,  8, 34, 55, 48, 28,
        62,  5, 39, 46, 44, 42, 22,  9, 24, 35, 59, 56, 49, 18, 29, 11,
        63, 52,  6, 26, 37, 40, 33, 47, 61, 45, 43, 21, 23, 58, 17, 10,
        51, 25, 36, 32, 60, 20, 57, 16, 50, 31, 19, 15, 30, 14, 13, 12
    };
    return (uint32_t)debruijn64[((x & (0ULL - x)) * 0x022fdd63cc95386dULL) >> 58];
#endif
}

/* ==========================================================================
 * Abstract MMIO Register Banks & Operations
 * ========================================================================== */

typedef enum ans_mmio_bank {
    ANS_BANK_NVME  = 0, /* Unified NVMe + Linear-SQ + NVMMU BAR (reg[9] on T8132/T6040/T6041, reg[3] on M1/M2) */
    ANS_BANK_NVMMU = 1, /* Aliases ANS_BANK_NVME on M1/M2/M4 (separate only under legacy ANS_LAYOUT_SPLIT_T8132) */
    ANS_BANK_ASC   = 2, /* ASC CPU control (reg[0]) */
    ANS_BANK_MBOX  = 3, /* ASC mailbox FIFO (reg[0] + 0x8000) */
    ANS_BANK_SART  = 4, /* SART window table (/arm-io/sart-ans) */
    ANS_BANK_COUNT = 5
} ans_mmio_bank_t;

typedef struct ans_mmio_ops {
    uint32_t (*read32)(void *ctx, ans_mmio_bank_t bank, uint32_t offset);
    void (*write32)(void *ctx, ans_mmio_bank_t bank, uint32_t offset, uint32_t value);
    uint64_t (*read64)(void *ctx, ans_mmio_bank_t bank, uint32_t offset);
    void (*write64)(void *ctx, ans_mmio_bank_t bank, uint32_t offset, uint64_t value);
    void (*barrier)(void *ctx);
    void (*stall_us)(void *ctx, uint32_t us);
    void (*dma_wmb)(void *ctx); /* Optional: store barrier before SQ/TCB doorbell (fallback: barrier) */
    void (*dma_rmb)(void *ctx); /* Optional: load barrier after observing CQE phase (fallback: barrier) */
    /* Optional 64-bit atomic primitives for lockless SQ/CQ tag handoff (NULL = non-atomic) */
    uint64_t (*atomic_load64)(const volatile uint64_t *ptr);
    void (*atomic_or64)(volatile uint64_t *ptr, uint64_t mask);
    void (*atomic_and64)(volatile uint64_t *ptr, uint64_t mask);
    uint64_t (*atomic_inc64)(volatile uint64_t *ptr);
} ans_mmio_ops_t;

static inline bool ans_mmio_ops_valid(const ans_mmio_ops_t *ops)
{
    return ops != NULL &&
           ops->read32 != NULL &&
           ops->write32 != NULL &&
           ops->read64 != NULL &&
           ops->write64 != NULL &&
           ops->barrier != NULL &&
           ops->stall_us != NULL;
}

/* ==========================================================================
 * Multi-SoC Hardware Profiles
 * ========================================================================== */

typedef enum ans_soc_id {
    ANS_SOC_UNKNOWN = 0,
    ANS_SOC_T8103   = 1, /* Apple M1 (Tonga, H13) */
    ANS_SOC_T8112   = 2, /* Apple M2 (Staten, H14) */
    ANS_SOC_T6020   = 3, /* Apple M2 Pro (Rhodes Chop, H14) */
    ANS_SOC_T6021   = 4, /* Apple M2 Max (Rhodes, H14) */
    ANS_SOC_T8132   = 5, /* Apple M4 (Donan, H16) */
    ANS_SOC_T6041   = 6, /* Apple M4 Max (Brava, H16) */
    ANS_SOC_T6040   = 7  /* Apple M4 Pro (Brava Chop, H16) */
} ans_soc_id_t;

typedef enum ans_nvme_layout {
    ANS_LAYOUT_UNIFIED     = 0, /* Unified NVMe + Linear-SQ + NVMMU BAR (reg[3] on M1/M2/M3, reg[9] on M4/M4 Pro/M4 Max) */
    ANS_LAYOUT_SPLIT_T8132 = 1  /* Legacy split-BAR enum (unused on live M4 silicon where reg[3] faults & reg[9] is unified) */
} ans_nvme_layout_t;

/*
 * Guest IPA -> Host PA DMA translation map.
 *
 * When Windows runs under an EL2 hypervisor (m1n1/Watari) or UEFI with a low-IPA
 * alias window, guest physical addresses in [low_ipa_base, low_ipa_base + low_ipa_size)
 * are backed at [low_pa_base, low_pa_base + low_ipa_size). Regular guest RAM in
 * [ram_base, ram_end) is identity-mapped, excluding the alias backing region when
 * low_alias_enabled is true so a guest cannot double-map or spoof the alias backing.
 */
typedef struct ans_dma_map {
    bool     low_alias_enabled;
    uint64_t low_ipa_base;
    uint64_t low_ipa_size;
    uint64_t low_pa_base;

    uint64_t ram_base;
    uint64_t ram_end;
    uint32_t pa_bits;
} ans_dma_map_t;

typedef struct ans_soc_profile {
    ans_soc_id_t      soc_id;
    uint32_t          chip_id;
    const char       *soc_name;
    const char       *marketing_name;
    const char       *acpi_hwid;

    ans_nvme_layout_t nvme_layout;
    bool              nvme_secure_bar;
    bool              needs_ioq_workaround;

    uint32_t          pa_bits;
    uint64_t          dram_base;

    /* Default SoC MMIO physical addresses (ACPI/DT may override at runtime) */
    uint64_t          nvme_base;
    uint32_t          nvme_size;
    uint64_t          nvmmu_base;
    uint32_t          nvmmu_size;
    uint64_t          asc_base;
    uint32_t          asc_size;
    uint64_t          mbox_base;
    uint32_t          mbox_size;
    uint64_t          sart_base;
    uint32_t          sart_size;

    uint32_t          sart_version;
    uint32_t          nvme_irq;
    uint32_t          mbox_irq_base;

    uint32_t          rtkit_min_ver;
    uint32_t          rtkit_max_ver;
    uint32_t          max_queue_depth;

    ans_dma_map_t     default_dma_map;
} ans_soc_profile_t;

/* Default DMA map constants across Apple Silicon generations */
#define ANS_M1_LOW_IPA_BASE        0x0000000000100000ULL
#define ANS_M1_LOW_IPA_SIZE        0x000000003FF00000ULL
#define ANS_M1_LOW_PA_OFFSET       0x00000008A0000000ULL
#define ANS_M1_LOW_PA_BASE         (ANS_M1_LOW_IPA_BASE + ANS_M1_LOW_PA_OFFSET)
#define ANS_M1_RAM_BASE            0x0000000818000000ULL
#define ANS_M1_RAM_END             0x0000000C00000000ULL

#define ANS_M4_DRAM_BASE           0x0000010000000000ULL /* 1 TB (42-bit PA) */
#define ANS_M4_LOW_IPA_BASE        0x0000000000100000ULL
#define ANS_M4_LOW_IPA_SIZE        0x000000003FF00000ULL
#define ANS_M4_LOW_PA_OFFSET       0x0000010000000000ULL /* 1 TB alias */
#define ANS_M4_LOW_PA_BASE         (ANS_M4_LOW_IPA_BASE + ANS_M4_LOW_PA_OFFSET)
#define ANS_M4_RAM_BASE            0x0000010000000000ULL
#define ANS_M4_MAX_RAM_END         0x0000012000000000ULL /* Up to 128 GiB */

/* Look up static SoC profiles by chip ID, enum, ACPI HWID, or NVMe MMIO base */
const ans_soc_profile_t *ans_soc_get_profile(ans_soc_id_t soc_id);
const ans_soc_profile_t *ans_soc_lookup_chip_id(uint32_t chip_id);
const ans_soc_profile_t *ans_soc_lookup_acpi_hwid(const char *hwid);
const ans_soc_profile_t *ans_soc_lookup_nvme_base(uint64_t nvme_base);
size_t ans_soc_profile_count(void);
const ans_soc_profile_t *ans_soc_profile_at(size_t index);

/*
 * Guest IPA -> Host PA DMA address translation.
 *
 * Returns true on valid translation and writes Host PA to *pa_out.
 * Returns false and sets *pa_out = 0 on:
 *   - NULL map or pa_out, zero length, or 64-bit address wrap
 *   - Range crossing a window boundary
 *   - Range overlapping the alias backing PA when low_alias_enabled is true
 *   - Range outside both the low-IPA alias window and identity RAM window
 *   - Translated PA exceeding the SoC's pa_bits physical address width
 */
bool ans_ipa_to_pa(const ans_dma_map_t *map, uint64_t ipa, uint64_t bytes, uint64_t *pa_out);

/* Initialize a pure identity-mapped DMA map (e.g. bare-metal / UEFI identity map) */
void ans_dma_map_init_identity(ans_dma_map_t *map, uint64_t ram_base, uint64_t ram_size,
                               uint32_t pa_bits);

/* Configure a DMA map with low-IPA alias + high identity RAM */
void ans_dma_map_init_aliased(ans_dma_map_t *map,
                              uint64_t low_ipa_base, uint64_t low_ipa_size, uint64_t low_pa_base,
                              uint64_t ram_base, uint64_t ram_end, uint32_t pa_bits);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANS_SOC_H_ */
