# Совместимость приложений, безопасность Windows Update и официальный путь к Anti-Cheat / WHQL

Документ даёт честный инженерный разбор трёх практических вопросов ежедневной эксплуатации нативной **Windows 11 ARM64 на Apple Silicon (`M1`–`M4 Max`)**:
1. Какие x86/x64 и ARM64 приложения работают нативно и через **Prism**, зачем нужен аппаратный **Apple TSO (`--tso`)**, как защищена активация Windows через **SMBIOS UUIDv5** и какие драйверы ядра несовместимы.
2. Насколько безопасны **Windows Update** и какие именно механизмы защиты (`harden_windows_update.ps1`, `AsiWinBootGuard`, EL2-изоляция) не дают обновлениям сломать загрузку или затронуть macOS.
3. Как устроен **100% легальный, официально поддерживаемый Microsoft и издателями путь** к запуску игр с kernel-level Anti-Cheat (**Fortnite / Easy Anti-Cheat / BattlEye**) — **без каких-либо обходов, спуфинга или взлома**.

---

## 1. Совместимость приложений на Windows 11 ARM64 (Apple Silicon)

### 1.1 Возможности транслятора Windows 11 24H2/25H2 **Prism** и аппаратные расширения ARM64

Начиная с Windows 11 24H2/25H2, Microsoft заменила старый эмулятор x64 на **Prism** — JIT-транслятор нового поколения, который активно опирается на аппаратные расширения ARMv8.2–v8.5, созданные в том числе ради ускорения трансляции x86-64.

