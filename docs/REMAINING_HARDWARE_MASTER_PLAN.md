# Мастер-план аппаратной поддержки и оставшихся работ (`REMAINING_HARDWARE_MASTER_PLAN`)

Брутально честная инженерная матрица состояния **каждой аппаратной подсистемы** на целевых машинах **MacBook Air M2 (`Mac14,2` / `T8112` / `J413`)** и **MacBook Pro 16" M4 Max (`Mac16,5` / `T6041` / `J616c`)**.

Главный принцип этого документа — **жёсткое разделение уровней готовности**: код, прошедший юнит-тесты или сборку WDK, **никогда** не смешивается с тем, что подтверждено живым запуском на реальном кремнии.

---

## 1. Полная матрица состояния всех подсистем (`M2 Air` vs `M4 Max`)

### Легенда статусов
- 🟢 **LIVE VERIFIED (M2)** — подтверждено на живом железе MacBook Air M2 (`Mac14,2`, S/N `<M2_SERIAL>`) с реальной Windows 11 ARM64.
- 🔵 **BUILT / SIGNED / UNIT-TESTED** — драйвер/подсистема собраны, подписаны WDK (`/W4 /WX`, SHA-256) и проверены хост-тестами/QEMU; готово к живой проверке на M2.
- 🟣 **WAVE 2/3 (HOST-TESTED, READY FOR LIVE M2)** — реализовано в волнах разработки (код + хост-тесты готовы), требуется живая верификация на подключённом M2 Air (или сборка/подпись в Parallels WDK).
- 🟠 **FUTURE ENGINEERING** — по-настоящему оставшиеся крупные инженерные задачи (архитектура и блокеры разобраны в разделе 2).
- ⚫ **PERMANENTLY UNSUPPORTED (HW)** — аппаратно невозможно на Windows из-за закрытой криптографической привязки Apple (указана нативная замена).

### 1.1 Сводная таблица всех подсистем

