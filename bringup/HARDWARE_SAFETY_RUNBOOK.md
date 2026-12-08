# Инженерный протокол безопасного аппаратного запуска (Hardware Bring-Up Safety Runbook)

**Целевые платформы:**
- **MacBook Pro 16" M4 Max** (`Mac16,5` / `J616c` / `T6041`, 48 ГБ LPDDR5, `3456x2234`, 42-bit PA, DRAM @ `0x10000000000`, 16 ядер `4E+6P+6P`, AIC3, `SPTM_EMULATION`).
- **MacBook Pro 14"/16" M4 Pro** (`Mac16,7` / `J614s` / `T6040`, 24 ГБ LPDDR5, `3024x1964`, 42-bit PA, DRAM @ `0x10000000000`, 14 ядер `4E+5P+5P`, AIC3, `SPTM_EMULATION`).
- **MacBook Air 15" M4** (`Mac16,13` / `J715AP` / `T8132`, 16 ГБ RAM, `2880x1864`, 42-bit PA, DRAM @ `0x10000000000`, 10 ядер `6E+4P`, AIC3, `SPTM_EMULATION`).
- **MacBook Air 13" M2** (`Mac14,2` / `J413` / `T8112`, 16 ГБ RAM, `2560x1664`, 36-bit PA, DRAM @ `0x800000000`, 8 ядер `4E+4P`, AIC2) — **с личными файлами, которые должны остаться на 100% нетронутыми**.

---

## 1. Архитектура безопасности двух Mac (Zero-Data-Loss)

### Роль A (по умолчанию): M2 Air 13" как 100% Read-Only USB-C Debug Host
При отладке **M4 Max** компьютер **M2 Air** выступает исключительно как **отладочный хост по USB-C**:
- На M2 Air запускаются **только** `python3` + `bringup/asiwin_tether.py` и терминал захвата UART (`/dev/cu.usbmodem*`).
- **НОЛЬ** операций с разделами диска, `diskutil`, `bputil`, `kmutil`, `nvram` или системными настройками M2 Air.
- Личные файлы и macOS-том на M2 Air физически **не участвуют** ни в одной команде — риск потери данных на M2 Air равен **0%**.
- Подключение выполняется качественным кабелем USB-C с передачей данных в порт DFU/Debug (ближайший к разъёму MagSafe / задний левый порт на MacBook Pro/Air).

### Роль B (только после полного бэкапа!): M2 Air 13" как Target (целевая машина)
**СТОП-КРАН:** Запрещено переводить M2 Air в режим загрузки кастомного кода (`kmutil configure-boot` / `bputil` / `m1n1`) до выполнения **всех 5 обязательных условий**:
1. **Полный резервный бэкап Time Machine** (или зашифрованный клон на отдельный внешний SSD) всех личных данных M2 Air.
2. **Проверка читаемости бэкапа:** выборочно открыть и проверить критичные файлы на резервном диске.
3. **Записан FileVault Recovery Key** (и пароль Apple ID / локального администратора).
4. **Заряженный второй Mac (M4 Max)** с кабелем USB-C готов к DFU **Revive** (не Restore!).
5. **Первые тесты на M2 Air — строго RAM-only (уровни L1–L3):** загружается только `m1n1.macho` в оперативную память, без создания разделов Windows на внутреннем SSD.

### Жёсткие аппаратно-программные инварианты `asiwin_tether.py`
Инструмент `bringup/asiwin_tether.py` принудительно блокирует опасные действия на уровне кода:
- **RAM-only:** запрещает любые пути `/dev/*` (включая симлинки и блочные/символьные устройства) для артефактов, планов, трейлеров, логов и бандлов доказательств.
- **Запрет `m1n1.setup`:** никогда не импортирует `m1n1.setup` и `m1n1.hw.pmu` — при импорте `m1n1.setup` строка `PMU(u).reset_panic_counter()` выполняет запись по шине SPMI в PMU. Скрипт падает с `SafetyError`, если этот модуль попал в `sys.modules`.
- **Выравнивание 32 МиБ (Stage-2):** все блоки загрузки выровнены по `0x2000000` (32 МиБ) и проверяются на отсутствие пересечений друг с другом, с `VRAM` framebuffer, `PRAM`, `iBoot` low-RAM и MMIO-окнами `vGIC` (`0x5000000000+` на T6041 / `0xf00000000+` на T8112).
- **Неизменяемые SHA-256 бандлы:** каждая аппаратная сессия фиксируется в `/Volumes/w11-dev/runs/hw-probes/<UTC>-<label>/` с файлом `MANIFEST.json`.

---

## 2. Пошаговая лестница аппаратного запуска (L0 → L5)

Перед любыми командами всегда активируйте окружение:
```bash
source tools/env.sh
```

