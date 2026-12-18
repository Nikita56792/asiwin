# Apple M4 Family (`T8132` M4 · `T6040` M4 Pro · `T6041` M4 Max) — Upstream Repositories, Architecture Delta, Codebase Audit & Bare-Metal Windows 11 ARM64 Bring-Up Guide

> **Engineering Honesty & Verification Contract (Updated 2026-12-16, `HEAD f107c09`)**
> - **Upstream ecosystem status** was verified via live research across Asahi Linux, Aurora Silicon (`Glass` / `aura` / `mu` / `mesa`), Gravity Linux, SiliconCamp, NT-for-ASi, WatariBoot, and Linux 7.3/7.4 kernel submissions (through late 2026).
> - **Local `asiwin` status** was audited directly against `acpi/src/profiles.c`, `hardware/soc_profiles.json`, `hardware/t6041_mac16_5.{h,json}`, `specs/hardware_contracts.json`, `specs/platform_abi.json`, `drivers/*`, `firmware/AsiWinPkg/*`, `hypervisor/el2_security/*`, `installer/Sources/AsiWinInstallerCore/*`, `bringup/{asiwin_tether,m4_live_l2}.py`, and exported out-of-tree patches (`patches/m1n1/asiwin-el2-hypervisor.patch`, `patches/glass/asiwin-m4-g16.patch`, `patches/mesa/asiwin-m4-g16-va-layout.patch`). Out-of-tree build directories use `$W11_DEV` notation (configured via `tools/env.sh`).
> - **Strict silicon boundary:** Live bare-metal Windows 11 ARM64 proof in `asiwin` now exists on **both Apple M4 (`T8132`, `Mac16,13` MacBook Air 15") AND Apple M2 (`T8112`, `Mac14,2` MacBook Air 13")**. On **M4 (`T8132`)**, live bare-metal execution is verified end-to-end through **Wave 11** (3D GPU `AppleAgxWddm 0.1.895.14` + 8-DLL Mesa Vulkan 1.4 / D3D11 / D3D12 + Direct DCP, NPU `AppleAne 2.0.7.2`, ISP Camera `AppleIsp 1.0.0.22`, AOP Mic & 6-speaker audio `AppleAudio 1.0.0.33`, CPPC v3 & PMU power-off `ApplePower 1.0.0.27`, split-BAR ANS2 NVMe `AppleAns 1.0.0.13`), **Wave 12** (EL2 ANS2 LBA-firewall with compacted virtual GPT, 64 MiB `ASIWIN_EL2_VAULT`, persistent fTPM 2.0, UEFI Secure Boot & Authenticated NVRAM), **Wave 13** (`FEAT_NV2` nested virtualization live boot), and **Quiet `RELEASE` UEFI** (`14.5 s` cold boot, `PNP_ERRORS=0`). By contrast, **M4 Pro (`T6040`) and M4 Max (`T6041`, live `Mac16,5` IODT 830/830 regs)** remain **staged / unbooted** on physical silicon.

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
| **Local `asiwin` stack (`HEAD f107c09`)** | **LIVE-VERIFIED on `Mac16,13` (MBA 15")**: Quiet `RELEASE` UEFI (`14.5 s` cold boot, `PNP_ERRORS=0`), Wave 11 (3D GPU `AppleAgxWddm 0.1.895.14` + 8 Mesa UMDs + Direct DCP, NPU `2.0.7.2`, ISP Camera `1.0.0.22`, AOP Mic `1.0.0.33`, CPPC v3 & PMU power-off `1.0.0.27`, ANS2 `1.0.0.13`), Wave 12 (EL2 ANS2 LBA-firewall, Vault, fTPM, Secure Boot), Wave 13 (`FEAT_NV2` live boot) | **Staged / unbooted**: `m1n1` XHCI/PCIe/PSCI/CPPC + `DsdtT6040.{asl,inf}` + `AsiWinPkg` target + all 10 WDK driver INFs (`APPL6040`/`APA06040`/etc.) + Glass `APG26040` | **Staged / unbooted**: live `Mac16,5` IODT (`830/830` regs), full 12-stub ACPI (`t6041-16c`/`14c`), `ASI_WIN_EFI-t6041-hvc.fd`, `asiwin-t6041-boot.bin`, all 10 WDK drivers + Glass `APG26041` | `T8132` M4 is production-class live-verified end-to-end; `T6040` and `T6041` share the same M4 EL2/UEFI/driver codebase and await physical silicon bring-up. |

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
| **aurora-silicon/Glass** *(+ `patches/glass/asiwin-m4-g16.patch`)* | https://github.com/aurora-silicon/Glass | `unified-windows` *(upstream)* · `asiwin-m4-g16` *(local patch)* | Aurora Silicon / AsiWin | Open-source MIT Windows 11 ARM64 driver stack (`AicHal`, **Borealis** `AppleAgxWddm` + Direct DCP `AppleDisplay`, `AppleAne`, `AppleIsp`, etc.). Upstream targets M3 Max (`T6031`), M5 (`T8142`), and M6 (`T8152`). **AsiWin's `patches/glass/asiwin-m4-g16.patch` extends Glass to M4 (`T8132` live-verified: `AppleAgxWddm 0.1.895.14` Pure-UMA 42-bit `G16G` + Direct DCP 10-bit Display P3 + native panel backlight, `AppleAne 2.0.7.2` H16 NPU, `AppleIsp 1.0.0.22` 12MP ISP17 Camera)** and stages `APG26040`/`APG26041` for M4 Pro/Max. |
| **aurora-silicon/aura** | https://github.com/aurora-silicon/aura | `unified-windows` *(Win)* · `main` *(Linux)* | Aurora Silicon | `m1n1`-derived EL2 hypervisor with `FEAT_NV2` + emulated GICv3/GICv2m (Hyper-V/WSL2 verified on `T6031` & `T8142`), SPTM handling, and USB proxy. |
| **aurora-silicon/mu** | https://github.com/aurora-silicon/mu | `unified-windows` | Aurora Silicon | Project Mu UEFI + per-Mac ACPI/CSRT/MADT/SMBIOS publication for Glass targets. |
| **aurora-silicon/mesa** *(+ `patches/mesa/asiwin-m4-g16-va-layout.patch`)* | https://github.com/aurora-silicon/mesa | `unified-windows` *(upstream)* · `asiwin-m4-g16-latest` *(local patch)* | Aurora Silicon / AsiWin | **Borealis UMDs** (8 DLLs on M4: `AuroraD3D11*.dll` ARM64X/ARM64/EC, `AuroraD3D12*.dll` ARM64X/ARM64/EC, `vulkan_asahi.dll` & `vulkan_asahi_ec.dll` Honeykrisp Vulkan 1.4 ICD). **Live-verified on M4 `T8132` (`G16G`)** with `patches/mesa/asiwin-m4-g16-va-layout.patch`; also carries AGX3 command-stream packing for `G16S` (`0x6040`) and `G16C`/`G16X` (`0x6041`). |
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
  - `T8132` (live-verified on `Mac16,13`): platform SPIs `AGX0=714`, `CAM0=715`, `GED0=716`, `VUART0=717`, `MED0=719..721`, `ANE0=722`, plus remapped `XHC0`/`XHC1`, `ANS0`, `AINP`, and PCIe MSI vectors — all checked by `tools/verify_specs.py` Checks 13 & 16.
  - `T6041` (staged from live `Mac16,5` IODT): `XHC1` (`1651..1654`) -> `704..707`, `XHC2` (`1683..1686`) -> `708..711`, `ANS0` (`2583`) -> `712`, `COM0` (`1559`) -> `713`, `CAM0` (`646`) -> `715`, `PCIe0 MSI` (`2071..2102`) -> `512..543`; `GFX-ASC` I2A IRQ (`1503`) remaps to SPI `714` (`HV_WIN_PLAT_AGX0_SPI`) when bringing up `T6041` WDDM 3D.

### 4.4 Deep-Dive: AGX3 (`G16G` / `G16S` / `G16X`) 42-Bit Unified GPU Architecture

- M2 (`G14G`) uses 39-bit GPU UAT, `USC Gen 2`, `DRM_ASAHI_GPU_HAL_LEGACY`, and V13.5 firmware initdata (592-byte `AGXW_PARAMS_GLOBAL_SIZE`, submit contract v3/v5).
- M4 (`G16G`/`G16S`/`G16X`) transitions to **AGX3** (shared architecturally with M3 `G15` and M5 `G17`):
  - **42-bit UAT** (`vm_start = 0x4000`, `vm_end = (1 << 42) - 0x8000`, 2048-entry root, 6 root index bits; `rtkit_private_vm_base = 0xfffffc0000000000` on `T6041`).
  - **`iop,ascwrap-v6`** firmware mailbox (`gfx-asc @ 0x28A600000`, `CPU_CONTROL 0x44`, `A2I_SEND0/1 0x8800/0x8808`, `I2A_RECV0/1 0x8830/0x8838`).
  - **USC Gen 3**, **`DRM_ASAHI_GPU_HAL_200`**, Dynamic Caching, Hardware Ray Tracing / Mesh Shaders, multi-command submission (`max_commands_per_submission = 64`), and **v6 submit private contract** (`agxw_submit_private_v6`, 32-byte header).
  - **Wave 11 M4 `T8132` Live-Verified Result (`patches/glass/asiwin-m4-g16.patch` + `patches/mesa/asiwin-m4-g16-va-layout.patch`):** AsiWin completed the full 42-bit AGX3 KMD profile (`AGXW_PROFILE_G16G` / `ACPI\APG28132`, Pure-UMA aperture/VRAM accounting, Direct DCP 10-bit Display P3 + native panel backlight) in `AppleAgxWddm 0.1.895.14` (`0.1.895.13` in exported patch) and paired it with all 8 ARM64/ARM64EC/ARM64X Mesa Borealis UMDs (`AuroraD3D11*.dll`, `AuroraD3D12*.dll`, `vulkan_asahi*.dll`), delivering live hardware-accelerated 3D gaming, DWM composition, and Vulkan 1.4 / D3D11 / D3D12 on physical `Mac16,13` M4 hardware. `APG26040` (`G16S`) and `APG26041` (`G16X`) are staged in `AppleAgxWddm.inx` awaiting physical `T6040`/`T6041` silicon bring-up.

---

## 5. Local `asiwin` Codebase Audit (`HEAD f107c09`): Live `T8132` Status vs. Remaining `T6040`/`T6041` Gaps

### 5.1 Subsystem-by-Subsystem Audit Matrix (`T8132` M4 · `T6040` M4 Pro · `T6041` M4 Max)

| Layer / Component | Repo / Patch Path (`$W11_DEV` for external builds) | `T8132` (M4) | `T6040` (M4 Pro) | `T6041` (M4 Max) | Exact Status & Remaining Gaps |
| :--- | :--- | :---: | :---: | :---: | :--- |
| **Hardware Manifests** | `hardware/soc_profiles.json`, `hardware/t6041_mac16_5.{h,json}`, `specs/hardware_contracts.json` | **Live-Verified (`Mac16,13`)** (full `live_t8132_mmio_anchors` + `Mac16,1..3,10,12,13`) | Board profiles in `hardware_contracts.json`; no live IODT JSON yet | **100% Live IODT** (`Mac16,5`, `830/830` regions) | **Gap (`T6040` only):** Capture live `T6040` IODT/ADT JSON on physical M4 Pro hardware. |
| **m1n1 Core & `cpufreq` (`aic`, `smp`, `nvme`, `pcie`, `sart`, `chickens`)** | `patches/m1n1/asiwin-el2-hypervisor.patch` (`$W11_DEV/m1n1/...`) | **Live-Verified (M4)** (AICv3, `NVME_T8132`, `SARTv4`, `APCIE_T8132`, `cpufreq` + `0x440f8` guard) | **Ready / Staged** (`0x440f8` guard, 3-cluster SMP) | **Ready / Staged** (3-cluster SMP, `SARTv3`, `NVME_T8132`) | Core EL2 hardware layer proven live on `T8132`; verify `T6041`/`T6040` live boot & multi-cluster `cpufreq` on physical silicon. |
| **m1n1 EL2 Windows HV + Wave 12/13 (`el2_security`)** | `patches/m1n1/asiwin-el2-hypervisor.patch`, `hypervisor/el2_security/{ans_firewall,vault,dma_wx,ftpm_bitlocker,nvram_auth,blackbox_ab,nv2_nested}/` | **Live-Verified (Wave 11–13)** (42-bit vGIC + Direct ICC, `HCR_EL2.TWI`, ANS2 LBA-firewall w/ compacted virtual GPT, 64 MiB Vault, fTPM, Auth NVRAM `0xC6000040`, `FEAT_NV2` live boot) | **Ready / Staged** (42-bit vGIC, CPPC v3, PCIe, XHCI, Wave 12/13 modules) | **Ready / Staged** (42-bit vGIC, CPPC v3, ANS, PCIe, XHCI, CAM SPI 715, SMC IRQ 999) | All 7 freestanding EL2 security & `FEAT_NV2` modules verified by `verify_specs.py` Checks 19–23 and live-booted on `T8132`; unbooted on `T6040`/`T6041`. |
| **ACPI Generator (`asi-acpigen`)** | `acpi/src/profiles.c`, `firmware/AsiWinPkg/AcpiTables/Dsdt{T8132,T6040,T6041}.asl` | **Live-Verified (`t8132-10c`)** (full 12+ stubs, CPPC v3, S0ix `_LPI`, `SENR`, `AGX0`/`CAM0`/`MED0`/`ANE0`) | `DsdtT6040.{asl,inf}` staged in EDK2 (`profiles.c` lacks dedicated `t6040-*` generator entry) | **Staged (`t6041-16c`, `t6041-14c`)** (12 stubs + TPM + EL2 sensor; `MED0`/`ANE0` & live `AGX0` IRQ to finalize on HW) | **Gap (`T6040`/`T6041`):** Add explicit `t6040-14c`/`t6040-12c` entries to `acpi/src/profiles.c` and validate `T6041` `MED0`/`ANE0`/`AGX0` (`SPI 714`) on live M4 Max hardware. |
| **EDK2 UEFI (`AsiWinPkg`)** | `firmware/AsiWinPkg/AsiWinPkg.{dsc,fdf}`, `firmware/build_uefi.sh` (`$W11_DEV/edk2/out/`) | **Live-Verified Quiet `RELEASE` UEFI** (`14.5 s` cold boot, `PNP_ERRORS=0`, `-fno-jump-tables` PrePi fix, `--secure-boot` 4 MiB FD + `AsiWinTpm2ConfigDxe` + `AsiWinBlackboxDxe`) | **Wired (`--soc t6040`)** (`DsdtT6040.inf`, 14c default); unbooted | **Built (`--soc t6041`)** (`ASI_WIN_EFI-t6041-hvc.fd` + `asiwin-t6041-boot.bin`); unbooted | `f107c09` resolved the `RELEASE` XIP PrePi Data Abort (`-fno-jump-tables`). Runtime ADT CPU-count MADT/PPTT patching remains a nice-to-have for binned `T6040`/`T6041` SKUs. |
| **Driver: `AppleAns` (`1.0.0.13`)** | `drivers/apple-ans/` | **Live-Verified (M4)** (`ACPI\APPL8132`, split-BAR, IOQ `0x1200`/`0x1208`, Split Prepare/Doorbell, EL2 LBA-firewall compatible) | **Ready / Staged** (`ACPI\APPL6040` in INF & core) | **Ready / Staged** (`ACPI\APPL6041`, split-BAR, `SARTv3`) | `1.0.0.13` resolves ANS2 missed-IRQ race and works seamlessly under Wave 12 EL2 LBA-firewall on `T8132`. |
| **Driver: `AppleInput` (`1.0.0.19`)** | `drivers/apple-input/` (`core/asi_dockchannel_mtp.h`) | **Live-Verified (M4)** (`ACPI\APPL0004`, `0x394B14/30/34000`, DockChannel MTP keyboard + Force Touch + Fn-mode + ALS/Lid HID Sensors V2, P-core affinity) | **Ready / Staged** (`ACPI\APPL0004`) | **Ready / Staged** (`ACPI\APPL0004`, `reg[1..3]` `0x514B14/30/34000` fixed) | `T6041` `reg[1..3]` header alignment bug is fixed. Needs board-specific `tpmtfw` extraction on physical `T6040`/`T6041` machines. |
| **Driver: `ApplePower` (`1.0.0.27`)** | `drivers/apple-power/` | **Live-Verified (M4)** (`ACPI\APP08132`/`APPL0006`/`APPL0007`/`APPL0008`/`APPL000C`, CPPC v3, `skip_misc_440f8=true`, SMC battery/thermals/clean PMU power-off, S0ix, ACE PD) | **Ready / Staged** (`APP06040` / `APPL6040_PWR`, 3-cluster, dual-fan PID, `skip_misc_440f8=true`) | **Ready / Staged** (`APP06041`, 3-cluster, dual-fan PID, SMC IRQ 999, `skip_misc_440f8=true`) | Full M4 family coverage (`T8132`/`T6040`/`T6041`); live-verified on `T8132` including full power-off and restart. |
| **Drivers: `AppleWlanBt` (`1.0.0.36`) & `AppleBt` (`1.0.0.25`)** | `drivers/apple-wlan-bt/` & `win_bt/` | **Live-Verified (M4)** (`BCM4388` `14e4:4434` Wi-Fi 6E & `14e4:5F72` Bluetooth 5.3 BTHX) | **Ready / Staged** (shared `14e4:4434`/`5F72` PCIe IDs) | **Ready / Staged** (shared `14e4:4434`/`5F72`, `Mac16,5` BARs & board profile) | Works via PCIe VID/DID across all `BCM4388` M4 Macs with per-board vendor firmware extracted locally from macOS. |
| **Driver: `AppleAudio` (`1.0.0.33`)** | `drivers/apple-audio/` | **Live-Verified (M4)** (`ACPI\APA08132`, 6× `SN012776` Q31 protection DSP, `CS42L84` AUX, AOP 3-mic capture, P-core affinity) | **Ready / Staged** (`ACPI\APA06040` / `APPL6040_AUD`) | **Ready / Staged** (`ACPI\APA06041` / `APPL6041_AUD`) | Live-verified speaker + AOP mic on `T8132`; verify NCO clock & amp GPIO lines on physical `T6040`/`T6041`. |
| **Camera (ISP): Glass `AppleIsp` (`1.0.0.22`) / In-repo `AppleCamera` (`1.0.0.18`)** | `patches/glass/asiwin-m4-g16.patch` + `drivers/apple-camera/` | **Live-Verified (M4)** (Glass `AppleIsp 1.0.0.22` live 12MP Center Stage color streaming; in-repo `AppleCamera 1.0.0.18` carries `APC08132`) | **Ready / Staged** (`APC06040` in INF) | **Ready / Staged** (`APC06041`, `0x580000000`, SPI 715) | Needs per-machine M4 ISP firmware/setfile extracted locally from macOS. |
| **Driver: `AppleMedia` (`1.0.0.8`) + `AppleMediaMft.dll`** | `drivers/apple-media/` | **Built / Loaded (M4)** (`ACPI\APM08132`, AVD+AV1/AVE/AJP/APR + COM MFT) | **Ready / Staged** (`ACPI\APM06040`) | **Ready / Staged** (`ACPI\APM06041`, dual engine + HW AV1) | Live HW decode acceleration pipeline still in progress beyond driver/MFT bring-up. |
| **NPU (ANE): Glass `AppleAne` (`2.0.7.2`) / In-repo `AppleAne` (`1.0.0.9`)** | `patches/glass/asiwin-m4-g16.patch` + `drivers/apple-ane/` | **Live-Verified (M4)** (Glass `AppleAne 2.0.7.2` H16 16-core 38 TOPS NPU live workloads; in-repo `AppleAne 1.0.0.9` + `AppleAneEp.dll` carries `APN08132`) | **Ready / Staged** (`ACPI\APN06040`) | **Ready / Staged** (`ACPI\APN06041`, live IODT `ane-type=0x110`, `dart-id=35`) | Live NPU inference proven on `T8132`; `T6040`/`T6041` await physical hardware testing. |
| **3D GPU & Native Display: Glass `AppleAgxWddm` (`0.1.895.14`) + Direct DCP `AppleDisplay` + 8 Mesa UMDs** | `patches/glass/asiwin-m4-g16.patch`, `patches/mesa/asiwin-m4-g16-va-layout.patch` (`$W11_DEV/borealis-build/...`) | **Live-Verified (M4)** (`ACPI\APG28132`, Pure-UMA 42-bit `G16G`, Direct DCP 10-bit P3 + real panel backlight, 8 ARM64/EC/X Mesa DLLs: Vulkan 1.4, D3D11, D3D12) | **Staged (`ACPI\APG26040`)** (Mesa `G16S` packing present; KMD multi-cluster unbooted) | **Staged (`ACPI\APG26041`)** (Mesa `G16C`/`G16X` packing present; KMD multi-cluster unbooted) | Full 3D gaming & DWM live on `T8132`; `T6040`/`T6041` multi-cluster (`2×10` / `4×10`) GPU & 120 Hz ProMotion DCP require physical hardware validation. |
| **Installer, macOS 26/27 AEA Stub & Bring-Up Scripts** | `installer/` (`RecoveryApp/`, `AsiWinInstallerCore/`), `tools/boot_entry/macos26_stub_builder.py`, `bringup/{m4_live_l2,m4_debug_loop,asiwin_tether}.py` | **Live-Verified (M4)** (6-step Profile A/B + unattended account wizard, 64 MiB `ASIWIN_EL2_VAULT`, macOS 26/27 AEA1 stub builder + `AsiWin Recovery.app`, `m4_live_l2.py`) | **Mapped** (`Mac16,7`/`8`/`11` in `HardwareInspector.swift` & `hardware_contracts.json`) | **Mapped** (`Mac16,5`/`6`/`9` in `HardwareInspector.swift` & `hardware_contracts.json`, supported in `asiwin_tether.py`) | Full `Mac16,1`–`Mac16,13` board registry completed; verify `T6040`/`T6041` live tether & Mach-O CTXR boot on physical hardware. |

### 5.2 Remaining Bring-Up Checklist for M4 Pro (`T6040`) & M4 Max (`T6041`)

All `T8132` P0–P2 blockers from earlier bring-up waves are **closed and live-verified** (`cpufreq`, `T8132` ACPI/SPI remaps, `asi_dockchannel_mtp.h`, Quiet `RELEASE` UEFI `-fno-jump-tables`, 42-bit AGX3 `G16G` WDDM + Direct DCP + 8 Mesa UMDs, `AppleAne 2.0.7.2`, `AppleIsp 1.0.0.22`, Wave 12 Vault/fTPM/Secure Boot/LBA-firewall, and Wave 13 `FEAT_NV2`). Remaining M4-family work targets **`T6040` (M4 Pro) and `T6041` (M4 Max)**:

1. **P0 — Live `T6040` IODT Capture & `profiles.c` Parity:** Capture live binary ADT/IODT on physical M4 Pro (`Mac16,7`/`8`/`11`) and add explicit `t6040-14c`/`t6040-12c` profiles to `acpi/src/profiles.c` (complementing the existing `DsdtT6040.{asl,inf}` EDK2 target).
2. **P1 — First Physical `T6041` / `T6040` Tethered Boot (`m4_live_l2.py`):** Boot RAM-only UEFI (`--flags 0x0`) -> `AppleVgicSelfTestDxe` (`53/53 PASS`) -> WinPE on physical `Mac16,5`/`Mac16,6` (`T6041`), then incrementally enable `ANS0`, `AINP` (`tpmtfw-j616c.bin`), `MED0`, `ANE0`, and verify 3-cluster (`4E+6P+6P` / `4E+5P+5P`) `cpufreq` + dual-fan SMC PID.
3. **P1 — Runtime SKU Core-Count Patching:** Patch MADT/PPTT CPU count dynamically from ADT in `AsiWinPkg` so binned `T6041` (14c/16c), `T6040` (12c/14c), and `T8132` (8c/10c) SKUs share one UEFI image per SoC.
4. **P2 — Multi-Cluster `G16S` / `G16X` 3D GPU & 120 Hz ProMotion DCP:** Validate multi-cluster (`2×10` / `4×10`) `AppleAgxWddm` + Direct DCP 120 Hz VRR/ProMotion on physical `T6040`/`T6041` hardware (building directly on the live-verified `T8132` `G16G` stack).
5. **P2 — External DisplayPort 1.4 (`ATC1` + `DCPext`) & Thunderbolt 4/5 Tunneling:** Bring up `dcpext0..3` RTKit scanout and future CIO/NHI PCIe tunneling across `T8132`/`T6040`/`T6041`.

---

## 6. Step-by-Step Live M4 Mac Bring-Up Guide

> [!CAUTION]
> **Hardware Safety Rules (Non-Negotiable):**
> 1. **Never** lower security on your primary macOS volume — always install `m1n1` onto a dedicated **isolated stub APFS volume** (`~2.5 GB`), keeping primary macOS at `Full Security`.
> 2. Keep a **full Time Machine backup**, **FileVault Recovery Key**, and a **second Mac + USB-C data cable** ready for **DFU Revive** (never Restore unless intentional).
> 3. **Port 0 protection:** Always connect the debug tether cable to the designated DFU/Debug USB-C port (Port 0, closest to MagSafe on MBP 14"/16" and MBA; center/DFU rear port on Mac mini/Studio). Never hand Port 0's `usb-drd0` to Windows during tethered brings (`skip_mask = 0x1`).
> 4. **RAM-only first:** Validate `m1n1` proxy -> `ASI_WIN_EFI` -> `AppleVgicSelfTestDxe` -> WinPE in RAM **before** creating any `WIN11` GPT partition or enabling `ANS0` NVMe write paths.

### Step 1: Prepare an Isolated `m1n1` Stub Volume in macOS & `1TR`

1. **macOS 15 Sequoia** vs **macOS 26 (Tahoe) / 27+**:
   - On **macOS 26 / 27+**, hollow APFS stubs are blocked (they panic with `'bsd_init: rootvp not authenticated'`). Use our native 6.0 GiB AEA1 stub builder (`tools/boot_entry/macos26_stub_builder.py`) + **`AsiWin Recovery.app`** (`installer/RecoveryApp/`, auto-launched in Paired 1TR to run `bputil -nc` + `kmutil configure-boot` in `macho` CTXR mode), or use the 6-step `AsiWin Installer.app` GUI (`installer/`).
   - On **macOS 15**, create a minimal secondary APFS boot stub volume (e.g., `m1n1-stub`, `2.5 GB`) containing an isolated macOS stub + `System/Library/CoreServices` so `kmutil` binds only to that stub volume.
2. Build fresh `AsahiLinux/m1n1` (with `patches/m1n1/asiwin-el2-hypervisor.patch` applied in `$W11_DEV/m1n1/unified-m1n1-win`) raw stage-1 binary (`build/m1n1.bin`, entry offset `0x800` = `2048`):
   ```bash
   source tools/env.sh
   make -C "$W11_DEV/m1n1/unified-m1n1-win" -j"$(sysctl -n hw.ncpu)"
   ```
   Copy `build/m1n1.bin` to the stub volume (e.g., `/Volumes/m1n1-stub/m1n1.bin`), or enroll `stage1.macho` via `AsiWin Recovery.app` on macOS 26/27+.
3. Shut down the M4 Mac completely, then **press and hold the Power button** until *"Loading startup options..."* appears -> select **Options** -> enter **1TR (One True Recovery)** -> open **Terminal** (or let `AsiWin Recovery.app` auto-launch).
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
5. Reboot, hold Power to open Startup Picker, select the stub volume -> the M4 Mac boots `m1n1` cleanly at **EL2** (outside SPTM/GL2) and exposes its USB-C CDC proxy on Port 0 (`/dev/cu.usbmodem*`).

> [!NOTE]
> **SPTM / macOS 15 Sequoia & macOS 26/27 Caveat:** Raw `kmutil configure-boot --raw` (or Mach-O CTXR enrollment via `AsiWin Recovery.app`) drops directly into EL2 without SPTM, which is exactly what `unified-m1n1-win` and `aura` need for bare-metal Windows/Linux. SPTM/GL2 complexity only arises if you boot XNU/macOS *under* the `m1n1` hypervisor for reverse-engineering (in which case enable `P_HV_SPTM_SET_MODE` with `SPTM_EMULATION` or `SPTM_NESTED_VIRT`).

### Step 2: Build the M4 Firmware Stack on the Host (`T8132` / `T6040` / `T6041`)

```bash
source tools/env.sh

# 1. Verify cross-layer SSOT contracts (23/23), EL2 unit tests & rebuild m1n1
python3 tools/verify_specs.py
make -C hypervisor/tests test
make -C "$W11_DEV/m1n1/unified-m1n1-win" -j"$(sysctl -n hw.ncpu)"

# 2. Emit & validate ACPI tables (check all profiles + iasl disassembly)
make -C acpi emit test
cp acpi/build/out/t8132-10c/DSDT.asl firmware/AsiWinPkg/AcpiTables/DsdtT8132.asl
cp acpi/build/out/t6041-16c/DSDT.asl firmware/AsiWinPkg/AcpiTables/DsdtT6041.asl

# 3. Build EDK2 UEFI firmware — Quiet RELEASE (live-verified 14.5 s cold boot on T8132!) or DEBUG
firmware/build_uefi.sh --soc t8132 --hvc --secure-boot RELEASE
# (or DEBUG for vGIC self-test & serial trace, or --soc t6041 / --soc t6040)

# 4. Pack & verify standalone ASIBOOT0 image (Profile A gaming_wx or Profile B security_nv2)
.venv/bin/python hypervisor/pack_boot_bin.py \
  --m1n1 "$W11_DEV/m1n1/unified-m1n1-win/build/m1n1.bin" \
  --uefi "$W11_DEV/edk2/out/ASI_WIN_EFI-t8132-hvc-sb-release.fd" \
  --soc t8132 \
  --output "$W11_DEV/images/asiwin-t8132-boot.bin"
.venv/bin/python hypervisor/pack_boot_bin.py \
  --verify "$W11_DEV/images/asiwin-t8132-boot.bin"

# 5. Run host preflight verification (strictly read-only check of artifacts & manifest)
.venv/bin/python bringup/asiwin_tether.py preflight --soc t6041
```

### Step 3: Tethered USB-C `m1n1` Chainload & Live M4 Hardware Telemetry

1. Connect the host Mac to **Port 0** of the M4 Mac booted into `m1n1-stub`. Verify the USB CDC ACM device appears (`/dev/cu.usbmodem*1`).
2. Chainload the latest `unified-m1n1-win/build/m1n1.macho` into M4 RAM via `bringup/m4_live_l2.py` (or `bringup/asiwin_tether.py`).
3. Verify critical M4 telemetry in the `m1n1` console log **before** starting UEFI:
   - `Chip ID`: `0x8132` (`T8132`) / `0x6040` (`T6040`) / `0x6041` (`T6041`).
   - `AIC: Version 3 @ 0x381000000` (`T8132`) or `0x502400000` (`T6041`), valid `nr_irq`/`max_irq`/`extintrcfg_stride`.
   - `DRAM base = 0x10000000000` (42-bit PA confirmed), `vaddr_bits = 42`.
   - `CPU`: `M4 Donan` / `M4 Pro Brava Chop` / `M4 Max Brava`, all secondary cores (`10`/`8`/`12`/`14`/`16`) started via `smp_start_secondaries()`.
   - `HV WIN`: confirms **`cyc_ovrd_safe=0`** (`HCR_EL2.TWI` active -> safe `WFE` emulation) and **`HV WIN TSO: skipped`** (no `ACTLR_EL12` fault).
   - Capture and save the live binary ADT (`$W11_DEV/cache/<model>_adt_live.bin`) for exact per-board register verification (especially required on `T6040` and `T6041`).

### Step 4: Progressive RAM-Only UEFI & Windows 11 WinPE Boot

Follow the same zero-risk staged flag ramp proven on `Mac16,13` (`T8132`) and `Mac14,2` (`T8112`):

1. **Stage L1 — UEFI + `AppleVgicSelfTestDxe` (`--flags 0x0`, RAM-only, `DEBUG` FD):**
   - Boot `ASI_WIN_EFI-<soc>-hvc.fd` with `--flags 0x0` (vGICv3 @ `0x5000000000`/`0x5100000000`, PSCI SMC, GOP linear framebuffer, RAM stubs for ECAM/UART0/MSI).
   - Confirm **`AppleVgicSelfTestDxe: 53/53 PASS`** over vUART (`hv_win_vuart`).
2. **Stage L2 — WinPE RAM Disk (`winram-l4-signed.img`, `--flags 0x0`):**
   - Load `winram-l4-signed.img` (with `BCD testsigning=ON`, `AsiWinTestCert.cer`, WDK-signed ARM64 drivers).
   - Confirm Windows 11 ARM64 reaches the Setup GUI on the internal display (via GOP FB + EL2 shadow blitter), all 10/14/16 cores online under `HCR_EL2.TWI` WFE emulation, zero `BugCheck 0xA` on idle, and stable 60+ second soak.
3. **Stage L3 — Incremental Hardware Handoff (`--flags` bitmask):**
   - **Bit 0 (`0x1` PCIe0 + `dart-apcie0`):** Verify `PCI0` ECAM `0x1CB0000000`, `BCM4388` (`14e4:4434`/`5F72`), and `GL9755` (`17a0:9755`, where equipped) enumerate in Device Manager.
   - **Bit 1 (`0x2` USB-C Port 1 `XHC1`):** Plug a USB keyboard/mouse/SSD into **Port 1** (Port 0 stays protected for `m1n1` proxy).
   - **Bit 2 (`0x4` Internal ANS2 NVMe `ANS0`):** Verify `hv_win_ans_init` (`BOOT_STATUS=0xDE71CE55`, SARTv3/v4 allow covering full 42-bit DRAM) and read-only `diskpart -> list disk` via `AppleAns.sys` (`ACPI\APPL8132` / `APPL6040` / `APPL6041`).
   - **Bit 3 (`0x8` DockChannel MTP `AINP` + SMC):** With board-specific `tpmtfw-<board>.bin` extracted locally from macOS, verify built-in keyboard + trackpad (`ACPI\APPL0004`).
   - **Wave 11–13 Gates (`TPM`, `Power/CPPC v3`, `Audio`, `Camera`, `Media`, `ANE`, `DCP`, `AGX_WDDM`, `VGIC_DIRECT_ICC`, Wave 12 Security bits `28,31..34`, Wave 13 `FEAT_NV2` bits `29..30`):** Enable via canonical boot profiles in `specs/platform_abi.json` (`wave12_gaming_wx = 0x0000000793cf13bf`, `wave13_security_nv2 = 0x00000007f3cf13bf`).

### Step 5: Permanent Dual-Boot Windows 11 ARM64 Installation

For supported M4 (`T8132`) and M2 (`T8112`) Macs, the recommended path is the native 6-step **`AsiWin Installer.app`** (`installer/`, see [`installer/README.md`](../installer/README.md)), which handles partitioning (`WIN11`, 512 MiB `WINESP`, 64 MiB raw `ASIWIN_EL2_VAULT`), upfront Profile A/B + unattended account creation, macOS 26/27 AEA1 stub provisioning + `AsiWin Recovery.app`, and `AsiWinHealthSvc.ps1` gated reclaim automatically. For manual bring-up on `T6040`/`T6041`:

1. In macOS **Disk Utility** -> **View → Show All Devices** -> select the physical root `APPLE SSD` -> **Partition** -> add a **physical GPT partition** (NOT an APFS volume!) named `WIN11` (`ExFAT`, `50 GB`+), plus a 512 MiB `WINESP` and 64 MiB raw `ASIWIN_EL2_VAULT` (for Wave 12 Vault/fTPM/Auth NVRAM).
2. Boot `winram-l4-signed.img` with `--flags 0xF` (PCIe + USB Port 1 + ANS2 NVMe + MTP Input).
3. Press `Shift+F10`, run `diskpart` -> format `WIN11` as `NTFS` and install Windows 11 Pro ARM64 (24H2/25H2/26H1 ISO on USB Port 1) to `WIN11` while creating `\EFI\Microsoft\Boot\bootmgfw.efi` on `WINESP`.
4. Stage per-machine macOS vendor firmware onto Windows (via `tools/wdk_build/extract_macos_firmware.py` or `aurora-installer` + `tools/stage-aurora-vendorfw.ps1`):
   - **Broadcom `BCM4388` Wi-Fi 6E & Bluetooth:** board-specific `.trx`/`.clmb`/`.txcap`/`.txt` -> `C:\NTASI\wireless\manifest.json`.
   - **MTP Trackpad/Keyboard:** board-specific `tpmtfw-<board>.bin`.
   - **FaceTime 12MP ISP & AOP ALS:** board-specific ISP setfile + `aop-als-cal.bin` -> `C:\Windows\System32\drivers\aurora-firmware\`.
5. Enable Test Signing (`bcdedit /set testsigning on`), trust your local test signing cert (`AsiWinTestCert.cer`) in `LocalMachine\Root` and `LocalMachine\TrustedPublisher`, and install all 10 WDK-signed ARM64 driver packages from `$W11_DEV/m4-stage/wdk-signed/` (plus the 3 Borealis Glass packages + 8 Mesa UMDs) via `pnputil /add-driver *.inf /install`.
6. For cable-free standalone boot, configure the stub volume with the packed `asiwin-<soc>-boot.bin` (`ASIBOOT0` bundle: `m1n1.bin` + Quiet `RELEASE` `ASI_WIN_EFI-<soc>-hvc-sb-release.fd`), preserving `Macintosh HD` at `Full Security`.

### Step 6: Borealis AGX3 (`G16G` / `G16S` / `G16X`) 3D GPU & Direct DCP Deployment Path

- **Base M4 (`T8132` / `G16G` — Live-Verified):** Apply `patches/glass/asiwin-m4-g16.patch` to `aurora-silicon/Glass` and `patches/mesa/asiwin-m4-g16-va-layout.patch` to `aurora-silicon/mesa` inside `$W11_DEV/borealis-build/`. Build `AppleAgxWddm` (`0.1.895.13`/`0.1.895.14`, including Direct DCP `AppleDisplay`), `AppleAne` (`2.0.7.2`), `AppleIsp` (`1.0.0.22`), and the 8 Mesa UMDs (`AuroraD3D11*.dll`, `AuroraD3D12*.dll`, `vulkan_asahi.dll`, `vulkan_asahi_ec.dll` + `asahi_d3dkmt_icd*.json`), then install via `pnputil`.
- **M4 Pro (`T6040` / `G16S`) & M4 Max (`T6041` / `G16X` — Staged, Unbooted):**
  1. **EL2 / ACPI Prep:** Map `T6041` `sgx @ 0x288000000` (`0x3758000`) and `gfx-asc @ 0x28A600000` (`0x88000`), remap `gfx-asc` I2A IRQ `1503` -> guest SPI `714` (`HV_WIN_PLAT_AGX0_SPI`), and expose guarded `ps_gfx` PMGR access via `HVC 0xC6000035`.
  2. **`Glass/drivers/AppleAgxWddm` Multi-Cluster Validation:** `ACPI\APG26040` and `ACPI\APG26041` are already declared in `AppleAgxWddm.inx` (`patches/glass/asiwin-m4-g16.patch`); validate `2×10` (`G16S`) and `4×10` (`G16X`) cluster topology, initdata, and 42-bit UAT against live silicon.
  3. **Borealis Mesa UMDs (`$W11_DEV/borealis-build/sources/mesa`):** Pair with the same 8-DLL Borealis Mesa UMD bundle (`G16S` and `G16C`/`G16X` AGX3 command-stream packing is already implemented in `src/asahi/genxml/agx3_cmdstream.h`).
  4. **Native Display (`AppleDisplay` Direct DCP):** Validate 120 Hz ProMotion VRR/HDR timing tables on physical `T6040`/`T6041` (`dcp@2E00000` and `dcpext0..3`).

---

## 7. Quick Reference: Upstream Clone Commands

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
