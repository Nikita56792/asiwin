# AsiWin Installer (`AsiWin Installer.app`)

Нативный macOS-установщик (Apple Silicon `arm64`, macOS 14 Sonoma / 15 Sequoia / 26 Tahoe / 27+) для подготовки диска, развёртывания загрузчика и автоматической установки **Windows 11 Pro ARM64 (AsiWin)** на **Apple M4 (`T8132`, с подготовленными профилями `T6040`/`T6041`) и Apple M2 (`T8112`)**.

---

## 1. Архитектура и цели SwiftPM (`Package.swift`)

Проект собран на Swift Package Manager (`Package.swift`, нулевые сторонние зависимости) и включает 3 продукта + автономное приложение 1TR RecoveryOS:

- **`AsiWinInstallerCore`** (библиотека ядра, валидации и генераторов):
  - `HardwareInspector.swift` — автоопределение SoC (`t8112`, `t8132`, `t6040`, `t6041`), модели Mac (`Mac14,x` / `Mac16,x`), бюджета гостевой ОЗУ, разрешения дисплея, числа динамиков и Wi-Fi-чипа;
  - `ImageInspector.swift` — валидация образов Windows 11 ARM64 (`.iso`, `.vhdx`, `.qcow2`) с встроенным нативным конвертером `asiwin-qcow2-raw` (без зависимостей от Homebrew, только системный `libz`);
  - `SafetyPolicy.swift` и `InstallPipeline.swift` — пошаговый пайплайн с режимами **Dry-Run** (по умолчанию) и **Live** + жёсткая защита системных разделов macOS/APFS;
  - `BootConfigGenerator.swift` — генерация `boot.cfg`, A/B-метаданных `boot_slots.json` и инициализация 4096-байтного заголовка `ASIVAULT` v1 (`IEEE CRC32` + обнулённые ping-pong эпохи) для `ASIWIN_EL2_VAULT`;
  - `Phase2DeployGenerator.swift`, `SpecializeXmlPatcher.swift`, `WindowsAccountValidator.swift` — генерация `Unattend.xml`, `SetupComplete.cmd`, `AsiWinHealthSvc.ps1`, 5-записного BCD и безопасная обработка паролей (`RedactedSecret`, намеренно не реализует `Codable` и никогда не попадает в JSON/трассы);
  - `StubOSManager.swift` и `MachOBootObject.swift` — подготовка APFS Stub OS (2.5 GiB на macOS 14–15 или 6.0 GiB AEA1-стаб + Mach-O CTXR на macOS 26/27+);
  - `StagingReclaimManager.swift` — LaunchDaemon для безопасного возврата временного раздела `ASIWIN_TMP` в macOS APFS строго после прохождения `AsiWinHealthSvc.ps1`;
  - `VendorFirmwareExtractor.swift` — локальное read-only извлечение vendor-прошивок (Wi-Fi/BT, MTP, ISP, ALS) с текущей копии macOS пользователя;
  - `TraceLogger.swift` / `DevTelemetryBridge.swift` — структурированная трассировка (**Dev Trace**) и модульные тесты `AsiWinInstallerCoreTests` (`swift test`).
- **`AsiWinInstallerApp`** (`AsiWinInstaller` — клиент **SwiftUI** + **AppKit**): упаковывается в автономный бандл `AsiWin Installer.app`.
- **`AsiWinUsbSetupApp`** (`AsiWinUsbSetup` — компаньон `AsiWin USB Setup.app`): прямой Mac-to-Mac USB-C мастер подготовки.
- **`installer/RecoveryApp/` (`AsiWin Recovery.app`)**: автономное 100% нативное **AppKit**-приложение (без SwiftUI/Combine/CryptoKit, `arm64-apple-macos13.0`), автоматически запускаемое внутри Paired 1TR RecoveryOS.

---

## 2. Пошаговый 6-шаговый мастер (Profile A/B + Unattended Windows Account)

Мастер объединяет простоту потока BalenaEtcher, визуальный язык Windows 11 Fluent и нативную эргономику macOS Installer:

1. **Шаг 1 — «Приветствие» (`WelcomeStepView`):** автоопределение Mac (`Mac14,x` / `Mac16,x`), версии macOS, бюджета гостевой ОЗУ, инвентаризация `boot.bin`, всех 10 подписанных WDK-драйверов, Borealis WDDM/Vulkan и прошивок; баннер безопасного возврата оставшегося `ASIWIN_TMP` (если обнаружен).
2. **Шаг 2 — «Образ Windows» (`ImageStepView`):** выбор официального образа Windows 11 ARM64 (`.iso` / `.vhdx` / `.qcow2`) с проверкой архитектуры и целостности.
3. **Шаг 3 — «Место на диске» (`DiskPartitionBarView`):** интерактивная схема разметки GPT с жёстким резервом **≥ 25 GiB** для `Macintosh HD` и автоматическим расчётом разделов:
   - `WIN11` (≥ 40 GiB NTFS, целевой раздел Windows 11 ARM64);
   - `WINESP` (512 MiB FAT32, UEFI + A/B слоты загрузки);
   - **`ASIWIN_EL2_VAULT` (64 MiB raw `%noformat%`)** — изолированное EL2-хранилище fTPM 2.0 / Auth NVRAM;
   - `ASIWIN_TMP` (временный раздел стейджинга, автоматически возвращаемый в macOS после успешного первого входа);
   - `AsiWin` Stub OS (2.5 GiB на macOS 14–15 или 6.0 GiB AEA1-стаб на macOS 26/27+).
4. **Шаг 4 — «Профиль и аккаунт» (`ConfigureWindowsStepView`):** предварительный выбор режима работы и учётной записи **до** начала установки (нулевые ошибки ручного OOBE):
   - **Профиль A — `gaming_wx` («Игры и максимальный FPS · Thin-EL2 W^X»):** `explicit_win_flags = 0x0000000793cf13bf` (Wave 11 Direct ICC + Thin-EL2 `W^X` + Auth NVRAM + ANS2 LBA-firewall + DART DMA lockdown + RAMOOPS Blackbox), BCD `hypervisorlaunchtype=off`, `vsmlaunchtype=off` — 100% нативный игровой FPS с полной изоляцией macOS и BitLocker/Secure Boot.
   - **Профиль B — `security_nv2` («Безопасность и разработка · Apple M4 FEAT_NV2»):** `explicit_win_flags = 0x00000007f3cf13bf` (Профиль A + `NV2_NESTED` + `NV2_VBS`), BCD `hypervisorlaunchtype=auto`, безопасное управление `vsmlaunchtype` (`auto` только при WHQL-подписанных драйверах, `off` на test-signed сборках во избежание `0x7B` на `AppleAns.sys`) + гарантированная резервная запись BCD `{asiwin-thin-el2}` с `hypervisorlaunchtype=off`.
   - **Мастер учётной записи Windows (Unattended):** имя локального пользователя (`WindowsAccountValidator`), опциональный пароль (хранится в `RedactedSecret` только в оперативной памяти для UTF-16LE Base64 кодирования в локальный `Unattend.xml`, никогда не сериализуется в логи и JSON), имя компьютера, язык интерфейса, раскладки клавиатуры (`InputLocale` KLID) и политика BitLocker TPM через `ASIWIN_EL2_VAULT`.
5. **Шаг 5 — «Подтверждение» (`ConfirmStepView`):** сводка параметров, режим **Dry-Run** или явное подтверждение **Live Mode** (`LiveConfirmSheet`).
6. **Шаг 6 — «Установка» (`ProgressStepperView`):** прогресс создания разделов, инициализации `ASIWIN_EL2_VAULT`, стейджинга образов/драйверов/прошивок и понятная инструкция входа в Paired 1TR.

---

## 3. Провижининг 64 MiB `ASIWIN_EL2_VAULT`

Для поддержки персистентного fTPM 2.0 (Windows Hello PIN / BitLocker), Authenticated UEFI NVRAM (`HVC 0xC6000040`), метаданных A/B-слотов и ключей Ed25519 установщик выделяет отдельный сырой GPT-раздел:

- **Имя и размер:** `ASIWIN_EL2_VAULT`, ровно **64 MiB** (`67,108,864` байт), raw `%noformat%` (Windows не монтирует его как файловую систему; в Wave 12 EL2 ANS2 LBA-firewall полностью скрывает и защищает его от гостевого доступа).
- **GPT Type GUID:** `A51E1200-BA07-4F7D-8C2A-E127A0170001` (синхронизировано с `specs/platform_abi.json`).
- **Инициализация:** `BootConfigGenerator.swift` формирует канонический 4096-байтный заголовок `ASIVAULT` v1 с контрольной суммой IEEE CRC32 и обнулёнными ping-pong эпохами; `SafetyPolicy` и `StagingReclaimManager` жёстко запрещают его удаление или перезапись при возврате `ASIWIN_TMP`.

---

## 4. macOS 26 / 27+ AEA1 Stub Builder и `AsiWin Recovery.app`

Начиная с **macOS 26 (Tahoe) / 27+**, пустые (hollow) APFS-стабы заблокированы и вызывают панику `'bsd_init: rootvp not authenticated'`. Установщик автоматически распознаёт macOS 26+ (`StubOSManager.isHollowStubBlocked`) и использует безопасный конвейер:

1. **6.0 GiB AEA1 APFS Stub OS (`tools/boot_entry/macos26_stub_builder.py`):**
   - Использует pure-stdlib HTTP-Range `RemoteZipFile` для потоковой загрузки только ~1.2–2.2 GB компонентов стаба из официального CDN IPSW Apple (вместо полного 19–25 GB IPSW; никакие бинарники Apple в репозитории не хранятся).
   - Выполняет расшифровку AEA1 через RFC 9180 HPKE-v1 (`CryptoKit` / `cryptography`) + `/usr/bin/aea decrypt`, верифицирует `arm64eBaseSystem.dmg`, настраивает `Data`/`System`/`Preboot`/`Recovery`, `usr/standalone/bootcaches.plist`, `AdminUserRecoveryInfo.plist`, кастомную иконку Windows 11 (`APFSIOC_VOL_BOOTABLE`) и размещает **`AsiWin Recovery.app`** + `AsiWinRecovery/install-config.json` + `stage1.macho` + `.IAPhysicalMedia`.
2. **`AsiWin Recovery.app` (`installer/RecoveryApp/`):**
   - Автозапускается в Paired 1TR без ручного ввода команд в Терминале.
   - Линкуется строго с `AppKit`, `Foundation` и `libSystem` (`CommonCrypto` `CC_SHA256`, `openpty`) — ноль запрещённых в RecoveryOS фреймворков (`SwiftUI`/`Combine`/`CryptoKit`).
   - Проходит fail-closed ворота безопасности (проверка 1TR + `root`, совпадение `VolumeUUID`/`APFSVolumeGroupID`, запрет `protectedMacOSGroupUUID`/`Macintosh HD`, проверка Paired 1TR `bputil -d`, проверка SHA-256 Stage-1), затем выполняет `bputil -nc` + `kmutil configure-boot` (`macho` CTXR-режим для M4 или `--raw` для M1–M3) и отключает `.IAPhysicalMedia`.
   - Сборка `RecoveryApp` отдельно: `./installer/RecoveryApp/build_recovery_app.sh [output.app]`.

---

## 5. Пост-установочная верификация `AsiWinHealthSvc.ps1` и безопасный Reclaim

После unattended-установки Windows 11 (`Phase2DeployGenerator.swift` → `SetupComplete.cmd`) запускается сервис верификации **`AsiWinHealthSvc.ps1`**:

- Проверяет загрузку всех установленных драйверов Apple Silicon (включая опциональный `AppleAgxWddm` и Borealis Vulkan/D3D UMDs), валидность BCD-профиля (и наличие `{asiwin-thin-el2}` для Профиля B) и состояние `ASIWIN_EL2_VAULT`.
- При 100% прохождении проверок подтверждает активный A/B слот загрузки (`HVC 0xC6000042` — снимает 120-секундный watchdog отката) и записывает маркер `ASIWIN_INSTALL_COMPLETE.json`.
- При следующем входе в macOS системный LaunchDaemon (`StagingReclaimManager`) удаляет временный `ASIWIN_TMP` и возвращает его место в macOS APFS **только** при наличии подтверждённого маркера `AsiWinHealthSvc.ps1` и после проверки GUID (никогда не затрагивает `Macintosh HD`, `WINESP`, `ASIWIN_EL2_VAULT`, `WIN11`, `AsiWin` и `Recovery`). При сбое health-чека `ASIWIN_TMP` сохраняется для диагностики, а A/B-слот остаётся неподтверждённым.

---

## 6. Консоль трассировки (`⌘⌥D`) и защитные механизмы

- **Dev Trace Console (`⌘⌥D`):** хронология событий `AsiWinInstallerCore`, команды, аргументы, коды возврата, preflight-проверки и экспорт в `.json` + `.log` (пароль из `RedactedSecret` в трассы не попадает).
- **Dry-Run по умолчанию:** симуляция всех этапов в памяти (включая валидацию `ASIWIN_DEPLOY.json v3`, `boot.cfg`, `boot_slots.json`, `ASIVAULT CRC32`, `AsiWinHealthSvc.ps1` и `RecoveryApp`-метаданных) с нулевой записью на SSD.
- **Live Mode:** требует явного переключения и подтверждения в `LiveConfirmSheet`; системные контейнеры macOS (`Macintosh HD`, `Preboot`, `Recovery`, `VM`, `ISC`) и `ASIWIN_EL2_VAULT` защищены проверками ядра.

---

## 7. Сборка `.app` и `.dmg` (10 WDK-драйверов + WDDM/Mesa бандлинг)

