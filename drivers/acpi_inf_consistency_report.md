# End-to-End ACPI <-> Windows Driver INF <-> Boot Image Consistency Audit

**Scope:** `acpi/`, `firmware/AsiWinPkg/AcpiTables/Dsdt{T8112,T6041}.asl`, `drivers/*/win/*.inf`, `drivers/*/core/`, `hardware/{t8112_mac14_2,t6041_mac16_5}.json`, `bench/`, and `/Volumes/w11-dev/images/winram.img` (read-only).  
**Live-test safety:** `/dev/cu.usbmodem*` and `/Volumes/w11-dev/m1n1/unified-m1n1-win/` were **not** touched.

---

## 1. Executive Summary & Priority Queue

`DsdtT8112.asl` and `DsdtT6041.asl` are byte-identical to `acpi/build/out/{t8112-8c,t6041-16c}/DSDT.asl`, and `firmware/AsiWinPkg/Drivers/AsiWinAcpiDxe/asi_acpi/profiles.c` matches `acpi/src/profiles.c`. However, the DSDTs still reflect an early 3-stub (`APPL0001`/`0002`/`0003`) prototype and have **critical P0/P1 mismatches** against our 6 Windows drivers, live hardware manifests, and EL2 vGICv3 SPI limits:

### P0 — Bare-Metal L4 Bring-Up Blockers
1. **ANS2 NVMe (`AppleAns`) `_HID` + BAR Layout Mismatch:**
   - Both DSDTs emit `ANS0` with `_HID = "APPL0003"` and only 2 MMIO regions where `ranges[1]` is the **ASC base** (`+0x0000`) instead of **Mailbox base** (`+0x8000`).
   - `appleans_storport.c` maps `ranges[1]` directly as `ANS_BANK_MBOX` in 2-range mode (`ans_rtkit.c` reads mailbox regs at `+0x110/+0x800` relative to `ANS_BANK_MBOX`), so `0x277400000`/`0x409600000` misses the mailbox by `0x8000`.
   - On **T6041**, `ANS0` also omits **NVMMU** (`0x40DCC0000`, `0x60010`) and **SART** (`0x40DC50000`, `0xC000`) required for 4-range split-BAR mode, and over-sizes `nvme_base` (`0x40000` vs manifest `0x10000`).
   - *(Partially mitigated now)* `AppleAns.inf` previously bound `ACPI\APPL0003` to `AppleAnsInstall_T8103`, which hardcoded `ChipId=0x8103, SartVersion=2` and bypassed BAR0 auto-detection — breaking T8112 (SARTv3) and catastrophically breaking T6041 (42-bit DRAM, split-BAR, M4 IOQ workaround). **Fixed in `AppleAns.inf`** to use `AppleAnsInstall_Generic` (no registry override) for `APPL0003` and explicit `ACPI\APPL8103` for M1; DSDTs should still move to `_HID = "APPL8112"` / `"APPL6041"` + `_CID = "APPL0003"` + 4-range `_CRS`.
2. **Input (`AppleInput`) Wrong `_HID` + Wrong T6041 Address/IRQ:**
   - Both **M2 Air (Mac14,2)** and **M4 Max (Mac16,5)** use **DockChannel MTP** (`ACPI\APPL0004`), **not** SPI-HID (`ACPI\APPL0001`).
   - `DsdtT8112.asl` puts `dockchannel-mtp` reg[0] (`0x24EB00000`, IRQ `850`) under `_HID = "APPL0001"` — causing `AppleInput.sys` (`apple_input_kmdf.c`) to run SPI-HID MMIO writes against DockChannel hardware!
   - `DsdtT6041.asl` puts `AINP` at `0x429100000` (SPI0, IRQ `1560`) with `_HID = "APPL0001"` instead of `dockchannel-mtp` (`0x514B00000`/`0x514B14000`/`0x514B30000`, IRQ `776`) + `mtp` ASC (`0x514600000`, `0x88000`) under `_HID = "APPL0004"`.
   - Neither DSDT exposes the 4 MMIO regions (`irq_base`, `cfg_base`, `data_base`, `asc_base`) that `AppleInput.sys` maps for DockChannel MTP.
