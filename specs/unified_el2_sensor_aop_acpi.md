# SPEC-EL2-002: Unified EL2 Sensor/Control Page (`0xF4008000`), AOP RTKit/EPIC v2 Bridge, VHF HID Sensors, ACPI Laptop Platform (`TZ00`/`LID0`/`GED0`/`PM_MOBILE`), `AUD0`/`CAM0` Extensions & `AppleAns` EL2 Recovery

---

## 1. Метаданные и владение (Ownership)

- **Spec ID:** `SPEC-EL2-002`
- **Название:** Unified EL2 Sensor/Control MMIO Page (`0xF4008000`), AOP EPIC v2 Bridge, VHF HID Sensor Collection, ACPI Laptop Platform & `AppleAns` EL2 Reset Recovery
- **Статус:** `FROZEN`
- **Целевые SoC:** `T8103 (M1)` / `T8112 (M2)` / `T6020/T6021 (M2 Pro/Max)` / `T8132 (M4)` / `T6041 (M4 Max)`
- **Затронутые слои:** `[x] EL2 (m1n1)` `[x] EDK2/ACPI` `[x] INF` `[x] Kernel Driver (.sys)` `[ ] Usermode (.dll/ICD)` `[x] Tooling/Scripts`
- **Контракты SSOT:** [hardware_contracts.json](file:///Users/nikitasyzdykov/Desktop/w11/specs/hardware_contracts.json) + [verify_specs.py](file:///Users/nikitasyzdykov/Desktop/w11/tools/verify_specs.py)

---

## 2. Unified EL2 Sensor/Control MMIO Page (`0xF4008000`)

### 2.1 Relocation & Disjointness Invariant (`TPM0` Collision Elimination)

- **Legacy address (FORBIDDEN):** `0x00000000F4004000` — previously collided with `TPM0` CRB window `[0xF4000000..0xF4004FFF]` (reserved 32 KiB slot `[0xF4000000..0xF4007FFF]`).
- **Canonical address (REQUIRED):** `0x00000000F4008000`, size `0x4000` (16 KiB, `[0xF4008000..0xF400BFFF]`).
- **Invariant:** `ASI_EL2_SENSOR_MMIO_BASE == 0xF4008000` (`>= 0xF4008000`), strictly disjoint from `TPM0` `[0xF4000000..0xF4007FFF]` and enforced mechanically by `tools/verify_specs.py` (Check 13).
- **DSDT OperationRegion:** `OperationRegion (SENR, SystemMemory, 0x00000000F4008000, 0x00000100)` (`DWordAcc, NoLock, Preserve`).
- **Discovery / Magic Guard:** All OS drivers (`AppleInput`, `AppleAudio`, `AppleAgx`, `ApplePower`) and AML validate `(read32(base + 0x0C) & 0xFFFF0000) == 0x424C0000` (`"BL"` magic in `SCAP`) before trusting live register values.

### 2.2 Register Map (`base = 0xF4008000`)

| Offset | AML Field | Access | Description |
|---|---|---|---|
| `+0x00` | `BLDP` | RW | Display brightness percentage (`10..100`) |
| `+0x04` | `BLKB` | RW | Keyboard backlight level (`0..255`, backed by `/arm-io/fpwm1`) |
| `+0x08` | `ALSL` | RO | Ambient Light Sensor illuminance in lux (`0xFFFFFFFF` = unavailable/absent) |
| `+0x0C` | `SCAP` | RO | Magic & capability bitmask (`0x424Cxxxx`: `"BL"` magic in `[31:16]`, feature caps in `[15:0]`) |
| `+0x10` | `LIDC` | RO | Lid state (`0` = open, `1` = closed; drives ACPI `LID0._LID`) |
| `+0x14` | `HANG` | RO | Lid / Hinge angle in decidegrees (`0..1800` = `0.0..180.0°`, `0xFFFFFFFF` = unavailable) |
| `+0x18` | `TMPC` | RO | SoC / CPU die temperature in tenths of Kelvin (`dK`, drives `TZ00._TMP`; clamped fallback `3082` = `35.0°C` if out of `[2732..3782]`) |
| `+0x1C` | `TMPG` | RO | GPU die temperature (`dK`) |
| `+0x20` | `TMPB` | RO | Battery temperature (`dK`) |
| `+0x24` | `ACON` | RO | AC adapter online indicator (`0`/`1`) |
| `+0x28` | `EVTS` | RW1C | Latched EL2 event bits for `GED0._EVT` (bit `0` = lid state change -> `Notify(\_SB.LID0, 0x80)`) |
| `+0x30` | `AMIC` | RW | AOP built-in 3-mic array power control (`1` -> AOP `'hpai'` `'pw1'`->`'pwrd'`, `0` -> `'idle'`) |
| `+0x34` | `ASTS` | RO | AOP RTKit/EPIC v2 status & active endpoint mask |
| `+0x40` | `FLGL` | RO | Low 32 bits of EL2 `hv_win` flags (used by `AsiWinAcpiDxe` to patch DSDT `AWFL`) |
| `+0x44` | `FLGH` | RO | High 32 bits of EL2 `hv_win` flags |

### 2.3 Dynamic DSDT Optional-Device `_STA` Gating (`AWFL`)

- Patchable DSDT marker: `Name (AWFL, 0xA5000000)` (fixed 10-byte AML DWord encoding `0x08 "AWFL" 0x0C <u32>`).
- Bit assignments in `[20:16]` (all default `0` so WinPE `--flags 0x7FF` remains 100% safe):
  - `bit 16` (`0x00010000`): `AGX0`
  - `bit 17` (`0x00020000`): `PEP0`, `SMC0`, `UCM0`
  - `bit 18` (`0x00040000`): `AUD0`
  - `bit 19` (`0x00080000`): `CAM0`
  - `bit 20` (`0x00100000`): `ATC1` (USB-C Port 1 ONLY)
- **Tether Invariant:** `ATC0` (USB-C Port 0 debug tether) is **NEVER** gated on `AWFL` and stays permanently `_STA = 0x00` unless `--enable-atc0-unsafe` is explicitly passed.

---

## 3. AOP RTKit / EPIC v2 Bridge (`"aop-audio"`, `"als"`, `"las"`)

EL2 (`m1n1`) boots and services the Apple Always-On Processor (`/arm-io/aop`) over RTKit + EPIC v2 service endpoints so Windows drivers consume safe, bounded MMIO/DMA abstractions without resetting AOP:

| EPIC v2 Service | Hardware Function | Consumer Layer |
|---|---|---|
| `"aop-audio"` | Built-in 3-microphone DMIC array power/state (`'hpai'` `'pw1'`->`'pwrd'` / `'idle'`) paired with `/arm-io/admac-aop-audio` RX ch 1 | EL2 `AMIC` (`+0x30`) / `ASTS` (`+0x34`) <-> `AppleAudio` (`AUD0` BAR4/IRQ2) |
| `"als"` | Ambient Light Sensor (illuminance lux telemetry) | EL2 `ALSL` (`+0x08`) <-> `AppleInput` VHF HID Sensor (`0x41`, Report ID `0x10`) |
| `"las"` | Lid Angle Sensor (continuous hinge angle + lid open/closed state) | EL2 `HANG` (`+0x14`) + `LIDC` (`+0x10`) + `EVTS` (`+0x28`) <-> `AppleInput` VHF HID Sensor (`0xE4`, Report ID `0x11`) & ACPI `LID0`/`GED0` |

---

## 4. `AppleInput` VHF HID Sensor Collection (ALS `0x41` + Hinge Angle `0xE4`)

- **Top-Level Collection (TLC 4):** Usage Page `0x20` (Sensors), Usage `0x01` (Sensor Collection), automatically bound by Windows 11 inbox `SensorsHid.dll` (`HID_DEVICE_UP:0020_U:0001`).
- **Physical Collection 1 — Ambient Light Sensor (Usage `0x41`, Report ID `0x10`):**
  - Feature Report `0x10` (13 bytes): Connection Type, Reporting State, Power State, Sensor State, Report Interval (32-bit), Change Sensitivity Relative % (16-bit, exp `-2`), Minimum Report Interval (16-bit, Const).
  - Input Report `0x10` (7 bytes): Sensor State, Sensor Event, Illuminance Lux (`0..100000`, 32-bit, sourced from `0xF4008000 + 0x08`).
- **Physical Collection 2 — Hinge Angle Sensor (Usage `0xE4`, Report ID `0x11`):**
  - Feature Report `0x11` (13 bytes): Connection Type, Reporting State, Power State, Sensor State, Report Interval (32-bit), Change Sensitivity Abs (`0x15E1`, 16-bit, exp `-1`), Minimum Report Interval (16-bit, Const).
  - Input Report `0x11` (5 bytes): Sensor State, Sensor Event, Hinge Angle (`0x05E1`, `0..1800` decidegrees = `0.0..180.0°`, 16-bit, exp `-1`, sourced from `0xF4008000 + 0x14`).
- **S0ix Invariant:** VHF handles are created in `EvtDevicePrepareHardware` and stopped/deleted strictly in `AsiEvtDeviceReleaseHardware` (NEVER in `D0Exit` / `D0ExitPreIrq`). ACPI intentionally omits `ACPI0008` so ALS has a single Windows Sensor stack owner.

---

## 5. ACPI Platform & Device Extensions

### 5.1 FADT & Laptop ACPI Devices (`t6041-16c`, `t6041-14c`, `t8112-8c`, `t8103-8c`)

- **FADT `Preferred_PM_Profile`:** `ASI_FADT_PM_MOBILE (2)` (Mobile / Laptop profile) with `HW_REDUCED_ACPI` + `LOW_POWER_S0_IDLE_CAPABLE`.
- **`TZ00` (`ThermalZone`):** `_TZP = 50` (5 s), `_PSV = 3682` (`95°C`), `_HOT = 3782` (`105°C`), `_CRT = 3832` (`110°C`), `_TMP()` reads `\_SB.TMPC` (`0xF4008000 + 0x18`) with safe fallback `3082` (`35°C`).
- **`LID0` (`_HID = "PNP0C0D"`):** `_LID()` returns `0` (closed) when `\_SB.LIDC == 1`, else `1` (open).
- **`GED0` (`_HID = "ACPI0013"`):** Generic Event Device bound to **SPI `716`** (`ASI_GIC_PLAT_GED0_SPI`, Edge, ActiveHigh, Exclusive). `_EVT(716)` reads & clears `\_SB.EVTS` (RW1C) and emits `Notify(\_SB.LID0, 0x80)` on bit 0.
- **Note:** `BAT0` (`PNP0C0A`) is intentionally omitted from DSDT because `ApplePower` (`SMC0` / `APPL0007`) owns the Windows Battery Miniclass directly.

### 5.2 `AUD0` (`t8112-8c`) — `admac-aop-audio` + `mca-switch-dma`

- `_HID = "APA08112"`, `_CID = "APPL0005"`, `_CCA = 1`, gated by `ASI_ACPI_AWFL_AUDIO` (`bit 18`).
- **MMIO BARs (6 non-overlapping windows):**
  - BAR0: `0x238200000` (`0x34000`) — `admac-sio`
  - BAR1: `0x238400000` (`0x18000`) — `mca-switch`
  - BAR2: `0x235014000` (`0x4000`) — `i2c1` (Left Speaker amps)
  - BAR3: `0x23501C000` (`0x4000`) — `i2c3` (Right Speaker amps + CS42L84 AUX)
  - BAR4: `0x24A980000` (`0x34000`) — **`admac-aop-audio`** (3-mic DMIC RX ch 1)
  - BAR5: `0x238300000` (`0x10000`) — `mca-switch-dma`
- **IRQs:** Primary SPI `760` (`admac-sio`), Secondary SPI `359` (`admac-aop-audio`, AP-visible IRQ output index 2). Both verified outside MSI window `[512..703]`.

### 5.3 `CAM0` (`t8112-8c`) — Explicit `dart-isp`

- `_HID = "APC08112"`, `_CID = "APPL000B"`, `_CCA = 1`, gated by `ASI_ACPI_AWFL_CAMERA` (`bit 19`).
- **MMIO BARs (5 strictly non-overlapping windows):**
  - BAR0: `0x22A000000` (`0x24A8000`) — `isp` (trimmed to `[0x22A000000..0x22C4A7FFF]` so BAR4 `dart-isp` has zero overlap)
  - BAR1: `0x23B700000` (`0x18000`)
  - BAR2: `0x23C260000` (`0x4000`)
  - BAR3: `0x23C300000` (`0x24000`)
  - BAR4: `0x22C4A8000` (`0x4000`) — **`dart-isp`**
- **IRQ:** SPI `269` (outside MSI window `[512..703]`).

---

## 6. `AppleAns 1.0.0.6` EL2 Recovery Hypercall (`WEL2_ANS_RESET_ID`)

- **Hypercall ID:** `WEL2_ANS_RESET_ID = 0xC6000008ULL` (SMCCC64 `HVC #0` with `X0 = 0xC6000008ULL`), handled in EL2 `m1n1` `hv_exc.c` -> `hv_win_ans_reset()`.
- **Trigger Condition:** Invoked strictly in controller/bus reset recovery (`AppleAnsResetBus` / `SRB_FUNCTION_RESET_*` via `sp_reset_controller_locked`) ONLY in EL2 handoff mode (`!a->SartReady`) when normal `CC.EN = 0` disable (`ans_nvme_disable`) times out/faults, RTKit IOP crashed, or bounded single-shot fallback when re-enable stalls after reset.
- **Fast-Path Zero-Impact Guarantee:** Never called during normal boot (`AppleAnsInitialize`), hot I/O, TRIM/UNMAP, or S0ix `D0`/`D3` transitions.
- **MSVC ARM64 ABI Safety:** Because MSVC ARM64 `__hvc(0u, WEL2_ANS_RESET_ID)` passes `X0` correctly and executes `hvc #0` but reads its return value from `X8` (Hyper-V ABI) rather than SMCCC64 `X0`, `AppleAns` ignores the intrinsic return value and verifies post-reset hardware state directly via MMIO (`ANS_NVME_BOOT_STATUS == 0xDE71CE55`, `CSTS != 0xFFFFFFFF`, `(CSTS & (RDY | CFS)) == 0`).

---

## 7. Ворота верификации (Verification Gates)

1. `python3 tools/verify_specs.py` — enforces `ASI_EL2_SENSOR_MMIO_BASE == 0xF4008000` (disjoint from `TPM0` `[0xF4000000..0xF4007FFF]`), `ASI_GIC_PLAT_GED0_SPI == 716`, 6-BAR + 2-IRQ MMIO/IRQ non-overlap (cross-device and intra-device) across all 7 SoC profiles, `WEL2_ANS_RESET_ID` presence in `AppleAns`, and zero FPU / unsafe C calls.
2. `make -C drivers/apple-ans test` — 100% PASS (Tier 1 host ASan/UBSan + ARM64 MSVC freestanding PE/COFF compile).
