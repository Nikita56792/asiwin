# Справочник драйверов и производительности (`DRIVERS_AND_PERFORMANCE`)

Полное техническое описание всех **7 кастомных WDK-подписанных драйверов ARM64**, их контрактов ACPI/MMIO/IRQ/INF, требований к `firmware-pack` и инженерного чеклиста достижения **90–100% нативной пропускной способности** CPU, GPU, NVMe и дисплея.

---

## 1. Сводная таблица подписанных пакетов (`wdk_build_manifest.json`)

Все **7 kernel-драйверов** собираются нативным компилятором **MSVC `14.44` ARM64** + **WDK `10.0.28000.1`** (`PlatformToolset=WindowsKernelModeDriver10.0`, `Configuration=Release`, `Platform=ARM64`, флаги **`/W4 /WX`**, `PnpLockdown=1`, декорация `NTarm64.10.0...22000`), упаковываются `inf2cat.exe` и подписываются SHA-256 Authenticode сертификатом **`CN=AsiWin Test Signing CA`** (отпечаток SHA-1: `3EADEBC035F16E8FA4E607551471BE11A963B545`).

> [!NOTE]
> В таблице ниже приведены **актуальные верифицированные SHA-256** финальной сборки Wave 3 (`wdk_build_manifest.json`): все **7 kernel-драйверов** (`AppleAgx 1.0.0.3`, `ApplePower 1.0.0.3`, `AppleCamera 1.0.0.1`, `AppleAns 1.0.0.5`, `AppleInput 1.0.0.5`, `AppleAudio 1.0.0.1`, `AppleWlanBt 1.0.0.1`) + пользовательский Vulkan 1.3 ICD **`AppleAgxVkIcd.dll`** собраны с `/W4 /WX` (0 warnings / 0 errors), прошли **`signtool verify /pa`**, **`prepare_whql_submission.py --audit --require-all` (`7/7 PASS, errors=0, advisories=0`)** и интегрированы в оба L4-образа (`winram-l4-signed.img` и `win11-arm64-l4-installed.qcow2`).