3. **Missing USB-C XHCI Nodes (`XHC0`/`XHC1` — `ACPI\PNP0D10`):**
   - Neither `DsdtT8112.asl` nor `DsdtT6041.asl` defines `PNP0D10` USB-DRD/DWC3 XHCI controllers needed by inbox `USBXHCI.SYS` for L4 external USB SSD boot and USB HID fallback.
4. **GICv3 SPI > 1019 Invalid GSIVs in `DsdtT6041.asl` (and USB on T8112):**
   - Standard ARM GICv3 SPIs end at **1019** (`1020..1023` reserved; GICv3.1 ESPIs start at `4096`). Our EL2 hypervisor (`hypervisor/tests/test_hv_win.c`) remaps AIC IRQs > 1019 into guest SPIs `512..767` via `hv_win_msi_map_irq` (e.g. T6041 ANS2 `2583 -> 544`, UART0 `1559 -> 549`).
   - Yet `DsdtT6041.asl` emits raw AIC3 IRQs **`1559`** (`COM0`), **`1560`** (`AINP`), and **`2583`** (`ANS0`) directly in `_CRS`, which Windows `hal.dll`/`acpi.sys` will reject. Likewise, T8112 USB-DRD IRQs (`1031`, `1112`) and T6041 USB-DRD IRQs (`1619`, `1651`, `1683`) exceed 1019 and must use hypervisor-remapped guest SPIs in DSDT.
5. **`winram.img` BCD Lacks `testsigning`, `nointegritychecks`, `debug`, `bootlog`:**
   - Verified read-only via `mcopy`: `winram.img` (`efi/microsoft/boot/bcd`) is pristine stock WinPE/Setup BCD. None of `testsigning` (`16000049`), `nointegritychecks` (`16000048`), `debug` (`260000a0`), `bootdebug` (`16000010`), `bootlog` (`26000090`), or `sos` (`26000091`) are enabled. `autounattend.xml` only sets `testsigning`/`debug` at `FirstLogonCommands` *after* install, which is too late for WinPE/L4 boot-start `AppleAns.sys` or `ApplePower.sys`.

### P1 — Driver / DSDT Gaps Needed for Full L4 Hardware Bring-Up
6. **GPU (`AppleAgx`) Wrong T6041 SGX Base + Generic `_HID` + Disabled `_STA`:**
   - `DsdtT6041.asl` sets `AGX0` base to **`0x404000000`** (M2 Pro/Max T602x address!) instead of live `t6041_mac16_5.json` SGX base **`0x288000000`** (`size 0x3758000`). `AgxDetectProfileFromResources()` matches by `sgx.base`, so `0x404000000` would mis-identify M4 Max as M2 Pro (`G14S_T6020`)!
   - Both DSDTs use `_HID = "APPL0002"` (M1/G13G) instead of `APPL8112_GPU` / `APPL6041_GPU`, map only `0x40000`, omit `sgx_aux`/`gfx_asc`/IRQs, and set `_STA = 0x00` (keep `0x00` for L3 SimpleFB/GOP, flip to `0x0F` when enabling `AppleAgx.sys` KMDOD).
7. **Audio (`AppleAudio`) Missing DSDT Node + T8112 CS42L84 I2C Bus Hardcoding:**
   - Neither DSDT defines `AUD0` (`ACPI\APPL8112_AUD` / `ACPI\APPL6041_AUD`, `_CID "APPL0005"`).
   - `drivers/apple-audio/core/apple_codecs.h` hardcodes `CS42L84_I2C_BUS = 2U`, which matches T6041 (`i2c2 @ 0x4B`), but on live T8112 J413 CS42L84 sits on **`i2c3` (`0x23501C000`) @ `0x4B`**.
   - *(Fixed now)* `APPLE_T8112_ADMAC_IRQ` was `626U` (M1) instead of live `760U` (`admac-sio`).
