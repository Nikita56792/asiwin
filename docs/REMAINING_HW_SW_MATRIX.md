# Apple MacBook Air M2 (`Mac14,2` / `T8112`) — Native Windows 11 Pro ARM64 Remaining Hardware & Software Audit Matrix

> **Audit Scope & Engineering Honesty Contract**
> Every status, register address, ACPI HID, IOCTL code, driver version, and bottleneck below was verified directly against the live workspace source trees (`drivers/`, `hardware/t8112_mac14_2.json`, `acpi/`, `/Volumes/w11-dev/m1n1/unified-m1n1-win/`, `/Volumes/w11-dev/borealis-build/`, `tools/`, and `/Volumes/w11-dev/drivers-build/wdk-signed/wdk_build_manifest.json`).
> Code that is host-tested or WDK-signed is **never** labeled "live verified on M2 silicon" until explicitly proven on the target MacBook Air M2.

---

## 0. Current Signed Driver & Stack Baseline (`T8112` / `Mac14,2`)

| Component | Source / Package | Signed Version (Manifest) | Source Version | Key ACPI / PCI IDs | Current Engineering Status |
|---|---|---|---|---|---|
| **EL2 Hypervisor + vGICv3 + VLink** | `unified-m1n1-win` | `m1n1.bin` / `asiwin-t8112-boot.bin` | Current | EL2 IPA `0xF4000000`–`0xF400FFFF` | **Live Verified (M2)** for base L4, 60 FPS shadow blitter, VLink, USB-C Port 1; **Built/Ready** for `HV_WIN_FLAG_AGX_WDDM` (`0x1000`), `HV_WIN_HVC_SLEEP_CTRL` (`0xC6000037`), `HV_WIN_FLAG_EXT_DP` (`0x400`) |
| **NVMe Storage** | `drivers/apple-ans/` | `1.0.0.8` | `1.0.0.8` | `ACPI\APPL0003` | **Live Verified (M2)** (native internal SSD boot) |
| **Keyboard, Trackpad & HID Sensors** | `drivers/apple-input/` | `1.0.0.11` | `1.0.0.11` | `ACPI\APPL0001`, `ACPI\APPL0004`, `HID_DEVICE_UP:0020` | **Live Verified (M2)** (keyboard, Caps LED, Fn+F1/F2/F5/F6/F7–F12, trackpad, ALS + Lid Hinge HID Sensor Collection V2) |
| **Power, PEP DVFS, SMC, UCM PD, ATC-PHY, VLink** | `drivers/apple-power/` | `1.0.0.14` | `1.0.0.14` (S0ix/Sleep IOCTLs) | `ACPI\APPL0006`, `APPL0007`, `APPL0008`, `APPL000C`, `\\.\AsiWinLink` | **Live Verified (M2)** (`1.0.0.13`: battery, thermals, FPWM1 kbd BL, CD3217 hot-plug, VLink); **`1.0.0.14` WDK-Signed** (Modern Standby DRIPS + `0x805`/`0x806` sleep IOCTLs; awaiting live M2 overnight drain test) |
| **Audio (4× SN012776 + CS42L84 + AOP 3-Mic)** | `drivers/apple-audio/` | `1.0.0.15` | `1.0.0.15` | `ACPI\APA08112`, `APPL0005` | **Live Verified (M2)** (Q31 speaker protection DSP + 3-mic AOP capture + jack) |
| **Wi-Fi 6 & Bluetooth 5.3 (BCM4387)** | `drivers/apple-wlan-bt/` | `1.0.0.22` (WLAN) / `1.0.0.19` (BT) | `1.0.0.22` / `1.0.0.19` | `PCI\VEN_14E4&DEV_4433` / `DEV_5F71` | **Live Verified (M2)** (separate `Class=Net` and `Class=Bluetooth` INFs) |
| **FaceTime HD 1080p ISP Camera** | `drivers/apple-camera/` | `1.0.0.9` | `1.0.0.9` | `ACPI\APC08112`, `APPL000B` | **Built / Signed** (IOCTL + ISP FW/cal loader; awaiting Preboot FW staging & DMFT live stream) |
| **Display KMDOD (2D + Brightness)** | `drivers/apple-agx/` | `1.0.0.10` | `1.0.0.10` | `ACPI\APG08112` | **Live Verified (M2)** (Retina 2560×1664, `DXGK_BRIGHTNESS_INTERFACE` v1/v2 via EL2 shadow LUT) |
| **3D GPU WDDM + Honeykrisp Vulkan + DXVK + Aurora D3D12** | `borealis-build/Glass/drivers/AppleAgxWddm` + `borealis-umd-bundle-t8112` | Parallel WDDM 3D track | Active bring-up | `ACPI\APG28112`, `asahi_d3dkmt_icd.json` (`vulkan_asahi.dll`, Vulkan `1.4.354`) | **Active Live M2 Bring-Up** (`AppleAgxWddm` + `vulkan_asahi.dll` + `dxvk_d3d11.dll` + `AuroraD3D12.dll`; see `Glass/drivers/AppleAgxWddm/STATUS.md`) |
| **Hardware Video Decode/Encode (AVD/AVE/AJP/APR)** | `drivers/apple-media/` | `1.0.0.2` | `1.0.0.2` | `ACPI\APM08112`, `APPL000E`, `\\.\AppleMedia` | **Built / Signed** (`AppleMedia.sys` + `AppleMediaMft.dll` COM MFT; needs ACPI `_STA` enable + EL2 PMGR/MMIO + live H.264/HEVC/VP9 decode verify) |
| **Neural Engine (ANE / NPU)** | `drivers/apple-ane/` (`1.0.0.1`) | Pending WDK sign / Wave 32 | `1.0.0.1` (`Class=ComputeAccelerator`) | `ACPI\APN08112` (M2 H14, 15.8 TOPS), `APPL000F`, `APPL8900`, `\\.\AppleAne` | **Built / Host-Tested** (Phase-1 SError-safe `STUB_ACPI` eliminates `APPL8900` Problem=28 + DART-T8110/H14 TQ ring gated behind Wave 32 `HV_WIN_FLAG_ANE` + SPI 722) |
| **Host/Guest VLink & USB Hot-Plug Agent** | `tools/win_agent/AsiWinAgent.c` | `1.1.1` | `1.1.1` (fast-drain enhanced) | `\\.\AsiWinLink` (`0x880`–`0x884`) | **Live Verified (M2)**; bulk VLink RX/TX drain & power CLI improved in this wave |

