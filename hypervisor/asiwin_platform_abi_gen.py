"""AUTO-GENERATED FROM specs/platform_abi.json by tools/gen_platform_abi.py.

DO NOT EDIT MANUALLY — run `python3 tools/gen_platform_abi.py --generate`.
"""
from __future__ import annotations

SCHEMA_VERSION: int = 1

# ==========================================================================
# SMCCC Vendor HVC Registry (0xC6000000..0xC6000043 + 0x86000010)
# ==========================================================================
WEL2_VERSION_ID: int = 0xC6000000
ASI_WEL2_VERSION_ID: int = 0xC6000000
WEL2_CONSOLE_WRITE_ID: int = 0xC6000004
WEL2_ANS_RESET_ID: int = 0xC6000008
WEL2_DISPLAY_BRIGHTNESS_ID: int = 0xC6000009
WEL2_KBD_BACKLIGHT_ID: int = 0xC600000A
WEL2_AOP_MIC_CTRL_ID: int = 0xC600000B
WEL2_VLINK_WRITE: int = 0xC600000C
WEL2_VLINK_WRITE_ID: int = 0xC600000C
WEL2_VLINK_READ: int = 0xC600000D
WEL2_VLINK_READ_ID: int = 0xC600000D
WEL2_VLINK_STATUS: int = 0xC600000E
WEL2_VLINK_STATUS_ID: int = 0xC600000E
HV_WIN_HVC_VMID_QUERY: int = 0xC6000010
HV_WIN_HVC_VMID_QUERY_32: int = 0x86000010
HV_WIN_HVC_UAT_TLBI_ASID: int = 0xC6000011
HV_WIN_HVC_UAT_TLBI_VA: int = 0xC6000012
HV_WIN_HVC_UAT_TLBI_ALL: int = 0xC6000013
WEL2_PCIE_DART_MAP: int = 0xC6000020
WEL2_PCIE_DART_UNMAP: int = 0xC6000021
WEL2_PCIE_DART_INFO: int = 0xC6000022
HV_WIN_HVC_USB_RECYCLE: int = 0xC6000030
WEL2_USB_RECYCLE_ID: int = 0xC6000030
HV_WIN_HVC_USB_STATUS: int = 0xC6000031
WEL2_USB_STATUS_ID: int = 0xC6000031
HV_WIN_HVC_AGX_INFO: int = 0xC6000034
ASI_HV_WIN_HVC_AGX_INFO: int = 0xC6000034
HV_WIN_HVC_AGX_PS_GFX: int = 0xC6000035
ASI_HV_WIN_HVC_AGX_PS_GFX: int = 0xC6000035
HV_WIN_HVC_CAM_INFO: int = 0xC6000036
APPLE_ISP_EL2_HVC_CAM_INFO: int = 0xC6000036
HV_WIN_HVC_SLEEP_CTRL: int = 0xC6000037
HV_WIN_HVC_TPM_NV: int = 0xC6000038
ASI_TPM2_EL2_NV_HVC_ID: int = 0xC6000038
HV_WIN_HVC_CAM_CTRL: int = 0xC6000039
APPLE_ISP_EL2_HVC_CAM_CTRL: int = 0xC6000039
HV_WIN_HVC_PMC_FLOOR: int = 0xC600003A
HV_WIN_HVC_ANE_INFO: int = 0xC600003B
APPLE_ANE_EL2_HVC_INFO: int = 0xC600003B
HV_WIN_HVC_ANE_CTRL: int = 0xC600003C
APPLE_ANE_EL2_HVC_CTRL: int = 0xC600003C
HV_WIN_HVC_NVRAM: int = 0xC6000040
ASI_NVVARS_RUNTIME_HVC_ID: int = 0xC6000040
HV_WIN_HVC_BLACKBOX: int = 0xC6000041
HV_WIN_HVC_BOOT_HEALTH: int = 0xC6000042
HV_WIN_HVC_NV2_CTRL: int = 0xC6000043

