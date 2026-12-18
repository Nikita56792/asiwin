# Apple Silicon M4 (`T8132`) & M2 (`T8112`) — Native Windows 11 Pro ARM64 Hardware & Software Status Matrix

> **Audit Scope & Engineering Honesty Contract (Updated 2026-12-16, `HEAD f107c09`, Waves 11–13)**
> Every status, register address, ACPI HID, IOCTL code, driver version, and remaining gap below was verified directly against the repository at `HEAD f107c09` (`drivers/*/*.inf`, `specs/hardware_contracts.json`, `specs/platform_abi.json`, `hypervisor/el2_security/*`, `firmware/AsiWinPkg/*`, `installer/*`, and exported out-of-tree patches `patches/m1n1/asiwin-el2-hypervisor.patch`, `patches/glass/asiwin-m4-g16.patch`, `patches/mesa/asiwin-m4-g16-va-layout.patch`).
> Live bare-metal verification is reported strictly per silicon target: **Apple M4 (`T8132`, `Mac16,13` MacBook Air 15")** and **Apple M2 (`T8112`, `Mac14,2` MacBook Air 13")** are live-verified; **M4 Pro (`T6040`)** and **M4 Max (`T6041`)** remain staged/unbooted on physical silicon.

---

## 0. Current Stack Baseline (`HEAD f107c09` — Waves 11–13)

### 0.1 EL2 Hypervisor, UEFI & Wave 12–13 Security / Nested Virtualization

| Layer / Subsystem | Source / Patch Path | M4 (`T8132` / `Mac16,13`) | M2 (`T8112` / `Mac14,2`) | Key Capabilities & Verified Metrics |
|---|---|---|---|---|
| **EL2 Hypervisor (`m1n1` Windows Mode)** | `patches/m1n1/asiwin-el2-hypervisor.patch` | **Live-Verified (Wave 11–13)** | **Live-Verified (Wave 32+)** | 42-bit (`T8132`) / 36-bit (`T8112`) vGICv3 + zero-trap Direct ICC (`0x03cf13bf`), PSCI SMP, `HCR_EL2.TWI` WFE emulation (M4), CPPC v3 (`0x0F4009000`), SENR (`0x0F4008000`), CRB fTPM 2.0 (`0x0F4000000`), `VMID 0` AGX UAT isolation, 4.88–5.5 MiB/s USB-C VLink |
| **EDK2 UEFI (`AsiWinPkg`)** | `firmware/AsiWinPkg/` (`build_uefi.sh`) | **Live-Verified Quiet `RELEASE`** (`14.5 s` cold boot, `PNP_ERRORS=0`) | **Live-Verified** | `f107c09` (`-fno-jump-tables`) resolved `RELEASE` XIP PrePi Data Abort; `AsiWinTpm2ConfigDxe` + `Tcg2Dxe` Measured Boot; opt-in `--secure-boot` (4 MiB FD + `EnrollFromDefaultKeysApp`); `AsiWinNvVarsDxe` (`HVC 0xC6000040`); `AsiWinBlackboxDxe` |
| **Wave 12 EL2 Security & Isolation** | `hypervisor/el2_security/{ans_firewall,vault,dma_wx,ftpm_bitlocker,nvram_auth,blackbox_ab}/` | **Live-Verified (M4)** | **Built / Host-Verified** | TOCTOU-safe ANS2 EL2 LBA-firewall with **compacted virtual GPT** (`1bae415`), 64 MiB raw `ASIWIN_EL2_VAULT` (HKDF-SHA256 + ChaCha20-Poly1305), Vault-backed persistent fTPM 2.0 + BitLocker/Measured Boot, Authenticated UEFI NVRAM (`HVC 0xC6000040`), Thin-EL2 Stage-2 `W^X`, DART DMA lockdown, 4 MiB RAMOOPS Blackbox (`HVC 0xC6000041`), Ed25519 A/B slot rollback (`HVC 0xC6000042`) |
| **Wave 13 `FEAT_NV2` Nested Virtualization** | `hypervisor/el2_security/nv2_nested/` | **Live-Booted (M4)** | **Host-Verified** | `VNCR_EL2` vEL2 state machine, 16 KiB/4 KiB shadow Stage-2 MMU (`VMID 0` strictly reserved for AGX UAT TLBI), hardware `ICH_LR` mux, nested timers, `HVC 0xC6000043`, Profile B (`security_nv2`, `0x00000007f3cf13bf`) |

