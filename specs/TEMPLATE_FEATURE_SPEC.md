# Feature / Driver Specification Template (SDD + HASE)

> Скопируйте этот шаблон в `specs/<subsystem>_<feature>.md` и заполните все разделы **до** начала написания кода.

---

## 1. Метаданные и владение (Ownership)

- **Spec ID:** `SPEC-<AREA>-<NNN>` (например, `SPEC-AGX-012`)
- **Название:** `<Краткое инженерное название>`
- **Статус:** `DRAFT` | `REVIEW` | `FROZEN` | `VERIFIED`
- **Целевые SoC:** `T8103 (M1)` / `T8112 (M2)` / `T6020/T6021 (M2 Pro/Max)` / `T8132 (M4)` / `T6041 (M4 Max)`
- **Затронутые слои:** `[ ] EL2 (m1n1)` `[ ] EDK2/ACPI` `[ ] INF` `[ ] Kernel Driver (.sys)` `[ ] Usermode (.dll/ICD)` `[ ] Tooling/Scripts`
- **Disjoint Ownership (разрешённые пути редактирования):**
  - `<path/1>`
  - `<path/2>`
- **Запрещённые пути (Read-Only / чужое владение):** `source/`, базовые образы `/Volumes/w11-dev/images/winram.img`, `win11-arm64-base.qcow2`, чужие подсистемы.

---

## 2. Design by Contract (DbC)

### 2.1 Предусловия (Preconditions — обязательства вызывающей стороны)
1. `<Например: входной буфер плоский, выровнен по 8 байт, все поля pad/reserved == 0, size >= sizeof(hdr)>`
2. `<Например: вызывается на IRQL <= DISPATCH_LEVEL, устройство в D0>`

### 2.2 Постусловия (Postconditions — гарантии реализации)
1. `<При успехе: возвращается OK/STATUS_SUCCESS, выходные поля детерминированно заполнены, состояние аппаратуры согласовано>`
2. `<При любой ошибке: атомарный откат (rollback) всех частично выделенных ресурсов/маппингов, ноль утечек памяти/хэндлов/локов>`

### 2.3 Системные инварианты (Invariants — истинны всегда)
1. `<Например: физический адрес очереди кратен 16 KiB ((pa & 0x3FFF) == 0)>`
2. `<Например: ни одна запись MMIO не выходит за [mmio_base, mmio_base + mmio_size)>`
3. `<Например: USB-C Port 0 (skip_mask bit 0) и macOS APFS/PMU/NVRAM никогда не затрагиваются>`

---

## 3. Аппаратный, IRQL, DMA и MMIO-контракт

### 3.1 Аппаратная матрица (SoC / ACPI / INF)

| SoC / Профиль | ACPI `_HID` / `_CID` | MMIO BAR(s) & Bounds (`Offset + Width <= Length`) | IRQ / SPI (в пределах `32..1019`) | `_CCA` | Особенности / Errata |
|---|---|---|---|---|---|
| `t8112-8c` (M2) | `...` | `0x...` (`0x...`) | `...` | `1` | `<например, нет 0x440F8>` |
| `t6041-16c` (M4 Max) | `...` | `0x...` (`0x...`) | `...` | `1` | `<например, 42-bit PA, SError на 0x440F8>` |

### 3.2 Контракт IRQL, памяти и параллелизма

| Точка входа / Callback | Макс. IRQL | Динамические аллокации | FPU / NEON | Блокировки и порядок захвата | Верхняя граница циклов / Timeout |
|---|---|---|---|---|---|
| `DriverEntry` / `EvtDevicePrepareHardware` | `PASSIVE_LEVEL` | Разрешены (предвыделение) | Запрещён | `<Lock A -> Lock B>` | `<N итераций / T мс>` |
| `Hot I/O / DPC / Submit` | `DISPATCH_LEVEL` | **ЗАПРЕЩЕНЫ (0 alloc)** | **ЗАПРЕЩЁН** | Spinlock / Lock-free | `<bounded O(1) / max K>` |
| `ISR / FIQ` | `DIRQL` / `HIGH_LEVEL` | **ЗАПРЕЩЕНЫ** | **ЗАПРЕЩЁН** | Lock-free / ISR spinlock | `<bounded <= 64 ops>` |

