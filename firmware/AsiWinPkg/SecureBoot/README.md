# AsiWinPkg UEFI Secure Boot, Measured Boot & Runtime NVRAM Persistence

This directory documents the opt-in **UEFI Secure Boot** profile, default **Measured Boot (`TPM2_ENABLE`)** integration, and **post-`ExitBootServices` UEFI NVRAM persistence bridge** in `AsiWinPkg`.

> **Key Hygiene Rule:** NEVER commit `.key`, `.pem`, `.pfx`, `.p12`, or private key material to this repository. Always generate ephemeral test keys outside the git worktree (for example under `/tmp/asiwin-sb-keys/`).

---

## 1. Build Profiles

| Profile | Command | Description |
| :--- | :--- | :--- |
| **Default (Measured Boot ON, Secure Boot OFF)** | `./firmware/build_uefi.sh --soc t8112 --hvc` | Fast dev build (`BaseCryptLibNull`, `AuthVariableLibNull`) with `DxeTpmMeasurementLib`, `DxeTpm2MeasureBootLib`, `Tcg2Dxe`, and `SmbiosMeasurementDxe` enabled. |
| **Opt-in UEFI Secure Boot + Measured Boot** | `./firmware/build_uefi.sh --soc t8112 --hvc --secure-boot` | Adds `-D SECURE_BOOT_ENABLE=TRUE`: links `OpensslLibCrypto`, `BaseCryptLib`, `RuntimeCryptLib`, `AuthVariableLib`, `DxeImageVerificationLib`, `SecureBootConfigDxe`, `Hash2DxeCrypto`, and `EnrollFromDefaultKeysApp`, enforcing signature verification (`0x04`) across all media sources. |
| **Explicit TPM2 Null Fallback** | `./firmware/build_uefi.sh --soc qemu-virt --no-tpm2` | Passes `-D TPM2_ENABLE=FALSE` to fall back to `TpmMeasurementLibNull`. |

`build_uefi.sh --secure-boot` automatically isolates its EDK2 build workspace (`ws-<soc>-<con>-sb`) and output image (`ASI_WIN_EFI-<soc>-<con>-sb.fd`) so default builds remain untouched.

---

## 2. Measured Boot (`TPM2_ENABLE = TRUE`)

`AsiWinPkg.dsc` replaces unconditional `TpmMeasurementLibNull` with `SecurityPkg/Library/DxeTpmMeasurementLib/DxeTpmMeasurementLib.inf` whenever `TPM2_ENABLE=TRUE` (the default):

- **`SecurityStubDxe` + `DxeTpm2MeasureBootLib`**: measures GPT partition tables (PCR[5]) and loaded PE/COFF drivers and boot loaders such as `bootmgfw.efi` (PCR[2] / PCR[4]).
- **`VariableRuntimeDxe` + `DxeTpmMeasurementLib`**: measures Secure Boot policy variables (`SecureBoot`, `PK`, `KEK`, `db`, `dbx`, `dbt`) into PCR[7].
- **`DxeImageVerificationLib` + `DxeTpmMeasurementLib`**: measures the signing authority (`EV_EFI_VARIABLE_AUTHORITY`) into PCR[7].
- **`SmbiosMeasurementDxe`**: measures filtered SMBIOS 3.0 tables into PCR[1].
- **`Tcg2Dxe`**: publishes `EFI_TCG2_PROTOCOL`, measures handoff tables / `BootOrder` / `Boot####` / separator events / `ExitBootServices`, and uses `HashLibBaseCryptoRouterDxe` (SHA-1/256/384/512) when `SECURE_BOOT_ENABLE=TRUE` or `HashLibTpm2` (zero OpenSSL dependency) otherwise.
- **Safe absence behavior**: `PcdTpmInstanceGuid` defaults to `gEfiTpmDeviceInstanceNoneGuid` (all-zero GUID) until platform CRB TPM2 discovery sets `PcdTpmBaseAddress` and `PcdTpmInstanceGuid`. When no TPM2 device is active (e.g., QEMU virt without TPM), `Tpm2InstanceLibDTpm` performs zero MMIO accesses and `Tcg2Dxe` exits cleanly with `EFI_UNSUPPORTED`.

---

## 3. Ephemeral Test Key Generation & Enrollment