8. **Power (`ApplePower`) Missing All 3 DSDT Nodes:**
   - Neither DSDT defines `PEP0` (`ACPI\APPL0006` — cluster DVFS MMIO), `SMC0` (`ACPI\APPL0007` — SMC ASC + SRAM), or `UCM0` (`ACPI\APPL0008` — CD3217/ACE SPB I2C).
9. **T6041 `PCI0` ECAM/Bus Range & `COM0` Size Minor Mismatches:**
   - `DsdtT6041.asl` (and `MCFG`) set PCI0 ECAM size to `0x01000000` (16 MiB, buses `0..4`) vs manifest `0x10000000` (256 MiB, buses `0..8`), and `COM0` size to `0x1000` vs manifest `0x4000`.
10. **WLAN/BT (`AppleWlanBt.inf`) Setup Class Note:**
    - All 6 Broadcom PCI IDs match (`14E4:4434`/`5F72` verified on live T6041; `4433`/`5F71` on M2 Air BCM4387; `4425`/`5F69` on M1 BCM4378). However, `AppleWlanBt.inf` registers Bluetooth PCIe functions (`5F72`/`5F71`/`5F69`) inside a `Class=Net` INF; for full Windows Bluetooth stack integration (`bthport`), splitting Bluetooth into a `Class=Bluetooth` INF (or separate INF referencing the same `AppleWlanBt.sys`) is recommended.

---

## 2. Driver INF <-> DSDT `_HID` / `_CID` / PCI ID Matrix

Note on project ACPI ID allocation (verified **zero collisions** across all 6 INFs):
`APPL0001` = SPI-HID (`AppleInput`), `APPL0002` = AGX GPU (`AppleAgx`), `APPL0003` = ANS2 NVMe (`AppleAns`), `APPL0004` = DockChannel MTP (`AppleInput`), `APPL0005` = Audio (`AppleAudio`), `APPL0006` = PEP DVFS (`ApplePower`), `APPL0007` = SMC Battery/Thermal/Fan (`ApplePower`), `APPL0008` = USB-C PD (`ApplePower`), `APPL8900` = S5L UART, `PNP0D10` = USB XHCI.

