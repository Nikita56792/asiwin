/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * AUTO-GENERATED FROM specs/platform_abi.json by tools/gen_platform_abi.py.
 * DO NOT EDIT MANUALLY — run `python3 tools/gen_platform_abi.py --generate`.
 *
 * Freestanding C11 / m1n1 EL2 Security & Hypervisor ABI Constants.
 */

#ifndef HV_WIN_ABI_GEN_H
#define HV_WIN_ABI_GEN_H

#include <stdint.h>

/* ==========================================================================
 * Schema Version
 * ========================================================================== */
#ifndef ASIWIN_PLATFORM_ABI_SCHEMA_VERSION
#define ASIWIN_PLATFORM_ABI_SCHEMA_VERSION         1U
#endif

/* ==========================================================================
 * SMCCC Vendor HVC Registry (0xC6000000..0xC6000043 + 0x86000010)
 * ========================================================================== */
#ifndef WEL2_VERSION_ID
#define WEL2_VERSION_ID                            0xC6000000ULL /* [el2_core] Query EL2 AsiWin hypervisor version tag (WEL2) */
#endif
#ifndef ASI_WEL2_VERSION_ID
#define ASI_WEL2_VERSION_ID                        0xC6000000ULL /* alias of WEL2_VERSION_ID [el2_core] */
#endif
#ifndef WEL2_CONSOLE_WRITE_ID
#define WEL2_CONSOLE_WRITE_ID                      0xC6000004ULL /* [el2_console] Write early UEFI/guest console characters to EL2 log */
#endif
#ifndef WEL2_ANS_RESET_ID
#define WEL2_ANS_RESET_ID                          0xC6000008ULL /* [ans2] EL2 PMGR + RTKit ANS2 NVMe clean reset hypercall */
#endif
#ifndef WEL2_DISPLAY_BRIGHTNESS_ID
#define WEL2_DISPLAY_BRIGHTNESS_ID                 0xC6000009ULL /* [display_backlight] Query/set panel backlight brightness via EL2 */
#endif
#ifndef WEL2_KBD_BACKLIGHT_ID
#define WEL2_KBD_BACKLIGHT_ID                      0xC600000AULL /* [kbd_backlight] Query/set keyboard FPWM1 backlight level via EL2 */
#endif
#ifndef WEL2_AOP_MIC_CTRL_ID
#define WEL2_AOP_MIC_CTRL_ID                       0xC600000BULL /* [aop_audio] Control Apple AOP microphone / audio stream state */
#endif
#ifndef WEL2_VLINK_WRITE
#define WEL2_VLINK_WRITE                           0xC600000CULL /* [vlink] Write up to 16 KiB guest buffer to EL2 USB-C VLink channel */
#endif
#ifndef WEL2_VLINK_WRITE_ID
#define WEL2_VLINK_WRITE_ID                        0xC600000CULL /* alias of WEL2_VLINK_WRITE [vlink] */
#endif
#ifndef WEL2_VLINK_READ
#define WEL2_VLINK_READ                            0xC600000DULL /* [vlink] Read up to 16 KiB host payload from EL2 USB-C VLink channel */
#endif
#ifndef WEL2_VLINK_READ_ID
#define WEL2_VLINK_READ_ID                         0xC600000DULL /* alias of WEL2_VLINK_READ [vlink] */
#endif
#ifndef WEL2_VLINK_STATUS
#define WEL2_VLINK_STATUS                          0xC600000EULL /* [vlink] Query EL2 USB-C VLink active/writable status and RX depth */
#endif
#ifndef WEL2_VLINK_STATUS_ID
#define WEL2_VLINK_STATUS_ID                       0xC600000EULL /* alias of WEL2_VLINK_STATUS [vlink] */
#endif
#ifndef HV_WIN_HVC_VMID_QUERY
#define HV_WIN_HVC_VMID_QUERY                      0xC6000010ULL /* [gpu_vmid] Query AGX GPU UAT VMID broker capabilities (SMCCC64) */
#endif
#ifndef HV_WIN_HVC_VMID_QUERY_32
#define HV_WIN_HVC_VMID_QUERY_32                   0x86000010ULL /* [gpu_vmid] Query AGX GPU UAT VMID broker capabilities (SMCCC32) */
#endif
#ifndef HV_WIN_HVC_UAT_TLBI_ASID
#define HV_WIN_HVC_UAT_TLBI_ASID                   0xC6000011ULL /* [gpu_vmid] Lock-free EL2 GPU UAT TLBI by ASID (reserved VMID 0) */
#endif
#ifndef HV_WIN_HVC_UAT_TLBI_VA
#define HV_WIN_HVC_UAT_TLBI_VA                     0xC6000012ULL /* [gpu_vmid] Lock-free EL2 GPU UAT TLBI by VA (reserved VMID 0) */
#endif
#ifndef HV_WIN_HVC_UAT_TLBI_ALL
#define HV_WIN_HVC_UAT_TLBI_ALL                    0xC6000013ULL /* [gpu_vmid] Lock-free EL2 GPU UAT TLBI global invalidate (reserved VMID 0) */
#endif
#ifndef WEL2_PCIE_DART_MAP
#define WEL2_PCIE_DART_MAP                         0xC6000020ULL /* [pcie_dart] Map guest physical DMA region into PCIe DART IOVA space */
#endif
#ifndef WEL2_PCIE_DART_UNMAP
#define WEL2_PCIE_DART_UNMAP                       0xC6000021ULL /* [pcie_dart] Unmap PCIe DART IOVA DMA region */
#endif
#ifndef WEL2_PCIE_DART_INFO
#define WEL2_PCIE_DART_INFO                        0xC6000022ULL /* [pcie_dart] Query PCIe DART translation mode, fault address, and stats */
#endif
#ifndef HV_WIN_HVC_USB_RECYCLE
#define HV_WIN_HVC_USB_RECYCLE                     0xC6000030ULL /* [usb_xhci] EL2-mediated USB-C DWC3 xHCI host port hot-plug recycle */
#endif
#ifndef WEL2_USB_RECYCLE_ID
#define WEL2_USB_RECYCLE_ID                        0xC6000030ULL /* alias of HV_WIN_HVC_USB_RECYCLE [usb_xhci] */
#endif
#ifndef HV_WIN_HVC_USB_STATUS
#define HV_WIN_HVC_USB_STATUS                      0xC6000031ULL /* [usb_xhci] Query EL2 USB-C DWC3 xHCI port handoff and tether status */
#endif
#ifndef WEL2_USB_STATUS_ID
#define WEL2_USB_STATUS_ID                         0xC6000031ULL /* alias of HV_WIN_HVC_USB_STATUS [usb_xhci] */
#endif
#ifndef HV_WIN_HVC_AGX_INFO
#define HV_WIN_HVC_AGX_INFO                        0xC6000034ULL /* [agx_gpu] Query AGX WDDM AGG1 handoff info page and WB carveouts */
#endif
#ifndef ASI_HV_WIN_HVC_AGX_INFO
#define ASI_HV_WIN_HVC_AGX_INFO                    0xC6000034ULL /* alias of HV_WIN_HVC_AGX_INFO [agx_gpu] */
#endif
#ifndef HV_WIN_HVC_AGX_PS_GFX
#define HV_WIN_HVC_AGX_PS_GFX                      0xC6000035ULL /* [agx_gpu] Safe EL2-mediated AGX ps_gfx power-state control */
#endif
#ifndef ASI_HV_WIN_HVC_AGX_PS_GFX
#define ASI_HV_WIN_HVC_AGX_PS_GFX                  0xC6000035ULL /* alias of HV_WIN_HVC_AGX_PS_GFX [agx_gpu] */
#endif
#ifndef HV_WIN_HVC_CAM_INFO
#define HV_WIN_HVC_CAM_INFO                        0xC6000036ULL /* [camera_isp] Query Apple ISP Camera CAM1 boot-segment handoff struct */
#endif
#ifndef APPLE_ISP_EL2_HVC_CAM_INFO
#define APPLE_ISP_EL2_HVC_CAM_INFO                 0xC6000036ULL /* alias of HV_WIN_HVC_CAM_INFO [camera_isp] */
#endif
#ifndef HV_WIN_HVC_SLEEP_CTRL
#define HV_WIN_HVC_SLEEP_CTRL                      0xC6000037ULL /* [sleep_s0ix] Modern Standby S0ix deep-WFI and wake-source coordination */
#endif
#ifndef HV_WIN_HVC_TPM_NV
#define HV_WIN_HVC_TPM_NV                          0xC6000038ULL /* [ftpm] EL2 CRB fTPM 2.0 persistent NV snapshot bridge (ATPM) */
#endif
#ifndef ASI_TPM2_EL2_NV_HVC_ID
#define ASI_TPM2_EL2_NV_HVC_ID                     0xC6000038ULL /* alias of HV_WIN_HVC_TPM_NV [ftpm] */
#endif
#ifndef HV_WIN_HVC_CAM_CTRL
#define HV_WIN_HVC_CAM_CTRL                        0xC6000039ULL /* [camera_isp] Camera ISP ONLY: safe EL2-mediated ISP PMGR/DAPF/quiesce control (NVRAM collision strictly forbidden) */
#endif
#ifndef APPLE_ISP_EL2_HVC_CAM_CTRL
#define APPLE_ISP_EL2_HVC_CAM_CTRL                 0xC6000039ULL /* alias of HV_WIN_HVC_CAM_CTRL [camera_isp] */
#endif
#ifndef HV_WIN_HVC_PMC_FLOOR
#define HV_WIN_HVC_PMC_FLOOR                       0xC600003AULL /* [pmc_clpc] M4 T8132 PMC/CLPC DRAM bandwidth floor control */
#endif
#ifndef HV_WIN_HVC_ANE_INFO
#define HV_WIN_HVC_ANE_INFO                        0xC600003BULL /* [ane] Query Apple Neural Engine boot info and DART descriptors */
#endif
#ifndef APPLE_ANE_EL2_HVC_INFO
#define APPLE_ANE_EL2_HVC_INFO                     0xC600003BULL /* alias of HV_WIN_HVC_ANE_INFO [ane] */
#endif
#ifndef HV_WIN_HVC_ANE_CTRL
#define HV_WIN_HVC_ANE_CTRL                        0xC600003CULL /* [ane] EL2-mediated Apple Neural Engine PMGR and DAPF control */
#endif
#ifndef APPLE_ANE_EL2_HVC_CTRL
#define APPLE_ANE_EL2_HVC_CTRL                     0xC600003CULL /* alias of HV_WIN_HVC_ANE_CTRL [ane] */
#endif
#ifndef HV_WIN_HVC_NVRAM
#define HV_WIN_HVC_NVRAM                           0xC6000040ULL /* [nvram_auth] EL2-private authenticated UEFI NVRAM store sealed to ASIWIN_EL2_VAULT */
#endif
#ifndef ASI_NVVARS_RUNTIME_HVC_ID
#define ASI_NVVARS_RUNTIME_HVC_ID                  0xC6000040ULL /* alias of HV_WIN_HVC_NVRAM [nvram_auth] */
#endif
#ifndef HV_WIN_HVC_BLACKBOX
#define HV_WIN_HVC_BLACKBOX                        0xC6000041ULL /* [blackbox_ramoops] 4 MiB RAMOOPS crash-only outbound reader and wipe (zero inbound control) */
#endif
#ifndef HV_WIN_HVC_BOOT_HEALTH
#define HV_WIN_HVC_BOOT_HEALTH                     0xC6000042ULL /* [boot_health_ab] A/B slot BOOT_HEALTHY confirmation and rollback telemetry */
#endif
#ifndef HV_WIN_HVC_NV2_CTRL
#define HV_WIN_HVC_NV2_CTRL                        0xC6000043ULL /* [nv2_nested] Wave 13 FEAT_NV2 nested virtualization capability and status query */
#endif

