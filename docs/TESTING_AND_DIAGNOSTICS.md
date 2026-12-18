# Верификация, тестирование и диагностика (`TESTING_AND_DIAGNOSTICS`)

Полное инженерное руководство по контрактной верификации (**`specs/platform_abi.json`** + **23 проверки `verify_specs.py`**), тестированию безопасности EL2 (**7 сьютов `hypervisor/el2_security/*` + `evil_guest_test`**), сбору пост-аварийной телеметрии (**4 MiB RAMOOPS Blackbox `HVC 0xC6000041`** + **`asiwin_diag_bundle.ps1`**), мастер-регрессии `check_stack.py`, стендам QEMU и живой диагностике Windows 11 ARM64 на Apple Silicon (`M4` / `M2`).

---

## 1. SSOT Platform ABI (`specs/platform_abi.json`) и 23 проверки `verify_specs.py`

Все межслойные контракты (HVC ID `0xC6000000..0xC6000043`, 64-битные биты `HV_WIN_FLAG_*` `0..34`, профили загрузки `wave11` / `wave11_direct_icc` / `wave12_gaming_wx` / `wave13_security_nv2`, формат `ASIBOOT0` + `ASISIG00`, параметры `ASIWIN_EL2_VAULT` и фиксированные MMIO/SPI окна) зафиксированы в **[specs/platform_abi.json](../specs/platform_abi.json)** и **[specs/hardware_contracts.json](../specs/hardware_contracts.json)**.

```bash
# 1. Проверить синхронизацию сгенерированных C/EDK2/Python заголовков с platform_abi.json
python3 tools/gen_platform_abi.py --check

# 2. Запустить все 23 контрактные проверки HASE/SDD (~0.15 с)
python3 tools/verify_specs.py

# 3. Строгий режим (включая проверку внешних артефактов на $W11_DEV перед релизом)
python3 tools/verify_specs.py --strict-manifest
```

### Полный список 23 проверок `tools/verify_specs.py`

