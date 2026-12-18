# AsiWin — Wave 32 & Block 2 Complete Session State & Handoff Runbook

> **[Historical Archive — M2 Wave 32 Snapshot (2026-12-08)]**
> This document is preserved as a historical M2 Wave 32 engineering snapshot from 2026-12-08. For current **Wave 11–13 Apple M4 (`T8132`) + M2 (`T8112`)** live status, driver versions, Wave 12 EL2 security, Wave 13 `FEAT_NV2`, and Quiet `RELEASE` UEFI (`HEAD f107c09`), see [`README.md`](../README.md), [`docs/REMAINING_HW_SW_MATRIX.md`](./REMAINING_HW_SW_MATRIX.md), and [`docs/WAVE11_CHECKPOINT_AND_NEXT_WAVES_LEDGER.md`](./WAVE11_CHECKPOINT_AND_NEXT_WAVES_LEDGER.md).
>
> **Snapshot Date:** 2026-12-08 (Wave 32 + Block 2 live-verified on M2; `AppleAgxWddm 0.1.877.0`, `ApplePower 1.0.0.18`, `AppleCamera 1.0.0.10` built & SHA-256 signed; parallel `m4` branch & worktree active)  
> **Purpose:** Historical self-contained resume snapshot for MacBook Air M2 (`Mac14,2` / `T8112`) Wave 32 bring-up.  
> **Engineering Honesty Rule:** Every component below explicitly distinguishes **LIVE VERIFIED ON REAL M2 SILICON** vs **BUILT / UNIT-TESTED / WDK-SIGNED (AWAITING LIVE HW VERIFICATION)** vs **FUTURE / BLOCKED**.

---

## 1. Target Hardware, Disk Protection & Non-Negotiable Constraints

### 1.1 Primary Live Hardware Target
- **Machine:** Apple MacBook Air 13" M2 (`Mac14,2` / `J413` / `T8112`, 8-core: 4× E-cores + 4× P-cores, 16 GiB unified RAM / ~15.1875 GiB guest RAM, 256 GB internal 4Kn ANS2 NVMe SSD).
- **OS Installed Natively on Internal NVMe:** Windows 11 Pro ARM64 (`26300.9457`), test-signing enabled, running bare metal under our unified EL2 hypervisor (`m1n1` `win11-multi-soc`) + native EDK2 UEFI (`AsiWinPkg`).
- **Host Dev Environment:** Apple Silicon macOS host with `$W11_DEV` (external APFS dev workspace), `<local-wdk-vm>` (ARM64 WDK `10.0.28000.0` + VS2022 BuildTools), and USB-C tether to M2 Port 0 (`/dev/cu.usbmodem*1` = m1n1 uartproxy, `/dev/cu.usbmodem*3` = VLink CDC).

### 1.2 Protected Partitions & Safety Rules (NEVER VIOLATE)
1. **macOS (`Macintosh HD`, `disk0s1/2/8`, Apple Full Security):** NEVER modify, erase, or resize without explicit user confirmation and dry-run reserve checks.
2. **Asahi `m1n1-dev` (`disk0s4/5`, ESP GUID `<REDACTED-ESP-GUID>`):** Keep 100% untouched throughout development as the guaranteed recovery tether.
3. **USB-C Port 0 Tether Protection (`skip_mask = 1u`):** In tethered mode (`!hv_win_standalone`), EL2 hard-refuses mapping `atc-phy0`/`atc0`/`usb-drd0`/`dart-usb0` and `[0x382000000..0x384000000)` so USB-C serial/VLink never drops.
4. **3rd Startup Options Boot Entry ("Windows 11" with Logo):** Explicitly deferred by user preference to the **END** of M2 hardware/software bring-up (see `docs/REMAINING_HW_SW_MATRIX.md` §6; note macOS 26+ hollow APFS stub findings in `docs/M4_FAMILY_REPOS_AND_BUILD_GUIDE.md`).
5. **NEVER run concurrent WDK builds** (single `<local-wdk-vm>`); ALWAYS strip stray `AppleBt.inf`/`applebt.cat` from `wdk-signed/AppleWlanBt/`.
6. **NEVER import `m1n1.setup` or `m1n1.hw.pmu`** in `bringup/*.py` (enforced by `verify_specs.py` Check 12).
7. **Kernel C Hygiene:** ZERO FPU types/instructions, ZERO banned calls, ZERO bare `_Static_assert` in MSVC kernel code (use project `C_ASSERT`/macro; enforced by Check 05).
8. **Public GitHub Privacy (`https://github.com/Nikita56792/asiwin`):** NEVER commit Apple/Microsoft proprietary firmware blobs, signing private keys, or real Mac serial numbers.
9. **Test Signing Certificate (`<local-wdk-vm>` `LocalMachine\My`):**
   - Subject: `CN=AsiWin Test Signing CA`
   - SHA-1 Thumbprint: `<LOCAL-TEST-CERT-THUMBPRINT>`
   - `signtool sign /fd SHA256 /sm /s My /sha1 <LOCAL-TEST-CERT-THUMBPRINT> <file>`

