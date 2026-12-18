# Справочник драйверов и производительности (`DRIVERS_AND_PERFORMANCE`)

Полное техническое описание актуального стека Windows 11 ARM64 (`HEAD f107c09`, Wave 11–13): **10 in-repo WDK-драйверов ARM64**, **3 живых Borealis/Glass драйверов M4**, **8 пользовательских Mesa UMD** (`Vulkan 1.4` / `D3D11` / `D3D12` ARM64X), утилиты `AsiKbdBacklight`, требований к `firmware-pack` и оптимизаций Wave 11 (Pure-UMA VRAM, 66× ускорение GPU submit, CPPC v3 и Direct ICC).

---

## 1. Полная матрица драйверов и графических UMD (`HEAD f107c09`)

### 1.1 10 in-repo WDK-драйверов ARM64 (`drivers/`, `tools/wdk_build/AsiWinDrivers.sln`)

Все 10 драйверов ядра собираются нативным компилятором **MSVC `14.44` ARM64** + **WDK `10.0.28000+`** (`Configuration=Release`, `Platform=ARM64`, флаги **`/W4 /WX`**, `PnpLockdown=1`, `DefaultDestDir=13`, декорация `NTarm64.10.0...22000`, zero-FPU и zero-banned-calls под контролем `verify_specs.py` Check 02/05), упаковываются `inf2cat.exe` и подписываются SHA-256 Authenticode (`CN=AsiWin Test Signing CA`, локальный манифест `$W11_DEV/drivers-build/wdk-signed/wdk_build_manifest.json`).