Сборка полностью воспроизводима через `installer/scripts/build_dmg.sh`:

```bash
./installer/scripts/build_dmg.sh [опции]
```

### Поддерживаемые флаги `build_dmg.sh`

- `--soc <universal|t8112|t8132|t6040|t6041>` — целевой SoC-хинт (по умолчанию `universal`; записывается в `AsiWinMeta.json` с `supportedSoCs: ["t8112", "t8132", "t6040", "t6041"]`).
- `--wdk-signed <dir>` — каталог со всеми **10 подписанными ARM64 WDK-драйверами** (`AppleAgx`, `AppleAne` + `AppleAneEp.dll`, `AppleAns`, `AppleAudio`, `AppleBt`, `AppleCamera`, `AppleInput`, `AppleMedia` + `AppleMediaMft.dll`, `ApplePower`, `AppleWlanBt`) + `AsiWinTestCert.cer` + `wdk_build_manifest.json`.
- `--wddm-dir <dir>` — опциональный каталог Borealis **`AppleAgxWddm`** (встраивает `.sys`, `.inf`, `.cat`, `asahi_d3dkmt_icd*.json` и подписанные Mesa companion DLL в `Contents/Resources/AppleAgxWddm/`).
- `--borealis-umd-dir <dir>` — опциональный каталог **8 Borealis Mesa UMD DLL** (`AuroraD3D11.dll`, `AuroraD3D11_arm64.dll`, `AuroraD3D11_ec.dll`, `AuroraD3D12.dll`, `AuroraD3D12_arm64.dll`, `AuroraD3D12_ec.dll`, `vulkan_asahi.dll`, `vulkan_asahi_ec.dll` + ICD JSON, а также legacy M2 `AuroraD3D11Triton.dll`/`dxvk_*.dll`) в `Contents/Resources/borealis-umd/`.
- `--allow-missing-drivers` — разрешить сборку `.dmg` без встраивания `wdk-signed/` (для CI/UI-тестов).
- `--skip-tests` — пропустить `swift test` перед релизной сборкой.
- `--no-volume-copy` — не копировать итоговый `.dmg` на внешний dev-том `$W11_DEV/dist/`.

### Структура собираемого бандла `installer/dist/AsiWin Installer.app`

```text
installer/dist/AsiWin Installer.app/
└── Contents/
    ├── Info.plist
    ├── PkgInfo
    ├── MacOS/
    │   └── AsiWinInstaller
    └── Resources/
        ├── AppIcon.icns
        ├── AsiWinMeta.json
        ├── helpers/
        │   ├── asiwin-qcow2-raw            # нативный arm64 конвертер (только системный libz)
        │   ├── m2_extract_and_stage.py     # read-only экстрактор прошивок
        │   ├── harden_windows_update.ps1   # AsiWinBootGuard с поддержкой -BootProfile
        │   └── pack_boot_bin.py            # упаковщик ASIBOOT0
        ├── wdk-signed/                     # 10 подписанных WDK-драйверов + cert + manifest + asiwin_diag.exe
        ├── AppleAgxWddm/                   # (опц.) Borealis WDDM 3D драйвер + ICD
        └── borealis-umd/                   # (опц.) 8 Borealis Mesa UMD DLL (D3D11/D3D12/Vulkan 1.4)
```

Дополнительно `build_dmg.sh` собирает и подписывает компаньон `installer/dist/AsiWin USB Setup.app`, проверяет `codesign --verify --deep --strict`, упаковывает сжатый `UDZO`-образ `installer/dist/AsiWin-Installer-Dev-arm64.dmg` и проверяет его через `hdiutil verify` (опционально копируя в `$W11_DEV/dist/` с проверкой SHA-256).

---

## 8. Запуск на целевом Mac (M4 / M2)

1. Скопируйте `installer/dist/AsiWin-Installer-Dev-arm64.dmg` на целевой Mac (или возьмите из `$W11_DEV/dist/`).
2. Проверьте целостность (опционально): `shasum -a 256 AsiWin-Installer-Dev-arm64.dmg && hdiutil verify AsiWin-Installer-Dev-arm64.dmg`.
3. Откройте `.dmg` и перетащите **`AsiWin Installer.app`** в **`Applications`**.
4. Для локальной Dev-сборки с ad-hoc подписью снимите карантин Gatekeeper при первом запуске:
   ```bash
   xattr -dr com.apple.quarantine "/Applications/AsiWin Installer.app"
   ```
5. Для отчётов об ошибках откройте **`⌘⌥D`** (`Dev Trace Console`) и экспортируйте `.json` и `.log` трассировки (секреты паролей исключены из экспорта на уровне типов).