/* ==========================================================================
 * 64-bit hv_win_init() Feature Flags (Wave 11 Bits 0..27 Frozen; Wave 12/13 Bits 28..34)
 * ========================================================================== */
#ifndef HV_WIN_FLAG_PCIE
#define HV_WIN_FLAG_PCIE                           (1ULL << 0) /* bit 0 (wave11): Apple PCIe ECAM + DART + MSI passthrough */
#endif
#ifndef HV_WIN_FLAG_XHCI
#define HV_WIN_FLAG_XHCI                           (1ULL << 1) /* bit 1 (wave11): DWC3 xHCI USB host passthrough */
#endif
#ifndef HV_WIN_FLAG_ANS
#define HV_WIN_FLAG_ANS                            (1ULL << 2) /* bit 2 (wave11): Apple ANS2 NVMe storage passthrough */
#endif
#ifndef HV_WIN_FLAG_MTP
#define HV_WIN_FLAG_MTP                            (1ULL << 3) /* bit 3 (wave11): DockChannel MTP HID keyboard/trackpad passthrough */
#endif
#ifndef HV_WIN_FLAG_AGX
#define HV_WIN_FLAG_AGX                            (1ULL << 4) /* bit 4 (wave11): AGX GPU MMIO + platform SPI 714 */
#endif
#ifndef HV_WIN_FLAG_TPM
#define HV_WIN_FLAG_TPM                            (1ULL << 5) /* bit 5 (wave11): EL2 CRB fTPM 2.0 at 0x0F4000000 */
#endif
#ifndef HV_WIN_FLAG_TSO
#define HV_WIN_FLAG_TSO                            (1ULL << 6) /* bit 6 (wave11): Apple Hardware TSO (M1/M2/M3) */
#endif
#ifndef HV_WIN_FLAG_POWER
#define HV_WIN_FLAG_POWER                          (1ULL << 7) /* bit 7 (wave11): PEP0 DVFS + SMC0 (+SRAM) + UCM0 MMIO */
#endif
#ifndef HV_WIN_FLAG_AUDIO
#define HV_WIN_FLAG_AUDIO                          (1ULL << 8) /* bit 8 (wave11): AUD0 (ADMAC / MCA / audio I2C) MMIO */
#endif
#ifndef HV_WIN_FLAG_CAMERA
#define HV_WIN_FLAG_CAMERA                         (1ULL << 9) /* bit 9 (wave11): CAM0 (Apple ISP) MMIO + SPI 715 */
#endif
#ifndef HV_WIN_FLAG_EXT_DP
#define HV_WIN_FLAG_EXT_DP                         (1ULL << 10) /* bit 10 (wave11): ATC1 (Port 1 ONLY) + DCPext MMIO */
#endif
#ifndef HV_WIN_FLAG_STANDALONE
#define HV_WIN_FLAG_STANDALONE                     (1ULL << 11) /* bit 11 (wave11): Standalone cable-free ASIBOOT0 boot */
#endif
#ifndef HV_WIN_FLAG_AGX_WDDM
#define HV_WIN_FLAG_AGX_WDDM                       (1ULL << 12) /* bit 12 (wave11): Phase-2 AGX WDDM InitData + WB carveouts + ps_gfx HVC */
#endif
#ifndef HV_WIN_AWFL_AGX
#define HV_WIN_AWFL_AGX                            (1ULL << 16) /* bit 16 (wave11): ACPI AWFL opt-in bit for AGX0 */
#endif
#ifndef HV_WIN_AWFL_POWER
#define HV_WIN_AWFL_POWER                          (1ULL << 17) /* bit 17 (wave11): ACPI AWFL opt-in bit for PEP0/SMC0/UCM0 */
#endif
#ifndef HV_WIN_AWFL_AUDIO
#define HV_WIN_AWFL_AUDIO                          (1ULL << 18) /* bit 18 (wave11): ACPI AWFL opt-in bit for AUD0 */
#endif
#ifndef HV_WIN_AWFL_CAMERA
#define HV_WIN_AWFL_CAMERA                         (1ULL << 19) /* bit 19 (wave11): ACPI AWFL opt-in bit for CAM0 */
#endif
#ifndef HV_WIN_AWFL_EXT_DP
#define HV_WIN_AWFL_EXT_DP                         (1ULL << 20) /* bit 20 (wave11): ACPI AWFL opt-in bit for ATC1 external DP */
#endif
#ifndef HV_WIN_AWFL_XHC0
#define HV_WIN_AWFL_XHC0                           (1ULL << 21) /* bit 21 (wave11): ACPI AWFL opt-in bit for XHC0 (Port 0 standalone) */
#endif
#ifndef HV_WIN_FLAG_MEDIA
#define HV_WIN_FLAG_MEDIA                          (1ULL << 22) /* bit 22 (wave11): Opt-in MED0 hardware media engines + SPI 719..721 */
#endif
#ifndef HV_WIN_FLAG_ANE
#define HV_WIN_FLAG_ANE                            (1ULL << 23) /* bit 23 (wave11): Opt-in ANE0 Apple Neural Engine + dart-ane + SPI 722 */
#endif
#ifndef HV_WIN_FLAG_DCP
#define HV_WIN_FLAG_DCP                            (1ULL << 24) /* bit 24 (wave11): Opt-in internal-panel DCP passthrough */
#endif
#ifndef HV_WIN_FLAG_VGIC_DIRECT_ICC
#define HV_WIN_FLAG_VGIC_DIRECT_ICC                (1ULL << 25) /* bit 25 (wave11): Opt-in zero-trap hardware ICH_LR vGIC fast-path */
#endif
#ifndef HV_WIN_FLAG_NO_SMP
#define HV_WIN_FLAG_NO_SMP                         (1ULL << 26) /* bit 26 (wave11): Deny PSCI_CPU_ON for single-core UP bring-up/bisect */
#endif
#ifndef HV_WIN_FLAG_TETHER_WDT
#define HV_WIN_FLAG_TETHER_WDT                     (1ULL << 27) /* bit 27 (wave11): Reserve highest secondary CPU as tethered WDT supervisor */
#endif
#ifndef HV_WIN_FLAG_THIN_EL2_WX
#define HV_WIN_FLAG_THIN_EL2_WX                    (1ULL << 28) /* bit 28 (wave12): Thin-EL2 Stage-2 W^X guest kernel code protection */
#endif
#ifndef HV_WIN_FLAG_NV2_NESTED
#define HV_WIN_FLAG_NV2_NESTED                     (1ULL << 29) /* bit 29 (wave13): Wave 13 Apple M4 FEAT_NV2 nested EL2 virtualization (VNCR_EL2 + Shadow S2 + ICH_LR mux) */
#endif
#ifndef HV_WIN_FLAG_NV2_VBS
#define HV_WIN_FLAG_NV2_VBS                        (1ULL << 30) /* bit 30 (wave13): Advertise nested EL2 VBS/HVCI/WSL2 capability (requires WHQL for HVCI) */
#endif
#ifndef HV_WIN_FLAG_NVRAM_AUTH
#define HV_WIN_FLAG_NVRAM_AUTH                     (1ULL << 31) /* bit 31 (wave12): EL2-backed authenticated UEFI NVRAM via HVC 0xC6000040 */
#endif
#ifndef HV_WIN_FLAG_ANS_LBA_FIREWALL
#define HV_WIN_FLAG_ANS_LBA_FIREWALL               (1ULL << 32) /* bit 32 (wave12): TOCTOU-safe ANS2 EL2 LBA-firewall + SART guest-RAM lockdown */
#endif
#ifndef HV_WIN_FLAG_DMA_DART_LOCKDOWN
#define HV_WIN_FLAG_DMA_DART_LOCKDOWN              (1ULL << 33) /* bit 33 (wave12): USB & PCIe DART guest-RAM translation lockdown (replaces BYPASS_DART) */
#endif
#ifndef HV_WIN_FLAG_BLACKBOX_RAMOOPS
#define HV_WIN_FLAG_BLACKBOX_RAMOOPS               (1ULL << 34) /* bit 34 (wave12): 4 MiB RAMOOPS crash-only outbound flight recorder via HVC 0xC6000041 */
#endif

