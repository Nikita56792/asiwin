# Milestone M9 Architectural Feasibility & Security Boundaries (`TSO`, `SEP / Touch ID`, `FEAT_NV2 / Hyper-V`)

> **Verification & Engineering Honesty Classification**
> - **Class A (Verified on Host / Static Architecture / M2 Baseline):** All register encodings, `unified-m1n1-win` EL2 source contracts, `hv_win_tpm.c` CRB fTPM 2.0 host tests (37/37 C11 suites, 33,130 assertions), `ASIBOOT0` `pack_boot_bin.py` multi-SoC packing/inspection (`t8112`/`t8132`/`t6040`/`t6041`), and `AsiWinBootGuard` BCD/DeviceGuard invariants (`tools/verify_specs.py` Checks 10 & 18).
> - **Class B (Pending Live M4 Silicon Execution at Original M9 Draft):** Live M4 (`T8132` / `T6040` / `T6041`) hardware probe of `AIDR_EL1[9]` + `ACTLR_EL12[1]` + cross-core store-buffering (`SB`) litmus test; live M4 persistent fTPM Windows Hello sign-in soak; and `FEAT_NV2` nested Hyper-V / WSL2 / VBS bring-up on Apple Silicon.
>
> **Update (Dec 2026, HEAD f107c09):** Two major subsystems originally scoped as future work in this M9 feasibility study have now landed and been verified on Apple M4 (`T8132`, `Mac16,13`):
> 1. **Wave 12 Persistent Vault fTPM 2.0, UEFI Secure Boot & Authenticated NVRAM** (`hypervisor/el2_security/{vault,ftpm_bitlocker,nvram_auth}/`, 64 MiB `ASIWIN_EL2_VAULT`, `HVC 0xC6000040`, `AsiWinTpm2ConfigDxe` + `Tcg2Dxe` + `EnrollFromDefaultKeysApp`, enforced by `tools/verify_specs.py` Checks 19–22).
> 2. **Wave 13 Apple M4 `FEAT_NV2` Nested Virtualization** (`hypervisor/el2_security/nv2_nested/`, `HVC 0xC6000043`, `HV_WIN_FLAG_NV2_NESTED` / `HV_WIN_FLAG_NV2_VBS`, Profile B `security_nv2`, enforced by `tools/verify_specs.py` Check 23) — **implemented and live-booted on M4 `T8132`**.
>
> Meanwhile, **Apple Hardware TSO on M4** (locked `IMP_DEF` sysregs) and **Apple SEP / Touch ID biometric authentication** remain **permanent hardware boundaries**. The detailed architectural analysis below is preserved intact for reference.

---

## 1. Guarded `AIDR_EL1` + `ACTLR_EL12` M4 Hardware TSO Probe Design

### 1.1 Current State & Why M4 Is Safely Skipped Today

On Apple M1–M3 (`T8103`, `T8112`, `T602x`, `T8122`, `T603x`), `unified-m1n1-win` supports opt-in Apple Hardware Total Store Ordering via `HV_WIN_FLAG_TSO` (`BIT(6)` = `0x40`, `--tso`).

- **Static SoC gate (`hv_win.h:254-276`, `hv_win_tso_soc_supported()`):** Whitelists unlocked M1/M2/M3 chip IDs (`0x8103`, `0x6000..0x6002`, `0x8112`, `0x6020..0x6022`, `0x8122`, `0x6030`, `0x6031`, `0x6034`) and explicitly returns `false` on M4 (`0x8132` Donan, `0x6040` Brava Chop, `0x6041` Brava) and unknown SoCs (verified in `hypervisor/tests/test_hv_win.c`, Suite 15).
- **M4 CPU feature flags (`chickens.c:112-116`):** `features_m4` sets `.apple_sysregs_unlocked = false` and `.actlr_el2 = true`.
- **Runtime EL2 enable path (`hv.c:1807-1835`):** Gates TSO activation on `hv_win_tso_soc_supported(chip_id) && cpu_features->apple_sysregs_unlocked`, wraps `reg_set(SYS_ACTLR_EL12, BIT(1))` (or M1 legacy `SYS_IMP_APL_ACTLR_EL12`) in `exc_guard = GUARD_SKIP`, checks `exc_count == prev_exc && (actlr_val & BIT(1)) != 0`, and clears `BIT(1)` on hypervisor exit (`hv.c:2084-2093`).

