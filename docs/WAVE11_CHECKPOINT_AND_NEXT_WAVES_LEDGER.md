# AsiWin M4 — Wave 11 Frozen Checkpoint & Ordered Wave 12–14 Rollout / Debug Ledger

> **Purpose:** Permanent engineering checkpoint freezing the exact Wave 11 baseline before Wave 12 (Thin-EL2 Security, DMA/ANS2 Isolation, BitLocker, Measured Boot, A/B Rollback, Blackbox), Wave 13 (Apple M4 `FEAT_NV2` Nested Hyper-V / VBS / HVCI / WSL2), and the Overhauled Zero-Error Installer (Upfront Profile A/B + Windows Account + Unattended Setup).
> **Rule:** Deploy and debug on live MacBook Air M4 hardware **strictly in order (Stage 0 → Stage 1 → Stage 2 → Stage 3 → Stage 4 → Stage 5 → Stage 6)**. Never skip a stage exit gate.

---

## Post-Checkpoint Progress Addendum (2026-12-15..16, up to `f107c09`)

Immediately following the frozen Wave 11 checkpoint (`27de999` / `083d397`), the following milestones landed and were verified on Apple M4 (`T8132`, `Mac16,13`):

- **Platform ABI SSOT & 23 Automated Contract Checks:** Added `specs/platform_abi.json` + `tools/gen_platform_abi.py` (4 synced UEFI/WDK/EL2/Python targets) and expanded `tools/verify_specs.py` from 18 to **23** checks (Checks 19–23 covering HVC collision/parity, ABI codegen sync, UEFI TPM2/Secure Boot DSC↔FDF parity, Wave 12 EL2 security & `ASISIG00`, and Wave 13 `FEAT_NV2` coexistence).
- **Wave 12 P1–P3 (`hypervisor/el2_security/`):** Implemented and integrated all 6 freestanding EL2 security modules (`ans_firewall`, `vault`, `dma_wx`, `ftpm_bitlocker`, `nvram_auth`, `blackbox_ab`), including the **compacted virtual GPT** (`1bae415`) inside the ANS2 EL2 LBA-firewall, 64 MiB `ASIWIN_EL2_VAULT`, Vault-backed persistent fTPM 2.0 + BitLocker/Measured Boot, Authenticated UEFI NVRAM (`HVC 0xC6000040`), 4 MiB RAMOOPS Blackbox (`HVC 0xC6000041`), and Ed25519 A/B slot rollback (`HVC 0xC6000042`).
- **Wave 13 `FEAT_NV2` (`bc2ff3f`):** Implemented `hypervisor/el2_security/nv2_nested/` (`VNCR_EL2`, 16 KiB/4 KiB shadow Stage-2 with `VMID 0` strictly reserved for AGX UAT TLBI, hardware `ICH_LR` mux, nested timers, `HVC 0xC6000043`) and **live-booted on Apple M4 (`T8132`)**.
- **6-Step Profile A/B + Unattended Account Installer (`fc68de4`):** Shipped the overhauled SwiftUI macOS installer with upfront Profile A (`gaming_wx`) / Profile B (`security_nv2`) selection, unattended Windows account/locale configuration (non-`Codable` `RedactedSecret` password handling), 64 MiB `ASIWIN_EL2_VAULT` initialization, and `AsiWinHealthSvc.ps1`-gated `ASIWIN_TMP` reclaim.
- **Driver & Live M4 Updates:** Landed **`AppleAns 1.0.0.13`** (Split Prepare/Doorbell missed-IRQ fix) and **`ApplePower 1.0.0.27`** (CPPC v3 & clean PMU power-off), alongside live-verified M4 `AppleAgxWddm 0.1.895.14` (+ 8 Mesa UMDs), `AppleAne 2.0.7.2`, `AppleIsp 1.0.0.22`, and `AppleAudio 1.0.0.33`.
- **Quiet `RELEASE` UEFI Fix (`f107c09`):** Added `-fno-jump-tables` in `firmware/AsiWinPkg/AsiWinPkg.dsc`, **resolving the `RELEASE` UEFI XIP PrePi Data Abort** and achieving a **`14.5 s` cold boot with `PNP_ERRORS=0`** on M4 `T8132` — **superseding the historical "never `-b RELEASE`" warning in §2 #4 below.**