### 0.2 All 10 In-Repo ARM64 WDK Kernel Drivers (+ 3 Companion/Usermode Binaries)

| # | Driver / Binary | Source Path | INF `DriverVer` (`f107c09`) | Key ACPI / PCI IDs | Live Status (`T8132` M4 / `T8112` M2) |
|---|---|---|---|---|---|
| 1 | **`AppleAns.sys`** | `drivers/apple-ans/` | **`1.0.0.13`** | `ACPI\APPL0003`, `APPL8112`, `APPL8132`, `APPL6040`, `APPL6041` | **Live-Verified (M4 & M2)** — native internal 4Kn ANS2 NVMe boot, split-BAR + IOQ (`T8132`), Split Prepare/Doorbell missed-IRQ fix, EL2 LBA-firewall compatible |
| 2 | **`ApplePower.sys`** | `drivers/apple-power/` | **`1.0.0.27`** | `ACPI\APPL0006`, `APP08132`, `APP06040`, `APP06041`, `APPL0007`, `APPL0008`, `APPL000C`, `\\.\AsiWinLink` | **Live-Verified (M4 & M2)** — CPPC v3 coexistence, `skip_misc_440f8=true`, SMC battery/thermals/clean PMU power-off & restart, MagSafe LED `ACLC`, S0ix DRIPS, CD3217/ACE PD, VLink |
| 3 | **`AppleAudio.sys`** | `drivers/apple-audio/` | **`1.0.0.33`** | `ACPI\APPL0005`, `APA08112`, `APA08132`, `APA06040`, `APA06041` | **Live-Verified (M4 & M2)** — 4/6-speaker `SN012776` Q31 protection DSP, `CS42L84` 3.5 mm AUX, AOP 3-mic capture, P-core interrupt affinity |
| 4 | **`AppleWlanBt.sys`** | `drivers/apple-wlan-bt/` | **`1.0.0.36`** | `PCI\VEN_14E4&DEV_4425`, `DEV_4433`, `DEV_4434` (`Class=Net`) | **Live-Verified (M4 & M2)** — WiFiCx Broadcom `BCM4388` (M4) / `BCM4387` (M2) Wi-Fi 6E |
| 5 | **`AppleBt.sys`** | `drivers/apple-wlan-bt/win_bt/` | **`1.0.0.25`** | `PCI\VEN_14E4&DEV_5F69`, `DEV_5F71`, `DEV_5F72` (`Class=Bluetooth`) | **Live-Verified (M4 & M2)** — standalone BTHX PCIe Bluetooth 5.3 transport |
| 6 | **`AppleInput.sys`** | `drivers/apple-input/` | **`1.0.0.19`** | `ACPI\APPL0001`, `ACPI\APPL0004`, `HID_DEVICE_UP:0020` | **Live-Verified (M4 & M2)** — DockChannel MTP (M4) & SPI/MTP (M2) keyboard, Force Touch PTP, `--fn-mode`, Caps LED, ALS + Lid Hinge HID Sensors V2, P-core affinity |
| 7 | **`AppleCamera.sys`** | `drivers/apple-camera/` | **`1.0.0.18`** | `ACPI\APPL000B`, `APC08112`, `APC08132`, `APC06040`, `APC06041` | **Built / Signed (M2/M4)** — in-repo AVStream ISP KMDF driver (`Problem=0` on M2; on live M4, Glass `AppleIsp 1.0.0.22` drives live color streaming) |
| 8 | **`AppleMedia.sys` + `AppleMediaMft.dll`** | `drivers/apple-media/` | **`1.0.0.8`** | `ACPI\APPL000E`, `APM08112`, `APM08132`, `APM06040`, `APM06041`, `\\.\AppleMedia` | **Built / Loaded (M4 & M2)** — AVD (+HW AV1 on M4)/AVE/AJP/APR KMDF + DCH COM MFT registered; full live HW video decode pipeline still in progress |
| 9 | **`AppleAne.sys` + `AppleAneEp.dll`** | `drivers/apple-ane/` | **`1.0.0.9`** | `ACPI\APPL8900`, `APPL000F`, `APN08112`, `APN08132`, `APN06040`, `APN06041`, `\\.\AppleAne` | **Built / Loaded (M2/M4)** — in-repo KMDF `ComputeAccelerator` + `STUB_ACPI` / DART-ANE (`Problem=0` on M2; on live M4, Glass `AppleAne 2.0.7.2` runs real H16 NPU workloads) |
| 10 | **`AppleAgx.sys` (+ `AppleAgxVkIcd.dll`)** | `drivers/apple-agx/` & `apple-agx-vk/` | **`1.0.0.14`** | `ACPI\APPL0002`, `APG08112`, `APG08132`, `APG06040`, `APG06041` | **Live-Verified Fallback (M4 & M2)** — 2D Retina KMDOD fallback (+ Vulkan 1.3 ICD foundation); superseded in normal 3D mode by Borealis `AppleAgxWddm` |
| — | **`AsiWinAgent.exe` & `asiwin_diag.exe`** | `tools/win_agent/`, `tools/winpe_diag/` | `1.1.1+` / Wave 11+ | `\\.\AsiWinLink` (`0x880`–`0x884`) | **Live-Verified (M4 & M2)** — 4.88–5.5 MiB/s VLink fast-drain, `--power-status`, `--kbd-backlight`, `--fn-mode`, `--magsafe-led`, `--gpu-wddm` |