### L0 — Локальный шлюз QEMU (20/20) + Preflight + RAM-карта (без кабеля)
**Цель:** убедиться, что весь стек собран, хеши артефактов сходятся и карта памяти не имеет коллизий.
1. Прогнать локальный регрессионный шлюз (все проверки должны быть зелёными):
   ```bash
   python3 tools/check_stack.py
   ```
2. Проверить артефакты (`m1n1.macho`, `ASI_WIN_EFI-t6041-hvc.fd`, `ASI_WIN_EFI-t6040-hvc.fd`, `ASI_WIN_EFI-t8132-hvc.fd`, `ASI_WIN_EFI-t8112-hvc.fd`, `winram.img` + `.sha256`, `asiwin-t6041-boot.bin` + `ASIBOOT0`), `pyserial`/`construct` и порты:
   ```bash
   python3 bringup/asiwin_tether.py preflight
   ```
3. Сгенерировать и провалидировать детерминированные 32 МиБ-выровненные планы памяти:
   ```bash
   python3 bringup/asiwin_tether.py plan --soc t6041 --mode selftest
   python3 bringup/asiwin_tether.py plan --soc t6041 --mode winram
   python3 bringup/asiwin_tether.py plan --soc t8132 --mode selftest
   python3 bringup/asiwin_tether.py plan --soc t8112 --mode selftest
   ```
**Критерий перехода к L1:** `Preflight status: READY OFFLINE` (или `READY FOR LIVE TETHER`), `zero_region_overlaps_verified: true`.

---

### L1 — USB-C рукопожатие `m1n1` Proxy (RAM-only + проверка `SPTM_EMULATION`)
**Цель:** подтвердить связь по USB-C с `m1n1.macho` в оперативной памяти, без записи в PMU/NVRAM/SSD.
1. На целевом Mac (M4 Max): загрузить заранее установленный изолированный stub-контейнер с `m1n1.macho` (Permissive Security применяется **только** к этому отдельному stub-тому, основной macOS-том остаётся в Full Security).
2. На хосте (M2 Air): подключить кабель USB-C и убедиться, что появился порт `/dev/cu.usbmodem*`:
   ```bash
   python3 bringup/asiwin_tether.py preflight --soc t6041 --require-usb
   ```
3. Проверить план прокси-последовательности (dry-run, без отправки команд):
   ```bash
   python3 bringup/asiwin_tether.py tether --soc t6041 --mode selftest --serial-device /dev/cu.usbmodemXXXX1
   ```
4. Проверить в логе рукопожатия:
   - `chip_id == 0x6041` (`T6041`, 48 GiB DRAM @ `0x10000000000`),
   - активен режим **`SPTM_EMULATION`** (обязателен для M4 / H16, где SPTM контролирует страницы EL2),
   - `m1n1.setup` **не вызывается**, никаких SPMI-записей в PMU.
**Критерий перехода к L2:** стабильный ответ `m1n1` proxy и подтверждённый `SPTM_EMULATION`.

---

### L2 — Загрузка `ASI_WIN_EFI-t6041-hvc.fd` → `AppleVgicSelfTestDxe` 53/53 PASS на реальном 16-ядерном кремнии
**Цель:** доказать на реальных 16 ядрах (`4E+6P+6P`) корректность гипервизора `hv_win` (vGICv3 42-bit PA, PSCI, VMID 1, MSI/AIC3) и прошивки `AsiWinPkg`.
1. Загрузить в RAM (строго по 32 МиБ-карте из `plan --soc t6041 --mode selftest`) подготовленный FDT и `ASI_WIN_EFI-t6041-hvc.fd`, записывая весь UART-поток в файл `l2-t6041.log`.
2. Автоматически вынести вердикт и сохранить защищённый SHA-256 бандл:
   ```bash
   python3 bringup/asiwin_tether.py verdict \
     --log l2-t6041.log --soc t6041 --label l2-t6041-vgic
   ```
3. Проверить наличие ключевых маркеров в выводе `verdict`:
   - `HV WIN vGIC: 16 CPUs, 42-bit PA, GICD=0x5000000000, GICR=0x5100000000`
   - `HV WIN PSCI: chip 0x6041 -> 16 CPUs (4E + 12P) in 3 cluster(s)`
   - `HV WIN VMID: guest Stage-2 VMID=1 active`
   - `[ASIWIN-ACPI] Installed MADT, PPTT, GTDT, FADT, DSDT ... cpus=16 clusters=3`
   - `[ASIWIN-SMBIOS] Installed SMBIOS 3.0`
   - `[VGIC-SELFTEST] PASS (checks=53, gaps=0, cores=16, ...)`
**Критерий перехода к L3:** `verdict == PASS`, 0 ошибок, бандл прошёл `verify-bundle`.

---