**Why M4 cannot simply be added to the static whitelist:**
1. Starting with M4, Apple locked proprietary `IMP_DEF` system registers behind SPTM / lockdown policy (`apple_sysregs_unlocked == false`, `SYS_IMP_APL_SPR_LOCKDOWN_EL2 = sys_reg(3,4,15,0,5)` / `EL1 = sys_reg(3,4,15,0,6)`).
2. Although raw `kmutil configure-boot --raw` boots `m1n1` directly at EL2 without macOS GL2 SPTM loaded, **actual M4 silicon behavior of `AIDR_EL1.TSO` (`BIT(9)`) and `SYS_ACTLR_EL12` (`sys_reg(3,5,1,0,1)`) bit 1 across both E-cores (`Donan-E`/`Brava-E`) and P-cores (`Donan-P`/`Brava-P`) is unverified on live hardware (Class B)**.
3. Furthermore, even if `ACTLR_EL12[1]` is writable without trapping, a sticky register bit alone does **not** prove the load/store unit actually enforces TSO semantics; hardware may treat `BIT(1)` as RAZ/WI or gate it on an `ACTLR_EL2` / cluster chicken bit.

### 1.2 Exact EL2 Register & Exception-Trap Safety Preconditions

Any future live M4 TSO probe (**Class B — execute only on an isolated `m1n1-stub` tethered boot, never in production `ASIBOOT0` until silicon-proven**) MUST satisfy all seven preconditions below:

| # | Precondition | Exact Architectural / EL2 Requirement | Failure Mode Prevented |
|---|---|---|---|
| **P1** | **Raw EL2 VHE Context** | `CurrentEL == 2`, `HCR_EL2.E2H == 1`, raw `kmutil --raw` boot (no GL2 SPTM active), interrupts masked (`DAIF.{D,A,I,F}` = masked on probing core). | Avoids GL2 trap redirection and concurrent FIQ/tick races during register probing. |
| **P2** | **Clean Synchronous Trap Guard** | Save `exc_guard`; set `exc_guard = GUARD_SKIP \| GUARD_SILENT`; snapshot `prev_exc = exc_count`; execute `dsb sy; isb` before and after each register access. | `exception.c:336-344` skips the faulting 4-byte `MRS`/`MSR` (`elr += 4`), increments `exc_count`, and skips `SYS_IMP_APL_L2C_ERR_STS` when `!apple_sysregs_unlocked` (preventing recursive EL2 UNDEF). |
| **P3** | **SError Quiesce Barrier** | Ensure `DAIF.A` is briefly unmasked after `dsb sy; isb` under `GUARD_SKIP` (or poll `ISR_EL1.A`) to detect asynchronous External Abort / SError if an `IMP_DEF` write triggers a deferred fault. | Prevents a silent deferred SError from surfacing inside Windows EL1 seconds later. |
| **P4** | **Architectural `SYS_ACTLR_EL12` Only** | On M4 (`features_m4.actlr_el2 == true`), probe ONLY architectural `SYS_ACTLR_EL12` (`sys_reg(3,5,1,0,1)`) and `SYS_ACTLR_EL2` (`sys_reg(3,4,1,0,1)`). Never touch M1-only `SYS_IMP_APL_ACTLR_EL12` (`sys_reg(3,6,15,14,6)`). | Prevents guaranteed UNDEF (`EC=0x18`) from removed legacy Apple encoding. |
| **P5** | **`AIDR_EL1` Pre-Check** | Read `AIDR_EL1` (`op0=3, op1=1, CRn=0, CRm=0, op2=7`) first under `GUARD_SKIP`. Require `exc_count == prev_exc` AND `(aidr & BIT(9)) != 0` (`AIDR_EL1_TSO`). | Aborts immediately with zero register writes if silicon does not advertise TSO. |
| **P6** | **Heterogeneous E+P Symmetry** | Run the guarded read/write/readback/restore probe on **at least one E-core (Cluster 0) and one P-core (Cluster 1, plus Cluster 2 on `T604x`)**, and wrap `hv_init_secondary()`'s `msr(SYS_ACTLR_EL12, ...)` (`hv.c:2124`) in `exc_guard`. | Prevents asymmetric cluster faults or mixed TSO/weak memory ordering across cores (`hv_start()` panic or silent data corruption). |
| **P7** | **Non-Destructive Restore & Opt-In Gate** | Always restore original `ACTLR_EL12` value when probing; only keep `BIT(1)` set when `HV_WIN_FLAG_TSO` is explicitly requested AND the probe passed on every online core. | Preserves default weak-ordered ARM64 IPC and zero regression on non-TSO boots. |