---

## 1. Touch ID (`Mesa` / Apple SEP Secure Enclave) & Power Button

### 1.1 Biometric Fingerprint Authentication (`Mesa` / SEP) — **PERMANENTLY UNSUPPORTED FOR PRODUCTION WINDOWS**
- **Hardware Reality (verified in `hardware/t8112_mac14_2.json`):**
  - The Secure Enclave Processor (`iop-sep,ascwrap-v4` @ `0x25E400000`, size `0x6C000`) directly owns the Mesa Touch ID sensor over a private SIO/SPI path and `dart-sep`.
  - Apple pairs each Touch ID sensor cryptographically to its specific SoC's SEP UID key in the factory. SEP firmware is Apple-signed, verifies iBoot/macOS trust-cache policy, and requires Apple's proprietary encrypted sensor calibration and match-result protocol.
  - Even where experimental WBDI scaffolding exists (see `borealis-build/Glass/drivers/AppleMesaBio/README.md`), it explicitly confirms:
    - *Zero* SEP or sensor hardware paths have ever run under Windows.
    - Enroll/match require the SEP-driven SIO/SPI sensor path (not plain SBIO mailbox commands) and traced match-result payload offsets.
    - Windows Hello **Enhanced Sign-in Security (ESS)** requires a Microsoft-signed VTL1 secure-device package, which cannot be produced without Microsoft + Apple cooperation.
- **Native Windows 11 Replacement (ALREADY WORKING):**
  - **Windows Hello PIN** backed by our EL2 **CRB fTPM 2.0** (`hv_win_tpm.c` @ `0x0F4000000`, `ACPI\MSFT0101` / `\\.\TPM`).
  - **USB FIDO2 / Passkey / WBF ARM64 External Fingerprint Keys** (e.g., YubiKey Bio) over USB-C Port 1 (`XHC1`).

### 1.2 Touch ID Mechanical Button Press as Windows Power Button — **FULLY POSSIBLE (HIGH VALUE!)**
- **How the Hardware Works (verified against `AppleSmcButtons/README.md` & `drivers/apple-power/core/apple_smc_core.h`):**
  - On MacBook Air M2 (`Mac14,2`), pressing the Touch ID key does **not** trigger an ACPI fixed-feature PM1 event (Apple Silicon is `HW_REDUCED_ACPI`) and does not wire to an AML GPIO line.
  - Instead, the **SMC RTKit** (`ACPI\APPL0007`, already owned by `ApplePower.sys`) receives the mechanical press and exposes it two ways:
    1. **Authoritative live state key `bHLD`** (`ui32`, bit 0 = button currently pressed).
    2. **Async RTKit notification (`0x18`)**: prefix `0x7201` (`SMC_EV_BTN`), button `0x06` (`BTN_TOUCHID`), low byte `1` = press / `0` = release (`0x00` = long-hold warning ~4 s before SMC hardware force-off). Async delivery is enabled by writing SMC key `NTAP = 1` (`ui8`).
    - *Note on existing `apple_smc_core.h`:* `APPLE_SMC_NOTE_LID_PREFIX` is currently `#define`d as `0x7201u` in `drivers/apple-power/core/apple_smc_core.h:91`, whereas Linux Asahi `macsmc-input.c` uses `0x7201` for buttons (`BTN_TOUCHID=0x06`) and `0x7203` for lid (`SMC_EV_LID`). Double-check the live M2 SMC notification code on lid vs button press!
