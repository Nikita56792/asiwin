# Мастер-аудит и дорожная карта: Windows 11 Pro ARM64 на MacBook Air M2 (уровень macOS)

> [!NOTE]
> **Исторический инженерный срез M2 / Wave 1–31 (декабрь 2026); актуальный статус M4+M2 Wave 11–13 (`HEAD f107c09`) см. в [../README.md](../README.md), [README.md](README.md) и [ARCHITECTURE.md](ARCHITECTURE.md).**

> **Дата фиксации:** 6 декабря 2026  
> **Эталонная база:** живая установленная Windows 11 Pro ARM64 (`26100` / `26300.9457`) на внутреннем 4Kn NVMe SSD реального **Apple MacBook Air 13" M2 (`Mac14,2` / `J413` / `T8112`, 16 GiB RAM, 256 GB NVMe)**, рабочий стол подтверждён на живом железе, macOS `Macintosh HD` полностью нетронута.  
> **Методология:** 5 независимых аудитов исходного кода гипервизора (`unified-m1n1-win`), прошивки (`AsiWinPkg`), ACPI (`asi-acpigen`), всех 7 драйверов (`drivers/`), установщика (`installer/`), пакетов (`wdk-signed/`, `firmware-pack/`) и живых телеметрий M2 (`Wave 26` + `boot1..boot6`). **Только проверенные факты, без приукрашивания.**

---

## 1. Честная картина на сегодня: что работает, а где главные разрывы с macOS

Система уже перешла главный рубеж — **нативная загрузка полноценного рабочего стола Windows 11 Pro ARM64 с внутреннего Apple 4Kn NVMe без повреждения macOS**. Но до состояния *«быстро, прохладно, автономно, со всеми устройствами, не хуже macOS»* остаются **6 системных разрывов**:

```mermaid
flowchart LR
    A["Сейчас: Живой Desktop Win11<br/>8 GB RAM, WARP 2D, USB-C tether"] --> B["Wave 1: Безопасный Dev-мост<br/>VLink + 1-shot Diff-VHDX + 10s WDK"]
    B --> C["Wave 2: Скорость и батарея<br/>15.2 GB RAM + DVFS + NVMe IRQ +<br/>FMT_BGRA/HAFDBS + vGIC + fTPM"]
    C --> D["Wave 3: Ежедневный ноутбук<br/>Agx KMDOD (0 Code43) + Звук +<br/>PTP-трекпад + Wi-Fi/BT + USB Port0"]
    D --> E["Wave 4: Без кабеля для всех M2<br/>ASIBOOT0 + APFS Stub +<br/>Универсальный Installer J413/J415"]
    E --> F["Wave 5: Графика 3D, Камера, USB3/DP<br/>DCP Backlight/ExtDP + AGX KMD +<br/>Mesa Honeykrisp + ISP AVStream"]
```

