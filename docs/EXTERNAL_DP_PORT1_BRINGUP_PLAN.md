# Apple MacBook Air M2 (`T8112` / `Mac14,2`) — DCP Hardware Brightness Verification & External DisplayPort 1.4 (`Port 1` `ATC1` + `DCPext`) Bring-Up Plan

> **Engineering Honesty & Source Verification Contract**
> Every file path, line number, register address, DART SID, IRQ number, ACPI AWFL bit, and driver state below was verified directly against the workspace source trees:
> - `drivers/apple-power/core/apple_atc_phy.{h,c}` & `drivers/apple-power/core/apple_ucm_pd.{h,c}` & `drivers/apple-power/win/apple_ucm_pd_kmdf.c`
> - `hardware/t8112_mac14_2.json`, `acpi/include/asi_acpi.h`, `acpi/src/profiles.c`
> - `/Volumes/w11-dev/m1n1/unified-m1n1-win/src/hv/{hv_win.h,hv.c,hv_win_xhci.c}` & `src/{display.c,dcp/dptx_port_ep.c,dcp/dptx_phy.c}`
> - `/Volumes/w11-dev/borealis-build/Glass/drivers/AppleAgxWddm/{AppleAgxWddm.inx,km/AppleAgxWddm.c,km/AppleAgxWddmDisplay.c}`
> - `/Volumes/w11-dev/borealis-build/Glass/drivers/AppleDisplay/{AppleDisplay.c,AppleDisplayInterfaces.c,AppleDisplayBrightnessCore.c,AppleDisplayRtkitPlatform.c,AppleDisplayDirectSessionPlatform.c,AppleDisplayDcpResourceCore.h,AppleDisplayRuntimeTelemetry.h}`

---

## Part 1: Live-M2 Verification Plan — DCP Hardware Panel Brightness (`AppleAgxWddm` / `AppleDisplay`)

### 1.1 Honest Architecture Audit: Three Distinct Brightness Backends

Windows 11 brightness (`WmiMonitorBrightness`, Quick Settings slider, and `Fn+F1`/`Fn+F2` HID Consumer Usages `0x70`/`0x6F`) behaves differently depending on which display driver and DCP mode is active:

| Mode / Driver | ACPI HID | Registry Gates | Exact Kernel / Hardware Path | Physical Panel LED Dimming? |
|---|---|---|---|---|
| **1. `AppleAgx` KMDOD (`1.0.0.10`)** | `ACPI\APG08112` | None | `AgxDdiSetBrightness` -> EL2 MMIO `0xF4008000+0x00` (`HV_WIN_BL_REG_DISPLAY_BL_PCT`) -> `hv_win_fb_shadow_set_brightness()` software RGB LUT scaling (`10%..100%`) | **NO** (RGB pixels attenuated in shadow blitter; backlight LEDs remain at boot luminance; zero battery savings) |
| **2. `AppleAgxWddm` Phase-2 (Current `T8112` INF default)** | `ACPI\APG28112` | `AppleAgxWddm.inx:3486-3487`: `EnableDcpTakeover=0`, `AppleDisplayDcpClientMode=0`; `EnableBrightnessV1` defaults enabled (`AppleDisplay.c:752`) | `AppleAgxWddm.c:2210-2222` sees `!unified_display_present` -> `AppleDisplayLibrarySetResourcelessInventory()` (inherited 2560×1664 UEFI GOP FB). `AppleDisplay.c:2648` latches `BrightnessInterfaceEnabled = (TakeoverActive \|\| DIRECT_BRIGHTNESS) && BrightnessV1Enabled` = **`FALSE`**. `QueryInterface` still returns v1/v2/v3 interfaces, so WMI/slider appear, **but `SetBrightness` returns `STATUS_DEVICE_NOT_READY` (`0xC00000A3`)** (`AppleDisplayInterfaces.c:221`). | **NO** (Phase-2 GOP-fallback mode has no DCP MMIO takeover yet; expected `last_brightness_status = 0xC00000A3` until Phase-3 DCP takeover is enabled) |
| **3. `AppleAgxWddm` Phase-3 (Direct DCP RTKit Takeover)** | `ACPI\APG28112` (after T8112 DCP `_CRS` + board table) | `Parameters\EnableDcpTakeover=1`, `Parameters\EnableBrightnessV1=1`, `HKR,, AppleDisplayDcpClientMode=1` (`AppleAgxWddm.inx:3696-3725`) | `AppleDisplaySetBrightness` / `AppleDisplaySetBrightness3` -> `asi_disp_brightness_percent_to_dac()` (`AppleDisplayBrightnessCore.c:178`) -> `AppleDisplayBrightnessApplyDesiredLocked()` (`AppleDisplay.c:1005`) -> `AppleDisplayRtkitPlatformApplyBrightness()` (`AppleDisplayRtkitPlatform.c:4151`) -> DCP A408 swap with `use_backlight=true`, `backlight_dac = dac`, `backlight_power = 0x40` (`AppleDisplayRtkitPlatform.c:2918-2922`) | **YES — TRUE HARDWARE LED BACKLIGHT DAC** (`2..500` SDR nits via Asahi 2-part DAC interpolation curve, `dac = val * 16`, measurable battery watt reduction) |

