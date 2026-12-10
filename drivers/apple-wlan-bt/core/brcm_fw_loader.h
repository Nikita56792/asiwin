/* SPDX-License-Identifier: MIT */
/*
 * brcm_fw_loader.h - Broadcom FullMAC firmware, TRX header, Apple NVRAM,
 *                    CLM/TxCap parser, BAR2 TCM uploader, and shared-info
 *                    boot handshake.
 *
 * Freestanding C11 (zero libc/Windows headers).
 */

#ifndef APPLE_WLAN_BT_BRCM_FW_LOADER_H_
#define APPLE_WLAN_BT_BRCM_FW_LOADER_H_

#include "brcm_soc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Broadcom TRX Firmware Container Constants
 * ========================================================================== */

#define BRCM_TRX_MAGIC              0x30524448U /* "HDR0" little-endian */
#define BRCM_TRX_HEADER_SIZE        28U

typedef struct brcm_fw_image {
    const uint8_t *payload;         /* Pointer to raw ARM firmware bytes */
    size_t         payload_len;     /* Length of raw ARM firmware bytes */
    uint32_t       reset_vec_word;  /* First 32-bit ARM reset instruction */
    bool           had_trx_header;
    uint16_t       trx_version;
    uint16_t       trx_flags;
} brcm_fw_image_t;

/* ==========================================================================
 * Apple CLM (.clmb) & TxCap (.txcb) Download Blob Descriptors
 * ========================================================================== */

#define BRCM_DLOAD_HANDLER_VER      1U
#define BRCM_DLOAD_TYPE_CLM         2U
#define BRCM_DLOAD_TYPE_TXCAP       3U

#define BRCM_DLOAD_FLAG_BEGIN       0x0002U
#define BRCM_DLOAD_FLAG_END         0x0004U
#define BRCM_DLOAD_FLAG_TYPE_CLM    0x1000U
#define BRCM_DLOAD_FLAG_TYPE_TXCAP  0x2000U

#define BRCM_DLOAD_MAX_CHUNK_BYTES  1400U
#define BRCM_DLOAD_HDR_SIZE         12U /* flag(2)+dload_type(2)+len(4)+crc(4) */

typedef struct brcm_blob_desc {
    const uint8_t *data;
    size_t         len;
    uint16_t       dload_type;      /* BRCM_DLOAD_TYPE_CLM or TXCAP */
    uint32_t       crc32;
} brcm_blob_desc_t;

typedef struct brcm_dload_chunk {
    uint16_t flag;
    uint16_t dload_type;
    uint32_t len;
    uint32_t crc;
    size_t   data_offset;
    size_t   data_len;
} brcm_dload_chunk_t;

/* ==========================================================================
 * Broadcom PCIe Shared-Info & Ring-Info Structures (In-TCM Firmware Handshake)
 * ========================================================================== */

#define BRCM_PCIE_SHARED_VERSION_MASK   0x000000FFU
#define BRCM_PCIE_SHARED_VERSION_MIN    5U
#define BRCM_PCIE_SHARED_VERSION_7      7U
#define BRCM_PCIE_SHARED_VERSION_MAX    8U

#define BRCM_PCIE_SHARED_ASSERT_BUILT   0x00000010U
#define BRCM_PCIE_SHARED_ASSERT         0x00000020U
#define BRCM_PCIE_SHARED_TRAP           0x00000040U
#define BRCM_PCIE_SHARED_DMA_INDEX      0x00010000U
#define BRCM_PCIE_SHARED_64BIT_ADDR     0x00040000U
#define BRCM_PCIE_SHARED_DMA_2B_IDX     0x00100000U
#define BRCM_PCIE_SHARED_HOSTRDY_DB1    0x10000000U
#define BRCM_PCIE_SHARED_DAR            0x80000000U

/* Broadcom D2H mailbox word bit (Linux brcmfmac BRCMF_D2H_DEV_FWHALT) */
#define BRCM_D2H_DEV_FWHALT             0x10000000U

/* Applied in-TCM firmware RAM quirk patch bitmask */
#define BRCM_FW_QUIRK_SUP_NULL_CHECK    0x00000001U

