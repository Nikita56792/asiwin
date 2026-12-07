# Дорожная карта и план развития проекта (`ROADMAP_AND_PLAN`)

Документ фиксирует завершённые этапы разработки, текущую фазу стабилизации перед постоянной установкой и последующие вехи вплоть до полной производительности уровня macOS на **M2 Air (`T8112`)** и **M4 Max (`T6041`)**.

> [!NOTE]
> Для детальной поподсистемной матрицы готовности (`M2 Air` vs `M4 Max`) и пошагового чеклиста следующей живой сессии см. [REMAINING_HARDWARE_MASTER_PLAN.md](../docs/REMAINING_HARDWARE_MASTER_PLAN.md). По совместимости приложений (Prism/`--tso`), безопасности Windows Update и легальному пути к WHQL/Anti-Cheat см. [ANTICHEAT_WHQL_AND_COMPATIBILITY.md](../docs/ANTICHEAT_WHQL_AND_COMPATIBILITY.md).

---

## 1. Завершённые фазы (Completed Milestones)

### Фаза 0 — Инфраструктура и 3-уровневая пирамида верификации ✅
- Выполнен аудит 6 референсных репозиториев в `source/` (`windows-on-m1`, `WatariBoot`, `SiliconCamp`, `apple-silicon-windows-aic`, `mesa`, `Windows-driver-samples`).
- Извлечён и провалидирован живой `IODeviceTree` с реального **M4 Max (`Mac16,5` / `T6041`)** (`830/830` областей `IODeviceMemory`) и **M2 Air (`Mac14,2` / `T8112`)**.
- Развёрнуто APFS CoW-хранилище `/Volumes/w11-dev` (`250 GiB` sparsebundle на внешнем Samsung SSD) и 3-слойный стек QEMU:
  - Stock QEMU 11.0.3 (`HVF` / `TCG-EL2` / `QTest` GICv3 oracle `26/26 PASS`),
  - `qemu-watari` 11.1.2 (`AICv1/v2/v3` + `1 TB` RAM + `32 CPU`),
  - `qemu-sptm` (`AICv1/v2` + SPTM, `15/15` qtest PASS).
- Развёрнуты кросс-тулчейн (LLVM 22, `aarch64-elf-gcc`, `iasl`, `swtpm`, `wimlib`, `unicorn`, `rizin`), `env.sh`, `launch_w11_qemu.py` и мастер-раннер `tools/check_stack.py`.

### Фаза 1 — Динамический ACPI (7 SoC) и эмуляция M4 Max ✅
- Реализован freestanding C11 генератор `asi-acpigen` (`MADT` rev 6, `PPTT` rev 3 с L1/L2, `GTDT`, `FADT`, `MCFG`, `DBG2`, `DSDT.asl`) для **7 профилей SoC** (`t6041-16c`, `t6041-14c`, `t8132-10c`, `t8112-8c`, `t6021-12c`, `t8103-8c`, `qemu-m4max`), **`1 086` C-проверок**, `0` ошибок `iasl`.
- Исправлены несоответствия ACPI ↔ INF ↔ железо (единое разбиение SPI без коллизий: PCIe MSI `[512..703]`, `XHC1 704..707`, `XHC2 708..711`, `ANS0 712`, `COM0 713`).

### Фаза 2 — Объединённый EL2-гипервизор, EDK2 `AsiWinPkg` и базовые драйверы ✅
- Собран `unified-m1n1-win` (`AsahiLinux/m1n1` + Windows `vGICv3`, `PSCI`, `VMID=1` GPU UAT изоляция, PCIe/DART/MSI, xHCI, `ASIBOOT0` packager): `12/12` хост-сьютов (`8 678` проверок).
- Реализован нативный EDK2 `AsiWinPkg` (сборка на macOS за `~4.5 с`) для профилей `qemu_virt-pl011`, `t8112-hvc`, `t6041-hvc` (`3.00 MiB` `.fd`).
- Реализованы и протестированы на хосте базовые драйверы `AppleAns`, `AppleInput`, `AppleAgx`.