| Критерий | Сейчас на M2 | Целевой уровень (паритет с macOS) | Главный источник разрыва |
|---|---|---|---|
| **ОЗУ (RAM)** | **8.00 ГБ** | **15.19–15.33 ГБ** (из 16 ГБ) | Флаг `--ram-gb 8` + жёсткая база `0x880000000` и потолок `0xBD0000000` в [m2_live_l2.py](../bringup/m2_live_l2.py#L602-L623) |
| **Процессор и нагрев** | Либо 24/7 turbo 3.49 ГГц (кипятит корпус), либо 30% failsafe / частота iBoot | Динамический DVFS `0.6 ↔ 3.49 ГГц`, холодный простой (<0.5 Вт) | `cpufreq_init()` не вызывается; MMIO обрезан до `0x40000`; `ApplePepTurboTimerFunc` фиксирует turbo 24/7 |
| **Дисплей и GPU** | `BasicDisplay` + WARP CPU; 1.065 ГБ/с некэшируемого чтения в EL2; софтовое затемнение | 0% потерь в EL2 (`FMT_BGRA` / `HAFDBS`), реальный VSync/LED-подсветка, 200% Retina EDID, затем 3D AGX | 5 багов KMDOD Code 43; `AppleAgx` пока не запускает прошивку AGX ASC/UAT; нет DCP LED-подсветки |
| **NVMe SSD (`AppleAns`)** | Рабочий 4Kn NVMe, но не снят `INTMC`, таймер 5/50 мс не отключается, лишние MMIO/барьеры | Нативные прерывания IRQ 724, 1–2 МиБ `MDTS`, DPC-завершение, >2 ГБ/с | [ans_nvmmu.c](../drivers/apple-ans/core/ans_nvmmu.c#L410-L493), [appleans_storport.c](../drivers/apple-ans/win/appleans_storport.c#L920) |
| **Периферия** | Клавиатура + трекпад (как мышь) + батарея + USB-C Port 1 (USB 2.0) | 5-пальцевый PTP, 4 динамика + 3.5 мм + 3 микрофона, Wi-Fi 6, BT 5.3, USB 3.2/DP на обоих портах, камера | Конкретные баги (DSP 59.7 Гц, `Col04` enums, `BCM4387` CA7/IPC, нет `phy-apple-atc`, нет AVStream) |
| **Автономность и установка** | Привязан к USB-C кабелю и ручным скриптам | Автономный `ASIBOOT0` в Apple Startup Picker + единый установщик для всех M2 Air 13"/15" | 7 блокеров `ASIBOOT0` + 11 хаков установщика |

---

## 2. Почему Диспетчер задач видит 8 ГБ RAM вместо 16 ГБ (и как отдать ~15.2–15.3 ГБ)

### 2.1 Точная причина
1. В `win11_desktop_boot6` был передан флаг `--ram-gb 8`: [m2_live_l2.py](../bringup/m2_live_l2.py#L605-L606) выделил `[0x880000000 .. 0xA80000000)` (`8192 МиБ`).
2. `m2_live_l2.py` жёстко отрезает:
   - **2.000 ГБ снизу** (`0x800000000 .. 0x880000000`), хотя сам `m1n1` + 64 МиБ кучи `ProxyUtils` заканчиваются на **`~0x80D060000`** (~208 МиБ).
   - **229.4 МиБ сверху** (`0xBD0000000 .. 0xBDE568000`), т.к. жёстко прописаны `fb_base = 0xBD0000000` и `fw_addr = 0xBD2000000`.
   - Плюс из-за размещения 701 МиБ `winram.img` поверх RAM скрипт ограничивал `--ram-gb` диапазоном `4..12`.

### 2.2 Точная физическая карта 16 GiB RAM MacBook Air M2 (`Mac14,2`, 36-bit PA)

Общий объём DRAM: `0x800000000 .. 0xC00000000` = **16,384.000 МиБ (16.000 GiB)**.

| Диапазон физических адресов | Размер | Владелец (из живого ADT `mac14_2_adt_live.bin`) | Доступно Windows? |
|---|---|---|---|
| `0x800000000 .. 0x801FBC000` | **31.73 МиБ** | iBoot + код сопроцессоров (`DCP`, `AOP`, `AVE`, `ISP`) | **Нет** (аппаратно занято) |
| **`0x801FBC000 .. 0xBDE568000`** | **15,813.67 МиБ (15.443 GiB)** | **`region-id-24`: доступная ОС DRAM** | **Рабочий пул** |
| ├─ `0x801FBC000 .. ~0x80D060000` | ~177 МиБ | ADT, TrustCache, `m1n1`, `SEPFW`, куча EL2 + 64 МиБ proxy heap | Нет (гипервизор EL2) |
| ├─ `0x810000000 .. 0xBDC000000` | **15,552 МиБ (15.188 GiB)** | **Рекомендуемый непрерывный банк для Windows (tethered)** | **Да (32 MiB L2 blocks)** |
| ├─ `0x808000000 .. 0xBDC000000` | **15,680 МиБ (15.313 GiB)** | **Рекомендуемый непрерывный банк для Windows (standalone `ASIBOOT0`)** | **Да (32 MiB L2 blocks)** |
| └─ `0xBDC000000 .. 0xBDD140000` | ~17.25 МиБ | Перенесённые `fb_shadow` (16.25 МиБ) + `tpmtfw` (~0.2 МиБ) | Временный буфер EL2 |
| `0xBDE568000 .. 0xC00000000` | **538.59 МиБ** | MCC HW `TZ0` (400 МиБ) + HW carveout (29 МиБ) + HW VRAM `0xBE18B0000` (63 МиБ) + DCP/PRAM/DART | **Нет** (SError при доступе) |

> [!IMPORTANT]
> **Аппаратный потолок M2 16 ГБ:** `570.33 МиБ` (`31.73` снизу + `538.59` сверху) навсегда заблокированы сопроцессорами и TrustZone (как и в macOS/Asahi Linux). Непрерывный банк с выравниванием 32 МиБ забирает **>99% всей физически доступной памяти** — **15.19 GiB (tethered)** и **15.31–15.33 GiB (standalone)** — и сохраняет крупные 32 MiB Stage-2 блоки в TLB.

### 2.3 Найденная скрытая утечка памяти при тёплых перезагрузках
В живых логах `boot1` (`SART-allow=[0x801fbc000+0x3dc5ac000]`) vs `boot6` (`+0x3dbbec000`) обнаружена утечка ровно **`0x9C0000` (9.75 МиБ)** за 7 ребутов:
- **Причина:** `src/hv/hv.c:895` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) вызывает `isp_init()` (`src/isp.c:51-193`) на каждом `boot-uefi`, а `isp_init()` без защиты от повторного вызова каждый раз отнимает `0x164000` (1.39 МиБ) из `cur_boot_args.mem_size` через `top_of_memory_alloc()`.
- **Риск:** при поднятии потолка RAM до `0xBDC000000` после ~10 тёплых перезагрузок `mem_size` начнёт перекрывать RAM Windows и ломать SART DMA / PSCI.
- **Фикс (3 строки):** добавить `static bool isp_initialized;` в `src/isp.c:51`.

### 2.4 Что именно изменить для 15.2–15.3 ГБ RAM
- **EDK2 (`AsiWinPkg`), SARTv3 (`hv_win_ans.c`), DART bypass (PCIe/xHCI/ADMAC) и PSCI уже готовы** к полному 36-битному диапазону до `0xBDE568000` (в EDK2 уже включён `HighMemDxe` и 64-bit `PcdSystemMemoryBase/Size`).
- Обновить нужно ровно **3 места**:
  1. `src/isp.c:51` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)): `static bool isp_initialized;` против утечки `mem_size`.
  2. [m2_live_l2.py](../bringup/m2_live_l2.py#L602-L623): динамический расчёт от `ba.phys_base + ba.mem_size` (работает сразу на 8 / 16 / 24 ГБ M2 Air!), `guest_ram_base = 0x810000000` + `P_HEAPBLOCK_SET_LIMIT`, `fb_base = 0xBDC000000`, `mtp_fw` через `u.malloc()`, поддержка `--ram-gb max`.
  3. `src/payload.c:631-664` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)): опустить базу до `ALIGN_UP(top_of_kernel_data + 64 MiB, 32 MiB)` (`0x808000000`), вызвать **`heapblock_set_limit((void *)guest_ram_base)`** (сейчас отсутствует!), потолок `0xBDC000000` → **15.3125 GiB** (15,680 МиБ).

---

## 3. Аудит производительности, автономности и ядра: как выйти на скорость и холод macOS

Ниже все реальные узкие места, ранжированные по ощутимому влиянию на скорость, температуру и батарею:

