# AsiWin — Wave 32 & Block 2 Complete Session State & Handoff Runbook

> **Snapshot Date:** 2026-12-08 (Wave 32 + Block 2 live-verified on M2; `AppleAgxWddm 0.1.877.0` built & SHA-256 signed; M4 family `m4` branch launched)  
> **Purpose:** Self-contained resume document so any new session or engineer can pick up live MacBook Air M2 (`Mac14,2` / `T8112`) and Apple M4-family (`T8132` / `T6040` / `T6041`) development on Turn 1 with zero lost context.  
> **Engineering Honesty Rule:** Every component below explicitly distinguishes **LIVE VERIFIED ON REAL M2 SILICON** vs **BUILT / UNIT-TESTED / WDK-SIGNED (AWAITING LIVE SILICON VERIFICATION)** vs **FUTURE / BLOCKED**.

---

## 1. Target Hardware, Disk Protection & Non-Negotiable Constraints

### 1.1 Primary Live Hardware Targets
- **M2 Target (`main` branch):** Apple MacBook Air 13" M2 (`Mac14,2` / `J413` / `T8112`, 8-core: 4× E + 4× P, 16 GiB RAM / ~15.1875 GiB guest RAM, 256 GB internal 4Kn ANS2 NVMe SSD, OS FW 13.5, System FW 27.0). Native bare-metal **Windows 11 Pro ARM64 (`10.0.26300.9457`)**.
- **M4 Family Target (`m4` branch, isolated worktree `/Volumes/w11-dev/w11-m4`):** Apple M4 (`T8132` Donan), M4 Pro (`T6040` Brava Chop), M4 Max (`T6041` Brava / `Mac16,5` live 830/830 IODT manifest).
- **Host Dev Environment:** Apple Silicon macOS host with `/Volumes/w11-dev` (`/Volumes/Samsung SSD/w11-dev.sparsebundle`), Parallels Desktop VM `"Windows 11"` (ARM64 WDK `10.0.28000.0` + VS2022 BuildTools), USB-C tether (`/dev/cu.usbmodem*1` = m1n1 proxy, `/dev/cu.usbmodem*3` = VLink CDC, auto-discovered via `tools/asiwin_win_ctl.py` / `bringup/m2_live_l2.py`).

### 1.2 Protected Partitions & Safety Rules (NEVER VIOLATE)
1. **macOS (`Macintosh HD`, `disk0s1/2/8`, Apple Full Security):** NEVER modify, erase, or resize without explicit user confirmation.
2. **Asahi `m1n1-dev` (`disk0s4/5`, ESP GUID `3dbb0a10-4711-4a0a-a6f7-b7b4d83874c6`):** Keep 100% untouched throughout development as the guaranteed recovery tether.
3. **USB-C Port 0 Tether Protection (`skip_mask = 1u`):** In tethered mode (`!hv_win_standalone`), EL2 hard-refuses mapping `atc-phy0`/`atc0`/`usb-drd0`/`dart-usb0` so USB-C serial/VLink never drops.
4. **3rd Startup Options Boot Entry ("Windows 11" with Logo):** Explicitly deferred to the **END** of M2 hardware/software verification (see `docs/REMAINING_HW_SW_MATRIX.md` §6; note macOS 26+ hollow APFS stub caveat documented from OpenBoot findings).
5. **NEVER run concurrent Parallels WDK builds**; ALWAYS strip stray `AppleBt.inf`/`applebt.cat` from `wdk-signed/AppleWlanBt/`; NEVER call `sc stop AsiWinAgent` over VLink `exec`.
6. **NEVER import `m1n1.setup` or `m1n1.hw.pmu`** in `bringup/*.py` (`verify_specs.py` Check 12).
7. **Kernel C Hygiene:** ZERO FPU tokens, ZERO banned calls, ZERO bare `_Static_assert` in MSVC kernel code (Check 05).
8. **Public GitHub Privacy (`https://github.com/Nikita56792/asiwin`):** ZERO real serial numbers, ZERO local user paths, ZERO signing private keys, ZERO proprietary firmware blobs.
9. **Test Signing Certificate (Parallels WDK VM `LocalMachine\My`):**
   - Subject: `CN=AsiWin Test Signing CA`, SHA-1 Thumbprint: `3EADEBC035F16E8FA4E607551471BE11A963B545`
   - Always pass `/sm /s My` to `signtool` and stage `.ps1` scripts under `~/Documents/AsiWinWdkStage/` (`\\Mac\Home\Documents\AsiWinWdkStage\...`).