| Driver | INF Hardware IDs | `DsdtT8112.asl` | `DsdtT6041.asl` | Status |
|---|---|---|---|---|
| **AppleAns** (`AppleAns.inf`) | `ACPI\APPL0003` (generic), `APPL8103`, `APPL8112`, `APPL6020`, `APPL6021`, `APPL8132`, `APPL6041` | `ANS0`: `_HID="APPL0003"` (no `APPL8112`) | `ANS0`: `_HID="APPL0003"` (no `APPL6041`) | **MISMATCH (P0)** — DSDTs should use SoC-specific `_HID` + `_CID "APPL0003"` and 4-range `_CRS`. INF updated so generic `APPL0003` no longer forces T8103 `ChipId`/`SartVersion`, and `NTarm64.10.0...22000` now matches the other 5 INFs. |
| **AppleInput** (`AppleInput.inf`) | `ACPI\APPL0001` (SPI-HID), `ACPI\APPL0004` (DockChannel MTP) | `AINP`: `_HID="APPL0001"` (wrong for DockChannel MTP!) | `AINP`: `_HID="APPL0001"` (wrong for DockChannel MTP!) | **MISMATCH (P0)** — Both M2 Air & M4 Max require `_HID="APPL0004"` with 4 MMIO regions (`irq`, `cfg`, `data`, `asc`). |
| **AppleAgx** (`AppleAgx.inf`) | `ACPI\APPL0002`, `APPL8112_GPU`, `APPL6020_GPU`, `APPL6021_GPU`, `APPL8132_GPU`, `APPL6041_GPU` | `AGX0`: `_HID="APPL0002"`, `_STA=0x00` | `AGX0`: `_HID="APPL0002"`, `_STA=0x00` | **MISMATCH (P1)** — Use `APPL8112_GPU` / `APPL6041_GPU` (+ `_CID "APPL0002"`), fix T6041 base (`0x288000000`), enable `_STA=0x0F` when KMDOD is staged. |
| **AppleWlanBt** (`AppleWlanBt.inf`) | `PCI\VEN_14E4&DEV_{4434,4433,4425}` (WLAN), `DEV_{5F72,5F71,5F69}` (BT) | Enumerated via `PCI0` (`PNP0A08`/`PNP0A03`) | Enumerated via `PCI0` (`PNP0A08`/`PNP0A03`) | **MATCHED** (PCI IDs match manifests; note `Class=Net` for BT functions & T6041 ECAM size). |
| **AppleAudio** (`AppleAudio.inf`) | `ACPI\APPL0005`, `ACPI\APPL8112_AUD`, `ACPI\APPL6041_AUD` | **MISSING** | **MISSING** | **MISSING NODE (P1)** — Needs `AUD0` with ADMAC + MCA MMIO, IRQ, SPB I2C. |
| **ApplePower** (`ApplePower.inf`) | `ACPI\APPL0006` (PEP), `ACPI\APPL0007` (SMC), `ACPI\APPL0008` (UCM PD) | **ALL 3 MISSING** | **ALL 3 MISSING** | **MISSING NODES (P1)** — Needs `PEP0`, `SMC0`, `UCM0`. |
| **Inbox USBXHCI** (`USBXHCI.SYS`) | `ACPI\PNP0D10` | **MISSING** (`XHC0`, `XHC1`) | **MISSING** (`XHC0`, `XHC1`, `XHC2`) | **MISSING NODES (P0 for L4 USB SSD)** — Needs `XHC0`/`XHC1` with `_CCA=1` and remapped guest SPIs. |

---

## 3. MMIO Base, Size & IRQ Verification vs Live Hardware Manifests

### 3A. Apple M2 Air (`DsdtT8112.asl` vs `hardware/t8112_mac14_2.json`)