HVC_REGISTRY: dict[int, dict[str, object]] = {
    0xC6000000: {"name": 'WEL2_VERSION_ID', "aliases": ('ASI_WEL2_VERSION_ID',), "subsystem": 'el2_core', "wave": 'wave11'},
    0xC6000004: {"name": 'WEL2_CONSOLE_WRITE_ID', "aliases": (), "subsystem": 'el2_console', "wave": 'wave11'},
    0xC6000008: {"name": 'WEL2_ANS_RESET_ID', "aliases": (), "subsystem": 'ans2', "wave": 'wave11'},
    0xC6000009: {"name": 'WEL2_DISPLAY_BRIGHTNESS_ID', "aliases": (), "subsystem": 'display_backlight', "wave": 'wave11'},
    0xC600000A: {"name": 'WEL2_KBD_BACKLIGHT_ID', "aliases": (), "subsystem": 'kbd_backlight', "wave": 'wave11'},
    0xC600000B: {"name": 'WEL2_AOP_MIC_CTRL_ID', "aliases": (), "subsystem": 'aop_audio', "wave": 'wave11'},
    0xC600000C: {"name": 'WEL2_VLINK_WRITE', "aliases": ('WEL2_VLINK_WRITE_ID',), "subsystem": 'vlink', "wave": 'wave11'},
    0xC600000D: {"name": 'WEL2_VLINK_READ', "aliases": ('WEL2_VLINK_READ_ID',), "subsystem": 'vlink', "wave": 'wave11'},
    0xC600000E: {"name": 'WEL2_VLINK_STATUS', "aliases": ('WEL2_VLINK_STATUS_ID',), "subsystem": 'vlink', "wave": 'wave11'},
    0xC6000010: {"name": 'HV_WIN_HVC_VMID_QUERY', "aliases": (), "subsystem": 'gpu_vmid', "wave": 'wave11'},
    0x86000010: {"name": 'HV_WIN_HVC_VMID_QUERY_32', "aliases": (), "subsystem": 'gpu_vmid', "wave": 'wave11'},
    0xC6000011: {"name": 'HV_WIN_HVC_UAT_TLBI_ASID', "aliases": (), "subsystem": 'gpu_vmid', "wave": 'wave11'},
    0xC6000012: {"name": 'HV_WIN_HVC_UAT_TLBI_VA', "aliases": (), "subsystem": 'gpu_vmid', "wave": 'wave11'},
    0xC6000013: {"name": 'HV_WIN_HVC_UAT_TLBI_ALL', "aliases": (), "subsystem": 'gpu_vmid', "wave": 'wave11'},
    0xC6000020: {"name": 'WEL2_PCIE_DART_MAP', "aliases": (), "subsystem": 'pcie_dart', "wave": 'wave11'},
    0xC6000021: {"name": 'WEL2_PCIE_DART_UNMAP', "aliases": (), "subsystem": 'pcie_dart', "wave": 'wave11'},
    0xC6000022: {"name": 'WEL2_PCIE_DART_INFO', "aliases": (), "subsystem": 'pcie_dart', "wave": 'wave11'},
    0xC6000030: {"name": 'HV_WIN_HVC_USB_RECYCLE', "aliases": ('WEL2_USB_RECYCLE_ID',), "subsystem": 'usb_xhci', "wave": 'wave11'},
    0xC6000031: {"name": 'HV_WIN_HVC_USB_STATUS', "aliases": ('WEL2_USB_STATUS_ID',), "subsystem": 'usb_xhci', "wave": 'wave11'},
    0xC6000034: {"name": 'HV_WIN_HVC_AGX_INFO', "aliases": ('ASI_HV_WIN_HVC_AGX_INFO',), "subsystem": 'agx_gpu', "wave": 'wave11'},
    0xC6000035: {"name": 'HV_WIN_HVC_AGX_PS_GFX', "aliases": ('ASI_HV_WIN_HVC_AGX_PS_GFX',), "subsystem": 'agx_gpu', "wave": 'wave11'},
    0xC6000036: {"name": 'HV_WIN_HVC_CAM_INFO', "aliases": ('APPLE_ISP_EL2_HVC_CAM_INFO',), "subsystem": 'camera_isp', "wave": 'wave11'},
    0xC6000037: {"name": 'HV_WIN_HVC_SLEEP_CTRL', "aliases": (), "subsystem": 'sleep_s0ix', "wave": 'wave11'},
    0xC6000038: {"name": 'HV_WIN_HVC_TPM_NV', "aliases": ('ASI_TPM2_EL2_NV_HVC_ID',), "subsystem": 'ftpm', "wave": 'wave11'},
    0xC6000039: {"name": 'HV_WIN_HVC_CAM_CTRL', "aliases": ('APPLE_ISP_EL2_HVC_CAM_CTRL',), "subsystem": 'camera_isp', "wave": 'wave11'},
    0xC600003A: {"name": 'HV_WIN_HVC_PMC_FLOOR', "aliases": (), "subsystem": 'pmc_clpc', "wave": 'wave11'},
    0xC600003B: {"name": 'HV_WIN_HVC_ANE_INFO', "aliases": ('APPLE_ANE_EL2_HVC_INFO',), "subsystem": 'ane', "wave": 'wave11'},
    0xC600003C: {"name": 'HV_WIN_HVC_ANE_CTRL', "aliases": ('APPLE_ANE_EL2_HVC_CTRL',), "subsystem": 'ane', "wave": 'wave11'},
    0xC6000040: {"name": 'HV_WIN_HVC_NVRAM', "aliases": ('ASI_NVVARS_RUNTIME_HVC_ID',), "subsystem": 'nvram_auth', "wave": 'wave12'},
    0xC6000041: {"name": 'HV_WIN_HVC_BLACKBOX', "aliases": (), "subsystem": 'blackbox_ramoops', "wave": 'wave12'},
    0xC6000042: {"name": 'HV_WIN_HVC_BOOT_HEALTH', "aliases": (), "subsystem": 'boot_health_ab', "wave": 'wave12'},
    0xC6000043: {"name": 'HV_WIN_HVC_NV2_CTRL', "aliases": (), "subsystem": 'nv2_nested', "wave": 'wave13'},
}