### 1.3 Probe State Machine & Mandatory Silicon Litmus Verification (Class B)

```
EL2 Guarded Probe (BSP + 1 E-core + 1 P-core):
  1. [GUARD_SKIP] aidr = mrs(AIDR_EL1)
     └─ trap OR !(aidr & BIT(9)) ──────────────────────► TSO_UNSUPPORTED (skip)
  2. [GUARD_SKIP] orig_el2 = mrs(SYS_ACTLR_EL2)
                  orig_el12 = mrs(SYS_ACTLR_EL12)
     └─ trap ──────────────────────────────────────────► TSO_LOCKED_READ (skip)
  3. [GUARD_SKIP] msr(SYS_ACTLR_EL12, orig_el12 | BIT(1)); isb()
                  rd_el12 = mrs(SYS_ACTLR_EL12)
                  msr(SYS_ACTLR_EL12, orig_el12); isb()
     └─ trap OR !(rd_el12 & BIT(1)) ───────────────────► TSO_LOCKED_OR_WI (skip)
  4. [Class B Silicon Proof — Store-Buffering Litmus Test]
     Run 2-core SB litmus (P0: STR x=1; LDR r0=y || P1: STR y=1; LDR r1=x, no DMB):
     - Control (`ACTLR_EL12[1]=0`): MUST observe weak reordering (r0==0 && r1==0) > 0
     - Under test (`ACTLR_EL12[1]=1`, E-P & P-P pairs, >= 10^7 iters): MUST observe 0
     └─ any (0,0) observed ────────────────────────────► TSO_BIT_INEFFECTIVE (skip)
  5. Record per-boot verified capability -> allow opt-in `--tso` (`HV_WIN_FLAG_TSO`).
```

### 1.4 Production Policy (Even If M4 Silicon Passes)

Even if live M4 silicon passes all 5 steps above, **`HV_WIN_FLAG_TSO` MUST remain strictly opt-in (`--tso`), disabled by default**:
- Unmodified `ntoskrnl.exe` and Windows Prism have no knowledge of Apple's proprietary `ACTLR_EL1.TSO_EN` bit and cannot toggle it per thread at context switch (unlike macOS XNU / Rosetta 2 or patched Linux `PR_SET_MEM_MODEL_TSO`).
- Global EL1 TSO restricts store-load reordering across the entire Windows kernel, drivers, and native ARM64 processes (~5–10% native ARM64 IPC penalty), whereas Windows Prism already uses architectural `FEAT_LRCPC2` (`LDAPR`/`STLR`) for standard x64 translation. Opt-in `--tso` is reserved strictly for legacy lock-free x64 workloads that exhibit weak-ordering races.

---

## 2. Touch ID / Apple SEP Hardware Cryptographic Boundary vs. Persistent `fTPM 2.0`

### 2.1 Why Touch ID Biometrics & SEP Keys Cannot Be Exposed to Windows Hello

Apple Silicon Touch ID (`Mesa`) is **permanently unsupported** for native Windows biometric sign-in due to hard silicon and cryptographic boundaries — not merely a missing Windows driver:

1. **Autonomous Hardware Coprocessor (`SEP`):** The Secure Enclave Processor (`iop-sep,ascwrap-v4` @ `0x25E400000` on `T8112`, and M4 SEP equivalent) executes Apple-signed SEPOS in isolated memory behind `dart-sep` and an inline memory encryption engine. Application Processor EL0/EL1/EL2 cores have zero direct access to SEP internal SRAM, key registers, or decrypted biometric templates.
2. **Factory UID Pairing & Private Sensor Bus:** Each Mesa Touch ID sensor is cryptographically paired at manufacture to its specific SoC's fused **SEP UID key**. Raw fingerprint frames, calibration data, and enrollment/match operations traverse a private SEP-owned SIO/SPI bus — never exposed to AP memory in cleartext.
3. **Apple Boot Trust-Chain Enforcement:** SEP validates the iBoot / LocalPolicy / macOS trust cache before enabling biometric services and communicates via Apple's proprietary encrypted mailbox/SBIO protocol. A bare-metal Windows EL2 boot via raw `kmutil --raw` runs outside macOS XNU/trust-cache by design; SEP will not attest or release biometric match assertions or SEP-bound keys to Windows.
4. **Windows Hello ESS (Enhanced Sign-in Security) Contract:** Windows Biometric Framework (WBF) **ESS** requires a Microsoft-signed VTL1 secure biometric package bound to a Windows-attested hardware sensor pipeline. Producing such a signed package is impossible without joint Apple + Microsoft hardware/firmware cooperation.