| Device | Field | `DsdtT8112.asl` | `t8112_mac14_2.json` (Live ADT) | Match? |
|---|---|---|---|---|
| `DIE0/CLU*/CPU*` | Topology | 2 clusters: 4E (`0..3`) + 4P (`4..7`) | 4E + 4P (8 cores, MPIDRs `0..3`, `0x10100..0x10103`) | **1:1 MATCH** |
| `COM0` (`APPL8900`) | Base / Size / IRQ | `0x235200000` / `0x4000` / `739` | `0x235200000` / `0x4000` / `739` | **1:1 MATCH** |
| `PCI0` (`PNP0A08`) | ECAM (`_CBA`/`RES0`) | `0x690000000` / `0x10000000` | `0x690000000` / `0x10000000` | **1:1 MATCH** |
| `PCI0` | Buses / MMIO32 / `_TRA` / MMIO64 | `0..8` / `0xC0000000`+`0x40000000` (`_TRA=0x600000000`) / `0x6A0000000`+`0x20000000` | `[0,8]` / `0xC0000000->0x6C0000000` (`0x40000000`, `_TRA=0x600000000`) / `0x6A0000000` (`0x20000000`) | **1:1 MATCH** |
| `AINP` | `_HID` / MMIO / IRQ | `_HID="APPL0001"`, `0x24EB00000`+`0x1000`, IRQ `850` | `dockchannel-mtp` (`APPL0004`): `0x24EB00000`, `0x24EB14000`, `0x24EB30000` (`0x1000` ea), IRQ `850`; `mtp` ASC `0x24E400000` (`0x6C000`), IRQs `864..867` | **WRONG `_HID` + MISSING 3 BARS** |
| `AGX0` | `_HID` / MMIO / IRQ | `_HID="APPL0002"`, `_STA=0x00`, `0x204000000`+`0x40000`, no IRQ | `sgx`: `0x204000000` (`0x4000000`), `0x204D00000` (`0x20000`), IRQs `697..700, 713`; `gfx-asc`: `0x206400000` (`0x6C000`), IRQs `709..712` | **TRUNCATED SIZE + MISSING BARS/IRQs** |
| `ANS0` | `_HID` / MMIO / IRQ | `_HID="APPL0003"`, `[0]=0x27BCC0000+0x60000`, `[1]=0x277400000+0x10000`, IRQ `724` | `nvme=0x27BCC0000` (`0x60000`), `asc=0x277400000` (`0x6C000`), `mbox=0x277408000`, `sart=0x27BC50000` (`0xC000`), IRQ `724` (mbox `717..720`) | **BAR1 IS ASC NOT MBOX + MISSING SART** |
| `XHC0`/`XHC1` (`PNP0D10`) | MMIO / IRQ | *Missing* | Port 0: `0x382280000` (`0x11800`, IRQs `1031..1034, 990`); Port 1: `0x502280000` (`0x11800`, IRQs `1112..1115, 1071`) | **MISSING (IRQs >1019 need vGIC remap)** |
| `AUD0` (`APPL8112_AUD`) | MMIO / IRQ | *Missing* | `admac-sio`: `0x238200000` (`0x34000`, IRQ `760`); `mca-switch`: `0x238400000` (`0x18000`); `i2c1` (`0x38,0x39`), `i2c3` (`0x3B,0x3C`, CS42L84 `0x4B`) | **MISSING** |
| `PEP0`/`SMC0`/`UCM0` | MMIO / IRQ | *Missing* | Clusters: `0x210E00000`, `0x211E00000`; `smc`: `0x23E400000` (`0x6C000`, mbox `+0x8000`, IRQs `499..502`); `i2c0` (`0x235010000`, IRQ `761`) CD3217 `0x38,0x3F` | **MISSING** |

### 3B. Apple M4 Max (`DsdtT6041.asl` vs `hardware/t6041_mac16_5.json`)