### Фаза 3 — Полный стек 6 WDK-подписанных драйверов и автоматизация стенда ✅
- Дописаны драйверы `AppleWlanBt` (WiFiCx + PCIe BT), `AppleAudio` (ACX + Q31 Speaker Protection DSP), `ApplePower` (PEP DVFS + SMC + UcmTcpciCx).
- Настроена автоматическая сборка всех 6 драйверов нативным MSVC `14.44` + WDK `10.0.28000.1` (`/W4 /WX`, Release ARM64) в Parallels VM + `inf2cat` + `signtool` SHA-256 (`12/12 PASS`, манифест `wdk_build_manifest.json`).
- Извлечён `firmware-pack` (`113` блобов BCM4388 `hostomel.trx`, `bcm4387-c2`, `j413-vendorfw/tpmtfw-j413.bin`).
- Верифицирован полный установленный образ `win11-arm64-l4-installed.qcow2` со всеми 6 подписанными драйверами в HVF (`40.7 с` до рабочего стола) и TCG-EL2 (`16` ядер, `AsiWinPkg` -> `ntoskrnl.exe`).
- Достигнуто **`27/27 PASS`** в `tools/check_stack.py`.

### Живой аппаратный запуск на реальном M2 Air (`Mac14,2` / `T8112`) — L1 → L4 ✅
- **L1–L2:** USB-C tether (без `m1n1.setup`/`m1n1.hw.pmu`), `AppleVgicSelfTestDxe` **`53/53 PASS`**, все **8 ядер** онлайн (`CYC_OVRD_WFI_MODE(2)`, `PMUVer=0`, lock-free FIQ).
- **L3:** Загрузка Windows 11 ARM64 Setup целиком из RAM (`winram-l4-signed.img`, `701 MiB`), 30-битный true-color shadow-блиттер (`0xc15`, `5c703a7`), **32.7-минутный soak-тест** без сбоев.
- **L4 (Bare-Metal Hardware Bring-Up):**
  - Рабочий **USB-C Порт 1 (`XHC1` / `USBXHCI.SYS`)** при сохранённом отладочном Порте 0 (`skip_mask=0x1`) + `hv_win_xhci_quiesce`.
  - Рабочий **PCIe Root Complex (`PCI0` / `dart-apcie0`)**.
  - Рабочий **внутренний Apple ANS2 NVMe (`ANS0` / `AppleAns.sys`)**: SARTv3 + RTKit v12 handoff (`flags & 4`), исправлены все 5 причин `Code 10 / 0xC00000C2` (включая 64-битный contiguous buffer, `PNPBus` и 16 KiB PA-выравнивание).
  - Рабочие **встроенная клавиатура и трекпад (`AINP` / `AppleInput.sys`)**: SMC + MTP RTKit + `tpmtfw` handoff (`flags & 8`, `0xc16`), `RTKIT_EP_OSLOG` (`dababe7`), 32M `iovad` (`1987c4a`), warm re-attach (`d108569`), `Code 31` one-shot passive timer, WinPE `MsHidKmdf.inf`, декодер `MTP_REPORT_ID=0x75`, чистый 9-байтовый USB HID Keyboard TLC 1 с подтверждёнными сканкодами в `kbdclass`.

### Новая волна реализации (готово к живой проверке на M2 Air) 🟣
- **CRB fTPM 2.0 (`hv_win_tpm.c`):** поддержка `--enable-tpm` (`flags & 32`) + таблица `TPM2` и `ACPI\MSFT0101` (открывает `tpm.msc`, BitLocker и Windows Hello PIN как нативную замену Touch ID).
- **60 Гц full-frame EL2 shadow-блиттер (`0xc15`):** плавный полнокадровый 30-битный вывод без задержек до активации KMDOD.
- **`AppleAgx` D3D12 UMD фундамент (`AppleAgxUmd.dll`) + VSync / DCP Brightness:** базовый каркас пользовательского драйвера, VSync-пейсинг и регулировка яркости экрана.
- **Камера `AppleCamera` (ISP):** базовый драйвер ISP для FaceTime HD 1080p (впереди — полная связка AVStream/MFT + калибровочные блобы macOS).
- **Подсветка клавиатуры (`LKSB` через SMC) + датчик освещённости (ALS)** и опциональный аппаратный **TSO (`--tso`, `HV_WIN_FLAG_TSO`, `flags & 64` на M1–M3)**.
- **Детерминированный SMBIOS UUIDv5 (`AsiWinSmbiosDxe`), защита Windows Update (`harden_windows_update.ps1` + `AsiWinBootGuard`) и упаковщик WHQL (`prepare_whql_submission.py`)**.

---

## 2. Текущая активная фаза — Hardening и выход на 90–100% нативной производительности