| # | Драйвер / Утилита | Версия INF | Класс INF / Старт | Основные ACPI / PCI ID | Роль и живой статус |
|---:|---|---|---|---|---|
| 1 | **`AppleAns`** ([drivers/apple-ans/](../drivers/apple-ans/)) | **`1.0.0.13`** | `SCSIAdapter` / `StartType=0` (`SCSI Miniport`) | `ACPI\APPL8103`, `APPL8112`, `APPL6020`, `APPL6021`, `APPL8132`, `APPL6040`, `APPL6041`, `_CID APPL0003` | StorPort miniport для ANS2 NVMe (Unified + Split-BAR `NVME_T8132`, SARTv2/v3/v4, IOQ workaround, 4Kn, TRIM/FUA). **Live-Verified (M4 + M2)** |
| 2 | **`ApplePower`** ([drivers/apple-power/](../drivers/apple-power/)) | **`1.0.0.27`** | `System` / `StartType=3` (KMDF 1.33) | `ACPI\APPL0006` (`PEP0`), `APPL0007` (`SMC0`), `APPL0008` (`UCM0`), `APPL000C` (`ATC`), `APP08132`, `APP06040`, `APP06041` | PEP DVFS + CPPC v3 (`0x0F4009000`) + `SENR` (`0x0F4008000`), SMC батарея/термо/вентиляторы/подсветка `LKSB`/ALS, UCM PD, Modern Standby S0ix (`HVC 0xC6000037`), чистый PMU power-off. **Live-Verified (M4 + M2)** |
| 3 | **`AppleWlanBt`** ([drivers/apple-wlan-bt/win/](../drivers/apple-wlan-bt/win/)) | **`1.0.0.36`** | `Net` / `StartType=3` (WiFiCx + NetAdapterCx, KMDF 1.33) | `PCI\VEN_14E4&DEV_4425` (BCM4378), `DEV_4433` (BCM4387), `DEV_4434` (BCM4388), `ACPI\APPL000A` | Broadcom Wi-Fi 6 / 6E PCIe MsgBuf, 64-bit DMA, MSI, 802.11↔802.3, авто-восстановление при trap. **Live-Verified (M4 + M2)** |
| 4 | **`AppleBt`** ([drivers/apple-wlan-bt/win_bt/](../drivers/apple-wlan-bt/win_bt/)) | **`1.0.0.25`** | `Bluetooth` / `StartType=3` (BTHX, KMDF 1.33) | `PCI\VEN_14E4&DEV_5F69`, `DEV_5F71`, `DEV_5F72` (+ `SUBSYS_*106B`, `ACPI\BCM43*BT`) | Выделенный standalone PCIe BTHX драйвер Bluetooth 5.3 Converged IPC с дочерним `MS_BTHX_BTHMINI` PDO и A2DP. **Live-Verified (M4 + M2)** |
| 5 | **`AppleAudio`** ([drivers/apple-audio/](../drivers/apple-audio/)) | **`1.0.0.33`** | `MEDIA` / `StartType=3` (ACX + SPB I2C, KMDF 1.33) | `ACPI\APA08103`..`APA06041`, `_CID APPL0005` | ACX-аудио: ADMAC + MCA + усилители `SN012776` с обязательным Q31 Speaker Protection DSP, 3.5 мм `CS42L84` и 3-mic AOP DMIC (`HVC 0xC600000B`). **Live-Verified (M4 + M2)** |
| 6 | **`AppleInput`** + **`AsiKbdBacklight`** ([drivers/apple-input/](../drivers/apple-input/), [tools/kbd_backlight/](../tools/kbd_backlight/)) | **`1.0.0.19`** | `HIDClass` / `StartType=3` (`LowerFilters="Vhf"`, KMDF 1.33) + Win32 tray/OSD | `ACPI\APPL0001` (SPI), `ACPI\APPL0004` (DockChannel MTP) | Встроенная клавиатура, Fn-режим, Caps LED, Force Touch Precision Touchpad + нативная tray/OSD утилита **`AsiKbdBacklight.exe`** (`\\.\ApplePowerSMC`, ползунок `0..100%`, Auto ALS, F5/F6 OSD). **Live-Verified (M4 + M2)** |
| 7 | **`AppleAgx`** ([drivers/apple-agx/](../drivers/apple-agx/)) | **`1.0.0.14`** | `Display` / `StartType=3` (`FeatureScore=F9`, `[AppleAgx_Inst.NT]`) | `ACPI\APG08103`..`APG06041`, `_CID APPL0002` | WDDM KMDOD 2D display driver / fallback + `DxgkDdiEscape` (`ASI_AGX_OP_*`), `Supports64KBPages=1`, `RequireGuestVmid1=1`. **Live-Verified (M2 fallback / multi-SoC)** |
| 8 | **`AppleMedia`** + **`AppleMediaMft`** ([drivers/apple-media/](../drivers/apple-media/)) | **`1.0.0.8`** | `MEDIA` / `StartType=3` (KMDF 1.33 + COM `IMFTransform`) | `ACPI\APM08103`..`APM06041`, `_CID APPL000E` | Аппаратные медиа-блоки `AVD`/`AVE`/`AJP`/`APR` (`SPI 718..721`, HW AV1 на M4) + DCH-изолированная `AppleMediaMft.dll` (`%13%`) для Media Foundation. **Live-Verified (M4 + M2)** |
| 9 | **`AppleCamera`** ([drivers/apple-camera/](../drivers/apple-camera/)) | **`1.0.0.18`** | `Camera` / `StartType=3` (KMDF 1.33, `EnableFrameServerMode=1`) | `ACPI\APC08103`..`APC06041`, `_CID APPL000B` (`CAM0`, `SPI 715`) | In-repo KMDF-драйвер Apple ISP с `HVC 0xC6000036`/`0xC6000039`, `DART-ISP`, 4-слотовой очередью захвата и принудительным отключением privacy LED в D3. **Live-Verified (probe M2/M4)** |
| 10 | **`AppleAne`** ([drivers/apple-ane/](../drivers/apple-ane/)) | **`1.0.0.9`** | `ComputeAccelerator` / `StartType=3` (KMDF 1.33) | `ACPI\APPL8900` (safe 0-MMIO stub), `APPL000F`, `APN08103`..`APN06041` (`SPI 722`) | In-repo KMDF-драйвер NPU (`H13`/`H14`/`H16`, `DART-ANE`, `HVC 0xC600003B`/`0x3C`, `0 mW` D3 idle) и безопасное закрытие `Problem=28` на `APPL8900`. **Live-Verified (M2 + M4)** |