| # | Функция в `verify_specs.py` | Что гарантирует |
|---:|---|---|
| 1 | `check_01_spec_schema_integrity` | Целостность схемы `specs/hardware_contracts.json` |
| 2 | `check_02_inf_dch_and_decoration` | DCH-правила всех 10 драйверов (`$WINDOWS NT$`, `PnpLockdown=1`, `DIRID 13`, `NTarm64.10.0...22000`, `.NT`) |
| 3 | `check_03_agx_kmd_icd_abi` | Паритет ABI `DxgkDdiEscape` (`ASI_AGX_OP_*`) между `AppleAgx` и `apple-agx-vk` |
| 4 | `check_04_vk_icd_manifest_and_exports` | Корректность JSON-манифестов и экспортов Vulkan ICD |
| 5 | `check_05_kernel_zero_fpu_and_safe_c` | **Ноль FPU/NEON-токенов**, запрещённых C-функций и голого `_Static_assert` во всех kernel `.c` файлах |
| 6 | `check_06_apple_ans_pa_align_and_diag` | 16 KiB физическое выравнивание DMA и телеметрия `g_ans_diag` в `AppleAns` |
| 7 | `check_07_apple_audio_q31_protection` | Инварианты защиты динамиков Q31 DSP и fail-closed `emergency_muted` в `AppleAudio` |
| 8 | `check_08_apple_power_pep_440f8_guard` | Защита от `SError` на регистре `+0x440F8` (M4) и границы MMIO в `ApplePower` |
| 9 | `check_09_apple_agx_tdr_self_healing` | Контракты TDR и самовосстановления в `AppleAgx` |
| 10 | `check_10_windows_update_boot_guard` | Безопасные дефолты `harden_windows_update.ps1` и `AsiWinBootGuard` (защита от `0x7B`) |
| 11 | `check_11_m1n1_xhci_port0_protection` | Неприкосновенность отладочного Порта 0 (`skip_mask`) в tethered-режиме |
| 12 | `check_12_bringup_pmu_zero_write_guard` | AST-проверка запрета импорта `m1n1.setup` / `m1n1.hw.pmu` во всех `bringup/*.py` |
| 13 | `check_13_acpi_soc_mmio_irq_and_inf_match` | Согласованность ACPI профилей SoC, MMIO, IRQ и `_HID`/`_CID` в INF |
| 14 | `check_14_sln_and_vcxproj_sync` | Синхронизация `AsiWinDrivers.sln` со всеми `.vcxproj` проектами |
| 15 | `check_15_wdk_manifest_and_protected_paths` | Проверка `wdk_build_manifest.json` и запрет записи в защищённые пути |
| 16 | `check_16_acpi_el2_irq_msi_parity` | Паритет SPI между ACPI и EL2, **0 коллизий** с окном PCIe MSI `[512..703]` |
| 17 | `check_17_s0ix_and_port0_tether_invariants` | Инварианты Modern Standby S0ix (`D0Exit` без `VhfDelete`/`HCRST`) и запрет `ATC0` на Порте 0 |
| 18 | `check_18_smbios_spb_and_ftpm_hello_contracts` | Детерминированный SMBIOS UUIDv5, passive SPB I2C и контракт CRB fTPM 2.0 `0x0F4000000` |
| **19** | **`check_19_hvc_registry_collision_and_parity`** | **Wave 12:** 0 коллизий HVC ID (запрет совпадения `0xC6000039` ISP и `0xC6000040` NVRAM) |
| **20** | **`check_20_platform_abi_codegen_sync`** | **Wave 12:** полная побайтовая синхронизация `hv_win_abi_gen.h`, `AsiWinPlatformAbiGen.h` и `asiwin_platform_abi_gen.py` с `specs/platform_abi.json` |
| **21** | **`check_21_uefi_tpm2_and_secure_boot_wiring`** | **Wave 12:** корректная проводка `AsiWinTpm2ConfigDxe` (в `APRIORI` строго до `Tcg2Dxe`), `SecureBoot`, `AuthVariableLib` и `AsiWinNvVarsDxe` (`0xC6000040`) |
| **22** | **`check_22_wave12_security_and_ab_contracts`** | **Wave 12:** контракты `ANS_LBA_FIREWALL`, `ASIWIN_EL2_VAULT`, `DMA_DART_LOCKDOWN`, `THIN_EL2_WX`, `RAMOOPS 0xC6000041` и Ed25519 A/B `0xC6000042` |
| **23** | **`check_23_wave13_nv2_coexistence_invariants`** | **Wave 13:** инварианты `FEAT_NV2` (`0xC6000043`), резервация `VMID 0` за AGX UAT, дефолт `GamingThinEL2` в `harden_windows_update.ps1` и защита `vsmlaunchtype=off` при `testsigning=on` |

---

## 2. 7 модульных сьютов `hypervisor/el2_security/*` + Adversarial `evil_guest_test`

Все модули безопасности Wave 12–13 написаны на freestanding C11 (zero libc/heap/FPU) и компилируются на хосте под **ASan + UBSan** с жёсткими флагами `-Wall -Wextra -Werror`:

```bash
# Прогнать все 7 модульных сьютов + сквозной adversarial evil_guest_test
for s in ans_firewall vault dma_wx ftpm_bitlocker nvram_auth blackbox_ab nv2_nested tests; do
  make -C "hypervisor/el2_security/$s" test
done
```