### 0.3 Borealis Glass 3-Driver Stack & 8 Mesa UMD DLLs

| Component | Source / Patch | Version (`f107c09`) | Target ACPI IDs / Files | Live Status |
|---|---|---|---|---|
| **Glass #1: `AppleAgxWddm.sys` (+ Direct DCP `AppleDisplay`)** | `patches/glass/asiwin-m4-g16.patch` (`asiwin-t8112-g14g.patch` for M2) | **`0.1.895.14`** live on M4 (`0.1.895.13` in exported M4 patch; `0.1.877.0+` M2 track) | `ACPI\APG28132`, `APG26040`, `APG26041`, `APG28112` | **Live-Verified (M4 `T8132`)** — Full WDDM 3D GPU (42-bit Pure-UMA `G16G`), Direct DCP 10-bit Display P3 + native hardware panel backlight dimming, MPO3/VSync, DWM composition, 3D gaming; active bring-up on M2 `G14G` |
| **Glass #2: `AppleAne.sys` (Glass NPU)** | `patches/glass/asiwin-m4-g16.patch` | **`2.0.7.2`** | `Class=ComputeAcceleratorA` (M4 H16 16-core, 38 TOPS) | **Live-Verified (M4 `T8132`)** — executes live NPU workloads (`linked-kernel-stack = 0x1350 < 0x2000`, `DxgkCbQueueDpc` outside DIRQL) |
| **Glass #3: `AppleIsp.sys` (Glass ISP17 Camera)** | `patches/glass/asiwin-m4-g16.patch` | **`1.0.0.22`** | `Class=Camera` (M4 12MP Center Stage ISP17) | **Live-Verified (M4 `T8132`)** — live color camera streaming via Windows FrameServer |
| **8 Borealis Mesa UMD DLLs (M4 `G16G` AGX3)** | `patches/mesa/asiwin-m4-g16-va-layout.patch` | Wave 11+ (`Vulkan 1.4`) | `AuroraD3D11.dll` (ARM64X), `AuroraD3D11_arm64.dll`, `AuroraD3D11_ec.dll`, `AuroraD3D12.dll` (ARM64X), `AuroraD3D12_arm64.dll`, `AuroraD3D12_ec.dll`, `vulkan_asahi.dll` (+ `asahi_d3dkmt_icd.json`), `vulkan_asahi_ec.dll` (+ `asahi_d3dkmt_icd_ec.json`) | **Live-Verified (M4 `T8132`)** — native ARM64 & Prism ARM64EC D3D11, D3D12, and Honeykrisp Vulkan 1.4. *(Legacy M2 `G14G` bundle pairs `AuroraD3D11Triton.dll` + `dxvk_d3d11.dll` + `dxvk_dxgi.dll` + `AuroraD3D12*.dll` + `vulkan_asahi.dll`.)* |

