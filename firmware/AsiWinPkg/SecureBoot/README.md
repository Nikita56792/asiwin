# AsiWinPkg UEFI Secure Boot, Measured Boot, Blackbox & Authenticated NVRAM

This directory documents the opt-in **UEFI Secure Boot** profile, default **Measured Boot (`TPM2_ENABLE`)** activation (`AsiWinTpm2ConfigDxe` + `Tcg2Dxe`), **crash-only RAMOOPS Blackbox (`AsiWinBlackboxDxe`)**, and **EL2-backed authenticated UEFI NVRAM persistence (`AsiWinNvVarsDxe`, `HVC 0xC6000040`)** in `AsiWinPkg`.

> **Key Hygiene Rule:** NEVER commit `.key`, `.pem`, `.pfx`, `.p12`, or private key material to this repository. Always generate ephemeral test keys outside the git worktree (for example under `/tmp/asiwin-sb-keys/`).

---

## 1. Build Profiles

| Profile | Command | Description |
| :--- | :--- | :--- |
| **Default (Measured Boot ON, Secure Boot OFF, 3 MiB FD)** | `./firmware/build_uefi.sh --soc t8132 --hvc` | Fast dev build (`BaseCryptLibNull`, `AuthVariableLibNull`, Wave 11 3 MiB FD parity) with `AsiWinTpm2ConfigDxe`, `DxeTpmMeasurementLib`, `DxeTpm2MeasureBootLib`, `Tcg2Dxe`, `SmbiosMeasurementDxe`, and `AsiWinBlackboxDxe` enabled. |
| **Opt-in UEFI Secure Boot + Measured Boot (4 MiB FD)** | `./firmware/build_uefi.sh --soc t8132 --hvc --secure-boot` | Adds `-D SECURE_BOOT_ENABLE=TRUE` (automatically bumps FD to `4 MiB` / `0x400000` so OpenSSL + TCG2 + `EnrollFromDefaultKeysApp` never overflow FV): links `OpensslLibCrypto`, `BaseCryptLib`, `RuntimeCryptLib`, `AuthVariableLib`, `DxeImageVerificationLib`, `SecureBootConfigDxe`, `Hash2DxeCrypto`, and `EnrollFromDefaultKeysApp`, enforcing signature verification (`0x04`) across all media sources with `64 KiB` `PcdMaxAuthVariableSize` (`0x10000`) and `512 KiB` `PcdVariableStoreSize` (`0x80000`). |
| **Secure Boot + Pre-provisioned Default Keys** | `./firmware/build_uefi.sh --soc t8132 --hvc --secure-boot --default-keys-dir /tmp/asiwin-sb-keys` | Also wires `SecureBootDefaultKeysDxe` + raw FFS sections (`PK.der`, `KEK.der`, `db.der`, `dbx.bin`) from an external directory outside git so `EnrollFromDefaultKeysApp.efi` can enroll `PKDefault`/`KEKDefault`/`dbDefault`/`dbxDefault` in one step. |
| **Apple M4 Pro (`T6040`) Target** | `./firmware/build_uefi.sh --soc t6040 --hvc --secure-boot` | Builds 14-core Apple M4 Pro firmware using `DsdtT6040.inf`. Supported `--soc` targets: `qemu-virt`, `t6041` (`m4-max`), `t6040` (`m4-pro`), `t8112` (`m2`), `t8132` (`m4`). |
| **Explicit TPM2 Null Fallback** | `./firmware/build_uefi.sh --soc qemu-virt --no-tpm2` | Passes `-D TPM2_ENABLE=FALSE` to fall back to `TpmMeasurementLibNull`. |

`build_uefi.sh --secure-boot` automatically isolates its EDK2 build workspace (`ws-<soc>-<con>-sb`) and output image (`ASI_WIN_EFI-<soc>-<con>-sb.fd`) so default 3 MiB builds remain untouched.

---

## 2. Measured Boot (`TPM2_ENABLE = TRUE` + `AsiWinTpm2ConfigDxe`)

`AsiWinPkg.fdf` dispatches `AsiWinTpm2ConfigDxe.inf` inside `APRIORI DXE` **strictly before `Tcg2Dxe.inf`** (immediately after `Pcd.inf` and `CpuDxe.inf`):