---

## 1. Frozen Wave 11 Baseline (Exact Commits, Tags & Artifacts)

| Repository | Branch | Exact Commit SHA | Baseline Tag | Status |
|---|---|---|---|---|
| `w11` (main repo) | `main` | `27de999` | `wave11-baseline` (tagged) | Built, verified (`verify_specs` 18/18, `pytest` 213/213, `AsiWinInstallerCoreTests` 32/32) |
| `m1n1-m4-wt-dcp` (`$W11_DEV/m1n1/m1n1-m4-wt-dcp`) | `m4-dcp` | `4f11299` | tag `wave11-baseline` on `$W11_DEV` | Cross-compiled (`m1n1.bin`, `m1n1.macho`), 6/6 host suites PASS (>45k assertions) |
| `Glass-m4` (`$W11_DEV/borealis-build/Glass-m4`) | `asiwin-m4-g16` | `a6861e4` | tag `wave11-baseline` on `$W11_DEV` | `AppleAgxWddm 0.1.895.12` + `AppleDisplay` + `AppleAne 2.0.7.2`, all host+ASan/UBSan PASS |
| `mesa-m4-latest` (`$W11_DEV/borealis-build/sources/mesa-m4-latest`) | `asiwin-m4-g16-latest` | `acb8d154df3` | tag `wave11-baseline` on `$W11_DEV` | 8/8 ARM64/ARM64EC/ARM64X DLLs built, `shasum -c` OK, >40k assertions PASS |

### Ready-to-Deploy Wave 11 Bundle (`$W11_DEV/m4-stage/wave11-bundle/`) — **DO NOT OVERWRITE!**
- `asiwin-t8132-boot-wave11.bin` (`explicit_win_flags = 0x01cf13bf`)
- `asiwin-t8132-boot-wave11-directicc.bin` (`explicit_win_flags = 0x03cf13bf` — adds `HV_WIN_FLAG_VGIC_DIRECT_ICC` bit 25)
- `agx_0189512_pkg.zip` (45 MB — `AppleAgxWddm 0.1.895.12` + 8 Mesa DLLs + `.cat`, all SHA-256 `Valid`)
- `ane_2072_pkg.zip` (72 KB — `AppleAne 2.0.7.2` + `ane-test.exe` + `.cat`, all `Valid`)
- `sysdrivers_wave11_signed.zip` (650 KB — all 9 local WDK drivers: `ApplePower 1.0.0.26`, `AppleAns 1.0.0.12`, `AppleWlanBt 1.0.0.36`, `AppleBt 1.0.0.25`, `AppleAudio 1.0.0.33`, `AppleInput 1.0.0.19`, `AppleMedia 1.0.0.8` + `AppleMediaMft`, `AppleCamera 1.0.0.18`, `AppleAne 1.0.0.9`)
- `SHA256SUMS.txt`

---

## 2. Critical Nuances & Hard Invariants (NEVER Forget During Live Bring-Up or Wave 12+ Integration)

### Hardware & Target Safety
1. **Target M4 Machine:** MacBook Air 15" M4 (`Mac16,13`, `T8132`, `J715`, 6E+4P = 10 cores, 10-core G16G GPU, 12MP IMX958 ISP17 camera, H16 16-core ANE, 2880×1864@60Hz Display P3 panel, Windows 11 ARM64 `10.0.26300.9457`).
2. **Untouchable Partitions & Hardware:**
   - NEVER touch `<external-game-volume>` (secondary user data / game library & `pagefile.sys` volume).
   - NEVER touch macOS APFS (`Macintosh HD`, Preboot, ISC, Recovery) or `ASIWIN_EL2_VAULT`.
   - NEVER touch M2 test ports or tethered USB-C host Port 0 (`skip_mask = 1u << tether_port`).
