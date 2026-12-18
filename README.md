# AsiWin — Native Bare-Metal Windows 11 ARM64 on Apple Silicon

Native bare-metal **Windows 11 ARM64** (`ntoskrnl.exe` / `hal.dll`) booting directly on Apple Silicon hardware with zero CPU emulation and zero modifications to macOS (`Macintosh HD` remains untouched).

[![Primary Target](https://img.shields.io/badge/Primary-Apple%20M4%20(T8132)%20%2F%20M2%20(T8112)-111827?style=flat-square&logo=apple)](specs/platform_abi.json)
[![OS](https://img.shields.io/badge/OS-Windows%2011%20ARM64-0078D4?style=flat-square&logo=windows11)](docs/WAVE11_CHECKPOINT_AND_NEXT_WAVES_LEDGER.md)
[![License](https://img.shields.io/badge/License-MIT-22C55E?style=flat-square)](LICENSE)
[![CI](https://github.com/Nikita56792/asiwin/actions/workflows/ci.yml/badge.svg)](https://github.com/Nikita56792/asiwin/actions/workflows/ci.yml)

**Links:**
[Project Site (RU)](https://parhelio.ru/#asiwin) ·
[Project Site (EN)](https://global.parhelio.ru/#asiwin) ·
[Technical Wiki (EN)](https://parhelio.ru/docs/en/macwin/architecture/) ·
[Technical Wiki (RU)](https://parhelio.ru/docs/macwin/architecture/) ·
[Third-Party Notices & Clean-Room Policy](THIRD_PARTY_NOTICES.md)

---

## Overview

AsiWin combines an EL2 `m1n1` hypervisor extension (`patches/m1n1/` + `hypervisor/el2_security/`), a quiet `RELEASE` TianoCore EDK2 UEFI firmware (`firmware/AsiWinPkg/`) with dynamic multi-SoC ACPI generation (`acpi/`), 10 in-repo WDK ARM64 drivers (`drivers/`), out-of-tree Borealis/Glass and Mesa GPU/NPU/ISP patches (`patches/`), and a native macOS SwiftUI installer (`installer/`).

- **Live-verified on Apple M4 (`Mac16,13` / `T8132`)** — primary target through Waves 11–13 with quiet `RELEASE` UEFI: **`14.5 s` cold boot**, **`0` Device Manager errors**, hardware 3D GPU (`G16G`), `NPU 0` (`38 TOPS`), live HD/12 MP ISP camera, audio, Wi-Fi/BT, NVMe, USB 2/3, and HID.
- **Live-verified on Apple M2 (`Mac14,2` / `T8112`)** — verified through Wave 32 with bare-metal internal NVMe boot, `AppleAgxWddm` (`0.1.877.0`), audio, Wi-Fi 6 / BT 5.3, SPI keyboard, Force Touch trackpad, and USB-C power/hot-plug.
- **Staged / experimental profiles** — M4 Max (`T6041`), M4 Pro (`T6040`), M1 (`T8103`), and M2 Pro/Max (`T6020`/`T6021`).

---

## SoC Support Matrix

| SoC / Platform | Machine / Profile | Status | Notes |
|---|---|---|---|
| **Apple M4 (`T8132`)** | `Mac16,13` (`t8132-10c`) | **Live-Verified (Primary)** | Waves 11–13, quiet `RELEASE` UEFI, `14.5 s` cold boot, `0` Device Manager errors, 3D `G16G`, NPU (`38 TOPS`), ISP camera |
| **Apple M2 (`T8112`)** | `Mac14,2` (`t8112-8c`) | **Live-Verified (Wave 32)** | Internal 4Kn NVMe boot, `G14G` (`AppleAgxWddm 0.1.877.0`), speakers/AUX/mic, Wi-Fi 6 / BT 5.3, HID, SMC/DVFS |
| **Apple M4 Max (`T6041`)** | `Mac16,5` (`t6041-16c` / `t6041-14c`) | **Staged (Unbooted)** | Full IODT captured (`830/830` nodes), ACPI DSDT + UEFI/driver profiles staged and `iasl`-verified |
| **Apple M4 Pro (`T6040`)** | `T6040` | **Staged (Experimental)** | SoC hardware/driver tables staged; unbooted on bare metal |
| **Apple M1 (`T8103`)** | `t8103-8c` | **Staged (Experimental)** | ACPI & freestanding driver profiles staged and `iasl`-verified; unbooted |
| **Apple M2 Pro / Max (`T6020`/`T6021`)** | `t6021-12c` | **Staged (Experimental)** | ACPI & freestanding driver profiles staged and `iasl`-verified; unbooted |
| **Apple M1 Pro/Max/Ultra & M3 Family** | — | **Not Implemented** | No SoC ACPI/EL2/driver profiles yet |
| **QEMU ARM64 Virt** | `qemu-m4max` | **CI / Emulation Harness** | Automated QEMU + AICv2/v3 + WDK verification harness (`patches/qemu/`, `bench/`) |

---

## Driver & Software Stack (`f107c09`)

### In-Repo WDK ARM64 Drivers (`drivers/`)

| Component | Version | Framework | Scope |
|---|---|---|---|
| `AppleAns` | `1.0.0.13` | Storport | Native Apple ANS2 NVMe, RTKit v12, SART/DART 4K↔16K DMA |
| `ApplePower` | `1.0.0.27` | KMDF / PEP | SMC battery & thermal telemetry, DVFS PEP governor, CD3217 USB-C PD |
| `AppleWlanBt` | `1.0.0.36` | WiFiCx | Broadcom PCIe MsgBuf Wi-Fi, 802.11↔802.3, live FW quirk patches & trap recovery |
| `AppleBt` | `1.0.0.25` | BTHX | Standalone Broadcom PCIe Bluetooth transport |
| `AppleAudio` | `1.0.0.33` | ACX | Speaker array with Q31 brickwall/excursion/thermal DSP limiter, 3.5 mm AUX, AOP DMIC |
| `AppleInput` | `1.0.0.19` | VHF / HID | Built-in SPI keyboard, DockChannel MTP, Force Touch Precision Trackpad (+ `AsiKbdBacklight`) |
| `AppleAgx` | `1.0.0.14` | KMDOD | Native Retina GOP display driver, backlight control (+ `apple-agx-vk` Vulkan ICD winsys) |
| `AppleMedia` | `1.0.0.8` | KMDF / MFT | Hardware video decode/encode (`AVD`/`AVE`) kernel interface + `AppleMediaMft` COM MFT |
| `AppleCamera` | `1.0.0.18` | KMDF | Apple ISP kernel interface & read-only firmware loader |
| `AppleAne` | `1.0.0.9` | KMDF / EP | Apple Neural Engine kernel driver + `AppleAneEp` user-mode execution provider |

### Out-of-Tree Borealis/Glass & Mesa Stack (`patches/`)

| Component | Version / Patch | Scope |
|---|---|---|
| `AppleAgxWddm` | `0.1.895.14` live on M4 (`0.1.895.13` in `patches/glass/asiwin-m4-g16.patch`); `0.1.877.0` on M2 (`patches/glass/asiwin-t8112-g14g.patch`) | WDDM 3D GPU KMD for Apple `G16G` (M4) and `G14G` (M2) |
| `AppleAne` MCDM | `2.0.7.2` | Windows MCDM `NPU 0` compute adapter on M4 (`38 TOPS`) |
| `AppleIsp` | `1.0.0.22` | Live HD / 12 MP camera AVStream pipeline |
| Mesa UMDs (8 DLLs) | `patches/mesa/` | `vulkan_asahi` (Honeykrisp Vulkan 1.4), `AuroraD3D11`, and `AuroraD3D12` (ARM64X) |

### Companions & Installer

- **`AsiWinAgent 1.1.1`** (`tools/win_agent/`): Windows service managing USB-C/`XHC1` hot-plug recycling, telemetry, and EL2 HVC coordination.
- **`AsiKbdBacklight`** (`tools/kbd_backlight/`): Keyboard backlight brightness companion.
- **`AsiWinHealthSvc`**: Windows boot-health confirmation service for Wave 12 A/B slot commit (`HVC 0xC6000042`).
- **macOS SwiftUI Installer** (`installer/`): 6-step guided installer supporting **Profile A (`gaming_wx`)** and **Profile B (`security_nv2`)**, paired with **`RecoveryApp`** (`installer/RecoveryApp/`).

---

## Architecture & Waves 11–13 Highlights

```mermaid
flowchart TD
    IB["Apple iBoot / Startup Options<br/>(macOS · Windows 11)"]
    EL2["EL2 Hypervisor: m1n1 + el2_security + nv2_nested<br/>Direct ICC vGICv3 · PSCI SMP · DART Lockdown · 16K W^X<br/>ANS2 LBA Firewall · 64 MiB AEAD Vault · fTPM 2.0 CRB · FEAT_NV2"]
    UEFI["Quiet RELEASE EDK2 UEFI (AsiWinPkg)<br/>asi-acpigen · AsiWinTpm2ConfigDxe · AsiWinBlackboxDxe<br/>Secure Boot + Auth NVRAM (0xC6000040) · RAMOOPS (0xC6000041) · A/B (0xC6000042)"]
    WIN["Unmodified Windows 11 ARM64 (4 KiB EL1/EL0)<br/>10 In-Repo WDK Drivers · Glass/Mesa 3D, NPU & ISP · Companion Services"]

    IB --> EL2 --> UEFI --> WIN
```

- **Wave 11 — M4 `G16G` 3D GPU & Low-Latency Core:** Native M4 `G16G` 3D graphics with DirectScanout / MPO3 presentation, 66× GPU command-submission speedup, Pure-UMA VRAM accounting, and Direct ICC vGIC interrupt injection.
- **Wave 12 — EL2 Security, Persistence & Recovery:**
  - `ans_firewall`: EL2 ANS2 LBA-firewall blocking out-of-partition SSD access + compacted virtual GPT.
  - `vault`: 64 MiB ChaCha20-Poly1305 AEAD encrypted EL2 Vault.
  - `dma_wx`: DART DMA aperture lockdown + 16 KiB Stage-2 `W^X` enforcement.
  - `ftpm_bitlocker` & `nvram_auth`: fTPM 2.0 CRB, UEFI Secure Boot (`AsiWinTpm2ConfigDxe`), and EL2 Authenticated NVRAM (`HVC 0xC6000040`).
  - `blackbox_ab`: 4 MiB RAMOOPS crash blackbox (`HVC 0xC6000041`, `AsiWinBlackboxDxe`) and Ed25519-signed A/B boot-slot rollback (`HVC 0xC6000042`).
  - Cross-layer ABI SSOT in [`specs/platform_abi.json`](specs/platform_abi.json) checked across C, UEFI, `m1n1`, and Python by 23 automated checks in [`tools/verify_specs.py`](tools/verify_specs.py).
- **Wave 13 — `FEAT_NV2` Nested Virtualization:** `nv2_nested` 4 KiB → 16 KiB Shadow Stage-2 translator on Apple M4, permanent `VMID 0` reservation for AGX UAT isolation, `ICH_LR0..7_EL2` virtual GIC list-register multiplexing, and EL2 control hypercall `HVC 0xC6000043` (selectable via Profile B `security_nv2`).
- **Quiet `RELEASE` UEFI Boot:** Production EDK2 `RELEASE` profile strips serial debug noise, bringing M4 (`Mac16,13`) cold boot to `14.5 s` with `0` Device Manager errors.

---

## Current Limitations

- **Test-Signed Drivers (`testsigning=on`):** Drivers are locally test-signed and do not yet carry Microsoft WHQL attestation; kernel-mode anti-cheats (e.g., Riot Vanguard, FACEIT AC, EAC, BattlEye) and enforced HVCI are unsupported. See [`docs/ANTICHEAT_WHQL_AND_COMPATIBILITY.md`](docs/ANTICHEAT_WHQL_AND_COMPATIBILITY.md).
- **External Display & USB4/Thunderbolt:** External DisplayPort 1.4 (`DCPext`) and USB4 / Thunderbolt 4/5 PCIe tunneling are not yet implemented (standard USB 2.0 / USB 3.x host devices work).
- **Hardware-Unavailable Features:** Touch ID / Secure Enclave (SEP) remains bound to macOS; hardware x86 TSO mode is absent from Apple M4 silicon (see [`docs/m9_architectural_feasibility_tso_sep_nv2.md`](docs/m9_architectural_feasibility_tso_sep_nv2.md)).
- **Copilot+ & Windows Recall:** Unsupported — M4 ANE is rated at `38 TOPS` (`< 40 TOPS` Copilot+ requirement) and is not a Microsoft-certified NPU.
- **Wave 12 / 13 Soak In Progress:** Multi-reboot BitLocker auto-unlock, A/B rollback recovery, and nested Hyper-V / WSL2 soak testing are still underway.
- **Source-Only Clean-Room Repo:** Contains zero Apple firmware binaries and zero Microsoft OS/WDK binaries. Users extract peripheral firmware locally from their own macOS installation via `tools/wdk_build/extract_macos_firmware.py` and supply their own licensed Windows 11 ARM64 media.

---

## Repository Layout

| Path | Description |
|---|---|
| [`drivers/`](drivers/) | 10 WDK ARM64 kernel drivers (`apple-ans`, `apple-power`, `apple-wlan-bt` [WiFiCx + `win_bt/` BTHX], `apple-audio`, `apple-input`, `apple-agx`, `apple-media` [+ `mft/`], `apple-camera`, `apple-ane` [+ `umd/`]) + `apple-agx-vk` Vulkan ICD winsys + `common/` |
| [`hypervisor/`](hypervisor/) | `el2_security/` (Wave 12 `ans_firewall`, `vault`, `dma_wx`, `ftpm_bitlocker`, `nvram_auth`, `blackbox_ab`, Wave 13 `nv2_nested`, and `tests/evil_guest_test.c`), `pack_boot_bin.py`, `asiwin_platform_abi_gen.py`, and `tests/` |
| [`firmware/`](firmware/) | TianoCore EDK2 `AsiWinPkg` DXE drivers (`AppleAnsDxe`, `AppleVgicSelfTestDxe`, `AsiWinAcpiDxe`, `AsiWinBlackboxDxe`, `AsiWinNvVarsDxe`, `AsiWinRamDiskDxe`, `AsiWinSimpleFbDxe`, `AsiWinSmbiosDxe`, `AsiWinTpm2ConfigDxe`) and `build_uefi.sh` |
| [`acpi/`](acpi/) | `asi-acpigen` freestanding C11 multi-SoC ACPI table generator (`MADT`, `PPTT`, `GTDT`, `FADT`, `MCFG`, `DBG2`, `SPCR`, `TPM2`, `DSDT.asl`) + `iasl` test suite |
| [`specs/`](specs/) | Cross-layer ABI SSOT ([`platform_abi.json`](specs/platform_abi.json)) and hardware/driver safety contracts ([`hardware_contracts.json`](specs/hardware_contracts.json)) |
| [`patches/`](patches/) | Out-of-tree patches for upstream [`m1n1/`](patches/m1n1/), Borealis [`glass/`](patches/glass/), [`mesa/`](patches/mesa/), and [`qemu/`](patches/qemu/) |
| [`installer/`](installer/) | macOS SwiftUI 6-step installer (Profile A `gaming_wx` / Profile B `security_nv2`) and standalone [`RecoveryApp/`](installer/RecoveryApp/) |
| [`tools/`](tools/) | Contract verifier (`verify_specs.py`), ABI codegen (`gen_platform_abi.py`), WDK ARM64 build/signing/firmware-extraction scripts (`wdk_build/`), `AsiWinAgent` (`win_agent/`), `AsiKbdBacklight` (`kbd_backlight/`), dual-boot tooling (`boot_entry/`), and tests (`tests/`) |
| [`hardware/`](hardware/) | Sanitized Apple Silicon IODT/ADT profiles (`t8112_mac14_2.*`, `t6041_mac16_5.*`, `soc_profiles.json`) and parsers |
| [`bringup/`](bringup/) | Tethered USB-C `m1n1` bring-up tools, hardware safety runbook, and pytest suites |
| [`bench/`](bench/) | QEMU/HVF installation and WDK PE/ARM64 verification harnesses |
| [`docs/`](docs/) | Architecture notes, Wave 11–13 ledger, FMEA, WHQL/anti-cheat roadmap, and install guides |

---

## Host Verification & Build Commands

Driver cores and EL2 security modules are written in freestanding C11 (`-std=c11 -Wall -Wextra -Werror`) and tested on host with **ASan + UBSan** plus `--target=aarch64-pc-windows-msvc -ffreestanding -mgeneral-regs-only` cross-compilation checks.

```bash
# 1. Cross-layer ABI & safety contract verifier (23 checks)
python3 tools/verify_specs.py

# 2. All 10 in-repo driver C11 test suites (ASan/UBSan + ARM64 MSVC cross-check)
for d in apple-ans apple-agx apple-agx-vk apple-ane apple-audio apple-camera apple-input apple-media apple-power apple-wlan-bt; do
  make -C "drivers/$d" test
done

# 3. Multi-SoC ACPI generator & iasl validation (requires ACPICA: brew install acpica)
make -C acpi test

# 4. Wave 12 EL2 security, Wave 13 FEAT_NV2, evil-guest & hypervisor C11 tests
for m in ans_firewall vault dma_wx ftpm_bitlocker nvram_auth blackbox_ab nv2_nested tests; do
  make -C "hypervisor/el2_security/$m" test
done
make -C hypervisor/tests test

# 5. UEFI NvVars binary format & Python ABI / boot-packer / tooling pytest suites
clang -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -O1 -g \
  firmware/AsiWinPkg/Drivers/AsiWinNvVarsDxe/AsiWinNvVarsFormat.c \
  firmware/AsiWinPkg/Drivers/AsiWinNvVarsDxe/test_nvvars_format.c \
  -o /tmp/test_nvvars_format && /tmp/test_nvvars_format

python3 -m pytest \
  tools/tests/test_platform_abi.py \
  hypervisor/tests/test_pack_boot_bin.py \
  hypervisor/tests/test_pack_boot_bin_wave12.py \
  tools/boot_entry/test_setup_win11_boot_entry.py \
  bringup/test_m2_agx_probe.py \
  bringup/test_m2_dynamic_ram_and_inspect.py \
  tools/test_vlink_and_tooling.py
```

### WDK ARM64 Driver Build & Local Firmware Extraction

Building signed `.sys` / `.cat` / `.dll` driver packages requires Windows 11 ARM64 with Visual Studio Build Tools (ARM64) and WDK `10.0.28000+` using [`tools/wdk_build/AsiWinDrivers.sln`](tools/wdk_build/AsiWinDrivers.sln) (`Release|ARM64`) or [`tools/wdk_build/build_wdk_parallels.py`](tools/wdk_build/build_wdk_parallels.py). Extract runtime peripheral firmware strictly read-only from your own macOS installation via:

```bash
python3 tools/wdk_build/extract_macos_firmware.py --help
```

---

## License & Support

- **License:** MIT License ([`LICENSE`](LICENSE)). Per-file component licenses (`BSD-2-Clause-Patent`, `GPL-2.0-or-later OR MIT`), upstream attributions, clean-room firmware policy, and trademark notices are documented in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
- **Support Development:** [Boosty](https://boosty.to/parhelios/donate) · [YooMoney](https://yoomoney.ru/to/4100119696403242)