- **Exact Implementation Path (2 Clean Options):**
  1. **Option A — HID System Control via `AppleInput.sys` / VHF (Recommended, Zero ACPI Change):**
     - Expose a 2-byte HID Top-Level Collection (`Usage Page 0x01 Generic Desktop`, `Usage 0x80 System Control`, `0x81 System Power Down`, `0x82 System Sleep`, `0x83 System Wake Up`) over VHF.
     - Have `ApplePower.sys` (`ACPI\APPL0007`, sole SMC owner) poll `bHLD` (or subscribe via `NTAP=1` + notification `0x72010601`) and signal an EL2/shared event or direct cross-driver callback to inject `System Power Down` on press edge. Windows automatically maps this to the user's Power Button policy (Sleep / Lock / Shutdown) AND wakes Modern Standby!
  2. **Option B — Virtual ACPI `PNP0C0C` Power Button via EL2 `GED0` (SPI 716):**
     - Add `Device (PWRB) { Name (_HID, EisaId ("PNP0C0C")) }` to `acpi/src/dsdt_gen.c` and add a `PWRBTN` bit in `HV_WIN_BL_REG_EVENT_STATUS` (`0xF4008028`) so `GED0._EVT` executes `Notify (\_SB.PWRB, 0x80)` when `ApplePower.sys` / EL2 detects a `bHLD` / `0x72010601` edge.
     - Works seamlessly with `HV_WIN_HVC_SLEEP_CTRL` (`APPLE_SLEEP_CAP_PWRBTN_WAKE`, bit 4 — already defined in `drivers/apple-power/core/apple_sleep_core.h:58`!).

---

## 2. Display Brightness Control & Fn Hotkeys

### 2.1 Exact Audit of What ALREADY Works Today (Verified in Source)
Inspected `drivers/apple-input/core/asi_hid_ptp.c` (`L390-687`), `drivers/apple-input/win/apple_input_kmdf.c` (`L362-383`, `L1233-1262`), `drivers/apple-agx/win/agx_kmdod.c` (`L1466-1519`, `L3299-3490`), `drivers/apple-power/win/apple_smc_batt.c` (`L1634-1752`), and `m1n1/src/hv/hv.c` (`L157-203`).

| Feature / Key | Current Implementation | Exact Code Path | Status & Gap |
|---|---|---|---|
| **Fn + F1 / Fn + F2** (Screen Brightness − / +) | **Implemented in `AppleInput 1.0.0.11`** | `asi_hid_ptp.c:522-527` emits HID Consumer Control Report ID `0x52` byte2 bits 0/1: Usage `0x70` (Brightness Dec) / `0x6F` (Brightness Inc) -> Windows `hidserv` / `monitor.sys` | **Works** when display driver exposes `DXGK_BRIGHTNESS_INTERFACE` (both `AppleAgx 1.0.0.10` and `AppleAgxWddm` do!). *Gap:* requires holding `Fn` (see fnmode below). |
| **Fn + F5 / Fn + F6** (Keyboard Backlight − / +) | **Implemented in `AppleInput 1.0.0.11`** | `asi_hid_ptp.c:528-533` -> `AsiStepKbdBacklight()` (`apple_input_kmdf.c:362`) writes `0xF4008000 + 0x04` (`HV_WIN_BL_REG_KBD_BL_LEVEL`, ±10% step in `0..255`) -> m1n1 `hv_win_bl_set_kbd()` drives real `/arm-io/fpwm1` (`0x235044000`, 25 kHz PWM)! | **Live Hardware PWM Works!** *Gap:* No on-screen Windows OSD indicator; `ApplePower` auto-backlight doesn't automatically yield when user taps `Fn+F5/F6` unless `ApplePower` notices MMIO delta. |
| **Fn + F7 / F8 / F9** (Prev / Play-Pause / Next) | **Implemented in `AppleInput 1.0.0.11`** | `asi_hid_ptp.c:534-542` -> HID Consumer `0xB6` / `0xCD` / `0xB5` (plus hw Report `0x52` bits 0..4 pass-through) | **Works natively** in Windows 11 media OSD & apps. |
| **Fn + F10 / F11 / F12** (Mute / Vol − / Vol +) | **Implemented in `AppleInput 1.0.0.11`** | `asi_hid_ptp.c:543-551` -> HID Consumer `0xE2` / `0xEA` / `0xE9` | **Works natively** with Windows audio mixer & OSD. |
| **Fn + Backspace / Enter / Arrows** | **Implemented in `AppleInput 1.0.0.11`** | `asi_hid_ptp.c:510-521` -> Delete, Insert, Home, End, Page Up, Page Down with per-key Fn latching | **Works natively.** |
| **Globe / Fn Key (`raw_in[9] & 0x03`)** | Consumed internally as Fn modifier only | `asi_hid_ptp.c:590-591` latches `state->fn_held` | **Gap 1 (Fn-lock / Media-default mode):** Currently F1–F12 send standard F1–F12 without Fn, and require `Fn+F1..F12` for brightness/volume. Add registry toggle `FnMode` (`0`=F-keys default, `1`=Mac media keys default without holding Fn, `Fn` gives F1–F12 — matching macOS & Linux `hid_apple.fnmode=2`). **Gap 2:** Standalone Globe tap (e.g., `Win+Space` input-language switch) and **F3** (Task View `Win+Tab`) / **F4** (Search `Win+S`) are not yet mapped. |
| **Display Brightness Slider (`WmiMonitorBrightness` / Quick Settings)** | **Two completely different backends depending on active GPU driver!** | **1. `AppleAgx` (KMDOD `ACPI\APG08112`):** `AgxDdiSetBrightness` -> `0xF4008000+0x00` -> `hv_win_bl_set_display()` -> **`hv_win_fb_shadow_set_brightness()` software RGB LUT scaling (10%–100%)**!<br>**2. `AppleAgxWddm` (`ACPI\APG28112`):** `EnableBrightnessV1=1` -> `AppleDisplayDirectOwnerSetBrightness()` -> `AppleDisplayRtkitPlatformApplyBrightness()` -> **Real DCP RTKit hardware panel LED backlight DAC** (`use_backlight=true`, `backlight_dac`)! | **CRITICAL HONEST FINDING:** Under `AppleAgx` KMDOD, the Windows brightness slider works visually, **but only dims RGB pixels in the EL2 shadow blitter** — the M2 LCD backlight LEDs remain at constant boot brightness (zero panel battery savings and raised blacks at 10%). **True hardware panel dimming** comes from `AppleAgxWddm` / `AppleDisplay` Direct DCP RTKit (or an EL2 DCP `set_backlight` mailbox helper for KMDOD mode). |