> **Critical Code-Verified Finding for T8112 (`Mac14,2`):**
> 1. In `Glass/drivers/AppleAgxWddm/AppleAgxWddm.inx`:
>    - Line `3702` (`HKR, Parameters, EnableBrightnessV1, %REG_DWORD%, 1`) sits in `[AppleAgxWddm_SoftwareDeviceSettings]` for **`ACPI\NTAS0024` (J414s / M2 Pro/Max)**, NOT in `[AppleAgxWddm_T8112_Settings]` (`lines 3479-3491`)!
>    - Although `AppleDisplayBrightnessV1Enabled()` (`AppleDisplay.c:735-753`) now defaults to `TRUE` unless `EnableBrightnessV1` is explicitly set to `0`, `[AppleAgxWddm_T8112_Settings]` explicitly sets `EnableDcpTakeover=0` and `AppleDisplayDcpClientMode=0` (`lines 3486-3487`), which forces `TakeoverActive = FALSE` and therefore `Device->BrightnessInterfaceEnabled = FALSE` (`AppleDisplay.c:2648`).
> 2. In `Glass/drivers/AppleDisplay/AppleDisplayDcpResourceCore.h:13-24`, `expected_memory[]` currently hardcodes **J414s (`T6020`)** DCP addresses (`0x388000000`, `0x38930C000`, `0x389304000`, `0x389320000`, `0x389344000`, `0x389800000`), whereas **T8112 (`Mac14,2`)** internal DCP lives at:
>    - `disp0 reg[0]`: `0x230000000` (`0x61C000`)
>    - `dart-dcp reg[0]`: `0x23130C000` (`0x4000`, `dart,t8110`, SID `5`)
>    - `dart-disp0 reg[0]`: `0x231304000` (`0x4000`, `dart,t8110`, SID `0` + SID `4`)
>    - `disp0 reg[1]`: `0x231320000` (`0x4000`)
>    - `disp0 reg[2]`: `0x231344000` (`0x4000`)
>    - `disp0 reg[3]`: `0x231800000` (`0x800000`; contains `dcp` ASC @ `+0x400000` = `0x231C00000`, mailbox @ `+0x408000` = `0x231C08000`)
>    - `dcp` IRQs in `hardware/t8112_mac14_2.json`: `[536, 535, 538, 537]` — **all collide with PCIe MSI `[512..703]`** and require remapping only the `recv-not-empty` line to a dedicated platform SPI outside `[512..703]` (never grant send-empty/recv-empty level lines, which storm at DIRQL per `AppleDisplayDcpResourceCore.c:23-25`).

### 1.2 Live-M2 Verification Procedure (Staged Gates B1 & B2)

#### Gate B1 — Immediate Live Verification on Current `AppleAgxWddm` Phase-2 (`ACPI\APG28112`)
Run elevated inside live Windows 11 ARM64 on M2 (or via `asiwin_win_ctl.py exec`):

1. **Verify active display adapter, INF parameters, and `AppleInput` FnMode:**
   ```powershell
   # Confirm ACPI\APG28112 is active with Problem=0
   Get-PnpDevice -InstanceId 'ACPI\APG28112\*' | Format-Table Status, Class, FriendlyName, InstanceId

   # Inspect software driver key parameters (EnableDcpTakeover, EnableBrightnessV1, AppleDisplayDcpClientMode)
   $drvKey = (Get-PnpDeviceProperty -InstanceId (Get-PnpDevice -InstanceId 'ACPI\APG28112\*').InstanceId -KeyName 'DEVPKEY_Device_Driver').Data
   Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$drvKey" | Select-Object AgxwStartMode, AppleDisplayDcpClientMode
   Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$drvKey\Parameters" -ErrorAction SilentlyContinue

   # Optional: set AppleInput 1.0.0.12 to Mac media-first mode so bare F1/F2 adjust brightness
   C:\AsiWin\AsiWinAgent.exe --fn-mode mac --globe-switch on
   ```
2. **Verify `WmiMonitorBrightness` & `DXGK_BRIGHTNESS_INTERFACE` enumeration:**
   ```powershell
   Get-CimInstance -Namespace root/wmi -ClassName WmiMonitorBrightness |
     Select-Object InstanceName, CurrentBrightness, Levels, Active

   # Exercise SetBrightness via WMI (triggers AppleDisplaySetBrightness / AppleDisplaySetBrightness3)
   $bm = Get-CimInstance -Namespace root/wmi -ClassName WmiMonitorBrightnessMethods
   Invoke-CimMethod -InputObject $bm -MethodName WmiSetBrightness -Arguments @{ Timeout = 1; Brightness = 25 }
   Start-Sleep -Seconds 1
   Invoke-CimMethod -InputObject $bm -MethodName WmiSetBrightness -Arguments @{ Timeout = 1; Brightness = 85 }
   ```
3. **Verify `Fn+F1` / `Fn+F2` hotkey plumbing (`AppleInput` -> `monitor.sys` -> `AppleDisplay`):**
   - With `--fn-mode standard`: press `Fn+F1` (3×) and `Fn+F2` (3×).
   - With `--fn-mode mac` (after driver reload/reboot): press bare `F1` (3×) and `F2` (3×).
   - Confirm the Windows 11 brightness OSD banner appears and `WmiMonitorBrightness.CurrentBrightness` steps cleanly in both directions.