### 0.4 Honest Summary of Remaining Gaps & Permanent Boundaries

| Area | Classification | Exact Reality at `HEAD f107c09` |
|---|---|---|
| **Touch ID Biometrics (`Mesa` / Apple SEP)** | **Permanent Hardware Boundary** | Factory UID-paired to Apple SEP (`dart-sep`); never exposed under bare-metal Windows. Replaced by Wave 12 Vault-backed persistent **fTPM 2.0 + Windows Hello PIN** or external USB-C FIDO2/WBF keys. Mechanical Touch ID button press works as Windows Power/Wake button via SMC `bHLD`. |
| **Apple Hardware TSO on M4** | **Permanent Hardware Boundary (M4)** | M4 locks proprietary `IMP_DEF` sysregs (`apple_sysregs_unlocked=false`); M4 safely skips HW TSO and uses standard ARM64 Prism `FEAT_LRCPC2`. M2 retains opt-in `--tso`. |
| **WHQL / Attestation Signing & Kernel Anti-Cheats** | **External Certification Gate** | Drivers are DCH/WHQL-ready (`prepare_whql_submission.py`), but running with `testsigning=off` + full HVCI/VSM (`vsmlaunchtype=auto` on Profile B) and WHQL-gated kernel anti-cheats requires Microsoft Attestation / EV signing after public release. |
| **M4 Pro (`T6040`) & M4 Max (`T6041`) Live Boot** | **Staged / Unbooted** | `T6041` has 830/830 live `Mac16,5` IODT regs, ACPI, UEFI, and all driver INFs; `T6040` has `DsdtT6040` + UEFI + driver INFs. Neither has executed a physical bare-metal boot yet. |
| **External DisplayPort 1.4 (`ATC1` + `DCPext`) & USB4/TB4/TB5 Tunneling** | **Future Engineering** | Port 1 `CD3217`/`ACE` PD detection & `ATC1` stage-2 mapping exist, but `dcpext0` RTKit display scanout/EDID/link training and CIO/NHI PCIe tunneling are not yet implemented. |
| **Hardware Video Decode/Encode (`AppleMedia` AVD/AVE)** | **In Progress** | `AppleMedia 1.0.0.8` + `AppleMediaMft.dll` load cleanly (`Problem=0`); live hardware AVD/AV1 decode acceleration in Media Foundation apps remains in progress. |
| **Windows Recall / Copilot+ 40+ TOPS NPU** | **Hardware / OS Policy** | M4 H16 ANE (`38 TOPS`, `AppleAne 2.0.7.2`) runs native workloads, but Copilot+ / Recall requires Microsoft-certified 40+ TOPS NPU attestation. |

---

## 1. Touch ID (`Mesa` / Apple SEP Secure Enclave) & Power Button

### 1.1 Biometric Fingerprint Authentication (`Mesa` / SEP) — **PERMANENTLY UNSUPPORTED FOR PRODUCTION WINDOWS**
- **Hardware Reality (verified across `T8112` & `T8132`/`T6041`):**
  - The Secure Enclave Processor (`iop-sep`, `dart-sep`) directly owns the Mesa Touch ID sensor over a private SIO/SPI path.
  - Apple pairs each Touch ID sensor cryptographically to its specific SoC's SEP UID key in the factory. SEP firmware is Apple-signed, verifies iBoot/macOS trust-cache policy, and requires Apple's proprietary encrypted sensor calibration and match-result protocol.
  - Windows Hello **Enhanced Sign-in Security (ESS)** requires a Microsoft-signed VTL1 secure-device package, which cannot be produced without Microsoft + Apple cooperation.