---

## 2. Exact Repository Commits & Built Artifacts Inventory

### 2.1 Git Repositories & Branches
| Repository | Path | Branch | HEAD Commit | Status |
|---|---|---|---|---|
| **AsiWin Main Repo** | `<repo-root>` | `main` (`m4` worktree at `/Volumes/w11-dev/w11-m4`) | Wave 32 Checkpoint | `verify_specs.py` **18/18 PASS**, 76/76 pytest, 25/25 Swift |
| **EL2 Hypervisor (`m1n1`)** | `/Volumes/w11-dev/m1n1/unified-m1n1-win` | `win11-multi-soc` (`m4-family` worktree at `/Volumes/w11-dev/m1n1/m1n1-m4`) | **`86f9261`** (clean) | Exported to `patches/m1n1/asiwin-el2-hypervisor.patch` |
| **Borealis Glass (`AppleAgxWddm` + `AuroraD3D11Triton`)** | `/Volumes/w11-dev/borealis-build/Glass` | `asiwin-t8112-g14g` (`asiwin-m4-g16` worktree at `/Volumes/w11-dev/borealis-build/Glass-m4`) | **`d2cc83f`** (clean) | Exported to `patches/glass/asiwin-t8112-g14g.patch` |
| **Aurora Mesa (`vulkan_asahi.dll` Honeykrisp 1.4)** | `/Volumes/w11-dev/borealis-build/sources/mesa` | `asiwin-t8112-g14g` | **`0b419381d63`** (clean) | Exported to `patches/mesa/asiwin-t8112-g14g-honeykrisp.patch` |

### 2.2 Firmware Images (Wave 32)
| Artifact | Exact Path | Size | SHA-256 (prefix) | Notes |
|---|---|---|---|---|
| **EL2 `m1n1.bin`** | `/Volumes/w11-dev/m1n1/unified-m1n1-win/build/m1n1.bin` | 5.3 MiB | `b29d45a2f0f0553b` | `86f9261`: 60 FPS shadow-FB, warm-AGX 288 KiB UAT snapshot, S0ix `HVC 0xC6000037` (ops 0..5), safe `WFI_MODE(2)` active-S0 `_LPI` (`9309f21`), `bhl`-serialized CPU 0 `_LPI` polling (`8283916`/`37b3d1c`), reverted unsafe DWC3 in-event TRB re-arm (`86f9261`), SMC IRQ `502`, CPPC `0xF4009000`, Camera `HVC 0xC6000036`, `--media`/`--ane` SPI `719..722` |
| **EL2 `m1n1.macho`** | `/Volumes/w11-dev/m1n1/unified-m1n1-win/build/m1n1.macho` | 5.4 MiB | `4cc6aa0df1a86ace` | Use with `bringup/m2_live_l2.py chainload` |
| **UEFI T8112 (Wave 32)** | `/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd` | 3.0 MiB | `071cf63dca0f1ea0` | **LIVE VERIFIED (M2):** S0ix (`FADT` bit 21 + `_LPI` + `PWRB` + `GED0`), 8× `_CPC` Rev 3 (`0xF4009000`, `600..3492 MHz`), `APG28112` AGX WDDM SSDT, SMBIOS `3492/2424 MHz`, `CAM0`/`MED0`/`ANE0` |
| **UEFI T8112 (Wave 31 Backup)** | `/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.wave31.fd` | 3.0 MiB | `eeb065c1946a79d7` | Proven live M2 fallback backup |
| **UEFI T6041 M4 Max (Wave 32)** | `/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t6041-hvc.fd` | 3.0 MiB | `dc5e28132cf3e559` | Built (Wave 32 S0ix + 16× `_CPC` Rev 3 + SMBIOS `4512/2890 MHz`) |
| **UEFI T8132 M4 Base (Wave 32)** | `/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8132-hvc.fd` | 3.0 MiB | `d8a8fb0fd52ffeec` | Built (`DsdtT8132.asl`, undergoing full M4 parity upgrades on `m4` branch) |