| # | Каталог в `hypervisor/el2_security/` | Тестовый сьют | Что проверяется |
|---:|---|---|---|
| 1 | [`ans_firewall/`](../hypervisor/el2_security/ans_firewall/) | `test_ans_firewall.c` | TOCTOU-безопасные shadow-очереди ANS2, блокировка чтения/записи/TRIM за пределами Windows LBA (macOS APFS, Recovery, Vault), блокировка `FORMAT_NVM`/`SANITIZE`, **compacted virtual GPT** (`slots 0..N-1` + пересчёт CRC-32) и SART guest-RAM clamp |
| 2 | [`vault/`](../hypervisor/el2_security/vault/) | `test_vault.c` | 64 MiB `ASIWIN_EL2_VAULT` (`ASIVAULT`), `HKDF-SHA256`, `ChaCha20-Poly1305 AEAD`, обнаружение порчи тега/подмены данных, A/B ping-pong и anti-rollback счётчик поколений |
| 3 | [`dma_wx/`](../hypervisor/el2_security/dma_wx/) | `test_dma_wx.c` | DART-T8020/T8110 lockdown для USB/PCIe (запрет `BYPASS_DART` для DMA-SID, сохранение MSI bypass-SID, вырезание DART MMIO из S2), 16 KiB Stage-2 `W^X` и санитайзер `SENR` (`0x0F4008000`) |
| 4 | [`ftpm_bitlocker/`](../hypervisor/el2_security/ftpm_bitlocker/) | `test_ftpm_bitlocker.c` | NIST SP 800-90A `HMAC-SHA256-DRBG`, команды CRB fTPM 2.0 (`0x0F4000000`), запечатывание/распечатывание BitLocker и персистентность через Vault |
| 5 | [`nvram_auth/`](../hypervisor/el2_security/nvram_auth/) | `test_nvram_auth.c` | Аутентифицированный UEFI NVRAM (`HVC 0xC6000040`, формат `ASINV02`, обратная совместимость с `ASINV01`, `APPEND_WRITE`, anti-rollback по `TimeStamp`, необратимая блокировка `EndOfDxe`) |
| 6 | [`blackbox_ab/`](../hypervisor/el2_security/blackbox_ab/) | `test_blackbox_ab.c` | 4 MiB RAMOOPS blackbox (`HVC 0xC6000041`: `OP_QUERY`/`OP_READ_AND_WIPE`, `ASIBB01\0`, очистка секретов), RFC 8032 Ed25519 `ASISIG00` и 3-strike WDT A/B rollback (`HVC 0xC6000042`) |
| 7 | [`nv2_nested/`](../hypervisor/el2_security/nv2_nested/) | `test_nv2_nested.c` | Wave 13 Apple M4 `FEAT_NV2` (`VNCR_EL2`, 4 KiB-over-16 KiB Shadow S2 с fault-and-flip `W^X`, жёсткая резервация `VMID 0` за AGX UAT, мультиплексирование `vICH_LR` → `ICH_LR0..7_EL2`, `HVC 0xC6000043`) |
| + | [`tests/`](../hypervisor/el2_security/tests/) | `evil_guest_test.c` | **Сквозной adversarial-сьют:** симулирует враждебного гостя Windows, пытающегося прочитать macOS APFS/Vault/сырой GPT, совершить TOCTOU-атаку на NVMe/DSM, сломать DART DMA, нарушить `W^X` или подделать аутентифицированный NVRAM |

---

## 3. 4 MiB RAMOOPS Crash-Only Blackbox (`HVC 0xC6000041`) и `asiwin_diag_bundle.ps1`

### 3.1 Как работает 4 MiB RAMOOPS Blackbox (Wave 12 Phase 3)
В автономных сборках (без USB-C `uartproxy`) любой сбой EL2, неожиданный синхронный/асинхронный отказ или таймаут WDT записывается в выделенную **4 MiB область RAMOOPS DRAM** (переживает тёплую перезагрузку):
- **Формат записи:** магия `ASIBB01\0`, двойная проверка целостности IEEE CRC-32, регистры исключения EL2 (`ESR_EL2`, `ELR_EL2`, `FAR_EL2`, `SPSR_EL2`), адреса PC всех активных ядер (до 32 CPU), последние **256 trace-событий** и **64 KiB** кольцевой лог с обязательной очисткой потенциальных секретов.
- **Строго исходящий контракт (`HVC 0xC6000041`):** допускаются **только** `OP_QUERY (0)` и `OP_READ_AND_WIPE (1)`. Нулевой входящий канал управления — гость не может внедрять код или изменять состояние EL2 через Blackbox.
- **Сохранение в UEFI (`AsiWinBlackboxDxe`):** на следующей загрузке DXE-драйвер атомарно вычитывает и стирает дамп из EL2, сохраняет его на ESP в **`\EFI\ASIWIN\last_crash.bin`** и публикует волатильную UEFI-переменную `AsiWinLastCrashInfo` для сбора в Windows.