# ==========================================================================
# 64-bit hv_win_init() Feature Flags (Wave 11 0..27 Frozen; Wave 12/13 28..34)
# ==========================================================================
HV_WIN_FLAG_PCIE: int = 1 << 0
HV_WIN_FLAG_XHCI: int = 1 << 1
HV_WIN_FLAG_ANS: int = 1 << 2
HV_WIN_FLAG_MTP: int = 1 << 3
HV_WIN_FLAG_AGX: int = 1 << 4
HV_WIN_FLAG_TPM: int = 1 << 5
HV_WIN_FLAG_TSO: int = 1 << 6
HV_WIN_FLAG_POWER: int = 1 << 7
HV_WIN_FLAG_AUDIO: int = 1 << 8
HV_WIN_FLAG_CAMERA: int = 1 << 9
HV_WIN_FLAG_EXT_DP: int = 1 << 10
HV_WIN_FLAG_STANDALONE: int = 1 << 11
HV_WIN_FLAG_AGX_WDDM: int = 1 << 12
HV_WIN_AWFL_AGX: int = 1 << 16
HV_WIN_AWFL_POWER: int = 1 << 17
HV_WIN_AWFL_AUDIO: int = 1 << 18
HV_WIN_AWFL_CAMERA: int = 1 << 19
HV_WIN_AWFL_EXT_DP: int = 1 << 20
HV_WIN_AWFL_XHC0: int = 1 << 21
HV_WIN_FLAG_MEDIA: int = 1 << 22
HV_WIN_FLAG_ANE: int = 1 << 23
HV_WIN_FLAG_DCP: int = 1 << 24
HV_WIN_FLAG_VGIC_DIRECT_ICC: int = 1 << 25
HV_WIN_FLAG_NO_SMP: int = 1 << 26
HV_WIN_FLAG_TETHER_WDT: int = 1 << 27
HV_WIN_FLAG_THIN_EL2_WX: int = 1 << 28
HV_WIN_FLAG_NV2_NESTED: int = 1 << 29
HV_WIN_FLAG_NV2_VBS: int = 1 << 30
HV_WIN_FLAG_NVRAM_AUTH: int = 1 << 31
HV_WIN_FLAG_ANS_LBA_FIREWALL: int = 1 << 32
HV_WIN_FLAG_DMA_DART_LOCKDOWN: int = 1 << 33
HV_WIN_FLAG_BLACKBOX_RAMOOPS: int = 1 << 34

HV_WIN_FLAGS_DEFAULT_L4: int = 0x000000000000000F
HV_WIN_FLAGS_OPTIN_MMIO: int = 0x0000000000000780
HV_WIN_AWFL_OPTIN_MASK: int = 0x00000000001F0000
HV_WIN_FLAGS_WAVE11_FROZEN_MASK: int = 0x000000000FFFFFFF
HV_WIN_FLAGS_WAVE12_SECURITY_MASK: int = 0x0000000790000000
HV_WIN_FLAGS_WAVE13_NV2_MASK: int = 0x0000000060000000

# ==========================================================================
# Named Boot Profiles (explicit_win_flags)
# ==========================================================================
BOOT_PROFILE_WAVE11: int = 0x0000000001CF13BF
BOOT_PROFILE_WAVE11_DIRECT_ICC: int = 0x0000000003CF13BF
BOOT_PROFILE_WAVE12_GAMING_WX: int = 0x0000000793CF13BF
BOOT_PROFILE_WAVE13_SECURITY_NV2: int = 0x00000007F3CF13BF

BOOT_PROFILES: dict[str, int] = {
    'wave11': 0x0000000001CF13BF,
    'wave11_direct_icc': 0x0000000003CF13BF,
    'wave12_gaming_wx': 0x0000000793CF13BF,
    'wave13_security_nv2': 0x00000007F3CF13BF,
}