---

## 2. Exact Repository Commits & Built Artifacts Inventory

### 2.1 Git Repositories & Branches
| Repository | Path | Branch | HEAD Commit | Status |
|---|---|---|---|---|
| **AsiWin Main Repo** | `<repo-root>` | `main` (`m4` worktree at `$W11_DEV/w11-m4`) | Wave 32 + M2 `0.1.877.0` checkpoint | `verify_specs.py` **18/18 PASS**, `0` privacy leaks, `76/76 pytest`, `25/25 Swift` |
| **EL2 Hypervisor (`m1n1`)** | `$W11_DEV/m1n1/unified-m1n1-win` | `win11-multi-soc` (`win11-m4` worktree at `../unified-m1n1-win-m4`) | **`86f9261`** (`WFI_MODE(2)` active-S0 `_LPI` safety + `bhl` CPU0 poll + clean DWC3 VLink) | Exported to `patches/m1n1/asiwin-el2-hypervisor.patch` |
| **Borealis Glass (`AppleAgxWddm` + `AuroraD3D11Triton`)** | `$W11_DEV/borealis-build/Glass` | `asiwin-t8112-g14g` (`asiwin-m4-g16` worktree at `../Glass-m4`) | **`d2cc83f`** (`0.1.877.0`: slot 18 RW + direct-aperture linear CDD + `OpenAdapter10_2` DWM gate + `agx_event_drain` G14G + EL2 `0xF4008000` brightness) | Exported to `patches/glass/asiwin-t8112-g14g.patch` |
| **Aurora Mesa (`vulkan_asahi.dll` Honeykrisp 1.4)** | `$W11_DEV/borealis-build/sources/mesa` | `asiwin-t8112-g14g` | **`0b419381d63`** (clean tree) | Exported to `patches/mesa/asiwin-t8112-g14g-honeykrisp.patch` |

### 2.2 Firmware Images (Wave 32 + Block 2)
| Artifact | Exact Path | Size | SHA-256 (prefix) | Notes |
|---|---|---|---|---|
| **EL2 `m1n1.bin`** | `$W11_DEV/m1n1/unified-m1n1-win/build/m1n1.bin` | 5.3 MiB | `b29d45a2f0f0553b` | `86f9261`: 60 FPS shadow-FB, warm-AGX 288 KiB UAT snapshot, S0ix `HVC 0xC6000037` (ops 0..5), safe `WFI_MODE(2)` active-S0 `_LPI` + `bhl`-serialized CPU0 poll, SMC IRQ `502`, CPPC `0xF4009000` (`0x40` stride), Camera `HVC 0xC6000036`, `--media`/`--ane` SPI `719..722`, 4.88–5.5 MiB/s VLink |
| **EL2 `m1n1.macho`** | `$W11_DEV/m1n1/unified-m1n1-win/build/m1n1.macho` | 5.4 MiB | `4cc6aa0df1a86ace` | Use with `m2_live_l2.py chainload` |
| **UEFI T8112 (Wave 32)** | `$W11_DEV/edk2/out/ASI_WIN_EFI-t8112-hvc.fd` | 3.0 MiB | `071cf63dca0f1ea0` | `s0ix=true` (FADT bit 21 + `_LPI` + `PWRB` + `GED0` wake), 8× `_CPC` Rev 3 (`0xF4009000`, stride `0x40`, auto-fallback `CPPF`), `APG28112` AGX WDDM SSDT + 64 KiB AGBP pool fix, SMBIOS `3492/2424 MHz`, `CAM0`/`MED0`/`ANE0` |
| **UEFI T8112 (Wave 31 Backup)** | `$W11_DEV/edk2/out/ASI_WIN_EFI-t8112-hvc.wave31.fd` | 3.0 MiB | `eeb065c1946a79d7` | Proven live M2 fallback backup |
| **UEFI T8132 M4 (Wave 32)** | `$W11_DEV/edk2/out/ASI_WIN_EFI-t8132-hvc.fd` | 3.0 MiB | `d8a8fb0fd52ffeec` | Base M4 `T8132` EDK2 UEFI (expanded on `m4` branch) |
| **UEFI T6041 M4 Max (Wave 32)** | `$W11_DEV/edk2/out/ASI_WIN_EFI-t6041-hvc.fd` | 3.0 MiB | `dc5e28132cf3e559` | Wave 32 S0ix + 16× `_CPC` Rev 3 + SMBIOS `4512/2890 MHz` |
| **Trackpad MTP Firmware** | `$W11_DEV/images/firmware-pack/j413-vendorfw/tpmtfw-j413.bin` | — | — | Pass to `--mtp-fw` on `m2_live_l2.py boot-uefi` |