### 2.3 Signed Windows 11 ARM64 Driver Packages (`/Volumes/w11-dev/drivers-build/`)
1. **3D GPU WDDM + Full Borealis UMD Bundle (`/Volumes/w11-dev/drivers-build/apple-agx-wddm-full-signed/`):**
   - `AppleAgxWddm.sys` (**`0.1.877.0`**, `d2cc83f`, SHA-256 `379f7a6a0c48`):
     - `4a217d7` (`0.1.875.0`): Unblocked T8112 G14G V3 GPU submits (`AppleAgxWddmSubmit.c:2257`), added EL2 `0xF4008000` `WmiMonitorBrightness` fallback (`AppleDisplay.c`, zero struct growth) — **LIVE VERIFIED (`100 -> 65 -> 85`)**.
     - `3d10ec6` (`0.1.876.0`): Added `ntasi_agx_ver_g14_13_5` to `agx_event_drain.c:31` — **LIVE VERIFIED (`CompletionEventPrepareResult = 1`, 18,784 polls, zero `ERR_VERSION`)**.
     - `d2cc83f` (**`0.1.877.0`**, **SIGNED — AWAITING LIVE M2 TEST**):
       1. Fixed `kT8112Table[18]` (`0x23b3d0000`, PMP `SOC-DEV-PS-REQ`) `readwrite = 0 -> 1` (`0x4000u`) in `agx_hwdata_iomap.c:114` (root cause of live `GFX-ASC` `agx_power` UAT write-permission crash at `PC 0xffffff800002773c` captured from PA `0xbca914000`).
       2. Added `AgxwCddCopyLinearApertureFromGpuVaLocked` in `AppleAgxWddmMemoryCdd.c` + VSync/MPO fixes in `AppleAgxWddmDisplay.c` (root cause of `15/15` fullscreen `2560×1664` CDD `STATUS_NOT_SUPPORTED` failures freezing the display on the boot spinner).
   - `AuroraD3D11Triton.dll` (`d2cc83f`, SHA-256 `c4e201ac8a70`, **SIGNED — AWAITING LIVE M2 TEST**): Added `OpenAdapter10_2` clean `dwm.exe` gate (`tritonFirstDrawOpenAdapterAllowed`) so `dwm.exe` cleanly falls back to WARP when `AgxwFirstDrawUmd` is unset instead of crash-looping `dwmcore.dll 0x889800b0`.
   - `appleagxwddm.cat` (SHA-256 `0a32628ab46f`, `Inf2Cat /os:10_GE_ARM64` 0 warnings/0 errors), `vulkan_asahi.dll` (`0b419381d63`), `dxvk_d3d11.dll`, `dxvk_dxgi.dll`, `asahi_d3dkmt_icd.json`, `AuroraD3D12*.dll`.