3. **Remote Control Discipline (Live M4):**
   - Always upload a staged `.ps1` file and execute via `powershell -NoProfile -ExecutionPolicy Bypass -File ...` — NEVER pass inline pipes `|` through `asiwin_win_ctl.py exec`.
   - NEVER run concurrent `asiwin_win_ctl.py` connections on port `9253`.
   - Keep `<local-wdk-vm>` **STOPPED** whenever not actively compiling/signing WDK drivers.

### Build, ABI & Kernel Invariants
4. **UEFI Target Rule *(Superseded by `f107c09` — see Addendum above)*:** At the frozen Wave 11 checkpoint, T8132 UEFI was built with `-b DEBUG` pending release-mode XIP PrePi validation. **`f107c09` resolved the `RELEASE` XIP PrePi Data Abort (`-fno-jump-tables` in `AsiWinPkg.dsc`), so Quiet `RELEASE` builds (`14.5 s` cold boot, `PNP_ERRORS=0`) are now validated and recommended for standalone M4 boots.**
5. **WDDM / Kernel Hard Limits:**
   - Zero FPU/NEON tokens (`float`/`double`) and zero banned C string calls across all kernel `.c` files.
   - `AppleAgxWddm`: `linked-kernel-stack < 0x2000` (Wave 11: `0x1f60`), `HAL.dll` + `ntoskrnl.exe` imports only, `sizeof(AGXW_ADAPTER) == 0x5d540`, `sizeof(_APPLE_DISPLAY_DEVICE)` unchanged, `AGXW_MAX_READ_RANGES_PER_SUBMIT == 256u` wire ABI unchanged.
   - `AppleDisplay`: Check 3B 6 ms transit-race guard + 4 ms early-unblock MUST preserve Wave 10B 0-timeout on `B0->B0` (`ConsecutiveSameAllocCount`).
   - `AppleAne`: `linked-kernel-stack = 0x1350 < 0x2000`, `DxgkCbQueueDpc` strictly outside DIRQL (`0xB8` eliminated).
6. **Hardware Reality Verified in Audit (Correcting Older Notes):**
   - **No AP access to Apple SEP RNG/keys** under bare-metal `kmutil --raw` (only mechanical Touch ID button via SMC). Wave 12 fTPM uses **NIST SP 800-90A HMAC-SHA256-DRBG** (seeded via ARMv8.5 `RNDR`/`RNDRRS` if present + `CNTPCT_EL0`/PMU jitter + machine seed) + **HKDF-SHA256** (`ECID` + `die-id` + `board-id` + `/serial-number`) + **ChaCha20-Poly1305 AEAD** sealed to `ASIWIN_EL2_VAULT`.
   - **Canonical fTPM CRB MMIO base is `0x0F4000000`** (5 localities, `0x5000` bytes, `Control Area` at `+0x40`, `Data Buffer` at `+0x80` size `0xF80`) — NOT `0xF4010000`.
   - **Apple M4 DOES implement CPU-side GICv3 `ICH_LR0..7_EL2`** (proven by Wave 11 Direct ICC `0x03cf13bf`) — Wave 13 `FEAT_NV2` traps L1 `ICH_*_EL2` and hardware-multiplexes L1's virtual `vICH_LR*` directly onto real M4 `ICH_LR0..7_EL2`!
   - **Apple M4 hardware Stage-2 only supports 16 KiB granules**, whereas Windows `hvax64.exe` emits 4 KiB L1→L2 tables — Wave 13 `hv_win_nv2_s2` handles 4 KiB sub-page W^X splits via fault-and-flip tracking while strictly reserving **`VMID 0`** exclusively for AGX UAT TLBI.
   - **Historical Residual Bugs Fixed in Wave 12:**
     - `0xC6000039` HVC collision (`AsiWinNvVarsFormat.h` collided with `HV_WIN_HVC_CAM_CTRL`) → moved to `0xC6000040` (`HV_WIN_HVC_NVRAM`), enforced by `verify_specs.py` Check 19.
     - `hv_win_vgic.h` 36-bit GICD/GICR mismatch (`0x0F0000000` vs `asi_acpi.h` `0x0000000F00000000`) — track and fix when touching `m1n1-m4-wt-dcp`.
     - `PSCI SYSTEM_RESET2` (`0x84000012`/`0xC4000012`) tethered/standalone asymmetry & `HV_SMCCC_VERSION` (`0x00010001` vs `0x00010002`) — fix cleanly in `m1n1-m4-wt-dcp`.
     - 4 minor `AppleAgxWddm` WHQL advisories in `Glass-m4` (`/RELEASE` PE checksum + 3 optional UMDs in INF) — fix on `$W11_DEV` before WHQL submission.