### 2.3 Signed Windows 11 ARM64 Driver Packages (`$W11_DEV/drivers-build/`)
1. **3D GPU WDDM + Full 8-File Borealis UMD Bundle (`$W11_DEV/drivers-build/apple-agx-wddm-full-signed/`):**
   - `AppleAgxWddm.sys` **`0.1.877.0`** (1.9 MiB, `379f7a6a0c48f985`): Glass `d2cc83f` — includes `4a217d7` (G14G V3 submit exemption + EL2 `0xF4008000` `WmiMonitorBrightness` fallback), `3d10ec6` (`agx_event_drain` `ntasi_agx_ver_g14_13_5` support), and `d2cc83f` (**`kT8112Table[18]` `0x23b3d0000` `readwrite=1, 0x4000u`** fixing `GFX-ASC` `agx_power` crash, `AgxwCddCopyLinearApertureFromGpuVaLocked` fixing frozen `2560×1664` boot spinner, and VSync/MPO fixes)!
   - `vulkan_asahi.dll` (52 MiB, `49f77b1793930171`): Mesa `0b419381d63` — Honeykrisp Vulkan 1.4.363 + 592-byte T8112 `params_blob_size` + `is_g14_wddm_bridge` allowing `HONEYKRISP_RT_DEVICE=1` on G14G v3..v5!
   - `AuroraD3D11Triton.dll` (196 KiB, `c4e201ac8a70dbfc`): Glass `d2cc83f` — looks up `Enum\ACPI\APG28112\0` first + **`OpenAdapter10_2` clean `dwm.exe` gate** (154/154 host checks + ASan/UBSan PASS; eliminates `dwmcore.dll 0x889800b0` crash loop when `AgxwFirstDrawUmd` is off)!
   - `dxvk_d3d11.dll` (5.2 MiB), `dxvk_dxgi.dll` (3.6 MiB), `asahi_d3dkmt_icd.json` (151 B), `AuroraD3D12.dll` (ARM64X), `AuroraD3D12_arm64.dll` (53 MiB), `AuroraD3D12_ec.dll` (54 MiB), `AppleAgxWddm.inf` (`12/08/2026,0.1.877.0`), `appleagxwddm.cat` (`0a32628ab46f9b1a`, `Inf2Cat /os:10_GE_ARM64` 0 errors/0 warnings, SHA-256 signed).
