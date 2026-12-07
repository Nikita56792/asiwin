# EL2 Hypervisor Production-Reliability Audit & Patch Blueprint (M2 `T8112` & M4 Max `T6041`)

- **Audit Scope (Read-Only):**
  - `/Volumes/w11-dev/m1n1/unified-m1n1-win/src/hv/`: `hv.c`, `hv.h`, `hv_exc.c`, `hv_vm.c`, `hv_asm.S`, `hv_sprr.c`, `hv_aic.c`, `hv_amcc.c`, `hv_cpu_power.c`, `hv_win_vgic.c`, `hv_win_vgic.h`, `hv_win_psci.c`, `hv_win_psci.h`, `hv_win_pcie.c`, `hv_win_pcie.h`, `hv_win_xhci.c`, `hv_win_xhci.h`, `hv_win_vmid.c`, `hv_win_vmid.h`, `hv_win_msi.c`, `hv_win_msi.h`
  - Supporting bare-metal drivers: `src/pmgr.c`, `src/pcie.c`, `src/usb.c`, `src/usb_dwc3.c`, `src/dart.c`, `src/aic.c`, `src/smp.c`, `src/chickens.c`, `src/memory.c`, `src/exception.c`, `src/uartproxy.c`
  - Platform manifests & ACPI generator: `/Users/nikitasyzdykov/Desktop/w11/hardware/t8112_mac14_2.h`, `hardware/t6041_mac16_5.h`, `hardware/t8112_mac14_2.json`, `hardware/t6041_mac16_5.json`, `acpi/src/dsdt_gen.c`, `acpi/src/profiles.c`, `acpi/src/madt.c`, `acpi/include/asi_acpi.h`, `firmware/AsiWinPkg/Drivers/AsiWinAcpiDxe/AsiWinAcpiDxe.c`
- **Target Platforms:** Apple M2 (`T8112` / `Mac14,2`, 36-bit PA, 8 cores `4E+4P`, AIC2) and Apple M4 Max (`T6041` / `Mac16,5`, 42-bit PA, 16 cores `4E+6P+6P`, AIC3, 1 TB DRAM base `0x10000000000`).
- **Safety Invariant:** Zero modifications made to `/Volumes/w11-dev/m1n1/unified-m1n1-win/` or `/dev/cu.usbmodem*`.

---

## Executive Priority Summary

| Pri | ID | Component / Location | Impact | Platforms |
|---|---|---|---|---|
| **P0** | **X1** | `hv_win_xhci.c:448` (`skip_mask = 0u`) | Bypasses `dart-usb0` while m1n1's active USB-C debug tether (`IODEV_USB0`) is doing DMA -> **instant tether death / SError** | M2, M4 Max |
| **P0** | **X2** | `hv_win_xhci.c:260-347`, `usb.c:361-380` | `IODEV_USB1` left registered in m1n1 console & DWC3 left in **Device mode** (`PRTCAP_DEVICE`), plus missing `pmgr_adt_power_enable` for `atc-phy1`/`dart-usb1`/`usb-drd1` -> **External Abort or dead xHCI** | M2, M4 Max |
| **P0** | **P1** | `hv_win_pcie.c:661`, `hv.c:149`, `hv_win_pcie.c:238` | `hv_init()` calls `pcie_shutdown()`; `hv_win_pcie_init()` never powers `apcie`/`dart-apcie0` AND `strstr(name, "apcie")` erroneously matches unpowered Thunderbolt `dart-apciec*` -> **EL2 External Abort (`ESR=0x96000010`, FAR=`0x681008200`)** | M2, M4 Max |
| **P0** | **P2** | `hv_win_pcie.c:234,304-321` | T8110 DART bypass verifies all `256` SIDs; real `dart-usb*` (`sid_count=16`) & `dart-apcie0` (`sid_count=3` M2 / `19` M4 Max) are RAZ/WI above `sid_count` -> **always returns `-2`, aborting IRQ setup** | M2, M4 Max |
| **P0** | **P3** | `hv.c:268-275` | RAM-only ECAM/UART/MSI stubs only installed for `T8112`/`T8103`; completely missing for `T6041` (`ECAM=0x1CB0000000`, `UART=0x429200000`, `MSI=0xFFFFC000`) -> **unmapped IPA abort on `pci.sys` / `COM0` / HAL** | M4 Max |
| **P0** | **M1** | `hv.c:361-372` vs `chickens.c:112-116` | `hv_start()` unconditionally reads `AMX_CTL_EL2`, `APVMKEY*`, `APSTS_EL12`, `SPRR_CONFIG_EL1`, `GXF_CONFIG_EL1` when `features_m4.apple_sysregs_unlocked == false` -> **immediate EL2 UNDEF at `hv_start()`** | M4 Max |
| **P0** | **M2** | `hv_exc.c:850-865, 537-539, 548` | `hv_exc_fiq()` unconditionally reads `SYS_IMP_APL_UPMCR0`/`UPMSR` when `features_m4.uncore_version == UNCORE_NONE` (and `PMCR0` when `!apple_sysregs_unlocked`) -> **EL2 UNDEF on very first FIQ** | M4 Max |
| **P0** | **M3** | `hv.c:210,306,459` (`CYC_OVRD`) | `CYC_OVRD_WFI_MODE(2)` skipped when `features_m4.apple_sysregs_unlocked == false` -> **Windows `WFI` risks deep-sleep `x0..x18` zeroing (`BugCheck 0xA`)**; needs guarded probe + `HCR_EL2.TWI` `WFE` fallback | M4 Max |
| **P0** | **M4** | `hv_win_msi.c:193-194` & `madt.c:111-123` | Missing `msi-vector-count` in ADT defaults to `256`, exhausting `[512..767]` in Pass 1 -> **starves T8112 `usb-drd1` (`1112..1115`), T6041 `usb-drd1` (`1651..1654`), and T6041 ANS2 (`2583`)**; plus MADT MSI Frame `[512..767]` collides with non-PCIe translated SPIs | M2, M4 Max |
| **P0** | **M5** | `smp.c:193,229` & `smp.c:165-187` | `1 << (4 * cpu->cluster + cpu->core)` collides on bits 8..9 for M4 Max `4E+6P+6P` (Cluster 1 cores 4..5 vs Cluster 2 cores 0..1); `!apple_sysregs_unlocked` skips RVBAR write even if `RVBAR_LOCK == 0` | M4 Max |
| **P0** | **C1** | `hv_exc.c:867-876` | `hv_exc_fiq()` drains SGIs **before** clearing `IPI_SR_PENDING` AND takes global `bhl` on every Windows SGI -> **lost SGI wakeups (`BugCheck 0x101`) + severe 8/16-core lock contention** | M2, M4 Max |
| **P0** | **C2** | `hv_win_vgic.c:1483-1503`, `hv.c:476-494` | `VM_TMR_FIQ_ENA_EL2` (`ENA_P | ENA_V`) never initialized on secondary CPUs -> **secondary guest timers silently dropped up to 1000 ms (1 Hz ECV slow tick)** | M2, M4 Max |
| **P0** | **C3** | `memory.c:606-646` (`mmu_secondary_setup`) | Missing `if (read_sctlr() & SCTLR_M) return;` -> `dc_ivac_range` discards live secondary stack on warm reboot / `PSCI_CPU_OFF`->`CPU_ON` -> **instant EL2 stack corruption** | M2, M4 Max |
| **P1** | **C4** | `hv_win_vgic.c:749,758,952,958,1279-1320` | Non-atomic RMW races on `dist.active[]` and `redist[c].active0` between unlocked `do_iar1`/`do_eoir1` and `bhl`-locked MMIO; cross-CPU `GICD_ISENABLER`/`GICR_ISENABLER0`/`GICD_IROUTER` don't wake/route to target CPUs | M2, M4 Max |
| **P1** | **C5** | `hv_win_psci.c:534`, `hv_exc.c:684-688`, `hv_win_psci.c:117` | `PSCI_CPU_SUSPEND` executes EL2 `wfi` without checking pending `HCR_EL2.VI` (and HVC path skips `hv_update_fiq()`); `SMC SYSTEM_RESET` enters `uartproxy_run` unlocked without `bhl`/`hv_wdt_suspend()` | M2, M4 Max |
| **P1** | **C6** | `hv.c:487`, `hv_exc.c:45,549` | `CNTVOFF_EL2` drift: `hv_init_secondary` writes `0` while `hv_exc_exit` writes `stolen_time` (`time_stealing=true` by default) | M2, M4 Max |
| **P1** | **M6** | `hv_win_vgic.c:1623-1626, 1692` | `PMCCNTR_EL0 = CNTPCT * 100` synthesizes **100 GHz** on 1 GHz M4 timer; `ID_AA64PFR1_EL1` exposes SME2/MTE while `ID_AA64SMFR0_EL1` is RAZ and `HCR_EL2.ATA=0` | M4 Max |
| **P2** | **M7** | `hv_win_vmid.c:186,214,236,250,262` | UAT broker uses `dsb ishst` instead of `dsb oshst` before outer-shareable `TLBI *OS`; unlocked HVC counters non-atomic | M2, M4 Max |
| **P2** | **G1** | `hv_win_vgic.h:43-44` vs `asi_acpi.h:73` | 36-bit GICD/GICR base mismatch: `hv_win_vgic.h` uses `0x0F0000000` (3.75 GiB) while `asi_acpi.h` & `t8112_mac14_2.h` use `0xF00000000` (60 GiB); currently masked by FDT override | M2 |