Цель текущей фазы — довести систему от успешного WinPE/Setup bring-up до **ежедневно пригодной постоянной установки Windows 11 ARM64** с производительностью, близкой к macOS, по всем подсистемам:

```mermaid
flowchart LR
    H1["1. Готовность к постоянной<br/>установке (WIN11 45-50 ГБ)"]
    H2["2. NVMe & Storage<br/>AppleAns 90-100% (3.4 GB/s)"]
    H3["3. CPU & Thermal<br/>ApplePower PEP DVFS + SMC"]
    H4["4. Display & GPU<br/>AppleAgx KMDOD + VMID=1 + DirectFlip"]
    H5["5. Input / Audio / Net<br/>PTP Multi-Touch, ACX DSP, WiFiCx/BT"]
    H6["6. Dual-Boot & Recovery<br/>ASIBOOT0 + Rollback тесты"]

    H1 --> H2 --> H3 --> H4 --> H5 --> H6
```

### Ключевые задачи фазы Hardening

| Направление | Текущее состояние | Целевой KPI (90–100% железа) | Что закрываем |
|---|---|---|---|
| **Постоянная установка на `WIN11`** | `AppleAns.sys` стартует на реальном M2 NVMe в WinPE | Чистая установка на выделенный раздел 45–50 ГБ без касания macOS APFS | Чеклист `diskpart` / `dism /Apply-Image` / `bcdboot`, проверка загрузки установленной ОС с `ANS0` + автономный `asiwin-t8112-boot.bin`. |
| **NVMe (`AppleAns.sys`)** | Admin + I/O очереди, Identify, 64-tag linear SQ | **≥3.0–3.4 ГБ/с чтение, ≥2.2–2.4 ГБ/с запись, ~90k+ IOPS** | Валидация полных 64 параллельных тегов под `DiskSpd`/`CrystalDiskMark`, минимизация поллинга mailbox (`50 мс` таймер), проверка `FLUSH` / `SYNCHRONIZE CACHE` / `UNMAP` (TRIM) и устойчивости к перезагрузке. |
| **CPU и EL2 (`unified-m1n1-win` + `ApplePower`)** | 8 ядер M2 онлайн, lock-free FIQ, базовые частоты iBoot | **95–100% нативного IPC и максимальных P-states** | Активация узлов `PEP0` (`APPL0006`) и `SMC0` (`APPL0007`) в DSDT (`_STA=0x0F`), управление кластерным DVFS (`0x210E00000`/`0x211E00000`), мониторинг температур и батареи SMC, устранение лишних EL2 traps на горячих путях. |
| **Ввод (`AppleInput.sys`)** | Клавиатура + относительный курсор трекпада `0x75` | **Полноценный Windows Precision Touchpad (жесты, 2-пальцевый скролл, тап)** | Перевод трекпада из режима относительной мыши `0x02` на полноценный PTP TLC (`asi_hid_ptp.c`, 5 контактов, `GetFeature`/`SetFeature`, `Fn`-клавиши медиа/яркости). |
| **Дисплей и GPU (`AppleAgx.sys`)** | 30-битный EL2 shadow-блиттер (`60–77 FPS`), `AGX0 _STA=0` | **Нативный WDDM 3.0 KMDOD + NEON 10-bit + DirectFlip (60/120 Гц)** | Перевод `AGX0` в `_STA=0x0F` на установленной Windows, подключение `AppleAgx.sys` с `Supports64KBPages=1` + `RequireGuestVmid1=1`, регулировка яркости DCP, переход к аппаратной подаче очередей `TA`/`3D`/`Compute`. |
| **Сеть, BT и Аудио (`AppleWlanBt`, `AppleAudio`)** | Драйверы подписаны WDK, `firmware-pack` собран | **Wi-Fi 6E на полной скорости, BT HCI, 4/6-динамиковый звук с DSP-защитой** | Выделение отдельного `Class=Bluetooth` INF для `5F72`/`5F71`/`5F69`, live-валидация загрузки TRX/NVRAM/CLM на BCM4387 (`PCI0`), активация `AUD0` с обязательной проверкой Q31 DSP-лимитера до подачи звука на усилители `SN012776`. |

---

## 3. Следующие крупные вехи (Next Milestones)