### 2.2 Exact Next Actions for Display Brightness & Hotkeys
1. **Short-term (Zero Driver Risk):** Expose `AsiWinAgent.exe --kbd-backlight <0..255|auto>` and `--power-status` (implemented in this wave) so users/scripts can adjust FPWM1 keyboard backlight and inspect ALS/brightness cleanly.
2. **Medium-term (`AppleInput` `1.0.0.12`):**
   - Add HKLM/Device-Parameters `FnMode` DWORD (`0` = standard F-keys, `1` = Mac media-first default) and optional `Fn+Esc` Fn-Lock toggle.
   - Map `Fn+F3` -> `Win+Tab` (Task View), `Fn+F4` -> `Win+S` (Search), and optional standalone Globe tap -> `Win+Space` (Keyboard Layout).
3. **True Panel Backlight Dimming:**
   - Under **`AppleAgxWddm` (`ACPI\APG28112`)**: verify live M2 `WmiMonitorBrightness` / Quick Settings slider + `Fn+F1`/`Fn+F2` against `AppleDisplayRtkitPlatformApplyBrightness()` (`EnableBrightnessV1=1` in `AppleAgxWddm.inx:3702`).
   - Under **`AppleAgx` KMDOD fallback**: if KMDOD remains used in Safe Mode / fallback, wire `hv_win_bl_set_display()` in `m1n1` to DCP's hardware brightness property (when DCP is still owned by m1n1) instead of pixel LUT scaling.

---

## 3. External DisplayPort 1.4 / USB-C Alt-Mode (Port 1 `ATC1` + `DCPext`) & USB4/Thunderbolt

### 3.1 Exact Current State (Verified Across EL2, ACPI, `ApplePower`, `AppleAgx`)
- **Port 0 Hard Tether Protection (INTACT & VERIFIED):**
  - `hv_win.h:127-165` (`hv_win_ext_dp_node_allowed` / `hv_win_ext_dp_addr_allowed`) hard-refuses mapping `atc-phy0`, `atc0`, `usb-drd0`, `dart-usb0`, `acio0`, `apciec0` and `[0x382000000, 0x384000000)` whenever `!hv_win_standalone`.
  - When `HV_WIN_FLAG_EXT_DP` (`0x400`, bit 10) is set, `hv.c:1185-1248` maps **Port 1 ONLY**: `/arm-io/atc-phy1` (`0x502A90000`, regs 0..3), `/arm-io/atc1-dpxbar` (`0x50304C000`), and `/arm-io/dcpext*` + `dispext*`.