#ifndef HV_WIN_FLAGS_DEFAULT_L4
#define HV_WIN_FLAGS_DEFAULT_L4                    0x000000000000000FULL
#endif
#ifndef HV_WIN_FLAGS_OPTIN_MMIO
#define HV_WIN_FLAGS_OPTIN_MMIO                    0x0000000000000780ULL
#endif
#ifndef HV_WIN_AWFL_OPTIN_MASK
#define HV_WIN_AWFL_OPTIN_MASK                     0x00000000001F0000ULL
#endif
#ifndef HV_WIN_FLAGS_WAVE11_FROZEN_MASK
#define HV_WIN_FLAGS_WAVE11_FROZEN_MASK            0x000000000FFFFFFFULL
#endif
#ifndef HV_WIN_FLAGS_WAVE12_SECURITY_MASK
#define HV_WIN_FLAGS_WAVE12_SECURITY_MASK          0x0000000790000000ULL
#endif
#ifndef HV_WIN_FLAGS_WAVE13_NV2_MASK
#define HV_WIN_FLAGS_WAVE13_NV2_MASK               0x0000000060000000ULL
#endif

/* ==========================================================================
 * Named Boot Profiles (explicit_win_flags)
 * ========================================================================== */
#ifndef HV_WIN_BOOT_PROFILE_WAVE11
#define HV_WIN_BOOT_PROFILE_WAVE11                 0x0000000001CF13BFULL /* wave11: Frozen Wave 11 baseline M4 production flags */
#endif
#ifndef HV_WIN_BOOT_PROFILE_WAVE11_DIRECT_ICC
#define HV_WIN_BOOT_PROFILE_WAVE11_DIRECT_ICC      0x0000000003CF13BFULL /* wave11_direct_icc: Frozen Wave 11 baseline + zero-trap hardware ICH_LR vGIC fast-path */
#endif
#ifndef HV_WIN_BOOT_PROFILE_WAVE12_GAMING_WX
#define HV_WIN_BOOT_PROFILE_WAVE12_GAMING_WX       0x0000000793CF13BFULL /* wave12_gaming_wx: Profile A (Gaming / Performance): Wave 11 Direct ICC + Thin-EL2 W^X + Auth NVRAM + ANS LBA-firewall + DART lockdown + RAMOOPS */
#endif
#ifndef HV_WIN_BOOT_PROFILE_WAVE13_SECURITY_NV2
#define HV_WIN_BOOT_PROFILE_WAVE13_SECURITY_NV2    0x00000007F3CF13BFULL /* wave13_security_nv2: Profile B (Security + Dev): Profile A + Apple M4 FEAT_NV2 nested Hyper-V / VBS / HVCI / WSL2 */
#endif

