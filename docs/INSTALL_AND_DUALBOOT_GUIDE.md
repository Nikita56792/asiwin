# Руководство по сборке, установке и Dual-Boot (`INSTALL_AND_DUALBOOT_GUIDE`)

Пошаговое руководство для пользователей и разработчиков: от полной пересборки всех слоёв стека и безопасного RAM-only тестирования до постоянной установки Windows 11 ARM64 на отдельный раздел `WIN11` (45–50 ГБ) рядом с macOS.

---

## 1. Предварительные требования и чеклист безопасности

### Необходимое окружение
- **Хост-машина разработки:** Mac на Apple Silicon (в проекте — MacBook Pro 16" M4 Max `Mac16,5`), подключённый внешний Samsung SSD с APFS sparsebundle `/Volumes/w11-dev` (`250 GiB`).
- **Целевая машина (живой стенд):** MacBook Air 13" M2 (`Mac14,2` / `T8112`) с установленным изолированным APFS stub-томом `m1n1` (основной macOS-том остаётся в `Full Security`).
- **Кабель:** качественный USB-C data-кабель, подключённый в **Порт 0** (ближайший к MagSafe — DFU/Debug порт). Внешние флешки/SSD/клавиатуры подключаются в **Порт 1**.
- **Инструменты на хосте:** активируются одной командой:
  ```bash
  source tools/env.sh
  ```
- **Windows-среда для подписи WDK:** Parallels VM `Windows 11` с установленным Visual Studio 2022 Build Tools (`MSVC 14.44` ARM64) и **WDK `10.0.28000.1`**.

### Обязательный чеклист перед любыми операциями с внутренним SSD
- [ ] Создан полный **бэкап Time Machine** (или клон на отдельный внешний диск) и выборочно проверена его читаемость.
- [ ] Записан **FileVault Recovery Key** и пароль администратора macOS.
- [ ] Заряженный второй Mac + USB-C кабель готовы к DFU **Revive** (не Restore!).
- [ ] Все 27 автоматических проверок `tools/check_stack.py` зелёные (`27/27 PASS`).

---

## 2. Пересборка всех компонентов из исходников

### 2.1 EL2-гипервизор (`unified-m1n1-win`) и `ASIBOOT0`
```bash
source tools/env.sh

# 1. Хост unit-тесты EL2 (12/12 наборов, 8 678 проверок)
make -C hypervisor/tests test

# 2. Сборка m1n1.macho (для USB-C chainload) и m1n1.bin (для автономного ASIBOOT0)
make -C /Volumes/w11-dev/m1n1/unified-m1n1-win -j"$(sysctl -n hw.ncpu)"
```
Результат: `/Volumes/w11-dev/m1n1/unified-m1n1-win/build/m1n1.macho` и `build/m1n1.bin`.

### 2.2 Динамический ACPI (`asi-acpigen`) и прошивка EDK2 (`AsiWinPkg`)
```bash
# 1. Генерация и проверка всех 7 профилей SoC (1 086 C-проверок + iasl -d)
make -C acpi emit test

# 2. При изменении profiles.c / dsdt_gen.c синхронизировать DSDT и asi_acpi в AsiWinPkg:
cp acpi/build/out/t8112-8c/DSDT.asl \
   firmware/AsiWinPkg/AcpiTables/DsdtT8112.asl
cp acpi/build/out/t6041-16c/DSDT.asl \
   firmware/AsiWinPkg/AcpiTables/DsdtT6041.asl

# 3. Нативная сборка EDK2 под M2 (T8112) и M4 Max (T6041) (~4.5 с на профиль)
firmware/build_uefi.sh --soc t8112 --hvc DEBUG
firmware/build_uefi.sh --soc t6041 --hvc DEBUG
firmware/build_uefi.sh --soc qemu-virt --pl011 DEBUG
```
Выходные прошивки (`3.00 MiB` каждая):
- `/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd`
- `/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t6041-hvc.fd`
- `/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-qemu_virt-pl011.fd`

Упаковка и верификация автономного `ASIBOOT0` образа:
```bash
.venv/bin/python hypervisor/pack_boot_bin.py \
  --m1n1 /Volumes/w11-dev/m1n1/unified-m1n1-win/build/m1n1.bin \
  --uefi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd \
  --soc t8112 \
  --output /Volumes/w11-dev/images/asiwin-t8112-boot.bin

.venv/bin/python hypervisor/pack_boot_bin.py \
  --verify /Volumes/w11-dev/images/asiwin-t8112-boot.bin
```

### 2.3 Сборка и подпись всех 6 драйверов ARM64 (Parallels WDK Workflow)
```bash
# Проверка готовности Parallels VM (read-only)
.venv/bin/python \
  tools/wdk_build/build_wdk_parallels.py --check

# Полная автоматическая сборка Release ARM64 (/W4 /WX) + Inf2Cat + SignTool (SHA-256)
.venv/bin/python \
  tools/wdk_build/build_wdk_parallels.py --build --start-vm
```
Скрипт запускает [SignAndStage.ps1](../tools/wdk_build/SignAndStage.ps1) внутри Parallels VM, собирает `AsiWinDrivers.sln`, генерирует `.cat` через `inf2cat.exe`, подписывает `.sys` и `.cat` сертификатом `CN=AsiWin Test Signing CA` (`3EADEBC035F16E8FA4E607551471BE11A963B545`) и сохраняет пакеты + `AsiWinTestCert.cer` + `wdk_build_manifest.json` в `/Volumes/w11-dev/drivers-build/wdk-signed/`.

### 2.4 Подготовка подписанного RAM-образа `winram-l4-signed.img`
```bash
# 1. Безопасный APFS CoW-клон эталонного winram.img (исходник не изменяется!)
.venv/bin/python tools/prepare_l4_media.py \
  --clone-from /Volumes/w11-dev/images/winram.img \
  --out /Volumes/w11-dev/images/winram-l4-signed.img

# 2. Интеграция драйверов, AsiWinTestCert.cer, BCD (testsigning/nointegritychecks/bootlog/sos)
#    и MsHidKmdf.inf (для VHF в WinPE) выполняется через stage_l4_drivers.ps1 в Parallels VM.
# 3. Контроль BCD на хосте (read-only):
.venv/bin/python tools/prepare_l4_media.py \
  --inspect /Volumes/w11-dev/images/winram-l4-signed.img
```

---

## 3. Безопасное создание раздела `WIN11` (45–50 ГБ) в macOS Disk Utility

> [!WARNING]
> **Критично:** Не создавайте APFS-том («Add APFS Volume») — Windows не умеет устанавливаться внутрь APFS-контейнера! Необходимо **уменьшить APFS-контейнер** и добавить отдельный физический GPT-раздел (`ExFAT` или `MS-DOS FAT`) — macOS Disk Utility делает это онлайн и без потери данных на системном APFS-томе.

1. Загрузите M2 Air в штатную macOS и убедитесь, что на диске свободно не менее **70–80 ГБ**.
2. Откройте **Disk Utility** («Дисковая утилита») -> меню **View** -> **Show All Devices** («Показать все устройства»).
3. Выберите **корневой физический накопитель `APPLE SSD ...`** (или контейнер `Container disk3`, но **не** отдельный том `Macintosh HD` / `Data`).
4. Нажмите **Partition** («Разбить на разделы») -> в предупреждении выберите **Partition** (не «Add Volume»).
5. Нажмите **`+`** на круговой диаграмме:
   - **Name:** `WIN11`
   - **Format:** `ExFAT` (временный формат — в Windows Setup он будет отформатирован в NTFS, при этом метка `WIN11` позволит безошибочно узнать нужный раздел в `diskpart`).
   - **Size:** `45 GB`–`50 GB` (минимум 40 ГБ для комфортной работы Windows 11 Pro ARM64 + pagefile + обновлений).
6. Нажмите **Apply** («Применить») и дождитесь завершения без прерывания питания.
7. Проверьте таблицу разделов в терминале macOS:
   ```bash
   diskutil list internal
   ```
   Убедитесь, что все разделы macOS (`Apple_APFS_ISC`, `Apple_APFS` Macintosh HD, `Apple_APFS_Recovery`, stub-контейнер `m1n1`) на месте, а в конце диска появился новый `Microsoft Basic Data WIN11` размером `~45–50 GB`.

---

## 4. Живое RAM-only тестирование по USB-C (`m2_live_l2.py`)

Перед постоянной установкой проверьте весь стек на M2 Air **без единой записи на SSD**:

```bash
# Шаг 1: Загрузите M2 Air в stub-том m1n1 (удерживайте кнопку питания -> выберите stub OS).
# Подключите USB-C кабель (Порт 0 M2 -> хост M4 Max) и проверьте /dev/cu.usbmodem<M2_SERIAL>1.

# Шаг 2: Chainload актуального unified-m1n1-win в RAM M2
.venv/bin/python bringup/m2_live_l2.py chainload

# Шаг 3: Запуск Windows 11 Setup в RAM с полным аппаратным handoff (flags=0xF)
#   bit 0 (1): PCIe + dart-apcie0
#   bit 1 (2): USB-C Port 1 xHCI (Port 0 tether защищён)
#   bit 2 (4): ANS2 NVMe (SARTv3 + RTKit v12)
#   bit 3 (8): DockChannel MTP + SMC + tpmtfw-j413.bin (0xc16)
.venv/bin/python bringup/m2_live_l2.py boot-uefi \
  --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd \
  --winram /Volumes/w11-dev/images/winram-l4-signed.img \
  --flags 0xF --timeout 60 --label l4-verify
```

**Что проверить в WinPE Setup до установки:**
- На экране Retina отображается Windows Setup в точных цветах с водяным знаком `Test Mode`.
- Двигается курсор от встроенного трекпада M2.
- Нажатие **`Shift+F10`** на встроенной клавиатуре M2 открывает командную строку `cmd.exe`.
- В `cmd.exe` команда `diskpart -> list disk -> select disk 0 -> list partition` показывает внутренний Apple NVMe SSD и созданный раздел `WIN11` (~45–50 ГБ).

Для быстрой итерации без повторной передачи 701 MiB по USB-C:
```bash
.venv/bin/python bringup/m2_live_l2.py exit-guest
# ... (повторный boot-uefi с --reuse-winram переиспользует winram.img уже в RAM M2!)
```

> [!NOTE]
> **Сбор прошивок M2 и opt-in флаги EL2 для Gates `G4–G5`:**
> - **1-командный read-only сборщик прошивок M2 (Wi-Fi/BT/ISP):** запустите `python3 bringup/m2_extract_and_stage.py --out /tmp/asiwin-m2-firmware-stage` (или `--dry-run`) на M2 Air в macOS — скрипт не модифицирует системные тома и готовит готовый пакет `brcm/` + `AppleFirmware/` + `Install-M2Firmware.ps1`.
> - **Базовый запуск (G1)** использует строго `--flags 0xF` (PCIe + xHCI Port 1 + ANS2 + MTP).
> - **Новые opt-in флаги Stage-2 MMIO (по одному на Gates `G4–G5`):** `0x80` (`HV_WIN_FLAG_POWER`: `PEP0`/`SMC0`/`UCM0`), `0x100` (`HV_WIN_FLAG_AUDIO`: `AUD0`), `0x200` (`HV_WIN_FLAG_CAMERA`: `CAM0`), `0x400` (`HV_WIN_FLAG_EXT_DP`: внешний DP 1.4 **только на Порте 1 `ATC1`**, Порт 0 жёстко защищён в EL2 и ACPI).
> - Все контракты безопасности и паритет IRQ (`AGX0=714`, `CAM0=715`) проверяются до загрузки через `python3 tools/verify_specs.py` (`18/18 PASS`).

---

## 5. Постоянная установка Windows 11 ARM64 на раздел `WIN11`

Подготовьте внешний USB-C накопитель (подключается в **Порт 1** M2 Air) со следующими файлами:
- `sources\install.wim` (из `Windows11_Client_arm64_en-us_26300_9457.iso`),
- папка `wdk-signed\` (все 6 подписанных драйверов + `AsiWinTestCert.cer`),
- папка `AppleFirmware\` (содержимое `/Volumes/w11-dev/images/firmware-pack/`).

### Шаг 1 — Подготовка разделов (`Shift+F10` -> `diskpart`)

> [!CAUTION]
> **Дважды сверяйте номер и размер раздела!** Никогда не выполняйте `clean` на `disk 0` и не трогайте разделы `Apple_APFS` / `EFI` macOS!

```cmd
diskpart
list disk
select disk 0
list partition
list volume
```
Найдите **ТОЛЬКО** созданный ранее раздел с меткой **`WIN11`** и размером **`45–50 GB`** (допустим, это `Partition N`). Выделим внутри него маленький отдельный `WINESP` (260 МБ FAT32 для Windows Boot Manager, чтобы не трогать системный Apple EFI) и основной NTFS-раздел `WIN11`:
```cmd
select partition <N_WIN11>
delete partition override
create partition efi size=260
format quick fs=fat32 label="WINESP"
assign letter=S
create partition primary
format quick fs=ntfs label="WIN11"
assign letter=W
list volume
exit
```
Проверьте в `list volume`, что `S:` = `260 MB FAT32 (WINESP)`, `W:` = `~45–50 GB NTFS (WIN11)`, а USB-накопитель в Порте 1 смонтирован, например, как `U:`.

### Шаг 2 — Развёртывание образа Windows 11 ARM64 (`dism /Apply-Image`)
Узнайте индекс нужной редакции (например, Windows 11 Pro):
```cmd
dism /Get-WimInfo /WimFile:U:\sources\install.wim
```
Разверните образ на `W:\`:
```cmd
dism /Apply-Image /ImageFile:U:\sources\install.wim /Index:6 /ApplyDir:W:\
```
*(Альтернативно можно пройти графический установщик Windows Setup, выбрав **строго** раздел `WIN11` и не удаляя никаких других разделов.)*

### Шаг 3 — Офлайн-интеграция 6 подписанных драйверов, сертификата и прошивок
```cmd
REM 1. Установить все 6 WDK-подписанных драйверов (без /ForceUnsigned!)
dism /Image:W:\ /Add-Driver /Driver:U:\wdk-signed /Recurse

REM 2. Скопировать firmware-pack (Wi-Fi/BT/MTP)
xcopy /E /I /Y U:\AppleFirmware W:\Windows\System32\drivers\AppleFirmware

REM 3. Импортировать сертификат AsiWinTestCert.cer в офлайн-реестр ROOT и TrustedPublisher
reg load HKLM\OFF_SOFT W:\Windows\System32\config\SOFTWARE
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$c = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2('U:\wdk-signed\AsiWinTestCert.cer');" ^
  "$b = $c.RawData; $tp = $c.Thumbprint;" ^
  "foreach ($s in @('ROOT','TrustedPublisher')) {" ^
  "  $k = \"HKLM:\OFF_SOFT\Microsoft\SystemCertificates\$s\Certificates\$tp\";" ^
  "  New-Item -Path $k -Force | Out-Null;" ^
  "  New-ItemProperty -Path $k -Name Blob -Value ([byte[]](0x20,0,0,0,1,0,0,0,0x14,0,0,0) + [byte[]](for($i=0;$i-lt40;$i+=2){[Convert]::ToByte($tp.Substring($i,2),16)}) + [byte[]](0x20,0,0,0,1,0,0,0) + [BitConverter]::GetBytes([int]$b.Length) + $b) -PropertyType Binary -Force | Out-Null" ^
  "}"
reg unload HKLM\OFF_SOFT
```
*(Рекомендуется использовать готовый проверенный скрипт [stage_l4_drivers.ps1](../tools/wdk_build/stage_l4_drivers.ps1), который формирует корректный Certificate Store Blob автоматически.)*

### Шаг 4 — Загрузчик UEFI (`bcdboot`) и флаги `BCD`
```cmd
bcdboot W:\Windows /s S: /f UEFI

bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} testsigning on
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} nointegritychecks on
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} bootlog yes
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} sos on
```

### Шаг 5 — Офлайн-верификация перед первой загрузкой
```cmd
dism /Image:W:\ /Get-Drivers
bcdedit /store S:\EFI\Microsoft\Boot\BCD /enum all
dir S:\EFI\Microsoft\Boot\bootmgfw.efi
```
Убедитесь, что в списке драйверов присутствуют все 6 `oem*.inf` (`AppleAns`, `AppleInput`, `AppleAgx`, `AppleAudio`, `ApplePower`, `AppleWlanBt`), а в `BCD` включён `testsigning Yes`.

### Шаг 6 — Загрузка установленной Windows 11 и Dual-Boot (`ASIBOOT0`)
- **Тестовый запуск через USB-C tether (без RAM-диска — EDK2 загрузит `S:\EFI\Microsoft\Boot\bootmgfw.efi` прямо с NVMe):**
  ```bash
  .venv/bin/python bringup/m2_live_l2.py boot-uefi \
    --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd \
    --flags 0xF --timeout 60 --label nvme-boot
  ```
- **Автономный Dual-Boot без кабеля (L5):**
  1. Убедитесь в целостности `asiwin-t8112-boot.bin` (`pack_boot_bin.py --verify`).
  2. Установите `asiwin-t8112-boot.bin` в **отдельный APFS stub-контейнер** (по схеме Asahi stub OS, через `kmutil configure-boot` в macOS Recovery исключительно на stub-том).
  3. Для выбора ОС удерживайте кнопку питания при включении Mac -> **Startup Options**: выберите **Macintosh HD** (macOS) или **ASIWIN** (Windows 11 ARM64).

---

## 6. Восстановление и безопасный откат к macOS

1. **После RAM-only сессии (L1–L3):** зажмите кнопку питания на **10 секунд** до полного выключения и включите Mac обычным нажатием — RAM очищена, загрузится штатная macOS.
2. **При активном USB-C tether:** используйте чистую перезагрузку `m2_live_l2.py cold-reboot` (выполняет quiesce xHCI/MTP/ANS2 перед `P_REBOOT`).
3. **Переключение ОС по умолчанию обратно на macOS:** удерживайте кнопку питания -> выберите **Macintosh HD** -> удерживайте **Option** -> нажмите **Always Use**.
4. **Полное удаление раздела `WIN11` и возврат места macOS:** в macOS Disk Utility -> Partition -> выберите `WINESP` и `WIN11` -> нажмите **`-`** -> **Apply**. APFS-контейнер macOS расширится обратно без потери данных.
5. **Экстренное DFU-восстановление (только при сбое stub-загрузчика на L5):**
   - Подключите M2 Air кабелем USB-C (Порт 0) ко второму Mac, введите в DFU.
   - В Finder / Apple Configurator выберите **Revive** («Оживить») — переустанавливает iBoot/System Recovery **с 100% сохранением данных и macOS**.
   - **НИКОГДА не выбирайте Restore («Восстановить»)** — это сотрёт весь SSD!