> **Distinct Mechanical Function (Fully Supported Without SEP):** The physical Touch ID key's mechanical press switch is reported by **SMC RTKit** (`ACPI\APPL0007`, live key `bHLD` and async notification `0x7201` / `BTN_TOUCHID=0x06`), completely independent of SEP biometrics. Routing that mechanical press to Windows as a Power/Wake button (`PNP0C0C` via `GED0` SPI 716 or VHF HID System Control) cleanly supports Sleep/Lock/Wake without interacting with SEP.

### 2.2 Clean Native Replacement: Persistent EL2 `fTPM 2.0` + Windows Hello PIN / Passkey

> **Update (Dec 2026, HEAD f107c09):** The Vault-backed persistent **fTPM 2.0 + BitLocker / Measured Boot + UEFI Secure Boot + Authenticated UEFI NVRAM** architecture designed below is now **implemented in Wave 12** (`hypervisor/el2_security/{vault,ftpm_bitlocker,nvram_auth}/`, sealed with HKDF-SHA256 + ChaCha20-Poly1305 AEAD and NIST SP 800-90A HMAC-SHA256-DRBG into the EL2-private 64 MiB `ASIWIN_EL2_VAULT` GPT partition `A51E1200-BA07-4F7D-8C2A-E127A0170001`, paired with `HVC 0xC6000040`, `AsiWinTpm2ConfigDxe` + `Tcg2Dxe` + `EnrollFromDefaultKeysApp`, and verified by `tools/verify_specs.py` Checks 19–22). **Apple SEP / Touch ID biometrics** remain a permanent hardware boundary.

Windows 11 ARM64 provides full **Windows Hello PIN**, **Next Generation Cryptography (NGC)** key protection, and **FIDO2/WebAuthn Passkey** support on top of a standards-compliant TPM 2.0 — requiring zero access to Apple SEP:

#### What Already Exists in `unified-m1n1-win` (Class A — Host-Verified)
- **EL2 CRB fTPM 2.0 (`hv_win_tpm.c` / `hv_win_tpm.h`):** Exposes a TCG PC Client PTP **Command Response Buffer (CRB)** TPM 2.0 at IPA `0x0F4000000` (5 localities × 4 KiB = `0x5000`, `ACPI\MSFT0101` + ACPI `TPM2` table), with zero heap allocations inside EL2 traps and self-contained FIPS 180-4 SHA-256 / SHA-1.
- **Verified Command Surface (`test_hv_win.c` Suites 13, 18, 25, 27 + `verify_specs.py` Check 18):** Implements `TPM2_Startup`, `Shutdown`, `SelfTest`, `GetCapability`, `GetRandom`, `PCR_Read`, `PCR_Extend`, `CreatePrimary`, `ReadPublic`, `NV_ReadPublic`, `NV_Read`, `StartAuthSession` (HMAC + Policy + Trial), `EvictControl`, `HierarchyChangeAuth`, `Clear`, `PolicyCommandCode`, `PolicyGetDigest`, `DictionaryAttackLockReset`, and `DictionaryAttackParameters`.

#### Persistent State Architecture for Cross-Reboot Windows Hello PIN & NGC
Today `g_tpm` in `hv_win_tpm.c` lives solely in EL2 RAM and is cleared on hypervisor exit (`hv_win_tpm_reset()`). To make Windows Hello PIN (`0x81000001` SRK and NGC persistent keys) and BitLocker metadata survive cold reboots cleanly:

1. **Isolated Non-Volatile Backing Store (Zero macOS APFS Touch):**
   - Store a compact, versioned state container (`\EFI\AsiWin\tpm2_state.bin`, ≤ 128 KiB on the Windows ESP, or a dedicated `ASI_TPM_NV` GPT partition) containing: primary hierarchy seeds (Endorsement, Storage, Platform), persistent object table (`0x81000000..0x817FFFFF`), defined NV indices (`0x01000000..`), hierarchy authValues, lockout state, and monotonic generation counter.