/* ==========================================================================
 * ASIBOOT0 Standalone Boot Manifest & Extensions
 * ========================================================================== */
#ifndef ASIWIN_ASIBOOT0_MAGIC_STR
#define ASIWIN_ASIBOOT0_MAGIC_STR                  "ASIBOOT0"
#endif
#ifndef ASIWIN_ASIBOOT0_FORMAT_VERSION
#define ASIWIN_ASIBOOT0_FORMAT_VERSION             1U
#endif
#ifndef ASIWIN_ASIBOOT0_LAYOUT_VERSION
#define ASIWIN_ASIBOOT0_LAYOUT_VERSION             1U
#endif
#ifndef ASIWIN_ASIBOOT0_ALIGNMENT_BYTES
#define ASIWIN_ASIBOOT0_ALIGNMENT_BYTES            0x4000U
#endif
#ifndef ASIWIN_ASIBOOT0_MANIFEST_SIZE
#define ASIWIN_ASIBOOT0_MANIFEST_SIZE              160U
#endif
#ifndef ASIWIN_ASIBOOT0_HEADER_CRC32_OFFSET
#define ASIWIN_ASIBOOT0_HEADER_CRC32_OFFSET        80U
#endif
#ifndef ASIWIN_ASIBOOT0_EXPLICIT_WIN_FLAGS_OFFSET
#define ASIWIN_ASIBOOT0_EXPLICIT_WIN_FLAGS_OFFSET  152U
#endif
#ifndef ASIWIN_ASIBOOT0_LOW16_FLAGS_MASK
#define ASIWIN_ASIBOOT0_LOW16_FLAGS_MASK           0x0000FFFFU
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_DISPLAY_PHYSICAL
#define ASIWIN_ASIBOOT0_FLAG_DISPLAY_PHYSICAL      (1U << 0) /* Physical panel handoff */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_DISPLAY_VIRTUAL
#define ASIWIN_ASIBOOT0_FLAG_DISPLAY_VIRTUAL       (1U << 1) /* Virtual display framebuffer */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_DEBUG_UART
#define ASIWIN_ASIBOOT0_FLAG_DEBUG_UART            (1U << 2) /* Enable debug UART output */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_ED25519_SIG
#define ASIWIN_ASIBOOT0_FLAG_ED25519_SIG           (1U << 3) /* ASISIG00 Ed25519 signature extension present (low-16 bit 3) */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_AB_SLOT_META
#define ASIWIN_ASIBOOT0_FLAG_AB_SLOT_META          (1U << 4) /* A/B slot metadata present in ASISIG00 extension (low-16 bit 4) */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_VMID1_ISOLATION
#define ASIWIN_ASIBOOT0_FLAG_VMID1_ISOLATION       (1U << 8) /* Isolate guest UAT/Stage-2 VMIDs from VMID 0 */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_PCIE_HANDOFF
#define ASIWIN_ASIBOOT0_FLAG_PCIE_HANDOFF          (1U << 9) /* Enable PCIe root complex handoff */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_XHCI_HANDOFF
#define ASIWIN_ASIBOOT0_FLAG_XHCI_HANDOFF          (1U << 10) /* Enable DWC3 xHCI handoff */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_BGRT_XZ
#define ASIWIN_ASIBOOT0_FLAG_BGRT_XZ               (1U << 11) /* BGRT BMP payload is XZ-compressed */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_XZ_PAYLOAD
#define ASIWIN_ASIBOOT0_FLAG_XZ_PAYLOAD            (1U << 12) /* UEFI FD payload is XZ-compressed */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_MTP_FW
#define ASIWIN_ASIBOOT0_FLAG_MTP_FW                (1U << 13) /* MTPFW000 trackpad firmware extension present */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_MTP_XZ
#define ASIWIN_ASIBOOT0_FLAG_MTP_XZ                (1U << 14) /* MTP firmware payload is XZ-compressed */
#endif
#ifndef ASIWIN_ASIBOOT0_FLAG_BGRT_BMP
#define ASIWIN_ASIBOOT0_FLAG_BGRT_BMP              (1U << 15) /* BGRTBMP0 boot logo extension present */
#endif
#ifndef ASIWIN_ASIBOOT0_EXT_MTPFW000_MAGIC_STR
#define ASIWIN_ASIBOOT0_EXT_MTPFW000_MAGIC_STR     "MTPFW000"
#endif
#ifndef ASIWIN_ASIBOOT0_EXT_MTPFW000_SIZE
#define ASIWIN_ASIBOOT0_EXT_MTPFW000_SIZE          72U
#endif
#ifndef ASIWIN_ASIBOOT0_EXT_MTPFW000_CRC32_OFFSET
#define ASIWIN_ASIBOOT0_EXT_MTPFW000_CRC32_OFFSET  36U
#endif
#ifndef ASIWIN_ASIBOOT0_EXT_BGRTBMP0_MAGIC_STR
#define ASIWIN_ASIBOOT0_EXT_BGRTBMP0_MAGIC_STR     "BGRTBMP0"
#endif
#ifndef ASIWIN_ASIBOOT0_EXT_BGRTBMP0_SIZE
#define ASIWIN_ASIBOOT0_EXT_BGRTBMP0_SIZE          72U
#endif
#ifndef ASIWIN_ASIBOOT0_EXT_BGRTBMP0_CRC32_OFFSET
#define ASIWIN_ASIBOOT0_EXT_BGRTBMP0_CRC32_OFFSET  36U
#endif
#ifndef ASIWIN_ASIBOOT0_EXT_ASISIG00_MAGIC_STR
#define ASIWIN_ASIBOOT0_EXT_ASISIG00_MAGIC_STR     "ASISIG00"
#endif
#ifndef ASIWIN_ASIBOOT0_EXT_ASISIG00_SIZE
#define ASIWIN_ASIBOOT0_EXT_ASISIG00_SIZE          160U
#endif

