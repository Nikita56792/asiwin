# AsiWin — Native Bare-Metal Windows 11 ARM64 on Apple Silicon M2

**Unmodified bare-metal Windows 11 Pro ARM64 booting natively on Apple Silicon M2 (`Mac14,2` / `T8112` / `J413`) with custom WDF/ACX/WiFiCx/BTHX/WDDM drivers, EL2 `m1n1` hypervisor extensions, native EDK2 UEFI/ACPI firmware, and dual/triple-boot tooling.**

[![Target](https://img.shields.io/badge/Target-Apple%20M2%20%2F%20T8112%20%2F%20Mac14%2C2-111827?style=flat-square&logo=apple)](specs/hardware_contracts.json)
[![OS](https://img.shields.io/badge/OS-Windows%2011%20Pro%20ARM64%2026300-0078D4?style=flat-square&logo=windows11)](docs/M2_WIN11_MASTER_AUDIT_AND_ROADMAP.md)
[![License](https://img.shields.io/badge/License-MIT-22C55E?style=flat-square)](LICENSE)
[![Drivers](https://img.shields.io/badge/Drivers-WDF%20%2F%20ACX%20%2F%20WiFiCx%20%2F%20BTHX%20%2F%20WDDM-6366F1?style=flat-square)](drivers/)
[![CI](https://github.com/Nikita56792/asiwin/actions/workflows/ci.yml/badge.svg)](https://github.com/Nikita56792/asiwin/actions/workflows/ci.yml)

---

## Overview

**AsiWin** runs an **unmodified Microsoft Windows 11 ARM64** kernel (`ntoskrnl.exe` / `hal.dll`) directly on Apple Silicon hardware — no CPU emulation, no virtualized storage or networking, and zero modifications to macOS (`Macintosh HD` remains completely untouched).

A thin EL2 hypervisor layer (`m1n1` Windows mode) bridges Apple-specific platform primitives (AICv2/v3 → hardware `vGICv3`, `PSCI` SMP bring-up, `DART`/SART DMA handoff, `CRB` vTPM 2.0, and UAT `VMID=0` isolation) into a native **TianoCore EDK2** (`AsiWinPkg`) UEFI environment with dynamically generated **ACPI** tables (`asi-acpigen`, 7 SoC profiles) and **8 custom ARM64 Windows kernel drivers** plus a Vulkan 1.3 ICD foundation.

---

## Live Hardware Status Matrix

**Reference Hardware:** Apple MacBook Air 13" M2 (`Mac14,2` / `T8112` / `J413`, 16 GB RAM, 256 GB internal 4Kn NVMe SSD), running Windows 11 Pro ARM64 (`26300`).

> Status distinguishes strictly between features **live-verified on real M2 bare-metal hardware** vs. components **in active development / bring-up**.

| Subsystem | Driver / Component | Status on Real M2 Hardware (`Mac14,2`) | Notes |
|---|---|---|---|
| **Hypervisor, UEFI & ACPI** | `m1n1` EL2 Windows mode + `AsiWinPkg` EDK2 + `asi-acpigen` (`T8112`) | **Live-Verified** | 8-core SMP (`4E Blizzard + 4P Avalanche`), **15.2 GiB** usable RAM, `vGICv3` (`53/53` self-tests), CRB vTPM 2.0, deterministic SMBIOS UUIDv5 |
| **Internal NVMe Storage** | `AppleAns` (`1.0.0.8`, Storport) | **Live-Verified** | Native Apple ANS2 NVMe + RTKit v12 + SARTv3 / 4K↔16K DART translation; boots installed Windows 11 directly from internal 4Kn SSD |
| **Display (2D Retina GOP)** | `AppleAgx` (`1.0.0.10`, KMDOD) | **Live-Verified** | Native **2560×1664** Retina GOP framebuffer + `AppleAgx` KMDOD display driver |
| **3D GPU Acceleration (`G14G`)** | `AppleAgxWddm` (Borealis Glass port) + `AsiWinAcpiDxe` (`AGX0`/`AGBP`) + `AppleAgxVkIcd` | **In Progress / Experimental** | Phase-2 EL2 G14G InitData/carveout handoff + EDK2 `APG08112`/1 GiB `AGBP` SSDT complete; `AppleAgxWddm` M2 G14G V13.5 bring-up in progress |
| **Audio (Speakers, AUX, Mic)** | `AppleAudio` (`1.0.0.15`, ACX) | **Live-Verified** | 4-speaker `SN012776` array with Q31 DSP brickwall/excursion/thermal protection, `CS42L84` 3.5 mm AUX (48 kHz), and AOP DMIC |
| **Wi-Fi 6** | `AppleWlanBt` (`1.0.0.21`, WiFiCx) | **Live-Verified** | Broadcom `BCM4387` PCIe MsgBuf, up to 1.2 Gbps link, DHCP, captive portal, 802.11↔802.3 translation, live in-TCM `wlc_sup` NULL-check quirk patch (`WlanFwQuirkPatches=1`), and automatic trap self-recovery |
| **Bluetooth 5.3** | `AppleBt` (`1.0.0.19`, BTHX) | **Live-Verified** | Standalone Broadcom `BCM4387` PCIe BTHX driver with instant A2DP audio auto-reconnect |
| **Keyboard & Trackpad** | `AppleInput` (`1.0.0.10`, VHF/HID) | **Live-Verified** | Built-in SPI keyboard + DockChannel MTP + Force Touch Precision Trackpad HID |
| **Power, Thermal & USB-C** | `ApplePower` (`1.0.0.13`, KMDF/PEP) + `AsiWinAgent` | **Live-Verified** | SMC battery & thermal telemetry, dynamic DVFS PEP governor, CD3217 USB-C PD, and `XHC1` hot-plug recycle via `AsiWinAgent` + EL2 HVC |
| **Camera (ISP)** | `AppleCamera` (`1.0.0.7`, KMDF) | **Driver Loaded / ISP Bring-Up** | Driver loads and passes host ASan/UBSan + firmware-loader tests; live ISP AVStream pipeline bring-up in progress |
| **Dual / Triple Boot** | `tools/boot_entry/` + `installer/` (SwiftUI) | **Ready / Tested** | Coexists cleanly with `macOS` + `m1n1-dev` + native `Windows 11` Apple Startup Options entry with custom Fluent volume icon |

> Multi-SoC groundwork: `asi-acpigen` and driver core libraries already carry verified SoC profiles and freestanding tests for **7 Apple Silicon targets** (`t8112-8c` M2, `t6041-16c`/`14c` M4 Max, `t8132-10c` M4, `t6021-12c` M2 Max, `t8103-8c` M1, and `qemu-m4max`), with M2 (`Mac14,2`) as the primary live-verified bare-metal target.

---

## Honest Limitations

We keep a strict, transparent boundary on what does **not** work today or cannot work without Apple/Microsoft signing:

- **Apple Neural Engine (ANE / NPU):** Proprietary hardware interface with no Windows ML/NPU driver.
- **Windows Recall & Copilot+ NPU features:** Unsupported without a Windows-certified 40+ TOPS NPU.
- **Kernel-mode Anti-Cheats:** Anti-cheat systems that require **Microsoft WHQL attestation + UEFI Secure Boot** with `testsigning=OFF` (such as Riot Vanguard, FACEIT AC, Easy Anti-Cheat, and BattlEye kernel drivers) are **not supported** under local test-signing. See [docs/ANTICHEAT_WHQL_AND_COMPATIBILITY.md](docs/ANTICHEAT_WHQL_AND_COMPATIBILITY.md) for the legitimate WHQL + Secure Boot roadmap.
- **Touch ID / Secure Enclave (SEP):** Biometric authentication remains hardware-bound to macOS SEP.
- **Hardware 3D GPU & Webcam:** Desktop currently runs on the live-verified 2560×1664 Retina GOP + `AppleAgx` KMDOD pipeline while Phase-2 `G14G` WDDM 3D (`AppleAgxWddm` / Borealis Glass port) and `AppleCamera` ISP streaming are completed.

---

## Architecture

```mermaid
flowchart TD
    IB["Apple iBoot / Startup Options<br/>(macOS · m1n1-dev · Windows 11)"]
    EL2["m1n1 EL2 Hypervisor (Windows Mode)<br/>vGICv3 · PSCI SMP · Stage-2 VMID=1 · DART/SART<br/>CRB vTPM 2.0 · 30-bit FB / DCP · HVC Bridge"]
    UEFI["EDK2 UEFI (AsiWinPkg) + Dynamic ACPI (asi-acpigen)<br/>MADT · PPTT · GTDT · FADT · MCFG · TPM2 · DSDT<br/>SMBIOS UUIDv5 · NvVars · vGIC Self-Test (53/53)"]
    NT["Unmodified Windows 11 Pro ARM64 Kernel<br/>4 KiB EL1/EL0 · Storport · ACX · WiFiCx · BTHX · VHF · PoFx"]

    subgraph DRIVERS["AsiWin Custom ARM64 Kernel Drivers & User-Mode Services"]
        direction LR
        D1["AppleAns<br/>ANS2 NVMe"]
        D2["AppleAgx / WDDM<br/>Display & 3D"]
        D3["AppleAudio<br/>ACX + Q31 DSP"]
        D4["AppleWlanBt + AppleBt<br/>BCM4387 Wi-Fi 6 / BT 5.3"]
        D5["AppleInput<br/>SPI KB + MTP PTP"]
        D6["ApplePower + AsiWinAgent<br/>SMC · DVFS · PD · XHC1"]
        D7["AppleCamera<br/>ISP Bring-Up"]
    end

    IB --> EL2
    EL2 --> UEFI
    UEFI --> NT
    NT --> DRIVERS
```

---

## Repository Layout

| Directory | Purpose |
|---|---|
| [`drivers/`](drivers/) | 8 Windows ARM64 kernel drivers (`apple-ans`, `apple-agx`, `apple-audio`, `apple-wlan-bt` [WiFiCx + standalone `win_bt/` BTHX], `apple-input`, `apple-power`, `apple-camera`) + Vulkan 1.3 ICD winsys (`apple-agx-vk`), each with a freestanding C11 `core/` + ASan/UBSan host unit tests |
| [`acpi/`](acpi/) | `asi-acpigen` — freestanding C11 multi-SoC ACPI table generator (`MADT`, `PPTT`, `GTDT`, `FADT`, `MCFG`, `DBG2`, `SPCR`, `TPM2`, `DSDT.asl`) + `iasl` verification harness for 7 SoC profiles |
| [`firmware/`](firmware/) | Native TianoCore EDK2 `AsiWinPkg` DXE/PEI drivers (`AppleAnsDxe`, `AppleVgicSelfTestDxe`, `AsiWinSmbiosDxe`, `AsiWinNvVarsDxe`, `AsiWinRamDiskDxe`, `AsiWinSimpleFbDxe`, `AsiWinBootManagerLib`) and macOS LLVM build script (`build_uefi.sh`) |
| [`hypervisor/`](hypervisor/) | `ASIBOOT0` standalone boot-image packer (`pack_boot_bin.py`), EL2 Windows hypervisor host C11 regression suite (`tests/test_hv_win.c`), and reliability audit |
| [`bringup/`](bringup/) | Safe USB-C `m1n1` tethered bring-up, live RAM/register inspection, AGX read-only probe, hardware safety runbook (zero PMU/APFS write guards), and pytest suites |
| [`installer/`](installer/) | Native macOS SwiftUI / SwiftPM installer (`AsiWinInstaller` & `AsiWinUsbSetup`) with Dry-Run/Live safety engine, Dev Trace console, and unit tests |
| [`tools/`](tools/) | High-assurance contract verifier (`verify_specs.py`), stack gate runner (`check_stack.py`), WDK ARM64 build/signing/WHQL scripts (`wdk_build/`), `AsiWinAgent` (`win_agent/`), dual/triple-boot Startup Picker tool (`boot_entry/`), and WinPE diagnostics (`winpe_diag/`) |
| [`specs/`](specs/) | Single source of truth for cross-layer hardware/ABI/safety contracts (`hardware_contracts.json`) and feature specifications |
| [`hardware/`](hardware/) | Sanitized Apple Silicon device-tree / MMIO / IRQ topology profiles (`t8112_mac14_2.*`, `t6041_mac16_5.*`, `soc_profiles.json`) and ADT/IODT parsers |
| [`patches/`](patches/) | Out-of-tree patches for upstream components (`m1n1`, `edk2`, `qemu`, Borealis `Glass`) |
| [`bench/`](bench/) | Automated QEMU/HVF installation, QMP screen capture, and WDK PE/ARM64 verification harnesses |
| [`docs/`](docs/) | Deep-dive engineering documentation (architecture, FMEA, problem post-mortems, dual-boot install guide, WHQL/anti-cheat roadmap, HASE/SDD methodology) |

> **Note:** Upstream reference repositories (`source/`) and all proprietary Apple firmware / Microsoft OS binaries are strictly `.gitignore`d and are never committed to this repository.

---

## Host Unit Testing & Verification

All driver core libraries are written in freestanding C11 (`-std=c11 -Wall -Wextra -Werror`) so they compile and run on host under **AddressSanitizer + UndefinedBehaviorSanitizer** *and* cross-compile cleanly to `--target=aarch64-pc-windows-msvc -ffreestanding -mgeneral-regs-only` (verified zero libc imports, zero FPU/NEON instructions in kernel paths).

### 1. Driver C11 Unit Tests (ASan + UBSan + ARM64 MSVC Cross-Check)

```bash
for d in apple-ans apple-agx apple-agx-vk apple-audio apple-camera apple-input apple-power apple-wlan-bt; do
  make -C "drivers/$d" test
done
```

### 2. Multi-SoC ACPI Table Generator & `iasl` Verification

```bash
# Requires ACPICA (`brew install acpica` on macOS or `apt install acpica-tools` on Linux)
make -C acpi test
```

### 3. UEFI NvVars Binary Format Unit Tests

```bash
clang -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -O1 -g \
  firmware/AsiWinPkg/Drivers/AsiWinNvVarsDxe/AsiWinNvVarsFormat.c \
  firmware/AsiWinPkg/Drivers/AsiWinNvVarsDxe/test_nvvars_format.c \
  -o /tmp/test_nvvars_format && /tmp/test_nvvars_format
```

### 4. High-Assurance Contract Verification (`specs/hardware_contracts.json`)

```bash
python3 tools/verify_specs.py
```

Verifies INF DCH/ARM64 decorations, KMD↔ICD ABI `_Static_assert` parity, zero FPU/banned calls in kernel C sources, Q31 speaker protection invariants, ACPI↔EL2 IRQ/MSI parity, zero-PMU-write AST guards across live bring-up scripts, and `.sln`/`.vcxproj` sync in ~0.12 s.

### 5. Python Tooling & Bring-Up Test Suites

```bash
python3 -m pytest \
  tools/boot_entry/test_setup_win11_boot_entry.py \
  bringup/test_m2_agx_probe.py \
  bringup/test_m2_dynamic_ram_and_inspect.py \
  hypervisor/tests/test_pack_boot_bin.py \
  tools/test_vlink_and_tooling.py
```

### 6. Windows ARM64 WDK Driver Build & Local Firmware Extraction

Building signed `.sys` / `.cat` / `.dll` binaries requires a Windows 11 ARM64 environment with **Visual Studio Build Tools (ARM64)** and **WDK 10.0.28000+**:

1. Build all 8 kernel drivers + `AppleAgxVkIcd` via [`tools/wdk_build/AsiWinDrivers.sln`](tools/wdk_build/AsiWinDrivers.sln) (`Release|ARM64`) or automate from macOS via [`tools/wdk_build/build_wdk_parallels.py`](tools/wdk_build/build_wdk_parallels.py) and [`tools/wdk_build/SignAndStage.ps1`](tools/wdk_build/SignAndStage.ps1).
2. Extract required vendor Wi-Fi/BT/MTP firmware strictly read-only from your own macOS installation:
   ```bash
   python3 tools/wdk_build/extract_macos_firmware.py --help
   ```
3. See [`docs/INSTALL_AND_DUALBOOT_GUIDE.md`](docs/INSTALL_AND_DUALBOOT_GUIDE.md) and [`bringup/HARDWARE_SAFETY_RUNBOOK.md`](bringup/HARDWARE_SAFETY_RUNBOOK.md) before touching any live Apple Silicon hardware.

---

## Credits & Legal

- **[Asahi Linux / m1n1](https://github.com/AsahiLinux/m1n1):** Foundational Apple Silicon reverse engineering, hardware documentation, and the `m1n1` EL2 hypervisor/bootloader base.
- **[TianoCore EDK2](https://github.com/tianocore/edk2):** Open-source UEFI firmware framework powering `AsiWinPkg`.
- **Aurora Silicon / Borealis Glass:** Apple Silicon WDDM GPU driver architecture and research informing our Phase-2 `AppleAgxWddm` port.
- **[Mesa / Honeykrisp](https://mesa3d.org):** Apple Silicon Vulkan/AGX compiler and DRM UAPI design patterns.

### License & Proprietary Notice

Original AsiWin source code is licensed under the **[MIT License](LICENSE)** (with select EDK2-facing modules under `BSD-2-Clause-Patent` as noted in their `SPDX-License-Identifier` headers).

**No Apple firmware blobs and no Microsoft Windows binaries or OS images are included in or redistributed by this repository.** Users must supply their own licensed Windows 11 ARM64 installation media and extract vendor hardware firmware strictly from their own Mac's macOS installation.