---

## Section 1: L4 Safe xHCI Port-1 Pass-Through (Preserving Port-0 Debug Tether)

### 1.1 Exact Root Causes Blocking Port-1 Pass-Through Today

1. **Port-0 Tether Destruction (`hv_win_xhci.c:448`):**
   - `hv_win_xhci_init()` hardcodes `skip_mask = 0u`:
     ```c
     int rc = hv_win_xhci_handoff_profile(&prof, 0u, vaddr_bits, &st);
     ```
   - `usb-drd0` (`IODEV_USB0`) is m1n1's active USB-C CDC-ACM tether (`uartproxy_iodev`), doing live DMA through `dart-usb0` instance 1 (`0x382f80000`) using IOVAs `0xdead0000`, `0xbabe0000`, `0xf00d0000`, `0xbeef0000` (`usb_dwc3.c:57-60`). Putting `dart-usb0` into bypass immediately breaks DMA and kills the USB tether.

2. **m1n1 Owns `usb-drd1` in Device Mode (`main.c:126-127`, `usb.c:361-380`, `usb_dwc3.c:1186-1187`):**
   - On boot, `usb_iodev_init()` calls `usb_iodev_bringup(i)` for **every** port `i = first_usb_iodev .. USB_IODEV_COUNT-1` (both `IODEV_USB0` and `IODEV_USB1`, plus `IODEV_USB2` on T6041).
   - That registers `IODEV_USB1` in `iodevs[IODEV_USB1]` with `USAGE_CONSOLE | USAGE_UARTPROXY` (`usb.c:375-378`), so every EL2 `printf()` / `iodev_console_write()` touches `usb-drd1` concurrently with Windows.
   - `usb_phy_bringup(1)` sets `USB2PHY_SIG = 0x01c1000f` (Device VBUS force, NOT Host) and `usb_dwc3_init()` sets `DWC3_GCTL.PRTCAPDIR = DWC3_GCTL_PRTCAP_DEVICE (2)`. Windows `USBXHCI.SYS` expects a standard xHCI host controller (`PRTCAP_HOST = 1`) — DWC3 in Device mode will not enumerate USB host ports.

3. **Missing PMGR Power-Enable Calls Before Touching `dart-usb1` / `usb-drd1`:**
   - `hv_win_xhci_init()` never calls `pmgr_adt_power_enable()`. If `usb_init()` was bypassed or `usb_phy_bringup(i)` failed (e.g., `usb-drd2` on T6041 or post-reset), reading `dart-usb1` (`0x502f00000`/`0x502f80000` on T8112; `0x38af00000`/`0x38af80000` on T6041; `dart-usb2` `0x392f00000`/`0x392f80000` on T6041) causes an EL2 Synchronous External Abort (`ESR=0x96000010`).
   - Verified required PMGR sequence (matching `usb.c:156-166` parent-domain dependency order):
     ```c
     pmgr_adt_power_enable("/arm-io/atc-phy1");   // 1. ATC / USB2 PHY power domain
     pmgr_adt_power_enable("/arm-io/dart-usb1");  // 2. DART USB1 (reg[0] + reg[1] blk DART)
     pmgr_adt_power_enable("/arm-io/usb-drd1");   // 3. DWC3 / xHCI controller core
     ```
     *(On T6041 if also passing Port 2: repeat with `atc-phy2`, `dart-usb2`, `usb-drd2`.)*

4. **T8110 DART Bypass Readback Failure on Real Silicon (`hv_win_pcie.c:234, 304-321`):**
   - `hv_win_pcie_dart_bypass()` hardcodes `sid_count = 256` for `HV_WIN_DART_T8110` and returns `-2` if **any** SID `0..255` fails TCR readback.
   - Live ADT manifests prove `dart-usb0`/`dart-usb1`/`dart-usb2` only implement **`sid_count = 16`** (`t8112_mac14_2.json`, `t6041_mac16_5.json`). SIDs `16..255` are RAZ/WI -> `stuck_streams = 240` -> `hv_win_pcie_dart_bypass()` **always fails (`-2`)** -> `hv_win_xhci_handoff_profile()` hits `continue` at line 322 and **never registers or unmasks the xHCI IRQs**!

5. **Wrong T8112 Built-In Profile IRQs & AIC2/AIC3 `> 1019` SPI Pool Exhaustion:**
   - `hv_win_xhci.c:120-134` hardcodes M1 (`T8103`) IRQs (`777..780`/`857..860`) in the `T8112` profile. Live Mac14,2 ADT (`t8112_mac14_2.h:177-189`) has:
     - `usb-drd0`: AIC2 **`1031..1034`** (+ `990` OTG), `dart-usb0`: **`1035`**
     - `usb-drd1`: AIC2 **`1112..1115`** (+ `1071` OTG), `dart-usb1`: **`1116`**
   - Live Mac16,5 (`T6041`) ADT (`t6041_mac16_5.h:170-190`) has:
     - `usb-drd0`: AIC3 **`1619..1622`**, `dart-usb0`: **`1623`**
     - `usb-drd1`: AIC3 **`1651..1654`** (+ `943`), `dart-usb1`: **`1655`**
     - `usb-drd2`: AIC3 **`1683..1686`** (+ `953`), `dart-usb2`: **`1687`**
   - **Crucial:** On **BOTH** T8112 (`1112..1115`) AND T6041 (`1651..1654`), `usb-drd1` IRQs are **`> 1019`** (above GICv3 SPI ceiling)!
   - In `hv_win_msi_prepare_adt()` (`hv_win_msi.c:192-194`), Apple ADT has `msi-vector-offset` but **no** `msi-vector-count` property, so Pass 1 defaults `msi_count = 256` and consumes **100%** of `[512..767]`! Subsequent `hv_win_msi_map_range()` calls for `usb-drd1` (and T6041 ANS2 NVMe `2583`) fail with `-5`.
   - Furthermore, MADT GIC MSI Frame (`profiles.c:123-124, 258-259`) advertises all 256 SPIs `[512..767]` to Windows `pci.sys`. Placing `XHC1`'s SPI inside the advertised MSI range causes a Windows PnP/HAL IRQ conflict.