typedef struct brcm_fw_trap_info {
    bool     trapped;
    uint32_t shared_flags;
    uint32_t trap_addr;
    uint32_t assert_line;
    uint32_t d2h_mb_data;
} brcm_fw_trap_info_t;

/* Exact upstream Linux brcmfmac/pcie.c shared RAM offsets */
#define BRCM_SHARED_MAX_RXBUFPOST_OFF   34U
#define BRCM_SHARED_RX_DATAOFFSET_OFF   36U
#define BRCM_SHARED_HTOD_MB_DATA_OFF    40U
#define BRCM_SHARED_DTOH_MB_DATA_OFF    44U
#define BRCM_SHARED_RING_INFO_OFF       48U
#define BRCM_SHARED_DMA_SCRATCH_LEN_OFF 52U
#define BRCM_SHARED_DMA_SCRATCH_ADR_OFF 56U
#define BRCM_SHARED_DMA_RINGUPD_LEN_OFF 64U
#define BRCM_SHARED_DMA_RINGUPD_ADR_OFF 68U
#define BRCM_SHARED_HOST_CAP_OFF        84U
#define BRCM_SHARED_DEVICE_CAP_OFF      88U
#define BRCM_SHARED_HOST_CAP2_OFF       112U

/* Wire sizes inside BAR2 TCM RAM (little-endian layout, Linux brcmfmac/pcie.c) */
#define BRCM_PCIE_SHARED_INFO_WIRE_SIZE 76U
#define BRCM_PCIE_SHARED_INFO_V7_SIZE   116U
#define BRCM_PCIE_RING_INFO_WIRE_SIZE   60U

typedef struct brcm_pcie_ring_info {
    uint32_t ringmem_ptr;
    uint32_t h2d_w_idx_ptr;
    uint32_t h2d_r_idx_ptr;
    uint32_t d2h_w_idx_ptr;
    uint32_t d2h_r_idx_ptr;
    uint64_t h2d_w_idx_hostaddr;
    uint64_t h2d_r_idx_hostaddr;
    uint64_t d2h_w_idx_hostaddr;
    uint64_t d2h_r_idx_hostaddr;
    uint16_t max_flowrings;
    uint16_t max_submissionrings;
    uint16_t max_completionrings;
    uint16_t reserved;
} brcm_pcie_ring_info_t;

typedef struct brcm_pcie_shared_info {
    uint32_t              tcm_addr;
    uint32_t              flags;
    uint8_t               version;
    uint32_t              trap_addr;
    uint32_t              assert_exp_addr;
    uint32_t              assert_file_addr;
    uint32_t              assert_line;
    uint32_t              console_addr;
    uint32_t              msgtrace_addr;
    uint32_t              fwid;
    uint16_t              max_rxbufpost;
    uint16_t              rx_dataoffset;
    uint32_t              h2d_mb_data_ptr;
    uint32_t              d2h_mb_data_ptr;
    uint32_t              ring_info_ptr;
    uint32_t              dma_scratch_len;
    uint64_t              dma_scratch_addr;
    uint32_t              dma_ringupd_len;
    uint64_t              dma_ringupd_addr;
    uint32_t              host_cap;
    uint32_t              device_cap;
    uint32_t              quirk_patches;
    brcm_pcie_ring_info_t ring_info;
} brcm_pcie_shared_info_t;

/* ==========================================================================
 * Firmware / NVRAM / CLM / TxCap API
 * ========================================================================== */

/* Validates raw ARM firmware or Broadcom TRX container and extracts payload. */
brcm_status_t brcm_fw_parse_image(const uint8_t   *raw_data,
                                  size_t           raw_len,
                                  brcm_fw_image_t *out_img);

/*
 * Encodes Apple / Asahi / macOS key=value NVRAM text into Broadcom's
 * null-separated, double-NUL terminated, 4-byte-padded binary format with
 * the inverted 16-bit word-count token at the end.
 */
