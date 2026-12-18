# Прогноз отказов на реальном M2 Air, FMEA и Playbook восстановления (`M2_FAILURE_FORECAST_FMEA`)

> [!NOTE]
> **Исторический инженерный срез M2 / Wave 1–31 (декабрь 2026); актуальный статус M4+M2 Wave 11–13 (`HEAD f107c09`) см. в [../README.md](../README.md), [README.md](README.md) и [ARCHITECTURE.md](ARCHITECTURE.md).**

Инженерный анализ видов и последствий отказов (**FMEA**), дерево отказов (**Fault Tree**), поэтапный регламент безопасного запуска (**Gates G0 → G6**) и справочник экстренного восстановления для нативного порта **Windows 11 ARM64 на Apple Silicon** — целевой живой стенд **MacBook Air 13" M2 (`Mac14,2` / `T8112` / `J413`, S/N `<M2_SERIAL>`)** с учётом переноса уроков на **MacBook Pro 16" M4 Max (`Mac16,5` / `T6041`)**.

> [!IMPORTANT]
> **Главный принцип безопасности стенда:**
> 1. **Нулевой риск для macOS APFS:** все процедуры восстановления и отката работают либо в RAM (`m1n1` proxy), либо строго внутри изолированных разделов `WINESP` (260 МБ FAT32) и `WIN11` (45–50 ГБ NTFS). Ни одна команда не модифицирует `Apple_APFS`, `Apple_APFS_ISC`, `Apple_APFS_Recovery`, NVRAM или PMU.
> 2. **Правило одного флага:** на живом M2 Air запрещено включать одновременно более одного нового флага гипервизора / ACPI `_STA=0x0F` / нового драйвера.
> 3. **Защита Port 0 tether:** USB-C Порт 0 (ближайший к MagSafe) является единственным каналом аварийной диагностики и восстановления без DFU; любая активация `XHC0` или `ATC0` на Порте 0 при живой отладке запрещена.

> [!TIP]
> ### Статус закрытия Top-5 офлайн-рисков (Wave 4 — ВСЕ 5 ЗАКРЫТЫ)
> Все 5 критических/высоких дефектов кода, выявленных при аудите (раздел 5), **исправлены, пересобраны и подписаны WDK, а их инварианты машинно верифицируются Tier 0 гейтом [`tools/verify_specs.py`](../tools/verify_specs.py) (`18/18 PASS`)**:
> 1. **S0ix / D3 (`FM-07`, `FM-08`) — ЗАКРЫТО:** `AsiVhfStopAll`/`VhfDelete` перенесены строго в `ReleaseHardware` (запрещены в `D0Exit`/`D0ExitPreIrq`); `hv_win_psci.c` в `hw_system_quiesce()` вызывает `hv_win_xhci_suspend_soft()` (без деструктивного `xHCI HCRST`); `AppleWlanBt` восстанавливает прошивку в `D0Entry`.
> 2. **`AppleAudio` (`FM-09`) — ЗАКРЫТО:** `SafetyWatchdogTimer` переведён на `WdfExecutionLevelPassive` (плюс passive emergency-mute work item); `AppleAudio_OpenSpbI2cTargets()` открывает SPB I2C-цели через `RESOURCE_HUB_CREATE_PATH_FROM_ID` + `WdfIoTargetOpen` с сохранением fail-closed защиты (`apple_sn012776_lock_unready_array` / `emergency_muted`).
> 3. **`AppleAgx` (`FM-04`, `FM-16`) — ЗАКРЫТО:** VSync-уведомление переведено на `DxgkCbSynchronizeExecution` (DIRQL), согласованы форматы `DcpPixelFormat`, исправлена база DRAM M2 (`0x800000000ULL`).
> 4. **EL2 Stage-2 MMIO + Port 0 `ATC0` + SPI-карта (`FM-05`, `FM-12`, `FM-20`) — ЗАКРЫТО:** добавлены строго opt-in флаги Stage-2 MMIO (`0x80` Power, `0x100` Audio, `0x200` Camera, `0x400` ExtDP Port 1) с аппаратным hard-refusal Порта 0 (`hv_win_ext_dp_addr_allowed` + `--enable-atc0-unsafe` в `acpi/src/main.c`), а `AGX0` (`714`) и `CAM0` (`715`) ремапнуты вне окон PCIe MSI во всех 7 профилях SoC (`0` коллизий).
> 5. **SMBIOS UUID + Windows Hello fTPM + пути прошивок (`FM-10`, `FM-11`, `FM-14`, `FM-19`) — ЗАКРЫТО:** `m2_live_l2.py` пробрасывает `/serial-number` из ADT в `guest.dts`; EL2 CRB fTPM 2.0 расширен до 15 команд для Windows Hello PIN (`TPM2_CreatePrimary`, `TPM2_ReadPublic`, `TPM2_NV_ReadPublic`, `TPM2_StartAuthSession`, `TPM2_EvictControl`); унифицированы пути `AppleFirmware\` / `4388c2`, а для 1-командного read-only сбора прошивок на M2 добавлен [`bringup/m2_extract_and_stage.py`](../bringup/m2_extract_and_stage.py).

---

## 1. Ретроспектива уроков с реального M2 Air (`Mac14,2` / `<M2_SERIAL>`)

Опыт живого bring-up на реальном кремнии M2 (см. полный post-mortem в [PROBLEMS_AND_SOLUTIONS.md](../docs/PROBLEMS_AND_SOLUTIONS.md)) показал устойчивую закономерность: **100% зелёных хост-тестов (`27/27 PASS` в `check_stack.py`) и чистая загрузка в QEMU не гарантируют прохождения реального кремния с первой попытки**.

### 1.1 Почему возникали прошлые сбои: разрыв «Host/QEMU ↔ Реальный кремний»

| Прошлый сбой на M2 | Почему не поймали хост-тесты / QEMU | Реальная первопричина на железе |
|---|---|---|
| **VA vs PA 16 KiB в `AppleAns` (падение в 75% загрузок, `FailStage=11`)** | На хосте и в единичных прогонах аллокатор случайно выравнивал буфер или мок не проверял 14-битный физический адрес (`PA & 0x3FFF`). | Windows ARM64 использует страницы **4 KiB (12 бит)**, тогда как Apple ANS2 NVMMU требует **16 KiB (14 бит) физического выравнивания**. Совпадение VA и PA гарантировано только в младших 12 битах → 3 из 4 загрузок падали. |
| **`storport.sys` отклонял `StorPortGetDeviceBase` (`InterfaceTypeUndefined`)** | Хост-тесты вызывали `appleans` core напрямую, минуя бинарный inbox-драйвер Microsoft `storport.sys`. | Дизассемблирование живого `storport.sys` (`RVA 0x6802c..0x680a4`) из RAM M2 выявило жёсткую проверку `AdapterInterfaceType == PNPBus (15)` / `ACPIBus (17)` + обязательный ключ `Parameters\PnpInterface`. |
| **`AppleInput` `Code 31 / 0xC00000BB` и WinPE `VHF` `0xC0000494`** | Host-тесты тестировали парсеры HID/MTP без реального WDF/KMDF и без урезанного WinPE `boot.wim`. | В ARM64 KMDF запрещён `WDF_TIMER_CONFIG_INIT_PERIODIC` с `WdfExecutionLevelPassive`; а в `boot.wim` отсутствовала связка `hidvhf.inf -> MsHidKmdf.inf / mshidkmdf.sys`. |
| **8 FPS `bhl` и 30-битная инверсия цветов (`x2r10g10b10`)** | В QEMU framebuffer — 32-битный `BGRX8`, и полоса копирования не критична; реальный Retina DCP — 30-битный `2560×1664`. | Построчное сканирование малым окном (128 строк/тик) резало частоту до ~8 FPS; потребовался lock-free SWAR full-frame блиттер (`0xc15`) с лимитом 576 грязных строк/тик на 60 Гц. |
| **`PEP0` OOB / неподключённые MMIO окна / `dart-apcie0` без `clock-gates`** | Моки MMIO возвращают `0` при чтении за границей или с несмонтированных адресов; `IODeviceTree` M2 отличается от M1/M4. | На реальном кремнии обращение к немаппированному в Stage-2 адресу вызывает немедленный синхронный `Stage-2 Data Abort (EC=0x24)`, а на нетактированном блоке PMGR — `SError` / зависание шины. |
| **24B vs 32B escape ABI (`asi_agx_escape_hdr_t`)** | Раздельная компиляция user-mode и kernel-mode с разными структурами/упаковкой до сквозного теста KMD↔ICD. | Несовпадение размера заголовка `DxgkDdiEscape` (24B vs 32B) приводит к немедленному `STATUS_BUFFER_TOO_SMALL` / `ASI_AGX_ERR_BAD_MAGIC` при первом вызове `D3DKMTEscape`. |
| **Зависание `RTKIT_EP_OSLOG`, `iovad_init < 32 MiB`, `P_REBOOT` без quiesce IOP** | В эмуляторах нет настоящих прошивок RTKit (`tpmtfw`, `ANS2`, `SMC`) и нет iBoot watchdog. | Реальные сопроцессоры Apple RTKit жёстко проверяют выравнивание DVA (`SZ_32M`), синхронно ждут буфер `OSLOG` и при резком ресете без quiesce роняют iBoot в fallback на macOS. |

### 1.2 Прогнозируемые классы отказов на следующих этапах (Wave 2/3 → Live M2)

Экстраполируя прошлые инциденты на новые неподтверждённые на железе слои (постоянная установка на `WIN11`, 7 драйверов, `TPM2`, `AGX0`, `PEP0/SMC0`, `Audio`, `Wi-Fi/BT`, `Camera`, `DP Alt-Mode`, `S0ix`, Windows Update, Vulkan/DXVK), следует ожидать **шесть системных классов ошибок**:

1. **Класс I — Разрыв Stage-2 MMIO / DART / SART между ACPI и EL2:** включение `_STA=0x0F` в DSDT для нового устройства без соответствующего `hv_map_hw_mmio()` / DART-bypass в `unified-m1n1-win/src/hv/hv.c`.
2. **Класс II — Нарушения контрактов IRQL и PnP/Power ядра Windows ARM64:** вызовы WDDM/KMDF/VHF/SPB API на неверном IRQL (`DISPATCH_LEVEL` вместо `DIRQL` или `PASSIVE_LEVEL`) или удаление дочерних PDO внутри `D0Exit` (дедлок `BugCheck 0x9F`).
3. **Класс III — Конфликт владения железом между EL2 и Windows:** двойная конвертация framebuffer (`EL2 shadow 0xc15` + `AppleAgx X2R10G10B10`), сброс `xHCI HCRST` гипервизором за спиной `USBXHCI.SYS`, сброс `ATC0` на Порте 0 debug tether.
4. **Класс IV — Расхождение путей, имён и доступности блобов прошивок:** несовпадение директорий (`\drivers\brcm\` vs `\drivers\AppleFirmware\`), недоступность запечатанных в macOS Preboot ISP-блобов, неверная ревизия чипа (`4388a2` vs `4388c2`).
5. **Класс V — Частичная реализация спецификаций (TPM 2.0, WDDM 3D, ACPI `_LPI`, EDID):** прохождение базового probe, но падение при реальном сценарии ОС (Windows Hello PIN, BitLocker, первый draw call DXVK, hotplug внешнего монитора).
6. **Класс VI — Деструктивное влияние Windows Update, локализации и смены идентичности:** сброс `hypervisorlaunchtype=Off`, включение VBS/HVCI, сбой `AsiWinBootGuard` на локализованной RU-RU Windows, потеря активации при смене SMBIOS UUID между tether и `ASIBOOT0`.

---

## 2. Дерево отказов (Fault Tree) живого Bring-Up M2 Air

```mermaid
flowchart TD
    TOP["Критический инцидент на живом M2 Air"]

    TOP --> C1["Потеря загрузки / BSOD (Фазы A-B)"]
    TOP --> C2["Физический риск железу / потеря tether (Фаза B)"]
    TOP --> C3["Деградация 3D / ОС / Windows Update (Фаза C)"]

    C1 --> A1["Stage-2 Data Abort EC=0x24: нет MMIO в hv.c (FM-05)"]
    C1 --> A2["ANS2 ExitBootServices / 4Kn GPT -> 0x7B (FM-01, FM-02)"]
    C1 --> A3["ACPI 0xA5: S0ix FADT без _LPI / ATC0..1 (FM-03)"]
    C1 --> A4["D3/S0ix Deadlock 0x9F: AppleInput VhfDelete + xHCI HCRST (FM-07, FM-08)"]
    C1 --> A5["WDDM IRQL 0x119: DxgkCbNotifyInterrupt из KDPC (FM-04)"]

    C2 --> B1["Риск динамикам SN012776: пустые I2cTargets + SPB на DISPATCH_LEVEL (FM-09)"]
    C2 --> B2["Обрыв USB-C Port 0 tether: ATC0 power_down на 0x382A90000 (FM-12)"]
    C2 --> B3["Перегрев M2 Air: отказ SMC0 + 100% PEP turbo (FM-13)"]

    C3 --> D1["Тёмный/искажённый экран: двойная 10-bit конвертация или нет EDID (FM-04, FM-20)"]
    C3 --> D2["Отказ Vulkan/DXVK/TDR 0x116: AGX0=0, M4 PA base, нет BO backing (FM-15, FM-16)"]
    C3 --> D3["Сбой Windows Update / RU-RU bcdedit / смена SMBIOS UUID (FM-17, FM-18, FM-19)"]
    C3 --> D4["Нет сети/камеры/Hello PIN: путь brcm, Preboot ISP, 9 команд fTPM (FM-10, FM-11, FM-14)"]