### 3.2 Пользовательский сборщик диагностики (`tools/wdk_build/asiwin_diag_bundle.ps1`)
Скрипт [asiwin_diag_bundle.ps1](../tools/wdk_build/asiwin_diag_bundle.ps1) формирует локальный диагностический архив **`asiwin-diag-report-<timestamp>.zip`** для разбора багов и отчётов сообщества:

```powershell
# Интерактивный сбор с явным согласием пользователя и анонимизацией ON (по умолчанию)
powershell.exe -ExecutionPolicy Bypass -File .\asiwin_diag_bundle.ps1

# Неинтерактивный сбор с явным флагом согласия в указанную папку
powershell.exe -ExecutionPolicy Bypass -File .\asiwin_diag_bundle.ps1 -AcceptConsent -OutputDir C:\AsiWin\Diagnostics
```

- **Строгий allowlist собираемых файлов:**
  - ESP `\EFI\ASIWIN\last_crash.bin` (4 MiB RAMOOPS дамп), `boot.cfg` и `boot_slots.json`;
  - `C:\AsiWin\health_report.json` (`AsiWinHealthSvc`) и `C:\Windows\Logs\AsiWinBootGuard.log`;
  - метаданные `HKLM:\SOFTWARE\AsiWin\BootGuard`, до 3 свежих минидампов `C:\Windows\Minidump\*.dmp`;
  - статус PnP для устройств `Apple*` / `APPL*` / `APG*` / `MSFT0101` / Broadcom, счётчики WDDM/AGX TDR;
  - сводка BCD (`bcdedit /enum all` + элементы `250000f0`/`250000f4`), статус Secure Boot (`Confirm-SecureBootUEFI`), TPM (`Get-Tpm`) и статус BitLocker (`manage-bde -status`).
- **Жёсткие гарантии приватности:**
  - **НИКОГДА** не собирает пароли, хеши, дампы LSASS, кусты SAM/SECURITY, пользовательские документы, профили браузеров, SSH-ключи или **ключи восстановления BitLocker** (`manage-bde -protectors -get` запрещён в коде).
  - **Анонимизация включена по умолчанию (`-Anonymize:$true`):** вырезает имя хоста, имя пользователя, серийные номера, machine UUID и MAC-адреса, а 48-значные ключи BitLocker, PEM-ключи и поля `password`/`token`/`secret` вычищаются всегда (даже при `-Anonymize:$false`).

---

## 4. Полный набор хост-тестов, `check_stack.py` и стенды QEMU

```bash
source tools/env.sh

# 1. Хост unit-тесты всех 10 драйверов + Vulkan ICD winsys (ASan + UBSan + MSVC cross-check)
for d in apple-ans apple-agx apple-agx-vk apple-ane apple-audio apple-camera apple-input apple-media apple-power apple-wlan-bt; do
  make -C "drivers/$d" test
done

# 2. Динамический ACPI (multi-SoC) + iasl -d roundtrip
make -C acpi test

# 3. Хост-тесты EL2 (hypervisor/tests) + Python pytest (tooling, bringup, boot_entry, pack_boot_bin) + Swift installer
make -C hypervisor/tests test
.venv/bin/python -m pytest tools/ bringup/ hypervisor/tests/
swift test --package-path installer

# 4. Мастер-раннер Tier 1 + Tier 2 (QEMU / Watari / SPTM)
.venv/bin/python tools/check_stack.py
```