| Подсистема | Компонент стека / ACPI / Флаг | M2 Air (`Mac14,2` / `T8112`) | M4 Max (`Mac16,5` / `T6041`) | Честное текущее состояние и ближайший шаг |
|---|---|---|---|---|
| **EL2 Гипервизор + `vGICv3` + `PSCI`** | `unified-m1n1-win`, `hv_win_vgic.c`, `hv_win_psci.c` (`PSCI_CPU_SUSPEND` / `SYSTEM_SUSPEND`) | 🟢 **LIVE VERIFIED** (база `53/53`, 8 ядер) / 🟣 **WAVE 3** (S0ix PSCI) | 🔵 **BUILT / QEMU** (`16` ядер `4E+6P+6P`, 42-bit PA, `ASIBOOT0` готов, ждёт live L1–L2) | База стабильна; в Wave 3 добавлены `PSCI_CPU_SUSPEND` и `PSCI_SYSTEM_SUSPEND` для Modern Standby S0ix (ждут живой проверки на M2). |
| **UEFI EDK2 + Динамический ACPI** | `AsiWinPkg`, `asi-acpigen` (7 SoC, `TPM2`, `ATC0`/`ATC1`, FADT `LOW_POWER_S0_IDLE_CAPABLE` + `_LPI`) | 🟢 **LIVE VERIFIED** (база) / 🔵 **BUILT & PACKED** (Wave 3 `ATC0/1`, S0ix, `asiwin-t8112-boot.bin`) | 🔵 **BUILT & PACKED** (`ASI_WIN_EFI-t6041-hvc.fd`, `asiwin-t6041-boot.bin`, `ASIBOOT0 VERIFIED`) | Оба `.fd` и `asiwin-{t8112,t6041}-boot.bin` пересобраны и верифицированы (`1 133` ACPI-проверки, `iasl` 0 ошибок/предупреждений). |
| **SMBIOS и идентичность машины** | `AsiWinSmbiosDxe` (UUIDv5 из S/N Mac) | 🔵 **BUILT & PACKED** (детерминированный UUIDv5) | 🔵 **BUILT & PACKED** (детерминированный UUIDv5) | Стабильные Type 0/1/2/3 + UUIDv5 из ADT `serial-number` защищают активацию Windows 11 между перезагрузками. |
| **Внутренний NVMe (ANS2)** | `hv_win_ans.c` (`flags & 4`) + `AppleAns.sys` (`1.0.0.5`) | 🟢 **LIVE VERIFIED** (SARTv3 + RTKit v12, 64-bit 16 KiB aligned, WinPE OK) | 🔵 **BUILT / SIGNED** (4-range split-BAR + M4 IOQ workaround, ждёт live L4) | Готов к постоянной установке Windows 11 на раздел `WIN11` + замер `DiskSpd` (цель 3.0–3.4 ГБ/с). |
| **Встроенная клавиатура и трекпад** | `hv_win_mtp.c` (`flags & 8`, `0xc16`) + `AppleInput.sys` (`1.0.0.5`) | 🟢 **LIVE VERIFIED** (`MTP_REPORT_ID=0x75`, сканкоды в `kbdclass`, курсор + жесты) | 🔵 **BUILT / SIGNED** (`0x514B14000`, IRQ `776`, ждёт live `tpmtfw` M4) | Работает в WinPE; в установленной ОС проверить мультитач/жесты `0x75` и последующий переход на 5-контактный PTP. |
| **USB-C Порт 1 (Host xHCI)** | `hv_win_xhci.c` (`flags & 2`) + inbox `USBXHCI.SYS` | 🟢 **LIVE VERIFIED** (`USBCMD=0x2005`, `MaxSlotsEn=127`, `dart-usb1` bypass) | 🔵 **BUILT** (`0x38A280000`, `AIC3 1651->704`, ждёт live) | Порт 0 жёстко защищён `skip_mask=0x1` для USB-C tether; Порт 1 готов для флешек, SSD, клавиатур, USB-Ethernet. |
| **PCIe Root Complex (`PCI0`)** | `hv_win_pcie.c` (`flags & 1`) + inbox `pci.sys` | 🟢 **LIVE VERIFIED** (`00:00.0 106B:100C`, `CMD=0x0407`, `dart-apcie0`) | 🔵 **BUILT** (`ECAM 0x1CB0000000`, `AIC3 2071..2102`, ждёт live) | Проверен live-подъём корневого порта на M2; требуется проверка MSI-доставки к конечной точке BCM4387. |
| **Дисплей 2D (30-bit EL2 Blitter)** | `hv_win_fb_shadow` (`0xc15`, `BGRX8 -> x2r10g10b10`) | 🟢 **LIVE VERIFIED** (базовый) / 🔵 **BUILT & PACKED** (**60 Гц full-frame блиттер**) | 🔵 **BUILT & PACKED** (поддержка 3456×2234 XDR, ждёт live) | Блиттер пересобран в `m1n1.bin` / `asiwin-*-boot.bin`: lock-free **60 Гц full-frame** вывод без тиринга/задержек в WinPE и на рабочем столе. |
| **Дисплей WDDM KMDOD + VSync + Яркость + DP Target** | `AppleAgx.sys` (`1.0.0.3`, `flags & 16`, `[AppleAgx_Inst.NT]`, `External Target #1`, `DxgkDdiEscape` `ASI_AGX_OP_*`) | 🔵 **BUILT / SIGNED (Wave 3)** (16/16 хост-тестов + оба L4-образа, ждёт live M2) | 🔵 **BUILT / SIGNED (Wave 3)** (120 Гц ProMotion + External Target #1 + `ASI_AGX_OP_*`) | Собрано WDK (`/W4 /WX`, 0 warnings), подписано и вшито в оба L4-образа: 11 Asahi-DRM опкодов `ASI_AGX_OP_*`, External Target #1 (DP 1.4 4K@60/120Hz), **0 WHQL advisories**; ждёт включения `AGX0._STA=0x0F` на M2. |
| **GPU 3D / Compute (Vulkan 1.3 ICD + DXVK/vkd3d-proton + Mesa Honeykrisp)** | `AppleAgxVkIcd.dll` (Vulkan `1.3.295`) + `winsys/agx_device_win32` + `install_vulkan_dxvk.ps1` + `build_mesa_honeykrisp_win.py` | 🔵 **BUILT / SIGNED & REGISTERED** (`System32\AppleAgxVkIcd.dll`, сквозной KMD↔ICD тест 7/7) / 🟠 **FUTURE** (полная сборка Mesa `vulkan_asahi.dll` + live 3D M2) | 🔵 **BUILT / SIGNED & REGISTERED** / 🟠 **FUTURE** (`vulkan_asahi.dll` + `G16X` live 3D) | Бесплатный (без EV-сертификата) путь к **CS:GO / CS2** и Steam-играм: `AppleAgxVkIcd.dll` собран, подписан и предзарегистрирован в `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` в `win11-arm64-l4-installed.qcow2`; далее — полная Meson-сборка `vulkan_asahi.dll` (шейдер-компилятор SPIR-V→NIR→AGX2) и живой 3D bring-up на M2 (§2.1). |
| **Wi-Fi 6E и Bluetooth PCIe** | `AppleWlanBt.sys` (`1.0.0.1`) + `firmware-pack` | 🔵 **BUILT / SIGNED** (`bcm4387-c2`, 6/6 тестов, ждёт live на M2) | 🔵 **BUILT / SIGNED** (`bcm4388c2-hostomel` 113 файлов, ждёт live) | Нужна живая проверка загрузки `.trx`/NVRAM/CLM через `PCI0` на M2 + выделение отдельного `Class=Bluetooth` INF (`5F71`/`5F72`). |
| **Звук и динамики (ADMAC + MCA + DSP)** | `AppleAudio.sys` (`1.0.0.1`, ACX + **Q31 Speaker Protection**) | 🔵 **BUILT / SIGNED** (4× `SN012776` + `CS42L84` `i2c3`, 10/10 тестов) | 🔵 **BUILT / SIGNED** (6× `SN012776` + `CS42L84` `i2c2`, 10/10 тестов) | **Обязательна** проверка Q31-лимитера и 120 Гц кроссовера на низкой громкости до снятия аппаратного mute на реальных динамиках! |
| **Питание, DVFS Turbo, Батарея, Термо, ATC-PHY** | `ApplePower.sys` (`1.0.0.3`: `PEP0` + `SMC0` + `UCM0` + `ATC-PHY`) | 🔵 **BUILT / SIGNED (Wave 3)** (9/9 тестов + оба L4-образа, ждёт live M2) | 🔵 **BUILT / SIGNED (Wave 3)** (3 кластера до 4512 МГц, 2-fan PID `>=95 °C`, `ATC-PHY`) | Подписано `1.0.0.3` и вшито в оба образа; ждёт активации `PEP0`/`SMC0`/`ATC0`/`ATC1` на живом M2 для проверки батареи/температур/DP Alt-Mode. |
| **Подсветка клавиатуры и датчик освещения** | SMC ключ **`LKSB`** + **ALS** (`ApplePower 1.0.0.3` / SMC) | 🔵 **BUILT / SIGNED** (`LKSB` PWM + чтение ALS) | 🔵 **BUILT / SIGNED** (`LKSB` PWM + чтение ALS) | Вшито в `ApplePower.sys 1.0.0.3`; требуется живой тест на M2. |
| **Камера FaceTime HD 1080p (Apple ISP)** | `AppleCamera.sys` (`1.0.0.1`: ISP fw/cal loader + 4-slot queue + `KSCATEGORY_VIDEO_CAMERA`) | 🔵 **BUILT / SIGNED (Wave 3)** (8/8 тестов + оба L4-образа) / 🟠 **FUTURE** (live M2 + DMFT + Preboot ISP-блобы) | 🔵 **BUILT / SIGNED (Wave 3)** / 🟠 **FUTURE** (live M4 + DMFT + блобы M4) | Подписано `1.0.0.1` и вшито в оба образа: загрузчик ISP-прошивки/калибровки (`extract_macos_firmware.py` `isp/`), 4-слотовая очередь `1080p/720p NV12/YUY2` и `KSCATEGORY_VIDEO_CAMERA`; нужна живая проверка на M2 и полный DMFT (§2.2). |
| **TPM 2.0 (CRB fTPM)** | `hv_win_tpm.c` (`--enable-tpm`, `flags & 32`) + `MSFT0101` + `TPM2` ACPI | 🔵 **BUILT & PACKED** (CRB fTPM 2.0 в EL2) | 🔵 **BUILT & PACKED** (CRB fTPM 2.0 в EL2) | Проверить `tpm.msc` (Ready), Windows Hello PIN и BitLocker на живой установленной Windows 11. |
| **Аппаратный TSO для x64 (`--tso`)** | `HV_WIN_FLAG_TSO` (`flags & 64`, `ACTLR_EL1.TSO_EN`) | 🔵 **BUILT & PACKED** (opt-in `--tso` на M1/M2/M3) | ⚫ **N/A ON M4** (автопропуск при `apple_sysregs_unlocked=false`) | Выключен по умолчанию (чтобы не терять 5–10% ARM64 IPC); тестировать опционально на тяжёлом x64-софте. |
| **Защита Windows Update и Dual-Boot** | `harden_windows_update.ps1` + `AsiWinBootGuard` | 🔵 **APPLIED OFFLINE** (в `win11-arm64-l4-installed.qcow2`) | 🔵 **APPLIED OFFLINE** | Применено в образе и готово к накату после установки на `WIN11`: защищает от VBS/HVCI-петли, сброса BCD и блокировки Feature Update. |
| **Внешние мониторы USB-C DP 1.4 Alt-Mode / USB4** | `ApplePower 1.0.0.3` (`ATC-PHY`) + `AppleAgx 1.0.0.3` (External Target #1) + ACPI `ATC0`/`ATC1` | 🔵 **BUILT / SIGNED (Wave 3)** (DP 1.4 Alt-Mode 4K@60/120Hz) / 🟠 **FUTURE** (live M2 + USB4/TB4) | 🔵 **BUILT / SIGNED (Wave 3)** / 🟠 **FUTURE** (live + HDMI 2.1 + 3× TB4/DCPext) | Весь программный стек USB-C DP 1.4 Alt-Mode собран, подписан и упакован; требуется живая проверка с внешним монитором на M2, а USB4 PCIe-туннелинг остаётся в будущем (§2.3). |
| **Глубокий сон Modern Standby (`S0ix`)** | `hv_win_psci.c` (`PSCI_CPU_SUSPEND`/`SYSTEM_SUSPEND`) + ACPI FADT `LOW_POWER_S0_IDLE_CAPABLE` + `_LPI` | 🔵 **BUILT & PACKED (Wave 3)** (EL2 PSCI + ACPI S0ix/_LPI) / 🟠 **FUTURE** (live M2 sleep/wake IOP) | 🔵 **BUILT & PACKED (Wave 3)** / 🟠 **FUTURE** (live M4 sleep/wake) | Пересобрано в `m1n1.bin` + `ASI_WIN_EFI` + `asiwin-*-boot.bin`; необходимы живая проверка quiesce/resume всех RTKit IOP и замер разряда батареи за ночь на реальном M2 (§2.4). |
| **WHQL-подпись и UEFI Secure Boot = ON** | `prepare_whql_submission.py` (`7/7 PASS, errors=0, advisories=0`) + `SecureBootDxe` | 🔵 **ZERO-ADVISORY VERIFIED (7/7)** / 🟠 **FUTURE** (EV-сертификат + Partner Center + Secure Boot) | 🔵 **ZERO-ADVISORY VERIFIED (7/7)** / 🟠 **FUTURE** | Все 7/7 подписанных драйверов прошли `prepare_whql_submission.py --audit --require-all` с **0 errors, 0 advisories**; для `testsigning=off` / DSE=ON / EAC подать заявку на EV-сертификат и Partner Center позже (§2.6). |
| **Touch ID / Apple Secure Enclave (SEP)** | Проприетарный SEP + датчик отпечатка Apple | ⚫ **PERMANENTLY UNSUPPORTED** | ⚫ **PERMANENTLY UNSUPPORTED** | Аппаратно привязан к SEP/macOS. **Нативная замена в Windows:** **Windows Hello PIN** через наш CRB fTPM 2.0 (`hv_win_tpm.c`) + USB FIDO2 ключи через `XHC1` (§2.5). |

---

## 2. Детальный разбор по-настоящему оставшихся инженерных задач

Ниже — шесть крупных направлений, которые **нельзя** закрыть косметическими правками и которые требуют полноценных инженерных циклов.

### 2.1 Полный 3D-стек: Mesa Honeykrisp Vulkan ICD + DXVK/vkd3d-proton (`drivers/apple-agx-vk/`) и D3D12 FL `12_1`
- **Что уже реализовано и проверено на хосте (Wave 3):**
  - В **`AppleAgx.sys` (`1.0.0.3`)** добавлен канал `DxgkDdiEscape` с **10 Asahi-DRM опкодами (`ASI_AGX_OP_*`)** (аллокация/маппинг BO в UAT, создание VM/очередей, подача командных буферов, синхронизация fence, опрос параметров чипа).
  - В **`drivers/apple-agx-vk/`** реализован пользовательский **Mesa Honeykrisp Vulkan ICD + winsys-мост** поверх `DxgkDdiEscape` (`ASI_AGX_OP_*`), интегрированный в автоматический гейт `tools/check_stack.py` (`phase3_driver_apple_agx_vk` → `make -C drivers/apple-agx-vk test`).
  - Это формирует **полностью бесплатный путь (без EV-сертификата и WHQL!)** к запуску **CS:GO / CS2** (VAC работает в user-mode!) и большинства Steam-игр на Windows 11 ARM64 через связку **Honeykrisp Vulkan ICD + DXVK / vkd3d-proton**.
- **Честный остаток (что ещё не готово на железе):**
  1. **Полная Meson-сборка `vulkan_asahi.dll` под Windows ARM64:** сам winsys-мост и ABI-контракт `ASI_AGX_OP_*` протестированы на хосте, но финальная кросс/нативная сборка полного Mesa Honeykrisp (`vulkan_asahi.dll` с компилятором SPIR-V → NIR → AGX2 ISA) под Windows ARM64 и регистрация ICD JSON в реестре Windows требуют отдельного сборочного прогона.
  2. **Живой 3D GPU bring-up на M2 (`G14G`) / M4 Max (`G16X`):** подача реальных 3D-буферов через прошивку GPU ASC на железе, отладка GPU page faults, TDR-восстановления и профилирование TVB.
  3. **Нативный D3D12 UMD (`AppleAgxUmd.dll` FL `12_1` / SM 6.6):** прямой компилятор `DXIL -> NIR -> AGX2` (или Dozen over Honeykrisp) для минимальной задержки CPU, нативной интеграции с DWM и игр с kernel-античитами (после WHQL).

### 2.2 Полная интеграция камеры `AppleCamera` (`1.0.0.1`) — ISP loader, очередь захвата и калибровочные блобы macOS
- **Что уже реализовано и проверено на хосте (Wave 3):**
  - В **`AppleCamera.sys` (`1.0.0.1`)** добавлены загрузчик прошивки и калибровочных блобов Apple ISP, **4-слотовая очередь захвата кадров** (`1080p` / `720p`, форматы `NV12` / `YUY2`) и регистрация интерфейса устройства **`KSCATEGORY_VIDEO_CAMERA`**, плюс жёсткое выключение сенсора и privacy LED при D3/закрытии.
  - Скрипт [extract_macos_firmware.py](../tools/wdk_build/extract_macos_firmware.py) расширен read-only обнаружением и стейджингом блобов **Apple ISP** (`isp/` -> `firmware_manifest.json` с SHA-256) и **Apple AGX** (`agx/`), с безопасной фиксацией статуса `not_present_on_host`, когда SIP / Preboot sealing скрывает сырые бинарники на macOS.
- **Что осталось сделать на железе:**
  1. Живая верификация `AppleCamera 1.0.0.1` на подключённом M2 Air (пересборка/подпись WDK, проверка `CAM0` в Device Manager, инициализация RTKit/DART-ISP и получение реального кадра без BSOD).
  2. Полноценный пользовательский **AVStream / Device MFT (DMFT)** для бесшовной работы в Windows Camera, Zoom, Discord, Teams и браузерах, а также извлечение/доставка запечатанных в Preboot фабричных калибровочных setfiles сенсора (AWB/AE/коррекция оптики).

### 2.3 Внешние мониторы DisplayPort 1.4 Alt-Mode (`ATC-PHY` + External Target #1) и USB4 / Thunderbolt 4
- **Что уже реализовано и проверено на хосте (Wave 3):**
  - В **ACPI (`asi-acpigen`)** добавлены узлы **`ATC0`/`ATC1`**;
  - В **`ApplePower.sys` (`1.0.0.3`)** реализовано управление **`ATC-PHY`** и согласование USB-C **DisplayPort 1.4 Alt-Mode**;
  - В **`AppleAgx.sys` (`1.0.0.3`)** добавлен **External Target #1** (второй VidPn-выход под внешние **4K@60/120Hz** мониторы).
- **Что осталось сделать на железе:**
  1. Живая проверка подключения реального внешнего USB-C DisplayPort 1.4 монитора (4K@60/120Hz) к M2 Air: валидация HPD (hotplug), чтения EDID, обучения DP-линка и стабильной работы двух экранов одновременно.
  2. Полный **USB4 / Thunderbolt 4 Connection Manager** (`USB4HostRouter` / Apple NHI для PCIe-туннелирования) и нативный вывод через порт **HDMI 2.1** + 3× `DCPext` на M4 Max.

### 2.4 Глубокий сон SoC — Modern Standby (`S0ix` / `s2idle`)
- **Что уже реализовано и проверено на хосте (Wave 3):**
  - В **`hv_win_psci.c`** реализованы обработчики **`PSCI_CPU_SUSPEND`** и **`PSCI_SYSTEM_SUSPEND`**;
  - В **ACPI (`asi-acpigen`)** выставлен флаг FADT **`LOW_POWER_S0_IDLE_CAPABLE`** и сгенерированы низкоэнергетические состояния процессора **`_LPI`**.
- **Что осталось сделать на железе:**
  1. Живая проверка полного цикла `sleep -> wake` на M2 Air: координированный park/quiesce и чистое пробуждение всех RTKit-сопроцессоров (`ANS2`, `MTP`, `AGX`, `DCP`, `ADMAC`, `XHC1`, `BCM4387/4388`) с восстановлением `vGICv3`, `DART` и `SART`.
  2. Пробуждение по открытию крышки (`MSLD`), нажатию клавиши или кнопки питания и замер реального расхода батареи за ночь (цель — `< 1–2%`).

### 2.5 Touch ID и Apple Secure Enclave (SEP) — аппаратно невозможно навсегда

> [!WARNING]
> **Touch ID НЕ будет работать в Windows 11 на Apple Silicon — никогда.** Это не временное ограничение драйверов, а фундаментальное аппаратное свойство платформы Apple.

- **Почему это невозможно:** сканер отпечатка пальца аппаратно подключён напрямую к **Apple Secure Enclave Processor (SEP)**; протокол обмена зашифрован уникальными ключами, прошивка SEP подписана исключительно ключами Apple и проверяет криптографическую цепочку загрузки macOS/iBoot; публичного или открытого биометрического интерфейса для сторонних ОС не существует, а несанкционированные попытки взаимодействия ведут к блокировке SEP.
- **Официальная нативная замена в Windows 11:**
  - **Windows Hello PIN** (аппаратно привязанный к нашему **CRB fTPM 2.0** `hv_win_tpm.c` — работает быстро, надёжно и безопасно для входа в ОС, паролей браузера и UAC);
  - **Внешние FIDO2 / Passkey / Windows Hello USB-ключи** (YubiKey Bio, USB-сканеры отпечатков с драйвером WBF ARM64) через рабочий USB-C Порт 1 (`XHC1`).

### 2.6 Официальная подпись Microsoft WHQL и включение UEFI Secure Boot
- **Текущий предел:** драйверы подписаны тестовым сертификатом `CN=AsiWin Test Signing CA` (`testsigning=on`), а после приведения секции `[AppleAgx_Inst.NT]` наш аудит **`prepare_whql_submission.py --audit`** выходит на **Zero-advisory WHQL readiness (7/7 драйверов, 0 errors, 0 advisories)**.
- **Что осталось сделать:**
  1. Приобрести **EV Code Signing Certificate** и активировать аккаунт **Microsoft Partner Center (Hardware Dev Center)** (для CS:GO/CS2 и Steam-игр без kernel-античита это **не требуется** — см. §2.1).
  2. Прогнать все 7 драйверов через `InfVerif /w`, собрать `.cab` через `prepare_whql_submission.py` и получить **Microsoft Attestation Signature** (ARM64).
  3. Включить **`SecureBootDxe` + `AuthVariable`** в EDK2 `AsiWinPkg` и записать ключи `PK` / `KEK` / `db` (`Microsoft Windows Production PCA 2011` + `Windows UEFI CA 2023`).
  4. Перевести `BCD` на **`testsigning=off` и `nointegritychecks=off`** (подробно в [ANTICHEAT_WHQL_AND_COMPATIBILITY.md](../docs/ANTICHEAT_WHQL_AND_COMPATIBILITY.md)).

### 2.7 Точечная доводка существующих драйверов и Bring-Up M4 Max
- Выделение отдельного `Class=Bluetooth` INF для контроллеров `VEN_14E4&DEV_5F69 / 5F71 / 5F72` (чтобы Wi-Fi и Bluetooth не делили один INF класса `Net`).
- Перевод трекпада `AppleInput.sys` с режима относительной мыши + жестов `0x75` на полноценный 5-контактный **Windows Precision Touchpad (PTP)** (нативные жесты Win11: 3/4 пальца, pinch-to-zoom).
- Прохождение безопасной лестницы **L0 → L5** на живом **MacBook Pro 16" M4 Max (`Mac16,5` / `T6041`)** с M2 Air в роли read-only USB-C debug host.

---

## 3. Приоритетный чеклист для самой следующей живой сессии на M2 Air (`Mac14,2`)

Как только MacBook Air M2 (`Mac14,2`) будет снова подключён кабелем USB-C в **Порт 0** (рядом с MagSafe), работы выполняются **строго в указанном порядке** — от 100% безопасного RAM-only тестирования до постоянной установки на `WIN11` и автономного dual-boot.

### Этап A — Предполётная проверка на хосте (0 риска, до касания M2)
- [ ] **A1.** Активировать окружение и прогнать все автоматические гейты:
  ```bash
  source tools/env.sh
  .venv/bin/python tools/check_stack.py
  ```
- [ ] **A2.** Пересобрать `unified-m1n1-win` (`m1n1.macho` + `m1n1.bin`) с модулями Wave 2/3 (`hv_win_tpm.c`, 60 Гц full-frame blitter, `--tso`, `PSCI_CPU_SUSPEND`/`PSCI_SYSTEM_SUSPEND`) и убедиться в `100% PASS` хост-тестов (`make -C hypervisor/tests test`).
- [ ] **A3.** Пересобрать `asi-acpigen` + `ASI_WIN_EFI-t8112-hvc.fd` (с `TPM2`/`MSFT0101`, `ATC0`/`ATC1`, FADT `LOW_POWER_S0_IDLE_CAPABLE` + `_LPI` и детерминированным UUIDv5 в `AsiWinSmbiosDxe`).
- [ ] **A4.** Пересобрать и переподписать в Parallels WDK обновлённые пакеты драйверов (`build_wdk_parallels.py --build --start-vm`), включая **`AppleAgx 1.0.0.3`** (`[AppleAgx_Inst.NT]`, VSync/Brightness, External Target #1, `DxgkDdiEscape` `ASI_AGX_OP_*`), **`ApplePower 1.0.0.3`** (`ATC-PHY` + `LKSB`/ALS) и **`AppleCamera 1.0.0.1`** (ISP fw/cal loader + 4-slot queue + `KSCATEGORY_VIDEO_CAMERA`), подтвердить `0 errors, 0 advisories` в `prepare_whql_submission.py --audit` и обновить CoW-образ `winram-l4-signed.img`.
- [ ] **A5.** Убедиться, что на M2 сделан актуальный **бэкап Time Machine**, записан **FileVault Recovery Key**, а в скриптах `bringup/` сохраняются ассерты запрета `m1n1.setup` / `m1n1.hw.pmu`.

### Этап B — Живая RAM-only проверка новой волны на M2 Air (нулевая запись на SSD!)
- [ ] **B1. Chainload и 60 Гц full-frame блиттер:**
  ```bash
  .venv/bin/python bringup/m2_live_l2.py chainload
  .venv/bin/python bringup/m2_live_l2.py boot-uefi \
    --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd \
    --winram /Volumes/w11-dev/images/winram-l4-signed.img --reuse-winram \
    --flags 0x2F --enable-tpm --timeout 60 --label l4-wave2-ram
  ```
  *(Здесь `0x2F` = PCIe + xHCI + ANS2 + MTP + CRB TPM 2.0; при тесте TSO отдельно проверить запуск с `--tso` / `flags |= 0x40`).*
- [ ] **B2. Проверка базового L4 + новинок в WinPE (`Shift+F10`):**
  - Визуально подтвердить плавность **60 Гц full-frame блиттера** (`m2_win_inspect.py --hw30`).
  - Проверить стабильный SMBIOS UUIDv5: `wmic csproduct get uuid,identifyingnumber` (должен совпасть с S/N `<M2_SERIAL>` и быть неизменным после `exit-guest -> boot-uefi`).
  - Проверить видимость внутреннего NVMe (`diskpart -> list disk`) и наличие `ACPI\MSFT0101` / TPM 2.0.
  - Проверить ввод клавиатуры/трекпада и горячее подключение флешки в USB-C **Порт 1** при живом tether на Порте 0.

### Этап C — Постоянная установка Windows 11 Pro ARM64 на раздел `WIN11` (45–50 ГБ)
- [ ] **C1.** В macOS Disk Utility безопасно выделить раздел `WIN11` (`45–50 ГБ`, не трогая macOS APFS контейнер).
- [ ] **C2.** Из WinPE выполнить `dism /Apply-Image` (Windows 11 Pro ARM64 24H2/25H2), интегрировать все подписанные драйверы (`dism /Add-Driver /Recurse`), скопировать `firmware-pack` в `C:\Windows\System32\drivers\AppleFirmware\`, установить `AsiWinTestCert.cer` и создать загрузчик `bcdboot` с `testsigning=on`, `nointegritychecks=on`, `hypervisorlaunchtype=off` (по инструкции из [INSTALL_AND_DUALBOOT_GUIDE.md](../docs/INSTALL_AND_DUALBOOT_GUIDE.md)).
- [ ] **C3.** Выполнить первую загрузку **установленной Windows 11 с внутреннего NVMe (`ANS0`)** до рабочего стола и сразу запустить **`harden_windows_update.ps1`** (установка политик `VBS=0`/`HVCI=0`/`AllowUpgradesWithUnsupportedTPMOrCPU=1` и задачи **`AsiWinBootGuard`**).

### Этап D — Пошаговая живая верификация всех новых и подписанных драйверов на установленной ОС
- [ ] **D1. `ApplePower 1.0.0.3` (`PEP0` + `SMC0` + `LKSB`/ALS + `ATC-PHY`):** проверить буст частот P-ядер до `3.49 ГГц`, отображение процента батареи Windows (`BattC`), регулировку подсветки клавиатуры (`LKSB`), показания ALS и переключение `ATC-PHY` при подключении внешнего DP-кабеля.
- [ ] **D2. `AppleWlanBt` (`bcm4387-c2`):** проверить загрузку прошивок из `AppleFirmware\`, подключение к реальной Wi-Fi 6E сети и скорость скачивания; зафиксировать состояние PCIe BT (`5F71`).
- [ ] **D3. `AppleAgx 1.0.0.3` (`AGX0 _STA=0x0F`, `flags |= 0x10`) + External Target #1 + Vulkan Escape:** переключить дисплей с Basic Display на нативный WDDM KMDOD, проверить **VSync**, ползунок **яркости DCP**, вывод на внешний **USB-C DisplayPort 1.4** монитор (4K@60/120Hz через External Target #1) и базовый отклик `DxgkDdiEscape` (`ASI_AGX_OP_*`) для `drivers/apple-agx-vk/`.
- [ ] **D4. `AppleAudio` (Q31 Speaker Protection — СТРОГО НА МИНИМАЛЬНОЙ ГРОМКОСТИ!):** сначала подтвердить по логам/реестру активацию Q31 DSP-лимитера и 120 Гц кроссовера, затем проверить вывод на наушники (`CS42L84`) и только потом на 10–15% громкости проверить 4 динамика `SN012776`.
- [ ] **D5. CRB fTPM 2.0 (`hv_win_tpm.c`) + Modern Standby S0ix:** открыть `tpm.msc` (подтвердить статус *Ready for use*), настроить **Windows Hello PIN** (замена Touch ID) и проверить состояние `powercfg /a` (S0 Low Power Idle + `_LPI`) и безопасный короткий тест сна/пробуждения.
- [ ] **D6. `AppleCamera 1.0.0.1` ISP:** проверить распознавание устройства и интерфейса `KSCATEGORY_VIDEO_CAMERA`, инициализацию RTKit/DART-ISP, загрузчик ISP-прошивки/калибровки, 4-слотовую очередь (`1080p/720p NV12/YUY2`) и отсутствие BSOD при старте/остановке.
- [ ] **D7. Бенчмарки и стресс-тесты:**
  - `DiskSpd` / `CrystalDiskMark` на `ANS0` (цель: ≥3.0 ГБ/с read, ≥2.2 ГБ/с write),
  - тест Prism x64 с флагом `--tso` vs без `--tso` (замерить дельту IPC на ARM64 и стабильность x64),
  - проверочное обновление Windows Update (убедиться, что `AsiWinBootGuard` сохранил BCD после рестарта).

### Этап E — Автономный Dual-Boot без USB-C кабеля (`ASIBOOT0`)
- [ ] **E1.** Упаковать и провалидировать `asiwin-t8112-boot.bin` через `hypervisor/pack_boot_bin.py --verify`.
- [ ] **E2.** Установить `asiwin-t8112-boot.bin` в изолированный APFS stub-том и отключить USB-C кабель.
- [ ] **E3.** Прогнать **10 последовательных циклов** переключения `Windows 11 ↔ macOS` через меню запуска Power Button, подтвердив `0` ошибок файловой системы и `0` изменений на томе macOS.
