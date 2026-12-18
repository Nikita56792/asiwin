# Third-Party Notices, Component Licenses & Clean-Room Policy

Original AsiWin source code is licensed under the **MIT License** (see [`LICENSE`](LICENSE)), except where an individual component or source file carries an explicit `SPDX-License-Identifier` header. Where present, the file-level `SPDX-License-Identifier` governs that file.

---

## Component-Specific Licenses

- **UEFI Firmware & Select Driver Modules (`BSD-2-Clause-Patent`)**
  Files under `firmware/AsiWinPkg/` and `drivers/apple-ane/` (including the `AppleAneEp` user-mode execution provider under `drivers/apple-ane/umd/`), as well as any other source files explicitly carrying `SPDX-License-Identifier: BSD-2-Clause-Patent`, are licensed under `BSD-2-Clause-Patent` for upstream TianoCore EDK2 compatibility.
- **EL2 Security & Nested Virtualization Modules (`GPL-2.0-or-later OR MIT`)**
  Files under `hypervisor/el2_security/` (and `m1n1`-facing EL2 hypervisor patches under `patches/m1n1/`) explicitly carrying `SPDX-License-Identifier: GPL-2.0-or-later OR MIT` are dual-licensed under `GPL-2.0-or-later OR MIT` for compatibility with upstream `m1n1` and Linux kernel conventions.

---

## Third-Party Attributions

AsiWin builds on and interoperates with open-source research and projects from the Apple Silicon, UEFI, and graphics communities:

1. **Asahi Linux / `m1n1`** (`MIT License`)
   <https://github.com/AsahiLinux/m1n1>
   Hardware documentation, device-tree conventions, and the upstream EL2 hypervisor/bootloader foundation extended by AsiWin Windows mode.

2. **TianoCore EDK2** (`BSD-2-Clause-Patent` License)
   <https://github.com/tianocore/edk2>
   Open-source UEFI firmware framework powering `firmware/AsiWinPkg/`.

3. **Aurora Silicon / Borealis Glass**
   Community research and reference WDDM, MCDM, and ISP driver architecture for Apple Silicon hardware enablement on Windows ARM64.

4. **Mesa / Honeykrisp & Asahi DRM UAPI** (`MIT License`)
   <https://mesa3d.org>
   Vulkan / DRM UAPI structures, shader-compiler conventions, and user-mode graphics drivers referenced by `drivers/apple-agx-vk/` and `patches/mesa/`.

5. **ACPICA (`iasl`)**
   Used as a build and verification tool for compiling and validating generated ACPI DSDT tables in `acpi/`.

---

## Clean-Room Vendor Firmware & Operating System Policy

This repository contains **ONLY** original source code, documentation, scripts, ACPI/UEFI definitions, out-of-tree patches, and open-source build/test infrastructure:

- **NO proprietary Apple firmware files** (including Wi-Fi/Bluetooth `.trxse`, `.trx`, `.clmb`, `.txcb`, `.ptb`, `.bin`, ISP, DCP, ANE, or MTP firmware), macOS binaries, or IM4P/IPSW payloads are included in or redistributed by this repository.
- **NO Microsoft Windows operating system images** (`.iso`, `.wim`, `.esd`), Windows binaries, or Windows Driver Kit (WDK) proprietary headers/libraries are included in or redistributed by this repository.
- Any vendor firmware required by Apple Silicon peripherals at runtime must be extracted strictly read-only by the user from their own macOS installation on their own hardware (for example via `tools/wdk_build/extract_macos_firmware.py`).
- Windows 11 ARM64 must be obtained directly from Microsoft under a valid Windows license.

---

## Trademarks & Non-Affiliation

Apple, Mac, MacBook Air, MacBook Pro, Apple Silicon, and macOS are trademarks of Apple Inc.
Microsoft, Windows, BitLocker, and Hyper-V are trademarks of Microsoft Corporation.
Broadcom is a trademark of Broadcom Inc.

AsiWin is an independent open-source project and is not affiliated with, sponsored by, or endorsed by Apple Inc. or Microsoft Corporation.