brcm_status_t brcm_nvram_encode(const char *nvram_txt,
                                size_t      txt_len,
                                uint8_t    *out_buf,
                                size_t      out_cap,
                                size_t     *out_len,
                                uint32_t   *out_token);

/* Verifies the 4-byte inverted length token at the end of an NVRAM blob. */
brcm_status_t brcm_nvram_verify_token(const uint8_t *blob,
                                      size_t         blob_len,
                                      uint32_t      *out_nwords);

/* Validates an Apple CLM or TxCap binary blob and computes its CRC32. */
brcm_status_t brcm_blob_validate(const uint8_t    *data,
                                 size_t            len,
                                 uint16_t          dload_type,
                                 brcm_blob_desc_t *out_desc);

/* Builds chunk metadata and serializes a single clmload/txcapload header. */
brcm_status_t brcm_blob_next_chunk(const brcm_blob_desc_t *desc,
                                   size_t                  offset,
                                   size_t                  max_chunk_bytes,
                                   brcm_dload_chunk_t     *out_chunk,
                                   uint8_t                 hdr_wire[BRCM_DLOAD_HDR_SIZE]);

    /*
     * Uploads parsed firmware + encoded NVRAM blob (plus optional Apple .sig) into
     * BAR2 TCM RAM, starts the chip ARM CPU (ARMCR4 or ARMCA7), polls TCM top-4
     * for the shared-info pointer, and parses shared-info + ring-info structures.
     */
brcm_status_t brcm_fw_upload_and_boot_ex(brcm_device_t           *dev,
                                         const brcm_fw_image_t   *fw,
                                         const uint8_t           *nvram_blob,
                                         size_t                   nvram_len,
                                         const uint8_t           *sig_data,
                                         size_t                   sig_len,
                                         uint32_t                 poll_limit,
                                         brcm_pcie_shared_info_t *out_shared);

brcm_status_t brcm_fw_upload_and_boot(brcm_device_t           *dev,
                                      const brcm_fw_image_t   *fw,
                                      const uint8_t           *nvram_blob,
                                      size_t                   nvram_len,
                                      uint32_t                 poll_limit,
                                      brcm_pcie_shared_info_t *out_shared);

/* ==========================================================================
 * Firmware Bundle Staging & Diagnostic Status (Graceful Missing-FW Handling)
 * ========================================================================== */

typedef enum brcm_fw_load_state {
    BRCM_FW_STATE_UNLOADED      = 0,
    BRCM_FW_STATE_MISSING_FW    = 1,
    BRCM_FW_STATE_MISSING_NVRAM = 2,
    BRCM_FW_STATE_BAD_IMAGE     = 3,
    BRCM_FW_STATE_BOOT_TIMEOUT  = 4,
    BRCM_FW_STATE_READY_NO_CLM  = 5, /* Booted OK; optional CLM/TxCap not staged */
    BRCM_FW_STATE_READY         = 6  /* Booted OK with CLM/TxCap validated */
} brcm_fw_load_state_t;

typedef struct brcm_fw_bundle {
    const uint8_t *fw_data;        /* Raw or TRX firmware blob (NULL if missing) */
    size_t         fw_len;
    const char    *nvram_txt;      /* Apple key=value NVRAM text (NULL if missing) */
    size_t         nvram_txt_len;
    const uint8_t *clm_data;       /* Optional Apple .clmb regulatory blob */
    size_t         clm_len;
    const uint8_t *txcap_data;     /* Optional Apple .txcb calibration blob */
    size_t         txcap_len;
    const uint8_t *sig_data;       /* Optional Apple .sig firmware signature (BCM4388+) */
    size_t         sig_len;
    uint8_t       *nvram_scratch;  /* Caller-provided scratch buffer for NVRAM encoding */
    size_t         nvram_scratch_cap;
} brcm_fw_bundle_t;

typedef struct brcm_fw_boot_diag {
    brcm_fw_load_state_t state;
    brcm_status_t        last_status;
    uint16_t             chip_id;
    uint8_t              chip_rev;
    uint32_t             fwid;
    uint32_t             quirk_patches;
    bool                 has_sig;
    bool                 has_clm;
    bool                 has_txcap;
    brcm_blob_desc_t     clm_desc;
    brcm_blob_desc_t     txcap_desc;
} brcm_fw_boot_diag_t;