Generate local test PK, KEK, and db keys outside the git tree:

```bash
chmod +x firmware/AsiWinPkg/SecureBoot/generate_test_keys.sh
./firmware/AsiWinPkg/SecureBoot/generate_test_keys.sh --out /tmp/asiwin-sb-keys
```

The script refuses to write into any git worktree and creates:
- Public DER certificates (`PK.der`, `KEK.der`, `db.der`) for direct enrollment in UEFI Setup (`Device Manager -> Secure Boot Configuration -> Custom Mode`).
- Signed EFI Signature Lists (`PK.auth`, `KEK.auth`, `db.auth`) when `efitools` is installed.
- `enroll_notes.txt` with exact enrollment order (`db` -> `KEK` -> `PK`).

To boot signed Windows 11 ARM64 (`bootmgfw.efi`) with Secure Boot enforced:
1. Enroll **Microsoft Windows Production PCA 2011** and **Windows UEFI CA 2023** (and optionally **Microsoft Corporation UEFI CA 2011** / **2023**) into `db`.
2. Enroll **Microsoft Corporation KEK CA 2011** / **KEK 2K CA 2023** into `KEK`.
3. Enroll your Platform Key into `PK` last (transitions `SetupMode=0`, `SecureBoot=1`).
4. Verify in Windows PowerShell: `Confirm-SecureBootUEFI` returns `True` and `msinfo32` reports `Secure Boot State: On`.

> **Note on Authenticated Variables & `AsiWinNvVarsDxe`:** `PK`/`KEK`/`db`/`dbx` carry `EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS`. When `AuthVariableLib` is active, unsigned replay of raw `GetVariable()` payloads is intentionally rejected by `VariableRuntimeDxe` (logged and skipped safely by `AsiWinNvVarsDxe`). Production Secure Boot key persistence requires either signed `.auth` enrollment or an EL2-protected authenticated store.

---

## 4. Post-`ExitBootServices` UEFI NVRAM Persistence Bridge

`AsiWinNvVarsDxe` (`DXE_RUNTIME_DRIVER`) extends ESP file-backed NVRAM (`\EFI\ASIWIN\NvVars.bin`) to support Windows runtime `SetVariable()` calls (such as `bcdedit /bootsequence` setting `BootNext`, `BootOrder`, and `Boot####` entries):

- **Shared Runtime Mailbox (`ASIMBX1\0`)**: physically contiguous `EfiRuntimeServicesData` buffer (`64 B` cacheline-aligned header + `256 KiB` canonical `ASINV01\0` payload), protected by a strictly monotonic `uint64_t Sequence` counter, `PayloadCrc32`, and `HeaderCrc32` (both IEEE 802.3 CRC-32).
- **Offset-Addressed Shadow Store**: `asi_nvvars_rt_store_t` stores zero interior pointers (arena offsets only), supports runtime create/update/`APPEND_WRITE`/delete-tombstone tracking, enforces per-variable (`64 KiB`) and total (`256 KiB`) caps atomically, and converts all top-level pointers cleanly in `SetVirtualAddressMap()` while keeping `mRuntimeMailboxPhys` as a Guest Physical Address (IPA) for EL2.
- **EL2 SMCCC64 HVC Contract (`ASI_NVVARS_RUNTIME_HVC_ID = 0xC6000039`)**:
  - `X1 = 0` (`OP_QUERY`): probe support (`0` = supported; `-1` / `-38` = safe RAM fallback).
  - `X1 = 1` (`OP_REGISTER`): `X2 = mRuntimeMailboxPhys`, `X3 = TotalBytes`.
  - `X1 = 2` (`OP_FLUSH`): `X2 = mRuntimeMailboxPhys`, `X3 = Sequence` (invoked after cacheline clean on runtime `SetVariable` and on runtime `ResetSystem` if dirty).
  - `X1 = 3` (`OP_LOAD`): `X2 = mRuntimeMailboxPhys`, `X3 = Capacity` (boot-time readback of EL2-retained runtime mailbox before ESP mount).
- **Safe Fallback**: if EL2 does not implement `0xC6000039` (`ENOSYS` / `SMCCC_NOT_SUPPORTED`), `AsiWinNvVarsDxe` never crashes runtime — `VariableRuntimeDxe` and the RAM mailbox remain coherent and valid.