/* ==========================================================================
 * EL2-Private Vault Partition (ASIWIN_EL2_VAULT)
 * ========================================================================== */
#ifndef ASIWIN_EL2_VAULT_GPT_TYPE_GUID_STR
#define ASIWIN_EL2_VAULT_GPT_TYPE_GUID_STR         "A51E1200-BA07-4F7D-8C2A-E127A0170001"
#endif
#ifndef ASIWIN_EL2_VAULT_GPT_TYPE_GUID_INIT
#define ASIWIN_EL2_VAULT_GPT_TYPE_GUID_INIT        { 0xA51E1200U, 0xBA07U, 0x4F7DU, { 0x8CU, 0x2AU, 0xE1U, 0x27U, 0xA0U, 0x17U, 0x00U, 0x01U } }
#endif
#ifndef ASIWIN_EL2_VAULT_VOLUME_NAME
#define ASIWIN_EL2_VAULT_VOLUME_NAME               "ASIWIN_EL2_VAULT"
#endif
#ifndef ASIWIN_EL2_VAULT_SIZE_BYTES
#define ASIWIN_EL2_VAULT_SIZE_BYTES                67108864ULL /* 64 MiB */
#endif
#ifndef ASIWIN_EL2_VAULT_HEADER_MAGIC_STR
#define ASIWIN_EL2_VAULT_HEADER_MAGIC_STR          "ASIVAULT"
#endif
#ifndef ASIWIN_EL2_VAULT_BLOCK_SIZE_BYTES
#define ASIWIN_EL2_VAULT_BLOCK_SIZE_BYTES          4096U
#endif