| Device | Field | `DsdtT6041.asl` | `t6041_mac16_5.json` (Live IODT) | Match? |
|---|---|---|---|---|
| `DIE0/CLU*/CPU*` | Topology | 3 clusters: 4E + 6P + 6P (`0..15`) | 4E + 6P + 6P (16 cores, MPIDRs `0..3`, `0x10100..5`, `0x10200..5`) | **1:1 MATCH** |
| `COM0` (`APPL8900`) | Base / Size / IRQ | `0x429200000` / **`0x1000`** / **`1559`** | `0x429200000` / **`0x4000`** / `1559` (AIC3) | **SIZE DIFF (`0x1000` vs `0x4000`) + IRQ >1019** |
| `PCI0` (`PNP0A08`) | ECAM / Buses | `0x1CB0000000` / **`0x01000000`** / **`0..4`** | `0x1CB0000000` / **`0x10000000`** / **`0..8`** | **ECAM SIZE & BUS RANGE DIFF** |
| `PCI0` | MMIO32 / `_TRA` / MMIO64 | `0x80000000`+`0x40000000` (`_TRA=0xB00000000`) / `0xBC0000000`+`0x20000000` | `0x80000000->0xB80000000` (`0x40000000`, `_TRA=0xB00000000`) / `0xBC0000000` (`0x20000000`) | **1:1 MATCH** |
| `AINP` | `_HID` / MMIO / IRQ | `_HID="APPL0001"`, **`0x429100000`**+`0x4000`, IRQ **`1560`** | `dockchannel-mtp` (`APPL0004`): **`0x514B00000`**, `0x514B14000`, `0x514B30000` (`0x1000` ea), IRQ **`776`**; `mtp` ASC **`0x514600000`** (`0x88000`, IRQs `792..795`) | **WRONG DEVICE, ADDR, SIZE, `_HID`, IRQ (>1019)!** |
| `AGX0` | `_HID` / MMIO / IRQ | `_HID="APPL0002"`, `_STA=0x00`, **`0x404000000`**+`0x40000`, no IRQ | `sgx`: **`0x288000000`** (`0x3758000`), `0x288D00000` (`0x16C000`), IRQs `1481..1507`; `gfx-asc`: `0x28A600000` (`0x88000`), IRQs `1501..1504` | **WRONG BASE (`0x404...` is T602x!) + TRUNCATED** |
| `ANS0` | `_HID` / MMIO / IRQ | `_HID="APPL0003"`, `[0]=0x44DCC0000+0x40000`, `[1]=0x409600000+0x10000`, IRQ **`2583`** | `nvme=0x44DCC0000` (`0x10000`), `nvmmu=0x40DCC0000` (`0x60010`), `asc=0x409600000` (`0x88000`, mbox `+0x8000`), `sart=0x40DC50000` (`0xC000`), IRQ `2583` (AIC3 -> hypervisor SPI `544`) | **MISSING NVMMU+SART, BAR0 OVERSIZED, BAR1 ASC NOT MBOX, IRQ >1019** |
| `XHC0..2` (`PNP0D10`) | MMIO / IRQ | *Missing* | Port 0: `0x382280000` (`0x11800`, `1619..1622`); Port 1: `0x38A280000` (`0x11800`, `1651..1654, 943`); Port 2: `0x392280000` (`0x11800`, `1683..1686, 953`) | **MISSING (IRQs >1019 need vGIC remap)** |
| `AUD0` (`APPL6041_AUD`) | MMIO / IRQ | *Missing* | `admac-base-ns`: `0x513800000` (`0x34000`, IRQ `754`), `admac-leap-ns`: `0x513300000` (`0x34000`, IRQ `757`); `i2c1` (`0x38..0x3A`), `i2c2` (CS42L84 `0x4B`), `i2c3` (`0x3B..0x3D`) | **MISSING** |
| `PEP0`/`SMC0`/`UCM0` | MMIO / IRQ | *Missing* | Clusters: `0x210E00000`, `0x211E00000`, `0x212E00000`; `smc`: `0x50C600000` (`0x88000`, mbox `+0x8000`, IRQs `996..999`) | **MISSING** |

---

## 4. Boot Image BCD Audit (`/Volumes/w11-dev/images/winram.img`)

Extracted read-only via `mcopy -n -i /Volumes/w11-dev/images/winram.img@@1048576 ::/efi/microsoft/boot/bcd` (GPT Partition 1 EF00 starts at sector `2048` = byte offset `1048576`; BCD hive is `16384` bytes, valid `regf`).

### Decoded BCD State (`{7619dcc9-fafe-11d9-b411-000476eba25f}` — Windows Setup / WinPE)
| BCD Setting | Element ID | Present in `winram.img`? | Value |
|---|---|---|---|
| `applicationpath` | `12000002` | Yes | `\windows\system32\boot\winload.efi` |
| `systemroot` | `22000002` | Yes | `\windows` |
| `detecthal` | `26000010` | Yes | `true` (`0x01`) |
| `winpe` | `26000022` | Yes | `true` (`0x01`) |
| `dbgsettings` (inherited `{4636856e-...}`) | `15000011`/`13`/`14` | Yes (transport config only) | Serial, Port `1`, Baud `115200` |
| **`testsigning`** | `16000049` | **NO** | *Unset (blocks test-signed `.sys`!)* |
| **`nointegritychecks`** | `16000048` | **NO** | *Unset* |
| **`debug`** (kernel) | `260000a0` | **NO** | *Unset* |
| **`bootdebug`** (winload) | `16000010` | **NO** | *Unset* |
| **`bootlog`** (`ntbtlog.txt`) | `26000090` | **NO** | *Unset* |
| **`sos`** (verbose driver list) | `26000091` | **NO** | *Unset* |

