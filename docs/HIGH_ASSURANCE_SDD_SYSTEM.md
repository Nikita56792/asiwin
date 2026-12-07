# High-Assurance Software Engineering (HASE) и Specification-Driven Development (SDD) для нативной Windows 11 ARM64 на Apple Silicon

Инженерный стандарт разработки, верификации и самовосстановления (self-healing) для bare-metal стека **EL2-гипервизор (`unified-m1n1-win`) → EDK2 (`AsiWinPkg`) + динамический ACPI (`asi-acpigen`) → 7 WDK-драйверов ядра ARM64 → User-Mode Vulkan ICD (`AppleAgxVkIcd`) → инструменты live bring-up**.

> **Философия «Lean High-Assurance»:** максимальная математическая и аппаратная строгость при **нулевой водопадной бюрократии**. Каждое правило безопасности либо проверяется компилятором (`_Static_assert`, `/W4 /WX`), либо исполняется автоматически за `< 0.1 с` верификатором [verify_specs.py](../tools/verify_specs.py) поверх единого источника правды [hardware_contracts.json](../specs/hardware_contracts.json).

---

## Содержание

1. [Почему одних unit-тестов недостаточно на голом железе (8 классов реальных отказов)](#1-почему-одних-unit-тестов-недостаточно-на-голом-железе-8-классов-реальных-отказов)
2. [Методология «Lean High-Assurance» (HASE + SDD)](#2-методология-lean-high-assurance-hase--sdd)
   - [2.1 Design by Contract (DbC) и спецификация как Single Source of Truth (SSOT)](#21-design-by-contract-dbc-и-спецификация-как-single-source-of-truth-ssot)
   - [2.2 10 правил безопасности ядра (адаптация NASA JPL Power of 10 / DO-178C / seL4 для C11 WDK и EL2)](#22-10-правил-безопасности-ядра-адаптация-nasa-jpl-power-of-10--do-178c--sel4-для-c11-wdk-и-el2)
3. [За пределами unit-тестов: закрытие «Untested Exception Gap»](#3-за-пределами-unit-тестов-закрытие-untested-exception-gap)
   - [3.1 Пирамида верификации (Tier 0 – Tier 4)](#31-пирамида-верификации-tier-0--tier-4)
   - [3.2 Автоматизированная межслойная проверка контрактов (`specs/` + `verify_specs.py`)](#32-автоматизированная-межслойная-проверка-контрактов-specs--verify_specspy)
   - [3.3 Pre-Bringup FMEA и деревья отказов (Fault Trees)](#33-pre-bringup-fmea-и-деревья-отказов-fault-trees)
   - [3.4 Property-Based, Negative и Fuzz-тестирование на границах доверия](#34-property-based-negative-и-fuzz-тестирование-на-границах-доверия)
   - [3.5 Инъекция отказов (Fault Injection)](#35-инъекция-отказов-fault-injection)
   - [3.6 Паттерны самовосстановления (Runtime Self-Healing) и Graceful Degradation](#36-паттерны-самовосстановления-runtime-self-healing-и-graceful-degradation)
4. [Оптимальный мультиагентный SDD-конвейер (до 10 параллельных агентов)](#4-оптимальный-мультиагентный-sdd-конвейер-до-10-параллельных-агентов)
5. [Definition of Done (DoD) и быстрые команды](#5-definition-of-done-dod-и-быстрые-команды)

---

## 1. Почему одних unit-тестов недостаточно на голом железе (8 классов реальных отказов)

Host unit-тесты на macOS (`make test`) необходимы, но принципиально **слепы** к целому классу дефектов bare-metal стека: в пользовательском процессе macOS нет уровней IRQL, нет различия между 4 KiB виртуальными страницами и 16 KiB физическим выравниванием DMA, нет `SError` от выхода за пределы MMIO-апертуры, нет дрейфа между 5 независимыми слоями (`EL2 ↔ ACPI ↔ INF ↔ KMD ↔ UMD`) и нет физической катушки динамика, сгорающей за 50 мс от постоянной составляющей (DC offset).

Каждый из 8 классов ниже уже приводил к реальным отказам в нашем проекте (см. [PROBLEMS_AND_SOLUTIONS.md](../docs/PROBLEMS_AND_SOLUTIONS.md)) и служит прямым обоснованием архитектуры HASE + SDD:

| # | Класс bare-metal дефекта | Почему host unit-тест его пропустит | Реальный инцидент в нашем проекте | Инженерная защита в HASE + SDD |
|---|---|---|---|---|
| **1** | **Нарушения IRQL** (`PASSIVE` / `APC` / `DISPATCH` / `DIRQL` / `HIGH_LEVEL`) и FPU в ядре | В user-space macOS нет page fault при обращении к paged-памяти на `DISPATCH_LEVEL` и нет FPU/NEON-ловушек ядра | `BugCheck 0xA` в `HalProcessorIdle` / `KfRaiseIrql`; необходимость lock-free FIQ fast path (`d23b062`) и lock-free `__wfi()` в `apple_pep.c` | Строгая матрица IRQL в спецификации, статический запрет `float`/`double` во всех kernel `.c` (`verify_specs.py` #5), 100% целочисленный Q28/Q30/Q31 DSP |
| **2** | **PA-выравнивание DMA против VA-выравнивания** и лимиты физической адресации | В host-тестах `malloc()`/`aligned_alloc()` выравнивает VA и мок возвращает `PA == VA` | **`AppleAns` `Code 10 / 0xC00000C2` на M2:** Windows ARM64 использует страницы **4 KiB** (12 бит), а очереди ANS2 требуют **16 KiB PA** (14 бит) → выравнивание по VA падало в **75% загрузок**; а `StorPortGetUncachedExtension` (`< 4 GiB`) всегда возвращал `NULL` при DRAM `>= 32 GiB` | Явный контракт PA vs VA + 64-bit `StorPortAllocateContiguousMemorySpecifyCacheNode` + проверка `ANS_QUEUE_ALIGN` и `StorPortGetPhysicalAddress` (`verify_specs.py` #6) |
| **3** | **Выход за MMIO-апертуру и SoC-специфичные `SError`** | Мок-регистры в тестах часто не моделируют точную длину ACPI `_CRS` и аппаратные `SError` разных кристаллов | **`PEP0` offset `0x440F8`:** запись в `0x440F8` вызывает немедленный `SError` на **T6041 (M4 Max)**, а на **M2 (T8112)** апертура ACPI равна `0x40000` (`< 0x44100`) | Контракт `Offset + Width <= Length` на каждый MMIO-доступ + таблица SoC-errata (`skip_misc_440f8 = true` для T604x, `verify_specs.py` #8) |
| **4** | **Межслойный дрейф ABI / MMIO / IRQ / INF** (`EL2 ↔ ACPI ↔ INF ↔ KMD ↔ UMD`) | Каждый модуль компилируется и проходит собственные тесты со своими локальными заголовками/моками | **24B vs 32B escape-заголовок** между `AppleAgx.sys` и `AppleAgxVkIcd.dll`; отсутствие `PnpInterface 0,5,15,17` и `BusType=0x11` в `AppleAns.inf` (`storport.sys @ 0x6802c`); несоответствие `_HID` в `profiles.c` и `.inf` | Единый заголовок SSOT (`agx_drm_uapi.h`), `_Static_assert` размеров, перекрёстная проверка ACPI ↔ INF ↔ SLN ↔ `wdk_build_manifest.json` (`verify_specs.py` #2, #3, #13, #14, #15) |
| **5** | **Гонки конкурентности, teardown и warm-reboot** | Unit-тесты выполняются последовательно в одном потоке с «чистым» стартом процесса | Потерянные SGI (`BugCheck 0x101`) из-за очистки `IPI_SR_PENDING` *после* drain; порча стека при warm reboot без `if (read_sctlr() & SCTLR_M) return;`; обрыв USB-C tether при `skip_mask = 0u` в `hv_win_xhci.c` | Идемпотентный `quiesce()` (`USBCMD.RS=0`), строгий порядок очистки флагов, автоматическая проверка `skip_mask = 1u` (`verify_specs.py` #11) |
| **6** | **Недоверенные пользовательские и прошивные блобы** | Позитивные тесты подают только корректные структуры с правильной длиной | Потенциальный OOB/LPE при битом `DxgkDdiEscape` (сырые `userptr`, переполнение `payload_size`), усечённых `IM4P`/`CISP` прошивках ISP, мусорных SCSI `UNMAP`/`EVPD` или HID/MTP пакетах `0x75` | Zero-userptr в wire-структурах (`verify_specs.py` #3), `MBZ` (Must Be Zero) для всех `pad`/`reserved`, `safe_add`/`safe_mul`, обязательные negative/fuzz-тесты |
| **7** | **Физическая защита оборудования и данных** | Софт не чувствует реальной температуры катушек, SPMI-записи в PMU или стирания APFS | Риск выгорания 4/6 динамиков MacBook без `SN012776` лимитера; скрытая запись в PMU при импорте `m1n1.setup` (`reset_panic_counter()`); перегрев M4 Max без 2-fan PID fail-safe | Аппаратно-независимый Q31 DSP + `emergency_muted` (`verify_specs.py` #7), AST-запрет `m1n1.setup`/`m1n1.hw.pmu` (`verify_specs.py` #12), защита `winram.img` и `source/` (#15) |
| **8** | **Дрейф ОС после обновлений (Post-Update OS Drift)** | Интеграционные тесты проверяют «свежий» образ, а не систему после Cumulative/Feature Update 25H2/26H2 | Windows Update может включить VBS/HVCI внутри EL2 или сбросить `hypervisorlaunchtype=off` / `testsigning`, приводя к незагружаемой системе | Самовосстанавливающийся `AsiWinBootGuard` с триггерами Boot + Shutdown + WindowsUpdateClient ([harden_windows_update.ps1](../tools/wdk_build/harden_windows_update.ps1), `verify_specs.py` #10) |

---

## 2. Методология «Lean High-Assurance» (HASE + SDD)

Классические авиакосмические стандарты (DO-178C DAL-A, Common Criteria EAL7) дают высочайшую надёжность, но в исходном виде замедляют разработку бумажными таблицами трассируемости. Наша адаптация **Lean High-Assurance** берёт их **инженерное ядро** — формальные контракты, ограниченное подмножество C11, FMEA и машинную верификацию — и превращает его в **быстрый автоматизированный цикл**, где стоимость проверки равна десяткам миллисекунд.

### 2.1 Design by Contract (DbC) и спецификация как Single Source of Truth (SSOT)

Любая подсистема, интерфейс или драйвер проектируются **от спецификации к коду (Spec-First)** и фиксируют четыре обязательных элемента контракта (шаблон — [TEMPLATE_FEATURE_SPEC.md](../specs/TEMPLATE_FEATURE_SPEC.md)):

1. **Preconditions (Предусловия):** что обязана гарантировать вызывающая сторона (диапазоны, выравнивание PA/VA, `IRQL <= ...`, `pad == 0`, состояние питания `D0`). На границах доверия (`Usermode → KMD`, `FW/ACPI → Driver`, `Guest EL1 → Hypervisor EL2`) предусловия **всегда** проверяются в рантайме с возвратом детерминированного кода ошибки — без `BUGCHECK` и без доверия вызывающему.
2. **Postconditions (Постусловия):** что гарантирует реализация при возврате `OK` (валидные хэндлы, обновлённые аппаратные барьеры, `TLBI` сброшен) и при **любой ошибке** (атомарный откат — *zero partial side-effects*, ноль утечек памяти/хэндлов/спинлоков).
3. **Invariants (Инварианты):** свойства, истинные в любой момент жизни системы (например: `MMIO`-окна разных устройств не пересекаются; порт USB-C 0 защищён `skip_mask & 1`; `sizeof(asi_agx_escape_hdr_t) == 32`; `g_ans_diag[0] == 0x414E5344`).
4. **Failure Contracts (Контракты отказов):** явное определение безопасного деградированного состояния (safe-fail) для *каждой* ветки ошибки. Неопределённое поведение (`UB`) и «молчаливое игнорирование ошибки» запрещены.

**Принцип SSOT (Single Source of Truth):**
- Контракт описывается **в одном месте**: машиночитаемый реестр [hardware_contracts.json](../specs/hardware_contracts.json) и канонические заголовочные файлы (например, [agx_drm_uapi.h](../drivers/apple-agx/render3d/agx_drm_uapi.h), [asi_acpi.h](../acpi/include/asi_acpi.h)).
- Потребители **включают** канонический заголовок (`#include "../../apple-agx/render3d/agx_drm_uapi.h"`), а не копируют структуры. Любое дублирование `struct asi_agx_escape_hdr` или `ASI_AGX_ESC_MAGIC` немедленно блокируется `verify_specs.py`.

---

### 2.2 10 правил безопасности ядра (адаптация NASA JPL Power of 10 / DO-178C / seL4 для C11 WDK и EL2)

Адаптация [NASA JPL Power of 10](https://en.wikipedia.org/wiki/The_Power_of_10:_Rules_for_Developing_Safety-Critical_Code), принципов функциональной корректности **seL4** и требований **DO-178C** под freestanding C11, WDK ARM64 (`/W4 /WX`) и гипервизор EL2:

| # | Правило (AsiWin Kernel Safety Rule) | Техническое требование в C11 WDK / EL2 | Как проверяется |
|---|---|---|---|
| **R1** | **Простой поток управления** | Запрещены рекурсия, `setjmp`/`longjmp` и спагетти-переходы. Допускается единственный структурированный шаблон `goto fail_cleanup;` (вперёд, в порядке, обратном захвату ресурсов) для гарантированного отката. | Code review, Red-Team audit, статический анализ стека |
| **R2** | **Жёстко ограниченные циклы (Bounded Loops)** | Каждый цикл (особенно MMIO/RTKit/ASC-поллинг, разбор HID/SCSI/IM4P) **обязан** иметь статическую верхнюю границу итераций и/или монотонный таймаут (`CNTPCT_EL0` / `KeQueryPerformanceCounter`). Никаких `while (reg & BUSY) {}`. | FMEA, fault injection (залипший регистр = таймаут, не hang) |
| **R3** | **Ноль динамических аллокаций на hot / ISR / DPC-путях** | Все кольца, DMA-буферы, контексты и таблицы предвыделяются на `DriverEntry` / `EvtDevicePrepareHardware` (`PASSIVE_LEVEL`). В `StartIo`, `DxgkDdiSubmitCommand`, `DPC`, `ISR`, `FIQ` — строго `0` вызовов `ExAllocatePool*`/`malloc`. | IRQL-контракт в Spec + аудит hot-path |
| **R4** | **Строгие аннотации IRQL и Zero-FPU в ядре** | Каждая kernel-функция документирует допустимый IRQL (`PASSIVE` / `APC` / `DISPATCH` / `DIRQL` / `HIGH_LEVEL`; SAL `_IRQL_requires_max_`). В kernel `.c` строго запрещены `float`/`double` (только fixed-point Q28/Q30/Q31, 64-bit аккумуляторы). | `verify_specs.py` #5 (0 `float`/`double` в 41 kernel `.c` файлах) |
| **R5** | **Высокая плотность compile-time и boundary-проверок** | Все wire/ABI-структуры закрыты `_Static_assert(sizeof(...) == ...)`; все внешние входы (UMD, ACPI `_CRS`, прошивки, регистры) валидируются по длине, magic, версии и `MBZ`-полям. | Компилятор C11 + `verify_specs.py` #3 |
| **R6** | **Проверенная целочисленная арифметика (`safe_add` / `safe_mul`)** | Все вычисления смещений, размеров страниц (`count * 16384`), LBA-диапазонов (`lba + blocks`) и длин вложенных записей (`IM4P`, `MTP 0x75`, `VM_BIND`) выполняются с явной защитой от wrap-around (`a > UINT64_MAX - b`). | Negative/fuzz-тесты с `UINT32_MAX` / `UINT64_MAX` |
| **R7** | **Явные контракты выравнивания (`PA` vs `VA`)** | Если железо требует выравнивания `> 4 KiB` (ANS2/NVMMU/UAT **16 KiB**), выравнивание обязано считаться по **физическому адресу (PA)** через `StorPortGetPhysicalAddress` / `MmGetPhysicalAddress`, а не по VA. Все ABI-структуры естественно выровнены по 8 байт без неявного padding. | `_Static_assert` + `verify_specs.py` #6 + тесты на невыровненных PA |
| **R8** | **Zero Raw Pointers через границы привилегий** | Запрещено передавать сырые user-space указатели (`userptr`, `void*`) внутри структур `DxgkDdiEscape` / `METHOD_BUFFERED` IOCTL. Используются только плоские батч-буферы фиксированной ширины (`ASI_AGX_MAX_BINDS_PER_OP = 16`). | `verify_specs.py` #3 (запрет `*` и `userptr` в `agx_drm_uapi.h`) |
| **R9** | **Проверка каждого статуса + атомарный Rollback** | Ни один возвращаемый `NTSTATUS` / `asi_*_status_t` не игнорируется. Ошибка на шаге `k` из `N` (например, 7-й бинд в `ASI_AGX_OP_VM_BIND` или 2-й BAR в `PrepareHardware`) откатывает шаги `0..k-1`. | Fault injection тесты с отказом на шаге `k` |
| **R10** | **Ноль предупреждений + машинная верификация SSOT** | WDK ARM64 собирается с `/W4 /WX`, host C11 — с `-Wall -Wextra -Werror`, DCH INF строго с `PnpLockdown=1` и `.NT`-декорациями, `verify_specs.py` — 100% PASS. | WDK MSBuild + `verify_specs.py` (#2, #14, #15) + `check_stack.py` |

---

## 3. За пределами unit-тестов: закрытие «Untested Exception Gap»

### 3.1 Пирамида верификации (Tier 0 – Tier 4)

```mermaid
flowchart TD
    T0["Tier 0: Машинная проверка контрактов SSOT<br/>specs/hardware_contracts.json + tools/verify_specs.py (< 0.1 с, 15 гейтов)"]
    T1["Tier 1: Сборка + Unit + Property/Negative/Fuzz + Fault Injection<br/>/W4 /WX, -Werror, малформленные входы, симуляция HW-таймаутов и rollback"]
    T2["Tier 2: Изолированные оракулы QEMU / QTest / EL2-цепочка<br/>tools/check_stack.py (27+ гейтов): GICv3, AICv1/2/3, 1 TB M4 Max, EDK2 53/53"]
    T3["Tier 3: Живой RAM-Only Bring-Up на реальном Mac (L1–L3)<br/>m2_live_l2.py + m2_win_inspect.py (нулевой риск для APFS/PMU/NVRAM)"]
    T4["Tier 4: Подписанный L4/L5 образ + Soak + Post-Update Hardening<br/>WDK SHA-256 sync, 30+ мин soak, AsiWinBootGuard, live hardware verification"]

    T0 --> T1 --> T2 --> T3 --> T4
```

### 3.2 Автоматизированная межслойная проверка контрактов (`specs/` + `verify_specs.py`)

Верификатор [verify_specs.py](../tools/verify_specs.py) закрывает разрыв между слоями за **~60 миллисекунд** (без `pip` и внешних зависимостей) и реализует **15 реальных проверок**:

| # | Идентификатор проверки | Что именно проверяет на реальных файлах репозитория | Какую реальную катастрофу предотвращает |
|---|---|---|---|
| 01 | `spec_schema_integrity` | Валидность `hardware_contracts.json` и наличие `specs/README.md`, `TEMPLATE_FEATURE_SPEC.md` | Повреждение SSOT-спецификации |
| 02 | `inf_dch_and_decoration` | Все 7 `.inf`: `PnpLockdown=1`, `NTarm64.10.0...22000`, `DestinationDirs=13`, 0 недекорированных DDInstall, `StartType`, 54 HW IDs, `AppleAns` `PnpInterface 0,5,15,17` + `BusType=0x11` + `DmaIdentityOnly=1`, `AppleInput` `LowerFilters=Vhf`, `AppleAgx` `RequireGuestVmid1`/`DcpPixelFormat`/`Supports64KBPages` | `Code 10`, отказ Inf2Cat/WHQL, потеря boot-старта NVMe, битый 10-bit цвет |
| 03 | `agx_kmd_icd_abi` | Единый `agx_drm_uapi.h` (`0x58474153`, 32B header, опкоды `1..11`, 15 `_Static_assert`), 0 `userptr`/`*` в wire-структурах, `#include` без дублирования в `asahi_drm_win32_uapi.h`, покрытие всех 11 опкодов в `agx_drm_bridge.c` и `agx_device_win32.c` | Дрейф ABI (24B vs 32B), LPE через сырые user-указатели |
| 04 | `vk_icd_manifest_and_exports` | `apple_agx_icd.json` (`1.0.1`, Vulkan `1.3.295`, `is_portability_driver=false`) и 4 обязательных экспорта Khronos в `AppleAgxVkIcd.def` | Невидимый Vulkan ICD в `vulkan-1.dll` |
| 05 | `kernel_zero_fpu_and_safe_c` | Статический скан всех 41 kernel `.c` файлов (с удалением комментариев/строк): `0` токенов `float`/`double`, `0` вызовов `gets`/`strcpy`/`strcat`/`sprintf`/`vsprintf` | FPU-ловушки на `DISPATCH_LEVEL`, переполнение стека/буфера ядра |
| 06 | `apple_ans_pa_align_and_diag` | Наличие `ANS_QUEUE_ALIGN`, `StorPortGetPhysicalAddress`, `StorPortAllocateContiguousMemorySpecifyCacheNode`, `PNPBus`, `g_ans_diag` в `appleans_storport.c` | Регрессия `0xC00000C2` (75% отказов PA-выравнивания и `<4 GiB` DMA) |
| 07 | `apple_audio_q31_protection` | Наличие Q31 brickwall limiter, `excursion_limit_q31`, `SPEAKER_TRIP_*`, `emergency_muted`, `SN012776_REG_LIM_CFG0` в `apple-audio/core/` | Физическое повреждение динамиков MacBook |
| 08 | `apple_power_pep_440f8_guard` | Наличие `.skip_misc_440f8 = true` (T604x) в `apple_dvfs_pep.c` и проверки апертуры `0x440F8` в `apple_pep.c` | Немедленный `SError` на M4 Max и OOB MMIO на M2 |
| 09 | `apple_agx_tdr_self_healing` | Машина состояний TDR (`AGX_TDR_HEALTHY` → `HANG_DETECTED` → `agx_fw_tdr_recover` → `FATAL_ADAPTER_REMOVED`) в `agx_fw_queue.c` | Зависание GPU и `BugCheck 0x116` при TDR-шторме |
| 10 | `windows_update_boot_guard` | Присутствие `AsiWinBootGuard`, VBS/HVCI=0, `AllowUpgradesWithUnsupportedTPMOrCPU`, `hypervisorlaunchtype`/`vsmlaunchtype` в `harden_windows_update.ps1` | Кирпич/BSOD после Windows Update |
| 11 | `m1n1_xhci_port0_protection` | Защита USB-C Port 0 (`u32 skip_mask = 1u;` + динамический `uartproxy_iodev`, запрет `skip_mask = 0u;`) в `unified-m1n1-win/src/hv/hv_win_xhci.c` | Мгновенный обрыв USB-C debug tether и `SError` |
| 12 | `bringup_pmu_zero_write_guard` | AST-анализ 5 live-скриптов в `bringup/`: 0 импортов `m1n1.setup` / `m1n1.hw.pmu` + наличие runtime `sys.modules` guard | Несанкционированная SPMI-запись в PMU |
| 13 | `acpi_soc_mmio_irq_and_inf_match` | Парсинг `asi_acpi.h` и всех 7 профилей `profiles.c` (47 устройств, 127 MMIO-окон): 0 меж-устройственных MMIO-пересечений, 0 дубликатов IRQ, строгие границы SPI `32..1019`, 0 «сиротских» ACPI `_HID`/`_CID` без драйвера в `.inf` | Конфликты ресурсов Windows PnP (`Code 12`), потерянные прерывания, мёртвые устройства |
| 14 | `sln_and_vcxproj_sync` | Синхронизация `AsiWinDrivers.sln` со всеми 8 проектами ARM64 (7 kernel + `AppleAgxVkIcd`) и конфигурацией `Release|ARM64` | Пропуск драйвера при пакетной WDK-сборке |
| 15 | `wdk_manifest_and_protected_paths` | Синхронизация `DriverVer`, `inf_sha256`, `icd_json_sha256`, подписи и экспортов в `wdk_build_manifest.json` с исходниками + сохранность `source/` и базовых образов (`--verify-image-sha` сверяет SHA-256 `winram.img` за `0.27 с`) | Попадание устаревших `.inf`/`.sys` в L4-образ, случайная порча `source/` или базового `winram.img` |

---

### 3.3 Pre-Bringup FMEA и деревья отказов (Fault Trees)

Перед любым включением нового устройства на реальном Mac (L1–L4) заполняется **FMEA (Failure Modes and Effects Analysis)** в разделе 5 спецификации. Ниже — базовая матрица FMEA критических подсистем проекта:

| Подсистема | Режим отказа (Failure Mode) | Потенциальный эффект | Критичность | Обнаружение | Митигация / Safe-Fail | Машинный гейт |
|---|---|---|---|---|---|---|
| **EL2 xHCI** (`hv_win_xhci.c`) | Перевод `dart-usb0` в bypass при живом USB-C tether | Мгновенная потеря отладчика + `SError` | **P0 (Critical)** | Live tether drop | `skip_mask = 1u \| (1u << (uartproxy_iodev - IODEV_USB0))`, `hv_win_xhci_quiesce()` при выходе | `verify_specs.py` #11, `test_hv_win` |
| **AppleAns** (`ANS0`) | Невыровненный PA очереди (`& 0x3FFF != 0`) или 32-bit DMA | `Code 10 / 0xC00000C2` в 75–100% загрузок | **P0 (Critical)** | `g_ans_diag[7]` / `g_ans_diag[12]` | 64-bit contiguous alloc + расчёт `pa_pad` по `StorPortGetPhysicalAddress` | `verify_specs.py` #6, `make test` |
| **AppleAudio** (`SN012776`) | DC-offset, клиппинг или перегрев катушек динамиков | Физическое сгорание динамиков за мс | **P0 (Hardware)** | Q31 DC-EMA / RMS temp / amp fault | 4-ступенчатый Q31 DSP + 32-sample zero-ramp + `emergency_muted` на всех усилителях | `verify_specs.py` #5, #7, `make test` |
| **ApplePower** (`PEP0` / `SMC0`) | Запись `0x440F8` на T6041 или выход за `0x40000` на M2; отказ PID вентиляторов | `SError` / перегрев SoC | **P0 (Hardware)** | Aperture check, SMC temp `>= 95 °C` | `skip_misc_440f8 = true`, guard `Offset + 8 <= Length`, fail-safe `max-RPM` при `>= 95 °C` | `verify_specs.py` #8, `make test` |
| **AppleAgx** (KMD ↔ ICD) | Несовпадение ABI-буфера, зависание GPU-шейдера, TDR-шторм | `BugCheck 0x116` / LPE | **P1 (High)** | Magic/size check, TDR watchdog 2 с | Единый `agx_drm_uapi.h`, context-isolated `agx_fw_tdr_recover`, storm budget → `FATAL_ADAPTER_REMOVED` | `verify_specs.py` #3, #9, `make test` |
| **Windows Update** | Автоматическое включение VBS/HVCI или сброс BCD | Незагружаемая Windows под EL2 | **P1 (High)** | `AsiWinBootGuard.log`, BCD audit | Задача `\AsiWinBootGuard` (Boot + Shutdown + WU events) восстанавливает BCD и реестр | `verify_specs.py` #10 |
| **Bring-Up Tools** | Импорт `m1n1.setup` / запись в `/dev/*` | Нежелательная запись SPMI в PMU или повреждение APFS | **P0 (Data Loss)** | AST + `sys.modules` assert | Запрет `m1n1.setup`/`m1n1.hw.pmu`, RAM-only по умолчанию, запрет записи в APFS/NVRAM | `verify_specs.py` #12, `test_asiwin_tether.py` |

**Правило дерева отказов (Fault Tree Top-Event):** для каждого Top-Event уровня P0 («Потеря данных macOS», «Повреждение железа», «Необратимый обрыв tether», «BugCheck при загрузке ОС») требуется **минимум два независимых барьера защиты (Defense in Depth)** — статический (до запуска) и динамический (в рантайме).

---

### 3.4 Property-Based, Negative и Fuzz-тестирование на границах доверия

Для каждой подсистемы, принимающей данные извне (user-mode, прошивки, USB/HID, SCSI, ACPI), host-набор тестов обязан включать **минимум 5 категорий негативных/фаззинговых проверок**:

1. **Malformed `DxgkDdiEscape` / IOCTL (`AppleAgx` / `AppleAgxVkIcd`):**
   - буфер меньше `sizeof(asi_agx_escape_hdr_t)` (`0, 1, 24, 31` байт);
   - неверный `magic` / `version`, неизвестный `op` (`0`, `12`, `0xFFFFFFFF`);
   - ненулевые `flags` / `reserved` / `pad` (нарушение MBZ);
   - `payload_size > avail_payload` и `num_binds > ASI_AGX_MAX_BINDS_PER_OP`;
   - невыровненные (`% 16384 != 0`) `gpu_va` / `bo_offset` / `range` и переполнение `gpu_va + range`.
2. **Malformed HID / DockChannel MTP (`AppleInput`):**
   - усечённый пакет `MTP_REPORT_ID = 0x75` (`len < 38` или `38 + num_fingers * 30 > len`);
   - `num_fingers = 255`, аномальные координаты `INT16_MIN`/`INT16_MAX`, ладонь (`contact_type = 7`), пустой `touch_major = 0`.
3. **Malformed SCSI `UNMAP` / `EVPD` / `READ`/`WRITE` (`AppleAns`):**
   - `UNMAP` с усечённым заголовком/дескриптором, нулевым числом блоков или LBA за границей namespace;
   - переполнение `lba + sector_count` (`UINT64_MAX`), неподдерживаемая страница EVPD.
4. **Malformed Firmware Blobs (`AppleCamera` IM4P/CISP, `AppleWlanBt` Broadcom `trx`/NVRAM/CLM):**
   - битая ASN.1/DER длина в `IM4P`, отрицательные/переполненные смещения секций, нулевой размер, отсутствие файла прошивки.
5. **Partial-Failure Rollback (Атомарность пакетных операций):**
   - инъекция ошибки на `k`-м элементе batch `VM_BIND` (или при инициализации 3-го кластера `PEP0`) → проверка, что все `0..k-1` откатились, счётчики ссылок (`bind_count`) и выделенная память строго вернулись в исходное состояние.

---

### 3.5 Инъекция отказов (Fault Injection)

Поскольку реальное железо отказывает непредсказуемо, драйверные core-слои проектируются с тонким HAL/ops-интерфейсом, позволяющим в host-тестах целенаправленно инъецировать отказы:

- **Аппаратные таймауты:** «залипший» бит готовности RTKit / NVMe `CSTS.RDY` / ASC doorbell → драйвер завершает цикл по верхней границе, возвращает `TIMEOUT` и логирует этап сбоя, не зависая навечно.
- **Ошибки DMA / MMIO:** отказ `AllocateContiguous` или `MmioCount == 0` → чистый откат без разыменования `NULL` и без утечки уже замапленных BAR.
- **GPU Hang & TDR-шторм (`AppleAgx`):** симуляция зависания контекста `> 2000 мс` → `AGX_TDR_HANG_DETECTED` → `agx_fw_tdr_recover()` сбрасывает только зависший контекст; `AGX_FW_MAX_CONSECUTIVE_TDR` подряд → контролируемый переход в `AGX_TDR_FATAL_ADAPTER_REMOVED` (без BSOD).
- **Отсутствие опциональных прошивок (`AppleCamera`, `AppleWlanBt`, `AppleAgx` UMD):** драйвер не валит загрузку Windows и не блокирует PnP-стек.
- **Внезапное извлечение кабеля / Surprise Removal (`ApplePower` ATC-PHY, `USBXHCI`, `AppleInput`):** мгновенная остановка DMA/опроса, безопасный возврат в idle/detach, готовность к повторному подключению.

---

### 3.6 Паттерны самовосстановления (Runtime Self-Healing) и Graceful Degradation

Высокая надёжность на голом железе — это не только «отсутствие багов», но и **способность системы автоматически пережить аномалию без потери данных и без синего экрана**:

1. **Context-Isolated TDR + Storm Budget (`AppleAgx`):**
   - В [agx_fw_queue.c](../drivers/apple-agx/render3d/agx_fw_queue.c) зависание одного 3D/Compute-контекста изолируется и сбрасывается без убийства дисплейного scanout (`DCP`), а при прогрессе работы счётчик шторма сбрасывается. При исчерпании бюджета адаптер мягко переводится в `AGX_TDR_FATAL_ADAPTER_REMOVED`.
2. **Аппаратный Fail-Safe для динамиков (`AppleAudio`):**
   - В [apple_speaker_dsp.h](../drivers/apple-audio/core/apple_speaker_dsp.h) и [apple_codecs.h](../drivers/apple-audio/core/apple_codecs.h) любой триггер (`SPEAKER_TRIP_OVER_TEMP | SPEAKER_TRIP_DC_FAULT | SPEAKER_TRIP_AMP_FAULT`) за 32 сэмпла (0.67 мс) плавно уводит сигнал в ноль и выставляет `emergency_muted` на всех `SN012776`, исключая щелчки и перегорание.
3. **Тепловой Fail-Safe вентиляторов (`ApplePower`):**
   - При достижении `>= 95 °C` или отказе PID-контура контроллер `SMC0` безусловно выводит оба вентилятора на `max-RPM`. При `MmioCount == 0` или урезанной апертуре `PEP0` мягко деградирует без `SError`.
4. **Самовосстанавливающийся загрузчик (`AsiWinBootGuard`):**
   - Скрипт [harden_windows_update.ps1](../tools/wdk_build/harden_windows_update.ps1) устанавливает задачу `\AsiWinBootGuard` с тремя триггерами: **Boot**, **Shutdown/Reboot (`EventID 1074/109`)** и **WindowsUpdateClient (`EventID 19/20/43`)**. Даже если накопительное обновление Windows перепишет BCD или включит VBS/HVCI, `AsiWinBootGuard` автоматически вылечит настройки **до** перезагрузки.
5. **Graceful Degraded Mode при отсутствии опциональных блобов:**
   - Отсутствие прошивок ISP (`AppleCamera`), Broadcom (`AppleWlanBt`) или 3D UMD (`AppleAgx` → KMDOD 2D/DirectFlip) переводит подсистему в безопасный деградированный режим, оставляя систему полностью загружаемой и управляемой.
6. **Структурированная кольцевая телеметрия без сериал-консоли:**
   - Глобальные структуры фиксированного формата с magic-сигнатурой (`g_ans_diag[16]` с `0x414E5344` в `AppleAns`, `ASI_DEVICE_CONTEXT` в `AppleInput`, `agx_fw_tdr_state` в `AppleAgx`) позволяют за **0.05 секунды** читать состояние драйвера напрямую из живой RAM через `m2_win_inspect.py` без WinDbg и без остановки системы.

---

## 4. Оптимальный мультиагентный SDD-конвейер (до 10 параллельных агентов)

Параллельная работа до 10 специализированных ИИ-агентов (или инженеров) ускоряет разработку на порядок **только при условии жёсткой изоляции владения и машинных контрактов**. Без них параллелизм порождает merge-конфликты и межслойный дрейф (как в истории с 24B vs 32B escape-заголовком).

```mermaid
flowchart LR
    P1["Фаза 1: Spec-First<br/>Заморозка specs/*.md и<br/>hardware_contracts.json"]
    P2["Фаза 2: Disjoint Ownership<br/>Раздача непересекающихся<br/>директорий 6–10 агентам"]
    P3["Фаза 3: Parallel Build<br/>Реализация + Negative/Fuzz<br/>+ Fault Injection тесты"]
    P4["Фаза 4: Red-Team & Gate<br/>Независимый аудит +<br/>verify_specs.py + check_stack.py"]
    P5["Фаза 5: Consolidation<br/>WDK Parallels build,<br/>manifest SHA-256, L4 image"]

    P1 --> P2 --> P3 --> P4 --> P5
```

### Матрица непересекающегося владения (Disjoint Ownership Matrix, до 10 агентов)

| Слот агента | Роль | Эксклюзивная зона владения (Write Scope) | Читаемые контракты (Read-Only SSOT) |
|---|---|---|---|
| **A1** | EL2 Hypervisor (`unified-m1n1-win`) | `/Volumes/w11-dev/m1n1/unified-m1n1-win/`, `hypervisor/` | `specs/hardware_contracts.json`, `acpi/include/asi_acpi.h` |
| **A2** | EDK2 & Dynamic ACPI | `acpi/`, `firmware/` | `specs/hardware_contracts.json`, `hardware/*.json` |
| **A3** | Storage Driver (`AppleAns`) | `drivers/apple-ans/` | `specs/hardware_contracts.json`, `acpi/src/profiles.c` |
| **A4** | Input Driver (`AppleInput`) | `drivers/apple-input/` | `specs/hardware_contracts.json`, `acpi/src/profiles.c` |
| **A5** | GPU KMD (`AppleAgx`) | `drivers/apple-agx/` | `specs/hardware_contracts.json`, `agx_drm_uapi.h` |
| **A6** | Vulkan ICD (`AppleAgxVkIcd`) | `drivers/apple-agx-vk/` | `drivers/apple-agx/render3d/agx_drm_uapi.h` (RO!) |
| **A7** | Audio DSP (`AppleAudio`) | `drivers/apple-audio/` | `specs/hardware_contracts.json` |
| **A8** | Power / PEP / SMC / ATC (`ApplePower`) | `drivers/apple-power/` | `specs/hardware_contracts.json`, `hardware/*.json` |
| **A9** | Camera & Wireless (`AppleCamera` / `AppleWlanBt`) | `drivers/apple-camera/`, `drivers/apple-wlan-bt/` | `specs/hardware_contracts.json` |
| **A10** | HASE / SDD Architect & Red-Team QA | `specs/`, `tools/verify_specs.py`, `docs/HIGH_ASSURANCE_SDD_SYSTEM.md` | Весь репозиторий (Read-Only audit) |

### Жёсткие правила мультиагентного взаимодействия
1. **Заморозка ABI до распараллеливания:** если задача меняет интерфейс между A5 (`AppleAgx`) и A6 (`AppleAgxVkIcd`) или между A2 (`ACPI`) и драйверами, сначала обновляется канонический заголовок + `specs/hardware_contracts.json`, и только потом запускаются параллельные исполнители.
2. **Нулевое пересечение файлов:** ни один агент не правит файлы вне своего слота; общие точки консолидации (`tools/wdk_build/AsiWinDrivers.sln`, `tools/check_stack.py`, `wdk_build_manifest.json`) обновляются строго на Фазе 5 (Consolidation) единственным координатором.
3. **Независимый Red-Team аудит (Фаза 4):** перед сборкой WDK отдельный агент-аудитор проверяет diff всех агентов по чеклисту 8 классов bare-metal отказов (раздел 1) и запускает `verify_specs.py` + `check_stack.py`.
4. **Неприкосновенные пути:** `source/` (upstream-оригиналы) и базовые образы `/Volumes/w11-dev/images/winram.img`, `win11-arm64-base.qcow2` — строго Read-Only для всех агентов.

---

## 5. Definition of Done (DoD) и быстрые команды

Любое изменение в проекте считается завершённым **только** при выполнении всех пунктов:

- [ ] **Spec-First:** обновлена соответствующая спецификация в `specs/` (или `specs/hardware_contracts.json` при изменении драйвера/HID/ABI/MMIO/инварианта).
- [ ] **Tier 0 PASS (`< 0.1 с`):** `python3 tools/verify_specs.py` возвращает `exit 0` (`15/15 PASS`).
- [ ] **Tier 1 PASS:** драйвер/модуль компилируется с `/W4 /WX` / `-Werror`, все позитивные, негативные/fuzz и fault-injection тесты (`make test`) проходят на 100%.
- [ ] **Tier 2 PASS:** `python3 tools/check_stack.py` проходит без регрессий.
- [ ] **Consolidation Sync (при изменении `.inf`/`.sys`/`.dll`):** пересобранный в Parallels WDK пакет обновил `wdk_build_manifest.json`, и `python3 tools/verify_specs.py --verify-image-sha` подтверждает 100% совпадение `DriverVer`, `inf_sha256` и целостность `winram.img`.

```bash
# Быстрый Tier 0 гейт контрактов (~0.06 с, 0 внешних зависимостей)
python3 tools/verify_specs.py

# Машиночитаемый JSON для оркестратора / CI
python3 tools/verify_specs.py --json

# Полный Tier 0 гейт + проверка SHA-256 базового 701 MiB winram.img (~0.33 с)
python3 tools/verify_specs.py --verify-image-sha

# Полный Tier 1 + Tier 2 стек регрессионных тестов
.venv/bin/python tools/check_stack.py
```