/* ==========================================================================
 * Fixed EL2 MMIO Windows, Wave 11 SENR Registers & Platform SPIs
 * ========================================================================== */
#ifndef ASIWIN_MMIO_TPM0_BASE
#define ASIWIN_MMIO_TPM0_BASE                      0x00000000F4000000ULL /* EL2 CRB fTPM 2.0 MMIO window (5 localities) */
#endif
#ifndef ASIWIN_MMIO_TPM0_SIZE
#define ASIWIN_MMIO_TPM0_SIZE                      0x0000000000005000ULL
#endif
#ifndef ASIWIN_MMIO_TPM0_CTRL_AREA_OFFSET
#define ASIWIN_MMIO_TPM0_CTRL_AREA_OFFSET          0x40U
#endif
#ifndef ASIWIN_MMIO_TPM0_DATA_BUF_OFFSET
#define ASIWIN_MMIO_TPM0_DATA_BUF_OFFSET           0x80U
#endif
#ifndef ASIWIN_MMIO_TPM0_DATA_BUF_SIZE
#define ASIWIN_MMIO_TPM0_DATA_BUF_SIZE             0xF80U
#endif
#ifndef ASIWIN_MMIO_TPM0_RESERVED_END
#define ASIWIN_MMIO_TPM0_RESERVED_END              0x00000000F4008000ULL
#endif
#ifndef ASIWIN_MMIO_SENR_BASE
#define ASIWIN_MMIO_SENR_BASE                      0x00000000F4008000ULL /* EL2 Unified Sensor/Control page (disjoint from TPM0, shares 16 KiB S2 page with CPPC) */
#endif
#ifndef ASIWIN_MMIO_SENR_SIZE
#define ASIWIN_MMIO_SENR_SIZE                      0x0000000000001000ULL
#endif
#ifndef ASIWIN_MMIO_SENR_STAGE2_PAGE_SIZE
#define ASIWIN_MMIO_SENR_STAGE2_PAGE_SIZE          0x0000000000004000ULL
#endif
#ifndef ASIWIN_SENR_REG_THERM_CAP_PCT
#define ASIWIN_SENR_REG_THERM_CAP_PCT              0x68U
#endif
#ifndef ASIWIN_SENR_REG_STANDBY_FLOOR
#define ASIWIN_SENR_REG_STANDBY_FLOOR              0x6CU
#endif
#ifndef ASIWIN_SENR_REG_SENR_CAPS
#define ASIWIN_SENR_REG_SENR_CAPS                  0x70U
#endif
#ifndef ASIWIN_SENR_REG_SENR_CAP_CPPC_OWNS_THERM_STANDBY
#define ASIWIN_SENR_REG_SENR_CAP_CPPC_OWNS_THERM_STANDBY 0x1U
#endif
#ifndef ASIWIN_MMIO_CPPC_BASE
#define ASIWIN_MMIO_CPPC_BASE                      0x00000000F4009000ULL /* EL2 ACPI 6.5 CPPC v3 per-CPU frequency feedback page */
#endif
#ifndef ASIWIN_MMIO_CPPC_SIZE
#define ASIWIN_MMIO_CPPC_SIZE                      0x0000000000001000ULL
#endif
#ifndef ASIWIN_MMIO_CPPC_CPU_STRIDE
#define ASIWIN_MMIO_CPPC_CPU_STRIDE                0x40U
#endif
#ifndef ASIWIN_MMIO_VUART0_BASE
#define ASIWIN_MMIO_VUART0_BASE                    0x00000000F400C000ULL /* EL2 Virtual ARM PL011 UART0 MMIO page */
#endif
#ifndef ASIWIN_MMIO_VUART0_SIZE
#define ASIWIN_MMIO_VUART0_SIZE                    0x0000000000001000ULL
#endif