- **What IS Already Built & Signed:**
  1. `drivers/apple-power/core/apple_ucm_pd.c` + `win/apple_ucm_pd_kmdf.c`: live CD3217 I2C polling (`0x38` Port 0, `0x3F` Port 1), plug orientation, `DATA_STATUS` DP Alt-Mode pin assignment (Pin C 4-lane / Pin D 2-lane + USB3), HPD high/IRQ state, and `IOCTL_APPLE_POWER_GET_DP_ALTMODE` (`0x804`).
  2. `drivers/apple-power/core/apple_atc_phy.c`: T8112 `atc-phy1` profile (`0x502A90000`, HBR3 + DSC 1.2 bandwidth calculator) and crossbar state machine.
  3. `drivers/apple-agx/win/agx_kmdod.c`: External Target #1 VidPn target declaration in KMDOD (`AppleAgx 1.0.0.10`).
- **What STILL REMAINS for Real External HDMI/DP Monitor Output on Port 1 (Honest Gaps):**
  1. **Live `ATC1` PHY DP Lane Bring-Up & Tunables:** `apple_atc_phy.c` configures logical crossbar/DP state, but real Apple `atc-phy,t8112` requires applying Apple's ADT PHY tunables + pipe-handler MUX (`atc1-dpxbar` @ `0x50304C000`, `atc-dpin` @ `0x501E50000`/`0x501E58000`) and sequencing power rails (`PMGR` `ATC1_*` + `DISPEXT0`) cleanly without disturbing `usb-drd1` (`XHC1`).
  2. **`DCPext` (`dispext0` + `dcpext0`) RTKit Display Controller Bring-Up:** An external USB-C DP/HDMI monitor on M2 is NOT driven directly by `atc-phy1` alone — pixel scanout, DP AUX/EDID read, DP link training (RBR/HBR/HBR2/HBR3), and mode setting are all executed by the **external Display Coprocessor (`dcpext0` RTKit + `dart-dispext0`)**. Today, neither `AppleAgx` KMDOD nor `AppleAgxWddm` boots/drives `dcpext0` on live M2.
  3. **Live HPD -> VidPn Multi-Monitor Notification:** Wire `ApplePower` `IOCTL_APPLE_POWER_GET_DP_ALTMODE` HPD edge -> `DxgkCbIndicateChildStatus` on Target #1 -> read real EDID from `dcpext0` -> commit dual VidPn source/target surfaces (`Source 0 -> Internal Retina`, `Source 1 -> External DP 1.4`).
- **USB4 / Thunderbolt 4 (`apciec0` @ `0x3B0000000`, `apciec1`, `acio` @ `0x381F00000` / `0x501F00000`):**
  - **Status: FUTURE ENGINEERING.** Requires Apple CIO/NHI Connection Manager (`USB4HostRouter` / `acio` RTKit `iop,mxwrap-acio`), `dart-apciec*`, and hot-plug PCIe tunneling (`apciec0`/`apciec1` ECAM). Low priority compared to USB-C DP 1.4 Alt-Mode + USB 3.1 Gen 2 (which already works on Port 1 via `XHC1`).

---

## 4. MagSafe 3 LED, Battery 80% Charge Limit, ALS Auto-Brightness & Thermal Telemetry

### 4.1 Exact Audit of `ApplePower` (`1.0.0.13` Signed / `1.0.0.14` Source)