### 3.3 Контракт DMA и выравнивания
- **PA vs VA:** укажите, где требуется физическое выравнивание (`StorPortGetPhysicalAddress` / `MmGetPhysicalAddress`) вместо виртуального (`Windows 4 KiB` vs `Apple Silicon 16 KiB`).
- **Разрядность DMA:** 64-bit (`pa_bits` = 36 / 40 / 42), **никогда** не использовать 32-битные `< 4 GiB` аллокаторы (`StorPortGetUncachedExtension` запрещён).
- **Когерентность:** `_CCA = 1`, `MmCached` / Outer-Shareable, барьеры памяти (`dsb oshst` / `MemoryBarrier`) перед записью doorbell.

---

## 4. Межслойный ABI / Wire-контракт (если применимо)

- **Единый заголовок (SSOT):** `<путь к .h>` (дублирование определений структур в других модулях **запрещено**).
- **Magic / Version / Size:** `<0x..., vN, sizeof(hdr) == ...>`
- **Zero-Userptr правило:** никаких сырых указателей в wire-структурах; все `pad`/`reserved` — `MBZ` (Must Be Zero) и проверяются в ядре.
- **Compile-time проверка:** `_Static_assert(sizeof(...) == ..., ...)` для каждой структуры ABI.
- **Обновление `specs/hardware_contracts.json`:** `[ ] Да (указать секцию)` / `[ ] Не требуется`.

---

## 5. FMEA, матрица отказов и самовосстановление (Failure & Self-Healing Matrix)

| ID отказа | Сценарий отказа (Failure Mode) | Последствие без защиты (Severity) | Обнаружение (Detection) | Контракт деградации / самовосстановления (Safe-Fail) | Телеметрия / Диагностика |
|---|---|---|---|---|---|
| `FM-01` | Таймаут аппаратуры / RTKit / ASC | Зависание потока / BugCheck `0x101`/`0x116` | Bounded poll counter + deadline | `<Watchdog / TDR reset / возврат TIMEOUT без BSOD>` | `<Счётчик / ring buffer>` |
| `FM-02` | Невалидный / вредоносный буфер из usermode или FW-блоба | OOB read/write, BSOD, LPE | Strict length/magic/MBZ/overflow check (`safe_add`/`safe_mul`) | `<Мгновенный отказ STATUS_INVALID_PARAMETER, состояние не изменено>` | `<Код ошибки в diag>` |
| `FM-03` | Отсутствует опциональная прошивка / MMIO ресурс (`Count == 0`) | Code 10 / падение загрузки ОС | Проверка наличия ресурса на `PrepareHardware` | `<Graceful Degraded Mode: безопасный no-op / fallback>` | `<Флаг degraded_mode>` |
| `FM-04` | Внезапный teardown / warm reboot / извлечение кабеля | Повисший DMA, SError при следующей загрузке | `EvtDeviceReleaseHardware` / `quiesce()` | `<Остановка DMA, сброс IRQ, идемпотентная очистка>` | `<Статус quiesce>` |
| `FM-05` | Критический аппаратный лимит (термо / DC / excursion) | Физическое повреждение железа | Пороговый монитор в реальном времени | `<Аппаратный аварийный mute / max-RPM fail-safe>` | `<trip_flags / emergency_muted>` |

---

## 6. Ворота верификации (Verification Gates)

Перед переводом спецификации в `VERIFIED` должны пройти **все** применимые гейты:

1. **Tier 0 — Машинная проверка контрактов:**
   - [ ] `python3 tools/verify_specs.py` — 100% PASS (`< 2 с`).
2. **Tier 1 — Сборка и расширенные host-тесты:**
   - [ ] Компиляция с `/W4 /WX` (WDK) и `-Wall -Wextra -Werror` (Clang/GCC) — 0 предупреждений.
   - [ ] Позитивные unit-тесты (нормальные сценарии + multi-SoC профили).
   - [ ] **Negative / Fuzz / Property-based тесты:** усечённые буферы, ненулевой `pad`/`reserved`, переполнение `uint32_t`/`uint64_t`, невыровненные адреса, частичный отказ в batch-операции с проверкой rollback.
   - [ ] **Fault Injection тесты:** инъекция таймаута HW, отказ аллокации на шаге `k`, отсутствие FW-блоба, повторный teardown/re-init, шторм ошибок до перехода в безопасное состояние.
3. **Tier 2 — Изолированная эмуляция и сквозной стек:**
   - [ ] `python3 tools/check_stack.py` — все гейты PASS.
4. **Tier 3 — Живая RAM-only верификация (L1–L3) / L4-образ:**
   - [ ] Проверка телеметрии без нарушения Zero-Data-Loss правил (`bringup/HARDWARE_SAFETY_RUNBOOK.md`).
   - [ ] Синхронизация `DriverVer` и `inf_sha256` с `wdk_build_manifest.json` подтверждена `verify_specs.py`.