```

---

## 3. FMEA: Топ-20 прогнозируемых сценариев сбоев на живом M2 Air

### Шкала оценок FMEA
- **Severity (S, 1–10):** `1–3` косметический/функциональная деградация; `4–6` отказ подсистемы без потери ОС; `7–8` BSOD / невозможность загрузки Windows; `9` потеря канала отладки / риск активации / риск раздела `WIN11`; `10` риск повреждения железа (динамики/перегрев) или риск данным.
- **Occurrence (O, 1–10):** `1–3` маловероятно; `4–6` вероятно при включении нового флага; `7–8` высоковероятно на текущей ревизии; `9–10` почти гарантировано на текущей кодовой базе до исправления.
- **Detection (D, 1–10):** `1–2` ловится мгновенно хост-тестами/UART-логом; `3–5` проявляется при старте ОС/драйвера; `6–8` проявляется только под нагрузкой/в сне/после WU; `9–10` скрытый отказ до физического инцидента.
- **RPN = S × O × D** (максимум 1000). Порог **CRITICAL ≥ 250**, **HIGH 120–249**, **MEDIUM < 120**.

### 3.1 Сводная FMEA-таблица (отсортирована по фазам A → B → C)

| ID | Фаза | Сценарий отказа (Failure Mode) | S | O | D | **RPN** | Приоритет |
|---|---|---|---:|---:|---:|---:|---|
| **FM-05** | A | Stage-2 Data Abort (`EC=0x24`) при включении `PEP0`/`SMC0`/`AUD0`/`CAM0`/`ATC0..1` без маппинга MMIO в `hv.c` | 8 | 10 | 3 | **240** | 🔴 HIGH |
| **FM-04** | A | Коллизия `AGX0._STA=0x0F` GOP→KMDOD: двойная 10-bit конвертация + `DxgkCbNotifyInterrupt` на `DISPATCH_LEVEL` | 8 | 9 | 4 | **288** | 🔥 CRITICAL |
| **FM-03** | A | `0xA5 ACPI_BIOS_ERROR` при включении `--enable-s0ix` / `_LPI` или `--enable-dp-altmode` | 8 | 6 | 3 | **144** | 🟠 HIGH |
| **FM-01** | A | Выход из `ExitBootServices()` с активной/зависшей очередью ANS2 в `AppleAnsDxe` | 8 | 4 | 4 | **128** | 🟠 HIGH |
| **FM-02** | A | Несовпадение 4Kn сектора (4096 B) / GPT / `WINESP` vs Apple EFI при установке на `WIN11` | 9 | 4 | 4 | **144** | 🟠 HIGH |
| **FM-06** | A | Нарушение потолка RAM `0xBD0000000` / неполное SART-окно при `--ram-gb 8..12` | 7 | 3 | 3 | **63** | 🟡 MEDIUM |
| **FM-09** | B | Риск повреждения динамиков (`SN012776`) в `AppleAudio`: пустые `I2cTargets[]` + SPB IOCTL на `DISPATCH_LEVEL` | 10 | 9 | 6 | **540** | 🔥 CRITICAL |
| **FM-12** | B | Обрыв USB-C Port 0 debug tether из-за `ATC0` `apple_atc_phy_power_down()` на `0x382A90000` | 9 | 9 | 4 | **324** | 🔥 CRITICAL |
| **FM-07** | B | `BugCheck 0x9F` deadlock при S0ix/D3 в `AppleInput` (`VhfDelete` в `D0Exit`) + `xHCI HCRST` в `hv_win_psci.c` | 8 | 9 | 5 | **360** | 🔥 CRITICAL |
| **FM-10** | B | `AppleWlanBt`: несовпадение пути `\drivers\brcm\` vs `\drivers\AppleFirmware\` + конфликт INF для BT `DEV_5F71` | 5 | 10 | 3 | **150** | 🟠 HIGH |
| **FM-13** | B | Тепловой разгон / перегрев M2 Air при отказе `SMC0` и удержании 100% turbo таймером `PEP0` | 9 | 5 | 7 | **315** | 🔥 CRITICAL |
| **FM-08** | B | Сбой выхода из D3/S0ix в `AppleAns` (`ScsiRestartAdapter`) и `AppleWlanBt` (`FwReady=FALSE` без reload) | 7 | 7 | 5 | **245** | 🔴 HIGH |
| **FM-11** | B | Отсутствие/повреждение блобов `AppleISP` (`isp-fw.bin` / `setfile` за SIP/Preboot) + нет DMFT | 4 | 9 | 3 | **108** | 🟡 MEDIUM |
| **FM-14** | B | Неполнота EL2 CRB fTPM 2.0 (9 команд): сбой Windows Hello PIN / BitLocker (`TPM_RC_COMMAND_CODE`) | 6 | 9 | 4 | **216** | 🔴 HIGH |
| **FM-16** | C | TDR-зависание GPU (`0x116`) / UAT fault при первых 3D-буферах Honeykrisp (M4 PA base + `platform=NULL` + `VirtualAlloc`) | 7 | 9 | 5 | **315** | 🔥 CRITICAL |
| **FM-18** | C | Сброс `hypervisorlaunchtype=Off` / включение VBS/HVCI или `testsigning=Off` после Windows Update (CU/FU) | 8 | 7 | 5 | **280** | 🔥 CRITICAL |
| **FM-19** | C | Потеря активации Windows 11 / NGC при смене SMBIOS UUID (tether `m2_live_l2.py` без `/serial-number` vs `ASIBOOT0`) | 6 | 9 | 6 | **324** | 🔥 CRITICAL |
| **FM-20** | C | Чёрный экран на внешнем мониторе DP 1.4 (`ATC1` `port_index=0u`, один `g_ActiveAtcCtx`, нет EDID в KMDOD) | 5 | 9 | 4 | **180** | 🟠 HIGH |
| **FM-15** | C | Загрузка `AppleAgxVkIcd.dll` при `AGX0._STA=0` → отказ `vkCreateInstance` / падение DXVK/Steam | 5 | 7 | 3 | **105** | 🟡 MEDIUM |
| **FM-17** | C | Локализованный `bcdedit` / `schtasks` / кодировка в RU-RU Windows 11 внутри `AsiWinBootGuard` и скриптов | 6 | 5 | 5 | **150** | 🟠 HIGH |

---

### 3.2 Детальные инженерные карточки по всем 20 сценариям

#### Фаза A — Загрузка / EL2 / UEFI / `AppleAnsDxe`

##### FM-01 — Выход из `ExitBootServices()` с активной или зависшей очередью ANS2 (`RPN = 128`, S=8, O=4, D=4)
- **Механизм:** В [AppleAnsDxe.c:492-523](../firmware/AsiWinPkg/Drivers/AppleAnsDxe/AppleAnsDxe.c#L492-L523) `AnsExitBootServicesNotify()` отправляет `DELETE_SQ(1)`, `DELETE_CQ(1)`, `CC.SHN=1` и `CC.EN=0`, но игнорирует возвращаемые коды ошибок `(VOID)`. Если во время передачи управления от `winload.efi` остаётся невычитанный CQE или `ANS2` не успевает завершить `CSTS.SHST_DONE` / `CSTS.RDY=0`, то при старте `AppleAns.sys` контроллер находится в полувыключенном состоянии с активными старыми адресами UEFI-очередей (память которых уже переразмечена ядром Windows → DMA corruption или сбой `ans_nvme_enable`).
- **Симптом / BSOD / маркер:** `BugCheck 0x7B (INACCESSIBLE_BOOT_DEVICE)` через 5–15 с после спиннера загрузки; в UART: `[ANS2] Command timeout (admin=1 op=0x0)` перед `ExitBootServices`; в RAM (`g_ans_diag[16]`): `g_ans_diag[12] = 7` (`ans_nvme_enable` fail) или `g_ans_diag[13] != 0xDE71CE55`.
- **Превентивный инвариант:** Перед `AnsCtrlShutdown()` выполнять принудительный `FlushBlocks`, дожидаться `CSTS.RDY == 0` с повторным сбросом и проверять `BOOT_STATUS == 0xDE71CE55`; в `AppleAns.sys` перед `ans_nvme_enable()` гарантированно делать `ans_nvme_disable()` при `CC.EN == 1`.
- **Автовосстановление / безопасная деградация:** `hv_win_ans_init()` уже выполняет `clear32(NVME_CC, NVME_CC_EN)` на старте сессии; в `AppleAns.sys` `sp_hw_init_internal()` сбрасывает `a->Ctrl.faulted = false` и переходит в `ans_nvme_disable()` при ошибке.
- **Восстановление (1–2 команды, безопасно для macOS):**
  ```bash
  # 1. Полный аппаратный quiesce ANS2 (CC.SHN=1 -> rtkit_sleep -> pmgr_reset) и холодный ребут в m1n1:
  .venv/bin/python bringup/m2_live_l2.py cold-reboot
  # 2. Загрузка в WinPE RAM-only (без --ans-uefi) для диагностики без участия AppleAnsDxe:
  .venv/bin/python bringup/m2_live_l2.py chainload && \
  .venv/bin/python bringup/m2_live_l2.py boot-uefi --winram /Volumes/w11-dev/images/winram-l4-signed.img --flags 0xF --timeout 60 --label recover-ans
  ```

##### FM-02 — Несовпадение 4Kn сектора (4096 B) / GPT / `WINESP` vs Apple EFI при установке на `WIN11` (`RPN = 144`, S=9, O=4, D=4)
- **Механизм:** Внутренний Apple SSD имеет аппаратный размер сектора **4096 байт (4Kn)** (`Ans->BlockSize == 4096`). Попытка форматировать `WINESP` в FAT32 объёмом `< 260 МБ` на 4Kn-диске падает (FAT32 требует ≥ 65 525 кластеров × 4 KiB ≈ 256 МиБ), либо `bcdboot` по ошибке ставит загрузчик в системный Apple `EFI` вместо `WINESP`, либо Windows Setup в GUI пытается создать MSR/Recovery поверх смежных разделов.
- **Симптом / BSOD / маркер:** В `diskpart`: `The volume size is too small` при `format quick fs=fat32`; в `bcdboot`: `BFSVC Error: Failed to validate boot manager checksum`; при загрузке: UEFI не находит `\EFI\Microsoft\Boot\bootmgfw.efi` (`BdsDxe: failed to load Boot0001`).
- **Превентивный инвариант:** Создавать `WINESP` строго размером **≥ 300 МБ** (`create partition efi size=300` — запас выше 260 МБ для 4Kn FAT32!), выполнять установку строго через `dism /Apply-Image` + `bcdboot W:\Windows /s S: /f UEFI` с явной проверкой `list partition` (никогда `clean` на `disk 0`!).
- **Автовосстановление / безопасная деградация:** `AppleAnsDxe` публикует реальный `BlockSize = 4096` из `Identify Namespace (LBADS=12)`, предотвращая несовпадение геометрии между UEFI и `AppleAns.sys`.
- **Восстановление (1–2 команды):**
  ```cmd
  REM В WinPE (Shift+F10): пересоздать ТОЛЬКО WINESP (минимум 300 МБ для 4Kn) и перезаписать загрузчик:
  bcdboot W:\Windows /s S: /f UEFI /l en-US
  bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} testsigning on && bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} hypervisorlaunchtype off
  ```
  *(Если нужно полностью убрать `WINESP`/`WIN11`: загрузиться в macOS → Disk Utility → удалить `WINESP`/`WIN11` кнопкой `-` — APFS расширится обратно без потерь.)*

##### FM-03 — `0xA5 ACPI_BIOS_ERROR` при включении `--enable-s0ix` / `_LPI` или `--enable-dp-altmode` (`RPN = 144`, S=8, O=6, D=3)
- **Механизм:** В [AsiWinAcpiDxe.c:697, 755](../firmware/AsiWinPkg/Drivers/AsiWinAcpiDxe/AsiWinAcpiDxe.c#L697) FADT генерируется динамически в рантайме из `Topo`, а DSDT загружается как предкомпилированный AML-блоб `DsdtT8112.asl` из FV! Если включить `FADT.LOW_POWER_S0_IDLE_CAPABLE` (`bit 21`) без перегенерации `DsdtT8112.asl` с объектами `_LPI` (или если `_LPI` в [dsdt_gen.c:103-137](../acpi/src/dsdt_gen.c#L103-L137) объявляет `FFixedHW` state `0x00010001`, а `PEP0` отсутствует / возвращает конфликтные idle-состояния), либо если `ATC0`/`ATC1` включены с перекрывающимися ресурсами, `acpi.sys` падает на старте.
- **Симптом / BSOD / маркер:** Синий экран на самом раннем этапе ядра: `BugCheck 0xA5 (ACPI_BIOS_ERROR)` (Arg1 = `0x00000011` / `0x0000000D` / `0x00000003`); `m2_win_inspect.py --no-fb` находит `0xA5` в стеке `SP_EL1`, `ELR` внутри `acpi.sys`.
- **Превентивный инвариант:** Всегда синхронизировать FADT и `DsdtT8112.asl` одним прогоном `make -C acpi emit test` + `build_uefi.sh`, валидировать `iasl -d` и `verify_acpi.py --expect-s0ix`; в базовой сборке `ASI_WIN_EFI-t8112-hvc.fd` держать `enable_s0ix = false` и `ATC0/ATC1 _STA = 0x00` до прохождения Gate G5/G6.
- **Автовосстановление / безопасная деградация:** Базовый профиль `t8112-8c` в [profiles.c:320-432](../acpi/src/profiles.c#L320-L432) по умолчанию держит `enable_s0ix = false` и `ATC0/ATC1 .enabled = 0`.
- **Восстановление (1–2 команды):**
  ```bash
  # Откатиться на эталонный ASI_WIN_EFI-t8112-hvc.fd без экспериментальных S0ix/ATC флагов (RAM-only):
  .venv/bin/python bringup/m2_live_l2.py exit-guest
  .venv/bin/python bringup/m2_live_l2.py boot-uefi --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd --flags 0xF --timeout 60 --label acpi-rollback
  ```

##### FM-04 — Коллизия `AGX0._STA=0x0F` при первом переключении GOP → `AppleAgx.sys` KMDOD (`RPN = 288`, S=8, O=9, D=4)
- **Механизм (подтверждено кодом!):**
  1. [AppleAgx.inf:75](../drivers/apple-agx/win/AppleAgx.inf#L75) и [agx_kmdod.c:366](../drivers/apple-agx/win/agx_kmdod.c#L366) по умолчанию выставляют `PanelFormat = DCP_FMT_X2R10G10B10 (1)`. При загрузке через `m2_live_l2.py` без `--direct-fb` активен EL2 shadow-блиттер (`0xc15`), и `PostDisplayInfo.PhysicAddress` указывает на **8-битный `BGRX8` буфер `0xBD0000000`**. `AppleAgx.sys` пишет 10-битные пиксели в 8-битный shadow-буфер → EL2 конвертирует их второй раз → искажённый кислотный экран.
  2. [agx_kmdod.c:229-260](../drivers/apple-agx/win/agx_kmdod.c#L229-L260) вызывает `DxgkCbNotifyInterrupt()` прямо внутри `AgxKmdodVsyncTimerDpc` (таймерный `KDPC` на **`DISPATCH_LEVEL`**) вместо `DxgkCbSynchronizeExecution` (**`DIRQL`**) — прямое нарушение контракта WDDM, ведущее к `BugCheck 0x119 (VIDEO_SCHEDULER_INTERNAL_ERROR)` или `0xA`/`0xD1` сразу после включения VSync.
- **Симптом / BSOD / маркер:** Искажённые полосатые/кислотные цвета сразу после исчезновения логотипа загрузки (при входе в DWM), либо мгновенный `BugCheck 0x119` / `0xA` в `dxgkrnl.sys` при первом `AgxDdiControlInterrupt(VSYNC, TRUE)`. В `m2_win_inspect.py --hw30`: пиксели двойной конвертации или стек в `dxgkrnl!DxgkCbNotifyInterrupt`.
- **Превентивный инвариант:**
  - До фикса `AgxKmdodVsyncTimerDpc` (обёртка в `DxgkCbSynchronizeExecution`) отключить таймерный VSync (`EnableVsyncPacing = 0` в реестре) и/или синхронизировать режим буфера: либо `--direct-fb` (тогда `PostDisplayInfo.PhysicAddress == 0xBE18B0000` реальный 30-битный DCP и `DcpPixelFormat = 1`), либо при активном `0xc15` shadow FB задать `DcpPixelFormat = 0` (`BGRX8`).
- **Автовосстановление / безопасная деградация:** Если `AGX0._STA == 0x00`, Windows автоматически остаётся на проверенном `BasicDisplay.sys` + 60 Гц EL2 shadow-блиттере.
- **Восстановление (1–2 команды):**
  ```bash
  # Способ 1 (без правки диска): загрузка с флагом --direct-fb (если виновата двойная конвертация) или откатить DSDT к AGX0._STA=0:
  .venv/bin/python bringup/m2_live_l2.py exit-guest
  .venv/bin/python bringup/m2_live_l2.py boot-uefi --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd --flags 0xF --timeout 60 --label agx-safe-fallback
  ```

##### FM-05 — Stage-2 Data Abort (`EC=0x24`) при включении `PEP0`/`SMC0`/`AUD0`/`CAM0`/`UCM0`/`ATC0..1` (`RPN = 240`, S=8, O=10, D=3)
- **Механизм (подтверждено кодом!):** В `src/hv/hv.c:391-520` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) функция `hv_win_init()` маппит в Stage-2 ТОЛЬКО 6 подсистем (`PCIE`, `XHCI`, `ANS`, `MTP`, `AGX`, `TPM`) + `UART0`/`MSI`. Физические MMIO-банки `PEP0` (`0x210E00000`, `0x211E00000`), `SMC0` (`0x23E400000` + SRAM `0x23E050000`), `AUD0` (`0x238200000`, `0x238400000`), `UCM0` (`0x235010000`), `CAM0` (`0x22A000000`, `0x23B700000`, `0x23C260000`, `0x23C300000`) и `ATC0/ATC1` (`0x382A90000`, `0x502A90000`) **НЕ МАППЯТСЯ** в Stage-2! Включение `_STA=0x0F` для любого из них в DSDT приведёт к немедленному Stage-2 Translation Fault при первом `READ_REGISTER_ULONG` внутри `PrepareHardware`.
- **Симптом / BSOD / маркер:** Мгновенная остановка гостя и выброс в USB-C proxy: `[L2b-EXC] ESR=... (EC=0x24) FAR=0x210e00000` (или `0x23e408114` / `0x238200000` / `0x382a90000`).
- **Превентивный инвариант:** Ни одно устройство не переводится в `_STA=0x0F` в `DsdtT8112.asl` до тех пор, пока в `hv_win_init()` не добавлен и не проверен соответствующий `hv_map_hw_mmio()` (включая SMC SRAM `0x23E050000`, PMGR power-on доменов и DART для Audio/ISP!).
- **Автовосстановление / безопасная деградация:** В текущей сборке `profiles.c` все 7 перечисленных устройств имеют `.enabled = 0u` (`_STA=0x00`), поэтому базовый образ `ASI_WIN_EFI-t8112-hvc.fd` защищён.
- **Восстановление (1–2 команды):**
  ```bash
  # Немедленный выход из остановленного гостя и перезапуск со стабильным DSDT (_STA=0 на немаппированных узлах):
  .venv/bin/python bringup/m2_live_l2.py exit-guest
  .venv/bin/python bringup/m2_live_l2.py boot-uefi --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd --flags 0xF --timeout 60 --label mmio-safe
  ```

##### FM-06 — Нарушение потолка DRAM `0xBD0000000` или SART-границ при расширении `--ram-gb` (`RPN = 63`, S=7, O=3, D=3)
- **Механизм:** В [m2_live_l2.py:358-376](../bringup/m2_live_l2.py#L358-L376) жёстко задан потолок `ceiling_pa = 0xBD0000000` (ниже shadow FB `0xBD0000000`, `tpmtfw` `0xBD2000000`, TZ0 `0xBDE568000`). При `--ram-gb 12` с `winram.img` (`0x880000000 + 12 GiB = 0xB80000000`, +701 MiB = `0xBABC00000`) на 16 ГБ M2 запас есть, но на 8 ГБ MacBook Air (`phys_end = 0xA00000000`) любые `--ram-gb > 4` выйдут за физическую DRAM и вызовут SError; кроме того `hv_win_ans_init(0, 0)` открывает SART по `cur_boot_args.mem_size`, а не по гостевому размеру, что хорошо, но при ручном изменении `guest_ram_base` в будущем нужно проверять `SART-allow`.
- **Симптом / BSOD / маркер:** `[L2b] ERROR: --ram-gb ... exceeds safe DRAM ceiling`, либо на 8 ГБ машине мгновенный `EXC.SERROR` при `compressed_writemem`.
- **Превентивный инвариант:** Вычислять `ceiling_pa = min(0xBD0000000, ba.phys_base + ba.mem_size - 0x40000000)` динамически из `u.ba`; начинать установку на `WIN11` со стабильного `--ram-gb 4` или `--ram-gb 8` (на 16 ГБ M2).
- **Автовосстановление / безопасная деградация:** `m2_live_l2.py` уже проверяет `guest_ram_base + guest_ram_size > ceiling_pa` до вызова `hv_start()`.
- **Восстановление (1–2 команды):**
  ```bash
  .venv/bin/python bringup/m2_live_l2.py boot-uefi --ram-gb 4 --flags 0xF --timeout 60 --label ram-safe
  ```

---

#### Фаза B — Ядро Windows / Драйверы / Безопасность железа

##### FM-07 — `BugCheck 0x9F` deadlock при S0ix/D3 в `AppleInput.sys` + сброс xHCI в `hv_win_psci.c` (`RPN = 360`, S=8, O=9, D=5)
- **Механизм (подтверждено кодом!):**
  1. В [apple_input_kmdf.c:1123-1152](../drivers/apple-input/win/apple_input_kmdf.c#L1123-L1152) функция `AsiEvtDeviceD0ExitPreIrq()` вызывает `AsiVhfStopAll(ctx)` → **`VhfDelete(h, TRUE)`** прямо в обработчике перехода D0→D3! Синхронное удаление дочернего PDO VHF во время `IRP_MN_SET_POWER` блокируется в ожидании PnP-менеджера, который ждёт завершения power-IRP родителя → классический дедлок **`0x9F (DRIVER_POWER_STATE_FAILURE)`**.
  2. В `src/hv/hv_win_psci.c:308` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) `hw_system_quiesce()` вызывает `hv_win_xhci_quiesce()` (`src/hv/hv_win_xhci.c:548` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch))), которая бьёт **`USBCMD.HCRST`** (полный аппаратный сброс xHCI!), тогда как `hv_win_xhci_resume()` не восстанавливает регистры/кольца `USBXHCI.SYS`. А в `src/hv/hv_win_psci.c:203-204` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) любой не-wake AIC IRQ во время S0ix маскируется навсегда (`aic_set_mask(aic_irq, true)`) и не размаскируется при выходе!
- **Симптом / BSOD / маркер:** Через 10 минут (таймаут PnP Power Watchdog) после нажатия «Сон» / закрытия крышки → `BugCheck 0x9F (0x3, ...)` с виновником `AppleInput.sys` или `USBXHCI.SYS`; в UART: `HV WIN PSCI: entering S0ix SYSTEM_SUSPEND` без последующего `resumed cleanly` (либо после `resumed cleanly` «мертвеют» USB/NVMe/Wi-Fi из-за замаскированных AIC IRQ).
- **Превентивный инвариант:** Перенести `AsiVhfStartAll`/`AsiVhfStopAll` строго в `PrepareHardware`/`ReleaseHardware` (в `D0Exit` только гасить `DcPollActive`, маску IRQ и отправлять release-репорты!); в `hv_win_psci.c` сохранять/восстанавливать маску замаскированных IRQ и НЕ бить `USBCMD.HCRST` при S0ix, если `USBXHCI.SYS` держит контроллер в D0/D2.
- **Автовосстановление / безопасная деградация:** Не включать `--enable-s0ix` до прохождения Gate G6; в установленной ОС временно отключить автопереход в сон: `powercfg /change standby-timeout-ac 0 && powercfg /change standby-timeout-dc 0`.
- **Восстановление (1–2 команды):**
  ```bash
  # Если M2 завис в S0ix или на 0x9F — жёсткий аппаратный возврат через cold-reboot (безопасно для APFS):
  .venv/bin/python bringup/m2_live_l2.py cold-reboot
  ```
  ```cmd
  REM Внутри Windows: отключить Modern Standby / сон на время отладки:
  powercfg /change standby-timeout-ac 0 && powercfg /change standby-timeout-dc 0
  ```

##### FM-08 — Сбой выхода из D3 / S0ix в `AppleAns.sys` и `AppleWlanBt.sys` (`RPN = 245`, S=7, O=7, D=5)
- **Механизм (подтверждено кодом!):**
  1. В [apple_wlan_wificx.c:651-668](../drivers/apple-wlan-bt/win/apple_wlan_wificx.c#L651-L668) `AppleWlanEvtD0Exit()` сбрасывает чип (`brcm_chip_reset_for_fw` + `brcm_pcie_flr`) и ставит `devCtx->FwReady = FALSE`, но в `AppleWlanEvtD0Entry()` ([apple_wlan_wificx.c:636-648](../drivers/apple-wlan-bt/win/apple_wlan_wificx.c#L636-L648)) **не вызывается `WlanBootChipFirmware()`**! После первого же выхода из D3/сна Wi-Fi остаётся со сброшенным ARM-ядром и `FwReady == FALSE` навсегда.
  2. В [appleans_storport.c:1564-1572](../drivers/apple-ans/win/appleans_storport.c#L1564-L1572) `ScsiStopAdapter` вызывает `sp_hw_shutdown_locked` (`CC.SHN=1` + `ans_rtkit_quiesce` при `SartReady`), а если на M2 (`n_ranges == 2`, `SartReady == FALSE`) ANS2 RTKit неожиданно просел во время S0ix, то `sp_hw_init_internal()` при `ScsiRestartAdapter` увидит `BOOT_STATUS != 0xDE71CE55` и вернёт `g_ans_diag[12] = 6` (`no ASC/SART`), что даст BSOD при первом page-in с диска!
- **Симптом / BSOD / маркер:** После сна: Wi-Fi пропадает с жёлтым треугольником / нулевой связью; при сбое `AppleAns`: `BugCheck 0x7A (KERNEL_DATA_INPAGE_ERROR)` или `0xF4`, `g_ans_diag[12] = 6` / `7`.
- **Превентивный инвариант:** В `AppleWlanEvtD0Entry` перезагружать прошивку через `WlanBootChipFirmware()` и переинициализировать MsgBuf-кольца; в `hv_win_ans_resume()` гарантировать проверку `BOOT_STATUS == 0xDE71CE55` и cold recovery **до** возврата управления в Windows (`ScsiRestartAdapter`).
- **Автовосстановление / безопасная деградация:** `hv_win_ans_resume()` уже содержит ветку cold recovery (`hv_win_ans_quiesce` + `hv_win_ans_init`), а для Wi-Fi спасает программный перезапуск устройства.
- **Восстановление (1–2 команды):**
  ```powershell
  # Перезапуск адаптера Wi-Fi без перезагрузки ОС (заново запускает PrepareHardware -> WlanBootChipFirmware):
  Get-PnpDevice -FriendlyName "*Broadcom*","*Apple*WLAN*" | Disable-PnpDevice -Confirm:$false; Get-PnpDevice -FriendlyName "*Broadcom*","*Apple*WLAN*" | Enable-PnpDevice -Confirm:$false
  ```

##### FM-09 — Риск физического повреждения динамиков (`4× SN012776`) при первом снятии mute в `AppleAudio.sys` (`RPN = 540`, S=10, O=9, D=6)
- **Механизм (КРИТИЧЕСКИЙ АППАРАТНЫЙ РИСК — подтверждено кодом!):**
  1. В [apple_audio_acx.c:842-932](../drivers/apple-audio/win/apple_audio_acx.c#L842-L932) `AppleAudio_EvtDevicePrepareHardware()` **нигде не открывает `WDFIOTARGET` в массиве `devCtx->I2cTargets[1..3]`**! Поэтому `AppleAudio_SpbReadReg`/`WriteReg` ([apple_audio_acx.c:59, 89](../drivers/apple-audio/win/apple_audio_acx.c#L59)) всегда возвращают `APPLE_AUD_ERR_NOT_READY`, и вызовы `apple_sn012776_init_array`, `apple_sn012776_poll_all_faults` и даже **`apple_sn012776_emergency_mute_all`** молча игнорируются `(void)`! Если усилители окажутся размьючены (или инициализированы на неверном уровне), аппаратная защита `emergency_mute` и опрос перегрева катушек **не сработают**.
  2. В [apple_audio_acx.c:1054](../drivers/apple-audio/win/apple_audio_acx.c#L1054) `SafetyWatchdogTimer` создан как `WDF_TIMER_CONFIG_INIT_PERIODIC` без `WdfExecutionLevelPassive` → его коллбэк `AppleAudio_EvtSafetyTimer()` исполняется на **`DISPATCH_LEVEL`**, но внутри вызывает `apple_cs42l84_poll_jack` / `apple_sn012776_poll_all_faults` → `WdfIoTargetSendIoctlSynchronously()`, который **требует `PASSIVE_LEVEL`**! Как только `I2cTargets[]` будут открыты, драйвер через 20 мс упадёт в **`BugCheck 0xA / 0xD1`**, потенциально оставив циклический ADMAC DMA-буфер крутить постоянную составляющую/щелчок в динамики!
- **Симптом / BSOD / маркер:** Мгновенный `BugCheck 0xA (IRQL_NOT_LESS_OR_EQUAL)` или `0xD1` в `AppleAudio.sys` через 20 мс после старта; при отсутствии I2C — тишина либо опасный щелчок/хрип при неправильной конфигурации TDM слотов MCA.
- **Превентивный инвариант:** **ЗАПРЕЩЕНО** включать `AUD0._STA=0x0F` на реальном M2 до выполнения трёх исправлений: (1) реализовать открытие SPB I2C (`CmResourceTypeConnection` / Apple I2C контроллер), (2) перевести `SafetyWatchdogTimer` на one-shot `WdfExecutionLevelPassive` (или work-item), (3) запретить снятие mute на динамиках (`apple_sn012776_soft_start`), если `apple_sn012776_init_array()` вернул ошибку (fail-closed: динамики остаются в mute, активны только наушники `CS42L84`). Первый живой тест — **только в наушниках**, затем динамики строго на **5% системной громкости** и `-18 dB` DVC!
- **Автовосстановление / безопасная деградация:** При `AUD0._STA=0x00` усилители `SN012776` не получают TDM-клоки и остаются аппаратно выключены; на `D0Exit` и `ReleaseHardware` вызывается `apple_sn012776_shutdown_all()`.
- **Восстановление (1–2 команды при любом аномальном звуке/щелчке):**
  ```bash
  # МГНОВЕННО обесточить аудиопоток: либо зажать кнопку питания на 10 секунд, либо с хоста:
  .venv/bin/python bringup/m2_live_l2.py cold-reboot
  ```

##### FM-10 — Отсутствие/неверный путь блобов `bcm4387` + конфликт INF для BT `DEV_5F71` (`RPN = 150`, S=5, O=10, D=3)
- **Механизм (подтверждено кодом!):** В [apple_wlan_wificx.c:223-238](../drivers/apple-wlan-bt/win/apple_wlan_wificx.c#L223-L238) драйвер ищет файлы строго по пути `\SystemRoot\System32\drivers\brcm\brcmfmac4387c2-pcie.{bin,txt,clmb,txcb}`, тогда как руководство [INSTALL_AND_DUALBOOT_GUIDE.md:211](../docs/INSTALL_AND_DUALBOOT_GUIDE.md#L211) копирует `firmware-pack` в `W:\Windows\System32\drivers\AppleFirmware\`! На M2 файлы лежат под macOS-именами (`C-4387__s-C2/bali.trx` и т.п.), а не под Linux-именами `brcmfmac4387c2-pcie.*`. Дополнительно: на M4 Max зашит `brcmfmac4388a2` вместо `4388c2`, а PCIe BT (`DEV_5F71`) делит INF класса `Net`.
- **Симптом / BSOD / маркер:** Без BSOD (драйвер безопасно остаётся offline); в `DbgPrint` / Event Viewer: `AppleWlanBt: Firmware image missing (\SystemRoot\System32\drivers\brcm\brcmfmac4387c2-pcie.bin, status=0xC0000034)`; Wi-Fi-сети не сканируются; BT-устройство падает с Code 10 или неверным классом.
- **Превентивный инвариант:** Скрипт стейджинга должен раскладывать прошивки в `C:\Windows\System32\drivers\brcm\` под точными именами `brcmfmac4387c2-pcie.{bin,txt,clmb,txcb}` (или добавить fallback-путь `\AppleFirmware\` в `WlanBootChipFirmware()`) и проверять SHA-256 по `firmware_manifest.json`.
- **Автовосстановление / безопасная деградация:** `WlanBootChipFirmware()` спроектирован так, чтобы никогда не падать в BSOD при `STATUS_OBJECT_NAME_NOT_FOUND` — адаптер просто остаётся в безопасном offline.
- **Восстановление (1–2 команды в PowerShell Admin):**
  ```powershell
  # Скопировать/переименовать блобы M2 bcm4387c2 в ожидаемый путь и перезапустить адаптер:
  New-Item -ItemType Directory -Force "C:\Windows\System32\drivers\brcm" | Out-Null; Copy-Item "C:\Windows\System32\drivers\AppleFirmware\brcm\brcmfmac4387c2-pcie.*" "C:\Windows\System32\drivers\brcm\" -Force
  pnputil /restart-device /deviceid "PCI\VEN_14E4&DEV_4433"
  ```

##### FM-11 — Отсутствие/повреждение блобов `AppleISP` (SIP/Preboot) + нет DMFT (`RPN = 108`, S=4, O=9, D=3)
- **Механизм:** В [apple_camera_kmdf.h:32](../drivers/apple-camera/win/apple_camera_kmdf.h#L32) и [apple_camera_kmdf.c:202-203, 560](../drivers/apple-camera/win/apple_camera_kmdf.c#L202-L203) драйвер ищет `\SystemRoot\System32\drivers\AppleFirmware\isp\isp-fw.bin` и `isp-setfile-j413.bin`. На штатной macOS с включённым SIP эти файлы запечатаны в томе Preboot (`extract_macos_firmware.py` фиксирует `not_present_on_host`). Плюс `AppleCamera 1.0.0.1` не имеет пользовательского DMFT и требует Stage-2 MMIO + DART-ISP.
- **Симптом / BSOD / маркер:** Приложение «Камера» Windows показывает ошибку `0xA00F4244 <NoCamerasAreAttached>` или чёрный кадр; состояние загрузчика в [apple_isp_fw.c:264](../drivers/apple-camera/core/apple_isp_fw.c#L264) = `FW_MISSING` (`APPLE_ISP_FW_MISSING`) или `FW_LOADED_NO_CAL` (зелёный/фиолетовый баланс белого без setfile).
- **Превентивный инвариант:** Не включать `CAM0` до Gate G5b; при отсутствии валидного `isp-fw.bin` (проверка IM4P/Mach-O/AISF CRC32+SHA-256 в `apple_isp_fw.c`) не запускать DMA и не зажигать privacy LED.
- **Автовосстановление / безопасная деградация:** `apple_isp_fw_parse_firmware()` и `apple_isp_fw_parse_setfile()` жёстко валидируют заголовки, границы и CRC32/SHA-256; при ошибке камера деградирует в `FW_MISSING` / `FW_INVALID` без BSOD и гарантированно гасит сенсор на `D0Exit`.
- **Восстановление (1–2 команды):**
  ```powershell
  # Отключить CAM0 в Windows при любой нестабильности камеры:
  Get-PnpDevice -InstanceId "*APC08112*","*APPL000B*" | Disable-PnpDevice -Confirm:$false
  ```

##### FM-12 — Гонка USB-C Port 0 debug tether vs `ATC-PHY` (`ATC0`) (`RPN = 324`, S=9, O=9, D=4)
- **Механизм (КРИТИЧЕСКИЙ РИСК — подтверждено кодом!):** Флаг `--enable-dp-altmode` в [acpi/src/main.c:193-195](../acpi/src/main.c#L193-L195) одновременно активирует `ATC0` (`0x382A90000` — **Порт 0, по которому идёт активный USB-C `m1n1` proxy tether!**) и `ATC1` (`0x502A90000`). В [apple_ucm_pd_kmdf.c:830-833](../drivers/apple-power/win/apple_ucm_pd_kmdf.c#L830-L833) `AppleAtcEvtPrepareHardware()` вызывает `apple_atc_phy_init()`, который в [apple_atc_phy.c:555](../drivers/apple-power/core/apple_atc_phy.c#L555) **безусловно вызывает `apple_atc_phy_power_down(phy)`**, записывая `APPLE_ATC_CROSSBAR_PROTO_OFF` и `APPLE_ATC_PWR_CLAMP_EN` прямо в регистры PHY! Как только `ATC0` будет смаппирован и включён, Windows на загрузке физически отключит USB-C Port 0 → мгновенная потеря `/dev/cu.usbmodem<M2_SERIAL>1`!
- **Симптом / BSOD / маркер:** Во время старта драйверов Windows пропадает UART-поток, на хосте исчезает `/dev/cu.usbmodem<M2_SERIAL>1`, `m2_live_l2.py` и `m2_win_inspect.py` теряют связь (`SerialException: device disconnected`).
- **Превентивный инвариант:** **Жёсткое правило:** в `acpi/src/main.c` при `--enable-dp-altmode` на tethered-сборке включать **ТОЛЬКО `ATC1` (Порт 1)**, оставляя **`ATC0._STA = 0x00`** (зеркально тому, как `hv_win_xhci.c` защищает Port 0 через `skip_mask = 1u`!). В `hv_win_init()` запретить маппинг `0x382A90000` при активном `uartproxy_iodev == IODEV_USB0`. В `apple_atc_phy_init()` добавить флаг `preserve_live_usb` (не вызывать `power_down` при старте).
- **Автовосстановление / безопасная деградация:** Пока `ATC0` не смаппирован в Stage-2 и имеет `_STA=0x00`, Port 0 физически недоступен Windows.
- **Восстановление (1–2 действия):**
  1. Удерживать кнопку питания M2 Air **10 секунд** до полного выключения, затем включить и выбрать stub OS `m1n1` (восстановит `/dev/cu.usbmodem<M2_SERIAL>1`).
  2. С хоста загрузить прошивку без `ATC0`:
     ```bash
     .venv/bin/python bringup/m2_live_l2.py chainload && \
     .venv/bin/python bringup/m2_live_l2.py boot-uefi --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd --flags 0xF --timeout 60 --label tether-safe
     ```

##### FM-13 — Перегрев безвентиляторного M2 Air (или остановка вентиляторов M4 Max) при отказе `SMC0` (`RPN = 315`, S=9, O=5, D=7)
- **Механизм:** В [apple_pep.c:258-263](../drivers/apple-power/win/apple_pep.c#L258-L263) таймер `ApplePepTurboTimerFunc` каждые 500 мс принудительно выставляет все кластеры на 100% turbo (`apple_dvfs_boost_all_turbo`), если Windows PoFx не вызывает `PERF_SET`. При этом тепловое ограничение (`ApplePepApplyThermalTemp`) приходит **только от `SMC0`** ([apple_smc_batt.c:844-852](../drivers/apple-power/win/apple_smc_batt.c#L844-L852)). Если `SMC0` деградировал в `HardwareReady = FALSE` (например, из-за отсутствия Stage-2 маппинга SRAM `0x23E050000` или гонки за mailbox с `m1n1`), `ThermalTimer` вообще не запускается (`apple_smc_batt.c:912`), и `ApplePepApplyThermalTemp(..., SensorFailed=TRUE)` **никогда не вызывается**! На безвентиляторном M2 Air под длительной нагрузкой SoC будет греться до аппаратного аварийного thermal trip (выключение питания).
- **Симптом / BSOD / маркер:** Сильный нагрев корпуса M2 Air (> 45–50 °C на днище), отсутствие индикатора батареи Windows, в телеметрии `IOCTL_APPLE_POWER_GET_TELEMETRY` — `STATUS_DEVICE_NOT_READY`, внезапное мгновенное обесточивание Mac (аппаратный PROCHOT/PMU thermal shutdown).
- **Превентивный инвариант:** В `ApplePepTurboTimerFunc` добавить watchdog свежести термоданных от SMC: если за последние 5 с не поступало ни одного вызова `ApplePepApplyThermalTemp()`, автоматически переводить `PEP0` в безопасный номинальный потолок `<= 65%` (не 100% turbo!). На M2 включать `SMC0` **раньше или одновременно** с `PEP0` и проверять ненулевые показания температур в первые 30 с.
- **Автовосстановление / безопасная деградация:** Аппаратный термодатчик Apple SoC/PMU выполнит принудительное отключение питания до повреждения кремния, а на M4 Max `AppleSmcEvtD0Exit()` возвращает вентиляторы в авто-режим SMC (`apple_fan_ctrl_restore_auto`).
- **Восстановление (1–2 команды):**
  ```powershell
  # Немедленно отключить PEP0 (снять принудительный 100% turbo) и перезагрузить:
  Get-PnpDevice -InstanceId "*APPL0006*" | Disable-PnpDevice -Confirm:$false
  ```

##### FM-14 — Неполнота EL2 CRB fTPM 2.0 (`hv_win_tpm.c`): сбой Windows Hello PIN / BitLocker (`RPN = 216`, S=6, O=9, D=4)
- **Механизм (подтверждено кодом!):** В `src/hv/hv_win_tpm.c:278-288, 776-807` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) реализованы только 9 базовых команд (`STARTUP`, `SHUTDOWN`, `SELF_TEST`, `GET_TEST_RESULT`, `GET_CAPABILITY`, `GET_RANDOM`, `PCR_READ`, `PCR_EXTEND`, `READ_CLOCK`), а `TPM_CAP_HANDLES`, `TPM_CC_CREATE_PRIMARY`, `TPM_CC_READ_PUBLIC`, `TPM_CC_NV_READ_PUBLIC`, `TPM_CC_START_AUTH_SESSION`, `TPM_CC_CREATE`, `TPM_CC_LOAD`, `TPM_CC_SIGN` возвращают `TPM_RC_COMMAND_CODE (0x143)`! Более того, состояние `g_tpm` хранится только в RAM EL2 (обнуляется при каждом `cold-reboot`). В результате `tpm.sys` стартует чисто (`DeviceNodeStarted`), но попытка настроить Windows Hello PIN или включить BitLocker проваливается.
- **Симптом / BSOD / маркер:** `tpm.msc` показывает *"The TPM is ready for use, with reduced functionality"* (или `Get-Tpm`: `TpmPresent=True, TpmReady=False`); в Event Viewer (`Microsoft-Windows-TPM-WMI` / `NGC`): ошибка `0x80280143` (`TPM_RC_COMMAND_CODE`).
- **Превентивный инвариант:** На Gate G2 проверять `Get-Tpm` и **НЕ включать BitLocker** на `WIN11` до реализации персистентного хранилища NV/SRK/EK (или полного `swtpm`/libtpms backend); использовать локальный пароль Windows (и внешний USB FIDO2 ключ) до расширения командного набора fTPM.
- **Автовосстановление / безопасная деградация:** `hv_win_tpm.c` корректно отвечает стандартным кодом ошибки `TPM_RC_COMMAND_CODE` вместо зависания CRB-буфера, поэтому Windows загружается стабильно.
- **Восстановление (1–2 команды):**
  ```bash
  # Если Windows Hello / TPM-провижининг блокирует вход — загрузиться без --enable-tpm (убрать бит 5 из flags):
  .venv/bin/python bringup/m2_live_l2.py exit-guest && \
  .venv/bin/python bringup/m2_live_l2.py boot-uefi --efi /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd --flags 0xF --timeout 60 --label no-tpm
  ```

---

#### Фаза C — Пользовательский 3D / Игры / Обновления Windows

##### FM-15 — Загрузка `AppleAgxVkIcd.dll` при `AGX0._STA=0` (или без `HV_WIN_FLAG_AGX`) (`RPN = 105`, S=5, O=7, D=3)
- **Механизм:** `AppleAgxVkIcd.dll` предзарегистрирован в `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` в образе `win11-arm64-l4-installed.qcow2`. При вызове `vkCreateInstance()` ([apple_agx_vk_icd.c:407-413](../drivers/apple-agx-vk/icd/apple_agx_vk_icd.c#L407-L413)) вызывается `agx_win32_device_open()`, который перебирает WDDM-адаптеры через `D3DKMTEnumAdapters2` + `D3DKMTEscape(ASI_AGX_OP_GET_PARAMS)`, а затем пытается открыть `\\.\AppleAgx0` ([agx_device_win32.c:246-316](../drivers/apple-agx-vk/winsys/agx_device_win32.c#L246-L316)). Когда `AGX0._STA == 0`, активен только `BasicDisplay.sys`, который отклоняет `D3DKMTEscape` → `vkCreateInstance` возвращает `VK_ERROR_INITIALIZATION_FAILED`.
- **Симптом / BSOD / маркер:** Без BSOD; `vulkaninfo` выводит `ERROR: [Loader Message] ... AppleAgxVkIcd.dll failed ... VK_ERROR_INCOMPATIBLE_DRIVER`; Steam/DXVK игры не стартуют либо откатываются на software renderer.
- **Превентивный инвариант:** Проверять `Get-PnpDevice -Class Display` (`Apple AGX G14G` = `OK`) перед запуском `vulkaninfo` или игр с DXVK; не удалять резервный путь DirectX/WARP для рабочего стола.
- **Автовосстановление / безопасная деградация:** `agx_win32_native_open()` корректно закрывает все хендлы адаптеров (`D3DKMTCloseAdapter`), освобождает `gdi32.dll` и возвращает `ASI_AGX_ERR_NOT_READY` без утечек и падений процессов.
- **Восстановление (1–2 команды в PowerShell Admin):**
  ```powershell
  # Временно отключить регистрацию Vulkan ICD, если сторонние приложения падают на переборе ICD при AGX0._STA=0:
  Set-ItemProperty -Path "HKLM:\SOFTWARE\Khronos\Vulkan\Drivers" -Name "C:\Windows\System32\AppleAgxVkIcd.json" -Value 1 -Type DWord
  ```

##### FM-16 — TDR-зависание GPU (`0x116`) или UAT page fault при первых 3D-буферах Honeykrisp (`RPN = 315`, S=7, O=9, D=5)
- **Механизм (подтверждено кодом!):**
  1. В [agx_kmdod.c:464](../drivers/apple-agx/win/agx_kmdod.c#L464) жёстко зашита база Stage-2 `agx_vmid_policy_default(0x10000000000ULL)` (1 ТБ база **M4 Max**!) вместо базы M2 (`0x800000000ULL`, 36-бит PA).
  2. В [agx_kmdod.c:476, 497](../drivers/apple-agx/win/agx_kmdod.c#L476) `agx_fw_queue_mgr_init(..., NULL)` и `agx_drm_bridge_init(..., NULL)` запускаются без реального аппаратного `hw_ops` / `alloc_bo_pages` (синтетические PA в [agx_drm_bridge.c:267, 581](../drivers/apple-agx/render3d/agx_drm_bridge.c#L267)), а user-mode [agx_device_win32.c:360](../drivers/apple-agx-vk/winsys/agx_device_win32.c#L360) выделяет CPU-память обычным `VirtualAlloc()`. При переходе к реальной подаче буферов в GPU ASC прошивка получит невалидные/незамаппированные в UAT физические адреса → GPU fault → TDR timeout (2 с) → `AgxDdiResetFromTimeout` / `BugCheck 0x116`.
- **Симптом / BSOD / маркер:** Зависание картинки на 2–10 секунд, мигание экрана (Event ID 4101 `Display driver AppleAgx stopped responding and has successfully recovered`), при повторном сбое — `BugCheck 0x116 (VIDEO_TDR_FAILURE)` или `0x117`; в UART — GPU ASC fault / UAT page fault.
- **Превентивный инвариант:** Вычислять `stage2_root_pa` из `adapter->HwProfile` (`0x800000000ULL` для M2), подключить реальный kernel-аллокатор 16 KiB-выровненных страниц `MmAllocateContiguousMemorySpecifyCache` + `MmMapLockedPagesSpecifyCache(UserMode)` в `agx_drm_bridge` перед подачей реальных VDM/CDM буферов; тестировать 3D строго после прохождения 2D-гейта G3.
- **Автовосстановление / безопасная деградация:** Пока `platform == NULL` и `hw_ops == NULL`, `agx_drm_bridge` работает как безопасный software state-machine (не трогает GPU ASC двери), поэтому `vulkaninfo` не роняет GPU; при реальном TDR `AgxKmdodResetDevice()` изолирует контекст.
- **Восстановление (1–2 команды):**
  ```powershell
  # Отключить Vulkan ICD и перезапустить графический стек (Win+Ctrl+Shift+B или перезапуск адаптера):
  Set-ItemProperty -Path "HKLM:\SOFTWARE\Khronos\Vulkan\Drivers" -Name "C:\Windows\System32\AppleAgxVkIcd.json" -Value 1 -Type DWord
  Get-PnpDevice -Class Display | Restart-PnpDevice -Confirm:$false
  ```

##### FM-17 — Локализованный `bcdedit` / `schtasks` / кодировка в RU-RU Windows 11 внутри `AsiWinBootGuard` (`RPN = 150`, S=6, O=5, D=5)
- **Механизм:** Сам вызов `bcdedit /set {current} hypervisorlaunchtype off` в [harden_windows_update.ps1:162-172](../tools/wdk_build/harden_windows_update.ps1#L162-L172) работает в любой локали, **но**: (1) любые диагностические/проверочные команды, парсящие текст `bcdedit /enum` на `"Yes"`/`"Off"`, в русской Windows 11 получают `"Да"`/`"Выкл"` (в кодировке CP866 в `cmd.exe`!), (2) в `AsiWinBootGuard.ps1` отсутствует повторная установка `nointegritychecks on` при Tier-B и проверка того, что `bcdedit /set {current}` реально обновил `{default}` (в сценарии Windows Update Staging загрузочная запись может временно переключиться на `{default}` != `{current}`), (3) в `SetupComplete.cmd` при не-ASCII пути или русской локали `schtasks /Create` требует UTF-16LE XML (что в скрипте сделано верно на строке 370, но при ошибке `>nul 2>&1` тихо проглатывает отказ!).
- **Симптом / BSOD / маркер:** В `C:\Windows\Logs\AsiWinBootGuard.log` отсутствует запись после обновления, либо `rcHyp != 0`; при перезагрузке Windows пытается загрузиться без `testsigning` → `0xC0000428 (Windows cannot verify the digital signature for AppleAns.sys)`.
- **Превентивный инвариант:** В `AsiWinBootGuard.ps1` применять `bcdedit /set` одновременно к `{current}` **и** `{default}`, писать `nointegritychecks on` в Tier-B, не парсить локализованный текст `bcdedit` (проверять только `$LASTEXITCODE` или WMI `root\WMI:BcdStore`), и логировать `schtasks` в `C:\Windows\Logs\AsiWinBootGuard.log` вместо `>nul 2>&1`.
- **Автовосстановление / безопасная деградация:** `harden_windows_update.ps1` дублирует регистрацию задачи через два независимых канала (`SetupComplete.cmd` + `HKLM\...\RunOnce`) и использует SID `S-1-5-18` (локале-независимый `SYSTEM`).
- **Восстановление (1–2 команды из WinPE `Shift+F10`):**
  ```cmd
  bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} hypervisorlaunchtype off && bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} testsigning on
  bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} nointegritychecks on
  ```

##### FM-18 — Сброс `hypervisorlaunchtype=Off` / включение VBS/HVCI после Windows Update (`RPN = 280`, S=8, O=7, D=5)
- **Механизм:** Накопительные (CU) и особенно функциональные обновления Windows 11 (24H2→25H2→26H2) перегенерируют BCD-хранилище на `WINESP` и могут сбросить `hypervisorlaunchtype` в `Auto` (включая `hvloader.efi` → попытка запуска Hyper-V на EL2 внутри нашего EL2 гипервизора `unified-m1n1-win` без Nested Virtualization!). Кроме того, Event Trigger `1074` в Task Scheduler может не успеть завершить `PowerShell.exe` за окно быстрого рестарта Windows Update.
- **Симптом / BSOD / маркер:** После перезагрузки Windows Update: бесконечная петля перезагрузок на экране логотипа, либо `ELR` внутри `hvloader.efi` / `winload.efi` падает с `EC=0x18` (MSR trap на EL2-регистры) или `BugCheck 0x139` / `0xC0000428`.
- **Превентивный инвариант:** Обязательно запустить `harden_windows_update.ps1 -Online` сразу после первого входа в Windows 11; перед каждым крупным обновлением делать снимок BCD (`bcdedit /export W:\BCD.bak`); добавить `AsiWinBootGuard.ps1` также как синхронный Local Group Policy Shutdown Script (ждёт завершения перед рестартом!).
- **Автовосстановление / безопасная деградация:** Задача `\AsiWinBootGuard` срабатывает на Event ID `19/20/43` (`WindowsUpdateClient`, **до** перезагрузки!) и при каждом старте, принудительно выставляя `VBS=0`, `HVCI=0`, `hypervisorlaunchtype=off`.
- **Восстановление (1–2 команды через RAM-only WinPE, 0 риска для macOS):**
  ```cmd
  REM Загрузить WinPE по USB-C (--flags 0xF --winram winram-l4-signed.img), Shift+F10, примонтировать WINESP как S:
  bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} hypervisorlaunchtype off && bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} vsmlaunchtype off
  bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} testsigning on && bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} nointegritychecks on
  ```

##### FM-19 — Потеря активации Windows 11 / сброс NGC при смене SMBIOS System UUID (`RPN = 324`, S=6, O=9, D=6)
- **Механизм (подтверждено кодом!):** [AsiWinSmbiosDxe.c:371-410](../firmware/AsiWinPkg/Drivers/AsiWinSmbiosDxe/AsiWinSmbiosDxe.c#L371-L410) вычисляет детерминированный UUIDv5 в порядке приоритета: (1) FDT `/serial-number` → (2) FDT `/chosen/serial-number` → (3) fallback `compatible+model`. **Но** в [m2_live_l2.py:260-320](../bringup/m2_live_l2.py#L260-L320) `build_guest_dtb()` **не инжектирует `/serial-number` из live ADT** (`<M2_SERIAL>`)! Поэтому при установке Windows 11 через USB-C tether машина получит fallback-UUID (`fdt:compatible+model`), а при переходе на автономный `ASIBOOT0` (если `m1n1` передаст `/serial-number`) **System UUID изменится** → Windows 11 сочтёт это «заменой материнской платы», сбросит цифровую активацию и сломает привязку ключей!
- **Симптом / BSOD / маркер:** В `wmic csproduct get uuid,identifyingnumber` при tether-загрузке отображается заглушка `FallbackSerial` вместо `<M2_SERIAL>`; в UART-логе `[ASIWIN-SMBIOS]` источник = `fdt:compatible+model` вместо `fdt:/serial-number`; после перехода на `ASIBOOT0` появляется водяной знак *«Активация Windows»*.
- **Превентивный инвариант:** До постоянной установки на `WIN11` добавить в `m2_live_l2.py` чтение `u.adt["/"].serial_number` и запись свойства `serial-number = "<M2_SERIAL>";` в корень `guest.dts` (и убедиться, что `ASIBOOT0` передаёт ровно ту же строку). На Gate G1 проверить `wmic csproduct get uuid,identifyingnumber` до активации ОС!
- **Автовосстановление / безопасная деградация:** При совпадении источника `fdt:/serial-number` UUIDv5 математически идентичен при каждой загрузке (tether и `ASIBOOT0`).
- **Восстановление (1–2 команды):**
  ```powershell
  # Сверить текущий SMBIOS UUID и при необходимости перепривязать лицензию через учётную запись Microsoft / slmgr:
  Get-CimInstance Win32_ComputerSystemProduct | Select-Object Name, IdentifyingNumber, UUID
  slmgr /ato
  ```

##### FM-20 — Сбой внешнего монитора USB-C DP 1.4 Alt-Mode (`ATC1` + `External Target #1`) (`RPN = 180`, S=5, O=9, D=4)
- **Механизм (подтверждено кодом!):**
  1. В [apple_ucm_pd_kmdf.c:830-835](../drivers/apple-power/win/apple_ucm_pd_kmdf.c#L830-L835) `AppleAtcEvtPrepareHardware()` всегда передаёт `port_index = 0u` в `apple_atc_phy_init()` (даже для `ATC1`, Порт 1!) и перезаписывает единственный глобальный `g_ActiveAtcCtx` (а также регистрирует одно и то же символьное имя `\DosDevices\ApplePowerATC` для обоих портов!).
  2. В [agx_kmdod.c:741-751](../drivers/apple-agx/win/agx_kmdod.c#L741-L751) `AgxKmdodQueryDeviceDescriptor()` всегда возвращает `STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA` (нет чтения реального EDID по DP AUX), а `ExtDisplaySurface.base` нигде не маппируется на реальный DCPext scanout-буфер!
- **Симптом / BSOD / маркер:** При подключении внешнего USB-C монитора в Порт 1 экран монитора остаётся чёрным («No Signal»), либо Windows показывает *«Неподдерживаемое устройство отображения»* / 640×480; встроенная панель Retina остаётся рабочей.
- **Превентивный инвариант:** Различать `ATC0`/`ATC1` по ACPI `_UID` или физическому адресу BAR (`0x502A90000` → `port_index = 1u`), хранить массив `g_ActiveAtcCtx[2]`, реализовать проксирование EDID и маппинг буфера DCPext перед включением Gate G5c.
- **Автовосстановление / безопасная деградация:** В [agx_kmdod.c:995-998, 1171-1178](../drivers/apple-agx/win/agx_kmdod.c#L995-L998) `Target 1` полностью изолирован от `Target 0`: при отключении кабеля или `ExtDisplaySurface.base == NULL` встроенный дисплей Retina остаётся на 100% активным и нетронутым.
- **Восстановление (1–2 действия):**
  1. Физически отсоединить кабель внешнего монитора от Порта 1.
  2. При необходимости сбросить топологию экранов в Windows: `DisplaySwitch.exe /internal` (или `Win+P` → «Только экран компьютера»).

---

## 4. Поэтапный Safe Bring-Up Checklist для следующего подключения M2 Air (Gates G0 → G6)

> [!CAUTION]
> **Строгое правило сессии:** на каждом гейте включается **ровно 1 новый флаг / 1 новая подсистема**. Переход к следующему гейту разрешён **только** после выполнения всех критериев **GO** и сохранения лога в `/Volumes/w11-dev/runs/`. При любом **NO-GO** немедленно выполняется **ROLLBACK** — без попыток «починить сразу два флага».

### Gate G0 — Предполётная проверка на хосте (0 риска, кабель ещё не задействован)
- **Что проверяется:**
  1. `source tools/env.sh && .venv/bin/python tools/check_stack.py` → **`27/27 PASS`**.
  2. На M2 Air выполнен и проверен свежий **Time Machine backup**, записан **FileVault Recovery Key**, второй Mac + кабель готовы к DFU **Revive** (не Restore!).
  3. Проверен статус Top-5 рисков из §5 (в частности: передача `/serial-number` в `m2_live_l2.py` до установки на `WIN11`, и пути прошивок `brcm/`).
  4. Подготовлена флешка/SSD для Порта 1: `sources\install.wim`, `wdk-signed\` (7 подписанных драйверов + `AsiWinTestCert.cer`), `AppleFirmware\` (включая `brcm/brcmfmac4387c2-pcie.*`), `harden_windows_update.ps1`.
- **GO:** `27/27 PASS`, `pack_boot_bin.py --verify` OK, бэкап подтверждён, `wdk_build_manifest.json` актуален.
- **NO-GO:** Любой красный гейт в `check_stack.py` или отсутствие свежего бэкапа macOS.
- **ROLLBACK:** Не подключать M2 Air до устранения причины на хосте.

### Gate G1 — Чистая установка Windows 11 на `WIN11` с проверенными базовыми флагами (`--flags 0xF`)
- **Включаемый набор:** **ТОЛЬКО проверенная база L4 (`flags = 0xF`):** PCIe (`1`) + USB-C Port 1 xHCI (`2`) + ANS2 NVMe (`4`) + DockChannel MTP (`8`) + 60 Гц EL2 shadow FB (`0xc15`). **Выключены:** `TPM2`, `AGX0`, `PEP0`, `SMC0`, `AUD0`, `CAM0`, `ATC0/1`, `S0ix`, `--tso`.
- **Шаги:**
  1. В macOS Disk Utility уменьшить APFS-контейнер и создать раздел `WIN11` (`45–50 ГБ`, `ExFAT`). Проверить `diskutil list internal`.
  2. Загрузить M2 в `m1n1` stub OS, выполнить `m2_live_l2.py chainload` и RAM-only `boot-uefi --winram winram-l4-signed.img --flags 0xF --timeout 60`.
  3. В WinPE (`Shift+F10`): `diskpart` → удалить ТОЛЬКО `WIN11` → создать `WINESP` (**300 МБ** FAT32 `S:`) + `WIN11` (NTFS `W:`) → `dism /Apply-Image` → `dism /Add-Driver /Recurse` → импорт `AsiWinTestCert.cer` → `bcdboot W:\Windows /s S: /f UEFI` → выставить `testsigning on`, `nointegritychecks on`, `hypervisorlaunchtype off`, `bootlog yes`.
  4. Загрузить установленную Windows 11 **прямо с внутреннего NVMe** (без `--winram`!): `m2_live_l2.py boot-uefi --efi .../ASI_WIN_EFI-t8112-hvc.fd --flags 0xF --timeout 90 --label g1-nvme-desktop`.
  5. Пройти OOBE, попасть на рабочий стол и **немедленно** запустить `harden_windows_update.ps1 -Online` + `powercfg /change standby-timeout-ac 0 && powercfg /change standby-timeout-dc 0`.
- **GO:** Рабочий стол Windows 11 загружается с внутреннего NVMe (`ANS0`), точные цвета (`m2_win_inspect.py --hw30`), работают клавиатура/трекпад и USB-C Порт 1, `wmic csproduct get uuid,identifyingnumber` стабилен между 2 перезагрузками (`exit-guest -> boot-uefi`), `AsiWinBootGuard` зарегистрирован и логирует `rc=0`, macOS загружается чисто при обычном старте.
- **NO-GO:** `BugCheck 0x7B`, таймаут `AppleAnsDxe`, смена UUID, потеря ввода или `0xC0000428`.
- **ROLLBACK:** `m2_live_l2.py cold-reboot` → загрузка обратно в RAM-only WinPE (`--winram winram-l4-signed.img --flags 0xF`) для починки BCD/драйверов на `S:`/`W:`.

### Gate G2 — Включение ТОЛЬКО CRB fTPM 2.0 (`--enable-tpm`, `flags = 0x2F`)
- **Включаемый флаг:** `+0x20` (`--enable-tpm` — `hv_win_tpm.c` + `TPM2` ACPI + `TPM0._STA=0x0F`).
- **Команда:** `m2_live_l2.py boot-uefi --efi .../ASI_WIN_EFI-t8112-hvc.fd --flags 0x2F --enable-tpm --timeout 90 --label g2-tpm`.
- **Проверки:** `Get-Tpm`, `tpm.msc`, Event Viewer (`Microsoft-Windows-TPM-WMI`), перезагрузка `exit-guest -> boot-uefi`. **НЕ включать BitLocker!**
- **GO:** Windows загружается до рабочего стола без BSOD/зависаний, `ACPI\MSFT0101` в Device Manager = `OK` (`Problem=0`), `Get-Tpm` показывает `TpmPresent : True`. (Ограниченная функциональность Hello PIN из-за FM-14 фиксируется как ожидаемый результат до расширения команд fTPM.)
- **NO-GO:** Зависание на `winload.efi`, `BugCheck 0xA5` / `0x133`, `Code 10` на `MSFT0101`.
- **ROLLBACK:** Убрать `--enable-tpm`, вернуться к `--flags 0xF` (`exit-guest` → `boot-uefi --flags 0xF`).

### Gate G3 — Включение ТОЛЬКО `AGX0._STA=0x0F` (`flags |= 0x10`, `0x3F` или `0x1F`)
- **Предусловие (обязательно до запуска!):** Исправлены FM-04 (`DxgkCbNotifyInterrupt` через `DxgkCbSynchronizeExecution` и согласован `DcpPixelFormat=0` под shadow FB ИЛИ запуск с `--direct-fb` под `DcpPixelFormat=1`).
- **Включаемый флаг:** `+0x10` (`HV_WIN_FLAG_AGX`) + EDK2 `.fd` с `AGX0._STA=0x0F`.
- **Проверки:**
  1. Убедиться, что `Apple AGX G14G` перехватил дисплей у `BasicDisplay.sys` (`Get-PnpDevice -Class Display`).
  2. Проверить точность цветов через `m2_win_inspect.py --hw30`, плавность DWM и ползунок яркости.
  3. Запустить `vulkaninfo --summary` — убедиться, что `AppleAgxVkIcd.dll` отвечает по `ASI_AGX_OP_GET_PARAMS` (без 3D draw calls, пока не закрыт FM-16!).
- **GO:** Чёткий рабочий стол с верными цветами, 0 BSOD (`0x119`/`0x116`), яркость/DWM стабильны 10+ минут, `vulkaninfo` перечисляет `Apple M2 (AGX G14G)`.
- **NO-GO:** Кислотные/двойные цвета, чёрный экран, `BugCheck 0x119` / `0x116` / `0xA`.
- **ROLLBACK:** Загрузка с базовым `.fd` (`AGX0._STA=0x00`) и `--flags 0x2F` (или `0xF`) — мгновенный возврат на `BasicDisplay.sys` + 60 Гц EL2 shadow FB.

### Gate G4 — Поочерёдное включение `PEP0` + `SMC0` (G4a) и `AppleWlanBt` (G4b)
- **G4a (`PEP0` + `SMC0` — ТОЛЬКО после добавления Stage-2 MMIO маппинга в `hv.c`!):**
  - Включить сначала `SMC0` (`0x23E400000` + SRAM `0x23E050000`), убедиться в чтении реального процента батареи Windows и адекватных температур (`30–60 °C`, не 0 и не 127 °C!) + теста `LKSB`/ALS.
  - Только затем включить `PEP0` (`0x210E00000`, `0x211E00000`) и проверить буст P-ядер до `3.49 ГГц` при постоянном мониторинге температур SMC.
  - **NO-GO / ROLLBACK:** Любой `EC=0x24`, отсутствие температур SMC или нагрев > 80 °C в простое → немедленный откат `.fd` к `PEP0/SMC0 _STA=0x00`.
- **G4b (`AppleWlanBt` — Wi-Fi 6E `bcm4387-c2`):**
  - Убедиться, что блобы лежат в `C:\Windows\System32\drivers\brcm\brcmfmac4387c2-pcie.{bin,txt,clmb,txcb}`.
  - Подключиться к реальной Wi-Fi 6E точке, прогнать загрузку 100 МБ и проверить стабильность MSI-прерываний (0 `DART` faults, 0 BSOD).
  - **NO-GO / ROLLBACK:** `BugCheck 0xD1` / PCIe SError → `Disable-PnpDevice` на `VEN_14E4&DEV_4433` или загрузка без бита 0 (`flags & ~1`).

### Gate G5 — Аппаратно-чувствительная периферия (строго по одному: G5a → G5b → G5c)
- **G5a (`AppleAudio` — максимальная осторожность для динамиков!):**
  - **Жёсткое предусловие:** исправлены FM-09 (открытие SPB `I2cTargets[]`, перевод `SafetyWatchdogTimer` на `PASSIVE_LEVEL`, fail-closed при ошибке I2C) + Stage-2 маппинг `AUD0` (`0x238200000`, `0x238400000`) + DART-ADMAC.
  - **Процедура:**
    1. Подключить проводные наушники в 3.5 мм разъём `CS42L84`, выставить громкость Windows на **5%**, проверить чистый звук без щелчков и `0` BSOD через 1 минуту.
    2. Проверить по логам/телеметрии, что Q31 DSP-лимитер и 120 Гц кроссовер активны, а `SN012776` отвечает по I2C без fault-флагов.
    3. Отключить наушники, оставить громкость Windows строго на **5%** (поверх `-18 dB` DVC), подать короткий тестовый синус 1 кГц (1 с) — убедиться в чистом звучании без хрипа/DC-щелчка, и лишь затем плавно поднять до 15–25%.
  - **NO-GO / ROLLBACK:** Любой щелчок, хрип, отсутствие I2C-отклика `SN012776` или `BugCheck 0xA` → немедленный `cold-reboot` / откат `AUD0._STA=0x00`.
- **G5b (`AppleCamera` `CAM0`):**
  - Требует Stage-2 MMIO + DART-ISP + `isp-fw.bin`. Проверить появление `KSCATEGORY_VIDEO_CAMERA`, безопасную деградацию при отсутствии Preboot-блобов (`FW_MISSING`, 0 BSOD) и гашение privacy LED при закрытии приложения.
  - **NO-GO / ROLLBACK:** `EC=0x24` или зависание ISP → откат `CAM0._STA=0x00`.
- **G5c (`DP Alt-Mode` — ТОЛЬКО `ATC1` на Порте 1!):**
  - **Жёсткое предусловие:** `ATC0` (Порт 0) **СТРОГО ВЫКЛЮЧЕН (`_STA=0x00`)**; исправлены FM-12 и FM-20 (`port_index` по `_UID`/BAR, Stage-2 маппинг `0x502A90000`, EDID).
  - Подключить внешний USB-C DP 1.4 монитор в **Порт 1**, проверить HPD, вывод 1080p/4K@60Hz и сохранность USB-C tether на Порте 0.
  - **NO-GO / ROLLBACK:** Обрыв Порта 0 или мерцание основного экрана → отключить кабель монитора, откатить `ATC1._STA=0x00`.

### Gate G6 — Modern Standby `S0ix` (`--enable-s0ix`), Windows Update и автономный `ASIBOOT0` (в самом конце!)
- **Жёсткое предусловие:** Пройдены G1–G5, **исправлены FM-07 и FM-08** (`VhfDelete` убран из `AppleInput` `D0Exit`, `hv_win_psci.c` не бьёт `xHCI HCRST` и восстанавливает AIC-маски, `AppleWlanBt` перезагружает прошивку в `D0Entry`, `FADT` и `DsdtT8112.asl` пересобраны синхронно с `--enable-s0ix`).
- **Проверки:**
  1. `powercfg /a` подтверждает *«Режим ожидания (S0 с низким энергопотреблением)»*.
  2. Короткий 30-секундный тест сна (`Sleep`) и пробуждения нажатием клавиши/кнопки питания: проверить живость NVMe, клавиатуры/трекпада, дисплея, Wi-Fi и отсутствие `BugCheck 0x9F`.
  3. Тестовое накопительное обновление Windows Update: убедиться, что `AsiWinBootGuard` сохранил `hypervisorlaunchtype=off` и `testsigning=on` после перезагрузки.
  4. Финальный автономный Dual-Boot: `pack_boot_bin.py --verify` → установка `asiwin-t8112-boot.bin` в stub-том → **10 циклов** `Windows 11 ↔ macOS` без кабеля.
- **GO:** Чистый `sleep → wake`, успешный Windows Update без потери загрузки, 10/10 чистых переключений с macOS.
- **NO-GO / ROLLBACK:** Зависание на сне или `0x9F` → `cold-reboot`, пересборка `.fd` без `--enable-s0ix`, оставить стабильную конфигурацию Gates G1–G5.

---

## 5. Top-5 конкретных рисков, обнаруженных при чтении кода (архив аудита — все 5 закрыты в Wave 4)

> [!NOTE]
> Все 5 описанных ниже дефектов **исправлены, подписаны и верифицируются `tools/verify_specs.py` (18/18 PASS)** — см. сводку **Wave 4** в начале документа. Карточки сохранены для трассируемости FMEA и регрессионного контроля.

Ниже — **5 верифицированных дефектов в текущем коде репозитория** (на момент read-only аудита), которые **с высокой вероятностью приведут к реальному сбою на живом M2 Air**, если профильные агенты не закроют их до следующего подключения:

1. **🔥 [Критично — `BugCheck 0x9F` на первом S0ix/D3] Синхронный `VhfDelete(..., TRUE)` внутри `D0ExitPreIrq` в `AppleInput` + деструктивный `xHCI HCRST` / утечка масок IRQ в `hv_win_psci.c`:**
   - [apple_input_kmdf.c:1104](../drivers/apple-input/win/apple_input_kmdf.c#L1104) и [apple_input_kmdf.c:1147](../drivers/apple-input/win/apple_input_kmdf.c#L1147): `AsiEvtDeviceD0ExitPreIrq` вызывает `AsiVhfStopAll` → `VhfDelete(h, TRUE)` во время power-перехода (должно жить в `PrepareHardware`/`ReleaseHardware`!).
   - `src/hv/hv_win_psci.c:308` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) вызывает `hv_win_xhci_quiesce()` (`src/hv/hv_win_xhci.c:548` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)): `USBCMD.HCRST`), а `src/hv/hv_win_psci.c:203-204` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) навсегда маскирует не-wake AIC IRQ без восстановления в `hw_system_resume()`.
   - Дополнительно: [apple_wlan_wificx.c:636-668](../drivers/apple-wlan-bt/win/apple_wlan_wificx.c#L636-L668) сбрасывает Wi-Fi чип в `D0Exit`, но не перезагружает прошивку в `D0Entry`.

2. **🔥 [Критично — Риск динамикам + `BugCheck 0xA`] Пустые `I2cTargets[]` и синхронный SPB IOCTL на `DISPATCH_LEVEL` в `AppleAudio`:**
   - [apple_audio_acx.c:842-932](../drivers/apple-audio/win/apple_audio_acx.c#L842-L932): `devCtx->I2cTargets[1..3]` **нигде не инициализируются**, поэтому все вызовы к усилителям `SN012776` (включая `AppleAudio_EmergencyMuteCallback` и опрос fault-регистров) возвращают `APPLE_AUD_ERR_NOT_READY` и молча глотаются `(void)`.
   - [apple_audio_acx.c:1054](../drivers/apple-audio/win/apple_audio_acx.c#L1054) + [apple_audio_acx.c:74, 98](../drivers/apple-audio/win/apple_audio_acx.c#L74): периодический таймер `SafetyWatchdogTimer` работает на **`DISPATCH_LEVEL`** (нет `WdfExecutionLevelPassive` / work-item), но вызывает `WdfIoTargetSendIoctlSynchronously()`, требующий `PASSIVE_LEVEL` → гарантированный `BugCheck 0xA`/`0xD1` через 20 мс при живых I2C-целях.

3. **🔥 [Критично — `BugCheck 0x119` + двойные цвета + неверный PA M2] Связка дефектов в `AppleAgx.sys` при включении `AGX0._STA=0x0F`:**
   - [agx_kmdod.c:229-260](../drivers/apple-agx/win/agx_kmdod.c#L229-L260): `AgxKmdodVsyncTimerDpc` вызывает `DxgkCbNotifyInterrupt()` прямо на `DISPATCH_LEVEL` вместо `DxgkCbSynchronizeExecution` (DIRQL).
   - [agx_kmdod.c:366](../drivers/apple-agx/win/agx_kmdod.c#L366) + [AppleAgx.inf:75](../drivers/apple-agx/win/AppleAgx.inf#L75): дефолт `DcpPixelFormat=1` (`X2R10G10B10`) конфликтует с EL2 shadow-блиттером `0xc15` на `0xBD0000000` (`BGRX8`) → двойная конвертация цветов.
   - [agx_kmdod.c:464](../drivers/apple-agx/win/agx_kmdod.c#L464): жёстко зашит `agx_vmid_policy_default(0x10000000000ULL)` (база M4 Max 1 ТБ вместо M2 `0x800000000ULL`), а [agx_kmdod.c:476, 497](../drivers/apple-agx/win/agx_kmdod.c#L476) передают `NULL` в `hw_ops`/`platform` при `VirtualAlloc()` в [agx_device_win32.c:360](../drivers/apple-agx-vk/winsys/agx_device_win32.c#L360).

4. **🔥 [Критично — Мгновенный `EC=0x24` и обрыв Port 0 tether] Отсутствие Stage-2 MMIO маппинга новых устройств в `hv.c` + безусловный `power_down` на `ATC0`:**
   - `src/hv/hv.c:391-520` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)): `hv_win_init()` вообще **не маппит в Stage-2** MMIO для `PEP0`, `SMC0` (и SRAM `0x23E050000`), `AUD0`, `UCM0`, `CAM0`, `ATC0`, `ATC1` — включение любого из них в DSDT даст немедленный Stage-2 Data Abort `EC=0x24`.
   - [acpi/src/main.c:193-195](../acpi/src/main.c#L193-L195) + [apple_ucm_pd_kmdf.c:830-835](../drivers/apple-power/win/apple_ucm_pd_kmdf.c#L830-L835) + [apple_atc_phy.c:555](../drivers/apple-power/core/apple_atc_phy.c#L555): `--enable-dp-altmode` включает `ATC0` (Порт 0 tether!), `AppleAtcEvtPrepareHardware` зашивает `port_index = 0u` и единственный `g_ActiveAtcCtx`, а `apple_atc_phy_init()` сразу вызывает `apple_atc_phy_power_down()` → физическое отключение USB-C Port 0 debug tether!

5. **🔴 [Высокий риск — Неработающий Wi-Fi, смена SMBIOS UUID и обрезанный fTPM] Межслойные расхождения контрактов:**
   - **Wi-Fi путь прошивок:** [apple_wlan_wificx.c:223-238](../drivers/apple-wlan-bt/win/apple_wlan_wificx.c#L223-L238) ищет `\drivers\brcm\brcmfmac4387c2-pcie.*` (и `4388a2` вместо `4388c2` на M4), тогда как установка ([INSTALL_AND_DUALBOOT_GUIDE.md:211](../docs/INSTALL_AND_DUALBOOT_GUIDE.md#L211)) кладёт файлы в `\drivers\AppleFirmware\`.
   - **Смена SMBIOS UUID:** [m2_live_l2.py:260-320](../bringup/m2_live_l2.py#L260-L320) не пробрасывает `/serial-number` из ADT в гостевой DTB, из-за чего [AsiWinSmbiosDxe.c:371-410](../firmware/AsiWinPkg/Drivers/AsiWinSmbiosDxe/AsiWinSmbiosDxe.c#L371-L410) генерирует fallback-UUID при tether-установке, отличный от UUID при автономном `ASIBOOT0` (риск потери активации Windows 11).
   - **Ограниченный fTPM 2.0:** `src/hv/hv_win_tpm.c:278-288, 776-807` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) реализует только 9 команд без `CREATE_PRIMARY`/`NV_READ_PUBLIC`/`START_AUTH_SESSION` → Windows Hello PIN и BitLocker не пройдут провижининг (`TPM_RC_COMMAND_CODE`).
