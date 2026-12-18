# `specs/` — Машиночитаемые спецификации и контракты (SSOT)

Каталог `specs/` является **единым источником правды (Single Source of Truth, SSOT)** для High-Assurance Software Engineering (HASE) и Specification-Driven Development (SDD) в проекте **AsiWin — Native Windows 11 ARM64 on Apple Silicon (M1 / M2 / M4 / M4 Pro / M4 Max)**.

Подробная методология, правила безопасности ядра (адаптация NASA JPL Power of 10 / DO-178C / seL4), FMEA, инъекция отказов и мультиагентный процесс описаны в [HIGH_ASSURANCE_SDD_SYSTEM.md](../docs/HIGH_ASSURANCE_SDD_SYSTEM.md).

---

## Содержимое каталога

| Файл | Назначение |
|---|---|
| [platform_abi.json](./platform_abi.json) | **SSOT кросс-слойного Platform ABI (`schema_version = 1`):** реестр SMCCC64/32 HVC (`0xC6000000..0xC6000043` + `0x86000010`, включая исключительное закрепление `0xC6000039` за Camera ISP и `0xC6000040` за Authenticated UEFI NVRAM), 64-битные флаги `hv_win_init()` (замороженные Wave 11 биты `0..27` и Wave 12/13 биты `28..34`), 4 именованных профиля загрузки (`wave11`, `wave11_direct_icc`, `wave12_gaming_wx`, `wave13_security_nv2`), бинарный контракт `ASIBOOT0` + расширений `MTPFW000`/`BGRTBMP0`/`ASISIG00` (только младшие 16 бит флагов), метаданные 64 MiB раздела `ASIWIN_EL2_VAULT` (`A51E1200-BA07-4F7D-8C2A-E127A0170001`, magic `ASIVAULT`), фиксированные EL2 MMIO-окна (`TPM0` `0x0F4000000`, `SENR` `0x0F4008000` + регистры `+0x68`/`+0x6C`/`+0x70`, `CPPC` `0x0F4009000`, `VUART0` `0x0F400C000`), платформенные SPI `714..717` и резервирование `VMID 0` строго за AGX UAT TLBI. |
| [hardware_contracts.json](./hardware_contracts.json) | **SSOT аппаратных, драйверных и сборочных контрактов:** политика INF для **10 канонических kernel-драйверов** (`AppleAns`, `AppleInput`, `AppleAgx`, `AppleAudio`, `ApplePower`, `AppleWlanBt`, `AppleBt`, `AppleCamera`, `AppleMedia` + `AppleMediaMft.dll`, `AppleAne` + `AppleAneEp.dll`) и опционального внешнего `AppleAgxWddm` (`.inf`, `_HID`/`_CID`, `StartType`, `PnpLockdown=1`, `NTarm64.10.0...22000`/`26100`, DCH `dirid 13`), **4 пользовательских компонента** (`AppleAgxVkIcd`, `AppleMediaMft`, опциональные `BorealisVulkanIcd` и `BorealisD3DUmds`), сквозной ABI `AppleAgx` ↔ `AppleAgxVkIcd`, инварианты безопасности и самовосстановления (`ANS0` + `WEL2_ANS_RESET_ID`, `Audio Q31`, `PEP0 0x440F8`, `AGX TDR`, `AsiWinBootGuard`, `m1n1 skip_mask`, запрет `m1n1.setup`), zero-FPU / banned C calls в ядре, **7 SoC-профилей ACPI** (`t6041-16c`, `t6041-14c`, `t8132-10c`, `t8112-8c`, `t6021-12c`, `t8103-8c`, `qemu-m4max`), **13 профилей плат Apple Silicon** (`Mac14,2`–`Mac16,13`), синхронизация `AsiWinDrivers.sln` (12 проектов) и `wdk_build_manifest.json`, защита `source/` и базовых образов. |
| [unified_el2_sensor_aop_acpi.md](./unified_el2_sensor_aop_acpi.md) | Спецификация `SPEC-EL2-002`: единая страница EL2 Sensor/Control MMIO (`0xF4008000`, без коллизии с `TPM0`), мост AOP RTKit/EPIC v2 (`"aop-audio"`, `"als"`, `"las"`), коллекция VHF HID Sensors (`ALS 0x41` + `Hinge 0xE4`), ACPI `TZ00`/`LID0`/`GED0`/`PM_MOBILE`, расширения `AUD0` (`admac-aop-audio`) и `CAM0` (`dart-isp`), а также EL2-сброс `AppleAns` (`WEL2_ANS_RESET_ID`). |
| [TEMPLATE_FEATURE_SPEC.md](./TEMPLATE_FEATURE_SPEC.md) | Универсальный шаблон Spec-First спецификации для любой новой фичи, драйвера или подсистемы гипервизора: Design by Contract (Pre/Post/Invariants), таблица IRQL/DMA/MMIO/IRQ, ABI wire-контракт, FMEA + матрица самовосстановления и ворота верификации. |