# ==========================================================================
# ASIBOOT0 Standalone Boot Manifest & Extensions
# ==========================================================================
ASIBOOT0_MAGIC: bytes = b'ASIBOOT0'
ASIBOOT0_FORMAT_VERSION: int = 1
ASIBOOT0_LAYOUT_VERSION: int = 1
ASIBOOT0_ALIGNMENT_BYTES: int = 0x4000
ASIBOOT0_MANIFEST_SIZE: int = 160
ASIBOOT0_HEADER_CRC32_OFFSET: int = 80
ASIBOOT0_EXPLICIT_WIN_FLAGS_OFFSET: int = 152
ASIBOOT0_LOW16_FLAGS_MASK: int = 0x0000FFFF
ASIBOOT0_FLAG_DISPLAY_PHYSICAL: int = 1 << 0
ASIBOOT0_FLAG_DISPLAY_VIRTUAL: int = 1 << 1
ASIBOOT0_FLAG_DEBUG_UART: int = 1 << 2
ASIBOOT0_FLAG_ED25519_SIG: int = 1 << 3
ASIBOOT0_FLAG_AB_SLOT_META: int = 1 << 4
ASIBOOT0_FLAG_VMID1_ISOLATION: int = 1 << 8
ASIBOOT0_FLAG_PCIE_HANDOFF: int = 1 << 9
ASIBOOT0_FLAG_XHCI_HANDOFF: int = 1 << 10
ASIBOOT0_FLAG_BGRT_XZ: int = 1 << 11
ASIBOOT0_FLAG_XZ_PAYLOAD: int = 1 << 12
ASIBOOT0_FLAG_MTP_FW: int = 1 << 13
ASIBOOT0_FLAG_MTP_XZ: int = 1 << 14
ASIBOOT0_FLAG_BGRT_BMP: int = 1 << 15
ASIBOOT0_EXT_MTPFW000_MAGIC: bytes = b'MTPFW000'
ASIBOOT0_EXT_MTPFW000_SIZE: int = 72
ASIBOOT0_EXT_MTPFW000_CRC32_OFFSET: int = 36
ASIBOOT0_EXT_BGRTBMP0_MAGIC: bytes = b'BGRTBMP0'
ASIBOOT0_EXT_BGRTBMP0_SIZE: int = 72
ASIBOOT0_EXT_BGRTBMP0_CRC32_OFFSET: int = 36
ASIBOOT0_EXT_ASISIG00_MAGIC: bytes = b'ASISIG00'
ASIBOOT0_EXT_ASISIG00_SIZE: int = 160

# ==========================================================================
# EL2-Private Vault Partition (ASIWIN_EL2_VAULT)
# ==========================================================================
EL2_VAULT_GPT_TYPE_GUID: str = 'A51E1200-BA07-4F7D-8C2A-E127A0170001'
EL2_VAULT_VOLUME_NAME: str = 'ASIWIN_EL2_VAULT'
EL2_VAULT_SIZE_BYTES: int = 67108864
EL2_VAULT_HEADER_MAGIC: bytes = b'ASIVAULT'
EL2_VAULT_BLOCK_SIZE_BYTES: int = 4096

# ==========================================================================
# Fixed EL2 MMIO Windows, Wave 11 SENR Registers & Platform SPIs
# ==========================================================================
MMIO_TPM0_BASE: int = 0x0F4000000
MMIO_TPM0_SIZE: int = 0x5000
MMIO_TPM0_CTRL_AREA_OFFSET: int = 0x40
MMIO_TPM0_DATA_BUF_OFFSET: int = 0x80
MMIO_TPM0_DATA_BUF_SIZE: int = 0xF80
MMIO_TPM0_RESERVED_END: int = 0x0F4008000
MMIO_SENR_BASE: int = 0x0F4008000
MMIO_SENR_SIZE: int = 0x1000
MMIO_SENR_STAGE2_PAGE_SIZE: int = 0x4000
SENR_REG_THERM_CAP_PCT: int = 0x68
SENR_REG_STANDBY_FLOOR: int = 0x6C
SENR_REG_SENR_CAPS: int = 0x70
SENR_REG_SENR_CAP_CPPC_OWNS_THERM_STANDBY: int = 0x1
MMIO_CPPC_BASE: int = 0x0F4009000
MMIO_CPPC_SIZE: int = 0x1000
MMIO_CPPC_CPU_STRIDE: int = 0x40
MMIO_VUART0_BASE: int = 0x0F400C000
MMIO_VUART0_SIZE: int = 0x1000

AGX0_SPI: int = 714
CAM0_SPI: int = 715
GED0_SPI: int = 716
VUART0_SPI: int = 717
AGX_RESERVED_VMID: int = 0