**Note on `bench/full_install/autounattend.xml`:** `autounattend.xml` runs `bcdedit /set testsigning on` and `bcdedit /debug on` during `FirstLogonCommands` (installed OS), **not** inside WinPE/`winram.img`. Furthermore, `winram.img` contains `efi/microsoft/boot/cipolicies/active/*.cip` and `winsipolicy.p7b` (stock Code Integrity policies).

### Recommended L4 Boot Image & Driver Injection Helper
Prepare a dedicated, non-destructive helper (e.g. `tools/prepare_l4_media.py` working on an APFS CoW copy `cp -c` of `winram.img` or a target USB SSD partition, **never** mutating `winram.img` in place) that:
1. Enables BCD flags in the target ESP `EFI\Microsoft\Boot\BCD` (either via `bcdedit /store <ESP>\EFI\Microsoft\Boot\BCD` inside the Parallels Windows VM alongside `SignAndStage.ps1`, or via a clean `hivex`/Python `regf` patcher):
   - `bcdedit /store <BCD> /set {default} testsigning on` (`16000049 = 01`)
   - `bcdedit /store <BCD> /set {default} nointegritychecks on` (`16000048 = 01`)
   - `bcdedit /store <BCD> /set {default} bootlog yes` (`26000090 = 01`)
   - `bcdedit /store <BCD> /set {default} sos on` (`26000091 = 01`)
   - Optional KD: `bcdedit /store <BCD> /set {default} debug on` (`260000a0 = 01`) + `bootdebug on` (`16000010 = 01`)
2. Injects Tier-B WDK-signed driver packages (`wdk-signed/{AppleAns,AppleInput,AppleAgx,AppleWlanBt,AppleAudio,ApplePower}/`) + `AsiWinTestCert.cer` (into `SOFTWARE\Microsoft\SystemCertificates\{ROOT,TrustedPublisher}`) into `sources\boot.wim` (index 1 & 2 via `dism /Add-Driver /Recurse /ForceUnsigned` in Parallels VM, or onto the external USB SSD Windows partition offline via `dism /Image:X:\ /Add-Driver`).

---

## 5. Safe Unambiguous Fixes Applied & Verified Now

Only changes that do **not** break `check_stack.py` or interfere with the live M2 test were applied directly:

1. [`drivers/apple-ans/win/AppleAns.inf`](file:///Users/nikitasyzdykov/Desktop/w11/drivers/apple-ans/win/AppleAns.inf):
   - Normalized `[Manufacturer]` decoration from `NTarm64.10.0...26100` to `NTarm64.10.0...22000` (matching the other 5 INFs).
   - Split `ACPI\APPL0003` -> `[AppleAnsInstall_Generic.NT]` (no hardcoded `ChipId=0x8103, SartVersion=2` override, preventing T6041/T8112 misconfiguration when DSDT emits generic `APPL0003`) and added explicit `ACPI\APPL8103` -> `[AppleAnsInstall_T8103.NT]`.
2. [`drivers/apple-ans/core/ans_soc.c`](file:///Users/nikitasyzdykov/Desktop/w11/drivers/apple-ans/core/ans_soc.c):
   - Updated T8112 profile from stale M1 values to live `t8112_mac14_2.json` values: `nvme_size=0x60000`, `nvmmu_size=0x60000`, `asc_size=0x6C000`, `sart_size=0xC000`, `nvme_irq=724`, `mbox_irq_base=717`.
3. [`drivers/apple-agx/core/agx_hw_profile.c`](file:///Users/nikitasyzdykov/Desktop/w11/drivers/apple-agx/core/agx_hw_profile.c):
   - Updated T8112 profile from stale M1 values to live `t8112_mac14_2.json` values: `perf_state_count=9`, `sgx_aux.size=0x20000`, `irqs={697, 713, 5, 4}`.
4. [`drivers/apple-audio/core/apple_audio_hal.h`](file:///Users/nikitasyzdykov/Desktop/w11/drivers/apple-audio/core/apple_audio_hal.h):
   - Updated `APPLE_T8112_ADMAC_IRQ` from `626U` (M1) to `760U` (`admac-sio` in live `t8112_mac14_2.json`) and corrected the J413 CS42L84 bus comment (`i2c3 0x4B`).

**Verification run:** All 6 driver Tier-1 host test suites (`apple-ans` 8087/8087, `apple-input` 7/7, `apple-agx` 9/9, `apple-wlan-bt` 4/4, `apple-audio` 8/8, `apple-power` 4/4), `acpi` (`make test`: 1079 C assertions + 7/7 profiles), and `tools/wdk_build/build_drivers_macos.py` (6/6 ARM64 PE32+ `.sys` binaries) **PASSED with 0 errors**.

---

## 6. Coordinated Follow-Up Patch Plan (For Coordinator After Live M2 Test)

These require lockstep updates across `acpi/src/{asi_acpi.h,dsdt_gen.c,profiles.c}`, `acpi/tests/verify_acpi.py`, `firmware/AsiWinPkg/{AcpiTables/Dsdt*.asl,Drivers/AsiWinAcpiDxe/asi_acpi/}`, EDK2 `ASI_WIN_EFI-*.fd` rebuild, and EL2 hypervisor IRQ remapping:

1. **Extend `asi_device_stub` (`asi_acpi.h` / `dsdt_gen.c`)** to support `_CID`, up to 4–5 MMIO regions, and multiple IRQs (plus `ASI_ACPI_MAX_STUBS >= 12`).
2. **Fix existing stubs in `profiles.c`:**
   - `T8112`: `AINP` -> `_HID="APPL0004"`, 4 DockChannel+MTP MMIOs (`0x24EB00000`, `0x24EB14000`, `0x24EB30000`, `0x24E400000`), IRQ `850`; `ANS0` -> `_HID="APPL8112"`, `_CID="APPL0003"`, 2-range with `[1]=0x277408000` (mbox) OR 4-range (`nvme`, `nvmmu`, `asc 0x6C000`, `sart 0x27BC50000+0xC000`), IRQ `724`; `AGX0` -> `_HID="APPL8112_GPU"`, `_CID="APPL0002"`, full `0x4000000` size.
   - `T6041`: `AINP` -> `_HID="APPL0004"`, 4 DockChannel+MTP MMIOs (`0x514B00000`, `0x514B14000`, `0x514B30000`, `0x514600000`), IRQ `776`; `ANS0` -> `_HID="APPL6041"`, `_CID="APPL0003"`, 4-range (`0x44DCC0000+0x10000`, `0x40DCC0000+0x60010`, `0x409600000+0x88000`, `0x40DC50000+0xC000`), remapped guest SPI (`544`, NOT raw `2583`!); `AGX0` -> `_HID="APPL6041_GPU"`, `_CID="APPL0002"`, base **`0x288000000`** (`0x3758000`); `COM0` size `0x4000` + remapped guest SPI (`549`); `PCI0` ECAM `0x10000000` / buses `0..8`.
3. **Add missing DSDT device nodes:** `XHC0`/`XHC1` (`PNP0D10`, `_CCA=1`, remapped guest SPIs), `AUD0` (`APPL8112_AUD`/`APPL6041_AUD` + `_CID "APPL0005"`), `PEP0` (`APPL0006`), `SMC0` (`APPL0007`), `UCM0` (`APPL0008`).
4. **Fix `apple_cs42l84_init` (`drivers/apple-audio/core/apple_codecs.c`)** to select `i2c3` on `APPLE_SOC_T8112_J413` and `i2c2` on `APPLE_SOC_T6041_MAC16_5`.
5. **Update `verify_acpi.py`**, regenerate `DsdtT8112.asl` / `DsdtT6041.asl`, sync `AsiWinAcpiDxe/asi_acpi/`, rebuild `ASI_WIN_EFI-*.fd`, and run `tools/check_stack.py`.