2. **All 10 AsiWin WDK Kernel Drivers + 3 Usermode Components (`$W11_DEV/drivers-build/wdk-signed/`):**
   | Driver / Binary | Version | Size | SHA-256 (prefix) | Live M2 vs Build Status |
   |---|---|---|---|---|
   | `AppleAns.sys` | `1.0.0.8` | 50,064 B | `f3c05478b86107d4` | **LIVE VERIFIED (M2)** — internal ANS2 NVMe boot |
   | `AppleAudio.sys` | `1.0.0.15` | 111,504 B | `ccc458fdc11ce671` | **LIVE VERIFIED (M2)** — 4× SN012776 Q31 DSP + CS42L84 + 3-mic AOP (`PASS`) |
   | `AppleWlanBt.sys` | `1.0.0.22` | 214,416 B | `4f16a1da9e06d50b` | **LIVE VERIFIED (M2)** — BCM4387 Wi-Fi 6E + 11 BSSs (`PASS`) |
   | `AppleBt.sys` | `1.0.0.19` | 94,096 B | `817610d421e8c0fb` | **LIVE VERIFIED (M2)** — Bluetooth 5.3 (`PASS`) |
   | `AppleAgx.sys` | `1.0.0.10` | 77,712 B | `3e98da4de4ba3ed5` | **LIVE VERIFIED (M2)** — KMDOD 2D fallback (`ACPI\APG08112`) |
   | `AppleCamera.sys` | **`1.0.0.10`** | 53,648 B | `c98c17a8810c270d` | `1.0.0.9` live-verified (`ACPI\APC08112\0`, `Problem=0 OK` after EL2 `PMGR1+0x4018` fix); **`1.0.0.10` WDK-SIGNED & installed (`oem38.inf`)** — temporary `PMGR1+0x4018` power-on for `ISP_ASC_VERSION` + `0x4020` `min-state=4` (14/14 ASan+UBSan PASS) |
   | `AppleInput.sys` | **`1.0.0.12`** | 71,056 B | `d983267f39ec91f6` | **LIVE VERIFIED (M2)** — `--fn-mode mac/standard/mac` OK, kbd, Caps LED, trackpad, ALS, lid |
   | `ApplePower.sys` | **`1.0.0.18`** | 106,384 B | `44bb7efdc3661161` | **LIVE VERIFIED (M2)** — S0ix (`Standby S0 Low Power Idle`), MagSafe LED `ACLC` green/auto, CPPC Event ID 55 (`2424/3492/660 MHz` + live `PCPU_PSTATE=P6` 1452 MHz), T8112 `P16=3408/P17=3492`, passive EL2 CPPC coexistence (25/25 ASan+UBSan PASS) |
   | `AppleMedia.sys` + `AppleMediaMft.dll` | **`1.0.0.2`** | 53,648 B / 151,440 B | `d03a061d6f6b0426` / `00b35cc90dfb4596` | **LIVE VERIFIED (M2)** — `ACPI\APM08112\0` `Problem=0`, `\\.\AppleMedia` H264/HEVC/VP9/Enc/ProRes + COM MFT registered (`PASS`) |
   | `AppleAne.sys` | **`1.0.0.1`** | 39,824 B | `b180e57312064096` | **LIVE VERIFIED (M2)** — `ACPI\APN08112\0` `Problem=0`, H14 16-core 15.8 TOPS SRAM 32 MiB (`PASS`) |
   | `AsiWinAgent.exe` | `1.1.1+` | 202,128 B | `in wdk-signed/AsiWinAgent/` | **LIVE VERIFIED (M2)** — 4.88–5.5 MiB/s VLink, `--charge-limit-status`, `--magsafe-led`, `--fn-mode`, rejects unknown CLI flags |
   | `asiwin_diag.exe` | Wave 32 | 237,968 B | `0cde3cbee980a88e` | **LIVE VERIFIED (M2)** — `--gpu-wddm` `PASS=5 WARN=0 FAIL=0` on `0.1.876.0` |

---

## 3. Live-Diagnosed M2 Root Causes Fixed in `0.1.877.0` / `1.0.0.18` / `1.0.0.10`