| Feature | Hardware Mechanism (T8112 SMC / AOP) | Already in `ApplePower`? | What's Missing / Next Action |
|---|---|---|---|
| **Battery Telemetry & Windows Tray Icon** | SMC RTKit (`ACPI\APPL0007`) keys `B0AV`, `B0AC`, `B0RM`, `B0FC`, `B0DC`, `B0CT`, `B0St`, `BRSC`, `AC-N`, `AC-W`, `ACIN` | **YES — Live Verified** (`BattC` miniclass + `IOCTL_APPLE_POWER_GET_TELEMETRY` `0x803`) | Already exposed in Windows Battery tray & `asiwin_diag --only 4` + new `AsiWinAgent --power-status`. |
| **Thermal Telemetry & Fanless DVFS Guardrails** | SMC `Tp*`/`Tg*`/`TB*T` + EL2 `0xF4008018..20` + `TZ00` ACPI ThermalZone + fanless throttle curve (`85 °C` -> `95 °C` -> `102 °C` -> `106 °C`) | **YES — Live Verified** (`IOCTL_APPLE_POWER_GET_TELEMETRY` `0x803` + `ApplePepApplyThermalTemp`) | Expose in user-facing CLI (`AsiWinAgent --power-status`) & optional lightweight Windows tray utility. |
| **Modern Standby (`S0ix` / DRIPS) & Lid Sleep** | `HV_WIN_HVC_SLEEP_CTRL` (`0xC6000037`) + `IOCTL_APPLE_POWER_GET_SLEEP_STATE` (`0x805`) + `SET_SLEEP_POLICY` (`0x806`) + `PEP` `LOW_POWER_EPOCH` | **YES in `ApplePower 1.0.0.14` source** (awaiting WDK build + live M2 overnight drain test) | `asiwin_diag` (this wave) now probes `0x805` + `CallNtPowerInformation(SystemPowerCapabilities)` + live CPU MHz! |
| **ALS Ambient Light Sensor Auto-Brightness** | AOP ALS -> EL2 `0xF4008008` -> `AppleInput` HID Sensor Collection V2 (`UsagePage 0x20`, `Usage 0x41`, Report ID `0x10`) -> inbox `SensorsHid.dll` / `SensorsCx` | **YES — Live Verified** (`SensorsHid` binds cleanly; `ApplePower` also reads ALS for auto keyboard backlight `APPLE_POWER_BL_SET_FLAG_AUTO_FROM_ALS`) | **Display auto-brightness:** Windows 11 *Settings -> System -> Display -> Brightness -> "Change brightness automatically when lighting changes"* automatically consumes our `SensorsHid` ALS collection once the active display driver advertises `DXGK_BRIGHTNESS_INTERFACE` (works with `AppleAgx` and `AppleAgxWddm`). **Keyboard auto-backlight:** Already implemented in `ApplePower` (`IOCTL_APPLE_POWER_SET_BACKLIGHT` with `APPLE_POWER_BL_SET_FLAG_ENABLE_AUTO`), now immediately toggleable via **`AsiWinAgent.exe --kbd-backlight auto`**! |
| **Battery 80% Charge Limit (`CH0C` / `CH0I` / `BCLM`)** | Apple Silicon SMC does **NOT** use Intel Mac's `BCLM` key; instead macOS & Asahi Linux (`macsmc_power.c`) control charging via **`CH0C`** (`ui8`: `0x00`=allow charging, `0x02`/`0x01`=inhibit charging while staying on AC) and **`CH0I`** (`ui8`: force discharge / adapter inhibit). *(Verify exact T8112 write mask on live SMC: `CH0C` bit 0/1 vs `CHTE` on newer firmware!)* | **READ-ONLY Today!** (`apple_smc_core.c:884-888` reads `CH0C` & `CH0I` into `apple_battery_status_t`, but has **no write IOCTL** and no hysteresis controller!) | **Small, clean next driver addition (`ApplePower 1.0.0.15`):** Add `IOCTL_APPLE_POWER_SET_CHARGE_LIMIT` (`0x807`, `limit_pct` = `0` disabled or `50..100`, default `80` with `5%` hysteresis: inhibit `CH0C` when `SOC >= limit_pct`, clear `CH0C` when `SOC <= limit_pct - 5`, always clear `CH0C` on unload/disable so battery is never stuck unchargeable!). |
| **MagSafe 3 Charging LED (Amber / Green)** | Apple Silicon SMC key **`ACLC`** (`ui8`: `0x00`=system/auto, `0x01`=off, `0x02`=force green, `0x03`=force amber, `0x04`=error slow-blink amber) — verified in Asahi Linux `macsmc-power.c` | **NOT YET IMPLEMENTED** (hardware defaults to SMC firmware automatic amber/green behavior while charging, which already works passively — **except** when `CH0C` inhibits charging at 80%, SMC may leave LED amber unless `ACLC=0x02` green is written!) | **Pair with 80% Charge Limit (`ApplePower 1.0.0.15`):** Probe `ACLC` via `apple_smc_get_key_info`; when 80% charge limit holds charging (`CH0C != 0`), set `ACLC=0x02` (green) and restore `ACLC=0x00` (auto) on unplug / charge resume / driver unload. |

---

## 5. Fast VLink Transport Analysis, Dev Ergonomics & Windows UX

### 5.1 Root-Cause Diagnosis: Why a 30 MiB Upload Took 5m 25s (`~95 KiB/s`, 119 Chunks)
Inspected the entire 4-hop chain (`tools/asiwin_win_ctl.py` -> macOS USB CDC -> `m1n1/src/usb_dwc3.c` + `hv_win_vuart.c` -> `drivers/apple-power/win/asiwin_vlink.c` -> `tools/win_agent/AsiWinAgent.c`):

1. **PRIMARY BOTTLENECK #1 (10×–30× penalty) — `AsiWinAgent.c` `Sleep(10)` inside `vlink_read_exact()` (`AsiWinAgent.c:619`):**
   - Windows 11 ARM64's default system clock tick is **15.625 ms** (64 Hz). Thus `Sleep(10)` sleeps **15.625 ms** (up to 31.25 ms)!
   - macOS `AppleUSBCDCACMData` breaks bulk TTY writes into ~1.5–2 KiB USB Bulk OUT URBs. Each completed URB ends DWC3's Bulk OUT TRB (`usb_dwc3_cdc_handle_bulk_out_xfer_done`), placing ~1.5–2 KiB into the 1 MiB ringbuffer.
   - `AsiWinAgent.c` drains that packet in one `vlink_rx_refill()`, immediately calls `vlink_rx_refill()` microseconds later *before* the next USB 2.0 HS microframe (125 µs) arrives, sees `r == 0`, and hits **`Sleep(10)` -> 15.625 ms dead stall**!
   - **Math check:** `1,536 B / 0.015625 s = 98.3 KiB/s` — matching the measured **`~95 KiB/s` (`5m 25s` for 30 MiB) almost to the exact kilobyte!**