/*
 * Applies verified in-RAM BAR2 TCM firmware quirk patches (strictly 32-bit aligned
 * MMIO RMW) before releasing the ARM core. Returns BRCM_FW_QUIRK_* bitmask.
 */
uint32_t brcm_fw_apply_quirk_patches(brcm_device_t *dev,
                                     uint32_t       fw_bar2_off,
                                     const uint8_t *payload,
                                     size_t         payload_len);

/* Canonical firmware filename prefix for chip ID (4378 / 4387 / 4388) */
const char *brcm_fw_chip_prefix(uint16_t chip_id);

/* ==========================================================================
 * Multi-Board BCM4388 (M4 + M3) Codename & Candidate Path Resolution
 * ========================================================================== */

#define BRCM_CODENAME_MAX_LEN         32U
#define BRCM_4388_CODENAME_COUNT      7U
#define BRCM_MAX_CODENAME_CANDIDATES  10U
#define BRCM_FW_PATH_MAX_CHARS        192U

typedef enum brcm_fw_blob_kind {
    BRCM_FW_BLOB_WLAN_FW    = 0, /* .bin / .trx */
    BRCM_FW_BLOB_WLAN_NVRAM = 1, /* .txt */
    BRCM_FW_BLOB_WLAN_CLM   = 2, /* .clmb / .clm_blob */
    BRCM_FW_BLOB_WLAN_TXCAP = 3, /* .txcb / .txcap_blob */
    BRCM_FW_BLOB_BT_FW      = 4, /* .bin / .hcd */
    BRCM_FW_BLOB_BT_PTB     = 5, /* .ptb */
    BRCM_FW_BLOB_WLAN_SIG   = 6  /* .sig (Apple secure-boot FW signature) */
} brcm_fw_blob_kind_t;

typedef bool (*brcm_fw_path_probe_fn)(const char *rel_path, void *probe_ctx);

/* Default M4+M3 BCM4388 codename priority list */
const char * const *brcm_fw_4388_codename_list(size_t *out_count);

/* Resolve deduplicated ordered codename list (registry -> ACPI -> SMBIOS -> M4+M3 priority) */
size_t brcm_fw_resolve_4388_codenames(
    const char *reg_codename,
    const char *smbios_product,
    const char *smbios_sku,
    const char *acpi_hint,
    char        out_list[BRCM_MAX_CODENAME_CANDIDATES][BRCM_CODENAME_MAX_LEN]);

/* Probe BCM4388 firmware/NVRAM/CLM/TxCap/BT candidates in codename + generic priority order */
bool brcm_fw_find_4388_candidate(
    brcm_fw_blob_kind_t   kind,
    const char           *reg_codename,
    const char           *smbios_product,
    const char           *smbios_sku,
    const char           *acpi_hint,
    brcm_fw_path_probe_fn probe_fn,
    void                 *probe_ctx,
    char                 *out_matched,
    size_t                out_cap);

/*
 * Safe, non-crashing firmware bundle validator & boot orchestrator.
 * Gracefully reports BRCM_FW_STATE_MISSING_FW / BRCM_FW_STATE_MISSING_NVRAM
 * without touching hardware or dereferencing NULL if blobs are not staged yet.
 */
brcm_status_t brcm_fw_stage_and_boot(brcm_device_t           *dev,
                                     const brcm_fw_bundle_t  *bundle,
                                     uint32_t                 poll_limit,
                                     brcm_pcie_shared_info_t *out_shared,
                                     brcm_fw_boot_diag_t     *out_diag);

/* Parses already-populated shared-info + ring-info from BAR2 TCM RAM. */
brcm_status_t brcm_fw_read_shared_info(brcm_device_t           *dev,
                                       uint32_t                 shared_tcm_addr,
                                       brcm_pcie_shared_info_t *out_shared);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_WLAN_BT_BRCM_FW_LOADER_H_ */