### Веха M1 — Постоянная установка и автономный Dual-Boot на M2 Air (`Mac14,2`)
1. Выделение безопасного раздела `WIN11` (45–50 ГБ) в macOS Disk Utility рядом с APFS.
2. Постоянная установка Windows 11 Pro ARM64 (Build 26100/26300) на `WIN11` с предзагруженными 6 драйверами, `AsiWinTestCert.cer` и `AppleFirmware`.
3. Валидация холодного автономного запуска через `asiwin-t8112-boot.bin` (`ASIBOOT0`) из отдельного APFS stub-контейнера (без второго Mac и USB-C кабеля).
4. Стресс-тест надёжности: 10 подряд циклов перезагрузки Windows ↔ macOS, DiskSpd, проверка целостности файловой системы и нулевого влияния на macOS APFS.

### Веха M2 — Живой Bare-Metal Bring-Up на M4 Max (`Mac16,5` / `T6041`)
1. Прохождение безопасной лестницы **L0 → L3** (строго RAM-only с M2 Air в роли read-only USB-C debug host):
   - L1: подтверждение `chip_id=0x6041`, `48 GiB` DRAM @ `0x10000000000`, `SPTM_EMULATION` / `SPTM_NONE`.
   - L2: `AppleVgicSelfTestDxe` `53/53 PASS` на всех **16 ядрах (`4E+6P+6P`)** + 42-bit vGICv3 (`0x5000000000`/`0x5100000000`).
   - L3: `winram-l4-signed.img` до Windows Setup на 16 ядрах с `0xc15` shadow-блиттером.
2. Живая валидация `T6041`-специфичных подсистем:
   - `ANS0` split-BAR (`NVMe 0x44DCC0000` + `NVMMU 0x40DCC0000` + SART + M4 IOQ workaround + `AIC3 2583 -> SPI 712`),
   - 3-кластерный `PEP0` DVFS (`0x210E/211E/212E00000`) + **двухвентиляторный PID (`SMC0`) с fail-safe max-RPM при ≥95 °C**,
   - 6-динамиковая акустика `AUD0` (`SN012776` + `CS42L84` на `i2c2`),
   - BCM4387/4388 `hostomel.trx` через `PCI0` (`ECAM 0x1CB0000000`).
3. L4-установка на внешний USB-C SSD через `XHC1` (`0x38A280000`, `AIC3 1651 -> SPI 704`) и последующий L5 `asiwin-t6041-boot.bin`.

### Веха M3 — Полный WDDM 3D / Compute, внешние дисплеи, S0ix и WHQL / Secure Boot
1. **Полный аппаратный 3D-стек AGX (`G14G` + `G16X`):** пользовательский UMD (`AppleAgxUmd.dll`) для D3D12 Feature Level `12_1` / Shader Model `6.6` и Vulkan `1.4` на базе наработок `mesa-main/src/asahi` (NIR → AGX2 ISA, `Honeykrisp` + `Dozen`), целевой уровень **70–90%+ производительности Metal**.
2. **Полная интеграция `AppleCamera` (AVStream/MFT + ISP-калибровки macOS)** для нативной работы FaceTime HD в Zoom/Teams/браузерах.
3. **Внешние мониторы и USB4/DisplayPort Alt-Mode:** поддержка `ATC-PHY`, `UcmTcpciCx` (`UCM0`, CD3217/ACE 140W EPR) и внешних контроллеров `DCPext` (`dart-dispext0..3`).
4. **Энергосбережение S0ix (Modern Standby):** корректный sleep/wake всех IOP (ANS2, MTP, AGX, SMC) с минимальным расходом батареи в режиме сна.
5. **Официальная подпись Microsoft WHQL + UEFI Secure Boot = ON:** EV-сертификат + Microsoft Partner Center DCH `.cab` (`prepare_whql_submission.py`), `SecureBootDxe` (Microsoft PCA 2011/2023 + PK/KEK/DB), легальный переход на `testsigning=off` и поддержка официальных ARM64-античитов (**Epic EOS ARM64 / Fortnite**, см. [ANTICHEAT_WHQL_AND_COMPATIBILITY.md](../docs/ANTICHEAT_WHQL_AND_COMPATIBILITY.md)).
6. *(Постоянное аппаратное ограничение)* **Touch ID / Secure Enclave (SEP)** навсегда не поддерживается на Windows; официальная нативная замена — **Windows Hello PIN через CRB fTPM 2.0** (см. [REMAINING_HARDWARE_MASTER_PLAN.md](../docs/REMAINING_HARDWARE_MASTER_PLAN.md)).