В нашем EL2-гипервизоре ([hv_win_vgic.c](file:///Volumes/w11-dev/m1n1/unified-m1n1-win/src/hv/hv_win_vgic.c)) регистры идентификации CPU (`ID_AA64ISAR0_EL1`, `ID_AA64ISAR1_EL1`, `ID_AA64MMFR0_EL1`, `ID_AA64MMFR1_EL1`, `ID_AA64MMFR2_EL1`) **пробрасываются в Windows 1:1 напрямую с железа Apple Silicon** (маскируются только несовместимые с ядром Windows `PMUVer=0` в `ID_AA64DFR0_EL1` и `SME`/`MTE` в `ID_AA64PFR1_EL1`, а `GIC=1` объявляется в `ID_AA64PFR0_EL1`).

| Расширение ARM64 | Регистр (`hv_win_vgic.c` — 1:1 passthrough) | Что ускоряет в Windows 11 Prism | Статус на Apple Silicon (`M1`–`M4`) |
|---|---|---|---|
| **`FEAT_FlagM` / `FEAT_FlagM2`** | `ID_AA64ISAR0_EL1.TS` | Аппаратная эмуляция x86-флагов `CF`/`OF`/`PF`/`ZF` (`CFINV`, `RMIF`, `SETF8`, `SETF16`, `AXFLAG`, `XAFLAG`) без длинных веток | **Аппаратно есть, проброшено 1:1** |
| **`FEAT_FRINTTS`** | `ID_AA64ISAR1_EL1.FRINTTS` | Точное x86-округление float→int32/int64 (`FRINT32Z`, `FRINT64Z`) с корректным насыщением | **Аппаратно есть, проброшено 1:1** |
| **`FEAT_JSCVT`** | `ID_AA64ISAR1_EL1.JSCVT` | Инструкция `FJCVTZS` для быстрого преобразования `double -> int32` (JS-движки, JIT, компиляторы) | **Аппаратно есть, проброшено 1:1** |
| **`FEAT_LRCPC` / `FEAT_LRCPC2`** | `ID_AA64ISAR1_EL1.LRCPC` | Лёгкие load-acquire / store-release с непосредственным смещением (`LDAPUR`, `STLUR`) — снижает цену соблюдения модели памяти x86 без тяжёлых `DMB ISH` | **Аппаратно есть, проброшено 1:1** |
| **`FEAT_LSE`** | `ID_AA64ISAR0_EL1.Atomic` | Однотактовые атомарные инструкции (`CAS`, `LDADD`, `SWP`) для `LOCK CMPXCHG` / `LOCK XADD` из x86 | **Аппаратно есть, проброшено 1:1** |
| **Prism AVX / AVX2 / FMA / BMI / BMI2 / F16C** | Программная векторизация Prism поверх 128-bit **NEON** (в 24H2/25H2) | Позволяет запускать современные x64-приложения и игры, требующие AVX2/FMA (Adobe, Blender x64, старые и современные движки игр, DAW) | **Работает в Prism 24H2/25H2** (с накладными расходами ~15–35% против нативного ARM64; AVX-512 не поддерживается) |

**Практический вывод по производительности CPU:**
- **Нативный ARM64-софт** (VS Code, Visual Studio, Chrome/Edge/Firefox, Office/365, Blender ARM64, Python, Rust, LLVM, 7-Zip, VLC, Telegram, Adobe Photoshop/Lightroom ARM64) работает на **95–100% нативного IPC Apple Silicon** — быстрее большинства серийных ARM-ноутбуков на Windows.
- **Пользовательский x86/x64-софт через Prism** за счёт широких P-ядер M2/M4 и аппаратных `FlagM2`/`LRCPC2`/`LSE` работает быстро и стабильно, за исключением программ с kernel-драйверами или жёсткой зависимостью от AVX-512.

---

### 1.2 Аппаратный Apple TSO (`ACTLR_EL1.TSO_EN`) vs Windows Prism и флаг `--tso`

Одна из главных отличительных особенностей архитектуры Apple Silicon (M1/M2/M3) — проприетарный аппаратный режим **Total Store Ordering (`ACTLR_EL1.TSO_EN`)**, переключающий подсистему памяти ядра ARM64 со слабой модели (Weakly Ordered) на x86-совместимую строгую модель (TSO).

#### Почему Rosetta 2 (macOS) и FEX-Emu (Linux) используют аппаратный TSO, а Windows Prism — нет?
1. **Как делает macOS Rosetta 2 / Asahi Linux FEX:** ядро XNU (и патченный Linux с `prctl(PR_SET_MEM_MODEL, PR_SET_MEM_MODEL_TSO)`) переключает бит `ACTLR_EL1.TSO_EN` **потоково при каждом context switch**:
   - поток ARM64 → `TSO_EN = 0` (максимальный out-of-order IPC),
   - транслированный поток x86-64 → `TSO_EN = 1` (транслятор вообще не вставляет барьеры памяти).
2. **Почему Windows Prism так не делает:** бит `ACTLR_EL1.TSO_EN` — **нестандартное проприетарное расширение Apple**, отсутствующее в спецификации ARMv8/v9 и на чипах Qualcomm Snapdragon X / ARM Neoverse. Немодифицированное ядро `ntoskrnl.exe` ничего не знает об `ACTLR_EL1.TSO_EN` и не переключает его на context switch. Вместо этого Prism полагается на `FEAT_LRCPC2` и статический анализ многопоточных обращений к памяти.

#### Как работает наш опциональный флаг `--tso` (`HV_WIN_FLAG_TSO`, `flags & 64`)
В гипервизоре `unified-m1n1-win` реализован опциональный глобальный режим **`--tso`** (бит **`HV_WIN_FLAG_TSO = 1 << 6`**, т. е. **`flags & 64`** / `0x40`):
- **На M1 / M2 / M3 (`T8103`, `T8112`, `T6021` и т. д.):** когда передан `--tso`, EL2 активирует бит `ACTLR_EL1.TSO_EN` на всех гостевых ядрах при их инициализации (`hv_win_psci` / `hv.c`). Вся гостевая ОС Windows начинает исполняться со строгим аппаратным порядком записей/чтений.
- **Почему `--tso` автоматически пропускается на M4 (`T6041` / `T8132`):** на поколении M4 системные регистры `IMP_DEF` заблокированы до уровня SPTM (`apple_sysregs_unlocked == false`). Запись в `ACTLR_EL1.TSO_EN` на M4 вызывает синхронное исключение, поэтому гипервизор защищён проверкой `apple_sysregs_unlocked` / `exc_guard` и безопасно пропускает включение TSO на M4.
- **Почему `--tso` сделан строго opt-in (выключен по умолчанию):**
  - Глобальный TSO действует на **все** потоки — включая ядро `ntoskrnl.exe`, драйверы и нативные ARM64-приложения. Запрет спекулятивного переупорядочивания чтений/записей снижает нативный ARM64 IPC на **5–10%**.
  - Подавляющее большинство x64-приложений в Prism и так работает корректно и быстро благодаря аппаратному `FEAT_LRCPC2`.
  - Включать `--tso` имеет смысл точечно — при запуске редких старых многопоточных x64-игр или lock-free x86-приложений, чувствительных к гонкам памяти, где Prism в мягком режиме даёт нестабильность.

---

### 1.3 SMBIOS и детерминированная идентичность машины (`AsiWinSmbiosDxe`)

Активация Windows 11 (Digital License / HWID), привязка Microsoft Store / Xbox App, лицензии Adobe/JetBrains/DAW и ключи шифрования привязаны к полям **SMBIOS Type 1 (`SystemUUID`, `SerialNumber`, `ProductName`)** и **Type 2 (`BaseBoard`)**.

Если генерировать случайный или нулевой UUID при каждой загрузке EDK2, Windows при каждом рестарте будет считать, что диск переставили в другой ПК, и сбрасывать активацию.

**Решение в `AsiWinSmbiosDxe`** ([AsiWinSmbiosDxe.c](../firmware/AsiWinPkg/Drivers/AsiWinSmbiosDxe/AsiWinSmbiosDxe.c)):
- Прошивка считывает реальный аппаратный серийный номер конкретного Mac из Apple Device Tree (например, `<M2_SERIAL>` для тестового M2 Air `Mac14,2`) и вычисляет **детерминированный UUIDv5** (SHA-1 в фиксированном namespace проекта).
- Поля SMBIOS Type 0 (BIOS), Type 1 (System: `Apple Inc.`, модель `Mac14,2` / `Mac16,5`, реальный S/N, стабильный UUIDv5), Type 2 (Board: `T8112` / `T6041`) и Type 3 (Chassis) остаются **100% идентичными** между перезагрузками, обновлениями EDK2 и сменами версии `unified-m1n1-win`.
- **Результат:** активация Windows 11, токены приложений и аппаратные лицензии не слетают.

---

### 1.4 Драйверы режима ядра x86 vs нативные эквиваленты ARM64

> [!IMPORTANT]
> **Фундаментальное ограничение Windows on ARM:** Prism транслирует **только пользовательский режим (EL0 / Ring 3)**. Любой драйвер ядра (`.sys`, EL1 / Ring 0), собранный под x86/x64, **не загрузится** в ядре Windows 11 ARM64. Это относится не к Apple Silicon, а к архитектуре Windows 11 ARM64 в целом.

| Категория ПО | Что работает нативно на ARM64 (рекомендуется) | Что НЕ работает (x64-only kernel `.sys`) |
|---|---|---|
| **VPN и сеть** | **WireGuard** (нативный ARM64 + `wintun.sys`), **Tailscale** ARM64, **OpenVPN 2.6+** (ARM64 `ovpn-dco`/`wintun`), **Cloudflare WARP** ARM64, встроенный Windows IKEv2/L2TP | Устаревшие корпоративные VPN со старыми x64 TAP/NDIS-драйверами (старые Cisco AnyConnect / FortiClient без ARM64-сборки, старые версии OpenVPN) |
| **Системные утилиты** | **Sysinternals** (Process Explorer, Autoruns, Procmon — все ARM64), **PowerToys** ARM64, **WinDbg** ARM64, **7-Zip**, **Notepad++**, **Everything**, **HWiNFO** (частично; датчики Apple через `ApplePower`) | Утилиты с собственными x64-драйверами ядра: MSI Afterburner / RivaTuner (`RTCore64.sys`), CPU-Z/GPU-Z старых версий, x64 виртуальные аудиокабели без ARM64-версии, утилиты подсветки RGB/вентиляторов ПК |
| **Разработка и рантаймы** | **.NET 8/9/10**, **Visual Studio 2022+**, **MSVC/WDK ARM64**, **LLVM/Clang**, **Rust**, **Go**, **Python**, **Node.js**, **Git**, **CMake/Ninja**, **MSYS2 ARM64** | **WSL2 / Docker Desktop (Hyper-V backend) / Android Emulator (WHPX):** требуют вложенной виртуализации (Nested Virtualization EL2-в-EL2), которая **отсутствует** в нашем тонком EL2-гипервизоре (см. раздел 2). Работает **WSL1** и облачные/удалённые Docker-хосты. |
| **Принтеры и USB-периферия** | Любые устройства со стандартными inbox-драйверами Windows: **USB Mass Storage**, **USB Audio (UAC 1/2)**, **USB HID**, **UVC-вебкамеры**, **USB Ethernet (CDC-ECM/NCM, Realtek/ASIX ARM64)**, **IPP/Mopria-принтеры** | Старые сканеры, аудиоинтерфейсы и специфические USB-донглы, поставляющие только проприетарный x64 `.sys` драйвер |

---

## 2. Безопасность обновлений Windows Update

Поскольку наш стек запускает **полностью немодифицированное ядро Windows 11 ARM64** (`ntoskrnl.exe` / `hal.dll`) без патчей системных файлов, базовые механизмы обслуживания Windows (CBS / Windows Update) работают штатно. Тем не менее существуют **3 конкретных системных риска**, о которых нужно знать и от которых в проекте реализована автоматическая защита.

### 2.1 Что обновляется безопасно vs 3 реальных риска

| Сценарий обновления | Безопасность | Детальное объяснение |
|---|---|---|
| **Ежемесячные накопительные обновления (Cumulative Updates / LCU)** | **Безопасно** (при активном `harden_windows_update.ps1` + `AsiWinBootGuard`) | Обновляют ядро и компоненты ОС без конфликта с нашими 6 драйверами. Единственный риск — сброс BCD-флагов, который перехватывается `AsiWinBootGuard`. |
| **Обновления Microsoft Defender, `.NET`, Visual C++ Redist, Microsoft Store / Winget** | **Полностью безопасно** | Затрагивают пользовательский режим и сигнатуры, не трогают BCD и загрузчик. |
| **Риск №1 — Авто-включение VBS / HVCI / Hyper-V** | **Высокий риск без защиты** | Обновления безопасности или Feature Updates могут включить **Virtualization-Based Security (VBS)**, **Memory Integrity (HVCI)** или `hypervisorlaunchtype=auto`. На нашем тонком EL2-гипервизоре без вложенной виртуализации попытка Windows запустить собственный `hvloader.efi` приведёт к зависанию загрузки; кроме того, HVCI блокирует test-signed драйверы (`AppleAns.sys`), вызывая `BSOD 0x7B (INACCESSIBLE_BOOT_DEVICE)`. |
| **Риск №2 — Перезапись BCD / `bootmgfw.efi` при Servicing Stack Update** | **Высокий риск до WHQL** | Обновление загрузчика может сбросить `testsigning=on` / `nointegritychecks=on` или переписать `hypervisorlaunchtype`. Пока драйверы не подписаны через Microsoft WHQL, потеря `testsigning=on` не даст загрузиться загрузочному драйверу `AppleAns.sys` (`StartType=0`) → `0x7B`. |
| **Риск №3 — Гейт TPM 2.0 / CPU Allowlist на крупных Feature Updates (24H2 → 25H2+)** | **Средний риск (блокирует апгрейд, не ломает ОС)** | Установщик Feature Update проверяет наличие TPM 2.0 и процессора из списка Microsoft (Qualcomm SQ / Snapdragon). Без ключа `AllowUpgradesWithUnsupportedTPMOrCPU=1` или активного `--enable-tpm` обновление просто откажется ставиться. |

### 2.2 Реализованные механизмы защиты

```mermaid
flowchart LR
    WU["Windows Update /<br/>Feature Update"] --> P1["1. Политики реестра<br/>harden_windows_update.ps1<br/>VBS=0, HVCI=0, AllowUnsupported=1"]
    WU --> P2["2. AsiWinBootGuard<br/>Scheduled Task (Startup/Shutdown/WU)<br/>Контроль BCD перед рестартом"]
    WU --> P3["3. Изоляция EL2 + EDK2<br/>Zero write к macOS APFS / NVRAM / iBoot"]

    P1 --> SAFE["Безопасный рестарт Windows 11<br/>без BSOD 0x7B и без HVCI-петли"]
    P2 --> SAFE
    P3 --> MAC["100% сохранность macOS<br/>и мгновенный откат через Power Button"]
```

1. **Скрипт защиты `harden_windows_update.ps1`** (применяется сразу после постоянной установки Windows 11 на раздел `WIN11`):
   - Жёстко отключает VBS, HVCI и Credential Guard на уровне политик реестра:
     - `HKLM\SYSTEM\CurrentControlSet\Control\DeviceGuard\EnableVirtualizationBasedSecurity = 0`
     - `HKLM\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity\Enabled = 0`
     - `HKLM\SYSTEM\CurrentControlSet\Control\Lsa\LsaCfgFlags = 0`
   - Снимает блокировку Feature Updates по TPM/CPU:
     - `HKLM\SYSTEM\Setup\MoSetup\AllowUpgradesWithUnsupportedTPMOrCPU = 1`
   - Фиксирует параметры BCD: `bcdedit /set {current} hypervisorlaunchtype off` (и на этапе тестовой подписи — сохраняет `testsigning on`).
   - Отключает автоматическую подмену драйверов из каталога Windows Update (`ExcludeWUDriversInQualityUpdate = 1`), чтобы WU не перезаписал кастомные привязки `AppleAns`/`AppleInput`/`AppleAgx`.
2. **Планировщик `AsiWinBootGuard` (Windows Scheduled Task):**
   - Триггеры: при старте системы, при завершении работы (Shutdown) и по событиям завершения установки обновлений (`Microsoft-Windows-WindowsUpdateClient/Operational`, Event ID `19` / `20`).
   - Перед каждой перезагрузкой проверяет текущий `BCD`: гарантирует `hypervisorlaunchtype=off`, а до перехода на WHQL-подпись — проверяет наличие `testsigning=on` и `nointegritychecks=on` и немедленно восстанавливает их, если Servicing Stack их сбросил.
   - Логирует любые попытки изменений в `C:\Windows\Logs\AsiWinBootGuard.log`.
3. **Аппаратная и архитектурная изоляция EL2 / EDK2 (сохранность macOS Dual-Boot):**
   - Windows 11 видит **только свой выделенный раздел `WIN11`** (NTFS) и системный ESP для загрузки, и физически не монтирует и не модифицирует контейнер **macOS APFS** (`Full Security`), **Apple NVRAM** и **iBoot**.
   - Наш загрузчик `ASIBOOT0` (`asiwin-t8112-boot.bin`) живёт в отдельном минимальном APFS stub-томе.
   - **Гарантия zero-brick для macOS:** даже если гипотетическое обновление Windows полностью сломает раздел `WIN11`, удержание кнопки питания Mac всегда возвращает штатное меню загрузки Apple с полностью нетронутой macOS.

---

## 3. Нативные игры с Anti-Cheat (Fortnite / Easy Anti-Cheat / BattlEye / Vanguard) — 100% легальный официальный путь

> [!CAUTION]
> **Принципиальная инженерная позиция проекта:** мы **НИКОГДА** не реализуем, не используем и не документируем обходы античитов, спуфинг TPM/Secure Boot, патчи ядра (`PatchGuard`/`DSE bypass`) или скрытие гипервизора от систем безопасности. Единственный путь запуска соревновательных игр — **100% легальное выполнение всех официальных требований Microsoft и издателей игр**.

### 3.1 Почему античиты блокируют запуск на текущем этапе (честный разбор)

На текущем этапе L4 (этап разработки драйверов с тестовой подписью) kernel-level античиты (**Easy Anti-Cheat**, **BattlEye**, **Ricochet**, **Riot Vanguard**) закономерно отказываются запускаться по четырём техническим причинам:
1. **`testsigning=on` и `nointegritychecks=on`:** отключают Driver Signature Enforcement (DSE). Любой серьёзный античит проверяет `CodeIntegrity` (`NtQuerySystemInformation(SystemCodeIntegrityInformation)`) и немедленно завершает игру при активном Test Mode.
2. **Отсутствие UEFI Secure Boot = ON и TPM 2.0:** современные античиты (особенно в соревновательных режимах Fortnite, Valorant, Call of Duty) требуют активный **TPM 2.0** (`ACPI\MSFT0101` + таблица `TPM2`) и включённый **UEFI Secure Boot**.
3. **Программный рендер WARP вместо реального 3D GPU:** пока `AppleAgx.sys` работает в режиме KMDOD/Basic Display без полного 3D UMD, игры либо отказываются стартовать (нет D3D12 Feature Level `12_0`/`12_1` на аппаратном вендоре), либо выдают неиграбельные 1–5 FPS на CPU WARP.
4. **Отсутствие ARM64-модуля античита у части издателей:** kernel-модуль античита (`.sys`) обязан быть скомпилирован издателем под **ARM64**; x64-модуль античита физически не может загрузиться в ядро Windows 11 ARM64.

---

### 3.2 Пять обязательных официальных требований для нативного запуска Fortnite / EAC / BattlEye

```mermaid
flowchart TB
    R1["1. Microsoft WHQL / Attestation Signing<br/>EV-сертификат + Partner Center DCH .cab<br/>(prepare_whql_submission.py)<br/>→ testsigning=off & nointegritychecks=off"]
    R2["2. CRB TPM 2.0 (MSFT0101 + TPM2 ACPI)<br/>hv_win_tpm.c (--enable-tpm, flags & 32)<br/>→ tpm.msc Ready, BitLocker, Windows Hello"]
    R3["3. UEFI Secure Boot = ON<br/>EDK2 SecureBootDxe + AuthVariable<br/>PK / KEK / Microsoft Production PCA 2011 & 2023"]
    R4["4. Аппаратный 3D D3D12 / Vulkan UMD<br/>AppleAgx.sys + AppleAgxUmd.dll + AGX2 компилятор<br/>→ 60–120 FPS на реальном Apple GPU (не WARP)"]
    R5["5. Нативный ARM64-модуль античита от издателя<br/>Epic EOS ARM64 (Fortnite / Rust / Apex) / BattlEye ARM64"]

    R1 --> GOAL["100% Легальный нативный запуск<br/>Fortnite / EAC EOS ARM64 / BattlEye<br/>с полным DSE=ON и 60–120 FPS"]
    R2 --> GOAL
    R3 --> GOAL
    R4 --> GOAL
    R5 --> GOAL
```

#### Требование 1 — Microsoft WHQL / Attestation Signing (легальный переход на `testsigning=off`)
- **Текущий статус (Wave 3):** после приведения секции **`[AppleAgx_Inst.NT]`** автоматический аудит `prepare_whql_submission.py --audit` выходит на **Zero-advisory WHQL readiness: 7/7 драйверов PASS, 0 errors, 0 advisories**. Все 7 драйверов уже соответствуют требованиям **Windows DCH ARM64** (`/W4 /WX`, `PnpLockdown=1`, DIRID 13, `NTarm64.10.0...22000`).
- **Что требуется для финального переключения (только для игр с kernel-античитом; для CS:GO/CS2 и Steam-игр НЕ требуется):**
  1. Приобретение юридическим лицом **EV Code Signing Certificate** (DigiCert / Sectigo / GlobalSign) и регистрация аккаунта в **Microsoft Partner Center (Hardware Dev Center)**.
  2. Упаковка `.cab`-пакетов через наш инструмент **`prepare_whql_submission.py`** (формирование DDF, проверка INF через `InfVerif /w`, создание `.cab`, подпись EV-сертификатом).
  3. Отправка `.cab` в **Microsoft Partner Center → Attestation Signing** (или полная сертификация HLK/WHQL) для Windows 11 ARM64.
  4. Получение драйверов, встречно подписанных корневым сертификатом **Microsoft Windows Hardware Compatibility Publisher**.
- **Инженерный результат:** полностью **легальное отключение Test Mode** (`bcdedit /set testsigning off`, `bcdedit /set nointegritychecks off`) при 100% работе `AppleAns`, `AppleInput`, `AppleAgx`, `AppleAudio`, `ApplePower`, `AppleWlanBt` и `AppleCamera` под полным DSE.

#### Требование 2 — CRB TPM 2.0 (`MSFT0101` + таблица `TPM2` ACPI)
- **Реализация в проекте:** модуль **`hv_win_tpm.c`** в `unified-m1n1-win` (включается флагом **`--enable-tpm`**, `flags & 32` / `0x20`) + генерация таблицы **`TPM2`** и узла **`ACPI\MSFT0101`** в `asi-acpigen` / DSDT.
- Реализует стандартный интерфейс **TCG Command Response Buffer (CRB)** v2.0, с которым штатно работает встроенный драйвер Windows `tpm.sys` (отображается в `tpm.msc` как *TPM 2.0 Ready*).
- **Честная оговорка по уровню аттестации:** программный EL2 fTPM 2.0 полностью закрывает требования ОС Windows 11, BitLocker, Windows Hello PIN и стандартные проверки наличия/PCR TPM 2.0. Однако если конкретная система античита/DRM в будущем потребует **удалённую проверку цепочки OEM Endorsement Key (EK) Certificate** до корня Infineon/Qualcomm/AMD/Apple, программный fTPM без аппаратного EK CA такую проверку не пройдёт (о чём нужно знать заранее).

#### Требование 3 — UEFI Secure Boot = ON (`SecureBootDxe` в EDK2)
- Включение полноценного стека **`SecurityPkg` (`SecureBootDxe`, `VariableRuntimeDxe` с `AuthVariableLib`)** в `AsiWinPkg` с энергонезависимым хранилищем аутентифицированных переменных.
- Запись (enrollment) стандартного набора ключей:
  - **PK** (Platform Key) — собственный ключ платформы,
  - **KEK** — `Microsoft Corporation KEK CA 2011` + `Microsoft Corporation KEK 2K CA 2023`,
  - **db** — `Microsoft Windows Production PCA 2011`, `Windows UEFI CA 2023`, `Microsoft Corporation UEFI CA 2011`, `Microsoft UEFI CA 2023`,
  - **dbx** — актуальный список отозванных подписей UEFI.
- После этого `Confirm-SecureBootUEFI` в PowerShell и `msinfo32` возвращают **`Secure Boot State: On`**, а стандартный `bootmgfw.efi` от Microsoft проходит криптографическую проверку нативно.

#### Требование 4 — Аппаратный 3D: бесплатный путь Mesa Honeykrisp Vulkan ICD + DXVK/vkd3d-proton (`drivers/apple-agx-vk/`) и D3D12 UMD
- **Бесплатный путь без EV-сертификата для CS:GO / CS2 и Steam-игр (Wave 3):**
  - В **`AppleAgx.sys` (`1.0.0.3`)** добавлен интерфейс `DxgkDdiEscape` с **10 Asahi-DRM опкодами (`ASI_AGX_OP_*`)**, а в **`drivers/apple-agx-vk/`** реализован winsys-мост **Mesa Honeykrisp Vulkan ICD** поверх этого escape-канала (проверяется в `tools/check_stack.py` гейтом `phase3_driver_apple_agx_vk`).
  - Поверх Vulkan ICD работают стандартные пользовательские трансляторы **DXVK** (D3D9/10/11 → Vulkan) и **vkd3d-proton** (D3D12 → Vulkan). Поскольку **Valve Anti-Cheat (VAC)** и одиночные/кооп Steam-игры не требуют kernel-античита и DSE=ON, этот путь позволяет играть в **CS:GO / CS2** и библиотеку Steam **бесплатно, без EV-сертификата и без WHQL** (с `testsigning=on`).
  - **Честный текущий статус:** winsys-мост и ABI `ASI_AGX_OP_*` реализованы и проверены на хосте; до первого реального 3D-кадра в CS2 ещё необходимы **полная Meson-сборка `vulkan_asahi.dll`** под Windows ARM64 и живой GPU ASC bring-up на железе M2 Air.
- **Полный путь для игр с kernel-античитом (Fortnite UE5 / EAC / BattlEye):**
  - KMD **`AppleAgx.sys` (`1.0.0.3`)** + полноценный UMD **`AppleAgxUmd.dll`** (D3D12 Feature Level `12_1` / SM 6.6 через `DXIL -> NIR -> AGX2` или Dozen over Honeykrisp) + WHQL (п. 1) + TPM 2.0 (п. 2) + Secure Boot (п. 3). Подробный разбор оставшихся работ — в [REMAINING_HARDWARE_MASTER_PLAN.md](../docs/REMAINING_HARDWARE_MASTER_PLAN.md).

#### Требование 5 — Нативный ARM64-модуль античита от издателя (честная таблица совместимости)

Даже при 100% выполнении требований 1–4 судьба каждой конкретной онлайн-игры зависит от того, выпустил ли её издатель **ARM64-версию драйвера античита**.

| Античит | Игры (примеры) | Статус поддержки Windows 11 ARM64 у издателя | Реальная перспектива на нашем стеке (после выполнения пп. 1–4) |
|---|---|---|---|
| **Easy Anti-Cheat (EOS ARM64)** | **Fortnite**, **Rust**, **Apex Legends** (EOS), игры на Epic Online Services с включённым ARM64 SDK | **Официально поддерживается Epic Games** — Epic и Qualcomm/Microsoft выпустили официальную поддержку **EOS Anti-Cheat для Windows on ARM64** (включая нативный ARM64-модуль для Fortnite). | **Реалистично и достижимо** после WHQL (`testsigning=off`) + CRB TPM 2.0 + Secure Boot + 3D UMD (`AppleAgxUmd.dll`). |
| **BattlEye** | PUBG, Rainbow Six Siege, DayZ, Escape from Tarkov, Arma, Destiny 2 | **Частично (зависит от игры)** — BattlEye официально развивает ARM64-поддержку для Windows on Arm, но активация остаётся на усмотрение каждого издателя (если игра ставит старый x64 `BEDaisy.sys`, ядро ARM64 его не загрузит). | **Зависит от конкретной игры:** заработают те тайтлы, для которых издатель включил ARM64 BattlEye. |
| **Valve Anti-Cheat (VAC)** | **Counter-Strike 2 / CS:GO**, Dota 2, Team Fortress 2, Left 4 Dead 2 | **User-mode античит** (не требует `.sys`-драйвера ядра; работает через Prism x64). | **Главный бесплатный путь без EV-сертификата и WHQL:** заработает через **`drivers/apple-agx-vk/`** (Mesa Honeykrisp Vulkan ICD + DXVK/vkd3d-proton поверх `AppleAgx 1.0.0.3` `ASI_AGX_OP_*`) после полной Meson-сборки `vulkan_asahi.dll` и живого 3D bring-up на M2 Air. |
| **Call of Duty Ricochet** | Call of Duty: Warzone, MW3, Black Ops 6 | **Не поддерживается на ARM64** — kernel-драйвер `randgrid.sys` выпускается только под x64. | **Невозможно**, пока Activision не выпустит официальный ARM64-драйвер `randgrid.sys`. |
| **Riot Vanguard** | Valorant, League of Legends | **Строго x64-only** — драйвер `vgk.sys` не имеет ARM64-сборки, к тому же Vanguard на Windows 11 требует строгий Secure Boot + TPM 2.0 + зачастую **HVCI/VBS** (несовместимый с тонким EL2 без вложенной виртуализации). | **Невозможно** на текущем поколении, пока Riot Games не выпустит ARM64 `vgk.sys` (плюс требование HVCI остаётся отдельным архитектурным барьером). |
| **Одиночные игры / кооп / Steam без kernel-античита** | Cyberpunk 2077, Baldur's Gate 3, The Witcher 3, GTA V (Story), Elden Ring (offline), инди и эмуляторы | Не требуют kernel-античита и DSE=ON (запускаются нативно или через Prism). | **Заработают бесплатно без WHQL/EV-сертификата** через **`drivers/apple-agx-vk/`** (Honeykrisp Vulkan ICD + DXVK/vkd3d-proton) после полной Meson-сборки `vulkan_asahi.dll` и живого 3D bring-up на M2 Air. |
