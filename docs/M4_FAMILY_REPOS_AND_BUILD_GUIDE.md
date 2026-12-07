# Apple M4 Family (`T8132` M4 · `T6040` M4 Pro · `T6041` M4 Max) — Upstream Repositories, Architecture Delta, Codebase Audit & Bare-Metal Windows 11 ARM64 Bring-Up Guide

> **Engineering Honesty & Verification Contract**
> - **Upstream ecosystem status** was verified via live web research across Asahi Linux, Aurora Silicon (`Glass` / `aura` / `mu` / `mesa`), Gravity Linux, SiliconCamp, NT-for-ASi, WatariBoot, and Linux 7.3/7.4 kernel submissions (through late 2026).
> - **Local `asiwin` status** was audited directly (read-only) against `acpi/src/profiles.c`, `hardware/soc_profiles.json`, `hardware/t6041_mac16_5.{h,json}`, `drivers/*`, `firmware/AsiWinPkg/*`, `installer/Sources/AsiWinInstallerCore/HardwareInspector.swift`, `bringup/asiwin_tether.py`, `/Volumes/w11-dev/m1n1/unified-m1n1-win/`, `/Volumes/w11-dev/borealis-build/Glass/`, and `/Volumes/w11-dev/borealis-build/sources/mesa/`.
> - **Zero exaggeration:** Live bare-metal Windows 11 ARM64 proof in `asiwin` currently exists on **M2 Air (`Mac14,2` / `T8112`)**. Every M4 (`T6041` / `T6040` / `T8132`) artifact in this repository is currently **host-tested, live-IODT-verified (`Mac16,5`), or WDK-compiled**, and has **not yet executed a live bare-metal Windows 11 boot on M4 silicon**.

---

## 1. Executive Summary: Real-World Bare-Metal M4 Status (Late 2026)

| Target OS / Layer | M4 Base (`T8132` *Donan*) | M4 Pro (`T6040` *Brava Chop*) | M4 Max (`T6041` *Brava*) | Reality Check |
| :--- | :--- | :--- | :--- | :--- |
| **1TR `kmutil` -> `m1n1` raw EL2 boot + USB-C proxy** | **Working** (`AsahiLinux/m1n1` `v1.9.9+`) | **Working** (`AsahiLinux/m1n1` `v1.9.9+`) | **Working** (`AsahiLinux/m1n1` `v1.9.9+`) | Raw boot runs at EL2 without SPTM; macOS HV tracing requires `SPTM_EMULATION` / `SPTM_NESTED_VIRT` due to GL2 SPTM. |
| **Mainline / Asahi Linux (`AsahiLinux/linux`)** | **Early TTY boot** (Linux 7.3/7.4 DTs, AICv3, ANS2 NVMe, PCIe, I2C, simpledrm) | **Barebones TTY boot** (`t6040.dtsi` Oct 2026 series, AICv3, NVMe, PCIe) | **Barebones TTY boot** (`t6041.dtsi` Oct 2026 series, AICv3, NVMe, PCIe) | Consumer Fedora Asahi Remix installer **not yet ready** for M4 (M3 reached GA; M4 GPU/DCP/cpufreq/cpuidle/TB5 still WIP/TBA). |
| **Gravity Linux (`GravityLinux/linux`, `gravity-m4`)** | **Alpha KDE Wayland Desktop** on M4 Mac mini (`Mac16,10`): HDMI DCP + Mesa **OpenGL 3.3 / ES 3.0** | Experimental / unvalidated | Experimental / unvalidated | First public hardware-accelerated M4 Linux desktop (clean-room Fedora fork); suspend, USB-C video, TB, Vulkan still WIP. |
| **Community M4 Pro Linux (`Omarchy-M4-Native`)** | — | **Experimental TTY/desktop** (`SMC`, `AOP` sensors, `BCM4388` Wi-Fi/BT with `allow_bcm4388=1`) | — | Confirms `BCM4388` (`14e4:4434`/`5f72`) requires binding `brcmfmac` before Bluetooth HCI on M4. |
| **Aurora Silicon `Glass` (Windows 11 ARM64)** | **Not yet supported** (untested target) | **Not yet supported** (untested target) | **Not yet supported** (untested target) | `Glass` hardware-verified targets are **M3 Max (`T6031` `j516c`)**, **M5 Air (`T8142` `j813`)**, and **M6 (`T8152` `j804`)**; `aurora-silicon/mesa` already carries `G16G`/`G16S`/`G16C` AGX3 command-stream packing. |
| **SiliconCamp / NT-for-ASi (Windows 11 ARM64)** | **UEFI builds only** (`MAC16_3_EFI.fd` v0.9.0 + 10 `m1n1-windows` M4 patches) | No firmware package (`docs/t604x.md` only) | No firmware package (`docs/t604x.md` only) | Neither SiliconCamp nor NT-for-ASi has booted the Windows 11 kernel on physical M4 hardware. |
| **Local `asiwin` stack (this workspace)** | Partial ACPI/EDK2 + full ANS/AGX/Power/Camera/Media/ANE core tables; **unbooted** | `m1n1` XHCI/PCIe/PSCI/CPPC + `ApplePower` only; **missing ACPI/EDK2/INFs** | **Live `Mac16,5` IODT (`830/830` regs)**, full 12-stub ACPI, `ASI_WIN_EFI-t6041-hvc.fd` (3 MiB), `asiwin-t6041-boot.bin` (5.76 MiB), 10 WDK drivers; **unbooted** | Closest local path to live M4 Windows 11 boot; 8 concrete code gaps identified in Section 5 below. |

---

## 2. Complete Registry of Public Upstream & Community Repositories

### 2.1 Bootloaders, Hypervisors, UEFI & Linux Kernel Trees

| Repository | URL | Key Branch(es) / Tags | Maintainers | M4 (`T8132` / `T6040` / `T6041`) Capabilities Today |
| :--- | :--- | :--- | :--- | :--- |
| **AsahiLinux/m1n1** | https://github.com/AsahiLinux/m1n1 | `main`, `v1.9.9+` (local mirror `@ 5d915ba`) | Hector Martin (`marcan`), Sven Peter (`svenpeter42`), Janne Grunau (`jannau`), Yureka Lilian (`yrlf`) | Core EL2 stage-1/2 bootloader & proxy. Supports `T8132`/`T6040`/`T6041`, AICv3 dynamic ADT offsets, `NVME_T8132` split-BAR + IOQ writes, `apcie,t8132`/`apcie,t6040`, `SARTv3`/`SARTv4`, SPMI USB-C port controllers, SMP `>4`-core clusters, `cpufreq` `0x440f8` SError guard (on `T6040`), and `SPTM_EMULATION`/`SPTM_NESTED_VIRT` modes. |
| **AsahiLinux/linux** | https://github.com/AsahiLinux/linux | `asahi`, `asahi-wip`, `fairydust`; upstream Linux `7.3`/`7.4` | Sven Peter, Janne Grunau, Yureka Lilian, Alyssa Rosenzweig, ChaosPrincess | Upstream minimal Device Trees (`t8132.dtsi`, `t6040.dtsi`, `t6041.dtsi`, per-machine `Mac16,x` DTs), `apple,t8132-aic3` / `apple,t6041-aic3`, Yureka Lilian's `nvme: apple: add t8132 (M4) ANS2 NVMe support` patch (`separate_nvmmu_region`, `need_ioq_register`), PCIe, I2C, watchdog, pinctrl, simpledrm TTY boot. GPU/DCP/cpufreq/cpuidle/TB5 still WIP/TBA. |
| **AsahiLinux/u-boot** | https://github.com/AsahiLinux/u-boot | `asahi` | Janne Grunau, Mark Kettenis, Asahi team | Stage-2 UEFI payload chainloaded by `m1n1` for Linux boot; tracks `m1n1` SPMI USB-C and `t8132`/`t604x` DT integration. |
| **AsahiLinux/devicetrees** | https://github.com/AsahiLinux/devicetrees | `main` | Asahi team | Synchronized DT mirror bundled into `m1n1` / `u-boot` installer stages. |
| **AsahiLinux/docs** | https://github.com/AsahiLinux/docs | Wiki (`Feature Support`, `Device Support`) | Asahi team | Authoritative M4 / M4 Pro / M4 Max hardware bring-up tracker and `Mac16,x` SoC codename catalog. |
| **GravityLinux/linux** | https://github.com/GravityLinux/linux | `gravity-m4` | Gravity Linux contributors | Clean-room Fedora remix kernel delivering **early-alpha hardware-accelerated KDE Plasma Wayland** on base M4 Mac mini (`Mac16,10` / `T8132`) with HDMI DCP + Mesa **OpenGL 3.3 / ES 3.0**. |
| **GravityLinux/bootloader** | https://github.com/GravityLinux/bootloader | `main` | Gravity Linux contributors | `m1n1`-derived M4 bootloader + SPTM-aware macOS tracing stack. |
| **GravityLinux/installer** | https://github.com/GravityLinux/installer | `main` | Gravity Linux contributors | macOS-invoked installer for M4 Mac mini alpha (paired with `installer-next`). |
| **Omarchy-M4-Native** | https://github.com/kazuhidet/Omarchy-M4-Native | `main` | `kazuhidet` | Experimental native Linux bring-up logs for M4 Pro (`T6040`) laptops: SMC, AOP sensors, and `BCM4388` Wi-Fi/BT (`allow_bcm4388=1`, `brcmfmac` before BT HCI). |

### 2.2 Native Windows 11 ARM64 & 3D GPU Stacks