- **`AsiWinTpm2ConfigDxe`**: inspects the FDT HOB (`/tpm@f4000000`, `/soc/tpm`, `/asiwin/tpm`, or compatible `"asi,vtpm-crb"` / `"tcg,tpm-crb"` / `"microsoft,tpm-crb"`), maps the 5-locality CRB window (`0x0F4000000`, `0x5000` B) as `EFI_MEMORY_UC | EFI_MEMORY_XP`, validates `TPM_INTF_ID` (`INTF_ID_LO[3:0] == 1` CRB active, Apple fTPM `INTF_ID_HI == 0x0001106B` or valid TCG VID), `TPM_LOC_STATE` (`RegValid`), and CRB buffer sizes, then sets:
  - `PcdTpmBaseAddress = 0x0F4000000ULL`
  - `PcdTpmInstanceGuid = gEfiTpmDeviceInstanceTpm20DtpmGuid`
  - `PcdTpm2HashMask = HASH_ALG_SHA256` (`0x00000002`)
- **Safe absence behavior**: when no TPM2 is present (e.g., QEMU virt without FDT TPM or `--no-tpm2`), `AsiWinTpm2ConfigDxe` performs zero unmapped MMIO reads and leaves `PcdTpmInstanceGuid` as `gEfiTpmDeviceInstanceNoneGuid` so `Tcg2Dxe` exits cleanly with `EFI_UNSUPPORTED`.
- **`Tcg2Dxe`**: publishes `EFI_TCG2_PROTOCOL`, measures firmware volumes (PCR[0]), handoff tables / `BootOrder` / `Boot####` / separator events / `ExitBootServices`, and uses `HashLibBaseCryptoRouterDxe` when `SECURE_BOOT_ENABLE=TRUE` or `HashLibTpm2` otherwise.
- **`SecurityStubDxe` + `DxeTpm2MeasureBootLib`**: measures GPT partition tables (PCR[5]) and loaded PE/COFF drivers and boot loaders such as `bootmgfw.efi` (PCR[2] / PCR[4]).
- **`VariableRuntimeDxe` + `DxeImageVerificationLib` + `DxeTpmMeasurementLib`**: measures Secure Boot policy variables (`SecureBoot`, `PK`, `KEK`, `db`, `dbx`, `dbt`) and signing authorities (`EV_EFI_VARIABLE_AUTHORITY`) into PCR[7].
- **`SmbiosMeasurementDxe`**: measures filtered SMBIOS 3.0 tables into PCR[1].

---

## 3. Ephemeral Test Key Generation & Enrollment

Generate local test PK, KEK, db, and placeholder dbx keys outside the git tree:

```bash
chmod +x firmware/AsiWinPkg/SecureBoot/generate_test_keys.sh
./firmware/AsiWinPkg/SecureBoot/generate_test_keys.sh --out /tmp/asiwin-sb-keys
```

The script refuses to write into any git worktree and creates:
- Public DER certificates (`PK.der`, `KEK.der`, `db.der`) and a valid SHA-256 EFI Signature List (`dbx.bin`) usable directly with `--default-keys-dir /tmp/asiwin-sb-keys` or UEFI Setup (`Device Manager -> Secure Boot Configuration -> Custom Mode`).
- Signed EFI Signature Lists (`PK.auth`, `KEK.auth`, `db.auth`) when `efitools` is installed.
- `enroll_notes.txt` with exact enrollment order (`db` -> `KEK` -> `PK`) and `EnrollFromDefaultKeysApp.efi` usage.

To boot signed Windows 11 ARM64 (`bootmgfw.efi`) with Secure Boot enforced:
1. Enroll **Microsoft Windows Production PCA 2011** and **Windows UEFI CA 2023** (and optionally **Microsoft Corporation UEFI CA 2011** / **2023**) into `db`.
2. Enroll **Microsoft Corporation KEK CA 2011** / **KEK 2K CA 2023** into `KEK`.
3. Enroll your Platform Key into `PK` last (transitions `SetupMode=0`, `SecureBoot=1`).
4. Verify in Windows PowerShell: `Confirm-SecureBootUEFI` returns `True` and `msinfo32` reports `Secure Boot State: On`.

---

## 4. Authenticated NVRAM (`ASINV02`) & Post-`ExitBootServices` Persistence (`HVC 0xC6000040`)

