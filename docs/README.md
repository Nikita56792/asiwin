# Native Windows 11 ARM64 на Apple Silicon (`M2` / `M4 Max`)

База знаний и инженерная документация проекта нативной bare-metal загрузки **немодифицированной Windows 11 ARM64** на компьютерах Apple Silicon через тонкий гипервизор EL2 (`unified-m1n1-win`), нативную прошивку EDK2 (`AsiWinPkg` + динамический ACPI для 7 SoC) и комплект из **6 WDK-подписанных драйверов ARM64**.

---

## 1. Обзор проекта и архитектура решения

Проект решает задачу нативного dual-boot запуска Windows 11 ARM64 рядом с macOS без эмуляции CPU/GPU/NVMe/USB и без модификации ядра Windows (`ntoskrnl.exe` / `hal.dll`).

Стек состоит из четырёх уровней:
1. **Тонкий EL2-гипервизор (`unified-m1n1-win`, ветка `win11-multi-soc`, HEAD `d108569+`)** — ребейз Windows-слоя поверх актуального `AsahiLinux/m1n1`: аппаратный `vGICv3` (`VENG1=0`, `HCR_EL2.VI`, lock-free FIQ fast path), `PSCI`, изоляция Stage-2 `VMID=1` от GPU UAT `VMID=0`, 30-битный 60 Гц full-frame shadow-блиттер дисплея (`0xc15`), bare-metal handoff контроллеров **ANS2 NVMe** (`flags & 4`), **DockChannel MTP + SMC + `tpmtfw`** (`flags & 8`, `0xc16`), **xHCI Port 1** (`flags & 2`), **PCIe/DART/MSI** (`flags & 1`), **CRB fTPM 2.0** (`hv_win_tpm.c`, `--enable-tpm`, `flags & 32`) и опциональный аппаратный **TSO** (`--tso`, `flags & 64` на M1–M3).
2. **Нативный UEFI EDK2 (`AsiWinPkg`) + динамический ACPI (`asi-acpigen`)** — сборка на macOS через Homebrew LLVM 22 за `~4.5 с`, генерация `MADT`/`PPTT`/`GTDT`/`FADT`/`MCFG`/`DBG2`/`TPM2`/`DSDT` для **7 профилей SoC**, детерминированный SMBIOS UUIDv5 (`AsiWinSmbiosDxe`), встроенный тест соответствия `AppleVgicSelfTestDxe` (`53/53 PASS`) и загрузчик RAM-диска `AsiWinRamDiskDxe` (`WRAMDSK1` CRC-32).
3. **Немодифицированное ядро Windows 11 ARM64** (4 KiB страницы нативно на ARM64 EL1/EL0, `BCD testsigning=ON`, защита обновлений `harden_windows_update.ps1` + `AsiWinBootGuard`).
4. **Нативные WDK-подписанные драйверы ARM64** (`/W4 /WX`, WDK `10.0.28000.1`, MSVC `14.44`, SHA-256 Authenticode `CN=AsiWin Test Signing CA` + упаковщик WHQL `prepare_whql_submission.py`): `AppleAns`, `AppleInput`, `AppleAgx` (+ фундамент `AppleAgxUmd.dll`, VSync/Brightness), `AppleAudio`, `ApplePower` (+ подсветка `LKSB` и ALS), `AppleWlanBt` и фундамент `AppleCamera` (ISP).

---

## 2. Текущая матрица верификации на реальном железе и профили SoC

### 2.1 Живая верификация: Apple M2 Air (`Mac14,2` / `T8112` / `J413`, S/N `<M2_SERIAL>`)