4. **Decode durable `AppleDisplayRuntimeTelemetryV1` (`ADRT` v5, 424 bytes) from the PnP hardware key:**
   ```powershell
   $id = (Get-PnpDevice -InstanceId 'ACPI\APG28112\*').InstanceId
   $raw = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Enum\$id\Device Parameters").AppleDisplayRuntimeTelemetryV1
   # Verify signature == 0x54524441 ("ADRT"), version == 5, size == 424
   $sig  = [BitConverter]::ToUInt32($raw, 0)
   $ver  = [BitConverter]::ToUInt32($raw, 4)
   $samp = [BitConverter]::ToUInt32($raw, 12)
   # v5 brightness block starts at byte offset 364 (424 - 15*4):
   $off = 364
   [PSCustomObject]@{
     SignatureHex             = ('0x{0:X8}' -f $sig)
     Version                  = $ver
     BrightnessSampled        = (($samp -band 0x40) -ne 0)
     InterfaceQueries         = [BitConverter]::ToUInt32($raw, $off + 0)
     InterfaceRejections      = [BitConverter]::ToUInt32($raw, $off + 4)
     GetPossibleCalls         = [BitConverter]::ToUInt32($raw, $off + 8)
     GetCalls                 = [BitConverter]::ToUInt32($raw, $off + 12)
     SetCalls                 = [BitConverter]::ToUInt32($raw, $off + 16)
     SetFailures              = [BitConverter]::ToUInt32($raw, $off + 20)
     LastBrightnessStatusHex  = ('0x{0:X8}' -f [BitConverter]::ToUInt32($raw, $off + 24))
     DesiredPercent           = [BitConverter]::ToUInt32($raw, $off + 28)
     DesiredNits              = [BitConverter]::ToUInt32($raw, $off + 32)
     DesiredDacHex            = ('0x{0:X8}' -f [BitConverter]::ToUInt32($raw, $off + 36))
     AppliedPercent           = [BitConverter]::ToUInt32($raw, $off + 40)
     AppliedNits              = [BitConverter]::ToUInt32($raw, $off + 44)
     AppliedDacHex            = ('0x{0:X8}' -f [BitConverter]::ToUInt32($raw, $off + 48))
     UpdatePending            = [BitConverter]::ToUInt32($raw, $off + 52)
     ApplyCount               = [BitConverter]::ToUInt32($raw, $off + 56)
   } | Format-List
   ```
   - **Expected Gate B1 result (Phase-2 GOP fallback, `EnableDcpTakeover=0`):**
     `BrightnessSampled = True`, `InterfaceQueries >= 1`, `InterfaceRejections = 0`, `SetCalls > 0`, `LastBrightnessStatusHex = 0xC00000A3` (`STATUS_DEVICE_NOT_READY`) — confirming the entire Windows WMI/OSD/HID hotkey pipeline reaches `AppleDisplaySetBrightness` cleanly and is waiting solely on Phase-3 DCP takeover.

#### Gate B2 — Live Verification of True DCP Hardware Panel Backlight (`AppleDisplayRtkitPlatformApplyBrightness`)
Once T8112 internal DCP resources (`0x230000000`–`0x231800000` + remapped recv-not-empty SPI) are parameterized in `AppleDisplayDcpResourceCore` / `APG28112` `_CRS`, and `[AppleAgxWddm_T8112_Settings]` ships with `EnableDcpTakeover=1`, `EnableBrightnessV1=1`, `AppleDisplayDcpClientMode=1`:

1. **Confirm `DcpTakeoverActive=1` and `IomfbClientOpen=1`** in `AppleDisplayStartTelemetryV1` (no `dcp_rtkit_crashed`).
2. **Run the WMI + `Fn+F1`/`Fn+F2` sweep (`10%` -> `50%` -> `100%` -> `20%`)** and re-read `AppleDisplayRuntimeTelemetryV1`:
   - `LastBrightnessStatusHex == 0x00000000` (`STATUS_SUCCESS`)
   - `SetFailures == 0`
   - `UpdatePending == 0`
   - `ApplyCount >= SetCalls` (monotonic increment on every A408 swap)
   - `AppliedPercent == DesiredPercent`, `AppliedNits == DesiredNits`, `AppliedDacHex == DesiredDacHex` (e.g., `20%` -> `102 nits`, `100%` -> `500 nits`, `1%` -> `7 nits`).