### 1.2 3 живых Borealis / Glass драйвера на Apple M4 (`patches/glass/`)

Патч-наборы [patches/glass/asiwin-m4-g16.patch](../patches/glass/asiwin-m4-g16.patch) и [patches/glass/asiwin-t8112-g14g.patch](../patches/glass/asiwin-t8112-g14g.patch) обеспечивают полноценный аппаратный 3D GPU, MCDM NPU и 12MP камеру на живом **MacBook Air M4 (`Mac16,13` / `T8132`)**:

| # | Драйвер (Borealis/Glass) | Версия | Класс / Подсистема | Ключевые возможности на живом M4 (`T8132`) |
|---:|---|---|---|---|
| 1 | **`AppleAgxWddm`** + `AppleDisplay` | **`0.1.895.14`** *(live-staged)* / **`0.1.895.13`** *(в патче)* | `Display` (Full WDDM 3D GPU + DCP) | Полное 3D-ускорение `G16G` (10 ядер, AGX3 42-bit UAT), Pure-UMA VRAM, 10-bit Display P3 (`2880×1864@60Hz`), аппаратная регулировка яркости, `/RELEASE` PE checksum, `linked-kernel-stack < 0x2000` (`0x1f60`), `0` таймаутов `ActiveScanout` на `B0->B0` |
| 2 | **`AppleAne`** *(Glass MCDM)* | **`2.0.7.2`** | `ComputeAccelerator` (**MCDM NPU 0**) | Нативный драйвер **Microsoft Compute Driver Model (MCDM)** для Apple `H16` 16-core NPU (`38.0 TOPS`): отображается как **`NPU 0`** в Диспетчере задач Windows, `linked-kernel-stack = 0x1350 < 0x2000`, исполняет реальные NPU-нагрузки (`ane-test.exe`) |
| 3 | **`AppleIsp`** | **`1.0.0.22`** | `Camera` (AVStream / ISP17) | Полноценный потоковый драйвер 12MP Center Stage камеры **IMX958 ISP17** на M4: живое цветное видео в приложениях Windows Camera / браузерах / видеозвонках |

### 1.3 8 пользовательских Mesa UMD (`patches/mesa/`, ARM64 + ARM64EC / ARM64X)

Собираются из патч-дерева [patches/mesa/asiwin-m4-g16-va-layout.patch](../patches/mesa/asiwin-m4-g16-va-layout.patch) (и [asiwin-t8112-g14g-honeykrisp.patch](../patches/mesa/asiwin-t8112-g14g-honeykrisp.patch)) и поставляются в составе пакета `AppleAgxWddm` (все 8 DLL проходят `shasum -c` и Authenticode-проверку):

| # | Библиотека UMD | Архитектура | Назначение |
|---:|---|---|---|
| 1 | **`vulkan_asahi.dll`** (`+ asahi_d3dkmt_icd.json`) | Native **ARM64** | Honeykrisp **Vulkan 1.4** ICD поверх `D3DKMT` (`AppleAgxWddm`) |
| 2 | **`vulkan_asahi_ec.dll`** (`+ asahi_d3dkmt_icd_ec.json`) | **ARM64EC** (x64 Prism) | Honeykrisp Vulkan 1.4 ICD для x64-приложений и игр под Prism (Dota 2 Vulkan, DXVK, эмуляторы) |
| 3 | **`AuroraD3D11.dll`** | **ARM64X** forwarder | Единая точка входа D3D11 для нативных ARM64 и x64-процессов (DWM, WinUI, браузеры, DX11-игры) |
| 4 | **`AuroraD3D11_arm64.dll`** | Native **ARM64** | Реализация **Direct3D 11** для нативных ARM64-процессов (`dwm.exe`, WinUI, Edge) |
| 5 | **`AuroraD3D11_ec.dll`** | **ARM64EC** | Реализация **Direct3D 11** для x64-игр (Dota 2 DX11, Hello Neighbor, Steam) |
| 6 | **`AuroraD3D12.dll`** | **ARM64X** forwarder | Единая точка входа **Direct3D 12** для ARM64 и ARM64EC/x64 процессов |
| 7 | **`AuroraD3D12_arm64.dll`** | Native **ARM64** | Реализация **Direct3D 12** для нативных ARM64-приложений |
| 8 | **`AuroraD3D12_ec.dll`** | **ARM64EC** | Реализация **Direct3D 12** для x64-игр под Prism |