| Подсистема | Живой результат на реальном M2 Air (`Mac14,2`) | Статус |
|---|---|---|
| **EL2 гипервизор + `vGICv3`** | `AppleVgicSelfTestDxe` **`53/53 PASS`**, 0 пробелов (`GICD=0xF0000000`, `GICR=0xF1000000`), `unified-m1n1-win @ d108569` | **PASS** |
| **Многоядерность (`PSCI CPU_ON`)** | Все **8 физических ядер (`4E Blizzard + 4P Avalanche`)** онлайн, `CYC_OVRD_WFI_MODE(2)`, `CNTVOFF_EL2=0`, 0 BugCheck | **PASS** |
| **Длительная стабильность (Soak)** | **32.7 минуты** (`1960.65 с`, `125 481` тиков @ 64.0 Гц) без единого сбоя + стабильный тёплый цикл `exit-guest -> boot-uefi` | **PASS** |
| **30-битный true-color дисплей (`0xc15`)** | `2560×1664`, EL2 shadow-блиттер `BGRX8 -> x2r10g10b10` (`0xBD0000000 -> 0xBE18B0000`, `5c703a7`): точные цвета на `hw30`, водяной знак `Test Mode` | **PASS** |
| **Внутренний NVMe (`ANS0` / `AppleAns.sys`)** | `hv_win_ans_init` (SARTv3 + RTKit v12, `BOOT_STATUS=0xDE71CE55`) -> `AppleAns.sys` (`ACPI\APPL8112`, `PNPBus`, 64-битный contiguous buffer с 16 KiB PA-выравниванием) | **PASS** |
| **Встроенная клавиатура и трекпад (`AINP` / `AppleInput.sys`)** | `hv_win_mtp_init` (SMC + DART-MTP + `tpmtfw-j413.bin`, `0xc16`) -> `AppleInput.sys` (`ACPI\APPL0004`, единый 3-TLC `VHFHANDLE`, `MTP_REPORT_ID=0x75`, реальные сканкоды в `kbdclass`) | **PASS** |
| **USB-C Порт 1 (`XHC1` / `USBXHCI.SYS`)** | `usb-drd1 @ 0x502280000`: `USBCMD=0x2005 (RS=1, INTE=1)`, `USBSTS=0`, `MaxSlotsEn=127`, `AIC2 1112 -> SPI 704`, оба `dart-usb1` bypass (`16/16` SID) | **PASS** |
| **USB-C Порт 0 (`usb-drd0` отладчик)** | Защищён `skip_mask=0x1`, живой USB-C `m1n1` proxy (read/write/exit-guest/cold-reboot) сохраняется на 100% | **PASS** |
| **PCIe Root Complex (`PCI0`)** | `00:00.0 VEN=106B DEV=100C`, `dart-apcie0` bypass (`1/1`), `pci.sys` поднял `CMD=0x0407` | **PASS** |
| **Подписанный образ `winram-l4-signed.img`** | `701 MiB`, `BCD testsigning=ON`, `nointegritychecks=ON`, `bootlog=ON`, `sos=ON`, `AsiWinTestCert.cer`, все 6 драйверов (`oem0..oem5.inf`) + `MsHidKmdf.inf` | **PASS** |

### 2.2 Хост-разработка и предполётная готовность: Apple M4 Max (`Mac16,5` / `T6041` / `J616c`)

- **Живой `IODeviceTree` разобран 1-в-1:** `830/830` областей `IODeviceMemory` ([t6041_mac16_5.json](../hardware/t6041_mac16_5.json)).
- **EL2 `unified-m1n1-win` готов к 42-bit PA (`1 TB` DRAM `0x10000000000`):** защищены Apple sysregs (`apple_sysregs_unlocked`, `uncore_version`), реализован fallback `HCR_EL2.TWI` -> `WFE`, 1 ГГц `PMCCNTR_EL0`, линейная индексация 16 ядер (`4E+6P+6P`), `dsb oshst` в UAT `VMID=0` брокере, RAM-only заглушки ECAM `0x1CB0000000` / UART0 `0x429200000` / MSI `0xFFFFC000`.
- **Готовые артефакты:** `ASI_WIN_EFI-t6041-hvc.fd` (`3.00 MiB`), `asiwin-t6041-boot.bin` (`5.76 MiB`, `Header CRC32=0x7cad78eb`), прошивка Wi-Fi `host-active-bcm4388c2-hostomel` (`113` файлов).
- **Эмуляция M4 Max:** `qemu-watari` (`AICv3 + 1 TB RAM + 16 cores`), `tcg-el2` загрузка установленного `win11-arm64-l4-installed.qcow2` через `AsiWinPkg` (`53/53 PASS` -> `ntoskrnl.exe`).