- **Native Windows 11 Replacement (IMPLEMENTED & PERSISTENT IN WAVE 12):**
  - **Windows Hello PIN & BitLocker** backed by our Wave 12 Vault-sealed persistent EL2 **CRB fTPM 2.0** (`0x0F4000000`, `ACPI\MSFT0101`, sealed to 64 MiB `ASIWIN_EL2_VAULT`).
  - **USB FIDO2 / Passkey / WBF ARM64 External Fingerprint Keys** (e.g., YubiKey Bio) over USB-C (`XHC0`/`XHC1`).

### 1.2 Touch ID Mechanical Button Press as Windows Power Button — **SUPPORTED VIA SMC**
- On Apple Silicon MacBooks (`HW_REDUCED_ACPI`), pressing the Touch ID key is reported by **SMC RTKit** (`ACPI\APPL0007`, owned by `ApplePower 1.0.0.27`) via:
  1. Live state key **`bHLD`** (`ui32`, bit 0 = button currently pressed, polled on a 250 ms cadence in `apple_smc_batt.c`).
  2. Async RTKit notification (`0x18`): prefix `0x7201` (`SMC_EV_BTN`), button `0x06` (`BTN_TOUCHID`), vs `0x7203` (`SMC_EV_LID`).
- Routed cleanly to Windows Power/Wake (`PNP0C0C` via `GED0` SPI 716 / `APPLE_SLEEP_CAP_PWRBTN_WAKE`) without interacting with SEP.

---

## 2. Display Brightness Control & Fn Hotkeys

### 2.1 Exact Status Across M4 & M2

| Feature / Key | Current Implementation | Exact Code Path | Status & Remaining Polish |
|---|---|---|---|
| **Fn + F1 / Fn + F2** (Screen Brightness − / +) | **`AppleInput 1.0.0.19`** | `asi_hid_ptp.c` emits HID Consumer Control Report ID `0x52` Usage `0x70`/`0x6F` -> Windows `hidserv` / `monitor.sys` | **Works natively** with both `AppleAgxWddm` and `AppleAgx`. Supports `--fn-mode mac` (media keys default without holding `Fn`) and `--fn-mode standard`. |
| **Fn + F5 / Fn + F6** (Keyboard Backlight − / +) | **`AppleInput 1.0.0.19`** + **`ApplePower 1.0.0.27`** | Writes `0x0F4008000 + 0x04` (`HV_WIN_BL_REG_KBD_BL_LEVEL`) -> EL2 drives real `fpwm1` PWM; also controllable via `AsiWinAgent.exe --kbd-backlight <0..255\|auto>` | **Live Hardware PWM Works (M4 & M2).** |
| **Fn + F7..F12** (Media & Volume) + **Fn + Arrows/Backspace** | **`AppleInput 1.0.0.19`** | HID Consumer `0xB6`/`0xCD`/`0xB5`/`0xE2`/`0xEA`/`0xE9` + Delete/Home/End/PgUp/PgDn | **Works natively** in Windows 11 media/volume OSD. |
| **Display Brightness Slider (`WmiMonitorBrightness` / Quick Settings)** | **Two backends depending on active display driver** | **1. `AppleAgxWddm 0.1.895.14` (M4 `APG28132` — Live-Verified):** Direct DCP RTKit (`AppleDisplay`) drives **real hardware panel LED backlight** + 10-bit Display P3.<br>**2. `AppleAgx` KMDOD (`APG08112`/`APG08132` fallback):** Uses EL2 `0x0F4008000` shadow blitter RGB LUT scaling (fallback only; no LED power savings). | **True hardware panel dimming is live-verified on M4** under `AppleAgxWddm 0.1.895.14`. M2 `G14G` uses EL2 `0x0F4008000` fallback until M2 Direct DCP backlight is completed. |

---

## 3. External DisplayPort 1.4 / USB-C Alt-Mode (`ATC1` + `DCPext`) & USB4/Thunderbolt