*(Вспомогательные user-mode компоненты: `AsiWinAgent.exe` в [tools/win_agent/](../tools/win_agent/), `asiwin_diag.exe` в [tools/winpe_diag/](../tools/winpe_diag/), `AsiKbdBacklight.exe` в [tools/kbd_backlight/](../tools/kbd_backlight/) и `AppleAgxVkIcd` winsys в [drivers/apple-agx-vk/](../drivers/apple-agx-vk/).)*

---

## 2. Оптимизации производительности Wave 11 (Gaming, Pure-UMA, 66× GPU Submit & CPPC v3)

### 2.1 Pure-UMA VRAM Budget Hygiene (`AppleAgxWddm 0.1.895.13` / `0.1.895.14`)
На системах с объединённой памятью 16 GiB (MacBook Air M4 `G16G`) предыдущая конфигурация сегментов `dxgmms2` приводила к двойному учёту локального бюджета VRAM (`~14.5 GiB` в Dota 2 DX11) и избыточному расходу NonPaged Pool. В Wave 11.1 (`0.1.895.13` / `0.1.895.14`) это устранено:
- **`G17PrimaryPool` на `G16G`:** уменьшен с `24 576` до **`8 192` 16 KiB UAT-страниц** (`384 MiB → 128 MiB`, 6 полных `2880×1864×4` поверхностей), что сразу освобождает **`+256 MiB` непрерывной NonPaged RAM** на старте.
- **Устранение двойного учёта Pure-UMA VRAM / Aperture:**
  - `ApertureSegmentSize` масштабируется как `clamp((3/8) * RAM, 2 GiB, 16 GiB)` (`~6 GiB` на 16 GiB M4; сокращает NonPaged Pool таблиц `AperturePagePfns + ApertureRevokeFrames` с `~44.6 MiB` до `~24 MiB`).
  - Отчётный `UmaDedicatedVramSize` (Segment 2) ограничен `clamp(RAM / 4, 1 GiB, 4 GiB)` (`~4 GiB` на 16 GiB M4).
  - Segment 1 вынесен в `NonLocalBudgetGroup = 1` (отдельно от `LocalBudgetGroup = 0`), поэтому `dxgmms2` больше не суммирует Segment 1 + Segment 2 в один бюджет и игры не раздувают texture-streaming до OOM.
- **KMD UMA Shadow Free Pool:** потолок сокращён с `4 096` до **`1 024` слабов (`64 MiB → 16 MiB`)** с немедленной зачисткой пустых хвостовых 1 MiB чанков при возврате слабов.

### 2.2 66× ускорение пути GPU Submit и устранение статтеров (Wave 7B–11)
Комплекс оптимизаций в `AppleAgxWddm` (Wave 7B → 11.1) и `m1n1` Direct ICC дал до **66× ускорение пути подачи GPU-команд (submit path)** и плавный фреймпейсинг в реальных 3D-играх:
- **Компактный non-primary submit (`set->Compact`):** устраняет лишние сериализации и проверки на не-primary командных буферах.
- **Устранение `215/215` (100%) 40 мс `ActiveScanout` таймаутов (Wave 10B/11):** в `Check 3` (`agxw_display_sibling_has_flip_off_work`) проверяется только активная прямо сейчас GPU-запись (`PrimaryWriteReferenceCount > 0`), что убрало `8.6 с / 40 с` холостых ожиданий на `2880×1864` `B0->B0` презентах; в `Check 3B` добавлена 6 мс защита от transit-race + 4 мс ранний unblock.
- **Устранение кросс-VM render-unit ping-pong scrubs (Wave 9B):** строгий Lyapunov-инвариант балансировки в `g15_pick_render_unit()` исключил паразитные сбросы между игрой и `dwm.exe`/Explorer.
- **Аппаратно-привязанный phase-locked VSync/ScanLine и MPO3 PresentId:** чистый DirectFlip/MPO без тиринга (живое подтверждение на M4: **Dota 2** с попаданиями в shader cache, **Hello Neighbor** без тиринга, **WinUI tray hover `80/80 MATCH`**, **VK Video** без чёрного экрана).