### 2.3 Все 7 поддерживаемых профилей SoC (`acpi/src/profiles.c`)

| Профиль `asi-acpigen` | Платформа / SoC | Ядра и кластеры | PA / DRAM Base | vGIC (`GICD` / `GICR`) | Статус верификации |
|---|---|---|---|---|---|
| `t8112-8c` | M2 Air (`Mac14,2` / `T8112`) | 8 (`4E + 4P`) | 36-bit / `0x800000000` | `0xF0000000` / `0xF1000000` (FDT) | **Live Bare-Metal L1–L4 PASS** |
| `t6041-16c` | M4 Max 16c (`Mac16,5` / `T6041`) | 16 (`4E + 6P + 6P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | QEMU + EL2 Host + `ASIBOOT0` PASS |
| `t6041-14c` | M4 Max 14c (`T6041` binned) | 14 (`4E + 5P + 5P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | ACPI + `iasl -d` PASS |
| `t8132-10c` | M4 (`Mac16,3` / `T8132`) | 10 (`6E + 4P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | ACPI + `iasl -d` PASS |
| `t6021-12c` | M2 Max (`T6021`) | 12 (`4E + 4P + 4P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | ACPI + `iasl -d` PASS |
| `t8103-8c` | M1 (`J313` / `T8103`) | 8 (`4E + 4P`) | 36-bit / `0x800000000` | `0xF00000000` / `0xF10000000` | ACPI + Watari QEMU PASS |
| `qemu-m4max` | QEMU M4 Max (`1 TB` + `AICv3`) | 16 (`4E + 6P + 6P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | `qemu-watari` + `tcg-el2` PASS |

---

## 3. Оглавление документации (`docs/`)

| Документ | Содержание |
|---|---|
| [ARCHITECTURE.md](../docs/ARCHITECTURE.md) | Полная сквозная архитектура: EL2 `unified-m1n1-win`, `vGICv3`, `PSCI`, `VMID=1` vs UAT `VMID=0`, `0xc15` shadow-блиттер, ANS2/SARTv3/RTKit, MTP/SMC/`0xc16`, PCIe/xHCI, EDK2 `AsiWinPkg`, динамический ACPI, 6 драйверов и карты памяти M2 vs M4 Max. |
| [ROADMAP_AND_PLAN.md](../docs/ROADMAP_AND_PLAN.md) | Поэтапная дорожная карта: завершённые Фазы 0–3 и L1–L4 на M2 Air, текущая фаза hardening (установка на постоянный раздел и 90–100% утилизация CPU/GPU/NVMe), следующие вехи (постоянный dual-boot M2, bare-metal M4 Max, полный WDDM 3D/Compute). |
| [PROBLEMS_AND_SOLUTIONS.md](../docs/PROBLEMS_AND_SOLUTIONS.md) | Глубокий технический каталог всех реальных багов и post-mortem разборов (30-bit FB, `iovad_init`, `RTKIT_EP_OSLOG`, `P_REBOOT`, warm re-attach, `DsdtT8112.asl`, `AppleInput` Code 31, WinPE `MsHidKmdf`, `MTP_REPORT_ID=0x75`, keyboard TLC 1 / `kbdclass`, 5 причин `AppleAns` Code 10). |
| [INSTALL_AND_DUALBOOT_GUIDE.md](../docs/INSTALL_AND_DUALBOOT_GUIDE.md) | Руководство пользователя и разработчика: сборка всех слоёв (EL2, EDK2/ACPI, WDK-драйверы в Parallels), безопасное создание раздела `WIN11` 45–50 ГБ, RAM-only тест по USB-C, постоянная установка (`diskpart`/`dism`/`bcdboot`), dual-boot и откат к macOS. |
| [DRIVERS_AND_PERFORMANCE.md](../docs/DRIVERS_AND_PERFORMANCE.md) | Технический справочник всех 6 WDK-драйверов (`_HID`/`_CID`, MMIO/IRQ, `INF`, `/W4 /WX`, SHA-256, `firmware-pack`) и чеклист оптимизации для выхода на 90–100% нативной производительности CPU/GPU/NVMe/дисплея. |
| [TESTING_AND_DIAGNOSTICS.md](../docs/TESTING_AND_DIAGNOSTICS.md) | Справочник по верификации и живой отладке: `check_stack.py` (27/27 гейтов), стенды QEMU/Watari/SPTM, 12-инструкционный ARM64 RAM-сканер (`0.05 с` на 4 GiB), чтение `g_ans_diag`, `ASI_DEVICE_CONTEXT`, `_DEVICE_NODE` (`Dnod`), `kbdclass` и скриншоты `hw30`. |
| [ANTICHEAT_WHQL_AND_COMPATIBILITY.md](../docs/ANTICHEAT_WHQL_AND_COMPATIBILITY.md) | Совместимость приложений (Prism 24H2/25H2, `FlagM2`/`LRCPC2`/`LSE`, AVX2, опциональный `--tso`, SMBIOS UUIDv5, x86 kernel `.sys`), безопасность Windows Update (`harden_windows_update.ps1`, `AsiWinBootGuard`) и 100% легальный путь к играм с Anti-Cheat (WHQL + CRB TPM 2.0 + Secure Boot + 3D UMD + EOS ARM64). |
| [REMAINING_HARDWARE_MASTER_PLAN.md](../docs/REMAINING_HARDWARE_MASTER_PLAN.md) | Честная полная матрица статуса всех подсистем `M2 Air` vs `M4 Max` (Live Verified vs Signed vs Wave 3 vs Оставшиеся инженерные задачи vs Touch ID/SEP) и пошаговый чеклист следующей живой сессии на M2 Air. |
| [HIGH_ASSURANCE_SDD_SYSTEM.md](../docs/HIGH_ASSURANCE_SDD_SYSTEM.md) | Система **High-Assurance Software Engineering (HASE) + Specification-Driven Development (SDD)**: 10 правил безопасности ядра, Design by Contract, закрытие разрыва «вне юнит-тестов», самовосстановление и 10-агентный конвейер разработки. |
| [M2_FAILURE_FORECAST_FMEA.md](../docs/M2_FAILURE_FORECAST_FMEA.md) | Инженерный **FMEA-анализ и прогноз топ-20 сбоев** на живом MacBook Air M2 (`S×O×D=RPN`), дерево отказов, безопасный пошаговый bring-up `G0→G6` (1 новый флаг за шаг) и процедуры мгновенного отката. |

Связанные ключевые файлы в репозитории:
- [installer/README.md](../installer/README.md) и `installer/dist/AsiWin-Installer-Dev-arm64.dmg` — нативный macOS SwiftUI установщик **AsiWin Installer (Dev)** (`.app` / `.dmg`, автоопределение Mac/APFS/образов, 6-шаговый мастер, Dry-Run/Live + Dev Trace консоль `⌘⌥D`).
- [specs/hardware_contracts.json](../specs/hardware_contracts.json) и [tools/verify_specs.py](../tools/verify_specs.py) — машиночитаемый SSOT кросс-слойных контрактов и автоматический верификатор (18/18 проверок за ~80 мс, встроен в `check_stack.py`).
- [specs/TEMPLATE_FEATURE_SPEC.md](../specs/TEMPLATE_FEATURE_SPEC.md) — шаблон Spec-First спецификации для любой будущей фичи/драйвера.
- [HARDWARE_SAFETY_RUNBOOK.md](../bringup/HARDWARE_SAFETY_RUNBOOK.md) — пошаговый протокол безопасности L0–L5.
- [reliability_audit_l4_m4.md](../hypervisor/reliability_audit_l4_m4.md) — аудит надёжности EL2 для M2 и M4 Max.
- [acpi_inf_consistency_report.md](../drivers/acpi_inf_consistency_report.md) — аудит согласованности ACPI ↔ INF ↔ BCD.
- [wdk_build_manifest.json](file:///Volumes/w11-dev/drivers-build/wdk-signed/wdk_build_manifest.json) — манифест SHA-256 всех 7 подписанных драйверов + `AppleAgxVkIcd.dll`.

---

## 4. Быстрые команды (Quick Reference)

```bash
# 1. Активировать окружение (подключает /Volumes/w11-dev и правильный PATH)
source tools/env.sh

# 2. Прогнать все 27 регрессионных проверок (Tier 1 + Tier 2)
.venv/bin/python tools/check_stack.py

# 3. Загрузить наш EL2 гипервизор unified-m1n1-win на M2 Air по USB-C (RAM-only)
.venv/bin/python bringup/m2_live_l2.py chainload

# 4. Запустить Windows 11 Setup с полным L4-стеком (flags=0xF: PCIe + xHCI + ANS2 + MTP)
.venv/bin/python bringup/m2_live_l2.py boot-uefi \
  --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd \
  --winram /Volumes/w11-dev/images/winram-l4-signed.img --reuse-winram \
  --flags 0xF --timeout 60 --label l4-full

# 5. Безопасный выход из гостя обратно в m1n1 proxy (сохраняет MTP/SMC RTKit для быстрого рестарта)
.venv/bin/python bringup/m2_live_l2.py exit-guest

# 6. Чистая холодная перезагрузка M2 обратно в m1n1 (с полным quiesce xHCI/MTP/ANS2)
.venv/bin/python bringup/m2_live_l2.py cold-reboot

# 7. Живая read-only инспекция регистров Windows + 30-битный скриншот экрана (hw30)
.venv/bin/python bringup/m2_win_inspect.py \
  --hw30 --fb-addr 0xbe18b0000 --fb-out /Volumes/w11-dev/runs/m2_hw30.png
```

---

## 5. Строгие правила аппаратной безопасности (Zero-Data-Loss)

> [!CAUTION]
> Нарушение любого из правил ниже способно повредить пользовательский том macOS, NVRAM или PMU. Все скрипты в `bringup/` принудительно проверяют эти инварианты на уровне кода.

1. **Никогда не записывать в macOS APFS, NVRAM или PMU без явного запроса и подтверждённого бэкапа.**
   - На этапах L1–L3 загрузка выполняется **исключительно в RAM** (`winram*.img`), внутренний NVMe в режим записи не переводится.
   - Перед любыми операциями с разделами на реальном Mac обязательны: полный бэкап Time Machine, проверенный ключ FileVault Recovery Key и второй Mac для DFU **Revive** (никогда не **Restore**!).
2. **Жёсткий запрет на импорт `m1n1.setup` и `m1n1.hw.pmu` в любых Python-инструментах.**
   - Импорт `m1n1.setup` автоматически выполняет `PMU(u).reset_panic_counter()` (запись по шине SPMI в PMU!).
   - Во всех живых скриптах (`asiwin_tether.py`, `m2_live_l2.py`, `m2_win_inspect.py`) стоят жёсткие проверки:
     ```python
     assert "m1n1.setup" not in sys.modules
     assert "m1n1.hw.pmu" not in sys.modules
     ```
3. **Защита отладочного порта USB-C Порт 0 (`usb-drd0`).**
   - `hv_win_xhci.c` всегда удерживает `skip_mask |= 1u | (1u << (uartproxy_iodev - IODEV_USB0))`, чтобы `dart-usb0` никогда не переходил в bypass во время активного USB-C tether. Внешние устройства подключаются строго в **Порт 1** (`XHC1`).
4. **Чистый shutdown контроллеров перед перезагрузкой (`P_REBOOT`).**
   - Перед вызовом `reboot()` гипервизор обязан выполнить `hv_win_xhci_quiesce()`, `hv_win_mtp_shutdown()` и `hv_win_ans_quiesce()` (`30726f9`, `d108569`), иначе активный DMA/IOP ломает тёплый перезапуск iBoot и откатывает загрузку в macOS.
5. **Изоляция тяжёлых образов и сборок.**
   - Все виртуальные диски, сборки EDK2/QEMU/m1n1 и логи хранятся в APFS sparsebundle `/Volumes/w11-dev` на внешнем Samsung SSD с CoW-клонами (`cp -c`); базовые образы (`winram.img`, `win11-arm64-installed.qcow2`) никогда не изменяются на месте.