### 3.1 Exact Current State
- **Port 0 Hard Tether Protection (INTACT & VERIFIED by `verify_specs.py` Checks 11 & 17):**
  - In tethered mode (`!hv_win_standalone`), EL2 refuses mapping the active debug USB-C port (`skip_mask = 1u << tether_port`). In standalone cable-free boots (`HV_WIN_FLAG_STANDALONE`), all USB-C ports are handed to Windows (`XHC0`/`XHC1`).
- **What IS Already Built & Signed:**
  - `drivers/apple-power/core/apple_ucm_pd.c` + `apple_atc_phy.c`: live `CD3217`/`ACE` PD detection, plug orientation, DP Alt-Mode pin assignment, HPD state, and `IOCTL_APPLE_POWER_GET_DP_ALTMODE` (`0x804`).
  - EL2 `HV_WIN_FLAG_EXT_DP` (`BIT(10)`) stage-2 mapping for Port 1 `atc-phy1` / `dcpext*` / `dispext*`.
- **Honest Remaining Gaps for External HDMI/DP Monitor Output:**
  1. **Live `ATC1` PHY DP Lane Tunables & Pipe-Handler MUX:** Applying Apple ADT PHY tunables + `atc1-dpxbar` / `PMGR` rail sequencing without disturbing `XHC1`.
  2. **`DCPext` (`dispext0` + `dcpext0`) RTKit Display Controller Bring-Up:** Pixel scanout, DP AUX/EDID read, DP link training (RBR–HBR3), and multi-target VidPn commit in `AppleAgxWddm` / `AppleDisplay`.
  3. **USB4 / Thunderbolt 4 & 5 PCIe Tunneling (`apciec*`, `acio` RTKit):** Future engineering (USB 2/3 Gen 2 data already works natively via DWC3 `XHC0`/`XHC1`).

---

## 4. MagSafe 3 LED, Battery 80% Charge Limit, ALS Auto-Brightness & Thermal Telemetry

| Feature | Hardware Mechanism (SMC / AOP) | Status in `ApplePower 1.0.0.27` | Notes / Remaining Work |
|---|---|---|---|
| **Battery Telemetry & Live AC/DC Updates** | SMC RTKit (`ACPI\APPL0007`) keys `B0AV`, `B0AC`, `B0RM`, `B0FC`, `B0DC`, `B0CT`, `B0St`, `BRSC`, `AC-N`, `AC-W`, `ACIN` | **Live-Verified (M4 & M2)** | Windows Battery tray + `asiwin_diag` + `AsiWinAgent --power-status` |
| **Clean Shutdown (Full PMU Power-Off) & Restart** | PSCI `SYSTEM_OFF` / `SYSTEM_RESET` + SMC/PMU quiesce | **Live-Verified (M4 & M2)** | Full hardware power-off and clean reboot verified in Wave 11+ (`ApplePower 1.0.0.27`) |
| **CPPC v3 Dynamic CPU Frequency & Thermal Guardrails** | ACPI 6.5 `_CPC` Rev 3 (`0x0F4009000`, `0x40` stride) + `SENR` (`0x0F4008000` `+0x68`/`+0x6C`/`+0x70`) + SMC `Tp*`/`Tg*`/`TB*T` + `skip_misc_440f8=true` | **Live-Verified (M4 & M2)** | Passive EL2 CPPC coexistence (`SENR_CAP_CPPC_OWNS_THERM_STANDBY`), fanless Air thermal curve & dual-fan MBP PID |
| **Modern Standby (`S0ix` / DRIPS) & Lid Sleep** | `HV_WIN_HVC_SLEEP_CTRL` (`0xC6000037`) + `IOCTL 0x805`/`0x806` + `LOW_POWER_EPOCH` | **Live-Verified (M2); Implemented (M4)** | Overnight low-power drain tuning remains an ongoing optimization track |
| **ALS Auto-Brightness & Auto Keyboard Backlight** | AOP ALS -> `0x0F4008008` -> `AppleInput` HID Sensor Collection V2 (`UsagePage 0x20`, `Usage 0x41`) -> inbox `SensorsHid` | **Live-Verified (M4 & M2)** | Toggle auto keyboard backlight via `AsiWinAgent.exe --kbd-backlight auto` |
| **MagSafe 3 Charging LED (`ACLC`) & Charge Limit (`CH0C`)** | SMC `ACLC` (`0x00` auto / `0x02` green / `0x03` amber) + `CH0C` charge inhibit | **Live-Verified (M2); Supported (M4)** | Controlled via `AsiWinAgent.exe --magsafe-led` and `--charge-limit-status` |

