# `specs/` — Машиночитаемые спецификации и контракты (SSOT)

Каталог `specs/` является **единым источником правды (Single Source of Truth, SSOT)** для High-Assurance Software Engineering (HASE) и Specification-Driven Development (SDD) в проекте **Native Windows 11 ARM64 on Apple Silicon**.

Подробная методология, правила безопасности ядра (адаптация NASA JPL Power of 10 / DO-178C / seL4), FMEA, инъекция отказов и мультиагентный процесс описаны в [HIGH_ASSURANCE_SDD_SYSTEM.md](file:///Users/nikitasyzdykov/Desktop/w11/docs/HIGH_ASSURANCE_SDD_SYSTEM.md).

---

## Содержимое каталога

| Файл | Назначение |
|---|---|
| [hardware_contracts.json](file:///Users/nikitasyzdykov/Desktop/w11/specs/hardware_contracts.json) | Машиночитаемый контрактный манифест: 7 kernel-драйверов (`.inf`, `_HID`/`_CID`, `StartType`, `PnpLockdown`, `NTarm64.10.0...22000`), `AppleAgxVkIcd` (JSON + `.def`), сквозной ABI `AppleAgx` ↔ `AppleAgxVkIcd`, инварианты безопасности и самовосстановления (`ANS0` + `WEL2_ANS_RESET_ID`, `Audio Q31`, `PEP0 0x440F8`, `AGX TDR`, `AsiWinBootGuard`, `m1n1 skip_mask`, запрет `m1n1.setup`), zero-FPU / banned C calls в ядре, 7 SoC профилей ACPI (MMIO/IRQ non-overlap, `0xF4008000` EL2 Sensor Page, `GED0` SPI 716, `AUD0` `admac-aop-audio`, `CAM0` `dart-isp`), синхронизация `AsiWinDrivers.sln` и `wdk_build_manifest.json`, защита `source/` и базовых образов. |
| [unified_el2_sensor_aop_acpi.md](file:///Users/nikitasyzdykov/Desktop/w11/specs/unified_el2_sensor_aop_acpi.md) | Спецификация `SPEC-EL2-002`: единая страница EL2 Sensor/Control MMIO (`0xF4008000`, без коллизии с `TPM0`), мост AOP RTKit/EPIC v2 (`"aop-audio"`, `"als"`, `"las"`), коллекция VHF HID Sensors (`ALS 0x41` + `Hinge 0xE4`), ACPI `TZ00`/`LID0`/`GED0`/`PM_MOBILE`, расширения `AUD0` (`admac-aop-audio`) и `CAM0` (`dart-isp`), а также EL2-сброс `AppleAns` (`WEL2_ANS_RESET_ID`). |
| [TEMPLATE_FEATURE_SPEC.md](file:///Users/nikitasyzdykov/Desktop/w11/specs/TEMPLATE_FEATURE_SPEC.md) | Универсальный шаблон Spec-First спецификации для любой новой фичи, драйвера или подсистемы гипервизора: Design by Contract (Pre/Post/Invariants), таблица IRQL/DMA/MMIO/IRQ, ABI wire-контракт, FMEA + матрица самовосстановления и ворота верификации. |

---

## Быстрый запуск верификатора контрактов (Tier 0 Gate)

Верификатор [verify_specs.py](file:///Users/nikitasyzdykov/Desktop/w11/tools/verify_specs.py) написан на чистом Python 3 stdlib (нулевые внешние зависимости) и выполняется за `< 2` секунды:

```bash
# Человекочитаемый отчёт (exit 0 = 100% PASS, exit 1 = нарушение контракта)
python3 /Users/nikitasyzdykov/Desktop/w11/tools/verify_specs.py

# Машиночитаемый JSON для CI / мультиагентного оркестратора
python3 /Users/nikitasyzdykov/Desktop/w11/tools/verify_specs.py --json
```

---

## Жизненный цикл изменения (Spec-First Rule)

1. **Сначала спецификация:** для новой фичи создайте `specs/<feature_name>.md` из [TEMPLATE_FEATURE_SPEC.md](file:///Users/nikitasyzdykov/Desktop/w11/specs/TEMPLATE_FEATURE_SPEC.md); при добавлении драйвера, `_HID`, опкода ABI, MMIO-окна или инварианта безопасности обновите [hardware_contracts.json](file:///Users/nikitasyzdykov/Desktop/w11/specs/hardware_contracts.json).
2. **Затем реализация:** каждый агент/разработчик работает строго в своей зоне непересекающегося владения (Disjoint Ownership Matrix).
3. **Машинный гейт (Tier 0):** запустите `python3 tools/verify_specs.py` — ноль нарушений перед переходом к `tools/check_stack.py` и сборке WDK.
4. **Консолидация WDK:** после пересборки `.inf`/`.sys`/`.dll` в Parallels обновите `wdk_build_manifest.json` и повторно подтвердите `verify_specs.py` (синхронизация `DriverVer` и SHA-256).