### 1.2 Exact L4 Port-1 Architecture & Patch Blueprint

#### Step A: Deterministic SPI Partitioning (No Collision Between PCIe MSI and Platform Devices)
Shrink the MADT GIC MSI Frame from 256 to **192 vectors** (`[512..703]`), and dedicate **`[704..767]`** (64 slots) to fixed, deterministic high-AIC (`> 1019`) platform IRQ translations so ACPI DSDT GSIVs are compile-time invariant:

| Guest SPI (GSIV) | Owner | T8112 (M2) AIC2 Source | T6041 (M4 Max) AIC3 Source |
|---|---|---|---|
| `512 .. 703` (192) | PCIe GICv2m MSI Frame (`MADT`) | `apcie` `793..824` (32) | `apcie0` `2071..2102` (32) |
| **`704 .. 707` (4)** | **`XHC1` (`usb-drd1`)** | **`1112 .. 1115`** | **`1651 .. 1654`** |
| `708 .. 711` (4) | `XHC2` (`usb-drd2`, optional) | unused | `1683 .. 1686` |
| `712` (1) | `ANS0` (ANS2 NVMe) | identity `724` | `2583` |
| `713` (1) | `COM0` (`uart0`) | identity `739` | `1559` |

- **`hv_win_msi.h`:** Define `#define HV_WIN_MSI_PCIE_SPI_COUNT 192u` (`512..703`), `#define HV_WIN_XHCI1_SPI_BASE 704u`, `#define HV_WIN_XHCI2_SPI_BASE 708u`, `#define HV_WIN_ANS_SPI_BASE 712u`, `#define HV_WIN_UART_SPI_BASE 713u`.
- **`hv_win_msi.c:192-203` (`hv_win_msi_prepare_adt`):**
  - Default `msi_count` when `msi-vector-count` is absent to `32u` (matching T8112/T6041 profiles; `256u` only on `T8132` capped at `HV_WIN_MSI_PCIE_SPI_COUNT = 192u`), and bound Pass 1 dynamic allocation to `[512..703]`.
  - Use `hv_win_msi_map_fixed(irq, 1, HV_WIN_ANS_SPI_BASE, name)` for high ANS2 IRQs (`> 1019`).
- **`acpi/src/profiles.c:124, 159, 259` & `hv.c:242`:** Update `.msi_spi_count = 192u` and `hv_win_msi_stub_hook` `MSI_TYPER = (512ULL << 16) | 192ULL`.

#### Step B: Safe Port-1 Teardown, PMGR Enable, Host-Mode Switch, DART Bypass & Stage-2 Map (`hv_win_xhci.c`)
1. **Dynamic `skip_mask` (`hv_win_xhci.c:448`):**
   ```c
   extern iodev_id_t uartproxy_iodev;
   u32 skip_mask = 1u; /* Always preserve Port 0 for m1n1 USB-C debug tether */
   if (uartproxy_iodev >= IODEV_USB0 &&
       uartproxy_iodev < IODEV_USB0 + HV_WIN_XHCI_MAX_CONTROLLERS) {
       skip_mask |= (1u << (u32)(uartproxy_iodev - IODEV_USB0));
   }
   ```
   *(Optionally pass explicit handoff port mask in `hv_win_init(flags)`: e.g., `flags & 2ULL` = Port 1 only, `flags & 4ULL` = Port 2 on T6041; still OR in `uartproxy_iodev` bit so active tether can NEVER be clobbered.)*

2. **Per-Port Pre-Handoff Sequence for each unskipped port `i` (e.g. `i = 1`, `usb-drd1`):**
   ```c
   /* 1. Detach & shut down m1n1's DWC3 device-mode iodev on port i */
   struct iodev *dev = iodev_unregister_device(IODEV_USB0 + i);
   if (dev) {
       usb_dwc3_shutdown(dev->opaque);
       free(dev);
   }
   /* Restore HPM (CD3217/TPS6598x) IRQs for now-unused port i */
   usb_hpm_restore_irqs(false);

   /* 2. Power-enable PMGR domains in strict parent -> child order */
   char atc_path[32], dart_path[32], drd_path[32];
   snprintf(atc_path, sizeof(atc_path), "/arm-io/atc-phy%u", i);
   snprintf(dart_path, sizeof(dart_path), "/arm-io/dart-usb%u", i);
   snprintf(drd_path, sizeof(drd_path), "/arm-io/usb-drd%u", i);
   if (pmgr_adt_power_enable(atc_path) < 0 ||
       pmgr_adt_power_enable(dart_path) < 0 ||
       pmgr_adt_power_enable(drd_path) < 0) {
       st.ctrls_failed++;
       continue;
   }

   /* 3. Re-program USB2 PHY + DWC3 core from Device mode -> xHCI Host mode */
   /*    - atc-phy<i reg[0]>: USB2PHY_SIG = USB2PHY_SIG_HOST (7 << 12), reset pulse,
    *      USB2PHY_MISCTUNE = 0x008c0813, USB2PHY_USBCTL = USB2PHY_USBCTL_RUN
    *    - pipehandler (usb-drd<i reg[3]>): AON_GEN = DWC3_RESET_N,
    *      MUX_CTRL = DUMMY (0x22, USB2 HS safe), NONSELECTED_OVERRIDE = 0x9332
    *    - DWC3 core (drd_base): GCTL_CORESOFTRESET + GUSB2PHYCFG/GUSB3PIPECTL PHYSOFTRST,
    *      then mask32(drd_base + DWC3_GCTL, DWC3_GCTL_PRTCAPDIR(3),
    *                  DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_HOST)); // = 1 (Host!)
    *    - Clear stale halted xHCI USBSTS/IMAN W1C bits via hv_win_xhci_handoff_clear_plan() */
   ```

3. **Exact Stage-2 MMIO Mappings (`Device-nGnRE`, `hv_win_xhci.c:290-297`):**
   - **T8112 (`usb-drd1`):** IPA `0x502280000` -> PA `0x502280000`, size `0x14000` (80 KiB, 16 KiB aligned covering `0x11800`), Stage-2 `Device-nGnRE`.
   - **T6041 (`usb-drd1`):** IPA `0x38A280000` -> PA `0x38A280000`, size `0x14000`, Stage-2 `Device-nGnRE`.
   - **T6041 (`usb-drd2`, optional):** IPA `0x392280000` -> PA `0x392280000`, size `0x14000`, Stage-2 `Device-nGnRE`.
   - **Keep `HCCPARAMS1.AC64 = 1`:** All guest RAM is above 4 GiB (`0x880000000+` on T8112, `0x10000000000+` on T6041); 64-bit DMA is mandatory in DART bypass mode. Do NOT mask `AC64`.

4. **DART Bypass (`dart-usb1` primary + block DART):**
   - **T8112:** `0x502F00000` (primary) and `0x502F80000` (blk), `HV_WIN_DART_T8110`, `sid_count = 16`.
   - **T6041:** `0x38AF00000` + `0x38AF80000` (`dart-usb1`), and `0x392F00000` + `0x392F80000` (`dart-usb2`), `HV_WIN_DART_T8110`, `sid_count = 16`.
   - Pass `sid_count` (or probe implemented SIDs via `PARAMS3` / write-readback probe, see Section 2.2) into `hv_win_pcie_dart_bypass()`, and wrap MMIO access in `exc_guard = GUARD_SKIP`.