### P0-1. CPU DVFS и терморежим (`ApplePower` / `PEP0` / `cpufreq`) — КРИТИЧНО
- **Что сломано сейчас:**
  1. `cpufreq_init()` вообще **не вызывается** в путях запуска Windows (`src/payload.c:584-750` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)), [m2_live_l2.py](../bringup/m2_live_l2.py)) → на M2 не запрограммированы `ppt-thrtl`/`amx-thrtl` и таблица P-states `+0x78000`.
  2. MMIO кластеров E/P обрезан до `0x40000` (`src/hv/hv.c:592` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)), [DsdtT8112.asl](../firmware/AsiWinPkg/AcpiTables/DsdtT8112.asl)) вместо **`0x80000`**, из-за чего `apple_dvfs_pep.c:539` пропускает M2-инициализацию.
  3. `ApplePower.inf` имеет `StartType=3` (Demand Start) + [apple_pep.c](../drivers/apple-power/win/apple_pep.c#L158) ошибочно приводит 64-битный указатель ядра `PEPHANDLE` к `(ULONG)` → Windows PoFx PPM **никогда не управляет частотами** (`OsPerfDriven=FALSE`).
  4. В результате `ApplePepTurboTimerFunc` ([apple_pep.c](../drivers/apple-power/win/apple_pep.c#L245-L268)) **прибивает все 4E+4P ядра к максимуму 2.424 / 3.492 ГГц 24/7 даже в 0% простое** (разогревая безвентиляторный Air и быстро упираясь в троттлинг 70 °C!), а при сбое SMC роняет всю систему на 30% (`1284/1704 МГц`).
- **Опасный баг безопасности в [DsdtT8112.asl](../firmware/AsiWinPkg/AcpiTables/DsdtT8112.asl):** `TZ00._TMP` при температуре > **105.0 °C** (`> 3782 dK`) возвращает **35.0 °C (`3082 dK`)**, полностью скрывая перегрев от `_CRT = 110 °C`!
- **Точные исправления:**
  1. Вызвать `cpufreq_init()` в EL2 до старта Windows и расширить MMIO E/P-кластеров `0x40000 → 0x80000`.
  2. Немедленно заменить 500 мс «вечный turbo» в `apple_pep.c` на **25–50 мс governor по реальной загрузке ядер** (`KeQueryProcessorIdleTime` / cycle delta): мгновенный разгон до `2.42 / 3.49 ГГц` под нагрузкой и сброс в `P1 (600 / 660 МГц)` через 100–200 мс простоя (**снижение расхода SoC в простое с ~4–6 Вт до <0.5 Вт**).
  3. Поднять порог безвентиляторного троттлинга `fanless_start_dc` в `apple_smc_core.c:1220` с `70 °C` до **`85 °C`** (как на macOS Air M2) и исправить верхнюю границу `TZ00._TMP` с `3782` на **`4032` (130 °C)**.
  4. Далее перевести `PEP0` в полноценный Boot-Start PoFx/CPPC (`_CPC` + `_LPI`, корректный `DeviceContext` вместо `(ULONG)PEPHANDLE`).

### P0-2. 60 Гц некэшируемый Shadow-блиттер дисплея в EL2 (1.065 ГБ/с вхолостую)
- **Что сломано:** `src/hv/hv.c:232` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) отображает 17.04 МиБ shadow-FB как **некэшируемый `MAIR_IDX_NORMAL_NC`**. 62.5 раза в секунду CPU 0 в EL2 FIQ (`src/hv/hv_exc.c:932-938`) читает все 17.04 МиБ из uncached DRAM (**1.065 ГБ/с даже на статичном рабочем столе!**). Из-за лимита `576 строк/тик` полноэкранный скролл рвётся на 3 тика (горизонтальный тиринг), а софтовое затемнение `<100%` переводит SWAR в скалярный попиксельный цикл (в 3–4× медленнее) при 100% мощности LED-подсветки!
- **Точные исправления:**
  1. **Лучший путь (0% нагрузки EL2):** в `src/dcp_iboot.h:29` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) уже определён формат **`FMT_BGRA = 1`**. Проверить переключение внутренней панели J413 в `FMT_BGRA` на старте `m1n1` — тогда Windows рисует напрямую в `0xBE18B0000` (`--direct-fb`), а блиттер исчезает полностью!
  2. **Запасной путь (ускорение >2000× если нужен 30-bit `w30r`):** включить аппаратные Stage-2 dirty-биты ARMv8.1 **`VTCR_EL2.HA | HD` (`FEAT_HAFDBS`)** в `hv_vm.c:136` и проверять **8 КиБ Stage-2 PTE (1040 записей в L1-кэше)** вместо хэширования **17 МиБ** некэшируемого FB.
  3. Заменить софтовое затемнение пикселей на реальное аппаратное управление LED-подсветкой панели через DCP/LPDP.

### P0-3. Оверхед EL2-ловушек vGIC (`TALL1 | TC`) и 1000 Гц `hv_tick`
- **vGIC (`src/hv/hv_win_vgic.c:1639-1640` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch))):** сейчас каждый `KeRaiseIrql`/`KeLowerIrql` (`ICC_PMR_EL1`) во всех 8 ядрах перехватывается в EL2, читает 10 системных регистров (`hv_get_context`) и опрашивает все 8 `ICH_LR` через указатели функций (даже когда все 8 LR пусты!).
  - *Шаг 1 (безопасный, 5–10× быстрее):* ранний fast-path в `hv_exc_sync` до `hv_get_context()` + per-CPU кэш `lr_live_mask`/`vpmr` (возврат за ~15 тактов при пустых LR).
  - *Шаг 2 (убирает 99% ловушек):* включить аппаратный CPUIF vGIC (`ICH_VMCR_EL2.VENG1=1`, снять `TC|TALL1`, валидировать 53/53 тестами `AppleVgicSelfTestDxe`).
- **`hv_tick` (`src/hv/hv.c:32, 1681-1697` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch))):** 1000 Гц FIQ на CPU 0 берёт глобальный спинлок `bhl` каждую миллисекунду (CPU 0 не может спать в WFI > 1 мс и тормозит остальные ядра). Снизить до **20–60 Гц**, убрать `bhl` с рутинного тика, перевести MTP/AOP на прерывания и маскировать `CNTP_CTL_EL0` в `psci_cpu_suspend`.