2. **All 10 AsiWin WDK Kernel Drivers + Usermode Tools (`/Volumes/w11-dev/drivers-build/wdk-signed/`):**
   | Driver / Binary | Version | SHA-256 (prefix) | Live M2 vs Build Status |
   |---|---|---|---|
   | `AppleAns.sys` | `1.0.0.8` | `f3c05478b861` | **LIVE VERIFIED (M2)** — internal ANS2 NVMe boot |
   | `AppleAudio.sys` | `1.0.0.15` | `ccc458fdc11c` | **LIVE VERIFIED (M2)** — 4× SN012776 Q31 DSP + CS42L84 + 3-mic AOP (`PASS` in `asiwin_diag`) |
   | `AppleWlanBt.sys` | `1.0.0.22` | `4f16a1da9e06` | **LIVE VERIFIED (M2)** — BCM4387 Wi-Fi 6E (`11` live BSS scan `PASS`) |
   | `AppleBt.sys` | `1.0.0.19` | `817610d421e8` | **LIVE VERIFIED (M2)** — Bluetooth 5.3 (`PatchRAM` + `HCI Reset` `PASS`) |
   | `AppleAgx.sys` | `1.0.0.10` | `3e98da4de4ba` | **LIVE VERIFIED (M2)** — KMDOD 2D fallback (`ACPI\APG08112`) |
   | `AppleCamera.sys` | **`1.0.0.10`** | `c98c17a8810c` | **INSTALLED ON M2 (`oem38.inf`), 14/14 ASan PASS** — fixes T8112 `PMGR1+0x4018` (`ps_isp_fe`) power-on before reading `ISP_ASC_VERSION (0x22B800000)` (live-proven via EL2 `0x300->0x3FF` -> `0x000C1090` -> `Status=OK Problem=0`!) + `0x4020` `min-state=4` |
   | `AppleInput.sys` | **`1.0.0.12`** | `d983267f39ec` | **LIVE VERIFIED (M2)** — `Problem=0`, `--fn-mode mac/standard` JSON OK, kbd/trackpad/ALS/lid |
   | `ApplePower.sys` | **`1.0.0.18`** | `44bb7efdc366` | **LIVE VERIFIED (M2, `oem39.inf`), 25/25 ASan PASS** — S0ix (`Standby S0 Low Power Idle Network Connected`), MagSafe LED `ACLC` (`green`/`auto` LIVE OK), ACPI CPPC Event ID 55 (`2424/3492/660 MHz`, live HW `PCPU_PSTATE=P6 1452 MHz`!), passive CPPC coexistence + T8112 `P17=3492 MHz`; *(Note: `--charge-limit 80` returned `err=23` on System FW 27.0 — probe live SMC `CH*` keys on next M2 boot)* |
   | `AppleMedia.sys` + `AppleMediaMft.dll` | **`1.0.0.2`** | `d03a061d6f6b` / `00b35cc90dfb` | **LIVE VERIFIED (M2)** — `ACPI\APM08112\0 Problem=0`, `\\.\AppleMedia` Caps `SoC=0x8112 avd_ver=4`, `AppleMediaMft.dll` COM registered |
   | `AppleAne.sys` | **`1.0.0.1`** | `b180e5731206` | **LIVE VERIFIED (M2)** — `ACPI\APN08112\0 Problem=0`, `\\.\AppleAne` Caps `H14 16c 15.8 TOPS 32768 KiB SRAM` |
   | `AsiWinAgent.exe` | `1.1.1+` | staged `C:\AsiWin\` | **LIVE VERIFIED (M2)** — 4.88–5.5 MiB/s VLink, `--magsafe-led`, `--fn-mode`, `--charge-limit-status`, rejects invalid flags |
   | `asiwin_diag.exe` | Wave 32 | `0cde3cbee980` | **LIVE VERIFIED (M2)** — `--gpu-wddm` **`PASS=5 WARN=0 FAIL=0`** on `0.1.876.0` |

---

## 3. Immediate Next Step on Live MacBook Air M2 (`main` Branch)

1. Cold-boot MacBook Air M2 into `m1n1-dev`, chainload `m1n1 86f9261`, and boot `--agx-wddm`.
2. Over VLink (~1 s): upload `AppleAgxWddm 0.1.877.0` + `AuroraD3D11Triton.dll` + `AppleAgxWddm.inf` + `appleagxwddm.cat` -> `pnputil /add-driver ... /install`, clean duplicate `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` entries down to the single active `DriverStore` `asahi_d3dkmt_icd.json`, set `AgxwFirstDrawAll=0x4631334A`, flush `C:`, and do 1 cold boot into `0.1.877.0`.
3. Live-verify on `0.1.877.0`:
   - Fullscreen `2560×1664` Windows 11 desktop renders immediately (zero frozen boot spinner, zero `dwmcore.dll 0x889800b0` crashes!).
   - **`aurora-offscreen-test.exe`** -> `pass code=0` (first pixel-exact real M2 `G14G` 3D shader render!).
   - **`d3d11_render_verify.exe`** -> pixel-exact DirectX 11 hardware render `BGRA=(191,128,64,255)`!
   - Then enable `AgxwFirstDrawUmd=0x4631334A` + `AgxwFirstDrawPresent=0x4631334A` and verify real GPU-accelerated `dwm.exe` desktop animations!
   - Measure live CPPC PerfMon with `Get-Counter -SampleInterval 1 -MaxSamples 2` (idle `600–660 MHz` vs load `3492 MHz`), probe live System FW 27.0 SMC `CH*` keys for 80% charge limit, and test lid-closed S0ix power drain (`< 1 W`).
4. Sync `/Volumes/w11-dev/l4-stage/wdk-signed/` and `/Volumes/Samsung SSD/AsiWin-M2-Installer/`, push to GitHub with green CI, and finally pack the standalone boot image + 3rd Startup Options entry ("Windows 11" with logo).

---

## 4. Parallel M4 Family (`T8132` / `T6040` / `T6041`) Development Track (`m4` Branch)

- Isolated worktrees (zero interference with `main` M2):
  - Repo: `/Volumes/w11-dev/w11-m4` (branch `m4`)
  - EL2 Hypervisor: `/Volumes/w11-dev/m1n1/m1n1-m4` (branch `m4-family`)
  - Borealis Glass: `/Volumes/w11-dev/borealis-build/Glass-m4` (branch `asiwin-m4-g16`)
- Incorporates clean-room hardware lessons from M2 live bring-up + `OpenBootProject/OpenBoot` (strictly respecting MIT / `BSD-2-Clause-Patent` vs OpenBoot `GPL-2.0-or-later`). See `docs/M4_FAMILY_REPOS_AND_BUILD_GUIDE.md` and the active M4+M2 Master Plan artifact.