3. **Verify Physical Backlight LED Power Delta via SMC (`AsiWinAgent --power-status` on Battery):**
   - Unplug MagSafe/USB-C charger, close heavy apps, wait 15 s for steady state.
   - Set brightness `100%`, sample `AsiWinAgent.exe --power-status` (`BatteryRateMw` averaged over 3 samples 5 s apart).
   - Set brightness `10%`, wait 10 s, re-sample `AsiWinAgent.exe --power-status`.
   - **Pass criterion:** physical backlight visibly dims **with black levels dropping proportionally** AND steady-state discharge power (`|BatteryRateMw|`) drops by **>= 1,500 mW** (typical MacBook Air M2 13.6" Liquid Retina LED backlight delta from 500 nits to ~52 nits is ~2.0–3.2 W).
4. **Verify ALS Auto-Brightness & Modern Standby D3/D0 Replay:**
   - Enable *Settings -> System -> Display -> Brightness -> Change brightness automatically when lighting changes*; cover/uncover the webcam bezel ALS sensor and confirm `AsiWinAgent.exe --power-status` `AlsLux` tracks and `AppliedNits` updates automatically.
   - Blank display (`D3`) and wake (`D0`): confirm `AppleDisplay.c:236` / `AppleDisplayAsync.c` replays `DesiredBrightnessDac` cleanly without resetting to boot default (`99 nits` / `0x58F058D0`).
5. **Fast Bisect / Rollback Toggle:**
   - Setting `HKLM:\...\Control\Class\<drvKey>\Parameters\EnableBrightnessV1 = 0` disables brightness cleanly without touching 3D GPU or DCP scanout.

---

## Part 2: External DisplayPort 1.4 over USB-C Port 1 (`ATC1` + `DCPext`) Bring-Up Architecture

### 2.1 Verified T8112 (`Mac14,2`) Hardware Inventory (`hardware/t8112_mac14_2.json`)

| Subsystem / ADT Node | Compatible | Physical MMIO Base + Size | AIC2 IRQs (T8112) | DART SIDs / Notes |
|---|---|---|---|---|
| **USB-C PD I2C (`i2c0`)** | `i2c,t8101` | `0x235010000` (`0x4000`) | `761` | TI CD3217 Port 0 @ `0x38` (tether read-only `"DBMa"`), **Port 1 @ `0x3F`** (live active) |
| **USB-C Port 1 PHY (`atc-phy1`)** | `atc-phy,t8112` | `reg[0]` `0x502A90000` (`0x4000`, LPDPTX/pipehandler)<br>`reg[1]` `0x502800000` (`0x4000`, USB2PHY)<br>`reg[2]` `0x503020000` (`0x4000`, ACIOPHY)<br>`reg[3]` `0x503000000` (`0x4000`, core PHY; `reg[4..27]` span `0x503000800..0x503054000`) | None | Companion to `usb-drd1` (`XHC1`, `0x502280000`, IRQs `1112..1115`, `1071`). `reg[28]` aliases `atc1-dpxbar` (`0x50304C000`). |
| **Port 1 DP Crossbar (`atc1-dpxbar`)** | `atc-dpxbar,t8112` | `0x50304C000` (`0x4000`) | None | Routes `dispext0` DP TX stream onto `atc-phy1` DP lanes (Pin C/E 4-lane or Pin D 2-lane + USB3) |
| **External Display Pipe (`dispext0`)** | `dispext0,t8112` | `reg[0]` `0x270000000` (`0x61C000`)<br>`reg[1]` `0x271320000` (`0x4000`)<br>`reg[2]` `0x271344000` (`0x4000`)<br>`reg[3]` `0x271800000` (`0x800000`) | `584, 587, 586, 585, 592, 582, 596` | `reg[4..6]` are shared PMGR/MCC apertures (`0x23B3D0000`, `0x23B730000`, `0x23BC3C000`) — owned by EL2/PMGR, never pass raw to Windows |
| **External DCP RTKit (`dcpext`)** | `iop,ascwrap-v4` | `reg[0]` `0x271C00000` (`0x6C000`, ASC/AKF mailbox)<br>`reg[1]` `0x271850000` (`0x4000`) | `578, 578, 581, 580` | **Note ADT name on T8112 is `/arm-io/dcpext`** (vs `/arm-io/dcpext0` on T602x). All 4 IRQs collide with PCIe MSI `[512..703]` -> **must remap recv-not-empty (`581`) to platform SPI `723`!** |
| **Scanout IOMMU (`dart-dispext0`)** | `dart,t8110` | `reg[0]` `0x271304000` (`0x4000`)<br>`reg[1]` `0x271300000` (`0x4000`) | `593` (in MSI range) | `sid=0` (`mapper-dispext0`), `sid=4` (`mapper-dispext0-piodma`); `vm_base=0x0`, `vm_size=0xFFFFF0000` |
| **RTKit Firmware IOMMU (`dart-dcpext`)** | `dart,t8110` | `reg[0]` `0x27130C000` (`0x4000`) | `593` (in MSI range) | `sid=5` (`mapper-dcpext`); `vm_base=0x800000000`, `vm_size=0x7FFFF0000` |

### 2.2 End-to-End Architecture Diagram

```mermaid
flowchart LR
    subgraph P0["USB-C Port 0 (TETHER PROTECTED — NEVER TOUCHED)"]
        CD0["CD3217 @ 0x38\nMode='DBMa' (Read-Only)"]
        PHY0["atc-phy0 + usb-drd0\n[0x382000000..0x384000000)\nEL2 skip_mask=1u + Deny List"]
        VLINK["m1n1 USB CDC VLink\n& uartproxy Tether"]
        CD0 -.-> PHY0 -.-> VLINK
    end

    subgraph P1["USB-C Port 1 (External DP 1.4 + XHC1 Concurrent)"]
        CD1["CD3217 @ 0x3F (i2c0)\nSTATUS + DATA_STATUS\n(Pin C/E 4-lane or Pin D 2-lane + HPD)"]
        UCM["ApplePower.sys (UCM0)\napple_ucm_pd.c + IOCTL 0x804\nGET_DP_ALTMODE"]
        EL2PHY["EL2 Atomic PHY HVC (m1n1)\natc-phy1 tunables + atc1-dpxbar\n(0x50304C000) + lpdptx + XHC1 sync"]
        DCPEXT["/arm-io/dcpext (0x271C00000)\n+ dispext0 (0x270000000)\n+ dart-dispext0 (SID 0) / dart-dcpext (SID 5)\nSPI 723 (remapped from AIC 581)"]
        WDDM["AppleAgxWddm / AppleDisplay\nVidPn Source 1 -> Target 1 (DP External)\ndptx-port EPIC + EDID + Independent Flips"]

        CD1 --> UCM
        UCM -->|"Pin C/D/E + Orientation + HPD"| EL2PHY
        UCM -->|"IOCTL 0x804 HPD Edge"| WDDM
        WDDM -->|"dptx-port link rate / lanes"| EL2PHY
        WDDM <-->|"RTKit A408 / IOMFB / dptx-port"| DCPEXT
        EL2PHY -->|"DP 1.4 HBR3 (up to 4K120 / 6K60 DSC)"| MON["External USB-C DP 1.4 /\nHDMI 2.0 Monitor"]
        DCPEXT --> EL2PHY
    end
```

### 2.3 Non-Negotiable Port 0 Tether Protection Invariants (`skip_mask = 1u`)

Every single External DP change MUST preserve all **five** independent Port 0 guards currently enforced in the repository:

1. **EL2 xHCI Handoff (`hv_win_xhci.c:977-983`):** `u32 skip_mask = 1u;` whenever `!hv_win_standalone` (plus dynamic `uartproxy_iodev` bit). Port 0 `usb-drd0` and `atc-phy0` are never detached or reset while tethered.
2. **EL2 `HV_WIN_FLAG_EXT_DP` (`0x400`) Stage-2 Guard (`hv_win.h:189-227`, `hv.c:1565-1657`):**
   - `hv_win_ext_dp_node_allowed()` hard-refuses any ADT node containing `atc-phy0`, `atc0`, `usb-drd0`, `dart-usb0`, `acio0`, or `apciec0` while `!hv_win_standalone`.
   - `hv_win_ext_dp_addr_allowed()` hard-refuses the entire Port 0 aperture `[0x382000000, 0x384000000)` across all Apple Silicon SoCs while `!hv_win_standalone` (and additionally guards T6040/T6041 PMGR1 `0x502800000`).
   - `hv_win_ext_dp_map_mmio()` builds an additional live runtime `deny_base[]` table from Port 0 ADT nodes and skips `ATC1` entirely if `uartproxy_iodev == IODEV_USB0 + 1`.
3. **ACPI DSDT (`acpi/src/profiles.c:482-493`, `acpi/include/asi_acpi.h:463`):**
   - `ATC0` (`ACPI\APPL000C`, `_UID 0`) has `awfl_mask = 0, enabled = 0` (`_STA = 0x00` permanently unless an explicit unsafe flag is passed).
   - `ATC1` (`ACPI\APPL000C`, `_UID 1`) is gated exclusively behind `ASI_ACPI_AWFL_EXT_DP` (`BIT(20) = 0x00100000`, unlocked only when `HV_WIN_FLAG_EXT_DP` `0x400` is set).
4. **`ApplePower` CD3217 PD Core (`drivers/apple-power/core/apple_ucm_pd.c:577, 616, 781`):**
   - Any port whose `MODE` register reads `"DBMa"` (Port 0 KIS debug tether) is forced strictly read-only: zero `INT_MASK1`, `INT_CLEAR1`, or `CMD1` writes, and `hotplug.recycle_pending` is forced `false`.
5. **`ApplePower` ATC-PHY KMDF (`drivers/apple-power/win/apple_ucm_pd_kmdf.c:1479, 1511`):**
   - `AppleAtcEvtPrepareHardware` refuses mapping any Port 0 BAR (`candPort != 0u`) and initializes `dev->Phy` in passive/protected mode (`apple_atc_phy_init_protected`) because `core/apple_atc_phy.h` offsets (`+0x0000..+0x0110`) are **synthetic** and do NOT match real T8112 ATCPHY silicon (`+0x20000/+0x20008` + ADT tunables). Real PHY MMIO sequencing MUST stay atomic in EL2 (or use verified T8112 tunables), never synthetic offsets!

### 2.4 Honest Audit of Current Code vs Remaining Gaps

| Layer | Already Implemented | Exact Remaining Gap |
|---|---|---|
| **CD3217 PD & DP Alt-Mode Detection** (`drivers/apple-power/core/apple_ucm_pd.c`) | Live `i2c0` polling of Port 1 (`0x3F`), `DATA_STATUS` decode (`DP_CONNECTION`, Pin C/D/E, `DP_HPD_LEVEL`, `DP_HPD_IRQ`), VDM handler (`apple_ucm_pd_handle_dp_vdm`), and `IOCTL_APPLE_POWER_GET_DP_ALTMODE` (`0x804`) | Add event/callback or WMI/IRP notification so display driver wakes immediately on Port 1 HPD edge instead of polling; keep `usb_hotplug_update()` from falsely triggering an `XHC1` recycle on DP-only Pin C/E attaches where no USB host device appeared. |
| **ATC1 PHY & `atc1-dpxbar` Crossbar** (`drivers/apple-power/core/apple_atc_phy.c`, `m1n1/src/dcp/dptx_phy.c`) | Pure DP 1.4 HBR3 + DSC 1.2 bandwidth calculator (`apple_atc_phy_calc_dp_caps`), logical state machine, and `m1n1` `dptx_phy.c` reference implementation (`dptx_phy_activate`, `set_active_lane_count`, `set_link_rate`) | `apple_atc_phy.h` MMIO offsets are synthetic (`apple_ucm_pd_kmdf.c:1506`); real T8112 `atc-phy1` requires ADT tunables + `atc1-dpxbar` (`0x50304C000`) mux control + Pin D USB3+DP coexistence without breaking `XHC1` (`usb-drd1`). |
| **EL2 Stage-2 & IRQ Routing** (`m1n1/src/hv/hv.c:1593-1657`) | `HV_WIN_FLAG_EXT_DP` (`0x400`) maps `atc-phy1[0..3]`, `atc1-dpxbar[0]`, `dcpext[0..1]`, `dispext0[0..1]` with strict Port 0 deny-list | **Missing in `hv_win_ext_dp_map_mmio()`:** (a) `dispext0[2]` (`0x271344000`) & `dispext0[3]` (`0x271800000`, 8 MiB), (b) `dart-dispext0` (`0x271304000` + `0x271300000`) & `dart-dcpext` (`0x27130C000`), (c) `dcpext` firmware carveout reservation (port from `kboot.c:2201`), (d) PMGR power-on of `DISPEXT_CPU0` + `dart-dispext0` + `dart-dcpext`, (e) AIC IRQ `581` (`dcpext` recv-not-empty) remap to platform SPI `723` (outside MSI `[512..703]`), (f) EL2 atomic Port 1 DP-PHY HVC. |
| **ACPI DSDT** (`acpi/src/profiles.c:488-493`) | `ATC1` (`APPL000C`, `_UID 1`, 4 BARs) gated on `ASI_ACPI_AWFL_EXT_DP` (`BIT(20)`) | No ACPI device or resource descriptors yet for `dispext0` + `dcpext` + `dart-dispext0` + `dart-dcpext` + SPI `723` (gated on `ASI_ACPI_AWFL_EXT_DP`). |
| **Display Driver (`Glass/drivers/AppleDisplay` + `AppleAgxWddm`)** | Single-pipe internal panel DCP takeover (`AppleDisplayRtkitPlatform.c`), DART scanout (`AppleDisplayDartPlatform.c`), v3 GPU flip bridge (`AppleAgxWddmDisplay.c`). (`AppleAgx` KMDOD `agx_kmdod.c` has `AGX_TARGET_EXTERNAL_DP` VidPn skeleton only.) | **Zero `dcpext` / `dptx-port` / multi-target VidPn support** in `Glass/drivers/AppleDisplay` today (`AppleDisplayDcpResourceCore.h` is hardcoded to a single internal J414s DCP; `Run->External` in `AppleDisplayDirectSessionPlatform.c` refers to external GPU scanout surfaces on the internal panel, NOT an external monitor). |

---

### 2.5 Concrete Step-by-Step Bring-Up Plan (5 Staged, Fail-Closed Phases)

#### Phase E0 — Pre-Flight Live Port 1 Telemetry (Zero Code Risk, Executable Today)
- Boot live M2 tethered on **Port 0** (`skip_mask = 1u`) with `HV_WIN_FLAG_POWER` (`0x80`).
- Connect a USB-C-to-DP1.4 cable (Pin C/E, 4-lane) and then a USB-C DP+USB3 hub (Pin D, 2-lane + USB3) to **Port 1**.
- Verify via `AsiWinAgent.exe --usb-status` and `IOCTL_APPLE_POWER_GET_DP_ALTMODE` (`0x804`, `port_idx=1`):
  - Port 0 remains `mode="DBMa"`, `EL2=[SKIPPED]`, zero I2C errors, VLink uninterrupted.
  - Port 1 CD3217 (`0x3F`) reports `plug=1`, `data_status` bit 8 (`DP_CONNECTION=1`), bit 15 (`DP_HPD_LEVEL=1`), and accurate Pin C/D/E + CC1/CC2 orientation flip.
- **Safety gate:** confirm plugging/unplugging a pure DP monitor on Port 1 does NOT trigger spurious `XHC1` recycles or `Bugcheck 0x144`.

#### Phase E1 — Complete EL2 `HV_WIN_FLAG_EXT_DP` (`0x400`) Mapping, IRQ Remap & Atomic Port 1 PHY HVC
1. **Expand `hv_win_ext_dp_map_mmio()` (`m1n1/src/hv/hv.c:1593-1657`):**
   - Keep `deny_base[]`, `hv_win_ext_dp_node_allowed()`, and `hv_win_ext_dp_addr_allowed()` 100% intact (`Port 0` `[0x382000000, 0x384000000)` permanently denied when `!hv_win_standalone`).
   - Map all required external display windows from live ADT:
     - `/arm-io/dispext0`: `reg[0]` (`0x270000000`), `reg[1]` (`0x271320000`), `reg[2]` (`0x271344000`), `reg[3]` (`0x271800000`, 8 MiB). (Do NOT map `reg[4..6]` shared PMGR windows.)
     - `/arm-io/dcpext` (and `/arm-io/dcpext0` on T602x): `reg[0]` (`0x271C00000`, `0x6C000`), `reg[1]` (`0x271850000`, `0x4000`).
     - `/arm-io/dart-dispext0`: `reg[0]` (`0x271304000`), `reg[1]` (`0x271300000`).
     - `/arm-io/dart-dcpext`: `reg[0]` (`0x27130C000`).
   - Power-enable PMGR domains `DISPEXT_CPU0`, `/arm-io/dart-dispext0`, `/arm-io/dart-dcpext`, `/arm-io/dispext0`, `/arm-io/dcpext`, `/arm-io/atc-phy1`, and `/arm-io/atc1-dpxbar`.
   - Reserve `dcpext` RTKit firmware memory carveout in the guest UEFI memory map (reusing `dt_carveout_reserved_regions("dcpext", ...)` from `m1n1/src/kboot.c:2201`) so Windows never allocates OS RAM on top of `dcpext` firmware!
2. **Remap `dcpext` Mailbox Interrupt out of PCIe MSI `[512..703]`:**
   - Route ONLY `dcpext` `recv-not-empty` (T8112 AIC IRQ `581`) to dedicated platform **SPI `723`** (`ASI_GIC_PLAT_DCPEXT_SPI`, right after `ANE0` SPI `722`). Never route send-empty/recv-empty level lines.
3. **Add Atomic EL2 HVC `HV_WIN_HVC_EXT_DP_PHY_CTRL` (Port 1 ONLY while tethered):**
   - Reject `port_idx == 0` with `-EACCES` whenever `!hv_win_standalone` (or if `skip_mask & (1u << port_idx)`).
   - Sub-ops executed atomically in EL2 using real ADT tunables + existing `m1n1` `src/dcp/dptx_phy.c` + `atc1-dpxbar` (`0x50304C000`) mux control:
     - `OP_SET_MUX(port=1, mode={OFF, USB3, DP_4LANE, USB3_DP_2LANE}, flipped, pin)` -> applies T8112 `atc-phy1` DP/USB3 crossbar tunables without disturbing `XHC1` in Pin D mode.
     - `OP_DPTX_ACTIVATE(port=1)` / `OP_DPTX_SET_LANES(port=1, lanes)` / `OP_DPTX_SET_RATE(port=1, rate_mbps)` / `OP_DPTX_MUX_SELECT(port=1, dispext=0)` -> directly services `dcpext`'s `dptx-port` EPIC AP-calls (`dptx_port_ep.c:261-380`).
   - Add host unit tests in `hypervisor/tests/test_hv_win.c` proving Port 0 hard-refusal on every sub-op and every MMIO window.

#### Phase E2 — ACPI DSDT `DXP0` External Display Resources (`ASI_ACPI_AWFL_EXT_DP`)
- Keep `ATC1` (`ACPI\APPL000C`, `_UID 1`) gated on `ASI_ACPI_AWFL_EXT_DP` (`BIT(20)`).
- Append a clean, non-overlapping external display resource block (either as child/companion `_CRS` on `APG28112` when `AWFL_EXT_DP` is set, or as a dedicated `Device (DXP0)` with `_HID "APD18112"` / `_STA` gated on `AWFL_EXT_DP`) declaring:
  - `0x270000000` (`0x61C000`, `dispext0 reg[0]`)
  - `0x27130C000` (`0x4000`, `dart-dcpext`)
  - `0x271304000` (`0x4000`, `dart-dispext0`)
  - `0x271320000` (`0x4000`, `dispext0 reg[1]`)
  - `0x271344000` (`0x4000`, `dispext0 reg[2]`)
  - `0x271800000` (`0x800000`, `dispext0 reg[3]`, containing `dcpext` ASC @ `0x271C00000`)
  - `Interrupt` GSIV `723 + 32` (SPI `723`, level-active high)
- Add `acpi/tests/test_asi_acpi.c` assertions: zero MMIO overlap against `ATC1`/`XHC1`/`AGX0`, `_STA=0x00` when `AWFL_EXT_DP=0`, and zero Port 0 `[0x382000000..0x384000000)` addresses ever emitted.

#### Phase E3 — `dcpext` RTKit Session, `dptx-port` EPIC Service & Sink EDID Bring-Up
- Parameterize `AppleDisplayDcpResourceCore` to support both **internal T8112 `dcp`** (`0x230000000..`) and **external T8112 `dcpext`** (`0x270000000..`) resource tables (eliminating J414s-only hardcoding).
- Add a clean `AppleDisplayDptxPortEp` module inside `Glass/drivers/AppleDisplay/` implementing the `dptx-port` EPIC service callbacks (direct port of `m1n1/src/dcp/dptx_port_ep.c`):
  - `dptxport_connect(port=1, output=dptx_phy_dcp_output, die=0)` triggered on Port 1 HPD high (`IOCTL_APPLE_POWER_GET_DP_ALTMODE`).
  - `get_max_lane_count` (4 for Pin C/E, 2 for Pin D), `set_active_lane_count`, `set_link_rate` (`RBR`/`HBR`/`HBR2`/`HBR3`), `did_change_link_config` -> invokes `HV_WIN_HVC_EXT_DP_PHY_CTRL` so `atc-phy1` + `atc1-dpxbar` lock in lockstep with `dcpext` link training.
- Bring up `dcpext` RTKit (`0x271C00000`, `dart-dcpext` SID `5`, `dart-dispext0` SID `0`), perform live DP AUX EDID read, and log parsed sink timing modes (`1920x1080@60`, `2560x1440@60`, `3840x2160@60`, `3840x2160@120`) to durable telemetry (`AppleDisplayExtTelemetryV1`) before exposing VidPn Target #1 to DWM.

#### Phase E4 — Dual-Target VidPn (`Source 0 -> Retina`, `Source 1 -> External DP 1.4`) & Live Hot-Plug
1. **Adapter Topology (`AppleAgxWddm` / `AppleDisplay`):**
   - Advertise `NumberOfVideoPresentSources = 2`, `NumberOfChildren = 2`:
     - `ChildUid 0` (`Target 0`): `D3DKMDT_VOT_INTERNAL` (2560×1664 Retina panel, `dcp` / `disp0`, owns `DXGK_BRIGHTNESS_INTERFACE`).
     - `ChildUid 1` (`Target 1`): `D3DKMDT_VOT_DISPLAYPORT_EXTERNAL` (`HpdAwarenessInterruptible`, `dcpext` / `dispext0`).
2. **Hot-Plug & Hot-Unplug Flow:**
   - **Plug:** `ApplePower` `UCM0` detects Port 1 `DP_CONNECTION=1, HPD=1` -> EL2 HVC programs `atc-phy1` + `atc1-dpxbar` -> `dcpext` trains DP 1.4 link and caches sink EDID -> `AppleAgxWddm` calls `DxgkCbIndicateChildStatus(Target 1, StatusConnection = TRUE)` -> `DxgkDdiQueryDeviceDescriptor(Target 1)` returns real sink EDID -> DWM commits dual VidPn (`Extend` or `Duplicate`) -> `Source 1` GPU primaries map into `dart-dispext0` SID `0` and flip via `dcpext` A408 swaps (with SPI `723` D589/D590 completion).
   - **Unplug:** `UCM0` / `dcpext` HPD low -> `DxgkCbIndicateChildStatus(Target 1, StatusConnection = FALSE)` -> drain in-flight `dispext0` flips -> unmap `dart-dispext0` SID `0` allocations -> `dptxport_disconnect` -> EL2 HVC cleanly drops DP lanes (preserving USB3 lanes if Pin D hub remains plugged, or clamping PHY if unplugged). Internal panel (`Target 0`) experiences **zero** flicker or drop.

#### Phase E5 — Live-M2 Acceptance & Safety Verification Matrix

| Test Case | Exact Command / Action | Mandatory Pass Criterion |
|---|---|---|
| **1. Port 0 Tether Integrity** | Boot with `--flags` including `0x400` (`HV_WIN_FLAG_EXT_DP`); run `asiwin_win_ctl.py ping` + 10 MiB VLink upload before, during, and after 10× Port 1 monitor hot-plugs | **Zero** VLink drops, `skip_mask = 0x1`, Port 0 `EL2=[SKIPPED]`, zero `HV WIN EXT-DP: REFUSED` errors |
| **2. Pin C/E 4-Lane DP 1.4 Bring-Up** | Plug native USB-C-to-DP1.4 monitor (4K@60Hz / 1080p@60Hz) into Port 1 | Real EDID reported in Windows Display Settings; Extended & Duplicate desktops render smoothly via `AppleAgxWddm` GPU + `dcpext` D589 vsync |
| **3. Pin D Concurrent DP + USB 3.2 (`XHC1`)** | Plug USB-C dock with HDMI/DP monitor + USB 3.0 flash drive into Port 1 | Both 2-lane DP 1.4 display (`4K@60Hz` or `1440p@60Hz`) AND USB 3.2 SuperSpeed mass storage on `XHC1` operate concurrently with zero disconnect or Bugcheck `0x144` |
| **4. Hot-Unplug / Replug Stability (10×)** | Physically yank & replug Port 1 cable 10× (both normal CC1 and flipped CC2 orientations) | Clean `DxgkCbIndicateChildStatus` transitions, zero DART faults on `dart-dispext0`/`dart-dcpext`, zero `0x116` TDR, internal panel uninterrupted |
| **5. Modern Standby & Brightness Isolation** | Adjust internal panel brightness (`Fn+F1/F2` + slider) and enter/exit Modern Standby (`S0ix`) with external DP attached | Brightness controls affect `Target 0` only; both displays recover cleanly after wake |
| **6. Fail-Closed Rollback** | Boot without `0x400` (`HV_WIN_FLAG_EXT_DP = 0`) | `ATC1` and `DXP0` report `_STA = 0x00`; system boots identically to baseline with zero behavioral change |