2. **Machine-Bound Authenticated Encryption:**
   - Encrypt and authenticate the state blob with AEAD (`AES-256-GCM` or `ChaCha20-Poly1305`) using a key derived via `HKDF-SHA256` from immutable platform identity (SoC ECID + ADT `/serial-number` — the exact stable hardware anchor already used by `AsiWinSmbiosDxe` for deterministic SMBIOS UUIDv5) plus a fixed domain separation tag.
   - Use atomic two-slot (`A`/`B` ping-pong with CRC32 + AEAD tag + monotonic generation counter) writes so power loss mid-flush can never corrupt Windows Hello credentials.
3. **Lifecycle Hooks:**
   - **Boot load:** UEFI (`AsiWinPkg`) reads and passes the encrypted blob via reserved boot memory / FDT `/chosen/asiwin,tpm-state` (or EL2 loads it pre-guest) before Windows executes `TPM2_Startup(TPM_SU_CLEAR)`.
   - **Dirty flush:** Persist on `TPM2_EvictControl`, `TPM2_HierarchyChangeAuth`, `TPM2_Clear`, `TPM2_Shutdown(TPM_SU_STATE)`, and PSCI `SYSTEM_OFF` / `SYSTEM_RESET`.
4. **Full Cryptographic Engine Upgrade Path:**
   - Behind the unchanged `0x0F4000000` CRB MMIO trap, replace the minimal subset emulator with a freestanding `-mgeneral-regs-only` build of **`libtpms` / TCG TPM 2.0 Reference Implementation** to cover full RSA-2048/ECC-P256 `TPM2_Create`, `TPM2_Load`, `TPM2_Sign`, `TPM2_Unseal`, and `TPM2_Certify` required by Windows Hello NGC key attestation and BitLocker TPM+PIN.

#### Honest Security Boundary Disclosure
- **What EL2 persistent `fTPM 2.0` + Windows Hello PIN provides:** Full guest OS/user-mode credential isolation (Windows EL1/EL0 cannot read EL2-resident seeds or raw wrapping keys directly), native Windows Hello PIN unlock, Microsoft Edge/Windows passkeys, and BitLocker OS integration — with **zero** modification to macOS Full Security or SEP.
- **What it does NOT provide:** Hardware fuse-level offline tamper resistance equivalent to Apple SEP or a discrete SPI TPM 2.0 chip (an attacker with physical access to macOS/1TR can read both the Windows ESP file and the ADT ECID/serial). Users requiring hardware-rooted biometric or FIDO2 authentication under Windows 11 should use an external **USB-C FIDO2 / Passkey / WBF ARM64 key** (e.g., YubiKey Bio) over USB-C (`XHC1`).

---

## 3. `FEAT_NV2` / `HCR_EL2.NV` Architectural Design Study for Future Nested Hyper-V / WSL2 / VBS

> **Update (Dec 2026, HEAD f107c09):** **Apple M4 `FEAT_NV2` nested virtualization is now implemented (Wave 13, `hypervisor/el2_security/nv2_nested/`) and live-booted on M4 `T8132`** (`hv_win_nv2_state.c`, `hv_win_nv2_s2.c`, `hv_win_nv2_gic_timer.c`; `HVC 0xC6000043`; `HV_WIN_FLAG_NV2_NESTED` bit 29 / `HV_WIN_FLAG_NV2_VBS` bit 30; Profile B `security_nv2` `0x00000007f3cf13bf`). On M4 silicon, hardware CPU-side `ICH_LR0..7_EL2` registers are available and hardware-multiplexed, 16 KiB/4 KiB shadow Stage-2 tracks sub-page `W^X` splits while strictly reserving `VMID 0` for AGX UAT TLBI, and `harden_windows_update.ps1` now supports `-BootProfile` (defaulting safely to Profile A `gaming_wx` with `hypervisorlaunchtype=off`, and gating `vsmlaunchtype=auto` on WHQL-signed drivers to prevent `BugCheck 0x7B` under test-signing — enforced by `tools/verify_specs.py` Check 23). Hardware TSO on M4 and Apple SEP / Touch ID remain permanent hardware boundaries.

### 3.1 Why Hyper-V, WSL2, and VBS Fail on the Current Flat EL2 Hypervisor

`unified-m1n1-win` currently runs Windows 11 ARM64 at **Non-Secure EL1** under a flat single-level EL2 configuration (`hv.c:482-488, 1894-1897`):