#ifndef ASIWIN_AGX0_SPI
#define ASIWIN_AGX0_SPI                            714U
#endif
#ifndef ASIWIN_CAM0_SPI
#define ASIWIN_CAM0_SPI                            715U
#endif
#ifndef ASIWIN_GED0_SPI
#define ASIWIN_GED0_SPI                            716U
#endif
#ifndef ASIWIN_VUART0_SPI
#define ASIWIN_VUART0_SPI                          717U
#endif
#ifndef ASIWIN_AGX_RESERVED_VMID
#define ASIWIN_AGX_RESERVED_VMID                   0U /* VMID 0 strictly reserved for AGX UAT TLBI */
#endif

/* Compile-time ABI Anti-Regression Invariants */
_Static_assert(HV_WIN_HVC_CAM_CTRL == 0xC6000039ULL,
               "0xC6000039 is exclusively HV_WIN_HVC_CAM_CTRL (Camera ISP)");
_Static_assert(HV_WIN_HVC_NVRAM == 0xC6000040ULL &&
                   ASI_NVVARS_RUNTIME_HVC_ID == HV_WIN_HVC_NVRAM,
               "0xC6000040 is exclusively HV_WIN_HVC_NVRAM / ASI_NVVARS_RUNTIME_HVC_ID");
_Static_assert(HV_WIN_HVC_CAM_CTRL != HV_WIN_HVC_NVRAM,
               "Camera ISP and UEFI NVRAM HVC IDs must never collide");