### 2.3 ACPI CPPC v3, Direct ICC и чистый PMU Power-Off
- **ACPI 6.5 CPPC v3 (`0x0F4009000`, stride `0x40`/CPU) + `SENR` (`0x0F4008000`):** `ntoskrnl.exe` / планировщик Windows напрямую управляет производительностью E- и P-кластеров через EL2 CPPC v3 и читает реальную частотную телеметрию (на M2 `0.60–3.49 ГГц`, на M4 до `2.89 / 4.41 ГГц`), а `ApplePower 1.0.0.27` координирует термопотолок (`THERM_CAP_PCT +0x68`) и `STANDBY_FLOOR (+0x6C)` без конфликта с CPPC.
- **Zero-trap Direct ICC на M4 (`HV_WIN_FLAG_VGIC_DIRECT_ICC`, бит 25, `0x03cf13bf`):** переводит `ICC_PMR_EL1` / `ICC_IAR1_EL1` / `ICC_EOIR1_EL1` на аппаратные `ICH_LR0..7_EL2`, существенно снижая CPU-оверхед в играх и при интенсивном NVMe/сетевом I/O.
- **Чистый PMU power-off & restart:** корректное обесточивание и перезагрузка автономной Windows 11 без зависаний контроллеров.

---

## 3. Ключевые контракты драйверов и требования к `firmware-pack`

### 3.1 Технические детали критических драйверов
- **`AppleAns 1.0.0.13`:** 64-битный `StorPortAllocateContiguousMemorySpecifyCacheNode(..., MmCached)` с физическим **16 KiB выравниванием**, `DmaIdentityOnly=1`, 64 параллельных тега, 4 KiB PRP, `UNMAP -> NVMe DSM (TRIM)`, `FUA`, `START STOP UNIT`, работа с Unified BAR (M1/M2) и Split-BAR `NVME_T8132` + IOQ (`0x1200`/`0x1208`) + SARTv4 (M4).
- **`AppleAudio 1.0.0.33`:** обязательный **Q31 Speaker Protection DSP** (DC-блокинг, excursion-лимитер вуферов, brickwall-лимитер, тепловая модель катушки, fail-closed `emergency_muted` и passive SPB I2C watchdog) до снятия HW-mute с усилителей `SN012776`, плюс 3.5 мм `CS42L84` и 3-микрофонный AOP DMIC.
- **`AppleWlanBt 1.0.0.36` + `AppleBt 1.0.0.25`:** разделённые `Class=Net` (WiFiCx) и `Class=Bluetooth` (BTHX) пакеты с точными `SUBSYS_*106B` ID, 64-битным DMA (`>1 TB` PA на M4), MSI и устойчивой загрузкой прошивок/NVRAM/CLM/TxCap.
- **`AppleInput 1.0.0.19` + `AsiKbdBacklight`:** multi-TLC VHF HID (клавиатура, Consumer медиа/яркость, Force Touch Precision Touchpad), а `AsiKbdBacklight.exe` управляет подсветкой клавиатуры через `IOCTL_APPLE_POWER_{GET,SET}_BACKLIGHT` на `\\.\ApplePowerSMC`.
- **`AppleMedia 1.0.0.8` + `AppleMediaMft.dll`:** H.264/HEVC/VP9/JPEG/ProRes (+ аппаратный AV1 на M4) через Media Foundation `IMFTransform`.

### 3.2 Требования к `firmware-pack` (извлекается read-only с собственного Mac)