Каталог пакетов: `/Volumes/w11-dev/drivers-build/wdk-signed/`  
Манифест: [wdk_build_manifest.json](file:///Volumes/w11-dev/drivers-build/wdk-signed/wdk_build_manifest.json)

| Компонент | Версия / Класс INF / Старт | Размер | SHA-256 (`wdk_build_manifest.json`) | Каталог / Манифест |
|---|---|---:|---|---|
| **AppleAns** | `1.0.0.5` / `SCSIAdapter` / `StartType=0` (`SCSI Miniport`) | `47 504 B` | `97dc82c51deac3612c942ff8df3d7941786961f7ee009be16dcdf26707406848` | `appleans.cat` |
| **AppleInput** | `1.0.0.5` / `HIDClass` / `StartType=3` (`LowerFilters="Vhf"`, KMDF 1.33) | `54 160 B` | `37f6286ebdfba3ac3a8f41e971650c20093a9bc56b7abea4b8f5f7fc487332bd` | `appleinput.cat` |
| **AppleAgx** | `1.0.0.3` / `Display` / `StartType=3` (`FeatureScore=F9`, `[AppleAgx_Inst.NT]`) | `62 352 B` | `e2a32a2288981da85bfb403ba7d7f84bcf7b1871c3b3113f0d49c31d5474aa1f` | `appleagx.cat` |
| **AppleAudio** | `1.0.0.1` / `MEDIA` / `StartType=3` (ACX + SPB I2C + KMDF 1.33) | `52 112 B` | `44eda7c8058a0da3a588707c53df573111ec38634b304f57b3d63ae84d763653` | `appleaudio.cat` |
| **ApplePower** | `1.0.0.3` / `System` / `StartType=3` (`Extended Base`, `ATC-PHY` DP 1.4, KMDF 1.33) | `66 448 B` | `cf3e5d086c98d590fa33ee7ad12ee809ef71ed2c61e33d14c52e24bb0f53d481` | `applepower.cat` |
| **AppleWlanBt** | `1.0.0.1` / `Net` / `StartType=3` (WiFiCx + BT HCI, KMDF 1.33) | `57 744 B` | `b5d584b93e9981c4007a11ef95ecf23476ac12d569332f9ee5b4e5f86d4e93dc` | `applewlanbt.cat` |
| **AppleCamera** | `1.0.0.1` / `Camera` / `StartType=3` (Apple ISP FW/Setfile + KMDF 1.33) | `51 088 B` | `65e1a8830ffc09ed2c5a0e50adb49d8d7636ba9c1539531e25194446b7c79384` | `applecamera.cat` |
| **AppleAgxVkIcd** | User-Mode Vulkan `1.3.295` ICD (`AppleAgxVkIcd.dll`, `v143` ARM64) | `149 904 B` | `44702c5fbc000b4194e0fca56519a9f9e5c2e76eb5856e39e1c24b21ea554c0e` | `apple_agx_icd.json` |

---

## 2. Детальный технический справочник по драйверам

### 2.1 `AppleAns` — Внутренний NVMe контроллер ANS2 (`drivers/apple-ans/`)
- **Назначение:** StorPort miniport для Apple ANS2 NVMe (SART v2/v3/v4, RTKit v11/v12, NVMMU, 64-tag linear SQ, 4 KiB PRP, M4 IOQ workaround).
- **ACPI `_HID` / `_CID`:**
  - Конкретные SoC: `ACPI\APPL8103` (M1, SARTv2), `ACPI\APPL8112` (M2, SARTv3), `ACPI\APPL6020` (M2 Pro), `ACPI\APPL6021` (M2 Max), `ACPI\APPL8132` (M4, SARTv4), `ACPI\APPL6041` (M4 Max, SARTv3).
  - Общий `_CID`: `ACPI\APPL0003` (без жёсткого `ChipId` — автоопределение SoC по BAR0).
- **Контракт MMIO / IRQ:**
  - **2-range (M1/M2 EL2 handoff):** `[0] = NVMe+NVMMU` (`0x27BCC0000`, `0x60000`), `[1] = Mailbox` (`0x277408000`, `0x4000`), IRQ `724` (M2).
  - **4-range (M4 Max split-BAR):** `[0] = NVMe` (`0x44DCC0000`, `0x10000`), `[1] = NVMMU` (`0x40DCC0000`, `0x60010`), `[2] = ASC+Mbox` (`0x409600000`, `0x88000`, mbox `+0x8000`), `[3] = SART` (`0x40DC50000`, `0xC000`), IRQ `2583 -> SPI 712`.
- **Ключевые параметры INF (`AppleAns.inf`):**
  - `DriverVer=12/03/2026,1.0.0.5`, `StartType=0`, `LoadOrderGroup=SCSI Miniport`.
  - Обязательные ключи сервиса для `storport.sys`:
    ```ini
    HKR,Parameters\PnpInterface,0,0x00010001,1
    HKR,Parameters\PnpInterface,5,0x00010001,1
    HKR,Parameters\PnpInterface,15,0x00010001,1
    HKR,Parameters\PnpInterface,17,0x00010001,1
    HKR,Parameters,BusType,0x00010001,0x00000011
    ```
  - `HKR,Parameters\Device,DmaIdentityOnly,0x00010001,1`.
- **Особенности реализации (`appleans_storport.c`, `ans_scsi.c`, `ans_nvmmu.c`):**
  - 64-битный `StorPortAllocateContiguousMemorySpecifyCacheNode(..., MmCached)` с **физическим 16 KiB выравниванием** (`pa_mis = base_ipa & 0x3FFF`), 1:1 identity DMA на весь `pa_bits` диапазон (до 128 ГБ RAM), `CachesData = TRUE`, `NumberOfPhysicalBreaks = 128`.
  - Полный SCSI-набор для установленной Windows 11: `INQUIRY EVPD 0x00/0x80/0x83/0xB0/0xB1 (Non-Rotating SSD)/0xB2`, `MODE SENSE (6/10)` (`0x08`/`0x1C`/`0x3F`), `UNMAP -> NVMe DSM (TRIM)`, `FUA`, `VERIFY`, `START STOP UNIT`, `SRB_FUNCTION_PNP`/`POWER`/`SHUTDOWN` (`CC.SHN=1` перед выключением).
  - Оптимизация CPU: 64-бит `memzero`/`memcpy`, батч-запись `ANS_NVME_DB_IOCQ` (1 doorbell на прерывание), `O(1)` CTZ аллокация тегов, адаптивный таймер (`5 мс` при активном I/O / `50 мс` в простое).
  - Глобальная телеметрия `volatile ULONG g_ans_diag[16]` (`"ANSD"` = `0x414E5344`).
- **Tier-1 верификация:** `8/8` сьютов, `9 647` проверок с ASan/UBSan (`make -C drivers/apple-ans test`).

### 2.2 `AppleInput` — Клавиатура и трекпад (`drivers/apple-input/`)
- **Назначение:** Единый мультитранспортный KMDF + VHF HID-драйвер встроенной клавиатуры и трекпада.
- **ACPI `_HID`:**
  - `ACPI\APPL0001` — Apple SPI-HID (M1 `J313` через `spi3`).
  - `ACPI\APPL0004` — Apple DockChannel MTP + RTKit (M2 Air `J413`, M2 Pro/Max, M3, M4 Max `T6041`).
- **Контракт MMIO / IRQ (DockChannel MTP):**
  - **M2 Air (`T8112`):** `Mmio[0] IRQ` = `0x24EB14000` (`0x4000`), `Mmio[1] CFG` = `0x24EB30000` (`0x4000`), `Mmio[2] DATA` = `0x24EB34000` (`0x4000`), IRQ `850`.
  - **M4 Max (`T6041`):** `0x514B14000`, `0x514B30000`, `0x514B34000` (+ ASC `0x514600000`), IRQ `776`.
- **Ключевые параметры INF (`AppleInput.inf`):**
  - `DriverVer=12/03/2026,1.0.0.5`, `Class=HIDClass`, `HKR,,LowerFilters,0x00010000,"Vhf"`, `KmdfLibraryVersion=1.33`.
- **Особенности реализации (`apple_input_kmdf.c`, `asi_hid_ptp.c`):**
  - Единый multi-TLC `VHFHANDLE` (`asi_hid_mtp_combo_get_descriptor`, `VID=0x05AC`, `PID=0x0342`):
    - **TLC 1 (Report ID `0x01`, 9 B):** строгий USB HID 1.11 6KRO Boot Keyboard + `Fn`-ремаппинг (Backspace→Del, стрелки→Home/End/PgUp/PgDn, Enter→Insert, `Fn+F1..F12`→Consumer медиа/яркость/громкость); `AsiKbdVhfWriteReport` всегда возвращает `STATUS_SUCCESS`.
    - **TLC 2 (Report ID `0x52`, 3 B):** Consumer Control (Play/Pause, FF/Rewind, Next/Prev, Mute/Vol±, Brightness±).
    - **TLC 3 (Report ID `0x02`, 8 B):** Relative Mouse / Multi-Touch Trackpad (`Wheel` + `AC Pan`): живой декодер Apple **`MTP_REPORT_ID = 0x75`** с субпиксельной Q8-баллистикой, 2-пальцевым вертикальным и горизонтальным скроллом, 2-пальцевым ПКМ, 3-пальцевым СКМ, tap-to-click (1F/2F) и palm rejection.
  - Адаптивный one-shot `WdfExecutionLevelPassive` таймер (`4 мс` при активности / `16 мс` в простое) + пассивный ISR workitem (`WdfWaitLock`) и чистое освобождение кнопок при D0/D3.
- **Tier-1 верификация:** `13/13` сьютов с ASan/UBSan (`make -C drivers/apple-input test`).

### 2.3 `AppleAgx` (`1.0.0.3`) — GPU, DCP Display, External DP Target и Vulkan Escape (`drivers/apple-agx/`)
- **Назначение:** WDDM 3.1/3.2 KMDOD + 4-движковый конвейер на 256 слотов (`TA`/`3D`/`Compute`/`Blit` + коалесинг doorbell + TVB auto-scaling + TDR), динамический P-max boost-губернатор (M1 1278 МГц, M2 1398 МГц, M4 1470 МГц, M4 Max 1578 МГц), DirectFlip/MPO (60/120 Гц ProMotion VSync/ScanLine), **External Target #1** для внешних мониторов USB-C DisplayPort 1.4 Alt-Mode (`4K@60/120Hz` во взаимодействии с `ApplePower 1.0.0.3` `ATC-PHY` и ACPI `ATC0`/`ATC1`), канал **`DxgkDdiEscape` (`ASI_AGX_OP_*`, 10 Asahi-DRM опкодов)** для пользовательского Vulkan ICD, UAT 2 МиБ/32 МиБ large pages + батч-TLBI + zero-copy `_CCA=1`, 64-бит kernel-safe SWAR-блиттер (374 FPS @ 3456×2234 XDR, 502 FPS NEON).
- **ACPI `_HID` / `_CID`:**
  - `ACPI\APG08103` (M1 `G13G`), `ACPI\APG08112` (M2 `G14G`), `ACPI\APG06020` (`G14S`), `ACPI\APG06021` (`G14C`), `ACPI\APG08132` (M4 `G16G`), `ACPI\APG06041` (M4 Max `G16X`), `_CID ACPI\APPL0002` (+ legacy `APPL*_GPU`).
- **Контракт MMIO / IRQ:**
  - **M2 (`T8112`):** `SGX 0x204000000` (`0x4000000`), `SGX_AUX 0x204D00000` (`0x20000`), `GFX_ASC 0x206400000` (`0x6C000`), IRQ `697` (`697..700, 713`).
  - **M4 Max (`T6041`):** `SGX 0x288000000` (`0x3758000`), `SGX_AUX 0x288D00000` (`0x16C000`), `GFX_ASC 0x28A600000` (`0x88000`), IRQs `1481..1507`.
- **Ключевые параметры INF (`AppleAgx.inf`, Wave 3 `1.0.0.3`, `[AppleAgx_Inst.NT]` -> 0 WHQL advisories):**
  ```ini
  [AppleAgx_Inst.NT]
  FeatureScore = F9
  HKR,MemoryManager,Supports64KBPages,0x00010001,1   ; 64 KiB VidMm -> 4 x 16 KiB UAT PTE
  HKR,,DcpPixelFormat,0x00010001,1                   ; 1 = X2R10G10B10 (фикс F-44)
  HKR,,RequireGuestVmid1,0x00010001,1                ; Защита GPU UAT VMID=0 от CPU TLBI
  ```
- **Примечание по `_STA`:** В WinPE (L3/L4) `AGX0._STA = 0x00`, чтобы работал стабильный GOP + `0xc15` EL2 shadow-блиттер; при переходе на KMDOD в установленной Windows 11 `_STA` переводится в `0x0F` (в EL2 `flags & 16` мапит MMIO `AGX0`).
- **Tier-1 верификация:** `make -C drivers/apple-agx test` с ASan/UBSan + `prepare_whql_submission.py --audit` (**0 errors, 0 advisories**).

#### 2.3.1 `drivers/apple-agx-vk/` — Mesa Honeykrisp Vulkan ICD + DXVK / vkd3d-proton мост
- **Назначение:** пользовательский winsys-мост и интеграция **Mesa Honeykrisp Vulkan ICD** с `AppleAgx.sys` (`1.0.0.3`) через `DxgkDdiEscape` (**10 Asahi-DRM опкодов `ASI_AGX_OP_*`**).
- **Игровой стек без EV-сертификата:** связка **`vulkan_asahi.dll` (Honeykrisp ICD) + DXVK (D3D9/10/11) / vkd3d-proton (D3D12)** открывает бесплатный, полностью легальный путь для запуска **CS:GO / CS2** (VAC работает в user-mode) и библиотеки Steam-игр без покупки EV-сертификата и без WHQL-подписи.
- **Верификация и честный статус:** winsys-мост и ABI-контракт постоянно проверяются в `tools/check_stack.py` гейтом **`phase3_driver_apple_agx_vk`** (`make -C drivers/apple-agx-vk test`). Финальная **полная Meson-сборка `vulkan_asahi.dll`** под Windows ARM64 и живая 3D-отладка на железе M2 Air остаются следующим этапом bring-up.

### 2.4 `AppleAudio` — ACX Аудио и DSP защиты динамиков (`drivers/apple-audio/`)
- **Назначение:** ACX-драйвер (`1.0.0.1`) для Apple ADMAC + MCA + DMIC + усилителей динамиков `SN012776` (4× на M2 Air, 6× на M4 Max) и кодека `CS42L83`/`CS42L84` с **обязательным Q31 Speaker Protection DSP** (120 Гц лимитер хода диффузора вуферов, плавный 10 мс mute/unmute ramp без щелчков, zero-FPU IEEE-754 float32↔Q31, чистое восстановление после D0/D3 без залипания `emergency_muted`).
- **ACPI `_HID` / `_CID`:** `ACPI\APA08103`..`ACPI\APA06041`, `_CID ACPI\APPL0005`.
- **Контракт MMIO / IRQ / I2C:**
  - **M2 (`T8112`):** `admac-sio 0x238200000` (`0x34000`, IRQ `760`), `mca-switch 0x238400000` (`0x18000`), усилители `i2c1 (0x38, 0x39)` + `i2c3 (0x3B, 0x3C)`, `CS42L84` на **`i2c3` (`0x4B`)**.
  - **M4 Max (`T6041`):** `admac-base-ns 0x513800000` (IRQ `754`), `admac-leap-ns 0x513300000` (IRQ `757`), усилители `i2c1 (0x38..0x3A)` + `i2c3 (0x3B..0x3D)`, `CS42L84` на **`i2c2` (`0x4B`)**.
- **Безопасность динамиков (Q31 DSP):** DC-blocking фильтр, 120 Гц excursion-лимитер, brickwall-лимитер, кроссовер твитера (`-47 дБ` на 80 Гц), тепловая модель катушки и аппаратный аварийный HW-mute.
- **Ключевые параметры INF (`AppleAudio.inf`, `1.0.0.1`):** `Class=MEDIA`, event-driven WASAPI (`PKEY_AudioEndpoint_Supports_EventDriven_Mode = 1`), интерфейсы `AppleSpeakerRender0` и `AppleMicCapture0`.
- **Tier-1 верификация:** `10/10` сьютов с ASan/UBSan (`make -C drivers/apple-audio test`).

### 2.5 `ApplePower` (`1.0.0.3`) — PEP DVFS 100% Turbo, SMC Батарея/Вентиляторы, `LKSB`/ALS и USB-C PD / `ATC-PHY` (`drivers/apple-power/`)
- **Назначение:** Комплексный системный драйвер (Wave 3 `1.0.0.3`, `StartType=3`) питания, 100% turbo-частот CPU (M2 Air до 2424/3492 МГц, M4 Max до 2890/4512 МГц), тёплого подключения к уже запущенному SMC RTKit (`apple_smc_attach_running` без сброса MTP), батареи (`BattC` через WDM preprocess), подсветки клавиатуры (`LKSB`) и датчика освещённости (ALS), термозащиты (`>= 95 °C` soft / `>= 105 °C` hard), безвентиляторного режима M2 Air, а также USB-C PD (`UcmTcpciCx` с 500 мс таймаутами SPB) и **`ATC-PHY` DisplayPort 1.4 Alt-Mode** (в связке с ACPI **`ATC0`/`ATC1`** и `AppleAgx 1.0.0.3` External Target #1 для внешних мониторов 4K@60/120Hz).
- **ACPI `_HID` (узлы драйвера):**
  - **`ACPI\APPL0006` (`PEP0`):** Windows PoFx PEP, управление DVFS кластеров (строгий контроль границ `Offset + 8 <= Length`, lock-free `__wfi()` в `IDLE_EXECUTE`) и координация Modern Standby S0ix (`_LPI`).
  - **`ACPI\APPL0007` (`SMC0`):** SMC Battery Miniclass (`BattC`), крышка (`MSLD`), подсветка клавиатуры (`LKSB`), ALS, термодатчики и двухвентиляторный PID (fail-safe max-RPM при `>= 95 °C`).
  - **`ACPI\APPL0008` (`UCM0`) + `ATC0`/`ATC1`:** `UcmTcpciCx` + `ATC-PHY` для контроллеров USB-C PD CD3217 / ACE (140W EPR и переключение линий PHY в DP 1.4 Alt-Mode).
- **Tier-1 верификация:** `make -C drivers/apple-power test` с ASan/UBSan (живая проверка `ATC-PHY` и DP Alt-Mode на M2 Air впереди).

### 2.6 `AppleWlanBt` — Broadcom Wi-Fi 6E (WiFiCx) и Bluetooth PCIe (`drivers/apple-wlan-bt/`)
- **Назначение:** WiFiCx / NetAdapterCx + PCIe Bluetooth HCI транспорт (`1.0.0.1`) с полным 64-битным DMA (>32 GiB / >1 TB), 512-слотовыми MsgBuf-кольцами, Wi-Fi 6E 80/160 МГц + AMPDU/BA64, отказоустойчивой загрузкой прошивок/NVRAM/CLM/TxCap (нулевой риск BSOD при отсутствии блобов), PCIe FLR и D0/D3 quiesce.
- **PCI IDs (`PCI0` Root Complex):**
  - **WLAN:** `PCI\VEN_14E4&DEV_4425` (BCM4378 — M1), `DEV_4433` (BCM4387 — M2 Air/Pro/Max), `DEV_4434` (BCM4388 — M2/M3/M4), + ACPI fallback IDs.
  - **Bluetooth PCIe:** `PCI\VEN_14E4&DEV_5F69` (BCM4378), `DEV_5F71` (BCM4387), `DEV_5F72` (BCM4388).
- **Ключевые параметры INF (`AppleWlanBt.inf`, `1.0.0.1`):** `Class=Net`, `BusType=5` (PCI), `MSISupported=1`, `MessageNumberLimit=4`.
- **Tier-1 верификация:** `6/6` сьютов с ASan/UBSan (`make -C drivers/apple-wlan-bt test`).

### 2.7 `AppleCamera` (`1.0.0.1`) — Камера FaceTime HD / Center Stage (Apple ISP, `drivers/apple-camera/`)
- **Назначение:** KMDF 1.33 драйвер камеры Apple ISP (Wave 3 `1.0.0.1`) с 64-битным DART-ISP (`>32 GiB / >1 TB`), RTKit v12 (cold boot + warm attach), 7 IPC-каналами Asahi `apple-isp`, **загрузчиком ISP-прошивки и калибровочных блобов**, **4-слотовой очередью захвата кадров (`1080p/720p NV12/YUY2`)**, регистрацией интерфейса **`KSCATEGORY_VIDEO_CAMERA`**, zero-FPU конвертерами `NV12 -> YUY2/BGRA32` и принудительным отключением сенсора и privacy LED при закрытии/D3.
- **ACPI `_HID` / `_CID`:** `ACPI\APC08103`..`ACPI\APC06041`, `_CID ACPI\APPL000B` (`CAM0`, `_CCA=1`).
- **Контракт MMIO / IRQ:** M2 Air (`T8112`): `0x22A000000` (`0x4000000`), `dart-isp 0x22C4A8000`, IRQ `269`; M4 Max (`T6041`): `0x580000000` (`0x3FF0000`), `dart-isp0 0x5828C0000`, IRQ `646`.
- **Ключевые параметры INF (`AppleCamera.inf`, Wave 3 `1.0.0.1`):** `Class=Camera`, `StartType=3`, `PnpLockdown=1`, `KmdfLibraryVersion=1.33`, `KSCATEGORY_VIDEO_CAMERA`.
- **Tier-1 верификация:** `make -C drivers/apple-camera test` с ASan/UBSan + freestanding `aarch64-pc-windows-msvc` (живая верификация на M2 Air и пользовательский DMFT впереди).

---

## 3. Требования к `firmware-pack`

Некоторые подсистемы Apple Silicon не хранят прошивки во внутреннем ROM — их необходимо подавать из системного раздела macOS (извлекается строго read-only скриптом [extract_macos_firmware.py](../tools/wdk_build/extract_macos_firmware.py), который никогда не записывает бинарники Apple в git-репозиторий и формирует SHA-256 индекс `firmware_manifest.json`).

Структура `/Volumes/w11-dev/images/firmware-pack/` (копируется в `C:\Windows\System32\drivers\asiwin-firmware\` / `AppleFirmware\`):
1. **`j413-vendorfw/tpmtfw-j413.bin` (`79 110 B`) + `firmware.tar` (`32.7 MB`):** прошивка трекпада MTP для M2 Air (`Mac14,2`), подаётся в EL2 через `P_HV_WIN_MTP_FW (0xc16)` по адресу `0xBD2000000` до старта `hv_win_mtp_init()`.
2. **`bcm4387-c2/` (`100` SHA-256 файлов):** прошивки Wi-Fi/BT (`.trx`, `.txt` NVRAM, `.clmb` CLM, `.txcb`, `.bin`/`.ptb` BT PatchRAM) для MacBook Air M2.
3. **`host-active-bcm4388c2-hostomel/` (`13` SHA-256 файлов, `hostomel.trx`, FWID `01-ba1b359c`):** активные прошивки Wi-Fi/BT для MacBook Pro M4 Max (`Mac16,5`).
4. **`isp/` (опциональный read-only discovery для `AppleCamera.sys`):** сканирует `/usr/share/firmware/isp/`, `/usr/standalone/firmware/` и `/System/Library/Firmware/` (плюс `--extra-isp-dir`) в поисках прошивок и setfile-калибровок Apple ISP с записью SHA-256 в `firmware_manifest.json`. Если SIP / Preboot img4 sealing скрывает сырые блобы на macOS (iBoot предзагружает ISP на хосте), скрипт корректно фиксирует `status: "not_present_on_host"` вместе с метаданными IODeviceTree (`isp0`) и **не завершается ошибкой**.
5. **`agx/` (опциональный read-only discovery для `AppleAgx.sys`):** аналогичный read-only поиск прошивки и метаданных GPU `gfx-asc` (плюс `--extra-agx-dir`) с записью IODeviceTree-метаданных и безопасным `not_present_on_host` при SIP-запечатывании.

---

## 4. Чеклист производительности (выход на 90–100% нативного железа)

| Подсистема | Целевая метрика | Обязательные настройки и проверки |
|---|---|---|
| **CPU (M2 8c / M4 Max 16c)** | **95–100% нативного IPC** | 1. Lock-free FIQ fast path в EL2 (без `bhl` на Windows SGI).<br/>2. `CNTVOFF_EL2 = 0` и `VM_TMR_FIQ_ENA_EL2` на всех ядрах.<br/>3. `PPTT` rev 3 с точными размерами L1I/L1D/L2 и 2/3 кластерами для гетерогенного планировщика Windows (`HeteroPolicy`).<br/>4. Активация `PEP0` (`APPL0006`) для вывода P-кластеров на турбо-P-states под нагрузкой. |
| **NVMe (`AppleAns.sys`)** | **3.0–3.4 ГБ/с read, 2.2–2.4 ГБ/с write, 90k+ IOPS** | 1. Полные 64 параллельных тега (`ANS_IO_QUEUE_DEPTH = 64`), `StorSynchronizeFullDuplex`.<br/>2. `MmCached` common buffer + `_CCA = 1` (нулевой cache-flush на пути DMA).<br/>3. 1:1 identity DMA-маппинг (`DmaIdentityOnly = 1`), 4 KiB PRP напрямую без bounce-буферов.<br/>4. Включённый `Write Caching` в Windows Disk Properties и поддержка `FLUSH`/`UNMAP`. |
| **GPU & Display (`AppleAgx.sys`)** | **60/120 Гц без тиринга, 70–90%+ Metal в 3D** | 1. **`VMID = 1`** для Windows Stage-2 vs **`VMID = 0`** для AGX UAT (устраняет 9× падение от TLB shootdowns).<br/>2. `Supports64KBPages = 1` в `AppleAgx.inf` (упаковка 64 KiB VidMm в 4×16 KiB UAT PTE).<br/>3. NEON-блиттер `BGRA8 -> X2R10G10B10` (475 FPS @ XDR) и аппаратный DirectFlip.<br/>4. `dsb oshst` перед `TLBI *OS` в EL2 UAT-брокере (`hv_win_vmid.c`). |
| **USB-C / PCIe** | **Полная скорость xHCI & Wi-Fi 6E** | 1. `_CCA = 1` на `XHC1` и `PCI0`, 64-битный DMA (`HCCPARAMS1.AC64 = 1`) в DART bypass.<br/>2. `MSISupported = 1` (до 4 векторов) на `AppleWlanBt`, чистый пул PCIe MSI `[512..703]` без коллизий с `XHC1` (`704..707`). |
| **Термоконтроль и питание** | **0 троттлинга / 0 перегрева** | 1. Обязательная работа `SMC0` (`APPL0007`) с PID вентиляторов на M4 Max (fail-safe max-RPM при `>= 95 °C`).<br/>2. Работа Q31 DSP-лимитера в `AppleAudio.sys` до снятия HW-mute на `SN012776`. |