| Repository | URL | Key Branch(es) | Maintainers | Role & M4 Status |
| :--- | :--- | :--- | :--- | :--- |
| **aurora-silicon/Glass** | https://github.com/aurora-silicon/Glass | `unified-windows` *(default)* | Aurora Silicon | Open-source MIT Windows 11 ARM64 driver stack (60 drivers, 47 host test suites): `AicHal`, **Borealis** `AppleAgxWddm` (unified WDDM + DCP), `AppleDisplay` (DCP v27.2 120 Hz ProMotion HDR), `AppleNvme`, `AppleMtpHid` (Force Touch), `AppleBcmWifi`/`Bt`, `AppleCentauri*`, `AppleIsp`, `AppleAne`, `AppleAvd`/`Ave`, `AppleCpuFreqPep`, `AppleTso`. Verified on M3 Max (`T6031`), M5 (`T8142`), M6 (`T8152`); **M4 is NOT YET a supported boot target** (`agxw_profile.c` lacks G16 profiles). |
| **aurora-silicon/aura** | https://github.com/aurora-silicon/aura | `unified-windows` *(Win)* · `main` *(Linux)* | Aurora Silicon | `m1n1`-derived EL2 hypervisor with `FEAT_NV2` + emulated GICv3/GICv2m (Hyper-V/WSL2 verified on `T6031` & `T8142`), SPTM handling, and USB proxy. |
| **aurora-silicon/mu** | https://github.com/aurora-silicon/mu | `unified-windows` | Aurora Silicon | Project Mu UEFI + per-Mac ACPI/CSRT/MADT/SMBIOS publication for Glass targets. |
| **aurora-silicon/mesa** | https://github.com/aurora-silicon/mesa | `unified-windows` *(Win)* · `aurora-wip` *(Linux)* | Aurora Silicon | **Borealis UMDs**: Vulkan 1.4 ICD (`vulkan_asahi.dll`), native ARM64X D3D12 (`AuroraD3D12.dll`), `AuroraD3D11`, OpenGL (`VK_DRIVER_ID_AURORA_BOREALIS`). **ALREADY implements AGX3 command-stream packing, USC Gen 3 compiler, and drm-shim contracts for `AGX_CHIP_G16G` (`0x8132`), `AGX_CHIP_G16S` (`0x6040`), and `AGX_CHIP_G16C`/`G16X` (`0x6041`)** (compile/test-grounded, not yet M4-Windows hardware-verified). |
| **aurora-silicon/aurora-installer** | https://github.com/aurora-silicon/aurora-installer | `main` | Aurora Silicon | Extracts per-machine macOS vendor firmware (`ESP:\vendorfw\firmware.tar` + SHA-256 manifest) for Windows & Linux. |
| **aurora-silicon/linux** & **u-boot** | https://github.com/aurora-silicon/linux · `/u-boot` | `aurora-edge` / `main` | Aurora Silicon | Linux kernel & U-Boot trees powering Fedora/Debian/NixOS/Omarchy Aurora on M1–M5. |
| **0xFlan/SiliconCamp** | https://github.com/0xFlan/SiliconCamp | `main`, release `v0.9.0` (local snapshot in `source/SiliconCamp-main`) | `0xFlan` | Native Windows bring-up research for **M4 `Mac16,3` (`J624` / `T8132`)**: 10 `m1n1-windows` vGIC/PSCI/PCIe M4 patches, Project Mu `MAC16_3_EFI.fd`, `AppleVgicSelfTestDxe`, `scripts/check-acpi.py`, `docs/t604x.md`. No live M4 Windows boot yet; no `T604X` UEFI package. |
| **NT-for-ASi** (`amarioguy`) | https://github.com/NT-for-ASi (`m1n1_windows`, `apple_silicon_platforms_mu`, `apple_silicon_nt_drivers`, `arm-trusted-firmware-apple`) | `main` | Arminder Singh (`amarioguy`), `graphine27`, `zx` | Pioneer NT-on-Apple-Silicon (NTASP) org: Project Mu UEFI port, early GIC-emulating `m1n1_windows`, and HAL extensions. M4 bare-metal Windows remains experimental/unbooted. |
| **paulsmir/m1n1_windows** | https://github.com/paulsmir/m1n1_windows | `main` (local snapshot `@ 9cd80ac`) | `paulsmir` | `m1n1` Windows hypervisor fork (`hv_vgic.c`, `hv_psci.c`) merged as one upstream base of `unified-m1n1-win`. |
| **WatariBoot** | Local snapshot `source/WatariBoot-main` | — | Flavio A. Ciani | Minimal EL2 hypervisor / AIC / GICv2m / `acpigen` research bench (`T8103` `J293`). |
| **Upstream Mesa** | https://gitlab.freedesktop.org/mesa/mesa | `main` (Mesa 25/26) | Alyssa Rosenzweig, Faith Ekstrand, Asahi team | Fully upstream `asahi` Gallium3D (OpenGL 4.6) & **Honeykrisp** (Vulkan 1.3/1.4) + DRM Native Context (`muvm`/`virglrenderer`). Production on G13/G14/G15; G16/M4 awaits kernel DRM stabilization. |

---

## 3. Complete M4 Hardware Lineup (`Mac16,1`–`Mac16,13`)

| Model ID | Board / Product | Marketing Model | SoC (Chip ID / Codename) | CPU Clusters (Shipping SKUs) | GPU (Cores / Arch) | USB / Thunderbolt |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `Mac16,1` | `J604` (`J604AP`) | MacBook Pro 14" (M4, Nov 2024) | `T8132` (`0x8132` *Donan*) | 2 clusters: `6E + 4P` (10c) | `G16G` (10c) | 3× Thunderbolt 4 (`USB4`) + HDMI + SDXC |
| `Mac16,2` | `J623` (`J623AP`) | iMac 24" 2-port (M4, Nov 2024) | `T8132` (`0x8132` *Donan*) | 2 clusters: `4E + 4P` (8c) | `G16G` (8c) | 2× Thunderbolt 4 (`USB4`) |
| `Mac16,3` | `J624` (`J624AP`) | iMac 24" 4-port (M4, Nov 2024) | `T8132` (`0x8132` *Donan*) | 2 clusters: `6E + 4P` (10c) | `G16G` (10c) | 4× Thunderbolt 4 (`USB4`) |
| `Mac16,5` | `J616c` (`J616cAP`) | MacBook Pro 16" (M4 Max, Nov 2024) | `T6041` (`0x6041` *Brava*) | 3 clusters: `4E+6P+6P` (16c) / `4E+5P+5P` (14c) | `G16X`/`G16C` (40c / 32c) | 3× **Thunderbolt 5** + HDMI + SDXC (`GL9755`) |
| `Mac16,6` | `J614c` (`J614cAP`) | MacBook Pro 14" (M4 Max, Nov 2024) | `T6041` (`0x6041` *Brava*) | 3 clusters: `4E+6P+6P` (16c) / `4E+5P+5P` (14c) | `G16X`/`G16C` (40c / 32c) | 3× **Thunderbolt 5** + HDMI + SDXC (`GL9755`) |
| `Mac16,7` | `J616s` (`J616sAP`) | MacBook Pro 16" (M4 Pro, Nov 2024) | `T6040` (`0x6040` *Brava Chop*) | 3 clusters: `4E+5P+5P` (14c) | `G16S` (20c) | 3× **Thunderbolt 5** + HDMI + SDXC (`GL9755`) |
| `Mac16,8` | `J614s` (`J614sAP`) | MacBook Pro 14" (M4 Pro, Nov 2024) | `T6040` (`0x6040` *Brava Chop*) | 3 clusters: `4E+5P+5P` (14c) / `4E+4P+4P` (12c) | `G16S` (20c / 16c) | 3× **Thunderbolt 5** + HDMI + SDXC (`GL9755`) |
| `Mac16,9` | `J575c` (`J575cAP`) | Mac Studio (M4 Max, Mar 2025) | `T6041` (`0x6041` *Brava*) | 3 clusters: `4E+6P+6P` (16c) / `4E+5P+5P` (14c) | `G16X`/`G16C` (40c / 32c) | 4× rear **TB5** + 2× front USB-C + 10GbE + HDMI + SDXC |
| `Mac16,10` | `J773g` (`J773gAP`) | Mac mini (M4, Nov 2024) | `T8132` (`0x8132` *Donan*) | 2 clusters: `6E + 4P` (10c) | `G16G` (10c) | 3× rear TB4 + 2× front USB-C + HDMI + GbE/10GbE |
| `Mac16,11` | `J773s` (`J773sAP`) | Mac mini (M4 Pro, Nov 2024) | `T6040` (`0x6040` *Brava Chop*) | 3 clusters: `4E+5P+5P` (14c) / `4E+4P+4P` (12c) | `G16S` (20c / 16c) | 3× rear **TB5** + 2× front USB-C + HDMI + GbE/10GbE |
| `Mac16,12` | `J713` (`J713AP`) | MacBook Air 13" (M4, Mar 2025) | `T8132` (`0x8132` *Donan*) | 2 clusters: `6E + 4P` (10c) | `G16G` (8c / 10c) | 2× Thunderbolt 4 (`USB4`) |
| `Mac16,13` | `J715` (`J715AP`) | MacBook Air 15" (M4, Mar 2025) | `T8132` (`0x8132` *Donan*) | 2 clusters: `6E + 4P` (10c) | `G16G` (10c) | 2× Thunderbolt 4 (`USB4`) |