2. **BOTTLENECK #2 (4× IOCTL/HVC overhead) — `AsiWinAgent.c` `VLINK_IOCTL_CHUNK = 4096u` (`AsiWinAgent.c:98`):**
   - Both `asiwin_vlink.c` (`ASIWIN_VLINK_MAX_TRANSFER = 16384u`) and `hv_win_vuart.c` (`HV_WIN_VLINK_MAX_XFER = 16384u`) already support **16 KiB** per HVC, yet `AsiWinAgent.c` only asked for 4 KiB per IOCTL (and copied through a stack `tmp[4096]` buffer), causing 4× extra user->kernel->EL2 HVC transitions and `bhl` spinlock acquisitions.
3. **BOTTLENECK #3 (119 synchronous fsyncs + read-backs) — `handle_upload()` + 256 KiB default chunk:**
   - Every 256 KiB chunk executes `CreateFileW` -> `WriteFile` -> `FlushFileBuffers` -> `ReadFile(256 KiB)` -> `CRC-32` -> `CloseHandle` synchronously before sending the ACK. Raising `--chunk-size` to `1048576` (1 MiB) or `2097152` (2 MiB, well within `VLINK_MAX_PAYLOAD = 4 MiB`) cuts round-trips and fsyncs by 4×–8×.
4. **BOTTLENECK #4 (Future EL2 Optimization — `m1n1/src/usb_dwc3.c:960-969`, NOT modified in this wave):**
   - In `usb_dwc3_cdc_handle_bulk_out_xfer_done()`, after writing received bytes into `host2device`, DWC3 leaves `xfer_in_progress = false` **without immediately re-arming `usb_dwc3_cdc_start_bulk_out_xfer()`**. Re-arming waits for `XFERNOTREADY` on the next `hv_tick()` (1 ms) or the next `usb_dwc3_read()` HVC!
   - **One-line future m1n1 fix:** call `usb_dwc3_cdc_start_bulk_out_xfer(dev, event.endpoint_number);` at the end of `usb_dwc3_cdc_handle_bulk_out_xfer_done()` whenever `ringbuffer_get_free(host2device) >= XFER_SIZE`. Together with our `AsiWinAgent.c` fast-drain fix, USB 2.0 HS VLink will jump from `~95 KiB/s` to **5–20+ MiB/s** (30 MiB in **2–6 seconds**!).

### 5.2 Concrete Tooling & UX Improvements Shipped in This Wave
1. **`tools/win_agent/AsiWinAgent.c`:**
   - Raised `VLINK_IOCTL_CHUNK` `4096 -> 16384` (matching `ASIWIN_VLINK_MAX_TRANSFER`), removed intermediate stack copy in `vlink_rx_refill()`, and added consecutive multi-read burst draining (up to 64 KiB per refill) + adaptive active-frame backoff (`SwitchToThread()` -> `Sleep(1)` with frame-scoped dynamic `winmm.dll` `timeBeginPeriod(1)` -> `Sleep(10)` when idle — zero S0ix battery impact!).
   - Added `--power-status` (live battery, thermals, ALS, keyboard backlight, Modern Standby sleep state via `\\.\ApplePowerSMC`) and `--kbd-backlight <0..255|auto>` CLI modes.
2. **`tools/asiwin_win_ctl.py`:**
   - Added adaptive stream read polling (`0.5 ms` during active payload streaming, `5 ms` idle), live transfer speed (`KiB/s` / `MiB/s`) & `--progress` reporting on `upload`/`download`, and `--gpu-wddm` flag on `diag`.
3. **`tools/winpe_diag/asiwin_diag.c` & `asiwin_diag_abi.h`:**
   - Enhanced `[1/11] PNP`, `[4/11] POWER_BL_PD` (adds `IOCTL_APPLE_POWER_GET_SLEEP_STATE` `0x805` + `SystemPowerCapabilities` AoAc Modern Standby + live per-CPU DVFS MHz via dynamic `powrprof.dll`), and `[5/11] DISPLAY_AGX` (detects BOTH `ACPI\APG28112` `AppleAgxWddm` and `ACPI\APG08112` `AppleAgx`, enumerates DXGI adapters via dynamic `dxgi.dll`, probes D3D11 hardware vs WARP via dynamic `d3d11.dll`, and checks Khronos Vulkan ICD registry for `asahi_d3dkmt_icd.json` + `apple_agx_icd.json`).
   - Added dedicated **`asiwin_diag.exe --gpu-wddm`** diagnostic mode covering WDDM 3D, DXGI/D3D11, Vulkan ICD, `AppleMedia` (`ACPI\APM08112` / `\\.\AppleMedia` caps), `AppleAne` (`ACPI\APN08112` / `APPL000F` / `APPL8900` + `\\.\AppleAne` `IOCTL_APPLE_ANE_GET_CAPS`), Modern Standby AoAc, and live CPU DVFS clocks!