---

## Кодогенерация Platform ABI (`tools/gen_platform_abi.py`)

Генератор [gen_platform_abi.py](../tools/gen_platform_abi.py) (чистый Python 3 stdlib) читает [platform_abi.json](./platform_abi.json), валидирует математические и security-инварианты (отсутствие коллизий HVC/битов, точность битовых масок профилей, low-16-only флаги `ASIBOOT0`, непересечение MMIO/SPI, отсутствие FPU/heap/запрещённых C-вызовов) и поддерживает строгую синхронизацию **4 автогенерируемых артефактов**:

1. `firmware/AsiWinPkg/Include/AsiWinPlatformAbiGen.h` — константы для UEFI / EDK2 (`UINT64` / `ULL` + `STATIC_ASSERT`).
2. `drivers/common/asiwin_platform_abi_gen.h` — константы для WDK / ARM64 Kernel C11 и host-тестов (`C_ASSERT` / `_Static_assert`).
3. `hypervisor/el2_security/include/hv_win_abi_gen.h` — freestanding C11-заголовок для EL2-модулей `m1n1` (`_Static_assert`).
4. `hypervisor/asiwin_platform_abi_gen.py` — stdlib-модуль констант для Python-утилит (`pack_boot_bin.py`, `verify_specs.py` и др.).

```bash
# Сгенерировать все 4 файла из specs/platform_abi.json
python3 tools/gen_platform_abi.py --generate

# Проверить нулевой дрейф (exit 0 = 4/4 синхронизированы, также вызывается в Check 20)
python3 tools/gen_platform_abi.py --check
```

---

## Автоматический верификатор контрактов (`tools/verify_specs.py` — 23 проверки)

Верификатор [verify_specs.py](../tools/verify_specs.py) написан на чистом Python 3 stdlib (нулевые внешние зависимости), читает [hardware_contracts.json](./hardware_contracts.json) и [platform_abi.json](./platform_abi.json) и выполняет **23 сквозные проверки контрактов** за `< 2` секунды:

| # | `check_id` | Проверяемый контракт |
|---|---|---|
| `01` | `spec_schema_integrity` | Валидность схемы `hardware_contracts.json` и наличие шаблонов/документации `specs/` |
| `02` | `inf_dch_and_decoration` | INF-контракты всех 10 канонических драйверов (+ опционального `AppleAgxWddm`): DCH `dirid 13`, `PnpLockdown=1`, декорация `NTarm64.10.0...22000`/`26100`, `.NT` DDInstall, `StartType`, ожидаемые `_HID`/`_CID` и `SourceDisksFiles` |
| `03` | `agx_kmd_icd_abi` | Единый wire-ABI `AppleAgx` ↔ `AppleAgxVkIcd`: 32-байтный заголовок, magic `0x58474153`, 11 опкодов, 15 `_Static_assert`-структур, запрет `userptr`/сырых указателей |
| `04` | `vk_icd_manifest_and_exports` | Манифесты Vulkan ICD JSON (`AppleAgxVkIcd`, опц. `BorealisVulkanIcd`), экспорты COM MFT `AppleMediaMft.def` и состав бандла Borealis UMD |
| `05` | `kernel_zero_fpu_and_safe_c` | Статический скан всех kernel `.c`-файлов по 10 драйверам: ноль токенов `float`/`double` и ноль небезопасных C-вызовов (`gets`/`strcpy`/`strcat`/`sprintf`/`vsprintf`) |
| `06` | `apple_ans_pa_align_and_diag` | `AppleAns`: 16 KiB PA-выравнивание очередей (`ANS_QUEUE_ALIGN - 1`), 64-битный DMA, `PNPBus`, EL2-сброс `WEL2_ANS_RESET_ID` и телеметрия `g_ans_diag` |
| `07` | `apple_audio_q31_protection` | `AppleAudio`: фиксированная точка Q31 brickwall-лимитер, защита хода мембраны/перегрева/DC и fail-closed `emergency_muted` для `SN012776` |
| `08` | `apple_power_pep_440f8_guard` | `ApplePower`: обязательный флаг `skip_misc_440f8=true` (защита от SError на M4) и проверка границ MMIO-апертуры `0x440F8` |
| `09` | `apple_agx_tdr_self_healing` | `AppleAgx`: контекстно-изолированное TDR-восстановление и лимит шторма `AGX_FW_MAX_CONSECUTIVE_TDR` / `AGX_TDR_FATAL_ADAPTER_REMOVED` |
| `10` | `windows_update_boot_guard` | `tools/wdk_build/harden_windows_update.ps1`: защита `AsiWinBootGuard`, параметры DeviceGuard/VBS/HVCI, `hypervisorlaunchtype`, `vsmlaunchtype` и обход `MoSetup` |
| `11` | `m1n1_xhci_port0_protection` | EL2 `hv_win_xhci.c` (живое дерево или `patches/m1n1/asiwin-el2-hypervisor.patch`): fail-closed защита порта отладки `skip_mask=1u` + динамический учёт `uartproxy_iodev` |
| `12` | `bringup_pmu_zero_write_guard` | AST-проверка 7 live bring-up скриптов (`bringup/*.py`): строгий запрет импорта `m1n1.setup` и `m1n1.hw.pmu` + наличие runtime-блокировки `sys.modules` |
| `13` | `acpi_soc_mmio_irq_and_inf_match` | 7 SoC-профилей ACPI: нулевое пересечение MMIO/IRQ, корректное размещение `SENR` на `0xF4008000` (отдельно от `TPM0`) и `GED0` SPI `716`, кросс-валидация `_HID`/`_CID` с INF |
| `14` | `sln_and_vcxproj_sync` | Синхронизация `tools/wdk_build/AsiWinDrivers.sln` со всеми 12 `.vcxproj`-проектами (`Release\|ARM64`: 10 kernel-драйверов + `AppleAgxVkIcd` + `AppleMediaMft`) |
| `15` | `wdk_manifest_and_protected_paths` | Синхронизация подписанного `wdk_build_manifest.json` (`DriverVer` и SHA-256 INF/UMD), сохранность read-only `source/` и защищённых базовых образов |
| `16` | `acpi_el2_irq_msi_parity` | Паритет платформенных SPI между ACPI и EL2 `hv_win_msi.h` (`AGX0=714`, `CAM0=715`) и отсутствие попадания любых IRQ устройств в окно MSI по всем 7 профилям |
| `17` | `s0ix_and_port0_tether_invariants` | Инварианты S0ix и защиты Port 0: мягкий `hv_win_xhci_suspend_soft()` в PSCI, opt-in EL2-флаги, закрытие `ATC0` флагом `--enable-atc0-unsafe`, вызов `AsiVhfStopAll` только в `ReleaseHardware` (не в `D0Exit`) |
| `18` | `smbios_spb_and_ftpm_hello_contracts` | Проброс `/serial-number` в `guest.dts` (`m2_live_l2.py`), 5 команд Windows Hello в EL2 `hv_win_tpm.c` и fail-closed SPB I2C (`RESOURCE_HUB_CREATE_PATH_FROM_ID` + `emergency_muted`) в `AppleAudio` |
| `19` | `hvc_registry_collision_and_parity` | Реестр HVC (`0xC6000000..0xC6000043` + `0x86000010`) по `firmware/`, `drivers/`, `hypervisor/el2_security/` и патчу `m1n1`: ноль коллизий, эксклюзивность `0xC6000039` (`CAM_CTRL`) и `0xC6000040` (`NVRAM`) |
| `20` | `platform_abi_codegen_sync` | Проверка `gen_platform_abi.py --check`: все 4 сгенерированных ABI-файла (UEFI / WDK / EL2 / Python) байт-в-байт соответствуют `platform_abi.json` и чисты от FPU/heap/запрещённых вызовов |
| `21` | `uefi_tpm2_and_secure_boot_wiring` | Паритет `AsiWinPkg.dsc` ↔ `AsiWinPkg.fdf` (включая `EnrollFromDefaultKeysApp.inf`), ранний запуск `AsiWinTpm2ConfigDxe` в `APRIORI DXE`, `PcdMaxAuthVariableSize >= 0x10000`, `ASI_NVVARS_RUNTIME_HVC_ID == 0xC6000040ULL` |
| `22` | `wave12_security_and_ab_contracts` | 6 модулей Wave 12 в `hypervisor/el2_security/` (`ans_firewall`, `vault`, `dma_wx`, `ftpm_bitlocker`, `nvram_auth`, `blackbox_ab`: ноль FPU/banned/malloc), сохранение Wave 11 флагов и low-16 `ASISIG00` в `pack_boot_bin.py`, изоляция битов `28..34` |
| `23` | `wave13_nv2_coexistence_invariants` | Модуль Wave 13 `nv2_nested` (ноль FPU/banned/malloc, строгое резервирование `VMID 0` за AGX UAT TLBI, 16 KiB/4 KiB sub-page `W^X`) и поддержка `-BootProfile` в `harden_windows_update.ps1` с безопасным профилем по умолчанию (Thin-EL2 / Gaming) |