Никакие проприетарные прошивки Apple не хранятся в git-репозитории. На macOS их извлекает строго read-only скрипт [tools/wdk_build/extract_macos_firmware.py](../tools/wdk_build/extract_macos_firmware.py) (или встроенный `VendorFirmwareExtractor.swift` в `AsiWin Installer`), формируя SHA-256 индекс `firmware_manifest.json` и раскладывая блобы в `C:\Windows\System32\drivers\AppleFirmware\` / `brcm\`:
1. **Трекпад MTP (`tpmtfw-*.bin`):** прошивка DockChannel MTP конкретной платы (`j413`, `j415`, `j715` и др.) — упаковывается в секцию `MTPFW000` образа `ASIBOOT0`.
2. **Wi-Fi / Bluetooth (`bcm4387-c2/` на M2, `bcm4388c2` на M4/M4 Max):** `.trx`, `.txt` (NVRAM), `.clmb` (CLM), `.txcb` (TxCap) и Bluetooth PatchRAM (`.bin`/`.ptb`).
3. **Камера ISP (`isp/`):** калибровочные setfile и метаданные сенсора (`IMX958` / FaceTime HD), с корректной обработкой `pre-loaded` / SIP-запечатанных блобов Preboot.
4. **GPU AGX (`agx/`):** метаданные и firmware-сегменты для конкретной ревизии чипа (`G14G` / `G16G` / `G16X`).

---

## 4. Чеклист целевой производительности (90–100% нативного железа)

| Подсистема | Целевая метрика | Обязательные настройки и проверки |
|---|---|---|
| **CPU (`M4 10c` / `M2 8c` / `M4 Max 16c`)** | **95–100% нативного IPC** | 1. **Direct ICC (`BIT(25)`)** на M4 / lock-free FIQ fast path на M2.<br/>2. **ACPI CPPC v3 (`0x0F4009000`)** + точный `PPTT` rev 3 (L1/L2 + E/P кластеры).<br/>3. Profile A (`gaming_wx`) для максимального FPS в играх (`hypervisorlaunchtype=off`); Profile B (`security_nv2`) только когда нужны Hyper-V/WSL2/VBS. |
| **NVMe (`AppleAns 1.0.0.13`)** | **≥95% нативной скорости SSD** | 1. 64 параллельных тега, `MmCached` common buffer + `_CCA=1`, `DmaIdentityOnly=1`.<br/>2. В Wave 12 (`ANS_LBA_FIREWALL`) пропускная способность через EL2 shadow-очереди должна сохранять **≥95%** от Wave 11 (`CrystalDiskMark`). |
| **3D GPU & Дисплей (`AppleAgxWddm 0.1.895.14` + 8 Mesa UMD)** | **60/120 Гц без тиринга, нативный 3D-рендер** | 1. **`VMID=1`** для Windows Stage-2 vs **`VMID=0`** исключительно для AGX UAT TLBI.<br/>2. Pure-UMA бюджет VRAM (`~6 GiB` Aperture / `~4 GiB` Dedicated на 16 GiB M4, раздельные BudgetGroup).<br/>3. Активные 8 Mesa UMD (`vulkan_asahi`, `AuroraD3D11`, `AuroraD3D12` ARM64X) + дедуплицированный реестр `Khronos\Vulkan\Drivers`. |
| **NPU (`AppleAne 2.0.7.2` / `1.0.0.9`) & Медиа** | **38 TOPS (M4) / 15.8 TOPS (M2), 0 mW idle** | 1. `AppleAne 2.0.7.2` MCDM (`NPU 0`) на M4; `AppleMedia 1.0.0.8` + зарегистрированный `AppleMediaMft.dll`.<br/>2. Корректный child-first PMGR D3 power-gating в простое. |
| **Термоконтроль, батарея и звук** | **0 троттлинга / 0 риска динамикам** | 1. Активный `SMC0` (`ApplePower 1.0.0.27`) + `SENR` (`THERM_CAP_PCT`), на MacBook Pro — PID вентиляторов (fail-safe max-RPM `≥ 95 °C`).<br/>2. Обязательный Q31 DSP-лимитер в `AppleAudio 1.0.0.33` (`verify_specs.py` Check 07). |