---

## 3. Canonical Wave 12–13 HVC, Flag & Boot Profile Allocations

All values are generated from the single source of truth `specs/platform_abi.json` (`tools/gen_platform_abi.py --check`):

### New HVC IDs (`0xC6000040..0xC6000043`)
| HVC ID | Name | Subsystem | Security Boundary |
|---|---|---|---|
| `0xC6000039` | `HV_WIN_HVC_CAM_CTRL` | Camera ISP (ONLY) | Collision with `AsiWinNvVarsDxe` permanently removed |
| `0xC6000040` | `HV_WIN_HVC_NVRAM` | EL2 Authenticated UEFI NVRAM | EL2-private store sealed to `ASIWIN_EL2_VAULT`, locked at `EndOfDxe` |
| `0xC6000041` | `HV_WIN_HVC_BLACKBOX` | Crash-Only RAMOOPS Flight Recorder | Outbound read-and-wipe ONLY, zero inbound control, zero secrets |
| `0xC6000042` | `HV_WIN_HVC_BOOT_HEALTH` | A/B Slot Health Confirm & Status | Confirms active slot (`BOOT_HEALTHY`), disarms 120 s boot WDT |
| `0xC6000043` | `HV_WIN_HVC_NV2_CTRL` | Wave 13 `FEAT_NV2` Capability/Status | Read-only profile/capabilities + nested status telemetry |

### New 64-bit `HV_WIN_FLAG_*` Bits (`28..34`, Wave 11 Bits `0..27` Frozen)
| Bit | Hex | Macro | Purpose |
|---|---|---|---|
| `28` | `0x0000000010000000` | `HV_WIN_FLAG_THIN_EL2_WX` | Thin-EL2 Stage-2 `W^X` guest kernel code protection |
| `29` | `0x0000000020000000` | `HV_WIN_FLAG_NV2_NESTED` | Wave 13 Apple M4 `FEAT_NV2` (`VNCR_EL2` + Shadow S2 + `ICH_LR` mux) |
| `30` | `0x0000000040000000` | `HV_WIN_FLAG_NV2_VBS` | Advertise nested EL2 VBS/HVCI/WSL2 capability (requires WHQL for HVCI) |
| `31` | `0x0000000080000000` | `HV_WIN_FLAG_NVRAM_AUTH` | EL2-backed authenticated UEFI NVRAM (`0xC6000040`) |
| `32` | `0x0000000100000000` | `HV_WIN_FLAG_ANS_LBA_FIREWALL` | TOCTOU-safe ANS2 EL2 LBA-firewall + SART guest-RAM lock |
| `33` | `0x0000000200000000` | `HV_WIN_FLAG_DMA_DART_LOCKDOWN` | USB & PCIe DART guest-RAM translation (replaces `BYPASS_DART`) |
| `34` | `0x0000000400000000` | `HV_WIN_FLAG_BLACKBOX_RAMOOPS` | 4 MiB RAMOOPS crash-only flight recorder (`0xC6000041`) |