5. **AIC2/AIC3 IRQ Routing (`hv_win_xhci.c:211-258, 333-343`):**
   - Fix `g_xhci_profiles` for `T8112`: `usb-drd0` `irq_base = 1031u, dart_irq = 1035u`; `usb-drd1` `irq_base = 1112u, dart_irq = 1116u`.
   - In `register_xhci_irqs()`, map controller `i = 1` with `hv_win_msi_map_fixed(c->irq_base, c->irq_count, HV_WIN_XHCI1_SPI_BASE /* 704 */, c->name)` (and `i = 2` at `708`).
   - **Do NOT unmask `c->irq_base..+3` prematurely in `hv_win_xhci_handoff_profile()` (`hv_win_xhci.c:335-339`)!** Wait until Windows enables SPI `704` via `GICD_ISENABLER` (`hv_win_vgic.c:694-701`), which already unmasks `hv_win_msi_guest_to_aic(704)` -> `1112` (T8112) / `1651` (T6041)! Keep `c->dart_irq` (`1116` / `1655`) masked. *(Unmasking AIC before Windows `USBXHCI.SYS` loads can fire a stray level IRQ during UEFI/boot and cause `hv_win_vgic_deliver_aic_irq` to queue & mask it anyway.)*

#### Step C: Exact ACPI DSDT `XHC1` (`PNP0D10`) Node for Windows `USBXHCI.SYS`
Add `XHC1` to `acpi/src/profiles.c` (`stubs[]` in `t8112-8c` and `t6041-16c`) and emit it in `acpi/src/dsdt_gen.c` (Note: `dsdt_gen.c:327-364` **already supports generic stubs** with `QWordMemory (NonCacheable)`, `_CCA`, `Interrupt (Level, ActiveHigh, Exclusive)`, and `_STA`! Just add an entry to `stubs[]` and bump `ASI_ACPI_MAX_STUBS` if needed!):