### L3 — `winram.img` RAM-only загрузка → Windows 11 Setup на реальном кремнии (НОЛЬ записей на SSD!)
**Цель:** загрузить настоящий установщик Windows 11 ARM64 (`bootmgfw.efi` → `winload.efi` → WinPE Setup) полностью из оперативной памяти.
1. Сформировать план и проверить `WRAMDSK1` CRC-32 трейлер (4 КиБ в конце зарезервированного региона, записывается последним):
   ```bash
   python3 bringup/asiwin_tether.py plan --soc t6041 --mode winram
   ```
2. Загрузить в RAM `winram.img` (701 МиБ) + 4 КиБ трейлер `WRAMDSK1` по адресам из плана, прокинуть `/reserved-memory` (`compatible = "asi,ramdisk"`) в FDT и передать управление `ASI_WIN_EFI-t6041-hvc.fd`.
3. В UART-логе убедиться в прохождении цепочки:
   - `[ASIWIN-RAMDISK] Registered RAM disk @ ... (735051776 bytes): Success` (CRC-32 сошёлся в UEFI `CalculateCrc32`),
   - `Loading files...` (запуск `bootmgfw.efi` и чтение `sources/boot.wim` из RAM-диска),
   - появление экрана Windows 11 Setup на встроенном дисплее / framebuffer.
4. Зафиксировать доказательства:
   ```bash
   python3 bringup/asiwin_tether.py verdict \
     --log l3-t6041-winram.log --soc t6041 --label l3-t6041-winram
   ```
**Правило безопасности на L3:** в окне Windows Setup **НЕ форматировать и НЕ выбирать внутренний NVMe SSD**. Выключение по кнопке питания на 10 секунд мгновенно очищает RAM и возвращает Mac в исходное состояние.

---

### L4 — Установка Windows 11 на внешний USB SSD (внутренний macOS APFS нетронут!)
**Цель:** полноценная установка Windows 11 ARM64 с сохранением состояния, при 100% изоляции внутреннего накопителя Mac.
1. Использовать **выделенный внешний USB-C NVMe / SSD** (или отдельный чистый раздел на `/Volumes/Samsung SSD`, предварительно проверив, что на нём нет незабэкапленных данных и `w11-dev.sparsebundle` сохранён!).
2. Загрузить WinPE через L3 (`winram.img`) с активным `hv_win_xhci` (USB-контроллер передан гостю).
3. В Windows Setup / `diskpart`:
   - Выполнить `list disk` и **дважды сверить размер и шину (USB)** целевого внешнего диска.
   - Устанавливать Windows **строго на внешний USB SSD**. Внутренний Apple ANS2 NVMe с APFS macOS вообще не трогается.
4. После перезагрузки запускать установленную Windows с внешнего USB SSD через RAM-only `m1n1` + `ASI_WIN_EFI-t6041-hvc.fd`.

---

### L5 — Автономный Dual-Boot `ASIBOOT0` (`asiwin-t6041-boot.bin`)
**⚠️ ПЕРЕХОДИТЬ ТОЛЬКО ПОСЛЕ УСПЕШНЫХ L0–L4, ПРОВЕРЕННОГО TIME MACHINE БЭКАПА И ГОТОВОГО DFU-ХОСТА!**
1. Проверить целостность упакованного образа `ASIBOOT0` (CRC-32 + SHA-256 заголовка, `m1n1.bin` и XZ-сжатого `UEFI .fd`):
   ```bash
   python3 hypervisor/pack_boot_bin.py \
     --verify /Volumes/w11-dev/images/asiwin-t6041-boot.bin
   ```
2. Устанавливать `asiwin-t6041-boot.bin` **исключительно** в отдельный выделенный APFS stub-том (по схеме Asahi stub OS), никогда не перезаписывая системный том macOS.
3. После установки проверить выбор обеих ОС (macOS и ASIWIN) через Startup Options (удержание кнопки питания при включении).

---

## 3. Экстренный откат и восстановление (Emergency Recovery)

- **На уровнях L1–L3 (RAM-only):** зажмите кнопку питания на **10 секунд** до полного выключения, затем включите Mac обычным нажатием — вся оперативная память очищена, загрузится штатная macOS без единого изменения на диске.
- **Проверка целостности сохранённого лога/бандла:**
  ```bash
  python3 bringup/asiwin_tether.py verify-bundle \
    --dir /Volumes/w11-dev/runs/hw-probes/<bundle-dir>
  ```
- **DFU-восстановление (только если на L5 возникла проблема с загрузчиком stub-тома):**
  - Подключите оба Mac кабелем USB-C (DFU-порт целевого Mac → любой порт хоста).
  - В Finder / Apple Configurator выберите **Revive** («Оживить») — это переустанавливает прошивку iBoot/System Recovery **с сохранением всех пользовательских данных и macOS**.
  - **НЕ нажимайте Restore («Восстановить»)**, так как Restore полностью стирает внутренний SSD!