1. **`GFX-ASC` `agx_power` UAT Write Fault (`CLHE` crashlog @ `PA 0xbca914000`):** 250 µs after `DevCtrl Initialize`, `agx_power` executed `str w2, [0xffffffaf00138000 + 0x550]` (`PA 0x23b3d0550` PMP `SOC-DEV-PS-REQ`) and faulted because `kT8112Table[18]` in `agx_hwdata_iomap.c:114` had `readwrite = 0`. Fixed to `0x4000u, 0x4000u, 1` in `0.1.877.0` (`d2cc83f`).
2. **Frozen Black Boot Spinner (`15/15` fullscreen `2560×1664` CDD failures):** `AgxwExecuteCddPresentInternal` had no linear `GPU-VA -> direct-aperture` path (`source_va_route=TRUE, destination_fallback=FALSE`), failing stage 15 with `0xc00000bb` on every fullscreen desktop frame. Added `AgxwCddCopyLinearApertureFromGpuVaLocked` + VSync/MPO cookie fixes in `0.1.877.0` (`d2cc83f`).
3. **`dwmcore.dll 0x889800b0` Crash Loop:** `AuroraD3D11Triton.dll` returned `S_OK` from `OpenAdapter10_2` for `dwm.exe` and then `DXGI_ERROR_UNSUPPORTED` in `tritonCreateDevice`. Added `OpenAdapter10_2` `dwm.exe` gate in `0.1.877.0` (`d2cc83f`) for clean WARP fallback until `AgxwFirstDrawUmd` is enabled.
4. **Native Windows 11 Brightness Slider (`WmiMonitorBrightness`):** Added EL2 `0xF4008000` fallback in `AppleDisplay.c` without growing `sizeof(APPLE_DISPLAY_DEVICE)`; live-verified `100 -> 65 -> 85`.
5. **Dynamic CPU Frequency (`0.60–3.49 GHz`):** Windows Event ID 55 confirmed ACPI CPPC (`2424/3492/660 MHz`, 2 `_LPI` states) and live `PCPU_PSTATE = P6 (1452 MHz)`. Fixed `ApplePower 1.0.0.18` so `ApplePepTurboTimerFunc` yields `CLUSTER_PSTATE` to EL2 CPPC when unthrottled and expanded T8112 OPP table to `P17 = 3492 MHz`. Note: PowerShell `Get-Counter '\Processor Information(*)\% Processor Performance'` requires `-SampleInterval 1 -MaxSamples 2` to compute delta ratios.
6. **Camera External Abort (`ESR_EL2=0x92000010` at `0x22B800000`):** Fixed in `AppleCamera 1.0.0.10` by temporarily powering `PMGR1+0x4018` (`ps_isp_fe`) before reading `ISP_ASC_VERSION` and handling `0x4020` `min-state=4`.

---

## 4. Next Live M2 Verification Step (`0.1.877.0` 3D + DirectX 11 + Desktop)

1. Cold boot MacBook Air M2 into `m1n1-dev` -> `m2_live_l2.py chainload` -> `m2_live_l2.py boot-uefi --efi $W11_DEV/edk2/out/ASI_WIN_EFI-t8112-hvc.fd --flags 0x6018F --enable-tpm --tso --agx-wddm --media --ane --ram-gb max --timeout 45 --label wave32-agx877-3d`.
2. Upload & install `0.1.877.0` (`AppleAgxWddm.sys`, `AuroraD3D11Triton.dll`, `AppleAgxWddm.inf`, `appleagxwddm.cat`), deduplicate `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` to the single active `asahi_d3dkmt_icd.json`, flush `C:`, reboot cold once.
3. Verify:
   - Unfrozen fullscreen `2560×1664` desktop + Brightness (`65->85`) + Audio + `Get-Counter -SampleInterval 1 -MaxSamples 2` (`0.60–3.49 GHz`).
   - `C:\AsiWin\aurora-offscreen-test.exe --out C:\AsiWin\otest_877.txt --timeout-ms 15000` -> **`pass code=0`**.
   - Set `AgxwFirstDrawAll = 0x4631334A` -> `C:\AsiWin\d3d11_render_verify.exe` -> **`BGRA=(191,128,64,255)`**.
   - Enable `AgxwFirstDrawUmd = 0x4631334A` -> verify hardware-accelerated `dwm.exe`!

---

## 5. Companion Reference Documents
- `docs/SLEEP_MODERN_STANDBY_ARCHITECTURE.md` — Complete S0ix/DRIPS + CPPC v3 (`0xF4009000`) architecture.
- `docs/APPLE_NEURAL_ENGINE_NPU_ARCHITECTURE.md` — 16-core H14 ANE (`AppleAne 1.0.0.1`) driver & DART architecture.
- `docs/REMAINING_HW_SW_MATRIX.md` — Honest audit of Touch ID/SEP, Fn hotkeys, brightness, External DP, MagSafe/80% limit, VLink, and standalone 3rd boot entry checklist.
- `docs/EXTERNAL_DP_PORT1_BRINGUP_PLAN.md` — Hardware DCP brightness gates + staged Port 1 (`ATC1` + `DCPext0`) DisplayPort 1.4 plan.
- `docs/M4_FAMILY_REPOS_AND_BUILD_GUIDE.md` — Apple M4 (`T8132` / `T6040` / `T6041`) upstream repositories, hardware delta, OpenBoot macOS 26+ findings, and build guide.