### P0-4. Ускорение NVMe SSD (`AppleAns.sys`)
- **Найденные узкие места:**
  1. [ans_nvmmu.c](../drivers/apple-ans/core/ans_nvmmu.c#L410-L493) **никогда не пишет `0xFFFFFFFF` в `INTMC (0x0010)`** (если iBoot оставил `INTMS` в маске — IRQ 724 молчит, и диск деградирует до ~200 IOPS на 5/50 мс таймере!) и не сбрасывает бит 11 (`PRP_NULL_CHECK`) в `0x24008`.
  2. `a->IrqSeen` в [appleans_storport.c](../drivers/apple-ans/win/appleans_storport.c#L1676) **записывается, но нигде не проверяется** — таймер 5/50 мс продолжает молотить вечно даже при живом IRQ 724, а `StartIo` не переводит 50 мс → 5 мс при выходе из простоя.
  3. На каждый CQE выполняется блокирующее чтение MMIO `ANS_NVMMU_TCB_STAT` + **два** тяжёлых `__dsb(_ARM64_BARRIER_SY)` (при кэш-когерентном Apple Silicon DMA достаточно `dmb ishst`/`ishld`) + весь `StartIo` и `RequestComplete` сидят под DIRQL `InterruptLock` вместо `STOR_DPC`.
  4. `ANS_MAX_TRANSFER` зажат на **512 КиБ** (используется лишь 25% уже выделенной 4 КиБ страницы `PrpListVa`), `MDTS` из Identify не парсится (можно поднять до **1–2 МиБ**).
  5. `aic_set_affinity()` в `src/aic.c:223` — пустышка на AICv2 (если Windows направит SPI 724 на другое ядро, каждый I/O получает кросс-ядерный IPI).

### P0-5. Починка fTPM 2.0 (`rc=0x98e` / Event ID 15) и `HV_WIN_FLAG_TSO`
- **Точная причина `TPM Event ID 15`:** `src/hv/hv_win_tpm.c:2240-2290` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) (`tpm_cmd_hierarchy_change_auth`) принимает новый `ownerAuth` от Windows, но **выбрасывает его**, а `tpm_parse_auth_area` (`src/hv/hv_win_tpm.c:1315-1317`) жёстко отклоняет любой `hmac_sz != 0` кодом `TPM_RC_AUTH_FAIL (0x98e)` на `TPM2_CreatePrimary`! Кроме того, текущие ECC/RSA ключи невалидны математически, не хватает ~18 команд (`NV_Write`, `Policy*`, `Create`, `Load`, `Unseal`, `Sign`, `ContextSave/Load`) и состояние обнуляется при ребуте.
  - *Быстрый фикс:* хранить и проверять `owner/endorsement/lockout/platform_auth` в `hv_win_tpm.c` (сразу убирает Event ID 15).
  - *Продакшн-решение:* встроить стандартный **`libtpms` / Microsoft TPM 2.0 Ref** (собранный с `-mgeneral-regs-only`) за существующим CRB-хуком `0xF4000000` + сохранять зашифрованное ключом от ECID состояние в `\EFI\AsiWin\tpm2_state.bin` (или 128 КиБ раздел `ASI_TPM_NV`) для BitLocker и Windows Hello PIN.
- **Apple HW TSO:** включить `HV_WIN_FLAG_TSO` (`BIT(6)`) по умолчанию в `ASIBOOT0` на M2 для ускорения x64-приложений под эмуляцией Prism.
- **S0ix Modern Standby:** в `hv_win_psci.c:333-388` добавить гашение DCP-экрана и парковку CPU в `P1` перед `wfi`, а для автономного режима — реальные `wdt_reboot()` и SMC `MBSE="offw"`.

---

## 4. Видеоадаптер и дисплей (`AppleAgx`): честный аудит, тест-план и дорожная карта

### 4.1 Суровая правда о текущем `AppleAgx.sys 1.0.0.6`
- Из 28,764 строк в `drivers/apple-agx/` драйвер реально выполняет **ровно 5 MMIO-операций** ([agx_kmdod.c](../drivers/apple-agx/win/agx_kmdod.c#L147,L202,L210,L665,L1854)): маппинг GOP shadow-FB (`0xBD0000000`) и чтение/запись 16-байтового софт-регистра затемнения (`0x235203F00`).
- **Ни одна инструкция** сегодня не обращается к GPU SGX (`0x204000000`), GFX-ASC (`0x206400000`, его даже нет в `DsdtT8112.asl`!), RTKit-прошивке GPU, таблицам UAT или DCP/DCPext. Весь 2D/DWM/3D рендеринг идёт на CPU через **Microsoft WARP**.
- `AppleAgxVkIcd.dll` — заглушка (не экспортирует `vkCreateShaderModule`, `vkCreateGraphicsPipelines`, `vkCmdDraw`, `vkCmdDispatch`), а `umd/agx_d3d12_umd.c` не входит в сборку.
- **Внимание (устаревший бинарник):** в `/Volumes/w11-dev/l4-stage/wdk-signed/AppleAgx/` лежит старый `1.0.0.5` (с BugCheck `0x119` и двойной 10-bit конверсией); актуальный `1.0.0.6` (`SHA-256 f07a0fb8...`) лежит в `/Volumes/Samsung SSD/AsiWin-M2-Installer/wdk-signed/AppleAgx/`.

### 4.2 Пять точных причин Code 43 в `AppleAgx 1.0.0.6` + баг M1/M2
1. **`DxgkCbAcquirePostDisplayOwnership` жёстко роняет `StartDevice`** ([agx_kmdod.c](../drivers/apple-agx/win/agx_kmdod.c#L609-L618)): `AsiWinSimpleFbDxe` публикует GOP без привязки к `\_SB.AGX0` (`ACPI\APG08112`), поэтому при `Width == 0` драйвер возвращает `STATUS_UNSUCCESSFUL` → **Code 43**.
2. **Пустой `EnumVidPnCofuncModality` и сломанный `RecommendMonitorModes`** ([agx_kmdod.c](../drivers/apple-agx/win/agx_kmdod.c#L1249-L1318)): драйвер не отдаёт ни одного source/target/monitor режима и ни одного EDID → `dxgkrnl` не может построить VidPn → **Code 43 / чёрный экран**.
3. **Заявлен `WDDMv3_0` на KMDOD** ([agx_kmdod.c](../drivers/apple-agx/win/agx_kmdod.c#L382,L1077-L1122)) с устаревшим `DxgkDdiControlInterrupt` v1 — для KMDOD требуется контракт `DXGKDDI_WDDMv1_2` (`DXGKDDI_INTERFACE_VERSION_WIN8`, как в эталонном WDK `bdd.cxx`).
4. **`SetVidPnSourceVisibility` отклоняет `D3DDDI_ID_ALL` (`0xFFFFFFFF`)** ([agx_kmdod.c](../drivers/apple-agx/win/agx_kmdod.c#L1275-L1278)) — нарушение контракта DMM.
5. **Скрытый баг определения чипа (`T8103` вместо `T8112`)**: в [agx_hw_profile.c](../drivers/apple-agx/core/agx_hw_profile.c#L80,L145) и M1, и M2 имеют `sgx.base = 0x204000000`, поэтому [AgxDetectProfileFromResources](../drivers/apple-agx/win/agx_kmdod.c#L102-L129) всегда ошибочно определяет M2 как **M1 G13G (8 ядер, 1278 МГц)**!

### 4.3 План живой проверки видеоадаптера на установленной Windows 11
Как только поднимем Dev-мост (или прямо сейчас в PowerShell от Администратора на M2):
```powershell
pnputil /enum-devices /instanceid "ACPI\APG08112\0" /properties
Get-CimInstance Win32_VideoController | Format-List Name, Status, ConfigManagerErrorCode, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution, CurrentRefreshRate
Get-FileHash C:\Windows\System32\DriverStore\FileRepository\appleagx.inf_arm64_*\AppleAgx.sys -Algorithm SHA256
Get-WinEvent -LogName "System" -MaxEvents 80 | Where-Object { $_.ProviderName -match "Display|DxgKrnl|Kernel-PnP" } | Format-Table TimeCreated, Id, ProviderName, Message -Wrap
```

### 4.4 Реалистичная 3-фазная дорожная карта GPU и дисплея

| Фаза | Содержание | Трудоёмкость | Что получает пользователь |
|---|---|---|---|
| **Фаза 1A–1B (Приоритет сейчас)** | Починить 5 багов Code 43 в `agx_kmdod.c` (по образцу WDK `bdd_dmm.cxx`), отдать корректный 128-байт EDID Mac14,2 (`294×191 мм` → авто-масштаб **200% Retina**), исправить детекцию `T8112`, убрать битый `AppleAgxVkIcd.dll`, переключить DCP в **`FMT_BGRA`** (или Stage-2 `HAFDBS`) | **1–3 недели** | Чистый `AppleAgx` (`Problem=0`, 0 Code 43), чёткий 200% Retina UI, 0% тормозов и нагрева CPU 0 от блиттера, отсутствие тиринга |
| **Фаза 1C–1D** | Реальный драйвер DCP (RTKit/AFK/IOMFB): аппаратный VSync, двойная буферизация, **настоящая LED-подсветка экрана** (`DXGK_BRIGHTNESS_INTERFACE_3`) + внешний **DisplayPort 1.4 по USB-C Port 1** (`dcpext` + `atc-phy1` + CD3217 Alt-Mode) | **6–12 недель** | Плавные 60 Гц без разрывов, настоящая экономия батареи при снижении яркости, работающий внешний 4K-монитор |
| **Фаза 2** | Настоящий запуск аппаратного GPU M2 G14G: добавить `gfx-asc` + 9 IRQ в DSDT/EL2, реальные 3-уровневые таблицы UAT (`MmAllocateContiguousNodeMemory` + `HV_WIN_HVC_UAT_TLBI_*`), загрузка подписанной AGX-прошивки `V13_5` + `InitData`, переход от KMDOD к **Full WDDM KMD** (`DxgkInitialize`) | **3–6 чел.-мес.** | Реальное выполнение команд на 10-ядерном GPU M2, аппаратные fence по IRQ 714, TDR |
| **Фаза 3** | **НЕ писать компилятор шейдеров с нуля!** Портировать готовый конформный **Mesa Honeykrisp (Asahi AGX Vulkan + `src/asahi/compiler`)** на Win32 ARM64 + DXVK/Zink (3A), затем минимальный **D3D11 UMD** для DWM/Edge/видео на базе Mesa `dxil_to_nir` + `agx_compiler` (3B) | **3A: 4–9 мес.<br/>3B: +6–12 мес.** | Полноценное 3D-ускорение (Vulkan/DXVK/OpenGL/D3D11/DWM/видео), уровень macOS по графике |

---

## 5. Полная матрица готовности периферии и инвентарь драйверов

*(Актуальные подписанные пакеты в `/Volumes/Samsung SSD/AsiWin-M2-Installer/wdk-signed/` и `/Volumes/w11-dev/drivers-build/wdk-signed/` полностью совпадают с деревом исходников. Папка `/Volumes/w11-dev/l4-stage/wdk-signed/` устарела и не должна использоваться!)*

| Устройство | Статус | Пакет | Что проверено вживую | Точные блокеры | Оценка до паритета |
|---|---|---|---|---|---|
| **Клавиатура + Fn/Media + Caps LED** | **Работает** | `AppleInput 1.0.0.7` | Живой ввод, Fn+стрелки/F1-F2/F7-F12, Caps LED | Подключить Fn+F5/F6 к подсветке клавиатуры `fpwm1`; маппинг F3–F6 | **2–3 дня** |
| **Трекпад** | **Частично (HID Mouse)** | `AppleInput 1.0.0.7` | Курсор, баллистика, palm-reject, тап, 2F-скролл | [apple_input_kmdf.c](../drivers/apple-input/win/apple_input_kmdf.c#L1121-L1125) **пропускает `TrackpadVhf` (PTP)** на `APPL0004` → нет жестов Win11 (pinch, 3F/4F); нет `actuator` Force Touch haptics | **PTP: 1–2 нед.**<br/>**Haptics: 2–3 нед.** |
| **Датчики (`Col04`: ALS + угол крышки)** | **Сломано в Full Win11** | `AppleInput 1.0.0.7` + `SensorsHid` | В `System.evtx`: `WUDFRd failed \| Col04 \| 0xC0000003` | В [asi_hid_ptp.c](../drivers/apple-input/core/asi_hid_ptp.c#L72-L235): 0-based вместо 1-based NAry enum-ов + 16-bit Const `0x0304` вместо 32-bit Data + недоступный ALS в AOP | **3–5 дней** |
| **4 динамика (`SN012776`)** | **Частично (1-строчный баг DSP!)** | `AppleAudio 1.0.0.9` | Все 4 усилка I2C OK (`rev=30`), unmute, MCA0/ADMAC0 48 кГц | В [apple_speaker_dsp.c](../drivers/apple-audio/core/apple_speaker_dsp.c#L145-L162) DC-фильтр с `alpha=1/128` (**59.7 Гц!**) + 10 мс ложно срабатывает на обычный бас за 22.6 мс (`SPEAKER_TRIP_DC_FAULT`)! Нужно `alpha=1/4096` (1.86 Гц) + ≥100 мс + тест WASAPI/ACX | **1–2 нед.** |
| **3 микрофона (AOP DMIC)** | **Работает (diag PASS)** | `AppleAudio 1.0.0.9` + `hv_win_aop` | `AUDIO_MIC => PASS` (`14400` фреймов, живой звук) | Проверить живую запись через WASAPI/`AudioSrv` + калибровка усиления/AEC | **1 нед.** |
| **3.5 мм разъём (`CS42L84`)** | **WIP** | `AppleAudio 1.0.0.9` | I2C probe OK (`DEVID=42A84A00B000`) | Общий ACX-эндпоинт с динамиками (`JackKind=SPEAKER`), не тестировался вживую с наушниками/TRRS | **1–2 нед.** |
| **Wi-Fi 6 (`BCM4387 C2`, `14E4:4433`)** | **WIP** | `AppleWlanBt 1.0.0.9` + `brcm/` | PCIe link OK, DART bypass, `Chip=4387 rev 5`, FW извлечена | `brcm_fw_stage_and_boot()` падает `0xC0000185` (нет PCIe2 `0x4e0` BAR sync / ошибка CA7 resetvec/wrapper) + незавершённые async WDI-индикации WiFiCx | **3–6 нед.** |
| **Bluetooth 5.3 (`BCM4387`, `14E4:5F71`)** | **WIP** | `AppleWlanBt 1.0.0.9` + `brcm/` | PCIe OK, RTI blob на диске | Синтетический протокол `"BTPC"` вместо реального `hci_bcm4377` Converged IPC + неверный класс INF (`Class=Net` вместо `Class=Bluetooth` BTHX) | **3–5 нед.** |
| **USB-C Port 1 (`XHC1`)** | **Частично (USB 2.0)** | `hv_win_xhci.c` + `USBXHCI.SYS` | `Problem=0`, USB 2.0 хост работает | `src/usb.c:215` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) ставит `PIPEHANDLER_MUX_CTRL_DUMMY` (нет USB 3.x!); у `ATC1` в DSDT нет BAR `0x503000000` | **USB 3.2/DP: 3–5 нед.** |
| **USB-C Port 0 (`XHC0`)** | **Отключён жёстко** | `hv_win_xhci.c` + `profiles.c` | Заблокирован даже без кабеля | `skip_mask = 1u` + нет `XHC0` в DSDT + deny-list Port 0 в `hv.c`/`ApplePower` | **USB 2.0 без кабеля: 2–4 дня** |
| **Камера FaceTime 1080p (ISP)** | **WIP / заглушка** | `AppleCamera 1.0.0.7` | `ASC_VER=0x000C1090`, setfile валиден | Нет `isp-fw.bin` (в Preboot), `m1n1/isp.c` сразу выключает питание ISP, `AppleCamera.sys` — чистый KMDF-IOCTL без AVStream (`ks.sys`) и DMFT | **6–10+ нед.** |
| **USB4 / Thunderbolt 3–4** | **Отсутствует** | — | — | Нет EL2/ACPI/Windows-драйвера Apple ACIO/NHI | **Месяцы** |
| **Touch ID** | **Невозможно (HW SEP)** | — | — | Криптографически залочен на Apple SEP/iBoot. **Замена:** Windows Hello PIN через fTPM 2.0 | **N/A** |

---

## 6. Неубиваемая архитектура разработки, отладки и мгновенного отката драйверов

Чтобы каждый тест нового/изменённого ядерного драйвера занимал **~20–30 секунд**, **никогда не «ложил» основную Windows 11** и не требовал ни ручного ввода на M2, ни перезагрузок в WinPE:

### 6.1 Живой двусторонний мост Хост ↔ Windows по тому же кабелю USB-C (`/dev/cu.usbmodem*3`)
В `src/usb_dwc3.c:125-165` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) на кабеле Port 0 **уже существует второй независимый USB 2.0 High-Speed (480 Мбит/с) CDC-ACM канал** с буферами по 1 МиБ (`/dev/cu.usbmodem<M2_SERIAL>3`, `IODEV_USB_VUART`), но сейчас он не подключён к Windows!

```mermaid
flowchart LR
    Host["Хост Mac<br/>tools/asiwin_win_ctl.py"] <-->|"USB Pipe 0 (/dev/cu.usbmodem*1)<br/>Out-of-Band m1n1 Proxy"| EL2_OOB["EL2 m1n1 Proxy<br/>FB PNG + Crash Triage +<br/>Warm Reboot / Exit"]
    Host <-->|"USB Pipe 1 (/dev/cu.usbmodem*3)<br/>1 MiB USB2 HS Rings"| EL2_VLink["EL2 hv_win_vuart.c<br/>1) PL011 @ 0xF400C000 (SPI 717)<br/>2) Bulk HVC WEL2_VLINK (10-25 MB/s)"]
    EL2_VLink <-->|"ACPI SPCR / DBG2"| WinKern["Windows Kernel In-Box<br/>EMS/SAC (SYSTEM shell) +<br/>WinDbg KD (kdcom.dll)"]
    EL2_VLink <-->|"\\.\AsiWinLink IOCTL"| Agent["C:\AsiWin\AsiWinAgent.exe<br/>(Service + SafeBoot Whitelist)<br/>exec / upload / swap / vhdx / diag"]
```

- **Режим A (ядерный, работает даже без драйверов и в Safe Mode):** виртуальный **ARM PL011 @ `0xF400C000` (SPI 717)** + таблицы ACPI **`SPCR`** и **`DBG2` (subtype `0x0003`)**. Даёт встроенную в Windows консоль **`EMS/SAC`** (`NT AUTHORITY\SYSTEM` до входа в систему и в Safe Mode!) и нативный **WinDbg Kernel Debugger** (`kdcom.dll`).
- **Режим B (высокоскоростной RPC 10–25 МБ/с):** гипервызовы `WEL2_VLINK_WRITE/READ/STATUS` (`0xC600000C..0E`, до 16 КиБ за вызов) → 50-строчный IOCTL в `\\.\AsiWinLink` → единый нативный сервис `C:\AsiWin\AsiWinAgent.exe` (в белом списке `SafeBoot\Minimal` и `SafeBoot\Network`).
- **Команды с хоста (`tools/asiwin_win_ctl.py`):** `exec`, `upload`/`download` (с SHA-256 — 200 КБ драйвер заливается за <50 мс!), `diag` (`asiwin_diag.exe --json`), `swap-driver`, `test-vhdx`, `rollback`, `sac`, `kd-bridge`.

### 6.2 Пять уровней защиты от «окирпичивания» системы (4 записи BCD)

| Уровень | Механизм | От чего спасает | Время восстановления |
|---|---|---|---|
| **1. Живой Hot-Swap + Watchdog 60 с** | `pnputil /add-driver ... /install` + `pnputil /restart-device` с автоматическим откатом по таймеру для не-boot драйверов (`Audio`, `WlanBt`, `Camera`, `Agx`, `Power`) | Ошибка старта / Code 43 / зависание | **5–15 с**, 0 ввода |
| **2. 1-shot Differencing VHDX (`{vhdx-test}`)** | **ЗОЛОТОЕ ПРАВИЛО:** основная Windows (`{default}` Golden) **не трогается** до прохождения тестов! Держим один `C:\AsiWin\Sandbox\golden_base.vhdx` (read-only). Перед каждым тестом (даже boot-start `AppleAns.sys`!) за **<1 с** создаётся 4 МиБ разностный `exp.vhdx`, туда внедряется тестируемый драйвер и ставится одноразовая загрузка **`bcdedit /bootsequence {vhdx-test}`**. Boot Manager сбрасывает `bootsequence` *до* запуска ядра → **любой BSOD автоматически возвращает в нетронутую Golden OS!** | **Любой BSOD**, включая `0x7B`, `0x7E`, `0x119` | **~20 с** автооткат, 0 ввода |
| **3. Safe Mode с агентом (`{asiwin-safe}`)** | Клон Golden с `safeboot minimal` + `ems on` + `AsiWinAgent` в `SafeBoot\Minimal` | Откат уже принятого драйвера в Golden | **~15 с** по USB-C |
| **4. Дисковый Rescue WinPE (`{asiwin-rescue}`)** | `WINESP\sources\rescue.wim` (450 МиБ, без 701 МиБ заливки по USB!) | Битая NTFS `0x24` / реестр / BCD | **~20 с** |
| **5. Out-of-Band EL2 Proxy (`/dev/cu.usbmodem*1`)** | `m2_win_inspect.py --crash-triage` (чтение `KiBugCheckData`, `PsLoadedModuleList`, стека всех 8 ядер, живого FB) + `exit-guest` → тёплый `boot-uefi` | Полный зависон ядра / чёрный экран | **~5 с** дамп + **~15 с** рестарт |

### 6.3 Ускорение цикла сборки WDK (с ~90 с до ~10 с)
- В [build_wdk_parallels.py](../tools/wdk_build/build_wdk_parallels.py#L454) убрать полное удаление `C:\AsiWinWdkBuild` и добавить флаг **`--driver <Name>`** (инкрементальная сборка и подпись одного `.vcxproj` за **8–12 с**).
- Единый оркестратор `tools/dev_driver_cycle.py --driver AppleAudio --mode hotswap|vhdx`: C11 unit-тесты (1 с) → Clang-проверка (1 с) → инкрементальный WDK build+sign (10 с) → заливка через `/dev/cu.usbmodem*3` (0.1 с) → тест (Hot-Swap или 1-shot VHDX) → `asiwin_diag.exe --json` + автосбор `Minidump`/`setupapi.dev.log` → автооткат при ошибке.

---

## 7. Автономная загрузка (`ASIBOOT0`) и универсальный установщик для всех MacBook Air M2 (`Mac14,2` 13" и `Mac14,15` 15")

### 7.1 Семь точных блокеров автономной загрузки `asiwin-t8112-boot.bin` (без кабеля)
1. **[FATAL] Неверный FDT compatible NVMe в `src/payload.c:552` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)):** пишет `"apple,ans2-nvme"`, а `AppleAnsDxe` ищет только `"apple,t8112-ans2"` / `"apple,nvme-ans2"` → UEFI не видит SSD!
2. **[FATAL] Ошибочная цель `kmutil configure-boot -v /Volumes/WIN11`** ([SafetyPolicy.swift](../installer/Sources/AsiWinInstallerCore/SafetyPolicy.swift#L1300)): Apple 1TR `kmutil` **отклоняет NTFS** — нужен отдельный **2.5 GiB APFS Stub OS контейнер (`AsiWin`)** по схеме Asahi (тогда Windows появляется нативной иконкой рядом с `Macintosh HD` при удержании кнопки питания!).
3. **[CRITICAL] Не загружается `tpmtfw-<board>.bin`:** `payload_boot_asiboot0()` не вызывает `hv_win_mtp_set_fw()` → без кабеля трекпад мёртв. Решение: добавить в `ASIBOOT0` опциональную секцию `MTPFW` (~90 КиБ в XZ).
4. **[CRITICAL] Потеря битов `AWFL [20:16]` в `src/hv/hv_win.h:799-821` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)):** манифест не передаёт биты `0x001F0000`, из-за чего `AGX0/PEP0/SMC0/UCM0/AUD0/CAM0/ATC1` скрыты в ACPI. Решение: использовать `reserved_tail[8]` как `u64 explicit_win_flags`.
5. **[CRITICAL] Зависание при Shut Down / Restart:** `src/hv/hv_win_psci.c:140-174` и `src/hv/hv_exc.c:692-764` ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) бесконечно ждут прокси. Решение: флаг `hv_win_standalone` → реальный `wdt_reboot()` на `SYSTEM_RESET` и SMC `MBSE="offw"` на `SYSTEM_OFF`.
6. **[MAJOR] Мёртвый левый USB-C Port 0:** `hv_win_xhci.c:680` жёстко пропускает порт 0 (`skip_mask = 1u`) и нет `XHC0` в DSDT. В режиме `hv_win_standalone` выставить `skip_mask = 0u` + добавить условный `XHC0`.
7. **[MAJOR] Летучий NVRAM UEFI (`PcdEmuVariableNvModeEnable=TRUE`):** заменить на файловый NVRAM в `WINESP\EFI\ASIWIN\NvVars.bin` для сохранения записей Windows Update и `BootOrder`.

### 7.2 Универсальный установщик для всех MacBook Air M2 (13" `J413` и 15" `J415`, 8 / 16 / 24 ГБ RAM, 256 ГБ–2 ТБ SSD)

Помимо 7 пунктов выше, аудит выявил ещё **4 несовместимости** с парком всех M2 Air:
- **Поддержка 15" MacBook Air M2 (`Mac14,15` / `J415`):** динамическая высота/ширина FB (`2880×1864`, 20.48 МиБ вместо `2560×1664`), динамический `hw.model` в `AsiWinSmbiosDxe` и **6-динамиковая топология** в `apple_mca.c` (на 13" J413 — 4 динамика).
- **Динамический извлекатель локальной `vendorfw` из macOS пользователя** (без распространения проприетарных блобов Apple!): чтение живого `ioreg -p IODeviceTree` (`module-instance`, `wifi-antenna-sku-info`, `hw.model`) + `/System/Volumes/Preboot` (`tpmtfw-j413/j415.bin`, ISP setfile/fw) — убрать зашитый неправильный `maldives` (на J413 реально `hokkaido`).
- **Динамический XML-патчер `Specialize.xml`:** вместо привязанного к билду `26100.8972` статичного файла удалять только `<imaging>`-узлы со `spbcd.dll` из любого официального ISO (24H2 / 25H2 / 26H2, `.wim` и `.esd`).
- **Двухэтапная нативная установка (вместо битой записи WIM на FAT32 из macOS в [SafetyPolicy.swift](../installer/Sources/AsiWinInstallerCore/SafetyPolicy.swift#L993-L1040)):**

```
Схема GPT на внутреннем disk0 (100% безопасно для macOS):
  disk0s1 : Apple_APFS_ISC      (~524 МБ)       [НЕ ТРОГАТЬ]
  disk0s2 : Apple_APFS          (Macintosh HD, онлайн-сжатие с резервом >= 25 ГБ)
  [new 1] : ASIWIN_TMP          (ExFAT, 8–10 ГБ — сразу ПОСЛЕ disk0s2 для бесшовного возврата!)
  [new 2] : WINESP              (FAT32, 300 МиБ, GPT type EFI — отдельный Windows ESP!)
  [new 3] : WIN11               (Microsoft Basic Data, 40 ГБ..1.8 ТБ — нативный 4Kn NTFS из Phase-2 WinPE)
  [new 4] : AsiWin              (Apple_APFS, 2.5 ГБ — Stub OS контейнер для kmutil configure-boot)
  disk0s3 : Apple_APFS_Recovery (~5.4 ГБ)       [НЕ ТРОГАТЬ]
```

**Путь пользователя (3 простых шага, 0 ручного ввода в Windows):**
1. **В macOS (`AsiWin Installer.app`, ~3 мин):** пользователь указывает официальный ISO Windows 11 ARM64 от Microsoft, выбирает редакцию (Home/Pro), размер раздела, имя/пароль локального администратора и часовой пояс. Приложение сжимает APFS (с атомарным откатом при сбое), извлекает локальную `vendorfw` машины, собирает персональный `asiwin-t8112-boot.bin`, создаёт разделы и `AsiWin` APFS Stub, кладёт на `ASIWIN_TMP` `ASIWIN_DEPLOY.json` с точными **GPT Unique Partition GUID** и на `WINESP` саморазворачивающийся Phase-2 WinPE.
2. **Однократная авторизация Apple 1TR (~30 сек, аппаратное требование Apple SEP):** перезагрузка с удержанием питания → Terminal → одна короткая команда `/Volumes/AsiWin/setup_1tr.sh` (выполняет `kmutil configure-boot ... -v /Volumes/AsiWin`, оставляя `Macintosh HD` на **Full Security**!).
3. **Автоматический Phase-2 и первый вход (~3–4 мин, 0 кликов):** `ASIBOOT0` загружает Phase-2 WinPE → `asiwin_deploy.exe` строго по GPT GUID форматирует `WIN11` в нативный 4Kn NTFS (`/A:4096`), применяет `install.wim`/`.esd`, динамически чистит `SpBcd`, интегрирует подписанные драйверы + локальную `vendorfw` + `AsiWinBootGuard` (защита от Windows Update), настраивает `FinishSetup`/Unattend, атомарно заменяет `WINESP\BCD` на 4-записной боевой BCD (`Golden` + `Safe Mode` + `Rescue WinPE`), проверяет `chkdsk /f /x` (`NOT Dirty`) и перезагружается прямо на **рабочий стол Windows 11**. При следующем входе в macOS агент `StagingReclaimManager` автоматически удаляет `ASIWIN_TMP` и возвращает 10 ГБ обратно в `Macintosh HD`.

---

## 8. Приоритезированный пошаговый план внедрения (Roadmap)

### Wave 1 — Инфраструктура быстрой и неубиваемой разработки (2–4 дня) ← **РЕКОМЕНДУЕТСЯ ПЕРВЫМ**
- [ ] **1.1** Внедрить `hv_win_vuart.c` (PL011 @ `0xF400C000`, SPI 717 + `WEL2_VLINK_*` 10–25 МБ/с на `/dev/cu.usbmodem*3`) + ACPI `SPCR`/`DBG2`.
- [ ] **1.2** Собрать `AsiWinAgent.exe` + `\\.\AsiWinLink` + `tools/asiwin_win_ctl.py` + режим `--driver` в `build_wdk_parallels.py` (~10 с билд).
- [ ] **1.3** Настроить 4-записной BCD на `WINESP` (`Golden`, 1-shot `Diff-VHDX + KD`, `Safe Mode + Agent`, `Rescue WinPE`) + `--crash-triage` в `m2_win_inspect.py`.
- **Критерий готовности:** с хоста за 1 команду выполняем PowerShell/диагностику в живой Windows 11, заливаем и тестируем драйвер за <30 с без риска сломать систему.

### Wave 2 — Скорость, 15.2 ГБ RAM, холод и стабильность ядра (4–7 дней)
- [ ] **2.1 RAM 15.2–15.3 ГБ:** починить утечку `isp_init()` (`src/isp.c:51`), перевести `m2_live_l2.py` и `payload.c` на динамический диапазон `0x810000000..0xBDC000000` (`15.19 GiB` tethered / `15.31 GiB` standalone) + `heapblock_set_limit`.
- [ ] **2.2 CPU DVFS и терморежим:** вызов `cpufreq_init()`, MMIO `0x80000`, 25–50 мс governor по загрузке в `apple_pep.c`, `fanless_start_dc = 85 °C`, фикс бага `TZ00._TMP` `>3782` → `4032`.
- [ ] **2.3 Ускорение `AppleAns` NVMe:** снять маску `INTMC (0x0010)`, очистить `0x24008[11]`, отключить постоянный 5/50 мс поллинг при `IrqSeen==TRUE`, убрать per-CQE `TCB_STAT` и двойной `dsb sy`, парсить `MDTS` (до 1–2 МиБ), вынести завершения в `STOR_DPC`. Замерить `CrystalDiskMark` / `diskspd`.
- [ ] **2.4 Ускорение EL2:** проверить прямой вывод DCP **`FMT_BGRA`** (или `VTCR_EL2.HA|HD` dirty-страницы), добавить per-CPU кэш `lr_live_mask` в vGIC (и протестировать `VENG1=1`), снизить `hv_tick` до 20–60 Гц без `bhl`, включить `HV_WIN_FLAG_TSO` по умолчанию.
- [ ] **2.5 fTPM 2.0:** починить `HierarchyChangeAuth` + `tpm_parse_auth_area` (`rc=0x98e` / Event ID 15), затем запланировать `libtpms` + персистентный `tpm2_state.bin`.
- **Критерий готовности:** Диспетчер задач показывает ~15.2 ГБ RAM; корпус холодный в простое (<1 Вт SoC) и бустит до 3.49 ГГц под нагрузкой; NVMe работает по IRQ 724 без поллинга; 0 `TPM Event ID 15`.

### Wave 3 — Полноценный ноутбук: `AppleAgx` (0 Code 43), Звук, PTP-трекпад, Wi-Fi/BT, Порты (2–6 недель)
- [ ] **3.1 `AppleAgx` Phase 1A:** живая диагностика `ACPI\APG08112` + починка 5 багов Code 43 + фикс `T8103/T8112` + 128-байт EDID `200% Retina` + удаление устаревшего `l4-stage`.
- [ ] **3.2 `AppleAudio`:** исправить 1-строчный баг DC-фильтра (`alpha=1/4096` ≈ 1.86 Гц, hold ≥100 мс) → живой звук из 4 динамиков и 3 микрофонов в WASAPI; разделить эндпоинт 3.5 мм `CS42L84`.
- [ ] **3.3 `AppleInput`:** починить `Col04` `WUDFRd 0xC0000003` (1-based NAry + 32-bit `0x0304`), включить 5-пальцевый **Precision Touchpad (`TrackpadVhf`)** на `APPL0004`, подключить `Fn+F5/F6` к подсветке клавиатуры.
- [ ] **3.4 `AppleWlanBt`:** добить загрузку прошивки `BCM4387 C2` (`0xC0000185`, `0x4e0` BAR sync / CA7 resetvec) + завершить WiFiCx WDI-индикации; переписать BT на реальный `hci_bcm4377` Converged IPC + `Class=Bluetooth`.
- [ ] **3.5 Питание и порты:** подключить `SMC0` IRQ 499, события `GED0` AC/thermal, `_PLD`/`_UPC` + опрос CD3217 на `UCM0`, реальный S0ix (гашение DCP + парковка CPU).

### Wave 4 — Автономная загрузка без кабеля и универсальный установщик M2 Air (1–2 недели)
- [ ] **4.1** Починить 7 блокеров `ASIBOOT0` (`apple,t8112-ans2`, `explicit_win_flags`, встроенный `tpmtfw`, реальные `wdt_reboot()` и SMC `MBSE="offw"`, USB-C Port 0 `XHC0`, файловый NVRAM, пересборка свежего `m1n1.bin` + `asiwin-t8112-boot.bin`).
- [ ] **4.2** Внедрить 2-этапный универсальный установщик (`AsiWin Installer.app` + APFS Stub OS + динамический `SpBcd` + `vendorfw` для J413 13" и J415 15" + `StagingReclaimManager`) и прогнать чистую установку «с нуля» без кабеля.

### Wave 5 — Графика 3D, аппаратная подсветка/внешний монитор, USB 3.2, Камера (долгосрочный R&D, 3–12+ мес.)
- [ ] **5.1** Реальный DCP-драйвер: аппаратный VSync + двойная буферизация + **настоящая LED-подсветка экрана** + **внешний DisplayPort 1.4** (`dcpext` + `atc-phy1`) + **USB 3.2 SuperSpeed** (`phy-apple-atc`).
- [ ] **5.2** Настоящий **Full WDDM AGX KMD** (RTKit/UAT/InitData) + порт **Mesa Honeykrisp Vulkan ICD** (DXVK/Zink) + минимальный **D3D11 UMD** для аппаратного DWM.
- [ ] **5.3** **FaceTime 1080p Camera**: извлечение Preboot `isp-fw.bin` + порт Asahi CISP + переписывание `AppleCamera` на AVStream + DMFT.