_Static_assert(HV_WIN_HVC_BLACKBOX == 0xC6000041ULL &&
                   HV_WIN_HVC_BOOT_HEALTH == 0xC6000042ULL &&
                   HV_WIN_HVC_NV2_CTRL == 0xC6000043ULL,
               "Wave 12/13 HVC IDs 0xC6000041..0xC6000043 frozen");
_Static_assert(((HV_WIN_FLAGS_WAVE12_SECURITY_MASK | HV_WIN_FLAGS_WAVE13_NV2_MASK) &
                HV_WIN_FLAGS_WAVE11_FROZEN_MASK) == 0ULL,
               "Wave 12/13 flags (bits >= 28) must never overlap frozen Wave 11 bits 0..27");
_Static_assert((HV_WIN_FLAGS_WAVE12_SECURITY_MASK & HV_WIN_FLAGS_WAVE13_NV2_MASK) == 0ULL,
               "Wave 12 security and Wave 13 NV2 flag masks must be disjoint");
_Static_assert(HV_WIN_BOOT_PROFILE_WAVE11 == 0x0000000001CF13BFULL &&
                   HV_WIN_BOOT_PROFILE_WAVE11_DIRECT_ICC == 0x0000000003CF13BFULL &&
                   HV_WIN_BOOT_PROFILE_WAVE12_GAMING_WX == 0x0000000793CF13BFULL &&
                   HV_WIN_BOOT_PROFILE_WAVE13_SECURITY_NV2 == 0x00000007F3CF13BFULL,
               "Named boot profile bitmasks must match platform_abi.json exactly");
_Static_assert(ASIWIN_ASIBOOT0_MANIFEST_SIZE == 160U &&
                   ASIWIN_ASIBOOT0_HEADER_CRC32_OFFSET == 80U &&
                   ASIWIN_ASIBOOT0_EXT_ASISIG00_SIZE == 160U,
               "ASIBOOT0 manifest and ASISIG00 binary sizes frozen");
_Static_assert(((ASIWIN_ASIBOOT0_FLAG_ED25519_SIG | ASIWIN_ASIBOOT0_FLAG_AB_SLOT_META) &
                ~ASIWIN_ASIBOOT0_LOW16_FLAGS_MASK) == 0U,
               "ASIBOOT0 Ed25519 and A/B flags must stay inside low 16 bits [15:0]");
_Static_assert(ASIWIN_EL2_VAULT_SIZE_BYTES == 67108864ULL,
               "ASIWIN_EL2_VAULT size must be exactly 64 MiB");
_Static_assert(ASIWIN_MMIO_TPM0_BASE + ASIWIN_MMIO_TPM0_SIZE <= ASIWIN_MMIO_TPM0_RESERVED_END &&
                   ASIWIN_MMIO_TPM0_RESERVED_END <= ASIWIN_MMIO_SENR_BASE &&
                   ASIWIN_MMIO_SENR_BASE + ASIWIN_MMIO_SENR_SIZE <= ASIWIN_MMIO_CPPC_BASE &&
                   ASIWIN_MMIO_CPPC_BASE + ASIWIN_MMIO_CPPC_SIZE <= ASIWIN_MMIO_VUART0_BASE,
               "Fixed EL2 MMIO windows (TPM0, SENR, CPPC, VUART0) must be ordered and disjoint");
_Static_assert(ASIWIN_SENR_REG_THERM_CAP_PCT == 0x68U &&
                   ASIWIN_SENR_REG_STANDBY_FLOOR == 0x6CU &&
                   ASIWIN_SENR_REG_SENR_CAPS == 0x70U,
               "Wave 11 SENR +0x68/+0x6C/+0x70 ABI offsets frozen");
_Static_assert(ASIWIN_AGX0_SPI == 714U && ASIWIN_CAM0_SPI == 715U &&
                   ASIWIN_GED0_SPI == 716U && ASIWIN_VUART0_SPI == 717U,
               "Fixed platform SPIs 714..717 frozen");
_Static_assert(ASIWIN_AGX_RESERVED_VMID == 0U,
               "VMID 0 must stay strictly reserved for AGX UAT TLBI");

#endif /* HV_WIN_ABI_GEN_H */