```
HCR_EL2 = HCR_API | HCR_APK | HCR_TEA | HCR_E2H | HCR_RW | HCR_AMO | HCR_VM
        | HCR_IMO | HCR_FMO | HCR_TSC | HCR_TID3 [| HCR_TWI on locked M4]
```

If Windows BCD sets `hypervisorlaunchtype=auto` (or Windows Update enables VBS / HVCI / Credential Guard / WSL2):
1. `winload.efi` / `hvloader.efi` attempts to initialize Microsoft's ARM64 Hypervisor (`hvax64.exe`), which requires **EL2** control over `HCR_EL2`, `VTTBR_EL2`, `VTCR_EL2`, `VBAR_EL2`, `CNTVOFF_EL2`, and GICv3 `ICH_*_EL2` registers.
2. Because L1 Windows executes at EL1 without `HCR_EL2.{NV, NV2}`, `winload.efi` either detects `CurrentEL == EL1` and aborts hypervisor startup, or triggers untrapped EL2-register UNDEF faults / boot hangs inside `hvloader.efi`.
3. Separately, enabling **HVCI (Memory Integrity)** rejects non-WHQL test-signed kernel drivers (`AppleAns.sys`, `StartType=0`), producing an immediate **`BugCheck 0x7B (INACCESSIBLE_BOOT_DEVICE)`** before desktop login.

### 3.2 What Apple Silicon Hardware Provides (and What `m1n1` Already Has)

- Apple Silicon M2, M3, and M4 cores implement ARMv8.4-A **`FEAT_NV2`** (`ID_AA64MMFR2_EL1.NV == 0b0010`, bits `[27:24]`), which redirects L1-guest EL1 accesses to EL2 system registers into an EL2-configured memory backing page pointed to by **`VNCR_EL2`** (eliminating most per-register trap overhead), while trapping `ERET`, `HVC`, `SMC`, TLBI/AT instructions, and non-VNCR control transitions to L0 EL2.
- `unified-m1n1-win` **already contains minimal `SPTM_NESTED_VIRT` scaffolding** for tracing macOS SPTM (`hv.c:445-446, 499-504, 2138-2141`):
  - Per-CPU 16 KiB-aligned backing pages `nvMem[MAX_CPUS][0x800]` (`VNCR_EL2`) and `anvMem[MAX_CPUS][0x800]` (`SYS_IMP_APL_AVNCR_EL2 = sys_reg(3,4,15,10,7)`).
  - `HCR_NV2` (`BIT(45)`) and `HCR_NV` (`BIT(42)`) bit definitions and `ESR_ISS_DABORT_VNCR` (`BIT(13)`) in `arm_cpu_regs.h`.
- **Critical honesty boundary:** That scaffolding is strictly for macOS SPTM passthrough/tracing. It provides **none** of the five architectural subsystems required to run Windows `hvax64.exe` (Hyper-V / WSL2 / VBS) as an L1 guest hypervisor.

### 3.3 Five Engineering Subsystems Required for Nested Hyper-V / WSL2 / VBS

```mermaid
flowchart TB
    L2["L2 Guests: Windows VTL0 / VTL1 / WSL2 Linux VM<br/>(Physical EL0/EL1, Shadow Stage-2 VMID 2..N)"]
    L1["L1 Guest Hypervisor: winload.efi + hvax64.exe<br/>(Physical EL1 with HCR_EL2.NV=1, NV2=1, VNCR_EL2, VMID 1)"]
    L0["L0 Bare-Metal EL2 Hypervisor: unified-m1n1-win<br/>• VNCR_EL2 + ERET/HVC/TLBI Trap Emulator<br/>• Nested Stage-2 Shadow MMU (4 KiB L1 -> 16 KiB HW)<br/>• Software GICv3 ICH_*_EL2 <-> Apple AICv2/AICv3<br/>• Virtual Timer Mux (L0 240Hz / L1 CNTHP / L2 CNTV)<br/>• VMID 0 AGX UAT TLBI Broker + Tether/PMGR Guards"]
    HW["Apple Silicon Hardware (M2 / M4)<br/>FEAT_NV2 + 16 KiB Stage-2 + AICv2/AICv3 + AGX UAT"]

    L2 <-->|"Traps to L0 -> Virtual Exception to L1 vEL2"| L0
    L1 <-->|"VNCR_EL2 memory + ERET/TLBI/ICH traps"| L0
    L0 <--> HW
```