### Two User-Selectable Installer Profiles (Chosen BEFORE Installation)
1. **Profile A — Gaming / Maximum Performance (`gaming_wx`):**
   - `explicit_win_flags`: Wave 11 base (`0x01cf13bf` or Direct ICC `0x03cf13bf`) | `THIN_EL2_WX` | `NVRAM_AUTH` | `ANS_LBA_FIREWALL` | `DMA_DART_LOCKDOWN` | `BLACKBOX_RAMOOPS` (`0x0000000793cf13bf`).
   - Windows BCD: `hypervisorlaunchtype off`, `vsmlaunchtype off`.
   - 100% native gaming FPS + full macOS isolation + BitLocker + Secure Boot + EL2 `W^X` kernel code protection.
2. **Profile B — Security + Dev / Native VBS, HVCI & WSL2 (`security_nv2`):**
   - `explicit_win_flags`: Profile A | `NV2_NESTED` | `NV2_VBS` (`0x00000007f3cf13bf`).
   - Windows BCD: `hypervisorlaunchtype auto`, `vsmlaunchtype auto` (when WHQL-signed; `off` on test-signed Tier-B to prevent `0x7B` BSOD on `AppleAns.sys`), PLUS automatic rescue entry `{asiwin-thin-el2}` with `hypervisorlaunchtype off`.
   - Full native Microsoft Hyper-V, VBS/HVCI, Core Isolation, and WSL2 (~5–15% CPU/latency trade-off in CPU-bound games).

---

## 4. Ordered Live Deployment & Debugging Runbook (Execute Strictly In Sequence!)