Стенды QEMU (`tools/launch_w11_qemu.py` — использует временные APFS CoW-снапшоты, `swtpm`, `caffeinate` и детект BSOD/PANIC):
```bash
# Быстрая проверка установленной Windows 11 ARM64 (HVF 8 vCPU, -snapshot)
.venv/bin/python tools/launch_w11_qemu.py \
  --mode hvf --smp 8 --memory 4G \
  --disk "$W11_DEV/images/win11-arm64-l4-installed.qcow2" \
  --label hvf-desktop-check

# Полная эмуляция EL2 (TCG, 16 ядер, AsiWinPkg + vGIC 53/53) + GDB на :1234
.venv/bin/python tools/launch_w11_qemu.py \
  --mode tcg-el2 --smp 16 --memory 2G \
  --kernel "$W11_DEV/edk2/out/ASI_WIN_EFI-qemu_virt-pl011.fd" \
  --disk "$W11_DEV/images/winram-l4-signed.img" \
  --marker "[VGIC-SELFTEST] PASS" --timeout 45
```

---

## 5. Живая диагностика на реальном железе (`asiwin_win_ctl.py` и tethered `m1n1` proxy)

### 5.1 Онлайн-управление и диагностика внутри Windows (`AsiWinAgent` + `asiwin_diag.exe`)
Для стендов с активным VLink / TCP-агентом (`tools/asiwin_win_ctl.py` + `tools/win_agent/AsiWinAgent.c` + `tools/winpe_diag/asiwin_diag.exe`):
- **Правило удалённого выполнения:** всегда загружайте `.ps1` скрипт и выполняйте его через `powershell -NoProfile -ExecutionPolicy Bypass -File ...` (не передавайте inline-пайпы `|` и не запускайте параллельные сессии `asiwin_win_ctl.py` на порт `9253`).
- `asiwin_diag.exe --json` / `--gpu-wddm` возвращает структурированный отчёт по всем устройствам, WDDM/GPU, аудио и памяти.

### 5.2 Неразрушающая out-of-band инспекция RAM по USB-C (`m2_win_inspect.py`)
Скрипт [bringup/m2_win_inspect.py](../bringup/m2_win_inspect.py) (строго read-only, запрещает `m1n1.setup`/`m1n1.hw.pmu`) читает регистры EL2/EL1 (`ELR_EL2`, `ESR_EL2`, `FAR_EL2`, `SPSR_EL2`, `SP_EL1`), дизассемблирует окрестность `ELR_EL2`, ищет коды BugCheck в стеке и снимает аппаратный скриншот экрана (`--hw30` или `--no-fb`):

```bash
# Мгновенный дамп регистров и BugCheck-анализ без чтения framebuffer
.venv/bin/python bringup/m2_win_inspect.py --no-fb

# Аппаратный 30-битный скриншот экрана + дамп регистров
.venv/bin/python bringup/m2_win_inspect.py \
  --hw30 --fb-addr 0xbe18b0000 --fb-out "$W11_DEV/runs/m2_hw30_live.png"
```

### 5.3 Ключевые диагностические маркеры ядра в гостевой RAM
Для поиска структур ядра без WinDbg используется 12-инструкционный read-only ARM64-сканер (~`0.05 с` на `4 GiB` RAM):
- **`AppleAns` — `g_ans_diag[16]` (сигнатура `"ANSD"` = `0x414E5344`):** определена в [appleans_storport.c](../drivers/apple-ans/win/appleans_storport.c). Здоровые маркеры: `[2]==0` (`StorPortInitialize`), `[7]==0` (`FindAdapter`), `[12]==0` (`Initialize`), `[13]==0xDE71CE55` (`ANS_NVME_BOOT_STATUS_OK`), `[15]>0` (число LBA).
- **`AppleInput` — `ASI_DEVICE_CONTEXT` (pool tag `'pIsA'`):** определена в [apple_input_kmdf.h](../drivers/apple-input/win/apple_input_kmdf.h). Поля `KeyboardRunning`, `MouseRunning`, `DcPacketsRx`, `LastKbdVhfStatus==0`.
- **PnP-дерево Windows — `_DEVICE_NODE` (pool tag `'Dnod'` = `0x646F6E44`):** `InstancePath`, `ServiceName`, `State` (`0x308` = `DeviceNodeStarted`), `Problem` (`0` = OK) и `ProblemStatus`.
- **Кольцевой буфер `kbdclass` (`KEYBOARD_INPUT_DATA`):** позволяет отделить ошибки HID-драйвера от UI-фокуса по реальным PS/2 Set-1 `MakeCode`.