| Subsystem | Architectural Challenge on Apple Silicon | Engineering Scope Required in L0 (`unified-m1n1-win`) |
|---|---|---|
| **1. `FEAT_NV2` / `VNCR_EL2` vEL2 State Machine** | L1 `hvax64.exe` runs its own vEL2 kernel at physical EL1 (`HCR_EL2.{NV, NV2} = {1, 1}`, plus `NV1` when L1 `vHCR_EL2.E2H == 0`) and switches to L2 guests via `ERET`. | Maintain per-vCPU `vEL2` architectural state synced with `nvMem[cpu]`; handle `ESR_EC_ERET` (`0b011010`) L1→L2 world switches; inject L2 `HVC`/Stage-2/IRQ exits into L1 `vVBAR_EL2` (`vESR_EL2`, `vELR_EL2`, `vSPSR_EL2`, `vHPFAR_EL2`); handle `ESR_ISS_DABORT_VNCR` faults; mask/advertise `ID_AA64MMFR2_EL1.NV` cleanly under `HCR_EL2.TID3`. |
| **2. Nested Stage-2 Shadow MMU (`S2_L0_L2`)** | **16 KiB vs. 4 KiB granule mismatch:** Apple Silicon M1–M4 hardware Stage-2 only supports **16 KiB** pages (`hv_vm.c:20`), whereas Windows ARM64 / `hvax64.exe` builds **4 KiB** L1→L2 Stage-2 tables (especially for VBS/HVCI W^X page-level splits inside a 16 KiB frame!). | Build an on-demand shadow Stage-2 composer (`L2-IPA → L1-IPA → Host-PA`) that intersects permissions (`S2AP`/`XN`) with L0's own hard security exclusions (Port 0 tether window, `PMGR0`/`PMGR1` guards, EL2 heap); handle 4 KiB sub-page permission conflicts within a 16 KiB hardware page via fault-and-flip tracking; allocate disjoint hardware **VMIDs** (`VMID 0` strictly reserved for AGX UAT TLBI per `hv_win_vmid.h:57`, `VMID 1` for L1 vEL2, `VMID 2..N` for L2 VTL0/VTL1/WSL2 roots); intercept and shadow L1 `TLBI IPAS2*` / `TLBI VMALLS12*`. |
| **3. Software GICv3 `ICH_*_EL2` Hypervisor Interface** | Apple Silicon has **no ARM GICv3 hardware** (`ICH_LRn_EL2`, `ICH_HCR_EL2`, `ICH_VMCR_EL2` do not exist on M1–M4). `hv_win_vgic.c` currently only emulates `ICC_*_EL1` + GICD/GICR for L1. | Trap and emulate the entire GICv3 Hypervisor Control register set (`ICH_HCR_EL2`, `ICH_VTR_EL2`, `ICH_VMCR_EL2`, `ICH_MISR_EL2`, `ICH_EISR_EL2`, `ICH_ELRSR_EL2`, `ICH_AP1R0_EL2`, `ICH_LR0..15_EL2`); reconcile physical AICv2/AICv3 IRQs (L0-owned devices) with L1-programmed `ICH_LR` entries for L2; inject GICv3 maintenance interrupt (`PPI 25`) to L1 vEL2 on LR EOI/underflow/NP conditions. |
| **4. Nested Timer Virtualization** | L0 uses EL2 timers for the 240 Hz tick + 60 FPS shadow framebuffer blitter; L1 Hyper-V programs `CNTHP_*_EL2` / `CNTHV_*_EL2` and non-zero `vCNTVOFF_EL2` for L2 partitions. | Virtualize `CNTHP`/`CNTHV` and compose `hw_CNTVOFF_EL2 = l0_off + l1_vCNTVOFF_EL2` on every L1↔L2 switch while preserving zero-drift `CNTPCT_EL0` QPC and `VM_TMR_FIQ_ENA` wakeups across all 8–16 cores. |
| **5. M4 & Platform Coexistence Invariants** | M4 requires `HCR_EL2.TWI` WFI→WFE emulation (`hv.c:1895-1896`), 42-bit PA (`0x100_0000_0000` DRAM base), and `VMID 0` AGX UAT isolation (`hv_win_vmid.c`). | Ensure L2 `WFI` traps are correctly routed (L0 safe `WFE` emulation when `vHCR_EL2.TWI == 0`, virtual trap to L1 when `vHCR_EL2.TWI == 1`); ensure `hv_win_vmid.c` restores the active L1/L2 shadow `VTTBR_EL2` (not hardcoded `VMID 1`) after every `VMID 0` AGX UAT TLBI. |