| Stage | What Gets Deployed & Tested | Hardware / Disk Prerequisite | Exact Exit Gate Before Moving To Next Stage |
|---|---|---|---|
| **Stage 0 — Wave 11 Live Verification** | Deploy untouched `$W11_DEV/m4-stage/wave11-bundle/` (`asiwin-t8132-boot-wave11.bin`, `agx_0189512_pkg.zip`, `ane_2072_pkg.zip`, `sysdrivers_wave11_signed.zip`) onto MacBook Air M4 | `$W11_DEV` + MacBook Air M4 | 3D D3D11/Vulkan game workloads render cleanly + fast FPS + shader cache hits + zero tearing; WinUI tray hover `80/80 MATCH`; Camera live color; 10-bit P3 + smooth brightness; ANE `2.0.7.2` runs real workload; web video playback with no black screen; AC/DC battery updates live; clean Shutdown (full power-off) & Restart; test `wave11-directicc.bin` (`0x03cf13bf`) |
| **Stage 1 — External Workspace Wire-Up (`m1n1` + `edk2` + `Glass-m4`)** | Tag `wave11-baseline` in `m1n1-m4-wt-dcp`, `Glass-m4`, `mesa-m4-latest`; drop `w11/hypervisor/el2_security/` C modules into `m1n1-m4-wt-dcp/src/hv/`; fix 36-bit GICD & `SYSTEM_RESET2`; rebuild UEFI via `build_uefi.sh --soc t8132 --hvc --secure-boot RELEASE` (or `DEBUG`); fix 4 `AppleAgxWddm` WHQL advisories in `Glass-m4`; pack `wave12-p1/p2/p3` & `wave13-nv2` bundles into separate `$W11_DEV/m4-stage/wave12-*` dirs | External dev volume (`$W11_DEV`) | `verify_specs.py --strict-manifest` 23/23 PASS with zero skipped external checks; `prepare_whql_submission.py --audit --include-wddm` 0 errors / 0 advisories; all C/Python/Swift suites PASS |
| **Stage 2 — Wave 12 Phase 1 Live Test (DMA + ANS2 LBA-Firewall + Vault + W^X)** | Boot `wave12-p1-dev` on M4 with `ASIWIN_EL2_VAULT` (64 MiB) created; run live `evil_guest_test` probe & NVMe benchmark | MacBook Air M4 | Windows boots cleanly; `CrystalDiskMark` / `AppleAns` >= 95% of Wave 11 throughput; guest reads/writes to macOS APFS, Recovery, Vault, GPT headers, SART, and EL2 DMA are 100% blocked; zero GPU/USB/Wi-Fi regressions |
| **Stage 3 — Wave 12 Phase 2 Live Test (BitLocker + fTPM 2.0 + Measured Boot + Secure Boot)** | Boot `wave12-p2-dev` (`--secure-boot`, `AsiWinTpm2ConfigDxe` active, `HVC 0xC6000040` auth NVRAM, Vault-backed fTPM) | MacBook Air M4 | `tpm.msc` Ready; `Confirm-SecureBootUEFI == True`; TCG2 Event Log shows PCR `0/2/4/7`; **BitLocker encrypts `C:` & auto-unlocks across 5 cold reboots**; tampered `boot.bin` triggers BitLocker Recovery; optional user Startup PIN works |
| **Stage 4 — Wave 12 Phase 3 Live Test (A/B Rollback + Blackbox + `BETA` Lockdown)** | Boot `BETA` profile (zero `uartproxy`, Ed25519-signed `slot_a`/`slot_b`, 4 MiB RAMOOPS Blackbox `0xC6000041`, `AsiWinHealthSvc` `0xC6000042`) | MacBook Air M4 | Deliberately broken `Slot B` auto-rolls back to `Slot A` after 3 strikes without touching macOS/1TR AND produces `asiwin-diag-report.zip` containing RAMOOPS crash trace |
| **Stage 5 — Wave 13 Live Test (`FEAT_NV2` Profile B)** | Switch to Profile B (`security_nv2`) via `asiwin_profile_switch.ps1` / boot menu; test Hyper-V, WSL2, Core Isolation / VBS, and switching back to Profile A | MacBook Air M4 | `msinfo32` shows VBS/Hyper-V running in Profile B; WSL2 boots Ubuntu; GPU UAT `VMID 0` unaffected; switching back to Profile A restores 100% Wave 11 3D FPS |
| **Stage 6 — Unified Installer Clean Install & `PROD` Release** | Build DMG (`installer/scripts/build_dmg.sh`); perform clean end-to-end install choosing Profile + Username + Password/Locale; verify zero OOBE/WinPE/Specialize/BitLocker errors; public open-source release → Open-Source EV / Microsoft Attestation WHQL signing (`testsigning off`) | MacBook Air M4 | Unattended install reaches desktop with chosen user + zero manual OOBE/SpBcd/localization errors + `AsiWinHealthSvc` PASS + safe `ASIWIN_TMP` reclaim |

---

## 5. Locked Decisions Ledger
1. **BitLocker UX:** Seamless TPM-only auto-unlock (`PCR 7+11`) by default; Startup PIN is user-optional in Windows BitLocker settings; OOBE sets `PreventDeviceEncryption=1` whenever `ASIWIN_EL2_VAULT` is absent so Win11 24H2+ never silently bricks on ephemeral RAM fTPM.
2. **Driver Signing:** Ship 100% WHQL-ready DCH packages + custom Secure Boot PKI in `BETA`, then transition cleanly to Microsoft Attestation / Open-Source EV signing (`testsigning off`) after public open-source release.
3. **Profiles in Installer:** Upfront choice BEFORE installation between **Profile A (Gaming / Performance — Thin-EL2 `W^X`)** and **Profile B (Security + Dev — `FEAT_NV2` Native VBS/HVCI/WSL2)**, plus upfront Windows **Username**, optional Password (never leaked to JSON/traces), Computer Name, Locale/Keyboards, and zero-error unattended setup.
