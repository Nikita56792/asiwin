# Руководство по сборке, установке и Dual-Boot (`INSTALL_AND_DUALBOOT_GUIDE`)

Пошаговое руководство для пользователей и разработчиков по установке и эксплуатации нативной **Windows 11 Pro ARM64** рядом с macOS на **Apple M4 (`T8132`)** и **Apple M2 (`T8112`)** (плюс профили сборки для `M4 Pro T6040` и `M4 Max T6041`) по состоянию на `HEAD f107c09` (Wave 11–13).

---

## 1. Предварительные требования и чеклист безопасности

### Поддерживаемые целевые машины (живая верификация)
- **Apple M4 (`T8132`, напр. MacBook Air 15" `Mac16,13` / `J715`, 10 ядер `6E+4P`):** основной live-verified стенд Wave 11–13 (3D GPU `AppleAgxWddm` + 8 Mesa UMD, NPU MCDM, 12MP ISP17, Quiet `RELEASE` UEFI `~14.5 с`, Profile A `gaming_wx` и Profile B `security_nv2` `FEAT_NV2`).
- **Apple M2 (`T8112`, MacBook Air 13" `Mac14,2` / `J413`, 8 ядер `4E+4P`):** live-verified постоянная установка на внутренний 4Kn NVMe SSD (`15.2 GiB` RAM, Profile A `gaming_wx`).
- **macOS хост:** macOS 13–15 или **macOS 26 (Tahoe) / 27** (с поддержкой нативного 6.0 GB AEA1 Stub OS).

### Обязательный чеклист перед установкой на внутренний SSD
- [ ] Создан полный **бэкап Time Machine** (или клон на внешний диск) и выборочно проверена его читаемость.
- [ ] Записан **FileVault Recovery Key** и пароль администратора macOS.
- [ ] На внутреннем накопителе свободно не менее **70–90 ГБ** (Windows 11 `≥ 45–50 ГБ` + временный `ASIWIN_TMP` `8–10 ГБ` + `AsiWin` APFS Stub `6.0 ГБ` + резерв macOS `≥ 25 ГБ`).
- [ ] Заряженный второй Mac + USB-C кабель готовы к экстренному DFU **Revive** (никогда не **Restore**!).
- [ ] Все **23 проверки** `python3 tools/verify_specs.py` и сьюты `hypervisor/el2_security/*` зелёные.

---

## 2. Рекомендуемый путь: 6-шаговый мастер `AsiWin Installer` (SwiftUI)

Нативный macOS-установщик ([installer/README.md](../installer/README.md)) автоматизирует всю разметку, извлечение локальных прошивок, создание `ASIWIN_EL2_VAULT`, подготовку 6.0 GB macOS 26/27 AEA Stub OS, `AsiWin Recovery.app` и полностью автоматическую установку Windows 11 без ручных ошибок OOBE / `SpBcd` / локализации.

### 2.1 Сборка и запуск установщика
```bash
# Собрать нативное приложение и DMG
./installer/scripts/build_dmg.sh

# Прогнать юнит-тесты ядра установщика (AsiWinInstallerCoreTests)
swift test --package-path installer
```
Запустите **`AsiWin Installer.app`** (из `installer/dist/`). Для инспекции всех команд и симуляции без единой записи на диск выберите режим **Dry-Run** и откройте консоль **Dev Trace (`⌘⌥D`)**.

### 2.2 Шесть шагов мастера (`WizardStep`)

| Шаг | Название | Что делает мастер |
|---:|---|---|
| **1** | **Приветствие** (`welcome`) | Автоопределяет модель Mac (`Mac16,13` / `Mac14,2` и др.), SoC (`T8132` / `T8112`), версию macOS (15 / 26 / 27), схему разделов APFS и свободное место; гарантирует неприкосновенность `Macintosh HD`, ISC, Recovery и `m1n1-dev`. |
| **2** | **Образ Windows** (`image`) | Принимает официальный ISO/WIM/ESD Windows 11 ARM64 (`24H2`/`25H2`/`26300+`), проверяет индексы редакций и подготавливает динамический **`SpecializeXmlPatcher`** (точечно вырезает конфликтующие узлы `spbcd.dll` для любого билда ISO). |
| **3** | **Место на диске** (`disk`) | Безопасно сжимает контейнер `Macintosh HD` онлайн (оставляя минимум 25 ГБ запаса) и планирует чистую GPT-схему: временный `ASIWIN_TMP` (ExFAT 8–10 ГБ сразу после `disk0s2` для бесшовного возврата места), `WINESP` (FAT32 EFI), `WIN11` (NTFS 4Kn), **`ASIWIN_EL2_VAULT` (64 MiB)** и **`AsiWin` APFS Stub OS (6.0 ГБ на macOS 26/27)**. |
| **4** | **Профиль и аккаунт** (`configure`) | **Выбор ДО установки:**<br/>• **Profile A — Gaming / Performance (`gaming_wx`, `0x0000000793cf13bf`):** рекомендуется — 100% нативный игровой FPS, Thin-EL2 `W^X`, ANS2 LBA-firewall, DART lockdown, fTPM Vault, Secure Boot, `hypervisorlaunchtype=off`.<br/>• **Profile B — Security + Dev (`security_nv2`, `0x00000007f3cf13bf`):** для Apple M4 (`FEAT_NV2`) — нативные Hyper-V, WSL2 и (после WHQL) VBS/HVCI + обязательная резервная запись BCD `{asiwin-thin-el2}`.<br/>• **Учётная запись Windows (Unattended Setup):** имя пользователя, отображаемое имя, имя ПК, локаль/раскладки клавиатуры и опциональный пароль (валидируется `WindowsAccountValidator` и **никогда** не попадает в JSON, логи или Dev Trace). |
| **5** | **Подтверждение** (`confirm`) | Показывает сводку разделов, выбранного профиля (`boot.cfg`), политики BitLocker (`PreventDeviceEncryption=1` при отсутствии Vault) и переключатель **Dry-Run / Live**. |
| **6** | **Установка** (`installing`) | Извлекает локальные `vendorfw` read-only с текущего Mac, записывает `ASIWIN_EL2_VAULT`, формирует 6.0 GB macOS 26/27 AEA Stub OS с **`AsiWin Recovery.app`**, генерирует `Unattend.xml`, `SetupComplete.cmd`, `AsiWinHealthSvc.ps1`, 5-записной BCD и ставит macOS `LaunchDaemon` для отложенного возврата `ASIWIN_TMP`. |

---

## 3. Защита macOS, `ASIWIN_EL2_VAULT`, macOS 26/27 AEA Stub и `AsiWinHealthSvc`

### 3.1 Аппаратная защита macOS APFS: EL2 `ANS2` LBA-Firewall + Compacted Virtual GPT
Даже при полных правах `SYSTEM` или компрометации гостевой Windows 11, активный флаг **`HV_WIN_FLAG_ANS_LBA_FIREWALL` (`BIT(32)`)** в обоих профилях (`gaming_wx` и `security_nv2`) гарантирует 100% изоляцию macOS:
- EL2 перехватывает 3 критические 16 KiB страницы ANS2 MMIO и выполняет NVMe-команды через EL2-приватные shadow-очереди/DSM (исключён TOCTOU).
- Любые операции `READ`/`WRITE`/`COMPARE`/`WRITE_ZEROES`/`DSM TRIM` к разделам **macOS APFS (`Macintosh HD`)**, `Apple_APFS_ISC`, `Apple_APFS_Recovery` и **`ASIWIN_EL2_VAULT`**, а также опасные Admin-команды (`FORMAT_NVM`, `SANITIZE`, `FW_COMMIT`, `NS_MGMT`) отклоняются с `NVMe ACCESS_DENIED`.
- **Compacted Virtual GPT:** Windows 11 видит виртуальную таблицу GPT, в которой разделы macOS и Vault полностью вырезаны, а разрешённые разделы Windows (`WINESP`, `WIN11`, `WIN_GAMES`) компактно уложены в слоты `0..N-1` с валидными CRC-32.
- Дополнительно **`HV_WIN_FLAG_DMA_DART_LOCKDOWN` (`BIT(33)`)** переводит USB и PCIe с `BYPASS_DART` на 16 KiB IOMMU-трансляцию строго в гостевую RAM.

### 3.2 Защищённое хранилище `ASIWIN_EL2_VAULT` (64 MiB)
- Выделенный GPT-раздел размером **64 MiB** с каноническим Type GUID **`A51E1200-BA07-4F7D-8C2A-E127A0170001`** (магия заголовка `ASIVAULT`), полностью скрытый от Windows через ANS2 LBA-firewall.
- Хранит зашифрованные (`ChaCha20-Poly1305 AEAD` + `HKDF-SHA256` от аппаратных `ECID`/`die-id`/`board-id`/`serial-number`, A/B ping-pong против сбоя питания) данные:
  - персистентное состояние **CRB fTPM 2.0** (`0x0F4000000`, ключи Windows Hello PIN и BitLocker),
  - аутентифицированный UEFI NVRAM (**`ASINV02`**, `HVC 0xC6000040`),
  - состояние слотов **A/B rollback** и метаданные Ed25519.
- **Безопасный дефолт BitLocker:** если `ASIWIN_EL2_VAULT` не обнаружен/не верифицирован, `harden_windows_update.ps1` и OOBE принудительно выставляют `PreventDeviceEncryption = 1`, чтобы Windows 11 24H2+ никогда не зашифровала `C:` на летучем RAM-fTPM.

### 3.3 macOS 26/27 AEA Stub OS и `AsiWin Recovery.app` (1TR без Terminal)
Начиная с macOS 26 (Tahoe) / 27, «пустые» 2.5 ГБ APFS-заглушки зависают на `bsd_init: rootvp not authenticated`. Проект решает это двумя компонентами:
1. **`tools/boot_entry/macos26_stub_builder.py` (6.0 GB APFS Stub OS):**
   - Использует официальный каталог Apple CDN IPSW (`26.6.2` / `27.2.1` или `--ipsw-url`), скачивая по **HTTP-Range** только нужные `~1.2–2.2 ГБ` вместо полного 20+ ГБ IPSW (нулевые бинарники Apple в git).
   - Нативно расшифровывает **Apple AEA1** (`HPKE-v1 P-256` + `/usr/bin/aea decrypt`), проверяет UDIF `koly` трейлер `arm64eBaseSystem.dmg`, патчит `bootcaches.plist`, наполняет `Preboot/<vgid>/restore/` и `Recovery/<vgid>/`, устанавливает иконку Windows 11 и ставит **`AsiWin Recovery.app`** в `.IAPhysicalMedia`.
2. **`AsiWin Recovery.app` ([installer/RecoveryApp/README.md](../installer/RecoveryApp/README.md)):**
   - 100% оригинальное AppKit-приложение (строго **без SwiftUI/Combine/CryptoKit**, совместимо с paired One True RecoveryOS **1TR**), автозапускаемое при входе в 1TR для тома Windows 11.
   - Проходит 5 fail-closed проверок (подтверждение 1TR + root, сверка `VolumeUUID`/`APFSVolumeGroupID`, запрет касания `Macintosh HD`, проверка paired 1TR через `bputil -d -v`, сверка SHA-256 Stage 1 через `CC_SHA256`), выполняет `bputil -nc` (Permissive + disabled CTRR) и `kmutil configure-boot` (`macho` со sparse-расширением `__TEXT_EXEC` на M4 или `--raw` на M1–M3), отключает `.IAPhysicalMedia` и перезагружает Mac в Phase 2 WinPE.

### 3.4 Post-OOBE валидация `AsiWinHealthSvc` (`AsiWinHealthSvc.ps1`) и возврат `ASIWIN_TMP`
После завершения автоматического Phase 2 WinPE и OOBE (вход под созданным пользователем Windows) запускается **`AsiWinHealthSvc.ps1`**:
1. Проверяет состояние критических драйверов (`AppleAns`, `ApplePower`, `AppleAgxWddm`/`AppleAgx`, `AppleInput`, `AppleAudio`, `AppleWlanBt`, `AppleBt`), дедупликацию Vulkan ICD, параметры BCD и доступность `ASIWIN_EL2_VAULT`.
2. При 100% успешной проверке отправляет гипервызов **`HVC 0xC6000042` (`HV_WIN_HVC_BOOT_HEALTH` / `BOOT_HEALTHY`)** — подтверждает активный A/B слот и снимает 120-секундный boot watchdog.
3. Записывает маркер завершения **`ASIWIN_INSTALL_COMPLETE.json`** (и `C:\AsiWin\health_report.json`). Только при наличии этого верифицированного маркера macOS `LaunchDaemon` при следующей загрузке в macOS безопасно удалит временный раздел `ASIWIN_TMP` и вернёт его место контейнеру `Macintosh HD`. Если проверка не прошла, `ASIWIN_TMP` остаётся нетронутым, а A/B слот не подтверждается.

---

## 4. Переключение профилей после установки (`asiwin_profile_switch.ps1`)

После установки можно в любой момент посмотреть текущий статус или переключиться между Profile A (`gaming_wx`) и Profile B (`security_nv2`) из PowerShell от имени Администратора ([tools/wdk_build/asiwin_profile_switch.ps1](../tools/wdk_build/asiwin_profile_switch.ps1)):

```powershell
# Посмотреть активный профиль, boot.cfg, BCD, BootGuard и статус BitLocker
powershell.exe -ExecutionPolicy Bypass -File .\asiwin_profile_switch.ps1 -Status

# Предпросмотр переключения в Profile B (M4 FEAT_NV2: Hyper-V / WSL2) без изменений
powershell.exe -ExecutionPolicy Bypass -File .\asiwin_profile_switch.ps1 -TargetProfile SecurityDevNV2 -DryRun

# Переключиться в Profile B (на test-signed драйверах vsmlaunchtype автоматически остаётся off для защиты от 0x7B!)
powershell.exe -ExecutionPolicy Bypass -File .\asiwin_profile_switch.ps1 -TargetProfile SecurityDevNV2

# Вернуться в Profile A (максимальный FPS в играх, Thin-EL2 W^X)
powershell.exe -ExecutionPolicy Bypass -File .\asiwin_profile_switch.ps1 -TargetProfile GamingThinEL2
```
Скрипт атомарно обновляет `WINESP:\EFI\ASIWIN\boot.cfg`, настраивает BCD и `AsiWinBootGuard`, гарантирует наличие резервной записи `{asiwin-thin-el2}` и при активном BitLocker с PCR 0/4 приостанавливает протекторы на 1 перезагрузку (`-RebootCount 1`), чтобы смена `win_flags` не вызывала экран восстановления BitLocker.

---

## 5. Сборка всех компонентов из исходников (для разработчиков)

```bash
source tools/env.sh

# 1. Динамический ACPI для всех профилей SoC + iasl roundtrip
make -C acpi emit test

# 2. Нативная сборка EDK2 UEFI (Quiet RELEASE ~14.5 с, или DEBUG + --secure-boot 4 MiB FD)
./firmware/build_uefi.sh --soc t8132 --hvc --quiet RELEASE
./firmware/build_uefi.sh --soc t8132 --hvc --secure-boot DEBUG
./firmware/build_uefi.sh --soc t8112 --hvc --quiet RELEASE
./firmware/build_uefi.sh --soc t6040 --hvc --secure-boot DEBUG
./firmware/build_uefi.sh --soc t6041 --hvc --secure-boot DEBUG

# 3. Упаковка и проверка автономного ASIBOOT0 (с Ed25519 подписью ASISIG00 при необходимости)
.venv/bin/python hypervisor/pack_boot_bin.py \
  --m1n1 "$W11_DEV/m1n1/m1n1-m4-wt-dcp/build/m1n1.bin" \
  --uefi "$W11_DEV/edk2/out/ASI_WIN_EFI-t8132-hvc.fd" \
  --soc t8132 \
  --output "$W11_DEV/images/asiwin-t8132-boot.bin"
.venv/bin/python hypervisor/pack_boot_bin.py --verify "$W11_DEV/images/asiwin-t8132-boot.bin"

# 4. Сборка и подпись 10 in-repo WDK-драйверов (Parallels ARM64 WDK VM)
.venv/bin/python tools/wdk_build/build_wdk_parallels.py --check
.venv/bin/python tools/wdk_build/build_wdk_parallels.py --build --start-vm

# 5. Read-only извлечение локальных прошивок Apple с собственного Mac
python3 tools/wdk_build/extract_macos_firmware.py --help
```

*(Для ручного tethered RAM-only bring-up на M2 Air через USB-C Порт 0 см. `bringup/m2_live_l2.py` и [bringup/HARDWARE_SAFETY_RUNBOOK.md](../bringup/HARDWARE_SAFETY_RUNBOOK.md).)*

---

## 6. Восстановление и безопасный откат к macOS

1. **Выбор ОС при загрузке:** удерживайте кнопку питания при включении Mac → **Startup Options**: выберите **Macintosh HD** (macOS) или **Windows 11** (`AsiWin` stub). Для возврата macOS по умолчанию удерживайте **Option** на `Macintosh HD` → **Always Use**.
2. **Если Windows не загрузилась в Profile B (`security_nv2`):** в загрузочном меню Windows выберите автоматическую резервную запись **`{asiwin-thin-el2}`** (`hypervisorlaunchtype=off`) или дождитесь срабатывания **3-strike A/B автоотката** (`Slot B → Slot A`).
3. **После RAM-only tethered сессии:** зажмите кнопку питания на **10 секунд** до выключения (или выполните `m2_live_l2.py cold-reboot`) — загрузится штатная macOS.
4. **Полное удаление Windows 11 и возврат места macOS:** в macOS Disk Utility (View → Show All Devices) или через `diskutil` удалите разделы `WINESP`, `WIN11`, `ASIWIN_EL2_VAULT`, `AsiWin` (stub) и (если остался) `ASIWIN_TMP`, после чего расширьте контейнер `Macintosh HD` обратно без потери данных.
5. **Экстренное DFU-восстановление (только при сбое stub-загрузчика):** подключите Mac кабелем USB-C (Порт 0) ко второму Mac, введите в DFU и выберите **Revive** («Оживить») в Finder / Apple Configurator — **100% сохранение данных и macOS**. **НИКОГДА не выбирайте Restore («Восстановить»)!**