`AsiWinNvVarsDxe` (`DXE_RUNTIME_DRIVER`) provides `512 KiB` (`0x80000`) ESP + EL2-backed NVRAM with `64 KiB` (`0x10000`) per-variable capacity (required for Microsoft UEFI `dbx`) and `ASINV02` authenticated variable metadata preservation:

- **`ASINV02\0` Canonical Format (Version 2, Backward-Compatible `ASINV01\0` Decode)**: preserves `MonotonicCount`, `TimeStamp` (16-byte UEFI `EFI_TIME`), `PubKeyIndex`, and `AuthFlags` per record alongside IEEE 802.3 CRC-32 integrity validation, while still decoding legacy `ASINV01\0` blobs cleanly.
- **Shared Runtime Mailbox (`ASIMBX1\0`)**: physically contiguous `EfiRuntimeServicesData` buffer (`64 B` cacheline-aligned header + `512 KiB` canonical `ASINV02\0` payload), protected by a strictly monotonic `uint64_t Sequence` counter, `PayloadCrc32`, and `HeaderCrc32`.
- **Offset-Addressed Shadow Store**: `asi_nvvars_rt_store_t` stores zero interior pointers, supports runtime create/update/`APPEND_WRITE`/delete-tombstone tracking, unwraps `EFI_VARIABLE_AUTHENTICATION_2` timestamps, enforces `EndOfDxe` authenticated-variable lock + anti-rollback, and converts all top-level pointers cleanly in `SetVirtualAddressMap()`.
- **EL2 SMCCC64 HVC Contract (`HV_WIN_HVC_NVRAM` / `ASI_NVVARS_RUNTIME_HVC_ID = 0xC6000040`)**:
  - `X1 = 0` (`OP_QUERY`): probe support (`0` = supported; `-1` / `-38` = safe RAM fallback).
  - `X1 = 1` (`OP_REGISTER`): `X2 = mRuntimeMailboxPhys`, `X3 = TotalBytes`.
  - `X1 = 2` (`OP_FLUSH`): `X2 = mRuntimeMailboxPhys`, `X3 = Sequence` (invoked after cacheline clean on runtime `SetVariable` and on runtime `ResetSystem` if dirty).
  - `X1 = 3` (`OP_LOAD`): `X2 = mRuntimeMailboxPhys`, `X3 = Capacity` (boot-time readback of EL2-retained mailbox before ESP mount).
  - `X1 = 4` (`OP_COMMIT_SEAL`): `X2 = mRuntimeMailboxPhys`, `X3 = Sequence` (invoked on `gEfiEndOfDxeEventGroupGuid` to seal authenticated NVRAM state to `ASIWIN_EL2_VAULT`).
  - `X1 = 5` (`OP_LOCK_END_OF_DXE`): `X2 = mRuntimeMailboxPhys`, `X3 = 0` (invoked on `gEfiEndOfDxeEventGroupGuid` to irreversibly latch the `EndOfDxe` auth lock in EL2).
- **Safe Fallback**: if EL2 does not implement `0xC6000040` (`ENOSYS` / `SMCCC_NOT_SUPPORTED`), `AsiWinNvVarsDxe` never crashes — `VariableRuntimeDxe`, local `EndOfDxe` lock, and the RAM mailbox remain coherent and valid.

---

## 5. Outbound Crash-Only Blackbox (`HVC 0xC6000041`) & `boot.cfg` Reader

`AsiWinBlackboxDxe` queries `HV_WIN_HVC_BLACKBOX` (`0xC6000041`, `OP_QUERY=0`, `OP_READ_AND_WIPE=1`) on DXE boot:
- If a prior sanitized crash record (`ASIBB01\0`, valid dual CRC-32, up to `4 MiB`) exists in EL2 RAMOOPS, reads and atomically wipes it, persists it to ESP `\EFI\ASIWIN\last_crash.bin`, and publishes volatile UEFI variable `AsiWinLastCrashInfo` for Windows `asiwin_diag_bundle.ps1`.
- Reads and validates `\EFI\ASIWIN\boot.cfg` (`profile=gaming_wx|security_nv2`, `active_slot=A|B`, `win_flags`), publishing volatile `AsiWinBootConfig` telemetry.