---

## 5. Fast VLink Transport & Diagnostics Tooling (Shipped)

Earlier Wave 32 measurements diagnosed a `~95 KiB/s` VLink bottleneck caused by `Sleep(10)` inside `vlink_read_exact()` (15.625 ms Windows timer tick stall per USB Bulk OUT URB), a 4 KiB IOCTL chunk size, and un-rearmed DWC3 Bulk OUT TRBs.

**All primary fixes are shipped and live-verified:**
- **`tools/win_agent/AsiWinAgent.c`**: 16 KiB `VLINK_IOCTL_CHUNK` matching EL2 `HV_WIN_VLINK_MAX_XFER`, burst RX refill up to 64 KiB, adaptive frame-scoped polling, plus `--power-status`, `--kbd-backlight`, `--fn-mode`, `--magsafe-led`, and `--charge-limit-status`.
- **EL2 `usb_dwc3.c` + `tools/asiwin_win_ctl.py`**: immediate DWC3 Bulk OUT re-arming and adaptive streaming poll -> sustained **4.88–5.5 MiB/s** USB-C VLink throughput (50× speedup over the legacy `~95 KiB/s` baseline).
- **`tools/winpe_diag/asiwin_diag.c`**: full 11-subsystem check + `--gpu-wddm` mode covering DXGI/D3D11/Vulkan ICD, `AppleMedia`, `AppleAne`, AoAc Modern Standby, and live per-CPU DVFS clocks.

---

## 6. Standalone Dual-Boot Startup Options Entry & Installer Path

For end-to-end standalone dual-boot setup on both **M4 (`T8132`)** and **M2 (`T8112`)** (leaving `Macintosh HD` untouched at Apple Full Security and preserving any existing recovery tether such as `m1n1-dev` / `<REDACTED-ESP-GUID>`):

- **Recommended path (macOS 14–15 & macOS 26/27+):** Use the native 6-step **`AsiWin Installer.app`** (`installer/`, see [`installer/README.md`](../installer/README.md)), which provisions `WIN11`, 512 MiB `WINESP` (A/B slots), 64 MiB raw `ASIWIN_EL2_VAULT`, upfront Profile A (`gaming_wx`) / Profile B (`security_nv2`) + unattended Windows account setup, and on macOS 26/27+ uses the 6.0 GiB AEA1 stub builder (`tools/boot_entry/macos26_stub_builder.py`) + **`AsiWin Recovery.app`** (`installer/RecoveryApp/`) for automated Paired 1TR enrollment.
- **Manual `ASIBOOT0` Repack & Verification (Host macOS):**
  ```bash
  source tools/env.sh
  python3 hypervisor/pack_boot_bin.py \
    --soc t8132 \
    --m1n1 "$W11_DEV/m1n1/unified-m1n1-win/build/m1n1.bin" \
    --uefi "$W11_DEV/edk2/out/ASI_WIN_EFI-t8132-hvc-sb-release.fd" \
    --mtp-fw "$W11_DEV/firmware/tpmtfw-<board>.bin" \
    --win-flags 0x0000000793cf13bf \
    --output "$W11_DEV/images/asiwin-t8132-boot.bin" \
    --verify
  ```
  *(Use `0x0000000793cf13bf` for Profile A `gaming_wx` or `0x00000007f3cf13bf` for Profile B `security_nv2`; for M2 `T8112` on macOS <= 15, `tools/boot_entry/setup_win11_boot_entry.py` automates Step 1 & Paired 1TR Step 2 while enforcing dry-run checks and a 25 GiB macOS free-space reserve.)*