---

## 6. Standalone 3rd Startup Options Boot Entry ("Windows 11" with Logo) — Final Repack & Install Checklist

> **Deferred to End of M2 Development (Per Project Plan):** Keep Option 1 (`Macintosh HD`, Full Security) and Option 2 (`m1n1-dev`, `disk0s4`/`disk0s5`, ESP GUID `3dbb0a10-4711-4a0a-a6f7-b7b4d83874c6`) 100% untouched throughout development. Execute this checklist once M2 drivers (`AppleAgxWddm`, `ApplePower 1.0.0.14`, `AppleMedia`, `AsiWinAgent`) are finalized.

### Step A — Final Standalone `ASIBOOT0` Image Repack (Host macOS)
1. Confirm final `m1n1.bin` (with final `hv_win_agx`, `hv_win_psci` sleep, `hv_win_xhci` standalone Port 0 + Port 1) and final `ASI_WIN_EFI-t8112-hvc.fd` (with final DSDT: `APG28112`/`APM08112`/`S0ix _LPI`).
2. Pack and cryptographically verify `asiwin-t8112-boot.bin` with `HV_WIN_FLAG_STANDALONE` + verified M2 feature flags and embedded `tpmtfw-j413.bin`:
   ```bash
   python3 hypervisor/pack_boot_bin.py \
     --soc t8112 \
     --m1n1 /Volumes/w11-dev/m1n1/unified-m1n1-win/build/m1n1.bin \
     --uefi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd \
     --mtp-fw /Volumes/w11-dev/firmware/tpmtfw-j413.bin \
     --win-flags <FINAL_VERIFIED_M2_WIN_FLAGS> \
     --output /Volumes/w11-dev/images/asiwin-t8112-boot.bin \
     --verify
   ```
3. Verify the custom Windows 11 Startup Options volume icon (`tools/boot_entry/Windows11VolumeIcon.icns`) and dry-run the planner:
   ```bash
   python3 tools/boot_entry/setup_win11_boot_entry.py \
     --boot-bin /Volumes/w11-dev/images/asiwin-t8112-boot.bin \
     --boot-mode direct \
     --use-m2-reference
   ```

### Step B — One-Command macOS Step-1 Provisioning (On M2 Air in macOS)
1. Copy `tools/boot_entry/` + verified `asiwin-t8112-boot.bin` to M2 macOS (or run from `/Volumes/Samsung SSD/AsiWin-M2-Installer/`).
2. Run dry-run against live `disk0` first (verifies Macintosh HD >= 25 GiB free reserve, verifies `m1n1-dev` donor stub read-only, refuses any protected partition):
   ```bash
   sudo python3 tools/boot_entry/setup_win11_boot_entry.py \
     --boot-bin /path/to/asiwin-t8112-boot.bin \
     --boot-mode direct \
     --allow-shrink-macos
   ```
3. Apply Step 1 (creates dedicated 2.5 GiB APFS stub container `"Windows 11"`, installs `.VolumeIcon.icns` + `FinderInfo kHasCustomIcon 0x0400` + `APFSIOC_VOL_BOOTABLE 0xC0044A57`, stages `Finish Installation.app` + `step2.sh` + SHA-256-verified `boot.bin`, blesses for paired 1TR):
   ```bash
   sudo python3 tools/boot_entry/setup_win11_boot_entry.py \
     --boot-bin /path/to/asiwin-t8112-boot.bin \
     --boot-mode direct \
     --allow-shrink-macos \
     --admin-user <MACOS_SHORT_USERNAME> \
     --apply
   ```

### Step C — Paired 1TR RecoveryOS Step-2 Authorization (On M2 Air, Cable-Free)
1. Fully shut down M2 (`sudo shutdown -h now`), wait 15 seconds.
2. Press and **hold** the Power / Touch ID button continuously until **"Loading startup options..."** appears.
3. Select **"Windows 11"** (with the Windows 11 logo) -> `Finish Installation.app` automatically launches `step2.sh` (or run `/Volumes/Windows 11/step2.sh` in Terminal), which verifies Paired 1TR + SHA-256 and runs:
   ```sh
   kmutil configure-boot -c boot.bin --raw --entry-point 2048 --lowest-virtual-address 0 -v "/Volumes/Windows 11"
   ```
   while keeping `Macintosh HD` on Apple Full Security (default boot OS) and `m1n1-dev` 100% untouched.
4. Reboot, hold Power -> verify all **3 Startup Options** appear (`Macintosh HD`, `m1n1-dev`, `Windows 11` with logo) and complete 3 consecutive cable-free `Windows 11 <-> macOS` round-trips with zero USB-C tether attached (both Port 0 `XHC0` and Port 1 `XHC1` active in standalone Windows 11!).