*(Note: `Mac16,4` is unassigned in Apple's model table.)*

---

## 4. M4 Family (`T8132` / `T6040` / `T6041`) vs M2 (`T8112`) Hardware Architecture Delta

Every address below for `T6041` (`Mac16,5`) and `T8112` (`Mac14,2`) is verified directly against `hardware/t6041_mac16_5.json`, `hardware/t8112_mac14_2.json`, and `hardware/soc_profiles.json`.

### 4.1 Master Silicon Delta Table

| Subsystem | M2 (`T8112` *Staten*, `H14`) | M4 (`T8132` *Donan*, `H16`) | M4 Pro (`T6040` *Brava Chop*) / M4 Max (`T6041` *Brava*, `H16`) | Windows 11 ARM64 / EL2 Impact |
| :--- | :--- | :--- | :--- | :--- |
| **PA Width & DRAM Base** | **36-bit** (`0x8_0000_0000`) | **42-bit** (`0x100_0000_0000`, 1 TB alias) | **42-bit** (`0x100_0000_0000`, 1 TB alias) | vGIC moves from `0xF00000000`/`0xF10000000` -> **`0x5000000000`/`0x5100000000`/`0x5200000000`**; Stage-2 `VTCR_EL2` & DMA must support 42-bit PA. |
| **CPU ISA & MIDR** | ARMv8.5-A (`0x32` Blizzard / `0x33` Avalanche), `4E+4P` | ARMv9.2-A + **SME/SME2** (`0x52`/`0x53` Donan), `6E+4P` / `4E+4P` | ARMv9.2-A + **SME/SME2** (`0x58`/`0x59` Brava), `4E+6P+6P` / `4E+5P+5P` / `4E+4P+4P` | Two P-clusters (`Aff1=1,2`) on `T604x`; SMP clusters >4 cores require wide core-index masks (`smp.c:193-196`); `E+P` core counts vary per binned SKU. |
| **SPTM / GL2 & Apple Sysregs** | Unlocked (`apple_sysregs_unlocked=true`): `CYC_OVRD`, `AMX`, `ACTLR_EL12[1]` (HW TSO) accessible | **Locked** (`apple_sysregs_unlocked=false`), SPTM at **GL2** in macOS 15+ | **Locked** (`apple_sysregs_unlocked=false`), SPTM at **GL2** in macOS 15+ | See **§4.2**: `CYC_OVRD` trap requires `HCR_EL2.TWI` -> `WFE` emulation; HW TSO unavailable; SME/MTE must be explicitly configured/masked for Windows EL1. |
| **Interrupt Controller** | **AICv2** (`aic,2`, `0x23B0C0000`, event `+0x8000`, `irq_cfg +0x2000`, ~1150 IRQs) | **AICv3** (`aic,3`, `0x381180000`, dynamic ADT offsets, `>1760` IRQs) | **AICv3** (`aic,3`, `0x502400000`, size `0x1CC000`, event `+0x40000` `0x502440000`, `extint +0x10000`, stride `0x4A00`, `>2583` IRQs) | See **§4.3**: Almost every M4 device IRQ exceeds ARM GICv3's 1019 SPI ceiling -> mandatory EL2 `hv_win_msi` remapping into `[512..767]`. |
| **GPU Architecture** | `AGX G14G` (39-bit UAT, 8–10c, `sgx 0x204000000`, `gfx-asc 0x206400000`, USC Gen 2, HAL Legacy) | `AGX G16G` (**AGX3 42-bit UAT**, 8–10c, USC Gen 3, HAL 200, Dynamic Caching + RT) | `AGX G16S` (2×10=20c) / `G16X`/`G16C` (4×10=40c, `sgx 0x288000000` `0x3758000`, `gfx-asc 0x28A600000` `iop,ascwrap-v6`, `rtkit_private_vm 0xfffffc0000000000`) | See **§4.4**: Uses 42-bit unified **v6** contract (`agxw_submit_private_v6`), NOT G14G 39-bit V13.5 initdata; `sgx` IRQs `1481..1507` & `gfx-asc` IRQs `1501..1504` all >1019. |
| **Display (DCP)** | `disp0 0x230000000`, `dcp0 0x231C00000`, 1× `dispext`; macOS 13.5 DCP stub compatible | `disp0` + `dcp` (`iop,ascwrap-v6`); **requires macOS 15 Sequoia / 26 Tahoe DCP ABI** | `disp0 0x400000000`, `dcp0 0x402E00000` (`iop,ascwrap-v6`), **4×** `dispext0..3` (`0x3A0/600/604/304000000`); macOS 15+/26+ DCP ABI | Cannot downgrade DCP firmware to 13.5! Boot initially via iBoot GOP linear FB + EL2 shadow blitter; native 120 Hz ProMotion requires DCP v26/v27.2 protocol alignment (`AppleDisplay`). |
| **PMGR & CPU DVFS** | `PMGR 0x23B000000`, `PMGR1 0x23B700000`, `0x440F8` write safe; E 2424 / P 3492 MHz | `PMGR 0x380700000` (`cpu_start +0x34000`), **`0x440F8` SError guard**; E 2890 / P 4408 MHz | `PMGR 0x502280000`, `PMGR1 0x502800000` (`cpu_start +0x88000`), **`0x440F8` SError guard**; E 2890 / P 4512 MHz | Writing `cluster->base + 0x440f8` in raw boot triggers an immediate **SError** on `T604x`/`T8132` (`skip_misc_440f8 = true` mandatory!). |
| **ANS2 NVMe Storage** | Unified BAR `reg[3]` (`0x27BCC0000`), `SARTv3` (`0x27BC50000`), IRQ `724` | **Split BAR** `NVME_T8132` (`reg[3]` NVMMU + `reg[9]` NVMe), **IOQ regs `0x1200`/`0x1208`**, **`SARTv4`**, mailbox `0x81600000`, IRQs `1003..1018` | **Split BAR** `NVME_T8132`: NVMMU `0x40DCC0000` (`reg[3]`), NVMe `0x44DCC0000` (`reg[9]`), ASC `0x409600000`, `SARTv3` (`0x40DC50000`), NVMe IRQ **`2583`** (mbox `1530..1533`) | `AppleAns.sys` already supports `ANS_LAYOUT_SPLIT_T8132`, IOQ workaround (`0x1200`/`0x1208`), and both `SARTv3` (`T6041`) & `SARTv4` (`T8132`). |
| **PCIe Root Complex (`apcie0`)** | `APCIE_T81XX`: ECAM `0x690000000`, MMIO32 `0xC0000000 -> 0x6C0000000` (`_TRA=0x600000000`), Gen1 MSI | `APCIE_T8132`: ECAM `0x1CB0000000`, MMIO32 `0x80000000 -> 0xB80000000` (`_TRA=0xB00000000`), Gen2 `MSIMAP 0x3800`, MSI AIC `1506` | `APCIE_T8132` (`apcie,t6040`): ECAM `0x1CB0000000`, RC `0x414000000`, MMIO32 `0x80000000 -> 0xB80000000`, Prefetch `0xBC0000000`, `PHY_RESET=BIT(4)`, Gen2 `MSIMAP 0x3800`, MSI AIC `2071..2102` | Both `T8132` and `T604x` share `APCIE_T8132` Gen2 MSI (`MSIADDR_LO/HI 0x16C/0x170`, `MSIMAP 0x3800`) and `DART_T8110` (256 SIDs). |
| **USB-C / Thunderbolt** | 2× USB4/TB3 (`usb-drd0/1` `0x382/502280000`), `CD3217` I2C PD | 2–4× **TB4** (`usb-drd` at **low 1 GB** `0x02280000..0x1A280000`!), `apciec 0x1C50000000+` | 3× **Thunderbolt 5** (`usb-drd0..2` `0x382/38A/392280000`, IRQs `1619`/`1651`/`1683`; `apciec0..2` `0x1C5/1C6/1C70000000`; `atc-phy0..3`; SPMI ACE3 PD) | `T8132` requires low-1GB Stage-2 MMIO mapping (`requires_low_1gb_mmio_map=true`); `T604x` USB2/3 DWC3 xHCI works independently of TB5 PCIe tunneling. |
| **Wi-Fi / BT / SDXC** | `BCM4387 C2` (`14e4:4433`/`5F71`), no SDXC on Air | `BCM4388` Wi-Fi 6E (`14e4:4434`/`5F72`), `GL9755` (`17a0:9755`) on MBP 14" | `BCM4388` Wi-Fi 6E (`14e4:4434`, BAR0 `0xB83000000`, BAR2 `0xB82000000`) & BT (`14e4:5F72`), `GL9755` SDXC (`17a0:9755`) | `AppleWlanBt` already carries `14e4:4434`/`5F72` INFs & SoC profiles; note Apple's ADT compatible still says `wlan-pcie,bcm4387` for legacy matching. |
| **Audio / Input / SMC / ANE / ISP** | 4× `SN012776` + `CS42L84`; MTP `0x24EB14000` (IRQ `850`); SMC `0x23E400000` (IRQ `502`); `H14` ANE 15.8 TOPS; 1080p ISP | `H16` ANE **38.0 TOPS**; 12MP Center Stage ISP; AV1 HW decode (`AVD`) | 6× `SN012776` + `CS42L84` (I2C2 `0x4B`), `admac-base-ns 0x513800000` (IRQ `754`), `admac-leap-ns 0x513300000` (IRQ `757`); MTP `reg[1..3]` `0x514B14/30/34000` (IRQ `776`), `mtp ASC 0x514600000` (`ascwrap-v6`); SMC `0x50C600000` (I2A IRQ `999`); `H16` ANE **38.0 TOPS** (`ane-type=0x110`, `dart-id=35`); dual `AVE`/`AVD` + HW AV1; 12MP ISP (`0x580000000`, IRQ `646 -> SPI 715`) | SMC IRQ must use `irqs[3]` (I2A recv-not-empty = `999` on `T6041`, NOT `996` send-empty). `T6041` `CAM0` IRQ `646` collides with MSI `[512..703]` and is remapped to SPI `715`. |

### 4.2 Deep-Dive: ARMv9.2, SME/SME2, SPTM/GL2 & Locked `CYC_OVRD` on M4

1. **SPTM / GL2 vs Raw `m1n1` Boot:** Starting with M4 + macOS 15 Sequoia, Apple replaced in-kernel PPL with **SPTM (Secure Page Table Monitor)** executing in Apple's proprietary **GL2** ring above EL2.
   - When booting **bare-metal `m1n1` directly via `1TR` `kmutil configure-boot --raw`** (no XNU loaded), `m1n1` takes control at EL2 cleanly without SPTM locking Stage-2 page tables — which is why raw `m1n1`, Linux, and Windows EL2 hypervisors (`unified-m1n1-win`, `aura`) still boot on M4.
   - When using `m1n1`'s hypervisor to **boot macOS as a guest** (for reverse-engineering/tracing DCP or AGX), SPTM requires `SPTM_EMULATION` or `SPTM_NESTED_VIRT` (`HCR_NV2 | HCR_NV`, `VNCR_EL2`, `SYS_IMP_APL_AVNCR_EL2`) — already present in `unified-m1n1-win/src/hv/hv.c:491-504`.
2. **The M4 `WFI` / `CYC_OVRD` Trap (Why Naive Windows Boots Crash Immediately):**
   - On M1–M3 (`apple_sysregs_unlocked = true`), `m1n1` writes `SYS_IMP_APL_CYC_OVRD` with `CYC_OVRD_WFI_MODE(2)` so Windows' plain architectural `WFI` in `HalProcessorIdle` stays in shallow retention without losing CPU registers.
   - On M4 (`chickens.c:112`), `apple_sysregs_unlocked = false` — `CYC_OVRD` is locked. An untrapped `WFI` drops into deep power-gate state that zeroes `x0..x18` (destroying Windows' `KPCR` in `x18` -> immediate `BugCheck 0xA` in `KfRaiseIrql`).
   - **Already solved in `unified-m1n1-win/src/hv/hv.c:1876-1897`:** `hv_win_init()` probes `CYC_OVRD` under `exc_guard`; when locked (`hv_win_cyc_ovrd_safe == false`), it sets **`HCR_EL2.TWI`** and emulates guest `WFI` safely via `WFE` (`hv_win_psci.c:356`).
3. **ARMv9.2 SME / SME2, `SMCR_EL2`, `CPTR_EL2`, `ACTLR_EL2` Trap Handling:**
   - `hv.c:448-456` (`hv_enable_sme_zt0`): checks `ID_AA64PFR1_EL1.SME == ID_AA64PFR1_SME2` and sets `SMCR_EL2.EZT0` so ZT0 SME2 state does not unexpectedly trap.
   - `hv.c:1863-1865`: sets `CPTR_EL2.FPEN = 0b11` (bits `[21:20]`) and clears `TTA` (bit `28`) & `TCPAC` (bit `31`) plus `MDCR_EL2[11:8]` for zero-trap guest FP/SIMD/debug performance.
   - `hv_win_vgic.c:1967-1971`: under `HCR_EL2.TID3`, masks **`ID_AA64PFR1_EL1.SME` (`[27:24]`) and `MTE` (`[11:8]`)** to `0` so Windows 11 ARM64 sees a clean ARMv8.6/v9 baseline matching RAZ `ID_AA64SMFR0_EL1` and `HCR_EL2.ATA = 0` — preventing Windows from attempting unsupported SME context saves or MTE tag operations!
   - `hv.c:1808-1835`: `ACTLR_EL2` is supported (`features_m4.actlr_el2 = true`), and `HV_WIN_FLAG_TSO` (`ACTLR_EL12[1]`) is explicitly guarded by `apple_sysregs_unlocked` so M4 safely skips HW TSO instead of faulting.

### 4.3 Deep-Dive: AICv3 (`aic,3`) & Mandatory High-IRQ Remapping

- Unlike AICv2 (fixed `AIC2_IRQ_CFG = 0x2000`, `AIC2_CAP0 = 0x4`, `AIC2_MAXNUMIRQ = 0xC`), **AICv3 reads its register layout dynamically from the ADT** (`aic-iack-offset`, `cap0-offset`, `maxnumirq-offset`, `extint-baseaddress`, `extintrcfg-stride`, `intmaskset-stride`, `intmaskclear-stride`) — already implemented in `unified-m1n1-win/src/aic.c:38-190`.
- On `T6041` (`Mac16,5`): base `0x502400000`, size `0x1CC000`, `event` at `+0x40000` (`0x502440000`), `extint` at `+0x10000`, stride `0x4A00`.
- Like AICv2, AICv3 has **no hardware per-CPU IRQ affinity register** (`AIC23_IRQ_CFG_TARGET` is a static die/event-group selector; writing a CPU ID drops IRQs). Per-CPU GICD_IROUTER affinity is emulated cleanly in software via `hv_win_vgic_deliver_aic_irq()` + fast IPIs.
- **ARM GICv3 SPI Limit (`<= 1019`):** M4 AICv3 IRQ numbers routinely reach `1500..2583`. `hv_win_msi.c` remaps high AIC3 IRQs & MSI-colliding IRQs (`[512..703]`) into deterministic guest SPIs `[704..767]`:
  - `T6041`: `XHC1` (`1651..1654`) -> `704..707`, `XHC2` (`1683..1686`) -> `708..711`, `ANS0` (`2583`) -> `712`, `COM0` (`1559`) -> `713`, `CAM0` (`646`) -> `715`, `PCIe0 MSI` (`2071..2102`) -> `512..543`.
  - **Missing remap to add:** `T6041` `GFX-ASC` I2A IRQ (`1503`) -> `714` (`HV_WIN_PLAT_AGX0_SPI`) or `718`; and `T8132` `UART0` (`1046`), `AINP` (`1047`), `USB_DRD*`, `ANS0` (`1004`–`1018`).

### 4.4 Deep-Dive: AGX3 (`G16G` / `G16S` / `G16X`) 42-Bit Unified GPU Architecture

- M2 (`G14G`) uses 39-bit GPU UAT, `USC Gen 2`, `DRM_ASAHI_GPU_HAL_LEGACY`, and V13.5 firmware initdata (592-byte `AGXW_PARAMS_GLOBAL_SIZE`, submit contract v3/v5).
- M4 (`G16G`/`G16S`/`G16X`) transitions to **AGX3** (shared architecturally with M3 `G15` and M5 `G17`):
  - **42-bit UAT** (`vm_start = 0x4000`, `vm_end = (1 << 42) - 0x8000`, 2048-entry root, 6 root index bits; `rtkit_private_vm_base = 0xfffffc0000000000` on `T6041`).
  - **`iop,ascwrap-v6`** firmware mailbox (`gfx-asc @ 0x28A600000`, `CPU_CONTROL 0x44`, `A2I_SEND0/1 0x8800/0x8808`, `I2A_RECV0/1 0x8830/0x8838`).
  - **USC Gen 3**, **`DRM_ASAHI_GPU_HAL_200`**, Dynamic Caching, Hardware Ray Tracing / Mesh Shaders, multi-command submission (`max_commands_per_submission = 64`), and **v6 submit private contract** (`agxw_submit_private_v6`, 32-byte header).
  - **Key discovery from our local audit:** `aurora-silicon/mesa` (`sources/mesa/src/asahi/`) **already has full `AGX_CHIP_G16G`, `AGX_CHIP_G16S`, and `AGX_CHIP_G16C` (`0x6041`) packing & compiler support** (`genxml/agx3_cmdstream.h`, `genxml/tests/test-agx3-packing.c`, `drm-shim/asahi_noop.c`), whereas **`Glass/drivers/AppleAgxWddm`** only wires `G14` (39-bit), `J516C` (`G15C` M3 Max), and `J813` (`G17G` M5 Air) — meaning bringing Borealis 3D to M4 is primarily a **KMD profile + initdata/boot adaptation** on top of an already-working 42-bit AGX3 WDDM engine!

---

## 5. Local `asiwin` Codebase Audit: What Already Exists vs. Remaining Gaps for M4

### 5.1 Subsystem-by-Subsystem Audit Matrix (`T6041` M4 Max · `T6040` M4 Pro · `T8132` M4)

| Layer / Component | Local File(s) Audited | `T6041` (M4 Max) | `T6040` (M4 Pro) | `T8132` (M4) | Exact Status & Verified Gaps |
| :--- | :--- | :---: | :---: | :---: | :--- |
| **Hardware Manifests** | `hardware/soc_profiles.json`, `hardware/t6041_mac16_5.{h,json}` | **100% Live IODT** (`830/830` regions) | Partial (referenced in `SiliconCamp/docs/t604x.md`, no JSON) | Partial (`soc_profiles.json` from `Mac16,3`) | **Gap:** Need live `t6040` and full `t8132` IODT/ADT JSONs (including USB/Display/Audio/Camera/ANE/Media windows for `T8132` & `T6040`). |
| **m1n1 Core (`aic`, `smp`, `nvme`, `pcie`, `sart`, `chickens`)** | `/Volumes/w11-dev/m1n1/unified-m1n1-win/src/{aic,smp,nvme,pcie,sart,chickens,soc}.c` | **Ready** | **Ready** | **Ready** | AICv3 dynamic ADT, `NVME_T8132`, `SARTv3`/`v4`, `APCIE_T8132`, SMP `>4`-core clusters, `features_m4`, `SMCR_EL2.EZT0` all present. |
| **m1n1 `cpufreq.c`** | `/Volumes/w11-dev/m1n1/unified-m1n1-win/src/cpufreq.c:72,112,188,411,533` | **GAP (Missing `case T6041:`)** | **Ready** (skips `0x440f8`) | **GAP (Missing `case T8132:`)** | **CRITICAL GAP #1:** `cpufreq.c` only switches on `case T6040:`; `T6041` and `T8132` print `Chip 0x6041/0x8132 is unsupported` and stay at boot P-state. Trivial 10-line fix (`T6041` shares `t6040_clusters`, `T8132` uses 2 clusters + skips `0x440f8`). |
| **m1n1 EL2 Windows HV (`hv.c`, `vgic`, `psci`, `msi`, `pcie`, `xhci`, `ans`, `cppc`, `sleep`, `tpm`, `aop`, `mtp`)** | `/Volumes/w11-dev/m1n1/unified-m1n1-win/src/hv/hv*.c` | **Ready** (42-bit vGIC, `HCR_EL2.TWI`, SME/MTE mask, CPPC v3, ANS, PCIe, XHCI, CAM SPI 715, SMC IRQ 999) | **Ready** (PCIe, XHCI, PSCI, CPPC v3 profiles present) | **Mostly Ready** (needs low-1GB USB DWC3 Stage-2 map check) | **Gap:** Verify `T8132` low-1GB DWC3 Stage-2 mapping (`0x02280000..0x1A280000`) and `T8132` AIC3 UART/AINP IRQ remaps (`>1019`) in `hv_win_msi.c`. |
| **m1n1 EL2 AGX Broker (`hv_win_agx.c`)** | `/Volumes/w11-dev/m1n1/unified-m1n1-win/src/hv/hv_win_agx.c:1242` | **GAP (`T8112`-only)** | **GAP (`T8112`-only)** | **GAP (`T8112`-only)** | **CRITICAL GAP #2a:** Line 1242 hard-returns `-1` if `chip_id != T8112` (G14G V13.5 initdata only). M4 needs AGX3 42-bit `ascwrap-v6` handoff (or direct KMD ownership as in `aurora-silicon/Glass`). |
| **ACPI Generator (`asi-acpigen`)** | `acpi/src/profiles.c` | `t6041-16c`, `t6041-14c` (12 stubs + TPM + EL2 sensor) | **GAP (No profile)** | `t8132-10c` (only 3 legacy stubs!) | **CRITICAL GAP #3:** (a) No `t6040-14c`/`t6040-12c` profile. (b) `t8132-10c` lacks `XHC1/AUD0/PEP0/SMC0/UCM0/CAM0/ATC/el2_sensor/media/ane` AND emits unremapped IRQs `1046`/`1047` (`>1019` GICv3 limit!). (c) `t6041` lacks `.media` (`MED0`) & `.ane` (`ANE0`) descriptors, has `AGX0.irq = 0` (needs GFX-ASC SPI remap), and keeps `AINP`/`ANS0` disabled until live M4 bring-up. |
| **EDK2 UEFI (`AsiWinPkg`)** | `firmware/AsiWinPkg/AsiWinPkg.{dsc,fdf}`, `firmware/build_uefi.sh`, `/Volumes/w11-dev/edk2/out/` | **Built** (`ASI_WIN_EFI-t6041-hvc.fd`, 3.00 MiB) + `asiwin-t6041-boot.bin` | **Target Added (`t6040`)** (`ASI_WIN_EFI-t6040-hvc.fd` build target) | **Built** (`ASI_WIN_EFI-t8132-hvc.fd`, 3.00 MiB) | Supports **`t8132`**, **`t6040`**, and **`t6041`** `.fd` builds via `firmware/build_uefi.sh --soc {t8132,t6040,t6041} --hvc DEBUG` in the isolated `m4` branch workflow (`/Volumes/w11-dev/w11-m4` on `m4`, `/Volumes/w11-dev/m1n1/m1n1-m4` on `m4-family`, `/Volumes/w11-dev/borealis-build/Glass-m4` on `asiwin-m4-g16`). |
| **Driver: `AppleAns` (NVMe)** | `drivers/apple-ans/` | **Ready** (`ACPI\APPL6041`, split-BAR, IOQ `0x1200`/`0x1208`, `SARTv3`) | **GAP** (missing `APPL6040` INF/profile) | **Ready** (`ACPI\APPL8132`, split-BAR, IOQ, `SARTv4`) | Host-tested for `T6041` & `T8132` (including 42-bit PA `0x10040000000`/`0x10050000000`). Add `T6040` alias to `T6041` profile. |
| **Driver: `AppleInput` (MTP)** | `drivers/apple-input/core/asi_dockchannel_mtp.h:25-27` | **Built** (`ACPI\APPL0004`), **1 header bug!** | Shares `APPL0004` | Legacy `APPL0001` in `profiles.c` (M4 laptops use MTP `APPL0004`!) | **HIGH GAP #4:** `asi_dockchannel_mtp.h:25-27` still defines `reg[0..2]` (`0x514B00/14/30000`) instead of live `Mac16,5` IODT `reg[1..3]` (`0x514B14/30/34000` used by `profiles.c:164-166`). Needs M4 `tpmtfw` extraction (`j616c`/`j614c`/`j604`/`j713`/`j715`). |
| **Driver: `ApplePower` (DVFS/SMC/UCM/ATC)** | `drivers/apple-power/core/apple_dvfs_pep.c` | **Ready** (3 clusters, `skip_misc_440f8=true`, dual-fan, SMC IRQ 999, `ATC0..2`) | **Ready** (`T6040` 14c profile + `skip_misc_440f8=true`) | **Ready** (`T8132` 10c profile + `skip_misc_440f8=true`) | Best M4 coverage of all local drivers — explicitly supports all three M4 SoCs (`T8132`, `T6040`, `T6041`). |
| **Driver: `AppleWlanBt`** | `drivers/apple-wlan-bt/` | **Ready** (`14e4:4434` / `14e4:5F72`, `T6041` BARs, `host-active-bcm4388c2-hostomel` staged) | Shares PCI IDs `14e4:4434`/`5F72` | Shares PCI IDs `14e4:4434`/`5F72` | Works via PCIe VID/DID across all `BCM4388` M4 Macs (verify Wi-Fi-before-BT init ordering per `Omarchy-M4-Native` finding). |
| **Driver: `AppleAudio`** | `drivers/apple-audio/` | **Ready** (`ACPI\APA06041`, 6× `SN012776` + `CS42L84`) | **GAP** (missing `APA06040`) | **Ready** (`ACPI\APA08132`) | Verify live `T6041` NCO clock programming & active-low amp GPIO reset lines on M4 hardware. |
| **Driver: `AppleCamera` (ISP)** | `drivers/apple-camera/` | **Ready** (`ACPI\APC06041`, `0x580000000`, 12MP Center Stage) | **GAP** (missing `APC06040`) | **Ready** (`ACPI\APC08132`, 12MP) | Needs per-machine M4 ISP setfile extraction from macOS 15+/26+. |
| **Driver: `AppleMedia` (AVD/AVE/AJP)** | `drivers/apple-media/` | **Core Ready** (`ACPI\APM06041`, dual engine + HW AV1) | **GAP** (missing `APM06040`) | **Core Ready** (`ACPI\APM08132`, HW AV1) | Needs `MED0` block added to `t6041`/`t8132` in `acpi/src/profiles.c`. |
| **Driver: `AppleAne` (NPU)** | `drivers/apple-ane/` | **Core Ready** (`ACPI\APN06041`, live IODT `H16` 38 TOPS, `ane-type=0x110`, `dart-id=35`) | **GAP** (missing `APN06040`) | **Core Ready** (`ACPI\APN08132`, `H16` 38 TOPS) | Needs `ANE0` block added to `t6041`/`t8132` in `acpi/src/profiles.c`. |
| **3D GPU: Borealis (`Glass/AppleAgxWddm` + `mesa`)** | `/Volumes/w11-dev/borealis-build/{Glass,sources/mesa}` | **Mesa Ready (`G16C`/`0x6041`)** · **Glass KMD GAP** | **Mesa Ready (`G16S`/`0x6040`)** · **Glass KMD GAP** | **Mesa Ready (`G16G`/`0x8132`)** · **Glass KMD GAP** | **CRITICAL GAP #2b:** `Glass/drivers/AppleAgxWddm` needs `AGXW_PROFILE_G16G`/`G16S`/`G16X` (42-bit UAT), G16 family/chip ID decode in `agxw_agx3_params.c`, G16 boot initdata in `agxw_agx3_boot.c`, and `APG28132`/`APG26040`/`APG26041` in `AppleAgxWddm.inx`. |
| **Native Display (`AppleDisplay` DCP)** | `/Volumes/w11-dev/borealis-build/Glass/drivers/AppleDisplay/` | **GAP** (v27.2 proven on `j516c` M3 Max; untested on M4 DCP) | **GAP** | **GAP** | Initial M4 bring-up uses GOP linear FB + EL2 shadow blitter (no DCP dependency); native 120 Hz ProMotion/VRR/HDR requires M4 DCP v26/v27.2 tracing & binding. |
| **Installer & Bring-Up Scripts** | `installer/Sources/AsiWinInstallerCore/HardwareInspector.swift`, `bringup/{m4_live_l2,asiwin_tether}.py`, `tools/boot_entry/setup_win11_boot_entry.py`, `tools/verify_m4_readiness.py` | Full parity (`m4_live_l2.py --soc t6041`, `asiwin_tether.py`, `pack_boot_bin.py`) | Full parity (`m4_live_l2.py --soc t6040`, `asiwin_tether.py`, `pack_boot_bin.py`) | Full parity (`m4_live_l2.py --soc t8132`, `asiwin_tether.py`, `pack_boot_bin.py`) | `m4_live_l2.py` supports `--soc auto|t8132|t6040|t6041`, live ADT chip-id auto-detection, `--adt-dump <path>` (binary ADT + `soc_profiles` summary), and `--enable-vgic-direct-icc` (`0x02000000`). `setup_win11_boot_entry.py` uses `md5 -q` + macOS 26+ real-VG safety checks. `verify_m4_readiness.py` gates all `w11-m4`/`m1n1-m4`/`Glass-m4` M4 invariants. |

### 5.2 Prioritized Pre-Boot Fix Checklist (Minimum Path to First Live M4 Boot)

To reach a first live **RAM-only Windows 11 ARM64 boot on `T6041` (`Mac16,5`)** (or `T8132`), close these gaps in strict order:

1. **P0 — `m1n1/src/cpufreq.c`:** Add `case T6041:` (fallthrough with `T6040`, skipping `0x440f8`) and `case T8132:` (2-cluster table, skipping `0x440f8`) so M4 boots at nominal P-state instead of printing unsupported chip.
2. **P0 — `drivers/apple-input/core/asi_dockchannel_mtp.h`:** Align `ASI_T6041_DC_MTP_{IRQ,CFG,DATA}_BASE` to live `Mac16,5` IODT `reg[1..3]` (`0x514B14000` / `0x514B30000` / `0x514B34000`, matching `acpi/src/profiles.c:164-166`).
3. **P0 — `T8132` ACPI SPI Remaps (if targeting base M4):** Remap `T8132` `UART0` (`1046`) and `AINP` (`1047`) into `[704..767]` in `profiles.c` + `hv_win_msi.c`, and confirm low-1GB DWC3 Stage-2 mapping (`0x02280000..0x1A280000`).
4. **P1 — Enable `T6041` Core Stubs Incrementally:** Once RAM-only UEFI (`--flags 0x0`) passes `AppleVgicSelfTestDxe` (`53/53 PASS`) and boots WinPE on GOP FB, flip `ANS0` and `AINP` `.enabled = 1` in `profiles.c` (with extracted `tpmtfw-j616c.bin`) and add `MED0`/`ANE0` opt-in AWFL blocks.
5. **P1 — `T6040` M4 Pro Parity + Runtime SKU Core Patching:** Add `t6040-14c`/`t6040-12c` to `profiles.c`, `AsiWinPkg.dsc`, `build_uefi.sh`, `asiwin_tether.py`, and `APPL6040`/`APG06040`/`APA06040`/`APC06040`/`APM06040`/`APN06040` INFs; patch MADT/PPTT CPU count dynamically from ADT in `AsiWinPkg` to support all binned M4 SKUs.
6. **P2 — Borealis 3D GPU (`G16G`/`G16S`/`G16X`) & Native DCP:** Add `AGXW_PROFILE_G16*` (42-bit UAT + v6 submit contract) to `Glass/drivers/AppleAgxWddm`, remap `T6041` GFX-ASC IRQ `1503` -> SPI `714`, pair with existing `aurora-silicon/mesa` `G16` Borealis UMDs (`AuroraD3D12.dll`, `AuroraD3D11`, `vulkan_asahi.dll`), and bring up M4 DCP v26/v27.2 in `AppleDisplay`.

---

## 6. Step-by-Step Live M4 Mac Bring-Up Guide

> [!CAUTION]
> **Hardware Safety Rules (Non-Negotiable):**
> 1. **Never** lower security on your primary macOS volume — always install `m1n1` onto a dedicated **isolated stub APFS volume** (`~2.5 GB`), keeping primary macOS at `Full Security`.
> 2. Keep a **full Time Machine backup**, **FileVault Recovery Key**, and a **second Mac + USB-C data cable** ready for **DFU Revive** (never Restore unless intentional).
> 3. **Port 0 protection:** Always connect the debug tether cable to the designated DFU/Debug USB-C port (Port 0, closest to MagSafe on MBP 14"/16" and MBA; center/DFU rear port on Mac mini/Studio). Never hand Port 0's `usb-drd0` to Windows during tethered brings (`skip_mask = 0x1`).
> 4. **RAM-only first:** Validate `m1n1` proxy -> `ASI_WIN_EFI` -> `AppleVgicSelfTestDxe` -> WinPE in RAM **before** creating any `WIN11` GPT partition or enabling `ANS0` NVMe write paths.

### Step 1: Prepare an Isolated `m1n1` Stub Volume in macOS & `1TR`

1. In macOS **Disk Utility** (or via `asahi-installer` stub-only mode when M4 stub support is selected), create a minimal secondary APFS boot stub volume (e.g., `m1n1-stub`, `2.5 GB`) containing an isolated macOS stub + `System/Library/CoreServices` so `kmutil` binds only to that stub volume.
2. Build fresh `AsahiLinux/m1n1` (`v1.9.9+` or `unified-m1n1-win`) raw stage-1 binary (`build/m1n1.bin`, entry offset `0x800` = `2048`):
   ```bash
   source tools/env.sh
   make -C /Volumes/w11-dev/m1n1/unified-m1n1-win -j"$(sysctl -n hw.ncpu)"
   ```
   Copy `build/m1n1.bin` to the stub volume (e.g., `/Volumes/m1n1-stub/m1n1.bin`).
3. Shut down the M4 Mac completely, then **press and hold the Power button** until *"Loading startup options..."* appears -> select **Options** -> enter **1TR (One True Recovery)** -> open **Terminal**.
4. Configure the custom boot object **exclusively on the stub volume** (leaving `Macintosh HD` untouched):
   ```bash
   # Inside 1TR Terminal (replace /Volumes/m1n1-stub with your stub mount):
   kmutil configure-boot \
     -v /Volumes/m1n1-stub \
     -c /Volumes/m1n1-stub/m1n1.bin \
     --raw \
     --entry-point 2048 \
     --lowest-virtual-address 0
   ```
   Enter the admin credentials when prompted (`kmutil` updates the LocalPolicy for `m1n1-stub` only; **do NOT modify `Macintosh HD`**).
5. Reboot, hold Power to open Startup Picker, select `m1n1-stub` -> the M4 Mac boots `m1n1` cleanly at **EL2** (raw mode, outside SPTM/GL2) and exposes its USB-C CDC proxy on Port 0 (`/dev/cu.usbmodem*`).

> [!NOTE]
> **SPTM / macOS 15 Sequoia & macOS 26 Tahoe Caveat:** Raw `kmutil configure-boot --raw` drops directly into EL2 without SPTM, which is exactly what `unified-m1n1-win` and `aura` need for bare-metal Windows/Linux. SPTM/GL2 complexity only arises if you boot XNU/macOS *under* the `m1n1` hypervisor for reverse-engineering (in which case enable `P_HV_SPTM_SET_MODE` with `SPTM_EMULATION` or `SPTM_NESTED_VIRT`).

### Step 2: Build the M4 Firmware Stack on the Host (`T6041` / `T8132`)

```bash
source tools/env.sh

# 1. Verify EL2 hypervisor host unit tests & rebuild unified-m1n1-win
make -C hypervisor/tests test
make -C /Volumes/w11-dev/m1n1/unified-m1n1-win -j"$(sysctl -n hw.ncpu)"

# 2. Emit & validate ACPI tables (check all profiles + iasl disassembly)
make -C acpi emit test
cp acpi/build/out/t6041-16c/DSDT.asl firmware/AsiWinPkg/AcpiTables/DsdtT6041.asl
cp acpi/build/out/t8132-10c/DSDT.asl firmware/AsiWinPkg/AcpiTables/DsdtT8132.asl

# 3. Build EDK2 UEFI firmware for M4 Max (T6041) or M4 Base (T8132)
firmware/build_uefi.sh --soc t6041 --hvc DEBUG
# (or for base M4: firmware/build_uefi.sh --soc t8132 --hvc DEBUG)

# 4. Pack & verify standalone ASIBOOT0 image (for later cable-free boot)
.venv/bin/python hypervisor/pack_boot_bin.py \
  --m1n1 /Volumes/w11-dev/m1n1/unified-m1n1-win/build/m1n1.bin \
  --uefi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t6041-hvc.fd \
  --soc t6041 \
  --output /Volumes/w11-dev/images/asiwin-t6041-boot.bin
.venv/bin/python hypervisor/pack_boot_bin.py \
  --verify /Volumes/w11-dev/images/asiwin-t6041-boot.bin

# 5. Run host preflight verification (strictly read-only check of artifacts & manifest)
.venv/bin/python bringup/asiwin_tether.py preflight --soc t6041
```

### Step 3: Tethered USB-C `m1n1` Chainload & Live M4 Hardware Telemetry

1. Connect the host Mac to **Port 0** of the M4 Mac booted into `m1n1-stub`. Verify the USB CDC ACM device appears (`/dev/cu.usbmodem*1`).
2. Chainload the latest `unified-m1n1-win/build/m1n1.macho` into M4 RAM via `m1n1`'s `proxyclient/tools/chainload.py` (or `asiwin_tether.py`).
3. Verify critical M4 telemetry in the `m1n1` console log **before** starting UEFI:
   - `Chip ID`: `0x6041` (`T6041`) / `0x6040` (`T6040`) / `0x8132` (`T8132`).
   - `AIC: Version 3 @ 0x502400000` (T6041) or `0x381180000` (T8132), valid `nr_irq`/`max_irq`/`extintrcfg_stride`.
   - `DRAM base = 0x10000000000` (42-bit PA confirmed), `vaddr_bits = 42`.
   - `CPU`: `M4 Max Brava` / `M4 Pro Brava Chop` / `M4 Donan`, all secondary cores (`16`/`14`/`12`/`10`/`8`) started via `smp_start_secondaries()`.
   - `HV WIN`: confirms **`cyc_ovrd_safe=0`** (`HCR_EL2.TWI` active -> safe `WFE` emulation) and **`HV WIN TSO: skipped`** (no `ACTLR_EL12` fault).
   - Capture and save the live binary ADT (`/Volumes/w11-dev/cache/<model>_adt_live.bin`) for exact per-board register verification (especially required on `T6040` and `T8132`).

### Step 4: Progressive RAM-Only UEFI & Windows 11 WinPE Boot

Follow the same zero-risk staged flag ramp proven on `Mac14,2` (`T8112`):

1. **Stage L1 — UEFI + `AppleVgicSelfTestDxe` (`--flags 0x0`, RAM-only):**
   - Boot `ASI_WIN_EFI-t6041-hvc.fd` (or `t8132`) with `--flags 0x0` (vGICv3 @ `0x5000000000`/`0x5100000000`, PSCI SMC, GOP linear framebuffer, RAM stubs for ECAM/UART0/MSI).
   - Confirm **`AppleVgicSelfTestDxe: 53/53 PASS`** over vUART (`hv_win_vuart`).
2. **Stage L2 — WinPE RAM Disk (`winram-l4-signed.img`, `--flags 0x0`):**
   - Load `winram-l4-signed.img` (with `BCD testsigning=ON`, `AsiWinTestCert.cer`, WDK-signed ARM64 drivers).
   - Confirm Windows 11 ARM64 reaches the Setup GUI on the internal display (via GOP FB + EL2 shadow blitter), all 16/14/10 cores online under `HCR_EL2.TWI` WFE emulation, zero `BugCheck 0xA` on idle, and stable 60+ second soak.
3. **Stage L3 — Incremental Hardware Handoff (`--flags` bitmask):**
   - **Bit 0 (`0x1` PCIe0 + `dart-apcie0`):** Verify `PCI0` ECAM `0x1CB0000000`, `BCM4388` (`14e4:4434`/`5F72`), and `GL9755` (`17a0:9755`) enumerate in Device Manager with MSI vectors `2071..2102 -> SPI 512..543`.
   - **Bit 1 (`0x2` USB-C Port 1 `XHC1`):** Plug a USB keyboard/mouse/SSD into **Port 1** (`usb-drd1 @ 0x38A280000`, `AIC3 1651..1654 -> SPI 704..707`; Port 0 stays protected for `m1n1` proxy).
   - **Bit 2 (`0x4` Internal ANS2 NVMe `ANS0`):** Verify `hv_win_ans_init` (`BOOT_STATUS=0xDE71CE55`, SARTv3/v4 allow covering full 42-bit DRAM) and read-only `diskpart -> list disk` via `AppleAns.sys` (`ACPI\APPL6041` / `APPL8132`).
   - **Bit 3 (`0x8` DockChannel MTP `AINP` + SMC):** After extracting the target board's `tpmtfw-<board>.bin` from macOS and fixing `asi_dockchannel_mtp.h` `reg[1..3]`, verify built-in keyboard + trackpad (`ACPI\APPL0004`, IRQ `776`).
   - **Opt-in Gates (`TPM 0x20`, `Audio`, `Power/CPPC v3`, `Camera`, `Media`, `ANE`):** Enable one flag at a time, verifying zero SErrors (especially `skip_misc_440f8=true` on DVFS/PEP!).

### Step 5: Permanent Dual-Boot Windows 11 ARM64 Installation

1. In macOS **Disk Utility** -> **View → Show All Devices** -> select the physical root `APPLE SSD` -> **Partition** -> add a **physical GPT partition** (NOT an APFS volume!) named `WIN11` (`ExFAT`, `50 GB`+).
2. Boot `winram-l4-signed.img` with `--flags 0xF` (PCIe + USB Port 1 + ANS2 NVMe + MTP Input).
3. Press `Shift+F10`, run `diskpart` -> format `WIN11` as `NTFS` and install Windows 11 Pro ARM64 (24H2/25H2 ISO on USB Port 1) to `WIN11` while creating a dedicated Windows ESP or reusing the stub ESP's `\EFI\Microsoft\Boot\bootmgfw.efi`.
4. Stage per-machine macOS vendor firmware onto Windows (via `aurora-installer` + `tools/stage-aurora-vendorfw.ps1`, or a generalized `m4_extract_and_stage.py`):
   - **Broadcom `BCM4388` Wi-Fi 6E & Bluetooth:** board-specific `.trx`/`.clmb`/`.txcap`/`.txt` (e.g., `host-active-bcm4388c2-hostomel` on `Mac16,5`, 113 files) -> `C:\NTASI\wireless\manifest.json`.
   - **MTP Trackpad/Keyboard:** board-specific `tpmtfw-<board>.bin`.
   - **FaceTime 12MP ISP & AOP ALS:** board-specific ISP setfile + `aop-als-cal.bin` -> `C:\Windows\System32\drivers\aurora-firmware\`.
5. Enable Test Signing (`bcdedit /set testsigning on`), trust `AsiWinTestCert.cer` in `LocalMachine\Root` and `LocalMachine\TrustedPublisher`, and install all WDK-signed ARM64 driver packages from `/Volumes/w11-dev/drivers-build/wdk-signed/` via `pnputil /add-driver *.inf /install`.
6. For cable-free standalone boot, configure `m1n1-stub` with the packed `asiwin-t6041-boot.bin` (`ASIBOOT0` bundle: `m1n1.bin` + `ASI_WIN_EFI-t6041-hvc.fd`), preserving `Macintosh HD` at `Full Security`.

### Step 6: Borealis AGX3 (`G16G` / `G16S` / `G16X`) 3D GPU Deployment Path

Until `Glass/drivers/AppleAgxWddm` adds explicit G16 profiles, M4 boots on the **GOP linear framebuffer + EL2 shadow blitter** (Microsoft Basic Display / `AppleAgx.sys` display-only baseline). To graduate to hardware-accelerated **D3D12 (ARM64X) / D3D11 / Vulkan 1.4 / DWM**:

1. **EL2 / ACPI Prep:**
   - Map `T6041` `sgx @ 0x288000000` (`0x3758000`) and `gfx-asc @ 0x28A600000` (`0x88000`), and remap `gfx-asc` I2A IRQ `1503` -> guest SPI `714` (`HV_WIN_PLAT_AGX0_SPI`) in `hv_win_msi.c` + `acpi/src/profiles.c`.
   - Expose guarded `ps_gfx` PMGR access (matching `hv_win_agx.c`'s PMGR1 guard — never exposing raw `PMGR0`/`PMGR1` wholesale).
2. **`Glass/drivers/AppleAgxWddm` G16 Adaptation (42-bit AGX3 v6 engine):**
   - Add `AGXW_PROFILE_G16G` (`0x8132`), `AGXW_PROFILE_G16S` (`0x6040`), and `AGXW_PROFILE_G16X` (`0x6041`) to `core/agxw_profile.{h,c}` using the verified 42-bit UAT layout (`[0x4000, (1<<42)-0x8000)` + 32 MiB-aligned KMD driver range, modeled directly on `AGXW_PROFILE_J516C` & `AGXW_PROFILE_J813`).
   - Add G16 `ID_VERSION` family/variant decoding to `core/agxw_agx3_params.c` (`gpu_generation = 16`, `usc_generation = 3`, `gpu_hal_generation = DRM_ASAHI_GPU_HAL_200`, `1×10` / `2×10` / `4×10` clusters, `max_commands_per_submission = 64`).
   - Adapt `core/agxw_agx3_boot.c` (`iop,ascwrap-v6`, RTKit v11/v12) for the target M4 macOS 15+/26+ GPU firmware ABI, and bind `ACPI\APG28132` / `APG26040` / `APG26041` in `AppleAgxWddm.inx`.
   - Run Glass's host test gate (`drivers/AppleAgxWddm/tests/run-host-tests.sh` + `python3 tests/check-kernel-safety.py`) and cross-build via `drivers/AppleAgxWddm/build-macos.sh` with WDK `10.0.26100.6584`.
3. **Borealis Mesa UMD Deployment (`aurora-silicon/mesa`, `unified-windows`):**
   - Build `AuroraD3D12.dll` (ARM64X), `AuroraD3D11`, and `vulkan_asahi.dll` from `/Volumes/w11-dev/borealis-build/sources/mesa` — **`G16G`, `G16S`, and `G16C`/`G16X` AGX3 command-stream packing and shader compilation are ALREADY implemented in `src/asahi/genxml/agx3_cmdstream.h` and verified by `test-agx3-packing.c`**!
   - Stage the UMDs + `asahi_d3dkmt_icd.json` alongside `AppleAgxWddm.sys` and install via `pnputil`.
4. **Native Display (`AppleDisplay` DCP v26/v27.2):**
   - Trace M4 `dcp@2E00000` (and `dcpext0..3` for HDMI/TB5 displays) under macOS 15+/26+ to align swap-submit record sizes and timing tables with `Glass/drivers/AppleDisplay/AppleDisplayDirectSessionCore.c` (`v27.2` already proven at 120 Hz ProMotion HDR on M3 Max `j516c`).

---

## 7. OpenBootProject/OpenBoot Technical Comparison & Adopted Lessons

> [!IMPORTANT]
> **Honest SPDX License Boundary (`BSD-2-Clause-Patent` vs Clean-Room EL2/Tooling — Zero GPL Copying):**
> - **OpenBootProject/OpenBoot** explores Apple Silicon bare-metal UEFI / OS boot patterns under **`BSD-2-Clause-Patent`** (compatible with EDK2/TianoCore UEFI modules).
> - **`asiwin` (`w11-m4`)** maintains strict clean-room license separation: EDK2 UEFI modules (`firmware/AsiWinPkg/`) and Windows drivers (`drivers/`) use permissive **BSD-2-Clause-Patent / MIT** licenses; EL2 hypervisor additions in `m1n1` follow `m1n1`'s existing **`GPL-2.0-or-later OR MIT`** dual license; host Python tooling (`bringup/`, `hypervisor/`, `tools/`) is clean-room **MIT**. **Zero GPL code from external projects is ever copied into `AsiWinPkg`, `drivers/`, or `tools/`.**

### 7.1 Architectural Comparison (`OpenBoot` vs `asiwin`)

| Dimension | OpenBootProject/OpenBoot | `asiwin` (`w11-m4` + `m1n1-m4` + `Glass-m4`) | Adopted Lesson / Engineering Decision |
| :--- | :--- | :--- | :--- |
| **Privilege Level & Interrupt Model** | Direct EL1/UEFI patterns where possible; relies on hardware platform abstractions and UEFI DXE services | **EL2 Hypervisor (`m1n1` `hv_win`)** with Stage-2 `VMID=1`, 42-bit vGICv3 (`0x5000000000`/`0x5100000000`), PSCI SMC/HVC, `HCR_EL2.TWI` `WFE` emulation, and `hv_win_msi` AIC3->SPI remapping | EL2 Stage-2 isolation remains mandatory on M4 for Windows 11 because AICv3 IRQs (`>1019`) exceed GICv3 SPI limits and locked `CYC_OVRD` zeroes `x0..x18` on untrapped `WFI`; opt-in `--enable-vgic-direct-icc` (`0x02000000`) allows controlled ICC direct-access experimentation. |
| **1TR RecoveryOS Tooling (Issue #3)** | Documented that macOS 26+ (Tahoe) / 27+ 1TR strips `sha256`, `shasum`, `readlink`, `diff`, `cmp`, and GNU utilities | `tools/boot_entry/setup_win11_boot_entry.py` previously called `shasum -a 256 ... \| awk` inside `step2.sh` | **Adopted:** Replaced all `sha256`/`shasum`/`readlink`/`diff`/`cmp`/`awk` usage in generated 1TR scripts with **`md5 -q`** and pure POSIX `/bin/sh` builtins (`verify_m4_readiness.py` Check 5 enforces zero regressions). |
| **macOS 26+ Stub Boot Policy** | Observed that hollow APFS stubs (`SystemVersion.plist` + cloned `arm64eBaseSystem.dmg`) panic `bsd_init: rootvp not authenticated` on macOS 26+ | `setup_win11_boot_entry.py` previously allowed hollow APFS stub creation unconditionally | **Adopted:** Added explicit macOS `>= 26` version detection that warns in `--dry-run` and **refuses hollow APFS stub creation** on `--apply`, documenting the verified **real minimal 2nd macOS volume group** workflow (`Install macOS` -> paired 1TR -> `bputil -nc` + `kmutil configure-boot --raw`). |
| **iBoot Memory Carveouts** | Highlighted `/chosen/carveout-memory-map` overlaps if loaders only inspect `ba.phys_base` / `ba.mem_size` | `m4_live_l2.py` + `hv_win` dynamic 42-bit DRAM layout | **Adopted:** Explicitly audit `/chosen/carveout-memory-map` in live ADT dumps (`m4_live_l2.py --adt-dump`) and keep `guest_ram_base` / `ceiling_pa` disjoint from all iBoot/IOP/VRAM/PRAM carveouts. |

---

## 8. M4 Real-Silicon Failure-Mode Checklist

Every item below has caused an immediate boot hang, SError, BugCheck, or 1TR failure on real Apple Silicon hardware and is gated by `tools/verify_m4_readiness.py`:

| # | Failure Mode | Root Cause on M4 Silicon | Required Mitigation / Verification |
| :-: | :--- | :--- | :--- |
| 1 | **`S2PIE=0` (`VTCR_EL2` + `DFSC=0x10`)** | ARMv9.2 M4 cores support Stage-2 Permission Indirection (`FEAT_S2PIE`); stale/enabled `S2PIE` bits in `VTCR_EL2` trigger `DFSC=0x10` synchronous external/permission faults in Stage-2 | Clear `S2PIE` in `m1n1-m4/src/hv/hv_vm.c` (`VTCR_EL2`) and log `DFSC=0x10` explicitly on Stage-2 data aborts. |
| 2 | **`/chosen/carveout-memory-map`** | iBoot reserves firmware/IOP/DCP/SPTM carveouts inside the 42-bit `0x100_0000_0000` DRAM range; mapping them as guest Normal RAM causes SErrors or TZ faults | Inspect `/chosen/carveout-memory-map` via `m4_live_l2.py --adt-dump <path>` and keep `guest_ram_base..ceiling_pa` strictly outside all carveout ranges. |
| 3 | **AIC3 IRQ `< 1020`** | ARM GICv3 architectural SPI ceiling is `1019` (`INTID < 1020`), while M4 AICv3 IRQs reach `2583` (and `[512..703]` collide with PCIe MSIs) | Every ACPI IRQ in `DsdtT8132.asl`, `DsdtT6040.asl`, `DsdtT6041.asl`, and `acpi/src/profiles.c` must be `< 1020` (remapped via `hv_win_msi` into `[704..767]`). |
| 4 | **`0x440F8` SError** | Writing `cluster->base + 0x440F8` (legacy M1/M2 DVFS misc register) raises an immediate asynchronous SError on `T8132` / `T6040` / `T6041` | `m1n1-m4/src/cpufreq.c` (`case T8132:`/`T6040:`/`T6041:`) and `drivers/apple-power/core/apple_dvfs_pep.c` (`.skip_misc_440f8 = true`) must skip `0x440F8`. |
| 5 | **ACE3 SPMI & Port 0 Tether** | M4 replaces I2C `CD3217` with SPMI `ACE3` (`usbc,sn201202x,spmi`, `hpm0@C/1@A/2@C/5@8` on `Mac16,5`); handing Port 0 (`usb-drd0`/`atc-phy0`) to Windows kills the live USB-C `m1n1` proxy | Keep `skip_mask = 1u` in `hv_win_xhci.c`, protect `0x382000000..0x384000000` in `hv_win.h`, and gate `UCM0` behind `HV_WIN_FLAG_POWER` (`0x80`). |
| 6 | **IOP Audio (`AUD0`)** | M4 uses `iop-audio-controller` (`admac-base-ns` + `admac-leap-ns` + 6× `SN012776` + `CS42L84` on `Mac16,5`) with SoC-specific NCO clocks and active-low amp resets | Present `ACPI\APA08132`/`APA06040`/`APA06041` (`APPL0005` `_CID`) with remapped IRQs `< 1020` and Q31 speaker excursion protection. |
| 7 | **`BCM4388` Wi-Fi / BT** | `BCM4388` `s=C2` (`14e4:4434`/`5F72`, `module-instance=hostomel` on `Mac16,5`) advertises legacy `bcm4387` in IODT and requires WLAN firmware initialization before BT HCI | `AppleWlanBt.inf` / `AppleBt.inf` bind `DEV_4434` & `DEV_5F72`, and `m4_extract_and_stage` stages board-specific `.trx`/`.clmb`/`.txcap`/`.txt` blobs. |
| 8 | **`NSID=1` (`ANS2` Split-BAR NVMe)** | M4 uses `NVME_T8132` split-BAR (`NVMe` + `NVMMU` + `ASC` + `SARTv3`/`v4`) + IOQ regs `0x1200`/`0x1208` and exposes 3 NVMe namespaces (`NSID 1..3` on `Mac16,5`) | `AppleAns.sys` (`ACPI\APPL8132`/`APPL6040`/`APPL6041`) enforces 16 KiB PA-aligned queues, strict `NSID=1` user-data targeting, and 42-bit DMA (`SARTv3`/`v4`). |
| 9 | **macOS 26+ 1TR Safety** | macOS 26+ (Tahoe/27+) 1TR omits `sha256`/`shasum`/`readlink`/`diff`/`cmp` and panics `bsd_init: rootvp not authenticated` on hollow APFS stubs | `setup_win11_boot_entry.py` emits **`md5 -q`** + pure POSIX sh builtins only, and refuses hollow stub creation on macOS `>= 26` (require a real minimal 2nd macOS VG). |

---

## 9. Quick Reference: Upstream Clone Commands

```bash
# 1. Asahi Linux core M4 bring-up stack
git clone https://github.com/AsahiLinux/m1n1.git
git clone https://github.com/AsahiLinux/linux.git        # branches: asahi, asahi-wip
git clone https://github.com/AsahiLinux/u-boot.git       # branch: asahi

# 2. Aurora Silicon Windows-on-Apple-Silicon stack (exact matching unified-windows branches)
git clone -b unified-windows https://github.com/aurora-silicon/Glass.git
git clone -b unified-windows https://github.com/aurora-silicon/aura.git
git clone -b unified-windows https://github.com/aurora-silicon/mu.git
git clone -b unified-windows https://github.com/aurora-silicon/mesa.git
git clone -b main            https://github.com/aurora-silicon/aurora-installer.git

# 3. Gravity Linux M4 Mac mini GPU/DCP alpha reference
git clone -b gravity-m4 https://github.com/GravityLinux/linux.git gravity-linux
git clone https://github.com/GravityLinux/bootloader.git          gravity-bootloader

# 4. Community M4 UEFI & Windows bring-up references
git clone https://github.com/0xFlan/SiliconCamp.git
git clone https://github.com/NT-for-ASi/m1n1_windows.git
git clone https://github.com/NT-for-ASi/apple_silicon_platforms_mu.git
```