```asl
Device (XHC1)
{
    Name (_HID, "PNP0D10")          // Native Windows USBXHCI.SYS ACPI match
    Name (_UID, 1)
    Name (_CCA, 1)                  // Apple Silicon DWC3 DMA is cache-coherent (CRITICAL!)
    Name (_CRS, ResourceTemplate ()
    {
        QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
            0x0000000000000000,
            0x0000000502280000,     // T8112: 0x502280000 | T6041: 0x38A280000
            0x000000050228FFFF,     // +0xFFFF (64 KiB covers xHCI 0x0000..0x7FFF & DWC3 globals)
            0x0000000000000000,
            0x0000000000010000)
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 704 }
    })
    Method (_STA, 0, NotSerialized) { Return (0x0F) }
}
```
*(In `profiles.c`, gate `XHC1.enabled` on L4 mode or keep `_STA = 0x0F` when `flags & 2` is active; when running RAM-only L3 (`flags = 0`), either set `_STA = 0x00` or map a harmless read-zero stub at `drd1_base` so `USBXHCI.SYS` doesn't fault on unmapped IPA.)*

---

## Section 2: Safe PCIe Pass-Through (`hv_win_pcie.c`) & RAM-Only ECAM Stubs

### 2.1 Exact Root Cause of `dart-apcie0` (`0x681008200`) EL2 External Abort (`ESR=0x96000010`)
1. `hv_init()` (`hv.c:149`) unconditionally calls **`pcie_shutdown()`**, asserting PERSTN and shutting off APCIE port/PHY clocks (`pcie.c:874-886`). Even if `pcie_init()` had not been run, `/arm-io/apcie` (T8112) / `/arm-io/apcie0` (T6041) and `/arm-io/dart-apcie0` remain **PMGR power-gated**.
2. `hv_win_pcie_init()` (`hv_win_pcie.c:576-694`) NEVER calls `pmgr_adt_power_enable()` on `/arm-io/apcie` (`/arm-io/apcie0`) or `/arm-io/dart-apcie*`, and NEVER calls `pcie_init()`.
3. The very first read in `hv_win_pcie_dart_bypass(0x681008000, HV_WIN_DART_T8110, ...)` at `hv_win_pcie.c:238`:
   ```c
   locked = (ops->read32(dart_base + HV_WIN_DART_T8110_PROTECT) &
             HV_WIN_DART_T8110_PROTECT_TTBR_TCR) != 0;
   ```
   reads `0x681008000 + 0x200 = 0x681008200` from a power-gated fabric slave -> **EL2 Synchronous External Abort (`ESR=0x96000010`, DFSC=`0x10`, FAR=`0x681008200`)**!
4. **Compounding Bugs in `hv_win_pcie.c`:**
   - **Line 661 (`strstr(name, "apcie")`):** Matches USB4/Thunderbolt `dart-apciec0`, `dart-apciec1`, `dart-apciec2` (`0x3a1008000`/`0x521008000` on T8112; `0x384000000`/`0x38c000000`/`0x394000000` on T6041), which are completely unpowered!
   - **Lines 648-656:** Collects `port_bases` for ALL `#ports` (`0..3`) even when `pci-bridge<p>` does not exist in ADT (ports 1..3 on Mac14,2 and ports 2..3 on Mac16,5 are unpowered/unpopulated) -> `hv_win_pcie_program_msimap()` aborts on unpowered port config regs!
   - **Lines 380-389 & 477:** Writes `APCIE_T602X_PORT_MSIMAP` (`port_base + 0x3800`) unconditionally — that offset is **T602x/T603x/T8122/T8132/T604x ONLY** (`pcie.c:634, 823`), NOT T8103/T8112 (`APCIE_T81XX`)!
   - **Lines 124-136 (T8112 profile):** Wrong `prefetch_base = 0x700000000` (live Mac14,2 is `0x6A0000000`), wrong `msi_aic_base = 640` (live Mac14,2 is `793`), wrong `dart_count = 3` (live Mac14,2 has 1: `dart-apcie0`).
   - **Lines 54-60 (T6041 profile):** Lists 4 DARTs (`0x410..0x413`), whereas live Mac16,5 only has 2 (`dart-apcie0` @ `0x410000000` for WLAN/BT, `dart-apcie1` @ `0x411000000` for GL9755 SDXC).
   - **Lines 234, 304-321:** T8110 DART bypass loops `sid = 0..255` and fails (`-2`) when unimplemented SIDs read back `0` (`dart-apcie0` has `sid_count=3` on T8112 and `19` on T6041).

### 2.2 Exact Patch Blueprint for `hv_win_pcie.c` & `hv.c`
1. **Power & Link Bring-Up Order:**
   - Do **not** rely on `pcie_init()` before `hv_init()`, because `hv_init()` calls `pcie_shutdown()` (`hv.c:149`).
   - Instead, inside `hv_win_pcie_init()` (called from `hv_win_init(flags)` when `flags & 1ULL`, AFTER `hv_init()`):
     1. Power-enable the primary APCIE node (`/arm-io/apcie` on T8112, `/arm-io/apcie0` on T6041) via `pcie_init()` (which calls `pmgr_adt_power_enable(path)` at `pcie.c:424` and trains active links!).
        - *Note for `pcie.c:311-315`*: `pcie.c` already supports `apcie,t6040` (which T6041 uses in ADT: `compatible = ["apcie,t6040"]`) and `apcie,t8112`!
     2. For each discovered `dart-apcie<N>` (strictly filtering out `dart-apciec*`!), call `pmgr_adt_power_enable(dart_path)` BEFORE calling `hv_win_pcie_dart_bypass()`.
2. **Strict DART & Active-Port Filtering (`hv_win_pcie.c:648-674`):**
   - Replace `strstr(name, "apcie")` with:
     ```c
     bool is_root_apcie_dart =
         (strncmp(name, "dart-apcie", 10) == 0) && (name[10] >= '0' && name[10] <= '9');
     ```
   - Only add `port_bases[num_ports++]` when `adt_path_offset(adt, "/arm-io/<apcie>/pci-bridge<p>") >= 0` AND only call `hv_win_pcie_program_msimap()` on T602x/T603x/T8122/T8132/T604x (`prof.shared_regs >= 7`).
3. **Fault-Guarded DART MMIO + Dynamic Implemented-SID Verification (`hv_win_pcie.c:141-149, 233-325`):**
   - Add a `probe_read32()` or wrap `hw_read32`/`hw_write32` with `exc_guard = GUARD_SKIP` (`exc_count` check) so an unpowered DART returns `-1` cleanly instead of crashing EL2!
   - For `HV_WIN_DART_T8110`: read `DART_T8110_PARAMS3` (`offset 0x0C`) or ADT `sid-count` property (fallback: probe `ENABLE_STREAMS` write-readback mask at `0xC00..0xC1C` to determine the exact bitmask of implemented SIDs), and only count `stuck_streams` for **implemented** SIDs (fail only if `bypassed_streams == 0` or any implemented SID failed readback).
4. **Safe RAM-Only ECAM + UART + MSI Stubs for ALL SoCs (`hv.c:268-275`):**
   - **Verified T6041 (`M4 Max`) ECAM Base is `0x1CB0000000` (256 MiB), NOT `0x590000000`** (`t6041_mac16_5.h:106`, `profiles.c:71`; `0x580000000` is M2 Max `T6021`).
   - Replace the hardcoded `if (chip_id == T8112 || chip_id == T8103)` block in `hv.c:268-275` with profile + ADT-driven stub installation:
     ```c
     /* Safe RAM-only mode: stub PCIe ECAM (all-1s), UART0 (TX ready), and GICv2m MSI Frame */
     const struct hv_win_pcie_profile *pprof = hv_win_pcie_get_soc_profile(chip_id);
     u64 ecam_base = pprof ? pprof->ecam_base : 0;
     u64 ecam_size = pprof ? pprof->ecam_size : 0;
     if (!ecam_base) {
         /* Fallback: scan ADT for /arm-io/apcie or /arm-io/apcie0 reg[0] */
         ...
     }
     if (ecam_base && ecam_size)
         hv_map_hook(ecam_base, hv_win_ecam_stub_hook, ecam_size);

     u64 uart_base = 0;
     int uoff[8];
     if (adt_path_offset_trace(adt, "/arm-io/uart0", uoff) >= 0)
         adt_get_reg(adt, uoff, "reg", 0, &uart_base, NULL);
     if (!uart_base && (chip_id == T8112 || chip_id == T8103))
         uart_base = 0x235200000ULL;
     else if (!uart_base && (chip_id == T6041 || chip_id == T6040))
         uart_base = 0x429200000ULL;
     if (uart_base)
         hv_map_hook(uart_base & ~0x3FFFULL, hv_win_uart_stub_hook, 0x4000ULL);

     hv_map_hook(0xFFFFC000ULL, hv_win_msi_stub_hook, 0x4000ULL);
     ```
   - Resulting verified RAM-only stub table:
     - **T8112 (M2):** ECAM `0x690000000` (`0x10000000`), UART0 `0x235200000` (`0x4000`), MSI `0xFFFFC000` (`0x4000`)
     - **T6041 / T6040 (M4 Max / Pro):** ECAM **`0x1CB0000000`** (`0x10000000`), UART0 **`0x429200000`** (`0x4000`), MSI `0xFFFFC000` (`0x4000`)
     - **T8132 (M4):** ECAM `0x1CB0000000` (`0x10000000`), UART0 `0x3AD200000` (`0x4000`), MSI `0xFFFFC000` (`0x4000`)

---

## Section 3: M4 Max (`T6041` / `Mac16,5`) Proactive Pre-Flight Audit

### 3.1 42-bit PA (`0x5000000000`/`0x5100000000` vGIC, `1 TB` RAM Base `0x10000000000`)
- **`hv_pt_init()` (`hv_vm.c:122-145`):** `PARange = 3` -> `vaddr_bits = 42`, `SL0 = 2` (L1 start), `T0SZ = 22`, `VTCR_PS = 3`. `0x10000000000` (1 TB RAM) -> L1 index `16 < 256`; `0x5000000000`/`0x5100000000` (GICD/GICR) -> L1 index `5 < 256`; `0x1CB0000000` (ECAM) -> L1 index `1`. **VERIFIED OK.**
- **`memory.c:551` & `memory.h:9-11`:** `TCR_IPS = TCR_IPS_4TB` (42-bit = `0x400_0000_0000`). `1 TB + 48 GiB = 0x10C_0000_0000 < 4 TB`. `REGION_RWX_EL0 = 0x800_0000_0000` (bit 43) does not collide with `ram_base = 0x100_0000_0000` (bit 40). **VERIFIED OK.**
- **`hv_win_vgic_select_window()` (`hv_win_vgic.c:435-448`):** `42 > 36` -> `GICD = 0x5000000000`, `GICR = 0x5100000000` (stride `0x20000`, 16 CPUs = `0x200000`). Matches `t6041_mac16_5.h:51-55` and `asi_acpi.h:75-76`. **VERIFIED OK.**
- **36-bit Discrepancy Found (M2 Hygiene):** `hv_win_vgic.h:43-44` defines `HV_WIN_VGIC_DIST_BASE_36 = 0x0F0000000ULL` (7 zeros = 3.75 GiB) whereas `asi_acpi.h:73`, `t8112_mac14_2.h:52`, and `hv_win_vgic.h:255` comment specify `0xF00000000ULL` (8 zeros = 60 GiB). Today M2 only works because `m2_live_l2.py:285` puts `0x0 0xf0000000` in FDT and `AsiWinAcpiDxe.c:363` overrides MADT. Harmonize both to `0x0F0000000ULL` (or `0xF00000000ULL` everywhere including `m2_live_l2.py`).

### 3.2 `SPTM_EMULATION` / `hv_sprr`
- Windows ARM64 uses **4 KiB** Stage-1 pages; `hv_sprr` (`hv_sprr.c:15`) only supports **16 KiB** guest page tables and macOS/SPTM shadow-PT emulation.
- When `hv_sptm_mode == SPTM_NONE`, all `hv_sprr_*`, `hv_cpu_power_init()`, and `hv_amcc_init()` hooks are safe no-ops (`hv_sprr_is_pt_page` / `is_shadow_page` / `is_commpage` return `false`).
- **Required Guard:** Add `if (hv_sptm_mode != SPTM_NONE) { printf("HV WIN: incompatible with SPTM mode %d\n", hv_sptm_mode); return -1; }` at the top of `hv_win_init()`.

### 3.3 `apple_sysregs_unlocked == false` on M4 (`features_m4`) — Three Guaranteed EL2 Crashes!
In `chickens.c:112-116, 158-159`, `T6041_BRAVA_ECORE` (`0x58`) and `T6041_BRAVA_PCORE` (`0x59`) map to `features_m4`, which has:
`apple_sysregs_unlocked = false`, `uncore_version = UNCORE_NONE (0)`, `mmu_sprr = false`, `counter_redirect = false`, `sleep_mode = SLEEP_NONE`.

1. **BLOCKER M1 — `hv_start()` (`hv.c:361-372`):** Unconditionally reads `SYS_IMP_APL_AMX_CTL_EL2`, `APVMKEYLO_EL2`, `APVMKEYHI_EL2`, `APSTS_EL12`, `SPRR_CONFIG_EL1`, `GXF_CONFIG_EL1` (even though `hv_init_secondary()` at `hv.c:432-448` carefully guards all 6 with `if (cpu_features->apple_sysregs_unlocked)` and guards `GXF_CONFIG_EL1` with `SPRR_CONFIG_EN`!).
   - **Fix:** Guard `hv.c:361-364` and `371-372` identically with `if (cpu_features->apple_sysregs_unlocked)` and `if (hv_secondary_info.sprr_config & SPRR_CONFIG_EN)`.
2. **BLOCKER M2 — `hv_exc_fiq()` (`hv_exc.c:850-865`) & `hv_exc_entry()`/`hv_exc_exit()` (`hv_exc.c:537-539, 548`):**
   - `hv_exc.c:859-865` unconditionally reads `SYS_IMP_APL_UPMCR0` and `SYS_IMP_APL_UPMSR`, even though `exception.c:146-155` skips them when `cpu_features->uncore_version == UNCORE_NONE` (M4!). This will trigger an EL2 UNDEF on the **very first 1 ms tick FIQ**!
   - `hv_exc.c:537-539, 548, 850-857` unconditionally read/write `SYS_IMP_APL_PMCR0`.
   - **Fix:** Guard `UPMCR0`/`UPMSR` with `if (cpu_features->uncore_version != UNCORE_NONE)`, and guard `PMCR0` save/restore/FIQ-check with `if (cpu_features->apple_sysregs_unlocked)` (or skip in `hv_win_enabled` mode since Windows doesn't use Apple PMCR0).
3. **BLOCKER M3 — `CYC_OVRD_WFI_MODE(2)` on M4 (`hv.c:210, 306, 459`, `chickens.c:247`):**
   - Because `features_m4.apple_sysregs_unlocked == false`, `SYS_IMP_APL_CYC_OVRD` is **never** configured to `CYC_OVRD_WFI_MODE(2)` on M4 Max.
   - If M4 leaves `WFI_MODE == 0` (deep sleep), Windows `HalProcessorIdle` executing EL1 `WFI` will zero `x0..x18` (`BugCheck 0xA` in `KfRaiseIrql`).
   - **Fix (Two-Layer Defense):**
     1. Probe `SYS_IMP_APL_CYC_OVRD` under `exc_guard = GUARD_SKIP` during `hv_win_init()` to test whether M4 iBoot permits writing `CYC_OVRD_WFI_MODE(2)` -> record `hv_win_cyc_ovrd_safe`.
     2. Whenever `!hv_win_cyc_ovrd_safe` (including locked M4 Max): set **`HCR_EL2.TWI` (`BIT(13)`)** in `hv_win_init()` to trap guest `WFI` to EL2! Handle `ESR_EC_WFI` (`0x01`, `ISS.TI == 0`) in `hv_exc_sync()`'s unlocked fast path:
        - Call `hv_win_vgic_update_timers()`, `hv_win_vgic_drain_pending(cpu)`, `hv_win_vgic_update_vi(cpu)`.
        - If `!(mrs(HCR_EL2) & HCR_VI)` execute `sysop("wfe")` (never deep-sleeps, wakes immediately on physical IRQ/FIQ/timer/IPI/SEV), then re-run `hv_win_vgic_update_timers()` / `drain_pending` / `update_vi`, advance `ELR += 4`, and return!

### 3.4 16-Core Topology (`4E + 6P + 6P`)
- **`hv_win_psci.c` & `hv_win_vgic.c`:** `MAX_CPUS = 32` (`smp_asm.h:6`), `HV_WIN_PSCI_MAX_CLUSTERS = 16`, `normalize_mpidr()` produces exact T6041 MPIDRs (`0x0..0x3`, `0x10100..0x10105`, `0x10200..0x10205`), `GICR` stride `0x20000 * 16 = 0x200000`, `GICR_TYPER.Last` set on CPU 15. **PASSES.**
- **BLOCKER M5a — `smp.c:193, 229` (`smp_start_cpu` / `smp_stop_cpu`) Bit Collision on 6-Core P-Clusters!**
  ```c
  write32(start_base + 0x4, 1 << (4 * cpu->cluster + cpu->core));
  ```
  - On T6041 (`4E + 6P + 6P`): Cluster 1 cores `4..5` compute `4*1 + 4..5 = bits 8..9`, colliding directly with Cluster 2 cores `0..1` (`4*2 + 0..1 = bits 8..9`)!
  - **Fix:** For `T6031`/`T6032`/`T6034`/`T6040`/`T6041`/`T6050`/`T6051` (PMGR `CPU_START_OFF_T6031 = 0x88000` with >4-core clusters), verify against live Mac16,5 ADT/XNU whether `start_base + 0x4` uses linear `cpu_id` (`1 << index`) or 8-bit cluster stride (`1 << (8 * cpu->cluster + cpu->core)`); do NOT use `4 * cpu->cluster + cpu->core` when any cluster has `> 4` cores!
- **BLOCKER M5b — `smp.c:165-187`:** Skips writing secondary `RVBAR` (`write64(cpu->impl_reg, _vectors_start)`) solely because `!cpu_features->apple_sysregs_unlocked`, instead of testing the actual `RVBAR_LOCK` bit (`!(read64(cpu->impl_reg) & RVBAR_LOCK)`) like `smp.c:445` does for the boot CPU. If m1n1 is chainloaded on M4 Max with unlocked RVBARs, secondaries would fail to boot into chainloaded `_vectors_start`.

### 3.5 `AIC3` (> 1019 IRQs)
- `aic_regs.h:44`: `AIC_MAX_HW_NUM = 4096`; T6041 `max_irq = 4096`, `stride = 0x4a00` (`0x4000 + 5 * 0x200 = 0x4a00`) matches `aic.c:102-120` exactly. **VERIFIED OK.**
- **BLOCKER M4:** Fix `hv_win_msi_prepare_adt()` (`hv_win_msi.c:193-194`) default `256`-vector exhaustion + deterministic `[704..767]` platform SPI partition (Section 1.2 Step A).
- **Routing Gap:** `aic_set_affinity()` (`aic.c:225`) is a no-op on AIC2 & AIC3 (`if (aic->version != 1) return;`). `hv_win_vgic_deliver_aic_irq()` (`hv_win_vgic.c:1205`) injects directly on whichever CPU took the physical IRQ, ignoring `GICD_IROUTER`. Fix in Section 4.4.

### 3.6 `PMUVer=0`, `HACR_EL2[56]`, 1 GHz Timer & ARMv9.2 ID Registers
- `hv.c:295-296`: Sets `HCR_TID3` and `HACR_TRAP_PMU (BIT(56))`. `hv_win_vgic.c:1647-1651` clears `ID_AA64DFR0_EL1.PMUVer` (`bits [11:8] = 0`).
- **BUG M6a — `PMCCNTR_EL0` 40x Speed Error on M4 (`hv_win_vgic.c:1692`):**
  - `regs[rt] = mrs(CNTPCT_EL0) * 100ULL;` assumes 24 MHz `CNTFRQ_EL0` (`2.4 GHz`). On M3/M4 with 1 GHz `CNTFRQ_EL0`, this synthesizes **100 GHz**!
  - **Fix:** Scale dynamically: `u64 frq = mrs(CNTFRQ_EL0); regs[rt] = (frq >= 500000000ULL) ? (mrs(CNTPCT_EL0) * 4ULL) : (mrs(CNTPCT_EL0) * 100ULL);`.
- **BUG M6b — Contradictory ARMv9.2 Feature IDs on M4 (`hv_win_vgic.c:1623-1626, 1765-1768`):**
  - `ID_AA64PFR1_EL1` is passed through verbatim (exposing M4 `SME = 2` and potentially `MTE`), while `ID_AA64SMFR0_EL1` falls into `default:` and returns `0` (RAZ), and `HCR_EL2.ATA` is only set when `hv_sptm_mode == SPTM_EMULATION` (`hv.c:175`).
  - **Fix:** Mask `SME` (`GENMASK(27, 24)`) and `MTE` (`GENMASK(11, 8)`) in `ID_AA64PFR1_EL1` (and `vpmu_*` arrays at `hv_win_vgic.c:1680-1686` should be moved into `g_vgic` so `hv_win_vgic_init_state()` zeroes them on warm restart).

### 3.7 Stage-2 `VMID=1` vs AGX G16X UAT `VMID=0` (`hv_win_vmid.c`)
- `root_pa = 0x100_xxxx_xxxx` fits `HV_WIN_VTTBR_BADDR_MASK = GENMASK(47, 1)` (`hv_win_vmid.c:110-112`), `VMID=1` fits 8-bit `VTTBR_EL2[55:48]` (`VTCR_EL2.VS=0`), `TLBI VAE1OS` operand `((asid << 48) | ((va >> 12) & GENMASK(43, 0)))` is architecturally exact for 16 KiB UAT pages.
- **BUG M7a (`hv_win_vmid.c:186-187`):** `uat_tlbi_enter_vmid0()` executes `dsb ishst` before `TLBI *OS`. Because the AGX GPU UAT walker is in the **Outer Shareable** domain, **`dsb oshst`** (or `dsb osh`) is required before `TLBI ASIDE1OS/VAE1OS/VMALLE1OS` to guarantee CPU UAT PTE stores are visible to the GPU before invalidation.
- **BUG M7b (`hv_win_vmid.c:214, 236, 250, 262`):** Unlocked HVC fast path (`hv_exc.c:684`) increments `g_vmid.*_count` non-atomically across 16 cores -> change to `__atomic_fetch_add(..., __ATOMIC_RELAXED)`.
- **Optimization (`hv_win_vmid.c:157`):** On secondary CPU init (`hv_win_vmid_init_cpu`), use local `tlbi vmalls12e1` instead of broadcast `tlbi vmalls12e1is` to avoid 15 unnecessary global TLB shootdowns during 16-core boot.

---

## Section 4: Subtle EL2 Concurrency & Stability Bugs (8-Core M2 & 16-Core M4 Max)

### 4.1 CRITICAL (C1): Lost SGI Wakeups & Global `bhl` Lock Contention in `hv_exc_fiq()` (`hv_exc.c:807-883`)
- **Ordering Bug (`hv_exc.c:867-876`):**
  ```c
  if (mrs(SYS_IMP_APL_IPI_SR_EL1) & IPI_SR_PENDING) {
      if (hv_win_enabled)
          hv_win_vgic_drain_sgis(smp_id());   // <--- DRAINS FIRST
      ...
      msr(SYS_IMP_APL_IPI_SR_EL1, IPI_SR_PENDING); // <--- CLEARS AFTER!
      sysop("isb");
  }
  ```
  If another core pushes a new SGI and asserts `IPI_SR_PENDING` between `drain_sgis()` and `msr(IPI_SR_EL1, PENDING)`, the clear **swallows the new IPI signal**, stranding the SGI in the queue until the next 1-second slow tick -> Windows **`CLOCK_WATCHDOG_TIMEOUT` (`0x101`)**!
- **Global Lock Contention (`hv_exc.c:823-833`):** Every Windows SGI sets `ISR_EL1.F` (`0x40`), bypassing the fast path at line 823 and acquiring `spin_lock(&bhl)` in `hv_exc_entry()` at line 833! All 8/16 cores serialize behind `bhl` on every Windows DPC/TLB-shootdown IPI.
- **Exact Fix:** Add a dedicated lock-free Windows FIQ fast path at the top of `hv_exc_fiq()` (before `hv_exc_entry()`):
  1. Clear `IPI_SR_PENDING` **FIRST** (`msr(SYS_IMP_APL_IPI_SR_EL1, IPI_SR_PENDING); sysop("dsb ish"); sysop("isb");`), **THEN** call `hv_win_vgic_drain_pending(smp_id())` (draining timers + SGIs + cross-CPU SPIs!).
  2. Call `hv_win_vgic_update_timers()` (handles guest physical/virtual timer FIQs lock-free!).
  3. Only enter the slow `bhl` path when `(tick && smp_id() == interruptible_cpu)` (to poll `hv_tick()` USB proxy) or `hv_want_cpu != -1` or `hv_rendezvous_active != 0`.

### 4.2 CRITICAL (C2): Missing `VM_TMR_FIQ_ENA_EL2` Init on Secondary CPUs (`hv_win_vgic.c:1483-1503`)
- Neither `hv_init_secondary()` (`hv.c:417-495`) nor `hv_win_vgic_init_cpu()` (`hv_win_vgic.c:1483-1503`) enables `SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2` (`VM_TMR_FIQ_ENA_ENA_P | VM_TMR_FIQ_ENA_ENA_V`).
- On ECV-capable M2 & M4 Max, secondary cores run with a **1 Hz (1000 ms)** `hv_secondary_tick_interval` (`hv.c:200`). Until a secondary core takes an exception that calls `hv_update_fiq()`, guest timers armed after `PSCI_CPU_ON` will not raise EL2 FIQs for up to 1 second!
- **Exact Fix:**
  - In `hv_win_vgic_init_cpu()`: add `reg_set(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2, VM_TMR_FIQ_ENA_ENA_P | VM_TMR_FIQ_ENA_ENA_V); sysop("isb");`.
  - In `hv_win_init()` (when `hv_has_ecv`): explicitly clear `CNTHCTL_EL1PTEN` (`reg_clr(CNTHCTL_EL2, CNTHCTL_EL1PTEN)`) so guest `CNTP_*_EL0` writes always trap cleanly to `SYSREG_MAP` -> `hv_update_fiq()`, preventing `VM_TMR_FIQ_ENA_ENA_P` from ever getting stuck masked if iBoot left `EL1PTEN=1`.

### 4.3 CRITICAL (C3): `mmu_secondary_setup()` Stack Corruption on Warm Re-Entry (`memory.c:606-646`)
- `mmu_init()` (`memory.c:581`) checks `if (read_sctlr() & SCTLR_M) return;`, **but `mmu_secondary_setup()` (`memory.c:606`) does NOT**!
- On a second `hv_start_secondary(cpu)` (warm `exit-guest` -> `boot-uefi`, or `PSCI_CPU_OFF` -> `PSCI_CPU_ON`), line 642 executes `dc_ivac_range(secondary_stacks[smp_id()], SECONDARY_STACK_SIZE)` — **discarding dirty stack cache lines while the MMU & D-cache are already live** -> immediate EL2 crash!
- **Exact Fix:** Add `if (read_sctlr() & SCTLR_M) return;` at the very top of `mmu_secondary_setup()` (`memory.c:608`), and add `sysop("ic iallu"); sysop("dsb nsh"); sysop("isb");` at the end of `hv_init_secondary()` (`hv.c:493`) before `hv_enter_guest()`.

### 4.4 HIGH (C4): Multi-Core `hv_win_vgic.c` Data Races & Cross-CPU Routing
1. **Non-atomic RMW on `dist.active[]` & `redist[cpu].active0`:**
   - Unlocked `hv_win_vgic_do_iar1()` (`1279, 1281`) and `hv_win_vgic_do_eoir1()` (`1318, 1320`) race against each other across cores and against `bhl`-locked `dist_access()` (`749, 758`) / `redist_access()` (`952, 958`).
   - **Fix:** Replace all bitmask updates on `dist.active[]`, `dist.enable[]`, `dist.pending[]`, `redist[].active0`, `redist[].enable0`, `redist[].pending0` with `__atomic_or_fetch` / `__atomic_and_fetch` (`__ATOMIC_ACQ_REL`) and `__atomic_load_n(..., __ATOMIC_ACQUIRE)`.
2. **Cross-CPU `GICD_IROUTER` / `GICD_ISENABLER` / `GICR_ISENABLER0`:**
   - In `hv_win_vgic_deliver_aic_irq()` (`hv_win_vgic.c:1205-1229`): honor `g_vgic.dist.irouter[vintid - 32]`! Resolve `target_cpu = ops->smp_get_id(mpidr)`; if `target_cpu >= 0 && target_cpu != cpu && hv_started_cpus[target_cpu]`, call `hv_win_vgic_queue_irq(target_cpu, vintid, HV_WIN_VGIC_Q_SPI)` + `ops->smp_send_ipi(target_cpu)`.
   - In `GICD_ISENABLER` (`hv_win_vgic.c:702`) and `GICR_ISENABLER0` (`hv_win_vgic.c:930-931`): when enabling an IRQ targeting `target_cpu != cur_cpu`, send `ops->smp_send_ipi(target_cpu)` so `target_cpu` drains any previously queued pending entry.
   - In `hv_win_vgic_dist_access()` (`GICD_CTLR` EnableGrp1, `hv_win_vgic.c:647-650`): IPI all other started CPUs so they re-evaluate `update_vi()` / drain pending queues.
   - In `hw_set_vi()` (`hv_win_vgic.c:208-219`): append `sysop("isb");` after `hv_write_hcr()`.

### 4.5 HIGH (C5): `PSCI_CPU_SUSPEND` Stall, HVC `hv_update_fiq()` Omission, and Unlocked `SMC SYSTEM_RESET`
1. **`hv_win_psci.c:534` (`psci_cpu_suspend`):** Executes `sysop("wfi")` in EL2 without checking if `HCR_EL2.VI` or a queued IRQ is already pending (risking up to 1 s stall on secondary cores) and without checking M4 `CYC_OVRD` safety.
   - **Fix:** Call `hv_win_vgic_update_timers()`, `hv_win_vgic_drain_pending(cpu)`, `hv_win_vgic_update_vi(cpu)` before waiting; if `mrs(HCR_EL2) & HCR_VI`, return `HV_PSCI_SUCCESS` immediately; otherwise execute `hv_win_cyc_ovrd_safe ? sysop("wfi") : sysop("wfe")` and refresh timers/vGIC on wakeup.
2. **`hv_exc.c:684-688` (HVC return path):** Returns directly without calling `hv_update_fiq()` (unlike SMC at line 712).
   - **Fix:** Call `hv_update_fiq();` before `return do_gexit;` on the HVC fast path!
3. **`hv_exc.c:644-655` vs `hv_win_psci.c:117-127` (`SYSTEM_RESET` via SMC):**
   - `HVC SYSTEM_RESET` (`hv_exc.c:675-682`) properly acquires `hv_exc_entry()` -> `hv_exc_proxy()` (which suspends WDT and holds `bhl`).
   - `SMC SYSTEM_RESET` (`hv_exc.c:647` -> `hw_system_reset()`) calls `uartproxy_run()` **unlocked** without `bhl`, `hv_wdt_suspend()`, or `hv_rendezvous()`, risking WDT reboot and concurrent `uartproxy` corruption!
   - **Fix:** Intercept `ctx->regs[0] == HV_PSCI_FN_SYSTEM_RESET` in `ESR_EC_SMC` (and IMPDEF SMC `afsr1 == 0x1c00000`) identically to `ESR_EC_HVC`.

### 4.6 HIGH (C6): `CNTVOFF_EL2` Drift Across 8 / 16 Cores (`hv.c:487`, `hv_exc.c:45, 549`)
- `hv_exc.c:45` defaults `time_stealing = true`; `hv_exc_exit()` writes `msr(CNTVOFF_EL2, stolen_time)` (`hv_exc.c:549`), whereas `hv_init_secondary()` hardcodes `msr(CNTVOFF_EL2, 0)` (`hv.c:487`), and fast-path exits never refresh `CNTVOFF_EL2`.
- Any proxy pause while booting Windows creates permanent cross-core virtual counter skew (`CNTVCT_EL0` diverges between CPU 0 and CPUs 1..15 -> Windows `KeQueryPerformanceCounter` backward-time jumps / scheduler glitches).
- **Exact Fix:** Call `hv_set_time_stealing(false, true); msr(CNTVOFF_EL2, 0);` inside `hv_win_init()`, AND write `msr(CNTVOFF_EL2, hv_get_stolen_time());` in `hv_init_secondary()` so all 8/16 cores are guaranteed strictly lock-stepped at `CNTVOFF_EL2 == 0`.

---

## Section 5: Recommended Patch Order & Host/Hardware Verification Plan

1. **Patch Batch 1 (Immediate M2 Stability + M4 Pre-Flight Safety):**
   - `C1` (`hv_exc.c` FIQ clear-before-drain + lock-free Windows FIQ fast path)
   - `C2` (`hv_win_vgic_init_cpu` `VM_TMR_FIQ_ENA_EL2` init + `CNTHCTL_EL1PTEN` clear)
   - `C3` (`memory.c` `mmu_secondary_setup` MMU-active guard + `ic iallu` in `hv_init_secondary`)
   - `C4` (`hv_win_vgic.c` atomic bitmaps + `IROUTER` cross-CPU SPI delivery + `hw_set_vi` `isb`)
   - `C5` (`PSCI_CPU_SUSPEND` pending-VI check + HVC `hv_update_fiq()` + locked `SMC SYSTEM_RESET`)
   - `C6` (`hv_set_time_stealing(false, true)` + `CNTVOFF_EL2 = 0` sync)
   - `M1`, `M2`, `M3`, `M6`, `M7`, `P3` (M4 Max sysreg guards, `HCR_EL2.TWI` WFI fallback, 1 GHz `PMCCNTR_EL0`, `ID_AA64PFR1_EL1` SME/MTE mask, `dsb oshst` UAT broker, T6041 RAM-only ECAM `0x1CB0000000` / UART `0x429200000` / MSI stubs, `SPTM_NONE` assertion)
2. **Patch Batch 2 (L4 Safe xHCI Port-1 Pass-Through):**
   - `M4` (SPI partitioning: PCIe MSI `[512..703]`, `XHC1` fixed `[704..707]`, `XHC2` `[708..711]`, `ANS0` `712`, `COM0` `713`)
   - `P2` (T8110 DART implemented-SID verification + `exc_guard` protection)
   - `X1`, `X2` (dynamic tether `skip_mask`, `IODEV_USB1` teardown, PMGR `atc-phy1`->`dart-usb1`->`usb-drd1` enable, DWC3 `PRTCAP_HOST` + `USB2PHY_SIG_HOST` switch, `hv_win_xhci_handoff_clear_plan()`, T8112 profile IRQ fix)
   - DSDT `XHC1` (`PNP0D10`) node in `acpi/src/profiles.c` + `AsiWinAcpiDxe`
3. **Patch Batch 3 (Safe PCIe Pass-Through + M4 Max 16-Core SMP):**
   - `P1` (`hv_win_pcie_init` `pcie_init()` + per-DART PMGR enable + exclude `dart-apciec*` + active-bridge-only MSIMAP on T602x+ + profile fixes)
   - `M5` (`smp.c:193,229` 6-core cluster bit stride & `RVBAR_LOCK` check on M4 Max)
4. **Verification Gate:**
   - Extend `hypervisor/tests/test_hv_win.c` with host unit tests for: (a) T8110 DART partial-SID (`sid_count=16`) bypass, (b) `skip_mask` preserving Port 0, (c) `hv_win_msi` fixed SPI `704..707` + 192-vector PCIe MSI isolation, (d) `IROUTER` cross-CPU SPI queueing, (e) `PSCI_CPU_SUSPEND` early-return when `VI=1`, and (f) T6041 42-bit + 16-core `4E+6P+6P` topology.
   - Re-verify M2 L3 RAM-only boot (8 cores + warm `exit-guest` -> `boot-uefi` cycle!) before enabling L4 Port-1 (`flags=2`) with a USB-C keyboard/mouse or flash drive on Port 1 while Port 0 tether stays alive.