### Быстрый запуск (Tier 0 Gate)

```bash
# Человекочитаемый отчёт (exit 0 = 23/23 PASS, exit 1 = нарушение контракта)
python3 tools/verify_specs.py

# Машиночитаемый JSON для CI / оркестратора
python3 tools/verify_specs.py --json

# Строгий режим: проверить внешние артефакты $W11_DEV и не допускать дрейф INF относительно WDK-манифеста
python3 tools/verify_specs.py --require-external --strict-manifest

# Явный путь к патчу m1n1 или альтернативному WDK-манифесту (например, m4-stage)
python3 tools/verify_specs.py --m1n1-patch patches/m1n1/asiwin-el2-hypervisor.patch --wdk-manifest "$W11_DEV/m4-stage/wdk-signed/wdk_build_manifest.json"
```

---

## Жизненный цикл изменения (Spec-First Rule)

1. **Сначала спецификация:** для новой фичи создайте `specs/<feature_name>.md` из [TEMPLATE_FEATURE_SPEC.md](./TEMPLATE_FEATURE_SPEC.md); при изменении HVC, флагов загрузки, профилей, `ASIBOOT0`, `ASIWIN_EL2_VAULT` или фиксированных MMIO/SPI обновите [platform_abi.json](./platform_abi.json) и выполните `python3 tools/gen_platform_abi.py --generate`; при добавлении драйвера, `_HID`, опкода ABI или инварианта безопасности обновите [hardware_contracts.json](./hardware_contracts.json).
2. **Затем реализация:** каждый разработчик/агент работает строго в своей зоне непересекающегося владения (Disjoint Ownership Matrix).
3. **Машинный гейт (Tier 0):** запустите `python3 tools/verify_specs.py` — **23/23 PASS** перед переходом к `tools/check_stack.py` и сборке WDK.
4. **Консолидация WDK:** после пересборки `.inf`/`.sys`/`.dll` в локальной среде сборки WDK ARM64 (`<local-wdk-vm>`) обновите `wdk_build_manifest.json` и повторно подтвердите `python3 tools/verify_specs.py --strict-manifest` (синхронизация `DriverVer` и SHA-256).