**Feasibility Verdict:** Upstream `aurora-silicon/aura` has already demonstrated `FEAT_NV2` + emulated GICv3/GICv2m running Hyper-V / WSL2 on Apple Silicon M3 Max (`T6031`) and M5 (`T8142`), confirming nested virtualization on Apple Silicon is **architecturally feasible**, but constitutes a major dedicated post-M9 engineering track (estimated multi-thousand-line L0 hypervisor redesign + exhaustive multi-core shadow-MMU concurrency verification).

### 3.4 Mandatory Guardrail: Why `AsiWinBootGuard` MUST Keep `hypervisorlaunchtype=off` Enforced

Until all five `FEAT_NV2` subsystems above are implemented, stress-tested, and verified on target silicon, **`tools/wdk_build/harden_windows_update.ps1` and the `\AsiWinBootGuard` Scheduled Task** (`C:\Windows\System32\AsiWinBootGuard.ps1`, checked by `tools/verify_specs.py` Check 10) **MUST remain unconditionally enforced** on every M2 and M4 Windows 11 installation:

- **Enforced BCD invariants (at Startup, Shutdown/Reboot Events 1074/109, and Windows Update Events 19/43):**
  - `bcdedit /set {current} hypervisorlaunchtype off` (plus `{default}` and sweep of all OS loader GUIDs)
  - `bcdedit /set {current} vsmlaunchtype off`
- **Enforced Registry invariants (`SYSTEM` & `SOFTWARE` DeviceGuard):**
  - `EnableVirtualizationBasedSecurity = 0`
  - `Scenarios\HypervisorEnforcedCodeIntegrity\Enabled = 0`
  - `Scenarios\CredentialGuard\Enabled = 0`, `KernelShadowStacks\Enabled = 0`, `LsaCfgFlags = 0`
- **Why removing this guard prematurely is a boot-brick vector:** A single monthly Windows Cumulative Update or Feature Update (24H2→25H2→26H2) can silently re-enable VBS/HVCI or reset `hypervisorlaunchtype` to `auto`. Without `FEAT_NV2`, the next reboot hangs in `hvloader.efi` or crashes with `BugCheck 0x7B`.

### 3.5 Graduation Gates Before Relaxing `AsiWinBootGuard` (`EnforceHypervisorOff = 0`)

`EnforceHypervisorOff` may only be lifted on a specific SoC family after **every** gate below is **Class B live-silicon verified**:

1. **Host & Silicon `FEAT_NV2` Compliance:** Full `VNCR_EL2`, `ERET`, `HVC`, `TLBI IPAS2*/VMALLS12*`, and 4 KiB-over-16 KiB shadow Stage-2 MMU passing dedicated C11 host fuzz/concurrency tests AND live boot of `hvax64.exe` (`msinfo32` reports *"A hypervisor has been detected"*).
2. **GICv3 `ICH_*_EL2` Stability:** Zero lost interrupts or `BugCheck 0x101 (CLOCK_WATCHDOG_TIMEOUT)` under 8-core (M2) / 10-to-16-core (M4) VTL0 + WSL2 Linux VM stress soak ($\ge 1$ hour).
3. **AGX GPU UAT & Tether Safety:** Verified zero cross-VMID TLB flushes (`VMID 0` isolated from L1 `VMID 1` and all L2 `VMID 2..N`) and zero bypass of L0 Port 0 / PMGR1 exclusion windows from L1 or L2.
4. **WHQL / Attestation Driver Signing (for HVCI / VBS):** All boot-start and platform drivers (`AppleAns.sys`, `AppleInput.sys`, `ApplePower.sys`, `AppleAgx*`, `AppleAudio.sys`, `AppleWlanBt*`) carry valid Microsoft WHQL / Attestation signatures so `testsigning=off` + HVCI never triggers `BugCheck 0x7B`.
5. **Dual-Boot & Recovery Preservation:** Verified 10× clean reboot cycles (`Windows 11 ↔ macOS`) with `ASIBOOT0`, zero impact to `Macintosh HD` Full Security, and working rescue BCD fallback (`hypervisorlaunchtype=off`).
